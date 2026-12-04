/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * System orientation service (build #65). Takes over from
 * MuseUi::updateOrientation, which polled the IMU from the Muse
 * frame tick and rotated only the Muse app; this service polls from
 * its own 200 ms LVGL timer and rotates whatever is showing.
 *
 * The poll/quantize/guard/stability numbers are Muse's, unchanged:
 * 200 ms poll, 0.7 g flat guard, atan2f(-ax, ay) quantized to the
 * nearest 90, 400 ms stability, 1 Hz "orient:" diagnostic.
 *
 * What happens on an accepted rotation, in order:
 *  1. The LVGL flag is set — but ONLY for 0/180 (see
 *     rotation_helper::lvgl_flag_for_rotation). For 90/270 the flag
 *     stays 0: the flush path does not rotate pixels on this board,
 *     so the flag's input rotation would un-do the host transposition
 *     and every tap would land at the element's home position.
 *  2. The panel MADCTL is written (0xC0 for 180, else 0x00) — the
 *     CO5300 has no transpose bit, so 90/270 send 0x00 and the
 *     transpose is done on the host.
 *  3. The rotation is dispatched: the launcher if it is showing
 *     (main screen active, launcher visible, recents not visible —
 *     the same condition as main.cpp's launcher_knob_cb), else the
 *     active app via App::onDisplayRotationChanged. If neither is
 *     showing (e.g. the recents screen), the flag+MADCTL are still
 *     set and nothing is dispatched — recents rotation is out of
 *     scope for this build.
 *  4. The active screen is invalidated for a full redraw.
 *
 * The timer also re-applies the rotation to the launcher if it
 * became visible while rotated (HOME nav or an app close while the
 * board is tilted): the launcher's stored rotation is stale then,
 * and the framework cannot read the service's rotation itself, so
 * the service checks it each tick and re-applies when stale. The
 * check is cheap (two visibility tests + an int compare) and the
 * re-apply fires at most once per visibility transition.
 *
 * POWER TRADEOFF: the IMU is started once here and never stopped
 * while the board is on (imu_service is refcounted; Muse and Motion
 * add their own refs while open). The QMI8658 keeps sampling at
 * ~100 Hz with the gyro running, so the board draws the IMU's
 * running current even when no app needs motion. That is the cost
 * of system-wide rotation — the alternative (starting the IMU only
 * while an app is open) would leave the launcher unrotated. The
 * IMU is a small load next to the display and the P4; if battery
 * life ever matters, the lever is a lower IMU output data rate,
 * not stopping it.
 */

#include "rotation_service.h"

#include <math.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lcd_panel_commands.h"  /* LCD_CMD_MADCTL */
#include "esp_lcd_panel_io.h"        /* esp_lcd_panel_io_tx_param */
#include "board_app.h"                /* board_display_get_panel_io_handle */
#include "imu_service.h"
#include "rotation_helper.hpp"
#include "esp_brookesia.hpp"

using namespace esp_brookesia::systems::phone;
using namespace esp_brookesia::systems::base;

namespace {

const char *TAG = "rotation";

/* Poll period, flat guard and stability hold — Muse's numbers,
 * unchanged (see MuseUi::updateOrientation, removed in build #65). */
constexpr int64_t kPollPeriodMs = 200;
constexpr float kFlatGuardG = 0.7f;
constexpr int64_t kStabilityHoldUs = 400000;
constexpr int64_t kDiagPeriodUs = 1000000;

Phone *s_phone = nullptr;
lv_timer_t *s_timer = nullptr;
bool s_imu_started = false;
/* The accepted display rotation (0/90/180/270) — the source of truth
 * for which way is up. NOT the LVGL flag (see the file comment). */
int s_current = 0;
int s_pending = -1;               /* candidate rotation, -1 = none */
int64_t s_pending_since_us = 0;   /* when the candidate first appeared */
int64_t s_last_diag_us = 0;       /* last 1 Hz orient diagnostic */

bool launcher_showing()
{
    if (!s_phone) {
        return false;
    }
    auto &display = s_phone->getDisplay();
    AppLauncher *launcher = display.getAppLauncher();
    RecentsScreen *recents = display.getRecentsScreen();
    /* Same condition as main.cpp's launcher_knob_cb: main screen
     * active, launcher visible, recents not in front. */
    return (lv_screen_active() == display.getMainScreen()) && launcher && launcher->checkVisible() &&
           !(recents && recents->checkVisible());
}

void dispatch_rotation(int deg)
{
    if (!s_phone) {
        return;
    }
    if (launcher_showing()) {
        s_phone->getDisplay().getAppLauncher()->applyRotation(deg);
        return;
    }
    /* Recents showing means no app is in front even if _active_app is
     * still set (the recents path pauses without clearing it) — set
     * flag+MADCTL and dispatch to nothing. Recents rotation is out
     * of scope for this build. */
    RecentsScreen *recents = s_phone->getDisplay().getRecentsScreen();
    if (recents && recents->checkVisible()) {
        return;
    }
    /* base::App (getActiveApp's return type), not phone::App —
     * both names are visible here, so the type is deduced. */
    auto *app = s_phone->getManager().getActiveApp();
    if (app) {
        app->onDisplayRotationChanged(deg);
    }
}

void reapply_launcher_if_stale()
{
    if (!s_phone || !launcher_showing()) {
        return;
    }
    AppLauncher *launcher = s_phone->getDisplay().getAppLauncher();
    if (launcher->getRotation() != s_current) {
        ESP_LOGI(TAG, "launcher rotation stale (%d != %d); re-applying", launcher->getRotation(), s_current);
        launcher->applyRotation(s_current);
    }
}

void apply_rotation(int deg, float ax, float ay)
{
    const int prev = s_current;
    s_current = deg;
    /* The LVGL flag is the input-mapping setting, not the display
     * rotation: 0 for 90/270 (host transposition), the rotation for
     * 0/180 (panel flip). See rotation_helper.hpp. */
    lv_display_t *disp = lv_display_get_default();
    if (disp) {
        lv_display_set_rotation(disp, rotation_helper::lvgl_flag_for_rotation(deg));
    }
    /* Panel-level rotation, once per accepted rotation (after the
     * 400 ms hold). The CO5300 MIPI driver has no mirror/swap_xy
     * ops, so MADCTL goes straight over the panel IO. A DCS command
     * mid-stream is the same mechanism the brightness command
     * already uses at runtime. 90/270 send 0x00 (no MV — the panel
     * cannot transpose); the transpose is done on the host. */
    esp_lcd_panel_io_handle_t io = board_display_get_panel_io_handle();
    const uint8_t madctl = rotation_helper::madctl_for_rotation(deg);
    if (io) {
        esp_err_t err = esp_lcd_panel_io_tx_param(io, LCD_CMD_MADCTL, &madctl, 1);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "MADCTL 0x%02x failed: %s", madctl, esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "no panel IO handle; LVGL rotation only");
    }
    dispatch_rotation(deg);
    /* Force a full redraw with the new rotation: the DSI panel must
     * re-render, not just keep showing the old framebuffer. */
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGI(TAG, "auto-rotate: %d -> %d (ax %.2f ay %.2f) MADCTL 0x%02x", prev, deg, ax, ay, madctl);
}

void rotation_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    const int64_t now = esp_timer_get_time();
    imu_sample_t s;
    if (imu_service_get(&s) == ESP_OK) {
        const float ax = s.accel[0];
        const float ay = s.accel[1];
        /* Throttled diagnostic (1 Hz): proves this runs and shows
         * what the orientation code sees, so a future "screen does
         * not turn" can be told apart from "orientation never runs". */
        if (now - s_last_diag_us >= kDiagPeriodUs) {
            s_last_diag_us = now;
            ESP_LOGI(TAG, "orient: ax %.2f ay %.2f flat=%d", ax, ay,
                     fmaxf(fabsf(ax), fabsf(ay)) <= kFlatGuardG ? 1 : 0);
        }
        if (fmaxf(fabsf(ax), fabsf(ay)) <= kFlatGuardG) {
            s_pending = -1;   /* flat or free-fall: keep the rotation */
        } else {
            /* Physical tilt angle, quantized to the nearest 90.
             * atan2f returns [-pi, pi]; normalize to [0, 360). The
             * negated ax is the LVGL rotation, not the tilt angle:
             * LVGL 90 is a counter-clockwise turn of the image, so
             * the rotation that keeps the UI upright is
             * atan2f(-ax, ay). */
            float deg = atan2f(-ax, ay) * 180.0f / 3.14159265f;
            if (deg < 0.0f) {
                deg += 360.0f;
            }
            const int quant = ((int)(deg + 45.0f) / 90 % 4) * 90;
            if (quant == s_current) {
                s_pending = -1;
            } else if (quant != s_pending) {
                s_pending = quant;
                s_pending_since_us = now;
            } else if (now - s_pending_since_us >= kStabilityHoldUs) {
                s_pending = -1;
                apply_rotation(quant, ax, ay);
            }
        }
    }
    /* The launcher may have become visible while rotated (HOME nav /
     * app close); re-apply if its stored rotation is stale. */
    reapply_launcher_if_stale();
}

} // namespace

