// SPDX-License-Identifier: Apache-2.0
#include "muse_ble_bridge.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(ESP_PLATFORM) && defined(CONFIG_MUSE_GADGET_BLE_AUDIO) && CONFIG_MUSE_GADGET_BLE_AUDIO
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "mg_ble.h"
#include "mg_voice.h"
#include "mgcommands.h"
#include "mp_audio.h"
#include "mp_transfer_ble.h"
#include "muse_link_setup.h"
#include "muse_wifi_voice.h"

static const char *TAG = "muse_ble_bridge";

#define MIC_RING_CAP        16384u /* 1.024 s at 16 kHz mono (32 KiB in PSRAM) */
#define MIC_RING_MASK       (MIC_RING_CAP - 1u)
#define VOICE_CHUNK_SAMPLES 320u   /* 20 ms at 16 kHz */
#define PREROLL_SAMPLES     6400u  /* 400 ms pre-roll so first syllable is never clipped */
#define PTT_POSTROLL_MS     200u
#define HF_VAD_START_RMS    360u   /* speech onset threshold (~-39 dBFS) */
#define HF_VAD_CONT_RMS     280u   /* speech continuation threshold */
#define HF_START_CONSEC     2u     /* 40 ms of speech triggers capture */
#define HF_MIN_SPEECH_MS    460u   /* minimum speech before silence endpointing */
#define HF_END_SILENCE_MS   1050u  /* trailing silence to auto-send utterance */
#define HF_MAX_SPEECH_MS    14000u /* max utterance cap */
#define HF_ARM_TIMEOUT_US   10000000LL /* 10 s waiting for user to speak */
#define HF_REPLY_WAIT_US    18000000LL /* 18 s max waiting for Muse reply */
#define HF_REPLY_TAIL_US    650000LL   /* 650 ms quiet after Muse finishes speaking before re-arming */
#define NOTE_ONSET_MS       8000u  /* a hands-free note with no speech is sent after this */
#define NOTE_MAX_MS         18000u /* the Muse session accepts notes up to 20 s */
#define SPK_IDLE_CLOSE_US   450000LL
#define CAPTION_STAY_US     8000000LL  /* a finished reply stays readable */
#define CAPTION_EVERY_US    200000LL
#define SPK_AUDIBLE_RMS     40u        /* quieter is the silence between replies */
#define SPK_PAUSE_US        600000LL   /* a pause within a reply */
#define VOICE_TX_STACK      12288u /* PSRAM stack for LC3/SBC encode + mg_voice */

typedef struct {
    bool inited;
    bool speaker_on;
    uint8_t speaker_vol;
    uint8_t assistant_state;
    uint8_t live_call_state;
    bool live_call_active;
    _Atomic bool handsfree_want;
    _Atomic bool stop_flush_req;
    _Atomic uint8_t hf_phase;
    _Atomic bool ptt_holding;
    _Atomic uint8_t spk_level;
    _Atomic bool note_ptt;         /* the Wi-Fi note ends when BOOT is released */
    _Atomic uint8_t notice;
    _Atomic uint32_t notice_seq;
    mp_audio_t *audio;
    bool spk_open;
    int64_t spk_last_write_us;
    uint32_t spk_frames_total;
    int16_t *mic_ring;
    _Atomic uint32_t mic_wr;
    _Atomic uint32_t mic_rd;
    TaskHandle_t voice_task;
    char subtitle[MUSE_CAPTION_MAX];
    size_t subtitle_len;
    int64_t subtitle_us;     /* when its words last changed */
} muse_ble_rt_t;

static muse_ble_rt_t *s_rt = NULL;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static uint32_t calc_rms_raw(const int16_t *pcm, size_t frames)
{
    if (!pcm || frames == 0) return 0;
    int64_t sum_sq = 0;
    size_t step = frames > 64 ? (frames / 64) : 1;
    size_t cnt = 0;
    for (size_t i = 0; i < frames; i += step) {
        int32_t v = pcm[i];
        sum_sq += (int64_t)v * v;
        cnt++;
    }
    if (cnt == 0) return 0;
    return (uint32_t)sqrtf((float)sum_sq / (float)cnt);
}

static uint8_t calc_rms_pct(const int16_t *pcm, size_t frames)
{
    uint32_t rms = calc_rms_raw(pcm, frames);
    int pct = (int)(rms / 110u);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return (uint8_t)pct;
}

static const char *cb_model(void)
{
    return "ESP-Mosaico";
}

static bool cb_boot_healthy(void)
{
    return true;
}

static int cb_battery_pct(void)
{
    return 100;
}

static int cb_speaker_volume(void)
{
    if (!s_rt) return 85;
    return s_rt->speaker_on ? (int)s_rt->speaker_vol : 0;
}

static void cb_set_speaker_volume(uint8_t volume)
{
    if (!s_rt) return;
    portENTER_CRITICAL(&s_lock);
    s_rt->speaker_on = (volume > 0);
    if (volume > 0) s_rt->speaker_vol = volume;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGW(TAG, "Phone set speaker volume=%u", (unsigned)volume);
}

static bool cb_speaker_write(const int16_t *pcm, size_t frames)
{
    if (!s_rt || !pcm || frames == 0) return false;
    uint8_t lvl = s_rt->speaker_on ? calc_rms_pct(pcm, frames) : 0;
    atomic_store_explicit(&s_rt->spk_level, lvl, memory_order_relaxed);
    if (!s_rt->speaker_on) return true;
    mp_audio_t *aud = s_rt->audio;
    if (!aud) {
        ESP_LOGW(TAG, "cb_speaker_write: mp_audio not attached yet");
        return false;
    }
    if (!s_rt->spk_open) {
        if (!mp_audio_stream_open(aud, 16000u, 640u)) {
            ESP_LOGW(TAG, "mp_audio_stream_open failed");
            return false;
        }
        mp_audio_stream_set_paused(aud, false);
        s_rt->spk_open = true;
        ESP_LOGW(TAG, "Muse speaker stream opened via mp_audio (16kHz -> ES8311)");
    }
    for (int wait = 0; wait < 20 && mp_audio_stream_buffered(aud) > 12000u; ++wait) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    (void)mp_audio_stream_write_resample(aud, pcm, frames, 16000u, 1u);
    s_rt->spk_last_write_us = esp_timer_get_time();
    s_rt->spk_frames_total += (uint32_t)frames;
    return true;
}

