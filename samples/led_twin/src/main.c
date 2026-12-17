/*
 * yngest sample: the board LED follows the device twin, the button sends a reading.
 *
 * Every wake: connect, sync the twin, set the LED to desired.led ("on", "off" or "blink"),
 * report it back, send one reading, sleep. Pressing the button (sw0) wakes the loop at once,
 * so a new desired value is applied right away.
 *
 * Endpoints, device roots, claim code and Wi-Fi credentials come from settings (yngest_cfg),
 * so this one build runs on any board of its kind. Kconfig values are the fallback.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: CC0-1.0
 */
#include <stdio.h>
#include <string.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <yngest.h>

#include "sample_net.h"

LOG_MODULE_REGISTER(led_twin, LOG_LEVEL_INF);

#if !DT_HAS_ALIAS(led0)
#error "led_twin needs an led0 alias in the devicetree (see the board overlays)"
#endif

static const struct gpio_dt_spec s_led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
#if DT_HAS_ALIAS(sw0)
static const struct gpio_dt_spec s_button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static struct gpio_callback s_button_cb;
#endif

typedef enum { LED_OFF = 0, LED_ON, LED_BLINK } led_mode_t;
static const char *const LED_NAMES[] = {"off", "on", "blink"};

static K_SEM_DEFINE(s_button_sem, 0, 1);
static uint32_t s_wakes;
static uint32_t s_presses;
static uint32_t s_interval_s = CONFIG_YNGEST_WAKE_INTERVAL_S;
static led_mode_t s_mode = LED_OFF;
static bool s_blink_on;

/* ---------- LED ---------- */

static void blink_tick(struct k_timer *t)
{
	ARG_UNUSED(t);
	s_blink_on = !s_blink_on;
	gpio_pin_set_dt(&s_led, s_blink_on);
}

static K_TIMER_DEFINE(s_blink_timer, blink_tick, NULL);

/* Show a mode. "blink" keeps a timer running, also between wakes. */
static void led_show(led_mode_t mode)
{
	k_timer_stop(&s_blink_timer);
	if (mode == LED_BLINK) {
		k_timer_start(&s_blink_timer, K_NO_WAIT, K_MSEC(150));
	} else {
		gpio_pin_set_dt(&s_led, mode == LED_ON);
	}
}

/* Short double flash: "I saw the button". */
static void led_ack(void)
{
	k_timer_stop(&s_blink_timer);
	for (int i = 0; i < 2; i++) {
		gpio_pin_set_dt(&s_led, 1);
		k_msleep(80);
		gpio_pin_set_dt(&s_led, 0);
		k_msleep(120);
	}
	led_show(s_mode);
}

/* ---------- button ---------- */

#if DT_HAS_ALIAS(sw0)
static void on_button(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_sem_give(&s_button_sem);
}
#endif

static void io_init(void)
{
	if (!gpio_is_ready_dt(&s_led) || gpio_pin_configure_dt(&s_led, GPIO_OUTPUT_INACTIVE) != 0) {
		LOG_ERR("LED not ready");
	}
#if DT_HAS_ALIAS(sw0)
	if (gpio_is_ready_dt(&s_button) && gpio_pin_configure_dt(&s_button, GPIO_INPUT) == 0 &&
	    gpio_pin_interrupt_configure_dt(&s_button, GPIO_INT_EDGE_TO_ACTIVE) == 0) {
		gpio_init_callback(&s_button_cb, on_button, BIT(s_button.pin));
		gpio_add_callback(s_button.port, &s_button_cb);
	} else {
		LOG_WRN("button not ready, only the timer wakes the loop");
	}
#endif
}

/* Three short flashes: "yngest refuses this board" (revoked or deleted). Shown on each wake
 * while the board is refused (it then sleeps until the next try); a new claim code or
 * "yngest identity erase" ends it. */
static void led_error(void)
{
	k_timer_stop(&s_blink_timer);
	for (int i = 0; i < 3; i++) {
		gpio_pin_set_dt(&s_led, 1);
		k_msleep(60);
		gpio_pin_set_dt(&s_led, 0);
		k_msleep(140);
	}
}

static void on_event(yngest_event_t event, void *ctx)
{
	ARG_UNUSED(ctx);
	if (event == YNGEST_EVENT_REFUSED) {
		led_error();
	}
}

/* ---------- desired twin ---------- */

static bool parse_led(const char *json, led_mode_t *out)
{
	char s[8];
	bool b;

	if (yngest_json_get_bool(json, "led", &b) == 0) {
		*out = b ? LED_ON : LED_OFF;
		return true;
	}
	if (yngest_json_get_string(json, "led", s, sizeof(s)) == 0) {
		for (int i = 0; i < 3; i++) {
			if (strcmp(s, LED_NAMES[i]) == 0) {
				*out = (led_mode_t)i;
				return true;
			}
		}
	}
	return false;
}

