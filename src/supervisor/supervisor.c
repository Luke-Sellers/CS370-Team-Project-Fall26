/* supervisor -- run one capture | store pipeline per sensor.
 *
 *   supervisor --dir DIR [--interval-ms N] [--fake]
 *
 * For each sensor S it runs
 *   capture --sensor S --binary [--interval-ms N] [--fake] | store --sensor S --dir DIR
 * with capture and store found next to this executable.
 *
 * A pipeline is one unit: when either process exits, the other is stopped
 * and both are reaped. Stopping drains, it does not cut: only capture gets
 * SIGTERM, and store reads the pipe to EOF and exits by itself, so every
 * record capture wrote is stored. 5 s later a capture still running gets
 * SIGKILL and a store still running gets SIGTERM; 5 s after that, a store
 * still running gets SIGKILL. Then the pair is started
 * again after a backoff of 1 s doubling to 30 s, back to 1 s once the
 * pipeline has run for 60 s. One pipeline never touches the other. On
 * SIGTERM or SIGINT every child is stopped and the supervisor exits 0.
 *
 * Signals: SIGCHLD, SIGTERM and SIGINT are blocked and taken synchronously
 * with sigtimedwait in the main loop, so no handler ever runs.
 *
 * Exit codes: 0 stopped cleanly by SIGTERM or SIGINT, 1 bad arguments,
 * 4 setup failed.
 */
#define _GNU_SOURCE /* pipe2, prctl */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "log.h"

enum { EXIT_USAGE = 1, EXIT_SETUP = 4 };
enum { EXIT_EXEC = 127 }; /* a child that could not become capture/store */

#define GRACE_MS     5000L  /* each step of a stop: see stop_pipeline */
#define HEARTBEAT_MS 60000L
#define BACKOFF_MIN_S 1L
#define BACKOFF_MAX_S 30L
#define HEALTHY_MS   60000L /* a run this long resets the backoff */

struct opts {
    const char *dir;
    const char *interval_ms; /* validated, passed through as given; NULL = capture's default */
    int fake;
};

struct pipeline {
    const char *sensor;
    pid_t cap, sto;  /* -1 = not running (never signalled once reaped) */
    int stopping;    /* coming down: SIGTERM sent to capture */
    int stage;       /* 0 capture SIGTERMed, 1 capture SIGKILLed and store
                        SIGTERMed, 2 store SIGKILLed: nothing left to send */
    int64_t next_at; /* monotonic ms: take the next stage after this */
    int waiting;     /* both reaped, restart scheduled */
    int64_t restart_at;
    int64_t started_at;
    long backoff_s;  /* delay before the next restart */
    unsigned long restarts;
};

static char g_capture[PATH_MAX];
static char g_store[PATH_MAX];
static pid_t g_self;

static void usage(FILE *f)
{
    fprintf(f, "usage: supervisor --dir DIR [--interval-ms N] [--fake]\n"
               "  runs capture --binary | store for bme280 and mlx90614\n");
}

static int parse_args(int argc, char **argv, struct opts *o)
{
    *o = (struct opts){ 0 };

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (strcmp(arg, "--fake") == 0) {
            o->fake = 1;
        } else if (strcmp(arg, "--dir") == 0 && val) {
            o->dir = val;
            i++;
        } else if (strcmp(arg, "--interval-ms") == 0 && val) {
            /* Same rule as capture, checked here so a typo fails once
             * instead of making capture exit 1 on every restart. */
            char *end;
            errno = 0;
            long v = strtol(val, &end, 10);
            if (errno != 0 || end == val || *end != '\0' || v < 1)
                return -1;
            o->interval_ms = val;
            i++;
        } else {
            return -1;
        }
    }
    return o->dir ? 0 : -1;
}

static int64_t now_ms(void)
{
    static int64_t last;
    struct timespec t;

    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) {
        log_msg("clock_gettime: %s; reusing the last time", strerror(errno));
        return last;
    }
    last = (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
    return last;
}

