# Copyright 2026 The yngest Authors
# SPDX-License-Identifier: CC0-1.0
cmake_minimum_required(VERSION 3.20.0)

include(${CMAKE_CURRENT_LIST_DIR}/../common/yngest_sample.cmake)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(yngest_wake_loop)

target_sources(app PRIVATE src/main.c ${YNGEST_SAMPLE_COMMON}/sample_net.c)
target_include_directories(app PRIVATE ${YNGEST_SAMPLE_COMMON})
