/* mwanalyze -- read both sensors' logs through the store reader and print
 * surface RH per sample and wet hours per local day (slice 6b,
 * docs/analysis-plan.md).
 *
 *   mwanalyze --dir DIR
 *
 * stdout: the report. Lines start with "# " (header/footer), "sample ",
 *         "day " or "summary ". Every line built from a SYNTHETIC record says
 *         SYNTHETIC; salvaged ones say SALVAGED; air-only ones say DEGRADED.
 * stderr: timestamped log.
 *
 * Losing the MLX90614 (no data, unreadable, or no memory for its index)
 * degrades the report to air dew point only and is not an error.
 *
 * Exit codes: 0 done (including degraded), 1 bad arguments, 3 the BME280 log
 * could not be read to the end (what was read is still reported), 4 setup
 * failed (BME280 log dir unopenable, local time unavailable, stdout failed).
 * One-shot tool, not a daemon: no heartbeat.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "pair.h"
#include "psychro.h"
#include "store.h"
#include "wet.h"

enum { EXIT_DONE = 0, EXIT_USAGE = 1, EXIT_READ = 3, EXIT_SETUP = 4 };

#define NS_PER_S 1000000000LL

/* Totals over real-data days only: synthetic days are printed but kept out. */
struct totals {
    double   wet_s, dry_s, unknown_s, degraded_s;
    unsigned real_days, synthetic_days;
};

static void usage(FILE *f)
{
    fprintf(f, "usage: mwanalyze --dir DIR\n"
               "  reads bme280 and mlx90614 logs written by store in DIR\n");
}

/* store_reader_next with the pair_next_fn shape. */
static int reader_next(void *ctx, struct record *out, struct store_rec_src *src)
{
    return store_reader_next(ctx, out, src);
}

static const char *labels(unsigned flags)
{
    static const char *const tab[4] = { "", " SYNTHETIC", " SALVAGED", " SYNTHETIC SALVAGED" };
    return tab[(flags & SAMPLE_SYNTHETIC ? 1 : 0) | (flags & SAMPLE_SALVAGED ? 2 : 0)];
}

static void on_day(const struct wet_day *d, void *ctx)
{
    struct totals *t = ctx;

    printf("day %04d-%02d-%02d wet=%.4fh dry=%.4fh unknown=%.4fh degraded=%.4fh%s\n", d->year,
           d->month, d->mday, d->wet_s / 3600.0, d->dry_s / 3600.0, d->unknown_s / 3600.0,
           d->degraded_s / 3600.0, labels(d->flags));
    if (d->flags & SAMPLE_SYNTHETIC) {
        t->synthetic_days++;
        return;
    }
    t->real_days++;
    t->wet_s += d->wet_s;
    t->dry_s += d->dry_s;
    t->unknown_s += d->unknown_s;
    t->degraded_s += d->degraded_s;
}

