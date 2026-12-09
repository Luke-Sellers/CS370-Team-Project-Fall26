/* psychro.c -- dew point and surface RH. Our math; libm supplies only
 * log() and exp(). Derivation in docs/analysis-plan.md, slices 1 and 2.
 *
 * Magnus: saturation pressure e_s(T) = C * exp(A*T / (B+T)). With
 * gamma = ln(RH/100) + A*T/(B+T), the vapor pressure is C*exp(gamma), and
 * the dew point is the T at which e_s equals it: Td = B*gamma / (A-gamma).
 */
#include <math.h>
#include <stddef.h>

#include "psychro.h"

static int temp_ok(double t)
{
    return isfinite(t) && t >= PSY_T_MIN && t <= PSY_T_MAX;
}

/* The Magnus exponent A*T/(B+T). B+T >= 223.04 for accepted T, never zero. */
static double magnus_exp(double t)
{
    return PSY_MAGNUS_A * t / (PSY_MAGNUS_B + t);
}

/* ln of the vapor pressure over C: ln(RH/100) + A*T/(B+T). */
static int gamma_of(double t_c, double rh_pct, double *g)
{
    if (!temp_ok(t_c) || !isfinite(rh_pct) || rh_pct <= 0.0 || rh_pct > PSY_RH_MAX)
        return PSY_EINVAL;
    *g = log(rh_pct / 100.0) + magnus_exp(t_c);
    return PSY_OK;
}

int psy_dew_point(double t_c, double rh_pct, double *td_c)
{
    double g;

    if (td_c == NULL || gamma_of(t_c, rh_pct, &g) != PSY_OK)
        return PSY_EINVAL;
    /* For accepted inputs gamma < A (it is at most ln(1.005) + A*60/303.04),
     * so the denominator is positive. */
    *td_c = PSY_MAGNUS_B * g / (PSY_MAGNUS_A - g);
    return PSY_OK;
}

/* e_s(Td)/e_s(Ts) = exp(gamma - A*Ts/(B+Ts)): A*Td/(B+Td) equals gamma, so the
 * dew point need not be computed and converted back. */
int psy_surface_rh(double t_c, double rh_pct, double ts_c, double *srh_pct)
{
    double g;

    if (srh_pct == NULL || !temp_ok(ts_c) || gamma_of(t_c, rh_pct, &g) != PSY_OK)
        return PSY_EINVAL;
    /* The exponent is bounded by the accepted ranges (< 7), so exp cannot overflow. */
    *srh_pct = 100.0 * exp(g - magnus_exp(ts_c));
    return PSY_OK;
}
