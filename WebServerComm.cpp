// WebServerComm.cpp - web/WS server transport implementation.
// Owns AP/STA bring-up, router registry, scan, status JSON, WIFICFG.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "WebServerComm.h"
#include "WebPage.h"
#include "CrashLog.h"
#include "Config.h"
#include "ModeManager.h"
#include <WiFi.h>
#include <esp_task_wdt.h>

// Page-send budget must sit strictly below the loop watchdog (see Config.h
// guards in WebServerComm.h): a budget at/above the watchdog is a reset.
static_assert(HTTP_BODY_BUDGET_MS < LOOP_TASK_WDT_TIMEOUT_MS,
              "F-77: the page-send budget must be below the watchdog timeout, or a "
              "slow client resets the car instead of getting a truncated page");
static_assert(LOOP_TASK_WDT_TIMEOUT_MS - HTTP_BODY_BUDGET_MS >= 1000ul,
              "F-77: leave at least 1s between the page-send budget and the watchdog, "
              "or the parser and the rest of loop() have no room");
#include <ESPmDNS.h>

WebServerComm* WebServerComm::instanceForWs = nullptr;

// Set by the AP event handler, so the arbitration loop can learn "a phone is
// on the hotspot" without calling into the Wi-Fi driver while the heap is too
// low for that call to survive (see WIFI_API_HEAP_FLOOR_BYTES).
static volatile bool g_apStationSeen = false;

void WebServerComm::boardIdHex(char* out, size_t outLen) {
  if (!out || outLen == 0) return;
  uint64_t mac = ESP.getEfuseMac();

  snprintf(out, outLen, "%06X", static_cast<unsigned int>(mac & 0xFFFFFF));
}

WebServerComm::WebServerComm()
  : cmdHead(0), cmdTail(0), cmdCount(0), readPos(0),
  connectingPending_(false), pendingRejoin_(false), retryBeginPending_(false), rejoinFromRouter_(false), connectStartMs_(0), lastWifiRetryMs_(0),
  staRetryCount_(0), staGiveUpLogged_(false), lastApRetryMs_(0),
  mdnsRunning_(false), rejoinStep_(REJOIN_STEP_IDLE), modeWaitStartMs_(0), modeDropAttempts_(0), staConnectedAtMs_(0), staTimeoutMs_(WIFI_STA_TIMEOUT_MS), staRetryCap_(STA_MAX_RETRIES),
  scanPending_(false), scanBusy_(false), scanStartMs_(0), scanWaitMs_(0), scanCount_(0),
    serverRunning(false), startedAsAP(false), apRunning_(false), apTxPowerLow_(false),
    modeManager(nullptr), pendingModeAtMs(0)
{
  for (size_t i = 0; i < CMD_QUEUE_LEN; ++i) cmdQueue[i][0] = '\0';
  pendingModeBuf[0] = '\0';
  hasStoredWifi_ = false;

  bootJoinPending_ = true;
  bootJoinStartMs_ = 0;
  storedSsid_[0] = '\0';
  storedPass_[0] = '\0';

  epochSynced_ = false;
  epochBase_ = 0;
  epochSetMs_ = 0;
  configEpoch_ = 0;

  pageOff_ = false;

  savedRouterCount_ = 0;
  for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
    savedRouterSsid_[i][0] = '\0';
    savedRouterPass_[i][0] = '\0';
  }

}

bool WebServerComm::handleWifiConfigCommand(const char* cmd) {
  if (!cmd) return false;
  if (strncasecmp(cmd, "WIFICFG", 7) != 0) return false;

  char reply[96];
  const char* rest = cmd + 7;

  if (rest[0] == '?' || rest[0] == '\0') {

    snprintf(reply, sizeof(reply), "WIFICFG;SSID;%s", hasStoredWifi_ ? storedSsid_ : "");
  } else if (strncasecmp(rest, ";RESET", 6) == 0) {
    Preferences prefs;
    prefs.begin("botcfg", false);
    prefs.remove("wifi_ssid");
    prefs.remove("wifi_pass");

    prefs.remove("last_ok_ssid");
    prefs.remove("last_ok_pass");
    stampConfigWrite(prefs);
    prefs.end();
    lastGoodSsid_[0] = '\0';
    lastGoodPass_[0] = '\0';
    hasStoredWifi_ = false;
    storedSsid_[0] = '\0';
    storedPass_[0] = '\0';
    snprintf(reply, sizeof(reply), "WIFICFG;CLEARED");
  } else if (strncasecmp(rest, ";WIFI", 5) == 0 &&
             strncasecmp(rest, ";WIFI;PAGE", 10) != 0) {

    const char* arg = rest + 5;
    if (arg[0] == '\0' || (arg[0] == ';' && (arg[1] == '?' || arg[1] == '\0'))) {
      snprintf(reply, sizeof(reply), "WIFICFG;WIFI;%s", wifiEnabled_ ? "ON" : "OFF");
    } else if (strcasecmp(arg, ";ON") == 0 || strcasecmp(arg, ";OFF") == 0) {
      bool next = (strcasecmp(arg, ";ON") == 0);

      if (!next && !btEnabled_) {
        snprintf(reply, sizeof(reply), "WIFICFG;WIFI;%s", wifiEnabled_ ? "ON" : "OFF");
      } else {
        wifiEnabled_ = next;
        Preferences prefs;
        prefs.begin("botcfg", false);
        prefs.putBool("t_wifi", wifiEnabled_);
        stampConfigWrite(prefs);
        prefs.end();
        FW_LOG_VERBOSE("[WIFICFG] Wi-Fi transport %s\n", wifiEnabled_ ? "ON" : "OFF");
        snprintf(reply, sizeof(reply), "WIFICFG;WIFI;%s", wifiEnabled_ ? "ON" : "OFF");
      }
    } else {
      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Syntax");
    }
  } else if (strncasecmp(rest, ";BT", 3) == 0) {

    const char* arg = rest + 3;
    if (arg[0] == '\0' || (arg[0] == ';' && (arg[1] == '?' || arg[1] == '\0'))) {
      snprintf(reply, sizeof(reply), "WIFICFG;BT;%s", btEnabled_ ? "ON" : "OFF");
    } else if (strcasecmp(arg, ";ON") == 0 || strcasecmp(arg, ";OFF") == 0) {
      bool next = (strcasecmp(arg, ";ON") == 0);
      if (!next && !wifiEnabled_) {
        snprintf(reply, sizeof(reply), "WIFICFG;BT;%s", btEnabled_ ? "ON" : "OFF");
      } else {
        btEnabled_ = next;
        Preferences prefs;
        prefs.begin("botcfg", false);
        prefs.putBool("t_bt", btEnabled_);
        stampConfigWrite(prefs);
        prefs.end();
        FW_LOG_VERBOSE("[WIFICFG] Bluetooth transport %s\n", btEnabled_ ? "ON" : "OFF");
        snprintf(reply, sizeof(reply), "WIFICFG;BT;%s", btEnabled_ ? "ON" : "OFF");
      }
    } else {
      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Syntax");
    }
  } else if (strncasecmp(rest, ";AUTOJOIN", 9) == 0) {

    const char* arg = rest + 9;
    if (arg[0] == '\0' || (arg[0] == ';' && (arg[1] == '?' || arg[1] == '\0'))) {
      snprintf(reply, sizeof(reply), "WIFICFG;AUTOJOIN;%s", bootAutojoin_ ? "ON" : "OFF");
    } else if (strcasecmp(arg, ";ON") == 0 || strcasecmp(arg, ";OFF") == 0) {
      bootAutojoin_ = (strcasecmp(arg, ";ON") == 0);
      Preferences prefs;
      prefs.begin("botcfg", false);
      prefs.putBool("boot_autojoin", bootAutojoin_);
      stampConfigWrite(prefs);
      prefs.end();
      FW_LOG_VERBOSE("[WIFICFG] boot auto-join %s\n", bootAutojoin_ ? "ON" : "OFF");
      snprintf(reply, sizeof(reply), "WIFICFG;AUTOJOIN;%s", bootAutojoin_ ? "ON" : "OFF");
    } else {
      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Syntax");
    }
  } else if (strncasecmp(rest, ";WIFI;PAGE", 10) == 0 ||
             strncasecmp(rest, ";PAGE", 5) == 0) {

    const char* pageArg = (strncasecmp(rest, ";WIFI;PAGE", 10) == 0)
                              ? rest + 10
                              : rest + 5;
    if (pageArg[0] == '\0' ||
        (pageArg[0] == ';' &&
         (pageArg[1] == '?' || pageArg[1] == '\0'))) {
      snprintf(reply, sizeof(reply), "WIFICFG;WIFI;PAGE;%s",
               pageOff_ ? "OFF" : "ON");
    } else if (strcasecmp(pageArg, ";ON") == 0 ||
               strcasecmp(pageArg, ";OFF") == 0) {
      bool on = (strcasecmp(pageArg, ";ON") == 0);
      pageOff_ = !on;
      Preferences prefs;
      prefs.begin("botcfg", false);
      prefs.putBool("page_off", pageOff_);
      stampConfigWrite(prefs);
      prefs.end();
      FW_LOG_VERBOSE("[WIFICFG] web page %s\r\n", pageOff_ ? "OFF" : "ON");
      snprintf(reply, sizeof(reply), "WIFICFG;WIFI;PAGE;%s",
               pageOff_ ? "OFF" : "ON");
    } else {
      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Syntax");
    }
  } else if (rest[0] == ';') {

    const char* ssid = rest + 1;
    const char* semi = strchr(ssid, ';');
    const char* pass = semi ? semi + 1 : "";
    size_t ssidLen = semi ? static_cast<size_t>(semi - ssid) : strlen(ssid);
    if (ssidLen == 0 || ssidLen > 32) {
      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;SSID length");
    } else if (strlen(pass) > 64) {
      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Password too long");
    } else if (ssidLen == strlen(WIFI_AP_NAME) &&
               strncasecmp(ssid, WIFI_AP_NAME, ssidLen) == 0) {

      snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Reserved");
    } else {
      strncpy(storedSsid_, ssid, ssidLen);
      storedSsid_[ssidLen] = '\0';
      strncpy(storedPass_, pass, sizeof(storedPass_) - 1);
      storedPass_[sizeof(storedPass_) - 1] = '\0';
      Preferences prefs;
      prefs.begin("botcfg", false);
      prefs.putString("wifi_ssid", storedSsid_);
      prefs.putString("wifi_pass", storedPass_);
      stampConfigWrite(prefs);
      prefs.end();
      hasStoredWifi_ = true;
      FW_LOG_VERBOSE("[WIFICFG] stored SSID=\"%s\"\n", storedSsid_);
      snprintf(reply, sizeof(reply), "WIFICFG;STORED;%s", storedSsid_);

      if (modeManager) {
        rejoinNetwork();
      }
    }
  } else {
    snprintf(reply, sizeof(reply), "WIFICFG;ERROR;Syntax");
  }

  lastWifiReply_ = reply;
  return true;
}

bool WebServerComm::handleFactoryCommand(const char* cmd) {
  if (!cmd) return false;
  const bool isFactory = strncasecmp(cmd, "FACTORY", 7) == 0 &&
                         (cmd[7] == '\0' || cmd[7] == '?' || cmd[7] == ';');
  const bool isTime = strncasecmp(cmd, "TIME", 4) == 0 &&
                      (cmd[4] == '\0' || cmd[4] == '?' || cmd[4] == ';');
  if (!isFactory && !isTime) return false;

  char reply[96];

  if (isTime) {
    const char* arg = cmd + 4;
    if (arg[0] == '\0' || arg[0] == '?' || (arg[0] == ';' && arg[1] == '\0')) {
      snprintf(reply, sizeof(reply), "TIME;%lu;%lu",
               (unsigned long)nowEpoch(), (unsigned long)configEpoch_);
    } else if (arg[0] == ';') {
      const char* num = arg + 1;
      uint32_t v = 0;
      bool ok = num[0] != '\0';
      for (const char* c = num; *c; ++c) {
        if (*c < '0' || *c > '9') { ok = false; break; }
        v = v * 10u + static_cast<uint32_t>(*c - '0');
      }
      if (!ok) {
        snprintf(reply, sizeof(reply), "TIME;ERROR;Syntax");
      } else {
        syncEpoch(v);
        snprintf(reply, sizeof(reply), "TIME;%lu;%lu",
                 (unsigned long)nowEpoch(), (unsigned long)configEpoch_);
      }
    } else {
      snprintf(reply, sizeof(reply), "TIME;ERROR;Syntax");
    }
    lastWifiReply_ = reply;
    return true;
  }

  const char* arg = cmd + 7;
  if (strncasecmp(arg, ";RESET", 6) == 0) {

    Preferences p;
    if (p.begin("botcfg", false)) {
      p.clear();
      p.end();
    }

    hasStoredWifi_ = false;
    storedSsid_[0] = '\0';
    storedPass_[0] = '\0';
    lastGoodSsid_[0] = '\0';
    lastGoodPass_[0] = '\0';
    savedRouterCount_ = 0;
    for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
      savedRouterSsid_[i][0] = '\0';
      savedRouterPass_[i][0] = '\0';
    }
    wifiEnabled_ = DEFAULT_WIFI_ENABLED;
    btEnabled_ = DEFAULT_BT_ENABLED;

    bootAutojoin_ = true;

    pageOff_ = false;
    configEpoch_ = 0;
    crashLogResetCounters();
    Serial.println("[FACTORY] botcfg namespace cleared - fresh start");
    snprintf(reply, sizeof(reply), "FACTORY;CLEARED");
  } else {
    snprintf(reply, sizeof(reply), "FACTORY;ERROR;Syntax");
  }
  lastWifiReply_ = reply;
  return true;
}

