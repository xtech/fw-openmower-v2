//
// Created by clemens on 04.09.24.
//

#include "bq_2576.hpp"

#include <ulog.h>

#include <algorithm>
#include <limits>

#include "ch.h"
#include "hal.h"

namespace {

// VRECHG[1:0] of REG_Charger_Control, as a fraction of the VFB regulation voltage (BQ2576 datasheet).
constexpr float RECHARGE_FRACTIONS[] = {0.930f, 0.943f, 0.952f, 0.976f};

}  // namespace

bool BQ2576::init() {
  // A reset discards the previous configuration. A failed readback leaves that limit unknown.
  charge_voltage_ = std::numeric_limits<float>::quiet_NaN();
  recharge_fraction_ = std::numeric_limits<float>::quiet_NaN();
  uint8_t result = 0;

  bool readOk = readRegister(REG_PART_INFORMATION, result);
  if (!readOk) {
    ULOG_ERROR("Charger: Error reading PART_INFORMATION");
  }
  bool charger_connected = readOk && (result & 0b01111000) == 0b010000;
  if (!charger_connected) {
    ULOG_ERROR("Charger: Invalid Response (charger_connected)");
  }
  bool success = charger_connected;

  // Reset the charger settings
  {
    bool writeOk = writeRegister8(REG_Power_Path_and_Reverse_Mode_Control, 0b10100000);
    if (!writeOk) {
      ULOG_ERROR("Charger: Error writing Power_Path_and_Reverse_Mode_Control");
      return false;
    }
  }

  // Wait for reset done
  bool reset_done;
  do {
    // Wait 100ms
    chThdSleep(TIME_MS2I(100));
    readOk = readRegister(REG_Power_Path_and_Reverse_Mode_Control, result);
    if (!readOk) {
      ULOG_ERROR("Charger: Error reading Power_Path_and_Reverse_Mode_Control");
      return false;
    }
    reset_done = (result & 0b1000000) == 0;
  } while (!reset_done);

  // Disable PFM
  success &= writeRegister8(REG_Power_Path_and_Reverse_Mode_Control, 0);
  if (!success) {
    ULOG_ERROR("Charger: Error writing Power_Path_and_Reverse_Mode_Control [2]");
  }

  // Enable automatic ADC sampling
  success &= writeRegister8(REG_ADC_Control, 0b10000000);
  if (!success) {
    ULOG_ERROR("Charger: Error writing ADC_Control");
  }

  // Read back the two voltage limits this driver keeps cached: the board may strap them by pin
  // instead of programming them over I2C (our YardForce carrier does), so they are only known after
  // the chip has reset to its defaults - and they are configuration, no need to poll them.
  if (!readChargeVoltageTarget(charge_voltage_)) {
    ULOG_ERROR("Charger: Error reading Charge_Voltage_Limit");
  }

  // The watchdog write restores the retained VRECHG bits. Read the threshold after that write.
  resetWatchdog();
  if (!readReChargeFraction(recharge_fraction_)) {
    ULOG_ERROR("Charger: Error reading recharge threshold");
  }

  return success;
}

bool BQ2576::setTsEnabled(bool enabled) {
  uint8_t val;
  if (!readRegister(REG_TS_Charging_Region_Behavior_Control, val)) return false;
  if (enabled) {
    val |= 1;
  } else {
    val &= 0xFE;
  }
  return writeRegister8(REG_TS_Charging_Region_Behavior_Control, val);
}

uint8_t BQ2576::readFaults() {
  uint8_t result = 0;

  readRegister(REG_Fault_Status, result);
  return result;
}

bool BQ2576::readRegister(uint8_t reg, uint8_t& result) {
  if (i2c_driver_ == nullptr) {
    return false;
  }
  i2cAcquireBus(i2c_driver_);
  bool ok = i2cTransmitChecked(DEVICE_ADDRESS, &reg, sizeof(reg), &result, sizeof(result)) == MSG_OK;
  i2cReleaseBus(i2c_driver_);
  return ok;
}

bool BQ2576::readAdapterCurrent(float& result) {
  if (r_ac_sense_ <= 0.0f) {
    // Without Rac_sense Iac_adc reading is useless
    result = std::numeric_limits<float>::quiet_NaN();
    return true;
  }

  uint16_t raw_result = 0;
  if (!readRegister(REG_IAC_ADC, raw_result)) return false;

  // - 2mΩ RAC_SNS = 2mA per LSB
  // - LSB size scales inversely with RAC_SNS: lsb_size = 0.002f * (0.002f / r_ac_sense_)
  // - Current = raw_value * lsb_size
  result = static_cast<int16_t>(raw_result) * 0.000004f / r_ac_sense_;

  return true;
}

bool BQ2576::readChargeCurrent(float& result) {
  uint16_t raw_result = 0;
  if (!readRegister(REG_IBAT_ADC, raw_result)) return false;

  result = static_cast<int16_t>(raw_result) * 2.0f / 1000.0f;

  return true;
}

