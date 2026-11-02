/*
 * Pump output on a logic-level N-MOSFET gate.
 *
 * The gate has an external pull-down, so the pump stays off after power-on or
 * an EN reset while the pin is still an input. Every pulse arms a one-shot
 * timer that switches the pump off on its own, even if the control task is
 * late. A panic reboot resets only the CPU and leaves the GPIO driven, so the
 * task watchdog hook below switches the pump off before the panic handler.
 *
 * Do not call gpio_reset_pin() on this pin (it enables the internal pull-up)
 * or gpio_hold_en() (it would keep the pump on through a watchdog reset).
 *
 * SPDX-License-Identifier: MIT
 */
#include "pump.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"

static gpio_num_t s_gpio = GPIO_NUM_NC;
static esp_timer_handle_t s_hard_stop;

static void hard_stop(void *arg)
{
    (void)arg;
    gpio_set_level(s_gpio, 0);
}

/* Runs in the task watchdog interrupt, before the panic handler. */
void esp_task_wdt_isr_user_handler(void)
{
    if (s_gpio != GPIO_NUM_NC) {
        gpio_set_level(s_gpio, 0);
    }
}

esp_err_t pump_init(int gpio)
{
    s_gpio = (gpio_num_t)gpio;
    ESP_RETURN_ON_ERROR(gpio_set_level(s_gpio, 0), "pump", "invalid pump GPIO %d", gpio);
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << gpio,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), "pump", "gpio_config failed");
    ESP_RETURN_ON_ERROR(gpio_set_level(s_gpio, 0), "pump", "gpio_set_level failed");

    const esp_timer_create_args_t timer = {.callback = hard_stop, .name = "pump_hard_stop"};
    return esp_timer_create(&timer, &s_hard_stop);
}

void pump_start(uint32_t max_ms)
{
    uint64_t timeout_us = (uint64_t)max_ms * 1000;
    esp_timer_stop(s_hard_stop); /* not running is fine */
    if (esp_timer_start_once(s_hard_stop, timeout_us) != ESP_OK) {
        return; /* no hard stop, no pulse */
    }
    gpio_set_level(s_gpio, 1);
}

void pump_stop(void)
{
    gpio_set_level(s_gpio, 0);
    esp_timer_stop(s_hard_stop);
}
