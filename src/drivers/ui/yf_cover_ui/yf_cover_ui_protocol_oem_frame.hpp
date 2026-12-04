/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem_frame.hpp
 * @brief The 55 AA framing of the YardForce OEM panels: checksum, frame ids and a reassembling
 * parser.
 *
 * Split out of the protocol implementation because it is pure logic: no services, no hardware, no
 * logging. The protocol hands received bytes in and gets complete, checksum verified frames back -
 * see test/host/yf_cover_ui_protocol for the cases it is checked against.
 */

#ifndef YF_COVER_UI_PROTOCOL_OEM_FRAME_HPP
#define YF_COVER_UI_PROTOCOL_OEM_FRAME_HPP

#include <cstddef>
#include <cstdint>

#include "yf_cover_ui_types.hpp"

namespace xbot::driver::ui {

// ---- Framing ---------------------------------------------------------------------------------

constexpr uint8_t OEM_SYNC0 = 0x55;  ///< Frame sync byte 1
constexpr uint8_t OEM_SYNC1 = 0xAA;  ///< Frame sync byte 2
/// Longest frame seen so far is 31 bytes (the model/version frame, len = 0x1B).
constexpr size_t OEM_MAX_FRAME_SIZE = 40;
/// sync + sync + length + checksum, everything the length byte does not count.
constexpr size_t OEM_FRAME_OVERHEAD = 4;

/**
 * @brief 8 bit additive checksum over @p len bytes (the frame's last byte is the checksum itself).
 */
uint8_t OemChecksum(const uint8_t* data, size_t len);

// ---- Frame ids -------------------------------------------------------------------------------

/// @brief Frame id of a frame: the 16 bit value of its first two payload bytes.
enum class OemFrameId : uint16_t {
  Ping = 0x4001,         ///< panel -> mainboard: "is a mainboard there?" (starts the handshake)
  LinkStep1 = 0xFFFF,    ///< handshake, no payload: each side answers by echoing the frame
  LinkStep2 = 0xFFFE,    ///< handshake, no payload: like LinkStep1
  PanelConfig = 0xFFFD,  ///< handshake: 3 config bytes mainboard -> panel (battery profile)
  Version = 0xFFFB,      ///< handshake: model/firmware string, panel -> mainboard
  LostLink = 0xFFFA,     ///< panel -> mainboard: "the link is gone, you stopped talking to me"
  KeyEvents = 0x5062,    ///< panel -> mainboard: key events, pushed when a key changes
  KeyStates = 0x5063,    ///< request (mainboard) and live key states (panel) - what we poll
  Leds = 0x508E,         ///< mainboard -> panel: 19 LED codes, see the LED code table above
  Status = 0x5084,       ///< mainboard -> panel: status frame; the panel answers it with a
                         ///< single constant byte (13 - meaning unknown, see TODO(RE))
  PanelTick = 0x501D,    ///< panel -> mainboard: link keepalive, every ~600 ms
};

/// @return the frame id of a frame, taken from its payload (= frame + 3).
constexpr OemFrameId OemGetFrameId(const uint8_t* payload) {
  return static_cast<OemFrameId>(static_cast<uint16_t>((payload[0] << 8) | payload[1]));
}

/// @return the Debug bit of a frame id, 0 if it has no own bit.
constexpr uint16_t OemDebugBitForFrame(const OemFrameId id) {
  switch (id) {
    case OemFrameId::Ping: return static_cast<uint16_t>(Debug::Ping);
    case OemFrameId::LinkStep1: return static_cast<uint16_t>(Debug::LinkStep1);
    case OemFrameId::LinkStep2: return static_cast<uint16_t>(Debug::LinkStep2);
    case OemFrameId::PanelConfig: return static_cast<uint16_t>(Debug::PanelConfig);
    case OemFrameId::Version: return static_cast<uint16_t>(Debug::Version);
    case OemFrameId::LostLink: return static_cast<uint16_t>(Debug::LostLink);
    case OemFrameId::KeyEvents: return static_cast<uint16_t>(Debug::KeyEvents);
    case OemFrameId::KeyStates: return static_cast<uint16_t>(Debug::KeyStates);
    case OemFrameId::Leds: return static_cast<uint16_t>(Debug::Leds);
    case OemFrameId::Status: return static_cast<uint16_t>(Debug::Status);
    case OemFrameId::PanelTick: return static_cast<uint16_t>(Debug::PanelTick);
    default: return 0;
  }
}

// ---- Parser ----------------------------------------------------------------------------------

/// @brief What went wrong while reassembling (the caller decides whether to log it).
enum class OemFrameError : uint8_t {
  Overflow,     ///< the reassembly buffer is full, one byte was dropped
  BadLength,    ///< length byte does not fit into a frame
  BadChecksum,  ///< frame received, checksum mismatch -> resync
};

/**
 * @brief Reassembles frames out of the received byte stream.
 *
 * Callbacks are plain function pointers with a context instead of etl::delegate, so the parser has
 * no ETL dependency and can be compiled on the host.
 */
class OemFrameParser {
 public:
  using FrameFn = void (*)(void* ctx, const uint8_t* frame, size_t len);
  using ErrorFn = void (*)(void* ctx, OemFrameError error);

  /** @brief Feed received bytes; calls @p on_frame for every complete, checksum verified frame. */
  void Feed(const uint8_t* data, size_t len, void* ctx, FrameFn on_frame, ErrorFn on_error);

  /** @brief Drop the reassembly buffer (e.g. after the panel link was lost). */
  void Reset() {
    len_ = 0;
  }

 private:
  /** @brief Hand out one complete frame (returns false when more bytes are needed). */
  bool ParseBuffered(void* ctx, FrameFn on_frame, ErrorFn on_error);
  void DropFirstByte();

  uint8_t buf_[OEM_MAX_FRAME_SIZE]{};
  size_t len_ = 0;
  size_t frame_len_ = 0;  ///< length of the frame ParseBuffered() just handed out
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OEM_FRAME_HPP
