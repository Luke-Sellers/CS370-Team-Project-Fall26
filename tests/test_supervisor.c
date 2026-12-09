/* test_supervisor -- the supervisor end to end, with the real capture and
 * store binaries in --fake mode.
 *
 * Checks: both pipelines start; heartbeat at start; no pipe fd leaks into
 * any process; SIGKILL of a capture or a store is logged, the partner is
 * stopped, and the pair comes back after 1 s, then 2 s, then 4 s; the other
 * pipeline is never touched; SIGTERM stops everything with exit 0; bad
 * arguments exit 1.
 *
 * Not covered here (too slow for `make test`): the 60 s periodic heartbeat,
 * the backoff reset after a 60 s run, and SIGKILL after the 5 s grace.
 *
 * With --valgrind the supervisor itself runs under valgrind (its children
 * run natively), and any memory error or leak makes it exit 99, which fails
 * the exit-0 check. `make memcheck` uses this.
 *
 * usage: test_supervisor <build-dir> [--valgrind] */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static char g_sup[256];
static char g_tmp[64];   /* holds sup.log and data/ */
static char g_data[96];
static char g_log[96];
static char g_buf[1 << 16]; /* the log as last read */
static int g_valgrind;      /* run the supervisor under valgrind */

static int64_t now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) {
        perror("clock_gettime");
        exit(2);
    }
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) < 0 && errno == EINTR)
        ;
}

static void rm_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    if (d == NULL) {
        perror(dir);
        return;
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (unlinkat(dirfd(d), e->d_name, 0) < 0)
            perror(e->d_name);
    }
    closedir(d);
    if (rmdir(dir) < 0)
        perror(dir);
}

static void read_log(void)
{
    int fd = open(g_log, O_RDONLY | O_CLOEXEC);
    size_t have = 0;

    g_buf[0] = '\0';
    if (fd < 0)
        return;
    for (;;) {
        ssize_t r = read(fd, g_buf + have, sizeof g_buf - 1 - have);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        have += (size_t)r;
    }
    g_buf[have] = '\0';
    close(fd);
}

/* Wait for a complete log line at or after offset `from` that contains
 * `needle`. Returns the offset just past that line, or -1 on timeout.
 * The line is copied to `line` when given. */
static long wait_line(const char *needle, long from, long timeout_ms, char *line, size_t n)
{
    int64_t end = now_ms() + timeout_ms;

    for (;;) {
        read_log();
        const char *hit = strstr(g_buf + from, needle);
        if (hit != NULL) {
            const char *bol = hit;
            const char *eol = strchr(hit, '\n');
            while (bol > g_buf + from && bol[-1] != '\n')
                bol--;
            if (eol != NULL) {
                if (line != NULL) {
                    size_t len = (size_t)(eol - bol) < n - 1 ? (size_t)(eol - bol) : n - 1;
                    memcpy(line, bol, len);
                    line[len] = '\0';
                }
                return (long)(eol - g_buf) + 1;
            }
        }
        if (now_ms() >= end) {
            fprintf(stderr, "timed out waiting for \"%s\"\n", needle);
            return -1;
        }
        sleep_ms(20);
    }
}

/* Wait for "<sensor>: started capture pid=C store pid=S" after `from`. */
static long wait_started(const char *sensor, long from, pid_t *cap, pid_t *sto)
{
    char needle[64], line[512];
    long cp = -1, sp = -1;

    snprintf(needle, sizeof needle, "%s: started capture pid=", sensor);
    long off = wait_line(needle, from, 10000, line, sizeof line);
    if (off < 0)
        return -1;
    const char *p = strstr(line, "started capture pid=");
    if (p == NULL || sscanf(p, "started capture pid=%ld store pid=%ld", &cp, &sp) != 2)
        return -1;
    *cap = (pid_t)cp;
    *sto = (pid_t)sp;
    return off;
}

static int alive(pid_t pid)
{
    return pid > 0 && kill(pid, 0) == 0;
}

/* Count fds >= 3 of `pid`, and how many of those are pipes. Under
 * --valgrind, fds in the range valgrind reserves for itself at the top of
 * the soft limit are not the supervisor's and are skipped. */
