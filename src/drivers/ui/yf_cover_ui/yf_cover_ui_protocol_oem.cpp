/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem.cpp
 * @brief YardForce OEM protocol implementation (frame parser + handshake, see the header).
 */

#include "yf_cover_ui_protocol_oem.hpp"

#include <ulog.h>

#include <EmergencyServiceBase.hpp>
#include <HighLevelServiceBase.hpp>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace xbot::driver::ui {

namespace {

/**
 * @brief One handshake step: the frame the panel sends and our answer.
 *
 * @c match_len limits how many leading frame bytes are compared (0 = the whole frame). The model
 * string differs between panel models, so its rows only match the "FF FB" header.
 */
struct HandshakeStep {
  const uint8_t* expected;  ///< expected frame bytes, nullptr = match by match_id only
  uint8_t expected_len;     ///< length of the expected frame
  uint16_t match_id;        ///< if != 0: match any frame with this id (needed where models differ)
  const uint8_t* response;  ///< nullptr = built per attempt (PanelConfig, marker byte)
  uint8_t response_len;
  bool completes;  ///< this answer ends the handshake
};

/**
 * @brief Frame ids of the protocol: the 16 bit value payload[0] << 8 | payload[1].
 *
 * Names and meanings come from the traffic captures and from the panel firmware (flash dump of the
 * C500A controller); the header comment of this file has the full picture.
 */
enum class FrameId : uint16_t {
  Ping = 0x4001,         ///< panel -> mainboard: "is a mainboard there?" (starts the handshake)
  LinkStep1 = 0xFFFF,    ///< handshake, no payload: each side answers by echoing the frame
  LinkStep2 = 0xFFFE,    ///< handshake, no payload: like LinkStep1
  PanelConfig = 0xFFFD,  ///< handshake: 3 config bytes mainboard -> panel (battery profile)
  Version = 0xFFFB,      ///< handshake: model/firmware string, panel -> mainboard
  LostLink = 0xFFFA,     ///< panel -> mainboard: "the link is gone, you stopped talking to me"
  KeyEvents = 0x5062,    ///< panel -> mainboard: key events, pushed when a key changes
  KeyStates = 0x5063,    ///< request (mainboard) and live key states (panel) - what we poll
  Leds = 0x508E,         ///< mainboard -> panel: 19 LED codes, see the LED code table above
  Status = 0x5084,       ///< mainboard -> panel: status frame; the panel answers it with a
                         ///< single constant byte (13 - meaning unknown, see TODO(RE))
  PanelTick = 0x501D,    ///< panel -> mainboard: link keepalive, every ~600 ms
};

/// @brief Frame id of a frame, taken from its payload (= frame + 3).
constexpr FrameId GetFrameId(const uint8_t* payload) {
  return static_cast<FrameId>(static_cast<uint16_t>((payload[0] << 8) | payload[1]));
}

/// @return the Debug bit of a frame id, 0 if it has no own bit.
constexpr uint16_t DebugBitForFrame(const FrameId id) {
  switch (id) {
    case FrameId::Ping: return static_cast<uint16_t>(Debug::Ping);
    case FrameId::LinkStep1: return static_cast<uint16_t>(Debug::LinkStep1);
    case FrameId::LinkStep2: return static_cast<uint16_t>(Debug::LinkStep2);
    case FrameId::PanelConfig: return static_cast<uint16_t>(Debug::PanelConfig);
    case FrameId::Version: return static_cast<uint16_t>(Debug::Version);
    case FrameId::LostLink: return static_cast<uint16_t>(Debug::LostLink);
    case FrameId::KeyEvents: return static_cast<uint16_t>(Debug::KeyEvents);
    case FrameId::KeyStates: return static_cast<uint16_t>(Debug::KeyStates);
    case FrameId::Leds: return static_cast<uint16_t>(Debug::Leds);
    case FrameId::Status: return static_cast<uint16_t>(Debug::Status);
    case FrameId::PanelTick: return static_cast<uint16_t>(Debug::PanelTick);
    default: return 0;
  }
}

constexpr uint8_t kPing[] = {0x55, 0xAA, 0x03, 0x40, 0x01, 0x00, 0x43};
constexpr uint8_t kExpectLink1[] = {0x55, 0xAA, 0x02, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kExpectLink2[] = {0x55, 0xAA, 0x02, 0xFF, 0xFE, 0xFE};

constexpr uint8_t kReplyLink1[] = {0x55, 0xAA, 0x02, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kReplyLink2[] = {0x55, 0xAA, 0x02, 0xFF, 0xFE, 0xFE};
constexpr uint8_t kReplyVersion[] = {0x55, 0xAA, 0x02, 0xFF, 0xFB, 0xFB};
constexpr uint8_t kReplyDone[] = {0x55, 0xAA, 0x02, 0x00, 0x00, 0x01};

/**
 * @brief Marker byte the panel expects in the PanelConfig (FF FD) frame.
 *
 * Model specific, and it is not just a sanity check: the panel firmware compares the byte against
 * its own constant and enables parts of its display with it. 6 on a C500A (RM EC4), 3 on an SA
 * (RM ECOW) - without 3 the SA panel never refreshes its LEDs (its refresh task checks the flag the
 * compare sets). Both values are therefore sent on every handshake: a panel ignores the marker it
 * does not expect, so the wrong one is harmless.
 */
constexpr uint8_t kConfigMarkers[] = {0x06, 0x03};
constexpr size_t kConfigMarkerCount = sizeof(kConfigMarkers) / sizeof(kConfigMarkers[0]);

// TODO(RE) measured: every handshake step has to be answered. Leaving one out makes the panel
// repeat that step forever - without the ping answer the ping simply comes again every ~2 s, and
// with the ping answered but no FF FF answer the panel repeats FF FF. So this is the minimum.

// Note: robot-interface has one more row (a repeated ping answered with a single 0x00 byte) that
// "completes" the handshake. A lone 0x00 is not a valid frame, and the panel answered such garbage
// with FF/FA in our captures - which looks like its error path (robot-interface noted "after some
// kind of error, leds went off"). So the handshake is completed by the version ack instead.
constexpr HandshakeStep kHandshake[] = {
    {kPing, sizeof(kPing), 0, kReplyLink1, sizeof(kReplyLink1), false},
    {kExpectLink1, sizeof(kExpectLink1), 0, kReplyLink2, sizeof(kReplyLink2), false},
    // The PanelConfig answer is built per attempt (the marker byte differs per model).
    {kExpectLink2, sizeof(kExpectLink2), 0, nullptr, 0, false},
    // PanelConfig and version are matched by id: their length byte and payload differ per model.
    {nullptr, 0, 0xFFFD, kReplyVersion, sizeof(kReplyVersion), false},
    {nullptr, 0, 0xFFFB, kReplyVersion, sizeof(kReplyVersion), false},
    {nullptr, 0, 0xFFFB, kReplyDone, sizeof(kReplyDone), true},
};
constexpr size_t kHandshakeSteps = sizeof(kHandshake) / sizeof(kHandshake[0]);
static_assert(kHandshakeSteps <= 8, "handshake_sent_mask_ is a uint8_t");

/// No frame for this long means the panel is gone (the real keepalive interval is unknown).
constexpr uint32_t PANEL_TIMEOUT_MS = 3000;

/// Cycle of the cyclic mainboard frames. TODO(RE): the original mainboard used ~75 ms.
constexpr uint32_t CYCLE_MS = 100;

// LED codes used in the LED frame, one byte per LED. The panel itself does the blinking: the high
// nibble is the mode (1 = on, 2 = blink) and the low nibble the period (0 = 500 ms, 1 = 250 ms,
// 2 = 125 ms).
constexpr uint8_t LED_OFF = 0x00;
constexpr uint8_t LED_ON = 0x10;
constexpr uint8_t LED_BLINK_SLOW = 0x20;  // 500 ms
constexpr uint8_t LED_BLINK_FAST = 0x21;  // 250 ms

/**
 * @brief Fill a bar of LEDs, one segment per step.
 *
 * @param codes    LED codes of the frame.
 * @param first    Position of segment 1 (lowest value), the bar grows towards @p last.
 * @param last     Position of the last segment.
 * @param segments Number of segments in the bar.
 * @param value    0.0-1.0 fraction of the bar that is lit.
 */
void FillBar(uint8_t* codes, uint8_t first, uint8_t last, uint8_t segments, float value) {
  const int step = (first > last) ? -1 : 1;
  const float clamped = (value < 0.0f) ? 0.0f : ((value > 1.0f) ? 1.0f : value);
  const int on = static_cast<int>(std::round(clamped * segments));
  for (uint8_t i = 0; i < segments; i++) {
    codes[first + step * i] = (i < on) ? LED_ON : LED_OFF;
  }
}

/// @brief Fill a bar of the panel model; a bar the model does not have is skipped.
void FillPanelBar(uint8_t* codes, const uint8_t first, const uint8_t last, const float value) {
  if (first == OEMPanelModel::NO_POS || last == OEMPanelModel::NO_POS) return;
  const uint8_t segments = static_cast<uint8_t>((first > last) ? (first - last + 1) : (last - first + 1));
  FillBar(codes, first, last, segments, value);
}

/// @brief Set one LED code; positions the panel model does not have are ignored.
void SetLed(uint8_t* codes, const uint8_t pos, const uint8_t code) {
  if (pos == OEMPanelModel::NO_POS) return;
  codes[pos] = code;
}

/// @brief Set every segment of a bar to the same code (e.g. blink the whole bar); NO_POS = no bar.
void SetPanelBar(uint8_t* codes, const uint8_t first, const uint8_t last, const uint8_t code) {
  if (first == OEMPanelModel::NO_POS || last == OEMPanelModel::NO_POS) return;
  const int step = (first > last) ? -1 : 1;
  const int segments = (first > last) ? (first - last + 1) : (last - first + 1);
  for (int i = 0; i < segments; i++) codes[first + step * i] = code;
}

/**
 * @brief TODO(RE) LED position walk.
 *
 * Lights one LED position at a time (1.5 s each) and logs it, so the physical assignment can be
 * written down on an unknown panel. Verified for the C500A, so it is off.
 */
constexpr bool kLedPositionWalk = false;

// Button poll. Two 13-byte frames exist in the panel firmware:
//   50 62 = "key event" buffer, only sent by the panel itself when a key state changes (and only
//           once its link state machine reached state 6); a 50 62 request makes it dump that
//           buffer, which stays 0x00 until such an event was recorded.
//   50 63 = live key states: the panel reads the 13 key GPIOs and answers with one byte per key
//           (0x00 released, 0x01/0x03 pressed, see the debounce in the panel firmware).
// So 50 63 is the one to poll - 50 62 requests only ever returned zeros.
constexpr uint8_t kStatusFrame[] = {0x55, 0xAA, 0x05, 0x50, 0x84, 0x00, 0xFF, 0x01, 0xD8};

}  // namespace

// ============================================================================
// Lifecycle
// ============================================================================

void YFCoverUIOEMProtocol::Reset() {
  rx_len_ = 0;
  handshake_sent_mask_ = 0;
  handshake_done_ = false;
  open_ = false;
  info_[0] = '\0';
  // The model stays: it is only ever replaced by a version frame of the panel in use.
  model_reported_ = false;
  for (bool& pressed : last_buttons_) pressed = false;
  cycle_started_ = false;
  last_cycle_ms_ = 0;
  cycle_count_ = 0;
  led_logged_ = false;
  walk_position_ = static_cast<size_t>(-1);
  walk_start_ms_ = 0;
  unknown_head_len_ = 0;
  unknown_pending_ = false;
  last_unknown_log_ms_ = 0;
}

void YFCoverUIOEMProtocol::Tick(const YFCoverUIStatus& status, uint32_t now_ms) {
  // --- Report frames of a panel we do not understand (rate limited) -------------------------
  // A panel that speaks a different dialect still frames with 55 AA, so the parser hands us its
  // frames; they end up here as "unknown id". Reporting the head bytes helps to identify it.
  // While the model is known such frames are only expected noise (e.g. the SA's periodic 50 00),
  // so they are only reported with the Debug::Unknown bit set.
  if (unknown_pending_ && (model_ == nullptr || DebugEnabled(Debug::Unknown)) &&
      ElapsedMs(now_ms, last_unknown_log_ms_, UNKNOWN_LOG_MS)) {
    unknown_pending_ = false;
    last_unknown_log_ms_ = now_ms;
    char line[UNKNOWN_HEAD_BYTES * 3 + 1];
    size_t pos = 0;
    for (size_t i = 0; i < unknown_head_len_ && (pos + 3U) < sizeof(line); i++) {
      pos += static_cast<size_t>(snprintf(&line[pos], sizeof(line) - pos, "%02X ", unknown_head_[i]));
    }
    line[pos] = '\0';
    ULOG_WARNING("YFCoverUI OEM: unknown panel frame: %s", line);
  }

  if (frame_pending_) {
    frame_pending_ = false;
    last_frame_ms_ = now_ms;
  }

  if (open_ && ElapsedMs(now_ms, last_frame_ms_, PANEL_TIMEOUT_MS)) {
    open_ = false;
    ULOG_INFO("YFCoverUI OEM: panel silent for %u ms, marking it unavailable", (unsigned)PANEL_TIMEOUT_MS);
  }

  // The mainboard only talks to a panel that finished its handshake, and only if its model is
  // known: LED and key frames are model specific.
  if (!open_) return;
  // A model we could not identify (no version frame, e.g. the panel was already linked when we
  // started): keep polling the key frames of every known model, the answer identifies the panel.
  if (model_ == nullptr) {
    if (!model_reported_) {
      model_reported_ = true;
      ULOG_WARNING("YFCoverUI OEM: unknown panel model \"%s\", LEDs stay off until it is identified", info_);
    }
    SendKeyRequest();
    return;
  }

  if (!cycle_started_) {
    cycle_started_ = true;
    last_cycle_ms_ = now_ms - CYCLE_MS;  // send the first cycle right away
  }
  if (!ElapsedMs(now_ms, last_cycle_ms_, CYCLE_MS)) return;
  last_cycle_ms_ = now_ms;

  if (kLedPositionWalk) {
    // TODO(RE): light one LED position after the other (1.5 s each) so the physical assignment can
    // be written down; switch this off once the positions are verified. Every round starts with a
    // "all on" marker (2 slots = 3 s) so the first position can be recognised.
    if (walk_start_ms_ == 0) walk_start_ms_ = now_ms;
    constexpr size_t MARKER_SLOTS = 2;
    const size_t slots = model_->led_count + MARKER_SLOTS;
    const size_t slot = ((now_ms - walk_start_ms_) / 1500U) % slots;
    if (slot != walk_position_) {
      walk_position_ = slot;
      if (slot < MARKER_SLOTS) {
        ULOG_INFO("YFCoverUI OEM: LED walk: all on");
      } else {
        ULOG_INFO("YFCoverUI OEM: LED walk position %u of %u", (unsigned)(slot - MARKER_SLOTS),
                  (unsigned)model_->led_count);
      }
    }
    const size_t pos = (slot < MARKER_SLOTS) ? model_->led_count : (slot - MARKER_SLOTS);
    for (size_t i = 0; i < model_->led_count; i++) {
      led_codes_[i] = (slot < MARKER_SLOTS || i == pos) ? LED_ON : LED_OFF;
    }
  } else {
    BuildLedCodes(status);
  }
  SendLedFrame(led_codes_);

  SendKeyRequest();
  if ((cycle_count_++ & 1U) == 0U) Send(kStatusFrame, sizeof(kStatusFrame));
}

void YFCoverUIOEMProtocol::SendKeyRequest() {
  if (model_ != nullptr) {
    SendFrameWithId(model_->key_request_id);
    return;
  }
  // Model unknown: ask every known model, a panel that understands one of them answers it.
  for (const OEMPanelModel& model : OEM_MODELS) SendFrameWithId(model.key_request_id);
}

void YFCoverUIOEMProtocol::SendFrameWithId(const uint16_t id) {
  if (id == 0) return;
  tx_frame_[0] = SYNC0;
  tx_frame_[1] = SYNC1;
  tx_frame_[2] = 0x02;
  tx_frame_[3] = static_cast<uint8_t>(id >> 8);
  tx_frame_[4] = static_cast<uint8_t>(id & 0xFFU);
  tx_frame_[5] = Checksum(tx_frame_, 5);
  Send(tx_frame_, 6);
}

void YFCoverUIOEMProtocol::BuildLedCodes(const YFCoverUIStatus& status) {
  if (model_ == nullptr) return;
  const OEMPanelModel& m = *model_;
  for (uint8_t& code : led_codes_) code = LED_OFF;

  // ---- High-level state ----
  constexpr uint8_t SUBSTATE_SHIFT = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_SHIFT);
  constexpr uint8_t STATE_MASK = static_cast<uint8_t>((1 << SUBSTATE_SHIFT) - 1);
  constexpr uint8_t SUBSTATE_MASK = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_MASK);
  const auto main_state = static_cast<HighLevelStatus>(status.high_level & STATE_MASK);
  const auto sub_state = static_cast<HighLevelStatus>((status.high_level >> SUBSTATE_SHIFT) & SUBSTATE_MASK);
  const bool docked = (main_state == HighLevelStatus::IDLE);
  const bool battery_known = status.battery_pct >= 0.0f;

