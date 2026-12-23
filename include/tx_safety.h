#pragma once

#include "control_logic.h"
#include "protocol.h"

struct TxView {
  uint64_t session = 0;
  uint32_t accepted = 0;
  bool statusFresh = false, sampleFresh = false, connected = false, standby = false;
  bool locked = true, drive = false, takeover = false;
  int16_t throttle = 0;
  uint8_t speed = 1, buttons = 0;
  const char *phase = "neutral";
};

// Call all methods under the same lock, including from the radio callback.
class TxSafety {
  enum Phase { Neutral, Brake, Holding, Release, Confirm, Drive };
  static constexpr uint32_t SampleTimeoutMs = 100;
  static constexpr uint32_t StatusTimeoutMs = RADIO_STATUS_TIMEOUT_MS;
  static constexpr uint32_t NeutralConfirmMs = 150;
  Phase phase = Neutral;
  TxView v;
  uint32_t sampled = 0, received = 0, requested = 0, started = 0;
  uint32_t last = 0, firstNeutral = 0;
  uint64_t retired[8] = {};
  uint8_t retiredNext = 0;
  bool blocked = true, sent = false, confirmed = false;

  void expire(uint32_t now) {
    if (v.takeover && now - requested >= 1000) v.takeover = false;
    if (v.statusFresh && now - received >= StatusTimeoutMs) {
      v.statusFresh = v.connected = v.standby = false;
      disarm();
    }
    if (v.sampleFresh && now - sampled >= SampleTimeoutMs) {
      v.sampleFresh = false;
      v.buttons = 0;
      disarm();
    }
    if (phase == Confirm && now - started >= 1000) disarm();
  }

public:
  void disarm() {
    phase = Neutral;
    v.throttle = 0;
    sent = confirmed = false;
  }

  void takeover(uint32_t now) {
    disarm();
    requested = now;
    v.takeover = true;
  }

  bool status(uint32_t now, uint64_t session, uint32_t seq, bool standby,
              bool failsafe, bool locked, uint32_t accepted) {
    expire(now);
    if (!session) return false;
    const bool changed = session != v.session;
    if (changed) {
      for (auto previous : retired) if (session == previous) return false;
      if (v.session) retired[retiredNext++ % 8] = v.session;
    } else if (!protocolSequenceIsFresh(seq, last, true)) return false;
    if (changed || standby || failsafe || (locked && phase == Drive)) disarm();
    v.session = session;
    v.accepted = accepted;
    last = seq;
    received = now;
    v.statusFresh = true;
    v.connected = !standby;
    v.standby = standby;
    blocked = standby || failsafe;
    confirmed = sent && !locked && int32_t(accepted - firstNeutral) >= 0;
    return true;
  }

  void sentNeutral(uint32_t now, uint32_t sequence) {
    expire(now);
    if (phase == Confirm && !sent) {
      sent = true;
      firstNeutral = sequence;
      started = now;
    }
  }

  void sample(uint32_t now, uint32_t at, int16_t raw, uint8_t speed, uint8_t buttons, bool settings) {
    expire(now);
    sampled = at;
    v.sampleFresh = now - at < SampleTimeoutMs;
    v.speed = speed;
    v.buttons = v.sampleFresh && !settings ? buttons : 0;
    if (!v.sampleFresh || !v.connected || blocked || settings || v.takeover) {
      disarm();
      return;
    }
    switch (phase) {
      case Neutral:
        if (!raw) phase = Brake;
        break;
      case Brake:
        if (raw <= -900) {
          phase = Holding;
          started = at;
        }
        break;
      case Holding:
        if (raw > -900) phase = Brake;
        else if (at - started >= 3000) phase = Release;
        break;
      case Release:
        if (!raw) {
          phase = Confirm;
          started = now;
        }
        break;
      case Confirm:
        if (raw) disarm();
        else if (confirmed && now - started >= NeutralConfirmMs) phase = Drive;
        break;
      case Drive:
        v.throttle = slewLimitedThrottle(v.throttle, raw, 40);
        break;
    }
  }

  TxView view(uint32_t now) {
    expire(now);
    static const char *const phases[] = {"neutral", "brake", "holding", "release", "confirm", "drive"};
    v.phase = phases[phase];
    v.drive = phase == Drive;
    v.locked = !v.drive && phase != Confirm;
    return v;
  }
};

#ifdef ARDUINO
// Board entry points supply radio_keys.h; host tests supply a fake radio.

struct TxSnapshot {
  TxView output;
  StatusPacket status;
  uint32_t packets, lost, faults, controlSequence;
};

template<bool S3>
class TxLink {
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  struct Guard {
    portMUX_TYPE &lock;
    explicit Guard(portMUX_TYPE &m) : lock(m) { portENTER_CRITICAL(&lock); }
    ~Guard() { portEXIT_CRITICAL(&lock); }
  };
  TxSafety safety;
  StatusPacket lastStatus = {};
  uint32_t packets = 0, lost = 0, faults = 0, controlSequence = 0;
  uint64_t radioSession = 0;
  bool ready = false;
#ifdef FAN_CONTROLLER_HIL
  bool local = true;
#else
  static constexpr bool local = false;
#endif

public:
  void enableRadio() {
    Guard guard(mux);
    ready = true;
  }

