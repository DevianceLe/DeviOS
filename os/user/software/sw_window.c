/* sw_window.c -- the window of Software (dv-software [PAGE [WHAT]], app id update): three pages, Updates, Programs and
 * History (sw_page.h), their tabs with a number when something waits, the size (kept in /var/lib/dvpkg/window.txt), the
 * timer, the keyboard, and the updater's status that all pages read.
 *
 *   dv-software                      Updates
 *   dv-software updates | history | programs [NAME] | check
 *   dv-software offer                a restart waits: only opens the window, a window that is open stays as it is
 *   dv-software installed | available | parts | catalog      Programs, with that filter
 *   dv-software --say                no window: how things stand, for Settings (sw_pg_updates.c)
 *   dv-software do-<what>            Updates, and its main button is pressed if it still does that: from Settings' button
 *
 * Keyboard: Tab goes tabs -> page, Left and Right on the tabs choose one, Ctrl+Tab and Ctrl+1 to 3 from everywhere, F5 looks
 * again, Escape goes back where a page has something open.
 * Markers: "update-app: open", "update-app: state <name>", "software: page <name>", "software: size <w>x<h>[ full]". */
#include "sw_page.h"
#include "sw_ui.h"
#include "sw_upd.h"
#include "ui_priv.h"
#include "input.h"
#include "dvsys.h"
#include "vfs.h"
#include "sw.h"
#include "pkg.h"

#define TABS_H 52
#define DEF_W 860
#define DEF_H 620
#define CONF "/var/lib/dvpkg/window.txt"
#define FIRST_BUILD 257                                         /* the first DeviOS whose Software is this one; up to Build 256 its window was */
#define OLDER_W 720                                             /* this large, always */
#define OLDER_H 600
enum { T_TICK = 1, T_OLDER = 2, T_FULL = 3, C_ASK = 84, C_TOLD = 92 };             /* C_ASK: the first of eight (60 to 83 are the form's menus) */

ui_window *sw_win;
struct upd_status sw_st;
int sw_say_main(void);                                          /* sw_pg_updates.c */
int sw_back_to(void);                                           /* its too */

static const struct sw_page *const pages[] = { &page_updates, &page_programs, &page_history };
#define NP ((int)(sizeof pages / sizeof pages[0]))
static ui_widget *tabs, *tabs_kb;
static int now, hot = -1, tabs_focus, ticks, last_state = -1, badge[NP], number, point;    /* number, point: the build the tabs' line names */
static struct ui_rect area;                                     /* the page's */
static struct { int w, h, full, older; uint64_t due; } size;    /* due: write it then; older: it gave way to the older Software */
static struct pkg_info *pk;                                     /* the parts of DeviOS, for their pictures and names */
static int npk;
static uint32_t pk_gen;
static int want_full;                                           /* it was full when it closed: again, once it is on the screen */
static int icons;                                               /* there is a window: the programs' own pictures too */
static uint64_t pull_ms;
static void (*ask_fn)(int);
static int ask_arg, ask_no;
static char told[96];                                           /* the message that is open, its beginning */

void update_app_refresh(void) { }                               /* update.c: the window looks by itself, every tick */

/* ------------------------------------------------------------ what every page asks */
int sw_busy(void)
{
    int s = sw_st.state;
    return s == UPD_CHECKING || s == UPD_FETCHING || s == UPD_APPLYING || s == UPD_BUILDING || pkg_busy();
}
/* The updater does everything it is asked for, one after the other: a key that is held down (or whose release got lost while
 * a box closed) must not ask thirty times a second. */
void sw_look(void)
{
    static uint64_t last;
    uint64_t t = clock_ms();
    if (sw_st.state == UPD_NETBOOT || sw_busy() || (last && t - last < 1500)) return;
    last = t;
    upd_spawn(UPD_OP_CHECK);
}
/* The automatic mode stands in update.conf.  The updater's own copy of it learns only at its next look that Settings or a
 * command changed it, so the file is asked; just after a press here the file may not be written yet. */
