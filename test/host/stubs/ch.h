#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>

using systime_t = uint32_t;
using eventmask_t = uint32_t;
using thread_t = std::function<void()>;
inline systime_t ticks = 0;
inline thread_t run_thread;
inline std::function<eventmask_t()> wait_hook;
#define TIME_MS2I(ms) ((ms)*10U)
#define NORMALPRIO 100
#define THD_WORKING_AREA(name, size) uint8_t name[size]
#define MUTEX_DECL(name) std::mutex name
#define EVENT_MASK(id) (1U << (id))
constexpr eventmask_t ALL_EVENTS = UINT32_MAX;
constexpr systime_t TIME_INFINITE = UINT32_MAX;
inline void chSysLock() {
}
inline void chSysUnlock() {
}
inline void chMtxLock(std::mutex* mutex) {
  mutex->lock();
}
inline void chMtxUnlock(std::mutex* mutex) {
  mutex->unlock();
}

inline systime_t chVTGetSystemTimeX() {
  return ticks;
}
inline systime_t chVTTimeElapsedSinceX(systime_t start) {
  return ticks - start;
}
inline void chSysLockFromISR() {
}
inline void chSysUnlockFromISR() {
}
inline void chDbgAssert(bool ok, const char*) {
  assert(ok);
}
inline void chEvtSignalI(thread_t*, unsigned) {
}
inline thread_t* chThdCreateStatic(void*, size_t, int, void (*fn)(void*), void* arg) {
  run_thread = [=] { fn(arg); };
  return &run_thread;
}
inline void chRegSetThreadName(const char*) {
}
inline void chEvtBroadcastFlags(int*, int) {
}
inline eventmask_t chEvtGetAndClearEvents(eventmask_t) {
  return 0;
}
inline eventmask_t chEvtWaitAnyTimeout(eventmask_t, systime_t) {
  return wait_hook();
}
#define TIME_I2MS(t) ((t) / 10U)
inline void chThdSleep(systime_t interval) {
  ticks += interval;
}
