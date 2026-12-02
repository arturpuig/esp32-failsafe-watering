# Fail-safe watering controller for ESP32-C3 and ESP32-C6

An ESP-IDF project that waters a pot from one capacitive soil moisture sensor and one low-voltage pump or solenoid valve. It waters in short pulses with a soak period after each one, backs every pulse with a one-shot timer and the task watchdog, and latches a fault when the sensor fails, the soil stops responding or the pump uses up its 24-hour on-time budget.

The control logic in `components/watering_logic` is plain C with no ESP-IDF dependencies, so it is tested on a PC against a simulated pot with injected faults.

The design is explained step by step in the Espressif Developer Portal article [Designing a fail-safe watering controller with ESP-IDF](https://developer.espressif.com/blog/2026/12/fail-safe-watering-controller-esp-idf/).

## Status

- Builds with ESP-IDF v6.1 for `esp32c3` and `esp32c6`, with and without the network options.
- The watering logic has host tests, including randomized runs that check the safety rules.
- It has not been run on hardware yet. The calibration defaults are placeholders. Work through the bring-up checklist below, with the pump outlet in a bucket, before connecting a plant.

This is a hobby or small-scale controller for low-voltage parts. It is not a certified irrigation product.

## Hardware

| Signal | GPIO | Notes |
| --- | --- | --- |
| Soil sensor output | 3 | ADC1 channel 3 on both chips |
| Pump MOSFET gate | 10 | Through 100 Ω, with a 100 kΩ gate-to-source pull-down |
| Fault clear button | 9 | The BOOT button on the DevKits |

- Use an N-channel MOSFET with R<sub>DS(on)</sub> specified at a gate voltage of 2.5 V (for example AO3400A or IRLML6344, both SOT-23), on the low side of the pump.
- Fit a flyback diode (1N5819) across the pump, cathode to the positive supply.
- Give the pump its own supply and a fuse, and join its ground to the board GND at one point.
- Power the sensor from 3.3 V. Prefer sensor boards with a TLC555 timer.
- Keep the gate on a pin without a pull-up at reset. Do not call `gpio_reset_pin()` or `gpio_hold_en()` on it. The ESP32-C6FH4 and ESP32-C6FH8 (in-package flash) do not bring out GPIO10.

## Build and flash

```sh
idf.py set-target esp32c3   # or esp32c6
idf.py menuconfig           # Watering controller → pins, calibration, limits, network
idf.py build flash monitor
```

ESP-MQTT is declared in `main/idf_component.yml` and downloaded on the first build. `sdkconfig.defaults` enables a panic (and reset) on a task watchdog timeout, optimizes for size and selects the 1.5 MB single-app partition table. A panic reboot resets only the CPU, so `pump.c` switches the pump off in the task watchdog's interrupt hook first.

## Configuration

All settings are under *Watering controller* in menuconfig.

| Setting | Default |
| --- | --- |
| Start watering below / stop at | 35 % / 45 % |
| Pump on-time per pulse | 5 s |
| Soak time after each pulse and after boot | 10 min |
| Pulses per cycle before the rise check | 4 |
| Moisture rise expected from a full cycle | 3 % |
| Maximum pump on-time per 24 h window | 120 s |
| Invalid readings tolerated for | 10 s |
| Sensor dry / wet calibration | 2300 mV / 1500 mV (placeholders) |
| Plausible sensor window | 1000 to 3100 mV (2450 mV upper limit on the ESP32-C3) |
| Largest spread within one burst | 150 mV |

### Calibration

The firmware logs a JSON line every minute and on each state change, including the median sensor voltage (`mv`) and the spread of the burst (`spread_mv`). Let a pot of your mix dry out to the driest state you would accept and note the median: this is the dry point (0 %). Water the same pot until water runs out of the bottom, wait ten minutes and note the median again: this is the wet point (100 %). Enter both values, set the plausible window a few hundred millivolts outside them, and set the maximum spread to about twice the largest spread you see. Run `idf.py erase-flash` before flashing the calibrated build: the calibration run may have latched a fault or used on-time, and both are kept in NVS by a normal flash.

Switch off the pump supply while calibrating. On the ESP32-C3, the calibrated ADC range at 12 dB ends at 2500 mV. Keep the upper limit of the window at or below 2450 mV and the dry calibration point below about 2.3 V there, or use the ESP32-C6 (range up to 3300 mV). ESP32-C6 chip revisions v0.0 and v0.1 lose the four lowest ADC bits (erratum ADC-1477).

## Faults

| Fault | Cause |
| --- | --- |
| `sensor` | Readings out of range or too noisy for longer than the grace period |
| `no_response` | A full cycle of pulses raised the moisture by less than the expected rise (empty reservoir, kinked hose, sensor out of the soil) |
| `budget` | The next pulse would exceed the pump on-time allowed in the 24 h window |

A fault switches the pump off, is stored in NVS and survives a reboot. Hold the BOOT button for three seconds to clear it. Clearing also resets the on-time and starts a new window.

The 24 h window starts at boot and restarts every 24 h of uptime. The on-time used is stored in NVS before each pulse starts, counting the whole pulse, so a controller that keeps resetting still reaches its budget. The firmware has no wall-clock time, so a controller restarted more than once a day (by a timer socket, for example) never gets a fresh window and eventually latches `budget`.

## MQTT

Set a Wi-Fi SSID and an MQTT broker URI in menuconfig to enable reporting. Topics, under the prefix `garden/watering` by default:

| Topic | Content |
| --- | --- |
| `status` | `online`, or `offline` through the Last Will message; retained |
| `fault` | Current fault name; retained and refreshed with every state message |
| `state` | JSON with state, fault, sensor values, pump time in the current window and last reset reason; `moisture` is `null` when the reading is invalid |

The control task never waits for the network. It hands each message to a queue without blocking, and a separate task passes it to `esp_mqtt_client_enqueue()`, which can wait for the client lock for up to the 10 s network timeout. Messages are dropped while disconnected.

## Host tests

```sh
make -C host_test
```

The tests need a C compiler with AddressSanitizer and UndefinedBehaviorSanitizer support (GCC or Clang).

## Bring-up checklist

Work with the pump outlet in a bucket. For steps 3 to 8, set *Start watering below* to 99 % and *Stop watering at* to 100 %, and shorten the soak time to 1 minute. The controller then pulses whenever the reading is valid and below 99 %; keep the sensor in soil that is not saturated. Expect `no_response` and `budget` faults along the way (the soil cannot respond to water that goes into the bucket); clear them with the BOOT button whenever the next step needs a pulse.

1. With the board unpowered and the pump supply on, the pump stays off. It also stays off while the board is flashed and boots.
2. Calibrate the sensor as described above, with the pump supply off, then run `idf.py erase-flash` before flashing the calibrated build.
3. Set the pulse length to 30 s. During a pulse, the MOSFET's drain-source voltage stays below about 0.1 V (parts in the table, pump up to 1 A) and the MOSFET stays cool.
4. Keeping the 30 s pulse, enable the options under *Watering controller → Bring-up tests* one at a time. With *Never call pump_stop()*, pulses still end after 30 s. With *Stall the control task*, the pump stops within 5 s and the chip restarts with reset reason `task_wdt`. Turn both off afterwards.
5. Measure the water delivered by one 30 s pulse and work out the pulse length the pot needs. Keep 30 s until step 9.
6. Disconnect the sensor's power wire during a pulse: the pump stops and a `sensor` fault follows after the grace period. Reconnect the power wire, clear the fault and repeat with the signal wire.
7. Let a full cycle run: with the outlet in the bucket, `no_response` latches after four pulses.
8. Power-cycle with the fault latched: the fault is still there. Clear it with the BOOT button.
9. Restore the thresholds and soak time, set the pulse length worked out in step 5, run `idf.py erase-flash` before flashing, and only then connect a plant.

## License

MIT, see [LICENSE](LICENSE).
