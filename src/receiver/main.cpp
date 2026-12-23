/*
 * ESP-NOW 接收器完整代码（固定MAC版）
 * 
 * 硬件配置：
 * - PPM输出 : GPIO4
 * - 状态LED : GPIO2
 * - UART    : GPIO6, 7
 * - 蜂鸣器  : GPIO3
 */
#include <Arduino.h>
#include <VescUart.h>
#include <esp_now.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include "beep_profiles.h"
#include "control_logic.h"
#include "diagnostic_protocol.h"
#include "protocol.h"
#include "receiver_frame.h"
#include "radio_keys.h"
#ifdef FAN_CONTROLLER_HIL
#include "hil_protocol.h"
#include "hil_safety.h"
#endif
// ========== 引脚定义 ==========
#define PWM_OUT_1 4  //SERVO
#define LED_STATUS 2
#define BUZZER_PIN 3

// ========== PWM配置 ==========
#define PWM_FREQ 50
#define PWM_RES 10
// #define PWM_MIN 512
// #define PWM_MAX 1024

#define PWM_MIN 51   // 1.0ms @ 50Hz 10bit
#define PWM_MAX 102  // 2.0ms @ 50Hz 10bit

// ========== 参数配置 ==========
#define TELEMETRY_RATE_HZ 20
#define BATTERY_READ_HZ 5
#define LINK_ALERT_INTERVAL 2000
#define LINK_ALERT_BEEP_MS 200
#define REMOTE_HORN_MAX_MS 3000
#define CONNECTION_BEEP_MS 160
#define ESPNOW_CHANNEL 1

VescUart VESC;

// ========== 发射器MAC地址 ==========
// C3 基础版: AC:EB:E6:44:D5:54
// S3 高级版: 48:CA:43:9A:A9:B0
uint8_t transmitterMac[] = { 0xAC, 0xEB, 0xE6, 0x44, 0xD5, 0x54 };
uint8_t s3TransmitterMac[] = { 0x48, 0xCA, 0x43, 0x9A, 0xA9, 0xB0 };

// ========== 全局变量 ==========
hw_timer_t *timer = NULL;
portMUX_TYPE timerMux = portMUX_INITIALIZER_UNLOCKED;

volatile bool sendTelemetryFlag = false;
volatile bool readBatteryFlag = false;
volatile uint32_t timerCounter = 0;

volatile bool connected = false;
volatile int16_t lastRssi = -100;

volatile int16_t throttle = 0;
volatile int16_t speed = 0;
volatile uint8_t speedLevel = 1;
volatile uint8_t buttons = 0;
uint32_t diagnosticReceivedPackets = 0;
uint32_t diagnosticLostPackets = 0;
uint32_t diagnosticFaultCount = 0;
uint32_t diagnosticIgnoredPackets = 0;
uint32_t diagnosticMaxPacketGapMs = 0;
uint32_t diagnosticLastPacketMs = 0;
uint32_t diagnosticFailsafeCount = 0;
ControllerSourceState controllerSource = {};

volatile int16_t lastPwmValue = 76;
// uint8_t motorPWMValues[4] = { 0, 0, 0, 0 };
float batteryVoltage = 0.0;
uint16_t batteryVoltageX100 = 0;
bool failsafeActive = false;
bool protocolFault = false;
bool vescTelemetryValid = false;
bool sourceOutputLocked = true;
uint32_t failsafeBeepUntil = 0;
uint32_t lastLinkAlertTime = 0;
bool linkAlertHasFired = false;
uint32_t remoteHornStartTime = 0;
bool remoteHornActive = false;
bool remoteHornTimeoutReported = false;
volatile bool connectionBeepPending = false;
uint32_t buzzerHoldUntil = 0;

#ifdef FAN_CONTROLLER_HIL
static constexpr uint32_t HIL_OUTPUT_WATCHDOG_MS = 10000;
HilOutputGate hilOutputGate = hilInitialOutputGate((PWM_MIN + PWM_MAX) / 2);
char hilLastError[24] = "ok";
uint32_t hilLastSequence = 0;
uint8_t hilLastFrame[sizeof(ControlPacket)] = {};
size_t hilLastFrameLength = 0;
uint8_t hilLastFrameMac[6] = {};
ReceiverFrameResult hilLastFrameResult = RECEIVER_FRAME_BAD_LENGTH;
enum HilVescMode : uint8_t { HIL_VESC_PHYSICAL, HIL_VESC_VALUE, HIL_VESC_FAULT };
HilVescMode hilVescMode = HIL_VESC_PHYSICAL;
int32_t hilVescVoltageX100 = 0;
int32_t hilVescRpm = 0;
#endif

// Arduino tone uses channel 0. Channels 0 and 1 share its timer.
constexpr int SERVO_CHANNEL = 2;

bool isBoundTransmitter(const uint8_t *mac) {
  return memcmp(mac, transmitterMac, 6) == 0 || memcmp(mac, s3TransmitterMac, 6) == 0;
}

