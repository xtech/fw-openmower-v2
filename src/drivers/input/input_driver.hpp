#ifndef INPUT_DRIVER_HPP
#define INPUT_DRIVER_HPP

#include <etl/atomic.h>
#include <etl/string.h>
#include <hal.h>
#include <lwjson/lwjson.h>

#include <xbot-service/portable/system.hpp>

#include "robots/include/sabo_common.hpp"

namespace xbot::driver::input {
struct Input {
  enum { VIRTUAL = 255 };

  // Configuration
  uint8_t idx;
  bool invert = false;
  uint8_t redundancy_group = 0;  // Multiple inputs can be grouped together to form a single logical input
  uint16_t emergency_reason = 0;
  uint16_t emergency_delay_ms = 0;

  enum YFCoverUIFlags : uint8_t {
    YF_FLAG_NONE = 0,                    ///< Default emergency/button input channel
    YF_FLAG_HALL_MUX = (1 << 0),         ///< Hall MUX setup entry
    YF_FLAG_LEGACY_PROTOCOL = (1 << 1),  ///< Retired "protocol" entry, accepted and ignored
    YF_FLAG_DEBUG = (1 << 2),            ///< Debug/sniff switch entry
  };

  union {
    struct {
      ioline_t line;
    } gpio;

    struct {
      uint8_t bit;
    } worx;

    struct {
      xbot::driver::sabo::types::InputType type;

      union {
        xbot::driver::sabo::types::SensorId sensor_id;
        xbot::driver::sabo::types::ButtonId button_id;
      } id;
    } sabo;

    struct {
      uint8_t channel;  ///< YFCoverUIChannel value: bit 7=button flag, bits[6:0]=button_id or emergency bit
      uint8_t flags;    ///< YFCoverUIFlags bitmask
    } yf_cover_ui;
  };

  // State
  bool IsActive() const {
    return active;
  }

  bool Update(bool new_active, uint32_t predate = 0);
  /// Drop a logical level when its source disappears. No release gesture or change to pending emergencies.
  void Cancel();
  bool GetAndClearPendingEmergency();

  uint32_t ActiveDuration(const uint32_t now) const {
    return now - active_since;
  }

 private:
  etl::atomic<bool> active{false};
  etl::atomic<bool> emergency_pending{false};
  uint32_t active_since{0};
  Input* next_for_driver_{nullptr};

  friend class InputDriver;
  friend struct InputIterable;
};

struct InputIterable {
  Input* head;

  struct Iterator {
    Input* ptr;

    Input& operator*() const {
      return *ptr;
    }

    Iterator& operator++() {
      ptr = ptr->next_for_driver_;
      return *this;
    }

    bool operator!=(const Iterator& other) const {
      return ptr != other.ptr;
    }
  };

  Iterator begin() const {
    return Iterator{head};
  }

  Iterator end() const {
    return Iterator{nullptr};
  }
};

class InputDriver {
 public:
  virtual ~InputDriver() = default;
  explicit InputDriver() = default;
  void AddInput(Input* input);
  void ClearInputs();
  virtual bool OnInputConfigValue(lwjson_stream_parser_t* jsp, const char* key, lwjson_stream_type_t type,
                                  Input& input) = 0;
  virtual bool OnStart() {
    return true;
  };
  virtual void OnStop(){};

 protected:
  Input* inputs_head_ = nullptr;
  InputIterable Inputs() {
    return InputIterable{inputs_head_};
  }
};
}  // namespace xbot::driver::input

#endif  // INPUT_DRIVER_HPP
