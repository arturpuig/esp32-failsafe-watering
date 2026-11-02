/*
 * Host tests for the watering logic: a simple simulated pot, injected faults
 * and randomized runs that check the safety invariants.
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "watering_logic.h"

#define MINUTE (60u * 1000u)
#define HOUR (60u * MINUTE)
#define TICK_MS 500u

static int failures;
#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);       \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

static const wl_config_t CFG = {
    .dry_pct = 35.0f,
    .wet_pct = 45.0f,
    .pulse_ms = 5000,
    .soak_ms = 10 * MINUTE,
    .max_pulses_per_cycle = 4,
    .min_rise_pct = 3.0f,
    .budget_ms = 60 * 1000,
    .budget_window_ms = 24 * HOUR,
    .sensor_grace_ms = 10 * 1000,
};

static const wl_saved_t FRESH = {.fault = WL_FAULT_NONE, .on_ms = 0};

/* A pot: pumped water reaches the sensor gradually; the soil dries slowly. */
typedef struct {
    double moisture;     /* what the sensor would read, in percent      */
    double pending;      /* water on its way to the sensor, in percent   */
    double gain_per_s;   /* moisture added per second of pumping         */
    double spread_per_s; /* fraction of pending water arriving per second */
    double dry_per_h;    /* evaporation and uptake, percent per hour     */
    double drain_per_h;  /* extra loss, e.g. a leaking pot               */
    double noise;        /* peak sensor noise, in percent                */
    bool reservoir_empty;
    bool sensor_unplugged;
    bool sensor_in_air;
} pot_t;

typedef struct {
    uint64_t now;
    uint64_t on_ms;          /* total physical pump on-time               */
    uint64_t run_ms;         /* current uninterrupted pump run            */
    uint64_t longest_run_ms;
    uint64_t on_until_ms;    /* when the pump last stopped                */
    uint64_t shortest_gap_ms;
    uint64_t first_on_ms;
    uint32_t pulses;
    bool on_in_fault;
    bool overlong_pulse;     /* the logic itself kept a pulse past pulse_ms */
    bool pulse_on_invalid;   /* a pulse started on an invalid reading       */
    uint64_t window_start;   /* budget window of the pulse that is running */
    uint64_t window_on_ms;
    uint64_t worst_window_on_ms;
} sim_t;

static double frand(void) { return (double)rand() / RAND_MAX; }

static wl_reading_t sense(const pot_t *pot)
{
    if (pot->sensor_unplugged) {
        /* Worst case: the value reads bone dry. The firmware uses NAN here. */
        return (wl_reading_t){.valid = false, .moisture_pct = 0.0f};
    }
    if (pot->sensor_in_air) {
        return (wl_reading_t){.valid = true, .moisture_pct = 0.0f};
    }
    double value = pot->moisture + (frand() * 2.0 - 1.0) * pot->noise;
    return (wl_reading_t){.valid = true, .moisture_pct = (float)fmin(100.0, fmax(0.0, value))};
}

static void pot_step(pot_t *pot, uint64_t pump_ms, uint64_t dt_ms)
{
    if (!pot->reservoir_empty) {
        pot->pending += pot->gain_per_s * (double)pump_ms / 1000.0;
    }
    double arrived = pot->pending * fmin(1.0, pot->spread_per_s * (double)dt_ms / 1000.0);
    pot->pending -= arrived;
    pot->moisture += arrived - (pot->dry_per_h + pot->drain_per_h) * (double)dt_ms / HOUR;
    pot->moisture = fmin(100.0, fmax(0.0, pot->moisture));
}

static void sim_start(sim_t *sim, wl_ctx_t *ctx, wl_saved_t saved)
{
    *sim = (sim_t){.shortest_gap_ms = UINT64_MAX, .first_on_ms = UINT64_MAX};
    wl_init(ctx, &CFG, 0, saved);
}

