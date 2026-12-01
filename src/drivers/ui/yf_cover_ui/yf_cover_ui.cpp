/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "yf_cover_ui.hpp"

#include <etl/delegate.h>
#include <etl/string_view.h>
#include <ulog.h>

#include <HighLevelServiceBase.hpp>
#include <cmath>
#include <globals.hpp>
#include <json_stream.hpp>
#include <services.hpp>

namespace xbot::driver::ui {

using namespace xbot::driver::input;

// ============================================================================
// Constants
// ============================================================================

// Volume keys of the graphically modified panels (MON/TUE on the calendar panels, see
// CoverUI/Firmware/CoverUI/YardForce/include/Buttons.hpp). Same ids the old low level used, so a
// single input configuration works for both protocols.
static constexpr uint8_t BUTTON_VOLUME_UP = 8;
static constexpr uint8_t BUTTON_VOLUME_DOWN = 9;
static constexpr uint8_t VOLUME_STEP = 5;  ///< Step per key press, same as the Sabo cover UI

static const ioline_t HALL_MUX_LINE = LINE_GPIO7;  ///< Hall- MUX selector GPIO

// Events signaled from the UART ISRs to the comms thread.
static constexpr eventmask_t EVT_RX_DMA_WRAP = (1U << 0);    ///< DMA receive buffer full / wrapped
static constexpr eventmask_t EVT_RX_CHAR_MATCH = (1U << 1);  ///< 0x00 COBS delimiter received

// ============================================================================
// Public
// ============================================================================

void YFCoverUI::Start(UARTDriver* uart) {
  if (thread_ != nullptr) {
    ULOG_ERROR("YFCoverUI: Start() called twice!");
    return;
  }
  if (uart == nullptr) {
    ULOG_ERROR("YFCoverUI: null UARTDriver!");
    return;
  }

  uart_ = uart;
  uart_config_.speed = 115200;  // 8N1 by default (cr1/cr2/cr3 left at 0 apart from char-match below)
  uart_config_.context = this;
  // Character-match interrupt on the COBS 0x00 frame delimiter, so the comms thread is
  // woken promptly when a complete OM packet has arrived (the OEM framing ignores it).
  uart_config_.cr2 = ('\0' << USART_CR2_ADD_Pos);
  uart_config_.cr1 |= USART_CR1_CMIE;

  // RX buffer-full (DMA wrap) callback: re-arm DMA immediately to minimise the RX gap,
  // then wake the comms thread to drain the buffer.
  uart_config_.rxend_cb = [](UARTDriver* uartp) {
    chSysLockFromISR();
    YFCoverUI* instance = reinterpret_cast<const UARTConfigEx*>(uartp->config)->context;
    chDbgAssert(instance != nullptr, "instance cannot be null!");
    uartStartReceiveI(uartp, DMA_RX_BUFFER_SIZE, const_cast<uint8_t*>(instance->dma_rx_buffer_));
    if (instance->thread_) chEvtSignalI(instance->thread_, EVT_RX_DMA_WRAP);
    chSysUnlockFromISR();
  };

  // Character-match callback: only wakes the thread; byte processing happens there.
  uart_config_.rx_cm_cb = [](UARTDriver* uartp) {
    chSysLockFromISR();
    YFCoverUI* instance = reinterpret_cast<const UARTConfigEx*>(uartp->config)->context;
    chDbgAssert(instance != nullptr, "instance cannot be null!");
    if (instance->thread_) chEvtSignalI(instance->thread_, EVT_RX_CHAR_MATCH);
    chSysUnlockFromISR();
  };

  if (uartStart(uart_, &uart_config_) != MSG_OK) {
    ULOG_ERROR("YFCoverUI: uartStart() failed!");
    uart_ = nullptr;
    return;
  }

  // Wire the protocol implementations to this driver's transport and event handlers.
  YFCoverUIProtocolBase::TxFn tx = etl::make_delegate<YFCoverUI, &YFCoverUI::SendRaw>(*this);
  YFCoverUIProtocolBase::Events events{
      .button = etl::make_delegate<YFCoverUI, &YFCoverUI::OnPanelButton>(*this),
      .emergency = etl::make_delegate<YFCoverUI, &YFCoverUI::OnPanelEmergency>(*this),
      .rain = etl::make_delegate<YFCoverUI, &YFCoverUI::OnPanelRain>(*this),
  };
  om_protocol_.Init(tx, events);

  thread_ = chThdCreateStatic(&wa_, sizeof(wa_), NORMALPRIO - 1, ThreadHelper, this);
#ifdef USE_SEGGER_SYSTEMVIEW
  thread_->name = "YFCoverUI";
#endif

  // Arm continuous DMA reception (thread_ is set first so the ISRs can signal it).
  rx_seen_len_ = 0;
  uartStartReceive(uart_, DMA_RX_BUFFER_SIZE, const_cast<uint8_t*>(dma_rx_buffer_));
}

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
    uint8_t button_id = 0;
    if (!JsonGetNumber(jsp, type, button_id)) return false;
    // Store the button_id in bits [6:0]; preserve bit 7 (BUTTON_FLAG) set by "channel":"button".
    input.yf_cover_ui.channel = static_cast<uint8_t>(YFCoverUIChannel::BUTTON_FLAG) | (button_id & 0x7F);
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
    if (strcmp(jsp->data.str.buff, "protocol") == 0) {
      input.yf_cover_ui.flags |= Input::YF_FLAG_PROTOCOL;
      return true;
    }
    ULOG_ERROR("YFCoverUI: unknown id \"%s\"", jsp->data.str.buff);
    return false;
  }
  if (strcmp(key, "value") == 0) {
    JsonExpectType(STRING);
    if (input.yf_cover_ui.flags & Input::YF_FLAG_PROTOCOL) {
      if (strcmp(jsp->data.str.buff, "auto") == 0) {
        protocol_.store(YFCoverUIProtocol::AUTO);
        return true;
      }
      if (strcmp(jsp->data.str.buff, "om") == 0) {
        protocol_.store(YFCoverUIProtocol::OM);
        return true;
      }
      if (strcmp(jsp->data.str.buff, "oem") == 0) {
        protocol_.store(YFCoverUIProtocol::OEM);
        return true;
      }
      ULOG_ERROR("YFCoverUI: unknown protocol value \"%s\"", jsp->data.str.buff);
      return false;
    } else if (input.yf_cover_ui.flags & Input::YF_FLAG_HALL_MUX) {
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
    }
    // "value" parsed before "id" — flags not set yet
    ULOG_ERROR("YFCoverUI: id not set before value");
    return false;
  }
  ULOG_ERROR("YFCoverUI: unknown attribute \"%s\"", key);
  return false;
}

