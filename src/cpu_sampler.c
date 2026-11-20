/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Host-level sampling profiler for the emulation thread.
 *
 *          A separate thread suspends the emulation thread ~1000 times a
 *          second, reads RIP, and classifies it into:
 *            - translated guest code (mapped via the allocator to guest PC)
 *            - shared JIT runtime stubs in block 0 (load/store/rep/link/exit)
 *            - host C code / OS / drivers (dumped as image offsets for offline
 *              symbol resolution)
 *
 *          At 1 kHz the overhead is well under 1%.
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

#    ifdef USE_DYNAREC
#        include "codegen/codegen_allocator.h"
#    endif

#    ifndef CPUSAMP_HZ
#        define CPUSAMP_HZ 1000
#    endif

/*
 * Open-addressed counting tables. Fixed size and never resized, because the
 * sampling thread runs with the emulation thread SUSPENDED and must not touch
 * the CRT heap - if the emulation thread is stopped inside malloc holding the
 * heap lock, allocating here deadlocks the emulator.
 */
#    define CPUSAMP_TAB_BITS 16
#    define CPUSAMP_TAB_SIZE (1 << CPUSAMP_TAB_BITS)
#    define CPUSAMP_TAB_MASK (CPUSAMP_TAB_SIZE - 1)

typedef struct {
    uint64_t key;
    uint64_t count;
} samp_ent_t;

/*
 * Cumulative host-address table (never reset across windows), dumped in full
 * to a side file on every report so offline scripts can aggregate by function.
 */
static samp_ent_t samp_host_cum[CPUSAMP_TAB_SIZE];
static samp_ent_t samp_stub_cum[CPUSAMP_TAB_SIZE];

static samp_ent_t samp_host[CPUSAMP_TAB_SIZE];     /* RIP outside the code cache */
static samp_ent_t samp_guest[CPUSAMP_TAB_SIZE];    /* guest pc of the running block */
static samp_ent_t samp_stubaddr[CPUSAMP_TAB_SIZE]; /* RIP inside block 0 runtime */

static uint64_t samp_total;
static uint64_t samp_in_cache;
static uint64_t samp_stub;
static uint64_t samp_stale;
static uint64_t samp_elsewhere;
static uint64_t samp_dropped; /* table full */
static uint64_t samp_failed;  /* suspend or context read failed */

static HANDLE        samp_emu_thread;
static HANDLE        samp_thread;
static volatile LONG samp_stop;

static uint64_t
samp_hash(uint64_t k)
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
    uint32_t i = (uint32_t) (samp_hash(key) & CPUSAMP_TAB_MASK);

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

