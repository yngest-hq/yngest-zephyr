/*
 * yngest Zephyr module: wake loop, twin sync and the reading queue.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/random/random.h>
#include <zephyr/version.h>
#if defined(CONFIG_YNGEST_SNTP)
#include <zephyr/net/sntp.h>
#endif

#include "yngest_internal.h"

LOG_MODULE_REGISTER(yngest, CONFIG_YNGEST_LOG_LEVEL);

#define MSGID_BLOCK  64
#define CONNECT_STEP_MS 15000
#define TOPIC_MAX    96
#define REPORT_MAX   640
#define MSG_MAX      (CONFIG_YNGEST_QUEUE_PAYLOAD_MAX + 224)
#define MAX_PENDING  (CONFIG_YNGEST_QUEUE_DEPTH + 8)
/* Never two renewals within 24 hours; a failed one is retried with backoff up to that. */
#define RENEW_MIN_INTERVAL_S (24 * 3600)
/* A recovery signs the SNTP time: sync again unless that happened in the last 5 minutes. */
#define RECOVER_SNTP_MAX_AGE_MS (5 * 60 * 1000)

#if defined(YNGEST_HAVE_EMBEDDED_ROOT)
static const char embedded_root[] = {
#include "yngest_root_pem.inc"
	0x00};
#endif

/* ---------- queue kept in flash until acknowledged ---------- */

typedef struct {
	uint64_t msg_id;
	int64_t ts_ms;
	char payload[CONFIG_YNGEST_QUEUE_PAYLOAD_MAX];
} entry_t;

#define ENTRY_HDR (sizeof(uint64_t) + sizeof(int64_t))

static entry_t s_q[CONFIG_YNGEST_QUEUE_DEPTH];
static uint32_t s_count;
static uint64_t s_next_msg_id;
static uint64_t s_msg_id_limit;
static int64_t s_applied_version = -1;

/* ---------- state ---------- */

static yngest_config_t s_cfg;
static char *s_owned[4]; /* provisioning strings read from settings */
static yngest_identity_t s_id;
static psa_key_id_t s_key_id; /* referenced by the TLS credential, must stay */
static bool s_enrolled;
static bool s_initialised;
static bool s_creds_device;
static bool s_sntp_done;
static int64_t s_sntp_uptime;
static bool s_sntp_tried;
static int64_t s_sntp_try_uptime;
static yngest_desired_cb_t s_desired_cb;
static void *s_desired_ctx;
static yngest_event_cb_t s_event_cb;
static void *s_event_ctx;
/* Refused by yngest after enrolment (revoked or deleted): kept in settings. */
static yngest_refusal_t s_refusal;
static int s_refused_code; /* the CONNACK code of the last refusal */
/* An early renewal yngest asked for and the device has not done yet: the id of
 * desired.renew_request (or the twin version for the older renew_early), "" for none.
 * Lost on a reboot, which is fine: yngest repeats the request until the device answers it. */
static char s_renew_req[YNGEST_RENEW_ID_MAX + 1];
/* Failed renewals and recoveries in a row, for the backoff. */
static uint32_t s_renew_fails;
static uint32_t s_recover_fails;

static struct mqtt_client s_client;
static struct net_sockaddr_storage s_broker;
static yngest_uri_t s_mqtt_uri;
static uint8_t s_rx_buf[CONFIG_YNGEST_MQTT_BUFFER_SIZE];
static uint8_t s_tx_buf[CONFIG_YNGEST_MQTT_BUFFER_SIZE];
static bool s_connected;
static bool s_conn_failed;
static bool s_conn_refused;
static bool s_subscribed;
static bool s_sub_refused;
static bool s_delta_ready;
static uint16_t s_sub_id;
static uint16_t s_pkt_id;
static char s_delta[CONFIG_YNGEST_DELTA_MAX];
static size_t s_delta_len;
static uint16_t s_pending[MAX_PENDING];
static bool s_acked[MAX_PENDING];
static size_t s_npending;
static char s_msg[MSG_MAX];

/* ---------- queue persistence ---------- */

static void slot_name(char *out, size_t len, uint32_t i)
{
	snprintf(out, len, YNGEST_ST_PREFIX "q/%u", (unsigned int)i);
}

static int persist_slot(uint32_t i)
{
	uint8_t buf[ENTRY_HDR + CONFIG_YNGEST_QUEUE_PAYLOAD_MAX];
	size_t pl = strlen(s_q[i].payload);
	char name[32];

	memcpy(buf, &s_q[i].msg_id, sizeof(uint64_t));
	memcpy(buf + sizeof(uint64_t), &s_q[i].ts_ms, sizeof(int64_t));
	memcpy(buf + ENTRY_HDR, s_q[i].payload, pl);
	slot_name(name, sizeof(name), i);
	return yngest_store_set(name, buf, ENTRY_HDR + pl);
}

static int persist_count(void)
{
	return yngest_store_set(YNGEST_ST_PREFIX "qn", &s_count, sizeof(s_count));
}

/* Drops every queued reading. The msg_id counter stays. */
static void drop_queue(void)
{
	s_count = 0;
	persist_count();
}

static void load_queue(void)
{
	uint8_t buf[ENTRY_HDR + CONFIG_YNGEST_QUEUE_PAYLOAD_MAX];
	uint32_t n = 0;
	char name[32];

	s_count = 0;
	if (yngest_store_get(YNGEST_ST_PREFIX "qn", &n, sizeof(n)) != sizeof(n) ||
	    n > CONFIG_YNGEST_QUEUE_DEPTH) {
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		slot_name(name, sizeof(name), i);
		ssize_t r = yngest_store_get(name, buf, sizeof(buf));

		if (r < (ssize_t)ENTRY_HDR || (size_t)r - ENTRY_HDR >= CONFIG_YNGEST_QUEUE_PAYLOAD_MAX) {
			break;
		}
		memcpy(&s_q[i].msg_id, buf, sizeof(uint64_t));
		memcpy(&s_q[i].ts_ms, buf + sizeof(uint64_t), sizeof(int64_t));
		memcpy(s_q[i].payload, buf + ENTRY_HDR, (size_t)r - ENTRY_HDR);
		s_q[i].payload[r - ENTRY_HDR] = '\0';
		s_count = i + 1;
	}
}

/* msg_id is a counter that never repeats: blocks of 64 are reserved in flash, so a reboot
 * skips ahead instead of reusing ids, and flash sees one write per 64 messages. */
