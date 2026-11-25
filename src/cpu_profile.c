/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Emulation-thread throughput counters, subsystem telemetry,
 *          automation-controlled profiling, and in-process A/B harness.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/plat.h>
#include <86box/cpu_profile.h>

#ifdef ENABLE_CPU_PROFILER

cpuprof_state_t cpuprof;
int             cpuprof_ab_arm  = 1;
static int      cpuprof_ab_mode = 0;

static FILE    *prof_file       = NULL;
static uint32_t last_report_ms  = 0;
static uint32_t report_interval = 5000;
static uint64_t report_start_ns = 0;

int
cpuprof_unthrottle(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *env = getenv("CPUPROF_UNTHROTTLE");
        cached          = (env && env[0] && (env[0] != '0'));
    }
    return cached;
}

void
cpuprof_init(void)
{
    const char *env;

    memset(&cpuprof, 0, sizeof(cpuprof));

    env             = getenv("CPUPROF_AB");
    cpuprof_ab_mode = (env != NULL && atoi(env) != 0);
    cpuprof_ab_arm  = 1;

    env = getenv("CPUPROF_INTERVAL");
    if (env != NULL) {
        int secs = atoi(env);
        if (secs > 0)
            report_interval = (uint32_t) secs * 1000;
    }

    env = getenv("CPUPROF_FILE");
    if (env && env[0]) {
        prof_file = fopen(env, "w");
        if (prof_file != NULL) {
            fprintf(prof_file,
                    "86Box emulation-thread profiler (counters + callstack sampler, interval %u ms)\n\n",
                    report_interval);
            fflush(prof_file);
        }
    }

    cpuprof.enabled = 1;
    report_start_ns = plat_get_ns();
    last_report_ms  = plat_get_ticks();
}

void
cpuprof_close(void)
{
    cpusamp_stop();
    if (prof_file != NULL) {
        cpuprof_report();
        fclose(prof_file);
        prof_file = NULL;
    }
    cpuprof.enabled = 0;
}

static void
cpuprof_clear_window_counters(void)
{
    cpuprof.blocks_executed       = 0;
    cpuprof.blocks_compiled       = 0;
    cpuprof.blocks_marked         = 0;
    cpuprof.hash_miss             = 0;
    cpuprof.reclaim_dirty         = 0;
    cpuprof.reclaim_purge         = 0;
    cpuprof.reclaim_clock         = 0;
    cpuprof.mmu_walks             = 0;
    cpuprof.direct_patches        = 0;
    cpuprof.direct_unlinks_xpage  = 0;
    cpuprof.direct_unlinks_target = 0;
    cpuprof.guest_cycles          = 0;
}

void
cpuprof_reset_all(void)
{
    if (!cpuprof.enabled)
        cpuprof_init();
    cpuprof_clear_window_counters();
    cpuprof.guest_cycles_total = 0;
    cpusamp_reset_all();
    report_start_ns = plat_get_ns();
    last_report_ms  = plat_get_ticks();
}

void
cpuprof_set_ab(int arm)
{
    if (arm < 0) {
        cpuprof_ab_mode = 0;
        cpuprof_ab_arm  = 1;
    } else {
        cpuprof_ab_mode = 0;
        cpuprof_ab_arm  = arm ? 1 : 0;
    }
}

void
cpuprof_dump_json(char *buf, size_t bufsz, const char *dir)
{
    uint64_t now_ns   = plat_get_ns();
    double   secs     = (double) (now_ns - report_start_ns) / 1e9;
    double   achieved = (secs > 0.0) ? ((double) cpuprof.guest_cycles / secs) : 0.0;
    size_t   pos      = 0;
    char     sbuf[1024];

    if (dir && dir[0])
        cpusamp_dump_dir(dir);

    sbuf[0] = '\0';
    cpusamp_summary_json(sbuf, sizeof(sbuf));

    pos += (size_t) snprintf(buf + pos, bufsz - pos,
                             "\"wall_s\":%.3f,\"target_mhz\":%.1f,\"achieved_mhz\":%.2f,"
                             "\"guest_cycles\":%llu,\"guest_cycles_total\":%llu,"
                             "\"blocks_executed\":%llu,\"blocks_compiled\":%llu,\"blocks_marked\":%llu,"
                             "\"hash_miss\":%llu,"
                             "\"reclaim_dirty\":%llu,\"reclaim_purge\":%llu,\"reclaim_clock\":%llu,"
                             "\"mmu_walks\":%llu,\"direct_patches\":%llu,"
                             "\"direct_unlinks_xpage\":%llu,\"direct_unlinks_target\":%llu,"
                             "\"ab_arm\":\"%s\"",
                             secs,
                             (double) cpuprof.target_hz / 1e6,
                             achieved / 1e6,
                             (unsigned long long) cpuprof.guest_cycles,
                             (unsigned long long) cpuprof.guest_cycles_total,
                             (unsigned long long) cpuprof.blocks_executed,
                             (unsigned long long) cpuprof.blocks_compiled,
                             (unsigned long long) cpuprof.blocks_marked,
                             (unsigned long long) cpuprof.hash_miss,
                             (unsigned long long) cpuprof.reclaim_dirty,
                             (unsigned long long) cpuprof.reclaim_purge,
                             (unsigned long long) cpuprof.reclaim_clock,
                             (unsigned long long) cpuprof.mmu_walks,
                             (unsigned long long) cpuprof.direct_patches,
                             (unsigned long long) cpuprof.direct_unlinks_xpage,
                             (unsigned long long) cpuprof.direct_unlinks_target,
                             cpuprof_ab_arm ? "B" : "A");

    if (sbuf[0] && (pos + 2 < bufsz))
        snprintf(buf + pos, bufsz - pos, ",%s", sbuf);
}

