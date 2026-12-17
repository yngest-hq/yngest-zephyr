/*
 * yngest Zephyr module: device identity.
 * The key is made by PSA Crypto on the chip, is not exportable and never leaves PSA.
 * Only a CSR goes to the server. TLS signs through the PSA key id.
 * A renewal makes a new key every time. A second key, the recovery key, is made at first boot
 * and kept for the device's life. It signs only recovery requests, when the certificate
 * expired while the device was off.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/client.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>

#include "yngest_internal.h"

LOG_MODULE_DECLARE(yngest, CONFIG_YNGEST_LOG_LEVEL);

#define PEM_MAX   640
#define ESC_MAX   (PEM_MAX + 64)
#define BODY_MAX  1536
#define RESP_MAX  6144
#define HTTP_TIMEOUT_MS 15000

/* ---------- persistent identity ---------- */

static int load_i64(const char *name, int64_t *v)
{
	return yngest_store_get(name, v, sizeof(*v)) == sizeof(*v) ? 0 : -ENOENT;
}

static uint8_t load_u8(const char *name)
{
	uint8_t v = 0;

	return yngest_store_get(name, &v, sizeof(v)) == sizeof(v) ? v : 0;
}

static bool key_exists(psa_key_id_t key)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	bool ok = psa_get_key_attributes(key, &attr) == PSA_SUCCESS;

	psa_reset_key_attributes(&attr);
	return ok;
}

static void destroy_key(psa_key_id_t key)
{
	psa_destroy_key(key);
}

/* A renewed or recovered certificate is first written as one staged set ("*_new"), then
 * copied over the current one. If power fails in between, the next load finishes the copy, so
 * the certificate in use always matches the key slot in use. */
static void finish_staged(void)
{
	char *cert = NULL;
	int64_t na, wo;
	uint8_t slot;

	if (load_u8(YNGEST_ID_PREFIX "staged") != 1) {
		return;
	}
	slot = load_u8(YNGEST_ID_PREFIX "slot_new");
	if (yngest_store_get_str_alloc(YNGEST_ID_PREFIX "cert_new", &cert) != 0 ||
	    load_i64(YNGEST_ID_PREFIX "na_new", &na) != 0 ||
	    load_i64(YNGEST_ID_PREFIX "wo_new", &wo) != 0 || slot > 1 ||
	    !key_exists(YNGEST_KEY_ID(slot))) {
		/* Cannot happen unless storage is damaged: the marker is written last. Keep the
		 * current identity. */
		LOG_ERR("staged certificate unreadable, keeping the current one");
		yngest_store_delete(YNGEST_ID_PREFIX "staged");
		k_free(cert);
		return;
	}
	int err = yngest_store_set(YNGEST_ID_PREFIX "cert", cert, strlen(cert));

	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "not_after", &na, sizeof(na));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "win_opens", &wo, sizeof(wo));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "key_slot", &slot, sizeof(slot));
	}
	k_free(cert);
	if (err != 0) {
		LOG_ERR("new certificate could not be switched in (%d), retried on the next start",
			err);
		return;
	}
	yngest_store_delete(YNGEST_ID_PREFIX "staged");
	yngest_store_delete(YNGEST_ID_PREFIX "cert_new");
	yngest_store_delete(YNGEST_ID_PREFIX "na_new");
	yngest_store_delete(YNGEST_ID_PREFIX "wo_new");
	yngest_store_delete(YNGEST_ID_PREFIX "slot_new");
	/* The old key has no certificate any more. */
	destroy_key(YNGEST_KEY_ID(slot ^ 1));
}

static int identity_stage(const yngest_identity_t *id)
{
	int err = yngest_store_set(YNGEST_ID_PREFIX "cert_new", id->cert_pem, strlen(id->cert_pem));

	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "na_new", &id->not_after,
				       sizeof(id->not_after));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "wo_new", &id->window_opens,
				       sizeof(id->window_opens));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "slot_new", &id->key_slot,
				       sizeof(id->key_slot));
	}
	/* The marker goes last: without it a half-written staged set is ignored. */
	if (err == 0) {
		uint8_t one = 1;

		err = yngest_store_set(YNGEST_ID_PREFIX "staged", &one, sizeof(one));
	}
	return err;
}

