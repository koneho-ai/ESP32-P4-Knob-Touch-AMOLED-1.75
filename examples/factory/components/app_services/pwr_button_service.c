/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_board_periph.h"
#include "periph_gpio.h"
#include "pwr_button_service.h"

#define PWR_BUTTON_PERIPH   "gpio_power"
/* Waveshare 02_buttons debounces both buttons at 30 ms. */
#define PWR_BUTTON_DEBOUNCE_US  (30 * 1000)
/* A hold starts at 250 ms: long enough to be deliberate, far under the
 * AXP2101 PWRON power-off time (seconds), so a hold never powers off. */
#define PWR_BUTTON_HOLD_US      (250 * 1000)
/* Two presses count as a double tap when the gap between the first
 * release and the second press is under 400 ms. */
#define PWR_BUTTON_TAP_GAP_US   (400 * 1000)
#define PWR_BUTTON_MAX_LISTENERS 4
#define PWR_BUTTON_TASK_STACK   3072
#define PWR_BUTTON_TASK_PRIORITY 4

/* PWR reads HIGH when pressed (BSS138 inverter) and LOW when released. */
#define PWR_BUTTON_PRESSED_LEVEL 1

typedef enum {
    PWR_STATE_IDLE,     /* No press in progress, no tap waiting */
    PWR_STATE_PRESSED,  /* First press confirmed; timing it for a hold */
    PWR_STATE_HOLDING,  /* Hold started; waiting for the release */
    PWR_STATE_TAP_WAIT, /* First tap done; waiting for a second press */
    PWR_STATE_PRESSED2, /* Second press confirmed; timing it for a hold */
} pwr_state_t;

typedef struct {
    pwr_button_cb_t cb;
    void *user_ctx;
} pwr_listener_t;

static const char *TAG = "pwr_button";

static gpio_num_t s_gpio = GPIO_NUM_NC;
static TaskHandle_t s_task;
static portMUX_TYPE s_pin_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_listeners_lock = portMUX_INITIALIZER_UNLOCKED;
static pwr_listener_t s_listeners[PWR_BUTTON_MAX_LISTENERS];
static int s_listener_count;

/* Edge bookkeeping, written by the ISR, read by the task. */
static uint32_t s_last_edge_us;    // Time of the latest edge; guarded by s_pin_lock
static bool s_settling;            // An edge has not been confirmed yet; guarded by s_pin_lock
/* Confirmed level and gesture state, owned by the button task. */
static bool s_pressed;             // Confirmed level (true = pressed)
static pwr_state_t s_state = PWR_STATE_IDLE;
static uint32_t s_press_us;        // Time the current press was confirmed
static uint32_t s_tap_release_us;  // Time the first tap was released

