/*
 * yngest Zephyr module: unit tests for the parts that need no server.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "yngest_internal.h"

/* ---------- JSON ---------- */

ZTEST(yngest_json, test_valid)
{
	static const char *const ok[] = {
		"{}", "[]", "0", "-1.5e3", "\"a\\n\\u00e9\"", "true", "null",
		"{\"a\":[1,2,{\"b\":null}],\"c\":\"x\"}", " { \"k\" : 1 } ",
	};
	static const char *const bad[] = {
		"", "{", "{\"a\"}", "{\"a\":}", "[1,]", "01", "\"\\x\"", "tru", "{} x", "{\"a\":1,}",
	};

	for (size_t i = 0; i < ARRAY_SIZE(ok); i++) {
		zassert_true(yngest_json_valid(ok[i], strlen(ok[i])), "%s", ok[i]);
	}
	for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
		zassert_false(yngest_json_valid(bad[i], strlen(bad[i])), "%s", bad[i]);
	}
	zassert_true(yngest_json_is_object("{\"a\":1}", 7));
	zassert_false(yngest_json_is_object("[1]", 3));
}

ZTEST(yngest_json, test_delta)
{
	const char *d = "{\"version\":7,\"desired\":{\"led\":\"on\",\"cfg\":{\"version\":99}}}";
	const char *v;
	size_t vl;
	int64_t n;

	zassert_ok(yngest_json_member(d, strlen(d), "version", &v, &vl));
	zassert_ok(yngest_json_int64(v, vl, &n));
	zassert_equal(n, 7);
	zassert_ok(yngest_json_member(d, strlen(d), "desired", &v, &vl));
	zassert_true(yngest_json_is_object(v, vl));
	zassert_equal(vl, strlen("{\"led\":\"on\",\"cfg\":{\"version\":99}}"));
	zassert_equal(yngest_json_member(d, strlen(d), "missing", &v, &vl), -ENOENT);
}

ZTEST(yngest_json, test_readers)
{
	const char *j = "{\"led\":\"blink\",\"on\":true,\"wake_interval_s\":30,\"x\":1.5}";
	char s[8];
	bool b;
	int64_t n;

	zassert_ok(yngest_json_get_string(j, "led", s, sizeof(s)));
	zassert_str_equal(s, "blink");
	zassert_ok(yngest_json_get_bool(j, "on", &b));
	zassert_true(b);
	zassert_ok(yngest_json_get_int(j, "wake_interval_s", &n));
	zassert_equal(n, 30);
	zassert_equal(yngest_json_get_int(j, "x", &n), -EINVAL);
	zassert_equal(yngest_json_get_bool(j, "led", &b), -EINVAL);
	zassert_equal(yngest_json_get_string(j, "on", s, sizeof(s)), -EINVAL);
	zassert_equal(yngest_json_get_string(j, "nope", s, sizeof(s)), -ENOENT);
	zassert_equal(yngest_json_get_string("{\"led\":\"far too long\"}", "led", s, sizeof(s)),
		      -ENOMEM);
}

ZTEST(yngest_json, test_strings)
{
	const char *pem = "\"-----BEGIN-----\\nAB\\/C=\\n\\u0041\\u00e9\"";
	char out[40];
	char esc[64];

	zassert_true(yngest_json_string(pem, strlen(pem), out, sizeof(out)) > 0);
	zassert_str_equal(out, "-----BEGIN-----\nAB/C=\nA\xc3\xa9");
	zassert_true(yngest_json_escape("a\"b\\c\nd\x01", esc, sizeof(esc)) > 0);
	zassert_str_equal(esc, "a\\\"b\\\\c\\nd\\u0001");
	zassert_equal(yngest_json_escape("abcdef", esc, 4), -ENOMEM);
}

ZTEST_SUITE(yngest_json, NULL, NULL, NULL, NULL, NULL);

/* ---------- time, renewal, backoff, URIs ---------- */

