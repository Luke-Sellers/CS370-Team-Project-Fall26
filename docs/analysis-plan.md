# Plan: analysis engine (src/analysis), M5

Owner: Luke Sellers. Approved with changes on 2026-12-08.

## Scope
Done in this milestone, one `M5:` commit each:

| slice | what |
|---|---|
| 0 | this plan |
| 1 | dew point from air temperature and RH (Magnus) |
| 2 | surface RH from the air's dew point and the MLX90614 ceiling temperature |
| 3 | daily wet hours with enter/exit hysteresis |
| 6a | pairing the two sensor streams in time |
| 6b | `mwanalyze`, a CLI over the store reader |

**Not in M5:** slice 4 (shower-event state machine), slice 5 (post-shower
drying time) and the drying-time trend. They were skipped by decision and are
not partly built. No DST-specific test, no event truncation or censoring
variants, no ring buffer.

## Inputs (what this builds on)
- `include/record.h`:
  - BME280: `a` = air temperature, `b` = RH, both in units of 0.01.
  - MLX90614: `a` = ceiling (object) temperature in 0.01 °C. `b` is the
    sensor's own temperature and analysis does not use it.
  - `REC_READ_ERR`: the values are not valid.
  - `REC_SYNTHETIC`: must stay labeled in every output.
- `src/store/store.h` reader:
  - It returns one sensor's records in arrival order (segment counter, then
    position in the file).
  - Each record comes with `src.boot_id`, and `src.quarantined` = 1 if it was
    salvaged from a quarantined file.
  - It takes no lock, so analysis can run while the store daemon writes.
- `t_ns` is CLOCK_REALTIME as capture read it. Both capture processes in one
  boot read the same clock, so their timestamps are comparable within a boot.
  **Analysis assumes nothing about the wall clock between boots.** It never
  pairs, subtracts or credits time across a boot change.

## Shared rules
- **Ordering:** each stream is consumed in reader (arrival) order. `t_ns` is
  used for durations and to pair the two streams. `seq` is never used for
  ordering, because it restarts with each capture process.
- **Epoch:** a new epoch starts when the BME280 `boot_id` changes, or when BME280
  `t_ns` goes backwards or jumps forward by more than 24 h. No time is credited
  across an epoch boundary, and the wet state resets to UNKNOWN.
- **Gap (kept simple):** two consecutive valid BME280 samples more than **30 s**
  apart (3 × the 10 s default interval). The time between them is credited as
  *unknown-gap*, never as dry. The wet state becomes UNKNOWN.
- **SYNTHETIC:**
  - Any output derived from a SYNTHETIC record is labeled SYNTHETIC: a sample
    line, or a whole day if any sample credited to it was synthetic.
  - Synthetic days are printed, labeled, and **kept out of the summary totals
    and coverage percentages** (the accuracy numbers).
- **Salvaged records** (`src.quarantined == 1`) are included and labeled
  SALVAGED, in the same way.
- **Degraded:** a BME280 sample with no usable MLX90614 reading still produces a
  sample: air temperature, RH and dew point. It is marked DEGRADED and has no
  surface RH. Losing the MLX90614 never stops analysis.
- **Days:** split at local midnight (`localtime_r`, system TZ).
- **The analysis code allocates in one place only:** the MLX90614 index in
  slice 6a. Every allocation is checked, and if one fails, analysis degrades to
  air-only instead of exiting.

## Slice 1: dew point
**Files:** `src/analysis/psychro.{c,h}`, `tests/test_analysis_psychro.c`,
`tools/check_psychro.py`. Additive Makefile lines (`-lm`).

**Formula (Magnus):** γ = ln(RH/100) + a·T/(b+T), then Td = b·γ/(a − γ).

**Constants: a = 17.625, b = 243.04 °C**, the Alduchov & Eskridge (1996) fit,
over liquid water.
- **Why these:** this is the commonly recommended Magnus fit for roughly
  −40…50 °C. A bathroom stays inside that range.
