/* pair.h -- pair the BME280 (air) and MLX90614 (ceiling) streams in time
 * (slice 6a of docs/analysis-plan.md).
 *
 * The air stream drives: every valid BME280 record becomes one sample. The
 * ceiling stream is loaded first into an index split into runs (same boot_id,
 * t_ns not decreasing). A sample gets the nearest ceiling reading with the
 * same boot_id within PAIR_TOL_NS (ties: the earlier one), without
 * interpolation; otherwise it is DEGRADED. An all-zero boot_id never pairs.
 * seq is never used.
 *
 * Losing the ceiling stream degrades, never stops: a read error or a failed
 * allocation while loading keeps whatever was indexed and is reported in
 * pair_stats.surf_status.
 */
#ifndef MOLDWATCH_PAIR_H
#define MOLDWATCH_PAIR_H

#include <stddef.h>
#include <stdint.h>

#include "record.h"
#include "sample.h"
#include "store.h" /* struct store_rec_src only */

#define PAIR_TOL_NS        (10LL * 1000000000LL)        /* nearest within +-10 s */
#define PAIR_EPOCH_JUMP_NS (24LL * 3600LL * 1000000000LL) /* forward jump treated as a clock step */

/* A record source: 1 = *out filled, 0 = end, < 0 = read error.
 * The store reader (store_reader_next) has this shape. */
typedef int (*pair_next_fn)(void *ctx, struct record *out, struct store_rec_src *src);

enum pair_surf_status {
    PAIR_SURF_OK = 0,
    PAIR_SURF_NONE,     /* no valid ceiling readings at all */
    PAIR_SURF_READ_ERR, /* the ceiling source failed; readings before it are kept */
    PAIR_SURF_NOMEM,    /* index allocation failed; readings before it are kept */
};

struct pair_stats {
    uint64_t air_records;  /* air records seen */
    uint64_t air_invalid;  /* READ_ERR, wrong sensor, or out of range: no sample */
    uint64_t samples;      /* = paired + degraded */
    uint64_t paired;
    uint64_t degraded;
    uint64_t surf_records; /* ceiling records seen */
    uint64_t surf_invalid; /* READ_ERR, wrong sensor, or implausible */
    uint64_t surf_indexed;
    uint32_t epochs;       /* epochs seen in the air stream */
    enum pair_surf_status surf_status;
};

struct pair_surf { int64_t t_ns; double t_surf; unsigned labels; };
struct pair_run  { uint8_t boot_id[16]; size_t first, count; };

struct pair {
    struct pair_surf *surf;
    size_t            nsurf, surf_cap;
    struct pair_run  *runs;
    size_t            nruns, runs_cap;
    void *(*realloc_fn)(void *, size_t); /* realloc; tests substitute a failing one */

    int      have_prev;
    uint8_t  prev_boot[16];
    int64_t  prev_t_ns;
    uint32_t epoch;

    struct pair_stats st;
};

void pair_init(struct pair *p);

/* Read the whole ceiling stream into the index. Never fails the caller. */
void pair_load_surface(struct pair *p, pair_next_fn next, void *ctx);

/* One air record (src may be NULL: unknown boot, not salvaged). Returns 1 and
 * fills *out, or 0 if the record yields no sample. */
int pair_air(struct pair *p, const struct record *r, const struct store_rec_src *src,
             struct sample *out);

void pair_free(struct pair *p);

#endif /* MOLDWATCH_PAIR_H */