  // ---- Battery / charging ----
  // The reference (CoverUI FW) drives the charging lamp from the state of charge: on = fully
  // charged, slow blink = around half, fast blink = empty, off = not docked. The charge current is
  // only used while the state of charge is unknown.
  if (status.adapter_volts > 20.0f) {  // docked (adapter present)
    if (battery_known) {
      if (status.battery_pct >= 0.95f) {
        SetLed(led_codes_, m.pos_charge, LED_ON);
      } else if (status.battery_pct >= 0.45f) {
        SetLed(led_codes_, m.pos_charge, LED_BLINK_SLOW);
      } else {
        SetLed(led_codes_, m.pos_charge, LED_BLINK_FAST);
      }
    } else if (status.charge_current > 0.5f) {
      SetLed(led_codes_, m.pos_charge, LED_BLINK_FAST);
    } else if (status.charge_current > 0.05f) {
      SetLed(led_codes_, m.pos_charge, LED_BLINK_SLOW);
    } else {
      SetLed(led_codes_, m.pos_charge, LED_ON);
    }
  }

  // "Battery low" lamp (on = empty) and the battery bar (physical MON..SUN on a C500A)
  SetLed(led_codes_, m.pos_battery_low, (battery_known && status.battery_pct < 0.10f) ? LED_ON : LED_OFF);
  if (battery_known) FillPanelBar(led_codes_, m.battery_bar_first, m.battery_bar_last, status.battery_pct);

