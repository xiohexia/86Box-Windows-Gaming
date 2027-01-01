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

#if defined(_WIN32) && (defined(__amd64__) || defined(_M_X64))

#    include <windows.h>
#    include <tlhelp32.h>
#    include <mmsystem.h>

#    include "cpu/cpu.h"
#    include <86box/mem.h>
#    ifdef USE_DYNAREC
#        include "codegen/codegen.h"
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
static samp_ent_t       samp_jit_rip[CPUSAMP_TAB_SIZE];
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
                    samp_record(samp_jit_rip, rip);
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
    HANDLE self;

    if (samp_emu_thread)
        return;

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &self,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0))
        return;

    samp_emu_thread = self;

#    ifdef ENABLE_CPU_SAMPLER
    {
        const char *env = getenv("CPUSAMP_HZ");
        if (env && atoi(env) >= 100 && atoi(env) <= 4000)
            samp_hz = atoi(env);

        samp_init_modules();
        InterlockedExchange(&samp_stop, 0);
        samp_thread = CreateThread(NULL, 0, samp_thread_fn, NULL, 0, NULL);
        if (samp_thread) {
            SetThreadPriority(samp_thread, THREAD_PRIORITY_ABOVE_NORMAL);
            pclog("cpusamp: sampling emulation thread at %d Hz (%d modules cached)\n", samp_hz, samp_mod_count);
        }
    }
#    endif
}

void
cpusamp_stop(void)
{
    if (samp_thread) {
        InterlockedExchange(&samp_stop, 1);
        WaitForSingleObject(samp_thread, 2000);
        CloseHandle(samp_thread);
        samp_thread = NULL;
    }
    if (samp_emu_thread) {
        CloseHandle(samp_emu_thread);
        samp_emu_thread = NULL;
    }
}

int
cpusamp_capture_start(int hz)
{
    if (!samp_emu_thread)
        return 0;

    if (hz >= 100 && hz <= 4000)
        samp_hz = hz;

    /* Pause/stop any running sampler thread before refreshing module table & resetting. */
    if (samp_thread) {
        InterlockedExchange(&samp_stop, 1);
        WaitForSingleObject(samp_thread, 2000);
        CloseHandle(samp_thread);
        samp_thread = NULL;
    }

    samp_init_modules();
    cpusamp_reset_all();
    InterlockedExchange(&samp_paused, 0);
    InterlockedExchange(&samp_stop, 0);

    samp_thread = CreateThread(NULL, 0, samp_thread_fn, NULL, 0, NULL);
    if (!samp_thread)
        return 0;
    SetThreadPriority(samp_thread, THREAD_PRIORITY_ABOVE_NORMAL);
    return 1;
}

void
cpusamp_capture_stop(void)
{
    if (!samp_thread)
        return;

#    ifdef ENABLE_CPU_SAMPLER
    /* In always-on profiler builds, pause during dump rather than killing thread. */
    InterlockedExchange(&samp_paused, 1);
#    else
    InterlockedExchange(&samp_stop, 1);
    WaitForSingleObject(samp_thread, 2000);
    CloseHandle(samp_thread);
    samp_thread = NULL;
#    endif
}

void
cpusamp_get_pe_build_id(uint32_t *out_timestamp, uint32_t *out_image_size)
{
    uint32_t ts  = 0;
    uint32_t sz  = 0;
    uintptr_t mb = (uintptr_t) GetModuleHandleA(NULL);

    if (mb) {
        const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *) mb;
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0) {
            const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *) (mb + (uintptr_t) dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                ts = nt->FileHeader.TimeDateStamp;
                sz = nt->OptionalHeader.SizeOfImage;
            }
        }
    }
    if (out_timestamp)
        *out_timestamp = ts;
    if (out_image_size)
        *out_image_size = sz;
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
    memset(samp_jit_rip, 0, sizeof(samp_jit_rip));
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
    memset(samp_jit_rip, 0, sizeof(samp_jit_rip));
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

/* ================================================================== */
/* On-Demand PE/COFF Self-Symbolizer (zero runtime/RAM cost when idle) */
/* ================================================================== */
typedef struct {
    uint32_t rva;
    uint32_t name_off;
} coff_sym_entry_t;

typedef struct {
    coff_sym_entry_t *syms;
    uint32_t          count;
    char             *names;
    uint32_t          names_len;
    uint32_t          names_cap;
} coff_symtab_t;

static int
coff_sym_cmp(const void *a, const void *b)
{
    const coff_sym_entry_t *xa = (const coff_sym_entry_t *) a;
    const coff_sym_entry_t *xb = (const coff_sym_entry_t *) b;
    if (xa->rva < xb->rva)
        return -1;
    if (xa->rva > xb->rva)
        return 1;
    return 0;
}

