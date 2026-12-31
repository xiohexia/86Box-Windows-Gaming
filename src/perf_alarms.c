/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Pure performance alarm evaluator (no IO, clocks, or globals).
 *          Evaluates static host/VM config and runtime telemetry into
 *          typed [CRIT]/[WARN] alarm records for perf_capture reports.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <86box/perf_capture.h>

static void
perf_alarm_push(perf_alarm_t *out, int *cnt, int max_out,
                perf_alarm_sev_t sev, const char *code, const char *fmt, ...)
{
    if (!out || !cnt || *cnt >= max_out)
        return;

    perf_alarm_t *a = &out[(*cnt)++];
    a->severity     = sev;
    a->code         = code;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->detail, sizeof(a->detail), fmt, ap);
    va_end(ap);
}

void
perf_parse_radeon_line_extremes(const char *line,
                                double *max_p95_ms,
                                double *max_max_ms,
                                int *max_vg,
                                uint32_t *max_vs)
{
    if (!line)
        return;

    const char *dt = strstr(line, "dt=");
    if (dt) {
        double   d_avg = 0.0, d_p95 = 0.0, d_max = 0.0;
        unsigned vg = 0, h = 0;
        int      n  = sscanf(dt, "dt=%lf/%lf/%lfms(vg=%u,h=%u)",
                             &d_avg, &d_p95, &d_max, &vg, &h);
        if (n >= 3) {
            if (max_p95_ms && d_p95 > *max_p95_ms)
                *max_p95_ms = d_p95;
            if (max_max_ms && d_max > *max_max_ms)
                *max_max_ms = d_max;
            if (n >= 4 && max_vg && (int) vg > *max_vg)
                *max_vg = (int) vg;
        }
    }

    const char *vs = strstr(line, ",vs=");
    if (vs && max_vs) {
        unsigned v = 0;
        if (sscanf(vs, ",vs=%u", &v) == 1 && v > *max_vs)
            *max_vs = (uint32_t) v;
    }
}

