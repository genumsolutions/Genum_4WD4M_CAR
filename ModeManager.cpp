// ModeManager.cpp - mode engine implementation, single command parser.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "ModeManager.h"
#include "WebServerComm.h"
#include "ParamsStore.h"
#include "CrashLog.h"
#include "MotorControl.h"
#include "OledDisplay.h"
#include <Arduino.h>
#include <WiFi.h>
#include <string.h>
#include <ctype.h>
#include "Config.h"
#include "TwoWD1M.h"

static uint32_t defaultNow() { return millis(); }

static TwoWD1M g_2wd1mHandler;

const ModeManager::ModeEntry ModeManager::MODE_REGISTRY[ModeManager::MODE_COUNT] = {

  { Mode::BT,      "4WD4M",   "4WD4M",            false, false, true,  ModeAvail::LIVE, true  },
  { Mode::PATH,    "PATH",    "PATH",             false, true,  false, ModeAvail::CS,   false },
  { Mode::OBS_US,  "OBS_US",  "OBSTACLE(US)",     false, true,  false, ModeAvail::CS,   false },
  { Mode::OBS_IR,  "OBS_IR",  "OBSTACLE(IR)",     false, true,  false, ModeAvail::CS,   false },
  { Mode::MANUAL,  "MAN",     "MANUAL (RF)",      false, false, true,  ModeAvail::CS,   false },
  { Mode::AUTO,    "AUTO",    "AUTONOMOUS",       false, true,  false, ModeAvail::CS,   true  },
  { Mode::M2WD1M,  "2WD1M",   "2WD1M",            true,  false, true,  ModeAvail::CS,   true  },
};

const ModeManager::ModeEntry& ModeManager::registryFor(Mode m) {
  for (int i = 0; i < MODE_COUNT; ++i) {
    if (MODE_REGISTRY[i].mode == m) return MODE_REGISTRY[i];
  }
  return MODE_REGISTRY[0];
}

const char* ModeManager::modeToCommandToken(Mode m) {
  return registryFor(m).token;
}

const char* ModeManager::getModeToken() const {
  return registryFor(currentMode_).token;
}

void ModeManager::buildCapsMap(char* buf, size_t bufLen) const {
  if (!buf || bufLen == 0) return;
  buf[0] = '\0';
  size_t used = 0;
  for (int i = 0; i < MODE_COUNT; ++i) {
    const ModeEntry& e = MODE_REGISTRY[i];
    const char* state = (e.avail == ModeAvail::LIVE) ? "LIVE"
                      : (e.avail == ModeAvail::WIP)  ? "WIP"
                                                     : "CS";
    int n = snprintf(buf + used, bufLen - used, "%s:%s;", e.token, state);
    if (n < 0 || static_cast<size_t>(n) >= bufLen - used) {
      buf[used] = '\0';
      return;
    }
    used += static_cast<size_t>(n);
  }
  if (used > 0) buf[used - 1] = '\0';
}

static void whitelistedStatus(const char* raw, char* out, size_t outLen) {
  static const char* const kAllowed[] = { "Forward", "Backward", "Left", "Right", "Stopped" };
  if (raw && raw[0]) {
    for (const char* a : kAllowed) {
      if (strncasecmp(raw, a, strlen(a)) == 0) { snprintf(out, outLen, "%s", a); return; }
    }
    if (strncasecmp(raw, "Speed", 5) == 0) { snprintf(out, outLen, "Speed set"); return; }
  }

  snprintf(out, outLen, "Stopped");
}

ModeManager::ModeManager(MotorControl* motor, CommInterface* primaryComm, OledDisplay* oled)
  : motor_(motor),
    comm_(primaryComm),
    auxComm_(nullptr),
    oled_(oled),
    currentMode_(Mode::BT),
    lastCommandTimeMs_(0),
    speed_(MIN_SPEED),
    failsafeActive_(false),
    failsafeStartMs_(0),
    readyDisplayed_(false),
    lastConnected_(false),
    lastOledMs_(0),
    lastStateMs_(0),
    systemCmdHook_(nullptr),
    pendingModeSpeedSave_(false),
    modeSpeedSaveMs_(0),
    nowFn_(defaultNow)
{
  statusText_[0] = '\0';
  extraInfo_[0] = '\0';
  lastOledStatus_[0] = '\0';
  pendingReply_[0] = '\0';
  linkContext_[0] = '\0';
  g_2wd1mHandler.reset();
}

ModeManager::LinkInfo ModeManager::currentLink() const {

  const bool btUp = auxComm_ && auxComm_->connected();
  WebServerComm* ws = WebServerComm::instance();
  const bool wsClients = ws && ws->hasWsClients();
  const bool staJoined = ws && ws->isStaJoined();

  if (ws && ws->wifiEnabled() && ws->btEnabled() && wsClients && btUp) {
    return {"Parallel", "BT+WiFi", true};
  }
  if (wsClients) return {"WiFi", "WebServer", true};
  if (btUp) return {"Bluetooth", "SPP", true};
  // An associated STA with no app client is NOT a live control link: the OLED
  // must not freeze on the router and hide Bluetooth. Show the idle screen.
  (void)staJoined;
  if (ws && (ws->apBroadcastId()[0] != '\0')) return {"None", "AP ready", false};
  return {"None", "--", false};
}

