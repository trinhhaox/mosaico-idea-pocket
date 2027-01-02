// SPDX-License-Identifier: Apache-2.0
#include "muse_wake_hi.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#if defined(ESP_PLATFORM) && defined(CONFIG_SR_MN_EN_MULTINET7_QUANT) && CONFIG_SR_MN_EN_MULTINET7_QUANT
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_timer.h"
#include "flite_g2p.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "model_path.h"

static const char *TAG = "muse_wake";

/* MultiNet7 needs 50-70 ms for each 32 ms chunk here, so the ring must hold a whole phrase while
 * the detector catches up. */
#define WAKE_RING_CAP       65536u /* 4.1 s at 16 kHz mono (128 KiB in PSRAM) */
#define WAKE_RING_MASK      (WAKE_RING_CAP - 1u)
#define WAKE_TASK_STACK     24576u /* 24 KiB PSRAM stack for MultiNet7 EN + flite_g2p */
#define WAKE_COOLDOWN_US    2200000LL
#define WAKE_BOOT_DELAY_MS  12000u /* Wait until Iris, Wi-Fi, mDNS, BLE, and UI finish booting */
#define WAKE_MIN_INT_BEFORE 16384u /* Do not start MultiNet7 if internal SRAM is already tight */
#define WAKE_MIN_INT_AFTER  8192u  /* Abort MultiNet7 if it leaves <8 KiB internal SRAM */
#define WAKE_MIN_PSRAM_BEFORE         3000000u /* ~2.86 MiB free PSRAM required before mn->create() */
#define WAKE_MIN_PSRAM_BLOCK          393216u  /* 384 KiB largest contiguous PSRAM block required */
#define WAKE_PSRAM_FULL_WEIGHTS_MIN   6291456u /* 6 MiB free PSRAM after create() for full PSRAM mode */
#define WAKE_PSRAM_FLASH_FALLBACK_MAX 1048576u /* <1 MiB free PSRAM after create() -> flash mode */
#define WAKE_VAD_RMS_TH     150    /* Skip MultiNet7 inference in silence to save CPU */
#define WAKE_VAD_NOISE_MULT 2.5f   /* Speech stands this far above the room's noise floor */
#define WAKE_TASK_PRIORITY  6      /* Below mp_audio (7): a phrase must be detected close to real time */
#define WAKE_HOLD_SAMPLES   16000u /* Feed MultiNet7 1 s of audio past the last voiced frame */
#define WAKE_PREROLL        5120u  /* 320 ms kept from before the first voiced frame */
#define WAKE_BACKLOG_MAX    56000u /* 3.5 s: beyond this, drop the old audio in one piece */
#define WAKE_BACKLOG_KEEP   24000u /* 1.5 s: the newest audio, enough for one phrase */

/* MultiNet7 reports from WAKE_REPORT_PROB up, so near misses reach the log; a phrase wakes Muse
 * from its own min_prob. The levels come from Vietnamese voices run through the model on the board:
 * a longer phrase scores lower, yet everyday speech scores it at almost nothing, so its level can
 * be far lower than the one for "Hi Muse", which everyday speech reaches at up to 0.17. */
#define WAKE_REPORT_PROB    0.04f

/* Explicit MultiNet7 EN phonemes: avoid flite_g2p expanding "HI" as "Hawaii" (hcWim).
 * Vietnamese speakers often say "Muse" as "miu", so that ending counts too. */
static const struct {
    int id;
    const char *txt;
    const char *ph;
    float min_prob;
} k_cmds[] = {
    { MUSE_WAKE_CMD_HI_MUSE,   "HI MUSE",    "hi MYoZ",   0.22f },
    { MUSE_WAKE_CMD_HI_MUSE,   "HI MEW",     "hi MYo",    0.22f },
    { MUSE_WAKE_CMD_HEY_MUSE,  "HEY MUSE",   "hd MYoZ",   0.22f },
    { MUSE_WAKE_CMD_HI_MUSE,   "HI MOSAICO", "hi MbSiKb", 0.04f },
    { MUSE_WAKE_CMD_HI_MUSE,   "HI SOFIA",   "hi SbFmc",  0.05f },
    { MUSE_WAKE_CMD_STOP_MUSE, "STOP MUSE",  "STnP MYoZ", 0.42f },
};
#define WAKE_PHRASE_COUNT ((int)(sizeof(k_cmds) / sizeof(k_cmds[0])))

