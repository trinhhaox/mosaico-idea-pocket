// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ble_gatt_svc_def;
struct ble_gap_event;

/* Initialize Home Link Setup v5 core (call before NimBLE GATT registration). */
void muse_link_setup_init(const uint8_t bt_mac[6]);

/* GATT service definition for 7FDD3D1C-38EA-46CF-8B46-314ECF5F240C. */
const struct ble_gatt_svc_def *muse_link_setup_services(void);

/* Forward NimBLE GAP events (connect/disconnect/MTU/subscribe). */
void muse_link_setup_gap_event(struct ble_gap_event *event);

/* Build the 26-byte Link Setup advertisement payload (Flags + UUID + 0xFFFF mfg). */
size_t muse_link_setup_build_adv(uint8_t *out, size_t cap);

/* Persistent setup state & 32-byte token proof key K for muse_gadget_ble. */
bool muse_link_setup_is_set_up(void);
bool muse_link_setup_get_proof_key(uint8_t out_k[32]);
bool muse_link_setup_get_session_creds(char *node_id, size_t node_cap,
                                       char *access, size_t acc_cap,
                                       char *refresh, size_t ref_cap,
                                       uint8_t out_k[32], bool *has_k);
bool muse_link_setup_store_tokens(const char *access, const char *refresh);
void muse_link_setup_clear_credentials(void);

/* UI confirm prompt state & user confirmation trigger (tap or BOOT press). */
bool muse_link_setup_confirm_armed(void);
bool muse_link_setup_session_active(void);
bool muse_link_setup_confirm_now(void);
void muse_link_setup_dismiss(void);

#ifdef __cplusplus
}
#endif