static void cb_assistant_state(uint8_t state)
{
    if (!s_rt) return;
    portENTER_CRITICAL(&s_lock);
    s_rt->assistant_state = state;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGW(TAG, "Muse assistant_state=%u", (unsigned)state);
    if (s_rt->voice_task) xTaskNotifyGive(s_rt->voice_task);
}

static void cb_live_call(uint8_t state)
{
    if (!s_rt) return;
    bool active = (state == mg_live_call_state_live || state == mg_live_call_state_connecting);
    portENTER_CRITICAL(&s_lock);
    s_rt->live_call_state = state;
    s_rt->live_call_active = active;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGW(TAG, "Muse live_call_state=%u active=%d", (unsigned)state, active ? 1 : 0);
    if (s_rt->voice_task) xTaskNotifyGive(s_rt->voice_task);
}

static void cb_attention(void)
{
    if (s_rt && s_rt->voice_task) {
        xTaskNotifyGive(s_rt->voice_task);
    }
}

static const mg_subs_caps_t *cb_subtitle_caps(void)
{
    static const mg_subs_caps_t k_caps = {
        .flags = 0,
        .lines = 2,
        .chars_per_line = 34,
        .max_words_bytes = 240,
    };
    return &k_caps;
}

static bool cb_subtitle_ready(void)
{
    return s_rt != NULL;
}

static void cb_subtitle(const mg_subs_event_t *ev)
{
    if (!s_rt || !ev) return;
    portENTER_CRITICAL(&s_lock);
    if (ev->sub == 5 /* clear */) {
        s_rt->subtitle[0] = '\0';
        s_rt->subtitle_len = 0;
    } else if (ev->sub == 3 /* words */ && ev->words && ev->count > 0) {
        if ((ev->flags & 2u) || ev->char_offset == 0) {
            s_rt->subtitle[0] = '\0';
            s_rt->subtitle_len = 0;
        }
        for (uint8_t i = 0; i < ev->count; ++i) {
            const mg_subs_word_t *w = &ev->words[i];
            if (!w->utf8 || w->len == 0) continue;
            if (s_rt->subtitle_len > 0 && s_rt->subtitle_len + 1 < sizeof(s_rt->subtitle)) {
                s_rt->subtitle[s_rt->subtitle_len++] = ' ';
            }
            size_t avail = sizeof(s_rt->subtitle) - 1 - s_rt->subtitle_len;
            size_t copy = w->len < avail ? w->len : avail;
            if (copy > 0) {
                memcpy(s_rt->subtitle + s_rt->subtitle_len, w->utf8, copy);
                s_rt->subtitle_len += copy;
                s_rt->subtitle[s_rt->subtitle_len] = '\0';
            }
        }
        s_rt->subtitle_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&s_lock);
}

static bool cb_proof_key(uint8_t k[MG_TOKEN_PROOF_KEY_LEN])
{
    return muse_link_setup_get_proof_key(k);
}

static bool cb_set_up(void)
{
    return muse_link_setup_is_set_up();
}

static void cb_proof_clear(void)
{
    muse_link_setup_clear_credentials();
    mg_ble_proof_clear_done(true);
}

static bool cb_session_credentials(mg_session_creds_t *c)
{
    if (!c) return false;
    memset(c, 0, sizeof(*c));
    return muse_link_setup_get_session_creds(
        c->node_id, sizeof(c->node_id),
        c->access_token, sizeof(c->access_token),
        c->refresh_token, sizeof(c->refresh_token),
        c->proof_k, &c->proof_k_set);
}

static bool cb_session_store_tokens(const char *access_token, const char *refresh_token,
                                    uint64_t access_expires_at)
{
    (void)access_expires_at;
    return muse_link_setup_store_tokens(access_token, refresh_token);
}

static bool cb_setup_active(void)
{
    return muse_link_setup_session_active();
}

static void cb_adv_fast(const char *why)
{
    ESP_LOGW(TAG, "Fast BLE advertising requested (%s)", why ? why : "");
    mp_transfer_ble_muse_refresh_adv(true);
}

static void cb_refresh_advertising(void)
{
    if (mg_ble_wants_advertising()) {
        mp_transfer_ble_muse_refresh_adv(false);
    }
}

static size_t mic_ring_avail(void)
{
    uint32_t wr = atomic_load_explicit(&s_rt->mic_wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&s_rt->mic_rd, memory_order_relaxed);
    return (size_t)(wr - rd);
}

static size_t mic_ring_pop(int16_t *out, size_t max_samples)
{
    uint32_t wr = atomic_load_explicit(&s_rt->mic_wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&s_rt->mic_rd, memory_order_relaxed);
    uint32_t avail = wr - rd;
    if (avail > MIC_RING_CAP) {
        rd = wr - MIC_RING_CAP;
        avail = MIC_RING_CAP;
    }
    size_t take = avail < max_samples ? (size_t)avail : max_samples;
    for (size_t i = 0; i < take; ++i) {
        out[i] = s_rt->mic_ring[(rd + (uint32_t)i) & MIC_RING_MASK];
    }
    atomic_store_explicit(&s_rt->mic_rd, rd + (uint32_t)take, memory_order_release);
    return take;
}