const char *controllerNameForMac(const uint8_t *mac) {
  if (controllerMacEquals(mac, transmitterMac)) {
    return "c3";
  }
  if (controllerMacEquals(mac, s3TransmitterMac)) {
    return "s3";
  }
  return "unknown";
}

const uint8_t *macForControllerName(const char *name) {
  if (strcmp(name, "c3") == 0 || strcmp(name, "transmitter") == 0 || strcmp(name, "a") == 0) {
    return transmitterMac;
  }
  if (strcmp(name, "s3") == 0 || strcmp(name, "s3_transmitter") == 0 || strcmp(name, "b") == 0) {
    return s3TransmitterMac;
  }
  return nullptr;
}

struct RadioInput {
  ControlPacket packet;
  uint32_t receivedAt;
  bool s3;
};
QueueHandle_t radioInbox = nullptr;
bool radioReady = false;
RadioWindow peers[2] = {};
ReceiverGate gate = {};
uint32_t lastControlSequence = 0;
uint32_t statusSequence = 0;
uint32_t lastChallenge[2] = {};

struct PwmRequest {
  uint32_t sampledAt;
  int duty;
};
QueueHandle_t pwmQueue = nullptr;
constexpr int NEUTRAL = (PWM_MIN + PWM_MAX) / 2;

// Only this task writes PWM after startup. A blocked loop cannot renew a command.
void pwmWorker(void *) {
  PwmRequest request = {0, NEUTRAL};
  for (;;) {
    xQueueReceive(pwmQueue, &request, pdMS_TO_TICKS(5) + 1);
    if (millis() - request.sampledAt >= CONTROL_TIMEOUT_MS) request.duty = NEUTRAL;
    ledcWrite(SERVO_CHANNEL, request.duty);
    lastPwmValue = request.duty;
  }
}

void renewSession(bool s3) {
  uint64_t challenge;
  do {
    esp_fill_random(&challenge, sizeof(challenge));
  } while (!challenge || challenge == peers[s3].session);
  peers[s3].rotate(challenge);
  lastChallenge[s3] = millis();
}

void updateMotors();
void checkFailsafe();

void disarmReceiver() {
  gate = {};
  sourceOutputLocked = true;
  throttle = 0;
  speedLevel = 1;
  buttons = 0;
  connected = false;
  lastControlSequence = 0;
  updateMotors();
}

// Radio authentication occurs before this boundary. HIL injects locally decoded bytes.
ReceiverFrameResult processControlFrame(const uint8_t *mac, const uint8_t *data, size_t len, uint32_t receivedAt) {
  checkFailsafe();
  if (!isBoundTransmitter(mac)) {
    ++diagnosticIgnoredPackets;
    return RECEIVER_FRAME_BAD_HEADER;
  }
  ControlPacket frame = {};
  const auto result = receiverDecodeControlFrame(data, len, frame);
  if (result != RECEIVER_FRAME_OK) {
    protocolFault = true;
    ++diagnosticFaultCount;
    return result;
  }
  const bool s3 = controllerMacEquals(mac, s3TransmitterMac);
  if (millis() - receivedAt >= CONTROL_TIMEOUT_MS || frame.session != peers[s3].session) {
    ++diagnosticIgnoredPackets;
    return RECEIVER_FRAME_BAD_SESSION;
  }
  if (!peers[s3].take(frame.session, frame.sequence)) {
    ++diagnosticIgnoredPackets;
    return RECEIVER_FRAME_STALE;
  }
  const bool locked = frame.flags & STATUS_FLAG_OUTPUT_LOCKED;
  const bool takeover = frame.flags & CONTROL_FLAG_TAKEOVER_REQUEST;
  const bool active = controllerSourceIsActive(mac, controllerSource);
  if ((locked && frame.throttle) || (takeover && !locked)) {
    if (active) {
      disarmReceiver();
      renewSession(s3);
      failsafeActive = true;
    }
    protocolFault = true;
    ++diagnosticFaultCount;
    return RECEIVER_FRAME_BAD_FIELDS;
  }
  if (!active) {
    if (!locked || (controllerSource.hasActiveController && !takeover)) {
      ++diagnosticIgnoredPackets;
      return RECEIVER_FRAME_IGNORED;
    }
    disarmReceiver();
    if (controllerSource.hasActiveController) renewSession(!s3);
  }
  const bool wasConnected = connected;
  rememberActiveController(mac, controllerSource, false, receivedAt);
  gate.accept(receivedAt, frame.throttle, frame.flags);
  lastControlSequence = frame.sequence;
  sourceOutputLocked = !gate.driveAllowed(millis());
  throttle = sourceOutputLocked ? 0 : frame.throttle;
  speedLevel = frame.speedLevel;
  buttons = gate.stable == 3 ? frame.buttons : 0;
  connected = gate.stable == 3;
  if (connected && !wasConnected) connectionBeepPending = true;
  failsafeActive = false;
  protocolFault = false;
  updateReceiverPacketGapDiagnostics(receivedAt, diagnosticLastPacketMs, diagnosticMaxPacketGapMs);
  ++diagnosticReceivedPackets;
  updateMotors();
  digitalWrite(LED_STATUS, !digitalRead(LED_STATUS));
  return RECEIVER_FRAME_OK;
}

