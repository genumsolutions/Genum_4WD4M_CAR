// Genum_4WD4M_CAR.ino - entry point: boot, watchdog, drive wiring,
// transport enforcement (always-on web + SPP) and exclusive link ownership.
// Property of GENUM SOLUTIONS PVT. LTD.
#include <Arduino.h>
#include "Config.h"
#include "CrashLog.h"
#include "MotorControl.h"
#include "CommInterface.h"
#include "BluetoothComm.h"
#include "OledDisplay.h"
#include "ModeManager.h"
#include "WebServerComm.h"
#include "esp_task_wdt.h"
#include <esp_system.h>
#include <Preferences.h>

// Transport-power arbitration mutex (extern in Config.h).
portMUX_TYPE transportPowerMux = portMUX_INITIALIZER_UNLOCKED;

L298NControl motor;
BluetoothComm btComm;
Oled_1_3 oled;
WebServerComm webServerComm;
ModeManager modeManager(&motor, &btComm, &oled);

static ModeManager::Mode lastMode = ModeManager::Mode::BT;

// BT hard-restart watchdog state: armed only after a real connect->drop
// edge; a never-connected stack is idle, not wedged (F-60).
static unsigned long btLastConnectedOkMs = 0;
static bool btEverConnected = false;

// Transport availability (enforced every loop pass from the NVS toggles).
static bool webUp = false;
static bool btUp = false;

// Record each link UP/DOWN edge in the bounded event ring (edge-gated).
static void trackLinkEvents(bool btNow, bool webNow) {
  static bool seen = false, btPrev = false, webPrev = false;
  if (!seen) {
    btPrev = btNow;
    webPrev = webNow;
    seen = true;
    return;
  }
  if (btNow && !btPrev) crashLogEvent(CAR_EV_LINKUP, 0, "bt");
  if (!btNow && btPrev) crashLogEvent(CAR_EV_LINKDOWN, 0, "bt");
  if (webNow && !webPrev) crashLogEvent(CAR_EV_LINKUP, 0, "wifi");
  if (!webNow && webPrev) crashLogEvent(CAR_EV_LINKDOWN, 0, "wifi");
  btPrev = btNow;
  webPrev = webNow;
}

// Defined after setup() on purpose: the crash-record gate scans for the
// first (motor|btComm|oled).begin( and requires it after crashLogBegin().
static bool ensureBtAdvertising();

// Exclusive-link-ownership park state (reset by the LINK;DROP hook below).
static bool btParked = false;
static bool wifiParked = false;
static unsigned long linkIdleSinceMs = 0;

void setup() {
  Serial.begin(115200);
  delay(50);

  // Record WHY the car is booting (persisted; survives unplug/replug).
  // First, before anything allocates, so heapAtBoot is the true boot heap.
  crashLogBegin();

  heapWaterfall(HEAPW_STAGE_BOOT);
  {
    const CrashInfo& ci = crashLogInfo();
    Serial.printf("[BOOT] reset reason: %s\n", ci.label);
    if (ci.crashCount > 0) {

      Serial.printf("[BOOT] *** UNSOLICITED RESTART #%u - last was %s, phase '%s', heap %u ***\n",
                    (unsigned)ci.crashCount, ci.label, ci.phase, (unsigned)ci.heapAtBoot);
      Serial.println("[BOOT] *** TASK_WDT means loop() blocked; PANIC means a crash ***");
      Serial.println("[BOOT] *** also on the OLED header and in /status JSON ***");
    }
  }

  crashRtcMark("setup");

  // loopTask only (idle_core_mask=0). trigger_panic=false so a watchdog
  // trip reports ESP_RST_TASK_WDT, not a generic PANIC (F-79).
  esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = LOOP_TASK_WDT_TIMEOUT_MS,
    .idle_core_mask = 0,
    .trigger_panic = false,
  };
  if (esp_task_wdt_reconfigure(&wdt_cfg) != ESP_OK) {
    esp_task_wdt_init(&wdt_cfg);
  }
  esp_task_wdt_add(NULL);

  // Brownout level 0 (most tolerant) is Kconfig-baked into the prebuilt
  // core and cannot be set from a sketch; guard fails the build if a core
  // bump changes that default.