int
perf_evaluate_alarms(const perf_alarm_input_t *in, perf_alarm_t *out, int max_out)
{
    if (!in || !out || max_out <= 0)
        return 0;

    int n = 0;

    /* 1. Static host & VM configuration alarms */
    if (!in->dynarec_enabled || in->force_interpreter) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_CRIT, "DYNAREC_DISABLED",
                        "Dynamic Recompiler is %s — CPU emulation will be 5-10x slower",
                        !in->dynarec_enabled ? "DISABLED in Settings -> CPU" : "FORCED TO INTERPRETER");
    }
    if (in->software_renderer) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "SOFTWARE_RENDERER",
                        "Display Renderer is Qt (Software) — high-res blitting hammers the host CPU; switch to OpenGL or Vulkan");
    }
    if (in->power_plan_throttling) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "HOST_POWER_THROTTLE",
                        "Host Power Plan is '%s' — CPUs often downclock during guest HLT idle slices; switch to High Performance",
                        (in->power_plan_name && in->power_plan_name[0]) ? in->power_plan_name : "Balanced/Power saver");
    }
    if (in->lp_recorded && in->lp_priv_granted && !in->lp_alloc_ok) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "LARGE_PAGES_FRAGMENTED",
                        "2 MB Large Pages privilege granted, but allocation fell back to 4 KB pages (fragmented RAM)");
    }
    if (in->is_rdp) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "RDP_SESSION",
                        "Running inside a Remote Desktop (RDP) session — GPU presentation / Vulkan acceleration may be degraded");
    }
    if (in->radeon_seen && !in->radeon_vk_active) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_CRIT, "RADEON_VK_FALLBACK",
                        "ATI Radeon Vulkan backend FAILED to initialize — 3D is running on CPU software fallback");
    }
    if (in->bus_mouse_active) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "BUS_MOUSE_IRQ",
                        "Bus Mouse is active ('%s') — high IRQ overhead on fast mouse moves; PS/2 200Hz is much lighter",
                        (in->bus_mouse_name && in->bus_mouse_name[0]) ? in->bus_mouse_name : "bus");
    }

    /* 2. Runtime emulation rate & dynamic clock scaling alarms */
    if (in->timeline_samples >= 3) {
        if (in->cpu_pct_p50 < 95) {
            perf_alarm_push(out, &n, max_out,
                            (in->cpu_pct_p50 < 80) ? PERF_ALARM_CRIT : PERF_ALARM_WARN,
                            "CPU_RATE_BELOW_REALTIME",
                            "Sustained emulation speed below 100%% (p50=%d%%, p10=%d%% over %d s)",
                            in->cpu_pct_p50, in->cpu_pct_p10, in->timeline_samples);
        } else if (in->cpu_pct_p10 < 85) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "CPU_RATE_DIPS",
                            "Periodic emulation dips (p10=%d%% while p50=%d%% over %d s)",
                            in->cpu_pct_p10, in->cpu_pct_p50, in->timeline_samples);
        }
    }
    if (in->dyn_throttle_enabled && in->dyn_duty_avg_permille > 0 && in->dyn_duty_avg_permille < 850) {
        perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "DYNAMIC_CLOCK_CLAMPED",
                        "Dynamic CPU Clock Scaling throttled guest CPU to %.1f%% avg duty — host could not sustain nominal clock",
                        (double) in->dyn_duty_avg_permille / 10.0);
    }

    /* 3. Sampler breakdown alarms (only when statistically meaningful) */
    if (in->samp_total >= 200u) {
        const double drop_pct = 100.0 * (double) in->samp_dropped / (double) in->samp_total;
        const double fail_pct = 100.0 * (double) in->samp_failed / (double) in->samp_total;
        if (drop_pct > 2.0 || fail_pct > 5.0) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "SAMPLER_DATA_LOSS",
                            "Callstack sampler lost samples (dropped=%.1f%%, suspend/ctx failed=%.1f%%)",
                            drop_pct, fail_pct);
        }
        if (in->dynarec_enabled && !in->force_interpreter && in->samp_active >= 100u) {
            const double host_c_pct = 100.0 * (double) in->samp_active_host_c / (double) in->samp_active;
            const double stub_pct   = 100.0 * (double) in->samp_stub / (double) in->samp_active;
            if (host_c_pct > 45.0) {
                perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "HOST_C_OVERHEAD_HIGH",
                                "%.1f%% of active emulation time spent in Host C/drivers outside JIT (check Top Host Functions)",
                                host_c_pct);
            }
            if (stub_pct > 20.0) {
                perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "JIT_STUB_OVERHEAD_HIGH",
                                "%.1f%% of active emulation time spent in shared JIT runtime stubs (TLB miss / link_rout / SMC)",
                                stub_pct);
            }
        }
        if (in->busiest_worker_pct >= 85.0 && in->busiest_worker_name && in->busiest_worker_name[0]) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "WORKER_THREAD_SATURATED",
                            "Background worker '%s' is %.1f%% active — may be pacing or stalling the emulation thread",
                            in->busiest_worker_name, in->busiest_worker_pct);
        }
    }

    /* 4. Radeon Vulkan 60-VSync frame-pacing & VRAM sync alarms.
       Thresholds tolerate smooth 25-30 FPS 3D titles (~33-40 ms frames, vg=2-3)
       and flag genuine pacing stutters/hitches instead. */
    if (in->rad_lines > 0) {
        const int is_crit = (in->rad_max_dt_max_ms > 150.0 || in->rad_max_vsync_gaps >= 12);
        const int is_warn = is_crit || (in->rad_max_dt_max_ms > 80.0)
                            || (in->rad_max_vsync_gaps >= 6)
                            || (in->rad_max_dt_p95_ms > 40.0 && in->rad_max_dt_max_ms > 60.0);
        if (is_warn) {
            perf_alarm_push(out, &n, max_out,
                            is_crit ? PERF_ALARM_CRIT : PERF_ALARM_WARN,
                            "RADEON_FRAME_SPIKE",
                            "Radeon frame pacing spike across %d window(s) (worst p95=%.1f ms, max=%.1f ms, max vg=%d)",
                            in->rad_lines, in->rad_max_dt_p95_ms, in->rad_max_dt_max_ms, in->rad_max_vsync_gaps);
        }
        if (in->rad_max_vram_syncs >= 500u) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "RADEON_VRAM_RESYNC_HIGH",
                            "High guest VRAM mirror re-sync rate (%u syncs / 60 vsyncs — dynamic vertex/texture upload churn)",
                            (unsigned) in->rad_max_vram_syncs);
        }
    }

    /* 5. Optional ENABLE_CPU_PROFILER dynarec counter alarms */
    if (in->wall_s >= 1.0 && in->prof_blocks_executed > 0u) {
        const double comp_per_s  = (double) in->prof_blocks_compiled / in->wall_s;
        const double xpage_per_s = (double) in->prof_direct_unlinks_xpage / in->wall_s;
        const double miss_pct    = 100.0 * (double) in->prof_hash_miss / (double) in->prof_blocks_executed;
        if (comp_per_s > 15000.0) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "DYNAREC_COMPILE_THRASH",
                            "High JIT recompile rate (%.0f blocks/s — SMC or code-cache pressure)", comp_per_s);
        }
        if (in->prof_blocks_executed >= 10000u && miss_pct > 25.0) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "DYNAREC_HASH_MISS_HIGH",
                            "Block hash miss rate is %.1f%% (%llu misses / %llu dispatches)",
                            miss_pct,
                            (unsigned long long) in->prof_hash_miss,
                            (unsigned long long) in->prof_blocks_executed);
        }
        if (xpage_per_s > 5000.0) {
            perf_alarm_push(out, &n, max_out, PERF_ALARM_WARN, "XPAGE_UNLINK_STORM",
                            "Cross-page direct-chain unlink storm (%.0f/s — heavy CR3/PDE churn)", xpage_per_s);
        }
    }

    return n;
}