void drainRadio() {
  RadioInput input;
  for (int i=0; radioInbox && i<8 && xQueueReceive(radioInbox, &input, 0); ++i) {
    if (!radioVerify(input.packet, input.s3)) {
      ++diagnosticFaultCount;
      continue;
    }
    processControlFrame(input.s3 ? s3TransmitterMac : transmitterMac,
                        reinterpret_cast<const uint8_t *>(&input.packet),
                        sizeof(input.packet), input.receivedAt);
  }
}
// ========== 硬件定时器中断 ==========
void IRAM_ATTR onTimer() {
  portENTER_CRITICAL_ISR(&timerMux);
  timerCounter++;
  if (timerCounter % 5 == 0) sendTelemetryFlag = true;
  if (timerCounter % 20 == 0) readBatteryFlag = true;
  portEXIT_CRITICAL_ISR(&timerMux);
}

void beep(uint16_t frequency_hz, uint16_t duration_ms) {
#ifdef FAN_CONTROLLER_HIL
  hilOutputGate.expectedBuzzer = true;
  if (!hilActualBuzzer(hilOutputGate)) {
    noTone(BUZZER_PIN);
    buzzerHoldUntil = millis() + duration_ms;
    return;
  }
#endif
  tone(BUZZER_PIN, frequency_hz, duration_ms);  // 自动停止
  buzzerHoldUntil = millis() + duration_ms;
}

void alarmBeep() {
  static uint32_t last = 0;
  if (millis() - last > 100) {
    last = millis();
    tone(BUZZER_PIN, BEEP_FREQ_FAILSAFE, 100);  // 100ms鸣叫
  }
}

void stopBuzzer() {
#ifdef FAN_CONTROLLER_HIL
  hilOutputGate.expectedBuzzer = false;
#endif
  noTone(BUZZER_PIN);
}

// ========== 初始化 ==========
void setupPins() {
  ledcSetup(SERVO_CHANNEL, PWM_FREQ, PWM_RES);
  ledcAttachPin(PWM_OUT_1, SERVO_CHANNEL);

  pinMode(LED_STATUS, OUTPUT);
  digitalWrite(LED_STATUS, LOW);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  // analogReadResolution(12);
  // analogSetAttenuation(ADC_11db);
}

void setupESPNOW() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  // 固定信道，必须与发射端一致。
  WiFi.channel(ESPNOW_CHANNEL);
  esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW初始化失败！");
    return;
  }

  // 添加固定发射器配对
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, transmitterMac, 6);
  peer.channel = ESPNOW_CHANNEL;
  if (!configureRadioPeer(peer, false)) return;

  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("添加发射器失败！");
    return;
  }

  esp_now_peer_info_t s3Peer = {};
  memcpy(s3Peer.peer_addr, s3TransmitterMac, 6);
  s3Peer.channel = ESPNOW_CHANNEL;
  if (!configureRadioPeer(s3Peer, true)) return;
  esp_now_del_peer(s3TransmitterMac);
  if (esp_now_add_peer(&s3Peer) != ESP_OK) {
    Serial.println("添加S3发射器失败！");
    return;
  }
  Serial.println("发射器配对成功");

  radioInbox = xQueueCreate(12, sizeof(RadioInput));
  if (!radioInbox || !pwmQueue) return;
  if (esp_now_register_recv_cb([](const uint8_t *mac, const uint8_t *data, int len) {
    if (!isBoundTransmitter(mac) || len != sizeof(ControlPacket)) return;
    RadioInput input = {};
    input.s3 = controllerMacEquals(mac, s3TransmitterMac);
    input.receivedAt = millis();
    memcpy(&input.packet, data, sizeof(input.packet));
    xQueueSend(radioInbox, &input, 0);
  }) != ESP_OK) return;
  radioReady = true;

  // 发送回调
  esp_now_register_send_cb([](const uint8_t *, esp_now_send_status_t) {});

  Serial.println("ESP-NOW初始化完成");
}

void setupTimer() {
  timer = timerBegin(1, 80, true);
  timerAttachInterrupt(timer, &onTimer, true);
  timerAlarmWrite(timer, 10000, true);
  timerAlarmEnable(timer);
}

// ========== 电机控制 ==========
void updateMotors() {
  const int demand = sourceOutputLocked || !gate.driveAllowed(millis()) ? 0 : throttle;
  int limitedThrottle = constrainedThrottle(demand, speedLevel);
  int pwmValue = pwmDutyForThrottle(demand, speedLevel, PWM_MIN, PWM_MAX);

  // 仅输出到 GPIO4 (VESC servo)
#ifdef FAN_CONTROLLER_HIL
  hilSetExpectedPwm(hilOutputGate, pwmValue);
  pwmValue = hilActualPwm(hilOutputGate);
#endif
  const PwmRequest request = {gate.last, pwmValue};
  if (pwmQueue) xQueueOverwrite(pwmQueue, &request);
  static uint32_t lastPrint = 0;
  if (millis() - lastPrint > 1000) {
    lastPrint = millis();
    Serial.printf("THR:%4d SPD:%d BTN:%02X %s\n",
                  limitedThrottle, speedLevel, buttons,
                  failsafeActive ? "[FAILSAFE]" : "");

    Serial.printf("PWM value: %d (throttle=%d)\n", pwmValue, limitedThrottle);
  }
}