bool WebServerComm::handleLogCommand(const char* cmd) {
  if (!cmd) return false;
  const bool isLog = strncasecmp(cmd, "LOG", 3) == 0 &&
                     (cmd[3] == '\0' || cmd[3] == '?' || cmd[3] == ';');
  if (!isLog) return false;

  char reply[192];
  const char* arg = cmd + 3;

  if (arg[0] == ';' && strncasecmp(arg + 1, "CLEAR", 5) == 0) {
    carLogClear();
    lastWifiReply_ = "LOG;CLEARED";
    return true;
  }

  if (arg[0] == ';' && strncasecmp(arg + 1, "GET", 3) == 0) {

    const uint16_t total = carLogCount();
    uint16_t start = 0;
    const char* num = arg + 4;
    bool ok = num[0] != '\0';
    for (const char* c = num; *c; ++c) {
      if (*c < '0' || *c > '9') {
        ok = false;
        break;
      }
      start = start * 10u + static_cast<uint16_t>(*c - '0');
    }
    if (!ok) {
      lastWifiReply_ = "LOG;ERROR;Syntax";
      return true;
    }
    reply[0] = '\0';
    snprintf(reply, sizeof(reply), "LOG;GET;%u;%u=", (unsigned)start,
             (unsigned)total);

    const uint16_t writtenAt = (uint16_t)strlen(reply);
    size_t at = writtenAt;
    size_t room = sizeof(reply) - at - 1;
    uint16_t emitted = 0;
    for (; start + emitted < total && emitted < 3; ++emitted) {
      const CarEvent& e = carLogAt((uint16_t)(start + emitted));
      char one[64];
      snprintf(one, sizeof(one), "%s%u,%lu,%lu,%lu,%u,%s",
               emitted ? ";" : "", (unsigned)e.kind,
               (unsigned long)e.bootCount, (unsigned long)e.millis,
               (unsigned long)e.heap, (unsigned)e.reason, e.phase);
      const size_t len = strlen(one);
      if (len >= room) break;
      memcpy(reply + at, one, len + 1);
      at += len;
      room -= len;
    }
    lastWifiReply_ = reply;
    return true;
  }

  char logSummary[48];
  snprintf(logSummary, sizeof(logSummary), "LOG;COUNT=%u;CAP=12",
           static_cast<unsigned>(carLogCount()));
  lastWifiReply_ = logSummary;
  return true;
}

void WebServerComm::syncEpoch(uint32_t epochSeconds) {
  epochBase_ = epochSeconds;
  epochSetMs_ = millis();
  epochSynced_ = (epochSeconds != 0);
}

uint32_t WebServerComm::nowEpoch() const {
  if (!epochSynced_ || epochBase_ == 0) return 0;
  return epochBase_ + static_cast<uint32_t>((millis() - epochSetMs_) / 1000ul);
}

void WebServerComm::stampConfigWrite(Preferences& p) {
  const uint32_t e = nowEpoch();
  if (e == 0) return;
  p.putUInt("config_epoch", e);
  configEpoch_ = e;
}

void WebServerComm::loadStoredWifi() {

  lastGoodSsid_[0] = '\0';
  lastGoodPass_[0] = '\0';
  Preferences prefs;
  prefs.begin("botcfg", true);

  char ssid[33] = "";
  char pass[65] = "";
  prefs.getString("wifi_ssid", ssid, sizeof(ssid));
  prefs.getString("wifi_pass", pass, sizeof(pass));
  prefs.getString("last_ok_ssid", lastGoodSsid_, sizeof(lastGoodSsid_));
  prefs.getString("last_ok_pass", lastGoodPass_, sizeof(lastGoodPass_));

  wifiEnabled_ = prefs.getBool("t_wifi", DEFAULT_WIFI_ENABLED);
  btEnabled_ = prefs.getBool("t_bt", DEFAULT_BT_ENABLED);

  bootAutojoin_ = prefs.getBool("boot_autojoin", true);

  pageOff_ = prefs.getBool("page_off", false);

  if (!wifiEnabled_ && !btEnabled_) wifiEnabled_ = true;
  prefs.end();
  lastGoodSsid_[ROUTER_SSID_LEN - 1] = '\0';
  lastGoodPass_[ROUTER_PASS_LEN - 1] = '\0';
  if (ssid[0] != '\0' && strlen(ssid) <= 32 &&
      strcasecmp(ssid, WIFI_AP_NAME) != 0) {
    safe_strcpy(storedSsid_, ssid, sizeof(storedSsid_));
    safe_strcpy(storedPass_, pass, sizeof(storedPass_));
    hasStoredWifi_ = true;
  } else {
    if (ssid[0] != '\0') {

      Preferences wprefs;
      wprefs.begin("botcfg", false);
      wprefs.remove("wifi_ssid");
      wprefs.remove("wifi_pass");
      wprefs.end();
      Serial.println(
          "[WIFICFG] removed the car's own hotspot from the stored pair (U-92)");
    }
    hasStoredWifi_ = false;
    storedSsid_[0] = '\0';
    storedPass_[0] = '\0';
  }
}

void WebServerComm::setPageOff(bool on) {
  pageOff_ = !on;

  Preferences prefs;
  prefs.begin("botcfg", false);
  prefs.putBool("page_off", pageOff_);
  stampConfigWrite(prefs);
  prefs.end();

  FW_LOG_VERBOSE(
      "[PAGE] page-off set to %s (transports stay up)\n",
      pageOff_ ? "OFF" : "ON");
}

bool WebServerComm::pageServerMustBeHeld() const {

  if (pageOff_) return false;

  if (!btEnabled_) return false;

  if (scanBusy_) return true;

  // 2026-12-14 (2WD parity): a phone joined to the own hotspot must get the
  // real page, not the ghost, even while the heap gate would hold it.
  if (apRunning_ && apStationCount() > 0) return false;

  unsigned free = ESP.getFreeHeap();

  if (free > PAGE_SERVE_HEAP_RESERVE_BYTES) return false;

  FW_LOG("[PAGE] heap gate held: free=%u reserve=%u (BT=%d)\n",
         free, (unsigned)PAGE_SERVE_HEAP_RESERVE_BYTES, (int)btEnabled_);
  return true;
}

void WebServerComm::serveGhostPage() {

  static const char ghostHTML[] PROGMEM =
      "<!doctype html><html><head><meta charset='utf-8'><title>4WD4M Car</title>"
      "<style>body{margin:0;background:#111;color:#eee;font-family:-apple-system,BlinkMacSystemFont,"
      "\"Segoe UI\",Roboto,Arial,sans-serif;height:100vh;display:flex;justify-content:"
      "center;align-items:center;text-align:center}</style></head><body>"
      "<p>The car's web page is turned off. The car is still here — "
      "Bluetooth and its own hotspot keep working.</p></body></html>";
  size_t len = strlen_P(ghostHTML);

  server.setContentLength(len);
  server.send(200, "text/html; charset=utf-8", "");
  NetworkClient& c = server.client();
  c.write((const uint8_t*)ghostHTML, len);
  c.stop();
}

bool WebServerComm::markFirmwareVersion() {
  Preferences prefs;
  prefs.begin("botcfg", true);
  char mark[16] = "";
  prefs.getString("fw_mark", mark, sizeof(mark));
  prefs.end();
  if (mark[0] != '\0' && strcmp(mark, FW_VERSION) == 0) return false;

  Preferences w;
  w.begin("botcfg", false);
  w.putString("fw_mark", FW_VERSION);
  w.end();
  Serial.printf("[FIRST-BOOT] firmware %s first run - saved routers kept "
                "(invariant 19; FACTORY;RESET is the only wipe)\n", FW_VERSION);
  return true;
}

void WebServerComm::loadSavedRouters() {
  savedRouterCount_ = 0;
  for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
    savedRouterSsid_[i][0] = '\0';
    savedRouterPass_[i][0] = '\0';
  }

  Preferences prefs;
  prefs.begin("botcfg", true);
  for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
    static const char* sKeys[] = { "rnet0s", "rnet1s", "rnet2s", "rnet3s", "rnet4s", "rnet5s" };
    static const char* pKeys[] = { "rnet0p", "rnet1p", "rnet2p", "rnet3p", "rnet4p", "rnet5p" };

    char s[ROUTER_SSID_LEN] = "";
    const size_t sLen = prefs.getString(sKeys[i], s, sizeof(s));
    if (sLen == 0 || sLen >= ROUTER_SSID_LEN) break;
    char p[ROUTER_PASS_LEN] = "";
    prefs.getString(pKeys[i], p, sizeof(p));
    safe_strcpy(savedRouterSsid_[i], s, ROUTER_SSID_LEN);
    safe_strcpy(savedRouterPass_[i], p, ROUTER_PASS_LEN);
    ++savedRouterCount_;
  }

  prefs.end();

  bool purged = false;
  {
    int w = 0;
    for (int r = 0; r < savedRouterCount_; ++r) {
      if (strcasecmp(savedRouterSsid_[r], WIFI_AP_NAME) == 0) {
        purged = true;
        continue;
      }
      if (w != r) {
        strcpy(savedRouterSsid_[w], savedRouterSsid_[r]);
        strcpy(savedRouterPass_[w], savedRouterPass_[r]);
      }
      ++w;
    }
    if (purged) {
      for (int i = w; i < savedRouterCount_; ++i) {
        savedRouterSsid_[i][0] = '\0';
        savedRouterPass_[i][0] = '\0';
      }
      savedRouterCount_ = w;
    }
  }

  bool promoted = false;
  if (hasStoredWifi_ && storedSsid_[0] &&
      strcasecmp(storedSsid_, WIFI_AP_NAME) != 0) {
    bool found = false;
    for (int i = 0; i < savedRouterCount_; ++i) {
      if (strcmp(savedRouterSsid_[i], storedSsid_) == 0) { found = true; break; }
    }
    if (!found && savedRouterCount_ < MAX_SAVED_ROUTERS) {
      strncpy(savedRouterSsid_[savedRouterCount_], storedSsid_, ROUTER_SSID_LEN - 1);
      strncpy(savedRouterPass_[savedRouterCount_], storedPass_, ROUTER_PASS_LEN - 1);
      savedRouterSsid_[savedRouterCount_][ROUTER_SSID_LEN - 1] = '\0';
      savedRouterPass_[savedRouterCount_][ROUTER_PASS_LEN - 1] = '\0';
      ++savedRouterCount_;
      promoted = true;
    }
  }

  if (purged || promoted) {
    Preferences wprefs;
    if (wprefs.begin("botcfg", false)) {
      static const char* sKeys[] = { "rnet0s", "rnet1s", "rnet2s", "rnet3s", "rnet4s", "rnet5s" };
      static const char* pKeys[] = { "rnet0p", "rnet1p", "rnet2p", "rnet3p", "rnet4p", "rnet5p" };
      for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
        if (i < savedRouterCount_) {
          wprefs.putString(sKeys[i], savedRouterSsid_[i]);
          wprefs.putString(pKeys[i], savedRouterPass_[i]);
        } else {
          wprefs.remove(sKeys[i]);
          wprefs.remove(pKeys[i]);
        }
      }
      wprefs.end();
    }
  }
  if (purged) {
    Serial.println(
        "[ROUTERS] removed the car's own hotspot from the saved list (U-92)");
  }
  FW_LOG_VERBOSE("[ROUTERS] %d saved router(s) loaded\n", savedRouterCount_);
}

