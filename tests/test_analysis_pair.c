/* test_analysis_pair -- slice 6a of docs/analysis-plan.md: pairing the air
 * and ceiling streams in time. Sources are arrays here; the CLI uses the
 * store reader. Surface RH expectations come from the slice 2 table. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pair.h"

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
            fprintf(stderr, "FAIL %s:%d: %s = %.6f, want %.6f\n",           \
                    __FILE__, __LINE__, #got, g_, w_);                      \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define NS 1000000000LL
#define T0 (1796731200LL * NS) /* 2026-12-08T12:00:00Z */

static const uint8_t BOOT_A[16] = { 0xA1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const uint8_t BOOT_B[16] = { 0xB2, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const uint8_t BOOT_0[16] = { 0 };

/* ---- array-backed record source ---- */
struct item {
    struct record r;
    struct store_rec_src src;
};

struct arr {
    const struct item *it;
    size_t n, i;
    int fail_at; /* return -1 when i reaches this (-1 = never) */
};

static int arr_next(void *ctx, struct record *out, struct store_rec_src *src)
{
    struct arr *a = ctx;
    if (a->fail_at >= 0 && a->i == (size_t)a->fail_at)
        return -1;
    if (a->i >= a->n)
        return 0;
    *out = a->it[a->i].r;
    if (src)
        *src = a->it[a->i].src;
    a->i++;
    return 1;
}

static struct item rec(enum sensor_id sensor, int64_t t_ns, int32_t a, int32_t b, unsigned flags,
                       const uint8_t boot[16], int quarantined)
{
    struct item it;
    memset(&it, 0, sizeof it);
    it.r.magic = RECORD_MAGIC;
    it.r.sensor = (uint8_t)sensor;
    it.r.flags = (uint8_t)flags;
    it.r.seq = 1;
    it.r.t_ns = t_ns;
    it.r.a = a;
    it.r.b = b;
    memcpy(it.src.boot_id, boot, 16);
    it.src.quarantined = quarantined;
    return it;
}

static struct item air(int64_t t_ns, int32_t t, int32_t rh)
{
    return rec(SENSOR_BME280, t_ns, t, rh, 0, BOOT_A, 0);
}

static struct item ceil_(int64_t t_ns, int32_t ts)
{
    return rec(SENSOR_MLX90614, t_ns, ts, 2200, 0, BOOT_A, 0);
}

/* Load the ceiling items, run one air item, return the sample (ok = produced). */
static struct sample pair_one(const struct item *surf, size_t ns, struct item a, int *ok,
                              struct pair_stats *st)
{
    struct pair p;
    struct arr src = { surf, ns, 0, -1 };
    struct sample s;

    memset(&s, 0, sizeof s);
    pair_init(&p);
    pair_load_surface(&p, arr_next, &src);
    *ok = pair_air(&p, &a.r, &a.src, &s);
    if (st)
        *st = p.st;
    pair_free(&p);
    return s;
}

static void test_exact_and_tolerance(void)
{
    struct item c[1];
    struct sample s;
    struct pair_stats st;
    int ok;

    /* Exact time: 22 C / 60 % air over an 18 C ceiling -> 76.8611 %. */
    c[0] = ceil_(T0, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, &st);
    CHECK(ok == 1);
    CHECK(!(s.flags & SAMPLE_DEGRADED));
    CHECK_NEAR(s.td, 13.8797, 0.005);
    CHECK_NEAR(s.t_surf, 18.0, 1e-9);
    CHECK_NEAR(s.rh_surf, 76.8611, 0.01);
    CHECK(st.paired == 1 && st.degraded == 0 && st.samples == 1);
    CHECK(st.surf_status == PAIR_SURF_OK);

    /* 7 s apart (either side) pairs; exactly 10 s pairs; 10 s + 1 ns does not. */
    c[0] = ceil_(T0 + 7 * NS, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(!(s.flags & SAMPLE_DEGRADED));
    c[0] = ceil_(T0 - 7 * NS, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(!(s.flags & SAMPLE_DEGRADED));
    c[0] = ceil_(T0 + 10 * NS, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(!(s.flags & SAMPLE_DEGRADED));
    c[0] = ceil_(T0 + 10 * NS + 1, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, &st);
    CHECK(ok == 1); /* still a sample: air-only */
    CHECK(s.flags & SAMPLE_DEGRADED);
    CHECK_NEAR(s.td, 13.8797, 0.005);
    CHECK(st.degraded == 1 && st.paired == 0);
    c[0] = ceil_(T0 - 11 * NS, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(s.flags & SAMPLE_DEGRADED);
}

static void test_nearest_and_tie(void)
{
    struct item c[2];
    struct sample s;
    int ok;

    /* Equal distance: the earlier reading (18 C -> 76.86 %) wins. */
    c[0] = ceil_(T0 - 5 * NS, 1800);
    c[1] = ceil_(T0 + 5 * NS, 1600);
    s = pair_one(c, 2, air(T0, 2200, 6000), &ok, NULL);
    CHECK_NEAR(s.rh_surf, 76.8611, 0.01);

    /* Nearest wins: +3 s (16 C -> 87.24 %) over -6 s. No interpolation. */
    c[0] = ceil_(T0 - 6 * NS, 1800);
    c[1] = ceil_(T0 + 3 * NS, 1600);
    s = pair_one(c, 2, air(T0, 2200, 6000), &ok, NULL);
    CHECK_NEAR(s.t_surf, 16.0, 1e-9);
    CHECK_NEAR(s.rh_surf, 87.2429, 0.01);
}

static void test_boot_and_invalid(void)
{
    struct item c[1];
    struct sample s;
    struct pair_stats st;
    int ok;

    /* Same instant, other boot: never paired. */
    c[0] = rec(SENSOR_MLX90614, T0, 1800, 2200, 0, BOOT_B, 0);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(s.flags & SAMPLE_DEGRADED);

    /* Unknown (all-zero) boot on both sides: never paired. */
    c[0] = rec(SENSOR_MLX90614, T0, 1800, 2200, 0, BOOT_0, 0);
    struct item a0 = rec(SENSOR_BME280, T0, 2200, 6000, 0, BOOT_0, 0);
    s = pair_one(c, 1, a0, &ok, NULL);
    CHECK(s.flags & SAMPLE_DEGRADED);

    /* READ_ERR ceiling reading: not indexed; degraded. */
    c[0] = rec(SENSOR_MLX90614, T0, 1800, 2200, REC_READ_ERR, BOOT_A, 0);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, &st);
    CHECK(s.flags & SAMPLE_DEGRADED);
    CHECK(st.surf_invalid == 1 && st.surf_indexed == 0);
    CHECK(st.surf_status == PAIR_SURF_NONE);

    /* Implausible ceiling reading (0xFFFF-ish): not indexed. */
    c[0] = ceil_(T0, 38219);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, &st);
    CHECK(s.flags & SAMPLE_DEGRADED);
    CHECK(st.surf_invalid == 1);

    /* No ceiling stream at all. */
    s = pair_one(NULL, 0, air(T0, 2200, 6000), &ok, &st);
    CHECK(ok == 1);
    CHECK(s.flags & SAMPLE_DEGRADED);
    CHECK(st.surf_status == PAIR_SURF_NONE);

    /* Air READ_ERR or out of range: no sample at all. */
    struct item bad = rec(SENSOR_BME280, T0, 2200, 6000, REC_READ_ERR, BOOT_A, 0);
    pair_one(c, 0, bad, &ok, &st);
    CHECK(ok == 0 && st.air_invalid == 1 && st.samples == 0);
    pair_one(c, 0, air(T0, 2200, 0), &ok, &st); /* RH 0 */
    CHECK(ok == 0 && st.air_invalid == 1);
}

static void test_labels_and_condensing(void)
{
    struct item c[1];
    struct sample s;
    int ok;

    /* Synthetic air -> synthetic sample, even when degraded. */
    struct item a = rec(SENSOR_BME280, T0, 2200, 6000, REC_SYNTHETIC, BOOT_A, 0);
    s = pair_one(NULL, 0, a, &ok, NULL);
    CHECK((s.flags & (SAMPLE_SYNTHETIC | SAMPLE_DEGRADED)) == (SAMPLE_SYNTHETIC | SAMPLE_DEGRADED));

    /* Synthetic ceiling only -> synthetic sample. */
    c[0] = rec(SENSOR_MLX90614, T0, 1800, 2200, REC_SYNTHETIC, BOOT_A, 0);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(s.flags & SAMPLE_SYNTHETIC);

    /* Salvaged on either side -> salvaged. */
    a = rec(SENSOR_BME280, T0, 2200, 6000, 0, BOOT_A, 1);
    s = pair_one(NULL, 0, a, &ok, NULL);
    CHECK(s.flags & SAMPLE_SALVAGED);
    c[0] = rec(SENSOR_MLX90614, T0, 1800, 2200, 0, BOOT_A, 1);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(s.flags & SAMPLE_SALVAGED);
    CHECK(!(s.flags & SAMPLE_SYNTHETIC));

    /* fake.c peak: 22.5 C / 85 % over 19.6 C -> 101.57 %, condensing. */
    c[0] = ceil_(T0, 1960);
    s = pair_one(c, 1, air(T0, 2250, 8500), &ok, NULL);
    CHECK_NEAR(s.rh_surf, 101.5724, 0.01);
    CHECK(s.flags & SAMPLE_CONDENSING);
    c[0] = ceil_(T0, 1800);
    s = pair_one(c, 1, air(T0, 2200, 6000), &ok, NULL);
    CHECK(!(s.flags & SAMPLE_CONDENSING));
}

/* Run a whole air series through one pair; samples into out. */
static size_t run_air(const struct item *surf, size_t ns, const struct item *a, size_t na,
                      struct sample *out, struct pair_stats *st)
{
    struct pair p;
    struct arr src = { surf, ns, 0, -1 };
    size_t k = 0;

    pair_init(&p);
    pair_load_surface(&p, arr_next, &src);
    for (size_t i = 0; i < na; i++)
        if (pair_air(&p, &a[i].r, &a[i].src, &out[k]) == 1)
            k++;
    if (st)
        *st = p.st;
    pair_free(&p);
    return k;
}

static void test_seq_ignored(void)
{
    struct item c[5], a1[5], a2[5];
    struct sample s1[5], s2[5];
    const uint32_t seq2[5] = { 1, 2, 1, 2, 3 }; /* capture restarted twice */

    for (int i = 0; i < 5; i++) {
        c[i] = ceil_(T0 + i * 10 * NS + 2 * NS, 1800 + i);
        a1[i] = air(T0 + i * 10 * NS, 2200, 6000 + 100 * i);
        a1[i].r.seq = (uint32_t)i + 1;
        a2[i] = a1[i];
        a2[i].r.seq = seq2[i];
    }
    CHECK(run_air(c, 5, a1, 5, s1, NULL) == 5);
    CHECK(run_air(c, 5, a2, 5, s2, NULL) == 5);
    CHECK(memcmp(s1, s2, sizeof s1) == 0);
    for (int i = 0; i < 5; i++)
        CHECK(s1[i].epoch == 0 && !(s1[i].flags & SAMPLE_DEGRADED));
}

static void test_epochs(void)
{
    struct item a[6];
    struct sample s[6];
    struct pair_stats st;

    a[0] = air(T0, 2200, 6000);
    a[1] = air(T0 + 10 * NS, 2200, 6000);           /* same epoch */
    a[2] = air(T0 + 5 * NS, 2200, 6000);            /* clock went back: new epoch */
    a[3] = air(T0 + 5 * NS + 3600 * NS, 2200, 6000); /* 1 h forward: a gap, same epoch */
    a[4] = air(T0 + 5 * NS + 3600 * NS + PAIR_EPOCH_JUMP_NS + NS, 2200, 6000); /* > 24 h: new */
    a[5] = rec(SENSOR_BME280, a[4].r.t_ns + 10 * NS, 2200, 6000, 0, BOOT_B, 0); /* new boot */
    CHECK(run_air(NULL, 0, a, 6, s, &st) == 6);
    CHECK(s[0].epoch == 0 && s[1].epoch == 0);
    CHECK(s[2].epoch == 1 && s[3].epoch == 1);
    CHECK(s[4].epoch == 2);
    CHECK(s[5].epoch == 3);
    CHECK(st.epochs == 4);
}

/* The ceiling clock stepping back inside one boot starts a new run; both
 * runs stay searchable. */
static void test_surface_runs(void)
{
    struct item c[2] = { ceil_(T0 + 100 * NS, 1600), ceil_(T0, 1800) };
    struct item a[2] = { air(T0, 2200, 6000), air(T0 + 101 * NS, 2200, 6000) };
    struct sample s[2];

    CHECK(run_air(c, 2, a, 2, s, NULL) == 2);
    CHECK_NEAR(s[0].t_surf, 18.0, 1e-9);
    CHECK_NEAR(s[1].t_surf, 16.0, 1e-9);
}

/* The ceiling source failing mid-stream keeps what was read. */
static void test_surface_read_error(void)
{
    struct item c[2] = { ceil_(T0, 1800), ceil_(T0 + 60 * NS, 1600) };
    struct arr src = { c, 2, 0, 1 }; /* fails before the second */
    struct pair p;
    struct sample s;

    pair_init(&p);
    pair_load_surface(&p, arr_next, &src);
    CHECK(p.st.surf_status == PAIR_SURF_READ_ERR);
    struct item a = air(T0, 2200, 6000);
    CHECK(pair_air(&p, &a.r, &a.src, &s) == 1);
    CHECK(!(s.flags & SAMPLE_DEGRADED));
    a = air(T0 + 60 * NS, 2200, 6000);
    CHECK(pair_air(&p, &a.r, &a.src, &s) == 1);
    CHECK(s.flags & SAMPLE_DEGRADED);
    pair_free(&p);
}

/* ---- allocation failure degrades instead of stopping ---- */
static int g_allow;

static void *limited_realloc(void *ptr, size_t n)
{
    if (g_allow <= 0)
        return NULL;
    g_allow--;
    return realloc(ptr, n);
}

static void test_nomem(void)
{
    enum { N = 5000 };
    struct item *c = malloc(N * sizeof *c);
    struct pair p;
    struct sample s;

    if (c == NULL) {
        perror("malloc");
        exit(2);
    }
    for (int i = 0; i < N; i++)
        c[i] = ceil_(T0 + (int64_t)i * NS, 1800);

    /* Nothing can be allocated: every sample degrades, nothing crashes. */
    struct arr src = { c, N, 0, -1 };
    g_allow = 0;
    pair_init(&p);
    p.realloc_fn = limited_realloc;
    pair_load_surface(&p, arr_next, &src);
    CHECK(p.st.surf_status == PAIR_SURF_NOMEM);
    CHECK(p.st.surf_indexed == 0);
    struct item a = air(T0, 2200, 6000);
    CHECK(pair_air(&p, &a.r, &a.src, &s) == 1);
    CHECK(s.flags & SAMPLE_DEGRADED);
    pair_free(&p);

    /* The first allocations succeed, growth fails: the readings already
     * indexed still pair, the rest degrade. */
    struct arr src2 = { c, N, 0, -1 };
    g_allow = 2;
    pair_init(&p);
    p.realloc_fn = limited_realloc;
    pair_load_surface(&p, arr_next, &src2);
    CHECK(p.st.surf_status == PAIR_SURF_NOMEM);
    CHECK(p.st.surf_indexed > 0 && p.st.surf_indexed < N);
    a = air(T0, 2200, 6000);
    CHECK(pair_air(&p, &a.r, &a.src, &s) == 1);
    CHECK(!(s.flags & SAMPLE_DEGRADED));
    a = air(T0 + (int64_t)(N - 1) * NS, 2200, 6000);
    CHECK(pair_air(&p, &a.r, &a.src, &s) == 1);
    CHECK(s.flags & SAMPLE_DEGRADED);
    pair_free(&p);
    free(c);
}

int main(void)
{
    test_exact_and_tolerance();
    test_nearest_and_tie();
    test_boot_and_invalid();
    test_labels_and_condensing();
    test_seq_ignored();
    test_epochs();
    test_surface_runs();
    test_surface_read_error();
    test_nomem();

    if (failures) {
        fprintf(stderr, "test_analysis_pair: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_analysis_pair: all checks passed\n");
    return 0;
}
