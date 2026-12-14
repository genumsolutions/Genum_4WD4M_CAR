#pragma once
// WebServerComm.h - WiFi web + WebSocket transport: command queue,
// JSON status broadcast, WIFICFG/ROUTERS provisioning, STA rejoin machine.
// ModeManager is forward-declared; its complete type is used in the .cpp.
// Property of GENUM SOLUTIONS PVT. LTD.
// Web + WebSocket server transport: command queue bridge, JSON status
// broadcast, WIFICFG provisioning. ModeManager is only forward-declared —
// this header is included by ModeManager.cpp, which must not drag the
// whole mode registry/OLED chain back in.
#include <Arduino.h>
#include "CommInterface.h"
#include "Config.h"
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <Preferences.h>
#include <vector>

class ModeManager;

#define CMD_QUEUE_LEN 8
#define CMD_BUF_LEN 128
#define WS_PORT 81
#define WIFI_RETRY_INTERVAL_MS 10000ul  // STA retry backoff

// Capped STA retries: an unreachable saved router must not churn scans
// forever (they blank the softAP beacon). Settle AP-only after the budget;
// a later ROUTERS;USE / WIFICFG / mode re-entry starts STA fresh.
#define STA_MAX_RETRIES 6

// Boot auto-join scans FIRST; below this heap the scan is inconclusive and
// falls back to the plain rejoin (never costs the car its router).
#define BOOT_SCAN_HEAP_FLOOR_BYTES 20000ul

#define AP_RETRY_INTERVAL_MS 2000ul  // softAP() failed (radio busy): retry cadence

#define AP_HEALTH_INTERVAL_MS 3000ul  // netif vs apRunning_ watchdog

#define WIFI_BOOT_SETTLE_MS 15000ul  // low boot-window TX power duration

#define MDNS_RETRY_INTERVAL_MS 2000ul  // deferred mDNS publication retry

// Stalled-client guards: ping/pong drops dead WS clients before a blocked
// write can wedge loop(); the HTTP body budget bounds each root-page send.
#define WS_HEARTBEAT_PING_MS 3000ul
#define WS_HEARTBEAT_PONG_TIMEOUT_MS 1000ul
#define WS_HEARTBEAT_DROP_AFTER 2
#define HTTP_WRITE_TIMEOUT_MS 500ul

// MUST stay below LOOP_TASK_WDT_TIMEOUT_MS with >=1 s slack (static_assert
// in WebServerComm.cpp): a budget at/above the watchdog is a reset, not a guard.
#define HTTP_BODY_BUDGET_MS 3500ul

#define HTTP_WRITE_RETRY_GAP_MS 10ul

#define LOOP_TASK_WDT_TIMEOUT_MS 10000ul

#define STATUS_HEAP_FLOOR_BYTES 20000ul  // below: defer WS broadcast, never block

#define STATUS_HEAP_DEFER_MAX_MS 4000ul

#define SCAN_HEAP_FLOOR_BYTES 65536ul  // below: refuse nearby-network scan honestly

#define LINK_ADMISSION_FLOOR_BYTES 32000ul  // second simultaneous link gate

// The classic-BT controller costs ~104 kB and the own softAP ~58 kB, so with
// both radios up the car runs at ~20 kB free - and the Wi-Fi driver cannot
// work there: esp_wifi spams "failed to post wifi task", then "fail to alloc
// timer, type=9", then LoadProhibited panics the car (3.0.16, crash=6).
// Below this floor not one Wi-Fi API call is made: the beacon stays up (it
// needs no heap), everything else waits for the heap to come back. The floor
// sits just above the 19.6 kB the panic was measured at, and below the ~25 kB
// the car normally holds with Bluetooth up and no SPP client - that state has
// always served the page, so it must stay fully operational.
#define WIFI_API_HEAP_FLOOR_BYTES 29000ul

// Quiet-zone exit threshold (enter below the floor above). The band must be
// NARROW: with both radios up and nobody connected the car idles at ~23.3 kB,
// so an exit 3 kB above the enter line would latch the zone shut forever and
// the page could never be served to a phone that just joined the hotspot.
// +1 kB still stops the measured flap (heap bouncing 20.2<->22.7 kB hundreds
// of times while BT advertisers cycled) without wedging the idle state.
// (2026-12-12 follow-up: with nobody connected the car parks at ~29.1 kB
// measured live after flash (parked free=29052..29084), and a 27 kB
// resume line still woke serving every 5 s park hold - the mDNS
// stop/start churn persisted. The line now sits just under the
// measured parked heap; idle stays parked until the 60 s max park or
// a phone join, which still overrides at once.)
#define WIFI_API_HEAP_RESUME_BYTES 30000ul