static void print_sample(const struct sample *s)
{
    char when[40];
    int64_t secs = s->t_ns / NS_PER_S - (s->t_ns % NS_PER_S < 0);
    time_t sec = (time_t)secs;
    struct tm tm;

    if (localtime_r(&sec, &tm) == NULL ||
        strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S%z", &tm) == 0)
        snprintf(when, sizeof when, "t_ns=%" PRId64, s->t_ns);
    printf("sample %s air=%.2fC rh=%.2f%% td=%.2fC", when, s->t_air, s->rh_air, s->td);
    if (s->flags & SAMPLE_DEGRADED)
        printf(" surf=- srh=- DEGRADED");
    else
        printf(" surf=%.2fC srh=%.2f%%%s", s->t_surf, s->rh_surf,
               (s->flags & SAMPLE_CONDENSING) ? " CONDENSING" : "");
    printf("%s\n", labels(s->flags));
}

static const char *surf_problem(enum pair_surf_status st)
{
    switch (st) {
    case PAIR_SURF_NONE:     return "no data";
    case PAIR_SURF_READ_ERR: return "read error";
    case PAIR_SURF_NOMEM:    return "out of memory";
    case PAIR_SURF_OK:       break;
    }
    return NULL;
}

static void print_status(const struct pair_stats *st, int final)
{
    const char *why = surf_problem(st->surf_status);

    if (why != NULL)
        printf("# status: DEGRADED (mlx90614: %s): air dew point only; "
               "no surface RH or wet hours\n", why);
    else if (final && st->samples == 0)
        printf("# status: OK (no air samples)\n");
    else if (final && st->degraded > 0)
        printf("# status: PARTIAL (%.1f%% of samples degraded, no ceiling reading within 10 s)\n",
               100.0 * (double)st->degraded / (double)st->samples);
    else
        printf("# status: OK\n");
}

static void print_reader(const char *name, const struct store_reader_stats *rs)
{
    printf("# %s reader: segments=%" PRIu32 " quarantined_files=%" PRIu32
           " salvaged_records=%" PRIu64 " bad_header=%" PRIu32 " corrupt_stops=%" PRIu32
           " vanished=%" PRIu32 "\n",
           name, rs->segments, rs->quarantined_files, rs->salvaged_records, rs->bad_header,
           rs->corrupt_stops, rs->vanished);
}

int main(int argc, char **argv)
{
    struct store_reader *air_rd = NULL, *surf_rd = NULL;
    struct store_reader_stats air_rs, surf_rs;
    int have_surf_rs = 0, code = EXIT_DONE, rc;
    struct pair p;
    struct wet_acc wet;
    struct totals tot;
    struct record r;
    struct store_rec_src src;
    struct sample s;

    if (argc != 3 || strcmp(argv[1], "--dir") != 0) {
        usage(stderr);
        return EXIT_USAGE;
    }
    const char *dir = argv[2];
    log_init("mwanalyze", "analysis");
    tzset();

    /* The air log is required; without it there is nothing to analyze. */
    if (store_reader_open(dir, SENSOR_BME280, &air_rd) != STORE_OK) {
        log_msg("cannot read the bme280 log in %s: %s", dir, strerror(errno));
        return EXIT_SETUP;
    }

    /* The ceiling log is optional: any failure degrades. */
    pair_init(&p);
    if (store_reader_open(dir, SENSOR_MLX90614, &surf_rd) != STORE_OK) {
        log_msg("cannot read the mlx90614 log in %s: %s", dir, strerror(errno));
        p.st.surf_status = PAIR_SURF_READ_ERR;
    } else {
        pair_load_surface(&p, reader_next, surf_rd);
        store_reader_stats(surf_rd, &surf_rs);
        have_surf_rs = 1;
        if (store_reader_close(surf_rd) != STORE_OK)
            log_msg("closing the mlx90614 reader failed: %s", strerror(errno));
    }
    if (surf_problem(p.st.surf_status) != NULL)
        log_msg("mlx90614 %s: continuing DEGRADED (air dew point only)",
                surf_problem(p.st.surf_status));

    printf("# mwanalyze dir=%s\n", dir);
    printf("# thresholds UNVALIDATED (no real shower or ceiling data yet): wet enter srh>=%.1f%% "
           "exit srh<%.1f%%; pairing nearest within %lld s; gap %lld s; days in local time\n",
           WET_ENTER_RH, WET_EXIT_RH, PAIR_TOL_NS / NS_PER_S, WET_GAP_NS / NS_PER_S);
    print_status(&p.st, 0);

    memset(&tot, 0, sizeof tot);
    wet_init(&wet, on_day, &tot);
    while ((rc = store_reader_next(air_rd, &r, &src)) == 1) {
        if (pair_air(&p, &r, &src, &s) != 1)
            continue;
        if (wet_step(&wet, &s) < 0) { /* may print the finished day first */
            log_msg("local date unavailable: %s", strerror(errno));
            code = EXIT_SETUP;
            break;
        }
        print_sample(&s);
    }
    if (rc < 0) {
        log_msg("reading the bme280 log failed: %s; reporting what was read", strerror(errno));
        code = EXIT_READ;
    }
    wet_finish(&wet);

    store_reader_stats(air_rd, &air_rs);
    if (store_reader_close(air_rd) != STORE_OK)
        log_msg("closing the bme280 reader failed: %s", strerror(errno));

    print_reader("bme280", &air_rs);
    if (have_surf_rs)
        print_reader("mlx90614", &surf_rs);
    else
        printf("# mlx90614 reader: unavailable\n");
    printf("# pairing (all records, synthetic included): air_records=%" PRIu64
           " air_invalid=%" PRIu64 " samples=%" PRIu64 " paired=%" PRIu64 " degraded=%" PRIu64
           " epochs=%" PRIu32 " surf_records=%" PRIu64 " surf_invalid=%" PRIu64
           " surf_indexed=%" PRIu64 "\n",
           p.st.air_records, p.st.air_invalid, p.st.samples, p.st.paired, p.st.degraded,
           p.st.epochs, p.st.surf_records, p.st.surf_invalid, p.st.surf_indexed);

    double all = tot.wet_s + tot.dry_s + tot.unknown_s + tot.degraded_s;
    printf("summary real_days=%u synthetic_days_excluded=%u wet=%.4fh dry=%.4fh unknown=%.4fh "
           "degraded=%.4fh",
           tot.real_days, tot.synthetic_days, tot.wet_s / 3600.0, tot.dry_s / 3600.0,
           tot.unknown_s / 3600.0, tot.degraded_s / 3600.0);
    if (all > 0.0)
        printf(" surface_coverage=%.1f%%\n", 100.0 * (tot.wet_s + tot.dry_s) / all);
    else
        printf(" surface_coverage=-\n");
    print_status(&p.st, 1);
    pair_free(&p);

    if (fflush(stdout) != 0 || ferror(stdout)) {
        log_msg("writing the report failed: %s", strerror(errno));
        if (code == EXIT_DONE)
            code = EXIT_SETUP;
    }
    log_msg("done exit=%d samples=%" PRIu64 " degraded=%" PRIu64, code, p.st.samples,
            p.st.degraded);
    return code;
}