static int next_msg_id(uint64_t *out)
{
	if (s_next_msg_id >= s_msg_id_limit) {
		uint64_t blk = 1;

		yngest_store_get(YNGEST_ST_PREFIX "msgid", &blk, sizeof(blk));
		if (blk < s_next_msg_id) {
			blk = s_next_msg_id;
		}
		if (blk == 0) {
			blk = 1;
		}
		uint64_t limit = blk + MSGID_BLOCK;
		int err = yngest_store_set(YNGEST_ST_PREFIX "msgid", &limit, sizeof(limit));

		if (err != 0) {
			return err;
		}
		s_next_msg_id = blk;
		s_msg_id_limit = limit;
	}
	*out = s_next_msg_id++;
	return 0;
}

/* ---------- refused by yngest ---------- */

#define REFUSAL YNGEST_ID_PREFIX "refusal"

static void load_refusal(void)
{
	if (yngest_store_get(REFUSAL, &s_refusal, sizeof(s_refusal)) != sizeof(s_refusal)) {
		memset(&s_refusal, 0, sizeof(s_refusal));
	}
}

/* Written only when the state changes: on refusals and on the first accepted connection after
 * one. */
static void save_refusal(void)
{
	yngest_store_set(REFUSAL, &s_refusal, sizeof(s_refusal));
}

/* ---------- provisioning ---------- */

int yngest_provisioning_get(const char *key, char *out, size_t len)
{
	char name[48];

	if (key == NULL || out == NULL || len == 0) {
		return -EINVAL;
	}
	if (yngest_store_init() != 0) {
		return -ENOENT;
	}
	snprintf(name, sizeof(name), YNGEST_CFG_PREFIX "%s", key);
	ssize_t n = yngest_store_get(name, out, len - 1);

	if (n < 0) {
		return n == -EMSGSIZE ? -EMSGSIZE : -ENOENT;
	}
	out[n] = '\0';
	return 0;
}

int yngest_provisioning_set(const char *key, const char *value)
{
	char name[48];

	if (key == NULL || strlen(key) > 24) {
		return -EINVAL;
	}
	int err = yngest_store_init();

	if (err != 0) {
		return -EIO;
	}
	snprintf(name, sizeof(name), YNGEST_CFG_PREFIX "%s", key);
	if (value == NULL) {
		return yngest_store_delete(name);
	}
	return yngest_store_set(name, value, strlen(value));
}

static const char *prov_or(const char *key, int slot, const char *fallback)
{
	char name[48];

	snprintf(name, sizeof(name), YNGEST_CFG_PREFIX "%s", key);
	if (yngest_store_get_str_alloc(name, &s_owned[slot]) == 0 && s_owned[slot][0] != '\0') {
		return s_owned[slot];
	}
	k_free(s_owned[slot]);
	s_owned[slot] = NULL;
	return fallback != NULL && fallback[0] != '\0' ? fallback : NULL;
}

/* ---------- init ---------- */

int yngest_init(const yngest_config_t *config)
{
	if (config == NULL || config->fw_version == NULL) {
		return -EINVAL;
	}
	if (s_initialised) {
		return 0;
	}
	if (psa_crypto_init() != PSA_SUCCESS) {
		LOG_ERR("PSA Crypto did not start");
		return -EIO;
	}
	int err = yngest_store_init();

	if (err != 0) {
		LOG_ERR("settings did not start (%d): the board needs a storage partition", err);
		return -EIO;
	}
	s_cfg = *config;
	const char *root = config->root_ca_pem;
#if defined(YNGEST_HAVE_EMBEDDED_ROOT)
	if (root == NULL || strstr(root, "BEGIN CERTIFICATE") == NULL) {
		root = embedded_root;
	}
#endif
	s_cfg.mqtt_endpoint = prov_or("mqtt_uri", 0, config->mqtt_endpoint);
	s_cfg.device_endpoint = prov_or("device_uri", 1, config->device_endpoint);
	s_cfg.claim_code = prov_or("claim_code", 2, config->claim_code);
	s_cfg.root_ca_pem = prov_or("root_pem", 3, root);
	if (s_cfg.root_ca_pem == NULL || strstr(s_cfg.root_ca_pem, "BEGIN CERTIFICATE") == NULL) {
		LOG_ERR("no device root: write yngest_cfg/root_pem into settings, pass root_ca_pem "
			"or set CONFIG_YNGEST_ROOT_PEM_FILE");
		yngest_deinit();
		return -EINVAL;
	}
	if (s_cfg.mqtt_endpoint == NULL || s_cfg.device_endpoint == NULL ||
	    yngest_uri_parse(s_cfg.mqtt_endpoint, &s_mqtt_uri) != 0) {
		LOG_ERR("no valid endpoints: write yngest_cfg/mqtt_uri (mqtts://) and "
			"yngest_cfg/device_uri (https://) or set them in Kconfig");
		yngest_deinit();
		return -EINVAL;
	}
	load_queue();
	load_refusal();
	if (yngest_refusal_new_cfg(&s_refusal, yngest_refusal_hash(s_cfg.claim_code))) {
		/* Refused before, and the provisioning now holds another claim code: start over as
		 * the new device. Readings of the refused device would land under the new device id:
		 * dropped. */
		LOG_WRN("new claim code: forgetting the refused identity and %u queued readings, "
			"enrolling again",
			(unsigned int)s_count);
		yngest_identity_erase();
		memset(&s_refusal, 0, sizeof(s_refusal));
		drop_queue();
		s_applied_version = -1;
		s_renew_req[0] = '\0';
		s_renew_fails = 0;
		s_recover_fails = 0;
	}
	if (s_refusal.refused && s_count > 0) {
		/* Queued before the device was refused (by firmware that kept them): never
		 * deliverable. */
		LOG_WRN("refused by yngest: %u queued readings dropped", (unsigned int)s_count);
		drop_queue();
	}
	s_enrolled = yngest_identity_load(&s_id) == 0;
	/* The recovery key is made once, on the first boot, and kept for the device's life. A
	 * device without one only loses the way back after an expired certificate. */
	yngest_recovery_key_ensure();
	s_initialised = true;
	LOG_INF("init, firmware %s, %s, %u readings queued", s_cfg.fw_version,
		s_enrolled ? s_id.device_id : "not enrolled yet", (unsigned int)s_count);
	if (s_refusal.refused) {
		LOG_WRN("yngest refuses this device (revoked or deleted): it connects only once every "
			"%u s. A new claim code, or \"yngest identity erase\", starts over",
			(unsigned int)yngest_refused_backoff_s(s_refusal.level));
	}
	return 0;
}

int yngest_on_event(yngest_event_cb_t cb, void *user_ctx)
{
	s_event_cb = cb;
	s_event_ctx = user_ctx;
	return 0;
}

