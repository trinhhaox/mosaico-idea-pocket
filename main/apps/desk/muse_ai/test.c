// SPDX-License-Identifier: Apache-2.0
#include "app_private.h"
#include "mp_shell.h"
#include "muse_token_portal.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    mp_store_t st;
    mp_store_defaults(&st);
    mp_shell_t *sh = calloc(1, sizeof(*sh));
    assert(sh && mp_shell_init(sh, &st, NULL));

    /* 1. Alias resolution and launcher placement */
    mp_app_id_t id = MP_APP_NONE;
    assert(mp_app_resolve_alias("muse_ai", &id, NULL) && id == MP_ID_MUSE_AI);
    assert(mp_app_resolve_alias("muse", &id, NULL) && id == MP_ID_MUSE_AI);
    assert(mp_layout_find(&st, id) >= 0);
    assert(mp_layout_remove(&st, id) && mp_layout_restore(&st, id));

    /* 2. Open Muse AI: follows the device language + Option B background exclusive ON */
    mp_shell_open_app(sh, id, 0);
    assert(sh->active_app == id);
    assert(muse_bg_is_xiaozhi_suppressed());
    muse_ai_prefs_t prefs;
    muse_prefs_load(&sh->ctx, &prefs);
    assert(prefs.lang == MUSE_LANG_AUTO);

    /* 3. Cycle languages via top language pill (device language -> ... -> VI) */
    muse_lang_t want = muse_effective_lang(&sh->ctx, prefs.lang);
    for (uint32_t t = 100; t <= 1300; t += 600) {
        want = want == MUSE_LANG_VI ? MUSE_LANG_EN : want == MUSE_LANG_EN ? MUSE_LANG_ZH : MUSE_LANG_VI;
        mp_shell_pointer(sh, true, 355, 48, t);
        mp_shell_pointer(sh, false, 355, 48, t + 20);
        muse_prefs_load(&sh->ctx, &prefs);
        assert(prefs.lang == want);
    }

    /* 4. Toggle speaker button (bottom-left) and Live Voice Call (bottom-right) */
    mp_shell_pointer(sh, true, 72, 410, 1900);
    mp_shell_pointer(sh, false, 72, 410, 1920);
    muse_bg_snapshot_t snap;
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(!snap.speaker_on);

    mp_shell_pointer(sh, true, 408, 410, 2500);
    mp_shell_pointer(sh, false, 408, 410, 2520);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.live_call_active && snap.voice_state == MUSE_VOICE_LISTENING);

    /* Return to Home while call runs in background */
    mp_shell_go_home(sh);
    sh->ctx.now_ms = 6000;
    mp_services_tick(&sh->ctx, MP_APP_NONE);
    sh->ctx.now_ms = 7200;
    mp_services_tick(&sh->ctx, MP_APP_NONE);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.live_call_active);
    assert(snap.voice_turns >= 1);
    assert(muse_bg_is_xiaozhi_suppressed());

    /* 5. Resume app, open Setup via top-right gear, test BLE pairing */
    mp_shell_resume_app(sh, id);
    assert(sh->active_app == id);

    mp_shell_pointer(sh, true, 424, 48, 7400);
    mp_shell_pointer(sh, false, 424, 48, 7420);

    /* Tap BLE Pairing row (row 2: y=250..322) */
    mp_shell_pointer(sh, true, 240, 286, 8000);
    mp_shell_pointer(sh, false, 240, 286, 8020);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.ble_state == MUSE_BLE_ADVERTISING);

    /* Advance background tick -> BLE becomes paired */
    sh->ctx.now_ms = 10500;
    mp_services_tick(&sh->ctx, id);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.ble_state == MUSE_BLE_CONNECTED);

    /* Stop Live Call via MCP and test bg_mode MCP toggle */
    char reply[96] = {0};
    const mp_app_desc_t *desc = mp_app_get(id);
    assert(desc && desc->on_mcp_cmd);
    assert(desc->on_mcp_cmd(&sh->ctx, sh->app_arena, "stop", 0, NULL, reply, sizeof(reply)));
    assert(strstr(reply, "live_call=off") != NULL);

    /* 6. Return to Talk tab and verify double-tap anywhere toggles listening ON -> OFF */
    mp_shell_pointer(sh, true, 424, 48, 11000);
    mp_shell_pointer(sh, false, 424, 48, 11020);
    mp_input_evt_t dtev = { .type = MP_INP_DOUBLE_TAP, .x = 80, .y = 220, .now_ms = 11200 };
    desc->on_input(&sh->ctx, sh->app_arena, &dtev);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.live_call_active && snap.voice_state == MUSE_VOICE_LISTENING);
    dtev.now_ms = 11800;
    desc->on_input(&sh->ctx, sh->app_arena, &dtev);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(!snap.live_call_active && snap.voice_state == MUSE_VOICE_IDLE);

    /* 7. Two slower, looser taps also toggle; two distant ones don't */
    mp_input_evt_t tap = { .type = MP_INP_TAP, .x = 200, .y = 180, .now_ms = 13000 };
    desc->on_input(&sh->ctx, sh->app_arena, &tap);
    tap.x = 290; tap.y = 240; tap.now_ms = 13450;
    desc->on_input(&sh->ctx, sh->app_arena, &tap);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.live_call_active);
    tap.now_ms = 14600;
    desc->on_input(&sh->ctx, sh->app_arena, &tap);
    tap.now_ms = 15000;
    desc->on_input(&sh->ctx, sh->app_arena, &tap);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(!snap.live_call_active);
    tap.x = 60; tap.y = 100; tap.now_ms = 16000;
    desc->on_input(&sh->ctx, sh->app_arena, &tap);
    tap.x = 400; tap.y = 300; tap.now_ms = 16200;
    desc->on_input(&sh->ctx, sh->app_arena, &tap);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(!snap.live_call_active);

    /* The pages are Talk and Setup: a swipe goes from one to the other and no further */
    app_state_t *pages = (app_state_t *)sh->app_arena;
    mp_input_evt_t swipe = { .type = MP_INP_SWIPE_LEFT, .now_ms = 16500 };
    desc->on_input(&sh->ctx, pages, &swipe);
    assert(pages->tab == MUSE_TAB_SETUP);
    desc->on_input(&sh->ctx, pages, &swipe);
    assert(pages->tab == MUSE_TAB_SETUP);
    swipe.type = MP_INP_SWIPE_RIGHT;
    desc->on_input(&sh->ctx, pages, &swipe);
    assert(pages->tab == MUSE_TAB_TALK);
    assert(!desc->on_mcp_cmd(&sh->ctx, pages, "camera", 0, NULL, reply, sizeof(reply)));

    /* 8. Only a held BOOT records; a press on its own must not */
    mp_input_evt_t boot = { .type = MP_INP_BOOT_DOWN, .now_ms = 17000 };
    desc->on_input(&sh->ctx, sh->app_arena, &boot);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(!snap.ptt_active);
    boot.type = MP_INP_BOOT_HOLD;
    desc->on_input(&sh->ctx, sh->app_arena, &boot);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(snap.ptt_active && snap.voice_state == MUSE_VOICE_LISTENING);
    boot.type = MP_INP_BOOT_UP;
    desc->on_input(&sh->ctx, sh->app_arena, &boot);
    muse_bg_snapshot(&sh->ctx, &snap);
    assert(!snap.ptt_active && snap.voice_state == MUSE_VOICE_THINKING);
    muse_bg_stop_call(&sh->ctx);

    assert(desc->on_mcp_cmd(&sh->ctx, sh->app_arena, "bg_mode", 0, NULL, reply, sizeof(reply)));
    assert(!muse_bg_is_xiaozhi_suppressed());

    /* 9. Without a token, the Muse Cloud row opens the token page; a valid one closes it */
    assert(muse_sdk_token_valid("mgst_Abc-123_x"));
    assert(!muse_sdk_token_valid(NULL) && !muse_sdk_token_valid("") && !muse_sdk_token_valid("mgst_"));
    assert(!muse_sdk_token_valid("abc_123") && !muse_sdk_token_valid("mgst_a b"));
    char longest[80] = "mgst_";
    memset(longest + 5, 'a', 58);
    assert(muse_sdk_token_valid(longest));
    longest[63] = 'a';
    assert(!muse_sdk_token_valid(longest));

    app_state_t *s = (app_state_t *)sh->app_arena;
    sh->sensors.wifi_online = true;
    desc->on_tick(&sh->ctx, s, 16);
    assert(s->snap.wifi_online && !s->snap.token_set);
    s->tab = MUSE_TAB_SETUP;
    tap = (mp_input_evt_t){ .type = MP_INP_TAP, .x = 240, .y = 368, .now_ms = 20000 };
    desc->on_input(&sh->ctx, s, &tap);
    desc->on_tick(&sh->ctx, s, 16);
    assert(s->token_portal && strcmp(mp_transfer_http_active_tag(), "muse_token") == 0);
    assert(desc->on_back(&sh->ctx, s) && !s->token_portal && s->tab == MUSE_TAB_SETUP);
    assert(!mp_transfer_http_active_tag()[0]);

    desc->on_input(&sh->ctx, s, &tap);
    assert(s->token_portal && !muse_token_portal_sim_submit("not a token"));
    desc->on_tick(&sh->ctx, s, 16);
    assert(s->token_portal && !s->snap.token_set);
    assert(muse_token_portal_sim_submit("mgst_test"));
    desc->on_tick(&sh->ctx, s, 16);
    assert(!s->token_portal && s->snap.token_set);

    mp_shell_deinit(sh);
    free(sh);
    return 0;
}