// ========== 失控保护 ==========
void checkFailsafe() {
  const uint32_t now = millis();
  for (int i=0; i<2; ++i) {
    const bool owner = controllerSourceIsActive(i ? s3TransmitterMac : transmitterMac, controllerSource);
    if (!owner && now - lastChallenge[i] >= SOURCE_RETENTION_MS) renewSession(i);
  }
  if (!controllerSource.hasActiveController) return;
  const uint32_t age = now - controllerSource.lastSeenMs;
  if (age >= CONTROL_TIMEOUT_MS && !failsafeActive) {
    disarmReceiver();
    renewSession(controllerMacEquals(controllerSource.activeMac, s3TransmitterMac));
    failsafeActive = true;
    ++diagnosticFailsafeCount;
  }
  if (age >= SOURCE_RETENTION_MS) {
    controllerSource.hasActiveController = false;
    renewSession(false);
    renewSession(true);
  }
}
void updateLinkAlert() {
  if (shouldEmitReceiverLinkAlert(connected, failsafeActive, millis(), lastLinkAlertTime, linkAlertHasFired, LINK_ALERT_INTERVAL)) {
    Serial.println("遥控器未连接，接收端提示音");
    beep(BEEP_FREQ_LINK_ALERT, LINK_ALERT_BEEP_MS);
    failsafeBeepUntil = millis() + LINK_ALERT_BEEP_MS;
  }
}

bool updateRemoteHorn() {
  const bool requested = buttons & 0x02;
  const bool allowed = shouldAllowRemoteHorn(requested, millis(), remoteHornStartTime, remoteHornActive, REMOTE_HORN_MAX_MS);

  if (!requested) {
    remoteHornTimeoutReported = false;
    return false;
  }

  if (!allowed && !remoteHornTimeoutReported) {
    remoteHornTimeoutReported = true;
    Serial.println("远程蜂鸣超时保护，已停止");
  }

  return allowed;
}

void updateConnectionBeep() {
  if (!connectionBeepPending) {
    return;
  }

  connectionBeepPending = false;
  Serial.println("遥控器连接成功，接收端提示音");
  beep(BEEP_FREQ_CONNECTED, CONNECTION_BEEP_MS);
}

// ========== 电池检测 ==========
void readBattery() {
  // long sum = 0;
  // for (int i = 0; i < 10; i++) {
  //   sum += analogRead(BATTERY_PIN);
  //   delayMicroseconds(100);
  // }
  // int raw = sum / 10;
  // batteryVoltage = raw * 3.3 / 4095.0 * 2.0;
  // batteryVoltageX100 = (uint16_t)(batteryVoltage * 100);

  // if (batteryVoltage < 6.0) {
  //   static uint32_t lastAlarm = 0;
  //   if (millis() - lastAlarm > 2000) {
  //     lastAlarm = millis();
  //     beep(200);
  //     Serial.printf("电池低压: %.2fV\n", batteryVoltage);
  //   }
  // }
  batteryVoltageX100 = 4800;
}

// ========== 回传数据 ==========
void sendTelemetry() {
  if (!radioReady) return;
  for (int i=0; i<2; ++i) {
    const auto *target = i ? s3TransmitterMac : transmitterMac;
    const bool active = controllerSourceIsActive(target, controllerSource);
    StatusPacket pkt = {};
    pkt.head = STATUS_PACKET_HEAD;
    pkt.type = STATUS_PACKET_TYPE;
    pkt.version = STATUS_PROTOCOL_VERSION;
    pkt.sequence = statusSequence;
    pkt.session = peers[i].session;
    pkt.acceptedSequence = active ? lastControlSequence : 0;
    pkt.rssi = lastRssi;
    pkt.voltage = batteryVoltageX100;
    pkt.motorPWM[0] = (uint8_t)clampInt(mapLong(lastPwmValue, PWM_MIN, PWM_MAX, 0, 255), 0, 255);
    pkt.speed = speed;
    pkt.status = (failsafeActive ? STATUS_FLAG_FAILSAFE : 0) |
                 (vescTelemetryValid ? STATUS_FLAG_VESC_VALID : 0) |
                 (protocolFault ? STATUS_FLAG_PROTOCOL_FAULT : 0) |
                 (!active || sourceOutputLocked ? STATUS_FLAG_OUTPUT_LOCKED : 0) |
                 (!active ? STATUS_FLAG_STANDBY : 0);
    pkt.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&pkt), offsetof(StatusPacket, crc));
    if (radioSign(pkt, i)) esp_now_send(target, (uint8_t *)&pkt, sizeof(pkt));
  }
  ++statusSequence;
}

