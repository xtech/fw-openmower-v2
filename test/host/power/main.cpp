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
}

static void testBatteryRecovery() {
  I2CDriver bus;
  bus.registers[0x3d] = 0x10;
  BQ2576 charger(249000, 14040);
  charger.setI2C(&bus);
  PowerService service(1);
  service.SetDriver(&charger);
  service.BatteryEmptyVoltage = {true, 24.0f};
  const auto tick = [&] { service.scheduler_(); };
  tick();
  assert(service.IsHealthy() && std::isnan(service.GetBatteryPercent()));
  uint16_t vb = 13500;  // 27 V
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  const float before = service.GetBatteryPercent();
  assert(std::fabs(before - 0.9383f) < 0.001f);
  bus.failed_register = 0x33;
  for (int i = 0; i < 3; i++) {
    tick();
    assert(service.GetBatteryPercent() == before);
  }
  assert(!service.IsHealthy());
  // Reconfiguration with a different threshold cannot change an old measurement.
  service.BatteryEmptyVoltage.value = 25.0f;
  bus.failed_register = -1;
  tick();
  assert(service.IsHealthy() && service.GetBatteryPercent() == before);
  vb = 13000;  // 26 V
  memcpy(bus.registers + 0x33, &vb, sizeof(vb));
  tick();
  assert(std::fabs(service.GetBatteryPercent() - 0.455f) < 0.001f);
}

int main() {
  testBatteryRecovery();
  testCacheAfterReset();
}
