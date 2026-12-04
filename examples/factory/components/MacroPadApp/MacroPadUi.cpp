/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "MacroPadUi.hpp"

#include <stdio.h>

#include "MacroPadIcons.hpp"
#include "rotation_helper.hpp"

namespace esp_brookesia::apps {

namespace {

// Layout on the 466x466 round display. The grid is centered; the
// outermost key corners fall just outside the circle and are clipped
// by the panel (the icons sit well inside). The header rows and the
// footer stay on the wide chords, clear of the top/bottom arcs.
constexpr int kScreenPx = 466;
constexpr int kTitleY = 22;
constexpr int kUsbY = 54;
constexpr int kUsbDotXOfs = -62;   /* dot centre x = 233 - 62 = 171 */
constexpr int kUsbLabelXOfs = 8;   /* label centre x = 233 + 8 = 241 */
constexpr int kFooterY = 360;
constexpr int kReloadY = 394;
constexpr int kReloadW = 160;
constexpr int kReloadH = 36;
// The key face is the keycap photo, 72x72, filling the square button.
// The button itself carries no background color — the key is just the
// photo on the dark screen. No label text under the keys.
constexpr int kFacePx = 72;

constexpr uint32_t kColorBackground = 0x0E0E10;
constexpr uint32_t kColorTitle = 0xE8E8E8;
constexpr uint32_t kColorFooter = 0x9A9AA0;
constexpr uint32_t kColorUsbOk = 0x2E7D32;
constexpr uint32_t kColorUsbMissing = 0xB45309;
constexpr uint32_t kColorReloadBg = 0x2A2A2E;
constexpr uint32_t kColorReloadText = 0xE8E8E8;

lv_obj_t *create_plain(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

} // namespace

bool MacroPadUi::create(lv_obj_t *parent, KeyCallback key_cb, ReloadCallback reload_cb, void *ctx)
{
    _key_cb = key_cb;
    _reload_cb = reload_cb;
    _ctx = ctx;

    _root = create_plain(parent);
    lv_obj_set_size(_root, lv_pct(100), lv_pct(100));
    lv_obj_center(_root);
    lv_obj_set_style_bg_color(_root, lv_color_hex(kColorBackground), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_root, LV_OPA_COVER, LV_PART_MAIN);

    lv_obj_t *title = lv_label_create(_root);
    lv_label_set_text(title, "MACROPAD");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorTitle), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, kTitleY);
    _title = title;

