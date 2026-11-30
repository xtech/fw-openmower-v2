/*
 * OpenMower V2 Firmware
 * Part of the OpenMower V2 Firmware (https://github.com/xtech/fw-openmower-v2)
 *
 * Copyright (C) 2026 The OpenMower Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/**
 * @file sabo_toast_volume.hpp
 * @brief Transient volume toast for the Sabo cover UI.
 * @author Apehaenger <joerg@ebeling.ws>
 * @date 2026-11-29
 *
 * A window in the middle of the screen: "VOL" and a progress bar with the percentage.
 * It is a pure display overlay - no focusable object, so the keypad navigation of the screen
 * below stays untouched, and no screen of its own (the volume is changed with the UP/DOWN
 * keys of the main screen).
 *
 * The mono display only knows black and white, so the separation comes from geometry: an
 * opaque white canvas with a black frame inset by OUTER_MARGIN, and the content inset again
 * (FRAME_PADDING). That white ring cuts the bars of the screen below, so the toast reads as a
 * window instead of as another element of the main screen.
 *
 * The owner (SaboCoverUIDisplay) deletes it when the timeout expires or the screen changes.
 */

#ifndef LVGL_SABO_TOAST_VOLUME_HPP_
#define LVGL_SABO_TOAST_VOLUME_HPP_

#include <lvgl.h>

#include "../widget_textbar.hpp"

extern "C" {
LV_FONT_DECLARE(orbitron_12);
}

namespace xbot::driver::ui::lvgl::sabo {

class SaboToastVolume {
 public:
  /**
   * @brief Create the toast on the given screen (or any other parent object).
   * @param parent Object to attach to; the toast is drawn above its siblings created before.
   */
  explicit SaboToastVolume(lv_obj_t* parent) {
    // White canvas: hides the bars of the screen below around the frame.
    canvas_ = lv_obj_create(parent);
    lv_obj_set_size(canvas_, FRAME_WIDTH + 2 * OUTER_MARGIN, FRAME_HEIGHT + 2 * OUTER_MARGIN);
    lv_obj_align(canvas_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(canvas_, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(canvas_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(canvas_, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(canvas_, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(canvas_, 0, LV_PART_MAIN);
    lv_obj_clear_flag(canvas_, LV_OBJ_FLAG_SCROLLABLE);

    // The window frame itself, with the content inset so nothing touches the border.
    lv_obj_t* frame = lv_obj_create(canvas_);
    lv_obj_set_size(frame, FRAME_WIDTH, FRAME_HEIGHT);
    lv_obj_align(frame, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(frame, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(frame, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(frame, BORDER, LV_PART_MAIN);
    lv_obj_set_style_border_color(frame, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_radius(frame, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(frame, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(frame, FRAME_PADDING, LV_PART_MAIN);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* label = lv_label_create(frame);
    lv_label_set_text_static(label, "VOL");
    lv_obj_set_style_text_font(label, &orbitron_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_black(), LV_PART_MAIN);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);

    // The format string renders the bar's own value ("60%"), so SetVolume() only moves the bar.
    bar_ = new WidgetTextBar(frame, "%d%%", LV_ALIGN_RIGHT_MID, 0, 0, BAR_WIDTH, BAR_HEIGHT, &orbitron_12);
  }

  ~SaboToastVolume() {
    delete bar_;
    bar_ = nullptr;
    if (canvas_) {
      lv_obj_delete(canvas_);  // Deletes the frame, the label and the bar object as well
      canvas_ = nullptr;
    }
  }

  /** @brief Show the given master volume (0..100). */
  void SetVolume(uint8_t volume) {
    if (bar_) bar_->SetValuesOnBarChange(volume);
  }

  /** @brief Volume currently drawn (0..100) - the base for the next key step. */
  uint8_t GetVolume() const {
    return bar_ ? static_cast<uint8_t>(bar_->GetValue()) : 0U;
  }

 private:
  /** Window frame incl. its border - the size the inner layout was tuned for. */
  static constexpr lv_coord_t FRAME_WIDTH = 190;
  static constexpr lv_coord_t FRAME_HEIGHT = 34;
  /** White ring outside the frame: covers the bars the toast is drawn over. */
  static constexpr lv_coord_t OUTER_MARGIN = 6;
  /** Black border width. */
  static constexpr lv_coord_t BORDER = 2;
  /** White space between border and content. */
  static constexpr lv_coord_t FRAME_PADDING = 6;
  static constexpr lv_coord_t BAR_WIDTH = 134;
  static constexpr lv_coord_t BAR_HEIGHT = 16;

  lv_obj_t* canvas_ = nullptr;
  WidgetTextBar* bar_ = nullptr;
};

}  // namespace xbot::driver::ui::lvgl::sabo

#endif  // LVGL_SABO_TOAST_VOLUME_HPP_
