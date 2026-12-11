// Oled_1_3.cpp - SH1106 1.3in UI: boot splash, live dashboard, stub frames.
// Page-buffer U8g2 mode (128B page) keeps heap low.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "OledDisplay.h"
#include "CrashLog.h"
#include "Config.h"
#include <U8g2lib.h>
#include <string.h>
#include <stdlib.h>

Oled_1_3::Oled_1_3() {
  statusBuf[0] = '\0';
  modeBuf[0] = '\0';
  extraBuf[0] = '\0';
  modeTokenBuf[0] = '\0';
  modeIsStub = false;
}

Oled_1_3::~Oled_1_3() {
  if (u8g2) {
    delete u8g2;
    u8g2 = nullptr;
  }
}

// Construct the U8g2 object lazily here (complete type lives only in this
// TU) so U8g2lib stays out of OledDisplay.h and every including header.
bool Oled_1_3::begin() {
  if (u8g2) return true;

  u8g2 = new U8G2_SH1106_128X64_NONAME_1_HW_I2C(U8G2_R0,   U8X8_PIN_NONE);
  if (!u8g2) return false;
  u8g2->begin();
  u8g2->enableUTF8Print();

  const int SCREEN_W = 128;
  const int SCREEN_H = 64;
  u8g2->firstPage();
  do {
  u8g2->setDrawColor(1);

  u8g2->setFont(u8g2_font_7x13B_tr);
  int w = u8g2->getDisplayWidth();
  const char* l1 = FW_NAME;
  const char* l3 = FW_VENDOR;
  u8g2->drawStr((w - u8g2->getStrWidth(l1)) / 2, 24, l1);
  u8g2->setFont(u8g2_font_6x10_tf);
  char verBuf[40];
  snprintf(verBuf, sizeof(verBuf), "v%s", FW_VERSION);
  u8g2->drawStr((w - u8g2->getStrWidth(verBuf)) / 2, 40, verBuf);
  u8g2->setFont(u8g2_font_5x7_tr);
  u8g2->drawStr((w - u8g2->getStrWidth(l3)) / 2, 56, l3);
  } while (u8g2->nextPage());
  delay(1400);

  u8g2->firstPage();
  do {
  u8g2->drawFrame(0, 0, SCREEN_W, SCREEN_H);
  } while (u8g2->nextPage());
  lastDrawMs = millis();
  isSleeping = false;
  return true;
}

// Bounded copy used by every text setter; never truncates silently to junk.
void Oled_1_3::safeCopy(char* dst, size_t dstLen, const char* src) {
  if (!dst || dstLen == 0) return;
  if (!src) { dst[0] = '\0'; return; }
  strncpy(dst, src, dstLen - 1);
  dst[dstLen - 1] = '\0';
}

void Oled_1_3::setModeContext(const char* modeToken, bool isStub, bool isWip, bool  ) {
  safeCopy(modeTokenBuf, TOKEN_BUF_LEN, modeToken);
  modeIsStub = isStub;
  modeIsWip = isWip;
}

void Oled_1_3::setLinkContext(const char* method, const char* type, bool connected) {
  safeCopy(linkMethodBuf, LINK_METHOD_LEN, method ? method : "None");
  safeCopy(linkTypeBuf, LINK_TYPE_LEN, type ? type : "--");
  linkConnected = connected;
  linkDirty = true;
}

void Oled_1_3::setTransportToggles(bool wifiEnabled, bool btEnabled) {
  if (wifiEnabled == wifiOn && btEnabled == btOn) return;
  wifiOn = wifiEnabled;
  btOn = btEnabled;
  linkDirty = true;
}

void Oled_1_3::setExclusiveMode(bool exclusive) {
  if (exclusiveMode == exclusive) return;
  exclusiveMode = exclusive;
  linkDirty = true;
}

