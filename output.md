# Review record — commit `60aef72`

**Status: COMPLETE — APPROVED WITH NOTES. Do not repeat this review.**

## Review metadata

| Item | Value |
|---|---|
| Review date | 2026-11-27 (completed); 2026-11-29 (repository and evidence re-verified) |
| Target commit | `60aef72` — `Log SPI wake and advertisement evidence` |
| Current HEAD at review start | `b0b0e3c` — `Update output.md` |
| Branch | `main`, up to date with `origin/main` |
| Target ancestry | `60aef72` is an ancestor of HEAD; `git merge-base --is-ancestor` exits 0 |
| Post-target changes | `output.md` only (`2e89b86`, `40bbddc`, `b0b0e3c`) |
| Scope | Read-only review of the commit diff, the surrounding WAKE and SH-2 code, the documented hardware evidence, and the remaining observations |
| Code changes made | None. Only `output.md` is updated by this review |

## Repository state at review start

```
$ git status
On branch main
Your branch is up to date with 'origin/main'.

nothing to commit, working tree clean

$ git log -1 --oneline
b0b0e3c Update output.md

$ git show --stat --oneline 60aef72
60aef72 Log SPI wake and advertisement evidence
 hardware_test_report.md | 212 +++++++++++++++++++++++++++++-------------------
 src/hal/Esp32SpiHal.cpp |   6 +-
 src/sh2/Sh2Client.cpp   |  10 ++-
 3 files changed, 142 insertions(+), 86 deletions(-)
```

`git diff --check` exits 0. `git diff --name-status 60aef72..HEAD` shows only
`M output.md`. Source and report files are byte-identical to the reviewed commit.
This state was re-checked on 2026-11-29; HEAD and the source set are unchanged.

## Final verdict

**APPROVE WITH NOTES.**

`60aef72` is suitable as the current Stage 2 baseline. It is an
evidence/logging-and-report commit: it changes log severity and adds a startup
advertisement summary, but does not change WAKE timing, SPI behavior, SH-2
state transitions, recovery, or transport code. The behavior it documents comes
from parent `fe284f3`, and that behavior is correct for the current single-sensor
path.

Nothing in this commit needs correction before it is used as the baseline. The
notes below are follow-ups for production diagnostics, runtime reconfiguration,
and multi-sensor work; they are not commit blockers.

## What the commit changes

| File | Change |
|---|---|
| `src/hal/Esp32SpiHal.cpp:167-176` | Promotes the successful per-write wake line from Debug to Info. No GPIO direction, reset, timing, or retry change. |
| `src/sh2/Sh2Client.cpp:53-64` | Adds an Info advertisement-size summary (`payload=… transfer=…`); full hex remains at Debug. No SH-2 state-machine change. |
| `hardware_test_report.md` | Changes A–D to A–F, records the 2026-11-27 re-validation, and keeps the 2026-11-26 bring-up as history. |

The commit message is accurate: “Add Info-level diagnostics for WAKE timing and
startup advertisement size, and update the hardware report with A-F
re-validation results.”

## Code review

### WAKE — `src/hal/Esp32SpiHal.cpp`

- GPIO14 is selected in `examples/01_SingleSensor/01_SingleSensor.ino:45` and
  assigned to `sensorConfig.wakePin` at line 185.
- `Esp32SpiHal::begin()` (`src/hal/Esp32SpiHal.cpp:57-60`) configures WAKE as an
  output and drives it **HIGH** before any reset pulse. `pulseReset()` runs only
  after `begin()` returns.
- `prepareWrite()` (`src/hal/Esp32SpiHal.cpp:151-191`):
  - returns immediately when WAKE is not configured (`wakePin < 0`);
  - returns without a pulse when INT is already low;
  - drives WAKE LOW at line 160 and reads the pad back at line 163;
  - holds LOW until INT or the 2 ms bound at `kWakeWaitUs` (line 9, loop line 166);
  - restores WAKE HIGH on both the success path (line 169) and the timeout path
    (line 180); no path leaves WAKE low after return;
  - logs the wake interval and pad readback at Info only after WAKE is restored
    HIGH, so the serial write does not extend the low period.
- The 2 ms wait is bounded but blocking. It runs on the normal service path, not
  in an ISR. In practice it occurs for two boot writes only.
- The code adds no CS handling and does not require a particular SPI mode or
  clock. WAKE is independent of the shared bus transaction.

### SH-2 — `src/sh2/Sh2Client.cpp`

