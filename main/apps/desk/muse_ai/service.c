// SPDX-License-Identifier: Apache-2.0
#include "app_private.h"
#include "mp_notify.h"
#include "muse_ble_bridge.h"
#include "muse_link_setup.h"
#include "muse_wake_hi.h"
#include "muse_wifi_voice.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "mp_hw_bridge.h"
#include "mp_jpeg_enc.h"
#include "mp_transfer_ble.h"
#endif

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/*
 * Background service for Muse AI (shell-thread owned, zero pointers into the
 * 64 KiB foreground arena).
 *
 * Option B audio policy:
 *   When bg_exclusive is enabled (default), Muse AI holds the audio pipeline
 *   (mic + speaker) in background and marks XiaoZhi as suppressed so voice
 *   calls and BLE/Wi-Fi sessions stay uninterrupted.
 *
 * Stage 2 hooks (#ifdef ESP_PLATFORM) will bind these state transitions to the
 * Meta Muse Gadget SDK (NimBLE GATT + Noise auth + WebSocket/Realtime Voice +
 * ES8311 I2S audio).
 */

typedef struct {
    bool initialized;
    muse_ai_prefs_t prefs;
    muse_voice_state_t voice_state;
    muse_ble_state_t ble_state;
    bool ble_ptt_ready;
    uint8_t ble_link_state;
    bool live_call_active;
    bool ptt_active;
    bool xiaozhi_suppressed;
    uint8_t mic_level;
    uint8_t spk_level;
    uint32_t phase_until_ms;
    uint32_t next_bg_tick_ms;
    uint32_t cam_snap_count;
    uint32_t notice_seq;
    uint32_t notice_until_ms;
    bool notice_active;
    bool asleep;
    bool connecting;
    char ble_device_name[28];
    char caption_user[96];
    char caption_ai[MUSE_CAPTION_MAX];
} muse_bg_runtime_t;

static muse_bg_runtime_t s_bg;
static _Atomic uint8_t s_hw_mic_level = 0;
static _Atomic int s_wake_req = 0; /* 0=none, 1=start("Hi Muse"), 2=stop("Stop Muse") */
static _Atomic bool s_cam_tab_active = false;

void muse_bg_set_camera_tab(bool active)
{
    atomic_store_explicit(&s_cam_tab_active, active, memory_order_release);
}

bool muse_bg_camera_wanted(void)
{
    return atomic_load_explicit(&s_cam_tab_active, memory_order_acquire);
}

static void on_wake_word_detected(muse_wake_cmd_t cmd, float prob)
{
    (void)prob;
    if (cmd == MUSE_WAKE_CMD_HI_MUSE || cmd == MUSE_WAKE_CMD_HEY_MUSE) {
        atomic_store_explicit(&s_wake_req, 1, memory_order_release);
    } else if (cmd == MUSE_WAKE_CMD_STOP_MUSE) {
        atomic_store_explicit(&s_wake_req, 2, memory_order_release);
    }
}

int muse_bg_poll_wake_request(void)
{
    return atomic_exchange_explicit(&s_wake_req, 0, memory_order_acq_rel);
}

