// BNO085Multi — Phase 2: one ESP32 node with up to 16 BNO085 sensors on one
// shared SPI bus.
//
// STATUS OF THIS SKETCH: compile-verified for esp32:esp32:esp32s3 only. It has
// NOT been run against a multi-sensor harness. Only the sensor-0 wiring below
// matches the bench that produced hardware_test_report.md; the remaining table
// entries are placeholders for the modular harness. See docs/ARCHITECTURE.md
// §5.6 and output.md ("Comprehensive Multi-Sensor Architecture Audit").
//
// Wiring (sensor 0 is the known-good single-sensor bench):
//   SCK 12, MOSI 11, MISO 13, CS 10, INT 9, RST 8, WAKE/PS0 14
//   SPI mode 3, 1 MHz initial clock, PS1 HIGH at reset.
// Sensors 1..15 use their own CS (required) and may omit INT/RST/WAKE (-1):
// a sensor without an INT pin is polled, one without NRST is reset over SHTP,
// one without WAKE relies on the hub accepting the write while INT is asserted.
//
// This sketch is the node-level API demonstration: one Node owns the sensor
// table, the bounded round-robin scheduler and the single output writer. It
// never calls sensor(i)->update() itself, so no sensor can monopolise the loop.

#include <BNO085Multi.h>

// ---------------------------------------------------------------------------
#define NODE_SENSOR_COUNT 16

#define NODE_SCK_PIN 12
#define NODE_MISO_PIN 13
#define NODE_MOSI_PIN 11
#define NODE_SPI_HZ 1000000  // 3 MHz is the datasheet ceiling; opt in once proven

#define NODE_BINARY_OUTPUT 0
#define NODE_LOG_LEVEL bno085::LogLevel::Info
// ---------------------------------------------------------------------------

struct Wiring {
  int8_t cs;
  int8_t intPin;
  int8_t resetPin;
  int8_t wakePin;
};

// Sensor 0 is the physically validated bench wiring. The rest are placeholders
// for the harness; each CS must be unique, and a pin may not be reused for a
// different role (Manager/Node validate this before any HAL is opened).
static const Wiring kWiring[NODE_SENSOR_COUNT] = {
    {10, 9, 8, 14},   // validated single-sensor bench
    {4, -1, -1, -1},  {5, -1, -1, -1},   {6, -1, -1, -1},
    {7, -1, -1, -1},  {15, -1, -1, -1},  {16, -1, -1, -1},
    {17, -1, -1, -1}, {18, -1, -1, -1},  {21, -1, -1, -1},
    {38, -1, -1, -1}, {39, -1, -1, -1},  {40, -1, -1, -1},
    {41, -1, -1, -1}, {42, -1, -1, -1},  {47, -1, -1, -1},
};

bno085::ManagerConfig managerConfig;
bno085::SensorConfig sensorConfigs[NODE_SENSOR_COUNT];

bno085::SpiBusManager bus;
// The HAL table is static so every HAL outlives the node.
bno085::Esp32SpiHal* hals[NODE_SENSOR_COUNT];
bno085::IHal* halPtrs[NODE_SENSOR_COUNT];

bno085::Node node;

bno085::StreamLogSink logSink(Serial);
#if NODE_BINARY_OUTPUT
bno085::StreamSink outputSink(Serial);
#endif

uint32_t lastStatusMs = 0;

