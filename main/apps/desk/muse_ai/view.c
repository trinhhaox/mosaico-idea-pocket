// SPDX-License-Identifier: Apache-2.0
#include "app_private.h"
#include "muse_avatar_pixel.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static muse_mode_t map_muse_mode(const app_state_t *s)
{
    switch (s->snap.voice_state) {
    case MUSE_VOICE_LISTENING: return MUSE_MODE_LISTENING;
    case MUSE_VOICE_THINKING:  return MUSE_MODE_THINKING;
    case MUSE_VOICE_SPEAKING:  return MUSE_MODE_SPEAKING;
    default:                   return MUSE_MODE_IDLE;
    }
}

static const char *lang_short_pill(muse_lang_t lang)
{
    if (lang == MUSE_LANG_VI) return "VI";
    if (lang == MUSE_LANG_EN) return "EN";
    return "中";
}

static const char *lang_full_name(muse_lang_t lang)
{
    if (lang == MUSE_LANG_VI) return "Tiếng Việt";
    if (lang == MUSE_LANG_EN) return "English";
    return "简体中文";
}

static void draw_screen_rim(mp_canvas_t *fb, const app_state_t *s)
{
    const muse_voice_state_t vs = s->snap.voice_state;
    const muse_mode_t mode = map_muse_mode(s);
    uint16_t rim = mp_rgb565(muse_pixel_accent(mode));
    int thick = 3;
    if (vs == MUSE_VOICE_LISTENING || vs == MUSE_VOICE_SPEAKING || s->snap.live_call_active) {
        thick = 6;
    } else if (vs == MUSE_VOICE_THINKING) {
        thick = 5;
    }
    mp_gfx_stroke_round_rect(fb, 10, 10, MP_LCD_W - 20, MP_LCD_H - 20, 52, thick, rim, 255);
}

static void draw_top_chrome(mp_canvas_t *fb, const mp_ctx_t *ctx,
                            const app_state_t *s, muse_lang_t lang,
                            const char *title_override)
{
    const uint16_t c_text = mp_rgb565(MUSE_RGB_TEXT);
    const uint16_t c_dim  = mp_rgb565(MUSE_RGB_DIM);
    const uint16_t c_card = mp_rgb565(MUSE_RGB_CARD);
    const uint16_t c_ok   = mp_rgb565(MUSE_RGB_OK);

    /* Left back chevron */
    mp_gfx_line(fb, 52.0f, 38.0f, 40.0f, 48.0f, 3.0f, c_dim, 255);
    mp_gfx_line(fb, 40.0f, 48.0f, 52.0f, 58.0f, 3.0f, c_dim, 255);

    /* Center title or clock + tiny connection dots */
    if (title_override) {
        mp_ui_label(fb, (mp_box_t){100, 30, 220, 34}, MP_FONT_BODY, MP_ALIGN_CENTER,
                    title_override, c_text);
    } else {
        char clock_str[16];
        if (ctx && ctx->sensors) {
            snprintf(clock_str, sizeof(clock_str), "%02u:%02u",
                     (unsigned)ctx->sensors->hour, (unsigned)ctx->sensors->minute);
        } else {
            snprintf(clock_str, sizeof(clock_str), "Muse AI");
        }
        mp_ui_label(fb, (mp_box_t){150, 24, 180, 32}, MP_FONT_BODY, MP_ALIGN_CENTER,
                    clock_str, c_text);

        /* Subtle Wi-Fi / BLE / BG status dots under clock */
        uint16_t wifi_c = s->snap.wifi_online ? c_ok : c_dim;
        uint16_t ble_c  = s->snap.ble_ptt_ready
                              ? c_ok
                              : (s->snap.ble_state == MUSE_BLE_CONNECTED
                                     ? mp_rgb565(0x5CB8FFu)
                                     : (s->snap.ble_state == MUSE_BLE_ADVERTISING
                                            ? mp_rgb565(MUSE_RGB_ACCENT)
                                            : c_dim));
        uint16_t bg_c   = s->snap.bg_exclusive ? mp_rgb565(MUSE_RGB_ACCENT) : c_dim;
        mp_gfx_fill_circle(fb, 182.0f, 64.0f, 4.0f, wifi_c, 255);
        mp_ui_label(fb, (mp_box_t){189, 54, 42, 20}, MP_FONT_SM, MP_ALIGN_LEFT, "WF", wifi_c);
        mp_gfx_fill_circle(fb, 232.0f, 64.0f, 4.0f, ble_c, 255);
        mp_ui_label(fb, (mp_box_t){239, 54, 40, 20}, MP_FONT_SM, MP_ALIGN_LEFT, "BT", ble_c);
        if (s->snap.bg_exclusive) {
            mp_gfx_fill_circle(fb, 282.0f, 64.0f, 4.0f, bg_c, 255);
            mp_ui_label(fb, (mp_box_t){289, 54, 38, 20}, MP_FONT_SM, MP_ALIGN_LEFT, "BG", bg_c);
        }
    }

    /* Quick language pill (VI / EN / 中) */
    mp_gfx_fill_round_rect(fb, muse_lang_box.x, muse_lang_box.y,
                           muse_lang_box.w, muse_lang_box.h, 20, c_card);
    mp_ui_label(fb, muse_lang_box, MP_FONT_SM, MP_ALIGN_CENTER,
                lang_short_pill(lang), c_ok);

    /* Top-right gear button (opens Setup or returns to Home) */
    uint16_t gear_bg = (s->tab == MUSE_TAB_SETUP) ? mp_rgb565(MUSE_RGB_ACCENT) : c_card;
    uint16_t gear_fg = (s->tab == MUSE_TAB_SETUP) ? mp_rgb565(MUSE_RGB_BG) : c_text;
    mp_gfx_fill_circle(fb, (float)(muse_gear_box.x + muse_gear_box.w / 2),
                       (float)(muse_gear_box.y + muse_gear_box.h / 2), 20.0f, gear_bg, 255);
    mp_gfx_stroke_circle(fb, (float)(muse_gear_box.x + muse_gear_box.w / 2),
                         (float)(muse_gear_box.y + muse_gear_box.h / 2), 8.0f, 2.5f, gear_fg, 255);
    mp_gfx_fill_circle(fb, (float)(muse_gear_box.x + muse_gear_box.w / 2),
                       (float)(muse_gear_box.y + muse_gear_box.h / 2), 2.5f, gear_fg, 255);
}

