#ifndef BNO085_MANAGER_H
#define BNO085_MANAGER_H

#include <cstdint>

#include "BNO085Config.h"
#include "BNO085Types.h"
#include "hal/IHal.h"

namespace bno085 {

class Sensor;

// Minimal multi-sensor owner and configuration validator (Phase 2, M1).
//
// The manager owns:
//   - one copy of ManagerConfig (the shared bus configuration),
//   - one copy of every SensorConfig,
//   - one Sensor object per sensor, created at begin() and destroyed at end().
//
// The caller owns the IHal objects (and therefore the shared SPI bus) and must
// keep them alive until the manager is ended or destroyed. The manager never
// stores pointers to the caller's ManagerConfig or SensorConfig arrays, so
// those may be temporaries or may change after begin().
//
// There is no scheduler and no output ownership here yet (M2/M5): call
// sensor(i)->update() from the application loop.
class Manager {
 public:
  Manager();
  ~Manager();

  Manager(const Manager&) = delete;
  Manager& operator=(const Manager&) = delete;

  // Validates the whole table before touching any HAL. `hals[i]` must be
  // non-null; `sensorConfigs[i]` is copied and assigned index i. On failure
  // nothing stays started and the manager remains inactive.
  Status begin(const ManagerConfig& managerConfig, IHal* const* hals,
               const SensorConfig* sensorConfigs, uint8_t count);

  // Uses a default ManagerConfig.
  Status begin(IHal* const* hals, const SensorConfig* sensorConfigs,
               uint8_t count);

  // Stops and destroys every sensor. Idempotent; safe after a failed begin()
  // and before another begin().
  void end();

  bool active() const { return active_; }
  uint8_t count() const { return count_; }

  // nullptr when index >= count().
  Sensor* sensor(uint8_t index);
  const Sensor* sensor(uint8_t index) const;

  // Manager-owned copies. index must be < count(); the reference stays valid
  // until end() or destruction.
  const SensorConfig& config(uint8_t index) const;
  // Valid while active(); after end() it retains the last successful config.
  const ManagerConfig& managerConfig() const { return managerConfig_; }

  // Pure validation with no side effects, so a table can be checked before
  // any HAL or bus is constructed.
  static Status validate(const ManagerConfig& managerConfig,
                         IHal* const* hals, const SensorConfig* sensorConfigs,
                         uint8_t count);

 private:
  void releaseSensors();

  ManagerConfig managerConfig_;
  SensorConfig configs_[kMaxSensors];
  Sensor* sensors_[kMaxSensors];
  uint8_t count_;
  bool active_;
};

} // namespace bno085

#endif // BNO085_MANAGER_H
