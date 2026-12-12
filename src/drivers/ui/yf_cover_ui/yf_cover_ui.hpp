/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui.hpp
 * @brief Driver for the YardForce Cover UI (yf_cover_ui) panel on a YardForce mower.
 *
 * The panel hangs on UART7 (115200 8N1). The first valid frame identifies the panel family.
 * After five seconds of silence the driver requests the version from passive OM panels.
 *  - OM:  OpenMower COBS/CRC-16 protocol - stock C500 panels re-flashed with the OM firmware and
 *         the graphically modified panels (see yf_cover_ui_protocol_om.hpp)
 *  - OEM: the original YardForce mainboard protocol (see yf_cover_ui_protocol_oem.hpp)
 * After a link loss the detection runs again, so a swapped panel is picked up without a reboot.
 *
 * This driver owns the transport (UART + DMA reception + comms thread), the input configuration
 * and the mapping into the InputService. Everything protocol specific (framing, messages, LED and
 * button mapping, timing) lives in a YFCoverUIProtocolBase implementation; the driver hands those
 * a YFCoverUIStatus snapshot instead of letting them poke the services.
 *
 * The UART is started in Start() and the protocol runs from boot on, so the panel shows battery,
 * charging, GPS and emergency state even without any high level (ROS) configuration.
 */

#ifndef YF_COVER_UI_HPP
#define YF_COVER_UI_HPP

#include <etl/atomic.h>
#include <hal.h>
#include <lwjson/lwjson.h>

#include <drivers/input/input_driver.hpp>

#include "yf_cover_ui_protocol.hpp"
#include "yf_cover_ui_protocol_oem.hpp"
#include "yf_cover_ui_protocol_om.hpp"

namespace xbot::driver::ui {

using namespace xbot::driver::input;

/**
 * @brief Channel encoding for YF Cover UI inputs, stored in Input::yf_cover_ui.channel.
 *
 * Bit layout:
 *   bit 7 = 0 → emergency channel; bits [4:0] = EmergencyBit bit position (0–4)
 *   bit 7 = 1 → button channel;    bits [6:0] = button_id from the panel's button event
 *
 * Emergency channels are updated from the EmergencyBit bitmask the panel reports.
 * Button channels are triggered when a button event with a matching button_id arrives.
 *
 * Use BUTTON_FLAG (0x80) OR'd with the button_id to form a button channel value.
 * Use YFCoverUIChannelIsButton() and YFCoverUIChannelButtonId() helpers to test and extract.
 */
enum class YFCoverUIChannel : uint8_t {
  // Emergency channels — map to EmergencyBit bits (bit 7 = 0)
  LATCH = 0,  ///< Emergency latch (bit 0 of EmergencyBit)
  STOP1 = 1,  ///< Stop button 1  (bit 1 of EmergencyBit)
  STOP2 = 2,  ///< Stop button 2  (bit 2 of EmergencyBit)
  LIFT = 3,   ///< Lift sensor 1  (bit 3 of EmergencyBit)
  LIFTX = 4,  ///< Lift sensor 2  (bit 4 of EmergencyBit)
  // Button channels — bit 7 set, lower 7 bits carry the button_id
  BUTTON_FLAG = 0x80,  ///< OR with button_id to encode a button channel
};

/** @return true if the encoded channel byte represents a button (not an emergency). */
constexpr bool YFCoverUIChannelIsButton(uint8_t ch) {
  return (ch & 0x80) != 0;
}
/** @return the button_id stored in an encoded button channel byte. */
constexpr uint8_t YFCoverUIChannelButtonId(uint8_t ch) {
  return ch & 0x7F;
}

class YFCoverUI : public InputDriver {
 public:
  /**
   * @brief Start the driver on the given UART port.
   *
   * Configures the UART at 115200 baud (with a character-match interrupt on the COBS 0x00
   * delimiter), arms continuous DMA reception, and spawns the communication thread. Using the
   * UART driver (rather than the Serial driver) keeps the firmware peripheral-agnostic.
   * Must be called from InitPlatform() before the scheduler starts.
   *
   * @param uart  Pointer to the ChibiOS UARTDriver (e.g. &UARTD7).
   */
  void Start(UARTDriver* uart);

  /** @return true if the CoverUI panel is connected and responding. */
  bool IsAvailable() const {
    return ui_available_.load();
  }