static void draw_page_dots(mp_canvas_t *fb, uint8_t active_tab)
{
    const int cy = 434;
    const uint16_t active_c = mp_rgb565(MUSE_RGB_OK);
    const uint16_t dim_c    = mp_rgb565(MUSE_RGB_BAR_TRACK);
    for (int i = 0; i < MUSE_TAB_COUNT; ++i) {
        int cx = 240 + (i - 1) * 22;
        if (i == (int)active_tab) {
            mp_gfx_fill_round_rect(fb, cx - 9, cy - 4, 18, 8, 4, active_c);
        } else {
            mp_gfx_fill_circle(fb, (float)cx, (float)cy, 4.0f, dim_c, 255);
        }
    }
}

static void draw_muse_hero_avatar(mp_canvas_t *fb, const app_state_t *s)
{
    /* Official 64x64 procedural Muse pixel character from Meta's muse_pixel.c,
     * scaled cleanly to 208x208 centered at (240, 180) over #0A0B10 backdrop. */
    static const int k_px = 208;
    const int x0 = (MP_LCD_W - k_px) / 2; /* 136 */
    const int y0 = 76;                    /* 76..284 */

    const muse_mode_t mode = map_muse_mode(s);
    float lvl = 0.0f;
    if (s->snap.voice_state == MUSE_VOICE_LISTENING) {
        lvl = (float)s->snap.mic_level * 0.01f;
    } else if (s->snap.voice_state == MUSE_VOICE_SPEAKING) {
        lvl = (float)s->snap.spk_level * 0.01f;
    }
    if (lvl < 0.0f) lvl = 0.0f;
    if (lvl > 1.0f) lvl = 1.0f;

    muse_pose_t pose = {
        .mode = mode,
        .t = (float)s->anim_ms * 0.001f + 1.0f,
        .mode_t = (float)(s->anim_ms - s->mode_enter_ms) * 0.001f,
        .level = lvl,
        .happy = s->happy,
        .working = (s->snap.voice_state == MUSE_VOICE_THINKING && s->snap.live_call_active) ? 1.0f : 0.0f,
    };

    muse_pixel_set_background(MUSE_RGB_BG);
    muse_pixel_set_size(k_px);
    muse_pixel_render(&pose);

    if (fb && fb->pixels && fb->width >= x0 + k_px && fb->height >= y0 + k_px) {
        muse_pixel_scale(fb->pixels + y0 * fb->width + x0, fb->width, 0, k_px - 1, 0, k_px - 1);
        mp_canvas_mark_dirty(fb, x0, y0, k_px, k_px);
    }
}

