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
#include "board_app.h"
#include "haptic_service.h"
#include "knob_service.h"

#define KNOB_PERIPH_CW      "gpio_knob_cw"
#define KNOB_PERIPH_CCW     "gpio_knob_ccw"
/* Measured on the knob: a detent holds its switch closed for 5 ms or more and detents are
 * at least 12 ms apart, while contact bounce and the brief touch of the opposite switch
 * when a detent releases last well under 1 ms. A level that holds for 2 ms is real. */
#define KNOB_SETTLE_US      (2 * 1000)
#define KNOB_MAX_LISTENERS  4
#define KNOB_TASK_STACK     3072
#define KNOB_TASK_PRIORITY  4

typedef struct {
    const char *periph_name;
    int8_t step;
    gpio_num_t gpio;
    esp_timer_handle_t timer;   // One-shot settle timer; guarded by s_pin_lock
    bool pending;               // A settle confirmation is in flight; guarded by s_pin_lock
} knob_pin_t;

typedef struct {
    knob_step_cb_t cb;
    void *user_ctx;
} knob_listener_t;

static const char *TAG = "knob";

static knob_pin_t s_pins[] = {
    {.periph_name = KNOB_PERIPH_CW, .step = 1, .gpio = GPIO_NUM_NC},
    {.periph_name = KNOB_PERIPH_CCW, .step = -1, .gpio = GPIO_NUM_NC},
};
#define KNOB_PIN_COUNT (sizeof(s_pins) / sizeof(s_pins[0]))

static TaskHandle_t s_task;
static portMUX_TYPE s_pin_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_listeners_lock = portMUX_INITIALIZER_UNLOCKED;
static knob_listener_t s_listeners[KNOB_MAX_LISTENERS];
static int s_listener_count;
/* Cumulative detents since boot, the direction of the last turn (+1 clockwise,
 * -1 counter-clockwise, 0 none yet), and the instant speed of the last
 * confirmed detent in detents per second. Only the settle timer callback
 * writes them (single writer); a 32-bit aligned read is atomic on this core,
 * so sensors.read and the getters can snapshot them without a lock. */
static int s_position = 0;
static int s_last_dir = 0;
static float s_last_speed_dps = 0.0f;
static int64_t s_prev_detent_us = 0;    // esp_timer time of the last confirmed detent
/* Confirmed detents not yet delivered, and the speed of the most recent one.
 * Written by the settle timer callback, drained by the knob task; guarded by
 * s_pin_lock. */
static int s_pending_steps = 0;
static float s_pending_speed_dps = 0.0f;

/* A falling edge starts the settle timer; the timer callback below decides.
 * esp_timer_start_once is IRAM and spinlock-only, so it is safe from ISR.
 * The interrupt is falling-edge only (narrowed from both edges in init), so
 * the ISR never needs to read the pin level. */
static void IRAM_ATTR knob_isr(void *arg)
{
    knob_pin_t *pin = (knob_pin_t *)arg;
    portENTER_CRITICAL_ISR(&s_pin_lock);
    const bool start = !pin->pending;
    if (start) {
        pin->pending = true;
    }
    portEXIT_CRITICAL_ISR(&s_pin_lock);
    if (start && esp_timer_start_once(pin->timer, KNOB_SETTLE_US) != ESP_OK) {
        // Timer already armed (should not happen while pending guards it);
        // clear the flag so the next falling edge retries.
        portENTER_CRITICAL_ISR(&s_pin_lock);
        pin->pending = false;
        portEXIT_CRITICAL_ISR(&s_pin_lock);
    }
}

/* Runs in the esp_timer task 2 ms after a falling edge. A level that is still
 * low is a real detent: count it here, where the display lock can never stall
 * the counting. Bounce (<1 ms) and the opposite switch's brief touch on
 * release (<1 ms) are already high again, so they are discarded. */
static void knob_confirm_cb(void *arg)
{
    knob_pin_t *pin = (knob_pin_t *)arg;
    const bool held = gpio_get_level(pin->gpio) == 0;
    const int64_t now = esp_timer_get_time();
    int steps = 0;
    taskENTER_CRITICAL(&s_pin_lock);
    pin->pending = false;
    if (held) {
        float speed_dps = 0.0f;
        if (s_prev_detent_us != 0) {
            const int64_t gap_us = now - s_prev_detent_us;
            if (gap_us > 0) {
                speed_dps = 1000000.0f / (float)gap_us;
            }
        }
        s_prev_detent_us = now;
        steps = pin->step;
        s_position += steps;
        s_last_dir = steps > 0 ? 1 : -1;
        s_last_speed_dps = speed_dps;
        s_pending_steps += steps;
        s_pending_speed_dps = speed_dps;
    }
    taskEXIT_CRITICAL(&s_pin_lock);
    if (steps != 0) {
        (void)xTaskNotifyGive(s_task);
    }
}

