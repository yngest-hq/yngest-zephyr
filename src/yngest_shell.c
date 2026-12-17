/*
 * yngest Zephyr module: shell commands to provision a board over the serial console.
 *
 *   yngest status
 *   yngest cfg set <key> <value>      write a provisioning value
 *   yngest cfg append <key> <line>    add one line (for the PEM root bundle)
 *   yngest cfg get <key>
 *   yngest cfg clear <key>
 *   yngest identity erase             forget key and certificate, enrol again next wake
 *
 * scripts/provision.py sends the same yngest_cfg.csv the ESP-IDF tutorial uses.
 * Copyright 2026 The yngest Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#include "yngest_internal.h"

static const char *const keys[] = {
	"mqtt_uri", "device_uri", "claim_code", "root_pem", "wifi_ssid", "wifi_pass",
};

static bool known_key(const struct shell *sh, const char *key)
{
	for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
		if (strcmp(key, keys[i]) == 0) {
			return true;
		}
	}
	shell_error(sh, "unknown key %s (mqtt_uri, device_uri, claim_code, root_pem, wifi_ssid, "
			"wifi_pass)", key);
	return false;
}

static bool secret_key(const char *key)
{
	return strcmp(key, "wifi_pass") == 0 || strcmp(key, "claim_code") == 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	const yngest_identity_t *id = yngest_identity_current();
	char t[32];

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "sdk %s", YNGEST_SDK_VERSION);
	if (id == NULL) {
		shell_print(sh, "not enrolled (or yngest_init() not called yet)");
	} else {
		yngest_format_time(id->not_after * 1000, t, sizeof(t));
		shell_print(sh, "device %s in %s", id->device_id, id->project_id);
		shell_print(sh, "certificate valid until %s, renewal due: %s", t,
			    yngest_cert_renewal_due() ? "yes" : "no");
	}
	shell_print(sh, "readings queued: %u", (unsigned int)yngest_queued());
	shell_print(sh, "clock %s", yngest_time_valid() ? "set" : "not set");
	if (yngest_refused()) {
		shell_print(sh, "refused by yngest (revoked or deleted), next try in %u s",
			    (unsigned int)yngest_refused_wait_s());
	}
	return 0;
}

/* Join argv[from..] with spaces, so values with spaces work without quotes. */
static char *join(size_t argc, char **argv, size_t from)
{
	size_t len = 1;

	for (size_t i = from; i < argc; i++) {
		len += strlen(argv[i]) + 1;
	}
	char *s = k_malloc(len);

	if (s == NULL) {
		return NULL;
	}
	s[0] = '\0';
	for (size_t i = from; i < argc; i++) {
		if (i > from) {
			strcat(s, " ");
		}
		strcat(s, argv[i]);
	}
	return s;
}

static int cmd_cfg_set(const struct shell *sh, size_t argc, char **argv)
{
	if (!known_key(sh, argv[1])) {
		return -EINVAL;
	}
	char *v = join(argc, argv, 2);

	if (v == NULL) {
		return -ENOMEM;
	}
	int err = yngest_provisioning_set(argv[1], v);

	k_free(v);
	if (err != 0) {
		shell_error(sh, "write failed (%d)", err);
		return err;
	}
	shell_print(sh, "ok");
	return 0;
}

static int cmd_cfg_append(const struct shell *sh, size_t argc, char **argv)
{
	if (!known_key(sh, argv[1])) {
		return -EINVAL;
	}
	char *line = join(argc, argv, 2);
	char *cur = k_malloc(CONFIG_YNGEST_ROOT_PEM_MAX);
	int err = -ENOMEM;

	if (line == NULL || cur == NULL) {
		goto out;
	}
	if (yngest_provisioning_get(argv[1], cur, CONFIG_YNGEST_ROOT_PEM_MAX) != 0) {
		cur[0] = '\0';
	}
	if (strlen(cur) + strlen(line) + 2 > CONFIG_YNGEST_ROOT_PEM_MAX) {
		shell_error(sh, "value larger than CONFIG_YNGEST_ROOT_PEM_MAX");
		err = -EMSGSIZE;
		goto out;
	}
	strcat(cur, line);
	strcat(cur, "\n");
	err = yngest_provisioning_set(argv[1], cur);
	if (err == 0) {
		shell_print(sh, "ok %u", (unsigned int)strlen(cur));
	} else {
		shell_error(sh, "write failed (%d)", err);
	}
out:
	k_free(line);
	k_free(cur);
	return err;
}

static int cmd_cfg_get(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	if (!known_key(sh, argv[1])) {
		return -EINVAL;
	}
	char *v = k_malloc(CONFIG_YNGEST_ROOT_PEM_MAX);

	if (v == NULL) {
		return -ENOMEM;
	}
	int err = yngest_provisioning_get(argv[1], v, CONFIG_YNGEST_ROOT_PEM_MAX);

	if (err != 0) {
		shell_print(sh, "(not set)");
	} else if (secret_key(argv[1])) {
		shell_print(sh, "(set, %u characters)", (unsigned int)strlen(v));
	} else {
		shell_print(sh, "%s", v);
	}
	k_free(v);
	return 0;
}

static int cmd_cfg_clear(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	if (!known_key(sh, argv[1])) {
		return -EINVAL;
	}
	int err = yngest_provisioning_set(argv[1], NULL);

	shell_print(sh, err == 0 ? "ok" : "failed");
	return err;
}

static int cmd_identity_erase(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	int err = yngest_forget_identity();

	if (err == 0) {
		shell_print(sh, "identity erased: the next wake enrols again and needs a new claim "
				"code. Reboot the board now.");
	} else {
		shell_error(sh, "erase failed (%d)", err);
	}
	return err;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_cfg,
	SHELL_CMD_ARG(set, NULL, "<key> <value>: write a provisioning value", cmd_cfg_set, 3, 16),
	SHELL_CMD_ARG(append, NULL, "<key> <line>: add one line (PEM)", cmd_cfg_append, 3, 16),
	SHELL_CMD_ARG(get, NULL, "<key>: show a value", cmd_cfg_get, 2, 0),
	SHELL_CMD_ARG(clear, NULL, "<key>: delete a value", cmd_cfg_clear, 2, 0),
	SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_identity,
	SHELL_CMD(erase, NULL, "forget key and certificate", cmd_identity_erase),
	SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_yngest,
	SHELL_CMD(status, NULL, "identity, certificate, queue and clock", cmd_status),
	SHELL_CMD(cfg, &sub_cfg, "provisioning values (yngest_cfg)", NULL),
	SHELL_CMD(identity, &sub_identity, "device identity", NULL),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(yngest, &sub_yngest, "yngest device SDK", NULL);
