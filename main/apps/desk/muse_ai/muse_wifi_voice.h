// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_WIFI_EV_NONE = 0,
    MUSE_WIFI_EV_READY,
    MUSE_WIFI_EV_HEARD,
    MUSE_WIFI_EV_REPLY,
    MUSE_WIFI_EV_REPLY_START,
    MUSE_WIFI_EV_SENT,    /* voice note only: Muse has it */
    MUSE_WIFI_EV_ENDED,   /* text: why, empty for a normal end */
} muse_wifi_ev_t;

typedef enum {
    MUSE_WIFI_LINK_IDLE = 0,    /* not connected and not trying */
    MUSE_WIFI_LINK_CONNECTING,  /* includes waiting for a sleeping VM */
    MUSE_WIFI_LINK_REACHABLE,
    MUSE_WIFI_LINK_UNREACHABLE,
} muse_wifi_link_t;

void muse_wifi_voice_init(void);
void muse_wifi_voice_set_wifi_online(bool online);
void muse_wifi_voice_notify_creds_changed(void);

/* True once the gadget has been paired with the Muse app once (creds in NVS). */
bool muse_wifi_voice_is_linked(void);
/* True when linked + Wi-Fi online so a standalone call can start without the phone app. */
bool muse_wifi_voice_is_ready(void);
/* The background Noise session's connection to the Muse VM. */
muse_wifi_link_t muse_wifi_voice_link(void);
/* The API refused to wake the sleeping VM; opening the Muse app wakes it. */
bool muse_wifi_voice_wake_refused(void);

bool muse_wifi_voice_start(void);
void muse_wifi_voice_stop(void);
bool muse_wifi_voice_is_active(void);   /* a call or a voice note */
/* Changes each time a call or a voice note starts. */
uint32_t muse_wifi_voice_session_id(void);

/* One recorded question, with an optional photo (malloc'd base64 JPEG, always taken over).
 * Feed the microphone, then end it; the reply comes back as with a call. */
bool muse_wifi_voice_note_begin(char *jpeg_base64, size_t len);
void muse_wifi_voice_note_end(void);
bool muse_wifi_voice_is_note(void);
/* Call when read_speaker() has nothing left: true once if the reply is complete. */
bool muse_wifi_voice_note_finish(void);

void muse_wifi_voice_feed_mic(const int16_t *pcm, size_t frames);
size_t muse_wifi_voice_read_speaker(int16_t *pcm, size_t frames, bool *flushed);
/* The page of a voice note's reply being said after `played` frames of its speech. */
bool muse_wifi_voice_note_caption(size_t played, char *out, size_t cap);
muse_wifi_ev_t muse_wifi_voice_poll_event(char *text, size_t cap);

#ifdef __cplusplus
}
#endif
