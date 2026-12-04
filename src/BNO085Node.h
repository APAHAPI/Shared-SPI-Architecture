#ifndef BNO085_NODE_H
#define BNO085_NODE_H

#include <cstdint>

#include "BNO085Config.h"
#include "BNO085Manager.h"
#include "BNO085Types.h"
#include "hal/IHal.h"
#include "output/BinaryEncoder.h"

namespace bno085 {

class Sensor;

// Node-level diagnostics. These describe the ESP32 node as a whole, not one
// device: how the scheduler spent its time, whether it had to defer work, and
// what the single output writer did.
struct NodeDiagnostics {
  uint8_t sensorCount = 0;
  uint8_t streamingCount = 0;   // Streaming + Degraded
  uint8_t failedCount = 0;      // terminal Failed

  // Scheduling. A pass is one update() call; the scheduler rotates over the
  // table so no sensor is permanently first.
  uint32_t updateCalls = 0;
  uint32_t sensorsServed = 0;   // sensor->update() calls made
  uint32_t sensorsDeferred = 0; // turns skipped because the pass budget ran out
  uint32_t budgetHits = 0;      // passes that ended early on serviceBudgetUs
  uint32_t passCount = 0;       // completed passes
  uint8_t lastPassServed = 0;
  uint8_t lastPassDeferred = 0;
  uint16_t maxUpdateUs = 0;
  uint16_t lastUpdateUs = 0;

  // A sensor with H_INTN still asserted after its bounded visit took its full
  // budget. It is counted, moved to the back of the rotation, and never allowed
  // to stop the others from being served.
  uint8_t stuckNow = 0;         // this pass
  uint32_t stuckObservations = 0;
  uint8_t maxStuckNow = 0;

  // The single output writer's counters (node-wide; per-sensor framesWritten is
  // deliberately left at zero in node mode).
  bool outputEnabled = false;
  uint32_t framesWritten = 0;
  uint32_t framesDropped = 0;
  uint32_t framesSuppressed = 0;
  uint16_t frameSequence = 0;
};

// One ESP32 node: owns the sensor table, the cooperative scheduler and the ONE
// output encoder for the node.
//
// Why this exists: an ESP32 node serves a bounded set of devices (design target
// 16) on one shared SPI bus and one host link. Independent Sensor objects give
// per-device protocol isolation, but the host link is a node resource: a frame
// sequence and a HELLO belong to the node, not to each sensor. Node is that
// owner. It does not wrap a single-instance driver — the Sensors it drives each
// own their own SHTP/SH-2 context.
//
// The caller owns the IHal objects and the shared SpiBusManager; they must
// outlive the node. `hals[0]` is used as the monotonic clock for the schedule
// (all HALs on one node read the same micros() domain); every other HAL is used
// only by its own sensor.
class Node {
 public:
  Node();
  ~Node();

  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;

  // Validates the table (through Manager::validate) before touching hardware,
  // starts every sensor, attaches the node's single encoder to them and emits
  // one HELLO carrying the sensor count. `output` and `emitBinaryFrames` in
  // `managerConfig` control the node writer; when either is absent the sensors
  // run with output disabled.
  //
  // Requires 1..kMaxSensors sensors and a non-zero serviceBudgetUs. On failure
  // nothing stays started.
  Status begin(const ManagerConfig& managerConfig, IHal* const* hals,
               const SensorConfig* sensorConfigs, uint8_t count);

  // Uses a default ManagerConfig.
  Status begin(IHal* const* hals, const SensorConfig* sensorConfigs,
               uint8_t count);

  // One cooperative pass over the table, bounded by the HAL clock:
  //   - sensors are visited in rotation starting at the cursor;
  //   - the pass stops once serviceBudgetUs has elapsed, but always serves at
  //     least one sensor so a busy device cannot stall every other one;
  //   - each sensor->update() is itself bounded (transfers per visit);
  //   - skipped sensors are counted and are first in the next pass.
  // No unbounded loop, no busy wait, no SPI inside an interrupt.
  void update();

  void end();

  bool active() const { return active_; }
  uint8_t count() const { return count_; }

  Sensor* sensor(uint8_t index);
  const Sensor* sensor(uint8_t index) const;

  const SensorConfig& config(uint8_t index) const;
  // The caller's configuration (with the output sink), not the copy the sensors
  // were started with.
  const ManagerConfig& managerConfig() const { return config_; }

  // Recomputes streaming/failed counts and copies the output counters. Called by
  // update(); call it after acting on a sensor directly (recover(), disable()).
  void refreshDiagnostics();
  const NodeDiagnostics& diagnostics() const { return diag_; }

  // Forwards to the addressed sensor only. A failing sensor never resets or
  // reconfigures another one through this API.
  Status recover(uint8_t index);

 private:
  Manager manager_;
  BinaryEncoder encoder_;
  ManagerConfig config_;
  IHal* clock_;
  uint8_t count_;
  uint8_t cursor_;
  bool active_;
  NodeDiagnostics diag_;
};

} // namespace bno085

#endif // BNO085_NODE_H