void
cpuprof_report(void)
{
    uint64_t now_ns  = plat_get_ns();
    uint32_t now_ms  = plat_get_ticks();
    double   secs;
    double   wall_ms;
    double   achieved;

    if (prof_file == NULL)
        return;

    secs    = (double) (now_ns - report_start_ns) / 1e9;
    wall_ms = (double) (now_ms - last_report_ms);
    if (secs <= 0.0)
        secs = wall_ms / 1000.0;

    fprintf(prof_file, "================ %.2f s of emulation thread ================\n",
            secs);
    fprintf(prof_file, "(wall clock over the same span: %.2f s)\n", wall_ms / 1000.0);

    achieved = (secs > 0.0) ? ((double) cpuprof.guest_cycles / secs) : 0.0;
    if (cpuprof_ab_mode)
        fprintf(prof_file, "AB arm: %s\n", cpuprof_ab_arm ? "B" : "A");
    fprintf(prof_file, "target %.1f MHz, sustained %.1f MHz (%.1f%% of target)\n",
            (double) cpuprof.target_hz / 1000000.0, achieved / 1000000.0,
            cpuprof.target_hz ? (100.0 * achieved / (double) cpuprof.target_hz) : 0.0);
    fprintf(prof_file, "cumulative emulated cycles %llu\n\n",
            (unsigned long long) cpuprof.guest_cycles_total);

    /* Dynarec counters. */
    fprintf(prof_file, "  dynarec\n");
    fprintf(prof_file, "    blocks dispatched    %12.0f /s  (C loop entries; linked hops do not increment)\n",
            secs > 0.0 ? (double) cpuprof.blocks_executed / secs : 0.0);
    fprintf(prof_file, "    blocks compiled      %12.0f /s\n",
            secs > 0.0 ? (double) cpuprof.blocks_compiled / secs : 0.0);
    fprintf(prof_file, "    blocks marked        %12.0f /s  (tier-1 mark pass)\n",
            secs > 0.0 ? (double) cpuprof.blocks_marked / secs : 0.0);
    if (cpuprof.blocks_compiled)
        fprintf(prof_file, "    marks per compile    %12.2f\n",
                (double) cpuprof.blocks_marked / (double) cpuprof.blocks_compiled);
    if (cpuprof.blocks_executed)
        fprintf(prof_file, "    dispatch hash miss   %12.2f%%  (fell back to page tree)\n",
                100.0 * (double) cpuprof.hash_miss / (double) cpuprof.blocks_executed);
    if (cpuprof.reclaim_dirty || cpuprof.reclaim_purge || cpuprof.reclaim_clock) {
        uint64_t total_rec = cpuprof.reclaim_dirty + cpuprof.reclaim_purge + cpuprof.reclaim_clock;
        fprintf(prof_file, "    reclamations         %12.0f /s  (dirty %.1f%%, purge %.1f%%, clock %.1f%%)\n",
                secs > 0.0 ? (double) total_rec / secs : 0.0,
                100.0 * (double) cpuprof.reclaim_dirty / (double) total_rec,
                100.0 * (double) cpuprof.reclaim_purge / (double) total_rec,
                100.0 * (double) cpuprof.reclaim_clock / (double) total_rec);
    }
    if (cpuprof.mmu_walks || cpuprof.direct_patches || cpuprof.direct_unlinks_xpage || cpuprof.direct_unlinks_target) {
        fprintf(prof_file, "    mmu page walks       %12.0f /s\n",
                secs > 0.0 ? (double) cpuprof.mmu_walks / secs : 0.0);
        fprintf(prof_file, "    direct chain         %12.0f patch/s, %.0f xpage-unlink/s, %.0f tgt-unlink/s\n",
                secs > 0.0 ? (double) cpuprof.direct_patches / secs : 0.0,
                secs > 0.0 ? (double) cpuprof.direct_unlinks_xpage / secs : 0.0,
                secs > 0.0 ? (double) cpuprof.direct_unlinks_target / secs : 0.0);
    }
    fprintf(prof_file, "    emulated cycles      %12.2f MHz effective\n\n",
            secs > 0.0 ? (achieved / 1000000.0) : 0.0);

    /* Host-level sampling, if built in. */
    cpusamp_report(prof_file);

    fprintf(prof_file, "\n");
    fflush(prof_file);

    /* Reset the window. */
    cpuprof_clear_window_counters();
    cpusamp_reset();

    /* Flip AFTER reporting so a window's numbers match the arm printed in its header. */
    if (cpuprof_ab_mode)
        cpuprof_ab_arm = !cpuprof_ab_arm;

    report_start_ns = plat_get_ns();
    last_report_ms  = now_ms;
}

void
cpuprof_frame(void)
{
    static int started = 0;
    uint32_t   now_ms;

    if (!started) {
        started = 1;
        cpuprof_init();
    }

    if (!cpuprof.enabled || !prof_file)
        return;

    now_ms = plat_get_ticks();
    if ((now_ms - last_report_ms) >= report_interval)
        cpuprof_report();
}

#endif /* ENABLE_CPU_PROFILER */
