/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Zero-overhead-when-idle performance profile capture & diagnostics
 *          bundle generator. Captures host environment (CPU, power plan,
 *          Large Pages, RDP, renderer, Vulkan GPU), sanitized VM config,
 *          per-second CPU % timeline, Radeon PERF(60v) telemetry, and
 *          self-symbolized 2 kHz multi-thread callstacks into a single
 *          shareable .txt report.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <windows.h>
#else
#    include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#    if defined(__GNUC__) || defined(__clang__)
#        include <cpuid.h>
#    endif
#endif

#include <86box/86box.h>
#include <86box/version.h>
#include <86box/device.h>
#include <86box/machine.h>
#include <86box/video.h>
#include <86box/renderdefs.h>
#include <86box/sound.h>
#include <86box/mouse.h>
#include <86box/network.h>
#include <86box/mem_fastmem.h>
#include <86box/plat.h>
#include <86box/runctl.h>
#include <86box/thread.h>
#include <86box/cpu_events.h>
#include <86box/cpu_profile.h>
#include <86box/perf_capture.h>
#include "cpu/cpu.h"

#define PERF_MAX_TIMELINE 360
#define PERF_MAX_RAD_LINES 64
#define PERF_RAD_LINE_LEN 288

typedef struct {
    int elapsed_ms;
    int cpu_pct;
    int duty_pm;
    int fps;
    int res_w;
    int res_h;
} perf_tick_t;

static volatile int g_perf_active = 0;
static mutex_t     *g_perf_lock   = NULL;

/* One-time host/device telemetry recorded during startup */
static int      g_lp_recorded     = 0;
static int      g_lp_priv_granted = 0;
static int      g_lp_alloc_ok     = 0;

static int      g_rad_seen        = 0;
static int      g_rad_vk_active   = 0;
static uint32_t g_rad_api_ver     = 0;
static uint32_t g_rad_drv_ver     = 0;
static char     g_rad_gpu_name[128];

/* Startup CLI capture config (--perf-capture <secs> [--perf-out <path>]) */
static int  g_startup_secs = 0;
static int  g_startup_armed = 0;
static char g_startup_out[512];

/* Active capture state */
static uint64_t    g_start_ms        = 0;
static int         g_target_secs     = 0;
static int         g_sample_hz       = 1000;
static int         g_has_completed   = 0;
static char        g_out_path[512];
static char        g_last_path[512];
static perf_tick_t g_timeline[PERF_MAX_TIMELINE];
static int         g_timeline_cnt    = 0;
static int         g_last_cpu_pct    = -1;
static int         g_min_cpu_pct     = 999;
static int         g_max_cpu_pct     = 0;
static char        g_rad_lines[PERF_MAX_RAD_LINES][PERF_RAD_LINE_LEN];
static int         g_rad_line_cnt    = 0;
static int         g_rad_line_dropped = 0;

static void
perf_lock_acquire(void)
{
    if (!g_perf_lock)
        g_perf_lock = thread_create_mutex();
    if (g_perf_lock)
        thread_wait_mutex(g_perf_lock);
}

static void
perf_lock_release(void)
{
    if (g_perf_lock)
        thread_release_mutex(g_perf_lock);
}

int
perf_capture_is_active(void)
{
    return g_perf_active != 0;
}

void
perf_capture_record_large_pages(int priv_granted, int alloc_ok)
{
    g_lp_recorded = 1;
    if (priv_granted)
        g_lp_priv_granted = 1;
    if (alloc_ok)
        g_lp_alloc_ok = 1;
}

void
perf_capture_record_radeon_vk_info(const char *gpu_name, uint32_t api_ver,
                                   uint32_t drv_ver, int active)
{
    g_rad_seen      = 1;
    g_rad_vk_active = active ? 1 : 0;
    g_rad_api_ver   = api_ver;
    g_rad_drv_ver   = drv_ver;
    if (gpu_name && gpu_name[0])
        snprintf(g_rad_gpu_name, sizeof(g_rad_gpu_name), "%s", gpu_name);
    else
        g_rad_gpu_name[0] = '\0';
}