int yngest_identity_load(yngest_identity_t *id)
{
	ssize_t n;

	memset(id, 0, sizeof(*id));
	finish_staged();
	id->key_slot = load_u8(YNGEST_ID_PREFIX "key_slot");
	if (id->key_slot > 1 || !key_exists(YNGEST_KEY_ID(id->key_slot))) {
		return -ENOENT;
	}
	n = yngest_store_get(YNGEST_ID_PREFIX "device_id", id->device_id,
			     sizeof(id->device_id) - 1);
	if (n <= 0) {
		return -ENOENT;
	}
	id->device_id[n] = '\0';
	n = yngest_store_get(YNGEST_ID_PREFIX "project_id", id->project_id,
			     sizeof(id->project_id) - 1);
	if (n <= 0) {
		return -ENOENT;
	}
	id->project_id[n] = '\0';
	if (load_i64(YNGEST_ID_PREFIX "not_after", &id->not_after) != 0 ||
	    load_i64(YNGEST_ID_PREFIX "win_opens", &id->window_opens) != 0 ||
	    yngest_store_get_str_alloc(YNGEST_ID_PREFIX "cert", &id->cert_pem) != 0) {
		yngest_identity_free(id);
		return -ENOENT;
	}
	return 0;
}

static int identity_store(const yngest_identity_t *id)
{
	int err = yngest_store_set(YNGEST_ID_PREFIX "cert", id->cert_pem, strlen(id->cert_pem));

	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "not_after", &id->not_after,
				       sizeof(id->not_after));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "win_opens", &id->window_opens,
				       sizeof(id->window_opens));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "key_slot", &id->key_slot,
				       sizeof(id->key_slot));
	}
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "project_id", id->project_id,
				       strlen(id->project_id));
	}
	/* device_id last: its presence marks a complete identity. */
	if (err == 0) {
		err = yngest_store_set(YNGEST_ID_PREFIX "device_id", id->device_id,
				       strlen(id->device_id));
	}
	return err;
}

void yngest_identity_free(yngest_identity_t *id)
{
	k_free(id->cert_pem);
	id->cert_pem = NULL;
}

int yngest_identity_erase(void)
{
	static const char *const names[] = {
		"device_id", "project_id", "cert", "not_after", "win_opens", "key_slot",
		"staged", "cert_new", "na_new", "wo_new", "slot_new",
		"renew_nb", "renewed_for", "recov_nb", "rec_reg", "refusal",
	};
	char name[32];

	for (uint8_t slot = 0; slot < 2; slot++) {
		psa_status_t st = psa_destroy_key(YNGEST_KEY_ID(slot));

		if (st != PSA_SUCCESS && st != PSA_ERROR_INVALID_HANDLE &&
		    st != PSA_ERROR_DOES_NOT_EXIST) {
			return -EIO;
		}
	}
	/* device_id first: without it the identity is incomplete. */
	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		snprintf(name, sizeof(name), YNGEST_ID_PREFIX "%s", names[i]);
		yngest_store_delete(name);
	}
	return 0;
}

/* ---------- keys ---------- */

static int make_key(psa_key_id_t key, const char *what)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t out;
	psa_status_t st;

	/* A key left from a request that did not finish is replaced. */
	psa_destroy_key(key);

	psa_set_key_id(&attr, key);
	psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_PERSISTENT);
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	/* Sign only. No PSA_KEY_USAGE_EXPORT: the private key cannot be read out. */
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_ANY_HASH));
	st = psa_generate_key(&attr, &out);
	psa_reset_key_attributes(&attr);
	if (st != PSA_SUCCESS) {
		LOG_ERR("%s generation failed (PSA %d)", what, (int)st);
		return -EIO;
	}
	return 0;
}

