// SPDX-License-Identifier: GPL-3.0-or-later
#include <cobs.h>
#include <drivers/gps/nmea_gps_driver.h>
#include <drivers/gps/ublox_gps_driver.h>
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
  // Build the panel side independently so a firmware encoder change cannot mask a wire mismatch.
  assert(payload.size() <= OEM_FRAME_CAPACITY - 6);
  Bytes frame{0x55, 0xaa, static_cast<uint8_t>(payload.size() + 2), static_cast<uint8_t>(id >> 8),
              static_cast<uint8_t>(id)};
  for (auto byte : payload) frame.push_back(byte);
  uint8_t checksum = 0;
  for (auto byte : frame) checksum += byte;
  frame.push_back(checksum);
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

static Bytes versionReport(const std::string& version) {
  return oem(0xfffb, Bytes(version.begin(), version.end()));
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
    assert(driver.OnStart());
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

  void handshake(const std::string& version, uint8_t marker) {
    uart.sent.clear();
    const auto report = versionReport(version);
    for (const auto& frame : {oem(0x4001, {0}), oem(0xffff), oem(0xfffe), oem(0xfffd, {marker}), report, report})
      step(100, frame);
    assert(uart.sent.at(0) == oem(0xffff));
    assert(uart.sent.at(1) == oem(0xfffe));
    assert(uart.sent.at(5) == oem(0x0000));
  }

  void link(bool sa = false) {
    handshake(sa ? "RM ECOW_V1.01_2019(201127)" : "RM EC4_V1.00_2020(210629)", sa ? 3 : 6);
    assert(driver.IsAvailable());
    assert(OEMFrameIdFrom(uart.sent.at(6).data() + 3) == (sa ? 0x508b : 0x508e));
  }
};

static void testModelRequiresVersion() {
  Panel panel;
  panel.bind(0x80 | 4);
  const auto sa_s1 = oem(0x503d, {1, 1, 1, 1, 0, 1, 1, 1});
  const auto c500a_s1 = oem(0x5063, {1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1});
  for (const auto& keys : {s1(true), c500a_s1, sa_s1}) panel.step(100, keys);
  assert(!panel.driver.IsAvailable() && panel.uart.sent.empty());
  assert(input_service.events.empty());

  // An unknown panel may reuse any of the known key IDs.
  panel.handshake("UNKNOWN", 6);
  for (const auto& keys : {s1(true), c500a_s1, sa_s1}) panel.step(100, keys);
  assert(panel.uart.sent.size() == 6);  // Only the handshake replies.
  assert(input_service.events.empty());

  panel.delay(3100);
  panel.link(true);
  panel.step(100, c500a_s1);
  panel.step(100, oem(0x503d, {1, 1, 1, 1, 0}));  // Missing mapped keys.
  assert(input_service.events.empty());
  panel.step(100, sa_s1);
  assert(input_service.events == Events{Event::ACTIVE});
}

static void testPanelHandshake() {
  Panel panel;
  lwjson_stream_parser_t json{};
  strcpy(json.data.str.buff, "S1");
  assert(panel.driver.OnInputConfigValue(&json, "button_id", LWJSON_STREAM_TYPE_STRING, panel.input));
  panel.bind(panel.input.yf_cover_ui.channel);
  panel.link();
  panel.step(100, s1(true));
  panel.step(100, s1(false));
  assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::SHORT}));
  panel.delay(3100);
  assert(!panel.driver.IsAvailable());
  panel.link(true);
  panel.step(100, oem(0xfffa));
  input_service.events.clear();
  panel.step(100, om({0xb3, 4, 0, 0}));  // The same named S1 binding works after swapping to OM.
  assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::SHORT}));
}