bool Oled_1_3::advanceRotationPhases(uint32_t nowMs) {
  // One transport on: its frame is the only one, so no flipping.
  if (!wifiOn && !btOn) {
    rotatePhase = false;
    return false;
  }
  if (!btOn) {
    if (!rotatePhase) {
      rotatePhase = true;
      return true;
    }
    return false;
  }
  if (!wifiOn) {
    if (rotatePhase) {
      rotatePhase = false;
      return true;
    }
    return false;
  }

  // A live app link OWNS the last two rows: while Bluetooth is connected the
  // WiFi frame must not flip in (and vice versa). This is the "stop the other
  // one blinking when connected to one" rule.
  if (linkConnected) {
    const bool both = (strcmp(linkMethodBuf, "Parallel") == 0);
    const bool wantWifi = both ? true : (strcmp(linkMethodBuf, "WiFi") == 0);
    lastRotateMs = nowMs;  // restart the interval when the link ends
    if (rotatePhase != wantWifi) {
      rotatePhase = wantWifi;
      return true;
    }
    return false;
  }

  // Idle: alternate Bluetooth and WiFi frames once a second.
  if (lastRotateMs == 0) {
    lastRotateMs = nowMs;
    return false;
  }
  if (nowMs - lastRotateMs < ROTATE_INTERVAL_MS) return false;
  lastRotateMs = nowMs;
  rotatePhase = !rotatePhase;
  return true;
}

void Oled_1_3::tick() {
  if (!u8g2 || isSleeping) return;
  if (advanceRotationPhases(millis())) {
    redrawNow(lastSpeed, lastConnected);
  }
}