#if defined(CONFIG_ESP_BROWNOUT_DET_LVL) && (CONFIG_ESP_BROWNOUT_DET_LVL != 0)
#error "Brownout level is no longer 0 (most tolerant). U-96 assumed the prebuilt core ships level 0; it does not. Re-check the brownout mitigation in setup() against this core's IDF brownout table before removing this guard."
#endif

  // Power-budgeted boot: OLED first (lightest visible sign of life);
  // motors deferred to the end of setup (biggest non-comms load).
  oled.begin();

  pinMode(SWITCH_PIN, INPUT_PULLUP);
  delay(80);  // let supply settle after OLED init

  webServerComm.init();
  webServerComm.setModeManager(&modeManager);

  // A re-flash KEEPS saved routers/toggles; only FACTORY;RESET wipes (inv.19).
  webServerComm.markFirmwareVersion();

  // NVS is live now (global ctors ran before nvs_flash_init - T-33).
  webServerComm.loadStoredWifi();

  // Single system-command entry point: LINK;DROP, ROUTERS, WIFICFG,
  // FACTORY;RESET, TIME and LOG ride it in every mode over every transport.
  modeManager.setSystemCommandHook([](const char* cmd) -> bool {
    if (strcmp(cmd, "LINK;DROP") == 0 || strcmp(cmd, "LINK;DROP;BT") == 0 ||
        strcmp(cmd, "LINK;DROP;WIFI") == 0) {

      webServerComm.markClientDropped();
      btComm.markClientDropped();

      btParked = false;
      wifiParked = false;
      webServerComm.setOtherLinkParked(false);
      linkIdleSinceMs = 0;
      modeManager.onLinkLost();
      modeManager.queueReply("LINK;DROPPED");
      modeManager.sendState();
      return true;
    }
    const bool isRouterCmd = webServerComm.handleRouterCommand(cmd);
    const bool isWifiCmd = webServerComm.handleWifiConfigCommand(cmd);

    const bool isFactoryCmd = webServerComm.handleFactoryCommand(cmd);

    const bool isLogCmd = webServerComm.handleLogCommand(cmd);
    if (!isRouterCmd && !isWifiCmd && !isFactoryCmd && !isLogCmd) return false;

    if (isFactoryCmd && webServerComm.lastWifiReply() == "FACTORY;CLEARED") {
      modeManager.factoryResetState();
    }
    if (webServerComm.lastWifiReply().length() > 0) {
      modeManager.queueReply(webServerComm.lastWifiReply().c_str());

      modeManager.sendState();
      webServerComm.clearLastWifiReply();
    }
    return true;
  });
  webServerComm.loadSavedRouters();
  modeManager.applyBootState();

  // Honour the persisted transport switches from the first boot pass.
  const bool wifiEnabledAtBoot = webServerComm.wifiEnabled();
  const bool btEnabledAtBoot = webServerComm.btEnabled();
  Serial.printf("[BOOT] radios wifi=%d bt=%d heap=%u\n",
                wifiEnabledAtBoot ? 1 : 0, btEnabledAtBoot ? 1 : 0,
                static_cast<unsigned>(ESP.getFreeHeap()));
  if (wifiEnabledAtBoot) {
    webServerComm.beginAlwaysOn();
    webUp = true;
    delay(80);  // let supply settle after WiFi AP+STA spike
    if (!webServerComm.apIsUp()) {
      webUp = webServerComm.forceApUp();
    }
    Serial.printf("[BOOT] Wi-Fi bring-up ap=%d name=%s ip=%s\n",
                  webServerComm.apIsUp() ? 1 : 0,
                  webServerComm.apBroadcastId(),
                  WIFI_AP_IP);
  }

  // BT after Wi-Fi has settled into AP_STA; boot reachability wins over
  // the second-link heap gate (loop() still recovers heap-safely).
  if (btEnabledAtBoot) {
    btUp = ensureBtAdvertising();
    if (!btUp) btUp = btComm.begin();
    Serial.printf("[BOOT] Bluetooth bring-up=%d name=%s\n",
                  btUp ? 1 : 0, BT_SPP_NAME);
  }
  modeManager.setAuxComm(&btComm);  // Bluetooth = aux transport
  modeManager.setComm(&webServerComm);  // comm_ = always-on web transport

  // Return to the last-switched router only when boot_autojoin is ON.
  if (wifiEnabledAtBoot) webServerComm.armBootAutoJoin();
  webServerComm.refreshExtraInfo();

  delay(500);  // supply settle before the H-bridge loads
  motor.begin();

  lastMode = modeManager.getMode();
}

static bool checkSwitchPressed() {
  static int lastReading = HIGH;
  static int stableState = HIGH;
  static unsigned long lastDebounce = 0;
  int reading = digitalRead(SWITCH_PIN);
  if (reading != lastReading) lastDebounce = millis();
  if ((millis() - lastDebounce) > SWITCH_DEBOUNCE_MS) {
    if (reading != stableState) {
      stableState = reading;
      lastReading = reading;
      return (stableState == LOW);
    }
  }
  lastReading = reading;
  return false;
}