int yngest_recovery_key_ensure(void)
{
	if (key_exists(YNGEST_RECOVERY_KEY_ID)) {
		return 0;
	}
	/* First boot, or a device enrolled before recovery keys: made once, kept for life. */
	int err = make_key(YNGEST_RECOVERY_KEY_ID, "recovery key");

	if (err == 0) {
		uint8_t zero = 0;

		yngest_store_set(YNGEST_ID_PREFIX "rec_reg", &zero, sizeof(zero));
		LOG_INF("recovery key made on the device");
	} else {
		LOG_WRN("no recovery key (%d): the device cannot recover after its certificate "
			"expired",
			err);
	}
	return err;
}

/* The public recovery key as escaped JSON string content, for enrolment and renewal. Empty
 * when the device has none, or when yngest already has it and only_unregistered is set. */
static void recovery_public_esc(bool only_unregistered, char *esc, size_t esc_len)
{
	char pem[256];

	esc[0] = '\0';
	if (only_unregistered && load_u8(YNGEST_ID_PREFIX "rec_reg") == 1) {
		return;
	}
	if (!key_exists(YNGEST_RECOVERY_KEY_ID) ||
	    yngest_pubkey_pem(YNGEST_RECOVERY_KEY_ID, pem, sizeof(pem)) < 0 ||
	    yngest_json_escape(pem, esc, esc_len) < 0) {
		esc[0] = '\0';
	}
}

/* yngest has the recovery key: never send it again. */
static void recovery_key_registered(void)
{
	uint8_t one = 1;

	yngest_store_set(YNGEST_ID_PREFIX "rec_reg", &one, sizeof(one));
}

/* ---------- HTTPS ---------- */

struct resp_ctx {
	char *buf;
	size_t len;
	size_t cap;
	bool overflow;
	bool in_retry_after;
	uint32_t retry_after_s;
};

static struct resp_ctx *ctx_of(struct http_parser *parser)
{
	struct http_request *req = CONTAINER_OF(parser, struct http_request, internal.parser);

	return req->internal.user_data;
}

static int on_header_field(struct http_parser *parser, const char *at, size_t length)
{
	struct resp_ctx *ctx = ctx_of(parser);

	ctx->in_retry_after = length == 11 && strncasecmp(at, "Retry-After", 11) == 0;
	return 0;
}

/* Keeps the Retry-After header of a refusal, in seconds. */
static int on_header_value(struct http_parser *parser, const char *at, size_t length)
{
	struct resp_ctx *ctx = ctx_of(parser);

	for (size_t i = 0; ctx->in_retry_after && i < length; i++) {
		if (at[i] >= '0' && at[i] <= '9' && ctx->retry_after_s < 10 * 24 * 3600) {
			ctx->retry_after_s = ctx->retry_after_s * 10 + (uint32_t)(at[i] - '0');
		}
	}
	return 0;
}

static const struct http_parser_settings header_cb = {
	.on_header_field = on_header_field,
	.on_header_value = on_header_value,
};

static int on_http_response(struct http_response *rsp, enum http_final_call final_data,
			    void *user_data)
{
	struct resp_ctx *ctx = user_data;

	ARG_UNUSED(final_data);
	if (rsp->body_found && rsp->body_frag_start != NULL && rsp->body_frag_len > 0) {
		size_t n = rsp->body_frag_len;

		if (ctx->len + n >= ctx->cap) {
			ctx->overflow = true;
			n = ctx->cap - 1 - ctx->len;
		}
		memcpy(ctx->buf + ctx->len, rsp->body_frag_start, n);
		ctx->len += n;
		ctx->buf[ctx->len] = '\0';
	}
	return 0;
}

