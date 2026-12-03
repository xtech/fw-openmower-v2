#include "input_service.hpp"

#include <ulog.h>

#include <drivers/input/gpio_input_driver.hpp>
#include <xbot-service/Lock.hpp>
#include <xbot-service/portable/system.hpp>
#ifdef DEBUG_BUILD
#include <drivers/input/simulated_input_driver.hpp>
#endif
#include <globals.hpp>
#include <json_stream.hpp>

using xbot::service::Lock;

struct input_config_json_data_t : public json_data_t {
  InputDriver* driver = nullptr;
  Input* current_input = nullptr;
  uint8_t next_idx = 0;

  // Redundancy group name→id mapping, built during config parse.
  etl::flat_map<etl::string<10>, uint8_t, InputService::MAX_REDUNDANCY_GROUPS> redundancy_group_map;
  uint8_t next_redundancy_group_id = 1;
};

bool InputService::OnRegisterInputConfigsChanged(const void* data, size_t length) {
  HeatshrinkDataSource source{static_cast<const uint8_t*>(data), length};
  Lock lk(&mutex_);

  inputs_configured_ = false;
  all_inputs_.clear();
  for (auto& driver : drivers_) {
    driver.second->ClearInputs();
  }
  num_active_lift_ = 0;
  num_active_collision_ = 0;

  // Reset redundancy group refcounts.
  for (auto& rc : redundancy_group_refcount_) rc = 0;

  // Add virtual inputs.
  lift_multiple_input_ = &all_inputs_.emplace_back();
  lift_multiple_input_->idx = Input::VIRTUAL;
  lift_multiple_input_->emergency_reason = EmergencyReason::LIFT_MULTIPLE | EmergencyReason::LATCH;
  lift_multiple_input_->emergency_delay_ms = LiftMultipleDelay.value;

  collision_multiple_input_ = &all_inputs_.emplace_back();
  collision_multiple_input_->idx = Input::VIRTUAL;
  collision_multiple_input_->emergency_reason = EmergencyReason::COLLISION_MULTIPLE | EmergencyReason::LATCH;
  collision_multiple_input_->emergency_delay_ms = CollisionMultipleDelay.value;

  input_config_json_data_t json_data;
  json_data.callback = etl::make_delegate<InputService, &InputService::InputConfigsJsonCallback>(*this);
  inputs_configured_ = ProcessJson(source, json_data);
  return inputs_configured_;
}

