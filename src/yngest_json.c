/*
 * yngest Zephyr module: a small JSON reader without allocation.
 * Enough for the twin delta and the enrolment answer: validate, find a top-level member,
 * unescape a string, read an integer, escape a string.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "yngest_internal.h"

#define MAX_DEPTH 16

static const char *ws(const char *p, const char *e)
{
	while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
		p++;
	}
	return p;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

static const char *skip_string(const char *p, const char *e)
{
	if (p >= e || *p != '"') {
		return NULL;
	}
	for (p++; p < e; p++) {
		unsigned char c = (unsigned char)*p;

		if (c == '"') {
			return p + 1;
		}
		if (c < 0x20) {
			return NULL;
		}
		if (c == '\\') {
			p++;
			if (p >= e) {
				return NULL;
			}
			if (*p == 'u') {
				if (e - p < 5) {
					return NULL;
				}
				for (int i = 1; i <= 4; i++) {
					if (hexval(p[i]) < 0) {
						return NULL;
					}
				}
				p += 4;
			} else if (strchr("\"\\/bfnrt", *p) == NULL) {
				return NULL;
			}
		}
	}
	return NULL;
}

static const char *skip_number(const char *p, const char *e)
{
	const char *s;

	if (p < e && *p == '-') {
		p++;
	}
	if (p >= e) {
		return NULL;
	}
	if (*p == '0') {
		p++;
	} else if (*p >= '1' && *p <= '9') {
		while (p < e && *p >= '0' && *p <= '9') {
			p++;
		}
	} else {
		return NULL;
	}
	if (p < e && *p == '.') {
		p++;
		s = p;
		while (p < e && *p >= '0' && *p <= '9') {
			p++;
		}
		if (p == s) {
			return NULL;
		}
	}
	if (p < e && (*p == 'e' || *p == 'E')) {
		p++;
		if (p < e && (*p == '+' || *p == '-')) {
			p++;
		}
		s = p;
		while (p < e && *p >= '0' && *p <= '9') {
			p++;
		}
		if (p == s) {
			return NULL;
		}
	}
	return p;
}

static const char *skip_literal(const char *p, const char *e, const char *lit)
{
	size_t n = strlen(lit);

	if ((size_t)(e - p) < n || memcmp(p, lit, n) != 0) {
		return NULL;
	}
	return p + n;
}

static const char *skip_value(const char *p, const char *e, int depth)
{
	if (depth > MAX_DEPTH) {
		return NULL;
	}
	p = ws(p, e);
	if (p >= e) {
		return NULL;
	}
	switch (*p) {
	case '"':
		return skip_string(p, e);
	case 't':
		return skip_literal(p, e, "true");
	case 'f':
		return skip_literal(p, e, "false");
	case 'n':
		return skip_literal(p, e, "null");
	case '{':
		p = ws(p + 1, e);
		if (p < e && *p == '}') {
			return p + 1;
		}
		for (;;) {
			p = skip_string(ws(p, e), e);
			if (p == NULL) {
				return NULL;
			}
			p = ws(p, e);
			if (p >= e || *p != ':') {
				return NULL;
			}
			p = skip_value(p + 1, e, depth + 1);
			if (p == NULL) {
				return NULL;
			}
			p = ws(p, e);
			if (p < e && *p == ',') {
				p++;
				continue;
			}
			return p < e && *p == '}' ? p + 1 : NULL;
		}
	case '[':
		p = ws(p + 1, e);
		if (p < e && *p == ']') {
			return p + 1;
		}
		for (;;) {
			p = skip_value(p, e, depth + 1);
			if (p == NULL) {
				return NULL;
			}
			p = ws(p, e);
			if (p < e && *p == ',') {
				p++;
				continue;
			}
			return p < e && *p == ']' ? p + 1 : NULL;
		}
	default:
		return skip_number(p, e);
	}
}

bool yngest_json_valid(const char *s, size_t len)
{
	const char *e = s + len;
	const char *p = skip_value(s, e, 0);

	return p != NULL && ws(p, e) == e;
}

bool yngest_json_is_object(const char *s, size_t len)
{
	const char *e = s + len;

	return yngest_json_valid(s, len) && *ws(s, e) == '{';
}

int yngest_json_member(const char *obj, size_t len, const char *key, const char **val,
		       size_t *val_len)
{
	const char *e = obj + len;
	const char *p = ws(obj, e);
	size_t klen = strlen(key);

	if (p >= e || *p != '{') {
		return -EINVAL;
	}
	p = ws(p + 1, e);
	if (p < e && *p == '}') {
		return -ENOENT;
	}
	for (;;) {
		const char *ks = ws(p, e);
		const char *ke = skip_string(ks, e);

		if (ke == NULL) {
			return -EINVAL;
		}
		/* Keys are compared raw: the keys yngest reads contain no escapes. */
		bool match = (size_t)(ke - ks - 2) == klen && memcmp(ks + 1, key, klen) == 0;

		p = ws(ke, e);
		if (p >= e || *p != ':') {
			return -EINVAL;
		}
		const char *vs = ws(p + 1, e);
		const char *ve = skip_value(vs, e, 1);

		if (ve == NULL) {
			return -EINVAL;
		}
		if (match) {
			*val = vs;
			*val_len = (size_t)(ve - vs);
			return 0;
		}
		p = ws(ve, e);
		if (p < e && *p == ',') {
			p++;
			continue;
		}
		return p < e && *p == '}' ? -ENOENT : -EINVAL;
	}
}

