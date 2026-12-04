/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem_handshake.hpp
 * @brief The panel driven handshake of the YardForce OEM protocol: a table of the frames the panel
 * sends and the answers it expects.
 *
 * Self-contained by design: it knows frames and ids, but nothing about LEDs, keys or logging. The
 * protocol hands a received frame in, gets the reply bytes back and sends them - see
 * test/host/yf_cover_ui_protocol for the measured sequence it is checked against.
 */

#ifndef YF_COVER_UI_PROTOCOL_OEM_HANDSHAKE_HPP
#define YF_COVER_UI_PROTOCOL_OEM_HANDSHAKE_HPP

#include <cstddef>
#include <cstdint>

namespace xbot::driver::ui {

/**
 * @brief Marker byte the panel expects in the PanelConfig (FF FD) frame.
 *
 * Model specific, and it is not just a sanity check: the panel firmware compares the byte against
 * its own constant and enables parts of its display with it. 6 on a C500A (RM EC4), 3 on an SA
 * (RM ECOW) - without 3 the SA panel never refreshes its LEDs (its refresh task checks the flag the
 * compare sets). Both values are therefore sent on every handshake: a panel ignores the marker it
 * does not expect, so the wrong one is harmless.
 */
inline constexpr uint8_t OEM_CONFIG_MARKERS[] = {0x06, 0x03};
inline constexpr size_t OEM_CONFIG_MARKER_COUNT = sizeof(OEM_CONFIG_MARKERS) / sizeof(OEM_CONFIG_MARKERS[0]);

/// @brief What OnFrame() answered.
struct OemHandshakeResult {
  /// Bytes written to the reply buffer (0 = nothing to send). The PanelConfig step answers with one
  /// frame per known marker, so this can be more than one frame.
  size_t reply_len = 0;
  bool completed = false;  ///< the handshake is finished, the link may be used
  bool restarted = false;  ///< the panel started over, the answers of the previous attempt are void
};

/**
 * @brief Answers the handshake frames of one session.
 *
 * Each expected frame is answered at most once per attempt. A repeated ping means the panel started
 * over (its answers were not accepted in time), which drops the per-attempt state.
 */
class OemHandshake {
 public:
  /// Largest answer: the PanelConfig step writes one 9 byte frame per known marker.
  static constexpr size_t MAX_REPLY = 9 * OEM_CONFIG_MARKER_COUNT;

  /** @brief Drop the state of the current attempt (new panel session). */
  void Reset();

  /**
   * @brief Mark the handshake as done although the table never reached its last step.
   *
   * Used when the panel proves it is linked in another way (it answers key polls), which happens
   * when we start while an already linked panel is running.
   */
  void MarkDone() {
    done_ = true;
  }

  /**
   * @brief Answer a received frame if it is the next expected handshake step.
   * @param frame    Complete, checksum verified frame.
   * @param len      Its length.
   * @param reply    Buffer of MAX_REPLY bytes, filled with the answer when there is one.
   * @return what was answered, see OemHandshakeResult.
   */
  OemHandshakeResult OnFrame(const uint8_t* frame, size_t len, uint8_t* reply);

  /// @return true once the panel completed the handshake.
  [[nodiscard]] bool Done() const {
    return done_;
  }

  /// @return true while an attempt is running (some steps are already answered).
  [[nodiscard]] bool InProgress() const {
    return sent_mask_ != 0;
  }

 private:
  uint8_t sent_mask_ = 0;  ///< bit per table entry already answered in this attempt
  bool done_ = false;
};

}  // namespace xbot::driver::ui

#endif  // YF_COVER_UI_PROTOCOL_OEM_HANDSHAKE_HPP
