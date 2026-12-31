/* settings.c -- Settings, the control panel of DeviOS (dv-settings [PAGE]; X-DeviOS-Instance=single: a
 * second launch's page comes as UI_EV_OPEN).  set.h says how it is put together.
 *
 * The window: a search field and the pages at the left, the page at the right; a bar above the page while a change
 * waits for "Keep".  Keyboard: Tab goes search -> pages -> page, Ctrl+F searches, Up and Down pick a page. */
#include "set.h"
#include "../login/simple.h"
#include "../login/accounts.h"     /* --text-size */
#include "input.h"

#define SIDE SET_SIDE
#define NAV_Y 62
#define NAV_ROW 36
#define NAVW (SIDE - 28)                                        /* left of the scroll bar */
#define KEEP_H 62
enum { C_QUERY = 1, C_KEEP, C_UNDO, T_SEC = 1 };

static const struct page *const own[] = { &pg_look, &pg_display, &pg_displays, &pg_sound, &pg_net, &pg_power, &pg_input, &pg_time,
                                          &pg_accounts,                 /* the accounts and the sign-in screen (docs/accounts.md) */
                                          &pg_programs,
                                          &pg_updates, &pg_storage, &pg_devices, &pg_printers, &pg_recovery, &pg_dev, &pg_about };
#define NOWN ((int)(sizeof own / sizeof own[0]))
int ext_count(void);                                            /* pg_ext.c */
const struct page *ext_page(int i);
void ext_shown(const struct page *p);
extern const struct sfind set_index[];                          /* pg_ext.c */

ui_window *set_win;
int set_marks;
static ui_widget *q_w, *nav_w, *form_w, *b_keep, *b_undo;
static const struct page *now;
static char query[64];
static int nav_hot = -1, nav_focus, nav_sel;                    /* nav_sel: the hit the keyboard is on */
static struct { int on, left, theirs; uint64_t end; char what[160]; void (*undo)(void), (*keep)(void); } kp;

/* an account that is no administrator sees no system page, and no page another package brings (pg_accounts.c) */
int accounts_admin(void);
static int sys_page(const struct page *p)
{
    return p == &pg_displays || p == &pg_updates || p == &pg_storage || p == &pg_devices || p == &pg_printers || p == &pg_recovery || p == &pg_dev;
}
static int admin_now(void)                                      /* looked at again every 2 s: Accounts may change it */
{
    static int v = 1;
    static uint64_t t;
    uint64_t now = clock_ms();
    if (!t || now - t > 2000) { t = now; v = accounts_admin(); }
    return v;
}
/* the Simple desktop (docs/accounts.md): a short list of pages (text size and wallpaper, volume, brightness, network, their
 * password); an administrator has "All settings" at its end, which shows every page in this window */
static void pg_all_build(void);
static void pg_all_event(int id, int arg, int v);
static const struct page pg_all = { "allsettings", "All settings", G_INFO, "all settings more advanced", pg_all_build, pg_all_event, 0, 0 };
static const struct page *const simple_pages[] = { &pg_look, &pg_sound, &pg_display, &pg_net, &pg_accounts };
#define NSIMPLE ((int)(sizeof simple_pages / sizeof simple_pages[0]))
static int all_shown;
static int simple_now(void)                                     /* looked at again every 2 s */
{
    static int v;
    static uint64_t t;
    uint64_t now = clock_ms();
    if (!t || now - t > 2000) { struct sd_conf c; t = now; sd_load_current(&c, 0, 0); v = c.simple; }
    return v && !all_shown;
}
static int npages(void)
{
    if (simple_now()) return NSIMPLE + (admin_now() ? 1 : 0);
    if (admin_now()) return NOWN + ext_count();
    int n = 0;
    for (int i = 0; i < NOWN; i++) n += !sys_page(own[i]);
    return n;
}
static const struct page *page_at(int i)
{
    if (simple_now()) return i >= 0 && i < NSIMPLE ? simple_pages[i] : admin_now() ? &pg_all : simple_pages[0];
    if (admin_now()) return i < NOWN ? own[i] : ext_page(i - NOWN);
    for (int k = 0; k < NOWN; k++) if (!sys_page(own[k]) && !i--) return own[k];
    return own[0];
}

