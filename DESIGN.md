# moldwatch: design document (M2)

Ricky Pena, Luke Sellers. Revision 1, Oct 28 2026.

Co-authored with Claude (Anthropic), which drafted this document from our
repository; we edited it and are responsible for every claim in it.

moldwatch sits on a bathroom shelf and records how long the ceiling corner
stays damp enough for mold, so a renter can show whether the exhaust fan
works. See PROBLEM.md for the user. This document covers what we built for
M3, what is still planned, and why.

## 1. Architecture

```
  BME280 (I2C 0x76)            MLX90614 (I2C 0x5A)
  air temp + humidity          ceiling surface temp (infrared)
        |  1 read / 10 s              |  1 read / 10 s
        v                             v
  +--------------------+     +----------------------+
  | capture            |     | capture              |   one process per sensor
  | --sensor bme280    |     | --sensor mlx90614    |   (src/capture)
  +--------------------+     +----------------------+
        | pipe: 32-byte records       | pipe: 32-byte records
        | 0.1 records/s = 3.2 B/s     | 0.1 records/s = 3.2 B/s
        v                             v
  +--------------------+     +----------------------+
  | store              |     | store                |   one process per sensor
  | --sensor bme280    |     | --sensor mlx90614    |   (src/store), mechanism D
  +--------------------+     +----------------------+
        | write + fdatasync per record (0.1/s each)
        v
  /var/lib/moldwatch/   bme280.000001.mwlog ...  mlx90614.000001.mwlog ...
        |
        v   (planned) analysis: dew point, surface RH, wet hours,
            shower events, drying time  -> CLI query interface

  supervisor (src/supervisor): runs both capture|store pipelines, restarts
            a pipeline that exits, backoff 1 s to 30 s. Mechanism E.
            Every process logs a heartbeat every 60 s.
```

- Everything is user space on Raspberry Pi OS. The kernel's I2C driver
  (`/dev/i2c-1`) is the only kernel component; capture reads it with
  combined `I2C_RDWR` transactions, because the MLX90614 needs a repeated
  start between the register write and the read.
- Both sensors share one I2C bus at different addresses.
- The records are the interface between halves: `include/record.h`, fixed at
  32 bytes (magic, sensor, flags, seq, timestamp, two scaled-integer readings,
  CRC). Readings are whole numbers in hundredths (21.50 C is stored as 2150),
  so nothing on disk is a float.
- Logs (startup, heartbeat, faults, shutdown) go to stderr with ISO-8601 UTC
  timestamps, PID and sensor name. The supervisor and its four children share
  one stderr, so each line is written with a single `write()` of at most 1024
  bytes (a longer message is cut and marked `...[truncated]`). On a pipe that
  is atomic (under PIPE_BUF), so lines never split. Under systemd, stderr is a
  stream socket to journald, where one write per line is the best we can do
  but is not a POSIX guarantee. Not measured on the Pi.

## 2. Mechanism mapping

**D, a crash-consistent append-only log (implemented: `src/store`).**
Weeks of wetness history are the product: a single week tells the renter
nothing, and the argument with the landlord is about the trend. The device
lives on a bathroom outlet, where people unplug things and GFCI outlets trip.
So the log has to survive a power cut mid-write without losing what it
already had.
- Each record is written with `O_APPEND` and then `fdatasync`ed before the
  next one is accepted. At one record per 10 s per sensor this costs almost
  nothing, and it means a power cut can lose at most the record in flight.
- Every record and every segment header carries a CRC-32. On startup, store
  checks the newest segment: a partial record at the end (a torn write) is
  cut off and logged; corruption in the middle is never "repaired" but the
  segment is renamed `.corrupt-N` with every byte kept, and a new segment
  starts.
- New segments are created as a `.tmp` file, synced, renamed, and the
  directory is synced, so a half-created segment can never be mistaken for
  a real one.

**E, multi-process with a supervisor (built, except hang detection).** A sensor wire falling
off a damp wall is the likeliest real failure, and a monitor that silently
stops is worse than none, because the renter believes it is still recording.
- Built: each sensor and each store is its own process; capture keeps running
  and logs `LOST` / `RECOVERED` when its sensor disappears; every process has
  documented exit codes and opens its files close-on-exec; capture ignores
  SIGPIPE, so a dead store becomes a logged exit instead of a silent death;
  and every process emits a heartbeat with uptime, RSS and counts.
- Built: the supervisor (`src/supervisor`, run by `deploy/moldwatch.service`).
  Each sensor's capture | store pair is one unit: when either process exits,
  the other is stopped and the pair restarts after a backoff of 1 s, doubling
  to 30 s, back to 1 s after a 60 s run. One pipeline never touches the other.