void
perf_capture_record_radeon_line(const char *line)
{
    if (!g_perf_active || !line || !line[0])
        return;

    perf_lock_acquire();
    if (g_perf_active) {
        if (g_rad_line_cnt < PERF_MAX_RAD_LINES) {
            snprintf(g_rad_lines[g_rad_line_cnt], PERF_RAD_LINE_LEN, "%s", line);
            /* Strip trailing newline(s) */
            size_t len = strlen(g_rad_lines[g_rad_line_cnt]);
            while (len > 0 && (g_rad_lines[g_rad_line_cnt][len - 1] == '\n'
                               || g_rad_lines[g_rad_line_cnt][len - 1] == '\r'))
                g_rad_lines[g_rad_line_cnt][--len] = '\0';
            g_rad_line_cnt++;
        } else {
            g_rad_line_dropped++;
        }
    }
    perf_lock_release();
}

void
perf_capture_set_startup(int duration_secs, const char *out_path)
{
    g_startup_secs  = (duration_secs > 0) ? duration_secs : 15;
    g_startup_armed = 1;
    if (out_path && out_path[0])
        snprintf(g_startup_out, sizeof(g_startup_out), "%s", out_path);
    else
        g_startup_out[0] = '\0';
}

/* ------------------------------------------------------------------ */
/* Host Environment Helpers                                            */
/* ------------------------------------------------------------------ */
static void
detect_cpu_brand_and_isa(char *brand, size_t brand_sz, char *isa, size_t isa_sz)
{
    snprintf(brand, brand_sz, "Unknown CPU");
    snprintf(isa, isa_sz, "unknown");

#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    unsigned int max_ext = __get_cpuid_max(0x80000000u, NULL);
    if (max_ext >= 0x80000004u) {
        char raw[49];
        memset(raw, 0, sizeof(raw));
        for (unsigned int i = 0; i < 3u; i++) {
            __get_cpuid(0x80000002u + i, &eax, &ebx, &ecx, &edx);
            memcpy(raw + i * 16u + 0u, &eax, 4);
            memcpy(raw + i * 16u + 4u, &ebx, 4);
            memcpy(raw + i * 16u + 8u, &ecx, 4);
            memcpy(raw + i * 16u + 12u, &edx, 4);
        }
        const char *p = raw;
        while (*p == ' ')
            p++;
        snprintf(brand, brand_sz, "%s", p);
    }

    int has_sse42 = 0, has_avx = 0, has_avx2 = 0, has_bmi2 = 0, has_avx512 = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        has_sse42 = !!(ecx & (1u << 20));
        has_avx   = !!(ecx & (1u << 28));
    }
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        has_avx2   = !!(ebx & (1u << 5));
        has_bmi2   = !!(ebx & (1u << 8));
        has_avx512 = !!(ebx & (1u << 16));
    }
    snprintf(isa, isa_sz, "SSE2%s%s%s%s%s",
             has_sse42 ? " SSE4.2" : "",
             has_avx ? " AVX" : "",
             has_avx2 ? " AVX2" : "",
             has_bmi2 ? " BMI2" : "",
             has_avx512 ? " AVX-512F" : "");
#elif defined(__linux__)
    FILE *fp = fopen("/proc/cpuinfo", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    colon++;
                    while (*colon == ' ' || *colon == '\t')
                        colon++;
                    size_t l = strlen(colon);
                    while (l > 0 && (colon[l - 1] == '\n' || colon[l - 1] == '\r'))
                        colon[--l] = '\0';
                    snprintf(brand, brand_sz, "%s", colon);
                    break;
                }
            }
        }
        fclose(fp);
    }
#endif
}

static const char *
renderer_name_str(int api)
{
    switch (api) {
        case RENDERER_SOFTWARE:
            return "Qt (Software)";
        case RENDERER_OPENGL3:
            return "OpenGL (3.0 Core)";
        case RENDERER_VULKAN:
            return "Vulkan";
        case RENDERER_VNC:
            return "VNC";
        default:
            return "Unknown";
    }
}

static const char *
net_type_str(int t)
{
    switch (t) {
        case NET_TYPE_NONE:
            return "None";
        case NET_TYPE_SLIRP:
            return "SLiRP";
        case NET_TYPE_PCAP:
            return "PCap";
        case NET_TYPE_VDE:
            return "VDE";
        case NET_TYPE_TAP:
            return "TAP";
        case NET_TYPE_NLSWITCH:
            return "Local Switch";
        case NET_TYPE_NRSWITCH:
            return "Remote Switch (86Box-hub)";
        default:
            return "Other";
    }
}

