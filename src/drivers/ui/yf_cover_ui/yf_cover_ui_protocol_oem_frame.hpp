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
 * @brief Framing of the YardForce OEM panels (55 AA ... checksum): constants, frame table and a
 * reassembling parser.
 *
 * Split out of the protocol because it is pure logic: no services, no hardware, no logging.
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

/// The longest frame either family sends is the OEM version frame with the longest model string
/// (26 characters -> 31 bytes). The transport sizes its receive ring for a burst of those.
constexpr size_t OEM_LONGEST_FRAME = 31;
/// Capacity of the reassembly buffer: one frame plus slack, so a longer length byte is rejected as
/// implausible instead of filling RAM.
constexpr size_t OEM_FRAME_CAPACITY = 40;
/// sync + sync + length + checksum, everything the length byte does not count.
constexpr size_t OEM_FRAME_OVERHEAD = 4;

/**
 * @brief 8 bit additive checksum over @p len bytes (the frame's last byte is the checksum itself).
 */
constexpr uint8_t OEMChecksum(const uint8_t* data, const size_t len) {
  uint16_t sum = 0;
  for (size_t i = 0; i < len; i++) sum = static_cast<uint16_t>(sum + data[i]);
  return static_cast<uint8_t>(sum & 0xFFU);
}

/**
 * @brief Write a frame into @p out: sync bytes, length, id, @p payload and the computed checksum.
 * @return the length of the frame in bytes.
 *
 * This is the one place that knows the layout, so the compile time constants (OEMFrameBytes) and the
 * frames built at run time cannot drift apart.
 */
constexpr size_t OEMBuildFrame(uint8_t* out, const uint16_t id, const uint8_t* payload, const size_t payload_len) {
  out[0] = OEM_SYNC0;
  out[1] = OEM_SYNC1;
  out[2] = static_cast<uint8_t>(payload_len + 2U);
  out[3] = static_cast<uint8_t>(id >> 8);
  out[4] = static_cast<uint8_t>(id & 0xFFU);
  for (size_t i = 0; i < payload_len; i++) out[5 + i] = payload[i];
  const size_t len = payload_len + 6U;
  out[len - 1U] = OEMChecksum(out, len - 1U);
  return len;
}

/**
 * @brief A frame as bytes, built at compile time: sync bytes, length, id, payload and checksum.
 *
 * A frame constant only names its id and its payload - the three things that are easy to get wrong by
 * hand (sync bytes, length byte, checksum) come from OEMBuildFrame. std::array is not usable in the
 * firmware (globals.hpp pulls in etl/initializer_list.h, which defines std::initializer_list and
 * collides with newlib's <array>), hence the small wrapper around an exact sized C array.
 */
template <size_t PAYLOAD_SIZE>
struct OEMFrameBytes {
  static constexpr size_t SIZE = PAYLOAD_SIZE + 6U;

  constexpr explicit OEMFrameBytes(const uint16_t id, const uint8_t* payload = nullptr) {
    OEMBuildFrame(data, id, payload, PAYLOAD_SIZE);
  }

  constexpr const uint8_t* begin() const {
    return data;
  }
  static constexpr uint8_t size() {
    return static_cast<uint8_t>(SIZE);
  }

  uint8_t data[SIZE]{};
};

// ---- Frame ids -------------------------------------------------------------------------------

/**
 * @brief The frames of the protocol, as a dense index.
 */
enum class OEMFrame : uint8_t {
  Ping,         ///< panel -> mainboard: "is a mainboard there?" - starts the handshake
  LinkStep1,    ///< handshake, no payload: each side answers by echoing the frame
  LinkStep2,    ///< handshake, no payload: like LinkStep1
  PanelConfig,  ///< handshake: 3 config bytes mainboard -> panel (battery profile)
  Version,      ///< handshake: model/firmware string, panel -> mainboard
  LostLink,     ///< panel -> mainboard: "the link is gone, you stopped talking to me"
  KeyEvents,    ///< panel -> mainboard: key events, pushed when a key changes
  KeyStates,    ///< request (mainboard) and live key states (panel) - what we poll
  Leds,         ///< mainboard -> panel: LED codes, see the model descriptors
  Status,       ///< mainboard -> panel: status frame, the panel answers it with a constant byte
  PanelTick,    ///< panel -> mainboard: link keepalive, every ~600 ms
  COUNT,        ///< not a frame: the number of entries / the "unknown" result
};

/// The frames' ids on the wire, indexed by OEMFrame.
inline constexpr uint16_t OEM_FRAME_IDS[] = {
    0x4001,  // Ping
    0xFFFF,  // LinkStep1
    0xFFFE,  // LinkStep2
    0xFFFD,  // PanelConfig
    0xFFFB,  // Version
    0xFFFA,  // LostLink
    0x5062,  // KeyEvents
    0x5063,  // KeyStates
    0x508E,  // Leds
    0x5084,  // Status
    0x501D,  // PanelTick
};

