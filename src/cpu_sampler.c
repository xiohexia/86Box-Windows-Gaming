/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Multi-thread host-level callstack sampling profiler (Windows x64).
 *
 *          A dedicated thread samples the emulation thread (and registered
 *          worker threads such as Voodoo FIFO/render and video blit) at 2 kHz
 *          (jittered, configurable via CPUSAMP_HZ) using high-resolution timers.
 *          For each sample:
 *            - Emulation thread RIP is classified into translated guest code,
 *              shared JIT runtime stubs in block 0, or host C/DLL code.
 *            - Host C/DLL samples are unwound lock-free via pre-cached PE
 *              .pdata tables + RtlVirtualUnwind (never calling loader-locked
 *              RtlLookupFunctionEntry while a target thread is suspended),
 *              producing folded callstacks and exact DLL attribution.
 *            - Every host C sample also records the current guest linear PC
 *              (cs + pc) so C/MMU/video overhead maps back to guest code.
 *            - Worker threads record active vs waiting samples and active
 *              callstacks.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <86box/86box.h>
#include <86box/plat.h>
#include <86box/cpu_profile.h>

#if defined(ENABLE_CPU_SAMPLER) && defined(_WIN32)

#    include <windows.h>
#    include <tlhelp32.h>
#    include <mmsystem.h>

#    include "cpu/cpu.h"
#    ifdef USE_DYNAREC
#        include "codegen/codegen_allocator.h"
#    endif

#    ifndef CPUSAMP_HZ_DEFAULT
#        define CPUSAMP_HZ_DEFAULT 2000
#    endif
#    ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#        define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#    endif

/*
 * Fixed-size open-addressed tables (never resized: sampling runs while target
 * threads are suspended and must never touch the CRT heap or OS loader locks).
 */
#    define CPUSAMP_TAB_BITS   16
#    define CPUSAMP_TAB_SIZE   (1 << CPUSAMP_TAB_BITS)
#    define CPUSAMP_TAB_MASK   (CPUSAMP_TAB_SIZE - 1)

#    define CPUSAMP_STACK_BITS 13
#    define CPUSAMP_STACK_SIZE (1 << CPUSAMP_STACK_BITS)
#    define CPUSAMP_STACK_MASK (CPUSAMP_STACK_SIZE - 1)
#    define CPUSAMP_MAX_DEPTH  12

#    define CPUSAMP_MAX_MODS   128
#    define CPUSAMP_MAX_WORKERS 16

typedef struct {
    uint64_t key;
    uint64_t count;
} samp_ent_t;

typedef struct {
    uint64_t hash;
    uint64_t count;
    uint8_t  depth;
    uint8_t  thread_id; /* 0 = emu, 1..CPUSAMP_MAX_WORKERS = worker slot + 1 */
    uint64_t frames[CPUSAMP_MAX_DEPTH];
} samp_stack_ent_t;

typedef struct {
    uintptr_t                 base;
    uintptr_t                 end;
    const RUNTIME_FUNCTION   *pdata;
    uint32_t                  pdata_count;
    uint8_t                   is_main;
    uint8_t                   is_wait_dll; /* ntdll / kernelbase / win32u */
    char                      name[48];
} samp_mod_t;

typedef struct {
    volatile LONG active;
    volatile LONG in_sample;
    HANDLE        handle;
    char          name[32];
    uint64_t      total;
    uint64_t      busy;
    uint64_t      waiting;
} samp_worker_t;

static samp_mod_t       samp_mods[CPUSAMP_MAX_MODS];
static int              samp_mod_count;

static samp_worker_t    samp_workers[CPUSAMP_MAX_WORKERS];

/* Cumulative tables (cleared only on cpusamp_reset_all()). */
static samp_ent_t       samp_host_cum[CPUSAMP_TAB_SIZE];
static samp_ent_t       samp_stub_cum[CPUSAMP_TAB_SIZE];
static samp_ent_t       samp_guest_in_c_cum[CPUSAMP_TAB_SIZE];
static samp_stack_ent_t samp_stacks_cum[CPUSAMP_STACK_SIZE];

/* Window tables (cleared on cpusamp_reset()). */
static samp_ent_t       samp_host[CPUSAMP_TAB_SIZE];
static samp_ent_t       samp_guest[CPUSAMP_TAB_SIZE];
static samp_ent_t       samp_stubaddr[CPUSAMP_TAB_SIZE];
static samp_ent_t       samp_guest_in_c[CPUSAMP_TAB_SIZE];

static uint64_t         samp_total;
static uint64_t         samp_in_cache;
static uint64_t         samp_stub;
static uint64_t         samp_stale;
static uint64_t         samp_elsewhere;
static uint64_t         samp_dropped;
static uint64_t         samp_stack_dropped;
static uint64_t         samp_failed;

static int              samp_hz = CPUSAMP_HZ_DEFAULT;
static HANDLE           samp_emu_thread;
static HANDLE           samp_thread;
static volatile LONG    samp_stop;
static volatile LONG    samp_paused;
static volatile LONG    samp_reset_lock;

static uint64_t
samp_hash64(uint64_t k)
{
    k ^= k >> 30;
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= k >> 27;
    k *= 0x94d049bb133111ebULL;
    k ^= k >> 31;
    return k;
}

