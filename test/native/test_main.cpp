// Host tests for the portable core. No Arduino, no hardware.
//
// The packet bytes below are constructed from the documented SHTP/SH-2 layouts
// (datasheet 1000-3927 and the SH-2 report definitions). They are spec-derived
// golden vectors, not captures from a physical device.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "BNO085Manager.h"
#include "BNO085Node.h"
#include "BNO085Sensor.h"
#include "diag/Logger.h"
#include "output/BinaryEncoder.h"
#include "sh2/Sh2Client.h"
#include "sh2/Sh2Codes.h"
#include "sh2/Sh2Reports.h"
#include "shtp/ShtpTransport.h"
#include "util/Crc16.h"
#include "util/TimeDelta.h"

#include "mock_hal.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void checkImpl(bool condition, const char* expression, const char* file, int line) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("    FAIL %s:%d  %s\n", file, line, expression);
  }
}

#define CHECK(cond) checkImpl((cond), #cond, __FILE__, __LINE__)

bool nearly(float a, float b, float epsilon = 1e-6f) {
  return std::fabs(a - b) <= epsilon;
}

// ---------------------------------------------------------------------------
// Packet construction helpers (all little-endian, matching the wire format)
// ---------------------------------------------------------------------------
void put16(std::vector<uint8_t>& v, size_t offset, uint16_t value) {
  v[offset] = static_cast<uint8_t>(value & 0xFF);
  v[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
}

void put32(std::vector<uint8_t>& v, size_t offset, uint32_t value) {
  v[offset] = static_cast<uint8_t>(value & 0xFF);
  v[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  v[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xFF);
  v[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

std::vector<uint8_t> makePacket(uint8_t channel, uint8_t sequence,
                                const std::vector<uint8_t>& payload,
                                bool continuation = false) {
  const uint16_t total = static_cast<uint16_t>(payload.size() + 4);
  uint16_t field = static_cast<uint16_t>(total & 0x7FFF);
  if (continuation) field = static_cast<uint16_t>(field | 0x8000);
  std::vector<uint8_t> packet;
  packet.push_back(static_cast<uint8_t>(field & 0xFF));
  packet.push_back(static_cast<uint8_t>((field >> 8) & 0xFF));
  packet.push_back(channel);
  packet.push_back(sequence);
  packet.insert(packet.end(), payload.begin(), payload.end());
  return packet;
}

// Raw 4-byte header, used to build malformed transfers.
std::vector<uint8_t> makeHeader(uint16_t lengthField, uint8_t channel,
                                uint8_t sequence) {
  std::vector<uint8_t> packet;
  packet.push_back(static_cast<uint8_t>(lengthField & 0xFF));
  packet.push_back(static_cast<uint8_t>((lengthField >> 8) & 0xFF));
  packet.push_back(channel);
  packet.push_back(sequence);
  return packet;
}

// Rotation vector report (ID 0x05, 14 bytes).
std::vector<uint8_t> makeRotationVector(uint8_t sequence, int16_t i, int16_t j,
                                        int16_t k, int16_t real, uint8_t accuracy,
                                        uint16_t delayTicks, uint16_t accuracyQ12) {
  std::vector<uint8_t> r(14, 0);
  r[0] = 0x05;
  r[1] = sequence;
  const uint8_t delayHigh = static_cast<uint8_t>((delayTicks >> 8) & 0x3F);
  r[2] = static_cast<uint8_t>((accuracy & 0x03) | static_cast<uint8_t>(delayHigh << 2));
  r[3] = static_cast<uint8_t>(delayTicks & 0xFF);
  put16(r, 4, static_cast<uint16_t>(i));
  put16(r, 6, static_cast<uint16_t>(j));
  put16(r, 8, static_cast<uint16_t>(k));
  put16(r, 10, static_cast<uint16_t>(real));
  put16(r, 12, accuracyQ12);
  return r;
}

// Game rotation vector report (ID 0x08, 12 bytes, no accuracy word).
std::vector<uint8_t> makeGameRotationVector(uint8_t sequence, int16_t i,
                                            int16_t j, int16_t k, int16_t real,
                                            uint8_t accuracy,
                                            uint16_t delayTicks) {
  std::vector<uint8_t> r(12, 0);
  r[0] = 0x08;
  r[1] = sequence;
  const uint8_t delayHigh = static_cast<uint8_t>((delayTicks >> 8) & 0x3F);
  r[2] = static_cast<uint8_t>((accuracy & 0x03) |
                              static_cast<uint8_t>(delayHigh << 2));
  r[3] = static_cast<uint8_t>(delayTicks & 0xFF);
  put16(r, 4, static_cast<uint16_t>(i));
  put16(r, 6, static_cast<uint16_t>(j));
  put16(r, 8, static_cast<uint16_t>(k));
  put16(r, 10, static_cast<uint16_t>(real));
  return r;
}

// SH-2 timestamp report (0xFB base reference or 0xFA rebase, 5 bytes).
std::vector<uint8_t> makeTimestampReport(uint8_t reportId, uint32_t ticks) {
  std::vector<uint8_t> r(5, 0);
  r[0] = reportId;
  put32(r, 1, ticks);
  return r;
}

std::vector<uint8_t> makeProductId(uint32_t partNumber, uint32_t buildNumber,
                                   uint16_t patch, uint8_t major, uint8_t minor) {
  std::vector<uint8_t> r(16, 0);
  r[0] = 0xF8;
  r[1] = 1;  // reset cause
  r[2] = major;
  r[3] = minor;
  put32(r, 4, partNumber);
  put32(r, 8, buildNumber);
  put16(r, 12, patch);
  return r;
}

std::vector<uint8_t> makeCommandResponse(uint8_t command, uint8_t commandSeq,
                                         uint8_t hubStatus) {
  std::vector<uint8_t> r(16, 0);
  r[0] = 0xF1;
  r[1] = 0;
  r[2] = command;
  r[3] = commandSeq;
  r[4] = 0;
  r[5] = hubStatus;
  return r;
}

std::vector<uint8_t> makeGetFeatureResponse(uint8_t reportId, uint32_t intervalUs) {
  std::vector<uint8_t> r(17, 0);
  r[0] = 0xFC;
  r[1] = reportId;
  put32(r, 5, intervalUs);
  return r;
}

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------
struct TransportFixture {
  test::MockHal hal;
  bno085::Logger log;
  bno085::ShtpTransport shtp;
  int calls;
  uint8_t lastChannel;
  uint16_t lastLength;
  uint32_t lastTime;
  std::vector<uint8_t> lastPayload;

  TransportFixture()
      : hal(), log(), shtp(), calls(0), lastChannel(0xFF), lastLength(0),
        lastTime(0), lastPayload() {
    shtp.attach(&hal, &log, 0);
    shtp.setHandler(&TransportFixture::onChannel, this);
  }

  static void onChannel(void* context, uint8_t channel, const uint8_t* payload,
                        uint16_t len, uint32_t tUs) {
    TransportFixture* self = static_cast<TransportFixture*>(context);
    ++self->calls;
    self->lastChannel = channel;
    self->lastLength = len;
    self->lastTime = tUs;
    self->lastPayload.assign(payload, payload + len);
  }
};

struct Sh2Fixture {
  test::MockHal hal;
  bno085::Logger log;
  bno085::ShtpTransport shtp;
  bno085::Sh2Client sh2;
  int quaternionCalls;
  int resetCalls;
  bno085::Quaternion lastQuaternion;

  Sh2Fixture()
      : hal(), log(), shtp(), sh2(), quaternionCalls(0), resetCalls(0),
        lastQuaternion() {
    shtp.attach(&hal, &log, 0);
    sh2.attach(&shtp, &log, 0);
    shtp.setHandler(&Sh2Fixture::onChannel, this);
    bno085::Sh2Client::Handlers handlers;
    handlers.context = this;
    handlers.quaternion = &Sh2Fixture::onQuaternion;
    handlers.resetComplete = &Sh2Fixture::onReset;
    sh2.setHandlers(handlers);
  }

  static void onChannel(void* context, uint8_t channel, const uint8_t* payload,
                        uint16_t len, uint32_t tUs) {
    static_cast<Sh2Fixture*>(context)->sh2.handlePayload(channel, payload, len, tUs);
  }

  static void onQuaternion(void* context, const bno085::Quaternion& q) {
    Sh2Fixture* self = static_cast<Sh2Fixture*>(context);
    ++self->quaternionCalls;
    self->lastQuaternion = q;
  }

  static void onReset(void* context) {
    ++static_cast<Sh2Fixture*>(context)->resetCalls;
  }
};

struct SensorFixture {
  test::MockHal hal;
  test::BufferSink sink;
  bno085::ManagerConfig manager;
  bno085::SensorConfig config;
  bno085::Sensor sensor;

  SensorFixture()
      : hal(), sink(), manager(), config(10, -1, -1), sensor(hal) {
    manager.output = &sink;
    manager.emitBinaryFrames = true;
    manager.statusIntervalMs = 0;
    manager.log = nullptr;
    manager.spiHz = 1000000;
  }
};

// Runs the normal boot exchange. The mock clock does not advance, so every
// deadline is far away and each update performs exactly one stage.
void driveSensorToStreaming(SensorFixture& fx) {
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());

  fx.hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
  fx.hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Identifying);

  fx.hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Configuring);

  fx.sensor.update();  // set-feature (completes on send)
  fx.sensor.update();  // -> StageGetFeature

  // The hub emits the Get Feature Response itself once the new period is
  // applied; the host does not request it.
  fx.hal.queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x05, 10000)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);
}

// Boot exchange after startBoot() has already run; the sensor is Booting.
void finishBootToStreaming(SensorFixture& fx) {
  fx.hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
  fx.hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Identifying);

  fx.hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Configuring);

  fx.sensor.update();
  fx.sensor.update();

  fx.hal.queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x05, 10000)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);
}

// ---------------------------------------------------------------------------
// Manager fixtures
// ---------------------------------------------------------------------------
struct ManagerTable {
  test::MockHal hal[2];
  bno085::SensorConfig configs[2];
  bno085::IHal* hals[2];

  ManagerTable() : hal(), configs(), hals() {
    configs[0] = bno085::SensorConfig(10, 9, 8);
    configs[0].wakePin = 14;
    configs[1] = bno085::SensorConfig(7, 6, 5);
    configs[1].wakePin = 4;
    hals[0] = &hal[0];
    hals[1] = &hal[1];
  }
};

bno085::ManagerConfig managerConfigForTest() {
  bno085::ManagerConfig cfg;
  cfg.log = nullptr;
  cfg.emitBinaryFrames = false;
  cfg.statusIntervalMs = 0;
  return cfg;
}

// Drives one manager-owned sensor through the normal boot exchange.
void driveManagedSensor(bno085::Sensor& sensor, test::MockHal& hal) {
  hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
  hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  sensor.update();

  hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  sensor.update();

  sensor.update();  // set-feature
  sensor.update();  // -> get-feature stage

  hal.queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x05, 10000)));
  sensor.update();
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
void testCrc16() {
  const char* text = "123456789";
  CHECK(bno085::crc16CcittFalse(reinterpret_cast<const uint8_t*>(text), 9) == 0x29B1);

  const uint16_t partial =
      bno085::crc16CcittFalse(reinterpret_cast<const uint8_t*>(text), 4);
  const uint16_t rest =
      bno085::crc16CcittFalse(reinterpret_cast<const uint8_t*>(text) + 4, 5, partial);
  CHECK(rest == 0x29B1);
}

void testEncoderQuaternionFrame() {
  bno085::BinaryEncoder encoder;
  test::BufferSink sink;
  encoder.attach(&sink, nullptr);

  bno085::Quaternion q;
  q.rawX = 4096;    // 0.25
  q.rawY = -2048;   // -0.125
  q.rawZ = 0;
  q.rawW = 15872;   // 0.96875
  q.rawAccuracy = 0x0080;
  q.accuracy = bno085::Accuracy::High;
  q.tMeasUs = 1000;
  q.tHostUs = 2000;
  q.seq = 7;
  q.epoch = 2;

  CHECK(encoder.writeQuaternion(3, q));
  CHECK(sink.bytes.size() == 34);
  CHECK(sink.bytes[0] == 0xA5);
  CHECK(sink.bytes[1] == 0x5A);
  CHECK(sink.bytes[2] == 1);
  CHECK(sink.bytes[3] == 0x01);
  CHECK(bno085::sh2::readU16(&sink.bytes[4]) == 24);
  CHECK(bno085::sh2::readU16(&sink.bytes[6]) == 0);  // frame sequence
  CHECK(sink.bytes[8] == 3);
  CHECK(sink.bytes[11] == 7);    // sequence
  CHECK(sink.bytes[12] == 2);    // epoch
  CHECK(sink.bytes[13] == 14);   // Q14
  CHECK(bno085::sh2::readI16(&sink.bytes[14]) == 4096);
  CHECK(bno085::sh2::readI16(&sink.bytes[16]) == -2048);
  CHECK(bno085::sh2::readI16(&sink.bytes[22]) == 0x0080);
  CHECK(bno085::sh2::readU32(&sink.bytes[24]) == 1000);
  CHECK(bno085::sh2::readU32(&sink.bytes[28]) == 2000);

  const uint16_t expected = bno085::crc16CcittFalse(&sink.bytes[2], 6 + 24);
  CHECK(bno085::sh2::readU16(&sink.bytes[32]) == expected);
  CHECK(encoder.framesWritten() == 1);

  // A single flipped byte must invalidate the frame.
  std::vector<uint8_t> corrupted = sink.bytes;
  corrupted[20] ^= 0xFF;
  CHECK(bno085::crc16CcittFalse(&corrupted[2], 6 + 24) !=
        bno085::sh2::readU16(&corrupted[32]));
}