/* One line, or two when it doesn't fit; what still doesn't is cut with an ellipsis. */
static void draw_caption(mp_canvas_t *fb, const char *text, uint16_t color)
{
    enum { X = 44, Y = 326, W = 392, H = 26, STEP = 22, TOP = 320 };
    char line[MUSE_CAPTION_MAX];
    size_t fit = 0, space = 0;
    snprintf(line, sizeof(line), "%s", text);
    if (mp_font_measure(MP_FONT_SM, line) > W) {
        for (const char *p = text; *p && (size_t)(p - text) < sizeof(line) - 1;) {
            const char *next = p;
            uint32_t cp = mp_utf8_next(&next);
            size_t end = (size_t)(next - text);
            if (end >= sizeof(line)) break;
            memcpy(line, text, end);
            line[end] = '\0';
            if (mp_font_measure(MP_FONT_SM, line) > W) break;
            fit = end;
            if (cp == ' ' || cp >= 0x2e80) space = end;   /* CJK breaks anywhere */
            p = next;
        }
        if (space) fit = space;
    }
    if (!fit) {
        mp_ui_label(fb, (mp_box_t){X, Y, W, H}, MP_FONT_SM, MP_ALIGN_CENTER, text, color);
        return;
    }
    memcpy(line, text, fit);
    line[fit] = '\0';
    mp_ui_label(fb, (mp_box_t){X, TOP, W, STEP}, MP_FONT_SM, MP_ALIGN_CENTER, line, color);
    mp_ui_label(fb, (mp_box_t){X, TOP + STEP, W, STEP}, MP_FONT_SM, MP_ALIGN_CENTER, text + fit, color);
}

static void draw_bottom_round_controls(mp_canvas_t *fb, const app_state_t *s)
{
    /* Bottom-left: Speaker / Mute round button (s_spk from muse_home.c) */
    const int sx = muse_spk_btn.x + muse_spk_btn.w / 2;
    const int sy = muse_spk_btn.y + muse_spk_btn.h / 2;
    uint16_t spk_bg = s->snap.speaker_on
                          ? mp_rgb565(MUSE_RGB_SPEAKER)
                          : mp_rgb565(MUSE_RGB_MUTED);
    mp_gfx_fill_circle(fb, (float)sx, (float)sy, s->spk_pressed ? 33.0f : 36.0f, spk_bg, 255);
    /* Crisp speaker glyph */
    mp_gfx_fill_round_rect(fb, sx - 12, sy - 6, 8, 12, 2, MP_C_WHITE);
    mp_gfx_fill_tri(fb, (float)(sx - 6), (float)(sy - 6),
                    (float)(sx + 4), (float)(sy - 13),
                    (float)(sx + 4), (float)(sy + 13), MP_C_WHITE, 255);
    if (s->snap.speaker_on) {
        mp_gfx_arc(fb, (float)(sx + 5), (float)sy, 9.0f, 2.5f, 45.0f, 90.0f,
                   mp_rgb565(MUSE_RGB_OK), 255);
    } else {
        mp_gfx_line(fb, (float)(sx - 13), (float)(sy + 13),
                    (float)(sx + 13), (float)(sy - 13), 3.0f, MP_C_WHITE, 255);
    }

    /* Bottom-right: Live Voice Call round button (s_call from muse_home.c) */
    const int cx = muse_call_btn.x + muse_call_btn.w / 2;
    const int cy = muse_call_btn.y + muse_call_btn.h / 2;
    const bool active = s->snap.live_call_active;
    uint16_t call_bg = active
                           ? (s->call_pressed ? mp_rgb565(MUSE_RGB_CALL_PRESSED) : mp_rgb565(MUSE_RGB_CALL))
                           : (s->call_pressed ? mp_rgb565(MUSE_RGB_CARD_ALT) : mp_rgb565(MUSE_RGB_CALL_OFF));
    if (active) {
        mp_gfx_stroke_circle(fb, (float)cx, (float)cy, 41.0f, 2.5f, mp_rgb565(MUSE_RGB_OK), 255);
    }
    mp_gfx_fill_circle(fb, (float)cx, (float)cy, s->call_pressed ? 33.0f : 36.0f, call_bg, 255);
    /* Crisp microphone / call glyph */
    uint16_t mic_fg = active ? MP_C_WHITE : mp_rgb565(MUSE_RGB_OK);
    mp_gfx_fill_round_rect(fb, cx - 6, cy - 15, 12, 20, 6, mic_fg);
    mp_gfx_arc(fb, (float)cx, (float)(cy - 2), 12.0f, 2.5f, 100.0f, 160.0f, mic_fg, 255);
    mp_gfx_line(fb, (float)cx, (float)(cy + 10), (float)cx, (float)(cy + 16), 2.5f, mic_fg, 255);
    mp_gfx_line(fb, (float)(cx - 7), (float)(cy + 16), (float)(cx + 7), (float)(cy + 16), 2.5f, mic_fg, 255);
}

