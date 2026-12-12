#pragma once
#include <cstdint>
namespace EmergencyReason {
enum Value : uint16_t {
  LATCH = 1 << 0,
  TIMEOUT_INPUTS = 1 << 1,
  STOP = 1 << 2,
  LIFT = 1 << 3,
  LIFT_MULTIPLE = 1 << 4,
  COLLISION = 1 << 5,
  COLLISION_MULTIPLE = 1 << 9,
  TIMEOUT_HIGH_LEVEL = 1 << 6,
  HIGH_LEVEL = 1 << 7,
  SERVICE_NOT_READY = 1 << 8,
  MOWER_RPM_TIMEOUT = 1 << 10,
  MOWER_RPM_LIMIT = 1 << 11,
  FIRMWARE_INCOMPATIBLE = 1 << 12,
};
};
