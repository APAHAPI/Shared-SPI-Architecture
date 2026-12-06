// BNO085Multi — Phase 2 physical validation: the Node path with ONE BNO085.
//
// What this sketch is for: proving that Node -> Manager -> Sensor -> HAL/SHTP/
// SH-2 works on the real ESP32-S3 bench, not only against mock HALs. Sensor 0
// uses the Stage 2 validated wiring; the node owns the schedule and the single
// output writer exactly as examples/02_MultiSensorNode does at 16 entries.
// Only the table size differs, so no production code is altered for the test.
//
// Wiring (Stage 2 bench, see hardware_test_report.md):
//   SCK 12, MISO 13, MOSI 11, CS 10, INT 9 (H_INTN), RST 8 (NRST), PS0/WAKE 14
//   SPI mode 3, 1 MHz. PS0/PS1 HIGH at reset (HAL drives WAKE HIGH first).
//
// TWO PASSES, ONE PORT. Log text and binary frames cannot share Serial:
//   BTEST_BINARY = 0 : text. Boot/init log, per-report values, interval stats,
//                      commands 'd' (diagnostics), 'r' (recover s0), 'q'
//                      (latest quaternion), 'v' (toggle report lines), 'h'.
//   BTEST_BINARY = 1 : binary output only, for host-side decoding of the
//                      node's HELLO, INIT_RESULT and frame sequence.
// Compile either with -DBTEST_BINARY=0|1 (see hardware_test_report.md).
//
// Boot waits up to 15 s for one host byte so a capture opened after the upload
// reset still records the whole bring-up. Any byte starts it.

#include <BNO085Multi.h>
#include <math.h>

// ---------------------------------------------------------------------------
#ifndef BTEST_SENSOR_COUNT
#define BTEST_SENSOR_COUNT 1
#endif
#ifndef BTEST_BINARY
#define BTEST_BINARY 0
#endif
#ifndef BTEST_INTERVAL_US
#define BTEST_INTERVAL_US 10000  // 100 Hz
#endif

#define BTEST_SCK_PIN 12
#define BTEST_MISO_PIN 13
#define BTEST_MOSI_PIN 11
#define BTEST_CS_PIN 10
#define BTEST_INT_PIN 9
#define BTEST_RESET_PIN 8
#define BTEST_WAKE_PIN 14
#define BTEST_SPI_HZ 1000000
// ---------------------------------------------------------------------------

bno085::ManagerConfig managerConfig;
bno085::SensorConfig sensorConfigs[BTEST_SENSOR_COUNT];
bno085::SpiBusManager bus;
bno085::Esp32SpiHal* hals[BTEST_SENSOR_COUNT];
bno085::IHal* halPtrs[BTEST_SENSOR_COUNT];

bno085::Node node;

bno085::StreamLogSink logSink(Serial);
#if BTEST_BINARY
bno085::StreamSink outputSink(Serial);
#endif

uint32_t lastStatsMs = 0;
uint32_t windowStartMs = 0;
uint32_t windowReports = 0;
uint32_t totalReports = 0;
bool verbose = true;
bool started = false;

// --- interval / value statistics (host-observed, device-domain intervals) ----
uint32_t prevTMeasUs = 0;
uint32_t prevHostUs = 0;
bool havePrev = false;
uint32_t dMeasMin = 0xFFFFFFFFu, dMeasMax = 0;
uint32_t dHostMin = 0xFFFFFFFFu, dHostMax = 0;
uint32_t dMeasSum = 0, dMeasCount = 0;
uint32_t nonFinite = 0;
uint32_t allZero = 0;
uint32_t outOfOrder = 0;
float normMin = 1e9f, normMax = 0.0f;
bno085::Quaternion lastQ;

#if !BTEST_BINARY
void printHelp() {
  Serial.println("commands: g=start, d=diagnostics, r=recover s0, q=quaternion,");
  Serial.println("          v=toggle per-report lines, h=help");
}

