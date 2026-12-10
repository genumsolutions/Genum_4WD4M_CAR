#pragma once
// CommInterface.h - abstract command transport (comm_/auxComm_): the
// read/write/send/connected contract shared by BluetoothComm and
// WebServerComm. All commands are parsed in exactly one place:
// ModeManager::handleCommand() (single command path, T-1).
// Property of GENUM SOLUTIONS PVT. LTD.
#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

class CommInterface {
public:
  virtual bool begin() = 0;
  virtual size_t available() = 0;
  virtual int read() = 0;
  virtual size_t readBytes(char* buf, size_t len, unsigned long timeoutMs = 0) = 0;
  virtual int peek() = 0;
  virtual size_t write(const char* buf, size_t len) = 0;
  virtual bool send(const char* msg) = 0;
  virtual void flush() = 0;
  virtual bool connected() = 0;
  virtual ~CommInterface() = default;
};