// Every output outcome must be distinguishable. The mock sink is the host-side
// abstraction of the Arduino Stream contract: capacity is reported before the
// write, and the write may accept less than requested.
void testEncoderOutputOutcomes() {
  bno085::BinaryEncoder encoder;
  test::CapacitySink sink;
  encoder.attach(&sink, nullptr);
  bno085::Quaternion q;

  // Success.
  CHECK(encoder.writeQuaternion(0, q));
  CHECK(encoder.lastResult() == bno085::BinaryEncoder::EmitResult::Ok);
  CHECK(encoder.framesWritten() == 1);
  CHECK(encoder.framesDropped() == 0);
  CHECK(encoder.sequence() == 1);
  CHECK(sink.writeCalls == 1);
  CHECK(sink.bytes.size() == 34);

  // Insufficient capacity: atomic drop, no bytes written, but a real attempt
  // consumes a frame sequence number.
  sink.clear();
  sink.capacity = 33;
  CHECK(!encoder.writeQuaternion(0, q));
  CHECK(encoder.lastResult() == bno085::BinaryEncoder::EmitResult::NoCapacity);
  CHECK(sink.writeCalls == 0);
  CHECK(sink.bytes.empty());
  CHECK(encoder.framesNoCapacity() == 1);
  CHECK(encoder.framesDropped() == 1);
  CHECK(encoder.sequence() == 2);

  // Zero-byte write (sink accepted nothing).
  sink.capacity = bno085::IOutputSink::npos;
  sink.accept = 0;
  sink.forcedReturn = 0;
  CHECK(!encoder.writeQuaternion(0, q));
  CHECK(encoder.lastResult() ==
        bno085::BinaryEncoder::EmitResult::FailedWrite);
  CHECK(sink.bytes.empty());
  CHECK(encoder.framesFailed() == 1);
  CHECK(encoder.sequence() == 3);

  // Partial write: the prefix is visible to the consumer and must be counted.
  sink.clear();
  sink.accept = 10;
  sink.forcedReturn = bno085::IOutputSink::npos;
  CHECK(!encoder.writeQuaternion(0, q));
  CHECK(encoder.lastResult() ==
        bno085::BinaryEncoder::EmitResult::PartialWrite);
  CHECK(sink.bytes.size() == 10);
  CHECK(encoder.framesPartial() == 1);
  CHECK(encoder.sequence() == 4);
  CHECK(encoder.framesWritten() == 1);
  CHECK(encoder.framesDropped() == 3);
}

void testEncoderDropThenRecovery() {
  bno085::BinaryEncoder encoder;
  test::CapacitySink sink;
  encoder.attach(&sink, nullptr);
  bno085::Quaternion q;

  // Three full-sink attempts, then capacity returns for the fourth frame.
  sink.capacity = 0;
  CHECK(!encoder.writeQuaternion(0, q));
  CHECK(!encoder.writeQuaternion(0, q));
  CHECK(!encoder.writeQuaternion(0, q));
  CHECK(encoder.framesNoCapacity() == 3);
  CHECK(encoder.framesDropped() == 3);
  CHECK(encoder.sequence() == 3);

  sink.capacity = bno085::IOutputSink::npos;
  CHECK(encoder.writeQuaternion(0, q));
  CHECK(encoder.framesWritten() == 1);
  CHECK(encoder.framesDropped() == 3);  // historical counters keep the loss
  CHECK(sink.bytes.size() == 34);
  CHECK(bno085::sh2::readU16(&sink.bytes[6]) == 3);  // consumer-visible gap

  // No sink is an intentional suppression, not loss: no sequence is consumed.
  bno085::BinaryEncoder quiet;
  quiet.attach(nullptr, nullptr);
  CHECK(!quiet.writeQuaternion(0, q));
  CHECK(quiet.lastResult() ==
        bno085::BinaryEncoder::EmitResult::Suppressed);
  CHECK(quiet.framesSuppressed() == 1);
  CHECK(quiet.framesDropped() == 0);
  CHECK(quiet.sequence() == 0);

  test::CapacitySink later;
  quiet.attach(&later, nullptr);
  CHECK(quiet.writeQuaternion(0, q));
  CHECK(bno085::sh2::readU16(&later.bytes[6]) == 0);  // no gap after suppression
}

void testShtpValidRotationVector() {
  TransportFixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(42, 4096, -2048, 0, 15872, 3, 0, 0x0080);
  fx.hal.queuePacket(makePacket(3, 7, report));

  CHECK(fx.shtp.service(5000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.lastChannel == 3);
  CHECK(fx.lastLength == 14);
  CHECK(fx.lastTime == 5000);
  CHECK(fx.lastPayload.size() == 14);
  CHECK(fx.lastPayload[0] == 0x05);
  CHECK(fx.shtp.stats().packets == 1);
  CHECK(fx.shtp.stats().sequenceGaps == 0);
}

void testShtpNoData() {
  TransportFixture fx;
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::NoData);
  CHECK(fx.calls == 0);
}

void testShtpZeroLengthIsSpurious() {
  TransportFixture fx;
  fx.hal.queuePacket(makeHeader(0, 3, 0));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Spurious);
  CHECK(fx.shtp.stats().spurious == 1);
  CHECK(fx.calls == 0);
}

void testShtpShortFragment() {
  TransportFixture fx;
  fx.hal.queuePacket(makeHeader(3, 3, 0));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Malformed);
  CHECK(fx.shtp.stats().shortFragments == 1);
  CHECK(fx.calls == 0);
}

void testShtpReservedLength() {
  TransportFixture fx;
  fx.hal.queuePacket(makeHeader(0xFFFF, 3, 0));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Malformed);
  CHECK(fx.shtp.stats().badFragments == 1);
}

void testShtpBadChannel() {
  TransportFixture fx;
  const std::vector<uint8_t> payload(6, 0xAA);
  fx.hal.queuePacket(makePacket(9, 0, payload));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Malformed);
  CHECK(fx.shtp.stats().badChannels == 1);
  CHECK(fx.calls == 0);
}

void testShtpOversizeTransfer() {
  TransportFixture fx;
  std::vector<uint8_t> payload(600, 0x55);  // declared length 604 > transfer buffer
  fx.hal.queuePacket(makePacket(3, 0, payload));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Oversize);
  CHECK(fx.shtp.stats().oversizePayloads == 1);
  CHECK(fx.calls == 0);
  CHECK(fx.hal.csAssertions == 1);
  CHECK(fx.hal.framingAborts == 0);
}

void testShtpPayloadExceedsPayloadBuffer() {
  TransportFixture fx;
  // Fits the transfer buffer (328 <= 512) but not the payload buffer (324 > 320).
  std::vector<uint8_t> payload(324, 0x11);
  fx.hal.queuePacket(makePacket(3, 0, payload));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Oversize);
  CHECK(fx.calls == 0);
  CHECK(fx.shtp.stats().oversizePayloads == 1);
  CHECK(fx.hal.csAssertions == 1);
  CHECK(fx.hal.framingAborts == 0);
}

// Regression for the oversized-transfer drain. The header is consumed inside the
// same CS assertion as the rest of the transfer, so the drain must clock exactly
// the remaining length - 4 bytes. Stopping short strands a tail; over-reading
// eats the next transfer's header. Both used to desynchronise the stream.
void testShtpOversizeDrainConsumesWholeTransfer() {
  TransportFixture fx;
  const std::vector<uint8_t> payload(600, 0x5A);  // 604 bytes total
  fx.hal.queuePacket(makePacket(0, 0, payload));

  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Oversize);
  CHECK(fx.shtp.stats().oversizePayloads == 1);
  CHECK(fx.hal.queue.empty());     // nothing stranded on the wire
  CHECK(fx.hal.partialPos == 0);
  CHECK(fx.hal.csAssertions == 1); // header + drain in ONE assertion
  CHECK(fx.hal.framingAborts == 0);
  CHECK(!fx.hal.csAsserted);
  CHECK(fx.shtp.stats().badFragments == 0);
  CHECK(fx.shtp.stats().shortFragments == 0);

  // The device must now be idle instead of holding a 4-byte tail.
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::NoData);

  // A real report arriving right after the advertisement still decodes.
  fx.hal.queuePacket(makePacket(3, 0, makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0)));
  CHECK(fx.shtp.service(3000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.lastChannel == 3);
  CHECK(fx.hal.csAssertions == 2);
  CHECK(fx.shtp.stats().badFragments == 0);
  CHECK(fx.shtp.stats().shortFragments == 0);
}

// A fragmented transfer: the oversized first fragment is drained in its own CS
// assertion, and the following continuation fragment is a separate device
// presentation with its own assertion. It is consumed and rejected (there is no
// assembly path at this buffer size) without poisoning the stream.
void testShtpOversizeContinuationChain() {
  TransportFixture fx;
  const std::vector<uint8_t> first(548, 0x11);   // 552, continuation set
  const std::vector<uint8_t> second(300, 0x22);  // 304, continuation set
  fx.hal.queuePacket(makePacket(0, 0, first, true));
  fx.hal.queuePacket(makePacket(0, 1, second, true));

  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Oversize);
  CHECK(fx.hal.csAssertions == 1);
  CHECK(fx.hal.csDeassertions == 1);
  CHECK(fx.hal.framingAborts == 0);
  CHECK(fx.hal.queue.size() == 1);  // fragment 2 waits for its own CS

  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Malformed);
  CHECK(fx.shtp.stats().badFragments == 1);
  CHECK(fx.hal.csAssertions == 2);
  CHECK(fx.hal.framingAborts == 0);
  CHECK(fx.hal.queue.empty());
  CHECK(!fx.hal.csAsserted);

  // The stream is still usable afterwards.
  const std::vector<uint8_t> report =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.hal.queuePacket(makePacket(3, 1, report));
  CHECK(fx.shtp.service(3000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.hal.csAssertions == 3);
}

void testShtpUnexpectedContinuation() {
  TransportFixture fx;
  const std::vector<uint8_t> payload(6, 0x22);
  fx.hal.queuePacket(makePacket(3, 0, payload, true));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Malformed);
  CHECK(fx.shtp.stats().badFragments == 1);
  CHECK(fx.calls == 0);
}

void testShtpBusError() {
  TransportFixture fx;
  fx.hal.intState = true;
  fx.hal.failTransfers = true;
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::BusError);
  CHECK(fx.shtp.stats().rxErrors == 1);
}

void testShtpSequenceGapIsCounted() {
  TransportFixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.hal.queuePacket(makePacket(3, 0, report));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Ok);
  fx.hal.queuePacket(makePacket(3, 3, report));
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Ok);
  CHECK(fx.shtp.stats().sequenceGaps == 1);
}

// ---------------------------------------------------------------------------
// SPI framing: CS / transaction-boundary regressions
//
// The BNO085 re-presents and drops a pending transfer when CS is released, so an
// entire SHTP transfer must be clocked inside ONE CS assertion. The old mock
// treated a 4-byte read as a free peek and hid the defect; these cases pin the
// boundary down instead of only checking the final byte array.
// ---------------------------------------------------------------------------

void testShtpSingleCsPerPacket() {
  TransportFixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(10, 0, 0, 0, 16384, 3, 0, 0);
  const std::vector<uint8_t> packet = makePacket(3, 0, report);
  fx.hal.queuePacket(packet);

  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Ok);
  CHECK(fx.hal.csAssertions == 1);
  CHECK(fx.hal.csDeassertions == 1);
  CHECK(fx.hal.framingAborts == 0);
  CHECK(fx.hal.csViolations == 0);
  CHECK(!fx.hal.csAsserted);
  CHECK(fx.hal.maxBytesPerAssertion == static_cast<uint32_t>(packet.size()));
}

void testShtpHeaderAndPayloadSameTransaction() {
  TransportFixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(11, 0, 0, 0, 16384, 3, 0, 0);
  const std::vector<uint8_t> packet = makePacket(3, 0, report);
  fx.hal.queuePacket(packet);

  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.lastLength == report.size());
  // Exactly one packet's worth of bytes was clocked, all with CS asserted.
  CHECK(fx.hal.bytesWhileCs == static_cast<uint32_t>(packet.size()));
}

// The defect itself: header and payload in two separate CS assertions. The mock
// must lose the payload, exactly like the hardware did.
void testMockSplitReadLosesPayload() {
  test::MockHal hal;
  const std::vector<uint8_t> payload(14, 0xAA);
  const std::vector<uint8_t> packet = makePacket(3, 0, payload);
  hal.queuePacket(packet);

  uint8_t header[4];
  CHECK(hal.beginRead());
  CHECK(hal.read(header, 4));
  hal.endRead();  // CS released between header and payload
  CHECK(hal.framingAborts == 1);

  std::vector<uint8_t> body(packet.size(), 0xEE);
  CHECK(hal.beginRead());
  CHECK(hal.read(body.data(), body.size()));
  hal.endRead();

  CHECK(body[0] == 0x00);  // dropped, not re-presented
  CHECK(hal.queue.empty());
  CHECK(hal.partialPos == 0);

  // Continuing a packet after CS was released is rejected.
  CHECK(!hal.read(body.data(), 4));
  CHECK(hal.csViolations == 1);
}

// The measured startup advertisement is 276 bytes (272-byte payload) and must be
// read coherently as one normal transfer, not drained.
void testShtpAdvertisement276Consumed() {
  TransportFixture fx;
  std::vector<uint8_t> adv(272, 0x00);
  const uint8_t head[14] = {0x00, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x80,
                            0x06, '1',  '.',  '0',  '.',  '0'};
  std::memcpy(adv.data(), head, sizeof(head));

  fx.hal.queuePacket(makePacket(0, 0, adv));
  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.lastChannel == 0);
  CHECK(fx.lastLength == 272);
  CHECK(fx.lastPayload[9] == '1');
  CHECK(fx.lastPayload[10] == '.');
  CHECK(fx.lastPayload[13] == '0');
  CHECK(fx.shtp.stats().oversizePayloads == 0);
  CHECK(fx.shtp.stats().badFragments == 0);
  CHECK(fx.shtp.stats().sequenceGaps == 0);
  CHECK(fx.hal.csAssertions == 1);
  CHECK(fx.hal.framingAborts == 0);

  // The next packet is unaffected.
  const std::vector<uint8_t> report =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.hal.queuePacket(makePacket(3, 0, report));
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Ok);
  CHECK(fx.lastChannel == 3);
}