void printDiagnostics() {
  const bno085::NodeDiagnostics& nd = node.diagnostics();
  Serial.println("--- node ---");
  Serial.printf("node sensors=%u streaming=%u failed=%u output=%u\n",
                static_cast<unsigned>(nd.sensorCount),
                static_cast<unsigned>(nd.streamingCount),
                static_cast<unsigned>(nd.failedCount),
                nd.outputEnabled ? 1u : 0u);
  Serial.printf("passes=%lu updateCalls=%lu served=%lu deferred=%lu budgetHits=%lu\n",
                static_cast<unsigned long>(nd.passCount),
                static_cast<unsigned long>(nd.updateCalls),
                static_cast<unsigned long>(nd.sensorsServed),
                static_cast<unsigned long>(nd.sensorsDeferred),
                static_cast<unsigned long>(nd.budgetHits));
  Serial.printf("lastPass served=%u deferred=%u maxUpdate=%uus last=%uus stuck=%u/%lu\n",
                static_cast<unsigned>(nd.lastPassServed),
                static_cast<unsigned>(nd.lastPassDeferred),
                static_cast<unsigned>(nd.maxUpdateUs),
                static_cast<unsigned>(nd.lastUpdateUs),
                static_cast<unsigned>(nd.stuckNow),
                static_cast<unsigned long>(nd.stuckObservations));
  Serial.printf("frames written=%lu dropped=%lu suppressed=%lu seq=%u\n",
                static_cast<unsigned long>(nd.framesWritten),
                static_cast<unsigned long>(nd.framesDropped),
                static_cast<unsigned long>(nd.framesSuppressed),
                static_cast<unsigned>(nd.frameSequence));

  for (uint8_t i = 0; i < node.count(); ++i) {
    const bno085::Sensor* s = node.sensor(i);
    if (s == nullptr) continue;
    const bno085::Diagnostics& d = s->diagnostics();
    Serial.printf("--- s%u ---\n", static_cast<unsigned>(i));
    Serial.printf("report=%s\n", bno085::reportName(d.primaryReport));
    Serial.printf("state=%s lastError=%s stage=%u index=%u\n",
                  bno085::stateName(d.state), bno085::errorName(d.lastError),
                  static_cast<unsigned>(d.initStage),
                  static_cast<unsigned>(s->index()));
    Serial.printf("product=0x%08lX build=%lu fw=%u.%u.%u resetCause=%u valid=%u\n",
                  static_cast<unsigned long>(d.product.partNumber),
                  static_cast<unsigned long>(d.product.buildNumber),
                  static_cast<unsigned>(d.product.major),
                  static_cast<unsigned>(d.product.minor),
                  static_cast<unsigned>(d.product.patch),
                  static_cast<unsigned>(d.product.resetCause),
                  d.product.valid ? 1u : 0u);
    Serial.printf("granted=%luus interval=%luus\n",
                  static_cast<unsigned long>(d.grantedIntervalUs),
                  static_cast<unsigned long>(s->config().intervalUs));
    Serial.printf("resets=%lu resetPulses=%lu ints=%lu spuriousInt=%u csTransfers=%lu\n",
                  static_cast<unsigned long>(d.resets),
                  static_cast<unsigned long>(d.resetPulses),
                  static_cast<unsigned long>(d.intAssertions),
                  static_cast<unsigned>(d.intSpurious),
                  static_cast<unsigned long>(d.csTransactions));
    Serial.printf("spiTransfers=%lu spiErrors=%lu busTimeouts=%lu bytes=%lu\n",
                  static_cast<unsigned long>(d.spiTransfers),
                  static_cast<unsigned long>(d.spiErrors),
                  static_cast<unsigned long>(d.busTimeouts),
                  static_cast<unsigned long>(d.transferBytes));
    Serial.printf("shtp packets=%lu tx=%lu bytes=%lu errors=%lu\n",
                  static_cast<unsigned long>(d.shtpPackets),
                  static_cast<unsigned long>(d.shtpTxPackets),
                  static_cast<unsigned long>(d.shtpBytes),
                  static_cast<unsigned long>(d.shtpErrors));
    Serial.printf("short=%u badChan=%u badFrag=%u oversize=%u seqGaps=%u\n",
                  static_cast<unsigned>(d.shortFragments),
                  static_cast<unsigned>(d.badChannels),
                  static_cast<unsigned>(d.badFragments),
                  static_cast<unsigned>(d.oversizePayloads),
                  static_cast<unsigned>(d.sequenceGaps));
    Serial.printf("sh2Timeouts=%u badResp=%u unknown=%u dups=%u gaps=%lu\n",
                  static_cast<unsigned>(d.sh2Timeouts),
                  static_cast<unsigned>(d.sh2BadResponses),
                  static_cast<unsigned>(d.unknownReports),
                  static_cast<unsigned>(d.duplicateReports),
                  static_cast<unsigned long>(d.missedReports));
    Serial.printf("reports=%lu lastReport=%luus maxService=%luus\n",
                  static_cast<unsigned long>(d.reportsDecoded),
                  static_cast<unsigned long>(d.lastReportUs),
                  static_cast<unsigned long>(d.maxServiceUs));
    Serial.printf("recovery attempts=%u ok=%u fail=%u terminal=%u reason=%s\n",
                  static_cast<unsigned>(d.recoveryAttempts),
                  static_cast<unsigned>(d.recoverySuccesses),
                  static_cast<unsigned>(d.recoveryFailures),
                  d.recoveryTerminal ? 1u : 0u,
                  bno085::errorName(d.lastRecoveryReason));
  }
  Serial.println("--- interval stats (host observed) ---");
  Serial.printf("reports=%lu dTmeas min=%lu max=%lu avg=%luus (n=%lu) outOfOrder=%lu\n",
                static_cast<unsigned long>(totalReports),
                static_cast<unsigned long>(dMeasMin == 0xFFFFFFFFu ? 0 : dMeasMin),
                static_cast<unsigned long>(dMeasMax),
                static_cast<unsigned long>(dMeasCount ? dMeasSum / dMeasCount : 0),
                static_cast<unsigned long>(dMeasCount),
                static_cast<unsigned long>(outOfOrder));
  Serial.printf("dThost min=%lu max=%luus nonFinite=%lu allZero=%lu norm=%.4f..%.4f\n",
                static_cast<unsigned long>(dHostMin == 0xFFFFFFFFu ? 0 : dHostMin),
                static_cast<unsigned long>(dHostMax),
                static_cast<unsigned long>(nonFinite),
                static_cast<unsigned long>(allZero),
                static_cast<double>(normMin),
                static_cast<double>(normMax));
}

