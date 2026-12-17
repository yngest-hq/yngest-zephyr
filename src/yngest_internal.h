/*
 * yngest Zephyr module, internal helpers
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef YNGEST_INTERNAL_H_
#define YNGEST_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <psa/crypto.h>

#include <yngest.h>

/* Earliest plausible wall clock: 2026-01-01T00:00:00Z. Earlier means the clock is not set. */
#define YNGEST_MIN_VALID_TIME 1767225600LL

#define YNGEST_TAG_ROOT   CONFIG_YNGEST_SEC_TAG_BASE
#define YNGEST_TAG_DEVICE (CONFIG_YNGEST_SEC_TAG_BASE + 1)

/* Settings subtrees. Provisioning, identity and state live apart, so writing new provisioning
 * values never touches the device certificate or the queue. */
#define YNGEST_CFG_PREFIX "yngest_cfg/"
#define YNGEST_ID_PREFIX  "yngest_id/"
#define YNGEST_ST_PREFIX  "yngest_st/"

/* PSA key ids. The operational key lives in one of two slots: a renewal makes the new key in
 * the other slot and switches only once the new certificate is stored, so a power loss never
 * leaves a certificate without its key. The recovery key is made once and kept for life. */
#define YNGEST_KEY_ID(slot)    ((psa_key_id_t)(CONFIG_YNGEST_KEY_ID + (slot)))
#define YNGEST_RECOVERY_KEY_ID ((psa_key_id_t)(CONFIG_YNGEST_KEY_ID + 2))

/* renew_request ids are at most 64 characters (twin contract). */
#define YNGEST_RENEW_ID_MAX 64

/* Identity: the key stays in PSA, the rest is kept in settings. */
typedef struct {
	char device_id[40];
	char project_id[40];
	char *cert_pem; /* heap, NUL-terminated */
	int64_t not_after;
	int64_t window_opens;
	uint8_t key_slot; /* the operational key is YNGEST_KEY_ID(key_slot) */
} yngest_identity_t;

/* ---------- store (Zephyr settings) ---------- */

int yngest_store_init(void);
/* Read a value. Returns its length, or a negative errno (-ENOENT if absent). */
ssize_t yngest_store_get(const char *name, void *buf, size_t len);
/* Read a string into a fresh heap buffer (NUL-terminated). */
int yngest_store_get_str_alloc(const char *name, char **out);
int yngest_store_set(const char *name, const void *buf, size_t len);
int yngest_store_delete(const char *name);

/* ---------- identity ---------- */

int yngest_identity_load(yngest_identity_t *id);
int yngest_identity_enroll(yngest_identity_t *id, const char *device_endpoint,
			   const char *claim_code);
void yngest_identity_free(yngest_identity_t *id);
/* Delete key and certificate, and the renewal and refusal state. The next wake enrols again
 * with a new claim code. The recovery key stays: it belongs to the device, not to one
 * enrolment. */
int yngest_identity_erase(void);
/* Renew with a new key, authenticated over mutual TLS with the current certificate: the
 * credentials under YNGEST_TAG_DEVICE must hold it. -EALREADY when yngest says the window is
 * not open and there is no open request, -EAGAIN when the device renewed less than 24 hours
 * ago (*retry_after_s says when to try again, 0 if unknown). On success id holds the new
 * certificate and key slot, already stored; on failure id is unchanged. */
int yngest_identity_renew(yngest_identity_t *id, const char *device_endpoint,
			  uint32_t *retry_after_s);
/* After the certificate expired: a new key and certificate, the request signed with the
 * recovery key, without a client certificate. -EALREADY when yngest says the certificate is
 * still valid, -EAGAIN after three recoveries in 24 hours (*retry_after_s), -EACCES when
 * refused (wrong key, clock, revoked). On success id holds the new certificate, already
 * stored; on failure id is unchanged. */
int yngest_identity_recover(yngest_identity_t *id, const char *device_endpoint,
			    uint32_t *retry_after_s);
/* Make the recovery key on the first boot and keep it for the device's life (never rotated).
 * 0 when the device has one. */
int yngest_recovery_key_ensure(void);
/* Close everything, then erase the identity (shell command "yngest identity erase"). */
int yngest_forget_identity(void);
/* The identity loaded by yngest_init(), NULL when not enrolled or not initialised. */
const yngest_identity_t *yngest_identity_current(void);

/* ---------- CSR ---------- */

/* Build a PEM certificate request for the PSA key. Returns the PEM length or a negative errno. */
int yngest_csr_pem(psa_key_id_t key, char *pem, size_t pem_len);
/* DER ECDSA-Sig-Value from the raw r||s PSA signature. Returns the length. */
size_t yngest_der_ecdsa_sig(const uint8_t rs[64], uint8_t out[72]);
/* Standard base64 without line breaks. Returns the length, or -ENOMEM. */
int yngest_base64(const uint8_t *in, size_t len, char *out, size_t out_len);
/* The public part of a P-256 PSA key as a PEM "PUBLIC KEY". Returns the length. */
int yngest_pubkey_pem(psa_key_id_t key, char *pem, size_t pem_len);
/* The text a recovery request signs:
 * "yngest-recover-v1\n{device_id}\n{ts}\n{sha256 of csr_pem, lowercase hex}". */
int yngest_recovery_text(const char *device_id, const char *ts, const char *csr_pem, char *out,
			 size_t out_len);
/* Sign that text with key: ECDSA P-256 SHA-256, DER, base64. Returns the base64 length. */
int yngest_recovery_sign(psa_key_id_t key, const char *device_id, const char *ts,
			 const char *csr_pem, char *sig_b64, size_t sig_b64_len);