static int put_utf8(char *out, size_t out_len, size_t *n, uint32_t cp)
{
	char b[3];
	size_t k;

	if (cp < 0x80) {
		b[0] = (char)cp;
		k = 1;
	} else if (cp < 0x800) {
		b[0] = (char)(0xC0 | (cp >> 6));
		b[1] = (char)(0x80 | (cp & 0x3F));
		k = 2;
	} else {
		b[0] = (char)(0xE0 | (cp >> 12));
		b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		b[2] = (char)(0x80 | (cp & 0x3F));
		k = 3;
	}
	if (*n + k >= out_len) {
		return -ENOMEM;
	}
	memcpy(out + *n, b, k);
	*n += k;
	return 0;
}

int yngest_json_string(const char *val, size_t val_len, char *out, size_t out_len)
{
	const char *e = val + val_len;
	size_t n = 0;

	if (out_len == 0 || skip_string(val, e) != e) {
		return -EINVAL;
	}
	for (const char *p = val + 1; p < e - 1; p++) {
		uint32_t cp = (unsigned char)*p;

		if (cp == '\\') {
			p++;
			switch (*p) {
			case 'b':
				cp = '\b';
				break;
			case 'f':
				cp = '\f';
				break;
			case 'n':
				cp = '\n';
				break;
			case 'r':
				cp = '\r';
				break;
			case 't':
				cp = '\t';
				break;
			case 'u':
				cp = (uint32_t)(hexval(p[1]) << 12 | hexval(p[2]) << 8 |
						hexval(p[3]) << 4 | hexval(p[4]));
				p += 4;
				if (cp >= 0xD800 && cp <= 0xDFFF) {
					cp = '?'; /* surrogate pairs are not needed here */
				}
				break;
			default:
				cp = (unsigned char)*p; /* \" \\ \/ */
				break;
			}
		}
		if (put_utf8(out, out_len, &n, cp) != 0) {
			return -ENOMEM;
		}
	}
	out[n] = '\0';
	return (int)n;
}