void ModeManager::pushLinkInfo() {
  LinkInfo li = currentLink();
  char ctx[LINK_BUF_LEN];
  snprintf(ctx, sizeof(ctx), "%s|%s", li.method, li.type);
  if (strcmp(ctx, linkContext_) == 0) return;
  strncpy(linkContext_, ctx, LINK_BUF_LEN - 1);
  linkContext_[LINK_BUF_LEN - 1] = '\0';
  if (oled_) {
    oled_->setLinkContext(li.method, li.type, li.connected);

    oled_->draw(statusText_, speed_, isConnectedNow(), getModeString(), extraInfo_);
  }
}

void ModeManager::pushTransportToggles() {
  WebServerComm* ws = WebServerComm::instance();
  const bool w = ws ? ws->wifiEnabled() : true;
  const bool b = ws ? ws->btEnabled() : true;
  if (w == lastWifiOn_ && b == lastBtOn_) return;
  lastWifiOn_ = w;
  lastBtOn_ = b;
  if (!oled_) return;
  oled_->setTransportToggles(w, b);

  oled_->draw(statusText_, speed_, isConnectedNow(), getModeString(), extraInfo_);
}

void ModeManager::pushExclusiveMode() {
  WebServerComm* ws = WebServerComm::instance();
  const bool w = ws ? ws->wifiEnabled() : true;
  const bool b = ws ? ws->btEnabled() : true;
  const bool anyConnected = isConnectedNow();

  const bool exclusive = anyConnected && w && b;
  if (exclusive == lastExclusiveMode_) return;
  lastExclusiveMode_ = exclusive;
  if (!oled_) return;
  oled_->setExclusiveMode(exclusive);

  oled_->draw(statusText_, speed_, isConnectedNow(), getModeString(), extraInfo_);
}

void ModeManager::queueReply(const char* text) {
  if (!text || !text[0]) return;
  strncpy(pendingReply_, text, sizeof(pendingReply_) - 1);
  pendingReply_[sizeof(pendingReply_) - 1] = '\0';
}

ModeManager::~ModeManager() = default;

const char* ModeManager::modeToString(Mode m) const {
  return registryFor(m).displayName;
}

void ModeManager::setComm(CommInterface* newComm) {
  if (newComm) comm_ = newComm;
}

void ModeManager::setAuxComm(CommInterface* aux) {
  auxComm_ = aux;
}

void ModeManager::setExtraInfo(const char* info) {
  if (!info) {
    if (extraInfo_[0] == '\0') return;
    extraInfo_[0] = '\0';
    if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), getModeString(), extraInfo_);
    return;
  }

  char next[EXTRA_INFO_LEN];
  strncpy(next, info, EXTRA_INFO_LEN - 1);
  next[EXTRA_INFO_LEN - 1] = '\0';
  if (strcmp(next, extraInfo_) == 0) return;
  strncpy(extraInfo_, next, EXTRA_INFO_LEN - 1);
  extraInfo_[EXTRA_INFO_LEN - 1] = '\0';
  if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), getModeString(), extraInfo_);
}

size_t ModeManager::getStatusText(char* buf, size_t bufLen) const {
  if (!buf || bufLen == 0) return 0;
  strncpy(buf, statusText_, bufLen - 1);
  buf[bufLen - 1] = '\0';
  return strlen(buf);
}

int ModeManager::getSpeed() const { return static_cast<int>(speed_); }
ModeManager::Mode ModeManager::getMode() const { return currentMode_; }
const char* ModeManager::getModeString() const { return modeToString(currentMode_); }
bool ModeManager::isConnectedNowPublic() const { return isConnectedNow(); }

// Single switch point for a drive mode: rejects modes whose hardware is
// absent (CS-only without controller); persists boot state to NVS.
void ModeManager::setMode(Mode newMode) {
  Mode prevMode = currentMode_;
  currentMode_ = newMode;
  if (motor_) motor_->drive(Action::STOP, 0);
  g_2wd1mHandler.reset();

  failsafeActive_ = false;
  readyDisplayed_ = false;
  lastCommandTimeMs_ = nowFn_();

  if (oled_) {
    oled_->setModeContext(getModeToken(),
                          registryFor(currentMode_).isStub(),
                          registryFor(currentMode_).avail == ModeAvail::WIP,
                          registryFor(currentMode_).acceptsDrive);
  }

  bool conn = isConnectedNow();
  snprintf(statusText_, STATUS_TEXT_LEN, "mode changed.");

  if (oled_) oled_->draw(statusText_, speed_, conn, modeToString(currentMode_), extraInfo_);
  strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
  lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
  lastOledMs_ = nowFn_();

  sendState();

  saveBootState(static_cast<uint8_t>(currentMode_), speed_);
  FW_LOG("[MODE] set %s -> %s (speed=%d, btFed=%d)\n",
         modeToString(prevMode), modeToString(currentMode_), static_cast<int>(speed_),
         auxComm_ ? (auxComm_->connected() ? 1 : 0) : -1);

  FW_LOG_VERBOSE("Free heap (Mode change): %d\n", static_cast<int>(ESP.getFreeHeap()));
}

