# Changelog

All notable changes to the yngest Zephyr module. Versions follow [semantic versioning](https://semver.org). Before 1.0.0 a minor version may change the API.

## 0.1.0 (alpha, for the bench, not released yet)

First release, for the yngest public beta. For building and testing a product on the bench, not yet for devices in the field. The API matches the yngest ESP-IDF component and may still change.

What is in it:

- **Identity in PSA Crypto.** On the first boot the device makes an ECDSA P-256 key with PSA Crypto (persistent, sign only, not exportable), sends only a certificate request with a one-time claim code and stores the certificate in Zephyr settings. The TLS stack signs through the PSA key id, so the private key never leaves PSA.
- **Private trust.** TLS trusts only the yngest device roots (current and reserve root), never a public server certificate.
- **Clock first.** SNTP sets the time before the first TLS connection, and the module refuses to connect with a clock in 1970.
- **Reconnect with backoff.** Exponential backoff with full jitter, never a fixed retry interval.
- **Device twin.** On every wake the device asks for its desired state, hands it to your callback, and reports the applied version, firmware version, security posture and hardware (SoC, flash size, board).
- **Full desired state after a cold boot.** The first wake after a power loss asks for every desired key, because the app kept nothing it applied before.
- **Readings that survive a reboot.** Every message carries `msg_id`, `ts` and `fw`. At least 16 readings stay queued in flash until the server acknowledged them.
- **Boards.** Built in CI for `native_sim`, `nrf7002dk/nrf5340/cpuapp` and `esp32s3_devkitc/esp32s3/procpu`; `native_sim` also runs end to end against a yngest server.
- **Samples.** `led_twin` (the board LED follows the twin, the button sends a reading) and `wake_loop` (the bare reference loop for a sleeping sensor).
- **Classic ESP32.** Both samples build for `esp32_devkitc/esp32/procpu` (Wi-Fi, 4 MB flash, no PSRAM), with settings that fit its RAM. `samples/common/diag.conf` adds heap and stack numbers to the shell. Tested on `esp32_devkitc` (ESP32-DevKitC) against the yngest service: enrolment, twin, readings, button, renewal, power cut, revoke; system heap peak 50,280 of 88,000 bytes.
- **Clock sync every hour.** `CONFIG_YNGEST_SNTP_INTERVAL_S` (default 3600) replaces the fixed 24 hours, so reading times drift less. A failed sync no longer costs the SNTP timeout on every wake while the clock runs.
- `scripts/provision.py`: sends long lines in small pieces, so no character gets lost; waits for the board to boot; `--esp32` for DevKit boards (no restart when the port opens, one at the end); never prints the Wi-Fi password or the claim code, also not after an error.
- Samples: the TLS heap is 32 KB instead of 48 KB (the measured peak is 16 KB). They no longer wait 30 seconds for a network that was up before they asked. The NVS lookup cache makes the start faster.
- `yngest status` shows when the device is refused and when it tries again.
- **A refused device stops knocking.** When yngest refuses the certificate at connect (MQTT CONNACK 4 or 5, for example after `device.revoke`), the wake ends at once with `-EACCES` instead of retrying until the timeout. A second refusal in a row tries the recovery key once, so a server-side mistake heals; if that is refused too the device enters the refused state, kept in settings: the queued readings are dropped and no new ones queued, one connection attempt after 1 hour, doubling up to once every 24 hours. New: `yngest_on_event()` with `YNGEST_EVENT_REFUSED`, `yngest_refused()`, `yngest_refused_wait_s()`. An accepted connection, a new claim code (after a reboot the board enrols as a new device) or `yngest identity erase` ends the state. Both samples sleep until the next attempt is due while refused; `led_twin` flashes three times when it wakes. Unit tests for the rules.
- **Certificate renewal.** Inside the renewal window, or when yngest asks with `renew_request` in the desired twin, the device makes a new key with PSA Crypto and renews over HTTPS with its current certificate. The new key goes into a second key slot and the device switches only once the new certificate is stored, so a power cut never leaves a certificate without its key. One renewal per request id (kept in settings, reported as `renewed_for`), renewal on request after the MQTT session is closed, never two within 24 hours, waits for `Retry-After` on `429`, backoff with jitter after a failure.
- **Recovery after the end date.** On the first boot the device also makes a recovery key with PSA Crypto, kept for its life (also through `yngest identity erase`), and registers its public key with the enrolment, or with the next renewal on a device enrolled before. A device whose certificate expired while it was off syncs the clock and gets a new key and certificate with a request signed by the recovery key, without a client certificate. A recovery whose answer got lost is repeated (yngest accepts that for 24 hours). Backoff with jitter after a refusal (10 minutes up to a day), waits for `Retry-After` on `429`.
- **DNS wait of 10 seconds.** The module sets `CONFIG_NET_SOCKETS_DNS_TIMEOUT` to 10000 instead of Zephyr's 2000, asked twice. On the first hardware run a slow network lost the enrolment and many wakes to the 2 s wait.
- **A recovery without an answer is no refusal.** After two refusals in a row, only yngest's own refusal of the recovery (HTTP 401 or 403), or a device without a usable recovery key, enters the refused state. A recovery that failed on DNS, the network, a server error or a rate limit keeps the queued readings and is tried again after the next refusal. Before, any failure dropped the readings and slept an hour. Unit tests for it.
- `CONFIG_YNGEST_KEY_ID` names three PSA key ids: this one and the next for the device key, the one after for the recovery key.

Known issue: on the classic ESP32 a second `net dns` query from the shell once stopped the console until a reset. The module and the samples never use it.

Not in it yet, all planned for 0.2.0: signed firmware updates over the air with MCUboot, the wake guard (on Zephyr's task watchdog), crash reports. On boards without TF-M, such as the ESP32 boards, the stored key is not protected against someone who reads the flash.
