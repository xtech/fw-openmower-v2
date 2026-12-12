// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cmath>
#include <drivers/charger/bq_2576/bq_2576.hpp>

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

int main() {
  testCacheAfterReset();
}
