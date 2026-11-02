/*
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"

/* Drives the gate low and configures the pin. Call this first in app_main. */
esp_err_t pump_init(int gpio);

/* Switches the pump on; a timer switches it off after max_ms whatever happens. */
void pump_start(uint32_t max_ms);

void pump_stop(void);