bool WebServerComm::handleRouterCommand(const char* cmd) {
  if (!cmd) return false;
  if (strncasecmp(cmd, "ROUTERS", 7) != 0) return false;

  char reply[160] = "";
  const char* rest = cmd + 7;

  if (rest[0] == '\0' || rest[0] == ';' && (rest[1] == '\0' || strncasecmp(rest, ";LIST", 5) == 0)) {

    strcpy(reply, "ROUTERS");
    if (showReservedEntry()) {
      strcat(reply, ";");
      strcat(reply, WIFI_AP_NAME);
    }
    for (int i = 0; i < savedRouterCount_; ++i) {
      strcat(reply, ";");
      strcat(reply, savedRouterSsid_[i]);
    }
  } else if (rest[0] == ';' && strncasecmp(rest, ";ADD;", 5) == 0) {
    const char* ssid = rest + 5;
    const char* semi = strchr(ssid, ';');
    const char* pass = semi ? semi + 1 : "";
    size_t ssidLen = semi ? static_cast<size_t>(semi - ssid) : strlen(ssid);
    if (ssidLen == 0 || ssidLen >= ROUTER_SSID_LEN) {
      snprintf(reply, sizeof(reply), "ROUTERS;ERROR;SSID length");
    } else if (ssidLen == strlen(WIFI_AP_NAME) &&
               strncasecmp(ssid, WIFI_AP_NAME, ssidLen) == 0) {

      snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Reserved");
    } else if (strlen(pass) >= ROUTER_PASS_LEN) {
      snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Password too long");
    } else {
      int slot = -1;
      for (int i = 0; i < savedRouterCount_; ++i) {
        if (strlen(savedRouterSsid_[i]) == ssidLen &&
            strncmp(savedRouterSsid_[i], ssid, ssidLen) == 0) { slot = i; break; }
      }
      if (slot < 0 && savedRouterCount_ >= MAX_SAVED_ROUTERS) {
        snprintf(reply, sizeof(reply), "ROUTERS;FULL");
      } else {
        if (slot < 0) slot = savedRouterCount_++;
        strncpy(savedRouterSsid_[slot], ssid, ssidLen);
        savedRouterSsid_[slot][ssidLen] = '\0';
        strncpy(savedRouterPass_[slot], pass, ROUTER_PASS_LEN - 1);
        savedRouterPass_[slot][ROUTER_PASS_LEN - 1] = '\0';
        Preferences prefs;
        prefs.begin("botcfg", false);
        static const char* sKeys[] = { "rnet0s", "rnet1s", "rnet2s", "rnet3s", "rnet4s", "rnet5s" };
        static const char* pKeys[] = { "rnet0p", "rnet1p", "rnet2p", "rnet3p", "rnet4p", "rnet5p" };
        prefs.putString(sKeys[slot], savedRouterSsid_[slot]);
        prefs.putString(pKeys[slot], savedRouterPass_[slot]);
        stampConfigWrite(prefs);
        prefs.end();
        FW_LOG_VERBOSE("[ROUTERS] added SSID=\"%s\" (slot %d)\n", savedRouterSsid_[slot], slot);
        snprintf(reply, sizeof(reply), "ROUTERS;ADDED;%s", savedRouterSsid_[slot]);
      }
    }
  } else if (rest[0] == ';' && strncasecmp(rest, ";USE;", 5) == 0) {
    const char* ssid = rest + 5;

    const char* semi = strchr(ssid, ';');
    const char* pass = semi ? semi + 1 : "";
    size_t ssidLen = semi ? static_cast<size_t>(semi - ssid) : strlen(ssid);
    const bool isOwnApName =
        (ssidLen == strlen(WIFI_AP_NAME) &&
         strncasecmp(ssid, WIFI_AP_NAME, ssidLen) == 0);
    if (isOwnApName) {

      hasStoredWifi_ = false;
      storedSsid_[0] = '\0';
      storedPass_[0] = '\0';

      lastGoodSsid_[0] = '\0';
      lastGoodPass_[0] = '\0';
      Preferences prefs;
      prefs.begin("botcfg", false);
      prefs.remove("wifi_ssid");
      prefs.remove("wifi_pass");
      prefs.remove("last_ok_ssid");
      prefs.remove("last_ok_pass");
      stampConfigWrite(prefs);
      prefs.end();
      snprintf(reply, sizeof(reply), "ROUTERS;USED;%s", WIFI_AP_NAME);
      if (serverRunning) rejoinNetwork();
      else updateExtraInfo();
    } else {

      int slot = -1;
      for (int i = 0; i < savedRouterCount_; ++i) {
        if (strlen(savedRouterSsid_[i]) == ssidLen &&
            strncasecmp(savedRouterSsid_[i], ssid, ssidLen) == 0) { slot = i; break; }
      }
      if (slot >= 0) {

        strncpy(storedSsid_, savedRouterSsid_[slot], ROUTER_SSID_LEN - 1);
        strncpy(storedPass_, savedRouterPass_[slot], ROUTER_PASS_LEN - 1);
        storedSsid_[ROUTER_SSID_LEN - 1] = '\0';
        storedPass_[ROUTER_PASS_LEN - 1] = '\0';
        hasStoredWifi_ = true;
        Preferences prefs;
        prefs.begin("botcfg", false);
        prefs.putString("wifi_ssid", storedSsid_);
        prefs.putString("wifi_pass", storedPass_);
        stampConfigWrite(prefs);
        prefs.end();
        FW_LOG_VERBOSE("[ROUTERS] USE SSID=\"%s\" (saved router)\n", storedSsid_);
        snprintf(reply, sizeof(reply), "ROUTERS;USED;%s", storedSsid_);

        if (serverRunning) rejoinNetwork();
        else updateExtraInfo();
      } else {

        if (ssidLen == 0 || ssidLen >= ROUTER_SSID_LEN) {
          snprintf(reply, sizeof(reply), "ROUTERS;ERROR;SSID length");
        } else if (strlen(pass) >= ROUTER_PASS_LEN) {
          snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Password too long");
        } else if (isOwnApName) {

          snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Reserved");
        } else {

          int newSlot = -1;
          if (savedRouterCount_ >= MAX_SAVED_ROUTERS) {
            snprintf(reply, sizeof(reply), "ROUTERS;FULL");
          } else {
            newSlot = savedRouterCount_++;
            strncpy(savedRouterSsid_[newSlot], ssid, ssidLen);
            savedRouterSsid_[newSlot][ssidLen] = '\0';
            strncpy(savedRouterPass_[newSlot], pass, ROUTER_PASS_LEN - 1);
            savedRouterPass_[newSlot][ROUTER_PASS_LEN - 1] = '\0';
            Preferences prefs;
            prefs.begin("botcfg", false);
            static const char* sKeys[] = { "rnet0s", "rnet1s", "rnet2s", "rnet3s", "rnet4s", "rnet5s" };
            static const char* pKeys[] = { "rnet0p", "rnet1p", "rnet2p", "rnet3p", "rnet4p", "rnet5p" };
            prefs.putString(sKeys[newSlot], savedRouterSsid_[newSlot]);
            prefs.putString(pKeys[newSlot], savedRouterPass_[newSlot]);
            stampConfigWrite(prefs);
            prefs.end();
            FW_LOG_VERBOSE("[ROUTERS] added SSID=\"%s\" (slot %d, on-the-fly)\n", savedRouterSsid_[newSlot], newSlot);
          }

          if (newSlot >= 0) {
            strncpy(storedSsid_, savedRouterSsid_[newSlot], ROUTER_SSID_LEN - 1);
            strncpy(storedPass_, savedRouterPass_[newSlot], ROUTER_PASS_LEN - 1);
            storedSsid_[ROUTER_SSID_LEN - 1] = '\0';
            storedPass_[ROUTER_PASS_LEN - 1] = '\0';
            hasStoredWifi_ = true;
            FW_LOG_VERBOSE("[ROUTERS] USE SSID=\"%s\" (newly added)\n", storedSsid_);
            snprintf(reply, sizeof(reply), "ROUTERS;USED;%s", storedSsid_);

            if (serverRunning) rejoinNetwork();
            else updateExtraInfo();
          } else {

            snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Could not add router");
          }
        }
      }
    }
  } else if (rest[0] == ';' && strncasecmp(rest, ";DEL;", 5) == 0) {
    const char* ssid = rest + 5;
    if (strcasecmp(ssid, WIFI_AP_NAME) == 0) {

      snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Reserved");
    } else {
      bool removed = false;
      for (int i = 0; i < savedRouterCount_; ++i) {

        if (strcasecmp(savedRouterSsid_[i], ssid) == 0) {
          for (int j = i; j < savedRouterCount_ - 1; ++j) {
            strcpy(savedRouterSsid_[j], savedRouterSsid_[j + 1]);
            strcpy(savedRouterPass_[j], savedRouterPass_[j + 1]);
          }
          --savedRouterCount_;
          savedRouterSsid_[savedRouterCount_][0] = '\0';
          savedRouterPass_[savedRouterCount_][0] = '\0';
          removed = true;
          break;
        }
      }
      Preferences prefs;
      prefs.begin("botcfg", false);
      for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
        static const char* sKeys[] = { "rnet0s", "rnet1s", "rnet2s", "rnet3s", "rnet4s", "rnet5s" };
        static const char* pKeys[] = { "rnet0p", "rnet1p", "rnet2p", "rnet3p", "rnet4p", "rnet5p" };
        if (i < savedRouterCount_) {
          prefs.putString(sKeys[i], savedRouterSsid_[i]);
          prefs.putString(pKeys[i], savedRouterPass_[i]);
        } else {
          prefs.remove(sKeys[i]);
          prefs.remove(pKeys[i]);
        }
      }
      stampConfigWrite(prefs);
      prefs.end();
      if (!removed) {
        snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Not saved:%s", ssid);
      } else {

        bool wasActive = (hasStoredWifi_ && strcasecmp(storedSsid_, ssid) == 0);
        if (wasActive) {
          hasStoredWifi_ = false;
          storedSsid_[0] = '\0';
          storedPass_[0] = '\0';

          lastGoodSsid_[0] = '\0';
          lastGoodPass_[0] = '\0';
          Preferences wprefs;
          wprefs.begin("botcfg", false);
          wprefs.remove("last_ok_ssid");
          wprefs.remove("last_ok_pass");
          // 2026-12-14 (owner device test): deleting the ACTIVE router must
          // also erase the stored active pair (wifi_ssid/wifi_pass), or the
          // next boot loads the deleted router again and the OLED keeps
          // showing it. The ROUTERS;CLEAR path already removed both.
          wprefs.remove("wifi_ssid");
          wprefs.remove("wifi_pass");
          wprefs.end();
        }
        snprintf(reply, sizeof(reply), "ROUTERS;DELETED;%s", ssid);
        if (wasActive) {
          if (serverRunning) rejoinNetwork();
          else updateExtraInfo();
        }
      }
    }
  } else if (rest[0] == ';' && strncasecmp(rest, ";CLEAR", 6) == 0) {

    savedRouterCount_ = 0;
    for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
      savedRouterSsid_[i][0] = '\0';
      savedRouterPass_[i][0] = '\0';
    }
    Preferences prefs;
    prefs.begin("botcfg", false);
    for (int i = 0; i < MAX_SAVED_ROUTERS; ++i) {
      static const char* sKeys[] = { "rnet0s", "rnet1s", "rnet2s", "rnet3s", "rnet4s", "rnet5s" };
      static const char* pKeys[] = { "rnet0p", "rnet1p", "rnet2p", "rnet3p", "rnet4p", "rnet5p" };
      prefs.remove(sKeys[i]);
      prefs.remove(pKeys[i]);
    }
    prefs.remove("wifi_ssid");
    prefs.remove("wifi_pass");

    prefs.remove("last_ok_ssid");
    prefs.remove("last_ok_pass");
    stampConfigWrite(prefs);
    prefs.end();
    hasStoredWifi_ = false;
    storedSsid_[0] = '\0';
    storedPass_[0] = '\0';
    lastGoodSsid_[0] = '\0';
    lastGoodPass_[0] = '\0';
    snprintf(reply, sizeof(reply), "ROUTERS;CLEARED");

    if (serverRunning) rejoinNetwork();
    else updateExtraInfo();
  } else if (rest[0] == ';' && strncasecmp(rest, ";SCAN", 5) == 0) {

    if (startScan()) {
      snprintf(reply, sizeof(reply), "ROUTERS;SCAN;STARTED");
    } else {
      snprintf(reply, sizeof(reply), "ROUTERS;SCAN;BUSY");
    }
  } else {
    snprintf(reply, sizeof(reply), "ROUTERS;ERROR;Syntax");
  }

  lastWifiReply_ = reply;
  return true;
}

bool WebServerComm::startScan() {
  if (scanPending_ || scanBusy_) return false;

  if (bootScanArmed_ || bootScanKicked_) return false;
  if (connectingPending_) return false;

  if (ESP.getFreeHeap() < SCAN_HEAP_FLOOR_BYTES) {
    scanFloorRefusals_++;
    FW_LOG("[SCAN] refused: low heap (free=%u, floor=%u, refusals=%u)\n",
           static_cast<unsigned>(ESP.getFreeHeap()),
           static_cast<unsigned>(SCAN_HEAP_FLOOR_BYTES),
           static_cast<unsigned>(scanFloorRefusals_));
    return false;
  }
  scanPending_ = true;
  scanStartMs_ = 0;
  return true;
}

void WebServerComm::runScanIfDue() {
  if (!scanPending_ || scanBusy_) return;
  const unsigned long now = millis();

  if (scanStartMs_ == 0) {
    scanStartMs_ = now;
    return;
  }
  if (now - scanStartMs_ < SCAN_SETTLE_MS) return;

  scanPending_ = false;
  scanBusy_ = true;
  scanCount_ = WiFi.scanNetworks( true,  false);
  scanWaitMs_ = now;
}

void WebServerComm::collectScanIfDone() {
  if (!scanBusy_) return;
  const int found = WiFi.scanComplete();
  const unsigned long now = millis();
  if (found < 0 && now - scanWaitMs_ < SCAN_TIMEOUT_MS) return;

  scanBusy_ = false;
  scanCount_ = (found >= 0) ? found : 0;

  scanNetworks_.clear();
  for (int i = 0; i < scanCount_; ++i) {

    char name[33];
    WiFi.SSID(i).toCharArray(name, sizeof(name));
    if (!name[0]) continue;
    const int32_t rssi = WiFi.RSSI(i);
    const bool open = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    char bssid[18];
    WiFi.BSSIDstr(i).toCharArray(bssid, sizeof(bssid));
    bool merged = false;
    for (size_t k = 0; k < scanNetworks_.size(); ++k) {
      if (strcasecmp(scanNetworks_[k].bssid, bssid) == 0) {
        if (rssi > scanNetworks_[k].rssi) {
          scanNetworks_[k].rssi = rssi;
          scanNetworks_[k].open = open;
        }
        merged = true;
        break;
      }
    }
    if (!merged) {
      ScannedNetwork entry;
      snprintf(entry.ssid, sizeof(entry.ssid), "%s", name);
      snprintf(entry.bssid, sizeof(entry.bssid), "%s", bssid);
      entry.rssi = rssi;
      entry.channel = static_cast<uint8_t>(WiFi.channel(i));
      entry.open = open;
      scanNetworks_.push_back(entry);
    }
  }

  for (size_t a = 1; a < scanNetworks_.size(); ++a) {
    ScannedNetwork key = scanNetworks_[a];
    size_t b = a;
    while (b > 0 && scanNetworks_[b - 1].rssi < key.rssi) {
      scanNetworks_[b] = scanNetworks_[b - 1];
      --b;
    }
    scanNetworks_[b] = key;
  }

  if (scanNetworks_.size() > SCAN_MAX_RESULTS) {
    scanNetworks_.resize(SCAN_MAX_RESULTS);
  }

  FW_LOG_VERBOSE("[SCAN] %u network(s) found\n",
                 static_cast<unsigned int>(scanNetworks_.size()));

  if (modeManager) modeManager->sendState();
  broadcastStatus();
}

