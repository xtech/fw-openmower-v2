/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_om.hpp
 * @brief OpenMower (OM) protocol definitions for the YardForce CoverUI panels.
 *
 * COBS framed packets with a CRC-16/CCITT over the decoded message. Spoken by the custom C500
 * panel built for OpenMower hardware v1 and by OEM panels re-flashed with the OpenMower CoverUI
 * firmware; the graphically modified ones additionally subscribe to the SetLLStatus / SetHLState
 * topics (panel overview and history: yf_cover_ui_protocol.hpp).
 *
 * Ported from OpenMower/Firmware/LowLevel/src/ui_board.h (original by Elmar Elflein).
 */

#ifndef YF_COVER_UI_PROTOCOL_OM_HPP
#define YF_COVER_UI_PROTOCOL_OM_HPP

#include <cmath>
#include <cstdint>

#include "yf_cover_ui_led_state.hpp"
#include "yf_cover_ui_protocol.hpp"

namespace xbot::driver::ui {

// ---- Frame (message) types ----
// One frame per COBS packet. The base set is shared with every panel, the two extended types are
// only used by the graphically modified ones.

enum class YFCoverUIFrame : uint8_t {
  // Base protocol
  GetVersion = 0xB0,    ///< Version exchange / UI presence check (bidirectional)
  SetBuzzer = 0xB1,     ///< Firmware -> UI: control buzzer pattern
  SetLeds = 0xB2,       ///< Firmware -> UI: update the 18 LED states
  GetButton = 0xB3,     ///< UI -> Firmware: button press event
  GetEmergency = 0xB4,  ///< UI -> Firmware: emergency button / sensor states
  GetRain = 0xB5,       ///< UI -> Firmware: rain sensor reading
  GetSubscribe = 0xB6,  ///< UI -> Firmware: subscribe to periodic data topics
  // Extended topics of the graphically modified panels (display firmware: CoverUI/Firmware/CoverUI,
  // YardForce/include/datatypes.h). Only sent while the panel is subscribed to the topic.
  SetLLStatus = 0x01,  ///< Firmware -> UI: low-level status (topic "set_ll_status")
  SetHLState = 0x43,   ///< Firmware -> UI: high-level state (topic "set_hl_state")
};

// ---- LED identifiers (18 LEDs, the number is the index in the protocol's leds bitmask) ----

enum class LedId : uint8_t {
  Charging = 0,     ///< Charging status indicator
  BatteryLow = 1,   ///< Low battery warning
  PoorGps = 2,      ///< Poor GPS quality indicator
  MowerLifted = 3,  ///< Mower lifted / emergency indicator
  BatteryBar1 = 4,  ///< Battery bar segment 1 = bottom (protocol "LED5")
  BatteryBar2 = 5,
  BatteryBar3 = 6,
  BatteryBar4 = 7,
  BatteryBar5 = 8,
  BatteryBar6 = 9,
  BatteryBar7 = 10,  ///< Battery bar segment 7 = top (protocol "LED11")
  Lock = 11,         ///< Lock indicator
  S2 = 12,           ///< Mode indicator S2
  S1 = 13,           ///< Mode indicator S1
  GpsBar1 = 14,      ///< GPS bar segment 1 = bottom (protocol "LED15")
  GpsBar2 = 15,
  GpsBar3 = 16,
  GpsBar4 = 17,  ///< GPS bar segment 4 = top (protocol "LED18")
};

// ---- LED states (3 bits per LED, packed into the 64 bit leds field) ----

enum class LedState : uint8_t {
  Off = 0b000,
  // 0b001..0b100 reserved
  BlinkSlow = 0b101,
  BlinkFast = 0b110,
  On = 0b111,
};

// ---- Bit masks ----

// Unscoped enums in a namespace, the same form the IDL generator produces.

/** @brief msg_event_emergency.state / msg_set_ll_status.emergency_bitmask */
namespace EmergencyBit {
enum Value : uint8_t {
  Latch = 1 << 0,  ///< Latched emergency
  Stop1 = 1 << 1,  ///< Stop button 1
  Stop2 = 1 << 2,  ///< Stop button 2
  Lift1 = 1 << 3,  ///< Lift sensor / wheel lifted
  Lift2 = 1 << 4,  ///< Lift sensor 2 / extended lift detection
};
}  // namespace EmergencyBit

/** @brief msg_event_subscribe.topic_bitmask */
namespace Topic {
enum Value : uint8_t {
  Leds = 1 << 0,      ///< Subscribe to LED update messages
  LLStatus = 1 << 1,  ///< Subscribe to low-level status messages
  HLState = 1 << 2,   ///< Subscribe to high-level state messages
};
}  // namespace Topic

/** @brief msg_set_ll_status.status_bitmask */
namespace LLStatusBit {
enum Value : uint8_t {
  Initialized = 1 << 0,  ///< Firmware setup finished, other bits are meaningful
  RaspiPower = 1 << 1,   ///< High level (Raspberry) is running
  Charging = 1 << 2,     ///< Charging active
  Free = 1 << 3,         ///< Reserved (ESC shutdown on the old low level)
  Rain = 1 << 4,         ///< Rain detected
  SoundAvail = 1 << 5,   ///< Board has a sound chip
  SoundBusy = 1 << 6,    ///< Sound is currently playing
  UiAvail = 1 << 7,      ///< Cover UI panel is responding
};
}  // namespace LLStatusBit

// ---- Message structures (packed, CRC-16 over all bytes except the crc field itself) ----

#pragma pack(push, 1)

struct msg_get_version {
  uint8_t type;      ///< YFCoverUIFrame::GetVersion
  uint8_t reserved;  ///< Padding
  uint16_t version;  ///< Firmware version
  uint16_t crc;      ///< CRC-16/CCITT
};

struct msg_set_buzzer {
  uint8_t type;      ///< YFCoverUIFrame::SetBuzzer
  uint8_t repeat;    ///< Repeat count
  uint8_t on_time;   ///< Signal on time (units defined by UI firmware)
  uint8_t off_time;  ///< Signal off time
  uint16_t crc;      ///< CRC-16/CCITT
};

/**
 * @brief LED matrix update.
 *
 * Each of the 18 LEDs occupies 3 bits in the `leds` field:
 *   bits [2:0]   = LED 0 (LedId::Charging)
 *   bits [5:3]   = LED 1 (LedId::BatteryLow)
 *   ...
 *   bits [53:51] = LED 17 (LedId::GpsBar4)
 *
 * See LedId for the identifiers and LedState for the bit encoding.
 */
struct msg_set_leds {
  uint8_t type;      ///< YFCoverUIFrame::SetLeds
  uint8_t reserved;  ///< Padding
  uint64_t leds;     ///< 18 × 3 bits of LED states
  uint16_t crc;      ///< CRC-16/CCITT
};

struct msg_event_button {
  uint8_t type;            ///< YFCoverUIFrame::GetButton
  uint16_t button_id;      ///< Button identifier
  uint8_t press_duration;  ///< 0=single, 1=long, 2=very long
  uint16_t crc;            ///< CRC-16/CCITT
};

struct msg_event_emergency {
  uint8_t type;   ///< YFCoverUIFrame::GetEmergency
  uint8_t state;  ///< Bitmask, see EmergencyBit
  uint16_t crc;   ///< CRC-16/CCITT
};

struct msg_event_rain {
  uint8_t type;        ///< YFCoverUIFrame::GetRain
  uint8_t reserved;    ///< Padding
  uint32_t value;      ///< Raw rain sensor ADC value
  uint32_t threshold;  ///< Rain threshold (value < threshold → raining)
  uint16_t crc;        ///< CRC-16/CCITT
};

struct msg_event_subscribe {
  uint8_t type;           ///< YFCoverUIFrame::GetSubscribe
  uint8_t topic_bitmask;  ///< Bitmask of topics to receive, see Topic
  uint16_t interval;      ///< Update interval in ms
  uint16_t crc;           ///< CRC-16/CCITT
};

/**
 * @brief Low-level status for the graphical CoverUI (topic Topic::LLStatus).
 *
 * Byte layout is dictated by the panel firmware (ll_status in
 * CoverUI/Firmware/CoverUI/YardForce/include/datatypes.h) and must not be changed.
 * The packed layout puts floats on odd offsets on purpose; the panel expects exactly that.
 */
struct msg_set_ll_status {
  uint8_t type;               ///< YFCoverUIFrame::SetLLStatus
  uint8_t status_bitmask;     ///< see LLStatusBit
  float uss_ranges_m[5];      ///< USS ranges in m (this board has no USS, all 0)
  uint8_t emergency_bitmask;  ///< EmergencyBit bitmask (bit0 latch, bit1 stop1, bit2 stop2, bit3 lift1, bit4 lift2)
  float v_charge;             ///< Adapter/charge voltage [V]
  float v_battery;            ///< Battery voltage [V]
  float charging_current;     ///< Charge current [A]
  uint8_t batt_percentage;    ///< Battery state of charge [%]
  uint16_t crc;               ///< CRC-16/CCITT
};

/**
 * @brief High-level state for the graphical CoverUI (topic Topic::HLState).
 *
 * Byte layout is dictated by the panel firmware (ll_high_level_state in
 * CoverUI/Firmware/CoverUI/YardForce/include/datatypes.h).
 */
struct msg_set_hl_state {
  uint8_t type;          ///< YFCoverUIFrame::SetHLState
  uint8_t current_mode;  ///< HighLevelStatus: mode in bits 0–5, substate in bits 6–7
  uint8_t gps_quality;   ///< GPS quality in percent (0–100), 0 = no fix
  uint16_t crc;          ///< CRC-16/CCITT
};

#pragma pack(pop)

// ---- LED helper functions ----

/**
 * @brief Map a protocol independent lamp mode onto this protocol's LED state.
 * @param mode Lamp mode from the shared LED state (see yf_cover_ui_led_state.hpp).
 */
constexpr LedState StateFor(const LedMode mode) {
  switch (mode) {
    case LedMode::On: return LedState::On;
    case LedMode::BlinkSlow: return LedState::BlinkSlow;
    case LedMode::BlinkFast: return LedState::BlinkFast;
    default: return LedState::Off;
  }
}

/**
 * @brief Set a single LED state in the leds bitmask.
 * @param msg   The SetLeds message to modify.
 * @param led   LED identifier.
 * @param state LED state.
 */
inline void setLed(struct msg_set_leds& msg, const LedId led, const LedState state) {
  const uint32_t shift = static_cast<uint32_t>(led) * 3;
  const uint64_t mask = ~(static_cast<uint64_t>(0b111) << shift);
  msg.leds &= mask;
  msg.leds |= static_cast<uint64_t>(state) << shift;
}

/**
 * @brief Light the first @p lit of @p count bar segments, counted down from @p highest.
 *
 * One helper for every bar of the panel (battery: 7 segments ending at LedId::BatteryBar7, GPS: 4
 * ending at LedId::GpsBar4). The rounding is the caller's job - quantise with BarSegments() first.
 *
 * @param highest LedId of the top segment; the bar grows towards (@p highest - @p count + 1).
 * @param count   number of segments of the bar.
 * @param lit     number of lit segments, 0..@p count.
 * @param state   what a lit segment gets (On for a normal bar, BlinkSlow/BlinkFast to blink the
 *                whole bar: then pass @p lit = @p count).
 */
inline void setBar(struct msg_set_leds& msg, const LedId highest, const uint8_t count, const uint8_t lit,
                   const LedState state = LedState::On) {
  for (uint8_t i = 0; i < count; i++) {
    const auto led = static_cast<LedId>(static_cast<uint8_t>(highest) - i);
    setLed(msg, led, (i < lit) ? state : LedState::Off);
  }
}

/**
 * @brief OpenMower (COBS/CRC-16) protocol implementation.
 *
 * The panel itself is passive: the driver polls it with Get_Version (presence) and serves the
 * topics it subscribed to via msg_event_subscribe. All mapping from the mower state to the wire
 * format happens here, based on the YFCoverUIStatus snapshot the driver passes in.
 */
class YFCoverUIOMProtocol final : public YFCoverUIProtocolBase {
 public:
  static constexpr uint32_t VERSION_POLL_MS = 5000;      ///< How often to poll the panel version
  static constexpr uint32_t VERSION_TIMEOUT_MS = 250;    ///< How long to wait for that reply
  static constexpr uint16_t DEFAULT_INTERVAL_MS = 1000;  ///< Update interval until the panel
                                                         ///< subscribes to something else

