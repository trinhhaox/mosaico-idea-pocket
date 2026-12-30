// SPDX-License-Identifier: Apache-2.0
#include "muse_wifi_voice.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_account_api.h"
#include "muse_chat.h"
#include "muse_link.h"
#include "muse_link_setup.h"
#include "muse_presence.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_vm_api.h"
#include "muse_voice_call.h"
#include "muse_wifi.h"

static const char *TAG = "muse_wifi_voice";

#define CRED_TOKEN_CAP        2048u
#define WAKE_INTERVAL_US      (30LL * 1000000LL)       /* between wakes the API accepted */
#define WAKE_REFUSED_US       (10LL * 60 * 1000000LL)  /* after the API refused one */
#define WAKE_RESUME_US        (60LL * 1000000LL)       /* an accepted wake may still be resuming */
#define WAKE_ATTEMPTS         3
#define CONNECT_BUDGET_US     (35LL * 1000000LL)       /* one connect, VM resume included */
#define CONNECT_NET_BUDGET_US (8LL * 1000000LL)        /* one connect while the network fails */

/* What the session is being used for. A call and a voice note never overlap. */
enum { MODE_NONE = 0, MODE_CALL, MODE_NOTE };

static _Atomic bool s_inited = false;
static _Atomic bool s_wifi_online = false;
static _Atomic uint8_t s_mode = MODE_NONE;
static _Atomic uint32_t s_session_id = 0;
static _Atomic bool s_wake_refused = false;
static _Atomic bool s_speaker_on = true;
static char s_node_id[48] = "gadget-mosaico";

/* ---------- Device token and VM wake (requests are the Muse SDK's own vm_api.c) ---------- */

typedef struct {
    char node_id[48];
    char access[CRED_TOKEN_CAP];
    char refresh[CRED_TOKEN_CAP];
} creds_t;

static creds_t *load_creds(void)
{
    creds_t *c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!c) return NULL;
    if (!muse_link_setup_get_session_creds(c->node_id, sizeof(c->node_id),
                                           c->access, sizeof(c->access),
                                           c->refresh, sizeof(c->refresh),
                                           NULL, NULL) || !c->access[0]) {
        free(c);
        return NULL;
    }
    return c;
}

/* The service replaces both tokens at once, so the new pair is stored before anything uses it. */
static bool rotate_tokens(creds_t *c)
{
    if (!c->refresh[0] || !c->node_id[0]) return false;
    vm_device_tokens_t fresh = {0};
    /* No access token: it was just refused, and presenting it again can mint a dead one. */
    int rc = vm_api_refresh_device_token(NULL, c->refresh, c->node_id, &fresh, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Device token refresh failed (rc=%d)", rc);
        return false;
    }
    bool fits = strlen(fresh.access_token) < sizeof(c->access) &&
                strlen(fresh.refresh_token) < sizeof(c->refresh);
    bool stored = fits && muse_link_setup_store_tokens(fresh.access_token, fresh.refresh_token);
    if (fits) {
        strlcpy(c->access, fresh.access_token, sizeof(c->access));
        strlcpy(c->refresh, fresh.refresh_token, sizeof(c->refresh));
    }
    vm_device_tokens_free(&fresh);
    ESP_LOGW(TAG, "Device token refreshed (stored=%d)", stored ? 1 : 0);
    return fits;
}

/* Asks the API to start a suspended VM. True while an accepted wake may still be resuming it.
 * Session task only. */
