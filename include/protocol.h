#pragma once

#include <stdint.h>
#include <stddef.h>

static constexpr uint8_t CONTROL_PACKET_HEAD = 0xA5;
static constexpr uint8_t CONTROL_PACKET_TYPE = 0x01;
static constexpr uint8_t STATUS_PACKET_HEAD = 0x5A;
static constexpr uint8_t STATUS_PACKET_TYPE = 0x02;
static constexpr uint8_t CONTROL_PROTOCOL_VERSION = 3;
static constexpr uint8_t STATUS_PROTOCOL_VERSION = 3;
static constexpr uint8_t LEGACY_CONTROL_PACKET_SIZE = 7;
static constexpr uint8_t LEGACY_STATUS_PACKET_SIZE = 14;

static constexpr uint8_t CONTROL_FLAG_TAKEOVER_REQUEST = 0x01;

static constexpr uint8_t STATUS_FLAG_FAILSAFE = 0x01;
static constexpr uint8_t STATUS_FLAG_VESC_VALID = 0x02;
static constexpr uint8_t STATUS_FLAG_PROTOCOL_FAULT = 0x04;
static constexpr uint8_t STATUS_FLAG_OUTPUT_LOCKED = 0x08;

static constexpr uint32_t RADIO_STATUS_TIMEOUT_MS = 500;
static constexpr uint8_t STATUS_FLAG_STANDBY = 0x10;

#pragma pack(push, 1)
struct ControlPacket {
  uint8_t head, type, version;
  uint32_t sequence;
  int16_t throttle;
  uint8_t speedLevel, buttons, flags;
  uint64_t session;
  uint8_t crc;
  uint8_t tag[16];
};
struct StatusPacket {
  uint8_t head, type, version;
  uint32_t sequence;
  int16_t rssi;
  uint16_t voltage;
  uint8_t motorPWM[4];
  uint16_t speed;
  uint8_t status;
  uint32_t acceptedSequence;
  uint64_t session;
  uint8_t crc;
  uint8_t tag[16];
};
#pragma pack(pop)
static_assert(sizeof(ControlPacket)==37 && sizeof(StatusPacket)==47, "V3 wire layout");

inline uint8_t protocolCrc8(const uint8_t *data, uint8_t len) {
  uint8_t crc = 0x00;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; bit++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

inline uint8_t protocolLegacyChecksum(const uint8_t *data, uint8_t len) {
  uint8_t sum = 0;
  if (len == 0) {
    return sum;
  }
  for (uint8_t i = 0; i < len - 1; i++) {
    sum += data[i];
  }
  return sum;
}

inline bool protocolLegacyChecksumIsValid(const uint8_t *data, uint8_t len) {
  if (data == nullptr || len == 0) {
    return false;
  }
  return protocolLegacyChecksum(data, len) == data[len - 1];
}

inline bool protocolSequenceIsFresh(uint32_t sequence, uint32_t lastSequence, bool hasLastSequence) {
  return !hasLastSequence || (sequence != lastSequence && sequence - lastSequence < 0x80000000u);
}

inline void protocolRememberSequence(uint32_t sequence, uint32_t &lastSequence, bool &hasLastSequence) {
  lastSequence = sequence;
  hasLastSequence = true;
}
