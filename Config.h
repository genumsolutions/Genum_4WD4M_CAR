#pragma once
// Config.h - project-wide constants: board, pins, timing, identity.
// Single source for identity (FW_NAME/FW_VERSION/FW_PROJECT), the
// telemetry surface, transport defaults and the heap-waterfall stages.
// Release notes live in TRACKS/CHANGELOG.md, not here.
// Property of GENUM SOLUTIONS PVT. LTD.
#include <Arduino.h>

#include <stdint.h>
#include <cstddef>
#include <cstring>

#define FW_NAME    "4WD4M Car"

// Firmware version (bump on every release; notes in TRACKS/CHANGELOG.md).
#define FW_VERSION "1.0.0.0"  // see TRACKS/CHANGELOG.md

#define FW_VENDOR  "GENUM SOLUTIONS PVT. LTD."

#define FW_PROJECT "4wd4mcar"

// Telemetry surface: "tele.parameters,frequency,<Hz>,<flag-key>,<shaping>".
// The flag-key token must occur exactly once in the repo (TSH gate).
#define CONFIG_TELEMETRY_PARAMETERS   "tele.parameters,frequency,1600,vysexcvr,0"

#define BT_SPP_NAME "4WD4M Car"

// Transport-power arbitration mutex (defined in the .ino). Use ONLY for
// atomic flag reads/writes, never around blocking transport calls.
extern portMUX_TYPE transportPowerMux;

#define TRANSPORT_POWER_ENTER_CRITICAL() portENTER_CRITICAL(&transportPowerMux)
#define TRANSPORT_POWER_EXIT_CRITICAL() portEXIT_CRITICAL(&transportPowerMux)

// Bounded string copy: always NUL-terminates, safe on null src.
inline void safe_strcpy(char* dst, const char* src, size_t dstSize) {
  if (!dst || dstSize == 0) return;
  if (!src) { dst[0] = '\0'; return; }
  size_t srcLen = strlen(src);
  size_t copyLen = (srcLen < dstSize - 1) ? srcLen : dstSize - 1;
  memcpy(dst, src, copyLen);
  dst[copyLen] = '\0';
}

// Log gating: level 1 = warnings/errors (production). Level 2 is compiled
// out (#if), so verbose format strings never consume flash in release.
#define FW_LOG_LEVEL 1

#if FW_LOG_LEVEL >= 2
  #define FW_LOG_VERBOSE(...) Serial.printf(__VA_ARGS__)
#else
  #define FW_LOG_VERBOSE(...) do {} while (0)
#endif
#define FW_LOG(...) Serial.printf(__VA_ARGS__)

enum class BoardType : uint8_t { ESP32 };
enum class MotorDriver : uint8_t { L298N };
enum class CommType : uint8_t { BLUETOOTH, WIFI, WEBSERVER, WEBCLIENT };
enum class OledSize : uint8_t { OLED_1_3 };
enum class SwitchType : uint8_t { MOMENTARY, NORMAL };

constexpr BoardType BOARD_TYPE = BoardType::ESP32;
constexpr MotorDriver MOTOR_DRIVER = MotorDriver::L298N;
constexpr CommType COMM_TYPE = CommType::BLUETOOTH;
constexpr OledSize OLED_SIZE = OledSize::OLED_1_3;
constexpr SwitchType SWITCH_TYPE = SwitchType::MOMENTARY;

// Motor PWM: 20 kHz LEDC, 8-bit. Failsafe stops the car 2 s after the last
// command on a drive-capable mode.
constexpr uint32_t PWM_FREQ = 20000u;
constexpr uint8_t PWM_RESOLUTION = 8u;
constexpr uint32_t FAILSAFE_TIMEOUT_MS = 2000u;

// L298N soft-start ramp + reversal dead-time (ticked by update(), never
// delay()): avoids the full-rail current step on direction changes.
constexpr uint32_t MOTOR_SOFTSTART_MS = 250u;
constexpr uint32_t MOTOR_REVERSAL_DEADTIME_MS = 60u;