bool InputService::InputConfigsJsonCallback(lwjson_stream_parser_t* jsp, lwjson_stream_type_t type,
                                            void* data_voidptr) {
  auto* data = static_cast<input_config_json_data_t*>(data_voidptr);
  switch (jsp->stack_pos) {
    // Root
    case 0: JsonExpectTypeOrEnd(OBJECT); break;

    // Driver key
    case 1: {
      const char* driver = jsp->data.str.buff;
      if (strlen(driver) <= decltype(drivers_)::key_type::MAX_SIZE) {
        auto it = drivers_.find(driver);
        if (it == drivers_.end()) {
          // Unknown driver: warn once and skip its inputs, but keep parsing the
          // rest of the configuration instead of failing.
          ULOG_WARNING("Unknown input driver \"%s\", skipping its inputs", driver);
          data->driver = nullptr;
        } else {
          data->driver = it->second;
        }
      } else {
        ULOG_WARNING("Unknown input driver \"%s\", skipping its inputs", driver);
        data->driver = nullptr;
      }
      break;
    }

    // List of inputs per driver
    case 2: JsonExpectTypeOrEnd(ARRAY); break;

    // Start/end of one InputConfig
    case 3: {
      JsonExpectTypeOrEnd(OBJECT);
      // Skip inputs belonging to an unknown driver.
      if (data->driver == nullptr) {
        data->current_input = nullptr;
        break;
      }
      if (type == LWJSON_STREAM_TYPE_OBJECT) {
        if (all_inputs_.full()) {
          ULOG_ERROR("Too many inputs (max. %d)", all_inputs_.max_size() - NUM_VIRTUAL_INPUTS);
          return false;
        }
        data->current_input = &all_inputs_.emplace_back();
        data->current_input->idx = data->next_idx++;
        data->driver->AddInput(data->current_input);
      } else {
        // TODO: Give driver a chance to check completeness of the input?
        data->current_input = nullptr;
      }
      break;
    }

    // Value inside InputConfig (key in 4, value in 5)
    case 5: {
      // Skip values for inputs belonging to an unknown driver.
      if (data->current_input == nullptr) break;
      const char* key = jsp->stack[4].meta.name;
      if (strcmp(key, "invert") == 0) {
        return JsonGetBool(type, data->current_input->invert);
      } else if (strcmp(key, "redundancy_group") == 0) {
        JsonExpectType(STRING);
        if (jsp->data.str.buff_pos > 10) {
          ULOG_ERROR("Redundancy group name too long (max 10 chars)");
          return false;
        }
        etl::string<10> name = jsp->data.str.buff;
        auto it = data->redundancy_group_map.find(name);
        if (it == data->redundancy_group_map.end()) {
          if (data->next_redundancy_group_id > InputService::MAX_REDUNDANCY_GROUPS) {
            ULOG_ERROR("Too many redundancy groups (max. %d)", InputService::MAX_REDUNDANCY_GROUPS);
            return false;
          }
          uint8_t id = data->next_redundancy_group_id++;
          data->redundancy_group_map[name] = id;
          data->current_input->redundancy_group = id;
        } else {
          data->current_input->redundancy_group = it->second;
        }
        return true;
      } else if (strcmp(key, "emergency") == 0) {
        JsonExpectTypeOrEnd(OBJECT);
        if (type == LWJSON_STREAM_TYPE_OBJECT) {
          data->current_input->emergency_reason = EmergencyReason::LATCH;
        }
      } else if (!data->driver->OnInputConfigValue(jsp, key, type, *data->current_input)) {
        return false;
      }
      break;
    }

    // Value inside "emergency" (key in 6, value in 7)
    case 7: {
      // Skip values for inputs belonging to an unknown driver.
      if (data->current_input == nullptr) break;
      const char* parent_key = jsp->stack[4].meta.name;
      const char* key = jsp->stack[6].meta.name;
      if (strcmp(parent_key, "emergency") == 0) {
        if (strcmp(key, "reason") == 0) {
          JsonExpectType(STRING);
          const char* reason = jsp->data.str.buff;
          if (strcmp(reason, "stop") == 0) {
            data->current_input->emergency_reason |= EmergencyReason::STOP;
          } else if (strcmp(reason, "lift") == 0) {
            // A single sensor can only trigger a LIFT emergency.
            // It takes two or more "lift" sensors to cause a LIFT_MULTIPLE emergency.
            data->current_input->emergency_reason |= EmergencyReason::LIFT;
          } else if (strcmp(reason, "collision") == 0) {
            data->current_input->emergency_reason |= EmergencyReason::COLLISION;
          } else {
            ULOG_ERROR("Unknown emergency reason \"%s\"", reason);
            return false;
          }
          return true;
        } else if (strcmp(key, "delay") == 0) {
          return JsonGetNumber(jsp, type, data->current_input->emergency_delay_ms);
        } else if (strcmp(key, "latch") == 0) {
          if (type == LWJSON_STREAM_TYPE_FALSE) {
            data->current_input->emergency_reason &= ~EmergencyReason::LATCH;
            return true;
          } else if (type == LWJSON_STREAM_TYPE_TRUE) {
            return true;
          } else {
            ULOG_ERROR("Expected boolean");
            return false;
          }
        }
      }
      ULOG_ERROR("Unknown attribute \"%s.%s\"", parent_key, key);
      return false;
    }
  }
  return true;
}

bool InputService::OnStart() {
  // Start drivers.
  for (auto& driver : drivers_) {
    if (!driver.second->OnStart()) {
      ULOG_ERROR("Failed to start input driver \"%s\"", driver.first.c_str());
      return false;
    }
  }
  return true;
}

void InputService::OnStop() {
  // Stop drivers.
  for (auto& driver : drivers_) {
    driver.second->OnStop();
  }
}

uint32_t InputService::OnLoop(uint32_t, uint32_t) {
  eventmask_t events = chEvtGetAndClearEvents(Events::ids_to_mask({Events::GPIO_TRIGGERED}));
  if (events & EVENT_MASK(Events::GPIO_TRIGGERED)) {
    auto* gpio_driver = static_cast<GpioInputDriver*>(drivers_.find("gpio")->second);
    gpio_driver->tick();
  }
  return UINT32_MAX;
}