static int auto_want;
static uint64_t auto_until;
static void auto_task(void *a) { upd_set_auto(a != 0); }
void sw_auto_set(int on)
{
    sw_st.auto_on = auto_want = on != 0;
    auto_until = clock_ms() + 1500;
    task_spawn("update-conf", auto_task, (void *)(uintptr_t)(on != 0), 16 * 1024);
}
void sw_status(void)
{
    void *d = 0;
    size_t n = 0;
    upd_get_status(&sw_st);
    if (clock_ms() < auto_until) { sw_st.auto_on = auto_want; return; }
    if (kcmdline_int("update.auto", -1) >= 0 || vfs_read_all("/etc/devios/update.conf", &d, &n, 16384)) return;
    for (char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) if (!strncmp(l, "auto=", 5)) sw_st.auto_on = l[5] != '0' && strncmp(l + 5, "off", 3);
    kmfree(d);
}
static void parts_load(void);
static void pull(void)
{
    static const char *const nm[] = { "idle", "checking", "uptodate", "available", "fetching", "applying", "restart", "failed", "netboot", "building" };
    uint64_t t = clock_ms();
    sw_status();
    if (!pull_ms || t - pull_ms >= 1000 || sw_st.state != last_state) {
        pull_ms = t;
        pkg_reload();                                           /* another process changed the lists */
        upd_pull();                                             /* and the updater's own copy in here: the check and going back look at it */
    }
    if (sw_st.state != last_state) {
        last_state = sw_st.state;
        klog(KLOG_INFO, "update-app: state %s", last_state >= 0 && last_state < 10 ? nm[last_state] : "?");
    }
    parts_load();
}
static void parts_load(void)
{
    if (pk && pkg_gen() == pk_gen) return;
    struct pkg_info *v = 0;
    int n = pkg_list_snapshot(&v);
    pk_gen = pkg_gen();
    if (n <= 0) { kmfree(v); if (pk) return; v = 0; n = 0; }
    kmfree(pk);
    pk = v;
    npk = n;
    if (icons) ui_app_scan_manifests();
}
static const struct pkg_info *part(const char *name)
{
    if (!pk) parts_load();                                      /* --say has no ticks */
    for (int i = 0; name && i < npk; i++) if (!strcmp(pk[i].name, name)) return &pk[i];
    return 0;
}
int sw_pkg_icon(const char *name)
{
    const struct pkg_info *x = part(name);
    const char *id = x ? x->app_id : "";
    if (!strcmp(id, "telegram")) id = "org.telegram.desktop";   /* so its entry in Start is called, not as its package says */
    int ic = id[0] && x->installed ? ui_app_icon_id(id) : 0;
    if (ic > 0) return ic;
    if (!x) return UI_ICON_INSTALLER;
    if (!strcmp(id, "terminal")) return UI_ICON_TERMINAL;       /* its entry names no picture: the desktop knows it by itself */
    if (id[0]) return UI_ICON_PROGRAM;
    return !strcmp(x->section, "Drivers") ? UI_ICON_USB : !strcmp(x->section, "Commands") ? UI_ICON_TERMINAL : !strcmp(x->section, "Data") ?
           UI_ICON_FOLDER : !strcmp(x->section, "System") ? UI_ICON_SETTINGS : UI_ICON_FILE;
}
void sw_pkg_human(const char *name, char *out, size_t cap)
{
    const struct pkg_info *x = part(name);
    sw_human(x ? x->summary : 0, name, out, cap);
}
void sw_ask(const char *title, const char *text, const char *yes, void (*fn)(int), int arg)
{
    const char *b[2] = { yes, "Cancel" };
    ask_fn = fn;
    ask_arg = arg;
    ask_no = (ask_no + 1) % 8;                                  /* an older box may still be open: its button must not answer this one */
    ui_message_box(sw_win, title, text, UI_ICON_QUESTION, b, 2, C_ASK + ask_no);
}
void sw_tell(const char *title, const char *text)
{
    if (told[0] && !strncmp(told, text, sizeof told - 1)) return;       /* it is still there to be read */
    strlcpy(told, text, sizeof told);
    ui_message_box(sw_win, title, text, UI_ICON_WARNING, 0, 0, C_TOLD);
}