static void
samp_record(samp_ent_t *tab, uint64_t key)
{
    uint32_t i = (uint32_t) (samp_hash64(key) & CPUSAMP_TAB_MASK);

    for (int probe = 0; probe < 64; probe++) {
        if (tab[i].count == 0) {
            tab[i].key   = key;
            tab[i].count = 1;
            return;
        }
        if (tab[i].key == key) {
            tab[i].count++;
            return;
        }
        i = (i + 1) & CPUSAMP_TAB_MASK;
    }
    samp_dropped++;
}

static void
samp_record_stack(uint8_t thread_id, const uint64_t *frames, int depth)
{
    uint64_t h = samp_hash64((uint64_t) thread_id ^ ((uint64_t) depth << 8));
    uint32_t i;

    if (depth <= 0)
        return;
    if (depth > CPUSAMP_MAX_DEPTH)
        depth = CPUSAMP_MAX_DEPTH;

    for (int k = 0; k < depth; k++)
        h = samp_hash64(h ^ frames[k]);
    if (h == 0)
        h = 1;

    i = (uint32_t) (h & CPUSAMP_STACK_MASK);
    for (int probe = 0; probe < 64; probe++) {
        samp_stack_ent_t *e = &samp_stacks_cum[i];

        if (e->count == 0) {
            e->hash      = h;
            e->depth     = (uint8_t) depth;
            e->thread_id = thread_id;
            memcpy(e->frames, frames, (size_t) depth * sizeof(uint64_t));
            e->count     = 1;
            return;
        }
        if ((e->hash == h) && (e->thread_id == thread_id) && (e->depth == (uint8_t) depth) &&
            (memcmp(e->frames, frames, (size_t) depth * sizeof(uint64_t)) == 0)) {
            e->count++;
            return;
        }
        i = (i + 1) & CPUSAMP_STACK_MASK;
    }
    samp_stack_dropped++;
}

static int
samp_stricmp_ascii(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char) (*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char) (*b + 32) : *b;
        if (ca != cb)
            return (int) (unsigned char) ca - (int) (unsigned char) cb;
        a++;
        b++;
    }
    return (int) (unsigned char) *a - (int) (unsigned char) *b;
}

/*
 * Snapshot loaded modules and their read-only PE .pdata exception directories
 * ONCE before sampling starts. Zero OS locks are needed during sampling.
 */
static void
samp_init_modules(void)
{
    HANDLE        snap;
    MODULEENTRY32 me;
    uintptr_t     main_base = (uintptr_t) GetModuleHandleA(NULL);

    samp_mod_count = 0;
    snap           = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return;

    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            if (samp_mod_count >= CPUSAMP_MAX_MODS)
                break;

            samp_mod_t *m    = &samp_mods[samp_mod_count];
            uintptr_t   base = (uintptr_t) me.modBaseAddr;

            memset(m, 0, sizeof(*m));
            m->base    = base;
            m->end     = base + (uintptr_t) me.modBaseSize;
            m->is_main = (base == main_base) ? 1 : 0;
            snprintf(m->name, sizeof(m->name), "%.47s", me.szModule);
            m->is_wait_dll = (!samp_stricmp_ascii(m->name, "ntdll.dll") ||
                              !samp_stricmp_ascii(m->name, "kernelbase.dll") ||
                              !samp_stricmp_ascii(m->name, "kernel32.dll") ||
                              !samp_stricmp_ascii(m->name, "win32u.dll"))
                                 ? 1
                                 : 0;

            /* Parse PE64 .pdata directory safely. */
            if (me.modBaseSize >= sizeof(IMAGE_DOS_HEADER)) {
                const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *) base;
                if ((dos->e_magic == IMAGE_DOS_SIGNATURE) &&
                    (dos->e_lfanew > 0) &&
                    ((uintptr_t) dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) <= (uintptr_t) me.modBaseSize)) {
                    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *) (base + (uintptr_t) dos->e_lfanew);
                    if ((nt->Signature == IMAGE_NT_SIGNATURE) &&
                        (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)) {
                        const IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
                        if ((dir->VirtualAddress != 0) && (dir->Size >= sizeof(RUNTIME_FUNCTION)) &&
                            ((uintptr_t) dir->VirtualAddress + (uintptr_t) dir->Size <= (uintptr_t) me.modBaseSize)) {
                            m->pdata       = (const RUNTIME_FUNCTION *) (base + (uintptr_t) dir->VirtualAddress);
                            m->pdata_count = dir->Size / (uint32_t) sizeof(RUNTIME_FUNCTION);
                        }
                    }
                }
            }
            samp_mod_count++;
        } while (Module32Next(snap, &me));
    }

    CloseHandle(snap);

    /* Ensure main image is at index 0 for fast lookup. */
    for (int i = 1; i < samp_mod_count; i++) {
        if (samp_mods[i].is_main) {
            samp_mod_t tmp = samp_mods[0];
            samp_mods[0]   = samp_mods[i];
            samp_mods[i]   = tmp;
            break;
        }
    }
}

static const samp_mod_t *
samp_find_mod(uintptr_t pc)
{
    if ((samp_mod_count > 0) && (pc >= samp_mods[0].base) && (pc < samp_mods[0].end))
        return &samp_mods[0];
    for (int i = 1; i < samp_mod_count; i++) {
        if ((pc >= samp_mods[i].base) && (pc < samp_mods[i].end))
            return &samp_mods[i];
    }
    return NULL;
}

