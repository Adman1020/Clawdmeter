#pragma once
#include "data.h"
#include "link/link.h"

enum screen_t {
    SCREEN_SPLASH,
    SCREEN_USAGE,
    SCREEN_COUNT,
};

void ui_init(void);
// Feed one parsed payload. Payloads for every account come through here; the
// account in data->account is stored and only redrawn if it is on screen.
void ui_update(const UsageData* data);
// Multi-account: which account the usage view shows. Switching also happens
// with a left/right swipe on the usage view. Returns false for an account no
// payload has mentioned yet.
bool ui_select_account(int idx);
int  ui_selected_account(void);
void ui_tick_anim(void);
void ui_show_screen(screen_t screen);
void ui_toggle_splash(void);
screen_t ui_get_current_screen(void);
void ui_update_link_status(const LinkStatus& s);
void ui_update_battery(int percent, bool charging);
