# Shared build setup of the yngest samples. Include it before find_package(Zephyr).
# Board specific settings live in each sample's boards/<board>.conf, which Zephyr applies
# with and without sysbuild.
# Copyright 2026 The yngest Authors
# SPDX-License-Identifier: CC0-1.0

set(YNGEST_SAMPLE_COMMON ${CMAKE_CURRENT_LIST_DIR})
list(APPEND EXTRA_CONF_FILE ${YNGEST_SAMPLE_COMMON}/yngest.conf)