bool BQ2576::readRegister(uint8_t reg, uint16_t& result) {
  if (i2c_driver_ == nullptr) {
    return false;
  }

  i2cAcquireBus(i2c_driver_);
  bool ok = i2cTransmitChecked(DEVICE_ADDRESS, &reg, sizeof(reg), reinterpret_cast<uint8_t*>(&result),
                               sizeof(result)) == MSG_OK;
  i2cReleaseBus(i2c_driver_);
  return ok;
}

bool BQ2576::writeRegister8(uint8_t reg, uint8_t value) {
  if (i2c_driver_ == nullptr) {
    return false;
  }

  uint8_t payload[2] = {reg, value};
  i2cAcquireBus(i2c_driver_);
  bool ok = i2cTransmitChecked(DEVICE_ADDRESS, payload, sizeof(payload), nullptr, 0) == MSG_OK;
  i2cReleaseBus(i2c_driver_);
  return ok;
}

bool BQ2576::writeRegister16(uint8_t reg, uint16_t value) {
  if (i2c_driver_ == nullptr) {
    return false;
  }

  const auto ptr = reinterpret_cast<uint8_t*>(&value);
  uint8_t payload[3] = {reg, ptr[0], ptr[1]};
  i2cAcquireBus(i2c_driver_);
  bool ok = i2cTransmitChecked(DEVICE_ADDRESS, payload, sizeof(payload), nullptr, 0) == MSG_OK;
  i2cReleaseBus(i2c_driver_);
  return ok;
}

bool BQ2576::readAdapterVoltage(float& result) {
  uint16_t raw_result = 0;
  if (!readRegister(REG_VAC_ADC, raw_result)) return false;

  // raw result is in 2mV steps
  result = static_cast<int16_t>(raw_result) * 2.0f / 1000.0f;

  return true;
}

bool BQ2576::readBatteryVoltage(float& result) {
  uint16_t raw_result = 0;
  if (!readRegister(REG_VBAT_ADC, raw_result)) return false;

  // raw result is in 2mV steps
  result = static_cast<int16_t>(raw_result) * 2.0f / 1000.0f;

  return true;
}

bool BQ2576::setChargingVoltage(float voltage_v) {
  if (vfb_ratio_ <= 0.0f) return false;

  float vfb_mv = voltage_v * 1000.0f * vfb_ratio_;
  vfb_mv = std::max(1504.0f, std::min(1566.0f, vfb_mv));  // Clamp to 1504mV - 1566mV
  uint16_t reg_val = static_cast<uint16_t>((vfb_mv - 1504.0f) / 2.0f);
  reg_val &= 0b11111;  // Mask [4:0]

  if (!writeRegister16(REG_Charge_Voltage_Limit, reg_val)) return false;
  charge_voltage_ = (1504.0f + 2.0f * reg_val) / (1000.0f * vfb_ratio_);
  return true;
}

bool BQ2576::resetWatchdog() {
  return writeRegister8(REG_Charger_Control, charger_control_reg_ | (1 << 5));  // Set WD_RST
}

bool BQ2576::setReChargeVoltage(ReChargeVoltage recharge_voltage) {
  const uint8_t index = static_cast<uint8_t>(recharge_voltage) & 0x03;
  const uint8_t value = (charger_control_reg_ & 0b00111111) | (index << 6);
  if (!writeRegister8(REG_Charger_Control, value)) return false;
  charger_control_reg_ = value;
  recharge_fraction_ = RECHARGE_FRACTIONS[index];
  return true;
}

bool BQ2576::getChargerStatus(uint8_t& status1, uint8_t& status2, uint8_t& status3) {
  bool success = true;
  success &= readRegister(REG_Charger_Status_1, status1);
  success &= readRegister(REG_Charger_Status_2, status2);
  success &= readRegister(REG_Charger_Status_3, status3);
  return success;
}

bool BQ2576::getChargerFlags(uint8_t& flags1, uint8_t& flags2, uint8_t& flags3) {
  bool success = true;
  success &= readRegister(REG_Charger_Flag_1, flags1);
  success &= readRegister(REG_Charger_Flag_2, flags2);
  success &= readRegister(REG_Charger_Flag_3, flags3);
  return success;
}

bool BQ2576::readVFB(float& result) {
  uint16_t raw_result = 0;
  if (!readRegister(REG_VFB_ADC, raw_result)) return false;

  // raw result is in 1mV steps
  result = raw_result / 1000.0f;

  return true;
}

bool BQ2576::setChargingCurrent(float current_amps, bool overwrite_hardware_limit) {
  uint8_t pin_ctl_value;
  if (!readRegister(REG_Pin_Control, pin_ctl_value)) {
    return false;
  }

  if (overwrite_hardware_limit) {
    // Force EN_ICHG_PIN bit low
    pin_ctl_value &= 0b01111111;
  } else {
    // Force EN_ICHG_PIN bit high
    pin_ctl_value |= 0b10000000;
  }
  // Set the pin
  if (!writeRegister8(REG_Pin_Control, pin_ctl_value)) return false;

  if (current_amps < 0.4f) current_amps = 0.4f;
  uint16_t value = static_cast<uint16_t>(current_amps * 1000.0f / 50.0f) << 2;
  return writeRegister16(REG_Charge_Current_Limit, value);
}

