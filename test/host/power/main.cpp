// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cmath>
#include <drivers/charger/bq_2576/bq_2576.hpp>
#include <services/power_service/power_service.hpp>

static void testCacheAfterReset() {
  I2CDriver bus;
  bus.registers[0x3d] = 0x10;
  BQ2576 charger(249000, 14040);
  charger.setI2C(&bus);
  assert(charger.init());
  const float board_target = charger.getChargeVoltageTarget();
  assert(std::fabs(board_target - 28.841f) < 0.001f);
  assert(charger.setChargingVoltage(29.3f));
  assert(charger.getChargeVoltageTarget() > board_target);
  bus.failed_register = 0x00;
  assert(charger.init());
  assert(std::isnan(charger.getChargeVoltageTarget()));
  assert(!charger.setChargingVoltage(29.3f));
  assert(std::isnan(charger.getChargeVoltageTarget()));

  bus.failed_register = 0x17;
  assert(charger.init());
  assert(charger.getChargeVoltageTarget() == board_target);
  assert(std::isnan(charger.getReChargeFraction()));
  assert(!charger.setReChargeVoltage(ChargerDriver::ReChargeVoltage::PERCENT_94_3));
  assert(std::isnan(charger.getReChargeFraction()));
  bus.failed_register = -1;
  assert(charger.setReChargeVoltage(ChargerDriver::ReChargeVoltage::PERCENT_94_3));
  assert(charger.getReChargeFraction() == 0.943f);

  // Reset defaults to 95.2%, then the watchdog write restores the retained 94.3% setting.
  assert(charger.init());
  assert((bus.registers[0x17] >> 6) == static_cast<uint8_t>(ChargerDriver::ReChargeVoltage::PERCENT_94_3));
  assert(charger.getReChargeFraction() == 0.943f);
}

static void testBatteryRecovery() {
  I2CDriver bus;
  bus.registers[0x3d] = 0x10;
  BQ2576 charger(249000, 14040);
  charger.setI2C(&bus);
  PowerService service(1);
  service.SetDriver(&charger);
  service.BatteryEmptyVoltage = {true, 24.0f};
  const auto tick = [&] {
    service.scheduler_();
    service.publish();
  };
  tick();
  assert(service.IsHealthy() && std::isnan(service.GetBatteryPercent()));
  assert(std::isnan(service.sent_battery_percent));
  uint16_t vb = 13500;  // 27 V
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  const float before = service.GetBatteryPercent();
  assert(std::fabs(before - 0.6197f) < 0.001f);  // (27 - 24) / (28.841 - 24)
  assert(service.sent_battery_percent == before);
  // A voltage read can fail while the charger status register still reads normally.
  bus.failed_register = 0x33;
  for (int i = 0; i < 3; i++) {
    tick();
    assert(service.GetBatteryPercent() == before);
    assert(std::isnan(service.sent_battery_percent));
  }
  assert(!service.IsHealthy());
  // Reconfiguration with a different threshold cannot change an old measurement.
  service.BatteryEmptyVoltage.value = 25.0f;
  bus.failed_register = -1;
  tick();
  assert(service.IsHealthy() && service.GetBatteryPercent() == before);
  assert(std::isnan(service.sent_battery_percent));
  vb = 13000;  // 26 V
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  assert(std::fabs(service.GetBatteryPercent() - 0.2604f) < 0.001f);  // (26 - 25) / (28.841 - 25)
  assert(service.sent_battery_percent == service.GetBatteryPercent());

  bus.failed_register = 0x21;  // Charger status register
  tick();
  assert(std::isnan(service.sent_battery_percent));
  bus.failed_register = -1;
  vb = 12500;  // 25 V is a valid 0% with the new threshold.
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  assert(service.sent_battery_percent == 0.0f);
  service.BatteryEmptyVoltage.value = 30.0f;  // Empty above full
  tick();
  assert(std::isnan(service.sent_battery_percent));
  service.BatteryEmptyVoltage.value = 25.0f;
  vb = 0;
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  assert(std::isnan(service.sent_battery_percent));

  // Restarting the service must not re-publish the retained panel value before the first poll.
  vb = 13500;
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  assert(service.sent_battery_percent > 0.0f);
  assert(static_cast<PowerServiceBase&>(service).OnStart());
  service.publish();
  assert(std::isnan(service.sent_battery_percent));
  tick();
  assert(std::isnan(service.sent_battery_percent));
  tick();
  assert(service.sent_battery_percent > 0.0f);
}

