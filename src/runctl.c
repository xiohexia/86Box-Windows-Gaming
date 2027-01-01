/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Emulation run control: CPU thread lifecycle, pause reasons,
 *          pacing loop, pacing mode and speed measurement.
 *
 * Authors: David Hrdlička, <hrdlickadavid@outlook.com>
 *
 *          Copyright 2026 David Hrdlička.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <windows.h>
#    ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#        define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#    endif
#endif
#define HAVE_STDARG_H
#include <86box/86box.h>
#include "cpu.h"
#include <86box/automation.h>
#include <86box/debugger.h>
#include <86box/gdbstub.h>
#include <86box/cpu_profile.h>
#include <86box/perf_capture.h>
#include <86box/io.h>
#include <86box/device.h>
#include <86box/timer.h>
#include <86box/nvr.h>
#include <86box/acpi.h>
#include <86box/video.h>
#include <86box/vid_video_input.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/ui.h>
#include <86box/runctl.h>

#ifdef ENABLE_RUNCTL_LOG
int runctl_do_log = ENABLE_RUNCTL_LOG;

static void
runctl_log(const char *fmt, ...)
{
    va_list ap;

    if (runctl_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define runctl_log(fmt, ...)
#endif

/* Everything below is guarded by a spinlock; critical sections are a few
   stores. The counters are published with a seqlock so readers never block
   the CPU thread. */
static atomic_flag lock = ATOMIC_FLAG_INIT;

static run_state_t state = RUN_STOPPED; /* lifecycle, without RUN_PAUSED */
static uint32_t    reasons;              /* raw, including ignored ones */
static uint32_t    claims;
static int         user_mode = RUN_MODE_REALTIME; /* shared by the user and automation's ff */
static int         step_fast;                     /* automation's step override */
static uint32_t    epoch;
static uint64_t    emu_us;
static uint64_t    emu_active_milli_us;
static uint64_t    host_us;

static atomic_int mode = RUN_MODE_REALTIME; /* effective; written under the lock */
static atomic_int fast_forwarding;          /* user_mode is fast and no step override; under the lock */
static atomic_int dyn_duty_permille  = 1000; /* live virtual STPCLK# duty (100..1000) */
static atomic_int dyn_duty_published = 1000; /* 1s window average duty (100..1000) */

/* Auto fast-forward stop state: cross-thread control uses atomics only;
   the window/hit counters live exclusively on runctl_speed_update()'s thread. */
static atomic_int  auto_ff_armed;
static atomic_int  auto_ff_from_boot;
static atomic_int  auto_ff_allow_3d;
static atomic_uint auto_ff_gen;

/* What each claim ignores and owns (see runctl.h). */
#define AUTOMATION_IGNORES (RUN_PAUSE_USER | RUN_PAUSE_FOCUS | RUN_PAUSE_REMOTE | RUN_PAUSE_DIALOG | RUN_PAUSE_MESSAGE)
#define AUTOMATION_OWNS    (RUN_PAUSE_HOLD)

static uint32_t
ignored_by(uint32_t c)
{
    return (c & RUN_CLAIM_AUTOMATION) ? AUTOMATION_IGNORES : 0;
}

static uint32_t
effective(uint32_t r, uint32_t c)
{
    return r & ~ignored_by(c);
}

static int
can_toggle_pause(uint32_t r, uint32_t c)
{
    return !c && !(r & RUN_PAUSE_BLOCKING);
}

static int
can_toggle_mode(uint32_t c)
{
    return !c;
}

/* Requests for the CPU thread, oldest first; guarded by the lock. */
typedef struct request_t {
    struct request_t *next;
    void            (*fn)(void *arg);
    void             *arg;
    event_t          *done; /* runctl_call_wait(): set once fn has returned */
} request_t;

static request_t *req_head;
static request_t *req_tail;
static atomic_int req_pending; /* lets the CPU thread skip the lock when empty */
static int        req_closed = 1; /* no CPU thread to drain the queue */

static atomic_uint seq;   /* odd while the snapshot is being written */
static atomic_int  acked; /* CPU thread passed a safe point since it last ran */

static void
lock_acquire(void)
{
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire))
        plat_cpu_pause();
}

static void
lock_release(void)
{
    atomic_flag_clear_explicit(&lock, memory_order_release);
}

/* Called with the lock held. */
static request_t *
queue_take_locked(void)
{
    request_t *list = req_head;

    req_head = req_tail = NULL;
    atomic_store_explicit(&req_pending, 0, memory_order_relaxed);
    return list;
}

static void
queue_run(request_t *list)
{
    while (list) {
        request_t *next = list->next;

        list->fn(list->arg);
        if (list->done)
            thread_set_event(list->done); /* the waiter owns the node */
        else
            free(list);
        list = next;
    }
}

/* Queue req, or return 0 if the caller should run it inline: on the CPU
   thread, or when there is none. A request queued while the thread is
   starting or stopping still runs, as the thread drains the queue on its way
   out. */
static int
queue_add(request_t *req)
{
    if (is_cpu_thread)
        return 0;

    lock_acquire();
    if (req_closed) {
        lock_release();
        return 0;
    }

    req->next = NULL;
    if (req_tail)
        req_tail->next = req;
    else
        req_head = req;
    req_tail = req;
    atomic_store_explicit(&req_pending, 1, memory_order_release);
    lock_release();

    return 1;
}

