#include "input_driver.hpp"

#include "services.hpp"

namespace xbot::driver::input {

bool Input::Update(bool new_active, uint32_t predate) {
  return input_service.UpdateInput(*this, new_active, predate);
}

void Input::InjectPress(bool long_press) {
  InjectPress(input_service.GetPressDelay(long_press));
}

void Input::InjectPress(uint32_t duration) {
  Update(true, duration);
  Update(false);
}

void InputDriver::AddInput(Input* input) {
  if (inputs_head_ == nullptr) {
    inputs_head_ = input;
  } else {
    Input* current = inputs_head_;
    while (current->next_for_driver_ != nullptr) {
      current = current->next_for_driver_;
    }
    current->next_for_driver_ = input;
  }
}

void InputDriver::ClearInputs() {
  inputs_head_ = nullptr;
}

}  // namespace xbot::driver::input
