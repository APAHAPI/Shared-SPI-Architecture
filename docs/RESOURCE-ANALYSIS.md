# Resource analysis — memory, bandwidth, latency, startup

Phase 0 deliverable. **All numbers below are calculated from the declared design and
the datasheet, not measured.** Every table states its assumptions so Phase 1 and
Phase 5 can replace estimates with measurements. No hardware run has been performed.

Sources for device constants: BNO08X datasheet 1000-3927 v1.8, §6.5.2 (SPI timing),
§6.5.3 (startup), §1.2.4.1 (host interrupt timeout), §1.3.1 (SHTP header), §1.3.5
(timestamps).

---

## 1. Fixed assumptions

| Assumption | Value | Source / note |
| --- | --- | --- |
| SPI clock (bring-up / default) | 1 MHz | Adafruit reference runs here successfully |
| SPI clock (maximum) | 3 MHz | Datasheet §6.5.2 |
| SPI mode | 3 (CPOL=1, CPHA=1), MSB first | Datasheet §6.5.2 |
| Rotation Vector payload | 14 B | SH-2 report 0x05 (report id, seq, status, delay, i, j, k, real, accuracy) |
| SHTP header | 4 B | Datasheet §1.3.1 |
| Header transmitted once per transfer | 4 B | The header and payload are clocked inside one CS assertion |
| Wire bytes per RV report | 18 B = 144 bit | 4 (header) + 14 (payload) |
| Per-report software + CS overhead | 12 µs (estimate) | 1 CS transaction, `SPI.transferBytes` overhead, decode, timestamp, enqueue. **Must be measured.** |
| Report rate cases | 100 / 200 / 400 Hz | 100 Hz default |

---

## 2. Wire cost of one report

| Clock | Pure wire time | + 12 µs overhead | Effective per report |
| --- | --- | --- | --- |
| 1 MHz | 144.0 µs | +12 | **156.0 µs** |
| 2 MHz | 72.0 µs | +12 | **84.0 µs** |
| 3 MHz | 48.0 µs | +12 | **60.0 µs** |

Notes:

- The 4-byte header is paid once: after the header is clocked, CS stays asserted and
  the payload follows in the same transfer. A device with several reports queued sends
  them in one payload, amortising the header cost; the table is the worst case (one
  report per transfer).
- Enabling extra reports increases payload bytes and therefore bus time roughly
  linearly, and also increases interrupt rate.

---

## 3. SPI bandwidth by sensor count

Quaternion stream only, one report per transfer, 12 µs overhead.

### 3.1 At 3 MHz (maximum)

| Sensors | Reports/s @100 Hz | Bus time/s | Utilisation | @200 Hz | @400 Hz |
| --- | --- | --- | --- | --- | --- |
| 1 | 100 | 6.0 ms | 0.6 % | 1.2 % | 2.4 % |
| 5 | 500 | 30.0 ms | 3.0 % | 6.0 % | 12.0 % |
| 10 | 1 000 | 60.0 ms | 6.0 % | 12.0 % | 24.0 % |
| 15 | 1 500 | 90.0 ms | 9.0 % | 18.0 % | 36.0 % |
| 20 | 2 000 | 120.0 ms | 12.0 % | 24.0 % | 48.0 % |

### 3.2 At 1 MHz (bring-up default)

| Sensors | @100 Hz | @200 Hz | Ceiling (80 % budget) |
| --- | --- | --- | --- |
| 1 | 1.6 % | 3.1 % | ~5 100 reports/s |
| 5 | 7.8 % | 15.6 % | |
| 10 | 15.6 % | 31.2 % | |
| 15 | 23.4 % | 46.8 % | |
| 20 | 31.2 % | 62.4 % | ≈ 256 Hz per sensor |

### 3.3 Practical ceiling

At an 80 % bus budget, ignoring init traffic and foreign devices:

| Clock | Max report throughput | With 20 sensors | With 10 sensors |
| --- | --- | --- | --- |
| 1 MHz | ≈ 5 100 /s | ≈ 256 Hz each | ≈ 512 Hz each |
| 2 MHz | ≈ 9 500 /s | ≈ 477 Hz each | ≈ 952 Hz each |
| 3 MHz | ≈ 13 300 /s | ≈ 666 Hz each | > 1 kHz each |

**No promise is made that 20 sensors sustain 400 Hz.** The honest statement is:
20 sensors at 100 Hz leave ~88 % headroom at 3 MHz; 20 at 200 Hz fit comfortably at
2–3 MHz (24–48 % utilisation at 400 Hz); 20 at 400 Hz are feasible at 2–3 MHz with a
clean harness, no foreign bus traffic, and the measured overhead at or below the 12 µs
assumption. Phase 5 measures it.

