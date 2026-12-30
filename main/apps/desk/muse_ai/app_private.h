// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp_app.h"
#include "mp_components.h"
#include "mp_store.h"
#include "mp_theme.h"
#include "mp_ui.h"
#include "muse_ble_bridge.h"
#include "muse_cloud.h"
#include "mp_transfer_http.h"

#include <stdbool.h>
#include <stdint.h>

#define MUSE_PREFS_MAGIC        0xA5u
#define MUSE_PREFS_VERSION      1u

#define MUSE_FLAG_BG_EXCLUSIVE  (1u << 0) /* Option B: hold mic/speaker in background, suppress XiaoZhi */
#define MUSE_FLAG_SPEAKER_ON    (1u << 1)
#define MUSE_FLAG_BLE_PAIRED    (1u << 2)

#define MUSE_NEED_TOKEN_VI "Chạm bánh răng → Máy chủ Muse để nhập SDK Token"
#define MUSE_NEED_TOKEN_EN "Tap the gear → Muse Cloud to add your SDK token"
#define MUSE_NEED_TOKEN_ZH "点击齿轮 → Muse 云端，填写 SDK 令牌"

#define MUSE_QR_SIZE            200
#define MUSE_QR_STRIDE          ((MUSE_QR_SIZE + 7) / 8)

/* Official Muse AI palette from projects/muse_ai (muse_home.c & cover.png) */
#define MUSE_RGB_BG             0x0A0B10u
#define MUSE_RGB_CARD           0x1A1530u
#define MUSE_RGB_CARD_ALT       0x221C3Du
#define MUSE_RGB_TEXT           0xF2EFFFu
#define MUSE_RGB_DIM            0x8B84A8u
#define MUSE_RGB_TEAL_DARK      0x0F2B2Eu
#define MUSE_RGB_TEAL_MID       0x154145u
#define MUSE_RGB_TEAL_FACE      0x1C5A5Eu
#define MUSE_RGB_OK             0x4BE6C4u
#define MUSE_RGB_CALL           0x2FBF71u
#define MUSE_RGB_CALL_PRESSED   0x249A5Au
#define MUSE_RGB_CALL_OFF       0x232328u
#define MUSE_RGB_SPEAKER        0x2E2552u
#define MUSE_RGB_MUTED          0x8E2426u
#define MUSE_RGB_ACCENT         0xA77DFFu
#define MUSE_RGB_RIM_IDLE       0x26756Cu
#define MUSE_RGB_BAR_TRACK      0x262B3Du

typedef enum {
    MUSE_LANG_AUTO = 0,
    MUSE_LANG_VI   = 1,
    MUSE_LANG_EN   = 2,
    MUSE_LANG_ZH   = 3,
} muse_lang_t;

typedef enum {
    MUSE_TAB_TALK   = 0,
    MUSE_TAB_CAMERA = 1,
    MUSE_TAB_SETUP  = 2,
    MUSE_TAB_COUNT  = 3,
} muse_tab_t;

typedef enum {
    MUSE_VOICE_IDLE = 0,
    MUSE_VOICE_LISTENING,
    MUSE_VOICE_THINKING,
    MUSE_VOICE_SPEAKING,
} muse_voice_state_t;

typedef enum {
    MUSE_BLE_IDLE = 0,
    MUSE_BLE_ADVERTISING,
    MUSE_BLE_CONNECTED,
} muse_ble_state_t;

/* Exactly 16 bytes — matches MP_APP_DATA_BYTES for NVS persistence. */
typedef struct {
    uint8_t magic;
    uint8_t version;
    uint8_t lang;
    uint8_t flags;
    uint32_t voice_turns;
    uint32_t reserved0;
    uint32_t reserved1;
} muse_ai_prefs_t;

_Static_assert(sizeof(muse_ai_prefs_t) <= MP_APP_DATA_BYTES,
               "muse_ai_prefs_t must fit inside MP_APP_DATA_BYTES");

/* Read-only snapshot copied out of the background service into foreground UI. */
typedef struct {
    muse_voice_state_t voice_state;
    muse_ble_state_t ble_state;
    bool ble_ptt_ready;
    uint8_t ble_link_state;
    bool live_call_active;
    bool ptt_active;
    bool xiaozhi_suppressed;
    bool wifi_online;
    bool bg_exclusive;
    bool speaker_on;
    bool token_set;
    bool pair_confirm_armed;
    bool setup_complete;
    uint8_t mic_level;       /* 0..100 */
    uint8_t spk_level;       /* 0..100 */
    uint32_t voice_turns;
    uint32_t cam_snap_count;
    muse_cloud_state_t cloud_state;
    int cloud_http_status;
    bool connecting;         /* reaching Muse for this conversation; not listening yet */
    bool asleep;             /* only the Muse phone app can wake Muse; caption_ai says so */
    bool notice_active;      /* caption_ai says why the last conversation ended */
    char vm_name[48];
    char ble_device_name[28];
    char caption_user[96];
    char caption_ai[MUSE_CAPTION_MAX];
} muse_bg_snapshot_t;

