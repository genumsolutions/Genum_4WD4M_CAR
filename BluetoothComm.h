#pragma once
// BluetoothComm.h - Bluetooth SPP transport (pure transport; commands are
// parsed by ModeManager). restart() backs the BT hard-restart watchdog.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "CommInterface.h"
#include <BluetoothSerial.h>
#include <Arduino.h>

class BluetoothComm : public CommInterface {
public:
  BluetoothComm() = default;
  ~BluetoothComm() override = default;

  BluetoothComm(const BluetoothComm&) = delete;
  BluetoothComm& operator=(const BluetoothComm&) = delete;

  bool begin() override;

  // Deliberate transport switch: take BT down. begin() is idempotent, so a
  // later begin() brings it back.
  void stop();
  bool restart();

  // App deliberately dropped the link: mark the attachment dead now
  // instead of waiting out the liveness window.
  void markClientDropped();

  // Is SPP advertising? connected() is false with no client, so the .ino
  // loop uses this to retry a refused SerialBT.begin().
  bool isStarted() const { return started_; }
  size_t available() override;
  int read() override;
  size_t readBytes(char* buf, size_t len, unsigned long timeoutMs = 0) override;
  int peek() override;
  size_t write(const char* buf, size_t len) override;
  bool send(const char* msg) override;
  void flush() override;
  bool connected() override;

  unsigned long getLastActivityMs() const { return lastActivityMs; }

private:
  // Liveness = progress in either direction since attachment. Attached
  // with no byte for BT_SPP_STALL_MS counts as wedged (see Config.h).
  bool sppWedged() const;

  BluetoothSerial SerialBT;
  bool started_ = false;
  unsigned long lastActivityMs = 0;
  bool attached_ = false;
  bool txSinceAttach_ = false;
  unsigned long lastProgressMs_ = 0;
};
