/*
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "esp_err.h"
#include "watering_logic.h"

typedef struct {
    int dry_mv;        /* sensor output in dry soil (0 %)                */
    int wet_mv;        /* sensor output in saturated soil (100 %)       */
    int min_mv;        /* below this the reading is treated as a fault  */
    int max_mv;        /* above this the reading is treated as a fault  */
    int max_spread_mv; /* larger spread within one burst means noise or a loose wire */
} sensor_cal_t;

typedef struct {
    int mv;        /* median of the burst, or -1 if sampling failed */
    int spread_mv; /* spread of the burst after trimming the extremes */
} sensor_sample_t;

/* The GPIO must belong to ADC1. */
esp_err_t sensor_init(int gpio, const sensor_cal_t *cal);

/* Reads a burst of samples and judges whether the result is plausible. */
wl_reading_t sensor_read(sensor_sample_t *sample);