- A stop drains, it does not cut: the supervisor sends SIGTERM to capture
  only; store reads the pipe to EOF and exits 0, so every record capture
  wrote is stored. 5 s later a capture still running gets SIGKILL and a store
  still running gets SIGTERM; 5 s after that, a store still running gets
  SIGKILL. Children get `PR_SET_PDEATHSIG`, so a SIGKILLed supervisor leaves
  no process behind holding a store lock.
- Known gap: a signal sent to store directly can drop records still unread in
  the pipe, because store stops on a signal without draining. That happens on
  Ctrl-C in a terminal (SIGINT goes to the whole process group) and when the
  supervisor is SIGKILLed (store gets SIGTERM by PDEATHSIG). The normal stop
  path (systemd stopping the supervisor) does not signal store.
- **Not built: hang detection.** The supervisor only notices a process that
  exits. A process that hangs (for example, stuck in an I2C read) is not
  detected, and the pipeline keeps reporting `up` while nothing is recorded.
  Planned fix: the supervisor checks that each sensor's newest segment file
  keeps growing, and restarts a pipeline whose segment has not grown for
  longer than a few sample intervals. A lost sensor still writes READ_ERR
  records, so it is not mistaken for a hang. A process stuck in the kernel
  (state D) cannot be killed even by SIGKILL; no supervisor can fix that.

## 3. Failure modes