static void render_home_tab(mp_canvas_t *fb, const mp_ctx_t *ctx,
                            const app_state_t *s, muse_lang_t lang)
{
    draw_top_chrome(fb, ctx, s, lang, NULL);
    draw_muse_hero_avatar(fb, s);

    /* Signature Muse state headline directly on dark canvas */
    const muse_voice_state_t vs = s->snap.voice_state;
    const muse_mode_t mode = map_muse_mode(s);
    uint16_t state_col = mp_rgb565(muse_pixel_accent(mode));
    const char *state_txt = muse_tr(lang, "SẴN SÀNG", "READY", "待命中");
    if (vs == MUSE_VOICE_LISTENING) {
        state_txt = s->snap.ptt_active
                        ? muse_tr(lang, "ĐANG GHI ÂM", "HOLD TO TALK", "按住对讲")
                        : muse_tr(lang, "ĐANG LẮNG NGHE", "LISTENING", "正在聆听");
    } else if (s->snap.connecting) {
        state_txt = muse_tr(lang, "ĐANG KẾT NỐI", "CONNECTING", "正在连接");
    } else if (vs == MUSE_VOICE_THINKING) {
        state_txt = muse_tr(lang, "ĐANG SUY NGHĨ", "THINKING", "正在思考");
    } else if (vs == MUSE_VOICE_SPEAKING) {
        state_txt = muse_tr(lang, "MUSE ĐANG NÓI", "SPEAKING", "Muse 回复中");
    } else if (s->snap.asleep) {
        state_txt = muse_tr(lang, "MUSE ĐANG NGỦ", "ASLEEP", "休眠中");
    }
    mp_ui_label(fb, (mp_box_t){40, 288, 400, 36}, MP_FONT_LG, MP_ALIGN_CENTER,
                state_txt, state_col);

    /* Clean subtitle / caption line (reflects live Muse Cloud VM when idle) */
    char cloud_sub[96];
    const char *sub_txt = s->snap.caption_ai;
    if (vs == MUSE_VOICE_IDLE && !s->snap.notice_active && !s->snap.asleep) {
        if (s->snap.cloud_state == MUSE_CLOUD_READY && s->snap.vm_name[0]) {
            snprintf(cloud_sub, sizeof(cloud_sub), "%s: %s",
                     muse_tr(lang, "Máy chủ", "Cloud", "已连云端"),
                     s->snap.vm_name);
            sub_txt = cloud_sub;
        } else if (s->snap.cloud_state == MUSE_CLOUD_CONNECTING) {
            sub_txt = muse_tr(lang, "Đang kết nối api.muse.ai...",
                              "Connecting to api.muse.ai...",
                              "正在连接 api.muse.ai...");
        } else if (s->snap.cloud_state == MUSE_CLOUD_AUTH_ERR) {
            sub_txt = muse_tr(lang, "SDK Token bị từ chối (401)",
                              "SDK Token rejected (401)",
                              "SDK 令牌无效 (401)");
        } else if (!s->snap.token_set && !s->snap.setup_complete) {
            sub_txt = muse_tr(lang, MUSE_NEED_TOKEN_VI, MUSE_NEED_TOKEN_EN, MUSE_NEED_TOKEN_ZH);
        }
    }
    if (!sub_txt || !sub_txt[0]) {
        sub_txt = muse_tr(lang, "VI · EN · 中文", "EN · VI · 中文", "中文 · VI · EN");
    }
    draw_caption(fb, sub_txt,
                (s->snap.cloud_state == MUSE_CLOUD_READY && vs == MUSE_VOICE_IDLE)
                    ? mp_rgb565(MUSE_RGB_OK)
                    : mp_rgb565(MUSE_RGB_DIM));

    /* Minimal teal level/status bar matching cover.png */
    const int bar_x = 128, bar_y = 368, bar_w = 224, bar_h = 8;
    mp_gfx_fill_round_rect(fb, bar_x, bar_y, bar_w, bar_h, 4, mp_rgb565(MUSE_RGB_BAR_TRACK));
    int fill_pct = 72;
    if (vs == MUSE_VOICE_LISTENING) fill_pct = (int)s->snap.mic_level;
    else if (vs == MUSE_VOICE_SPEAKING) fill_pct = (int)s->snap.spk_level;
    else if (vs == MUSE_VOICE_THINKING) fill_pct = 45 + (int)(35.0f * fabsf(sinf((float)s->anim_ms * 0.004f)));
    if (fill_pct < 12) fill_pct = 12;
    if (fill_pct > 100) fill_pct = 100;
    mp_gfx_fill_round_rect(fb, bar_x, bar_y, (bar_w * fill_pct) / 100, bar_h, 4, state_col);

    draw_bottom_round_controls(fb, s);
    draw_page_dots(fb, s->tab);
}