ZTEST(yngest_util, test_time)
{
	char s[32];

	zassert_equal(yngest_parse_time("2026-01-01T00:00:00Z"), 1767225600LL);
	zassert_equal(yngest_parse_time("2027-11-25T10:00:00Z"), 1827136800LL);
	zassert_equal(yngest_parse_time("2000-02-29T23:59:59.123456Z"), 951868799LL);
	zassert_equal(yngest_parse_time("2027-13-01T00:00:00Z"), -1);
	zassert_equal(yngest_parse_time("garbage"), -1);
	yngest_format_time(1827136800123LL, s, sizeof(s));
	zassert_str_equal(s, "2027-11-25T10:00:00.123Z");
	yngest_format_time(0, s, sizeof(s));
	zassert_str_equal(s, "1970-01-01T00:00:00.000Z");
}

ZTEST(yngest_util, test_renewal_rule)
{
	const int64_t day = 86400;
	const int64_t not_after = 1827136800LL;
	const int64_t opens = not_after - 100 * day;

	zassert_false(yngest_renewal_due_at(opens - 1, not_after, opens));
	zassert_true(yngest_renewal_due_at(opens, not_after, opens));
	/* No window from the server: four weeks before the end. */
	zassert_false(yngest_renewal_due_at(not_after - 29 * day, not_after, 0));
	zassert_true(yngest_renewal_due_at(not_after - 28 * day, not_after, 0));
	/* A window later than four weeks before the end is pulled forward. */
	zassert_true(yngest_renewal_due_at(not_after - 20 * day, not_after, not_after - day));
	zassert_false(yngest_renewal_due_at(opens, 0, opens));
}

ZTEST(yngest_util, test_backoff)
{
	for (uint32_t attempt = 0; attempt < 12; attempt++) {
		uint64_t max = MIN(1000ULL << attempt, 60000ULL);

		for (int i = 0; i < 50; i++) {
			zassert_true(yngest_backoff_ms(attempt, 1000, 60000) <= max);
		}
	}
	zassert_equal(yngest_backoff_ms(3, 0, 60000), 0);
}

ZTEST(yngest_util, test_uri)
{
	yngest_uri_t u;

	zassert_ok(yngest_uri_parse("mqtts://ingest.example.com:8883", &u));
	zassert_str_equal(u.host, "ingest.example.com");
	zassert_str_equal(u.port, "8883");
	zassert_ok(yngest_uri_parse("https://192.168.1.20:8443/", &u));
	zassert_str_equal(u.host, "192.168.1.20");
	zassert_str_equal(u.port, "8443");
	zassert_str_equal(u.path, "/");
	zassert_ok(yngest_uri_parse("https://device.example.com", &u));
	zassert_str_equal(u.port, "443");
	zassert_str_equal(u.path, "");
	zassert_ok(yngest_uri_parse("mqtts://[::1]:8883", &u));
	zassert_str_equal(u.host, "::1");
	zassert_str_equal(u.port, "8883");
	zassert_equal(yngest_uri_parse("mqtt://plain.example.com:1883", &u), -EINVAL);
	zassert_equal(yngest_uri_parse("http://plain.example.com", &u), -EINVAL);
}

ZTEST_SUITE(yngest_util, NULL, NULL, NULL, NULL, NULL);

/* ---------- CSR ---------- */

static int b64val(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	return c == '+' ? 62 : c == '/' ? 63 : -1;
}

static size_t pem_to_der(const char *pem, uint8_t *out)
{
	const char *p = strchr(pem, '\n') + 1;
	const char *e = strstr(pem, "-----END");
	uint32_t acc = 0;
	int bits = 0;
	size_t n = 0;

	for (; p < e; p++) {
		int v = b64val(*p);

		if (v < 0) {
			continue;
		}
		acc = acc << 6 | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out[n++] = (uint8_t)(acc >> bits);
		}
	}
	return n;
}

static bool contains(const uint8_t *hay, size_t hl, const uint8_t *needle, size_t nl)
{
	for (size_t i = 0; i + nl <= hl; i++) {
		if (memcmp(hay + i, needle, nl) == 0) {
			return true;
		}
	}
	return false;
}