  /** @return true if the panel has ever responded since boot (latched; survives timeouts). */
  bool IsPresent() const {
    return ui_present_.load();
  }

  /** @return true if rain is currently detected by the CoverUI rain sensor. */
  bool IsRainDetected() const {
    return rain_detected_.load();
  }

  // ---- InputDriver interface ----

  /**
   * @brief Parse input configuration from the JSON sent by open_mower_ros.
   *
   * Recognised per input:
   *  - "channel": "latch"|"stop1"|"stop2"|"lift"|"liftx"
   *               → emergency channel; stores bit position (0–4) in channel byte.
   *  - "channel": "button" → button channel; sets bit 7 in channel byte. Needs "button_id".
   *  - "button_id": <uint> or <string> → the button the panel reports, either as id (0–127) or as
   *               name from YFCoverUIButton ("clk", "s1", "s2", "lock", "ok", "mon" ... "sun"),
   *               case insensitive. Numeric OM IDs match the IDs sent by the panel.
   *
   * Driver wide settings come as "id"/"value" pairs:
   *  - "id":"protocol" is accepted for compatibility and has no effect on detection.
   *  - "id":"hall_mux", "value":"om"|"oem_idc" → hall sensor source on carrier boards with
   *                                              the OEM IDC plug (v1.2.0+).
   *  - "id":"debug", "value":<Debug mask>      → protocol debug output, see Debug in
   *                                              yf_cover_ui_protocol.hpp ("off" by default).
   */
  bool OnInputConfigValue(lwjson_stream_parser_t* jsp, const char* key, lwjson_stream_type_t type,
                          Input& input) override;
  bool OnStart() override;
  void OnStop() override;

 private:
  uint8_t hall_mux_value_ = 0;  ///< 0=OM-XHST's or robot-adaptor plug, 1=OEM IDC
  // Extend the UART config with a back-pointer to this instance so the (static) UART
  // ISR callbacks can recover the owning driver from uartp->config.
  struct UARTConfigEx : UARTConfig {
    YFCoverUI* context;
  };
  UARTDriver* uart_ = nullptr;
  UARTConfigEx uart_config_{};

  etl::atomic<bool> ui_available_{false};  ///< true while the panel is currently responding
  etl::atomic<bool> ui_present_{false};    ///< latched: true once the panel has responded at least once
  // The UART keeps running while InputService rebuilds its bindings. Only traverse Inputs()
  // between OnStart and OnStop. Emergency levels remain valid until the panel disconnects.
  MUTEX_DECL(inputs_mutex_);
  bool inputs_enabled_ = false;
  uint8_t emergency_state_ = 0;  ///< Last emergency bitmask reported by the panel
  bool emergency_received_ = false;
  etl::atomic<bool> rain_detected_{false};
  // Comms loop period. The protocols do their timing on top of this; a faster loop stays a one-line change here.
  static constexpr uint32_t LOOP_PERIOD_MS = 100;
  // Events signaled from the UART ISRs to the comms thread (see Start() and yf_cover_ui_link.cpp).
  static constexpr eventmask_t EVT_RX_DMA_WRAP = (1U << 0);    ///< DMA receive buffer full / wrapped
  static constexpr eventmask_t EVT_RX_CHAR_MATCH = (1U << 1);  ///< 0x00 COBS delimiter received
  static constexpr uint32_t UNIDENTIFIED_LOG_MS = 10000;       ///< Interval of the "no panel link" log
  /// A detected family has to complete its handshake within this, else detection starts over.
  static constexpr uint32_t SELECT_DEADLINE_MS = 5000;
  uint32_t selected_ticks_ = 0;     ///< when it was detected
  uint32_t quiet_since_ticks_ = 0;  ///< last RX activity or version probe during discovery
  // Continuous DMA receive buffer. The UART driver (unlike the Serial driver) does not queue
  // incoming bytes, so we receive into a circular DMA buffer and process NDTR deltas on the comms
  // thread. It has to hold everything that arrives while the thread is busy: the OM messages are at
  // most sizeof(msg_event_rain) bytes, but the OEM protocol answers our frames back to back with
  // frames of up to 31 bytes (the version frame), and the thread can be busy for a whole loop
  // period. One OM message is therefore not enough - the buffer holds several OEM frames.
  static constexpr size_t RX_MAX_PKT_DECODED = sizeof(msg_event_rain);
  static constexpr size_t RX_MAX_PKT_CODED = RX_MAX_PKT_DECODED + (RX_MAX_PKT_DECODED / 254) + 1;  // COBS worst case
  static constexpr size_t DMA_RX_BUFFER_SIZE = 4 * (OEM_LONGEST_FRAME + 1);  // covers both families
  volatile uint8_t dma_rx_buffer_[DMA_RX_BUFFER_SIZE]{};
  size_t rx_seen_len_ = 0;               ///< how many bytes of dma_rx_buffer_ the thread has already consumed
  uint32_t rx_bytes_total_ = 0;          ///< received byte counter, for the "no panel recognised" log
  bool rx_activity_ = false;             ///< something arrived since the last "no panel link" log
  uint32_t last_no_link_log_ticks_ = 0;  ///< when that message was logged last (0 = never)

