/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_om.cpp
 * @brief OpenMower (COBS/CRC-16) protocol implementation for the YardForce CoverUI driver.
 */

#include "yf_cover_ui_protocol_om.hpp"

#include <cobs.h>
#include <etl/crc16_ccitt.h>
#include <ulog.h>

#include <EmergencyServiceBase.hpp>
#include <HighLevelServiceBase.hpp>
#include <cmath>

namespace xbot::driver::ui {

// ============================================================================
// Lifecycle
// ============================================================================

void YFCoverUIOMProtocol::Reset() {
  rx_len_ = 0;
  topic_bitmask_ = Topic::Leds;
  ui_interval_ = DEFAULT_INTERVAL_MS;
  last_emergency_bitmask_ = 0;
  subscription_dirty_ = false;
  version_pending_ = false;
  started_ = false;
  open_ = false;
  version_ = 0;
}

void YFCoverUIOMProtocol::Tick(const YFCoverUIStatus& status, const uint32_t now_ms) {
  if (!started_) {
    // Prime the timers: poll the panel right away, the first UI update follows after 500 ms.
    started_ = true;
    last_version_poll_ms_ = now_ms - VERSION_POLL_MS;
    last_ui_update_ms_ = now_ms - 500;
  }

  // --- Version timeout: no reply to the last poll means the panel stopped talking ---
  // HandleVersion() clears version_pending_ as soon as a reply arrives, so this only fires when
  // the panel genuinely failed to answer.
  if (version_pending_ && ElapsedMs(now_ms, version_request_ms_, VERSION_TIMEOUT_MS)) {
    version_pending_ = false;
    if (open_) {
      open_ = false;
      // Drop the panel's emergency state, an unplugged panel must not latch an emergency.
      if (events_.emergency) events_.emergency(0);
    }
  }

  // --- Periodic presence poll ---
  if (ElapsedMs(now_ms, last_version_poll_ms_, VERSION_POLL_MS)) {
    SendVersionRequest();
    last_version_poll_ms_ = now_ms;
    version_request_ms_ = now_ms;
    version_pending_ = true;
  }

  const uint8_t emergency_bitmask = BuildEmergencyBitmask(status);

  // --- Emergency change -> push ll_status immediately ---
  // The graphical panel displays the emergency state, so don't make it wait for the next interval.
  if (emergency_bitmask != last_emergency_bitmask_) {
    last_emergency_bitmask_ = emergency_bitmask;
    if (topic_bitmask_ & Topic::LLStatus) SendStatus(status, emergency_bitmask);
  }

  // --- A (new) subscription is answered right away: a panel that just rebooted would
  //     otherwise show empty values for up to one interval ---
  if (subscription_dirty_) {
    subscription_dirty_ = false;
    SendSubscribed(status, emergency_bitmask);
    last_ui_update_ms_ = now_ms;
    return;
  }

  // --- Periodic UI update (every topic the panel subscribed to) ---
  if (ElapsedMs(now_ms, last_ui_update_ms_, ui_interval_)) {
    SendSubscribed(status, emergency_bitmask);
    last_ui_update_ms_ = now_ms;
  }
}

// ============================================================================
// Protocol RX
// ============================================================================

void YFCoverUIOMProtocol::OnRx(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    const uint8_t b = data[i];
    if (b == 0x00) {
      // End of COBS packet — decode and dispatch if we have data
      if (rx_len_ > 0) {
        const cobs_decode_result res = cobs_decode(decode_buf_, sizeof(decode_buf_), rx_buf_, rx_len_);
        if (res.status == COBS_DECODE_OK) {
          HandleMessage(decode_buf_, res.out_len);
        } else {
          if (!IsProbing())
            ULOG_WARNING("YFCoverUI OM: COBS decode error (status %u, len=%u)", (unsigned)res.status,
                         (unsigned)rx_len_);
        }
        rx_len_ = 0;
      }
    } else {
      if (rx_len_ < RX_BUF_SIZE) {
        rx_buf_[rx_len_++] = b;
      } else {
        // Buffer overflow — discard accumulated data and start over
        if (!IsProbing()) ULOG_WARNING("YFCoverUI OM: RX buffer overflow, discarding");
        rx_len_ = 0;
      }
    }
  }
}