- `setFeature()` (`src/sh2/Sh2Client.cpp:413-447`) sends Set Feature and completes
  on send; the Set Feature command has no response handler of its own.
- `expectFeatureResponse()` (lines 449-461) arms a bounded wait without sending an
  explicit Get Feature request.
- `Sensor::advanceInit()` arms that wait after a successful Set Feature
  (`src/BNO085Sensor.cpp:341-355`). This is what makes the hub’s automatic `0xFC`
  response the completion path.
- `handleGetFeatureResponse()` (lines 236-259) accepts `0xFC` only while
  `featurePending_` is set and the report ID matches; it records
  `grantedIntervalUs_` and clears the pending flag.
- Report length is validated before the handler is called: `handleControl()` uses
  `sh2::reportLength(id)` and rejects unknown/truncated reports at lines 110-121.
- `pollTimeouts()` (lines 491-527) converts a missing feature response into
  `CmdState::Timeout` at lines 516-526. `Sensor::advanceInit()` turns that into a
  bounded recovery (`src/BNO085Sensor.cpp:379-388`).
- All feature state is per-`Sh2Client`: `featurePending_`, `featureId_`,
  `featureDeadlineUs_`, `cmdState_`, `featureState_`. There is no shared mutable
  feature state between sensors.

### Architecture-wide checks

| Check | Result |
|---|---|
| Mutable global state | None added; only `constexpr` values in an anonymous namespace |
| Cross-sensor state coupling | None. Each `Sh2Client` owns its state. The only multi-sensor gap is log attribution, below. |
| Unbounded waits | None. WAKE is bounded at 2 ms; feature response at 250 ms; recovery has its own deadlines. |
| SPI from interrupt context | None. All HAL/SPI work is on the service/update path. |
| Chip-select handling | Unchanged. WAKE does not touch CS, and the commit adds no transaction code. |
| Report-type substitution | None. Rotation Vector `0x05` is the only configured report; `Sensor::configure()` rejects other reports at `src/BNO085Sensor.cpp:521`. |
| Transport/scheduler regression | None. No transport, framing, CRC, scheduler, or output-path code changed. |

## Findings, ranked

| # | Severity | Finding | File / line | Status |
|---|---|---|---|---|
| 1 | Low | The new advertisement Info line omits `sensorId_`. A shared logger cannot attribute it to a sensor in a multi-sensor build. Other SH-2 lines use `s%u`. | `src/sh2/Sh2Client.cpp:60-62` | Acceptable for one sensor; add the sensor index before multi-sensor diagnostics. |
| 2 | Low | Successful wake timing is now logged at Info on every host write. The call is synchronous and can block briefly; only two boot writes use it today. | `src/hal/Esp32SpiHal.cpp:170-175` | Intentional evidence for this commit. Prefer Debug or a non-blocking sink in production. The log is emitted after WAKE returns HIGH, so it cannot extend the wake window. |
| 3 | Info | The comment says “one line per boot,” but the code logs every channel-0 payload. An advertisement is normally once per boot. | `src/sh2/Sh2Client.cpp:57-62` | Wording/edge-case only; not a defect. |
| 4 | Medium (pre-existing, Phase 2) | Runtime `Sensor::configure()` sends Set Feature but does not call `expectFeatureResponse()`. The hub’s automatic `0xFC` is treated as unsolicited, and `grantedIntervalUs_` / diagnostics are not refreshed. | `src/BNO085Sensor.cpp:519-534`; `src/sh2/Sh2Client.cpp:449-461` | Not exercised by the current boot path (init arms the wait). Must be decided before runtime reconfiguration or multi-sensor use. |
| 5 | Low (pre-existing) | `prepareWrite()` returns `true` after the 2 ms wake timeout, so the SPI write is still attempted. A failed wake can become a command timeout and recovery instead of a clean send failure. | `src/hal/Esp32SpiHal.cpp:180-190` | Deliberate fallback (“several hosts succeed without WAKE”). No wake timeout observed. Revisit before tightening failure handling. |
| 6 | Low (pre-existing) | Feature-response matching uses only report ID. There is no sequence/epoch or non-zero-interval guard, and no explicit retry if the automatic `0xFC` is lost. A stale same-report response could satisfy a later expectation. | `src/sh2/Sh2Client.cpp:236-259`, `449-461`, `516-526` | Safe for one-shot init because a lost response produces a bounded recovery. Revisit before multi-sensor or runtime reconfiguration. |
| 7 | Low | The wake wait is a blocking 2 ms loop, and the 250 ms feature-apply window is a compile-time constant rather than configuration. | `src/hal/Esp32SpiHal.cpp:9,166`; `src/BNO085Sensor.cpp:12,352-360` | Fine for two boot writes and the measured ~119 ms response. Make configurable when scaling to many sensors or a slow hub. |
| 8 | Info | `Sh2Client::getFeature()` is retained but no longer used by the production state machine. | `src/sh2/Sh2Client.h:67`; `src/sh2/Sh2Client.cpp:463-478` | Harmless dead API; remove during a public-surface cleanup. |