static void render_camera_tab(mp_canvas_t *fb, const mp_ctx_t *ctx,
                              const app_state_t *s, muse_lang_t lang)
{
    draw_top_chrome(fb, ctx, s, lang, muse_tr(lang, "Muse Camera", "Muse Camera", "Muse 视觉"));

    bool cam_ready = (ctx && ctx->sensors) ? ctx->sensors->camera_ready : false;
    bool wrong_slot = (ctx && ctx->sensors) ? ctx->sensors->camera_wrong_slot : false;
    const uint16_t c_card = mp_rgb565(MUSE_RGB_CARD);
    const uint16_t c_text = mp_rgb565(MUSE_RGB_TEXT);
    const uint16_t c_dim  = mp_rgb565(MUSE_RGB_DIM);
    const uint16_t c_ok   = mp_rgb565(MUSE_RGB_OK);

    mp_gfx_fill_round_rect(fb, muse_cam_view_box.x, muse_cam_view_box.y,
                           muse_cam_view_box.w, muse_cam_view_box.h, 24, c_card);

    if (wrong_slot) {
        mp_ui_label(fb, (mp_box_t){48, 166, 384, 34}, MP_FONT_BODY, MP_ALIGN_CENTER,
                    muse_tr(lang, "Cắm nhầm khe phải", "Camera in RIGHT slot", "摄像头插在右侧槽"),
                    MP_C_ERR);
        mp_ui_label(fb, (mp_box_t){48, 208, 384, 28}, MP_FONT_SM, MP_ALIGN_CENTER,
                    muse_tr(lang, "Chuyển Camera sang khe trái",
                            "Move Camera to the LEFT slot",
                            "请移至左侧插槽"),
                    c_dim);
    } else if (!cam_ready) {
        mp_gfx_stroke_circle(fb, 240.0f, 172.0f, 34.0f, 3.0f, c_dim, 255);
        mp_gfx_fill_circle(fb, 240.0f, 172.0f, 13.0f, mp_rgb565(MUSE_RGB_CARD_ALT), 255);
        mp_ui_label(fb, (mp_box_t){48, 224, 384, 32}, MP_FONT_BODY, MP_ALIGN_CENTER,
                    muse_tr(lang, "Chưa gắn Camera khe trái", "Left Camera Not Attached", "未检测到左侧摄像头"),
                    c_text);
        mp_ui_label(fb, (mp_box_t){48, 260, 384, 26}, MP_FONT_SM, MP_ALIGN_CENTER,
                    muse_tr(lang, "OV3640 / SC101IOT · Muse Vision",
                            "OV3640 / SC101IOT · Muse Vision",
                            "OV3640 / SC101IOT · 视觉识图"),
                    c_dim);
    } else {
        const uint16_t *cam_px = NULL;
        int cw = 0, ch = 0;
        uint32_t cseq = 0;
        bool has_live = (ctx && ctx->camera_grab_frame) &&
                        ctx->camera_grab_frame((mp_ctx_t *)ctx, &cam_px, &cw, &ch, &cseq) &&
                        cam_px != NULL && cw > 0 && ch > 0;
        const int vx = 48, vy = 98, vw = 384, vh = 186;
        if (has_live && fb && fb->pixels && fb->width >= vx + vw && fb->height >= vy + vh) {
            bool mirror = (ctx && ctx->sensors) ? ctx->sensors->camera_front_facing : false;
            for (int y = 0; y < vh; ++y) {
                int sy = (y * ch) / vh;
                if (sy >= ch) sy = ch - 1;
                const uint16_t *srow = cam_px + (size_t)sy * (size_t)cw;
                uint16_t *drow = fb->pixels + (size_t)(vy + y) * (size_t)fb->width + (size_t)vx;
                for (int x = 0; x < vw; ++x) {
                    int sx = (x * cw) / vw;
                    if (sx >= cw) sx = cw - 1;
                    if (mirror) sx = (cw - 1) - sx;
                    drow[x] = srow[sx];
                }
            }
            mp_ui_label(fb, (mp_box_t){48, 290, 384, 26}, MP_FONT_SM, MP_ALIGN_CENTER,
                        muse_tr(lang, "Camera trực tiếp · Nhấn chụp & hỏi Muse",
                                "Live Camera · Tap to snap & ask Muse",
                                "实时取景 · 点击拍照询问 Muse"),
                        c_ok);
        } else {
            mp_gfx_fill_round_rect(fb, vx, vy, vw, vh, 16, mp_rgb565(MUSE_RGB_TEAL_DARK));
            mp_gfx_stroke_circle(fb, 240.0f, 191.0f, 40.0f, 2.5f, c_ok, 255);
            mp_ui_label(fb, (mp_box_t){48, 290, 384, 26}, MP_FONT_SM, MP_ALIGN_CENTER,
                        muse_tr(lang, "Đang mở luồng Camera...",
                                "Starting Camera stream...",
                                "正在启动摄像头画面..."),
                        c_ok);
        }
    }

    uint16_t btn_bg = cam_ready
                          ? (s->cam_pressed ? mp_rgb565(MUSE_RGB_CALL_PRESSED) : mp_rgb565(MUSE_RGB_CALL))
                          : (s->cam_pressed ? mp_rgb565(MUSE_RGB_CARD_ALT) : c_card);
    mp_gfx_fill_round_rect(fb, muse_cam_snap_btn.x, muse_cam_snap_btn.y,
                           muse_cam_snap_btn.w, muse_cam_snap_btn.h, 30, btn_bg);
    mp_ui_label(fb, muse_cam_snap_btn, MP_FONT_BODY, MP_ALIGN_CENTER,
                muse_tr(lang, "Chụp & hỏi Muse AI", "Snap & Ask Muse", "拍照询问 Muse"),
                MP_C_WHITE);

    draw_page_dots(fb, s->tab);
}