/* ------------------------------------------------------------ the size */
static int size_load(void)                                      /* 0: Software as it is now was never open here */
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(CONF, &d, &n, 4096)) return 0;
    for (char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (!strncmp(l, "w=", 2)) size.w = (int)kstrtol(l + 2, 0, 10);
        else if (!strncmp(l, "h=", 2)) size.h = (int)kstrtol(l + 2, 0, 10);
        else if (!strncmp(l, "full=", 5)) size.full = l[5] == '1';
        else if (!strncmp(l, "older=1", 7)) size.older = 1;
    }
    kmfree(d);
    return 1;
}
static void size_save(void)
{
    char t[64];
    if (!size.due) return;
    size.due = 0;
    ksnprintf(t, sizeof t, "w=%d\nh=%d\nfull=%d\n%s", size.w, size.h, size.full, size.older ? "older=1\n" : "");
    vfs_write_all(CONF, t, strlen(t));
    klog(KLOG_INFO, "software: size %dx%d%s", size.w, size.h, size.full ? " full" : "");
}
static void sized(int w, int h)
{
    struct ui_window *x = wm_win(sw_win);
    int full = x && x->maximized;
    if (size.older || (full == size.full && (full || (w == size.w && h == size.h)))) return;
    size.full = full;
    if (!full) { size.w = w; size.h = h; }
    size.due = clock_ms() + 1500;
}
/* DeviOS goes back to a build whose Software had the smaller window: that program gets this window's frame, and would stand in it
 * with an empty side.  So this window takes that size while the files are put in place.  older_window() is the way forward again */
static void older_size(void)
{
    static uint64_t since;                                      /* it did not come to that: back to its own size, but not in the moment
                                                                 * between the last file and the older program */
    int n = sw_back_to(), w = 0, h = 0;
    struct ui_window *x = wm_win(sw_win);
    if (n > 0 && n < FIRST_BUILD) {
        if (!size.older) { size.older = 1; size.due = 1; size_save(); }
        since = 0;
    }
    if (!size.older || !x) return;
    if (!n && sw_st.number >= FIRST_BUILD && !since) since = clock_ms();
    if (since && clock_ms() - since > 4000) {
        size.older = 0;
        since = 0;
        ui_window_resize(sw_win, size.w, size.h);
        if (size.full) ui_window_maximize(sw_win, 1);
        size.due = 1;
        return;
    }
    ui_window_size(sw_win, &w, &h);
    if (x->maximized) ui_window_maximize(sw_win, 0);
    else if (w != OLDER_W || h != OLDER_H) ui_window_resize(sw_win, OLDER_W, OLDER_H);
}