/* Read one TLV header. Returns the header length, the content length in *len. */
static size_t tlv(const uint8_t *p, uint8_t tag, size_t *len)
{
	zassert_equal(p[0], tag, "tag %02x, expected %02x", p[0], tag);
	if (p[1] < 0x80) {
		*len = p[1];
		return 2;
	}
	if (p[1] == 0x81) {
		*len = p[2];
		return 3;
	}
	*len = (size_t)p[2] << 8 | p[3];
	return 4;
}

static void int_to_32(const uint8_t *p, size_t len, uint8_t out[32])
{
	while (len > 32) {
		p++;
		len--;
	}
	memset(out, 0, 32);
	memcpy(out + 32 - len, p, len);
}

ZTEST(yngest_csr, test_csr_signature)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key;
	static char pem[640];
	static uint8_t der[400];
	uint8_t pub[65];
	size_t pub_len, len, h;

	zassert_equal(psa_crypto_init(), PSA_SUCCESS);
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE |
					       PSA_KEY_USAGE_VERIFY_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_ANY_HASH));
	zassert_equal(psa_generate_key(&attr, &key), PSA_SUCCESS);

	int n = yngest_csr_pem(key, pem, sizeof(pem));

	zassert_true(n > 0, "csr %d", n);
	zassert_equal(strncmp(pem, "-----BEGIN CERTIFICATE REQUEST-----\n", 36), 0);
	zassert_not_null(strstr(pem, "-----END CERTIFICATE REQUEST-----\n"));

	size_t dl = pem_to_der(pem, der);
	const uint8_t *p = der;

	h = tlv(p, 0x30, &len); /* CertificationRequest */
	zassert_equal(h + len, dl);
	p += h;
	const uint8_t *cri = p;

	h = tlv(p, 0x30, &len); /* CertificationRequestInfo */
	size_t cri_len = h + len;

	/* The public key in the CSR is the PSA key. */
	zassert_equal(psa_export_public_key(key, pub, sizeof(pub), &pub_len), PSA_SUCCESS);
	zassert_true(contains(cri, cri_len, pub, sizeof(pub)));

	p += cri_len;
	h = tlv(p, 0x30, &len); /* signatureAlgorithm */
	p += h + len;
	h = tlv(p, 0x03, &len); /* signature BIT STRING */
	p += h;
	zassert_equal(*p, 0);
	p++;
	h = tlv(p, 0x30, &len); /* ECDSA-Sig-Value */
	p += h;
	uint8_t rs[64];

	h = tlv(p, 0x02, &len);
	int_to_32(p + h, len, rs);
	p += h + len;
	h = tlv(p, 0x02, &len);
	int_to_32(p + h, len, rs + 32);

	zassert_equal(psa_verify_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), cri, cri_len, rs,
					 sizeof(rs)),
		      PSA_SUCCESS);
	psa_destroy_key(key);
}

ZTEST(yngest_csr, test_der_sig)
{
	uint8_t rs[64] = {0};
	uint8_t out[72];

	/* r with the high bit set needs a leading zero, s with leading zeros is shortened. */
	rs[0] = 0x80;
	rs[31] = 1;
	rs[62] = 0x7f;
	rs[63] = 2;
	size_t n = yngest_der_ecdsa_sig(rs, out);

	zassert_equal(out[0], 0x30);
	zassert_equal(out[1], n - 2);
	zassert_equal(out[2], 0x02);
	zassert_equal(out[3], 33);
	zassert_equal(out[4], 0x00);
	zassert_equal(out[5], 0x80);
	zassert_equal(out[37], 0x02);
	zassert_equal(out[38], 2);
	zassert_equal(out[39], 0x7f);
	zassert_equal(out[40], 0x02);
	zassert_equal(n, 41);
}

ZTEST(yngest_csr, test_base64)
{
	char out[16];

	zassert_equal(yngest_base64((const uint8_t *)"f", 1, out, sizeof(out)), 4);
	zassert_str_equal(out, "Zg==");
	zassert_equal(yngest_base64((const uint8_t *)"foob", 4, out, sizeof(out)), 8);
	zassert_str_equal(out, "Zm9vYg==");
	zassert_equal(yngest_base64((const uint8_t *)"foobar", 6, out, sizeof(out)), 8);
	zassert_str_equal(out, "Zm9vYmFy");
	zassert_equal(yngest_base64((const uint8_t *)"foobar", 6, out, 8), -ENOMEM);
}

