// SPDX-License-Identifier: Apache-2.0
#include "muse_cloud.h"
#include "muse_token_portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "muse_link_setup.h"
#include "muse_vm_api.h"
#include "nvs.h"

static const char *TAG = "muse_cloud";

#define MUSE_FETCH_VMS_URL  "https://api.muse.ai/fetch_vms"
#define MUSE_NVS_NS         "muse_ai"
#define MUSE_NVS_KEY_TOKEN  "sdk_token"
#define MUSE_RESP_MAX       (32u * 1024u)
#define MUSE_TOKEN_CAP      2048u
#define MUSE_TASK_STACK     8192u

/* Runtime state allocated in PSRAM so static internal DRAM stays ~0 B. */
typedef struct {
    muse_cloud_status_t st;
    bool wifi_online;
    bool sync_requested;
    bool stop_requested;
    char sdk_token[MUSE_TOKEN_CAP];
    char vm_auth_token[192];
    TaskHandle_t task;
} muse_cloud_rt_t;

static muse_cloud_rt_t *s_rt = NULL;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    char *buf;
    size_t len;
} http_resp_t;

static esp_err_t on_http_evt(esp_http_client_event_t *evt)
{
    http_resp_t *r = (http_resp_t *)evt->user_data;
    if (!r || !r->buf || evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    if (evt->data_len <= 0 || r->len + (size_t)evt->data_len >= MUSE_RESP_MAX) return ESP_OK;
    memcpy(r->buf + r->len, evt->data, (size_t)evt->data_len);
    r->len += (size_t)evt->data_len;
    r->buf[r->len] = '\0';
    return ESP_OK;
}

static void load_token_from_nvs(char *out, size_t cap)
{
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(MUSE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = cap;
        if (nvs_get_str(h, MUSE_NVS_KEY_TOKEN, out, &len) != ESP_OK) {
            out[0] = '\0';
        }
        nvs_close(h);
    }
#ifdef MUSE_BUILD_SDK_TOKEN
    if (out[0] == '\0' && MUSE_BUILD_SDK_TOKEN[0] != '\0') {
        strlcpy(out, MUSE_BUILD_SDK_TOKEN, cap);
    }
#endif
}

static void id_from_url(const char *url, char *out, size_t cap)
{
    out[0] = '\0';
    const char *p = url ? strstr(url, "://") : NULL;
    const char *dot = p ? strchr(p + 3, '.') : NULL;
    if (dot && (size_t)(dot - (p + 3)) < cap) {
        size_t n = (size_t)(dot - (p + 3));
        memcpy(out, p + 3, n);
        out[n] = '\0';
    }
}

static void perform_fetch_vms(void)
{
    char *token = heap_caps_malloc(MUSE_TOKEN_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!token) {
        portENTER_CRITICAL(&s_lock);
        s_rt->st.state = MUSE_CLOUD_NET_ERR;
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    token[0] = '\0';
    /* Prefer paired device access_token from Home Link Setup NVS ("muse_setup") */
    if (!muse_link_setup_get_session_creds(NULL, 0, token, MUSE_TOKEN_CAP, NULL, 0, NULL, NULL) ||
        !token[0]) {
        portENTER_CRITICAL(&s_lock);
        strlcpy(token, s_rt->sdk_token, MUSE_TOKEN_CAP);
        portEXIT_CRITICAL(&s_lock);
    }

    portENTER_CRITICAL(&s_lock);
    s_rt->st.state = MUSE_CLOUD_CONNECTING;
    s_rt->st.token_present = (token[0] != '\0');
    portEXIT_CRITICAL(&s_lock);

    if (token[0] == '\0') {
        free(token);
        portENTER_CRITICAL(&s_lock);
        s_rt->st.state = MUSE_CLOUD_NO_TOKEN;
        s_rt->st.http_status = 0;
        portEXIT_CRITICAL(&s_lock);
        return;
    }

    char *resp_buf = heap_caps_malloc(MUSE_RESP_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *auth_hdr = heap_caps_malloc(MUSE_TOKEN_CAP + 16u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp_buf || !auth_hdr) {
        free(token);
        free(resp_buf);
        free(auth_hdr);
        portENTER_CRITICAL(&s_lock);
        s_rt->st.state = MUSE_CLOUD_NET_ERR;
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    resp_buf[0] = '\0';
    snprintf(auth_hdr, MUSE_TOKEN_CAP + 16u, "Bearer %s", token);
    free(token);

    http_resp_t r = { .buf = resp_buf, .len = 0 };
    esp_http_client_config_t cfg = {
        .url = MUSE_FETCH_VMS_URL,
        .timeout_ms = 12000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .event_handler = on_http_evt,
        .user_data = &r,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };

    int status = 0;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c) {
        esp_http_client_set_header(c, "Authorization", auth_hdr);
        esp_http_client_set_header(c, "X-API-Version", "1.0.0");
        esp_err_t err = esp_http_client_perform(c);
        status = esp_http_client_get_status_code(c);
        if (err != ESP_OK && status != 401 && status != 403) {
            status = 0;
        }
        esp_http_client_cleanup(c);
    }
    free(auth_hdr);

    muse_cloud_state_t next_state = MUSE_CLOUD_NET_ERR;
    char vm_id[48] = {0};
    char vm_name[48] = {0};
    char vm_url[96] = {0};
    char vm_tok[192] = {0};

    if (status == 401 || status == 403) {
        next_state = MUSE_CLOUD_AUTH_ERR;
        ESP_LOGW(TAG, "fetch_vms rejected token (HTTP %d)", status);
    } else if (status == 200 && r.len > 0) {
        cJSON *root = cJSON_ParseWithLength(r.buf, r.len);
        cJSON *list = root ? cJSON_GetObjectItem(root, "vm_list") : NULL;
        const cJSON *entry = NULL;
        cJSON_ArrayForEach(entry, list) {
            const cJSON *tok = cJSON_GetObjectItem(entry, "vm_auth_token");
            if (!cJSON_IsString(tok) || !tok->valuestring || !tok->valuestring[0]) continue;
            const cJSON *u = cJSON_GetObjectItem(entry, "vm_ws_url");
            if (!cJSON_IsString(u)) u = cJSON_GetObjectItem(entry, "vm_url");
            const cJSON *id = cJSON_GetObjectItem(entry, "vm_id");
            const cJSON *nm = cJSON_GetObjectItem(entry, "vm_name");
            if (cJSON_IsString(u) && u->valuestring) strlcpy(vm_url, u->valuestring, sizeof(vm_url));
            if (cJSON_IsString(id) && id->valuestring) strlcpy(vm_id, id->valuestring, sizeof(vm_id));
            if (!vm_id[0] && vm_url[0]) id_from_url(vm_url, vm_id, sizeof(vm_id));
            if (cJSON_IsString(nm) && nm->valuestring) strlcpy(vm_name, nm->valuestring, sizeof(vm_name));
            if (!vm_name[0]) strlcpy(vm_name, vm_id[0] ? vm_id : "Muse VM", sizeof(vm_name));
            strlcpy(vm_tok, tok->valuestring, sizeof(vm_tok));
            next_state = MUSE_CLOUD_READY;
            break;
        }
        cJSON_Delete(root);
        if (next_state == MUSE_CLOUD_READY) {
            ESP_LOGW(TAG, "Connected to Muse Cloud VM: %s (%s) url=%s", vm_name, vm_id, vm_url);
        } else {
            ESP_LOGW(TAG, "fetch_vms 200 OK but no active VM found");
        }
    } else {
        ESP_LOGW(TAG, "fetch_vms failed (HTTP %d)", status);
    }

    free(resp_buf);
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    portENTER_CRITICAL(&s_lock);
    s_rt->st.state = next_state;
    s_rt->st.http_status = status;
    s_rt->st.last_sync_ms = now_ms;
    if (next_state == MUSE_CLOUD_READY) {
        strlcpy(s_rt->st.vm_id, vm_id, sizeof(s_rt->st.vm_id));
        strlcpy(s_rt->st.vm_name, vm_name, sizeof(s_rt->st.vm_name));
        strlcpy(s_rt->st.vm_url, vm_url, sizeof(s_rt->st.vm_url));
        strlcpy(s_rt->vm_auth_token, vm_tok, sizeof(s_rt->vm_auth_token));
    }
    portEXIT_CRITICAL(&s_lock);
}

static void muse_cloud_task(void *arg)
{
    (void)arg;
    uint32_t backoff_ms = 3000u;
    uint32_t next_auto_ms = 0u;

    while (s_rt && !s_rt->stop_requested) {
        bool online = false;
        bool want = false;
        bool has_tok = false;
        muse_cloud_state_t st = MUSE_CLOUD_OFFLINE;

        portENTER_CRITICAL(&s_lock);
        online = s_rt->wifi_online;
        want = s_rt->sync_requested;
        has_tok = (s_rt->sdk_token[0] != '\0');
        st = s_rt->st.state;
        if (want) s_rt->sync_requested = false;
        portEXIT_CRITICAL(&s_lock);

        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        if (!online) {
            portENTER_CRITICAL(&s_lock);
            s_rt->st.state = has_tok ? MUSE_CLOUD_OFFLINE : MUSE_CLOUD_NO_TOKEN;
            portEXIT_CRITICAL(&s_lock);
            backoff_ms = 3000u;
            next_auto_ms = 0u;
        } else if (!has_tok) {
            portENTER_CRITICAL(&s_lock);
            s_rt->st.state = MUSE_CLOUD_NO_TOKEN;
            portEXIT_CRITICAL(&s_lock);
        } else if (want || (st != MUSE_CLOUD_READY && st != MUSE_CLOUD_AUTH_ERR &&
                            (next_auto_ms == 0u || (int32_t)(now_ms - next_auto_ms) >= 0))) {
            perform_fetch_vms();
            portENTER_CRITICAL(&s_lock);
            st = s_rt->st.state;
            portEXIT_CRITICAL(&s_lock);
            if (st == MUSE_CLOUD_READY) {
                backoff_ms = 3000u;
                next_auto_ms = now_ms + 300000u; /* refresh every 5 min */
            } else {
                next_auto_ms = now_ms + backoff_ms;
                if (backoff_ms < 60000u) backoff_ms *= 2u;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(400));
    }

    if (s_rt) s_rt->task = NULL;
    vTaskDeleteWithCaps(NULL);
}

void muse_cloud_init(void)
{
    /* Disabled background TLS polling in BLE-companion mode to preserve internal SRAM
     * for NimBLE + Wi-Fi + AMOLED DMA; manual sync remains available on demand. */
    if (s_rt) return;
    s_rt = heap_caps_calloc(1, sizeof(*s_rt), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_rt) return;
    load_token_from_nvs(s_rt->sdk_token, sizeof(s_rt->sdk_token));
    s_rt->st.token_present = (s_rt->sdk_token[0] != '\0');
    s_rt->st.state = s_rt->st.token_present ? MUSE_CLOUD_OFFLINE : MUSE_CLOUD_NO_TOKEN;
}

void muse_cloud_deinit(void)
{
    if (!s_rt) return;
    s_rt->stop_requested = true;
}

void muse_cloud_set_wifi_online(bool online)
{
    if (!s_rt) return;
    portENTER_CRITICAL(&s_lock);
    bool rising = (!s_rt->wifi_online && online);
    s_rt->wifi_online = online;
    if (rising) s_rt->sync_requested = true;
    portEXIT_CRITICAL(&s_lock);
}

void muse_cloud_request_sync(void)
{
    if (!s_rt) return;
    portENTER_CRITICAL(&s_lock);
    s_rt->sync_requested = true;
    bool need_task = (s_rt->task == NULL);
    portEXIT_CRITICAL(&s_lock);
    if (need_task) {
        xTaskCreateWithCaps(muse_cloud_task, "muse_cloud", MUSE_TASK_STACK, NULL, 3,
                            &s_rt->task, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
}

bool muse_cloud_set_token(const char *token)
{
    if (!s_rt || !muse_sdk_token_valid(token)) return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(MUSE_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, MUSE_NVS_KEY_TOKEN, token);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDK token not stored: %s", esp_err_to_name(err));
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_rt->sdk_token, token, sizeof(s_rt->sdk_token));
    s_rt->st.token_present = true;
    portEXIT_CRITICAL(&s_lock);
    vm_api_set_sdk_token(token);
    return true;
}

const char *muse_cloud_sdk_token(void)
{
    return s_rt && s_rt->sdk_token[0] ? s_rt->sdk_token : NULL;
}

void muse_cloud_get_status(muse_cloud_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_rt) {
        out->state = MUSE_CLOUD_NO_TOKEN;
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_rt->st;
    portEXIT_CRITICAL(&s_lock);
}

#else /* Host offline simulator / unit tests */

static muse_cloud_status_t s_host_st;

void muse_cloud_init(void)
{
    memset(&s_host_st, 0, sizeof(s_host_st));
    s_host_st.state = MUSE_CLOUD_NO_TOKEN;
}

void muse_cloud_deinit(void) {}

void muse_cloud_set_wifi_online(bool online)
{
    if (!s_host_st.token_present) {
        s_host_st.state = MUSE_CLOUD_NO_TOKEN;
    } else {
        s_host_st.state = online ? MUSE_CLOUD_READY : MUSE_CLOUD_OFFLINE;
    }
}

void muse_cloud_request_sync(void)
{
    if (s_host_st.token_present) {
        s_host_st.state = MUSE_CLOUD_READY;
        s_host_st.http_status = 200;
        snprintf(s_host_st.vm_name, sizeof(s_host_st.vm_name), "Muse Cloud");
    }
}

bool muse_cloud_set_token(const char *token)
{
    if (!muse_sdk_token_valid(token)) return false;
    s_host_st.token_present = true;
    s_host_st.state = MUSE_CLOUD_READY;
    return true;
}

void muse_cloud_get_status(muse_cloud_status_t *out)
{
    *out = s_host_st;
}
#endif