/* fds 0-2 must be open, or pipe2 could hand out fd 0/1 and dup2 onto
 * itself would leave it close-on-exec. */
static int fix_std_fds(void)
{
    for (int fd = 0; fd <= 2; fd++) {
        if (fcntl(fd, F_GETFD) >= 0)
            continue;
        if (errno != EBADF) {
            log_msg("setup failed: fcntl(%d): %s", fd, strerror(errno));
            return -1;
        }
        int n = open("/dev/null", O_RDWR);
        if (n < 0) {
            log_msg("setup failed: open /dev/null: %s", strerror(errno));
            return -1;
        }
        if (n != fd) { /* lowest free fd should be this one */
            log_msg("setup failed: /dev/null opened as fd %d, wanted %d", n, fd);
            close(n);
            return -1;
        }
    }
    return 0;
}

/* capture and store live in the same directory as this executable. */
static int find_binaries(void)
{
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self);
    char *slash;

    if (n < 0) {
        log_msg("setup failed: readlink /proc/self/exe: %s", strerror(errno));
        return -1;
    }
    if ((size_t)n >= sizeof self) {
        log_msg("setup failed: own path is too long");
        return -1;
    }
    self[n] = '\0';
    slash = strrchr(self, '/');
    if (slash == NULL) {
        log_msg("setup failed: own path %s has no directory", self);
        return -1;
    }
    *slash = '\0';

    if ((size_t)snprintf(g_capture, sizeof g_capture, "%s/capture", self) >= sizeof g_capture ||
        (size_t)snprintf(g_store, sizeof g_store, "%s/store", self) >= sizeof g_store) {
        log_msg("setup failed: binary path too long under %s", self);
        return -1;
    }
    if (access(g_capture, X_OK) < 0) {
        log_msg("setup failed: %s: %s", g_capture, strerror(errno));
        return -1;
    }
    if (access(g_store, X_OK) < 0) {
        log_msg("setup failed: %s: %s", g_store, strerror(errno));
        return -1;
    }
    return 0;
}

/* Fork a child that puts `fd` on `target` and execs `argv`. In the child
 * the supervisor's blocked mask and ignored SIGPIPE are undone, since both
 * survive exec. Returns the pid, or -1 if fork failed. */
static pid_t spawn(char *const argv[], int fd, int target, const sigset_t *orig)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;

    struct sigaction dfl = { .sa_handler = SIG_DFL };
    sigemptyset(&dfl.sa_mask);
    if (sigaction(SIGPIPE, &dfl, NULL) < 0) {
        log_msg("child %s: sigaction: %s", argv[0], strerror(errno));
        _exit(EXIT_EXEC);
    }
    /* If the supervisor dies, even by SIGKILL, take the child down too so a
     * new supervisor never finds an old store holding the lock. */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0) {
        log_msg("child %s: prctl: %s", argv[0], strerror(errno));
        _exit(EXIT_EXEC);
    }
    if (getppid() != g_self) /* parent died before prctl took effect */
        _exit(EXIT_EXEC);
    if (sigprocmask(SIG_SETMASK, orig, NULL) < 0) {
        log_msg("child %s: sigprocmask: %s", argv[0], strerror(errno));
        _exit(EXIT_EXEC);
    }
    if (dup2(fd, target) < 0) {
        log_msg("child %s: dup2: %s", argv[0], strerror(errno));
        _exit(EXIT_EXEC);
    }
    execv(argv[0], argv);
    log_msg("child: exec %s: %s", argv[0], strerror(errno));
    _exit(EXIT_EXEC);
}

static void send_sig(const struct pipeline *p, const char *role, pid_t pid, int sig)
{
    if (pid <= 0)
        return; /* never kill(0) or kill(-1) */
    if (kill(pid, sig) < 0)
        log_msg("%s %s pid=%ld: kill(%s): %s", p->sensor, role, (long)pid, strsignal(sig),
                strerror(errno));
}

/* Stop by draining: SIGTERM capture only. Its exit closes the pipe, and
 * store reads every record left in it, sees EOF and exits 0. Signalling
 * store now would make it quit with records still unread in the pipe. */