bool WebServerComm::startBootReachabilityScan() {
  if (bootScanArmed_ || bootScanKicked_) return false;

  if (scanPending_ || scanBusy_) return false;
  if (ESP.getFreeHeap() < BOOT_SCAN_HEAP_FLOOR_BYTES) return false;
  bootScanArmed_ = true;
  bootScanKicked_ = false;
  return true;
}

void WebServerComm::serviceBootReachabilityScan() {
  if (!bootScanArmed_) return;
  if (!bootScanKicked_) {

    if (scanPending_ || scanBusy_ || connectingPending_) return;
    if (ESP.getFreeHeap() < BOOT_SCAN_HEAP_FLOOR_BYTES) {

      bootScanArmed_ = false;
      FW_LOG("[WIFICFG] boot: heap low (%u) - skipping the range check\n",
             static_cast<unsigned>(ESP.getFreeHeap()));
      rejoinNetwork();
      return;
    }
    bootScanKicked_ = true;
    bootScanWaitMs_ = millis();
    WiFi.scanNetworks( true,  false);
    return;
  }

  const int found = WiFi.scanComplete();
  if (found < 0 && millis() - bootScanWaitMs_ < SCAN_TIMEOUT_MS) return;

  bool inRange = false;
  const bool conclusive = (found >= 0);
  if (conclusive) {
    for (int i = 0; i < found; ++i) {

      char name[33];
      WiFi.SSID(i).toCharArray(name, sizeof(name));
      if (name[0] && strcasecmp(name, storedSsid_) == 0) {
        inRange = true;
        break;
      }
    }
  }
  WiFi.scanDelete();
  bootScanArmed_ = false;
  bootScanKicked_ = false;

  if (inRange || !conclusive) {
    FW_LOG("[WIFICFG] boot: \"%s\" %s - joining (full budget)\n", storedSsid_,
           inRange ? "is in range" : "range check inconclusive");
    rejoinNetwork();
  } else {

    // Not in range: stay on the own hotspot instead of burning the first
    // connect window on a router that is not there. Bluetooth may start now.
    FW_LOG("[WIFICFG] boot: \"%s\" not in range - staying on own hotspot\n",
           storedSsid_);

    if (modeManager) modeManager->sendState();
  }
}

void WebServerComm::buildScanLine(char* buf, size_t bufLen) const {
  if (!buf || bufLen == 0) return;
  if (scanNetworks_.empty()) {
    snprintf(buf, bufLen, "SCAN;NONE");
    return;
  }
  size_t used = 0;
  used += snprintf(buf + used, bufLen - used, "SCAN");
  for (size_t i = 0; i < scanNetworks_.size() && used < bufLen; ++i) {
    int n = snprintf(buf + used, bufLen - used, ";%s,%d,%d",
                     scanNetworks_[i].ssid, static_cast<int>(scanNetworks_[i].rssi),
                     scanNetworks_[i].open ? 1 : 0);
    if (n < 0) break;
    used += static_cast<size_t>(n);
  }
}

size_t WebServerComm::buildScanJson(char* buf, size_t bufLen) const {
  if (!buf || bufLen == 0) return 0;

  const bool staNow = (WiFi.status() == WL_CONNECTED);
  char curSsid[33] = "";
  if (staNow) WiFi.SSID().toCharArray(curSsid, sizeof(curSsid));
  const char* ownName = apName_.length() > 0 ? apName_.c_str() : WIFI_AP_NAME;
  size_t used = 0;
  int n = snprintf(buf, bufLen, "[");
  if (n > 0) used = static_cast<size_t>(n);
  for (size_t i = 0; i < scanNetworks_.size() && used < bufLen; ++i) {
    const char* rowSsid = scanNetworks_[i].ssid;
    bool saved = false;
    if (strcasecmp(rowSsid, WIFI_AP_NAME) == 0) saved = true;
    for (int s = 0; !saved && s < savedRouterCount_; ++s) {
      if (strcasecmp(rowSsid, savedRouterSsid_[s]) == 0) saved = true;
    }
    const bool own = (strcasecmp(rowSsid, ownName) == 0);
    const bool current = staNow && strcasecmp(curSsid, rowSsid) == 0;
    n = snprintf(buf + used, bufLen - used,
                 "%s{\"ssid\":\"%s\",\"rssi\":%d,\"open\":%s,"
                 "\"channel\":%u,\"own\":%s,\"saved\":%s,\"current\":%s}",
                 i ? "," : "", rowSsid,
                 static_cast<int>(scanNetworks_[i].rssi),
                 scanNetworks_[i].open ? "true" : "false",
                 static_cast<unsigned>(scanNetworks_[i].channel),
                 own ? "true" : "false",
                 saved ? "true" : "false",
                 current ? "true" : "false");
    if (n < 0) break;
    used += static_cast<size_t>(n);
  }
  if (used < bufLen) {
    n = snprintf(buf + used, bufLen - used, "]");
    if (n > 0) used += static_cast<size_t>(n);
  }
  return used;
}

void WebServerComm::buildNetworksLine(char* buf, size_t bufLen) {
  if (!buf || bufLen == 0) return;
  strncpy(buf, "NETW", bufLen - 1);
  buf[bufLen - 1] = '\0';
  if (showReservedEntry()) {
    strcat(buf, ";");
    strcat(buf, WIFI_AP_NAME);
  }
  for (int i = 0; i < savedRouterCount_; ++i) {
    if (strlen(buf) + 1 + strlen(savedRouterSsid_[i]) >= bufLen) break;
    strcat(buf, ";");
    strcat(buf, savedRouterSsid_[i]);
  }
}

void WebServerComm::buildNetworksJson(char* buf, size_t bufLen) {
  if (!buf || bufLen == 0) return;
  size_t pos = 0;
  const bool reserved = showReservedEntry();
  if (reserved) {
    pos += snprintf(buf + pos, bufLen - pos, "\"%s\"", WIFI_AP_NAME);
  }
  for (int i = 0; i < savedRouterCount_; ++i) {
    if (pos + 4 + strlen(savedRouterSsid_[i]) >= bufLen) break;
    pos += snprintf(buf + pos, bufLen - pos, "%s\"%s\"",
                    (reserved || i > 0) ? "," : "", savedRouterSsid_[i]);
  }
}

bool WebServerComm::showReservedEntry() const {

  return true;
}

void WebServerComm::startOwnAP() {
  crashRtcMark("wifi-ap");
  if (apRunning_) return;

  if (apName_.length() == 0) apName_ = String(WIFI_AP_NAME);

  if (!wifiEnabled_) return;

  if (staBusy()) {
    noteRadioStep("skip-softAP/sta-busy");
    return;
  }

  WiFi.setSleep(false);
  String apName = String(WIFI_AP_NAME);

  static bool apEventsHooked = false;
  if (!apEventsHooked) {
    apEventsHooked = true;
    WiFi.onEvent([](WiFiEvent_t event) {
      if (event == ARDUINO_EVENT_WIFI_AP_STACONNECTED) {
        g_apStationSeen = true;
      } else if (event == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) {
        g_apStationSeen = false;
      }
    });
  }

  const IPAddress apIp(192, 168, 245, 1);

  if (WiFi.softAPIP() != apIp) {
    noteRadioStep("softAPConfig");
    WiFi.softAPConfig(apIp,
                      IPAddress(192, 168, 245, 1),
                      IPAddress(255, 255, 255, 0));
  }

  const bool staSharing = (WiFi.getMode() == WIFI_AP_STA) &&
                          (WiFi.status() == WL_CONNECTED || connectingPending_ ||
                           rejoinStep_ != REJOIN_STEP_IDLE);
  const uint8_t apChannel = staSharing ? 0 : 1;
  if (staSharing && apRunning_) {

    return;
  }

  WiFi.setTxPower(WIFI_POWER_11dBm);
  apTxPowerLow_ = true;

  WiFi.setSleep(false);
  const bool apOk = WiFi.softAP(apName.c_str(),  nullptr,
                                apChannel,  0,
                                 4);
  if (!apOk) {

    FW_LOG("WARN: softAP(%s) failed to start (radio busy?) - will retry\n", apName.c_str());
    apName_ = apName;
    return;
  }
  apRunning_ = true;
  apName_ = apName;

  heapWaterfall(HEAPW_STAGE_AP);

  // While Bluetooth owns the link the mDNS responder is parked with the rest
  // of the serving stack; restoreServingAfterBt() publishes it later.
  if (!servingParked_) startMdns();
  Serial.print("Own AP active: ");
  Serial.println(apName);
}

WebServerComm::~WebServerComm() {
  stop();
}

void WebServerComm::init() {
  server.on("/", [this]() { handleRoot(); });
  server.on("/forward", [this]() { handleMove("F"); });
  server.on("/backward", [this]() { handleMove("B"); });
  server.on("/left", [this]() { handleMove("L"); });
  server.on("/right", [this]() { handleMove("R"); });
  server.on("/stop", [this]() { handleMove("S"); });
  server.on("/speed", [this]() { handleSpeed(); });
  server.on("/mode", [this]() { handleMode(); });
  server.on("/status", [this]() { handleStatus(); });
  server.on("/health", [this]() {
    armHttpGuard();
    char body[64];
    snprintf(body, sizeof(body), "OK free=%u mode=4WD4M\n", (unsigned)ESP.getFreeHeap());
    server.send(200, "text/plain", body);
  });
  server.onNotFound([this]() { handleNotFound(); });

  setupWebSocket();
}

bool WebServerComm::begin() { return true; }

void WebServerComm::beginAlwaysOn() {

  WiFi.persistent(false);

  WiFi.mode(WIFI_AP_STA);
  beginStation();
  updateExtraInfo();

  FW_LOG("[V2] Web layer always-on: AP=%s ip=192.168.245.1 http=:80 ws=:81\n",
         apName_.c_str());
}

bool WebServerComm::beginStation() {

  FW_LOG_VERBOSE("DBG: beginStation() start (non-blocking)\n");

  startOwnAP();

  WiFi.setAutoReconnect(false);
  staRetryCount_ = 0;
  staGiveUpLogged_ = false;
  staRetryDeferLogged_ = false;
  giveUpStep_ = GIVEUP_IDLE;
  mdnsPending_ = false;
  lastMdnsRetryMs_ = 0;
  if (hasStoredWifi_) {
    Serial.println("Stored router available - join via ROUTERS;USE / WIFICFG (own AP stays default)");
  }
  startedAsAP = true;
  connectingPending_ = false;
  rejoinFromRouter_ = false;

  retryBeginPending_ = false;

  server.begin();
  serverRunning = true;
  ws.begin();
  FW_LOG_VERBOSE("DBG: WebSocket server begun\n");

  updateExtraInfo();
  return serverRunning;
}

void WebServerComm::rejoinNetwork() {
  crashRtcMark("wifi-connect");

  switchStartMs_ = hasStoredWifi_ ? millis() : 0;
  pendingRejoin_ = hasStoredWifi_;
  staRetryCount_ = 0;
  staGiveUpLogged_ = false;
  staRetryDeferLogged_ = false;
  connectingPending_ = false;

  retryBeginPending_ = false;
  lastWifiRetryMs_ = millis();

  rejoinFromRouter_ = !startedAsAP;
  startedAsAP = true;
  rejoinStep_ = REJOIN_STEP_MODE;

  bootScanArmed_ = false;
  bootScanKicked_ = false;

  modeDropAttempts_ = 0;

  giveUpStep_ = GIVEUP_IDLE;

  staTimeoutMs_ = WIFI_STA_TIMEOUT_MS;
  staRetryCap_ = STA_MAX_RETRIES;

  if (!serverRunning) {
    server.begin();
    serverRunning = true;
    ws.begin();
  }
  updateExtraInfo();
  FW_LOG_VERBOSE("[WIFICFG] rejoin ARMED (step=%d, target=\"%s\")\n",
                 (int)rejoinStep_, hasStoredWifi_ ? storedSsid_ : "");
}

void WebServerComm::updateApPowerPolicy() {
  if (!wifiEnabled_) return;
  const bool staUp = (WiFi.status() == WL_CONNECTED);

  if (!staUp) {

    staConnectedAtMs_ = 0;
    return;
  }

  if (staConnectedAtMs_ == 0) staConnectedAtMs_ = millis();
}