static psa_key_id_t test_key(void)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key;

	zassert_equal(psa_crypto_init(), PSA_SUCCESS);
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE |
					       PSA_KEY_USAGE_VERIFY_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_ANY_HASH));
	zassert_equal(psa_generate_key(&attr, &key), PSA_SUCCESS);
	return key;
}

ZTEST(yngest_csr, test_pubkey_pem)
{
	psa_key_id_t key = test_key();
	static char pem[256];
	uint8_t der[128];
	uint8_t pub[65];
	size_t pub_len, len;

	int n = yngest_pubkey_pem(key, pem, sizeof(pem));

	zassert_true(n > 0, "pem %d", n);
	zassert_equal(strncmp(pem, "-----BEGIN PUBLIC KEY-----\n", 27), 0);
	zassert_not_null(strstr(pem, "-----END PUBLIC KEY-----\n"));
	/* SubjectPublicKeyInfo: 91 bytes, ending in the uncompressed point of the key. */
	size_t dl = pem_to_der(pem, der);

	zassert_equal(dl, 91);
	zassert_equal(tlv(der, 0x30, &len), 2);
	zassert_equal(len, 89);
	zassert_equal(psa_export_public_key(key, pub, sizeof(pub), &pub_len), PSA_SUCCESS);
	zassert_mem_equal(der + 26, pub, sizeof(pub));
	zassert_equal(yngest_pubkey_pem(key, pem, 100), -ENOMEM);
	psa_destroy_key(key);
}

ZTEST(yngest_csr, test_recovery_signature)
{
	psa_key_id_t key = test_key();
	const char *ts = "2027-03-01T10:00:00.000Z";
	char text[192];
	char sig[128];
	uint8_t der[80];
	uint8_t rs[64];
	size_t len, h;

	/* sha256("abc") */
	int n = yngest_recovery_text("dev_0123456789ab", ts, "abc", text, sizeof(text));

	zassert_true(n > 0);
	zassert_str_equal(text, "yngest-recover-v1\ndev_0123456789ab\n2027-03-01T10:00:00.000Z\n"
				"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	zassert_equal(yngest_recovery_text("dev_0123456789ab", ts, "abc", text, 40), -ENOMEM);

	n = yngest_recovery_sign(key, "dev_0123456789ab", ts, "abc", sig, sizeof(sig));
	zassert_true(n > 0, "sign %d", n);
	/* base64 DER ECDSA-Sig-Value over the text. */
	char wrapped[160];

	snprintf(wrapped, sizeof(wrapped), "x\n%s-----END", sig);
	size_t dl = pem_to_der(wrapped, der);

	h = tlv(der, 0x30, &len);
	zassert_equal(h + len, dl);
	const uint8_t *p = der + h;

	h = tlv(p, 0x02, &len);
	int_to_32(p + h, len, rs);
	p += h + len;
	h = tlv(p, 0x02, &len);
	int_to_32(p + h, len, rs + 32);
	yngest_recovery_text("dev_0123456789ab", ts, "abc", text, sizeof(text));
	zassert_equal(psa_verify_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), (const uint8_t *)text,
					 strlen(text), rs, sizeof(rs)),
		      PSA_SUCCESS);
	psa_destroy_key(key);
}

ZTEST_SUITE(yngest_csr, NULL, NULL, NULL, NULL, NULL);

/* ---------- renew request ---------- */