static uint32_t
coff_intern_name(coff_symtab_t *st, const char *s, size_t len)
{
    if (len > 120u)
        len = 120u;
    if (st->names_len + len + 1u > st->names_cap) {
        uint32_t ncap = st->names_cap ? (st->names_cap * 2u) : 65536u;
        while (ncap < st->names_len + len + 1u)
            ncap *= 2u;
        char *nb = (char *) realloc(st->names, ncap);
        if (!nb)
            return UINT32_MAX;
        st->names     = nb;
        st->names_cap = ncap;
    }
    uint32_t off = st->names_len;
    memcpy(st->names + off, s, len);
    st->names[off + len] = '\0';
    st->names_len += (uint32_t) len + 1u;
    return off;
}

static void
coff_symtab_free(coff_symtab_t *st)
{
    free(st->syms);
    free(st->names);
    memset(st, 0, sizeof(*st));
}

static int
coff_symtab_load_self(coff_symtab_t *st)
{
    memset(st, 0, sizeof(*st));

    char exe_path[MAX_PATH];
    DWORD plen = GetModuleFileNameA(NULL, exe_path, MAX_PATH);
    if (plen == 0 || plen >= MAX_PATH)
        return 0;

    FILE *fp = fopen(exe_path, "rb");
    if (!fp)
        return 0;

    IMAGE_DOS_HEADER dos;
    if (fread(&dos, sizeof(dos), 1, fp) != 1 || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        fclose(fp);
        return 0;
    }

    if (fseek(fp, dos.e_lfanew, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }

    DWORD sig = 0;
    IMAGE_FILE_HEADER fh;
    if (fread(&sig, sizeof(sig), 1, fp) != 1 || sig != IMAGE_NT_SIGNATURE ||
        fread(&fh, sizeof(fh), 1, fp) != 1) {
        fclose(fp);
        return 0;
    }

    if (fh.PointerToSymbolTable == 0 || fh.NumberOfSymbols == 0 || fh.NumberOfSections == 0 ||
        fh.NumberOfSections > 128) {
        fclose(fp);
        return 0;
    }

    if (fseek(fp, (long) fh.SizeOfOptionalHeader, SEEK_CUR) != 0) {
        fclose(fp);
        return 0;
    }

    IMAGE_SECTION_HEADER secs[128];
    if (fread(secs, sizeof(IMAGE_SECTION_HEADER), fh.NumberOfSections, fp) != fh.NumberOfSections) {
        fclose(fp);
        return 0;
    }

    /* Read COFF string table immediately following the 18-byte symbol table. */
    uint64_t strtab_off = (uint64_t) fh.PointerToSymbolTable + (uint64_t) fh.NumberOfSymbols * 18ULL;
    if (_fseeki64(fp, (long long) strtab_off, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }

    uint32_t strtab_sz = 0;
    if (fread(&strtab_sz, sizeof(strtab_sz), 1, fp) != 1 || strtab_sz < 4u || strtab_sz > (64u * 1024u * 1024u)) {
        fclose(fp);
        return 0;
    }

    char *strtab = (char *) malloc(strtab_sz + 1u);
    if (!strtab) {
        fclose(fp);
        return 0;
    }
    memset(strtab, 0, 4u);
    if (strtab_sz > 4u && fread(strtab + 4, 1, strtab_sz - 4u, fp) != (size_t) (strtab_sz - 4u)) {
        free(strtab);
        fclose(fp);
        return 0;
    }
    strtab[strtab_sz] = '\0';

    /* Stream the COFF symbol table in chunks to keep peak memory small. */
    if (_fseeki64(fp, (long long) fh.PointerToSymbolTable, SEEK_SET) != 0) {
        free(strtab);
        fclose(fp);
        return 0;
    }

    uint32_t sym_cap = 16384u;
    st->syms         = (coff_sym_entry_t *) malloc(sym_cap * sizeof(coff_sym_entry_t));
    if (!st->syms) {
        free(strtab);
        fclose(fp);
        return 0;
    }

    uint8_t  raw_chunk[4096 * 18];
    uint32_t idx         = 0;
    uint32_t skip_aux    = 0;
    uint32_t chunk_pos   = 0;
    uint32_t chunk_count = 0;

    while (idx < fh.NumberOfSymbols) {
        if (chunk_pos >= chunk_count) {
            uint32_t want = fh.NumberOfSymbols - idx;
            if (want > 4096u)
                want = 4096u;
            size_t got = fread(raw_chunk, 18, want, fp);
            if (got == 0)
                break;
            chunk_count = (uint32_t) got;
            chunk_pos   = 0;
        }

        const uint8_t *p = raw_chunk + chunk_pos * 18u;
        chunk_pos++;
        idx++;

        if (skip_aux > 0u) {
            skip_aux--;
            continue;
        }

        uint32_t n0      = (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
        uint32_t n1      = (uint32_t) p[4] | ((uint32_t) p[5] << 8) | ((uint32_t) p[6] << 16) | ((uint32_t) p[7] << 24);
        uint32_t val     = (uint32_t) p[8] | ((uint32_t) p[9] << 8) | ((uint32_t) p[10] << 16) | ((uint32_t) p[11] << 24);
        int16_t  sec     = (int16_t) ((uint16_t) p[12] | ((uint16_t) p[13] << 8));
        uint8_t  sclass  = p[16];
        uint8_t  naux    = p[17];
        skip_aux         = naux;

        if (sec < 1 || sec > (int16_t) fh.NumberOfSections)
            continue;
        if (sclass != IMAGE_SYM_CLASS_EXTERNAL && sclass != IMAGE_SYM_CLASS_STATIC)
            continue;

        const IMAGE_SECTION_HEADER *sh = &secs[sec - 1];
        if (!(sh->Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE)))
            continue;

        char        inline_name[9];
        const char *name = NULL;
        size_t      nlen = 0;

        if (n0 == 0u) {
            if (n1 >= 4u && n1 < strtab_sz) {
                name = strtab + n1;
                nlen = strnlen(name, strtab_sz - n1);
            }
        } else {
            memcpy(inline_name, p, 8);
            inline_name[8] = '\0';
            name           = inline_name;
            nlen           = strlen(inline_name);
        }

        if (!name || nlen == 0u)
            continue;
        /* Skip section pseudo-symbols (.text, .rdata) and compiler local labels (.L*, .refptr.*) */
        if (name[0] == '.')
            continue;

        if (st->count >= sym_cap) {
            uint32_t ncap = sym_cap * 2u;
            coff_sym_entry_t *ns = (coff_sym_entry_t *) realloc(st->syms, ncap * sizeof(coff_sym_entry_t));
            if (!ns)
                break;
            st->syms = ns;
            sym_cap  = ncap;
        }

        uint32_t noff = coff_intern_name(st, name, nlen);
        if (noff == UINT32_MAX)
            break;

        st->syms[st->count].rva      = sh->VirtualAddress + val;
        st->syms[st->count].name_off = noff;
        st->count++;
    }

    free(strtab);
    fclose(fp);

    if (st->count > 1u)
        qsort(st->syms, st->count, sizeof(coff_sym_entry_t), coff_sym_cmp);

    return st->count > 0u;
}

static const char *
coff_lookup_rva(const coff_symtab_t *st, uint32_t rva, uint32_t *out_delta)
{
    if (!st || st->count == 0u)
        return NULL;

    uint32_t lo = 0;
    uint32_t hi = st->count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (st->syms[mid].rva <= rva)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (lo == 0u)
        return NULL;

    const coff_sym_entry_t *e     = &st->syms[lo - 1u];
    uint32_t                delta = rva - e->rva;
    if (delta > 0x100000u) /* >1 MB away is unlikely to be the same function */
        return NULL;
    if (out_delta)
        *out_delta = delta;
    return st->names + e->name_off;
}

static void
samp_format_sym(const coff_symtab_t *st, char *buf, size_t bufsz, uint64_t pc, int with_offset)
{
    const samp_mod_t *m = samp_find_mod((uintptr_t) pc);
    if (m) {
        if (m->is_main) {
            uint32_t    rva   = (uint32_t) (pc - (uint64_t) m->base);
            uint32_t    delta = 0;
            const char *nm    = coff_lookup_rva(st, rva, &delta);
            if (nm) {
                if (with_offset && delta != 0u)
                    snprintf(buf, bufsz, "%s+0x%x", nm, delta);
                else
                    snprintf(buf, bufsz, "%s", nm);
                return;
            }
            snprintf(buf, bufsz, "86Box+0x%x", rva);
            return;
        }
        snprintf(buf, bufsz, "%s+0x%llx", m->name, (unsigned long long) (pc - (uint64_t) m->base));
        return;
    }
    snprintf(buf, bufsz, "abs:0x%llx", (unsigned long long) pc);
}

typedef struct {
    char     label[144];
    char     mod[48];
    uint64_t count;
} sym_agg_t;

static int
sym_agg_cmp(const void *a, const void *b)
{
    const sym_agg_t *xa = (const sym_agg_t *) a;
    const sym_agg_t *xb = (const sym_agg_t *) b;
    if (xa->count < xb->count)
        return 1;
    if (xa->count > xb->count)
        return -1;
    return 0;
}

typedef struct {
    char     stack[512];
    uint64_t count;
} sym_stack_agg_t;

static int
sym_stack_agg_cmp(const void *a, const void *b)
{
    const sym_stack_agg_t *xa = (const sym_stack_agg_t *) a;
    const sym_stack_agg_t *xb = (const sym_stack_agg_t *) b;
    if (xa->count < xb->count)
        return 1;
    if (xa->count > xb->count)
        return -1;
    return 0;
}

static int
samp_is_interesting_mod(const char *name)
{
    static const char *const keys[] = {
        "86box", "vulkan", "nvoglv", "nvgpu", "nvwgf", "amdvlk", "atiogl", "atio6a",
        "igvk", "ig9icd", "ig10", "igxel", "opengl32", "d3d", "dxgi", "openal",
        "winmm", "dsound", "audioses", "mmdevapi", "ntdll", "win32u", "qt5", "qt6", "sdl3"
    };
    char low[64];
    size_t n = strlen(name);
    if (n >= sizeof(low))
        n = sizeof(low) - 1;
    for (size_t i = 0; i < n; i++)
        low[i] = (name[i] >= 'A' && name[i] <= 'Z') ? (char) (name[i] + 32) : name[i];
    low[n] = '\0';
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        if (strstr(low, keys[k]) != NULL)
            return 1;
    }
    return 0;
}

int
cpusamp_get_metrics(cpusamp_metrics_t *out)
{
    if (!out)
        return 0;
    memset(out, 0, sizeof(*out));
    if (!samp_total)
        return 0;

    uint64_t os_wait_samples = 0;
    for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
        if (!samp_host[i].count)
            continue;
        const samp_mod_t *m = samp_find_mod((uintptr_t) samp_host[i].key);
        if (m && m->is_wait_dll)
            os_wait_samples += samp_host[i].count;
    }

    uint64_t active_host_c = (samp_elsewhere >= os_wait_samples) ? (samp_elsewhere - os_wait_samples) : 0;
    uint64_t active_total  = (samp_total >= os_wait_samples) ? (samp_total - os_wait_samples) : 0;
    uint64_t jit_core      = (samp_in_cache >= (samp_stub + samp_stale))
                                 ? (samp_in_cache - samp_stub - samp_stale)
                                 : 0;

    out->total_samples         = samp_total;
    out->active_samples        = active_total;
    out->jit_samples           = jit_core;
    out->stub_samples          = samp_stub;
    out->stale_samples         = samp_stale;
    out->active_host_c_samples = active_host_c;
    out->os_wait_samples       = os_wait_samples;
    out->dropped_samples       = samp_dropped;
    out->stack_dropped_samples = samp_stack_dropped;
    out->failed_samples        = samp_failed;

    for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
        if (samp_workers[i].total >= 20u) {
            double pct = 100.0 * (double) samp_workers[i].busy / (double) samp_workers[i].total;
            if (pct > out->busiest_worker_pct) {
                out->busiest_worker_pct = pct;
                snprintf(out->busiest_worker_name, sizeof(out->busiest_worker_name),
                         "%s", samp_workers[i].name);
            }
        }
    }
    return 1;
}

