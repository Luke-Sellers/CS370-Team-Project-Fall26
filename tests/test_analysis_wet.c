/* test_analysis_wet -- slice 3 of docs/analysis-plan.md: daily wet hours with
 * enter/exit hysteresis. Expected seconds are worked out by hand from each
 * sample timeline below (interval [t_i, t_i+1) is credited to the state
 * after sample i). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "wet.h"

static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define CHECK_S(got, want)                                                  \
    do {                                                                    \
        double g_ = (got), w_ = (want);                                     \
        if (!(fabs(g_ - w_) <= 1e-6)) {                                     \
            fprintf(stderr, "FAIL %s:%d: %s = %.6f s, want %.6f s\n",       \
                    __FILE__, __LINE__, #got, g_, w_);                      \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define NS 1000000000LL
#define T0 1796731200LL /* 2026-12-08T12:00:00Z (python calendar.timegm) */
#define DEG (-1.0)      /* marker: a degraded sample, no ceiling reading */

/* ---- collected days ---- */
static struct wet_day g_days[8];
static int g_ndays;

static void collect(const struct wet_day *d, void *ctx)
{
    (void)ctx;
    if (g_ndays < 8)
        g_days[g_ndays] = *d;
    g_ndays++;
}

static void set_tz(const char *tz)
{
    setenv("TZ", tz, 1);
    tzset();
}

static struct sample mk(int64_t t_s, double srh, unsigned flags, uint32_t epoch)
{
    struct sample s = { .t_ns = t_s * NS, .epoch = epoch, .flags = flags,
                        .t_air = 22.0, .rh_air = 60.0, .td = 13.88 };
    if (srh == DEG) {
        s.flags |= SAMPLE_DEGRADED;
    } else {
        s.t_surf = 18.0;
        s.rh_surf = srh;
    }
    return s;
}

/* Run a series at 10 s spacing from T0, one epoch, no flags. */
static void run_series(struct wet_acc *acc, const double *srh, int n)
{
    g_ndays = 0;
    wet_init(acc, collect, NULL);
    for (int i = 0; i < n; i++) {
        struct sample s = mk(T0 + 10 * i, srh[i], 0, 0);
        CHECK(wet_step(acc, &s) == 0);
    }
    wet_finish(acc);
}

static double total(const struct wet_day *d)
{
    return d->wet_s + d->dry_s + d->unknown_s + d->degraded_s;
}

/* The pure rule. */
static void test_classify(void)
{
    struct sample s;

    s = mk(0, 80.0, 0, 0);
    CHECK(wet_classify(WET_DRY, &s) == WET_WET);     /* enter is inclusive */
    s = mk(0, 79.99, 0, 0);
    CHECK(wet_classify(WET_DRY, &s) == WET_DRY);     /* band keeps DRY */
    CHECK(wet_classify(WET_WET, &s) == WET_WET);     /* band keeps WET */
    CHECK(wet_classify(WET_UNKNOWN, &s) == WET_UNKNOWN);
    s = mk(0, 75.0, 0, 0);
    CHECK(wet_classify(WET_WET, &s) == WET_WET);     /* exit is strict: < 75 */
    s = mk(0, 74.99, 0, 0);
    CHECK(wet_classify(WET_WET, &s) == WET_DRY);
    CHECK(wet_classify(WET_UNKNOWN, &s) == WET_DRY);
    s = mk(0, 150.0, 0, 0);
    CHECK(wet_classify(WET_UNKNOWN, &s) == WET_WET);
    s = mk(0, DEG, 0, 0);
    CHECK(wet_classify(WET_WET, &s) == WET_UNKNOWN); /* no ceiling reading */
}

/* Noise around the cut-off: hysteresis enters once; one cut-off flaps. */
static void test_hysteresis_vs_single_cutoff(void)
{
    static const double srh[] = { 70, 81, 77, 81, 78, 82, 76, 80, 79, 74, 70 };
    const int n = (int)(sizeof srh / sizeof srh[0]);
    struct wet_acc acc;

    run_series(&acc, srh, n);
    CHECK(acc.entries == 1);
    CHECK(g_ndays == 1);
    /* t=0 DRY; samples 1..8 WET -> [10,90) wet = 80 s; [0,10) + [90,100) dry. */
    CHECK_S(g_days[0].wet_s, 80.0);
    CHECK_S(g_days[0].dry_s, 20.0);
    CHECK_S(g_days[0].unknown_s, 0.0);
    CHECK_S(total(&g_days[0]), 100.0);

    /* The same series through a single 80 % cut-off enters WET 4 times. */
    int single_entries = 0, was_wet = 0;
    for (int i = 0; i < n; i++) {
        int wet = srh[i] >= WET_ENTER_RH;
        single_entries += wet && !was_wet;
        was_wet = wet;
    }
    CHECK(single_entries == 4);
    CHECK(single_entries > (int)acc.entries);
}

/* In the band after UNKNOWN, the state stays UNKNOWN until a crossing. */
static void test_band_after_unknown(void)
{
    static const double srh[] = { 78, 79, 81, 70 };
    struct wet_acc acc;

    run_series(&acc, srh, 4);
    /* [0,20) unknown, [20,30) wet; the last sample opens no interval. */
    CHECK_S(g_days[0].unknown_s, 20.0);
    CHECK_S(g_days[0].wet_s, 10.0);
    CHECK_S(g_days[0].dry_s, 0.0);
    CHECK(acc.state == WET_DRY);
}

