/*
 * QEMU System Emulator
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/lockable.h"
#include "system/cpu-timers.h"
#include "exec/icount.h"
#include "system/replay.h"
#include "system/cpus.h"
#include "qemu/notify.h"
#include "qemu/thread.h"

#ifdef CONFIG_POSIX
#include <pthread.h>
#endif

#ifdef CONFIG_DARWIN
#include <sys/event.h>
#endif

#ifdef CONFIG_PPOLL
#include <poll.h>
#endif

#ifdef CONFIG_PRCTL_PR_SET_TIMERSLACK
#include <sys/prctl.h>
#endif

/***********************************************************/
/* timers */

typedef struct QEMUClock {
    /* We rely on BQL to protect the timerlists */
    QLIST_HEAD(, QEMUTimerList) timerlists;

    QEMUClockType type;
    bool enabled;
} QEMUClock;

QEMUTimerListGroup main_loop_tlg;
static QEMUClock qemu_clocks[QEMU_CLOCK_MAX];

/* A QEMUTimerList is a list of timers attached to a clock. More
 * than one QEMUTimerList can be attached to each clock, for instance
 * used by different AioContexts / threads. Each clock also has
 * a list of the QEMUTimerLists associated with it, in order that
 * reenabling the clock can call all the notifiers.
 */

struct QEMUTimerList {
    QEMUClock *clock;
    QemuMutex active_timers_lock;
    QEMUTimer *active_timers;
    QLIST_ENTRY(QEMUTimerList) list;
    QEMUTimerListNotifyCB *notify_cb;
    void *notify_opaque;

    /* lightweight method to mark the end of timerlist's running */
    QemuEvent timers_done_ev;
};

/**
 * qemu_clock_ptr:
 * @type: type of clock
 *
 * Translate a clock type into a pointer to QEMUClock object.
 *
 * Returns: a pointer to the QEMUClock object
 */
static inline QEMUClock *qemu_clock_ptr(QEMUClockType type)
{
    return &qemu_clocks[type];
}

static bool timer_expired_ns(const QEMUTimer *timer_head, int64_t current_time)
{
    return timer_head && (timer_head->expire_time <= current_time);
}

QEMUTimerList *timerlist_new(QEMUClockType type,
                             QEMUTimerListNotifyCB *cb,
                             void *opaque)
{
    QEMUTimerList *timer_list;
    QEMUClock *clock = qemu_clock_ptr(type);

    timer_list = g_new0(QEMUTimerList, 1);
    qemu_event_init(&timer_list->timers_done_ev, true);
    timer_list->clock = clock;
    timer_list->notify_cb = cb;
    timer_list->notify_opaque = opaque;
    qemu_mutex_init(&timer_list->active_timers_lock);
    QLIST_INSERT_HEAD(&clock->timerlists, timer_list, list);
    return timer_list;
}

void timerlist_free(QEMUTimerList *timer_list)
{
    assert(!timerlist_has_timers(timer_list));
    if (timer_list->clock) {
        QLIST_REMOVE(timer_list, list);
    }
    qemu_mutex_destroy(&timer_list->active_timers_lock);
    g_free(timer_list);
}

static void qemu_clock_init(QEMUClockType type, QEMUTimerListNotifyCB *notify_cb)
{
    QEMUClock *clock = qemu_clock_ptr(type);

    /* Assert that the clock of type TYPE has not been initialized yet. */
    assert(main_loop_tlg.tl[type] == NULL);

    clock->type = type;
    clock->enabled = (type == QEMU_CLOCK_VIRTUAL ? false : true);
    QLIST_INIT(&clock->timerlists);
    main_loop_tlg.tl[type] = timerlist_new(type, notify_cb, NULL);
}

bool qemu_clock_use_for_deadline(QEMUClockType type)
{
    return !(icount_enabled() && (type == QEMU_CLOCK_VIRTUAL));
}

void qemu_clock_notify(QEMUClockType type)
{
    QEMUTimerList *timer_list;
    QEMUClock *clock = qemu_clock_ptr(type);
    QLIST_FOREACH(timer_list, &clock->timerlists, list) {
        timerlist_notify(timer_list);
    }
}

/* Disabling the clock will wait for related timerlists to stop
 * executing qemu_run_timers.  Thus, this functions should not
 * be used from the callback of a timer that is based on @clock.
 * Doing so would cause a deadlock.
 *
 * Caller should hold BQL.
 */
