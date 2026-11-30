/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2025 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file sabo_cover_ui_display.cpp
 * @brief Sabo Cover UI Display implementation
 * @author Apehaenger <joerg@ebeling.ws>
 * @date 2025-11-08
 */

#include "sabo_cover_ui_display.hpp"

#include <services.hpp>

namespace xbot::driver::ui {

/** Master volume step of one UP/DOWN key press (percent). */
static constexpr uint8_t kVolumeStep = 5U;
/** How long the toast stays after the last key press (ms). */
static constexpr uint32_t kVolumeToastMs = 2000U;
/** Hold-to-repeat: first repeat after the press, then at the repeat interval (ms). */
static constexpr uint32_t kVolumeRepeatDelayMs = 500U;
static constexpr uint32_t kVolumeRepeatIntervalMs = 150U;

SaboCoverUIDisplay::SaboCoverUIDisplay(const xbot::driver::sabo::config::Lcd* lcd_cfg,
                                       const ButtonCheckCallback& button_check_callback)
    : lcd_cfg_(lcd_cfg), button_check_callback_(button_check_callback), keypad_device_(button_check_callback) {
  // Load LCD settings
  if (!settings::LCDSettings::Load(lcd_settings_)) {
    ULOG_DEBUG("LCD settings file not found, using defaults");
  }
}

bool SaboCoverUIDisplay::Init() {
  // Backlight
  if (lcd_cfg_->pins.backlight != PAL_NOLINE) {
    palSetLineMode(lcd_cfg_->pins.backlight, PAL_MODE_OUTPUT_PUSHPULL | PAL_STM32_OSPEED_MID2);
    palWriteLine(lcd_cfg_->pins.backlight, PAL_LOW);
  }

  // Initialize and start the LCD driver
  if (!DriverUC1698::Instance(lcd_cfg_).Init()) {
    ULOG_ERROR("SaboCoverUIDisplayDriverUC1698 initialization failed!");
    return true;  // Continue anyway - there might be CoverUI boards which don't have an LCD
  }

  // Init LVGL, CBs, buffer, display driver, ...
  lv_init();

  // Redirect LVGL log output to ULOG
#if LV_USE_LOG
  lv_log_register_print_cb([](lv_log_level_t level, const char* buf) {
    (void)level;
    ULOG_INFO("[LVGL] %s", buf);
  });
#endif

  lv_tick_set_cb([]() -> uint32_t { return TIME_I2MS(chVTGetSystemTimeX()); });

  // 1/BUFFER_FRACTION screen buffer / 8 pixel per byte, + 2*4 byte palette
  static uint8_t draw_buf1[(LCD_WIDTH * LCD_HEIGHT / BUFFER_FRACTION / 8) + 8];
  lvgl_display_ = lv_display_create(LCD_WIDTH, LCD_HEIGHT);
  lv_display_add_event_cb(lvgl_display_, DriverUC1698::LVGLRounderCB, LV_EVENT_INVALIDATE_AREA, NULL);
  lv_display_set_flush_cb(lvgl_display_, DriverUC1698::LVGLFlushCB);
  lv_display_set_flush_wait_cb(lvgl_display_, DriverUC1698::LVGLFlushWaitCB);
  lv_display_set_buffers(lvgl_display_, draw_buf1, NULL, sizeof(draw_buf1), LV_DISPLAY_RENDER_MODE_PARTIAL);

  // Initialize input device
  if (!keypad_device_.Init()) {
    ULOG_ERROR("Keypad input device initialization failed!");
    // Keypad device remains initialized but won't work properly
  } else {
    input_group_ = lv_group_create();
    keypad_device_.SetGroup(input_group_);
  }

  return true;
}

void SaboCoverUIDisplay::Start() {
  DriverUC1698::Instance().Start();

  // Disable boot screen here for faster testing
  ShowBootScreen();
  // ShowMainScreen();
}

void SaboCoverUIDisplay::ShowBootScreen() {
  if (!screen_boot_) {
    screen_boot_ = new SaboScreenBoot();
    screen_boot_->Create();

    // Set completion callback to transition to main screen
    screen_boot_->SetCompletionCallback(OnBootComplete, this);
  }
  active_screen_ = screen_boot_;
  screen_boot_->Show();
}

void SaboCoverUIDisplay::ShowMainScreen() {
  SafeDelete(menu_main_);
  SafeDelete(volume_toast_);

  if (active_screen_) {
    active_screen_->Deactivate();
    active_screen_->Hide();
  }

  if (!screen_main_) {
    screen_main_ = new SaboScreenMain();
    screen_main_->Create();
  }
  active_screen_ = screen_main_;
  screen_main_->Show();
  screen_main_->Activate(input_group_);
}

void SaboCoverUIDisplay::ShowMenu() {
  // Don't create a new menu if one is still animating out
  if (menu_main_ && menu_main_->GetAnimationState() == SaboMenuMain::AnimationState::SLIDING_OUT) {
    ULOG_DEBUG("Menu still sliding out, ignoring ShowMenu()");
    return;
  }

  // Delete old menu if exists (cleanup from previous hide) and the transient volume toast:
  // the menu is the user's next interaction, the toast would only be in its way.
  SafeDelete(menu_main_);
  SafeDelete(volume_toast_);

  menu_main_ = new SaboMenuMain();

  // Set callback to delete menu after it closes
  menu_main_->SetClosedCallback(OnMenuClosed, this);

  // Create menu as overlay on the ACTIVE screen
  if (active_screen_ && active_screen_->GetLvScreen()) {
    menu_main_->CreateOverlay(active_screen_->GetLvScreen());
  } else {
    ULOG_ERROR("No active screen for menu!");
    return;
  }

  // Set up menu item callbacks
  menu_main_->SetMenuItemCallback(
      SaboMenuMain::MenuItem::INPUTS,
      [](lv_event_t* e) {
        auto* display = static_cast<SaboCoverUIDisplay*>(lv_event_get_user_data(e));
        // Don't call HideMenu() here - ShowInputsScreen() will handle menu cleanup
        display->ShowInputsScreen();
      },
      this);
  menu_main_->SetMenuItemCallback(
      SaboMenuMain::MenuItem::SETTINGS,
      [](lv_event_t* e) {
        auto* display = static_cast<SaboCoverUIDisplay*>(lv_event_get_user_data(e));
        // Don't call HideMenu() here - ShowSettingsScreen() will handle menu cleanup
        display->ShowSettingsScreen();
      },
      this);
  menu_main_->SetMenuItemCallback(
      SaboMenuMain::MenuItem::BATTERY,
      [](lv_event_t* e) {
        auto* display = static_cast<SaboCoverUIDisplay*>(lv_event_get_user_data(e));
        // Don't call HideMenu() here - ShowBatteryScreen() will handle menu cleanup
        display->ShowBatteryScreen();
      },
      this);
  menu_main_->SetMenuItemCallback(
      SaboMenuMain::MenuItem::ABOUT,
      [](lv_event_t* e) {
        auto* display = static_cast<SaboCoverUIDisplay*>(lv_event_get_user_data(e));
        // Don't call HideMenu() here - ShowAboutScreen() will handle menu cleanup
        display->ShowAboutScreen();
      },
      this);

  // Clear group to prevent underlying screen from receiving input
  if (input_group_) {
    lv_group_remove_all_objs(input_group_);
    // Add only menu items to group
    menu_main_->AddToGroup(input_group_);
  }

  menu_main_->SlideIn();
}

void SaboCoverUIDisplay::HideMenu() {
  if (menu_main_) {
    menu_main_->SlideOut();
    // Menu will be deleted in OnMenuClosed callback after animation completes

    // Clear group and restore underlying screen's focus
    if (input_group_) {
      lv_group_remove_all_objs(input_group_);

      // Restore focus to active screen if it has focusable items
      if (active_screen_) {
        active_screen_->Activate(input_group_);
      }
    }
  }
}

void SaboCoverUIDisplay::Tick() {
  // Calculate timeout from settings (convert minutes to system time)
  const systime_t timeout = TIME_S2I(lcd_settings_.auto_sleep_minutes * 60);

  // Backlight & LCD Timeout
  if (chVTTimeElapsedSinceX(last_activity_) > timeout) {
    // Backlight off
    if (palReadLine(lcd_cfg_->pins.backlight) == PAL_HIGH) {
      palWriteLine(lcd_cfg_->pins.backlight, PAL_LOW);
    }
    // LCD off
    if (lvgl_display_ && DriverUC1698::Instance().IsDisplayEnabled()) {
      DriverUC1698::Instance().SetDisplayEnable(false);
    }
  } else if (active_screen_) {
    // Call active screen's Tick method for screen-specific updates
    active_screen_->Tick();

    // Volume toast and hold-to-repeat only matter while the display is awake.
    if (volume_toast_ && chVTTimeElapsedSinceX(volume_toast_shown_at_) > TIME_MS2I(kVolumeToastMs)) {
      HideVolumeToast();
    }
    TickVolumeKeys();
  }

  lv_timer_handler();
}

void SaboCoverUIDisplay::WakeUp() {
  // Enable Display
  if (!DriverUC1698::Instance().IsDisplayEnabled()) {
    DriverUC1698::Instance().SetDisplayEnable(true);
  }

  // Backlight on
  palWriteLine(lcd_cfg_->pins.backlight, PAL_HIGH);
  last_activity_ = chVTGetSystemTimeX();
}

bool SaboCoverUIDisplay::OnButtonPress(ButtonId button_id) {
  if (!active_screen_) return false;

  // If main menu isn't open, let the active screen handle the button first
  if (!menu_main_ && active_screen_->OnButtonPress(button_id)) {
    return true;  // Handled by screen
  }

  // Volume keys: only on the main screen. In the menu and in the settings UP/DOWN move the
  // focus, so the volume must not take them there.
  if (!menu_main_ && active_screen_->GetScreenId() == ScreenId::MAIN && HandleVolumeKey(button_id)) {
    return true;  // Handled by the volume control
  }

  // If screen didn't handle it, global button logic here
  switch (button_id) {
    case ButtonId::MENU:
      // Allow menu on all screens except BOOT
      if (active_screen_->GetScreenId() != ScreenId::BOOT) {
        // Toggle menu: if open, close it; if closed, open it
        if (menu_main_ && (menu_main_->GetAnimationState() == SaboMenuMain::AnimationState::VISIBLE ||
                           menu_main_->GetAnimationState() == SaboMenuMain::AnimationState::SLIDING_IN)) {
          // Closing menu - save settings if we're on settings screen
          if (active_screen_->GetScreenId() == ScreenId::SETTINGS && screen_settings_) {
            screen_settings_->SaveSettings();
          }
          HideMenu();
        } else {
          ShowMenu();
        }
        return true;  // Handled
      }
      break;
    case ButtonId::BACK:
      if (active_screen_->GetScreenId() == ScreenId::SETTINGS) {
        if (screen_settings_) {
          screen_settings_->SaveSettings();
        }
        CloseSettingsScreen();
        return true;  // Handled
      } else if (active_screen_->GetScreenId() == ScreenId::ABOUT) {
        CloseAboutScreen();
        return true;  // Handled
      } else if (active_screen_->GetScreenId() == ScreenId::BATTERY) {
        CloseBatteryScreen();
        return true;  // Handled
      } else if (active_screen_->GetScreenId() == ScreenId::INPUTS) {
        CloseInputsScreen();
        return true;  // Handled
      } else if (active_screen_->GetScreenId() != ScreenId::BOOT) {
        // BACK from other screens hides menu
        HideMenu();
        return true;  // Handled
      }
      break;
    default: break;
  }
  return false;  // Not handled
}

bool SaboCoverUIDisplay::HandleVolumeKey(const ButtonId button_id) {
  if (button_id != ButtonId::UP && button_id != ButtonId::DOWN) {
    return false;
  }

  const int8_t direction = (button_id == ButtonId::UP) ? 1 : -1;
  AdjustVolume(direction, true);

  // The press also arms the hold-to-repeat; TickVolumeKeys() continues from here while the
  // key stays down (the controller only reports the edge).
  volume_key_held_ = true;
  volume_key_direction_ = direction;
  volume_key_last_repeat_ = chVTGetSystemTimeX();
  volume_key_repeat_ms_ = kVolumeRepeatDelayMs;
  return true;
}

void SaboCoverUIDisplay::AdjustVolume(const int8_t direction, const bool announce) {
  /* The service owns the value: GetVolume() reports a request that is not applied yet
     (the service runs on its own 100 ms tick) before the applied value, so two quick presses
     accumulate - and a high level override is picked up instead of a stale toast value. */
  const uint8_t current = sound_service.GetVolume();
  const int16_t target = static_cast<int16_t>(current) + static_cast<int16_t>(direction * kVolumeStep);
  const uint8_t volume = (target < 0) ? 0U : ((target > 100) ? 100U : static_cast<uint8_t>(target));

  sound_service.RequestVolume(volume);
  if (announce) {
    // Only on a real press, not on every repeat: the rising/falling figure is already
    // faster than the repeat interval and would smear into one tone.
    sound_service.PlayUiSound((direction > 0) ? SoundId::VOLUME_UP : SoundId::VOLUME_DOWN);
  }
  ShowVolumeToast(volume);
}

void SaboCoverUIDisplay::ShowVolumeToast(const uint8_t volume) {
  if (!volume_toast_ && active_screen_ && active_screen_->GetLvScreen()) {
    volume_toast_ = new SaboToastVolume(active_screen_->GetLvScreen());
  }
  if (volume_toast_) {
    volume_toast_->SetVolume(volume);
  }
  volume_toast_shown_at_ = chVTGetSystemTimeX();
}

void SaboCoverUIDisplay::HideVolumeToast() {
  SafeDelete(volume_toast_);
}

void SaboCoverUIDisplay::TickVolumeKeys() {
  // Same condition as HandleVolumeKey: the volume keys belong to the main screen.
  if (menu_main_ || active_screen_ == nullptr || active_screen_->GetScreenId() != ScreenId::MAIN ||
      !button_check_callback_) {
    volume_key_held_ = false;
    return;
  }

  const bool up = button_check_callback_(ButtonId::UP);
  const bool down = button_check_callback_(ButtonId::DOWN);
  if (!up && !down) {
    volume_key_held_ = false;
    return;
  }

  const systime_t now = chVTGetSystemTimeX();

  if (!volume_key_held_) {
    /* The controller's 100 ms edge detection has not necessarily called OnButtonPress yet;
       it does the first step. Here only the repeat timing starts. */
    volume_key_held_ = true;
    volume_key_direction_ = up ? 1 : -1;
    volume_key_last_repeat_ = now;
    volume_key_repeat_ms_ = kVolumeRepeatDelayMs;
    return;
  }

  /* Hold one key and tap the other: the repeat follows the key that is still down, not the
     direction recorded last. The remaining key's own press already stepped once, so this
     only re-arms the delay. */
  const bool direction_key_down = (volume_key_direction_ > 0) ? up : down;
  if (!direction_key_down) {
    volume_key_direction_ = up ? 1 : -1;
    volume_key_last_repeat_ = now;
    volume_key_repeat_ms_ = kVolumeRepeatDelayMs;
    return;
  }

  if (TIME_I2MS(now - volume_key_last_repeat_) < volume_key_repeat_ms_) {
    return;
  }
  AdjustVolume(volume_key_direction_, false);
  volume_key_last_repeat_ = now;
  volume_key_repeat_ms_ = kVolumeRepeatIntervalMs;
}

void SaboCoverUIDisplay::OnBootComplete(void* context) {
  if (!context) return;
  auto* display = static_cast<SaboCoverUIDisplay*>(context);

  display->ShowMainScreen();
  display->SafeDelete(display->screen_boot_);
}

void SaboCoverUIDisplay::OnMenuClosed(void* context) {
  if (!context) return;
  auto* display = static_cast<SaboCoverUIDisplay*>(context);

  display->SafeDelete(display->menu_main_);
}

}  // namespace xbot::driver::ui