// True only while the boot auto-join still needs the radio for its FIRST
// attempt (probe scan, rejoin step machine, or the first STA connect). This is
// deliberately FALSE once that attempt has resolved: the capped retries are
// then handled by switchRadioMayRun()'s 32 kB floor, so Bluetooth can come up
// instead of being held off for the whole retry budget.
bool WebServerComm::bootJoinBusy() const {
  // Deliberately independent of bootJoinPending_: that flag is cleared by the
  // 15 s OLED quiet timer, and this hold must not lapse while the first
  // association is still in flight.
  if (!bootAutojoin_ || !hasStoredWifi_) return false;
  return bootScanArmed_ || bootScanKicked_ ||
         rejoinStep_ != REJOIN_STEP_IDLE || connectingPending_;
}

bool WebServerComm::switchRadioMayRun() {
  if (ESP.getFreeHeap() >= STA_RETRY_HEAP_FLOOR_BYTES) {
    if (switchDeferStreak_) {
      switchDeferStreak_ = false;
      FW_LOG("[RADIO] switch resumed: heap back over the floor (free=%u floor=%u)\n",
             static_cast<unsigned>(ESP.getFreeHeap()),
             static_cast<unsigned>(STA_RETRY_HEAP_FLOOR_BYTES));
    }
    switchDeferSinceMs_ = 0;
    return true;
  }
  if (switchDeferSinceMs_ == 0) {
    switchDeferSinceMs_ = millis();
    if (!switchDeferStreak_) {
      switchDeferStreak_ = true;
      FW_LOG("[RADIO] step deferred: low heap (free=%u floor=%u)\n",
             static_cast<unsigned>(ESP.getFreeHeap()),
             static_cast<unsigned>(STA_RETRY_HEAP_FLOOR_BYTES));

      crashLogEvent(CAR_EV_LOWHEAP, 0, "switch-defer");
    }
    return false;
  }
  if (millis() - switchDeferSinceMs_ < SWITCH_HEAP_DEFER_MAX_MS) return false;

  abandonSwitchOnLowHeap();
  return false;
}

void WebServerComm::abandonSwitchOnLowHeap() {
  rejoinStep_ = REJOIN_STEP_IDLE;
  giveUpStep_ = GIVEUP_IDLE;
  connectingPending_ = false;
  retryBeginPending_ = false;
  pendingRejoin_ = false;

  startedAsAP = (WiFi.status() != WL_CONNECTED);
  switchDeferSinceMs_ = 0;
  switchDeferStreak_ = false;
  FW_LOG("[RADIO] switch abandoned: low heap (free=%u floor=%u)\n",
         static_cast<unsigned>(ESP.getFreeHeap()),
         static_cast<unsigned>(STA_RETRY_HEAP_FLOOR_BYTES));
  crashLogEvent(CAR_EV_LOWHEAP, 0, "switch-abort");
  updateExtraInfo();
  if (modeManager) modeManager->sendState();
}

void WebServerComm::giveUpStepMachine() {

  if (giveUpStep_ != GIVEUP_IDLE && !switchRadioMayRun()) return;
  switch (giveUpStep_) {
    case GIVEUP_IDLE:
      return;

    case GIVEUP_DISCONNECT:
      noteRadioStep("giveup/disconnect");
      WiFi.disconnect();
      giveUpStep_ = GIVEUP_MODE;
      return;

    case GIVEUP_MODE:

      noteRadioStep("giveup/mode-AP");
      WiFi.mode(WIFI_AP);
      giveUpStep_ = GIVEUP_AP;
      return;

    case GIVEUP_AP:

      noteRadioStep("giveup/softAP");
      apRunning_ = false;
      startOwnAP();

      giveUpStep_ = GIVEUP_IDLE;

      if (hasStoredWifi_) {
        Serial.println("WiFi STA gave up (router unreachable) - AP-only mode");
      } else {
        Serial.println(
            "WiFi STA left the router - back on the car's own hotspot");
      }
      updateExtraInfo();
      if (modeManager) modeManager->sendState();
      return;
  }
}

void WebServerComm::noteRadioStep(const char* step) {
  Serial.print("[RADIO] ");
  Serial.println(step);
}

bool WebServerComm::staBusy() const {
  if (connectingPending_) return true;
  switch (WiFi.status()) {
    case WL_IDLE_STATUS:
    case WL_NO_SSID_AVAIL:
    case WL_SCAN_COMPLETED:
    case WL_CONNECT_FAILED:
    case WL_DISCONNECTED:
    case WL_CONNECTION_LOST:

    case WL_STOPPED:
      return false;
    default:
      return true;
  }
}

void WebServerComm::markClientDropped() {
  // Disconnect the clients, NEVER the listener. ws.close() ends the TCP
  // listener on :81, and because serverRunning stays true nothing ever opened
  // it again - the page kept loading on :80 while every later Wi-Fi connect
  // failed. That is the owner's "Wi-Fi connects the first time, not the second".
  ws.disconnect();
  Serial.println("[LINK] Wi-Fi app disconnect acknowledged");
}

void WebServerComm::advanceRejoinStep() {

  if (rejoinStep_ != REJOIN_STEP_IDLE && !switchRadioMayRun()) return;

  switch (rejoinStep_) {
    case REJOIN_STEP_IDLE:
      return;

    case REJOIN_STEP_MODE:

      noteRadioStep("rejoin/mode-AP");
      WiFi.mode(WIFI_AP);
      modeWaitStartMs_ = millis();
      modeDropAttempts_ = 1;
      rejoinStep_ = REJOIN_STEP_MODE_WAIT;
      return;

    case REJOIN_STEP_MODE_WAIT:

      if (WiFi.getMode() == WIFI_AP) {
        rejoinStep_ = REJOIN_STEP_AP;
        return;
      }
      if (millis() - modeWaitStartMs_ <= REJOIN_MODE_SETTLE_MS) return;

      if (modeDropAttempts_ < REJOIN_MODE_DROP_ATTEMPTS) {
        ++modeDropAttempts_;
        noteRadioStep("rejoin/mode-AP-retry");
        WiFi.mode(WIFI_AP);
        modeWaitStartMs_ = millis();
        return;
      }
      noteRadioStep("rejoin/mode-AP-not-taken");
      rejoinStep_ = REJOIN_STEP_AP;
      return;

    case REJOIN_STEP_AP:

      noteRadioStep("rejoin/softAP");
      apRunning_ = false;
      startOwnAP();
      rejoinStep_ = REJOIN_STEP_RAISE;
      return;

    case REJOIN_STEP_RAISE:

      noteRadioStep("rejoin/mode-AP_STA");
      WiFi.mode(WIFI_AP_STA);
      rejoinStep_ = REJOIN_STEP_BEGIN;
      return;

    case REJOIN_STEP_BEGIN:
      rejoinStep_ = REJOIN_STEP_IDLE;
      if (!hasStoredWifi_) {
        connectingPending_ = false;
        startedAsAP = true;

        giveUpStep_ = GIVEUP_DISCONNECT;
        updateExtraInfo();
        return;
      }
      connectingPending_ = true;
      connectStartMs_ = millis();
      noteRadioStep("rejoin/begin");
      WiFi.begin(storedSsid_, storedPass_);
      FW_LOG_VERBOSE("[WIFICFG] STA begin issued for \"%s\"\n", storedSsid_);
      return;
  }
}

void WebServerComm::saveLastGoodRouter() {
  if (!hasStoredWifi_ || !storedSsid_[0]) return;
  if (strcmp(lastGoodSsid_, storedSsid_) == 0 &&
      strcmp(lastGoodPass_, storedPass_) == 0) {
    return;
  }
  strncpy(lastGoodSsid_, storedSsid_, ROUTER_SSID_LEN - 1);
  lastGoodSsid_[ROUTER_SSID_LEN - 1] = '\0';
  strncpy(lastGoodPass_, storedPass_, ROUTER_PASS_LEN - 1);
  lastGoodPass_[ROUTER_PASS_LEN - 1] = '\0';
  Preferences prefs;
  prefs.begin("botcfg", false);
  prefs.putString("last_ok_ssid", lastGoodSsid_);
  prefs.putString("last_ok_pass", lastGoodPass_);
  prefs.end();
  FW_LOG_VERBOSE("[WIFICFG] last-good router remembered: \"%s\"\n", lastGoodSsid_);
}

// Boot auto-join: last-switched router first, then first saved router,
// always behind a reachability scan so the own hotspot stays rock-solid
// while the router is absent. No-op when boot_autojoin is OFF.
void WebServerComm::armBootAutoJoin() {
  if (!bootAutojoin_) {
    FW_LOG_VERBOSE("[WIFICFG] boot auto-join disabled - staying on own hotspot\n");
    return;
  }

  if (!storedSsid_[0] && lastGoodSsid_[0]) {
    safe_strcpy(storedSsid_, lastGoodSsid_, sizeof(storedSsid_));
    safe_strcpy(storedPass_, lastGoodPass_, sizeof(storedPass_));
    hasStoredWifi_ = true;
    FW_LOG("[WIFICFG] boot: adopted last-good router \"%s\" (no stored)\n",
           storedSsid_);
  }

  if (!storedSsid_[0] && savedRouterCount_ > 0 && savedRouterSsid_[0][0]) {
    safe_strcpy(storedSsid_, savedRouterSsid_[0], sizeof(storedSsid_));
    safe_strcpy(storedPass_, savedRouterPass_[0], sizeof(storedPass_));
    hasStoredWifi_ = true;
    FW_LOG("[WIFICFG] boot: adopted first saved router \"%s\" (no stored/last-good)\n",
           storedSsid_);
  }
  if (!storedSsid_[0]) {
    FW_LOG("[WIFICFG] boot: no saved router found - staying on own hotspot\n");
    return;
  }
  hasStoredWifi_ = true;

  if (WiFi.status() == WL_CONNECTED &&
      strcmp(WiFi.SSID().c_str(), storedSsid_) == 0) {
    FW_LOG_VERBOSE("[WIFICFG] boot: already on \"%s\", no rejoin needed\n",
                   storedSsid_);
    return;
  }

  if (startBootReachabilityScan()) {
    FW_LOG("[WIFICFG] boot: checking whether \"%s\" is in range before joining\n",
           storedSsid_);
    return;
  }
  FW_LOG("[WIFICFG] boot: range check unavailable - joining \"%s\" directly\n",
         storedSsid_);

  rejoinNetwork();
}

void WebServerComm::stop() {
  crashRtcMark("wifi-stop");
  FW_LOG_VERBOSE("DBG: stop() called, serverRunning=%d\n", serverRunning ? 1 : 0);

  retryBeginPending_ = false;

  bootScanArmed_ = false;
  bootScanKicked_ = false;

  if (serverRunning) {
    server.stop();
    serverRunning = false;
    FW_LOG_VERBOSE("DBG: HTTP server stopped\n");
  }
  ws.close();
  ws.disconnect();
  FW_LOG_VERBOSE("DBG: WebSocket closed\n");

  stopMdns();
  WiFi.disconnect();

  WiFi.softAPdisconnect(true);

  {
    Preferences prefs;
    prefs.begin("botcfg", false);
    prefs.putBool("page_off", pageOff_);
    stampConfigWrite(prefs);
    prefs.end();
  }

  TRANSPORT_POWER_ENTER_CRITICAL();
  connectingPending_ = false;
  apRunning_ = false;

  apSuspended_ = false;
  otherLinkParked_ = false;
  apTxPowerLow_ = false;
  staConnectedAtMs_ = 0;
  startedAsAP = false;
  queueClear();
  TRANSPORT_POWER_EXIT_CRITICAL();

  FW_LOG_VERBOSE("Free heap after stop: %d\n", static_cast<int>(ESP.getFreeHeap()));
}

bool WebServerComm::isRunning() const { return serverRunning; }

bool WebServerComm::hasWsClients() { return ws.connectedClients() > 0; }

bool WebServerComm::broadcastDeferred() {
  return ESP.getFreeHeap() < STATUS_HEAP_FLOOR_BYTES;
}

bool WebServerComm::admitSecondLink() {
  const uint32_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < LINK_ADMISSION_FLOOR_BYTES) {
    if (!linkCapRefused_) {
      linkCapRefused_ = true;
      Serial.printf(
          "[LINKCAP] second link REFUSED - free heap %u < floor %u; incumbent "
          "link kept\n",
          static_cast<unsigned>(freeHeap),
          static_cast<unsigned>(LINK_ADMISSION_FLOOR_BYTES));

      crashLogEvent(CAR_EV_LINKCAP, 0, "link-admit");
    }
    return false;
  }
  return true;
}

int WebServerComm::linkCapCode() const {
  if (!(wifiEnabled_ && btEnabled_)) return 1;
  if (linkCapRefused_) return 0;

  if (apSuspended_ || otherLinkParked_) return 0;
  return ESP.getFreeHeap() >= LINK_ADMISSION_FLOOR_BYTES ? 1 : 0;
}

