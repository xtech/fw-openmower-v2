/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_debug.cpp
 * @brief Parser of the "debug" input config entry (see the header).
 */

#include "yf_cover_ui_debug.hpp"

#include <cstdlib>
#include <cstring>

namespace xbot::driver::ui {

namespace {

/// One entry of the name table accepted by the "debug" entry.
struct DebugBitName {
  const char* name;
  Debug bit;
};

constexpr DebugBitName DEBUG_BITS[] = {
    {"rawrx", Debug::RawRx},         {"rawtx", Debug::RawTx},
    {"unknown", Debug::Unknown},     {"frames", Debug::Frames},
    {"ping", Debug::Ping},           {"linkstep1", Debug::LinkStep1},
    {"linkstep2", Debug::LinkStep2}, {"panelconfig", Debug::PanelConfig},
    {"version", Debug::Version},     {"lostlink", Debug::LostLink},
    {"keyevents", Debug::KeyEvents}, {"keystates", Debug::KeyStates},
    {"leds", Debug::Leds},           {"status", Debug::Status},
    {"paneltick", Debug::PanelTick},
};

/** @brief Case insensitive comparison of a name against a (not terminated) config token. */
bool DebugNameMatches(const char* token, size_t len, const char* name) {
  size_t i = 0;
  for (; i < len; i++) {
    if (name[i] == '\0') return false;
    char a = token[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (a != name[i]) return false;
  }
  return name[i] == '\0';
}

}  // namespace

bool ParseDebugMask(const char* text, uint16_t& mask) {
  mask = 0;
  if (text == nullptr || text[0] == '\0') return false;

  const size_t length = strlen(text);
  if (DebugNameMatches(text, length, "off") || strcmp(text, "0") == 0) return true;  // = silent
  if (DebugNameMatches(text, length, "all") || DebugNameMatches(text, length, "on")) {
    mask = DEBUG_ALL;
    return true;
  }

  // A plain number (decimal unless it is written as hex).
  if (text[0] >= '0' && text[0] <= '9') {
    char* end = nullptr;
    // Base 10 by default: strtoul(..., 0) would read "010" as octal 8 and reject "08".
    const int base = (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) ? 16 : 10;
    const unsigned long value = strtoul(text, &end, base);
    if (end != nullptr && *end == '\0') {
      mask = static_cast<uint16_t>(value & DEBUG_ALL);
      return true;
    }
  }

  // Otherwise a comma separated list of names, e.g. "ping,version,rawrx".
  const char* token = text;
  while (*token != '\0') {
    const char* comma = strchr(token, ',');
    size_t len = (comma != nullptr) ? static_cast<size_t>(comma - token) : strlen(token);
    while (len > 0 && *token == ' ') {  // trim
      token++;
      len--;
    }
    while (len > 0 && token[len - 1] == ' ') len--;

    if (len > 0) {
      bool found = false;
      for (const DebugBitName& entry : DEBUG_BITS) {
        if (DebugNameMatches(token, len, entry.name)) {
          mask |= static_cast<uint16_t>(entry.bit);
          found = true;
          break;
        }
      }
      if (!found) return false;
    }
    if (comma == nullptr) break;
    token = comma + 1;
  }
  return mask != 0;
}

}  // namespace xbot::driver::ui
