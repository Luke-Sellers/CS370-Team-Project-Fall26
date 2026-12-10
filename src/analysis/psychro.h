/* psychro.h -- moist-air math for analysis: dew point (slice 1) and
 * surface relative humidity (slice 2). See docs/analysis-plan.md.
 *
 * Magnus form over liquid water with the Alduchov & Eskridge (1996)
 * constants. The saturation-pressure prefactor (6.1094 hPa) cancels in
 * every quantity computed here, so it does not appear.
 */
#ifndef MOLDWATCH_PSYCHRO_H
#define MOLDWATCH_PSYCHRO_H

#define PSY_MAGNUS_A 17.625  /* dimensionless */
#define PSY_MAGNUS_B 243.04  /* degrees C */

/* Inputs outside these are refused, never turned into NaN. */
#define PSY_T_MIN  (-20.0)   /* C, air or surface */
#define PSY_T_MAX  60.0
#define PSY_RH_MAX 100.5     /* %; a hair over 100 tolerates sensor rounding */

enum psy_status {
    PSY_OK     = 0,
    PSY_EINVAL = -1, /* input out of range, not finite, or out is NULL; *out untouched */
};

/* Dew point in C from air temperature t_c (C) and relative humidity rh_pct
 * (%, > 0 and <= PSY_RH_MAX). */
int psy_dew_point(double t_c, double rh_pct, double *td_c);

/* At or above this, air at the surface is saturated: water condenses there. */
#define PSY_CONDENSING_RH 100.0

/* Relative humidity (%) of room air (t_c, rh_pct) cooled to a surface at ts_c,
 * i.e. e_s(Td) / e_s(Ts). Not clamped: above PSY_CONDENSING_RH means the
 * surface is below the dew point. ts_c must be within PSY_T_MIN..PSY_T_MAX. */
int psy_surface_rh(double t_c, double rh_pct, double ts_c, double *srh_pct);

#endif /* MOLDWATCH_PSYCHRO_H */
