#include "BNO085Node.h"

#include "BNO085Sensor.h"

namespace bno085 {

Node::Node()
    : manager_(), encoder_(), config_(), clock_(nullptr), count_(0), cursor_(0),
      active_(false), diag_() {}

Node::~Node() { end(); }

Status Node::begin(const ManagerConfig& managerConfig, IHal* const* hals,
                   const SensorConfig* sensorConfigs, uint8_t count) {
  if (active_) return Status{Status::AlreadyStarted, 0xFF};
  if (count == 0) return Status{Status::NoSensors, 0xFF};
  if (count > kMaxSensors || hals == nullptr || sensorConfigs == nullptr) {
    return Status{Status::InvalidConfig, 0xFF};
  }
  // A zero budget would make "how much work per pass" undefined. The per-sensor
  // limit still bounds each visit, but the node refuses a configuration that
  // cannot express its own bound.
  if (managerConfig.serviceBudgetUs == 0) {
    return Status{Status::InvalidConfig, 0xFF};
  }
  if (hals[0] == nullptr) return Status{Status::InvalidConfig, 0};

  // The node is the single writer: the sensors get no sink of their own, so no
  // sensor can emit a HELLO or advance a private frame sequence.
  ManagerConfig sensorConfig = managerConfig;
  sensorConfig.output = nullptr;
  sensorConfig.emitBinaryFrames = false;

  const Status started =
      manager_.begin(sensorConfig, hals, sensorConfigs, count);
  if (!started.ok()) return started;

  config_ = managerConfig;
  clock_ = hals[0];

  const bool outputEnabled = managerConfig.emitBinaryFrames &&
                             managerConfig.output != nullptr;
  encoder_.attach(outputEnabled ? managerConfig.output : nullptr, nullptr);
  encoder_.reset();

  for (uint8_t i = 0; i < count; ++i) {
    Sensor* s = manager_.sensor(i);
    if (s != nullptr) {
      s->attachSharedEncoder(outputEnabled ? &encoder_ : nullptr);
    }
  }

  count_ = count;
  cursor_ = 0;
  active_ = true;
  diag_ = NodeDiagnostics();
  diag_.outputEnabled = outputEnabled;

  // One HELLO for the node, carrying the real sensor count, before any report.
  if (outputEnabled) {
    encoder_.writeHello(count, kLibraryVersion, clock_->timeUs());
  }

  refreshDiagnostics();
  return Status{Status::Ok, 0xFF};
}

Status Node::begin(IHal* const* hals, const SensorConfig* sensorConfigs,
                   uint8_t count) {
  return begin(ManagerConfig(), hals, sensorConfigs, count);
}

void Node::update() {
  if (!active_ || count_ == 0 || clock_ == nullptr) return;

  const uint32_t startUs = clock_->timeUs();
  const uint32_t budgetUs = config_.serviceBudgetUs;

  uint8_t visited = 0;
  uint8_t served = 0;
  uint8_t deferred = 0;
  uint8_t stuck = 0;

  for (uint8_t n = 0; n < count_; ++n) {
    const uint8_t index = static_cast<uint8_t>((cursor_ + n) % count_);
    // The budget is checked before each turn except the first: a pass always
    // makes progress, so a device that hogs the bus cannot freeze the node.
    if (served > 0 && static_cast<uint32_t>(clock_->timeUs() - startUs) >= budgetUs) {
      deferred = static_cast<uint8_t>(count_ - n);
      ++diag_.budgetHits;
      break;
    }

    Sensor* s = manager_.sensor(index);
    ++visited;
    if (s == nullptr) continue;

    const State state = s->state();
    const bool terminal = (state == State::Failed || state == State::Disabled ||
                           state == State::Unconfigured);
    if (!terminal) {
      s->update();
      ++served;
      ++diag_.sensorsServed;
      if (s->interruptPending()) {
        ++stuck;
        ++diag_.stuckObservations;
      }
    }
  }

  // Rotate by what was visited, not by what succeeded, so a failure cannot pin
  // the cursor and starve the sensors after it.
  if (visited > 0) {
    cursor_ = static_cast<uint8_t>((cursor_ + visited) % count_);
  }

  const uint32_t elapsed = clock_->timeUs() - startUs;
  const uint16_t elapsedClamped =
      (elapsed > 0xFFFFu) ? static_cast<uint16_t>(0xFFFFu)
                          : static_cast<uint16_t>(elapsed);
  diag_.lastUpdateUs = elapsedClamped;
  if (elapsedClamped > diag_.maxUpdateUs) diag_.maxUpdateUs = elapsedClamped;

  ++diag_.updateCalls;
  ++diag_.passCount;
  diag_.lastPassServed = served;
  diag_.lastPassDeferred = deferred;
  diag_.sensorsDeferred += deferred;
  diag_.stuckNow = stuck;
  if (stuck > diag_.maxStuckNow) diag_.maxStuckNow = stuck;

  refreshDiagnostics();
}

void Node::end() {
  manager_.end();
  encoder_.attach(nullptr, nullptr);
  encoder_.reset();
  count_ = 0;
  cursor_ = 0;
  active_ = false;
  clock_ = nullptr;
  diag_ = NodeDiagnostics();
}

Sensor* Node::sensor(uint8_t index) {
  return active_ ? manager_.sensor(index) : nullptr;
}

const Sensor* Node::sensor(uint8_t index) const {
  return active_ ? manager_.sensor(index) : nullptr;
}

const SensorConfig& Node::config(uint8_t index) const {
  return manager_.config(index);
}

void Node::refreshDiagnostics() {
  uint8_t streaming = 0;
  uint8_t failed = 0;
  for (uint8_t i = 0; i < count_; ++i) {
    const Sensor* s = manager_.sensor(i);
    if (s == nullptr) continue;
    if (s->streaming()) ++streaming;
    if (s->state() == State::Failed) ++failed;
  }
  diag_.sensorCount = count_;
  diag_.streamingCount = streaming;
  diag_.failedCount = failed;

  const BinaryEncoder::OutputStats& o = encoder_.outputStats();
  diag_.framesWritten = o.written;
  diag_.framesDropped = o.dropped();
  diag_.framesSuppressed = o.suppressed;
  diag_.frameSequence = encoder_.sequence();
}

Status Node::recover(uint8_t index) {
  if (!active_) return Status{Status::InvalidConfig, index};
  Sensor* s = manager_.sensor(index);
  if (s == nullptr) return Status{Status::InvalidConfig, index};
  return s->recover();
}

} // namespace bno085