static const RUNTIME_FUNCTION *
samp_find_rf(const samp_mod_t *m, uintptr_t pc)
{
    uint32_t rva;
    uint32_t lo;
    uint32_t hi;

    if (!m || !m->pdata || !m->pdata_count)
        return NULL;

    rva = (uint32_t) (pc - m->base);
    lo  = 0;
    hi  = m->pdata_count;
    while (lo < hi) {
        uint32_t                mid = lo + ((hi - lo) >> 1);
        const RUNTIME_FUNCTION *rf  = &m->pdata[mid];
        if (rva < rf->BeginAddress)
            hi = mid;
        else if (rva >= rf->EndAddress)
            lo = mid + 1;
        else
            return rf;
    }
    return NULL;
}

/*
 * Lock-free x64 callstack unwinder using our pre-cached .pdata tables and
 * RtlVirtualUnwind (which only decodes .xdata and reads stack memory).
 */
static int
samp_unwind_ctx(const CONTEXT *in_ctx, uint64_t *frames, int max_frames)
{
#    if defined(__x86_64__) || defined(_M_X64)
    CONTEXT ctx   = *in_ctx;
    int     depth = 0;

    while ((depth < max_frames) && (ctx.Rip != 0)) {
        const samp_mod_t       *m;
        const RUNTIME_FUNCTION *rf;
        uint64_t                prev_rsp = ctx.Rsp;
        void                   *hdata    = NULL;
        ULONG64                 estab    = 0;

        frames[depth++] = (uint64_t) ctx.Rip;
        m               = samp_find_mod((uintptr_t) ctx.Rip);
        if (!m)
            break;

        rf = samp_find_rf(m, (uintptr_t) ctx.Rip);
        if (rf != NULL) {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, (ULONG64) m->base, (ULONG64) ctx.Rip,
                             (PRUNTIME_FUNCTION) (uintptr_t) rf, &ctx, &hdata, &estab, NULL);
        } else if ((depth == 1) && m->is_main && (ctx.Rsp != 0) && ((ctx.Rsp & 7) == 0)) {
            /* Leaf function in main image without unwind info: pop return address. */
            ctx.Rip = *(const uint64_t *) (uintptr_t) ctx.Rsp;
            ctx.Rsp += 8;
        } else {
            break;
        }

        if (ctx.Rsp <= prev_rsp)
            break;
    }
    return depth;
#    else
    frames[0] = (uint64_t) in_ctx->Rip;
    return 1;
#    endif
}

static void
samp_sample_worker(int idx)
{
    samp_worker_t *w = &samp_workers[idx];
    CONTEXT        ctx;
    uint64_t       frames[CPUSAMP_MAX_DEPTH];
    int            depth = 0;

    InterlockedIncrement(&w->in_sample);
    if (!InterlockedCompareExchange(&w->active, 1, 1) || !w->handle) {
        InterlockedDecrement(&w->in_sample);
        return;
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

    if (SuspendThread(w->handle) != (DWORD) -1) {
        if (GetThreadContext(w->handle, &ctx)) {
            const samp_mod_t *m = samp_find_mod((uintptr_t) ctx.Rip);

            w->total++;
            if (m && m->is_wait_dll) {
                w->waiting++;
            } else {
                w->busy++;
                depth = samp_unwind_ctx(&ctx, frames, CPUSAMP_MAX_DEPTH);
            }
        }
        ResumeThread(w->handle);
    }

    if (depth > 0)
        samp_record_stack((uint8_t) (idx + 1), frames, depth);

    InterlockedDecrement(&w->in_sample);
}

static DWORD WINAPI
samp_thread_fn(LPVOID unused)
{
    HANDLE        timer;
    LARGE_INTEGER due;
    uint32_t      rng       = 0x9e3779b9u;
    uint32_t      tick      = 0;
    int           high_res  = 0;
    int64_t       base_100ns;

    (void) unused;

    timeBeginPeriod(1);
    timer = CreateWaitableTimerExA(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer) {
        high_res = 1;
    } else {
        timer = CreateWaitableTimerA(NULL, FALSE, NULL);
    }
    if (!timer) {
        timeEndPeriod(1);
        return 0;
    }

    base_100ns = 10000000LL / (int64_t) samp_hz;
    if (!high_res) {
        due.QuadPart = -base_100ns;
        SetWaitableTimer(timer, &due, (1000 / samp_hz) > 0 ? (1000 / samp_hz) : 1, NULL, NULL, FALSE);
    }

    while (!samp_stop) {
        CONTEXT  ctx;
        uint64_t frames[CPUSAMP_MAX_DEPTH];
        int      depth = 0;

        if (high_res) {
            /* Jitter interval in [0.75x .. 1.25x] to avoid 1 ms quantum aliasing. */
            int64_t jitter;
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            jitter       = ((int64_t) (rng & 0xff) - 128) * (base_100ns / 512);
            due.QuadPart = -(base_100ns + jitter);
            if (due.QuadPart > -500)
                due.QuadPart = -500;
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        }

        if (WaitForSingleObject(timer, 100) != WAIT_OBJECT_0)
            continue;

        if (InterlockedCompareExchange(&samp_paused, 0, 0) ||
            InterlockedCompareExchange(&samp_reset_lock, 0, 0))
            continue;

        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

        if (SuspendThread(samp_emu_thread) == (DWORD) -1) {
            samp_failed++;
            continue;
        }

        /*
         * Emulation thread is stopped here: mem_blocks[], codeblock[], and
         * cpu_state cannot mutate. No CRT heap calls and no OS loader locks!
         */
        if (GetThreadContext(samp_emu_thread, &ctx)) {
            uint64_t rip = (uint64_t) ctx.Rip;

            samp_total++;
#    ifdef USE_DYNAREC
            {
                uint32_t gpc = codegen_allocator_guest_pc_at((const void *) (uintptr_t) rip);

                if (gpc == CODEGEN_HOST_PC_ELSEWHERE) {
                    uint32_t cur_gpc = cpu_state.seg_cs.base + cpu_state.pc;

                    samp_elsewhere++;
                    samp_record(samp_host, rip);
                    samp_record(samp_host_cum, rip);
                    samp_record(samp_guest_in_c, (uint64_t) cur_gpc);
                    samp_record(samp_guest_in_c_cum, (uint64_t) cur_gpc);
                    depth = samp_unwind_ctx(&ctx, frames, CPUSAMP_MAX_DEPTH);
                } else if (gpc == CODEGEN_HOST_PC_STUB) {
                    samp_in_cache++;
                    samp_stub++;
                    samp_record(samp_stubaddr, rip);
                    samp_record(samp_stub_cum, rip);
                } else if (gpc == CODEGEN_HOST_PC_STALE) {
                    samp_in_cache++;
                    samp_stale++;
                } else {
                    samp_in_cache++;
                    samp_record(samp_guest, gpc);
                }
            }
#    else
            {
                uint32_t cur_gpc = cpu_state.seg_cs.base + cpu_state.pc;

                samp_elsewhere++;
                samp_record(samp_host, rip);
                samp_record(samp_host_cum, rip);
                samp_record(samp_guest_in_c, (uint64_t) cur_gpc);
                samp_record(samp_guest_in_c_cum, (uint64_t) cur_gpc);
                depth = samp_unwind_ctx(&ctx, frames, CPUSAMP_MAX_DEPTH);
            }
#    endif
        } else {
            samp_failed++;
        }

        ResumeThread(samp_emu_thread);

        if (depth > 0)
            samp_record_stack(0, frames, depth);

        /* Sample registered worker threads at half rate (1 kHz default). */
        if ((++tick & 1u) == 0) {
            for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
                if (InterlockedCompareExchange(&samp_workers[i].active, 1, 1))
                    samp_sample_worker(i);
            }
        }
    }

    CloseHandle(timer);
    timeEndPeriod(1);
    return 0;
}

