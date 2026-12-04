/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared display-rotation math (build #65, system-wide rotation).
 * Header-only so every app that needs it (MuseUi, MacroPadUi, the
 * launcher, the rotation service) can use the same mapping without a
 * new link dependency. The framework launcher cannot include this
 * file (brookesia_core must not depend on app_services), so it keeps
 * a small mirror of the pure functions in
 * esp_brookesia_app_launcher_icon.hpp — keep the two in sync.
 *
 * The CO5300 panel has NO MADCTL transpose bit, so 90/270 are done on
 * the host: the video frame in the PPA, each UI element by
 * repositioning / transform (see MuseUi::applyUiRotation, the
 * reference implementation). 0/180 use the panel flip (MADCTL 0x00 /
 * 0xC0) and need no host rotation.
 *
 * THE LVGL FLAG RULE (build #65, verified against the LVGL source):
 * lv_display_set_rotation only stores a flag; on this board the
 * flush path does NOT rotate pixels (esp_lvgl_adapter is registered
 * ROTATE_0, the matrix-rotation path is compiled out), while the
 * input path DOES rotate the touch point by the flag
 * (indev_pointer_proc -> lv_display_rotate_point). So the flag's
 * input rotation is the INVERSE of the rendering rotation: with the
 * flag at 90, a tap on an element's (host-transposed) pixels lands at
 * the element's HOME position, not on the element — visual correct,
 * touch wrong. That is why the flag must stay 0 for 90/270 (input
 * identity, so the tap lands on the transposed element) and is set
 * only for 0/180, where the panel flip pairs with the input
 * rotation. The rotation state itself is owned by the rotation
 * service (rotation_service_get_rotation), NOT by the flag — see
 * rotation_service.cpp. Do not "fix" lvgl_flag_for_rotation to
 * return the display rotation for 90/270; that re-breaks touch.
 */

#pragma once

#include "lvgl.h"

namespace rotation_helper {

/* The rotation the host must apply: 90/270 are transposed on the host,
 * 0/180 are the panel flip and need no host rotation. */
inline int host_deg(int deg)
{
    return (deg == 90 || deg == 270) ? deg : 0;
}

/* Rotate a point (gx, gy) around the centre (cx, cy) by the display
 * rotation, LVGL ROTATION_90 mapping: 90 deg -> (x, y) becomes
 * (cx + (y - cy), cy - (x - cx)); 270 deg mirrors it; 0/180 are the
 * identity (the panel flip handles 180). */
inline void rotate_point(int cx, int cy, int gx, int gy, int deg, int &nx, int &ny)
{
    const int hd = host_deg(deg);
    if (hd == 90) {
        nx = cx + (gy - cy);
        ny = cy - (gx - cx);
    } else if (hd == 270) {
        nx = cx - (gy - cy);
        ny = cy + (gx - cx);
    } else {
        nx = gx;
        ny = gy;
    }
}

/* Place an object so its CENTRE lands at (ncx, ncy). lv_obj_set_pos
 * sets an offset from the object's stored alignment anchor, not an
 * absolute position — force the TOP_LEFT anchor first, for which
 * set_pos IS absolute (the #61 bug: TOP_MID / CENTER anchors made
 * "absolute" positions land offset by half the parent). */
inline void place_centre(lv_obj_t *obj, int ncx, int ncy)
{
    if (!obj) {
        return;
    }
    lv_obj_set_align(obj, LV_ALIGN_TOP_LEFT);
    lv_obj_set_pos(obj, ncx - lv_obj_get_width(obj) / 2, ncy - lv_obj_get_height(obj) / 2);
}

/* MADCTL byte for a display rotation: 0xC0 (MX|MY) for 180, else
 * 0x00. Written as a literal on purpose: this header must not pull
 * in esp_lcd (its include dirs are not on every caller's path). */
inline uint8_t madctl_for_rotation(int deg)
{
    return deg == 180 ? (uint8_t)0xC0 : (uint8_t)0x00;
}

/* The LVGL drawing angle for a display rotation: the rotation
 * direction LVGL defines is opposite to the drawing angle, so
 * display 90 -> drawing 270, display 270 -> drawing 90. 0/180
 * return 0: the panel flip (MADCTL 0x00 / 0xC0) already
 * compensates the board's physical rotation, so a glyph rotation
 * at 180 would double-rotate the glyphs (glyph 180 + panel 180 +
 * board 180 = 540 = 180, upside down — build #72, confirmed
 * from the user's photos: the status bar, which has no glyph
 * rotation, is upright at 180 while the labels are upside down).
 * Only consumed by rotate_label (MacroPad gates it the same way). */
inline int drawing_angle(int deg)
{
    return (deg == 90 || deg == 270) ? (360 - deg) % 360 : 0;
}

/* Spin a label's glyphs around its own centre by the display
 * rotation (drawing angle, in tenths of a degree). Labels are not
 * tappable, so the transform's hit-area behaviour does not matter —
 * but NEVER put this on a tappable ancestor: a transform leaves the
 * hit area at the untransformed position. */
inline void rotate_label(lv_obj_t *obj, int deg)
{
    if (!obj) {
        return;
    }
    lv_obj_set_style_transform_pivot_x(obj, lv_pct(50), LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(obj, lv_pct(50), LV_PART_MAIN);
    lv_obj_set_style_transform_rotation(obj, (int32_t)drawing_angle(deg) * 10, LV_PART_MAIN);
}

/* The LVGL display-rotation flag for a display rotation. 0/180 pass
 * through (the panel flip pairs with the input rotation); 90/270
 * return ROTATION_0 — the host transposes the graphics, so the input
 * must stay identity or every tap lands at the element's home
 * position instead of on the transposed element (see the file
 * comment). The display rotation itself lives in the rotation
 * service; this flag is only the input-mapping setting. */
inline lv_display_rotation_t lvgl_flag_for_rotation(int deg)
{
    return (deg == 90 || deg == 270) ? LV_DISPLAY_ROTATION_0
                                      : (lv_display_rotation_t)(deg / 90);
}

} // namespace rotation_helper