bool YFCoverUI::OnStart() {
  const bool is_pre_v120 = carrier_board_info.version_major < 1 ||
                           (carrier_board_info.version_major == 1 && carrier_board_info.version_minor < 2);

  // Refuse OEM IDC on pre-1.2.0 boards that don't have the MUX hardware
  if (is_pre_v120 && hall_mux_value_ != 0) {
    ULOG_ERROR("YFCoverUI: hall_mux is set to OEM IDC but carrier board is pre v1.2.0 and don't have the MUX hardware");
    return false;
  }

  // Note: the UART and the protocol implementations run since Start(), independent of this
  // configuration. That way the panel shows battery/emergency state right after boot, even
  // without a high level.

  // Always set MUX for v1.2.0+ (even if no hall_mux was configured, default to OM-XHST/robot-adaptor plug)
  if (!is_pre_v120) {
    palSetLineMode(HALL_MUX_LINE, PAL_MODE_OUTPUT_PUSHPULL);
    palWriteLine(HALL_MUX_LINE, hall_mux_value_);
  }
  return true;
}

// ============================================================================
// Thread
// ============================================================================

void YFCoverUI::ThreadHelper(void* instance) {
  static_cast<YFCoverUI*>(instance)->ThreadFunc();
}

void YFCoverUI::UpdateProtocol() {
  YFCoverUIProtocol wanted = protocol_.load();
  if (wanted == YFCoverUIProtocol::OEM) {
    // TODO(oem): the OEM protocol implementation. Until it exists, fall back to auto detection so
    // an OM panel keeps working and anything else shows up as "not recognised".
    if (!warned_oem_not_implemented_) {
      ULOG_WARNING("YFCoverUI: OEM protocol not implemented yet, using auto detection");
      warned_oem_not_implemented_ = true;
    }
    wanted = YFCoverUIProtocol::AUTO;
  }

  // TODO(autodetect): AUTO currently probes with the OM protocol only. The OEM sniffer/parser
  // joins here and then decides between the two.
  const YFCoverUIProtocol effective = YFCoverUIProtocol::OM;
  if (protocol_impl_ != nullptr && protocol_impl_->Type() == effective) {
    return;  // unchanged
  }

  protocol_impl_ = &om_protocol_;
  protocol_impl_->Reset();
  ULOG_INFO("YFCoverUI: using the OpenMower (om) protocol");
}