#ifdef _WIN32
typedef DWORD(WINAPI *pfn_PowerGetActiveScheme_t)(HKEY, GUID **);
typedef DWORD(WINAPI *pfn_PowerReadFriendlyName_t)(HKEY, const GUID *, const GUID *, const GUID *, PUCHAR, LPDWORD);
typedef LONG(WINAPI *pfn_RtlGetVersion_t)(PRTL_OSVERSIONINFOW);

static void
detect_win_power_plan(char *name_out, size_t name_sz, int *is_throttling_plan)
{
    snprintf(name_out, name_sz, "Unknown");
    *is_throttling_plan = 0;

    HMODULE hpow = LoadLibraryA("powrprof.dll");
    if (!hpow)
        return;

    pfn_PowerGetActiveScheme_t  fn_get  = (pfn_PowerGetActiveScheme_t) (void *) GetProcAddress(hpow, "PowerGetActiveScheme");
    pfn_PowerReadFriendlyName_t fn_name = (pfn_PowerReadFriendlyName_t) (void *) GetProcAddress(hpow, "PowerReadFriendlyName");
    GUID                       *scheme  = NULL;

    if (fn_get && fn_get(NULL, &scheme) == ERROR_SUCCESS && scheme) {
        /* Well-known Windows power scheme GUIDs:
           Balanced:         381b4222-f694-41f0-9685-ff5bb260df2e
           High performance: 8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c
           Power saver:      a1841308-3541-4fab-bc81-f71556f20b4a */
        static const GUID guid_balanced   = { 0x381b4222, 0xf694, 0x41f0, { 0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e } };
        static const GUID guid_powersaver = { 0xa1841308, 0x3541, 0x4fab, { 0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a } };

        if (memcmp(scheme, &guid_balanced, sizeof(GUID)) == 0
            || memcmp(scheme, &guid_powersaver, sizeof(GUID)) == 0)
            *is_throttling_plan = 1;

        if (fn_name) {
            DWORD   bsz = 0;
            wchar_t wbuf[128];
            bsz = sizeof(wbuf);
            if (fn_name(NULL, scheme, NULL, NULL, (PUCHAR) wbuf, &bsz) == ERROR_SUCCESS && bsz >= 2) {
                wbuf[(bsz / sizeof(wchar_t)) < 128 ? (bsz / sizeof(wchar_t)) : 127] = L'\0';
                WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, name_out, (int) name_sz, NULL, NULL);
            }
        }
        LocalFree(scheme);
    }
    FreeLibrary(hpow);
}

static void
detect_win_os_version(char *out, size_t out_sz)
{
    snprintf(out, out_sz, "Windows x64");
    HMODULE hnt = GetModuleHandleA("ntdll.dll");
    if (!hnt)
        return;
    pfn_RtlGetVersion_t fn = (pfn_RtlGetVersion_t) (void *) GetProcAddress(hnt, "RtlGetVersion");
    if (!fn)
        return;
    RTL_OSVERSIONINFOW vi;
    memset(&vi, 0, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (fn(&vi) == 0) {
        const char *mkt = (vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 22000) ? "Windows 11" :
                          (vi.dwMajorVersion == 10) ? "Windows 10" : "Windows";
        snprintf(out, out_sz, "%s (%lu.%lu build %lu)", mkt,
                 (unsigned long) vi.dwMajorVersion,
                 (unsigned long) vi.dwMinorVersion,
                 (unsigned long) vi.dwBuildNumber);
    }
}
#endif

static int
int_cmp(const void *a, const void *b)
{
    int xa = *(const int *) a;
    int xb = *(const int *) b;
    return (xa > xb) - (xa < xb);
}

static void
build_default_report_path(char *out, size_t out_sz)
{
    time_t    now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);

    if (usr_path[0] != '\0') {
        size_t l   = strlen(usr_path);
        char   sep = (usr_path[l - 1] == '/' || usr_path[l - 1] == '\\') ? '\0' : '/';
        if (sep)
            snprintf(out, out_sz, "%.450s%c86box_perf_%s.txt", usr_path, sep, stamp);
        else
            snprintf(out, out_sz, "%.450s86box_perf_%s.txt", usr_path, stamp);
    } else {
        snprintf(out, out_sz, "86box_perf_%s.txt", stamp);
    }
}

