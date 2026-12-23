#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "protocol.h"

#pragma pack(push, 1)
struct ReceiverControlFrameV1 {
  uint8_t head;
  uint8_t type;
  int16_t throttle;
  uint8_t speedLevel;
  uint8_t buttons;
  uint8_t checksum;
};
#pragma pack(pop)

enum ReceiverFrameResult : uint8_t {
  RECEIVER_FRAME_OK,
  RECEIVER_FRAME_BAD_LENGTH,
  RECEIVER_FRAME_BAD_HEADER,
  RECEIVER_FRAME_BAD_VERSION,
  RECEIVER_FRAME_BAD_CRC,
  RECEIVER_FRAME_BAD_SESSION,
  RECEIVER_FRAME_BAD_AUTH,
  RECEIVER_FRAME_BAD_FIELDS,
  RECEIVER_FRAME_STALE,
  RECEIVER_FRAME_IGNORED,
};

using ReceiverDecodedControl = ControlPacket;

inline ReceiverFrameResult receiverDecodeControlFrame(const uint8_t *data,
                                                      size_t length,
                                                      ReceiverDecodedControl &decoded) {
  memset(&decoded, 0, sizeof(decoded));
  decoded.speedLevel = 1;
  if (data == nullptr) return RECEIVER_FRAME_BAD_LENGTH;

  if (length != sizeof(ControlPacket)) return RECEIVER_FRAME_BAD_LENGTH;
  memcpy(&decoded, data, length);
  if (decoded.head != CONTROL_PACKET_HEAD || decoded.type != CONTROL_PACKET_TYPE) return RECEIVER_FRAME_BAD_HEADER;
  if (decoded.version != CONTROL_PROTOCOL_VERSION) return RECEIVER_FRAME_BAD_VERSION;
  if (protocolCrc8(data, offsetof(ControlPacket, crc)) != decoded.crc) return RECEIVER_FRAME_BAD_CRC;
  if (decoded.throttle < -1000 || decoded.throttle > 1000 ||
      decoded.speedLevel < 1 || decoded.speedLevel > 3 ||
      (decoded.flags & ~(STATUS_FLAG_OUTPUT_LOCKED | CONTROL_FLAG_TAKEOVER_REQUEST)))
    return RECEIVER_FRAME_BAD_FIELDS;
  return RECEIVER_FRAME_OK;
}

constexpr uint32_t CONTROL_TIMEOUT_MS = 150;
constexpr uint32_t SOURCE_RETENTION_MS = 2000;
constexpr uint32_t STABILITY_GAP_MS = 80;

struct ReceiverGate {
  uint32_t last;
  uint8_t stable;
  bool armed;

  bool driveAllowed(uint32_t now) const {
    return armed && now - last < CONTROL_TIMEOUT_MS;
  }

  void accept(uint32_t now, int16_t demand, uint8_t flags) {
    if (now - last >= CONTROL_TIMEOUT_MS ||
        (!armed && now - last > STABILITY_GAP_MS)) {
      stable = 0;
      armed = false;
    }
    last = now;
    if (flags & (STATUS_FLAG_OUTPUT_LOCKED | CONTROL_FLAG_TAKEOVER_REQUEST)) {
      if (armed || demand != 0) stable = 0;
      armed = false;
      if (!demand && stable < 3) ++stable;
    } else if (!armed) {
      armed = stable == 3 && demand == 0;
      if (!armed) stable = 0;
    }
  }
};

struct RadioWindow {
  uint64_t session;
  uint32_t sequence;
  bool seen;

  void rotate(uint64_t challenge) {
    session = challenge;
    seen = false;
    sequence = 0;
  }
  bool take(uint64_t challenge, uint32_t next) {
    if (!session || challenge != session || (seen && next <= sequence)) return false;
    sequence = next;
    seen = true;
    return true;
  }
};
