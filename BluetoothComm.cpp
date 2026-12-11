// BluetoothComm.cpp - Bluetooth SPP transport implementation.
// Classic-only SPP bring-up; liveness is byte progress in either direction.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "BluetoothComm.h"
#include "Config.h"
#include "CrashLog.h"
#if ESP_ARDUINO_VERSION_MAJOR >= 4
#include "esp32-hal-bt.h"
#endif

// Classic-only SPP: btStartMode(BT_MODE_CLASSIC_BT) on core 4.x releases
// the BLE controller/host memory this SPP-only car never uses.
bool BluetoothComm::begin() {
  TRANSPORT_POWER_ENTER_CRITICAL();
  bool alreadyStarted = started_;
  TRANSPORT_POWER_EXIT_CRITICAL();

  if (alreadyStarted) return true;

  SerialBT.enableSSP(false, false);
#if ESP_ARDUINO_VERSION_MAJOR >= 4

  SerialBT.setPin("1234");
#else
  SerialBT.setPin("1234", 4);
#endif

  crashRtcMark("bt-begin");
#if ESP_ARDUINO_VERSION_MAJOR >= 4

  if (!btStarted() && !btStartMode(BT_MODE_CLASSIC_BT)) {
    Serial.println("[BT] WARN: classic-only start refused - continuing in the "
                   "core's BTDM mode (heap will be short)");
  }
  BTStatus status = SerialBT.begin(BT_SPP_NAME, false);
  bool success = static_cast<bool>(status);
#else
  bool success = SerialBT.begin(BT_SPP_NAME, false, true);
#endif

  TRANSPORT_POWER_ENTER_CRITICAL();
  started_ = success;
  if (started_) {
    lastActivityMs = millis();

    lastProgressMs_ = millis();
    txSinceAttach_ = false;
    attached_ = false;
  }
  TRANSPORT_POWER_EXIT_CRITICAL();

  if (started_) heapWaterfall(HEAPW_STAGE_BT);

#if ESP_ARDUINO_VERSION_MAJOR >= 4
  if (started_) {
    Serial.printf("[BT] controller mode=%s ble-mem-released=%d\n",
                  btGetMode() == BT_MODE_CLASSIC_BT ? "Classic BT" : "BTDM",
                  btMemReleased(BT_MODE_BLE) ? 1 : 0);
  }
#endif

  return started_;
}

void BluetoothComm::stop() {
  TRANSPORT_POWER_ENTER_CRITICAL();
  if (!started_) {
    TRANSPORT_POWER_EXIT_CRITICAL();
    return;
  }
  started_ = false;
  TRANSPORT_POWER_EXIT_CRITICAL();

  SerialBT.end();

  Serial.println("[BT] stopped");
}

bool BluetoothComm::restart() {
  static unsigned long lastRestartMs = 0;
  unsigned long now = millis();
  if (now - lastRestartMs < 60000) {
    FW_LOG_VERBOSE("[BT] Restart throttled (last restart < 60s ago)\n");
    return false;
  }
  lastRestartMs = now;
  FW_LOG_VERBOSE("[BT] restart requested\n");

  TRANSPORT_POWER_ENTER_CRITICAL();
  bool wasStarted = started_;
  started_ = false;
  TRANSPORT_POWER_EXIT_CRITICAL();

  if (wasStarted) {
    SerialBT.end();
  }

  delay(80);

  if (!begin()) {

    Serial.println("[BT] WARN: BT re-init failed - continuing without BT "
                    "(car stays reachable; no reboot)");
    return false;
  }
  lastActivityMs = millis();

  lastProgressMs_ = millis();
  txSinceAttach_ = false;
  attached_ = false;
  return true;
}

size_t BluetoothComm::available() {
  return SerialBT.available();
}

int BluetoothComm::read() {
  crashRtcMark("bt-read");
  int c = SerialBT.read();
  if (c >= 0) {
    lastActivityMs = millis();

    lastProgressMs_ = millis();
  }
  return c;
}

size_t BluetoothComm::readBytes(char* buf, size_t len, unsigned long timeoutMs) {
  if (!buf || len == 0) return 0;
  crashRtcMark("bt-read");
  size_t n = SerialBT.readBytes(buf, len);
  if (n > 0) {
    lastActivityMs = millis();
    lastProgressMs_ = millis();
    buf[(n < len) ? n : len - 1] = '\0';
  }
  return n;
}

int BluetoothComm::peek() {
  return SerialBT.peek();
}

size_t BluetoothComm::write(const char* buf, size_t len) {
  // No SPP client: do not enqueue. The core's TX task blocks on SPP_CONNECTED
  // with the first queued packet, so every write while nobody is attached
  // fills the 32-slot TX ring (up to ~22 kB of malloc'd STATE frames) and
  // starves the heap until another task's lazy mutex allocation aborts.
  if (!SerialBT.hasClient()) return 0;
  crashRtcMark("bt-write");
  size_t n = SerialBT.write((const uint8_t*)buf, len);
  if (n > 0) {
    lastActivityMs = millis();

    lastProgressMs_ = millis();
    txSinceAttach_ = true;
  }
  return n;
}

bool BluetoothComm::send(const char* msg) {
  if (!msg) return false;
  return write(msg, strlen(msg)) > 0;
}

void BluetoothComm::flush() {
  SerialBT.flush();
}

// Attached socket with no byte either way for BT_SPP_STALL_MS = dead link
// (hasClient() alone lies after the phone goes away).
bool BluetoothComm::sppWedged() const {
  return attached_ &&
         (static_cast<unsigned long>(millis() - lastProgressMs_) > BT_SPP_STALL_MS);
}

bool BluetoothComm::connected() {

  if (!started_ || !SerialBT.hasClient()) {

    attached_ = false;
    txSinceAttach_ = false;
    return false;
  }
  if (!attached_) {

    attached_ = true;
    lastProgressMs_ = millis();
  }
  return !sppWedged();
}

void BluetoothComm::markClientDropped() {
  TRANSPORT_POWER_ENTER_CRITICAL();
  attached_ = false;
  txSinceAttach_ = false;
  lastProgressMs_ = millis();
  TRANSPORT_POWER_EXIT_CRITICAL();
  Serial.println("[LINK] Bluetooth app disconnect acknowledged");
}
