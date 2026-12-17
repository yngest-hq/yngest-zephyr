/*
 * yngest Zephyr module: PKCS#10 certificate request for a PSA key.
 * Written by hand in DER so it works with any PSA Crypto provider (Mbed TLS, TF-M, a
 * secure element driver) and never needs the private key outside PSA.
 * Also the PEM public key and the signature of a recovery request.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "yngest_internal.h"

#define DER_MAX 320

/* SEQUENCE { SET { SEQUENCE { OID commonName, UTF8String "yngest-device" } } }
 * The server sets the real subject (the device id). */
static const uint8_t subject[] = {
	0x30, 0x18, 0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x0d,
	'y', 'n', 'g', 'e', 's', 't', '-', 'd', 'e', 'v', 'i', 'c', 'e',
};

/* SubjectPublicKeyInfo header for an uncompressed P-256 point:
 * SEQUENCE { SEQUENCE { OID ecPublicKey, OID prime256v1 }, BIT STRING (66 bytes) } */
static const uint8_t spki_prefix[] = {
	0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
	0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00,
};

/* AlgorithmIdentifier ecdsa-with-SHA256 */
static const uint8_t sig_alg[] = {
	0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02,
};

static size_t der_header(uint8_t *out, uint8_t tag, size_t len)
{
	out[0] = tag;
	if (len < 0x80) {
		out[1] = (uint8_t)len;
		return 2;
	}
	if (len < 0x100) {
		out[1] = 0x81;
		out[2] = (uint8_t)len;
		return 3;
	}
	out[1] = 0x82;
	out[2] = (uint8_t)(len >> 8);
	out[3] = (uint8_t)len;
	return 4;
}

/* Wrap buf[0..*len) into a TLV in place. */
static int der_wrap(uint8_t *buf, size_t cap, size_t *len, uint8_t tag)
{
	uint8_t h[4];
	size_t hl = der_header(h, tag, *len);

	if (*len + hl > cap) {
		return -ENOMEM;
	}
	memmove(buf + hl, buf, *len);
	memcpy(buf, h, hl);
	*len += hl;
	return 0;
}

static size_t der_uint(const uint8_t *v, size_t n, uint8_t *out)
{
	while (n > 1 && v[0] == 0 && !(v[1] & 0x80)) {
		v++;
		n--;
	}
	size_t pad = (v[0] & 0x80) ? 1 : 0;

	out[0] = 0x02;
	out[1] = (uint8_t)(n + pad);
	out[2] = 0;
	memcpy(out + 2 + pad, v, n);
	return 2 + pad + n;
}

size_t yngest_der_ecdsa_sig(const uint8_t rs[64], uint8_t out[72])
{
	uint8_t tmp[70];
	size_t n = der_uint(rs, 32, tmp);

	n += der_uint(rs + 32, 32, tmp + n);
	out[0] = 0x30;
	out[1] = (uint8_t)n;
	memcpy(out + 2, tmp, n);
	return n + 2;
}