static void mic_ring_drop_old(size_t keep_samples)
{
    uint32_t wr = atomic_load_explicit(&s_rt->mic_wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&s_rt->mic_rd, memory_order_relaxed);
    if (wr - rd > keep_samples) {
        atomic_store_explicit(&s_rt->mic_rd, wr - (uint32_t)keep_samples, memory_order_release);
    }
}

static void set_phase(muse_hf_phase_t phase)
{
    atomic_store_explicit(&s_rt->hf_phase, (uint8_t)phase, memory_order_release);
}

static bool speaker_busy(int64_t now_us)
{
    return s_rt->spk_open && s_rt->audio &&
           (mp_audio_stream_buffered(s_rt->audio) > 0u ||
            (now_us - s_rt->spk_last_write_us) < 250000LL);
}

/* The session's own reasons (muse_voice_call.c, muse_chat_session.cpp) as a notice. */
static muse_notice_t notice_for(const char *why)
{
    if (!why[0] || strstr(why, "CALL ENDED") || strstr(why, "ENDED THE CALL") ||
        strstr(why, "TIME LIMIT") || strstr(why, "CANCELLED")) return MUSE_NOTICE_NONE;
    if (strstr(why, "DIDN'T CATCH")) return MUSE_NOTICE_NOT_HEARD;
    if (strstr(why, "REACH MUSE") || strstr(why, "LOST CONNECTION")) {
        return muse_wifi_voice_wake_refused() ? MUSE_NOTICE_WAKE_REFUSED : MUSE_NOTICE_UNREACHABLE;
    }
    return MUSE_NOTICE_FAILED;
}

/* One Wi-Fi call or voice note. Voice task only. */
typedef struct {
    uint32_t id;
    bool live;         /* Muse is taking audio */
    bool note_sent;
    uint32_t note_ms;
    uint32_t speech_ms;
    uint32_t silence_ms;
    uint32_t mic_peak;          /* loudest since Muse last spoke, in a call */
    size_t played;              /* reply frames read, in a note */
    int64_t caption_due_us;
    int64_t audible_until_us;   /* Muse is speaking in a call until then */
} wifi_session_t;

static void wifi_session_over(const char *why)
{
    muse_notice_t notice = notice_for(why);
    ESP_LOGW(TAG, "Wi-Fi voice session over: %s", why[0] ? why : "complete");
    if (notice != MUSE_NOTICE_NONE) {
        atomic_store_explicit(&s_rt->notice, (uint8_t)notice, memory_order_release);
        atomic_fetch_add_explicit(&s_rt->notice_seq, 1, memory_order_acq_rel);
    }
    set_phase(MUSE_HF_IDLE);
    atomic_store_explicit(&s_rt->handsfree_want, false, memory_order_release);
}

/* Feeds the recorded question and ends it on release (PTT) or after a pause (hands-free). */
static void wifi_pump_note(wifi_session_t *w, int16_t *chunk)
{
    const bool ptt = atomic_load_explicit(&s_rt->note_ptt, memory_order_acquire);
    bool end = ptt && !atomic_load_explicit(&s_rt->ptt_holding, memory_order_acquire);
    while (mic_ring_avail() >= VOICE_CHUNK_SAMPLES) {
        (void)mic_ring_pop(chunk, VOICE_CHUNK_SAMPLES);
        muse_wifi_voice_feed_mic(chunk, VOICE_CHUNK_SAMPLES);
        w->note_ms += 20u;
        if (calc_rms_raw(chunk, VOICE_CHUNK_SAMPLES) >=
            (w->speech_ms ? HF_VAD_CONT_RMS : HF_VAD_START_RMS)) {
            w->speech_ms += 20u;
            w->silence_ms = 0;
        } else {
            w->silence_ms += 20u;
        }
    }
    if (!ptt) {
        end = w->speech_ms >= HF_MIN_SPEECH_MS / 2u ? w->silence_ms >= HF_END_SILENCE_MS
                                                    : w->note_ms >= NOTE_ONSET_MS;
    }
    if (!end && w->note_ms < NOTE_MAX_MS) return;
    muse_wifi_voice_note_end();
    w->note_sent = true;
    set_phase(MUSE_HF_WAITING_REPLY);
    ESP_LOGW(TAG, "Voice note sent (%u ms, speech %u ms)",
             (unsigned)w->note_ms, (unsigned)w->speech_ms);
}

/* Shows the page of the reply being said, as one run of words. */
static void set_reply_caption(char *text)
{
    for (char *p = text; *p; ++p) {
        if (*p == '\n') *p = ' ';
    }
    portENTER_CRITICAL(&s_lock);
    if (strcmp(s_rt->subtitle, text) != 0) {
        snprintf(s_rt->subtitle, sizeof(s_rt->subtitle), "%s", text);
        s_rt->subtitle_len = strlen(s_rt->subtitle);
        s_rt->subtitle_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&s_lock);
}

