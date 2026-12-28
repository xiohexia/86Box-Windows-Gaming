#include <limits.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/timer.h>
#include <86box/snapshot.h>
#include <86box/plat_unused.h>
#include <86box/nv/vid_nv_rivatimer.h>

uint64_t TIMER_USEC;
uint64_t timer_target;

/* The due time of the timer whose callback is running, in 32:32 format. */
int       timer_cb_active = 0;
uint128_t timer_cb_ts     = 0;

/* Enabled timers live in a compact L1d-resident array sorted descending by
   ts_integer so the soonest-to-expire timer sits at timer_arr[timer_cnt - 1]:
   - timer_process() pops in O(1) and prefetches the next expiring pc_timer_t
   - frequent short-period timers insert near the end in 1-2 cache lines with a
     single 16-byte move per shifted element
   - tie-breaking matches the original linked list (new <= existing fires first). */
typedef struct timer_entry_t {
    uint64_t    ts_integer;
    pc_timer_t *timer;
} timer_entry_t;

#define TIMER_INLINE_CAP 128u
static timer_entry_t  timer_inline_buf[TIMER_INLINE_CAP];
static timer_entry_t *timer_arr = timer_inline_buf;
static uint32_t       timer_cnt = 0;
static uint32_t       timer_cap = TIMER_INLINE_CAP;

/* Are we initialized? */
int timer_inited = 0;

/* Deterministic registry of every timer_add() call since last timer_close(),
   allowing snapshots to save/restore all timers without storing raw pointers. */
#define TIMER_REG_MAX 1024u
static pc_timer_t *timer_reg[TIMER_REG_MAX];
static uint32_t    timer_reg_cnt = 0;

#ifdef USE_DYNAREC
#    define timer_target_set(v)          \
        do {                             \
            timer_target         = (v);  \
            cpu_state.chain_stop = INT32_MAX; \
        } while (0)
#else
#    define timer_target_set(v) (timer_target = (v))
#endif

static void timer_advance_ex(pc_timer_t *timer, int start);

static void
timer_grow(void)
{
    const uint32_t new_cap = timer_cap * 2u;
    timer_entry_t *new_arr;

    if (timer_arr == timer_inline_buf) {
        new_arr = (timer_entry_t *) malloc((size_t) new_cap * sizeof(timer_entry_t));
        if (new_arr == NULL)
            fatal("timer_grow - out of memory\n");
        memcpy(new_arr, timer_inline_buf, (size_t) timer_cnt * sizeof(timer_entry_t));
    } else {
        new_arr = (timer_entry_t *) realloc(timer_arr, (size_t) new_cap * sizeof(timer_entry_t));
        if (new_arr == NULL)
            fatal("timer_grow - out of memory\n");
    }
    timer_arr = new_arr;
    timer_cap = new_cap;
}

void
timer_enable(pc_timer_t *timer)
{
    if (timer->flags & TIMER_ENABLED)
        timer_disable(timer);

    if (timer->next || timer->prev)
        fatal("timer_enable - timer->next\n");

    if (UNLIKELY(timer_cnt == timer_cap))
        timer_grow();

    timer->flags |= TIMER_ENABLED;

    const uint64_t ts  = timer->ts_integer;
    uint32_t       pos = timer_cnt;
    timer_entry_t *arr = timer_arr;

    if ((pos == 0) || ((int64_t) (ts - arr[pos - 1].ts_integer) <= 0)) {
        arr[pos].ts_integer = ts;
        arr[pos].timer      = timer;
        timer_cnt           = pos + 1;
        timer_target_set(ts);
        return;
    }

    if ((pos == 1) || ((int64_t) (ts - arr[pos - 2].ts_integer) <= 0)) {
        arr[pos]                = arr[pos - 1];
        arr[pos - 1].ts_integer = ts;
        arr[pos - 1].timer      = timer;
        timer_cnt               = pos + 1;
        return;
    }

    arr[pos]     = arr[pos - 1];
    arr[pos - 1] = arr[pos - 2];
    pos -= 2;
    while ((pos > 0) && ((int64_t) (ts - arr[pos - 1].ts_integer) > 0)) {
        arr[pos] = arr[pos - 1];
        pos--;
    }

    arr[pos].ts_integer = ts;
    arr[pos].timer      = timer;
    timer_cnt++;
}

void
timer_disable(pc_timer_t *timer)
{
    if (!timer_inited || (timer == NULL) || !(timer->flags & TIMER_ENABLED))
        return;

    uint32_t i = timer_cnt;

    while (i > 0) {
        i--;
        if (timer_arr[i].timer == timer) {
            timer->flags &= ~TIMER_ENABLED;
            timer->in_callback = 0;
            timer_cnt--;
            for (uint32_t j = i; j < timer_cnt; j++)
                timer_arr[j] = timer_arr[j + 1];
            return;
        }
    }

    fatal("timer_disable(): Attempting to disable an isolated "
          "non-head timer incorrectly marked as enabled\n");
}

