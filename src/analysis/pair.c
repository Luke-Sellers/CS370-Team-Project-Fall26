/* pair.c -- time pairing of the air and ceiling streams (slice 6a,
 * docs/analysis-plan.md). See pair.h for the rules. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "pair.h"
#include "psychro.h"

#define SURF_CAP0 1024u
#define RUNS_CAP0 16u

static const uint8_t ZERO_BOOT[16];

void pair_init(struct pair *p)
{
    memset(p, 0, sizeof *p);
    p->realloc_fn = realloc;
}

void pair_free(struct pair *p)
{
    free(p->surf);
    free(p->runs);
    p->surf = NULL;
    p->runs = NULL;
    p->nsurf = p->surf_cap = p->nruns = p->runs_cap = 0;
}

/* Make room for one more element; -1 if the allocation fails (array kept). */
static int grow(struct pair *p, void **arr, size_t *cap, size_t used, size_t elem, size_t cap0)
{
    if (used < *cap)
        return 0;
    size_t ncap = *cap ? *cap * 2 : cap0;
    if (ncap < *cap || ncap > SIZE_MAX / elem)
        return -1;
    void *n = p->realloc_fn(*arr, ncap * elem);
    if (n == NULL)
        return -1;
    *arr = n;
    *cap = ncap;
    return 0;
}

static unsigned labels_of(const struct record *r, const struct store_rec_src *src)
{
    unsigned l = 0;
    if (r->flags & REC_SYNTHETIC)
        l |= SAMPLE_SYNTHETIC;
    if (src != NULL && src->quarantined)
        l |= SAMPLE_SALVAGED;
    return l;
}

void pair_load_surface(struct pair *p, pair_next_fn next, void *ctx)
{
    struct record r;
    struct store_rec_src src;
    int rc;

    while ((rc = next(ctx, &r, &src)) == 1) {
        p->st.surf_records++;
        double ts = r.a / 100.0;
        if (r.sensor != SENSOR_MLX90614 || (r.flags & REC_READ_ERR) || ts < PSY_T_MIN ||
            ts > PSY_T_MAX) {
            p->st.surf_invalid++;
            continue;
        }
        int new_run = p->nruns == 0 ||
                      memcmp(p->runs[p->nruns - 1].boot_id, src.boot_id, 16) != 0 ||
                      r.t_ns < p->surf[p->nsurf - 1].t_ns;
        if ((new_run && grow(p, (void **)&p->runs, &p->runs_cap, p->nruns, sizeof *p->runs,
                             RUNS_CAP0) < 0) ||
            grow(p, (void **)&p->surf, &p->surf_cap, p->nsurf, sizeof *p->surf, SURF_CAP0) < 0) {
            p->st.surf_status = PAIR_SURF_NOMEM; /* keep what is indexed; degrade the rest */
            return;
        }
        if (new_run) {
            struct pair_run *run = &p->runs[p->nruns++];
            memcpy(run->boot_id, src.boot_id, 16);
            run->first = p->nsurf;
            run->count = 0;
        }
        p->surf[p->nsurf++] = (struct pair_surf){ r.t_ns, ts, labels_of(&r, &src) };
        p->runs[p->nruns - 1].count++;
        p->st.surf_indexed++;
    }
    if (rc < 0)
        p->st.surf_status = PAIR_SURF_READ_ERR;
    else if (p->st.surf_indexed == 0)
        p->st.surf_status = PAIR_SURF_NONE;
}

/* |a - b| without signed overflow. */
static uint64_t dist(int64_t a, int64_t b)
{
    return a >= b ? (uint64_t)a - (uint64_t)b : (uint64_t)b - (uint64_t)a;
}

/* Nearest indexed ceiling reading with this boot within PAIR_TOL_NS; ties go
 * to the earlier reading. Returns its index, or -1. */
static long find_surf(const struct pair *p, const uint8_t boot[16], int64_t t)
{
    long best = -1;
    uint64_t best_d = 0;

    if (memcmp(boot, ZERO_BOOT, 16) == 0)
        return -1;
    for (size_t k = 0; k < p->nruns; k++) {
        const struct pair_run *run = &p->runs[k];
        if (memcmp(run->boot_id, boot, 16) != 0)
            continue;
        /* lower bound: first index in the run with t_ns >= t */
        size_t lo = run->first, hi = run->first + run->count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (p->surf[mid].t_ns < t)
                lo = mid + 1;
            else
                hi = mid;
        }
        size_t cand[2];
        int nc = 0;
        if (lo > run->first)
            cand[nc++] = lo - 1; /* earlier first, so it wins a tie in this run */
        if (lo < run->first + run->count)
            cand[nc++] = lo;
        for (int c = 0; c < nc; c++) {
            const struct pair_surf *s = &p->surf[cand[c]];
            uint64_t d = dist(s->t_ns, t);
            if (d > (uint64_t)PAIR_TOL_NS)
                continue;
            if (best < 0 || d < best_d || (d == best_d && s->t_ns < p->surf[best].t_ns)) {
                best = (long)cand[c];
                best_d = d;
            }
        }
    }
    return best;
}

int pair_air(struct pair *p, const struct record *r, const struct store_rec_src *src,
             struct sample *out)
{
    const uint8_t *boot = src != NULL ? src->boot_id : ZERO_BOOT;
    double t = r->a / 100.0, rh = r->b / 100.0, td;

    memset(out, 0, sizeof *out);
    p->st.air_records++;
    if (r->sensor != SENSOR_BME280 || (r->flags & REC_READ_ERR) ||
        psy_dew_point(t, rh, &td) != PSY_OK) {
        p->st.air_invalid++;
        return 0;
    }

    /* Epoch: a boot change, the clock going back, or a jump of over a day. */
    if (p->have_prev && (memcmp(boot, p->prev_boot, 16) != 0 || r->t_ns < p->prev_t_ns ||
                         dist(r->t_ns, p->prev_t_ns) > (uint64_t)PAIR_EPOCH_JUMP_NS))
        p->epoch++;
    p->have_prev = 1;
    memcpy(p->prev_boot, boot, 16);
    p->prev_t_ns = r->t_ns;
    p->st.epochs = p->epoch + 1;

    out->t_ns = r->t_ns;
    out->epoch = p->epoch;
    out->flags = labels_of(r, src);
    out->t_air = t;
    out->rh_air = rh;
    out->td = td;

    long k = find_surf(p, boot, r->t_ns);
    double srh;
    if (k >= 0 && psy_surface_rh(t, rh, p->surf[k].t_surf, &srh) == PSY_OK) {
        out->t_surf = p->surf[k].t_surf;
        out->rh_surf = srh;
        out->flags |= p->surf[k].labels;
        if (srh >= PSY_CONDENSING_RH)
            out->flags |= SAMPLE_CONDENSING;
        p->st.paired++;
    } else {
        out->flags |= SAMPLE_DEGRADED;
        p->st.degraded++;
    }
    p->st.samples++;
    return 1;
}
