// L298NControl.cpp - L298N H-bridge driver: LEDC PWM, soft-start ramp,
// reversal dead-time. STOP never ramps.
// Property of GENUM SOLUTIONS PVT. LTD.
#include "MotorControl.h"
#include <Arduino.h>
#include "driver/ledc.h"
#include <stdint.h>
#include "CrashLog.h"

#if MOTOR_DRIVER == L298N

static constexpr int PIN_ENA = 25;
static constexpr int PIN_IN1 = 16;
static constexpr int PIN_IN2 = 17;
static constexpr int PIN_IN3 = 18;
static constexpr int PIN_IN4 = 19;
static constexpr int PIN_ENB = 26;

static const ledc_mode_t MODE = LEDC_HIGH_SPEED_MODE;
static const ledc_timer_t TIMER = LEDC_TIMER_0;
static const ledc_channel_t CH_A = LEDC_CHANNEL_0;
static const ledc_channel_t CH_B = LEDC_CHANNEL_1;

static_assert(PWM_RESOLUTION > 0 && PWM_RESOLUTION <= 16, "PWM_RESOLUTION must be 1..16");
static_assert(MIN_SPEED < MAX_SPEED, "MIN_SPEED must be less than MAX_SPEED");

// Linear map clamped to [MIN_SPEED, MAX_SPEED]; floor lands at
// MOTOR_MIN_DUTY_PERCENT so the app's slowest speed still moves the car.
uint32_t L298NControl::mapSpeedToDuty(uint16_t speed) const {
  const uint32_t maxDuty = (1u << PWM_RESOLUTION) - 1u;
  uint32_t s = speed;
  if (s < MIN_SPEED) s = MIN_SPEED;
  if (s > MAX_SPEED) s = MAX_SPEED;

  const uint32_t floorDuty = (maxDuty * MOTOR_MIN_DUTY_PERCENT) / 100u;
  return floorDuty +
         (((s - MIN_SPEED) * (maxDuty - floorDuty)) / (MAX_SPEED - MIN_SPEED));
}

bool L298NControl::begin() {
  pinMode(PIN_IN1, OUTPUT); pinMode(PIN_IN2, OUTPUT);
  pinMode(PIN_IN3, OUTPUT); pinMode(PIN_IN4, OUTPUT);

  digitalWrite(PIN_IN1, LOW); digitalWrite(PIN_IN2, LOW);
  digitalWrite(PIN_IN3, LOW); digitalWrite(PIN_IN4, LOW);

  ledc_timer_config_t timer = {
    .speed_mode       = MODE,
    .duty_resolution  = static_cast<ledc_timer_bit_t>(PWM_RESOLUTION),
    .timer_num        = TIMER,
    .freq_hz          = PWM_FREQ,
    .clk_cfg          = LEDC_AUTO_CLK
  };
  ledc_timer_config(&timer);

  ledc_channel_config_t chA = {
    .gpio_num   = PIN_ENA,
    .speed_mode = MODE,
    .channel    = CH_A,
    .intr_type  = LEDC_INTR_DISABLE,
    .timer_sel  = TIMER,
    .duty       = 0,
    .hpoint     = 0
  };
  ledc_channel_config(&chA);

  ledc_channel_config_t chB = {
    .gpio_num   = PIN_ENB,
    .speed_mode = MODE,
    .channel    = CH_B,
    .intr_type  = LEDC_INTR_DISABLE,
    .timer_sel  = TIMER,
    .duty       = 0,
    .hpoint     = 0
  };
  ledc_channel_config(&chB);

  ledc_set_duty(MODE, CH_A, 0); ledc_update_duty(MODE, CH_A);
  ledc_set_duty(MODE, CH_B, 0); ledc_update_duty(MODE, CH_B);

  begun_ = true;
  return true;
}

void L298NControl::applyDirection(Action action) {
  switch (action) {
    case Action::FORWARD:
      digitalWrite(PIN_IN1, LOW); digitalWrite(PIN_IN2, HIGH);
      digitalWrite(PIN_IN3, LOW); digitalWrite(PIN_IN4, HIGH);
      break;

    case Action::BACKWARD:
      digitalWrite(PIN_IN1, HIGH); digitalWrite(PIN_IN2, LOW);
      digitalWrite(PIN_IN3, HIGH); digitalWrite(PIN_IN4, LOW);
      break;

    case Action::LEFT:

      digitalWrite(PIN_IN1, HIGH); digitalWrite(PIN_IN2, LOW);
      digitalWrite(PIN_IN3, LOW);  digitalWrite(PIN_IN4, HIGH);
      break;

    case Action::RIGHT:

      digitalWrite(PIN_IN1, LOW);  digitalWrite(PIN_IN2, HIGH);
      digitalWrite(PIN_IN3, HIGH); digitalWrite(PIN_IN4, LOW);
      break;

    case Action::STOP:
    default:
      digitalWrite(PIN_IN1, LOW); digitalWrite(PIN_IN2, LOW);
      digitalWrite(PIN_IN3, LOW); digitalWrite(PIN_IN4, LOW);
      break;
  }
}