int
cpusamp_register_thread(const char *name)
{
    HANDLE h;

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &h,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0))
        return -1;

    for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
        if (InterlockedCompareExchange(&samp_workers[i].active, 2, 0) == 0) {
            samp_workers[i].handle  = h;
            samp_workers[i].total   = 0;
            samp_workers[i].busy    = 0;
            samp_workers[i].waiting = 0;
            snprintf(samp_workers[i].name, sizeof(samp_workers[i].name), "%s", name ? name : "worker");
            InterlockedExchange(&samp_workers[i].active, 1);
            return i;
        }
    }

    CloseHandle(h);
    return -1;
}

void
cpusamp_unregister_thread(int slot)
{
    HANDLE h;

    if ((slot < 0) || (slot >= CPUSAMP_MAX_WORKERS))
        return;

    InterlockedExchange(&samp_workers[slot].active, 0);
    while (InterlockedCompareExchange(&samp_workers[slot].in_sample, 0, 0) != 0)
        Sleep(1);
    h = samp_workers[slot].handle;
    samp_workers[slot].handle = NULL;
    if (h)
        CloseHandle(h);
}

void
cpusamp_set_paused(int paused)
{
    InterlockedExchange(&samp_paused, paused ? 1 : 0);
}

void
cpusamp_attach(void)
{
    HANDLE      self;
    const char *env;

    if (samp_thread)
        return;

    env = getenv("CPUSAMP_HZ");
    if (env && atoi(env) >= 100 && atoi(env) <= 4000)
        samp_hz = atoi(env);

    samp_init_modules();

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &self,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0))
        return;

    samp_emu_thread = self;
    samp_thread     = CreateThread(NULL, 0, samp_thread_fn, NULL, 0, NULL);

    if (samp_thread) {
        SetThreadPriority(samp_thread, THREAD_PRIORITY_ABOVE_NORMAL);
        pclog("cpusamp: sampling emulation thread at %d Hz (%d modules cached)\n", samp_hz, samp_mod_count);
    }
}

void
cpusamp_stop(void)
{
    if (!samp_thread)
        return;

    InterlockedExchange(&samp_stop, 1);
    WaitForSingleObject(samp_thread, 2000);
    CloseHandle(samp_thread);
    samp_thread = NULL;
    CloseHandle(samp_emu_thread);
    samp_emu_thread = NULL;
}

static int
samp_cmp(const void *a, const void *b)
{
    const samp_ent_t *x = a;
    const samp_ent_t *y = b;

    if (x->count < y->count)
        return 1;
    if (x->count > y->count)
        return -1;
    return 0;
}

static void
samp_format_addr(char *buf, size_t bufsz, uint64_t pc)
{
    const samp_mod_t *m = samp_find_mod((uintptr_t) pc);

    if (m) {
        if (m->is_main)
            snprintf(buf, bufsz, "+%llx", (unsigned long long) (pc - (uint64_t) m->base));
        else
            snprintf(buf, bufsz, "%s+%llx", m->name, (unsigned long long) (pc - (uint64_t) m->base));
    } else {
        snprintf(buf, bufsz, "abs:%llx", (unsigned long long) pc);
    }
}