void printQuaternion() {
  if (!lastQ.valid) {
    Serial.println("no quaternion yet");
    return;
  }
  // Component order is (w, x, y, z); the binary frame carries x,y,z,w.
  Serial.printf("q w=%.6f x=%.6f y=%.6f z=%.6f acc=%s src=%s seq=%u tMeas=%lu tHost=%lu\n",
                static_cast<double>(lastQ.w), static_cast<double>(lastQ.x),
                static_cast<double>(lastQ.y), static_cast<double>(lastQ.z),
                bno085::accuracyName(lastQ.accuracy),
                bno085::reportName(lastQ.source),
                static_cast<unsigned>(lastQ.seq),
                static_cast<unsigned long>(lastQ.tMeasUs),
                static_cast<unsigned long>(lastQ.tHostUs));
}

void handleSerial() {
  while (Serial.available() > 0) {
    const int c = Serial.read();
    switch (c) {
      case 'd': printDiagnostics(); break;
      case 'q': printQuaternion(); break;
      case 'v': verbose = !verbose; Serial.printf("verbose=%u\n", verbose ? 1u : 0u); break;
      case 'h': printHelp(); break;
      case 'r':
        Serial.printf("recover s0 -> %s\n", node.recover(0).str());
        node.refreshDiagnostics();
        break;
      default: break;
    }
  }
}
#endif

void setup() {
  Serial.begin(115200);
  delay(200);
#if !BTEST_BINARY
  Serial.println();
  Serial.println("BNO085Multi node physical test — one BNO085 on the Node path");
  Serial.printf("build: sensors=%u binary=%u interval=%luus spi=%luHz\n",
                static_cast<unsigned>(BTEST_SENSOR_COUNT),
                static_cast<unsigned>(BTEST_BINARY),
                static_cast<unsigned long>(BTEST_INTERVAL_US),
                static_cast<unsigned long>(BTEST_SPI_HZ));
  Serial.println("send any byte within 15 s to start; boot timeline starts there");
  const uint32_t waitStart = millis();
  while (millis() - waitStart < 15000 && Serial.available() <= 0) {
    delay(5);
  }
  while (Serial.available() > 0) (void)Serial.read();
#endif

  managerConfig.sckPin = BTEST_SCK_PIN;
  managerConfig.misoPin = BTEST_MISO_PIN;
  managerConfig.mosiPin = BTEST_MOSI_PIN;
  managerConfig.spiHz = BTEST_SPI_HZ;
  managerConfig.serviceBudgetUs = 4000;  // per node pass, not per sensor
  managerConfig.statusIntervalMs = 0;    // printed on demand
  managerConfig.maxTransfersPerVisit = 3;

#if BTEST_BINARY
  managerConfig.log = nullptr;
  managerConfig.logLevel = bno085::LogLevel::Off;
  managerConfig.output = &outputSink;
  managerConfig.emitBinaryFrames = true;
#else
  managerConfig.log = &logSink;
  managerConfig.logLevel = bno085::LogLevel::Info;
  managerConfig.output = nullptr;
  managerConfig.emitBinaryFrames = false;
#endif

  for (uint8_t i = 0; i < BTEST_SENSOR_COUNT; ++i) {
    sensorConfigs[i] = bno085::SensorConfig(BTEST_CS_PIN, BTEST_INT_PIN,
                                            BTEST_RESET_PIN);
    sensorConfigs[i].wakePin = BTEST_WAKE_PIN;
    sensorConfigs[i].intervalUs = BTEST_INTERVAL_US;
    // The HAL reads the config at construction, so it is built after it.
    hals[i] = new bno085::Esp32SpiHal(bus, &SPI, managerConfig, sensorConfigs[i]);
    halPtrs[i] = hals[i];
  }

  const bno085::Status st =
      node.begin(managerConfig, halPtrs, sensorConfigs, BTEST_SENSOR_COUNT);
  if (!st.ok()) {
    Serial.printf("node begin failed: %s (sensor %u)\n", st.str(), st.sensorId);
    return;
  }
  started = true;
  lastStatsMs = millis();
  windowStartMs = millis();
#if !BTEST_BINARY
  Serial.printf("node started: %u sensors, budget %luus\n",
                static_cast<unsigned>(node.count()),
                static_cast<unsigned long>(managerConfig.serviceBudgetUs));
  printHelp();
#endif
}