void L298NControl::writeDuty(uint32_t duty) {
  ledc_set_duty(MODE, CH_A, duty); ledc_update_duty(MODE, CH_A);
  ledc_set_duty(MODE, CH_B, duty); ledc_update_duty(MODE, CH_B);
  lastDuty_ = duty;
}

void L298NControl::stopNow() {

  writeDuty(0);
  applyDirection(Action::STOP);
  pending_ = false;
  ramping_ = false;
  applied_ = Action::STOP;
  targetDuty_ = 0;
  rampFromDuty_ = 0;
}

void L298NControl::drive(Action action, uint16_t speed) {
  if (!begun_) return;
  crashRtcMark("motor");

  if (action == Action::STOP) {
    stopNow();
    return;
  }

  const uint32_t duty = mapSpeedToDuty(speed);

  if (!rampEnabled_ && !pending_ && action == applied_ && duty == lastDuty_) return;

  if (!pending_ && action == applied_) {
    if (rampEnabled_) {
      rampFromDuty_ = lastDuty_;
      targetDuty_ = duty;
      rampStartMs_ = millis();
      ramping_ = true;
    } else {
      writeDuty(duty);
      lastDuty_ = duty;
      targetDuty_ = duty;
      rampFromDuty_ = duty;
      ramping_ = false;
    }
    return;
  }

  if (pending_ && action == pendingAction_) {
    pendingDuty_ = duty;
    targetDuty_ = duty;
    return;
  }

  if (applied_ == Action::STOP) {

    applyDirection(action);
    applied_ = action;
    if (rampEnabled_) {
      rampFromDuty_ = 0;
      targetDuty_ = duty;
      rampStartMs_ = millis();
      ramping_ = true;
    } else {
      writeDuty(duty);
      lastDuty_ = duty;
      targetDuty_ = duty;
      rampFromDuty_ = duty;
      ramping_ = false;
    }
    return;
  }

  writeDuty(0);
  pending_ = true;
  pendingAction_ = action;
  pendingDuty_ = duty;
  targetDuty_ = duty;
  deadUntilMs_ = millis() + MOTOR_REVERSAL_DEADTIME_MS;
}

void L298NControl::update() {
  if (!begun_) return;
  const uint32_t now = millis();

  if (pending_) {

    if (static_cast<int32_t>(now - deadUntilMs_) < 0) return;
    pending_ = false;
    applyDirection(pendingAction_);
    applied_ = pendingAction_;
    if (rampEnabled_) {
      rampFromDuty_ = 0;
      rampStartMs_ = now;
      ramping_ = true;
    } else {
      writeDuty(targetDuty_);
      lastDuty_ = targetDuty_;
      rampFromDuty_ = targetDuty_;
      ramping_ = false;
    }
    return;
  }

  if (!ramping_) return;
  if (!rampEnabled_) {
    writeDuty(targetDuty_);
    lastDuty_ = targetDuty_;
    ramping_ = false;
    return;
  }

  const uint32_t elapsed = now - rampStartMs_;
  int32_t duty;
  if (elapsed >= MOTOR_SOFTSTART_MS) {
    duty = static_cast<int32_t>(targetDuty_);
    ramping_ = false;
  } else {

    const int32_t delta = static_cast<int32_t>(targetDuty_) - static_cast<int32_t>(rampFromDuty_);
    duty = static_cast<int32_t>(rampFromDuty_) +
           (delta * static_cast<int32_t>(elapsed)) / static_cast<int32_t>(MOTOR_SOFTSTART_MS);
  }
  if (duty < 0) duty = 0;
  const uint32_t out = static_cast<uint32_t>(duty);
  if (out != lastDuty_) writeDuty(out);
}

void L298NControl::setSpeed(uint16_t speed) {
  if (!begun_) return;

  if (applied_ == Action::STOP || pending_) return;

  if (!rampEnabled_) {
    uint32_t newDuty = mapSpeedToDuty(speed);
    writeDuty(newDuty);
    lastDuty_ = newDuty;
    targetDuty_ = newDuty;
    return;
  }

  uint32_t newDuty = mapSpeedToDuty(speed);
  uint32_t fullDuty = (1u << PWM_RESOLUTION) - 1u;
  if (!ramping_) {

    uint32_t dutyDelta = labs(newDuty - lastDuty_);
    if (dutyDelta >= (fullDuty / 20)) {

      rampFromDuty_ = lastDuty_;
      targetDuty_ = newDuty;
      rampStartMs_ = millis();
      ramping_ = true;
    } else {

      lastDuty_ = newDuty;
      writeDuty(newDuty);
    }
  } else {

    uint32_t dutyDelta = labs(newDuty - targetDuty_);
    if (dutyDelta < (fullDuty / 20)) {

      return;
    }

    rampFromDuty_ = lastDuty_;
    targetDuty_ = newDuty;
    rampStartMs_ = millis();
  }
}

#endif
