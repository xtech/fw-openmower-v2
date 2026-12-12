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
  assert(std::fabs(before - 0.9383f) < 0.001f);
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
  assert(std::fabs(service.GetBatteryPercent() - 0.455f) < 0.001f);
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

int main() {
  testBatteryRecovery();
  testCacheAfterReset();
}
