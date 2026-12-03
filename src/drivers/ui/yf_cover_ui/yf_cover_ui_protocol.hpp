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

#include <etl/atomic.h>
#include <etl/delegate.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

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
 * @brief Selects what the protocols write to the log (bitmask, 0 = silent, the default).
 *
 * The bits are OR-able and set through the "debug" input config entry ("off", "all", a number or a
 * comma separated list of the names below). There is one bit per frame type, so the handshake
 * traffic can be watched while connecting a panel and switched off once the link is up.
 */
enum class Debug : uint16_t {
  None = 0,
  RawRx = 1 << 0,        ///< hex dump of the received byte stream
  RawTx = 1 << 1,        ///< hex dump of the transmitted byte stream
  Unknown = 1 << 2,      ///< frames with a valid framing but an id we do not know
  Frames = 1 << 3,       ///< every recognised frame, whatever its type
  Ping = 1 << 4,         ///< OEM: panel asks whether a mainboard is there
  LinkStep1 = 1 << 5,    ///< OEM handshake: payload-less link step
  LinkStep2 = 1 << 6,    ///< OEM handshake: second payload-less link step
  PanelConfig = 1 << 7,  ///< OEM handshake: configuration bytes
  Version = 1 << 8,      ///< OEM handshake: model/firmware string
  LostLink = 1 << 9,     ///< OEM: panel complains that the mainboard went silent
  KeyEvents = 1 << 10,   ///< OEM: key events pushed by the panel
  KeyStates = 1 << 11,   ///< OEM: key states we poll
  Leds = 1 << 12,        ///< OEM: LED frame
  Status = 1 << 13,      ///< OEM: status frame
  PanelTick = 1 << 14,   ///< OEM: panel keepalive
};

/**
 * @brief Button ids reported by the panels.
 *
 * The values are the logical button ids, not wire values: each protocol maps the positions of its
 * key frames onto them (see the OEM model descriptors). In the input config a button may also be
 * given by name ("button_id: ok"), see YFCoverUIButtonFromName().
 */
enum class YFCoverUIButton : uint8_t {
  NONE = 0,  ///< no button, used for unused frame positions
  CLK = 1,
  HOME = 2,  ///< OM panels report it, OEM panels wires this key straight to the carrier board
  PLAY = 3,  ///< like HOME
  S1 = 4,
  S2 = 5,
  LOCK = 6,
  OK = 7,
  MON = 8,  ///< volume up on the graphical panels
  TUE = 9,  ///< volume down on the graphical panels
  WED = 10,
  THU = 11,
  FRI = 12,
  SAT = 13,
  SUN = 14,
  H4 = 15,     ///< "4 h" duration key (SA panels)
  H6 = 16,     ///< "6 h" duration key
  H8 = 17,     ///< "8 h" duration key
  H10 = 18,    ///< "10 h" duration key
  SETUP = 19,  ///< pairing / WLAN key ("WiFi" on SA panels, "Setup" in our configs)
};

namespace detail {

/// One entry of the button name table (names are lower case, they double as log output).
struct ButtonName {
  const char* name;
  YFCoverUIButton button;
};

inline constexpr ButtonName BUTTON_NAMES[] = {
    {"clk", YFCoverUIButton::CLK},     {"home", YFCoverUIButton::HOME}, {"play", YFCoverUIButton::PLAY},
    {"s1", YFCoverUIButton::S1},       {"s2", YFCoverUIButton::S2},     {"lock", YFCoverUIButton::LOCK},
    {"ok", YFCoverUIButton::OK},       {"mon", YFCoverUIButton::MON},   {"tue", YFCoverUIButton::TUE},
    {"wed", YFCoverUIButton::WED},     {"thu", YFCoverUIButton::THU},   {"fri", YFCoverUIButton::FRI},
    {"sat", YFCoverUIButton::SAT},     {"sun", YFCoverUIButton::SUN},   {"h4", YFCoverUIButton::H4},
    {"h6", YFCoverUIButton::H6},       {"h8", YFCoverUIButton::H8},     {"h10", YFCoverUIButton::H10},
    {"setup", YFCoverUIButton::SETUP},
};

}  // namespace detail

/// @return canonical (lower case) name of a button id, "?" for unknown ones.
inline const char* YFCoverUIButtonToString(const YFCoverUIButton button) {
  for (const detail::ButtonName& entry : detail::BUTTON_NAMES) {
    if (entry.button == button) return entry.name;
  }
  return "?";
}

/**
 * @brief Look up a button by name (case insensitive, e.g. "ok" or "S1").
 * @param text    Name from the input config.
 * @param button  Set to the matching id when the lookup succeeds.
 * @return true if @p text names a button.
 */
inline bool YFCoverUIButtonFromName(const char* text, YFCoverUIButton& button) {
  if (text == nullptr) return false;
  const size_t len = strlen(text);
  for (const detail::ButtonName& entry : detail::BUTTON_NAMES) {
    if (strlen(entry.name) != len) continue;
    size_t i = 0;
    for (; i < len; i++) {
      char c = text[i];
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      if (c != entry.name[i]) break;
    }
    if (i == len) {
      button = entry.button;
      return true;
    }
  }
  return false;
}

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

  /**
   * @brief Wrap safe "at least @p interval_ms elapsed since @p since_ms".
   */
  static bool ElapsedMs(const uint32_t now_ms, const uint32_t since_ms, const uint32_t interval_ms) {
    return static_cast<uint32_t>(now_ms - since_ms) >= interval_ms;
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
  uint16_t version_ = 0;                               ///< panel firmware version
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_HPP