void muse_bg_feed_mic(const int16_t *mono_pcm, size_t sample_count)
{
    if (!mono_pcm || sample_count == 0) return;
    int64_t sum_sq = 0;
    size_t step = sample_count > 128 ? (sample_count / 128) : 1;
    size_t count = 0;
    for (size_t i = 0; i < sample_count; i += step) {
        int32_t v = mono_pcm[i];
        sum_sq += (int64_t)v * v;
        count++;
    }
    if (count == 0) return;
    float rms = sqrtf((float)sum_sq / (float)count);
    int pct = (int)(rms / 120.0f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    atomic_store_explicit(&s_hw_mic_level, (uint8_t)pct, memory_order_relaxed);
    muse_ble_bridge_feed_mic(mono_pcm, sample_count);
    muse_wake_hi_feed(mono_pcm, sample_count);
}

void muse_prefs_load(mp_ctx_t *ctx, muse_ai_prefs_t *out)
{
    memset(out, 0, sizeof(*out));
    if (ctx && mp_app_read(ctx, MP_ID_MUSE_AI, out, sizeof(*out)) &&
        out->magic == MUSE_PREFS_MAGIC && out->version == MUSE_PREFS_VERSION) {
        if (out->lang > MUSE_LANG_ZH) out->lang = MUSE_LANG_VI;
        return;
    }
    out->magic = MUSE_PREFS_MAGIC;
    out->version = MUSE_PREFS_VERSION;
    out->lang = MUSE_LANG_VI;
    out->flags = MUSE_FLAG_BG_EXCLUSIVE | MUSE_FLAG_SPEAKER_ON;
    out->voice_turns = 0;
}

void muse_prefs_save(mp_ctx_t *ctx, const muse_ai_prefs_t *prefs)
{
    if (!ctx || !prefs) return;
    mp_app_save(ctx, MP_ID_MUSE_AI, prefs, sizeof(*prefs));
}

static void apply_audio_ownership(mp_ctx_t *ctx)
{
    bool bg_ex = (s_bg.prefs.flags & MUSE_FLAG_BG_EXCLUSIVE) != 0;
    s_bg.xiaozhi_suppressed = bg_ex || s_bg.live_call_active || s_bg.ptt_active;
    (void)ctx;
}

static void set_idle_captions(const mp_ctx_t *ctx)
{
    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);
    s_bg.caption_user[0] = '\0';
    snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
             muse_tr(lang,
                     "Chạm đúp · Nút AI · Nói \"Hi Muse\"",
                     "Double-tap · AI key · Say \"Hi Muse\"",
                     "双击屏幕 · AI键 · 说 \"Hi Muse\""));
}

static void ensure_init(mp_ctx_t *ctx)
{
    if (s_bg.initialized) return;
    memset(&s_bg, 0, sizeof(s_bg));
    s_bg.initialized = true;
    muse_prefs_load(ctx, &s_bg.prefs);
    muse_cloud_init();
    if (ctx && ctx->audio) {
        muse_ble_bridge_attach_audio(ctx->audio);
    }
    muse_wake_hi_init(on_wake_word_detected);
#ifdef ESP_PLATFORM
    mp_transfer_ble_set_muse_mode(true);
    muse_wifi_voice_init();
    snprintf(s_bg.ble_device_name, sizeof(s_bg.ble_device_name), "%s",
             mp_transfer_ble_muse_name());
    s_bg.ble_state = MUSE_BLE_ADVERTISING;
#else
    snprintf(s_bg.ble_device_name, sizeof(s_bg.ble_device_name), "MuseGadget-EMO1");
    s_bg.ble_state = (s_bg.prefs.flags & MUSE_FLAG_BLE_PAIRED)
                         ? MUSE_BLE_CONNECTED
                         : MUSE_BLE_IDLE;
#endif
    apply_audio_ownership(ctx);
    set_idle_captions(ctx);
}

void muse_bg_sync_prefs(mp_ctx_t *ctx, const muse_ai_prefs_t *prefs)
{
    ensure_init(ctx);
    if (!prefs) return;
    bool lang_changed = (s_bg.prefs.lang != prefs->lang);
    s_bg.prefs = *prefs;
    if ((prefs->flags & MUSE_FLAG_BLE_PAIRED) && s_bg.ble_state == MUSE_BLE_IDLE) {
        s_bg.ble_state = MUSE_BLE_CONNECTED;
    } else if (!(prefs->flags & MUSE_FLAG_BLE_PAIRED) && s_bg.ble_state == MUSE_BLE_CONNECTED) {
        s_bg.ble_state = MUSE_BLE_IDLE;
    }
    apply_audio_ownership(ctx);
    muse_ble_bridge_set_speaker_on((s_bg.prefs.flags & MUSE_FLAG_SPEAKER_ON) != 0);
    if (lang_changed && s_bg.voice_state == MUSE_VOICE_IDLE) {
        set_idle_captions(ctx);
    }
}

