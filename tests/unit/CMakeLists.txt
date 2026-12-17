# Copyright 2026 The yngest Authors
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(yngest_unit)

# The pure parts of the module, without networking.
set(YNGEST_DIR ${CMAKE_CURRENT_LIST_DIR}/../..)
target_sources(app PRIVATE
  src/main.c
  ${YNGEST_DIR}/src/yngest_json.c
  ${YNGEST_DIR}/src/yngest_util.c
  ${YNGEST_DIR}/src/yngest_csr.c
  ${YNGEST_DIR}/src/yngest_refusal.c
)
target_include_directories(app PRIVATE ${YNGEST_DIR}/include ${YNGEST_DIR}/src)
