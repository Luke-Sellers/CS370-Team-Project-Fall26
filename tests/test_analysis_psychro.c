/* test_analysis_psychro -- slices 1 and 2 of docs/analysis-plan.md.
 * Expected values were computed by hand from the Magnus formula and checked
 * independently by tools/check_psychro.py (same formula, separate code, plus
 * the Buck 1981 saturation curve as a second method). */
#include <math.h>
#include <stdio.h>

#include "psychro.h"

static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define CHECK_NEAR(got, want, tol)                                          \
    do {                                                                    \
        double g_ = (got), w_ = (want);                                     \
        if (!(fabs(g_ - w_) <= (tol))) {                                    \
            fprintf(stderr, "FAIL %s:%d: %s = %.6f, want %.6f +- %g\n",     \
                    __FILE__, __LINE__, #got, g_, w_, (double)(tol));       \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static double td_of(double t, double rh)
{
    double td = NAN;
    CHECK(psy_dew_point(t, rh, &td) == PSY_OK);
    return td;
}

/* An input that must be refused, leaving the output untouched. */
static void td_refused(double t, double rh)
{
    double td = 12345.0;
    CHECK(psy_dew_point(t, rh, &td) == PSY_EINVAL);
    CHECK(td == 12345.0);
}

static void slice1_dew_point(void)
{
    /* Hand-computed table (docs/analysis-plan.md, slice 1). */
    CHECK_NEAR(td_of(20.00, 50.00), 9.2611, 0.005);  /* textbook ~9.3 */
    CHECK_NEAR(td_of(25.00, 100.00), 25.0, 1e-9);    /* Td = T at saturation */
    CHECK_NEAR(td_of(21.50, 55.00), 12.0808, 0.005); /* fake.c minimum */
    CHECK_NEAR(td_of(22.50, 85.00), 19.8515, 0.005); /* fake.c maximum */
    CHECK_NEAR(td_of(26.00, 95.00), 25.1360, 0.005); /* mid-shower */
    CHECK_NEAR(td_of(10.00, 30.00), -6.8016, 0.005); /* negative Td */
    CHECK_NEAR(td_of(0.00, 50.00), -9.1965, 0.005);  /* T = 0 */
    CHECK_NEAR(td_of(22.00, 60.00), 13.8797, 0.005); /* used by slice 2 */

    /* Properties: Td <= T below saturation, Td rises with RH, at each T. */
    for (int ti = -20; ti <= 60; ti += 5) {
        double prev = -1e9;
        for (int rh = 1; rh <= 100; rh++) {
            double td = td_of(ti, rh);
            CHECK(td <= ti + 1e-9);
            CHECK(td > prev);
            prev = td;
        }
        CHECK_NEAR(td_of(ti, 100.0), ti, 1e-9);
    }

    /* The edges that are still accepted. */
    CHECK(td_of(20.0, PSY_RH_MAX) > 20.0); /* just over saturation: allowed */
    CHECK(isfinite(td_of(PSY_T_MIN, 0.01)));
    CHECK(isfinite(td_of(PSY_T_MAX, 100.0)));

    /* Refused: ln(0), negative RH, over range, T out of range, non-finite, NULL. */
    td_refused(20.0, 0.0);
    td_refused(20.0, -1.0);
    td_refused(20.0, PSY_RH_MAX + 0.01);
    td_refused(PSY_T_MIN - 0.01, 50.0);
    td_refused(PSY_T_MAX + 0.01, 50.0);
    td_refused(NAN, 50.0);
    td_refused(20.0, NAN);
    td_refused(INFINITY, 50.0);
    td_refused(20.0, -INFINITY);
    CHECK(psy_dew_point(20.0, 50.0, NULL) == PSY_EINVAL);
}

static double srh_of(double t, double rh, double ts)
{
    double s = NAN;
    CHECK(psy_surface_rh(t, rh, ts, &s) == PSY_OK);
    return s;
}

static void srh_refused(double t, double rh, double ts)
{
    double s = 12345.0;
    CHECK(psy_surface_rh(t, rh, ts, &s) == PSY_EINVAL);
    CHECK(s == 12345.0);
}

static void slice2_surface_rh(void)
{
    /* Hand-computed table (docs/analysis-plan.md, slice 2). */
    CHECK_NEAR(srh_of(22.0, 60.0, 18.0), 76.8611, 0.01);  /* typical */
    CHECK_NEAR(srh_of(22.0, 60.0, 16.0), 87.2429, 0.01);  /* air 60 %, ceiling wet */
    CHECK_NEAR(srh_of(21.5, 55.0, 19.0), 64.1882, 0.01);  /* fake.c minimum pair */
    CHECK_NEAR(srh_of(22.5, 85.0, 19.6), 101.5724, 0.01); /* fake.c peak: condensing */
    CHECK_NEAR(srh_of(26.0, 95.0, 19.0), 145.3583, 0.01); /* shower over a cold ceiling */

    /* Identities: a surface at air temperature sees the air's RH; a surface
     * at the dew point is saturated. */
    CHECK_NEAR(srh_of(20.0, 50.0, 20.0), 50.0, 1e-9);
    for (int t = -20; t <= 60; t += 10)
        for (int rh = 5; rh <= 100; rh += 5) {
            CHECK_NEAR(srh_of(t, rh, t), rh, 1e-9);
            double td = td_of(t, rh);
            /* Only where Td is itself an accepted surface temperature: at
             * t = 60, rh = 100, Td rounds to 60 + 7e-15, which is (correctly)
             * refused, as srh_refused(..., PSY_T_MAX + 0.01) tests below. */
            if (td >= PSY_T_MIN && td <= PSY_T_MAX)
                CHECK_NEAR(srh_of(t, rh, td), 100.0, 1e-9);
        }

    /* A colder surface is damper: strictly decreasing in Ts. */
    double prev = 1e9;
    for (double ts = PSY_T_MIN; ts <= PSY_T_MAX; ts += 0.5) {
        double s = srh_of(22.0, 60.0, ts);
        CHECK(s < prev);
        prev = s;
    }

    /* Not clamped: condensing values stay above 100 and are reported as such. */
    CHECK(srh_of(22.5, 85.0, 19.6) >= PSY_CONDENSING_RH);
    CHECK(srh_of(22.0, 60.0, 18.0) < PSY_CONDENSING_RH);

    /* Refused: implausible ceiling temperature, bad air input, NULL. */
    srh_refused(22.0, 60.0, PSY_T_MIN - 0.01);
    srh_refused(22.0, 60.0, PSY_T_MAX + 0.01);
    srh_refused(22.0, 60.0, NAN);
    srh_refused(22.0, 60.0, 382.19); /* an MLX90614 reading 0xFFFF-ish */
    srh_refused(22.0, 0.0, 18.0);
    srh_refused(NAN, 60.0, 18.0);
    srh_refused(22.0, PSY_RH_MAX + 1.0, 18.0);
    CHECK(psy_surface_rh(22.0, 60.0, 18.0, NULL) == PSY_EINVAL);
}

int main(void)
{
    slice1_dew_point();
    slice2_surface_rh();

    if (failures) {
        fprintf(stderr, "test_analysis_psychro: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_analysis_psychro: all checks passed\n");
    return 0;
}