// A mid-transfer bus failure must still release CS and leave the bus usable. The
// next packet must decode normally.
void testShtpMidTransferFailureReleasesCs() {
  TransportFixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.hal.queuePacket(makePacket(3, 0, report));
  fx.hal.failReadAtByte = 4;  // header clocks, payload read fails

  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::BusError);
  CHECK(fx.shtp.stats().rxErrors == 1);
  CHECK(!fx.hal.csAsserted);
  CHECK(fx.hal.csAssertions == fx.hal.csDeassertions);
  CHECK(fx.hal.framingAborts == 1);

  fx.hal.failReadAtByte = -1;
  fx.hal.queuePacket(makePacket(3, 1, report));
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.lastChannel == 3);
  CHECK(!fx.hal.csAsserted);
}

// Fragment handling: the sender sets the continuation bit on every fragment
// after the first, so a continuation with no assembly in progress is out of
// sequence. It must be clocked out in its own CS assertion, rejected cleanly,
// and must not poison the next packet or strand bytes on the wire.
void testShtpContinuationFragmentRejectedCleanly() {
  TransportFixture fx;
  fx.hal.queuePacket(makePacket(3, 0, std::vector<uint8_t>(6, 0x33), true));

  CHECK(fx.shtp.service(1000) == bno085::ShtpResult::Malformed);
  CHECK(fx.shtp.stats().badFragments == 1);
  CHECK(fx.calls == 0);
  CHECK(!fx.hal.csAsserted);
  CHECK(fx.hal.csAssertions == 1);
  CHECK(fx.hal.csDeassertions == 1);
  CHECK(fx.hal.framingAborts == 0);
  CHECK(fx.hal.queue.empty());

  // The next complete packet still decodes, and its sequence is tracked.
  const std::vector<uint8_t> report =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.hal.queuePacket(makePacket(3, 1, report));
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Ok);
  CHECK(fx.calls == 1);
  CHECK(fx.lastChannel == 3);
  CHECK(fx.lastLength == report.size());
  CHECK(fx.shtp.stats().sequenceGaps == 0);
  CHECK(fx.hal.csAssertions == 2);
  CHECK(fx.hal.framingAborts == 0);
}

void testSh2ProductId() {
  Sh2Fixture fx;
  fx.sh2.requestProductIds(1000);
  fx.hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1234u, 5, 3, 2)));
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Ok);

  const bno085::ProductInfo& p = fx.sh2.productInfo();
  CHECK(p.valid);
  CHECK(p.partNumber == 10004158u);
  CHECK(p.buildNumber == 1234u);
  CHECK(p.patch == 5);
  CHECK(p.major == 3);
  CHECK(p.minor == 2);
  CHECK(p.entries == 1);
}

void testSh2SetFeatureBytes() {
  Sh2Fixture fx;
  CHECK(fx.sh2.setFeature(0x05, 60000, 1000));
  CHECK(fx.hal.sent.size() == 1);

  const std::vector<uint8_t>& frame = fx.hal.sent.back();
  const std::vector<uint8_t> expected = {
      0x15, 0x00, 0x02, 0x00,  // SHTP: 21-byte transfer, control channel, seq 0
      0xFD,                    // SENSORHUB_SET_FEATURE_CMD
      0x05,                    // featureReportId = Rotation Vector
      0x00,                    // flags
      0x00, 0x00,              // changeSensitivity (u16)
      0x60, 0xEA, 0x00, 0x00,  // reportInterval_uS = 60000 (LE)
      0x00, 0x00, 0x00, 0x00,  // batchInterval_uS
      0x00, 0x00, 0x00, 0x00}; // sensorSpecific
  CHECK(frame == expected);

  // Reference behaviour: completion is send success, not a 0xF1 response.
  CHECK(fx.sh2.cmdState() == bno085::Sh2Client::CmdState::Ok);
  CHECK(!fx.sh2.busy());

  // A second request must not alter byte 1 and must start at the next SHTP seq.
  CHECK(fx.sh2.setFeature(0x05, 10000, 2000));
  CHECK(fx.hal.sent.size() == 2);
  std::vector<uint8_t> expectedSecond = expected;
  expectedSecond[3] = 0x01;  // SHTP sequence
  expectedSecond[9] = 0x10;  // 10000 = 0x00002710
  expectedSecond[10] = 0x27;
  CHECK(fx.hal.sent.back() == expectedSecond);
}

void testSh2ExpectFeatureResponse() {
  Sh2Fixture fx;
  CHECK(fx.sh2.expectFeatureResponse(0x05, 1000, 250000));
  CHECK(fx.hal.sent.empty());  // waiting, not requesting
  CHECK(fx.sh2.busy());
  CHECK(fx.sh2.featureState() == bno085::Sh2Client::CmdState::Pending);

  std::vector<uint8_t> response = makeGetFeatureResponse(0x05, 10000);
  fx.sh2.handlePayload(2, response.data(),
                       static_cast<uint16_t>(response.size()), 2000);
  CHECK(fx.sh2.featureState() == bno085::Sh2Client::CmdState::Ok);
  CHECK(fx.sh2.grantedIntervalUs() == 10000);
  CHECK(!fx.sh2.busy());
}

void testSh2ExpectFeatureResponseTimeout() {
  Sh2Fixture fx;
  CHECK(fx.sh2.expectFeatureResponse(0x05, 1000, 5000));
  fx.sh2.pollTimeouts(5999);
  CHECK(fx.sh2.featureState() == bno085::Sh2Client::CmdState::Pending);
  fx.sh2.pollTimeouts(6000);
  CHECK(fx.sh2.featureState() == bno085::Sh2Client::CmdState::Timeout);
  CHECK(!fx.sh2.busy());
  CHECK(fx.sh2.stats().timeouts == 1);
}

void testSh2RotationVectorDecode() {
  Sh2Fixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(42, 4096, -2048, 0, 15872, 3, 0, 0x0080);
  fx.sh2.handlePayload(3, report.data(), static_cast<uint16_t>(report.size()), 100000);

  CHECK(fx.quaternionCalls == 1);
  const bno085::Quaternion& q = fx.lastQuaternion;
  CHECK(q.valid);
  CHECK(q.rawX == 4096);
  CHECK(q.rawY == -2048);
  CHECK(q.rawZ == 0);
  CHECK(q.rawW == 15872);
  CHECK(nearly(q.x, 0.25f));
  CHECK(nearly(q.y, -0.125f));
  CHECK(nearly(q.z, 0.0f));
  CHECK(nearly(q.w, 0.96875f));
  CHECK(q.accuracy == bno085::Accuracy::High);
  CHECK(q.rawAccuracy == 0x0080);
  CHECK(q.seq == 42);
  CHECK(q.tHostUs == 100000);
  CHECK(q.tMeasUs == 100000);  // no base reference: delta starts at 0
  CHECK(q.source == bno085::Report::RotationVector);
}

void testSh2GameRotationVectorDecode() {
  Sh2Fixture fx;
  // 90 degrees about the sensor Z axis: k = real = 16384 / sqrt(2) = 11585.
  const std::vector<uint8_t> report =
      makeGameRotationVector(9, 0, 0, 11585, 11585, 0, 0);
  fx.sh2.handlePayload(3, report.data(),
                       static_cast<uint16_t>(report.size()), 50000);

  CHECK(fx.quaternionCalls == 1);
  const bno085::Quaternion& q = fx.lastQuaternion;
  CHECK(q.valid);
  CHECK(q.source == bno085::Report::GameRotationVector);
  CHECK(q.rawX == 0);
  CHECK(q.rawZ == 11585);
  CHECK(q.rawW == 11585);
  CHECK(nearly(q.z, 11585.0f / 16384.0f));
  CHECK(nearly(q.w, 11585.0f / 16384.0f));
  // GRV carries no accuracy-estimate word; the report adds no 0x0C/0x0D bytes.
  CHECK(q.rawAccuracy == 0);
  CHECK(q.accuracy == bno085::Accuracy::Unreliable);
  CHECK(q.seq == 9);
  const float norm = std::sqrt(q.w * q.w + q.z * q.z);
  CHECK(nearly(norm, 1.0f, 1e-4f));
  CHECK(nearly(2.0f * std::acos(q.w) * 57.29578f, 90.0f, 0.01f));
}

void testSh2AccuracyStatusDecoding() {
  const bno085::Accuracy expected[4] = {
      bno085::Accuracy::Unreliable, bno085::Accuracy::Low,
      bno085::Accuracy::Medium, bno085::Accuracy::High};
  for (uint8_t value = 0; value < 4; ++value) {
    Sh2Fixture fx;
    const std::vector<uint8_t> report =
        makeRotationVector(1, 0, 0, 0, 16384, value, 0, 0);
    fx.sh2.handlePayload(3, report.data(),
                         static_cast<uint16_t>(report.size()), 0);
    CHECK(fx.quaternionCalls == 1);
    CHECK(fx.lastQuaternion.accuracy == expected[value]);
  }

  // The delay occupies status bits 7:2 and must not leak into the accuracy.
  Sh2Fixture fx;
  const std::vector<uint8_t> delayed =
      makeRotationVector(1, 0, 0, 0, 16384, 0, 0x3FF, 0);
  fx.sh2.handlePayload(3, delayed.data(),
                       static_cast<uint16_t>(delayed.size()), 0);
  CHECK(fx.lastQuaternion.accuracy == bno085::Accuracy::Unreliable);
  CHECK(fx.lastQuaternion.delayTicks == 0x3FF);
}

void testGameRotationVectorTruncatedAndBadId() {
  Sh2Fixture fx;
  std::vector<uint8_t> report = makeGameRotationVector(1, 0, 0, 0, 16384, 0, 0);
  report.resize(11);
  fx.sh2.handlePayload(3, report.data(),
                       static_cast<uint16_t>(report.size()), 0);
  CHECK(fx.quaternionCalls == 0);
  CHECK(fx.sh2.stats().unknownReports == 1);

  bno085::sh2::GameRotationVector grv;
  std::vector<uint8_t> wrong = makeGameRotationVector(1, 0, 0, 0, 16384, 0, 0);
  wrong[0] = 0x07;
  CHECK(!bno085::sh2::decodeGameRotationVector(wrong.data(), 12, grv));

  std::vector<uint8_t> shortGrv = makeGameRotationVector(1, 0, 0, 0, 16384, 0, 0);
  shortGrv.resize(8);
  CHECK(!bno085::sh2::decodeGameRotationVector(shortGrv.data(), 8, grv));
}

void testQuaternionSignEquivalence() {
  // q and -q are the same orientation. The decoder preserves the device sign,
  // so both encodings must give the same rotation angle and unit norm.
  Sh2Fixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(1, 11585, 0, 0, 11585, 3, 0, 0);
  fx.sh2.handlePayload(3, report.data(),
                       static_cast<uint16_t>(report.size()), 0);
  const bno085::Quaternion a = fx.lastQuaternion;

  Sh2Fixture negated;
  const std::vector<uint8_t> mirrored =
      makeRotationVector(1, -11585, 0, 0, -11585, 3, 0, 0);
  negated.sh2.handlePayload(3, mirrored.data(),
                            static_cast<uint16_t>(mirrored.size()), 0);
  const bno085::Quaternion b = negated.lastQuaternion;

  CHECK(nearly(2.0f * std::acos(a.w), 2.0f * std::acos(-b.w), 1e-5f));
  CHECK(nearly(std::sqrt(a.w * a.w + a.x * a.x), 1.0f, 1e-4f));
  CHECK(nearly(std::sqrt(b.w * b.w + b.x * b.x), 1.0f, 1e-4f));
  CHECK(a.rawX == -b.rawX);
  CHECK(a.rawW == -b.rawW);
}

void testSensorAcceptsGameRotationVector() {
  SensorFixture fx;
  fx.config.report = bno085::Report::GameRotationVector;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  CHECK(fx.sensor.diagnostics().primaryReport ==
        bno085::Report::GameRotationVector);

  fx.hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
  fx.hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Identifying);

  fx.hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Configuring);

  fx.sensor.update();  // set feature 0x08 (completes on send)
  fx.sensor.update();  // -> StageGetFeature

  // Only the configured report's response lets the sensor reach Streaming.
  fx.hal.queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x08, 10000)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);

  fx.hal.queuePacket(
      makePacket(3, 0, makeGameRotationVector(0, 0, 0, 11585, 11585, 0, 0)));
  fx.sensor.update();
  bno085::Quaternion q;
  CHECK(fx.sensor.latest(q));
  CHECK(q.source == bno085::Report::GameRotationVector);
  CHECK(fx.sensor.diagnostics().reportsDecoded == 1);
}

void testSh2DelayField() {
  Sh2Fixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(1, 0, 0, 0, 16384, 0, 300, 0);
  fx.sh2.handlePayload(3, report.data(), static_cast<uint16_t>(report.size()), 100000);
  CHECK(fx.quaternionCalls == 1);
  CHECK(fx.lastQuaternion.delayTicks == 300);
  CHECK(fx.lastQuaternion.tMeasUs == 130000);  // 100000 + 300*100
  CHECK(fx.lastQuaternion.accuracy == bno085::Accuracy::Unreliable);
}

void testSh2BaseTimestampRef() {
  Sh2Fixture fx;
  std::vector<uint8_t> payload = makeTimestampReport(0xFB, 200);
  const std::vector<uint8_t> rv =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  payload.insert(payload.end(), rv.begin(), rv.end());

  fx.sh2.handlePayload(3, payload.data(), static_cast<uint16_t>(payload.size()),
                       100000);
  CHECK(fx.quaternionCalls == 1);
  CHECK(fx.lastQuaternion.tMeasUs == 80000);  // 100000 - 200*100
  CHECK(fx.sh2.stats().baseTimestampRefs == 1);
  CHECK(fx.sh2.epoch() == 0);  // a base reference is not a discontinuity
}