ZTEST(yngest_renew, test_renew_request_id)
{
	char id[YNGEST_RENEW_ID_MAX + 1];
	const char *d;

	d = "{\"renew_request\":\"ca-move-1\",\"led\":\"on\"}";
	zassert_ok(yngest_renew_request_id(d, strlen(d), 7, id, sizeof(id)));
	zassert_str_equal(id, "ca-move-1");
	/* The older renew_early: one renewal per twin version. */
	d = "{\"renew_early\":true}";
	zassert_ok(yngest_renew_request_id(d, strlen(d), 42, id, sizeof(id)));
	zassert_str_equal(id, "42");
	d = "{\"renew_early\":false,\"led\":\"on\"}";
	zassert_equal(yngest_renew_request_id(d, strlen(d), 42, id, sizeof(id)), -ENOENT);
	d = "{\"renew_request\":\"\"}";
	zassert_equal(yngest_renew_request_id(d, strlen(d), 1, id, sizeof(id)), -ENOENT);
	d = "{\"renew_request\":null}";
	zassert_equal(yngest_renew_request_id(d, strlen(d), 1, id, sizeof(id)), -ENOENT);
	/* Longer than 64 characters: not a valid request. */
	d = "{\"renew_request\":\"0123456789012345678901234567890123456789012345678901234567890"
	    "12345\"}";
	zassert_equal(yngest_renew_request_id(d, strlen(d), 1, id, sizeof(id)), -ENOENT);
	zassert_equal(yngest_renew_request_id("{}", 2, 1, id, 8), -EINVAL);
}

ZTEST_SUITE(yngest_renew, NULL, NULL, NULL, NULL, NULL);

/* ---------- refused by yngest ---------- */

#define T0 1798761600LL /* 2027-01-01T00:00:00Z */

ZTEST(yngest_refusal, test_backoff_doubles_to_a_day)
{
	zassert_equal(yngest_refused_backoff_s(0), 3600);
	zassert_equal(yngest_refused_backoff_s(1), 7200);
	zassert_equal(yngest_refused_backoff_s(4), 57600);
	zassert_equal(yngest_refused_backoff_s(5), 86400);
	zassert_equal(yngest_refused_backoff_s(200), 86400);
}

ZTEST(yngest_refusal, test_revoked_device)
{
	yngest_refusal_t r = {0};
	uint32_t cfg = yngest_refusal_hash("clm_first");

	/* First refusal: stop this wake, nothing else. */
	zassert_equal(yngest_refusal_on_refused(&r, T0, cfg, 0), YNGEST_REFUSAL_NEXT_WAKE);
	zassert_false(r.refused);
	zassert_equal(yngest_refusal_wait_s(&r, T0), 0);
	/* Second in a row: the one recovery attempt. */
	zassert_equal(yngest_refusal_on_refused(&r, T0 + 30, cfg, 0), YNGEST_REFUSAL_RECOVER);
	zassert_false(r.refused);
	/* The recovery is refused too: 1 hour. */
	yngest_refusal_enter(&r, T0 + 31, cfg, 0);
	zassert_true(r.refused);
	zassert_equal(yngest_refusal_wait_s(&r, T0 + 31), 3600);
	zassert_equal(yngest_refusal_wait_s(&r, T0 + 31 + 3600), 0);
	/* Each refused attempt doubles the wait, up to a day; never a second recovery. */
	int64_t now = T0 + 31 + 3600;
	uint32_t want[] = {7200, 14400, 28800, 57600, 86400, 86400};

	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		zassert_equal(yngest_refusal_on_refused(&r, now, cfg, 0), YNGEST_REFUSAL_REFUSED);
		zassert_equal(yngest_refusal_wait_s(&r, now), want[i], "attempt %u", (unsigned)i);
		now += want[i];
	}
	/* The same claim code keeps it refused; a new one starts over. */
	zassert_false(yngest_refusal_new_cfg(&r, cfg));
	zassert_true(yngest_refusal_new_cfg(&r, yngest_refusal_hash("clm_second")));
}

ZTEST(yngest_refusal, test_jitter_at_most_a_tenth)
{
	yngest_refusal_t r = {0};

	for (uint32_t rnd = 0; rnd < 2000; rnd += 7) {
		yngest_refusal_enter(&r, T0, 1, rnd * 2654435761U);
		zassert_true(r.not_before >= T0 + 3600 && r.not_before <= T0 + 3960);
	}
}

