#include "../include/yardforce_robot.hpp"

#include <etl/array_view.h>
#include <hal.h>

#include <cmath>
#include <cstring>
#include <globals.hpp>
#include <services.hpp>

#include "../include/mower_esc_probe.hpp"

using namespace xbot::driver::yardforce;

template <typename MowerDriverT>
YardForceRobotT<MowerDriverT>::YardForceRobotT()
    : hardware_config(GetHardwareConfig(GetHardwareVersion(carrier_board_info))) {
}

template <typename MowerDriverT>
void YardForceRobotT<MowerDriverT>::InitPlatform() {
  this->InitMotors();
  charger_.setI2C(&I2CD1);
  power_service.SetDriver(&charger_);
  RegisterAdcSensors();

#if !STM32_UART_USE_UART7
#error STM32_UART_USE_UART7 must be enabled for the YF Cover UI to work
#endif
  input_service.RegisterInputDriver("yf_cover_ui", &yf_cover_ui_);
  yf_cover_ui_.Start(&UARTD7);

  // Enable aux power supply
  palSetLineMode(LINE_GPIO4, PAL_MODE_OUTPUT_PUSHPULL);
  palSetLine(LINE_GPIO4);
}

template <typename MowerDriverT>
bool YardForceRobotT<MowerDriverT>::BoardIsCompatible() {
  return (strncmp("hw-openmower-yardforce", carrier_board_info.board_id, sizeof(carrier_board_info.board_id)) == 0 &&
          carrier_board_info.version_major == 1) ||
         strncmp("hw-xbot-devkit", carrier_board_info.board_id, sizeof(carrier_board_info.board_id)) == 0;
}

template <typename MowerDriverT>
bool YardForceRobotT<MowerDriverT>::IsAutoDetected() {
  if (!BoardIsCompatible()) {
    return false;
  }

  // YardForce and YardForce-V4 share the same carrier board; the protocol of the mower ESC on
  // UARTD2 tells the variant. The probe result is cached, so the second variant's check is free.
  const xbot::driver::motor::MowerEscKind kind = xbot::driver::motor::ProbeMowerEscOnce(&UARTD2);
  if constexpr (std::is_same_v<MowerDriverT, xbot::driver::motor::YFR4escDriver>) {
    return kind == xbot::driver::motor::MowerEscKind::YFR4;
  } else {
    return kind == xbot::driver::motor::MowerEscKind::VESC;
  }
}

template <typename MowerDriverT>
void YardForceRobotT<MowerDriverT>::RegisterAdcSensors() {
  using namespace xbot::driver::adc1;

  // ADC is only available on carrier board v1.2.0 and later (see hardware config)
  const config::Adc* adc_scales = hardware_config.adc;
  if (adc_scales == nullptr) {
    return;
  }

  Init();
  Start();

  // V-Charge sensor (ADC_CHANNEL_IN15)
  static const Adc1Sensor v_charge_sensors[] = {{.channel = ADC_CHANNEL_IN15, .sample_rate = ADC_SMPR_SMP_16P5}};
  static adcsample_t v_charge_buffer[sizeof(v_charge_sensors) / sizeof(v_charge_sensors[0])];
  static Adc1ConversionGroup v_charge_cg = Adc1ConversionGroup::Create(
      Adc1ConversionId::V_CHARGER, etl::array_view<const Adc1Sensor>(v_charge_sensors), v_charge_buffer,
      Resolution::BITS_16, 0, 0,
      [](const Adc1ConversionGroup* self, float vref_voltage) -> float {
        if (self->user_data == nullptr) {
          return std::numeric_limits<float>::quiet_NaN();
        }
        const float scale_factor = *static_cast<const float*>(self->user_data);
        const auto& info = GetResolutionInfo(self->resolution);
        float voltage = info.RawToVoltage(self->sample_buffer[0], vref_voltage);
        return voltage * scale_factor;
      },
      &adc_scales->charger_voltage_scale_factor, adc_scales->charger_ema);
  RegisterConversionGroup(v_charge_cg);

  // V-Battery sensor (ADC_CHANNEL_IN16)
  static const Adc1Sensor v_battery_sensors[] = {{.channel = ADC_CHANNEL_IN16, .sample_rate = ADC_SMPR_SMP_16P5}};
  static adcsample_t v_battery_buffer[sizeof(v_battery_sensors) / sizeof(v_battery_sensors[0])];
  static Adc1ConversionGroup v_battery_cg = Adc1ConversionGroup::Create(
      Adc1ConversionId::V_BATTERY, etl::array_view<const Adc1Sensor>(v_battery_sensors), v_battery_buffer,
      Resolution::BITS_16, 0, 0,
      [](const Adc1ConversionGroup* self, float vref_voltage) -> float {
        if (self->user_data == nullptr) {
          return std::numeric_limits<float>::quiet_NaN();
        }
        const float scale_factor = *static_cast<const float*>(self->user_data);
        const auto& info = GetResolutionInfo(self->resolution);
        float voltage = info.RawToVoltage(self->sample_buffer[0], vref_voltage);
        return voltage * scale_factor;
      },
      &adc_scales->battery_voltage_scale_factor, adc_scales->battery_ema);
  RegisterConversionGroup(v_battery_cg);
}

// Both YardForce variants are selected at runtime, so both instantiations are compiled in.
template class YardForceRobotT<xbot::driver::motor::VescDriver>;
template class YardForceRobotT<xbot::driver::motor::YFR4escDriver>;