static uint64_t
host_now_us(void)
{
    /* Millisecond ticks: plat_timer_read() has no known frequency on Qt
       (timer_freq is only set by the SDL frontend). A millisecond is plenty
       for one-second speed samples. */
    return (uint64_t) plat_get_ticks() * 1000;
}

/* Called with the lock held. */
static void
write_begin(void)
{
    atomic_fetch_add_explicit(&seq, 1, memory_order_acq_rel);
}

static void
write_end(void)
{
    atomic_fetch_add_explicit(&seq, 1, memory_order_release);
}

/* One change to the run state, applied atomically. Fields left at KEEP
   (or 0 for the masks) don't change. */
#define KEEP (-1)

typedef struct {
    uint32_t set;          /* pause reasons */
    uint32_t clear;
    int      state;        /* lifecycle, or KEEP */
    uint32_t claim_set;
    uint32_t claim_clear;
    int      user_mode;    /* or KEEP */
    int      step_fast;    /* or KEEP */
    int      toggle_pause; /* the user's Pause/Resume, decided under the lock */
    int      toggle_mode;  /* the user's fast forward, decided under the lock */
} change_t;

/* What a change applied under the lock leaves to announce after it. */
typedef struct {
    uint32_t took_effect;  /* pause reasons that took effect */
    int      run_changed;  /* the CPU thread started or stopped running */
    int      will_run;
    int      visible;      /* the epoch moved */
} change_result_t;

/* Apply a change and keep the compatibility globals in sync. Called with the
   lock held; the caller passes the result to announce() once it has
   released the lock. */
static change_result_t
change_locked(change_t c)
{
    change_result_t r = { 0 };

    if (c.toggle_pause) {
        if (!can_toggle_pause(reasons, claims))
            return r;
        if (effective(reasons, claims))
            c.clear |= RUN_PAUSE_USER_CLEARABLE;
        else
            c.set |= RUN_PAUSE_USER;
    }
    if (c.toggle_mode) {
        if (!can_toggle_mode(claims))
            return r;
        c.user_mode = (user_mode == RUN_MODE_FAST) ? RUN_MODE_REALTIME : RUN_MODE_FAST;
    }

    const uint32_t new_claims = (claims | c.claim_set) & ~c.claim_clear;

    /* Ending a claim clears what it owns. */
    if (claims & ~new_claims & RUN_CLAIM_AUTOMATION) {
        c.clear |= AUTOMATION_OWNS;
        c.step_fast = 0;
    }

    const uint32_t new_reasons   = (reasons | c.set) & ~c.clear;
    const int      next_state    = (c.state != KEEP) ? c.state : (int) state;
    const int      new_user_mode = (c.user_mode != KEEP) ? c.user_mode : user_mode;
    const int      new_step_fast = (c.step_fast != KEEP) ? c.step_fast : step_fast;

    const uint32_t old_eff = effective(reasons, claims);
    const uint32_t new_eff = effective(new_reasons, new_claims);

    const int was_running = (state == RUN_RUNNING) && !old_eff;
    const int will_run    = (next_state == RUN_RUNNING) && !new_eff;

    const int old_mode = step_fast ? RUN_MODE_FAST : user_mode;
    const int new_mode = new_step_fast ? RUN_MODE_FAST : new_user_mode;

    if ((new_reasons == reasons) && (next_state == (int) state) && (new_claims == claims) &&
        (new_user_mode == user_mode) && (new_step_fast == step_fast))
        return r;

    /* Automation holds only while it has its claim. */
    assert(!(new_reasons & RUN_PAUSE_HOLD) || (new_claims & RUN_CLAIM_AUTOMATION));
    assert(!new_step_fast || (new_claims & RUN_CLAIM_AUTOMATION));

    /* A user mode change hidden by the step override isn't visible. */
    const int visible = (new_reasons != reasons) || (next_state != (int) state) ||
                        (new_claims != claims) || (new_mode != old_mode);

    /* Resync the guest clock before the CPU thread can run again. */
    if (!was_running && will_run && (state == RUN_RUNNING) && (time_sync & TIME_SYNC_ENABLED))
        nvr_time_sync();

    write_begin();
    reasons   = new_reasons;
    state     = next_state;
    claims    = new_claims;
    user_mode = new_user_mode;
    step_fast = new_step_fast;
    atomic_store_explicit(&mode, new_mode, memory_order_relaxed);
    atomic_store_explicit(&fast_forwarding, (new_user_mode == RUN_MODE_FAST) && !new_step_fast, memory_order_relaxed);
    if (visible) {
        epoch++;
        /* A speed window based here, before the next quantum, mustn't span
           the time the machine wasn't running. */
        host_us = host_now_us();
    }
    write_end();

    if (was_running && !will_run)
        atomic_store(&acked, 0);
    dopause = !will_run;

    r.took_effect = new_eff & ~old_eff;
    r.run_changed = (was_running != will_run);
    r.will_run    = will_run;
    r.visible     = visible;
    return r;
}

/* Announce a change applied by change_locked(); called without the lock. */
static void
announce(change_result_t r)
{
    if (r.run_changed)
        video_input_set_paused(!r.will_run);

    if (r.visible)
        ui_notify(UI_NOTIFY_RUN_STATE);
}

