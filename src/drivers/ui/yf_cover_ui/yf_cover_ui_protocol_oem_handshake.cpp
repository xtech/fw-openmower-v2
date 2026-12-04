/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem_handshake.cpp
 * @brief The measured handshake sequence and its table (see the header).
 */

#include "yf_cover_ui_protocol_oem_handshake.hpp"

#include <cstring>

#include "yf_cover_ui_protocol_oem_frame.hpp"

namespace xbot::driver::ui {

namespace {

/// One row of the handshake: a frame the panel sends and the answer we give.
struct Step {
  const uint8_t* expected;  ///< expected frame bytes, nullptr = match by match_id only
  uint8_t expected_len;     ///< length of the expected frame
  uint16_t match_id;        ///< if != 0: match any frame with this id (models differ in length)
  const uint8_t* response;  ///< nullptr = the PanelConfig reply (kConfigReply, one frame per marker)
  uint8_t response_len;
  bool completes;  ///< this answer ends the handshake
};

// The fixed frames of the handshake. Only id and payload are written down here - sync bytes,
// length byte and checksum come out of OEMFrameBytes, so they cannot drift apart.
constexpr uint8_t kPingPayload[] = {0x00};
constexpr OEMFrameBytes<1> kPing{OEMWireIdOf(OEMFrame::Ping), kPingPayload};
constexpr OEMFrameBytes<0> kLink1{OEMWireIdOf(OEMFrame::LinkStep1)};
constexpr OEMFrameBytes<0> kLink2{OEMWireIdOf(OEMFrame::LinkStep2)};
constexpr OEMFrameBytes<0> kVersion{OEMWireIdOf(OEMFrame::Version)};
/// Not a frame id (it is not in OEM_FRAME_IDS): the "handshake complete" marker.
constexpr uint16_t kIdDone = 0x0000;
constexpr OEMFrameBytes<0> kDone{kIdDone};

/// The PanelConfig answers, one frame per known marker, built at compile time - so the runtime path
/// is a single memcpy.
struct ConfigReply {
  uint8_t data[OEMFrameBytes<3>::SIZE * OEM_CONFIG_MARKER_COUNT]{};
  uint8_t len = static_cast<uint8_t>(sizeof(data));

  constexpr ConfigReply() {
    for (size_t n = 0; n < OEM_CONFIG_MARKER_COUNT; n++) {
      const uint8_t payload[] = {OEM_CONFIG_MARKERS[n], 0x50, 0x20};
      const OEMFrameBytes<3> frame{OEMWireIdOf(OEMFrame::PanelConfig), payload};
      for (size_t i = 0; i < OEMFrameBytes<3>::SIZE; i++) data[n * OEMFrameBytes<3>::SIZE + i] = frame.data[i];
    }
  }
};
constexpr ConfigReply kConfigReply{};

constexpr Step kHandshake[] = {
    {kPing.data, kPing.size(), 0, kLink1.data, kLink1.size(), false},
    // Link1 and Link2 are answered by echoing them, so expected and response are the same frame.
    {kLink1.data, kLink1.size(), 0, kLink2.data, kLink2.size(), false},
    // The PanelConfig reply is the only one that is not a single frame: it carries one candidate per
    // known marker, and the panel picks the one it expects.
    {kLink2.data, kLink2.size(), 0, nullptr, 0, false},
    // PanelConfig and version are matched by id: their length byte and payload differ per model.
    {nullptr, 0, OEMWireIdOf(OEMFrame::PanelConfig), kVersion.data, kVersion.size(), false},
    {nullptr, 0, OEMWireIdOf(OEMFrame::Version), kVersion.data, kVersion.size(), false},
    {nullptr, 0, OEMWireIdOf(OEMFrame::Version), kDone.data, kDone.size(), true},
};
constexpr size_t kHandshakeSteps = sizeof(kHandshake) / sizeof(kHandshake[0]);
static_assert(kHandshakeSteps <= 8, "sent_mask_ is a uint8_t");

}  // namespace

void OEMHandshake::Reset() {
  sent_mask_ = 0;
  done_ = false;
}

OEMHandshakeResult OEMHandshake::OnFrame(const uint8_t* frame, size_t len, uint8_t* reply) {
  OEMHandshakeResult result;

  for (size_t i = 0; i < kHandshakeSteps; i++) {
    const Step& step = kHandshake[i];
    if (step.match_id != 0) {
      // Matched by id only, so the model specific length byte and payload do not matter.
      if (len < 5 || OEMFrameIdFrom(frame + 3) != step.match_id) continue;
    } else {
      if (len != step.expected_len || memcmp(frame, step.expected, step.expected_len) != 0) continue;
    }

    // The panel restarts its handshake whenever an answer did not arrive in time (or was not
    // accepted), so a repeated first frame means "new attempt": forget the answers of the previous
    // one.
    if (i == 0 && sent_mask_ != 0) {
      sent_mask_ = 0;
      done_ = false;  // a restart means the link has to be established again
      result.restarted = true;
    }
    if (sent_mask_ & (1U << i)) continue;  // already answered in this attempt, try the next step

    sent_mask_ |= static_cast<uint8_t>(1U << i);

    if (step.response != nullptr) {
      memcpy(reply, step.response, step.response_len);
      result.reply_len = step.response_len;
    } else {
      // PanelConfig: one frame per known marker, the panel takes the one it expects.
      memcpy(reply, kConfigReply.data, kConfigReply.len);
      result.reply_len = kConfigReply.len;
    }

    if (step.completes) {
      done_ = true;
      result.completed = true;
    }
    return result;
  }

  return result;
}

}  // namespace xbot::driver::ui