void testSh2TimestampRebaseAdds() {
  Sh2Fixture fx;
  std::vector<uint8_t> payload = makeTimestampReport(0xFB, 200);
  const std::vector<uint8_t> rebase = makeTimestampReport(0xFA, 50);
  payload.insert(payload.end(), rebase.begin(), rebase.end());
  const std::vector<uint8_t> first =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  const std::vector<uint8_t> second =
      makeRotationVector(2, 0, 0, 0, 16384, 3, 0, 0);
  payload.insert(payload.end(), first.begin(), first.end());
  payload.insert(payload.end(), second.begin(), second.end());

  fx.sh2.handlePayload(3, payload.data(), static_cast<uint16_t>(payload.size()),
                       100000);
  CHECK(fx.quaternionCalls == 2);
  CHECK(fx.lastQuaternion.tMeasUs == 85000);  // -200 + 50 ticks
  CHECK(fx.sh2.epoch() == 1);                 // rebase marks a discontinuity
}

void testSh2TimestampRebaseSigned() {
  Sh2Fixture fx;
  std::vector<uint8_t> payload = makeTimestampReport(0xFB, 200);
  // 0xFFFFFFCE = -50 as int32.
  const std::vector<uint8_t> rebase = makeTimestampReport(0xFA, 0xFFFFFFCEu);
  payload.insert(payload.end(), rebase.begin(), rebase.end());
  const std::vector<uint8_t> rv =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  payload.insert(payload.end(), rv.begin(), rv.end());

  fx.sh2.handlePayload(3, payload.data(), static_cast<uint16_t>(payload.size()),
                       100000);
  CHECK(fx.quaternionCalls == 1);
  CHECK(fx.lastQuaternion.tMeasUs == 75000);  // -200 - 50 ticks
}

void testSh2TimestampDeltaIsPerPayload() {
  Sh2Fixture fx;
  std::vector<uint8_t> firstPayload = makeTimestampReport(0xFB, 200);
  const std::vector<uint8_t> firstReport =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  firstPayload.insert(firstPayload.end(), firstReport.begin(), firstReport.end());
  fx.sh2.handlePayload(3, firstPayload.data(),
                       static_cast<uint16_t>(firstPayload.size()), 100000);
  CHECK(fx.lastQuaternion.tMeasUs == 80000);

  // No reference in the next payload: the delta starts at 0, as in the
  // reference implementation; it must not inherit the previous payload's delta.
  const std::vector<uint8_t> secondReport =
      makeRotationVector(2, 0, 0, 0, 16384, 3, 0, 0);
  fx.sh2.handlePayload(3, secondReport.data(),
                       static_cast<uint16_t>(secondReport.size()), 200000);
  CHECK(fx.lastQuaternion.tMeasUs == 200000);
}

void testSh2TimestampOnControlChannelIgnored() {
  Sh2Fixture fx;
  const std::vector<uint8_t> ref = makeTimestampReport(0xFB, 200);
  fx.sh2.handlePayload(2, ref.data(), static_cast<uint16_t>(ref.size()), 100000);

  const std::vector<uint8_t> rv =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.sh2.handlePayload(3, rv.data(), static_cast<uint16_t>(rv.size()), 100000);
  CHECK(fx.lastQuaternion.tMeasUs == 100000);  // control-channel 0xFB had no effect
  CHECK(fx.sh2.stats().baseTimestampRefs == 0);
  CHECK(fx.sh2.epoch() == 0);
}

void testSh2TimestampKnownExample() {
  Sh2Fixture fx;
  std::vector<uint8_t> payload = makeTimestampReport(0xFB, 120);
  const std::vector<uint8_t> rv =
      makeRotationVector(7, 0, 0, 0, 16384, 3, 150, 0);
  payload.insert(payload.end(), rv.begin(), rv.end());

  fx.sh2.handlePayload(3, payload.data(), static_cast<uint16_t>(payload.size()),
                       1000000);
  CHECK(fx.quaternionCalls == 1);
  // tMeas = 1,000,000 + (-120 + 150) * 100 = 1,003,000 us.
  CHECK(fx.lastQuaternion.tMeasUs == 1003000);
}

void testSh2TimestampNoReferenceStartsAtZero() {
  Sh2Fixture fx;
  const std::vector<uint8_t> rv =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  fx.sh2.handlePayload(3, rv.data(), static_cast<uint16_t>(rv.size()), 123456);
  CHECK(fx.quaternionCalls == 1);
  // The reference initialises referenceDelta to 0, not to a 12 ms guess.
  CHECK(fx.lastQuaternion.tMeasUs == 123456);
}

void testSh2TimestampWrapsWithHostCounter() {
  Sh2Fixture fx;
  const std::vector<uint8_t> rv =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 10, 0);
  fx.sh2.handlePayload(3, rv.data(), static_cast<uint16_t>(rv.size()),
                       0xFFFFFF00u);
  CHECK(fx.quaternionCalls == 1);
  // 0xFFFFFF00 + 10*100 = 0xFFFFFF00 + 0x3E8 = 0x1000002E8; the low 32 bits
  // are 0x2E8 = 744. The reference keeps a 64-bit value, but this record field
  // is 32 bit and wraps with the host micros() counter.
  CHECK(fx.lastQuaternion.tMeasUs == 744u);
}

void testSh2TimestampBeforeZeroWraps() {
  Sh2Fixture fx;
  std::vector<uint8_t> payload = makeTimestampReport(0xFB, 200);
  const std::vector<uint8_t> rv =
      makeRotationVector(1, 0, 0, 0, 16384, 3, 0, 0);
  payload.insert(payload.end(), rv.begin(), rv.end());

  fx.sh2.handlePayload(3, payload.data(), static_cast<uint16_t>(payload.size()),
                       1000);
  CHECK(fx.quaternionCalls == 1);
  // 1000 - 200*100 = -19000; the record carries the low 32 bits.
  CHECK(fx.lastQuaternion.tMeasUs == 0xFFFFB5C8u);
}

// ---------------------------------------------------------------------------
// Example diagnostic: signed host-minus-measurement difference
// ---------------------------------------------------------------------------
void testTimeDeltaPositive() {
  // A normal report: the measurement instant precedes the host observation.
  CHECK(bno085::timeDeltaUs(1003000u, 1000000u) == 3000);
  CHECK(bno085::timeDeltaUs(1u, 0u) == 1);
}

void testTimeDeltaZero() {
  CHECK(bno085::timeDeltaUs(0u, 0u) == 0);
  CHECK(bno085::timeDeltaUs(0xDEADBEEFu, 0xDEADBEEFu) == 0);
}

void testTimeDeltaNegative() {
  // tMeas later than tHost must stay negative, never wrap to a huge latency.
  CHECK(bno085::timeDeltaUs(1000u, 1200u) == -200);
  CHECK(bno085::timeDeltaUs(0u, 1u) == -1);
}

void testTimeDeltaRollover() {
  // 32-bit micros() wrap: 0xFFFFFFF0 -> 0x00000032 is 66 us forward.
  CHECK(bno085::timeDeltaUs(50u, 0xFFFFFFF0u) == 66);
  CHECK(bno085::timeDeltaUs(0xFFFFFFF0u, 50u) == -66);
  CHECK(bno085::timeDeltaUs(0u, 0xFFFFFFFFu) == 1);
  CHECK(bno085::timeDeltaUs(0xFFFFFFFFu, 0u) == -1);
}

void testTimeDeltaBoundary() {
  // Largest exactly representable difference.
  CHECK(bno085::timeDeltaUs(0x7FFFFFFFu, 0u) == INT32_MAX);
  CHECK(bno085::timeDeltaUs(0u, 0x7FFFFFFFu) == -INT32_MAX);
  // Exactly half the counter range: the documented ambiguity limit.
  CHECK(bno085::timeDeltaUs(0u, 0x80000000u) == INT32_MIN);
  CHECK(bno085::timeDeltaUs(0x80000000u, 0u) == INT32_MIN);
  CHECK(bno085::timeDeltaUs(0x80000001u, 0u) == INT32_MIN + 1);
  CHECK(bno085::timeDeltaUs(0x7FFFFFFFu, 0xFFFFFFFFu) == INT32_MIN);
}

void testSh2DuplicateSuppression() {
  Sh2Fixture fx;
  const std::vector<uint8_t> report =
      makeRotationVector(9, 0, 0, 0, 16384, 3, 0, 0);
  fx.sh2.handlePayload(3, report.data(), static_cast<uint16_t>(report.size()), 50000);
  fx.sh2.handlePayload(3, report.data(), static_cast<uint16_t>(report.size()), 50000);
  CHECK(fx.quaternionCalls == 1);
  CHECK(fx.sh2.stats().duplicates == 1);
  CHECK(fx.sh2.stats().reports == 1);
}

void testSh2ReportGap() {
  Sh2Fixture fx;
  std::vector<uint8_t> first = makeRotationVector(10, 0, 0, 0, 16384, 3, 0, 0);
  std::vector<uint8_t> second = makeRotationVector(13, 0, 0, 0, 16384, 3, 0, 0);
  fx.sh2.handlePayload(3, first.data(), static_cast<uint16_t>(first.size()), 10000);
  fx.sh2.handlePayload(3, second.data(), static_cast<uint16_t>(second.size()), 20000);
  CHECK(fx.quaternionCalls == 2);
  CHECK(fx.sh2.stats().reportGaps == 2);  // 11 and 12 missing
}

void testSh2UnknownReportStopsCleanly() {
  Sh2Fixture fx;
  std::vector<uint8_t> payload;
  payload.push_back(0x7E);  // unknown report id
  payload.push_back(0x00);
  fx.sh2.handlePayload(3, payload.data(), static_cast<uint16_t>(payload.size()), 1000);
  CHECK(fx.quaternionCalls == 0);
  CHECK(fx.sh2.stats().unknownReports == 1);
}

void testSh2SetFeatureNoAckWait() {
  Sh2Fixture fx;
  fx.sh2.setTimeoutMs(100);
  CHECK(fx.sh2.setFeature(0x05, 10000, 1000));
  CHECK(!fx.sh2.busy());
  CHECK(fx.sh2.cmdState() == bno085::Sh2Client::CmdState::Ok);

  // The reference completes set-feature on send; a missing 0xF1 must not time out.
  fx.sh2.pollTimeouts(1000 + 100000);
  CHECK(fx.sh2.cmdState() == bno085::Sh2Client::CmdState::Ok);
  CHECK(fx.sh2.stats().timeouts == 0);
  CHECK(fx.sh2.lastError() == bno085::ErrorCode::None);
}

void testSh2LateSetFeatureAckIgnored() {
  Sh2Fixture fx;
  CHECK(fx.sh2.setFeature(0x05, 10000, 1000));

  // A hub that does send 0xF1 must not fail the request or change the result.
  fx.hal.queuePacket(makePacket(2, 0, makeCommandResponse(0xFD, 0, 1)));
  CHECK(fx.shtp.service(2000) == bno085::ShtpResult::Ok);
  CHECK(fx.sh2.cmdState() == bno085::Sh2Client::CmdState::Ok);
  CHECK(fx.sh2.stats().unexpectedResponses == 1);
  CHECK(fx.sh2.stats().badResponses == 0);
}

void testSh2ResetComplete() {
  Sh2Fixture fx;
  fx.sh2.handlePayload(1, reinterpret_cast<const uint8_t*>("\x01"), 1, 1000);
  CHECK(fx.resetCalls == 1);
  CHECK(fx.sh2.epoch() == 1);
}

void testSensorInitializationSequence() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());

  // Advertisement on channel 0 and reset-complete on channel 1.
  fx.hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
  fx.hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Identifying);
  // Identifying only: no command has been written yet. (The old suite checked
  // `sent` here, but the mock also recorded read filler bytes there, so it never
  // actually proved that anything had been written.)
  CHECK(fx.hal.sent.empty());

  // Next pass is the identify request: one 6-byte SHTP transfer on control.
  fx.sensor.update();
  CHECK(fx.hal.sent.size() == 1);
  CHECK(fx.hal.sent[0].size() == 6);
  CHECK(fx.hal.sent[0][2] == bno085::shtp::kChannelControl);
  CHECK(fx.hal.sent[0][4] == bno085::sh2::kProdIdReq);

  fx.hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Configuring);
  CHECK(fx.sensor.productInfo().valid);

  fx.sensor.update();  // sends set-feature
  CHECK(fx.hal.sent.size() == 2);
  CHECK(fx.hal.sent[1][2] == bno085::shtp::kChannelControl);
  CHECK(fx.hal.sent[1][4] == bno085::sh2::kSetFeatureCmd);

  // No 0xF1 is queued: the reference completes set-feature on send, so the
  // stage advances without an acknowledgement.
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Configuring);

  // The host waits for the hub's own Get Feature Response; it must not send a
  // second request whose answer would still describe the old configuration.
  CHECK(fx.hal.sent.size() == 2);

  fx.hal.queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x05, 10000)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);
  CHECK(fx.sensor.diagnostics().grantedIntervalUs == 10000);

  fx.hal.queuePacket(
      makePacket(3, 0, makeRotationVector(1, 4096, 0, 0, 15872, 3, 0, 0)));
  fx.sensor.update();

  bno085::Quaternion q;
  CHECK(fx.sensor.latest(q));
  CHECK(q.valid);
  CHECK(nearly(q.x, 0.25f));
  CHECK(fx.sensor.diagnostics().reportsDecoded == 1);
  CHECK(!fx.sensor.latest(q));  // edge-triggered
}

// Hardware-discovered boot ordering: the advertisement can arrive while the hub
// is still booting. Only reset-complete is a readiness signal, so the command
// phase must not start before it. Sending the product-id request after the
// advertisement alone produced a hub-status reply and then a timeout.
void testSensorWaitsForResetComplete() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());

  fx.hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Booting);
  CHECK(fx.hal.sent.empty());

  fx.hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Identifying);
  CHECK(fx.hal.sent.empty());

  fx.sensor.update();
  CHECK(fx.hal.sent.size() == 1);
  CHECK(fx.hal.sent[0][4] == bno085::sh2::kProdIdReq);
}

void testSensorBootTimeout() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  CHECK(fx.sensor.state() == bno085::State::Booting);

  fx.hal.advance(400000);  // beyond the 300 ms boot budget
  fx.sensor.update();

  // A boot timeout is recoverable: the sensor waits out the first backoff.
  CHECK(fx.sensor.state() == bno085::State::Recovering);
  CHECK(fx.sensor.lastError() == bno085::ErrorCode::BootTimeout);
  CHECK(fx.sensor.diagnostics().lastRecoveryReason ==
        bno085::ErrorCode::BootTimeout);
  CHECK(fx.sensor.diagnostics().recoveryAttempts == 1);
  CHECK(fx.sensor.diagnostics().recoveryFailures == 1);
  CHECK(!fx.sensor.diagnostics().recoveryTerminal);
}

