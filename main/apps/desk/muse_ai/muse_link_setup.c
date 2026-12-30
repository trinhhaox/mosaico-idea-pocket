// SPDX-License-Identifier: Apache-2.0
#include "muse_link_setup.h"
#include "muse_wifi_voice.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#if defined(ESP_PLATFORM) && defined(CONFIG_MUSE_GADGET_BLE_AUDIO) && CONFIG_MUSE_GADGET_BLE_AUDIO
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "mg_ble.h"
#include "mg_link_setup.h"
#include "mp_transfer_ble.h"
#include "nvs.h"
#include "os/os_mbuf.h"

static const char *TAG = "muse_setup";

#define MGLS_NVS_NS       "muse_setup"
#define MGLS_NVS_KEY_K    "proof_k"
#define MGLS_NVS_KEY_FLG  "flags"
#define MGLS_NVS_KEY_ACC  "acc_tok"
#define MGLS_NVS_KEY_REF  "ref_tok"

static const ble_uuid128_t k_mgls_svc_uuid = BLE_UUID128_INIT(MGLS_SERVICE_UUID_LE);
static const ble_uuid128_t k_mgls_rx_uuid  = BLE_UUID128_INIT(MGLS_RX_UUID_LE);
static const ble_uuid128_t k_mgls_tx_uuid  = BLE_UUID128_INIT(MGLS_TX_UUID_LE);

static uint16_t s_tx_val_handle = 0;
static uint8_t s_bd_addr[6] = {0};
static mgls_t s_mgls;
static SemaphoreHandle_t s_mu = NULL;
static StaticSemaphore_t s_mu_buf;
static TaskHandle_t s_poll_task = NULL;

static _Atomic bool s_inited = false;
static _Atomic bool s_set_up = false;
static _Atomic bool s_confirm_armed = false;
static _Atomic bool s_session_active = false;
static _Atomic uint32_t s_shown_seq = 0;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool s_tx_subscribed = false;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000LL);
}

