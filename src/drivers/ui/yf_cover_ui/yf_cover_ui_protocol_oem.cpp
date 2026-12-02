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
  const uint8_t* expected;
  uint8_t match_len;  ///< 0 = compare the whole frame
  const uint8_t* response;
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
constexpr uint8_t kVersionHeader[] = {0x55, 0xAA, 0x1B, 0xFF, 0xFB};
constexpr uint8_t kExpectLink1[] = {0x55, 0xAA, 0x02, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kExpectLink2[] = {0x55, 0xAA, 0x02, 0xFF, 0xFE, 0xFE};
constexpr uint8_t kExpectConfig[] = {0x55, 0xAA, 0x03, 0xFF, 0xFD, 0x06, 0x04};

constexpr uint8_t kReplyLink1[] = {0x55, 0xAA, 0x02, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kReplyLink2[] = {0x55, 0xAA, 0x02, 0xFF, 0xFE, 0xFE};
constexpr uint8_t kReplyConfig[] = {0x55, 0xAA, 0x05, 0xFF, 0xFD, 0x06, 0x50, 0x20, 0x76};
constexpr uint8_t kReplyVersion[] = {0x55, 0xAA, 0x02, 0xFF, 0xFB, 0xFB};
constexpr uint8_t kReplyDone[] = {0x55, 0xAA, 0x02, 0x00, 0x00, 0x01};

// TODO(RE) measured: every handshake step has to be answered. Leaving one out makes the panel
// repeat that step forever - without the ping answer the ping simply comes again every ~2 s, and
// with the ping answered but no FF FF answer the panel repeats FF FF. So this is the minimum.

// Note: robot-interface has one more row (a repeated ping answered with a single 0x00 byte) that
// "completes" the handshake. A lone 0x00 is not a valid frame, and the panel answered such garbage
// with FF/FA in our captures - which looks like its error path (robot-interface noted "after some
// kind of error, leds went off"). So the handshake is completed by the version ack instead.
constexpr HandshakeStep kHandshake[] = {
    {kPing, 0, kReplyLink1, sizeof(kReplyLink1), false},
    {kExpectLink1, 0, kReplyLink2, sizeof(kReplyLink2), false},
    {kExpectLink2, 0, kReplyConfig, sizeof(kReplyConfig), false},
    {kExpectConfig, 0, kReplyVersion, sizeof(kReplyVersion), false},
    {kVersionHeader, sizeof(kVersionHeader), kReplyVersion, sizeof(kReplyVersion), false},
    {kVersionHeader, sizeof(kVersionHeader), kReplyDone, sizeof(kReplyDone), true},
};
constexpr size_t kHandshakeSteps = sizeof(kHandshake) / sizeof(kHandshake[0]);
static_assert(kHandshakeSteps <= 8, "handshake_sent_mask_ is a uint8_t");

/// No frame for this long means the panel is gone (the real keepalive interval is unknown).
constexpr uint32_t PANEL_TIMEOUT_MS = 10000;

/// Cycle of the cyclic mainboard frames. TODO(RE): the original mainboard used ~75 ms.
constexpr uint32_t CYCLE_MS = 100;

// LED codes used in the LED frame, one byte per LED. The panel itself does the blinking: the high
// nibble is the mode (1 = on, 2 = blink) and the low nibble the period (0 = 500 ms, 1 = 250 ms,
// 2 = 125 ms).
constexpr uint8_t LED_OFF = 0x00;
constexpr uint8_t LED_ON = 0x10;
constexpr uint8_t LED_BLINK_SLOW = 0x20;  // 500 ms
constexpr uint8_t LED_BLINK_FAST = 0x21;  // 250 ms

/// LEDs we drive. The frame carries one more code (index 18, the "rear" LED of other panel models).
constexpr size_t LED_COUNT = 18;
constexpr uint8_t LED_FRAME_LEN = 0x15;  ///< payload length: 50 8E + 19 LED codes

// LED positions inside the LED frame (one code per LED). Order verified on a C500A by lighting
// single positions and groups: 0 = the lamp that blinks for "mower lifted", 3 = the charging lamp,
// 4..7 = 2/4/6/8 HR, 8/9/10 = S1/S2/LOCK, 11..17 = MON..SUN.
// Note: this is *not* the numbering of the OM protocol's LedId (see kPinByLedNum[] in the C500
// panel firmware), that one was made for the OM protocol and differs from the OEM frame order.
// The day and hour LEDs are no day/hour lamps in the original firmware: the 7 weekday LEDs are a
// battery bar and the 4 HR LEDs a GPS bar.
constexpr uint8_t POS_LIFTED = 0;          ///< "mower lifted / emergency" lamp
constexpr uint8_t POS_POOR_GPS = 1;        ///< "poor GPS" lamp (physical label WIRE)
constexpr uint8_t POS_BATTERY_LOW = 2;     ///< "battery low" lamp (physical label BAT)
constexpr uint8_t POS_CHARGE = 3;          ///< charging lamp
constexpr uint8_t POS_GPS_BAR_1 = 4;       ///< 4-segment GPS bar, segment 1 (physical 2HR)
constexpr uint8_t POS_GPS_BAR_4 = 7;       ///< 4-segment GPS bar, segment 4 (physical 8HR)
constexpr uint8_t POS_S1 = 8;              ///< S1 = autonomous mowing
constexpr uint8_t POS_S2 = 9;              ///< S2 = docking / undocking
constexpr uint8_t POS_LOCK = 10;           ///< lock lamp
constexpr uint8_t POS_BATTERY_BAR_1 = 11;  ///< 7-segment battery bar, segment 1 (physical MON)
constexpr uint8_t POS_BATTERY_BAR_7 = 17;  ///< 7-segment battery bar, segment 7 (physical SUN)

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

/**
 * @brief TODO(RE) LED position walk.
 *
 * Lights one LED position at a time (1.5 s each, position 0..17) and logs it, so the physical
 * assignment can be written down on an unknown panel. Verified for the C500A, so it is off.
 */
constexpr bool kLedPositionWalk = false;

// Button poll. Two 13-byte frames exist in the panel firmware:
//   50 62 = "key event" buffer, only sent by the panel itself when a key state changes (and only
//           once its link state machine reached state 6); a 50 62 request makes it dump that
//           buffer, which stays 0x00 until such an event was recorded.
//   50 63 = live key states: the panel reads the 13 key GPIOs and answers with one byte per key
//           (0x00 released, 0x01/0x03 pressed, see the debounce in the panel firmware).
// So 50 63 is the one to poll - 50 62 requests only ever returned zeros.
constexpr uint8_t kButtonRequest[] = {0x55, 0xAA, 0x02, 0x50, 0x63, 0xB4};
constexpr uint8_t kStatusFrame[] = {0x55, 0xAA, 0x05, 0x50, 0x84, 0x00, 0xFF, 0x01, 0xD8};

/**
 * @brief Logical button id per position in the panel's key frame (50 62 / 50 63).
 *
 * Measured on a C500A by pressing all 12 keys: 0 CLK, 1 S1, 2 S2, 3 LOCK, 4 OK, 5 MON, 6 TUE,
 * 7 WED, 8 THU, 9 FRI, 10 SAT, 11 SUN. Position 12 is unused.
 * The ids are the same ones the OM panels use (see YFCoverUIButton), so a single ROS input
 * configuration works for both protocols. HOME and PLAY do not appear in the frame - on the OEM
 * panels they are wired directly to the carrier board (GPIO).
 */
constexpr YFCoverUIButton kButtonIdByPos[] = {
    YFCoverUIButton::CLK, YFCoverUIButton::S1,  YFCoverUIButton::S2,   YFCoverUIButton::LOCK, YFCoverUIButton::OK,
    YFCoverUIButton::MON, YFCoverUIButton::TUE, YFCoverUIButton::WED,  YFCoverUIButton::THU,  YFCoverUIButton::FRI,
    YFCoverUIButton::SAT, YFCoverUIButton::SUN, YFCoverUIButton::NONE,
};
constexpr size_t kButtonPositions = sizeof(kButtonIdByPos) / sizeof(kButtonIdByPos[0]);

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
  for (bool& pressed : last_buttons_) pressed = false;
  cycle_started_ = false;
  last_cycle_ms_ = 0;
  cycle_count_ = 0;
  last_led_code_ = 0xFF;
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
  if (unknown_pending_ && ElapsedMs(now_ms, last_unknown_log_ms_, UNKNOWN_LOG_MS)) {
    unknown_pending_ = false;
    last_unknown_log_ms_ = now_ms;
    char line[UNKNOWN_HEAD_BYTES * 3 + 1];
    size_t pos = 0;
    for (size_t i = 0; i < unknown_head_len_ && (pos + 3U) < sizeof(line); i++) {
      pos += static_cast<size_t>(snprintf(&line[pos], sizeof(line) - pos, "%02X ", unknown_head_[i]));
    }
    line[pos] = '\0';
    ULOG_WARNING("YFUI OEM: unknown panel frame: %s", line);
  }

  if (frame_pending_) {
    frame_pending_ = false;
    last_frame_ms_ = now_ms;
  }

  if (open_ && ElapsedMs(now_ms, last_frame_ms_, PANEL_TIMEOUT_MS)) {
    open_ = false;
    ULOG_INFO("YFUI OEM: panel silent for %u ms, marking it unavailable", (unsigned)PANEL_TIMEOUT_MS);
  }

  // The mainboard only talks to a panel that finished its handshake.
  if (!open_) return;

  if (!cycle_started_) {
    cycle_started_ = true;
    last_cycle_ms_ = now_ms - CYCLE_MS;  // send the first cycle right away
  }
  if (!ElapsedMs(now_ms, last_cycle_ms_, CYCLE_MS)) return;
  last_cycle_ms_ = now_ms;

  if (kLedPositionWalk) {
    // TODO(RE): light one LED position after the other (1.5 s each) so the physical assignment can
    // be written down; switch this off once the positions are verified.
    if (walk_start_ms_ == 0) walk_start_ms_ = now_ms;
    const size_t pos = ((now_ms - walk_start_ms_) / 1500U) % LED_COUNT;
    if (pos != walk_position_) {
      walk_position_ = pos;
      ULOG_INFO("YFUI OEM: LED position walk %u", (unsigned)pos);
    }
    for (size_t i = 0; i < LED_COUNT; i++) led_codes_[i] = (i == pos) ? LED_ON : LED_OFF;
  } else {
    BuildLedCodes(status);
  }
  SendLedFrame(led_codes_);

  Send(kButtonRequest, sizeof(kButtonRequest));
  if ((cycle_count_++ & 1U) == 0U) Send(kStatusFrame, sizeof(kStatusFrame));
}

void YFCoverUIOEMProtocol::BuildLedCodes(const YFCoverUIStatus& status) {
  for (uint8_t& code : led_codes_) code = LED_OFF;

  // ---- Battery / charging ----
  // Charging lamp: fast blink = high current, slow blink = trickle, on = charged/docked
  if (status.adapter_volts > 20.0f) {  // docked (adapter present)
    if (status.charge_current > 0.5f) {
      led_codes_[POS_CHARGE] = LED_BLINK_FAST;
    } else if (status.charge_current > 0.05f) {
      led_codes_[POS_CHARGE] = LED_BLINK_SLOW;
    } else {
      led_codes_[POS_CHARGE] = LED_ON;  // charged
    }
  }

  // "Battery low" lamp and the 7-segment battery bar (physical MON..SUN LEDs)
  const bool battery_known = status.battery_pct >= 0.0f;
  led_codes_[POS_BATTERY_LOW] = (battery_known && status.battery_pct < 0.20f) ? LED_ON : LED_OFF;
  if (battery_known) {
    FillBar(led_codes_, POS_BATTERY_BAR_1, POS_BATTERY_BAR_7, 7, status.battery_pct);
  }

  // ---- High-level state ----
  constexpr uint8_t SUBSTATE_SHIFT = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_SHIFT);
  constexpr uint8_t STATE_MASK = static_cast<uint8_t>((1 << SUBSTATE_SHIFT) - 1);
  constexpr uint8_t SUBSTATE_MASK = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_MASK);
  const auto main_state = static_cast<HighLevelStatus>(status.high_level & STATE_MASK);
  const auto sub_state = static_cast<HighLevelStatus>((status.high_level >> SUBSTATE_SHIFT) & SUBSTATE_MASK);
  const bool docked = (main_state == HighLevelStatus::IDLE);

  // ---- GPS quality and the 4-segment GPS bar (physical 2/4/6/8HR LEDs) ----
  // gps_quality is a 0.0-1.0 fraction (negative = no fix). The bar is only dark while docked,
  // otherwise it shows the reception and blinks while it is bad, so it is never silently off.
  // TODO(RE): a blinking lamp for "no fix" is a guess, the original pattern is unknown.
  if (docked) {
    FillBar(led_codes_, POS_GPS_BAR_1, POS_GPS_BAR_4, 4, 0.0f);
  } else if (status.gps_quality < 0.25f) {
    FillBar(led_codes_, POS_GPS_BAR_1, POS_GPS_BAR_4, 4, 0.0f);
    led_codes_[POS_POOR_GPS] = LED_BLINK_FAST;
  } else {
    FillBar(led_codes_, POS_GPS_BAR_1, POS_GPS_BAR_4, 4, status.gps_quality);
  }

  // ---- S1 / S2 mode lamps ----
  if (main_state == HighLevelStatus::AUTONOMOUS && sub_state == HighLevelStatus::SUBSTATE_1) {
    led_codes_[POS_S1] = LED_ON;  // mowing
  } else if (main_state == HighLevelStatus::AUTONOMOUS) {
    led_codes_[POS_S1] = LED_BLINK_SLOW;  // autonomous, not mowing (e.g. navigating)
  }
  if (main_state == HighLevelStatus::AUTONOMOUS &&
      (sub_state == HighLevelStatus::SUBSTATE_2 || sub_state == HighLevelStatus::SUBSTATE_3)) {
    led_codes_[POS_S2] = LED_ON;  // docking / undocking
  } else if (main_state == HighLevelStatus::RECORDING) {
    led_codes_[POS_S2] = LED_BLINK_SLOW;  // recording a map
  }

  // ---- Emergency ----
  // Blink while a physical condition is active, steady on while the emergency is only latched, off
  // when there is no emergency.
  const uint16_t reasons = status.emergency_reasons;
  const bool condition_active = (reasons & (EmergencyReason::STOP | EmergencyReason::LIFT |
                                            EmergencyReason::LIFT_MULTIPLE | EmergencyReason::COLLISION)) != 0;
  if (condition_active) {
    led_codes_[POS_LIFTED] = LED_BLINK_FAST;  // condition present (e.g. wheel tilted)
  } else if (reasons & EmergencyReason::LATCH) {
    led_codes_[POS_LIFTED] = LED_ON;  // latched, condition cleared, awaiting reset
  }
}