/* ------------------------------------------------------------ search */
static int word_in(const char *s, const char *w, size_t n)      /* w starts a word of s */
{
    int start = 1;
    for (; s && *s; s++) {
        if (start && !strncasecmp(s, w, n)) return 1;
        start = !k_isalnum((uint8_t)*s);
    }
    return 0;
}
static int hits(const char *q, const char *a, const char *b, const char *c)    /* every word of q is in one of them */
{
    while (*q) {
        while (*q == ' ') q++;
        const char *e = q;
        while (*e && *e != ' ') e++;
        if (e > q && !word_in(a, q, (size_t)(e - q)) && !word_in(b, q, (size_t)(e - q)) && !word_in(c, q, (size_t)(e - q))) return 0;
        q = e;
    }
    return 1;
}
static const struct page *by_id(const char *id)
{
    for (int i = 0; i < npages(); i++) if (!strcasecmp(page_at(i)->id, id)) return page_at(i);
    return 0;
}
int set_find(const char *q, int k, char *text, size_t cap, char *pg, size_t pcap, int *id)
{
    for (int i = 0; i < npages(); i++) {
        const struct page *p = page_at(i);
        if (!hits(q, p->name, p->words, 0) || k--) continue;
        strlcpy(text, p->name, cap);
        strlcpy(pg, p->id, pcap);
        *id = 0;
        return 1;
    }
    for (int i = 0; set_index[i].page; i++) {
        const struct page *p = by_id(set_index[i].page);
        if (!p || !hits(q, set_index[i].text, set_index[i].words, p->name) || k--) continue;
        strlcpy(text, set_index[i].text, cap);
        strlcpy(pg, p->id, pcap);
        *id = set_index[i].id;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ pages */
static void nav_marks(void)
{
    if (!set_marks) return;
    struct ui_rect r = ui_widget_rect(nav_w);
    int sx, sy;
    char t[96], pg[32];
    ui_canvas_scroll(nav_w, &sx, &sy);
    for (int i = 0, id; query[0] ? set_find(query, i, t, sizeof t, pg, sizeof pg, &id) : i < npages(); i++)
        klog(KLOG_INFO, "settings: nav %s %d,%d,%d,%d", query[0] ? pg : page_at(i)->id, r.x + 8, r.y + 4 + i * NAV_ROW - sy, NAVW, NAV_ROW - 2);
}
static int nav_count(void)
{
    if (!query[0]) return npages();
    char t[96], pg[32];
    int n = 0, id;
    while (n < 60 && set_find(query, n, t, sizeof t, pg, sizeof pg, &id)) n++;
    return n;
}
static void nav_changed(void)
{
    ui_canvas_set_extent(nav_w, SIDE, 8 + nav_count() * NAV_ROW);
    ui_canvas_invalidate(nav_w, 0, 0, -1, -1);
    nav_marks();
}
static void show(const struct page *p, int id);
static void pg_all_build(void)
{
    f_head("All settings");
    f_note("This account has the Simple desktop, so Settings shows only a few pages. Every page is here for an administrator.");
    f_button(1, 0, "Show every page", "Until this window is closed.", "Show");
}
static void pg_all_event(int id, int arg, int v)
{
    (void)arg; (void)v;
    if (id != 1) return;
    all_shown = 1;
    klog(KLOG_INFO, "settings: all pages (simple desktop)");
    nav_changed();
    show(own[0], 0);
}

static void show(const struct page *p, int id)
{
    if (!p) return;
    if (p != now) {
        if (now && now->enter) now->enter(0);
        now = p;
        ui_window_invalidate(set_win, 0, 0, -1, -1);
        ext_shown(p);
        if (p->enter) p->enter(1);
        ui_widget_show(form_w, !p->raw);                        /* a page of its own widgets covers the form's place */
        klog(KLOG_INFO, "settings: page %s", p->id);
        form_page(p);
        ui_canvas_invalidate(nav_w, 0, 0, -1, -1);
        ui_state_changed(set_win);
    }
    if (id) form_show(id);
}
/* a page by its name or one of its words; "page:row" goes to a row */
static const struct page *page_of(const char *name)
{
    char b[64];
    if (!name || !*name) return own[0];
    strlcpy(b, name, sizeof b);
    char *c = strchr(b, ':');
    if (c) *c = 0;
    const struct page *p = by_id(b);
    if (p) return p;
    for (int i = 0; i < npages(); i++) if (word_in(page_at(i)->words, b, strlen(b))) return page_at(i);
    return own[0];
}
static void nav_go(int i)
{
    char t[96], pg[32];
    int id;
    if (!query[0]) { if (i >= 0 && i < npages()) show(page_at(i), 0); return; }
    if (set_find(query, i, t, sizeof t, pg, sizeof pg, &id)) { nav_sel = i; show(by_id(pg), id); ui_canvas_invalidate(nav_w, 0, 0, -1, -1); }
}
static int nav_event(const struct ui_event *ev)
{
    int i;
    switch (ev->type) {
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        const struct font *f = ui_font(UI_FONT_BODY);
        ui_fill(g, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, ui_color_of(UI_C_SURFACE));
        int n = nav_count(), fh = ui_font_height(f);
        char t[96], pg[32];
        for (i = 0; i < n; i++) {
            int y = 4 + i * NAV_ROW, id = 0, on;
            const struct page *p;
            if (query[0]) { set_find(query, i, t, sizeof t, pg, sizeof pg, &id); p = by_id(pg); on = i == nav_sel; }
            else { p = page_at(i); strlcpy(t, p->name, sizeof t); on = p == now; }
            if (on) ui_fill_round(g, 8, y, NAVW, NAV_ROW - 2, 8, gfx_alpha(ui_color_of(UI_C_ACCENT), 90));
            else if (i == nav_hot && nav_w->hover) ui_fill_round(g, 8, y, NAVW, NAV_ROW - 2, 8, gfx_alpha(ui_color_of(UI_C_TEXT), 18));
            if (on && nav_focus) ui_frame_round(g, 8, y, NAVW, NAV_ROW - 2, 8, 2, ui_color_of(UI_C_ACCENT));
            glyph(g, p ? p->icon : G_EXT, 20, y + (NAV_ROW - 2 - 20) / 2, ui_color_of(on ? UI_C_TEXT : UI_C_TEXT_DIM));
            ui_text_box(g, f, (struct ui_rect){ 52, y + (NAV_ROW - 2 - fh) / 2, SIDE - 86, fh }, t, ui_color_of(UI_C_TEXT), UI_TEXT_ELLIPSIS);
        }
        if (!n) ui_text_box(g, ui_font(UI_FONT_SMALL), (struct ui_rect){ 20, 12, SIDE - 40, 60 }, "Nothing here has these words.", ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        return 1;
    }
    case UI_EV_FOCUS: nav_focus = 1; ui_canvas_invalidate(nav_w, 0, 0, -1, -1); return 1;
    case UI_EV_BLUR: nav_focus = 0; ui_canvas_invalidate(nav_w, 0, 0, -1, -1); return 1;
    case UI_EV_MOUSE_MOVE: case UI_EV_MOUSE_DOWN:
        i = ev->mouse.y >= 4 ? (ev->mouse.y - 4) / NAV_ROW : -1;
        if (i >= nav_count()) i = -1;
        if (i != nav_hot) { nav_hot = i; ui_canvas_invalidate(nav_w, 0, 0, -1, -1); }
        ui_window_set_cursor(set_win, UI_CURSOR_ARROW);
        if (ev->type == UI_EV_MOUSE_DOWN && i >= 0) nav_go(i);
        return 1;
    case UI_EV_MOUSE_LEAVE: nav_hot = -1; ui_canvas_invalidate(nav_w, 0, 0, -1, -1); return 1;
    case UI_EV_KEY: {
        if (!ev->key.down || (ev->key.code != KEY_UP && ev->key.code != KEY_DOWN && ev->key.code != KEY_ENTER)) return 0;
        int at = nav_sel, d = ev->key.code == KEY_UP ? -1 : ev->key.code == KEY_DOWN ? 1 : 0;
        if (!query[0]) for (i = 0; i < npages(); i++) if (page_at(i) == now) at = i;
        if (at + d < 0 || at + d >= nav_count()) return 1;
        nav_go(at + d);
        int sx, sy, vw, vh, y = 4 + (at + d) * NAV_ROW;
        ui_canvas_scroll(nav_w, &sx, &sy);
        ui_canvas_size(nav_w, &vw, &vh);
        if (y < sy) ui_canvas_scroll_to(nav_w, 0, y - 4);
        else if (y + NAV_ROW > sy + vh) ui_canvas_scroll_to(nav_w, 0, y + NAV_ROW - vh);
        return 1;
    }
    }
    return 0;
}

/* ------------------------------------------------------------ "Keep this?" */
static void place(void)
{
    int w, h, top = kp.on ? KEEP_H : 0;
    ui_window_size(set_win, &w, &h);
    ui_widget_move(form_w, SIDE, top, w - SIDE, h - top);
    ui_widget_show(b_keep, kp.on);
    ui_widget_show(b_undo, kp.on);
    ui_widget_move(b_undo, w - 118, 14, 100, 34);
    ui_widget_move(b_keep, w - 228, 14, 100, 34);
    ui_window_invalidate(set_win, 0, 0, -1, -1);
}
static void keep_over(int keep)
{
    if (!kp.on) return;
    void (*fn)(void) = keep ? kp.keep : kp.undo;
    kp.on = 0;
    klog(KLOG_INFO, "settings: change %s", keep ? "kept" : "taken back");
    if (fn) fn();
    place();
    form_refresh();
}
void set_keep(const char *what, void (*undo)(void), void (*keep)(void))
{
    strlcpy(kp.what, what, sizeof kp.what);
    kp.undo = undo;
    kp.keep = keep;
    kp.on = 1;
    kp.theirs = 0;
    kp.left = 15;
    kp.end = clock_ms() + 15000;
    klog(KLOG_INFO, "settings: change waits for Keep (15 s)");
    place();
    ui_widget_focus(b_keep);
}
void set_keep_left(int s)
{
    if (!kp.on) return;
    kp.theirs = 1;
    kp.left = s;
    if (s <= 0) { kp.undo = 0; keep_over(0); }
    else ui_window_invalidate(set_win, SIDE, 0, -1, KEEP_H);
}

/* ------------------------------------------------------------ the window */
static void goto_arg(const char *arg)
{
    const char *c = arg ? strchr(arg, ':') : 0;
    if (query[0]) { query[0] = 0; ui_widget_set_text(q_w, ""); nav_changed(); }
    show(page_of(arg), c ? (int)kstrtol(c + 1, 0, 10) : 0);
}
void set_open(const char *arg) { goto_arg(arg); }
static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_SAVE_STATE) {          /* Settings itself is updated and starts again: in the same window, on the same page */
        if (now) dv_write(ev->state.fd, now->id, strlen(now->id));
        return now != 0;
    }
    if (ev->type == UI_EV_RESTORE_STATE) {
        char b[64];
        long n = dv_read(ev->state.fd, b, sizeof b - 1);
        if (n > 0) { b[n] = 0; show(by_id(b), 0); }              /* a page that is gone: it stays where it is */
        return 1;
    }
    if (now && now->raw && ev->type != UI_EV_DESTROY && now->raw(ev)) return 1;
    switch (ev->type) {
    case UI_EV_OPEN: ui_window_focus(set_win); if (ev->open.arg && ev->open.arg[0]) goto_arg(ev->open.arg); return 1;
    case UI_EV_CLOSE: if (kp.on) keep_over(0); return 0;        /* nobody said Keep */
    case UI_EV_DESTROY: if (now && now->enter) now->enter(0); now = 0; set_win = 0; ui_quit(); return 1;
    case UI_EV_THEME: ui_window_invalidate(set_win, 0, 0, -1, -1); return 1;
    case UI_EV_RESIZE: if (form_w) { place(); form_refresh(); } return 1;
    case UI_EV_TIMER:
        if (kp.on && !kp.theirs) {
            uint64_t t = clock_ms();
            if (t >= kp.end) keep_over(0);
            else { kp.left = (int)((kp.end - t + 999) / 1000); ui_window_invalidate(set_win, SIDE, 0, -1, KEEP_H); }
        }
        form_refresh();
        return 1;
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        int w, h;
        ui_window_size(set_win, &w, &h);
        ui_fill(g, 0, 0, SIDE, NAV_Y, ui_color_of(UI_C_SURFACE));
        gfx_ring(g, 2 * 21, 2 * 30, 2 * 6, 4, ui_color_of(UI_C_TEXT_DIM));       /* the magnifying glass before the search */
        for (int i = 0; i < 6; i++) ui_fill(g, 25 + i, 34 + i, 2, 2, ui_color_of(UI_C_TEXT_DIM));
        if (kp.on) {
            char b[240];
            ui_fill(g, SIDE, 0, w - SIDE, KEEP_H, ui_color_of(UI_C_RAISED));
            ksnprintf(b, sizeof b, "%s Without an answer it goes back in %d s.", kp.what, kp.left);
            ui_text_box(g, ui_font(UI_FONT_BODY), (struct ui_rect){ SIDE + 24, 12, w - SIDE - 270, 44 }, b, ui_color_of(UI_C_TEXT), UI_TEXT_WRAP);
        }
        return 0;
    }
    case UI_EV_KEY:
        if (ev->key.down && ev->key.code == KEY_F && (ev->key.mods & MOD_CTRL)) { ui_widget_focus(q_w); ui_textfield_select_all(q_w); return 1; }
        if (ev->key.down && ev->key.code == KEY_ESC && query[0]) { query[0] = 0; ui_widget_set_text(q_w, ""); nav_changed(); return 1; }
        if (ev->key.down && ev->key.code == KEY_DOWN) { ui_widget_focus(nav_w); return 1; }      /* from the search field */
        return 0;
    case UI_EV_CHANGED:
        if (ev->command.id == C_QUERY) { ui_widget_text(q_w, query, sizeof query); nav_sel = 0; ui_canvas_scroll_to(nav_w, 0, 0); nav_changed(); return 1; }
        return 0;
    case UI_EV_COMMAND:
        if (ev->command.id == C_QUERY) { if (query[0]) nav_go(0); return 1; }
        if (ev->command.id == C_KEEP || ev->command.id == C_UNDO) { keep_over(ev->command.id == C_KEEP); return 1; }
        if (lib_command(ev)) return 1;
        if (ev->command.id >= CMD_MENU && ev->command.id < CMD_MENU + 64) { form_menu(ev->command.id); return 1; }
        if (now && now->event && ev->command.text && ev->command.value >= 0) { now->event(-ev->command.id, 0, 0); return 1; }
        return 0;
    }
    return 0;
}