static bool wake_vm(const char *vm_id)
{
    static int64_t s_due_us, s_accepted_us;
    static bool s_rotated;   /* one refresh per boot for a refused wake */
    int64_t now = esp_timer_get_time();
    if (now < s_due_us) return s_accepted_us && now - s_accepted_us < WAKE_RESUME_US;

    creds_t *c = load_creds();
    if (!c) return false;
    long retry_after_s = -1;
    int rc = VM_API_ERR_FAILED;
    for (int i = 0; i < WAKE_ATTEMPTS && rc == VM_API_ERR_FAILED; ++i) {
        if (i) vTaskDelay(pdMS_TO_TICKS(1000));
        rc = vm_api_wake_vm(c->access, vm_id, &retry_after_s);
        if (rc == VM_API_ERR_AUTH && !s_rotated) {
            s_rotated = true;
            ESP_LOGW(TAG, "VM wake refused; refreshing the device token");
            if (rotate_tokens(c)) rc = vm_api_wake_vm(c->access, vm_id, &retry_after_s);
        }
    }
    free(c);

    now = esp_timer_get_time();
    bool refused = rc == VM_API_ERR_AUTH || rc == VM_API_ERR_NOT_FOUND;
    atomic_store_explicit(&s_wake_refused, refused, memory_order_release);
    if (rc == 0) {
        s_accepted_us = now;
        s_due_us = now + WAKE_INTERVAL_US;
    } else if (refused) {
        s_due_us = now + WAKE_REFUSED_US;
    } else if (rc == VM_API_ERR_LIMITED) {
        int64_t wait_us = (int64_t)retry_after_s * 1000000LL;
        s_due_us = now + (wait_us > WAKE_INTERVAL_US ? wait_us : WAKE_INTERVAL_US);
    }
    ESP_LOGW(TAG, "VM wake: rc=%d (free_int=%u)", rc,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return rc == 0;
}

/* Called by the chat session after a failed connect (see components/muse_wifi_voice).
 * True to connect again. A sleeping VM has no route at the edge: 502, 503 or 504. */
bool muse_pocket_connect_retry(const char *vm_id, int http_status, int64_t started_us)
{
    int64_t elapsed = esp_timer_get_time() - started_us;
    if (!atomic_load_explicit(&s_wifi_online, memory_order_acquire)) return false;
    if (http_status == 0) {
        if (elapsed > CONNECT_NET_BUDGET_US) return false;
        vTaskDelay(pdMS_TO_TICKS(1000));
        return true;
    }
    if (http_status != 502 && http_status != 503 && http_status != 504) return false;
    if (elapsed > CONNECT_BUDGET_US || !wake_vm(vm_id)) return false;
    vTaskDelay(pdMS_TO_TICKS(2000));
    return true;
}

/* ---------- Meta Muse Voice-PE glue hooks required by muse_chat_session.cpp ---------- */

bool muse_link_vm_linked(void)
{
    return muse_link_setup_is_set_up();
}

bool muse_link_vm_credentials(const char *want_vm, char *vm_id, size_t id_cap,
                              char *vm_name, size_t name_cap,
                              char **vm_token, char *host, size_t host_cap,
                              muse_device_auth_t *auth)
{
    if (auth) *auth = (muse_device_auth_t){ .mode = MUSE_DEVICE_AUTH_KEYLESS };
    if (host && host_cap > 0) strlcpy(host, "hatch.metaaivm.com", host_cap);
    if (vm_id && id_cap > 0) vm_id[0] = '\0';
    if (vm_name && name_cap > 0) vm_name[0] = '\0';
    if (vm_token) *vm_token = NULL;

    creds_t *c = load_creds();
    if (!c) {
        ESP_LOGW(TAG, "No standalone Wi-Fi credentials in NVS (set_up=%d)",
                 muse_link_setup_is_set_up() ? 1 : 0);
        return false;
    }
    if (c->node_id[0]) strlcpy(s_node_id, c->node_id, sizeof(s_node_id));

    muse_account_vm_t vm = {0};
    int rc = muse_account_api_find_vm(c->access, want_vm ? want_vm : "", &vm);
    if (rc == MUSE_ACCOUNT_API_AUTH && rotate_tokens(c)) {
        rc = muse_account_api_find_vm(c->access, want_vm ? want_vm : "", &vm);
    }
    free(c);

    if (rc != 0 || !vm.vm_id[0] || !vm.vm_token) {
        free(vm.vm_token);
        ESP_LOGW(TAG, "muse_account_api_find_vm failed rc=%d", rc);
        return false;
    }
    if (vm_id && id_cap > 0) strlcpy(vm_id, vm.vm_id, id_cap);
    if (vm_name && name_cap > 0) strlcpy(vm_name, vm.vm_name, name_cap);
    if (vm_token) *vm_token = vm.vm_token;
    else free(vm.vm_token);
    ESP_LOGW(TAG, "Standalone Wi-Fi VM credentials ready");
    return true;
}

bool muse_wifi_connected(void)
{
    return atomic_load_explicit(&s_wifi_online, memory_order_acquire);
}

void muse_settings_server_host(char out[MUSE_HOST_MAX + 1])
{
    if (out) out[0] = '\0'; /* Use Muse SDK default production Noise host */
}

void muse_settings_chat_session(char *out, size_t n)
{
    if (out && n > 0) out[0] = '\0';
}

bool muse_settings_set_chat_session(const char *id)
{
    (void)id;
    return false;
}

bool muse_settings_replace_chat_session(const char *was, const char *id)
{
    (void)was;
    (void)id;
    return false;
}

void muse_settings_vm_id(char out[MUSE_VM_MAX + 1])
{
    if (out) out[0] = '\0';
}

void muse_settings_device_token(char out[MUSE_TOKEN_MAX + 1])
{
    if (out) out[0] = '\0';
}

size_t muse_settings_device_token_len(void)
{
    return 0;
}

bool muse_settings_speaker_on(void)
{
    return atomic_load_explicit(&s_speaker_on, memory_order_relaxed);
}

void muse_state_page(const char *text, int *cols, int *lines)
{
    /* The Talk page's two caption lines: 392 px of 18 px type. */
    bool cjk = false;
    for (const unsigned char *p = (const unsigned char *)text; p && *p && !cjk; ++p) {
        cjk = *p >= 0xe3 && *p <= 0xed;
    }
    if (cols) *cols = cjk ? 21 : 40;
    if (lines) *lines = 2;
}

void muse_state_set_presence(muse_presence_t presence, const char *text)
{
    (void)presence;
    (void)text;
}

const char *muse_voice_call_device_id(void)
{
    return s_node_id;
}

const char *muse_chat_node_id(void)
{
    return s_node_id;
}

/* ---------- Public API for Muse AI app ---------- */

#define CALL_PAGE_BYTES 80   /* fits the two caption lines in any language */

void muse_wifi_voice_init(void)
{
    if (atomic_exchange_explicit(&s_inited, true, memory_order_acq_rel)) return;
    char node_id[48] = {0};
    if (muse_link_setup_get_session_creds(node_id, sizeof(node_id),
                                          NULL, 0, NULL, 0, NULL, NULL) && node_id[0]) {
        strlcpy(s_node_id, node_id, sizeof(s_node_id));
    }
#ifdef MUSE_BUILD_SDK_TOKEN
    vm_api_set_sdk_token(MUSE_BUILD_SDK_TOKEN);
#endif
    muse_voice_call_set_page(CALL_PAGE_BYTES);
    muse_presence_init();
    muse_chat_start();
    ESP_LOGW(TAG, "Standalone Wi-Fi voice session started (node=%s, linked=%d)",
             s_node_id, muse_link_setup_is_set_up() ? 1 : 0);
}

void muse_wifi_voice_set_wifi_online(bool online)
{
    bool prev = atomic_exchange_explicit(&s_wifi_online, online, memory_order_acq_rel);
    if (online && !prev && atomic_load_explicit(&s_inited, memory_order_acquire)) {
        muse_chat_config_changed();
    }
}

void muse_wifi_voice_notify_creds_changed(void)
{
    char node_id[48] = {0};
    if (muse_link_setup_get_session_creds(node_id, sizeof(node_id),
                                          NULL, 0, NULL, 0, NULL, NULL) && node_id[0]) {
        strlcpy(s_node_id, node_id, sizeof(s_node_id));
    }
    if (atomic_load_explicit(&s_inited, memory_order_acquire)) {
        muse_chat_config_changed();
        ESP_LOGW(TAG, "Standalone Wi-Fi session refreshed after pairing (linked=%d)",
                 muse_link_setup_is_set_up() ? 1 : 0);
    }
}

bool muse_wifi_voice_is_linked(void)
{
    return muse_link_setup_is_set_up();
}

bool muse_wifi_voice_is_ready(void)
{
    if (!atomic_load_explicit(&s_inited, memory_order_acquire)) return false;
    return muse_link_setup_is_set_up() &&
           atomic_load_explicit(&s_wifi_online, memory_order_acquire) &&
           muse_voice_call_ready();
}

muse_wifi_link_t muse_wifi_voice_link(void)
{
    if (!atomic_load_explicit(&s_inited, memory_order_acquire)) return MUSE_WIFI_LINK_IDLE;
    muse_chat_status_t st = {0};
    muse_chat_status(&st);
    switch (st.state) {
    case MUSE_CHAT_TESTING:     return MUSE_WIFI_LINK_CONNECTING;
    case MUSE_CHAT_REACHABLE:   return MUSE_WIFI_LINK_REACHABLE;
    case MUSE_CHAT_UNREACHABLE: return MUSE_WIFI_LINK_UNREACHABLE;
    default:                    return MUSE_WIFI_LINK_IDLE;
    }
}

bool muse_wifi_voice_wake_refused(void)
{
    return atomic_load_explicit(&s_wake_refused, memory_order_acquire);
}

/* The voice note's own progress. Reset on begin; then the voice task's alone. */
#define NOTE_SETTLE_US 300000LL   /* for the session to notice a connection that has gone */
static _Atomic bool s_note_ready = false;
static _Atomic int64_t s_note_began_us = 0;
static _Atomic bool s_note_done = false;

static void session_begin(uint8_t mode)
{
    atomic_fetch_add_explicit(&s_session_id, 1, memory_order_acq_rel);
    atomic_store_explicit(&s_mode, mode, memory_order_release);
}

bool muse_wifi_voice_start(void)
{
    if (!muse_wifi_voice_is_ready()) return false;
    muse_wifi_voice_stop();
    muse_voice_call_start();
    session_begin(MODE_CALL);
    ESP_LOGW(TAG, "Realtime voice call started");
    return true;
}

bool muse_wifi_voice_note_begin(char *jpeg_base64, size_t len)
{
    if (!muse_wifi_voice_is_ready()) {
        free(jpeg_base64);
        return false;
    }
    muse_wifi_voice_stop();
    atomic_store_explicit(&s_note_ready, false, memory_order_release);
    atomic_store_explicit(&s_note_done, false, memory_order_release);
    atomic_store(&s_note_began_us, esp_timer_get_time());
    muse_chat_turn_begin();
    if (jpeg_base64 && !muse_chat_attach_jpeg(jpeg_base64, len, muse_chat_note_id())) {
        muse_chat_turn_cancel();
        ESP_LOGW(TAG, "Photo not accepted (%u bytes)", (unsigned)len);
        return false;
    }
    session_begin(MODE_NOTE);
    ESP_LOGW(TAG, "Voice note started (photo=%u base64 bytes)", (unsigned)len);
    return true;
}

void muse_wifi_voice_note_end(void)
{
    if (muse_wifi_voice_is_note()) muse_chat_turn_end();
}

void muse_wifi_voice_stop(void)
{
    uint8_t was = atomic_exchange_explicit(&s_mode, MODE_NONE, memory_order_acq_rel);
    if (was == MODE_CALL) muse_voice_call_end();
    else if (was == MODE_NOTE) muse_chat_turn_cancel();
    if (was != MODE_NONE) ESP_LOGW(TAG, "Wi-Fi voice stopped");
}

bool muse_wifi_voice_is_active(void)
{
    return atomic_load_explicit(&s_mode, memory_order_acquire) != MODE_NONE;
}

bool muse_wifi_voice_is_note(void)
{
    return atomic_load_explicit(&s_mode, memory_order_acquire) == MODE_NOTE;
}

uint32_t muse_wifi_voice_session_id(void)
{
    return atomic_load_explicit(&s_session_id, memory_order_acquire);
}

void muse_wifi_voice_feed_mic(const int16_t *pcm, size_t frames)
{
    if (!pcm || frames == 0) return;
    uint8_t mode = atomic_load_explicit(&s_mode, memory_order_acquire);
    if (mode == MODE_CALL) (void)muse_voice_call_audio(pcm, frames);
    else if (mode == MODE_NOTE) muse_chat_turn_audio(pcm, frames);
}

size_t muse_wifi_voice_read_speaker(int16_t *pcm, size_t frames, bool *flushed)
{
    if (flushed) *flushed = false;
    if (!pcm || frames == 0) return 0;
    uint8_t mode = atomic_load_explicit(&s_mode, memory_order_acquire);
    if (mode == MODE_CALL) return muse_voice_call_read_paced(pcm, frames, flushed);
    if (mode == MODE_NOTE) return muse_chat_turn_read(pcm, frames, 0);
    return 0;
}

static muse_wifi_ev_t poll_note(char *text, size_t cap)
{
    if (!atomic_load(&s_note_ready) &&
        esp_timer_get_time() - atomic_load(&s_note_began_us) >= NOTE_SETTLE_US &&
        muse_wifi_voice_link() == MUSE_WIFI_LINK_REACHABLE) {
        atomic_store(&s_note_ready, true);
        return MUSE_WIFI_EV_READY;
    }
    switch (muse_chat_turn_event(text, cap)) {
    case MUSE_CHAT_EV_HEARD: return MUSE_WIFI_EV_HEARD;
    case MUSE_CHAT_EV_REPLY: return MUSE_WIFI_EV_REPLY;
    case MUSE_CHAT_EV_SENT:  return MUSE_WIFI_EV_SENT;
    case MUSE_CHAT_EV_DONE:
        atomic_store(&s_note_done, true);   /* its last audio is still to be read */
        return MUSE_WIFI_EV_NONE;
    case MUSE_CHAT_EV_ERROR:
        atomic_store_explicit(&s_mode, MODE_NONE, memory_order_release);
        return MUSE_WIFI_EV_ENDED;
    default:
        return MUSE_WIFI_EV_NONE;
    }
}

bool muse_wifi_voice_note_finish(void)
{
    if (!muse_wifi_voice_is_note() || !atomic_load(&s_note_done)) return false;
    atomic_store_explicit(&s_mode, MODE_NONE, memory_order_release);
    return true;
}

bool muse_wifi_voice_note_caption(size_t played, char *out, size_t cap)
{
    return muse_wifi_voice_is_note() && muse_chat_turn_caption(played, out, cap);
}

muse_wifi_ev_t muse_wifi_voice_poll_event(char *text, size_t cap)
{
    if (!atomic_load_explicit(&s_inited, memory_order_acquire)) return MUSE_WIFI_EV_NONE;
    if (muse_wifi_voice_is_note()) return poll_note(text, cap);
    switch (muse_voice_call_event(text, cap)) {
    case MUSE_VOICE_CALL_EV_READY:       return MUSE_WIFI_EV_READY;
    case MUSE_VOICE_CALL_EV_HEARD:       return MUSE_WIFI_EV_HEARD;
    case MUSE_VOICE_CALL_EV_REPLY:       return MUSE_WIFI_EV_REPLY;
    case MUSE_VOICE_CALL_EV_REPLY_START: return MUSE_WIFI_EV_REPLY_START;
    case MUSE_VOICE_CALL_EV_ENDED:
        atomic_store_explicit(&s_mode, MODE_NONE, memory_order_release);
        return MUSE_WIFI_EV_ENDED;
    default:
        return MUSE_WIFI_EV_NONE;
    }
}

#else /* Host simulator */

void muse_wifi_voice_init(void) {}
void muse_wifi_voice_set_wifi_online(bool online) { (void)online; }
void muse_wifi_voice_notify_creds_changed(void) {}
bool muse_wifi_voice_is_linked(void) { return false; }
bool muse_wifi_voice_is_ready(void) { return false; }
muse_wifi_link_t muse_wifi_voice_link(void) { return MUSE_WIFI_LINK_IDLE; }
bool muse_wifi_voice_wake_refused(void) { return false; }
bool muse_wifi_voice_note_caption(size_t played, char *out, size_t cap)
{
    (void)played; (void)out; (void)cap;
    return false;
}
bool muse_wifi_voice_note_begin(char *jpeg_base64, size_t len) { (void)len; free(jpeg_base64); return false; }
void muse_wifi_voice_note_end(void) {}
bool muse_wifi_voice_note_finish(void) { return false; }
bool muse_wifi_voice_is_note(void) { return false; }
uint32_t muse_wifi_voice_session_id(void) { return 0; }
bool muse_wifi_voice_start(void) { return false; }
void muse_wifi_voice_stop(void) {}
bool muse_wifi_voice_is_active(void) { return false; }
void muse_wifi_voice_feed_mic(const int16_t *pcm, size_t frames) { (void)pcm; (void)frames; }
size_t muse_wifi_voice_read_speaker(int16_t *pcm, size_t frames, bool *flushed)
{
    (void)pcm; (void)frames;
    if (flushed) *flushed = false;
    return 0;
}
muse_wifi_ev_t muse_wifi_voice_poll_event(char *text, size_t cap)
{
    if (text && cap > 0) text[0] = '\0';
    return MUSE_WIFI_EV_NONE;
}
#endif