static void stop_pipeline(struct pipeline *p, int64_t now)
{
    if (p->stopping)
        return;
    send_sig(p, "capture", p->cap, SIGTERM);
    p->stopping = 1;
    p->stage = 0;
    p->next_at = now + GRACE_MS;
}

/* A stop's grace ran out with something still running: escalate. */
static void escalate(struct pipeline *p, int64_t now)
{
    if (p->stage == 0) {
        if (p->cap > 0) {
            log_msg("%s: capture still running %ld ms after SIGTERM; sending SIGKILL",
                    p->sensor, GRACE_MS);
            send_sig(p, "capture", p->cap, SIGKILL);
        }
        if (p->sto > 0) {
            log_msg("%s: store still running %ld ms after capture was stopped; sending SIGTERM",
                    p->sensor, GRACE_MS);
            send_sig(p, "store", p->sto, SIGTERM);
        }
        p->stage = 1;
        p->next_at = now + GRACE_MS;
    } else if (p->stage == 1) {
        if (p->sto > 0) {
            log_msg("%s: store still running %ld ms after SIGTERM; sending SIGKILL", p->sensor,
                    GRACE_MS);
            send_sig(p, "store", p->sto, SIGKILL);
        }
        p->stage = 2;
    }
}

static void start_pipeline(struct pipeline *p, const struct opts *o, const sigset_t *orig,
                           int64_t now)
{
    int fds[2];
    char *sargv[] = { g_store, "--sensor", (char *)p->sensor, "--dir", (char *)o->dir, NULL };
    char *cargv[8];
    int n = 0;

    cargv[n++] = g_capture;
    cargv[n++] = "--sensor";
    cargv[n++] = (char *)p->sensor;
    cargv[n++] = "--binary";
    if (o->interval_ms) {
        cargv[n++] = "--interval-ms";
        cargv[n++] = (char *)o->interval_ms;
    }
    if (o->fake)
        cargv[n++] = "--fake";
    cargv[n] = NULL;

    p->cap = p->sto = -1;
    p->stopping = p->stage = p->waiting = 0;
    p->started_at = now;

    if (pipe2(fds, O_CLOEXEC) < 0) {
        log_msg("%s: pipe2: %s; pipeline not started", p->sensor, strerror(errno));
        p->stopping = 1; /* nothing to stop: the loop goes straight to backoff */
        return;
    }
    p->sto = spawn(sargv, fds[0], STDIN_FILENO, orig);
    if (p->sto < 0) {
        log_msg("%s: fork store: %s; pipeline not started", p->sensor, strerror(errno));
        p->sto = -1;
        p->stopping = 1;
        goto out;
    }
    p->cap = spawn(cargv, fds[1], STDOUT_FILENO, orig);
    if (p->cap < 0) {
        log_msg("%s: fork capture: %s; stopping its store", p->sensor, strerror(errno));
        p->cap = -1;
        stop_pipeline(p, now);
        goto out;
    }
    log_msg("%s: started capture pid=%ld store pid=%ld", p->sensor, (long)p->cap, (long)p->sto);

out:
    /* The supervisor must hold neither end, or capture never sees EPIPE
     * and store never sees EOF. */
    if (close(fds[0]) < 0)
        log_msg("%s: close pipe read end: %s", p->sensor, strerror(errno));
    if (close(fds[1]) < 0)
        log_msg("%s: close pipe write end: %s", p->sensor, strerror(errno));
}

static const char *exit_meaning(int is_capture, int code)
{
    switch (code) {
    case 0:
        return "stopped cleanly";
    case 1:
        return "bad arguments";
    case 2:
        return is_capture ? "sensor missing at startup" : "?";
    case 3:
        return is_capture ? "output failed" : "storage write failed";
    case 4:
        return "setup failed";
    case 5:
        return is_capture ? "?" : "log refused";
    case 6:
        return is_capture ? "?" : "bad input";
    case EXIT_EXEC:
        return "could not exec";
    default:
        return "?";
    }
}

