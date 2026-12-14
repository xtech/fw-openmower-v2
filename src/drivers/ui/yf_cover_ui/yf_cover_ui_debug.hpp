/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_debug.hpp
 * @brief Parser of the "debug" input config entry (see Debug in yf_cover_ui_types.hpp).
 *
 * Pure string logic, no ChibiOS - see test/host/yf_cover_ui_protocol for the accepted forms.
 */

#ifndef YF_COVER_UI_DEBUG_HPP
#define YF_COVER_UI_DEBUG_HPP

#include <cstdint>

#include "yf_cover_ui_types.hpp"

namespace xbot::driver::ui {

/// @brief All defined debug bits (everything above is unused).
constexpr uint16_t DEBUG_ALL = 0x7FFF;

/**
 * @brief Parse a "debug" config value into a Debug mask.
 *
 * Accepts "off"/"0" (silent), "all"/"on", a number (decimal, or hex with 0x) or a comma separated
 * list of the bit names, e.g. "ping,version,rawrx" (case insensitive, spaces are tolerated).
 *
 * @param text  Config value.
 * @param mask  Set to the parsed mask when the call succeeds.
 * @return false if the text is not a valid mask or name list.
 */
bool ParseDebugMask(const char* text, uint16_t& mask);

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_DEBUG_HPP
