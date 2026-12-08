/*
 * framelock timing core (v3).
 *
 * Design principles:
 *  - Exact double-precision timeline grid: t_k = anchor + round(k * 1e9 / fps).
 *    Zero cumulative drift even for fractional targets like 29.9994 or 59.94 fps.
 *  - Two-phase lock-free wait: fl_tick_begin() computes the deadline under lock,
 *    fl_wait_until() sleeps + spins with NO locks held, fl_tick_end() updates
 *    telemetry under lock. Other Vulkan threads never stall on the sleeper.
 *  - Adaptive sleep overshoot compensation: tracks actual clock_nanosleep wakeup
 *    latency and widens the sleep lead margin automatically if the OS scheduler
 *    oversleeps, then gently decays back to spin_ns.
 *  - Double-judder-free hitch recovery: tiny lateness (<= resync_thresh_ns, max 2 ms)
 *    keeps the grid for phase stability; larger stalls or OS oversleeps re-anchor
 *    immediately so the next frame gets a full, even interval instead of a jarring
 *    short catch-up frame.
 *  - Welford online variance for numerically exact standard deviation.
 */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define FL_NS_PER_SEC 1000000000LL
#define FL_STATS_WINDOW_NS (10LL * FL_NS_PER_SEC)

typedef struct {
    double fps;
    double period_ns;         /* exact 1e9 / fps, 0 = measure only */
    int64_t ref_ns;           /* reference interval for hitch counting */
    int64_t spin_ns;          /* base busy-wait window (0 = pure sleep) */
    int64_t sleep_margin_ns;  /* adaptive sleep lead time (>= spin_ns) */
    int64_t max_margin_ns;    /* upper bound on adaptive lead time */
    int64_t resync_thresh_ns; /* lateness/oversleep threshold to re-anchor */

    int64_t anchor_ns;        /* grid t0, 0 = unanchored */
    uint64_t grid_idx;        /* next frame index on grid */

    /* stats, reset every FL_STATS_WINDOW_NS */
    int64_t last_release_ns, last_arrival_ns, win_start_ns;
    uint64_t n, n_hitch, n_late, n_resync, n_oversleep;
    double mean, m2, minv, maxv;     /* release intervals (ms) */
    double a_mean, a_m2, a_max;      /* arrival intervals (ms) */
    double wait_sum;                 /* total wait time (ms) */
} fl_limiter;

static inline int64_t fl_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * FL_NS_PER_SEC + ts.tv_nsec;
}

static inline void fl_cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

static inline void fl_wait_until(int64_t deadline, int64_t sleep_margin_ns, int64_t *out_overshoot_ns)
{
    int64_t overshoot = 0;
    int64_t now = fl_now();

    if (sleep_margin_ns <= 0) {
        /* Pure kernel sleep mode (FRAMELOCK_SPIN_US=0). */
        if (deadline > now) {
            struct timespec ts = { (time_t)(deadline / FL_NS_PER_SEC),
                                   (long)(deadline % FL_NS_PER_SEC) };
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
            }
            overshoot = fl_now() - deadline;
        }
        if (out_overshoot_ns) *out_overshoot_ns = overshoot;
        return;
    }

    if (deadline - now > sleep_margin_ns + 200000LL) {
        int64_t wake_target = deadline - sleep_margin_ns;
        if (wake_target > 0) {
            struct timespec ts = { (time_t)(wake_target / FL_NS_PER_SEC),
                                   (long)(wake_target % FL_NS_PER_SEC) };
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
            }
            overshoot = fl_now() - wake_target;
        }
    }

    while (fl_now() < deadline)
        fl_cpu_relax();

    if (out_overshoot_ns) *out_overshoot_ns = overshoot;
}

static inline void fl_init(fl_limiter *L, double fps, int64_t spin_ns)
{
    *L = (fl_limiter){ 0 };
    if (fps > 0.0) {
        L->fps = fps;
        L->period_ns = 1e9 / fps;
        L->ref_ns = (int64_t)llround(L->period_ns);
        int64_t max_m = spin_ns + 4000000LL;
        int64_t third = L->ref_ns / 3;
        if (max_m > third) max_m = third;
        if (max_m < spin_ns) max_m = spin_ns;
        L->spin_ns = spin_ns;
        L->sleep_margin_ns = spin_ns;
        L->max_margin_ns = max_m;

        int64_t rt = L->ref_ns / 8;
        if (rt > 2000000LL) rt = 2000000LL;
        if (rt < 500000LL) rt = 500000LL;
        L->resync_thresh_ns = rt;
    }
    L->minv = 1e30;
}

/* Measure-only meter (never waits); ref_fps sets the hitch threshold. */
static inline void fl_init_meter(fl_limiter *L, double ref_fps)
{
    fl_init(L, 0.0, 0);
    L->ref_ns = ref_fps > 0.0 ? (int64_t)llround(1e9 / ref_fps) : 0;
}

static inline void fl_reset_grid(fl_limiter *L)
{
    L->anchor_ns = 0;
    L->grid_idx = 0;
}

static inline void fl_account(fl_limiter *L, int64_t arrival, int64_t release)
{
    if (L->last_release_ns) {
        double iv = (double)(release - L->last_release_ns) / 1e6;
        double av = (double)(arrival - L->last_arrival_ns) / 1e6;
        L->n++;
        double dn = (double)L->n;

        double delta = iv - L->mean;
        L->mean += delta / dn;
        L->m2 += delta * (iv - L->mean);
        if (iv < L->minv) L->minv = iv;
        if (iv > L->maxv) L->maxv = iv;

        double adelta = av - L->a_mean;
        L->a_mean += adelta / dn;
        L->a_m2 += adelta * (av - L->a_mean);
        if (av > L->a_max) L->a_max = av;

        L->wait_sum += (double)(release - arrival) / 1e6;
        if (L->ref_ns > 0 && iv > 1.25 * (double)L->ref_ns / 1e6)
            L->n_hitch++;
    }
    if (!L->win_start_ns) L->win_start_ns = release;
    L->last_release_ns = release;
    L->last_arrival_ns = arrival;
}

