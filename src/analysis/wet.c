/* wet.c -- daily wet hours with enter/exit hysteresis (slice 3,
 * docs/analysis-plan.md). Our rule; libc supplies only the local calendar
 * (localtime_r, mktime).
 *
 * Crediting: the interval [t_i, t_i+1) between consecutive samples of one
 * epoch goes to the state after sample i, unless it is longer than
 * WET_GAP_NS (unknown: never dry) or sample i had no ceiling reading
 * (degraded). Nothing is credited across an epoch boundary. Intervals are
 * split at local midnight.
 */
#include <errno.h>
#include <string.h>
#include <time.h>

#include "wet.h"

#define NS_PER_S 1000000000LL

enum bucket { B_WET, B_DRY, B_UNKNOWN, B_DEGRADED };

enum wet_state wet_classify(enum wet_state cur, const struct sample *s)
{
    if (s->flags & SAMPLE_DEGRADED)
        return WET_UNKNOWN;
    if (s->rh_surf >= WET_ENTER_RH)
        return WET_WET;
    if (s->rh_surf < WET_EXIT_RH)
        return WET_DRY;
    return cur; /* in the band: hold, and UNKNOWN stays UNKNOWN */
}

void wet_init(struct wet_acc *acc, wet_day_fn emit, void *ctx)
{
    memset(acc, 0, sizeof *acc);
    acc->state = WET_UNKNOWN;
    acc->emit = emit;
    acc->ctx = ctx;
}

static time_t sec_floor(int64_t ns)
{
    int64_t s = ns / NS_PER_S;
    if (ns % NS_PER_S < 0)
        s--;
    return (time_t)s;
}

/* Local midnight of the day holding tm, plus days_ahead days. */
static int local_midnight(const struct tm *tm, int days_ahead, time_t *out)
{
    struct tm m = *tm;
    m.tm_hour = m.tm_min = m.tm_sec = 0;
    m.tm_mday += days_ahead;
    m.tm_isdst = -1;
    errno = 0;
    *out = mktime(&m);
    if (*out == (time_t)-1 && errno == 0)
        errno = EOVERFLOW;
    return *out == (time_t)-1 ? -1 : 0;
}

static void emit_day(struct wet_acc *acc)
{
    if (acc->have_day && acc->emit != NULL)
        acc->emit(&acc->day, acc->ctx);
    acc->have_day = 0;
}

/* Make the open day the one holding t_ns, emitting the previous one. */
static int ensure_day(struct wet_acc *acc, int64_t t_ns)
{
    struct tm tm;
    time_t sec, start, end;

    if (acc->have_day && t_ns >= acc->day_start_ns && t_ns < acc->day_end_ns)
        return 0;
    emit_day(acc);
    sec = sec_floor(t_ns);
    if (localtime_r(&sec, &tm) == NULL)
        return -1;
    if (local_midnight(&tm, 0, &start) < 0 || local_midnight(&tm, 1, &end) < 0)
        return -1;
    memset(&acc->day, 0, sizeof acc->day);
    acc->day.year = tm.tm_year + 1900;
    acc->day.month = tm.tm_mon + 1;
    acc->day.mday = tm.tm_mday;
    acc->day_start_ns = (int64_t)start * NS_PER_S;
    acc->day_end_ns = (int64_t)end * NS_PER_S;
    acc->have_day = 1;
    return 0;
}

static int credit(struct wet_acc *acc, int64_t t0, int64_t t1, enum bucket b, unsigned labels)
{
    while (t0 < t1) {
        if (ensure_day(acc, t0) < 0)
            return -1;
        int64_t seg = t1 < acc->day_end_ns ? t1 : acc->day_end_ns;
        double secs = (double)(seg - t0) / (double)NS_PER_S;
        switch (b) {
        case B_WET:      acc->day.wet_s += secs; break;
        case B_DRY:      acc->day.dry_s += secs; break;
        case B_UNKNOWN:  acc->day.unknown_s += secs; break;
        case B_DEGRADED: acc->day.degraded_s += secs; break;
        }
        acc->day.flags |= labels;
        t0 = seg;
    }
    return 0;
}

int wet_step(struct wet_acc *acc, const struct sample *s)
{
    if (acc->have_prev) {
        if (s->epoch != acc->prev_epoch) {
            acc->state = WET_UNKNOWN; /* no time across epochs */
        } else if (s->t_ns > acc->prev_t_ns) {
            int64_t dt = s->t_ns - acc->prev_t_ns;
            enum bucket b;

            if (dt > WET_GAP_NS)
                b = B_UNKNOWN;
            else if (acc->prev_flags & SAMPLE_DEGRADED)
                b = B_DEGRADED;
            else if (acc->state == WET_WET)
                b = B_WET;
            else if (acc->state == WET_DRY)
                b = B_DRY;
            else
                b = B_UNKNOWN;
            if (credit(acc, acc->prev_t_ns, s->t_ns, b, acc->prev_flags & SAMPLE_LABELS) < 0)
                return -1;
            if (dt > WET_GAP_NS)
                acc->state = WET_UNKNOWN;
        }
    }

    if (ensure_day(acc, s->t_ns) < 0)
        return -1;
    acc->day.flags |= s->flags & SAMPLE_LABELS;

    enum wet_state next = wet_classify(acc->state, s);
    if (next == WET_WET && acc->state != WET_WET)
        acc->entries++;
    acc->state = next;

    acc->have_prev = 1;
    acc->prev_t_ns = s->t_ns;
    acc->prev_epoch = s->epoch;
    acc->prev_flags = s->flags;
    return 0;
}

void wet_finish(struct wet_acc *acc)
{
    emit_day(acc);
}
