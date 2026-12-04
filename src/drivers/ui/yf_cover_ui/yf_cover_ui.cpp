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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <globals.hpp>
#include <json_stream.hpp>
#include <services.hpp>
#include <ulog_rate_limit.hpp>

namespace xbot::driver::ui {

using namespace xbot::driver::input;

// ============================================================================
// Constants
// ============================================================================

// Volume keys of the graphically modified panels (MON/TUE on the calendar panels, see
// CoverUI/Firmware/CoverUI/YardForce/include/Buttons.hpp). Same ids the old low level used, so a
// single input configuration works for both protocols.
static constexpr YFCoverUIButton BUTTON_VOLUME_UP = YFCoverUIButton::MON;
static constexpr YFCoverUIButton BUTTON_VOLUME_DOWN = YFCoverUIButton::TUE;
static constexpr uint8_t VOLUME_STEP = 5;  ///< Step per key press, same as the Sabo cover UI

static const ioline_t HALL_MUX_LINE = LINE_GPIO7;  ///< Hall- MUX selector GPIO

// Events signaled from the UART ISRs to the comms thread.
static constexpr eventmask_t EVT_RX_DMA_WRAP = (1U << 0);    ///< DMA receive buffer full / wrapped
static constexpr eventmask_t EVT_RX_CHAR_MATCH = (1U << 1);  ///< 0x00 COBS delimiter received

// Debug output selection: the names accepted by the "debug" input config entry, see Debug.
struct DebugBitName {
  const char* name;
  Debug bit;
};
static constexpr DebugBitName DEBUG_BITS[] = {
    {"rawrx", Debug::RawRx},         {"rawtx", Debug::RawTx},
    {"unknown", Debug::Unknown},     {"frames", Debug::Frames},
    {"ping", Debug::Ping},           {"linkstep1", Debug::LinkStep1},
    {"linkstep2", Debug::LinkStep2}, {"panelconfig", Debug::PanelConfig},
    {"version", Debug::Version},     {"lostlink", Debug::LostLink},
    {"keyevents", Debug::KeyEvents}, {"keystates", Debug::KeyStates},
    {"leds", Debug::Leds},           {"status", Debug::Status},
    {"paneltick", Debug::PanelTick},
};
static constexpr uint16_t DEBUG_ALL = 0x7FFF;  ///< all defined bits

/** @brief Case insensitive comparison of a name against a (not terminated) config token. */
static bool DebugNameMatches(const char* token, size_t len, const char* name) {
  size_t i = 0;
  for (; i < len; i++) {
    if (name[i] == '\0') return false;
    char a = token[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (a != name[i]) return false;
  }
  return name[i] == '\0';
}

/**
 * @brief GPS quality 0..1 (negative = no fix), derived from the local GPS service.
 *
 * The high level's quality value only exists while ROS is running, so the panel would stay dark
 * during the 30-40 s before ROS comes up. This mapping gives the 4 segment GPS bar something to
 * show as soon as the receiver has a fix: 0.25 for a 2D fix, up to 0.75 for a 3D fix with many
 * satellites and 1.0 for an RTK fix.
 */
static float LocalGpsQuality() {
  using GpsState = xbot::driver::gps::GpsDriver::GpsState;
  const GpsState& state = gps_service.GetGpsState();
  // The driver keeps fix_type/rtk_type from the last solution, so a lost fix only shows up in the
  // validity flag - without it the panel would keep a full GPS bar after the fix is gone.
  if (!state.position_valid || state.fix_type < GpsState::FIX_2D) return -1.0f;  // NO_FIX / DR_ONLY
  if (state.rtk_type == GpsState::RTK_FIX) return 1.0f;
  if (state.rtk_type == GpsState::RTK_FLOAT) return 0.75f;
  if (state.fix_type == GpsState::FIX_2D) return 0.25f;

  const uint8_t satellites = (state.num_sv > 12) ? 12 : state.num_sv;
  return 0.25f + 0.5f * static_cast<float>(satellites) / 12.0f;  // 0.25 .. 0.75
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
  // The panel family is not known yet: both implementations listen (and stay quiet) until one of
  // them completes a valid frame, see FeedRx().
  RestartDetection();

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

void YFCoverUI::ReleaseButtonInputs() {
  // Release without a press/release pair of its own: Update(false) reports the release edge, the
  // input service sees a press that simply ends here. A key still held on the panel after the
  // reconnect is reported again by the next key frame.
  for (Input& input : Inputs()) {
    if (!YFCoverUIChannelIsButton(input.yf_cover_ui.channel)) continue;
    if (input.IsActive()) input.Update(false);
  }
}

void YFCoverUI::ActivateProtocol(YFCoverUIProtocolBase* impl) {
  protocol_impl_ = impl;
  protocol_impl_->SetProbing(false);
  ULOG_INFO("YFCoverUI: detected a %s panel", (impl->Type() == YFCoverUIProtocol::OEM) ? "OEM" : "OpenMower");
}

void YFCoverUI::RestartDetection() {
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

void YFCoverUI::ThreadFunc() {
  // Registry name, so the stack watermark report shows "YFCoverUI" instead of "noname".
  chRegSetThreadName("YFCoverUI");

  // Start of the observation window for the "no panel link" report (see the check further down).
  const systime_t probe_start = chVTGetSystemTimeX();

  while (true) {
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

    // --- Wrap safe millisecond clock ---
    // TIME_I2MS() of the absolute tick counter wraps after ~5 days, and not at the uint32_t
    // millisecond boundary the protocols' difference arithmetic assumes. Accumulating the tick
    // deltas (keeping the remainder) gives a clock that wraps at 2^32 ms as they expect.
    constexpr uint32_t TICKS_PER_MS = CH_CFG_ST_FREQUENCY / 1000U;
    const uint32_t ticks = static_cast<uint32_t>(chVTGetSystemTimeX());
    const uint32_t tick_delta = ticks - last_ticks_;
    last_ticks_ = ticks;
    tick_ms_acc_ += tick_delta / TICKS_PER_MS;
    tick_frac_ += tick_delta % TICKS_PER_MS;
    if (tick_frac_ >= TICKS_PER_MS) {
      tick_frac_ -= TICKS_PER_MS;
      tick_ms_acc_++;
    }
    const uint32_t now_ms = tick_ms_acc_;

    // --- Diagnostics: flush the pending RX hex dump line once per second ---
    // Outside the protocol branch: rawrx has to work while the family is still unknown.
    if (debug_mask_.load() & static_cast<uint16_t>(Debug::RawRx)) {
      if (debug_flush_ms_ == 0) debug_flush_ms_ = now_ms;
      if (static_cast<uint32_t>(now_ms - debug_flush_ms_) >= DEBUG_FLUSH_MS) {
        DebugFlush(true);
        debug_flush_ms_ = now_ms;
      }
    } else if (debug_len_ > 0) {
      debug_len_ = 0;  // switched off: drop the partial line
      debug_flush_ms_ = 0;
    }

    if (protocol_impl_ != nullptr) {
      // --- Let the protocol do its work (periodic frames, presence poll, timeouts) ---
      const YFCoverUIStatus status = BuildStatus();
      protocol_impl_->Tick(status, now_ms);

      // --- Panel presence, logged on changes only ---
      const bool open = protocol_impl_->IsOpen();
      if (open != ui_available_.load()) {
        ui_available_.store(open);
        if (open) {
          ui_present_.store(true);
          // One line per link - it carries the panel identity, so the protocols keep their own
          // frame logging behind the debug mask.
          const char* info = protocol_impl_->Info();
          if (info[0] != '\0') {
            ULOG_INFO("YFCoverUI: connected (%s)", info);
          } else {
            ULOG_INFO("YFCoverUI: connected (UI firmware v%u)", protocol_impl_->Version());
          }
        } else {
          ULOG_INFO("YFCoverUI: panel timeout, marking unavailable");
          emergency_state_.store(0);
          UpdateEmergencyInputs();
          ReleaseButtonInputs();
          // Back to detection: a panel that gets swapped or re-flashed is picked up again without
          // a reboot (the next frame decides the family).
          RestartDetection();
        }
      }

      // --- A family that never completes its handshake gets a deadline ---
      // Without it one frame from a panel that then lost power would pin the detection to that
      // family forever, and a different panel would never be picked up.
      if (protocol_impl_ != selected_impl_) {
        selected_impl_ = protocol_impl_;
        selected_ms_ = now_ms;
      } else if (!open && static_cast<uint32_t>(now_ms - selected_ms_) >= SELECT_DEADLINE_MS) {
        ULOG_INFO("YFCoverUI: panel did not complete the handshake within %u ms, looking again",
                  (unsigned)SELECT_DEADLINE_MS);
        selected_impl_ = nullptr;
        RestartDetection();
      }
    } else {
      selected_impl_ = nullptr;
    }

    // --- No panel link, but something is talking: tell the user, at most every UNIDENTIFIED_LOG_MS ---
    // Only reported while bytes actually arrive, so a machine without any panel (or with the panel
    // unplugged) stays silent instead of logging "0 bytes received" forever. The first report comes
    // after a full interval, so a panel that is simply still handshaking does not trigger it.
    if (rx_activity_ && !ui_available_.load() && chVTTimeElapsedSinceX(probe_start) >= TIME_MS2I(UNIDENTIFIED_LOG_MS) &&
        (last_no_link_log_ms_ == 0 || static_cast<uint32_t>(now_ms - last_no_link_log_ms_) >= UNIDENTIFIED_LOG_MS)) {
      rx_activity_ = false;
      last_no_link_log_ms_ = now_ms;
      if (protocol_impl_ == nullptr) {
        ULOG_WARNING("YFCoverUI: no panel link (%lu bytes received, family not recognised)",
                     (unsigned long)rx_bytes_total_);
      } else {
        const char* type = (protocol_impl_->Type() == YFCoverUIProtocol::OEM) ? "OEM" : "OM";
        ULOG_WARNING("YFCoverUI: %s panel talking but no link (%lu bytes received)", type,
                     (unsigned long)rx_bytes_total_);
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
  rx_activity_ = true;  // there is something on the wire (see the "no panel link" report)
  // Each byte is read exactly once here, so dropping the volatile qualifier for the protocol
  // parser is fine.
  const uint8_t* bytes = const_cast<const uint8_t*>(data);

  if (debug_mask_.load() & static_cast<uint16_t>(Debug::RawRx)) DebugAppend(bytes, len);

  if (protocol_impl_ != nullptr) {
    protocol_impl_->OnRx(bytes, len);
    return;
  }

  // Panel family not known yet: hand the bytes to both implementations and take the one that
  // completes a valid frame first. The OM framing (COBS + CRC16) is the stronger signature, so it
  // is tried first; the OEM framing (55 AA + 8 bit sum) follows.
  om_protocol_.OnRx(bytes, len);
  if (om_protocol_.HasSeenFrame()) {
    ActivateProtocol(&om_protocol_);
    return;
  }
  oem_protocol_.OnRx(bytes, len);
  if (oem_protocol_.HasSeenFrame()) ActivateProtocol(&oem_protocol_);
}

void YFCoverUI::DebugAppend(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (debug_len_ >= DEBUG_LINE_BYTES) DebugFlush(true);
    debug_buf_[debug_len_++] = data[i];
  }
}

void YFCoverUI::DebugFlush(const bool force) {
  if (debug_len_ == 0) return;
  if (!force && debug_len_ < DEBUG_LINE_BYTES) return;  // keep collecting

  char line[DEBUG_LINE_BYTES * 3 + 1];
  size_t pos = 0;
  for (size_t i = 0; i < debug_len_ && (pos + 3U) < sizeof(line); i++) {
    pos += static_cast<size_t>(snprintf(&line[pos], sizeof(line) - pos, "%02X ", debug_buf_[i]));
  }
  line[pos] = '\0';
  ULOG_INFO("YFCoverUI RX (%lu): %s", (unsigned long)rx_bytes_total_, line);
  debug_len_ = 0;
}

bool YFCoverUI::ParseDebugMask(const char* text, uint16_t& mask) {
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

void YFCoverUI::SendRaw(const uint8_t* data, size_t len) {
  if (uart_ == nullptr || len == 0) return;
  size_t sent = len;
  // Bounded on purpose: an infinite timeout would wedge the comms thread (and with it the RX drain
  // and the panel watchdog) if the UART TX ever stalls. 20 ms is far more than the ~3.5 ms a 40 byte
  // frame needs at 115200 baud.
  uartSendFullTimeout(uart_, &sent, const_cast<uint8_t*>(data), TIME_MS2I(20));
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
  // 0..1 fraction (negative = no fix) from the local GPS receiver, so the bar also works before
  // ROS (and its high level service) is up.
  status.gps_quality = LocalGpsQuality();

  status.emergency_reasons = emergency_service.GetEmergencyReasons();
  status.rain = rain_detected_.load();
  status.sound_available = robot != nullptr && robot->HasSound();
  return status;
}

// ============================================================================
// Panel events
// ============================================================================

void YFCoverUI::OnPanelButton(const uint8_t button_id, const bool pressed, const uint8_t press_duration) {
  const auto button = static_cast<YFCoverUIButton>(button_id);
  ULOG_DEBUG("YFCoverUI: button %s %s (duration %u)", YFCoverUIButtonToString(button), pressed ? "pressed" : "released",
             press_duration);

  // Volume keys of the graphical panels step the low-level master volume on the press edge (the low
  // level owns it, see SoundService). They are still forwarded to the input pipeline below.
  if (pressed && (button == BUTTON_VOLUME_UP || button == BUTTON_VOLUME_DOWN) && robot != nullptr &&
      robot->HasSound()) {
    AdjustVolume((button == BUTTON_VOLUME_UP) ? 1 : -1);
  }

  // Panels that report levels (OEM) let the input service measure the press duration itself. Panels
  // that report a press together with its hold count (OM) only send one event, so the press edge is
  // pre-dated - otherwise a long press would look like an instant tap.
  const uint32_t predate = pressed ? input_service.GetPressDelay(press_duration >= 1) : 0;

  // Inject the level into any registered Input configured as a button with matching button_id.
  // Button inputs are identified by bit 7 of channel being set (BUTTON_FLAG).
  // Bits [6:0] of channel carry the configured button_id.
  for (auto& input : Inputs()) {
    if (YFCoverUIChannelIsButton(input.yf_cover_ui.channel) &&
        YFCoverUIChannelButtonId(input.yf_cover_ui.channel) == button_id) {
      input.Update(pressed, predate);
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
    if (input.yf_cover_ui.flags & (Input::YF_FLAG_HALL_MUX | Input::YF_FLAG_DEBUG)) {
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
