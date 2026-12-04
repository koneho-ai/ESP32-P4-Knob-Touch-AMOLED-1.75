/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * System orientation service (build #65, system-wide rotation).
 * Owns the display rotation for the whole board: polls the IMU,
 * quantizes the tilt to 0/90/180/270, and on an accepted rotation
 * sets the LVGL flag + panel MADCTL and dispatches to whoever is
 * showing (the launcher, or the active app via
 * App::onDisplayRotationChanged). Replaces MuseUi::updateOrientation,
 * which did the same job for the Muse app only.
 *
 * C++ only (the API takes a Phone*). Start it from main.cpp after
 * the display/LVGL is up, inside the LvLockGuard block next to the
 * clock timer — LVGL timers need the lock.
 */

#pragma once

#include "esp_err.h"

namespace esp_brookesia::systems::phone {
class Phone;
}

/**
 * @brief Start the rotation service: starts the IMU (refcounted — it
 *        stays on while the board is on, see the tradeoff note in
 *        rotation_service.cpp) and creates the 200 ms poll timer.
 *        Safe to call twice (second call is a no-op).
 *
 * @param phone The phone object (must outlive the service).
 * @return ESP_OK, or the IMU start error (rotation stays at 0).
 */
esp_err_t rotation_service_start(esp_brookesia::systems::phone::Phone *phone);

/**
 * @brief Stop the service (timer + the IMU refcount). Not called in
 *        normal operation — the service runs for the life of the board.
 */
void rotation_service_stop(void);

/**
 * @brief The accepted display rotation in degrees (0/90/180/270).
 *        This is the source of truth for "which way is up" — NOT the
 *        LVGL rotation flag, which stays 0 for 90/270 (see
 *        rotation_helper.hpp: the flag is only the input-mapping
 *        setting, and setting it for a host-transposed rotation would
 *        make every tap land at the element's home position).
 *        Returns 0 before the service starts.
 */
int rotation_service_get_rotation(void);