void
timer_process(void)
{
    if (!timer_cnt)
        return;

    while (timer_cnt > 0) {
        const timer_entry_t top = timer_arr[timer_cnt - 1];

        if (!TIMER_VAL_LESS_THAN_VAL(top.ts_integer, (uint64_t) tsc))
            break;

        timer_cnt--;
        pc_timer_t *timer = top.timer;
#if defined(__GNUC__) || defined(__clang__)
        if (timer_cnt > 0)
            __builtin_prefetch(timer_arr[timer_cnt - 1].timer, 1, 1);
#endif
        timer->flags &= ~TIMER_ENABLED;

        if (timer->flags & TIMER_SPLIT)
            timer_advance_ex(timer, 0); /* We're splitting a > 1 s period into
                                           multiple <= 1 s periods. */
        else if (timer->callback != NULL) {
            /*
               Make sure it's not NULL, so that we can
               have a NULL callback when no operation
               is needed.
             */
            const int       was_active = timer_cb_active;
            const uint128_t was_ts     = timer_cb_ts;

            timer_cb_active    = 1;
            timer_cb_ts        = ((uint128_t) timer->ts_integer << 32) | timer->ts_frac;
            timer->in_callback = 1;
            timer->callback(timer->priv);
            timer->in_callback = 0;
            timer_cb_active    = was_active;
            timer_cb_ts        = was_ts;
        }
    }

    if (timer_cnt) {
        timer_target_set(timer_arr[timer_cnt - 1].ts_integer);
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(timer_arr[timer_cnt - 1].timer, 1, 1);
#endif
    }
}

void
timer_close(void)
{
    /* Clear all active timers so timers not in calloc'd structs start clean. */
    for (uint32_t i = 0; i < timer_cnt; i++) {
        pc_timer_t *t = timer_arr[i].timer;

        t->prev = t->next = NULL;
        t->flags &= ~(TIMER_ENABLED | TIMER_SPLIT);
        t->in_callback = 0;
        t->period      = 0.0;
    }

    timer_cnt = 0;
    if (timer_arr != timer_inline_buf) {
        free(timer_arr);
        timer_arr = timer_inline_buf;
        timer_cap = TIMER_INLINE_CAP;
    }
    timer_target_set(0);
    timer_reg_cnt = 0;
    timer_inited  = 0;
}

void
timer_init(void)
{
    timer_target_set(0ULL);
    tsc          = 0;

    /* Initialise the CPU-independent timer */
    rivatimer_init();

    timer_inited = 1;
}

void
timer_add(pc_timer_t *timer, void (*callback)(void *priv), void *priv, int start_timer)
{
    memset(timer, 0, sizeof(pc_timer_t));

    timer->callback    = callback;
    timer->in_callback = 0;
    timer->priv        = priv;
    timer->flags       = 0;
    timer->prev        = timer->next = NULL;
    {
        int found = 0;
        for (uint32_t i = 0; i < timer_reg_cnt; i++) {
            if (timer_reg[i] == timer) {
                found = 1;
                break;
            }
        }
        if (!found && timer_reg_cnt < TIMER_REG_MAX)
            timer_reg[timer_reg_cnt++] = timer;
    }
    if (start_timer)
        timer_set_delay_u64(timer, 0);
}

static int
timer_snapshot_save(snapshot_stream_t *s, UNUSED(void *priv))
{
    if (snap_write_u32(s, timer_reg_cnt) < 0)
        return -1;
    if (snap_write_u64(s, timer_target) < 0)
        return -1;
    if (snap_write_u64(s, TIMER_USEC) < 0)
        return -1;
    for (uint32_t i = 0; i < timer_reg_cnt; i++) {
        if (snap_write_timer(s, timer_reg[i]) < 0)
            return -1;
    }
    return 0;
}

