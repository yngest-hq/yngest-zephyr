/*
 * Network bring-up shared by the yngest samples.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: CC0-1.0
 */
#ifndef YNGEST_SAMPLE_NET_H_
#define YNGEST_SAMPLE_NET_H_

#include <stdint.h>

/**
 * Bring the network up and wait until it carries traffic.
 * Wi-Fi boards join the network named by wifi_ssid / wifi_pass in settings (yngest_cfg),
 * falling back to the sample's Kconfig values. native_sim uses the host network directly.
 * Returns 0, or a negative errno when the network did not come up in time.
 */
int sample_net_up(uint32_t timeout_ms);

/** Wi-Fi signal strength in dBm, or 0 when unknown. */
int sample_net_rssi(void);

#endif /* YNGEST_SAMPLE_NET_H_ */
