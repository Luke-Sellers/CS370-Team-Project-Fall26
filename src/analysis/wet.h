/* wet.h -- daily wet hours at the ceiling with enter/exit hysteresis
 * (slice 3 of docs/analysis-plan.md). Thresholds are UNVALIDATED starting
 * values; see the plan. */
#ifndef MOLDWATCH_WET_H
#define MOLDWATCH_WET_H

#include <stdint.h>

#include "sample.h"

#define WET_ENTER_RH 80.0                   /* surface RH %, enter WET at or above */
#define WET_EXIT_RH  75.0                   /* surface RH %, leave WET below */
#define WET_GAP_NS   (30LL * 1000000000LL)  /* longer than this between samples is a gap */

enum wet_state {
    WET_UNKNOWN = 0,
    WET_DRY,
    WET_WET,
};

/* One local calendar day of credited time. */
struct wet_day {
    int      year, month, mday; /* local date (month 1..12) */
    double   wet_s;
    double   dry_s;
    double   unknown_s;          /* gap, or state not yet resolved after one */
    double   degraded_s;         /* no ceiling reading */
    unsigned flags;              /* SAMPLE_LABELS seen in this day */
};

typedef void (*wet_day_fn)(const struct wet_day *day, void *ctx);

struct wet_acc {
    enum wet_state state;
    unsigned long  entries; /* transitions into WET */
    int            have_prev;
    int64_t        prev_t_ns;
    uint32_t       prev_epoch;
    unsigned       prev_flags;
    int            have_day;
    int64_t        day_start_ns, day_end_ns;
    struct wet_day day;
    wet_day_fn     emit;
    void          *ctx;
};

/* The hysteresis rule alone: the state after seeing s in state cur. */
enum wet_state wet_classify(enum wet_state cur, const struct sample *s);

void wet_init(struct wet_acc *acc, wet_day_fn emit, void *ctx);

/* Feed samples in arrival order. Each finished day is passed to emit.
 * Returns 0, or -1 if the local date could not be computed (errno kept). */
int wet_step(struct wet_acc *acc, const struct sample *s);

/* Emit the day still open, if any. */
void wet_finish(struct wet_acc *acc);

#endif /* MOLDWATCH_WET_H */