esp_err_t rotation_service_start(Phone *phone)
{
    if (s_timer) {
        return ESP_OK;
    }
    if (!phone) {
        return ESP_ERR_INVALID_ARG;
    }
    s_phone = phone;
    /* The IMU stays on while the board is on (see the power tradeoff
     * in the file comment). Refcounted: Muse and Motion add their own
     * refs while open, and the service's ref keeps it sampling
     * between apps so the launcher rotates too. */
    if (imu_service_start() != ESP_OK) {
        ESP_LOGW(TAG, "IMU unavailable; rotation stays at 0");
        s_phone = nullptr;
        return ESP_ERR_INVALID_STATE;
    }
    s_imu_started = true;
    s_timer = lv_timer_create(rotation_timer_cb, kPollPeriodMs, nullptr);
    if (!s_timer) {
        imu_service_stop();
        s_imu_started = false;
        s_phone = nullptr;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "rotation service started (%d ms poll)", (int)kPollPeriodMs);
    return ESP_OK;
}

void rotation_service_stop(void)
{
    if (s_timer) {
        lv_timer_delete(s_timer);
        s_timer = nullptr;
    }
    if (s_imu_started) {
        imu_service_stop();
        s_imu_started = false;
    }
    s_phone = nullptr;
    s_pending = -1;
}

int rotation_service_get_rotation(void)
{
    return s_current;
}
