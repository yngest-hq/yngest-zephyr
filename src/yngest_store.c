/*
 * yngest Zephyr module: values kept in Zephyr settings (NVS or ZMS underneath).
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>

#include "yngest_internal.h"

int yngest_store_init(void)
{
	static bool done;

	if (done) {
		return 0;
	}
	int err = settings_subsys_init();

	if (err == 0) {
		done = true;
	}
	return err;
}

ssize_t yngest_store_get(const char *name, void *buf, size_t len)
{
	ssize_t n = settings_get_val_len(name);

	if (n <= 0) {
		return -ENOENT;
	}
	if ((size_t)n > len) {
		return -EMSGSIZE;
	}
	n = settings_load_one(name, buf, len);
	return n < 0 ? -EIO : n;
}

int yngest_store_get_str_alloc(const char *name, char **out)
{
	ssize_t n = settings_get_val_len(name);

	*out = NULL;
	if (n <= 0) {
		return -ENOENT;
	}
	char *buf = k_malloc((size_t)n + 1);

	if (buf == NULL) {
		return -ENOMEM;
	}
	ssize_t r = settings_load_one(name, buf, (size_t)n);

	if (r != n) {
		k_free(buf);
		return -EIO;
	}
	buf[n] = '\0';
	*out = buf;
	return 0;
}

int yngest_store_set(const char *name, const void *buf, size_t len)
{
	return settings_save_one(name, buf, len) == 0 ? 0 : -EIO;
}

int yngest_store_delete(const char *name)
{
	int err = settings_delete(name);

	return err == 0 || err == -ENOENT ? 0 : -EIO;
}
