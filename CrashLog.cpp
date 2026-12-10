// CrashLog.cpp - persisted reboot record + bounded event ring.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "CrashLog.h"
#include <Arduino.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

static const char *PREF_NS = "botcfg";
static const char *KEY_BOOT   = "bcount";
static const char *KEY_CRASH  = "ccount";
static const char *KEY_REASON = "lreason";
static const char *KEY_HEAP   = "lheap";
static const char *KEY_PHASE  = "lphase";

static const char *KEY_ELOG   = "elog";
static const char *KEY_ELOGC  = "elogc";

static CarEvent s_ev[CAR_EVENT_CAP];
static uint16_t s_evCount = 0;

static const char *KEY_HEAPC = "lheapc";
static const char *KEY_MINH  = "lminh";
static const char *KEY_MILLI = "lmsec";
static const char *KEY_TASK  = "ltask";

#define CRASH_RTC_MAGIC 0x43344D52u
struct CrashRtc {
  uint32_t magic;
  uint32_t seq;
  uint32_t millis;
  uint32_t heap;
  uint32_t minHeap;
  char phase[24];
  char task[16];
};
RTC_NOINIT_ATTR static CrashRtc s_rtc;

static bool s_rtcPrevValid = false;
static CrashRtc s_rtcPrev;

static uint32_t s_bootMinHeap = 0;

static CrashInfo s_info;

static char s_livePhase[sizeof(s_info.phase)] = {0};

static char s_flashedPhase[sizeof(s_info.phase)] = {0};
static uint32_t s_lastPhaseWriteMs = 0;
static bool s_phaseWriteSeen = false;

static bool isFaultReset(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:
    case ESP_RST_EXT:
    case ESP_RST_DEEPSLEEP:
    case ESP_RST_SW:
      return false;
    default:
      return true;
  }
}

static const char *resetLabel(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWER_ON";
    case ESP_RST_EXT:       return "EXTERNAL_RESET";
    case ESP_RST_SW:        return "SOFTWARE_RESTART";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INTERRUPT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "OTHER_WDT";
    case ESP_RST_DEEPSLEEP: return "DEEP_SLEEP_WAKE";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "UNKNOWN";
  }
}

static void crashRtcTaskName(char *dst, size_t n) {
  const char *tn = pcTaskGetName(nullptr);
  if (tn == nullptr) tn = "";
  strncpy(dst, tn, n - 1);
  dst[n - 1] = '\0';
}

// Live phase marker written to RTC memory (survives a non-power reset).
void crashRtcMark(const char* phase) {
  const uint32_t h = ESP.getFreeHeap();
  if (s_bootMinHeap == 0 || h < s_bootMinHeap) s_bootMinHeap = h;
  if (phase != nullptr) {
    strncpy(s_rtc.phase, phase, sizeof(s_rtc.phase) - 1);
    s_rtc.phase[sizeof(s_rtc.phase) - 1] = '\0';
  }
  s_rtc.seq++;
  s_rtc.millis = millis();
  s_rtc.heap = h;
  if (s_rtc.minHeap == 0 || h < s_rtc.minHeap) s_rtc.minHeap = h;
  crashRtcTaskName(s_rtc.task, sizeof(s_rtc.task));
}

// One-byte heartbeat every 1 s so a wedged loop shows in the crash log.
void crashRtcHeartbeat() {
  const uint32_t h = ESP.getFreeHeap();
  if (s_bootMinHeap == 0 || h < s_bootMinHeap) s_bootMinHeap = h;
  s_rtc.millis = millis();
  s_rtc.heap = h;
  if (s_rtc.minHeap == 0 || h < s_rtc.minHeap) s_rtc.minHeap = h;
}