// Minimum time the serving stack must stay parked once parked for low
// memory. Parking itself frees ~7 kB, so the free heap jumps over the
// resume line at once; without this hold the car un-parks, spends the
// same 7 kB again, parks again - thousands of times (measured live
// 2026-12-12: 27,830 freeze/resume pairs in ~26 min, HTTP/WS/mDNS
// flapping so a Wi-Fi dial often landed on a dead listener). The hold
// breaks that loop: serving returns only when the heap is above the
// resume line AND the park has already lasted this long. A real
// Bluetooth drop or LINK;DROP;BT still restores serving at once through
// the arbitration path - this hold only gates the heap-freeze path. One
// exception: a phone joining the own hotspot overrides the hold at
// once - serving must be up before the phone dials, and stays up
// while the station is present (presence also blocks entering the freeze).
#define WIFI_API_PARK_MIN_MS 5000ul

// Maximum time the heap-freeze park may hold serving down, even when the
// free heap never reaches the resume line above. Without this bound a
// parked heap that sits under the resume line would keep serving down
// until a phone joins or Bluetooth drops. With it, the wait is at most
// one minute; the station-join and arbitration paths still restore
// serving at once and never wait for this timer.
#define WIFI_API_PARK_MAX_MS 60000ul

// While Bluetooth owns the link, the HTTP server / WebSocket / mDNS are
// parked and the beacon is kept. The phone still sees the SSID; the moment a
// station associates, the AP event drops Bluetooth and serving comes back.

#define LINK_OWNER_HOLD_MS 250ul  // parked transport re-opens after this idle hold

#define STA_RETRY_HEAP_FLOOR_BYTES 32000ul

#define SWITCH_HEAP_DEFER_MAX_MS 4000ul  // low-heap switch defer, then abandon

#define PAGE_SERVE_HEAP_RESERVE_BYTES 4096ul

#define HTTP_STALL_ABORT_AFTER 2

#define SCAN_SETTLE_MS 400ul  // pause before asking the radio to scan
#define SCAN_TIMEOUT_MS 8000ul

#define REJOIN_MODE_SETTLE_MS 500ul  // WiFi.mode() settle during rejoin
#define REJOIN_MODE_DROP_ATTEMPTS 2

#define SCAN_MAX_RESULTS 12  // caps kept list + status JSON fragment

#define MAX_SAVED_ROUTERS 6
#define ROUTER_SSID_LEN 33
#define ROUTER_PASS_LEN 65

class WebServerComm : public CommInterface {
public:
  WebServerComm();
  ~WebServerComm();

  void init();
  bool begin();
  bool beginStation();

  // Always-on web layer: own AP + HTTP/WS up once at boot for whole uptime.
  // stop() IS called by the .ino arbitration when BT owns the link.
  void beginAlwaysOn();

  // Rejoin the CURRENT stored credentials (new WIFICFG pair). Non-blocking;
  // handle() resolves the pending STA connect.
  void rejoinNetwork();
  void stop();
  void handle();
  void setModeManager(ModeManager* mm);

  // WIFICFG provisioning over BT: store + rejoin WITHOUT switching mode.
  bool handleWifiConfigCommand(const char* cmd);

  // Transport toggles (NVS t_wifi/t_bt, both default ON, never both off).
  bool wifiEnabled() const { return wifiEnabled_; }
  bool btEnabled() const { return btEnabled_; }
  bool bootAutojoin() const { return bootAutojoin_; }

  // True while the boot auto-join is actively using the radio (reachability
  // scan or the FIRST STA attempt). Bluetooth must not start during this
  // window: classic BT costs ~100 kB, which pushes the free heap below the
  // 32 kB STA floor and the join then crashes the BT/Wi-Fi coexistence path.
  // Once the first attempt resolves this returns false and BT may start;
  // later retries are already deferred by switchRadioMayRun().
  bool bootJoinBusy() const;

  // True while ANY router (re)join is using the radio: a rejoin step machine
  // is running, an STA attempt is in flight, a retry is pending, or the
  // give-up teardown is walking back to AP-only. Classic BT (~104 kB) must
  // not start or stay up then: it drops the free heap under the 32 kB STA
  // floor, freezes the rejoin step machine (wifiApiOk false) and the join is
  // abandoned after SWITCH_HEAP_DEFER_MAX_MS with no retry left (seen on
  // hardware 2026-12-12: "external router displays properly but not working").
  bool staJoinInProgress() const;