void YFCoverUI::ThreadFunc() {
  // Boot presence probe: if no response arrives within PRESENCE_PROBE_MS, declare the panel
  // "not found" once and repeat that every UNIDENTIFIED_LOG_MS (a panel we cannot talk to yet).
  const systime_t probe_start = chVTGetSystemTimeX();
  uint32_t unidentified_log_ms = 0;

  while (true) {
    UpdateProtocol();

    // --- Wait for RX events; the timeout paces the protocol tick ---
    const eventmask_t evt = chEvtWaitAnyTimeout(EVT_RX_DMA_WRAP | EVT_RX_CHAR_MATCH, TIME_MS2I(LOOP_PERIOD_MS));

    // --- Drain newly received DMA bytes ---
    // EVT_RX_DMA_WRAP signals that rxend_cb fired and re-armed the DMA buffer.
    // Handle the wrap explicitly from the event rather than inferring it from NDTR: by the time
    // NDTR is read, re-arming has already reset it, so received_so_far >= rx_seen_len_ even
    // after a wrap, making the NDTR-delta inference unreliable.
    if (evt & EVT_RX_DMA_WRAP) {
      FeedRx(dma_rx_buffer_ + rx_seen_len_, DMA_RX_BUFFER_SIZE - rx_seen_len_);
      rx_seen_len_ = 0;
    }
    const uint32_t ndtr_now = uart_->dmarx->stream->NDTR;
    if (ndtr_now <= DMA_RX_BUFFER_SIZE) {
      const size_t received_so_far = DMA_RX_BUFFER_SIZE - ndtr_now;
      if (received_so_far > rx_seen_len_) {
        FeedRx(dma_rx_buffer_ + rx_seen_len_, received_so_far - rx_seen_len_);
        rx_seen_len_ = received_so_far;
      }
    }

    if (protocol_impl_ == nullptr) continue;

    // --- Let the protocol do its work (periodic frames, presence poll, timeouts) ---
    const YFCoverUIStatus status = BuildStatus();
    const uint32_t now_ms = TIME_I2MS(chVTGetSystemTimeX());
    protocol_impl_->Tick(status, now_ms);

    // --- Panel presence, logged on changes only ---
    const bool open = protocol_impl_->IsOpen();
    if (open != ui_available_.load()) {
      ui_available_.store(open);
      if (open) {
        if (!ui_present_.load()) {
          ui_present_.store(true);
          presence_determined_.store(true);
          ULOG_WARNING("yf_cover_ui connected (UI firmware v%u)", protocol_impl_->Version());
        }
      } else {
        ULOG_INFO("YFCoverUI: panel timeout, marking unavailable");
        emergency_state_.store(0);
        UpdateEmergencyInputs();
      }
    }

    // --- Nothing recognised: tell the user once, then every UNIDENTIFIED_LOG_MS ---
    if (!ui_present_.load() && chVTTimeElapsedSinceX(probe_start) >= TIME_MS2I(PRESENCE_PROBE_MS)) {
      if (!presence_determined_.load()) {
        ULOG_WARNING("yf_cover_ui not found");
        presence_determined_.store(true);
        unidentified_log_ms = now_ms;
      } else if (static_cast<uint32_t>(now_ms - unidentified_log_ms) >= UNIDENTIFIED_LOG_MS) {
        ULOG_WARNING("YFCoverUI: still no panel recognised (%lu bytes received, protocol %u)",
                     (unsigned long)rx_bytes_total_, static_cast<unsigned>(protocol_.load()));
        unidentified_log_ms = now_ms;
      }
    }
  }
}

