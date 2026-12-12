/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui.cpp
 * @brief Lifecycle, comms thread, panel family detection and the status snapshot of YFCoverUI.
 *
 * Member definitions of YFCoverUI live in three translation units:
 *  - this one: Start()/OnStart(), the comms thread, which protocol family the panel speaks, and the
 *    YFCoverUIStatus snapshot the protocols render,
 *  - yf_cover_ui_link.cpp: UART transport, DMA ring, raw dump and link reporting,
 *  - yf_cover_ui_inputs.cpp: the input configuration and the mapping of panel events to Inputs.
 */

#include "yf_cover_ui.hpp"

#include <etl/delegate.h>
#include <ulog.h>

#include <HighLevelServiceBase.hpp>
#include <cmath>
#include <globals.hpp>
#include <services.hpp>

namespace xbot::driver::ui {

using namespace xbot::driver::input;

// ============================================================================
// Constants
// ============================================================================

static const ioline_t HALL_MUX_LINE = LINE_GPIO7;  ///< Hall- MUX selector GPIO

/**
 * @brief GPS quality 0..1 (negative = no fix), derived from the local GPS service.
 *
 * Same measure the high level uses: the horizontal accuracy relative to the accuracy ROS still
 * drives with (MowerLogic's max_position_accuracy, 0.2 m). We take it from our own receiver instead
 * of from the high level service because that is where ROS gets its position from anyway, and
 * because the high level value does not exist during the 30-40 s before ROS is up - the panel would
 * show the worst stage until then.
 */
static float LocalGpsQuality() {
  using GpsState = xbot::driver::gps::GpsDriver::GpsState;
  // Below this accuracy ROS considers the position usable and maps it to 100 %.
  constexpr float MAX_POSITION_ACCURACY_M = 0.2f;

  // A lost fix only shows up here: the driver keeps fix_type/rtk_type from the last solution.
  if (!gps_service.IsGpsStateValid()) return -1.0f;

  const GpsState& state = gps_service.GetGpsState();
  if (state.fix_type < GpsState::FIX_2D) return -1.0f;  // NO_FIX / DR_ONLY

  const float accuracy = static_cast<float>(state.position_h_accuracy);
  return 1.0f - fminf(1.0f, accuracy / MAX_POSITION_ACCURACY_M);
}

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
  // woken promptly when a complete OM packet has arrived. The OEM framing has no delimiter: there
  // the thread is woken by the DMA wrap or the loop timeout (see DMA_RX_BUFFER_SIZE), which is fine
  // because the OEM cycle runs at the loop period anyway.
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
  oem_protocol_.Init(tx, events);
  om_protocol_.SetDebugMask(&debug_mask_);
  oem_protocol_.SetDebugMask(&debug_mask_);
  // Both implementations listen until one receives a valid frame, see FeedRx().
  RestartDetection();

  thread_ = chThdCreateStatic(&wa_, sizeof(wa_), NORMALPRIO - 1, ThreadHelper, this);
#ifdef USE_SEGGER_SYSTEMVIEW
  thread_->name = "YFCoverUI";
#endif

  // Arm continuous DMA reception (thread_ is set first so the ISRs can signal it).
  rx_seen_len_ = 0;
  uartStartReceive(uart_, DMA_RX_BUFFER_SIZE, const_cast<uint8_t*>(dma_rx_buffer_));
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

void YFCoverUI::ThreadFunc() {
  // Registry name, so the stack watermark report shows "YFCoverUI" instead of "noname".
  chRegSetThreadName("YFCoverUI");

  // Start of the observation window for the "no panel link" report (see UpdateNoLinkReport()).
  const systime_t probe_start = chVTGetSystemTimeX();

  while (true) {
    // The RX events wake us early, the timeout paces the protocol tick.
    const eventmask_t evt = chEvtWaitAnyTimeout(EVT_RX_DMA_WRAP | EVT_RX_CHAR_MATCH, TIME_MS2I(LOOP_PERIOD_MS));

    DrainRx(evt);
    // One time base for everything below: the system tick counter. All intervals are compared with
    // Elapsed(), which converts them to ticks - an absolute millisecond clock would wrap at the
    // wrong boundary (see Elapsed()).
    const uint32_t now_ticks = static_cast<uint32_t>(chVTGetSystemTimeX());
    UpdateRawDump(now_ticks);

    if (protocol_impl_ != nullptr) {
      // Let the protocol do its work (periodic frames, presence poll, timeouts).
      protocol_impl_->Tick(BuildStatus(), now_ticks);
      UpdatePresence();
      CheckDetectionDeadline(now_ticks);
    } else {
      selected_impl_ = nullptr;
      // Some C500 builds only speak when polled. Allow more than two OEM ping intervals
      // of silence before probing. Both parsers keep listening until a panel answers.
      if (Elapsed(now_ticks, quiet_since_ticks_, YFCoverUIOMProtocol::VERSION_POLL_MS)) {
        om_protocol_.SendVersionRequest();
        quiet_since_ticks_ = now_ticks;
      }
    }

    UpdateNoLinkReport(now_ticks, probe_start);
  }
}

void YFCoverUI::ActivateProtocol(YFCoverUIProtocolBase* impl) {
  protocol_impl_ = impl;
  protocol_impl_->SetProbing(false);
  ULOG_INFO("YFCoverUI: detected a %s panel", (impl->Type() == YFCoverUIProtocol::OEM) ? "OEM" : "OpenMower");
}

void YFCoverUI::RestartDetection() {
  quiet_since_ticks_ = chVTGetSystemTimeX();
  // Drop the detected family and the state of both implementations: the next panel frame picks the
  // family again (a panel that was swapped or re-flashed is picked up without a reboot).
  if (protocol_impl_ != nullptr) {
    protocol_impl_->Reset();
    protocol_impl_ = nullptr;
  }
  om_protocol_.Reset();
  oem_protocol_.Reset();
  om_protocol_.RestartDetection();
  oem_protocol_.RestartDetection();
}

void YFCoverUI::CheckDetectionDeadline(const uint32_t now_ticks) {
  // A family that never completes its handshake gets a deadline: without it one frame from a panel
  // that then lost power would pin the detection to that family forever.
  if (protocol_impl_ == nullptr) return;
  if (protocol_impl_ != selected_impl_) {
    selected_impl_ = protocol_impl_;
    selected_ticks_ = now_ticks;
    return;
  }
  if (protocol_impl_->IsOpen()) return;
  if (!Elapsed(now_ticks, selected_ticks_, SELECT_DEADLINE_MS)) return;

  ULOG_INFO("YFCoverUI: panel did not complete the handshake within %u ms, looking again",
            (unsigned)SELECT_DEADLINE_MS);
  selected_impl_ = nullptr;
  ReleaseButtonInputs();
  RestartDetection();
}

// ============================================================================
// Status snapshot
// ============================================================================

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
  // Accuracy based quality from the local receiver (negative = no fix), plus the RTK stage it came
  // from: without an RTK fix the panel shows the bar blinking instead of the accuracy.
  status.gps_quality = LocalGpsQuality();
  status.gps_rtk = gps_service.GetGpsRtkMode();

  status.emergency_reasons = emergency_service.GetEmergencyReasons();
  status.rain = rain_detected_.load();
  status.sound_available = robot != nullptr && robot->HasSound();
  return status;
}

}  // namespace xbot::driver::ui
