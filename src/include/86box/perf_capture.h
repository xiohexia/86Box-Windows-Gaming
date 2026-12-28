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