No high-severity or blocking correctness issue was found.

## Verification evidence

### Reproduced during this review

All checks below were re-run on 2026-11-29 against the unchanged source tree.

| Check | Result |
|---|---|
| Host suite | `cmd /c test\native\build_msvc.bat`: **63 cases, 449 checks, 0 failures**, `RESULT: PASS`, exit 0 |
| Static analysis | `cmd /c build\analyze_msvc.bat`: exit 0, no diagnostics |
| ESP32-S3 build | `arduino-cli compile … --build-path build\review-60aef72-r2 --warnings all`: **327 274 B flash (24 %)**, **24 640 B RAM (7 %)**, 0 warning/error lines |
| App image size | `build\review-60aef72-r2\01_SingleSensor.ino.bin` is exactly **327 424 B**, matching the report’s flash size |

### Hardware report claims checked against source and captured artifacts

| Claim | Verification |
|---|---|
| A–F stages pass | Code supports each stage: WAKE reset/response, advertisement parsing, Product ID, Set Feature plus automatic `0xFC`, RV decoding. The report’s capture file reproduces the sequence. |
| Product ID `10004148`, firmware `3.2.13` | `handleProdId()` decodes the part number and firmware fields; the capture logs the exact values. |
| RV requested/granted 10 000 µs | `setFeature()` writes `0x10 0x27`; `handleGetFeatureResponse()` records the granted interval; capture shows `FC 05 … 10 27 …` and `granted interval 10000 us`. |
| 1 738 quaternion reports | Parsed `build\stage2\serial_stage2_af.log`: **1 738** RV lines. |
| 99.65 Hz overall | Parsed span `tMeas=507693` to `17939444` = 17.431751 s; `(1738-1)/17.431751` = **99.65 Hz**. |
| 99.82 Hz steady | Parsed 0.7–11.9 s window: 1 118 reports over 11.190158 s = **99.82 Hz**. |
| All quaternions finite | 0 matches for `nan`/`inf` in 1 738 RV lines. |
| Zero link errors | Capture reports `spiErrors=0 busTimeouts=0 badFrag=0 oversize=0 seqGaps=0 spurious=0 sh2Timeouts=0 badResp=0`. |
| One host-induced drop | Capture shows `RV #1144 seq=119 … dt=2500us`, then `RV #1145 seq=121 … dt=21500us` at 12.075 s; all SHTP counters remain zero. |
| 63/449/0 host suite | Reproduced in this review. |
| 327 274 B / 24 640 B build | Reproduced in this review. |
| 327 424 B flash, hash verified | Historical hardware result; not re-flashed for this review. The freshly built `.bin` is the same 327 424 B. |

The report’s `17.432 s` is a rounded form of 17.431751 s; this explains the last
digit of the rate. It is not a documentation error.

### Physical hardware evidence

- The report’s A–F run is a real 18 s COM11 capture
  (`build/stage2/serial_stage2_af.log`, 1 776 lines). Its content was parsed and
  matches the report.
- A separate 18 s COM11 repeat was performed earlier in this session on the same
  source tree (source files are byte-identical to `60aef72`), captured to
  `build/stage2/review_stage2.log` (1 784 lines):
  - advertisement `payload=272 transfer=276`;
  - wakes at 856 µs and 548 µs, `pad=0`;
  - Product ID `10004148`, firmware `3.2.13`;
  - streaming at 0.596 s, `tx=2`;
  - 1 738 reports over 17.421717 s = **99.70 Hz**, 1 738/1 738 finite;
  - zero transport errors, one host-induced sequence gap at the `d` print.
- **No new flash or wiring change was made for this review.** The repeat above is
  session history, not a new test of this task.

## Remaining observations and classification

