/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem_model.hpp
 * @brief Per-model description of the YardForce OEM panels (LED layout, key mapping, frame ids).
 *
 * All OEM panels speak the same protocol family (55 AA framing, FF xx handshake, 50 84 status,
 * 40 xx data frames), but they differ in
 *  - the id and length of the LED frame (C500A: 50 8E with 19 codes, SA: 50 8B with 11 codes),
 *  - the number and order of the LEDs and keys,
 *  - the id of the key frames.
 *
 * A descriptor describes one panel; the model is picked from the version string the panel reports
 * during the handshake ("RM EC4_V1.00_2020(210629)" -> prefix "RM EC4").
 */

#ifndef YF_COVER_UI_PROTOCOL_OEM_MODEL_HPP
#define YF_COVER_UI_PROTOCOL_OEM_MODEL_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "yf_cover_ui_types.hpp"

namespace xbot::driver::ui {

/**
 * @brief One OEM panel model.
 *
 * LED positions are indexes into the LED frame (one code byte per LED), NO_POS marks a lamp the
 * model does not have. Bars are given as first/last position and grow from first to last; a bar
 * with first == NO_POS means "the model has no such bar".
 */
struct OEMPanelModel {
  static constexpr uint8_t NO_POS = 0xFF;

  const char* version_prefix;  ///< how the panel identifies itself in its version string
  const char* name;            ///< short model name for the log

  // ---- LED frame (mainboard -> panel) ----
  uint16_t led_frame_id;      ///< frame id of the LED frame
  uint8_t led_count;          ///< LED code bytes in the frame
  uint8_t pos_lifted;         ///< emergency / "mower lifted" lamp
  uint8_t pos_poor_gps;       ///< "poor GPS" lamp (labelled WIRE / Connected)
  uint8_t pos_battery_low;    ///< "battery low" lamp
  uint8_t pos_charge;         ///< charging / dock power lamp
  uint8_t pos_setup;          ///< pairing / WLAN lamp (NO_POS on panels without one)
  uint8_t gps_bar_first;      ///< GPS bar (physical 2/4/6/8 HR or 4H..10H), segment 1
  uint8_t gps_bar_last;       ///< GPS bar, last segment
  uint8_t pos_s1;             ///< S1 = autonomous mowing
  uint8_t pos_s2;             ///< S2 = docking / undocking
  uint8_t pos_lock;           ///< lock lamp
  uint8_t battery_bar_first;  ///< battery bar, segment 1 (NO_POS = no bar)
  uint8_t battery_bar_last;   ///< battery bar, last segment

