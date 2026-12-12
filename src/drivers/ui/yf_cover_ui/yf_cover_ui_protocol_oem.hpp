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
 * known.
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
 * Frames (verified on a C500A "RM EC4_V1.00_2020(210629)" and an SA "RM ECOW_V1.01_2019(201127)")
 * ---------------------------------------------------------------------------------------------
 *
 * Frame names (see FrameId in the .cpp). The LED and key frames are model specific - the ids below
 * are the C500A's, the SA uses 50 8B (11 codes) and 50 3D (8 key states), see OEMPanelModel:
 *
 *   Ping             4001  panel  -> "is a mainboard there?", repeats every ~2 s while the
 *                                    handshake is pending - starts the handshake
 *   LinkStep1        FFFF  both   -> payload-less link step, each side answers by echoing it
 *   LinkStep2        FFFE  both   -> same as LinkStep1
 *   PanelConfig      FFFD  mainb. -> 3 configuration bytes (battery profile); the panel answers
 *                                    with FFFD 06
 *   Version          FFFB  both   -> the panel reports its model/firmware string
 *   LostLink         FFFA  panel  -> "the link is gone, you stopped talking to me": appears in
 *                                    bursts as soon as our cyclic frames stop
 *   KeyEvents        5062  panel  -> key events, pushed when a key changes (and only in the
 *                                    panel's "linked" state)
 *   KeyStates        5063  both   -> request (mainboard) and live key states (panel, one byte per
 *                                    key) - this is what we poll
 *   Leds             508E  mainb. -> 19 LED codes (see the code table)
 *   Status           5084  mainb. -> status frame, every ~200 ms; the panel answers it with one
 *                                    constant byte (13 decimal, meaning unknown), which we ignore
 *   PanelTick        501D  panel  -> link keepalive, every ~600 ms
 *
 * ---------------------------------------------------------------------------------------------
 * Handshake (verified against a real C500A and a real SA)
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
 *   55 AA 03 FF FD 06 04                  -> 55 AA 02 FF FB FB     (SA: FF FD 03)
 *   55 AA 1B FF FB "RM EC4_..."           -> 55 AA 02 FF FB FB     (SA: len 1C)
 *   55 AA 1B FF FB "RM EC4_..." (again)   -> 55 AA 02 00 00 01     (done)
 *
 * What the single steps are:
 *   40 01  the panel's ping, "is a mainboard there?" - identical on both models.
 *   FF FF  link step without payload: the panel answers it by echoing the same frame.
 *          FF FE behaves the same, so both look like plain "still alive" steps.
 *   FF FD  carries 3 configuration bytes mainboard -> panel; the panel stores them.
 *          The panel answers FF FD <marker>, which is exactly the frame we use as the
 *          trigger of this step - the frames are symmetric, both sides answer by echoing.
 *          The marker byte differs per model (06 on a C500A, 03 on an SA), so the step is
 *          matched by frame id and our answer uses the probed marker (see kConfigMarkers).
 *   FF FB  version exchange: the panel sends its model/firmware string. Matched by id as
 *          well - the length byte follows the string length (1B on a C500A, 1C on an SA).
 *   FF FA  not part of the handshake: the panel's complaint when the mainboard goes silent.
 *
 * The panel restarts the whole sequence whenever one of our answers does not arrive in time, so a
 * repeated first frame has to be answered again - the implementation resets its "already answered"
 * mask when the ping appears a second time.
 */

#ifndef YF_COVER_UI_PROTOCOL_OEM_HPP
#define YF_COVER_UI_PROTOCOL_OEM_HPP

#include <cstddef>
#include <cstdint>

#include "yf_cover_ui_protocol.hpp"
#include "yf_cover_ui_protocol_oem_frame.hpp"
#include "yf_cover_ui_protocol_oem_handshake.hpp"
#include "yf_cover_ui_protocol_oem_model.hpp"

namespace xbot::driver::ui {

/**
 * @brief YardForce OEM protocol implementation (frame parser, handshake, LED and key mapping).
 *
 * The panel model is picked from the version string of the handshake (see OEMPanelModel): it
 * defines the LED frame id and layout and the key frame ids and mapping. Until the model is known
 * nothing but the handshake answers is sent; an unknown model is reported once and leaves the
 * panel without LED/key traffic.
 */
class YFCoverUIOEMProtocol final : public YFCoverUIProtocolBase {
 public:
  /// Longest frame seen so far is 31 bytes (the model/version frame, len = 0x1B).
  /// Largest LED frame of the known models (C500A: 19 codes) and largest key frame (13 positions).
  static constexpr size_t MAX_LEDS = 19;
  static constexpr size_t MAX_KEYS = 13;

  YFCoverUIProtocol Type() const override {
    return YFCoverUIProtocol::OEM;
  }

  void Reset() override;
  void OnRx(const uint8_t* data, size_t len) override;
  void Tick(const YFCoverUIStatus& status, uint32_t now) override;

 private:
  /** @brief Handle one complete, checksum-verified frame. */
  void HandleFrame(const uint8_t* frame, size_t len);
  /** @brief Answer a handshake frame if it matches the next step of the handshake table. */
  void AnswerHandshake(const uint8_t* frame, size_t len);
  /** @brief Parser callbacks (plain function pointers, so the parser stays host testable). */
  static void FrameThunk(void* ctx, const uint8_t* frame, size_t len);
  static void ErrorThunk(void* ctx, OEMFrameError error);
  /** @brief Log a frame as "<dir> len=<n> <hex>", payload limited to keep the log readable. */
  void LogFrame(const char* direction, const uint8_t* data, size_t len) const;
  /** @brief Report a frame with a valid framing but an unknown id (rate limited). */
  void RememberUnknownFrame(const uint8_t* frame, size_t len);
  /** @brief Store the model/version string of a FF FB frame and pick the matching panel model. */
  void StoreInfo(const uint8_t* payload, size_t len);
  /** @brief Send the LED frame of the current panel model with the given codes. */
  void SendLedFrame(const uint8_t* codes);
  /** @brief Fill led_codes_ from the mower state (LED positions come from the model). */
  void BuildLedCodes(const YFCoverUIStatus& status);
  /** @brief Report button level changes from a key frame (events or polled states). */
  void DecodeButtons(const uint8_t* states, size_t len, bool from_events);
  /** @return true if @p id is the key state or key event frame of the current model. */
  [[nodiscard]] bool IsKeyFrame(uint16_t id, bool& from_events);
  /** @brief Poll the key states of the current model (all known models while it is unknown). */
  void SendKeyRequest();
  /** @brief Send a payload-less frame with the given id. */
  void SendFrameWithId(uint16_t id);

  OEMFrameParser parser_;                   ///< reassembles frames out of the received byte stream
  OEMHandshake handshake_;                  ///< answers the panel driven handshake
  uint8_t tx_frame_[OEM_FRAME_CAPACITY]{};  ///< TX scratch (RAM, so it is usable for DMA)
  uint8_t led_codes_[MAX_LEDS]{};           ///< LED codes of the current LED frame
  const OEMPanelModel* model_ = nullptr;    ///< panel model, set from the version frame
  bool model_reported_ = false;             ///< the model was logged / "unknown" was logged
  bool frame_pending_ = false;              ///< handshake completed or linked activity since Tick()
  uint32_t last_frame_ticks_ = 0;           ///< when the last frame arrived (panel watchdog)
  bool cycle_started_ = false;              ///< cyclic mainboard frames started
  uint32_t last_cycle_ticks_ = 0;
  uint16_t cycle_count_ = 0;
  uint8_t last_led_codes_[MAX_LEDS]{};   ///< last logged LED codes, to log changed frames only
  bool led_logged_ = false;              ///< last_led_codes_ holds a valid frame
  bool last_buttons_[MAX_KEYS]{};        ///< last button levels, to report changes only
  uint32_t last_unknown_log_ticks_ = 0;  ///< rate limiter state of the unknown frame report
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OEM_HPP