/* ------------------------------------------------------------ the tabs */
static int col_x(int w, int *cw) { int c = w - 2 * (w < 700 ? 20 : 28); if (c > 800) c = 800; *cw = c; return (w - c) / 2; }    /* as the pages' cards */
static int badge_w(int n, char *b, size_t cap)
{
    ksnprintf(b, cap, n > 99 ? "99+" : "%d", n);
    int w = ui_text_width(ui_font(UI_FONT_SMALL), b, -1) + 12;
    return w < 20 ? 20 : w;
}
static struct ui_rect tab_rect(int i)
{
    int w = 0, h = 0, cw, x;
    char b[8];
    ui_window_size(sw_win, &w, &h);
    x = col_x(w, &cw) - 6;
    for (int k = 0; ; k++) {
        int tw = ui_text_width(ui_font(UI_FONT_BOLD), pages[k]->title, -1) + 28 + (badge[k] ? badge_w(badge[k], b, sizeof b) + 8 : 0);
        if (k == i) return (struct ui_rect){ x, 6, tw, TABS_H - 7 };
        x += tw + 4;
    }
}
static void tabs_paint(ui_gc *g, int w)
{
    const struct font *n = ui_font(UI_FONT_BODY), *b = ui_font(UI_FONT_BOLD), *s = ui_font(UI_FONT_SMALL);
    ui_color acc = ui_color_of(UI_C_ACCENT), text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    int cw, x0 = col_x(w, &cw), end = 0;
    char t[64], c[8];
    ui_fill(g, 0, 0, w, TABS_H, ui_color_of(UI_C_WINDOW));
    ui_fill(g, 0, TABS_H - 1, w, 1, ui_color_of(UI_C_BORDER));
    for (int i = 0; i < NP; i++) {
        struct ui_rect r = tab_rect(i);
        int on = i == now, tx = r.x + 14, ty = r.y + (r.h - ui_font_height(n)) / 2 - 1;
        if (i == hot && !on && tabs->hover) ui_fill_round(g, r.x, r.y + 2, r.w, r.h - 8, 8, gfx_alpha(text, 16));
        ui_text(g, on ? b : n, tx, ty, pages[i]->title, -1, on ? text : dim);
        if (badge[i]) {
            int bw = badge_w(badge[i], c, sizeof c), bx = tx + ui_text_width(b, pages[i]->title, -1) + 8, by = ty + (ui_font_height(n) - 19) / 2;
            ui_fill_round(g, bx, by, bw, 19, 9, acc);
            ui_text(g, s, bx + (bw - ui_text_width(s, c, -1)) / 2, by + (19 - ui_font_height(s)) / 2, c, -1, ui_color_of(UI_C_ACCENT_TEXT));
        }
        if (on) ui_fill_round(g, r.x + 8, TABS_H - 4, r.w - 16, 4, 2, acc);
        if (on && tabs_focus) ui_frame_round(g, r.x + 1, r.y + 2, r.w - 2, r.h - 9, 8, 2, acc);
        end = r.x + r.w;
    }
    if (sw_st.number > 0) {
        char x[24];
        ksnprintf(t, sizeof t, "DeviOS Build %s", build_num(x, sizeof x, sw_st.number, UPD_POINT(&sw_st)));
        int tw = ui_text_width(s, t, -1), tx = x0 + cw - tw - 4;
        if (tx > end + 20) ui_text(g, s, tx, 6 + (TABS_H - 7 - ui_font_height(n)) / 2 - 1 + ui_font_ascent(n) - ui_font_ascent(s), t, -1, dim);
    }
}
static void tabs_changed(void)
{
    ui_canvas_invalidate(tabs, 0, 0, -1, -1);
    for (int i = 0; i < NP; i++) {
        struct ui_rect r = tab_rect(i);
        ui_mk("ui: widget \"Software\" \"%s\" %d,%d,%d,%d", pages[i]->title, r.x, r.y, r.w, r.h);
    }
}
void sw_win_badges(void)
{
    int d = 0;
    for (int i = 0; i < NP; i++) {
        int n = pages[i]->badge ? pages[i]->badge() : 0;
        if (n != badge[i]) { badge[i] = n; d = 1; }
    }
    if (sw_st.number != number || UPD_POINT(&sw_st) != point) { number = sw_st.number; point = UPD_POINT(&sw_st); d = 1; }
    if (d && tabs) tabs_changed();
}