int yngest_https_post_json(const char *base_uri, const char *path, const char *body, bool mtls,
			   char *resp, size_t resp_len, uint32_t *retry_after_s)
{
	/* The private device root only, never a public CA bundle; the device certificate only
	 * where the call needs it (renewal). */
	static const sec_tag_t tags_mtls[] = {YNGEST_TAG_ROOT, YNGEST_TAG_DEVICE};
	static const sec_tag_t tags_root[] = {YNGEST_TAG_ROOT};
	struct zsock_addrinfo hints = {
		.ai_family = NET_AF_UNSPEC,
		.ai_socktype = NET_SOCK_STREAM,
	};
	struct zsock_addrinfo *res = NULL;
	yngest_uri_t u;
	char url[160];
	uint8_t recv_buf[512];
	int sock = -1;
	int err;

	if (retry_after_s != NULL) {
		*retry_after_s = 0;
	}
	err = yngest_uri_parse(base_uri, &u);
	if (err != 0) {
		LOG_ERR("device endpoint %s is not an https:// URI", base_uri);
		return err;
	}
	size_t pl = strlen(u.path);

	while (pl > 0 && u.path[pl - 1] == '/') {
		pl--;
	}
	if (snprintf(url, sizeof(url), "%.*s%s", (int)pl, u.path, path) >= (int)sizeof(url)) {
		return -EINVAL;
	}
	err = zsock_getaddrinfo(u.host, u.port, &hints, &res);
	if (err != 0 || res == NULL) {
		LOG_ERR("cannot resolve %s (%d)", u.host, err);
		return -EHOSTUNREACH;
	}
	sock = zsock_socket(res->ai_family, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	if (sock < 0) {
		err = -errno;
		goto out;
	}
	int verify = ZSOCK_TLS_PEER_VERIFY_REQUIRED;

	if (zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			     mtls ? tags_mtls : tags_root,
			     mtls ? sizeof(tags_mtls) : sizeof(tags_root)) < 0 ||
	    zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME, u.host,
			     strlen(u.host) + 1) < 0 ||
	    zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY, &verify,
			     sizeof(verify)) < 0) {
		err = -errno;
		goto out;
	}
	if (zsock_connect(sock, res->ai_addr, res->ai_addrlen) < 0) {
		err = -errno;
		LOG_ERR("cannot reach %s:%s (%d). Check the server name or IP, the port and the "
			"device root",
			u.host, u.port, err);
		goto out;
	}

	struct resp_ctx ctx = {.buf = resp, .cap = resp_len};
	struct http_request req = {
		.method = HTTP_POST,
		.url = url,
		.host = u.host,
		.port = u.port,
		.protocol = "HTTP/1.1",
		.content_type_value = "application/json",
		.payload = body,
		.payload_len = strlen(body),
		.response = on_http_response,
		.http_cb = &header_cb,
		.recv_buf = recv_buf,
		.recv_buf_len = sizeof(recv_buf),
	};

	resp[0] = '\0';
	err = http_client_req(sock, &req, HTTP_TIMEOUT_MS, &ctx);
	if (err < 0) {
		LOG_ERR("request to %s failed (%d)", url, err);
		goto out;
	}
	if (ctx.overflow) {
		LOG_ERR("answer larger than %u bytes", (unsigned int)resp_len);
		err = -EMSGSIZE;
		goto out;
	}
	if (retry_after_s != NULL) {
		*retry_after_s = ctx.retry_after_s;
	}
	err = req.internal.response.http_status_code;
out:
	if (sock >= 0) {
		zsock_close(sock);
	}
	if (res != NULL) {
		zsock_freeaddrinfo(res);
	}
	return err;
}

/* ---------- certificate calls ---------- */

static int json_str(const char *js, size_t len, const char *key, char *out, size_t out_len)
{
	const char *v;
	size_t vl;

	if (yngest_json_member(js, len, key, &v, &vl) != 0) {
		return -ENOENT;
	}
	return yngest_json_string(v, vl, out, out_len);
}

/* Log a refusal. 409 and 429 are expected answers ("not now"), the rest are errors. */
static void log_refusal(const char *what, int status, const char *resp)
{
	char why[160] = "-";
	char code[48] = "-";
	char msg[96] = "-";
	size_t len = strlen(resp);

	if (yngest_json_is_object(resp, len)) {
		json_str(resp, len, "why", why, sizeof(why));
		json_str(resp, len, "code", code, sizeof(code));
		json_str(resp, len, "message", msg, sizeof(msg));
	}
	if (status == 409 || status == 429) {
		LOG_INF("%s: %s (%s)", what, why, code);
	} else {
		LOG_ERR("%s refused (HTTP %d, %s, %s): %s", what, status, code, msg, why);
	}
}