void qemu_clock_enable(QEMUClockType type, bool enabled)
{
    QEMUClock *clock = qemu_clock_ptr(type);
    QEMUTimerList *tl;
    bool old = clock->enabled;
    clock->enabled = enabled;
    if (enabled && !old) {
        qemu_clock_notify(type);
    } else if (!enabled && old) {
        QLIST_FOREACH(tl, &clock->timerlists, list) {
            qemu_event_wait(&tl->timers_done_ev);
        }
    }
}

bool timerlist_has_timers(QEMUTimerList *timer_list)
{
    return !!qatomic_read(&timer_list->active_timers);
}

bool qemu_clock_has_timers(QEMUClockType type)
{
    return timerlist_has_timers(
        main_loop_tlg.tl[type]);
}

bool timerlist_expired(QEMUTimerList *timer_list)
{
    int64_t expire_time = 0;

    if (!qatomic_read(&timer_list->active_timers)) {
        return false;
    }

    WITH_QEMU_LOCK_GUARD(&timer_list->active_timers_lock) {
        if (!timer_list->active_timers) {
            return false;
        }
        expire_time = timer_list->active_timers->expire_time;
    }

    return expire_time <= qemu_clock_get_ns(timer_list->clock->type);
}

bool qemu_clock_expired(QEMUClockType type)
{
    return timerlist_expired(
        main_loop_tlg.tl[type]);
}

/*
 * As above, but return -1 for no deadline, and do not cap to 2^32
 * as we know the result is always positive.
 */

int64_t timerlist_deadline_ns(QEMUTimerList *timer_list)
{
    int64_t delta;
    int64_t expire_time = 0;

    if (!qatomic_read(&timer_list->active_timers)) {
        return -1;
    }

    if (!timer_list->clock->enabled) {
        return -1;
    }

    /* The active timers list may be modified before the caller uses our return
     * value but ->notify_cb() is called when the deadline changes.  Therefore
     * the caller should notice the change and there is no race condition.
     */
    WITH_QEMU_LOCK_GUARD(&timer_list->active_timers_lock) {
        if (!timer_list->active_timers) {
            return -1;
        }
        expire_time = timer_list->active_timers->expire_time;
    }

    delta = expire_time - qemu_clock_get_ns(timer_list->clock->type);

    if (delta <= 0) {
        return 0;
    }

    return delta;
}

/* Calculate the soonest deadline across all timerlists attached
 * to the clock. This is used for the icount timeout so we
 * ignore whether or not the clock should be used in deadline
 * calculations.
 */
int64_t qemu_clock_deadline_ns_all(QEMUClockType type, int attr_mask)
{
    int64_t deadline = -1;
    int64_t delta;
    int64_t expire_time;
    QEMUTimer *ts;
    QEMUTimerList *timer_list;
    QEMUClock *clock = qemu_clock_ptr(type);

    if (!clock->enabled) {
        return -1;
    }

    QLIST_FOREACH(timer_list, &clock->timerlists, list) {
        if (!qatomic_read(&timer_list->active_timers)) {
            continue;
        }
        qemu_mutex_lock(&timer_list->active_timers_lock);
        ts = timer_list->active_timers;
        /* Skip all external timers */
        while (ts && (ts->attributes & ~attr_mask)) {
            ts = ts->next;
        }
        if (!ts) {
            qemu_mutex_unlock(&timer_list->active_timers_lock);
            continue;
        }
        expire_time = ts->expire_time;
        qemu_mutex_unlock(&timer_list->active_timers_lock);

        delta = expire_time - qemu_clock_get_ns(type);
        if (delta <= 0) {
            delta = 0;
        }
        deadline = qemu_soonest_timeout(deadline, delta);
    }
    return deadline;
}

void timerlist_notify(QEMUTimerList *timer_list)
{
    if (timer_list->notify_cb) {
        timer_list->notify_cb(timer_list->notify_opaque, timer_list->clock->type);
    } else {
        qemu_notify_event();
    }
}

/* Transition function to convert a nanosecond timeout to ms
 * This is used where a system does not support ppoll
 */
int qemu_timeout_ns_to_ms(int64_t ns)
{
    int64_t ms;
    if (ns < 0) {
        return -1;
    }

    if (!ns) {
        return 0;
    }

    /* Always round up, because it's better to wait too long than to wait too
     * little and effectively busy-wait
     */
    ms = DIV_ROUND_UP(ns, SCALE_MS);

    /* To avoid overflow problems, limit this to 2^31, i.e. approx 25 days */
    return MIN(ms, INT32_MAX);
}


