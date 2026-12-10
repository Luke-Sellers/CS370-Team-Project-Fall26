#include "log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* A whole line, newline included, is at most this long. It is one write(),
 * and under PIPE_BUF (4096 on Linux), so on a pipe no other process's line
 * can land inside it. A longer message is cut and marked. */
#define LOG_LINE_MAX 1024

static const char *g_prog = "?";
static const char *g_tag = "?";

void log_init(const char *prog, const char *tag)
{
    g_prog = prog;
    g_tag = tag;
}

void log_msg(const char *fmt, ...)
{
    static const char mark[] = "...[truncated]\n";
    int saved_errno = errno;
    struct timespec ts = { 0, 0 };
    struct tm tm;
    char when[32] = "0000-00-00T00:00:00";
    char line[LOG_LINE_MAX];
    size_t used;
    int n;

    if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && gmtime_r(&ts.tv_sec, &tm) != NULL)
        strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S", &tm);

    /* Build the whole line, then write it once. */
    n = snprintf(line, sizeof line, "%s.%03ldZ %s[%ld] %s: ", when, ts.tv_nsec / 1000000L,
                 g_prog, (long)getpid(), g_tag);
    if (n < 0)
        n = 0;
    used = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1;

    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(line + used, sizeof line - used, fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;

    if ((size_t)n < sizeof line - used) { /* fits, with room for the newline */
        used += (size_t)n;
        line[used++] = '\n';
    } else {
        used = sizeof line - 1;
        memcpy(line + used - (sizeof mark - 1), mark, sizeof mark - 1);
    }

    for (size_t off = 0; off < used;) {
        ssize_t w = write(STDERR_FILENO, line + off, used - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            break; /* stderr itself failed: there is nowhere left to report it */
        off += (size_t)w;
    }
    errno = saved_errno;
}

long log_rss_kb(void)
{
    /* /proc/self/statm: total resident ... (in pages) */
    FILE *f = fopen("/proc/self/statm", "re");
    long total, resident;
    long page = sysconf(_SC_PAGESIZE);
    long rc = -1;

    if (f == NULL || page <= 0)
        goto out;
    if (fscanf(f, "%ld %ld", &total, &resident) == 2)
        rc = resident * (page / 1024);
out:
    if (f != NULL)
        fclose(f);
    return rc;
}