bool yngest_refused(void)
{
	return s_refusal.refused != 0;
}

uint32_t yngest_refused_wait_s(void)
{
	if (!s_refusal.refused || !yngest_time_valid()) {
		return 0;
	}
	return (uint32_t)yngest_refusal_wait_s(&s_refusal, yngest_now_ms() / 1000);
}

int yngest_on_desired(yngest_desired_cb_t cb, void *user_ctx)
{
	s_desired_cb = cb;
	s_desired_ctx = user_ctx;
	return 0;
}

const char *yngest_device_id(void)
{
	return s_enrolled ? s_id.device_id : NULL;
}

size_t yngest_queued(void)
{
	return s_count;
}

/* ---------- time ---------- */

#if defined(CONFIG_YNGEST_SNTP)
/* One SNTP query. 0 when the clock was set. */
static int sntp_once(void)
{
	struct sntp_time ts;
	int err = sntp_simple(CONFIG_YNGEST_SNTP_SERVER, CONFIG_YNGEST_SNTP_TIMEOUT_MS, &ts);

	s_sntp_tried = true;
	s_sntp_try_uptime = k_uptime_get();
	if (err == 0) {
		uint32_t usec = (uint32_t)(((uint64_t)ts.fraction * 1000000ULL) >> 32);

		err = yngest_set_time((int64_t)ts.seconds, usec);
		if (err == 0) {
			s_sntp_done = true;
			s_sntp_uptime = k_uptime_get();
		}
	}
	return err;
}
#endif

static int sync_time(void)
{
#if defined(CONFIG_YNGEST_SNTP)
	/* Counted from the last try, not the last answer: a network that blocks NTP must not cost
	 * the SNTP timeout on every wake while the clock runs. */
	if (yngest_time_valid() && s_sntp_tried &&
	    k_uptime_get() - s_sntp_try_uptime < CONFIG_YNGEST_SNTP_INTERVAL_S * 1000LL) {
		return 0;
	}
	int err = sntp_once();

	if (err == 0) {
		return 0;
	}
	if (yngest_time_valid()) {
		/* The clock kept running since the last sync; a missed sync is tolerated. */
		LOG_WRN("SNTP did not answer (%d), using the running clock", err);
		return 0;
	}
	/* TLS cannot check certificate dates with a clock in 1970: refuse to connect. */
	LOG_ERR("clock not set and SNTP (%s) did not answer (%d): not connecting",
		CONFIG_YNGEST_SNTP_SERVER, err);
	return -ETIMEDOUT;
#else
	if (yngest_time_valid()) {
		return 0;
	}
	LOG_ERR("clock not set: the application must set the real-time clock before "
		"yngest_wake() when CONFIG_YNGEST_SNTP is off");
	return -EPERM;
#endif
}

/* A recovery request carries the time and yngest accepts it only within minutes of its own
 * clock: sync now unless that happened in the last few minutes. */
static int sync_time_now(void)
{
#if defined(CONFIG_YNGEST_SNTP)
	if (yngest_time_valid() && s_sntp_done &&
	    k_uptime_get() - s_sntp_uptime < RECOVER_SNTP_MAX_AGE_MS) {
		return 0;
	}
	return sntp_once();
#else
	/* The application owns the clock. */
	return yngest_time_valid() ? 0 : -EPERM;
#endif
}

/* ---------- TLS credentials ---------- */

static int cred_put(sec_tag_t tag, enum tls_credential_type type, const void *buf, size_t len)
{
	tls_credential_delete(tag, type);
	return tls_credential_add(tag, type, buf, len);
}

static int creds_register_root(void)
{
	/* PEM needs its terminating NUL. Both roots of the bundle are trusted. */
	return cred_put(YNGEST_TAG_ROOT, TLS_CREDENTIAL_CA_CERTIFICATE, s_cfg.root_ca_pem,
			strlen(s_cfg.root_ca_pem) + 1);
}

static int creds_register_device(void)
{
	int err;

	s_key_id = YNGEST_KEY_ID(s_id.key_slot);
	err = cred_put(YNGEST_TAG_DEVICE, TLS_CREDENTIAL_PUBLIC_CERTIFICATE, s_id.cert_pem,
		       strlen(s_id.cert_pem) + 1);

	if (err == 0) {
		/* Only the key id: the TLS stack signs through PSA, the key stays inside. */
		err = cred_put(YNGEST_TAG_DEVICE, TLS_CREDENTIAL_PRIVATE_KEY_PSA, &s_key_id,
			       sizeof(s_key_id));
	}
	s_creds_device = err == 0;
	return err;
}

/* ---------- MQTT ---------- */

static void topic(char *out, size_t len, const char *suffix)
{
	snprintf(out, len, "yngest/v1/%s/%s", s_id.device_id, suffix);
}

static uint16_t next_pkt_id(void)
{
	if (++s_pkt_id == 0) {
		s_pkt_id = 1;
	}
	return s_pkt_id;
}

static void read_delta(struct mqtt_client *c, const struct mqtt_publish_param *p)
{
	uint32_t len = p->message.payload.len;

	if (len >= sizeof(s_delta)) {
		/* Too large for the buffer: drain it, so the connection stays usable. */
		uint8_t sink[64];
		uint32_t left = len;

		LOG_WRN("delta of %u bytes is larger than CONFIG_YNGEST_DELTA_MAX, ignored",
			(unsigned int)len);
		while (left > 0) {
			int r = mqtt_read_publish_payload_blocking(c, sink, MIN(left, sizeof(sink)));

			if (r <= 0) {
				break;
			}
			left -= (uint32_t)r;
		}
	} else if (mqtt_readall_publish_payload(c, (uint8_t *)s_delta, len) == 0) {
		s_delta[len] = '\0';
		s_delta_len = len;
		s_delta_ready = true;
	}
	if (p->message.topic.qos == MQTT_QOS_1_AT_LEAST_ONCE) {
		const struct mqtt_puback_param ack = {.message_id = p->message_id};

		mqtt_publish_qos1_ack(c, &ack);
	}
}

