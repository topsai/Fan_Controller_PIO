// Run the real serial parser and receiver loop. Only board APIs and time are stubbed.
#include <cassert>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <chrono>
#include <iostream>
#include <cstdint>
#include <cstdarg>
using namespace std;
#define FAN_CONTROLLER_HIL
#define IRAM_ATTR
#define portMUX_INITIALIZER_UNLOCKED 0
#define OUTPUT 1
#define LOW 0
#define WIFI_STA 0
#define WIFI_POWER_19_5dBm 0
#define WIFI_SECOND_CHAN_NONE 0
#define ESP_OK 0
#define pdPASS 1
#define SERIAL_8N1 0
using String = string;
using hw_timer_t = int;
using portMUX_TYPE = int;
using QueueHandle_t = void*;
using esp_now_send_status_t = int;
struct esp_now_peer_info_t { uint8_t peer_addr[6], channel; };
bool capture;
struct Port {
  string input;
  int available() { return input.size(); }
  char read() { char c=input[0]; input.erase(0,1); return c; }
  template<class... T> void begin(T...) {}
  void flush() { fflush(stdout); }
  void print(const char *s) { if (s[0]=='{') fputs(s,stdout); }
  void println(const char *s) { if (capture && s[0]=='}') puts(s); }
  void println() {}
  void printf(const char *fmt, ...) {
    if (!capture) return;
    if (*fmt!='{' && *fmt!='"' && *fmt!=',') return;
    va_list a;
    va_start(a,fmt);
    vprintf(fmt,a);
    va_end(a);
  }
} Serial, Serial1;
struct VescUart {
  struct { float inpVoltage, rpm; } data;
  void setSerialPort(Port*) {}
  bool getVescValues() { return false; }
};
struct Board {
  void mode(int) {}
  void setSleep(bool) {}
  void setTxPower(int) {}
  void channel(int) {}
  const char *macAddress() {return "";}
  void restart() {}
} WiFi, ESP;
uint32_t offsetMs;
uint32_t millis() {
  if (offsetMs) return offsetMs;
  return chrono::duration_cast<chrono::milliseconds>(
    chrono::steady_clock::now().time_since_epoch()).count();
}
void esp_fill_random(void *p, size_t n) { static uint64_t seed; ++seed; memcpy(p,&seed,n); }
#define STUB(name) template<class... T> int name(T...) { return 0; }
STUB(tone) STUB(noTone) STUB(delay) STUB(digitalWrite) STUB(digitalRead)
STUB(pinMode) STUB(ledcWrite) STUB(ledcAttachPin) STUB(ledcSetup)
STUB(portENTER_CRITICAL_ISR) STUB(portEXIT_CRITICAL_ISR)
STUB(portENTER_CRITICAL) STUB(portEXIT_CRITICAL)
STUB(timerAlarmWrite) STUB(timerAlarmEnable) STUB(timerAttachInterrupt)
STUB(esp_now_send) STUB(esp_now_register_recv_cb) STUB(esp_now_register_send_cb)
STUB(esp_now_init) STUB(esp_wifi_set_channel) STUB(esp_now_add_peer) STUB(esp_now_del_peer)
STUB(configureRadioPeer) STUB(radioSign) STUB(radioVerify)
STUB(xQueueReceive) STUB(xQueueSend) STUB(xQueueOverwrite) STUB(vQueueDelete)
STUB(pdMS_TO_TICKS) STUB(xTaskCreate)
QueueHandle_t xQueueCreate(int,int) { return nullptr; }
hw_timer_t *timerBegin(int,int,bool) {return nullptr;}
#include "../../src/receiver/main.cpp"

#include "tx_safety.h"

void driveCycle(bool s3) {
  resetHilReceiverState();
  TxSafety tx;
  uint32_t seq = 0;
  auto step = [&](int raw, bool sample=true) {
    offsetMs += 25;
    const bool standby = !controllerSource.hasActiveController;
    assert(tx.status(millis(), peers[s3].session, ++seq, standby, failsafeActive,
                     sourceOutputLocked, lastControlSequence));
    if (sample) tx.sample(millis(), millis(), raw, 3, 0, false);
    const auto v = tx.view(millis());
    ControlPacket p = {};
    p.head = CONTROL_PACKET_HEAD;
    p.type = CONTROL_PACKET_TYPE;
    p.version = CONTROL_PROTOCOL_VERSION;
    p.session = v.session;
    p.sequence = seq;
    p.throttle = v.throttle;
    p.flags = v.locked ? STATUS_FLAG_OUTPUT_LOCKED : 0;
    p.speedLevel = v.speed;
    auto data = reinterpret_cast<const uint8_t *>(&p);
    p.crc = protocolCrc8(data, offsetof(ControlPacket, crc));
    if (!p.flags && !p.throttle) tx.sentNeutral(millis(),seq);
    assert(processControlFrame(s3 ? s3TransmitterMac : transmitterMac, data, sizeof(p), millis()) == RECEIVER_FRAME_OK);
  };
  for(int i=0;i<5;i++) step(0);
  for(int i=0;i<125;i++) step(-1000);
  for(int i=0;i<10;i++) step(0);
  for(int i=0;i<20;i++) step(900);
  assert(gate.armed && throttle > 0 && hilOutputGate.expectedPwm > NEUTRAL);
  HilCommand unlock = {};
  unlock.type = HIL_COMMAND_OUTPUTS_UNLOCK;
  handleHilCommand(unlock);
  assert(!hilOutputGate.unlocked);
  for(int i=0;i<4;i++) step(900,false);
  assert(!gate.armed && throttle == 0 && hilOutputGate.expectedPwm == NEUTRAL);
  const auto session = peers[s3].session;
  offsetMs += CONTROL_TIMEOUT_MS;
  checkFailsafe();
  assert(peers[s3].session != session && failsafeActive);
  for(int i=0;i<20;i++) step(900);
  assert(!gate.armed && throttle == 0);
}

int main() {
  setup();
  assert(SERVO_CHANNEL / 2 != 0); // Arduino tone channel 0 uses timer 0.
  pwmQueue = &offsetMs;
  offsetMs = 10000;
  driveCycle(false);
  driveCycle(true);
  resetHilReceiverState();
  HilCommand command = {};
  command.type = HIL_COMMAND_OUTPUTS_UNLOCK;
  handleHilCommand(command);
  assert(hilOutputGate.unlocked);
  offsetMs += HIL_OUTPUT_WATCHDOG_MS;
  command.type = HIL_COMMAND_PING;
  handleHilCommand(command);
  assert(!hilOutputGate.unlocked);
  offsetMs = 0;
  resetHilReceiverState();
  capture = true;
  puts("READY");
  fflush(stdout);
  string line;
  while (getline(cin,line)) {
    Serial.input = line + "\n";
    do { loop(); } while (Serial.available());
    Serial.flush();
  }
}
