"""soakcheck -- check a moldwatch soak log.

    python3 -I tools/soakcheck.py LOG

LOG is the supervisor's stderr (with its children's), or the journal:
    journalctl -u moldwatch -o cat > soak.log

Four checks, each reported PASS or FAIL with the evidence:
  start      the supervisor's start line (its mode, live or SYNTHETIC, is
             printed at the top) and a start line from capture and store
             for both sensors.
  heartbeats every hour of the log has a heartbeat, with rss_kb and a count,
             from the supervisor and each capture and store; a process's
             first heartbeat comes within 60 s of its start, then at most
             MAX_GAP_S apart; rss_kb grows under 1 MB within a process;
             records never go down within a process.
  fault      at least one fault was detected and recovered (sensor LOST then
             RECOVERED, or pipeline down then started again), and none was
             left unrecovered.
  stop       the run ended in an orderly stop: stop requested, every
             child's stop line exit=0, no SIGKILL during the stop, each
             store stored every record its capture sent, supervisor exit=0.

Lines starting with '#' are labels (e.g. SYNTHETIC) and are echoed in the
report. Lines not in our format (systemd's own) are counted and ignored.
Exit: 0 all checks pass, 1 a check failed, 2 the log could not be read.

This is dev tooling. It reads a log; nothing in the product depends on it.
"""
import re
import sys
from datetime import datetime, timezone

MAX_GAP_S = 70          # heartbeats are every 60 s
FIRST_HB_S = 60         # CLAUDE.md: heartbeat within 60 s of start
MAX_RSS_GROWTH_KB = 1024  # DESIGN.md section 6: growth under 1 MB
SENSORS = ("bme280", "mlx90614")

LINE = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3})Z (\w+)\[(\d+)\] (\S+): (.*)$")


def parse_time(s):
    return datetime.strptime(s, "%Y-%m-%dT%H:%M:%S.%f").replace(tzinfo=timezone.utc).timestamp()


def field(msg, name):
    m = re.search(r"(?:^| )" + name + r"=(-?\d+)", msg)
    return int(m.group(1)) if m else None


class Check:
    def __init__(self, name):
        self.name = name
        self.problems = []
        self.notes = []

    def fail(self, text):
        self.problems.append(text)

    def note(self, text):
        self.notes.append(text)

    def report(self, out):
        out.append("%s %s" % ("FAIL" if self.problems else "PASS", self.name))
        for p in self.problems[:20]:
            out.append("    - " + p)
        if len(self.problems) > 20:
            out.append("    - ... %d more" % (len(self.problems) - 20))
        for n in self.notes:
            out.append("      " + n)


def read(path):
    labels, recs, foreign = [], [], 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for no, raw in enumerate(f, 1):
            line = raw.rstrip("\n")
            if line.startswith("#"):
                labels.append(line)
                continue
            m = LINE.match(line)
            if not m:
                if line.strip():
                    foreign += 1
                continue
            when, prog, pid, tag, msg = m.groups()
            recs.append({"no": no, "t": parse_time(when), "prog": prog, "pid": int(pid),
                         "tag": tag, "msg": msg})
    return labels, recs, foreign


def check_start(recs):
    c = Check("start")
    sup = [r for r in recs if r["prog"] == "supervisor" and r["msg"].startswith("start dir=")]
    mode = None
    if not sup:
        c.fail("no supervisor start line")
    else:
        mode = re.search(r"mode=(\S+)", sup[0]["msg"])
        mode = mode.group(1) if mode else None
        c.note("supervisor start at line %d" % sup[0]["no"])
    for s in SENSORS:
        for prog in ("capture", "store"):
            if not any(r["prog"] == prog and r["tag"] == s and r["msg"].startswith("start ")
                       for r in recs):
                c.fail("no %s start line for %s" % (prog, s))
    return c, mode


def check_heartbeats(recs, t0, t1):
    c = Check("heartbeats")
    keys = [("supervisor", "main")] + [(p, s) for s in SENSORS for p in ("capture", "store")]
    for prog, tag in keys:
        name = "%s/%s" % (prog, tag)
        mine = [r for r in recs if r["prog"] == prog and r["tag"] == tag]
        hbs = [r for r in mine if r["msg"].startswith("heartbeat ")]
        if not hbs:
            c.fail("%s: no heartbeat at all" % name)
            continue
        count = "restarts" if prog == "supervisor" else "records"
        for r in hbs:
            if field(r["msg"], "rss_kb") is None or count + "=" not in r["msg"]:
                c.fail("%s line %d: heartbeat without rss_kb or %s" % (name, r["no"], count))

        # Every hour of the log; a last partial hour only if a heartbeat was due in it.
        hour = 0
        while t0 + hour * 3600 < t1:
            lo, hi = t0 + hour * 3600, min(t0 + (hour + 1) * 3600, t1)
            if hi - lo >= MAX_GAP_S and not any(lo <= r["t"] < hi for r in hbs):
                c.fail("%s: no heartbeat in hour %d of the log (%s to %s)"
                       % (name, hour + 1, stamp(lo), stamp(hi)))
            hour += 1

        by_pid = {}
        for r in mine:
            by_pid.setdefault(r["pid"], []).append(r)
        for pid, rs in by_pid.items():
            start = next((r for r in rs if r["msg"].startswith("start ")), None)
            beats = [r for r in rs if r["msg"].startswith("heartbeat ")]
            if not beats:
                continue
            if start and beats[0]["t"] - start["t"] > FIRST_HB_S:
                c.fail("%s pid %d: first heartbeat %.0f s after start (line %d)"
                       % (name, pid, beats[0]["t"] - start["t"], beats[0]["no"]))
            for a, b in zip(beats, beats[1:]):
                if b["t"] - a["t"] > MAX_GAP_S:
                    c.fail("%s pid %d: %.0f s without a heartbeat (lines %d to %d)"
                           % (name, pid, b["t"] - a["t"], a["no"], b["no"]))
                ra, rb = field(a["msg"], "records"), field(b["msg"], "records")
                if ra is not None and rb is not None and rb < ra:
                    c.fail("%s pid %d: records went down %d -> %d (line %d)"
                           % (name, pid, ra, rb, b["no"]))
            rss = [field(r["msg"], "rss_kb") for r in beats if field(r["msg"], "rss_kb") is not None]
            if rss:
                growth = rss[-1] - rss[0]
                if growth >= MAX_RSS_GROWTH_KB:
                    c.fail("%s pid %d: rss grew %d KB (%d -> %d), limit %d"
                           % (name, pid, growth, rss[0], rss[-1], MAX_RSS_GROWTH_KB))
                c.note("%s pid %d: %d heartbeats, rss_kb %d -> %d"
                       % (name, pid, len(beats), rss[0], rss[-1]))
    return c


