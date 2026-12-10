#pragma once
// TwoWD1M.h - signed-SPD + SERVO drive handler for 2WD1M-compat mode.
// On this differential car, servo deviation maps to LEFT/RIGHT tank steer.
// Property of GENUM SOLUTIONS PVT. LTD.

#include <Arduino.h>
#include "MotorControl.h"

class ModeManager;

class TwoWD1M {
public:
  TwoWD1M() = default;
  ~TwoWD1M() = default;

  bool handleCommand(const char* cmdBuf, MotorControl* motor, uint16_t &speed, ModeManager* modeMgr);

  void reset();

  int getServo() const { return servo_; }

  int getTrim() const { return trim_; }

 private:
  void applyDrive(MotorControl* motor, ModeManager* modeMgr) const;

  int16_t speed_ = 0;
  int servo_ = 90;
  int trim_ = 0;
};
