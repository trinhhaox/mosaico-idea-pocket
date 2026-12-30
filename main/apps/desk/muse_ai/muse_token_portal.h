// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Same-Wi-Fi page where the owner pastes their own Muse Gadgets SDK token. Shared builds
 * hold no token, and Muse needs one to pair. The page runs only while its screen is open. */

#define MUSE_SDK_TOKEN_CAP 64u /* vm_api.c keeps at most 63 characters */

bool muse_sdk_token_valid(const char *token);
bool muse_token_portal_start(void);
void muse_token_portal_stop(void);
/* Moves a submitted token to `out` once; false when nothing is waiting. */
bool muse_token_portal_take(char *out, size_t cap);
#ifndef ESP_PLATFORM
bool muse_token_portal_sim_submit(const char *body);
#endif