/* Apply a change and announce it. Returns the pause reasons that took
   effect. */
static uint32_t
change(change_t c)
{
    lock_acquire();
    const change_result_t r = change_locked(c);
    lock_release();

    announce(r);
    return r.took_effect;
}

/* Wait for the CPU thread to finish its quantum and park. */
static void
wait_parked(void)
{
    if (is_cpu_thread)
        return;

    while (!atomic_load(&acked) && (runctl_state() == RUN_PAUSED))
        plat_delay_ms(1);
}

void
runctl_pause(run_pause_t reason)
{
    assert(!(reason & RUN_PAUSE_SYNC));
    change((change_t) { .set = reason, .state = KEEP, .user_mode = KEEP, .step_fast = KEEP });
}

void
runctl_pause_wait(run_pause_t reason)
{
    runctl_pause(reason);
    wait_parked();
}

void
runctl_resume(run_pause_t reason)
{
    assert(!(reason & RUN_PAUSE_SYNC));
    change((change_t) { .clear = reason, .state = KEEP, .user_mode = KEEP, .step_fast = KEEP });
}

/* RUN_PAUSE_SYNC holders; guarded by the lock, so the count and the bit
   always change together. */
static uint32_t sync_holds;

void
runctl_sync_pause(void)
{
    change_result_t r = { 0 };

    if (is_cpu_thread)
        return;

    lock_acquire();
    if (sync_holds++ == 0)
        r = change_locked((change_t) { .set = RUN_PAUSE_SYNC, .state = KEEP, .user_mode = KEEP, .step_fast = KEEP });
    lock_release();

    announce(r);
    wait_parked();
}

void
runctl_sync_resume(void)
{
    change_result_t r          = { 0 };
    int             unbalanced = 0;

    if (is_cpu_thread)
        return;

    lock_acquire();
    if (sync_holds == 0)
        unbalanced = 1;
    else if (--sync_holds == 0)
        r = change_locked((change_t) { .clear = RUN_PAUSE_SYNC, .state = KEEP, .user_mode = KEEP, .step_fast = KEEP });
    lock_release();

    announce(r);
    if (unbalanced)
        runctl_log("runctl: RUN_PAUSE_SYNC released with no holder\n");
}

void
runctl_set_mode(run_mode_t new_mode)
{
    assert((new_mode == RUN_MODE_REALTIME) || (new_mode == RUN_MODE_FAST));
    atomic_store_explicit(&auto_ff_armed, 0, memory_order_release);
    change((change_t) { .state = KEEP, .user_mode = new_mode, .step_fast = KEEP });
}

void
runctl_start_auto_fast_forward(int from_boot)
{
    change((change_t) { .state = KEEP, .user_mode = RUN_MODE_FAST, .step_fast = KEEP });
    atomic_store_explicit(&auto_ff_from_boot, from_boot ? 1 : 0, memory_order_relaxed);
    atomic_store_explicit(&auto_ff_allow_3d, (from_boot || !video_3d_get_fps(NULL, NULL)) ? 1 : 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&auto_ff_gen, 1u, memory_order_relaxed);
    atomic_store_explicit(&auto_ff_armed, 1, memory_order_release);
}

void
runctl_on_snapshot_load(void)
{
    if (start_fast_forward)
        return;
    const int was_boot_ff = atomic_load_explicit(&auto_ff_armed, memory_order_acquire)
                         && atomic_load_explicit(&auto_ff_from_boot, memory_order_relaxed);
    atomic_store_explicit(&auto_ff_armed, 0, memory_order_release);
    if (was_boot_ff && (runctl_mode() == RUN_MODE_FAST))
        runctl_set_mode(RUN_MODE_REALTIME);
}

void
runctl_claim(run_claim_t owner)
{
    change((change_t) { .claim_set = owner, .state = KEEP, .user_mode = KEEP, .step_fast = KEEP });
}

uint32_t
runctl_unclaim(run_claim_t owner)
{
    return change((change_t) { .claim_clear = owner, .state = KEEP, .user_mode = KEEP, .step_fast = KEEP });
}

void
runctl_set_hold(int hold, int fast)
{
    change((change_t) { .set       = hold ? RUN_PAUSE_HOLD : 0,
                        .clear     = hold ? 0 : RUN_PAUSE_HOLD,
                        .state     = KEEP,
                        .user_mode = KEEP,
                        .step_fast = !!fast });
}

void
runctl_toggle_pause(void)
{
    change((change_t) { .state = KEEP, .user_mode = KEEP, .step_fast = KEEP, .toggle_pause = 1 });
}

void
runctl_toggle_fast_forward(void)
{
    lock_acquire();
    const change_result_t r        = change_locked((change_t) { .state = KEEP, .user_mode = KEEP, .step_fast = KEEP, .toggle_mode = 1 });
    const int             now_fast = (user_mode == RUN_MODE_FAST) && !step_fast && !(claims & RUN_CLAIM_AUTOMATION);
    lock_release();

    announce(r);
    if (r.visible) {
        if (now_fast && !start_fast_forward) {
            atomic_store_explicit(&auto_ff_from_boot, 0, memory_order_relaxed);
            atomic_store_explicit(&auto_ff_allow_3d, video_3d_get_fps(NULL, NULL) ? 0 : 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&auto_ff_gen, 1u, memory_order_relaxed);
            atomic_store_explicit(&auto_ff_armed, 1, memory_order_release);
        } else {
            atomic_store_explicit(&auto_ff_armed, 0, memory_order_release);
        }
    }
}