  // ---- Key frames ----
  uint16_t key_request_id;      ///< frame we send to poll the key states (0 = polling unknown)
  uint16_t key_answer_id;       ///< id the panel answers with (0 = unknown)
  uint16_t key_event_id;        ///< id of the panel's pushed key events (0 = no such frame)
  uint8_t key_state_bytes;      ///< length of a complete key sample, including unused positions
  uint8_t key_count;            ///< entries in keys[]
  const YFCoverUIButton* keys;  ///< logical button per position in the key frame
};

/**
 * @brief Key positions of the C500A ("RM EC4", 12 keys), measured by pressing all of them.
 *
 * The panel has two 13-byte key frames:
 *   50 62 = "key event" buffer, only sent by the panel itself when a key state changes (and only
 *           once its link state machine reached state 6). A 50 62 request makes it dump that buffer,
 *           which stays 0x00 until such an event was recorded - polling it only ever returned zeros.
 *   50 63 = live key states: the panel reads its 13 key GPIOs and answers with one byte per key,
 *           0x01 released and 0x00 pressed (measured: idle is all 0x01, one key held turns exactly
 *           its own byte to 0x00). Position 12 is unused, the 12 keys below are positions 0-11.
 * So 50 63 is the one to poll - see key_request_id.
 *
 * HOME and PLAY do not appear in the frame: they are wired straight to the carrier board (GPIO).
 */
inline constexpr YFCoverUIButton OEM_KEYS_C500A[] = {
    YFCoverUIButton::CLK, YFCoverUIButton::S1,  YFCoverUIButton::S2,  YFCoverUIButton::LOCK,
    YFCoverUIButton::OK,  YFCoverUIButton::MON, YFCoverUIButton::TUE, YFCoverUIButton::WED,
    YFCoverUIButton::THU, YFCoverUIButton::FRI, YFCoverUIButton::SAT, YFCoverUIButton::SUN,
};

/**
 * @brief Key positions of the SA ("RM ECOW", 8 key states in the 50 3D frame).
 *
 * Measured by pressing every key: 0 4H, 1 6H, 2 8H, 3 10H, 4 S1, 5 S2, 6 LOCK, 7 unused.
 * HOME and PLAY do not appear in the frame - like on the C500A they are wired straight to the
 * carrier board (GPIO). Position 7 may be the WLAN/Setup key of the 10B/12L variant.
 */
inline constexpr YFCoverUIButton OEM_KEYS_SA[] = {
    YFCoverUIButton::H4, YFCoverUIButton::H6, YFCoverUIButton::H8,   YFCoverUIButton::H10,
    YFCoverUIButton::S1, YFCoverUIButton::S2, YFCoverUIButton::LOCK,
};

/**
 * @brief The known OEM panels.
 *
 * SA 9B/11L: 9 keys (4H 6H 8H 10H S1 S2 HOME LOCK PLAY) and 11 LEDs, order measured by lighting one
 * position at a time: 0 lifted, 1 WLAN/Setup (GPS quality), 2 battery, 3 dock power, 4..7 = 4H 6H 8H
 * 10H, 8 S1, 9 S2, 10 lock. The frame is 50 8B and the panel firmware takes at most 12 codes
 * (min(payload, 12)), so the 10B/12L variant has room for one more.
 * TODO(RE) The SA 10B/12L (the same plus a WLAN/"Setup" key and lamp, 12 codes) and the NX100i
 * (18 keys, 3 lamps, LCD) need their own descriptors once such a panel is available.
 */
inline constexpr OEMPanelModel OEM_MODELS[] = {
    {
        "RM EC4",  // C500A / RM-EC4
        "C500A",
        0x508E,  // LED frame, 19 codes (index 18 = "rear" LED, unused on a C500A)
        19,
        0,                      // lifted
        1,                      // poor GPS / WIRE
        2,                      // battery low
        3,                      // charge
        OEMPanelModel::NO_POS,  // setup
        4,                      // GPS bar = physical 2/4/6/8 HR
        7,
        8,   // S1
        9,   // S2
        10,  // lock
        11,  // battery bar = physical MON..SUN
        17,
        0x5063,  // key poll
        0x5063,  // key answer
        0x5062,  // key events
        13,      // position 12 is unused
        sizeof(OEM_KEYS_C500A) / sizeof(OEM_KEYS_C500A[0]),
        OEM_KEYS_C500A,
    },
    {
        "RM ECOW",  // SA
        "SA 9B/11L",
        0x508B,  // LED frame, 11 codes
        11,
        0,                      // lifted
        1,                      // WLAN/Setup lamp = GPS quality (see the CoverUI FW reference)
        2,                      // battery
        3,                      // dock power
        OEMPanelModel::NO_POS,  // no separate pairing lamp on the 9B/11L
        4,                      // 4H..10H lamps
        7,
        8,                      // S1
        9,                      // S2
        10,                     // lock
        OEMPanelModel::NO_POS,  // no battery bar
        OEMPanelModel::NO_POS,
        0x503D,  // key poll: answers with 8 bytes, one GPIO/key state each
        0x503D,  // key states (the panel pushes 50 3C on a key change, contents not understood)
        0,       // no separate event frame decoded (TODO(RE) 50 3C)
        8,       // position 7 is unused
        sizeof(OEM_KEYS_SA) / sizeof(OEM_KEYS_SA[0]),
        OEM_KEYS_SA,
    },
};

inline constexpr size_t OEM_MODEL_COUNT = sizeof(OEM_MODELS) / sizeof(OEM_MODELS[0]);

/**
 * @brief Pick the model descriptor matching a panel version string.
 * @param info  Version string reported by the panel, e.g. "RM EC4_V1.00_2020(210629)".
 * @return the matching descriptor, nullptr if no model matches.
 */
inline const OEMPanelModel* OEMPanelModelForVersion(const char* info) {
  if (info == nullptr || info[0] == '\0') return nullptr;
  for (const OEMPanelModel& model : OEM_MODELS) {
    const size_t len = strlen(model.version_prefix);
    if (len != 0 && strncmp(info, model.version_prefix, len) == 0) return &model;
  }
  return nullptr;
}

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OEM_MODEL_HPP