static DWORD WINAPI
samp_thread_fn(LPVOID unused)
{
    HANDLE        timer;
    LARGE_INTEGER due;

    (void) unused;

    timer = CreateWaitableTimerA(NULL, FALSE, NULL);
    if (!timer)
        return 0;

    due.QuadPart = -(LONGLONG) (10000000 / CPUSAMP_HZ);
    SetWaitableTimer(timer, &due, 1000 / CPUSAMP_HZ, NULL, NULL, FALSE);

    while (!samp_stop) {
        CONTEXT ctx;

        if (WaitForSingleObject(timer, 100) != WAIT_OBJECT_0)
            continue;

        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL;

        if (SuspendThread(samp_emu_thread) == (DWORD) -1) {
            samp_failed++;
            continue;
        }

        /*
         * Everything between here and ResumeThread runs with the emulation
         * thread stopped, so mem_blocks[] and codeblock[] cannot be mutated
         * underneath the lookup. Keep it to reads and arithmetic - no
         * allocation, no locks, no I/O.
         */
        if (GetThreadContext(samp_emu_thread, &ctx)) {
            uint64_t rip = (uint64_t) ctx.Rip;

            samp_total++;
#    ifdef USE_DYNAREC
            {
                uint32_t gpc = codegen_allocator_guest_pc_at((const void *) (uintptr_t) rip);

                if (gpc == CODEGEN_HOST_PC_ELSEWHERE) {
                    samp_elsewhere++;
                    samp_record(samp_host, rip);
                    samp_record(samp_host_cum, rip);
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
            samp_elsewhere++;
            samp_record(samp_host, rip);
            samp_record(samp_host_cum, rip);
#    endif
        } else
            samp_failed++;

        ResumeThread(samp_emu_thread);
    }

    CloseHandle(timer);
    return 0;
}

void
cpusamp_attach(void)
{
    HANDLE self;

    if (samp_thread)
        return;

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &self,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0))
        return;

    samp_emu_thread = self;
    samp_thread     = CreateThread(NULL, 0, samp_thread_fn, NULL, 0, NULL);

    if (samp_thread) {
        SetThreadPriority(samp_thread, THREAD_PRIORITY_ABOVE_NORMAL);
        pclog("cpusamp: sampling emulation thread at %d Hz\n", CPUSAMP_HZ);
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

void
cpusamp_report(FILE *f)
{
    static samp_ent_t sorted[CPUSAMP_TAB_SIZE];
    uint64_t          distinct_guest = 0;
    uint64_t          cum;

    if (!samp_total)
        return;

    fprintf(f, "  host sampling profile (%d Hz, %llu samples)\n",
            CPUSAMP_HZ, (unsigned long long) samp_total);
    fprintf(f, "    in generated code    %7.2f%%  (of which %.2f%% translated blocks,\n",
            100.0 * (double) samp_in_cache / (double) samp_total,
            100.0 * (double) (samp_in_cache - samp_stub - samp_stale) / (double) samp_total);
    fprintf(f, "                                    %.2f%% shared runtime, %.2f%% stale)\n",
            100.0 * (double) samp_stub / (double) samp_total,
            100.0 * (double) samp_stale / (double) samp_total);
    fprintf(f, "    everywhere else      %7.2f%%  (emulator C, kernel, drivers)\n",
            100.0 * (double) samp_elsewhere / (double) samp_total);
    if (samp_dropped || samp_failed)
        fprintf(f, "    lost: %llu table-full, %llu suspend/context failures\n",
                (unsigned long long) samp_dropped, (unsigned long long) samp_failed);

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
    }
#    endif

    /*
     * Hottest host addresses outside the cache, as offsets from module base.
     * Resolve offline with:
     *   objdump -p 86Box.exe | grep ImageBase       # call it B
     *   addr2line -f -C -e 86Box.exe $((0xB + offset))
     */
    memcpy(sorted, samp_host, sizeof(sorted));
    qsort(sorted, CPUSAMP_TAB_SIZE, sizeof(samp_ent_t), samp_cmp);
    if (sorted[0].count) {
        uint64_t base = (uint64_t) (uintptr_t) GetModuleHandleA(NULL);

        fprintf(f, "\n    hottest addresses outside the code cache (offset from module base)\n");
        cum = 0;
        for (int i = 0; i < 30 && sorted[i].count; i++) {
            uint64_t k = sorted[i].key;

            cum += sorted[i].count;
            if (k >= base)
                fprintf(f, "      +%012llx  %7.2f%% %7.2f%%\n",
                        (unsigned long long) (k - base),
                        100.0 * (double) sorted[i].count / (double) samp_elsewhere,
                        100.0 * (double) cum / (double) samp_elsewhere);
            else
                fprintf(f, "      abs %012llx %7.2f%% %7.2f%%  (outside the main image)\n",
                        (unsigned long long) k,
                        100.0 * (double) sorted[i].count / (double) samp_elsewhere,
                        100.0 * (double) cum / (double) samp_elsewhere);
        }
    }
    fprintf(f, "\n");

    /*
     * Whole-run cumulative host profile, rewritten every report so the file is
     * complete even if the emulator is killed by a benchmark harness.
     */
    {
        const char *path = getenv("CPUSAMP_HOSTFILE");
        FILE       *hf   = fopen(path ? path : "86box_hostsamples.txt", "w");

        if (hf) {
            uint64_t base = (uint64_t) (uintptr_t) GetModuleHandleA(NULL);

            fprintf(hf, "# offset-from-module-base  samples\n");
            fprintf(hf, "# module base %016llx\n", (unsigned long long) base);
            for (int i = 0; i < CPUSAMP_TAB_SIZE; i++)
                if (samp_host_cum[i].count && (samp_host_cum[i].key >= base))
                    fprintf(hf, "%llx %llu\n",
                            (unsigned long long) (samp_host_cum[i].key - base),
                            (unsigned long long) samp_host_cum[i].count);
            fclose(hf);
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
    memset(samp_host, 0, sizeof(samp_host));
    memset(samp_guest, 0, sizeof(samp_guest));
    memset(samp_stubaddr, 0, sizeof(samp_stubaddr));
    samp_total = samp_in_cache = samp_stub = samp_stale = samp_elsewhere = 0;
    samp_dropped = samp_failed = 0;
}

#endif /* ENABLE_CPU_SAMPLER && _WIN32 */