def check_fault(recs, stop_t):
    c = Check("fault")
    found = 0
    for s in SENSORS:
        lost = [r for r in recs if r["prog"] == "capture" and r["tag"] == s
                and r["msg"].startswith("sensor LOST")]
        for r in lost:
            back = next((x for x in recs if x["prog"] == "capture" and x["tag"] == s
                         and x["pid"] == r["pid"] and x["t"] >= r["t"]
                         and x["msg"].startswith("sensor RECOVERED")), None)
            found += 1
            if back is None:
                c.fail("%s sensor LOST at line %d: no recovery" % (s, r["no"]))
            else:
                c.note("%s sensor LOST line %d, RECOVERED line %d after %.0f s"
                       % (s, r["no"], back["no"], back["t"] - r["t"]))
        down = [r for r in recs if r["prog"] == "supervisor"
                and r["msg"].startswith(s + ": pipeline down")]
        for r in down:
            back = next((x for x in recs if x["prog"] == "supervisor" and x["t"] >= r["t"]
                         and x["msg"].startswith(s + ": started capture")), None)
            found += 1
            if back is None or (stop_t is not None and back["t"] > stop_t):
                c.fail("%s pipeline down at line %d: no recovery before the stop" % (s, r["no"]))
            else:
                c.note("%s pipeline down line %d, started again line %d after %.1f s"
                       % (s, r["no"], back["no"], back["t"] - r["t"]))
    if found == 0:
        c.fail("no injected fault in the log (expected sensor LOST or pipeline down)")
    return c


def check_stop(recs):
    c = Check("stop")
    req = [r for r in recs if r["prog"] == "supervisor" and r["msg"].startswith("stop requested")]
    if not req:
        c.fail("no 'stop requested' line from the supervisor: the run did not end in a stop")
        return c, None
    t = req[-1]["t"]
    after = [r for r in recs if r["t"] >= t]
    for r in after:
        if "SIGKILL" in r["msg"]:
            c.fail("SIGKILL during the stop (line %d): %s" % (r["no"], r["msg"]))
    for s in SENSORS:
        stops = {}
        for prog in ("capture", "store"):
            st = [r for r in after if r["prog"] == prog and r["tag"] == s
                  and r["msg"].startswith("stop reason=")]
            if not st:
                c.fail("%s %s: no stop line after the stop request" % (s, prog))
                continue
            stops[prog] = st[-1]
            if field(st[-1]["msg"], "exit") != 0:
                c.fail("%s %s: stopped with %s (line %d)" % (s, prog, st[-1]["msg"], st[-1]["no"]))
        if len(stops) == 2:
            sent, kept = field(stops["capture"]["msg"], "records"), field(stops["store"]["msg"], "records")
            if sent != kept:
                c.fail("%s: capture sent %s records, store stored %s (lines %d, %d)"
                       % (s, sent, kept, stops["capture"]["no"], stops["store"]["no"]))
            else:
                c.note("%s: capture sent %d, store stored %d" % (s, sent, kept))
    last = [r for r in recs if r["prog"] == "supervisor" and r["msg"].startswith("stop reason=")]
    if not last or "exit=0" not in last[-1]["msg"]:
        c.fail("no 'stop reason=... exit=0' line from the supervisor")
    return c, t


def stamp(t):
    return datetime.fromtimestamp(t, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def main(argv):
    if len(argv) != 2:
        print("usage: soakcheck.py LOG", file=sys.stderr)
        return 2
    try:
        labels, recs, foreign = read(argv[1])
    except OSError as e:
        print("soakcheck: %s" % e, file=sys.stderr)
        return 2
    out = ["soakcheck: %s" % argv[1]]
    out += labels
    if not recs:
        out.append("FAIL: no moldwatch log lines")
        print("\n".join(out))
        return 1
    t0, t1 = recs[0]["t"], recs[-1]["t"]

    start, mode = check_start(recs)
    out.append("mode: %s" % (mode or "UNKNOWN (no supervisor start line)"))
    out.append("span: %s to %s, %.2f h, %d lines (%d not ours, ignored)"
               % (stamp(t0), stamp(t1), (t1 - t0) / 3600, len(recs), foreign))
    stop, stop_t = check_stop(recs)
    checks = [start, check_heartbeats(recs, t0, t1), check_fault(recs, stop_t), stop]
    for c in checks:
        c.report(out)
    ok = not any(c.problems for c in checks)
    out.append("RESULT: %s" % ("PASS" if ok else "FAIL"))
    print("\n".join(out))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
