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

#include <ch.h>
#include <etl/atomic.h>
#include <etl/delegate.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "yf_cover_ui_types.hpp"

namespace xbot::driver::ui {

// ---- Protocol selection (input config key "protocol") ----

/**
 * @brief Which panel family an implementation speaks.
 *
 * There is no protocol configuration: both implementations listen all the time and the family is
 * detected from the panel's own traffic (see YFCoverUIProtocolBase::HasSeenFrame()). The enum is
 * only used to tell the implementations apart in logs and comparisons.
 */
enum class YFCoverUIProtocol : uint8_t {
  OM = 0,   ///< OpenMower COBS based protocol (modded panels with OM firmware)
  OEM = 1,  ///< YardForce OEM protocol (stock panels)
};

/**
 * @brief Wrap safe "at least @p interval_ms elapsed since @p since_ticks".
 *
 * Both times are system ticks (chVTGetSystemTimeX()), so the unsigned difference wraps exactly like
 * chTimeDiffX() does - an absolute millisecond clock would not, because TIME_I2MS() of the tick
 * counter wraps at 2^32 / CH_CFG_ST_FREQUENCY ms instead of at 2^32.
 *
 * Free function because the driver's own bookkeeping (detection deadline, log rate limits) needs it
 * just as the protocol implementations do.
 */
inline bool Elapsed(const uint32_t now_ticks, const uint32_t since_ticks, const uint32_t interval_ms) {
  return (now_ticks - since_ticks) >= TIME_MS2I(interval_ms);
}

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
   * @param now     System tick counter (chVTGetSystemTimeX()); wrapping is handled by the unsigned
   *                difference arithmetic of Elapsed().
   */
  virtual void Tick(const YFCoverUIStatus& status, uint32_t now) = 0;

  /** @return true while the panel answers (protocol handshake or presence check is fine). */
  bool IsOpen() const {
    return open_;
  }

  /**
   * @return human readable panel identity, "" while unknown.
   *
   * One identity for both families, so the driver has a single "connected" message: the OEM panels
   * report their model string during the handshake ("RM EC4_V1.00_2020(210629)"), the OM panel
   * reports a numeric firmware version which its implementation formats as "OM 2.06" (the panel
   * encodes major*100 + minor, FIRMWARE_VERSION 206 = 2.06).
   */
  const char* Info() const {
    return info_;
  }

  /**
   * @brief Point the implementation at the debug mask owned by the driver.
   *
   * The driver parses the "debug" input config entry into that mask and both implementations read
   * it from there, so switching an output on or off needs no restart.
   */
  void SetDebugMask(const etl::atomic<uint16_t>* mask) {
    debug_mask_ = mask;
  }

  /**
   * @brief Tell the implementation that the panel family is not known yet.
   *
   * While probing, the driver feeds every received byte to both implementations, so each of them
   * sees a lot of garbage from the other family. Bit errors are reported once the family is known,
   * not while probing.
   */
  void SetProbing(const bool probing) {
    probing_ = probing;
  }

  /**
   * @return true once a complete frame of this protocol has been received.
   *
   * This is how the driver tells the panel families apart: a panel that talks with a valid
   * framing of one protocol is that protocol's panel (both families send on their own).
   */
  [[nodiscard]] bool HasSeenFrame() const {
    return frames_seen_ != 0;
  }

  /**
   * @brief Forget the detection state, so the panel family is looked for again.
   *
   * Used at start and whenever the panel support gets switched off, so a later re-enable detects
   * from scratch.
   */
  void RestartDetection() {
    frames_seen_ = 0;
    probing_ = true;
  }

 protected:
  /** @brief Mark that a complete, checksum-verified frame of this protocol has been received. */
  void MarkFrameSeen() {
    frames_seen_ = 1;
  }
  /** @return true while the driver is looking for the panel family (see SetProbing()). */
  [[nodiscard]] bool IsProbing() const {
    return probing_;
  }

  /** @return true if any of the given Debug bits is selected (see SetDebugMask()). */
  [[nodiscard]] bool DebugEnabled(const uint16_t bits) const {
    return (debug_mask_ != nullptr) && ((debug_mask_->load() & bits) != 0);
  }

  /** @return true if any of the given Debug bits is selected. */
  [[nodiscard]] bool DebugEnabled(const Debug bit) const {
    return DebugEnabled(static_cast<uint16_t>(bit));
  }

  /** @brief Hand bytes to the driver's UART sink. */
  void Send(const void* data, size_t len) const {
    if (tx_) tx_(static_cast<const uint8_t*>(data), len);
  }

  TxFn tx_{};
  Events events_{};
  const etl::atomic<uint16_t>* debug_mask_ = nullptr;  ///< owned by the driver (see SetDebugMask)
  bool probing_ = false;                               ///< see SetProbing()
  uint8_t frames_seen_ = 0;                            ///< see HasSeenFrame()
  bool open_ = false;                                  ///< panel answers
  char info_[32]{};                                    ///< panel identity, filled by the implementation (see Info())
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_HPP