  // True only while :80/:81 actually serve (not page-off, not AP-parked).
  bool pageServerIsOn() const { return !pageOff_ && !apSuspended_; }

  // Heap gate for a second live link; refusal latches and reports via LINKCAP.
  bool admitSecondLink();

  // 1 = simultaneous-link capacity available, 0 = refused/low heap/parked.
  int linkCapCode() const;

  void clearLinkCapRefusal() { linkCapRefused_ = false; }

  // Exclusive link ownership: own AP parked while Bluetooth owns the link.
  // Transport setting is untouched; resumeAP() brings the beacon back.
  bool apSuspended() const { return apSuspended_; }

  void suspendAP();

  void resumeAP();

  // 2026-12-14 (owner device test, ported from 2WD 3.0.19): while Bluetooth
  // serves, the Wi-Fi radio is OFF (WIFI_OFF), not just parked. The driver
  // stays alive under suspendAP(), so a router join while Bluetooth is up
  // froze the car; with the radio off nothing can join or starve.
  void radioOffForBt();
  void radioOnAfterBt();
  bool radioDown() const { return radioDown_; }

  // Re-prove and re-open the own hotspot after a failed bring-up pass.
  bool forceApUp();

  uint8_t apStationCount() const;
  bool apIsUp();

  void setOtherLinkParked(bool parked) { otherLinkParked_ = parked; }

  // True while a phone is associated to the own AP (set from the AP event, so
  // no Wi-Fi API call is needed at the ~20 kB BT-live heap).
  bool apStationPresent();

  // Bluetooth owns the link: free the HTTP/WS/mDNS stack, keep the beacon.
  void parkServingForBt();

  // Serving comes back (Wi-Fi won, or Bluetooth let go).
  void restoreServingAfterBt();

  bool servingParked() const { return servingParked_; }

  bool handleRouterCommand(const char* cmd);

  // Load stored router credentials from NVS (setup() only, never at ctor).
  void loadStoredWifi();

  void loadSavedRouters();

  // Record this firmware's version mark in NVS (re-flash keeps routers).
  bool markFirmwareVersion();

  void buildNetworksLine(char* buf, size_t bufLen);
  void buildNetworksJson(char* buf, size_t bufLen);

  static void redactForAck(const char* cmd, char* out, size_t outLen);

  bool startScan();
  void runScanIfDue();
  void collectScanIfDone();

  bool startBootReachabilityScan();
  void serviceBootReachabilityScan();

  void buildScanLine(char* buf, size_t bufLen) const;

  size_t buildScanJson(char* buf, size_t bufLen) const;

  const char* storedSsid() const { return storedSsid_; }

  void joinedSsid(char* out, size_t outLen) const;

  enum RejoinStep : uint8_t {
    REJOIN_STEP_IDLE = 0,
    REJOIN_STEP_MODE,
    REJOIN_STEP_MODE_WAIT,
    REJOIN_STEP_AP,
    REJOIN_STEP_RAISE,
    REJOIN_STEP_BEGIN,
  };

  void updateApPowerPolicy();
  uint32_t staConnectedAtMs_;

  bool wifiEnabled_ = DEFAULT_WIFI_ENABLED;
  // 2026-12-14: the Wi-Fi radio is off because Bluetooth owns the link.
  bool radioDown_ = false;
  bool btEnabled_ = DEFAULT_BT_ENABLED;
  bool bootAutojoin_ = false;

  bool linkCapRefused_ = false;  void advanceRejoinStep();
  uint8_t rejoinStep_;

  unsigned long modeWaitStartMs_;
  uint8_t modeDropAttempts_;

  enum GiveUpStep : uint8_t {
    GIVEUP_IDLE = 0,
    GIVEUP_DISCONNECT,
    GIVEUP_MODE,
    GIVEUP_AP,
  };
  void giveUpStepMachine();
  uint8_t giveUpStep_;

  bool switchRadioMayRun();

  void abandonSwitchOnLowHeap();

  void noteRadioStep(const char* step);

  bool staBusy() const;

  bool mdnsPending_;
  unsigned long lastMdnsRetryMs_;

  void saveLastGoodRouter();
  void armBootAutoJoin();
  char lastGoodSsid_[ROUTER_SSID_LEN];
  char lastGoodPass_[ROUTER_PASS_LEN];

  unsigned long staTimeoutMs_;
  uint8_t staRetryCap_;

  const char* apBroadcastId() const { return apName_.length() > 0 ? apName_.c_str() : ""; }