static bool load_nvs_proof_key(uint8_t out_k[32])
{
    nvs_handle_t h;
    if (nvs_open(MGLS_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t flags = 0;
    size_t klen = 32;
    bool ok = (nvs_get_u8(h, MGLS_NVS_KEY_FLG, &flags) == ESP_OK) &&
              ((flags & MGLS_CRED_SETUP_COMPLETE) != 0) &&
              (nvs_get_blob(h, MGLS_NVS_KEY_K, out_k, &klen) == ESP_OK) &&
              (klen == 32);
    nvs_close(h);
    return ok;
}

static void *cb_borrow(void *ctx, size_t need)
{
    (void)ctx;
    return heap_caps_calloc(1, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void cb_release(void *ctx, void *ws)
{
    (void)ctx;
    free(ws);
}

static int cb_notify(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || !s_tx_subscribed) {
        return -1;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (!om) return MGLS_AGAIN;
    int rc = ble_gatts_notify_custom(s_conn_handle, s_tx_val_handle, om);
    if (rc == 0) return MGLS_OK;
    if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) return MGLS_AGAIN;
    return -1;
}

static void cb_disconnect(void *ctx)
{
    (void)ctx;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static int cb_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

static int cb_commit(void *ctx, const mgls_credentials_t *cred)
{
    (void)ctx;
    if (!cred || !cred->k) return -1;
    nvs_handle_t h;
    if (nvs_open(MGLS_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return -1;
    esp_err_t err = nvs_set_blob(h, MGLS_NVS_KEY_K, cred->k, 32);
    if (err == ESP_OK) err = nvs_set_u8(h, MGLS_NVS_KEY_FLG, cred->flags | MGLS_CRED_SETUP_COMPLETE);
    if (err == ESP_OK && cred->access_token && cred->access_len > 0) {
        char *tmp = heap_caps_malloc(cred->access_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (tmp) {
            memcpy(tmp, cred->access_token, cred->access_len);
            tmp[cred->access_len] = '\0';
            (void)nvs_set_str(h, MGLS_NVS_KEY_ACC, tmp);
            free(tmp);
        }
    }
    if (err == ESP_OK && cred->refresh_token && cred->refresh_len > 0) {
        char *tmp = heap_caps_malloc(cred->refresh_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (tmp) {
            memcpy(tmp, cred->refresh_token, cred->refresh_len);
            tmp[cred->refresh_len] = '\0';
            (void)nvs_set_str(h, MGLS_NVS_KEY_REF, tmp);
            free(tmp);
        }
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "commit NVS failed: %s", esp_err_to_name(err));
        return -1;
    }
    atomic_store_explicit(&s_set_up, true, memory_order_release);
    ESP_LOGW(TAG, "Muse pairing credentials committed to NVS!");
    muse_wifi_voice_notify_creds_changed();
    return 0;
}

static int cb_erase(void *ctx)
{
    (void)ctx;
    nvs_handle_t h;
    if (nvs_open(MGLS_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_erase_all(h);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    atomic_store_explicit(&s_set_up, false, memory_order_release);
    ESP_LOGW(TAG, "Muse pairing credentials erased");
    muse_wifi_voice_notify_creds_changed();
    return 0;
}

static const char *cb_sdk_token(void *ctx, size_t *len)
{
    (void)ctx;
#ifdef MUSE_BUILD_SDK_TOKEN
    if (MUSE_BUILD_SDK_TOKEN[0] != '\0') {
        if (len) *len = strlen(MUSE_BUILD_SDK_TOKEN);
        return MUSE_BUILD_SDK_TOKEN;
    }
#endif
    if (len) *len = 0;
    return NULL;
}

static bool cb_set_up(void *ctx)
{
    (void)ctx;
    return atomic_load_explicit(&s_set_up, memory_order_acquire);
}

static bool cb_may_prompt(void *ctx, uint32_t since_ms)
{
    (void)ctx;
    return since_ms == MGLS_NO_PROMPT || since_ms >= MGLS_RESETUP_PROMPT_MS;
}

static void cb_log(void *ctx, const char *fmt, long a, long b)
{
    (void)ctx;
    if (!fmt) return;
    char line[128];
    snprintf(line, sizeof(line), fmt, a, b);
    ESP_LOGW(TAG, "%s", line);
}

static void cb_event(void *ctx, enum mgls_event ev)
{
    (void)ctx;
    ESP_LOGW(TAG, "mgls event=%d", (int)ev);
    switch (ev) {
    case MGLS_EV_SESSION_STARTED:
        atomic_store_explicit(&s_session_active, true, memory_order_release);
        break;
    case MGLS_EV_CONFIRM_ARMED:
        atomic_store_explicit(&s_confirm_armed, true, memory_order_release);
        atomic_store_explicit(&s_shown_seq, mgls_prompt_seq(&s_mgls), memory_order_release);
        break;
    case MGLS_EV_CONFIRMED:
        atomic_store_explicit(&s_confirm_armed, false, memory_order_release);
        atomic_store_explicit(&s_shown_seq, 0, memory_order_release);
        break;
    case MGLS_EV_PROVISIONED:
        atomic_store_explicit(&s_confirm_armed, false, memory_order_release);
        atomic_store_explicit(&s_session_active, false, memory_order_release);
        atomic_store_explicit(&s_shown_seq, 0, memory_order_release);
        mg_ble_setup_changed();
        mp_transfer_ble_muse_refresh_adv(true);
        break;
    case MGLS_EV_UNPAIRED:
        atomic_store_explicit(&s_set_up, false, memory_order_release);
        atomic_store_explicit(&s_confirm_armed, false, memory_order_release);
        atomic_store_explicit(&s_session_active, false, memory_order_release);
        mg_ble_setup_changed();
        mp_transfer_ble_muse_refresh_adv(true);
        break;
    case MGLS_EV_CONFIRM_TIMEOUT:
    case MGLS_EV_SESSION_ENDED:
    case MGLS_EV_STORAGE_FAILED:
        atomic_store_explicit(&s_confirm_armed, false, memory_order_release);
        atomic_store_explicit(&s_session_active, false, memory_order_release);
        atomic_store_explicit(&s_shown_seq, 0, memory_order_release);
        break;
    default:
        break;
    }
}

static int gatt_rx_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0 || len > 512) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t buf[512];
    uint16_t copied = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, len, &copied) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (s_mu && xSemaphoreTakeRecursive(s_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_conn_handle = conn_handle;
        mgls_rx(&s_mgls, buf, copied);
        xSemaphoreGiveRecursive(s_mu);
    }
    return 0;
}

static int gatt_tx_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    char st[32];
    size_t n = 0;
    if (s_mu && xSemaphoreTakeRecursive(s_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        n = mgls_read_status(&s_mgls, st, sizeof(st));
        xSemaphoreGiveRecursive(s_mu);
    }
    if (n == 0) {
        memcpy(st, "ready", 5);
        n = 5;
    }
    return os_mbuf_append(ctxt->om, st, (uint16_t)n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def k_mgls_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &k_mgls_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &k_mgls_rx_uuid.u,
                .access_cb = gatt_rx_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &k_mgls_tx_uuid.u,
                .access_cb = gatt_tx_access,
                .val_handle = &s_tx_val_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 },
        },
    },
    { 0 },
};

static const mgls_config_t k_mgls_cfg = {
    .ctx = NULL,
    .bd_addr = s_bd_addr,
    .firmware_version = "1.3.2",
    .mgcommands = 1,
    .borrow = cb_borrow,
    .release = cb_release,
    .notify = cb_notify,
    .disconnect = cb_disconnect,
    .random = cb_random,
    .commit = cb_commit,
    .erase = cb_erase,
    .sdk_token = cb_sdk_token,
    .event = cb_event,
    .log = cb_log,
    .set_up = cb_set_up,
    .may_prompt = cb_may_prompt,
};

static void mgls_poll_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_mu && xSemaphoreTakeRecursive(s_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (!mgls_idle(&s_mgls)) {
                mgls_poll(&s_mgls, now_ms());
                if (mgls_confirm_armed(&s_mgls)) {
                    atomic_store_explicit(&s_confirm_armed, true, memory_order_release);
                    atomic_store_explicit(&s_shown_seq, mgls_prompt_seq(&s_mgls), memory_order_release);
                }
            }
            xSemaphoreGiveRecursive(s_mu);
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

void muse_link_setup_init(const uint8_t bt_mac[6])
{
    if (atomic_load_explicit(&s_inited, memory_order_acquire)) return;
    if (bt_mac) memcpy(s_bd_addr, bt_mac, 6);
    uint8_t dummy_k[32];
    atomic_store_explicit(&s_set_up, load_nvs_proof_key(dummy_k), memory_order_release);
    memset(dummy_k, 0, sizeof(dummy_k));

    if (!s_mu) s_mu = xSemaphoreCreateRecursiveMutexStatic(&s_mu_buf);
    int rc = mgls_init(&s_mgls, &k_mgls_cfg);
    if (rc != MGLS_OK) {
        ESP_LOGW(TAG, "mgls_init failed rc=%d", rc);
        return;
    }
    if (!s_poll_task) {
        (void)xTaskCreatePinnedToCoreWithCaps(
            mgls_poll_task, "mgls_poll", 8192, NULL, 3, &s_poll_task, 0,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    atomic_store_explicit(&s_inited, true, memory_order_release);
    ESP_LOGW(TAG, "Home Link Setup v5 ready (set_up=%d)",
             atomic_load_explicit(&s_set_up, memory_order_acquire) ? 1 : 0);
}

const struct ble_gatt_svc_def *muse_link_setup_services(void)
{
    return k_mgls_svcs;
}

void muse_link_setup_gap_event(struct ble_gap_event *event)
{
    if (!atomic_load_explicit(&s_inited, memory_order_acquire) || !event) return;
    /* Ignore high-frequency / synchronous events (e.g. BLE_GAP_EVENT_NOTIFY_TX fired
     * synchronously inside ble_gatts_notify_custom while mgls_poll holds s_mu). */
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
    case BLE_GAP_EVENT_DISCONNECT:
    case BLE_GAP_EVENT_MTU:
    case BLE_GAP_EVENT_SUBSCRIBE:
        break;
    default:
        return;
    }
    if (!s_mu || xSemaphoreTakeRecursive(s_mu, pdMS_TO_TICKS(50)) != pdTRUE) return;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_tx_subscribed = false;
            mgls_connected(&s_mgls, now_ms());
            uint16_t mtu = ble_att_mtu(s_conn_handle);
            if (mtu >= 23) mgls_mtu_changed(&s_mgls, mtu);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_tx_subscribed = false;
        mgls_disconnected(&s_mgls);
        atomic_store_explicit(&s_confirm_armed, false, memory_order_release);
        atomic_store_explicit(&s_session_active, false, memory_order_release);
        atomic_store_explicit(&s_shown_seq, 0, memory_order_release);
        break;
    case BLE_GAP_EVENT_MTU:
        mgls_mtu_changed(&s_mgls, event->mtu.value);
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_tx_val_handle) {
            s_tx_subscribed = (event->subscribe.cur_notify != 0);
        }
        break;
    default:
        break;
    }
    xSemaphoreGiveRecursive(s_mu);
}

size_t muse_link_setup_build_adv(uint8_t *out, size_t cap)
{
    return mgls_adv_build(out, cap, muse_link_setup_is_set_up());
}

bool muse_link_setup_is_set_up(void)
{
    return atomic_load_explicit(&s_set_up, memory_order_acquire);
}

bool muse_link_setup_get_proof_key(uint8_t out_k[32])
{
    if (!out_k) return false;
    return load_nvs_proof_key(out_k);
}

bool muse_link_setup_get_session_creds(char *node_id, size_t node_cap,
                                       char *access, size_t acc_cap,
                                       char *refresh, size_t ref_cap,
                                       uint8_t out_k[32], bool *has_k)
{
    if (has_k) *has_k = false;
    if (node_id && node_cap > 0) {
        snprintf(node_id, node_cap, "gadget-%02x%02x%02x",
                 s_bd_addr[3], s_bd_addr[4], s_bd_addr[5]);
    }
    nvs_handle_t h;
    if (nvs_open(MGLS_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t flags = 0;
    bool ok = (nvs_get_u8(h, MGLS_NVS_KEY_FLG, &flags) == ESP_OK) &&
              ((flags & MGLS_CRED_SETUP_COMPLETE) != 0);
    if (ok && access && acc_cap > 0) {
        size_t alen = acc_cap;
        if (nvs_get_str(h, MGLS_NVS_KEY_ACC, access, &alen) != ESP_OK) {
            access[0] = '\0';
            ok = false;
        }
    }
    if (ok && refresh && ref_cap > 0) {
        size_t rlen = ref_cap;
        if (nvs_get_str(h, MGLS_NVS_KEY_REF, refresh, &rlen) != ESP_OK) {
            refresh[0] = '\0';
            ok = false;
        }
    }
    if (ok && out_k) {
        size_t klen = 32;
        if (nvs_get_blob(h, MGLS_NVS_KEY_K, out_k, &klen) == ESP_OK && klen == 32) {
            if (has_k) *has_k = true;
        }
    }
    nvs_close(h);
    return ok;
}

bool muse_link_setup_store_tokens(const char *access, const char *refresh)
{
    if (!access || !access[0] || !refresh || !refresh[0]) return false;
    nvs_handle_t h;
    if (nvs_open(MGLS_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_str(h, MGLS_NVS_KEY_ACC, access);
    if (err == ESP_OK) err = nvs_set_str(h, MGLS_NVS_KEY_REF, refresh);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "Muse session tokens refreshed in NVS");
    }
    return err == ESP_OK;
}

void muse_link_setup_clear_credentials(void)
{
    (void)cb_erase(NULL);
    mg_ble_setup_changed();
    mp_transfer_ble_muse_refresh_adv(true);
}

bool muse_link_setup_confirm_armed(void)
{
    return atomic_load_explicit(&s_confirm_armed, memory_order_acquire);
}

bool muse_link_setup_session_active(void)
{
    return atomic_load_explicit(&s_session_active, memory_order_acquire);
}

bool muse_link_setup_confirm_now(void)
{
    if (!atomic_load_explicit(&s_inited, memory_order_acquire)) return false;
    uint32_t seq = atomic_load_explicit(&s_shown_seq, memory_order_acquire);
    if (seq == 0) return false;
    bool ok = false;
    if (s_mu && xSemaphoreTakeRecursive(s_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        ok = mgls_confirm_gesture(&s_mgls, seq);
        if (!ok) {
            enum mgls_press pr = mgls_press_key(&s_mgls, MGLS_KEY_OTHER, seq);
            ok = (pr == MGLS_PRESS_CONFIRMING);
        }
        xSemaphoreGiveRecursive(s_mu);
    }
    ESP_LOGW(TAG, "User confirmed Muse pairing (ok=%d)", ok ? 1 : 0);
    return ok;
}

void muse_link_setup_dismiss(void)
{
    if (!atomic_load_explicit(&s_inited, memory_order_acquire)) return;
    if (s_mu && xSemaphoreTakeRecursive(s_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        (void)mgls_dismiss(&s_mgls);
        xSemaphoreGiveRecursive(s_mu);
    }
    atomic_store_explicit(&s_confirm_armed, false, memory_order_release);
    atomic_store_explicit(&s_shown_seq, 0, memory_order_release);
}

#else /* Host simulator / offline tests */

void muse_link_setup_init(const uint8_t bt_mac[6]) { (void)bt_mac; }
const struct ble_gatt_svc_def *muse_link_setup_services(void) { return NULL; }
void muse_link_setup_gap_event(struct ble_gap_event *event) { (void)event; }
size_t muse_link_setup_build_adv(uint8_t *out, size_t cap) { (void)out; (void)cap; return 0; }
bool muse_link_setup_is_set_up(void) { return false; }
bool muse_link_setup_get_proof_key(uint8_t out_k[32]) { (void)out_k; return false; }
bool muse_link_setup_get_session_creds(char *node_id, size_t node_cap,
                                       char *access, size_t acc_cap,
                                       char *refresh, size_t ref_cap,
                                       uint8_t out_k[32], bool *has_k)
{
    (void)node_id; (void)node_cap; (void)access; (void)acc_cap;
    (void)refresh; (void)ref_cap; (void)out_k;
    if (has_k) *has_k = false;
    return false;
}
bool muse_link_setup_store_tokens(const char *access, const char *refresh)
{
    (void)access; (void)refresh; return false;
}
void muse_link_setup_clear_credentials(void) {}
bool muse_link_setup_confirm_armed(void) { return false; }
bool muse_link_setup_session_active(void) { return false; }
bool muse_link_setup_confirm_now(void) { return false; }
void muse_link_setup_dismiss(void) {}
#endif