/* ------------------------------------------------------------------ */
/* Report Writer (invoked after sampler is cleanly stopped)            */
/* ------------------------------------------------------------------ */
static int
write_perf_report(const char *path, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return 0;

    char cpu_brand[96];
    char cpu_isa[96];
    detect_cpu_brand_and_isa(cpu_brand, sizeof(cpu_brand), cpu_isa, sizeof(cpu_isa));

    uint32_t pe_ts = 0, pe_sz = 0;
    cpusamp_get_pe_build_id(&pe_ts, &pe_sz);

    int         cores        = 1;
    uint64_t    host_ram_mb  = 0;
    char        os_str[96]   = "POSIX";
#ifdef _WIN32
    char        pwr_str[96]  = "N/A";
    int         pwr_throttle = 0;
    int         is_rdp       = 0;
#endif

#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    cores = (int) si.dwNumberOfProcessors;

    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        host_ram_mb = (uint64_t) (ms.ullTotalPhys / (1024ULL * 1024ULL));

    detect_win_os_version(os_str, sizeof(os_str));
    detect_win_power_plan(pwr_str, sizeof(pwr_str), &pwr_throttle);
    is_rdp = GetSystemMetrics(SM_REMOTESESSION) ? 1 : 0;
#else
    long sc = sysconf(_SC_NPROCESSORS_ONLN);
    if (sc > 0)
        cores = (int) sc;
    snprintf(os_str, sizeof(os_str), "Linux / POSIX");
#endif

    time_t    now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    char date_str[64];
    strftime(date_str, sizeof(date_str), "%Y-%m-%d %H:%M:%S", &tmv);

    fprintf(f, "========================================================================\n");
    fprintf(f, "86Box Windows Gaming — Performance Profile & Diagnostics Report\n");
    fprintf(f, "========================================================================\n");
    fprintf(f, "Captured  : %s (duration: %.2f s)\n", date_str, wall_s);
#ifdef EMU_GIT_HASH
    fprintf(f, "Build     : %s %s (git %s, PE ts=0x%08x size=0x%x)\n",
            EMU_NAME, EMU_VERSION_FULL, EMU_GIT_HASH, pe_ts, pe_sz);
#else
    fprintf(f, "Build     : %s %s (PE ts=0x%08x size=0x%x)\n",
            EMU_NAME, EMU_VERSION_FULL, pe_ts, pe_sz);
#endif

    /* 1. Automatic Performance Alarms (pure host/VM + runtime telemetry evaluation) */
    {
        perf_alarm_input_t ain;
        memset(&ain, 0, sizeof(ain));

        ain.dynarec_enabled   = cpu_use_dynarec ? 1 : 0;
        ain.force_interpreter = cpu_force_interpreter ? 1 : 0;
        ain.software_renderer = (vid_api == RENDERER_SOFTWARE) ? 1 : 0;
#ifdef _WIN32
        ain.power_plan_throttling = pwr_throttle;
        ain.power_plan_name       = pwr_str;
        ain.lp_recorded           = g_lp_recorded;
        ain.lp_priv_granted       = g_lp_priv_granted;
        ain.lp_alloc_ok           = g_lp_alloc_ok;
        ain.is_rdp                = is_rdp;
#endif
        ain.radeon_seen      = g_rad_seen;
        ain.radeon_vk_active = g_rad_vk_active;
        if (mouse_type != MOUSE_TYPE_NONE) {
            const char *mname = mouse_get_internal_name(mouse_type);
            if (mname && strstr(mname, "bus") != NULL) {
                ain.bus_mouse_active = 1;
                ain.bus_mouse_name   = mname;
            }
        }

        ain.wall_s               = wall_s;
        ain.timeline_samples     = g_timeline_cnt;
        ain.dyn_throttle_enabled = cpu_dynamic_throttle ? 1 : 0;
        if (g_timeline_cnt > 0) {
            int     sorted_a[PERF_MAX_TIMELINE];
            int64_t duty_sum = 0;
            int     duty_cnt = 0;
            for (int i = 0; i < g_timeline_cnt; i++) {
                sorted_a[i] = g_timeline[i].cpu_pct;
                if (g_timeline[i].duty_pm > 0) {
                    duty_sum += g_timeline[i].duty_pm;
                    duty_cnt++;
                }
            }
            qsort(sorted_a, (size_t) g_timeline_cnt, sizeof(int), int_cmp);
            ain.cpu_pct_p10           = sorted_a[((g_timeline_cnt - 1) * 10) / 100];
            ain.cpu_pct_p50           = sorted_a[((g_timeline_cnt - 1) * 50) / 100];
            ain.dyn_duty_avg_permille = (duty_cnt > 0) ? (int) (duty_sum / duty_cnt)
                                                       : runctl_cpu_duty_avg_permille();
        } else {
            ain.dyn_duty_avg_permille = runctl_cpu_duty_avg_permille();
        }

        cpusamp_metrics_t sm;
        if (cpusamp_get_metrics(&sm)) {
            ain.samp_total          = sm.total_samples;
            ain.samp_active         = sm.active_samples;
            ain.samp_stub           = sm.stub_samples;
            ain.samp_active_host_c  = sm.active_host_c_samples;
            ain.samp_dropped        = sm.dropped_samples;
            ain.samp_failed         = sm.failed_samples;
            ain.busiest_worker_pct  = sm.busiest_worker_pct;
            ain.busiest_worker_name = sm.busiest_worker_name;
        }

        ain.rad_lines = g_rad_line_cnt;
        for (int i = 0; i < g_rad_line_cnt; i++) {
            perf_parse_radeon_line_extremes(g_rad_lines[i],
                                            &ain.rad_max_dt_p95_ms,
                                            &ain.rad_max_dt_max_ms,
                                            &ain.rad_max_vsync_gaps,
                                            &ain.rad_max_vram_syncs);
        }

#ifdef ENABLE_CPU_PROFILER
        if (cpuprof.enabled) {
            ain.prof_blocks_executed      = cpuprof.blocks_executed;
            ain.prof_blocks_compiled      = cpuprof.blocks_compiled;
            ain.prof_hash_miss            = cpuprof.hash_miss;
            ain.prof_direct_unlinks_xpage = cpuprof.direct_unlinks_xpage;
        }
#endif

        perf_alarm_t alarms[24];
        int          n_alarms = perf_evaluate_alarms(&ain, alarms, 24);
        fprintf(f, "\n[PERF ALARMS (%d triggered)]\n", n_alarms);
        if (n_alarms == 0) {
            fprintf(f, "  (None — host power, renderer, dynarec, pacing, and GPU telemetry look healthy!)\n");
        } else {
            for (int i = 0; i < n_alarms; i++) {
                fprintf(f, "  [%s] %-25s %s\n",
                        (alarms[i].severity == PERF_ALARM_CRIT) ? "CRIT" : "WARN",
                        alarms[i].code,
                        alarms[i].detail);
            }
        }
    }

    /* 2. Host Environment */
    fprintf(f, "\n[HOST ENVIRONMENT]\n");
    fprintf(f, "  OS          : %s\n", os_str);
    fprintf(f, "  CPU         : %s (%d logical cores)\n", cpu_brand, cores);
    fprintf(f, "  CPU ISA     : %s\n", cpu_isa);
    fprintf(f, "  Build ISA   : %s%s\n",
#if defined(__AVX512F__)
            "AVX-512",
#elif defined(__AVX2__)
            "x86-64-v3 (AVX2)",
#elif defined(__SSE4_2__)
            "x86-64-v2 (SSE4.2)",
#elif defined(__x86_64__) || defined(_M_X64)
            "x86-64 (SSE2 baseline)",
#elif defined(__aarch64__) || defined(_M_ARM64)
            "ARM64",
#else
            "generic",
#endif
#ifdef ENABLE_CPU_PROFILER
            " + CPU_PROFILER"
#else
            ""
#endif
    );
    if (host_ram_mb > 0)
        fprintf(f, "  Host RAM    : %llu MB\n", (unsigned long long) host_ram_mb);
#ifdef _WIN32
    fprintf(f, "  Power Plan  : %s\n", pwr_str);
    fprintf(f, "  Large Pages : %s (alloc_2MB=%s)\n",
            g_lp_recorded ? (g_lp_priv_granted ? "GRANTED" : "NOT GRANTED") : "unknown",
            g_lp_alloc_ok ? "YES" : "NO");
    fprintf(f, "  RDP Session : %s\n", is_rdp ? "YES" : "NO");
#endif
    fprintf(f, "  Renderer    : %s (vid_api=%d, fullscreen=%d)\n",
            renderer_name_str(vid_api), vid_api, video_fullscreen);
    if (g_rad_seen) {
        if (g_rad_vk_active) {
            fprintf(f, "  Radeon VK   : ACTIVE — %s (Vulkan %u.%u.%u, drv=0x%08x)\n",
                    g_rad_gpu_name[0] ? g_rad_gpu_name : "Unknown GPU",
                    (g_rad_api_ver >> 22) & 0x7fu,
                    (g_rad_api_ver >> 12) & 0x3ffu,
                    g_rad_api_ver & 0xfffu,
                    g_rad_drv_ver);
        } else {
            fprintf(f, "  Radeon VK   : INACTIVE / SOFTWARE FALLBACK (%s)\n",
                    g_rad_gpu_name[0] ? g_rad_gpu_name : "init failed");
        }
    }

    /* 3. Sanitized Guest VM Configuration (zero private secrets / keys / IPs / paths) */
    fprintf(f, "\n[GUEST VM CONFIG (SANITIZED)]\n");
    fprintf(f, "  Machine     : %s (%s)\n",
            machine_getname(machine),
            machine_get_internal_name_ex(machine) ? machine_get_internal_name_ex(machine) : "?");
    if (cpu_f && cpu_s) {
        fprintf(f, "  CPU         : %s — %s (%.1f MHz)\n",
                cpu_f->name ? cpu_f->name : "?",
                cpu_s->name ? cpu_s->name : "?",
                (double) cpu_s->rspeed / 1e6);
    }
    fprintf(f, "  Dynarec     : %s (force_interpreter=%d)\n",
            cpu_use_dynarec ? "ON" : "OFF", cpu_force_interpreter ? 1 : 0);
    fprintf(f, "  Fastmem     : %s%s\n",
            mem_fastmem_enabled ? "ON" : "OFF",
            mem_fastmem_enabled ? (mem_fastmem_active ? " (active, 8x4GB)" : " (fallback)") : "");
    if (mem_fastmem_active) {
        char fms[256];
        mem_fastmem_format_stats(fms, sizeof(fms));
        if (fms[0])
            fprintf(f, "                %s\n", fms);
    }
    if (cpu_dynamic_throttle) {
        const int duty = runctl_cpu_duty_avg_permille();
        fprintf(f, "  Dynamic Clk : ON (floor=%d%%, duty=%.1f%%, ~%.0f MHz)\n",
                cpu_dynamic_throttle_min,
                (double) duty / 10.0,
                cpu_s ? (((double) cpu_s->rspeed / 1e6) * ((double) duty / 1000.0)) : 0.0);
    } else {
        fprintf(f, "  Dynamic Clk : OFF\n");
    }
    fprintf(f, "  Guest RAM   : %u MB (%u KB)\n", (unsigned) (mem_size / 1024u), (unsigned) mem_size);
    {
        char vname[128] = "";
        const device_t *vd = video_card_getdevice(gfxcard[0]);
        if (vd)
            device_get_name(vd, 0, vname);
        fprintf(f, "  Video       : %s (%s)\n",
                vname[0] ? vname : "?",
                video_get_internal_name(gfxcard[0]) ? video_get_internal_name(gfxcard[0]) : "?");
    }
    {
        const char *sname = sound_card_get_internal_name(sound_card_current[0]);
        fprintf(f, "  Sound       : %s (gain=%d)\n",
                sname ? sname : "none", sound_gain);
    }
    {
        const char *mname = mouse_get_internal_name(mouse_type);
        fprintf(f, "  Mouse       : %s\n", mname ? mname : "none");
    }
    {
        int any_net = 0;
        fprintf(f, "  Network     : ");
        for (int i = 0; i < NET_CARD_MAX; i++) {
            if (net_cards_conf[i].device_num > 0) {
                fprintf(f, "%sNIC%d=%s", any_net ? ", " : "", i + 1,
                        net_type_str(net_cards_conf[i].net_type));
                any_net = 1;
            }
        }
        if (!any_net)
            fprintf(f, "none");
        fprintf(f, "\n");
    }
    {
        const monitor_t *mon0 = video_monitor_by_id(0);
        fprintf(f, "  Display     : %dx%d @ %dbpp (efscrnsz_y=%d)\n",
                mon0 ? mon0->mon_unscaled_size_x : 0,
                mon0 ? mon0->mon_unscaled_size_y : 0,
                mon0 ? mon0->mon_bpp : 0,
                mon0 ? mon0->mon_efscrnsz_y : 0);
    }

    /* 4. Per-Second Emulation Rate Timeline */
    fprintf(f, "\n[EMULATION RATE TIMELINE]\n");
    if (g_timeline_cnt > 0) {
        int sorted[PERF_MAX_TIMELINE];
        int sum = 0;
        for (int i = 0; i < g_timeline_cnt; i++) {
            sorted[i] = g_timeline[i].cpu_pct;
            sum += sorted[i];
        }
        qsort(sorted, (size_t) g_timeline_cnt, sizeof(int), int_cmp);
        int p10 = sorted[((g_timeline_cnt - 1) * 10) / 100];
        int p50 = sorted[((g_timeline_cnt - 1) * 50) / 100];
        int p95 = sorted[((g_timeline_cnt - 1) * 95) / 100];
        fprintf(f, "  Summary (%d s): avg=%.1f%%  min=%d%%  p10=%d%%  p50=%d%%  p95=%d%%  max=%d%%\n",
                g_timeline_cnt, (double) sum / (double) g_timeline_cnt,
                sorted[0], p10, p50, p95, sorted[g_timeline_cnt - 1]);
        for (int i = 0; i < g_timeline_cnt; i++) {
            const int dpm = g_timeline[i].duty_pm;
            if (cpu_dynamic_throttle || (dpm > 0 && dpm < 1000)) {
                const double base_mhz = cpu_s ? ((double) cpu_s->rspeed / 1e6) : 0.0;
                const double rate     = ((g_timeline[i].cpu_pct >= 98) && (g_timeline[i].cpu_pct <= 102))
                                            ? 1.0
                                            : ((double) g_timeline[i].cpu_pct / 100.0);
                const double eff_mhz  = base_mhz * ((double) dpm / 1000.0) * rate;
                fprintf(f, "    t=%5.1fs  cpu=%3d%%  clk=%4.0fMHz(%3d%%)  fps=%3d  res=%dx%d\n",
                        (double) g_timeline[i].elapsed_ms / 1000.0, g_timeline[i].cpu_pct,
                        eff_mhz, (dpm + 5) / 10,
                        g_timeline[i].fps, g_timeline[i].res_w, g_timeline[i].res_h);
            } else {
                fprintf(f, "    t=%5.1fs  cpu=%3d%%  fps=%3d  res=%dx%d\n",
                        (double) g_timeline[i].elapsed_ms / 1000.0, g_timeline[i].cpu_pct,
                        g_timeline[i].fps, g_timeline[i].res_w, g_timeline[i].res_h);
            }
        }
    } else {
        fprintf(f, "  (No 1-second speed ticks recorded yet.)\n");
    }

    /* 5. Radeon PERF(60v) Telemetry */
    if (g_rad_line_cnt > 0) {
        fprintf(f, "\n[RADEON PERF(60v) TELEMETRY (%d lines%s)]\n",
                g_rad_line_cnt, g_rad_line_dropped ? ", truncated" : "");
        for (int i = 0; i < g_rad_line_cnt; i++)
            fprintf(f, "  %s\n", g_rad_lines[i]);
    }

    /* 6. Self-Symbolized Multi-Thread Callstack Sampler */
    fprintf(f, "\n[HOST CALLSTACK SAMPLER (SELF-SYMBOLIZED)]\n");
    cpusamp_write_symbolized_report(f);

    fprintf(f, "\n========================================================================\n");
    fprintf(f, "End of 86Box Performance Profile Report\n");
    fprintf(f, "========================================================================\n");
    fclose(f);
    return 1;
}

