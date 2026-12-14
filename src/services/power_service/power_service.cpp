//
// Created by clemens on 09.09.24.
//

#include "power_service.hpp"

#include <ulog.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <globals.hpp>

#include "board.h"
#include "drivers/adc/adc1.hpp"
#include "drivers/adc/adc3.hpp"
#include "i2c_utils.hpp"

using namespace xbot::driver;

// Static assertions to ensure ChargerDriver::ReChargeVoltage enum matches PowerService ReChargeVoltages enum
static_assert(static_cast<uint8_t>(ChargerDriver::ReChargeVoltage::PERCENT_93_0) == 0, "ReChargeVoltage enum mismatch");
static_assert(static_cast<uint8_t>(ChargerDriver::ReChargeVoltage::PERCENT_94_3) == 1, "ReChargeVoltage enum mismatch");
static_assert(static_cast<uint8_t>(ChargerDriver::ReChargeVoltage::PERCENT_95_2) == 2, "ReChargeVoltage enum mismatch");
static_assert(static_cast<uint8_t>(ChargerDriver::ReChargeVoltage::PERCENT_97_6) == 3, "ReChargeVoltage enum mismatch");

void PowerService::SetDriver(ChargerDriver* charger_driver) {
  charger_ = charger_driver;
}

bool PowerService::OnStart() {
  xbot::service::Lock lk{&mtx_};
  charger_configured_ = false;
  battery_percent_valid_ = false;
  if (DangerouslyOverrideHardwareChargeCurrentLimit.valid && DangerouslyOverrideHardwareChargeCurrentLimit.value) {
    ULOG_ARG_WARNING(
        &service_id_,
        "DangerouslyOverrideHardwareChargeCurrentLimit is set - hardware current limits will be bypassed!");
  }
  return true;
}

void PowerService::service_tick_() {
  xbot::service::Lock lk{&mtx_};
  // Send the sensor values
  StartTransaction();
  if (charger_configured_) {
    const char* status_text = ChargerDriver::statusToString(charger_status_);
    SendChargingStatus(status_text, strlen(status_text));
  } else {
    SendChargingStatus(CHARGE_STATUS_NOT_FOUND_STR, strlen(CHARGE_STATUS_NOT_FOUND_STR));
  }
  SendBatteryVoltage(battery_volts_);
  SendChargeVoltage(adapter_volts_);
  SendChargeCurrent(charge_current_);
  SendChargerEnabled(true);
  // The panel retains the last estimate. Send NaN to let ROS use an independent voltage during recovery.
  SendBatteryPercentage(battery_percent_valid_ ? battery_percent_ : std::numeric_limits<float>::quiet_NaN());
  SendChargerInputCurrent(adapter_current_);

  // ADC values
  SendBatteryVoltageADC(battery_volts_adc_);
  SendChargeVoltageADC(adapter_volts_adc_);
  SendDCDCInputCurrent(dcdc_current_);

  CommitTransaction();
}

void PowerService::driver_tick_() {
  update_charger_();
  read_adc_();

  if (charger_configured_ && power_management_callback_) {
    power_management_callback_();
  }
}