void testSensorRecoverySucceeds() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  fx.hal.advance(400000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Recovering);

  // Backoff is bounded: still waiting one microsecond early.
  fx.hal.advance(249999);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Recovering);
  fx.hal.advance(1);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Booting);

  finishBootToStreaming(fx);
  CHECK(fx.sensor.diagnostics().recoverySuccesses == 1);
  CHECK(fx.sensor.diagnostics().recoveryAttempts == 0);
  CHECK(!fx.sensor.diagnostics().recoveryTerminal);
}

void testSensorRecoveryExhaustsAndTerminates() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());

  const uint16_t backoffMs[5] = {250, 500, 1000, 2000, 4000};
  for (uint8_t i = 0; i < 5; ++i) {
    fx.hal.advance(400000);  // fail the boot window
    fx.sensor.update();
    CHECK(fx.sensor.state() == bno085::State::Recovering);
    CHECK(fx.sensor.diagnostics().recoveryAttempts == i + 1);

    // The retry must not happen before its backoff elapses.
    fx.hal.advance(static_cast<uint32_t>(backoffMs[i]) * 1000u - 1u);
    fx.sensor.update();
    CHECK(fx.sensor.state() == bno085::State::Recovering);
    fx.hal.advance(1);
    fx.sensor.update();
    CHECK(fx.sensor.state() == bno085::State::Booting);
  }

  const uint32_t callsBefore = fx.hal.transferCalls;
  fx.hal.advance(400000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Failed);
  CHECK(fx.sensor.diagnostics().recoveryTerminal);
  CHECK(fx.sensor.diagnostics().recoveryFailures == 6);
  CHECK(fx.sensor.diagnostics().lastRecoveryReason ==
        bno085::ErrorCode::BootTimeout);

  // A terminal failure does not hang the caller: update() is still cheap and
  // must not touch the bus.
  fx.hal.advance(1000000);
  fx.sensor.update();
  CHECK(fx.hal.transferCalls == callsBefore);
}

void testSensorManualRecoveryAfterTerminal() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());

  const uint16_t backoffMs[5] = {250, 500, 1000, 2000, 4000};
  for (uint8_t i = 0; i < 5; ++i) {
    fx.hal.advance(400000);
    fx.sensor.update();
    fx.hal.advance(static_cast<uint32_t>(backoffMs[i]) * 1000u);
    fx.sensor.update();
  }
  fx.hal.advance(400000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Failed);

  CHECK(fx.sensor.recover().ok());
  CHECK(fx.sensor.state() == bno085::State::Recovering);
  CHECK(!fx.sensor.diagnostics().recoveryTerminal);
  CHECK(fx.sensor.diagnostics().recoveryAttempts == 1);

  const bno085::Status second = fx.sensor.recover();
  CHECK(second.code == bno085::Status::RecoveryRateLimited);

  fx.hal.advance(250000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Booting);
  finishBootToStreaming(fx);
  CHECK(fx.sensor.state() == bno085::State::Streaming);
  CHECK(fx.sensor.diagnostics().recoverySuccesses == 1);
}

void testSensorTransportFailureTriggersRecovery() {
  SensorFixture fx;
  driveSensorToStreaming(fx);

  fx.hal.intState = true;
  fx.hal.failTransfers = true;
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Recovering);
  CHECK(fx.sensor.diagnostics().lastRecoveryReason ==
        bno085::ErrorCode::SpiRead);
  CHECK(fx.sensor.diagnostics().recoveryFailures == 1);

  fx.hal.failTransfers = false;
  fx.hal.intState = false;
  fx.hal.advance(250000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Booting);

  finishBootToStreaming(fx);
  CHECK(fx.sensor.state() == bno085::State::Streaming);
  CHECK(fx.sensor.diagnostics().recoverySuccesses == 1);
}

void testSensorSilenceTriggersRecovery() {
  SensorFixture fx;
  driveSensorToStreaming(fx);

  fx.hal.advance(100000);  // beyond the report-silence window (75 ms)
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Degraded);
  CHECK(fx.sensor.diagnostics().lastError == bno085::ErrorCode::NoReports);

  // Degraded is not terminal: stay silent long enough to start recovery.
  fx.hal.advance(2000000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Recovering);
  CHECK(fx.sensor.diagnostics().lastRecoveryReason ==
        bno085::ErrorCode::NoReports);
}

void testSensorOutputDropsAreObservable() {
  SensorFixture fx;
  test::CapacitySink capped;
  capped.capacity = 0;  // sink is permanently full for this test
  fx.manager.output = &capped;

  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  CHECK(fx.sensor.diagnostics().outputEnabled);
  CHECK(fx.sensor.diagnostics().framesNoCapacity == 1);  // hello

  finishBootToStreaming(fx);
  CHECK(fx.sensor.diagnostics().framesWritten == 0);
  CHECK(fx.sensor.diagnostics().framesNoCapacity >= 2);  // + init result
  CHECK(fx.sensor.diagnostics().framesDropped ==
        fx.sensor.diagnostics().framesNoCapacity);
  CHECK(fx.sensor.diagnostics().lastOutputError ==
        bno085::ErrorCode::OutputOverflow);

  // The sink recovers; the next report is emitted with a sequence gap that
  // reflects every dropped attempt.
  const uint32_t droppedBefore = fx.sensor.diagnostics().framesNoCapacity;
  capped.capacity = bno085::IOutputSink::npos;
  fx.hal.queuePacket(
      makePacket(3, 0, makeRotationVector(1, 4096, 0, 0, 15872, 3, 0, 0)));
  fx.sensor.update();

  CHECK(fx.sensor.diagnostics().framesWritten == 1);
  CHECK(fx.sensor.diagnostics().framesNoCapacity == droppedBefore);
  CHECK(capped.bytes.size() == 34);
  CHECK(bno085::sh2::readU16(&capped.bytes[6]) == droppedBefore);
}

void testSensorOutputUnavailableIsReported() {
  SensorFixture fx;
  fx.manager.output = nullptr;
  fx.manager.emitBinaryFrames = true;

  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  CHECK(!fx.sensor.diagnostics().outputEnabled);
  CHECK(fx.sensor.diagnostics().lastOutputError ==
        bno085::ErrorCode::OutputUnavailable);
  CHECK(fx.sensor.diagnostics().framesDropped == 0);  // nothing was expected
}

void testSensorObservationTimestampSharedByDrain() {
  SensorFixture fx;
  driveSensorToStreaming(fx);

  // Two reports queued; one update drains both and stamps them with the same
  // polled INT observation time, not the physical edge time.
  fx.hal.queuePacket(
      makePacket(3, 0, makeRotationVector(1, 0, 0, 0, 16384, 3, 10, 0)));
  fx.hal.queuePacket(
      makePacket(3, 1, makeRotationVector(2, 0, 0, 0, 16384, 3, 20, 0)));
  const uint32_t observedAt = fx.hal.clockUs;
  fx.sensor.update();

  CHECK(fx.sensor.diagnostics().reportsDecoded == 2);
  bno085::Quaternion q;
  CHECK(fx.sensor.latest(q));
  CHECK(q.seq == 2);
  CHECK(q.tHostUs == observedAt);
  // tMeas is still the hub measurement time (0 + 20 ticks * 100 us).
  CHECK(q.tMeasUs == observedAt + 2000);
}

void testSensorRejectsUnsupportedReport() {
  SensorFixture fx;
  fx.config.report = bno085::Report::GeomagneticRotationVector;
  const bno085::Status status = fx.sensor.begin(fx.manager, fx.config, 0);
  CHECK(!status.ok());
  CHECK(status.code == bno085::Status::InvalidConfig);
  CHECK(fx.sensor.lastError() == bno085::ErrorCode::UnsupportedReport);
}

void testSensorSurvivesMalformedPacket() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  fx.hal.queuePacket(makePacket(0, 0, std::vector<uint8_t>(4, 0)));
  fx.hal.queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  fx.sensor.update();
  fx.hal.queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  fx.sensor.update();
  fx.sensor.update();
  fx.hal.queuePacket(makePacket(2, 1, makeCommandResponse(0xFD, 0, 0)));
  fx.sensor.update();
  fx.sensor.update();
  fx.hal.queuePacket(makePacket(2, 2, makeGetFeatureResponse(0x05, 10000)));
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Streaming);

  // Malformed transfer: short fragment.
  fx.hal.queuePacket(makeHeader(3, 3, 0));
  fx.sensor.update();

  // The next valid report must still be decoded.
  fx.hal.queuePacket(
      makePacket(3, 1, makeRotationVector(1, 0, 4096, 0, 15872, 2, 0, 0)));
  fx.sensor.update();

  bno085::Quaternion q;
  CHECK(fx.sensor.latest(q));
  CHECK(q.valid);
  CHECK(q.accuracy == bno085::Accuracy::Medium);
}

void testSensorRecoverBackoff() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  CHECK(fx.sensor.recover().ok());
  CHECK(fx.sensor.state() == bno085::State::Recovering);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Recovering);  // still in backoff
  fx.hal.advance(300000);
  fx.sensor.update();
  CHECK(fx.sensor.state() == bno085::State::Booting);
}

// ---------------------------------------------------------------------------
// Manager (M1)
// ---------------------------------------------------------------------------
void testManagerSingleSensor() {
  ManagerTable t;
  bno085::Manager mgr;
  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 1);

  CHECK(st.ok());
  CHECK(mgr.active());
  CHECK(mgr.count() == 1);
  CHECK(mgr.sensor(0) != nullptr);
  CHECK(mgr.sensor(1) == nullptr);
  CHECK(mgr.sensor(0)->index() == 0);
  CHECK(mgr.sensor(0)->state() == bno085::State::Booting);
  CHECK(mgr.config(0).csPin == 10);
  CHECK(mgr.managerConfig().spiHz == managerConfigForTest().spiHz);
  CHECK(t.hal[0].beginCalls == 1);
  CHECK(t.hal[1].beginCalls == 0);

  mgr.end();
  CHECK(!mgr.active());
  CHECK(mgr.count() == 0);
  CHECK(mgr.sensor(0) == nullptr);
  CHECK(t.hal[0].endCalls == 1);
}

void testManagerTwoSensors() {
  ManagerTable t;
  bno085::Manager mgr;
  CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());

  CHECK(mgr.count() == 2);
  CHECK(mgr.sensor(0)->index() == 0);
  CHECK(mgr.sensor(1)->index() == 1);
  CHECK(mgr.config(0).csPin == 10);
  CHECK(mgr.config(1).csPin == 7);
  CHECK(t.hal[0].beginCalls == 1);
  CHECK(t.hal[1].beginCalls == 1);
  CHECK(mgr.sensor(0)->state() == bno085::State::Booting);
  CHECK(mgr.sensor(1)->state() == bno085::State::Booting);
}

void testManagerDuplicateCs() {
  ManagerTable t;
  t.configs[1].csPin = t.configs[0].csPin;
  bno085::Manager mgr;
  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(st.code == bno085::Status::DuplicatePin);
  CHECK(st.sensorId == 1);
  CHECK(!mgr.active());
  CHECK(mgr.count() == 0);
  CHECK(mgr.sensor(0) == nullptr);
  CHECK(t.hal[0].beginCalls == 0);
  CHECK(t.hal[1].beginCalls == 0);
}

void testManagerDuplicateInt() {
  ManagerTable t;
  t.configs[1].intPin = t.configs[0].intPin;
  bno085::Manager mgr;
  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(st.code == bno085::Status::DuplicatePin);
  CHECK(st.sensorId == 1);
  CHECK(!mgr.active());
  CHECK(t.hal[0].beginCalls == 0);
  CHECK(t.hal[1].beginCalls == 0);
}

void testManagerDuplicateNrst() {
  ManagerTable t;
  t.configs[1].resetPin = t.configs[0].resetPin;
  bno085::Manager mgr;
  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(st.code == bno085::Status::DuplicatePin);
  CHECK(st.sensorId == 1);
  CHECK(!mgr.active());
}

void testManagerDuplicateWake() {
  ManagerTable t;
  t.configs[1].wakePin = t.configs[0].wakePin;
  bno085::Manager mgr;
  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(st.code == bno085::Status::DuplicatePin);
  CHECK(st.sensorId == 1);
  CHECK(!mgr.active());
}

// A pin may not be reused across roles either: sensor 1's INT cannot be
// sensor 0's CS.
void testManagerCrossRolePinReuse() {
  ManagerTable t;
  t.configs[1].intPin = t.configs[0].csPin;
  bno085::Manager mgr;
  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(st.code == bno085::Status::DuplicatePin);
  CHECK(st.sensorId == 1);
  CHECK(!mgr.active());
}

void testManagerRejectsControlPinOnBusPin() {
  const int8_t busPins[3] = {12, 13, 11};
  for (int k = 0; k < 3; ++k) {
    ManagerTable t;
    bno085::ManagerConfig cfg = managerConfigForTest();
    cfg.sckPin = -1;
    cfg.misoPin = -1;
    cfg.mosiPin = -1;
    if (k == 0) cfg.sckPin = busPins[k];
    if (k == 1) cfg.misoPin = busPins[k];
    if (k == 2) cfg.mosiPin = busPins[k];
    t.configs[0].csPin = busPins[k];

    bno085::Manager mgr;
    const bno085::Status st = mgr.begin(cfg, t.hals, t.configs, 1);
    CHECK(st.code == bno085::Status::DuplicatePin);
    CHECK(st.sensorId == 0);
    CHECK(!mgr.active());
  }

  // The check covers INT/RST/WAKE too, not just CS.
  ManagerTable t;
  bno085::ManagerConfig cfg = managerConfigForTest();
  cfg.sckPin = 12;
  t.configs[0].intPin = 12;
  bno085::Manager mgr;
  CHECK(mgr.begin(cfg, t.hals, t.configs, 1).code ==
        bno085::Status::DuplicatePin);
}