int
runctl_can_toggle_pause(const run_status_t *st)
{
    return can_toggle_pause(st->pause_reasons, st->claims);
}

int
runctl_can_toggle_fast_forward(const run_status_t *st)
{
    return can_toggle_mode(st->claims);
}

int
runctl_fast_forwarding(void)
{
    return atomic_load_explicit(&fast_forwarding, memory_order_relaxed);
}

run_mode_t
runctl_mode(void)
{
    return (run_mode_t) atomic_load_explicit(&mode, memory_order_relaxed);
}

uint32_t
runctl_pause_reasons(void)
{
    lock_acquire();
    const uint32_t ret = reasons;
    lock_release();
    return ret;
}

int
runctl_paused(void)
{
    lock_acquire();
    const int ret = effective(reasons, claims) != 0;
    lock_release();
    return ret;
}

run_state_t
runctl_state(void)
{
    lock_acquire();
    const run_state_t ret = ((state == RUN_RUNNING) && effective(reasons, claims)) ? RUN_PAUSED : state;
    lock_release();
    return ret;
}

void
runctl_request_stop(void)
{
    cpu_thread_run = 0;

    lock_acquire();
    const int active = (state == RUN_STARTING) || (state == RUN_RUNNING);
    lock_release();

    if (active)
        change((change_t) { .state = RUN_STOPPING, .user_mode = KEEP, .step_fast = KEEP });
}

void
runctl_thread_starting(void)
{
    lock_acquire();
    req_closed = 0;
    lock_release();

    change((change_t) { .state = RUN_STARTING, .user_mode = KEEP, .step_fast = KEEP });
}

void
runctl_thread_started(void)
{
    lock_acquire();
    const int stopping = (state == RUN_STOPPING);
    lock_release();

    /* A stop may have been requested before the thread got going. */
    if (!stopping)
        change((change_t) { .state = RUN_RUNNING, .user_mode = KEEP, .step_fast = KEEP });
}

void
runctl_thread_exiting(void)
{
    /* Run what is still queued, and close the queue in the same critical
       section that finds it empty, so no request is left behind. From then
       on callers run their requests inline. */
    request_t *list;

    do {
        lock_acquire();
        list       = queue_take_locked();
        req_closed = !list;
        lock_release();

        queue_run(list);
    } while (list);

    change((change_t) { .state = RUN_STOPPED, .user_mode = KEEP, .step_fast = KEEP });
}

void
runctl_thread_safe_point(void)
{
    if (dopause && !atomic_load(&acked))
        atomic_store(&acked, 1);

    if (atomic_load_explicit(&req_pending, memory_order_acquire)) {
        lock_acquire();
        request_t *list = queue_take_locked();
        lock_release();

        queue_run(list);
    }
}

void
runctl_call(void (*fn)(void *arg), void *arg)
{
    request_t *req = malloc(sizeof(request_t));

    req->fn   = fn;
    req->arg  = arg;
    req->done = NULL;

    if (!queue_add(req)) {
        free(req);
        fn(arg);
    }
}

void
runctl_call_wait(void (*fn)(void *arg), void *arg)
{
    request_t req = { .fn = fn, .arg = arg };

    req.done = thread_create_event();
    if (queue_add(&req))
        thread_wait_event(req.done, -1);
    else
        fn(arg);
    thread_destroy_event(req.done);
}

void
runctl_thread_quantum_done(uint32_t us)
{
    const int duty = atomic_load_explicit(&dyn_duty_permille, memory_order_relaxed);

    lock_acquire();
    write_begin();
    emu_us              += us;
    emu_active_milli_us += (uint64_t) us * (uint64_t) duty;
    host_us              = host_now_us();
    write_end();
    lock_release();
}

/* Pacing: the CPU thread owes the guest the host time that has passed, and
   pays it back one quantum (1 ms, or 10 ms with force_10ms) per pass. */
#define MAX_DEBT_NS 50000000LL

static void
idle_hard_reset(void)
{
    /* Trigger a hard reset if one is pending. */
    if (hard_reset_pending) {
        hard_reset_pending = 0;
        debugger_reset_begin();
        pc_reset_hard_close();
        pc_reset_hard_init();
        debugger_reset_end();
        if (!start_fast_forward && fast_forward_on_start) {
            run_status_t st;
            runctl_status(&st);
            if (!(st.claims & RUN_CLAIM_AUTOMATION))
                runctl_start_auto_fast_forward(1);
        }
    }
}

