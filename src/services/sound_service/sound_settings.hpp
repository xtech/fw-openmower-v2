/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file sound_settings.hpp
 * @brief The low level's own sound settings, persisted in LittleFS.
 * @author Apehaenger <joerg@ebeling.ws>
 * @date 2026-11-29
 *
 * @note  The high level sends `Volume = -1` by default ("keep what the firmware has
 *        stored"), so this file is the value the mower keeps across reboots and that the
 *        cover UI's volume keys change. It is written by the SoundService thread only.
 */

#ifndef SOUND_SETTINGS_HPP
#define SOUND_SETTINGS_HPP

#include <cstdint>
#include <filesystem/versioned_struct.hpp>

namespace xbot::driver::sound {

/** @brief Master volume used before anything is stored (and the ROM default). */
inline constexpr uint8_t kDefaultMasterVolume = 80U;

#pragma pack(push, 1)
struct SoundSettings : public filesystem::VersionedStruct<SoundSettings> {
  VERSIONED_STRUCT_FIELDS(1);  // Version 1 - automatically defines VERSION constant and version field
  static constexpr const char* PATH = "/cfg/sound_settings.bin";

  uint8_t volume = kDefaultMasterVolume;  // Master volume (0..100)
};
#pragma pack(pop)

// Protect against thoughtless changes
static_assert(sizeof(SoundSettings) == 3, "SoundSettings must be 3 bytes (2 version + 1 volume)");

}  // namespace xbot::driver::sound

#endif  // SOUND_SETTINGS_HPP