static void on_mqtt(struct mqtt_client *c, const struct mqtt_evt *evt)
{
	switch (evt->type) {
	case MQTT_EVT_CONNACK:
		if (evt->result == 0) {
			s_connected = true;
		} else {
			int code = evt->param.connack.return_code;

			LOG_WRN("connection refused by the server (%d)", evt->result);
			/* 4 and 5: the certificate is not accepted. Another try in this wake cannot
			 * help. */
			if (code == MQTT_BAD_USER_NAME_OR_PASSWORD || code == MQTT_NOT_AUTHORIZED) {
				s_conn_refused = true;
				s_refused_code = code;
			}
			s_conn_failed = true;
		}
		break;
	case MQTT_EVT_DISCONNECT:
		s_connected = false;
		s_conn_failed = true;
		break;
	case MQTT_EVT_SUBACK:
		if (evt->param.suback.message_id == s_sub_id) {
			const struct mqtt_binstr *rc = &evt->param.suback.return_codes;

			s_sub_refused = evt->result != 0 ||
					(rc->len > 0 && rc->data != NULL && rc->data[0] >= 0x80);
			s_subscribed = true;
		}
		break;
	case MQTT_EVT_PUBACK:
		for (size_t i = 0; i < s_npending; i++) {
			if (s_pending[i] == evt->param.puback.message_id && evt->result == 0) {
				s_acked[i] = true;
			}
		}
		break;
	case MQTT_EVT_PUBLISH:
		/* Only twin/delta is subscribed. */
		read_delta(c, &evt->param.publish);
		break;
	default:
		break;
	}
}

static int sock_fd(void)
{
	return s_client.transport.tls.sock;
}

/* Run the client until cond() holds, the deadline passes or the connection drops. */
static int pump(int64_t deadline, bool (*cond)(void))
{
	while (!cond()) {
		if (!s_connected) {
			return -ENOTCONN;
		}
		int64_t left = deadline - k_uptime_get();

		if (left <= 0) {
			return -ETIMEDOUT;
		}
		int wait = (int)MIN(left, 250);
		int ka = mqtt_keepalive_time_left(&s_client);

		if (ka >= 0 && ka < wait) {
			wait = ka;
		}
		struct zsock_pollfd fds = {.fd = sock_fd(), .events = ZSOCK_POLLIN};
		int rc = zsock_poll(&fds, 1, wait);

		if (rc < 0) {
			mqtt_abort(&s_client);
			return -errno;
		}
		if (rc > 0 && (fds.revents & ZSOCK_POLLIN)) {
			rc = mqtt_input(&s_client);
			if (rc < 0) {
				mqtt_abort(&s_client);
				return rc;
			}
		}
		if (rc > 0 && (fds.revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL))) {
			mqtt_abort(&s_client);
			return -ENOTCONN;
		}
		rc = mqtt_live(&s_client);
		if (rc < 0 && rc != -EAGAIN) {
			mqtt_abort(&s_client);
			return rc;
		}
	}
	return 0;
}

static bool cond_connack(void)
{
	return s_connected || s_conn_failed;
}

static bool cond_subscribed(void)
{
	return s_subscribed;
}

static bool cond_delta(void)
{
	return s_delta_ready;
}

static bool all_acked(void)
{
	for (size_t i = 0; i < s_npending; i++) {
		if (!s_acked[i]) {
			return false;
		}
	}
	return true;
}

static bool is_acked(int id)
{
	for (size_t i = 0; i < s_npending; i++) {
		if (s_pending[i] == id) {
			return s_acked[i];
		}
	}
	return false;
}

static void mqtt_close(void)
{
	if (s_connected) {
		if (mqtt_disconnect(&s_client, NULL) != 0) {
			mqtt_abort(&s_client);
		}
	}
	s_connected = false;
}

static int resolve_broker(void)
{
	struct zsock_addrinfo hints = {
		.ai_family = NET_AF_UNSPEC,
		.ai_socktype = NET_SOCK_STREAM,
	};
	struct zsock_addrinfo *res = NULL;
	int err = zsock_getaddrinfo(s_mqtt_uri.host, s_mqtt_uri.port, &hints, &res);

	if (err != 0 || res == NULL) {
		LOG_WRN("cannot resolve %s (%d)", s_mqtt_uri.host, err);
		return -EHOSTUNREACH;
	}
	memset(&s_broker, 0, sizeof(s_broker));
	memcpy(&s_broker, res->ai_addr, MIN(res->ai_addrlen, sizeof(s_broker)));
	zsock_freeaddrinfo(res);
	return 0;
}

static int mqtt_connect_once(uint32_t wait_ms)
{
	static sec_tag_t tags[] = {YNGEST_TAG_ROOT, YNGEST_TAG_DEVICE};
	static struct mqtt_utf8 client_id;
	int err = resolve_broker();

	if (err != 0) {
		return err;
	}
	mqtt_client_init(&s_client);
	client_id.utf8 = (const uint8_t *)s_id.device_id;
	client_id.size = strlen(s_id.device_id);
	s_client.broker = &s_broker;
	s_client.evt_cb = on_mqtt;
	s_client.client_id = client_id; /* must equal the device id */
	s_client.protocol_version = MQTT_VERSION_3_1_1;
	s_client.clean_session = 1; /* sleeping devices ask for the delta themselves */
	s_client.keepalive = CONFIG_YNGEST_MQTT_KEEPALIVE_S;
	s_client.rx_buf = s_rx_buf;
	s_client.rx_buf_size = sizeof(s_rx_buf);
	s_client.tx_buf = s_tx_buf;
	s_client.tx_buf_size = sizeof(s_tx_buf);
	s_client.transport.type = MQTT_TRANSPORT_SECURE;

	struct mqtt_sec_config *tls = &s_client.transport.tls.config;

	tls->peer_verify = ZSOCK_TLS_PEER_VERIFY_REQUIRED;
	tls->cipher_list = NULL;
	tls->cipher_count = 0;
	tls->sec_tag_list = tags;
	tls->sec_tag_count = ARRAY_SIZE(tags);
	tls->hostname = s_mqtt_uri.host;
	tls->cert_nocopy = ZSOCK_TLS_CERT_NOCOPY_NONE;

	s_connected = false;
	s_conn_failed = false;
	s_conn_refused = false;
	/* TCP, TLS handshake with the device certificate, then CONNECT. */
	err = mqtt_connect(&s_client);
	if (err != 0) {
		LOG_WRN("connect to %s:%s failed (%d)", s_mqtt_uri.host, s_mqtt_uri.port, err);
		return err;
	}
	int64_t deadline = k_uptime_get() + wait_ms;

	while (!cond_connack() && k_uptime_get() < deadline) {
		struct zsock_pollfd fds = {.fd = sock_fd(), .events = ZSOCK_POLLIN};
		int rc = zsock_poll(&fds, 1, 250);

		if (rc < 0 || (rc > 0 && mqtt_input(&s_client) < 0)) {
			break;
		}
	}
	if (s_connected) {
		return 0;
	}
	mqtt_abort(&s_client);
	return s_conn_refused ? -EACCES : -ECONNREFUSED;
}

