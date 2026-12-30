// SPDX-License-Identifier: Apache-2.0
/* Registers Pocket with the user's Muse as an online gadget (link.register), on the chat
 * session's own connection. See protocols/DEVICE.md in the Muse Gadget SDK for the fields. */
#include "muse_presence.h"

#ifdef ESP_PLATFORM
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "muse_call_register.h"
#include "muse_chat_priv.h"

#include <stdio.h>
#include <string.h>

static const char GUIDE[] =
    "# Mosaico Pocket\n"
    "A pocket gadget with a 480x480 touch screen, microphone, speaker and a small camera.\n"
    "- Double-tap the Muse face, or tap the AI button, to start or stop talking.\n"
    "- The Camera page takes a photo and sends it to Muse as a chat message.\n"
    "- The user holds the controls: Muse can't take a photo or start a call from here.\n";

static void add_command(cJSON *commands, const char *name, const char *description)
{
    cJSON *command = cJSON_AddObjectToObject(commands, name);
    cJSON_AddStringToObject(command, "description", description);
    cJSON_AddObjectToObject(command, "required");
    cJSON_AddObjectToObject(command, "optional");
}

static char *print_and_delete(cJSON *root)
{
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static char *register_message(const char *host, const char *vm_id, char id[MUSE_CR_ID_MAX])
{
    (void)host;
    (void)vm_id;
    uint8_t r[16];
    esp_fill_random(r, sizeof(r));
    r[6] = (r[6] & 0x0f) | 0x40;
    r[8] = (r[8] & 0x3f) | 0x80;
    snprintf(id, MUSE_CR_ID_MAX,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7],
             r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "req");
    cJSON_AddStringToObject(root, "id", id);
    cJSON_AddStringToObject(root, "method", "link.register");
    cJSON *params = cJSON_AddObjectToObject(root, "params");
    cJSON_AddStringToObject(params, "node_id", muse_chat_node_id());
    cJSON_AddStringToObject(params, "display_name", "Mosaico Pocket");
    cJSON_AddStringToObject(params, "platform", "esp32");
    cJSON_AddStringToObject(params, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(params, "device_family", "gadget");
    cJSON_AddStringToObject(params, "model_id", "esp-mosaico");
    cJSON_AddBoolToObject(params, "is_wakeup_supported", false);
    cJSON *metadata = cJSON_AddObjectToObject(params, "metadata");
    cJSON_AddStringToObject(metadata, "model_name", "ESP-Mosaico Pocket");
    cJSON *commands = cJSON_AddObjectToObject(params, "commands_v2");
    add_command(commands, "device.health",
                "Report this gadget's uptime, Wi-Fi signal (dBm, null if unknown) and free memory");
    add_command(commands, "device.guide",
                "This device's usage guide (Markdown): what it is, its controls and limits.");
    return print_and_delete(root);
}

static void add_health(cJSON *payload)
{
    wifi_ap_record_t ap;
    cJSON_AddNumberToObject(payload, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddNumberToObject(payload, "wifi_rssi_dbm", ap.rssi);
    } else {
        cJSON_AddNullToObject(payload, "wifi_rssi_dbm");
    }
    cJSON_AddNumberToObject(payload, "free_heap_bytes",
                            (double)heap_caps_get_free_size(MALLOC_CAP_8BIT));
}

static char *invoke(const char *json, size_t len)
{
    cJSON *request = cJSON_ParseWithLength(json, len);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(request, "id");
    const cJSON *command = cJSON_GetObjectItemCaseSensitive(request, "command");
    if (!cJSON_IsString(id)) {
        cJSON_Delete(request);
        return NULL;
    }
    const char *name = cJSON_IsString(command) ? command->valuestring : "";
    bool health = strcmp(name, "device.health") == 0;
    bool guide = strcmp(name, "device.guide") == 0;

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "method", "link.result");
    cJSON_AddStringToObject(result, "id", id->valuestring);
    cJSON_AddBoolToObject(result, "ok", health || guide);
    if (health) {
        add_health(cJSON_AddObjectToObject(result, "payload"));
    } else if (guide) {
        cJSON *payload = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddStringToObject(payload, "format", "markdown");
        cJSON_AddStringToObject(payload, "guide", GUIDE);
    } else {
        char error[96];
        snprintf(error, sizeof(error), "unsupported command: %.60s", name);
        cJSON_AddStringToObject(result, "error", error);
    }
    cJSON_Delete(request);
    return print_and_delete(result);
}

/* Pocket has no second session to give the registration back to. */
static bool hand_back(unsigned *seq)
{
    (void)seq;
    return false;
}

static bool handed_back(unsigned seq)
{
    (void)seq;
    return false;
}

void muse_presence_init(void)
{
    static const muse_call_register_platform_t platform = {
        .message = register_message,
        .invoke = invoke,
        .hand_back = hand_back,
        .handed_back = handed_back,
    };
    muse_call_register_set_platform(&platform);
}
#else
void muse_presence_init(void) {}
#endif