/* One tick: read, decide, then let the pot and the pump run for TICK_MS. */
static void sim_tick(sim_t *sim, wl_ctx_t *ctx, pot_t *pot)
{
    wl_state_t before = ctx->state;
    wl_reading_t reading = sense(pot);
    bool on = wl_tick(ctx, sim->now, reading);
    if (ctx->state == WL_WATERING && before != WL_WATERING && !reading.valid) {
        sim->pulse_on_invalid = true;
    }
    if (ctx->state == WL_WATERING && sim->now - ctx->state_since_ms >= ctx->cfg.pulse_ms) {
        sim->overlong_pulse = true; /* the hard stop below would hide this */
    }
    uint64_t pump_ms = 0;
    if (on) {
        /* Mirrors the firmware's hard-stop timer, armed at the start of each pulse. */
        uint64_t stop = ctx->state_since_ms + ctx->cfg.pulse_ms;
        pump_ms = stop > sim->now ? (stop - sim->now < TICK_MS ? stop - sim->now : TICK_MS) : 0;
    }
    if (pump_ms && ctx->state == WL_FAULT) {
        sim->on_in_fault = true;
    }
    bool continuing = pump_ms && sim->run_ms && sim->on_until_ms == sim->now;
    if (pump_ms && !continuing) {
        sim->pulses++;
        if (sim->first_on_ms == UINT64_MAX) {
            sim->first_on_ms = sim->now;
        } else if (sim->now - sim->on_until_ms < sim->shortest_gap_ms) {
            sim->shortest_gap_ms = sim->now - sim->on_until_ms;
        }
        if (ctx->window_start_ms != sim->window_start) {
            sim->window_start = ctx->window_start_ms;
            sim->window_on_ms = 0;
        }
        sim->run_ms = 0;
    }
    if (pump_ms) {
        sim->on_ms += pump_ms;
        sim->run_ms += pump_ms;
        sim->window_on_ms += pump_ms;
        sim->on_until_ms = sim->now + pump_ms;
        if (sim->run_ms > sim->longest_run_ms) sim->longest_run_ms = sim->run_ms;
        if (sim->window_on_ms > sim->worst_window_on_ms) sim->worst_window_on_ms = sim->window_on_ms;
    } else {
        sim->run_ms = 0;
    }
    pot_step(pot, pump_ms, TICK_MS);
    sim->now += TICK_MS;
}

static void sim_run(sim_t *sim, wl_ctx_t *ctx, pot_t *pot, uint64_t duration_ms)
{
    for (uint64_t end = sim->now + duration_ms; sim->now < end;) {
        sim_tick(sim, ctx, pot);
    }
}

static pot_t healthy_pot(double moisture)
{
    return (pot_t){.moisture = moisture, .gain_per_s = 1.0, .spread_per_s = 0.01, .dry_per_h = 0.5, .noise = 0.5};
}

static void check_invariants(const sim_t *sim, const char *name)
{
    CHECK(sim->longest_run_ms <= CFG.pulse_ms, "%s: pump ran %llu ms in one go", name, (unsigned long long)sim->longest_run_ms);
    CHECK(sim->worst_window_on_ms <= CFG.budget_ms, "%s: %llu ms in one budget window", name, (unsigned long long)sim->worst_window_on_ms);
    CHECK(sim->first_on_ms == UINT64_MAX || sim->first_on_ms >= CFG.soak_ms, "%s: first pulse at %llu ms", name, (unsigned long long)sim->first_on_ms);
    CHECK(sim->shortest_gap_ms == UINT64_MAX || sim->shortest_gap_ms >= CFG.soak_ms, "%s: pulses %llu ms apart", name, (unsigned long long)sim->shortest_gap_ms);
    CHECK(!sim->on_in_fault, "%s: pump on during a fault", name);
    CHECK(!sim->overlong_pulse, "%s: logic did not end a pulse on time", name);
    CHECK(!sim->pulse_on_invalid, "%s: pulse started on an invalid reading", name);
}