void printDiagnosticStatus() {
  char line[160] = {};
  diagnosticFormatStatusLine(line,
                             sizeof(line),
                             "receiver",
                             connected,
                             diagnosticReceivedPackets,
                             diagnosticLostPackets,
                             diagnosticFaultCount);
  Serial.printf("%s ignored=%lu active=%s max_gap_ms=%lu failsafes=%lu\n",
                line,
                (unsigned long)diagnosticIgnoredPackets,
                controllerSource.hasActiveController ? controllerNameForMac(controllerSource.activeMac) : "none",
                (unsigned long)diagnosticMaxPacketGapMs,
                (unsigned long)diagnosticFailsafeCount);
}

void handleDiagnosticCommand(const String &line) {
  if (line == "DIAG PING") {
    Serial.println("DIAG PONG role=receiver protocol=3 legacy=0");
    return;
  }
  if (line == "DIAG STATUS") {
    printDiagnosticStatus();
    return;
  }
  if (line.length() > 0) {
    Serial.println("DIAG ERR unknown");
    diagnosticFaultCount++;
  }
}

void updateDiagnosticSerial() {
  static String line;
  for (int budget=192; budget && Serial.available() > 0; --budget) {
    const char c = (char)Serial.read();
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      handleDiagnosticCommand(line);
      line = "";
    } else if (line.length() < 96) {
      line += c;
    } else {
      line = "";
      diagnosticFaultCount++;
      Serial.println("DIAG ERR overflow");
    }
  }
}

#ifdef FAN_CONTROLLER_HIL
void sendHilAck(uint32_t sequence, bool ok, const char *error = nullptr) {
  Serial.printf("{\"type\":\"ack\",\"sequence\":%lu,\"ok\":%s",
                static_cast<unsigned long>(sequence), ok ? "true" : "false");
  if (error != nullptr) Serial.printf(",\"error\":\"%s\"", error);
  Serial.println("}");
}

bool hilDecodeHex(const char *text, uint8_t *output, size_t capacity, size_t &length) {
  length = 0;
  if (text == nullptr) return false;
  const size_t textLength = strlen(text);
  if (textLength == 0 || (textLength & 1u) != 0 || textLength / 2 > capacity) return false;
  for (size_t i = 0; i < textLength; i += 2) {
    char pair[3] = {text[i], text[i + 1], '\0'};
    char *end = nullptr;
    const unsigned long value = strtoul(pair, &end, 16);
    if (end != pair + 2 || value > 255) return false;
    output[length++] = static_cast<uint8_t>(value);
  }
  return true;
}

void rememberHilFrame(const uint8_t *mac, const uint8_t *data, size_t length, ReceiverFrameResult result) {
  memcpy(hilLastFrameMac, mac, sizeof(hilLastFrameMac));
  hilLastFrameLength = min(length, sizeof(hilLastFrame));
  memcpy(hilLastFrame, data, hilLastFrameLength);
  hilLastFrameResult = result;
}

ReceiverFrameResult injectHilFrame(const uint8_t *mac, const uint8_t *data, size_t length) {
  const ReceiverFrameResult result = processControlFrame(mac, data, length, millis());
  rememberHilFrame(mac, data, length, result);
  return result;
}

void sendHilStatus(uint32_t sequence) {
  checkFailsafe();
  updateMotors();
  const int16_t expectedPwm = hilOutputGate.expectedPwm;
  const int16_t actualPwm = lastPwmValue;
  const bool expectedBuzzer = updateRemoteHorn() || millis() < buzzerHoldUntil;
  Serial.printf("{\"type\":\"status\",\"sequence\":%lu,\"ok\":true,"
                "\"firmware\":\"fan-controller-receiver\",\"protocol\":%u,\"role\":\"receiver\","
                "\"uptime_ms\":%lu,\"last_sequence\":%lu,\"last_result\":\"%s\",",
                static_cast<unsigned long>(sequence), HIL_PROTOCOL_VERSION,
                static_cast<unsigned long>(millis()), static_cast<unsigned long>(hilLastSequence), hilLastError);
  Serial.printf("\"outputs_unlocked\":%s,\"watchdog_remaining_ms\":%lu,"
                "\"connected\":%s,\"failsafe\":%s,\"protocol_fault\":%s,"
                "\"active_controller\":\"%s\",\"stable_packets\":%u,",
                hilOutputGate.unlocked ? "true" : "false",
                hilOutputGate.unlocked ? static_cast<unsigned long>(HIL_OUTPUT_WATCHDOG_MS - min(static_cast<uint32_t>(millis() - hilOutputGate.lastCommandAt), HIL_OUTPUT_WATCHDOG_MS)) : 0UL,
                connected ? "true" : "false", failsafeActive ? "true" : "false", protocolFault ? "true" : "false",
                controllerSource.hasActiveController ? controllerNameForMac(controllerSource.activeMac) : "none",
                gate.stable);
  Serial.printf("\"radio_protocol\":3,\"drive_enabled\":%s,\"source_locked\":%s,\"radio_ready\":%s,",
                gate.driveAllowed(millis()) ? "true" : "false", sourceOutputLocked ? "true" : "false",
                radioReady ? "true" : "false");
  Serial.printf("\"c3_session\":\"%llu\",\"s3_session\":\"%llu\",",
                (unsigned long long)peers[0].session, (unsigned long long)peers[1].session);
  Serial.printf("\"remote\":{\"frame_length\":%u,\"frame_result\":%u,\"sequence\":%u,"
                "\"throttle\":%d,\"speed_level\":%u,\"buttons\":%u},",
                static_cast<unsigned>(hilLastFrameLength), static_cast<unsigned>(hilLastFrameResult),
                lastControlSequence, throttle, speedLevel, buttons);
  Serial.printf("\"vesc\":{\"mode\":\"%s\",\"valid\":%s,\"voltage_x100\":%u,\"speed\":%d},",
                hilVescMode == HIL_VESC_PHYSICAL ? "physical" : (hilVescMode == HIL_VESC_VALUE ? "value" : "fault"),
                vescTelemetryValid ? "true" : "false", batteryVoltageX100, speed);
  Serial.printf("\"diagnostics\":{\"received\":%lu,\"lost\":%lu,\"faults\":%lu,\"ignored\":%lu,"
                "\"failsafes\":%lu,\"max_gap_ms\":%lu},",
                static_cast<unsigned long>(diagnosticReceivedPackets), static_cast<unsigned long>(diagnosticLostPackets),
                static_cast<unsigned long>(diagnosticFaultCount), static_cast<unsigned long>(diagnosticIgnoredPackets),
                static_cast<unsigned long>(diagnosticFailsafeCount), static_cast<unsigned long>(diagnosticMaxPacketGapMs));
  Serial.printf("\"expected_outputs\":{\"pwm\":%d,\"buzzer\":%s},"
                "\"actual_outputs\":{\"pwm\":%d,\"buzzer\":%s}}\n",
                expectedPwm, expectedBuzzer ? "true" : "false", actualPwm,
                (hilOutputGate.unlocked && expectedBuzzer) ? "true" : "false");
}