#if defined(XBOX) && (defined(CONFIG_DARWIN) || defined(_WIN32))
/*
 * Sleep on a timer until shortly before a deadline and leave the remainder
 * to be busy-waited.
 *
 * How long before the deadline to wake up follows how late the timer has
 * recently been. Where it cannot be relied on, this degrades to busy-waiting
 * all the way.
 */
#ifdef CONFIG_DARWIN
#define XBOX_SLEEP_MARGIN_MIN_NS 100000
#else
/* TEST ONLY: XEMU_SLEEP_MARGIN_MIN_US in the environment replaces this. */
static int64_t xbox_sleep_margin_min_ns = 600000;
#define XBOX_SLEEP_MARGIN_MIN_NS xbox_sleep_margin_min_ns
#endif
#define XBOX_SLEEP_MARGIN_MAX_NS 1250000

/* Keep a decaying maximum of the lateness, with some headroom. */
static int64_t xbox_sleep_margin_update(int64_t margin, int64_t late)
{
    late = MAX(late + late / 4, XBOX_SLEEP_MARGIN_MIN_NS);
    if (late > margin) {
        return MIN(late, XBOX_SLEEP_MARGIN_MAX_NS);
    }
    return margin - (margin - late) / 64;
}
#endif

#if defined(XBOX) && defined(CONFIG_DARWIN)
/*
 * Ordinary sleeps on macOS are coalesced, and return late by about half of
 * the time asked for. A kqueue timer marked critical is only late by tens
 * of microseconds.
 */
typedef struct XboxSleepState {
    bool initialized;
    int kq;
    int64_t margin;
    Notifier atexit;
} XboxSleepState;

static __thread XboxSleepState xbox_sleep_state;

static void xbox_sleep_atexit(Notifier *n, void *unused)
{
    XboxSleepState *s = container_of(n, XboxSleepState, atexit);

    if (s->kq >= 0) {
        close(s->kq);
    }
}

static void xbox_sleep_before(int64_t now, int64_t end)
{
    XboxSleepState *s = &xbox_sleep_state;
    struct kevent ev;
    int64_t target, late;

    if (!s->initialized) {
        s->initialized = true;
        s->kq = kqueue();
        s->margin = XBOX_SLEEP_MARGIN_MIN_NS;
        s->atexit.notify = xbox_sleep_atexit;
        qemu_thread_atexit_add(&s->atexit);
    }

    target = end - s->margin;
    if (s->kq < 0 || target <= now) {
        /* Not sleeping this time. Forget past lateness gradually. */
        s->margin = MAX(s->margin - s->margin / 64, XBOX_SLEEP_MARGIN_MIN_NS);
        return;
    }

    EV_SET(&ev, 0, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
           NOTE_NSECONDS | NOTE_CRITICAL, target - now, NULL);
    if (kevent(s->kq, &ev, 1, &ev, 1, NULL) < 0) {
        return;
    }

    late = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - target;
    s->margin = xbox_sleep_margin_update(s->margin, late);
}
#endif

#if defined(XBOX) && defined(_WIN32)
/*
 * On Windows, sleep on a high resolution waitable timer. These exist from
 * Windows 10 version 1803; where one cannot be created, busy-wait all the
 * way as before.
 *
 * By the measurements others have published, such a timer expires only on a
 * tick of a clock of about 0.5 ms, and not before the time asked for. So it
 * can be most of a tick late however little margin is left, and it is on
 * time only if the margin reaches back to the last tick before the deadline.
 * Hence the minimum margin of a tick and some. With a smaller minimum, the
 * margin would follow the lateness down until it is too small, miss the
 * deadline by the rest of a tick, and start over.
 *
 * The timer is waited for together with the caller's handles, so anything
 * else that becomes ready ends the sleep.
 */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* Ends the sleep if the timer does not. The timer is never set this long. */
#define XBOX_SLEEP_BACKSTOP_MS 2

typedef struct XboxSleepState {
    bool initialized;
    HANDLE timer;
    int64_t margin;
    Notifier atexit;
} XboxSleepState;

static __thread XboxSleepState xbox_sleep_state;

static void xbox_sleep_atexit(Notifier *n, void *unused)
{
    XboxSleepState *s = container_of(n, XboxSleepState, atexit);

    if (s->timer) {
        CloseHandle(s->timer);
    }
}

/*
 * TEST ONLY, not for merging. Every few seconds, print to stderr what the
 * waits for near deadlines in qemu_poll_ns() did, for the thread calling it.
 *
 * Environment, read once per thread:
 *   XEMU_SLEEP_DISABLE=1          never sleep: the busy-wait as it was
 *   XEMU_SLEEP_MARGIN_MIN_US=n    minimum margin, instead of 600
 *   XEMU_SLEEP_STATS_SECS=n       seconds between reports, instead of 5
 */