/* Runs until one tick before the current soak period ends. */
static void run_to_soak_end(sim_t *sim, wl_ctx_t *ctx, pot_t *pot)
{
    while (sim->now + TICK_MS < ctx->state_since_ms + CFG.soak_ms) {
        sim_tick(sim, ctx, pot);
    }
}

static void test_waters_dry_pot_to_wet_threshold(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(30.0);
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, 3 * HOUR);
    CHECK(ctx.fault == WL_FAULT_NONE, "fault %s", wl_fault_name(ctx.fault));
    CHECK(pot.moisture >= CFG.wet_pct - 1.0, "moisture %.1f", pot.moisture);
    CHECK(sim.pulses >= 1 && sim.pulses <= CFG.max_pulses_per_cycle, "%u pulses", sim.pulses);
    check_invariants(&sim, "dry pot");
}

static void test_hysteresis_band_does_not_water(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(40.0);
    pot.dry_per_h = 0.0;
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, 12 * HOUR);
    CHECK(sim.pulses == 0, "%u pulses between the thresholds", sim.pulses);
}

static void test_waits_one_soak_after_boot(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(10.0);
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, CFG.soak_ms - TICK_MS);
    CHECK(sim.pulses == 0, "pulse before the boot hold-off ended");
    sim_run(&sim, &ctx, &pot, 2 * TICK_MS);
    CHECK(sim.pulses == 1, "%u pulses right after the hold-off", sim.pulses);
}

static void test_unplugged_sensor_stops_pulse_and_latches(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(20.0);
    sim_start(&sim, &ctx, FRESH);
    while (ctx.state != WL_WATERING && sim.now < HOUR) sim_tick(&sim, &ctx, &pot);
    CHECK(ctx.state == WL_WATERING, "never started watering");
    pot.sensor_unplugged = true;
    sim_tick(&sim, &ctx, &pot);
    CHECK(ctx.state != WL_WATERING, "still watering with an unplugged sensor");
    sim_run(&sim, &ctx, &pot, CFG.sensor_grace_ms + TICK_MS);
    CHECK(ctx.state == WL_FAULT && ctx.fault == WL_FAULT_SENSOR, "state %s, fault %s", wl_state_name(ctx.state), wl_fault_name(ctx.fault));
    pot.sensor_unplugged = false;
    uint32_t before = sim.pulses;
    sim_run(&sim, &ctx, &pot, 2 * HOUR);
    CHECK(ctx.state == WL_FAULT && sim.pulses == before, "fault did not stay latched");
    check_invariants(&sim, "unplugged");
}

static void test_no_pulse_on_invalid_reading(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(10.0);
    sim_start(&sim, &ctx, FRESH);
    /* Unplugged as the boot hold-off ends, with dry soil. */
    run_to_soak_end(&sim, &ctx, &pot);
    pot.sensor_unplugged = true;
    sim_run(&sim, &ctx, &pot, CFG.sensor_grace_ms - 2 * TICK_MS);
    CHECK(sim.pulses == 0, "pulse on an invalid reading after the hold-off");
    pot.sensor_unplugged = false;
    /* Unplugged as the soak after the first pulse ends. */
    while (ctx.state != WL_SOAKING && sim.now < HOUR) sim_tick(&sim, &ctx, &pot);
    CHECK(sim.pulses == 1, "%u pulses before the second soak", sim.pulses);
    run_to_soak_end(&sim, &ctx, &pot);
    pot.sensor_unplugged = true;
    sim_run(&sim, &ctx, &pot, CFG.sensor_grace_ms - 2 * TICK_MS);
    CHECK(sim.pulses == 1, "pulse on an invalid reading after a soak");
    pot.sensor_unplugged = false;
    sim_run(&sim, &ctx, &pot, HOUR);
    CHECK(ctx.fault == WL_FAULT_NONE && sim.pulses > 1, "did not resume after the glitch");
    check_invariants(&sim, "invalid reading");
}

