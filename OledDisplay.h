#pragma once
// OledDisplay.h - SH1106 1.3in status screen interface (Oled_1_3).
// The concrete U8g2 driver lives only in Oled_1_3.cpp.
// Property of GENUM SOLUTIONS PVT. LTD.
// SH1106 1.3in OLED driver interface. The concrete U8g2 driver is only
// needed by Oled_1_3.cpp; keeping <U8g2lib.h> out of this header stops every
// ModeManager/WebServerComm TU from parsing the whole U8g2 font tables.
#include <Arduino.h>
#include <cstdint>
#include <stddef.h>

class U8G2_SH1106_128X64_NONAME_1_HW_I2C;

class OledDisplay {
public:
  virtual bool begin() = 0;
  virtual void draw(const char* status, int speed, bool connected, const char* mode, const char* extraInfo = nullptr) = 0;

  virtual void setModeContext(const char*  , bool  , bool  , bool  ) {}

  virtual void setLinkContext(const char*  , const char*  , bool  ) {}

  virtual void setTransportToggles(bool  , bool  ) {}

  virtual void tick() {}

  virtual void setExclusiveMode(bool  ) {}

  virtual void sleep() = 0;
  virtual void wake() = 0;
  virtual ~OledDisplay() = default;
};

class Oled_1_3 : public OledDisplay {
public:
  Oled_1_3();
  ~Oled_1_3() override;

  bool begin() override;
  void draw(const char* status, int speed, bool connected, const char* mode, const char* extraInfo = nullptr) override;
  void setModeContext(const char* modeToken, bool isStub, bool isWip, bool hasDriveDashboard) override;
  void setLinkContext(const char* method, const char* type, bool connected) override;
  void setTransportToggles(bool wifiEnabled, bool btEnabled) override;
  void setExclusiveMode(bool exclusive) override;
  void tick() override;
  void sleep() override;
  void wake() override;

private:

  U8G2_SH1106_128X64_NONAME_1_HW_I2C* u8g2 = nullptr;

  static constexpr size_t STATUS_BUF_LEN = 48;
  static constexpr size_t MODE_BUF_LEN = 24;
  static constexpr size_t EXTRA_BUF_LEN = 64;
  static constexpr size_t TOKEN_BUF_LEN = 12;

  char statusBuf[STATUS_BUF_LEN];
  char modeBuf[MODE_BUF_LEN];
  char extraBuf[EXTRA_BUF_LEN];
  char modeTokenBuf[TOKEN_BUF_LEN];

  static constexpr size_t LINK_METHOD_LEN = 16;
  static constexpr size_t LINK_TYPE_LEN = 16;
  char linkMethodBuf[LINK_METHOD_LEN] = "None";
  char linkTypeBuf[LINK_TYPE_LEN] = "--";
  bool linkConnected = false;
  bool linkDirty = false;
  bool modeIsStub = false;
  bool modeIsWip = false;

  uint32_t lastDrawMs = 0;
  uint32_t minDrawIntervalMs = 100;
  bool isSleeping = false;

  static constexpr uint32_t ROTATE_INTERVAL_MS = 1000;
  uint32_t lastRotateMs = 0;
  bool rotatePhase = false;

  bool wifiOn = true;
  bool btOn = true;

  bool exclusiveMode = false;

  int lastSpeed = 0;
  bool lastConnected = false;

  void safeCopy(char* dst, size_t dstLen, const char* src);
  // U8g2 handle stays opaque here; Oled_1_3.cpp owns the complete type.

  bool advanceRotationPhases(uint32_t nowMs);
  void redrawNow(int speed, bool connected);
};