- **Why liquid water:** the question is liquid water on the ceiling.
- **The 6.1094 hPa factor cancels** out of both Td and surface RH, so it is not
  in the code.
- **The constant choice barely matters.** Sonntag's (17.62, 243.12) give
  Td(20 °C, 50 %) = 9.255 °C instead of 9.261 °C. The BME280's ±3 %RH accuracy
  moves Td by about ±0.8 °C, which is about 100× more.

**Worked example, T = 20, RH = 50:**
- a·T/(b+T) = 352.5 / 263.04 = 1.34010
- ln 0.5 = −0.69315, so γ = 0.64695
- Td = 243.04 × 0.64695 / 16.97805 = **9.261 °C**

| T °C | RH % | Td °C expected | Buck (1981) | case |
|---|---|---|---|---|
| 20.00 | 50.00 | 9.261 | 9.271 | textbook ~9.3 |
| 25.00 | 100.00 | 25.000 | — | Td = T at saturation |
| 21.50 | 55.00 | 12.081 | 12.088 | fake.c minimum |
| 22.50 | 85.00 | 19.852 | 19.852 | fake.c maximum |
| 26.00 | 95.00 | 25.136 | 25.136 | mid-shower |
| 10.00 | 30.00 | −6.802 | −6.777 | negative Td |
| 0.00 | 50.00 | −9.197 | −9.183 | T = 0 |

**Rejected inputs:** RH ≤ 0 (ln 0), RH > 100.5, T outside −20…60 °C, and
non-finite values. A rejected input returns an error and never a NaN.

**Tests:**
- every table value within 0.005 °C;
- Td ≤ T;
- Td = T at RH 100;
- Td increases with RH;
- the rejected inputs.

**Independent check:** `tools/check_psychro.py` (stdlib, tools/ only, not part
of the product). Run it with `make checkmath`; it is not part of `make test`.
- It recomputes the table from the formula without using the C code.
- It recomputes it again with Buck (1981) saturation vapor pressure, solving
  for Td by bisection. Agreement must be within 0.05 °C.

## Slice 2: surface RH
**Formula:** sRH = 100 · exp(γ − a·Ts/(b+Ts)), which is e_s(Td)/e_s(Ts).

**Worked example, air 22 °C / 60 %, Ts = 18 °C:**
- 1.46299 − 1.21533 − 0.51083 = −0.26317
- exp(−0.26317) = **76.86 %**

| air T / RH | Ts °C | sRH % expected | Buck | case |
|---|---|---|---|---|
| 20 / 50 | 20.00 | 50.00 | — | Ts = T gives the air RH |
| 20 / 50 | 9.2611 | 100.00 | — | Ts = Td gives 100 % |
| 22 / 60 | 18.00 | 76.86 | 76.87 | typical |
| 22 / 60 | 16.00 | 87.24 | 87.26 | air says 60 %, ceiling is wet |
| 21.5 / 55 | 19.00 | 64.19 | 64.19 | fake.c minimum pair |
| 22.5 / 85 | 19.60 | 101.57 | 101.58 | fake.c peak, condensing |
| 26 / 95 | 19.00 | 145.36 | 145.37 | shower over a cold ceiling |

- **Above 100 %:** the value is kept, not clamped, and flagged CONDENSING.
- **Ts outside −20…60 °C:** not plausible. The sample is DEGRADED.
- **Sensitivity:** ∂ln sRH/∂Ts = −a·b/(b+Ts)² ≈ −6.2 % per °C at 20 °C. An
  MLX90614 error of ±0.5 °C is about ±2.5 %RH at 80 %.

**Tests:**
- every table value within 0.01 %RH;
- both identities (Ts = T and Ts = Td);
- sRH goes down as Ts goes up;
- the CONDENSING flag;
- Ts plausibility.

