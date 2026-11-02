/*
 * Optional Wi-Fi and MQTT reporting. The control loop never waits for it.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>

/* Starts Wi-Fi and MQTT in the background. Does nothing if no SSID is configured. */
void net_start(void);

/*
 * Publishes under CONFIG_WATERING_MQTT_TOPIC/<suffix> without blocking.
 * The message is dropped while offline or if the queue is full.
 */
void net_publish(const char *suffix, const char *payload, bool retain);
