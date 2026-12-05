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

#include "ulog_rate_limit.hpp"
#include "yf_cover_ui_led_state.hpp"

namespace xbot::driver::ui {

namespace {

// ---- Protocol constants ----------------------------------------------------------------------

// Guards for the model descriptors: their LED and key counts have to fit the buffers the protocol
// sizes with MAX_LEDS / MAX_KEYS, otherwise SendLedFrame() would clamp a model silently.
constexpr uint8_t MaxModelLeds() {
  uint8_t max = 0;
  for (const OEMPanelModel& model : OEM_MODELS) {
    max = (model.led_count > max) ? model.led_count : max;
  }
  return max;
}

constexpr uint8_t MaxModelKeys() {
  uint8_t max = 0;
  for (const OEMPanelModel& model : OEM_MODELS) {
    max = (model.key_count > max) ? model.key_count : max;
  }
  return max;
}

static_assert(MaxModelLeds() <= YFCoverUIOEMProtocol::MAX_LEDS,
              "a panel model has more LED codes than YFCoverUIOEMProtocol::MAX_LEDS");
static_assert(MaxModelKeys() <= YFCoverUIOEMProtocol::MAX_KEYS,
              "a panel model has more key positions than YFCoverUIOEMProtocol::MAX_KEYS");

constexpr uint32_t PANEL_TIMEOUT_MS = 3000;

/// Cycle of the cyclic mainboard frames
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
  const uint8_t on = BarSegments(value, segments);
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

/// The wire code of a lamp mode, indexed by LedMode (see the code table above). The index is the
/// enum value, so the table has to list every mode in enum order - see the static_assert.
constexpr uint8_t LED_MODE_CODES[] = {
    LED_OFF,         // LedMode::Off
    LED_ON,          // LedMode::On
    LED_BLINK_SLOW,  // LedMode::BlinkSlow
    LED_BLINK_FAST,  // LedMode::BlinkFast
};
static_assert(sizeof(LED_MODE_CODES) == static_cast<size_t>(LedMode::BlinkFast) + 1U,
              "LED_MODE_CODES must have one entry per LedMode");

/// @return the LED frame code of a lamp mode.
constexpr uint8_t CodeFor(const LedMode mode) {
  return LED_MODE_CODES[static_cast<size_t>(mode)];
}

/// @brief Write one segment (0 = first) of the model's GPS bar; models without a bar ignore it.
void SetBarSegment(uint8_t* codes, const OEMPanelModel& m, const uint8_t index, const uint8_t code) {
  if (m.gps_bar_first == OEMPanelModel::NO_POS || m.gps_bar_last == OEMPanelModel::NO_POS) return;
  const int step = (m.gps_bar_first > m.gps_bar_last) ? -1 : 1;
  codes[m.gps_bar_first + step * index] = code;
}

/// The cyclic status frame (id 50 84), sent every second cycle (~200 ms, see CYCLE_MS).
///
/// The payload 00 FF 01 is replayed from the original mainboard: what it means is unknown, and so is
/// whether the panel needs it at all. The panel answers the frame with one constant byte, which is
/// ignored (see HandleFrame).
constexpr uint8_t kStatusPayload[] = {0x00, 0xFF, 0x01};
constexpr OEMFrameBytes<sizeof(kStatusPayload)> kStatusFrame{OEMWireIdOf(OEMFrame::Status), kStatusPayload};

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
  last_cycle_ticks_ = 0;
  cycle_count_ = 0;
  led_logged_ = false;
  last_unknown_log_ticks_ = 0;
}

void YFCoverUIOEMProtocol::Tick(const YFCoverUIStatus& status, uint32_t now) {
  if (frame_pending_) {
    frame_pending_ = false;
    last_frame_ticks_ = now;
  }

  if (open_ && Elapsed(now, last_frame_ticks_, PANEL_TIMEOUT_MS)) {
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
    last_cycle_ticks_ = now - TIME_MS2I(CYCLE_MS);  // send the first cycle right away
  }
  if (!Elapsed(now, last_cycle_ticks_, CYCLE_MS)) return;
  last_cycle_ticks_ = now;

  BuildLedCodes(status);
  SendLedFrame(led_codes_);

  SendKeyRequest();
  if ((cycle_count_++ & 1U) == 0U) Send(kStatusFrame.data, kStatusFrame.size());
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
  Send(tx_frame_, OEMBuildFrame(tx_frame_, id, nullptr, 0));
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

  // 4 segment GPS quality bar: proportional with an RTK fix, blinking as a whole without one
  for (uint8_t i = 0; i < YFCoverUIBar::SEGMENTS; i++) {
    // Off/BlinkSlow/BlinkFast hit every segment, only a lit bar needs the per segment fill.
    const LedMode segment =
        (leds.gps_bar.mode != LedMode::On) ? leds.gps_bar.mode : ((i < leds.gps_bar.lit) ? LedMode::On : LedMode::Off);
    SetBarSegment(led_codes_, m, i, CodeFor(segment));
  }

  if (leds.battery_bar_valid) {
    FillPanelBar(led_codes_, m.battery_bar_first, m.battery_bar_last, leds.battery_bar_fill);
  }
}

void YFCoverUIOEMProtocol::SendLedFrame(const uint8_t* codes) {
  if (model_ == nullptr) return;
  const size_t count = (model_->led_count < MAX_LEDS) ? model_->led_count : MAX_LEDS;
  const size_t len = OEMBuildFrame(tx_frame_, model_->led_frame_id, codes, count);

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

void YFCoverUIOEMProtocol::ErrorThunk(void* ctx, const OEMFrameError error) {
  auto* self = static_cast<YFCoverUIOEMProtocol*>(ctx);
  if (self->IsProbing()) return;  // garbage from the other family, not worth a warning
  switch (error) {
    case OEMFrameError::Overflow: ULOG_WARNING("YFCoverUI OEM: RX buffer overflow, dropping one byte"); break;
    case OEMFrameError::BadLength: ULOG_WARNING("YFCoverUI OEM: implausible frame length, resyncing"); break;
    case OEMFrameError::BadChecksum: ULOG_WARNING("YFCoverUI OEM: checksum mismatch, resyncing"); break;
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

  const uint16_t wire_id = OEMFrameIdFrom(payload);
  const OEMFrame frame_id = OEMFrameFrom(wire_id);

  // A ping is no sign of life: a panel that reboots pings, and counting that as a keepalive kept the
  // link "open" while the panel was waiting for a handshake (see the timeout in Tick()).
  if (frame_id != OEMFrame::Ping) frame_pending_ = true;
  const uint16_t bit = OEMDebugBitForFrame(frame_id);
  if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawRx)) {
    LogFrame("RX", frame, len);
  }

  // Key frames are model specific (see OEMPanelModel), so they are checked before the switch.
  // They also mean the panel has finished its handshake (now or in an earlier attempt).
  bool key_from_events = false;
  if (IsKeyFrame(wire_id, key_from_events)) {
    // A key frame proves that the panel finished its handshake earlier - but only take that
    // shortcut when no handshake is in progress: a panel that answers our key polls while it is
    // restarting its own handshake would otherwise mark the half done handshake as complete, and the
    // panel would never be sent its LED enable (the PanelConfig frame) again.
    if (!handshake_.Done() && !handshake_.InProgress()) {
      handshake_.MarkDone();
      open_ = true;
      if (DebugEnabled(Debug::Frames)) ULOG_INFO("YFCoverUI OEM: handshake already done (key frame received)");
    }
    DecodeButtons(payload + 2, payload_len - 2, key_from_events);
    return;
  }

  switch (frame_id) {
    // Handshake frames are answered by TryHandshakeReply() below - they are no "unknown" frames.
    case OEMFrame::Ping:
    case OEMFrame::LinkStep1:
    case OEMFrame::LinkStep2:
    case OEMFrame::PanelConfig: break;

    // The panel reports its model / firmware string while handshaking.
    case OEMFrame::Version: StoreInfo(payload + 2, payload_len - 2); break;

    // "the link is gone": the panel's complaint while we are silent.
    case OEMFrame::LostLink:
      if (DebugEnabled(Debug::LostLink) || DebugEnabled(Debug::Frames)) {
        ULOG_INFO("YFCoverUI OEM: panel reports a lost link");
      }
      break;

    // Known frames that need no handling here.
    case OEMFrame::Leds:       // mainboard -> panel, we never receive it
    case OEMFrame::Status:     // the panel's answer to our status frame
    case OEMFrame::PanelTick:  // the panel's keepalive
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
  // A panel that speaks a different dialect still frames with 55 AA, so the parser hands us its
  // frames - reporting their head bytes is the only way to identify such a panel. While the model is
  // known such frames are expected noise (the SA sends a periodic 50 00 for example), so they are
  // only reported with the Debug::Unknown bit.
  if (model_ != nullptr && !DebugEnabled(Debug::Unknown)) return;

  constexpr size_t HEAD_BYTES = 8;
  constexpr uint32_t LOG_EVERY_MS = 10000;
  // Checked before the frame is formatted: an unknown frame arriving every 600 ms must not cost a
  // snprintf per frame.
  if (!UlogRateLimit(&last_unknown_log_ticks_, TIME_MS2I(LOG_EVERY_MS))) return;

  const size_t head = (len < HEAD_BYTES) ? len : HEAD_BYTES;
  char line[HEAD_BYTES * 3 + 1];
  size_t pos = 0;
  for (size_t i = 0; i < head; i++) {
    pos += static_cast<size_t>(snprintf(&line[pos], sizeof(line) - pos, "%02X ", frame[i]));
  }
  line[pos] = '\0';
  ULOG_WARNING("YFCoverUI OEM: unknown panel frame: %s", line);
}

void YFCoverUIOEMProtocol::DecodeButtons(const uint8_t* states, size_t len, const bool from_events) {
  if (model_ == nullptr) return;
  const Debug source = from_events ? Debug::KeyEvents : Debug::KeyStates;
  for (size_t pos = 0; pos < len && pos < model_->key_count && pos < MAX_KEYS; pos++) {
    // The keys are active low: 0x01 = released, 0x00 = pressed (measured: one key held turns only
    // its own byte to 0x00, see OEM_KEYS_C500A).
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
  uint8_t reply[OEMHandshake::MAX_REPLY];
  const OEMHandshakeResult result = handshake_.OnFrame(frame, len, reply);

  if (result.restarted) ULOG_INFO("YFCoverUI OEM: panel restarted the handshake, answering again");
  if (result.reply_len == 0) return;

  const uint16_t bit = OEMDebugBitForFrame(OEMFrameFrom(OEMFrameIdFrom(reply + 3)));
  if ((bit != 0 && DebugEnabled(bit)) || DebugEnabled(Debug::Frames) || DebugEnabled(Debug::RawTx)) {
    LogFrame("TX", reply, result.reply_len);
  }
  Send(reply, result.reply_len);

  if (result.completed) {
    open_ = true;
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
