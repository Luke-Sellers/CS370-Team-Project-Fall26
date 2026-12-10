/* test_supervisor -- the supervisor end to end, with the real capture and
 * store binaries in --fake mode.
 *
 * Checks: both pipelines start; heartbeat at start; no fd leaks into any
 * process, at start and after restarts (a store holds exactly its dir, lock
 * and segment); SIGKILL of a capture or a store is logged, the partner is
 * stopped, and the pair comes back after 1 s, then 2 s, then 4 s; the other
 * pipeline is never touched, in either direction; a stop drains (every
 * record sent is stored); a child that ignores its stop is escalated after
 * each 5 s grace; SIGTERM and SIGINT stop everything with exit 0; a
 * SIGKILLed supervisor leaves no child behind; missing capture or store
 * exits 4; bad arguments exit 1.
 *
 * Not covered here (too slow for `make test`): the 60 s periodic heartbeat
 * and the backoff reset after a 60 s run.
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
#include <sys/prctl.h>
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
static const char *g_build; /* where capture and store were built */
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

/* A running store holds exactly three fds past 0-2: the data dir, its
 * "<sensor>.lock" and its open "<sensor>.NNNNNN.mwlog" segment. Anything
 * else (a pipe, a leftover segment, a second lock) is a leak. */
static int store_fds_ok(pid_t pid, const char *dir, const char *sensor)
{
    char path[64], link[384], target[256], want[256];
    DIR *d;
    struct dirent *e;
    int n_dir = 0, n_lock = 0, n_seg = 0, other = 0;

    snprintf(path, sizeof path, "/proc/%ld/fd", (long)pid);
    d = opendir(path);
    if (d == NULL) {
        perror(path);
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || atoi(e->d_name) < 3)
            continue;
        snprintf(link, sizeof link, "%s/%s", path, e->d_name);
        ssize_t n = readlink(link, target, sizeof target - 1);
        if (n < 0)
            continue;
        target[n] = '\0';
        const char *base = strrchr(target, '/');
        unsigned counter;
        char tail[8];
        snprintf(want, sizeof want, "%s.lock", sensor);
        if (strcmp(target, dir) == 0) {
            n_dir++;
        } else if (base != NULL && strncmp(target, dir, strlen(dir)) == 0 &&
                   strcmp(base + 1, want) == 0) {
            n_lock++;
        } else if (base != NULL && strncmp(target, dir, strlen(dir)) == 0 &&
                   strncmp(base + 1, sensor, strlen(sensor)) == 0 &&
                   sscanf(base + 1 + strlen(sensor), ".%6u.%7s", &counter, tail) == 2 &&
                   strcmp(tail, "mwlog") == 0) {
            n_seg++;
        } else {
            fprintf(stderr, "store %s pid=%ld holds unexpected fd %s -> %s\n", sensor, (long)pid,
                    e->d_name, target);
            other++;
        }
    }
    closedir(d);
    if (n_dir != 1 || n_lock != 1 || n_seg != 1 || other != 0)
        fprintf(stderr, "store %s pid=%ld: dir=%d lock=%d segment=%d other=%d\n", sensor,
                (long)pid, n_dir, n_lock, n_seg, other);
    return n_dir == 1 && n_lock == 1 && n_seg == 1 && other == 0;
}