void loop() {
  if (!started) return;
  node.update();

#if !BTEST_BINARY
  handleSerial();

  bno085::Sensor* s0 = node.sensor(0);
  bno085::Quaternion q;
  if (s0 != nullptr && s0->latest(q)) {
    lastQ = q;
    ++totalReports;
    ++windowReports;

    const bool finite = isfinite(q.w) && isfinite(q.x) && isfinite(q.y) &&
                        isfinite(q.z);
    if (!finite) {
      ++nonFinite;
    } else {
      const float n = sqrtf(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
      if (n < normMin) normMin = n;
      if (n > normMax) normMax = n;
      if (fabsf(q.w) < 1e-6f && fabsf(q.x) < 1e-6f && fabsf(q.y) < 1e-6f &&
          fabsf(q.z) < 1e-6f) {
        ++allZero;
      }
    }

    const uint32_t nowUs = micros();
    if (havePrev) {
      const int32_t dm = static_cast<int32_t>(q.tMeasUs - prevTMeasUs);
      if (dm <= 0 || dm > 1000000) {
        ++outOfOrder;
      } else {
        const uint32_t v = static_cast<uint32_t>(dm);
        if (v < dMeasMin) dMeasMin = v;
        if (v > dMeasMax) dMeasMax = v;
        dMeasSum += v;
        ++dMeasCount;
      }
      const uint32_t dh = nowUs - prevHostUs;
      if (dh < dHostMin) dHostMin = dh;
      if (dh > dHostMax) dHostMax = dh;
    }
    prevTMeasUs = q.tMeasUs;
    prevHostUs = nowUs;
    havePrev = true;

    if (verbose && totalReports <= 20) {
      const int32_t dt = bno085::timeDeltaUs(q.tHostUs, q.tMeasUs);
      Serial.printf("RV #%lu seq=%u acc=%-10s q=%.5f %.5f %.5f %.5f (w x y z) norm=%.4f tMeas=%lu dt=%ldus\n",
                    static_cast<unsigned long>(totalReports),
                    static_cast<unsigned>(q.seq),
                    bno085::accuracyName(q.accuracy),
                    static_cast<double>(q.w), static_cast<double>(q.x),
                    static_cast<double>(q.y), static_cast<double>(q.z),
                    static_cast<double>(sqrtf(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z)),
                    static_cast<unsigned long>(q.tMeasUs),
                    static_cast<long>(dt));
    }
  }

  const uint32_t nowMs = millis();
  if (nowMs - lastStatsMs >= 2000) {
    const uint32_t elapsed = nowMs - windowStartMs;
    // Hundredths of a hertz: 200 reports in 2000 ms -> 10000 -> "100.00".
    const uint32_t rate100 = elapsed ? (windowReports * 100000u) / elapsed : 0;
    const bno085::Diagnostics& d = s0->diagnostics();
    Serial.printf("[s] t=%lus state=%s reports=%lu rate=%u.%02uHz granted=%luus "
                  "spiErr=%lu seqGaps=%u sh2Timeout=%u recover=%u maxUpdate=%uus\n",
                  static_cast<unsigned long>(nowMs / 1000),
                  bno085::stateName(d.state),
                  static_cast<unsigned long>(totalReports),
                  static_cast<unsigned>(rate100 / 100),
                  static_cast<unsigned>(rate100 % 100),
                  static_cast<unsigned long>(d.grantedIntervalUs),
                  static_cast<unsigned long>(d.spiErrors),
                  static_cast<unsigned>(d.sequenceGaps),
                  static_cast<unsigned>(d.sh2Timeouts),
                  static_cast<unsigned>(d.recoveryAttempts),
                  static_cast<unsigned>(node.diagnostics().maxUpdateUs));
    windowStartMs = nowMs;
    windowReports = 0;
    lastStatsMs = nowMs;
  }
#endif
}