  // ---- GPS quality: 4 segment bar and the Wire/WLAN lamp ----
  // Reference: the bar is a 4 stage GPS quality bar that blinks without a fix, and the Wire (WLAN on
  // the SA panels) lamp grades the reception: on < 25 %, fast blink < 50 %, slow blink < 75 %,
  // off above. The bar stays dark while docked, so a mower in its garage does not blink all day.
  const float gps = status.gps_quality;
  if (docked) {
    FillPanelBar(led_codes_, m.gps_bar_first, m.gps_bar_last, 0.0f);
  } else if (gps < 0.25f) {
    SetPanelBar(led_codes_, m.gps_bar_first, m.gps_bar_last, LED_BLINK_FAST);  // poor / no fix
  } else {
    FillPanelBar(led_codes_, m.gps_bar_first, m.gps_bar_last, gps);
  }

  if (gps < 0.25f) {
    SetLed(led_codes_, m.pos_poor_gps, LED_ON);  // no fix counts as the worst stage
  } else if (gps < 0.50f) {
    SetLed(led_codes_, m.pos_poor_gps, LED_BLINK_FAST);
  } else if (gps < 0.75f) {
    SetLed(led_codes_, m.pos_poor_gps, LED_BLINK_SLOW);
  }

  // ---- S1 = ROS state, S2 = ROS sub state ----
  // Reference: S1 on = running (idle), slow blink = autonomous, fast blink = area recording,
  // off = ROS not running. S2 slow blink = docking or record outline, fast blink = undocking or
  // record obstacle, off = idle or mowing.
  switch (main_state) {
    case HighLevelStatus::IDLE: SetLed(led_codes_, m.pos_s1, LED_ON); break;
    case HighLevelStatus::AUTONOMOUS: SetLed(led_codes_, m.pos_s1, LED_BLINK_SLOW); break;
    case HighLevelStatus::RECORDING: SetLed(led_codes_, m.pos_s1, LED_BLINK_FAST); break;
    default: break;  // UNKNOWN = ROS is not running (yet) -> off
  }