int
cpusamp_dump_dir(const char *dir)
{
    char  path[512];
    FILE *f;

    if (!dir || !dir[0])
        return 0;

    /* 1. Module map (for offline symbolization). */
    snprintf(path, sizeof(path), "%s/prof_mods.txt", dir);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "# name base end pdata_count is_main\n");
        for (int i = 0; i < samp_mod_count; i++) {
            fprintf(f, "%s %016llx %016llx %u %u\n",
                    samp_mods[i].name,
                    (unsigned long long) samp_mods[i].base,
                    (unsigned long long) samp_mods[i].end,
                    samp_mods[i].pdata_count,
                    samp_mods[i].is_main);
        }
        fclose(f);
    }

    /* 2. Folded callstacks (root -> leaf; thread prefix). */
    snprintf(path, sizeof(path), "%s/prof_stacks.txt", dir);
    f = fopen(path, "w");
    if (f) {
        for (int i = 0; i < CPUSAMP_STACK_SIZE; i++) {
            const samp_stack_ent_t *e = &samp_stacks_cum[i];
            const char             *tname;

            if (!e->count)
                continue;
            tname = (e->thread_id == 0)
                        ? "emu"
                        : samp_workers[e->thread_id - 1].name;
            fprintf(f, "%s", tname);
            for (int d = (int) e->depth - 1; d >= 0; d--) {
                char abuf[80];
                samp_format_addr(abuf, sizeof(abuf), e->frames[d]);
                fprintf(f, ";%s", abuf);
            }
            fprintf(f, " %llu\n", (unsigned long long) e->count);
        }
        fclose(f);
    }

    /* 3. Cumulative leaf host samples (main image offsets + DLLs). */
    snprintf(path, sizeof(path), "%s/prof_host.txt", dir);
    f = fopen(path, "w");
    if (f) {
        uint64_t base = samp_mod_count ? (uint64_t) samp_mods[0].base : (uint64_t) (uintptr_t) GetModuleHandleA(NULL);
        fprintf(f, "# offset-from-module-base  samples\n");
        fprintf(f, "# module base %016llx\n", (unsigned long long) base);
        for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
            if (!samp_host_cum[i].count)
                continue;
            const samp_mod_t *m = samp_find_mod((uintptr_t) samp_host_cum[i].key);
            if (m && m->is_main) {
                fprintf(f, "%llx %llu\n",
                        (unsigned long long) (samp_host_cum[i].key - base),
                        (unsigned long long) samp_host_cum[i].count);
            } else {
                char abuf[80];
                samp_format_addr(abuf, sizeof(abuf), samp_host_cum[i].key);
                fprintf(f, "%s %llu\n", abuf, (unsigned long long) samp_host_cum[i].count);
            }
        }
        fclose(f);
    }

    /* 4. Guest PCs triggering host C samples. */
    snprintf(path, sizeof(path), "%s/prof_guest_c.txt", dir);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "# guest_linear_pc host_c_samples\n");
        for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
            if (samp_guest_in_c_cum[i].count)
                fprintf(f, "%08llx %llu\n",
                        (unsigned long long) samp_guest_in_c_cum[i].key,
                        (unsigned long long) samp_guest_in_c_cum[i].count);
        }
        fclose(f);
    }

    /* 5. Worker thread utilization summary. */
    snprintf(path, sizeof(path), "%s/prof_threads.txt", dir);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "# name total busy waiting busy_pct\n");
        for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
            if (samp_workers[i].total) {
                fprintf(f, "%s %llu %llu %llu %.2f\n",
                        samp_workers[i].name,
                        (unsigned long long) samp_workers[i].total,
                        (unsigned long long) samp_workers[i].busy,
                        (unsigned long long) samp_workers[i].waiting,
                        100.0 * (double) samp_workers[i].busy / (double) samp_workers[i].total);
            }
        }
        fclose(f);
    }

#    if defined(USE_DYNAREC) && (defined(__x86_64__) || defined(_M_X64))
    /* 6. Per-offset link_rout breakdown + raw binary for disassembly. */
    {
        const void *lbase = NULL;
        size_t      lsize = 0;

        codegen_link_rout_info(&lbase, &lsize);
        if (lbase && lsize) {
            uint64_t lb = (uint64_t) (uintptr_t) lbase;

            snprintf(path, sizeof(path), "%s/prof_link_rout.bin", dir);
            f = fopen(path, "wb");
            if (f) {
                fwrite(lbase, 1, lsize, f);
                fclose(f);
            }
            snprintf(path, sizeof(path), "%s/prof_link_rout.txt", dir);
            f = fopen(path, "w");
            if (f) {
                fprintf(f, "# link_rout offset samples (size=%llu)\n", (unsigned long long) lsize);
                for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
                    uint64_t k = samp_stub_cum[i].key;
                    if (samp_stub_cum[i].count && (k >= lb) && (k < (lb + lsize)))
                        fprintf(f, "%llx %llu\n",
                                (unsigned long long) (k - lb),
                                (unsigned long long) samp_stub_cum[i].count);
                }
                fclose(f);
            }
        }
    }
    /* 7. Per-offset rep_movsl_a32 breakdown + raw binary for disassembly. */
    {
        const void *rbase = NULL;
        size_t      rsize = 0;

        codegen_rep_movsl_info(&rbase, &rsize);
        if (rbase && rsize) {
            uint64_t rb = (uint64_t) (uintptr_t) rbase;

            snprintf(path, sizeof(path), "%s/prof_rep_movsl.bin", dir);
            f = fopen(path, "wb");
            if (f) {
                fwrite(rbase, 1, rsize, f);
                fclose(f);
            }
            snprintf(path, sizeof(path), "%s/prof_rep_movsl.txt", dir);
            f = fopen(path, "w");
            if (f) {
                fprintf(f, "# rep_movsl_a32 offset samples (size=%llu)\n", (unsigned long long) rsize);
                for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
                    uint64_t k = samp_stub_cum[i].key;
                    if (samp_stub_cum[i].count && (k >= rb) && (k < (rb + rsize)))
                        fprintf(f, "%llx %llu\n",
                                (unsigned long long) (k - rb),
                                (unsigned long long) samp_stub_cum[i].count);
                }
                fclose(f);
            }
        }
    }