  void currentIp(char* buf, size_t bufLen);

  static WebServerComm* instance() { return instanceForWs; }

  static void boardIdHex(char* out, size_t outLen);

  const String& lastWifiReply() const { return lastWifiReply_; }
  void clearLastWifiReply() { lastWifiReply_ = ""; }

  bool handleFactoryCommand(const char* cmd);

  bool handleLogCommand(const char* cmd);

  void syncEpoch(uint32_t epochSeconds);

  uint32_t nowEpoch() const;

  uint32_t configEpoch() const { return configEpoch_; }

  bool isRunning() const;

  bool hasWsClients();

  bool broadcastDeferred();
  bool isStaJoined() const;

  size_t available() override;
  int read() override;
  size_t readBytes(char* buf, size_t len, unsigned long timeoutMs = 0) override;
  int peek() override;
  size_t write(const char* buf, size_t len) override;
  bool send(const char* msg) override;
  void flush() override;
  bool connected() override;

  bool queuePush(const char* s);
  bool queuePopChar(char* out);
  void queueClear();

  void refreshExtraInfo();

  static constexpr const char* MDNS_HOSTNAME = "genum-car";
  void startMdns();
  void stopMdns();
  bool mdnsRunning_;

  void markClientDropped();

private:
  void handleRoot();
  void handleMove(const char* cmd);
  void handleSpeed();
  void handleMode();
  void handleStatus();
  void handleNotFound();
  void buildStatusJson(char* buf, size_t bufLen);

  void stampConfigWrite(Preferences& p);

  void armHttpGuard();
  void serveRootBounded();

  void setupWebSocket();
  void handleWebSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length);
  void broadcastStatus();

  char cmdQueue[CMD_QUEUE_LEN][CMD_BUF_LEN];
  size_t cmdHead;
  size_t cmdTail;
  size_t cmdCount;
  size_t readPos;

  bool connectingPending_;
  bool pendingRejoin_;

  bool rejoinFromRouter_ = false;

  uint32_t lastLinkUpMs_ = 0;

  bool retryBeginPending_;
  unsigned long connectStartMs_;
  unsigned long lastWifiRetryMs_;

  uint8_t staRetryCount_;
  bool staGiveUpLogged_;

  bool staRetryDeferLogged_ = false;

  bool switchDeferStreak_ = false;
  unsigned long switchDeferSinceMs_ = 0;

  unsigned long lastApRetryMs_;

  WebServer server{80};

  bool pageOff_;

  bool pageServerMustBeHeld() const;

  void setPageOff(bool on);

  void serveGhostPage();
  WebSocketsServer ws{WS_PORT};
  bool serverRunning;
  bool startedAsAP;

  bool apRunning_;

  bool apSuspended_ = false;

  bool otherLinkParked_ = false;

  bool servingParked_ = false;

  // millis() when serving was last parked (see WIFI_API_PARK_MIN_MS).
  unsigned long servingParkedAtMs_ = 0;

  bool apTxPowerLow_;

  ModeManager* modeManager;

  bool hasStoredWifi_;

  bool bootJoinPending_ = false;
  uint32_t bootJoinStartMs_ = 0;

  uint32_t switchStartMs_ = 0;
  char storedSsid_[33];
  char storedPass_[65];

  char savedRouterSsid_[MAX_SAVED_ROUTERS][ROUTER_SSID_LEN];
  char savedRouterPass_[MAX_SAVED_ROUTERS][ROUTER_PASS_LEN];
  int savedRouterCount_;

  String lastWifiReply_;

  bool epochSynced_;
  uint32_t epochBase_;
  unsigned long epochSetMs_;
  uint32_t configEpoch_;

  struct ScannedNetwork {
    char ssid[33];

    char bssid[18];
    int32_t rssi;

    uint8_t channel;
    bool open;
  };
  bool scanPending_;

  bool statusDeferStreak_ = false;
  unsigned long statusDeferSinceMs_ = 0;
  uint32_t scanFloorRefusals_ = 0;
  bool scanBusy_;
  unsigned long scanStartMs_;
  unsigned long scanWaitMs_;
  int scanCount_;
  std::vector<ScannedNetwork> scanNetworks_;

  bool bootScanArmed_ = false;
  bool bootScanKicked_ = false;
  unsigned long bootScanWaitMs_ = 0;

  String apName_;

  char pendingModeBuf[32];
  unsigned long pendingModeAtMs;

  void updateExtraInfo();

  void startOwnAP();

  bool showReservedEntry() const;

  static WebServerComm* instanceForWs;
};