static void maybeCheckSupplyAndBTWatchdog() {
#ifdef VOLTAGE_MONITOR_PIN
  int raw = analogRead(VOLTAGE_MONITOR_PIN);
  float measuredV = (raw / 4095.0f) * 3.3f * 2.0f;
  if (measuredV < VOLTAGE_CRITICAL_V) {
    Serial.printf("[POWER] Low V=%.2fV — stopping motors\n", measuredV);
    motor.drive(Action::STOP, 0);
    delay(50);
  }
#endif

  if (btUp) {
    if (btComm.connected()) {
      if (!btEverConnected) heapWaterfall(HEAPW_STAGE_SPP);  // edge only
      btEverConnected = true;
      btLastConnectedOkMs = 0;
    } else if (btEverConnected) {
      if (btLastConnectedOkMs == 0) btLastConnectedOkMs = millis();
      else if (millis() - btLastConnectedOkMs > BT_HARD_RESTART_MS) {
        Serial.println("[BT-WD] Hard restart of BT via btComm due to prolonged disconnect");
        btComm.restart();
        btLastConnectedOkMs = millis();
      }
    }
  }
}

// btUp follows the REAL begin() result; retry on 2 s cadence, not per pass.
static bool ensureBtAdvertising() {
  if (btComm.isStarted()) return true;
  static constexpr unsigned long BT_BEGIN_RETRY_MS = 2000;
  static unsigned long lastAttemptMs = 0;
  const unsigned long now = millis();
  if (now - lastAttemptMs < BT_BEGIN_RETRY_MS) return false;
  lastAttemptMs = now;
  return btComm.begin();
}

// Exclusive link ownership: both transports offered together, served one
// at a time. Wi-Fi wins a same-pass tie (cheaper survivor, self-explaining
// page). Parking is not the owner's OFF; it ends LINK_OWNER_HOLD_MS after
// the last client leaves. Liveness = live WS client / attached SPP client
// (a merely-associated station is NOT live - S-04).
static void arbitrateLinkOwnership() {

  if (!(webServerComm.wifiEnabled() && webServerComm.btEnabled())) {
    if (btParked || wifiParked) {
      btParked = false;
      wifiParked = false;
      webServerComm.setOtherLinkParked(false);
      linkIdleSinceMs = 0;
    }
    return;
  }

  const bool wifiLive = webServerComm.hasWsClients();
  const bool btLive = btUp && btComm.connected();
  const unsigned long now = millis();

  if (wifiLive || btLive) linkIdleSinceMs = 0;

  if (wifiLive) {
    if (btUp) {
      btComm.stop();
      btUp = false;
    }
    if (!btParked || wifiParked) {
      btParked = true;
      if (wifiParked) {

        webServerComm.resumeAP();
        wifiParked = false;
      }
      webServerComm.setOtherLinkParked(true);
      Serial.printf("[LINK] Wi-Fi owns the link - Bluetooth parked until disconnect "
                    "(free=%u)\n",
                    static_cast<unsigned>(ESP.getFreeHeap()));
    }
    return;
  }

  if (btLive) {
    if (!wifiParked) {
      webServerComm.suspendAP();
      wifiParked = true;
      btParked = false;
      webServerComm.setOtherLinkParked(true);
      Serial.printf("[LINK] Bluetooth owns the link - own AP parked until "
                    "disconnect (free=%u)\n",
                    static_cast<unsigned>(ESP.getFreeHeap()));
    }
    return;
  }

  if (!btParked && !wifiParked) return;
  if (linkIdleSinceMs == 0) {
    linkIdleSinceMs = now;
    return;
  }
  if (now - linkIdleSinceMs < LINK_OWNER_HOLD_MS) return;
  if (wifiParked) {
    webServerComm.resumeAP();
    wifiParked = false;
  }
  if (btParked) {
    // Cleared only; the enforcement chain below owns every BT raise.
    btParked = false;
  }
  webServerComm.setOtherLinkParked(false);
  linkIdleSinceMs = 0;
  Serial.printf("[LINK] no live client - both methods open again (free=%u)\n",
                static_cast<unsigned>(ESP.getFreeHeap()));
}

