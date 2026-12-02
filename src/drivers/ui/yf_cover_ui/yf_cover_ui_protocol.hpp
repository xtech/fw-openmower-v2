/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol.hpp
 * @brief Protocol independent interface of the YardForce CoverUI driver (yf_cover_ui).
 *
 * All panels below hang on the same UART (UART7, 115200 8N1) and differ in firmware and protocol:
 *
 * | Panel                              | Firmware                | Protocol |
 * |------------------------------------|-------------------------|----------|
 * | Custom C500 (clone)                | OpenMower               | OM       |
 * | OEM CoverUI, modified              | OpenMower (mod)         | OM       |
 * | OEM CoverUI, stock                 | YardForce OEM           | OEM      |
 *
 * History: the COBS based OM protocol was defined for the custom C500 panel that was built for the
 * first OpenMower hardware - a clone of the original C500 panel with its own firmware.
 * Since YardForce carrier board v1.2.0 the board carries an OEM compatible 16 pin IDC plug,
 * so the stock (unmodified) OEM panels should work as well - that is what the OEM protocol
 * is for. Hence the "OM" / "OEM" protocol naming.
 *
 * Everything protocol specific (framing, message layout, LED/button mapping, timing) lives in a
 * YFCoverUIProtocolBase implementation (yf_cover_ui_protocol_om.hpp, ..._oem.hpp).
 * The driver itself only owns the transport (UART/DMA, comms thread),
 * the input configuration and the mapping to the InputService.
 */

#ifndef YF_COVER_UI_PROTOCOL_HPP
#define YF_COVER_UI_PROTOCOL_HPP

#include <etl/delegate.h>

#include <cstddef>
#include <cstdint>

namespace xbot::driver::ui {

// ---- Protocol selection (input config key "protocol") ----

enum class YFCoverUIProtocol : uint8_t {
  AUTO = 0,  ///< Detect the panel's protocol (default)
  OM = 1,    ///< OpenMower COBS based protocol (stock/modded panels with OM firmware)
  OEM = 2,   ///< YardForce OEM protocol (not implemented yet)
};

/**
 * @brief Protocol independent snapshot of everything the panels display.
 *
 * Built by the driver once per comms loop iteration.
 */
struct YFCoverUIStatus {
  float battery_volts = 0;         ///< Battery voltage [V]
  float adapter_volts = 0;         ///< Adapter / charge voltage [V]
  float charge_current = 0;        ///< Charge current [A]
  float battery_pct = -1.0f;       ///< State of charge 0..1, negative = unknown
  uint8_t high_level = 0;          ///< HighLevelStatus: mode in bits 0–5, substate in bits 6–7
  float gps_quality = -1.0f;       ///< GPS quality 0..1, negative = no fix
  uint16_t emergency_reasons = 0;  ///< EmergencyReason bitmask (see EmergencyServiceBase.hpp)
  bool rain = false;               ///< Rain detected by the panel's sensor
  bool sound_available = false;    ///< Board has a sound chip
};

/**
 * @brief One CoverUI protocol implementation.
 *
 * The driver owns the instance and calls, all on the comms thread:
 *  - OnRx() with freshly received UART bytes,
 *  - Tick() once per loop iteration with the current YFCoverUIStatus and a millisecond clock.
 * Events (buttons, emergency, rain) are reported back through the delegates in Events, outbound
 * bytes are handed to the driver through the TxFn given in Init().
 */
class YFCoverUIProtocolBase {
 public:
  /** @brief Sink for bytes that have to go out on the panel UART. */
  using TxFn = etl::delegate<void(const uint8_t* data, size_t len)>;

  /** @brief Panel events, handled by the driver (input injection). */
  struct Events {
    /**
     * @brief A panel button changed its level.
     *
     * @param button_id       logical button id of the panel
     * @param pressed         true on a press edge, false on a release
     * @param press_duration  hold count as reported by the panel, 0 for panels that only report
     *                        levels (OEM). It is used to pre-date the press edge so that the input
     *                        service classifies a long press correctly.
     */
    etl::delegate<void(uint8_t button_id, bool pressed, uint8_t press_duration)> button;
    etl::delegate<void(uint8_t emergency_state)> emergency;
    etl::delegate<void(bool raining)> rain;
  };

  virtual ~YFCoverUIProtocolBase() = default;

  /** @brief Wire the implementation to its transport and event sinks (once, from Start()). */
  void Init(const TxFn& tx, const Events& events) {
    tx_ = tx;
    events_ = events;
  }

  /** @return the protocol this implementation speaks. */
  virtual YFCoverUIProtocol Type() const = 0;

  /** @brief Drop all runtime state, called before the implementation is (re)used. */
  virtual void Reset() = 0;

  /**
   * @brief Feed raw bytes received from the panel.
   * @param data  Received bytes (framing/reassembly is up to the implementation).
   * @param len   Number of bytes.
   */
  virtual void OnRx(const uint8_t* data, size_t len) = 0;

  /**
   * @brief Cyclic work of the protocol: periodic frames, presence polling, timeouts.
   * @param status  Current mower state snapshot.
   * @param now_ms  Millisecond clock (wrapping is handled by the difference arithmetic).
   */
  virtual void Tick(const YFCoverUIStatus& status, uint32_t now_ms) = 0;

  /** @return true while the panel answers (protocol handshake or presence check is fine). */
  bool IsOpen() const {
    return open_;
  }

  /** @return panel firmware version, 0 while unknown. */
  uint16_t Version() const {
    return version_;
  }

  /**
   * @return human readable panel identity, or "" while unknown.
   *
   * The OM protocol only knows a version number, the OEM panels report a model/version string
   * during the handshake ("RM EC4_V1.00_2020(200930)"), which identifies the panel type.
   */
  virtual const char* Info() const {
    return "";
  }

 protected:
  /**
   * @brief Wrap safe "at least @p interval_ms elapsed since @p since_ms".
   */
  static bool ElapsedMs(const uint32_t now_ms, const uint32_t since_ms, const uint32_t interval_ms) {
    return static_cast<uint32_t>(now_ms - since_ms) >= interval_ms;
  }

  /** @brief Hand bytes to the driver's UART sink. */
  void Send(const void* data, size_t len) const {
    if (tx_) tx_(static_cast<const uint8_t*>(data), len);
  }

  TxFn tx_{};
  Events events_{};
  bool open_ = false;     ///< panel answers
  uint16_t version_ = 0;  ///< panel firmware version
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_HPP