static void testHandshakeOrder() {
  Panel panel;
  const auto report = versionReport("RM EC4_V1.00_2020(210629)");
  for (const auto& frame : {report, report, oem(0xffff), oem(0xfffe), oem(0xfffd, {6})}) panel.step(10, frame);
  assert(panel.uart.sent.empty() && !panel.driver.IsAvailable());

  const auto ping = oem(0x4001, {0});
  for (const auto& frame : {ping, oem(0xffff), ping, oem(0xfffe), oem(0xfffd, {6}), report, report})
    panel.step(10, frame);
  assert(panel.uart.sent == std::vector<Bytes>({oem(0xffff), oem(0xfffe), oem(0xffff)}));
  assert(!panel.driver.IsAvailable());
  for (const auto& frame : {oem(0xffff), oem(0xfffe), oem(0xfffd, {6}), report, report}) panel.step(10, frame);
  assert(panel.driver.IsAvailable());
  panel.uart.sent.clear();
  panel.step(100, versionReport("RM ECOW_V1.01_2019(201127)"));
  assert(OEMFrameIdFrom(panel.uart.sent.at(0).data() + 3) == 0x508e);  // Still the linked C500A.
}

static void testHandshakeRetry() {
  const auto report = versionReport("RM EC4_V1.00_2020(210629)");
  for (bool timeout : {false, true}) {
    Panel panel;
    panel.step(10, oem(0x4001, {0}));
    panel.uart.send_result = MSG_TIMEOUT;
    panel.step(10, oem(0xffff));
    panel.uart.send_result = MSG_OK;
    panel.step(10, oem(0xfffe));  // Failed link step must still be pending.
    assert(panel.uart.sent.size() == 2);
    for (const auto& frame : {oem(0xffff), oem(0xfffe), oem(0xfffd, {6}), report}) panel.step(10, frame);
    panel.uart.sent.clear();
    if (timeout)
      panel.uart.send_result = MSG_TIMEOUT;
    else
      panel.uart.send_limit = 5;  // A short write also fails, even with MSG_OK.
    panel.step(10, report);
    assert(!panel.driver.IsAvailable() && panel.uart.sent.size() == 1);
    panel.uart.send_result = MSG_OK;
    panel.uart.send_limit = SIZE_MAX;
    panel.step(10, report);
    assert(panel.uart.sent.at(1) == oem(0x0000));
    assert(panel.driver.IsAvailable());
  }
}

static void testKeyReplyLength() {
  for (uint16_t id : {0x5062, 0x5063, 0x503d}) {
    const bool sa = id == 0x503d;
    Panel panel;
    panel.bind(0x80 | 4);
    panel.link(sa);
    Bytes keys(sa ? 7 : 12, 1);  // All mapped positions, but the last wire byte is missing.
    keys[sa ? 4 : 1] = 0;
    panel.step(100, oem(id, keys));
    assert(input_service.events.empty());
    keys.push_back(1);
    panel.step(100, oem(id, keys));
    assert(panel.input.IsActive());
    for (int i = 0; i < 3; ++i) {
      panel.delay(900);
      panel.step(100, oem(id, Bytes(keys.size() - 1, 1)));
    }
    assert(!panel.driver.IsAvailable());
    assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE}));
  }
}

static void testInitialIdleLevel() {
  for (bool late_binding : {false, true}) {
    Panel panel;
    panel.link();
    const auto volume = sound_service.volume;
    if (late_binding) panel.step(100, s1(false));
    panel.input.invert = true;
    panel.bind(0x80 | 4);
    panel.step(100, s1(false));
    assert(panel.input.IsActive());
    panel.step(100, s1(false));
    assert(input_service.events == Events{Event::ACTIVE});
    assert(sound_service.volume == volume);
    panel.step(100, oem(0xfffa));
    panel.link();
    panel.step(100, s1(false));
    assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::ACTIVE}));
  }
}

