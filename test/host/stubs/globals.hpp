#pragma once
#include "ch.h"
inline int mower_events;
namespace MowerEvents {
constexpr int INPUTS_CHANGED = 1;
}
inline struct Board { int version_major = 1, version_minor = 2; } carrier_board_info;
inline struct Robot {
  bool HasSound() {
    return true;
  }
} host_robot;
inline Robot* robot = &host_robot;