inline constexpr size_t OEM_FRAME_COUNT = sizeof(OEM_FRAME_IDS) / sizeof(OEM_FRAME_IDS[0]);
static_assert(OEM_FRAME_COUNT == static_cast<size_t>(OEMFrame::COUNT),
              "OEM_FRAME_IDS and OEMFrame must list the same frames");

/// Debug bit of the first frame (OEMFrame::Ping), every further frame is one bit above.
constexpr uint16_t OEM_DEBUG_FIRST_BIT = static_cast<uint16_t>(Debug::Ping);

/// @return the Debug bit of a frame, 0 for OEMFrame::COUNT.
constexpr uint16_t OEMDebugBitForFrame(const OEMFrame frame) {
  return (frame == OEMFrame::COUNT) ? 0U : static_cast<uint16_t>(OEM_DEBUG_FIRST_BIT << static_cast<uint8_t>(frame));
}

// The enum order must match the Debug bit order (see OEM_DEBUG_FIRST_BIT).
static_assert(OEMDebugBitForFrame(OEMFrame::Ping) == static_cast<uint16_t>(Debug::Ping));
static_assert(OEMDebugBitForFrame(OEMFrame::LinkStep1) == static_cast<uint16_t>(Debug::LinkStep1));
static_assert(OEMDebugBitForFrame(OEMFrame::LinkStep2) == static_cast<uint16_t>(Debug::LinkStep2));
static_assert(OEMDebugBitForFrame(OEMFrame::PanelConfig) == static_cast<uint16_t>(Debug::PanelConfig));
static_assert(OEMDebugBitForFrame(OEMFrame::Version) == static_cast<uint16_t>(Debug::Version));
static_assert(OEMDebugBitForFrame(OEMFrame::LostLink) == static_cast<uint16_t>(Debug::LostLink));
static_assert(OEMDebugBitForFrame(OEMFrame::KeyEvents) == static_cast<uint16_t>(Debug::KeyEvents));
static_assert(OEMDebugBitForFrame(OEMFrame::KeyStates) == static_cast<uint16_t>(Debug::KeyStates));
static_assert(OEMDebugBitForFrame(OEMFrame::Leds) == static_cast<uint16_t>(Debug::Leds));
static_assert(OEMDebugBitForFrame(OEMFrame::Status) == static_cast<uint16_t>(Debug::Status));
static_assert(OEMDebugBitForFrame(OEMFrame::PanelTick) == static_cast<uint16_t>(Debug::PanelTick));

/// @return the 16 bit frame id out of a payload (= frame + 3), big endian like the wire.
constexpr uint16_t OEMFrameIdFrom(const uint8_t* payload) {
  return static_cast<uint16_t>((payload[0] << 8) | payload[1]);
}

/// @return the frame of a wire id, OEMFrame::COUNT when the id is not one of ours.
constexpr OEMFrame OEMFrameFrom(const uint16_t id) {
  for (size_t i = 0; i < OEM_FRAME_COUNT; i++) {
    if (OEM_FRAME_IDS[i] == id) return static_cast<OEMFrame>(i);
  }
  return OEMFrame::COUNT;
}

/// @return the 16 bit id of a frame on the wire, 0 for OEMFrame::COUNT (which has none).
constexpr uint16_t OEMWireIdOf(const OEMFrame frame) {
  return (frame == OEMFrame::COUNT) ? 0U : OEM_FRAME_IDS[static_cast<size_t>(frame)];
}

// ---- Parser ----------------------------------------------------------------------------------

/// @brief What went wrong while reassembling (the caller decides whether to log it).
enum class OEMFrameError : uint8_t {
  Overflow,     ///< the reassembly buffer was full, one byte was dropped
  BadLength,    ///< length byte does not fit into a frame
  BadChecksum,  ///< complete frame, but the checksum does not match -> resync
};

/**
 * @brief Reassembles frames out of the received byte stream.
 */
class OEMFrameParser {
 public:
  using FrameFn = void (*)(void* ctx, const uint8_t* frame, size_t len);
  using ErrorFn = void (*)(void* ctx, OEMFrameError error);

  /** @brief Feed received bytes; calls @p on_frame for every complete, checksum verified frame. */
  void Feed(const uint8_t* data, size_t len, void* ctx, FrameFn on_frame, ErrorFn on_error);

  /** @brief Drop the reassembly buffer (e.g. after the panel link was lost). */
  void Reset() {
    len_ = 0;
  }

 private:
  /** @brief Hand out one complete frame; @return false when more bytes are needed. */
  bool ParseBuffered(void* ctx, FrameFn on_frame, ErrorFn on_error);
  /** @brief Skip one byte, keeping the rest of the buffer. */
  void DropFirstByte();

  uint8_t buf_[OEM_FRAME_CAPACITY]{};
  size_t len_ = 0;
  size_t frame_len_ = 0;  ///< length of the frame ParseBuffered() just accepted
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OEM_FRAME_HPP