void
runctl_thread_run_loop(void (*pass)(void))
{
    int64_t old_ns              = (int64_t) plat_get_ns();
    int64_t debt_ns             = 0;
    int     turbo_ok_passes     = 0;
    int     nvr_elapsed_ms      = 0;
    int64_t dyn_exec_ema_ns     = 0;
    int64_t dyn_sleep_ns        = 0;
    int     dyn_step_ms         = 0;
    int     dyn_headroom_ms     = 0;
    int     dyn_resume_grace_ms = 0;
    int     was_paused          = 0;
#ifdef _WIN32
    HANDLE  hires_timer         = CreateWaitableTimerExA(NULL, NULL,
                                                         CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                         TIMER_ALL_ACCESS);
#endif

    atomic_store_explicit(&dyn_duty_permille, 1000, memory_order_relaxed);
    atomic_store_explicit(&dyn_duty_published, 1000, memory_order_relaxed);

    is_cpu_thread = 1;
    framecountx   = 0;
    runctl_thread_started();

    while (!is_quit && cpu_thread_run) {
        /* See if it is time to run a quantum. */
        const int64_t new_ns = (int64_t) plat_get_ns();
        debt_ns += (new_ns - old_ns);
        old_ns = new_ns;
        if (debt_ns > MAX_DEBT_NS)
            debt_ns = MAX_DEBT_NS;

        automation_poll();
        /* Settings can change the block length while the CPU thread is parked.
           Read it after observing the resumed state and use it for the entire
           pass, including accounting after the next safe point. */
        const int     quantum_ms = (runctl_state() == RUN_RUNNING) ? (force_10ms ? 10 : 1) : 0;
        const int64_t quantum_ns = quantum_ms * 1000000LL;
        if (gdbstub_next_asap && (debt_ns < quantum_ns))
            debt_ns = quantum_ns;

        const int fast_mode = (runctl_mode() == RUN_MODE_FAST) || cpuprof_unthrottle();
        if (quantum_ms && ((debt_ns >= quantum_ns) || fast_mode)) {
            if (was_paused) {
                was_paused          = 0;
                dyn_resume_grace_ms = 60;
            }
            /* One pc_run() per pass. No burst catch-up (a loop of quanta): it
               overshoots after dips and amplifies <100/>100 speed oscillation. */
            const int64_t q_start_ns = new_ns;
            pc_run();
            const int64_t q_end_ns   = (int64_t) plat_get_ns();
            const int64_t q_exec_ns  = q_end_ns - q_start_ns;
            debt_ns += (q_end_ns - old_ns);
            old_ns   = q_end_ns;
            if (debt_ns > MAX_DEBT_NS)
                debt_ns = MAX_DEBT_NS;
            automation_quantum();
            runctl_thread_safe_point(); /* fast forward never idles */

#ifdef USE_INSTRUMENT
            if (instru_enabled) {
                uint64_t elapsed_us       = (uint64_t) (q_exec_ns > 0 ? (q_exec_ns / 1000) : 0);
                uint64_t total_elapsed_ms = (uint64_t) ((double) tsc / cpu_s->rspeed * 1000);
                printf("[instrument] %llu, %llu\n", total_elapsed_ms, elapsed_us);
                if (instru_run_ms && total_elapsed_ms >= instru_run_ms)
                    debt_ns = 0;
            }
#endif
            /* Every 2 emulated seconds we save the machine status. */
            if (nvr_elapsed_ms < 2000)
                nvr_elapsed_ms += quantum_ms;
            if (nvr_elapsed_ms >= 2000 && nvr_dosave) {
                nvr_save();
                nvr_dosave     = 0;
                nvr_elapsed_ms = 0;
            }

            if (!fast_mode && (debt_ns >= quantum_ns))
                debt_ns -= quantum_ns;
            else
                debt_ns = 0; /* fast forward, including unpaced automation steps, must not cause catch-up later */

            /* Closed-loop virtual STPCLK# dynamic clock scaling: when enabled,
               smoothly lower active duty cycle before host debt causes audio
               underruns or slo-mo, then ramp back up proportionally whenever
               debt is low and host headroom (or pacing sleep) exists. Keeps
               RDTSC/PIT/audio/VSync clocks completely invariant. */
            if (!cpu_dynamic_throttle || fast_mode || debugger_attached || acpi_sleeping) {
                if (atomic_load_explicit(&dyn_duty_permille, memory_order_relaxed) != 1000)
                    atomic_store_explicit(&dyn_duty_permille, 1000, memory_order_relaxed);
                dyn_exec_ema_ns = 0;
                dyn_sleep_ns    = 0;
                dyn_step_ms     = 0;
                dyn_headroom_ms = 0;
            } else {
                int64_t clamped_ns = q_exec_ns;
                if (clamped_ns < 0)
                    clamped_ns = 0;
                if (clamped_ns > (quantum_ns * 3))
                    clamped_ns = quantum_ns * 3;

                if (dyn_exec_ema_ns == 0)
                    dyn_exec_ema_ns = clamped_ns;
                else {
                    /* ~128 ms time constant (~8 full 60 Hz frames) so periodic
                       VSync/GPU drain bursts average out instead of ratcheting
                       the clock down below true sustainable capacity. */
                    const int shift = force_10ms ? 4 : 7;
                    dyn_exec_ema_ns += (clamped_ns - dyn_exec_ema_ns) >> shift;
                }

                if (dyn_resume_grace_ms > 0) {
                    dyn_resume_grace_ms -= quantum_ms;
                    if (dyn_resume_grace_ms < 0)
                        dyn_resume_grace_ms = 0;
                }

                dyn_step_ms += quantum_ms;
                if (dyn_step_ms >= 10) {
                    int floor_pm = cpu_dynamic_throttle_min * 10;
                    if (floor_pm < 100)
                        floor_pm = 100;
                    if (floor_pm > 900)
                        floor_pm = 900;

                    int           cur_duty  = atomic_load_explicit(&dyn_duty_permille, memory_order_relaxed);
                    const int64_t eff_debt  = (dyn_resume_grace_ms > 0) ? 0 : debt_ns;
                    const int64_t hi_thresh = (quantum_ns * 102) / 100;
                    const int64_t lo_thresh = (quantum_ns * 98) / 100;

                    if ((eff_debt >= 14000000LL) || ((eff_debt >= 6000000LL) && (dyn_exec_ema_ns > hi_thresh))) {
                        int64_t target_ns = (quantum_ns * 99) / 100;
                        int     max_drop  = 10;
                        int     min_drop  = 3;
                        if (eff_debt >= 24000000LL) {
                            target_ns = (quantum_ns * 90) / 100;
                            max_drop  = 45;
                            min_drop  = 10;
                        } else if (eff_debt >= 14000000LL) {
                            target_ns = (quantum_ns * 96) / 100;
                            max_drop  = 22;
                            min_drop  = 5;
                        }

                        const int64_t denom = (dyn_exec_ema_ns > target_ns) ? dyn_exec_ema_ns : quantum_ns;
                        int           want  = (int) (((int64_t) cur_duty * target_ns) / denom);
                        if (want >= cur_duty)
                            want = cur_duty - min_drop;

                        int drop = ((cur_duty - want) * 30 + 99) / 100;
                        if (drop < min_drop)
                            drop = min_drop;
                        if (drop > max_drop)
                            drop = max_drop;
                        cur_duty -= drop;
                        dyn_headroom_ms = 0;
                    } else if ((eff_debt < 6000000LL) && (cur_duty < 1000)
                               && ((dyn_exec_ema_ns < lo_thresh) || (dyn_sleep_ns >= 250000LL))) {
                        dyn_headroom_ms += dyn_step_ms;
                        if (dyn_headroom_ms >= 20) {
                            int64_t eff_exec = dyn_exec_ema_ns;
                            if (eff_exec < ((quantum_ns * 30) / 100))
                                eff_exec = (quantum_ns * 30) / 100;
                            int want = (int) (((int64_t) cur_duty * lo_thresh) / eff_exec);
                            int boost = ((want - cur_duty) * 40 + 99) / 100;
                            if (dyn_sleep_ns >= 250000LL) {
                                int sleep_boost = (int) ((dyn_sleep_ns * 40) / ((int64_t) dyn_step_ms * 1000000LL));
                                if (sleep_boost < 6)
                                    sleep_boost = 6;
                                if (boost < sleep_boost)
                                    boost = sleep_boost;
                            }
                            if (boost < 4)
                                boost = 4;
                            if (boost > 28)
                                boost = 28;
                            cur_duty += boost;
                        }
                    } else if (dyn_headroom_ms > 0) {
                        /* Leaky decay in deadband so a single VSync tick doesn't
                           wipe out sustained recovery headroom. */
                        dyn_headroom_ms -= dyn_step_ms;
                        if (dyn_headroom_ms < 0)
                            dyn_headroom_ms = 0;
                    }

                    if (cur_duty < floor_pm)
                        cur_duty = floor_pm;
                    if (cur_duty > 1000)
                        cur_duty = 1000;
                    atomic_store_explicit(&dyn_duty_permille, cur_duty, memory_order_relaxed);
                    dyn_sleep_ns = 0;
                    dyn_step_ms  = 0;
                }
            }

            /* Drop the Turbo IDE string-I/O shortcut while the host is behind, and bring it
               back only after it has kept up for a while, so it cannot flap every frame. */
            if (debt_ns >= (MAX_DEBT_NS / 2)) {
                io_turbo_throttle = 1;
                turbo_ok_passes   = 0;
            } else if (io_turbo_throttle && (debt_ns < quantum_ns)) {
                if (++turbo_ok_passes >= 500)
                    io_turbo_throttle = 0;
            }
        } else {
            if (!quantum_ms) {
                was_paused      = 1;
                dyn_exec_ema_ns = 0;
                dyn_sleep_ns    = 0;
                dyn_step_ms     = 0;
                dyn_headroom_ms = 0;
                if (atomic_load_explicit(&dyn_duty_permille, memory_order_relaxed) != 1000)
                    atomic_store_explicit(&dyn_duty_permille, 1000, memory_order_relaxed);
            }
            idle_hard_reset();
            runctl_thread_safe_point();

            /* Keep answering a GDB client while the machine isn't running. */
            gdbstub_poll();

            /* Just so we don't overload the host OS. Use a sub-ms high-res
               waitable timer on Windows when pacing an active quantum so we
               don't oversleep 1.5-2 ms via Sleep(1). */
            const int64_t sleep_start_ns = old_ns;
#ifdef _WIN32
            if (quantum_ms && hires_timer != NULL) {
                const int64_t rem_ns = quantum_ns - debt_ns;
                if (rem_ns > 50000LL) {
                    int64_t wait_ns = rem_ns;
                    if (wait_ns > 1000000LL)
                        wait_ns = 1000000LL;
                    LARGE_INTEGER due;
                    due.QuadPart = -(wait_ns / 100LL);
                    if (due.QuadPart == 0)
                        due.QuadPart = -1;
                    if (SetWaitableTimer(hires_timer, &due, 0, NULL, NULL, FALSE))
                        WaitForSingleObject(hires_timer, 2);
                    else
                        plat_delay_ms(1);
                } else {
                    SwitchToThread();
                }
            } else {
                plat_delay_ms(1);
            }
#else
            plat_delay_ms(1);
#endif
            if (quantum_ms) {
                const int64_t sleep_end_ns = (int64_t) plat_get_ns();
                const int64_t slept        = sleep_end_ns - sleep_start_ns;
                if (slept > 0) {
                    dyn_sleep_ns += slept;
                    debt_ns      += slept;
                    if (debt_ns > MAX_DEBT_NS)
                        debt_ns = MAX_DEBT_NS;
                }
                old_ns = sleep_end_ns;
            }
        }

        if (pass)
            pass();
    }

#ifdef _WIN32
    if (hires_timer != NULL)
        CloseHandle(hires_timer);
#endif
    is_quit = 1;
    runctl_thread_exiting();
}

