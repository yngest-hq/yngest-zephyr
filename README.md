# yngest for Zephyr

yngest gives you time to market and security for the IoT products you build with AI agents. Agents already build the app, the database and the website. Once a physical device is part of the product, they also need the parts that are easy to leave out and hard to add later: an identity for every device, certificates that renew, signed updates, and a connection that keeps working for years in the field.

yngest puts these parts into one service between your devices and your own database. Your agent sets it up through MCP, and the steps that change your devices wait for your passkey: firmware updates, new data routes, deletions and revokes every time, settings and new devices unless you trusted the agent for an hour in that project. Each device makes its own key on the chip and gets its own certificate. A device twin carries settings to a device that sleeps, a buffer takes the peaks before they reach your database, and signed firmware updates arrive over the air (in this Zephyr module from version 0.2.0). Your data lands in your own database; yngest holds it only briefly on the way.

This module is the device side of [yngest](https://yngest.com) for Zephyr: the secure link between your Zephyr device and the software your agent built.

It gives every device its own key, made on the chip with PSA Crypto and never readable, enrols it with a one-time claim code, keeps a device twin so your app can read and change settings while the device sleeps, keeps readings in flash until the server acknowledged them, renews its certificate with a new key, recovers after the certificate expired while the device was off, and reconnects with backoff and jitter. One module reaches every Zephyr board with a network: Nordic, STM32, NXP, Infineon, Silicon Labs and ESP32 under Zephyr. Signed firmware updates (MCUboot) follow in a later version.

Status: **alpha, for the bench.** The public API matches the yngest ESP-IDF component and may still change. Zephyr 4.5 or newer. Questions, trouble or want help setting up? Write to hello@yngest.com.

Version 0.1.0 is for building and testing your product, not yet for devices in the field:

- **No updates over the air yet.** Signed firmware updates with MCUboot follow in 0.2.0. Until then a new firmware goes over USB.
- **No wake guard yet.** The ESP-IDF component ends a wake that hangs and starts over; here it follows in 0.2.0, on Zephyr's task watchdog.
- **Key storage depends on the board.** On boards without TF-M, such as the ESP32 boards, Zephyr encrypts the stored key with a key made from the device id: that protects against a copied file, not against someone who reads the flash. For products use a board built with TF-M (for example the nRF5340 of the nRF7002 DK) or flash encryption.

| Sample | What it shows |
|---|---|
| [samples/wake_loop](samples/wake_loop) | The bare reference loop for a sleeping sensor |
| [samples/led_twin](samples/led_twin) | The board LED follows `led` in the twin (`on`, `off`, `blink`), the button sends a reading |

## Supported boards

| Board | Network | Built in CI | Tested on hardware |
|---|---|---|---|
| `native_sim` | the host network (native offloaded sockets) | yes, and run end to end against a yngest server | yes (it is the host) |
| `nrf7002dk/nrf5340/cpuapp` | nRF7002 Wi-Fi, build with `--sysbuild` (see below) | yes | not yet |
| `esp32s3_devkitc/esp32s3/procpu` | ESP32-S3 Wi-Fi | yes | not yet |
| `esp32_devkitc/esp32/procpu` | ESP32 Wi-Fi (classic ESP32, 4 MB flash, no PSRAM needed) | yes | yes, ESP32-DevKitC: enrolment, twin, readings, button, renewal, power cut, revoke |

Any other Zephyr board with a TCP/IP network, a flash storage partition and an entropy source should work: add `CONFIG_YNGEST=y` and the network of your board. Boards that are not in the table are untested.

## What the SDK does on every wake

1. Sets the clock with SNTP before the first TLS connection and refuses to connect with a clock in 1970.
2. On the first boot: makes an ECDSA P-256 key with PSA Crypto (persistent, sign only, not exportable), builds a certificate request and sends only that, with the one-time claim code, to `POST /device/v1/certificates`. Stores the certificate in Zephyr settings. The enrolment also registers the public part of the recovery key (below).
3. If the certificate expired while the device was off: recovers it (below) before connecting. Inside the renewal window, or when yngest asked for it: renews it (below).
4. Connects over MQTT with TLS and its client certificate. The TLS stack signs through the PSA key id, so the private key never leaves PSA. Trusts only the private yngest device roots (current and reserve), never a public CA. Exponential backoff with full jitter (base 1 s, cap 60 s, until the timeout you pass). If yngest refuses the certificate (MQTT CONNACK 4 or 5: the device was revoked or deleted), the wake stops at once with `-EACCES`. After a second refusal in a row the module tries the recovery key once; if yngest refuses that too (HTTP 401 or 403), the device enters the refused state, kept in settings: `yngest_refused()` is true, the queued readings are dropped, `yngest_send()` queues nothing, and the device tries to connect only after 1 hour, then 2, 4, up to once every 24 hours. Your app gets `YNGEST_EVENT_REFUSED` through `yngest_on_event()` and should sleep `yngest_refused_wait_s()` (both samples do; `led_twin` flashes three times). Any accepted connection ends the state; so does a new claim code (`yngest cfg set claim_code ...`, then reboot: the board enrols as a new device) or `yngest identity erase`. A recovery that gets no answer from yngest (no DNS, no network, a server error, a rate limit) is no refusal: the readings stay queued and the recovery is tried again after the next refusal.
5. Subscribes to its twin delta, asks for it, hands it to your callback, reports the applied version, firmware version, security posture and hardware (SoC, flash size, board).
6. Sends queued readings with `msg_id`, `ts` and `fw`, waits for every acknowledgement, keeps what was not acknowledged (at least 16 readings, across reboots).
7. Disconnects, then renews if yngest asked for it during this wake. Your app sleeps until the next wake.

Where the key lives: PSA persistent storage, which is TF-M on boards that build with it, and the Zephyr secure storage subsystem (encrypted entries in settings) otherwise. The twin reports this as `posture.key_backend` (`psa_tfm` or `psa_secure_storage`) and `posture.key_exportable: false`.

## Renewal and recovery

**Renewal.** A certificate is valid for a year. Its renewal window opens about 90 days after it was issued, and the device renews on the first wake inside the window: it makes a new key with PSA Crypto, sends a new certificate request to `POST /device/v1/certificates/renew` over TLS with its current certificate, and switches to the new key and certificate only once both are stored. A power cut during the switch never leaves a certificate without its key: the module keeps two key slots (`CONFIG_YNGEST_KEY_ID` and the next id) and finishes an interrupted switch at the next start. yngest can also ask for an early renewal with `renew_request` in the desired twin, for example when it moves an issuing CA: the device renews once per request id, after the MQTT session of that wake is closed, and reports the id as `renewed_for`, then yngest removes the request. A device never renews twice within 24 hours (the time is kept in settings), waits as long as yngest says when it answers `429`, and backs off with jitter after a failure. The current certificate stays in use until a renewal worked.

**Recovery.** On the first boot the module also makes a recovery key with PSA Crypto (`CONFIG_YNGEST_KEY_ID` + 2), kept for the device's life and never rotated; `yngest identity erase` keeps it too. Its public part goes with the enrolment, or with the next renewal on a device enrolled before it had one. A device that slept past its certificate's end date cannot connect or renew any more. On its next wake it syncs the clock, makes a new key and sends `POST /device/v1/certificates/recover` without a client certificate: its device id, the certificate request, the time, and a signature of all three with the recovery key. yngest answers with a new certificate. A recovery whose answer got lost (power cut, timeout) is simply tried again: yngest accepts that for 24 hours. After a refusal the device backs off with jitter (10 minutes up to a day), and waits as long as yngest says when it answers `429`. A device that was revoked, or lost its recovery key, needs a new claim code.

## Getting started with west

### A new workspace

```bash
pip install west
west init -m https://github.com/yngest-hq/yngest-zephyr --mr v0.1.0 yngest-workspace
cd yngest-workspace
west update
west packages pip --install
west sdk install                       # Zephyr SDK, once per machine
```

Run it inside a Python virtual environment, with Git, CMake and Ninja installed as in Zephyr's Getting Started Guide; use a released CMake, not a release candidate (`pip install cmake` gives one). On Windows `west sdk install` also needs 7-Zip on the `PATH`. The manifest fetches Zephyr 4.5 and only the modules the samples need. ESP32 boards need the Espressif blobs once: `west blobs fetch hal_espressif`. The nRF7002 DK needs the nRF70 firmware patch: `west blobs fetch nrf_wifi`.

### Your own workspace

Add the module to your `west.yml` and run `west update`:

```yaml
manifest:
  projects:
    - name: yngest-zephyr
      url: https://github.com/yngest-hq/yngest-zephyr
      revision: v0.1.0
      path: modules/lib/yngest
```

Then in your `prj.conf`: `CONFIG_YNGEST=y`, plus storage (`CONFIG_FLASH`, `CONFIG_FLASH_MAP`, `CONFIG_NVS`, `CONFIG_SETTINGS`, `CONFIG_SETTINGS_NVS`, `CONFIG_SECURE_STORAGE_ITS_STORE_IMPLEMENTATION_SETTINGS`) and your network. [samples/common/yngest.conf](samples/common/yngest.conf) is a complete starting point.

### Build and flash a sample

```bash
west build --sysbuild -b nrf7002dk/nrf5340/cpuapp yngest-zephyr/samples/led_twin
west flash
```

The nRF5340 application core has no random number generator of its own. As in upstream Zephyr, it gets its entropy from the Bluetooth controller on the network core, so `--sysbuild` also builds the `hci_ipc` controller image for the network core and `west flash` writes both. The module starts Bluetooth during boot for this (`CONFIG_YNGEST_BT_ENTROPY`). Device keys and TLS never run on a test random generator.

```bash
west build -b esp32s3_devkitc/esp32s3/procpu yngest-zephyr/samples/led_twin
west flash
```

```bash
west build -b esp32_devkitc/esp32/procpu yngest-zephyr/samples/led_twin
west flash                             # or: esptool --chip esp32 write_flash 0x1000 build/zephyr/zephyr.bin
```

The ESP32 image is one file at `0x1000`, below the storage partition (`0x3b0000`, 192 KB), so flashing a new build keeps the identity and the settings. A board that ran other firmware before needs `esptool --chip esp32 erase_flash` once.

The same build runs on every board of that kind: nothing about your Wi-Fi, your device or the server is compiled in. It comes from provisioning, next.

## Provisioning

A board needs five values. They live in Zephyr settings under `yngest_cfg/`, with the same names the ESP-IDF component uses:

| Key | Content |
|---|---|
| `mqtt_uri` | `mqtts://<server>:8883`, for example `mqtts://ingest.eu.yngest.com:8883` |
| `device_uri` | `https://<server>`, for example `https://device.eu.yngest.com` (port 8443 on your own server) |
| `claim_code` | one-time code from device create (`clm_...`), works once, within 7 days |
| `root_pem` | the yngest device roots: the current and the reserve root in one PEM bundle |
| `wifi_ssid`, `wifi_pass` | Wi-Fi boards only |

Ask your agent: *"Create a device "desk-led" in my yngest project and give me its claim code."* The answer carries the claim code and a `provisioning` block with `root_pem`, `mqtt_uri` and `device_uri`. They are public values, no secret. Only the Wi-Fi credentials come from you.

**Over the serial console.** The samples have the `yngest` shell commands. Open the console of the board (`west espressif monitor`, or any terminal at 115200 baud) and type:

```
yngest cfg set mqtt_uri mqtts://ingest.eu.yngest.com:8883
yngest cfg set device_uri https://device.eu.yngest.com
yngest cfg set claim_code clm_...
yngest cfg set wifi_ssid "My WiFi"
yngest cfg set wifi_pass "my wifi password"
yngest cfg clear root_pem
yngest cfg append root_pem "-----BEGIN CERTIFICATE-----"
yngest cfg append root_pem "MIIB..."
...
```

Then reset the board. The PEM goes in line by line, which is tedious by hand, so let the script do it. It reads the same `yngest_cfg.csv` as the ESP-IDF tutorial (with `root_pem,file,string,device-root.pem` pointing to the PEM file next to it):

```bash
pip install pyserial
python yngest-zephyr/scripts/provision.py --port /dev/ttyACM0 yngest_cfg.csv
```

On ESP32 DevKit boards add `--esp32`: opening the port then does not restart the board, and the script restarts it at the end, so it starts with the new values. The script never prints the Wi-Fi password or the claim code.

Keep `yngest_cfg.csv` out of version control: it holds your Wi-Fi password.

**Compiled in.** Every value has a Kconfig fallback, used only when settings have none: `CONFIG_YNGEST_MQTT_ENDPOINT`, `CONFIG_YNGEST_DEVICE_ENDPOINT`, `CONFIG_YNGEST_CLAIM_CODE`, `CONFIG_YNGEST_ROOT_PEM_FILE` (path to the PEM bundle), `CONFIG_SAMPLE_WIFI_SSID` and `CONFIG_SAMPLE_WIFI_PASSWORD`. Fine for a lab, but a build with a claim code in it works for exactly one board.

**Re-provisioning keeps the identity.** Key and certificate live apart (`yngest_id/` in settings and the PSA key), so new Wi-Fi or a new server never costs the enrolment. To start over: `yngest identity erase`, reset, and use a new claim code.

## native_sim against your own server

`native_sim` runs the sample as a Linux program that uses the host network, so it reaches a yngest server on the same machine. With a server listening on `localhost` (its log names the device root file):

```bash
west build -b native_sim yngest-zephyr/samples/wake_loop -- \
  -DCONFIG_YNGEST_MQTT_ENDPOINT=\"mqtts://localhost:8883\" \
  -DCONFIG_YNGEST_DEVICE_ENDPOINT=\"https://localhost:8443\" \
  -DCONFIG_YNGEST_CLAIM_CODE=\"clm_...\" \
  -DCONFIG_YNGEST_ROOT_PEM_FILE=\"/path/to/device-roots.pem\"
./build/zephyr/zephyr.exe
```

The simulated flash is the file `flash.bin` in the current directory: run the program again and it keeps its identity and its queued readings, like a board after a reset. Delete `flash.bin` to start over.

## API

The functions of [include/yngest.h](include/yngest.h) match the ESP-IDF component, so firmware moves between the two with few changes:

| Function | What it does |
|---|---|
| `yngest_init(&cfg)` | Loads identity, provisioning and the queue |
| `yngest_on_desired(cb, ctx)` | Registers the handler for desired twin changes |
| `yngest_wake(timeout_ms)` | Time, enrolment on the first boot, recovery or renewal when due, connect, twin sync |
| `yngest_send(json)` | Queues one reading, kept in flash until acknowledged |
| `yngest_report(json)` | Merges properties into the reported twin |
| `yngest_flush_and_disconnect(timeout_ms)` | Sends the queue, waits for acknowledgements, disconnects, renews if yngest asked for it |
| `yngest_cert_renewal_due()` | True inside the renewal window of the certificate |
| `yngest_queued()`, `yngest_device_id()` | Queue length, device id |
| `yngest_on_event(cb, ctx)` | Registers a handler for `YNGEST_EVENT_REFUSED` |
| `yngest_refused()`, `yngest_refused_wait_s()` | True while yngest refuses the device; seconds until it tries again |
| `yngest_provisioning_get(key, ...)` | Reads a provisioning value, for example the Wi-Fi credentials |

Differences to ESP-IDF: functions return `0` or a negative errno instead of `esp_err_t` (the header lists them). `yngest_provisioning_set()` writes a provisioning value. `yngest_json_get_string()`, `yngest_json_get_int()` and `yngest_json_get_bool()` read members of the desired delta, because Zephyr has no free-form JSON parser in its base. Call all functions from one thread.

Between wakes, the samples sleep with `k_sleep()`, so the SoC idles in its low-power state with RAM kept. Readings and the `msg_id` counter are in flash, so a reset or a power cut loses nothing that was queued. After a reboot `msg_id` skips ahead to a fresh block of 64, so an id is never used twice.

## Configuration

`menuconfig` (`west build -t menuconfig`), menu "yngest device SDK":

| Option | Default | |
|---|---|---|
| `CONFIG_YNGEST_QUEUE_DEPTH` | 16 | Readings kept until acknowledged |
| `CONFIG_YNGEST_QUEUE_PAYLOAD_MAX` | 192 | Largest reading in bytes |
| `CONFIG_YNGEST_DELTA_MAX` | 2048 | Largest twin delta |
| `CONFIG_YNGEST_WAKE_INTERVAL_S` | 300 | Expected wake interval, reported to the twin |
| `CONFIG_YNGEST_BOARD` | the board target | Board name in `reported.hardware.board` |
| `CONFIG_YNGEST_SNTP_SERVER` | `pool.ntp.org` | Turn `CONFIG_YNGEST_SNTP` off if your app sets the clock itself |
| `CONFIG_YNGEST_SNTP_INTERVAL_S` | 3600 | Seconds between clock syncs (300 to 86400) |
| `CONFIG_YNGEST_BACKOFF_BASE_MS`, `_CAP_MS` | 1000, 60000 | Reconnect backoff |
| `CONFIG_NET_SOCKETS_DNS_TIMEOUT` | 10000 with the module (Zephyr: 2000) | DNS wait in milliseconds. Zephyr asks again after 5 s. Slow networks often need more than 2 s for the first lookup of a name |
| `CONFIG_YNGEST_SEC_TAG_BASE` | 7960 | TLS credential tags the SDK uses (this one and the next) |
| `CONFIG_YNGEST_KEY_ID` | `0x30796700` | PSA key ids: this one and the next for the device key (renewal switches between them), the one after for the recovery key |

### RAM

The samples reserve a TLS heap of 32 KB (`CONFIG_MBEDTLS_HEAP_SIZE`); enrolment, the mutual TLS connection and a renewal peak at 16 KB, because only one connection is open at a time. The SDK itself takes up to 13 KB of the system heap while it enrols or renews, and 2 KB otherwise.

On the classic ESP32 the Wi-Fi driver, the TLS heap and the system heap share the first 192 KB of data RAM. The samples use 180 KB of it: 88 KB system heap (the Wi-Fi driver and the SDK allocate from it), 32 KB TLS heap, the rest is data and buffers. `boards/esp32_devkitc_procpu.conf` of the samples shows what was reduced for that. Measured on an ESP32-DevKitC with Wi-Fi, mutual TLS and a renewal: system heap peak 50,280 of 88,000 bytes, TLS heap peak 15,724 of 32,768, main stack 4,736 of 8,192, flat over 40 minutes.

To measure your own board, build a sample with the diagnostics and ask on the console with `kernel heap`, `mbedtls heap` and `kernel thread stacks`:

```bash
west build -b esp32_devkitc/esp32/procpu yngest-zephyr/samples/led_twin -- -DEXTRA_CONF_FILE=$PWD/yngest-zephyr/samples/common/diag.conf
```

## When it does not work

| Symptom | Fix |
|---|---|
| `no device root` at start | Provision `root_pem`, or set `CONFIG_YNGEST_ROOT_PEM_FILE` |
| `settings did not start` | The board has no `storage_partition`, or `CONFIG_SETTINGS_NVS` is off |
| `clock not set and SNTP ... did not answer` | The network blocks NTP (UDP 123): set another `CONFIG_YNGEST_SNTP_SERVER` |
| `enrolment refused (HTTP 409 ...)` or `410` | The claim code was used or is older than 7 days: ask for a new one, `yngest cfg set claim_code ...` |
| `renewal failed (...)` | The current certificate stays in use. The log names the next try; check the network and the device endpoint |
| `recovery refused (HTTP 401, recovery_refused)` | The device was revoked or deleted, or its clock is off by more than 10 minutes. A revoked device needs a new claim code: `yngest identity erase` and `yngest cfg set claim_code ...` |
| `yngest refuses dev_... (revoked or deleted)` | The device was revoked or deleted. It tries once an hour, up to once a day. To use the board again: create a new device, `yngest cfg set claim_code ...` and reboot |
| `no usable recovery key on this device` | The recovery key is gone (PSA storage erased): enrol again with a new claim code |
| `cannot reach ...:8443` with your own server | Server name or IP, firewall (TCP 8443 and 8883), and the device root of that server |
| `msg_id` jumps after a reset | By design, see above. No reading is lost |
| `no Wi-Fi SSID` | `yngest cfg set wifi_ssid ...`, 2.4 GHz network for the ESP32 boards |
| `cannot resolve device.eu.yngest.com (-101)` | The DNS server did not answer in time. The readings stay queued for the next wake. If it happens on most wakes, raise `CONFIG_NET_SOCKETS_DNS_TIMEOUT` or use another network |
| The console stops answering after a second `net dns` query from the shell (classic ESP32) | Known issue of the shell command, seen once: reset the board. The module and the samples never use it |
| `WARNING: Using an insecure PSA ITS encryption key provider.` at start | Zephyr encrypts the stored keys with a key made from the device id, which protects against a copied file, not against someone who reads the flash of your board. For products use a board with TF-M, or flash encryption |

## Help

yngest is in public beta: it works and it is still changing. Questions, trouble or want help setting up? Write to hello@yngest.com.

## Trademarks

Product and company names mentioned here are trademarks of their respective owners. yngest is not affiliated with or endorsed by them.

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE). The sample code in `samples/` is CC0-1.0, so you can copy it into your own project without attribution. Contributions: [CONTRIBUTING.md](CONTRIBUTING.md), every commit signed off (DCO).
