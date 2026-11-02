/*
 * Fail-safe watering controller: one capacitive soil sensor, one pump.
 *
 * SPDX-License-Identifier: MIT
 */
#include <inttypes.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "moisture_sensor.h"
#include "net.h"
#include "pump.h"
#include "watering_logic.h"

#define TICK_MS 1000
#define REPORT_MS (60 * 1000)
#define CLEAR_HOLD_TICKS 3 /* hold the clear button this many seconds */

static const char *TAG = "watering";

static const wl_config_t WL_CFG = {
    .dry_pct = CONFIG_WATERING_DRY_PCT,
    .wet_pct = CONFIG_WATERING_WET_PCT,
    .pulse_ms = CONFIG_WATERING_PULSE_S * 1000u,
    .soak_ms = CONFIG_WATERING_SOAK_MIN * 60u * 1000u,
    .max_pulses_per_cycle = CONFIG_WATERING_MAX_PULSES,
    .min_rise_pct = CONFIG_WATERING_MIN_RISE_PCT,
    .budget_ms = CONFIG_WATERING_BUDGET_S * 1000u,
    .budget_window_ms = 24u * 60u * 60u * 1000u,
    .sensor_grace_ms = CONFIG_WATERING_SENSOR_GRACE_S * 1000u,
};

static uint64_t now_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000;
}

/*
 * The fault and the pump on-time are stored in NVS, so a reboot neither
 * clears a fault nor starts a fresh on-time budget.
 */
static wl_saved_t load_saved(void)
{
    wl_saved_t saved = {.fault = WL_FAULT_NONE};
    nvs_handle_t nvs;
    if (nvs_open("watering", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t fault = WL_FAULT_NONE;
        nvs_get_u8(nvs, "fault", &fault);
        nvs_get_u32(nvs, "on_ms", &saved.on_ms);
        nvs_close(nvs);
        saved.fault = fault <= WL_FAULT_BUDGET ? (wl_fault_t)fault : WL_FAULT_SENSOR;
    }
    return saved;
}

static void store_saved(wl_saved_t saved)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("watering", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, "fault", (uint8_t)saved.fault);
        if (err == ESP_OK) {
            err = nvs_set_u32(nvs, "on_ms", saved.on_ms);
        }
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot store fault and on-time: %s", esp_err_to_name(err));
    }
}

static const char *reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_SW: return "software";
    default: return "other";
    }
}

static void report(const wl_ctx_t *ctx, wl_reading_t reading, sensor_sample_t sample)
{
    char moisture[16] = "null"; /* an invalid reading has no moisture value */
    if (reading.valid) {
        snprintf(moisture, sizeof(moisture), "%.1f", reading.moisture_pct);
    }
    char json[192];
    snprintf(json, sizeof(json),
             "{\"state\":\"%s\",\"fault\":\"%s\",\"valid\":%s,\"mv\":%d,\"spread_mv\":%d,"
             "\"moisture\":%s,\"pump_s_window\":%" PRIu32 ",\"reset\":\"%s\"}",
             wl_state_name(ctx->state), wl_fault_name(ctx->fault), reading.valid ? "true" : "false", sample.mv,
             sample.spread_mv, moisture, ctx->window_on_ms / 1000, reset_reason());
    ESP_LOGI(TAG, "%s", json);
    net_publish("state", json, false);
    /* Retained, and refreshed here so a change made while offline still arrives. */
    net_publish("fault", wl_fault_name(ctx->fault), true);
}

static void control_task(void *arg)
{
    wl_saved_t saved = load_saved();
    wl_ctx_t ctx;
    wl_init(&ctx, &WL_CFG, now_ms(), saved);
    if (ctx.state == WL_FAULT) {
        ESP_LOGE(TAG, "stored fault: %s; hold GPIO %d low for %d s to clear it", wl_fault_name(ctx.fault),
                 CONFIG_WATERING_CLEAR_GPIO, CLEAR_HOLD_TICKS);
    }
    ESP_LOGI(TAG, "pump on-time carried over: %" PRIu32 " s", saved.on_ms / 1000);
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    bool pump_on = false;
    int clear_ticks = 0;
    uint64_t last_report = 0;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        sensor_sample_t sample;
        wl_reading_t reading = sensor_read(&sample);
        wl_state_t state_before = ctx.state;

        bool on = wl_tick(&ctx, now_ms(), reading);

        if (ctx.state == WL_FAULT && gpio_get_level(CONFIG_WATERING_CLEAR_GPIO) == 0) {
            if (++clear_ticks >= CLEAR_HOLD_TICKS) {
                ESP_LOGW(TAG, "fault %s cleared by button", wl_fault_name(ctx.fault));
                wl_clear_fault(&ctx, now_ms());
                clear_ticks = 0;
            }
        } else {
            clear_ticks = 0;
        }

        /* Stored before the pump switches on, so a reset mid-pulse still counts. */
        wl_saved_t current = wl_saved(&ctx);
        if (current.fault != saved.fault || current.on_ms != saved.on_ms) {
            if (current.fault != saved.fault) {
                ESP_LOGW(TAG, "fault: %s", wl_fault_name(current.fault));
            }
            store_saved(current);
            saved = current;
        }

        if (on && !pump_on) {
            pump_start(WL_CFG.pulse_ms);
#if CONFIG_WATERING_TEST_STALL
            ESP_LOGW(TAG, "bring-up test: the control task stalls during this pulse");
            vTaskDelay(portMAX_DELAY);
#endif
        } else if (!on && pump_on) {
#if !CONFIG_WATERING_TEST_NO_PUMP_STOP
            pump_stop();
#endif
        }
        pump_on = on;

        /* Every fault change is also a state change, so it is reported here. */
        if (ctx.state != state_before || now_ms() - last_report >= REPORT_MS) {
            report(&ctx, reading, sample);
            last_report = now_ms();
        }

        esp_task_wdt_reset();
        xTaskDelayUntil(&wake, pdMS_TO_TICKS(TICK_MS));
    }
}

void app_main(void)
{
    /* First thing: drive the pump gate low. */
    ESP_ERROR_CHECK(pump_init(CONFIG_WATERING_PUMP_GPIO));

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "erasing NVS (%s): a stored fault and on-time are lost", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    const sensor_cal_t cal = {
        .dry_mv = CONFIG_WATERING_SENSOR_DRY_MV,
        .wet_mv = CONFIG_WATERING_SENSOR_WET_MV,
        .min_mv = CONFIG_WATERING_SENSOR_MIN_MV,
        .max_mv = CONFIG_WATERING_SENSOR_MAX_MV,
        .max_spread_mv = CONFIG_WATERING_SENSOR_MAX_SPREAD_MV,
    };
    ESP_ERROR_CHECK(sensor_init(CONFIG_WATERING_SENSOR_GPIO, &cal));
    ESP_ERROR_CHECK(wl_config_is_valid(&WL_CFG) ? ESP_OK : ESP_ERR_INVALID_ARG);

    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << CONFIG_WATERING_CLEAR_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button));

    ESP_LOGI(TAG, "reset reason: %s", reset_reason());
    ESP_ERROR_CHECK(xTaskCreate(control_task, "control", 4096, NULL, 5, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    net_start();
}
