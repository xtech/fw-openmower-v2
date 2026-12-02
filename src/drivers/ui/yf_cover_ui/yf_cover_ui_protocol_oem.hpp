/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem.hpp
 * @brief YardForce OEM protocol for the CoverUI panels.
 *
 * Spoken by the stock (unmodified) YardForce panels on the OEM compatible 16 pin IDC plug of
 * carrier board v1.2.0+.
 * The frame format below is verified against real frames, the meaning of the individual payloads is only partially
 * known, see the TODO(RE) markers.
 *
 * ---------------------------------------------------------------------------------------------
 * Frame format (verified)
 * ---------------------------------------------------------------------------------------------
 *
 *   55 AA | len | payload[len] | checksum              total length = len + 4
 *
 *   checksum = (sum of all bytes before it) & 0xFF
 *
 * ---------------------------------------------------------------------------------------------
 * Frames (verified on a C500A, firmware "RM EC4_V1.00_2020(210629)")
 * ---------------------------------------------------------------------------------------------
 *
 * Frame names (see FrameId in the .cpp):
 *
 *   Ping             4001  panel  -> "is a mainboard there?", repeats every ~2 s while the
 *                                   handshake is pending - starts the handshake
 *   LinkStep1        FFFF  both   -> payload-less link step, each side answers by echoing it
 *   LinkStep2        FFFE  both   -> same as LinkStep1
 *   PanelConfig      FFFD  mainb. -> 3 configuration bytes (battery profile); the panel answers
 *                                   with FFFD 06
 *   Version          FFFB  both   -> the panel reports its model/firmware string
 *   LostLink         FFFA  panel  -> "the link is gone, you stopped talking to me": appears in
 *                                   bursts as soon as our cyclic frames stop
 *   KeyEvents        5062  panel  -> key events, pushed when a key changes (and only in the
 *                                   panel's "linked" state, see TODO(RE))
 *   KeyStates        5063  both   -> request (mainboard) and live key states (panel, one byte per
 *                                   key) - this is what we poll
 *   Leds             508E  mainb. -> 19 LED codes (see the code table)
 *   Status           5084  mainb. -> status frame; the panel answers it with a single constant
 *                                   byte (13 - meaning unknown, see TODO(RE))
 *   PanelTick        501D  panel  -> link keepalive, every ~600 ms
 *
 * ---------------------------------------------------------------------------------------------
 * Handshake (verified against a real C500A)
 * ---------------------------------------------------------------------------------------------
 *
 * The panel drives it, the mainboard answers. Each expected frame is answered at most once per
 * attempt; the handshake ends with our version ack. Receiving a key frame (50 62/50 63) means the
 * panel already finished its handshake earlier.
 *
 *   panel                                    mainboard
 *   55 AA 03 40 01 00 43                  -> 55 AA 02 FF FF FF
 *   55 AA 02 FF FF FF                     -> 55 AA 02 FF FE FE
 *   55 AA 02 FF FE FE                     -> 55 AA 05 FF FD 06 50 20 76
 *   55 AA 03 FF FD 06 04                  -> 55 AA 02 FF FB FB
 *   55 AA 1B FF FB "RM EC4_..."           -> 55 AA 02 FF FB FB
 *   55 AA 1B FF FB "RM EC4_..." (again)   -> 55 AA 02 00 00 01     (done)
 *
 * What the single steps are:
 *   40 01  the panel's ping, "is a mainboard there?"
 *   FF FF  link step without payload: the panel answers it by echoing the same frame.
 *          FF FE behaves the same, so both look like plain "still alive" steps.
 *   FF FD  carries 3 configuration bytes mainboard -> panel; the panel stores them.
 *          The panel answers FF FD 06, which is exactly the frame we use as the
 *          trigger of this step - the frames are symmetric, both sides answer by echoing.
 *   FF FB  version exchange: the panel sends its model/firmware string.
 *   FF FA  not part of the handshake: the panel's complaint when the mainboard goes silent.
 *
 * The panel restarts the whole sequence whenever one of our answers does not arrive in time, so a
 * repeated first frame has to be answered again - the implementation resets its "already answered"
 * mask when the ping appears a second time.
 *
 * ---------------------------------------------------------------------------------------------
 * TODO(RE) - open questions
 * ---------------------------------------------------------------------------------------------
 *  - KEYS: solved with a flash dump of the panel controller (GD32F330R8T6, Cortex-M4; the other
 *    panel variant is an STM32F030R8T6 - same firmware, different core). The panel pushes 50 62 on
 *    key *changes* only, and only after its link state machine reached state 6. The pollable frame
 *    is 50 63: the panel reads its 13 key GPIOs and answers with one byte per key. The keys are
 *    active low (0x00 = pressed, 0x01 = released) and mapped as 0 CLK, 1 S1, 2 S2, 3 LOCK, 4 OK,
 *    5 MON ... 11 SUN (all 12 keys measured on a C500A; position 12 unused); HOME and PLAY are
 *    carrier board GPIOs and never show up here.
 *  - LED order (verified on a C500A by lighting single positions and groups):
 *
 *      0 LIFTED | 1 WIRE | 2 BAT | 3 CHARGE | 4 2HR 5 4HR 6 6HR 7 8HR
 *      8 S1 | 9 S2 | 10 LOCK | 11 MON 12 TUE 13 WED 14 THU 15 FRI 16 SAT 17 SUN
 *
 *    The weekday and the 2/4/6/8 HR LEDs are no day/hour lamps: the seven weekday LEDs are a
 *    battery bar and the four HR LEDs a GPS quality bar (both growing MON->SUN / 2HR->8HR). This
 *    is the same meaning the OM protocol's LedId has, but its LED numbers differ - those follow
 *    kPinByLedNum[] of the C500 panel firmware, not this frame.
 *  - LED codes: the high nibble is the mode (1 = on, 2 = blink), the low nibble the blink period
 *    (0 = 500 ms, 1 = 250 ms, 2 = 125 ms). So 0x10 = on, 0x20 = 500 ms, 0x21 = 250 ms and
 *    0x22 = 125 ms blink; any other low nibble leaves the period unset. Index 18 of the 19 codes
 *    is the "rear" LED, so the frame has no spare byte.
 *  - KeyEvents (50 62) never arrive in our setup: the panel only pushes them when its link state
 *    machine reached state 6 *and* its PanelTick (50 1D) state machine reports "linked", and that
 *    needs more of the stock mainboard's traffic (the 0x40 02..14 frames we do not send). The 13
 *    bytes of that frame are plain states (0x00/0x01/0x03) - no press duration, no click type -
 *    so polling KeyStates (50 63) is the cheaper answer anyway.
 *  - Meaning of the FF FF / FF FE link steps and of the three FF FD configuration bytes: the panel
 *    only uses FF FD payload byte[2] >> 6 (battery profile index 0..3) and ignores the rest as far
 *    as we can tell. The values 06 50 20 are inherited from robot-interface and unverified.
 *  - The byte the panel sends as Status answer is 13 in both known firmwares (C500A 2020 and SA
 *    2019), so it is a protocol constant and not the number of keys - the C500A has 12 keys on the
 *    MCU (HOME and PLAY go straight to the IDC plug) and the SA 9. Meaning still unknown.
 *  - Meaning of the 50 84 data byte we send (the panel only stores it; we send 0x00).
 *  - Other panel models: the SA panel ("RM ECOW_V1.01_2019", 9 keys, 11 LEDs, no weekday LEDs or
 *    keys, optional WLAN module) speaks the same family - same 55 AA framing, same FF xx handshake
 *    and the same 0x50 3A/3B/58/84 and 0x40 02..14 frames - but its LED and key frames use other
 *    ids (0x01 00 / 0x01 02 with 11 LED codes). Supporting it needs a per-model description.
 *  - The "00 FF" start sequence robot-interface sends before the handshake is not used here; the
 *    panel starts pinging on its own.
 *  - Do other panel models (RM-EC3, RM-ECOW, SAx) use the same frames? Their model string is the
 *    key to tell them apart.
 */

#ifndef YF_COVER_UI_PROTOCOL_OEM_HPP
#define YF_COVER_UI_PROTOCOL_OEM_HPP

#include <cstddef>
#include <cstdint>

#include "yf_cover_ui_protocol.hpp"

namespace xbot::driver::ui {

/**
 * @brief YardForce OEM protocol implementation (frame parser + handshake, no state mapping yet).
 *
 * Every received frame is logged, so the traffic of an unknown panel can be analysed without a
 * debugger. Outbound traffic is limited to the handshake responses.
 */
class YFCoverUIOEMProtocol final : public YFCoverUIProtocolBase {
 public:
  static constexpr uint8_t SYNC0 = 0x55;  ///< Frame sync byte 1
  static constexpr uint8_t SYNC1 = 0xAA;  ///< Frame sync byte 2
  /// Longest frame seen so far is 31 bytes (the model/version frame, len = 0x1B).
  static constexpr size_t MAX_FRAME_SIZE = 40;

  YFCoverUIProtocol Type() const override {
    return YFCoverUIProtocol::OEM;
  }

  void Reset() override;
  void OnRx(const uint8_t* data, size_t len) override;
  void Tick(const YFCoverUIStatus& status, uint32_t now_ms) override;

  /** @return panel model/firmware string from the handshake, "" while unknown. */
  const char* Info() const override {
    return info_;
  }

 private:
  /** @brief Checksum over the given bytes (see the file comment). */
  static uint8_t Checksum(const uint8_t* data, size_t len);
  /** @brief Parse as many complete frames as the reassembly buffer holds. */
  void ParseBuffered();
  /** @brief Throw away the first buffered byte (resync after garbage). */
  void DropFirstByte();
  /** @brief Handle one complete, checksum-verified frame. */
  void HandleFrame(const uint8_t* frame, size_t len);
  /** @brief Answer a handshake frame if it matches the next table entry. */
  void TryHandshakeReply(const uint8_t* frame, size_t len);
  /** @brief Log a frame as "<dir> len=<n> <hex>", payload limited to keep the log readable. */
  static void LogFrame(const char* direction, const uint8_t* data, size_t len);
  /** @brief Store the model/version string of a FF FB frame. */
  void StoreInfo(const uint8_t* payload, size_t len);
  /** @brief Send one LED frame with the given 18 LED codes. */
  void SendLedFrame(const uint8_t* codes);
  /** @brief Fill led_codes_ from the mower state (LED positions see the .cpp). */
  void BuildLedCodes(const YFCoverUIStatus& status);
  /** @brief Report button level changes from a 50 62 frame. */
  void DecodeButtons(const uint8_t* states, size_t len);

  /// One recorded button change, so a press can be read out with a debugger at any later time.
  struct ButtonEvent {
    uint16_t seq;   ///< sequence number of the button frame it was seen in
    uint8_t pos;    ///< position in the button frame
    uint8_t value;  ///< raw byte the panel reported (0x00 = released)
  };
  static constexpr size_t BUTTON_HISTORY = 64;
  void RecordButtonEvent(uint16_t seq, uint8_t pos, uint8_t value);

  /// Census of the received frame types: how often, and the last payload seen.
  struct FrameStat {
    uint8_t type;         ///< payload[0]
    uint8_t sub;          ///< payload[1]
    uint8_t len;          ///< frame length field
    uint8_t payload[16];  ///< last payload bytes seen for this frame type
    uint32_t count;       ///< how often this frame type was received
  };
  static constexpr size_t FRAME_STAT_SLOTS = 16;
  void UpdateFrameStats(const uint8_t* frame, size_t len);

  uint8_t rx_buf_[MAX_FRAME_SIZE]{};  ///< reassembly buffer (one frame)
  size_t rx_len_ = 0;
  uint32_t rx_bytes_ = 0;                           ///< received byte counter (correlates a frame with the sniff ring)
  uint8_t tx_frame_[MAX_FRAME_SIZE]{};              ///< TX scratch (RAM, so it is usable for DMA)
  uint8_t led_codes_[18]{};                         ///< LED codes of the current LED frame
  size_t walk_position_ = static_cast<size_t>(-1);  ///< TODO(RE) LED position walk step
  uint32_t walk_start_ms_ = 0;                      ///< TODO(RE) when the walk started
  uint8_t handshake_sent_mask_ = 0;                 ///< bit per handshake table entry already answered
  bool handshake_done_ = false;
  bool frame_pending_ = false;  ///< a frame arrived since the last Tick()
  uint32_t last_frame_ms_ = 0;  ///< when the last frame arrived (panel watchdog)
  bool cycle_started_ = false;  ///< cyclic mainboard frames started
  uint32_t last_cycle_ms_ = 0;
  uint16_t cycle_count_ = 0;
  uint8_t last_led_code_ = 0xFF;                  ///< for logging a changed LED frame only
  bool last_buttons_[13]{};                       ///< last button levels, to report changes only
  ButtonEvent button_history_[BUTTON_HISTORY]{};  ///< ring of the last button changes
  uint8_t button_history_pos_ = 0;                ///< next write index in button_history_
  uint16_t button_frame_seq_ = 0;                 ///< increments per received button frame
  // Press counter per button position: a press can be read out long after it happened.
  uint16_t button_press_count_[13]{};
  FrameStat frame_stats_[FRAME_STAT_SLOTS]{};  ///< census of the received frame types
  uint8_t frame_stat_count_ = 0;
  char info_[32]{};  ///< model/version string from the handshake
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OEM_HPP