// Skip modes that are unavailable (no controller / CS-only) when stepping.
void ModeManager::cycleMode(int delta) {
  int next = static_cast<int>(currentMode_) + delta;
  if (next >= MODE_COUNT) next = 0;
  if (next < 0) next = MODE_COUNT - 1;
  FW_LOG("[MODE] cycle button -> %s\n", modeToString(static_cast<Mode>(next)));
  setMode(static_cast<Mode>(next));
}

static void trimWhitespace(char* s) {
  if (!s) return;
  char* start = s;
  while (*start && isspace((unsigned char)*start)) start++;
  if (start != s) memmove(s, start, strlen(start) + 1);
  size_t len = strlen(s);
  while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

// One command path for every transport: drive verbs, LINK;DROP, ROUTERS,
// WIFICFG, FACTORY;RESET, TIME and LOG all ride this hook.
// One command path for every transport: drive verbs, LINK;DROP, ROUTERS,
// WIFICFG, FACTORY;RESET, TIME and LOG all ride this hook.
// One-control lock (owner approval 2026-12-15, fleet item): first drive
// source owns the car; the other source's DRIVE tokens are ignored (honest
// OLED note, no state change, no failsafe-clock refresh) until the owner
// stops or goes silent past FAILSAFE_TIMEOUT_MS (checkFailsafe releases).
// Stop tokens never reach this gate. Setup/connection/state tokens never
// reach this gate either. Connection code untouched.
bool ModeManager::driveLockAllows(CmdSource src) {
  if (!driveLockHeld_) {
    driveOwner_ = src;
    driveLockHeld_ = true;
    return true;
  }
  if (driveOwner_ == src) return true;
  snprintf(statusText_, STATUS_TEXT_LEN, "Cmd Ignored (other control)");
  if (oled_) {
    oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_),
                extraInfo_);
  }
  return false;
}