void testManagerRejectsInvalidConfig() {
  ManagerTable t;
  bno085::Manager mgr;
  const bno085::ManagerConfig good = managerConfigForTest();

  CHECK(mgr.begin(good, t.hals, t.configs, 0).code ==
        bno085::Status::NoSensors);

  bno085::IHal* many[static_cast<size_t>(bno085::kMaxSensors) + 1] = {};
  CHECK(bno085::Manager::validate(
            good, many, t.configs,
            static_cast<uint8_t>(bno085::kMaxSensors + 1))
            .code == bno085::Status::InvalidConfig);

  CHECK(bno085::Manager::validate(good, nullptr, t.configs, 1).code ==
        bno085::Status::InvalidConfig);
  CHECK(bno085::Manager::validate(good, t.hals, nullptr, 1).code ==
        bno085::Status::InvalidConfig);

  bno085::IHal* nullHal[1] = {nullptr};
  CHECK(bno085::Manager::validate(good, nullHal, t.configs, 1).code ==
        bno085::Status::InvalidConfig);

  bno085::SensorConfig c = t.configs[0];
  c.csPin = -1;
  CHECK(bno085::Manager::validate(good, t.hals, &c, 1).code ==
        bno085::Status::InvalidConfig);
  c = t.configs[0];
  c.csPin = 49;
  CHECK(bno085::Manager::validate(good, t.hals, &c, 1).code ==
        bno085::Status::InvalidConfig);
  c = t.configs[0];
  c.intPin = 49;
  CHECK(bno085::Manager::validate(good, t.hals, &c, 1).code ==
        bno085::Status::InvalidConfig);
  c = t.configs[0];
  c.report = bno085::Report::GeomagneticRotationVector;
  CHECK(bno085::Manager::validate(good, t.hals, &c, 1).code ==
        bno085::Status::InvalidConfig);
  c = t.configs[0];
  c.intervalUs = bno085::kMinIntervalUs - 1;
  CHECK(bno085::Manager::validate(good, t.hals, &c, 1).code ==
        bno085::Status::InvalidConfig);
  c = t.configs[0];
  c.extraCount = 1;
  CHECK(bno085::Manager::validate(good, t.hals, &c, 1).code ==
        bno085::Status::InvalidConfig);

  bno085::ManagerConfig bad = good;
  bad.spiHz = 0;
  CHECK(bno085::Manager::validate(bad, t.hals, t.configs, 1).code ==
        bno085::Status::InvalidConfig);
  bad = good;
  bad.spiHz = bno085::kSpiMaxHz + 1;
  CHECK(bno085::Manager::validate(bad, t.hals, t.configs, 1).code ==
        bno085::Status::InvalidConfig);
  bad = good;
  bad.sckPin = 49;
  CHECK(bno085::Manager::validate(bad, t.hals, t.configs, 1).code ==
        bno085::Status::InvalidConfig);
  bad = good;
  bad.sckPin = 12;
  bad.mosiPin = 12;
  CHECK(bno085::Manager::validate(bad, t.hals, t.configs, 1).code ==
        bno085::Status::DuplicatePin);

  // Validation is pure: no HAL was opened.
  CHECK(t.hal[0].beginCalls == 0);
  CHECK(t.hal[1].beginCalls == 0);
}

void testManagerAssignsIndices() {
  ManagerTable t;
  bno085::Manager mgr;

  CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());
  CHECK(mgr.sensor(0)->index() == 0);
  CHECK(mgr.sensor(1)->index() == 1);
  CHECK(mgr.config(0).csPin == 10);
  CHECK(mgr.config(1).csPin == 7);

  mgr.end();
  CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());
  CHECK(mgr.sensor(0)->index() == 0);
  CHECK(mgr.sensor(1)->index() == 1);
}

void testManagerCopiesConfiguration() {
  test::MockHal hal0;
  bno085::IHal* hals[1] = {&hal0};
  bno085::Manager mgr;

  {
    bno085::ManagerConfig cfg = managerConfigForTest();
    cfg.spiHz = 1000000;
    bno085::SensorConfig sc(10, 9, 8);
    sc.wakePin = 14;
    CHECK(mgr.begin(cfg, hals, &sc, 1).ok());

    // Caller-side objects may change or disappear after begin().
    cfg.spiHz = 3000000;
    sc.csPin = 4;
    sc.wakePin = 5;
  }

  CHECK(mgr.managerConfig().spiHz == 1000000);
  CHECK(mgr.config(0).csPin == 10);
  CHECK(mgr.config(0).wakePin == 14);
  CHECK(mgr.sensor(0)->config().csPin == 10);
  CHECK(mgr.sensor(0)->config().wakePin == 14);
}

void testManagerInitializesMultipleSensors() {
  ManagerTable t;
  bno085::Manager mgr;
  CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());

  driveManagedSensor(*mgr.sensor(0), t.hal[0]);
  driveManagedSensor(*mgr.sensor(1), t.hal[1]);

  CHECK(mgr.sensor(0)->state() == bno085::State::Streaming);
  CHECK(mgr.sensor(1)->state() == bno085::State::Streaming);
  CHECK(mgr.sensor(0)->diagnostics().grantedIntervalUs == 10000);
  CHECK(mgr.sensor(1)->diagnostics().grantedIntervalUs == 10000);
  CHECK(mgr.sensor(0)->diagnostics().reportsDecoded == 0);
  CHECK(mgr.sensor(1)->diagnostics().reportsDecoded == 0);

  t.hal[0].queuePacket(makePacket(
      3, 0, makeRotationVector(1, 4096, 0, 0, 15872, 3, 0, 0)));
  t.hal[1].queuePacket(makePacket(
      3, 0, makeRotationVector(1, 0, 4096, 0, 15872, 3, 0, 0)));
  mgr.sensor(0)->update();
  mgr.sensor(1)->update();

  bno085::Quaternion q0;
  bno085::Quaternion q1;
  CHECK(mgr.sensor(0)->latest(q0));
  CHECK(mgr.sensor(1)->latest(q1));
  CHECK(nearly(q0.x, 0.25f));
  CHECK(nearly(q1.y, 0.25f));
  CHECK(mgr.sensor(0)->diagnostics().reportsDecoded == 1);
  CHECK(mgr.sensor(1)->diagnostics().reportsDecoded == 1);
}

void testManagerFirstSensorBeginFailure() {
  ManagerTable t;
  t.hal[0].beginResult =
      bno085::Status{bno085::Status::BusUnavailable, 0};
  bno085::Manager mgr;

  const bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(!st.ok());
  CHECK(st.code == bno085::Status::BusUnavailable);
  CHECK(st.sensorId == 0);
  CHECK(!mgr.active());
  CHECK(mgr.count() == 0);
  CHECK(mgr.sensor(0) == nullptr);
  CHECK(mgr.sensor(1) == nullptr);
  CHECK(t.hal[0].beginCalls == 1);
  CHECK(t.hal[0].endCalls == 1);
  CHECK(t.hal[1].beginCalls == 0);
  CHECK(t.hal[1].endCalls == 0);
}

void testManagerLaterSensorBeginFailure() {
  ManagerTable t;
  t.hal[1].beginResult =
      bno085::Status{bno085::Status::BusUnavailable, 0};
  bno085::Manager mgr;

  bno085::Status st =
      mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);

  CHECK(st.code == bno085::Status::BusUnavailable);
  CHECK(st.sensorId == 1);
  CHECK(!mgr.active());
  CHECK(mgr.count() == 0);
  CHECK(mgr.sensor(0) == nullptr);
  CHECK(mgr.sensor(1) == nullptr);
  CHECK(t.hal[0].beginCalls == 1);
  CHECK(t.hal[0].endCalls == 1);
  CHECK(t.hal[1].beginCalls == 1);
  CHECK(t.hal[1].endCalls == 1);

  // A failed begin leaves a deterministic state: end() is safe and a retry is
  // allowed once the fault is gone.
  mgr.end();
  CHECK(!mgr.active());

  t.hal[1].beginResult = bno085::Status();
  st = mgr.begin(managerConfigForTest(), t.hals, t.configs, 2);
  CHECK(st.ok());
  CHECK(mgr.active());
  CHECK(mgr.count() == 2);
  CHECK(t.hal[0].beginCalls == 2);
  CHECK(t.hal[1].beginCalls == 2);
  CHECK(mgr.sensor(0)->state() == bno085::State::Booting);
  CHECK(mgr.sensor(1)->state() == bno085::State::Booting);
}

void testManagerDestructionAndReinit() {
  ManagerTable t;
  {
    bno085::Manager mgr;
    CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());
    CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).code ==
          bno085::Status::AlreadyStarted);
    CHECK(t.hal[0].beginCalls == 1);
    CHECK(t.hal[1].beginCalls == 1);
  }

  // The destructor ends every started sensor.
  CHECK(t.hal[0].endCalls == 1);
  CHECK(t.hal[1].endCalls == 1);

  bno085::Manager mgr;
  CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());
  mgr.end();
  CHECK(!mgr.active());
  mgr.end();  // idempotent
  CHECK(t.hal[0].endCalls == 2);
  CHECK(t.hal[1].endCalls == 2);

  CHECK(mgr.begin(managerConfigForTest(), t.hals, t.configs, 2).ok());
  CHECK(mgr.count() == 2);
}

// ---------------------------------------------------------------------------
// Node (Phase 2 M2): scheduler, single output writer, node-level isolation
// ---------------------------------------------------------------------------

struct NodeTable {
  static const uint8_t kMax = 16;
  test::MockHal hal[kMax];
  bno085::SensorConfig configs[kMax];
  bno085::IHal* hals[kMax];
  // SHTP sequence per sensor/channel, so queued transfers are consecutive.
  uint8_t nextShtpSeq[kMax];

  NodeTable() : hal(), configs(), hals(), nextShtpSeq() {
    for (uint8_t i = 0; i < kMax; ++i) {
      // Unique CS (2,5,...,47) and INT (3,6,...,48); no NRST, so recovery uses
      // the SHTP software-reset path. No wake pin.
      configs[i] = bno085::SensorConfig(static_cast<int8_t>(2 + 3 * i),
                                        static_cast<int8_t>(3 + 3 * i), -1);
      hals[i] = &hal[i];
    }
  }
};

bno085::ManagerConfig nodeConfigForTest(test::BufferSink* sink = nullptr) {
  bno085::ManagerConfig cfg;
  cfg.log = nullptr;
  cfg.statusIntervalMs = 0;
  cfg.spiHz = 1000000;
  cfg.output = sink;
  cfg.emitBinaryFrames = (sink != nullptr);
  return cfg;
}

struct ParsedFrame {
  uint8_t type;
  uint16_t sequence;
  uint8_t sensorId;
};

// Minimal decoder for the recorded stream. Uses the documented v1 layout only:
// A5 5A | ver | type | len(2) | seq(2) | payload | crc(2).
std::vector<ParsedFrame> parseFrames(const std::vector<uint8_t>& bytes) {
  std::vector<ParsedFrame> frames;
  size_t i = 0;
  while (i + 10 <= bytes.size()) {
    if (bytes[i] != 0xA5 || bytes[i + 1] != 0x5A) {
      ++i;
      continue;
    }
    const uint16_t len = static_cast<uint16_t>(bytes[i + 4]) |
                         static_cast<uint16_t>(bytes[i + 5] << 8);
    if (len > 64 || i + 8 + len + 2 > bytes.size()) break;
    ParsedFrame f;
    f.type = bytes[i + 3];
    f.sequence = static_cast<uint16_t>(bytes[i + 6]) |
                 static_cast<uint16_t>(bytes[i + 7] << 8);
    f.sensorId = (len > 0) ? bytes[i + 8] : 0xFF;
    frames.push_back(f);
    i += 8 + len + 2;
  }
  return frames;
}

size_t countType(const std::vector<ParsedFrame>& frames, uint8_t type) {
  size_t n = 0;
  for (size_t i = 0; i < frames.size(); ++i) {
    if (frames[i].type == type) ++n;
  }
  return n;
}

void queueReport(NodeTable& t, uint8_t index, uint8_t reportSeq, int16_t i,
                 int16_t j) {
  t.hal[index].queuePacket(makePacket(
      3, t.nextShtpSeq[index],
      makeRotationVector(reportSeq, i, j, 0, 15872, 3, 0, 0)));
  ++t.nextShtpSeq[index];
}

void testNodeSingleSensorOutput() {
  test::MockHal hal;
  test::BufferSink sink;
  bno085::SensorConfig cfg(10, 9, 8);
  cfg.wakePin = 14;
  bno085::IHal* hals[1] = {&hal};
  bno085::Node node;

  CHECK(node.begin(nodeConfigForTest(&sink), hals, &cfg, 1).ok());
  CHECK(node.active());
  CHECK(node.count() == 1);

  // Exactly one HELLO, for the node, before any other frame.
  CHECK(sink.bytes.size() == 20);
  CHECK(sink.bytes[0] == 0xA5);
  CHECK(sink.bytes[1] == 0x5A);
  CHECK(sink.bytes[2] == 1);
  CHECK(sink.bytes[3] == 0x7F);
  CHECK(sink.bytes[6] == 0 && sink.bytes[7] == 0);  // frame sequence starts at 0
  CHECK(sink.bytes[8] == 1);                       // sensorCount

  driveManagedSensor(*node.sensor(0), hal);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);

  // The node's view is refreshed at the end of its own update(); this sensor
  // was driven directly, so ask for a refresh before reading its counters.
  node.refreshDiagnostics();
  const uint32_t writtenAfterInit = node.diagnostics().framesWritten;
  CHECK(writtenAfterInit == 2);  // HELLO + INIT_RESULT
  CHECK(node.diagnostics().framesDropped == 0);
}

