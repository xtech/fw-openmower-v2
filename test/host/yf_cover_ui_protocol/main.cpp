// SPDX-License-Identifier: GPL-3.0-or-later
#include <cobs.h>
#include <etl/crc16_ccitt.h>

#include <algorithm>
#include <cassert>
#include <services.hpp>
#include <string>
#include <vector>
#include <xbot-service-interface/HeatshrinkEncode.hpp>

#include "drivers/input/gpio_input_driver.hpp"
#include "yf_cover_ui.hpp"

using namespace xbot::driver::ui;
using Bytes = std::vector<uint8_t>;
using Event = InputEventType;
using Events = std::vector<Event>;

uint32_t xbot::service::system::getTimeMicros() {
  return ticks * 100U;
}
void GpioInputDriver::tick() {
}

static Bytes oem(uint16_t id, const Bytes& payload = {}) {
  Bytes frame(6 + payload.size());
  OEMBuildFrame(frame.data(), id, payload.data(), payload.size());
  return frame;
}

static Bytes om(Bytes data) {
  etl::crc16_ccitt crc;
  crc.add(data.data(), data.data() + data.size());
  const auto value = crc.value();
  data.push_back(value);
  data.push_back(value >> 8);
  Bytes frame(data.size() + 2);
  const auto result = cobs_encode(frame.data(), frame.size() - 1, data.data(), data.size());
  assert(result.status == COBS_ENCODE_OK && result.out_len + 1 == frame.size());
  return frame;
}

static Bytes s1(bool pressed) {
  Bytes keys(13, 1);
  if (pressed) keys[1] = 0;
  return oem(0x5062, keys);
}

struct Panel {
  UARTDriver uart{};
  YFCoverUI driver;
  Input input{};

  Panel() {
    ticks = 1000;
    input_service.events.clear();
    driver.Start(&uart);
  }

  void bind(uint8_t channel) {
    input.idx = 1;
    input.yf_cover_ui.channel = channel;
    driver.AddInput(&input);
  }

  // Run the real driver loop until it blocks for more UART input.
  void step(uint32_t ms, const Bytes& bytes = {}) {
    struct NextWait {};
    bool delivered = false;
    wait_hook = [&]() -> eventmask_t {
      if (delivered) throw NextWait{};
      delivered = true;
      ticks += TIME_MS2I(ms);
      eventmask_t events = 0;
      for (auto byte : bytes) {
        uart.rx[uart.capacity - uart.buf.NDTR] = byte;
        if (--uart.buf.NDTR == 0) {
          uart.config->rxend_cb(&uart);
          events |= 1;
        }
        if (byte == 0) events |= 2;
      }
      return events;
    };
    try {
      run_thread();
    } catch (const NextWait&) {
    }
    wait_hook = {};
  }

  void delay(uint32_t ms) {
    while (ms >= 100) {
      step(100);
      ms -= 100;
    }
    if (ms) step(ms);
  }

  void link(bool sa = false) {
    uart.sent.clear();
    const std::string version = sa ? "RM ECOW_V1.01_2019(201127)" : "RM EC4_V1.00_2020(210629)";
    const auto report = oem(0xfffb, Bytes(version.begin(), version.end()));
    for (const auto& frame :
         {oem(0x4001, {0}), oem(0xffff), oem(0xfffe), oem(0xfffd, {uint8_t(sa ? 3 : 6)}), report, report})
      step(100, frame);
    assert(driver.IsAvailable());
    assert(uart.sent.at(0) == oem(0xffff));
    assert(uart.sent.at(1) == oem(0xfffe));
    assert(uart.sent.at(5) == oem(0x0000));
    assert(OEMFrameIdFrom(uart.sent.at(6).data() + 3) == (sa ? 0x508b : 0x508e));
  }
};

static void testPanelHandshake() {
  Panel panel;
  panel.bind(0x80 | 4);
  panel.link();
  panel.step(100, s1(true));
  panel.step(100, s1(false));
  assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::SHORT}));
  panel.delay(3100);
  assert(!panel.driver.IsAvailable());
  panel.link(true);
}

static void testPressTiming() {
  for (auto ms : {0, 1, 9, 10, 491, 499, 500, 501}) {
    Panel panel;
    panel.bind(0x80 | 4);
    panel.step(1, s1(true));
    panel.step(ms, s1(false));
    Events expected{Event::ACTIVE, Event::INACTIVE};
    if (ms >= 10) expected.push_back(ms >= 500 ? Event::LONG : Event::SHORT);
    assert(input_service.events == expected);
  }

  for (uint8_t duration : {0, 1, 2}) {
    Panel panel;
    panel.bind(0x80 | 4);
    panel.step(1, om({0xb3, 4, 0, duration}));
    assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, duration ? Event::LONG : Event::SHORT}));
  }
}