Interrupt load: 2 000 INT/s at 20 × 100 Hz, each ISR ≈ 1–2 µs ⇒ ≈ 0.3 % CPU.

---

## 4. Latency analysis

### 4.1 Budget from the device

The BNO085 waits ≈10 ms for the host to respond to an asserted `H_INTN`, then
deasserts and retries (datasheet §1.2.4.1). Service latency is therefore a functional
limit, not just a performance metric: exceed it and the device retries, producing
duplicate reports.

### 4.2 Worst-case service latency

| Scenario | 1 MHz | 3 MHz |
| --- | --- | --- |
| 20 sensors assert INT simultaneously | 20 × 156 µs = 3.12 ms | 20 × 60 µs = 1.20 ms |
| Plus one `update()` budget (2 ms) | 5.12 ms | 3.20 ms |
| Margin to 10 ms | 4.88 ms | 6.80 ms |

A single sensor is serviced in one visit (≤ 3 transfers, ≈ 180 µs at 3 MHz), so the
common case is far below the worst case.

### 4.3 Duplicate-report handling

If the host does exceed the window (USB stall, long application callback, foreign SPI
transfer), the device retries and the same measurement can be delivered twice. The
aggregator detects this via the per-report-ID 8-bit `reportSeq`: an unchanged
sequence with an unchanged `tMeasUs` is a retransmission, counted as
`diag.duplicates` and not forwarded as new motion. A skipped sequence increments
`diag.missedReports`.

---

## 5. Memory by sensor count

### 5.1 Per-sensor footprint (design target)

| Component | Bytes | Contents |
| --- | --- | --- |
| `ShtpTransport` | 564 | rxTransfer 256, rxPayload 192, txTransfer 32, 8 channel states, counters, cursor |
| `Sh2Client` | 200 | pending request 16, product IDs 88, feature cache 56, timestamp state 16, counters 24 |
| `BNO085Sensor` runtime | 432 | latest RV 24, latest aux 72, queue 8 × 32 = 256, diagnostics 64, FSM 16 |
| **Per sensor** | **≈ 1 196 (1.2 KB)** | |

Fixed overhead (independent of sensor count): manager 256, sensor table 160,
aggregator lanes 480, output buffer 64, scheduler masks 16, bus manager 64, recovery
policy 32 → **≈ 1.1 KB**.

### 5.2 Totals

| Sensors | Sensor block | Fixed | **Total** | % of 512 KB SRAM |
| --- | --- | --- | --- | --- |
| 1 | 1.2 KB | 1.1 KB | **2.3 KB** | 0.4 % |
| 5 | 5.8 KB | 1.1 KB | **6.9 KB** | 1.3 % |
| 10 | 11.7 KB | 1.1 KB | **12.8 KB** | 2.5 % |
| 15 | 17.5 KB | 1.1 KB | **18.6 KB** | 3.6 % |
| 20 | 23.4 KB | 1.1 KB | **24.5 KB** | 4.8 % |

ESP32-S3 has 512 KB of on-chip SRAM (some variants add PSRAM, which this library does
not require). Outside the library, allow ~10–20 KB for the Arduino core, USB CDC
buffers, and the sketch's own stack — i.e. the 20-sensor configuration still fits with
large margin.

### 5.3 Lean configuration

`BNO085_RX_TRANSFER_BYTES=128`, `BNO085_RX_PAYLOAD_BYTES=128`, queue depth 4, no aux
report retention:

| Sensors | Per sensor | Total |
| --- | --- | --- |
| 1 | 0.8 KB | 1.9 KB |
| 20 | 15.4 KB | **16.5 KB** |

### 5.4 Comparison with the CEVA reference

| Implementation | Per device | 20 devices |
| --- | --- | --- |
| CEVA `sh2_t` + `shtp_t` as shipped | ≈ 2.7 KB (1024 B in-transfer + 1024 B in-payload + 128 B out + 400 B SH-2) | ≈ 54 KB |
| This design | ≈ 1.2 KB | ≈ 23 KB |

### 5.5 Allocation policy

- Exactly **one** allocation at `begin()` for the sensor array (`new Sensor[n]`, n ≤ 20),
  plus one bus-manager object. Nothing is allocated per report, per packet or during
  recovery.
- `BNO085_STATIC_STORAGE` build option replaces the heap allocation with a `.bss` pool
  (`Sensor pool[BNO085_MAX_SENSORS]`), for projects that forbid dynamic allocation.