static void count_fds(pid_t pid, int *extra, int *pipes)
{
    char dir[64], link[384], target[256];
    DIR *d;
    struct dirent *e;
    long top = -1;
    struct rlimit rl;

    if (g_valgrind && getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        top = (long)rl.rlim_cur - 16;
    *extra = *pipes = 0;
    snprintf(dir, sizeof dir, "/proc/%ld/fd", (long)pid);
    d = opendir(dir);
    if (d == NULL) {
        perror(dir);
        *extra = *pipes = -1;
        return;
    }
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || atoi(e->d_name) < 3 || (top > 0 && atoi(e->d_name) >= top))
            continue;
        snprintf(link, sizeof link, "%s/%s", dir, e->d_name);
        ssize_t n = readlink(link, target, sizeof target - 1);
        if (n < 0)
            continue; /* closed while we looked */
        target[n] = '\0';
        (*extra)++;
        if (strncmp(target, "pipe:", 5) == 0)
            (*pipes)++;
    }
    closedir(d);
}

static pid_t spawn_supervisor(const char *const args[])
{
    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        exit(2);
    }
    if (pid == 0) {
        int in = open("/dev/null", O_RDWR);
        int err = open(g_log, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
        if (in < 0 || err < 0 || dup2(in, 0) < 0 || dup2(in, 1) < 0 || dup2(err, 2) < 0)
            _exit(126);
        close(in);
        close(err);
        if (g_valgrind) {
            const char *vg[32] = { "valgrind", "--error-exitcode=99", "--leak-check=full",
                                   "--errors-for-leak-kinds=definite,indirect", "-q" };
            size_t n = 5;
            for (size_t i = 0; args[i] != NULL && n < 31; i++)
                vg[n++] = args[i];
            vg[n] = NULL;
            execvp("valgrind", (char *const *)vg);
        } else {
            execv(g_sup, (char *const *)args);
        }
        _exit(127);
    }
    return pid;
}

/* Exit status of `pid`, waiting at most timeout_ms; -1 on timeout
 * (the process is then SIGKILLed), -2 if it died by a signal. */
static int wait_exit(pid_t pid, long timeout_ms)
{
    int64_t end = now_ms() + timeout_ms;
    int st;

    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
        if (r < 0 && errno != EINTR) {
            perror("waitpid");
            return -1;
        }
        if (now_ms() >= end) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            return -1;
        }
        sleep_ms(20);
    }
}

/* SIGKILL one process of the bme280 pipeline and check the restart:
 * the kill is logged, the restart delay is `delay_s`, the old pair is gone,
 * a new pair starts. Returns the log offset after the new start. */
static long kill_and_check(const char *role, pid_t victim, pid_t partner, long delay_s,
                           long from, pid_t *cap, pid_t *sto)
{
    char needle[96];
    int64_t t0 = now_ms();

    CHECK(kill(victim, SIGKILL) == 0);

    snprintf(needle, sizeof needle, "bme280: %s pid=%ld killed by signal 9", role, (long)victim);
    long off = wait_line(needle, from, 5000, NULL, 0);
    CHECK(off > 0);
    snprintf(needle, sizeof needle, "bme280: restart in %ld s", delay_s);
    off = wait_line(needle, from, 10000, NULL, 0);
    CHECK(off > 0);
    if (off < 0)
        return from;

    off = wait_started("bme280", off, cap, sto);
    CHECK(off > 0);
    int64_t took = now_ms() - t0;
    CHECK(took >= delay_s * 1000 - 100);
    CHECK(took < delay_s * 1000 + 3000);
    CHECK(*cap != victim && *sto != partner);
    CHECK(!alive(victim) && !alive(partner)); /* both reaped by the supervisor */
    CHECK(alive(*cap) && alive(*sto));
    return off < 0 ? from : off;
}

