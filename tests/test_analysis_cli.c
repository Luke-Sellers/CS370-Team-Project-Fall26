/* test_analysis_cli -- slice 6b of docs/analysis-plan.md: mwanalyze end to
 * end. Store dirs are written either with the store API (known values) or by
 * the real fake pipeline (capture --fake --binary | store); mwanalyze runs as
 * a child process with TZ=UTC0 and its stdout is checked line by line.
 *
 * usage: test_analysis_cli <build-dir>   (holding capture, store, mwanalyze) */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "record.h"
#include "store.h"

static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define NS 1000000000LL
#define T0 (1796731200LL * NS) /* 2026-12-08T12:00:00Z */

static char g_cap[256], g_store[256], g_ana[256];
static char g_dir[64];
static char g_out[8192 * 16];

/* ---- fixtures ---- */

static void setup(void)
{
    strcpy(g_dir, "/tmp/mwanalyze.XXXXXX");
    if (mkdtemp(g_dir) == NULL) {
        perror("mkdtemp");
        exit(2);
    }
}

static void teardown(void)
{
    DIR *d = opendir(g_dir);
    struct dirent *e;

    if (d == NULL) {
        perror("opendir");
        exit(2);
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (unlinkat(dirfd(d), e->d_name, 0) < 0)
            perror(e->d_name);
    }
    closedir(d);
    if (rmdir(g_dir) < 0)
        perror("rmdir");
}

static void cloexec(int fd)
{
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        perror("fcntl");
        exit(2);
    }
}

static int open_out(const char *name)
{
    char p[128];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        perror(p);
        exit(2);
    }
    return fd;
}

static pid_t spawn(const char *const argv[], int in, int out, int err)
{
    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        exit(2);
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        if ((in >= 0 && dup2(in, 0) < 0) || (out >= 0 && dup2(out, 1) < 0) ||
            (err >= 0 && dup2(err, 2) < 0))
            _exit(127);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    return pid;
}

static int wait_exit(pid_t pid)
{
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) {
            perror("waitpid");
            exit(2);
        }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

/* Run mwanalyze on g_dir (or the given args); stdout into g_out. Returns exit code. */
static int analyze_args(const char *const argv[])
{
    int out = open_out("ana.out"), err = open_out("ana.err");
    int rc = wait_exit(spawn(argv, -1, out, err));
    close(out);
    close(err);

    char p[128];
    snprintf(p, sizeof p, "%s/ana.out", g_dir);
    FILE *f = fopen(p, "r");
    if (f == NULL) {
        perror(p);
        exit(2);
    }
    size_t n = fread(g_out, 1, sizeof g_out - 1, f);
    g_out[n] = '\0';
    CHECK(!ferror(f) && n < sizeof g_out - 1);
    fclose(f);
    return rc;
}

static int analyze(void)
{
    const char *argv[] = { g_ana, "--dir", g_dir, NULL };
    return analyze_args(argv);
}

/* Count output lines starting with prefix; of those, how many contain each word. */
struct lines { int n, with_a, with_b; };

static struct lines count_lines(const char *prefix, const char *a, const char *b)
{
    struct lines r = { 0, 0, 0 };
    size_t pl = strlen(prefix);
    for (char *s = g_out; *s;) {
        char *nl = strchr(s, '\n');
        size_t len = nl ? (size_t)(nl - s) : strlen(s);
        if (len >= pl && strncmp(s, prefix, pl) == 0) {
            char line[512];
            size_t m = len < sizeof line - 1 ? len : sizeof line - 1;
            memcpy(line, s, m);
            line[m] = '\0';
            r.n++;
            r.with_a += a && strstr(line, a) != NULL;
            r.with_b += b && strstr(line, b) != NULL;
        }
        s += len + (nl ? 1 : 0);
    }
    return r;
}

static int has(const char *text)
{
    return strstr(g_out, text) != NULL;
}

/* Write records through the real store API (fills CRC, current boot). */
static void store_write(enum sensor_id sensor, const struct record *r, int n)
{
    struct store *st;
    CHECK(store_open(g_dir, sensor, &st, NULL) == STORE_OK);
    for (int i = 0; i < n; i++)
        CHECK(store_append(st, &r[i]) == STORE_OK);
    CHECK(store_close(st) == STORE_OK);
}