// Persist the reboot record (boot count, reset reason, heap, phase) BEFORE
// anything else allocates, so heapAtBoot is the true boot heap.
void crashLogBegin() {
  const esp_reset_reason_t reason = esp_reset_reason();

  s_rtcPrevValid = (s_rtc.magic == CRASH_RTC_MAGIC);
  if (s_rtcPrevValid) s_rtcPrev = s_rtc;

  Preferences prefs;

  if (!prefs.begin(PREF_NS, false)) {
    Serial.println("[CRASH] NVS unavailable - no crash record this boot");
    s_info.bootCount = 0;
    s_info.crashCount = 0;
    s_info.heapAtBoot = ESP.getFreeHeap();
    s_info.reason = (uint8_t)reason;
    s_info.label = resetLabel(reason);
    s_info.valid = false;
    return;
  }

  s_info.bootCount = prefs.getUInt(KEY_BOOT, 0) + 1u;
  s_info.crashCount = prefs.getUInt(KEY_CRASH, 0);

  const uint32_t heap = ESP.getFreeHeap();

  if (isFaultReset(reason)) {
    s_info.crashCount++;
    s_info.valid = true;
    s_info.reason = (uint8_t)reason;
    s_info.label = resetLabel(reason);
    s_info.heapAtBoot = heap;
    prefs.getBytes(KEY_PHASE, s_info.phase, sizeof(s_info.phase));
    s_info.phase[sizeof(s_info.phase) - 1] = '\0';

    if (s_rtcPrevValid) {
      if (s_rtcPrev.phase[0]) {
        strncpy(s_info.phase, s_rtcPrev.phase, sizeof(s_info.phase) - 1);
        s_info.phase[sizeof(s_info.phase) - 1] = '\0';
      }
      s_info.rtcValid = true;
      s_info.heapAtCrash = s_rtcPrev.heap;
      s_info.minHeap = s_rtcPrev.minHeap;
      s_info.millisAtCrash = s_rtcPrev.millis;
      s_info.marks = s_rtcPrev.seq;
      strncpy(s_info.task, s_rtcPrev.task, sizeof(s_info.task) - 1);
      s_info.task[sizeof(s_info.task) - 1] = '\0';
    }
    prefs.putUInt(KEY_REASON, s_info.reason);
    prefs.putUInt(KEY_HEAP, heap);
    prefs.putBytes(KEY_PHASE, s_info.phase, sizeof(s_info.phase));
    prefs.putUInt(KEY_HEAPC, s_info.heapAtCrash);
    prefs.putUInt(KEY_MINH, s_info.minHeap);
    prefs.putUInt(KEY_MILLI, s_info.millisAtCrash);
    prefs.putBytes(KEY_TASK, s_info.task, sizeof(s_info.task));
  } else {

    s_info.valid = prefs.getUInt(KEY_REASON, 0xFFu) != 0xFFu;
    if (s_info.valid) {
      s_info.reason = (uint8_t)prefs.getUInt(KEY_REASON, 0);
      s_info.label = resetLabel((esp_reset_reason_t)s_info.reason);
      s_info.heapAtBoot = prefs.getUInt(KEY_HEAP, 0);
      prefs.getBytes(KEY_PHASE, s_info.phase, sizeof(s_info.phase));
      s_info.phase[sizeof(s_info.phase) - 1] = '\0';

      s_info.heapAtCrash = prefs.getUInt(KEY_HEAPC, 0);
      s_info.minHeap = prefs.getUInt(KEY_MINH, 0);
      s_info.millisAtCrash = prefs.getUInt(KEY_MILLI, 0);
      prefs.getBytes(KEY_TASK, s_info.task, sizeof(s_info.task));
      s_info.task[sizeof(s_info.task) - 1] = '\0';
      s_info.rtcValid = (s_info.heapAtCrash != 0 || s_info.task[0] != '\0');
      s_info.marks = 0;
    } else {
      s_info.reason = (uint8_t)reason;
      s_info.label = resetLabel(reason);
      s_info.heapAtBoot = heap;
    }
  }

  prefs.putUInt(KEY_BOOT, s_info.bootCount);
  prefs.putUInt(KEY_CRASH, s_info.crashCount);
  prefs.end();

  {
    Preferences prefs;
    if (prefs.begin(PREF_NS, true)) {
      s_evCount = 0;
      uint16_t stored = (uint16_t)prefs.getUInt(KEY_ELOGC, 0);
      if (stored > CAR_EVENT_CAP) stored = CAR_EVENT_CAP;
      size_t got = prefs.getBytes(KEY_ELOG, s_ev, sizeof(s_ev));
      if (got == sizeof(s_ev)) s_evCount = stored;
      prefs.end();
    }
  }

  crashLogEvent(CAR_EV_BOOT, 0, nullptr);
  if (isFaultReset(reason)) {
    crashLogEvent(CAR_EV_FAULT, (uint8_t)reason,
                  s_info.phase[0] ? s_info.phase : nullptr);
  }

  strncpy(s_flashedPhase, s_info.phase, sizeof(s_flashedPhase) - 1);
  s_flashedPhase[sizeof(s_flashedPhase) - 1] = '\0';
  s_livePhase[0] = '\0';

  Serial.printf("[CRASH] boot=%u crash=%u reason=%s heap=%u lastphase='%s'\n",
                (unsigned)s_info.bootCount, (unsigned)s_info.crashCount,
                s_info.label, (unsigned)heap, s_info.phase);
  if (s_info.rtcValid) {

    Serial.printf("[CRASH] rtc: marks=%u phase='%s' task='%s' heap=%u minHeap=%u atMs=%u\n",
                  (unsigned)s_info.marks, s_info.phase, s_info.task,
                  (unsigned)s_info.heapAtCrash, (unsigned)s_info.minHeap,
                  (unsigned)s_info.millisAtCrash);
  }

  s_rtc.magic = 0;
  s_rtc.seq = 0;
  s_rtc.millis = 0;
  s_rtc.heap = heap;
  s_rtc.minHeap = heap;
  strncpy(s_rtc.phase, "boot", sizeof(s_rtc.phase) - 1);
  s_rtc.phase[sizeof(s_rtc.phase) - 1] = '\0';
  crashRtcTaskName(s_rtc.task, sizeof(s_rtc.task));
  s_bootMinHeap = heap;
  s_rtc.magic = CRASH_RTC_MAGIC;
}

