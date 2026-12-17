/*
 * yngest Zephyr module
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 *
 * One small wake loop for devices that sleep:
 *   1. set the time with SNTP before the first TLS connection
 *   2. on the first boot: make a key on the chip (PSA Crypto), send a CSR with the claim code,
 *      keep the certificate
 *   3. recover a certificate that expired while the device was off; renew one inside its
 *      renewal window
 *   4. connect with exponential backoff and full jitter
 *   5. sync the twin: ask for the desired delta, apply it, report applied version, firmware,
 *      posture and hardware
 *   6. send queued readings, wait for every acknowledgement
 *   7. disconnect, renew if yngest asked for it, then the app sleeps
 *
 * The API matches the yngest ESP-IDF component. Where ESP-IDF returns esp_err_t, this module
 * returns 0 or a negative errno value:
 *   -EINVAL     bad argument or missing configuration
 *   -EPERM      called in the wrong state (before yngest_init(), or without a connection)
 *   -ENOMEM     out of memory
 *   -ENOENT     value not found
 *   -EMSGSIZE   reading or value larger than the configured maximum
 *   -ETIMEDOUT  the timeout ran out
 *   -EBADMSG    the server answered something the SDK cannot use
 *   -EACCES     the server refused (for example a used or expired claim code, or a revoked
 *               device: see yngest_refused())
 *   -EIO        storage or crypto failure
 *
 * A revoked or deleted device learns it: when yngest refuses its certificate at connect, the
 * wake stops at once instead of retrying, and after a second refusal (and one recovery attempt)
 * the device stays in a refused state that costs almost no power. See yngest_refused().
 *
 * Call every function from the same thread.
 */
#ifndef YNGEST_H_
#define YNGEST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YNGEST_SDK_VERSION "0.1.0"

typedef struct {
	/** e.g. "mqtts://192.168.1.20:8883". Overridden by the provisioning value mqtt_uri */
	const char *mqtt_endpoint;
	/** e.g. "https://192.168.1.20:8443" for enrolment. Overridden by device_uri */
	const char *device_endpoint;
	/** one-time code for the first boot. Overridden by claim_code, ignored once enrolled */
	const char *claim_code;
	/** firmware version sent in every message, required */
	const char *fw_version;
	/** the private yngest device roots (current and reserve), never a public CA.
	 *  Overridden by root_pem; NULL falls back to CONFIG_YNGEST_ROOT_PEM_FILE */
	const char *root_ca_pem;
	/** expected wake interval, reported to the twin */
	uint32_t wake_interval_s;
} yngest_config_t;

/** Called with the desired delta (a JSON object, only the keys that differ from reported)
 *  during yngest_wake(). */
typedef void (*yngest_desired_cb_t)(const char *desired_json, void *user_ctx);

/**
 * Load the identity and the provisioning values from Zephyr settings (subtree "yngest_cfg").
 * Values found in settings win over the ones in config, so one firmware build runs on any board.
 */
int yngest_init(const yngest_config_t *config);

/** Register the handler for desired twin changes. */
int yngest_on_desired(yngest_desired_cb_t cb, void *user_ctx);

/**
 * Steps 1 to 5 of the wake loop: time, enrolment on the first boot, recovery or renewal when
 * due, connect, twin sync.
 * Returns 0 when connected and the twin is in sync, so readings can be sent.
 * -EACCES when yngest refused the certificate: no more tries in this wake (see
 * yngest_refused()). The network must be up before this call.
 */
int yngest_wake(uint32_t timeout_ms);

/** Queue one reading (a JSON value). The SDK adds msg_id, ts and fw.
 *  Kept in flash across reboots until acknowledged. */
int yngest_send(const char *payload_json);

/** Merge properties (a JSON object) into the reported twin. Needs a connection from
 *  yngest_wake(). A reported wake_interval_s becomes the interval the SDK reports from then on. */
int yngest_report(const char *reported_json);

/** Send everything queued, wait for the acknowledgements, then disconnect.
 *  Unsent readings stay queued. Renews the certificate afterwards if yngest asked for it
 *  (renew_request in the desired twin), which can take longer than timeout_ms. */
int yngest_flush_and_disconnect(uint32_t timeout_ms);

/** True when the certificate is inside its renewal window. yngest_wake() renews by itself; use
 *  this only to keep the device awake long enough. */
bool yngest_cert_renewal_due(void);

/** Number of readings waiting for an acknowledgement. */
size_t yngest_queued(void);

/** The device id after enrolment, NULL before. */
const char *yngest_device_id(void);

/**
 * Read a provisioning string from Zephyr settings ("yngest_cfg/<key>"), for example the Wi-Fi
 * credentials of the samples. len is the buffer size. -ENOENT if absent.
 */
int yngest_provisioning_get(const char *key, char *out, size_t len);

/**
 * Write a provisioning string into Zephyr settings, so a board gets its endpoints, root, claim
 * code and Wi-Fi without a rebuild. The device key and certificate live apart and stay.
 * value NULL deletes the key.
 */
int yngest_provisioning_set(const char *key, const char *value);

/** What yngest_on_event() reports. */
typedef enum {
	/**
	 * yngest refuses this device's certificate (revoked or deleted), during yngest_wake().
	 * The device is in the refused state: the queued readings are dropped and no new ones
	 * are queued, and it connects only once an hour, then up to once a day
	 * (yngest_refused_wait_s() says when; sleep that long). A good moment to show an error,
	 * for example blink an LED.
	 */
	YNGEST_EVENT_REFUSED = 1,
} yngest_event_t;

typedef void (*yngest_event_cb_t)(yngest_event_t event, void *user_ctx);

/** Register a handler for the events above. */
int yngest_on_event(yngest_event_cb_t cb, void *user_ctx);

/**
 * True while yngest refuses this device. It gets there after two refused connections in a row
 * (MQTT CONNACK 4 or 5) and one refused recovery, and stays there across reboots (kept in
 * settings). yngest_wake() and yngest_send() then return -EACCES. Any accepted connection ends
 * it; so does a new claim code in settings (the device enrols again as a new device, after a
 * reboot) or "yngest identity erase".
 */
bool yngest_refused(void);

/**
 * Seconds until the refused device may try to connect again, 0 when it may try now (or is not
 * refused). While it is above 0 there is nothing to do online.
 */
uint32_t yngest_refused_wait_s(void);

/** Free everything yngest_init() allocated. The identity in flash stays. */
void yngest_deinit(void);

/*
 * Small JSON readers for the desired delta. Zephyr has no free-form JSON parser in its base,
 * so the SDK lends its own. They read one top-level member of a JSON object.
 * Return 0, -ENOENT if the key is absent, -EINVAL if the value has another type.
 */

/** Read a string member, for example "led" from {"led":"on"}. len is the buffer size. */
int yngest_json_get_string(const char *json, const char *key, char *out, size_t len);

/** Read an integer member, for example "wake_interval_s". */
int yngest_json_get_int(const char *json, const char *key, int64_t *out);

/** Read a boolean member. */
int yngest_json_get_bool(const char *json, const char *key, bool *out);

#ifdef __cplusplus
}
#endif

#endif /* YNGEST_H_ */