  if (main_state == HighLevelStatus::AUTONOMOUS &&
      (sub_state == HighLevelStatus::SUBSTATE_2 || sub_state == HighLevelStatus::SUBSTATE_3)) {
    SetLed(led_codes_, m.pos_s2,
           (sub_state == HighLevelStatus::SUBSTATE_2) ? LED_BLINK_SLOW : LED_BLINK_FAST);  // docking / undocking
  } else if (main_state == HighLevelStatus::RECORDING) {
    SetLed(led_codes_, m.pos_s2,
           (sub_state == HighLevelStatus::SUBSTATE_2) ? LED_BLINK_FAST : LED_BLINK_SLOW);  // obstacle / outline
  }

  // ---- Emergency ----
  // Reference: slow blink = lifted or tilted, fast blink = stop button pressed. A latched emergency
  // whose condition already cleared stays steady on until it is reset.
  const uint16_t reasons = status.emergency_reasons;
  const bool stop_pressed = (reasons & EmergencyReason::STOP) != 0;
  const bool lift_active =
      (reasons & (EmergencyReason::LIFT | EmergencyReason::LIFT_MULTIPLE | EmergencyReason::COLLISION)) != 0;
  if (stop_pressed) {
    SetLed(led_codes_, m.pos_lifted, LED_BLINK_FAST);
  } else if (lift_active) {
    SetLed(led_codes_, m.pos_lifted, LED_BLINK_SLOW);
  } else if (reasons & EmergencyReason::LATCH) {
    SetLed(led_codes_, m.pos_lifted, LED_ON);  // latched, condition cleared, awaiting reset
  }
}