**Independent check:** the same Python script computes RH·e_s(T)/e_s(Ts) with
Buck's vapor pressures. Agreement must be within 0.1 %RH.

## Slice 3: daily wet hours with hysteresis
**Files:** `src/analysis/wet.{c,h}`, `tests/test_analysis_wet.c`.

**States:** DRY, WET, UNKNOWN.

| condition | next state |
|---|---|
| sRH ≥ **80 %** | WET |
| sRH < **75 %** | DRY |
| sRH in [75, 80) | keep the current state; UNKNOWN stays UNKNOWN |
| degraded sample, gap, or new epoch | UNKNOWN |

**Crediting time:**
- The interval [tᵢ, tᵢ₊₁) between consecutive samples goes to the state
  after sample i.
- If sample i was degraded, it goes to *unknown-degraded*.
- If the interval is longer than the 30 s gap, it goes to *unknown-gap*.
- Across an epoch boundary nothing is credited.
- Intervals are split at local midnight.

**Output per day:** wet, dry, unknown-gap and unknown-degraded hours, plus the
SYNTHETIC and SALVAGED labels.

**Tests:**
- noise of ±2 %RH around 79 % after a rise into WET gives exactly one WET
  entry. The same series run through a single 80 % cut-off flips many times,
  and the test shows that count as a comparison;
- exit below 75 %;
- an in-band value after UNKNOWN stays UNKNOWN;
- a gap is credited unknown, never dry;
- a degraded stretch is credited unknown-degraded;
- an interval crossing midnight is split correctly, using a fixed-offset TZ
  with no DST;
- the hours in each day add up to the span the data covers;
- one synthetic sample labels the day;
- an epoch break credits nothing and resets the state.

## Slice 6a: pairing the two streams
**Files:** `src/analysis/pair.{c,h}`, `tests/test_analysis_pair.c`.

- **The BME280 stream drives.** Each valid BME280 record becomes one
  `struct sample`. READ_ERR or implausible records are counted and skipped.
- **MLX90614 index:** valid MLX90614 records are loaded into a growable array
  (checked `realloc`, doubling). The array is split into runs, where a run is
  consecutive records with the same `boot_id` and non-decreasing `t_ns`.
- **Match:** the nearest MLX90614 reading with **the same boot_id** and
  |Δt| ≤ **10 s**, found by binary search within each matching run. Ties go to
  the earlier reading. No interpolation. One MLX90614 reading may serve more
  than one BME280 sample.
- **No match:** the sample is DEGRADED.
- **All-zero boot_id** (unknown boot) never matches.
- **Labels:** the sample is SYNTHETIC or SALVAGED if either contributing record
  was.
- **The stream interface** is a function pointer plus context. Tests feed
  arrays; the CLI feeds store readers.

**Tests:**
- exact matches;
- a 7 s offset pairs;
- a 10 s offset pairs and an 11 s offset does not;
- a tie picks the earlier reading;
- a different boot_id never pairs;
- READ_ERR on the MLX90614 gives DEGRADED;
- no MLX90614 stream at all gives every sample DEGRADED;
- labels propagate;
- a seq reset with continuous `t_ns` gives the same output;
- BME280 `t_ns` going backwards starts a new epoch;
- failed allocation degrades instead of stopping.

## Slice 6b: `mwanalyze` CLI
**Files:** `src/analysis/analyze.c` builds `build/mwanalyze`;
`tests/test_analysis_cli.c`.

**Usage:** `mwanalyze --dir DIR`

**Output:**
- a header with both sensors' reader statistics (segments, quarantined files,
  salvaged records, bad headers, corrupt stops), the thresholds marked
  UNVALIDATED, and a **status line**:
  - `OK`;
  - `DEGRADED (mlx90614: no data)`;
  - `DEGRADED (mlx90614: read error)`;
  - `PARTIAL (n% of samples degraded)`.
