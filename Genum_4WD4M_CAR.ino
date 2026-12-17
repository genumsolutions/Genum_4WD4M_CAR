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

// FACTORY;RESET: after the ack rides one STATE frame, restart so the car comes
// back with every stored value at its default. 0 = no restart pending.
static unsigned long factoryRestartAtMs = 0;
// App "Restart car" button (RESTART / REBOOT): stop the drive, ack, then
// restart WITHOUT wiping any stored setting. 0 = no restart pending.
static unsigned long softRestartAtMs = 0;

// Exclusive-link-ownership park state (reset by the LINK;DROP hook below).
static bool btParked = false;
static bool wifiParked = false;
static unsigned long linkIdleSinceMs = 0;

void setup() {
  Serial.begin(115200);
  delay(50);

  // One-shot clean slate for this release: erase everything the car stored
  // (routers, toggles, mode/speed, page state, counters) so the first boot of
  // 3.0.14 starts from defaults. The mark lives in its own namespace, so this
  // runs ONCE and FACTORY;RESET does not trigger it again.
  {
    Preferences meta;
    if (meta.begin("botmeta", false)) {
      constexpr uint32_t CLEAN_SLATE_MARK = 0x3014u;
      if (meta.getUInt("clean_slate", 0) != CLEAN_SLATE_MARK) {
        Preferences cfg;
        if (cfg.begin("botcfg", false)) {
          cfg.clear();
          cfg.end();
        }
        meta.putUInt("clean_slate", CLEAN_SLATE_MARK);
        Serial.println("[BOOT] release clean slate: stored car data erased");
      }
      meta.end();
    }
  }

  // Record WHY the car is booting (persisted; survives unplug/replug).
  // First, before anything allocates, so heapAtBoot is the true boot heap.
  crashLogBegin();

  // Pre-initialise the VFS/UART stdout lock while the heap is still ~180 kB.
  // uart_write creates that recursive mutex lazily; if the FIRST stdio write
  // comes from another task (mDNS/lwIP on the tcpip thread) with a starved
  // heap, xQueueCreateMutex() returns NULL and lock_init_generic() aborts.
  printf("\n");
  fflush(stdout);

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
      // The app closes Bluetooth and dials the WS ~350 ms later, so the hotspot
      // and the page must be back NOW, not after the idle hold.
      // 2026-12-14: radioOnAfterBt() also brings the radio back if the BT
      // session had powered it down; resumeAP() covers the plain park.
      webServerComm.radioOnAfterBt();
      webServerComm.resumeAP();
      webServerComm.restoreServingAfterBt();
      modeManager.onLinkLost();
      modeManager.queueReply("LINK;DROPPED");
      modeManager.sendState();
      return true;
    }
    // App "Restart car" button: ack over STATE, stop the drive, reboot clean
    // (no settings wiped). Works over every transport in every mode.
    if (strcasecmp(cmd, "RESTART") == 0 || strcasecmp(cmd, "REBOOT") == 0) {
      Serial.println("[CMD] RESTART");
      modeManager.onLinkLost();
      modeManager.queueReply("RESTART;OK");
      modeManager.sendState();
      softRestartAtMs = millis();
      if (softRestartAtMs == 0) softRestartAtMs = 1;
      return true;
    }
    if (strncasecmp(cmd, "RAMP", 4) == 0) {
      bool on = true;
      const char* p = cmd + 4;
      while (*p == ';' || *p == ' ' || *p == ':') p++;
      if (*p) {
        if (strcasecmp(p, "OFF") == 0 || strcmp(p, "0") == 0) on = false;
        else if (strcasecmp(p, "ON") == 0 || strcmp(p, "1") == 0) on = true;
      }
      modeManager.setRampEnabled(on);
      Serial.printf("[CMD] RAMP %s\n", on ? "ON" : "OFF");
      modeManager.queueReply(on ? "RAMP;OK;1" : "RAMP;OK;0");
      modeManager.sendState();
      return true;
    }
    // Receipt trace for provisioning/system lines only (drive verbs are far
    // too frequent to log): answers "did the car ever see FACTORY;RESET /
    // ROUTERS;USE" from the serial log alone. The 2026-12-12 device test had
    // zero FACTORY lines although the user tapped Reset car - either the app
    // never sent it or the serving stack was parked when it arrived.
    if (strncasecmp(cmd, "LINK", 4) == 0 || strncasecmp(cmd, "ROUTERS", 7) == 0 ||
        strncasecmp(cmd, "WIFICFG", 7) == 0 ||
        strncasecmp(cmd, "FACTORY", 7) == 0 || strncasecmp(cmd, "TIME", 4) == 0 ||
        strncasecmp(cmd, "LOG", 3) == 0) {
      Serial.printf("[CMD] %s\n", cmd);
    }
    const bool isRouterCmd = webServerComm.handleRouterCommand(cmd);
    const bool isWifiCmd = webServerComm.handleWifiConfigCommand(cmd);

    const bool isFactoryCmd = webServerComm.handleFactoryCommand(cmd);

    const bool isLogCmd = webServerComm.handleLogCommand(cmd);
    if (!isRouterCmd && !isWifiCmd && !isFactoryCmd && !isLogCmd) return false;

    if (isFactoryCmd && webServerComm.lastWifiReply() == "FACTORY;CLEARED") {
      modeManager.factoryResetState();
      // Give the app time to receive the FACTORY;CLEARED reply, then reboot.
      factoryRestartAtMs = millis();
      if (factoryRestartAtMs == 0) factoryRestartAtMs = 1;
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

  modeManager.setAuxComm(&btComm);  // Bluetooth = aux transport
  modeManager.setComm(&webServerComm);  // comm_ = always-on web transport

  // Return to the last-switched router only when boot_autojoin is ON. Armed
  // BEFORE Bluetooth on purpose: the first join attempt needs the ~100 kB the
  // classic BT stack would otherwise take, and starting BT mid-join starves
  // the association below the 32 kB STA floor (core-0 abort, the "freezes
  // after some time" reset loop).
  if (wifiEnabledAtBoot) webServerComm.armBootAutoJoin();

  // BT after the boot join's FIRST attempt, or immediately when no boot join
  // is in flight. loop() lifts the hold as soon as bootJoinBusy() clears.
  if (btEnabledAtBoot) {
    if (!webServerComm.bootJoinBusy()) {
      btUp = ensureBtAdvertising();
      if (!btUp) btUp = btComm.begin();
      Serial.printf("[BOOT] Bluetooth bring-up=%d name=%s\n",
                    btUp ? 1 : 0, BT_SPP_NAME);
    } else {
      Serial.println("[BOOT] Bluetooth held until the boot router join resolves");
    }
  }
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

  // Liveness, tightened 2026-12-12 after the device test: a phone merely
  // ASSOCIATED to the hotspot (station present, no page/WS yet) must not park
  // Bluetooth - the owner's "BT does not connect while the phone is on the
  // car's Wi-Fi" was exactly this: btComm.stop() ran on association, before
  // the app could ever open SPP. Mere association NEVER counts (S-04 parity
  // with the 2WD car): wifiLive is a real WS client or a router join in
  // progress only. The earlier station-present term was removed because,
  // with BT parked, `!btLive` stayed true forever and association alone
  // held BT down indefinitely. A router join outranks a BT client outright
  // because BT's ~104 kB starves the join below the 32 kB STA floor.
  const bool btLive = btUp && btComm.connected();
  const bool wifiLive = webServerComm.hasWsClients() ||
                        webServerComm.staJoinInProgress();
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
        // 2026-12-14: the radio went OFF for Bluetooth; put it back properly
        // (2WD pattern) instead of a bare resumeAP().
        webServerComm.radioOnAfterBt();
        wifiParked = false;
      }
      // The phone is on the hotspot: bring the page/WS stack back now that
      // Bluetooth's ~104 kB has been released. (radioOnAfterBt above already
      // resumed the AP; restoreServingAfterBt only re-proves the stack.)
      webServerComm.restoreServingAfterBt();
      webServerComm.setOtherLinkParked(true);
      Serial.printf("[LINK] Wi-Fi owns the link - Bluetooth parked until disconnect "
                    "(free=%u)\n",
                    static_cast<unsigned>(ESP.getFreeHeap()));
    }
    return;
  }

  if (btLive) {
    if (!wifiParked) {
      // Keep the beacon AND the server up. suspendAP() used to switch the
      // hotspot off here, which made Wi-Fi reconnect impossible: the phone had
      // no SSID to join until the SPP socket eventually detached (and it often
      // did not). A Wi-Fi client that connects now wins the next arbitration
      // pass and stops Bluetooth, which is the documented "Wi-Fi wins" rule.
      wifiParked = true;
      btParked = false;
      webServerComm.setOtherLinkParked(true);
      // One radio at a time, for real: classic BT + softAP + the page stack do
      // not fit in 320 kB (19.6 kB free measured, and esp_wifi panics there).
      // Parking only the server was worse than useless - the page was dead
      // while Bluetooth ran, and a second Wi-Fi connect had no WS listener.
      // The hotspot is suspended (frees ~58 kB) and resumeAP() puts it back the
      // moment Bluetooth lets go, including the app's explicit LINK;DROP;BT.
      // 2026-12-14: radio OFF, not just parked (2WD pattern) - see
      // WebServerComm::radioOffForBt().
      webServerComm.radioOffForBt();
      Serial.printf("[LINK] Bluetooth owns the link - own AP parked for "
                    "Wi-Fi takeover (free=%u)\n",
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
    // 2026-12-14: radio back ON after Bluetooth (2WD pattern).
    webServerComm.radioOnAfterBt();
    wifiParked = false;
  }
  webServerComm.restoreServingAfterBt();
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

  // 2026-12-14 (2WD pattern): never pump Wi-Fi work while Bluetooth owns the
  // link and the radio is OFF. webUp stays true, so handle() would run the
  // rejoin machines against a dead driver for the whole Bluetooth session.
  if (webUp && !webServerComm.radioDown()) {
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

    // Hold classic BT until the boot router join's first attempt resolves,
    // AND for any later router join/retry: starting it mid-join drops the
    // heap under the 32 kB STA floor and the step machine is silently
    // abandoned (seen on hardware 2026-12-12).
    if (shouldStartBt && (webServerComm.bootJoinBusy() ||
                            webServerComm.staJoinInProgress())) {
      shouldStartBt = false;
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

  // FACTORY;RESET asks for a real restart once the ack has gone out.
  if (factoryRestartAtMs != 0 && (millis() - factoryRestartAtMs) >= 1500) {
    Serial.println("[FACTORY] restarting car with default state");
    delay(50);
    ESP.restart();
  }
  // App RESTART request: give the RESTART;OK reply time to leave, then reboot.
  if (softRestartAtMs != 0 && (millis() - softRestartAtMs) >= 800) {
    Serial.println("[RESTART] restarting car on app request");
    delay(50);
    ESP.restart();
  }

  maybeCheckSupplyAndBTWatchdog();

  if (ESP.getFreeHeap() < HEAP_CRITICAL_BYTES) {
    Serial.printf("[EMERGENCY] Low heap %d — stopping motors\n", ESP.getFreeHeap());
    motor.drive(Action::STOP, 0);
    delay(50);
  }

  yield();
}