static pid_t spawn_supervisor(const char *const args[])
{
    /* Empty the log here, before fork: if the child did it, the caller could
     * read the last run's log first and take its dead pids for this run's. */
    int trunc = open(g_log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (trunc < 0 || close(trunc) < 0) {
        perror(g_log);
        exit(2);
    }

    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        exit(2);
    }
    if (pid == 0) {
        int in = open("/dev/null", O_RDWR);
        int err = open(g_log, O_WRONLY | O_APPEND, 0644);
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
            execv(args[0], (char *const *)args);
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

/* SIGKILL one process of `sensor`'s pipeline and check the restart:
 * the kill is logged, the restart delay is `delay_s`, the old pair is gone,
 * a new pair starts. Returns the log offset after the new start. */
static long kill_and_check(const char *sensor, const char *role, pid_t victim, pid_t partner,
                           long delay_s, long from, pid_t *cap, pid_t *sto)
{
    char needle[96];
    int64_t t0 = now_ms();

    CHECK(kill(victim, SIGKILL) == 0);

    snprintf(needle, sizeof needle, "%s: %s pid=%ld killed by signal 9", sensor, role,
             (long)victim);
    long off = wait_line(needle, from, 5000, NULL, 0);
    CHECK(off > 0);
    if (strcmp(role, "capture") == 0) {
        /* Its store is not signalled: it reads the pipe to EOF and stops on
         * its own, so no record capture wrote is dropped. */
        snprintf(needle, sizeof needle, "store[%ld] %s: stop reason=input closed exit=0",
                 (long)partner, sensor);
        CHECK(wait_line(needle, from, 10000, NULL, 0) > 0);
    }
    snprintf(needle, sizeof needle, "%s: restart in %ld s", sensor, delay_s);
    off = wait_line(needle, from, 10000, NULL, 0);
    CHECK(off > 0);
    if (off < 0)
        return from;

    off = wait_started(sensor, off, cap, sto);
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
    /* The supervisor's own heartbeat (tag "main"), not a child's first one. */
    CHECK(wait_line("main: heartbeat uptime_s=0", 0, 5000, NULL, 0) > 0);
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
    CHECK(store_fds_ok(bsto, g_data, "bme280"));
    CHECK(store_fds_ok(msto, g_data, "mlx90614"));

    /* kill -9 the capture: restart in 1 s; again: 2 s; then the store: 4 s. */
    long off = ob > om ? ob : om;
    off = kill_and_check("bme280", "capture", bcap, bsto, 1, off, &bcap, &bsto);
    off = kill_and_check("bme280", "capture", bcap, bsto, 2, off, &bcap, &bsto);
    off = kill_and_check("bme280", "store", bsto, bcap, 4, off, &bcap, &bsto);

    /* The partner was stopped by SIGTERM, not left to fail on its own. */
    read_log();
    CHECK(strstr(g_buf, "bme280: pipeline down; stopping the rest of it") != NULL);
    CHECK(strstr(g_buf, "bme280: restarting (restart #3)") != NULL);

    /* Three restarts later nothing has leaked: the supervisor holds no fd
     * past 0-2, the new capture none, the new store only its own three. */
    sleep_ms(300);
    count_fds(sup, &extra, &pipes);
    CHECK(extra == 0 && pipes == 0);
    count_fds(bcap, &extra, &pipes);
    CHECK(extra == 0);
    CHECK(store_fds_ok(bsto, g_data, "bme280"));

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

/* From the last "<prog>[pid] <sensor>: stop reason=R exit=E records=N" line
 * in g_buf: N, or -1 if there is none. R is copied to `reason`. */
static long stop_records(const char *prog, const char *sensor, char *reason, size_t rn)
{
    char needle[64];
    const char *line = NULL;
    long records = -1;

    snprintf(needle, sizeof needle, "] %s: stop reason=", sensor);
    reason[0] = '\0';
    for (const char *p = g_buf; (p = strstr(p, needle)) != NULL; p++) {
        const char *bol = p;
        while (bol > g_buf && bol[-1] != '\n')
            bol--;
        const char *who = strstr(bol, " ");
        size_t plen = strlen(prog);
        if (who != NULL && strncmp(who + 1, prog, plen) == 0 && who[1 + plen] == '[')
            line = p + strlen(needle);
    }
    if (line == NULL)
        return -1;
    const char *eol = strchr(line, '\n');
    size_t len = eol ? (size_t)(eol - line) : strlen(line);
    const char *x = strstr(line, " exit=");
    if (x != NULL && (size_t)(x - line) < len)
        snprintf(reason, rn, "%.*s", (int)(x - line), line);
    const char *r = strstr(line, " records=");
    if (r != NULL && (size_t)(r - line) < len)
        records = strtol(r + 9, NULL, 10);
    return records;
}

/* Records on disk for `sensor` in `dir`: every segment's size less its
 * 32-byte header, in 32-byte records. -1 if a size is not whole records. */
static long disk_records(const char *dir, const char *sensor)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t slen = strlen(sensor);
    long total = 0;

    if (d == NULL) {
        perror(dir);
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        struct stat sb;
        if (n < slen + 7 || strncmp(e->d_name, sensor, slen) != 0 || e->d_name[slen] != '.' ||
            strcmp(e->d_name + n - 6, ".mwlog") != 0)
            continue;
        if (fstatat(dirfd(d), e->d_name, &sb, 0) < 0) {
            perror(e->d_name);
            total = -1;
            break;
        }
        if (sb.st_size < 32 || (sb.st_size - 32) % 32 != 0) {
            total = -1;
            break;
        }
        total += (long)((sb.st_size - 32) / 32);
    }
    closedir(d);
    return total;
}

/* A stop loses nothing: at a 1 ms interval, every record capture sent is
 * stored, by store's count and by the bytes on disk. The supervisor stops
 * capture; store reads the pipe to EOF and stops on its own. */
static void test_drain(void)
{
    static const char *const sensors[] = { "bme280", "mlx90614" };

    for (int run = 0; run < 3; run++) {
        char dir[128];
        pid_t c, s;

        snprintf(dir, sizeof dir, "%s/drain%d", g_tmp, run);
        if (mkdir(dir, 0755) < 0) {
            perror(dir);
            failures++;
            return;
        }
        const char *args[] = { g_sup, "--dir", dir, "--fake", "--interval-ms", "1", NULL };
        pid_t sup = spawn_supervisor(args);
        CHECK(wait_started("bme280", 0, &c, &s) > 0);
        CHECK(wait_started("mlx90614", 0, &c, &s) > 0);
        sleep_ms(2000);
        CHECK(kill(sup, SIGTERM) == 0);
        CHECK(wait_exit(sup, 15000) == 0);
        read_log();

        for (size_t i = 0; i < 2; i++) {
            char creason[32], sreason[32];
            long sent = stop_records("capture", sensors[i], creason, sizeof creason);
            long stored = stop_records("store", sensors[i], sreason, sizeof sreason);
            long disk = disk_records(dir, sensors[i]);

            if (sent <= 0 || stored != sent || disk != sent || strcmp(sreason, "input closed"))
                fprintf(stderr, "drain run %d %s: sent=%ld (%s) stored=%ld (%s) on disk=%ld\n",
                        run, sensors[i], sent, creason, stored, sreason, disk);
            CHECK(sent > 0);
            CHECK(stored == sent);
            CHECK(disk == sent);
            CHECK(strcmp(creason, "signal") == 0);
            CHECK(strcmp(sreason, "input closed") == 0); /* EOF, not a signal */
        }
        rm_dir(dir);
    }
}

static void dump_log_if(int failures_before)
{
    if (failures > failures_before) {
        read_log();
        fprintf(stderr, "---- supervisor log ----\n%s", g_buf);
    }
}

/* The mlx90614 pipeline has its own backoff and the bme280 one never
 * notices it restart. bme280 is put into a longer backoff first, so a 1 s
 * mlx90614 restart shows the two backoffs are separate. */
static void test_mlx_restart(void)
{
    const char *args[] = { g_sup, "--dir", g_data, "--fake", "--interval-ms", "50", NULL };
    pid_t sup, bcap, bsto, mcap, msto;
    int f0 = failures;

    sup = spawn_supervisor(args);
    long ob = wait_started("bme280", 0, &bcap, &bsto);
    long om = wait_started("mlx90614", 0, &mcap, &msto);
    CHECK(ob > 0 && om > 0);
    if (ob < 0 || om < 0)
        goto stop;

    long off = ob > om ? ob : om;
    off = kill_and_check("bme280", "capture", bcap, bsto, 1, off, &bcap, &bsto);
    off = kill_and_check("bme280", "capture", bcap, bsto, 2, off, &bcap, &bsto);
    pid_t keep_cap = bcap, keep_sto = bsto;

    off = kill_and_check("mlx90614", "capture", mcap, msto, 1, off, &mcap, &msto);
    off = kill_and_check("mlx90614", "store", msto, mcap, 2, off, &mcap, &msto);

    read_log();
    CHECK(bcap == keep_cap && bsto == keep_sto && alive(bcap) && alive(bsto));
    CHECK(strstr(g_buf, "bme280: restarting (restart #3)") == NULL);

stop:
    CHECK(kill(sup, SIGTERM) == 0);
    CHECK(wait_exit(sup, 15000) == 0);
    CHECK(!alive(bcap) && !alive(bsto) && !alive(mcap) && !alive(msto));
    read_log();
    CHECK(strstr(g_buf, "restarts bme280=2 mlx90614=2") != NULL);
    dump_log_if(f0);
}

/* A process that does not stop is escalated after each 5 s grace. A
 * stopped process (SIGSTOP) stands in for a hung one: SIGTERM stays
 * pending, only SIGKILL ends it. */
static void test_escalation(void)
{
    const char *args[] = { g_sup, "--dir", g_data, "--fake", "--interval-ms", "50", NULL };
    pid_t sup, bcap, bsto, mcap, msto, old;
    char needle[128];
    int f0 = failures;

    sup = spawn_supervisor(args);
    long off = wait_started("bme280", 0, &bcap, &bsto);
    CHECK(wait_started("mlx90614", 0, &mcap, &msto) > 0);
    CHECK(off > 0);
    if (off < 0)
        goto stop;
    sleep_ms(300);

    /* A hung capture whose store dies: SIGKILL 5 s after its SIGTERM. */
    CHECK(kill(bcap, SIGSTOP) == 0);
    int64_t t0 = now_ms();
    CHECK(kill(bsto, SIGKILL) == 0);
    off = wait_line("bme280: capture still running 5000 ms after SIGTERM; sending SIGKILL", off,
                    10000, NULL, 0);
    int64_t took = now_ms() - t0;
    CHECK(off > 0);
    CHECK(took >= 4900 && took < 7000);
    snprintf(needle, sizeof needle, "bme280: capture pid=%ld killed by signal 9", (long)bcap);
    CHECK(wait_line(needle, off > 0 ? off : 0, 5000, NULL, 0) > 0);
    old = bcap;
    off = wait_started("bme280", off > 0 ? off : 0, &bcap, &bsto);
    CHECK(off > 0);
    CHECK(!alive(old));
    if (off < 0)
        goto stop;
    sleep_ms(300);

    /* A hung store whose capture dies: SIGTERM at 5 s, SIGKILL at 10 s. */
    CHECK(kill(bsto, SIGSTOP) == 0);
    t0 = now_ms();
    CHECK(kill(bcap, SIGKILL) == 0);
    off = wait_line("bme280: store still running 5000 ms after capture was stopped; "
                    "sending SIGTERM", off, 10000, NULL, 0);
    took = now_ms() - t0;
    CHECK(off > 0);
    CHECK(took >= 4900 && took < 7000);
    off = wait_line("bme280: store still running 5000 ms after SIGTERM; sending SIGKILL",
                    off > 0 ? off : 0, 10000, NULL, 0);
    took = now_ms() - t0;
    CHECK(off > 0);
    CHECK(took >= 9900 && took < 12000);
    snprintf(needle, sizeof needle, "bme280: store pid=%ld killed by signal 9", (long)bsto);
    CHECK(wait_line(needle, off > 0 ? off : 0, 5000, NULL, 0) > 0);
    old = bsto;
    off = wait_started("bme280", off > 0 ? off : 0, &bcap, &bsto);
    CHECK(off > 0);
    CHECK(!alive(old));

    CHECK(alive(mcap) && alive(msto)); /* the other pipeline never noticed */

stop:
    CHECK(kill(sup, SIGTERM) == 0);
    CHECK(wait_exit(sup, 15000) == 0);
    CHECK(!alive(bcap) && !alive(bsto) && !alive(mcap) && !alive(msto));
    dump_log_if(f0);
}

/* SIGINT (Ctrl-C) is a clean stop, like SIGTERM: exit 0, no child left. */
static void test_sigint(void)
{
    const char *args[] = { g_sup, "--dir", g_data, "--fake", "--interval-ms", "50", NULL };
    pid_t sup, bcap, bsto, mcap, msto;
    int f0 = failures;

    sup = spawn_supervisor(args);
    CHECK(wait_started("bme280", 0, &bcap, &bsto) > 0);
    CHECK(wait_started("mlx90614", 0, &mcap, &msto) > 0);
    CHECK(kill(sup, SIGINT) == 0);
    CHECK(wait_exit(sup, 15000) == 0);
    CHECK(!alive(bcap) && !alive(bsto) && !alive(mcap) && !alive(msto));
    read_log();
    CHECK(strstr(g_buf, "stop requested by Interrupt") != NULL);
    CHECK(strstr(g_buf, "stop reason=signal exit=0") != NULL);
    dump_log_if(f0);
}

/* A SIGKILLed supervisor leaves no child running (PR_SET_PDEATHSIG), and
 * a new supervisor on the same dir starts at once, with no lock refused.
 * The test is made a subreaper so orphans come back to it and are reaped
 * here: a zombie would otherwise still answer kill(pid, 0). */
static void test_no_orphans(void)
{
    const char *args[] = { g_sup, "--dir", g_data, "--fake", "--interval-ms", "50", NULL };
    pid_t sup, kids[4];
    int f0 = failures;

    if (prctl(PR_SET_CHILD_SUBREAPER, 1) < 0) {
        perror("prctl(PR_SET_CHILD_SUBREAPER)");
        failures++;
        return;
    }
    sup = spawn_supervisor(args);
    CHECK(wait_started("bme280", 0, &kids[0], &kids[1]) > 0);
    CHECK(wait_started("mlx90614", 0, &kids[2], &kids[3]) > 0);
    sleep_ms(300);

    CHECK(kill(sup, SIGKILL) == 0);
    CHECK(wait_exit(sup, 5000) == -2);
    int64_t end = now_ms() + 2000;
    for (int i = 0; i < 4; i++) {
        int st, reaped = 0;
        while (!reaped && now_ms() < end) {
            pid_t r = waitpid(kids[i], &st, WNOHANG);
            if (r == kids[i])
                reaped = 1;
            else
                sleep_ms(20);
        }
        if (!reaped) {
            fprintf(stderr, "orphan pid=%ld still running 2 s after the supervisor died\n",
                    (long)kids[i]);
            kill(kids[i], SIGKILL);
            waitpid(kids[i], &st, 0);
        }
        CHECK(reaped);
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 0) < 0) {
        perror("prctl(PR_SET_CHILD_SUBREAPER, 0)");
        failures++;
    }

    pid_t c, s;
    sup = spawn_supervisor(args);
    CHECK(wait_started("bme280", 0, &c, &s) > 0);
    CHECK(wait_started("mlx90614", 0, &c, &s) > 0);
    sleep_ms(1000);
    read_log();
    CHECK(strstr(g_buf, "exited code=5") == NULL); /* store: log refused (lock held) */
    CHECK(strstr(g_buf, "restart in") == NULL);
    CHECK(kill(sup, SIGTERM) == 0);
    CHECK(wait_exit(sup, 15000) == 0);
    dump_log_if(f0);
}

static int copy_file(const char *from, const char *to)
{
    char buf[1 << 15];
    int in = open(from, O_RDONLY | O_CLOEXEC), out = -1, rc = -1;

    if (in < 0) {
        perror(from);
        goto out;
    }
    out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    if (out < 0) {
        perror(to);
        goto out;
    }
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            perror(from);
            goto out;
        }
        if (r == 0)
            break;
        for (ssize_t off = 0; off < r;) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0 && errno == EINTR)
                continue;
            if (w < 0) {
                perror(to);
                goto out;
            }
            off += w;
        }
    }
    rc = 0;
