// SPDX-License-Identifier: Apache-2.0
#pragma once

/* Call once before muse_chat_start(): the chat session then registers this device with Muse
 * whenever it connects, and keeps it registered. */
void muse_presence_init(void);