#define XBOX_SLEEP_STATS_MAX 131072

typedef struct XboxSleepStats {
    int64_t period;      /* ns between reports */
    int64_t t0;          /* when this interval began */
    int64_t cpu0;        /* CPU time of the thread then, ns */
    uint64_t deadlines;  /* waits that ran to their deadline */
    uint64_t late100;    /* of those, over more than 100 us after it */
    uint64_t others;     /* waits ended early by another handle */
    uint64_t sleeps;     /* waits for the timer */
    uint64_t timer;      /* of those, ended by the timer */
    uint64_t backstops;  /* ended by the backstop, after the target */
    uint64_t cut;        /* ended before the target by neither: APC, error */
    int64_t spin_ns;     /* time busy-waited */
    int64_t sleep_ns;    /* time in the wait for the timer */
    uint32_t n_late;
    uint32_t n_tlate;
    int32_t *late;       /* ns from the deadline to the end of the wait */
    int32_t *tlate;      /* ns from the timer's target to waking up */
} XboxSleepStats;

static __thread XboxSleepStats xbox_sleep_stats;

static int64_t xbox_sleep_stats_cpu_ns(void)
{
    FILETIME created, exited, kernel, user;
    ULARGE_INTEGER k, u;

    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel,
                        &user)) {
        return 0;
    }
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    return (int64_t)(k.QuadPart + u.QuadPart) * 100;
}

static int xbox_sleep_stats_cmp(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;

    return (x > y) - (x < y);
}

/* Sorts @v. Prints the median, the 99th percentile and the maximum in us. */
static void xbox_sleep_stats_dist(const char *what, int32_t *v, uint32_t n)
{
    if (!n) {
        fprintf(stderr, "%s -", what);
        return;
    }
    qsort(v, n, sizeof(*v), xbox_sleep_stats_cmp);
    fprintf(stderr, "%s p50 %.1f p99 %.1f max %.1f us", what, v[n / 2] / 1e3,
            v[(uint64_t)n * 99 / 100] / 1e3, v[n - 1] / 1e3);
}

static void xbox_sleep_stats_init(XboxSleepState *s)
{
    XboxSleepStats *st = &xbox_sleep_stats;
    const char *e;

    e = getenv("XEMU_SLEEP_MARGIN_MIN_US");
    if (e && atoi(e) > 0) {
        xbox_sleep_margin_min_ns = MIN(atoi(e) * 1000LL,
                                       XBOX_SLEEP_MARGIN_MAX_NS);
        s->margin = xbox_sleep_margin_min_ns;
    }
    e = getenv("XEMU_SLEEP_DISABLE");
    if (e && atoi(e) && s->timer) {
        CloseHandle(s->timer);
        s->timer = NULL;
        fprintf(stderr, "xbox-sleep: disabled by XEMU_SLEEP_DISABLE\n");
    } else {
        fprintf(stderr, "xbox-sleep: high resolution timer %s, minimum "
                "margin %" PRId64 " us\n",
                s->timer ? "created" : "NOT available (busy-waiting)",
                xbox_sleep_margin_min_ns / 1000);
    }
    e = getenv("XEMU_SLEEP_STATS_SECS");
    st->period = (e && atoi(e) > 0 ? atoi(e) : 5) * 1000000000LL;
    st->late = g_new(int32_t, XBOX_SLEEP_STATS_MAX);
    st->tlate = g_new(int32_t, XBOX_SLEEP_STATS_MAX);
    st->t0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    st->cpu0 = xbox_sleep_stats_cpu_ns();
    fflush(stderr);
}

