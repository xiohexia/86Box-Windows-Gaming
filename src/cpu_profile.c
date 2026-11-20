/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Emulation-thread throughput counters and in-process A/B harness.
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

    env       = getenv("CPUPROF_FILE");
    prof_file = fopen((env && env[0]) ? env : "86box_cpuprof.log", "w");

    if (prof_file != NULL) {
        fprintf(prof_file,
                "86Box emulation-thread profiler (counters-only, interval %u ms)\n\n",
                report_interval);
        fflush(prof_file);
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
    fprintf(prof_file, "    emulated cycles      %12.2f MHz effective\n\n",
            secs > 0.0 ? (achieved / 1000000.0) : 0.0);

    /* Host-level sampling, if built in. */
    cpusamp_report(prof_file);

    fprintf(prof_file, "\n");
    fflush(prof_file);

    /* Reset the window. */
    cpuprof.blocks_executed = 0;
    cpuprof.blocks_compiled = 0;
    cpuprof.blocks_marked   = 0;
    cpuprof.hash_miss       = 0;
    cpuprof.reclaim_dirty   = 0;
    cpuprof.reclaim_purge   = 0;
    cpuprof.reclaim_clock   = 0;
    cpuprof.guest_cycles    = 0;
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

    if (!cpuprof.enabled)
        return;

    now_ms = plat_get_ticks();
    if ((now_ms - last_report_ms) >= report_interval)
        cpuprof_report();
}

#endif /* ENABLE_CPU_PROFILER */