void resetHilReceiverState() {
  throttle = 0;
  speedLevel = 1;
  buttons = 0;
  connected = false;
  failsafeActive = true;
  protocolFault = false;
  gate = {};
  controllerSource = {};
  lastControlSequence = 0;
  renewSession(false);
  renewSession(true);
  sourceOutputLocked = true;
  hilOutputGate = hilInitialOutputGate((PWM_MIN + PWM_MAX) / 2);
  hilLastFrameLength = 0;
  hilLastFrameResult = RECEIVER_FRAME_BAD_LENGTH;
  strcpy(hilLastError, "ok");
  updateMotors();
  noTone(BUZZER_PIN);
}

void handleHilCommand(const HilCommand &command) {
  hilLastSequence = command.sequence;
  strcpy(hilLastError, "ok");
  const uint32_t commandAt = millis();
  if (hilApplyOutputWatchdog(hilOutputGate, commandAt, HIL_OUTPUT_WATCHDOG_MS)) {
    updateMotors();
    noTone(BUZZER_PIN);
  }
  hilOutputGate.lastCommandAt = commandAt;
  switch (command.type) {
    case HIL_COMMAND_PING:
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_STATUS:
      sendHilStatus(command.sequence);
      return;
    case HIL_COMMAND_OUTPUTS_LOCK:
      hilSetOutputsUnlocked(hilOutputGate, false, millis());
      updateMotors();
      noTone(BUZZER_PIN);
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_OUTPUTS_UNLOCK:
      if (gate.armed || throttle || buttons || !pwmQueue) {
        sendHilAck(command.sequence, false, "busy");
        return;
      }
      hilSetOutputsUnlocked(hilOutputGate, true, millis());
      updateMotors();
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_REMOTE_CONTROL: {
      const uint8_t *mac = macForControllerName(command.text);
      if (mac == nullptr || command.values[0] < -1000 || command.values[0] > 1000 ||
          command.values[1] < 1 || command.values[1] > 3 || command.values[2] < 0 || command.values[2] > 255 ||
          command.values[3] < 0 || command.values[3] > 255) {
        sendHilAck(command.sequence, false, "invalid_argument");
        return;
      }
      ControlPacket frame = {};
      frame.head = CONTROL_PACKET_HEAD;
      frame.type = CONTROL_PACKET_TYPE;
      frame.version = CONTROL_PROTOCOL_VERSION;
      frame.sequence = command.sequence;
      frame.session = peers[controllerMacEquals(mac, s3TransmitterMac)].session;
      frame.throttle = static_cast<int16_t>(command.values[0]);
      frame.speedLevel = static_cast<uint8_t>(command.values[1]);
      frame.buttons = static_cast<uint8_t>(command.values[2]);
      frame.flags = static_cast<uint8_t>(command.values[3]);
      frame.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&frame), offsetof(ControlPacket, crc));
      const ReceiverFrameResult result = injectHilFrame(mac, reinterpret_cast<const uint8_t *>(&frame), sizeof(frame));
      if (result != RECEIVER_FRAME_OK && result != RECEIVER_FRAME_IGNORED) {
        sendHilAck(command.sequence, false, "invalid_argument");
        return;
      }
      sendHilAck(command.sequence, true);
      return;
    }
    case HIL_COMMAND_REMOTE_FRAME: {
      const uint8_t *mac = macForControllerName(command.text);
      uint8_t bytes[sizeof(ControlPacket)] = {};
      size_t length = 0;
      if (mac == nullptr || !hilDecodeHex(command.data, bytes, sizeof(bytes), length)) {
        sendHilAck(command.sequence, false, "invalid_argument");
        return;
      }
      const ReceiverFrameResult result = injectHilFrame(mac, bytes, length);
      if (result != RECEIVER_FRAME_OK) {
        sendHilAck(command.sequence, false, result == RECEIVER_FRAME_BAD_LENGTH ? "invalid_argument" : "frame_rejected");
        return;
      }
      sendHilAck(command.sequence, true);
      return;
    }
    case HIL_COMMAND_REMOTE_REPEAT:
      if (command.values[0] < 1 || command.values[0] > 100 || hilLastFrameLength == 0) {
        sendHilAck(command.sequence, false, "invalid_argument");
        return;
      }
      for (int32_t i = 0; i < command.values[0]; i++) injectHilFrame(hilLastFrameMac, hilLastFrame, hilLastFrameLength);
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_REMOTE_INVALID: {
      const uint8_t *sourceMac = macForControllerName(command.text);
      uint8_t unknownMac[6] = {1, 2, 3, 4, 5, 6};
      if (sourceMac == nullptr) { sendHilAck(command.sequence, false, "invalid_argument"); return; }
      ControlPacket frame = {};
      frame.head = CONTROL_PACKET_HEAD;
      frame.type = CONTROL_PACKET_TYPE;
      frame.version = CONTROL_PROTOCOL_VERSION;
      frame.sequence = command.sequence;
      frame.session = peers[controllerMacEquals(sourceMac, s3TransmitterMac)].session;
      frame.speedLevel = 1;
      frame.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&frame), offsetof(ControlPacket, crc));
      const uint8_t *mac = sourceMac;
      size_t length = sizeof(frame);
      if (strcmp(command.data, "crc") == 0) frame.crc ^= 0xFF;
      else if (strcmp(command.data, "unknown_address") == 0) mac = unknownMac;
      else if (strcmp(command.data, "unknown_command") == 0) { frame.type = 0x7F; frame.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&frame), offsetof(ControlPacket, crc)); }
      else if (strcmp(command.data, "truncated") == 0) length -= 2;
      else if (strcmp(command.data, "stale") == 0) {
        frame.sequence = lastControlSequence;
        frame.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&frame), offsetof(ControlPacket, crc));
      } else if (strcmp(command.data, "session") == 0) {
        frame.session ^= 1;
        frame.crc = protocolCrc8(reinterpret_cast<const uint8_t *>(&frame), offsetof(ControlPacket, crc));
      }
      else { sendHilAck(command.sequence, false, "invalid_argument"); return; }
      injectHilFrame(mac, reinterpret_cast<const uint8_t *>(&frame), length);
      sendHilAck(command.sequence, true);
      return;
    }
    case HIL_COMMAND_VESC_PHYSICAL:
      hilVescMode = HIL_VESC_PHYSICAL;
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_VESC_FAULT:
      hilVescMode = HIL_VESC_FAULT;
      vescTelemetryValid = false;
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_VESC_VALUE:
      if (command.values[0] < 0 || command.values[0] > 10000) {
        sendHilAck(command.sequence, false, "invalid_argument");
        return;
      }
      hilVescMode = HIL_VESC_VALUE;
      hilVescVoltageX100 = command.values[0];
      hilVescRpm = command.values[1];
      vescTelemetryValid = true;
      batteryVoltageX100 = static_cast<uint16_t>(hilVescVoltageX100);
      speed = static_cast<int16_t>(hilVescRpm * 0.00207f);
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_RESET:
      resetHilReceiverState();
      sendHilAck(command.sequence, true);
      return;
    case HIL_COMMAND_REBOOT:
      hilSetOutputsUnlocked(hilOutputGate, false, millis());
      updateMotors();
      noTone(BUZZER_PIN);
      sendHilAck(command.sequence, true);
      Serial.flush();
      delay(50);
      ESP.restart();
      return;
    default:
      strcpy(hilLastError, "unsupported");
      sendHilAck(command.sequence, false, "unsupported");
      return;
  }
}