void YFCoverUIOEMProtocol::SendLedFrame(const uint8_t* codes) {
  if (model_ == nullptr) return;
  const size_t count = (model_->led_count < MAX_LEDS) ? model_->led_count : MAX_LEDS;
  tx_frame_[0] = SYNC0;
  tx_frame_[1] = SYNC1;
  tx_frame_[2] = static_cast<uint8_t>(count + 2U);  // payload = id (2 bytes) + codes
  tx_frame_[3] = static_cast<uint8_t>(model_->led_frame_id >> 8);
  tx_frame_[4] = static_cast<uint8_t>(model_->led_frame_id & 0xFFU);
  for (size_t i = 0; i < count; i++) tx_frame_[5 + i] = codes[i];
  const size_t len = 5 + count + 1;
  tx_frame_[len - 1] = Checksum(tx_frame_, len - 1U);

  // Only log the frame when its content changes, 100 ms frames would flood the log. The codes are
  // compared, not an XOR of them: a bar that goes from 3 to 5 segments changes two bytes from 0x00
  // to 0x10, which an XOR would cancel out.
  if (!led_logged_ || memcmp(codes, last_led_codes_, count) != 0) {
    memcpy(last_led_codes_, codes, count);
    led_logged_ = true;
    if (DebugEnabled(Debug::Leds) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawTx)) {
      LogFrame("TX", tx_frame_, len);
    }
  }
  Send(tx_frame_, len);
}