/* Exponential backoff with full jitter until the deadline, never a fixed interval. -EACCES at
 * once when the server refuses the certificate. */
static int mqtt_connect_backoff(int64_t deadline)
{
	for (uint32_t attempt = 0;; attempt++) {
		int64_t left = deadline - k_uptime_get();

		if (left <= 0) {
			return -ETIMEDOUT;
		}
		int err = mqtt_connect_once((uint32_t)MIN(left, CONNECT_STEP_MS));

		if (err == 0 || err == -EACCES) {
			return err;
		}
		uint32_t wait = yngest_backoff_ms(attempt, CONFIG_YNGEST_BACKOFF_BASE_MS,
						  CONFIG_YNGEST_BACKOFF_CAP_MS);

		left = deadline - k_uptime_get();
		if ((int64_t)wait >= left) {
			return -ETIMEDOUT;
		}
		LOG_WRN("connect failed, retry %u in %u ms", (unsigned int)(attempt + 1),
			(unsigned int)wait);
		k_msleep(wait);
	}
}

/* Publish with QoS 1. Tracked ids are waited for in flush. Returns the packet id. */
static int publish(const char *suffix, const char *data, bool track)
{
	char t[TOPIC_MAX];
	struct mqtt_publish_param p = {0};

	if (track && s_npending >= MAX_PENDING) {
		return -ENOMEM;
	}
	topic(t, sizeof(t), suffix);
	p.message.topic.topic.utf8 = (const uint8_t *)t;
	p.message.topic.topic.size = strlen(t);
	p.message.topic.qos = MQTT_QOS_1_AT_LEAST_ONCE;
	p.message.payload.data = (uint8_t *)data;
	p.message.payload.len = strlen(data);
	p.message_id = next_pkt_id();
	int err = mqtt_publish(&s_client, &p);

	if (err != 0) {
		return err;
	}
	if (track) {
		s_pending[s_npending] = p.message_id;
		s_acked[s_npending] = false;
		s_npending++;
	}
	return p.message_id;
}

/* ---------- renewal state in settings (survives a power loss) ---------- */

#define RENEW_NB    YNGEST_ID_PREFIX "renew_nb"
#define RECOVER_NB  YNGEST_ID_PREFIX "recov_nb"
#define RENEWED_FOR YNGEST_ID_PREFIX "renewed_for"

/* An earliest time (Unix seconds) kept in settings, 0 for any time. */
static int64_t not_before(const char *name)
{
	int64_t nb = 0;

	return yngest_store_get(name, &nb, sizeof(nb)) == sizeof(nb) ? nb : 0;
}

static void set_not_before(const char *name, int64_t nb)
{
	if (nb == 0) {
		yngest_store_delete(name);
	} else {
		yngest_store_set(name, &nb, sizeof(nb));
	}
}

/* The id of the last renew request this device handled, "" for none. A full twin answer after
 * a reboot repeats a request yngest has not removed yet; this keeps it from running twice. */
static void renewed_for(char *out, size_t len)
{
	ssize_t n = yngest_store_get(RENEWED_FOR, out, len - 1);

	out[n > 0 ? n : 0] = '\0';
}

/* Note an early renewal yngest asks for in this delta: desired.renew_request, or the older
 * renew_early as a request whose id is the twin version. One renewal per id. */
static void take_renew_request(const char *desired, size_t len, int64_t version)
{
	char id[YNGEST_RENEW_ID_MAX + 1];
	char done[YNGEST_RENEW_ID_MAX + 1];

	if (yngest_renew_request_id(desired, len, version, id, sizeof(id)) != 0) {
		return;
	}
	renewed_for(done, sizeof(done));
	if (strcmp(id, done) == 0 || strcmp(id, s_renew_req) == 0) {
		return;
	}
	LOG_INF("yngest asks for an early renewal (request %s)", id);
	strcpy(s_renew_req, id);
}

static int64_t now_s(void)
{
	return yngest_now_ms() / 1000;
}

/* The certificate has passed its end date on the device's clock. */
static bool cert_expired(void)
{
	return s_enrolled && yngest_time_valid() && s_id.not_after > 0 &&
	       now_s() >= s_id.not_after;
}

/* Renew the certificate with a new key. A failure is never fatal: the current certificate
 * stays valid until its end date, and a later wake tries again after a backoff with jitter.
 * Never two renewals within 24 hours, also across a power loss (the time is in settings). */
static void try_renew(const char *reason)
{
	int64_t now = now_s();
	int64_t nb = not_before(RENEW_NB);

	if (now < nb) {
		LOG_INF("renewal (%s) waits %lld s", reason, (long long)(nb - now));
		return;
	}
	/* The renewal authenticates with the current certificate. */
	if (!s_creds_device && creds_register_device() != 0) {
		LOG_WRN("renewal (%s): cannot register the current certificate", reason);
		return;
	}
	LOG_INF("renewing the certificate (%s)", reason);
	uint32_t retry_after_s = 0;
	int err = yngest_identity_renew(&s_id, s_cfg.device_endpoint, &retry_after_s);

	now = now_s();
	if (err == 0 || err == -EALREADY) {
		/* Renewed, or yngest says there is nothing to renew: either way the request is
		 * done. */
		if (s_renew_req[0] != '\0') {
			yngest_store_set(RENEWED_FOR, s_renew_req, strlen(s_renew_req));
			s_renew_req[0] = '\0';
		}
		s_renew_fails = 0;
		if (err == 0) {
			set_not_before(RENEW_NB, now + RENEW_MIN_INTERVAL_S);
			s_creds_device = false; /* the next connection uses the new certificate */
		}
		return;
	}
	if (err == -EAGAIN) {
		/* Renewed less than 24 hours ago on yngest's clock: wait as long as it says. */
		set_not_before(RENEW_NB,
			       now + (retry_after_s > 0 ? retry_after_s : RENEW_MIN_INTERVAL_S));
		return;
	}
	uint32_t wait_s = yngest_backoff_ms(MIN(s_renew_fails, 16), 60 * 1000,
					    RENEW_MIN_INTERVAL_S * 1000U) / 1000;

	s_renew_fails++;
	set_not_before(RENEW_NB, now + wait_s);
	LOG_WRN("renewal failed (%d), the current certificate stays in use; next try in %u s at "
		"the earliest",
		err, (unsigned int)wait_s);
}

/* The certificate expired while the device was off: get a new one with the recovery key,
 * before connecting. 0 when the device has a valid certificate afterwards (recovered, or
 * yngest says the old one is still valid). A refused or failed recovery is retried on a later
 * wake after a backoff with jitter (10 minutes up to a day), kept in settings. A recovery
 * whose answer was lost is simply repeated: yngest accepts that for 24 hours. */