static uint64_t
perf_wall_ms(void)
{
    return plat_get_ns() / 1000000ULL;
}

/* ------------------------------------------------------------------ */
/* Public Capture Lifecycle                                            */
/* ------------------------------------------------------------------ */
int
perf_capture_start(int duration_secs, const char *out_path)
{
    perf_lock_acquire();
    if (g_perf_active) {
        perf_lock_release();
        return 0;
    }

    g_timeline_cnt     = 0;
    g_rad_line_cnt     = 0;
    g_rad_line_dropped = 0;
    g_last_cpu_pct     = -1;
    g_min_cpu_pct      = 999;
    g_max_cpu_pct      = 0;
    g_target_secs      = (duration_secs > 0) ? duration_secs : 0;
    g_start_ms         = perf_wall_ms();
    if (out_path && out_path[0])
        snprintf(g_out_path, sizeof(g_out_path), "%s", out_path);
    else
        build_default_report_path(g_out_path, sizeof(g_out_path));

    cpusamp_capture_start(g_sample_hz);
    g_perf_active = 1;
    perf_lock_release();

    pclog("perf_capture: started (%ds -> %s)\n", g_target_secs, g_out_path);
    return 1;
}

int
perf_capture_stop(char *out_path_buf, size_t out_sz)
{
    char   path_local[512] = "";
    double wall_s          = 0.0;

    perf_lock_acquire();
    if (!g_perf_active) {
        if (out_path_buf && out_sz > 0)
            snprintf(out_path_buf, out_sz, "%s", g_last_path);
        perf_lock_release();
        return 0;
    }

    g_perf_active   = 0;
    uint64_t now_ms = perf_wall_ms();
    wall_s          = (now_ms > g_start_ms) ? ((double) (now_ms - g_start_ms) / 1000.0) : 0.0;
    snprintf(path_local, sizeof(path_local), "%s", g_out_path);
    perf_lock_release();

    /* Stop sampler thread cleanly before reading tables & self-symbolizing. */
    cpusamp_capture_stop();

    int ok = write_perf_report(path_local, wall_s);

    perf_lock_acquire();
    if (ok) {
        snprintf(g_last_path, sizeof(g_last_path), "%s", path_local);
        g_has_completed = 1;
    }
    perf_lock_release();

    if (out_path_buf && out_sz > 0)
        snprintf(out_path_buf, out_sz, "%s", ok ? path_local : "");

    if (ok)
        pclog("perf_capture: saved report (%.2fs) -> %s\n", wall_s, path_local);
    else
        pclog("perf_capture: FAILED to write report -> %s\n", path_local);

    return ok;
}