- Queue depths are compile-time constants so worst-case memory is knowable at build
  time.

---

## 6. Initialization time budget

Per sensor, typical values:

| Step | Time | Source |
| --- | --- | --- |
| Reset pulse | 1 ms | datasheet minimum is 10 ns; 1 ms is a safe, negligible margin |
| Boot until `H_INTN` | 94 ms typ (90 + 4) | datasheet §6.5.3 |
| Advertisement + reset-complete + SH-2 init message | ~1–3 transfers ≈ 0.1 ms bus | datasheet §5.2.1 |
| Product ID request/response (4 entries) | ~8 ms (assumed 2 ms round trip each) | SH-2 control channel |
| Set feature (RV) | ~3 ms | |
| Get feature (verify granted interval) | ~3 ms | |
| **Per sensor after boot** | **≈ 14 ms** | |

| Scenario | Estimate |
| --- | --- |
| 1 sensor, typical | ~110 ms |
| 20 sensors, boots overlapped, config serialised | ~100 ms + 20 × 14 ms ≈ **380 ms** |
| 20 sensors, boot budget exhausted (300 ms each, still overlapped) | ~300 ms + 280 ms ≈ **0.6 s** |
| 20 sensors, every config step timing out (100 ms each, 4 steps) | ≈ 8 s, then all marked `Failed` |
| 20 sensors on a shared reset line, worst case | same as above; group is reconfigured together |

The last row is the important one: startup is **bounded**, and a dead device costs a
known number of milliseconds rather than an indefinite hang.

---

## 7. Output link budget

Quaternion frame = 8 B header + 24 B payload + 2 B CRC = **34 B**.

| Stream | Frames/s | Bandwidth |
| --- | --- | --- |
| 1 sensor @ 100 Hz | 100 | 3.4 kB/s (27 kbit/s) |
| 20 sensors @ 100 Hz | 2 000 | 68 kB/s (544 kbit/s) |
| 20 sensors @ 200 Hz | 4 000 | 136 kB/s (1.09 Mbit/s) |
| 20 sensors @ 400 Hz | 8 000 | 272 kB/s (2.18 Mbit/s) |

Link options:

| Link | Practical throughput | Verdict |
| --- | --- | --- |
| Native USB CDC (S3 USB-OTG) | ~1–3 MB/s | 20 @ 400 Hz fits with room for status traffic |
| UART bridge @ 921 600 baud (≈92 kB/s) | ~2 700 frames/s | 20 @ 100 Hz fits; 200 Hz does not |
| UART bridge @ 460 800 baud | ~1 350 frames/s | 10 @ 100 Hz fits; 20 does not |

The Arduino `Serial` on an S3 with native USB is the CDC device; the baud value is
ignored by USB but is still set so the same sketch works through a UART bridge.

Status/diagnostic traffic is additional: one `SENSOR_STATUS` per sensor per second by
default (20 × 34 B/s ≈ 680 B/s, negligible). Set `statusIntervalMs = 0` to disable.

---

## 8. What these numbers do not cover

| Not measured | Why it matters | When resolved |
| --- | --- | --- |
| Per-report overhead (assumed 12 µs) | Dominates the bandwidth model at high rates | Phase 1: instrument `micros()` around a service call |
| ESP32 SPI driver behaviour at 3 MHz with 20 CS lines | CS setup/hold and GPIO toggling cost | Phase 1/5 |
| Harness signal integrity | 3 MHz may be unusable with long stubs | Phase 2 (scope), Phase 5 |
| Real report jitter | Drives the "no report" timeout and gap detection | Phase 2 |
| USB CDC sustained throughput with the actual PC host | Frame drops look like lost sensors | Phase 3 |
| Flash-cache stalls during SPI | Cause latency spikes | Phase 5 |
| Actual `sizeof()` of every struct | Design targets above are layout estimates | Phase 1: build-time static_assert report |

---

## 9. Node-level footprint (M2, measured on the target toolchain)

Unlike §§1–8, these numbers are **measured**, not calculated. They came from compiling
the library with `esp32:esp32:esp32s3` (core 3.3.12, `-Os`) and forcing the compiler to
print each `sizeof` through an incomplete-template error, so they are 32-bit Xtensa
values and include padding and vtables. Method: a throwaway sketch in `build/`
(gitignored) with `template <int N> struct SizeProbe; SizeProbe<sizeof(T)> p;`; the
diagnostic prints the value. No hardware and no execution involved.

