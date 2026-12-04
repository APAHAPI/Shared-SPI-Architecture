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

---

# Phase 2 Architecture Readiness Review

**Status: COMPLETE — CONDITIONAL GO for a two-sensor bench prototype; NOT READY
for Phase 2 as shipped.**

## Review metadata

| Item | Value |
|---|---|
| Review date | 2026-11-29 |
| Repository HEAD | `6997e38` — `Update output.md` |
| Reviewed source baseline | `60aef72` (Stage 2). `git diff --name-status 60aef72..HEAD` shows only `M output.md`, so every source, test, example and report file is byte-identical to the approved Stage 2 baseline. |
| Scope | Phase 2 readiness: shared SPI bus, per-sensor isolation, runtime configuration, WAKE/reset independence, scheduler/service budget, output protocol, examples, native tests and the architecture documents |
| Method | Read-only static inspection of `src/`, `examples/`, `test/native/`, `docs/`, `README.md` and `hardware_test_report.md`. No build, flash, wiring change, fault injection or physical run was performed for this review. |
| Code changes | None. This appendix is the only intentional working-tree change. |
| Stage 2 review | Preserved above. This section does not repeat, replace or re-certify it. |

## Verdict

**CONDITIONAL GO — the per-sensor primitives are sound, but genuine Phase 2
multi-instance support is not implemented.**

"Genuine multi-instance support" here means N sensors can be constructed,
validated, scheduled, serviced, diagnosed, recovered and reported without
application-level glue, and without one sensor's state or traffic appearing under
another sensor's identity. The current library meets the **isolation** half of
that definition and does not meet the **orchestration** half.

| Question | Answer |
|---|---|
| Does the code support multiple independent sensor contexts? | **Yes.** `Sensor`, `ShtpTransport`, `Sh2Client` and `BinaryEncoder` state is per instance; no mutable static data exists in `src/`. |
| Does the library provide a multi-sensor `Manager`? | **No.** The documented `Manager` API is absent from `src/`; there is no scheduler, no cross-sensor validation and no manager-level output. |
| Is the shared SPI bus safe for two sensors? | **Yes, for a single-task loop.** The bus manager serialises transactions, holds CS for the whole SHTP transfer and releases it on every exit path. |
| Is binary output correct with two sensors? | **No.** Each sensor owns a `BinaryEncoder`, so the shared stream has two independent frame-sequence counters and two `Hello` frames. This is the highest-risk issue. |
| Is a two-sensor bench prototype possible now? | **Yes, with app-level glue and restrictions:** one bus, two HALs, two `Sensor` objects, independent CS/INT/NRST/WAKE pins, one task, text output first, no runtime `configure()`, no shared reset/WAKE. |
| Is a two-sensor Phase 2 release possible now? | **No.** The Manager, validation, global budget and single-writer output must land first, followed by the physical acceptance run. |

**Highest-risk issue:** the shared binary output stream. Each `Sensor` constructs
its own `BinaryEncoder` (`src/BNO085Sensor.h:104`, `src/BNO085Sensor.cpp:18`,
`:75`), each encoder starts at sequence 0 (`src/output/BinaryEncoder.cpp:11`,
`:19-24`, `:48`) and each sensor emits its own `Hello(1, ...)`
(`src/BNO085Sensor.cpp:116-118`). With two sensors on one sink, the documented
"sequence gaps are loss" contract (`docs/API.md:385-387`) is no longer meaningful
and a host receives two startup `Hello` frames claiming one sensor each. The
failure is silent: frames still have valid CRCs and plausible payloads, but the
stream identity is wrong.

**First recommended implementation task:** add the `Manager` owner and
cross-sensor validation (P0-1 below). It is the enabler for the scheduler and for
the single-writer output fix. Do not begin with a two-sensor sketch that calls
`Sensor::begin()` directly; that path has no duplicate-pin or bus-config check.

## What is genuinely multi-instance today

The claim in `src/BNO085Sensor.h:16-18` ("Nothing here is static") survives
inspection:

- `Sensor` owns its own `Logger`, `ShtpTransport`, `Sh2Client`, `BinaryEncoder`,
  `Diagnostics`, latest quaternion, init/recovery state machine and counters
  (`src/BNO085Sensor.h:100-137`).
- `Sensor::begin()` attaches the per-instance transport and SH-2 client with the
  sensor index (`src/BNO085Sensor.cpp:77-87`).
- `ShtpTransport` owns per-channel in/out sequence numbers, reassembly state,
  RX/TX buffers and statistics (`src/shtp/ShtpTransport.h`).
- `Sh2Client` owns product identity, pending command/feature state, deadlines,
  timestamp epoch and report statistics (`src/sh2/Sh2Client.h:101-132`).
- A `grep` for `static` across `src/` finds only `static` member functions,
  `static constexpr` and the `static` factory `SensorConfig::spi()`. There is no
  mutable file-scope or class-static data.
- `SpiBusManager` is genuinely shared: one SPI peripheral, one `SPISettings`, one
  FreeRTOS mutex, one `transactionHeld_` guard, and a CS pin supplied per
  transaction (`src/hal/SpiBusManager.h:21-69`).
- The limits are already in place: `BNO085_MAX_SENSORS 20`
  (`src/BNO085Config.h:8-10`) and a static assertion that the count fits a future
  32-bit scheduler mask (`src/BNO085Config.h:63-64`).

This is real isolation, not merely "the class can be instantiated." The gap is
above it.

## What is missing for Phase 2

1. **No `Manager`.** `BNO085Multi.h` includes only `Sensor`; `src/` has no
   `BNO085Manager.h/.cpp`. The public API in `docs/API.md:298-318` and the
   architecture in `docs/ARCHITECTURE.md:358-388` describe a manager and
   round-robin scheduler that do not exist.
2. **No cross-sensor validation.** `Sensor::begin()` validates only its own
   `csPin`, report type, interval and SPI clock
   (`src/BNO085Sensor.cpp:40-57`). Nothing rejects two sensors with the same CS,
   the same INT/RST/WAKE pin, a sensor pin equal to a bus pin, or an out-of-range
   index. The error codes that should report this already exist
   (`Status::DuplicatePin`, `Status::NoSensors`, `ErrorCode::DuplicatePin` in
   `src/BNO085Types.h` / `.cpp`) but no code returns them.
3. **No global scheduler budget.** `Sensor::update()` has a per-sensor budget,
   not a per-`update()` budget. The Manager loop in the architecture is absent.
