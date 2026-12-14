/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_inputs.cpp
 * @brief The InputService glue of the YFCoverUI driver: input configuration and panel events.
 *
 * Member definitions of YFCoverUI may live in several translation units. This one owns everything
 * between the panel and the InputService: reading the "yf_cover_ui" input config entries, turning
 * panel buttons/emergency states into Input updates, and the volume keys.
 * Lifecycle/thread/detection is in yf_cover_ui.cpp, the wire in yf_cover_ui_link.cpp.
 */

#include <etl/string_view.h>
#include <ulog.h>

#include <cstring>
#include <globals.hpp>
#include <json_stream.hpp>
#include <services.hpp>
#include <ulog_rate_limit.hpp>
#include <xbot-service/Lock.hpp>

#include "yf_cover_ui.hpp"
#include "yf_cover_ui_debug.hpp"

namespace xbot::driver::ui {

using namespace xbot::driver::input;

// Volume keys of the panels (see CoverUI/Firmware/CoverUI/YardForce/README.md, "Button usage"): the
// calendar panels and the PRO use MON/TUE, the 9/11 key SA panels use 4H/6H. No panel has both pairs,
// so one handler covers all of them - same ids the old low level used.
static int8_t VolumeDirectionFor(const YFCoverUIButton button) {
  switch (button) {
    case YFCoverUIButton::MON:
    case YFCoverUIButton::H4: return 1;  // 4H is the volume up key of the SA panels
    case YFCoverUIButton::TUE:
    case YFCoverUIButton::H6: return -1;
    default: return 0;
  }
}

static constexpr uint8_t VOLUME_STEP = 5;  ///< Step per key press, same as the Sabo cover UI

bool YFCoverUI::OnInputConfigValue(lwjson_stream_parser_t* jsp, const char* key, lwjson_stream_type_t type,
                                   Input& input) {
  if (strcmp(key, "channel") == 0) {
    JsonExpectType(STRING);
    etl::string_view ch{jsp->data.str.buff};
    if (ch == "latch") {
      input.yf_cover_ui.channel = static_cast<uint8_t>(YFCoverUIChannel::LATCH);
      return true;
    }
    if (ch == "stop1") {
      input.yf_cover_ui.channel = static_cast<uint8_t>(YFCoverUIChannel::STOP1);
      return true;
    }
    if (ch == "stop2") {
      input.yf_cover_ui.channel = static_cast<uint8_t>(YFCoverUIChannel::STOP2);
      return true;
    }
    if (ch == "lift") {
      input.yf_cover_ui.channel = static_cast<uint8_t>(YFCoverUIChannel::LIFT);
      return true;
    }
    if (ch == "liftx") {
      input.yf_cover_ui.channel = static_cast<uint8_t>(YFCoverUIChannel::LIFTX);
      return true;
    }
    if (ch == "button") {
      // Set the button flag bit while preserving any button_id bits [6:0] already
      // parsed (JSON key order is not guaranteed, so "button_id" may precede "channel").
      input.yf_cover_ui.channel =
          static_cast<uint8_t>(YFCoverUIChannel::BUTTON_FLAG) | (input.yf_cover_ui.channel & 0x7F);
      return true;
    }
    ULOG_ERROR("YFCoverUI: unknown channel \"%s\"", jsp->data.str.buff);
    return false;
  }
  if (strcmp(key, "button_id") == 0) {
    // Accepts the id from the panel ("7") as well as its name ("ok"), see YFCoverUIButton.
    YFCoverUIButton button = YFCoverUIButton::NONE;
    if (type == LWJSON_STREAM_TYPE_STRING) {
      if (!YFCoverUIButtonFromName(jsp->data.str.buff, button)) {
        ULOG_ERROR("YFCoverUI: unknown button name \"%s\"", jsp->data.str.buff);
        return false;
      }
    } else {
      uint8_t raw_id = 0;
      if (!JsonGetNumber(jsp, type, raw_id)) return false;
      button = static_cast<YFCoverUIButton>(raw_id);
    }
    // Store the button_id in bits [6:0]; preserve bit 7 (BUTTON_FLAG) set by "channel":"button".
    input.yf_cover_ui.channel =
        static_cast<uint8_t>(YFCoverUIChannel::BUTTON_FLAG) | (static_cast<uint8_t>(button) & 0x7F);
    return true;
  }

  // Global driver configuration.
  // id/value pair: id identifies which setting, value provides the parameter.
  if (strcmp(key, "id") == 0) {
    JsonExpectType(STRING);
    if (strcmp(jsp->data.str.buff, "hall_mux") == 0) {
      input.yf_cover_ui.flags |= Input::YF_FLAG_HALL_MUX;
      return true;
    }
    if (strcmp(jsp->data.str.buff, "debug") == 0) {
      input.yf_cover_ui.flags |= Input::YF_FLAG_DEBUG;
      return true;
    }
    if (strcmp(jsp->data.str.buff, "protocol") == 0) {
      // Retired: the panel family is detected from the traffic now. Accepted as a no-op (with its
      // value ignored) so a config written for the old driver still loads instead of disabling the
      // whole yf_cover_ui section.
      input.yf_cover_ui.flags |= Input::YF_FLAG_LEGACY_PROTOCOL;
      ULOG_ONCE(INFO, "YFCoverUI: \"protocol\" in the input config is obsolete and ignored");
      return true;
    }
    ULOG_ERROR("YFCoverUI: unknown id \"%s\"", jsp->data.str.buff);
    return false;
  }
  if (strcmp(key, "value") == 0) {
    JsonExpectType(STRING);
    if (input.yf_cover_ui.flags & Input::YF_FLAG_LEGACY_PROTOCOL) {
      return true;  // value of the retired "protocol" entry: nothing to do
    }
    if (input.yf_cover_ui.flags & Input::YF_FLAG_HALL_MUX) {
      if (strcmp(jsp->data.str.buff, "om") == 0) {
        hall_mux_value_ = 0;
        return true;
      }
      if (strcmp(jsp->data.str.buff, "oem_idc") == 0) {
        hall_mux_value_ = 1;
        return true;
      }
      ULOG_ERROR("YFCoverUI: unknown hall_mux value \"%s\"", jsp->data.str.buff);
      return false;
    } else if (input.yf_cover_ui.flags & Input::YF_FLAG_DEBUG) {
      uint16_t mask = 0;
      if (!ParseDebugMask(jsp->data.str.buff, mask)) {
        ULOG_ERROR("YFCoverUI: unknown debug value \"%s\"", jsp->data.str.buff);
        return false;
      }
      debug_mask_.store(mask);
      ULOG_INFO("YFCoverUI: debug mask 0x%04X", (unsigned)mask);
      return true;
    }
    // "value" parsed before "id" — flags not set yet
    ULOG_ERROR("YFCoverUI: id not set before value");
    return false;
  }
  ULOG_ERROR("YFCoverUI: unknown attribute \"%s\"", key);
  return false;
}

void YFCoverUI::OnPanelButton(const uint8_t button_id, const PanelButtonEvent event) {
  const auto button = static_cast<YFCoverUIButton>(button_id);
  const bool pressed = event != PanelButtonEvent::Released;
  ULOG_DEBUG("YFCoverUI: button %s event %u", YFCoverUIButtonToString(button), static_cast<unsigned>(event));

  // Volume keys of the panels step the low-level master volume on the press edge (the low level owns
  // it, see SoundService). They are still forwarded to the input pipeline below.
  const int8_t direction = VolumeDirectionFor(button);
  if (pressed && direction != 0 && robot != nullptr && robot->HasSound()) {
    AdjustVolume(direction);
  }

  // Only synthesize a press/release pair for complete OM gestures. Timestamp OEM edges as received.
  const bool complete = event == PanelButtonEvent::ShortPress || event == PanelButtonEvent::LongPress;
  xbot::service::Lock lock(&inputs_mutex_);
  if (!inputs_enabled_) return;
  const uint32_t predate = complete ? input_service.GetPressDelay(event == PanelButtonEvent::LongPress) : 0;

  // Inject the level into any registered Input configured as a button with matching button_id.
  // Button inputs are identified by bit 7 of channel being set (BUTTON_FLAG).
  // Bits [6:0] of channel carry the configured button_id.
  for (auto& input : Inputs()) {
    if (YFCoverUIChannelIsButton(input.yf_cover_ui.channel) &&
        YFCoverUIChannelButtonId(input.yf_cover_ui.channel) == button_id) {
      input.Update(pressed, predate);
      if (complete) input.Update(false);
    }
  }
}

void YFCoverUI::OnPanelEmergency(const uint8_t state) {
  xbot::service::Lock lock(&inputs_mutex_);
  emergency_state_ = state;
  emergency_received_ = true;
  if (inputs_enabled_) UpdateEmergencyInputs();
}

void YFCoverUI::OnPanelRain(const bool raining) {
  rain_detected_.store(raining);
}

void YFCoverUI::UpdateEmergencyInputs() {
  const uint8_t state = emergency_state_;
  for (auto& input : Inputs()) {
    if (input.yf_cover_ui.flags & (Input::YF_FLAG_HALL_MUX | Input::YF_FLAG_DEBUG | Input::YF_FLAG_LEGACY_PROTOCOL)) {
      continue;  // skip setup-only entries, they carry no channel
    }
    const uint8_t ch = input.yf_cover_ui.channel;
    if (!YFCoverUIChannelIsButton(ch)) {
      // Emergency channel (bit 7 = 0) — update based on corresponding bit in state
      const bool active = (state & (1u << ch)) != 0;
      input.Update(active);
    }
  }
}

void YFCoverUI::OnStop() {
  xbot::service::Lock lock(&inputs_mutex_);
  CancelInputBindings();
  inputs_enabled_ = false;
}

void YFCoverUI::ClearPanelInputs() {
  // The OM panel can report sensors before its version reply. Only the live levels belong to
  // this session. Pending input emergencies and the EmergencyService latch have their own lifetime.
  xbot::service::Lock lock(&inputs_mutex_);
  emergency_received_ = false;
  emergency_state_ = 0;
  rain_detected_.store(false);
  CancelInputBindings();
}

void YFCoverUI::CancelInputBindings() {
  if (!inputs_enabled_) return;
  for (Input& input : Inputs()) input.Cancel();
}

void YFCoverUI::AdjustVolume(const int8_t direction) {
  // The service owns the volume: GetVolume() already reports a request that is not applied yet,
  // so quick presses accumulate. Mirrors SaboCoverUIDisplay::AdjustVolume().
  const uint8_t current = sound_service.GetVolume();
  const int16_t target = static_cast<int16_t>(current) + static_cast<int16_t>(direction * VOLUME_STEP);
  const uint8_t volume = (target < 0) ? 0U : ((target > 100) ? 100U : static_cast<uint8_t>(target));

  sound_service.RequestVolume(volume);
  sound_service.PlayUiSound((direction > 0) ? SoundId::VOLUME_UP : SoundId::VOLUME_DOWN);
}

}  // namespace xbot::driver::ui
