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
  const uint8_t* response;  ///< nullptr = built per attempt (PanelConfig, one frame per marker)
  uint8_t response_len;
  bool completes;  ///< this answer ends the handshake
};

constexpr uint8_t kPing[] = {0x55, 0xAA, 0x03, 0x40, 0x01, 0x00, 0x43};
constexpr uint8_t kExpectLink1[] = {0x55, 0xAA, 0x02, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kExpectLink2[] = {0x55, 0xAA, 0x02, 0xFF, 0xFE, 0xFE};

constexpr uint8_t kReplyLink1[] = {0x55, 0xAA, 0x02, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kReplyLink2[] = {0x55, 0xAA, 0x02, 0xFF, 0xFE, 0xFE};
constexpr uint8_t kReplyVersion[] = {0x55, 0xAA, 0x02, 0xFF, 0xFB, 0xFB};
constexpr uint8_t kReplyDone[] = {0x55, 0xAA, 0x02, 0x00, 0x00, 0x01};

// TODO(RE) measured: every handshake step has to be answered. Leaving one out makes the panel
// repeat that step forever - without the ping answer the ping simply comes again every ~2 s, and
// with the ping answered but no FF FF answer the panel repeats FF FF. So this is the minimum.
//
// Note: robot-interface has one more row (a repeated ping answered with a single 0x00 byte) that
// "completes" the handshake. A lone 0x00 is not a valid frame, and the panel answered such garbage
// with FF/FA in our captures - which looks like its error path (robot-interface noted "after some
// kind of error, leds went off"). So the handshake is completed by the version ack instead.
constexpr Step kHandshake[] = {
    {kPing, sizeof(kPing), 0, kReplyLink1, sizeof(kReplyLink1), false},
    {kExpectLink1, sizeof(kExpectLink1), 0, kReplyLink2, sizeof(kReplyLink2), false},
    // The PanelConfig answer is built per attempt (the marker byte differs per model).
    {kExpectLink2, sizeof(kExpectLink2), 0, nullptr, 0, false},
    // PanelConfig and version are matched by id: their length byte and payload differ per model.
    {nullptr, 0, 0xFFFD, kReplyVersion, sizeof(kReplyVersion), false},
    {nullptr, 0, 0xFFFB, kReplyVersion, sizeof(kReplyVersion), false},
    {nullptr, 0, 0xFFFB, kReplyDone, sizeof(kReplyDone), true},
};
constexpr size_t kHandshakeSteps = sizeof(kHandshake) / sizeof(kHandshake[0]);
static_assert(kHandshakeSteps <= 8, "sent_mask_ is a uint8_t");

}  // namespace

void OemHandshake::Reset() {
  sent_mask_ = 0;
  done_ = false;
}

OemHandshakeResult OemHandshake::OnFrame(const uint8_t* frame, size_t len, uint8_t* reply) {
  OemHandshakeResult result;

  for (size_t i = 0; i < kHandshakeSteps; i++) {
    const Step& step = kHandshake[i];
    if (step.match_id != 0) {
      // Matched by id only, so the model specific length byte and payload do not matter.
      if (len < 5 || OemGetFrameId(frame + 3) != static_cast<OemFrameId>(step.match_id)) continue;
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
      uint8_t config_frame[9] = {OEM_SYNC0, OEM_SYNC1, 0x05, 0xFF, 0xFD, 0x00, 0x50, 0x20, 0x00};
      for (size_t n = 0; n < OEM_CONFIG_MARKER_COUNT; n++) {
        config_frame[5] = OEM_CONFIG_MARKERS[n];
        config_frame[8] = OemChecksum(config_frame, 8);
        memcpy(&reply[n * sizeof(config_frame)], config_frame, sizeof(config_frame));
        result.reply_len += sizeof(config_frame);
      }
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
