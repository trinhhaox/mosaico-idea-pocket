// SPDX-License-Identifier: Apache-2.0
#include "app_private.h"
#include "muse_link_setup.h"

#include <stdlib.h>

static void cycle_language(mp_ctx_t *ctx, app_state_t *s)
{
    muse_lang_t cur = muse_effective_lang(ctx, s->prefs.lang);
    if (cur == MUSE_LANG_VI) s->prefs.lang = MUSE_LANG_EN;
    else if (cur == MUSE_LANG_EN) s->prefs.lang = MUSE_LANG_ZH;
    else s->prefs.lang = MUSE_LANG_VI;

    muse_prefs_save(ctx, &s->prefs);
    muse_bg_sync_prefs(ctx, &s->prefs);
    muse_bg_snapshot(ctx, &s->snap);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
}

static void toggle_speaker(mp_ctx_t *ctx, app_state_t *s)
{
    s->prefs.flags ^= MUSE_FLAG_SPEAKER_ON;
    muse_prefs_save(ctx, &s->prefs);
    muse_bg_sync_prefs(ctx, &s->prefs);
    muse_bg_snapshot(ctx, &s->snap);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_CLICK);
}

static void toggle_bg_exclusive(mp_ctx_t *ctx, app_state_t *s)
{
    s->prefs.flags ^= MUSE_FLAG_BG_EXCLUSIVE;
    muse_prefs_save(ctx, &s->prefs);
    muse_bg_sync_prefs(ctx, &s->prefs);
    muse_bg_snapshot(ctx, &s->snap);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_CLICK);
    if (ctx && ctx->toast) {
        muse_lang_t lang = muse_effective_lang(ctx, s->prefs.lang);
        bool on = (s->prefs.flags & MUSE_FLAG_BG_EXCLUSIVE) != 0;
        ctx->toast(ctx, on
                            ? muse_tr(lang, "Bật chạy nền: Giữ Mic/Loa (tạm tắt XiaoZhi)",
                                      "Background ON: Holding Mic/Speaker",
                                      "已开启后台独占麦克风（暂停小智）")
                            : muse_tr(lang, "Đã tắt chạy nền giữ Mic",
                                      "Background Mic hold OFF",
                                      "已关闭后台独占麦克风"));
    }
}

#define MUSE_DOUBLE_TAP_MS 700u
#define MUSE_DOUBLE_TAP_PX 120

/* The whole Talk page is one target, so two taps may be slower and further apart than the
 * shell's own double-tap, which is tuned for small controls. */
static bool second_tap(app_state_t *s, const mp_input_evt_t *ev)
{
    bool second = s->has_last_tap && ev->now_ms - s->last_tap_ms <= MUSE_DOUBLE_TAP_MS &&
                  abs(ev->x - s->last_tap_x) <= MUSE_DOUBLE_TAP_PX &&
                  abs(ev->y - s->last_tap_y) <= MUSE_DOUBLE_TAP_PX;
    s->has_last_tap = !second;
    s->last_tap_x = (int16_t)ev->x;
    s->last_tap_y = (int16_t)ev->y;
    s->last_tap_ms = ev->now_ms;
    return second;
}

static void capture_photo(mp_ctx_t *ctx, app_state_t *s)
{
    if (muse_bg_capture_camera(ctx)) {
        s->tab = MUSE_TAB_TALK;
        muse_bg_set_camera_tab(false);
    }
    muse_bg_snapshot(ctx, &s->snap);
}

static void enter(mp_ctx_t *ctx, void *state, uint8_t tab)
{
    app_state_t *s = state;
    muse_prefs_load(ctx, &s->prefs);
    muse_bg_sync_prefs(ctx, &s->prefs);
    muse_bg_snapshot(ctx, &s->snap);
    s->tab = (tab < MUSE_TAB_COUNT) ? tab : MUSE_TAB_TALK;
    muse_bg_set_camera_tab(s->tab == MUSE_TAB_CAMERA);
    s->last_vs = s->snap.voice_state;
    s->mode_enter_ms = s->anim_ms;
    s->happy = 0.0f;
    s->call_pressed = false;
    s->spk_pressed = false;
    s->cam_pressed = false;
    s->setup_pressed_row = -1;
    s->has_last_tap = false;
}