static void wifi_session_step(wifi_session_t *w, int16_t *chunk, int64_t now_us)
{
    const uint32_t id = muse_wifi_voice_session_id();
    if (id != w->id) {
        *w = (wifi_session_t){.id = id};
        portENTER_CRITICAL(&s_lock);
        s_rt->subtitle[0] = '\0';
        s_rt->subtitle_len = 0;
        portEXIT_CRITICAL(&s_lock);
        set_phase(MUSE_HF_CONNECTING);
    }
    const bool note = muse_wifi_voice_is_note();

    char text[MUSE_CAPTION_MAX] = {0};
    switch (muse_wifi_voice_poll_event(text, sizeof(text))) {
    case MUSE_WIFI_EV_READY:
        w->live = true;
        set_phase(MUSE_HF_CAPTURING);
        ESP_LOGW(TAG, "Muse is listening over Wi-Fi (%s)", note ? "note" : "call");
        break;
    case MUSE_WIFI_EV_REPLY:
        if (text[0] && !note) set_reply_caption(text);   /* a note's is only its opening */
        break;
    case MUSE_WIFI_EV_REPLY_START:
        set_phase(MUSE_HF_WAITING_REPLY);
        break;
    case MUSE_WIFI_EV_ENDED:
        wifi_session_over(text);   /* what is left in the speaker still plays */
        return;
    default:
        break;
    }

    bool flushed = false;
    size_t got = muse_wifi_voice_read_speaker(chunk, VOICE_CHUNK_SAMPLES, &flushed);
    if (flushed && s_rt->spk_open && s_rt->audio) mp_audio_stream_flush(s_rt->audio);
    /* A call streams silence between replies: played, it would keep the microphone muted. */
    if (got > 0 && !note) {
        if (calc_rms_raw(chunk, got) >= SPK_AUDIBLE_RMS) {
            if (now_us >= w->audible_until_us) {
                ESP_LOGW(TAG, "Muse is speaking over Wi-Fi (mic peak rms=%u)", (unsigned)w->mic_peak);
                w->mic_peak = 0;
            }
            w->audible_until_us = now_us + SPK_PAUSE_US;
        } else if (now_us >= w->audible_until_us) {
            got = 0;
        }
    }
    if (note && w->note_sent && now_us >= w->caption_due_us) {
        w->caption_due_us = now_us + CAPTION_EVERY_US;
        if (muse_wifi_voice_note_caption(w->played, text, sizeof(text))) set_reply_caption(text);
    }
    w->played += got;
    if (got > 0) {
        (void)cb_speaker_write(chunk, got);
    } else if (note && muse_wifi_voice_note_finish()) {
        wifi_session_over("");
        return;
    }

    if (!w->live) {
        mic_ring_drop_old(PREROLL_SAMPLES);   /* the first words may come before "ready" */
    } else if (note) {
        if (w->note_sent) mic_ring_drop_old(VOICE_CHUNK_SAMPLES);
        else wifi_pump_note(w, chunk);
    } else if (got > 0 || speaker_busy(now_us)) {
        mic_ring_drop_old(VOICE_CHUNK_SAMPLES);   /* Muse must not hear itself */
    } else {
        set_phase(MUSE_HF_CAPTURING);
        while (mic_ring_avail() >= VOICE_CHUNK_SAMPLES) {
            (void)mic_ring_pop(chunk, VOICE_CHUNK_SAMPLES);
            const uint32_t rms = calc_rms_raw(chunk, VOICE_CHUNK_SAMPLES);
            if (rms > w->mic_peak) w->mic_peak = rms;
            muse_wifi_voice_feed_mic(chunk, VOICE_CHUNK_SAMPLES);
        }
    }
}

static void close_idle_speaker(int64_t now_us)
{
    if (!s_rt->spk_open || (now_us - s_rt->spk_last_write_us) < SPK_IDLE_CLOSE_US ||
        (s_rt->audio && mp_audio_stream_buffered(s_rt->audio) > 0u)) return;
    if (s_rt->audio) mp_audio_stream_close(s_rt->audio);
    s_rt->spk_open = false;
    atomic_store_explicit(&s_rt->spk_level, 0, memory_order_relaxed);
    ESP_LOGW(TAG, "Muse speaker stream closed (total frames=%u)",
             (unsigned)s_rt->spk_frames_total);
}