void
cpusamp_write_symbolized_report(FILE *f)
{
    if (!f)
        return;

    if (!samp_total) {
        fprintf(f, "  (No sampler samples collected.)\n");
        return;
    }

    coff_symtab_t symtab;
    int           has_syms = coff_symtab_load_self(&symtab);

    uint64_t os_wait_samples = 0;
    for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
        if (!samp_host[i].count)
            continue;
        const samp_mod_t *m = samp_find_mod((uintptr_t) samp_host[i].key);
        if (m && m->is_wait_dll)
            os_wait_samples += samp_host[i].count;
    }
    uint64_t active_host_c = (samp_elsewhere >= os_wait_samples) ? (samp_elsewhere - os_wait_samples) : 0;
    uint64_t active_total  = (samp_total >= os_wait_samples) ? (samp_total - os_wait_samples) : 0;

    fprintf(f, "  Sampler: %d Hz | %llu samples (%llu active, %llu OS wait/pacing) | COFF symbols: %u%s\n",
            samp_hz, (unsigned long long) samp_total,
            (unsigned long long) active_total, (unsigned long long) os_wait_samples,
            symtab.count, has_syms ? "" : " (stripped binary — RVAs only)");
    fprintf(f, "  Emulation thread split:\n");
    fprintf(f, "    JIT translated guest code : %6.2f%%\n",
            100.0 * (double) (samp_in_cache - samp_stub - samp_stale) / (double) samp_total);
    fprintf(f, "    JIT shared runtime stubs  : %6.2f%%\n",
            100.0 * (double) samp_stub / (double) samp_total);
    fprintf(f, "    JIT stale/reclaimed       : %6.2f%%\n",
            100.0 * (double) samp_stale / (double) samp_total);
    fprintf(f, "    Active Host C / Drivers   : %6.2f%%\n",
            100.0 * (double) active_host_c / (double) samp_total);
    fprintf(f, "    OS Wait / Pacing (sleep)  : %6.2f%%\n",
            100.0 * (double) os_wait_samples / (double) samp_total);
    if (samp_dropped || samp_stack_dropped || samp_failed) {
        fprintf(f, "    (lost: %llu table-full, %llu stack-full, %llu suspend/ctx failures)\n",
                (unsigned long long) samp_dropped,
                (unsigned long long) samp_stack_dropped,
                (unsigned long long) samp_failed);
    }

    /* Worker threads */
    {
        int any_w = 0;
        for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++)
            if (samp_workers[i].total)
                any_w = 1;
        if (any_w) {
            fprintf(f, "\n  Worker threads:\n");
            for (int i = 0; i < CPUSAMP_MAX_WORKERS; i++) {
                if (samp_workers[i].total) {
                    fprintf(f, "    %-18s %6.2f%% active (%llu busy / %llu total)\n",
                            samp_workers[i].name,
                            100.0 * (double) samp_workers[i].busy / (double) samp_workers[i].total,
                            (unsigned long long) samp_workers[i].busy,
                            (unsigned long long) samp_workers[i].total);
                }
            }
        }
    }

    /* Shared JIT runtime routines */