static void draw_muse_setting_card(mp_canvas_t *fb, mp_box_t b,
                                   const char *title, const char *sub,
                                   const char *val, uint16_t val_col,
                                   bool pressed)
{
    mp_gfx_fill_round_rect(fb, b.x, b.y, b.w, b.h, 20,
                           pressed ? mp_rgb565(MUSE_RGB_CARD_ALT) : mp_rgb565(MUSE_RGB_CARD));
    if (sub) {
        mp_ui_label(fb, (mp_box_t){b.x + 18, b.y + 10, 256, 28}, MP_FONT_BODY, MP_ALIGN_LEFT,
                    title, mp_rgb565(MUSE_RGB_TEXT));
        mp_ui_label(fb, (mp_box_t){b.x + 18, b.y + 40, 256, 22}, MP_FONT_SM, MP_ALIGN_LEFT,
                    sub, mp_rgb565(MUSE_RGB_DIM));
    } else {
        mp_ui_label(fb, (mp_box_t){b.x + 18, b.y + 18, 220, 34}, MP_FONT_BODY, MP_ALIGN_LEFT,
                    title, mp_rgb565(MUSE_RGB_TEXT));
    }
    if (val) {
        mp_ui_label(fb, (mp_box_t){b.x + b.w - 178, b.y + 18, 160, 34}, MP_FONT_SM, MP_ALIGN_RIGHT,
                    val, val_col);
    }
}