static int try_recover(void)
{
	int64_t now = now_s();
	int64_t nb = not_before(RECOVER_NB);

	if (now < nb) {
		LOG_WRN("certificate expired; next recovery attempt in %lld s",
			(long long)(nb - now));
		return -EAGAIN;
	}
	if (sync_time_now() != 0) {
		LOG_WRN("certificate expired, but SNTP did not answer: recovery needs the exact "
			"time, retried on the next wake");
		return -ETIMEDOUT;
	}
	if (!cert_expired()) {
		return 0; /* the clock was ahead: the certificate is still valid */
	}
	LOG_INF("certificate expired, recovering with the recovery key");
	uint32_t retry_after_s = 0;
	int err = yngest_identity_recover(&s_id, s_cfg.device_endpoint, &retry_after_s);

	now = now_s();
	if (err == 0 || err == -EALREADY) {
		s_recover_fails = 0;
		set_not_before(RECOVER_NB, 0);
		if (err == 0) {
			s_creds_device = false;
		}
		return 0;
	}
	if (err == -EAGAIN) {
		set_not_before(RECOVER_NB,
			       now + (retry_after_s > 0 ? retry_after_s : RENEW_MIN_INTERVAL_S));
		return err;
	}
	uint32_t wait_s = yngest_backoff_ms(MIN(s_recover_fails, 16), 600 * 1000,
					    RENEW_MIN_INTERVAL_S * 1000U) / 1000;

	s_recover_fails++;
	set_not_before(RECOVER_NB, now + wait_s);
	LOG_WRN("recovery failed (%d); next try in %u s at the earliest. A device that is revoked "
		"or lost its recovery key needs a new claim code",
		err, (unsigned int)wait_s);
	return err;
}

/* ---------- posture and hardware ---------- */

static int append(char *buf, size_t len, size_t *n, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	int r = vsnprintf(buf + *n, len - *n, fmt, ap);

	va_end(ap);
	if (r < 0 || (size_t)r >= len - *n) {
		return -ENOMEM;
	}
	*n += (size_t)r;
	return 0;
}

static int build_reported(char *buf, size_t len)
{
	char fw[72];
	size_t n = 0;
	int err;

	if (yngest_json_escape(s_cfg.fw_version, fw, sizeof(fw)) < 0) {
		return -EINVAL;
	}
	err = append(buf, len, &n, "{\"applied_version\":%" PRId64 ",\"firmware\":{\"version\":\"%s\"}",
		     s_applied_version, fw);
	/* Posture: what this build can say about itself. Secure boot and flash protection
	 * depend on the bootloader and the board and are not claimed here. */
	err = err ?: append(buf, len, &n,
			    ",\"posture\":{\"key_storage\":\"other\",\"key_backend\":\"%s\","
			    "\"key_exportable\":false,\"sdk_version\":\"%s\",\"rtos\":\"zephyr\","
			    "\"zephyr_version\":\"%s\"}",
			    IS_ENABLED(CONFIG_BUILD_WITH_TFM) ? "psa_tfm" : "psa_secure_storage",
			    YNGEST_SDK_VERSION, KERNEL_VERSION_STRING);
	err = err ?: append(buf, len, &n, ",\"hardware\":{\"chip\":\"%s\"", CONFIG_SOC);
#if DT_HAS_CHOSEN(zephyr_flash) && DT_NODE_HAS_PROP(DT_CHOSEN(zephyr_flash), reg)
	if (DT_REG_SIZE(DT_CHOSEN(zephyr_flash)) >= 1024 * 1024) {
		err = err ?: append(buf, len, &n, ",\"flash_mb\":%u",
				    (unsigned int)(DT_REG_SIZE(DT_CHOSEN(zephyr_flash)) /
						   (1024 * 1024)));
	}
#endif
	if (CONFIG_YNGEST_BOARD[0] != '\0') {
		err = err ?: append(buf, len, &n, ",\"board\":\"%s\"", CONFIG_YNGEST_BOARD);
	}
	err = err ?: append(buf, len, &n, "}");
	/* The interval the app last reported through yngest_report(), else the configured one. */
	if (s_cfg.wake_interval_s > 0) {
		err = err ?: append(buf, len, &n, ",\"wake_interval_s\":%u",
				    (unsigned int)s_cfg.wake_interval_s);
	}
	/* The last renew request this device handled: yngest removes the request when it sees
	 * it. */
	char done[YNGEST_RENEW_ID_MAX + 1];
	char done_esc[2 * YNGEST_RENEW_ID_MAX + 8];

	renewed_for(done, sizeof(done));
	if (done[0] != '\0' && yngest_json_escape(done, done_esc, sizeof(done_esc)) >= 0) {
		err = err ?: append(buf, len, &n, ",\"renewed_for\":\"%s\"", done_esc);
	}
	err = err ?: append(buf, len, &n, "}");
	return err;
}

/* ---------- wake ---------- */

static int twin_sync(int64_t deadline)
{
	char t[TOPIC_MAX];
	struct mqtt_topic sub = {.qos = MQTT_QOS_1_AT_LEAST_ONCE};
	struct mqtt_subscription_list list = {.list = &sub, .list_count = 1};
	int err;

	topic(t, sizeof(t), "twin/delta");
	sub.topic.utf8 = (const uint8_t *)t;
	sub.topic.size = strlen(t);
	s_subscribed = false;
	s_sub_refused = false;
	s_delta_ready = false;
	s_sub_id = next_pkt_id();
	list.message_id = s_sub_id;
	err = mqtt_subscribe(&s_client, &list);
	if (err != 0) {
		return err;
	}
	err = pump(deadline, cond_subscribed);
	if (err != 0) {
		return err;
	}
	if (s_sub_refused) {
		LOG_ERR("subscription to the twin delta refused");
		return -EACCES;
	}
	/* Ask for the delta: a clean session gets nothing unasked. The first request after boot
	 * asks for every desired key: the app kept nothing it applied before the boot, while
	 * reported in yngest still shows the old values. Between wakes the module keeps running
	 * (k_sleep), so later wakes ask for the delta only. */
	if (s_applied_version < 0) {
		LOG_INF("first wake after boot: asking for the full desired state");
	}
	err = publish("twin/get", s_applied_version < 0 ? "{\"full\":true}" : "", false);
	if (err < 0) {
		return err;
	}
	err = pump(deadline, cond_delta);
	if (err != 0) {
		LOG_WRN("no twin delta before the timeout (%d)", err);
		return err;
	}

	const char *v;
	size_t vl;
	int64_t version;

	if (!yngest_json_is_object(s_delta, s_delta_len) ||
	    yngest_json_member(s_delta, s_delta_len, "version", &v, &vl) != 0 ||
	    yngest_json_int64(v, vl, &version) != 0) {
		return -EBADMSG;
	}
	if (yngest_json_member(s_delta, s_delta_len, "desired", &v, &vl) == 0 &&
	    yngest_json_is_object(v, vl)) {
		/* renew_request is yngest's own request, for example when an issuing CA moves.
		 * The renewal runs after the disconnect, so two TLS sessions never run at once. */
		take_renew_request(v, vl, version);
		/* Hand over the desired object alone, NUL-terminated, in place. */
		memmove(s_delta, v, vl);
		s_delta[vl] = '\0';
		s_delta_len = vl;
		const char *in = s_delta + 1;

		while (*in == ' ' || *in == '\n' || *in == '\r' || *in == '\t') {
			in++;
		}
		if (*in != '}' && s_desired_cb != NULL) {
			s_desired_cb(s_delta, s_desired_ctx);
		}
	}
	s_applied_version = version;

	static char rep[REPORT_MAX];

	err = build_reported(rep, sizeof(rep));
	if (err != 0) {
		return err;
	}
	err = publish("twin/reported", rep, true);
	return err < 0 ? err : 0;
}