void pollHilSerial() {
  static char line[HIL_MAX_LINE_LENGTH] = {};
  static size_t length = 0;
  static bool discarding = false;
  for (int budget=192; budget && Serial.available() > 0; --budget) {
    const char value = static_cast<char>(Serial.read());
    if (value == '\r') continue;
    if (value == '\n') {
      if (discarding) {
        discarding = false;
        length = 0;
        sendHilAck(hilOverflowSequence(line), false, "line_too_long");
        continue;
      }
      if (length == 0) { sendHilAck(0, false, "empty"); continue; }
      line[length] = '\0';
      HilCommand command = {};
      const HilParseResult result = hilParseCommand(line, command);
      length = 0;
      if (result == HIL_PARSE_OK) handleHilCommand(command);
      else {
        hilLastSequence = command.sequence;
        strncpy(hilLastError, hilParseError(result), sizeof(hilLastError) - 1);
        hilLastError[sizeof(hilLastError) - 1] = '\0';
        sendHilAck(command.sequence, false, hilParseError(result));
      }
      continue;
    }
    if (discarding) continue;
    if (length + 1 >= sizeof(line)) {
      discarding = true;
      continue;
    }
    line[length++] = value;
  }
  if (hilApplyOutputWatchdog(hilOutputGate, millis(), HIL_OUTPUT_WATCHDOG_MS)) {
    updateMotors();
    noTone(BUZZER_PIN);
  }
}
#endif


