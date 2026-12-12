#pragma once
#include <drivers/charger/charger.hpp>
// YardForce defaults for a 7S pack.
inline struct Robot {
  float Power_GetDefaultBatteryEmptyVoltage() {
    return 23.1f;
  }
  float Power_GetDefaultBatteryFullVoltage() {
    return 29.4f;
  }
  float Power_GetDefaultChargeVoltage() {
    return -1.0f;
  }
  float Power_GetDefaultPreChargeCurrent() {
    return 0.250f;
  }
  float Power_GetDefaultTerminationCurrent() {
    return 0.250f;
  }
  float Power_GetDefaultChargeCurrent() {
    return 1.0f;
  }
  float Power_GetMaxChargeCurrent() {
    return 1.0f;
  }
  float Power_GetAbsoluteMinVoltage() {
    return 21.0f;
  }
  auto Power_GetDefaultReChargeVoltage() {
    return ChargerDriver::ReChargeVoltage::PERCENT_94_3;
  }
} yardforce;
inline Robot* robot = &yardforce;