static void xbox_sleep_stats_report(int64_t now)
{
    XboxSleepStats *st = &xbox_sleep_stats;
    double wall = now - st->t0;
    int64_t cpu;

    if (!st->late || now - st->t0 < st->period) {
        return;
    }
    cpu = xbox_sleep_stats_cpu_ns();
    fprintf(stderr, "xbox-sleep: %.2f s: %" PRIu64 " deadlines, ", wall / 1e9,
            st->deadlines);
    xbox_sleep_stats_dist("late", st->late, st->n_late);
    fprintf(stderr, ", >100us %.3f%%; spin %.1f%% of wall, thread cpu %.1f%%; "
            "margin %" PRId64 " us; %" PRIu64 " sleeps (%.1f%% of wall): "
            "timer %" PRIu64 ", backstop %" PRIu64 ", cut short %" PRIu64 ", ",
            st->deadlines ? 100.0 * st->late100 / st->deadlines : 0.0,
            100.0 * st->spin_ns / wall, 100.0 * (cpu - st->cpu0) / wall,
            xbox_sleep_state.margin / 1000, st->sleeps,
            100.0 * st->sleep_ns / wall, st->timer, st->backstops, st->cut);
    xbox_sleep_stats_dist("timer late", st->tlate, st->n_tlate);
    fprintf(stderr, "; %" PRIu64 " waits ended by another handle%s\n",
            st->others,
            st->deadlines > XBOX_SLEEP_STATS_MAX ? " (samples truncated)" : "");
    fflush(stderr);

    st->deadlines = st->late100 = st->others = 0;
    st->sleeps = st->timer = st->backstops = st->cut = 0;
    st->spin_ns = st->sleep_ns = 0;
    st->n_late = st->n_tlate = 0;
    /* Leave the time spent printing out of the next interval. */
    st->t0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    st->cpu0 = xbox_sleep_stats_cpu_ns();
}

/* A wait ran to its deadline @end; it busy-waited from @spin_start to @now. */
static void xbox_sleep_stats_deadline(int64_t spin_start, int64_t now,
                                      int64_t end)
{
    XboxSleepStats *st = &xbox_sleep_stats;

    if (!st->late) {
        return;
    }
    st->deadlines++;
    st->late100 += now - end > 100000;
    st->spin_ns += now - spin_start;
    if (st->n_late < XBOX_SLEEP_STATS_MAX) {
        st->late[st->n_late++] = MIN(now - end, INT32_MAX);
    }
    xbox_sleep_stats_report(now);
}

/*
 * Returns true if something other than the timer ended the sleep. In that
 * case there is no more waiting to do: @fds have been polled, and @ret is
 * what g_poll() returns for them.
 */