void ModeManager::handleCommand(const char* cmdC, CmdSource src) {
  if (!cmdC) return;
  char cmdBuf[128];
  strncpy(cmdBuf, cmdC, sizeof(cmdBuf) - 1);
  cmdBuf[sizeof(cmdBuf) - 1] = '\0';
  trimWhitespace(cmdBuf);
  if (cmdBuf[0] == '\0') return;

  if (systemCmdHook_ && systemCmdHook_(cmdBuf)) {
    return;
  }

  if (strncmp(cmdBuf, "MODE_", 5) == 0) {
    setModeFromString(cmdBuf + 5);
    return;
  }

  // Ecosystem: canonical SET_MODE handler. Accepts SET_MODE:<token>,
  // SET_MODE <token> and SET_MODE=<token> (and the MODE_ alias already
  // handled above). Keeps backward compat with bare tokens and MODE_.
  if (strncasecmp(cmdBuf, "SET_MODE", 8) == 0) {
    char* p = cmdBuf + 8;
    while (*p == ':' || *p == ' ' || *p == '=') ++p;
    setModeFromString(p);
    return;
  }

  if (strcmp(cmdBuf, "MODECYCLE") == 0 || strcmp(cmdBuf, "MODENEXT") == 0) {
    cycleMode(1);
    return;
  }
  if (strcmp(cmdBuf, "MODEPREV") == 0) {
    cycleMode(-1);
    return;
  }

  if (strncasecmp(cmdBuf, "REQ_STATE", 9) == 0) {
    sendState();
    return;
  }

  if (strncasecmp(cmdBuf, "REQ_NETW", 8) == 0) {
    sendState();
    return;
  }

  const bool modeAcceptsDrive = registryFor(currentMode_).acceptsDrive;

  if (registryFor(currentMode_).usesSignedSpd && !isCurrentModeStub()) {

    if ((src == CmdSource::WIRE || registryFor(currentMode_).acceptsBtDrive)) {
      // One-control lock (owner approval 2026-12-15): gate only real drive
      // tokens (SPD/SERVO/S); unknown tokens must not claim the lock. Stop
      // tokens (S, SPD0) always pass and release the lock on success.
      const bool isDriveToken =
          (strncasecmp(cmdBuf, "SPD", 3) == 0) ||
          (strncasecmp(cmdBuf, "SERVO", 5) == 0) ||
          (cmdBuf[0] != '\0' && cmdBuf[1] == '\0' &&
           (cmdBuf[0] == 'S' || cmdBuf[0] == 's'));
      const bool isStopToken =
          (cmdBuf[0] != '\0' && cmdBuf[1] == '\0' &&
           (cmdBuf[0] == 'S' || cmdBuf[0] == 's')) ||
          (strncasecmp(cmdBuf, "SPD", 3) == 0 && atoi(cmdBuf + 3) == 0);
      if (isDriveToken && (isStopToken || driveLockAllows(src)) &&
          g_2wd1mHandler.handleCommand(cmdBuf, motor_, speed_, this)) {
        lastCommandTimeMs_ = nowFn_();
        failsafeActive_ = false;
        readyDisplayed_ = false;
        if (isStopToken) releaseDriveLock();
        return;
      }
    }
  }

  // One-control lock: non-owner speed-set ignored (no claim, no change).
  if (cmdBuf[0] == '#' && driveLockHeldByOther(src)) return;

  if (cmdBuf[0] == '#') {

    if (isCurrentModeStub()) {
      snprintf(statusText_, STATUS_TEXT_LEN, "COMING SOON");
      if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
      return;
    }
    lastCommandTimeMs_ = nowFn_();
    failsafeActive_ = false;
    readyDisplayed_ = false;
    int val = atoi(cmdBuf + 1);
    if (val < static_cast<int>(MIN_SPEED)) val = MIN_SPEED;
    if (val > static_cast<int>(MAX_SPEED)) val = MAX_SPEED;
    speed_ = static_cast<uint16_t>(val);

    scheduleModeSpeedPersist();
    snprintf(statusText_, STATUS_TEXT_LEN, "Speed Update");
    uint32_t now = nowFn_();
    const unsigned long OLED_MIN_INTERVAL = 150;
    if (now - lastOledMs_ >= OLED_MIN_INTERVAL) {
      if (oled_ && strncmp(statusText_, lastOledStatus_, STATUS_TEXT_LEN) != 0) {
        oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
        strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
        lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
      }
      lastOledMs_ = now;
    }
    return;
  }

  if (strlen(cmdBuf) == 1) {
    char c = cmdBuf[0];
    if (c == 'F' || c == 'B' || c == 'L' || c == 'R' || c == 'S') {

      const bool chanMayDrive = (src == CmdSource::WIRE) ||
                                registryFor(currentMode_).acceptsBtDrive;
      if (c != 'S' && (!modeAcceptsDrive || isCurrentModeStub() || !chanMayDrive)) {
        snprintf(statusText_, STATUS_TEXT_LEN, isCurrentModeStub() ? "COMING SOON" : "Cmd Ignored (mode)");
        if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
        return;
      }
      // One-control lock: non-owner F/B/L/R ignored here; S always accepted.
      if (c != 'S' && !driveLockAllows(src)) return;
      lastCommandTimeMs_ = nowFn_();
      failsafeActive_ = false;
      if (c == 'F') { if (motor_) motor_->drive(Action::FORWARD, speed_); snprintf(statusText_, STATUS_TEXT_LEN, "Forward"); }
      else if (c == 'B') { if (motor_) motor_->drive(Action::BACKWARD, speed_); snprintf(statusText_, STATUS_TEXT_LEN, "Backward"); }
      else if (c == 'L') { if (motor_) motor_->drive(Action::LEFT, speed_); snprintf(statusText_, STATUS_TEXT_LEN, "Left"); }
      else if (c == 'R') { if (motor_) motor_->drive(Action::RIGHT, speed_); snprintf(statusText_, STATUS_TEXT_LEN, "Right"); }
      else if (c == 'S') {
        if (motor_) motor_->drive(Action::STOP, 0);
        releaseDriveLock();  // one-control lock: any stop frees the car
        flushModeSpeedPersistNow();
        snprintf(statusText_, STATUS_TEXT_LEN, "Stopped");

        if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
        return;
      }

      const unsigned long OLED_MOVE_INTERVAL = 20;
      uint32_t now = nowFn_();
      if (now - lastOledMs_ >= OLED_MOVE_INTERVAL) {
        if (oled_ && strncmp(statusText_, lastOledStatus_, STATUS_TEXT_LEN) != 0) {
          oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
          strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
          lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
        }
        lastOledMs_ = now;
      }
      return;
    }
  }

  if (strncasecmp(cmdBuf, "SPD", 3) == 0) {
    // One-control lock (plain SPD path): non-owner non-zero SPD ignored;
    // SPD0 stop always passes and frees the lock (release in val==0 block).
    if (driveLockHeldByOther(src) && atoi(cmdBuf + 3) != 0) return;
    int stubProbe = atoi(cmdBuf + 3);
    if (stubProbe != 0 && isCurrentModeStub()) {
      snprintf(statusText_, STATUS_TEXT_LEN, "COMING SOON");
      if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
      return;
    }

    lastCommandTimeMs_ = nowFn_();
    failsafeActive_ = false;
    readyDisplayed_ = false;
    int val = atoi(cmdBuf + 3);
    if (val == 0) {

      if (motor_) motor_->drive(Action::STOP, 0);
      releaseDriveLock();  // one-control lock: SPD0 stop frees the car
      flushModeSpeedPersistNow();
      snprintf(statusText_, STATUS_TEXT_LEN, "Stopped");
      if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
      return;
    }
    if (val < static_cast<int>(MIN_SPEED)) val = MIN_SPEED;
    if (val > static_cast<int>(MAX_SPEED)) val = MAX_SPEED;
    speed_ = static_cast<uint16_t>(val);

    scheduleModeSpeedPersist();
    snprintf(statusText_, STATUS_TEXT_LEN, "Speed %d", val);
    uint32_t now = nowFn_();
    const unsigned long OLED_MIN_INTERVAL = 150;
    if (now - lastOledMs_ >= OLED_MIN_INTERVAL) {
      if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
      lastOledMs_ = now;
    }
    return;
  }

  setModeFromString(cmdBuf);
}