| Component | Failure | How we detect it | What the system does | What the log shows |
|---|---|---|---|---|
| BME280 / MLX90614 | Unplugged or loose wire | Read fails (I2C error) | Keeps sampling; writes a record flagged READ_ERR; tries to re-initialize the sensor before each read | `sensor LOST at #N`, then `sensor RECOVERED at #M`; heartbeat shows `sensor=DEGRADED` meanwhile |
| BME280 | A BMP280 was sold as a BME280 (no humidity) | Chip ID register reads 0x58, not 0x60 | Refuses to start, exit 2 | `chip ID 0x58 ... (this is a BMP280: no humidity sensor)` |
| I2C bus | `/dev/i2c-1` missing (I2C not enabled) | `open` fails | Exit 2 | `cannot open /dev/i2c-1: ...` |
| capture | Crashes or is killed | Supervisor reaps it | Store drains the pipe to EOF and exits 0; the pair restarts after the backoff | supervisor: `<sensor>: capture pid=N killed by signal 9`, `restart in N s`; store: `stop reason=input closed` |
| store | Killed mid-run | Supervisor reaps store | Supervisor stops capture (SIGTERM, exit 0; exit 3 instead if capture's write hit EPIPE first); records already synced are safe; the pair restarts after the backoff | supervisor: `<sensor>: store pid=N killed by signal 9`, `restart in N s`; capture: `stop reason=signal exit=0` or `output failed: Broken pipe ... exit=3` |
| capture / store | Process hangs (alive, recording nothing) | Not detected (hang detection is not built; planned: segment-growth check) | Nothing: the pipeline still shows `up` | nothing; the segment file stops growing |
| store / power | Power cut mid-write | On restart, partial record at the end of the newest segment | Cut off the torn tail, keep every complete record | `removed a torn tail of N bytes; M records kept` |
| store / SD card | Corruption in the middle of a segment | CRC mismatch before the tail | Rename the segment `.corrupt-N`, keep every byte, start a new segment | `QUARANTINED ... bad record at offset ...` |
| store | Two stores started for the same sensor | `flock` on `<sensor>.lock` fails | Second one refuses, exit 5 | refusal line naming the lock |
| store | Disk full or write error | `write`/`fdatasync` fails | Roll back to the last good size, exit 3 | the failing syscall and errno |
| any process | Memory leak over days | RSS in the hourly-or-faster heartbeat | (soak) we fix it before M4 | `heartbeat ... rss_kb=` trend |

Faults we will inject during the soak and on demo day: pull a sensor wire for
10 minutes, `kill -9` each process, and pull the Pi's power while it writes.

## 4. Storage and data

- **What:** every sample from both sensors, including failed reads (flagged
  READ_ERR) so gaps are visible to the analysis.
- **Rate:** one 32-byte record every 10 s per sensor by default
  (`--interval-ms`), so 8,640 records = 276 KB per sensor per day, about
  550 KB a day for both, about 200 MB a year.
- **Format:** per-sensor segment files `<sensor>.<counter>.mwlog`. Each has a
  32-byte header (magic, version, sensor, record size, counter, boot id,
  CRC), followed by 32-byte records. A segment never spans a reboot and holds
  at most 8,640 records (one day), then the next counter starts.
- **Retention:** keep everything. At about 200 MB a year a 32 GB card holds
  over a century, so deletion is not worth the risk. (We will revisit only
  if the analysis needs a summary table.)
- **Power cut mid-write:** described in section 2. The worst case is losing
  the one record in flight; everything before it is on disk, because each
  record is synced before the next one is accepted.
- **SD wear:** syncing every record means about 17,000 small writes a day per
  sensor. We chose correctness over wear; the evaluation will measure the
  sync time (`append_max_ms` in the store heartbeat) and we will reconsider
  batching only if the numbers say we should.

## 5. Constraints and substitutions

- **Ceiling sensor:** we wanted a narrow-field MLX90614 (DCC 35° or DCI 5°)
  so the reading covers only the cold corner. They cost several times more,
  so we use the common BAA version with a 90° field of view. Cost: the
  reading averages a wider patch of ceiling and walls, so the corner reads
  warmer than it is and our surface humidity is an underestimate. Mitigation:
  mount the device closer to the corner and check the MLX90614 against a
  contact thermometer held on the ceiling.
- **Our Raspberry Pi broke on Oct 25,** and we are replacing it. Cost: the
  BME280 and MLX90614 readouts could not be tested on hardware, and our M3
  demo runs the real pipeline on synthetic data, labeled SYNTHETIC in every
  record and log line.
- **No ground truth for mold.** We cannot watch mold grow in a semester, so
  the claim is narrowed to "measures mold-risk conditions and how well the
  room dries after a shower". Ground truth comes from deliberate showers with
  the fan on and off, and a one-week paper log of real showers.
- **Networking:** the campus network will not admit the Pi, so development
  uses a phone hotspot. The product itself needs no network.
- **Synthetic and replayed data** are always flagged (`REC_SYNTHETIC`) and
  labeled in logs, the report and any demo. The soak and the live demo will
  run on live sensors only.

## 6. Evaluation plan

Targets are our first commitments; we will report the measured numbers
against them either way.

| Measurement | Method | Target |
|---|---|---|
| Sample-to-disk latency | Record timestamp vs. the time `fdatasync` returns (needs a per-record timing log in store, to add); idle and under `stress-ng` CPU load | Report the distribution; p99 under 100 ms idle, under 500 ms loaded |
| Sync cost on the SD card | `append_max_ms` from store heartbeats over the soak | Report distribution; no sync over 1 s |
| Crash consistency | 20 power pulls while writing, then count records vs. what capture logged | 0 lost synced records; every torn tail removed |
| Fault recovery | Pull a sensor wire for 10 min (soak and demo) | `LOST` within 1 sample, `RECOVERED` within 1 sample of reconnecting |
| Resource footprint | RSS per process from the heartbeats over the 48 h soak; CPU per process with `pidstat` | Flat RSS (growth under 1 MB); CPU under 2% per process |
| Domain metric | Shower detector vs. a one-week paper log of real showers | Report true and false positive rates |
| Mechanism E | `kill -9` each process; time until its heartbeat returns | First restart within 5 s; repeated crashes within 60 s back off 1 s, 2 s, 4 s ... up to 30 s |

## 7. Ownership map

| Area | Owner | Files |
|---|---|---|
| Capture: sensor readers, sampling loop, I2C, fake data, logging | Ricky | `src/capture/`, `tests/test_record.c` |
| Record format (the contract) | Ricky and Luke | `include/record.h` |
| Storage (mechanism D) | Luke | `src/store/`, `tests/test_store_*`, `tests/test_stored.c`, `docs/store-plan.md` |
| Analysis: dew point, surface RH, wet hours, showers | Luke | `src/analysis/` (planned) |
| Supervisor (mechanism E) | Ricky | `src/supervisor/`, `tests/test_supervisor.c`, `deploy/` |
| Query interface | Ricky and Luke | `src/ui/` (planned) |
| Hardware and wiring | Ricky | `docs/` |

Ownership means first author and first to answer at the defense. Both of us
review the other's changes before they merge.

## 8. AI-use plan

- **We use Claude for:** planning before code (Luke's `docs/store-plan.md`
  came out of a planning session), drafting and reviewing code and tests,
  diagnosing hardware problems, and drafting documents we then
  correct.
- **We do not use it in the product.** No code under `src/` makes a network
  call or calls any model; `grep -rn "socket\|connect(" src/` finds nothing.
  The analysis (dew point, wet hours, shower detection) will be our own
  code.
- **Keeping it visible:** commits made with Claude's help carry a
  `Co-Authored-By: Claude` line, and Ricky's capture commits link the
  session they came from. Each of us keeps a PROMPTLOG of episodes where we
  rejected or corrected what the agent proposed.
- **What we must be able to defend:** every line in our own area, and the
  design reasons in this document, without the agent.
