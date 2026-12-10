# PROMPTLOG -- Luke Sellers

Individual log. Written by me, about my own sessions. Due in full at M5
(6-10 annotated episodes), but written as it happens, not reconstructed.
By M5 this must include at least: one revised plan, one rejected diff,
one tool-output debugging loop with real hardware evidence, and one
review of my partner's work.

I did not have access to the hardware throughout this project, my partner was in charge of it. Because of this a tool-output debugging loop with real hardware evidence was difficult for me to do.

## Episode 1 -- <10/26> -- review of initial milestone

**Context.** Review our code from M0/M1 again to make sure we were moving in the right direction for M2/M3.

**What I asked.** I asked claude to go over every file and relate it back to CLAUDE.md and PROBLEM.md as well as identify potential gaps.

**What came back.** There was a line-ending churn from the intital commit that changed every file into a CRLF. There was a typo in .gitignore. And there was an out of data README status. Claude came back with a plan to add * text=auto eol=lf to .gitattributes, run git add --renormalize ., remove the broken .gitignore line, make one commit, and not rewrite d0fb138. 

**My judgment.** I changed the identifier from M1 to M2. I also set my git name and email before doing anything else since it could have confused mine and rickys commits. I accepted not rewriting history.

**Evidence.** The dmesg, i2cdetect, timing capture, or test output that
settled it

**Outcome.** The commit landed.

## Episode 2 -- 10/27 -- Explore session for the storage layer

**Context.** Since I am in charge of src/store I wanted to do an explore session to know exactly what capture sends and what storage has to guarantee.

**What I asked.** In plan mode making no edits I asked claude to read CLAUDE.md, PROBLEM.md, record.h, makefile, and tests and capture.c/log.c. I asked it to report how capture emits records with file and line, what PROBLEM.md says about power loss citing direct quotes, what could be broken in the makefile from my changes, and questions it had about design choices.

**What came back.** A report with line citations and four groups of questions on the file layout, fsync, recovery, and one writer vs many. 

**My judgment.** I checked the citations against the repo and the quotes against PROBLEM.md to make sure they matched which they did. It also said that PROBLEM.md never said how much data we may lose so I had to decide that myself, I chose to go with at most one record per sensor.

**Evidence.** How capture emits records:

- Binary output is opt-in. By default stdout gets readable text lines
  (capture.c:186). Raw 32-byte records come out only with --binary
  (capture.c:7-8, :112).
- Write path: each record is written as the raw struct in host byte order,
  with no header or framing (capture.c:182). stdout is flushed after every
  record (:199).
- seq counts from 1 and starts over every time capture restarts (:291).
- crc32 and reserved are left at 0. Storage fills in crc32 (record.h:35).
- SIGPIPE is ignored (:258). If storage dies, capture gets a write error and
  exits with code 3 (:329-333).

What storage must guarantee (from PROBLEM.md): 

"weeks of wetness history are the product itself and a bathroom outlet
losing power mid-write must not corrupt or erase them."

Not specified anywhere: how much recent data we're allowed to lose in a
power cut..

**Outcome.** Saved to docs/store-explore-notes.md.

## Episode 3 -- 10/27 -- Storage plan and revisions

**Context.** Exploration done, need storage plan before code.

**What I asked.** Still in plan mode making no edits I asked claude to plan for my decisions. fsync each record, one append only log per sensor, recovery truncates a torn tail and doesnt resync, one process per sensor, CRC in src/store, record.h and src/capture remain the same. Also asked for a file format, API, recovery algorithm and tests written first, and any issues it foresaw with my decisions.

**What came back.** A full plan with 32 byte header, a store API, a recovery algorithm and 45 tests. It then listed 10 issues with my decisions to take into consideration.

**My judgment.** I did not approve right away. I sent it to plan again with four changes, one file sensor per boot with ECORRUPT renaming the file to track it and starting fresh segment, commit with M3 instead of M4, any edits to the makefile only add lines not delete any, and split commits into segments so testing can be done before each commit. The plan came back with necessary changes and an issue that I reviewed in a seperate claude session before changing. It said that make won’t allow a second recipe on an existing target, so it adds a new test target per step. On a Pi that stays powered for weeks, one boot is one huge segment, so one bad bit would still quarantine weeks of data. So I added rotation (a segment holds at most 8640 records) and made the reader salvage a quarantined file up to its first bad record. I then chose not to let the reader skip past corruption, to keep the no-resync rule.

