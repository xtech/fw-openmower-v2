/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef YARDFORCE_COMMON_HPP
#define YARDFORCE_COMMON_HPP

#include <id_eeprom.h>

#include <cstdint>
#include <drivers/adc/adc1.hpp>

namespace xbot::driver::yardforce {

// Main types and enums
namespace types {
// Hardware versions are "as of" versions, i.e. only versions where a configuration changed get an own entry.
enum class HardwareVersion : uint8_t { V1_0 = 0, V1_2_0, V1_2_1 };
}  // namespace types

// Hardware configurations
namespace config {
/**
 * @brief ADC voltage divider configuration.
 *
 * Both ADC inputs measure via a voltage divider. Boards without the analog RC filter
 * (see v1.2.0) additionally need the software EMA filter to get stable values.
 */
struct Adc {
  const float charger_voltage_scale_factor;
  const float battery_voltage_scale_factor;
  const adc1::EmaFilterConfig charger_ema;  // Software filter for V_CHARGER
  const adc1::EmaFilterConfig battery_ema;  // Software filter for V_BATTERY
};

// v1.2.0: Low impedance dividers (200k/13k -> 32k4/3k24 resp. 33k/2k7) made the ADC values
// usable for the first time. As there is no analog filter on the board, the EMA filter is required.
inline const Adc ADC_V1_2_0 = {.charger_voltage_scale_factor = 13.2222f,  // (33k Rtop + 2k7 Rbot) / 2k7 Rbot
                               .battery_voltage_scale_factor = 11.0f,     // (32k4 Rtop + 3k24 Rbot) / 3k24 Rbot
                               .charger_ema = {0.2f, 0.5f, 0.1f, true},   // alpha, alpha_fast, threshold, enabled
                               .battery_ema = {0.3f, 0.7f, 0.5f, true}};

// v1.2.1: Added a 1k/470nF RC low pass (tau ~470us) on both rails, close to the xCore.
// The dividers themselves are unchanged, so the scale factors stay the same. The analog filter
// makes the software EMA filter obsolete.
inline const Adc ADC_V1_2_1 = {.charger_voltage_scale_factor = 13.2222f,  // (33k Rtop + 2k7 Rbot) / 2k7 Rbot
                               .battery_voltage_scale_factor = 11.0f,     // (32k4 Rtop + 3k24 Rbot) / 3k24 Rbot
                               .charger_ema = {.enabled = false},
                               .battery_ema = {.enabled = false}};

// Hardware configuration references
struct HardwareConfig {
  const Adc* adc = nullptr;  // Optional ADC, only carrier board v1.2.0 and later have it
};

// Hardware version to configuration array which need to be in sync with HardwareVersion enum
inline constexpr HardwareConfig HARDWARE_CONFIGS[] = {{.adc = nullptr},       // V1_0 (incl. V1_1, no usable ADC)
                                                      {.adc = &ADC_V1_2_0},   // V1_2_0
                                                      {.adc = &ADC_V1_2_1}};  // V1_2_1
}  // namespace config

// Compile-time validation for supported hardware versions
static_assert(static_cast<uint8_t>(types::HardwareVersion::V1_2_1) + 1 ==
                  sizeof(config::HARDWARE_CONFIGS) / sizeof(config::HARDWARE_CONFIGS[0]),
              "HardwareVersion enum count must match HARDWARE_CONFIGS array size");

inline types::HardwareVersion GetHardwareVersion(const struct carrier_board_info& board_info) {
  // Pre v1.2.0 carrier boards have no usable ADC (dividers were way too high impedance),
  // so V1_0 (i.e. no ADC) is the safe fallback.
  types::HardwareVersion version = types::HardwareVersion::V1_0;

  if (board_info.version_major == 1) {
    switch (board_info.version_minor) {
      // v1.0.x and v1.1.x share the same (pre ADC) configuration, so no own enum entry
      case 0:
      case 1: version = types::HardwareVersion::V1_0; break;
      case 2:
        // v1.2.1 added the RC filter, so any patch level >= 1 uses the config without EMA
        version = (board_info.version_patch == 0) ? types::HardwareVersion::V1_2_0 : types::HardwareVersion::V1_2_1;
        break;
      // Newer boards are "as of" v1.2.1
      default: version = types::HardwareVersion::V1_2_1; break;
    }
  } else if (board_info.version_major > 1) {
    version = types::HardwareVersion::V1_2_1;  // Newer board revisions are "as of" v1.2.1
  }

  return version;
}

// Factory function to get hardware configuration based on version
inline const config::HardwareConfig& GetHardwareConfig(types::HardwareVersion version) {
  const auto index = static_cast<uint8_t>(version);
  return config::HARDWARE_CONFIGS[index];
}

}  // namespace xbot::driver::yardforce

#endif  // YARDFORCE_COMMON_HPP