4. **No single output writer.** The output frame sequence belongs to one
   `BinaryEncoder` in the architecture (`docs/ARCHITECTURE.md:235-285`:
   "Output frame sequence | `BinaryEncoder` | 1"; "Output sink | Single writer
   (the drain), sequential frames"). The implementation has one encoder per
   sensor.
5. **No two-sensor example or test.** `examples/` contains only
   `01_SingleSensor`; the native suite has one `Sensor` fixture and no
   `Manager`/multi-sensor test (`test/native/test_main.cpp`).
6. **No physical multi-sensor evidence.** Stage 2 is single-sensor only; the
   shared bus has never carried two devices.

## Critical-area review

### A. Shared SPI bus — safe for single-task two-sensor use

**Verified:**

- `SpiBusManager::begin()` is idempotent and creates one mutex
  (`src/hal/SpiBusManager.cpp:17-45`). The bus is configured once.
- `transfer()` takes the lock, applies `SPISettings` before asserting CS, clocks
  the bytes, raises CS and unlocks (`src/hal/SpiBusManager.cpp:85-130`).
- `beginTransaction()` applies the same "mode 3 before CS" ordering, asserts CS,
  and records the active pin (`:132-155`). `transferInTransaction()` clocks bytes
  without releasing CS (`:157-178`).
- `endTransaction()` raises CS first, ends the SPI transaction, clears
  `transactionHeld_`, and unlocks (`:180-197`). It is idempotent, so every exit
  path may call it.
- `Esp32SpiHal::endRead()` is idempotent and `ShtpTransport::service()` calls it
  unconditionally after `readTransfer()`, including bus-failure paths
  (`src/shtp/ShtpTransport.cpp:57-79`; `src/hal/Esp32SpiHal.cpp:132-143`). This
  is the correct continuous-CS contract and is the fix that made Stage 2 work.
- Nested or overlapping transactions fail with a counted bus error instead of
  deadlocking (`src/hal/SpiBusManager.cpp:91-96`, `:137-140`).

**Gaps and limits:**

- `begin()` returns `Ok` on a second call without checking that the SPI instance,
  pins, clock and timeout match the first call (`src/hal/SpiBusManager.cpp:20`).
  A second sensor with a different `ManagerConfig` is silently ignored. This is
  harmless if all sensors share one config; the Manager must enforce that.
- `endTransaction(csPin)` trusts the caller's pin; it never compares it with
  `activeCsPin_` (`:180-197`). A HAL bug could deassert another sensor's CS. The
  current single-task code always passes the correct pin, so this is hardening,
  not a present defect.
- `busTimeoutUs` defaults to 2 ms (`src/BNO085Types.h:346`), but a 512-byte
  transfer at the default 1 MHz takes about 4.1 ms. In a single-task loop there is
  no contention, so the timeout is never exercised. If a second task or a foreign
  SPI device shares the bus, a legal 512-byte read can make the contender time
  out. Recalculate the lock bound or document the single-task rule.
- `pulseReset()` and `prepareWrite()` run outside the bus lock
  (`src/hal/Esp32SpiHal.cpp:151-203`). They cannot overlap another sensor's
  transaction in one task; in a multi-task design they can. Keep the documented
  single-task update contract or take the bus lock around any pin-only operation
  that may overlap.

**Verdict:** the bus arbitration is correctly implemented for the current
single-task model and is adequate for a two-sensor bench prototype. It is not yet
hardened for multi-task use or foreign devices.

### B. Per-sensor isolation — genuine, with missing association guards

**Verified:**

- Per-device state is instance-owned (see "What is genuinely multi-instance
  today").
- `ShtpTransport::reset()` clears sequence and reassembly state per sensor
  (`src/shtp/ShtpTransport.cpp:43-55`); `Sh2Client::reset()` clears pending
  product/command/feature state per sensor (`src/sh2/Sh2Client.cpp:36-50`).
- `Sensor::startBoot()` resets both contexts only for that sensor
  (`src/BNO085Sensor.cpp:140-180`).
- `Sensor::end()` releases only that sensor's HAL/CS state; it does not call
  `SpiBusManager::end()` (`src/BNO085Sensor.cpp:131-138`).

**Gaps:**

- The advertisement Info line omits `sensorId_`
  (`src/sh2/Sh2Client.cpp:60-62`). Every other multi-sensor-relevant line uses
  `s%u`. This is a trivial but mandatory fix before two-sensor diagnosis.
- `handleGetFeatureResponse()` accepts a response when
  `report[1] == featureId_` (`src/sh2/Sh2Client.cpp:236-245`). It does not match a
  request generation, command sequence or boot epoch. A late `0xFC` for a
  previous Set Feature of the same report can satisfy a newer wait. This becomes
  reachable as soon as runtime `configure()` is used repeatedly.
- `handleCommandResponse()` logs a sequence-echo mismatch but does not reject it
  (`src/sh2/Sh2Client.cpp:210-215`). A stale response with the same command ID can
  complete a newer request. The current Set Feature path completes on send, so
  this is latent, but it should be tightened with the feature guard.
- Product-ID responses are associated by count and report ID, not by request
  generation (`src/sh2/Sh2Client.cpp:146-183`). A response from before a reset can
  be accepted. The boot path resets the client, and a streaming reset retains
  `product_` and moves directly to Set Feature (`src/BNO085Sensor.cpp:570-590`),
  so this is mostly a diagnostic-integrity issue. Harden it if product identity
  is used as a gate.

**Verdict:** state isolation is real. Response association, not isolation, is the
weak point.

### C. Runtime configuration — not ready

`Sensor::configure()` works only in `StageStream`, only for the Rotation Vector,
sends Set Feature, and immediately updates `cfg_.intervalUs`
(`src/BNO085Sensor.cpp:519-534`). It does **not**:

- arm `expectFeatureResponse()` for the hub's automatic `0xFC`;
- wait for the granted interval;
- update `diag_.grantedIntervalUs`;
- enter a bounded verify stage;
- handle a hub rejection or a lost response other than leaving the old/new
  interval inconsistent.

The boot path is correct: `advanceInit()` arms
`expectFeatureResponse(..., kFeatureApplyTimeoutUs)` after Set Feature
(`src/BNO085Sensor.cpp:341-377`). The runtime path was never given the same
treatment.

`Sh2Client::setFeature()` deliberately completes on send
(`src/sh2/Sh2Client.cpp:413-447`); the completion signal is the subsequent
`0xFC`. Because `configure()` does not arm the wait, that response is counted as
unsolicited and the caller has no evidence the new period was applied.

`checkSilence()` uses `cfg_.intervalUs` (`src/BNO085Sensor.cpp:433-465`).
Because `configure()` writes the requested value immediately, a clamped or
rejected change can produce a false `Degraded`/`NoReports` and an unnecessary
recovery.

**Verdict:** if Phase 2 exposes runtime `configure()`, it is not ready. Either
remove/disable it for Phase 2 or implement the same bounded verify path as boot,
with stale-response protection. The plan below assumes the latter.

### D. WAKE/reset independence — supported only with independent pins

**Verified:**

- `SensorConfig` has per-sensor `csPin`, `intPin`, `resetPin` and `wakePin`
  (`src/BNO085Types.h:301-326`).
- `Esp32SpiHal::begin()` configures each sensor's pins and leaves its CS
  deasserted (`src/hal/Esp32SpiHal.cpp:42-64`).
- `prepareWrite()` uses only this sensor's WAKE and INT
  (`src/hal/Esp32SpiHal.cpp:151-191`); `pulseReset()` uses only this sensor's
  NRST (`:193-203`).
- `Sensor::startBoot()` pulses only its own reset pin, or sends a software reset
  when no pin is configured (`src/BNO085Sensor.cpp:163-174`).

**Gaps:**

- `prepareWrite()` returns `true` after the 2 ms wake timeout, so the write is
  attempted anyway (`src/hal/Esp32SpiHal.cpp:180-190`). On a board with PS0 tied
  high or a missing WAKE GPIO, Product ID and Set Feature can time out and trigger
  recovery instead of a clean send failure. This was a deliberate Stage 2
  fallback; decide the production policy.
- `pulseReset()` blocks for about 1 ms (`delay(kResetHoldMs)`) and runs outside
  the bus lock. It is bounded and acceptable for two sensors in one task; it is
  not coordinated with other sensors.
- `SensorConfig::resetGroup` is declared (`src/BNO085Types.h:306`) but never read
  in `src/` or `examples/`. Shared NRST is not implemented. The architecture's
  group-reset topology (`docs/ARCHITECTURE.md:406-415`) is future work.
- `onResetComplete()` after an unexpected reset calls `shtp_.reset()`, clears
  `intPending_` and moves directly to `StageSetFeature`
  (`src/BNO085Sensor.cpp:570-590`). That is correct for independent reset. With
  shared NRST, every sensor sees reset-complete and reconfigures concurrently;
  no group coordination exists.

**Verdict:** Phase 2 must use independent CS/INT/NRST/WAKE pins. Shared
reset/WAKE is a production/board decision, not a Phase 2 prerequisite.

### E. Scheduler/service budget — no global scheduler

**Verified:**

- `Sensor::update()` records its own elapsed time in `diag_.maxServiceUs`
  (`src/BNO085Sensor.cpp:182-211`).
- `serviceBus()` drains until INT drops, `maxTransfersPerVisit` is reached, or its
  own `serviceBudgetUs` is exceeded (`src/BNO085Sensor.cpp:236-297`). This is a
  good bounded per-sensor primitive.
- The loop checks `(hal_.timeUs() - nowUs) > manager_.serviceBudgetUs` after each
  transfer (`:296`).

**Gaps:**

- There is no `Manager`, no rotating cursor, no global `update()` budget, and no
  pending mask. The architecture's loop (`docs/ARCHITECTURE.md:358-388`) is
  unimplemented.
- The per-sensor budget is not a total-update bound. `startBoot()` can call
  `pulseReset()` (about 1 ms), and `advanceInit()` can call `setFeature()` →
  `prepareWrite()` (up to 2 ms), both outside the service loop. `emitStatusIfDue()`
  and inline output can also add time. During init/recovery, `Sensor::update()`
  can exceed `serviceBudgetUs` even for one sensor.
- With N sensors called in one loop, the worst-case loop time is approximately
  N × (per-sensor budget + init/status/output work) plus blocking waits. At two
  sensors and 100 Hz this is likely acceptable; at 20 sensors the documented 2 ms
  global budget cannot be met.
- `maxTransfersPerVisit = 3` (`src/BNO085Types.h:345`) means a backlogged sensor
  is revisited only after every other sensor has had a turn. That is fair, but it
  can starve a high-rate sensor under a burst unless the cursor and pending mask
  are implemented carefully.
- Output is emitted inline from `onQuaternion()`
  (`src/BNO085Sensor.cpp:549-568`) and from status/error paths. It is outside the
  bus lock (after `endRead()`), which is correct, but a slow sink still lengthens
  that sensor's service and therefore the loop. There is no aggregator/drain
  queue (`docs/ARCHITECTURE.md:204-222`).

**Verdict:** the per-sensor budget is a usable building block, but Phase 2 needs a
global scheduler, a rotating cursor and a stuck-INT counter. This is the largest
implementation gap after the Manager itself.

### F. Output protocol — highest-risk correctness issue

**Verified:**

- `BinaryEncoder` has no sensor state; every field is passed in
  (`src/output/BinaryEncoder.h:14-16`). The encoder itself is reusable.
- Frame layout, CRC and sequence consumption are correct for one encoder
  (`src/output/BinaryEncoder.cpp:26-103`; `docs/API.md:365-389`).
- The sink capacity check happens before the write, so a full sink drops a whole
  frame rather than emitting a partial one (`src/output/BinaryEncoder.cpp:62-103`).

**Problem:**

- Each `Sensor` constructs its own `BinaryEncoder` (`src/BNO085Sensor.h:104`,
  `src/BNO085Sensor.cpp:18`, `:75`). Each encoder has its own `sequence_` starting
  at 0 (`src/output/BinaryEncoder.cpp:11`, `:19-24`, `:48`).
- All sensors may share one `ManagerConfig::output` sink
  (`src/BNO085Types.h:336`, `src/BNO085Sensor.cpp:63-75`). The result is a single
  byte stream with interleaved frames from two independent 16-bit sequence
  counters.
- A host that follows the documented "sequence gaps are loss" rule sees
  backward jumps and false gaps. Sensor identity is in the payload (current
  record types start with `sensorId`), so demultiplexing is possible, but the
  frame sequence is no longer a stream sequence.
- `Sensor::begin()` emits `Hello(1, ...)` per sensor
  (`src/BNO085Sensor.cpp:116-118`; `src/output/BinaryEncoder.cpp:105-115`). With
  two sensors the host receives two startup `Hello` frames, each claiming
  `sensorCount=1`, instead of one manager `Hello` for the whole system.
- `writeManagerDiagnostics()` exists (`src/output/BinaryEncoder.cpp:180-195`) but
  is never called. There is no manager-level record or aggregate output
  statistics.
- The approved architecture assigns the output frame sequence to exactly one
  `BinaryEncoder` and the sink to a single writer
  (`docs/ARCHITECTURE.md:235-285`). The implementation violates that ownership
  table.

**Verdict:** this is the highest-risk issue because it is silent and affects every
frame, not just startup. Resolve it before Phase 2 enables binary output on more
than one sensor. A text-only bench prototype is not blocked by it.

## Findings, ranked

| ID | Severity | Finding | Evidence | Classification |
|---|---|---|---|---|
| P2-01 | High | No `Manager`/scheduler implementation; no ownership, validation or round-robin loop. | `src/` has no manager; `docs/API.md:298-318`; `docs/ARCHITECTURE.md:358-388` | Required before Phase 2 |
| P2-02 | High | Per-sensor `BinaryEncoder` on one sink breaks the global frame sequence and emits one `Hello` per sensor. | `src/BNO085Sensor.h:104`; `src/BNO085Sensor.cpp:18`, `:75`, `:116-118`; `src/output/BinaryEncoder.cpp:11`, `:48`, `:105-115` | Required before Phase 2 if binary output is used; otherwise disable it |
| P2-03 | High | No cross-sensor pin/bus validation; duplicate CS/INT/RST/WAKE or mismatched bus config is accepted. | `src/BNO085Sensor.cpp:40-57`; `src/hal/SpiBusManager.cpp:20`; unused `Status::DuplicatePin` | Required before Phase 2 |
| P2-04 | Medium-High | Runtime `configure()` does not arm or verify the feature response and commits the requested interval. | `src/BNO085Sensor.cpp:519-534`; `src/sh2/Sh2Client.cpp:449-461` | Required before Phase 2 if `configure()` is exposed; otherwise before production |
| P2-05 | Medium | Get-feature/command responses are matched only by report/command ID; no epoch/sequence guard and no explicit retry. | `src/sh2/Sh2Client.cpp:210-215`, `:236-259`, `:491-527` | Required before Phase 2 (pairs with P2-04) |
| P2-06 | Medium | Only per-sensor service budget; no global `update()` budget/cursor; blocking wake/reset sits outside the budget. | `src/BNO085Sensor.cpp:182-211`, `:236-297`; `src/hal/Esp32SpiHal.cpp:151-203` | Required before Phase 2 (Manager); scale hardening before production |
| P2-07 | Medium | `SpiBusManager` has no owner check; `endTransaction()` trusts the caller's CS pin. | `src/hal/SpiBusManager.cpp:180-197` | Required before production/multi-task; optional for two-sensor single-task |
| P2-08 | Medium | `busTimeoutUs` (2 ms) is shorter than the worst-case 512-byte transfer at 1 MHz (~4.1 ms); no documented single-task constraint. | `src/BNO085Types.h:346`; `src/BNO085Config.h:17-19` | Required before production/multi-task; document now |
| P2-09 | Medium | `resetGroup` is unused; shared NRST/WAKE is neither implemented nor validated. | `src/BNO085Types.h:306`; `docs/ARCHITECTURE.md:406-415` | Required before production/board sharing; Phase 2 uses independent pins |
| P2-10 | Low | Advertisement Info line lacks the sensor ID. | `src/sh2/Sh2Client.cpp:60-62` | Required before Phase 2 |
| P2-11 | Low | `prepareWrite()` returns `true` after the 2 ms wake timeout; the write is attempted anyway. | `src/hal/Esp32SpiHal.cpp:180-190` | Required before production; optional Phase 2 with known-good wake |
| P2-12 | Low | The 2 ms wake wait and 250 ms feature-apply window are compile-time constants. | `src/hal/Esp32SpiHal.cpp:9`; `src/BNO085Sensor.cpp:12` | Required before production/scaling; optional Phase 2 |
| P2-13 | Low | Output and diagnostics are emitted inline from the report path; no aggregator/drain and no manager diagnostics. | `src/BNO085Sensor.cpp:549-568`; `src/output/BinaryEncoder.cpp:180-195` | Required before production/Phase 3; optional Phase 2 text |
| P2-14 | Info | Unused public surface/config: `getFeature()`, `writeManagerDiagnostics()`, `Sensor::get()`, `resetGroup`, `allowGrvFallback`, extra reports. | `src/sh2/Sh2Client.h:67`; `src/output/BinaryEncoder.cpp:180-195`; `src/BNO085Sensor.cpp:485-489`; `src/BNO085Types.h:306`, `:310` | Optional cleanup / Phase 3 |
| P2-15 | Info | `Esp32SpiHal` stores raw pointers to caller-owned `ManagerConfig`/`SensorConfig`; lifetime must be documented and the Manager must own stable copies. | `src/hal/Esp32SpiHal.h:39-42` | Required before Phase 2 design |
| P2-16 | Info | No multi-sensor host test and no physical two-sensor evidence. | `test/native/test_main.cpp`; Stage 2 report | Required before Phase 2 exit |

No blocking defect was found in the shared-bus or per-sensor state machinery
itself. The blockers are above it: orchestration, validation and output identity.

## Follow-up classification (Stage 2 items)

| Stage 2 finding / observation | Classification | Phase 2 action |
|---|---|---|
| Advertisement Info line omits `sensorId_` | **Required before Phase 2** | Add `s%u` (P2-10). |
| Wake timing logged at Info on every write | **Optional** | Keep for bench evidence; use Debug or a non-blocking sink in production. |
| Comment says "one line per boot" but logs every channel-0 payload | **Optional** | Wording/edge-case cleanup. |
| Runtime `configure()` does not arm `expectFeatureResponse()` | **Required before Phase 2** if `configure()` is exposed; otherwise before production | Implement the bounded verify path or disable the API (P2-04). |
| `prepareWrite()` returns `true` after wake timeout | **Required before production**; optional Phase 2 | Decide clean-failure vs best-effort policy (P2-11). |
| Feature response matched only by report ID; no stale guard or retry | **Required before Phase 2** | Add generation/epoch matching and one explicit retry (P2-05). |
| 2 ms wake wait and 250 ms feature window hard-coded | **Required before production/scaling**; optional Phase 2 | Make configurable (P2-12). |
| `getFeature()` unused | **Optional** | Remove, or use it for the explicit retry. |
| RV accuracy `unreliable` while stationary | **Required before accuracy claims**, not a Phase 2 code blocker | Motion/calibration test later. |
| Blocking `d` diagnostic print drops one sample | **Optional / acceptable** | Document; use the binary path with back-pressure for production. |
| No soak, fault-injection, output-loss-under-load, recovery-under-load or multi-sensor test | **Required before Phase 2 exit** (multi-sensor); **required before production** (soak/fault) | P1 hardware plan below. |
| Shared bus not exercised with more than one physical sensor | **Required before Phase 2 exit** | P1 hardware plan below. |
| Multi-sensor log attribution incomplete | **Required before Phase 2** | P2-10 and a log-line audit. |

## Prioritized implementation plan

Each P0 step is software-only and host-testable before hardware is touched. P1 is
the physical two-sensor validation. P2 is production/scaling hardening. The
dependency order is:

```
P0-1 (Manager + validation) ──► P0-2 (scheduler) ──► P1 (two-sensor hardware)
        │
        └──────────────────────► P0-3 (single output writer) ──► P1 binary mode

P0-4 (runtime configure) is independent; P0-5 (diagnostics) follows P0-2/P0-3.
```

### P0-1 — Manager ownership and cross-sensor validation

**Why first:** every later step needs one owner for the bus, the sensor table, the
configs and the output stream. The status/error codes for the missing checks
already exist (`Status::DuplicatePin`, `Status::NoSensors`,
`ErrorCode::DuplicatePin` in `src/BNO085Types.h` / `.cpp`), which confirms the
validation layer was designed but not built.

**Files:**

- `src/BNO085Manager.h`, `src/BNO085Manager.cpp` (new).
- `src/BNO085Multi.h` (include the manager).
- `src/BNO085Sensor.h/.cpp` (only if the Manager owns a fixed sensor array and
  `Sensor` must become default-constructible/attachable).
- `src/hal/Esp32SpiHal.h/.cpp` (only if the Manager owns fixed HAL storage).
- `test/native/test_main.cpp`, `test/native/mock_hal.h` (new tests).

**Changes:**

1. `Manager` owns one `ManagerConfig` copy, a `SensorConfig[kMaxSensors]` copy,
   one `SpiBusManager`, and the sensor/HAL objects. Do not store pointers to
   caller-owned configs unless the API documents that the caller must keep them
   alive; P2-15 shows the current HAL already has that hazard.
2. `begin(cfg, configs, count)` validates, in this order:
   - `count == 0` → `Status::NoSensors`; `count > kMaxSensors` →
     `Status::InvalidConfig`;
   - every `csPin >= 0`; duplicate CS → `Status::DuplicatePin`;
   - duplicate `intPin`, `resetPin` or `wakePin` when `>= 0` →
     `Status::DuplicatePin`;
   - any sensor pin equal to `sckPin`/`misoPin`/`mosiPin` when those are `>= 0`
     → `Status::DuplicatePin`;
   - `report == Report::RotationVector`; `reportsValid()`; interval at least
     `kMinIntervalUs`; reject or explicitly document `extraCount > 0` (not
     supported in Phase 2);
   - `resetGroup` consistency: the same physical reset pin with different groups
     is invalid; the same group with different pins is invalid until group reset
     is implemented;
   - `emitBinaryFrames && output == nullptr` → `Status::OutputUnavailable` or the
     current warn-and-disable behavior, but decide once;
   - the sensor index is assigned by the Manager (`0..count-1`), never supplied by
     the caller.
3. Initialize the bus once (`SpiBusManager::begin(...)`) before constructing the
   per-sensor HALs, then start each sensor. If a sensor fails, call `end()` on the
   already-started sensors and return the failing index in `Status::sensorId`.
4. `end()` order: sensors first, bus last. Make it idempotent.
5. Add `count()`, `sensor(i)`, `config(i)` and manager diagnostics accessors.

**Host tests (must fail on the current tree, pass after):**

- `manager_rejects_duplicate_cs`
- `manager_rejects_duplicate_int_reset_wake`
- `manager_rejects_bus_pin_reuse`
- `manager_rejects_zero_and_oversize_count`
- `manager_assigns_indices`
- `manager_copies_config` (mutate the caller's config after `begin`; sensor
  behavior must not change)
- `manager_partial_start_cleanup` (second sensor fails; first is ended)

**Acceptance:**

- All existing 63 cases / 449 checks still pass.
- `examples/01_SingleSensor` compiles unchanged and its single-sensor output is
  byte-identical for N=1.
- Static analysis and the ESP32-S3 build remain clean; record flash/RAM deltas.

**Risks:** `Sensor` and `Esp32SpiHal` are not default-constructible today. Choose
one of these and document it:

- one allocation at `begin()` (`new Sensor(hal)` per sensor, freed in `end()`), or
- a default constructor + `attach(IHal&)` for `Sensor`, and a default/init path
  for `Esp32SpiHal`, so fixed arrays can be used with no heap.

Do not add per-report allocation. If the `Sensor` reference member is changed to
a pointer, that is a mechanical but baseline-touching change; keep the existing
constructor and tests intact.

### P0-2 — Round-robin scheduler and global budget

**Files:** `src/BNO085Manager.*`, `src/BNO085Sensor.h/.cpp`,
`test/native/test_main.cpp`.

**Changes:**

1. Add `Sensor::update(uint32_t budgetUs)` with a default equal to
   `manager_.serviceBudgetUs`, so the existing single-sensor call site compiles
   unchanged. Use the smaller of the passed budget and the configured budget in
   the `serviceBus()` loop.
2. Add budget checks after `advanceInit()`, `checkSilence()` and
   `emitStatusIfDue()`. A blocking `pulseReset()`/`prepareWrite()` cannot be
   preempted; account for its worst case in the Manager's init-phase budget, or
   make those operations non-blocking in P2.
3. `Manager::update()`:
   - snapshot pending sensors (`intAsserted()` or a future pending mask);
   - start at `cursor_`, visit each pending sensor once;
   - call `sensor.update(remainingBudget)`;
   - stop when `timeUs - start >= serviceBudgetUs`;
   - advance `cursor_` unconditionally, including on failure or skip;
   - keep a stuck-INT counter after three consecutive visits with INT still
     asserted;
   - update `maxUpdateUs` and manager counters.
4. Call the output drain after the sensor loop, not inside it (P0-3).
5. Expose `maxUpdateUs`, `busBusy`, `queueDrops`, `sensorCount` and
   `streamingCount` in manager diagnostics.

**Host tests:**

- Two mock HALs: both are serviced over K calls; the visit order rotates; total
  elapsed stays within the budget.
- Sensor 0 with a permanently asserted INT does not prevent sensor 1 from being
  serviced.
- Sensor 1 with no data does not consume the whole budget.
- 20 mock HALs: every sensor is visited within a bounded number of calls; the
  budget is respected.
- Per-sensor report counts remain independent.

**Acceptance:** the existing single-sensor suite still passes; the new scheduler
tests prove fairness and the global bound; `maxUpdateUs` is recorded.

### P0-3 — Single output writer and stream identity

**Files:** `src/output/BinaryEncoder.*`, `src/BNO085Sensor.h/.cpp`,
`src/BNO085Manager.*`, `test/native/test_main.cpp`.

**Recommended design:** move the `BinaryEncoder` instance to the Manager (or a
manager-owned `OutputWriter`). `Sensor` stops writing frames directly and instead
hands a record to the manager, for example a `Record`/callback interface set at
`begin()`. The Manager owns the single sequence counter, the single `Hello`, the
periodic `ManagerDiagnostics`, and the sink.

**Changes:**

1. Add a `Record`-like delivery path from `Sensor` to `Manager` for quaternion,
   status, init-result and error events. Keep the existing `Diagnostics` and
   `latest_` accessors.
2. Emit exactly one `Hello(count, version, tBootUs)` before starting sensors.
3. Emit one periodic `ManagerDiagnostics` frame; keep per-sensor `SensorStatus`,
   `InitResult` and `Error` frames tagged with the sensor ID.
4. Preserve the v1 frame layout, payload sizes, CRC and `sequence` semantics.
   For N=1 the byte stream should be identical to today's single-sensor output.
5. If a full Sensor refactor is judged too risky for Phase 2, the only acceptable
   fallback is a protocol v2 change that adds `sensorId` to the frame header and
   defines per-sensor sequence lanes. Do not ship two independent v1 sequences on
   one sink.

**Host tests:**

- Two sensors produce exactly one `Hello` with `sensorCount=2`.
- Frame sequence increments by exactly 1 per frame, modulo 65536, across both
  sensors.
- Every frame's payload `sensorId` matches its source; a sensor-0 report never
  appears under sensor 1.
- CRC is valid for every frame; no partial frame is emitted.
- Single-sensor golden frame test remains unchanged.

**Acceptance:** a host parser reconstructs both streams with correct IDs and a
single monotonic sequence; the existing encoder tests still pass.

### P0-4 — Runtime reconfiguration hardening

**Files:** `src/BNO085Sensor.cpp`, `src/sh2/Sh2Client.h/.cpp`,
`test/native/test_main.cpp`.

**Changes:**

1. `Sensor::configure()`:
   - require `StageStream`, `Report::RotationVector`, interval >=
     `kMinIntervalUs`;
   - send Set Feature;
   - arm `expectFeatureResponse()` with a configurable apply window;
   - enter a bounded `StageReconfigure` (or reuse the Get Feature stage) that
     waits for the `0xFC`;
   - update `cfg_.intervalUs` and `diag_.grantedIntervalUs` only after a valid
     response with a sane granted interval;
   - on timeout or hub error, restore the previous interval, report the error,
     and either retry once or start the normal recoverable path.
2. `Sh2Client`:
   - add a `featureGeneration_` (or request epoch) captured when the wait is
     armed and checked in `handleGetFeatureResponse()`;
   - reject a response whose generation is stale, even if the report ID matches;
   - reject a command response whose sequence echo does not match the pending
     command, not merely log it;
   - optionally use `getFeature()` for one explicit retry after a short delay.
3. `checkSilence()` must use the granted interval, not the requested interval.

**Host tests:**

- `configure` does not change `cfg_.intervalUs` until the `0xFC` arrives.
- A stale `0xFC` from a previous configure is ignored.
- A timeout leaves the old interval and reports a bounded error.
- A granted interval different from the requested one updates diagnostics and the
  silence window.
- A hub error produces a bounded rebuild, not a stuck state.
- The boot path remains unchanged.

### P0-5 — Diagnostics and logging

**Files:** `src/sh2/Sh2Client.cpp`, `src/BNO085Sensor.cpp`,
`src/BNO085Manager.*`.

**Changes:** add `s%u` to the advertisement line; audit every log line that can
occur with N sensors; add manager-level counters; ensure `ManagerDiagnostics`
uses manager values, not a single encoder's local stats.

**Acceptance:** compile, log grep, and a two-sensor text run where every line is
attributable.

### P1 — Two-sensor physical validation (hardware)

**New example:** `examples/02_TwoSensors/02_TwoSensors.ino`.

**Wiring:**

- Shared SCK/MISO/MOSI.
- Independent CS, INT, NRST and WAKE per sensor.
- PS0 and PS1 HIGH at reset for SPI mode; PS0/WAKE must be a GPIO per sensor (the
  Stage 1 finding: with PS0 tied HIGH, writes are not accepted once the hub is
  idle).
- Common ground; 3.3 V rail sized for both boards; decoupling at each board;
  optional series resistors at the MCU for 3 MHz bring-up.
- Start at 1 MHz; raise to 3 MHz only after the logic-analyser trace is clean.

**Sequence:**

1. Text output only; no binary frames. Validate boot, identification, 100 Hz
   streaming and per-sensor diagnostics.
2. Enable binary output only after P0-3; validate the single `Hello`, monotonic
   sequence and sensor IDs.
3. Run the PLAN Phase 2 acceptance criteria.

**Acceptance criteria (from `docs/PLAN.md:69-81`):**

1. Both sensors reach `Streaming` and hold 100 Hz for 30 minutes; no
   host-attributable sequence gaps.
2. Rotating sensor 0 changes only sensor 0's quaternion stream; sensor 1 is
   unaffected (verified visually and by PC-side correlation).
3. Logic-analyser trace: exactly one CS low per transaction, no overlapping CS
   assertions, one continuous CS per SHTP transfer.
4. Unplug sensor 1: sensor 0 keeps streaming; reconnect recovers sensor 1 only.
5. `spiErrors`, `busTimeouts`, `badFrag`, `oversize`, `seqGaps`, `sh2Timeouts` stay
   zero in steady state.
6. `maxUpdateUs` stays within the configured budget; no sensor starves.
7. Binary mode: one `Hello` with `sensorCount=2`, monotonic frame sequence,
   correct `sensorId`, valid CRC.

**Fault injection (can start in P1, complete before production):** missing sensor
at boot, stuck INT, reset one sensor mid-run, corrupt/oversized SHTP packet,
output sink full, one sensor power-cycled.

### P2 — Production and scaling hardening

- `SpiBusManager`: verify `endTransaction()` ownership; make `busTimeoutUs` at
  least the worst-case transfer time; document or enforce the single-task
  contract; decide how reset/WAKE interact with the bus lock.
- Implement shared reset groups (`resetGroup`) or remove the field. Group reset
  must re-initialize every member and must not leave another member mid-transfer.
- Make `wakeWaitUs`, `featureApplyTimeoutUs`, `busTimeoutUs` and the status
  interval configurable; decide the wake-timeout failure policy.
- Add the aggregator/drain queue and per-sensor lanes; drain outside the bus lock;
  account for sink back-pressure; remove inline output from the report path.
- Add a 20-instance mock test for fairness, budget and RAM; measure flash/RAM;
  validate 3 MHz signal integrity, power and ground.
- Finish the PC parser: sensor demultiplexing, per-sensor gap/duplicate checks,
  timestamp monotonicity, manager diagnostics.
- Production soak and fault-injection campaign.

## Acceptance gates and baseline regression proof

| Gate | Proof |
|---|---|
| Approved single-sensor baseline | Keep `01_SingleSensor` unchanged. Run the existing 63 cases / 449 checks, static analysis and the ESP32-S3 build; require 0 failures and no new warnings. For N=1, the P0-3 output must be byte-identical to the current stream. |
| Manager validation | New negative tests must fail against the current tree (red) and pass after P0-1. |
| Scheduler | Two-sensor and 20-sensor mock-clock tests prove rotation, fairness, budget and no starvation. |
| Output identity | One `Hello`, monotonic global sequence, correct sensor IDs, CRC valid; single-sensor golden frames unchanged. |
| Runtime configure | Stale/timeout/granted-interval tests; boot path unchanged. |
| Physical Phase 2 | The seven criteria above plus the fault-injection matrix. |
| Regression | No change to `ShtpTransport` continuous-CS behavior; no change to SHTP/SH-2 sequence semantics; no change to the v1 frame layout. |

**Regression strategy:** add tests before changing behavior; keep the old
single-sensor path callable; run the host suite and static analysis after every
P0 step; re-run the Stage 2 single-sensor capture after P0-1/P0-2 to prove the
baseline did not move; only then start P1.

## Risks and dependencies

| Risk | Impact | Mitigation | Depends on |
|---|---|---|---|
| Manager ownership/API design (heap vs fixed storage, config lifetime) | Rework across all P0 steps | Decide in P0-1; keep `Sensor`'s existing constructor or add a narrow `attach`; no per-report allocation | — |
| Output refactor touches the approved single-sensor path | Baseline regression | Golden-frame test for N=1; keep v1 layout; implement P0-3 behind the Manager, not inside `ShtpTransport` | P0-1 |
| `Sensor::update()` can exceed its budget during boot/recovery | Scheduler misses the global bound | Account for `pulseReset`/`prepareWrite` in the init budget; make them non-blocking in P2 | P0-2 |
| Lock timeout shorter than a legal 512-byte transfer | Spurious bus errors under contention | Recompute `busTimeoutUs`; document single-task; add a test with a slow mock transfer | P2 |
| Shared NRST/WAKE on the carrier board | One reset disturbs both sensors | Phase 2 uses independent pins; implement groups later; document the wiring requirement | P1 board design |
| Pin budget on ESP32-S3 | Cannot give every sensor CS+INT+RST+WAKE | Prioritize CS+INT+RST; use PS0/WAKE carefully; document polling/no-reset options | P1 |
| Stale SH-2 responses | Wrong interval/product accepted silently | Generation/epoch guard + one retry; host tests | P0-4 |
| Output back-pressure under load | Dropped frames, apparent loss | Single writer, capacity check, manager counters, PC-side validation | P0-3/P2 |

## Read-only confirmation

This review did not edit source, tests, examples, docs, wiring or firmware; did not
stage, commit, push, reset, check out or discard anything; did not flash a board;
and did not run a physical test. The only intentional change is this `output.md`
appendix. The Stage 2 review and its evidence above are preserved verbatim.

## Commands run for this review

```
git status --porcelain
git log --oneline -12
git diff --stat 60aef72..HEAD
git diff --name-status 60aef72..HEAD
rg / Select-String over src/, examples/, test/native/, docs/
```

No build, static-analysis or hardware command was run for this Phase 2 review.
The Stage 2 evidence in the section above remains the latest executed evidence.

## Final state

After this appendix, `git status` shows only `M output.md`; `git diff --stat`
shows only that file; `git diff --check` is clean. No implementation file changed.

---

# Phase 2 Architecture Readiness Review

## Assessment round 2 — expanded scope

> This is a second, independent pass appended after the round-1 Phase 2 review
> above. Round 1 is preserved unchanged and remains valid. This round adds
> empirical two-instance host evidence, measured object sizes and memory
> arithmetic, SPI bandwidth calculations, a diagnostics/observability review, and
> the verdict taxonomy requested for this pass.

| Item | Value |
|---|---|
| Review date | 2026-11-29 |
| Repository HEAD | `5824dc3` — `Update output.md` |
| Source baseline | `60aef72` (Stage 2). `git diff --name-status 60aef72..HEAD` still shows only `M output.md`. |
| Working tree at start | Clean (`git status --porcelain` empty). |
| Scope | Two-sensor Phase 2 readiness across all seven requested areas. |
| Changes | Documentation only, this appended section. |

## 1. Executive verdict

**READY WITH BLOCKERS.**

The per-sensor architecture is genuinely multi-instance: there is no mutable
static or global state in `src/`, each `Sensor` owns its own SHTP transport, SH-2
client, output encoder, buffers, sequence numbers and recovery state, and the
shared SPI bus manager serialises transactions correctly for a single-task loop.
A host probe with two live `Sensor` objects on one shared sink booted both to
`Streaming` and produced independent per-sensor counters (evidence below).

It is **not** ready to connect a second physical sensor without specific changes,
because three things are missing above the per-sensor layer:

1. nothing validates that the two sensors' CS/INT/NRST/WAKE pins and bus configs
   are distinct (B-1);
2. the binary output stream has no single owner, so two sensors emit two
   independent frame sequences and two `Hello` frames into one sink (B-2);
3. the diagnostics needed to satisfy the Phase 2 acceptance criteria are partly
   unattributed or never populated (B-3, B-4).

None of these requires reworking the HAL or the SHTP/SH-2 core. All are
incremental, host-testable changes. The blockers are in orchestration,
validation and observability, not in the protocol engine.

## 2. Blocking findings (before the second sensor is connected)

### B-1 — No cross-sensor pin or bus validation

- **Severity:** High (physical correctness).
- **Location:** `Sensor::begin()` (`src/BNO085Sensor.cpp:40-57`),
  `SpiBusManager::begin()` (`src/hal/SpiBusManager.cpp:17-45`).
- **Evidence:** `begin()` validates only this sensor's own `csPin`, report type,
  interval and SPI clock. Two sensors with the same `csPin`, `intPin`,
  `resetPin` or `wakePin` are accepted. `SpiBusManager::begin()` returns `Ok` on a
  second call without comparing pins, clock or timeout, so a second
  `ManagerConfig` is silently ignored. `Status::DuplicatePin` and
  `ErrorCode::DuplicatePin` exist (`src/BNO085Types.h:105`,
  `src/BNO085Types.h:84`) but are never returned.
- **Why it matters:** a duplicated CS pin asserts both devices at once and drives
  two push-pull MISO outputs onto one line; a duplicated NRST resets a sensor the
  application believes is independent. This is a wiring-class fault that the
  library currently cannot detect, and it is exactly the class of error a
  two-sensor bring-up produces.
- **Action:** add one owner that validates the full sensor table before starting
  any device (duplicate CS, duplicate INT/RST/WAKE, sensor pin colliding with
  SCK/MISO/MOSI, index range, one bus config) and returns the failing index.
- **Code change now:** Yes — minimum viable `Manager`/validator (M1).

### B-2 — Binary output has no single writer; sequences and `Hello` collide

- **Severity:** High (silent data-identity corruption), conditional on binary
  output being enabled.
- **Location:** `src/BNO085Sensor.h:104`, `src/BNO085Sensor.cpp:18`, `:75`,
  `:116-118`; `src/output/BinaryEncoder.cpp:11`, `:48`, `:105-115`.
- **Evidence (static):** each `Sensor` constructs its own `BinaryEncoder`; each
  encoder has its own `sequence_` starting at 0; each `Sensor::begin()` emits its
  own `Hello`. `docs/ARCHITECTURE.md:235-285` assigns the output frame sequence
  to exactly one encoder and the sink to a single writer.
- **Evidence (empirical, this review):** two `Sensor` instances with two mock
  HALs and one shared sink produced:

  ```text
  frame 1 type=0x7F seq=0 len=10 payload0=1   <- Hello, sensorCount=1
  frame 2 type=0x7F seq=0 len=10 payload0=1   <- second Hello, sensorCount=1
  frame 3 type=0x01 seq=1 len=24 payload0=0
  frame 4 type=0x12 seq=2 len=16 payload0=0
  frame 5 type=0x01 seq=1 len=24 payload0=1
  frame 6 type=0x12 seq=2 len=16 payload0=1
  ```

  The global sequence is `0,0,1,2,1,2`: non-monotonic, with two startup `Hello`
  frames each claiming one sensor. CRCs are valid throughout, so the corruption
  is silent to a host that trusts the documented contract
  (`docs/API.md:385-387`).
- **Why it matters:** every frame is affected, not just startup. Any host-side
  gap/loss accounting is invalid for multi-sensor binary output.
- **Action:** move the encoder to the manager (one sequence, one `Hello`, one
  periodic manager record), or define a v2 header with `sensorId` and per-sensor
  sequence lanes. Until then, disable binary output for the two-sensor bench run.
- **Code change now:** Yes if binary mode is part of the first test; otherwise
  disable it in the example (M2).

### B-3 — Advertisement log line omits the sensor ID

- **Severity:** Medium (diagnosis, not control).
- **Location:** `Sh2Client::onAdvertisement` area, `src/sh2/Sh2Client.cpp:60-62`.
- **Evidence:** the Info line that reports the advertisement has no `s%u`
  prefix, while every other sensor-scoped line in `BNO085Sensor.cpp` and
  `Sh2Client.cpp` uses one.
- **Why it matters:** with two sensors booting at once, the only line that proves
  which device answered first cannot be attributed. It also breaks any
  screen-scrape validation of the boot sequence.
- **Action:** prefix it with `s%u`, then audit every log call for an owner token.
- **Code change now:** Yes — one-line change (M3).

### B-4 — The bus/latency counters required by the acceptance criteria are dead

- **Severity:** Medium (verification cannot be performed).
- **Location:** `src/BNO085Types.h:211-215`; population in
  `src/BNO085Sensor.cpp:593-611`; `src/hal/SpiBusManager.h:51`.
- **Evidence:** `Diagnostics::csTransactions`, `spiTransfers`, `busTimeouts` and
  `transferBytes` are declared but never incremented anywhere in `src/`.
  `Diagnostics::spiErrors` is populated from SHTP RX/TX errors
  (`src/BNO085Sensor.cpp:603`), not from `SpiBusManager::busErrors_`, which is
  only readable by whoever holds the bus object (used by the hardware probe
  sketches, not by `Sensor` or any manager).
- **Why it matters:** `docs/PLAN.md:69-81` requires zero steady-state
  `spiErrors`, `busTimeouts`, `badFrag`, `oversize` and `seqGaps`. Two of those
  counters currently read zero by construction, so the criterion would pass
  vacuously and hide a real bus fault.
- **Action:** either wire the shared bus counters into the manager diagnostics, or
  remove the dead fields and add explicit bus counters that are actually
  incremented and surfaced.
- **Code change now:** Yes before the acceptance run (M3).

### B-5 — Runtime `configure()` is unsound and must stay out of the first test

- **Severity:** Medium-High.
- **Location:** `src/BNO085Sensor.cpp:519-534`; `src/sh2/Sh2Client.cpp:236-245`,
  `:413-447`.
- **Evidence:** `configure()` sends Set Feature, then immediately writes
  `cfg_.intervalUs` to the requested value and returns. It does not arm
  `expectFeatureResponse()`, does not wait for the hub's `0xFC`, and does not
  update `grantedIntervalUs`. The subsequent `0xFC` is counted as unsolicited.
  `handleGetFeatureResponse()` matches only `report[1] == featureId_`, so a stale
  response for the same report can satisfy a later wait. `checkSilence()` uses
  `cfg_.intervalUs`, so a rejected or clamped request can cause a false
  `Degraded`/`NoReports` and an unnecessary recovery.
- **Why it matters:** the boot path is correct because it arms the wait
  (`src/BNO085Sensor.cpp:341-377`); only the runtime path is unprotected. A
  false recovery during a two-sensor run looks exactly like a shared-bus fault
  and would mislead the Phase 2 investigation.
- **Action:** for the bench test, do not call `configure()`; set the interval in
  `SensorConfig`. Before Phase 2 exit, give it the same bounded verify path as
  boot, with a request generation and a stale-response guard.
- **Code change now:** No if the example never calls it; Yes before exposing it.

## 3. Non-blocking findings (important, do not block first contact)

- **N-1 — No global scheduler.** Only `Sensor::update()`'s per-sensor budget
  exists (`src/BNO085Sensor.cpp:296`). A sequential app loop is adequate for two
  sensors; a manager-owned round-robin with a rotating cursor, pending mask and
  global budget is required before Phase 2 exit and for 20 sensors. The budget is
  checked *after* each transfer, so one legal 512-byte transfer can overshoot
  `serviceBudgetUs` to ~4.1 ms at 1 MHz.
- **N-2 — INT does not block, init can.** `update()` services only when INT is
  asserted and otherwise returns; it never waits for a report. The blocking
  segments are `prepareWrite()` (up to 2 ms, `src/hal/Esp32SpiHal.cpp:180-190`)
  and `pulseReset()` (~1 ms, `:193-203`), both outside the service-budget loop.
  During init/recovery one sensor can delay the other by ~3 ms, under one 10 ms
  report period, so it cannot by itself drop a 100 Hz report — but it does exceed
  the 2 ms budget and must be accounted for by the scheduler.
- **N-3 — Stale-command association.** `handleCommandResponse()` logs a
  sequence-echo mismatch but does not reject it
  (`src/sh2/Sh2Client.cpp:210-215`). Latent today because Set Feature completes on
  send; becomes reachable with repeated configuration.
- **N-4 — Bus ownership is unverified.** `endTransaction(csPin)` never compares
  the passed pin with `activeCsPin_` (`src/hal/SpiBusManager.cpp:180-197`), and
  `begin()` accepts a mismatched second bus config. Harmless in the current
  single-task code; a HAL bug or second task could deassert the wrong CS.
- **N-5 — Lock timeout shorter than a legal transfer.** `busTimeoutUs` = 2000 µs
  (`src/BNO085Types.h:346`) versus a worst-case 512-byte transfer at 1 MHz of
  ~4.1 ms. No contention exists in a single-task loop; document the constraint or
  raise the bound before multi-task use.
- **N-6 — Wake timeout returns success.** `prepareWrite()` continues after the
  2 ms wake timeout and the write is attempted anyway. Deliberate Stage 2
  fallback; decide the production policy (clean failure vs best effort).
- **N-7 — Timing constants are hard-coded.** 2 ms wake wait
  (`src/hal/Esp32SpiHal.cpp:9`) and 250 ms feature-apply window
  (`src/BNO085Sensor.cpp:12`). Move into `ManagerConfig` for scaling/tuning.
- **N-8 — `resetGroup` is inert.** Declared at `src/BNO085Types.h:306`, never
  read. Shared NRST is neither implemented nor validated; the bench must use
  independent reset pins.
- **N-9 — Inline output, no drain.** Quaternion and status frames are written
  from the report path (`src/BNO085Sensor.cpp:549-568`). A slow sink lengthens
  that sensor's service and therefore the loop. No aggregator/drain queue exists.
- **N-10 — Config lifetime.** `Esp32SpiHal` stores `const ManagerConfig*` and
  `const SensorConfig*` (`src/hal/Esp32SpiHal.h:39-42`); configs must outlive the
  sensor. The manager must own stable copies.
- **N-11 — Unused surface.** `getFeature()`, `writeManagerDiagnostics()`,
  `Sensor::get()` (always false), `allowGrvFallback` and the extra-report array
  are unused. Remove or wire up; unused API invites false assumptions.

## 4. Resource analysis (measured sizes, calculated traffic)

Object sizes were measured on the host build (MSVC x64, `sizeof`, out-of-tree
probe). ESP32-S3 is 32-bit, so pointer-bearing structs will be slightly smaller;
treat the table as an upper bound and the 20-sensor total as an estimate.

| Object | Size | Notes |
|---|---:|---|
| `Sensor` | 1744 B | includes transport, SH-2, encoder, logger, diagnostics |
| `ShtpTransport` | 1040 B | of which 896 B are fixed buffers |
| — `rxTransfer_` | 512 B | `BNO085_RX_TRANSFER_BYTES` |
| — `rxPayload_` | 320 B | assembly buffer for the 272-byte advertisement |
| — `txTransfer_` | 64 B | Set Feature / command frames |
| `Sh2Client` | 144 B | product, pending command/feature, stats |
| `BinaryEncoder` | 120 B | one per sensor today |
| `Logger` | 16 B | 192-byte line buffer is stack, per call |
| `Diagnostics` | 176 B | counters only |
| `Quaternion` | 44 B | latest sample |
| `ManagerConfig` | 72 B | one shared copy |
| `SensorConfig` | 48 B | per sensor |

- **Per sensor:** ~1.7 KB object + 48 B config, dominated by the 896 B of SPI
  buffers. Nothing is heap-allocated in `src/`; a `grep` for
  `new|malloc|calloc|realloc|std::vector` finds no allocation.
- **Two sensors:** ~3.5 KB objects + ~96 B configs + 72 B manager config
  ≈ **3.7 KB**. Negligible against the 24,640 B baseline globals.
- **20 sensors:** ~34.9 KB objects + 960 B configs ≈ **36 KB** (≈33–35 KB on
  ESP32). Baseline globals 24,640 B would rise to roughly 60 KB of the 320 KB
  RAM budget (~19%), leaving ~267 KB. This fits, but it is an estimate; the
  scheduler mask static assertion caps the count at 32 for a reason
  (`src/BNO085Config.h:63-64`).
- **Stack:** one sequential update path; ~192 B per log call plus locals. Two
  sensors do not double stack use. Init and logging are the deepest paths;
  measure with `uxTaskGetStackHighWaterMark` on hardware rather than assuming.
- **Heap fragmentation:** none today; adding the manager with fixed arrays avoids
  it. Do not introduce per-report allocation.

**SPI traffic** (Rotation Vector, 14-byte payload, 4-byte SHTP header, one CS per
transfer, 18 B on the wire per report):

| Scenario | Reports/s | Bytes/s | Bus duty at 1 MHz | At 3 MHz |
|---|---:|---:|---:|---:|
| 1 sensor @ 100 Hz | 100 | 1.8 kB | 1.4% | 0.5% |
| 2 sensors @ 100 Hz | 200 | 3.6 kB | 2.9% | 1.0% |
| 20 sensors @ 100 Hz | 2000 | 36 kB | 28.8% | 9.6% |

Bandwidth is not the constraint at 20 sensors; **service time is**. At ~144 µs
of clocking plus ~50–100 µs of fixed per-transfer overhead, one report costs
roughly 0.2–0.25 ms. A full 20-sensor sweep is ~4–5 ms, which cannot fit the
documented 2 ms global budget every 10 ms period. Two sensors cost ~0.4–0.5 ms
per sweep and fit comfortably. These are byte-and-clock calculations, not
measurements.

## 5. Diagnostics and observability

Per-sensor state, counters and logs are structured for attribution: `s%u` is used
in `BNO085Sensor.cpp` and in most of `Sh2Client.cpp`, and `Diagnostics` is
per-instance. The gaps are:

1. the advertisement line has no sensor ID (B-3);
2. the bus/latency counters are never updated and the real bus error counter is
   not reachable from `Sensor::diagnostics()` (B-4);
3. there is no manager-level line (cursor, budget, `maxUpdateUs`, aggregate
   drops), because there is no manager;
4. periodic status is per sensor on its own timer, so N sensors produce N status
   frames per interval — fine, but it doubles the frame rate on a shared sink and
   must be counted in the output budget.

**Minimal format for the two-sensor test** (machine-parsable, one owner per
line):

```text
[   12.345] I init  s0 state=streaming granted=10000us req=10000us
[   12.346] I init  s1 state=streaming granted=10000us req=10000us
[   12.900] I mgr   n=2 streaming=2 cursor=1 maxUpdateUs=412 busErr=0 drops=0
[   13.010] W bus   cs-conflict s1 cs=10 owner=s0
```

Rules: every sensor-scoped line begins with `s<index>`; shared lines use `bus` or
`mgr`; log the granted interval, never only the requested one; report counters on
a slow cadence, never per report; include the bus error counter in the manager
line. Acceptance: a `grep` finds zero sensor-relevant lines without an owner
token.

## 6. 20-sensor scalability assessment

**Not ready, and not because of RAM.** The fixed per-sensor footprint (~1.7 KB)
fits 20 instances comfortably. The limits are elsewhere:

1. **No manager/scheduler.** Without a rotating cursor and pending mask there is
   no fairness mechanism; a backlogged or stuck sensor is revisited only after
   every other sensor, and `maxTransfersPerVisit = 3` bounds one visit but not
   the loop.
2. **Global budget is arithmetically infeasible at the current defaults.** A
   20-sensor 100 Hz sweep is ~4–5 ms against a 2 ms `serviceBudgetUs`, and one
   legal 512-byte transfer alone can take ~4.1 ms.
3. **Output identity has no owner.** Twenty encoders on one sink would produce
   twenty interleaved sequences and twenty `Hello` frames.
4. **No shared-reset topology.** `resetGroup` is inert, so a carrier board that
   ties NRST would reset every sensor with no coordinated re-init.
5. **No pin budget plan.** CS + INT + NRST + WAKE per sensor is 80 GPIOs at 20
   sensors, beyond any ESP32 variant; the design must define which signals are
   optional, polled, or shared before 20 is a real target.
6. **No aggregator/drain and no PC-side demultiplexer**, so sustained
   multi-sensor output has no back-pressure story and no verification tool.

The 20-sensor target is plausible structurally — per-sensor isolation and the
shared bus are correct — but it is not demonstrated, measured or scheduled.

## 7. Recommended minimum changes before Phase 2

Ordered; M1–M4 are the gate for connecting the second sensor, M5–M6 the gate for
Phase 2 exit.

| ID | Change | Files | Gate |
|---|---|---|---|
| M1 | Minimal manager/validator: one bus config copy, stable config copies, unique CS/INT/NRST/WAKE, bus-pin collision check, assigned indices, clean partial-start rollback | `src/BNO085Manager.*` (new), `src/BNO085Multi.h`, tests | Before 2nd sensor |
| M2 | Single output writer: one encoder/sequence/`Hello` in the manager, or a v2 header with per-sensor lanes; until then disable binary mode | `src/output/BinaryEncoder.*`, `src/BNO085Sensor.*`, manager | Before binary test |
| M3 | Diagnostics: add `s%u` to the advertisement line, wire real bus counters into manager diagnostics, add the manager status line | `src/sh2/Sh2Client.cpp`, `src/hal/SpiBusManager.*`, manager | Before 2nd sensor |
| M4 | `examples/02_TwoSensors`: shared bus, independent CS/INT/NRST/WAKE, text output, no `configure()`, no shared reset/WAKE | new example | Before 2nd sensor |
| M5 | Round-robin scheduler with global budget, rotating cursor, stuck-INT counter, fairness tests (2 and 20 mock HALs) | manager, `Sensor::update(budget)` | Phase 2 exit |
| M6 | Runtime `configure()` verify path: arm the feature wait, generation guard, granted interval, bounded error/retry; reject stale command echoes | `src/BNO085Sensor.cpp`, `src/sh2/Sh2Client.*` | Phase 2 exit (or keep API disabled) |

Keep the approved single-sensor path untouched: `Sensor`'s existing constructor,
the `01_SingleSensor` example, the v1 frame layout, and the continuous-CS
contract. For N=1 the M2 output must be byte-identical to today's stream; add a
golden-frame test before refactoring.

## 8. Suggested two-sensor validation sequence

1. **Host first.** Two mock HALs: both reach `Streaming`, counters stay
   independent, the output stream has one `Hello` and a monotonic sequence.
   Re-run the full suite (63 cases / 449 checks) and static analysis.
2. **Wiring check, unpowered.** Continuity and isolation: two distinct CS, two
   distinct INT, two distinct NRST, two distinct WAKE/PS0; PS1 HIGH at reset;
   common ground; no CS tied to another sensor's CS.
3. **Single sensor on the new harness.** Confirm the Stage 2 baseline still boots
   and streams at 100 Hz, 1 MHz, text output. This isolates harness faults from
   two-sensor faults.
4. **Add sensor 1.** Boot one device at a time first (hold the other in reset),
   then release both. Confirm both reach `Streaming` and hold 100 Hz for 30 min.
5. **Independence.** Rotate sensor 0 only; verify sensor 1's quaternion stream is
   unchanged. Repeat for sensor 1. Verify logs attribute every event.
6. **Bus trace.** Logic analyser: exactly one CS low per transaction, no
   overlapping CS, one continuous CS per SHTP transfer, mode 3, MSB first.
7. **Fault isolation.** Unplug sensor 1 mid-run: sensor 0 must keep streaming;
   reconnect and confirm only sensor 1 recovers. Repeat for sensor 0.
8. **Counters.** `spiErrors`, `busTimeouts`, `badFrag`, `oversize`, `seqGaps`,
   `sh2Timeouts` zero in steady state — valid only after M3 wires the counters.
9. **Binary mode, only after M2.** One `Hello` with `sensorCount=2`, monotonic
   global sequence, correct per-frame `sensorId`, valid CRC.
10. **Clock raise last.** Repeat 3 MHz only after the 1 MHz trace is clean.

## 9. Tests and builds run (actual results)

| Command | Result |
|---|---|
| `test\native\build_msvc.bat` | PASS — 63 cases, **449 checks, 0 failures** |
| `build\analyze_msvc.bat` | Exit **0**, no findings reported |
| `arduino-cli compile --fqbn esp32:esp32:esp32s3 --library . examples\01_SingleSensor` | Success — **327,274 B flash (24%)**, **24,640 B RAM (7%)** |
| Out-of-tree two-instance probe (mock HAL, shared sink) | Both `begin()` ok; both reached `streaming`; each decoded 1 report; captured **two `Hello` frames with `seq=0`** and duplicated per-sensor sequences `0,0,1,2,1,2` |

The probe was built and run in `%TEMP%` against the repository sources; it did not
create, modify or stage any repository file. It validates coexistence and
identity behavior, not timing or throughput, and its scripted sequence did not
capture a quaternion frame, so it does not prove sustained streaming.

`git status --porcelain` was empty at the start of this round and HEAD is
`5824dc3`. No build output was added to the repository.

## 10. Files inspected

`src/BNO085Sensor.h/.cpp`, `src/BNO085Types.h/.cpp`, `src/BNO085Config.h`,
`src/BNO085Multi.h`, `src/hal/SpiBusManager.h/.cpp`,
`src/hal/Esp32SpiHal.h/.cpp`, `src/hal/IHal.h`,
`src/shtp/ShtpTransport.h/.cpp`, `src/sh2/Sh2Client.h/.cpp`,
`src/sh2/Sh2Codes.h/.cpp`, `src/sh2/Sh2Reports.*`,
`src/output/BinaryEncoder.h/.cpp`, `src/output/OutputProtocol.h`,
`src/output/IOutputSink.h`, `src/output/ArduinoSink.h`, `src/diag/Logger.h/.cpp`,
`examples/01_SingleSensor/01_SingleSensor.ino`, `test/native/test_main.cpp`,
`test/native/mock_hal.h`, `test/hardware/01_HeaderProbe`,
`test/hardware/02_TransportDrain`, `README.md`, `docs/ARCHITECTURE.md`,
`docs/API.md`, `docs/PLAN.md`, `docs/PHASE1-NOTES.md`.

## 11. Limitations

- No physical hardware, no COM11 interaction, no wiring change, no flash, no
  logic-analyser capture, no 3 MHz run and no soak test were performed.
- The two-instance probe used a mock HAL; it proves state isolation and output
  identity behavior, not real bus timing or interrupt behavior.
- Object sizes are host (x64) measurements; ESP32-S3 figures are smaller and are
  labelled estimates, as are the bandwidth and service-time calculations.
- The 20-sensor total is arithmetic, not a build or a memory measurement.
- This round did not re-run the Stage 2 physical evidence; it remains as
  recorded above.

## 12. Read-only confirmation

No source, test, example, document or report file was modified. No build artifact
was added to the repository. Nothing was staged, committed, pushed, reset,
checked out or discarded. No firmware was flashed and no serial port was opened.
The only change is this appended `output.md` section.

---

## M1 Manager and Configuration Validator Implementation

Implementation date: 2026-12-04. Starting HEAD: `6d81fbb` (`Update output.md`).
Scope: Phase 2 M1 only. M2 (shared output/sequence/`Hello`), M3 (diagnostics),
M4 (two-sensor example), M5 (scheduler) and M6 (runtime `configure()`) were not
implemented.

### 1. Scope and constraints

The change adds a portable multi-sensor owner and a pure configuration validator.
It does not create a bus, construct `Esp32SpiHal`, schedule `update()`, own an
output stream, or change the single-sensor state machine. The application keeps
ownership of the `IHal` objects (and therefore the shared `SpiBusManager`) and
supplies them to `Manager::begin()`.

The single-sensor path was treated as frozen: `Sensor`'s constructor and
`begin()`/`end()`, `examples/01_SingleSensor`, `ShtpTransport`, `Sh2Client`,
`Esp32SpiHal`, `BinaryEncoder` and the v1 frame layout were not edited.

### 2. Files added and changed

| File | Change |
|---|---|
| `src/BNO085Manager.h` | New. `Manager` declaration, ownership rules, validation and start/end API. |
| `src/BNO085Manager.cpp` | New. Validation, owned configuration copies, `Sensor` allocation, ordered start, partial-start rollback, idempotent `end()`. |
| `src/BNO085Multi.h` | Include `BNO085Manager.h` from the umbrella header. |
| `test/native/mock_hal.h` | Add `beginResult`, `beginCalls`, `endCalls`; `clear()` resets them. |
| `test/native/test_main.cpp` | Add the manager fixture, the managed-boot driver and 15 manager test functions (14 requested categories plus cross-role reuse). |
| `test/native/build_msvc.bat` | Compile `src\BNO085Manager.cpp` in the host suite. |
| `test/native/build_gcc.sh` | Compile `src/BNO085Manager.cpp` in the GCC host script. |
| `build/analyze_msvc.bat` | Compile `src\BNO085Manager.cpp` for static analysis. This path is covered by `.gitignore` (`build/`), so the edit is local-only and is not a tracked repository change. |
| `docs/API.md` | Replace the Phase 2 manager sketch in §3 with the implemented M1 subset: ownership, validation table, index assignment, rollback, sketch, and planned work. |
| `docs/ARCHITECTURE.md` | Update the directory description and add §5.5 manager ownership/rollback. |
| `README.md` | Update implemented/tested/compiled status and counts. |
| `test/native/README.md` | Add the manager test category. |
| `output.md` | This section. |

### 3. Public API

```cpp
namespace bno085 {

class Manager {
 public:
  Manager();
  ~Manager();
  Manager(const Manager&) = delete;
  Manager& operator=(const Manager&) = delete;

  Status begin(const ManagerConfig& managerConfig, IHal* const* hals,
               const SensorConfig* sensorConfigs, uint8_t count);
  Status begin(IHal* const* hals, const SensorConfig* sensorConfigs,
               uint8_t count);
  void end();

  bool active() const;
  uint8_t count() const;
  Sensor* sensor(uint8_t index);
  const Sensor* sensor(uint8_t index) const;
  const SensorConfig& config(uint8_t index) const;
  const ManagerConfig& managerConfig() const;

  static Status validate(const ManagerConfig& managerConfig,
                         IHal* const* hals,
                         const SensorConfig* sensorConfigs, uint8_t count);
};

} // namespace bno085
```

`sensor(i)` returns `nullptr` when `i >= count()`. `validate()` has no side
effects and opens no HAL, so a table can be checked before constructing any bus
or HAL object.

### 4. Ownership and lifetime

The manager owns one `ManagerConfig` copy, one `SensorConfig` copy per slot, and
one `Sensor` per started sensor. It never stores pointers to the caller's
configuration arrays. The `Sensor` objects are created once in `begin()` with
`new (std::nothrow)` and destroyed in `end()`/the destructor; there is no
per-report heap allocation.

The caller owns the `IHal` objects and the shared bus. They must outlive the
manager. `hals[i]` is used only to construct `Sensor i`; the array itself is not
retained. `Manager` is non-copyable. `end()` is idempotent, safe after a failed
`begin()`, and called by the destructor.

A deliberate consequence of portability: `Manager` does not construct
`SpiBusManager` or `Esp32SpiHal`, because those are Arduino-only. The caller
passes one already-constructed `IHal*` per sensor. This differs from the Phase 0
sketch, which implied the manager would create the bus itself; it is documented
in `API.md` §3.

### 5. Configuration copying and index assignment

`begin()` copies the `ManagerConfig` into `managerConfig_` and every
`SensorConfig` into `configs_[i]` before constructing sensors. The `Sensor`
objects also copy their configuration in `Sensor::begin()`, so no manager
reference dangles after `end()`.

Indices are assigned deterministically by array position: sensor `0` is
`hals[0]`/`sensorConfigs[0]`, sensor `1` is `hals[1]`/`sensorConfigs[1]`, and so
on through `count - 1`. `config(i)` exposes the manager-owned copy and remains
valid until `end()` or destruction. `managerConfig()` retains the last
successful configuration after `end()`.

### 6. Validation rules

Validation runs completely before any HAL is opened. `Status::sensorId` is the
first failing sensor for sensor-specific errors, or `0xFF` for table-wide
errors.

| Condition | Result |
|---|---|
| `count == 0` | `NoSensors`, `sensorId = 0xFF` |
| `count > kMaxSensors` (20) | `InvalidConfig`, `0xFF` |
| `hals == nullptr` or `sensorConfigs == nullptr` | `InvalidConfig`, `0xFF` |
| `hals[i] == nullptr` | `InvalidConfig`, `i` |
| `spiHz == 0` or `spiHz > kSpiMaxHz` | `InvalidConfig`, `0xFF` |
| bus pin not `-1` and not `0..48` | `InvalidConfig`, `0xFF` |
| two configured bus pins equal | `DuplicatePin`, `0xFF` |
| `csPin` not `0..48` | `InvalidConfig`, `i` |
| `intPin`/`resetPin`/`wakePin` not `-1` and not `0..48` | `InvalidConfig`, `i` |
| `report != Report::RotationVector` | `InvalidConfig`, `i` |
| `!reportsValid()` (including `intervalUs < kMinIntervalUs`) | `InvalidConfig`, `i` |
| `extraCount != 0` | `InvalidConfig`, `i` |
| a configured control pin equals a configured bus pin | `DuplicatePin`, `i` |
| a configured control pin is reused across sensors or across CS/INT/NRST/WAKE | `DuplicatePin`, `i` |

`-1` optional pins are not entered into the used-pin set, so a polled INT
(`-1`), software reset (`-1`) or unwired WAKE (`-1`) may repeat across sensors.
Bus-pin collision checks only cover explicitly configured `sckPin`/`misoPin`/
`mosiPin`; when they are `-1`, the core default is unknown to the portable
manager. `resetGroup` is accepted but not implemented, and `allowGrvFallback` is
accepted but inert.

### 7. Partial initialization rollback

`begin()` performs these steps in order:

1. Reject a second `begin()` while active with `AlreadyStarted`.
2. Validate the entire table; on failure return without opening a HAL.
3. Copy the manager and sensor configurations.
4. Allocate all `Sensor` objects with `new (std::nothrow)`.
5. Start each sensor in index order.

Failure handling:

- Allocation failure at index `i`: every allocated `Sensor` is deleted, no HAL
  has been started, `active()` stays false, `count()` is 0, and `NoMemory` is
  returned with `sensorId = i`.
- Start failure at index `i`: `end()` is called for sensors `0..i` (the already
  started sensors and the failing sensor, whose HAL may have configured pins
  before failing). Sensors `i+1..count-1` were never started, so they are only
  deleted. Every `Sensor` is then destroyed, `active()` is false and `count()` is
  0.
- After either failure, `end()` is safe, the destructor is safe, and `begin()`
  may be retried once the fault is removed.
- No caller configuration reference is retained, so the caller's arrays may go
  out of scope after `begin()` returns.

Cleanup limitation: `IHal::end()` is the only cleanup the HAL contract offers.
If a HAL fails after partially configuring pins, the manager cannot restore the
previous pin state, reset the device, or guarantee the CS/WAKE levels. It
guarantees that `end()` is called and that no sensor is reported as active. This
is documented in `API.md` §3.3.

### 8. Single-sensor compatibility

- `Sensor`, `ShtpTransport`, `Sh2Client`, `Esp32SpiHal`, `BinaryEncoder`,
  `OutputProtocol` and `examples/01_SingleSensor` were not edited.
- The example does not instantiate `Manager`; its behavior and the continuous-CS
  read path are unchanged.
- The v1 frame layout is unchanged. No output-path code was modified, so the
  single-sensor stream is byte-identical by construction. No new golden-frame
  capture was run; the existing output tests still pass.
- The ESP32-S3 example build is `327,274 B` flash and `24,640 B` static RAM,
  identical to the Phase 2 review baseline. `BNO085Manager.cpp` is compiled into
  the library build, but the example does not reference it.
- Manager tests set `emitBinaryFrames = false` and `output = nullptr`; binary
  output with more than one sensor remains unsafe until M2.

### 9. Host tests added

The manager fixture uses two mock HALs with distinct CS/INT/NRST/WAKE pins and a
`ManagerConfig` with binary output disabled. The tests added are:

| Test | Coverage |
|---|---|
| `manager_single_sensor` | one sensor starts, index 0, config copy, `end()` calls HAL `end()` once |
| `manager_two_sensors` | two sensors start, indices 0/1, both HALs begun once |
| `manager_duplicate_cs` | duplicate CS rejected, `sensorId = 1`, no HAL opened |
| `manager_duplicate_int` | duplicate INT rejected |
| `manager_duplicate_nrst` | duplicate NRST rejected |
| `manager_duplicate_wake` | duplicate WAKE rejected |
| `manager_cross_role_pin_reuse` | sensor 1's INT may not equal sensor 0's CS |
| `manager_control_pin_on_bus_pin` | CS/INT/RST/WAKE may not equal SCK/MISO/MOSI |
| `manager_rejects_invalid_config` | zero/too many sensors, null arrays, null HAL, pin range, report, interval, extra reports, SPI clock, duplicate bus pins; confirms validation is side-effect free |
| `manager_assigns_indices` | indices are 0..count-1 in array order and survive re-init |
| `manager_copies_config` | caller configs may change or disappear after `begin()`; manager and sensor keep the originals |
| `manager_initializes_multiple` | both sensors boot to `Streaming` and decode their own quaternion independently |
| `manager_first_sensor_failure` | sensor 0 HAL failure: no sensor active, sensor 0 ended, sensor 1 untouched |
| `manager_later_sensor_failure` | sensor 1 HAL failure: sensor 0 and 1 ended, deterministic state, retry succeeds |
| `manager_destruction_reinit` | destructor ends sensors, `begin()` while active is rejected, `end()` is idempotent, re-init works |

This is 15 manager test functions: the 14 requested categories plus the
cross-role pin-reuse case. Total host suite: **78 cases / 590 checks, 0
failures** (previously 63 cases / 449 checks).

### 10. Commands and results

Executed from the repository root on Windows (MSVC 2022):

| Command | Exit | Result |
|---|---|---|
| `cmd /c test\native\build_msvc.bat` | 0 | `78 cases`, `590 checks, 0 failures`, `RESULT: PASS` |
| `cmd /c build\analyze_msvc.bat` | 0 | `BNO085Manager.cpp` analyzed; `Running Code Analysis for C/C++...`, `Generating Code...`, no diagnostics |
| `arduino-cli compile --fqbn esp32:esp32:esp32s3 --library . --build-path build\m1-review --warnings all examples\01_SingleSensor` | 0 | `327274` bytes flash (24%), `24640` bytes static RAM (7%) |

The manager object was produced at
`build\m1-review\libraries\Shared SPI Architecture\BNO085Manager.cpp.o`.

`test/native/build_gcc.sh` was **not executed**: this Windows host has neither
`sh` nor `g++` on `PATH`. The MSVC script is the complete host suite. No physical
hardware, flashing, serial port or logic-analyser work was performed. No
executed command failed.

### 11. Limitations and deliberate deviations

- `Manager` does not own the bus or HAL objects; the caller supplies `IHal*` per
  sensor. This is required to keep the manager host-compilable and to avoid
  pulling Arduino-only `Esp32SpiHal`/`SpiBusManager` into the portable core.
- There is no `Manager::update()`, round-robin scheduler, global budget,
  aggregation, manager diagnostics, shared output/sequence/`Hello`, or runtime
  `configure()`. Call `sensor(i)->update()` from the application loop.
- Binary output with more than one sensor remains unsafe until M2: each `Sensor`
  still owns its own encoder and sequence.
- `extraCount != 0` is rejected rather than silently accepted, because the
  sensor state machine does not implement optional reports.
- `resetGroup` and `allowGrvFallback` are accepted by the type but not
  implemented; they are documented as inert.
- Pin validation uses the ESP32-S3 range `0..48`. A board with a smaller GPIO
  range is expected to reject the pin in its HAL; the portable manager cannot
  know the target.
- `IHal::end()` cannot restore hardware state after a partial HAL `begin()`.
- No new golden-frame capture was added; single-sensor byte identity rests on the
  absence of changes to the output path and the existing passing output tests.
- The GCC host script was not run (no `sh`/`g++` on this host), and no physical
  two-sensor validation was performed.

### 12. Git state and no-mutation confirmation

At the end of the implementation the worktree contains only the intended files:

```text
 M README.md
 M docs/API.md
 M docs/ARCHITECTURE.md
 M output.md
 M src/BNO085Multi.h
 M test/native/README.md
 M test/native/build_gcc.sh
 M test/native/build_msvc.bat
 M test/native/mock_hal.h
 M test/native/test_main.cpp
?? src/BNO085Manager.cpp
?? src/BNO085Manager.h
```

No file was staged, committed, pushed, reset, checked out, restored or
discarded. No Git mutation command was run. Build outputs live under the
ignored `build/` directory. `build/analyze_msvc.bat` is itself ignored by
`.gitignore`; its manager-source line is a local tooling change and is not part
of the tracked diff. No firmware was flashed and no serial port was opened.