// Broadcast state to every connected transport (web + aux/Bluetooth).
// Broadcast state to every connected transport (web + aux/Bluetooth).
void ModeManager::sendState() {
  // 2026-12-14 (owner device test): the REPLY= is delivered to BOTH
  // transports before it is cleared. Clearing it on the first write meant
  // a reset confirmed over Bluetooth lost its FACTORY;CLEARED line here
  // (Wi-Fi writes first, even with nobody listening), so the app timed out
  // and reported "not confirmed" while the car had already wiped + rebooted.
  if (comm_) sendStateOn(*comm_);
  if (auxComm_ && auxComm_ != comm_) sendStateOn(*auxComm_);
  pendingReply_[0] = '\0';
}

void ModeManager::sendStateOn(CommInterface& comm) {
  crashRtcMark("state");
  char word[24];
  getStatusWord(word, sizeof(word));

  char buf[704];

  char wifiKeys[384] = "";

  snprintf(wifiKeys, sizeof(wifiKeys), ";PROJ=%s", FW_PROJECT);

  {
    WebServerComm* ws = WebServerComm::instance();

    {

      char joined[33] = "";
      if (ws) ws->joinedSsid(joined, sizeof(joined));
      if (joined[0]) snprintf(wifiKeys + strlen(wifiKeys), sizeof(wifiKeys) - strlen(wifiKeys), ";SSID=%s", joined);
      const char* want = ws ? ws->storedSsid() : "";
      if (want[0] && strcmp(joined, want) != 0) snprintf(wifiKeys + strlen(wifiKeys), sizeof(wifiKeys) - strlen(wifiKeys), ";WANT=%s", want);
    }
    if (ws && ws->apBroadcastId()[0]) snprintf(wifiKeys + strlen(wifiKeys), sizeof(wifiKeys) - strlen(wifiKeys), ";AP=%s", ws->apBroadcastId());
    char ip[32] = "";
    if (ws) ws->currentIp(ip, sizeof(ip));
    if (ip[0]) snprintf(wifiKeys + strlen(wifiKeys), sizeof(wifiKeys) - strlen(wifiKeys), ";IP=%s", ip);
    if (ws) {
      char id[8] = "";
      WebServerComm::boardIdHex(id, sizeof(id));
      snprintf(wifiKeys + strlen(wifiKeys), sizeof(wifiKeys) - strlen(wifiKeys), ";ID=%s", id);
    }
  }

  {
    const CrashInfo& ci = crashLogInfo();
    char tKeys[224] = "";
    snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";UP=%lu",
             static_cast<unsigned long>(millis()));
    snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";HEAP=%u",
             static_cast<unsigned int>(ESP.getFreeHeap()));
    if (WiFi.status() == WL_CONNECTED) {
      const int rssi = WiFi.RSSI();
      const int pct = map(constrain(rssi, -100, -50), -100, -50, 0, 100);
      snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";SIG=%d", pct);
      snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";RSSI=%d", rssi);
    }
    snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";RST=%s", ci.label);
    snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";BC=%lu",
             static_cast<unsigned long>(ci.bootCount));
    snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";CC=%lu",
             static_cast<unsigned long>(ci.crashCount));
    if (ci.phase[0]) snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";PH=%s", ci.phase);
    snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";LH=%lu",
             static_cast<unsigned long>(ci.heapAtBoot));

    {
      WebServerComm* ws = WebServerComm::instance();
      if (ws) {
        snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";WIFI=%s",
                 ws->wifiEnabled() ? "ON" : "OFF");
        snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";BT=%s",
                 ws->btEnabled() ? "ON" : "OFF");
        snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";AUTOJOIN=%s",
                 ws->bootAutojoin() ? "ON" : "OFF");

        snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";PAGE=%s",
                 ws->pageServerIsOn() ? "ON" : "OFF");

        snprintf(tKeys + strlen(tKeys), sizeof(tKeys) - strlen(tKeys), ";LINKCAP=%d",
                 ws->linkCapCode());
      }
    }
    strncat(wifiKeys, tKeys, sizeof(wifiKeys) - strlen(wifiKeys) - 1);
  }

  if (pendingReply_[0] != '\0') {
    snprintf(buf, sizeof(buf), "STATE;MODE=%s;SPD=%d;TRIM=%d;STATUS=%s%s%s;REPLY=%s\n",
             getModeToken(), static_cast<int>(speed_), getTrim(), word,
             registryFor(currentMode_).isStub() ? ";CAP=STUB" : "", wifiKeys, pendingReply_);
    // Cleared in sendState() after BOTH transports wrote (2026-12-14 fix).
  } else {
    snprintf(buf, sizeof(buf), "STATE;MODE=%s;SPD=%d;TRIM=%d;STATUS=%s%s%s\n",
             getModeToken(), static_cast<int>(speed_), getTrim(), word,
             registryFor(currentMode_).isStub() ? ";CAP=STUB" : "", wifiKeys);
  }
  comm.write(buf, strlen(buf));

  char caps[128];
  buildCapsMap(caps, sizeof(caps));
  snprintf(buf, sizeof(buf), "CAPS;%s\n", caps);
  comm.write(buf, strlen(buf));

  if (WebServerComm::instance()) {
    char networks[200] = "";
    WebServerComm::instance()->buildNetworksLine(networks, sizeof(networks));
    if (networks[0]) {
      snprintf(buf, sizeof(buf), "%s\n", networks);
      comm.write(buf, strlen(buf));
    }

    char scan[320] = "";
    WebServerComm::instance()->buildScanLine(scan, sizeof(scan));
    if (scan[0]) {
      snprintf(buf, sizeof(buf), "%s\n", scan);
      comm.write(buf, strlen(buf));
    }
  }
}