#    if defined(USE_DYNAREC) && (defined(__x86_64__) || defined(_M_X64))
    if (samp_stub) {
        struct {
            const char *name;
            uint64_t    count;
        } agg[64];
        int n = 0;

        for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
            if (!samp_stubaddr[i].count)
                continue;
            const char *nm = codegen_stub_name_at((const void *) (uintptr_t) samp_stubaddr[i].key);
            int         j;
            for (j = 0; j < n; j++)
                if (agg[j].name == nm)
                    break;
            if (j == n) {
                if (n >= 64)
                    continue;
                agg[n].name  = nm;
                agg[n].count = 0;
                n++;
            }
            agg[j].count += samp_stubaddr[i].count;
        }
        fprintf(f, "\n  JIT shared runtime stubs (%.2f%% of total):\n",
                100.0 * (double) samp_stub / (double) samp_total);
        for (int i = 0; i < n; i++) {
            int best = i;
            for (int j = i + 1; j < n; j++)
                if (agg[j].count > agg[best].count)
                    best = j;
            if (best != i) {
                const char *tn  = agg[i].name;
                uint64_t    tc  = agg[i].count;
                agg[i].name     = agg[best].name;
                agg[i].count    = agg[best].count;
                agg[best].name  = tn;
                agg[best].count = tc;
            }
            if (i < 16)
                fprintf(f, "    %6.2f%%  (%6llu)  %s\n",
                        100.0 * (double) agg[i].count / (double) samp_total,
                        (unsigned long long) agg[i].count,
                        agg[i].name);
        }
    }