// ============================================================================
// Frame parser
// ============================================================================

void YFCoverUIOEMProtocol::OnRx(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (rx_len_ >= sizeof(rx_buf_)) {
      if (!IsProbing()) ULOG_WARNING("YFCoverUI OEM: RX buffer overflow, dropping one byte");
      DropFirstByte();
    }
    rx_buf_[rx_len_++] = data[i];
    ParseBuffered();
  }
}

void YFCoverUIOEMProtocol::ParseBuffered() {
  while (rx_len_ > 0) {
    // A frame has to start with 55 AA; drop anything that cannot be the start of one.
    if (rx_buf_[0] != SYNC0) {
      DropFirstByte();
      continue;
    }
    if (rx_len_ == 1) return;  // wait for the second sync byte
    if (rx_buf_[1] != SYNC1) {
      DropFirstByte();
      continue;
    }
    if (rx_len_ < 3) return;  // wait for the length byte

    const size_t frame_len = static_cast<size_t>(rx_buf_[2]) + 4U;
    if (frame_len > sizeof(rx_buf_)) {
      if (!IsProbing()) ULOG_WARNING("YFCoverUI OEM: implausible frame length 0x%02X, resyncing", rx_buf_[2]);
      DropFirstByte();
      continue;
    }
    if (rx_len_ < frame_len) return;  // frame not complete yet

    if (Checksum(rx_buf_, frame_len - 1U) != rx_buf_[frame_len - 1U]) {
      if (!IsProbing()) ULOG_WARNING("YFCoverUI OEM: checksum mismatch (len 0x%02X), resyncing", rx_buf_[2]);
      DropFirstByte();
      continue;
    }

    HandleFrame(rx_buf_, frame_len);

    // Consume the frame, keep whatever arrived behind it.
    const size_t rest = rx_len_ - frame_len;
    if (rest > 0) memmove(rx_buf_, rx_buf_ + frame_len, rest);
    rx_len_ = rest;
  }
}

void YFCoverUIOEMProtocol::DropFirstByte() {
  if (rx_len_ == 0) return;
  memmove(rx_buf_, rx_buf_ + 1, rx_len_ - 1U);
  rx_len_--;
}

// ============================================================================
// Frame handling
// ============================================================================

uint8_t YFCoverUIOEMProtocol::Checksum(const uint8_t* data, size_t len) {
  uint16_t sum = 0;
  for (size_t i = 0; i < len; i++) sum = static_cast<uint16_t>(sum + data[i]);
  return static_cast<uint8_t>(sum & 0xFFU);
}

void YFCoverUIOEMProtocol::LogFrame(const char* direction, const uint8_t* data, size_t len) const {
  char line[64 * 3 + 1];
  size_t pos = 0;
  for (size_t i = 0; i < len && (pos + 3U) < sizeof(line); i++) {
    pos += static_cast<size_t>(snprintf(&line[pos], sizeof(line) - pos, "%02X ", data[i]));
  }
  line[pos] = '\0';
  ULOG_INFO("YFCoverUI OEM %s (%u): %s", direction, (unsigned)len, line);
}

