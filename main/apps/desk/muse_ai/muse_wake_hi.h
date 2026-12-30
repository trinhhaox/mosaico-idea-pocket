// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_WAKE_CMD_NONE = 0,
    MUSE_WAKE_CMD_HI_MUSE = 1,
    MUSE_WAKE_CMD_HEY_MUSE = 2,
    MUSE_WAKE_CMD_STOP_MUSE = 3,
} muse_wake_cmd_t;

typedef void (*muse_wake_cb_t)(muse_wake_cmd_t cmd, float prob);

/* Initialize offline "Hi Muse" / "Hey Muse" / "Stop Muse" detector (PSRAM task). */
void muse_wake_hi_init(muse_wake_cb_t cb);

/* Lock-free feed of 16 kHz mono PCM from ES8311 mic_tap_cb. */
void muse_wake_hi_feed(const int16_t *mono_pcm, size_t sample_count);

/* Pause detection while Muse is actively capturing or playing reply audio. */
void muse_wake_hi_set_paused(bool paused);

/* True when the offline MultiNet7 EN detector is loaded and running. */
bool muse_wake_hi_is_ready(void);

#ifdef __cplusplus
}
#endif