void ModeManager::setStatusText(const char* s) {
  if (!s) return;
  strncpy(statusText_, s, STATUS_TEXT_LEN - 1);
  statusText_[STATUS_TEXT_LEN - 1] = '\0';

  uint32_t now = nowFn_();
  if (oled_ && strncmp(statusText_, lastOledStatus_, STATUS_TEXT_LEN) != 0 &&
      (now - lastOledMs_ >= 20)) {
    oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
    strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
    lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
    lastOledMs_ = now;
  }
}

void ModeManager::getStatusWord(char* buf, size_t bufLen) const {
  whitelistedStatus(statusText_, buf, bufLen);
}

void ModeManager::checkFailsafe() {
  uint32_t now = nowFn_();
  bool connectedNow = isConnectedNow();

  if (connectedNow != lastConnected_) {
    lastConnected_ = connectedNow;
    failsafeActive_ = false;
    readyDisplayed_ = false;
    lastCommandTimeMs_ = now;
    if (!connectedNow) {

      sendState();
      onLinkLost();
      return;
    }

    snprintf(statusText_, STATUS_TEXT_LEN, "Reconnected");
    if (strcmp(statusText_, lastOledStatus_) != 0 && oled_) {
      oled_->draw(statusText_, speed_, connectedNow, modeToString(currentMode_), extraInfo_);
      strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
      lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
      lastOledMs_ = now;
    }
    sendState();
    return;
  }
  if (readyDisplayed_) return;

  if (!failsafeActive_ && !registryFor(currentMode_).runsAutonomous &&
      (now - lastCommandTimeMs_ > FAILSAFE_TIMEOUT_MS)) {
    if (motor_) motor_->drive(Action::STOP, 0);
    snprintf(statusText_, STATUS_TEXT_LEN, "Failsafe Stop");
    if (oled_) oled_->draw(statusText_, 0, isConnectedNow(), modeToString(currentMode_), extraInfo_);
    failsafeActive_ = true;
    failsafeStartMs_ = now;
    releaseDriveLock();  // one-control lock: owner silent past timeout, lock free
    FW_LOG_VERBOSE("Free heap (Failsafe Stop): %d\n", static_cast<int>(ESP.getFreeHeap()));
    return;
  }
  if (failsafeActive_ && (now - failsafeStartMs_ > 1500)) {
    failsafeActive_ = false;

    if (isCurrentModeStub()) {
      if (oled_) oled_->draw("COMING SOON", 0, isConnectedNow(), modeToString(currentMode_), extraInfo_);
    } else {
      snprintf(statusText_, STATUS_TEXT_LEN, " !!! Ready !!! ");
      if (oled_) oled_->draw(statusText_, 0, isConnectedNow(), modeToString(currentMode_), extraInfo_);
    }
    readyDisplayed_ = true;
  }
}