static void test_short_glitch_is_tolerated(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(40.0);
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, MINUTE);
    pot.sensor_unplugged = true;
    sim_run(&sim, &ctx, &pot, CFG.sensor_grace_ms - 2 * TICK_MS);
    pot.sensor_unplugged = false;
    sim_run(&sim, &ctx, &pot, MINUTE);
    CHECK(ctx.fault == WL_FAULT_NONE, "a %u ms glitch caused a fault", CFG.sensor_grace_ms - 2 * TICK_MS);
}

static void test_empty_reservoir_faults_after_one_cycle(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(25.0);
    pot.reservoir_empty = true;
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, 6 * HOUR);
    CHECK(ctx.fault == WL_FAULT_NO_RESPONSE, "fault %s", wl_fault_name(ctx.fault));
    CHECK(sim.pulses == CFG.max_pulses_per_cycle, "%u pulses into an empty reservoir", sim.pulses);
    check_invariants(&sim, "empty reservoir");
}

static void test_sensor_out_of_soil_faults(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(50.0);
    pot.sensor_in_air = true; /* reads bone dry, but watering never changes it */
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, 6 * HOUR);
    CHECK(ctx.fault == WL_FAULT_NO_RESPONSE, "fault %s", wl_fault_name(ctx.fault));
    CHECK(sim.pulses == CFG.max_pulses_per_cycle, "%u pulses", sim.pulses);
}

static void test_leaking_pot_hits_budget(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(30.0);
    pot.drain_per_h = 20.0; /* the soil responds, then the water drains away */
    sim_start(&sim, &ctx, FRESH);
    sim_run(&sim, &ctx, &pot, 24 * HOUR);
    CHECK(ctx.fault == WL_FAULT_BUDGET, "fault %s", wl_fault_name(ctx.fault));
    CHECK(sim.on_ms <= CFG.budget_ms, "pump ran %llu ms", (unsigned long long)sim.on_ms);
    check_invariants(&sim, "leaking pot");
}

static void test_budget_survives_reboot_loop(void)
{
    /*
     * A sensor out of the soil and a reset late in every pulse: no cycle gets
     * far enough for the no-response check, so only the saved on-time stops it.
     */
    pot_t pot = healthy_pot(50.0);
    pot.sensor_in_air = true;
    wl_saved_t saved = FRESH;
    uint64_t pumped_ms = 0;
    int boots = 0;
    while (saved.fault == WL_FAULT_NONE && boots < 100) {
        wl_ctx_t ctx; sim_t sim;
        sim_start(&sim, &ctx, saved);
        boots++;
        while (ctx.state != WL_FAULT && sim.now < 2 * HOUR &&
               !(ctx.state == WL_WATERING && sim.now - ctx.state_since_ms >= CFG.pulse_ms - TICK_MS)) {
            sim_tick(&sim, &ctx, &pot);
            saved = wl_saved(&ctx); /* the firmware stores this after every tick */
        }
        pumped_ms += sim.on_ms;
        check_invariants(&sim, "reboot loop");
    }
    CHECK(saved.fault == WL_FAULT_BUDGET, "fault %s after %d boots", wl_fault_name(saved.fault), boots);
    CHECK(pumped_ms <= CFG.budget_ms, "pump ran %llu ms over %d boots", (unsigned long long)pumped_ms, boots);
}

static void test_restored_fault_survives_boot_until_cleared(void)
{
    wl_ctx_t ctx; sim_t sim; pot_t pot = healthy_pot(10.0);
    sim_start(&sim, &ctx, (wl_saved_t){.fault = WL_FAULT_NO_RESPONSE});
    sim_run(&sim, &ctx, &pot, 2 * HOUR);
    CHECK(sim.pulses == 0, "%u pulses with a restored fault", sim.pulses);
    wl_clear_fault(&ctx, sim.now);
    uint64_t cleared = sim.now;
    sim_run(&sim, &ctx, &pot, CFG.soak_ms - TICK_MS);
    CHECK(sim.pulses == 0, "pulse before the hold-off after clearing");
    sim_run(&sim, &ctx, &pot, HOUR);
    CHECK(sim.pulses >= 1 && sim.first_on_ms >= cleared + CFG.soak_ms, "did not resume after clearing");
}