void muse_bg_snapshot(mp_ctx_t *ctx, muse_bg_snapshot_t *out)
{
    ensure_init(ctx);
    memset(out, 0, sizeof(*out));
    out->voice_state = s_bg.voice_state;
    out->ble_state = s_bg.ble_state;
    out->ble_ptt_ready = s_bg.ble_ptt_ready;
    out->ble_link_state = s_bg.ble_link_state;
    out->live_call_active = s_bg.live_call_active;
    out->ptt_active = s_bg.ptt_active;
    out->xiaozhi_suppressed = s_bg.xiaozhi_suppressed;
    out->wifi_online = (ctx && ctx->sensors) ? ctx->sensors->wifi_online : false;
    out->bg_exclusive = (s_bg.prefs.flags & MUSE_FLAG_BG_EXCLUSIVE) != 0;
    out->speaker_on = (s_bg.prefs.flags & MUSE_FLAG_SPEAKER_ON) != 0;
    muse_cloud_status_t cst;
    muse_cloud_get_status(&cst);
    out->cloud_state = cst.state;
    out->cloud_http_status = cst.http_status;
    /* The voice session's connection is what matters; muse_cloud only syncs on request. */
    switch (muse_wifi_voice_link()) {
    case MUSE_WIFI_LINK_CONNECTING:  out->cloud_state = MUSE_CLOUD_CONNECTING; break;
    case MUSE_WIFI_LINK_REACHABLE:   out->cloud_state = MUSE_CLOUD_READY; break;
    case MUSE_WIFI_LINK_UNREACHABLE: out->cloud_state = MUSE_CLOUD_NET_ERR; break;
    default: break;
    }
    out->connecting = s_bg.connecting;
    out->notice_active = s_bg.notice_active;
    out->asleep = s_bg.asleep;
    out->token_set = cst.token_present || ((s_bg.prefs.flags & MUSE_FLAG_TOKEN_SET) != 0);
    out->pair_confirm_armed = muse_link_setup_confirm_armed();
    out->setup_complete = muse_link_setup_is_set_up();
    snprintf(out->vm_name, sizeof(out->vm_name), "%s", cst.vm_name);
    out->mic_level = s_bg.mic_level;
    out->spk_level = s_bg.spk_level;
    out->voice_turns = s_bg.prefs.voice_turns;
    out->cam_snap_count = s_bg.cam_snap_count;
    snprintf(out->ble_device_name, sizeof(out->ble_device_name), "%s", s_bg.ble_device_name);
    snprintf(out->caption_user, sizeof(out->caption_user), "%s", s_bg.caption_user);
    snprintf(out->caption_ai, sizeof(out->caption_ai), "%s", s_bg.caption_ai);
}

/* True if Muse can be talked to now; otherwise says what is missing. */
static bool muse_available(mp_ctx_t *ctx, muse_lang_t lang)
{
#ifdef ESP_PLATFORM
    muse_ble_bridge_state_t mg_st;
    muse_ble_bridge_get_state(&mg_st);
    if (mg_st.connected) return true;
    mp_transfer_ble_muse_refresh_adv(true);
    snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
             muse_link_setup_is_set_up()
                 ? muse_tr(lang, "Đang chờ Wi-Fi kết nối tới Muse AI...",
                           "Waiting for Wi-Fi to reach Muse AI...",
                           "正在等待 Wi-Fi 连接 Muse AI...")
                 : muse_tr(lang, "Mở app Muse trên điện thoại để kích hoạt lần đầu",
                           "Open Muse app on phone for one-time setup",
                           "请打开手机 Muse App 完成首次激活"));
    if (ctx && ctx->toast) ctx->toast(ctx, s_bg.caption_ai);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
    return false;
#else
    (void)ctx;
    (void)lang;
    return true;
#endif
}

bool muse_bg_start_listening(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);
    if (!muse_available(ctx, lang)) return false;
    s_bg.notice_active = false;
    s_bg.live_call_active = true;
    s_bg.ptt_active = false;
    s_bg.voice_state = MUSE_VOICE_LISTENING;
    s_bg.mic_level = 64;
    s_bg.spk_level = 0;
    muse_ble_bridge_live_call(true);
    s_bg.phase_until_ms = (ctx ? ctx->now_ms : 0u) + 3200u;
    snprintf(s_bg.caption_user, sizeof(s_bg.caption_user), "%s",
             muse_tr(lang, "Đang lắng nghe...",
                     "Listening...",
                     "正在聆听..."));
    snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
             muse_tr(lang, "Hãy nói ngay · Chạm đúp lần nữa để ngừng",
                     "Speak now · Double-tap again to stop",
                     "请直接说话 · 再次双击停止"));
    apply_audio_ownership(ctx);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_DOUBLE);
    return true;
}