static void test_restart_cycle(void)
{
    const char *args[] = { g_sup, "--dir", g_data, "--fake", "--interval-ms", "50", NULL };
    pid_t sup, bcap, bsto, mcap, msto;
    int extra, pipes;

    sup = spawn_supervisor(args);

    long ob = wait_started("bme280", 0, &bcap, &bsto);
    long om = wait_started("mlx90614", 0, &mcap, &msto);
    CHECK(ob > 0 && om > 0);
    CHECK(wait_line("heartbeat uptime_s=0", 0, 5000, NULL, 0) > 0);
    CHECK(strstr(g_buf, "bme280=up(") != NULL && strstr(g_buf, "restarts=0)") != NULL);
    if (ob < 0 || om < 0)
        goto stop;

    sleep_ms(300); /* let the children finish opening their files */

    /* No process holds a pipe it should not: the supervisor none at all,
     * each capture nothing past 0-2, each store only its own files. */
    count_fds(sup, &extra, &pipes);
    CHECK(pipes == 0);
    count_fds(bcap, &extra, &pipes);
    CHECK(extra == 0);
    count_fds(mcap, &extra, &pipes);
    CHECK(extra == 0);
    count_fds(bsto, &extra, &pipes);
    CHECK(extra >= 0 && pipes == 0);
    count_fds(msto, &extra, &pipes);
    CHECK(extra >= 0 && pipes == 0);

    /* kill -9 the capture: restart in 1 s; again: 2 s; then the store: 4 s. */
    long off = ob > om ? ob : om;
    off = kill_and_check("capture", bcap, bsto, 1, off, &bcap, &bsto);
    off = kill_and_check("capture", bcap, bsto, 2, off, &bcap, &bsto);
    off = kill_and_check("store", bsto, bcap, 4, off, &bcap, &bsto);

    /* The partner was stopped by SIGTERM, not left to fail on its own. */
    read_log();
    CHECK(strstr(g_buf, "bme280: pipeline down; stopping the rest of it") != NULL);
    CHECK(strstr(g_buf, "bme280: restarting (restart #3)") != NULL);

    /* The mlx90614 pipeline never noticed. */
    CHECK(alive(mcap) && alive(msto));
    CHECK(strstr(g_buf, "mlx90614: restart") == NULL);
    CHECK(strstr(g_buf, "mlx90614: capture pid") == NULL);

stop:
    CHECK(kill(sup, SIGTERM) == 0);
    CHECK(wait_exit(sup, 10000) == 0);
    CHECK(!alive(bcap) && !alive(bsto) && !alive(mcap) && !alive(msto));
    read_log();
    CHECK(strstr(g_buf, "stop reason=signal exit=0") != NULL);
    CHECK(strstr(g_buf, "restarts bme280=3 mlx90614=0") != NULL);
    if (failures)
        fprintf(stderr, "---- supervisor log ----\n%s", g_buf);
}

static void test_usage(void)
{
    const char *none[] = { g_sup, NULL };
    const char *nodir[] = { g_sup, "--fake", NULL };
    const char *badint[] = { g_sup, "--dir", g_data, "--interval-ms", "0", NULL };
    const char *unknown[] = { g_sup, "--dir", g_data, "--bogus", NULL };

    CHECK(wait_exit(spawn_supervisor(none), 5000) == 1);
    CHECK(wait_exit(spawn_supervisor(nodir), 5000) == 1);
    CHECK(wait_exit(spawn_supervisor(badint), 5000) == 1);
    CHECK(wait_exit(spawn_supervisor(unknown), 5000) == 1);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[2], "--valgrind") == 0)
        g_valgrind = 1;
    else if (argc != 2) {
        fprintf(stderr, "usage: test_supervisor <build-dir> [--valgrind]\n");
        return 2;
    }
    snprintf(g_sup, sizeof g_sup, "%s/supervisor", argv[1]);
    if (access(g_sup, X_OK) < 0) {
        fprintf(stderr, "test_supervisor: need %s\n", g_sup);
        return 2;
    }
    strcpy(g_tmp, "/tmp/mwsup.XXXXXX");
    if (mkdtemp(g_tmp) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    snprintf(g_data, sizeof g_data, "%s/data", g_tmp);
    snprintf(g_log, sizeof g_log, "%s/sup.log", g_tmp);
    if (mkdir(g_data, 0755) < 0) {
        perror(g_data);
        return 2;
    }

    test_restart_cycle();
    test_usage();

    rm_dir(g_data);
    if (unlink(g_log) < 0)
        perror(g_log);
    if (rmdir(g_tmp) < 0)
        perror(g_tmp);

    if (failures == 0)
        printf("test_supervisor: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