/* Take certificate, end date and window from a 201 answer. device_id and project_id are
 * copied when want_ids is set (enrolment); a renewal or recovery must answer for the same
 * device. On success id->cert_pem is a fresh heap copy. */
static int take_answer(const char *resp, yngest_identity_t *id, bool want_ids, char *not_after,
		       size_t na_len)
{
	size_t rl = strlen(resp);
	char dev[sizeof(id->device_id)];
	char prj[sizeof(id->project_id)];
	char ts[40];
	const char *v;
	size_t vl;

	if (!yngest_json_is_object(resp, rl) ||
	    json_str(resp, rl, "device_id", dev, sizeof(dev)) <= 0 ||
	    json_str(resp, rl, "project_id", prj, sizeof(prj)) <= 0 ||
	    yngest_json_member(resp, rl, "certificate_pem", &v, &vl) != 0) {
		return -EBADMSG;
	}
	if (want_ids) {
		strcpy(id->device_id, dev);
		strcpy(id->project_id, prj);
	} else if (strcmp(id->device_id, dev) != 0 || strcmp(id->project_id, prj) != 0) {
		return -EBADMSG;
	}
	char *cert = k_malloc(vl + 1);

	if (cert == NULL) {
		return -ENOMEM;
	}
	if (yngest_json_string(v, vl, cert, vl + 1) <= 0 ||
	    json_str(resp, rl, "renewal_window_opens", ts, sizeof(ts)) <= 0 ||
	    (id->window_opens = yngest_parse_time(ts)) < 0 ||
	    json_str(resp, rl, "not_after", not_after, na_len) <= 0 ||
	    (id->not_after = yngest_parse_time(not_after)) < 0) {
		k_free(cert);
		return -EBADMSG;
	}
	id->cert_pem = cert;
	return 0;
}

/* Buffers of one certificate call, on the heap: the stack of the calling thread stays small. */
struct call_bufs {
	char *csr;
	char *esc;
	char *pub;
	char *body;
	char *resp;
};

static int bufs_alloc(struct call_bufs *b)
{
	b->csr = k_malloc(PEM_MAX);
	b->esc = k_malloc(ESC_MAX);
	b->pub = k_malloc(ESC_MAX / 2);
	b->body = k_malloc(BODY_MAX);
	b->resp = k_malloc(RESP_MAX);
	return b->csr && b->esc && b->pub && b->body && b->resp ? 0 : -ENOMEM;
}

static void bufs_free(struct call_bufs *b)
{
	k_free(b->csr);
	k_free(b->esc);
	k_free(b->pub);
	k_free(b->body);
	k_free(b->resp);
}

/* A new key in slot and its CSR, escaped for JSON into b->esc. */
static int key_and_csr(uint8_t slot, struct call_bufs *b)
{
	int err = make_key(YNGEST_KEY_ID(slot), "key");

	if (err != 0) {
		return err;
	}
	err = yngest_csr_pem(YNGEST_KEY_ID(slot), b->csr, PEM_MAX);
	if (err < 0) {
		LOG_ERR("CSR failed (%d)", err);
		return err;
	}
	return yngest_json_escape(b->csr, b->esc, ESC_MAX) < 0 ? -ENOMEM : 0;
}

/* Add ,"recovery_public_key_pem":"..." when pub is not empty. */
static int body_recovery(char *body, size_t len, const char *pub)
{
	size_t n = strlen(body);

	if (pub[0] == '\0') {
		return 0;
	}
	if (n == 0 || body[n - 1] != '}') {
		return -EINVAL;
	}
	int r = snprintf(body + n - 1, len - n + 1, ",\"recovery_public_key_pem\":\"%s\"}", pub);

	return r < 0 || (size_t)r >= len - n + 1 ? -ENOMEM : 0;
}

