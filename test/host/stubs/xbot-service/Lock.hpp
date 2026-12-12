#pragma once
#include <mutex>
namespace xbot::service {
struct Lock : std::lock_guard<std::mutex> {
  explicit Lock(std::mutex* m) : std::lock_guard<std::mutex>(*m) {
  }
};
}  // namespace xbot::service
