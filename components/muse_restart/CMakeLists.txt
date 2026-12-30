# SPDX-License-Identifier: Apache-2.0
# Lightweight shim for muse_gadget_ble when mosaico_board already owns __wrap_esp_restart_noos.
idf_component_register(
    SRCS "muse_restart_shim.c"
    INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../muse_ai/sdk/esp32/components/muse_restart/include"
    PRIV_REQUIRES esp_system
)
