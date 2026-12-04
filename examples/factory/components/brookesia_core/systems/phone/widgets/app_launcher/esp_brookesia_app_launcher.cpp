/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <limits>
#include <memory>
#if __has_include("src/misc/lv_area.h")
#include "src/misc/lv_area.h"
#else
#include "misc/lv_area.h"
#endif
#include "esp_brookesia_systems_internal.h"
#if !ESP_BROOKESIA_PHONE_APP_LAUNCHER_ENABLE_DEBUG_LOG
#   define ESP_BROOKESIA_UTILS_DISABLE_DEBUG_LOG
#endif
#include "phone/private/esp_brookesia_phone_utils.hpp"
#include "systems/base/esp_brookesia_base_context.hpp"
#include "lvgl/esp_brookesia_lv_helper.hpp"
#include "esp_brookesia_app_launcher.hpp"

#define ESP_BROOKESIA_APP_LAUNCHER_SPOT_INACTIVE_STATE     LV_STATE_DEFAULT
#define ESP_BROOKESIA_APP_LAUNCHER_SPOT_ACTIVE_STATE       LV_STATE_USER_1

using namespace std;
using namespace esp_brookesia::gui;

namespace esp_brookesia::systems::phone {

AppLauncher::AppLauncher(base::Context &core, const AppLauncherData &data):
    _system_context(core),
    _data(data),
    _table_current_page_index(-1),
    _table_page_icon_count_max(0),
    _table_page_pad_row(0),
    _table_page_pad_column(0),
    _rotation_deg(0),
    _main_obj(nullptr),
    _table_obj(nullptr),
    _indicator_obj(nullptr)
{
}

AppLauncher::~AppLauncher()
{
    ESP_UTILS_LOGD("Destroy(0x%p)", this);
    if (!del()) {
        ESP_UTILS_LOGE("Delete failed");
    }
}

bool AppLauncher::begin(lv_obj_t *parent)
{
    gui::LvObjSharedPtr main_obj = nullptr;
    gui::LvObjSharedPtr table_obj = nullptr;
    gui::LvObjSharedPtr indicator_obj = nullptr;
    vector <MixObject> mix_objs;

    ESP_UTILS_LOGD("Begin(0x%p)", this);
    ESP_UTILS_CHECK_NULL_RETURN(parent, false, "Invalid parent");
    ESP_UTILS_CHECK_FALSE_RETURN(!checkInitialized(), false, "Initialized");

    /* Create objects */
    // Main
    main_obj = ESP_BROOKESIA_LV_OBJ(obj, parent);
    ESP_UTILS_CHECK_NULL_RETURN(main_obj, false, "Create main_obj failed");
    // Table
    table_obj = ESP_BROOKESIA_LV_OBJ(obj, main_obj.get());
    ESP_UTILS_CHECK_NULL_RETURN(table_obj, false, "Create table_obj failed");
    // Spot
    indicator_obj = ESP_BROOKESIA_LV_OBJ(obj, main_obj.get());
    ESP_UTILS_CHECK_NULL_RETURN(indicator_obj, false, "Create indicator_obj failed");
    // Mix objects
    for (int i = 0; i < _data.table.default_num; i++) {
        ESP_UTILS_CHECK_FALSE_RETURN(createMixObject(table_obj, indicator_obj, mix_objs), false,
                                     "Create mix object failed");
    }

    /* Setup objects style */
    // Main
    lv_obj_add_style(main_obj.get(), _system_context.getDisplay().getCoreContainerStyle(), 0);
    // Table
    lv_obj_add_style(table_obj.get(), _system_context.getDisplay().getCoreContainerStyle(), 0);
    lv_obj_align(table_obj.get(), LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_flex_flow(table_obj.get(), LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(table_obj.get(), LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(table_obj.get(), LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_snap_x(table_obj.get(), LV_SCROLL_SNAP_CENTER);
    lv_obj_clear_flag(table_obj.get(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(table_obj.get(), onPageTouchEventCallback, LV_EVENT_RELEASED, this);
    // Indicator
    lv_obj_add_style(indicator_obj.get(), _system_context.getDisplay().getCoreContainerStyle(), 0);
    lv_obj_set_flex_flow(indicator_obj.get(), LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(indicator_obj.get(), LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    // Event
    ESP_UTILS_CHECK_FALSE_RETURN(_system_context.registerDateUpdateEventCallback(onDataUpdateEventCallback, this), false,
                                 "Register data update event callback failed");

    /* Save objects */
    _main_obj = main_obj;
    _table_obj = table_obj;
    _indicator_obj = indicator_obj;
    _mix_objs = mix_objs;

    /* Update */
    ESP_UTILS_CHECK_FALSE_GOTO(updateByNewData(), err, "Update failed");

    /* Other operations */
    ESP_UTILS_CHECK_FALSE_RETURN(scrollToPage(0), false, "Change to default screen failed");
    ESP_UTILS_CHECK_FALSE_RETURN(updateActiveSpot(), false, "Update active spot failed");

    return true;

err:
    ESP_UTILS_CHECK_FALSE_RETURN(del(), false, "Delete failed");

    return false;
}

bool AppLauncher::del(void)
{
    bool ret = true;

    ESP_UTILS_LOGD("Delete(0x%p)", this);

    if (!checkInitialized()) {
        return true;
    }

    if (_system_context.checkCoreInitialized() && !_system_context.unregisterDateUpdateEventCallback(onDataUpdateEventCallback, this)) {
        ESP_UTILS_LOGE("Unregister data update event callback failed");
        ret = false;
    }

    _main_obj.reset();
    _table_obj.reset();
    _indicator_obj.reset();
    _mix_objs.clear();
    _id_mix_icon_map.clear();

    return ret;
}

bool AppLauncher::addIcon(uint8_t page_index, const AppLauncherIcon::Info &info)
{
    int table_last_page_index = _table_current_page_index;
    MixIcon mix_icon = {};

    ESP_UTILS_LOGD("Add icon(%d) to table(%d)", info.id, page_index);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");
    ESP_UTILS_CHECK_NULL_RETURN(info.name, false, "Invalid icon name");
    ESP_UTILS_CHECK_FALSE_RETURN(page_index < _mix_objs.size(), false, "Table index out of range");

    mix_icon.target_page_index = page_index;
    if (_mix_objs[page_index].page_icon_count >= _table_page_icon_count_max) {
        for (size_t i = 0; i < _mix_objs.size(); i++) {
            if (!checkTableFull(i)) {
                page_index = i;
                break;
            }
        }
        if (_mix_objs[page_index].page_icon_count >= _table_page_icon_count_max) {
            ESP_UTILS_LOGW("All table pages are full, create a new page");
            page_index = _mix_objs.size();
            ESP_UTILS_CHECK_FALSE_RETURN(createMixObject(_table_obj, _indicator_obj, _mix_objs), false,
                                         "Create mix object failed");
            ESP_UTILS_CHECK_FALSE_RETURN(updateMixByNewData(page_index, _mix_objs), false,
                                         "Update mix object style failed");
            _table_current_page_index = page_index;
            ESP_UTILS_CHECK_FALSE_RETURN(scrollToPage(table_last_page_index), false, "Scroll to page failed");
        }
    }
    mix_icon.current_page_index = page_index;

    mix_icon.icon = make_shared<AppLauncherIcon>(_system_context, info, _data.icon);
    ESP_UTILS_CHECK_NULL_RETURN(mix_icon.icon, false, "Create icon failed");

    ESP_UTILS_CHECK_FALSE_RETURN(mix_icon.icon->begin(_mix_objs[page_index].page_obj.get()), false,
                                 "Begin icon failed");

    auto res = _id_mix_icon_map.insert(pair<int, MixIcon>(info.id, mix_icon));
    ESP_UTILS_CHECK_FALSE_RETURN(res.second, false, "Insert icon failed");

    _mix_objs[page_index].page_icon_count++;

    /* A new icon is laid out at home by its COLUMN flex. If the
     * launcher is rotated, force the layout (so the capture in
     * AppLauncherIcon::applyRotation reads the new icon's home
     * centres) and re-apply the rotation to the whole launcher —
     * the new icon included. */
    if (_rotation_deg != 0) {
        lv_obj_update_layout(mix_icon.icon->getMainObj());
        ESP_UTILS_CHECK_FALSE_RETURN(applyRotation(_rotation_deg), false, "Re-apply rotation failed");
    }

    return true;
}

bool AppLauncher::removeIcon(int id)
{
    uint8_t current_page_index = 0;

    ESP_UTILS_LOGD("Remove icon(%d)", id);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    auto res = _id_mix_icon_map.find(id);
    ESP_UTILS_CHECK_FALSE_RETURN(res != _id_mix_icon_map.end(), false, "Icon not found");
    ESP_UTILS_CHECK_NULL_RETURN(res->second.icon, false, "Invalid icon");
    current_page_index = res->second.current_page_index;
    ESP_UTILS_CHECK_VALUE_RETURN(current_page_index, 0, (int)_mix_objs.size() - 1, false, "Table index out of range");

    _mix_objs[current_page_index].page_icon_count--;
    _id_mix_icon_map.erase(id);

    if ((_mix_objs[current_page_index].page_icon_count == 0) && (_mix_objs.size() > _data.table.default_num)) {
        ESP_UTILS_CHECK_FALSE_RETURN(destoryMixObject(current_page_index, _mix_objs), false, "Destroy mix object failed");
    }

    return true;
}

bool AppLauncher::changeIconTable(int id, uint8_t new_table_index)
{
    ESP_UTILS_LOGD("Change icon(%d) table to %d", id, new_table_index);
    ESP_UTILS_CHECK_VALUE_RETURN(new_table_index, 0, (int)_mix_objs.size(), false, "Table index out of range");
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    auto res = _id_mix_icon_map.find(id);
    ESP_UTILS_CHECK_FALSE_RETURN(res != _id_mix_icon_map.end(), false, "Icon not found");
    ESP_UTILS_CHECK_NULL_RETURN(res->second.icon, false, "Invalid icon");

    ESP_UTILS_CHECK_FALSE_RETURN(res->second.icon->del(), false, "Delete icon failed");
    ESP_UTILS_CHECK_FALSE_RETURN(res->second.icon->begin(_mix_objs[new_table_index].page_obj.get()), false,
                                 "Begin icon failed");

    if (res->second.current_page_index < (int)_mix_objs.size()) {
        _mix_objs[res->second.current_page_index].page_icon_count--;
    }
    _mix_objs[new_table_index].page_icon_count++;
    res->second.current_page_index = new_table_index;

    return true;
}

bool AppLauncher::scrollToPage(uint8_t index)
{
    ESP_UTILS_LOGD("Scroll to page(%d)", index);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");
    ESP_UTILS_CHECK_VALUE_RETURN(index, 0, (int)_mix_objs.size() - 1, false, "Table index out of range");

    if (_table_current_page_index == index) {
        return true;
    }

    lv_obj_add_flag(_table_obj.get(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_scroll_to_view_recursive(_mix_objs[index].page_obj.get(), _data.flags.enable_table_scroll_anim ?
                                    LV_ANIM_ON : LV_ANIM_OFF);
    lv_obj_clear_flag(_table_obj.get(), LV_OBJ_FLAG_SCROLLABLE);

    _table_current_page_index = index;

    ESP_UTILS_CHECK_FALSE_RETURN(updateActiveSpot(), false, "Update active spot failed");

    return true;
}

bool AppLauncher::scrollToRightPage(void)
{
    ESP_UTILS_LOGD("Current page is %d, scroll to right page", _table_current_page_index);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    int next_page_index = _table_current_page_index + 1;
    if (next_page_index >= (int)_mix_objs.size()) {
        ESP_UTILS_LOGD("The current page is the last page");
        return true;
    }

    // Avoid click the next page icon when the scroll is not finished
    ESP_UTILS_CHECK_FALSE_RETURN(
        togglePageIconClickable(next_page_index, false), false, "Toggle next page icon clickable failed"
    );

    return scrollToPage(next_page_index);
}

bool AppLauncher::scrollToLeftPage(void)
{
    ESP_UTILS_LOGD("Current page is %d, scroll to left page", _table_current_page_index);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    int next_page_index = _table_current_page_index - 1;
    if (next_page_index < 0) {
        ESP_UTILS_LOGD("The current page is the last page");
        return true;
    }

    // Avoid click the next page icon when the scroll is not finished
    ESP_UTILS_CHECK_FALSE_RETURN(
        togglePageIconClickable(next_page_index, false), false, "Toggle next page icon clickable failed"
    );

    return scrollToPage(next_page_index);
}

bool AppLauncher::applyRotation(int deg)
{
    ESP_UTILS_LOGD("Apply rotation(%d)", deg);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");
    ESP_UTILS_CHECK_FALSE_RETURN((deg == 0) || (deg == 90) || (deg == 180) || (deg == 270), false,
                                 "Invalid rotation(%d)", deg);
    ESP_UTILS_LOGI("Apply rotation(%d): page %d, scroll (%d, %d)", deg, _table_current_page_index,
                   lv_obj_get_scroll_x(_table_obj.get()), lv_obj_get_scroll_y(_table_obj.get()));

    /* All geometry below is the 466x466 home layout transposed. The
     * screen is square, so transposing swaps w/h and the rotated
     * layout still fills it exactly. The rotation centre is the
     * screen centre; the table and indicator sit at the screen
     * origin at home, so their home centres are screen centres too.
     * 0/180 restore the home layout (180 is the panel flip, the host
     * does not move anything). */
    const int scr_w = _data.main.size.width;
    const int scr_h = _data.main.size.height;
    const int ccx = scr_w / 2;
    const int ccy = scr_h / 2;
    const int table_w = _data.table.size.width;
    const int table_h = _data.table.size.height;
    const int ind_w = _data.indicator.main_size.width;
    const int ind_h = _data.indicator.main_size.height;
    const int ind_bottom = _data.indicator.main_layout_bottom_offset;
    const int icon_w = _data.icon.main.size.width;
    const int icon_h = _data.icon.main.size.height;
    const bool rotated = (deg == 90 || deg == 270);
    const int app_num_hor = table_w / icon_w;
    const int app_num_ver = table_h / icon_h;
    ESP_UTILS_CHECK_FALSE_RETURN(app_num_hor > 0 && app_num_ver > 0, false, "Invalid app number");
    /* Same pads as updateByNewData: the gap between icons, and the
     * inset of the first icon in its row/column. */
    const int pad_col = (table_w - app_num_hor * icon_w) / (app_num_hor + 1);
    const int pad_row = (table_h - app_num_ver * icon_h) / (app_num_ver + 1);

    /* Table: 466x360 ROW at home, 360x466 COLUMN when rotated — the
     * pages stack vertically, so the swipe becomes a vertical scroll
     * (snap_y instead of snap_x). Placed by its centre: at 90 deg it
     * fills the left strip, at 270 deg the right strip. */
    lv_obj_set_size(_table_obj.get(), rotated ? table_h : table_w, rotated ? table_w : table_h);
    lv_obj_set_flex_flow(_table_obj.get(), rotated ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(_table_obj.get(),
                          rotated ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER,
                          rotated ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER,
                          rotated ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_snap_x(_table_obj.get(), rotated ? LV_SCROLL_SNAP_NONE : LV_SCROLL_SNAP_CENTER);
    lv_obj_set_scroll_snap_y(_table_obj.get(), rotated ? LV_SCROLL_SNAP_CENTER : LV_SCROLL_SNAP_NONE);

    /* Indicator: 466x80 ROW at the bottom at home, 80x466 COLUMN on
     * the right edge (90 deg) or the left edge (270 deg). The gap
     * between spots runs along the column now, so pad_row takes the
     * pad_column value. */
    lv_obj_set_size(_indicator_obj.get(), rotated ? ind_h : ind_w, rotated ? ind_w : ind_h);
    lv_obj_set_flex_flow(_indicator_obj.get(), rotated ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(_indicator_obj.get(), rotated ? 0 : _data.indicator.main_layout_column_pad, 0);
    lv_obj_set_style_pad_row(_indicator_obj.get(), rotated ? _data.indicator.main_layout_column_pad : 0, 0);

    /* Pages: 466x360 ROW_WRAP at home, 360x466 when rotated, with
     * the icons placed by hand (layout NONE — the flex would fight
     * the manual placement; there is no LV_FLEX_FLOW_NONE in LVGL 9).
     * The page fills its page_main either way. */
    for (size_t i = 0; i < _mix_objs.size(); i++) {
        lv_obj_set_size(_mix_objs[i].page_main_obj.get(), rotated ? table_h : table_w,
                        rotated ? table_w : table_h);
        lv_obj_set_size(_mix_objs[i].page_obj.get(), rotated ? table_h : table_w, rotated ? table_w : table_h);
        if (rotated) {
            lv_obj_set_layout(_mix_objs[i].page_obj.get(), LV_LAYOUT_NONE);
        } else {
            lv_obj_set_flex_flow(_mix_objs[i].page_obj.get(), LV_FLEX_FLOW_ROW_WRAP);
        }
    }

    /* Reset the scroll BEFORE the flex re-runs: the table's pages
     * are positioned by the flex PLUS the table's scroll offset, so
     * re-running the flex with the stale scroll from the previous
     * orientation lands the pages off-screen (x = -699 at 0/180,
     * +699 at 90, +805 at 270). 0 is always within bounds, so the
     * reset cannot be clamped, and the re-scroll below then restores
     * the current page from a known state. */
    lv_obj_scroll_to_x(_table_obj.get(), 0, LV_ANIM_OFF);
    lv_obj_scroll_to_y(_table_obj.get(), 0, LV_ANIM_OFF);

    /* Flush the layout BEFORE place_centre: lv_obj_set_size only
     * sets the STYLE width/height — lv_obj_get_width/height read
     * obj->coords, which stay at the OLD size until a layout
     * refresh. Placing the table/indicator before the flush
     * computed the top-left from the stale dimensions, landing the
     * table 53 px off at 90/270 (and 180 via 90): the top row cut
     * off, the bottom half empty (build #72). lv_obj_update_layout
     * refreshes the whole screen, so one call covers the table,
     * the indicator and the pages. The flush also lays the icons'
     * cells out at home by their COLUMN flex, so the capture in
     * AppLauncherIcon::applyRotation reads their home centres,
     * and the pages are at their transposed positions before the
     * scroll below. */
    lv_obj_update_layout(_table_obj.get());

    /* Table centre, then place it — the flush above means
     * place_centre reads the NEW dimensions. */
    int nx = 0;
    int ny = 0;
    launcher_rotation::rotate_point(ccx, ccy, ccx, table_h / 2, deg, nx, ny);
    launcher_rotation::place_centre(_table_obj.get(), nx, ny);
    /* The table's top-left in the transposed layout. The icons below
     * are placed page-local, so their rotated screen centre must be
     * offset by it: at 90 deg the table sits at (0,0) and the offset
     * is a no-op, but at 270 deg it sits at (106,0) — without the
     * offset two icons would land at screen x=482 (off-screen) and
     * the other two in the wrong column. */
    const int table_x0 = nx - (rotated ? table_h : table_w) / 2;
    const int table_y0 = ny - (rotated ? table_w : table_h) / 2;

    /* Indicator centre, then place it (same fresh-size reason). */
    launcher_rotation::rotate_point(ccx, ccy, ccx, scr_h - ind_bottom - ind_h / 2, deg, nx, ny);
    launcher_rotation::place_centre(_indicator_obj.get(), nx, ny);

    /* The scroll offset does not survive the transpose: at home the
     * table is scrolled horizontally to the current page, transposed
     * the pages stack vertically. Re-scroll to the current page so
     * the same page stays in front. (scrollToPage would early-return
     * — the page index did not change — so scroll directly.) This
     * runs BEFORE the icon loop on purpose: nothing below may skip
     * it, and _rotation_deg is set here too, so a single failing
     * icon can no longer leave the launcher half-transposed with
     * pages off-screen and the rotation service retrying forever. */
    if (_table_current_page_index >= 0 && _table_current_page_index < (int)_mix_objs.size()) {
        lv_obj_add_flag(_table_obj.get(), LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_scroll_to_view_recursive(_mix_objs[_table_current_page_index].page_obj.get(), LV_ANIM_OFF);
        lv_obj_clear_flag(_table_obj.get(), LV_OBJ_FLAG_SCROLLABLE);
    }

    _rotation_deg = deg;

    /* Icons: each cell's home centre comes from its ordinal in the
     * page (its child index in page_obj — insertion order, which is
     * the flex order at home) and the flex pads. Rotate it around
     * the screen centre, then offset by the table's top-left to get
     * the page-local centre. For other pages the scroll translates
     * the whole page, so the page-local transposed position is
     * correct when that page scrolls into view. */
    for (auto &id_icon : _id_mix_icon_map) {
        AppLauncherIcon *icon = id_icon.second.icon.get();
        if (!icon || !icon->checkInitialized()) {
            continue;
        }
        lv_obj_t *cell = icon->getMainObj();
        if (!cell) {
            continue;
        }
        const int ordinal = lv_obj_get_index(cell);
        const int col = ordinal % app_num_hor;
        const int row = ordinal / app_num_hor;
        const int home_cx = pad_col + col * (icon_w + pad_col) + icon_w / 2;
        const int home_cy = pad_row + row * (icon_h + pad_row) + icon_h / 2;
        launcher_rotation::rotate_point(ccx, ccy, home_cx, home_cy, deg, nx, ny);
        /* Page-local: the rotated centre is in screen coordinates,
         * and the page sits at the table's top-left (table_x0,
         * table_y0) — see the comment above. */
        if (!icon->applyRotation(deg, nx - table_x0, ny - table_y0)) {
            /* One bad icon must not abort the whole rotation: the
             * re-scroll above and _rotation_deg are already done,
             * so the launcher stays usable and the rotation service
             * does not retry this call forever. */
            ESP_UTILS_LOGW("Apply icon(%d) rotation failed; continuing", id_icon.first);
        }
    }

    ESP_UTILS_LOGI("Apply rotation(%d) done: page %d, scroll (%d, %d)", deg, _table_current_page_index,
                   lv_obj_get_scroll_x(_table_obj.get()), lv_obj_get_scroll_y(_table_obj.get()));
    ESP_UTILS_CHECK_FALSE_RETURN(updateActiveSpot(), false, "Update active spot failed");

    return true;
}

bool AppLauncher::checkVisible(void) const
{
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    return lv_obj_is_visible(_main_obj.get());
}

bool AppLauncher::checkPointInsideMain(lv_point_t &point) const
{
    lv_area_t area = {};

    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    lv_obj_refr_pos(_main_obj.get());
    lv_obj_get_coords(_main_obj.get(), &area);

    return _lv_area_is_point_on(&area, &point, lv_obj_get_style_radius(_main_obj.get(), LV_PART_MAIN));
}

bool AppLauncher::calibrateData(const gui::StyleSize &screen_size, const base::Display &display, AppLauncherData &data)
{
    int parent_w = 0;
    int parent_h = 0;
    const gui::StyleSize *parent_size = nullptr;

    ESP_UTILS_LOGD("Calibrate data");

    /* Main */
    parent_size = &screen_size;
    parent_w = parent_size->width;
    parent_h = parent_size->height;
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.main.size), false,
                                 "Invalid main size");
    ESP_UTILS_CHECK_VALUE_RETURN(data.main.y_start, 0, parent_h - 1, false, "Invalid main y start");
    ESP_UTILS_CHECK_VALUE_RETURN(data.main.y_start + data.main.size.height, 1, parent_h, false,
                                 "Main height is out of range");

    /* Table */
    parent_size = &data.main.size;
    parent_w = parent_size->width;
    parent_h = parent_size->height;
    ESP_UTILS_CHECK_FALSE_RETURN(data.table.default_num > 0, false, "Invalid table default number");
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.table.size), false,
                                 "Invalid table size");

    /* Spot */
    parent_size = &data.main.size;
    parent_w = parent_size->width;
    parent_h = parent_size->height;
    // Main
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.indicator.main_size), false,
                                 "Invalid spot main size");
    ESP_UTILS_CHECK_VALUE_RETURN(data.indicator.main_layout_column_pad, 1, parent_w, false,
                                 "Invalid spot main layout column pad");
    ESP_UTILS_CHECK_VALUE_RETURN(data.indicator.main_layout_bottom_offset, 0, parent_h, false,
                                 "Invalid spot main layout bottom offset");
    // Icon
    parent_size = &data.indicator.main_size;
    parent_w = parent_size->width;
    parent_h = parent_size->height;
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.indicator.spot_inactive_size), false,
                                 "Invalid spot icon inactive size");
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.indicator.spot_active_size), false,
                                 "Invalid spot icon active size");

    /* Launcher Icon */
    // Main
    parent_size = &data.table.size;
    parent_w = parent_size->width;
    parent_h = parent_size->height;
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.icon.main.size), false,
                                 "Invalid launcher icon main size");
    ESP_UTILS_CHECK_VALUE_RETURN(data.icon.main.layout_row_pad, 1, data.icon.main.size.height, false,
                                 "Invalid launcher icon main layout row pad");
    // Image
    parent_size = &data.icon.main.size;
    parent_w = parent_size->width;
    parent_h = parent_size->height;
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.icon.image.default_size), false,
                                 "Invalid launcher icon image default size");
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreObjectSize(*parent_size, data.icon.image.press_size), false,
                                 "Invalid launcher icon image press size");
    // Label
    ESP_UTILS_CHECK_FALSE_RETURN(display.calibrateCoreFont(nullptr, data.icon.label.text_font), false,
                                 "Invalid label text font");

