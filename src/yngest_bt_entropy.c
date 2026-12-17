/*
 * yngest Zephyr module: bring up the Bluetooth HCI early on SoCs whose application core gets its
 * random numbers from the controller (the nRF5340: the RNG belongs to the network core).
 * Without it, PSA Crypto, TLS and the network stack would have no entropy source.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(yngest, CONFIG_YNGEST_LOG_LEVEL);

static int yngest_bt_entropy_init(void)
{
	int err = bt_enable(NULL);

	if (err != 0 && err != -EALREADY) {
		LOG_ERR("Bluetooth did not start (%d): no entropy from the network core. Is the "
			"hci_ipc image on the network core?",
			err);
	}
	return 0;
}

SYS_INIT(yngest_bt_entropy_init, APPLICATION, CONFIG_YNGEST_BT_ENTROPY_INIT_PRIORITY);