void YFCoverUIOEMProtocol::SendLedFrame(const uint8_t* codes) {
  constexpr uint16_t id = static_cast<uint16_t>(FrameId::Leds);
  tx_frame_[0] = SYNC0;
  tx_frame_[1] = SYNC1;
  tx_frame_[2] = LED_FRAME_LEN;
  tx_frame_[3] = static_cast<uint8_t>(id >> 8);
  tx_frame_[4] = static_cast<uint8_t>(id & 0xFF);
  for (size_t i = 0; i < LED_COUNT; i++) tx_frame_[5 + i] = codes[i];
  tx_frame_[5 + LED_COUNT] = 0x00;  // index 18 = "rear" LED, kept off (not used on a C500)
  const size_t len = 5 + LED_COUNT + 1 + 1;
  tx_frame_[len - 1] = Checksum(tx_frame_, len - 1U);

  // Only log the frame when its content changes, 100 ms frames would flood the log.
  uint8_t content = 0;
  for (size_t i = 0; i < LED_COUNT; i++) content ^= codes[i];
  if (content != last_led_code_) {
    last_led_code_ = content;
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
      if (!IsProbing()) ULOG_WARNING("YFUI OEM: RX buffer overflow, dropping one byte");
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
      if (!IsProbing()) ULOG_WARNING("YFUI OEM: implausible frame length 0x%02X, resyncing", rx_buf_[2]);
      DropFirstByte();
      continue;
    }
    if (rx_len_ < frame_len) return;  // frame not complete yet

    if (Checksum(rx_buf_, frame_len - 1U) != rx_buf_[frame_len - 1U]) {
      if (!IsProbing()) ULOG_WARNING("YFUI OEM: checksum mismatch (len 0x%02X), resyncing", rx_buf_[2]);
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
  ULOG_INFO("YFUI OEM %s (%u): %s", direction, (unsigned)len, line);
}

void YFCoverUIOEMProtocol::HandleFrame(const uint8_t* frame, size_t len) {
  frame_pending_ = true;
  // A complete, checksum verified frame: this is an OEM panel (see HasSeenFrame()).
  MarkFrameSeen();

  const uint8_t* payload = frame + 3;
  const size_t payload_len = len - 4U;
  if (payload_len < 2) {
    if (!handshake_done_) TryHandshakeReply(frame, len);
    return;
  }

  const FrameId id = GetFrameId(payload);
  const uint16_t bit = DebugBitForFrame(id);
  if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawRx)) {
    LogFrame("RX", frame, len);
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
        ULOG_INFO("YFUI OEM: panel reports a lost link");
      }
      break;

    // Key frames mean the panel has finished its handshake (now or in an earlier attempt).
    // KeyEvents carries the panel's key events, KeyStates the live states (see kButtonRequest).
    case FrameId::KeyEvents:
    case FrameId::KeyStates:
      if (!handshake_done_) {
        handshake_done_ = true;
        open_ = true;
        unknown_pending_ = false;
        if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFUI OEM: handshake already done (key frame received)");
      }
      DecodeButtons(payload + 2, payload_len - 2, id == FrameId::KeyEvents);
      return;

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

  if (!handshake_done_) TryHandshakeReply(frame, len);
}