bool PowerService::update_battery_percent_() {
  if (robot == nullptr) return false;

  // The charger reports NO_BATTERY: no estimate for a pack that is not connected. The learned state
  // was dropped when the status was read (see update_charger_()).
  if (charger_status_ == CHARGER_STATUS::NO_BATTERY) return false;

  // Keep the last percentage when the ADC has no usable measurement.
  if (!std::isfinite(battery_volts_) || battery_volts_ <= 0.0f) return false;

  // Full = the voltage the pack is charged to. Until the first end of charge that is the charge
  // voltage limit, from then on the voltage the pack really reached - learned from the last sample
  // that was taken while the charger was still pushing current. The sample after DONE is already
  // relaxed, so a full pack would read less than 100 % from then on.
  const bool charging = charger_status_ == CHARGER_STATUS::TRICKLE || charger_status_ == CHARGER_STATUS::PRE_CHARGE ||
                        charger_status_ == CHARGER_STATUS::CC || charger_status_ == CHARGER_STATUS::CV ||
                        charger_status_ == CHARGER_STATUS::TOP_OFF;
  const bool done = charger_status_ == CHARGER_STATUS::DONE;
  if (charging) charging_volts_ = battery_volts_;
  if (done && !done_before_ && std::isfinite(charging_volts_)) {
    full_volts_ = charging_volts_;
    ULOG_ARG_INFO(&service_id_, "State of charge: full = %.3f V (learned at the end of charge)",
                  static_cast<double>(full_volts_));
  }
  // Re-armed as soon as the status leaves DONE, so every end of charge learns again
  done_before_ = done;

  float full = std::isfinite(full_volts_) ? full_volts_ : charger_->getChargeVoltageTarget();
  if (!std::isfinite(full) || full <= 0.0f) full = robot->Power_GetDefaultChargeVoltage();
  if (!std::isfinite(full) || full <= 0.0f) full = robot->Power_GetDefaultBatteryFullVoltage();

  // Empty = "0 %" of the pack; the high level may override it, else it is the robot's value.
  const float empty =
      BatteryEmptyVoltage.valid ? BatteryEmptyVoltage.value : robot->Power_GetDefaultBatteryEmptyVoltage();

  // Nothing plausible to divide by: keep the last value instead of publishing nonsense.
  if (!std::isfinite(full) || !std::isfinite(empty) || full <= empty) return false;

  // The bar and the "battery low" lamp only cover empty..full, so clamp there. Below empty is a real
  // 0 %, not "unknown" - negative only means "not measured yet".
  const float percent = (battery_volts_ - empty) / (full - empty);
  battery_percent_ = etl::max(0.0f, etl::min(1.0f, percent));

  // A pack that still takes current is not full: reserve 100 % for the end of charge, so the value
  // tells whether the charger is still working. It keeps climbing up to 99 %.
  if (!done) battery_percent_ = etl::min(battery_percent_, 0.99f);
  return true;
}

void PowerService::read_adc_() {
  xbot::service::Lock lk{&mtx_};

  // ADC-Accuracy Debugging:
  // adc1::DumpBenchmarkMeasurement(adc1::Adc1ConversionId::V_BATTERY, "V-BAT", 20, true);
  // adc1::DumpBenchmarkMeasurement(adc1::Adc1ConversionId::V_CHARGER, "V-CHG", 20, true);

  adapter_volts_adc_ = adc1::GetValueOrNaN(adc1::Adc1ConversionId::V_CHARGER, 100);
  battery_volts_adc_ = adc1::GetValueOrNaN(adc1::Adc1ConversionId::V_BATTERY, 100);
  dcdc_current_ = adc1::GetValueOrNaN(adc1::Adc1ConversionId::I_IN_DCDC, 100);

  // Debug: VREF monitoring every 2 seconds
  /*static uint32_t vref_debug_count = 0;
  if (++vref_debug_count % 2 == 0) {
    ULOG_INFO("adc-debug: VREF=%.4fV V-BAT=%.4f V-CHG=%.4f", adc3::GetLastVref(), battery_volts_adc_,
              adapter_volts_adc_);
  }*/
}