static void render_setup_tab(mp_canvas_t *fb, const mp_ctx_t *ctx,
                             const app_state_t *s, muse_lang_t lang)
{
    draw_top_chrome(fb, ctx, s, lang, muse_tr(lang, "Cài đặt Muse", "Muse Settings", "Muse 设置"));

    const uint16_t c_ok     = mp_rgb565(MUSE_RGB_OK);
    const uint16_t c_accent = mp_rgb565(MUSE_RGB_ACCENT);
    const uint16_t c_dim    = mp_rgb565(MUSE_RGB_DIM);

    /* Row 0: Language (VI / EN / ZH) */
    draw_muse_setting_card(fb, muse_setup_rows[0],
                           muse_tr(lang, "Ngôn ngữ", "Language", "界面语言"),
                           NULL, lang_full_name(lang), c_ok, s->setup_pressed_row == 0);

    /* Row 1: Background Exclusive Mode (Option B) */
    draw_muse_setting_card(fb, muse_setup_rows[1],
                           muse_tr(lang, "Chạy nền giữ Mic", "BG Hold Mic", "后台独占麦克风"),
                           muse_tr(lang, "Tạm tắt XiaoZhi khi bật",
                                   "Pauses XiaoZhi when on",
                                   "开启时暂停小智唤醒"),
                           NULL, c_accent, s->setup_pressed_row == 1);
    mp_ui_toggle(fb, muse_setup_rows[1].x + muse_setup_rows[1].w - 124,
                 muse_setup_rows[1].y + 12, s->snap.bg_exclusive);

    /* Row 2: Bluetooth BLE Pairing */
    const char *ble_val = (s->snap.ble_state == MUSE_BLE_CONNECTED)
                              ? muse_tr(lang, "Đã ghép đôi", "Paired", "已配对")
                              : (s->snap.ble_state == MUSE_BLE_ADVERTISING
                                     ? muse_tr(lang, "Đang phát...", "Pairing...", "配对中...")
                                     : muse_tr(lang, "Chạm để ghép", "Tap to pair", "点击配对"));
    draw_muse_setting_card(fb, muse_setup_rows[2],
                           "Bluetooth BLE", s->snap.ble_device_name,
                           ble_val,
                           (s->snap.ble_state == MUSE_BLE_CONNECTED) ? c_ok : c_accent,
                           s->setup_pressed_row == 2);

    /* Row 3: Wi-Fi & Muse Cloud Server */
    char net_val[48];
    const char *cloud_lbl = muse_tr(lang, "Chưa Key", "No Key", "无令牌");
    uint16_t net_col = c_dim;
    if (s->snap.cloud_state == MUSE_CLOUD_READY) {
        cloud_lbl = muse_tr(lang, "Cloud OK", "Cloud OK", "云端在线");
        net_col = c_ok;
    } else if (s->snap.cloud_state == MUSE_CLOUD_CONNECTING) {
        cloud_lbl = muse_tr(lang, "Đang nối...", "Syncing...", "连接中...");
        net_col = c_accent;
    } else if (s->snap.cloud_state == MUSE_CLOUD_AUTH_ERR) {
        cloud_lbl = "HTTP 401";
        net_col = MP_C_ERR;
    } else if (s->snap.cloud_state == MUSE_CLOUD_NET_ERR) {
        cloud_lbl = muse_tr(lang, "Thử lại", "Retry", "重试");
        net_col = MP_C_WARN;
    } else if (s->snap.token_set) {
        cloud_lbl = "Token OK";
        net_col = s->snap.wifi_online ? c_ok : c_dim;
    }
    snprintf(net_val, sizeof(net_val), "%s · %s",
             s->snap.wifi_online ? "Wi-Fi" : muse_tr(lang, "Offline", "Offline", "离线"),
             cloud_lbl);
    draw_muse_setting_card(fb, muse_setup_rows[3],
                           muse_tr(lang, "Máy chủ Muse", "Muse Cloud", "Muse 云端"),
                           s->snap.vm_name[0] ? s->snap.vm_name : "api.muse.ai",
                           net_val, net_col,
                           s->setup_pressed_row == 3);

    draw_page_dots(fb, s->tab);
}