static void tick(mp_ctx_t *ctx, void *state, uint32_t dt_ms)
{
    app_state_t *s = state;
    s->anim_ms += dt_ms;
    if (s->happy > 0.0f) {
        s->happy -= (float)dt_ms * 0.0006f;
        if (s->happy < 0.0f) s->happy = 0.0f;
    }
    muse_bg_set_camera_tab(s->tab == MUSE_TAB_CAMERA);
    muse_bg_snapshot(ctx, &s->snap);
    if (s->snap.voice_state != s->last_vs) {
        s->last_vs = s->snap.voice_state;
        s->mode_enter_ms = s->anim_ms;
    }
}

static void input(mp_ctx_t *ctx, void *state, const mp_input_evt_t *ev)
{
    app_state_t *s = state;

    /* When Home Link Setup asks for physical confirmation, BOOT press or tap confirms pairing */
    if (muse_link_setup_confirm_armed()) {
        if (ev->type == MP_INP_BOOT_DOWN || ev->type == MP_INP_BOOT_CLICK ||
            ev->type == MP_INP_TAP) {
            (void)muse_link_setup_confirm_now();
            muse_bg_snapshot(ctx, &s->snap);
            if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_DOUBLE);
            return;
        }
        return;
    }

    /* Physical BOOT hold: Push-to-Talk voice note */
    if (ev->type == MP_INP_BOOT_HOLD) {
        s->tab = MUSE_TAB_TALK;
        muse_bg_ptt_begin(ctx);
        muse_bg_snapshot(ctx, &s->snap);
        return;
    }
    if (ev->type == MP_INP_BOOT_UP) {
        muse_bg_ptt_end(ctx);
        muse_bg_snapshot(ctx, &s->snap);
        return;
    }
    if (ev->type == MP_INP_BOOT_CLICK) {
        if (s->tab == MUSE_TAB_CAMERA) {
            capture_photo(ctx, s);
        } else {
            muse_bg_toggle_live_call(ctx);
            muse_bg_snapshot(ctx, &s->snap);
        }
        return;
    }

    /* Horizontal swipe switches pages (Home <-> Camera <-> Settings) */
    if (ev->type == MP_INP_SWIPE_LEFT && s->tab + 1 < MUSE_TAB_COUNT) {
        s->tab++;
        if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
        return;
    }
    if (ev->type == MP_INP_SWIPE_RIGHT && s->tab > 0) {
        s->tab--;
        if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
        return;
    }

    /* Double-tap anywhere on the Muse AI main screen (below top chrome y >= 76)
     * wakes Muse AI to listen & reply; double-tap again stops immediately. */
    if (ev->type == MP_INP_DOUBLE_TAP && s->tab == MUSE_TAB_TALK && ev->y >= 76) {
        s->has_last_tap = false;
        muse_bg_toggle_live_call(ctx);
        muse_bg_snapshot(ctx, &s->snap);
        return;
    }

    /* Press visual feedback tracking */
    if (ev->type == MP_INP_DOWN) {
        s->call_pressed = (s->tab == MUSE_TAB_TALK) && mp_box_hit(muse_call_btn, ev->x, ev->y);
        s->spk_pressed  = (s->tab == MUSE_TAB_TALK) && mp_box_hit(muse_spk_btn, ev->x, ev->y);
        s->cam_pressed  = (s->tab == MUSE_TAB_CAMERA) && mp_box_hit(muse_cam_snap_btn, ev->x, ev->y);
        s->setup_pressed_row = -1;
        if (s->tab == MUSE_TAB_SETUP) {
            for (int i = 0; i < 4; ++i) {
                if (mp_box_hit(muse_setup_rows[i], ev->x, ev->y)) {
                    s->setup_pressed_row = (int8_t)i;
                    break;
                }
            }
        }
        return;
    }
    if (ev->type == MP_INP_UP || ev->type == MP_INP_MOVE || ev->type == MP_INP_CANCEL) {
        s->call_pressed = false;
        s->spk_pressed = false;
        s->cam_pressed = false;
        s->setup_pressed_row = -1;
        return;
    }

    if (ev->type != MP_INP_TAP) return;

    /* Top chrome: Back, quick language pill, gear (Setup toggle) */
    if (mp_box_hit(muse_back_box, ev->x, ev->y)) {
        if (s->tab != MUSE_TAB_TALK) {
            s->tab = MUSE_TAB_TALK;
        } else {
            ctx->go_home(ctx);
        }
        return;
    }
    if (mp_box_hit(muse_lang_box, ev->x, ev->y)) {
        cycle_language(ctx, s);
        return;
    }
    if (mp_box_hit(muse_gear_box, ev->x, ev->y)) {
        s->tab = (s->tab == MUSE_TAB_SETUP) ? MUSE_TAB_TALK : MUSE_TAB_SETUP;
        if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
        return;
    }

    /* Bottom page dots cycle pages on tap */
    if (mp_box_hit(muse_dots_box, ev->x, ev->y)) {
        s->tab = (uint8_t)((s->tab + 1u) % MUSE_TAB_COUNT);
        if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
        return;
    }

    /* Per-tab controls */
    if (s->tab == MUSE_TAB_TALK) {
        if (mp_box_hit(muse_call_btn, ev->x, ev->y)) {
            muse_bg_toggle_live_call(ctx);
            muse_bg_snapshot(ctx, &s->snap);
        } else if (mp_box_hit(muse_spk_btn, ev->x, ev->y)) {
            toggle_speaker(ctx, s);
        } else if (ev->y >= 76 && second_tap(s, ev)) {
            muse_bg_toggle_live_call(ctx);
            muse_bg_snapshot(ctx, &s->snap);
        } else if (mp_box_hit(muse_avatar_box, ev->x, ev->y)) {
            /* Single-tap pets the authentic Muse character (happy reaction + hearts) */
            s->happy = 1.0f;
            if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_SOFT);
        }
    } else if (s->tab == MUSE_TAB_CAMERA) {
        if (mp_box_hit(muse_cam_snap_btn, ev->x, ev->y)) {
            capture_photo(ctx, s);
        }
    } else if (s->tab == MUSE_TAB_SETUP) {
        if (mp_box_hit(muse_setup_rows[0], ev->x, ev->y)) {
            cycle_language(ctx, s);
        } else if (mp_box_hit(muse_setup_rows[1], ev->x, ev->y)) {
            toggle_bg_exclusive(ctx, s);
        } else if (mp_box_hit(muse_setup_rows[2], ev->x, ev->y)) {
            muse_bg_toggle_ble_pair(ctx);
            muse_prefs_load(ctx, &s->prefs);
            muse_bg_snapshot(ctx, &s->snap);
        } else if (mp_box_hit(muse_setup_rows[3], ev->x, ev->y)) {
            if (!s->snap.wifi_online && ctx && ctx->open_wifi_setup) {
                ctx->open_wifi_setup(ctx);
            } else {
                muse_cloud_request_sync();
                muse_bg_snapshot(ctx, &s->snap);
                if (ctx && ctx->toast) {
                    muse_lang_t lang = muse_effective_lang(ctx, s->prefs.lang);
                    ctx->toast(ctx, muse_tr(lang, "Đang đồng bộ máy chủ api.muse.ai...",
                                            "Syncing with api.muse.ai...",
                                            "正在同步 api.muse.ai..."));
                }
            }
        }
    }
}

static bool on_back(mp_ctx_t *ctx, void *state)
{
    (void)ctx;
    app_state_t *s = state;
    if (s->tab != MUSE_TAB_TALK) {
        s->tab = MUSE_TAB_TALK;
        return true;
    }
    return false;
}

static uint8_t session_tab(const void *state)
{
    const app_state_t *s = state;
    return s->tab;
}

const mp_app_desc_t mp_app_muse_ai = {
    MP_INFO_MUSE_AI,
    .flags = MP_APP_FLAG_KEEP_AWAKE | MP_APP_FLAG_NEEDS_MIC |
             MP_APP_FLAG_NEEDS_CAMERA | MP_APP_FLAG_BOOT_HOLD_OWNED,
    .state_size = sizeof(app_state_t),
    .on_enter = enter,
    .on_tick = tick,
    .on_render = muse_ai_render,
    .on_input = input,
    .on_back = on_back,
    .on_mcp_cmd = muse_ai_mcp,
    .session_tab = session_tab,
};