static struct record mk(enum sensor_id sensor, uint32_t seq, int64_t t_ns, int32_t a, int32_t b,
                        unsigned flags)
{
    struct record r;
    memset(&r, 0, sizeof r);
    r.magic = RECORD_MAGIC;
    r.sensor = (uint8_t)sensor;
    r.flags = (uint8_t)flags;
    r.seq = seq;
    r.t_ns = t_ns;
    r.a = a;
    r.b = b;
    return r;
}

/* capture --fake --binary | store, for one sensor; returns after both exit. */
static void fake_pipeline(const char *sensor, const char *interval_ms, const char *count,
                          pid_t *cap, pid_t *sto)
{
    int p[2];
    if (pipe(p) < 0) {
        perror("pipe");
        exit(2);
    }
    cloexec(p[0]);
    cloexec(p[1]);
    int err = open_out(strcmp(sensor, "bme280") == 0 ? "cap_bme.err" : "cap_mlx.err");
    const char *cargv[] = { g_cap, "--sensor", sensor, "--fake", "--binary", "--interval-ms",
                            interval_ms, "--count", count, NULL };
    const char *sargv[] = { g_store, "--sensor", sensor, "--dir", g_dir, NULL };
    *cap = spawn(cargv, -1, p[1], err);
    *sto = spawn(sargv, p[0], -1, err);
    close(p[0]);
    close(p[1]);
    close(err);
}

/* ---- tests ---- */

/* Known values: 22.00 C / 60.00 % air; ceiling 16 C (87.24 %, wet) for five
 * samples, then 20 C (67.85 %, dry) for five. 10 s spacing. */
static void test_known_values(void)
{
    struct record air[10], ceil[10];

    setup();
    for (int i = 0; i < 10; i++) {
        air[i] = mk(SENSOR_BME280, (uint32_t)i + 1, T0 + i * 10 * NS, 2200, 6000, 0);
        ceil[i] = mk(SENSOR_MLX90614, (uint32_t)i + 1, T0 + i * 10 * NS + 2 * NS,
                     i < 5 ? 1600 : 2000, 2200, 0);
    }
    store_write(SENSOR_BME280, air, 10);
    store_write(SENSOR_MLX90614, ceil, 10);

    CHECK(analyze() == 0);
    struct lines s = count_lines("sample ", "td=13.88C", "DEGRADED");
    CHECK(s.n == 10);
    CHECK(s.with_a == 10);
    CHECK(s.with_b == 0);
    CHECK(count_lines("sample ", "srh=87.24%", NULL).with_a == 5);
    CHECK(count_lines("sample ", "srh=67.85%", NULL).with_a == 5);
    CHECK(count_lines("sample ", "SYNTHETIC", NULL).with_a == 0);
    CHECK(has("sample 2026-12-08T12:00:00+0000 "));
    /* [0,50) wet = 50 s = 0.0139 h; [50,90) dry = 40 s = 0.0111 h. */
    CHECK(has("day 2026-12-08 wet=0.0139h dry=0.0111h unknown=0.0000h degraded=0.0000h"));
    CHECK(count_lines("day ", "SYNTHETIC", NULL).with_a == 0);
    CHECK(has("summary real_days=1 synthetic_days_excluded=0 wet=0.0139h"));
    CHECK(count_lines("# status: OK", NULL, NULL).n == 2); /* header and footer */
    CHECK(has("UNVALIDATED"));
    teardown();
}

