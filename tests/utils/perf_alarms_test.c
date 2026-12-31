/*
 * Unit tests for the pure performance alarm evaluator (src/perf_alarms.c).
 * Uses explicit runtime checks (never compiled out under -DNDEBUG).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <86box/perf_capture.h>

static int g_checks_run = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks_run++;                                                          \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

static int
has_alarm(const perf_alarm_t *alarms, int n, const char *code, perf_alarm_sev_t sev)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(alarms[i].code, code) == 0 && alarms[i].severity == sev)
            return 1;
    }
    return 0;
}

static void
test_healthy_zero_alarms(void)
{
    perf_alarm_input_t in;
    memset(&in, 0, sizeof(in));
    in.dynarec_enabled       = 1;
    /* Default Windows installs do not hold SeLockMemoryPrivilege; must not alarm. */
    in.lp_recorded           = 1;
    in.lp_priv_granted       = 0;
    in.lp_alloc_ok           = 0;
    in.radeon_seen           = 1;
    in.radeon_vk_active      = 1;
    in.wall_s                = 10.0;
    in.timeline_samples      = 10;
    in.cpu_pct_p10           = 99;
    in.cpu_pct_p50           = 100;
    in.dyn_throttle_enabled  = 1;
    in.dyn_duty_avg_permille = 980;
    in.samp_total            = 5000;
    in.samp_active           = 4000;
    in.samp_stub             = 300;
    in.samp_active_host_c    = 800;
    in.rad_lines             = 5;
    in.rad_max_dt_p95_ms     = 17.2;
    in.rad_max_dt_max_ms     = 22.0;
    in.rad_max_vsync_gaps    = 0;
    in.rad_max_vram_syncs    = 12;

    perf_alarm_t alarms[24];
    int          n = perf_evaluate_alarms(&in, alarms, 24);
    CHECK(n == 0);
}

static void
test_smooth_30fps_and_lp_fragmented(void)
{
    perf_alarm_input_t in;
    memset(&in, 0, sizeof(in));
    in.dynarec_enabled    = 1;
    in.radeon_seen        = 1;
    in.radeon_vk_active   = 1;
    in.rad_lines          = 4;
    /* Smooth 30 FPS game: ~34 ms frames, 2 VSync gaps — must not false-alarm. */
    in.rad_max_dt_p95_ms  = 34.5;
    in.rad_max_dt_max_ms  = 42.0;
    in.rad_max_vsync_gaps = 2;
    in.rad_max_vram_syncs = 80;

    perf_alarm_t alarms[24];
    int          n = perf_evaluate_alarms(&in, alarms, 24);
    CHECK(n == 0);

    /* Moderate hitch -> WARN, not CRIT. */
    in.rad_max_dt_max_ms = 92.0;
    n                    = perf_evaluate_alarms(&in, alarms, 24);
    CHECK(n == 1);
    CHECK(has_alarm(alarms, n, "RADEON_FRAME_SPIKE", PERF_ALARM_WARN));

    /* Granted Large Pages privilege with 4 KB fallback -> WARN. */
    in.lp_recorded     = 1;
    in.lp_priv_granted = 1;
    in.lp_alloc_ok     = 0;
    n                  = perf_evaluate_alarms(&in, alarms, 24);
    CHECK(n == 2);
    CHECK(has_alarm(alarms, n, "LARGE_PAGES_FRAGMENTED", PERF_ALARM_WARN));
}

static void
test_runtime_and_static_alarms(void)
{
    perf_alarm_input_t in;
    memset(&in, 0, sizeof(in));
    in.dynarec_enabled           = 1;
    in.power_plan_throttling     = 1;
    in.power_plan_name           = "Balanced";
    in.lp_recorded               = 1;
    in.lp_priv_granted           = 1;
    in.lp_alloc_ok               = 0;
    in.wall_s                    = 5.0;
    in.timeline_samples          = 5;
    in.cpu_pct_p10               = 62;
    in.cpu_pct_p50               = 74;
    in.dyn_throttle_enabled      = 1;
    in.dyn_duty_avg_permille     = 640;
    in.samp_total                = 2000;
    in.samp_active               = 1800;
    in.samp_stub                 = 500;
    in.samp_active_host_c        = 950;
    in.samp_dropped              = 80;
    in.busiest_worker_pct        = 91.5;
    in.busiest_worker_name       = "radeon_vk";
    in.rad_lines                 = 3;
    in.rad_max_dt_p95_ms         = 55.0;
    in.rad_max_dt_max_ms         = 168.5;
    in.rad_max_vsync_gaps        = 14;
    in.rad_max_vram_syncs        = 820;
    in.prof_blocks_executed      = 100000;
    in.prof_blocks_compiled      = 95000;
    in.prof_hash_miss            = 32000;
    in.prof_direct_unlinks_xpage = 35000;

    perf_alarm_t alarms[24];
    int          n = perf_evaluate_alarms(&in, alarms, 24);
    CHECK(n == 13);
    CHECK(has_alarm(alarms, n, "HOST_POWER_THROTTLE", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "LARGE_PAGES_FRAGMENTED", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "CPU_RATE_BELOW_REALTIME", PERF_ALARM_CRIT));
    CHECK(has_alarm(alarms, n, "DYNAMIC_CLOCK_CLAMPED", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "SAMPLER_DATA_LOSS", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "HOST_C_OVERHEAD_HIGH", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "JIT_STUB_OVERHEAD_HIGH", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "WORKER_THREAD_SATURATED", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "RADEON_FRAME_SPIKE", PERF_ALARM_CRIT));
    CHECK(has_alarm(alarms, n, "RADEON_VRAM_RESYNC_HIGH", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "DYNAREC_COMPILE_THRASH", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "DYNAREC_HASH_MISS_HIGH", PERF_ALARM_WARN));
    CHECK(has_alarm(alarms, n, "XPAGE_UNLINK_STORM", PERF_ALARM_WARN));
}

static void
test_radeon_line_parser(void)
{
    const char *line1 =
        "RADEON PERF(60v): pf=60 fl=60(sub=60) dr=412(vbh=390,vs=612) tup=4 "
        "upc=0(i=0,d=0,o=0,p=0) fcc=0 upz=0 fcz=0 lut=0 vk=3.2ms(w=0.4) "
        "rb=0.0ms rec=1.1ms(w=0.2) draw=0.8ms upk=0.0ms cp=0.3ms mmr=2(0x1400) "
        "hd=0KB dt=16.7/28.4/64.2ms(vg=4,h=1)";
    const char *line2 =
        "RADEON PERF(60v): pf=60 fl=60(sub=60) dr=380(vbh=360,vs=120) tup=2 "
        "dt=16.7/22.1/95.5ms(vg=7,h=2)";

    double   max_p95 = 0.0, max_max = 0.0;
    int      max_vg = 0;
    uint32_t max_vs = 0;

    perf_parse_radeon_line_extremes(line1, &max_p95, &max_max, &max_vg, &max_vs);
    perf_parse_radeon_line_extremes(line2, &max_p95, &max_max, &max_vg, &max_vs);
    CHECK(fabs(max_p95 - 28.4) < 0.01);
    CHECK(fabs(max_max - 95.5) < 0.01);
    CHECK(max_vg == 7);
    CHECK(max_vs == 612u);
}

int
main(void)
{
    test_healthy_zero_alarms();
    test_smooth_30fps_and_lp_fragmented();
    test_runtime_and_static_alarms();
    test_radeon_line_parser();
    printf("perf_alarms_test: ALL 4 SUITES PASSED (%d checks)\n", g_checks_run);
    return 0;
}