int yngest_base64(const uint8_t *in, size_t len, char *out, size_t out_len)
{
	static const char tbl[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t need = (len + 2) / 3 * 4;
	size_t o = 0;

	if (need + 1 > out_len) {
		return -ENOMEM;
	}
	for (size_t i = 0; i < len; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16;

		if (i + 1 < len) {
			v |= (uint32_t)in[i + 1] << 8;
		}
		if (i + 2 < len) {
			v |= in[i + 2];
		}
		out[o++] = tbl[(v >> 18) & 0x3F];
		out[o++] = tbl[(v >> 12) & 0x3F];
		out[o++] = i + 1 < len ? tbl[(v >> 6) & 0x3F] : '=';
		out[o++] = i + 2 < len ? tbl[v & 0x3F] : '=';
	}
	out[o] = '\0';
	return (int)o;
}

/* PEM with the given label: base64 in lines of 64 characters. Returns the length. */
static int pem_encode(const char *label, const uint8_t *der, size_t n, char *pem, size_t pem_len)
{
	char b64[(DER_MAX + 2) / 3 * 4 + 1];
	int bl = yngest_base64(der, n, b64, sizeof(b64));

	if (bl < 0) {
		return bl;
	}
	int o = snprintf(pem, pem_len, "-----BEGIN %s-----\n", label);

	if (o < 0 || (size_t)o >= pem_len) {
		return -ENOMEM;
	}
	for (int i = 0; i < bl; i += 64) {
		size_t k = (size_t)(bl - i) < 64 ? (size_t)(bl - i) : 64;

		if ((size_t)o + k + 2 > pem_len) {
			return -ENOMEM;
		}
		memcpy(pem + o, b64 + i, k);
		o += (int)k;
		pem[o++] = '\n';
	}
	int t = snprintf(pem + o, pem_len - (size_t)o, "-----END %s-----\n", label);

	if (t < 0 || (size_t)t >= pem_len - (size_t)o) {
		return -ENOMEM;
	}
	return o + t;
}

int yngest_csr_pem(psa_key_id_t key, char *pem, size_t pem_len)
{
	uint8_t der[DER_MAX];
	uint8_t pub[65];
	uint8_t rs[64];
	uint8_t sig[72];
	size_t pub_len, rs_len, n = 0;
	psa_status_t st;

	st = psa_export_public_key(key, pub, sizeof(pub), &pub_len);
	if (st != PSA_SUCCESS || pub_len != sizeof(pub)) {
		return -EIO;
	}

	/* CertificationRequestInfo */
	static const uint8_t version[] = {0x02, 0x01, 0x00};

	memcpy(der + n, version, sizeof(version));
	n += sizeof(version);
	memcpy(der + n, subject, sizeof(subject));
	n += sizeof(subject);
	memcpy(der + n, spki_prefix, sizeof(spki_prefix));
	n += sizeof(spki_prefix);
	memcpy(der + n, pub, sizeof(pub));
	n += sizeof(pub);
	der[n++] = 0xa0; /* attributes [0] IMPLICIT SET, empty */
	der[n++] = 0x00;
	if (der_wrap(der, sizeof(der), &n, 0x30) != 0) {
		return -ENOMEM;
	}
	size_t cri_len = n;

	st = psa_sign_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), der, cri_len, rs, sizeof(rs),
			      &rs_len);
	if (st != PSA_SUCCESS || rs_len != sizeof(rs)) {
		return -EIO;
	}
	size_t sig_len = yngest_der_ecdsa_sig(rs, sig);

	if (n + sizeof(sig_alg) + 3 + sig_len + 4 > sizeof(der)) {
		return -ENOMEM;
	}
	memcpy(der + n, sig_alg, sizeof(sig_alg));
	n += sizeof(sig_alg);
	n += der_header(der + n, 0x03, sig_len + 1);
	der[n++] = 0x00; /* no unused bits */
	memcpy(der + n, sig, sig_len);
	n += sig_len;
	if (der_wrap(der, sizeof(der), &n, 0x30) != 0) {
		return -ENOMEM;
	}

	return pem_encode("CERTIFICATE REQUEST", der, n, pem, pem_len);
}

int yngest_pubkey_pem(psa_key_id_t key, char *pem, size_t pem_len)
{
	uint8_t der[sizeof(spki_prefix) + 65];
	size_t pub_len;

	memcpy(der, spki_prefix, sizeof(spki_prefix));
	if (psa_export_public_key(key, der + sizeof(spki_prefix), 65, &pub_len) != PSA_SUCCESS ||
	    pub_len != 65) {
		return -EIO;
	}
	return pem_encode("PUBLIC KEY", der, sizeof(der), pem, pem_len);
}

int yngest_recovery_text(const char *device_id, const char *ts, const char *csr_pem, char *out,
			 size_t out_len)
{
	static const char digits[] = "0123456789abcdef";
	uint8_t hash[32];
	char hex[65];
	size_t hash_len;

	if (psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)csr_pem, strlen(csr_pem), hash,
			     sizeof(hash), &hash_len) != PSA_SUCCESS ||
	    hash_len != sizeof(hash)) {
		return -EIO;
	}
	for (size_t i = 0; i < sizeof(hash); i++) {
		hex[2 * i] = digits[hash[i] >> 4];
		hex[2 * i + 1] = digits[hash[i] & 0x0f];
	}
	hex[64] = '\0';
	int n = snprintf(out, out_len, "yngest-recover-v1\n%s\n%s\n%s", device_id, ts, hex);

	return n < 0 || (size_t)n >= out_len ? -ENOMEM : n;
}

int yngest_recovery_sign(psa_key_id_t key, const char *device_id, const char *ts,
			 const char *csr_pem, char *sig_b64, size_t sig_b64_len)
{
	char text[192];
	uint8_t rs[64];
	uint8_t sig[72];
	size_t rs_len;
	int n = yngest_recovery_text(device_id, ts, csr_pem, text, sizeof(text));

	if (n < 0) {
		return n;
	}
	if (psa_sign_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), (const uint8_t *)text, (size_t)n,
			     rs, sizeof(rs), &rs_len) != PSA_SUCCESS ||
	    rs_len != sizeof(rs)) {
		return -EIO;
	}
	return yngest_base64(sig, yngest_der_ecdsa_sig(rs, sig), sig_b64, sig_b64_len);
}