bool muse_bg_toggle_live_call(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    if (s_bg.live_call_active || s_bg.voice_state != MUSE_VOICE_IDLE) {
        muse_bg_stop_call(ctx);
        return false;
    }
    return muse_bg_start_listening(ctx);
}

void muse_bg_stop_call(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    s_bg.live_call_active = false;
    s_bg.ptt_active = false;
    s_bg.voice_state = MUSE_VOICE_IDLE;
    s_bg.mic_level = 0;
    s_bg.spk_level = 0;
    s_bg.phase_until_ms = 0;
    s_bg.connecting = false;
    s_bg.notice_active = false;
    muse_ble_bridge_live_call(false);
    apply_audio_ownership(ctx);
    set_idle_captions(ctx);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_CLICK);
}

void muse_bg_ptt_begin(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);
    if (!muse_available(ctx, lang)) return;
    s_bg.notice_active = false;
    s_bg.ptt_active = true;
    s_bg.voice_state = MUSE_VOICE_LISTENING;
    s_bg.mic_level = 78;
    s_bg.spk_level = 0;
    s_bg.phase_until_ms = 0;
    muse_ble_bridge_ptt_begin();
    snprintf(s_bg.caption_user, sizeof(s_bg.caption_user), "%s",
             muse_tr(lang, "Đang ghi âm Push-to-Talk...",
                     "Recording Push-to-Talk...",
                     "正在按住对讲录音..."));
    snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
             muse_tr(lang, "Thả nút BOOT để gửi cho Muse AI",
                     "Release BOOT button to send to Muse AI",
                     "松开 BOOT 键发送给 Muse AI"));
    apply_audio_ownership(ctx);
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
}

void muse_bg_ptt_end(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    if (!s_bg.ptt_active) return;
    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);
    s_bg.ptt_active = false;
    s_bg.voice_state = MUSE_VOICE_THINKING;
    s_bg.mic_level = 0;
    s_bg.phase_until_ms = (ctx ? ctx->now_ms : 0u) + 900u;
    muse_ble_bridge_ptt_end();
    snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
             muse_tr(lang, "Muse AI đang suy nghĩ...",
                     "Muse AI is thinking...",
                     "Muse AI 正在思考..."));
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_SOFT);
}

bool muse_bg_toggle_ble_pair(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);
    if (s_bg.ble_state == MUSE_BLE_IDLE) {
        s_bg.ble_state = MUSE_BLE_ADVERTISING;
#ifdef ESP_PLATFORM
        mp_transfer_ble_set_muse_mode(true);
#endif
        s_bg.phase_until_ms = (ctx ? ctx->now_ms : 0u) + 1800u;
        if (ctx && ctx->toast) {
            ctx->toast(ctx, muse_tr(lang, "Đang phát Bluetooth MuseGadget-EMO1",
                                    "Advertising BLE MuseGadget-EMO1",
                                    "正在广播蓝牙 MuseGadget-EMO1"));
        }
        return true;
    }
#ifdef ESP_PLATFORM
    mp_transfer_ble_set_muse_mode(false);
    mp_transfer_ble_stop();
#endif
    s_bg.ble_state = MUSE_BLE_IDLE;
    s_bg.prefs.flags &= (uint8_t)~MUSE_FLAG_BLE_PAIRED;
    muse_prefs_save(ctx, &s_bg.prefs);
    return false;
}

bool muse_bg_set_token_demo(mp_ctx_t *ctx, bool set)
{
    ensure_init(ctx);
    if (set) {
        s_bg.prefs.flags |= MUSE_FLAG_TOKEN_SET;
    } else {
        s_bg.prefs.flags &= (uint8_t)~MUSE_FLAG_TOKEN_SET;
    }
    muse_prefs_save(ctx, &s_bg.prefs);
    return set;
}

#ifdef ESP_PLATFORM
#define PHOTO_MAX_PIXELS  (320u * 240u)
#define PHOTO_JPEG_BYTES  65536u
#define PHOTO_QUALITY     72

