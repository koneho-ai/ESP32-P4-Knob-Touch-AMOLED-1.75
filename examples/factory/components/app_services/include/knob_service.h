/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  Called with the knob movement since the last call
 *
 *         `steps` is positive for clockwise and negative for counter-clockwise
 *         detents. `speed_dps` is the instant speed of the most recent detent
 *         in the batch, in detents per second (0 when there is no previous
 *         detent to measure against). It runs in the knob task with the LVGL
 *         lock held, so it may update widgets directly but must not block.
 */
typedef void (*knob_step_cb_t)(int steps, float speed_dps, void *user_ctx);

/**
 * @brief  Start counting knob detents from the Board Manager knob GPIOs
 */
esp_err_t knob_service_init(void);

/**
 * @brief  Send knob steps to this callback until it is detached
 *
 *         Only the most recently attached callback receives steps, so a page that
 *         opens on top of another takes the knob over and hands it back on detach.
 */
esp_err_t knob_service_attach(knob_step_cb_t cb, void *user_ctx);

/**
 * @brief  Stop sending knob steps to a callback attached earlier
 */
void knob_service_detach(knob_step_cb_t cb, void *user_ctx);

/**
 * @brief  Cumulative detents since boot (clockwise positive)
 *
 *         Counts every confirmed detent, whether or not a listener was
 *         attached at the time, so it is the knob's position since boot.
 */
int knob_service_position(void);

/**
 * @brief  Direction of the last turn: +1 clockwise, -1 counter-clockwise, 0 none yet
 */
int knob_service_last_direction(void);

/**
 * @brief  Instant speed of the last confirmed detent, in detents per second
 *
 *         Measured from the gap to the previous confirmed detent; 0 when no
 *         detent has been confirmed yet (or the first detent after boot).
 */
float knob_service_last_speed_dps(void);

#ifdef __cplusplus
}
#endif
