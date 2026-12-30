// SPDX-License-Identifier: Apache-2.0
#include "muse_restart.h"
#include "muse_wdt.h"
#include "esp_system.h"

static void (*s_pre_fn)(void) = NULL;

void muse_restart_set_pre(void (*fn)(void))
{
    s_pre_fn = fn;
}

void muse_restart_soon(muse_restart_why_t why)
{
    (void)why;
    if (s_pre_fn) s_pre_fn();
    esp_restart();
}

void muse_restart_soon_after(muse_restart_why_t why, uint32_t delay_ms)
{
    (void)delay_ms;
    muse_restart_soon(why);
}

bool muse_restart_boot_intentional(muse_restart_why_t *why, uint32_t *core)
{
    if (why) *why = MUSE_RESTART_OTHER;
    if (core) *core = 0;
    return false;
}

void muse_wdt_feed(muse_wdt_user_t u)
{
    (void)u;
}

void muse_boot_mark(const char *name)
{
    (void)name;
}

void muse_boot_marks_log(const char *tag)
{
    (void)tag;
}
