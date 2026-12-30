// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_MODE_BOOT = 0,
    MUSE_MODE_IDLE,
    MUSE_MODE_LISTENING,
    MUSE_MODE_THINKING,
    MUSE_MODE_SPEAKING,
    MUSE_MODE_ERROR,
    MUSE_MODE_OFF,
    MUSE_MODE_COUNT,
} muse_mode_t;

#define MUSE_PX_W 64
#define MUSE_PX_H 64
#define MUSE_PIXEL_MAX_PX 512

typedef struct {
    muse_mode_t mode;
    float t;       /* seconds since start */
    float mode_t;  /* seconds in current mode */
    float level;   /* 0..1 live audio level */
    float happy;   /* 0..1 pet reaction */
    float working; /* 0 or 1 in THINKING */
} muse_pose_t;

uint32_t muse_pixel_accent(muse_mode_t mode);
uint32_t muse_pixel_working_accent(void);
void muse_pixel_set_background(uint32_t rgb);
void muse_pixel_set_size(int px);
void muse_pixel_render(const muse_pose_t *pose);
uint16_t muse_pixel_cell_rgb565(int x, int y);
void muse_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1);

#ifdef __cplusplus
}
#endif