void Oled_1_3::redrawNow(int speed, bool connected) {
  if (!u8g2) return;

  uint32_t nowMs = millis();

  const int SCREEN_W = 128;
  const int SCREEN_H = 64;
  const int TOP_MARGIN = 2;
  const int BOTTOM_MARGIN = 2;
  const int LEFT_MARGIN = 4;
  const int RIGHT_MARGIN = 4;

  u8g2->firstPage();
  do {
  u8g2->setDrawColor(1);
  u8g2->drawFrame(0, 0, SCREEN_W, SCREEN_H);

  const uint8_t* fontH1 = u8g2_font_6x13B_tr;
  const uint8_t* fontH2 = u8g2_font_6x10_tr;
  const uint8_t* fontBody = u8g2_font_5x8_tr;

  u8g2->setFont(fontH1);
  int h1H = u8g2->getMaxCharHeight();
  u8g2->setFont(fontH2);
  int h2H = u8g2->getMaxCharHeight();
  u8g2->setFont(fontBody);
  int bodyH = u8g2->getMaxCharHeight();

  const int usableTop = TOP_MARGIN;
  const int usableBottom = SCREEN_H - BOTTOM_MARGIN;
  const int usableW = SCREEN_W - LEFT_MARGIN - RIGHT_MARGIN;

  int h1Baseline = usableTop + h1H;
  int h2Baseline = h1Baseline + h2H;

  int bodyTop = h2Baseline + 1;
  int bodyBottom = usableBottom - 1;
  int bodyHeight = bodyBottom - bodyTop + 1;

  const int bodyLines = 4;
  int totalTextHeight = bodyLines * bodyH;
  int spare = bodyHeight - totalTextHeight;
  if (spare < 0) spare = 0;
  int gapBetween = spare / (bodyLines - 1);
  int topInset = spare - gapBetween * (bodyLines - 1);

  int lineTop[bodyLines];
  int lineBaseline[bodyLines];
  int curY = bodyTop + topInset;
  for (int i = 0; i < bodyLines; ++i) {
    lineTop[i] = curY;
    lineBaseline[i] = lineTop[i] + bodyH;
    curY += bodyH + gapBetween;
  }

  u8g2->setFont(fontH1);
  const char* h1 = FW_NAME;
  int h1W = u8g2->getStrWidth(h1);
  if (h1W > usableW) {
    u8g2->setFont(fontBody);
    h1W = u8g2->getStrWidth(h1);
  }
  int h1X = (SCREEN_W - h1W) / 2;
  if (h1X < 1) h1X = 1;
  u8g2->drawStr(h1X, h1Baseline, h1);
  u8g2->drawHLine(LEFT_MARGIN, h1Baseline + 2, usableW);

  char heading2[64];
  snprintf(heading2, sizeof(heading2), "Mode : %s",
           (modeBuf && modeBuf[0]) ? modeBuf : "");
  u8g2->setFont(fontH2);
  int h2W = u8g2->getStrWidth(heading2);
  if (h2W > usableW) {
    u8g2->setFont(u8g2_font_5x8_tr);
    h2W = u8g2->getStrWidth(heading2);
  }
  int h2X = (SCREEN_W - h2W) / 2;
  if (h2X < 1) h2X = 1;
  u8g2->drawStr(h2X, h2Baseline, heading2);
  u8g2->drawHLine(LEFT_MARGIN, h2Baseline + 2, usableW);

  if (modeIsStub || modeIsWip) {
    const char* placeholder = modeIsWip ? "WORK IN PROGRESS" : "COMING SOON";
    u8g2->setFont(u8g2_font_9x18B_tr);
    int pW = u8g2->getStrWidth(placeholder);
    int pHeight = u8g2->getMaxCharHeight();
    int pY = bodyTop + (bodyHeight / 2) + (pHeight / 2);
    if (pW <= usableW && (pY + 1) <= usableBottom) {
      int pX = (SCREEN_W - pW) / 2;
      u8g2->drawStr(pX, pY, placeholder);
    } else {
      u8g2->setFont(u8g2_font_6x13B_tr);
      pW = u8g2->getStrWidth(placeholder);
      pHeight = u8g2->getMaxCharHeight();
      pY = bodyTop + (bodyHeight / 2) + (pHeight / 2);
      if (pW > usableW || pY > usableBottom) {
        u8g2->setFont(u8g2_font_5x8_tr);
        pW = u8g2->getStrWidth(placeholder);
        pHeight = u8g2->getMaxCharHeight();
        pY = bodyTop + (bodyHeight / 2) + (pHeight / 2);
      }
      int pX = (SCREEN_W - pW) / 2;
      u8g2->drawStr(pX, pY, placeholder);
    }
  } else {

  int leftX = LEFT_MARGIN;
  u8g2->setFont(fontBody);

  if (statusBuf[0] == '\0' || strcmp(statusBuf, "Idle") == 0)
    safeCopy(statusBuf, STATUS_BUF_LEN, " !!! Ready !!! ");
  char line[80];
  snprintf(line, sizeof(line), "Status : %s", statusBuf);
  u8g2->drawStr(leftX, lineBaseline[0], line);

  snprintf(line, sizeof(line), "Speed : %d", speed);
  u8g2->drawStr(leftX, lineBaseline[1], line);

  if (linkConnected) {
    const int maxBars = 4, barW = 4, spacing = 2;
    const int rightMargin = SCREEN_W - RIGHT_MARGIN;
    for (int i = 0; i < maxBars; ++i) {
      int barH = (i + 1) * 3;
      int x = rightMargin - (maxBars - i) * (barW + spacing);
      int y = lineBaseline[1] - barH;
      u8g2->drawFrame(x, y, barW, barH);
      u8g2->drawBox(x, y, barW, barH);
    }
  }

  char netBuf[33] = "";
  char ipBuf[32] = "";
  bool isApFallback = (strncmp(extraBuf, "AP:", 3) == 0);

  if (isApFallback) {
    const char* apName = extraBuf + 3;
    const char* comma = strchr(extraBuf, ',');
    if (comma) {
      size_t nlen = static_cast<size_t>(comma - extraBuf - 3);
      if (nlen >= sizeof(netBuf)) nlen = sizeof(netBuf) - 1;
      strncpy(netBuf, extraBuf + 3, nlen);
      netBuf[nlen] = '\0';
      safeCopy(ipBuf, sizeof(ipBuf), comma + 1);
    } else {
      safeCopy(netBuf, sizeof(netBuf), extraBuf + 3);
    }
  } else if (extraBuf[0] != '\0') {
    const char* f2 = strchr(extraBuf, ',');
    const char* f3 = f2 ? strchr(f2 + 1, ',') : nullptr;
    const char* f4 = f3 ? strchr(f3 + 1, ',') : nullptr;
    if (f4) {
      size_t iplen = static_cast<size_t>(f4 - (f3 + 1));
      if (iplen >= sizeof(ipBuf)) iplen = sizeof(ipBuf) - 1;
      strncpy(ipBuf, f3 + 1, iplen);
      ipBuf[iplen] = '\0';
      safeCopy(netBuf, sizeof(netBuf), f4 + 1);
    }
  }

  { char* nPipe = strchr(netBuf, '|'); if (nPipe) *nPipe = '\0'; }
  { char* iPipe = strchr(ipBuf, '|');  if (iPipe) *iPipe = '\0'; }

  advanceRotationPhases(nowMs);

  char line3[40] = "";
  char line4[40] = "";
  const char* ssidText = (netBuf[0] != '\0') ? netBuf : WIFI_AP_NAME;
  const char* ipText = (ipBuf[0] != '\0') ? ipBuf : WIFI_AP_IP;

  const bool linkBt = (strcmp(linkMethodBuf, "Bluetooth") == 0);
  const bool linkWifi = (strcmp(linkMethodBuf, "WiFi") == 0);
  const bool linkBoth = (strcmp(linkMethodBuf, "Parallel") == 0);

  if (linkConnected && (linkBt || linkWifi || linkBoth)) {
    if (linkBt) {
      snprintf(line3, sizeof(line3), "Bluetooth : %s", BT_SPP_NAME);
      snprintf(line4, sizeof(line4), "Type : SPP");
    } else if (linkWifi) {
      snprintf(line3, sizeof(line3), "WiFi : %s", ssidText);
      snprintf(line4, sizeof(line4), "IP : %s", ipText);
    } else {

      snprintf(line3, sizeof(line3), "BT + WiFi connected");
      snprintf(line4, sizeof(line4), "IP : %s", ipText);
    }

    u8g2->setFont(fontBody);
    const int linkTextWide = usableW;
    for (int i = 0; i < 2; ++i) {
      char* row = (i == 0) ? line3 : line4;
      while (u8g2->getStrWidth(row) > linkTextWide && strlen(row) > 5) {
        row[strlen(row) - 1] = '\0';
      }
    }
    u8g2->drawStr(leftX, lineBaseline[2], line3);
    u8g2->drawStr(leftX, lineBaseline[3], line4);
  } else {
    // Idle / STA-only: alternate the two transport frames. The connected
    // transport (if any) is held above, so the other one never blinks in.
    const bool showWifi = (wifiOn && btOn) ? rotatePhase : wifiOn;
    if (showWifi) {
      snprintf(line3, sizeof(line3), "WiFi : %s", ssidText);
      snprintf(line4, sizeof(line4), "IP : %s", ipText);
    } else {
      snprintf(line3, sizeof(line3), "Bluetooth : %s", BT_SPP_NAME);
      snprintf(line4, sizeof(line4), "Type : SPP");
    }

    u8g2->setFont(fontBody);
    const int linkTextWide = usableW;
    for (int i = 0; i < 2; ++i) {
      char* row = (i == 0) ? line3 : line4;
      while (u8g2->getStrWidth(row) > linkTextWide && strlen(row) > 5) {
        row[strlen(row) - 1] = '\0';
      }
    }
    u8g2->drawStr(leftX, lineBaseline[2], line3);
    u8g2->drawStr(leftX, lineBaseline[3], line4);
  }
  }
  } while (u8g2->nextPage());
}

