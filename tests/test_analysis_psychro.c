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

int main(void)
{
    slice1_dew_point();

    if (failures) {
        fprintf(stderr, "test_analysis_psychro: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_analysis_psychro: all checks passed\n");
    return 0;
}