  YFCoverUIProtocol Type() const override {
    return YFCoverUIProtocol::OM;
  }

  void Reset() override;
  void OnRx(const uint8_t* data, size_t len) override;
  void Tick(const YFCoverUIStatus& status, uint32_t now) override;
  /// Also used to solicit a reply on an otherwise silent UART during discovery.
  void SendVersionRequest();

 private:
  // ---- Protocol RX ----
  void HandleMessage(const uint8_t* buf, size_t len);
  void HandleVersion(const msg_get_version* msg);
  void HandleButton(const msg_event_button* msg);
  void HandleEmergency(const msg_event_emergency* msg);
  void HandleRain(const msg_event_rain* msg);
  void HandleSubscribe(const msg_event_subscribe* msg);
  void ExpirePreviousSubscription();

  // ---- Protocol TX ----
  void SendMessage(const void* msg, size_t size);
  void SendLeds(const YFCoverUIStatus& status);
  void SendStatus(const YFCoverUIStatus& status, uint8_t emergency_bitmask);
  void SendHighLevelState(const YFCoverUIStatus& status);
  void SendSubscribed(const YFCoverUIStatus& status, uint8_t emergency_bitmask);

  static void BuildLedMessage(const YFCoverUIStatus& status, msg_set_leds& leds_msg);
  static uint8_t BuildEmergencyBitmask(const YFCoverUIStatus& status);