void testNodeSingleSensorQuaternionFrame() {
  test::MockHal hal;
  test::BufferSink sink;
  bno085::SensorConfig cfg(10, 9, 8);
  bno085::IHal* hals[1] = {&hal};
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), hals, &cfg, 1).ok());
  driveManagedSensor(*node.sensor(0), hal);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);

  sink.clear();
  hal.queuePacket(
      makePacket(3, 0, makeRotationVector(7, 4096, 0, 0, 15872, 3, 0, 0)));
  node.update();

  CHECK(sink.bytes.size() == 34);  // one 24-byte-payload quaternion frame
  CHECK(sink.bytes[3] == 0x01);
  CHECK(sink.bytes[4] == 24 && sink.bytes[5] == 0);
  CHECK(sink.bytes[8] == 0);  // sensorId
  CHECK(sink.bytes[11] == 7); // device report sequence
  bno085::Quaternion q;
  CHECK(node.sensor(0)->latest(q));
  CHECK(nearly(q.x, 0.25f));

  // In node mode the per-sensor output counters are not claimed: the encoder is
  // shared and its counters belong to the node.
  CHECK(node.sensor(0)->diagnostics().framesWritten == 0);
  CHECK(node.diagnostics().framesWritten == 3);  // HELLO, INIT_RESULT, QUAT
  CHECK(node.diagnostics().framesDropped == 0);
}

void testNodeTwoSensorsInterleaved() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());

  driveManagedSensor(*node.sensor(0), t.hal[0]);
  driveManagedSensor(*node.sensor(1), t.hal[1]);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);
  CHECK(node.sensor(1)->state() == bno085::State::Streaming);

  sink.clear();
  queueReport(t, 0, 1, 4096, 0);   // x = 0.25
  queueReport(t, 1, 1, 0, 4096);   // y = 0.25
  node.update();

  bno085::Quaternion q0;
  bno085::Quaternion q1;
  CHECK(node.sensor(0)->latest(q0));
  CHECK(node.sensor(1)->latest(q1));
  CHECK(nearly(q0.x, 0.25f));
  CHECK(nearly(q0.y, 0.0f));
  CHECK(nearly(q1.y, 0.25f));
  CHECK(nearly(q1.x, 0.0f));
  CHECK(node.sensor(0)->diagnostics().reportsDecoded == 1);
  CHECK(node.sensor(1)->diagnostics().reportsDecoded == 1);

  const std::vector<ParsedFrame> frames = parseFrames(sink.bytes);
  CHECK(frames.size() == 2);
  CHECK(frames[0].type == 0x01 && frames[0].sensorId == 0);
  CHECK(frames[1].type == 0x01 && frames[1].sensorId == 1);
  // One global frame sequence: strictly +1, never duplicated.
  CHECK(frames[1].sequence == static_cast<uint16_t>(frames[0].sequence + 1));

  // A report on sensor 1 must not surface on sensor 0.
  CHECK(!node.sensor(0)->latest(q0));  // already consumed above
  t.hal[1].queuePacket(makePacket(
      3, t.nextShtpSeq[1],
      makeRotationVector(2, 0, 0, 4096, 15872, 3, 0, 0)));
  ++t.nextShtpSeq[1];
  node.update();
  CHECK(!node.sensor(0)->latest(q0));
  CHECK(node.sensor(1)->latest(q1));
  CHECK(nearly(q1.z, 0.25f));

  // Independent SHTP sequence tracking: both devices start at sequence 0 and
  // neither sees a gap caused by the other.
  CHECK(node.sensor(0)->diagnostics().sequenceGaps == 0);
  CHECK(node.sensor(1)->diagnostics().sequenceGaps == 0);
}

void testNodeScalingDeterministic() {
  const uint8_t counts[5] = {1, 2, 5, 12, 16};
  for (uint8_t c = 0; c < 5; ++c) {
    const uint8_t n = counts[c];
    NodeTable t;
    test::BufferSink sink;
    bno085::Node node;
    const bno085::Status st =
        node.begin(nodeConfigForTest(&sink), t.hals, t.configs, n);
    CHECK(st.ok());
    CHECK(node.count() == n);

    for (uint8_t i = 0; i < n; ++i) {
      driveManagedSensor(*node.sensor(i), t.hal[i]);
      CHECK(node.sensor(i)->state() == bno085::State::Streaming);
      CHECK(node.sensor(i)->index() == i);
    }

    sink.clear();
    for (uint8_t i = 0; i < n; ++i) queueReport(t, i, 1, 1024, 2048);
    node.update();

    // Every configured sensor is served in one pass when the budget allows, and
    // exactly once: no starvation, no double service.
    CHECK(node.diagnostics().lastPassServed == n);
    CHECK(node.diagnostics().lastPassDeferred == 0);
    for (uint8_t i = 0; i < n; ++i) {
      CHECK(node.sensor(i)->diagnostics().reportsDecoded == 1);
      CHECK(t.hal[i].queue.empty());
    }

    const std::vector<ParsedFrame> frames = parseFrames(sink.bytes);
    CHECK(frames.size() == n);
    CHECK(countType(frames, 0x7F) == 0);  // no per-sensor HELLO
    // Every frame carries a distinct sensor id, and the sequence is collision
    // free across the whole node.
    bool seen[16] = {};
    for (size_t f = 0; f < frames.size(); ++f) {
      CHECK(frames[f].type == 0x01);
      CHECK(frames[f].sensorId < n);
      seen[frames[f].sensorId] = true;
      if (f > 0) {
        CHECK(frames[f].sequence ==
              static_cast<uint16_t>(frames[f - 1].sequence + 1));
      }
    }
    for (uint8_t i = 0; i < n; ++i) CHECK(seen[i]);

    node.end();
    CHECK(!node.active());
    CHECK(node.count() == 0);
  }
}

void testNodeFairnessUnderBudget() {
  NodeTable t;
  test::BufferSink sink;
  bno085::ManagerConfig cfg = nodeConfigForTest(&sink);
  cfg.serviceBudgetUs = 100;  // less than one full sensor visit
  cfg.maxTransfersPerVisit = 3;

  for (uint8_t i = 0; i < 3; ++i) t.hal[i].autoAdvanceUsPerTransfer = 60;

  bno085::Node node;
  CHECK(node.begin(cfg, t.hals, t.configs, 3).ok());
  for (uint8_t i = 0; i < 3; ++i) {
    driveManagedSensor(*node.sensor(i), t.hal[i]);
    CHECK(node.sensor(i)->state() == bno085::State::Streaming);
  }

  // Sensor 0 floods the bus with more work than one visit may drain.
  for (uint8_t k = 0; k < 8; ++k) queueReport(t, 0, static_cast<uint8_t>(1 + k), 1024, 0);
  queueReport(t, 1, 1, 0, 1024);
  queueReport(t, 2, 1, 0, 2048);

  for (uint8_t pass = 0; pass < 4; ++pass) node.update();

  CHECK(node.diagnostics().budgetHits > 0);
  CHECK(node.diagnostics().sensorsDeferred > 0);
  // The flooding sensor cannot starve the others: both got their reports even
  // though the pass budget expires inside sensor 0's visit.
  CHECK(node.sensor(1)->diagnostics().reportsDecoded == 1);
  CHECK(node.sensor(2)->diagnostics().reportsDecoded == 1);
  CHECK(node.diagnostics().maxUpdateUs < 0xFFFFu);
  // The scheduler rotates: over four passes the cursor returns to 0 and every
  // sensor has been served at least once.
  CHECK(node.diagnostics().passCount == 4);

  // No sensor reports a protocol error: the budget only defers work.
  for (uint8_t i = 0; i < 3; ++i) {
    CHECK(node.sensor(i)->diagnostics().spiErrors == 0);
  }
}

void testNodeStuckInterruptIsBounded() {
  NodeTable t;
  test::BufferSink sink;
  bno085::ManagerConfig cfg = nodeConfigForTest(&sink);
  cfg.maxTransfersPerVisit = 1;  // force one transfer per visit
  bno085::Node node;
  CHECK(node.begin(cfg, t.hals, t.configs, 2).ok());
  driveManagedSensor(*node.sensor(0), t.hal[0]);
  driveManagedSensor(*node.sensor(1), t.hal[1]);

  // Sensor 0 keeps INT asserted: six pending transfers, one drained per visit.
  for (uint8_t k = 0; k < 6; ++k) queueReport(t, 0, static_cast<uint8_t>(1 + k), 0, 0);
  queueReport(t, 1, 1, 0, 0);

  node.update();
  CHECK(node.diagnostics().stuckNow == 1);
  CHECK(node.diagnostics().stuckObservations >= 1);
  // The other sensor is still served while the first stays asserted.
  CHECK(node.sensor(1)->diagnostics().reportsDecoded == 1);

  const uint32_t before = node.sensor(0)->diagnostics().reportsDecoded;
  for (uint8_t pass = 0; pass < 3; ++pass) node.update();
  CHECK(node.sensor(0)->diagnostics().reportsDecoded > before);
  CHECK(node.sensor(0)->interruptPending());
}

void testNodeFailedSensorIsolation() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());
  driveManagedSensor(*node.sensor(0), t.hal[0]);
  driveManagedSensor(*node.sensor(1), t.hal[1]);
  CHECK(node.sensor(1)->state() == bno085::State::Streaming);

  // Three consecutive malformed transfers on sensor 1 reach the recovery
  // threshold; sensor 0 must keep streaming and reporting.
  for (uint8_t k = 0; k < 3; ++k) {
    t.hal[1].queuePacket(makeHeader(4, 9, 0));  // channel 9 is invalid
    node.update();
  }
  CHECK(node.sensor(1)->state() == bno085::State::Recovering ||
        node.sensor(1)->state() == bno085::State::Failed);
  CHECK(node.sensor(1)->diagnostics().lastError == bno085::ErrorCode::ShtpBadFrame ||
        node.sensor(1)->diagnostics().lastRecoveryReason ==
            bno085::ErrorCode::ShtpBadFrame);

  queueReport(t, 0, 1, 4096, 0);
  node.update();
  bno085::Quaternion q;
  CHECK(node.sensor(0)->latest(q));
  CHECK(nearly(q.x, 0.25f));
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);
  CHECK(node.sensor(0)->diagnostics().lastError == bno085::ErrorCode::None);

  node.refreshDiagnostics();
  CHECK(node.diagnostics().streamingCount == 1);
  CHECK(node.diagnostics().sensorCount == 2);
}

void testNodeFeatureResponsesDoNotCross() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());

  // Both sensors reach the Get Feature stage.
  for (uint8_t i = 0; i < 2; ++i) {
    t.hal[i].queuePacket(makePacket(0, 0, std::vector<uint8_t>(8, 0x42)));
    t.hal[i].queuePacket(makePacket(1, 0, std::vector<uint8_t>(1, 0x01)));
  }
  node.update();
  for (uint8_t i = 0; i < 2; ++i) {
    t.hal[i].queuePacket(makePacket(2, 0, makeProductId(10004158u, 1u, 2, 3, 1)));
  }
  node.update();
  node.update();  // set-feature on both
  node.update();  // -> StageGetFeature on both
  CHECK(node.sensor(0)->state() == bno085::State::Configuring);
  CHECK(node.sensor(1)->state() == bno085::State::Configuring);

  // A feature response delivered only to sensor 0 completes sensor 0.
  t.hal[0].queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x05, 10000)));
  node.update();
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);
  CHECK(node.sensor(1)->state() != bno085::State::Streaming);

  t.hal[1].queuePacket(makePacket(2, 1, makeGetFeatureResponse(0x05, 5000)));
  node.update();
  CHECK(node.sensor(1)->state() == bno085::State::Streaming);
  CHECK(node.sensor(0)->diagnostics().grantedIntervalUs == 10000);
  CHECK(node.sensor(1)->diagnostics().grantedIntervalUs == 5000);
}

void testNodeAbsentSensorDoesNotBlockOthers() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());

  driveManagedSensor(*node.sensor(0), t.hal[0]);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);

  // Sensor 1 never answers: its boot window expires on its own clock.
  t.hal[1].advance(400000);
  node.update();
  CHECK(node.sensor(1)->state() == bno085::State::Recovering ||
        node.sensor(1)->state() == bno085::State::Failed);
  CHECK(node.sensor(1)->diagnostics().recoveryFailures >= 1);

  queueReport(t, 0, 1, 4096, 0);
  node.update();
  bno085::Quaternion q;
  CHECK(node.sensor(0)->latest(q));
  CHECK(nearly(q.x, 0.25f));
  node.refreshDiagnostics();
  CHECK(node.diagnostics().streamingCount == 1);
  CHECK(node.diagnostics().failedCount <= 1);
}

void testNodeTransportFaultRecoveryIsIsolated() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());
  driveManagedSensor(*node.sensor(0), t.hal[0]);
  driveManagedSensor(*node.sensor(1), t.hal[1]);

  // Sensor 1's bus fails for three consecutive attempts. A pending transfer is
  // left in the queue so the sensor actually attempts the read (a sensor with
  // nothing pending never touches the bus, which is correct but proves nothing).
  queueReport(t, 1, 2, 0, 0);
  t.hal[1].failTransfers = true;
  for (uint8_t k = 0; k < 4; ++k) node.update();
  CHECK(node.sensor(1)->state() == bno085::State::Recovering ||
        node.sensor(1)->state() == bno085::State::Failed);
  CHECK(node.sensor(1)->diagnostics().spiErrors > 0);

  // Sensor 0 is untouched: no bus errors, still streaming, still decoding.
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);
  CHECK(node.sensor(0)->diagnostics().spiErrors == 0);
  queueReport(t, 0, 1, 4096, 0);
  node.update();
  bno085::Quaternion q;
  CHECK(node.sensor(0)->latest(q));

  // Clear the fault and let sensor 1's backoff expire, then let it boot.
  t.hal[1].failTransfers = false;
  t.hal[1].queue.clear();  // the transfer that failed mid-attempt is gone
  t.hal[1].advance(400000);
  node.update();  // startBoot after backoff
  driveManagedSensor(*node.sensor(1), t.hal[1]);
  CHECK(node.sensor(1)->state() == bno085::State::Streaming);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);
  CHECK(node.sensor(0)->diagnostics().resetPulses == 0);
}

