# nRF5340: put the Bluetooth controller (hci_ipc) on the network core. Its RNG is the only
# entropy source the application core has. Included from each sample's sysbuild.cmake.
# Copyright 2026 The yngest Authors
# SPDX-License-Identifier: CC0-1.0

if(SB_CONFIG_NET_CORE_IMAGE_HCI_IPC)
  set(NET_APP hci_ipc)
  ExternalZephyrProject_Add(
    APPLICATION ${NET_APP}
    SOURCE_DIR  ${ZEPHYR_BASE}/samples/bluetooth/${NET_APP}
    BOARD       ${SB_CONFIG_NET_CORE_BOARD}
  )
  native_simulator_set_child_images(${DEFAULT_IMAGE} ${NET_APP})
endif()

native_simulator_set_final_executable(${DEFAULT_IMAGE})
