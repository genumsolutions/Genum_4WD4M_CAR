#pragma once
// ParamsStore.h - boot-state persistence: last mode + speed (botcfg NVS).
// Usable from setup() onwards (NVS live). Callers debounce saves.
// Property of GENUM SOLUTIONS PVT. LTD.

#include <stdint.h>

bool loadBootState(uint8_t &mode, uint16_t &speed);

bool saveBootState(uint8_t mode, uint16_t speed);