void YFCoverUIOMProtocol::HandleMessage(const uint8_t* buf, size_t len) {
  if (len < 1) return;

  // Validate CRC (last 2 bytes are the CRC, over all preceding bytes)
  if (len < 3) {
    if (!IsProbing()) ULOG_WARNING("YFCoverUI OM: message too short (%u bytes)", (unsigned)len);
    return;
  }
  const uint16_t received_crc = static_cast<uint16_t>(buf[len - 2]) | (static_cast<uint16_t>(buf[len - 1]) << 8);
  const uint16_t computed_crc = CalcCRC(buf, len - 2);
  if (received_crc != computed_crc) {
    if (!IsProbing())
      ULOG_WARNING("YFCoverUI OM: CRC mismatch (got 0x%04X, expected 0x%04X)", received_crc, computed_crc);
    return;
  }

  // A complete, CRC verified packet: this is an OM panel (see YFCoverUIProtocolBase::HasSeenFrame()).
  MarkFrameSeen();

  switch (static_cast<YFCoverUIFrame>(buf[0])) {
    case YFCoverUIFrame::GetVersion:
      if (len == sizeof(msg_get_version)) {
        HandleVersion(reinterpret_cast<const msg_get_version*>(buf));
      }
      break;
    case YFCoverUIFrame::GetButton:
      if (len == sizeof(msg_event_button)) {
        HandleButton(reinterpret_cast<const msg_event_button*>(buf));
      }
      break;
    case YFCoverUIFrame::GetEmergency:
      if (len == sizeof(msg_event_emergency)) {
        HandleEmergency(reinterpret_cast<const msg_event_emergency*>(buf));
      }
      break;
    case YFCoverUIFrame::GetRain:
      if (len == sizeof(msg_event_rain)) {
        HandleRain(reinterpret_cast<const msg_event_rain*>(buf));
      }
      break;
    case YFCoverUIFrame::GetSubscribe:
      if (len == sizeof(msg_event_subscribe)) {
        HandleSubscribe(reinterpret_cast<const msg_event_subscribe*>(buf));
      }
      break;
    default: ULOG_WARNING("YFCoverUI OM: unknown message type 0x%02X", buf[0]); break;
  }
}

void YFCoverUIOMProtocol::HandleVersion(const msg_get_version* msg) {
  ULOG_DEBUG("YFCoverUI OM: version response, UI firmware v%u", msg->version);
  version_pending_ = false;  // reply received -> cancel the pending-timeout
  version_ = msg->version;
  open_ = true;
}

void YFCoverUIOMProtocol::HandleButton(const msg_event_button* msg) {
  ULOG_DEBUG("YFCoverUI OM: button %u pressed (duration %u)", msg->button_id, msg->press_duration);
  if (!events_.button) return;
  // The OM panel reports a press together with its hold count and no release, so feed the driver a
  // press/release pair - the same thing the old InjectPress() helper did.
  const auto button_id = static_cast<uint8_t>(msg->button_id & 0x7F);
  events_.button(button_id, true, msg->press_duration);
  events_.button(button_id, false, 0);
}

void YFCoverUIOMProtocol::HandleEmergency(const msg_event_emergency* msg) {
  ULOG_DEBUG("YFCoverUI OM: emergency state 0x%02X", msg->state);
  if (events_.emergency) events_.emergency(msg->state);
}

void YFCoverUIOMProtocol::HandleRain(const msg_event_rain* msg) {
  const bool raining = (msg->value < msg->threshold);
  ULOG_DEBUG("YFCoverUI OM: rain sensor value=%lu threshold=%lu raining=%d", (unsigned long)msg->value,
             (unsigned long)msg->threshold, (int)raining);
  if (events_.rain) events_.rain(raining);
}

void YFCoverUIOMProtocol::HandleSubscribe(const msg_event_subscribe* msg) {
  ULOG_DEBUG("YFCoverUI OM: subscribe topics=0x%02X interval=%u ms", msg->topic_bitmask, msg->interval);
  if (msg->interval >= 100 && msg->interval <= 10000) {
    ui_interval_ = msg->interval;
  } else if (msg->interval > 0) {
    ULOG_WARNING("YFCoverUI OM: ignoring out-of-range interval %u ms", msg->interval);
  }

  if (msg->topic_bitmask != topic_bitmask_) {
    topic_bitmask_ = msg->topic_bitmask;
    ULOG_INFO("YFCoverUI OM: panel subscribed topics 0x%02X", msg->topic_bitmask);
  }
  // Answer every request right away: a panel that rebooted re-subscribes with the same mask and
  // would otherwise wait up to one interval for its first update.
  subscription_dirty_ = true;
}