void
runctl_status(run_status_t *out)
{
    uint32_t s;

    do {
        while ((s = atomic_load_explicit(&seq, memory_order_acquire)) & 1)
            plat_cpu_pause();
        out->state         = ((state == RUN_RUNNING) && effective(reasons, claims)) ? RUN_PAUSED : state;
        out->pause_reasons = reasons;
        out->claims        = claims;
        out->mode          = (run_mode_t) atomic_load_explicit(&mode, memory_order_relaxed);
        out->epoch               = epoch;
        out->emu_us              = emu_us;
        out->emu_active_milli_us = emu_active_milli_us;
        out->host_us             = host_us;
        atomic_thread_fence(memory_order_acquire);
    } while (atomic_load_explicit(&seq, memory_order_relaxed) != s);

    out->seq = s;
}

int
runctl_speed_between(const run_status_t *older, const run_status_t *newer)
{
    if ((older->state != RUN_RUNNING) || (newer->state != RUN_RUNNING))
        return -1;
    if (older->epoch != newer->epoch)
        return -1;
    if (newer->host_us < (older->host_us + 100000))
        return -1;

    const uint64_t host = newer->host_us - older->host_us;

    return (int) (((newer->emu_us - older->emu_us) * 100 + host / 2) / host);
}

/* The published speed. Both ends of a sample are the host times at which a
   quantum finished, not the times the sampling timer fired, so a late timer
   callback doesn't show up as a dip followed by a rebound. */