#    endif

    return 1;
}

void
cpusamp_summary_json(char *buf, size_t bufsz)
{
    size_t pos = 0;
    double tot = samp_total ? (double) samp_total : 1.0;

    pos += (size_t) snprintf(buf + pos, bufsz - pos,
                             "\"samples\":%llu,\"hz\":%d,"
                             "\"pct_translated\":%.2f,\"pct_stubs\":%.2f,\"pct_stale\":%.2f,\"pct_host\":%.2f",
                             (unsigned long long) samp_total, samp_hz,
                             100.0 * (double) (samp_in_cache - samp_stub - samp_stale) / tot,
                             100.0 * (double) samp_stub / tot,
                             100.0 * (double) samp_stale / tot,
                             100.0 * (double) samp_elsewhere / tot);

#    if defined(USE_DYNAREC) && (defined(__x86_64__) || defined(_M_X64))
    if (samp_stub && (pos + 64 < bufsz)) {
        struct {
            const char *name;
            uint64_t    count;
        } agg[32];
        int n = 0;

        for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
            const char *nm;
            int         j;
            if (!samp_stubaddr[i].count)
                continue;
            nm = codegen_stub_name_at((const void *) (uintptr_t) samp_stubaddr[i].key);
            for (j = 0; j < n; j++)
                if (agg[j].name == nm)
                    break;
            if (j == n) {
                if (n >= 32)
                    continue;
                agg[n].name  = nm;
                agg[n].count = 0;
                n++;
            }
            agg[j].count += samp_stubaddr[i].count;
        }
        pos += (size_t) snprintf(buf + pos, bufsz - pos, ",\"stubs\":{");
        for (int i = 0; i < n && (pos + 48 < bufsz); i++) {
            int best = i;
            for (int j = i + 1; j < n; j++)
                if (agg[j].count > agg[best].count)
                    best = j;
            if (best != i) {
                const char *tn = agg[i].name;
                uint64_t    tc = agg[i].count;
                agg[i].name    = agg[best].name;
                agg[i].count   = agg[best].count;
                agg[best].name = tn;
                agg[best].count = tc;
            }
            if (i < 8)
                pos += (size_t) snprintf(buf + pos, bufsz - pos, "%s\"%s\":%.2f",
                                         i ? "," : "", agg[i].name,
                                         100.0 * (double) agg[i].count / tot);
        }
        pos += (size_t) snprintf(buf + pos, bufsz - pos, "}");
    }
#    endif

    /* Active worker thread percentages. */
    if (pos + 64 < bufsz) {
        int first = 1;
        pos += (size_t) snprintf(buf + pos, bufsz - pos, ",\"workers\":{");
        for (int i = 0; i < CPUSAMP_MAX_WORKERS && (pos + 48 < bufsz); i++) {
            if (!samp_workers[i].total)
                continue;
            pos += (size_t) snprintf(buf + pos, bufsz - pos, "%s\"%s\":%.2f",
                                     first ? "" : ",", samp_workers[i].name,
                                     100.0 * (double) samp_workers[i].busy / (double) samp_workers[i].total);
            first = 0;
        }
        pos += (size_t) snprintf(buf + pos, bufsz - pos, "}");
    }
}