// ============================================================================
// Protocol TX
// ============================================================================

void YFCoverUIOMProtocol::SendMessage(const void* msg, size_t size) {
  // Every known message has to fit in tx_buf_ after COBS encoding. msg_set_ll_status is the
  // largest one; the assert makes sure that stays true if a message grows.
  static constexpr size_t kMaxMsg = sizeof(msg_set_ll_status);
  static_assert(sizeof(msg_get_version) <= kMaxMsg && sizeof(msg_set_buzzer) <= kMaxMsg &&
                    sizeof(msg_set_leds) <= kMaxMsg && sizeof(msg_set_hl_state) <= kMaxMsg &&
                    sizeof(msg_event_button) <= kMaxMsg && sizeof(msg_event_emergency) <= kMaxMsg &&
                    sizeof(msg_event_rain) <= kMaxMsg && sizeof(msg_event_subscribe) <= kMaxMsg,
                "msg_set_ll_status must stay the largest OM protocol message");
  static_assert(COBS_ENCODE_DST_BUF_LEN_MAX(kMaxMsg) + 1 <= TX_BUF_SIZE,
                "TX_BUF_SIZE too small for largest protocol message after COBS encoding");

  // One byte of tx_buf_ stays reserved for the packet delimiter; cobs_encode() bounds-checks the
  // rest of the destination buffer.
  const cobs_encode_result res = cobs_encode(tx_buf_, sizeof(tx_buf_) - 1, msg, size);
  if (res.status != COBS_ENCODE_OK) {
    ULOG_WARNING("YFCoverUI OM: COBS encode failed (status %u, %u bytes)", (unsigned)res.status, (unsigned)size);
    return;
  }
  tx_buf_[res.out_len] = 0x00;  // COBS packet delimiter

  Send(tx_buf_, res.out_len + 1);
}

void YFCoverUIOMProtocol::SendVersionRequest() {
  msg_get_version msg{};
  msg.type = static_cast<uint8_t>(YFCoverUIFrame::GetVersion);
  msg.version = 0;
  msg.crc = CalcCRC(reinterpret_cast<const uint8_t*>(&msg), sizeof(msg) - sizeof(msg.crc));
  SendMessage(&msg, sizeof(msg));
}

void YFCoverUIOMProtocol::SendLeds(const YFCoverUIStatus& status) {
  msg_set_leds leds_msg{};
  leds_msg.type = static_cast<uint8_t>(YFCoverUIFrame::SetLeds);
  BuildLedMessage(status, leds_msg);
  leds_msg.crc = CalcCRC(reinterpret_cast<const uint8_t*>(&leds_msg), sizeof(leds_msg) - sizeof(leds_msg.crc));
  SendMessage(&leds_msg, sizeof(leds_msg));
}

void YFCoverUIOMProtocol::SendSubscribed(const YFCoverUIStatus& status, const uint8_t emergency_bitmask) {
  // Same order as the old low level: LEDs first, then the extended status topics.
  if (topic_bitmask_ & Topic::Leds) SendLeds(status);
  if (topic_bitmask_ & Topic::LLStatus) SendStatus(status, emergency_bitmask);
  if (topic_bitmask_ & Topic::HLState) SendHighLevelState(status);
}

void YFCoverUIOMProtocol::SendStatus(const YFCoverUIStatus& status, const uint8_t emergency_bitmask) {
  msg_set_ll_status msg{};
  msg.type = static_cast<uint8_t>(YFCoverUIFrame::SetLLStatus);

  // ---- Status bits ----
  msg.status_bitmask = LLStatusBit::Initialized;
  if (status.high_level != static_cast<uint8_t>(HighLevelStatus::UNKNOWN)) {
    msg.status_bitmask |= LLStatusBit::RaspiPower;
  }
  if (open_) msg.status_bitmask |= LLStatusBit::UiAvail;
  if (status.rain) msg.status_bitmask |= LLStatusBit::Rain;
  if (status.sound_available) msg.status_bitmask |= LLStatusBit::SoundAvail;
  // LLStatusBit::SoundBusy stays clear: the sound service has no "is playing" query and the
  // panel does not evaluate the bit.

  // Same "docked and actually charging" criterion as the charging LED (see BuildLedMessage())
  if (status.adapter_volts > 20.0f && status.charge_current > 0.05f) {
    msg.status_bitmask |= LLStatusBit::Charging;
  }

  msg.emergency_bitmask = emergency_bitmask;
  msg.v_charge = status.adapter_volts;
  msg.v_battery = status.battery_volts;
  msg.charging_current = status.charge_current;

  // Battery state of charge in percent (informational, the panel draws bars from the voltage)
  if (status.battery_pct >= 0.0f) {
    const float pct = status.battery_pct * 100.0f;
    msg.batt_percentage = (pct >= 100.0f) ? 100U : static_cast<uint8_t>(std::round(pct));
  }

  msg.crc = CalcCRC(reinterpret_cast<const uint8_t*>(&msg), sizeof(msg) - sizeof(msg.crc));
  SendMessage(&msg, sizeof(msg));
}