// ========== 主程序 ==========
struct VescSample {
  bool valid;
  uint16_t voltage;
  int16_t speed;
};
QueueHandle_t vescSamples = nullptr;

void vescWorker(void *) {
  for (;;) {
    delay(1000);
    VescSample sample = {};
    sample.valid = VESC.getVescValues();
    if (sample.valid) {
      sample.voltage = VESC.data.inpVoltage * 100;
      sample.speed = VESC.data.rpm * 0.00207;
    }
    xQueueOverwrite(vescSamples, &sample);
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("\n=================================");
  Serial.println("ESP-NOW 接收器(固定MAC版)");
  Serial.println("=================================");

  setupPins();
  ledcWrite(SERVO_CHANNEL, NEUTRAL);
  pwmQueue = xQueueCreate(1, sizeof(PwmRequest));
  if (pwmQueue && xTaskCreate(pwmWorker, "servo", 3072, nullptr, 5, nullptr) != pdPASS) {
    vQueueDelete(pwmQueue);
    pwmQueue = nullptr;
  }
#ifdef FAN_CONTROLLER_HIL
  // Serial injection is isolated from controllers operating nearby.
  WiFi.mode(WIFI_STA);
#else
  setupESPNOW();
#endif
  renewSession(false);
  renewSession(true);
  setupTimer();

  beep(BEEP_FREQ_STARTUP, 100);
  delay(200);
  beep(BEEP_FREQ_STARTUP, 100);

  Serial.println("系统就绪");
  Serial.print("本机MAC: ");
  Serial.println(WiFi.macAddress());
  Serial.print("绑定发射器: ");
  for (int i = 0; i < 6; i++) {
    Serial.printf("%02X", transmitterMac[i]);
    if (i < 5) Serial.print(":");
  }
  Serial.println();
  Serial1.begin(115200, SERIAL_8N1, 7, 6);
  VESC.setSerialPort(&Serial1);
  vescSamples = xQueueCreate(1, sizeof(VescSample));
  if (vescSamples && xTaskCreate(vescWorker, "vesc", 4096, nullptr, 1, nullptr) != pdPASS) {
    vQueueDelete(vescSamples);
    vescSamples = nullptr;
  }
}

void loop() {
#ifdef FAN_CONTROLLER_HIL
  pollHilSerial();
#else
  updateDiagnosticSerial();
#endif
  checkFailsafe();
  drainRadio();
  updateLinkAlert();
  updateConnectionBeep();
  updateMotors();

  // 按钮2控制蜂鸣器（按下响，松开停）
  if (updateRemoteHorn()) {
#ifdef FAN_CONTROLLER_HIL
    hilOutputGate.expectedBuzzer = true;
    if (hilActualBuzzer(hilOutputGate)) tone(BUZZER_PIN, BEEP_FREQ_REMOTE_HORN);
    else noTone(BUZZER_PIN);
#else
    tone(BUZZER_PIN, BEEP_FREQ_REMOTE_HORN);  // 持续响，由超时保护停止
#endif
  } else if (millis() < buzzerHoldUntil || (failsafeActive && millis() < failsafeBeepUntil)) {
    // 定时提示音由 tone(..., duration) 自动停止，这里避免被按钮逻辑立即打断。
  } else {
#ifdef FAN_CONTROLLER_HIL
    hilOutputGate.expectedBuzzer = false;
#endif
    noTone(BUZZER_PIN);  // 停止
  }

  if (sendTelemetryFlag) {
    portENTER_CRITICAL(&timerMux);
    sendTelemetryFlag = false;
    portEXIT_CRITICAL(&timerMux);
    sendTelemetry();
  }

  // LED状态指示
  if (failsafeActive) {
    static uint32_t last = 0;
    if (millis() - last > 100) {
      last = millis();
      digitalWrite(LED_STATUS, !digitalRead(LED_STATUS));
    }
  } else if (!connected) {
    static uint32_t last = 0;
    if (millis() - last > 500) {
      last = millis();
      digitalWrite(LED_STATUS, !digitalRead(LED_STATUS));
    }
  }

  VescSample sample;
  if (vescSamples && xQueueReceive(vescSamples, &sample, 0)) {
#ifdef FAN_CONTROLLER_HIL
    if (hilVescMode == HIL_VESC_PHYSICAL)
#endif
    {
      vescTelemetryValid = sample.valid;
      batteryVoltageX100 = sample.voltage;
      speed = sample.speed;
    }
  }
  delay(1);
}