/* Foreground arena state (<= 64 KiB, zero persistent pointers). */
typedef struct {
    muse_ai_prefs_t prefs;
    muse_bg_snapshot_t snap;
    uint8_t tab;
    uint32_t anim_ms;
    uint32_t mode_enter_ms;
    muse_voice_state_t last_vs;
    float happy;
    bool call_pressed;
    bool spk_pressed;
    bool cam_pressed;
    int8_t setup_pressed_row;
    bool has_last_tap;
    int16_t last_tap_x, last_tap_y;
    uint32_t last_tap_ms;
    bool token_portal;       /* the SDK token page is running and its QR is on screen */
    bool qr_ready;
    mp_transfer_http_status_t http_st;
    char qr_text[sizeof(((mp_transfer_http_status_t *)0)->qr_url)];
    uint8_t qr_bits[MUSE_QR_SIZE * MUSE_QR_STRIDE];
} app_state_t;

/* Shared geometry boxes (Muse AI 480x480 layout, synced between view.c and app.c). */
static const mp_box_t muse_back_box     = { 24,  22,  60,  52};
static const mp_box_t muse_lang_box     = {326,  28,  62,  40};
static const mp_box_t muse_gear_box     = {396,  24,  56,  48};

static const mp_box_t muse_avatar_box   = {130,  76, 220, 208};
static const mp_box_t muse_spk_btn      = { 34, 372,  76,  76};
static const mp_box_t muse_call_btn     = {370, 372,  76,  76};
static const mp_box_t muse_dots_box     = {160, 412, 160,  46};

static const mp_box_t muse_cam_view_box = { 32,  86, 416, 246};
static const mp_box_t muse_cam_snap_btn = { 36, 348, 408,  60};

static const mp_box_t muse_setup_rows[4] = {
    {28,  86, 424, 72}, /* 0: Language (VI / EN / ZH) */
    {28, 168, 424, 72}, /* 1: Background Exclusive (Hold Mic/Speaker) */
    {28, 250, 424, 72}, /* 2: Bluetooth BLE Pairing */
    {28, 332, 424, 72}, /* 3: Wi-Fi & SDK Token */
};

static inline muse_lang_t muse_effective_lang(const mp_ctx_t *ctx, uint8_t pref_lang)
{
    if (pref_lang == MUSE_LANG_VI) return MUSE_LANG_VI;
    if (pref_lang == MUSE_LANG_EN) return MUSE_LANG_EN;
    if (pref_lang == MUSE_LANG_ZH) return MUSE_LANG_ZH;
    return (ctx && ctx->lang_en) ? MUSE_LANG_EN : MUSE_LANG_ZH;
}

static inline const char *muse_tr(muse_lang_t lang,
                                  const char *vi, const char *en, const char *zh)
{
    if (lang == MUSE_LANG_VI) return vi;
    if (lang == MUSE_LANG_EN) return en;
    return zh;
}

/* Persistence helpers */
void muse_prefs_load(mp_ctx_t *ctx, muse_ai_prefs_t *out);
void muse_prefs_save(mp_ctx_t *ctx, const muse_ai_prefs_t *prefs);

/* Background service / hardware bridge API (implemented in service.c) */
void muse_bg_sync_prefs(mp_ctx_t *ctx, const muse_ai_prefs_t *prefs);
void muse_bg_snapshot(mp_ctx_t *ctx, muse_bg_snapshot_t *out);
bool muse_bg_toggle_live_call(mp_ctx_t *ctx);
bool muse_bg_start_listening(mp_ctx_t *ctx);
void muse_bg_stop_call(mp_ctx_t *ctx);
void muse_bg_ptt_begin(mp_ctx_t *ctx);
void muse_bg_ptt_end(mp_ctx_t *ctx);
bool muse_bg_toggle_ble_pair(mp_ctx_t *ctx);
bool muse_bg_capture_camera(mp_ctx_t *ctx);
void muse_bg_set_camera_tab(bool active);
bool muse_bg_camera_wanted(void);
bool muse_bg_is_xiaozhi_suppressed(void);
int  muse_bg_poll_wake_request(void);
void muse_bg_feed_mic(const int16_t *mono_pcm, size_t sample_count);

/* View & MCP entry points */
void muse_ai_render(mp_ctx_t *ctx, void *state, mp_canvas_t *fb);
bool muse_ai_mcp(mp_ctx_t *ctx, void *state, const char *action,
                 int32_t p1, const char *p2, char *reply, size_t cap);
