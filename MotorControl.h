#pragma once
// MotorControl.h - abstract motor driver + L298NControl (Action enum).
// L298NControl owns LEDC soft-start ramp and reversal dead-time.
// Property of GENUM SOLUTIONS PVT. LTD.

#include <Arduino.h>
#include "Config.h"
#include <stdint.h>

enum class Action : uint8_t { STOP = 0, FORWARD, BACKWARD, LEFT, RIGHT };

class MotorControl {
public:
  virtual bool begin() = 0;
  virtual void drive(Action action, uint16_t speed) = 0;
  virtual void setRampEnabled(bool) {}

  virtual void update() {}
  virtual ~MotorControl() = default;
};

#if MOTOR_DRIVER == L298N
class L298NControl : public MotorControl {
public:
  L298NControl() = default;
  ~L298NControl() override = default;

  bool begin() override;
  void drive(Action action, uint16_t speed) override;
  void update() override;
  void setRampEnabled(bool en) override { rampEnabled_ = en; }

  void setSpeed(uint16_t speed);

private:
  uint32_t mapSpeedToDuty(uint16_t speed) const;

  void applyDirection(Action action);
  void writeDuty(uint32_t duty);
  void stopNow();

  Action applied_ = Action::STOP;
  Action pendingAction_ = Action::STOP;
  bool pending_ = false;
  bool ramping_ = false;
  uint32_t pendingDuty_ = 0;
  uint32_t deadUntilMs_ = 0;
  uint32_t targetDuty_ = 0;
  uint32_t rampFromDuty_ = 0;
  uint32_t rampStartMs_ = 0;
  uint32_t lastDuty_ = 0;

  bool begun_ = false;
  // 4.0.1: drive duty is applied at once by default. RAMP;ON turns the soft-start ramp back on.
  bool rampEnabled_ = false;
};
#endif