void crashLogPhase(const char *phase) {
  const char *src = (phase != nullptr) ? phase : "";

  crashRtcMark(src);
  char next[sizeof(s_livePhase)];
  next[0] = '\0';
  strncpy(next, src, sizeof(next) - 1);
  next[sizeof(next) - 1] = '\0';

  if (strcmp(next, s_flashedPhase) == 0) {
    if (strcmp(next, s_livePhase) != 0) strncpy(s_livePhase, next, sizeof(s_livePhase) - 1);
    return;
  }

  strncpy(s_livePhase, next, sizeof(s_livePhase) - 1);
  s_livePhase[sizeof(s_livePhase) - 1] = '\0';

  const uint32_t now = millis();

  if (next[0] != '\0' && s_phaseWriteSeen && (now - s_lastPhaseWriteMs) < CRASHLOG_PHASE_MIN_MS) return;
  s_phaseWriteSeen = true;
  s_lastPhaseWriteMs = now;

  Preferences prefs;
  if (!prefs.begin(PREF_NS, false)) return;
  prefs.putBytes(KEY_PHASE, s_livePhase, sizeof(s_livePhase));
  prefs.end();
  strncpy(s_flashedPhase, s_livePhase, sizeof(s_flashedPhase) - 1);
  s_flashedPhase[sizeof(s_flashedPhase) - 1] = '\0';
}

const CrashInfo &crashLogInfo() { return s_info; }
const char *crashLogLivePhase() { return s_livePhase; }
uint32_t crashLogBootCount() { return s_info.bootCount; }
uint32_t crashLogCrashCount() { return s_info.crashCount; }
uint32_t crashLogMinHeap() { return s_bootMinHeap; }

