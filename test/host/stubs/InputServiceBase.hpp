#pragma once
#include <etl/vector.h>

#include <vector>

#include "ch.h"

enum class InputEventType : uint8_t { ACTIVE, INACTIVE, SHORT, LONG };
namespace xbot::service {
#define XBOT_FUNCTION_FOR_METHOD(...) nullptr
struct ServiceSchedule {
  template <typename... Args>
  explicit ServiceSchedule(Args&&...) {
  }
};
struct InputServiceBase {
  InputServiceBase(uint16_t, void*, size_t) {
  }
  struct Register {
    uint32_t value;
  };
  Register DebounceTime{10}, LongPressTime{500}, LiftMultipleDelay{0}, CollisionMultipleDelay{0};
  std::vector<InputEventType> events;
  uint64_t active_inputs = 0;
  bool SendInputEvent(uint8_t* p, size_t) {
    events.push_back(static_cast<InputEventType>(p[1]));
    return true;
  }
  void SendActiveInputs(uint64_t mask) {
    active_inputs = mask;
  }
  void StartTransaction() {
  }
  void CommitTransaction() {
  }
  bool IsRunning() {
    return true;
  }
  virtual bool IsHealthy() = 0;
  virtual bool OnRegisterInputConfigsChanged(const void*, size_t) = 0;
  virtual bool OnStart() = 0;
  virtual void OnStop() = 0;
  virtual uint32_t OnLoop(uint32_t, uint32_t) = 0;
  virtual void OnSimulatedInputsChanged(const uint64_t&) = 0;
  static bool TimeoutReached(uint32_t time, uint32_t delay, uint32_t&) {
    return time >= delay;
  }
  struct Events {
    enum { GPIO_TRIGGERED };
    static eventmask_t ids_to_mask(std::initializer_list<int>) {
      return 1;
    }
  };
};
}  // namespace xbot::service
