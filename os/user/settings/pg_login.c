/* pg_login.c -- Login and lock: the page (user/login/login_page.h) in Settings' window. */
#include "set.h"
#include "../login/login_page.h"
static struct login_page *lp;
static int raw(const struct ui_event *ev)
{
    return lp && login_page_event(lp, ev);
}
static void enter(int on)
{
    int w = 0, h = 0;
    if (!on) { if (lp) login_page_free(lp); lp = 0; return; }
    ui_window_size(set_win, &w, &h);
    w -= SET_SIDE + 48;
    lp = login_page_new(set_win, SET_SIDE + 24, 12, w > 720 ? 720 : w);
}
static void build(void) { }
const struct page pg_login = { "login", "Login and lock", G_LOCK, "login lock password sign in screen lock picture user account", build, 0, enter, raw };