/* ------------------------------------------------------------ the pages */
static void place(void)
{
    int w = 0, h = 0;
    ui_window_size(sw_win, &w, &h);
    area = (struct ui_rect){ 0, TABS_H, w, h - TABS_H };
    ui_widget_move(tabs_kb, 1, 1, 1, 1);
    ui_widget_move(tabs, 0, 0, w, TABS_H);
    for (int i = 0; i < NP; i++) pages[i]->place(area);
    tabs_changed();
}
static void go(int i, const char *arg, int focus)
{
    if (i < 0 || i >= NP) return;
    if (i != now) {
        if (now >= 0) pages[now]->show(0, 0);
        now = i;
        klog(KLOG_INFO, "software: page %s", pages[i]->id);
        ui_state_changed(sw_win);
    }
    pages[i]->show(1, arg);
    ui_window_set_cursor(sw_win, UI_CURSOR_ARROW);
    ui_window_invalidate(sw_win, 0, 0, -1, -1);
    if (!focus) return;
    ui_widget_focus(tabs_kb);                                   /* then to the first thing of the page */
    ui_widget_focus_next(wm_win(sw_win), 0);
}
void sw_win_go(const char *page, const char *arg)
{
    for (int i = 0; i < NP; i++) if (!strcmp(pages[i]->id, page)) go(i, arg, 1);
}
/* "history", "programs gimp", "check": as a start of the program says it; "": as it is.  "offer" comes from the updater:
 * while it counts down to a restart, nobody is here, and the seconds come first wherever the window stood */
static void open_arg(const char *s, const char *more)
{
    static const char *const filter[] = { "installed", "available", "parts", "catalog" };
    char a[96];
    strlcpy(a, s ? s : "", sizeof a);
    char *sp = strchr(a, ' ');
    if (sp) { *sp = 0; more = sp + 1; }
    if (more && !*more) more = 0;
    if (!strcmp(a, "check") || !strncmp(a, "do-", 3)) { sw_win_go("updates", a); return; }
    for (int i = 0; i < 4; i++) if (!strcmp(a, filter[i])) { sw_win_go("programs", filter[i]); return; }
    for (int i = 0; i < NP; i++) if (!strcmp(a, pages[i]->id)) { go(i, more || pages[i] == &page_programs ? more : "top", 1); return; }
    if (now < 0 || (!strcmp(a, "offer") && sw_restart_in() > 0)) go(0, !strcmp(a, "offer") ? a : 0, 1);
    else if (!strcmp(a, "whatsnew")) go(0, 0, 1);
}

