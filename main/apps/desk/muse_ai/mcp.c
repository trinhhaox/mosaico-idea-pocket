// SPDX-License-Identifier: Apache-2.0
#include "app_private.h"

#include <stdio.h>
#include <string.h>

bool muse_ai_mcp(mp_ctx_t *ctx, void *state, const char *action,
                 int32_t p1, const char *p2, char *reply, size_t cap)
{
    (void)p1;
    app_state_t *s = state;
    if (!action || !reply || cap == 0) return false;

    if (strcmp(action, "status") == 0) {
        muse_bg_snapshot(ctx, &s->snap);
        snprintf(reply, cap, "call=%d bg_mic=%d ble=%d turns=%lu",
                 s->snap.live_call_active ? 1 : 0,
                 s->snap.bg_exclusive ? 1 : 0,
                 (int)s->snap.ble_state,
                 (unsigned long)s->snap.voice_turns);
        return true;
    }
    if (strcmp(action, "call") == 0) {
        if (!s->snap.live_call_active) muse_bg_toggle_live_call(ctx);
        muse_bg_snapshot(ctx, &s->snap);
        snprintf(reply, cap, "live_call=on");
        return true;
    }
    if (strcmp(action, "stop") == 0) {
        muse_bg_stop_call(ctx);
        muse_bg_snapshot(ctx, &s->snap);
        snprintf(reply, cap, "live_call=off");
        return true;
    }
    if (strcmp(action, "lang") == 0 && p2) {
        if (strcmp(p2, "vi") == 0) s->prefs.lang = MUSE_LANG_VI;
        else if (strcmp(p2, "en") == 0) s->prefs.lang = MUSE_LANG_EN;
        else if (strcmp(p2, "zh") == 0) s->prefs.lang = MUSE_LANG_ZH;
        else return false;
        muse_prefs_save(ctx, &s->prefs);
        muse_bg_sync_prefs(ctx, &s->prefs);
        muse_bg_snapshot(ctx, &s->snap);
        snprintf(reply, cap, "lang=%u", (unsigned)s->prefs.lang);
        return true;
    }
    if (strcmp(action, "camera") == 0) {
        bool ok = muse_bg_capture_camera(ctx);
        muse_bg_snapshot(ctx, &s->snap);
        snprintf(reply, cap, "camera=%s", ok ? "captured" : "unavailable");
        return true;
    }
    if (strcmp(action, "bg_mode") == 0) {
        if (p1 > 0) s->prefs.flags |= MUSE_FLAG_BG_EXCLUSIVE;
        else s->prefs.flags &= (uint8_t)~MUSE_FLAG_BG_EXCLUSIVE;
        muse_prefs_save(ctx, &s->prefs);
        muse_bg_sync_prefs(ctx, &s->prefs);
        muse_bg_snapshot(ctx, &s->snap);
        snprintf(reply, cap, "bg_exclusive=%d xiaozhi_suppressed=%d",
                 s->snap.bg_exclusive ? 1 : 0,
                 s->snap.xiaozhi_suppressed ? 1 : 0);
        return true;
    }
    return false;
}
