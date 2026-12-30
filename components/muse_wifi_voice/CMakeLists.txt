# SPDX-License-Identifier: Apache-2.0
# Standalone Wi-Fi Realtime Voice session borrowed from Meta Muse SDK (Voice PE subset).
# Runs 100% over Wi-Fi + Noise using the credentials saved in NVS during one-time phone setup,
# so Muse AI keeps working even when the phone app is completely closed.
set(_muse_root "${CMAKE_CURRENT_LIST_DIR}/../../../muse_ai/sdk/esp32/components/muse")

# Mosaico Pocket keeps CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=n, so EXT_RAM_BSS_ATTR
# falls back to internal SRAM. Rewrite the 8 large EXT_RAM_BSS_ATTR statics (~24 KiB) in
# muse_chat_session.cpp and muse_voice_call.cpp into lazy PSRAM-backed C++ references
# without modifying the upstream Muse SDK checkout.
set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${_gen_dir}")
set(_chat_gen "${_gen_dir}/muse_chat_session_psram.cpp")
set(_call_gen "${_gen_dir}/muse_voice_call_psram.cpp")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    file(READ "${_muse_root}/muse_chat_session.cpp" _chat_src)
    string(REPLACE
        "EXT_RAM_BSS_ATTR static turn_t s_turn;"
        "static turn_t *s_turn_p = nullptr; static inline turn_t &s_turn_r() { if (!s_turn_p) s_turn_p = (turn_t *)heap_caps_calloc(1, sizeof(turn_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *s_turn_p; }\n#define s_turn (s_turn_r())"
        _chat_src "${_chat_src}")
    string(REPLACE
        "EXT_RAM_BSS_ATTR static pending_t s_pending;"
        "static pending_t *s_pending_p = nullptr; static inline pending_t &s_pending_r() { if (!s_pending_p) s_pending_p = (pending_t *)heap_caps_calloc(1, sizeof(pending_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *s_pending_p; }\n#define s_pending (s_pending_r())"
        _chat_src "${_chat_src}")
    # A suspended VM answers 502-504 until something wakes it. The SDK's own app does that from
    # its control session, which Pocket doesn't run, so ask Pocket (muse_wifi_voice.c) instead.
    string(REPLACE
        "static bool ensure_connected(void)\n{"
        "extern \"C\" bool muse_pocket_connect_retry(const char *vm_id, int http_status, int64_t started_us);\n\nstatic bool ensure_connected(void)\n{\n    const int64_t pocket_started_us = now_us();"
        _chat_src "${_chat_src}")
    string(REPLACE
        "        /* A refused VM token may just be stale: fetch a fresh one once. */"
        "        if (muse_pocket_connect_retry(s_vm.vm_id, status, pocket_started_us)) {\n            attempt--;\n            continue;\n        }\n        /* A refused VM token may just be stale: fetch a fresh one once. */"
        _chat_src "${_chat_src}")
    # The SDK closes the chat connection after 10 idle minutes because its control session stays
    # connected. Pocket has only this one, so it stays open: a VM without clients gets suspended.
    string(REPLACE
        "#define IDLE_CLOSE_US (10 * 60 * 1000000LL)"
        "#define IDLE_CLOSE_US INT64_MAX /* Pocket: keep the only connection */"
        _chat_src "${_chat_src}")
    # Reconnect soon after a drop, before the VM is suspended for lack of clients.
    string(REPLACE
        "#define AUTO_RETRY_MAX_US (120 * 1000000LL)"
        "#define AUTO_RETRY_MAX_US (30 * 1000000LL)"
        _chat_src "${_chat_src}")
    string(REPLACE
        "ESP_LOGI(TAG, \"disconnect: %s\", why);"
        "ESP_LOGW(TAG, \"disconnect: %s\", why);"
        _chat_src "${_chat_src}")
    string(REPLACE
        "    c.last_rx_us = c.last_ping_us = c.last_use_us = now_us();"
        "    c.last_rx_us = c.last_ping_us = c.last_use_us = now_us();\n    ESP_LOGW(TAG, \"connected to the Muse VM\");"
        _chat_src "${_chat_src}")
    # Pocket has no separate control session, so the chat connection registers the device itself
    # (link.register, muse_presence.c) and keeps the registration between calls: an open device
    # session is what keeps the VM awake.
    string(REPLACE
        "static void cr_poll_once(const muse_call_register_platform_t *p)\n{"
        [==[static void pocket_presence_poll(void)
{
    const int64_t t = now_us();
    if (s_cr.st == MUSE_CR_SENT) {
        return;
    }
    if (s_cr.st != MUSE_CR_OWNS) {
        if (t >= s_pocket_register_due_us) {
            s_pocket_register_due_us = t + 60 * 1000000LL;
            s_pocket_heartbeat_due_us = 0;
            s_cr.wait_from = 0;
            cr_register(false);
        }
        return;
    }
    if (t >= s_pocket_heartbeat_due_us) {
        s_pocket_heartbeat_due_us = t + 24 * 3600 * 1000000LL;
        cr_send("{\"method\":\"link.heartbeat\"}");
    }
}

static void cr_poll_once(const muse_call_register_platform_t *p)
{]==]
        _chat_src "${_chat_src}")
    string(REPLACE
        "    if (!s_cr.ctrl_id && s_cr.st == MUSE_CR_NONE) {\n        return;\n    }\n    int64_t t = now_us();"
        "    if (!s_cr.ctrl_id && !muse_voice_call_busy()) {\n        pocket_presence_poll();\n        return;\n    }\n    if (!s_cr.ctrl_id && s_cr.st == MUSE_CR_NONE) {\n        return;\n    }\n    int64_t t = now_us();"
        _chat_src "${_chat_src}")
    string(REPLACE
        "        cr_let_go(\"the call ended\");\n        return;"
        "        (void)cr_let_go;\n        pocket_presence_poll();\n        return;"
        _chat_src "${_chat_src}")
    string(REPLACE
        "static void cr_connection_gone(void)\n{"
        "static int64_t s_pocket_register_due_us;    /* next link.register while not registered */\nstatic int64_t s_pocket_heartbeat_due_us;\n\nstatic void cr_connection_gone(void)\n{\n    s_pocket_register_due_us = 0;"
        _chat_src "${_chat_src}")
    string(REPLACE
        "ESP_LOGI(TAG, \"call: registered on the voice call's connection"
        "ESP_LOGW(TAG, \"call: registered on the voice call's connection"
        _chat_src "${_chat_src}")
    foreach(_needle "static void pocket_presence_poll" "&& !muse_voice_call_busy()) {\n        pocket_presence_poll" "(void)cr_let_go;" "s_pocket_register_due_us = 0;" "ESP_LOGW(TAG, \"call: registered" "AUTO_RETRY_MAX_US (30 *" "ESP_LOGW(TAG, \"disconnect:" "connected to the Muse VM" "IDLE_CLOSE_US INT64_MAX" "pocket_started_us = now_us()" "status, pocket_started_us))" "s_turn_r()" "s_pending_r()")
        string(FIND "${_chat_src}" "${_needle}" _at)
        if(_at EQUAL -1)
            message(FATAL_ERROR "muse_chat_session.cpp changed upstream; Pocket patch missing: ${_needle}")
        endif()
    endforeach()
    file(WRITE "${_chat_gen}" "${_chat_src}")

    file(READ "${_muse_root}/muse_voice_call.cpp" _call_src)
    string(REPLACE
        "EXT_RAM_BSS_ATTR static muse_vc_call_t s_call;"
        "static muse_vc_call_t *s_call_p = nullptr; static inline muse_vc_call_t &s_call_r() { if (!s_call_p) s_call_p = (muse_vc_call_t *)heap_caps_calloc(1, sizeof(muse_vc_call_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *s_call_p; }\n#define s_call (s_call_r())"
        _call_src "${_call_src}")
    string(REPLACE
        "EXT_RAM_BSS_ATTR static muse_vc_uplink_t s_up;"
        "static muse_vc_uplink_t *s_up_p = nullptr; static inline muse_vc_uplink_t &s_up_r() { if (!s_up_p) s_up_p = (muse_vc_uplink_t *)heap_caps_calloc(1, sizeof(muse_vc_uplink_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *s_up_p; }\n#define s_up (s_up_r())"
        _call_src "${_call_src}")
    string(REPLACE
        "EXT_RAM_BSS_ATTR static char s_append[MUSE_VC_APPEND_MAX];"
        "static char *s_append_p = nullptr; static inline char (&s_append_r())[MUSE_VC_APPEND_MAX] { if (!s_append_p) s_append_p = (char *)heap_caps_calloc(1, MUSE_VC_APPEND_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *(char (*)[MUSE_VC_APPEND_MAX])s_append_p; }\n#define s_append (s_append_r())"
        _call_src "${_call_src}")
    string(REPLACE
        "EXT_RAM_BSS_ATTR static int16_t s_mic[MIC_PIECE];"
        "static int16_t *s_mic_p = nullptr; static inline int16_t (&s_mic_r())[MIC_PIECE] { if (!s_mic_p) s_mic_p = (int16_t *)heap_caps_calloc(MIC_PIECE, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *(int16_t (*)[MIC_PIECE])s_mic_p; }\n#define s_mic (s_mic_r())"
        _call_src "${_call_src}")
    string(REPLACE
        "EXT_RAM_BSS_ATTR static char s_end_sent[MUSE_VC_END_CALL_MAX];"
        "static char *s_end_sent_p = nullptr; static inline char (&s_end_sent_r())[MUSE_VC_END_CALL_MAX] { if (!s_end_sent_p) s_end_sent_p = (char *)heap_caps_calloc(1, MUSE_VC_END_CALL_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *(char (*)[MUSE_VC_END_CALL_MAX])s_end_sent_p; }\n#define s_end_sent (s_end_sent_r())"
        _call_src "${_call_src}")
    string(REPLACE
        "EXT_RAM_BSS_ATTR static cleanup_t s_cleanup;"
        "static cleanup_t *s_cleanup_p = nullptr; static inline cleanup_t &s_cleanup_r() { if (!s_cleanup_p) s_cleanup_p = (cleanup_t *)heap_caps_calloc(1, sizeof(cleanup_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); return *s_cleanup_p; }\n#define s_cleanup (s_cleanup_r())"
        _call_src "${_call_src}")
    file(WRITE "${_call_gen}" "${_call_src}")
else()
    if(NOT EXISTS "${_chat_gen}")
        file(WRITE "${_chat_gen}" "")
    endif()
    if(NOT EXISTS "${_call_gen}")
        file(WRITE "${_call_gen}" "")
    endif()
endif()

idf_component_register(
    SRCS
        "${_muse_root}/muse_chat.c"
        "${_muse_root}/muse_account_api.c"
        "${_chat_gen}"
        "${_muse_root}/muse_chat_text.c"
        "${_muse_root}/muse_text.c"
        "${_muse_root}/muse_options.c"
        "${_muse_root}/muse_options_json.c"
        "${_call_gen}"
        "${_muse_root}/muse_voice_call_core.c"
        "${_muse_root}/muse_call_register.c"
        "${_muse_root}/muse_chat_image.c"
        "${_muse_root}/../../main/vm_api.c"
    INCLUDE_DIRS
        "${_muse_root}"
        "include"
    EMBED_FILES
        "${_muse_root}/test_reply.mp3"
    REQUIRES
        noise_core
        noise_device_key_auth
        minimp3
        network_proxy
    PRIV_REQUIRES
        secure_random
        esp_http_client
        esp-tls
        mbedtls
        cjson
        lwip
        esp_timer
        nvs_flash
        esp_netif
        esp_psram
        muse_gadget_ble
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    CONFIG_MUSE_VOICE_SESSION=1
    CONFIG_MUSE_REALTIME_VOICE=1
    CONFIG_MUSE_PHOTO_NOTES=1
    CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER=1
    CONFIG_MUSE_VOICE_SESSION_COMPACT_BUFFERS=1
    CONFIG_MUSE_STATIC_BUFFERS_IN_PSRAM=1
    CONFIG_MUSE_REALTIME_VOICE_APP_ID="hatch-web"
    CONFIG_MUSE_REALTIME_VOICE_IDLE_S=60
    CONFIG_MUSE_REALTIME_VOICE_MAX_S=600
)

target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Os
    -Wno-format-truncation
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_get_property(_ndka_lib noise_device_key_auth COMPONENT_LIB)
    if(_ndka_lib)
        target_compile_definitions(${_ndka_lib} PRIVATE CONFIG_HOMEHUB_SNTP_SERVER="pool.ntp.org")
    endif()
endif()