static void voice_tx_task(void *arg)
{
    (void)arg;
    int16_t chunk[VOICE_CHUNK_SAMPLES];
    /* Pre-roll buffer in PSRAM so first syllables of hands-free speech are preserved */
    int16_t *preroll = heap_caps_calloc(PREROLL_SAMPLES, sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t pre_wr = 0;
    size_t pre_fill = 0;

    bool cap_open = false;
    bool cap_from_client = false;
    bool cap_is_hf = false;
    bool gesture_down_sent = false;
    int64_t postroll_until_us = 0;
    uint32_t cap_samples_sent = 0;
    mg_link_t last_link = MG_LINK_NEVER;

    /* Hands-free smart conversation state */
    muse_hf_phase_t hf = MUSE_HF_IDLE;
    int64_t hf_phase_since_us = 0;
    uint32_t hf_voiced_consec = 0;
    uint32_t hf_speech_ms = 0;
    uint32_t hf_silence_ms = 0;
    bool hf_saw_reply_audio = false;
    int64_t hf_reply_quiet_since_us = 0;
    wifi_session_t wifi = {0};

    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        if (!s_rt || !s_rt->inited) continue;

        const int64_t now_us = esp_timer_get_time();
        mg_link_t cur_link = mg_ble_link();
        if (cur_link != last_link) {
            ESP_LOGW(TAG, "Muse BLE link state: %d -> %d (conn=%d ptt_ready=%d)",
                     (int)last_link, (int)cur_link,
                     mg_ble_connected() ? 1 : 0, mg_ble_ptt_ready() ? 1 : 0);
            last_link = cur_link;
        }

        /* Handle explicit user STOP request (double-tap #2 / AI key #2 / "Stop Muse") */
        if (atomic_exchange_explicit(&s_rt->stop_flush_req, false, memory_order_acq_rel)) {
            if (muse_wifi_voice_is_active()) {
                muse_wifi_voice_stop();
            }
            if (cap_open) {
                if (gesture_down_sent) {
                    (void)mg_voice_gesture(false);
                    gesture_down_sent = false;
                }
                mg_voice_end(false);
                cap_open = false;
                cap_from_client = false;
                cap_is_hf = false;
                postroll_until_us = 0;
                ESP_LOGW(TAG, "Capture cancelled by user stop");
            }
            if (s_rt->spk_open && s_rt->audio) {
                mp_audio_stream_flush(s_rt->audio);
                mp_audio_stream_close(s_rt->audio);
                s_rt->spk_open = false;
            }
            atomic_store_explicit(&s_rt->spk_level, 0, memory_order_relaxed);
            hf = MUSE_HF_IDLE;
            atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
            pre_wr = pre_fill = 0;
        }

        /* Standalone Wi-Fi Realtime Voice path (works even with phone app completely closed) */
        if (muse_wifi_voice_is_active()) {
            wifi_session_step(&wifi, chunk, now_us);
            close_idle_speaker(now_us);
            continue;
        }

        const bool connected = mg_ble_connected();
        const bool client_req = connected && mg_voice_capture_requested();
        const bool ptt_now = atomic_load_explicit(&s_rt->ptt_holding, memory_order_acquire);
        const bool hf_want = atomic_load_explicit(&s_rt->handsfree_want, memory_order_acquire);
        const bool playing = mg_voice_playing() ||
                             (s_rt->spk_open && s_rt->audio && mp_audio_stream_buffered(s_rt->audio) > 0u);

        /* Sync hands-free enable/disable transitions */
        if (!hf_want || !connected) {
            if (hf != MUSE_HF_IDLE) {
                if (cap_open && cap_is_hf) {
                    if (gesture_down_sent) {
                        (void)mg_voice_gesture(false);
                        gesture_down_sent = false;
                    }
                    mg_voice_end(false);
                    cap_open = false;
                    cap_is_hf = false;
                }
                hf = MUSE_HF_IDLE;
                atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
            }
        } else if (hf == MUSE_HF_IDLE && !ptt_now && !cap_open) {
            hf = MUSE_HF_ARMED;
            hf_phase_since_us = now_us;
            hf_voiced_consec = 0;
            pre_wr = pre_fill = 0;
            mic_ring_drop_old(VOICE_CHUNK_SAMPLES * 2u);
            atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
            ESP_LOGW(TAG, "Hands-free armed: listening for speech...");
        }

        /* 1. Start capture: client start_mic OR manual BOOT PTT */
        if (!cap_open) {
            if (client_req) {
                mic_ring_drop_old(VOICE_CHUNK_SAMPLES * 2u);
                if (mg_voice_begin(MG_ROUTE_BLE, true)) {
                    cap_open = true;
                    cap_from_client = true;
                    cap_is_hf = false;
                    gesture_down_sent = false;
                    postroll_until_us = 0;
                    cap_samples_sent = 0;
                    ESP_LOGW(TAG, "Capture started (client start_mic)");
                }
            } else if (ptt_now && connected) {
                mg_route_t r = mg_voice_route(false);
                if (r == MG_ROUTE_BLE || r == MG_ROUTE_HELD) {
                    if (r == MG_ROUTE_HELD) (void)mg_voice_held_begin();
                    if (mg_voice_gesture(true)) gesture_down_sent = true;
                    mic_ring_drop_old(VOICE_CHUNK_SAMPLES * 4u);
                    if (mg_voice_begin(r, false)) {
                        cap_open = true;
                        cap_from_client = false;
                        cap_is_hf = false;
                        postroll_until_us = 0;
                        cap_samples_sent = 0;
                        ESP_LOGW(TAG, "Capture started (manual PTT route=%d)", (int)r);
                    } else {
                        if (gesture_down_sent) {
                            (void)mg_voice_gesture(false);
                            gesture_down_sent = false;
                        }
                        mg_voice_end(false);
                        ESP_LOGW(TAG, "PTT mg_voice_begin failed (link=%d)", (int)cur_link);
                    }
                }
            }
        }

        /* 2. Hands-free ARMED: buffer 400ms pre-roll & trigger capture on speech onset */
        if (hf == MUSE_HF_ARMED && !cap_open && !ptt_now) {
            if (playing) {
                /* Wait for any residual speaker audio to finish before listening */
                mic_ring_drop_old(VOICE_CHUNK_SAMPLES);
                hf_voiced_consec = 0;
                hf_phase_since_us = now_us;
            } else {
                while (mic_ring_avail() >= VOICE_CHUNK_SAMPLES) {
                    size_t got = mic_ring_pop(chunk, VOICE_CHUNK_SAMPLES);
                    if (got == 0) break;
                    if (preroll) {
                        for (size_t i = 0; i < got; ++i) {
                            preroll[pre_wr] = chunk[i];
                            pre_wr = (pre_wr + 1u) % PREROLL_SAMPLES;
                        }
                        pre_fill += got;
                        if (pre_fill > PREROLL_SAMPLES) pre_fill = PREROLL_SAMPLES;
                    }
                    uint32_t rms = calc_rms_raw(chunk, got);
                    if (rms >= HF_VAD_START_RMS) {
                        hf_voiced_consec++;
                    } else {
                        hf_voiced_consec = 0;
                    }
                    if (hf_voiced_consec >= HF_START_CONSEC) {
                        mg_ble_press(MG_PRESS_SRC_PANEL);
                        mg_ble_link_activity();
                        mg_route_t r = mg_voice_route(false);
                        if (r == MG_ROUTE_BLE || r == MG_ROUTE_HELD) {
                            if (r == MG_ROUTE_HELD) (void)mg_voice_held_begin();
                            if (mg_voice_gesture(true)) gesture_down_sent = true;
                            if (mg_voice_begin(r, false)) {
                                cap_open = true;
                                cap_from_client = false;
                                cap_is_hf = true;
                                postroll_until_us = 0;
                                cap_samples_sent = 0;
                                hf = MUSE_HF_CAPTURING;
                                hf_phase_since_us = now_us;
                                hf_speech_ms = 0;
                                hf_silence_ms = 0;
                                atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
                                ESP_LOGW(TAG, "Hands-free speech onset (rms=%u) -> streaming (preroll=%u)",
                                         (unsigned)rms, (unsigned)pre_fill);
                                /* Flush 400 ms pre-roll oldest-first so start of sentence is intact */
                                if (preroll && pre_fill > 0) {
                                    size_t start_idx = (pre_wr + PREROLL_SAMPLES - pre_fill) % PREROLL_SAMPLES;
                                    size_t rem = pre_fill;
                                    while (rem > 0) {
                                        size_t n = rem < VOICE_CHUNK_SAMPLES ? rem : VOICE_CHUNK_SAMPLES;
                                        for (size_t i = 0; i < n; ++i) {
                                            chunk[i] = preroll[(start_idx + i) % PREROLL_SAMPLES];
                                        }
                                        start_idx = (start_idx + n) % PREROLL_SAMPLES;
                                        rem -= n;
                                        cap_samples_sent += (uint32_t)n;
                                        if (!mg_voice_audio(chunk, n)) break;
                                    }
                                    pre_wr = pre_fill = 0;
                                }
                                break;
                            } else {
                                if (gesture_down_sent) {
                                    (void)mg_voice_gesture(false);
                                    gesture_down_sent = false;
                                }
                                mg_voice_end(false);
                                ESP_LOGW(TAG, "Hands-free mg_voice_begin failed (link=%d)", (int)cur_link);
                            }
                        }
                    }
                }
                if (hf == MUSE_HF_ARMED && (now_us - hf_phase_since_us) >= HF_ARM_TIMEOUT_US) {
                    ESP_LOGW(TAG, "Hands-free idle timeout (10s without speech) -> IDLE");
                    atomic_store_explicit(&s_rt->handsfree_want, false, memory_order_release);
                    hf = MUSE_HF_IDLE;
                    atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
                }
            }
        }

        /* 3. Pump 20 ms chunks into mg_voice_audio() while capture is open */
        if (cap_open) {
            if (!cap_from_client && !cap_is_hf && !ptt_now && postroll_until_us == 0) {
                if (gesture_down_sent) {
                    (void)mg_voice_gesture(false);
                    gesture_down_sent = false;
                }
                postroll_until_us = now_us + (int64_t)PTT_POSTROLL_MS * 1000LL;
            }

            bool stop_now = !connected;
            if (!cap_from_client && !cap_is_hf && postroll_until_us != 0 && now_us >= postroll_until_us) {
                stop_now = true;
            }

            while (!stop_now && mic_ring_avail() >= VOICE_CHUNK_SAMPLES) {
                size_t got = mic_ring_pop(chunk, VOICE_CHUNK_SAMPLES);
                if (got == 0) break;
                cap_samples_sent += (uint32_t)got;
                if (!mg_voice_audio(chunk, got)) {
                    stop_now = true;
                    break;
                }
                if (cap_is_hf) {
                    uint32_t rms = calc_rms_raw(chunk, got);
                    hf_speech_ms += 20u;
                    if (rms >= HF_VAD_CONT_RMS) {
                        hf_silence_ms = 0;
                    } else {
                        hf_silence_ms += 20u;
                    }
                    if ((hf_speech_ms >= HF_MIN_SPEECH_MS && hf_silence_ms >= HF_END_SILENCE_MS) ||
                        hf_speech_ms >= HF_MAX_SPEECH_MS) {
                        stop_now = true;
                        break;
                    }
                }
            }

            if (stop_now) {
                if (gesture_down_sent) {
                    (void)mg_voice_gesture(false);
                    gesture_down_sent = false;
                }
                mg_voice_end(true);
                ESP_LOGW(TAG, "Capture ended (%s, %u samples = %.2fs)",
                         cap_from_client ? "client" : (cap_is_hf ? "hands-free" : "PTT"),
                         (unsigned)cap_samples_sent,
                         (double)cap_samples_sent / 16000.0);
                bool was_hf = cap_is_hf;
                cap_open = false;
                cap_from_client = false;
                cap_is_hf = false;
                postroll_until_us = 0;
                if (was_hf && atomic_load_explicit(&s_rt->handsfree_want, memory_order_acquire)) {
                    hf = MUSE_HF_WAITING_REPLY;
                    hf_phase_since_us = now_us;
                    hf_saw_reply_audio = false;
                    hf_reply_quiet_since_us = 0;
                    atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
                }
            }
        } else if (hf == MUSE_HF_WAITING_REPLY) {
            /* Drain mic while Muse thinks & speaks so echo is ignored */
            mic_ring_drop_old(VOICE_CHUNK_SAMPLES * 2u);
            if (playing) {
                hf_saw_reply_audio = true;
                hf_reply_quiet_since_us = 0;
            } else {
                uint8_t ast = 0;
                portENTER_CRITICAL(&s_lock);
                ast = s_rt->assistant_state;
                portEXIT_CRITICAL(&s_lock);
                bool done_signal = hf_saw_reply_audio ||
                                   (ast == 4 /* done */) || (ast == 5 /* error */) ||
                                   (now_us - hf_phase_since_us >= HF_REPLY_WAIT_US);
                if (done_signal) {
                    if (hf_reply_quiet_since_us == 0) {
                        hf_reply_quiet_since_us = now_us;
                    } else if (now_us - hf_reply_quiet_since_us >= HF_REPLY_TAIL_US) {
                        /* Reply finished: automatically re-arm for follow-up question */
                        hf = MUSE_HF_ARMED;
                        hf_phase_since_us = now_us;
                        hf_voiced_consec = 0;
                        pre_wr = pre_fill = 0;
                        mic_ring_drop_old(VOICE_CHUNK_SAMPLES);
                        atomic_store_explicit(&s_rt->hf_phase, (uint8_t)hf, memory_order_release);
                        ESP_LOGW(TAG, "Muse reply finished -> re-armed for follow-up");
                    }
                }
            }
        } else if (hf == MUSE_HF_IDLE) {
            mic_ring_drop_old(VOICE_CHUNK_SAMPLES * 4u);
        }

        /* 4. Close idle speaker stream after 450 ms quiet tail */
        if (!mg_voice_playing()) {
            atomic_store_explicit(&s_rt->spk_level, 0, memory_order_relaxed);
            close_idle_speaker(now_us);
        }
    }
}