    return true;
}

bool AppLauncher::createMixObject(gui::LvObjSharedPtr &table_obj, gui::LvObjSharedPtr &indicator_obj,
                                  vector<MixObject> &mix_objs)
{
    gui::LvObjSharedPtr page_main_obj = nullptr;
    gui::LvObjSharedPtr page_obj = nullptr;
    gui::LvObjSharedPtr spot_obj = nullptr;

    ESP_UTILS_LOGD("Create mix object");
    ESP_UTILS_CHECK_NULL_RETURN(table_obj.get(), false, "Invalid table object");
    ESP_UTILS_CHECK_NULL_RETURN(indicator_obj.get(), false, "Invalid indicator object");

    page_main_obj = ESP_BROOKESIA_LV_OBJ(obj, table_obj.get());
    ESP_UTILS_CHECK_NULL_RETURN(page_main_obj, false, "Create page_main_obj failed");
    page_obj = ESP_BROOKESIA_LV_OBJ(obj, page_main_obj.get());
    ESP_UTILS_CHECK_NULL_RETURN(page_obj, false, "Create page_obj failed");
    spot_obj = ESP_BROOKESIA_LV_OBJ(obj, indicator_obj.get());
    ESP_UTILS_CHECK_NULL_RETURN(spot_obj, false, "Create spot_obj failed");

    lv_obj_add_style(page_main_obj.get(), _system_context.getDisplay().getCoreContainerStyle(), 0);
    lv_obj_add_flag(page_main_obj.get(), LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_center(page_obj.get());
    lv_obj_add_style(page_obj.get(), _system_context.getDisplay().getCoreContainerStyle(), 0);
    lv_obj_set_flex_flow(page_obj.get(), LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(page_obj.get(), LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(page_obj.get(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page_obj.get(), LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_add_style(spot_obj.get(), _system_context.getDisplay().getCoreContainerStyle(), 0);
    lv_obj_set_style_radius(spot_obj.get(), LV_RADIUS_CIRCLE, 0);

    mix_objs.push_back({0, page_main_obj, page_obj, spot_obj});

    return true;
}

bool AppLauncher::destoryMixObject(uint8_t index, vector <MixObject> &mix_objs)
{
    ESP_UTILS_LOGD("Destroy mix object(%d)", index);
    ESP_UTILS_CHECK_VALUE_RETURN(index, 0, (int)mix_objs.size() - 1, false, "Table page index out of range");
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    mix_objs.erase(mix_objs.begin() + index);

    return true;
}

bool AppLauncher::updateMixByNewData(uint8_t index, vector<MixObject> &mix_objs)
{
    ESP_UTILS_LOGD("Update mix object(%d) style", index);
    ESP_UTILS_CHECK_VALUE_RETURN(index, 0, (int)mix_objs.size() - 1, false, "Table page index out of range");

    gui::LvObjSharedPtr &page_main_obj = mix_objs[index].page_main_obj;
    gui::LvObjSharedPtr &page_obj = mix_objs[index].page_obj;
    gui::LvObjSharedPtr &spot_obj = mix_objs[index].spot_obj;

    // Table
    lv_obj_set_size(page_main_obj.get(), _data.table.size.width, _data.table.size.height);
    // lv_obj_set_size(page_obj.get(), _table_page_width, _table_page_height);
    lv_obj_set_style_pad_row(page_obj.get(), _table_page_pad_row, 0);
    lv_obj_set_style_pad_ver(page_obj.get(), _table_page_pad_row, 0);
    lv_obj_set_style_pad_column(page_obj.get(), _table_page_pad_column, 0);
    lv_obj_set_style_pad_hor(page_obj.get(), _table_page_pad_column, 0);
    lv_obj_set_size(page_obj.get(), _data.table.size.width, _data.table.size.height);
    // Indicator
    lv_obj_set_size(spot_obj.get(), _data.indicator.spot_inactive_size.width, _data.indicator.spot_inactive_size.height);
    lv_obj_set_style_bg_color(spot_obj.get(), lv_color_hex(_data.indicator.spot_active_background_color.color),
                              ESP_BROOKESIA_APP_LAUNCHER_SPOT_ACTIVE_STATE);
    lv_obj_set_style_bg_opa(spot_obj.get(), _data.indicator.spot_active_background_color.opacity,
                            ESP_BROOKESIA_APP_LAUNCHER_SPOT_ACTIVE_STATE);
    lv_obj_set_style_bg_color(spot_obj.get(), lv_color_hex(_data.indicator.spot_inactive_background_color.color),
                              ESP_BROOKESIA_APP_LAUNCHER_SPOT_INACTIVE_STATE);
    lv_obj_set_style_bg_opa(spot_obj.get(), _data.indicator.spot_inactive_background_color.opacity,
                            ESP_BROOKESIA_APP_LAUNCHER_SPOT_INACTIVE_STATE);

    return true;
}

bool AppLauncher::togglePageIconClickable(uint8_t page_index, bool clickable)
{
    ESP_UTILS_LOGD("Toggle page(%d) icon %s", page_index, clickable ? "clickable" : "unclickable");
    ESP_UTILS_CHECK_VALUE_RETURN(page_index, 0, (int)_mix_objs.size() - 1, false, "Table page index out of range");

    for (auto &icon : _id_mix_icon_map) {
        if (icon.second.current_page_index == page_index) {
            ESP_UTILS_CHECK_FALSE_RETURN(
                icon.second.icon->toggleClickable(clickable), false, "Toggle icon clickable failed"
            );
        }
    }

    return true;
}

bool AppLauncher::toggleCurrentPageIconClickable(bool clickable)
{
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");
    ESP_UTILS_LOGD("Toggle current page icon %s", clickable ? "clickable" : "unclickable");

    return togglePageIconClickable(_table_current_page_index, clickable);
}

bool AppLauncher::checkTableFull(uint8_t page_index) const
{
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");
    ESP_UTILS_CHECK_VALUE_RETURN(page_index, 0, (int)_mix_objs.size() - 1, false, "Table index out of range");

    return (_mix_objs[page_index].page_icon_count >= _table_page_icon_count_max);
}

bool AppLauncher::updateActiveSpot(void)
{
    ESP_UTILS_LOGD("Update active spot");
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    for (size_t i = 0; i < _mix_objs.size(); i++) {
        if ((int)i == _table_current_page_index) {
            lv_obj_add_state(_mix_objs[i].spot_obj.get(), ESP_BROOKESIA_APP_LAUNCHER_SPOT_ACTIVE_STATE);
            /* Transposed (90/270): the indicator is a vertical column,
             * so the active pill runs vertically — swap w/h. The
             * inactive spot is square, so it needs no swap. */
            if (_rotation_deg == 90 || _rotation_deg == 270) {
                lv_obj_set_size(_mix_objs[i].spot_obj.get(), _data.indicator.spot_active_size.height,
                                _data.indicator.spot_active_size.width);
            } else {
                lv_obj_set_size(_mix_objs[i].spot_obj.get(), _data.indicator.spot_active_size.width,
                                _data.indicator.spot_active_size.height);
            }
        } else {
            lv_obj_clear_state(_mix_objs[i].spot_obj.get(), ESP_BROOKESIA_APP_LAUNCHER_SPOT_ACTIVE_STATE);
            lv_obj_set_size(_mix_objs[i].spot_obj.get(), _data.indicator.spot_inactive_size.width,
                            _data.indicator.spot_inactive_size.height);
        }
    }

    return true;
}

bool AppLauncher::updateByNewData(void)
{
    uint8_t app_num_hor = 0;
    uint8_t app_num_ver = 0;
    uint8_t new_table_num = 0;
    uint8_t old_table_num = 0;
    uint8_t new_table_icon_count_max = 0;
    uint8_t old_table_icon_count_max = 0;

    ESP_UTILS_LOGD("Update(0x%p)", this);
    ESP_UTILS_CHECK_FALSE_RETURN(checkInitialized(), false, "Not initialized");

    // Calculate the max amount of app's icons in column and row.
    app_num_hor = _data.table.size.width / _data.icon.main.size.width;
    app_num_ver = _data.table.size.height / _data.icon.main.size.height;
    ESP_UTILS_CHECK_FALSE_RETURN(app_num_hor > 0 && app_num_ver > 0, false, "Invalid app number");
    new_table_icon_count_max = app_num_hor * app_num_ver;
    new_table_num = max((int)_data.table.default_num, (int)(_id_mix_icon_map.size() + new_table_icon_count_max - 1) /
                        new_table_icon_count_max);
    old_table_num = _mix_objs.size();
    old_table_icon_count_max = _table_page_icon_count_max;

    // Save the new table pad size and icon count max
    _table_page_pad_column = (_data.table.size.width - app_num_hor * _data.icon.main.size.width) / (app_num_hor + 1);
    _table_page_pad_row = (_data.table.size.height - app_num_ver * _data.icon.main.size.height) / (app_num_ver + 1);
    _table_page_icon_count_max = new_table_icon_count_max;

    // Check if the table number is changed
    if (old_table_num > new_table_num) {
        ESP_UTILS_LOGW("The table number is too large, change: %d->%d", old_table_num, new_table_num);
        for (auto &id_icon : _id_mix_icon_map) {
            // Check if the icons need to be moved to the new tables
            if (id_icon.second.current_page_index >= new_table_num) {
                // Process the icons which table index is out of range
                for (int i = 0; i < new_table_num; i++) {
                    if (!checkTableFull(i)) {
                        ESP_UTILS_LOGD("Change icon(%d) table: %d->%d", id_icon.first, id_icon.second.current_page_index, i);
                        ESP_UTILS_CHECK_FALSE_RETURN(changeIconTable(id_icon.first, i), false, "Change icon table failed");
                        id_icon.second.current_page_index = i;
                        break;
                    }
                }
                ESP_UTILS_CHECK_FALSE_RETURN(id_icon.second.current_page_index < new_table_num, false,
                                             "Change icon table failed");
                continue;
            }
        }
        // If the new table number is less than the old table number, remove the old tables
        for (int i = new_table_num; i < old_table_num; i++) {
            ESP_UTILS_CHECK_FALSE_RETURN(destoryMixObject(i, _mix_objs), false, "Destroy mix object(%d) failed", i);
        }
    } else if (old_table_num < new_table_num) {
        ESP_UTILS_LOGW("The table number is insufficient, change: %d->%d", old_table_num, new_table_num);
        // If the new table number is greater than the old table number, add the new tables
        for (int i = old_table_num; i < new_table_num; i++) {
            ESP_UTILS_CHECK_FALSE_RETURN(createMixObject(_table_obj, _indicator_obj, _mix_objs), false,
                                         "Create mix object failed");
        }
    }
    // Check if the icon table is full
    if (old_table_icon_count_max > new_table_icon_count_max) {
        for (auto it = _id_mix_icon_map.rbegin(); it != _id_mix_icon_map.rend(); it++) {
            // Check if the icons need to be moved to the new tables
            if (_mix_objs[it->second.current_page_index].page_icon_count > new_table_icon_count_max) {
                // Move the redundant icons to other tables
                for (int i = 0; i < new_table_num; i++) {
                    if (!checkTableFull(i)) {
                        ESP_UTILS_LOGD("Change icon(%d) table: %d->%d", it->first, it->second.current_page_index, i);
                        ESP_UTILS_CHECK_FALSE_RETURN(changeIconTable(it->first, i), false, "Change icon table failed");
                        it->second.current_page_index = i;
                        break;
                    }
                    ESP_UTILS_CHECK_FALSE_RETURN(i < new_table_num - 1, false, "All tables are full");
                }
            }
        }
    }

    /* Update object style */
    // Main
    lv_obj_set_size(_main_obj.get(), _data.main.size.width, _data.main.size.height);
    lv_obj_align(_main_obj.get(), LV_ALIGN_TOP_MID, 0, _data.main.y_start);
    // Table
    lv_obj_set_size(_table_obj.get(), _data.table.size.width, _data.table.size.height);
    // Indicator
    lv_obj_set_size(_indicator_obj.get(), _data.indicator.main_size.width, _data.indicator.main_size.height);
    lv_obj_set_style_pad_column(_indicator_obj.get(), _data.indicator.main_layout_column_pad, 0);
    lv_obj_align(_indicator_obj.get(), LV_ALIGN_BOTTOM_MID, 0, -_data.indicator.main_layout_bottom_offset);
    // Mix
    for (size_t i = 0; i < _mix_objs.size(); i++) {
        ESP_UTILS_CHECK_FALSE_RETURN(updateMixByNewData(i, _mix_objs), false, "Update mix object(%d) style failed",
                                     (int)i);
    }
    ESP_UTILS_CHECK_FALSE_RETURN(updateActiveSpot(), false, "Update active spot failed");
    // Icon
    for (auto &id_icon : _id_mix_icon_map) {
        // Process the icons which current table index is not equal to target table index
        if (id_icon.second.target_page_index != id_icon.second.current_page_index) {
            ESP_UTILS_LOGD("Try to change icon(%d) table: %d->%d", id_icon.first, id_icon.second.current_page_index,
                           id_icon.second.target_page_index);
            if (!checkTableFull(id_icon.second.target_page_index)) {
                ESP_UTILS_CHECK_FALSE_RETURN(changeIconTable(id_icon.first, id_icon.second.target_page_index), false,
                                             "Change icon table failed");
                id_icon.second.current_page_index = id_icon.second.target_page_index;
                ESP_UTILS_LOGD("Change success");
                goto next;
            } else {
                ESP_UTILS_LOGD("Change icon table failed, table is full");
            }
        }
next:
        ESP_UTILS_CHECK_FALSE_RETURN(id_icon.second.icon->updateByNewData(), false, "Update icon style failed");
    }

    /* A data update resets sizes/pads (and icon geometry) to home;
     * re-apply the rotation so a rotated launcher stays rotated.
     * applyRotation is idempotent, so this is a no-op at 0 deg. */
    if (_rotation_deg != 0) {
        ESP_UTILS_CHECK_FALSE_RETURN(applyRotation(_rotation_deg), false, "Re-apply rotation failed");
    }

    return true;
}

void AppLauncher::onDataUpdateEventCallback(lv_event_t *event)
{
    AppLauncher *app_launcher = nullptr;

    ESP_UTILS_LOGD("Data update event callback");
    ESP_UTILS_CHECK_NULL_EXIT(event, "Invalid event object");

    app_launcher = (AppLauncher *)lv_event_get_user_data(event);
    ESP_UTILS_CHECK_NULL_EXIT(app_launcher, "Invalid app launcher object");

    ESP_UTILS_CHECK_FALSE_EXIT(app_launcher->updateByNewData(), "Update object style failed");
}

void AppLauncher::onPageTouchEventCallback(lv_event_t *event)
{
    AppLauncher *app_launcher = nullptr;

    ESP_UTILS_CHECK_NULL_EXIT(event, "Invalid event object");

    app_launcher = (AppLauncher *)lv_event_get_user_data(event);
    ESP_UTILS_CHECK_NULL_EXIT(app_launcher, "Invalid app launcher object");

    ESP_UTILS_LOGD("On page touch event callback");

    // Reset the clickable of the current page icon
    ESP_UTILS_CHECK_FALSE_EXIT(
        app_launcher->toggleCurrentPageIconClickable(true), "Toggle current page icon clickable failed"
    );
}

} // namespace esp_brookesia::systems::phone