out:
    if (in >= 0)
        close(in);
    if (out >= 0 && close(out) < 0) {
        perror(to);
        rc = -1;
    }
    return rc;
}

/* capture and store must sit beside the supervisor; if either is missing
 * it refuses to start, exit 4, naming the missing file. The supervisor is
 * copied, not linked: /proc/self/exe resolves a link to its target. */
static void test_missing_binaries(void)
{
    char bin[128], sup[160], cap[160], from[300], needle[200];
    int f0 = failures;

    snprintf(bin, sizeof bin, "%s/bin", g_tmp);
    snprintf(sup, sizeof sup, "%s/supervisor", bin);
    snprintf(cap, sizeof cap, "%s/capture", bin);
    if (mkdir(bin, 0755) < 0 || copy_file(g_sup, sup) < 0) {
        perror(bin);
        failures++;
        return;
    }
    const char *args[] = { sup, "--dir", g_data, "--fake", NULL };

    CHECK(wait_exit(spawn_supervisor(args), 10000) == 4);
    read_log();
    snprintf(needle, sizeof needle, "setup failed: %s:", cap);
    CHECK(strstr(g_buf, needle) != NULL);

    snprintf(from, sizeof from, "%s/capture", g_build);
    CHECK(copy_file(from, cap) == 0);
    CHECK(wait_exit(spawn_supervisor(args), 10000) == 4);
    read_log();
    snprintf(needle, sizeof needle, "setup failed: %s/store:", bin);
    CHECK(strstr(g_buf, needle) != NULL);
    CHECK(strstr(g_buf, "started capture") == NULL);

    dump_log_if(f0);
    rm_dir(bin);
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
    g_build = argv[1];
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
    test_drain();
    test_mlx_restart();
    test_escalation();
    test_sigint();
    test_no_orphans();
    test_missing_binaries();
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