/* The server refused the certificate (CONNACK 4 or 5) after a successful enrolment: no more
 * tries in this wake. A second refusal in a row tries the recovery key once; if yngest refuses
 * that too, the device enters the refused state and connects only once an hour, then up to once
 * a day. A recovery that never got yngest's answer (no DNS, no network, a server error) keeps
 * the readings and is tried again after the next refusal. 0 only when a recovered certificate
 * connected. */
static int on_refused(int64_t deadline)
{
	uint32_t cfg = yngest_refusal_hash(s_cfg.claim_code);
	yngest_refusal_step_t step =
		yngest_refusal_on_refused(&s_refusal, now_s(), cfg, sys_rand32_get());

	save_refusal();
	if (step == YNGEST_REFUSAL_NEXT_WAKE) {
		LOG_WRN("yngest refused the certificate of %s (%d): no more tries in this wake. Is "
			"the device revoked or deleted?",
			s_id.device_id, s_refused_code);
		return -EACCES;
	}
	if (step == YNGEST_REFUSAL_RECOVER) {
		uint32_t retry_after_s = 0;

		LOG_WRN("refused twice in a row: trying the recovery key once");
		int rerr = sync_time_now() == 0
				   ? yngest_identity_recover(&s_id, s_cfg.device_endpoint,
							     &retry_after_s)
				   : -ETIMEDOUT;

		if (rerr == 0) {
			yngest_refusal_on_recovered(&s_refusal);
			save_refusal();
			s_creds_device = false;
			int err = creds_register_device();

			err = err ?: mqtt_connect_backoff(deadline);
			if (err == -EACCES) {
				/* the first refusal of the new certificate */
				return on_refused(deadline);
			}
			if (err == 0 && yngest_refusal_on_accepted(&s_refusal)) {
				save_refusal();
			}
			return err;
		}
		bool refused = yngest_refusal_on_recover_failed(&s_refusal, rerr, now_s(), cfg,
								sys_rand32_get());

		save_refusal();
		if (!refused) {
			/* No answer from yngest (DNS, network, server error, rate limit): not a
			 * refusal. The readings stay for the next wake. */
			LOG_WRN("recovery did not reach yngest's verdict (%d): %u readings stay "
				"queued, the recovery is tried again after the next refusal",
				rerr, (unsigned int)s_count);
			return -EACCES;
		}
	}
	/* Readings of a refused device could never be delivered under its id: dropped, and
	 * yngest_send() queues no new ones until the state ends. */
	unsigned int dropped = (unsigned int)s_count;

	drop_queue();
	LOG_ERR("yngest refuses %s (revoked or deleted): %u queued readings dropped and no new ones "
		"queued, next connection attempt in %lld s. A new claim code, or \"yngest identity "
		"erase\", starts over",
		s_id.device_id, dropped, (long long)yngest_refusal_wait_s(&s_refusal, now_s()));
	return -EACCES;
}

static int wake(uint32_t timeout_ms);

int yngest_wake(uint32_t timeout_ms)
{
	if (!s_initialised) {
		return -EPERM;
	}
	int err = wake(timeout_ms);

	if (err == -EACCES && s_refusal.refused && s_event_cb != NULL) {
		s_event_cb(YNGEST_EVENT_REFUSED, s_event_ctx);
	}
	return err;
}

static int wake(uint32_t timeout_ms)
{
	mqtt_close(); /* a connection left open by an earlier wake */
	int err = sync_time();

	if (err != 0) {
		return err;
	}
	/* Deadlines run on the monotonic clock, so a clock step from SNTP cannot cut them. */
	int64_t deadline = k_uptime_get() + timeout_ms;
	/* Refused by yngest: no connection, no renewal, no recovery until the backoff has passed. */
	int64_t wait_s = yngest_refusal_wait_s(&s_refusal, now_s());

	if (wait_s > 0) {
		LOG_WRN("refused by yngest: next connection attempt in %lld s", (long long)wait_s);
		return -EACCES;
	}

	err = creds_register_root();
	if (err != 0) {
		LOG_ERR("cannot register the device root (%d)", err);
		return err;
	}
	if (!s_enrolled) {
		err = yngest_identity_enroll(&s_id, s_cfg.device_endpoint, s_cfg.claim_code);
		if (err != 0) {
			return err;
		}
		s_enrolled = true;
		s_creds_device = false;
	}
	/* An expired certificate cannot connect or renew: recover it first. */
	if (cert_expired()) {
		err = try_recover();
		if (err != 0) {
			return err;
		}
		deadline = k_uptime_get() + timeout_ms;
	}
	/* Renew before connecting, over HTTPS, so this wake already uses the new certificate. */
	if (yngest_cert_renewal_due()) {
		try_renew("inside the renewal window");
	} else if (s_renew_req[0] != '\0') {
		try_renew("requested by yngest");
	}
	if (!s_creds_device) {
		err = creds_register_device();
		if (err != 0) {
			LOG_ERR("cannot register the device certificate (%d)", err);
			return err;
		}
	}
	s_npending = 0;
	err = mqtt_connect_backoff(deadline);
	if (err == -EACCES) {
		err = on_refused(deadline);
		if (err != 0) {
			return err;
		}
	} else if (err != 0) {
		LOG_WRN("not connected before the timeout");
		return err;
	} else if (yngest_refusal_on_accepted(&s_refusal)) {
		LOG_INF("yngest accepts this device again");
		save_refusal();
	}
	err = twin_sync(deadline);
	if (err != 0) {
		mqtt_close();
	}
	return err;
}

