#pragma once
#include <etl/algorithm.h>
#include <etl/delegate.h>

#include "ch.h"
#define XBOT_FUNCTION_FOR_METHOD(type, method, instance) [this] { (instance->*method)(); }
#define ULOG_ARG_INFO(...) ((void)0)
#define ULOG_ARG_WARNING(...) ((void)0)
#define ULOG_ARG_ERROR(...) ((void)0)

namespace xbot::service {
struct ServiceSchedule {
  template <typename Service>
  ServiceSchedule(Service& service, int, std::function<void()> tick) {
    service.publish = tick;
  }
};
struct Schedule {
  Schedule(std::function<void()>& callback, bool, int, std::function<void()> tick) {
    callback = tick;
  }
};
struct PowerServiceBase {
  PowerServiceBase(uint16_t, void*, size_t) {
  }
  std::function<void()> scheduler_;
  std::function<void()> publish;
  float sent_battery_percent = -1.0f;
  struct Flag {
    bool valid = false;
    bool value = false;
  } DangerouslyOverrideHardwareChargeCurrentLimit, LogDebug;
  struct Register {
    bool valid = false;
    float value = 0;
  } BatteryEmptyVoltage, ChargeVoltage, ChargeCurrent, PreChargeCurrent, TerminationCurrent, SystemCurrent;
  struct {
    bool valid = false;
    int value = 0;
  } ReChargeVoltage;
  virtual bool IsHealthy() = 0;
  virtual bool OnStart() = 0;
  virtual void OnChargingAllowedChanged(const uint8_t&) = 0;
  bool IsRunning() {
    return true;
  }
  void StartTransaction() {
    sent_battery_percent = -1.0f;
  }
  void CommitTransaction() {
  }
  void SendChargingStatus(const char*, size_t) {
  }
  void SendBatteryVoltage(float) {
  }
  void SendChargeVoltage(float) {
  }
  void SendChargeCurrent(float) {
  }
  void SendChargerEnabled(bool) {
  }
  void SendBatteryPercentage(float percent) {
    sent_battery_percent = percent;
  }
  void SendChargerInputCurrent(float) {
  }
  void SendBatteryVoltageADC(float) {
  }
  void SendChargeVoltageADC(float) {
  }
  void SendDCDCInputCurrent(float) {
  }
};
}  // namespace xbot::service
