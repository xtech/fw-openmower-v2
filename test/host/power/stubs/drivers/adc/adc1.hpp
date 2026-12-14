#pragma once
namespace xbot::driver::adc1 {
enum class Adc1ConversionId { V_CHARGER, V_BATTERY, I_IN_DCDC };
inline float GetValueOrNaN(Adc1ConversionId, int) {
  return NAN;
}
}  // namespace xbot::driver::adc1