/* ------------------------------------------------------------ events */
static int on_tabs(const struct ui_event *ev)
{
    int i, h = -1;
    switch (ev->type) {
    case UI_EV_PAINT: { int w = 0, vh = 0; ui_canvas_size(tabs, &w, &vh); tabs_paint(ev->paint.gc, w); return 1; }
    case UI_EV_MOUSE_MOVE: case UI_EV_MOUSE_DOWN:
        for (i = 0; i < NP; i++) { struct ui_rect r = tab_rect(i); if (ev->mouse.x >= r.x && ev->mouse.x < r.x + r.w && ev->mouse.y < TABS_H) h = i; }
        if (h != hot) { hot = h; ui_canvas_invalidate(tabs, 0, 0, -1, -1); }
        ui_window_set_cursor(sw_win, h >= 0 ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
        if (ev->type == UI_EV_MOUSE_DOWN && ev->mouse.button == INPUT_BTN_LEFT && h >= 0) go(h, 0, 1);
        return 1;
    case UI_EV_MOUSE_LEAVE: hot = -1; ui_canvas_invalidate(tabs, 0, 0, -1, -1); return 1;
    case UI_EV_WHEEL: return 1;
    }
    return 0;
}
static int on_tabs_kb(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_PAINT: return 1;
    case UI_EV_FOCUS: tabs_focus = 1; ui_canvas_invalidate(tabs, 0, 0, -1, -1); return 1;
    case UI_EV_BLUR: tabs_focus = 0; ui_canvas_invalidate(tabs, 0, 0, -1, -1); return 1;
    case UI_EV_KEY:
        if (!ev->key.down || (ev->key.mods & (MOD_CTRL | MOD_ALT))) return 0;
        if (ev->key.code == KEY_LEFT || ev->key.code == KEY_RIGHT) { go(now + (ev->key.code == KEY_LEFT ? -1 : 1), 0, 0); return 1; }
        if (ev->key.code == KEY_DOWN || ev->key.code == KEY_ENTER || ev->key.code == KEY_SPACE) {    /* into the page, as Tab does */
            struct ui_event t = *ev;
            t.key.code = KEY_TAB; t.key.mods = 0;
            form_event(&t);
            ui_widget_focus_next(wm_win(sw_win), 0);
            return 1;
        }
    }
    return 0;
}
static int on_key(const struct ui_event *ev)
{
    const struct input_key *k = &ev->key;
    int ctrl = (k->mods & MOD_CTRL) != 0;
    form_event(ev);
    if (!k->down) return 0;
    if (ctrl && (k->code == KEY_TAB || k->code == KEY_PAGEDOWN || k->code == KEY_PAGEUP)) {
        int d = k->code == KEY_PAGEUP || (k->mods & MOD_SHIFT) ? NP - 1 : 1;
        go((now + d) % NP, 0, 1);
        return 1;
    }
    if (ctrl && k->code >= KEY_1 && k->code < KEY_1 + NP) { go(k->code - KEY_1, 0, 1); return 1; }
    if (now >= 0 && pages[now]->event(ev)) return 1;
    if (k->code == KEY_F5) { if (!k->repeat) sw_look(); return 1; }
    return 0;
}
static int on_event(const struct ui_event *ev)
{
    if (ev->win != sw_win) return 0;
    switch (ev->type) {
    case UI_EV_PAINT:
        if (now >= 0) pages[now]->paint(ev->paint.gc, area);
        if (want_full) { want_full = 0; ui_timer_start(sw_win, T_FULL, 1, 0); }     /* the compositor listens after the first picture */
        return 1;
    case UI_EV_OPEN: ui_window_focus(sw_win); open_arg(ev->open.arg, 0); return 1;
    case UI_EV_KEY: return on_key(ev);
    case UI_EV_RESIZE:
        if (now < 0) return 1;
        sized(ev->resize.w, ev->resize.h);
        place();
        return 1;
    case UI_EV_TIMER:
        if (form_event(ev)) return 1;
        if (ev->timer.id == T_FULL) { ui_window_maximize(sw_win, 1); return 1; }
        if (ev->timer.id != T_TICK || now < 0) return 0;
        pull();
        ticks++;
        for (int i = 0; i < NP; i++) if (i == now || ticks % 8 == i) pages[i]->tick();
        sw_win_badges();
        older_size();
        if (size.due && clock_ms() >= size.due) size_save();
        return 1;
    case UI_EV_COMMAND: case UI_EV_CHANGED: {
        int id = ev->command.id;
        if (form_event(ev)) return 1;
        if (id >= C_ASK && id < C_ASK + 8 && ev->type == UI_EV_COMMAND) {
            void (*fn)(int) = id == C_ASK + ask_no ? ask_fn : 0;
            if (fn) ask_fn = 0;
            if (ev->command.value) return 1;
            if (fn) fn(ask_arg);
            else sw_tell("Software", "A newer question came after this one, so nothing was done. Press the button in Software again.");
            return 1;
        }
        if (id == C_TOLD) { told[0] = 0; return 1; }
        if (id >= 100 && id < 100 + 100 * NP) return pages[id / 100 - 1]->event(ev);
        return 0;
    }
    case UI_EV_THEME: ui_window_invalidate(sw_win, 0, 0, -1, -1); return 1;
    case UI_EV_SAVE_STATE:                                      /* Software is new itself and starts again: on the same page */
        if (now < 0) return 0;
        dv_write(ev->state.fd, pages[now]->id, strlen(pages[now]->id));
        return 1;
    case UI_EV_RESTORE_STATE: {
        char b[32];
        long n = dv_read(ev->state.fd, b, sizeof b - 1);
        if (n > 0) { b[n] = 0; for (int i = 0; i < NP; i++) if (!strcmp(b, pages[i]->id) && i != now) go(i, 0, 1); }
        return 1;
    }
    case UI_EV_DESTROY: size_save(); return 1;
    }
    return now >= 0 ? pages[now]->event(ev) : 0;
}