/* The latest camera frame as a malloc'd base64 JPEG in PSRAM. Not mirrored, so that text in
 * it stays readable. NULL while the camera has no picture yet, or without memory. */
static char *photo_base64(mp_ctx_t *ctx, size_t *out_len)
{
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    uint16_t *px = heap_caps_malloc(PHOTO_MAX_PIXELS * sizeof(*px), caps);
    uint8_t *jpeg = heap_caps_malloc(PHOTO_JPEG_BYTES, caps);
    char *b64 = NULL;
    int w = 0, h = 0;
    if (px && jpeg &&
        mp_hw_camera_copy_latest(ctx, px, PHOTO_MAX_PIXELS, &w, &h, NULL) &&
        !mp_hw_camera_is_uniform(px, w, h)) {
        size_t len = mp_jpeg_encode_rgb565(px, w, h, false, PHOTO_QUALITY, jpeg, PHOTO_JPEG_BYTES);
        size_t cap = (len + 2u) / 3u * 4u + 1u;
        if (len) b64 = heap_caps_malloc(cap, caps);
        if (b64 && mbedtls_base64_encode((unsigned char *)b64, cap, out_len, jpeg, len) != 0) {
            free(b64);
            b64 = NULL;
        }
        ESP_LOGW("muse_camera", "Photo %dx%d, JPEG %u bytes, ready=%d", w, h,
                 (unsigned)len, b64 ? 1 : 0);
    }
    free(px);
    free(jpeg);
    return b64;
}
#endif

bool muse_bg_capture_camera(mp_ctx_t *ctx)
{
    ensure_init(ctx);
    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);
    bool cam_ready = (ctx && ctx->sensors) ? ctx->sensors->camera_ready : false;
    bool wrong_slot = (ctx && ctx->sensors) ? ctx->sensors->camera_wrong_slot : false;
    if (wrong_slot) {
        if (ctx && ctx->toast) {
            ctx->toast(ctx, muse_tr(lang, "Camera chỉ hỗ trợ khe bên trái",
                                    "Camera supports LEFT slot only",
                                    "摄像头仅支持左侧插槽"));
        }
        return false;
    }
    if (!cam_ready) {
        if (ctx && ctx->toast) {
            ctx->toast(ctx, muse_tr(lang, "Chưa gắn module Camera khe trái",
                                    "Attach Camera module to LEFT slot",
                                    "请先在左侧插槽安装摄像头模块"));
        }
        return false;
    }

#ifdef ESP_PLATFORM
    if (!muse_wifi_voice_is_ready()) {
        if (ctx && ctx->toast) {
            ctx->toast(ctx, muse_tr(lang, "Cần Wi-Fi để gửi ảnh cho Muse AI",
                                    "Wi-Fi is needed to send photos",
                                    "需要 Wi-Fi 连接 Muse AI"));
        }
        return false;
    }
    size_t photo_len = 0;
    char *photo = photo_base64(ctx, &photo_len);
    bool got_frame = photo != NULL;
#else
    const uint16_t *rgb = NULL;
    int w = 0, h = 0;
    uint32_t seq = 0;
    bool got_frame = (ctx && ctx->camera_grab_frame) &&
                     ctx->camera_grab_frame(ctx, &rgb, &w, &h, &seq) &&
                     rgb != NULL && w > 0 && h > 0;
#endif
    if (!got_frame) {
        if (ctx && ctx->toast) {
            ctx->toast(ctx, muse_tr(lang, "Camera đang khởi động, thử lại sau 1 giây...",
                                    "Camera starting, try again in 1s...",
                                    "摄像头正在启动，请稍候重试..."));
        }
        return false;
    }
#ifdef ESP_PLATFORM
    s_bg.notice_active = false;
    if (!muse_ble_bridge_photo_note(photo, photo_len)) {
        if (ctx && ctx->toast) {
            ctx->toast(ctx, muse_tr(lang, "Chưa gửi được ảnh, hãy thử lại",
                                    "Photo not sent, try again",
                                    "发送失败，请重试"));
        }
        return false;
    }