ZTEST(yngest_refusal, test_accepted_clears)
{
	yngest_refusal_t r = {0};

	zassert_false(yngest_refusal_on_accepted(&r), "nothing to write when nothing happened");
	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_NEXT_WAKE);
	zassert_true(yngest_refusal_on_accepted(&r));
	/* Not two in a row: a refusal after an accepted connection counts from one again. */
	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_NEXT_WAKE);
	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_RECOVER);
	yngest_refusal_enter(&r, T0, 1, 0);
	/* A probe after the backoff is accepted (a server mistake healed): all forgotten. */
	zassert_true(yngest_refusal_on_accepted(&r));
	zassert_false(r.refused);
	zassert_equal(yngest_refusal_wait_s(&r, T0), 0);
	zassert_false(yngest_refusal_new_cfg(&r, 2));
}

ZTEST(yngest_refusal, test_recovered_certificate_refused_again)
{
	yngest_refusal_t r = {0};

	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_NEXT_WAKE);
	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_RECOVER);
	/* The recovery gave a new certificate, which is refused as well: the first refusal of
	 * the new certificate ends the wake, the next one goes straight to the refused state
	 * without a second recovery. */
	yngest_refusal_on_recovered(&r);
	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_NEXT_WAKE);
	zassert_equal(yngest_refusal_on_refused(&r, T0 + 30, 1, 0), YNGEST_REFUSAL_REFUSED);
	zassert_true(r.refused);
	zassert_equal(yngest_refusal_wait_s(&r, T0 + 30), 3600);
}

ZTEST(yngest_refusal, test_recovery_refused_by_yngest)
{
	yngest_refusal_t r = {0};

	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_NEXT_WAKE);
	zassert_equal(yngest_refusal_on_refused(&r, T0 + 30, 1, 0), YNGEST_REFUSAL_RECOVER);
	/* 401 or 403 from the recovery endpoint: the refused state. */
	zassert_true(yngest_refusal_on_recover_failed(&r, -EACCES, T0 + 31, 1, 0));
	zassert_true(r.refused);
	zassert_equal(yngest_refusal_wait_s(&r, T0 + 31), 3600);

	/* No usable recovery key on the device: it can never recover, refused as well. */
	memset(&r, 0, sizeof(r));
	yngest_refusal_on_refused(&r, T0, 1, 0);
	zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_RECOVER);
	zassert_true(yngest_refusal_on_recover_failed(&r, -ENOENT, T0, 1, 0));
	zassert_true(r.refused);
}

/* First board run, 17 Dec 2026: the recovery could not resolve the device endpoint, and the
 * board dropped its readings as if yngest had refused it. */
ZTEST(yngest_refusal, test_recovery_without_answer_is_no_refusal)
{
	int no_verdict[] = {-EHOSTUNREACH, -ETIMEDOUT, -ECONNREFUSED, -ECONNRESET, -EAGAIN,
			    -EALREADY, -EBADMSG, -ENOMEM};

	for (size_t i = 0; i < ARRAY_SIZE(no_verdict); i++) {
		yngest_refusal_t r = {0};

		zassert_equal(yngest_refusal_on_refused(&r, T0, 1, 0), YNGEST_REFUSAL_NEXT_WAKE);
		zassert_equal(yngest_refusal_on_refused(&r, T0 + 30, 1, 0), YNGEST_REFUSAL_RECOVER);
		zassert_false(yngest_refusal_on_recover_failed(&r, no_verdict[i], T0 + 31, 1, 0),
			      "err %d", no_verdict[i]);
		zassert_false(r.refused, "err %d", no_verdict[i]);
		zassert_equal(yngest_refusal_wait_s(&r, T0 + 31), 0);
		/* The next refusal (next wake) tries the recovery again instead of giving up. */
		zassert_equal(yngest_refusal_on_refused(&r, T0 + 60, 1, 0), YNGEST_REFUSAL_RECOVER,
			      "err %d", no_verdict[i]);
		/* This time yngest answers 401: refused. */
		zassert_true(yngest_refusal_on_recover_failed(&r, -EACCES, T0 + 61, 1, 0));
		zassert_true(r.refused);
	}
}

ZTEST(yngest_refusal, test_hash)
{
	zassert_equal(yngest_refusal_hash(NULL), yngest_refusal_hash(""));
	zassert_not_equal(yngest_refusal_hash("clm_a"), yngest_refusal_hash("clm_b"));
}

ZTEST_SUITE(yngest_refusal, NULL, NULL, NULL, NULL, NULL);