/* The MLX90614 is missing entirely: real fake pipeline for the BME280 only. */
static void test_no_mlx_fake_pipeline(void)
{
    pid_t cap, sto;

    setup();
    fake_pipeline("bme280", "1", "30", &cap, &sto);
    CHECK(wait_exit(cap) == 0);
    CHECK(wait_exit(sto) == 0);

    CHECK(analyze() == 0);
    CHECK(count_lines("# status: DEGRADED (mlx90614: no data)", NULL, NULL).n == 2);
    struct lines s = count_lines("sample ", "SYNTHETIC", "DEGRADED");
    CHECK(s.n == 30);
    CHECK(s.with_a == 30); /* every record labeled */
    CHECK(s.with_b == 30);
    CHECK(count_lines("sample ", "srh=-", "td=").with_b == 30); /* dew point still shown */
    struct lines d = count_lines("day ", "SYNTHETIC", NULL);
    CHECK(d.n >= 1 && d.with_a == d.n);
    CHECK(has("summary real_days=0 "));
    teardown();
}

/* Both sensors through the real fake pipelines at once: paired, all labeled. */
static void test_both_fake_pipelines(void)
{
    pid_t c1, s1, c2, s2;

    setup();
    fake_pipeline("bme280", "50", "20", &c1, &s1);
    fake_pipeline("mlx90614", "50", "20", &c2, &s2);
    CHECK(wait_exit(c1) == 0);
    CHECK(wait_exit(s1) == 0);
    CHECK(wait_exit(c2) == 0);
    CHECK(wait_exit(s2) == 0);

    CHECK(analyze() == 0);
    CHECK(count_lines("# status: OK", NULL, NULL).n == 2);
    struct lines s = count_lines("sample ", "SYNTHETIC", "DEGRADED");
    CHECK(s.n == 20);
    CHECK(s.with_a == 20);
    CHECK(s.with_b == 0);
    CHECK(count_lines("sample ", "srh=-", NULL).with_a == 0);
    teardown();
}

/* Records salvaged from a quarantined segment are included and labeled. */
static void test_salvaged(void)
{
    struct record air[5];
    char p[128];

    setup();
    for (int i = 0; i < 5; i++)
        air[i] = mk(SENSOR_BME280, (uint32_t)i + 1, T0 + i * 10 * NS, 2200, 6000, 0);
    store_write(SENSOR_BME280, air, 5);

    /* Corrupt record 3 of 5 (mid-file), then let store_open quarantine it. */
    snprintf(p, sizeof p, "%s/bme280.000001.mwlog", g_dir);
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    unsigned char junk = 0x5A;
    CHECK(pwrite(fd, &junk, 1, 32 + 2 * 32 + 12) == 1);
    CHECK(close(fd) == 0);
    struct store *st;
    struct store_open_info info;
    CHECK(store_open(g_dir, SENSOR_BME280, &st, &info) == STORE_OK);
    CHECK(info.quarantined == 1);
    CHECK(store_close(st) == STORE_OK);

    CHECK(analyze() == 0);
    struct lines s = count_lines("sample ", "SALVAGED", NULL);
    CHECK(s.n == 2); /* the two records before the bad one */
    CHECK(s.with_a == 2);
    CHECK(count_lines("day ", "SALVAGED", NULL).with_a == 1);
    CHECK(has("summary real_days=1 ")); /* salvaged days stay in the totals */
    teardown();
}

static void test_usage_and_setup(void)
{
    setup();
    const char *none[] = { g_ana, NULL };
    CHECK(analyze_args(none) == 1);
    const char *bad[] = { g_ana, "--dir", NULL };
    CHECK(analyze_args(bad) == 1);
    const char *missing[] = { g_ana, "--dir", "/nonexistent/moldwatch", NULL };
    CHECK(analyze_args(missing) == 4);
    teardown();
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: test_analysis_cli <build-dir>\n");
        return 2;
    }
    snprintf(g_cap, sizeof g_cap, "%s/capture", argv[1]);
    snprintf(g_store, sizeof g_store, "%s/store", argv[1]);
    snprintf(g_ana, sizeof g_ana, "%s/mwanalyze", argv[1]);
    signal(SIGPIPE, SIG_IGN);
    if (setenv("TZ", "UTC0", 1) < 0) { /* children inherit it */
        perror("setenv");
        return 2;
    }

    test_known_values();
    test_no_mlx_fake_pipeline();
    test_both_fake_pipelines();
    test_salvaged();
    test_usage_and_setup();

    if (failures) {
        fprintf(stderr, "test_analysis_cli: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_analysis_cli: all checks passed\n");
    return 0;
}