/* An update of Software itself starts it again, and the compositor puts the new program's window into the old one's frame.  The
 * older Software's was 720 by 600 and could not be made larger, and that cannot be changed from here: so the first start after
 * it takes that frame with an empty window, lets it go, and opens its own at its own size.  Once in the life of an installation,
 * and again when DeviOS went back to such a build and comes forward. */
static int on_older(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) { ui_timer_start(ev->win, T_OLDER, 300, 0); return 0; }     /* the frame is taken with the first picture, not before */
    if (ev->type != UI_EV_TIMER || ev->timer.id != T_OLDER) return 0;
    ui_window_close(ev->win);
    return 1;
}
static void older_window(void)
{
    struct ui_window_desc d = { .title = "Software", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = OLDER_W, .h = OLDER_H, .icon = UI_ICON_INSTALLER, .on_event = on_older };
    ui_window *w = ui_window_open(&d);
    if (w) klog(KLOG_INFO, "software: a window of the older one: its own instead");
}

/* sw_main.c: Software's window.  One per session: a second start (Start, the tray, the restart offer) comes as UI_EV_OPEN */
int update_app_main(int argc, char **argv)
{
    int sw = 0, sh = 0, known;
    if (argc > 1 && !strcmp(argv[1], "--say")) return sw_say_main();
    if (ui_init(argc, argv, "update")) return 1;
    upd_ring3_init();
    size.w = DEF_W;
    size.h = DEF_H;
    icons = 1;
    known = size_load() && !size.older;
    size.older = 0;
    ui_screen_size(&sw, &sh);
    if (sw > 0 && size.w > sw - 20) size.w = sw - 20;
    if (sh > 0 && size.h > sh - 100) size.h = sh - 100;         /* the title bar and the taskbar stay in view */
    if (size.w < SW_MIN_W) size.w = SW_MIN_W;
    if (size.h < SW_MIN_H) size.h = SW_MIN_H;
    if (!known) {
        if (ui_restore_pending()) older_window();
        size.due = 1;                                           /* from now on it is known */
    }
    now = -1;
    pull();
    struct ui_window_desc d = { .title = "Software", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = size.w, .h = size.h, .min_w = SW_MIN_W, .min_h = SW_MIN_H,
                                .flags = UI_WIN_RESIZABLE, .icon = UI_ICON_INSTALLER, .on_event = on_event };
    sw_win = ui_window_open(&d);
    if (!sw_win) return 1;
    tabs_kb = ui_canvas(sw_win, 1, 1, 1, 1, UI_CANVAS_FOCUSABLE, on_tabs_kb, 0);
    tabs = ui_canvas(sw_win, 0, 0, size.w, TABS_H, 0, on_tabs, 0);
    for (int i = 0; i < NP; i++) pages[i]->make(sw_win);
    place();
    open_arg(argc > 1 && argv[1][0] != '-' ? argv[1] : "", argc > 2 ? argv[2] : 0);
    sw_win_badges();
    want_full = size.full;
    ui_timer_start(sw_win, T_TICK, 250, 1);
    klog(KLOG_INFO, "update-app: open");
    /* opening Software looks for updates, unless it just did or is busy */
    if (!(argc > 1 && !strncmp(argv[1], "do-", 3)) && (sw_st.state == UPD_IDLE || sw_st.state == UPD_UPTODATE || sw_st.state == UPD_FAILED) && (!sw_st.checked || clock_time() - sw_st.checked > 30))
        sw_look();
    int rc = ui_run();
    sw_flush_deferred();
    return rc;
}