/* Every edge only restarts the debounce time; the task decides once the level holds */
static void IRAM_ATTR pwr_button_isr(void *arg)
{
    (void)arg;
    const uint32_t now = (uint32_t)esp_timer_get_time();
    portENTER_CRITICAL_ISR(&s_pin_lock);
    s_last_edge_us = now;
    s_settling = true;
    portEXIT_CRITICAL_ISR(&s_pin_lock);

    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static bool top_listener(pwr_listener_t *out)
{
    taskENTER_CRITICAL(&s_listeners_lock);
    bool found = s_listener_count > 0;
    if (found) {
        *out = s_listeners[s_listener_count - 1];
    }
    taskEXIT_CRITICAL(&s_listeners_lock);
    return found;
}

static void deliver(pwr_button_event_t event)
{
    ESP_LOGI(TAG, "PWR %s",
             event == PWR_BUTTON_HOLD_START ? "hold start" :
             event == PWR_BUTTON_HOLD_END ? "hold end" : "double tap");
    pwr_listener_t listener;
    if (top_listener(&listener)) {
        listener.cb(event, listener.user_ctx);
    }
}

/* A press was confirmed (level held through the debounce time) */
static void on_press(uint32_t now)
{
    switch (s_state) {
    case PWR_STATE_IDLE:
        s_state = PWR_STATE_PRESSED;
        s_press_us = now;
        break;
    case PWR_STATE_TAP_WAIT:
        s_state = PWR_STATE_PRESSED2;
        s_press_us = now;
        break;
    default:
        /* A press while already pressed or holding: a bounce the
         * debounce missed, or a second finger; ignore it. */
        break;
    }
}

/* A release was confirmed (level held through the debounce time) */
static void on_release(uint32_t now)
{
    switch (s_state) {
    case PWR_STATE_PRESSED:
        /* Short first press: a tap. It does nothing on its own; it only
         * counts if a second press follows inside the tap gap. */
        s_state = PWR_STATE_TAP_WAIT;
        s_tap_release_us = now;
        break;
    case PWR_STATE_HOLDING:
        deliver(PWR_BUTTON_HOLD_END);
        s_state = PWR_STATE_IDLE;
        break;
    case PWR_STATE_PRESSED2:
        /* Short second press: the double tap is complete. */
        deliver(PWR_BUTTON_DOUBLE_TAP);
        s_state = PWR_STATE_IDLE;
        break;
    default:
        break;
    }
}

/* Confirms the level once it held for the debounce time; returns the ticks until the next check */
static TickType_t confirm_level(void)
{
    taskENTER_CRITICAL(&s_pin_lock);
    const bool settling = s_settling;
    const uint32_t now = (uint32_t)esp_timer_get_time();
    const uint32_t held_us = now - s_last_edge_us;  // Wraps safely every 71 minutes
    const bool ready = settling && held_us >= PWR_BUTTON_DEBOUNCE_US;
    bool pressed = false;
    if (ready) {
        s_settling = false;
        // Keep the stability decision and GPIO confirmation in the same
        // critical section as the ISR's latest-edge update.
        pressed = gpio_get_level(s_gpio) == PWR_BUTTON_PRESSED_LEVEL;
    }
    taskEXIT_CRITICAL(&s_pin_lock);

    if (settling && !ready) {
        const uint32_t left = PWR_BUTTON_DEBOUNCE_US - held_us;
        const TickType_t ticks = pdMS_TO_TICKS((left + 999) / 1000);
        return ticks > 0 ? ticks : 1;
    }
    if (!ready) {
        return portMAX_DELAY;
    }
    if (pressed != s_pressed) {
        s_pressed = pressed;
        if (pressed) {
            on_press(now);
        } else {
            on_release(now);
        }
    }
    return portMAX_DELAY;
}

/* Fires any gesture whose deadline passed; returns the ticks until the next deadline */
static TickType_t check_timeouts(void)
{
    const uint32_t now = (uint32_t)esp_timer_get_time();
    uint32_t wait_us = UINT32_MAX;
    switch (s_state) {
    case PWR_STATE_PRESSED:
    case PWR_STATE_PRESSED2: {
        /* A press held past the threshold is a hold, not a tap. */
        const uint32_t held_us = now - s_press_us;
        if (held_us >= PWR_BUTTON_HOLD_US) {
            deliver(PWR_BUTTON_HOLD_START);
            s_state = PWR_STATE_HOLDING;
        } else {
            wait_us = PWR_BUTTON_HOLD_US - held_us;
        }
        break;
    }
    case PWR_STATE_TAP_WAIT: {
        /* No second press inside the gap: a lone tap, which does nothing. */
        const uint32_t gap_us = now - s_tap_release_us;
        if (gap_us >= PWR_BUTTON_TAP_GAP_US) {
            s_state = PWR_STATE_IDLE;
        } else {
            wait_us = PWR_BUTTON_TAP_GAP_US - gap_us;
        }
        break;
    }
    default:
        break;
    }
    if (wait_us == UINT32_MAX) {
        return portMAX_DELAY;
    }
    const TickType_t ticks = pdMS_TO_TICKS((wait_us + 999) / 1000);
    return ticks > 0 ? ticks : 1;
}

static void pwr_button_task(void *arg)
{
    (void)arg;
    TickType_t wait = portMAX_DELAY;
    while (true) {
        ulTaskNotifyTake(pdTRUE, wait);
        /* A level change can also make a timeout due (a press starts
         * the hold clock), so always check both. */
        TickType_t level_wait = confirm_level();
        TickType_t timeout_wait = check_timeouts();
        wait = level_wait < timeout_wait ? level_wait : timeout_wait;
    }
}

esp_err_t pwr_button_service_init(void)
{
    if (s_task) {
        return ESP_OK;
    }

    // The Board Manager configured the pin as a pulled-up input but left
    // its interrupt disabled, so enable both-edge interrupts here.
    periph_gpio_handle_t *handle = NULL;
    ESP_RETURN_ON_ERROR(esp_board_periph_ref_handle(PWR_BUTTON_PERIPH, (void **)&handle), TAG,
                        "%s missing", PWR_BUTTON_PERIPH);
    s_gpio = handle->gpio_num;
    s_pressed = gpio_get_level(s_gpio) == PWR_BUTTON_PRESSED_LEVEL;

    ESP_RETURN_ON_FALSE(xTaskCreate(pwr_button_task, "pwr_button", PWR_BUTTON_TASK_STACK, NULL,
                                    PWR_BUTTON_TASK_PRIORITY, &s_task) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "Create task failed");

    ESP_RETURN_ON_ERROR(gpio_set_intr_type(s_gpio, GPIO_INTR_ANYEDGE), TAG,
                        "Set GPIO%d interrupt type failed", s_gpio);
    // The touch driver normally installed the shared GPIO ISR service already
    esp_err_t ret = gpio_isr_handler_add(s_gpio, pwr_button_isr, NULL);
    if (ret == ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(gpio_install_isr_service(0), TAG, "Install GPIO ISR service failed");
        ret = gpio_isr_handler_add(s_gpio, pwr_button_isr, NULL);
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "Add GPIO%d handler failed", s_gpio);
    ESP_LOGI(TAG, "PWR button on GPIO%d (active HIGH)", s_gpio);
    return ESP_OK;
}

esp_err_t pwr_button_service_attach(pwr_button_cb_t cb, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(cb, ESP_ERR_INVALID_ARG, TAG, "Invalid callback");

    esp_err_t ret = ESP_ERR_NO_MEM;
    taskENTER_CRITICAL(&s_listeners_lock);
    if (s_listener_count < PWR_BUTTON_MAX_LISTENERS) {
        s_listeners[s_listener_count++] = (pwr_listener_t) {
            .cb = cb, .user_ctx = user_ctx
        };
        ret = ESP_OK;
    }
    taskEXIT_CRITICAL(&s_listeners_lock);
    return ret;
}

void pwr_button_service_detach(pwr_button_cb_t cb, void *user_ctx)
{
    taskENTER_CRITICAL(&s_listeners_lock);
    for (int i = s_listener_count - 1; i >= 0; i--) {
        if (s_listeners[i].cb == cb && s_listeners[i].user_ctx == user_ctx) {
            memmove(&s_listeners[i], &s_listeners[i + 1], (s_listener_count - i - 1) * sizeof(s_listeners[0]));
            s_listener_count--;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_listeners_lock);
}
