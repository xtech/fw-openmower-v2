/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_protocol_oem_frame.cpp
 * @brief Checksum and frame reassembly of the YardForce OEM protocol (see the header).
 */

#include "yf_cover_ui_protocol_oem_frame.hpp"

#include <cstring>

namespace xbot::driver::ui {

void OEMFrameParser::Feed(const uint8_t* data, size_t len, void* ctx, const FrameFn on_frame, const ErrorFn on_error) {
  for (size_t i = 0; i < len; i++) {
    if (len_ >= sizeof(buf_)) {
      if (on_error != nullptr) on_error(ctx, OEMFrameError::Overflow);
      DropFirstByte();
    }
    buf_[len_++] = data[i];

    // Hand out every frame that is complete now, keep whatever arrived behind it.
    while (ParseBuffered(ctx, on_frame, on_error)) {
      if (on_frame != nullptr) on_frame(ctx, buf_, frame_len_);
      // The session ended inside the callback. Reset() already discarded this frame.
      if (len_ == 0) break;
      const size_t rest = len_ - frame_len_;
      if (rest > 0) memmove(buf_, buf_ + frame_len_, rest);
      len_ = rest;
    }
  }
}

bool OEMFrameParser::ParseBuffered(void* ctx, FrameFn on_frame, ErrorFn on_error) {
  (void)on_frame;  // only the caller hands frames out

  while (len_ > 0) {
    // A frame has to start with 55 AA; drop anything that cannot be the start of one.
    if (buf_[0] != OEM_SYNC0) {
      DropFirstByte();
      continue;
    }
    if (len_ == 1) return false;  // wait for the second sync byte
    if (buf_[1] != OEM_SYNC1) {
      DropFirstByte();
      continue;
    }
    if (len_ < 3) return false;  // wait for the length byte

    // A frame always carries the 2 byte id, so a length byte below 2 is noise - treating it as a
    // short frame would let HandleFrame() count a frame without an id as a sign of life.
    if (buf_[2] < 2) {
      if (on_error != nullptr) on_error(ctx, OEMFrameError::BadLength);
      DropFirstByte();
      continue;
    }

    const size_t frame_len = static_cast<size_t>(buf_[2]) + OEM_FRAME_OVERHEAD;
    if (frame_len > sizeof(buf_)) {
      if (on_error != nullptr) on_error(ctx, OEMFrameError::BadLength);
      DropFirstByte();
      continue;
    }
    if (len_ < frame_len) return false;  // frame not complete yet

    if (OEMChecksum(buf_, frame_len - 1U) != buf_[frame_len - 1U]) {
      if (on_error != nullptr) on_error(ctx, OEMFrameError::BadChecksum);
      DropFirstByte();
      continue;
    }

    frame_len_ = frame_len;
    return true;
  }
  return false;
}

void OEMFrameParser::DropFirstByte() {
  if (len_ == 0) return;
  memmove(buf_, buf_ + 1, len_ - 1U);
  len_--;
}

}  // namespace xbot::driver::ui