static void carLogPersist() {
  Preferences prefs;
  if (!prefs.begin(PREF_NS, false)) return;
  prefs.putBytes(KEY_ELOG, s_ev, sizeof(s_ev));
  prefs.putUInt(KEY_ELOGC, (uint32_t)s_evCount);
  prefs.end();
}

const char *carEventKindLabel(uint8_t kind) {
  switch (kind) {
    case CAR_EV_BOOT:     return "BOOT";
    case CAR_EV_FAULT:    return "FAULT";
    case CAR_EV_LOWHEAP:  return "LOW-HEAP";
    case CAR_EV_LINKCAP:  return "LINK-REFUSED";
    case CAR_EV_LINKUP:   return "LINK-UP";
    case CAR_EV_LINKDOWN: return "LINK-DOWN";
    default:              return "EV?";
  }
}

void crashLogEvent(uint8_t kind, uint8_t reason, const char *phase) {

  if (s_evCount >= CAR_EVENT_CAP) {

    memmove(s_ev, s_ev + 1, sizeof(CarEvent) * (size_t)(CAR_EVENT_CAP - 1));
    s_evCount = CAR_EVENT_CAP - 1;
  }

  CarEvent &e = s_ev[s_evCount];
  memset(&e, 0, sizeof(e));
  e.kind = kind;
  e.reason = reason;
  e.bootCount = crashLogBootCount();
  e.millis = millis();
  e.heap = ESP.getFreeHeap();
  if (phase != nullptr) {

    strncpy(e.phase, phase, sizeof(e.phase) - 1);
    e.phase[sizeof(e.phase) - 1] = '\0';
  }
  s_evCount++;

  carLogPersist();
  Serial.printf("[EV] %s boot=%u ms=%u heap=%u%s%s\n",
                carEventKindLabel(kind), (unsigned)e.bootCount,
                (unsigned)e.millis, (unsigned)e.heap,
                e.phase[0] ? " phase='" : "", e.phase[0] ? e.phase : "");
}

uint16_t carLogCount() { return s_evCount; }

const CarEvent &carLogAt(uint16_t idx) {

  static CarEvent zero;
  if (idx >= s_evCount) {
    memset(&zero, 0, sizeof(zero));
    return zero;
  }
  return s_ev[s_evCount - 1 - idx];
}

void carLogClear() {
  memset(s_ev, 0, sizeof(s_ev));
  s_evCount = 0;
  carLogPersist();
  Serial.println("[EV] event log cleared");
}

void crashLogResetCounters() {
  s_info.bootCount = 1;

  carLogClear();
  s_info.crashCount = 0;
  s_info.valid = false;
  s_info.reason = 0;
  s_info.label = resetLabel(ESP_RST_UNKNOWN);
  s_info.heapAtBoot = 0;
  s_info.phase[0] = '\0';
  s_info.rtcValid = false;
  s_info.heapAtCrash = 0;
  s_info.minHeap = 0;
  s_info.millisAtCrash = 0;
  s_info.marks = 0;
  s_info.task[0] = '\0';
  s_flashedPhase[0] = '\0';

  Preferences prefs;
  if (prefs.begin(PREF_NS, false)) {
    prefs.putUInt(KEY_BOOT, s_info.bootCount);
    prefs.putUInt(KEY_CRASH, s_info.crashCount);
    prefs.remove(KEY_REASON);
    prefs.remove(KEY_HEAP);
    prefs.remove(KEY_PHASE);
    prefs.remove(KEY_HEAPC);
    prefs.remove(KEY_MINH);
    prefs.remove(KEY_MILLI);
    prefs.remove(KEY_TASK);
    prefs.end();
  }
  Serial.println("[CRASH] counters reset by FACTORY;RESET (boot=1 crash=0)");
}
