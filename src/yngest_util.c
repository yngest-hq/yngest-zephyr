/*
 * yngest Zephyr module: time, backoff and URI helpers.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <zephyr/random/random.h>
#include <zephyr/sys/clock.h>

#include "yngest_internal.h"

/* ---------- civil dates without libc time functions ---------- */

static int64_t days_from_civil(int64_t y, unsigned int m, unsigned int d)
{
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned int yoe = (unsigned int)(y - era * 400);
	const unsigned int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

	return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y, unsigned int *m, unsigned int *d)
{
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned int doe = (unsigned int)(z - era * 146097);
	const unsigned int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const unsigned int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned int mp = (5 * doy + 2) / 153;

	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (int)(yoe + era * 400 + (*m <= 2));
}

static int digits(const char *s, int n)
{
	int v = 0;

	for (int i = 0; i < n; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return -1;
		}
		v = v * 10 + (s[i] - '0');
	}
	return v;
}

int64_t yngest_parse_time(const char *s)
{
	if (s == NULL || strlen(s) < 19 || s[4] != '-' || s[7] != '-' ||
	    (s[10] != 'T' && s[10] != 't') || s[13] != ':' || s[16] != ':') {
		return -1;
	}
	int y = digits(s, 4), mo = digits(s + 5, 2), d = digits(s + 8, 2);
	int h = digits(s + 11, 2), mi = digits(s + 14, 2), se = digits(s + 17, 2);

	if (y < 0 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 ||
	    mi > 59 || se < 0 || se > 60) {
		return -1;
	}
	/* The server always answers in UTC ("Z"). */
	return days_from_civil(y, (unsigned int)mo, (unsigned int)d) * 86400 + h * 3600 +
	       mi * 60 + se;
}

void yngest_format_time(int64_t ms, char *out, size_t len)
{
	int64_t sec = ms / 1000;
	int64_t days = sec / 86400;
	int64_t rem = sec % 86400;
	int y;
	unsigned int m, d;

	if (rem < 0) {
		rem += 86400;
		days--;
	}
	civil_from_days(days, &y, &m, &d);
	snprintf(out, len, "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ", y, m, d, (int)(rem / 3600),
		 (int)(rem / 60 % 60), (int)(rem % 60), (int)(ms % 1000));
}

int64_t yngest_now_ms(void)
{
	struct timespec ts;

	if (sys_clock_gettime(SYS_CLOCK_REALTIME, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool yngest_time_valid(void)
{
	return yngest_now_ms() / 1000 >= YNGEST_MIN_VALID_TIME;
}

int yngest_set_time(int64_t sec, uint32_t usec)
{
	struct timespec ts = {
		.tv_sec = (time_t)sec,
		.tv_nsec = (long)usec * 1000L,
	};

	return sys_clock_settime(SYS_CLOCK_REALTIME, &ts);
}

uint32_t yngest_backoff_ms(uint32_t attempt, uint32_t base_ms, uint32_t cap_ms)
{
	uint64_t d = base_ms;

	for (uint32_t i = 0; i < attempt && d < cap_ms; i++) {
		d *= 2;
	}
	if (d > cap_ms) {
		d = cap_ms;
	}
	return d == 0 ? 0 : sys_rand32_get() % (uint32_t)(d + 1);
}

bool yngest_renewal_due_at(int64_t now, int64_t not_after, int64_t window_opens)
{
	int64_t opens = window_opens;

	if (not_after <= 0) {
		return false;
	}
	if (opens <= 0 || opens > not_after - 28 * 24 * 3600) {
		/* No window from the server, or a later one: at the latest four weeks before
		 * the end. */
		opens = not_after - 28 * 24 * 3600;
	}
	return now >= opens;
}

/* ---------- URIs ---------- */

int yngest_uri_parse(const char *uri, yngest_uri_t *out)
{
	const char *p;
	const char *default_port;

	memset(out, 0, sizeof(*out));
	if (uri == NULL) {
		return -EINVAL;
	}
	if (strncmp(uri, "mqtts://", 8) == 0) {
		p = uri + 8;
		default_port = "8883";
		out->tls = true;
	} else if (strncmp(uri, "https://", 8) == 0) {
		p = uri + 8;
		default_port = "443";
		out->tls = true;
	} else {
		/* Plain mqtt:// and http:// are refused on purpose: the device always uses TLS. */
		return -EINVAL;
	}
	const char *host_end;
	const char *port_start = NULL;

	if (*p == '[') {
		/* IPv6 literal */
		host_end = strchr(p, ']');
		if (host_end == NULL) {
			return -EINVAL;
		}
		p++;
		if (host_end[1] == ':') {
			port_start = host_end + 2;
		}
	} else {
		host_end = p + strcspn(p, ":/");
		if (*host_end == ':') {
			port_start = host_end + 1;
		}
	}
	size_t hl = (size_t)(host_end - p);

	if (hl == 0 || hl >= sizeof(out->host)) {
		return -EINVAL;
	}
	memcpy(out->host, p, hl);
	const char *rest = *host_end == ']' ? host_end + 1 : host_end;

	if (port_start != NULL) {
		size_t pl = strcspn(port_start, "/");

		if (pl == 0 || pl >= sizeof(out->port)) {
			return -EINVAL;
		}
		memcpy(out->port, port_start, pl);
		rest = port_start + pl;
	} else {
		strcpy(out->port, default_port);
	}
	out->path = *rest == '/' ? rest : "";
	return 0;
}