void
cpusamp_report(FILE *f)
{
    static samp_ent_t sorted[CPUSAMP_TAB_SIZE];
    uint64_t          distinct_guest = 0;
    uint64_t          cum;

    if (!samp_total)
        return;

    fprintf(f, "  host sampling profile (%d Hz, %llu samples)\n",
            samp_hz, (unsigned long long) samp_total);
    fprintf(f, "    in generated code    %7.2f%%  (of which %.2f%% translated blocks,\n",
            100.0 * (double) samp_in_cache / (double) samp_total,
            100.0 * (double) (samp_in_cache - samp_stub - samp_stale) / (double) samp_total);
    fprintf(f, "                                    %.2f%% shared runtime, %.2f%% stale)\n",
            100.0 * (double) samp_stub / (double) samp_total,
            100.0 * (double) samp_stale / (double) samp_total);
    fprintf(f, "    everywhere else      %7.2f%%  (emulator C, kernel, drivers)\n",
            100.0 * (double) samp_elsewhere / (double) samp_total);
    if (samp_dropped || samp_stack_dropped || samp_failed)
        fprintf(f, "    lost: %llu table-full, %llu stack-full, %llu suspend/context failures\n",
                (unsigned long long) samp_dropped,
                (unsigned long long) samp_stack_dropped,
                (unsigned long long) samp_failed);

    /* Worker threads utilization. */
    {
        int any_worker = 0;
        for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++)
            if (samp_workers[i].total)
                any_worker = 1;
        if (any_worker) {
            fprintf(f, "    worker threads:\n");
            for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
                if (samp_workers[i].total) {
                    fprintf(f, "      %-20s %6.2f%% active (%llu / %llu samples)\n",
                            samp_workers[i].name,
                            100.0 * (double) samp_workers[i].busy / (double) samp_workers[i].total,
                            (unsigned long long) samp_workers[i].busy,
                            (unsigned long long) samp_workers[i].total);
                }
            }
        }
    }

    /* Hottest guest addresses. */
    memcpy(sorted, samp_guest, sizeof(sorted));
    qsort(sorted, CPUSAMP_TAB_SIZE, sizeof(samp_ent_t), samp_cmp);
    for (int i = 0; i < CPUSAMP_TAB_SIZE; i++)
        if (sorted[i].count)
            distinct_guest++;

    if (distinct_guest) {
        fprintf(f, "\n    hottest guest code (%llu distinct blocks sampled)\n",
                (unsigned long long) distinct_guest);
        fprintf(f, "      %-12s %8s %8s\n", "guest pc", "share", "cum");
        cum = 0;
        for (int i = 0; i < 20 && sorted[i].count; i++) {
            cum += sorted[i].count;
            fprintf(f, "      %08llx     %7.2f%% %7.2f%%\n",
                    (unsigned long long) sorted[i].key,
                    100.0 * (double) sorted[i].count / (double) samp_in_cache,
                    100.0 * (double) cum / (double) samp_in_cache);
        }
    }

    /* Shared runtime routines in block 0, grouped by routine name. */
#    if defined(USE_DYNAREC) && (defined(__x86_64__) || defined(_M_X64))
    if (samp_stub) {
        struct {
            const char *name;
            uint64_t    count;
        } agg[64];
        int n = 0;

        memcpy(sorted, samp_stubaddr, sizeof(sorted));
        for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
            const char *nm;
            int         j;

            if (!sorted[i].count)
                continue;
            nm = codegen_stub_name_at((const void *) (uintptr_t) sorted[i].key);
            for (j = 0; j < n; j++)
                if (agg[j].name == nm)
                    break;
            if (j == n) {
                if (n >= (int) (sizeof(agg) / sizeof(agg[0])))
                    continue;
                agg[n].name  = nm;
                agg[n].count = 0;
                n++;
            }
            agg[j].count += sorted[i].count;
        }
        fprintf(f, "\n    shared runtime routines (%.2f%% of all samples)\n",
                100.0 * (double) samp_stub / (double) samp_total);
        for (int i = 0; i < n; i++) {
            int best = i;

            for (int j = i + 1; j < n; j++)
                if (agg[j].count > agg[best].count)
                    best = j;
            if (best != i) {
                const char *tn = agg[i].name;
                uint64_t    tc = agg[i].count;
                agg[i].name    = agg[best].name;
                agg[i].count   = agg[best].count;
                agg[best].name = tn;
                agg[best].count = tc;
            }
            fprintf(f, "      %-32s %7.2f%% of samples\n", agg[i].name,
                    100.0 * (double) agg[i].count / (double) samp_total);
        }
        /* Top per-offset hotspots inside link_rout for exact instruction diagnosis. */
        {
            const void *lbase = NULL;
            size_t      lsize = 0;

            codegen_link_rout_info(&lbase, &lsize);
            if (lbase && lsize) {
                uint64_t   lb = (uint64_t) (uintptr_t) lbase;
                samp_ent_t lr[16];
                int        nr = 0;

                memset(lr, 0, sizeof(lr));
                for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
                    uint64_t k = samp_stubaddr[i].key;
                    if (!samp_stubaddr[i].count || (k < lb) || (k >= lb + lsize))
                        continue;
                    int pos = nr;
                    if (pos < 16)
                        nr++;
                    else if (samp_stubaddr[i].count <= lr[15].count)
                        continue;
                    else
                        pos = 15;
                    while (pos > 0 && samp_stubaddr[i].count > lr[pos - 1].count) {
                        lr[pos] = lr[pos - 1];
                        pos--;
                    }
                    lr[pos].key   = k - lb;
                    lr[pos].count = samp_stubaddr[i].count;
                }
                if (nr > 0) {
                    fprintf(f, "      link_rout top offsets (size=0x%zx):", lsize);
                    for (int i = 0; i < nr && i < 8; i++)
                        fprintf(f, " +0x%llx(%.2f%%)", (unsigned long long) lr[i].key,
                                100.0 * (double) lr[i].count / (double) samp_total);
                    fprintf(f, "\n");
                }
            }
        }
    }