**Evidence.** Plan 1 (Claude Code):

F1. boot_id in a per-sensor header records only the boot that created the file.
A log lives for weeks across many reboots, but the header is written once. It
cannot tell you which boot a record came from ... If per-boot attribution
matters, the options are: (a) one file per sensor per boot:
bme280.<bootid>.mwlog (b) drop boot_id

F2. Refuse-on-corruption plus a single forever-file can stop a sensor
permanently. One flipped bit anywhere in weeks of SD-card data makes storage
exit 5 on every restart. Capture then dies with EPIPE (capture.c:258), so that
sensor is down until a human intervenes. For the BME280 that means no dew
point, which means the whole product is down. That conflicts with CLAUDE.md:
"degrade the product, never stop it". Mitigations that keep "no resync"
intact: ... or storage, on ECORRUPT, renames the log to *.corrupt-<time>
(preserving every byte) and starts a fresh file. The second is still "refuse
to resync", but it needs your OK.

Revision prompt (v1 to v2):
A few revisions, stay in plan mode no editing. 1. Please combine F1/F2/F3,    
one file per sensor per boot named sensor.counter.mwlog with bootid kept in   
the header. On ECORRUPT rename the file to *.corrupt-<n> keeping every byte   
and starting a fresh segment. Reader takes a dir+sensor and walks segments in 
counter order. Update API, recovery algorithm, and affected tests             
accordingly. 2. Use the prefix M3 not M4 for the commit since that is what we 
are working on. 3. Keep makefile edits minimal and only add to it do not      
delete anything. 4. Split the implementation so that we can run tests. Split  
into CRC, create/header, append, recovery, reader, daemon with each having    
its own tests and commit.

Plan 2 (Claude Code):
  3. Makefile: I only add lines and never edit or delete one. Make doesn't
  allow a second recipe for an existing target. So each step adds its own
  test-store-<step> target, plus a one-line test: test-store-<step> that
  hooks it into the existing test and asan.
  Still flagged: Quarantined data is hidden from analysis: the reader skips
  quarantined files, so analysis loses that boot's good records too.

Second revision prompt (v2 to v3):
Two more changes before approval stay in plan mode. 1. Add a rotation,        
segment holds at most 8640 records, and the next append goes to counter+1.    
Update the segment rule and add a test. 2. The reader reads a quarantined     
(*.corrupt-<n>) file up to its first bad record then continues to the next    
segment. Report how many records were salvaged and keep everything else. 

Plan 3 (Claude Code):
  Rotation: a record goes into the live segment only if that segment belongs
  to this boot and holds fewer than 8640 records. Otherwise the next segment
  is created, fully, before the record is written.
  Tests: A7 the 8640 -> 8641 boundary; A8 a segment already full at startup;
  A11 no record is lost or duplicated across the boundary.
  Reader: D5: a quarantined file with 10 good records, a bad 11th, then 5
  good: exactly 10 are salvaged, the 5 after the bad record are not returned,
  and the file is unchanged.
  New issue: Records after the bad spot stay unreadable: they're kept on disk
  but analysis never sees them. Reaching them would mean skipping past
  corruption, which you ruled out.

**Outcome.** Saved to docs/store-plan.md.

## Episode 4 -- 12/8 -- Sensor readout plan

**Context.** The BME280 and MLX90614 readouts in src/capture still returned ENOSYS, so nothing could run on the actual sensors. Ricky asked me to take the readouts and the analysis. I don't have the Pi, so I could only do the parts that don't need hardware.

**What I asked.** Plan mode, no edits. I told it this was my session and to edit bme280.c or mlx90614.c. I asked it to read CLAUDE.md, record.h, src/capture and the tests, then plan its implementation of init and read for both sensors, the compensation and checksum math as pure functions, hand computed test values with a named independent source for each, failure modes, and which datasheet sections it was relying on and was unsure about.

**What came back.** A six-part plan. P1: register sequences, P2: pure functions, P3: test vectors B1-B8 and M1-M5, P4: a failure-mode table, and P5: a list of things it was unsure of (clock stretching on the Pi, PWM mode at power-up, the MLX start-up time). It also said its datasheet section numbers were from memory.

