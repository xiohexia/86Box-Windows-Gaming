/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Emulation-thread throughput counters, in-process A/B harness,
 *          and host-level 1 kHz RIP sampling profiler.
 *
 *          Everything here compiles to nothing unless ENABLE_CPU_PROFILER
 *          or ENABLE_CPU_SAMPLER is defined (CMake: -DCPU_PROFILER=ON /
 *          -DCPU_SAMPLER=ON), so a default build is unaffected.
 */
#ifndef EMU_CPU_PROFILE_H
#define EMU_CPU_PROFILE_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(ENABLE_CPU_SAMPLER) && defined(_WIN32)
extern void cpusamp_attach(void); /* call from the emulation thread */
extern void cpusamp_stop(void);
extern void cpusamp_report(FILE *f);
extern void cpusamp_reset(void);
#else
static __inline void cpusamp_attach(void) { }
static __inline void cpusamp_stop(void) { }
static __inline void cpusamp_report(FILE *f) { (void) f; }
static __inline void cpusamp_reset(void) { }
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

    /* Emulated guest cycles (window and cumulative for fixed-workload anchoring). */
    uint64_t guest_cycles;
    uint64_t guest_cycles_total;

    /* Configured emulated clock, so the report can show achieved vs target. */
    uint64_t target_hz;

    int enabled;
} cpuprof_state_t;

extern cpuprof_state_t cpuprof;

/*
 * A/B arm, flipped at every report window when CPUPROF_AB=1.
 * Alternating inside a single process eliminates cross-process layout/ASLR noise.
 */
extern int cpuprof_ab_arm;

extern void cpuprof_init(void);
extern void cpuprof_close(void);
/* Called once per emulated quantum from pc_run(); emits a report on its own schedule. */
extern void cpuprof_frame(void);
/* Force a report now. */
extern void cpuprof_report(void);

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
static __inline int  cpuprof_unthrottle(void) { return 0; }

#endif /* ENABLE_CPU_PROFILER */

#ifdef __cplusplus
}
#endif

#endif /* EMU_CPU_PROFILE_H */