#else
    if (!muse_bg_start_listening(ctx)) return false;
#endif
    s_bg.cam_snap_count++;
    if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_DOUBLE);
    if (ctx && ctx->toast) {
        ctx->toast(ctx, muse_tr(lang, "Đã chụp ảnh · Hãy nói câu hỏi",
                                "Photo captured · Ask your question",
                                "已拍照 · 请直接说话"));
    }
    return true;
}

bool muse_bg_is_xiaozhi_suppressed(void)
{
    return s_bg.initialized && s_bg.xiaozhi_suppressed;
}

#ifdef ESP_PLATFORM
#define MUSE_NOTICE_SHOW_MS 8000u

static const char *notice_text(uint8_t notice, muse_lang_t lang)
{
    switch (notice) {
    case MUSE_NOTICE_WAKE_REFUSED:
        return muse_tr(lang, "Muse đang ngủ · Mở app Muse trên điện thoại",
                       "Muse is asleep · Open the Muse phone app",
                       "请打开手机 Muse App 唤醒");
    case MUSE_NOTICE_NOT_HEARD:
        return muse_tr(lang, "Muse chưa nghe rõ, hãy thử lại",
                       "Muse didn't catch that, try again",
                       "未听清，请重试");
    case MUSE_NOTICE_UNREACHABLE:
        return muse_tr(lang, "Chưa kết nối được Muse, hãy thử lại",
                       "Can't reach Muse, try again",
                       "无法连接 Muse，请重试");
    default:
        return muse_tr(lang, "Muse chưa trả lời được, hãy thử lại",
                       "Muse couldn't answer, try again",
                       "Muse 未回复，请重试");
    }
}

/* Shows why a conversation ended by itself, for a while, then the idle caption again. */
static void update_notice(mp_ctx_t *ctx, const muse_ble_bridge_state_t *st,
                          uint32_t now, muse_lang_t lang)
{
    if (st->notice_seq != s_bg.notice_seq) {
        s_bg.notice_seq = st->notice_seq;
        s_bg.notice_active = true;
        s_bg.notice_until_ms = now + MUSE_NOTICE_SHOW_MS;
        if (ctx && ctx->toast) ctx->toast(ctx, notice_text(st->notice, lang));
        if (ctx && ctx->haptic) ctx->haptic(ctx, MP_HAPTIC_TICK);
    }
    if (st->wifi_active || (int32_t)(now - s_bg.notice_until_ms) >= 0) s_bg.notice_active = false;
}
#endif

static void service_start(mp_ctx_t *ctx)
{
    s_bg.initialized = false;
    ensure_init(ctx);
}