void Oled_1_3::draw(const char* status, int speed, bool connected, const char* mode, const char* extraInfo) {
  crashRtcMark("oled");
  if (!u8g2 || isSleeping) return;

  const bool modeChanged = (mode && mode[0] && strcmp(modeBuf, mode) != 0);
  const bool contentChanged =
      (status && strcmp(statusBuf, status) != 0) ||
      modeChanged ||
      (extraInfo && strcmp(extraBuf, extraInfo) != 0) ||
      linkDirty;

  safeCopy(statusBuf, STATUS_BUF_LEN, status ? status : "");
  if (mode) safeCopy(modeBuf, MODE_BUF_LEN, mode);
  safeCopy(extraBuf, EXTRA_BUF_LEN, extraInfo ? extraInfo : "");

  lastSpeed = speed;
  lastConnected = connected;

  if (!contentChanged && (millis() - lastDrawMs) < minDrawIntervalMs) {
    return;
  }
  lastDrawMs = millis();
  linkDirty = false;
  redrawNow(speed, connected);
}

void Oled_1_3::sleep() {
  if (!u8g2 || isSleeping) return;
  u8g2->setPowerSave(1);
  isSleeping = true;
}

void Oled_1_3::wake() {
  if (!u8g2 || !isSleeping) return;
  u8g2->setPowerSave(0);
  uint32_t start = millis();
  while (millis() - start < 10) yield();
  isSleeping = false;
  redrawNow(0, false);
}
