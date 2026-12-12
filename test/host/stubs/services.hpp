#pragma once
#include <drivers/gps/gps_driver.h>

#include <HighLevelServiceBase.hpp>
#include <cmath>
#include <services/input_service/input_service.hpp>

inline InputService input_service{1};
enum class SoundId { VOLUME_UP, VOLUME_DOWN };
inline struct Sound {
  uint8_t volume = 50;
  uint8_t GetVolume() {
    return volume;
  }
  void RequestVolume(int n) {
    volume = n;
  }
  void PlayUiSound(SoundId) {
  }
} sound_service;
inline struct Gps {
  xbot::driver::gps::GpsDriver::GpsState state{};
  bool IsGpsStateValid() {
    return false;
  }
  const auto& GetGpsState() {
    return state;
  }
  auto GetGpsRtkMode() {
    return state.rtk_type;
  }
} gps_service;
inline struct Emergency {
  uint16_t GetEmergencyReasons() {
    return 0;
  }
} emergency_service;
inline struct High {
  HighLevelStatus GetStateId() {
    return HighLevelStatus::IDLE;
  }
} high_level_service;
inline struct Power {
  float GetBatteryVolts() {
    return 26;
  }
  float GetBatteryPercent() {
    return 0.6;
  }
  float GetAdapterVolts() {
    return 0;
  }
  float GetChargeCurrent() {
    return 0;
  }
} power_service;
