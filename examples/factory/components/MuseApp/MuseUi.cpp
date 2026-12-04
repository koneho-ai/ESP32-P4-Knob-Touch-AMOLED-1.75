/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "MuseUi.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <math.h>

#include "app_fonts.h"
#include "board_app.h"
#include "imu_service.h"
#include "rotation_service.h"  /* rotation_service_get_rotation, for currentRotationDeg */
#include "rotation_helper.hpp"  /* rotate_point, for the voice-ring polygon */
#include "esp_heap_caps.h"
#include "esp_lcd_panel_commands.h"  /* LCD_CMD_MADCTL, for panel-level rotation */
#include "esp_lcd_panel_io.h"        /* esp_lcd_panel_io_tx_param, for MADCTL */
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "src/draw/lv_image_decoder_private.h"   /* custom decoder (dec->name) */
#include "src/misc/lv_area_private.h"            /* lv_area_intersect, for the ring */

extern "C" {
// No extern "C" guards of their own (SDK-verbatim headers).
#include "muse_mem.h"     // MUSE_BIG_CAPS
#include "muse_pixel.h"   // the avatar renderer
#include "esp_random.h"     // tap-reaction random clip pick
#include "qrcodegen.h"    // display.show_qr (Nayuki, MIT)
}

namespace esp_brookesia::apps {

static const char *TAG = "muse_ui";

namespace {

/*
 * Muse reaches LVGL as an image whose pixels are made on demand: a decoder
 * scales the 64 px grid up one strip of rows at a time, so the full-size
 * frame never sits in RAM and LVGL never runs its (slow) image transform.
 *
 * LVGL splits each refresh into a tile per draw unit and draws them at once,
 * each with its own open decoder, so each one takes its own strip: with one
 * shared strip, a tile blended rows the other had just scaled into it.
 * (SDK muse_ui.c, verbatim in structure.)
 */
#define STRIP_ROWS 16
#define STRIPS LV_DRAW_SW_DRAW_UNIT_CNT

#define MUSE_PIXEL_MAX_PX 512   /* muse_pixel_set_size's cap */
#define DIRTY_RECTS_MAX 8       /* with the voice ring and labels, well inside LVGL's 32 areas */
#define DIRTY_MERGE_PX 2048     /* pixels that cost about one walk of the widget tree */
#define RING_SLAB_ROWS 52

float clamp01(float v)
{
    return v < 0 ? 0 : (v > 1 ? 1 : v);
}

void setHidden(lv_obj_t *object, bool hidden)
{
    if (!object || lv_obj_has_flag(object, LV_OBJ_FLAG_HIDDEN) == hidden) {
        return;
    }
    if (hidden) {
        lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(object, LV_OBJ_FLAG_HIDDEN);
    }
}

void setLabelTextIfChanged(lv_obj_t *label, const char *text)
{
    if (!label) {
        return;
    }
    const char *value = text ? text : "";
    const char *current = lv_label_get_text(label);
    if (!current || strcmp(current, value) != 0) {
        lv_label_set_text(label, value);
    }
}

void copyText(char *destination, size_t capacity, const char *source)
{
    snprintf(destination, capacity, "%s", source ? source : "");
}

lv_obj_t *createPlain(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return obj;
}

/* The caption font the session's pixel pager measures with. The built-in
 * Montserrat 20 until preload() loads the app font (cached forever once
 * loaded, so this pointer stays valid and the pager never touches flash). */
const lv_font_t *s_caption_font = &lv_font_montserrat_20;

lv_image_dsc_t s_muse_src;
lv_draw_buf_t *s_strips[STRIPS];
bool s_strip_busy[STRIPS];
uint16_t *s_cells = nullptr;    /* each cell's colour as last invalidated */
uint16_t *s_cell_row = nullptr; /* one screen row of Muse */
bool s_cells_valid = false;
bool s_muse_dec_inited = false;
lv_obj_t *s_canvas = nullptr;   /* the avatar image object, while the UI is up */
lv_obj_t *s_ring_obj = nullptr; /* the progress ring, while the UI is up */
static uint16_t s_qr_dummy_buf[1] = {0xFFFF}; /* 1x1 canvas buffer while no QR is shown */

lv_result_t muse_dec_info(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc, lv_image_header_t *header)
{
    (void)dec;
    if (dsc->src != &s_muse_src) {
        return LV_RESULT_INVALID;
    }
    *header = s_muse_src.header;
    return LV_RESULT_OK;
}

/* LVGL holds its decoder lock around open and close. */
lv_result_t muse_dec_open(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc)
{
    (void)dec;
    for (int i = 0; i < STRIPS; i++) {
        if (!s_strip_busy[i]) {
            s_strip_busy[i] = true;
            dsc->user_data = s_strips[i];
            return LV_RESULT_OK;   /* the rest of the work is in get_area */
        }
    }
    return LV_RESULT_INVALID;
}

lv_result_t muse_dec_get_area(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc,
                              const lv_area_t *full, lv_area_t *area)
{
    (void)dec;
    int32_t y1 = area->y1 == LV_COORD_MIN ? full->y1 : area->y2 + 1;
    if (y1 > full->y2) {
        return LV_RESULT_INVALID;
    }
    int32_t y2 = LV_MIN(y1 + STRIP_ROWS - 1, full->y2);
    int32_t w = lv_area_get_width(full);
    lv_draw_buf_t *buf = lv_draw_buf_reshape(static_cast<lv_draw_buf_t *>(dsc->user_data),
                                             LV_COLOR_FORMAT_RGB565, w, y2 - y1 + 1, LV_STRIDE_AUTO);
    if (!buf) {
        return LV_RESULT_INVALID;
    }
    muse_pixel_scale((uint16_t *)buf->data, buf->header.stride / sizeof(uint16_t), full->x1, full->x2, y1, y2);
    area->x1 = full->x1;
    area->x2 = full->x2;
    area->y1 = y1;
    area->y2 = y2;
    dsc->decoded = buf;
    return LV_RESULT_OK;
}

void muse_dec_close(lv_image_decoder_t *dec, lv_image_decoder_dsc_t *dsc)
{
    (void)dec;
    for (int i = 0; i < STRIPS; i++) {
        if (s_strips[i] == dsc->user_data) {
            s_strip_busy[i] = false;   /* kept for the next open */
        }
    }
}

/* Created once, the first time the UI opens, and kept for the firmware's
 * life like the SDK's: the decoder can't be un-registered, and the strips
 * and cell buffers are size-independent (they reshape per frame). */
void muse_image_init(int px)
{
    if (s_muse_dec_inited) {
        return;
    }
    s_muse_dec_inited = true;

    s_muse_src.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_muse_src.header.cf = LV_COLOR_FORMAT_RGB565;
    s_muse_src.header.w = px;
    s_muse_src.header.h = px;
    s_muse_src.header.stride = px * sizeof(uint16_t);
    s_muse_src.data = (const uint8_t *)&s_muse_src;   /* LVGL skips sources without data */
    muse_pixel_set_size(px);

    for (int i = 0; i < STRIPS; i++) {
        s_strips[i] = lv_draw_buf_create(px, STRIP_ROWS, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
        assert(s_strips[i]);
    }
    lv_image_decoder_t *dec = lv_image_decoder_create();
    assert(dec);
    lv_image_decoder_set_info_cb(dec, muse_dec_info);
    lv_image_decoder_set_open_cb(dec, muse_dec_open);
    lv_image_decoder_set_get_area_cb(dec, muse_dec_get_area);
    lv_image_decoder_set_close_cb(dec, muse_dec_close);
    dec->name = "muse";

    s_cells = (uint16_t *)heap_caps_malloc(MUSE_PX_W * MUSE_PX_H * sizeof(uint16_t), MUSE_BIG_CAPS);
    s_cell_row = (uint16_t *)heap_caps_malloc(MUSE_PIXEL_MAX_PX * sizeof(uint16_t), MUSE_BIG_CAPS);
    if (!s_cells || !s_cell_row) {
        free(s_cells);
        free(s_cell_row);
        s_cells = s_cell_row = nullptr;   /* redraw all of Muse every frame */
    }
}

/*
 * Most frames change only a few of Muse's cells, so only those are redrawn.
 * Each frame reads back one screen pixel of every cell (its first, which the
 * faint grid never dims) and compares it with the last frame's. A row's
 * changed cells make one span, and neighbouring spans merge while the pixels
 * drawn for nothing cost less than LVGL's walk of the widget tree for one more
 * area. (SDK muse_ui.c, verbatim.)
 */
int32_t cell_px(int cell, int size)
{
    return (cell * size + MUSE_PX_W - 1) / MUSE_PX_W;   /* a cell's first screen pixel */
}

int32_t rect_cells(const lv_area_t *r)
{
    return lv_area_get_width(r) * lv_area_get_height(r);
}

void invalidate_muse(void)
{
    if (!s_canvas) {
        return;
    }
    if (!s_cells) {
        lv_obj_invalidate(s_canvas);
        return;
    }
    int size = (int)s_muse_src.header.w;
    lv_area_t r[MUSE_PX_H];   /* in cells */
    int n = 0;
    for (int cy = 0; cy < MUSE_PX_H; cy++) {
        int32_t y = cell_px(cy, size);
        muse_pixel_scale(s_cell_row, size, 0, size - 1, y, y);
        uint16_t *last = &s_cells[cy * MUSE_PX_W];
        int x1 = -1, x2 = -1;
        for (int cx = 0; cx < MUSE_PX_W; cx++) {
            uint16_t c = s_cell_row[cell_px(cx, size)];
            if (c != last[cx] || !s_cells_valid) {
                last[cx] = c;
                x1 = x1 < 0 ? cx : x1;
                x2 = cx;
            }
        }
        if (x2 >= 0) {
            r[n++] = lv_area_t{x1, cy, x2, cy};
        }
    }
    s_cells_valid = true;

    int64_t merge_cells = (int64_t)DIRTY_MERGE_PX * MUSE_PX_W * MUSE_PX_H / (size * size);
    while (n > 1) {
        int best = 0;
        int32_t best_cost = INT32_MAX;
        for (int i = 0; i + 1 < n; i++) {
            lv_area_t j = {LV_MIN(r[i].x1, r[i + 1].x1), r[i].y1, LV_MAX(r[i].x2, r[i + 1].x2), r[i + 1].y2};
            int32_t cost = rect_cells(&j) - rect_cells(&r[i]) - rect_cells(&r[i + 1]);
            if (cost < best_cost) {
                best = i;
                best_cost = cost;
            }
        }
        if (n <= DIRTY_RECTS_MAX && best_cost > merge_cells) {
            break;
        }
        r[best].x1 = LV_MIN(r[best].x1, r[best + 1].x1);
        r[best].x2 = LV_MAX(r[best].x2, r[best + 1].x2);
        r[best].y2 = r[best + 1].y2;
        memmove(&r[best + 1], &r[best + 2], (n - best - 2) * sizeof(r[0]));
        n--;
    }

    lv_area_t at;
    lv_obj_get_coords(s_canvas, &at);
    for (int i = 0; i < n; i++) {
        lv_area_t a = {
            at.x1 + cell_px(r[i].x1, size),
            at.y1 + cell_px(r[i].y1, size),
            at.x1 + cell_px(r[i].x2 + 1, size) - 1,
            at.y1 + cell_px(r[i].y2 + 1, size) - 1,
        };
        lv_obj_invalidate_area(s_canvas, &a);
    }
}

/*
 * A full circle's arc masks every pixel of every row it's asked to draw, hole
 * and corners included, which costs a full-screen redraw (a swipe) several ms.
 * So the ring is drawn a slab of rows at a time, each only as wide as the ring
 * is there: where a slab crosses the hole, a left piece and a right one.
 * (SDK muse_ui.c, verbatim.)
 */
void on_ring_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    /* The arc being drawn (the event target): the progress ring.
     * (The voice ring used to share this slab trick as a full-circle
     * arc in build #73; since build #74 it is a polygon of lv_line
     * objects, which draw normally and do not use this callback.)
     * Falls back to s_ring_obj if the target is somehow unset. */
    lv_obj_t *obj = static_cast<lv_obj_t *>(lv_event_get_target(e));
    if (!obj) {
        obj = s_ring_obj;
    }
    const lv_area_t clip = layer->_clip_area;
    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    int32_t cx = (c.x1 + c.x2) / 2;
    int32_t cy = (c.y1 + c.y2) / 2;
    int32_t out = lv_area_get_width(&c) / 2 + 1;                                     /* with antialiasing */
    int32_t hole = out - 1 - lv_obj_get_style_arc_width(obj, LV_PART_MAIN) - 2;   /* without */
    lv_event_stop_processing(e);
    for (int32_t y = LV_MAX(clip.y1, cy - out); y <= LV_MIN(clip.y2, cy + out); y += RING_SLAB_ROWS) {
        int32_t y2 = LV_MIN(y + RING_SLAB_ROWS - 1, clip.y2);
        int32_t near = y <= cy && cy <= y2 ? 0 : LV_MIN(LV_ABS(y - cy), LV_ABS(y2 - cy));
        int32_t far = LV_MAX(LV_ABS(y - cy), LV_ABS(y2 - cy));
        int32_t ow = near < out ? (int32_t)ceilf(sqrtf((float)(out * out - near * near))) : 0;
        int32_t iw = far < hole ? (int32_t)sqrtf((float)(hole * hole - far * far)) : 0;
        lv_area_t pieces[2] = {
            { cx - ow, y, iw ? cx - iw : cx + ow, y2 },
            { cx + iw, y, cx + ow, y2 },
        };
        for (int i = 0; i < (iw ? 2 : 1); i++) {
            if (lv_area_intersect(&layer->_clip_area, &clip, &pieces[i])) {
                lv_obj_event_base(nullptr, e);   /* the arc's own drawing */
            }
        }
    }
    layer->_clip_area = clip;
}

} // namespace

int MuseUi::captionGlyphPx(uint32_t letter, uint32_t next)
{
    return lv_font_get_glyph_width(s_caption_font, letter, next);
}

MuseUi::MuseUi()
{
    _image_mutex = xSemaphoreCreateMutex();
}

MuseUi::~MuseUi()
{
    destroy();
    if (_image_mutex) {
        vSemaphoreDelete(_image_mutex);
        _image_mutex = nullptr;
    }
}

bool MuseUi::preload()
{
    _text_font = app_font_text_20();
    if (_text_font) {
        s_caption_font = _text_font;
    }
    return _text_font != nullptr;
}

bool MuseUi::create(
    lv_obj_t *parent,
    ActionCallback action_callback,
    void *action_context,
    ActionCallback hold_callback,
    void *hold_context,
    ActionCallback settings_callback,
    void *settings_context
)
{
    destroyView();
    if (!parent || !_text_font) {
        return false;
    }
    _action_callback = action_callback;
    _action_context = action_context;
    _hold_callback = hold_callback;
    _hold_context = hold_context;
    _settings_callback = settings_callback;
    _settings_context = settings_context;

    // Black, like the SDK's face tile: the avatar's canvas is black, and a
    // different background would show as a square around the character.
    _root = createPlain(parent);
    lv_obj_set_size(_root, lv_pct(100), lv_pct(100));
    lv_obj_center(_root);
    lv_obj_set_style_bg_color(_root, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_root, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_root, LV_OBJ_FLAG_CLICKABLE);
    // SHORT_CLICKED, not CLICKED: a long press on the avatar pets it, and
    // CLICKED fires even after a long press — SHORT_CLICKED is suppressed.
    lv_obj_add_event_cb(_root, rootEventCallback, LV_EVENT_SHORT_CLICKED, this);
    // LONG_PRESSED bubbles up from any child that doesn't stop it; the
    // avatar stops it (pet), so a hold anywhere else starts a call.
    lv_obj_add_event_cb(_root, rootHoldCallback, LV_EVENT_LONG_PRESSED, this);

    // Full-screen video background (Phase 4.5): the bottom layer, behind
    // every UI element. Created first so it sits at the bottom of the
    // z-order; move_background pins it there. Hidden until a clip plays.
    // It is not clickable, so taps and holds pass through to _root.
    _video_bg = lv_image_create(_root);
    lv_obj_set_size(_video_bg, kScreenPx, kScreenPx);
    lv_obj_center(_video_bg);
    lv_obj_add_flag(_video_bg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_background(_video_bg);

    // The progress ring around the bezel.
    _ring = lv_arc_create(_root);
    lv_obj_set_size(_ring, kRingPx, kRingPx);
    lv_obj_center(_ring);
    lv_arc_set_bg_angles(_ring, 0, 360);
    lv_arc_set_rotation(_ring, 270);
    lv_arc_set_range(_ring, 0, kRingRange);
    lv_arc_set_value(_ring, 0);
    lv_obj_remove_style(_ring, nullptr, LV_PART_KNOB);
    lv_obj_remove_flag(_ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(_ring, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_color(_ring, lv_color_hex(kColorRingBg), LV_PART_MAIN);
    lv_obj_set_style_arc_width(_ring, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(_ring, false, LV_PART_INDICATOR);
    lv_obj_add_event_cb(_ring, on_ring_draw,
                        static_cast<lv_event_code_t>(LV_EVENT_DRAW_MAIN | LV_EVENT_PREPROCESS), nullptr);
    s_ring_obj = _ring;

    // The notification ring (Link notify.alert): a thick coloured arc
    // at the screen edge, over the progress ring. 14 px wide so the
    // urgency colour reads clearly at a glance (the 6 px progress ring
    // underneath stays visibly thinner). The indicator is the full
    // circle; the background arc is transparent so only the coloured
    // ring shows. Hidden until a notification shows it. showNotifyLocked
    // moves it to the foreground so it stays above the text overlay.
    _notify_ring = lv_arc_create(_root);
    lv_obj_set_size(_notify_ring, kRingPx, kRingPx);
    lv_obj_center(_notify_ring);
    lv_arc_set_bg_angles(_notify_ring, 0, 360);
    lv_arc_set_rotation(_notify_ring, 270);
    lv_arc_set_range(_notify_ring, 0, kRingRange);
    lv_arc_set_value(_notify_ring, kRingRange);
    lv_obj_remove_style(_notify_ring, nullptr, LV_PART_KNOB);
    lv_obj_remove_flag(_notify_ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(_notify_ring, 14, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(_notify_ring, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(_notify_ring, 14, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(_notify_ring, lv_color_hex(0xffffff), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(_notify_ring, false, LV_PART_INDICATOR);
    lv_obj_add_flag(_notify_ring, LV_OBJ_FLAG_HIDDEN);

    /*
     * The voice ring (build #74): Spectrum's Halo, inverted AND
     * per-band — a closed polygon (lv_line), one point per band around
     * the circle, each point's radius = edge - level[band] * amp. Halo
     * expands outward from a centre base; this one sits at the screen
     * edge and dents INWARD where that frequency is loud, so the ring
     * is visibly wavy and reactive, never a static circle. A second,
     * thinner, dimmer line holds the peaks (Halo's peak line). An
     * lv_arc cannot vary radius per angle, so the #73 uniform arc is
     * gone; these lines replace it. The lines are plain lv_line
     * objects at (0,0) with no size of their own — set_points sizes
     * them to the points' bounding box — and the points are absolute
     * screen coordinates, recomputed in updateVoiceRing (with the
     * display rotation baked in via rotate_point). Hidden until the
     * user is talking.
     *
     * Build #75: the polygon is 16 short segment objects per line,
     * not 2 full-screen ones. A full-screen lv_line invalidates the
     * whole 466x466 area on every set_points (old box + new box), so
     * #74 forced LVGL to redraw the video image behind the ring every
     * 40 ms tick, and draw_line_skew rebuilt its masks for all 128
     * segments in every draw-buffer chunk — the LVGL task saturated
     * and the video jittered. A segment covers 4 polygon points plus
     * the shared joint (5 points, ~85x55 px), so a set_points
     * invalidates only that segment's patch. Rounded ends are off:
     * the shared joints keep the polygon continuous, and the 2
     * circles per segment per chunk were pure overhead.
     */
    for (int i = 0; i < kSpecSegs; i++) {
        _voice_ring_seg[i] = lv_line_create(_root);
        lv_obj_set_style_line_width(_voice_ring_seg[i], kSpecLineWidthPx, LV_PART_MAIN);
        lv_obj_set_style_line_color(_voice_ring_seg[i], lv_color_hex(muse_pixel_accent(_avatar_mode)), LV_PART_MAIN);
        lv_obj_set_style_line_rounded(_voice_ring_seg[i], false, LV_PART_MAIN);
        lv_obj_add_flag(_voice_ring_seg[i], LV_OBJ_FLAG_HIDDEN);
        _voice_ring_peak_seg[i] = lv_line_create(_root);
        lv_obj_set_style_line_width(_voice_ring_peak_seg[i], kSpecPeakWidthPx, LV_PART_MAIN);
        lv_obj_set_style_line_color(_voice_ring_peak_seg[i], lv_color_hex(muse_pixel_accent(_avatar_mode)), LV_PART_MAIN);
        lv_obj_set_style_line_rounded(_voice_ring_peak_seg[i], false, LV_PART_MAIN);
        lv_obj_add_flag(_voice_ring_peak_seg[i], LV_OBJ_FLAG_HIDDEN);
    }
    _voice_ring_visible = false;

    /*
     * Full layout, from the bottom up (offsets from the centre): two caption
     * lines as low as the ring leaves them room, then Muse, whose blank
     * bottom rows tuck in behind the caption. (SDK build_screen.) The
     * 14-square level meter used to sit between the caption and the
     * avatar; the voice ring lives at the screen edge instead, so the
     * avatar keeps the room the meter had — its bottom stays 18 px
     * above the caption top.
     */
    const int ring_in = kScreenPx / 2 - 10;   /* the ring's inner edge: 223 */
    const int cap_bottom = replyBottom(kCaptionWidthPx, ring_in);   /* 179 */
    const int cap_h = 2 * 16 + kCaptionLineSpace;   /* the SDK's live-caption box */
    const int cap_top = cap_bottom - cap_h;
    const int art_bottom = cap_top - 18;
    _big_y = art_bottom - (kCanvasPx / 2 - kArtBlankRows * (kCanvasPx / MUSE_PX_W));

    // The character.
    muse_image_init(kCanvasPx);
    _avatar = lv_image_create(_root);
    lv_image_set_src(_avatar, &s_muse_src);
    lv_obj_align(_avatar, LV_ALIGN_CENTER, 0, _big_y);
    _avatar_px = kCanvasPx;
    _avatar_y = _big_y;
    setCanvasPx(kCanvasPx);   /* a previous open may have left it shrunk */
    s_canvas = _avatar;
    s_cells_valid = false;    /* a new object: redraw every cell */
    lv_obj_add_flag(_avatar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(_avatar, avatarEventCallback, LV_EVENT_LONG_PRESSED, this);
    lv_obj_add_event_cb(_avatar, avatarTapCallback, LV_EVENT_SHORT_CLICKED, this);
    // The canvas's black corners reach the bezel; keep the ring on top.
    lv_obj_move_foreground(_ring);
    for (int i = 0; i < kSpecSegs; i++) {
        lv_obj_move_foreground(_voice_ring_seg[i]);
        lv_obj_move_foreground(_voice_ring_peak_seg[i]);
    }

    // The state name at the top, in the mode's accent. The SDK uses
    // unscii_16; the factory LVGL has no Unscii, Montserrat 16 is the
    // closest built-in.
    _state_label = lv_label_create(_root);
    /* Build #62: fixed full-screen width and fixed height, so the label's
     * centre can never move when the text changes ("Connecting" ->
     * "Connected" -> "Ready"). The text is centre-aligned inside it. */
    lv_obj_set_size(_state_label, kScreenPx, kLabelH);
    lv_obj_set_style_text_font(_state_label, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(_state_label, 2, LV_PART_MAIN);
    lv_obj_set_style_text_color(_state_label, lv_color_hex(muse_pixel_accent(_avatar_mode)), LV_PART_MAIN);
    lv_obj_set_style_text_align(_state_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(_state_label, LV_ALIGN_TOP_MID, 0, kStateY);
    lv_label_set_text(_state_label, _status);

    /*
     * The caption box (the SDK's heard-answer layout): Muse a size smaller,
     * where it was if there's room, over three lines at the bottom. The
     * reply page shows here, or the user transcript while thinking.
     */
    const int pitch = lv_font_get_line_height(_text_font) + kCaptionLineSpace;
    const int cap_box_h = 3 * pitch - kCaptionLineSpace;
    const int heard_cell = kCanvasPx / MUSE_PX_W - 1;
    _heard_px = MUSE_PX_W * heard_cell;
    _heard_y = _big_y;
    const int heard_art_bottom = _heard_y + _heard_px / 2 - kArtBlankRows * heard_cell;
    _caption_top = replyBottom(kCaptionWidthPx, ring_in) - cap_box_h;
    _cap_box_h = cap_box_h;   /* build #62: caption home centre needs it */
    if (_caption_top < heard_art_bottom + 6) {
        _heard_y -= heard_art_bottom + 6 - _caption_top;   /* no room under Muse: it moves up */
    }
    // A dark scrim behind the caption, shown only while the video is on
    // and a caption shows: the bunny is white, so light caption text over
    // its fur is hard to read without it. Created just before the caption
    // so it sits behind the text but above the video background.
    _caption_scrim = lv_obj_create(_root);
    lv_obj_remove_style_all(_caption_scrim);
    lv_obj_set_size(_caption_scrim, kCaptionWidthPx + 16, cap_box_h + 8);
    lv_obj_set_style_bg_color(_caption_scrim, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_caption_scrim, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_radius(_caption_scrim, 10, LV_PART_MAIN);
    lv_obj_align(_caption_scrim, LV_ALIGN_CENTER, 0, _caption_top + cap_box_h / 2);
    lv_obj_add_flag(_caption_scrim, LV_OBJ_FLAG_HIDDEN);
    _caption = lv_label_create(_root);
    lv_obj_set_size(_caption, kCaptionWidthPx, cap_box_h);
    lv_obj_set_style_text_font(_caption, _text_font, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(_caption, kCaptionLineSpace, LV_PART_MAIN);
    lv_obj_set_style_text_color(_caption, lv_color_hex(kColorCaption), LV_PART_MAIN);
    lv_obj_set_style_text_align(_caption, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    // Pages come wrapped to fit; the transcript while thinking doesn't.
    lv_label_set_long_mode(_caption, LV_LABEL_LONG_WRAP);
    lv_obj_align(_caption, LV_ALIGN_CENTER, 0, _caption_top + cap_box_h / 2);
    lv_obj_add_flag(_caption, LV_OBJ_FLAG_HIDDEN);
    _caption_shown = false;

    // What a tap does now, at the bottom.
    _hint_label = lv_label_create(_root);
    lv_obj_set_size(_hint_label, kHintW, kLabelH);   /* build #62: fixed height, centre is a constant */
    lv_obj_align(_hint_label, LV_ALIGN_TOP_MID, 0, kHintY);
    lv_obj_set_style_text_font(_hint_label, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_hint_label, lv_color_hex(kColorHint), LV_PART_MAIN);
    lv_obj_set_style_text_align(_hint_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_long_mode(_hint_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(_hint_label, _hint);

    // A gear in the top right opens the settings page (Phase 4.4).
    // Created before the image overlay, so a downloaded image covers it
    // (a tap then dismisses the image instead of opening settings).
    _gear = lv_obj_create(_root);
    lv_obj_remove_style_all(_gear);
    lv_obj_set_size(_gear, kGearPx, kGearPx);
    lv_obj_set_pos(_gear, kGearX, kGearY);
    lv_obj_add_flag(_gear, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *gear_label = lv_label_create(_gear);
    lv_label_set_text(gear_label, LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_font(gear_label, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(gear_label, lv_color_hex(kColorDim), LV_PART_MAIN);
    lv_obj_center(gear_label);
    lv_obj_add_event_cb(_gear, gearEventCallback, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_add_event_cb(_gear, gearEventCallback, LV_EVENT_LONG_PRESSED, this);

    // The call button and the TALK button are gone (build #52): the PWR
    // button does talk (hold) and calls (double tap) now, so the screen
    // shows just the avatar plus the status text.

    // Notification tint (Link notify.alert): a full-screen translucent
    // wash in the urgency colour, over the avatar/video but under the
    // text overlay (so the notification text stays crisp — the overlay's
    // own background is darkened in the urgency colour instead) and
    // under the notify ring (which showNotifyLocked moves to the
    // foreground). A full-screen square, so it needs no rotation
    // handling in applyUiRotation. Not clickable: taps must pass
    // through to the avatar/root exactly as they do with no tint.
    // Hidden until a notification shows it.
    _notify_tint = lv_obj_create(_root);
    lv_obj_remove_style_all(_notify_tint);
    lv_obj_set_size(_notify_tint, kScreenPx, kScreenPx);
    lv_obj_center(_notify_tint);
    lv_obj_set_style_bg_color(_notify_tint, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_notify_tint, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_remove_flag(_notify_tint, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_notify_tint, LV_OBJ_FLAG_HIDDEN);

    // Text overlay (Link display.show_text): a full-screen black
    // container with a large centred wrapped label, over the avatar.
    // Created before the image overlay so a downloaded image stays on
    // top; showText hides the image first. Hidden until showText.
    _text_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_text_overlay);
    lv_obj_set_size(_text_overlay, kScreenPx, kScreenPx);
    lv_obj_center(_text_overlay);
    lv_obj_set_style_bg_color(_text_overlay, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_text_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_text_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_text_overlay, LV_OBJ_FLAG_HIDDEN);
    _text_label = lv_label_create(_text_overlay);
    lv_obj_set_width(_text_label, 400);   /* wrap inside the round screen */
    lv_label_set_long_mode(_text_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(_text_label, &lv_font_montserrat_28, LV_PART_MAIN);
    lv_obj_set_style_text_color(_text_label, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_align(_text_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_center(_text_label);
    lv_obj_add_event_cb(_text_overlay, textEventCallback, LV_EVENT_SHORT_CLICKED, this);

    // QR overlay (Link display.show_qr): a full-screen white container
    // with a centred QR canvas, over the avatar. Created after the text
    // overlay so it sits above it; hidden until showQr. The canvas
    // starts on a 1x1 dummy buffer; showQrLocked swaps in the real
    // PSRAM buffer for the encoded modules.
    _qr_overlay = lv_obj_create(_root);
    lv_obj_remove_style_all(_qr_overlay);
    lv_obj_set_size(_qr_overlay, kScreenPx, kScreenPx);
    lv_obj_center(_qr_overlay);
    lv_obj_set_style_bg_color(_qr_overlay, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_qr_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(_qr_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_qr_overlay, LV_OBJ_FLAG_HIDDEN);
    _qr_canvas = lv_canvas_create(_qr_overlay);
    lv_canvas_set_buffer(_qr_canvas, s_qr_dummy_buf, 1, 1, LV_COLOR_FORMAT_RGB565);
    lv_obj_center(_qr_canvas);
    lv_obj_add_event_cb(_qr_overlay, qrEventCallback, LV_EVENT_SHORT_CLICKED, this);

    // A downloaded image (Link display.*): over everything on the screen,
    // dismissed by a tap. Created last so it sits on top; hidden until the
    // first rectangle arrives (imageSync unhides it on the frame tick).
    _image = lv_image_create(_root);
    lv_obj_set_size(_image, kScreenPx, kScreenPx);
    lv_obj_center(_image);
    lv_obj_add_flag(_image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(_image, imageEventCallback, LV_EVENT_SHORT_CLICKED, this);

    _mode_valid = false;
    _mode_since_us = esp_timer_get_time();
    _boot_started_us = _mode_since_us;
    _boot_until_us = _mode_since_us + (int64_t)(kBootSecs * 1e6f);
    _ring_value = -1;
    _shown_accent = 0;
    _tick = lv_timer_create(tickCallback, kTickMs, this);
    // Shake -> dizzy needs the IMU while this app is visible. Ref-counted;
    // destroyView() stops it. If the IMU is unavailable, dizzy silently
    // never triggers.
    _imu_started = (imu_service_start() == ESP_OK);
    applyMode();
    updateTexts();
    if (_image_mutex) {
        xSemaphoreTake(_image_mutex, portMAX_DELAY);
        _view_live = true;
        xSemaphoreGive(_image_mutex);
    }
    return true;
}

void MuseUi::destroy()
{
    destroyView();
}

void MuseUi::setTickPaused(bool paused)
{
    if (!_tick) {
        return;
    }
    if (paused) {
        lv_timer_pause(_tick);
    } else {
        lv_timer_resume(_tick);
    }
}

void MuseUi::destroyView()
{
    if (_tick) {
        lv_timer_delete(_tick);
        _tick = nullptr;
    }
    lv_anim_delete(this, nullptr);   /* stop a shrink/grow mid-flight */
    /* Video avatar off first: the avatar object is about to be deleted,
     * so the video must stop showing in it. */
    if (_video_active) {
        _video_active = false;
    }
    _video.end();
    if (_imu_started) {
        imu_service_stop();
        _imu_started = false;
    }
    _dizzy_until_us = 0;
    _shake_swings = 0;
    _shake_last_sign = 0;
    _shake_holdoff_until_us = 0;
    _shake_cooldown_until_us = 0;
    // Liveness off first (under the mutex, so a download in flight either
    // finishes before this or refuses after), then free the image buffer
    // while the mutex still serializes with the download task.
    if (_image_mutex) {
        xSemaphoreTake(_image_mutex, portMAX_DELAY);
        _view_live = false;
        xSemaphoreGive(_image_mutex);
    }
    imageHideLocked();
    hideTextLocked();
    hideQrLocked();
    hideNotifyLocked();
    if (_root) {
        lv_obj_delete(_root);
        _root = nullptr;
    }
    _ring = nullptr;
    for (int i = 0; i < kSpecSegs; i++) {
        _voice_ring_seg[i] = nullptr;
        _voice_ring_peak_seg[i] = nullptr;
    }
    _notify_ring = nullptr;
    _notify_tint = nullptr;
    _notify_flash_timer = nullptr;
    _notify_timer = nullptr;
    _notify_active.store(false);
    _notify_dismiss_cb = nullptr;
    _notify_dismiss_ctx = nullptr;
    _avatar = nullptr;
    _video_bg = nullptr;
    _caption_scrim = nullptr;
    _gear = nullptr;
    _image = nullptr;
    _text_overlay = nullptr;
    _text_label = nullptr;
    _qr_overlay = nullptr;
    _qr_canvas = nullptr;
    _qr_buf = nullptr;
    _state_label = nullptr;
    _caption = nullptr;
    _hint_label = nullptr;
    _cap_box_h = 0;
    _voice_ring_visible = false;
    _shown_accent = 0;
    s_canvas = nullptr;
    s_ring_obj = nullptr;
}

void MuseUi::setNetworkReady(bool ready)
{
    // The mode already carries the offline state; nothing extra to show.
    (void)ready;
}

void MuseUi::setStatus(const char *status)
{
    copyText(_status, sizeof(_status), status);
    updateTexts();
}

muse_mode_t MuseUi::avatarMode(Mode mode)
{
    switch (mode) {
    case Mode::Listening:
        return MUSE_MODE_LISTENING;
    case Mode::Thinking:
        return MUSE_MODE_THINKING;
    case Mode::Speaking:
        return MUSE_MODE_SPEAKING;
    case Mode::Busy:
        return MUSE_MODE_THINKING;   /* preparing/connecting looks like thinking */
    case Mode::Error:
        return MUSE_MODE_ERROR;
    case Mode::Offline:
    case Mode::NotProvisioned:
    case Mode::Ready:
    default:
        return MUSE_MODE_IDLE;
    }
}

void MuseUi::setMode(Mode mode)
{
    if (_mode != mode) {
        /* Each return to Ready is a new idle period: pick a random idle
         * clip from the pool. */
        if (mode == Mode::Ready) {
            pickIdleClip();
            _idle_rotated_at_loops = 0;
        }
        _mode = mode;
        _avatar_mode = avatarMode(mode);
        _mode_since_us = esp_timer_get_time();
        _mode_valid = false;
        if (mode == Mode::Speaking) {
            refreshSpeakingClip();
        }
    }
    applyMode();
}

void MuseUi::setWorking(bool working)
{
    _working = working;
}

void MuseUi::setInCall(bool in_call)
{
    if (_in_call == in_call) {
        return;
    }
    _in_call = in_call;
    /* The video keeps playing during a call now (the user wants the
     * video face, not the pixel avatar). */
}

void MuseUi::showVolume(int volume)
{
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    _volume_ring = volume;
    _volume_show_until_us = esp_timer_get_time() + 1500000;   /* 1.5 s */
}

void MuseUi::setLevel(float level)
{
    _level_target = clamp01(level);
}

void MuseUi::setProgress(float progress)
{
    _progress = clamp01(progress);
}

void MuseUi::setChatMessage(const char *role, const char *text)
{
    if (!text || text[0] == '\0') {
        // Empty text clears the conversation (both sides): the caption box
        // shows one of them, so a stale transcript would keep the avatar
        // shrunk into the next turn.
        _user_text[0] = '\0';
        _reply_text[0] = '\0';
    } else if (role && strcmp(role, "user") == 0) {
        copyText(_user_text, sizeof(_user_text), text);
    } else {
        copyText(_reply_text, sizeof(_reply_text), text);
    }
    /* A reply that arrives while speaking can change the mood clip. */
    if (_mode == Mode::Speaking) {
        refreshSpeakingClip();
    }
    updateTexts();
}

void MuseUi::clearChatMessages()
{
    _user_text[0] = '\0';
    _reply_text[0] = '\0';
    updateTexts();
}

void MuseUi::setHint(const char *hint)
{
    copyText(_hint, sizeof(_hint), hint);
    updateTexts();
}

void MuseUi::showToast(const char *text)
{
    if (!_state_label) {
        return;
    }
    setLabelTextIfChanged(_state_label, text);
    _toast_until = lv_tick_get() + kToastMs;
}

// ---- Downloaded image overlay (Phase 4.3; SDK muse_ui.c image_*) ----

bool MuseUi::imageSize(int *w, int *h)
{
    if (!w || !h || !_image_mutex || !heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) {
        return false;
    }
    xSemaphoreTake(_image_mutex, portMAX_DELAY);
    bool live = _view_live;
    xSemaphoreGive(_image_mutex);
    if (!live) {
        return false;
    }
    *w = kScreenPx;
    *h = kScreenPx;
    return true;
}

int MuseUi::imageBits()
{
    return 16;   /* RGB565 colour panel */
}

bool MuseUi::imageDraw(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > kScreenPx || y + h > kScreenPx ||
            !pixels || !_image_mutex) {
        return false;
    }
    xSemaphoreTake(_image_mutex, portMAX_DELAY);
    // Liveness is checked inside the mutex: destroyView clears it under
    // the same mutex before freeing the buffer, so a draw that passes
    // here cannot race a teardown.
    if (!_view_live) {
        xSemaphoreGive(_image_mutex);
        return false;
    }
    if (!_image_buf) {
        /* The first rectangle of an image: a black screen to draw onto. */
        _image_buf = static_cast<uint16_t *>(heap_caps_calloc(
            (size_t)kScreenPx * kScreenPx, sizeof(uint16_t), MALLOC_CAP_SPIRAM));
        if (!_image_buf) {
            xSemaphoreGive(_image_mutex);
            return false;
        }
    }
    const uint8_t *src = reinterpret_cast<const uint8_t *>(pixels);
    for (int row = 0; row < h; row++) {
        uint16_t *dst = _image_buf + (size_t)(y + row) * kScreenPx + x;
        for (int i = 0; i < w; i++, src += 2) {
            dst[i] = (uint16_t)(src[0] << 8 | src[1]);
        }
    }
    if (!_image_dirty) {
        _image_area = {x, y, x + w - 1, y + h - 1};
        _image_dirty = true;
    } else {
        _image_area.x1 = LV_MIN(_image_area.x1, x);
        _image_area.y1 = LV_MIN(_image_area.y1, y);
        _image_area.x2 = LV_MAX(_image_area.x2, x + w - 1);
        _image_area.y2 = LV_MAX(_image_area.y2, y + h - 1);
    }
    xSemaphoreGive(_image_mutex);
    return true;
}

void MuseUi::imageDone()
{
    /* A colour panel shows each rectangle as it comes; nothing to do. */
}

void MuseUi::imageHide()
{
    if (!board_display_lock(-1)) {
        return;
    }
    imageHideLocked();
    board_display_unlock();
}

void MuseUi::imageHideLocked()
{
    if (!_image_mutex) {
        return;
    }
    xSemaphoreTake(_image_mutex, portMAX_DELAY);
    if (_image_buf) {
        if (_image) {
            lv_obj_add_flag(_image, LV_OBJ_FLAG_HIDDEN);
            lv_image_set_src(_image, nullptr);
        }
        heap_caps_free(_image_buf);
        _image_buf = nullptr;
        _image_dsc.data = nullptr;
        _image_dirty = false;
    }
    xSemaphoreGive(_image_mutex);
    // display.show_animation brings the avatar back: it clears the text
    // overlay, the QR overlay and any notification too, not just the image.
    hideTextLocked();
    hideQrLocked();
    hideNotifyLocked();
}

void MuseUi::showText(const char *text, uint32_t duration_ms)
{
    if (!text || !text[0]) {
        return;
    }
    if (!board_display_lock(-1)) {
        return;
    }
    showTextLocked(text, duration_ms);
    board_display_unlock();
}

void MuseUi::showTextLocked(const char *text, uint32_t duration_ms)
{
    if (!_text_overlay || !_text_label) {
        return;
    }
    // The text replaces any image overlay, so the avatar stays hidden
    // behind exactly one overlay.
    imageHideLocked();
    hideTextLocked();   /* drops a previous timer */
    // Plain text owns the defaults: a notification's urgency colours
    // (set by showNotifyLocked after it calls this) must never leak
    // into a later display.show_text.
    lv_obj_set_style_bg_color(_text_overlay, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_text_color(_text_label, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_label_set_text(_text_label, text);
    lv_obj_remove_flag(_text_overlay, LV_OBJ_FLAG_HIDDEN);
    if (duration_ms > 0) {
        _text_timer = lv_timer_create(textTimerCallback, duration_ms, this);
        if (_text_timer) {
            lv_timer_set_repeat_count(_text_timer, 1);
        }
    }
}

void MuseUi::hideText()
{
    if (!board_display_lock(-1)) {
        return;
    }
    hideTextLocked();
    board_display_unlock();
}

void MuseUi::hideTextLocked()
{
    if (_text_timer) {
        lv_timer_delete(_text_timer);
        _text_timer = nullptr;
    }
    if (_text_overlay) {
        lv_obj_add_flag(_text_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

// ---- QR overlay (Link display.show_qr) ----

void MuseUi::showQr(const char *text)
{
    if (!text || !text[0]) {
        return;
    }
    if (!board_display_lock(-1)) {
        return;
    }
    showQrLocked(text);
    board_display_unlock();
}

void MuseUi::showQrLocked(const char *text)
{
    if (!_qr_overlay || !_qr_canvas) {
        return;
    }
    // The QR replaces any other overlay, so the avatar stays hidden
    // behind exactly one overlay.
    imageHideLocked();
    hideTextLocked();
    hideQrLocked();   // drops a previous QR buffer
    // Encode the QR (Nayuki qrcodegen, error correction medium so it
    // still scans with a little damage). Both buffers live on the heap.
    uint8_t *tmp = (uint8_t *)heap_caps_malloc(qrcodegen_BUFFER_LEN_MAX,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *qr = (uint8_t *)heap_caps_malloc(qrcodegen_BUFFER_LEN_MAX,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!tmp || !qr) {
        heap_caps_free(tmp);
        heap_caps_free(qr);
        return;
    }
    bool ok = qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM, qrcodegen_VERSION_MIN,
                                   qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true);
    heap_caps_free(tmp);
    if (!ok) {
        heap_caps_free(qr);
        return;
    }
    const int modules = qrcodegen_getSize(qr);
    // Scale the modules to fit the round screen with a 4-module quiet
    // zone around the code (the overlay is white, so the zone blends).
    // size = scale * (modules + 8) stays under ~440 px.
    int scale = 440 / (modules + 8);
    if (scale < 2) {
        scale = 2;
    }
    if (scale > 16) {
        scale = 16;
    }
    const int qz = 4 * scale;
    const int size = modules * scale + 2 * qz;
    _qr_buf = (uint16_t *)heap_caps_malloc((size_t)size * size * 2, MALLOC_CAP_SPIRAM);
    if (!_qr_buf) {
        heap_caps_free(qr);
        return;
    }
    for (int i = 0; i < size * size; i++) {
        _qr_buf[i] = 0xFFFF;   // white
    }
    for (int y = 0; y < modules; y++) {
        for (int x = 0; x < modules; x++) {
            if (!qrcodegen_getModule(qr, x, y)) {
                continue;
            }
            for (int dy = 0; dy < scale; dy++) {
                uint16_t *row = _qr_buf + (y * scale + qz + dy) * size + (x * scale + qz);
                for (int dx = 0; dx < scale; dx++) {
                    row[dx] = 0x0000;   // black
                }
            }
        }
    }
    heap_caps_free(qr);
    lv_canvas_set_buffer(_qr_canvas, _qr_buf, size, size, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_size(_qr_canvas, size, size);
    lv_obj_center(_qr_canvas);
    lv_obj_remove_flag(_qr_overlay, LV_OBJ_FLAG_HIDDEN);
}

void MuseUi::hideQr()
{
    if (!board_display_lock(-1)) {
        return;
    }
    hideQrLocked();
    board_display_unlock();
}

void MuseUi::hideQrLocked()
{
    if (_qr_overlay) {
        lv_obj_add_flag(_qr_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    if (_qr_canvas) {
        // Point the canvas at the dummy buffer before freeing the real
        // one, so it never references freed memory.
        lv_canvas_set_buffer(_qr_canvas, s_qr_dummy_buf, 1, 1, LV_COLOR_FORMAT_RGB565);
    }
    if (_qr_buf) {
        heap_caps_free(_qr_buf);
        _qr_buf = nullptr;
    }
}

void MuseUi::qrEventCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (!instance || lv_event_get_code(event) != LV_EVENT_SHORT_CLICKED) {
        return;
    }
    // A tap dismisses the QR — and must not also reach the root's
    // SHORT_CLICKED handler (pairing confirm / Error retry): stop the event
    // bubbling here, as the text tap does.
    lv_event_stop_bubbling(event);
    instance->hideQrLocked();
}

// ---- Notification (Link notify.alert) ----

void MuseUi::showNotify(uint32_t color, uint32_t flash_ms, const char *text, uint32_t duration_ms)
{
    if (!board_display_lock(-1)) {
        return;
    }
    showNotifyLocked(color, flash_ms, text, duration_ms);
    board_display_unlock();
}

void MuseUi::showNotifyLocked(uint32_t color, uint32_t flash_ms, const char *text,
                              uint32_t duration_ms)
{
    if (!_notify_ring) {
        return;
    }
    // A new notification replaces the previous one (its sound task is
    // stopped by the dismiss callback below).
    hideNotifyLocked();
    // How strongly the urgency colour is used, mirroring the preset
    // table in MuseLink.cpp (flash_ms 0 = info/normal, 300 = urgent,
    // 150 = critical): the tint wash and the text overlay's darkened
    // background both get stronger with urgency. The tint itself stays
    // steady while the ring flashes — the ring is the pulse, the tint
    // is the constant cue.
    lv_opa_t tint_opa = LV_OPA_30;   // urgent
    uint8_t bg_mix = 64;              // ~25% urgency colour in the overlay bg
    if (flash_ms == 0) {              // info / normal: subtle
        tint_opa = LV_OPA_20;
        bg_mix = 46;                  // ~18%
    } else if (flash_ms == 150) {     // critical: strongest
        tint_opa = LV_OPA_50;
        bg_mix = 89;                  // ~35%
    }
    if (text && text[0]) {
        // No text timer: the notify timer owns dismissal.
        showTextLocked(text, 0);
        // The text renders in the urgency colour on a background
        // darkened with the same colour, so the whole screen reads as
        // the urgency at a glance.
        if (_text_overlay && _text_label) {
            lv_obj_set_style_bg_color(
                _text_overlay,
                lv_color_mix(lv_color_hex(color), lv_color_black(), bg_mix), LV_PART_MAIN);
            lv_obj_set_style_text_color(_text_label, lv_color_hex(color), LV_PART_MAIN);
        }
    }
    if (_notify_tint) {
        lv_obj_set_style_bg_color(_notify_tint, lv_color_hex(color), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(_notify_tint, tint_opa, LV_PART_MAIN);
        lv_obj_remove_flag(_notify_tint, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_style_arc_color(_notify_ring, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_remove_flag(_notify_ring, LV_OBJ_FLAG_HIDDEN);
    // The text overlay is created after the ring and would cover it:
    // keep the ring on top so it stays visible while text shows.
    lv_obj_move_foreground(_notify_ring);
    _notify_active.store(true);
    _notify_flash_on = true;
    if (flash_ms > 0) {
        _notify_flash_timer = lv_timer_create(notifyFlashCallback, flash_ms, this);
    }
    if (duration_ms > 0) {
        _notify_timer = lv_timer_create(notifyTimerCallback, duration_ms, this);
        if (_notify_timer) {
            lv_timer_set_repeat_count(_notify_timer, 1);
        }
    }
}

void MuseUi::hideNotify()
{
    if (!board_display_lock(-1)) {
        return;
    }
    hideNotifyLocked();
    board_display_unlock();
}

void MuseUi::hideNotifyLocked()
{
    if (_notify_flash_timer) {
        lv_timer_delete(_notify_flash_timer);
        _notify_flash_timer = nullptr;
    }
    if (_notify_timer) {
        lv_timer_delete(_notify_timer);
        _notify_timer = nullptr;
    }
    if (_notify_ring) {
        lv_obj_add_flag(_notify_ring, LV_OBJ_FLAG_HIDDEN);
    }
    if (_notify_tint) {
        lv_obj_add_flag(_notify_tint, LV_OBJ_FLAG_HIDDEN);
    }
    const bool was_active = _notify_active.load();
    _notify_active.store(false);
    _notify_flash_on = false;
    hideTextLocked();
    // Restore the plain text styling: a notification's urgency colours
    // must not leak into a later display.show_text (showTextLocked
    // also resets on show; this covers every dismissal path).
    if (_text_overlay) {
        lv_obj_set_style_bg_color(_text_overlay, lv_color_black(), LV_PART_MAIN);
    }
    if (_text_label) {
        lv_obj_set_style_text_color(_text_label, lv_color_hex(0xffffff), LV_PART_MAIN);
    }
    // Stop the notification's sound task (if one is running). Clear the
    // callback first so a re-entrant hide cannot call it twice.
    if (was_active && _notify_dismiss_cb) {
        auto cb = _notify_dismiss_cb;
        void *ctx = _notify_dismiss_ctx;
        _notify_dismiss_cb = nullptr;
        _notify_dismiss_ctx = nullptr;
        cb(ctx);
    }
}

void MuseUi::setNotifyDismissCallback(void (*cb)(void *), void *ctx)
{
    _notify_dismiss_cb = cb;
    _notify_dismiss_ctx = ctx;
}

void MuseUi::notifyFlashCallback(lv_timer_t *timer)
{
    auto *instance = static_cast<MuseUi *>(lv_timer_get_user_data(timer));
    if (!instance || !instance->_notify_ring) {
        return;
    }
    instance->_notify_flash_on = !instance->_notify_flash_on;
    if (instance->_notify_flash_on) {
        lv_obj_remove_flag(instance->_notify_ring, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(instance->_notify_ring, LV_OBJ_FLAG_HIDDEN);
    }
}

void MuseUi::notifyTimerCallback(lv_timer_t *timer)
{
    auto *instance = static_cast<MuseUi *>(lv_timer_get_user_data(timer));
    if (!instance) {
        return;
    }
    // One-shot: the timer deletes itself after this call, so clear the
    // handle first and hide without touching the timer.
    instance->_notify_timer = nullptr;
    instance->hideNotifyLocked();
}

void MuseUi::textTimerCallback(lv_timer_t *timer)
{
    auto *instance = static_cast<MuseUi *>(lv_timer_get_user_data(timer));
    if (!instance) {
        return;
    }
    // One-shot: the timer deletes itself after this call, so clear the
    // handle first and hide without touching the timer.
    instance->_text_timer = nullptr;
    if (instance->_text_overlay) {
        lv_obj_add_flag(instance->_text_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

void MuseUi::textEventCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (!instance || lv_event_get_code(event) != LV_EVENT_SHORT_CLICKED) {
        return;
    }
    // A tap dismisses the text — and must not also reach the root's
    // SHORT_CLICKED handler (pairing confirm / Error retry): stop the event
    // bubbling here, as the image tap does. While a notification is
    // showing, the tap dismisses the whole notification instead.
    lv_event_stop_bubbling(event);
    if (instance->_notify_active.load()) {
        instance->hideNotifyLocked();
    } else {
        instance->hideTextLocked();
    }
}

/* Each frame: shows a new image and redraws what the download changed. */
void MuseUi::imageSync()
{
    if (!_image_mutex || !_image) {
        return;
    }
    xSemaphoreTake(_image_mutex, portMAX_DELAY);
    if (_image_buf && !_image_dsc.data) {
        _image_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        _image_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        _image_dsc.header.w = kScreenPx;
        _image_dsc.header.h = kScreenPx;
        _image_dsc.header.stride = kScreenPx * sizeof(uint16_t);
        _image_dsc.data_size = (size_t)kScreenPx * kScreenPx * sizeof(uint16_t);
        _image_dsc.data = (const uint8_t *)_image_buf;
        lv_image_set_src(_image, &_image_dsc);
        lv_obj_remove_flag(_image, LV_OBJ_FLAG_HIDDEN);
    }
    if (_image_dirty) {
        lv_obj_invalidate_area(_image, &_image_area);
        _image_dirty = false;
    }
    xSemaphoreGive(_image_mutex);
}

void MuseUi::imageEventCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (!instance || lv_event_get_code(event) != LV_EVENT_SHORT_CLICKED) {
        return;
    }
    // A tap dismisses the image — and must not also reach the root's
    // SHORT_CLICKED handler (pairing confirm / Error retry): stop the event
    // bubbling here. SHORT_CLICKED fires before CLICKED, so handling
    // CLICKED (as the SDK does — its root has no SHORT_CLICKED action)
    // would be too late. A long press still bubbles to the root, where
    // it starts a call, and the call hides the image.
    lv_event_stop_bubbling(event);
    instance->imageHideLocked();
}

void MuseUi::gearEventCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (!instance) {
        return;
    }
    // Both the tap and the long press stop here: the gear must never
    // reach the root's SHORT_CLICKED (pairing confirm) or LONG_PRESSED (call).
    lv_event_stop_bubbling(event);
    if (lv_event_get_code(event) == LV_EVENT_SHORT_CLICKED && instance->_settings_callback) {
        instance->_settings_callback(instance->_settings_context);
    }
}

/*
 * Tap on the avatar: play a random expressive animation for ~2 s as
 * immediate feedback, then fall back to the normal state clip. The tap
 * does nothing else now (tap-to-talk is gone; the PWR button talks).
 * The pool is the expressive clips only (no state clips, no sad).
 */
void MuseUi::avatarTapCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (!instance) {
        return;
    }
    static const char *kTapPool[] = {
        "happy", "excited", "playful", "tickle", "laughing", "curious",
        "surprised", "proud", "determined", "confused", "shy",
    };
    static constexpr int kTapPoolCount =
        (int)(sizeof(kTapPool) / sizeof(kTapPool[0]));
    const char *pick = kTapPool[esp_random() % (uint32_t)kTapPoolCount];
    strncpy(instance->_tap_clip, pick, sizeof(instance->_tap_clip) - 1);
    instance->_tap_clip[sizeof(instance->_tap_clip) - 1] = '\0';
    /* One full loop of the picked clip: armed here, the loop window is
     * set when the clip actually starts playing (updateVideoAvatar). */
    instance->_tap_armed = true;
    instance->_tap_until_loop = 0;
}

void MuseUi::applyMode()
{
    if (_mode_valid || !_ring || !_state_label) {
        return;
    }
    _mode_valid = true;
    // The state name and the ring take the mode's accent (SDK update_status).
    const uint32_t accent = muse_pixel_accent(_avatar_mode);
    lv_obj_set_style_text_color(_state_label, lv_color_hex(accent), LV_PART_MAIN);
    lv_obj_set_style_arc_color(_ring, lv_color_hex(accent), LV_PART_INDICATOR);
    /* The voice ring takes it too (build #74): the main line in the
     * accent, the peak line in the same accent dimmed halfway toward
     * black (Halo's dim peak line). Build #75: one object per segment,
     * so the colour is set on all of them. */
    for (int i = 0; i < kSpecSegs; i++) {
        if (_voice_ring_seg[i]) {
            lv_obj_set_style_line_color(_voice_ring_seg[i], lv_color_hex(accent), LV_PART_MAIN);
        }
        if (_voice_ring_peak_seg[i]) {
            lv_obj_set_style_line_color(_voice_ring_peak_seg[i],
                                        lv_color_mix(lv_color_hex(accent), lv_color_black(), 128),
                                        LV_PART_MAIN);
        }
    }
    _shown_accent = accent;
}

void MuseUi::updateTexts()
{
    if (!_root) {
        return;
    }
    // A toast owns the state name until it expires.
    if (_toast_until && lv_tick_get() < _toast_until) {
        // Leave the toast text alone; the tick restores the status.
    } else {
        _toast_until = 0;
        setLabelTextIfChanged(_state_label, _status);
    }
    // One caption box: the reply page if there is one, else the transcript.
    const char *text = _reply_text[0] ? _reply_text : _user_text;
    const bool show = text[0] != '\0';
    if (show != _caption_shown) {
        _caption_shown = show;
        setHidden(_caption, !show);
        moveAvatar(show ? _heard_px : kCanvasPx, show ? _heard_y : _big_y);
    }
    if (show) {
        lv_obj_set_style_text_color(_caption,
                                    lv_color_hex(_reply_text[0] ? kColorCaption : kColorDim), LV_PART_MAIN);
        setLabelTextIfChanged(_caption, text);
    }
    setLabelTextIfChanged(_hint_label, _hint);
    /* Build #62: re-apply the rotation placement after any text change.
     * A text change can change a content-sized label's width, which
     * moves its centre; re-placing everything for the current rotation
     * keeps the state/hint/caption exactly where they belong. The state
     * label is full-width now, so this is belt-and-braces for it. */
    applyUiRotation(currentRotationDeg());
}

void MuseUi::frameTick()
{
    if (!_root) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    const float now = (float)now_us / 1e6f;

    // Fast attack, slow release keeps the mouth and voice ring lively but readable.
    _level_smooth += (_level_target - _level_smooth) * (_level_target > _level_smooth ? 0.6f : 0.2f);

    muse_mode_t pose_mode = _avatar_mode;
    float mode_t = (float)(now_us - _mode_since_us) / 1e6f;
    if (now_us < _boot_until_us) {
        // The wake-up animation plays over the app's first 1.4 s.
        pose_mode = MUSE_MODE_BOOT;
        mode_t = (float)(now_us - _boot_started_us) / 1e6f;
    }
    /* Shake -> dizzy (idle only). Runs before the video pick so a shake
     * shows the dizzy clip on the same tick. */
    updateShake();
    /* Orientation is owned by the rotation service (build #65) — it
     * polls the IMU and calls MuseApp::onDisplayRotationChanged.
     * updateOrientation() lived here until build #65. */
    /* Idle variety: once the current idle clip has looped, pick a new
     * random one (different from the one just played). The new clip
     * starts at loops()=0, so the tracker resets on a successful pick;
     * a failed pick retries after the next loop. */
    if (_mode == Mode::Ready && _video_active && _video.clip() &&
            strcmp(_video.clip(), _idle_clip) == 0 &&
            _video.loops() > _idle_rotated_at_loops) {
        if (pickIdleClip()) {
            _idle_rotated_at_loops = 0;
        } else {
            _idle_rotated_at_loops = _video.loops();
        }
    }
    updateCaptionScrim();
    /* Video avatar (Phase 4.5): the clip for the current mode and mood,
     * or the procedural avatar when no clip is available. */
    if (!updateVideoAvatar(pose_mode)) {
        muse_pose_t pose = {};
        pose.mode = pose_mode;
        pose.t = now;
        pose.mode_t = mode_t;
        pose.level = _level_smooth;
        pose.happy = happiness();
        pose.working = _working ? 1 : 0;   /* live calls only (Phase 4.1) */
        muse_pixel_render(&pose);
        invalidate_muse();
    }

    updateRing(now);
    updateVoiceRing();

    // A downloaded image shows its new bands (imageSync attaches the
    // descriptor and unhides it on the first one).
    imageSync();

    // A toast that expired hands the state name back to the status.
    if (_toast_until && lv_tick_get() >= _toast_until) {
        _toast_until = 0;
        setLabelTextIfChanged(_state_label, _status);
    }
}

void MuseUi::updateRing(float now)
{
    // Ring: phase progress while listening/speaking, a spinner while thinking.
    // A recent knob turn shows the volume level instead, briefly.
    int ring = 0;
    if (_volume_ring >= 0 && esp_timer_get_time() < _volume_show_until_us) {
        ring = _volume_ring * kRingRange / 100;
    } else if (_volume_ring >= 0) {
        _volume_ring = -1;
        _ring_value = -1;
    }
    if (_volume_ring < 0) {
        if (_avatar_mode == MUSE_MODE_LISTENING || _avatar_mode == MUSE_MODE_SPEAKING) {
            ring = (int)(_progress * kRingRange);
        } else if (_avatar_mode == MUSE_MODE_THINKING) {
            ring = kRingRange / 6;
        }
    }
    /* The ring has no job when nothing is progressing, spinning, or
     * showing volume (build #73): hide the whole object, so even the
     * dim background track is gone instead of sitting on screen as a
     * ring that never goes away. It comes back the moment volume
     * changes, progress runs, or the thinking spinner runs. */
    const bool show = _volume_ring >= 0 ||
                      _avatar_mode == MUSE_MODE_LISTENING ||
                      _avatar_mode == MUSE_MODE_SPEAKING ||
                      _avatar_mode == MUSE_MODE_THINKING;
    setHidden(_ring, !show);
    if (_avatar_mode == MUSE_MODE_THINKING) {
        // Move the indicator rather than rotate the arc: a rotation redraws
        // the whole ring, and with it the whole screen.
        int start = (int)(now * 300.0f) % 360;
        lv_arc_set_angles(_ring, start, start + ring * 360 / kRingRange);
        _ring_value = -1;
    } else {
        if (_ring_value < 0) {
            /* Puts the value's angles back after the thinking spinner
             * moved them: reset BOTH ends, or the progress maps onto
             * the spinner's last 60-degree window instead of the full
             * circle. */
            lv_arc_set_bg_start_angle(_ring, 0);
            lv_arc_set_bg_end_angle(_ring, 360);
        }
        if (ring != _ring_value) {
            lv_arc_set_value(_ring, ring);
            _ring_value = ring;
        }
    }
}

void MuseUi::setSpectrum(const float *band_db, int count)
{
    // Latest band levels from MuseApp's FFT (LVGL task only, called
    // from refreshUi). _spec_db holds the targets; updateVoiceRing
    // eases the displayed levels toward them per band.
    if (!band_db || count <= 0) {
        return;
    }
    const int n = count < kSpecBands ? count : kSpecBands;
    memcpy(_spec_db, band_db, (size_t)n * sizeof(float));
    for (int i = n; i < kSpecBands; i++) {
        _spec_db[i] = -90.0f;
    }
}

void MuseUi::updateVoiceRing()
{
    /* Per-band voice ring (build #74): Spectrum's Halo, inverted — a
     * closed polygon whose radius follows the mic spectrum. Shows only
     * while the USER is talking — a turn's Listening, or a call's
     * Listening (the call's Listening state feeds the spectrum the
     * same as a turn, and refreshUi feeds the output peak while
     * Speaking). It must NOT show while Muse is speaking its reply
     * (Speaking mode — that's Muse's voice, not the user's) or while
     * idle or thinking.
     *
     * Each band eases toward its target with SpecAnalyzer's factors
     * (fast attack, slow release) and a slowly falling peak, so the
     * shape is lively but readable. Band 0 sits at the top and the
     * bands run clockwise, mirrored on the second half like Halo, so
     * the ring is left/right symmetric. The points are computed in
     * home orientation and rotated with the display rotation
     * (rotate_point, the same mapping the gear uses), so the ring
     * follows rotation like the rest of the UI. The scalar
     * _level_smooth path is untouched — the procedural avatar still
     * reads it (pose.level) — and with no FFT data yet the bands are
     * all -90 dB, i.e. the ring rests flat at the edge, which is the
     * correct silence shape.
     *
     * Build #75: the #74 ring jittered the whole screen. Two
     * full-screen lv_line objects invalidated 466x466 on every
     * set_points (old box + new box), so LVGL redrew the video image
     * behind the ring every 40 ms tick, and draw_line_skew rebuilt
     * its 4 masks for all 128 segments in every draw-buffer chunk.
     * Now the polygon is 16 short segment objects per line: a
     * set_points invalidates only that segment's ~85x55 px patch of
     * video, and each segment is drawn in the 1-2 chunks it touches.
     * Points are recomputed every other tick (80 ms) and a segment is
     * only re-set when a point moved by at least the deadband, so a
     * steady voice costs almost no redraw. */
    const bool show = _avatar_mode == MUSE_MODE_LISTENING;
    setVoiceRingVisible(show);
    if (!show) {
        return;
    }
    const uint32_t accent = muse_pixel_accent(_avatar_mode);
    if (accent != _shown_accent) {
        for (int i = 0; i < kSpecSegs; i++) {
            if (_voice_ring_seg[i]) {
                lv_obj_set_style_line_color(_voice_ring_seg[i], lv_color_hex(accent), LV_PART_MAIN);
            }
            if (_voice_ring_peak_seg[i]) {
                lv_obj_set_style_line_color(_voice_ring_peak_seg[i],
                                            lv_color_mix(lv_color_hex(accent), lv_color_black(), 128),
                                            LV_PART_MAIN);
            }
        }
        _shown_accent = accent;
    }
    for (int i = 0; i < kSpecBands; i++) {
        // SpecAnalyzer's mapping: dB in [-90, 0] -> [0, 1], quiet
        // audio kept visible with a 0.8 power.
        const float norm = fmaxf(0.0f, fminf(1.0f, (_spec_db[i] + 90.0f) / 90.0f));
        const float target = powf(norm, 0.8f);
        float &level = _spec_level[i];
        level += (target - level) * ((target > level) ? 0.55f : 0.18f);
        float &peak = _spec_peak[i];
        if (peak < level) {
            peak = level;
        } else {
            peak = fmaxf(0.0f, peak - (0.003f + peak * 0.008f));
        }
    }
    /* Points only every other tick (80 ms): the easing above runs
     * every tick so the levels stay fresh, but the set_points — and
     * with them the video redraw under the ring — happen half as
     * often. */
    if ((_voice_ring_tick++ % kSpecUpdateEvery) != 0) {
        return;
    }
    const int cx = kScreenPx / 2;
    const int cy = kScreenPx / 2;
    const int deg = currentRotationDeg();
    lv_point_precise_t pts[kSpecPoints + 1];
    lv_point_precise_t peak_pts[kSpecPoints + 1];
    for (int k = 0; k < kSpecPoints; k++) {
        const int band = (k < kSpecBands) ? k : (2 * kSpecBands - 1 - k);
        const float angle = k * 2.0f * (float)M_PI / kSpecPoints - (float)M_PI / 2;
        const float c = cosf(angle);
        const float sn = sinf(angle);
        const int r = (int)lroundf(kSpecEdgeR - _spec_level[band] * kSpecAmpPx);
        const int rp = (int)lroundf(kSpecEdgeR - _spec_peak[band] * kSpecAmpPx);
        int hx = (int)lroundf(cx + c * r);
        int hy = (int)lroundf(cy + sn * r);
        int px = 0, py = 0;
        rotation_helper::rotate_point(cx, cy, hx, hy, deg, px, py);
        pts[k].x = px;
        pts[k].y = py;
        hx = (int)lroundf(cx + c * rp);
        hy = (int)lroundf(cy + sn * rp);
        rotation_helper::rotate_point(cx, cy, hx, hy, deg, px, py);
        peak_pts[k].x = px;
        peak_pts[k].y = py;
    }
    pts[kSpecPoints] = pts[0];   /* close the polygon */
    peak_pts[kSpecPoints] = peak_pts[0];
    /* Per segment: 4 polygon points plus the shared joint with the
     * next segment (segment 15's joint is point 0, closing the ring).
     * Re-set only a segment whose points moved by at least the
     * deadband — a sub-pixel ease step is invisible under a 6 px line,
     * and skipping it skips that patch's video redraw too. */
    for (int s = 0; s < kSpecSegs; s++) {
        const int base = s * (kSpecPoints / kSpecSegs);   /* 4 points per segment */
        auto seg_changed = [&](const lv_point_precise_t *fresh,
                               lv_point_precise_t *stored) {
            int32_t max_move = 0;
            for (int j = 0; j < kSpecSegPts; j++) {
                const lv_point_precise_t &f = fresh[base + j];
                const lv_point_precise_t &o = stored[j];
                max_move = LV_MAX(max_move, (int32_t)LV_ABS(f.x - o.x));
                max_move = LV_MAX(max_move, (int32_t)LV_ABS(f.y - o.y));
            }
            if (max_move < kSpecSegDeadbandPx) {
                return false;
            }
            for (int j = 0; j < kSpecSegPts; j++) {
                stored[j] = fresh[base + j];
            }
            return true;
        };
        if (_voice_ring_seg[s] && seg_changed(pts, _spec_seg_pts[s])) {
            lv_line_set_points(_voice_ring_seg[s], _spec_seg_pts[s], kSpecSegPts);
        }
        if (_voice_ring_peak_seg[s] && seg_changed(peak_pts, _spec_seg_peak_pts[s])) {
            lv_line_set_points(_voice_ring_peak_seg[s], _spec_seg_peak_pts[s], kSpecSegPts);
        }
    }
}

void MuseUi::setVoiceRingVisible(bool visible)
{
    if (visible == _voice_ring_visible || !_voice_ring_seg[0]) {
        return;
    }
    _voice_ring_visible = visible;
    for (int i = 0; i < kSpecSegs; i++) {
        setHidden(_voice_ring_seg[i], !visible);
        setHidden(_voice_ring_peak_seg[i], !visible);
    }
    if (!visible) {
        // Rest flat at the edge (and re-apply the colour) on the next
        // show: zero the eased levels so the ring grows from silence
        // instead of flashing the last turn's shape.
        memset(_spec_level, 0, sizeof(_spec_level));
        memset(_spec_peak, 0, sizeof(_spec_peak));
    }
}

void MuseUi::moveAvatar(int px, int y)
{
    if (!_avatar) {
        return;
    }
    _move_from_px = _avatar_px;
    _move_from_y = _avatar_y;
    _move_to_px = px;
    _move_to_y = y;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, this);
    lv_anim_set_exec_cb(&a, moveAnimCallback);
    lv_anim_set_values(&a, 0, 256);
    lv_anim_set_duration(&a, kAnswerMs);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void MuseUi::moveAvatarStep(int32_t t)
{
    setCanvasPx(_move_from_px + (_move_to_px - _move_from_px) * t / 256);
    _avatar_y = _move_from_y + (_move_to_y - _move_from_y) * t / 256;
    lv_obj_align(_avatar, LV_ALIGN_CENTER, 0, _avatar_y);
}

void MuseUi::setCanvasPx(int px)
{
    if (!_avatar) {
        return;
    }
    _avatar_px = px;
    if ((int)s_muse_src.header.w == px) {
        return;
    }
    s_muse_src.header.w = px;
    s_muse_src.header.h = px;
    s_muse_src.header.stride = px * sizeof(uint16_t);
    muse_pixel_set_size(px);
    lv_image_set_src(_avatar, &s_muse_src);   /* picks up the new size */
}

/* ---- Video avatar (Phase 4.5) ---- */

/* Idle pool: gentle idle clips, played at random while the app is idle.
 * Only clips whose .avi is actually on the SD card are eligible, so the
 * pool degrades gracefully to gentle/playful until the new idle clips
 * are pushed over file.download. Build #63 adds 6 more idle clips so
 * the rotation repeats less often. */
static const char *kIdlePool[] = {
    "gentle", "playful", "idle-blink", "idle-sway", "idle-look",
    "idle-breathe", "idle-wave", "idle-ear-twitch", "idle-nod",
    "idle-stretch", "idle-head-tilt", "idle-bounce", "idle-yawn",
};
static constexpr int kIdlePoolCount =
    (int)(sizeof(kIdlePool) / sizeof(kIdlePool[0]));

/* All avatar clips on the card (avatar.emote accepts any of these).
 * Build #70 adds the six knob spin clips (spin-joy, spin-dizzy,
 * spin-excited, spin-calm, spin-sleepy, spin-gentle). */
static const char *kEmoteMoods[] = {
    "calm", "confused", "curious", "determined", "dizzy", "drowsy",
    "excited", "gentle", "happy", "idle-blink", "idle-breathe",
    "idle-look", "idle-sway", "idle-wave", "laughing", "listening",
    "playful", "proud", "sad", "shy", "sleepy", "speaking",
    "spin-calm", "spin-dizzy", "spin-excited", "spin-gentle",
    "spin-joy", "spin-sleepy", "surprised", "thinking", "tickle",
    "waking", "working",
};
static constexpr int kEmoteMoodCount =
    (int)(sizeof(kEmoteMoods) / sizeof(kEmoteMoods[0]));

/* Knob spin emotes (build #70): turning the knob plays a random
 * wheel-spinning clip — three per direction, picked at random.
 * Same 6 s structure as the other clips (5 s emote + 1 s return/fade
 * to neutral) and the same one-loop tap reaction as avatar.emote.
 * Only clips whose .avi is on the SD card are eligible, so this
 * degrades to nothing until the spin clips land OTA. */
static constexpr int kKnobPoolCount = 3;   /* entries per direction pool */
static const char *kKnobUpPool[kKnobPoolCount] = {
    "spin-joy", "spin-dizzy", "spin-excited",
};
static const char *kKnobDownPool[kKnobPoolCount] = {
    "spin-calm", "spin-sleepy", "spin-gentle",
};
/* Fast spinning re-arms at most once a second: a new knob emote is
 * only armed when the current one has finished, or this long has
 * passed since the last knob emote was armed. */
static constexpr int64_t kKnobEmoteMinGapUs = 1000000;

static bool idleClipExists(const char *clip)
{
    char path[64];
    snprintf(path, sizeof(path), "/sdcard/avatar/%s.avi", clip);
    FILE *f = fopen(path, "rb");
    if (f) {
        fclose(f);
        return true;
    }
    return false;
}

/* avatar.emote: arm the one-loop tap reaction with a named clip instead
 * of a random one. The frame tick plays it for exactly one full loop
 * and then falls back to the mode clip (the idle pool in Ready), so
 * the avatar is never stuck on the mood. Runs on the noise_ctrl task,
 * so the tap-clip state is armed under the display lock. */
bool MuseUi::playEmote(const char *mood)
{
    if (!mood || !mood[0]) {
        return false;
    }
    bool known = false;
    for (int i = 0; i < kEmoteMoodCount; i++) {
        if (strcmp(kEmoteMoods[i], mood) == 0) {
            known = true;
            break;
        }
    }
    if (!known || !idleClipExists(mood)) {
        return false;
    }
    if (!board_display_lock(-1)) {
        return false;
    }
    armTapClipLocked(mood);
    board_display_unlock();
    return true;
}

/* Arm the one-loop tap reaction with a clip. Caller must hold the
 * display lock. Shared by playEmote and playKnobEmote. */
void MuseUi::armTapClipLocked(const char *clip)
{
    strncpy(_tap_clip, clip, sizeof(_tap_clip) - 1);
    _tap_clip[sizeof(_tap_clip) - 1] = '\0';
    /* One full loop of the picked clip: armed here, the loop window is
     * set when the clip actually starts playing (updateVideoAvatar). */
    _tap_armed = true;
    _tap_until_loop = 0;
}

/* Is a tap emote (spin or avatar.emote) still playing? Mirrors the
 * tap branch of videoClipForMode: armed-but-not-started counts as
 * active, as does a clip inside its one-loop window. Caller must hold
 * the display lock. */
bool MuseUi::knobEmoteActiveLocked() const
{
    if (_tap_clip[0] == '\0' || _in_call) {
        return false;
    }
    if (_tap_armed) {
        return true;
    }
    return strcmp(_video.clip(), _tap_clip) == 0 &&
           _video.loops() < _tap_until_loop;
}

/* Knob spin emote (build #70): arm a random clip from the turning
 * direction's pool for one full loop, then fall back to the idle pool
 * in Ready — the same one-loop tap reaction avatar.emote uses.
 * Throttled: fast spinning cycles through emotes instead of re-arming
 * on every detent batch — a new emote is only armed when the current
 * one has finished, or a second has passed since the last knob emote
 * was armed. Returns false when nothing was armed (throttled, or no
 * clip from that pool is on the SD card yet — the spin clips may not
 * have landed OTA). Safe from any task: it takes the display lock
 * before touching the tap-clip state (the lock is recursive, so
 * calling it from the knob task — which already holds the LVGL lock —
 * is a plain re-take). */
bool MuseUi::playKnobEmote(bool up)
{
    if (!board_display_lock(-1)) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();
    if (_knob_emote_at_us != 0 &&
            now_us - _knob_emote_at_us < kKnobEmoteMinGapUs &&
            knobEmoteActiveLocked()) {
        board_display_unlock();
        return false;
    }
    const char *const *pool = up ? kKnobUpPool : kKnobDownPool;
    /* Never repeat the clip currently playing (or just played — the
     * tap clip is never cleared, so it always names the last emote
     * armed), and only clips whose .avi is on the card. When that
     * leaves nothing — e.g. only one spin clip has landed OTA so far —
     * fall back to the last clip itself so spinning still emotes. */
    const char *eligible[kKnobPoolCount];
    int n = 0;
    for (int i = 0; i < kKnobPoolCount; i++) {
        if (strcmp(pool[i], _tap_clip) == 0) {
            continue;
        }
        if (idleClipExists(pool[i])) {
            eligible[n++] = pool[i];
        }
    }
    if (n == 0) {
        for (int i = 0; i < kKnobPoolCount; i++) {
            if (strcmp(pool[i], _tap_clip) == 0 && idleClipExists(pool[i])) {
                eligible[n++] = pool[i];
            }
        }
    }
    if (n == 0) {
        board_display_unlock();
        return false;
    }
    const char *pick = eligible[esp_random() % (uint32_t)n];
    armTapClipLocked(pick);
    _knob_emote_at_us = now_us;
    board_display_unlock();
    return true;
}

const char *MuseUi::idleClip()
{
    return _idle_clip;
}

/* Pick a random idle clip from the pool, different from the one just
 * played and present on the SD card. Returns false when nothing else is
 * eligible (keeps the current clip). */
bool MuseUi::pickIdleClip()
{
    const char *eligible[kIdlePoolCount];
    int n = 0;
    for (int i = 0; i < kIdlePoolCount; i++) {
        if (strcmp(kIdlePool[i], _idle_clip) == 0) {
            continue;   /* not the one just played */
        }
        if (idleClipExists(kIdlePool[i])) {
            eligible[n++] = kIdlePool[i];
        }
    }
    if (n == 0) {
        return false;
    }
    const char *pick = eligible[esp_random() % (uint32_t)n];
    strncpy(_idle_clip, pick, sizeof(_idle_clip) - 1);
    _idle_clip[sizeof(_idle_clip) - 1] = '\0';
    return true;
}

void MuseUi::refreshSpeakingClip()
{
    const char *mood = muse_mood_for_text(_reply_text[0] ? _reply_text : _user_text);
    snprintf(_speaking_clip, sizeof(_speaking_clip), "%s", mood);
}

const char *MuseUi::videoClipForMode(muse_mode_t pose_mode)
{
    /* A pet overrides everything with the happy clip while it lasts. */
    if (happiness() > 0) {
        return "happy";
    }
    /* A shake plays the dizzy clip for ~4 s (idle only: it must not hijack
     * a conversation once a turn has started). */
    if (_mode == Mode::Ready && _dizzy_until_us > esp_timer_get_time()) {
        return "dizzy";
    }
    /* Tap reaction: a random expressive clip for one full loop. Pet and
     * shake take priority (checked above); this must not hijack a call. */
    if (_tap_clip[0] != '\0' && !_in_call) {
        if (_tap_armed) {
            return _tap_clip;   /* not started yet: select it */
        }
        if (strcmp(_video.clip(), _tap_clip) == 0 &&
                _video.loops() < _tap_until_loop) {
            return _tap_clip;
        }
    }
    /* The video keeps playing during a realtime call, with the same
     * mood/state clip logic as outside a call. */
    /* The boot/wake-up animation plays the waking clip. */
    if (pose_mode == MUSE_MODE_BOOT) {
        return "waking";
    }
    switch (_mode) {
    case Mode::Listening:
        return "listening";
    case Mode::Thinking:
        return _working ? "working" : "thinking";
    case Mode::Speaking:
        return _speaking_clip;
    case Mode::Ready:
        return idleClip();
    case Mode::Busy:
        return "thinking";   /* preparing/connecting looks like thinking */
    case Mode::Offline:
    case Mode::NotProvisioned:
    case Mode::Error:
    default:
        return nullptr;   /* these keep the procedural avatar */
    }
}

bool MuseUi::updateVideoAvatar(muse_mode_t pose_mode)
{
    if (!_avatar) {
        return false;
    }
    const char *want = videoClipForMode(pose_mode);
    if (!want) {
        if (_video_active) {
            _video_active = false;
            _video.stop();
            if (_video_bg) {
                lv_obj_add_flag(_video_bg, LV_OBJ_FLAG_HIDDEN);
            }
            /* The procedural avatar is the face again. */
            lv_obj_set_style_opa(_avatar, LV_OPA_COVER, LV_PART_MAIN);
            updateCaptionScrim();
            s_cells_valid = false;
        }
        return false;
    }
    if (!_video.selectClip(want)) {
        /* Clip unavailable (no SD card, file missing): procedural avatar. */
        if (_video_active) {
            _video_active = false;
            if (_video_bg) {
                lv_obj_add_flag(_video_bg, LV_OBJ_FLAG_HIDDEN);
            }
            lv_obj_set_style_opa(_avatar, LV_OPA_COVER, LV_PART_MAIN);
            updateCaptionScrim();
            s_cells_valid = false;
        }
        return false;
    }
    /* Tap reaction: when the tap clip first starts, arm its one-loop
     * window (it ends when the player completes a full loop of it).
     * selectClip just ran, so loops() is this clip's count (0 fresh). */
    if (_tap_armed && _tap_clip[0] != '\0' && strcmp(want, _tap_clip) == 0) {
        _tap_until_loop = _video.loops() + 1;
        _tap_armed = false;
    }
    if (!_video_active) {
        _video_active = true;
        /* The video is the face now: show the full-screen background and
         * make the procedural avatar transparent. It stays clickable, so
         * a long-press on the face still pets (its handler stops the
         * event bubbling to the root's call handler). */
        if (_video_bg) {
            lv_image_set_src(_video_bg, _video.descriptor());
            lv_obj_clear_flag(_video_bg, LV_OBJ_FLAG_HIDDEN);
        }
        /* The ring must stay above the video background. */
        if (_ring) {
            lv_obj_move_foreground(_ring);
        }
        lv_obj_set_style_opa(_avatar, LV_OPA_TRANSP, LV_PART_MAIN);
        updateCaptionScrim();
    }
    if (_video.tick()) {
        if (_video_bg) {
            lv_obj_invalidate(_video_bg);
        }
    }
    return true;
}

void MuseUi::updateCaptionScrim()
{
    if (!_caption_scrim) {
        return;
    }
    if (_video_active && _caption_shown) {
        lv_obj_clear_flag(_caption_scrim, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(_caption_scrim, LV_OBJ_FLAG_HIDDEN);
    }
}

/*
 * Shake -> dizzy. Polls the IMU about every 20 ms while the app is idle
 * and counts swings: an accel peak over 1.2 g whose direction is opposite
 * the previous swing. Three swings inside 0.7 s trigger the dizzy clip
 * for 4 s, with a 1.5 s holdoff and a 6 s cooldown. Uses the existing
 * imu_service; if it has no sample yet (still calibrating) or is gone,
 * this silently does nothing.
 */
void MuseUi::updateShake()
{
    if (!_imu_started) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now - _shake_last_poll_us < 20000) {
        return;   /* ~20 ms poll */
    }
    _shake_last_poll_us = now;
    if (_mode != Mode::Ready) {
        /* Idle only; drop any partial shake so it cannot carry over. */
        _shake_swings = 0;
        _shake_last_sign = 0;
        return;
    }
    if (now < _shake_cooldown_until_us || now < _shake_holdoff_until_us) {
        return;
    }
    imu_sample_t s;
    if (imu_service_get(&s) != ESP_OK) {
        return;
    }
    const float ax = s.accel[0];
    const float ay = s.accel[1];
    const float dom = (fabsf(ax) >= fabsf(ay)) ? ax : ay;
    const int sign = (dom > 0.0f) ? 1 : -1;
    if (fabsf(dom) <= 1.2f || sign == _shake_last_sign) {
        return;   /* not a swing, or the same direction as the last one */
    }
    _shake_last_sign = sign;
    _shake_swing_us[0] = _shake_swing_us[1];
    _shake_swing_us[1] = _shake_swing_us[2];
    _shake_swing_us[2] = now;
    if (_shake_swings < 3) {
        _shake_swings++;
    }
    if (_shake_swings < 3) {
        return;
    }
    if (now - _shake_swing_us[0] > 700000) {
        return;   /* the 3 swings span more than 0.7 s: not a shake */
    }
    _dizzy_until_us = now + 4000000;          /* dizzy for 4 s */
    _shake_holdoff_until_us = now + 1500000;  /* 1.5 s holdoff */
    _shake_cooldown_until_us = now + 6000000; /* 6 s cooldown */
    _shake_swings = 0;
    _shake_last_sign = 0;
}

/* MADCTL (0x36) value for a rotation. Build #60: the CO5300 has NO MV
 * bit (datasheet 7.5.29: the parameter is MY MX - - RGB - - -; the SPI
 * driver confirms swap_xy/mirror_y are unsupported, and Waveshare's docs
 * state setRotation() "does not transpose pixels for a 90 or 270 degree
 * rotation"). Build #58 sent MV|MY (0xA0) / MV|MX (0x60) for 90/270,
 * which sets the undefined D5 bit and misplaces the image — at 90 deg
 * clockwise the graphics land in the top/right corner instead of the
 * centre. So 90/270 use NO panel rotation at all (0x00): the transpose
 * is done on the host (video in the PPA, UI in LVGL — see
 * applyUiRotation and MuseVideoAvatar::setRotation). 0/180 keep the
 * panel flip, which works: 0x00 and MX|MY (0xC0) use only real bits. */
static uint8_t madctl_for_rotation(int rotation_deg)
{
    switch (rotation_deg) {
    case 180: return LCD_CMD_MX_BIT | LCD_CMD_MY_BIT;
    default:  return 0;
    }
}

int MuseUi::currentRotationDeg() const
{
    /* The rotation service's accepted rotation — NOT the LVGL flag
     * (the flag stays 0 for 90/270, see rotation_helper.hpp). Reading
     * the flag here would un-transpose the UI on every text change
     * while rotated (updateTexts re-applies the rotation below). */
    return rotation_service_get_rotation();
}

void MuseUi::applyDisplayRotation(int deg)
{
    _video.setRotation(deg);
    applyUiRotation(deg);
}

/* Rotate the UI for a display rotation (build #60). The panel cannot
 * transpose, so 90/270 are done here on the host; 0/180 are the panel
 * flip and need no software rotation.
 *
 * The LVGL display rotation flag stays 0 for 90/270 (build #65 — the
 * flag is only the input-mapping setting, and setting it would make a
 * tap land at the element's home position instead of on the transposed
 * element; see rotation_helper.hpp), so the input is identity and a
 * tap lands where the element is drawn. The rendering rotation must
 * NOT use a transform on a tappable ancestor: a transform moves the
 * glyphs without moving the hit area (LVGL hit-tests the
 * untransformed coords), so the tap would miss. Instead each element
 * is rotated in a way that leaves its hit area alone:
 *  - arcs (_ring, _notify_ring): lv_arc_set_rotation, a
 *    property, not a transform; the rings are not clickable.
 *  - labels (_state_label, _caption, _hint_label, _text_label, _avatar):
 *    a style transform around the object's own centre; labels are not
 *    tappable, so their hit area does not matter. The drawing angle is
 *    the opposite of the display rotation (LVGL lv_refr.c: "The screen
 *    rotation direction defined by LVGL is opposite to the drawing
 *    angle"): display 90 -> drawing 270, display 270 -> drawing 90.
 *    The transform alone does not move a label, so the off-centre ones
 *    are also REPOSITIONED (build #61, fixed #62): each label's centre is rotated
 *    around the screen centre by the display rotation, the same mapping
 *    as the gear below. The caption scrim moves with the caption and
 *    swaps w/h so it still covers the rotated text. The avatar is left
 *    in place (its home offset is only ~22 px and the move animation
 *    re-aligns it, which would fight a reposition here); the text label
 *    is centred on the screen, so rotating its centre is a no-op.
 *  - gear (_gear): the button is tappable, so it is REPOSITIONED (no
 *    transform on the button, so its hit area moves with it) and only
 *    its icon label child is transform-rotated. The new position is
 *    the old centre rotated around the screen centre by the display
 *    rotation (LVGL ROTATION_90 matrix: (x, y) -> (y, H-1-x)).
 *  - voice ring (build #74): a polygon whose points are recomputed
 *    every other tick in updateVoiceRing with the display rotation
 *    baked in (rotate_point), so it follows rotation on its own —
 *    nothing to do here. (It replaced the 14-square level meter, whose
 *    segments used to be repositioned here, and the #73 uniform arc,
 *    whose rotation property was kept in step with the other rings;
 *    the meter is gone and the polygon needs no arc property.)
 * The QR canvas is not rotated (a QR code scans at any rotation). */
void MuseUi::applyUiRotation(int deg)
{
    const int drawing = (360 - deg) % 360;   /* drawing angle, degrees */
    const int32_t drawing_tenth = drawing * 10;
    const bool host_rot = (deg == 90 || deg == 270);
    const int32_t rot = host_rot ? drawing_tenth : 0;
    if (_ring) {
        lv_arc_set_rotation(_ring, host_rot ? (270 + drawing) % 360 : 270);
    }
    if (_notify_ring) {
        lv_arc_set_rotation(_notify_ring, host_rot ? (270 + drawing) % 360 : 270);
    }
    /* The voice ring needs nothing here: its polygon points are
     * recomputed every tick in updateVoiceRing with the display
     * rotation baked in (build #74). */
    /* The notify tint is a full-screen square: rotation cannot move it,
     * so it needs no handling here (unlike the ring above it). */
    auto rotate_label = [rot](lv_obj_t *label) {
        if (!label) {
            return;
        }
        lv_obj_set_style_transform_pivot_x(label, lv_pct(50), LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(label, lv_pct(50), LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(label, rot, LV_PART_MAIN);
    };
    rotate_label(_state_label);
    rotate_label(_caption);
    rotate_label(_hint_label);
    rotate_label(_text_label);
    rotate_label(_avatar);
    /* Build #62: reposition the off-centre labels. The glyph transform
     * above only spins each label's glyphs around its own centre — it
     * never moves the label. The state label sits at top-centre (233, 49),
     * the hint at bottom-centre (233, 451), the caption at (233, 233 +
     * _caption_top + _cap_box_h/2); at 90/270 each label's CENTRE is
     * rotated around the screen centre by the display rotation, using the
     * same mapping as the gear below (LVGL ROTATION_90 matrix:
     * (x, y) -> (y, H-1-x)). 0/180 restore the home position (180 is the
     * panel flip, the host does not move anything).
     *
     * ROOT CAUSE of the #61 centred label (verified against the LVGL
     * source, lv_obj_pos.c lv_obj_refr_pos): lv_obj_set_pos sets the
     * style X/Y, which LVGL treats as OFFSETS from the stored alignment
     * anchor — not absolute coordinates. The labels were created with
     * lv_obj_align(TOP_MID / CENTER), so they kept that alignment, and
     * place_centre's "absolute" top-left got the anchor added on top
     * (TOP_MID adds pw/2 - w/2 to x; CENTER adds it to x and ph/2 - h/2
     * to y). At 90 deg the state label landed at centre (218, 233) — the
     * middle of the screen, on the avatar's face — and the caption landed
     * at (479, 428), off-screen down-right, which reads as "too far to
     * the bottom/left" in the user's view. The gear worked because a fresh
     * lv_obj_create has the default TOP_LEFT anchor, for which set_pos IS
     * absolute. The fix: place_centre forces the TOP_LEFT anchor first,
     * and the home centres are constants (kStateCY/kHintCY; caption from
     * _caption_top/_cap_box_h), never read back from the objects. */
    const int rcx = kScreenPx / 2, rcy = kScreenPx / 2;
    const int cap_cy = rcy + _caption_top + _cap_box_h / 2;   /* caption/scrim home centre y */
    auto rotate_pt = [rcx, rcy](int gx, int gy, int d, int &nx, int &ny) {
        if (d == 90) {
            nx = rcx + (gy - rcy);
            ny = rcy - (gx - rcx);
        } else if (d == 270) {
            nx = rcx - (gy - rcy);
            ny = rcy + (gx - rcx);
        } else {
            nx = gx;
            ny = gy;
        }
    };
    auto place_centre = [](lv_obj_t *obj, int ncx, int ncy) {
        if (!obj) {
            return;
        }
        /* Force the TOP_LEFT anchor before set_pos: with any other stored
         * alignment, set_pos is an offset from the anchor, not an absolute
         * position (the #61 bug — see the comment above). TOP_LEFT makes
         * set_pos absolute, so the centre lands exactly at (ncx, ncy). */
        lv_obj_set_align(obj, LV_ALIGN_TOP_LEFT);
        lv_obj_set_pos(obj, ncx - lv_obj_get_width(obj) / 2, ncy - lv_obj_get_height(obj) / 2);
    };
    const int hd = host_rot ? deg : 0;   /* 0/180: home (180 is the panel flip) */
    int nx, ny;
    rotate_pt(rcx, kStateCY, hd, nx, ny);
    place_centre(_state_label, nx, ny);
    rotate_pt(rcx, kHintCY, hd, nx, ny);
    place_centre(_hint_label, nx, ny);
    if (_cap_box_h > 0) {
        /* The caption and its scrim share the home centre; the scrim
         * swaps w<->h for 90/270 so it still covers the rotated text. */
        rotate_pt(rcx, cap_cy, hd, nx, ny);
        if (_caption_scrim) {
            if (host_rot) {
                lv_obj_set_size(_caption_scrim, _cap_box_h + 8, kCaptionWidthPx + 16);
            } else {
                lv_obj_set_size(_caption_scrim, kCaptionWidthPx + 16, _cap_box_h + 8);
            }
        }
        place_centre(_caption_scrim, nx, ny);
        place_centre(_caption, nx, ny);
    }
    if (_gear) {
        if (host_rot) {
            /* Reposition the button (no transform on it): rotate its
             * centre around the screen centre by the display rotation. */
            const int cx = kScreenPx / 2, cy = kScreenPx / 2;
            const int gx = kGearX + kGearPx / 2, gy = kGearY + kGearPx / 2;
            int nx, ny;
            if (deg == 90) {
                nx = cx + (gy - cy);
                ny = cy - (gx - cx);
            } else {  /* 270 */
                nx = cx - (gy - cy);
                ny = cy + (gx - cx);
            }
            lv_obj_set_pos(_gear, nx - kGearPx / 2, ny - kGearPx / 2);
        } else {
            lv_obj_set_pos(_gear, kGearX, kGearY);
        }
        /* Rotate only the icon label child (visual only; the button's
         * hit area is unaffected). */
        lv_obj_t *icon = lv_obj_get_child(_gear, 0);
        rotate_label(icon);
    }
}

/* Restore the unrotated state (build #61). Retained for debugging /
 * fallback only (build #65): the rotation service owns the rotation
 * now, so no lifecycle path calls this anymore — forcing 0 while the
 * board is tilted would fight the service (it re-rotates after
 * 400 ms). Resets the flag, the panel MADCTL, the video and the UI to
 * home. No-op when already unrotated. The guard reads the service's
 * rotation, not the flag: the flag stays 0 for 90/270 (see
 * rotation_helper.hpp), so a flag-based guard would never fire while
 * rotated. */
void MuseUi::resetRotation()
{
    const int current = rotation_service_get_rotation();
    if (current == 0) {
        return;
    }
    lv_display_t *disp = lv_display_get_default();
    if (disp) {
        lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);
    }
    esp_lcd_panel_io_handle_t io = board_display_get_panel_io_handle();
    const uint8_t madctl = madctl_for_rotation(0);   /* 0x00 */
    if (io) {
        esp_err_t err = esp_lcd_panel_io_tx_param(io, LCD_CMD_MADCTL, &madctl, 1);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "resetRotation: MADCTL 0x%02x failed: %s", madctl, esp_err_to_name(err));
        }
    }
    _video.setRotation(0);
    applyUiRotation(0);
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGI(TAG, "resetRotation: %d -> 0", current);
}

int MuseUi::replyBottom(int w, int ring_in)
{
    int bottom = kScreenPx / 2 - 28;
    int r = ring_in - 6;
    int chord = w / 2 < r ? (int)sqrtf((float)(r * r - w * w / 4)) : 0;
    return chord < bottom ? chord : bottom;
}

void MuseUi::onPet()
{
    _happy_until_us = esp_timer_get_time() + (int64_t)(kHappySecs * 1e6f);
}

float MuseUi::happiness() const
{
    float left = (float)(_happy_until_us - esp_timer_get_time()) / 1e6f;
    if (left <= 0) {
        return 0;
    }
    /* Ease out over the last 0.4 s. (SDK muse_state_happiness.) */
    return left > 0.4f ? 1.0f : left / 0.4f;
}

void MuseUi::tickCallback(lv_timer_t *timer)
{
    auto *instance = static_cast<MuseUi *>(lv_timer_get_user_data(timer));
    if (instance) {
        instance->frameTick();
    }
}

void MuseUi::rootEventCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (instance && instance->_action_callback) {
        instance->_action_callback(instance->_action_context);
    }
}

void MuseUi::rootHoldCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (instance && instance->_hold_callback &&
            lv_event_get_code(event) == LV_EVENT_LONG_PRESSED) {
        instance->_hold_callback(instance->_hold_context);
    }
}

void MuseUi::avatarEventCallback(lv_event_t *event)
{
    auto *instance = static_cast<MuseUi *>(lv_event_get_user_data(event));
    if (instance && lv_event_get_code(event) == LV_EVENT_LONG_PRESSED) {
        // A pet must not also reach the root's hold handler (which would
        // start a call): stop the event bubbling here.
        lv_event_stop_bubbling(event);
        instance->onPet();
    }
}

void MuseUi::moveAnimCallback(void *var, int32_t t)
{
    auto *instance = static_cast<MuseUi *>(var);
    if (instance) {
        instance->moveAvatarStep(t);
    }
}

} // namespace esp_brookesia::apps