int yngest_json_int64(const char *val, size_t val_len, int64_t *out)
{
	const char *p = val;
	const char *e = val + val_len;
	bool neg = false;
	int64_t v = 0;

	if (skip_number(p, e) != e) {
		return -EINVAL;
	}
	if (*p == '-') {
		neg = true;
		p++;
	}
	for (; p < e && *p >= '0' && *p <= '9'; p++) {
		if (v > (INT64_MAX - 9) / 10) {
			return -ERANGE;
		}
		v = v * 10 + (*p - '0');
	}
	/* A fraction or exponent is not an integer. "3.0" is accepted as 3. */
	for (; p < e; p++) {
		if (*p == 'e' || *p == 'E' || (*p >= '1' && *p <= '9')) {
			return -EINVAL;
		}
	}
	*out = neg ? -v : v;
	return 0;
}

int yngest_json_escape(const char *in, char *out, size_t out_len)
{
	static const char hex[] = "0123456789abcdef";
	size_t n = 0;

	for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
		char b[6];
		size_t k = 2;

		b[0] = '\\';
		switch (*p) {
		case '"':
			b[1] = '"';
			break;
		case '\\':
			b[1] = '\\';
			break;
		case '\n':
			b[1] = 'n';
			break;
		case '\r':
			b[1] = 'r';
			break;
		case '\t':
			b[1] = 't';
			break;
		default:
			if (*p < 0x20) {
				b[1] = 'u';
				b[2] = '0';
				b[3] = '0';
				b[4] = hex[*p >> 4];
				b[5] = hex[*p & 0xF];
				k = 6;
			} else {
				b[0] = (char)*p;
				k = 1;
			}
			break;
		}
		if (n + k >= out_len) {
			return -ENOMEM;
		}
		memcpy(out + n, b, k);
		n += k;
	}
	if (out_len == 0) {
		return -ENOMEM;
	}
	out[n] = '\0';
	return (int)n;
}

/* ---------- public readers ---------- */

static int member(const char *json, const char *key, const char **v, size_t *vl)
{
	if (json == NULL || key == NULL) {
		return -EINVAL;
	}
	return yngest_json_member(json, strlen(json), key, v, vl);
}

int yngest_json_get_string(const char *json, const char *key, char *out, size_t len)
{
	const char *v;
	size_t vl;
	int err = member(json, key, &v, &vl);

	if (err != 0) {
		return err;
	}
	if (*v != '"') {
		return -EINVAL;
	}
	err = yngest_json_string(v, vl, out, len);
	return err < 0 ? err : 0;
}

int yngest_json_get_int(const char *json, const char *key, int64_t *out)
{
	const char *v;
	size_t vl;
	int err = member(json, key, &v, &vl);

	return err != 0 ? err : yngest_json_int64(v, vl, out);
}

int yngest_json_get_bool(const char *json, const char *key, bool *out)
{
	const char *v;
	size_t vl;
	int err = member(json, key, &v, &vl);

	if (err != 0) {
		return err;
	}
	if (vl == 4 && memcmp(v, "true", 4) == 0) {
		*out = true;
		return 0;
	}
	if (vl == 5 && memcmp(v, "false", 5) == 0) {
		*out = false;
		return 0;
	}
	return -EINVAL;
}

/* ---------- renew request ---------- */

int yngest_renew_request_id(const char *desired, size_t len, int64_t version, char *out,
			    size_t out_len)
{
	const char *v;
	size_t vl;

	if (desired == NULL || out == NULL || out_len < YNGEST_RENEW_ID_MAX + 1 ||
	    !yngest_json_is_object(desired, len)) {
		return -EINVAL;
	}
	out[0] = '\0';
	if (yngest_json_member(desired, len, "renew_request", &v, &vl) == 0 && *v == '"') {
		int n = yngest_json_string(v, vl, out, YNGEST_RENEW_ID_MAX + 1);

		if (n > 0) {
			return 0;
		}
		out[0] = '\0';
	}
	/* The older form: renew_early true, one renewal per twin version. */
	if (yngest_json_member(desired, len, "renew_early", &v, &vl) == 0 && vl == 4 &&
	    memcmp(v, "true", 4) == 0) {
		snprintf(out, out_len, "%lld", (long long)version);
		return 0;
	}
	return -ENOENT;
}
