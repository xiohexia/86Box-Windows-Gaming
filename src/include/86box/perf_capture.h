/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Zero-overhead-when-idle performance profile capture & diagnostics
 *          bundle generator (Tools -> Performance Profile... / --perf-capture).
 */
#ifndef EMU_PERF_CAPTURE_H
#define EMU_PERF_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct perf_capture_status_t {
    int      active;
    int      elapsed_sec;
    int      target_sec;       /* 0 = manual stop */
    int      last_cpu_pct;
    int      min_cpu_pct;
    int      max_cpu_pct;
    int      samples_1s;
    int      radeon_lines;
    int      has_completed;
    char     last_path[512];
} perf_capture_status_t;

typedef enum perf_alarm_sev_t {
    PERF_ALARM_WARN = 0,
    PERF_ALARM_CRIT = 1
} perf_alarm_sev_t;

typedef struct perf_alarm_t {
    perf_alarm_sev_t severity;
    const char      *code;
    char             detail[224];
} perf_alarm_t;

typedef struct perf_alarm_input_t {
    /* Static host/VM configuration */
    int         dynarec_enabled;
    int         force_interpreter;
    int         software_renderer;
    int         power_plan_throttling;
    const char *power_plan_name;
    int         lp_recorded;
    int         lp_priv_granted;
    int         lp_alloc_ok;
    int         is_rdp;
    int         radeon_seen;
    int         radeon_vk_active;
    int         bus_mouse_active;
    const char *bus_mouse_name;

    /* Runtime emulation rate timeline */
    double      wall_s;
    int         timeline_samples;
    int         cpu_pct_p10;
    int         cpu_pct_p50;
    int         dyn_throttle_enabled;
    int         dyn_duty_avg_permille;

    /* Sampler telemetry (all zero when unavailable) */
    uint64_t    samp_total;
    uint64_t    samp_active;
    uint64_t    samp_stub;
    uint64_t    samp_active_host_c;
    uint64_t    samp_dropped;
    uint64_t    samp_failed;
    double      busiest_worker_pct;
    const char *busiest_worker_name;

    /* Radeon PERF(60v) parsed extremes (zero when no lines) */
    int         rad_lines;
    double      rad_max_dt_p95_ms;
    double      rad_max_dt_max_ms;
    int         rad_max_vsync_gaps;
    uint32_t    rad_max_vram_syncs;

    /* Optional ENABLE_CPU_PROFILER counters (zero when disabled) */
    uint64_t    prof_blocks_executed;
    uint64_t    prof_blocks_compiled;
    uint64_t    prof_hash_miss;
    uint64_t    prof_direct_unlinks_xpage;
} perf_alarm_input_t;

/* Pure performance alarm evaluator (no IO, clocks, or globals). */
extern int  perf_evaluate_alarms(const perf_alarm_input_t *in,
                                 perf_alarm_t *out, int max_out);

/* Parse a RADEON PERF(60v) telemetry line into dt/vsync/vram extremes. */
extern void perf_parse_radeon_line_extremes(const char *line,
                                            double *max_p95_ms,
                                            double *max_max_ms,
                                            int *max_vg,
                                            uint32_t *max_vs);

/* Fast check used by Radeon VSync & speed tick (zero overhead when idle). */
extern int  perf_capture_is_active(void);

/* Telemetry hooks (called once at init or only when capture is active). */
extern void perf_capture_record_large_pages(int priv_granted, int alloc_ok);
extern void perf_capture_record_radeon_vk_info(const char *gpu_name, uint32_t api_ver,
                                               uint32_t drv_ver, int active);
extern void perf_capture_record_radeon_line(const char *line);
extern void perf_capture_on_speed_sample(int speed_percent);

/* CLI / startup integration. */
extern void perf_capture_set_startup(int duration_secs, const char *out_path);
extern void perf_capture_close(void);

/* UI / programmatic capture control. */
extern int  perf_capture_start(int duration_secs, const char *out_path);
extern int  perf_capture_stop(char *out_path_buf, size_t out_sz);
extern void perf_capture_get_status(perf_capture_status_t *out);

#ifdef __cplusplus
}
#endif

#endif /* EMU_PERF_CAPTURE_H */