- one line per sample: local time, air temperature, RH, dew point, ceiling
  temperature, **surface RH**, and labels. Every line built from a SYNTHETIC
  record ends with SYNTHETIC.
- one line per day with **wet hours** and the unknown hours, labeled.
- a summary that counts real-data days only, with the number of excluded
  synthetic days stated.

**Exit codes:**
- 0: done, including when MLX90614 data is missing or its reader failed. That
  path is logged and the run degrades.
- 1: usage.
- 3: the BME280 reader failed.
- 4: setup.

It is a one-shot tool, not a daemon. If the interface later runs it as a
daemon, the heartbeat rule will apply.

**Tests:** fork/exec, like `test_stored.c`.
- A store dir written with known values gives exact surface RH and wet hours.
- A real `capture --fake --binary | store` pipeline for the BME280 only gives
  exit 0, a DEGRADED status, and every sample line labeled SYNTHETIC and
  DEGRADED.
- Both sensors through fake pipelines: paired, with every line labeled
  SYNTHETIC.
- A salvaged segment's lines are labeled SALVAGED.

## Thresholds (all UNVALIDATED)
**No real shower or ceiling data has been recorded yet.** Every threshold
below is a starting value to revisit once data exists.

| threshold | value | basis |
|---|---|---|
| wet enter / exit | 80 % / 75 % surface RH | see citations; band > combined sensor error (~±4 %RH) |
| condensing | sRH ≥ 100 % | physics |
| pair tolerance | ±10 s, nearest | one capture interval; ceiling temperature changes over minutes |
| gap | 30 s | allows 1–2 missed reads at 10 s |
| epoch jump | > 24 h forward | treated as a clock step, not a gap |

**Citations for 80 %:**
- **IEA EBC Annex 14 (Annex XIV), "Condensation and Energy", Vol. 1
  Sourcebook, 1991. Checked secondhand only.** ASTM STP1599 (2017),
  doi:10.1520/STP159920160106, quotes ASHRAE Standard 160-2009 §6.1:
  "Thirty-day running average surface RH is less than 80% when the 30-day
  running average surface temperature is between 5°C (41°F) and 40°C (104°F)".
  It says the criteria were "adopted from three criteria recommended in the
  International Energy Agency Report Annex XIV". The Annex 14 text itself was
  not reachable (HTTP 503) and has not been read.
- **ISO 13788: UNVERIFIED.** iso.org refused access (HTTP 403). It is not
  relied on.
- **Our use differs from the criterion.** The published criterion is a
  30-day running average. We use 80 % as an *instantaneous* threshold to count
  wet hours. That use is our choice, not something the standard says. The same
  STP1599 paper also reports that the 30-day criterion flags many assemblies
  where no mould actually grew.

## Risks
1. **MLX90614 field of view and emissivity** (Ricky is checking the variant).
   A wide-FOV part averages ceiling and wall. Emissivity defaults to 1.0 while
   paint is lower. Steam distorts the reading during a shower. Since 1 °C is
   about 6 % surface RH, this is the largest error source.
2. **The wall clock between boots is not trusted.** Day labels after a boot
   are only as good as the clock. Epochs stop a bad clock from corrupting
   durations, but not dates.
3. **The BME280 near saturation** can read 100 % and recover slowly.
4. **fake.c is not physically consistent.** Its peak gives sRH > 100 %. It is
   labeled SYNTHETIC; it tests plumbing, not accuracy.
5. **Salvage stops at the first bad record** (store-plan issue 1). Those spans
   show up as unknown-gap.
6. **The Makefile is shared.** The new lines only add analysis targets to
   `test`, `asan` and `memcheck`, but Ricky should know.

## Process
For each slice:
1. Write the tests.
2. Show `make test` failing.
3. Implement.
4. Show `make`, `make test`, `make asan` and `make memcheck` green on Linux
   (the `moldwatch-build` container).
5. Commit `M5: <what>`.

Makefile changes are additions only.