/*
 * Phase 1 (call under lock): compute deadline for this frame.
 * Returns deadline > 0 if caller should wait with fl_wait_until() after unlocking,
 * or 0 if frame should be released immediately (first frame, late, or measure-only).
 */
static inline int64_t fl_tick_begin(fl_limiter *L, int64_t arrival, int64_t *out_margin_ns)
{
    if (out_margin_ns) *out_margin_ns = L->sleep_margin_ns;
    if (L->period_ns <= 0.0) return 0;

    if (!L->anchor_ns) {
        L->anchor_ns = arrival;
        L->grid_idx = 1;
        return 0;
    }

    int64_t deadline = L->anchor_ns + (int64_t)llround((double)L->grid_idx * L->period_ns);
    int64_t late = arrival - deadline;
    if (late <= 0) {
        L->grid_idx++;
        return deadline;
    }

    L->n_late++;
    if (late > L->resync_thresh_ns) {
        /* Real stall: re-anchor so the next frame gets a full, even interval. */
        L->anchor_ns = arrival;
        L->grid_idx = 1;
        L->n_resync++;
    } else {
        /* Small jitter (<= resync_thresh_ns): preserve long-term phase. */
        L->grid_idx++;
    }
    return 0;
}

/*
 * Phase 3 (call under lock): record completion, adapt sleep margin, account stats.
 */
static inline void fl_tick_end(fl_limiter *L, int64_t arrival, int64_t deadline,
                               int64_t release, int64_t sleep_overshoot_ns)
{
    if (deadline > 0) {
        int64_t miss = release - deadline;
        if (miss > 100000LL) {
            L->n_oversleep++;
            if (L->spin_ns > 0) {
                int64_t want = L->sleep_margin_ns + miss + 500000LL;
                if (want > L->max_margin_ns) want = L->max_margin_ns;
                L->sleep_margin_ns = want;
            }
            if (miss > L->resync_thresh_ns) {
                /* OS preempted past deadline: re-anchor to avoid a short catch-up frame. */
                L->anchor_ns = release;
                L->grid_idx = 1;
                L->n_resync++;
            }
        } else if (L->spin_ns > 0 && sleep_overshoot_ns > 0) {
            int64_t needed = L->spin_ns + sleep_overshoot_ns + 250000LL;
            if (needed > L->sleep_margin_ns) {
                if (needed > L->max_margin_ns) needed = L->max_margin_ns;
                L->sleep_margin_ns = needed;
            } else if (L->sleep_margin_ns > L->spin_ns) {
                L->sleep_margin_ns -= 2000LL;
                if (L->sleep_margin_ns < L->spin_ns) L->sleep_margin_ns = L->spin_ns;
            }
        } else if (L->spin_ns > 0 && L->sleep_margin_ns > L->spin_ns) {
            L->sleep_margin_ns -= 2000LL;
            if (L->sleep_margin_ns < L->spin_ns) L->sleep_margin_ns = L->spin_ns;
        }
    }
    fl_account(L, arrival, release);
}

/* Single-threaded convenience wrapper. */
static inline int64_t fl_tick(fl_limiter *L)
{
    int64_t arrival = fl_now();
    int64_t margin = 0, overshoot = 0;
    int64_t deadline = fl_tick_begin(L, arrival, &margin);
    int64_t release = arrival;
    if (deadline > 0) {
        fl_wait_until(deadline, margin, &overshoot);
        release = fl_now();
    }
    fl_tick_end(L, arrival, deadline, release, overshoot);
    return release;
}

/* If the stats window is over, format a summary into buf, reset window stats, and return 1. */
static inline int fl_stats_line(fl_limiter *L, const char *label, char *buf, size_t size)
{
    if (!L->n || L->last_release_ns - L->win_start_ns < FL_STATS_WINDOW_NS)
        return 0;
    double n = (double)L->n;
    double sd = sqrt(fmax(0.0, L->m2 / n));
    double asd = sqrt(fmax(0.0, L->a_m2 / n));
    if (L->period_ns > 0.0)
        snprintf(buf, size,
                 "%s fps=%.2f | interval avg=%.3f sd=%.3f min=%.3f max=%.3f ms"
                 " | hitches(>1.25x)=%llu late=%llu resync=%llu oversleep=%llu"
                 " | arrival sd=%.2f max=%.2f ms | headroom avg=%.2f ms margin=%ldus",
                 label, 1000.0 / L->mean, L->mean, sd, L->minv, L->maxv,
                 (unsigned long long)L->n_hitch, (unsigned long long)L->n_late,
                 (unsigned long long)L->n_resync, (unsigned long long)L->n_oversleep,
                 asd, L->a_max, L->wait_sum / n, (long)(L->sleep_margin_ns / 1000));
    else
        snprintf(buf, size,
                 "%s fps=%.2f | interval avg=%.3f sd=%.3f min=%.3f max=%.3f ms | hitches(>1.25x)=%llu",
                 label, 1000.0 / L->mean, L->mean, sd, L->minv, L->maxv,
                 (unsigned long long)L->n_hitch);

    L->win_start_ns = L->last_release_ns;
    L->n = L->n_hitch = L->n_late = L->n_resync = L->n_oversleep = 0;
    L->mean = L->m2 = L->maxv = 0.0;
    L->a_mean = L->a_m2 = L->a_max = 0.0;
    L->wait_sum = 0.0;
    L->minv = 1e30;
    return 1;
}
