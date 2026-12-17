/*
 * yngest sample: the wake loop of a sleeping sensor.
 *
 * Endpoints, device roots, claim code and Wi-Fi credentials come from settings (yngest_cfg,
 * written with "yngest cfg set ..." on the serial console), so this one build runs on any
 * board of its kind. Kconfig values are the fallback.
 *
 * Between wakes the sample sleeps with k_sleep(), so the SoC idles in its low-power state.
 * Readings that were not acknowledged stay in flash, also across a reboot.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: CC0-1.0
 */
#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <yngest.h>

#include "sample_net.h"

LOG_MODULE_REGISTER(wake_loop, LOG_LEVEL_INF);

static uint32_t s_wakes;
static uint32_t s_interval_s = CONFIG_YNGEST_WAKE_INTERVAL_S;

/* The app applies desired settings and reports them back, so the delta becomes empty. */
static void on_desired(const char *desired_json, void *ctx)
{
	int64_t wi;

	ARG_UNUSED(ctx);
	LOG_INF("desired: %s", desired_json);
	if (yngest_json_get_int(desired_json, "wake_interval_s", &wi) == 0 && wi >= 10 &&
	    wi <= 86400) {
		char rep[48];

		s_interval_s = (uint32_t)wi;
		snprintf(rep, sizeof(rep), "{\"wake_interval_s\":%u}", (unsigned int)s_interval_s);
		yngest_report(rep);
	}
}

int main(void)
{
	const yngest_config_t cfg = {
		.mqtt_endpoint = CONFIG_YNGEST_MQTT_ENDPOINT,
		.device_endpoint = CONFIG_YNGEST_DEVICE_ENDPOINT,
		.claim_code = CONFIG_YNGEST_CLAIM_CODE,
		.fw_version = CONFIG_WAKE_LOOP_FW_VERSION,
		.root_ca_pem = NULL, /* settings, or CONFIG_YNGEST_ROOT_PEM_FILE */
		.wake_interval_s = CONFIG_YNGEST_WAKE_INTERVAL_S,
	};

	if (yngest_init(&cfg) != 0) {
		LOG_ERR("yngest not configured, see the log above. Provision with \"yngest cfg set\" "
			"and reboot");
		return 0;
	}
	yngest_on_desired(on_desired, NULL);

	if (sample_net_up(30000) != 0) {
		LOG_WRN("network not up yet, readings stay queued until it is");
	}

	for (;;) {
		char reading[96];
		int err;
		uint32_t sleep_s;

		s_wakes++;
		err = yngest_wake(30000);
		snprintf(reading, sizeof(reading), "{\"wake\":%u,\"uptime_ms\":%lld}",
			 (unsigned int)s_wakes, (long long)k_uptime_get());
		if (yngest_refused()) {
			/* Revoked or deleted: nothing is sent until a new claim code. */
			LOG_WRN("refused by yngest, next try in %u s",
				(unsigned int)yngest_refused_wait_s());
		} else if (yngest_send(reading) != 0) {
			LOG_WRN("reading not queued");
		}
		if (err == 0) {
			yngest_flush_and_disconnect(15000);
		} else if (!yngest_refused()) {
			LOG_WRN("wake failed (%d), %u readings stay queued for the next wake", err,
				(unsigned int)yngest_queued());
		}
		if (CONFIG_WAKE_LOOP_WAKES > 0 && s_wakes >= CONFIG_WAKE_LOOP_WAKES) {
			LOG_INF("done after %u wakes", (unsigned int)s_wakes);
			break;
		}
		/* Refused: no point waking before the next try is due. */
		sleep_s = yngest_refused_wait_s() > 0 ? yngest_refused_wait_s() : s_interval_s;
		LOG_INF("sleeping for %u s", (unsigned int)sleep_s);
		k_sleep(K_SECONDS(sleep_s));
	}
#if defined(CONFIG_ARCH_POSIX)
	extern void posix_exit(int exit_code);
	posix_exit(0);
#endif
	return 0;
}
