/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Emulation-thread throughput counters, subsystem telemetry,
 *          in-process A/B harness, and multi-thread callstack sampling
 *          profiler.
 *
 *          Everything here compiles to nothing unless ENABLE_CPU_PROFILER
 *          or ENABLE_CPU_SAMPLER is defined (CMake: -DCPU_PROFILER=ON /
 *          -DCPU_SAMPLER=ON), so a default build is unaffected.
 */
#ifndef EMU_CPU_PROFILE_H
#define EMU_CPU_PROFILE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cpusamp_metrics_t {
    uint64_t total_samples;
    uint64_t active_samples;
    uint64_t jit_samples;
    uint64_t stub_samples;
    uint64_t stale_samples;
    uint64_t active_host_c_samples;
    uint64_t os_wait_samples;
    uint64_t dropped_samples;
    uint64_t stack_dropped_samples;
    uint64_t failed_samples;
    double   busiest_worker_pct;
    char     busiest_worker_name[32];
} cpusamp_metrics_t;

#if defined(_WIN32) && (defined(__amd64__) || defined(_M_X64))
extern void cpusamp_attach(void); /* call from the emulation thread */
extern void cpusamp_stop(void);
extern void cpusamp_report(FILE *f);
extern void cpusamp_reset(void);
extern void cpusamp_reset_all(void);
extern void cpusamp_set_paused(int paused);
extern int  cpusamp_register_thread(const char *name);
extern void cpusamp_unregister_thread(int slot);
extern int  cpusamp_dump_dir(const char *dir);
extern void cpusamp_summary_json(char *buf, size_t bufsz);
/* On-demand capture & self-symbolized report (zero overhead when idle). */
extern int  cpusamp_capture_start(int hz);
extern void cpusamp_capture_stop(void);
extern int  cpusamp_get_metrics(cpusamp_metrics_t *out);
extern void cpusamp_write_symbolized_report(FILE *f);
extern void cpusamp_get_pe_build_id(uint32_t *out_timestamp, uint32_t *out_image_size);
#else
static __inline void cpusamp_attach(void) { }
static __inline void cpusamp_stop(void) { }
static __inline void cpusamp_report(FILE *f) { (void) f; }
static __inline void cpusamp_reset(void) { }
static __inline void cpusamp_reset_all(void) { }
static __inline void cpusamp_set_paused(int paused) { (void) paused; }
static __inline int  cpusamp_register_thread(const char *name) { (void) name; return -1; }
static __inline void cpusamp_unregister_thread(int slot) { (void) slot; }
static __inline int  cpusamp_dump_dir(const char *dir) { (void) dir; return 0; }
static __inline void cpusamp_summary_json(char *buf, size_t bufsz)
{
    if (buf && bufsz)
        buf[0] = '\0';
}
static __inline int  cpusamp_capture_start(int hz) { (void) hz; return 0; }
static __inline void cpusamp_capture_stop(void) { }
static __inline int  cpusamp_get_metrics(cpusamp_metrics_t *out)
{
    if (out)
        memset(out, 0, sizeof(*out));
    return 0;
}
static __inline void cpusamp_write_symbolized_report(FILE *f) { (void) f; }
static __inline void cpusamp_get_pe_build_id(uint32_t *out_timestamp, uint32_t *out_image_size)
{
    if (out_timestamp)
        *out_timestamp = 0;
    if (out_image_size)
        *out_image_size = 0;
}
#endif

#ifdef ENABLE_CPU_PROFILER

#    include <stdint.h>

typedef struct cpuprof_state_t {
    /* Dynarec accounting. */
    uint64_t blocks_executed;
    uint64_t blocks_compiled;
    uint64_t blocks_marked;
    uint64_t hash_miss;

    /* Block reclamation path breakdown. */
    uint64_t reclaim_dirty;
    uint64_t reclaim_purge;
    uint64_t reclaim_clock;

    /* Subsystem telemetry (cold-path counters). */
    uint64_t mmu_walks;
    uint64_t direct_patches;
    uint64_t direct_unlinks_xpage;
    uint64_t direct_unlinks_target;

    /* Emulated guest cycles (window and cumulative for fixed-workload anchoring). */
    uint64_t guest_cycles;
    uint64_t guest_cycles_total;

    /* Configured emulated clock, so the report can show achieved vs target. */
    uint64_t target_hz;

    int enabled;
} cpuprof_state_t;

extern cpuprof_state_t cpuprof;

/*
 * A/B arm, flipped at every report window when CPUPROF_AB=1 (or controlled
 * directly via automation `prof ab A|B|off`).
 */
extern int cpuprof_ab_arm;

extern void cpuprof_init(void);
extern void cpuprof_close(void);
/* Called once per emulated quantum from pc_run(); emits a report on its own schedule. */
extern void cpuprof_frame(void);
/* Force a report now. */
extern void cpuprof_report(void);
/* Reset window + cumulative counters and sampler tables (for automation). */
extern void cpuprof_reset_all(void);
/* Control A/B arm manually (-1 = disable AB mode, 0 = arm A, 1 = arm B). */
extern void cpuprof_set_ab(int arm);
/* Dump detailed files (if dir != NULL) and format JSON summary into buf. */
extern void cpuprof_dump_json(char *buf, size_t bufsz, const char *dir);

/* Non-zero when CPUPROF_UNTHROTTLE=1: run flat out so MHz reports raw throughput. */
extern int cpuprof_unthrottle(void);

#    define CPUPROF_COUNT(field, n) (cpuprof.field += (n))
#    define CPUPROF_SET(field, v)   (cpuprof.field = (v))

#else /* !ENABLE_CPU_PROFILER */

#    define CPUPROF_COUNT(field, n) ((void) 0)
#    define CPUPROF_SET(field, v)   ((void) 0)

static __inline void cpuprof_init(void) { }
static __inline void cpuprof_close(void) { }
static __inline void cpuprof_frame(void) { }
static __inline void cpuprof_report(void) { }
static __inline void cpuprof_reset_all(void) { }
static __inline void cpuprof_set_ab(int arm) { (void) arm; }
static __inline void cpuprof_dump_json(char *buf, size_t bufsz, const char *dir)
{
    (void) dir;
    if (buf && bufsz)
        buf[0] = '\0';
}
static __inline int  cpuprof_unthrottle(void) { return 0; }

#endif /* ENABLE_CPU_PROFILER */

#ifdef __cplusplus
}
#endif

#endif /* EMU_CPU_PROFILE_H */
