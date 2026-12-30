// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_CLOUD_NO_TOKEN = 0,
    MUSE_CLOUD_OFFLINE,
    MUSE_CLOUD_CONNECTING,
    MUSE_CLOUD_READY,
    MUSE_CLOUD_AUTH_ERR,
    MUSE_CLOUD_NET_ERR,
} muse_cloud_state_t;

typedef struct {
    muse_cloud_state_t state;
    bool token_present;
    int http_status;
    uint32_t last_sync_ms;
    char vm_id[48];
    char vm_name[48];
    char vm_url[96];
} muse_cloud_status_t;

void muse_cloud_init(void);
void muse_cloud_deinit(void);
void muse_cloud_set_wifi_online(bool online);
void muse_cloud_request_sync(void);
bool muse_cloud_set_token(const char *token);
/* The SDK token pairing sends: the stored one, else the build's; NULL when there is none. */
const char *muse_cloud_sdk_token(void);
void muse_cloud_get_status(muse_cloud_status_t *out);

#ifdef __cplusplus
}
#endif