#    endif

    /* Top Host Functions (aggregated by symbolized function name!) */
    if (samp_elsewhere > 0) {
        const size_t max_agg = 1024;
        sym_agg_t   *agg     = (sym_agg_t *) calloc(max_agg, sizeof(sym_agg_t));
        size_t       agg_n   = 0;

        if (agg) {
            for (int i = 0; i < CPUSAMP_TAB_SIZE; i++) {
                if (!samp_host[i].count)
                    continue;
                uint64_t          pc = samp_host[i].key;
                const samp_mod_t *m  = samp_find_mod((uintptr_t) pc);
                char              lbl[144];
                char              modn[48];

                if (m && m->is_main) {
                    samp_format_sym(&symtab, lbl, sizeof(lbl), pc, 0);
                    snprintf(modn, sizeof(modn), "%s", m->name);
                } else if (m) {
                    /* Aggregate external DLL samples by DLL name so e.g. nvoglv64.dll isn't fragmented across 500 addresses */
                    snprintf(lbl, sizeof(lbl), "%s (external)", m->name);
                    snprintf(modn, sizeof(modn), "%s", m->name);
                } else {
                    snprintf(lbl, sizeof(lbl), "unknown (0x%llx)", (unsigned long long) pc);
                    snprintf(modn, sizeof(modn), "unknown");
                }

                size_t j;
                for (j = 0; j < agg_n; j++) {
                    if (strcmp(agg[j].label, lbl) == 0)
                        break;
                }
                if (j == agg_n) {
                    if (agg_n < max_agg) {
                        snprintf(agg[agg_n].label, sizeof(agg[agg_n].label), "%s", lbl);
                        snprintf(agg[agg_n].mod, sizeof(agg[agg_n].mod), "%s", modn);
                        agg[agg_n].count = samp_host[i].count;
                        agg_n++;
                    }
                } else {
                    agg[j].count += samp_host[i].count;
                }
            }

            qsort(agg, agg_n, sizeof(sym_agg_t), sym_agg_cmp);

            fprintf(f, "\n  Top Host Functions & DLLs (%.2f%% of total emu thread):\n",
                    100.0 * (double) samp_elsewhere / (double) samp_total);
            fprintf(f, "    %7s  %7s  %7s  %s\n", "%Total", "%HostC", "Samples", "Function / Module");
            for (size_t i = 0; i < agg_n && i < 35u; i++) {
                fprintf(f, "    %6.2f%%  %6.2f%%  %7llu  %s\n",
                        100.0 * (double) agg[i].count / (double) samp_total,
                        100.0 * (double) agg[i].count / (double) samp_elsewhere,
                        (unsigned long long) agg[i].count,
                        agg[i].label);
            }
            free(agg);
        }
    }

    /* Top Symbolized Callstacks (aggregated by symbolized stack path!) */
    {
        const size_t     max_sagg = 512;
        sym_stack_agg_t *sagg     = (sym_stack_agg_t *) calloc(max_sagg, sizeof(sym_stack_agg_t));
        size_t           sagg_n   = 0;

        if (sagg) {
            for (int i = 0; i < CPUSAMP_STACK_SIZE; i++) {
                const samp_stack_ent_t *e = &samp_stacks_cum[i];
                if (!e->count)
                    continue;

                const char *tname = (e->thread_id == 0) ? "emu" : samp_workers[e->thread_id - 1].name;
                char        sbuf[512];
                size_t      pos   = (size_t) snprintf(sbuf, sizeof(sbuf), "%s", tname);
                int         started = 0;

                for (int d = (int) e->depth - 1; d >= 0 && pos + 8 < sizeof(sbuf); d--) {
                    char fbuf[96];
                    samp_format_sym(&symtab, fbuf, sizeof(fbuf), e->frames[d], 0);
                    /* Skip boring thread-entry CRT/OS frames at the root of the stack */
                    if (!started && d > 0) {
                        if (strncmp(fbuf, "ntdll.dll+", 10) == 0
                            || strncmp(fbuf, "KERNEL32.DLL+", 13) == 0
                            || strncmp(fbuf, "kernel32.dll+", 13) == 0
                            || strncmp(fbuf, "ucrtbase.dll+", 13) == 0
                            || strcmp(fbuf, "pthread_create_wrapper") == 0
                            || strcmp(fbuf, "execute_native_thread_routine") == 0
                            || strcmp(fbuf, "_Z14main_thread_fnv") == 0) {
                            continue;
                        }
                    }
                    started = 1;
                    pos += (size_t) snprintf(sbuf + pos, sizeof(sbuf) - pos, " ; %s", fbuf);
                }

                size_t j;
                for (j = 0; j < sagg_n; j++) {
                    if (strcmp(sagg[j].stack, sbuf) == 0)
                        break;
                }
                if (j == sagg_n) {
                    if (sagg_n < max_sagg) {
                        snprintf(sagg[sagg_n].stack, sizeof(sagg[sagg_n].stack), "%s", sbuf);
                        sagg[sagg_n].count = e->count;
                        sagg_n++;
                    }
                } else {
                    sagg[j].count += e->count;
                }
            }

            if (sagg_n > 0) {
                qsort(sagg, sagg_n, sizeof(sym_stack_agg_t), sym_stack_agg_cmp);
                fprintf(f, "\n  Top Symbolized Callstacks (emu + workers):\n");
                for (size_t i = 0; i < sagg_n && i < 30u; i++) {
                    fprintf(f, "    %6.2f%%  (%6llu)  %s\n",
                            100.0 * (double) sagg[i].count / (double) samp_total,
                            (unsigned long long) sagg[i].count,
                            sagg[i].stack);
                }
            }
            free(sagg);
        }
    }

    /* Top Guest PCs & Top Guest PCs exiting into C */
    {
        samp_ent_t *sorted = (samp_ent_t *) malloc(CPUSAMP_TAB_SIZE * sizeof(samp_ent_t));
        if (sorted) {
            if (samp_in_cache > 0) {
                memcpy(sorted, samp_guest, CPUSAMP_TAB_SIZE * sizeof(samp_ent_t));
                qsort(sorted, CPUSAMP_TAB_SIZE, sizeof(samp_ent_t), samp_cmp);
                if (sorted[0].count) {
                    const char *dump_dir  = getenv("CPUSAMP_DUMP_BLOCKS_DIR");
                    FILE       *meta_file = NULL;
                    if (dump_dir && dump_dir[0]) {
                        char mpath[512];
                        snprintf(mpath, sizeof(mpath), "%s/blocks_meta.txt", dump_dir);
                        meta_file = fopen(mpath, "w");
                        if (meta_file) {
                            fprintf(meta_file, "total_samples=%llu in_cache=%llu stub=%llu stale=%llu elsewhere=%llu\n",
                                    (unsigned long long) samp_total,
                                    (unsigned long long) samp_in_cache,
                                    (unsigned long long) samp_stub,
                                    (unsigned long long) samp_stale,
                                    (unsigned long long) samp_elsewhere);
#    ifdef USE_DYNAREC
                            uint64_t c_all = 0, c_fpu_pc24_st = 0, c_fpu_pc24_dyn = 0, c_fpu_other = 0, c_non_fpu = 0;
                            uint64_t c_cvt_hit = 0, c_tlb_hit = 0, c_r9_test = 0;
                            for (int r = 0; r < CPUSAMP_TAB_SIZE; r++) {
                                uint64_t cnt = samp_jit_rip[r].count;
                                if (!cnt)
                                    continue;
                                const uint8_t       *rp = (const uint8_t *) (uintptr_t) samp_jit_rip[r].key;
                                codegen_block_info_t tmp;
                                if (!codegen_allocator_inspect_block_at(rp, &tmp))
                                    continue;
                                c_all += cnt;
                                if (tmp.flags & CODEBLOCK_HAS_FPU) {
                                    if (tmp.status & CPU_STATUS_FPU_PC24) {
                                        if (tmp.flags & CODEBLOCK_STATIC_TOP)
                                            c_fpu_pc24_st += cnt;
                                        else
                                            c_fpu_pc24_dyn += cnt;
                                    } else {
                                        c_fpu_other += cnt;
                                    }
                                } else {
                                    c_non_fpu += cnt;
                                }
                                /* Check current & immediately preceding instruction bytes safely inside chunk */
                                for (int ci = 0; ci < tmp.chunk_count; ci++) {
                                    const uint8_t *cb = (const uint8_t *) tmp.chunk_ptr[ci];
                                    if ((rp >= cb) && (rp < cb + tmp.chunk_len[ci])) {
                                        size_t off = (size_t) (rp - cb);
                                        size_t rem = (size_t) tmp.chunk_len[ci] - off;
                                        int    is_cvt = 0;
                                        if ((rem >= 4) && ((rp[0] == 0xf2) || (rp[0] == 0xf3))
                                            && (((rp[1] == 0x0f) && (rp[2] == 0x5a))
                                                || (((rp[1] & 0xf0) == 0x40) && (rem >= 5) && (rp[2] == 0x0f) && (rp[3] == 0x5a))))
                                            is_cvt = 1;
                                        if (!is_cvt && (off >= 4)) {
                                            for (size_t b = 4; b <= 6 && b <= off; b++) {
                                                const uint8_t *p = rp - b;
                                                if (((p[0] == 0xf2) || (p[0] == 0xf3))
                                                    && (((p[1] == 0x0f) && (p[2] == 0x5a))
                                                        || (((p[1] & 0xf0) == 0x40) && (p[2] == 0x0f) && (p[3] == 0x5a)))) {
                                                    is_cvt = 1;
                                                    break;
                                                }
                                            }
                                        }
                                        if (is_cvt)
                                            c_cvt_hit += cnt;
                                        if ((off >= 8) && (rp[-8] == 0x48) && (rp[-7] == 0x8b) && (rp[-6] == 0xb4) && (rp[-5] == 0xf5))
                                            c_tlb_hit += cnt;
                                        if ((rem >= 3) && (rp[0] == 0x4d) && (rp[1] == 0x85) && (rp[2] == 0xc9))
                                            c_r9_test += cnt;
                                        break;
                                    }
                                }
                            }
                            if (c_all > 0) {
                                fprintf(meta_file,
                                        "CENSUS all=%llu fpu_pc24_static=%llu(%.2f%%) fpu_pc24_dyn=%llu(%.2f%%) fpu_other=%llu(%.2f%%) non_fpu=%llu(%.2f%%) cvt_s2d=%llu(%.2f%%) tlb_after=%llu(%.2f%%) test_r9=%llu(%.2f%%)\n",
                                        (unsigned long long) c_all,
                                        (unsigned long long) c_fpu_pc24_st, 100.0 * c_fpu_pc24_st / c_all,
                                        (unsigned long long) c_fpu_pc24_dyn, 100.0 * c_fpu_pc24_dyn / c_all,
                                        (unsigned long long) c_fpu_other, 100.0 * c_fpu_other / c_all,
                                        (unsigned long long) c_non_fpu, 100.0 * c_non_fpu / c_all,
                                        (unsigned long long) c_cvt_hit, 100.0 * c_cvt_hit / c_all,
                                        (unsigned long long) c_tlb_hit, 100.0 * c_tlb_hit / c_all,
                                        (unsigned long long) c_r9_test, 100.0 * c_r9_test / c_all);
                            }
#    endif
                        }
                    }

                    fprintf(f, "\n  Top Guest Code PCs (in JIT):\n");
                    for (int i = 0; i < 15 && sorted[i].count; i++) {
#    ifdef USE_DYNAREC
                        uint32_t             gpc = (uint32_t) sorted[i].key;
                        codegen_block_info_t binfo;
                        int                  have_binfo   = 0;
                        uint64_t             best_rip_cnt = 0;

                        for (int r = 0; r < CPUSAMP_TAB_SIZE; r++) {
                            if (!samp_jit_rip[r].count || samp_jit_rip[r].count <= best_rip_cnt)
                                continue;
                            codegen_block_info_t tmp;
                            if (codegen_allocator_inspect_block_at((const void *) (uintptr_t) samp_jit_rip[r].key, &tmp)
                                && tmp.pc == gpc) {
                                binfo        = tmp;
                                have_binfo   = 1;
                                best_rip_cnt = samp_jit_rip[r].count;
                            }
                        }
                        if (have_binfo) {
                            fprintf(f, "    0x%08llx  %6.2f%%  (%6llu)  [ins=%u, chunks=%d, phys=0x%08x]\n",
                                    (unsigned long long) sorted[i].key,
                                    100.0 * (double) sorted[i].count / (double) samp_in_cache,
                                    (unsigned long long) sorted[i].count,
                                    (unsigned) binfo.ins, binfo.chunk_count, binfo.phys);
                        } else {
                            fprintf(f, "    0x%08llx  %6.2f%%  (%6llu)\n",
                                    (unsigned long long) sorted[i].key,
                                    100.0 * (double) sorted[i].count / (double) samp_in_cache,
                                    (unsigned long long) sorted[i].count);
                        }

                        if (meta_file && have_binfo) {
                            fprintf(meta_file,
                                    "BLOCK rank=%d pc=0x%08x phys=0x%08x nr=%d ins=%u status=0x%04x flags=0x%04x top=%u samples=%llu pct_jit=%.2f pct_total=%.2f chunks=%d\n",
                                    i, binfo.pc, binfo.phys, binfo.block_nr, (unsigned) binfo.ins,
                                    (unsigned) binfo.status, (unsigned) binfo.flags, (unsigned) binfo.top,
                                    (unsigned long long) sorted[i].count,
                                    100.0 * (double) sorted[i].count / (double) samp_in_cache,
                                    100.0 * (double) sorted[i].count / (double) samp_total,
                                    binfo.chunk_count);

                            for (int c = 0; c < binfo.chunk_count; c++) {
                                char bpath[512];
                                snprintf(bpath, sizeof(bpath), "%s/block_%02d_chunk%d.bin", dump_dir, i, c);
                                FILE *bf = fopen(bpath, "wb");
                                if (bf) {
                                    fwrite(binfo.chunk_ptr[c], 1, binfo.chunk_len[c], bf);
                                    fclose(bf);
                                }
                                fprintf(meta_file, "  CHUNK idx=%d base=0x%016llx len=%u\n",
                                        c, (unsigned long long) (uintptr_t) binfo.chunk_ptr[c],
                                        (unsigned) binfo.chunk_len[c]);
                            }
                            if (ram && ((uint64_t) binfo.phys + 128ULL <= (uint64_t) mem_size * 1024ULL)) {
                                char gpath[512];
                                snprintf(gpath, sizeof(gpath), "%s/block_%02d_guest.bin", dump_dir, i);
                                FILE *gf = fopen(gpath, "wb");
                                if (gf) {
                                    fwrite(ram + binfo.phys, 1, 128, gf);
                                    fclose(gf);
                                }
                            }
                            for (int r = 0; r < CPUSAMP_TAB_SIZE; r++) {
                                if (!samp_jit_rip[r].count)
                                    continue;
                                uintptr_t rp = (uintptr_t) samp_jit_rip[r].key;
                                for (int c = 0; c < binfo.chunk_count; c++) {
                                    uintptr_t cb = (uintptr_t) binfo.chunk_ptr[c];
                                    if (rp >= cb && rp < cb + binfo.chunk_len[c]) {
                                        fprintf(meta_file, "  RIP chunk=%d off=0x%03x count=%llu\n",
                                                c, (unsigned) (rp - cb),
                                                (unsigned long long) samp_jit_rip[r].count);
                                        break;
                                    }
                                }
                            }
                        }
#    else
                        fprintf(f, "    0x%08llx  %6.2f%%  (%6llu)\n",
                                (unsigned long long) sorted[i].key,
                                100.0 * (double) sorted[i].count / (double) samp_in_cache,
                                (unsigned long long) sorted[i].count);
#    endif
                    }
                    if (meta_file)
                        fclose(meta_file);
                }
            }
            if (samp_elsewhere > 0) {
                memcpy(sorted, samp_guest_in_c, CPUSAMP_TAB_SIZE * sizeof(samp_ent_t));
                qsort(sorted, CPUSAMP_TAB_SIZE, sizeof(samp_ent_t), samp_cmp);
                if (sorted[0].count) {
                    fprintf(f, "\n  Top Guest PCs Triggering Host C:\n");
                    for (int i = 0; i < 15 && sorted[i].count; i++) {
                        fprintf(f, "    0x%08llx  %6.2f%%  (%6llu)\n",
                                (unsigned long long) sorted[i].key,
                                100.0 * (double) sorted[i].count / (double) samp_elsewhere,
                                (unsigned long long) sorted[i].count);
                    }
                }
            }
            free(sorted);
        }
    }

    /* Key Loaded Modules (for cross-referencing GPU/audio/OS DLLs) */
    fprintf(f, "\n  Key Loaded Modules:\n");
    for (int i = 0; i < samp_mod_count; i++) {
        if (samp_mods[i].is_main || samp_is_interesting_mod(samp_mods[i].name)) {
            fprintf(f, "    %-28s base=0x%016llx size=0x%llx%s\n",
                    samp_mods[i].name,
                    (unsigned long long) samp_mods[i].base,
                    (unsigned long long) (samp_mods[i].end - samp_mods[i].base),
                    samp_mods[i].is_main ? " [MAIN]" : "");
        }
    }

    coff_symtab_free(&symtab);
}

#endif /* _WIN32 && x86_64 */