static bool top_listener(knob_listener_t *out)
{
    taskENTER_CRITICAL(&s_listeners_lock);
    bool found = s_listener_count > 0;
    if (found) {
        *out = s_listeners[s_listener_count - 1];
    }
    taskEXIT_CRITICAL(&s_listeners_lock);
    return found;
}

static void deliver(int steps, float speed_dps)
{
    ESP_LOGI(TAG, "Knob %+d (%.1f detents/s)", steps, (double)speed_dps);
    if (!board_display_lock(-1)) {
        return;
    }
    knob_listener_t listener;
    if (top_listener(&listener)) {
        listener.cb(steps, speed_dps, listener.user_ctx);
    }
    board_display_unlock();
}

static void knob_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        int steps = 0;
        float speed_dps = 0.0f;
        taskENTER_CRITICAL(&s_pin_lock);
        steps = s_pending_steps;
        speed_dps = s_pending_speed_dps;
        s_pending_steps = 0;
        taskEXIT_CRITICAL(&s_pin_lock);
        // Detents confirmed together, or while the UI was busy, arrive as one movement
        if (steps != 0) {
            // Clicks for every detent, whoever listens, before waiting for the UI
            haptic_knob_tick();
            deliver(steps, speed_dps);
        }
    }
}

esp_err_t knob_service_init(void)
{
    if (s_task) {
        return ESP_OK;
    }

    for (size_t i = 0; i < KNOB_PIN_COUNT; i++) {
        // The Board Manager configured the pin as a pulled-up input; the knob
        // service narrows the interrupt to the falling edge (press) only, so
        // the ISR never has to read the pin level.
        periph_gpio_handle_t *handle = NULL;
        ESP_RETURN_ON_ERROR(esp_board_periph_ref_handle(s_pins[i].periph_name, (void **)&handle), TAG,
                            "%s missing", s_pins[i].periph_name);
        s_pins[i].gpio = handle->gpio_num;
        ESP_RETURN_ON_ERROR(gpio_set_intr_type(s_pins[i].gpio, GPIO_INTR_NEGEDGE), TAG,
                            "Set GPIO%d intr type failed", (int)s_pins[i].gpio);
        const esp_timer_create_args_t timer_args = {
            .callback = knob_confirm_cb,
            .arg = &s_pins[i],
            .dispatch_method = ESP_TIMER_TASK,
            .name = s_pins[i].periph_name,
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &s_pins[i].timer), TAG,
                            "Create %s timer failed", s_pins[i].periph_name);
    }

    ESP_RETURN_ON_FALSE(xTaskCreate(knob_task, "knob", KNOB_TASK_STACK, NULL, KNOB_TASK_PRIORITY, &s_task) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "Create task failed");

    for (size_t i = 0; i < KNOB_PIN_COUNT; i++) {
        // The touch driver normally installed the shared GPIO ISR service already
        esp_err_t ret = gpio_isr_handler_add(s_pins[i].gpio, knob_isr, &s_pins[i]);
        if (ret == ESP_ERR_INVALID_STATE) {
            ESP_RETURN_ON_ERROR(gpio_install_isr_service(0), TAG, "Install GPIO ISR service failed");
            ret = gpio_isr_handler_add(s_pins[i].gpio, knob_isr, &s_pins[i]);
        }
        ESP_RETURN_ON_ERROR(ret, TAG, "Add GPIO%d handler failed", s_pins[i].gpio);
    }
    ESP_LOGI(TAG, "Knob on GPIO%d (clockwise) and GPIO%d (counter-clockwise)", s_pins[0].gpio, s_pins[1].gpio);
    return ESP_OK;
}

esp_err_t knob_service_attach(knob_step_cb_t cb, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(cb, ESP_ERR_INVALID_ARG, TAG, "Invalid callback");

    esp_err_t ret = ESP_ERR_NO_MEM;
    taskENTER_CRITICAL(&s_listeners_lock);
    if (s_listener_count < KNOB_MAX_LISTENERS) {
        s_listeners[s_listener_count++] = (knob_listener_t) {
            .cb = cb, .user_ctx = user_ctx
        };
        ret = ESP_OK;
    }
    taskEXIT_CRITICAL(&s_listeners_lock);
    return ret;
}

void knob_service_detach(knob_step_cb_t cb, void *user_ctx)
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

int knob_service_position(void)
{
    return s_position;
}

int knob_service_last_direction(void)
{
    return s_last_dir;
}

float knob_service_last_speed_dps(void)
{
    return s_last_speed_dps;
}