static void testPressTiming() {
  for (auto ms : {0, 1, 9, 10, 491, 499, 500, 501}) {
    Panel panel;
    panel.bind(0x80 | 4);
    panel.link();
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

static void testOmSubscriptionRecovery() {
  const auto version = om({0xb0, 0, 206, 0});
  const auto poll = om({0xb0, 0, 0, 0});
  auto loseReply = [&](Panel& panel) {
    panel.step(10, version);
    panel.step(10, om({0xb6, 7, 100, 0}));  // LEDs, LLStatus and HLState every 100 ms.
    const auto updates = panel.uart.sent;
    assert(updates.size() == 3);
    panel.delay(5300);
    assert(!panel.driver.IsAvailable());
    panel.uart.sent.clear();
    return updates;
  };

  Panel same;
  ticks = UINT32_MAX - TIME_MS2I(6000);  // The tick counter wraps during discovery.
  const auto updates = loseReply(same);
  same.delay(5000);
  assert(same.uart.sent == std::vector<Bytes>{poll});
  same.uart.sent.clear();
  same.step(10, version);
  assert(same.driver.IsAvailable() && same.uart.sent == updates);
  same.uart.sent.clear();
  same.step(99);
  assert(same.uart.sent.empty());
  same.step(1);
  assert(same.uart.sent == updates);

  // A new firmware version or a second missed poll starts with the default LED topic.
  for (bool same_version : {false, true}) {
    Panel fresh;
    loseReply(fresh);
    fresh.delay(same_version ? 10000 : 5000);
    fresh.uart.sent.clear();
    fresh.step(10, same_version ? version : om({0xb0, 0, 200, 0}));
    fresh.delay(499);
    assert(fresh.uart.sent.empty());
    fresh.step(1);
    assert(fresh.uart.sent.size() == 1 && fresh.uart.sent.front().at(1) == 0xb2);
    fresh.delay(999);
    assert(fresh.uart.sent.size() == 1);
  }

  Panel changed;
  loseReply(changed);
  changed.step(10, om({0xb6, 4, 200, 0}));  // A fresh subscription takes precedence.
  changed.uart.sent.clear();
  changed.step(10, version);
  changed.delay(190);
  assert(changed.uart.sent.size() == 1 && changed.uart.sent.front().at(1) == 0x43);

  Panel swapped;
  loseReply(swapped);
  swapped.link();
  swapped.step(10, oem(0xfffa));
  swapped.uart.sent.clear();
  swapped.step(10, version);
  swapped.delay(200);
  assert(swapped.uart.sent.empty());  // An intervening OEM session discarded the OM subscription.
}

static void testCancelOnTimeout() {
  for (bool inverted : {false, true}) {
    Panel panel;
    panel.bind(0x80 | 4);
    panel.input.invert = inverted;
    panel.link();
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

static void testConfigReload() {
  Panel panel;
  panel.link();
  input_service.RegisterInputDriver("yf_cover_ui", &panel.driver);
  InputServiceBase& service = input_service;
  auto configure = [&](std::string json) {
    auto bytes = HeatshrinkEncode(reinterpret_cast<uint8_t*>(json.data()), json.size());
    assert(service.OnRegisterInputConfigsChanged(bytes.data(), bytes.size()));
    assert(service.OnStart());
    input_service.OnInputsChangedEvent();
  };
  configure(R"({"yf_cover_ui":[{"channel":"button","button_id":"S1"}]})");
  panel.step(100, s1(true));
  service.OnStop();
  input_service.OnInputsChangedEvent();
  assert(service.active_inputs == 0);
  assert(service.events == Events({Event::ACTIVE, Event::INACTIVE}));
  service.events.clear();

  // A press that began under the old binding must not trigger the new one.
  configure(R"({"yf_cover_ui":[{"channel":"button","button_id":"S2"},{"channel":"button","button_id":"S1"}]})");
  assert(service.active_inputs == 0);
  panel.step(100, s1(true));
  panel.step(600, s1(false));
  assert(service.events.empty());
  panel.step(100, s1(true));
  panel.step(100, s1(false));
  assert(service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::SHORT}));

  service.OnStop();
  service.events.clear();
  panel.step(10, s1(true));
  panel.delay(3100);
  assert(service.events.empty());
  panel.step(10, om({0xb4, 3}));
  configure(R"({"yf_cover_ui":[{"channel":"stop1"}]})");
  assert(service.active_inputs == 1);
  service.OnStop();
  input_service.OnInputsChangedEvent();
  assert(service.active_inputs == 0);
  assert(service.OnStart());
  input_service.OnInputsChangedEvent();
  assert(service.active_inputs == 1);
  service.OnStop();
}

static Bytes nmea(const std::string& body) {
  uint8_t checksum = 0;
  for (auto c : body) checksum ^= c;
  char suffix[8];
  snprintf(suffix, sizeof(suffix), "*%02X\r\n", checksum);
  const auto line = "$" + body + suffix;
  return Bytes(line.begin(), line.end());
}

static void testGpsQuality() {
  using namespace xbot::driver::gps;
  for (bool ubx : {false, true}) {
    UARTDriver uart{};
    UbxGpsDriver binary;
    NmeaGpsDriver text;
    gps_service.driver = ubx ? static_cast<GpsDriver*>(&binary) : &text;
    assert(gps_service.driver->StartDriver(&uart, 115200));
    auto run_gps = run_thread;
    auto receive = [&](const Bytes& data) {
      struct NextWait {};
      bool delivered = false;
      wait_hook = [&]() -> eventmask_t {
        if (delivered) throw NextWait{};
        delivered = true;
        assert(data.size() < uart.capacity);
        memset(uart.rx, 0, uart.capacity);
        std::copy(data.begin(), data.end(), uart.rx);
        uart.config->rxend_cb(&uart);
        return 1;
      };
      try {
        run_gps();
      } catch (const NextWait&) {
      }
      wait_hook = {};
    };

    Panel panel;
    panel.link();
    auto gpsBar = [&]() {
      panel.uart.sent.clear();
      panel.step(100, oem(0x501d));
      const auto& leds = panel.uart.sent.at(0);
      assert(OEMFrameIdFrom(leds.data() + 3) == 0x508e);
      return Bytes(leds.begin() + 9, leds.begin() + 13);
    };
    const Bytes unknown(4, 0x21);
    const Bytes half{0x10, 0x10, 0, 0};
    assert(gpsBar() == unknown);
    if (!ubx) {
      const auto pos = nmea("GPGGA,123519,4807.038,N,01131.000,E,4,08,0.9,545.4,M,46.9,M,,");
      const auto fix = nmea("GPGSA,A,3,04,05,,09,12,,,24,,,,,2.5,1.3,2.1");
      const auto accuracy = nmea("GPGST,123519.00,1.0,1.0,1.0,1.0,0.06,0.08,0.10");
      receive(pos);
      receive(fix);
      assert(gpsBar() == unknown);
      receive(accuracy);
      assert(gpsBar() == half);

      const auto float_pos = nmea("GPGGA,123519,4807.038,N,01131.000,E,5,08,0.9,545.4,M,46.9,M,,");
      receive(float_pos);
      assert(gpsBar() == unknown);
      receive(accuracy);
      assert(gpsBar() == Bytes(4, 0x20));
      receive(pos);
      receive(fix);
      assert(gpsBar() == unknown);
      receive(accuracy);
      receive(pos);  // Same RTK stage keeps the latest accuracy.
      assert(gpsBar() == half);

      ticks += TIME_MS2I(3000);
      const auto fix_ticks = ticks;
      receive(pos);
      receive(fix);
      assert(gpsBar() == unknown);
      receive(accuracy);
      assert(gpsBar() == half);
      ticks += TIME_MS2I(3000);
      receive(accuracy);
      assert(gpsBar() == unknown);
      ticks = fix_ticks;  // After wrap, fresh GST and GGA still need a new GSA.
      receive(accuracy);
      receive(pos);
      assert(gpsBar() == unknown);
      receive(fix);
      assert(gpsBar() == half);
    } else {
      auto nav = [&](bool valid) {
        UbxNavPvt pvt{};
        pvt.fixType = 3;
        pvt.flags = valid ? 0x83 : 0;
        pvt.hAcc = 100;
        Bytes buffer{0xb5, 0x62, 1, 7, sizeof(pvt), 0};
        const auto* data = reinterpret_cast<const uint8_t*>(&pvt);
        buffer.insert(buffer.end(), data, data + sizeof(pvt));
        uint8_t a = 0, b = 0;
        for (size_t i = 2; i < buffer.size(); ++i) {
          a += buffer[i];
          b += a;
        }
        buffer.push_back(a);
        buffer.push_back(b);
        receive(buffer);
      };
      ticks = UINT32_MAX - TIME_MS2I(50);
      nav(true);
      assert(gpsBar() == half);
      nav(false);
      assert(gpsBar() == unknown);
      nav(true);
      const auto solution_ticks = ticks;
      ticks += TIME_MS2I(3000);
      assert(gpsBar() == unknown);
      ticks = solution_ticks;  // The 32-bit clock reaches the same tick after a full wrap.
      assert(gpsBar() == unknown);
      nav(true);
      assert(gpsBar() == half);
    }
    gps_service.driver = nullptr;
  }
}

static void testOmButtonIds() {
  for (uint8_t id = 35; id <= 39; ++id) {
    Panel panel;
    lwjson_stream_parser_t json{};
    strcpy(json.data.prim.buff, std::to_string(id).c_str());
    assert(panel.driver.OnInputConfigValue(&json, "button_id", LWJSON_STREAM_TYPE_NUMBER, panel.input));
    assert(YFCoverUIChannelButtonId(panel.input.yf_cover_ui.channel) == id);
    panel.bind(panel.input.yf_cover_ui.channel);
    panel.step(1, om({0xb3, id, 0, 0}));
    assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::SHORT}));
  }
  Panel volume;
  volume.bind(0x80 | 8);
  const auto before = sound_service.volume;
  volume.step(1, om({0xb3, 8, 0, 0}));
  assert(sound_service.volume == before + 5);
  assert(input_service.events == Events({Event::ACTIVE, Event::INACTIVE, Event::SHORT}));
}