**My judgment.** Before approving I had the test numbers rechecked in a separate Claude code session, using Python written from the datasheet's double-precision formulas and not from the C code. They all matched (temperatures 2508, -786, 5011; humidities 5588, 8907, 5179, 8259; CRC check 0xF4; PECs 0x30 and 0xC9). I changed three things. 1. Commit under prefix M5 not M3. 2. reprint the failure mode table to confirm. 3. Hold off on the speed bus check in P2 before I confirm the pi path. 

**Evidence.** ┌────────────────┬──────────┬───────────────────────┬────────────────────┐
  │    Failure     │ Detected │         errno         │       Action       │
  │                │    by    │                       │                    │
  ├────────────────┼──────────┼───────────────────────┼────────────────────┤
  │ NACK           │          │ ENXIO/EREMOTEIO (from │ No retry in the    │
  │ (unplugged or  │ ioctl    │  the kernel, passed   │ driver; capture    │
  │ wrong address) │ fails    │ through)              │ re-runs init on    │
  │                │          │                       │ the next sample    │
  ├────────────────┼──────────┼───────────────────────┼────────────────────┤
  │ Bus timeout    │ ioctl    │ ETIMEDOUT             │ Same               │
  │                │ fails    │                       │                    │
  ├────────────────┼──────────┼───────────────────────┼────────────────────┤
  │ Bad PEC (MLX) │ CRC mismatch │ EBADMSG              │  fails again,     │
  │               │              │                      │ READ_ERR          │
  Action: Retry once; if it fails again, READ_ERR
  ────────────────────────────────────────              
  Failure: MLX error flag (bit 15)                      
  Detected by: Data word
  errno: EIO
  Action: READ_ERR, no retry     
  ────────────────────────────────────────
  Failure: Value out of range
  Detected by: Pure function     
  errno: ERANGE
  Action: READ_ERR
  ────────────────────────────────────────              
  Failure: BME measuring stuck   
  Detected by: Poll timeout      
  errno: ETIMEDOUT
  Action: READ_ERR
  ────────────────────────────────────────
  Failure: BME lost power (config reset)
  Detected by: adc_H == 0x8000 or adc_T == 0x80000
  errno: ENODATA
  Action: READ_ERR; re-init restores it
  ────────────────────────────────────────
  Failure: Calibration all 0x00 or 0xFF 
  Detected by: parse_calib
  errno: EIO
  Action: Init fails; stays degraded and keeps retrying
  ────────────────────────────────────────
  Failure: BMP280 swapped in
  Detected by: Chip ID 0x58
  errno: ENODEV
  Action: Same, with the existing message
  ────────────────────────────────────────
  Failure: Stuck bus
  Detected by: Every transfer times out, in both processes
  errno: ETIMEDOUT
  Action: Degrade and log; no recovery attempt from user space

  reprinted confirmed table above

**Outcome.** Approved with the changes.

## Episode 5 -- 12/8 -- Test first and break code on purpose

**Context.** Wanted proof that the new tests could actually fail sinc ethe fault tests were written after the drivers.

**What I asked.** Follow the plan

**What came back.** For the MLX tests it wrote stubs that compile but return wrong values, ran the tests and showed them failing, then implemented. For the fault tests, which passed first time, it broke the drivers four ways in a throwaway copy (no PEC retry, wrong register write order, writing a result before checking it, a status poll that never gives up).

**My judgment.** Agent proposed the mutation checks. All four mutants were caught though. One printed nothing at first which means that the build had failed. It then fixed that and re-ran. It also noticed make asan doesn't fail on undefined behaviour (no -fno-sanitize-recover), but left it alone because the Makefile is shared.

**Evidence.** FAIL tests/test_mlx90614.c:46: mlx90614_pec(check, 9) == 0xF4
FAIL tests/test_mlx90614.c:52: decode(0x5a, 0x07, d2 3a 30) = -38/-999999, want 0/2801
...
As expected, 14 checks fail.

**Outcome.** Five commits on luke/readouts, 8c7efae to 483e4c0. make, make test, make asan and make memcheck all passed (in a Debian arm64 container, gcc 12).

## Episode 6 -- 12/8 -- Review session for rickys code