int yngest_identity_enroll(yngest_identity_t *id, const char *device_endpoint,
			   const char *claim_code)
{
	struct call_bufs b = {0};
	char claim_esc[96];
	char na[40];
	int err;

	memset(id, 0, sizeof(*id));
	if (claim_code == NULL || claim_code[0] == '\0') {
		LOG_ERR("not enrolled and no claim code: write yngest_cfg/claim_code into settings "
			"or set CONFIG_YNGEST_CLAIM_CODE");
		return -EINVAL;
	}
	err = bufs_alloc(&b);
	if (err != 0) {
		goto out;
	}
	LOG_INF("first boot: making the device key");
	destroy_key(YNGEST_KEY_ID(1));
	err = key_and_csr(0, &b);
	if (err != 0) {
		goto out;
	}
	/* The recovery key goes along, so the device can come back after its certificate
	 * expired. */
	recovery_public_esc(false, b.pub, ESC_MAX / 2);
	if (yngest_json_escape(claim_code, claim_esc, sizeof(claim_esc)) < 0 ||
	    snprintf(b.body, BODY_MAX, "{\"claim_code\":\"%s\",\"csr_pem\":\"%s\"}", claim_esc,
		     b.esc) >= BODY_MAX ||
	    body_recovery(b.body, BODY_MAX, b.pub) != 0) {
		err = -ENOMEM;
		goto out;
	}

	int status = yngest_https_post_json(device_endpoint, "/device/v1/certificates", b.body,
					    false, b.resp, RESP_MAX, NULL);
	if (status < 0) {
		err = status;
		goto out;
	}
	if (status != 201) {
		log_refusal("enrolment", status, b.resp);
		err = (status == 409 || status == 410 || status == 403 || status == 401) ? -EACCES
											  : -EBADMSG;
		goto out;
	}
	err = take_answer(b.resp, id, true, na, sizeof(na));
	if (err != 0) {
		LOG_ERR("enrolment: incomplete answer");
		goto out;
	}
	id->key_slot = 0;
	err = identity_store(id);
	if (err != 0) {
		LOG_ERR("enrolment: cannot store the identity in settings (%d)", err);
		goto out;
	}
	if (b.pub[0] != '\0') {
		recovery_key_registered();
	}
	LOG_INF("enrolled as %s in %s, certificate valid until %s", id->device_id, id->project_id,
		na);
out:
	if (err != 0) {
		yngest_identity_free(id);
		memset(id, 0, sizeof(*id));
	}
	bufs_free(&b);
	return err;
}

/* Switch to the new certificate in next (key in next->key_slot): staged first, then copied
 * over the current one. On success the running identity becomes next. */
static int switch_identity(yngest_identity_t *id, yngest_identity_t *next, const char *what)
{
	int err = identity_stage(next);

	if (err != 0) {
		LOG_ERR("%s: cannot store the new certificate (%d), keeping the current one", what,
			err);
		return err;
	}
	finish_staged();
	/* Switch the running identity only after the new one is safely stored. */
	yngest_identity_free(id);
	*id = *next;
	return 0;
}