void PowerService::update_charger_() {
  if (charger_ == nullptr) {
    ULOG_ARG_ERROR(&service_id_, "Charger is null!");
    return;
  }

  if (!charger_configured_) {
    if (charger_->GetI2C() != nullptr) {
      // Read the levels with the bus mutex held: the charger/BMS drivers run
      // their recovery (which pulses SCL/SDA as GPIO) while holding that mutex,
      // so an unlocked read can observe our own unstick and postpone for no reason.
      I2CDriver* i2c = charger_->GetI2C();
      i2cAcquireBus(i2c);
      uint8_t scl = 1;
      uint8_t sda = 1;
      xbot::i2c::ReadBusLines(i2c, &scl, &sda);
      i2cReleaseBus(i2c);
      if ((scl == 0U) || (sda == 0U)) {
        // The bus is held low: nothing can be configured right now. Skip instead
        // of hammering it (and of resetting the chip) until the bus is idle.
        //
        // The levels tell which case this is:
        // SCL low = a slave is stretching the clock (nobody can clock that free, our unstick included),
        // SDA low = a slave is stuck mid-byte (the 9-clock unstick recovers that).
        ULOG_ARG_WARNING(&service_id_, "Charger init postponed - I2C bus is not idle (SCL/SDA=%u/%u)", (unsigned)scl,
                         (unsigned)sda);
        return;
      }
    }
    // charger not configured, configure it
    ULOG_ARG_INFO(&service_id_, "Charger (re-)init");
    if (charger_->init()) {
      // Set the currents low
      bool success = true;
      if (PreChargeCurrent.valid && PreChargeCurrent.value > 0) {
        LogDebugMessage("Setting PreCharge Current to %f A", PreChargeCurrent.value);
        success &= charger_->setPreChargeCurrent(PreChargeCurrent.value);
      } else {
        LogDebugMessage("Setting PreCharge Current to default %f A", robot->Power_GetDefaultPreChargeCurrent());
        success &= charger_->setPreChargeCurrent(robot->Power_GetDefaultPreChargeCurrent());
      }

      float software_charge_current = robot->Power_GetDefaultChargeCurrent();

      // Check, if the user has provided custom current. If so, use it
      if (ChargeCurrent.valid && ChargeCurrent.value > 0) {
        software_charge_current = ChargeCurrent.value;
      }

      // Check, if the user feels dangerous and allows higher charging currents
      bool override_limit =
          DangerouslyOverrideHardwareChargeCurrentLimit.valid && DangerouslyOverrideHardwareChargeCurrentLimit.value;

      if (!override_limit) {
        // Limit the current to the max value provided by the robot
        software_charge_current = std::min(robot->Power_GetMaxChargeCurrent(), software_charge_current);
      } else {
        LogDebugMessage("Overriding hardware charge current limit");
      }

      // Hardware resistor is the default setting when not using software-control.
      // It's a very conservative choice so that charging without firmware is safe.
      // Therefore, we set "overwrite_hardware_limit" to true here, so that we can go for a higher current.
      // On watchdog timeout, the charger will automatically switch to hardware resistor.
      LogDebugMessage("Setting Charge Current to %f A", software_charge_current);
      success &= charger_->setChargingCurrent(software_charge_current, true);

      if (ChargeVoltage.valid && ChargeVoltage.value > 0) {
        LogDebugMessage("Setting Charge Voltage to %f V", ChargeVoltage.value);
        success &= charger_->setChargingVoltage(ChargeVoltage.value);
      } else {
        // Only set a custom value, if the robot implementation provides one.
        if (robot->Power_GetDefaultChargeVoltage() > 0.0) {
          LogDebugMessage("Setting Charge Voltage to default %f V", robot->Power_GetDefaultChargeVoltage());
          success &= charger_->setChargingVoltage(robot->Power_GetDefaultChargeVoltage());
        } else {
          LogDebugMessage("Not setting Charge Voltage");
        }
      }
      if (TerminationCurrent.valid && TerminationCurrent.value > 0) {
        LogDebugMessage("Setting Termination Current to %f A", TerminationCurrent.value);
        success &= charger_->setTerminationCurrent(TerminationCurrent.value);
      } else {
        LogDebugMessage("Setting Termination Current to default %f A", robot->Power_GetDefaultTerminationCurrent());
        success &= charger_->setTerminationCurrent(robot->Power_GetDefaultTerminationCurrent());
      }
      if (ReChargeVoltage.valid) {
        LogDebugMessage("Setting ReCharge Voltage to %d", static_cast<int>(ReChargeVoltage.value));
        success &= charger_->setReChargeVoltage(static_cast<ChargerDriver::ReChargeVoltage>(ReChargeVoltage.value));
      } else {
        LogDebugMessage("Setting ReCharge Voltage to default");
        success &= charger_->setReChargeVoltage(robot->Power_GetDefaultReChargeVoltage());
      }

      // Disable temperature sense, the battery doesn't have it
      LogDebugMessage("Disabling temperature sense");
      success &= charger_->setTsEnabled(false);
      charger_configured_ = success;
    }

    if (charger_configured_) {
      ULOG_ARG_INFO(&service_id_, "Successfully Configured Charger");
    } else {
      ULOG_ARG_ERROR(&service_id_, "Unable to Configure Charger");
    }
  } else {
    xbot::service::Lock lk{&mtx_};
    // charger is configured, do monitoring
    bool success = true;
    {
      bool s = charger_->resetWatchdog();
      if (!s) {
        ULOG_ARG_WARNING(&service_id_, "Error Resetting Watchdog");
      }
      success &= s;
    }
    {
      bool s = charger_->readChargeCurrent(charge_current_);
      if (!s) {
        ULOG_ARG_WARNING(&service_id_, "Error Reading Charge Current");
      }
      success &= s;
    }
    // Read before the voltage: the state of charge needs this poll's charge phase (it reserves the
    // last percent for the end of charge and learns the end of charge voltage on the DONE edge).
    charger_status_ = charger_->getChargerStatus();

    // NO_BATTERY means the charger only sees its bulk capacitors: the cached levels and the learned
    // anchor describe a pack that is not there any more. It sounds like an unrealistic state, but is
    // easy to trigger by leaving the power switch off while powered from the dock. Drop the state
    // here and not in update_battery_percent_(): the voltage read can fail in the same poll.
    if (charger_status_ == CHARGER_STATUS::NO_BATTERY) {
      charging_volts_ = std::numeric_limits<float>::quiet_NaN();
      full_volts_ = std::numeric_limits<float>::quiet_NaN();
      done_before_ = false;
    }
    {
      float sample;
      const bool s = charger_->readBatteryVoltage(sample);
      if (s) {
        // Publish voltage and percentage from the same poll, under the same lock. A failed
        // read or charger re-init must never rescale the previous sample with different limits.
        battery_volts_ = sample;
        battery_percent_valid_ = update_battery_percent_();
      } else {
        ULOG_ARG_WARNING(&service_id_, "Error Reading Battery Voltage");
      }
      success &= s;
    }
    {
      bool s = charger_->readAdapterVoltage(adapter_volts_);
      if (!s) {
        ULOG_ARG_WARNING(&service_id_, "Error Reading Adapter Voltage");
      }
      success &= s;
    }
    {
      bool s = charger_->readAdapterCurrent(adapter_current_);
      if (!s) {
        ULOG_ARG_WARNING(&service_id_, "Error Reading Adapter Current");
      }
      success &= s;
    }

    if (!success || charger_status_ == CHARGER_STATUS::COMMS_ERROR) {
      battery_percent_valid_ = false;
      // Error during comms or watchdog timer expired.
      //
      // A re-init resets the charger IC and rewrites all of its registers
      // (BQ2576::init() writes the reset bit), so tolerate a few consecutive
      // failed polls before doing that.
      charger_fail_ticks_++;
      if (charger_fail_ticks_ < xbot::i2c::kChargerFailTicksBeforeReinit) {
        ULOG_ARG_WARNING(&service_id_, "Charger comms failed %u time(s) in a row - keeping config (re-init at %u)",
                         (unsigned)charger_fail_ticks_, (unsigned)xbot::i2c::kChargerFailTicksBeforeReinit);
        return;
      }
      // Decide to reconfigure now and clear the configured gate *before* the bus check: IsHealthy()
      ULOG_ARG_ERROR(&service_id_, "Error during charging comms (%u failed ticks in a row) - reconfiguring",
                     (unsigned)charger_fail_ticks_);
      charger_configured_ = false;
      charger_fail_ticks_ = 0;
      if (charger_->GetI2C() != nullptr) {
        I2CDriver* i2c = charger_->GetI2C();
        i2cAcquireBus(i2c);
        uint8_t scl = 1;
        uint8_t sda = 1;
        xbot::i2c::ReadBusLines(i2c, &scl, &sda);
        i2cReleaseBus(i2c);
        if ((scl == 0U) || (sda == 0U)) {
          // The bus is held low: the charger cannot answer anyway, and
          // re-initialising it would just add (failing) traffic while the bus is
          // down - postpone the physical re-init until the bus is idle again.
          ULOG_ARG_WARNING(&service_id_, "Charger re-init postponed - I2C bus is not idle (SCL/SDA=%u/%u)",
                           (unsigned)scl, (unsigned)sda);
          return;
        }
      }
    } else {
      charger_fail_ticks_ = 0;
      if (battery_volts_ < robot->Power_GetAbsoluteMinVoltage()) {
        critical_count_++;
        if (critical_count_ > 10) {
          palClearLine(LINE_HIGH_LEVEL_GLOBAL_EN);
        }
      } else {
        critical_count_ = 0;
        palSetLine(LINE_HIGH_LEVEL_GLOBAL_EN);
      }
    }
  }
}

void PowerService::OnChargingAllowedChanged(const uint8_t& new_value) {
  (void)new_value;
}