void InputService::SendStatus() {
  uint64_t active_inputs_mask = 0;
  {
    Lock lk(&mutex_);
    for (const auto& input : all_inputs_) {
      if (input.active && input.idx != Input::VIRTUAL) {
        active_inputs_mask |= 1 << input.idx;
      }
    }
  }

  SendActiveInputs(active_inputs_mask);
}

bool InputService::SendInputEventHelper(Input& input, InputEventType type) {
  uint8_t payload[2] = {input.idx, static_cast<uint8_t>(type)};
  return SendInputEvent(payload, 2);
}

bool InputService::UpdateInput(Input& input, bool active, uint32_t predate) {
  uint32_t duration = 0;
  {
    Lock lk(&mutex_);
    active = active != input.invert;
    if (input.active == active) return false;

    const uint32_t now = xbot::service::system::getTimeMicros() - predate;
    input.active = active;
    if (active) {
      input.active_since = now;
    } else {
      duration = now - input.active_since;
      if (input.emergency_reason != 0 && duration >= input.emergency_delay_ms * 1'000) {
        input.emergency_pending = true;
      }
    }
  }
  OnInputChanged(input, active, duration);
  chEvtBroadcastFlags(&mower_events, MowerEvents::INPUTS_CHANGED);
  return true;
}

void InputService::OnInputChanged(Input& input, const bool active, const uint32_t duration) {
  if (input.idx == Input::VIRTUAL) return;

  if ((input.emergency_reason & EmergencyReason::LIFT) != 0) {
    uint8_t group = input.redundancy_group;
    if (group == 0) {
      // No redundancy group: count input directly
      if (active)
        num_active_lift_++;
      else
        num_active_lift_--;
    } else {
      // Redundancy group: count the group as one lift, regardless of how many
      // members are active. Uses a refcount to handle multiple active members.
      uint8_t& rc = redundancy_group_refcount_[group];
      if (active) {
        if (rc == 0) num_active_lift_++;
        rc++;
      } else {
        rc--;
        if (rc == 0) num_active_lift_--;
      }
    }
    lift_multiple_input_->Update(num_active_lift_ >= 2);
  }

  if ((input.emergency_reason & EmergencyReason::COLLISION) != 0) {
    uint8_t num_active_collision = active ? ++num_active_collision_ : --num_active_collision_;
    collision_multiple_input_->Update(num_active_collision >= 2);
  }

  // TODO: This will be called in the middle of the driver's update loop.
  //       We might want to queue the raw changes and send them at a safe time.
  StartTransaction();
  if (active) {
    SendInputEventHelper(input, InputEventType::ACTIVE);
  } else {
    SendInputEventHelper(input, InputEventType::INACTIVE);
    if (duration >= LongPressTime.value * 1000) {
      SendInputEventHelper(input, InputEventType::LONG);
    } else if (duration >= DebounceTime.value * 1000) {
      // Note that debouncing works only one-way here.
      // If the input becomes inactive for just a nanosecond, it will interrupt the long press.
      SendInputEventHelper(input, InputEventType::SHORT);
    }
  }
  CommitTransaction();
}

void InputService::OnSimulatedInputsChanged([[maybe_unused]] const uint64_t& new_value) {
#ifdef DEBUG_BUILD
  auto* simulated_driver = static_cast<SimulatedInputDriver*>(drivers_.find("simulated")->second);
  simulated_driver->SetActiveInputs(new_value);
#endif
}

etl::pair<uint16_t, uint32_t> InputService::GetEmergencyReasons() {
  Lock lk(&mutex_);
  // An activation after an earlier clock sample would wrap the unsigned elapsed time.
  const uint32_t now = xbot::service::system::getTimeMicros();
  uint16_t reasons = 0;
  uint32_t block_time = UINT32_MAX;
  for (auto& input : all_inputs_) {
    if (input.emergency_reason == 0) continue;
    if (input.emergency_pending) {
      input.emergency_pending = false;
      reasons |= input.emergency_reason;
      block_time = 0;
    } else if (input.active && TimeoutReached(now - input.active_since, input.emergency_delay_ms * 1'000, block_time)) {
      reasons |= input.emergency_reason;
    }
  }
  return {reasons, block_time};
}