int yngest_identity_renew(yngest_identity_t *id, const char *device_endpoint,
			  uint32_t *retry_after_s)
{
	struct call_bufs b = {0};
	yngest_identity_t next;
	uint8_t slot = id->key_slot ^ 1;
	bool staged = false;
	char na[40];
	int err;

	*retry_after_s = 0;
	err = bufs_alloc(&b);
	if (err != 0) {
		goto out;
	}
	/* A new key for every renewal: a key that leaked once stops working. */
	err = key_and_csr(slot, &b);
	if (err != 0) {
		goto out;
	}
	/* A device enrolled before it had a recovery key registers it with its next renewal. */
	recovery_public_esc(true, b.pub, ESC_MAX / 2);
	if (snprintf(b.body, BODY_MAX, "{\"csr_pem\":\"%s\"}", b.esc) >= BODY_MAX ||
	    body_recovery(b.body, BODY_MAX, b.pub) != 0) {
		err = -ENOMEM;
		goto out;
	}
	/* Authenticated with the current certificate over mutual TLS. */
	int status = yngest_https_post_json(device_endpoint, "/device/v1/certificates/renew",
					    b.body, true, b.resp, RESP_MAX, retry_after_s);
	if (status < 0) {
		err = status;
		goto out;
	}
	if (status != 201) {
		log_refusal("renewal", status, b.resp);
		err = status == 409 ? -EALREADY
		      : status == 429 ? -EAGAIN
		      : (status == 401 || status == 403) ? -EACCES
							: -EBADMSG;
		goto out;
	}
	next = *id;
	next.cert_pem = NULL;
	next.key_slot = slot;
	err = take_answer(b.resp, &next, false, na, sizeof(na));
	if (err != 0) {
		LOG_ERR("renewal: incomplete answer or not for this device");
		goto out;
	}
	staged = true;
	err = switch_identity(id, &next, "renewal");
	if (err != 0) {
		k_free(next.cert_pem);
		goto out;
	}
	if (b.pub[0] != '\0') {
		recovery_key_registered();
		LOG_INF("recovery key registered");
	}
	LOG_INF("certificate renewed, valid until %s", na);
out:
	if (err != 0 && !staged) {
		destroy_key(YNGEST_KEY_ID(slot));
	}
	bufs_free(&b);
	return err;
}

int yngest_identity_recover(yngest_identity_t *id, const char *device_endpoint,
			    uint32_t *retry_after_s)
{
	struct call_bufs b = {0};
	yngest_identity_t next;
	uint8_t slot = id->key_slot ^ 1;
	bool staged = false;
	char ts[32];
	char sig[128];
	char na[40];
	int err;

	*retry_after_s = 0;
	err = bufs_alloc(&b);
	if (err != 0) {
		goto out;
	}
	/* A new key, as with renewal; the recovery key only signs the request. */
	err = key_and_csr(slot, &b);
	if (err != 0) {
		goto out;
	}
	yngest_format_time(yngest_now_ms(), ts, sizeof(ts));
	if (!key_exists(YNGEST_RECOVERY_KEY_ID) ||
	    yngest_recovery_sign(YNGEST_RECOVERY_KEY_ID, id->device_id, ts, b.csr, sig,
				 sizeof(sig)) < 0) {
		LOG_ERR("recovery: no usable recovery key on this device, it needs a new claim "
			"code");
		err = -ENOENT;
		goto out;
	}
	if (snprintf(b.body, BODY_MAX,
		     "{\"device_id\":\"%s\",\"csr_pem\":\"%s\",\"ts\":\"%s\",\"signature\":\"%s\"}",
		     id->device_id, b.esc, ts, sig) >= BODY_MAX) {
		err = -ENOMEM;
		goto out;
	}
	/* No client certificate: the expired one would not be accepted. The device still trusts
	 * only the device root. */
	int status = yngest_https_post_json(device_endpoint, "/device/v1/certificates/recover",
					    b.body, false, b.resp, RESP_MAX, retry_after_s);
	if (status < 0) {
		err = status;
		goto out;
	}
	if (status != 201) {
		log_refusal("recovery", status, b.resp);
		err = status == 409 ? -EALREADY
		      : status == 429 ? -EAGAIN
		      : (status == 401 || status == 403) ? -EACCES
							: -EBADMSG;
		goto out;
	}
	next = *id;
	next.cert_pem = NULL;
	next.key_slot = slot;
	err = take_answer(b.resp, &next, false, na, sizeof(na));
	if (err != 0) {
		LOG_ERR("recovery: incomplete answer or not for this device");
		goto out;
	}
	/* Power-safe like a renewal: staged first, then switched in. */
	staged = true;
	err = switch_identity(id, &next, "recovery");
	if (err != 0) {
		k_free(next.cert_pem);
		goto out;
	}
	LOG_INF("certificate recovered, valid until %s", na);
out:
	if (err != 0 && !staged) {
		destroy_key(YNGEST_KEY_ID(slot));
	}
	bufs_free(&b);
	return err;
}