**Context.** Wanted to review rickys code

**What I asked.** Plan mode, no edits. Fresh-context review of Ricky's code in this repo        
  https://github.com/Luke-Sellers/CS370-Team-Project-Fall26.                    
  src/capture/capture.c, i2c.c, fake.c, log.c and include/record.h. Do not      
  review bme280.c, mlx90614.c, src/store or src/analysis (those are mine).      
                                                                                
  Check against CLAUDE.md and PROBLEM.md. Look especially at what happens when  
  init or a read fails, what happens when store dies (EPIPE/SIGPIPE), signal    
  handling and clean shutdown, short writes of the 32-byte record to the pipe,  
  exit codes, heartbeat, timestamp and interval arithmetic (overflow, clock     
  steps), file descriptor leaks, and anything that could make capture stop      
  instead of degrade.                                                           
                                                                                
  Report up to 8 findings, ranked. For each output file:line, quote the exact   
  line, how it could fail, and how I could verify it with a test or command.    
  Say "not sure" where you are not sure. Do not claim a bug you cannot point to 
  a line for.

**What came back.** It wrote back 8 issues found within various files. Most were housekeeping things or based on connections to files that havent been written yet. The main issue that arose was that the heartbeats would fall behind every sample which could cause further process issues.

**My judgment.** I marked this as a valid concern and let ricky know

**Evidence.** 3. Heartbeats only happen once per sample, so a long interval or a slow read 
  stops them

  src/capture/capture.c:349-351, with :123 and :127-129
          if (clock_gettime(CLOCK_MONOTONIC, &now) == 0 && ts_ns(&now) >=
  ts_ns(&next_hb)) {
              heartbeat(&start, &c, sensor_ok);
              next_hb.tv_sec += o.heartbeat_s;
  - The bug:
    - The heartbeat check only runs after each sleep.
    - --interval-ms has no upper limit (line 123).
    - next_hb moves forward by only one period per check.
  - What goes wrong: if --interval-ms 150000 --heartbeat-s 60, heartbeats come
    every 150 s. next_hb then falls further behind and fires on every sample
    from then on. A watchdog that expects one every 60 s would kill a healthy
    process.
  - Comment mismatch: the comment at 127 says "At most 60 s", but line 129
    allows up to 3600. CLAUDE.md's "heartbeat within 60 s of start" is still
    met, because the first heartbeat is logged straight away at line 286.
  - To verify: build/capture --sensor bme280 --fake --interval-ms 150000 --count
    3 2>&1 >/dev/null | grep heartbeat and compare the timestamps.

**Outcome.** I marked this as a valid concern and let ricky know

## Episode 7 -- <12/9> -- review of rickys pr

**Context.** Review rickys code for M5 to make sure that it runs properly and design.md as well as readme are updated

**What I asked.** First I asked claude to "do a comprehensive review of PR #5 from ricky and
report on any gaps that there may be." Then in plan mode I had it plan five fixes as slices, tests first, one commit for each, and make tests run on each. 

**What came back.** A "request changes" review with 12 findings. The most notable ones were a hung process is never detected, though DESIGN.md promises a watchdog. stop_pipeline signals capture and store
together and store quits on the signal without draining the pipe, so records are lost. And log_msg writes lines in pieces so lines from five processes interleave. Also vacuous tests, a placeholder make soakcheck, stale docs.

**My judgment.** I agreed with the implementationof a watchdog since our design document promised it. I also approved the other two fixes so that no records are lost and processes dont interleave

**Evidence.** test_log failed on the old code: 3985 of 4000 lines split across 8 processes, and passed after. The review's first loss number (22 records lost) came from garbled logs which were re-measured with clean logs, 13 of 40 stops lost records (1 to 134 each) at a 1 ms interval before the fix, 0 of
40 after. The slice 2 test's counts matched even on the unfixed code and went red only on store stopping by signal. The new tests also exposed two flaws in the existing harness (a stale log, and a first-heartbeat check that failed 2 runs in 3 under valgrind) and both were fixed by making the tests stricter.
Slice 5 (soak checker) has no failing-first run. Everything ran on synthetic data in Docker, nothing on the Pi.


**Outcome.** The M5 code was updated along with the design document and the readme, the commit landed.


---
