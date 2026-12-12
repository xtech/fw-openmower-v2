/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file yf_cover_ui_link.cpp
 * @brief The panel link of the YFCoverUI driver: UART transport, DMA ring, raw dump and reporting.
 *
 * Member definitions of YFCoverUI may live in several translation units. This one owns the wire:
 * what arrives, how it reaches the active protocol, and what is logged about the link.
 * Lifecycle/thread/detection is in yf_cover_ui.cpp, the InputService glue in yf_cover_ui_inputs.cpp.
 */

#include <ulog.h>

#include <cstdio>

#include "yf_cover_ui.hpp"

namespace xbot::driver::ui {

using namespace xbot::driver::input;

void YFCoverUI::DrainRx(const eventmask_t evt) {
  // EVT_RX_DMA_WRAP signals that rxend_cb fired and re-armed the DMA buffer. Handle the wrap
  // explicitly from the event rather than inferring it from NDTR: by the time NDTR is read,
  // re-arming has already reset it, so received_so_far >= rx_seen_len_ even after a wrap, making
  // the NDTR-delta inference unreliable.
  if (evt & EVT_RX_DMA_WRAP) {
    FeedRx(dma_rx_buffer_ + rx_seen_len_, DMA_RX_BUFFER_SIZE - rx_seen_len_);
    rx_seen_len_ = 0;
  }

  const uint32_t ndtr_now = uart_->dmarx->stream->NDTR;
  if (ndtr_now <= DMA_RX_BUFFER_SIZE) {
    const size_t received_so_far = DMA_RX_BUFFER_SIZE - ndtr_now;
    if (received_so_far > rx_seen_len_) {
      FeedRx(dma_rx_buffer_ + rx_seen_len_, received_so_far - rx_seen_len_);
      rx_seen_len_ = received_so_far;
    }
  }
}

void YFCoverUI::UpdateRawDump(const uint32_t now_ticks) {
  // Outside the protocol branch on purpose: rawrx has to work while the family is still unknown.
  if (debug_mask_.load() & static_cast<uint16_t>(Debug::RawRx)) {
    if (debug_flush_ticks_ == 0) debug_flush_ticks_ = now_ticks;
    if (Elapsed(now_ticks, debug_flush_ticks_, DEBUG_FLUSH_MS)) {
      DebugFlush(true);
      debug_flush_ticks_ = now_ticks;
    }
  } else if (debug_len_ > 0) {
    debug_len_ = 0;  // switched off: drop the partial line
    debug_flush_ticks_ = 0;
  }
}

void YFCoverUI::UpdatePresence() {
  const bool open = protocol_impl_->IsOpen();
  if (open == ui_available_.load()) return;

  ui_available_.store(open);
  if (open) {
    ui_present_.store(true);
    // One line per link - it carries the panel identity, so the protocols keep their own frame
    // logging behind the debug mask.
    const char* info = protocol_impl_->Info();
    if (info[0] != '\0') {
      ULOG_INFO("YFCoverUI: connected (%s)", info);
    } else {
      ULOG_INFO("YFCoverUI: connected");  // the panel did not report an identity yet
    }
    return;
  }

  ULOG_WARNING("YFCoverUI: panel timeout, marking unavailable");
  emergency_state_.store(0);
  UpdateEmergencyInputs();
  ReleaseButtonInputs();
  // Back to detection: a panel that gets swapped or re-flashed is picked up again without a reboot
  // (the next frame decides the family).
  RestartDetection();
}

void YFCoverUI::UpdateNoLinkReport(const uint32_t now_ticks, const systime_t probe_start) {
  // Only reported while bytes actually arrive, so a machine without any panel (or with the panel
  // unplugged) stays silent instead of logging "0 bytes received" forever. The first report comes
  // after a full interval, so a panel that is simply still handshaking does not trigger it.
  if (!rx_activity_ || ui_available_.load()) return;
  if (chVTTimeElapsedSinceX(probe_start) < TIME_MS2I(UNIDENTIFIED_LOG_MS)) return;
  if (last_no_link_log_ticks_ != 0 && !Elapsed(now_ticks, last_no_link_log_ticks_, UNIDENTIFIED_LOG_MS)) return;

  rx_activity_ = false;
  last_no_link_log_ticks_ = now_ticks;
  if (protocol_impl_ == nullptr) {
    ULOG_WARNING("YFCoverUI: no panel link (%lu bytes received, family not recognised)",
                 (unsigned long)rx_bytes_total_);
  } else {
    const char* type = (protocol_impl_->Type() == YFCoverUIProtocol::OEM) ? "OEM" : "OM";
    ULOG_WARNING("YFCoverUI: %s panel talking but no link (%lu bytes received)", type, (unsigned long)rx_bytes_total_);
  }
}

void YFCoverUI::FeedRx(const volatile uint8_t* data, size_t len) {
  if (len == 0) return;
  rx_bytes_total_ += static_cast<uint32_t>(len);
  rx_activity_ = true;  // there is something on the wire (see the "no panel link" report)
  // Each byte is read exactly once here, so dropping the volatile qualifier for the protocol
  // parser is fine.
  const uint8_t* bytes = const_cast<const uint8_t*>(data);

  if (debug_mask_.load() & static_cast<uint16_t>(Debug::RawRx)) DebugAppend(bytes, len);

  if (protocol_impl_ != nullptr) {
    protocol_impl_->OnRx(bytes, len);
    return;
  }

  // Panel family not known yet: hand the bytes to both implementations and take the one that
  // completes a valid frame first. The OM framing (COBS + CRC16) is the stronger signature, so it
  // is tried first; the OEM framing (55 AA + 8 bit sum) follows.
  quiet_since_ticks_ = chVTGetSystemTimeX();
  om_protocol_.OnRx(bytes, len);
  if (om_protocol_.HasSeenFrame()) {
    ActivateProtocol(&om_protocol_);
    return;
  }
  oem_protocol_.OnRx(bytes, len);
  if (oem_protocol_.HasSeenFrame()) ActivateProtocol(&oem_protocol_);
}

void YFCoverUI::DebugAppend(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (debug_len_ >= DEBUG_LINE_BYTES) DebugFlush(true);
    debug_buf_[debug_len_++] = data[i];
  }
}

void YFCoverUI::DebugFlush(const bool force) {
  if (debug_len_ == 0) return;
  if (!force && debug_len_ < DEBUG_LINE_BYTES) return;  // keep collecting

  char line[DEBUG_LINE_BYTES * 3 + 1];
  size_t pos = 0;
  for (size_t i = 0; i < debug_len_ && (pos + 3U) < sizeof(line); i++) {
    pos += static_cast<size_t>(snprintf(&line[pos], sizeof(line) - pos, "%02X ", debug_buf_[i]));
  }
  line[pos] = '\0';
  ULOG_INFO("YFCoverUI RX (%lu): %s", (unsigned long)rx_bytes_total_, line);
  debug_len_ = 0;
}

void YFCoverUI::SendRaw(const uint8_t* data, size_t len) {
  if (uart_ == nullptr || len == 0) return;
  size_t sent = len;
  // Bounded on purpose: an infinite timeout would wedge the comms thread (and with it the RX drain
  // and the panel watchdog) if the UART TX ever stalls. 20 ms is far more than the ~3.5 ms a 40 byte
  // frame needs at 115200 baud.
  uartSendFullTimeout(uart_, &sent, const_cast<uint8_t*>(data), TIME_MS2I(20));
}

}  // namespace xbot::driver::ui