#    endif

    /* Hottest host addresses outside the cache (with DLL names). */
    memcpy(sorted, samp_host, sizeof(sorted));
    qsort(sorted, CPUSAMP_TAB_SIZE, sizeof(samp_ent_t), samp_cmp);
    if (sorted[0].count) {
        fprintf(f, "\n    hottest addresses outside the code cache\n");
        cum = 0;
        for (int i = 0; i < 30 && sorted[i].count; i++) {
            char abuf[80];
            cum += sorted[i].count;
            samp_format_addr(abuf, sizeof(abuf), sorted[i].key);
            fprintf(f, "      %-28s %7.2f%% %7.2f%%\n",
                    abuf,
                    100.0 * (double) sorted[i].count / (double) samp_elsewhere,
                    100.0 * (double) cum / (double) samp_elsewhere);
        }
    }
    fprintf(f, "\n");

    /* Whole-run cumulative host profile side file (backwards compatible). */
    {
        const char *path = getenv("CPUSAMP_HOSTFILE");
        if (path && path[0]) {
            FILE *hf = fopen(path, "w");
            if (hf) {
                uint64_t base = samp_mod_count ? (uint64_t) samp_mods[0].base
                                               : (uint64_t) (uintptr_t) GetModuleHandleA(NULL);
                fprintf(hf, "# offset-from-module-base  samples\n");
                fprintf(hf, "# module base %016llx\n", (unsigned long long) base);
                for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
                    if (!samp_host_cum[i].count)
                        continue;
                    const samp_mod_t *m = samp_find_mod((uintptr_t) samp_host_cum[i].key);
                    if (m && m->is_main)
                        fprintf(hf, "%llx %llu\n",
                                (unsigned long long) (samp_host_cum[i].key - base),
                                (unsigned long long) samp_host_cum[i].count);
                }
                fclose(hf);
            }
        }
    }

    /* Folded callstack side file when CPUSAMP_STACKFILE is set. */
    {
        const char *spath = getenv("CPUSAMP_STACKFILE");
        if (spath && spath[0]) {
            FILE *sf = fopen(spath, "w");
            if (sf) {
                for (int i = 0; i < CPUSAMP_STACK_SIZE; i++) {
                    const samp_stack_ent_t *e = &samp_stacks_cum[i];
                    const char             *tname;
                    if (!e->count)
                        continue;
                    tname = (e->thread_id == 0) ? "emu" : samp_workers[e->thread_id - 1].name;
                    fprintf(sf, "%s", tname);
                    for (int d = (int) e->depth - 1; d >= 0; d--) {
                        char abuf[80];
                        samp_format_addr(abuf, sizeof(abuf), e->frames[d]);
                        fprintf(sf, ";%s", abuf);
                    }
                    fprintf(sf, " %llu\n", (unsigned long long) e->count);
                }
                fclose(sf);
            }
        }
    }

#    if defined(USE_DYNAREC) && (defined(__x86_64__) || defined(_M_X64))
    {
        const char *lpath = getenv("CPUSAMP_LINKFILE");
        if (lpath && lpath[0]) {
            const void *lbase = NULL;
            size_t      lsize = 0;
            codegen_link_rout_info(&lbase, &lsize);
            if (lbase && lsize) {
                static int dumped_bin = 0;
                uint64_t   lb         = (uint64_t) (uintptr_t) lbase;
                FILE      *lf         = fopen(lpath, "w");

                if (!dumped_bin) {
                    char  binpath[512];
                    FILE *bf;
                    snprintf(binpath, sizeof(binpath), "%s.bin", lpath);
                    bf = fopen(binpath, "wb");
                    if (bf) {
                        fwrite(lbase, 1, lsize, bf);
                        fclose(bf);
                        dumped_bin = 1;
                    }
                }
                if (lf) {
                    fprintf(lf, "# link_rout offset  samples (size=%llu)\n", (unsigned long long) lsize);
                    for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
                        uint64_t k = samp_stub_cum[i].key;
                        if (samp_stub_cum[i].count && (k >= lb) && (k < (lb + lsize)))
                            fprintf(lf, "%llx %llu\n",
                                    (unsigned long long) (k - lb),
                                    (unsigned long long) samp_stub_cum[i].count);
                    }
                    fclose(lf);
                }
            }
        }
    }
#    endif
}

void
cpusamp_reset(void)
{
    InterlockedExchange(&samp_reset_lock, 1);
    memset(samp_host, 0, sizeof(samp_host));
    memset(samp_guest, 0, sizeof(samp_guest));
    memset(samp_stubaddr, 0, sizeof(samp_stubaddr));
    memset(samp_guest_in_c, 0, sizeof(samp_guest_in_c));
    samp_total = samp_in_cache = samp_stub = samp_stale = samp_elsewhere = 0;
    samp_dropped = samp_failed = 0;
    InterlockedExchange(&samp_reset_lock, 0);
}

void
cpusamp_reset_all(void)
{
    InterlockedExchange(&samp_reset_lock, 1);
    memset(samp_host, 0, sizeof(samp_host));
    memset(samp_host_cum, 0, sizeof(samp_host_cum));
    memset(samp_guest, 0, sizeof(samp_guest));
    memset(samp_stubaddr, 0, sizeof(samp_stubaddr));
    memset(samp_stub_cum, 0, sizeof(samp_stub_cum));
    memset(samp_guest_in_c, 0, sizeof(samp_guest_in_c));
    memset(samp_guest_in_c_cum, 0, sizeof(samp_guest_in_c_cum));
    memset(samp_stacks_cum, 0, sizeof(samp_stacks_cum));
    samp_total = samp_in_cache = samp_stub = samp_stale = samp_elsewhere = 0;
    samp_dropped = samp_stack_dropped = samp_failed = 0;
    for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
        samp_workers[i].total   = 0;
        samp_workers[i].busy    = 0;
        samp_workers[i].waiting = 0;
    }
    InterlockedExchange(&samp_reset_lock, 0);
}

#endif /* ENABLE_CPU_SAMPLER && _WIN32 */
