#pragma once
#include "hal.h"

namespace xbot::i2c {
inline int TransmitWithRecovery(I2CDriver* bus, uint8_t, const uint8_t* tx, size_t len, uint8_t* rx, size_t n,
                                const char*) {
  const uint8_t reg = tx[0];
  if (reg == bus->failed_register) return -1;
  if (n) {
    memcpy(rx, bus->registers + reg, n);
  } else {
    memcpy(bus->registers + reg, tx + 1, len - 1);
    // Reset restores both cached limits to the simulated board defaults.
    if (reg == 0x19 && (tx[1] & 0x80)) {
      bus->registers[0] = 0x10;
      bus->registers[1] = 0;
      bus->registers[0x17] = 0x99;
    }
  }
  return MSG_OK;
}

constexpr uint32_t kChargerFailTicksBeforeReinit = 3;
inline void ReadBusLines(I2CDriver*, uint8_t* scl, uint8_t* sda) {
  *scl = 1;
  *sda = 1;
}
}  // namespace xbot::i2c