static void service_tick(mp_ctx_t *ctx, bool visible)
{
    ensure_init(ctx);
    uint32_t now = ctx ? ctx->now_ms : 0u;
    uint32_t step = visible ? 120u : 1000u;
    if (s_bg.next_bg_tick_ms && (int32_t)(now - s_bg.next_bg_tick_ms) < 0) return;
    s_bg.next_bg_tick_ms = now + step;

    bool wifi_on = (ctx && ctx->sensors) ? ctx->sensors->wifi_online : false;
    muse_cloud_set_wifi_online(wifi_on);
    muse_wifi_voice_set_wifi_online(wifi_on);

    muse_lang_t lang = muse_effective_lang(ctx, s_bg.prefs.lang);

    /* Sync real muse_gadget_ble + NimBLE state on ESP32-S31, or advance host simulation */
#ifdef ESP_PLATFORM
    mp_transfer_ble_status_t ble_st;
    mp_transfer_ble_get_status(&ble_st);
    muse_ble_bridge_state_t mg_st;
    muse_ble_bridge_get_state(&mg_st);
    snprintf(s_bg.ble_device_name, sizeof(s_bg.ble_device_name), "%s",
             mp_transfer_ble_muse_name());
    s_bg.ble_ptt_ready = mg_st.ptt_ready;
    s_bg.ble_link_state = mg_st.link_state;
    update_notice(ctx, &mg_st, now, lang);
    s_bg.connecting = mg_st.hf_phase == MUSE_HF_CONNECTING;
    s_bg.asleep = mg_st.asleep;
    if (mg_st.connected || ble_st.connected) {
        if (s_bg.ble_state != MUSE_BLE_CONNECTED) {
            s_bg.ble_state = MUSE_BLE_CONNECTED;
            s_bg.prefs.flags |= MUSE_FLAG_BLE_PAIRED;
            muse_prefs_save(ctx, &s_bg.prefs);
        }
        if (mg_st.subtitle[0]) {
            snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s", mg_st.subtitle);
        }
        s_bg.live_call_active = mg_st.live_call_active;
        /* Pause offline "Hi Muse" detector only while capturing/speaking so Muse never self-triggers */
        muse_wake_hi_set_paused(mg_st.audio_playing || mg_st.capturing || mg_st.wifi_active ||
                                mg_st.hf_phase == MUSE_HF_CAPTURING || s_bg.ptt_active);
        if (mg_st.audio_playing || mg_st.assistant_state == 3 /* responding */) {
            if (s_bg.voice_state != MUSE_VOICE_SPEAKING) {
                s_bg.prefs.voice_turns++;
                muse_prefs_save(ctx, &s_bg.prefs);
            }
            s_bg.voice_state = MUSE_VOICE_SPEAKING;
            s_bg.spk_level = mg_st.spk_level > 6u ? mg_st.spk_level : 42u;
            s_bg.mic_level = 0;
        } else if (s_bg.connecting) {
            s_bg.voice_state = MUSE_VOICE_THINKING;
            s_bg.mic_level = 0;
            s_bg.spk_level = 0;
            snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                     muse_tr(lang, "Đang kết nối Muse, chờ một chút...",
                             "Connecting to Muse, one moment...",
                             "正在连接 Muse AI..."));
        } else if (mg_st.capturing || mg_st.hf_phase == MUSE_HF_CAPTURING ||
                   mg_st.hf_phase == MUSE_HF_ARMED || s_bg.ptt_active) {
            s_bg.voice_state = MUSE_VOICE_LISTENING;
            uint8_t hw_lvl = atomic_load_explicit(&s_hw_mic_level, memory_order_relaxed);
            s_bg.mic_level = hw_lvl > 8u ? hw_lvl : 22u;
            s_bg.spk_level = 0;
            if (!mg_st.subtitle[0]) {
                snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                         muse_tr(lang, "Hãy nói ngay · Chạm đúp để ngừng",
                                 "Speak now · Double-tap to stop",
                                 "请直接说话 · 再次双击停止"));
            }
        } else if (mg_st.assistant_state == 2 /* thinking */ ||
                   mg_st.hf_phase == MUSE_HF_WAITING_REPLY) {
            s_bg.voice_state = MUSE_VOICE_THINKING;
            s_bg.mic_level = 0;
            s_bg.spk_level = 0;
            if (!mg_st.subtitle[0]) {
                snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                         muse_tr(lang, "Muse AI đang suy nghĩ...",
                                 "Muse AI is thinking...",
                                 "Muse AI 正在思考..."));
            }
        } else {
            s_bg.voice_state = MUSE_VOICE_IDLE;
            s_bg.mic_level = 0;
            s_bg.spk_level = 0;
            if (s_bg.notice_active) {
                snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                         notice_text(mg_st.notice, lang));
            } else if (s_bg.asleep) {
                snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                         notice_text(MUSE_NOTICE_WAKE_REFUSED, lang));
            } else if (!mg_st.subtitle[0]) {
                snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                         mg_st.ptt_ready
                             ? muse_tr(lang, "Chạm đúp · Nút AI · Nói \"Hi Muse\"",
                                       "Double-tap · AI key · Say \"Hi Muse\"",
                                       "双击屏幕 · AI键 · 说 \"Hi Muse\"")
                             : muse_tr(lang, "Đang xác thực với app Muse...",
                                       "Handshaking with Muse app...",
                                       "正在与 Muse App 握手..."));
            }
        }
    } else {
        muse_wake_hi_set_paused(false);
        s_bg.ble_state = ble_st.advertising ? MUSE_BLE_ADVERTISING : MUSE_BLE_IDLE;
        s_bg.ble_ptt_ready = false;
        s_bg.live_call_active = false;
        if (!s_bg.ptt_active) {
            s_bg.voice_state = MUSE_VOICE_IDLE;
            s_bg.mic_level = 0;
            s_bg.spk_level = 0;
        }
    }
