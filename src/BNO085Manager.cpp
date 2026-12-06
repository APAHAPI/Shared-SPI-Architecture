#include "BNO085Manager.h"

#include <new>

#include "BNO085Sensor.h"

namespace bno085 {

namespace {

// ESP32-S3 exposes GPIO0..GPIO48. The portable core cannot know the target, so
// the manager validates against the widest range of the supported platform; a
// board with a smaller range rejects the pin in its HAL.
constexpr int8_t kMaxGpioPin = 48;

bool pinInRange(int8_t pin) { return pin >= 0 && pin <= kMaxGpioPin; }

bool pinValidOrUnset(int8_t pin) { return pin == -1 || pinInRange(pin); }

} // namespace

Manager::Manager()
    : managerConfig_(), configs_(), sensors_(), count_(0), active_(false) {
  for (uint8_t i = 0; i < kMaxSensors; ++i) sensors_[i] = nullptr;
}

Manager::~Manager() { end(); }

Status Manager::validate(const ManagerConfig& managerConfig,
                         IHal* const* hals, const SensorConfig* sensorConfigs,
                         uint8_t count) {
  if (count == 0) {
    return Status{Status::NoSensors, 0xFF};
  }
  if (count > kMaxSensors) {
    return Status{Status::InvalidConfig, 0xFF};
  }
  if (hals == nullptr || sensorConfigs == nullptr) {
    return Status{Status::InvalidConfig, 0xFF};
  }
  if (managerConfig.spiHz == 0 || managerConfig.spiHz > kSpiMaxHz) {
    return Status{Status::InvalidConfig, 0xFF};
  }

  const int8_t busPins[3] = {managerConfig.sckPin, managerConfig.misoPin,
                             managerConfig.mosiPin};
  for (uint8_t i = 0; i < 3; ++i) {
    if (!pinValidOrUnset(busPins[i])) {
      return Status{Status::InvalidConfig, 0xFF};
    }
  }
  for (uint8_t a = 0; a < 3; ++a) {
    for (uint8_t b = static_cast<uint8_t>(a + 1); b < 3; ++b) {
      if (busPins[a] >= 0 && busPins[a] == busPins[b]) {
        return Status{Status::DuplicatePin, 0xFF};
      }
    }
  }

  // A pin may appear at most once across all sensors and all roles. Unset
  // optional pins (-1) are not recorded, so polled/no-reset configurations are
  // allowed to repeat.
  bool used[kMaxGpioPin + 1] = {};

  for (uint8_t i = 0; i < count; ++i) {
    if (hals[i] == nullptr) {
      return Status{Status::InvalidConfig, i};
    }

    const SensorConfig& cfg = sensorConfigs[i];
    if (!pinInRange(cfg.csPin)) {
      return Status{Status::InvalidConfig, i};
    }
    if (!pinValidOrUnset(cfg.intPin) || !pinValidOrUnset(cfg.resetPin) ||
        !pinValidOrUnset(cfg.wakePin)) {
      return Status{Status::InvalidConfig, i};
    }
    if (cfg.report != Report::RotationVector &&
        cfg.report != Report::GameRotationVector) {
      return Status{Status::InvalidConfig, i};
    }
    if (!cfg.reportsValid()) {
      return Status{Status::InvalidConfig, i};
    }
    // Optional reports are declared but not implemented by the sensor state
    // machine; accepting them would silently do nothing.
    if (cfg.extraCount != 0) {
      return Status{Status::InvalidConfig, i};
    }

    const int8_t control[4] = {cfg.csPin, cfg.intPin, cfg.resetPin,
                               cfg.wakePin};
    for (uint8_t role = 0; role < 4; ++role) {
      const int8_t pin = control[role];
      if (pin == -1) {
        continue;
      }
      for (uint8_t bus = 0; bus < 3; ++bus) {
        if (pin == busPins[bus]) {
          return Status{Status::DuplicatePin, i};
        }
      }
      if (used[pin]) {
        return Status{Status::DuplicatePin, i};
      }
      used[pin] = true;
    }
  }

  return Status{Status::Ok, 0xFF};
}

Status Manager::begin(const ManagerConfig& managerConfig,
                      IHal* const* hals, const SensorConfig* sensorConfigs,
                      uint8_t count) {
  if (active_) {
    return Status{Status::AlreadyStarted, 0xFF};
  }

  const Status validation =
      validate(managerConfig, hals, sensorConfigs, count);
  if (!validation.ok()) {
    return validation;
  }

  // A failed begin() never leaves sensors behind, but start from a clean slate
  // so a repeated attempt is deterministic even after an earlier failure.
  releaseSensors();
  count_ = 0;

  managerConfig_ = managerConfig;
  for (uint8_t i = 0; i < count; ++i) {
    configs_[i] = sensorConfigs[i];
  }

  for (uint8_t i = 0; i < count; ++i) {
    sensors_[i] = new (std::nothrow) Sensor(*hals[i]);
    if (sensors_[i] == nullptr) {
      releaseSensors();
      return Status{Status::NoMemory, i};
    }
  }

  for (uint8_t i = 0; i < count; ++i) {
    const Status started = sensors_[i]->begin(managerConfig_, configs_[i], i);
    if (!started.ok()) {
      // Sensor::begin() may already have configured some pins before its HAL
      // failed. Sensor::end() is the only cleanup the HAL contract offers and
      // is idempotent, so call it for the failing sensor as well.
      for (uint8_t j = 0; j <= i; ++j) {
        sensors_[j]->end();
      }
      releaseSensors();
      return Status{started.code, i};
    }
  }

  count_ = count;
  active_ = true;
  return Status{Status::Ok, 0xFF};
}

Status Manager::begin(IHal* const* hals, const SensorConfig* sensorConfigs,
                      uint8_t count) {
  return begin(ManagerConfig(), hals, sensorConfigs, count);
}

void Manager::end() {
  for (uint8_t i = 0; i < count_; ++i) {
    if (sensors_[i] != nullptr) {
      sensors_[i]->end();
    }
  }
  releaseSensors();
  count_ = 0;
  active_ = false;
}

Sensor* Manager::sensor(uint8_t index) {
  return index < count_ ? sensors_[index] : nullptr;
}

const Sensor* Manager::sensor(uint8_t index) const {
  return index < count_ ? sensors_[index] : nullptr;
}

const SensorConfig& Manager::config(uint8_t index) const {
  return configs_[index < kMaxSensors ? index : 0];
}

void Manager::releaseSensors() {
  for (uint8_t i = 0; i < kMaxSensors; ++i) {
    delete sensors_[i];
    sensors_[i] = nullptr;
  }
}

} // namespace bno085
