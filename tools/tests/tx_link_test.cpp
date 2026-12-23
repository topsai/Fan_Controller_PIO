#include <cassert>
#include <cstdio>
#include <cstring>
#include "protocol.h"
#define FAN_CONTROLLER_HIL
#include "hil_protocol.h"

// Simulate scheduling and radio success/failure, not encryption.
#define ARDUINO 1
using portMUX_TYPE = int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) assert(++*(lock) == 1)
#define portEXIT_CRITICAL(lock) assert(--*(lock) == 0)
constexpr int ESP_OK = 0;
static uint32_t now, delaySign;
static bool signOK, verifyOK;
static unsigned sends;
static ControlPacket wire;
uint32_t millis() { return now; }
struct Logger { void printf(const char *, ...) {} } Serial;
bool radioVerify(const StatusPacket &, bool s3) { return s3 && verifyOK; }
bool radioSign(ControlPacket &p, bool s3) {
  now += delaySign;
  p.tag[0] = 42;
  return s3 && signOK;
}
int esp_now_send(const uint8_t *, const uint8_t *bytes, size_t length) {
  assert(length == 37);
  memcpy(&wire, bytes, length);
  assert(wire.tag[0] == 42 && wire.crc == protocolCrc8(bytes, offsetof(ControlPacket, crc)));
  ++sends;
  return ESP_OK;
}
#include "tx_safety.h"

int main() {
  TxLink<true> link;
  StatusPacket p = {};
  p.head = STATUS_PACKET_HEAD;
  p.type = STATUS_PACKET_TYPE;
  p.version = STATUS_PROTOCOL_VERSION;
  p.session = UINT64_C(0x1010202030304040);
  p.status = STATUS_FLAG_STANDBY | STATUS_FLAG_OUTPUT_LOCKED;
  p.sequence = 70000;
  auto bytes = reinterpret_cast<uint8_t *>(&p);
  auto receive = [&](bool injected) {
    ++p.sequence;
    p.crc = protocolCrc8(bytes, offsetof(StatusPacket, crc));
    return link.receive(bytes, sizeof(p), injected);
  };
  assert(receive(true));
  char line[HIL_MAX_LINE_LENGTH] = "HIL 1 STATUS FRAME ";
  for (size_t i = 0; i < sizeof(p); ++i) sprintf(line + strlen(line), "%02X", bytes[i]);
  HilCommand cmd;
  assert(hilParseCommand(line, cmd) == HIL_PARSE_OK && strlen(cmd.data) == 94);
  link.enableRadio();
  link.send(nullptr);
  assert(!sends);
  link.setLocal(false);
  assert(!link.snapshot().output.statusFresh);
  assert(!receive(true) && !receive(false));
  verifyOK = true;
  assert(receive(false));
  assert(!link.receive(bytes, sizeof(p), false));
  link.disarm(true);
  link.send(nullptr);
  assert(!sends);
  signOK = true;
  link.send(nullptr);
  assert(sends == 1 && wire.session == p.session && !wire.throttle);
  assert(wire.flags == (STATUS_FLAG_OUTPUT_LOCKED | CONTROL_FLAG_TAKEOVER_REQUEST));
  now += 1000;
  auto step = [&](int raw) {
    now += 25;
    p.acceptedSequence = wire.sequence;
    assert(receive(false));
    link.publish(now, raw, 3, 2, false);
    link.send(nullptr);
  };
  p.status = STATUS_FLAG_OUTPUT_LOCKED;
  step(0);
  for (int i = 0; i <= 120; ++i) step(-1000);
  step(0);
  assert(!wire.flags && !wire.throttle);
  p.status = 0;
  for (int i = 0; i < 6; ++i) step(0);
  step(900);
  assert(wire.throttle == 40 && wire.speedLevel == 3 && wire.buttons == 2);
  unsigned count = sends;
  delaySign = 100;
  link.send(nullptr);
  assert(sends == count);
  delaySign = 0;
  link.send(nullptr);
  assert(wire.flags == STATUS_FLAG_OUTPUT_LOCKED && !wire.throttle);
  uint32_t previous = wire.sequence;
  link.setLocal(true);
  assert(receive(true));
  link.setLocal(false);
  assert(receive(false));
  link.send(nullptr);
  assert(wire.sequence > previous);
  link.setLocal(true);
  assert(receive(true));
  link.setLocal(true, true);
  assert(!link.snapshot().output.statusFresh && !link.snapshot().output.session);
  assert(!link.radioEnabled());
  TxLink<false> noKeys;
  noKeys.setLocal(false);
  assert(!noKeys.radioEnabled());
  puts("TX link passed");
}
