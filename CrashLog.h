#pragma once
// CrashLog.h - persisted record of why the car last rebooted.
// Counts boots and unexpected boots (reset reason), remembers the last
// phase executing when it died, and keeps a bounded link/fault event ring.
// Surfaced on the OLED header, in /status JSON and over LOG? commands.
// Keys live in the "botcfg" Preferences namespace; usable from setup()
// onwards only (NVS initialises just before setup()). No uptime-at-reset:
// ESP32 has no RTC clock across power-on, so a duration would be fiction.
// Property of GENUM SOLUTIONS PVT. LTD.
#include <stdint.h>

// What crashLogBegin() found. `valid` means a recorded unexpected boot
// exists; the record deliberately survives a clean power cycle so the
// owner can read it after unplugging and replugging the car.
struct CrashInfo {
  bool valid;
  uint8_t reason;
  const char* label;
  uint32_t heapAtBoot;
  uint32_t bootCount;
  uint32_t crashCount;
  char phase[24];

  bool rtcValid;
  uint32_t heapAtCrash;
  uint32_t minHeap;
  uint32_t millisAtCrash;
  uint32_t marks;
  char task[16];
};

constexpr uint32_t CRASHLOG_PHASE_MIN_MS = 30000u;

#define CAR_EV_BOOT      0u
#define CAR_EV_FAULT     1u
#define CAR_EV_LOWHEAP   2u
#define CAR_EV_LINKCAP   3u
#define CAR_EV_LINKUP    4u
#define CAR_EV_LINKDOWN  5u

#define CAR_EVENT_CAP    12u

struct CarEvent {
  uint8_t kind;
  uint8_t reason;
  uint32_t bootCount;
  uint32_t millis;
  uint32_t heap;
  char phase[16];
};

void crashLogEvent(uint8_t kind, uint8_t reason, const char* phase);

uint16_t carLogCount();

const CarEvent& carLogAt(uint16_t idx);

const char* carEventKindLabel(uint8_t kind);

void carLogClear();

void crashLogBegin();

void crashLogPhase(const char* phase);

void crashRtcMark(const char* phase);

void crashRtcHeartbeat();

const CrashInfo& crashLogInfo();

const char* crashLogLivePhase();

uint32_t crashLogBootCount();
uint32_t crashLogCrashCount();

uint32_t crashLogMinHeap();

void crashLogResetCounters();