// 2026-12-14 (owner device test, ported from 2WD): Wi-Fi and Bluetooth are
// never used in parallel. suspendAP() only parks the beacon; the Wi-Fi driver
// and its heap stay up, so with Bluetooth serving the car still ran both
// radios (free heap ~27 kB, web layer starved) and a router join froze it.
// radioOffForBt() stops every join machine BEFORE the driver dies and marks
// the rejoin owed; radioOnAfterBt() puts the saved mode back and runs the
// owed rejoin through the normal step machine. The owner's Wi-Fi setting is
// never changed by either.
void WebServerComm::radioOffForBt() {
  if (radioDown_) return;
  rejoinStep_ = REJOIN_STEP_IDLE;
  giveUpStep_ = GIVEUP_IDLE;
  connectingPending_ = false;
  retryBeginPending_ = false;
  bootScanArmed_ = false;
  bootScanKicked_ = false;
  pendingRejoin_ = hasStoredWifi_ && !staGiveUpLogged_ &&
                   staRetryCount_<staRetryCap_;
  suspendAP();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  radioDown_ = true;
  Serial.printf("[LINK] Wi-Fi radio OFF - Bluetooth owns the link (free=%u)\n",
                static_cast<unsigned>(ESP.getFreeHeap()));
}

void WebServerComm::radioOnAfterBt() {
  if (!radioDown_) return;
  radioDown_ = false;
  if (!wifiEnabled_) return;
  WiFi.mode(WIFI_AP_STA);
  startOwnAP();
  // Restart the owed rejoin run from a clean backoff through the normal step
  // machine (it ends in WiFi.begin(storedSsid_, storedPass_)), never a bare
  // WiFi.begin(): the driver credentials are gone with the mode drop.
  if (pendingRejoin_ && hasStoredWifi_) {
    lastWifiRetryMs_ = millis();
    rejoinNetwork();
  } else {
    startedAsAP = true;
    WiFi.begin();
  }
  resumeAP();
  Serial.printf("[LINK] Wi-Fi radio ON - both methods offered (free=%u)\n",
                static_cast<unsigned>(ESP.getFreeHeap()));
}

void WebServerComm::suspendAP() {
  if (apSuspended_) return;
  apSuspended_ = true;
  servingParked_ = true;
  servingParkedAtMs_ = millis();
  if (serverRunning) {
    server.stop();
    serverRunning = false;
  }
  ws.close();
  ws.disconnect();
  stopMdns();
  WiFi.softAPdisconnect(true);
  TRANSPORT_POWER_ENTER_CRITICAL();
  apRunning_ = false;
  apTxPowerLow_ = false;
  TRANSPORT_POWER_EXIT_CRITICAL();
  queueClear();
  Serial.printf("[LINK] own AP parked - Bluetooth owns the link (free=%u)\n",
                static_cast<unsigned>(ESP.getFreeHeap()));
}

void WebServerComm::resumeAP() {
  if (!apSuspended_) return;
  apSuspended_ = false;
  servingParked_ = false;
  servingParkedAtMs_ = 0;

  // suspendAP() called WiFi.softAPdisconnect(true), which really stops the
  // hotspot (and drops the mode to STA). Re-opening only the web server left
  // the car with no Wi-Fi to reconnect to after a Bluetooth session. Put the
  // AP back before serving; startOwnAP() re-advertises mDNS too.
  if (wifiEnabled_) {
    WiFi.mode(WIFI_AP_STA);
    startOwnAP();
  }

  lastApRetryMs_ = millis() - AP_RETRY_INTERVAL_MS;
  if (!serverRunning) {
    server.begin();
    serverRunning = true;
    ws.begin();
  }
  // One line that answers "did the re-open really happen": the second Wi-Fi
  // connect fails if the beacon, the HTTP listener or the WS listener did not
  // come back, and the three are indistinguishable from the phone.
  Serial.printf("[LINK] own AP re-opened - both links offered again "
                "(ap=%d ip=%s http=%d wsClients=%d free=%u)\n",
                apIsUp() ? 1 : 0, WiFi.softAPIP().toString().c_str(),
                serverRunning ? 1 : 0, (int)ws.connectedClients(),
                static_cast<unsigned>(ESP.getFreeHeap()));
}

uint8_t WebServerComm::apStationCount() const { return WiFi.softAPgetStationNum(); }

bool WebServerComm::staJoinInProgress() const {
  // 2026-12-14 (ported from 2WD): while the radio is OFF for Bluetooth, an
  // owed router rejoin is NOT a live join. Reading it as one made arbitration
  // park Bluetooth ~1 s after every router-case connect, then rejoin, then
  // repeat. The owed rejoin still runs when the radio returns.
  if (radioDown_) return false;
  return connectingPending_ || retryBeginPending_ || pendingRejoin_ ||
         rejoinStep_ != REJOIN_STEP_IDLE || giveUpStep_ != GIVEUP_IDLE;
}

bool WebServerComm::apStationPresent() {
  if (!apRunning_) return false;
  // Ask the driver when the heap can afford it: the AP event flag alone goes
  // stale when a station disappears while the AP is being suspended, and a
  // stale "someone is on the hotspot" verdict then steals the link from
  // Bluetooth for good (the owner's "connects once, then never again").
  if (ESP.getFreeHeap() >= WIFI_API_HEAP_FLOOR_BYTES) {
    return WiFi.softAPgetStationNum() > 0;
  }
  return g_apStationSeen;
}

void WebServerComm::parkServingForBt() {
  if (servingParked_) return;
  servingParked_ = true;
  servingParkedAtMs_ = millis();
  if (serverRunning) {
    server.stop();
    serverRunning = false;
  }
  ws.close();
  ws.disconnect();
  stopMdns();
  Serial.printf("[LINK] BT live - HTTP/WS/mDNS parked, beacon kept (free=%u)\n",
                static_cast<unsigned>(ESP.getFreeHeap()));
}

void WebServerComm::restoreServingAfterBt() {
  if (!servingParked_) return;
  servingParked_ = false;
  servingParkedAtMs_ = 0;
  if (!wifiEnabled_ || apSuspended_) return;
  lastApRetryMs_ = millis() - AP_RETRY_INTERVAL_MS;
  if (!serverRunning) {
    server.begin();
    serverRunning = true;
    ws.begin();
  }
  if (!mdnsRunning_ && !mdnsPending_) startMdns();
  Serial.printf("[LINK] serving restored - page/WS back up (free=%u)\n",
                static_cast<unsigned>(ESP.getFreeHeap()));
}

bool WebServerComm::apIsUp() { return WiFi.softAPIP() != IPAddress(0, 0, 0, 0); }

bool WebServerComm::forceApUp() {
  if (!wifiEnabled_) return false;
  apSuspended_ = false;
  TRANSPORT_POWER_ENTER_CRITICAL();
  apRunning_ = false;
  TRANSPORT_POWER_EXIT_CRITICAL();
  WiFi.mode(WIFI_AP_STA);
  startOwnAP();
  if (!apIsUp()) return false;
  apRunning_ = true;
  if (!serverRunning) {
    server.begin();
    serverRunning = true;
  }
  ws.begin();
  apName_ = String(WIFI_AP_NAME);
  return true;
}

bool WebServerComm::isStaJoined() const { return WiFi.status() == WL_CONNECTED; }

void WebServerComm::joinedSsid(char* out, size_t outLen) const {
  if (!out || outLen == 0) return;
  out[0] = '\0';
  if (WiFi.status() == WL_CONNECTED) {
    WiFi.SSID().toCharArray(out, outLen);
    if (out[0]) return;
  }
  if (apRunning_) safe_strcpy(out, apName_.c_str(), outLen);
}

void WebServerComm::handle() {
  crashRtcMark("web");

  // Wi-Fi driver budget. With Bluetooth live (classic BT ~104 kB) and the own
  // softAP up (~58 kB) the car sits at ~20 kB free, and esp_wifi cannot even
  // post to its own task there: "failed to post wifi task" repeats, "fail to
  // alloc timer, type=9" follows, and the car panics with LoadProhibited
  // (3.0.16, crash=6, phase 'wifi-scan'). Below the floor the car therefore
  // makes NO Wi-Fi API call at all - the beacon needs no heap and stays up.
  // Hysteresis: enter below WIFI_API_HEAP_FLOOR_BYTES, leave only above
  // WIFI_API_HEAP_RESUME_BYTES. Without the band the heap bouncing
  // 20.2<->22.7 kB (BT advertise cycling) produced 432 frozen/resumed pairs
  // in one device test and re-parked/reopened the serving stack every pass.
  static bool wifiApiFrozen = false;
  const unsigned freeHeapNow = ESP.getFreeHeap();
  // A phone on the hotspot must find serving UP: it dials HTTP/WS right
  // after associating, and below the floor apStationPresent() reads only
  // the AP event flag (no driver call), so this poll is heap-safe. While
  // a station is present the freeze must neither enter nor hold - serving
  // at ~20 kB is the state that always served the page; parking again on
  // heap alone made the listener flap every park-hold cycle (measured
  // 2026-12-12: 4 frozen/restored pairs in 20 s, phone dials missed).
  const bool stationNow = apStationPresent();
  static bool stationWasPresent = false;
  if (stationNow != stationWasPresent) {
    stationWasPresent = stationNow;
    FW_LOG("[WIFI] AP station %s (free=%u)\n", stationNow ? "joined" : "left",
           freeHeapNow);
  }
  if (!wifiApiFrozen && !stationNow && freeHeapNow < WIFI_API_HEAP_FLOOR_BYTES) {
    wifiApiFrozen = true;
    FW_LOG("[WIFI] API frozen: free=%u < floor=%u (beacon only until heap returns)\n",
           freeHeapNow, static_cast<unsigned>(WIFI_API_HEAP_FLOOR_BYTES));
    // Freeing the serving stack buys ~7 kB (19.9 kB -> 27.4 kB); with the AP
    // suspended while Bluetooth runs this path is a last-resort guard only.
    parkServingForBt();
  } else if (wifiApiFrozen &&
             (stationNow ||
              ((freeHeapNow >= WIFI_API_HEAP_RESUME_BYTES &&
                (millis() - servingParkedAtMs_) >= WIFI_API_PARK_MIN_MS) ||
               (millis() - servingParkedAtMs_) >= WIFI_API_PARK_MAX_MS))) {
    wifiApiFrozen = false;
    FW_LOG("[WIFI] API resumed: free=%u\n", freeHeapNow);
    // The park above (or suspendAP) stopped the listeners; bring serving
    // back on this same edge, or the page/WS stay dead until some other
    // path happens to restore them.
    if (servingParked_ && !apSuspended_) restoreServingAfterBt();
  }
  const bool wifiApiOk = !wifiApiFrozen;

  if (wifiApiOk && serverRunning) server.handleClient();

  esp_task_wdt_reset();
  if (wifiApiOk) ws.loop();

  if (wifiApiOk) updateApPowerPolicy();

  if (pendingModeBuf[0] != '\0') {
    unsigned long now = millis();
    if (now - pendingModeAtMs >= 200) {
      pendingModeBuf[0] = '\0';
      pendingModeAtMs = 0;
    }
  }

  // STA-join watchdog (2026-12-12 device test: the router join vanished
  // after rejoin/begin with no timeout, retry or give-up line ever printed).
  // Root cause: the whole resolve/timeout/retry block below sat inside
  // `if (wifiApiOk)`, and once Bluetooth came up mid-join the heap fell
  // under the freeze floor, so the block never ran again - the join stayed
  // "in progress" forever, silently. The block now runs whenever the web
  // layer is up; the freeze still gates the allocating serving stack
  // (server.handleClient / ws.loop / AP power policy / scans), but
  // resolving a join that was already begun is only a status poll plus
  // bookkeeping, and a driver that has already begun its association
  // either connects or times out regardless of our heap.
  {
    crashRtcMark("wifi-rejoin");
    advanceRejoinStep();

  crashRtcMark("wifi-scan");
  runScanIfDue();
  collectScanIfDone();

  serviceBootReachabilityScan();

  if (retryBeginPending_) {
    retryBeginPending_ = false;
    connectingPending_ = true;
    connectStartMs_ = millis();
    noteRadioStep("retry/begin");
    WiFi.begin(storedSsid_, storedPass_);
  } else if (connectingPending_) {
    if (WiFi.status() == WL_CONNECTED) {
      connectingPending_ = false;
      pendingRejoin_ = false;
      startedAsAP = false;
      rejoinFromRouter_ = false;

      // Budget resets on success, so the SECOND drop reconnects too.
      staRetryCount_ = 0;
      staGiveUpLogged_ = false;
      staRetryDeferLogged_ = false;
      Serial.printf("WiFi connected, IP: %s\n", WiFi.localIP().toString().c_str());
      updateExtraInfo();

      saveLastGoodRouter();

      startMdns();

      staTimeoutMs_ = WIFI_STA_TIMEOUT_MS;
      staRetryCap_ = STA_MAX_RETRIES;
      if (modeManager) modeManager->sendState();
      if (modeManager) modeManager->resetFailsafe();
    } else if (millis() - connectStartMs_ > staTimeoutMs_) {
      connectingPending_ = false;

      startedAsAP = true;

      if (hasStoredWifi_) {

        pendingRejoin_ = true;

        lastWifiRetryMs_ = 0;
        Serial.println("WiFi STA: first attempt timed out - retrying");
      } else {

        pendingRejoin_ = false;
        Serial.println("WiFi STA failed, own AP is the network");
      }
      updateExtraInfo();

      if (modeManager) modeManager->sendState();
    }
  } else if (pendingRejoin_ || (!startedAsAP && WiFi.status() != WL_CONNECTED)) {

    unsigned long now = millis();
    if (hasStoredWifi_ && staRetryCount_ < staRetryCap_) {
      if (now - lastWifiRetryMs_ >= WIFI_RETRY_INTERVAL_MS) {

        if (ESP.getFreeHeap() < STA_RETRY_HEAP_FLOOR_BYTES) {
          if (!staRetryDeferLogged_) {
            staRetryDeferLogged_ = true;
            FW_LOG("[REJOIN] retry deferred: low heap (free=%u floor=%u)\n",
                   static_cast<unsigned>(ESP.getFreeHeap()),
                   static_cast<unsigned>(STA_RETRY_HEAP_FLOOR_BYTES));
          }
        } else {
        staRetryDeferLogged_ = false;
        lastWifiRetryMs_ = now;
        staRetryCount_++;

        noteRadioStep("retry/disconnect");
        WiFi.disconnect();
        retryBeginPending_ = true;
        }
      }
    } else if (hasStoredWifi_ && !staGiveUpLogged_) {

      staGiveUpLogged_ = true;
      startedAsAP = true;
      rejoinFromRouter_ = false;
      giveUpStep_ = GIVEUP_DISCONNECT;
      updateExtraInfo();

      if (modeManager) modeManager->sendState();
    }
  }

  giveUpStepMachine();
  }  // STA resolve/timeout/retry/give-up block (watchdog note above)

  {
    const unsigned long nowMs = millis();
    if (wifiApiOk && mdnsPending_ && !staBusy() &&
        nowMs - lastMdnsRetryMs_ >= MDNS_RETRY_INTERVAL_MS) {
      lastMdnsRetryMs_ = nowMs;
      startMdns();
    }
  }

  {
    static unsigned long lastApHealthMs = 0;
    const unsigned long apHealthNow = millis();
    if (wifiApiOk && wifiEnabled_ && apRunning_ && !staBusy() &&
        apHealthNow - lastApHealthMs >= AP_HEALTH_INTERVAL_MS) {
      lastApHealthMs = apHealthNow;
      if (WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) {
        TRANSPORT_POWER_ENTER_CRITICAL();
        apRunning_ = false;
        TRANSPORT_POWER_EXIT_CRITICAL();
        lastApRetryMs_ = apHealthNow - AP_RETRY_INTERVAL_MS;
        FW_LOG("WARN: own AP netif is down while apRunning_ - re-arming\n");
      }
    }
  }

  {
    const unsigned long apNow = millis();

    if (wifiEnabled_ && !apRunning_ && !apSuspended_ && wifiApiOk &&
        apNow - lastApRetryMs_ >= AP_RETRY_INTERVAL_MS) {

      if (staBusy()) {
        lastApRetryMs_ = apNow;
      } else {
        lastApRetryMs_ = apNow;
        startOwnAP();
      }
    }
  }

  if (wifiApiOk && apTxPowerLow_ && millis() > WIFI_BOOT_SETTLE_MS) {
    apTxPowerLow_ = false;
    WiFi.setTxPower(WIFI_POWER_17dBm);
  }

  static unsigned long lastExtraMs = 0;
  const unsigned long EXTRA_INTERVAL = 500;
  unsigned long now = millis();
  if (wifiApiOk && now - lastExtraMs >= EXTRA_INTERVAL) {
    lastExtraMs = now;
    updateExtraInfo();
  }

  static unsigned long lastStatusMs = 0;
  const unsigned long STATUS_INTERVAL = 1000;
  if (wifiApiOk && now - lastStatusMs >= STATUS_INTERVAL) {
    lastStatusMs = now;

    broadcastStatus();
    FW_LOG_VERBOSE("Free heap: %d\n", static_cast<int>(ESP.getFreeHeap()));
  }
}