static int16_t *s_ring = NULL;
static _Atomic uint32_t s_wr = 0;
static _Atomic uint32_t s_rd = 0;
static _Atomic bool s_paused = false;
static _Atomic bool s_ready = false;
static _Atomic bool s_inited = false;
static _Atomic uint32_t s_voice_end = 0; /* Ring position up to which audio is worth detecting */
static _Atomic uint32_t s_peak_rms = 0;
static _Atomic uint32_t s_noise_floor = 0; /* For the log; the microphone callback owns the value */
static TaskHandle_t s_task = NULL;
static muse_wake_cb_t s_cb = NULL;
static volatile bool s_wake_psram_only = false;

extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t nmemb, size_t size);
extern void *__real_heap_caps_malloc(size_t size, uint32_t caps);
extern void *__real_heap_caps_calloc(size_t n, size_t size, uint32_t caps);

static inline bool wake_redirect_to_psram(uint32_t caps)
{
    if (!s_wake_psram_only || !s_task) return false;
    if (xPortInIsrContext()) return false;
    if (xTaskGetCurrentTaskHandle() != s_task) return false;
    if (caps & (MALLOC_CAP_DMA | MALLOC_CAP_IRAM_8BIT)) return false;
    return true;
}

void *__wrap_malloc(size_t size)
{
    if (wake_redirect_to_psram(0)) {
        return __real_heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return __real_malloc(size);
}

void *__wrap_calloc(size_t nmemb, size_t size)
{
    if (wake_redirect_to_psram(0)) {
        return __real_heap_caps_calloc(nmemb, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return __real_calloc(nmemb, size);
}

void *__wrap_heap_caps_malloc(size_t size, uint32_t caps)
{
    if (wake_redirect_to_psram(caps)) {
        return __real_heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return __real_heap_caps_malloc(size, caps);
}

void *__wrap_heap_caps_calloc(size_t n, size_t size, uint32_t caps)
{
    if (wake_redirect_to_psram(caps)) {
        return __real_heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return __real_heap_caps_calloc(n, size, caps);
}

static size_t ring_avail(void)
{
    uint32_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&s_rd, memory_order_relaxed);
    return (size_t)(wr - rd);
}

/* Per-utterance figures, touched by the wake task only */
static uint32_t s_dropped = 0;
static uint32_t s_chunks = 0;
static uint32_t s_infer_us = 0;
static uint32_t s_infer_max_us = 0;
static uint32_t s_infer_min_us = UINT32_MAX;

static size_t ring_pop(int16_t *out, size_t count)
{
    uint32_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&s_rd, memory_order_relaxed);
    uint32_t avail = wr - rd;
    size_t take = avail < count ? (size_t)avail : count;
    for (size_t i = 0; i < take; ++i) {
        out[i] = s_ring[(rd + (uint32_t)i) & WAKE_RING_MASK];
    }
    atomic_store_explicit(&s_rd, rd + (uint32_t)take, memory_order_release);
    return take;
}

static void ring_clear(void)
{
    uint32_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
    atomic_store_explicit(&s_rd, wr, memory_order_release);
}

static esp_mn_node_t *make_cmd_node(const esp_mn_iface_t *mn, model_iface_data_t *mdata,
                                    int id, const char *phrase_str, const char *override_ph)
{
    char *ph = NULL;
    const char *use_ph = override_ph;
    if (!use_ph) {
        ph = flite_g2p(phrase_str, 1);
        if (!ph) {
            ESP_LOGW(TAG, "flite_g2p failed for '%s'", phrase_str);
            return NULL;
        }
        use_ph = ph;
    }
    int ok = mn->check_speech_command ? mn->check_speech_command(mdata, (char *)use_ph) : 1;
    if (!ok) {
        ESP_LOGW(TAG, "MultiNet7 rejected '%s' (phonemes='%s')", phrase_str, use_ph);
        free(ph);
        return NULL;
    }
    esp_mn_phrase_t *p = heap_caps_calloc(1, sizeof(*p), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_mn_node_t *n = heap_caps_calloc(1, sizeof(*n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p || !n) {
        free(ph);
        free(p);
        free(n);
        return NULL;
    }
    size_t slen = strlen(phrase_str);
    size_t plen = strlen(use_ph);
    p->string = heap_caps_malloc(slen + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    p->phonemes = heap_caps_malloc(plen + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p->string || !p->phonemes) {
        free(ph);
        free(p->string);
        free(p->phonemes);
        free(p);
        free(n);
        return NULL;
    }
    memcpy(p->string, phrase_str, slen + 1);
    memcpy(p->phonemes, use_ph, plen + 1);
    p->command_id = (int16_t)id;
    p->threshold = 0.0f;
    free(ph);
    n->phrase = p;
    n->next = NULL;
    ESP_LOGW(TAG, "Registered wake cmd %d: '%s' -> '%s'", id, p->string, p->phonemes);
    return n;
}

static void wake_task(void *arg)
{
    (void)arg;
    /* Wait until Iris, Wi-Fi, NimBLE, and display settle before loading MultiNet7 EN */
    vTaskDelay(pdMS_TO_TICKS(WAKE_BOOT_DELAY_MS));

    size_t free_int_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_int_before = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t free_psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t largest_psram_before = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    ESP_LOGW(TAG, "Loading MultiNet7 EN (free_int=%u, largest_int=%u, free_psram=%u, largest_psram=%u)",
             (unsigned)free_int_before,
             (unsigned)largest_int_before,
             (unsigned)free_psram_before,
             (unsigned)largest_psram_before);
    if (free_int_before < WAKE_MIN_INT_BEFORE) {
        ESP_LOGW(TAG, "Skipping MultiNet7 EN: internal SRAM too low (%u < %u)",
                 (unsigned)free_int_before, (unsigned)WAKE_MIN_INT_BEFORE);
        vTaskDeleteWithCaps(NULL);
        return;
    }
    if (free_psram_before < WAKE_MIN_PSRAM_BEFORE || largest_psram_before < WAKE_MIN_PSRAM_BLOCK) {
        ESP_LOGW(TAG, "Skipping MultiNet7 EN: PSRAM too low (free=%u < %u or largest=%u < %u)",
                 (unsigned)free_psram_before, (unsigned)WAKE_MIN_PSRAM_BEFORE,
                 (unsigned)largest_psram_before, (unsigned)WAKE_MIN_PSRAM_BLOCK);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    /* Do not redirect esp_srmodel_init allocations: esp_partition_mmap maps the Flash `model`
     * partition directly with 0 B PSRAM and shares the static_srmodels singleton via refcount. */
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGW(TAG, "esp_srmodel_init(\"model\") failed");
        vTaskDeleteWithCaps(NULL);
        return;
    }
    char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    if (!mn_name) mn_name = "mn7_en";

    const esp_mn_iface_t *mn = esp_mn_handle_from_name(mn_name);
    if (!mn) {
        ESP_LOGW(TAG, "esp_mn_handle_from_name('%s') returned NULL", mn_name);
        esp_srmodel_deinit(models);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    s_wake_psram_only = true;
    model_iface_data_t *mdata = mn->create(mn_name, 6000);
    s_wake_psram_only = false;
    if (!mdata) {
        ESP_LOGW(TAG, "MultiNet7 create('%s') failed", mn_name);
        esp_srmodel_deinit(models);
        vTaskDeleteWithCaps(NULL);
        return;
    }
    size_t free_int_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t free_psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t largest_psram_after = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    ESP_LOGW(TAG, "MultiNet7 created (free_int=%u delta=%d, free_psram=%u delta=%d, largest_psram=%u)",
             (unsigned)free_int_after, (int)free_int_before - (int)free_int_after,
             (unsigned)free_psram_after, (int)free_psram_before - (int)free_psram_after,
             (unsigned)largest_psram_after);
    if (free_int_after < WAKE_MIN_INT_AFTER) {
        ESP_LOGW(TAG, "Releasing MultiNet7 EN: internal SRAM dropped to %u",
                 (unsigned)free_int_after);
        mn->destroy(mdata);
        esp_srmodel_deinit(models);
        vTaskDeleteWithCaps(NULL);
        return;
    }
    if (mn->switch_loader_mode) {
        if (free_psram_after >= WAKE_PSRAM_FULL_WEIGHTS_MIN) {
            ESP_LOGW(TAG, "MultiNet7 loader mode: ESP_MN_LOAD_FROM_PSRAM");
            s_wake_psram_only = true;
            (void)mn->switch_loader_mode(mdata, ESP_MN_LOAD_FROM_PSRAM);
            s_wake_psram_only = false;
        } else if (free_psram_after < WAKE_PSRAM_FLASH_FALLBACK_MAX) {
            ESP_LOGW(TAG, "MultiNet7 loader mode: ESP_MN_LOAD_FROM_FLASH");
            s_wake_psram_only = true;
            (void)mn->switch_loader_mode(mdata, ESP_MN_LOAD_FROM_FLASH);
            s_wake_psram_only = false;
        } else {
            ESP_LOGW(TAG, "MultiNet7 loader mode: keeping default ESP_MN_LOAD_FROM_PSRAM_FLASH");
        }
    }
    if (mn->set_det_threshold) {
        (void)mn->set_det_threshold(mdata, WAKE_REPORT_PROB);
    }

    esp_mn_node_t root = { .phrase = NULL, .next = NULL };
    esp_mn_node_t *tail = &root;
    int added = 0;
    for (int i = 0; i < WAKE_PHRASE_COUNT; ++i) {
        esp_mn_node_t *node = make_cmd_node(mn, mdata, i + 1, k_cmds[i].txt, k_cmds[i].ph);
        if (node) {
            tail->next = node;
            tail = node;
            added++;
        }
    }
    if (added == 0 || !mn->set_speech_commands) {
        ESP_LOGW(TAG, "No wake commands registered");
        mn->destroy(mdata);
        esp_srmodel_deinit(models);
        vTaskDeleteWithCaps(NULL);
        return;
    }
    s_wake_psram_only = true;
    esp_mn_error_t *err = mn->set_speech_commands(mdata, &root);
    s_wake_psram_only = false;
    if (err && err->num > 0) {
        ESP_LOGW(TAG, "set_speech_commands reported %d errors", (int)err->num);
    }

    int chunk = mn->get_samp_chunksize(mdata);
    if (chunk <= 0 || chunk > 2048) chunk = 512;
    int16_t *pcm = heap_caps_malloc((size_t)chunk * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        ESP_LOGW(TAG, "No PSRAM for MultiNet7 chunk buffer");
        mn->destroy(mdata);
        esp_srmodel_deinit(models);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    atomic_store_explicit(&s_ready, true, memory_order_release);
    ESP_LOGW(TAG, "Offline wake words ready: \"Hi Sofia\" / \"Hi Mosaico\" / \"Hi Muse\" (chunk=%d, cmds=%d, free_int=%u, free_psram=%u)",
             chunk, added,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    int64_t cooldown_until_us = 0;
    bool was_paused = false;
    bool was_quiet = true;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(40));

        if (atomic_load_explicit(&s_paused, memory_order_acquire)) {
            if (!was_paused) {
                was_paused = true;
                ring_clear();
                if (mn->clean) mn->clean(mdata);
            }
            continue;
        }
        if (was_paused) {
            was_paused = false;
            ring_clear();
            if (mn->clean) mn->clean(mdata);
        }

        uint32_t wr = atomic_load_explicit(&s_wr, memory_order_acquire);
        uint32_t rd = atomic_load_explicit(&s_rd, memory_order_relaxed);
        if ((wr - rd) > WAKE_BACKLOG_MAX) {
            /* Long talk: restart on the newest audio, never on a phrase with holes in it */
            s_dropped += (wr - rd) - WAKE_BACKLOG_KEEP;
            rd = wr - WAKE_BACKLOG_KEEP;
            atomic_store_explicit(&s_rd, rd, memory_order_release);
            if (mn->clean) mn->clean(mdata);
        }
        if ((int32_t)(atomic_load_explicit(&s_voice_end, memory_order_acquire) - rd) <= 0) {
            /* Keep the pre-roll in the ring while skipping neural inference in silence */
            if ((wr - rd) > WAKE_PREROLL) {
                atomic_store_explicit(&s_rd, wr - WAKE_PREROLL, memory_order_release);
            }
            if (!was_quiet) {
                was_quiet = true;
                ESP_LOGW(TAG, "Heard: chunks=%u infer min=%u avg=%u max=%u us dropped=%u peak_rms=%u floor=%u",
                         (unsigned)s_chunks, (unsigned)(s_chunks ? s_infer_min_us : 0u),
                         (unsigned)(s_chunks ? s_infer_us / s_chunks : 0u),
                         (unsigned)s_infer_max_us, (unsigned)s_dropped,
                         (unsigned)atomic_exchange_explicit(&s_peak_rms, 0, memory_order_acq_rel),
                         (unsigned)atomic_load_explicit(&s_noise_floor, memory_order_relaxed));
                s_chunks = s_infer_us = s_infer_max_us = s_dropped = 0;
                s_infer_min_us = UINT32_MAX;
                if (mn->clean) mn->clean(mdata);
            }
            continue;
        }
        was_quiet = false;

        int processed = 0;
        while (ring_avail() >= (size_t)chunk && processed < 2) {
            if (atomic_load_explicit(&s_paused, memory_order_acquire)) break;
            (void)ring_pop(pcm, (size_t)chunk);
            int64_t infer_start_us = esp_timer_get_time();
            esp_mn_state_t st = mn->detect(mdata, pcm);
            uint32_t infer_us = (uint32_t)(esp_timer_get_time() - infer_start_us);
            s_chunks++;
            s_infer_us += infer_us;
            if (infer_us < s_infer_min_us) s_infer_min_us = infer_us;
            if (infer_us > s_infer_max_us) s_infer_max_us = infer_us;
            processed++;
            if (st == ESP_MN_STATE_DETECTED) {
                esp_mn_results_t *res = mn->get_results(mdata);
                int64_t t_us = esp_timer_get_time();
                if (res && res->num > 0 && t_us >= cooldown_until_us) {
                    /* The command ID is the phrase's place in k_cmds, from 1 */
                    int phrase = res->command_id[0] - 1;
                    float prob = res->prob[0];
                    if (phrase < 0 || phrase >= WAKE_PHRASE_COUNT) continue;
                    if (prob < k_cmds[phrase].min_prob) {
                        ESP_LOGW(TAG, "Wake near miss: '%s' prob=%.2f", k_cmds[phrase].txt, (double)prob);
                        /* A reported phrase is final: without this the detector stays deaf until it times out */
                        if (mn->clean) mn->clean(mdata);
                        continue;
                    }
                    int cid = k_cmds[phrase].id;
                    ESP_LOGW(TAG, "WAKE DETECTED: cmd=%d ('%s') prob=%.2f",
                             cid, k_cmds[phrase].txt, (double)prob);
                    cooldown_until_us = t_us + WAKE_COOLDOWN_US;
                    if (s_cb && (cid == MUSE_WAKE_CMD_HI_MUSE ||
                                 cid == MUSE_WAKE_CMD_HEY_MUSE ||
                                 cid == MUSE_WAKE_CMD_STOP_MUSE)) {
                        s_cb((muse_wake_cmd_t)cid, prob);
                    }
                }
                if (mn->clean) mn->clean(mdata);
                ring_clear();
                break;
            } else if (st == ESP_MN_STATE_TIMEOUT) {
                if (mn->clean) mn->clean(mdata);
            }
            /* Yield after every inference chunk so Iris, UI, BLE, and WDT never starve */
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
}

void muse_wake_hi_init(muse_wake_cb_t cb)
{
    s_cb = cb;
    if (atomic_exchange_explicit(&s_inited, true, memory_order_acq_rel)) return;
    if (!s_ring) {
        s_ring = heap_caps_calloc(WAKE_RING_CAP, sizeof(int16_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_ring) {
        ESP_LOGW(TAG, "Failed to allocate PSRAM wake ring");
        return;
    }
    if (xTaskCreatePinnedToCoreWithCaps(
            wake_task, "muse_hi_wake", WAKE_TASK_STACK, NULL, WAKE_TASK_PRIORITY,
            &s_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_task = NULL;
        ESP_LOGW(TAG, "Failed to create muse_hi_wake task");
    }
}

void muse_wake_hi_feed(const int16_t *mono_pcm, size_t sample_count)
{
    if (!s_ring || !mono_pcm || sample_count == 0) return;
    if (!atomic_load_explicit(&s_ready, memory_order_relaxed)) return;
    if (atomic_load_explicit(&s_paused, memory_order_relaxed)) return;

    int64_t sum_sq = 0;
    size_t step = sample_count > 64 ? (sample_count / 64) : 1;
    size_t cnt = 0;
    for (size_t i = 0; i < sample_count; i += step) {
        int32_t v = mono_pcm[i];
        sum_sq += (int64_t)v * v;
        cnt++;
    }
    uint32_t rms = cnt ? (uint32_t)sqrtf((float)sum_sq / (float)cnt) : 0u;
    /* The floor falls at once and rises about 10% a second, so speech barely moves it */
    static float s_floor = (float)WAKE_VAD_RMS_TH;
    if ((float)rms < s_floor) {
        s_floor += ((float)rms - s_floor) * 0.2f;
    } else {
        s_floor += s_floor * 0.1f * (float)sample_count / 16000.0f;
    }
    if (s_floor < 20.0f) s_floor = 20.0f;
    atomic_store_explicit(&s_noise_floor, (uint32_t)s_floor, memory_order_relaxed);
    bool voiced = rms >= WAKE_VAD_RMS_TH && (float)rms >= s_floor * WAKE_VAD_NOISE_MULT;
    if (rms > atomic_load_explicit(&s_peak_rms, memory_order_relaxed)) {
        atomic_store_explicit(&s_peak_rms, rms, memory_order_relaxed);
    }

    uint32_t wr = atomic_load_explicit(&s_wr, memory_order_relaxed);
    for (size_t i = 0; i < sample_count; ++i) {
        s_ring[(wr + (uint32_t)i) & WAKE_RING_MASK] = mono_pcm[i];
    }
    atomic_store_explicit(&s_wr, wr + (uint32_t)sample_count, memory_order_release);
    if (voiced) {
        atomic_store_explicit(&s_voice_end, wr + (uint32_t)sample_count + WAKE_HOLD_SAMPLES,
                              memory_order_release);
    } else if ((int32_t)(wr - atomic_load_explicit(&s_voice_end, memory_order_relaxed)) >
               (int32_t)WAKE_RING_CAP) {
        /* Follow the writer through long silence, so the signed distance never wraps */
        atomic_store_explicit(&s_voice_end, wr - WAKE_RING_CAP, memory_order_release);
    }
    if (s_task && ring_avail() >= 512u &&
        (int32_t)(atomic_load_explicit(&s_voice_end, memory_order_relaxed) -
                  atomic_load_explicit(&s_rd, memory_order_relaxed)) > 0) {
        xTaskNotifyGive(s_task);
    }
}

void muse_wake_hi_set_paused(bool paused)
{
    atomic_store_explicit(&s_paused, paused, memory_order_release);
}

bool muse_wake_hi_is_ready(void)
{
    return atomic_load_explicit(&s_ready, memory_order_acquire);
}

#else /* Host simulator */

void muse_wake_hi_init(muse_wake_cb_t cb) { (void)cb; }
void muse_wake_hi_feed(const int16_t *mono_pcm, size_t sample_count)
{
    (void)mono_pcm;
    (void)sample_count;
}
void muse_wake_hi_set_paused(bool paused) { (void)paused; }
bool muse_wake_hi_is_ready(void) { return false; }
#endif