static size_t readLineFromComm(CommInterface* c, char* buf, size_t bufLen, unsigned long timeoutMs = 20) {
  if (!c || !buf || bufLen == 0) return 0;
  size_t idx = 0;
  unsigned long start = millis();
  while (millis() - start < timeoutMs && idx < bufLen - 1) {
    if (c->available()) {
      int ch = c->read();
      if (ch < 0) continue;
      if (ch == '\r') continue;
      if (ch == '\n') break;
      buf[idx++] = static_cast<char>(ch);
    } else {
      yield();
    }
  }
  buf[idx] = '\0';
  trimWhitespace(buf);
  return idx;
}

void ModeManager::run() {
  char cmdBuf[128];

  flushModeSpeedPersistIfDue();

  if (motor_) motor_->update();

  if (auxComm_ != nullptr && auxComm_->available()) {
    size_t n = readLineFromComm(auxComm_, cmdBuf, sizeof(cmdBuf), 20);
    if (n > 0) handleCommand(cmdBuf);
  }

  if (comm_ != nullptr && comm_ != auxComm_ && comm_->available()) {
    size_t n = readLineFromComm(comm_, cmdBuf, sizeof(cmdBuf), 20);

    if (n > 0) handleCommand(cmdBuf, CmdSource::WIRE);
  }

  bool anyConnected = (comm_ != nullptr && comm_->connected()) ||
                      (auxComm_ != nullptr && auxComm_->connected());

  pushLinkInfo();

  pushTransportToggles();

  pushExclusiveMode();

  if (oled_) oled_->tick();
  if (anyConnected) {
    uint32_t now = nowFn_();
    if (now - lastStateMs_ >= STATE_INTERVAL_MS) {
      sendState();
      lastStateMs_ = now;
    }
  }

  checkFailsafe();
}

bool ModeManager::isConnectedNow() const {

  if (auxComm_ && auxComm_ != comm_ && auxComm_->connected()) return true;
  return comm_ ? comm_->connected() : false;
}

void ModeManager::resetFailsafe() {
  failsafeActive_ = false;
  readyDisplayed_ = false;
  lastCommandTimeMs_ = nowFn_();
}

void ModeManager::resetHeldDriveState() {
  speed_ = static_cast<uint16_t>(MIN_SPEED);

  if (motor_ && !registryFor(currentMode_).runsAutonomous) motor_->drive(Action::STOP, 0);
  failsafeActive_ = false;
  readyDisplayed_ = false;
  lastCommandTimeMs_ = nowFn_();
  releaseDriveLock();
}

void ModeManager::onLinkLost() {
  // Safe-stop the motors, but KEEP speed_. Resetting it here made the app come
  // back at MIN_SPEED after every disconnect, and the pending NVS flush then
  // saved that minimum over the speed the user had actually set.
  if (motor_ && !registryFor(currentMode_).runsAutonomous) {
    motor_->drive(Action::STOP, 0);
  }
  failsafeActive_ = false;
  readyDisplayed_ = false;
  lastCommandTimeMs_ = nowFn_();
  flushModeSpeedPersistNow();
  snprintf(statusText_, STATUS_TEXT_LEN, "Disconnected");

  if (oled_) {
    oled_->draw(statusText_, speed_, false, modeToString(currentMode_), extraInfo_);
    strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
    lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
    lastOledMs_ = nowFn_();
  }
}

void ModeManager::factoryResetState() {

  resetHeldDriveState();

  if (motor_) motor_->setRampEnabled(false);

  currentMode_ = Mode::BT;
  snprintf(statusText_, STATUS_TEXT_LEN, "Ready");
  if (oled_) {
    oled_->setModeContext(getModeToken(),
                          registryFor(currentMode_).isStub(),
                          registryFor(currentMode_).avail == ModeAvail::WIP,
                          registryFor(currentMode_).acceptsDrive);
    oled_->draw(statusText_, speed_, isConnectedNow(),
                modeToString(currentMode_), extraInfo_);
  }
  strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
  lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
  lastOledMs_ = nowFn_();
}

void ModeManager::scheduleModeSpeedPersist() {
  pendingModeSpeedSave_ = true;
  modeSpeedSaveMs_ = nowFn_();
}

void ModeManager::flushModeSpeedPersistIfDue() {
  if (!pendingModeSpeedSave_) return;
  uint32_t now = nowFn_();
  if (now - modeSpeedSaveMs_ >= MODE_SPEED_SAVE_DEBOUNCE_MS) {
    saveBootState(static_cast<uint8_t>(currentMode_), speed_);
    pendingModeSpeedSave_ = false;
    modeSpeedSaveMs_ = now;
  }
}

// Commit a pending speed NOW (stop / link loss). The 1 s debounce is there to
// coalesce slider drags; without this, a quick power cycle after setting the
// speed could lose it.
void ModeManager::flushModeSpeedPersistNow() {
  if (!pendingModeSpeedSave_) return;
  saveBootState(static_cast<uint8_t>(currentMode_), speed_);
  pendingModeSpeedSave_ = false;
  modeSpeedSaveMs_ = nowFn_();
}