/* A gap is unknown, never dry; it resets the state; exactly 30 s is no gap. */
static void test_gap(void)
{
    struct wet_acc acc;
    const int64_t t[] = { 0, 10, 55, 65, 75, 105 };
    const double srh[] = { 81, 81, 78, 74, 70, 70 };

    g_ndays = 0;
    wet_init(&acc, collect, NULL);
    for (int i = 0; i < 6; i++) {
        struct sample s = mk(T0 + t[i], srh[i], 0, 0);
        CHECK(wet_step(&acc, &s) == 0);
    }
    wet_finish(&acc);
    /* [0,10) wet; [10,55) gap -> unknown 45; 78 after the gap stays UNKNOWN:
     * [55,65) unknown; [65,75) dry; [75,105) is exactly 30 s: dry. */
    CHECK_S(g_days[0].wet_s, 10.0);
    CHECK_S(g_days[0].unknown_s, 55.0);
    CHECK_S(g_days[0].dry_s, 40.0);
    CHECK_S(total(&g_days[0]), 105.0);
}

/* No ceiling reading: credited degraded; the state is unknown afterwards. */
static void test_degraded(void)
{
    static const double srh[] = { 81, DEG, DEG, 78, 74, 70 };
    struct wet_acc acc;

    run_series(&acc, srh, 6);
    /* [0,10) wet; [10,30) degraded; [30,40) unknown (78 after UNKNOWN);
     * [40,50) dry. */
    CHECK_S(g_days[0].wet_s, 10.0);
    CHECK_S(g_days[0].degraded_s, 20.0);
    CHECK_S(g_days[0].unknown_s, 10.0);
    CHECK_S(g_days[0].dry_s, 10.0);
    CHECK_S(total(&g_days[0]), 50.0);
}

/* Days split at *local* midnight. EST5 is a fixed UTC-5 offset (no DST). */
static void test_local_midnight(void)
{
    struct wet_acc acc;
    const int64_t t1 = 1796792390LL; /* 2026-12-08 23:59:50 EST = 04:59:50Z */

    set_tz("EST5");
    g_ndays = 0;
    wet_init(&acc, collect, NULL);
    struct sample a = mk(t1, 85, 0, 0), b = mk(t1 + 30, 85, 0, 0);
    CHECK(wet_step(&acc, &a) == 0);
    CHECK(wet_step(&acc, &b) == 0);
    wet_finish(&acc);
    CHECK(g_ndays == 2);
    CHECK(g_days[0].year == 2026 && g_days[0].month == 12 && g_days[0].mday == 8);
    CHECK(g_days[1].year == 2026 && g_days[1].month == 12 && g_days[1].mday == 9);
    CHECK_S(g_days[0].wet_s, 10.0);
    CHECK_S(g_days[1].wet_s, 20.0);
    CHECK_S(total(&g_days[0]) + total(&g_days[1]), 30.0);

    /* The same instants in UTC are 04:59:50..05:00:20 on one day. */
    set_tz("UTC0");
    g_ndays = 0;
    wet_init(&acc, collect, NULL);
    CHECK(wet_step(&acc, &a) == 0);
    CHECK(wet_step(&acc, &b) == 0);
    wet_finish(&acc);
    CHECK(g_ndays == 1);
    CHECK(g_days[0].mday == 9);
    CHECK_S(g_days[0].wet_s, 30.0);
}

/* One synthetic sample labels its day; the other day stays clean. Salvaged too. */
static void test_labels(void)
{
    struct wet_acc acc;
    const int64_t mid = 1796774400LL; /* 2026-12-09T00:00:00Z */

    g_ndays = 0;
    wet_init(&acc, collect, NULL);
    struct sample s[] = {
        mk(mid - 20, 70, 0, 0),
        mk(mid - 10, 70, 0, 0),
        mk(mid + 10, 70, SAMPLE_SYNTHETIC, 0),
        mk(mid + 20, 70, SAMPLE_SALVAGED, 0),
        mk(mid + 30, 70, 0, 0),
    };
    for (int i = 0; i < 5; i++)
        CHECK(wet_step(&acc, &s[i]) == 0);
    wet_finish(&acc);
    CHECK(g_ndays == 2);
    CHECK((g_days[0].flags & SAMPLE_LABELS) == 0);
    CHECK(g_days[1].flags & SAMPLE_SYNTHETIC);
    CHECK(g_days[1].flags & SAMPLE_SALVAGED);
    CHECK_S(g_days[0].dry_s, 20.0); /* [-20,-10) and [-10,0) of [-10,10) */
    CHECK_S(g_days[1].dry_s, 30.0);
}

/* A new epoch credits nothing across the boundary and resets the state. */
static void test_epoch_break(void)
{
    struct wet_acc acc;

    g_ndays = 0;
    wet_init(&acc, collect, NULL);
    struct sample s[] = {
        mk(T0, 81, 0, 0),
        mk(T0 - 1000, 78, 0, 1), /* clock went back: new epoch */
        mk(T0 - 990, 78, 0, 1),
    };
    for (int i = 0; i < 3; i++)
        CHECK(wet_step(&acc, &s[i]) == 0);
    wet_finish(&acc);
    CHECK(acc.state == WET_UNKNOWN);
    double wet = 0, unk = 0, all = 0;
    for (int i = 0; i < g_ndays && i < 8; i++) {
        wet += g_days[i].wet_s;
        unk += g_days[i].unknown_s;
        all += total(&g_days[i]);
    }
    CHECK_S(wet, 0.0);
    CHECK_S(unk, 10.0);
    CHECK_S(all, 10.0);
}

int main(void)
{
    set_tz("UTC0");
    test_classify();
    test_hysteresis_vs_single_cutoff();
    test_band_after_unknown();
    test_gap();
    test_degraded();
    test_local_midnight();
    set_tz("UTC0");
    test_labels();
    test_epoch_break();

    if (failures) {
        fprintf(stderr, "test_analysis_wet: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_analysis_wet: all checks passed\n");
    return 0;
}