void WebServerComm::setModeManager(ModeManager* mm) { modeManager = mm; }

bool WebServerComm::queuePush(const char* s) {
  if (!s) return false;
  if (cmdCount >= CMD_QUEUE_LEN) return false;
  size_t n = strlen(s);
  if (n >= CMD_BUF_LEN - 2) return false;
  strncpy(cmdQueue[cmdTail], s, CMD_BUF_LEN - 2);
  cmdQueue[cmdTail][CMD_BUF_LEN - 2] = '\0';
  size_t len = strlen(cmdQueue[cmdTail]);
  cmdQueue[cmdTail][len] = '\n';
  cmdQueue[cmdTail][len + 1] = '\0';
  cmdTail = (cmdTail + 1) % CMD_QUEUE_LEN;
  cmdCount++;
  return true;
}

bool WebServerComm::queuePopChar(char* out) {
  if (cmdCount == 0) return false;
  char* cur = cmdQueue[cmdHead];
  if (cur[readPos] == '\0') {
    cmdQueue[cmdHead][0] = '\0';
    cmdHead = (cmdHead + 1) % CMD_QUEUE_LEN;
    cmdCount--;
    readPos = 0;
    return queuePopChar(out);
  }
  *out = cur[readPos++];
  return true;
}

void WebServerComm::queueClear() {
  for (size_t i = 0; i < CMD_QUEUE_LEN; ++i) cmdQueue[i][0] = '\0';
  cmdHead = cmdTail = cmdCount = 0;
  readPos = 0;
}

size_t WebServerComm::available() { return cmdCount > 0 ? 1 : 0; }

int WebServerComm::read() {
  char c;
  if (!queuePopChar(&c)) return -1;
  return static_cast<int>(c);
}

size_t WebServerComm::readBytes(char* buf, size_t len, unsigned long timeoutMs) {
  if (!buf || len == 0) return 0;
  size_t idx = 0;
  unsigned long start = millis();
  while (idx < len) {
    int v = read();
    if (v < 0) {
      if (timeoutMs == 0) break;
      if (millis() - start >= timeoutMs) break;
      yield();
      continue;
    }
    buf[idx++] = static_cast<char>(v);
    if (buf[idx - 1] == '\n') break;
  }
  if (idx < len) buf[idx] = '\0';
  return idx;
}

int WebServerComm::peek() {
  if (cmdCount == 0) return -1;
  char* cur = cmdQueue[cmdHead];
  if (!cur) return -1;
  if (cur[readPos] == '\0') return -1;
  return static_cast<int>(cur[readPos]);
}

size_t WebServerComm::write(const char* buf, size_t len) {
  if (!buf || len == 0) return 0;

  esp_task_wdt_reset();
  ws.broadcastTXT(buf, len);
  return len;
}

bool WebServerComm::send(const char* msg) {
  if (!msg || !serverRunning) return false;
  server.sendContent(msg);
  return true;
}

void WebServerComm::flush() {}

// Link truth for failsafe/link-loss: live WS client or STA association,
// plus a 2 s grace window after the last live instant. During a deliberate
// rejoin from a router this stays true, so transport switches never wipe
// held drive state ("data resets to default on reconnect").
bool WebServerComm::connected() {
  bool live = false;
  if (ws.connectedClients() > 0) live = true;
  if (WiFi.status() == WL_CONNECTED) live = true;

  if (rejoinFromRouter_ && (rejoinStep_ != REJOIN_STEP_IDLE || connectingPending_ ||
                            retryBeginPending_ || pendingRejoin_)) {
    live = true;
  }
  if (live) {
    lastLinkUpMs_ = millis();
    return true;
  }

  if (lastLinkUpMs_ != 0 && (millis() - lastLinkUpMs_) < 2000ul) {
    return true;
  }
  return false;
}