| Object | Cardinality | Bytes (xtensa, 32-bit) |
| --- | --- | --- |
| `Sensor` | one per sensor (heap) | 1668 |
| ↳ `ShtpTransport` (inside `Sensor`) | per sensor | 1020 |
| ↳ `Sh2Client` | per sensor | 116 |
| ↳ `BinaryEncoder` | per sensor, unused in node mode | 112 |
| ↳ `Logger` | per sensor | 12 |
| `Esp32SpiHal` | one per sensor (caller-owned) | 44 |
| `SpiBusManager` | one per bus (caller-owned) | 612 |
| `Node` | one per node | 1348 |
| ↳ `Manager` (inside `Node`) | one per node | 1108 |
| `NodeDiagnostics` | one per node | 56 |
| `Diagnostics` | per sensor | 176 |
| `ManagerConfig` / `SensorConfig` | per node / per sensor | 64 / 48 |
| `Quaternion` | per report | 44 |

Per-sensor buffers dominate: `ShtpTransport` holds 512 B transfer + 320 B payload +
64 B TX = **896 B per sensor**, and it is inside `Sensor`. `Node`'s 1108 B of `Manager`
is mostly `SensorConfig configs_[20]` (960 B) plus the pointer table.

### 9.1 Totals

Static = `Node` + `SpiBusManager`. Heap = per-sensor `Sensor` + `Esp32SpiHal`
(1712 B each). The example's 16-entry `hals[]` pointer table adds 64 B of static RAM.

| Sensors | Static RAM | Heap for sensors | Total | Static RAM % of 320 KB |
| --- | --- | --- | --- | --- |
| 1 | 1960 | 1712 | 3672 | 0.6 % |
| 2 | 1960 | 3424 | 5384 | 0.6 % |
| 5 | 1960 | 8560 | 10520 | 0.6 % |
| 12 | 1960 | 20544 | 22504 | 0.6 % |
| 16 | 1960 | 27392 | 29352 | 0.6 % |

For comparison the whole `02_MultiSensorNode` build reports **25 128 B** of static
globals, i.e. the ESP32 core, `Serial`, `SPI` and the sketch own far more than the
library's node state. 16 sensors fit comfortably in the S3's 320 KB SRAM; the
constraint at 16 is **bus time and host-link bandwidth**, not RAM.

### 9.2 Wire cost and scheduler load at 16 sensors, 100 Hz

The device sends one Rotation Vector report per period, 14 B payload, as one SHTP
transfer of 4 + 14 = **18 B**. With continuous CS there is no second header, so:

- 1600 reports/s × 18 B = **28.8 kB/s** of SPI payload;
- at 1 MHz (125 kB/s of clocked bytes) that is ≈ **23 %** of the bus, plus one CS
  assertion per report (1600/s ≈ 3.9 % of a 2.5 ms-per-pass budget);
- at 3 MHz it is ≈ 7.7 %.

Per report the ESP32 does one CS assertion, one 4-byte header parse, one 14-byte decode
and one 34-byte frame build. Sixteen sensors therefore need roughly 1600 small
transactions/s. At 18 B per transaction on 1 MHz SPI, the unavoidable bus time is
≈ 2.3 ms of every 10 ms period; `Node`'s default `serviceBudgetUs = 2000` can cover
that only if a pass is called more than once per 10 ms, which the sketch loop does.

### 9.3 Host-link budget — the real 16-sensor limit

A `QUATERNION` frame is 34 B. 1600 frames/s = **54 400 B/s**, and 8N1 UART costs
10 bits/byte:

| Link | Capacity | Utilisation at 1600 frames/s |
| --- | --- | --- |
| 115 200 baud | 11 520 B/s | **472 % — cannot sustain it** |
| 460 800 baud | 46 080 B/s | 118 % — cannot sustain it |
| 921 600 baud | 92 160 B/s | 59 % — workable |
| USB CDC (full speed) | ≫ 1 MB/s | fine |

This is the one place where "16 sensors at 100 Hz" does not just work: on a 115 200
baud link the encoder's capacity check drops frames atomically and counts them in
`NodeDiagnostics::framesDropped`. Either raise the link to ≥ 921 600 baud, reduce the
per-sensor rate, batch reports, or accept counted loss. No claim of 16 × 100 Hz output
on a 115 200 baud link is made.

### 9.4 What is still an estimate

- Physical service time per report on the S3 (no logic-analyser measurement of 16
  devices).
- Worst-case latency under a stuck INT (`maxUpdateUs` is instrumentation, not a proof).
- Interrupt response latency at 16 devices; it is not modelled by the mock clock.