  void disarm(bool takeover = false) {
    Guard guard(mux);
    if (takeover) safety.takeover(millis());
    else safety.disarm();
  }

  void publish(uint32_t at, int16_t raw, uint8_t speed, uint8_t buttons, bool settings) {
    Guard guard(mux);
    const uint32_t now = millis();
    safety.sample(now, at, raw, speed, buttons, settings);
    // Local HIL has no RF queue. Require a subsequent unlocked status.
    if (local) safety.sentNeutral(now, lastStatus.acceptedSequence);
  }

  TxSnapshot snapshot() {
    Guard guard(mux);
    return {safety.view(millis()), lastStatus, packets, lost, faults, controlSequence};
  }

  bool receive(const uint8_t *data, int len, bool injected = false) {
    StatusPacket pkt = {};
    if (data && len == sizeof(pkt)) memcpy(&pkt, data, sizeof(pkt));
    const bool valid = pkt.head == STATUS_PACKET_HEAD && pkt.type == STATUS_PACKET_TYPE &&
        pkt.version == STATUS_PROTOCOL_VERSION &&
        protocolCrc8(data, offsetof(StatusPacket, crc)) == pkt.crc &&
        (injected || radioVerify(pkt, S3));
    Guard guard(mux);
    if (injected != local || (!local && !ready)) return false;
    if (!valid || !safety.status(millis(), pkt.session, pkt.sequence,
          pkt.status & STATUS_FLAG_STANDBY, pkt.status & STATUS_FLAG_FAILSAFE,
          pkt.status & STATUS_FLAG_OUTPUT_LOCKED, pkt.acceptedSequence)) {
      ++faults;
      return false;
    }
    if (pkt.session == lastStatus.session) {
      const uint32_t delta = pkt.sequence - lastStatus.sequence;
      lost += delta - 1;
    } else {
      lost = 0;
    }
    if (!local && radioSession != pkt.session) {
      radioSession = pkt.session;
      controlSequence = 0;
    }
    lastStatus = pkt;
    ++packets;
    return true;
  }

  void send(const uint8_t *mac) {
    ControlPacket pkt = {};
    {
      Guard guard(mux);
      if (!ready || local) return;
      const TxView v = safety.view(millis());
      pkt.head = CONTROL_PACKET_HEAD;
      pkt.type = CONTROL_PACKET_TYPE;
      pkt.version = CONTROL_PROTOCOL_VERSION;
      pkt.sequence = ++controlSequence;
      pkt.session = v.session;
      pkt.throttle = v.throttle;
      pkt.speedLevel = v.speed;
      pkt.buttons = v.buttons;
      pkt.flags = (v.locked ? STATUS_FLAG_OUTPUT_LOCKED : 0) |
                  (v.takeover ? CONTROL_FLAG_TAKEOVER_REQUEST : 0);
    }
    pkt.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&pkt), offsetof(ControlPacket, crc));
    if (!radioSign(pkt, S3)) return;
    // Signing can yield. Don't enqueue a revoked or expired command.
    {
      Guard guard(mux);
      const TxView v = safety.view(millis());
      if (local || v.session != pkt.session || v.locked != bool(pkt.flags & STATUS_FLAG_OUTPUT_LOCKED) ||
          v.takeover != bool(pkt.flags & CONTROL_FLAG_TAKEOVER_REQUEST) ||
          v.throttle != pkt.throttle || v.speed != pkt.speedLevel || v.buttons != pkt.buttons) return;
    }
    if (esp_now_send(mac, reinterpret_cast<const uint8_t *>(&pkt), sizeof(pkt)) == ESP_OK &&
        !pkt.flags && !pkt.throttle) {
      Guard guard(mux);
      if (!local && lastStatus.session == pkt.session) safety.sentNeutral(millis(), pkt.sequence);
    }
  }

#ifdef FAN_CONTROLLER_HIL
  bool radioEnabled() {
    Guard guard(mux);
    return ready && !local;
  }

  void setLocal(bool value, bool reset = false) {
    Guard guard(mux);
    if (value == local && !reset) return;
    local = value;
    safety = TxSafety();
    lastStatus = {};
  }

  void printHil(const TxView &v) {
    static_assert(HIL_MAX_TEXT_LENGTH > 2 * sizeof(StatusPacket), "HIL status hex truncated");
    auto json = [](bool b) { return b ? "true" : "false"; };
    Serial.printf("\"radio_protocol\":3,\"session\":\"%llu\",\"accepted_sequence\":%lu,\"standby\":%s,"
                  "\"status_fresh\":%s,\"sample_fresh\":%s,\"arm_phase\":\"%s\","
                  "\"drive_enabled\":%s,\"tx_locked\":%s,\"tx_throttle\":%d,\"takeover_active\":%s,",
                  (unsigned long long)v.session, (unsigned long)v.accepted, json(v.standby),
                  json(v.statusFresh), json(v.sampleFresh), v.phase, json(v.drive),
                  json(v.locked), v.throttle, json(v.takeover));
  }
#endif
};
#endif