static void test_randomized_runs_keep_invariants(void)
{
    char name[48];
    for (unsigned seed = 1; seed <= 300; seed++) {
        srand(seed);
        wl_ctx_t ctx; sim_t sim;
        pot_t pot = {
            .moisture = frand() * 60.0,
            .gain_per_s = 0.1 + frand() * 2.0,
            .spread_per_s = 0.001 + frand() * 0.05,
            .dry_per_h = frand() * 3.0,
            .drain_per_h = frand() < 0.2 ? frand() * 40.0 : 0.0,
            .noise = frand() * 3.0,
        };
        sim_start(&sim, &ctx, FRESH);
        for (int hour = 0; hour < 72; hour++) {
            if (ctx.state == WL_FAULT && frand() < 0.3) {
                /* Someone checks the setup, usually fixes it, and clears the fault. */
                if (frand() < 0.7) {
                    pot.reservoir_empty = false;
                    pot.sensor_in_air = false;
                }
                wl_clear_fault(&ctx, sim.now);
            }
            pot.reservoir_empty = pot.reservoir_empty || frand() < 0.01;
            pot.sensor_in_air = pot.sensor_in_air || frand() < 0.005;
            uint64_t left = HOUR;
            if (frand() < 0.1) {
                /* A loose wire for 1 s to 30 s, sometimes past the grace period. */
                uint64_t at = (uint64_t)(frand() * 30 * MINUTE);
                uint64_t length = 1000 + (uint64_t)(frand() * 29000);
                sim_run(&sim, &ctx, &pot, at);
                pot.sensor_unplugged = true;
                sim_run(&sim, &ctx, &pot, length);
                pot.sensor_unplugged = false;
                left -= at + length;
            }
            sim_run(&sim, &ctx, &pot, left);
        }
        snprintf(name, sizeof(name), "seed %u", seed);
        check_invariants(&sim, name);
    }
}

int main(void)
{
    CHECK(wl_config_is_valid(&CFG), "test configuration rejected");
    wl_config_t bad = CFG;
    bad.wet_pct = bad.dry_pct;
    CHECK(!wl_config_is_valid(&bad), "accepted wet == dry");

    struct { const char *name; void (*fn)(void); } tests[] = {
        {"waters a dry pot up to the wet threshold", test_waters_dry_pot_to_wet_threshold},
        {"does not water inside the hysteresis band", test_hysteresis_band_does_not_water},
        {"waits one soak period after boot", test_waits_one_soak_after_boot},
        {"unplugged sensor stops the pulse and latches a fault", test_unplugged_sensor_stops_pulse_and_latches},
        {"never starts a pulse on an invalid reading", test_no_pulse_on_invalid_reading},
        {"tolerates a short sensor glitch", test_short_glitch_is_tolerated},
        {"empty reservoir faults after one cycle", test_empty_reservoir_faults_after_one_cycle},
        {"sensor out of the soil faults", test_sensor_out_of_soil_faults},
        {"leaking pot stops at the on-time budget", test_leaking_pot_hits_budget},
        {"on-time budget holds through a reboot loop", test_budget_survives_reboot_loop},
        {"restored fault survives a reboot until cleared", test_restored_fault_survives_boot_until_cleared},
        {"randomized runs keep the safety invariants", test_randomized_runs_keep_invariants},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = failures;
        tests[i].fn();
        printf("%s %s\n", failures == before ? "ok  " : "FAIL", tests[i].name);
    }
    printf("%s\n", failures ? "FAILED" : "all tests passed");
    return failures ? 1 : 0;
}