/* ---------- HTTPS for the device endpoint ---------- */

/* POST a JSON body, with the device certificate (YNGEST_TAG_DEVICE) when mtls is set. resp is
 * NUL-terminated. *retry_after_s, when not NULL, gets the Retry-After header in seconds (0
 * without one). Returns the HTTP status or a negative errno. */
int yngest_https_post_json(const char *base_uri, const char *path, const char *body, bool mtls,
			   char *resp, size_t resp_len, uint32_t *retry_after_s);

/* ---------- URIs ---------- */

typedef struct {
	char host[96];
	char port[8];
	const char *path; /* points into the URI, "" if none */
	bool tls;
} yngest_uri_t;

int yngest_uri_parse(const char *uri, yngest_uri_t *out);

/* ---------- JSON ---------- */

bool yngest_json_valid(const char *s, size_t len);
bool yngest_json_is_object(const char *s, size_t len);
/* Find a top-level member of an object. The value span is returned raw. */
int yngest_json_member(const char *obj, size_t len, const char *key, const char **val,
		       size_t *val_len);
/* Unescape a JSON string value into out. Returns the length or a negative errno. */
int yngest_json_string(const char *val, size_t val_len, char *out, size_t out_len);
int yngest_json_int64(const char *val, size_t val_len, int64_t *out);
/* Escape a C string for use inside JSON quotes. Returns the length or -ENOMEM. */
int yngest_json_escape(const char *in, char *out, size_t out_len);
/* The early renewal a desired object asks for: the id of renew_request, or for the older
 * renew_early the twin version. out needs YNGEST_RENEW_ID_MAX + 1 bytes. 0, or -ENOENT. */
int yngest_renew_request_id(const char *desired, size_t len, int64_t version, char *out,
			    size_t out_len);

/* ---------- time and backoff ---------- */

/* Parse an RFC 3339 UTC time ("2027-11-25T10:00:00Z", fractions ignored). -1 on error. */
int64_t yngest_parse_time(const char *s);
/* Format a UTC time with milliseconds. */
void yngest_format_time(int64_t ms, char *out, size_t len);
bool yngest_time_valid(void);
/* Wall clock in milliseconds since 1970. */
int64_t yngest_now_ms(void);
int yngest_set_time(int64_t sec, uint32_t usec);
/* Full jitter: a random wait between 0 and min(cap, base * 2^attempt) milliseconds. */
uint32_t yngest_backoff_ms(uint32_t attempt, uint32_t base_ms, uint32_t cap_ms);
/* The renewal window rule: from window_opens, or at the latest four weeks before not_after. */
bool yngest_renewal_due_at(int64_t now, int64_t not_after, int64_t window_opens);

/* ---------- refused by yngest (yngest_refusal.c) ---------- */

#define YNGEST_REFUSED_BACKOFF_MIN_S 3600U
#define YNGEST_REFUSED_BACKOFF_MAX_S (24U * 3600U)

/* Kept in settings, so a reboot or power loss does not reset it. */
typedef struct {
	uint8_t refusals;       /* refused connections in a row since the last accepted one */
	uint8_t refused;        /* in the refused state */
	uint8_t level;          /* backoff doublings in the refused state */
	uint8_t recovery_tried; /* the one recovery attempt is used up */
	uint32_t cfg_hash;      /* the claim code the device had when it was refused */
	int64_t not_before;     /* Unix seconds: in the refused state, no connection before */
} yngest_refusal_t;

typedef enum {
	YNGEST_REFUSAL_NEXT_WAKE = 0, /* first refusal: no more tries in this wake */
	YNGEST_REFUSAL_RECOVER,       /* second in a row: try the recovery key once */
	YNGEST_REFUSAL_REFUSED,       /* in the refused state: back off */
} yngest_refusal_step_t;

/* 1 hour, doubling per level, at most 24 hours. */
uint32_t yngest_refused_backoff_s(uint32_t level);
/* A connection was refused (CONNACK 4 or 5). rnd is any random number, for the jitter. */
yngest_refusal_step_t yngest_refusal_on_refused(yngest_refusal_t *r, int64_t now, uint32_t cfg_hash,
						uint32_t rnd);
/* The recovery did not help: enter the refused state. */
void yngest_refusal_enter(yngest_refusal_t *r, int64_t now, uint32_t cfg_hash, uint32_t rnd);
/* The recovery after a second refusal failed with err (a negative errno). Enters the refused
 * state and returns true only when yngest refused the recovery (-EACCES) or the device has no
 * usable recovery key (-ENOENT); otherwise frees the recovery attempt for the next refusal. */
bool yngest_refusal_on_recover_failed(yngest_refusal_t *r, int err, int64_t now, uint32_t cfg_hash,
				      uint32_t rnd);
/* The recovery gave the device a new certificate. */
void yngest_refusal_on_recovered(yngest_refusal_t *r);
/* A connection was accepted: everything is forgotten. True when something changed. */
bool yngest_refusal_on_accepted(yngest_refusal_t *r);
/* Seconds until the next connection attempt, 0 when one may run now. */
int64_t yngest_refusal_wait_s(const yngest_refusal_t *r, int64_t now);
/* True in the refused state when the provisioning now holds another claim code. */
bool yngest_refusal_new_cfg(const yngest_refusal_t *r, uint32_t cfg_hash);
uint32_t yngest_refusal_hash(const char *claim_code);

#endif /* YNGEST_INTERNAL_H_ */
