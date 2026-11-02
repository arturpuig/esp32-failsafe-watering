#!/usr/bin/env python3
"""Checks that the host tests notice when a safety rule is removed.

Each mutation weakens one rule in watering_logic.c. The tests are rebuilt
against the mutated copy and must fail. It takes a few minutes. Run from
the repository root:

    python3 host_test/mutation_check.py

SPDX-License-Identifier: MIT
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOGIC = os.path.join(ROOT, "components", "watering_logic", "watering_logic.c")
TESTS = os.path.join(ROOT, "host_test", "test_watering_logic.c")
INCLUDE = os.path.join(ROOT, "components", "watering_logic", "include")

# (rule, [(original, replacement), ...])
MUTATIONS = [
    ("pulse ends after pulse_ms",
     [("now_ms - ctx->state_since_ms >= ctx->cfg.pulse_ms",
       "now_ms - ctx->state_since_ms >= 10 * ctx->cfg.pulse_ms")]),
    ("soak period between pulses",
     [("if (now_ms - ctx->state_since_ms < ctx->cfg.soak_ms) {", "if (0) {")]),
    ("doubtful reading ends the pulse",
     [("if (!reading.valid ||\n            now_ms", "if (\n            now_ms")]),
    ("on-time budget",
     [("if (ctx->window_on_ms + ctx->cfg.pulse_ms > ctx->cfg.budget_ms) {", "if (0) {")]),
    ("no-response fault",
     [("return fail(ctx, WL_FAULT_NO_RESPONSE, now_ms);", "return idle(ctx, now_ms, reading);")]),
    ("hold-off after boot",
     [("        enter(ctx, WL_SOAKING, now_ms);\n    }\n}", "        enter(ctx, WL_IDLE, now_ms);\n    }\n}")]),
    ("hysteresis between dry and wet",
     [("reading.moisture_pct < ctx->cfg.dry_pct", "reading.moisture_pct < ctx->cfg.wet_pct")]),
    ("fault stays latched",
     [("    if (ctx->state == WL_FAULT) {\n        return false;\n    }\n", ""),
      ("    case WL_FAULT:\n        break;", "    case WL_FAULT:\n        return idle(ctx, now_ms, reading);")]),
    ("grace period for short glitches",
     [("if (now_ms - ctx->invalid_since_ms >= ctx->cfg.sensor_grace_ms) {", "if (1) {")]),
    ("no cycle starts on an invalid reading",
     [("if (reading.valid && reading.moisture_pct < ctx->cfg.dry_pct) {",
       "if (reading.moisture_pct < ctx->cfg.dry_pct) {")]),
    ("no pulse after a soak on an invalid reading",
     [("        if (!reading.valid) {\n            return false;\n        }\n        /* Cycle complete. */",
       "        /* Cycle complete. */")]),
    ("on-time restored after a reboot",
     [("    ctx->window_on_ms = saved.on_ms;\n", "")]),
    ("running pulse counted in the saved on-time",
     [("ctx->state == WL_WATERING ? ctx->cfg.pulse_ms : 0", "0")]),
]


def tests_fail(source: str, workdir: str) -> bool:
    mutated = os.path.join(workdir, "watering_logic.c")
    binary = os.path.join(workdir, "test")
    with open(mutated, "w") as f:
        f.write(source)
    cc = os.environ.get("CC", "cc")
    subprocess.run([cc, "-std=c11", "-O1", "-w", f"-I{INCLUDE}", mutated, TESTS, "-lm", "-o", binary],
                   check=True)
    return subprocess.run([binary], stdout=subprocess.DEVNULL).returncode != 0


def main() -> int:
    with open(LOGIC) as f:
        original = f.read()
    missed = 0
    with tempfile.TemporaryDirectory() as workdir:
        if tests_fail(original, workdir):
            print("the unmodified logic already fails the tests")
            return 1
        for rule, edits in MUTATIONS:
            source = original
            for old, new in edits:
                if old not in source:
                    print(f"stale mutation, code not found: {rule}")
                    return 1
                source = source.replace(old, new, 1)
            caught = tests_fail(source, workdir)
            missed += not caught
            print(f"{'caught' if caught else 'MISSED'}  {rule}")
    print("all mutations caught" if not missed else f"{missed} mutation(s) not caught")
    return 1 if missed else 0


if __name__ == "__main__":
    sys.exit(main())