/* Reap every child that has exited; a SIGCHLD can stand for several. */
static void reap_all(struct pipeline *ps, size_t nps, int shutting_down, int64_t now)
{
    for (;;) {
        int st;
        pid_t pid = waitpid(-1, &st, WNOHANG);

        if (pid == 0)
            return;
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            if (errno != ECHILD)
                log_msg("waitpid: %s", strerror(errno));
            return;
        }

        struct pipeline *p = NULL;
        int is_capture = 0;
        for (size_t i = 0; i < nps; i++) {
            if (ps[i].cap == pid) {
                p = &ps[i];
                is_capture = 1;
            } else if (ps[i].sto == pid) {
                p = &ps[i];
            }
        }
        if (p == NULL) {
            log_msg("reaped unknown child pid=%ld", (long)pid);
            continue;
        }

        const char *role = is_capture ? "capture" : "store";
        if (WIFEXITED(st))
            log_msg("%s: %s pid=%ld exited code=%d (%s)", p->sensor, role, (long)pid,
                    WEXITSTATUS(st), exit_meaning(is_capture, WEXITSTATUS(st)));
        else if (WIFSIGNALED(st))
            log_msg("%s: %s pid=%ld killed by signal %d (%s)", p->sensor, role, (long)pid,
                    WTERMSIG(st), strsignal(WTERMSIG(st)));
        else
            log_msg("%s: %s pid=%ld ended with status 0x%x", p->sensor, role, (long)pid, st);

        if (is_capture)
            p->cap = -1;
        else
            p->sto = -1;

        if (!p->stopping && !shutting_down) {
            log_msg("%s: pipeline down; stopping the rest of it", p->sensor);
            stop_pipeline(p, now);
        }
    }
}

/* Both processes are reaped: schedule the restart. */
static void enter_backoff(struct pipeline *p, int64_t now)
{
    int64_t ran = now - p->started_at;
    long delay;

    if (ran >= HEALTHY_MS)
        p->backoff_s = BACKOFF_MIN_S;
    delay = p->backoff_s;
    p->backoff_s = p->backoff_s * 2 > BACKOFF_MAX_S ? BACKOFF_MAX_S : p->backoff_s * 2;
    p->stopping = 0;
    p->waiting = 1;
    p->restart_at = now + delay * 1000;
    log_msg("%s: restart in %ld s (ran %lld ms)", p->sensor, delay, (long long)ran);
}

static const char *state_name(const struct pipeline *p)
{
    if (p->waiting)
        return "backoff";
    if (p->stopping)
        return "stopping";
    return (p->cap > 0 && p->sto > 0) ? "up" : "down";
}

static void heartbeat(int64_t start, const struct pipeline *ps, size_t nps)
{
    char buf[256];
    size_t used = 0;

    buf[0] = '\0';
    for (size_t i = 0; i < nps && used < sizeof buf; i++) {
        int w = snprintf(buf + used, sizeof buf - used,
                         " %s=%s(capture=%ld store=%ld restarts=%lu)", ps[i].sensor,
                         state_name(&ps[i]), (long)ps[i].cap, (long)ps[i].sto, ps[i].restarts);
        if (w < 0)
            break;
        used += (size_t)w;
    }
    log_msg("heartbeat uptime_s=%lld rss_kb=%ld%s", (long long)((now_ms() - start) / 1000),
            log_rss_kb(), buf);
}

