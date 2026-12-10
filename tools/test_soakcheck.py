"""Tests for tools/soakcheck.py, run as a black box: python3 -I test_soakcheck.py BUILD_DIR.

Every log here is SYNTHETIC. The generated fixtures are written in the exact
line formats our binaries print; one real run of the supervisor with --fake
checks that the fixtures have not drifted from those formats. Nothing here
is a measurement from the Pi.
"""
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
CHECKER = os.path.join(HERE, "soakcheck.py")
LABEL = "# SYNTHETIC test fixture, generated; not a measurement"
SENSORS = ("bme280", "mlx90614")


def ts(t):
    """Seconds after a fixed made-up start, in our log's timestamp format."""
    base = 1767225600  # 2026-01-01T00:00:00Z
    whole = int(t)
    ms = int(round((t - whole) * 1000))
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(base + whole)) + ".%03dZ" % ms


class Log:
    def __init__(self):
        self.lines = []  # (t, text)

    def add(self, t, prog, pid, tag, msg):
        self.lines.append((t, "%s %s[%d] %s: %s" % (ts(t), prog, pid, tag, msg)))

    def text(self):
        self.lines.sort(key=lambda x: x[0])
        return LABEL + "\n" + "".join(l + "\n" for _, l in self.lines)


def make_log(hours=3.0, drop=None, rss_growth_kb=0, recover=True, fault=True,
             kill_at_stop=False, lose_at_stop=0, no_start=False):
    """A soak of `hours` at a 10 s interval with two faults: bme280 LOST for
    10 minutes at 1.5 h, and mlx90614's capture killed at 2 h. The keyword
    arguments break it in the ways soakcheck must catch."""
    log = Log()
    end = hours * 3600
    sup = 100
    pids = {"bme280": [101, 102], "mlx90614": [103, 104]}  # store, capture
    starts = {}

    if not no_start:
        log.add(0, "supervisor", sup, "main",
                "start dir=/var/lib/moldwatch interval_ms=default mode=SYNTHETIC "
                "capture=/usr/local/lib/moldwatch/capture store=/usr/local/lib/moldwatch/store")

    def start_pair(t, s):
        sto, cap = pids[s]
        log.add(t, "store", sto, s, "start dir=/var/lib/moldwatch heartbeat_s=60")
        log.add(t, "supervisor", sup, "main",
                "%s: started capture pid=%d store pid=%d" % (s, cap, sto))
        log.add(t + 0.01, "capture", cap, s,
                "start mode=SYNTHETIC interval_ms=10000 heartbeat_s=60 output=binary "
                "(all records flagged REC_SYNTHETIC)")
        starts[cap] = t
        starts[sto] = t

    for s in SENSORS:
        start_pair(0, s)

    kill_t = 2 * 3600 + 5
    restart_t = kill_t + 1.0

    def alive(pid, t):
        if pid in (104,) and fault:
            return t < kill_t
        if pid in (103,) and fault:
            return t < kill_t + 0.01
        if pid in (105, 106):
            return fault and t >= restart_t
        return True

    def heartbeats(prog, pid, tag, rss, fields):
        t = starts.get(pid, 0)
        while t <= end - 1:
            if alive(pid, t) and not (drop and drop[0] == (prog, tag) and drop[1] <= t < drop[2]):
                up = int(t - starts.get(pid, 0))
                grow = int(rss_growth_kb * t / end) if (prog, tag) == ("capture", "bme280") else 0
                log.add(t + 0.02, prog, pid, tag,
                        "heartbeat uptime_s=%d rss_kb=%d %s" % (up, rss + grow, fields(up)))
            t += 60

    def sup_fields(up):
        return ("bme280=up(capture=102 store=101 restarts=0) "
                "mlx90614=up(capture=104 store=103 restarts=%d)" % (1 if up > kill_t else 0))

    t = 0
    while t <= end - 1:
        log.add(t + 0.03, "supervisor", sup, "main",
                "heartbeat uptime_s=%d rss_kb=1200%s" % (t, " " + sup_fields(t)))
        t += 60

    def cap_fields(up):
        return "records=%d read_errors=0 losses=0 recoveries=0 sensor=ok" % (up // 10)

    def sto_fields(up):
        return ("segment=000001 records=%d last_seq=%d append_max_ms=4" % (up // 10, up // 10))

    for s in SENSORS:
        heartbeats("store", pids[s][0], s, 1360, sto_fields)
        heartbeats("capture", pids[s][1], s, 1400, cap_fields)

    # Fault 1: bme280 LOST for 10 minutes.
    lost_t = 1.5 * 3600
    log.add(lost_t, "capture", 102, "bme280", "sensor LOST at #540: Input/output error; "
            "continuing, recording READ_ERR")
    if recover:
        log.add(lost_t + 600, "capture", 102, "bme280",
                "sensor RECOVERED at #600 after 60 failed reads total")

    # Fault 2: mlx90614's capture killed; the pipeline restarts.
    if fault:
        log.add(kill_t, "supervisor", sup, "main",
                "mlx90614: capture pid=104 killed by signal 9 (Killed)")
        log.add(kill_t, "supervisor", sup, "main", "mlx90614: pipeline down; stopping the rest of it")
        log.add(kill_t + 0.005, "store", 103, "mlx90614",
                "stop reason=input closed exit=0 records=720 last_seq=720")
        log.add(kill_t + 0.01, "supervisor", sup, "main",
                "mlx90614: store pid=103 exited code=0 (stopped cleanly)")
        log.add(kill_t + 0.01, "supervisor", sup, "main", "mlx90614: restart in 1 s (ran 7205000 ms)")
        log.add(restart_t, "supervisor", sup, "main", "mlx90614: restarting (restart #1)")
        pids["mlx90614"] = [105, 106]
        start_pair(restart_t, "mlx90614")
        heartbeats("store", 105, "mlx90614", 1360, sto_fields)
        heartbeats("capture", 106, "mlx90614", 1400, cap_fields)

    # Orderly stop.
    stop_t = end
    log.add(stop_t, "supervisor", sup, "main", "stop requested by Terminated; stopping every child")
    if kill_at_stop:
        log.add(stop_t + 5, "supervisor", sup, "main",
                "bme280: capture still running 5000 ms after SIGTERM; sending SIGKILL")
    for s in SENSORS:
        sto, cap = pids[s]
        n = int((stop_t - starts[cap]) // 10)
        log.add(stop_t + 0.01, "capture", cap, s,
                "stop reason=signal exit=0 records=%d read_errors=0 losses=0 recoveries=0" % n)
        log.add(stop_t + 0.02, "store", sto, s, "stop reason=input closed exit=0 records=%d "
                "last_seq=%d" % (n - (lose_at_stop if s == "bme280" else 0), n))
        log.add(stop_t + 0.03, "supervisor", sup, "main",
                "%s: capture pid=%d exited code=0 (stopped cleanly)" % (s, cap))
        log.add(stop_t + 0.03, "supervisor", sup, "main",
                "%s: store pid=%d exited code=0 (stopped cleanly)" % (s, sto))
    log.add(stop_t + 0.05, "supervisor", sup, "main",
            "stop reason=signal exit=0 uptime_s=%d restarts bme280=0 mlx90614=%d"
            % (int(stop_t), 1 if fault else 0))
    return log.text()


def run_checker(text, d, name="soak.txt"):
    path = os.path.join(d, name)
    with open(path, "w") as f:
        f.write(text)
    p = subprocess.run([sys.executable, "-I", CHECKER, path], capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


class Fixtures(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def check(self, text, want_rc, *want):
        rc, out = run_checker(text, self.d)
        self.assertEqual(rc, want_rc, out)
        for w in want:
            self.assertIn(w, out, out)
        return out

    def test_good_soak_passes(self):
        out = self.check(make_log(), 0, "RESULT: PASS", "mode: SYNTHETIC", LABEL,
                         "PASS start", "PASS heartbeats", "PASS fault", "PASS stop")
        self.assertIn("bme280 sensor LOST", out)
        self.assertIn("mlx90614 pipeline down", out)

    def test_missing_hour_of_heartbeats_fails(self):
        self.check(make_log(drop=(("store", "mlx90614"), 3600, 7200)), 1,
                   "FAIL heartbeats", "store/mlx90614", "RESULT: FAIL")

    def test_rss_growth_fails(self):
        self.check(make_log(rss_growth_kb=2048), 1, "FAIL heartbeats", "capture/bme280",
                   "rss", "RESULT: FAIL")

    def test_fault_without_recovery_fails(self):
        self.check(make_log(recover=False), 1, "FAIL fault", "bme280", "no recovery",
                   "RESULT: FAIL")

    def test_no_fault_injected_fails(self):
        text = make_log(fault=False)
        text = "\n".join(l for l in text.split("\n") if "sensor LOST" not in l and
                         "RECOVERED" not in l)
        self.check(text, 1, "FAIL fault", "no injected fault", "RESULT: FAIL")

    def test_sigkill_at_stop_fails(self):
        self.check(make_log(kill_at_stop=True), 1, "FAIL stop", "SIGKILL", "RESULT: FAIL")

    def test_records_lost_at_stop_fail(self):
        self.check(make_log(lose_at_stop=3), 1, "FAIL stop", "bme280", "stored", "RESULT: FAIL")

    def test_no_start_line_fails(self):
        self.check(make_log(no_start=True), 1, "FAIL start", "RESULT: FAIL")

    def test_unreadable_file_is_usage_error(self):
        p = subprocess.run([sys.executable, "-I", CHECKER, os.path.join(self.d, "missing")],
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 2)


class RealFormat(unittest.TestCase):
    """The real supervisor, capture and store, --fake (SYNTHETIC), for 4 s with
    one capture killed: the checker must read their actual output."""

    def test_real_run_passes(self):
        build = os.environ.get("SOAKCHECK_BUILD")
        if not build:
            self.fail("usage: test_soakcheck.py BUILD_DIR (the real-format check needs it)")
        with tempfile.TemporaryDirectory() as d:
            data = os.path.join(d, "data")
            os.mkdir(data)
            logpath = os.path.join(d, "run.txt")
            with open(logpath, "w") as log:
                log.write("# SYNTHETIC: supervisor --fake run by test_soakcheck.py\n")
                log.flush()
                sup = subprocess.Popen([os.path.join(build, "supervisor"), "--dir", data,
                                        "--fake", "--interval-ms", "50"],
                                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                       stderr=log)
                cap = None
                for _ in range(100):
                    time.sleep(0.05)
                    with open(logpath) as f:
                        for line in f:
                            if "bme280: started capture pid=" in line:
                                cap = int(line.split("started capture pid=")[1].split()[0])
                    if cap:
                        break
                self.assertIsNotNone(cap, "supervisor never started bme280")
                time.sleep(1)
                os.kill(cap, signal.SIGKILL)
                time.sleep(3)
                sup.send_signal(signal.SIGTERM)
                self.assertEqual(sup.wait(timeout=20), 0)
            with open(logpath) as f:
                text = f.read()
            rc, out = run_checker(text, d, "copy.txt")
            self.assertEqual(rc, 0, out + "\n---- log ----\n" + text)
            self.assertIn("mode: SYNTHETIC", out)
            self.assertIn("bme280 pipeline down", out)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        os.environ["SOAKCHECK_BUILD"] = sys.argv.pop(1)
    unittest.main(verbosity=1)