void YFCoverUIOEMProtocol::HandleFrame(const uint8_t* frame, size_t len) {
  // A complete, checksum verified frame: this is an OEM panel (see HasSeenFrame()).
  MarkFrameSeen();

  const uint8_t* payload = frame + 3;
  const size_t payload_len = len - 4U;
  if (payload_len < 2) {
    if (!handshake_done_) TryHandshakeReply(frame, len);
    return;
  }

  const FrameId id = GetFrameId(payload);

  // A ping is no sign of life: a panel that reboots pings, and counting that as a keepalive kept the
  // link "open" while the panel was waiting for a handshake (see the timeout in Tick()).
  if (id != FrameId::Ping) frame_pending_ = true;
  const uint16_t bit = DebugBitForFrame(id);
  if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawRx)) {
    LogFrame("RX", frame, len);
  }

  // Key frames are model specific (see OEMPanelModel), so they are checked before the switch.
  // They also mean the panel has finished its handshake (now or in an earlier attempt).
  bool key_from_events = false;
  if (IsKeyFrame(static_cast<uint16_t>(id), key_from_events)) {
    // A key frame proves that the panel finished its handshake earlier - but only take that
    // shortcut when no handshake is in progress: a panel that answers our key polls while it is
    // restarting its own handshake would otherwise mark the half done handshake as complete, and the
    // panel would never be sent its LED enable (the PanelConfig frame) again.
    if (!handshake_done_ && handshake_sent_mask_ == 0) {
      handshake_done_ = true;
      open_ = true;
      unknown_pending_ = false;
      if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFCoverUI OEM: handshake already done (key frame received)");
    }
    DecodeButtons(payload + 2, payload_len - 2, key_from_events);
    return;
  }

  switch (id) {
    // Handshake frames are answered by TryHandshakeReply() below - they are no "unknown" frames.
    case FrameId::Ping:
    case FrameId::LinkStep1:
    case FrameId::LinkStep2:
    case FrameId::PanelConfig: break;

    // The panel reports its model / firmware string while handshaking.
    case FrameId::Version: StoreInfo(payload + 2, payload_len - 2); break;

    // "the link is gone": the panel's complaint while we are silent.
    case FrameId::LostLink:
      if (DebugEnabled(Debug::LostLink) || DebugEnabled(Debug::Frames)) {
        ULOG_INFO("YFCoverUI OEM: panel reports a lost link");
      }
      break;

    // Known frames that need no handling here.
    case FrameId::Leds:       // mainboard -> panel, we never receive it
    case FrameId::Status:     // the panel's answer to our status frame
    case FrameId::PanelTick:  // the panel's keepalive
      break;

    default:
      // Valid framing but an id we do not know: remember it for the rate limited report in Tick().
      RememberUnknownFrame(frame, len);
      break;
  }

  // NOTE: a ping is NOT a new session trigger. The panels also ping while they are linked, and a
  // forced re-handshake in that state hangs. A rebooted panel is caught by the watchdog instead: a
  // ping does not count as a sign of life (see frame_pending_ above), so the link times out and the
  // driver restarts the detection, which answers the next ping with a fresh handshake.

  if (!handshake_done_) TryHandshakeReply(frame, len);
}

bool YFCoverUIOEMProtocol::IsKeyFrame(const uint16_t id, bool& from_events) {
  if (model_ == nullptr) {
    // No version frame seen (e.g. the panel was already linked when we started): the key frame id
    // tells us the model, because it differs between the panels.
    if (id == 0) return false;
    for (const OEMPanelModel& model : OEM_MODELS) {
      if ((model.key_answer_id != 0 && id == model.key_answer_id) ||
          (model.key_event_id != 0 && id == model.key_event_id)) {
        model_ = &model;
        model_reported_ = true;
        ULOG_INFO("YFCoverUI OEM: panel model %s (from key frame 0x%04X)", model.name, (unsigned)id);
        break;
      }
    }
    if (model_ == nullptr) return false;
  }
  if (model_->key_answer_id != 0 && id == model_->key_answer_id) {
    from_events = false;
    return true;
  }
  if (model_->key_event_id != 0 && id == model_->key_event_id) {
    from_events = true;
    return true;
  }
  return false;
}

void YFCoverUIOEMProtocol::RememberUnknownFrame(const uint8_t* frame, size_t len) {
  unknown_head_len_ = static_cast<uint8_t>((len < UNKNOWN_HEAD_BYTES) ? len : UNKNOWN_HEAD_BYTES);
  memcpy(unknown_head_, frame, unknown_head_len_);
  unknown_pending_ = true;
}