static atomic_int   speed = -1;
static run_status_t speed_base; /* only touched by runctl_speed_update()'s caller */
static int          speed_base_valid;
static uint32_t     auto_ff_seen_gen;
static uint32_t     auto_ff_seen_epoch;
static uint64_t     auto_ff_start_emu_us;
static int          auto_ff_seen_busy;
static int          auto_ff_idle_hits;

/* Window lengths in ticks: the first value comes after one, so the counter
   appears soon after launch; later ones average over about a second. Half a
   tick of slack, as a window's ends are quantum ends, a little before the
   ticks that sampled them. */
#define SPEED_FIRST_TICKS  1
#define SPEED_WINDOW_TICKS (1000 / RUNCTL_SPEED_TICK_MS)
#define SPEED_TICKS_US(n)  ((uint64_t) ((n) * RUNCTL_SPEED_TICK_MS - RUNCTL_SPEED_TICK_MS / 2) * 1000)

void
runctl_speed_update(void)
{
    run_status_t now;

    runctl_status(&now);

    /* Fast-path 3D-mode check every 250 ms tick so fast forward disengages
       immediately upon entering a 3D game without waiting for a full 1 s
       CPU speed window. */
    if (atomic_load_explicit(&auto_ff_armed, memory_order_acquire)) {
        if ((now.mode != RUN_MODE_FAST) || (now.claims & RUN_CLAIM_AUTOMATION)) {
            atomic_store_explicit(&auto_ff_armed, 0, memory_order_release);
        } else if (now.state == RUN_RUNNING) {
            const uint32_t cur_gen = atomic_load_explicit(&auto_ff_gen, memory_order_relaxed);
            if ((auto_ff_seen_gen != cur_gen) || (auto_ff_seen_epoch != now.epoch)) {
                auto_ff_seen_gen     = cur_gen;
                auto_ff_seen_epoch   = now.epoch;
                auto_ff_start_emu_us = now.emu_us;
                auto_ff_seen_busy    = 0;
                auto_ff_idle_hits    = 0;
            }
            if (fast_forward_auto_stop_3d
                && atomic_load_explicit(&auto_ff_allow_3d, memory_order_relaxed)
                && video_3d_get_fps(NULL, NULL)) {
                atomic_store_explicit(&auto_ff_armed, 0, memory_order_release);
                pclog("runctl: auto fast-forward stopped (3D mode active)\n");
                runctl_set_mode(RUN_MODE_REALTIME);
                return;
            }
        }
    }

    /* Paused, held, just resumed or switched modes: start a new window and
       keep the last value. */
    if (!speed_base_valid || (speed_base.state != RUN_RUNNING) || (now.state != RUN_RUNNING) ||
        (speed_base.epoch != now.epoch)) {
        speed_base       = now;
        speed_base_valid = 1;
        return;
    }

    const int ticks = (atomic_load_explicit(&speed, memory_order_relaxed) < 0) ? SPEED_FIRST_TICKS : SPEED_WINDOW_TICKS;
    if (now.host_us < (speed_base.host_us + SPEED_TICKS_US(ticks)))
        return;

    const uint64_t d_emu = now.emu_us - speed_base.emu_us;
    int            avg_duty = 1000;
    if (d_emu > 0) {
        avg_duty = (int) (((now.emu_active_milli_us - speed_base.emu_active_milli_us) + (d_emu / 2)) / d_emu);
        if (avg_duty < 100)
            avg_duty = 100;
        if (avg_duty > 1000)
            avg_duty = 1000;
    }

    int pct    = runctl_speed_between(&speed_base, &now);
    speed_base = now;
    if (pct < 0)
        return;

#ifdef SCREENSHOT_MODE
    pct = ((pct + 2) / 5) * 5;
#endif

    atomic_store_explicit(&dyn_duty_published, avg_duty, memory_order_relaxed);
    atomic_store_explicit(&speed, pct, memory_order_relaxed);
    perf_capture_on_speed_sample(pct);
    ui_notify(UI_NOTIFY_SPEED);

    /* Evaluate idle CPU-rate auto-stop on full 1 s windows (skip the initial
       250 ms bootstrap sample, which can spike briefly during BIOS POST). */
    if ((ticks == SPEED_WINDOW_TICKS)
        && atomic_load_explicit(&auto_ff_armed, memory_order_acquire)
        && (now.mode == RUN_MODE_FAST)
        && !(now.claims & RUN_CLAIM_AUTOMATION)) {
        const int      thresh         = (fast_forward_idle_threshold >= 200) ? fast_forward_idle_threshold : 1000;
        const int      from_boot      = atomic_load_explicit(&auto_ff_from_boot, memory_order_relaxed);
        const uint64_t elapsed_emu_us = (now.emu_us >= auto_ff_start_emu_us)
                                            ? (now.emu_us - auto_ff_start_emu_us)
                                            : 0ULL;
        if (pct < thresh) {
            auto_ff_seen_busy = 1;
            auto_ff_idle_hits = 0;
        } else if (fast_forward_auto_stop_idle) {
            /* On boot/reset, require at least 3 emulated seconds past start so
               early BIOS POST HLT loops don't trip it; on manual fast-forward,
               require seeing busy load (< threshold) first so toggling FF on
               an already-idle desktop stays on. */
            const int eligible = from_boot ? (elapsed_emu_us >= 3000000ULL) : auto_ff_seen_busy;
            if (eligible) {
                if (++auto_ff_idle_hits >= 2) {
                    atomic_store_explicit(&auto_ff_armed, 0, memory_order_release);
                    pclog("runctl: auto fast-forward stopped (CPU idle: %d%% >= %d%%)\n", pct, thresh);
                    runctl_set_mode(RUN_MODE_REALTIME);
                }
            }
        }
    }
}