// Restore the last drive mode + speed from NVS at boot (inv.19).
void ModeManager::applyBootState() {
  uint8_t bootMode = 0xFF;
  uint16_t bootSpeed = 0xFFFF;
  if (loadBootState(bootMode, bootSpeed)) {

    if (bootMode < MODE_COUNT &&
        registryFor(static_cast<Mode>(bootMode)).avail == ModeAvail::LIVE) {
      currentMode_ = static_cast<Mode>(bootMode);

      FW_LOG("[BOOT] Restored mode=%s\n", modeToString(currentMode_));
    } else if (bootMode < MODE_COUNT) {

      FW_LOG("[BOOT] Restored mode=%s is not LIVE in v2 - keeping 4WD4M.\n",
             registryFor(static_cast<Mode>(bootMode)).token);
    } else {
      FW_LOG("[BOOT] Stored mode %u out of range - keeping 4WD4M.\n",
             static_cast<unsigned>(bootMode));
    }
    if (bootSpeed >= static_cast<uint16_t>(MIN_SPEED) && bootSpeed <= static_cast<uint16_t>(MAX_SPEED)) {
      speed_ = bootSpeed;
      FW_LOG("[BOOT] Restored speed=%u\n", (unsigned)speed_);
    }
  } else {
    FW_LOG("[BOOT] No boot state found; keeping defaults (4WD4M / MIN_SPEED).\n");
  }
  FW_LOG("[BOOT] FW_VERSION=%s\n", FW_VERSION);

  if (motor_) motor_->drive(Action::STOP, 0);

  failsafeActive_ = false;
  readyDisplayed_ = false;
  lastCommandTimeMs_ = nowFn_();

  snprintf(statusText_, STATUS_TEXT_LEN, "Ready");
  if (oled_) {
    oled_->setModeContext(getModeToken(),
                          registryFor(currentMode_).isStub(),
                          registryFor(currentMode_).avail == ModeAvail::WIP,
                          registryFor(currentMode_).acceptsDrive);
    oled_->draw(statusText_, speed_, isConnectedNow(),
                modeToString(currentMode_), extraInfo_);
  }
  strncpy(lastOledStatus_, statusText_, STATUS_TEXT_LEN - 1);
  lastOledStatus_[STATUS_TEXT_LEN - 1] = '\0';
  lastOledMs_ = nowFn_();
}

void ModeManager::setNowProvider(NowFn nowFn) {
  nowFn_ = nowFn ? nowFn : defaultNow;
}

void ModeManager::setRampEnabled(bool en) {
  if (motor_) motor_->setRampEnabled(en);
}

void ModeManager::setSpeed(int newSpeed) {
  if (newSpeed < static_cast<int>(MIN_SPEED)) newSpeed = MIN_SPEED;
  if (newSpeed > static_cast<int>(MAX_SPEED)) newSpeed = MAX_SPEED;
  speed_ = static_cast<uint16_t>(newSpeed);

  scheduleModeSpeedPersist();
  snprintf(statusText_, STATUS_TEXT_LEN, "Speed set %d", newSpeed);
  uint32_t now = nowFn_();
  const unsigned long OLED_MIN_INTERVAL = 150;
  if (now - lastOledMs_ >= OLED_MIN_INTERVAL) {
    if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);
    lastOledMs_ = now;
  }
}

int ModeManager::getTrim() const {
  return g_2wd1mHandler.getTrim();
}

void ModeManager::setModeFromString(const char* modeStr) {
  if (!modeStr) return;

  for (int i = 0; i < MODE_COUNT; ++i) {
    if (strcasecmp(modeStr, MODE_REGISTRY[i].token) == 0) {
      FW_LOG("[MODE] token='%s' accepted -> %s\n", modeStr, MODE_REGISTRY[i].token);
      setMode(MODE_REGISTRY[i].mode);
      return;
    }
  }

  if (strcasecmp(modeStr, "BT") == 0) {
    setMode(Mode::BT);
    return;
  }

  if (strcasecmp(modeStr, "MANUAL") == 0) {
    setMode(Mode::MANUAL);
    return;
  }

  snprintf(statusText_, STATUS_TEXT_LEN, "Unknown mode: %s", modeStr);
  if (oled_) oled_->draw(statusText_, speed_, isConnectedNow(), modeToString(currentMode_), extraInfo_);

  {
    char nack[96];
    snprintf(nack, sizeof(nack), "NACK;E=UNKNOWN_MODE;ARG=%s\n", modeStr);
    if (comm_ && comm_->connected()) comm_->write(nack, strlen(nack));
    if (auxComm_ && auxComm_ != comm_ && auxComm_->connected())
      auxComm_->write(nack, strlen(nack));
  }
}
