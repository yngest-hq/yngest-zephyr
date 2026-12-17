# wake_loop

A sleeping sensor on yngest: wake, set the time, enrol on the first boot, connect, sync the twin, send one reading, sleep. The reference sample of the module, the same loop as the ESP-IDF `wake_loop` example.

```bash
west build --sysbuild -b nrf7002dk/nrf5340/cpuapp yngest-zephyr/samples/wake_loop
west flash
```

Provision the board once (see "Provisioning" in the module README), then reset it:

```
I: init, firmware 0.1.0, not enrolled yet, 0 readings queued
I: network up
I: first boot: making the device key
I: enrolled as dev_... in prj_..., certificate valid until 2027-...
I: 1 readings sent and acknowledged
I: sleeping for 300 s
```

Each reading is `{"wake":N,"uptime_ms":N}`; the SDK adds `msg_id`, `ts` and `fw`. Set `wake_interval_s` in the twin (10 to 86400) and the sample reports it back and sleeps that long.

`CONFIG_WAKE_LOOP_WAKES` stops the loop after that many wakes, for automated runs on `native_sim`.
