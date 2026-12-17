# yngest Zephyr module
# Copyright 2026 The yngest Authors
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_YNGEST)
  zephyr_include_directories(include)

  zephyr_library_named(yngest)
  zephyr_library_sources(
    src/yngest.c
    src/yngest_identity.c
    src/yngest_csr.c
    src/yngest_json.c
    src/yngest_refusal.c
    src/yngest_store.c
    src/yngest_util.c
  )
  zephyr_library_sources_ifdef(CONFIG_YNGEST_SHELL src/yngest_shell.c)
  zephyr_library_sources_ifdef(CONFIG_YNGEST_BT_ENTROPY src/yngest_bt_entropy.c)
  zephyr_library_include_directories(src)

  # Optional device root bundle compiled in as a fallback.
  if(NOT "${CONFIG_YNGEST_ROOT_PEM_FILE}" STREQUAL "")
    set(yngest_root_pem ${CONFIG_YNGEST_ROOT_PEM_FILE})
    if(NOT IS_ABSOLUTE ${yngest_root_pem})
      set(yngest_root_pem ${APPLICATION_SOURCE_DIR}/${yngest_root_pem})
    endif()
    if(NOT EXISTS ${yngest_root_pem})
      message(FATAL_ERROR "CONFIG_YNGEST_ROOT_PEM_FILE: ${yngest_root_pem} does not exist")
    endif()
    set(yngest_gen_dir ${CMAKE_CURRENT_BINARY_DIR}/yngest_generated)
    generate_inc_file_for_target(yngest ${yngest_root_pem} ${yngest_gen_dir}/yngest_root_pem.inc)
    zephyr_library_include_directories(${yngest_gen_dir})
    zephyr_library_compile_definitions(YNGEST_HAVE_EMBEDDED_ROOT=1)
  endif()
endif()