static int
timer_snapshot_load(snapshot_stream_t *s, UNUSED(void *priv), uint32_t version)
{
    uint32_t saved_cnt    = 0;
    uint64_t saved_target = 0;
    uint64_t saved_usec   = 0;
    int      skip_v1      = 0;

    if ((version != 1) && (version != 2))
        return -1;

    if (snap_read_u32(s, &saved_cnt) < 0 ||
        snap_read_u64(s, &saved_target) < 0 ||
        snap_read_u64(s, &saved_usec) < 0)
        return -1;

    if (saved_cnt != timer_reg_cnt) {
        if (version == 1) {
            uint32_t v1_cnt = 0;
            for (uint32_t i = 0; i < timer_reg_cnt; i++) {
                if (!(timer_reg[i]->flags & TIMER_V1_ADDED))
                    v1_cnt++;
            }
            if (saved_cnt == v1_cnt)
                skip_v1 = 1;
        }
        if (!skip_v1) {
            pclog("snapshot: TIMER count mismatch (file=%u, vm=%u)\n", saved_cnt, timer_reg_cnt);
            return -1;
        }
    }

    /* Disable all currently enabled timers before re-inserting saved ones. */
    for (uint32_t i = 0; i < timer_cnt; i++) {
        pc_timer_t *t = timer_arr[i].timer;
        t->flags &= ~(TIMER_ENABLED | TIMER_SPLIT);
        t->in_callback = 0;
        t->prev = t->next = NULL;
    }
    timer_cnt  = 0;
    TIMER_USEC = saved_usec;

    if (skip_v1) {
        for (uint32_t i = 0; i < timer_reg_cnt; i++) {
            if (timer_reg[i]->flags & TIMER_V1_ADDED) {
                timer_reg[i]->flags &= ~(TIMER_ENABLED | TIMER_SPLIT);
                timer_reg[i]->in_callback = 0;
                continue;
            }
            if (snap_read_timer(s, timer_reg[i]) < 0)
                return -1;
        }
    } else {
        for (uint32_t i = 0; i < saved_cnt; i++) {
            if (snap_read_timer(s, timer_reg[i]) < 0)
                return -1;
        }
    }
    if (timer_cnt > 0)
        timer_target_set(timer_arr[timer_cnt - 1].ts_integer);
    else
        timer_target_set(saved_target);

    return 0;
}

void
timer_snapshot_register(void)
{
    snapshot_register("TIMER", 2, timer_snapshot_save, timer_snapshot_load, NULL);
}

/* The API for big timer periods starts here. */
void
timer_stop(pc_timer_t *timer)
{
    if (!timer_inited || (timer == NULL))
        return;

    timer->period = 0.0;
    if (timer->flags & TIMER_ENABLED)
        timer_disable(timer);
    timer->flags &= ~TIMER_SPLIT;
    timer->in_callback = 0;
}

static void
timer_do_period(pc_timer_t *timer, uint64_t period, int start)
{
    if (!timer_inited || (timer == NULL))
        return;

    if (start)
        timer_set_delay_u64(timer, period);
    else
        timer_advance_u64(timer, period);
}

static void
timer_advance_ex(pc_timer_t *timer, int start)
{
    if (!timer_inited || (timer == NULL))
        return;

    if (timer->period > MAX_USEC) {
        timer_do_period(timer, MAX_USEC64 * TIMER_USEC, start);
        timer->period -= MAX_USEC;
        timer->flags |= TIMER_SPLIT;
    } else {
        if (timer->period > 0.0)
            timer_do_period(timer, (uint64_t) (timer->period * ((double) TIMER_USEC)), start);
        else
            timer_disable(timer);
        timer->period = 0.0;
        timer->flags &= ~TIMER_SPLIT;
    }
}

static void
timer_on(pc_timer_t *timer, double period, int start)
{
    if (!timer_inited || (timer == NULL))
        return;

    timer->period = period;
    timer_advance_ex(timer, start);
}

void
timer_on_auto(pc_timer_t *timer, double period)
{
    if (!timer_inited || (timer == NULL))
        return;

    if (period > 0.0)
        /* If the timer is in the callback, signal that, so that timer_advance_u64()
           is used instead of timer_set_delay_u64(). */
        timer_on(timer, period, (timer->period <= 0.0) && !timer->in_callback);
    else
        timer_stop(timer);
}

void
timer_set_new_tsc(uint64_t new_tsc)
{
    /* Run timers already expired. */
#ifdef USE_DYNAREC
    if (cpu_use_dynarec) {
        update_tsc();
        update_tsc_write(new_tsc);
    }
#endif

    if (!timer_cnt) {
        tsc = new_tsc;
        return;
    }

    timer_target_set(new_tsc + (int64_t) (timer_arr[timer_cnt - 1].ts_integer - (uint64_t) tsc));

    for (uint32_t i = 0; i < timer_cnt; i++) {
        pc_timer_t *timer                   = timer_arr[i].timer;
        int64_t     offset_from_current_tsc = (int64_t) (timer_get_ts_int(timer) - (uint64_t) tsc);
        uint64_t    updated                 = new_tsc + offset_from_current_tsc;

        timer->ts_integer       = updated;
        timer_arr[i].ts_integer = updated;
    }

    tsc = new_tsc;
}
