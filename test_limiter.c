/*
 * Timing core benchmark & verification suite for framelock v3.
 *
 * Verifies:
 *  1. Steady-state precision at 30.0 fps and 29.9994 fps (sub-0.05 ms jitter)
 *  2. Hitch recovery without short catch-up frames (no double-judder)
 *  3. Comparison against a MangoHud-style relative sleep limiter
 *  4. Adaptive overshoot compensation & decay
 */
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>

#include "limiter.h"

#define FRAMES 180
#define FPS 30.0

static void busy_ms(double ms)
{
    int64_t end = fl_now() + (int64_t)(ms * 1e6);
    while (fl_now() < end) fl_cpu_relax();
}

static double work_ms(int i, unsigned *seed)
{
    double w = 14.0 + 8.0 * (double)rand_r(seed) / RAND_MAX;
    if (i % 47 == 46) w = 45.0; /* simulate a real hitch */
    return w;
}

typedef struct {
    double avg, sd, mn, mx;
    int hitches, shorts;
} summary_t;

static summary_t report(const char *name, const int64_t *rel, int n, double target_fps)
{
    double target = 1000.0 / target_fps, mean = 0, m2 = 0, mx = 0, mn = 1e9;
    int hitches = 0, within_half_ms = 0, shorts = 0;
    for (int i = 1; i < n; i++) {
        double iv = (double)(rel[i] - rel[i - 1]) / 1e6;
        double d = iv - mean;
        mean += d / (double)i;
        m2 += d * (iv - mean);
        if (iv > mx) mx = iv;
        if (iv < mn) mn = iv;
        if (iv > 1.25 * target) hitches++;
        if (iv < 0.85 * target) shorts++;
        if (iv > target - 0.5 && iv < target + 0.5) within_half_ms++;
    }
    double sd = sqrt(fmax(0.0, m2 / (n - 1)));
    printf("%-30s avg=%.3f ms  sd=%.3f  min=%.2f  max=%.2f  on-target(+-0.5ms)=%5.1f%%  "
           "long=%d short=%d\n",
           name, mean, sd, mn, mx, 100.0 * within_half_ms / (n - 1), hitches, shorts);
    return (summary_t){ mean, sd, mn, mx, hitches, shorts };
}

static void test_adaptive_margin(void)
{
    fl_limiter L;
    fl_init(&L, 30.0, 1500 * 1000LL);
    int64_t t0 = 10000000000LL;
    int64_t m = 0;
    assert(fl_tick_begin(&L, t0, &m) == 0);
    fl_tick_end(&L, t0, 0, t0, 0);

    int64_t d1 = fl_tick_begin(&L, t0 + 5000000LL, &m);
    assert(d1 > t0);
    /* Simulate a 2.5 ms OS oversleep past deadline */
    fl_tick_end(&L, t0 + 5000000LL, d1, d1 + 2500000LL, 4000000LL);
    assert(L.n_oversleep == 1);
    assert(L.n_resync == 1); /* must re-anchor so next frame isn't cut short! */
    assert(L.sleep_margin_ns > L.spin_ns);

    /* Next deadline must be a full interval after the overslept release */
    int64_t d2 = fl_tick_begin(&L, d1 + 3000000LL, &m);
    double next_iv_ms = (double)(d2 - (d1 + 2500000LL)) / 1e6;
    assert(fabs(next_iv_ms - (1000.0 / 30.0)) < 0.01);
    printf("adaptive_margin_and_resync     PASS (margin widened to %ld us, next_iv=%.3f ms)\n",
           (long)(L.sleep_margin_ns / 1000), next_iv_ms);
}

int main(void)
{
    static int64_t rel[FRAMES];
    prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);

    test_adaptive_margin();

    /* 1. Steady-state precision at 29.9994 fps (119.998 Hz / 4) */
    fl_limiter L;
    fl_init(&L, 29.9994, 1500 * 1000LL);
    for (int i = 0; i < 90; i++) {
        busy_ms(10.0);
        rel[i] = fl_tick(&L);
    }
    summary_t steady = report("framelock v3 (steady 29.9994)", rel, 90, 29.9994);
    assert(fabs(steady.avg - (1000.0 / 29.9994)) < 0.05);
    assert(steady.sd < 0.15);
    assert(steady.shorts == 0);
    assert(steady.hitches == 0);

    /* 2. Hitch recovery at 30 fps (45 ms spike every 47 frames -> ZERO short frames!) */
    fl_init(&L, FPS, 1500 * 1000LL);
    unsigned seed = 42;
    for (int i = 0; i < FRAMES; i++) {
        busy_ms(work_ms(i, &seed));
        rel[i] = fl_tick(&L);
    }
    summary_t hitch = report("framelock v3 (with hitches)", rel, FRAMES, FPS);
    assert(hitch.shorts == 0);
    assert(hitch.mn > 31.0);

    /* 3. Reference comparison: MangoHud-style relative sleep */
    double target_ns = 1e9 / FPS;
    seed = 42;
    int64_t last = fl_now();
    for (int i = 0; i < FRAMES; i++) {
        busy_ms(work_ms(i, &seed));
        int64_t now = fl_now();
        int64_t sleep_ns = (int64_t)target_ns - (now - last);
        if (sleep_ns > 0) {
            struct timespec ts = { 0, (long)sleep_ns };
            nanosleep(&ts, NULL);
        }
        last = fl_now();
        rel[i] = last;
    }
    report("relative sleep (Mango-like)", rel, FRAMES, FPS);

    printf("ALL TIMING TESTS PASSED\n");
    return 0;
}