  // ---- CRC ----
  // The COBS framing comes from the COBS library in ext/cobs.
  static uint16_t CalcCRC(const uint8_t* buf, size_t len);

  // ---- Buffers (RAM, so they are usable for DMA) ----
  static constexpr size_t RX_BUF_SIZE = 32;               ///< One encoded frame, delimiter excluded
  static constexpr size_t DECODE_BUF_SIZE = RX_BUF_SIZE;  ///< cobs_decode() bounds-checks it
  static constexpr size_t TX_BUF_SIZE = 48;               ///< Largest sent msg is ll_status (38)
  uint8_t rx_buf_[RX_BUF_SIZE]{};
  size_t rx_len_ = 0;
  bool rx_discard_ = false;  ///< overlength record: ignore its bytes until the next delimiter
  uint8_t decode_buf_[DECODE_BUF_SIZE]{};
  uint8_t tx_buf_[TX_BUF_SIZE]{};

  // ---- State (comms thread only) ----
  // OM has no serial number. Only a matching version within one discovery poll can
  // resume the previous subscription. Version zero is the mainboard's request.
  struct PreviousSubscription {
    uint16_t version;
    uint8_t topics;
    uint16_t interval_ms;
    uint32_t lost_at;
  };
  PreviousSubscription previous_subscription_{};
  uint16_t panel_version_ = 0;

  uint8_t topic_bitmask_ = Topic::Leds;         ///< What the panel subscribed to
  uint16_t ui_interval_ = DEFAULT_INTERVAL_MS;  ///< Update interval requested by the panel
  uint8_t last_emergency_bitmask_ = 0;          ///< For an immediate ll_status on a change
  bool subscription_dirty_ = false;             ///< Panel (re)subscribed, answer in Tick()
  bool version_pending_ = false;                ///< Awaiting a Get_Version reply
  bool started_ = false;                        ///< First tick done (timers primed)
  uint32_t last_version_poll_ticks_ = 0;
  uint32_t version_request_ticks_ = 0;
  uint32_t last_ui_update_ticks_ = 0;
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OM_HPP
