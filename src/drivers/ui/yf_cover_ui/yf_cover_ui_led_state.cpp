/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_led_state.cpp
 * @brief The lamp rules of the YardForce panels (see the header for the reference they follow).
 */

#include "yf_cover_ui_led_state.hpp"

#include <EmergencyServiceBase.hpp>
#include <HighLevelServiceBase.hpp>

namespace xbot::driver::ui {

namespace {

// "Docked" in this context means the state of charge logic may use the adapter: the high level
// service reports IDLE while the mower sits in its station.
constexpr float ADAPTER_PRESENT_V = 20.0f;

// State of charge thresholds of the charging lamp (the reference says "fully charged", "~50 %",
// "empty" - the exact values are ours).
constexpr float CHARGE_FULL = 0.95f;
constexpr float CHARGE_HALF = 0.45f;

// Trickle/charge current thresholds, only used while the state of charge is unknown.
constexpr float CHARGE_CURRENT_HIGH_A = 0.5f;
constexpr float CHARGE_CURRENT_LOW_A = 0.05f;

constexpr float BATTERY_EMPTY = 0.10f;

// GPS quality thresholds of the Wire/WLAN lamp: on below 25 %, fast blink below 50 %, slow blink
// below 75 %, off above.
constexpr float GPS_BAD = 0.25f;
constexpr float GPS_POOR = 0.50f;
constexpr float GPS_FAIR = 0.75f;

/// @brief Number of lit segments of a 4 segment bar for a 0..1 value.
uint8_t BarSegments(const float value, const uint8_t segments) {
  const float clamped = (value < 0.0f) ? 0.0f : ((value > 1.0f) ? 1.0f : value);
  const int lit = static_cast<int>(clamped * segments + 0.5f);
  return static_cast<uint8_t>((lit < 0) ? 0 : ((lit > segments) ? segments : lit));
}

}  // namespace

YFCoverUILedState BuildLedState(const YFCoverUIStatus& status) {
  YFCoverUILedState leds;

  // ---- High-level state ----
  constexpr uint8_t SUBSTATE_SHIFT = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_SHIFT);
  constexpr uint8_t STATE_MASK = static_cast<uint8_t>((1 << SUBSTATE_SHIFT) - 1);
  constexpr uint8_t SUBSTATE_MASK = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_MASK);
  const auto main_state = static_cast<HighLevelStatus>(status.high_level & STATE_MASK);
  const auto sub_state = static_cast<HighLevelStatus>((status.high_level >> SUBSTATE_SHIFT) & SUBSTATE_MASK);
  const bool docked = (main_state == HighLevelStatus::IDLE);
  const bool battery_known = status.battery_pct >= 0.0f;

  // ---- Charging lamp: state of charge based (the current is only a fallback) ----
  if (status.adapter_volts > ADAPTER_PRESENT_V) {
    if (battery_known) {
      if (status.battery_pct >= CHARGE_FULL) {
        leds.charge = LedMode::On;
      } else if (status.battery_pct >= CHARGE_HALF) {
        leds.charge = LedMode::BlinkSlow;
      } else {
        leds.charge = LedMode::BlinkFast;
      }
    } else if (status.charge_current > CHARGE_CURRENT_HIGH_A) {
      leds.charge = LedMode::BlinkFast;
    } else if (status.charge_current > CHARGE_CURRENT_LOW_A) {
      leds.charge = LedMode::BlinkSlow;
    } else {
      leds.charge = LedMode::On;
    }
  }

  // ---- Battery: "empty" lamp and the (optional) bar ----
  leds.battery_low = (battery_known && status.battery_pct < BATTERY_EMPTY) ? LedMode::On : LedMode::Off;
  leds.battery_bar_valid = battery_known;
  leds.battery_bar_fill = battery_known ? status.battery_pct : 0.0f;

  // ---- GPS: quality bar and the Wire/WLAN lamp ----
  // The bar stays dark while docked, so a mower in its garage does not blink all day.
  const float gps = status.gps_quality;
  if (docked) {
    leds.gps_bar = YFCoverUIBar{};  // dark
  } else if (gps < GPS_BAD) {
    leds.gps_bar.blink = true;  // no or poor fix
  } else {
    leds.gps_bar.lit = BarSegments(gps, YFCoverUIBar::SEGMENTS);
  }

  if (gps < GPS_BAD) {
    leds.gps_lamp = LedMode::On;  // no fix counts as the worst stage
  } else if (gps < GPS_POOR) {
    leds.gps_lamp = LedMode::BlinkFast;
  } else if (gps < GPS_FAIR) {
    leds.gps_lamp = LedMode::BlinkSlow;
  }

  // ---- S1 = ROS state, S2 = ROS sub state ----
  switch (main_state) {
    case HighLevelStatus::IDLE: leds.s1 = LedMode::On; break;
    case HighLevelStatus::AUTONOMOUS: leds.s1 = LedMode::BlinkSlow; break;
    case HighLevelStatus::RECORDING: leds.s1 = LedMode::BlinkFast; break;
    default: break;  // UNKNOWN = ROS is not running (yet) -> off
  }

  if (main_state == HighLevelStatus::AUTONOMOUS &&
      (sub_state == HighLevelStatus::SUBSTATE_2 || sub_state == HighLevelStatus::SUBSTATE_3)) {
    leds.s2 = (sub_state == HighLevelStatus::SUBSTATE_2) ? LedMode::BlinkSlow : LedMode::BlinkFast;
  } else if (main_state == HighLevelStatus::RECORDING) {
    leds.s2 = (sub_state == HighLevelStatus::SUBSTATE_2) ? LedMode::BlinkFast : LedMode::BlinkSlow;
  }

  // ---- Emergency ----
  // Slow blink = lifted or tilted, fast blink = stop button pressed. A latched emergency whose
  // condition already cleared stays steady on until it is reset.
  const uint16_t reasons = status.emergency_reasons;
  const bool stop_pressed = (reasons & EmergencyReason::STOP) != 0;
  const bool lift_active =
      (reasons & (EmergencyReason::LIFT | EmergencyReason::LIFT_MULTIPLE | EmergencyReason::COLLISION)) != 0;
  if (stop_pressed) {
    leds.lifted = LedMode::BlinkFast;
  } else if (lift_active) {
    leds.lifted = LedMode::BlinkSlow;
  } else if (reasons & EmergencyReason::LATCH) {
    leds.lifted = LedMode::On;
  }

  return leds;
}

}  // namespace xbot::driver::ui
