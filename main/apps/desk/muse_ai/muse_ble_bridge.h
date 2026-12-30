// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_HF_IDLE = 0,
    MUSE_HF_ARMED,         /* Listening for user speech (VAD + 400ms pre-roll) */
    MUSE_HF_CAPTURING,     /* Streaming user speech to Muse AI (auto-ends on silence) */
    MUSE_HF_WAITING_REPLY, /* Waiting for Muse AI to think & speak reply */
    MUSE_HF_CONNECTING,    /* Wi-Fi: reaching Muse, which may be waking up. Not listening yet */
} muse_hf_phase_t;

/* Why a Wi-Fi conversation ended when the user didn't end it. */
typedef enum {
    MUSE_NOTICE_NONE = 0,
    MUSE_NOTICE_UNREACHABLE,
    MUSE_NOTICE_WAKE_REFUSED, /* asleep, and only the Muse phone app may wake it */
    MUSE_NOTICE_NOT_HEARD,
    MUSE_NOTICE_FAILED,
} muse_notice_t;

#define MUSE_CAPTION_MAX 256   /* two lines of any language */

typedef struct {
    bool supported;
    bool connected;
    bool ptt_ready;
    bool live_call_active;
    bool audio_playing;
    bool capturing;
    uint8_t link_state;      /* mg_link_t (0=never, 1=connected, 2=session, 3=ready) */
    uint8_t hf_phase;        /* muse_hf_phase_t */
    uint8_t assistant_state; /* mg_assistant_state_t */
    uint8_t live_call_state; /* mg_live_call_state_t */
    uint8_t spk_level;       /* 0..100 live Muse reply audio level */
    bool wifi_active;        /* a Wi-Fi call or voice note is under way */
    bool asleep;             /* Muse's VM sleeps and only the phone app can wake it */
    uint8_t notice;          /* muse_notice_t */
    uint32_t notice_seq;     /* changes with each notice */
    char subtitle[MUSE_CAPTION_MAX];
} muse_ble_bridge_state_t;

struct mosaico_audio;

/* Called by mp_transfer_ble.c right before NimBLE registers GATT services. */
void muse_ble_companion_init(void);

/* Bind Pocket's shared mp_audio_t output ring so Muse speech plays cleanly on ES8311. */
void muse_ble_bridge_attach_audio(struct mosaico_audio *audio);

/* Called from mic_tap_cb (16 kHz mono PCM from ES8311); lock-free push to PSRAM ring. */
void muse_ble_bridge_feed_mic(const int16_t *mono_pcm, size_t sample_count);

/* User actions from desk/muse_ai UI, AI button, double-tap, or "Hi Muse" wake word. */
void muse_ble_bridge_live_call(bool start);
/* Asks Muse about a photo (malloc'd base64 JPEG, always taken over): records the spoken
 * question hands-free, then sends both over Wi-Fi. */
bool muse_ble_bridge_photo_note(char *jpeg_base64, size_t len);
void muse_ble_bridge_ptt_begin(void);
void muse_ble_bridge_ptt_end(void);
void muse_ble_bridge_set_speaker_on(bool on);

/* Snapshot for UI/service tick. */
void muse_ble_bridge_get_state(muse_ble_bridge_state_t *out);

#ifdef __cplusplus
}
#endif
