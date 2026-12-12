/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_led_state.hpp
 * @brief What the panel should show, independent of any protocol's LED numbering.
 *
 * Both protocol implementations display the same thing, only their LED ids/frame layouts differ.
 * The decision which lamp is on, blinking (and how fast) therefore lives here once:
 *
 *   BuildLedState(status)  ->  { charge, battery_low, gps_lamp, gps_bar, s1, s2, lifted, ... }
 *   OEM:  maps it onto LED frame codes (one code byte per position, see OEMPanelModel)
 *   OM:   maps it onto LedId/LedState of its message
 *
 * The rules follow the reference of the OM CoverUI firmware
 * (ClemensElflein/CoverUI, Firmware/CoverUI/YardForce/README.md, "Meaning of the LEDs") and are
 * pure logic - no hardware.
 */

#ifndef YF_COVER_UI_LED_STATE_HPP
#define YF_COVER_UI_LED_STATE_HPP

#include <cstdint>

#include "yf_cover_ui_types.hpp"

namespace xbot::driver::ui {

/// @brief How a lamp is driven. The panels blink on their own, we only pick the mode.
enum class LedMode : uint8_t {
  Off = 0,
  On = 1,
  BlinkSlow = 2,  ///< ~500 ms
  BlinkFast = 3,  ///< ~250 ms
};

/// @brief One 4 segment bar (GPS quality): either proportional or blinking as a whole.
struct YFCoverUIBar {
  static constexpr uint8_t SEGMENTS = 4;

  uint8_t lit = 0;              ///< number of lit segments 0..SEGMENTS (only used with mode On)
  LedMode mode = LedMode::Off;  ///< Off = dark, On = lit per @p lit, BlinkSlow/BlinkFast = all blink
};

/**
 * @brief Number of lit segments of a bar for a 0..1 fraction (round half up, clamped).
 *
 * Shared by everything that draws a bar: the GPS bar of the state (4 segments) as well as the
 * protocol mappers that draw the battery bar (7 segments on the C500A, none on the SA). Only the
 * *rounding* lives here - each caller knows its own segment count.
 */
uint8_t BarSegments(float value, uint8_t segments);

/**
 * @brief Everything the lamps show, in protocol independent form.
 */
struct YFCoverUILedState {
  LedMode charge = LedMode::Off;       ///< docked: on = full, slow ~50 %, fast = empty
  LedMode battery_low = LedMode::Off;  ///< on = empty
  LedMode gps_lamp = LedMode::Off;     ///< Wire / WLAN lamp: graded reception
  YFCoverUIBar gps_bar{};              ///< 4 segment quality bar (HR lamps)
  LedMode s1 = LedMode::Off;           ///< ROS state: on = running, slow = autonomous, fast = record
  LedMode s2 = LedMode::Off;           ///< ROS sub state: slow = docking/outline, fast = undocking/obstacle
  LedMode lifted = LedMode::Off;       ///< slow = lifted/tilted, fast = stop pressed, on = latched
  bool battery_bar_valid = false;      ///< a battery bar is drawn from battery_bar_fill
  float battery_bar_fill = 0.0f;       ///< 0..1 state of charge for the battery bar
};

/**
 * @brief Turn the mower status into what the lamps show.
 * @param status  Protocol independent status snapshot built by the driver.
 * @return the lamp state; both protocol implementations map it onto their own LED numbering.
 */
YFCoverUILedState BuildLedState(const YFCoverUIStatus& status);

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_LED_STATE_HPP