static void testQuietDiscovery() {
  Panel panel;
  const auto request = om({0xb0, 0, 0, 0});
  panel.delay(4900);
  assert(panel.uart.sent.empty());
  panel.step(100);
  assert(panel.uart.sent == std::vector<Bytes>{request});
  assert(!panel.driver.IsAvailable());
  panel.delay(5000);
  assert(panel.uart.sent.size() == 2 && panel.uart.sent.back() == request);
  panel.step(10, om({0xb0, 0, 206, 0}));
  assert(panel.driver.IsAvailable());
  assert(panel.uart.sent.size() == 2);
  panel.delay(5300);
  assert(!panel.driver.IsAvailable());
  panel.uart.sent.clear();
  panel.delay(5000);
  assert(panel.uart.sent == std::vector<Bytes>{request});
  panel.step(10, om({0xb0, 0, 206, 0}));
  assert(panel.driver.IsAvailable());

  Panel active;
  for (int i = 0; i < 3; i++) {
    active.delay(3900);
    active.step(100, {0x55});
    assert(active.uart.sent.empty());
  }
  active.link();
  for (int i = 0; i < 6; i++) {
    active.delay(900);
    active.step(100, oem(0x501d));
  }
  assert(std::count(active.uart.sent.begin(), active.uart.sent.end(), request) == 0);
}

static void testCancelOnTimeout() {
  for (bool inverted : {false, true}) {
    Panel panel;
    panel.bind(0x80 | 4);
    panel.input.invert = inverted;
    input_service.DebounceTime.value = 0;
    panel.step(1, s1(true));
    if (inverted) panel.step(100, s1(false));
    assert(panel.input.IsActive());
    panel.delay(3000);
    assert(!panel.input.IsActive());
    assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE}));
    input_service.DebounceTime.value = 10;
  }
}

static void testSessionCleanup() {
  for (bool connected : {false, true}) {
    Panel panel;
    panel.bind(static_cast<uint8_t>(YFCoverUIChannel::STOP1));
    panel.input.emergency_reason = EmergencyReason::STOP | EmergencyReason::LATCH;
    if (connected) panel.step(1, om({0xb0, 0, 206, 0}));
    // A real release that has not been consumed by EmergencyService must survive the disconnect.
    panel.step(1, om({0xb4, 3}));
    panel.step(100, om({0xb4, 0}));
    panel.step(1, om({0xb4, 3}));
    panel.step(1, om({0xb5, 0, 0, 0, 0, 0, 1, 0, 0, 0}));
    assert(panel.driver.IsRainDetected() && panel.input.IsActive());
    input_service.events.clear();
    panel.delay(5400);
    assert(!panel.input.IsActive() && !panel.driver.IsRainDetected());
    assert(panel.input.GetAndClearPendingEmergency());
    assert(input_service.events == Events{Event::INACTIVE});
    panel.link();
    assert(!panel.input.IsActive());
  }
}

static void testLostLink() {
  Panel panel;
  panel.bind(0x80 | 4);
  panel.link();
  panel.step(100, s1(true));
  panel.uart.sent.clear();
  const auto ping = oem(0x4001, {0});
  panel.step(100, ping);
  assert(panel.driver.IsAvailable());
  assert(std::count(panel.uart.sent.begin(), panel.uart.sent.end(), oem(0xffff)) == 0);
  Bytes burst = oem(0xfffa);
  burst.insert(burst.end(), ping.begin(), ping.end());
  panel.step(100, burst);
  assert(!panel.driver.IsAvailable() && !panel.input.IsActive());
  assert(panel.uart.sent.back() == oem(0xffff));
  for (int i = 0; i < 12; i++) {
    panel.delay(900);
    panel.step(100, oem(0xfffa));
    panel.step(1, ping);
    assert(!panel.driver.IsAvailable());
  }
  assert(std::count(panel.uart.sent.begin(), panel.uart.sent.end(), oem(0xffff)) == 13);
  panel.link();
  panel.step(1, s1(false));
  assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE}));
  // Unknown traffic cannot keep a session alive.
  for (int i = 0; i < 3; i++) {
    panel.delay(900);
    panel.step(100, oem(0x5000));
  }
  assert(!panel.driver.IsAvailable());
}

int main() {
  testLostLink();
  testSessionCleanup();
  testCancelOnTimeout();
  testQuietDiscovery();
  testPressTiming();
  testPanelHandshake();
}
