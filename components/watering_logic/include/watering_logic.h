/*
 * Pulse-and-soak watering logic with fail-safe limits.
 *
 * Pure C with no ESP-IDF dependencies, so it can be unit-tested on a PC.
 * The caller supplies a monotonic time in milliseconds and one moisture
 * reading per tick; the logic decides whether the pump may run.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WL_IDLE,     /* pump off, waiting for the soil to dry out          */
    WL_WATERING, /* pump on for one pulse                              */
    WL_SOAKING,  /* pump off, letting the water spread before measuring */
    WL_FAULT,    /* pump off until the fault is cleared deliberately   */
} wl_state_t;

typedef enum {
    WL_FAULT_NONE = 0,
    WL_FAULT_SENSOR = 1,      /* readings invalid for longer than the grace period */
    WL_FAULT_NO_RESPONSE = 2, /* a full cycle of pulses barely changed the moisture */
    WL_FAULT_BUDGET = 3,      /* pump on-time limit for the window was used up      */
} wl_fault_t;

typedef struct {
    float dry_pct;                /* start a cycle below this moisture           */
    float wet_pct;                /* end the cycle at or above this moisture     */
    uint32_t pulse_ms;            /* pump on-time per pulse                      */
    uint32_t soak_ms;             /* pause after each pulse, and after boot      */
    uint32_t max_pulses_per_cycle;/* pulses allowed before the cycle must end    */
    float min_rise_pct;           /* rise expected from a full cycle             */
    uint32_t budget_ms;           /* total pump on-time allowed per window       */
    uint32_t budget_window_ms;    /* length of the budget window (e.g. 24 h)     */
    uint32_t sensor_grace_ms;     /* tolerated run of invalid readings           */
} wl_config_t;

typedef struct {
    bool valid;         /* false if the sample failed range or noise checks */
    float moisture_pct; /* 0 = calibrated dry point, 100 = calibrated wet point */
} wl_reading_t;

/* What the firmware keeps in non-volatile storage across a reboot. */
typedef struct {
    wl_fault_t fault; /* latched fault, or WL_FAULT_NONE                   */
    uint32_t on_ms;   /* pump on-time used in the window, running pulse included */
} wl_saved_t;

typedef struct {
    wl_config_t cfg;
    wl_state_t state;
    wl_fault_t fault;
    uint64_t state_since_ms;
    uint64_t invalid_since_ms;
    bool invalid_run;
    uint32_t pulses_in_cycle;
    float cycle_start_pct;
    uint64_t window_start_ms;
    uint32_t window_on_ms;
} wl_ctx_t;

/* Returns false if the configuration is inconsistent (e.g. wet <= dry). */
bool wl_config_is_valid(const wl_config_t *cfg);

/*
 * Starts in WL_SOAKING so the first pulse can only happen soak_ms after boot:
 * a reset loop cannot turn into a pump that runs continuously. Pass the state
 * saved before the reboot; the restored on-time counts against a new window.
 */
void wl_init(wl_ctx_t *ctx, const wl_config_t *cfg, uint64_t now_ms, wl_saved_t saved);

/* Advances the state machine. Returns true if the pump may be on until the next tick. */
bool wl_tick(wl_ctx_t *ctx, uint64_t now_ms, wl_reading_t reading);

/*
 * State to save after each tick, before switching the pump. A running pulse
 * counts in full, so a reset in the middle of it still uses up its on-time.
 */
wl_saved_t wl_saved(const wl_ctx_t *ctx);

/*
 * Leaves WL_FAULT and starts a new budget window. Like boot, it waits one
 * soak period before the next pulse.
 */
void wl_clear_fault(wl_ctx_t *ctx, uint64_t now_ms);

const char *wl_state_name(wl_state_t state);
const char *wl_fault_name(wl_fault_t fault);

#ifdef __cplusplus
}
#endif