// The state of charge climbs while charging and keeps 100 % for the end of charge. The anchor is
// learned there: the last sample the charger pushed current into the pack is the "full" voltage,
// because the sample after DONE is already relaxed.
static void testLearnEndOfCharge() {
  I2CDriver bus;
  bus.registers[0x3d] = 0x10;
  bus.registers[0x22] = 0x80;  // PG: only a DONE with input power is the end of a charge
  BQ2576 charger(249000, 14040);
  charger.setI2C(&bus);
  PowerService service(1);
  service.SetDriver(&charger);
  service.BatteryEmptyVoltage = {true, 24.0f};
  const auto sample = [&](const uint8_t phase, const uint16_t adc) {  // adc: VBAT register, 2 mV/LSB
    bus.registers[0x21] = phase;
    memcpy(bus.registers + 0x33, &adc, sizeof(adc));
    service.scheduler_();
    service.publish();
    return service.GetBatteryPercent();
  };

  service.scheduler_();  // Configures the charger; the charge voltage limit stays at 28.841 V.
  service.publish();
  assert(std::isnan(service.GetBatteryPercent()));

  // Constant current: the charge voltage limit is the anchor, so the value climbs with the pack and
  // 100 % stays out of reach. 28.6 V -> (28.6 - 24) / (28.841 - 24).
  assert(std::fabs(sample(3, 14300) - 0.94980f) < 0.0005f);  // CC
  // CV at 28.8 V would be 99.4 %: the last percent is reserved for the end of charge.
  assert(std::fabs(sample(4, 14400) - 0.99f) < 1e-6f);  // CV
  // End of charge. The pack sags to 28.7 V, the anchor becomes the last loaded sample (28.8 V).
  assert(std::fabs(sample(7, 14350) - 0.97917f) < 0.0005f);  // DONE
  assert(std::fabs(sample(7, 14250) - 0.93750f) < 0.0005f);  // Further sag: no second learning.
  assert(std::fabs(sample(0, 14250) - 0.93750f) < 0.0005f);  // Idle after the charge.

  // A new cycle starts from the learned anchor and learns its own end of charge: this one ends a
  // little lower, and the anchor follows (proven by the idle sample afterwards).
  assert(std::fabs(sample(3, 13800) - 0.75000f) < 0.0005f);  // CC at the recharge threshold
  assert(std::fabs(sample(4, 14350) - 0.97917f) < 0.0005f);  // CV, 28.7 V of the 28.8 V anchor
  assert(std::fabs(sample(7, 14350) - 1.0f) < 0.0005f);      // DONE at 28.7 V: 100 %, anchor 28.7 V
  assert(std::fabs(sample(0, 14250) - 0.95745f) < 0.0005f);  // Idle at 28.5 V: (28.5-24)/(28.7-24)
}

// NO_BATTERY means the charger only sees its bulk capacitors. The flap that precedes the detection
// still reaches the service as real CC/DONE phases, so the cached levels and the learned anchor
// describe a pack that is not there any more - e.g. after a battery swap.
static void testNoBatteryForgetsAnchor() {
  I2CDriver bus;
  bus.registers[0x3d] = 0x10;
  bus.registers[0x22] = 0x80;  // PG
  BQ2576 charger(249000, 14040);
  charger.setI2C(&bus);
  PowerService service(1);
  service.SetDriver(&charger);
  service.BatteryEmptyVoltage = {true, 24.0f};
  ticks = 0;
  const auto sample = [&](const uint8_t phase, const uint16_t adc) {
    bus.registers[0x21] = phase;
    memcpy(bus.registers + 0x33, &adc, sizeof(adc));
    ticks += 1000;  // one poll per 100 ms
    service.scheduler_();
    service.publish();
    return service.GetBatteryPercent();
  };

  service.scheduler_();  // Configures the charger; the charge voltage limit stays at 28.841 V.
  service.publish();

  // A pack is charged and its anchor is learned (28.8 V).
  assert(std::fabs(sample(4, 14400) - 0.99f) < 1e-6f);       // CV
  assert(std::fabs(sample(7, 14350) - 0.97917f) < 0.0005f);  // DONE: anchor 28.8 V

  // The pack is removed: the charger flaps between CC and DONE on its bulk capacitors. The DONE of
  // that flap still learns the capacitor voltage (29.0 V) and the detector only reports NO_BATTERY
  // at the third edge - in a poll whose voltage read fails.
  sample(3, 14500);            // CC on the capacitors (edge 1)
  sample(7, 14500);            // DONE (edge 2): the anchor becomes the capacitor voltage
  bus.failed_register = 0x33;  // VBAT read fails
  sample(3, 14500);            // CC (edge 3): NO_BATTERY, but no voltage sample
  assert(service.GetChargerStatus() == CHARGER_STATUS::NO_BATTERY);
  ticks += 30000;  // 3 s pass before the next poll, which clears the detector
  bus.failed_register = -1;

  // A pack is back and charging: the estimate starts from the charge voltage limit again (28.841 V),
  // not from the capacitor voltage the flap cached.
  const float pct = sample(3, 14300);  // CC, 28.6 V
  assert(service.GetChargerStatus() == CHARGER_STATUS::CC);
  assert(std::fabs(pct - 0.95018f) < 0.001f);  // (28.6 - 24) / (28.841 - 24)
}

int main() {
  testBatteryRecovery();
  testCacheAfterReset();
  testLearnEndOfCharge();
  testNoBatteryForgetsAnchor();
}
