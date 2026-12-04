// ulog_rate_limit.cpp
//
// Linked implementation of the rate limiting used by the ULOG_EVERY_MS()/ULOG_ARG_EVERY_MS() macros
// (see the header for why it is not inlined at every call site).

#include "ulog_rate_limit.hpp"

bool UlogRateLimit(uint32_t* last_ticks, uint32_t period_ticks) {
  const uint32_t now = static_cast<uint32_t>(chVTGetSystemTimeX());
  // 0 means "never logged"; the difference arithmetic is wrap safe. (A log exactly at a timer wrap
  // that lands on 0 would log once more - the price for not storing a separate "valid" flag.)
  if (*last_ticks != 0 && (now - *last_ticks) < period_ticks) return false;
  *last_ticks = now;
  return true;
}