| Observation | Classification | Reasoning |
|---|---|---|
| RV accuracy `unreliable` while stationary | **Acceptable for the current single-sensor milestone** | Expected without motion/calibration or magnetic-disturbance testing. The quaternion is finite and stable; this is not a code defect. Must be tested before making accuracy claims. |
| No explicit Get Feature retry if the automatic `0xFC` is lost | **Acceptable now; must be addressed before multi-sensor testing** | A lost response causes a bounded timeout and recovery. For one sensor that is safe, if disruptive. Multi-sensor operation should avoid an unnecessary reset/data interruption. |
| Blocking `d` diagnostic print drops one sample | **Acceptable limitation** | This is host back-pressure on the text diagnostic path, not a link error; all SHTP counters stay zero. Production should use the binary path with a non-blocking sink. |
| No soak, fault-injection, output-loss-under-load, recovery-under-load, or multi-sensor test | **Acceptable for this commit; required before Phase 2 / multi-sensor** | Out of scope for an evidence-only commit, but these are the remaining acceptance gaps. |
| Runtime `configure()` does not arm the feature response | **Not a blocker for this commit; must be addressed before runtime reconfiguration** | Current boot init arms the wait correctly. The runtime path is pre-existing and currently treats the reply as unsolicited. |
| Wake timeout still attempts the write | **Not a blocker; decide before tightening recovery** | No wake timeout occurred. The fallback is intentional for hosts that operate without WAKE. |
| 2 ms blocking wake wait and hard-coded 250 ms window | **Fine for the current scale; revisit for many sensors** | Both waits are bounded. Tunability matters when many sensors share the service loop. |

## Remaining risks and validation gaps

- No motion/calibration run, so RV accuracy remains untested beyond “finite.”
- No soak, fault injection, output-loss-under-load, recovery-under-load, or
  simultaneous multi-sensor test.
- No test of runtime `Sensor::configure()`, the wake-timeout path, or a stale or
  zero-valued Get Feature Response.
- Multi-sensor log attribution is incomplete for the new advertisement line.
- The shared-bus architecture is not exercised with more than one physical sensor.

## Next-agent handoff

1. **Do not repeat the `60aef72` review.** It is complete and approved with
   notes. Start from `b0b0e3c` or later; source and report are unchanged from
   `60aef72`.
2. **If accepting the Stage 2 baseline:** no commit action is needed. The target
   commit is already an ancestor of HEAD.
3. **Before Phase 2 or multi-sensor work:**
   - add the sensor index to the advertisement Info line
     (`src/sh2/Sh2Client.cpp:60-62`);
   - decide whether runtime `configure()` should arm `expectFeatureResponse()`
     (`src/BNO085Sensor.cpp:519-534`) and whether a retry/stale-response guard is
     needed (`src/sh2/Sh2Client.cpp:236-259`, `449-461`, `516-526`);
   - decide whether `prepareWrite()` should return `false` on wake timeout
     (`src/hal/Esp32SpiHal.cpp:180-190`);
   - make the 2 ms wake bound and 250 ms feature window configurable if the
     sensor count grows.
4. **If another commit is reviewed:** inspect `git show` for that commit only;
   only rerun the COM11 test if the change touches runtime behavior. Static
   evidence is in `hardware_test_report.md` §13.4–13.9 and the captures below.
5. **Useful artifacts:**
   - report capture: `build/stage2/serial_stage2_af.log`
   - session repeat: `build/stage2/review_stage2.log`
   - review build: `build/review-60aef72-r2/` (2026-11-29 re-verification)
   - host test log: `%TEMP%\host_tests_60aef72_20261129.log`
   - analysis log: `%TEMP%\analyze_60aef72_20261129.log`

## Commands run for this review

```
git status
git log -1 --oneline
git show --stat --oneline 60aef72
git show --format=fuller --find-renames 60aef72
git diff --check
git merge-base --is-ancestor 60aef72 HEAD
git diff --name-status 60aef72..HEAD
cmd /c test\native\build_msvc.bat
cmd /c build\analyze_msvc.bat
arduino-cli compile --fqbn esp32:esp32:esp32s3 --library . --build-path build\review-60aef72-r2 --warnings all examples\01_SingleSensor
```

No source, test, report, or hardware file was modified. Nothing was staged,
committed, pushed, reset, checked out, or discarded. The only intentional
working-tree change is this `output.md` update.

## Final state

At review start the worktree was clean and `git diff` was empty. After this
handoff, `git status` shows only `M output.md`; `git diff --stat` shows only that
file. No implementation-file diff exists. The final state was re-checked on
2026-11-29.
