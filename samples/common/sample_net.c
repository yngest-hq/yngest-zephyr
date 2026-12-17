/*
 * Network bring-up shared by the yngest samples.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: CC0-1.0
 */
#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#if defined(CONFIG_WIFI)
#include <zephyr/net/wifi_mgmt.h>
#endif

#include <yngest.h>

#include "sample_net.h"

LOG_MODULE_REGISTER(sample_net, LOG_LEVEL_INF);

#if defined(CONFIG_NET_CONNECTION_MANAGER)
static K_SEM_DEFINE(s_l4_up, 0, 1);
static struct net_mgmt_event_callback s_l4_cb;

static void on_l4(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(iface);
	if (event == NET_EVENT_L4_CONNECTED) {
		LOG_INF("network up");
		k_sem_give(&s_l4_up);
	}
}
#endif

#if defined(CONFIG_WIFI)
static int wifi_join(void)
{
	static char ssid[33];
	static char pass[65];
	struct net_if *iface = net_if_get_first_wifi();

	if (iface == NULL) {
		LOG_ERR("no Wi-Fi interface on this board");
		return -ENODEV;
	}
	if (yngest_provisioning_get("wifi_ssid", ssid, sizeof(ssid)) != 0) {
		strncpy(ssid, CONFIG_SAMPLE_WIFI_SSID, sizeof(ssid) - 1);
	}
	if (yngest_provisioning_get("wifi_pass", pass, sizeof(pass)) != 0) {
		strncpy(pass, CONFIG_SAMPLE_WIFI_PASSWORD, sizeof(pass) - 1);
	}
	if (ssid[0] == '\0') {
		LOG_ERR("no Wi-Fi SSID: run \"yngest cfg set wifi_ssid <name>\" or set "
			"CONFIG_SAMPLE_WIFI_SSID");
		return -EINVAL;
	}
	struct wifi_connect_req_params p = {
		.ssid = (const uint8_t *)ssid,
		.ssid_length = (uint8_t)strlen(ssid),
		.psk = (const uint8_t *)pass,
		.psk_length = (uint8_t)strlen(pass),
		.security = pass[0] ? WIFI_SECURITY_TYPE_PSK : WIFI_SECURITY_TYPE_NONE,
		.channel = WIFI_CHANNEL_ANY,
		.band = WIFI_FREQ_BAND_UNKNOWN,
		.mfp = WIFI_MFP_OPTIONAL,
		.timeout = SYS_FOREVER_MS,
	};

	LOG_INF("connecting to Wi-Fi %s", ssid);
	return net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &p, sizeof(p));
}
#endif

int sample_net_up(uint32_t timeout_ms)
{
#if defined(CONFIG_NET_NATIVE_OFFLOADED_SOCKETS)
	/* native_sim: sockets go straight to the host network. */
	ARG_UNUSED(timeout_ms);
	return 0;
#else
#if defined(CONFIG_NET_CONNECTION_MANAGER)
	net_mgmt_init_event_callback(&s_l4_cb, on_l4, NET_EVENT_L4_CONNECTED);
	net_mgmt_add_event_callback(&s_l4_cb);
	/* The network can be up already (static address, fast DHCP): ask for the event again. */
	conn_mgr_mon_resend_status();
#endif
#if defined(CONFIG_WIFI)
	int err = wifi_join();

	if (err != 0) {
		return err;
	}
#endif
#if defined(CONFIG_NET_CONNECTION_MANAGER)
	return k_sem_take(&s_l4_up, K_MSEC(timeout_ms)) == 0 ? 0 : -ETIMEDOUT;
#else
	ARG_UNUSED(timeout_ms);
	return 0;
#endif
#endif
}

int sample_net_rssi(void)
{
#if defined(CONFIG_WIFI)
	struct wifi_iface_status st = {0};
	struct net_if *iface = net_if_get_first_wifi();

	if (iface != NULL &&
	    net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) == 0 &&
	    st.state >= WIFI_STATE_ASSOCIATED) {
		return st.rssi;
	}
#endif
	return 0;
}