bool BQ2576::setAdapterCurrent(float current_amps) {
  if (r_ac_sense_ <= 0.0f) return false;  // Without Rac_sense we cannot use IAC_DPM limit

  current_amps = std::max(current_amps, 0.4f);  // Clamp to >= 0.4f

  // - 5mΩ RAC_SNS = 50mA per step
  // - Step size scales inversely with RAC_SNS: step_size = 0.05f * (0.005f / r_ac_sense_)
  // - Register value = i_ac_max / step_size, then << 2 for bit position
  uint16_t value = static_cast<uint16_t>(current_amps * 4000.0f * r_ac_sense_) << 2;

  return writeRegister16(REG_Adapter_Current_Limit, value);
}

bool BQ2576::setPreChargeCurrent(float current_amps) {
  if (current_amps < 0.250f) current_amps = 0.250f;
  uint16_t value = static_cast<uint16_t>(current_amps * 1000.0f / 50.0f) << 2;
  return writeRegister16(REG_Precharge_Current_Limit, value);
}

bool BQ2576::setTerminationCurrent(float current_amps) {
  // Lower values are not allowed
  if (current_amps < 0.250f) current_amps = 0.250f;
  uint16_t value = static_cast<uint16_t>(current_amps * 1000.0f / 50.0f) << 2;
  return writeRegister16(REG_Termination_Current_Limit, value);
}

CHARGER_STATUS BQ2576::getChargerStatus() {
  uint8_t status1, status2, status3;
  bool s = getChargerStatus(status1, status2, status3);

  if (!s) {
    return CHARGER_STATUS::COMMS_ERROR;
  }

  const auto faults = readFaults();

  if (faults) {
    ULOG_ERROR("BQ2576 Charger Fault detected: 0x%02X", faults);
    return CHARGER_STATUS::FAULT;
  }

  CHARGER_STATUS status;
  switch (status1 & 0b111) {
    case 0: status = CHARGER_STATUS::NOT_CHARGING; break;
    case 1: status = CHARGER_STATUS::TRICKLE; break;
    case 2: status = CHARGER_STATUS::PRE_CHARGE; break;
    case 3: status = CHARGER_STATUS::CC; break;
    case 4: status = CHARGER_STATUS::CV; break;
    case 5: status = CHARGER_STATUS::UNKNOWN; break;  // Reserved as per datasheet, not an error
    case 6: status = CHARGER_STATUS::TOP_OFF; break;
    case 7: status = CHARGER_STATUS::DONE; break;
    default: return CHARGER_STATUS::COMMS_ERROR;
  }

  // A charge cycle also "terminates" when the input disappears: the criterion is "battery above the
  // recharge threshold AND current below the termination current" (datasheet 8.3.4.4), and pulling
  // the dock drops the current to zero while the pack is still above it - so CHARGE_STAT latches
  // DONE although the pack is not full. PG_STAT (status2 bit 7, "input power good") comes from the
  // same register read as CHARGE_STAT: Without power good, that DONE is the end of the input,
  // not the end of the charge. Every consumer (sound, panel, high level) reads DONE as "fully charged",
  // so report it as "not charging".
  const bool power_good = (status2 & 0b10000000) != 0;
  if (status == CHARGER_STATUS::DONE && !power_good) {
    status = CHARGER_STATUS::NOT_CHARGING;
  }

  // Without a pack the charger flaps between an active phase and DONE (bulk capacitors
  // only). Report that as one clean status instead of letting every consumer see the
  // edges. A failed ADC read only skips this sample, the phase itself stays valid.
  float charge_current = 0.0f;
  if (readChargeCurrent(charge_current)) {
    const uint32_t now_ms = TIME_I2MS(chVTGetSystemTimeX());
    chMtxLock(&no_battery_mtx_);
    const bool no_battery = no_battery_detector_.update(status, charge_current, now_ms);
    chMtxUnlock(&no_battery_mtx_);
    if (no_battery) {
      return CHARGER_STATUS::NO_BATTERY;
    }
  }
  return status;
}

bool BQ2576::readChargeVoltageTarget(float& result) {
  uint16_t reg_val = 0;
  if (!readRegister(REG_Charge_Voltage_Limit, reg_val)) return false;

  // Same encoding setChargingVoltage() writes: 5 bits, FB voltage from 1504 mV in 2 mV steps.
  const float vfb_mv = 1504.0f + 2.0f * static_cast<float>(reg_val & 0b11111);
  result = vfb_mv / (1000.0f * vfb_ratio_);
  return true;
}

bool BQ2576::readReChargeFraction(float& fraction) {
  uint8_t reg = 0;
  if (!readRegister(REG_Charger_Control, reg)) return false;

  // VRECHG[1:0] = bits 7:6, the same encoding setReChargeVoltage() writes.
  fraction = RECHARGE_FRACTIONS[(reg >> 6) & 0x03];
  return true;
}
