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

#include "yf_cover_ui_led_state.hpp"

namespace xbot::driver::ui {

namespace {

// ---- Protocol constants ----------------------------------------------------------------------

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

/// @return the LED frame code of a lamp mode (see the code table above).
constexpr uint8_t CodeFor(const LedMode mode) {
  switch (mode) {
    case LedMode::On: return LED_ON;
    case LedMode::BlinkSlow: return LED_BLINK_SLOW;
    case LedMode::BlinkFast: return LED_BLINK_FAST;
    default: return LED_OFF;
  }
}

/// @brief Write one segment (0 = first) of the model's GPS bar; models without a bar ignore it.
void SetBarSegment(uint8_t* codes, const OEMPanelModel& m, const uint8_t index, const uint8_t code) {
  if (m.gps_bar_first == OEMPanelModel::NO_POS || m.gps_bar_last == OEMPanelModel::NO_POS) return;
  const int step = (m.gps_bar_first > m.gps_bar_last) ? -1 : 1;
  codes[m.gps_bar_first + step * index] = code;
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
  parser_.Reset();
  handshake_.Reset();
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
  tx_frame_[5] = OemChecksum(tx_frame_, 5);
  Send(tx_frame_, 6);
}

void YFCoverUIOEMProtocol::BuildLedCodes(const YFCoverUIStatus& status) {
  if (model_ == nullptr) return;
  const OEMPanelModel& m = *model_;
  for (uint8_t& code : led_codes_) code = LED_OFF;

  // What the lamps show is protocol independent (see yf_cover_ui_led_state); here it is only mapped
  // onto the LED positions of this panel model.
  const YFCoverUILedState leds = BuildLedState(status);

  SetLed(led_codes_, m.pos_charge, CodeFor(leds.charge));
  SetLed(led_codes_, m.pos_battery_low, CodeFor(leds.battery_low));
  SetLed(led_codes_, m.pos_poor_gps, CodeFor(leds.gps_lamp));
  SetLed(led_codes_, m.pos_s1, CodeFor(leds.s1));
  SetLed(led_codes_, m.pos_s2, CodeFor(leds.s2));
  SetLed(led_codes_, m.pos_lifted, CodeFor(leds.lifted));

  // 4 segment GPS quality bar (blinks as a whole without a fix)
  for (uint8_t i = 0; i < YFCoverUIBar::SEGMENTS; i++) {
    const uint8_t code = leds.gps_bar.blink ? LED_BLINK_FAST : ((i < leds.gps_bar.lit) ? LED_ON : LED_OFF);
    SetBarSegment(led_codes_, m, i, code);
  }

  if (leds.battery_bar_valid) {
    FillPanelBar(led_codes_, m.battery_bar_first, m.battery_bar_last, leds.battery_bar_fill);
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
  tx_frame_[len - 1] = OemChecksum(tx_frame_, len - 1U);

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
  parser_.Feed(data, len, this, &YFCoverUIOEMProtocol::FrameThunk, &YFCoverUIOEMProtocol::ErrorThunk);
}

void YFCoverUIOEMProtocol::FrameThunk(void* ctx, const uint8_t* frame, size_t len) {
  static_cast<YFCoverUIOEMProtocol*>(ctx)->HandleFrame(frame, len);
}

void YFCoverUIOEMProtocol::ErrorThunk(void* ctx, const OemFrameError error) {
  auto* self = static_cast<YFCoverUIOEMProtocol*>(ctx);
  if (self->IsProbing()) return;  // garbage from the other family, not worth a warning
  switch (error) {
    case OemFrameError::Overflow: ULOG_WARNING("YFCoverUI OEM: RX buffer overflow, dropping one byte"); break;
    case OemFrameError::BadLength: ULOG_WARNING("YFCoverUI OEM: implausible frame length, resyncing"); break;
    case OemFrameError::BadChecksum: ULOG_WARNING("YFCoverUI OEM: checksum mismatch, resyncing"); break;
  }
}

// ============================================================================
// Frame handling
// ============================================================================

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
    if (!handshake_.Done()) AnswerHandshake(frame, len);
    return;
  }

  const OemFrameId id = OemGetFrameId(payload);

  // A ping is no sign of life: a panel that reboots pings, and counting that as a keepalive kept the
  // link "open" while the panel was waiting for a handshake (see the timeout in Tick()).
  if (id != OemFrameId::Ping) frame_pending_ = true;
  const uint16_t bit = OemDebugBitForFrame(id);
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
    if (!handshake_.Done() && !handshake_.InProgress()) {
      handshake_.MarkDone();
      open_ = true;
      unknown_pending_ = false;
      if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFCoverUI OEM: handshake already done (key frame received)");
    }
    DecodeButtons(payload + 2, payload_len - 2, key_from_events);
    return;
  }

  switch (id) {
    // Handshake frames are answered by TryHandshakeReply() below - they are no "unknown" frames.
    case OemFrameId::Ping:
    case OemFrameId::LinkStep1:
    case OemFrameId::LinkStep2:
    case OemFrameId::PanelConfig: break;

    // The panel reports its model / firmware string while handshaking.
    case OemFrameId::Version: StoreInfo(payload + 2, payload_len - 2); break;

    // "the link is gone": the panel's complaint while we are silent.
    case OemFrameId::LostLink:
      if (DebugEnabled(Debug::LostLink) || DebugEnabled(Debug::Frames)) {
        ULOG_INFO("YFCoverUI OEM: panel reports a lost link");
      }
      break;

    // Known frames that need no handling here.
    case OemFrameId::Leds:       // mainboard -> panel, we never receive it
    case OemFrameId::Status:     // the panel's answer to our status frame
    case OemFrameId::PanelTick:  // the panel's keepalive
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

  if (!handshake_.Done()) AnswerHandshake(frame, len);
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

void YFCoverUIOEMProtocol::AnswerHandshake(const uint8_t* frame, size_t len) {
  uint8_t reply[OemHandshake::MAX_REPLY];
  const OemHandshakeResult result = handshake_.OnFrame(frame, len, reply);

  if (result.restarted) ULOG_INFO("YFCoverUI OEM: panel restarted the handshake, answering again");
  if (result.reply_len == 0) return;

  const uint16_t bit = OemDebugBitForFrame(OemGetFrameId(reply + 3));
  if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawTx)) {
    LogFrame("TX", reply, result.reply_len);
  }
  Send(reply, result.reply_len);

  if (result.completed) {
    open_ = true;
    unknown_pending_ = false;
    if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFCoverUI OEM: handshake done");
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
