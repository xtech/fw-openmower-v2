#pragma once
#include <vector>

#include "ch.h"
using ioline_t = int;
constexpr int LINE_GPIO7 = 7;
constexpr int PAL_MODE_OUTPUT_PUSHPULL = 0;
constexpr int USART_CR1_CMIE = 1;
constexpr int MSG_OK = 0;
constexpr int MSG_TIMEOUT = -1;
struct UARTDriver;
struct UARTConfig {
  uint32_t speed, cr1;
  void (*rx_cm_cb)(UARTDriver*);
  void (*rxend_cb)(UARTDriver*);
};
struct Stream {
  uint32_t NDTR;
};
struct Dma {
  Stream* stream;
};
struct UARTDriver {
  const UARTConfig* config{};
  Stream buf{};
  Dma dma{&buf};
  Dma* dmarx = &dma;
  uint8_t* rx{};
  size_t capacity{};
  int send_result = MSG_OK;
  size_t send_limit = SIZE_MAX;
  std::vector<std::vector<uint8_t>> sent;
};
inline int uartStart(UARTDriver* u, UARTConfig* c) {
  u->config = c;
  return MSG_OK;
}
inline void uartStartReceive(UARTDriver* u, size_t len, uint8_t* data) {
  u->capacity = len;
  u->rx = data;
  u->buf.NDTR = len;
}
inline void uartStartReceiveI(UARTDriver* u, size_t len, uint8_t* data) {
  uartStartReceive(u, len, data);
}
constexpr size_t UART_ERR_NOT_ACTIVE = SIZE_MAX;
inline size_t uartStopReceiveI(UARTDriver* u) {
  return u->buf.NDTR;
}
inline int uartSendFullTimeout(UARTDriver* u, size_t* n, const void* data, systime_t) {
  const auto* p = static_cast<const uint8_t*>(data);
  if (*n > u->send_limit) *n = u->send_limit;
  u->sent.emplace_back(p, p + *n);
  return u->send_result;
}
inline void palSetLineMode(int, int) {
}
inline void palWriteLine(int, int) {
}

using msg_t = int;
struct I2CDriver {
  uint8_t registers[256]{};
  int failed_register = -1;
};
inline void i2cAcquireBus(I2CDriver*) {
}
inline void i2cReleaseBus(I2CDriver*) {
}