void testNodeOversizeIsolation() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());
  driveManagedSensor(*node.sensor(0), t.hal[0]);
  driveManagedSensor(*node.sensor(1), t.hal[1]);

  // A legal but unbufferable transfer on sensor 1 only.
  t.hal[1].queuePacket(makePacket(0, 0, std::vector<uint8_t>(600, 0x5A)));
  queueReport(t, 0, 1, 4096, 0);
  node.update();

  bno085::Quaternion q;
  CHECK(node.sensor(0)->latest(q));
  CHECK(node.sensor(1)->state() == bno085::State::Streaming);
  CHECK(node.sensor(1)->diagnostics().oversizePayloads >= 1 ||
        node.sensor(1)->diagnostics().lastError ==
            bno085::ErrorCode::ShtpBadFrame);

  // The same sensor still decodes a normal report afterwards.
  queueReport(t, 1, 1, 0, 4096);
  node.update();
  CHECK(node.sensor(1)->latest(q));
  CHECK(nearly(q.y, 0.25f));
}

void testNodeSingleWriterOverManyReports() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 3).ok());
  for (uint8_t i = 0; i < 3; ++i) {
    driveManagedSensor(*node.sensor(i), t.hal[i]);
    CHECK(node.sensor(i)->state() == bno085::State::Streaming);
  }

  CHECK(countType(parseFrames(sink.bytes), 0x7F) == 1);  // one node HELLO
  node.refreshDiagnostics();
  const uint32_t writtenBefore = node.diagnostics().framesWritten;
  sink.clear();

  for (uint8_t round = 0; round < 10; ++round) {
    for (uint8_t i = 0; i < 3; ++i) {
      queueReport(t, i, static_cast<uint8_t>(round + 1), 1024, 0);
    }
    node.update();
  }

  const std::vector<ParsedFrame> frames = parseFrames(sink.bytes);
  CHECK(frames.size() == 30);
  CHECK(countType(frames, 0x7F) == 0);
  uint8_t perSensor[3] = {0, 0, 0};
  bool sequenceOk = true;
  for (size_t f = 0; f < frames.size(); ++f) {
    if (frames[f].sensorId < 3) ++perSensor[frames[f].sensorId];
    if (f > 0 && frames[f].sequence !=
                     static_cast<uint16_t>(frames[f - 1].sequence + 1)) {
      sequenceOk = false;
    }
  }
  CHECK(sequenceOk);
  CHECK(perSensor[0] == 10 && perSensor[1] == 10 && perSensor[2] == 10);
  CHECK(node.diagnostics().framesWritten - writtenBefore == 30);
  CHECK(node.diagnostics().frameSequence ==
        static_cast<uint16_t>(frames.back().sequence + 1));
}

void testNodeRecoverTouchesOneSensor() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());
  driveManagedSensor(*node.sensor(0), t.hal[0]);
  driveManagedSensor(*node.sensor(1), t.hal[1]);

  const size_t sent0 = t.hal[0].sent.size();
  CHECK(node.recover(1).ok());
  CHECK(node.sensor(1)->state() == bno085::State::Recovering);
  // No NRST pin: the reset is the SHTP executable RESET written to sensor 1.
  CHECK(t.hal[1].sent.size() > 0);
  CHECK(t.hal[0].sent.size() == sent0);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);

  // Out-of-range indices are rejected without touching the table.
  CHECK(node.recover(2).code == bno085::Status::InvalidConfig);
}

void testNodeValidationAndRestart() {
  NodeTable t;
  test::BufferSink sink;
  bno085::Node node;

  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 0).code ==
        bno085::Status::NoSensors);
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 17).code ==
        bno085::Status::InvalidConfig);

  bno085::ManagerConfig zeroBudget = nodeConfigForTest(&sink);
  zeroBudget.serviceBudgetUs = 0;
  CHECK(node.begin(zeroBudget, t.hals, t.configs, 1).code ==
        bno085::Status::InvalidConfig);

  // Duplicate CS is still rejected by the manager before any HAL is opened.
  t.configs[1].csPin = t.configs[0].csPin;
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).code ==
        bno085::Status::DuplicatePin);
  CHECK(!node.active());
  CHECK(t.hal[0].beginCalls == 0);
  t.configs[1].csPin = 5;

  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).code ==
        bno085::Status::AlreadyStarted);
  node.end();
  CHECK(!node.active());
  CHECK(t.hal[0].endCalls == 1);
  node.end();  // idempotent
  CHECK(t.hal[0].endCalls == 1);
  CHECK(node.begin(nodeConfigForTest(&sink), t.hals, t.configs, 2).ok());
  CHECK(node.count() == 2);
}

void testNodeOutputDisabledByDefault() {
  NodeTable t;
  bno085::Node node;
  CHECK(node.begin(nodeConfigForTest(nullptr), t.hals, t.configs, 2).ok());
  driveManagedSensor(*node.sensor(0), t.hal[0]);
  CHECK(node.sensor(0)->state() == bno085::State::Streaming);
  CHECK(node.diagnostics().outputEnabled == false);
  CHECK(!node.sensor(0)->diagnostics().outputEnabled);
  CHECK(node.diagnostics().framesWritten == 0);
  CHECK(node.diagnostics().framesSuppressed == 0);
}

// Bench 2026-12-05: every diagnostics dump reported csTransfers=0 while SHTP
// counted hundreds of packets, because nothing copied IHal::transferCount().
void testSensorSpiCountersAreMirrored() {
  SensorFixture fx;
  CHECK(fx.sensor.begin(fx.manager, fx.config, 0).ok());
  CHECK(fx.sensor.diagnostics().csTransactions == 0);

  finishBootToStreaming(fx);
  const uint32_t afterInit = fx.sensor.diagnostics().csTransactions;
  CHECK(afterInit > 0);
  // The sensor must report the HAL's count, not a second, drifting one.
  CHECK(afterInit == fx.hal.transferCount());

  fx.hal.queuePacket(
      makePacket(3, 0, makeRotationVector(1, 4096, 0, 0, 15872, 3, 0, 0)));
  fx.sensor.update();
  CHECK(fx.sensor.diagnostics().csTransactions > afterInit);
  CHECK(fx.sensor.diagnostics().csTransactions == fx.hal.transferCount());
}

} // namespace

int main() {
  struct TestCase {
    const char* name;
    void (*fn)();
  };

  const TestCase tests[] = {
      {"crc16_known_vector", testCrc16},
      {"encoder_quaternion_frame", testEncoderQuaternionFrame},
      {"encoder_output_outcomes", testEncoderOutputOutcomes},
      {"encoder_drop_then_recovery", testEncoderDropThenRecovery},
      {"shtp_valid_rotation_vector", testShtpValidRotationVector},
      {"shtp_no_data", testShtpNoData},
      {"shtp_zero_length", testShtpZeroLengthIsSpurious},
      {"shtp_short_fragment", testShtpShortFragment},
      {"shtp_reserved_length", testShtpReservedLength},
      {"shtp_bad_channel", testShtpBadChannel},
      {"shtp_oversize_transfer", testShtpOversizeTransfer},
      {"shtp_payload_too_large", testShtpPayloadExceedsPayloadBuffer},
      {"shtp_oversize_drain_complete", testShtpOversizeDrainConsumesWholeTransfer},
      {"shtp_oversize_continuation", testShtpOversizeContinuationChain},
      {"shtp_unexpected_continuation", testShtpUnexpectedContinuation},
      {"shtp_bus_error", testShtpBusError},
      {"shtp_sequence_gap", testShtpSequenceGapIsCounted},
      {"shtp_single_cs_per_packet", testShtpSingleCsPerPacket},
      {"shtp_header_payload_same_cs", testShtpHeaderAndPayloadSameTransaction},
      {"shtp_split_read_loses_payload", testMockSplitReadLosesPayload},
      {"shtp_advertisement_276", testShtpAdvertisement276Consumed},
      {"shtp_mid_transfer_failure_releases_cs",
       testShtpMidTransferFailureReleasesCs},
      {"shtp_continuation_fragment_clean", testShtpContinuationFragmentRejectedCleanly},
      {"sh2_product_id", testSh2ProductId},
      {"sh2_set_feature_bytes", testSh2SetFeatureBytes},
      {"sh2_expect_feature_response", testSh2ExpectFeatureResponse},
      {"sh2_expect_feature_timeout", testSh2ExpectFeatureResponseTimeout},
      {"sh2_rotation_vector_decode", testSh2RotationVectorDecode},
      {"sh2_delay_field", testSh2DelayField},
      {"sh2_duplicate_suppression", testSh2DuplicateSuppression},
      {"sh2_report_gap", testSh2ReportGap},
      {"sh2_unknown_report", testSh2UnknownReportStopsCleanly},
      {"sh2_set_feature_no_ack_wait", testSh2SetFeatureNoAckWait},
      {"sh2_late_ack_ignored", testSh2LateSetFeatureAckIgnored},
      {"sh2_base_timestamp_ref", testSh2BaseTimestampRef},
      {"sh2_timestamp_rebase", testSh2TimestampRebaseAdds},
      {"sh2_timestamp_rebase_signed", testSh2TimestampRebaseSigned},
      {"sh2_timestamp_per_payload", testSh2TimestampDeltaIsPerPayload},
      {"sh2_timestamp_control_ignored", testSh2TimestampOnControlChannelIgnored},
      {"sh2_timestamp_known_example", testSh2TimestampKnownExample},
      {"sh2_timestamp_no_reference", testSh2TimestampNoReferenceStartsAtZero},
      {"sh2_timestamp_host_wrap", testSh2TimestampWrapsWithHostCounter},
      {"sh2_timestamp_before_zero", testSh2TimestampBeforeZeroWraps},
      {"time_delta_positive", testTimeDeltaPositive},
      {"time_delta_zero", testTimeDeltaZero},
      {"time_delta_negative", testTimeDeltaNegative},
      {"time_delta_rollover", testTimeDeltaRollover},
      {"time_delta_boundary", testTimeDeltaBoundary},
      {"sh2_reset_complete", testSh2ResetComplete},
      {"sensor_init_sequence", testSensorInitializationSequence},
      {"sensor_waits_for_reset_complete", testSensorWaitsForResetComplete},
      {"sensor_boot_timeout", testSensorBootTimeout},
      {"sensor_recovery_succeeds", testSensorRecoverySucceeds},
      {"sensor_recovery_exhausts", testSensorRecoveryExhaustsAndTerminates},
      {"sensor_manual_recovery", testSensorManualRecoveryAfterTerminal},
      {"sensor_transport_recovery", testSensorTransportFailureTriggersRecovery},
      {"sensor_silence_recovery", testSensorSilenceTriggersRecovery},
      {"sensor_output_drops", testSensorOutputDropsAreObservable},
      {"sensor_output_unavailable", testSensorOutputUnavailableIsReported},
      {"sensor_observation_timestamp", testSensorObservationTimestampSharedByDrain},
      {"sensor_rejects_grv", testSensorRejectsUnsupportedReport},
      {"sensor_survives_malformed", testSensorSurvivesMalformedPacket},
      {"sensor_recover_backoff", testSensorRecoverBackoff},
      {"manager_single_sensor", testManagerSingleSensor},
      {"manager_two_sensors", testManagerTwoSensors},
      {"manager_duplicate_cs", testManagerDuplicateCs},
      {"manager_duplicate_int", testManagerDuplicateInt},
      {"manager_duplicate_nrst", testManagerDuplicateNrst},
      {"manager_duplicate_wake", testManagerDuplicateWake},
      {"manager_cross_role_pin_reuse", testManagerCrossRolePinReuse},
      {"manager_control_pin_on_bus_pin", testManagerRejectsControlPinOnBusPin},
      {"manager_rejects_invalid_config", testManagerRejectsInvalidConfig},
      {"manager_assigns_indices", testManagerAssignsIndices},
      {"manager_copies_config", testManagerCopiesConfiguration},
      {"manager_initializes_multiple", testManagerInitializesMultipleSensors},
      {"manager_first_sensor_failure", testManagerFirstSensorBeginFailure},
      {"manager_later_sensor_failure", testManagerLaterSensorBeginFailure},
      {"manager_destruction_reinit", testManagerDestructionAndReinit},
      {"node_single_sensor_output", testNodeSingleSensorOutput},
      {"node_single_sensor_frame", testNodeSingleSensorQuaternionFrame},
      {"node_two_sensors_interleaved", testNodeTwoSensorsInterleaved},
      {"node_scaling_deterministic", testNodeScalingDeterministic},
      {"node_fairness_under_budget", testNodeFairnessUnderBudget},
      {"node_stuck_interrupt_bounded", testNodeStuckInterruptIsBounded},
      {"node_failed_sensor_isolation", testNodeFailedSensorIsolation},
      {"node_feature_responses_no_cross", testNodeFeatureResponsesDoNotCross},
      {"node_absent_sensor", testNodeAbsentSensorDoesNotBlockOthers},
      {"node_transport_recovery_isolated",
       testNodeTransportFaultRecoveryIsIsolated},
      {"node_oversize_isolation", testNodeOversizeIsolation},
      {"node_single_writer", testNodeSingleWriterOverManyReports},
      {"node_recover_one_sensor", testNodeRecoverTouchesOneSensor},
      {"sensor_spi_counters_mirrored", testSensorSpiCountersAreMirrored},
      {"node_validation_restart", testNodeValidationAndRestart},
      {"node_output_disabled", testNodeOutputDisabledByDefault},
      {"sh2_game_rotation_vector_decode", testSh2GameRotationVectorDecode},
      {"sh2_accuracy_status_decoding", testSh2AccuracyStatusDecoding},
      {"sh2_grv_truncated_and_bad_id", testGameRotationVectorTruncatedAndBadId},
      {"quaternion_sign_equivalence", testQuaternionSignEquivalence},
      {"sensor_accepts_game_rotation_vector", testSensorAcceptsGameRotationVector},
  };

  std::printf("BNO085Multi host tests (%u cases)\n", static_cast<unsigned>(sizeof(tests) / sizeof(tests[0])));
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    std::printf("[test] %s\n", tests[i].name);
    tests[i].fn();
  }

  std::printf("\n%u checks, %u failures\n", static_cast<unsigned>(g_checks),
              static_cast<unsigned>(g_failures));
  if (g_failures == 0) {
    std::printf("RESULT: PASS\n");
    return 0;
  }
  std::printf("RESULT: FAIL\n");
  return 1;
}
