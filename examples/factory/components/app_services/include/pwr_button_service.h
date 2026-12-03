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
 * Gestures of the PWR button (GPIO2, active HIGH through the onboard
 * BSS138 inverter). The button is also wired to the AXP2101 PWRON pin,
 * so a long press powers the board off; the hold threshold is 250 ms,
 * far under any PMIC power-off time, and there is no long-press action.
 */
typedef enum {
    PWR_BUTTON_HOLD_START,  /*!< Press held for 250 ms: a hold begins */
    PWR_BUTTON_HOLD_END,    /*!< The hold's press was released */
    PWR_BUTTON_DOUBLE_TAP,  /*!< Two quick presses, each under 250 ms, gap under 400 ms */
} pwr_button_event_t;

/**
 * @brief  Called with a recognised PWR-button gesture
 *
 *         Runs in the button task; it must not block and must not touch
 *         LVGL (the Muse app posts a control event from here). A single
 *         short tap produces no event.
 */
typedef void (*pwr_button_cb_t)(pwr_button_event_t event, void *user_ctx);

/**
 * @brief  Start watching the PWR button on the Board Manager gpio_power pin
 *
 *         The board definition leaves the pin's interrupt disabled, so
 *         this enables both-edge interrupts itself.
 */
esp_err_t pwr_button_service_init(void);

/**
 * @brief  Send PWR-button gestures to this callback until it is detached
 *
 *         Only the most recently attached callback receives gestures, so
 *         a page that opens on top of another takes the button over and
 *         hands it back on detach.
 */
esp_err_t pwr_button_service_attach(pwr_button_cb_t cb, void *user_ctx);

/**
 * @brief  Stop sending PWR-button gestures to a callback attached earlier
 */
void pwr_button_service_detach(pwr_button_cb_t cb, void *user_ctx);

#ifdef __cplusplus
}
#endif