static void formatIp(char* buf, size_t bufLen, const IPAddress& ip) {
  if (!buf || bufLen == 0) return;
  snprintf(buf, bufLen, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

void WebServerComm::currentIp(char* buf, size_t bufLen) {
  if (!buf || bufLen == 0) return;
  buf[0] = '\0';
  if (WiFi.status() == WL_CONNECTED) {
    formatIp(buf, bufLen, WiFi.localIP());
  } else if (apRunning_) {

    formatIp(buf, bufLen, WiFi.softAPIP());
  }
}

void WebServerComm::startMdns() {

  if (staBusy()) {
    mdnsPending_ = true;
    noteRadioStep("defer-mdns/sta-busy");
    return;
  }
  mdnsPending_ = false;

  MDNS.end();
  if (MDNS.begin(MDNS_HOSTNAME) == 0) {

    FW_LOG("[MDNS] unavailable on this network\n");
    return;
  }

  MDNS.addService("http", "tcp", 80);
  MDNS.addService("ws", "tcp", 81);

  MDNS.setInstanceName(apName_.length() ? apName_.c_str() : MDNS_HOSTNAME);
  mdnsRunning_ = true;
  FW_LOG("[MDNS] advertising %s.local (http:80 ws:81)\n", MDNS_HOSTNAME);
}

void WebServerComm::stopMdns() {
  if (!mdnsRunning_) return;
  MDNS.end();
  mdnsRunning_ = false;
  FW_LOG("[MDNS] stopped\n");
}
void WebServerComm::updateExtraInfo() {
  if (!modeManager) return;
  char extra[128];

  constexpr uint32_t BOOT_JOIN_QUIET_MS = 15000;
  if (bootJoinStartMs_ == 0) bootJoinStartMs_ = millis();

  if (bootJoinPending_ && (WiFi.status() == WL_CONNECTED || !bootAutojoin_ ||
                           (millis() - bootJoinStartMs_) > BOOT_JOIN_QUIET_MS)) {

    bootJoinPending_ = false;
  }

  constexpr uint32_t SWITCH_QUIET_MS = 20000;
  if (switchStartMs_ != 0) {
    const uint32_t switchElapsed = millis() - switchStartMs_;
    char joinedNow[33] = "";
    joinedSsid(joinedNow, sizeof(joinedNow));
    if (switchElapsed >= SWITCH_QUIET_MS || !hasStoredWifi_ ||
        storedSsid_[0] == '\0' || strcmp(joinedNow, storedSsid_) == 0) {
      switchStartMs_ = 0;
    } else {
      char switching[72];
      snprintf(switching, sizeof(switching), "AP:%s,switching %lus",
               storedSsid_, static_cast<unsigned long>(switchElapsed / 1000u));
      modeManager->setExtraInfo(switching);
      return;
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    int rssi = WiFi.RSSI();
    int pct = map(constrain(rssi, -100, -50), -100, -50, 0, 100);
    char ipStr[32];
    formatIp(ipStr, sizeof(ipStr), WiFi.localIP());

    snprintf(extra, sizeof(extra), "%d,%ddBm,%s,%s", pct, rssi, ipStr,
             WiFi.SSID().c_str());
  } else if (apRunning_ && bootJoinPending_ && hasStoredWifi_ && bootAutojoin_) {

    snprintf(extra, sizeof(extra), "AP:%s,joining %lus", storedSsid_,
             static_cast<unsigned long>((millis() - bootJoinStartMs_) / 1000u));
  } else if (apRunning_) {

    char ipStr[32];
    formatIp(ipStr, sizeof(ipStr), WiFi.softAPIP());

    snprintf(extra, sizeof(extra), "AP:%s,%s", apName_.c_str(), ipStr);
  } else {
    extra[0] = '\0';
  }
  modeManager->setExtraInfo(extra);
}

void WebServerComm::refreshExtraInfo() { updateExtraInfo(); }

void WebServerComm::setupWebSocket() {
  instanceForWs = this;
  ws.onEvent([](uint8_t num, WStype_t type, uint8_t * payload, size_t length) {
    if (instanceForWs) instanceForWs->handleWebSocketEvent(num, type, payload, length);
  });

  ws.enableHeartbeat(WS_HEARTBEAT_PING_MS, WS_HEARTBEAT_PONG_TIMEOUT_MS,
                     WS_HEARTBEAT_DROP_AFTER);
}

void WebServerComm::handleWebSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length) {
  crashRtcMark("ws-evt");
  if (type == WStype_TEXT && payload && length > 0) {
    char msg[128];
    const size_t copyLen = (length < sizeof(msg) - 1) ? length : sizeof(msg) - 1;
    strncpy(msg, (char*)payload, copyLen);
    msg[copyLen] = '\0';

    size_t mlen = strlen(msg);
    while (mlen > 0 && (msg[mlen - 1] == '\n' || msg[mlen - 1] == '\r')) {
      msg[--mlen] = '\0';
    }
if (mlen == 0) return;

    queuePush(msg);

    if (strncasecmp(msg, "REQ_STATE", 9) == 0) {
      broadcastStatus();
      return;
    }

    if (strncasecmp(msg, "REQ_NETW", 8) == 0) {
      broadcastStatus();
      return;
    }

    char ack[128];
    char safe[96];
    redactForAck(msg, safe, sizeof(safe));
    snprintf(ack, sizeof(ack), "{\"ok\":true,\"cmd\":\"%s\"}", safe);
    ws.sendTXT(num, ack);
  }
}

void WebServerComm::redactForAck(const char* cmd, char* out, size_t outLen) {
  if (!cmd || !out || outLen == 0) return;
  out[0] = '\0';
  if (!cmd) return;

  const char* semi = strchr(cmd, ';');
  if (!semi) {
    snprintf(out, outLen, "%s", cmd);
    return;
  }
  size_t headLen = static_cast<size_t>(semi - cmd);
  const char* tail = semi + 1;
  const char* semi2 = strchr(tail, ';');
  size_t keep = semi2 ? static_cast<size_t>(semi2 - tail) : strlen(tail);
  snprintf(out, outLen, "%.*s;%.*s", static_cast<int>(headLen), cmd,
           static_cast<int>(keep), tail);
}

void WebServerComm::broadcastStatus() {
  if (!modeManager) return;

  if (broadcastDeferred()) {
    if (statusDeferSinceMs_ == 0) statusDeferSinceMs_ = millis();
    if (millis() - statusDeferSinceMs_ < STATUS_HEAP_DEFER_MAX_MS) {
      if (!statusDeferStreak_) {
        statusDeferStreak_ = true;
        FW_LOG("[HEAP] status broadcast deferred (free=%u, floor=%u)\n",
               static_cast<unsigned>(ESP.getFreeHeap()),
               static_cast<unsigned>(STATUS_HEAP_FLOOR_BYTES));

        crashLogEvent(CAR_EV_LOWHEAP, 0, "status-defer");
      }
      return;
    }
    statusDeferSinceMs_ = 0;
  }
  if (statusDeferStreak_) {
    statusDeferStreak_ = false;
    FW_LOG("[HEAP] status broadcast resumed (free=%u)\n",
           static_cast<unsigned>(ESP.getFreeHeap()));
  }

  if (!hasWsClients()) return;

  static char buf[3584];
  buildStatusJson(buf, sizeof(buf));

  esp_task_wdt_reset();
  ws.broadcastTXT(buf);
}

void WebServerComm::armHttpGuard() {

  NetworkClient& c = server.client();
  c.setNoDelay(true);
  c.setTimeout(HTTP_WRITE_TIMEOUT_MS);
}

void WebServerComm::serveRootBounded() {
  armHttpGuard();

  if (pageOff_) {
    serveGhostPage();
    return;
  }

  crashLogPhase("http-root");

  uint8_t stallRetries = 0;
  const size_t pageLen = strlen_P(PAGE_HTML);
  server.setContentLength(pageLen);
  server.send(200, "text/html; charset=utf-8", "");
  NetworkClient& c = server.client();
  const unsigned long start = millis();
  size_t off = 0;
  char chunk[512];
  while (off < pageLen) {

    if (millis() - start > HTTP_BODY_BUDGET_MS) {
      FW_LOG("[HTTP] root page aborted (client too slow): %u/%u bytes\n",
             static_cast<unsigned>(off), static_cast<unsigned>(pageLen));
      break;
    }
    if (!c.connected()) break;
    const size_t n = (pageLen - off < sizeof(chunk)) ? (pageLen - off) : sizeof(chunk);
    memcpy_P(chunk, PAGE_HTML + off, n);
    const size_t w = c.write((const uint8_t*)chunk, n);

    esp_task_wdt_reset();
    if (w == 0) {

      stallRetries++;
      const unsigned long gapStart = millis();
      while (millis() - gapStart < HTTP_WRITE_RETRY_GAP_MS) {
        esp_task_wdt_reset();
        delay(1);
      }

      if (stallRetries >= HTTP_STALL_ABORT_AFTER) {
        FW_LOG("[HTTP] root page paused (no client progress after %u attempts)\n",
               static_cast<unsigned>(stallRetries));
        break;
      }
      continue;
    }
    stallRetries = 0;
    off += w;

    esp_task_wdt_reset();

    if (pageServerMustBeHeld()) {
      FW_LOG("[PAGE] heap gate flipped on mid-serve; aborting page\n");
      c.stop();
      return;
    }
  }

  if (off < pageLen && c.connected()) {

    c.stop();
  }
}

void WebServerComm::handleRoot() {

  static bool heapwPageLogged = false;
  if (!heapwPageLogged) {
    heapWaterfall(HEAPW_STAGE_PAGE);
    heapwPageLogged = true;
  }
  FW_LOG_VERBOSE("DBG: HTTP GET / received\n");

  if (pageOff_ || pageServerMustBeHeld()) {
    serveGhostPage();
    return;
  }
  serveRootBounded();
}
void WebServerComm::handleMove(const char* cmd) {
  armHttpGuard();

  if (modeManager) {
    queuePush(cmd);
  }

  char out[128];
  char safe[96];
  redactForAck(cmd, safe, sizeof(safe));
  snprintf(out, sizeof(out), "{\"ok\":true,\"cmd\":\"%s\"}", safe);
  server.send(200, "application/json", out);
  ws.broadcastTXT(out);
}

void WebServerComm::handleSpeed() {
  armHttpGuard();
  String sval = server.arg("val");
  if (sval.length() == 0) {
    server.send(400, "application/json", "{\"ok\":false,\"message\":\"missing val\"}");
    return;
  }
  int requested = sval.toInt();
  int speed = constrain(requested, static_cast<int>(MIN_SPEED), static_cast<int>(MAX_SPEED));

  char buf[32];
  snprintf(buf, sizeof(buf), "#%d", speed);
  queuePush(buf);
  char out[128];
  snprintf(out, sizeof(out), "{\"ok\":true,\"speed\":%d}", speed);
  server.send(200, "application/json", out);
  ws.broadcastTXT(out);
}

void WebServerComm::handleMode() {
  armHttpGuard();
  String sval = server.arg("val");
  if (sval.length() == 0) {
    server.send(400, "application/json", "{\"ok\":false,\"message\":\"missing val\"}");
    return;
  }
  const char* val = sval.c_str();
  if (modeManager) modeManager->setModeFromString(val);
  strncpy(pendingModeBuf, val, sizeof(pendingModeBuf) - 1);
  pendingModeBuf[sizeof(pendingModeBuf) - 1] = '\0';
  pendingModeAtMs = millis();
  char out[256];
  snprintf(out, sizeof(out), "{\"ok\":true,\"mode\":\"%s\"}", val);
  server.send(200, "application/json", out);
  ws.broadcastTXT(out);
}

void WebServerComm::handleStatus() {
  armHttpGuard();

  static char buf[3584];
  buildStatusJson(buf, sizeof(buf));
  server.send(200, "application/json", buf);
}

void WebServerComm::handleNotFound() {
  FW_LOG_VERBOSE("DBG: HTTP NotFound for URI: %s\n", server.uri().c_str());
  armHttpGuard();
  server.send(404, "text/plain", "Not found");
}

static void teleSurfaceField(const char* surface, uint8_t idx,
                             char* out, size_t dstSize) {
  if (!out || dstSize == 0) return;
  out[0] = '\0';
  if (!surface) return;
  const char* p = surface;
  for (uint8_t i = 0; i < idx; ++i) {
    p = strchr(p, ',');
    if (!p) return;
    ++p;
  }
  const char* end = strchr(p, ',');
  size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
  if (len >= dstSize) len = dstSize - 1;
  memcpy(out, p, len);
  out[len] = '\0';
}

static const uint8_t TELE_FREQ_FIELD = 2;
static const uint8_t TELE_VYSE_FIELD = 4;

void WebServerComm::buildStatusJson(char* buf, size_t bufLen) {
  if (!buf || bufLen == 0) return;

  const char* modeToken = modeManager ? modeManager->getModeToken() : "N/A";
  const char* modeName  = modeManager ? modeManager->getModeString() : "N/A";
  bool conn = modeManager ? modeManager->isConnectedNowPublic() : false;
  char statusWord[24] = "Stopped";

  if (modeManager) modeManager->getStatusWord(statusWord, sizeof(statusWord));
  char ipStr[32] = "";
  int rssi = 0, pct = 0;
  if (WiFi.status() == WL_CONNECTED) {
    formatIp(ipStr, sizeof(ipStr), WiFi.localIP());
    rssi = WiFi.RSSI();
    pct = map(constrain(rssi, -100, -50), -100, -50, 0, 100);
  } else if (apRunning_) {

    formatIp(ipStr, sizeof(ipStr), WiFi.softAPIP());
  }

  char stationIp[16] = "";
  char apIp[16] = "";
  char bcastIp[16] = "";
  char subnetMask[16] = "";
  if (WiFi.status() == WL_CONNECTED) {
    formatIp(stationIp, sizeof(stationIp), WiFi.localIP());

    {
      IPAddress ipA = WiFi.localIP(), maskA = WiFi.subnetMask();
      IPAddress bcA(ipA[0] | (uint8_t)~maskA[0], ipA[1] | (uint8_t)~maskA[1],
                    ipA[2] | (uint8_t)~maskA[2], ipA[3] | (uint8_t)~maskA[3]);
      formatIp(bcastIp, sizeof(bcastIp), bcA);
      formatIp(subnetMask, sizeof(subnetMask), maskA);
    }
  }
  if (apRunning_) {
    formatIp(apIp, sizeof(apIp), WiFi.softAPIP());
    formatIp(bcastIp, sizeof(bcastIp), WiFi.softAPBroadcastIP());
    formatIp(subnetMask, sizeof(subnetMask), WiFi.softAPSubnetMask());
  }
  int speed = modeManager ? modeManager->getSpeed() : static_cast<int>(MIN_SPEED);
  unsigned long uptime = millis();
  size_t free_heap = ESP.getFreeHeap();

  const bool stubMode = modeManager ? modeManager->isCurrentModeStub() : false;

  char caps[128] = "";
  if (modeManager) modeManager->buildCapsMap(caps, sizeof(caps));

  char freqBuf[16];
  char vyseBuf[8];
  teleSurfaceField(CONFIG_TELEMETRY_PARAMETERS, TELE_FREQ_FIELD, freqBuf,
                   sizeof(freqBuf));
  teleSurfaceField(CONFIG_TELEMETRY_PARAMETERS, TELE_VYSE_FIELD, vyseBuf,
                   sizeof(vyseBuf));

  char joinedSsidStr[33] = "";
  joinedSsid(joinedSsidStr, sizeof(joinedSsidStr));
  const char* ssidOut = joinedSsidStr;
  const char* wantOut =
    (hasStoredWifi_ && strcmp(joinedSsidStr, storedSsid_) != 0) ? storedSsid_ : "";
  const char* apOut = apName_.length() > 0 ? apName_.c_str() : "";

  char networks[260] = "";
  buildNetworksJson(networks, sizeof(networks));

  char scanJson[1856] = "";
  buildScanJson(scanJson, sizeof(scanJson));

  char boardId[8] = "";
  boardIdHex(boardId, sizeof(boardId));

  const CrashInfo& ci = crashLogInfo();
snprintf(buf, bufLen,
     "{"
       "\"status\":\"%s\","
       "\"mode\":\"%s\","
       "\"mode_name\":\"%s\","
       "\"stub\":%s,"
       "\"caps\":\"%s\","
       "\"connected\":%s,"
       "\"ip\":\"%s\","
       "\"station_ip\":\"%s\","
       "\"ap_ip\":\"%s\","
       "\"broadcast_ip\":\"%s\","
       "\"subnet\":\"%s\","
       "\"rssi\":%d,"
       "\"signal\":%d,"
       "\"uptime_ms\":%lu,"
       "\"free_heap\":%u,"
       "\"reset_reason\":\"%s\","
       "\"boot_count\":%lu,"
       "\"crash_count\":%lu,"
       "\"last_crash_phase\":\"%s\","
       "\"last_crash_heap\":%lu,"
       "\"last_crash_heap_at_crash\":%lu,"
       "\"last_crash_heap_min\":%lu,"
       "\"last_crash_task\":\"%s\","
       "\"last_crash_millis\":%lu,"
       "\"live_min_heap\":%u,"
       "\"phase\":\"%s\","
       "\"speed\":%d,"
       "\"trim\":%d,"
       "\"min_speed\":%d,"
       "\"max_speed\":%d,"
       "\"ssid\":\"%s\","
       "\"want\":\"%s\","
       "\"ap\":\"%s\","

       "\"project\":\"%s\","
       "\"id\":\"%s\","
       "\"fw\":\"%s\","
       "\"networks\":[%s],"
       "\"scan\":%s,"
       "\"tele_params\":\"freq=%s, vyse=%s\","
       "\"wifi_enabled\":%s,"
       "\"bt_enabled\":%s,"
       "\"boot_autojoin\":%s,"

       "\"link_owner\":\"%s\","
       "\"link_cap\":%d,"
       "\"page_on\":%d,"
       "\"event_log_count\":%lu"
     "}",
     statusWord,
     modeToken,
     modeName,
     stubMode ? "true" : "false",
     caps,
     conn ? "true" : "false",
      ipStr,
      stationIp,
      apIp,
      bcastIp,
      subnetMask,
      rssi,
      pct,
      uptime,
      static_cast<unsigned int>(free_heap),
      ci.label,
      static_cast<unsigned long>(ci.bootCount),
      static_cast<unsigned long>(ci.crashCount),
      ci.phase,
      static_cast<unsigned long>(ci.heapAtBoot),
      static_cast<unsigned long>(ci.heapAtCrash),
      static_cast<unsigned long>(ci.minHeap),
      ci.task,
      static_cast<unsigned long>(ci.millisAtCrash),
      static_cast<unsigned int>(crashLogMinHeap()),
      crashLogLivePhase(),
      speed,
      static_cast<int>(modeManager ? modeManager->getTrim() : 0),
      static_cast<int>(MIN_SPEED),
      static_cast<int>(MAX_SPEED),
      ssidOut,
      wantOut,
      apOut,
      FW_PROJECT,
      boardId,
      FW_VERSION,
      networks,
      scanJson,

      freqBuf,
      vyseBuf,
      wifiEnabled_ ? "true" : "false",
      btEnabled_ ? "true" : "false",
      bootAutojoin_ ? "true" : "false",
      apSuspended_ ? "bt" : (otherLinkParked_ ? "wifi" : "both"),
      linkCapCode(),

      (pageServerIsOn() && wifiEnabled_) ? 1 : 0,

      static_cast<unsigned long>(carLogCount())
  );
}
