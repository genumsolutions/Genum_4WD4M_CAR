#pragma once
// ModeManager.h - mode engine: mode registry, single command path,
// failsafe, STATE/CAPS broadcast, per-mode availability (LIVE/WIP/CS).
// Only forward-declares MotorControl/OledDisplay/CommInterface; complete
// types are needed only in ModeManager.cpp.
// Property of GENUM SOLUTIONS PVT. LTD.
#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>

class MotorControl;
class CommInterface;
class OledDisplay;

class ModeManager {
public:
  enum class Mode : uint8_t {
    BT = 0,
    PATH,
    OBS_US,
    OBS_IR,
    MANUAL,
    AUTO,
    M2WD1M,
    MODE_LAST
  };

  static constexpr int MODE_COUNT = static_cast<int>(Mode::MODE_LAST);

  enum class ModeAvail : uint8_t {
    LIVE = 0,
    WIP,
    CS
  };

  enum class CmdSource : uint8_t {
    BLUETOOTH = 0,
    WIRE
  };

  using NowFn = uint32_t(*)();

  ModeManager(MotorControl* motor, CommInterface* primaryComm, OledDisplay* oled);
  ~ModeManager();

  void setMode(Mode newMode);

  // One mode walk for every caller (switch +1, MODECYCLE/MODENEXT/MODEPREV +-1).
  void cycleMode(int delta = 1);
  void handleCommand(const char* cmd, CmdSource src = CmdSource::BLUETOOTH);
  void run();
  void checkFailsafe();
  void resetFailsafe();

  // Link-loss edge: drop held drive state to boot defaults, repaint idle.
  void onLinkLost();

  // FACTORY;RESET wiped NVS: restore RAM session defaults in the same tick.
  void factoryResetState();
  void setComm(CommInterface* newComm);
  void setAuxComm(CommInterface* aux);
  void setExtraInfo(const char* info);

  struct LinkInfo {
    const char* method;
    const char* type;
    bool connected;
  };
  LinkInfo currentLink() const;
  void pushLinkInfo();
  void pushTransportToggles();  // OLED transport rows follow the U-105 toggles
  void pushExclusiveMode();
  size_t getStatusText(char* buf, size_t bufLen) const;
  int getSpeed() const;
  Mode getMode() const;
  const char* getModeString() const;
  bool isConnectedNowPublic() const;
  void setNowProvider(NowFn nowFn);

  OledDisplay* getOledDisplay() const { return oled_; }

  // Runs BEFORE every other command path; true = consumed (WIFICFG etc.).
  using SystemCmdFn = bool (*)(const char* cmd);
  void setSystemCommandHook(SystemCmdFn fn) { systemCmdHook_ = fn; }

  // Reply rides the next STATE broadcast as REPLY=<text>, then clears.
  void queueReply(const char* text);

  void setSpeed(int newSpeed);
  void setRampEnabled(bool en);

  void setModeFromString(const char* modeStr);

  int getTrim() const;

  // Restore last mode + speed from NVS (post webServerComm.init()).
  void applyBootState();

  // One entry per mode; adding a mode = enum + registry row only.
  struct ModeEntry {
    Mode mode;
    const char* token;
    const char* displayName;
    bool usesSignedSpd;
    bool runsAutonomous;
    bool acceptsDrive;
    ModeAvail avail;
    bool acceptsBtDrive;

    bool isStub() const { return avail != ModeAvail::LIVE; }
  };
  static const ModeEntry MODE_REGISTRY[MODE_COUNT];
  static const ModeEntry& registryFor(Mode m);
  static const char* modeToCommandToken(Mode m);
  const char* getModeToken() const;

  // True when current mode is not LIVE (WIP/CS are inert for driving).
  bool isCurrentModeStub() const { return registryFor(currentMode_).isStub(); }

  // Fleet availability map, e.g. "4WD4M:LIVE;PATH:CS;..." as CAPS / "caps".
  void buildCapsMap(char* buf, size_t bufLen) const;

  void sendState();

  // sendState() to an explicit transport (REPLY= fan-out to both links).
  void sendStateOn(CommInterface& comm);
  void setStatusText(const char* s);

  void getStatusWord(char* buf, size_t bufLen) const;

private:
  const char* modeToString(Mode m) const;
  bool isConnectedNow() const;

  void resetHeldDriveState();
  // One-control lock (owner approval 2026-12-15, fleet item): the first
  // source that drives owns the car. The other source's drive commands are
  // ignored until the owner stops (S / SPD0 paths in handleCommand clear
  // driveOwner_) or FAILSAFE_TIMEOUT_MS passes with no owner drive message,
  // which checkFailsafe() turns into a release. Stop is ALWAYS accepted
  // from either source. Setup/connection commands never touch the lock.
  bool driveLockAllows(CmdSource src);
  void releaseDriveLock() { driveOwner_ = CmdSource::BLUETOOTH; driveLockHeld_ = false; }
  bool driveLockHeldByOther(CmdSource src) const {
    return driveLockHeld_ && driveOwner_ != src;
  }

  MotorControl* motor_;
  CommInterface* comm_;
  CommInterface* auxComm_;
  OledDisplay* oled_;

  Mode currentMode_;
  uint32_t lastCommandTimeMs_;
  uint16_t speed_;

  static constexpr size_t LINK_BUF_LEN = 40;
  char linkContext_[LINK_BUF_LEN];

  bool lastWifiOn_ = true;
  bool lastBtOn_ = true;

  bool lastExclusiveMode_ = false;

  static constexpr size_t EXTRA_INFO_LEN = 96;
  static constexpr size_t STATUS_TEXT_LEN = 64;
  char extraInfo_[EXTRA_INFO_LEN];
  mutable char statusText_[STATUS_TEXT_LEN];

  bool failsafeActive_;
  uint32_t failsafeStartMs_;
  bool readyDisplayed_;

  bool lastConnected_;

  uint32_t lastOledMs_;
  char lastOledStatus_[STATUS_TEXT_LEN];

  uint32_t lastStateMs_;

  // One-control lock state (see driveLockAllows declaration above).
  CmdSource driveOwner_ = CmdSource::BLUETOOTH;
  bool driveLockHeld_ = false;

  SystemCmdFn systemCmdHook_;

  // Largest hook reply is a full saved-router list; 192 covers it whole.
  char pendingReply_[192];

  // Debounced NVS mode/speed persistence (flush once per loop).
  void scheduleModeSpeedPersist();
  void flushModeSpeedPersistIfDue();
  void flushModeSpeedPersistNow();
  bool pendingModeSpeedSave_;
  uint32_t modeSpeedSaveMs_;
  static constexpr unsigned long MODE_SPEED_SAVE_DEBOUNCE_MS = 1000;

  NowFn nowFn_;
};