void YFCoverUIOEMProtocol::RememberUnknownFrame(const uint8_t* frame, size_t len) {
  unknown_head_len_ = static_cast<uint8_t>((len < UNKNOWN_HEAD_BYTES) ? len : UNKNOWN_HEAD_BYTES);
  memcpy(unknown_head_, frame, unknown_head_len_);
  unknown_pending_ = true;
}

void YFCoverUIOEMProtocol::DecodeButtons(const uint8_t* states, size_t len, const bool from_events) {
  const Debug source = from_events ? Debug::KeyEvents : Debug::KeyStates;
  for (size_t pos = 0; pos < len && pos < kButtonPositions; pos++) {
    // The keys are active low: 0x00 = pressed, 0x01 = released (measured on a C500A).
    const bool pressed = (states[pos] == 0x00);
    if (pressed == last_buttons_[pos]) continue;
    last_buttons_[pos] = pressed;

    const YFCoverUIButton id = kButtonIdByPos[pos];
    if (DebugEnabled(source) || DebugEnabled(Debug::Frames)) {
      ULOG_INFO("YFUI OEM: key pos %u (%s) value 0x%02X %s", (unsigned)pos, YFCoverUIButtonToString(id),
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
    const size_t cmp = (step.match_len != 0) ? step.match_len : len;
    if (cmp > len || memcmp(frame, step.expected, cmp) != 0) continue;

    // The panel restarts its handshake whenever an answer did not arrive in time, so a repeated
    // first frame means "new attempt": forget the answers of the previous one.
    if (i == 0 && handshake_sent_mask_ != 0) {
      ULOG_INFO("YFUI OEM: panel restarted the handshake, answering again");
      handshake_sent_mask_ = 0;
    }
    if (handshake_sent_mask_ & (1U << i)) continue;  // already answered in this attempt

    handshake_sent_mask_ |= static_cast<uint8_t>(1U << i);

    const FrameId reply_id = GetFrameId(step.response + 3);
    const uint16_t bit = DebugBitForFrame(reply_id);
    if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawTx)) {
      LogFrame("TX", step.response, step.response_len);
    }
    Send(step.response, step.response_len);

    if (step.completes) {
      handshake_done_ = true;
      open_ = true;
      unknown_pending_ = false;
      if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFUI OEM: handshake done");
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
}

}  // namespace xbot::driver::ui