void muse_ble_companion_init(void)
{
    if (s_rt && s_rt->inited) return;
    if (!s_rt) {
        s_rt = heap_caps_calloc(1, sizeof(*s_rt), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rt) return;
        s_rt->speaker_on = true;
        s_rt->speaker_vol = 85;
    }
    if (!s_rt->mic_ring) {
        s_rt->mic_ring = heap_caps_calloc(MIC_RING_CAP, sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    esp_log_level_set("mg.ble", ESP_LOG_INFO);
    esp_log_level_set("mg.voice", ESP_LOG_INFO);
    esp_log_level_set("mg.play", ESP_LOG_INFO);

    static const mg_ble_platform_t k_plat = {
        .model = cb_model,
        .boot_healthy = cb_boot_healthy,
        .battery_pct = cb_battery_pct,
        .proof_key = cb_proof_key,
        .set_up = cb_set_up,
        .proof_clear = cb_proof_clear,
        .session_credentials = cb_session_credentials,
        .session_store_tokens = cb_session_store_tokens,
        .setup_active = cb_setup_active,
        .adv_fast = cb_adv_fast,
        .attention = cb_attention,
        .speaker_write = cb_speaker_write,
        .speaker_volume = cb_speaker_volume,
        .set_speaker_volume = cb_set_speaker_volume,
        .assistant_state = cb_assistant_state,
        .live_call = cb_live_call,
        .subtitle_caps = cb_subtitle_caps,
        .subtitle_ready = cb_subtitle_ready,
        .subtitle = cb_subtitle,
        .refresh_advertising = cb_refresh_advertising,
    };
    mg_ble_init(&k_plat);
    s_rt->inited = true;

    if (!s_rt->voice_task && s_rt->mic_ring) {
        if (xTaskCreatePinnedToCoreWithCaps(
                voice_tx_task, "muse_voice_tx", VOICE_TX_STACK, NULL, 6,
                &s_rt->voice_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            s_rt->voice_task = NULL;
            ESP_LOGW(TAG, "Failed to create muse_voice_tx task");
        }
    }
    ESP_LOGW(TAG, "muse_gadget_ble companion initialized (set_up=%d)",
             muse_link_setup_is_set_up() ? 1 : 0);
}

void muse_ble_bridge_feed_mic(const int16_t *mono_pcm, size_t sample_count)
{
    if (!s_rt || !s_rt->inited || !s_rt->mic_ring || !mono_pcm || sample_count == 0) return;

    uint32_t wr = atomic_load_explicit(&s_rt->mic_wr, memory_order_relaxed);
    for (size_t i = 0; i < sample_count; ++i) {
        s_rt->mic_ring[(wr + (uint32_t)i) & MIC_RING_MASK] = mono_pcm[i];
    }
    atomic_store_explicit(&s_rt->mic_wr, wr + (uint32_t)sample_count, memory_order_release);

    if (s_rt->voice_task &&
        (atomic_load_explicit(&s_rt->ptt_holding, memory_order_relaxed) ||
         atomic_load_explicit(&s_rt->handsfree_want, memory_order_relaxed) ||
         muse_wifi_voice_is_active() ||
         mg_voice_capture_requested() || mg_voice_capturing())) {
        xTaskNotifyGive(s_rt->voice_task);
    }
}

void muse_ble_bridge_attach_audio(struct mosaico_audio *audio)
{
    if (!s_rt) {
        s_rt = heap_caps_calloc(1, sizeof(*s_rt), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rt) return;
        s_rt->speaker_on = true;
        s_rt->speaker_vol = 85;
    }
    s_rt->audio = audio;
}

void muse_ble_bridge_live_call(bool start)
{
    if (!s_rt || !s_rt->inited) return;
    if (start) {
        if (mg_ble_connected() && mg_ble_ptt_ready()) {
            mg_ble_press(MG_PRESS_SRC_PANEL);
            mg_ble_link_activity();
            atomic_store_explicit(&s_rt->stop_flush_req, false, memory_order_release);
            atomic_store_explicit(&s_rt->handsfree_want, true, memory_order_release);
            ESP_LOGW(TAG, "Muse hands-free listening STARTED over BLE (link=%d)", (int)mg_ble_link());
        } else if (muse_wifi_voice_is_ready()) {
            atomic_store_explicit(&s_rt->stop_flush_req, false, memory_order_release);
            atomic_store_explicit(&s_rt->handsfree_want, true, memory_order_release);
            set_phase(MUSE_HF_CONNECTING);
            if (muse_wifi_voice_start()) {
                ESP_LOGW(TAG, "Muse hands-free listening STARTED standalone over Wi-Fi (no phone app needed)");
            } else {
                set_phase(MUSE_HF_IDLE);
                atomic_store_explicit(&s_rt->handsfree_want, false, memory_order_release);
            }
        } else {
            ESP_LOGW(TAG, "Hands-free start: neither BLE nor standalone Wi-Fi ready -> fast advertising");
            mp_transfer_ble_muse_refresh_adv(true);
            return;
        }
    } else {
        atomic_store_explicit(&s_rt->handsfree_want, false, memory_order_release);
        atomic_store_explicit(&s_rt->stop_flush_req, true, memory_order_release);
        muse_wifi_voice_stop();
        if (s_rt->live_call_active) {
            mg_ble_live_call(false);
        }
        ESP_LOGW(TAG, "Muse hands-free listening STOPPED");
    }
    if (s_rt->voice_task) xTaskNotifyGive(s_rt->voice_task);
}

static bool wifi_note_begin(char *jpeg_base64, size_t len, bool ptt)
{
    atomic_store_explicit(&s_rt->stop_flush_req, false, memory_order_release);
    atomic_store_explicit(&s_rt->handsfree_want, false, memory_order_release);
    atomic_store_explicit(&s_rt->note_ptt, ptt, memory_order_release);
    set_phase(MUSE_HF_CONNECTING);
    bool ok = muse_wifi_voice_note_begin(jpeg_base64, len);
    if (!ok) set_phase(MUSE_HF_IDLE);
    if (s_rt->voice_task) xTaskNotifyGive(s_rt->voice_task);
    return ok;
}

bool muse_ble_bridge_photo_note(char *jpeg_base64, size_t len)
{
    if (!s_rt || !s_rt->inited) {
        free(jpeg_base64);
        return false;
    }
    return wifi_note_begin(jpeg_base64, len, false);
}

void muse_ble_bridge_ptt_begin(void)
{
    if (!s_rt || !s_rt->inited) return;
    if (!mg_ble_ptt_ready() && muse_wifi_voice_is_ready()) {
        atomic_store_explicit(&s_rt->ptt_holding, true, memory_order_release);
        if (!wifi_note_begin(NULL, 0, true)) {
            atomic_store_explicit(&s_rt->ptt_holding, false, memory_order_release);
        }
        return;
    }
    if (!mg_ble_connected()) {
        ESP_LOGW(TAG, "PTT press while BLE disconnected -> fast advertising");
        mp_transfer_ble_muse_refresh_adv(true);
        return;
    }
    mg_ble_press(MG_PRESS_SRC_KEY);
    mg_ble_link_activity();
    atomic_store_explicit(&s_rt->ptt_holding, true, memory_order_release);
    if (s_rt->voice_task) xTaskNotifyGive(s_rt->voice_task);
}

void muse_ble_bridge_ptt_end(void)
{
    if (!s_rt || !s_rt->inited) return;
    atomic_store_explicit(&s_rt->ptt_holding, false, memory_order_release);
    if (s_rt->voice_task) xTaskNotifyGive(s_rt->voice_task);
}

void muse_ble_bridge_set_speaker_on(bool on)
{
    if (!s_rt) return;
    portENTER_CRITICAL(&s_lock);
    s_rt->speaker_on = on;
    portEXIT_CRITICAL(&s_lock);
}

void muse_ble_bridge_get_state(muse_ble_bridge_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->supported = true;
    if (!s_rt || !s_rt->inited) return;
    bool ble_conn = mg_ble_connected();
    bool wifi_ready = muse_wifi_voice_is_ready();
    bool wifi_active = muse_wifi_voice_is_active();
    out->connected = ble_conn || wifi_ready;
    out->ptt_ready = mg_ble_ptt_ready() || wifi_ready;
    out->asleep = wifi_ready && !mg_ble_ptt_ready() && muse_wifi_voice_wake_refused() &&
                  muse_wifi_voice_link() != MUSE_WIFI_LINK_REACHABLE;
    out->link_state = ble_conn ? (uint8_t)mg_ble_link() : (wifi_ready ? 4u : (uint8_t)mg_ble_link());
    out->hf_phase = atomic_load_explicit(&s_rt->hf_phase, memory_order_acquire);
    out->audio_playing = mg_voice_playing() ||
                         (s_rt->spk_open && s_rt->audio && mp_audio_stream_buffered(s_rt->audio) > 0u);
    out->capturing = mg_voice_capturing();
    out->wifi_active = wifi_active;
    out->notice = atomic_load_explicit(&s_rt->notice, memory_order_acquire);
    out->notice_seq = atomic_load_explicit(&s_rt->notice_seq, memory_order_acquire);
    out->spk_level = atomic_load_explicit(&s_rt->spk_level, memory_order_relaxed);
    portENTER_CRITICAL(&s_lock);
    out->assistant_state = s_rt->assistant_state;
    out->live_call_state = s_rt->live_call_state;
    out->live_call_active = s_rt->live_call_active ||
                            wifi_active ||
                            atomic_load_explicit(&s_rt->handsfree_want, memory_order_acquire);
    if (out->audio_playing || esp_timer_get_time() - s_rt->subtitle_us < CAPTION_STAY_US) {
        snprintf(out->subtitle, sizeof(out->subtitle), "%s", s_rt->subtitle);
    }
    portEXIT_CRITICAL(&s_lock);
}

#else /* Host simulator / builds without CONFIG_MUSE_GADGET_BLE_AUDIO */

void muse_ble_companion_init(void) {}
void muse_ble_bridge_attach_audio(struct mosaico_audio *audio) { (void)audio; }
void muse_ble_bridge_feed_mic(const int16_t *mono_pcm, size_t sample_count)
{
    (void)mono_pcm;
    (void)sample_count;
}
void muse_ble_bridge_live_call(bool start) { (void)start; }
bool muse_ble_bridge_photo_note(char *jpeg_base64, size_t len)
{
    (void)len;
    free(jpeg_base64);
    return false;
}
void muse_ble_bridge_ptt_begin(void) {}
void muse_ble_bridge_ptt_end(void) {}
void muse_ble_bridge_set_speaker_on(bool on) { (void)on; }
void muse_ble_bridge_get_state(muse_ble_bridge_state_t *out)
{
    memset(out, 0, sizeof(*out));
}
#endif