  // ---- Diagnostics ----
  // Debug output is selected per frame type through the "debug" input config entry (see Debug in
  // yf_cover_ui_protocol.hpp); the mask is 0 by default, so nothing is logged.
  etl::atomic<uint16_t> debug_mask_{0};
  static constexpr size_t DEBUG_LINE_BYTES = 32;  ///< bytes per log line
  static constexpr uint32_t DEBUG_FLUSH_MS = 1000;
  uint8_t debug_buf_[DEBUG_LINE_BYTES]{};
  size_t debug_len_ = 0;
  uint32_t debug_flush_ticks_ = 0;  ///< 0 = dump not active

  // Protocol implementations, statically instantiated (no heap) and wired up in Start().
  YFCoverUIOMProtocol om_protocol_{};
  YFCoverUIOEMProtocol oem_protocol_{};
  YFCoverUIProtocolBase* protocol_impl_ = nullptr;  ///< active implementation (comms thread only)

  // Thread
  THD_WORKING_AREA(wa_, 2048);
  thread_t* thread_ = nullptr;

  static void ThreadHelper(void* instance);
  void ThreadFunc();

  // ---- Comms loop, one step per iteration (see ThreadFunc) ----
  /** @brief Read the DMA ring and hand the new bytes to the active protocol (or the detection). */
  void DrainRx(eventmask_t evt);
  /** @brief Flush the pending raw RX hex dump line once per second. */
  void UpdateRawDump(uint32_t now_ticks);
  /** @brief Log link changes and restart the detection when the panel is gone. */
  void UpdatePresence();
  /** @brief Drop a detected family that never completes its handshake. */
  void CheckDetectionDeadline(uint32_t now_ticks);
  /** @brief Report "something is talking but no link" (rate limited). */
  void UpdateNoLinkReport(uint32_t now_ticks, systime_t probe_start);

  /** @brief Make @p impl the active protocol implementation after a successful detection. */
  void ActivateProtocol(YFCoverUIProtocolBase* impl);
  /** @brief Forget the detected family and the implementation state (after a link loss). */
  void RestartDetection();

  /** @brief Build the protocol independent state snapshot (reads the services). */
  YFCoverUIStatus BuildStatus() const;
  /** @brief Pass freshly received bytes to the active protocol implementation. */
  void FeedRx(const volatile uint8_t* data, size_t len);
  /** @return true if the UART transmitted the entire frame before the timeout. */
  bool SendRaw(const uint8_t* data, size_t len);

  // ---- Diagnostics ----
  /**
   * @brief Append received bytes to the log dump line (only with Debug::RawRx selected).
   *
   * Flushed when the line is full (see DebugFlush()) so the remote log stays readable.
   */
  void DebugAppend(const uint8_t* data, size_t len);
  /** @brief Log the pending dump line; @p force also flushes a partially filled one. */
  void DebugFlush(bool force);

  // ---- Protocol events ----
  void OnPanelButton(uint8_t button_id, PanelButtonEvent event);
  void OnPanelEmergency(uint8_t state);
  void OnPanelRain(bool raining);

  /** @brief Step the master volume, used by the graphical panels' volume keys. */
  static void AdjustVolume(int8_t direction);

  /** @brief Update all emergency Input objects from the current emergency_state_. */
  void UpdateEmergencyInputs();

  /// Discard panel levels on both a failed handshake and an established link loss.
  void ClearPanelInputs();
  /// Cancel active bindings under inputs_mutex_ without generating release gestures.
  void CancelInputBindings();
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_HPP