static void render_token_portal(mp_canvas_t *fb, const mp_ctx_t *ctx,
                                const app_state_t *s, muse_lang_t lang)
{
    enum { PLATE = MUSE_QR_SIZE + 28, PX = (MP_LCD_W - PLATE) / 2, PY = 128 };
    const uint16_t c_text = mp_rgb565(MUSE_RGB_TEXT);
    const uint16_t c_dim  = mp_rgb565(MUSE_RGB_DIM);
    draw_top_chrome(fb, ctx, s, lang, "SDK Token");
    mp_ui_label(fb, (mp_box_t){40, 88, 400, 30}, MP_FONT_BODY, MP_ALIGN_CENTER,
                muse_tr(lang, "Quét mã bằng điện thoại", "Scan with your phone", "手机扫码填写"), c_text);
    mp_gfx_fill_round_rect(fb, PX, PY, PLATE, PLATE, 18, MP_C_WHITE);
    if (s->qr_ready && fb->pixels && fb->width >= MP_LCD_W && fb->height >= PY + PLATE) {
        const int x0 = PX + (PLATE - MUSE_QR_SIZE) / 2, y0 = PY + (PLATE - MUSE_QR_SIZE) / 2;
        for (int y = 0; y < MUSE_QR_SIZE; ++y) {
            const uint8_t *row = &s->qr_bits[y * MUSE_QR_STRIDE];
            uint16_t *dst = &fb->pixels[(y0 + y) * fb->width + x0];
            for (int x = 0; x < MUSE_QR_SIZE; ++x) {
                if (row[x >> 3] & (uint8_t)(0x80u >> (x & 7))) dst[x] = MP_C_BG;
            }
        }
        mp_canvas_mark_dirty(fb, x0, y0, MUSE_QR_SIZE, MUSE_QR_SIZE);
    }
    mp_ui_label(fb, (mp_box_t){40, 368, 400, 26}, MP_FONT_SM, MP_ALIGN_CENTER,
                muse_tr(lang, "Điện thoại phải cùng mạng Wi-Fi", "Phone must be on the same Wi-Fi",
                        "手机需连接同一 Wi-Fi"), c_dim);
    mp_ui_label(fb, (mp_box_t){40, 396, 400, 26}, MP_FONT_SM, MP_ALIGN_CENTER,
                "gadgets.muse.ai", mp_rgb565(MUSE_RGB_OK));
}

void muse_ai_render(mp_ctx_t *ctx, void *state, mp_canvas_t *fb)
{
    const app_state_t *s = state;
    const muse_lang_t lang = muse_effective_lang(ctx, s->prefs.lang);

    mp_canvas_clear(fb, mp_rgb565(MUSE_RGB_BG));
    draw_screen_rim(fb, s);

    if (s->token_portal) {
        render_token_portal(fb, ctx, s, lang);
    } else if (s->tab == MUSE_TAB_TALK) {
        render_home_tab(fb, ctx, s, lang);
    } else if (s->tab == MUSE_TAB_CAMERA) {
        render_camera_tab(fb, ctx, s, lang);
    } else {
        render_setup_tab(fb, ctx, s, lang);
    }

    /* Full-width pairing confirmation overlay when iPhone Muse app requests confirm_press */
    if (s->snap.pair_confirm_armed) {
        mp_gfx_fill_round_rect(fb, 34, 136, 412, 208, 28, mp_rgb565(MUSE_RGB_CARD));
        mp_gfx_stroke_round_rect(fb, 34, 136, 412, 208, 28, 3, mp_rgb565(MUSE_RGB_OK), 255);
        mp_ui_label(fb, (mp_box_t){48, 156, 384, 34}, MP_FONT_LG, MP_ALIGN_CENTER,
                    muse_tr(lang, "GHÉP ĐÔI MUSE AI", "PAIR MUSE AI", "配对 Muse AI"),
                    mp_rgb565(MUSE_RGB_OK));
        mp_ui_label(fb, (mp_box_t){48, 198, 384, 30}, MP_FONT_SM, MP_ALIGN_CENTER,
                    muse_tr(lang, "Nhấn nút BOOT hoặc chạm nút dưới để xác nhận",
                            "Press BOOT or tap below to confirm pairing",
                            "按 BOOT 键或点击下方按钮确认配对"),
                    mp_rgb565(MUSE_RGB_TEXT));
        mp_gfx_fill_round_rect(fb, 74, 248, 332, 66, 33, mp_rgb565(MUSE_RGB_CALL));
        mp_ui_label(fb, (mp_box_t){74, 248, 332, 66}, MP_FONT_BODY, MP_ALIGN_CENTER,
                    muse_tr(lang, "Xác nhận ghép đôi", "Confirm Pairing", "确认配对"),
                    MP_C_WHITE);
    }
}
