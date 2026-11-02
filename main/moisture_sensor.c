/*
 * Capacitive soil moisture sensor on ADC1, read with the oneshot driver.
 *
 * Each reading is a burst of samples, one RTOS tick apart (10 ms at the
 * default 100 Hz). The median is converted to a percentage between two
 * calibration points; the burst is rejected if the median is out of range
 * or the samples disagree too much.
 *
 * SPDX-License-Identifier: MIT
 */
#include "moisture_sensor.h"

#include <math.h>
#include <stdlib.h>

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define SAMPLES 16
#define TRIM 2 /* samples ignored at each end when measuring the spread */

/* NAN fails every comparison, so a missed validity check cannot start the pump. */
#define INVALID ((wl_reading_t){.valid = false, .moisture_pct = NAN})

static const char *TAG = "sensor";
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static adc_channel_t s_channel;
static sensor_cal_t s_cal;

static int compare_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

esp_err_t sensor_init(int gpio, const sensor_cal_t *cal)
{
    adc_unit_t unit;
    ESP_RETURN_ON_ERROR(adc_oneshot_io_to_channel(gpio, &unit, &s_channel), TAG, "GPIO %d has no ADC channel", gpio);
    ESP_RETURN_ON_FALSE(unit == ADC_UNIT_1, ESP_ERR_INVALID_ARG, TAG, "GPIO %d is not on ADC1", gpio);
    ESP_RETURN_ON_FALSE(cal->dry_mv > cal->wet_mv, ESP_ERR_INVALID_ARG, TAG, "dry_mv must be above wet_mv");
    s_cal = *cal;

    const adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = ADC_UNIT_1};
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc), TAG, "adc_oneshot_new_unit failed");
    const adc_oneshot_chan_cfg_t chan_cfg = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, s_channel, &chan_cfg), TAG, "channel config failed");

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1, .chan = s_channel, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    ESP_RETURN_ON_ERROR(adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali), TAG, "no ADC calibration data");
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    const adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    ESP_RETURN_ON_ERROR(adc_cali_create_scheme_line_fitting(&cali_cfg, &s_cali), TAG, "no ADC calibration data");
#else
#error "This example needs an ADC calibration scheme"
#endif
    ESP_LOGI(TAG, "GPIO %d = ADC1 channel %d, dry %d mV, wet %d mV", gpio, s_channel, cal->dry_mv, cal->wet_mv);
    return ESP_OK;
}

wl_reading_t sensor_read(sensor_sample_t *sample)
{
    int mv[SAMPLES];
    for (int i = 0; i < SAMPLES; i++) {
        int raw;
        if (adc_oneshot_read(s_adc, s_channel, &raw) != ESP_OK ||
            adc_cali_raw_to_voltage(s_cali, raw, &mv[i]) != ESP_OK) {
            *sample = (sensor_sample_t){.mv = -1, .spread_mv = -1};
            return INVALID;
        }
        if (i < SAMPLES - 1) {
            vTaskDelay(1);
        }
    }
    qsort(mv, SAMPLES, sizeof(mv[0]), compare_int);
    int median = (mv[SAMPLES / 2 - 1] + mv[SAMPLES / 2]) / 2;
    int spread = mv[SAMPLES - 1 - TRIM] - mv[TRIM];
    *sample = (sensor_sample_t){.mv = median, .spread_mv = spread};

    if (median < s_cal.min_mv || median > s_cal.max_mv ||
        spread > s_cal.max_spread_mv) {
        return INVALID;
    }
    /* The output voltage falls as the soil gets wetter. */
    float span = (float)(s_cal.dry_mv - s_cal.wet_mv);
    float pct = 100.0f * (float)(s_cal.dry_mv - median) / span;
    pct = pct < 0.0f ? 0.0f : pct > 100.0f ? 100.0f : pct;
    return (wl_reading_t){.valid = true, .moisture_pct = pct};
}
