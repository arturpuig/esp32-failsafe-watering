/*
 * SPDX-License-Identifier: MIT
 */
#include "watering_logic.h"

#include <string.h>

static void enter(wl_ctx_t *ctx, wl_state_t state, uint64_t now_ms)
{
    ctx->state = state;
    ctx->state_since_ms = now_ms;
}

static bool fail(wl_ctx_t *ctx, wl_fault_t fault, uint64_t now_ms)
{
    ctx->fault = fault;
    enter(ctx, WL_FAULT, now_ms);
    return false;
}

/* Starts a pulse only if the whole pulse still fits in the on-time budget. */
static bool start_pulse(wl_ctx_t *ctx, uint64_t now_ms)
{
    if (ctx->window_on_ms + ctx->cfg.pulse_ms > ctx->cfg.budget_ms) {
        return fail(ctx, WL_FAULT_BUDGET, now_ms);
    }
    ctx->pulses_in_cycle++;
    enter(ctx, WL_WATERING, now_ms);
    return true;
}

static void end_pulse(wl_ctx_t *ctx, uint64_t now_ms)
{
    uint64_t on_ms = now_ms - ctx->state_since_ms;
    /* The firmware's hard-stop timer cuts the pump at pulse_ms even if a tick is late. */
    ctx->window_on_ms += on_ms < ctx->cfg.pulse_ms ? (uint32_t)on_ms : ctx->cfg.pulse_ms;
    enter(ctx, WL_SOAKING, now_ms);
}

/* Idle: start a cycle once the soil is drier than the dry threshold. */
static bool idle(wl_ctx_t *ctx, uint64_t now_ms, wl_reading_t reading)
{
    if (ctx->state != WL_IDLE) {
        ctx->pulses_in_cycle = 0;
        enter(ctx, WL_IDLE, now_ms);
    }
    if (reading.valid && reading.moisture_pct < ctx->cfg.dry_pct) {
        ctx->pulses_in_cycle = 0;
        ctx->cycle_start_pct = reading.moisture_pct;
        return start_pulse(ctx, now_ms);
    }
    return false;
}

bool wl_config_is_valid(const wl_config_t *cfg)
{
    return cfg->dry_pct >= 0.0f && cfg->wet_pct <= 100.0f && cfg->dry_pct < cfg->wet_pct &&
           cfg->pulse_ms > 0 && cfg->max_pulses_per_cycle > 0 && cfg->min_rise_pct >= 0.0f &&
           cfg->budget_ms >= cfg->pulse_ms && cfg->budget_window_ms > cfg->budget_ms &&
           cfg->sensor_grace_ms > 0;
}

void wl_init(wl_ctx_t *ctx, const wl_config_t *cfg, uint64_t now_ms, wl_saved_t saved)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->cfg = *cfg;
    ctx->window_start_ms = now_ms;
    ctx->window_on_ms = saved.on_ms;
    if (saved.fault != WL_FAULT_NONE) {
        fail(ctx, saved.fault, now_ms);
    } else {
        enter(ctx, WL_SOAKING, now_ms);
    }
}

wl_saved_t wl_saved(const wl_ctx_t *ctx)
{
    uint32_t running = ctx->state == WL_WATERING ? ctx->cfg.pulse_ms : 0;
    return (wl_saved_t){.fault = ctx->fault, .on_ms = ctx->window_on_ms + running};
}

void wl_clear_fault(wl_ctx_t *ctx, uint64_t now_ms)
{
    ctx->fault = WL_FAULT_NONE;
    ctx->invalid_run = false;
    ctx->pulses_in_cycle = 0;
    ctx->window_start_ms = now_ms;
    ctx->window_on_ms = 0;
    enter(ctx, WL_SOAKING, now_ms);
}

bool wl_tick(wl_ctx_t *ctx, uint64_t now_ms, wl_reading_t reading)
{
    if (ctx->state == WL_FAULT) {
        return false;
    }

    if (now_ms - ctx->window_start_ms >= ctx->cfg.budget_window_ms) {
        ctx->window_start_ms = now_ms;
        ctx->window_on_ms = 0;
    }

    if (!reading.valid) {
        if (!ctx->invalid_run) {
            ctx->invalid_run = true;
            ctx->invalid_since_ms = now_ms;
        }
        if (now_ms - ctx->invalid_since_ms >= ctx->cfg.sensor_grace_ms) {
            return fail(ctx, WL_FAULT_SENSOR, now_ms);
        }
    } else {
        ctx->invalid_run = false;
    }

    switch (ctx->state) {
    case WL_IDLE:
        return idle(ctx, now_ms, reading);

    case WL_WATERING:
        /* Any doubtful reading ends the pulse at once. */
        if (!reading.valid ||
            now_ms - ctx->state_since_ms >= ctx->cfg.pulse_ms) {
            end_pulse(ctx, now_ms);
            return false;
        }
        return true;

    case WL_SOAKING:
        if (now_ms - ctx->state_since_ms < ctx->cfg.soak_ms) {
            return false;
        }
        /* Hold-off after boot or a cleared fault. */
        if (ctx->pulses_in_cycle == 0) {
            return idle(ctx, now_ms, reading);
        }
        /* Wait for a valid reading; the grace period limits the wait. */
        if (!reading.valid) {
            return false;
        }
        /* Cycle complete. */
        if (reading.moisture_pct >= ctx->cfg.wet_pct) {
            return idle(ctx, now_ms, reading);
        }
        if (ctx->pulses_in_cycle >= ctx->cfg.max_pulses_per_cycle) {
            float rise = reading.moisture_pct - ctx->cycle_start_pct;
            if (rise < ctx->cfg.min_rise_pct) {
                /* Empty reservoir, kinked hose or sensor out of the soil. */
                return fail(ctx, WL_FAULT_NO_RESPONSE, now_ms);
            }
            /* The soil responds: a new cycle may start. */
            return idle(ctx, now_ms, reading);
        }
        return start_pulse(ctx, now_ms);

    case WL_FAULT:
        break;
    }
    return false;
}

const char *wl_state_name(wl_state_t state)
{
    switch (state) {
    case WL_IDLE: return "idle";
    case WL_WATERING: return "watering";
    case WL_SOAKING: return "soaking";
    case WL_FAULT: return "fault";
    }
    return "unknown";
}

const char *wl_fault_name(wl_fault_t fault)
{
    switch (fault) {
    case WL_FAULT_NONE: return "none";
    case WL_FAULT_SENSOR: return "sensor";
    case WL_FAULT_NO_RESPONSE: return "no_response";
    case WL_FAULT_BUDGET: return "budget";
    }
    return "unknown";
}
