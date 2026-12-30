// SPDX-License-Identifier: Apache-2.0
#include "muse_token_portal.h"
#include "mp_transfer_http.h"

#include <ctype.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
extern const char k_token_html_gz[] asm("_binary_muse_token_portal_html_gz_start");
extern const char k_token_html_gz_end[] asm("_binary_muse_token_portal_html_gz_end");
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
#define TOKEN_LOCK()   portENTER_CRITICAL(&s_lock)
#define TOKEN_UNLOCK() portEXIT_CRITICAL(&s_lock)
#else
#define TOKEN_LOCK()   ((void)0)
#define TOKEN_UNLOCK() ((void)0)
#endif

#define PORTAL_TAG   "muse_token"
#define TOKEN_PREFIX "mgst_"

static char s_pending[MUSE_SDK_TOKEN_CAP];

bool muse_sdk_token_valid(const char *token)
{
    const size_t prefix = sizeof(TOKEN_PREFIX) - 1u;
    if (!token || strncmp(token, TOKEN_PREFIX, prefix) != 0) return false;
    size_t len = strnlen(token, MUSE_SDK_TOKEN_CAP);
    if (len <= prefix || len >= MUSE_SDK_TOKEN_CAP) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)token[i];
        if (!isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

static bool submit(const char *token)
{
    if (!muse_sdk_token_valid(token)) return false;
    size_t len = strlen(token);
    TOKEN_LOCK();
    memcpy(s_pending, token, len + 1u);
    TOKEN_UNLOCK();
    return true;
}

bool muse_token_portal_take(char *out, size_t cap)
{
    if (!out || cap < MUSE_SDK_TOKEN_CAP) return false;
    TOKEN_LOCK();
    memcpy(out, s_pending, sizeof(s_pending));
    memset(s_pending, 0, sizeof(s_pending));
    TOKEN_UNLOCK();
    return out[0] != '\0';
}

#ifdef ESP_PLATFORM
static esp_err_t h_root(httpd_req_t *req)
{
    return mp_transfer_http_send_gzip_html(req, k_token_html_gz,
                                           (size_t)(k_token_html_gz_end - k_token_html_gz));
}

static esp_err_t h_post_token(httpd_req_t *req)
{
    if (!mp_transfer_http_check_auth(req)) return ESP_FAIL;
    char body[MUSE_SDK_TOKEN_CAP];
    size_t len = 0u;
    bool ok = mp_transfer_http_read_body(req, body, sizeof(body) - 1u, &len);
    body[ok ? len : 0u] = '\0';
    ok = ok && submit(body);
    memset(body, 0, sizeof(body));
    if (!ok) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid token");
    return httpd_resp_sendstr(req, "ok");
}

static bool register_routes(void *handle, void *user_ctx)
{
    (void)user_ctx;
    static const httpd_uri_t uris[] = {
        { .uri = "/",          .method = HTTP_GET,  .handler = h_root },
        { .uri = "/api/token", .method = HTTP_POST, .handler = h_post_token },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        if (httpd_register_uri_handler((httpd_handle_t)handle, &uris[i]) != ESP_OK) return false;
    }
    return true;
}
#else
static bool register_routes(void *handle, void *user_ctx)
{
    (void)handle;
    (void)user_ctx;
    return true;
}

bool muse_token_portal_sim_submit(const char *body) { return submit(body); }
#endif

bool muse_token_portal_start(void)
{
    const mp_portal_app_t app = {
        .tag = PORTAL_TAG,
        .max_routes = 2u,
        .register_routes = register_routes,
    };
    return mp_transfer_http_start_custom(false, &app);
}

void muse_token_portal_stop(void)
{
    mp_transfer_http_stop_tag(PORTAL_TAG);
    TOKEN_LOCK();
    memset(s_pending, 0, sizeof(s_pending));
    TOKEN_UNLOCK();
}