int yngest_report(const char *reported_json)
{
	if (reported_json == NULL || !yngest_json_is_object(reported_json, strlen(reported_json))) {
		return -EINVAL;
	}
	if (!s_initialised || !s_connected) {
		return -EPERM;
	}
	int id = publish("twin/reported", reported_json, true);

	if (id >= 0) {
		/* The app owns the wake interval it reports: adopt it, so the SDK's own report on
		 * later wakes says the same and never overwrites it with the configured value. */
		int64_t wi;

		if (yngest_json_get_int(reported_json, "wake_interval_s", &wi) == 0 && wi > 0 &&
		    wi <= UINT32_MAX) {
			s_cfg.wake_interval_s = (uint32_t)wi;
		}
	}
	return id < 0 ? id : 0;
}

int yngest_send(const char *payload_json)
{
	if (!s_initialised) {
		return -EPERM;
	}
	if (payload_json == NULL) {
		return -EINVAL;
	}
	size_t len = strlen(payload_json);

	if (len >= CONFIG_YNGEST_QUEUE_PAYLOAD_MAX) {
		LOG_ERR("reading larger than CONFIG_YNGEST_QUEUE_PAYLOAD_MAX (%d bytes)",
			CONFIG_YNGEST_QUEUE_PAYLOAD_MAX);
		return -EMSGSIZE;
	}
	if (!yngest_json_valid(payload_json, len)) {
		return -EINVAL;
	}
	if (s_refusal.refused) {
		/* It could never be delivered under this device id. */
		LOG_WRN("refused by yngest: reading not queued");
		return -EACCES;
	}
	if (!yngest_time_valid()) {
		LOG_ERR("clock not set, call yngest_wake() first so the reading gets a real time");
		return -EPERM;
	}
	bool rewrite_all = false;

	if (s_count == CONFIG_YNGEST_QUEUE_DEPTH) {
		/* Full: drop the oldest so the newest data survives. */
		LOG_WRN("queue full, oldest reading dropped");
		memmove(&s_q[0], &s_q[1], sizeof(entry_t) * (CONFIG_YNGEST_QUEUE_DEPTH - 1));
		s_count--;
		rewrite_all = true;
	}
	entry_t *e = &s_q[s_count];
	int err = next_msg_id(&e->msg_id);

	if (err != 0) {
		return err;
	}
	e->ts_ms = yngest_now_ms();
	memcpy(e->payload, payload_json, len + 1);
	s_count++;
	for (uint32_t i = rewrite_all ? 0 : s_count - 1; i < s_count; i++) {
		err = persist_slot(i);
		if (err != 0) {
			LOG_WRN("reading kept in RAM only, flash write failed (%d)", err);
			return 0;
		}
	}
	persist_count();
	return 0;
}

int yngest_flush_and_disconnect(uint32_t timeout_ms)
{
	if (!s_initialised) {
		return -EPERM;
	}
	int64_t deadline = k_uptime_get() + timeout_ms;
	int res = 0;
	int ids[CONFIG_YNGEST_QUEUE_DEPTH];
	uint32_t n = s_count;
	char fw[72];

	if (!s_connected) {
		return -EPERM;
	}
	yngest_json_escape(s_cfg.fw_version, fw, sizeof(fw));
	for (uint32_t i = 0; i < n; i++) {
		char ts[32];

		yngest_format_time(s_q[i].ts_ms, ts, sizeof(ts));
		snprintf(s_msg, sizeof(s_msg),
			 "{\"msg_id\":\"%" PRIu64 "\",\"ts\":\"%s\",\"fw\":\"%s\",\"payload\":%s}",
			 s_q[i].msg_id, ts, fw, s_q[i].payload);
		ids[i] = publish("up", s_msg, true);
	}
	pump(deadline, all_acked);

	/* Keep what was not acknowledged for the next wake, in order. */
	uint32_t kept = 0;

	for (uint32_t i = 0; i < n; i++) {
		if (ids[i] > 0 && is_acked(ids[i])) {
			continue;
		}
		if (kept != i) {
			s_q[kept] = s_q[i];
		}
		kept++;
	}
	if (kept != n) {
		for (uint32_t i = 0; i < kept; i++) {
			persist_slot(i);
		}
		s_count = kept;
		persist_count();
	}
	if (kept > 0 || !all_acked()) {
		LOG_WRN("%u readings not acknowledged, kept for the next wake", (unsigned int)kept);
		res = -ETIMEDOUT;
	} else {
		LOG_INF("%u readings sent and acknowledged", (unsigned int)n);
	}
	mqtt_close();
	/* A renew request arrived with this wake's delta: renew now, after the MQTT session is
	 * closed. The next wake connects with the new certificate and reports renewed_for. */
	if (s_renew_req[0] != '\0' && s_enrolled && yngest_time_valid() && !cert_expired()) {
		try_renew("requested by yngest");
	}
	return res;
}

bool yngest_cert_renewal_due(void)
{
	if (!s_enrolled || !yngest_time_valid()) {
		return false;
	}
	return yngest_renewal_due_at(yngest_now_ms() / 1000, s_id.not_after, s_id.window_opens);
}

void yngest_deinit(void)
{
	mqtt_close();
	if (s_creds_device) {
		tls_credential_delete(YNGEST_TAG_DEVICE, TLS_CREDENTIAL_PUBLIC_CERTIFICATE);
		tls_credential_delete(YNGEST_TAG_DEVICE, TLS_CREDENTIAL_PRIVATE_KEY_PSA);
		s_creds_device = false;
	}
	tls_credential_delete(YNGEST_TAG_ROOT, TLS_CREDENTIAL_CA_CERTIFICATE);
	yngest_identity_free(&s_id);
	for (size_t i = 0; i < ARRAY_SIZE(s_owned); i++) {
		k_free(s_owned[i]);
		s_owned[i] = NULL;
	}
	memset(&s_cfg, 0, sizeof(s_cfg));
	s_event_cb = NULL;
	s_event_ctx = NULL;
	s_enrolled = false;
	s_initialised = false;
}

const yngest_identity_t *yngest_identity_current(void)
{
	return s_initialised && s_enrolled ? &s_id : NULL;
}

/* For the shell: forget the identity, the next wake enrols again. */
int yngest_forget_identity(void)
{
	yngest_deinit();
	memset(&s_refusal, 0, sizeof(s_refusal));
	return yngest_identity_erase();
}
