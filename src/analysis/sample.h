/* sample.h -- one analysis sample: a valid BME280 reading, with the paired
 * MLX90614 ceiling reading when there is one (docs/analysis-plan.md). */
#ifndef MOLDWATCH_SAMPLE_H
#define MOLDWATCH_SAMPLE_H

#include <stdint.h>

enum sample_flags {
    SAMPLE_SYNTHETIC  = 1u << 0, /* a contributing record was REC_SYNTHETIC */
    SAMPLE_SALVAGED   = 1u << 1, /* a contributing record came from a .corrupt-<n> file */
    SAMPLE_DEGRADED   = 1u << 2, /* no usable ceiling reading: t_surf, rh_surf not valid */
    SAMPLE_CONDENSING = 1u << 3, /* rh_surf >= PSY_CONDENSING_RH */
};

/* Labels that a day (or any other aggregate) inherits from its samples. */
#define SAMPLE_LABELS (SAMPLE_SYNTHETIC | SAMPLE_SALVAGED)

struct sample {
    int64_t  t_ns;    /* BME280 record's CLOCK_REALTIME */
    uint32_t epoch;   /* changes at a boot change or a clock step; time never spans epochs */
    unsigned flags;   /* enum sample_flags */
    double   t_air;   /* C */
    double   rh_air;  /* % */
    double   td;      /* dew point, C */
    double   t_surf;  /* ceiling, C (only without SAMPLE_DEGRADED) */
    double   rh_surf; /* surface RH, % (only without SAMPLE_DEGRADED) */
};

#endif /* MOLDWATCH_SAMPLE_H */