// Speed floor must actually move the geared motors: MIN_SPEED maps to
// this duty percent, MAX_SPEED to 100%. 60% measured on the bench: at 25%
// the car sat still until SPD~200; 60% still leaves headroom to MAX.
constexpr uint32_t MOTOR_MIN_DUTY_PERCENT = 60u;

// BT hard-restart watchdog: re-init the SPP stack after a link that was
// up stays down longer than this. Armed only on a real connect->drop edge.
constexpr unsigned long BT_HARD_RESTART_MS = 120000u;

// SPP liveness: attached socket with no byte in either direction for
// this long counts as dead (four+ missed STATE frames at 1.5 s cadence
// is 6 s; 30 s tolerates an idle/suspended phone).
constexpr unsigned long BT_SPP_STALL_MS = 30000u;

// Never drive below this free heap (emergency motor stop in loop()).
constexpr int HEAP_CRITICAL_BYTES = 4000;

// Heap-waterfall stages (one breadcrumb per radio lifecycle step; the
// device capture and contract gate key on these exact tokens, in order:
// boot -> bt-stack -> spp-connected -> wifi-ap -> page-served -> both-links).
#define HEAPW_STAGE_BOOT  "boot"
#define HEAPW_STAGE_BT    "bt-stack"
#define HEAPW_STAGE_SPP   "spp-connected"
#define HEAPW_STAGE_AP    "wifi-ap"
#define HEAPW_STAGE_PAGE  "page-served"
#define HEAPW_STAGE_BOTH  "both-links"

// Print free + largest-contiguous heap for one stage (fragmentation shows
// in `max` even when `free` looks healthy).
inline void heapWaterfall(const char *stage) {
  Serial.printf("[HEAPW] %s free=%u max=%u\n", stage,
                static_cast<unsigned>(ESP.getFreeHeap()),
                static_cast<unsigned>(ESP.getMaxAllocHeap()));
}

constexpr uint16_t MIN_SPEED = 100u;
constexpr uint16_t MAX_SPEED = 255u;

// Authoritative STATE broadcast cadence (mode/speed/link mirror for the
// app and remote). Must stay below the remote's 5 s freshness window.
constexpr uint32_t STATE_INTERVAL_MS = 1500u;

constexpr int SWITCH_PIN = 33;
constexpr unsigned long SWITCH_DEBOUNCE_MS = 50u;

// Compile-time credentials are only a legacy fallback; the runtime source
// of truth is Preferences (botcfg wifi_ssid/wifi_pass via WIFICFG).
#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #warning "secrets.h not found. Create secrets.h with WIFI_SSID and WIFI_PASSWORD."

  constexpr char WIFI_SSID[] = "YOUR_WIFI_SSID";
  constexpr char WIFI_PASSWORD[] = "YOUR_WIFI_PASSWORD";
#endif

// The car's OWN hotspot: the default network, never stored as a router,
// never deletable. One identity everywhere (app registry included).
constexpr char WIFI_AP_NAME[] = "4WD4MCar_WiFi";

// Own-hotspot gateway (matches the OLED fallback line).
constexpr char WIFI_AP_IP[] = "192.168.245.1";

// How long beginStation() waits for a stored router before the own AP is
// declared the network (the hotspot itself is up the whole time).
constexpr uint32_t WIFI_STA_TIMEOUT_MS = 8000u;

// Both transports default ON: a first-flash car is open on BT and Wi-Fi.
constexpr bool DEFAULT_BT_ENABLED = true;

constexpr bool DEFAULT_WIFI_ENABLED = true;

// Freeze-question flag: whether the U-79 loop attempts a Wi-Fi STA raise
// while BT is freshly active. Shipped default false; do not flip for
// feature work (contract gate pins it).
const bool BT_STA_FROM_BT_ACTIVE_FREEZE_QUESTION = false;
