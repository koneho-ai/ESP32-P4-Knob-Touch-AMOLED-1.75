/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <vector>
#include <map>
#include "systems/base/esp_brookesia_base_context.hpp"
#include "lvgl/esp_brookesia_lv_helper.hpp"

namespace esp_brookesia::systems::phone {

/* Display-rotation math for the launcher (build #65, system-wide
 * rotation). MIRROR of rotation_helper.hpp (app_services) — the
 * framework cannot depend on app_services (brookesia_core is the
 * lower layer), so these pure functions are duplicated here. Keep
 * the two in sync; the canonical copy is rotation_helper.hpp. See
 * that file for why the LVGL flag stays 0 for 90/270. */
namespace launcher_rotation {

inline int host_deg(int deg)
{
    return (deg == 90 || deg == 270) ? deg : 0;
}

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

inline void place_centre(lv_obj_t *obj, int ncx, int ncy)
{
    if (!obj) {
        return;
    }
    lv_obj_set_align(obj, LV_ALIGN_TOP_LEFT);
    lv_obj_set_pos(obj, ncx - lv_obj_get_width(obj) / 2, ncy - lv_obj_get_height(obj) / 2);
}

/* Mirror of rotation_helper::drawing_angle — keep in sync. 0/180
 * return 0: the panel flip already compensates the board's
 * physical rotation, so a glyph rotation at 180 would
 * double-rotate the glyphs (build #72). */
inline int drawing_angle(int deg)
{
    return (deg == 90 || deg == 270) ? (360 - deg) % 360 : 0;
}

inline void rotate_label(lv_obj_t *obj, int deg)
{
    if (!obj) {
        return;
    }
    lv_obj_set_style_transform_pivot_x(obj, lv_pct(50), LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(obj, lv_pct(50), LV_PART_MAIN);
    lv_obj_set_style_transform_rotation(obj, (int32_t)drawing_angle(deg) * 10, LV_PART_MAIN);
}

} // namespace launcher_rotation

class AppLauncherIcon {
public:
    struct Info {
        const char *name;
        gui::StyleImage image;
        int id;
    };

    struct Data {
        struct {
            gui::StyleSize size;
            uint8_t layout_row_pad;
        } main;
        struct {
            gui::StyleSize default_size;
            gui::StyleSize press_size;
        } image;
        struct {
            gui::StyleFont text_font;
            gui::StyleColor text_color;
        } label;
    };

    AppLauncherIcon(base::Context &core, const Info &info, const Data &data);
    ~AppLauncherIcon();

    bool begin(lv_obj_t *parent);
    bool del(void);
    bool toggleClickable(bool clickable);

    bool checkInitialized(void) const
    {
        return (_main_obj != nullptr);
    }

    bool updateByNewData(void);

    /* Rotate the icon for a display rotation (build #65). Places the
     * cell at (new_cx, new_cy) — the cell's new centre inside its
     * page, computed by the launcher — and rotates the image/label
     * children around the cell centre so the glyphs stay upright.
     * The tappable image itself is never transformed: it is square,
     * so rotating its glyphs leaves its hit area unchanged, and the
     * hit area moves with the (repositioned) image container.
     * Idempotent: calling it twice with the same deg re-places the
     * same positions. */
    bool applyRotation(int deg, int new_cx, int new_cy);

    lv_obj_t *getMainObj(void) const
    {
        return _main_obj.get();
    }

private:
    static void onIconTouchEventCallback(lv_event_t *event);

    base::Context &_system_context;
    Info _info;
    const Data &_data;

    struct {
        uint8_t is_pressed_losted: 1;
        uint8_t is_click_disable: 1;
    } _flags;
    int _image_default_zoom;
    int _image_press_zoom;
    gui::LvObjSharedPtr _main_obj;
    gui::LvObjSharedPtr _icon_main_obj;
    gui::LvObjSharedPtr _icon_image_obj;
    gui::LvObjSharedPtr _name_label;
    /* Image/label home centres (cell-local), captured once from the
     * flex layout before the first rotation moves anything. After a
     * move the positions are transposed, so they are never read back
     * again — the capture is the home geometry. */
    bool _icon_home_captured = false;
    int _img_home_cx = 0;
    int _img_home_cy = 0;
    int _label_home_cx = 0;
    int _label_home_cy = 0;
};

} // namespace esp_brookesia::systems::phone

using ESP_Brookesia_AppLauncherIconInfo_t [[deprecated("Use `esp_brookesia::systems::phone::AppLauncherIcon::Info` instead")]] =
    esp_brookesia::systems::phone::AppLauncherIcon::Info;
using ESP_Brookesia_AppLauncherIconData_t [[deprecated("Use `esp_brookesia::systems::phone::AppLauncherIcon::Data` instead")]] =
    esp_brookesia::systems::phone::AppLauncherIcon::Data;
using ESP_Brookesia_AppLauncherIcon [[deprecated("Use `esp_brookesia::systems::phone::AppLauncherIcon` instead")]] =
    esp_brookesia::systems::phone::AppLauncherIcon;