int main(int argc, char **argv)
{
    struct opts o;
    struct pipeline ps[] = {
        { .sensor = "bme280", .cap = -1, .sto = -1, .backoff_s = BACKOFF_MIN_S },
        { .sensor = "mlx90614", .cap = -1, .sto = -1, .backoff_s = BACKOFF_MIN_S },
    };
    const size_t nps = sizeof ps / sizeof ps[0];
    sigset_t set, orig;
    int shutting_down = 0;
    int64_t start, next_hb;

    if (parse_args(argc, argv, &o) < 0) {
        usage(stderr);
        return EXIT_USAGE;
    }
    log_init("supervisor", "main");
    g_self = getpid();

    if (fix_std_fds() < 0 || find_binaries() < 0)
        return EXIT_SETUP;

    struct sigaction ign = { .sa_handler = SIG_IGN }; /* broken stderr must not kill us */
    sigemptyset(&ign.sa_mask);
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    if (sigaction(SIGPIPE, &ign, NULL) < 0 || sigprocmask(SIG_BLOCK, &set, &orig) < 0) {
        log_msg("setup failed: signals: %s", strerror(errno));
        return EXIT_SETUP;
    }
    struct timespec probe;
    if (clock_gettime(CLOCK_MONOTONIC, &probe) < 0) {
        log_msg("setup failed: clock_gettime: %s", strerror(errno));
        return EXIT_SETUP;
    }

    start = now_ms();
    log_msg("start dir=%s interval_ms=%s mode=%s capture=%s store=%s", o.dir,
            o.interval_ms ? o.interval_ms : "default", o.fake ? "SYNTHETIC" : "live", g_capture,
            g_store);

    for (size_t i = 0; i < nps; i++)
        start_pipeline(&ps[i], &o, &orig, start);

    heartbeat(start, ps, nps); /* first heartbeat right away */
    next_hb = start + HEARTBEAT_MS;

    for (;;) {
        int64_t now = now_ms();
        int64_t wake = next_hb;
        int live = 0;

        for (size_t i = 0; i < nps; i++) {
            live += (ps[i].cap > 0) + (ps[i].sto > 0);
            if (ps[i].stopping && ps[i].stage < 2 && (ps[i].cap > 0 || ps[i].sto > 0) &&
                ps[i].next_at < wake)
                wake = ps[i].next_at;
            if (ps[i].waiting && !shutting_down && ps[i].restart_at < wake)
                wake = ps[i].restart_at;
            if (ps[i].stopping && ps[i].cap < 0 && ps[i].sto < 0 && !shutting_down)
                wake = now; /* a start that failed outright: back off now */
        }
        if (shutting_down && live == 0)
            break;

        int64_t d = wake - now;
        if (d < 0)
            d = 0;
        struct timespec timeout = { .tv_sec = d / 1000, .tv_nsec = (d % 1000) * 1000000L };
        int sig = sigtimedwait(&set, NULL, &timeout);
        if (sig < 0 && errno != EAGAIN && errno != EINTR)
            log_msg("sigtimedwait: %s", strerror(errno));

        now = now_ms();
        if ((sig == SIGTERM || sig == SIGINT) && !shutting_down) {
            shutting_down = 1;
            log_msg("stop requested by %s; stopping every child", strsignal(sig));
            for (size_t i = 0; i < nps; i++) {
                if (ps[i].waiting)
                    log_msg("%s: pending restart cancelled", ps[i].sensor);
                ps[i].waiting = 0;
                ps[i].stopping = 0; /* a pipeline already stopping gets a fresh grace */
                stop_pipeline(&ps[i], now);
            }
        }

        reap_all(ps, nps, shutting_down, now);

        for (size_t i = 0; i < nps; i++) {
            struct pipeline *p = &ps[i];
            if (p->stopping && p->stage < 2 && now >= p->next_at && (p->cap > 0 || p->sto > 0))
                escalate(p, now);
            if (shutting_down)
                continue;
            if (p->stopping && p->cap < 0 && p->sto < 0)
                enter_backoff(p, now);
            if (p->waiting && now >= p->restart_at) {
                p->restarts++;
                log_msg("%s: restarting (restart #%lu)", p->sensor, p->restarts);
                start_pipeline(p, &o, &orig, now);
            }
        }

        if (now >= next_hb) {
            heartbeat(start, ps, nps);
            next_hb += HEARTBEAT_MS;
        }
    }

    log_msg("stop reason=signal exit=0 uptime_s=%lld restarts bme280=%lu mlx90614=%lu",
            (long long)((now_ms() - start) / 1000), ps[0].restarts, ps[1].restarts);
    return 0;
}