/* dv-settings --text-size PCT: the display size of the account on the screen (else the computer's), as Home's Larger does; no window.  The Help
 * chat's text_size action (apps/actions) runs it */
static int text_size(const char *v)
{
    int pct = (int)kstrtol(v, 0, 10);
    if (pct < 100 || pct > 200) return 2;
    int rc = acct_scale_set_current(pct);
    if (rc == -ENOENT) rc = ui_scale_write(acct_scale_fix(pct));
    klog(KLOG_INFO, "settings: text size %d (%d)", acct_scale_fix(pct), rc);
    return rc ? 1 : 0;
}

/* dv-settings --icon-add HOME "LABEL|web|https://..." | "LABEL|app|ID", --icon-remove HOME LABEL: an icon on that account's usual desktop (its
 * desktop.conf icon= lines; dv-shell sees the change within a second).  The Help chat's put_on_desktop and take_off_desktop run it (apps/actions);
 * HOME must be an account's home.  The first icon of an account takes the six usual ones along, so that they stay.  Logs no name and no address. */
static int icon_there(const char *id, char *out, size_t cap)
{
    char f[120];
    struct vfs_stat st;
    ksnprintf(f, sizeof f, "/usr/share/applications/%s.desktop", id);
    if (vfs_stat(f, &st)) return 0;
    strlcpy(out, id, cap);
    return 1;
}
static void first_icons(struct sd_conf *c)
{
    /* the third is the web browser, as dv-shell shows it: the account's browser= list, then Chrome, Firefox (DeviOS's own Browser
     * only in the web edition; sd_browser) */
    char web[48] = "";
    if (!sd_browser(c, icon_there, web, sizeof web)) web[0] = 0;
    const char *const ids[] = { "files", "terminal", web, "editor", "settings", "update" };
    for (int i = 0; i < 6 && c->nicons < SD_ICONS; i++) {
        char f[120], *d = 0;
        const char *n;
        size_t len = 0;
        if (!ids[i][0]) continue;
        ksnprintf(f, sizeof f, "/usr/share/applications/%s.desktop", ids[i]);
        if (vfs_read_all(f, (void **)&d, &len, 16384) || !d) continue;
        struct sd_tile *t = &c->ic[c->nicons];
        memset(t, 0, sizeof *t);
        strlcpy(t->label, ids[i], sizeof t->label);
        n = !strncmp(d, "Name=", 5) ? d + 5 : strstr(d, "\nName=") ? strstr(d, "\nName=") + 6 : 0;
        if (n) {
            size_t k = 0;
            while (n[k] && n[k] != '\n' && n[k] != '\r' && k < sizeof t->label - 1) k++;
            if (k) { memcpy(t->label, n, k); t->label[k] = 0; }
        }
        kmfree(d);
        t->kind = SDT_APP;
        strlcpy(t->target, ids[i], sizeof t->target);
        c->nicons++;
    }
}
static int desktop_icon(int add, const char *home, const char *v)
{
    struct acct all[ACCT_MAX];
    int n = acct_load(all, ACCT_MAX), mine = 0;
    for (int i = 0; i < n; i++) mine |= !strcmp(all[i].home, home);
    if (!mine) return 2;
    struct sd_conf c;
    sd_load_home(home, &c);
    char label[SD_LABEL];
    struct sd_tile t;
    if (add) {
        if (sd_tile_parse(v, &t) || t.kind == SDT_HELP || (t.kind == SDT_WEB && strncasecmp(t.target, "https://", 8))) return 2;
        strlcpy(label, t.label, sizeof label);
        if (!c.nicons) first_icons(&c);
    } else strlcpy(label, v, sizeof label);
    int k = 0, was = c.nicons;
    for (int i = 0; i < c.nicons; i++) if (strcasecmp(c.ic[i].label, label)) c.ic[k++] = c.ic[i];      /* one of that name: it goes, or is replaced */
    c.nicons = k;
    if (!add && k == was) return 4;
    if (add) {
        if (c.nicons >= SD_ICONS) return 3;
        c.ic[c.nicons++] = t;
    }
    int rc = sd_save_home(home, &c);
    klog(KLOG_INFO, "settings: desktop icon %s, %d icons (%d)", add ? "put on" : "taken off", c.nicons, rc);
    return rc ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--text-size")) return text_size(argv[2]);
    if (argc == 4 && (!strcmp(argv[1], "--icon-add") || !strcmp(argv[1], "--icon-remove"))) return desktop_icon(argv[1][7] == 'a', argv[2], argv[3]);
    if (ui_init(argc, argv, "settings")) return 1;
    set_marks = (int)kcmdline_int("settings.marks", 0);
    int sw = 0, sh = 0, w = 1000, h = 660;
    ui_screen_size(&sw, &sh);
    if (sw > 0 && w > sw - 20) w = sw - 20;
    if (sh > 0 && h > sh - 100) h = sh - 100;                   /* 1366x768: the title bar and the taskbar stay in view */
    struct ui_window_desc d = { .title = "Settings", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = w, .h = h, .min_w = 760, .min_h = 420,
                                .flags = UI_WIN_RESIZABLE, .icon = UI_ICON_SETTINGS, .on_event = on_event };
    char was[4];
    int old = ui_restore_pending() && ui_restore_peek(was, sizeof was) < 0;     /* an update came, and the Settings before it was too old to say its page */
    set_win = ui_window_open(&d);
    if (!set_win) return 1;
    q_w = ui_textfield(set_win, 40, 15, SIDE - 54, 34, "", C_QUERY);
    nav_w = ui_canvas(set_win, 0, NAV_Y, SIDE, h - NAV_Y, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, nav_event, 0);
    ui_widget_set_anchor(nav_w, UI_ANCHOR_LEFT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    b_keep = ui_button(set_win, w - 228, 14, 100, 34, "Keep", C_KEEP);
    b_undo = ui_button(set_win, w - 118, 14, 100, 34, "Go back", C_UNDO);
    ui_widget_show(b_keep, 0);
    ui_widget_show(b_undo, 0);
    form_w = form_new(set_win, SIDE, 0, w - SIDE, h);
    nav_changed();
    const char *arg = argc > 1 ? argv[1] : old ? "updates" : 0, *c = arg ? strchr(arg, ':') : 0;
    const struct page *p = page_of(arg);
    klog(KLOG_INFO, "settings: open %s", p->id);
    show(p, c ? (int)kstrtol(c + 1, 0, 10) : 0);
    ui_widget_focus(nav_w);
    ui_timer_start(set_win, T_SEC, 1000, 1);
    return ui_run();
}

/* ------------------------------------------------------------ the small drawings at the side, 20 x 20 */
void glyph(ui_gc *g, int ic, int x, int y, ui_color c)
{
    int X = 2 * x, Y = 2 * y;
#define BOX(a, b, w, h, r) ui_frame_round(g, x + (a), y + (b), w, h, r, 2, c)
#define BAR(a, b, w, h) ui_fill_round(g, x + (a), y + (b), w, h, 1, c)
#define DOT(a, b, r2) gfx_circle(g, X + (a), Y + (b), r2, c)
#define RING(a, b, r2) gfx_ring(g, X + (a), Y + (b), r2, 4, c)
    switch (ic) {
    case G_LOOK: RING(20, 20, 18); DOT(13, 15, 4); DOT(22, 11, 4); DOT(29, 18, 4); break;
    case G_SCREEN: BOX(1, 3, 18, 12, 2); BAR(6, 17, 8, 2); break;
    case G_SOUND: BAR(2, 7, 4, 6); for (int i = 0; i < 5; i++) ui_fill(g, x + 6 + i, y + 7 - i, 1, 6 + 2 * i, c); BAR(13, 7, 2, 6); BAR(17, 4, 2, 12); break;
    case G_NET: BAR(2, 13, 3, 5); BAR(7, 9, 3, 9); BAR(12, 5, 3, 13); BAR(17, 1, 2, 17); break;
    case G_POWER: for (int i = 0; i < 9; i++) { ui_fill(g, x + 11 - i / 2, y + 1 + i, 3, 1, c); ui_fill(g, x + 10 - i / 2, y + 10 + i, 3, 1, c); } BAR(6, 9, 9, 2); break;
    case G_INPUT: BOX(1, 5, 18, 11, 2); BAR(5, 8, 2, 2); BAR(9, 8, 2, 2); BAR(13, 8, 2, 2); BAR(6, 12, 8, 2); break;
    case G_CLOCK: RING(20, 20, 18); BAR(9, 5, 2, 6); BAR(9, 9, 6, 2); break;
    case G_LOCK: BOX(6, 1, 8, 11, 4); ui_fill_round(g, x + 3, y + 9, 14, 10, 2, c); break;
    case G_PROGS: BOX(1, 1, 8, 8, 2); BOX(11, 1, 8, 8, 2); BOX(1, 11, 8, 8, 2); BOX(11, 11, 8, 8, 2); break;
    case G_UPDATE: BAR(9, 1, 2, 11); for (int i = 0; i < 5; i++) ui_fill(g, x + 5 + i, y + 8 + i, 10 - 2 * i, 1, c); BAR(2, 16, 16, 2); break;
    case G_DISK: BOX(2, 2, 16, 16, 3); BAR(5, 12, 7, 2); DOT(29, 26, 3); break;
    case G_CHIP: BOX(4, 4, 12, 12, 2); for (int i = 0; i < 3; i++) { BAR(6 + 3 * i, 1, 2, 3); BAR(6 + 3 * i, 16, 2, 3); BAR(1, 6 + 3 * i, 3, 2); BAR(16, 6 + 3 * i, 3, 2); } break;
    case G_REMOTE: BOX(1, 2, 13, 10, 2); BOX(8, 9, 11, 9, 2); break;
    case G_RECOVER: RING(20, 20, 18); RING(20, 20, 8); break;
    case G_DEV: for (int i = 0; i < 5; i++) { ui_fill(g, x + 6 - i, y + 5 + i, 2, 1, c); ui_fill(g, x + 2 + i, y + 10 + i, 2, 1, c); ui_fill(g, x + 12 + i, y + 5 + i, 2, 1, c); ui_fill(g, x + 16 - i, y + 10 + i, 2, 1, c); } break;
    case G_INFO: RING(20, 20, 18); DOT(20, 11, 3); BAR(9, 8, 2, 7); break;
    case G_USERS: DOT(20, 11, 9); ui_fill_round(g, x + 3, y + 11, 14, 8, 5, c); break;
    case G_PRINT: BOX(5, 1, 10, 6, 1); BOX(1, 6, 18, 8, 2); BAR(5, 12, 10, 7); break;
    default: BOX(3, 3, 14, 14, 3); DOT(20, 20, 4);
    }
#undef BOX
#undef BAR
#undef DOT
#undef RING
}