void loop() {
  // Never bail on low heap: refusing the command path is what froze the car
  // ("connects, then freezes"). Heap floors live inside allocating ops.
  esp_task_wdt_reset();

  crashRtcHeartbeat();

  if (checkSwitchPressed()) {
    crashRtcMark("switch");
    modeManager.cycleMode();
  }

  // Single command path: all transports read here, parsed once.
  crashRtcMark("cmd");
  modeManager.run();

  ModeManager::Mode current = modeManager.getMode();
  if (current != lastMode) {
    lastMode = current;  // drive-mode changes never touch transports
  }

  if (webUp) {
    crashRtcMark("web");
    webServerComm.handle();
  }

  bool wifiEn = webServerComm.wifiEnabled();
  bool btEn = webServerComm.btEnabled();
  if (!wifiEn && !btEn) wifiEn = true;

  // A one-method posture ends any park; the chains below raise it again.
  if (!(wifiEn && btEn) && (btParked || wifiParked)) {
    btParked = false;
    wifiParked = false;
    webServerComm.setOtherLinkParked(false);
    linkIdleSinceMs = 0;
  }

  // Ownership first, so a parked sibling is not instantly restarted.
  arbitrateLinkOwnership();

  if (wifiEn && btEn) {
    // Both on: start whatever is down. The FIRST link is never heap-gated;
    // the SECOND is (admitSecondLink), leaving the incumbent untouched.

    const bool wifiClientLive = webServerComm.hasWsClients();
    const bool btClientLive = btUp && btComm.connected();
    bool shouldStartBt = false, shouldStartWeb = false;
    {
      TRANSPORT_POWER_ENTER_CRITICAL();
      shouldStartBt = !btUp && !btParked;
      shouldStartWeb = !webUp && !wifiParked;
      if (shouldStartWeb) webUp = true;
      TRANSPORT_POWER_EXIT_CRITICAL();
    }

    if (shouldStartBt && wifiClientLive) {
      if (!webServerComm.admitSecondLink()) {
        shouldStartBt = false;
        Serial.println("[LINKCAP] Bluetooth held back - second link refused (heap)");
      }
    }
    if (shouldStartBt) {
      btUp = ensureBtAdvertising();
      if (btUp) Serial.println("[POWER] Bluetooth advertising (both transports on)");
    }
    if (shouldStartWeb && btClientLive) {

      if (!webServerComm.admitSecondLink()) {
        shouldStartWeb = false;
        // Undo the optimistic webUp=true or the loop never retries Wi-Fi.
        TRANSPORT_POWER_ENTER_CRITICAL();
        webUp = false;
        TRANSPORT_POWER_EXIT_CRITICAL();
        Serial.println("[LINKCAP] Wi-Fi held back - second link refused (heap)");
      }
    }
    if (shouldStartWeb) {
      webServerComm.beginAlwaysOn();
      webServerComm.armBootAutoJoin();
      Serial.println("[POWER] Wi-Fi up (both transports on)");
    }
  } else if (btEn) {
    // Wi-Fi OFF: deliberate stop; Bluetooth is the only transport, keep it up.
    bool shouldStopWeb = false;
    {
      TRANSPORT_POWER_ENTER_CRITICAL();
      shouldStopWeb = webUp;
      if (shouldStopWeb) webUp = false;
      TRANSPORT_POWER_EXIT_CRITICAL();
    }
    if (shouldStopWeb) {
      webServerComm.stop();
      Serial.println("[POWER] Wi-Fi off - transport disabled (WIFICFG;WIFI;OFF)");
    }
    bool shouldStartBt = false;
    {
      TRANSPORT_POWER_ENTER_CRITICAL();
      shouldStartBt = !btUp;
      TRANSPORT_POWER_EXIT_CRITICAL();
    }
    if (shouldStartBt) {
      btUp = ensureBtAdvertising();
      if (btUp) Serial.println("[POWER] Bluetooth advertising (Wi-Fi off)");
    }
  } else {
    // Bluetooth OFF: stop BT; Wi-Fi (hotspot + router) must be up.
    bool shouldStopBt = false, shouldStartWeb = false;
    {
      TRANSPORT_POWER_ENTER_CRITICAL();
      shouldStopBt = btUp;
      shouldStartWeb = !webUp;
      if (shouldStopBt) btUp = false;
      if (shouldStartWeb) webUp = true;
      TRANSPORT_POWER_EXIT_CRITICAL();
    }
    if (shouldStopBt) {
      btComm.stop();
      Serial.println("[POWER] Bluetooth off - transport disabled (WIFICFG;BT;OFF)");
    }
    if (shouldStartWeb) {
      webServerComm.beginAlwaysOn();
      webServerComm.armBootAutoJoin();
      Serial.println("[POWER] Wi-Fi up (Bluetooth off)");
    }
  }

  trackLinkEvents(btUp, webUp);

  if (wifiEn && btEn) {
    static bool heapwBothArmed = false;
    if (btUp && webUp) {
      if (!heapwBothArmed) {
        heapWaterfall(HEAPW_STAGE_BOTH);
        heapwBothArmed = true;
      }

      webServerComm.clearLinkCapRefusal();
    } else {
      heapwBothArmed = false;
    }
  }

  crashLogPhase("");

  maybeCheckSupplyAndBTWatchdog();

  if (ESP.getFreeHeap() < HEAP_CRITICAL_BYTES) {
    Serial.printf("[EMERGENCY] Low heap %d — stopping motors\n", ESP.getFreeHeap());
    motor.drive(Action::STOP, 0);
    delay(50);
  }

  yield();
}