void YFCoverUIOMProtocol::SendHighLevelState(const YFCoverUIStatus& status) {
  msg_set_hl_state msg{};
  msg.type = static_cast<uint8_t>(YFCoverUIFrame::SetHLState);
  // HighLevelStatus already encodes the mode in bits 0-5 and the substate in bits 6-7, which is
  // exactly the layout the panel expects (see HighLevelState in the old low level).
  msg.current_mode = status.high_level;

  // The snapshot carries GPS quality as a 0.0-1.0 fraction (negative = no fix), the panel wants
  // 0-100 %.
  if (status.gps_quality > 0.0f) {
    const float pct = status.gps_quality * 100.0f;
    msg.gps_quality = (pct >= 100.0f) ? 100U : static_cast<uint8_t>(std::round(pct));
  }

  msg.crc = CalcCRC(reinterpret_cast<const uint8_t*>(&msg), sizeof(msg) - sizeof(msg.crc));
  SendMessage(&msg, sizeof(msg));
}

// ============================================================================
// State mapping
// ============================================================================

void YFCoverUIOMProtocol::BuildLedMessage(const YFCoverUIStatus& status, msg_set_leds& msg) {
  // ---- High-level state ----
  const uint8_t SUBSTATE_SHIFT = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_SHIFT);
  const uint8_t STATE_MASK = static_cast<uint8_t>((1 << SUBSTATE_SHIFT) - 1);
  const uint8_t SUBSTATE_MASK = static_cast<uint8_t>(HighLevelStatus::SUBSTATE_MASK);

  const HighLevelStatus main_state = static_cast<HighLevelStatus>(status.high_level & STATE_MASK);
  const HighLevelStatus sub_state = static_cast<HighLevelStatus>((status.high_level >> SUBSTATE_SHIFT) & SUBSTATE_MASK);
  const bool docked = (main_state == HighLevelStatus::IDLE);
  const bool battery_known = status.battery_pct >= 0.0f;

  // ---- Battery / charging ----
  // The reference (CoverUI FW) drives the charging LED from the state of charge: on = fully
  // charged, slow blink = around half, fast blink = empty, off = not docked. The charge current is
  // only used while the state of charge is unknown.
  if (status.adapter_volts > 20.0f) {  // Docked (adapter present)
    if (battery_known) {
      if (status.battery_pct >= 0.95f) {
        setLed(msg, LedId::Charging, LedState::On);
      } else if (status.battery_pct >= 0.45f) {
        setLed(msg, LedId::Charging, LedState::BlinkSlow);
      } else {
        setLed(msg, LedId::Charging, LedState::BlinkFast);
      }
    } else if (status.charge_current > 0.5f) {
      setLed(msg, LedId::Charging, LedState::BlinkFast);
    } else if (status.charge_current > 0.05f) {
      setLed(msg, LedId::Charging, LedState::BlinkSlow);
    } else {
      setLed(msg, LedId::Charging, LedState::On);  // Charged
    }
  } else {
    setLed(msg, LedId::Charging, LedState::Off);
  }

  // Battery low LED (on = empty) and battery bar (LED5-LED11, 7 segments)
  setLed(msg, LedId::BatteryLow, (battery_known && status.battery_pct < 0.10f) ? LedState::On : LedState::Off);
  if (battery_known) {
    setBars7(msg, static_cast<double>(status.battery_pct));
  }

  // ---- GPS quality (LED15-LED18, 4 segments) and the Wire/WLAN LED ----
  // Reference: the bar is a 4 stage GPS quality bar that blinks without a fix, and the Wire (WLAN on
  // the SA panels) LED grades the reception: on < 25 %, fast blink < 50 %, slow blink < 75 %, off
  // above. The bar stays dark while docked, so a mower in its garage does not blink all day.
  const float gps = status.gps_quality;
  if (docked) {
    setBars4(msg, 0.0);  // docked -> GPS bar off
  } else if (gps < 0.25f) {
    setBars4(msg, -1.0);  // blink all 4 -> poor reception / no fix
  } else {
    setBars4(msg, static_cast<double>(gps));  // proportional, good reception
  }

  if (gps < 0.25f) {
    setLed(msg, LedId::PoorGps, LedState::On);  // no fix counts as the worst stage
  } else if (gps < 0.50f) {
    setLed(msg, LedId::PoorGps, LedState::BlinkFast);
  } else if (gps < 0.75f) {
    setLed(msg, LedId::PoorGps, LedState::BlinkSlow);
  } else {
    setLed(msg, LedId::PoorGps, LedState::Off);
  }

  // ---- S1 = ROS state, S2 = ROS sub state ----
  // Reference: S1 on = running (idle), slow blink = autonomous, fast blink = area recording,
  // off = ROS not running. S2 slow blink = docking or record outline, fast blink = undocking or
  // record obstacle, off = idle or mowing.
  switch (main_state) {
    case HighLevelStatus::IDLE: setLed(msg, LedId::S1, LedState::On); break;
    case HighLevelStatus::AUTONOMOUS: setLed(msg, LedId::S1, LedState::BlinkSlow); break;
    case HighLevelStatus::RECORDING: setLed(msg, LedId::S1, LedState::BlinkFast); break;
    default: setLed(msg, LedId::S1, LedState::Off); break;  // UNKNOWN = ROS not running
  }

  if (main_state == HighLevelStatus::AUTONOMOUS &&
      (sub_state == HighLevelStatus::SUBSTATE_2 || sub_state == HighLevelStatus::SUBSTATE_3)) {
    setLed(msg, LedId::S2, (sub_state == HighLevelStatus::SUBSTATE_2) ? LedState::BlinkSlow : LedState::BlinkFast);
  } else if (main_state == HighLevelStatus::RECORDING) {
    setLed(msg, LedId::S2, (sub_state == HighLevelStatus::SUBSTATE_2) ? LedState::BlinkFast : LedState::BlinkSlow);
  } else {
    setLed(msg, LedId::S2, LedState::Off);
  }

  // ---- Emergency / mower-lifted LED ----
  // Reference: slow blink = lifted or tilted, fast blink = stop button pressed. A latched emergency
  // whose condition already cleared stays steady on until it is reset.
  const uint16_t emergency_reasons = status.emergency_reasons;
  const bool stop_pressed = (emergency_reasons & EmergencyReason::STOP) != 0;
  const bool lift_active =
      (emergency_reasons & (EmergencyReason::LIFT | EmergencyReason::LIFT_MULTIPLE | EmergencyReason::COLLISION)) != 0;
  const bool latched = (emergency_reasons & EmergencyReason::LATCH) != 0;

  if (stop_pressed) {
    setLed(msg, LedId::MowerLifted, LedState::BlinkFast);
  } else if (lift_active) {
    setLed(msg, LedId::MowerLifted, LedState::BlinkSlow);
  } else if (latched) {
    setLed(msg, LedId::MowerLifted, LedState::On);  // latched, condition cleared, awaiting reset
  } else {
    setLed(msg, LedId::MowerLifted, LedState::Off);  // no emergency
  }
}

uint8_t YFCoverUIOMProtocol::BuildEmergencyBitmask(const YFCoverUIStatus& status) {
  // The emergency service knows the coarser Stop/Lift/Collision reasons (including the panel's
  // own Get_Emergency state, which reaches it through the configured inputs), the panel wants the
  // 5 bit CoverUI layout. Both stop and both lift bits are asserted together.
  const uint16_t reasons = status.emergency_reasons;

  uint8_t mask = 0;
  if (reasons & EmergencyReason::LATCH) mask |= EmergencyBit::Latch;
  if (reasons & EmergencyReason::STOP) mask |= EmergencyBit::Stop1 | EmergencyBit::Stop2;
  if (reasons & (EmergencyReason::LIFT | EmergencyReason::LIFT_MULTIPLE))
    mask |= EmergencyBit::Lift1 | EmergencyBit::Lift2;
  return mask;
}

// ============================================================================
// CRC-16/CCITT
// ============================================================================

uint16_t YFCoverUIOMProtocol::CalcCRC(const uint8_t* buf, size_t len) {
  etl::crc16_ccitt crc;
  crc.add(buf, buf + len);
  return crc.value();
}

}  // namespace xbot::driver::ui