static bool xbox_sleep_before(GPollFD *fds, guint nfds, int64_t now,
                              int64_t end, int *ret)
{
    XboxSleepState *s = &xbox_sleep_state;
    GPollFD pfds[MAXIMUM_WAIT_OBJECTS];
    LARGE_INTEGER due;
    int64_t target;
    guint n, i;
    int ready;

    if (!s->initialized) {
        s->initialized = true;
        s->timer = CreateWaitableTimerExW(NULL, NULL,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
        s->margin = XBOX_SLEEP_MARGIN_MIN_NS;
        s->atexit.notify = xbox_sleep_atexit;
        qemu_thread_atexit_add(&s->atexit);
        xbox_sleep_stats_init(s);
    }

    target = end - s->margin;
    if (!s->timer || target <= now) {
        /* Not sleeping this time. Forget past lateness gradually. */
        s->margin = MAX(s->margin - s->margin / 64, XBOX_SLEEP_MARGIN_MIN_NS);
        return false;
    }

    /*
     * A negative due time is relative, in units of 100 ns. Setting the timer
     * also makes it nonsignaled, if an earlier sleep left it signaled.
     */
    due.QuadPart = MIN(-(target - now) / 100, -1);
    if (!SetWaitableTimer(s->timer, &due, 0, NULL, NULL, FALSE)) {
        return false;
    }

    /*
     * g_poll() takes up to MAXIMUM_WAIT_OBJECTS handles without resorting to
     * threads or leaving some out. The timer is one of them. Any of the
     * caller's that do not fit are not watched during the sleep, as none were
     * before.
     */
    pfds[0].fd = (DWORD_PTR)s->timer;
    pfds[0].events = G_IO_IN;
    pfds[0].revents = 0;
    n = MIN(nfds, MAXIMUM_WAIT_OBJECTS - 1);
    for (i = 0; i < n; i++) {
        pfds[i + 1] = fds[i];
        pfds[i + 1].revents = 0;
    }
    ready = g_poll(pfds, n + 1, XBOX_SLEEP_BACKSTOP_MS);
    xbox_sleep_stats.sleep_ns -= now;
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    xbox_sleep_stats.sleep_ns += now;
    xbox_sleep_stats.sleeps++;
    if (pfds[0].revents) {
        xbox_sleep_stats.timer++;
        if (xbox_sleep_stats.n_tlate < XBOX_SLEEP_STATS_MAX) {
            xbox_sleep_stats.tlate[xbox_sleep_stats.n_tlate++] =
                MIN(now - target, INT32_MAX);
        }
    } else if (ready == 0 && now >= target) {
        xbox_sleep_stats.backstops++;
    } else if (ready <= 0) {
        xbox_sleep_stats.cut++;
    }

    if (pfds[0].revents) {
        ready--;
        s->margin = xbox_sleep_margin_update(s->margin, now - target);
    } else {
        CancelWaitableTimer(s->timer);
        if (ready == 0 && now >= target) {
            /* The timer has not expired when it should have. */
            s->margin = xbox_sleep_margin_update(s->margin, now - target);
        }
    }
    if (ready <= 0) {
        return false;
    }

    /*
     * Something else is ready. Having been waited for, an auto-reset event or
     * a semaphore is no longer signaled and will not be found again, so add
     * what the wait found to what there is to find now.
     */
    *ret = g_poll(fds, nfds, 0);
    for (i = 0; i < n && *ret >= 0; i++) {
        if (pfds[i + 1].revents && !fds[i].revents) {
            fds[i].revents = pfds[i + 1].revents;
            (*ret)++;
        }
    }
    xbox_sleep_stats.others++;
    xbox_sleep_stats_report(now);
    return true;
}
#endif


/* qemu implementation of g_poll which uses a nanosecond timeout but is
 * otherwise identical to g_poll
 */
int qemu_poll_ns(GPollFD *fds, guint nfds, int64_t timeout)
{
#ifdef CONFIG_PPOLL
    if (timeout < 0) {
        return ppoll((struct pollfd *)fds, nfds, NULL, NULL);
    } else {
        struct timespec ts;
        int64_t tvsec = timeout / 1000000000LL;
        /* Avoid possibly overflowing and specifying a negative number of
         * seconds, which would turn a very long timeout into a busy-wait.
         */
        if (tvsec > (int64_t)INT32_MAX) {
            tvsec = INT32_MAX;
        }
        ts.tv_sec = tvsec;
        ts.tv_nsec = timeout % 1000000000LL;
        return ppoll((struct pollfd *)fds, nfds, &ts, NULL);
    }
#else

#ifdef XBOX
    /* Timers are facilitated by this function. Busy-wait if the deadline is
     * near, to avoid missing deadlines due to costly sleeps.
     */
    #define XBOX_BUSYWAIT_THRESHOLD_NS 1250000
    if ((0 < timeout) && (timeout < XBOX_BUSYWAIT_THRESHOLD_NS)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        int64_t end = now + timeout;
#ifdef CONFIG_DARWIN
        xbox_sleep_before(now, end);
        now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
#endif
#ifdef _WIN32
        int ret;
        int64_t spin_start;

        if (xbox_sleep_before(fds, nfds, now, end, &ret)) {
            return ret;
        }
        now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        spin_start = now;
#endif
        while (now < end) {
            now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        }
#ifdef _WIN32
        xbox_sleep_stats_deadline(spin_start, now, end);
#endif
        timeout = 0;
    }
#endif

    return g_poll(fds, nfds, qemu_timeout_ns_to_ms(timeout));
#endif
}


void timer_init_full(QEMUTimer *ts,
                     QEMUTimerListGroup *timer_list_group, QEMUClockType type,
                     int scale, int attributes,
                     QEMUTimerCB *cb, void *opaque)
{
    if (!timer_list_group) {
        timer_list_group = &main_loop_tlg;
    }
    ts->timer_list = timer_list_group->tl[type];
    ts->cb = cb;
    ts->opaque = opaque;
    ts->scale = scale;
    ts->attributes = attributes;
    ts->expire_time = -1;
}

void timer_deinit(QEMUTimer *ts)
{
    assert(ts->expire_time == -1);
    ts->timer_list = NULL;
}

static void timer_del_locked(QEMUTimerList *timer_list, QEMUTimer *ts)
{
    QEMUTimer **pt, *t;

    ts->expire_time = -1;
    pt = &timer_list->active_timers;
    for(;;) {
        t = *pt;
        if (!t)
            break;
        if (t == ts) {
            qatomic_set(pt, t->next);
            break;
        }
        pt = &t->next;
    }
}

static bool timer_mod_ns_locked(QEMUTimerList *timer_list,
                                QEMUTimer *ts, int64_t expire_time)
{
    QEMUTimer **pt, *t;

    /* add the timer in the sorted list */
    pt = &timer_list->active_timers;
    for (;;) {
        t = *pt;
        if (!timer_expired_ns(t, expire_time)) {
            break;
        }
        pt = &t->next;
    }
    ts->expire_time = MAX(expire_time, 0);
    ts->next = *pt;
    qatomic_set(pt, ts);

    return pt == &timer_list->active_timers;
}

static void timerlist_rearm(QEMUTimerList *timer_list)
{
    timerlist_notify(timer_list);
}

/* stop a timer, but do not dealloc it */
void timer_del(QEMUTimer *ts)
{
    QEMUTimerList *timer_list = ts->timer_list;

    if (timer_list) {
        qemu_mutex_lock(&timer_list->active_timers_lock);
        timer_del_locked(timer_list, ts);
        qemu_mutex_unlock(&timer_list->active_timers_lock);
    }
}

/* modify the current timer so that it will be fired when current_time
   >= expire_time. The corresponding callback will be called. */
void timer_mod_ns(QEMUTimer *ts, int64_t expire_time)
{
    QEMUTimerList *timer_list = ts->timer_list;
    bool rearm;

    qemu_mutex_lock(&timer_list->active_timers_lock);
    timer_del_locked(timer_list, ts);
    rearm = timer_mod_ns_locked(timer_list, ts, expire_time);
    qemu_mutex_unlock(&timer_list->active_timers_lock);

    if (rearm) {
        timerlist_rearm(timer_list);
    }
}

/* modify the current timer so that it will be fired when current_time
   >= expire_time or the current deadline, whichever comes earlier.
   The corresponding callback will be called. */
void timer_mod_anticipate_ns(QEMUTimer *ts, int64_t expire_time)
{
    QEMUTimerList *timer_list = ts->timer_list;
    bool rearm = false;

    WITH_QEMU_LOCK_GUARD(&timer_list->active_timers_lock) {
        if (ts->expire_time == -1 || ts->expire_time > expire_time) {
            if (ts->expire_time != -1) {
                timer_del_locked(timer_list, ts);
            }
            rearm = timer_mod_ns_locked(timer_list, ts, expire_time);
        } else {
            rearm = false;
        }
    }
    if (rearm) {
        timerlist_rearm(timer_list);
    }
}

void timer_mod(QEMUTimer *ts, int64_t expire_time)
{
    timer_mod_ns(ts, expire_time * ts->scale);
}

void timer_mod_anticipate(QEMUTimer *ts, int64_t expire_time)
{
    timer_mod_anticipate_ns(ts, expire_time * ts->scale);
}

bool timer_pending(const QEMUTimer *ts)
{
    return ts->expire_time >= 0;
}

bool timer_expired(const QEMUTimer *timer_head, int64_t current_time)
{
    return timer_expired_ns(timer_head, current_time * timer_head->scale);
}

bool timerlist_run_timers(QEMUTimerList *timer_list)
{
    QEMUTimer *ts;
    int64_t current_time;
    bool progress = false;
    QEMUTimerCB *cb;
    void *opaque;

    if (!qatomic_read(&timer_list->active_timers)) {
        return false;
    }

    qemu_event_reset(&timer_list->timers_done_ev);
    if (!timer_list->clock->enabled) {
        goto out;
    }

    switch (timer_list->clock->type) {
    case QEMU_CLOCK_REALTIME:
        break;
    default:
    case QEMU_CLOCK_VIRTUAL:
        break;
    case QEMU_CLOCK_HOST:
        if (!replay_checkpoint(CHECKPOINT_CLOCK_HOST)) {
            goto out;
        }
        break;
    case QEMU_CLOCK_VIRTUAL_RT:
        if (!replay_checkpoint(CHECKPOINT_CLOCK_VIRTUAL_RT)) {
            goto out;
        }
        break;
    }

    /*
     * Extract expired timers from active timers list and process them.
     *
     * In rr mode we need "filtered" checkpointing for virtual clock.  The
     * checkpoint must be recorded/replayed before processing any non-EXTERNAL timer,
     * and that must only be done once since the clock value stays the same. Because
     * non-EXTERNAL timers may appear in the timers list while it being processed,
     * the checkpoint can be issued at a time until no timers are left and we are
     * done".
     */
    current_time = qemu_clock_get_ns(timer_list->clock->type);
    qemu_mutex_lock(&timer_list->active_timers_lock);
    while ((ts = timer_list->active_timers)) {
        if (!timer_expired_ns(ts, current_time)) {
            /* No expired timers left.  The checkpoint can be skipped
             * if no timers fired or they were all external.
             */
            break;
        }
        /* Checkpoint for virtual clock is redundant in cases where
         * it's being triggered with only non-EXTERNAL timers, because
         * these timers don't change guest state directly.
         */
        if (replay_mode != REPLAY_MODE_NONE
            && timer_list->clock->type == QEMU_CLOCK_VIRTUAL
            && !(ts->attributes & QEMU_TIMER_ATTR_EXTERNAL)
            && !replay_checkpoint(CHECKPOINT_CLOCK_VIRTUAL)) {
            qemu_mutex_unlock(&timer_list->active_timers_lock);
            goto out;
        }

        /* remove timer from the list before calling the callback */
        timer_list->active_timers = ts->next;
        ts->next = NULL;
        ts->expire_time = -1;
        cb = ts->cb;
        opaque = ts->opaque;

        /* run the callback (the timer list can be modified) */
        qemu_mutex_unlock(&timer_list->active_timers_lock);
        cb(opaque);
        qemu_mutex_lock(&timer_list->active_timers_lock);

        progress = true;
    }
    qemu_mutex_unlock(&timer_list->active_timers_lock);

out:
    qemu_event_set(&timer_list->timers_done_ev);
    return progress;
}

bool qemu_clock_run_timers(QEMUClockType type)
{
    return timerlist_run_timers(main_loop_tlg.tl[type]);
}

void timerlistgroup_init(QEMUTimerListGroup *tlg,
                         QEMUTimerListNotifyCB *cb, void *opaque)
{
    QEMUClockType type;
    for (type = 0; type < QEMU_CLOCK_MAX; type++) {
        tlg->tl[type] = timerlist_new(type, cb, opaque);
    }
}

void timerlistgroup_deinit(QEMUTimerListGroup *tlg)
{
    QEMUClockType type;
    for (type = 0; type < QEMU_CLOCK_MAX; type++) {
        timerlist_free(tlg->tl[type]);
    }
}

bool timerlistgroup_run_timers(QEMUTimerListGroup *tlg)
{
    QEMUClockType type;
    bool progress = false;
    for (type = 0; type < QEMU_CLOCK_MAX; type++) {
        progress |= timerlist_run_timers(tlg->tl[type]);
    }
    return progress;
}

int64_t timerlistgroup_deadline_ns(QEMUTimerListGroup *tlg)
{
    int64_t deadline = -1;
    QEMUClockType type;
    for (type = 0; type < QEMU_CLOCK_MAX; type++) {
        if (qemu_clock_use_for_deadline(type)) {
            deadline = qemu_soonest_timeout(deadline,
                                            timerlist_deadline_ns(tlg->tl[type]));
        }
    }
    return deadline;
}

int64_t qemu_clock_get_ns(QEMUClockType type)
{
    switch (type) {
    case QEMU_CLOCK_REALTIME:
        return get_clock();
    default:
    case QEMU_CLOCK_VIRTUAL:
        return cpus_get_virtual_clock();
    case QEMU_CLOCK_HOST:
        return REPLAY_CLOCK(REPLAY_CLOCK_HOST, get_clock_realtime());
    case QEMU_CLOCK_VIRTUAL_RT:
        return REPLAY_CLOCK(REPLAY_CLOCK_VIRTUAL_RT, cpu_get_clock());
    }
}

static void qemu_virtual_clock_set_ns(int64_t time)
{
    return cpus_set_virtual_clock(time);
}

void qemu_init_clocks(QEMUTimerListNotifyCB *notify_cb)
{
    QEMUClockType type;
    for (type = 0; type < QEMU_CLOCK_MAX; type++) {
        qemu_clock_init(type, notify_cb);
    }

#ifdef CONFIG_PRCTL_PR_SET_TIMERSLACK
    prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
#endif
}

uint64_t timer_expire_time_ns(const QEMUTimer *ts)
{
    return timer_pending(ts) ? ts->expire_time : -1;
}

bool qemu_clock_run_all_timers(void)
{
    bool progress = false;
    QEMUClockType type;

    for (type = 0; type < QEMU_CLOCK_MAX; type++) {
        if (qemu_clock_use_for_deadline(type)) {
            progress |= qemu_clock_run_timers(type);
        }
    }

    return progress;
}

int64_t qemu_clock_advance_virtual_time(int64_t dest)
{
    int64_t clock = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    AioContext *aio_context;
    aio_context = qemu_get_aio_context();
    while (clock < dest) {
        int64_t deadline = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL,
                                                      QEMU_TIMER_ATTR_ALL);
        int64_t warp = qemu_soonest_timeout(dest - clock, deadline);

        qemu_virtual_clock_set_ns(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + warp);

        qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
        timerlist_run_timers(aio_context->tlg.tl[QEMU_CLOCK_VIRTUAL]);
        clock = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    qemu_clock_notify(QEMU_CLOCK_VIRTUAL);

    return clock;
}