    _usb_dot = create_plain(_root);
    lv_obj_set_size(_usb_dot, 12, 12);
    lv_obj_set_style_radius(_usb_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(_usb_dot, lv_color_hex(kColorUsbMissing), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_usb_dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_align(_usb_dot, LV_ALIGN_TOP_MID, kUsbDotXOfs, kUsbY + 3);

    _usb_label = lv_label_create(_root);
    lv_label_set_text(_usb_label, "No USB host");
    lv_obj_set_style_text_font(_usb_label, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_usb_label, lv_color_hex(kColorFooter), LV_PART_MAIN);
    lv_obj_align(_usb_label, LV_ALIGN_TOP_MID, kUsbLabelXOfs, kUsbY);

    for (int i = 0; i < MacroPadConfig::kKeyCount; i++) {
        int row = i / 5;
        int col = i % 5;
        int x = kGridX + col * (kKeyW + kKeyGap);
        int y = kGridY + row * (kKeyH + kKeyGap);
        KeyView &view = _keys[i];

        view.btn = lv_btn_create(_root);
        lv_obj_set_size(view.btn, kKeyW, kKeyH);
        lv_obj_set_pos(view.btn, x, y);
        lv_obj_set_style_radius(view.btn, 12, LV_PART_MAIN);
        lv_obj_set_style_shadow_opa(view.btn, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(view.btn, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(view.btn, 0, LV_PART_MAIN);
        // No background of its own: the key is just the photo. (The
        // pressed state stays transparent too — press feedback comes
        // from dimming the photo, see keyEventCallback.)
        lv_obj_set_style_bg_opa(view.btn, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(view.btn, LV_OPA_TRANSP, LV_STATE_PRESSED);
        lv_obj_set_user_data(view.btn, this);
        lv_obj_add_event_cb(view.btn, keyEventCallback, LV_EVENT_PRESSED,
                            reinterpret_cast<void *>((intptr_t)i));
        // Release restores the image opacity (see keyEventCallback).
        lv_obj_add_event_cb(view.btn, keyReleaseCallback, LV_EVENT_RELEASED,
                            reinterpret_cast<void *>((intptr_t)i));
        lv_obj_add_event_cb(view.btn, keyReleaseCallback, LV_EVENT_PRESS_LOST,
                            reinterpret_cast<void *>((intptr_t)i));

        view.img = lv_img_create(view.btn);
        lv_obj_set_size(view.img, kFacePx, kFacePx);
        lv_obj_center(view.img);
    }

    _footer = lv_label_create(_root);
    lv_label_set_text(_footer, "");
    lv_obj_set_style_text_font(_footer, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_footer, lv_color_hex(kColorFooter), LV_PART_MAIN);
    lv_label_set_long_mode(_footer, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(_footer, 380);
    lv_obj_set_style_text_align(_footer, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(_footer, LV_ALIGN_TOP_MID, 0, kFooterY);

    lv_obj_t *reload = lv_btn_create(_root);
    lv_obj_set_size(reload, kReloadW, kReloadH);
    lv_obj_align(reload, LV_ALIGN_TOP_MID, 0, kReloadY);
    lv_obj_set_style_radius(reload, 18, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(reload, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(reload, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(reload, lv_color_hex(kColorReloadBg), LV_PART_MAIN);
    lv_obj_add_event_cb(reload, reloadEventCallback, LV_EVENT_CLICKED, this);
    lv_obj_t *reload_label = lv_label_create(reload);
    lv_label_set_text(reload_label, "Reload config");
    lv_obj_set_style_text_font(reload_label, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(reload_label, lv_color_hex(kColorReloadText), LV_PART_MAIN);
    lv_obj_center(reload_label);
    _reload_btn = reload;
    _reload_label = reload_label;

    return true;
}

void MacroPadUi::destroy()
{
    _root = nullptr;
    _title = nullptr;
    _usb_dot = nullptr;
    _usb_label = nullptr;
    _footer = nullptr;
    _reload_btn = nullptr;
    _reload_label = nullptr;
    _rotation_deg = 0;
    for (int i = 0; i < MacroPadConfig::kKeyCount; i++) {
        _keys[i] = KeyView{};
    }
}

void MacroPadUi::applyRotation(int deg)
{
    if (!_root) {
        return;
    }
    _rotation_deg = deg;
    const int cx = kScreenPx / 2;
    const int cy = kScreenPx / 2;
    /* The glyphs spin by the drawing angle (opposite the display
     * rotation); 0/180 need none. Labels and keycap photos are not
     * tappable, so the transform is safe on them — the buttons
     * themselves are only repositioned, never transformed. */
    const int32_t rot = (deg == 90 || deg == 270) ? (int32_t)rotation_helper::drawing_angle(deg) * 10 : 0;
    auto rotate_label = [rot](lv_obj_t *label) {
        if (!label) {
            return;
        }
        lv_obj_set_style_transform_pivot_x(label, lv_pct(50), LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(label, lv_pct(50), LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(label, rot, LV_PART_MAIN);
    };
    int nx = 0;
    int ny = 0;
    /* Title: home centre (233, 22 + h/2) — the height is live, and
     * stable across rotations (the transform does not change the
     * object's height), so it is safe to read here. */
    if (_title) {
        rotation_helper::rotate_point(cx, cy, cx, kTitleY + lv_obj_get_height(_title) / 2, deg, nx, ny);
        rotation_helper::place_centre(_title, nx, ny);
        rotate_label(_title);
    }
    /* USB dot: 12x12, home centre (171, 63). USB label: home centre
     * (241, 54 + h/2). */
    if (_usb_dot) {
        rotation_helper::rotate_point(cx, cy, cx + kUsbDotXOfs, kUsbY + 3 + 6, deg, nx, ny);
        rotation_helper::place_centre(_usb_dot, nx, ny);
    }
    if (_usb_label) {
        rotation_helper::rotate_point(cx, cy, cx + kUsbLabelXOfs, kUsbY + lv_obj_get_height(_usb_label) / 2, deg,
                                     nx, ny);
        rotation_helper::place_centre(_usb_label, nx, ny);
        rotate_label(_usb_label);
    }
    /* Keys: home centre (37 + col*80 + 36, 99 + row*80 + 36). The
     * button moves; the keycap photo (a centred child) moves with it
     * and is spun upright. */
    for (int i = 0; i < MacroPadConfig::kKeyCount; i++) {
        KeyView &view = _keys[i];
        if (!view.btn) {
            continue;
        }
        const int row = i / 5;
        const int col = i % 5;
        const int hx = kGridX + col * (kKeyW + kKeyGap) + kKeyW / 2;
        const int hy = kGridY + row * (kKeyH + kKeyGap) + kKeyH / 2;
        rotation_helper::rotate_point(cx, cy, hx, hy, deg, nx, ny);
        rotation_helper::place_centre(view.btn, nx, ny);
        rotate_label(view.img);
    }
    /* Footer: home centre (233, 360 + h/2). Reload button: home
     * centre (233, 394 + 18); its label is centred in it, so it
     * moves with the button and only needs the glyph rotation. */
    if (_footer) {
        rotation_helper::rotate_point(cx, cy, cx, kFooterY + lv_obj_get_height(_footer) / 2, deg, nx, ny);
        rotation_helper::place_centre(_footer, nx, ny);
        rotate_label(_footer);
    }
    if (_reload_btn) {
        rotation_helper::rotate_point(cx, cy, cx, kReloadY + kReloadH / 2, deg, nx, ny);
        rotation_helper::place_centre(_reload_btn, nx, ny);
        rotate_label(_reload_label);
    }
}

void MacroPadUi::setConfig(const MacroPadConfig &config)
{
    if (!_root) {
        return;
    }
    for (int i = 0; i < MacroPadConfig::kKeyCount; i++) {
        const MacroPadKey &key = config.keys[i];
        KeyView &view = _keys[i];
        if (!view.btn) {
            continue;
        }
        const lv_image_dsc_t *dsc = macropad_icon_dsc(key.icon);
        if (dsc) {
            lv_img_set_src(view.img, dsc);
            lv_obj_clear_flag(view.img, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(view.img, LV_OBJ_FLAG_HIDDEN);
        }
        bool assigned = key.action.type != MacroPadAction::Type::None;
        view.assigned = assigned;
        lv_obj_set_style_img_opa(view.img, assigned ? LV_OPA_COVER : LV_OPA_40, LV_PART_MAIN);
        // No label text under the keys: the photo always fills the
        // button at full size.
        lv_img_set_zoom(view.img, LV_ZOOM_NONE);
        lv_obj_align(view.img, LV_ALIGN_CENTER, 0, 0);
    }
}

void MacroPadUi::setUsbConnected(bool connected)
{
    if (!_root) {
        return;
    }
    lv_obj_set_style_bg_color(_usb_dot, lv_color_hex(connected ? kColorUsbOk : kColorUsbMissing),
                              LV_PART_MAIN);
    lv_label_set_text(_usb_label, connected ? "USB connected" : "No USB host");
    /* The text change moves the label's width (and its centre, now
     * that place_centre forced the TOP_LEFT anchor) — re-apply the
     * rotation so it stays centred on its home position. */
    applyRotation(_rotation_deg);
}

void MacroPadUi::setFooter(const char *text)
{
    if (!_footer) {
        return;
    }
    lv_label_set_text(_footer, text ? text : "");
    /* The text change can change the wrapped height, which moves the
     * centre — re-apply the rotation so the footer stays on its home
     * position. */
    applyRotation(_rotation_deg);
}

void MacroPadUi::keyEventCallback(lv_event_t *e)
{
    // The key index rides in the event user data; the UI object rides on
    // the button itself (see create()).
    intptr_t index = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
    lv_obj_t *btn = lv_event_get_current_target_obj(e);
    MacroPadUi *ui = static_cast<MacroPadUi *>(lv_obj_get_user_data(btn));
    if (!ui || index < 0 || index >= MacroPadConfig::kKeyCount) {
        return;
    }
    // Press feedback: the button has no background, so dim the photo
    // itself while held.
    KeyView &view = ui->_keys[index];
    if (view.img) {
        lv_obj_set_style_img_opa(view.img, view.assigned ? LV_OPA_70 : LV_OPA_20,
                                 LV_PART_MAIN);
    }
    if (ui->_key_cb) {
        ui->_key_cb((int)index, ui->_ctx);
    }
}

void MacroPadUi::keyReleaseCallback(lv_event_t *e)
{
    intptr_t index = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
    lv_obj_t *btn = lv_event_get_current_target_obj(e);
    MacroPadUi *ui = static_cast<MacroPadUi *>(lv_obj_get_user_data(btn));
    if (!ui || index < 0 || index >= MacroPadConfig::kKeyCount) {
        return;
    }
    KeyView &view = ui->_keys[index];
    if (view.img) {
        lv_obj_set_style_img_opa(view.img, view.assigned ? LV_OPA_COVER : LV_OPA_40,
                                 LV_PART_MAIN);
    }
}

void MacroPadUi::reloadEventCallback(lv_event_t *e)
{
    MacroPadUi *ui = static_cast<MacroPadUi *>(lv_event_get_user_data(e));
    if (ui && ui->_reload_cb) {
        ui->_reload_cb(ui->_ctx);
    }
}

} // namespace esp_brookesia::apps