/* The app applies desired settings and reports them back, so the delta becomes empty. */
static void on_desired(const char *desired_json, void *ctx)
{
	char rep[80];
	led_mode_t mode;
	int64_t wi;
	char s[8];
	bool b;

	ARG_UNUSED(ctx);
	LOG_INF("desired: %s", desired_json);
	if (parse_led(desired_json, &mode)) {
		s_mode = mode;
		led_show(mode);
		LOG_INF("LED is now %s", LED_NAMES[mode]);
	} else if (yngest_json_get_string(desired_json, "led", s, sizeof(s)) != -ENOENT ||
		   yngest_json_get_bool(desired_json, "led", &b) != -ENOENT) {
		LOG_WRN("desired.led must be \"on\", \"off\" or \"blink\", kept %s",
			LED_NAMES[s_mode]);
	}
	if (yngest_json_get_int(desired_json, "wake_interval_s", &wi) == 0 && wi >= 10 &&
	    wi <= 86400) {
		s_interval_s = (uint32_t)wi;
		snprintf(rep, sizeof(rep), "{\"led\":\"%s\",\"wake_interval_s\":%u}",
			 LED_NAMES[s_mode], (unsigned int)s_interval_s);
	} else {
		snprintf(rep, sizeof(rep), "{\"led\":\"%s\"}", LED_NAMES[s_mode]);
	}
	yngest_report(rep);
}

/* ---------- main ---------- */

int main(void)
{
	const yngest_config_t cfg = {
		.mqtt_endpoint = CONFIG_YNGEST_MQTT_ENDPOINT,
		.device_endpoint = CONFIG_YNGEST_DEVICE_ENDPOINT,
		.claim_code = CONFIG_YNGEST_CLAIM_CODE,
		.fw_version = CONFIG_LED_TWIN_FW_VERSION,
		.root_ca_pem = NULL, /* settings, or CONFIG_YNGEST_ROOT_PEM_FILE */
		.wake_interval_s = CONFIG_YNGEST_WAKE_INTERVAL_S,
	};
	const char *reason = "power_on";

	io_init();
	led_show(s_mode);

	if (yngest_init(&cfg) != 0) {
		LOG_ERR("yngest not configured, see the log above. Provision with \"yngest cfg set\" "
			"and reboot");
		return 0;
	}
	yngest_on_desired(on_desired, NULL);
	yngest_on_event(on_event, NULL);

	if (sample_net_up(30000) != 0) {
		LOG_WRN("network not up yet, readings stay queued until it is");
	}

	for (;;) {
		char reading[CONFIG_YNGEST_QUEUE_PAYLOAD_MAX];
		char rep[32];
		int rssi;
		int err;
		uint32_t sleep_s;

		s_wakes++;
		LOG_INF("wake %u, reason %s, LED %s", (unsigned int)s_wakes, reason,
			LED_NAMES[s_mode]);
		if (yngest_refused_wait_s() > 0) {
			/* Refused by yngest (revoked?) and the next try is not due: nothing to do
			 * online. */
			LOG_WRN("this board is refused by yngest: next try in %u s. Set a new claim "
				"code to start over",
				(unsigned int)yngest_refused_wait_s());
			led_error();
			led_show(s_mode);
			goto sleep;
		}
		err = yngest_wake(30000);
		if (err == 0) {
			/* Report the LED even when nothing is desired, so the twin always shows what
			 * the board shows. */
			snprintf(rep, sizeof(rep), "{\"led\":\"%s\"}", LED_NAMES[s_mode]);
			yngest_report(rep);
		}
		rssi = sample_net_rssi();
		if (rssi != 0) {
			snprintf(reading, sizeof(reading),
				 "{\"wake\":%u,\"reason\":\"%s\",\"presses\":%u,\"led\":\"%s\","
				 "\"rssi\":%d,\"uptime_ms\":%lld}",
				 (unsigned int)s_wakes, reason, (unsigned int)s_presses,
				 LED_NAMES[s_mode], rssi, (long long)k_uptime_get());
		} else {
			snprintf(reading, sizeof(reading),
				 "{\"wake\":%u,\"reason\":\"%s\",\"presses\":%u,\"led\":\"%s\","
				 "\"uptime_ms\":%lld}",
				 (unsigned int)s_wakes, reason, (unsigned int)s_presses,
				 LED_NAMES[s_mode], (long long)k_uptime_get());
		}
		LOG_INF("reading: %s", reading);
		if (yngest_refused()) {
			LOG_WRN("refused by yngest: reading dropped");
			led_show(s_mode);
		} else if (yngest_send(reading) != 0) {
			LOG_WRN("reading not queued");
		}
		if (err == 0) {
			yngest_flush_and_disconnect(15000);
		} else if (!yngest_refused()) {
			LOG_WRN("wake failed (%d), %u readings stay queued for the next wake", err,
				(unsigned int)yngest_queued());
		}
sleep:
		/* Refused: no point waking before the next try is due; the button still wakes it. */
		sleep_s = yngest_refused_wait_s() > 0 ? yngest_refused_wait_s() : s_interval_s;
		LOG_INF("LED %s, sleeping for %u s (press the button to wake now)",
			LED_NAMES[s_mode], (unsigned int)sleep_s);
		if (k_sem_take(&s_button_sem, K_SECONDS(sleep_s)) == 0) {
			reason = "button";
			s_presses++;
			led_ack();
		} else {
			reason = "timer";
		}
	}
	return 0;
}