int
runctl_speed(void)
{
    return atomic_load_explicit(&speed, memory_order_relaxed);
}

int
runctl_cpu_duty_permille(void)
{
    return atomic_load_explicit(&dyn_duty_permille, memory_order_relaxed);
}

int
runctl_cpu_duty_avg_permille(void)
{
    return atomic_load_explicit(&dyn_duty_published, memory_order_relaxed);
}

double
runctl_effective_mhz(int speed_pct)
{
    if ((cpu_s == NULL) || (cpu_s->rspeed == 0) || (speed_pct < 0))
        return 0.0;

    const double base_mhz = (double) cpu_s->rspeed / 1000000.0;
    const int    duty     = runctl_cpu_duty_avg_permille();
    double       rate     = (double) speed_pct / 100.0;
    if ((speed_pct >= 98) && (speed_pct <= 102) && (runctl_mode() == RUN_MODE_REALTIME))
        rate = 1.0;

    return base_mhz * ((double) duty / 1000.0) * rate;
}

void
runctl_format_speed_mhz(int speed_pct, char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return;

    if ((cpu_s == NULL) || (cpu_s->rspeed == 0) || (speed_pct < 0)) {
        snprintf(buf, cap, "%d%%", speed_pct);
        return;
    }

    const int    duty   = runctl_cpu_duty_avg_permille();
    const double eff    = runctl_effective_mhz(speed_pct);
    const int    approx = (duty < 995) || (speed_pct < 98) || (speed_pct > 102);
    const char  *tilde  = approx ? "~" : "";

    if (eff >= 100.0) {
        int mhz = approx ? (((int) (eff + 2.5) / 5) * 5) : (int) (eff + 0.5);
        snprintf(buf, cap, "%d%% (%s%d MHz)", speed_pct, tilde, mhz);
    } else if (eff >= 10.0) {
        snprintf(buf, cap, "%d%% (%s%d MHz)", speed_pct, tilde, (int) (eff + 0.5));
    } else {
        snprintf(buf, cap, "%d%% (%s%.2f MHz)", speed_pct, tilde, eff);
    }
}