// ============================================================================
// Transport helpers
// ============================================================================

void YFCoverUI::FeedRx(const volatile uint8_t* data, size_t len) {
  if (len == 0) return;
  rx_bytes_total_ += static_cast<uint32_t>(len);
  if (protocol_impl_ == nullptr) return;
  // Each byte is read exactly once here, so dropping the volatile qualifier for the protocol
  // parser is fine.
  protocol_impl_->OnRx(const_cast<const uint8_t*>(data), len);
}

void YFCoverUI::SendRaw(const uint8_t* data, size_t len) {
  if (uart_ == nullptr || len == 0) return;
  size_t sent = len;
  uartSendFullTimeout(uart_, &sent, const_cast<uint8_t*>(data), TIME_INFINITE);
}

YFCoverUIStatus YFCoverUI::BuildStatus() const {
  YFCoverUIStatus status{};

  const auto sanitize = [](const float value) { return std::isnan(value) ? 0.0f : value; };
  status.battery_volts = sanitize(power_service.GetBatteryVolts());
  status.adapter_volts = sanitize(power_service.GetAdapterVolts());
  status.charge_current = sanitize(power_service.GetChargeCurrent());
  // 0..1 fraction, NaN when unknown -> negative means "unknown" in the snapshot
  const float battery_pct = power_service.GetBatteryPercent();
  status.battery_pct = (std::isnan(battery_pct) || battery_pct < 0.0f) ? -1.0f : battery_pct;

  // Mode in bits 0-5, substate in bits 6-7 (see HighLevelStatus)
  status.high_level = static_cast<uint8_t>(high_level_service.GetStateId());
  // 0..1 fraction (negative = no fix / no orientation) -> keep the sign
  const float gps_quality = high_level_service.GetGpsQuality();
  status.gps_quality = std::isnan(gps_quality) ? -1.0f : gps_quality;

  status.emergency_reasons = emergency_service.GetEmergencyReasons();
  status.rain = rain_detected_.load();
  status.sound_available = robot != nullptr && robot->HasSound();
  return status;
}

// ============================================================================
// Panel events
// ============================================================================

void YFCoverUI::OnPanelButton(const uint8_t button_id, const uint8_t press_duration) {
  ULOG_DEBUG("YFCoverUI: button %u pressed (duration %u)", button_id, press_duration);

  // Volume keys of the graphical panels step the low-level master volume (the low level owns it,
  // see SoundService). They are still forwarded to the input pipeline below.
  if ((button_id == BUTTON_VOLUME_UP || button_id == BUTTON_VOLUME_DOWN) && robot != nullptr && robot->HasSound()) {
    AdjustVolume((button_id == BUTTON_VOLUME_UP) ? 1 : -1);
  }

  const bool long_press = (press_duration >= 1);

  // Inject press into any registered Input configured as a button with matching button_id.
  // Button inputs are identified by bit 7 of channel being set (BUTTON_FLAG).
  // Bits [6:0] of channel carry the configured button_id.
  for (auto& input : Inputs()) {
    if (YFCoverUIChannelIsButton(input.yf_cover_ui.channel) &&
        YFCoverUIChannelButtonId(input.yf_cover_ui.channel) == button_id) {
      input.InjectPress(long_press);
    }
  }
}

void YFCoverUI::OnPanelEmergency(const uint8_t state) {
  emergency_state_.store(state);
  UpdateEmergencyInputs();
}

void YFCoverUI::OnPanelRain(const bool raining) {
  rain_detected_.store(raining);
}

void YFCoverUI::UpdateEmergencyInputs() {
  const uint8_t state = emergency_state_.load();
  for (auto& input : Inputs()) {
    if (input.yf_cover_ui.flags & (Input::YF_FLAG_HALL_MUX | Input::YF_FLAG_PROTOCOL)) {
      continue;  // skip setup-only entries
    }
    const uint8_t ch = input.yf_cover_ui.channel;
    if (!YFCoverUIChannelIsButton(ch)) {
      // Emergency channel (bit 7 = 0) — update based on corresponding bit in state
      const bool active = (state & (1u << ch)) != 0;
      input.Update(active);
    }
  }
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
