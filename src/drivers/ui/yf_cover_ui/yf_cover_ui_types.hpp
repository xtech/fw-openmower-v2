/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_types.hpp
 * @brief Protocol independent types of the YardForce CoverUI driver: debug mask, button ids and the
 * status snapshot the protocols work from.
 *
 * Plain data only (no ChibiOS, no services), so the units that use it - LED semantics, debug mask
 * parser, button mapping - can be compiled and tested on the host.
 */

#ifndef YF_COVER_UI_TYPES_HPP
#define YF_COVER_UI_TYPES_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace xbot::driver::ui {

/**
 * @brief Selects what the protocols write to the log (bitmask, 0 = silent, the default).
 *
 * The bits are OR-able and set through the "debug" input config entry ("off", "all", a number or a
 * comma separated list of the names below). There is one bit per frame type, so the handshake
 * traffic can be watched while connecting a panel and switched off once the link is up.
 */
enum class Debug : uint16_t {
  None = 0,
  RawRx = 1 << 0,        ///< hex dump of the received byte stream
  RawTx = 1 << 1,        ///< hex dump of the transmitted byte stream
  Unknown = 1 << 2,      ///< frames with a valid framing but an id we do not know
  Frames = 1 << 3,       ///< every recognised frame, whatever its type
  Ping = 1 << 4,         ///< OEM: panel asks whether a mainboard is there
  LinkStep1 = 1 << 5,    ///< OEM handshake: payload-less link step
  LinkStep2 = 1 << 6,    ///< OEM handshake: second payload-less link step
  PanelConfig = 1 << 7,  ///< OEM handshake: configuration bytes
  Version = 1 << 8,      ///< OEM handshake: model/firmware string
  LostLink = 1 << 9,     ///< OEM: panel complains that the mainboard went silent
  KeyEvents = 1 << 10,   ///< OEM: key events pushed by the panel
  KeyStates = 1 << 11,   ///< OEM: key states we poll
  Leds = 1 << 12,        ///< OEM: LED frame
  Status = 1 << 13,      ///< OEM: status frame
  PanelTick = 1 << 14,   ///< OEM: panel keepalive
};

/**
 * @brief Button ids reported by the panels.
 *
 * The values are the logical button ids, not wire values: each protocol maps the positions of its
 * key frames onto them (see the OEM model descriptors). In the input config a button may also be
 * given by name ("button_id: ok"), see YFCoverUIButtonFromName().
 */
enum class YFCoverUIButton : uint8_t {
  NONE = 0,  ///< no button, used for unused frame positions
  CLK = 1,
  HOME = 2,  ///< OM panels report it, the C500A wires this key straight to the carrier board
  PLAY = 3,  ///< like HOME
  S1 = 4,
  S2 = 5,
  LOCK = 6,
  OK = 7,
  MON = 8,  ///< volume up on the graphical panels
  TUE = 9,  ///< volume down on the graphical panels
  WED = 10,
  THU = 11,
  FRI = 12,
  SAT = 13,
  SUN = 14,
  H4 = 15,     ///< "4 h" mowing duration key (SA panels)
  H6 = 16,     ///< "6 h" mowing duration key
  H8 = 17,     ///< "8 h" mowing duration key
  H10 = 18,    ///< "10 h" mowing duration key
  SETUP = 19,  ///< pairing / WLAN key ("WiFi" on SA panels, "Setup" in our configs)
};

namespace detail {

/// One entry of the button name table (names are lower case, they double as log output).
struct ButtonName {
  const char* name;
  YFCoverUIButton button;
};

inline constexpr ButtonName BUTTON_NAMES[] = {
    {"clk", YFCoverUIButton::CLK},     {"home", YFCoverUIButton::HOME}, {"play", YFCoverUIButton::PLAY},
    {"s1", YFCoverUIButton::S1},       {"s2", YFCoverUIButton::S2},     {"lock", YFCoverUIButton::LOCK},
    {"ok", YFCoverUIButton::OK},       {"mon", YFCoverUIButton::MON},   {"tue", YFCoverUIButton::TUE},
    {"wed", YFCoverUIButton::WED},     {"thu", YFCoverUIButton::THU},   {"fri", YFCoverUIButton::FRI},
    {"sat", YFCoverUIButton::SAT},     {"sun", YFCoverUIButton::SUN},   {"h4", YFCoverUIButton::H4},
    {"h6", YFCoverUIButton::H6},       {"h8", YFCoverUIButton::H8},     {"h10", YFCoverUIButton::H10},
    {"setup", YFCoverUIButton::SETUP},
};

}  // namespace detail

/// @return canonical (lower case) name of a button id, "?" for unknown ones.
inline const char* YFCoverUIButtonToString(const YFCoverUIButton button) {
  for (const detail::ButtonName& entry : detail::BUTTON_NAMES) {
    if (entry.button == button) return entry.name;
  }
  return "?";
}

/**
 * @brief Look up a button by name (case insensitive, e.g. "ok" or "S1").
 * @param text    Name from the input config.
 * @param button  Set to the matching id when the lookup succeeds.
 * @return true if @p text names a button.
 */
inline bool YFCoverUIButtonFromName(const char* text, YFCoverUIButton& button) {
  if (text == nullptr) return false;
  const size_t len = strlen(text);
  for (const detail::ButtonName& entry : detail::BUTTON_NAMES) {
    if (strlen(entry.name) != len) continue;
    size_t i = 0;
    for (; i < len; i++) {
      char c = text[i];
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      if (c != entry.name[i]) break;
    }
    if (i == len) {
      button = entry.button;
      return true;
    }
  }
  return false;
}

/**
 * @brief Protocol independent snapshot of everything the panels display.
 *
 * Built by the driver once per comms loop iteration.
 */
struct YFCoverUIStatus {
  float battery_volts = 0;         ///< Battery voltage [V]
  float adapter_volts = 0;         ///< Adapter / charge voltage [V]
  float charge_current = 0;        ///< Charge current [A]
  float battery_pct = -1.0f;       ///< State of charge 0..1, negative = unknown
  uint8_t high_level = 0;          ///< HighLevelStatus: mode in bits 0–5, substate in bits 6–7
  float gps_quality = -1.0f;       ///< GPS quality 0..1, negative = no fix
  uint16_t emergency_reasons = 0;  ///< EmergencyReason bitmask (see EmergencyServiceBase.hpp)
  bool rain = false;               ///< Rain detected by the panel's sensor
  bool sound_available = false;    ///< Board has a sound chip
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_TYPES_HPP
