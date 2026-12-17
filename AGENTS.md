# AGENTS: yngest Zephyr module

The yngest device SDK for Zephyr, published as the repository `yngest-hq/yngest-zephyr`. A Zephyr module (`zephyr/module.yml`) with the same public API and behaviour as the yngest ESP-IDF component. Zephyr 4.5 or newer (it needs `TLS_CREDENTIAL_PRIVATE_KEY_PSA`). License Apache-2.0, sample code CC0.

**This folder will be published as its own public repository.** Everything in it must make sense without the rest of the project: no links outside this folder, no internal names, no customer names.

## What the module must do

The full wake loop, because a device keeps what its first firmware does:

1. Set the time with SNTP before the first TLS connection; refuse to connect with a clock in 1970.
2. Connect with exponential backoff and full jitter (base 1 s, cap 60 s, until the caller's timeout), never a fixed retry interval.
3. Generate the key with PSA Crypto (ECC P-256, persistent, sign only, not exportable). Only a CSR leaves the device. TLS uses the key through `TLS_CREDENTIAL_PRIVATE_KEY_PSA`, never a key in RAM.
4. Enrol with a claim code, a CSR and the public recovery key. Renew with a new key inside the window or on `desired.renew_request` (once per id, `reported.renewed_for`, never twice in 24 h, `Retry-After` on 429). After `not_after`, recover without a client certificate, signed with the recovery key. Same behaviour as the ESP-IDF component.
5. Trust the private yngest device roots (current and reserve in one bundle), never a public CA.
6. Sync the twin on every wake: subscribe to `twin/delta`, publish `twin/get`, apply, report `applied_version`, firmware, posture and hardware.
7. Every message carries `msg_id`, `ts` and `fw`. Readings stay in flash until acknowledged.
8. Firmware updates through MCUboot follow with a later version.

## Layout

| Path | Content |
|---|---|
| `include/yngest.h` | Public API. Keep it in step with the ESP-IDF component, document every function in plain words |
| `src/yngest.c` | Wake loop, MQTT, twin, queue, when to renew or recover (backoff, 24 h rule, renew requests) |
| `src/yngest_identity.c` | PSA keys (two operational slots, the recovery key), enrolment, renewal and recovery over HTTPS, identity in settings, power-safe switch to a new certificate |
| `src/yngest_csr.c` | PKCS#10 request written in DER and signed through PSA, PEM public key, recovery signature |
| `src/yngest_json.c` | Small JSON reader without allocation, the `renew_request` reader |
| `src/yngest_store.c`, `src/yngest_util.c` | Settings, time, backoff, URIs |
| `src/yngest_bt_entropy.c` | Starts Bluetooth during boot where the app core's entropy comes from the controller (nRF5340) |
| `src/yngest_shell.c` | `yngest status`, `yngest cfg ...`, `yngest identity erase` |
| `Kconfig`, `CMakeLists.txt`, `zephyr/module.yml` | Module glue |
| `west.yml` | Workspace manifest: Zephyr 4.5 and the modules the samples need |
| `samples/` | `wake_loop` (reference), `led_twin` (tutorial board), `common/` (network bring-up, shared config, `diag.conf` with RAM numbers on the shell) |
| `tests/unit` | ztest on native_sim: JSON, time, renewal rule, backoff, URIs, CSR signature, public key PEM, recovery signature, renew request |
| `scripts/provision.py` | Sends a `yngest_cfg.csv` over the serial console |

## Build

```bash
west build -b native_sim samples/wake_loop
west build --sysbuild -b nrf7002dk/nrf5340/cpuapp samples/led_twin   # hci_ipc on the net core: the app core's only entropy source
west build -b esp32s3_devkitc/esp32s3/procpu samples/led_twin   # after west blobs fetch hal_espressif
west build -b esp32_devkitc/esp32/procpu samples/led_twin       # classic ESP32, same blobs; RAM is tight, check dram0_0_seg
west build -b native_sim tests/unit -t run
```

Run `zephyr.exe` of a native_sim build with `--seed-random` whenever it makes keys. Its test entropy source starts from the same seed on every run otherwise, so the first key of a boot repeats the first key of an earlier boot (a recovery CSR then carries the recovery key, and yngest refuses it).

## Settings layout

| Subtree | What | Written by |
|---|---|---|
| `yngest_cfg/` | Provisioning: `mqtt_uri`, `device_uri`, `claim_code`, `root_pem`, `wifi_ssid`, `wifi_pass` | The user (shell, script) |
| `yngest_id/` | Identity: `device_id`, `project_id`, `cert`, `not_after`, `win_opens`, `key_slot` (0 or 1). A staged switch: `cert_new`, `na_new`, `wo_new`, `slot_new`, then the marker `staged`. Renewal state: `renew_nb` (earliest next renewal), `renewed_for` (last handled request id), `recov_nb` (earliest next recovery), `rec_reg` (yngest has the recovery key) | Enrolment, renewal, recovery |
| `yngest_st/` | State: reading queue `q/<n>` and `qn`, `msgid` block | The SDK |
| `its/` | PSA persistent storage, when the secure storage subsystem is used: device key in slot `CONFIG_YNGEST_KEY_ID` or the next id, recovery key at `CONFIG_YNGEST_KEY_ID` + 2 | PSA |

## Rules

- No customer names, no secrets, no real claim codes, no references to files outside this folder.
- Never disable certificate checks or peer verification to make a connection work.
- Never make the device key or the recovery key exportable. The recovery key is never rotated and survives `yngest identity erase`.
- Switch to a renewed or recovered certificate only through the staged set: the key in the other slot, the certificate staged, the marker last, then the copy. Never overwrite the current key before the new certificate is stored.
- Never build hardware images with `CONFIG_TEST_RANDOM_GENERATOR` or a non-CSPRNG PSA source; CI checks it.
- Every public function has a one-line plain-language comment saying why it exists.