void printNodeDiagnostics() {
  const bno085::NodeDiagnostics& d = node.diagnostics();
  Serial.printf("node sensors=%u streaming=%u failed=%u\n",
                static_cast<unsigned>(d.sensorCount),
                static_cast<unsigned>(d.streamingCount),
                static_cast<unsigned>(d.failedCount));
  Serial.printf("passes=%lu served=%lu deferred=%lu budgetHits=%lu maxUpdate=%uus\n",
                static_cast<unsigned long>(d.passCount),
                static_cast<unsigned long>(d.sensorsServed),
                static_cast<unsigned long>(d.sensorsDeferred),
                static_cast<unsigned long>(d.budgetHits),
                static_cast<unsigned>(d.maxUpdateUs));
  Serial.printf("stuckNow=%u stuckObservations=%lu frames=%lu dropped=%lu seq=%u\n",
                static_cast<unsigned>(d.stuckNow),
                static_cast<unsigned long>(d.stuckObservations),
                static_cast<unsigned long>(d.framesWritten),
                static_cast<unsigned long>(d.framesDropped),
                static_cast<unsigned>(d.frameSequence));

  for (uint8_t i = 0; i < node.count(); ++i) {
    const bno085::Sensor* s = node.sensor(i);
    if (s == nullptr) continue;
    const bno085::Diagnostics& sd = s->diagnostics();
    Serial.printf("s%u %-10s reports=%lu err=%s maxService=%luus recover=%u/%u\n",
                  static_cast<unsigned>(i), bno085::stateName(sd.state),
                  static_cast<unsigned long>(sd.reportsDecoded),
                  bno085::errorName(sd.lastError),
                  static_cast<unsigned long>(sd.maxServiceUs),
                  static_cast<unsigned>(sd.recoveryAttempts),
                  static_cast<unsigned>(sd.recoveryFailures));
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);

  managerConfig.sckPin = NODE_SCK_PIN;
  managerConfig.misoPin = NODE_MISO_PIN;
  managerConfig.mosiPin = NODE_MOSI_PIN;
  managerConfig.spiHz = NODE_SPI_HZ;
  // Per pass over the table, not per sensor. Sensor::update() bounds its own
  // visit; this bounds the whole rotation so the sketch keeps running.
  managerConfig.serviceBudgetUs = 4000;
  managerConfig.statusIntervalMs = 0;  // printed on demand

#if NODE_BINARY_OUTPUT
  // Text logging and binary frames cannot share one port, so logging is off.
  managerConfig.log = nullptr;
  managerConfig.logLevel = bno085::LogLevel::Off;
#else
  managerConfig.log = &logSink;
  managerConfig.logLevel = NODE_LOG_LEVEL;
#endif

#if NODE_BINARY_OUTPUT
  managerConfig.output = &outputSink;
  managerConfig.emitBinaryFrames = true;
#else
  managerConfig.output = nullptr;
  managerConfig.emitBinaryFrames = false;
#endif

  for (uint8_t i = 0; i < NODE_SENSOR_COUNT; ++i) {
    sensorConfigs[i] = bno085::SensorConfig(kWiring[i].cs, kWiring[i].intPin,
                                            kWiring[i].resetPin);
    sensorConfigs[i].wakePin = kWiring[i].wakePin;
    sensorConfigs[i].intervalUs = 10000;  // 100 Hz
    // The HAL objects are constructed after the configuration they read, so they
    // must be created here (in setup) with a stable config array.
    hals[i] = new bno085::Esp32SpiHal(bus, &SPI, managerConfig, sensorConfigs[i]);
    halPtrs[i] = hals[i];
  }

  const bno085::Status st =
      node.begin(managerConfig, halPtrs, sensorConfigs, NODE_SENSOR_COUNT);
  if (!st.ok()) {
    Serial.printf("node begin failed: %s (sensor %u)\n", st.str(), st.sensorId);
    return;
  }
  Serial.printf("node started: %u sensors\n", static_cast<unsigned>(node.count()));
}

void loop() {
  node.update();

  while (Serial.available() > 0) {
    const int c = Serial.read();
    if (c == 'd') {
      printNodeDiagnostics();
    } else if (c == 'r') {
      // Recover sensor 0 only. Nothing else is reset by this call.
      Serial.printf("recover s0 -> %s\n", node.recover(0).str());
      node.refreshDiagnostics();
    }
  }

  if (millis() - lastStatusMs >= 2000) {
    lastStatusMs = millis();
    const bno085::NodeDiagnostics& d = node.diagnostics();
    Serial.printf("[node] streaming=%u/%u reports=%lu deferred=%lu\n",
                  static_cast<unsigned>(d.streamingCount),
                  static_cast<unsigned>(d.sensorCount),
                  static_cast<unsigned long>(d.sensorsServed),
                  static_cast<unsigned long>(d.sensorsDeferred));
  }
}