void YFCoverUIOEMProtocol::DecodeButtons(const uint8_t* states, size_t len, const bool from_events) {
  if (model_ == nullptr) return;
  const Debug source = from_events ? Debug::KeyEvents : Debug::KeyStates;
  for (size_t pos = 0; pos < len && pos < model_->key_count && pos < MAX_KEYS; pos++) {
    // The keys are active low: 0x00 = pressed, 0x01 = released (measured on a C500A).
    const bool pressed = (states[pos] == 0x00);
    if (pressed == last_buttons_[pos]) continue;
    last_buttons_[pos] = pressed;

    const YFCoverUIButton id = model_->keys[pos];
    if (DebugEnabled(source) || DebugEnabled(Debug::Frames)) {
      ULOG_INFO("YFCoverUI OEM: key pos %u (%s) value 0x%02X %s", (unsigned)pos, YFCoverUIButtonToString(id),
                (unsigned)states[pos], pressed ? "pressed" : "released");
    }
    if (id != YFCoverUIButton::NONE && events_.button) {
      events_.button(static_cast<uint8_t>(id), pressed, 0);
    }
  }
}

void YFCoverUIOEMProtocol::TryHandshakeReply(const uint8_t* frame, size_t len) {
  for (size_t i = 0; i < kHandshakeSteps; i++) {
    const HandshakeStep& step = kHandshake[i];
    if (step.match_id != 0) {
      // Matched by id only, so the model specific length byte and payload do not matter.
      if (len < 5 || GetFrameId(frame + 3) != static_cast<FrameId>(step.match_id)) continue;
    } else {
      if (len != step.expected_len || memcmp(frame, step.expected, step.expected_len) != 0) continue;
    }

    // The panel restarts its handshake whenever an answer did not arrive in time (or was not
    // accepted), so a repeated first frame means "new attempt": forget the answers of the previous
    // one.
    if (i == 0 && handshake_sent_mask_ != 0) {
      handshake_sent_mask_ = 0;
      ULOG_INFO("YFCoverUI OEM: panel restarted the handshake, answering again");
    }
    if (handshake_sent_mask_ & (1U << i)) continue;  // already answered in this attempt

    handshake_sent_mask_ |= static_cast<uint8_t>(1U << i);

    // The PanelConfig frame carries a model specific marker byte, so one frame per known marker is
    // sent (see kConfigMarkers).
    uint8_t config_frame[9] = {SYNC0, SYNC1, 0x05, 0xFF, 0xFD, 0x00, 0x50, 0x20, 0x00};
    const size_t sent = (step.response != nullptr) ? 1U : kConfigMarkerCount;

    for (size_t n = 0; n < sent; n++) {
      config_frame[5] = kConfigMarkers[n];
      config_frame[8] = Checksum(config_frame, 8);

      const uint8_t* response = (step.response != nullptr) ? step.response : config_frame;
      const size_t response_len = (step.response != nullptr) ? step.response_len : sizeof(config_frame);

      const FrameId reply_id = GetFrameId(response + 3);
      const uint16_t bit = DebugBitForFrame(reply_id);
      if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawTx)) {
        LogFrame("TX", response, response_len);
      }
      Send(response, response_len);
    }

    if (step.completes) {
      handshake_done_ = true;
      open_ = true;
      unknown_pending_ = false;
      if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFCoverUI OEM: handshake done");
    }
    return;
  }
}

void YFCoverUIOEMProtocol::StoreInfo(const uint8_t* payload, size_t len) {
  // Keep it printable and NUL terminated; longer strings are truncated.
  const size_t n = (len < (sizeof(info_) - 1U)) ? len : (sizeof(info_) - 1U);

  for (size_t i = 0; i < n; i++) {
    const char c = static_cast<char>(payload[i]);
    info_[i] = (c >= 0x20 && c < 0x7F) ? c : '.';
  }
  info_[n] = '\0';

  // The version string identifies the panel, so this also picks the LED/key layout to use.
  model_ = OEMPanelModelForVersion(info_);
  if (!model_reported_) {
    model_reported_ = true;
    if (model_ != nullptr) {
      ULOG_INFO("YFCoverUI OEM: panel model %s (\"%s\")", model_->name, info_);
    } else {
      // Reported again by Tick(); without a model there is no LED or key traffic.
      ULOG_WARNING("YFCoverUI OEM: unknown panel model \"%s\"", info_);
    }
  }
}

}  // namespace xbot::driver::ui
