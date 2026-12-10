/* test_log -- log_msg writes each line whole.
 *
 * Several processes share one stderr (the supervisor and its four children
 * all write to the same journal stream), so a line written in pieces can be
 * split by another process's line. Here 8 children log 500 lines each onto
 * one pipe at once; every line read back must be one child's line, intact,
 * in that child's order. A message longer than a line is cut to one line
 * that ends in "...[truncated]".
 *
 * usage: test_log */
#define _GNU_SOURCE

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stdout, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

enum { NCHILD = 8, NLINES = 500, PAYLOAD = 200, LINE_MAX_BYTES = 1024 };

static char g_out[4 << 20]; /* everything the children wrote */

/* Fork `n` children that run `fn(i)` with stderr on a fresh pipe, collect
 * all their output into g_out, and reap them. Returns the byte count, or
 * -1 on a setup error. pids[i] gets child i's pid. */
static long run_children(int n, void (*fn)(int), pid_t *pids)
{
    int fds[2];
    size_t have = 0;

    if (pipe(fds) < 0) {
        perror("pipe");
        return -1;
    }
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return -1;
        }
        if (pid == 0) {
            close(fds[0]);
            if (dup2(fds[1], STDERR_FILENO) < 0)
                _exit(126);
            close(fds[1]);
            fn(i);
            _exit(0);
        }
        pids[i] = pid;
    }
    close(fds[1]);
    for (;;) {
        if (have == sizeof g_out - 1) {
            fprintf(stdout, "FAIL: output larger than %zu bytes\n", sizeof g_out - 1);
            failures++;
            break;
        }
        ssize_t r = read(fds[0], g_out + have, sizeof g_out - 1 - have);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            perror("read");
            break;
        }
        if (r == 0)
            break;
        have += (size_t)r;
    }
    g_out[have] = '\0';
    close(fds[0]);
    for (int i = 0; i < n; i++) {
        int st;
        CHECK(waitpid(pids[i], &st, 0) == pids[i] && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    return (long)have;
}

static char g_tag[16];

static void many_lines(int i)
{
    char payload[PAYLOAD + 1];

    memset(payload, 'a' + i, PAYLOAD);
    payload[PAYLOAD] = '\0';
    snprintf(g_tag, sizeof g_tag, "c%d", i);
    log_init("t", g_tag);
    for (int j = 0; j < NLINES; j++)
        log_msg("seq=%d %s", j, payload);
}

/* One line: "YYYY-MM-DDTHH:MM:SS.mmmZ t[PID] cI: seq=J <payload>". Returns
 * the child index, or -1 if the line is not well formed. */
static int parse_line(const char *line, size_t len, const pid_t *pids, int *seq)
{
    int y, mo, d, h, mi, s, ms, n = 0, idx;
    long pid;

    if (len < 24 || line[4] != '-' || line[10] != 'T' || line[23] != 'Z')
        return -1;
    if (sscanf(line, "%4d-%2d-%2dT%2d:%2d:%2d.%3dZ t[%ld] c%d: seq=%d %n", &y, &mo, &d, &h, &mi,
               &s, &ms, &pid, &idx, seq, &n) != 10 || n == 0)
        return -1;
    if (idx < 0 || idx >= NCHILD || pids[idx] != (pid_t)pid)
        return -1;
    if (len - (size_t)n != PAYLOAD)
        return -1;
    for (size_t k = (size_t)n; k < len; k++)
        if (line[k] != 'a' + idx)
            return -1;
    return idx;
}

static void test_concurrent_lines(void)
{
    pid_t pids[NCHILD];
    int next_seq[NCHILD] = { 0 };
    long bad = 0, lines = 0;

    long have = run_children(NCHILD, many_lines, pids);
    CHECK(have > 0);
    if (have <= 0)
        return;
    CHECK(g_out[have - 1] == '\n');

    for (char *line = g_out; *line != '\0';) {
        char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        int seq = -1;
        int idx = parse_line(line, len, pids, &seq);

        lines++;
        if (idx < 0 || seq != next_seq[idx]) {
            if (bad < 3)
                fprintf(stdout, "bad line %ld: %.*s\n", lines, len > 120 ? 120 : (int)len, line);
            bad++;
        } else {
            next_seq[idx]++;
        }
        if (eol == NULL)
            break;
        line = eol + 1;
    }
    if (bad)
        fprintf(stdout, "%ld of %ld lines were split or out of order\n", bad, lines);
    CHECK(bad == 0);
    CHECK(lines == NCHILD * NLINES);
    for (int i = 0; i < NCHILD; i++)
        CHECK(next_seq[i] == NLINES);
}

static void one_long_line(int i)
{
    static char big[3000];

    (void)i;
    memset(big, 'z', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    log_init("t", "long");
    log_msg("%s", big);
}

static void test_truncation(void)
{
    pid_t pid;
    long have = run_children(1, one_long_line, &pid);
    const char *mark = "...[truncated]\n";

    CHECK(have > 0 && have <= LINE_MAX_BYTES);
    CHECK(have > 0 && strchr(g_out, '\n') == g_out + have - 1); /* exactly one line */
    CHECK(have >= (long)strlen(mark) && strcmp(g_out + have - strlen(mark), mark) == 0);
    CHECK(strstr(g_out, " t[") != NULL && strstr(g_out, "] long: zzz") != NULL);
}

int main(void)
{
    test_concurrent_lines();
    test_truncation();
    if (failures == 0)
        printf("test_log: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
