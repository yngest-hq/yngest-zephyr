# led_twin

The board LED follows the device twin, the button sends a reading. The same tutorial board as the ESP-IDF `led_twin` example.

You (or your agent) set `led` to `on`, `off` or `blink` in the twin. The board picks it up on its next wake, applies it and reports `led` back, so the twin always shows what the board shows. Pressing the button wakes the loop at once, flashes the LED twice and sends a reading with `"reason":"button"`.

If yngest refuses the board (it was revoked or deleted), the LED flashes three times and the board sleeps offline until its next connection attempt is due (1 hour, doubling up to a day); the button still wakes it. A new claim code (`yngest cfg set claim_code ...`, then reboot) makes it enrol as a new device.

| Board | LED | Button |
|---|---|---|
| `nrf7002dk/nrf5340/cpuapp` | LED1 (`led0`) | Button 1 (`sw0`) |
| `esp32s3_devkitc/esp32s3/procpu` | wire a plain LED: GPIO2, 330 ohm resistor, LED, GND (the board has only an RGB LED) | BOOT (`sw0`) |
| `esp32_devkitc/esp32/procpu` | the blue LED on GPIO2 of most DevKit boards; without one wire an LED: GPIO2, 330 ohm resistor, LED, GND | BOOT (`sw0`) |
| `native_sim` | emulated GPIO, watch the log | none, the timer wakes it |

```bash
west build --sysbuild -b nrf7002dk/nrf5340/cpuapp yngest-zephyr/samples/led_twin
west flash
```

Provision the board (see "Provisioning" in the module README), reset it, then ask your agent: *"Turn the LED of desk-led on."*

| Desired | The board |
|---|---|
| `{"led":"on"}` | LED on |
| `{"led":"blink"}` | Blinks, also between wakes |
| `{"led":"off"}` | LED off |
| `{"wake_interval_s":10}` | Wakes every 10 s (10 to 86400) |

A reset clears the LED state. On the next wake the board reports `led: "off"`, finds `desired.led` still `"on"` and switches the LED back on: the twin, not the board, holds what you asked for.

Each reading: `{"wake":N,"reason":"power_on|timer|button","presses":N,"led":"on","rssi":-57,"uptime_ms":N}` (`rssi` on Wi-Fi boards).