void
perf_capture_on_speed_sample(int speed_percent)
{
    if (g_startup_armed) {
        g_startup_armed = 0;
        perf_capture_start(g_startup_secs, g_startup_out[0] ? g_startup_out : NULL);
    }

    if (!g_perf_active)
        return;

    int should_finish = 0;
    perf_lock_acquire();
    if (g_perf_active) {
        uint64_t now_ms     = perf_wall_ms();
        int      elapsed_ms = (now_ms >= g_start_ms) ? (int) (now_ms - g_start_ms) : 0;
        int      elapsed    = elapsed_ms / 1000;

        g_last_cpu_pct = speed_percent;
        if (speed_percent < g_min_cpu_pct)
            g_min_cpu_pct = speed_percent;
        if (speed_percent > g_max_cpu_pct)
            g_max_cpu_pct = speed_percent;

        if (g_timeline_cnt < PERF_MAX_TIMELINE) {
            const monitor_t *mon0 = video_monitor_by_id(0);
            int              fps  = mon0 ? atomic_load_explicit(&mon0->mon_actualrenderedframes, memory_order_relaxed) : 0;
            perf_tick_t     *tk   = &g_timeline[g_timeline_cnt++];
            tk->elapsed_ms        = elapsed_ms;
            tk->cpu_pct           = speed_percent;
            tk->duty_pm           = runctl_cpu_duty_avg_permille();
            tk->fps               = fps;
            tk->res_w             = mon0 ? mon0->mon_unscaled_size_x : 0;
            tk->res_h             = mon0 ? mon0->mon_unscaled_size_y : 0;
        }
        if (g_target_secs > 0 && elapsed >= g_target_secs)
            should_finish = 1;
    }
    perf_lock_release();

    if (should_finish)
        perf_capture_stop(NULL, 0);
}

void
perf_capture_get_status(perf_capture_status_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    perf_lock_acquire();
    out->active = g_perf_active ? 1 : 0;
    if (g_perf_active) {
        uint64_t now_ms  = perf_wall_ms();
        out->elapsed_sec = (now_ms >= g_start_ms) ? (int) ((now_ms - g_start_ms) / 1000ULL) : 0;
    } else {
        out->elapsed_sec = g_timeline_cnt;
    }
    out->target_sec    = g_target_secs;
    out->last_cpu_pct  = g_last_cpu_pct;
    out->min_cpu_pct   = (g_min_cpu_pct <= 999 && g_timeline_cnt > 0) ? g_min_cpu_pct : -1;
    out->max_cpu_pct   = (g_timeline_cnt > 0) ? g_max_cpu_pct : -1;
    out->samples_1s    = g_timeline_cnt;
    out->radeon_lines  = g_rad_line_cnt;
    out->has_completed = g_has_completed;
    snprintf(out->last_path, sizeof(out->last_path), "%s", g_last_path);
    perf_lock_release();
}

void
perf_capture_close(void)
{
    if (g_perf_active)
        perf_capture_stop(NULL, 0);
    cpusamp_stop();
}