// The panels label their volume keys differently: MON/TUE on the calendar panels and the PRO, 4H/6H
// on the 9/11 key SA panels (see CoverUI/Firmware/CoverUI/YardForce/README.md, "Button usage").
static void testVolumeButtons() {
  sound_service.volume = 50;
  const auto om_step = [](const YFCoverUIButton button) {
    Panel panel;
    const int before = sound_service.volume;
    panel.step(1, om({0xb3, static_cast<uint8_t>(button), 0, 0}));
    return sound_service.volume - before;
  };
  assert(om_step(YFCoverUIButton::MON) == 5);
  assert(om_step(YFCoverUIButton::TUE) == -5);
  assert(om_step(YFCoverUIButton::H4) == 5);  // 4H = volume up on the SA panels
  assert(om_step(YFCoverUIButton::H6) == -5);

  // OEM SA panel: the key states carry 4H and 6H at positions 0 and 1.
  Panel sa;
  sa.link(true);
  const int before = sound_service.volume;
  sa.step(100, oem(0x503d, {0, 1, 1, 1, 1, 1, 1, 1}));  // 4H pressed
  assert(sound_service.volume == before + 5);
  sa.step(100, oem(0x503d, {1, 0, 1, 1, 1, 1, 1, 1}));  // 6H pressed
  assert(sound_service.volume == before);
}

static void testLegacyProtocolConfig() {
  Panel panel;
  InputService service(1);
  service.RegisterInputDriver("yf_cover_ui", &panel.driver);
  InputServiceBase& base = service;
  std::string json = R"({"yf_cover_ui":[{"id":"protocol","value":"om"},{"id":"hall_mux","value":"oem_idc"}]})";
  auto config = HeatshrinkEncode(reinterpret_cast<uint8_t*>(json.data()), json.size());
  assert(base.OnRegisterInputConfigsChanged(config.data(), config.size()));
  assert(base.OnStart());
  panel.link();  // OM in an old config must not prevent OEM discovery.
  base.OnStop();
}

int main() {
  testOmSubscriptionRecovery();
  testKeyReplyLength();
  testInitialIdleLevel();
  testHandshakeOrder();
  testHandshakeRetry();
  testModelRequiresVersion();
  testOmButtonIds();
  testVolumeButtons();
  testLegacyProtocolConfig();
  testGpsQuality();
  testConfigReload();
  testLostLink();
  testSessionCleanup();
  testCancelOnTimeout();
  testQuietDiscovery();
  testPressTiming();
  testPanelHandshake();
}