#else
    if (s_bg.ble_state == MUSE_BLE_ADVERTISING && s_bg.phase_until_ms &&
        (int32_t)(now - s_bg.phase_until_ms) >= 0) {
        s_bg.ble_state = MUSE_BLE_CONNECTED;
        s_bg.ble_ptt_ready = true;
        s_bg.prefs.flags |= MUSE_FLAG_BLE_PAIRED;
        s_bg.phase_until_ms = 0;
        muse_prefs_save(ctx, &s_bg.prefs);
        if (!visible && ctx) {
            mp_notify_post(ctx, MP_ID_MUSE_AI, 1, MUSE_TAB_SETUP,
                           muse_tr(lang, "Muse AI đã ghép đôi BLE",
                                   "Muse AI BLE paired",
                                   "Muse AI 蓝牙已配对"),
                           s_bg.ble_device_name);
        }
    }

    /* Host simulator voice turn progression */
    if (s_bg.voice_state == MUSE_VOICE_LISTENING) {
        s_bg.mic_level = (uint8_t)(38u + ((now / 120u) * 19u) % 58u);
        s_bg.spk_level = 0;
        if (s_bg.live_call_active && s_bg.phase_until_ms &&
            (int32_t)(now - s_bg.phase_until_ms) >= 0) {
            s_bg.voice_state = MUSE_VOICE_THINKING;
            s_bg.mic_level = 0;
            s_bg.phase_until_ms = now + 900u;
            snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                     muse_tr(lang, "Muse AI đang xử lý...",
                             "Muse AI is thinking...",
                             "Muse AI 正在思考..."));
        }
    } else if (s_bg.voice_state == MUSE_VOICE_THINKING) {
        if (s_bg.phase_until_ms && (int32_t)(now - s_bg.phase_until_ms) >= 0) {
            s_bg.voice_state = MUSE_VOICE_SPEAKING;
            s_bg.spk_level = 72;
            s_bg.phase_until_ms = now + 2600u;
            s_bg.prefs.voice_turns++;
            muse_prefs_save(ctx, &s_bg.prefs);
            snprintf(s_bg.caption_ai, sizeof(s_bg.caption_ai), "%s",
                     muse_tr(lang,
                             "Xin chào! Muse AI sẵn sàng hỗ trợ bạn bằng giọng nói.",
                             "Hello! Muse AI is ready to chat hands-free.",
                             "你好！Muse AI 已准备好与你实时语音对话。"));
            if (!visible && ctx) {
                mp_notify_post(ctx, MP_ID_MUSE_AI, 2, MUSE_TAB_TALK,
                               muse_tr(lang, "Muse AI đã trả lời",
                                       "Muse AI replied",
                                       "Muse AI 已回复"),
                               s_bg.caption_ai);
            }
        }
    } else if (s_bg.voice_state == MUSE_VOICE_SPEAKING) {
        s_bg.spk_level = (uint8_t)(34u + ((now / 100u) * 23u) % 62u);
        if (s_bg.phase_until_ms && (int32_t)(now - s_bg.phase_until_ms) >= 0) {
            if (s_bg.live_call_active) {
                s_bg.voice_state = MUSE_VOICE_LISTENING;
                s_bg.spk_level = 0;
                s_bg.mic_level = 50;
                s_bg.phase_until_ms = now + 4500u;
            } else {
                s_bg.voice_state = MUSE_VOICE_IDLE;
                s_bg.spk_level = 0;
                s_bg.phase_until_ms = 0;
                apply_audio_ownership(ctx);
            }
        }
    }
#endif
}

static void service_stop(mp_ctx_t *ctx)
{
    (void)ctx;
    s_bg.live_call_active = false;
    s_bg.ptt_active = false;
    s_bg.voice_state = MUSE_VOICE_IDLE;
    s_bg.xiaozhi_suppressed = false;
    s_bg.initialized = false;
}

const mp_service_t mp_service_muse_ai = {
    .start = service_start,
    .tick  = service_tick,
    .stop  = service_stop,
};
