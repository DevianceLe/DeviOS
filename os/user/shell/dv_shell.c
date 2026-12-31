/* dv_shell.c -- dv-shell, the DeviOS desktop shell in ring 3 (the
 * userspace shell.
 *
 * The kernel starts it at boot when the command line says shell=userspace
 * (app id "dvshell", a session-managed app: a crash relaunches it, an update
 * of its package restarts it in place).  It talks to the kernel over
 * /dev/shell: the kernel tells it the screen, the theme, the apps, the
 * windows, the tray's state and the addon widgets, and forwards the pointer
 * and keys that land on its layers; it draws the desktop, the taskbar and the
 * Start menu into layers the kernel composites (until stage 3 moves the
 * compositor here), and asks the kernel to launch apps, focus windows, open
 * menus and power off.
 *
 * This file: main, the connection and its mirrors, and the toolkit's backend
 * (the lib/ui toolkit built -DUI_BACKEND_WAYLAND, as in libdvui, with
 * this file in place of libdvui's Wayland backend: a layer is a /dev/shell
 * layer mapped into this process).
 *
 * dv-shell --fb (shell.fb=1 on the command line): the stage-1 check of /dev/fb and /dev/input: takes the screen
 * and the input, draws a blank desktop and a pointer itself, Esc gives both
 * back and exits.
 *
 * Autostart: once per boot, a moment after the shell is up, every app whose desktop file says
 * X-DeviOS-Autostart=true (/usr/share/applications/<id>.desktop) is launched unless it already runs (its widget or
 * a window is there): "shell: autostart <id>".  /tmp (a tmpfs every boot) holds the once-per-boot mark.  A dv-shell
 * that starts later (an update, a crash) starts again what is gone of these (Software closes the chat with the open
 * programs to finish an update), but not what only Settings lets start by itself.
 *
 * Only a terminal: with a file /var/lib/devios/terminal-only there is no desktop.  The shell draws nothing (no taskbar,
 * no Start menu, no wallpaper) and keeps one Terminal open, which fills the screen (user/term/term.c looks for the
 * same file; there, because an update takes away what a package does not name elsewhere); when its shell ends, a new
 * one comes: "shell: only a terminal", "shell: a terminal (N)".  This
 * start's log goes to /var/log/boot.log, the one of the start before is boot.1.log.
 *
 * Markers: "shell: up as pid N", the kernel's "shell: desktop up ..." when
 * the first frame is drawn, plus kernel/taskbar.c's own ("taskbar: ...",
 * "start: ...", "ui: menu \"Start\" ...") so the desktop tests work on both. */
#include "sh.h"
#include "../login/accounts.h"     /* each account's programs at sign-in */
#include "../login/login_auth.h"   /* LA_WAIT */
#include "utf8cut.h"                /* window titles cut at a character */

#define EVBUF (1024 * 1024)
#define PENDING_MAX (2 * 1024 * 1024)

struct sh_app sh_apps[64];
int sh_napps;
struct sh_win sh_wins[32];
int sh_nwins;
struct sh_widget sh_widgets[8];
int sh_nwidgets;
struct sh_tray sh_tray;
int sh_scr_w = 1920, sh_scr_h = 1080, sh_work_h = 1080 - UI_TB_H;
int sh_tb_h = UI_TB_H;
/* scaling: the screen as the kernel said it (screen pixels), and the last window list as it came (made logical again
 * when the scale changes) */
static int scr_pw = 1920, scr_ph = 1080, work_ph = 1080 - UI_TB_H;
static uint8_t wins_raw[4 + 32 * SH_WIN_REC];
static uint32_t wins_raw_len;

static int shfd = -1, sessfd = -1;
static uint8_t *evbuf;
static uint8_t *pend;                  /* events read while waiting for a layer */
static uint32_t npend;
static int got_screen, got_theme, shell_up;          /* shell_up: the taskbar and the desktop are made (a new size makes them again) */
static int ptr_x, ptr_y;
static uint64_t last_paint;

int ui_launching_app;
int ui_anim_scale = 1;
uint32_t *wm_wallpaper;
int wm_compose_us_last;
uint64_t wm_idle_us;
int wm_build_requested;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* ------------------------------------------------------------------ scaling: logical <-> screen pixels */
int sh_lceil(int p)
{
    int s = gfx_draw_pct;
    if (s == 100) return p;
    return p >= 0 ? (int)(((int64_t)p * 100 + s - 1) / s) : -(int)(((int64_t)-p * 100) / s);
}

static int px_len(int v, int len)                  /* the screen length of [v, v + len) */
{
    if (gfx_draw_pct == 100 || len <= 0) return len;
    int n = gfx_px(v + len) - gfx_px(v);
    return n > 0 ? n : 1;
}

/* the logical screen: every edge reaches the real one (sizes rounded up); the work area ends where dv-compositor's does
 * (its taskbar is UI_SPX(UI_TB_H) high) or a pixel above, and the taskbar fills the rest to the foot */
static void screen_logical(void)
{
    if (gfx_draw_pct == 100) {
        sh_scr_w = scr_pw; sh_scr_h = scr_ph; sh_work_h = work_ph; sh_tb_h = UI_TB_H;
        return;
    }
    sh_scr_w = sh_lceil(scr_pw);
    sh_scr_h = sh_lceil(scr_ph);
    sh_work_h = gfx_lx(scr_ph - UI_TB_H * gfx_draw_pct / 100);
    sh_tb_h = sh_scr_h - sh_work_h;
}

/* ------------------------------------------------------------------ requests */
static void write_all(int fd, const uint8_t *b, size_t n)
{
    while (n) {
        long r = dv_write(fd, b, n);
        if (r <= 0) { klog(KLOG_ERR, "dv-shell: /dev/shell write: %ld", r); dv_exit_group(0); }
        b += r;
        n -= (size_t)r;
    }
}

void sh_request(uint32_t op, const void *p, uint32_t len)
{
    static uint8_t b[8 + 8192];
    if (shfd < 0 || len > 8192) return;
    wr32(b, op);
    wr32(b + 4, len);
    if (len) memcpy(b + 8, p, len);
    write_all(shfd, b, 8 + len);
}

void sh_simple(uint32_t op, uint32_t v)
{
    uint8_t b[4];
    wr32(b, v);
    sh_request(op, b, 4);
}

void ui_mk(const char *fmt, ...)
{
    static const char tm[] = "ui: menu \"" SH_TRAY_MENU "\" \"", ti[] = "ui: menuitem \"" SH_TRAY_MENU "\" \"";
    char b[UI_MKR_MAX + 2];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b - 1, fmt, ap);
    __builtin_va_end(ap);
    if (!strncmp(b, tm, sizeof tm - 1) || !strncmp(b, ti, sizeof ti - 1)) {    /* a program's tray menu: its words stay out, the place stays */
        const char *e = strrchr(b, '"');
        char c[UI_MKR_MAX + 2];
        int k = !strncmp(b, ti, sizeof ti - 1) ? (int)sizeof ti - 1 : (int)sizeof tm - 1;
        ksnprintf(c, sizeof c, "%.*s(a program's entry)%s", k, b, e && e >= b + k ? e : "\"");
        strlcpy(b, c, sizeof b);
    }
    if (shfd >= 0) sh_request(SHQ_LOG, b, (uint32_t)strlen(b) + 1);
    else klog(KLOG_INFO, "%s", b);
}

void sh_launch(const char *id, const char *arg)
{
    uint8_t b[308];
    memset(b, 0, sizeof b);
    strlcpy((char *)b, id ? id : "", 48);
    strlcpy((char *)b + 48, arg ? arg : "", 256);
    wr32(b + 304, arg != 0);
    sh_request(SHQ_LAUNCH, b, sizeof b);
}

void sh_activate(uint32_t win, int how)
{
    uint8_t b[8];
    wr32(b, win);
    wr32(b + 4, (uint32_t)how);
    sh_request(SHQ_ACTIVATE, b, sizeof b);
}

void sh_buttons(const struct sh_btnrec *r, int n)
{
    static uint8_t b[4 + 48 * 24];
    if (n > 48) n = 48;
    wr32(b, (uint32_t)n);
    for (int i = 0; i < n; i++) {
        uint8_t *e = b + 4 + i * 24;
        wr32(e, r[i].kind);
        wr32(e + 4, r[i].key);
        wr32(e + 8, (uint32_t)gfx_px(r[i].x));
        wr32(e + 12, (uint32_t)gfx_px(r[i].y));
        wr32(e + 16, (uint32_t)px_len(r[i].x, r[i].w));
        wr32(e + 20, (uint32_t)px_len(r[i].y, r[i].h));
    }
    sh_request(SHQ_BUTTONS, b, 4 + (uint32_t)n * 24);
}

/* menus: the toolkit's own (ring 3); while one is open it holds the pointer and the keys (wm_grab_sync) */
/* multimon-taskbar: a menu that opens on another monitor than the primary (a taskbar's there, a window's) stays on that monitor: the
 * toolkit keeps a menu inside wm_screen_w() and wm_work_h(), which are that monitor's right edge and work area's foot meanwhile */
static int mn_r, mn_b;
void sh_menu_popup(int x, int y, const struct ui_menu_item *items, int n, const char *title, sh_menu_cb cb, void *arg,
                   int min_w)
{
    struct ui_rect r;
    tile_work_at(x, y, &r);
    if (r.x > 0 || r.y > 0) { mn_r = r.x + r.w; mn_b = r.y + r.h; }     /* the primary is the one at 0,0 */
    ui_menu_popup_cb(x, y, items, n, title, cb, arg, min_w);
    mn_r = mn_b = 0;
}

/* ------------------------------------------------------------------ the mirrors */
const struct sh_app *sh_app_get(int i) { return i >= 0 && i < sh_napps ? &sh_apps[i] : 0; }
int sh_app_listed(const struct sh_app *a) { return a && (a->flags & SH_APP_LISTED); }

int sh_app_is_chrome(const struct sh_app *a)
{
    return a && (a->flags & SH_APP_MANIFEST) && strstr(a->id, "chrome");
}

/* the app pictures DeviOS draws itself in the icon set's teal (data/usr/share/icons/hicolor): its theme icon's name */
static const char *own_art(const struct sh_app *a)
{
    static const char *const names[] = { "tasks", "solitaire", "gltest", "dvmixer", "virtual-machines", 0 };
    if (!strncmp(a->id, "devibuilder", 11) || !strcmp(a->id, "my-devibuilder")) return "devibuilder";
    for (int i = 0; names[i]; i++) if (!strcmp(a->id, names[i])) return names[i];
    return 0;
}

void sh_app_icon(ui_gc *g, const struct sh_app *a, int size, int x, int y)
{
    if (sh_app_is_chrome(a)) { sh_style_icon(g, SI_GLOBE, size, x, y); return; }   /* DeviOS's own picture for it */
    const char *own = ui_icons_accent_on() && a->id[0] ? own_art(a) : 0;
    if (own) {                                       /* another accent than teal: DeviOS's own picture in it */
        struct sh_app *m = (struct sh_app *)a;
        if (!m->own_icon) { int ic = ui_app_theme_icon(own); if (ic > 0) ui_icon_follow_accent(ic); m->own_icon = ic > 0 ? ic : -1; }
        if (m->own_icon > 0) { ui_icon(g, m->own_icon, size, x, y); return; }
    }
    if (gfx_draw_pct != 100 && size * gfx_draw_pct / 100 > 48 && a->id[0]) {   /* scaling: past 48 real pixels, a larger source */
        struct sh_app *m = (struct sh_app *)a;
        if (!m->hi_icon) { int ic = ui_app_theme_icon(a->id); m->hi_icon = ic > 0 ? ic : -1; }
        if (m->hi_icon > 0) { ui_icon(g, m->hi_icon, size, x, y); return; }
    }
    const struct image *img = size <= 24 && a->i24.w ? &a->i24 : a->i48.w ? &a->i48 : 0;
    if (img) { ui_image_scaled(g, x, y, size, size, img); return; }
    ui_icon(g, a->icon > 0 ? a->icon : UI_ICON_PROGRAM, size, x, y);
}

/* A window's program, for its picture: dv-compositor names it; a dialog without one has its owner's */
const struct sh_app *sh_win_app(const struct sh_win *w)
{
    if (w->app_tag) return sh_app_get(w->app_tag - 1);
    for (int i = 0; w->owner && i < sh_nwins; i++)
        if (sh_wins[i].id == w->owner && sh_wins[i].app_tag) return sh_app_get(sh_wins[i].app_tag - 1);
    return 0;
}

/* wm.c's, for the restarting apps' buttons */
void sh_spinner(ui_gc *g, int cx, int cy, int r, ui_color c)
{
    static const int ux[8] = { 0, 181, 256, 181, 0, -181, -256, -181 };
    static const int uy[8] = { -256, -181, 0, 181, 256, 181, 0, -181 };
    int phase = (int)(wm_now() / 90 % 8);
    int dot = r / 4 + 1;
    for (int i = 0; i < 8; i++) {
        int age = (phase - i + 8) % 8;
        int a = 255 - age * 28;
        int x2 = cx * 2 + ux[i] * r * 2 / 256, y2 = cy * 2 + uy[i] * r * 2 / 256;
        gfx_circle(g, x2, y2, dot * 2, gfx_alpha(c, a));
    }
}

static void img_set(struct image *im, const uint8_t *px, uint32_t w, uint32_t h)
{
    kmfree(im->px);
    memset(im, 0, sizeof *im);
    if (!w || !h || w > 64 || h > 64) return;
    im->px = kmalloc((size_t)w * h * 4);
    if (!im->px) return;
    memcpy(im->px, px, (size_t)w * h * 4);
    im->w = (int)w;
    im->h = (int)h;
    im->stride = (int)w;
    im->has_alpha = 1;
}

static void ev_app(const uint8_t *p, uint32_t len)
{
    if (len < 176) return;
    uint32_t i = rd32(p), n = rd32(p + 4);
    if (i >= 64) return;
    struct sh_app *a = &sh_apps[i];
    a->flags = rd32(p + 8);
    a->icon = (int)rd32(p + 12);
    if (strncmp(a->id, (const char *)p + 16, sizeof a->id - 1)) a->hi_icon = a->own_icon = 0;
    strlcpy(a->id, (const char *)p + 16, sizeof a->id);
    strlcpy(a->name, (const char *)p + 64, sizeof a->name);
    strlcpy(a->cat, (const char *)p + 128, sizeof a->cat);
    uint32_t w48 = rd32(p + 160), h48 = rd32(p + 164), w24 = rd32(p + 168), h24 = rd32(p + 172);
    uint32_t s48 = w48 * h48 * 4, s24 = w24 * h24 * 4;
    if (len < 176 + s48 + s24) return;
    img_set(&a->i48, p + 176, w48, h48);
    img_set(&a->i24, p + 176 + s48, w24, h24);
    /* a core without picture decoders sends a theme icon's name instead of
     * its pixels: look it up here (Icon=, else the app id), with the shell's own decoders */
    if (!w48 && !w24 && len >= 176 + s48 + s24 + 64 && p[176 + s48 + s24]) {
        char nm[64];
        strlcpy(nm, (const char *)p + 176 + s48 + s24, sizeof nm);
        int ic = ui_app_theme_icon(nm);
        if (!ic && strcmp(nm, a->id)) ic = ui_app_theme_icon(a->id);
        if (ic) a->icon = ic;
    }
    sh_napps = n < 64 ? (int)n : 64;
    tb_dirty();
    if (i + 1 == n) desk_repaint();
}

static void ev_wins(const uint8_t *p, uint32_t len)
{
    uint32_t n = len >= 4 ? rd32(p) : 0;
    if (n > 32) n = 32;
    if (len < 4 + n * SH_WIN_REC) return;
    if (p != wins_raw) { wins_raw_len = 4 + n * SH_WIN_REC; memcpy(wins_raw, p, wins_raw_len); }
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = p + 4 + i * SH_WIN_REC;
        struct sh_win *w = &sh_wins[i];
        w->id = rd32(e);
        w->app_tag = (int)rd32(e + 4);
        w->flags = rd32(e + 8);
        w->icon = (int)rd32(e + 12);
        w->state = rd32(e + 16);
        char t[65];                                     /* the record's 64 bytes; a title an older part cut inside a */
        memcpy(t, e + 20, 64);                          /* character loses that piece (utf8cut.h) */
        t[64] = 0;
        utf8_cpy(w->title, t, sizeof w->title);
        w->x = gfx_lx((int)rd32(e + 84));
        w->y = gfx_lx((int)rd32(e + 88));
        w->pcw = (int)rd32(e + 92);
        w->cw = gfx_lx(w->pcw);
        w->ch = gfx_lx((int)rd32(e + 96));
        w->top = gfx_lx((int)rd32(e + 100));
        w->z = (int)rd32(e + 104);
        w->mb_h = gfx_lx((int)rd32(e + 108));
        w->owner = rd32(e + 112);
        w->deco_rev = rd32(e + 116);
        w->min_w = sh_lceil((int)rd32(e + 120));
        w->min_h = sh_lceil((int)rd32(e + 124));
    }
    sh_nwins = (int)n;
    tb_dirty();
    wm_ev_wins();
}

static void ev_widgets(const uint8_t *p, uint32_t len)
{
    uint32_t n = len >= 4 ? rd32(p) : 0;
    if (n > 8) n = 8;
    if (len < 4 + n * 112) return;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = p + 4 + i * 112;
        strlcpy(sh_widgets[i].app, (const char *)e, 48);
        strlcpy(sh_widgets[i].icon, (const char *)e + 48, 16);
        strlcpy(sh_widgets[i].label, (const char *)e + 64, 48);
    }
    if ((int)n != sh_nwidgets) tb_dirty();
    sh_nwidgets = (int)n;
    tb_dirty();
}

static void ev_mouse(const uint8_t *p, uint32_t len)
{
    if (len < 40) return;
    uint32_t id = rd32(p);
    int lx = (int)rd32(p + 4), sx = gfx_lx((int)rd32(p + 12)), sy = gfx_lx((int)rd32(p + 16));
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = INPUT_MOUSE;
    ev.mouse.x = sx;
    ev.mouse.y = sy;
    ev.mouse.buttons = (uint8_t)rd32(p + 20);
    ev.mouse.changed = (uint8_t)rd32(p + 24);
    ev.mouse.wheel = (int8_t)rd32(p + 28);
    int clicks = (int)rd32(p + 32);
    ptr_x = sx;
    ptr_y = sy;
    if (ui_menu_open_any() && ui_menu_route_mouse(&ev, sx, sy)) return;   /* a menu holds the pointer */
    if (!tb_is_layer(id) && nh_mouse(id, &ev, sx, sy, lx == -1)) return;   /* the list of past
                                                                              notifications (sh_note.c); the taskbar's own clicks close it */
    if (id && note_mouse(id, &ev, sx, sy, lx == -1)) return;               /* a toast's buttons */
    if (qs_is_open() && qs_mouse(&ev, sx, sy, id)) return;                 /* the volume and brightness popups */
    if (sm_holds()) { if (lx != -1 || !id) sm_mouse(&ev, sx, sy); return; }   /* a drag that left the menu */
    if (tb_is_layer(id)) {                                                  /* a taskbar: there is one a monitor */
        if (lx == -1) tb_leave(id);
        else tb_mouse(id, &ev, sx, sy);
    } else if (id && sm_layer && id == sh_layer_id(sm_layer)) {
        if (lx != -1) sm_mouse(&ev, sx, sy);
    } else if (!id || (desk_layer && id == sh_layer_id(desk_layer))) {
        if (lx != -1 || !id) desk_mouse(&ev, sx, sy, clicks);
        else home_leave();
    }
}

static void ev_theme(const uint8_t *p, uint32_t len)
{
    struct ui_theme t, old = ui_cur_theme;
    if (len < sizeof t) return;
    memcpy(&t, p, sizeof t);
    t.wallpaper[sizeof t.wallpaper - 1] = 0;
    ui_theme_apply(&t);
    got_theme = 1;
    if (ui_icons_accent(ui_cur_theme.accent)) { tb_dirty(); tb_repaint(); }   /* the icons in the account's accent */
    desk_theme(&old);
}

static void screen_changed(void);
static void dispatch(uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case SHE_SCREEN: {
        if (len < 16) break;
        int nw = (int)rd32(p), nh = (int)rd32(p + 4), nwork = (int)rd32(p + 8);
        if (nw < 320 || nh < 200 || nw > 4096 || nh > 4096 || nwork <= 0 || nwork > nh) break;
        int changed = got_screen && (nw != scr_pw || nh != scr_ph || nwork != work_ph);
        scr_pw = nw;
        scr_ph = nh;
        work_ph = nwork;
        screen_logical();
        got_screen = 1;
        if (changed && shell_up) screen_changed();
        break;
    }
    case SHE_THEME: ev_theme(p, len); break;
    case SHE_APP: ev_app(p, len); break;
    case SHE_WINS: ev_wins(p, len); break;
    case SHE_TRAY:
        if (len < sizeof sh_tray) break;
        if (memcmp(&sh_tray, p, sizeof sh_tray)) { memcpy(&sh_tray, p, sizeof sh_tray); tb_dirty(); }
        break;
    case SHE_WIDGETS: ev_widgets(p, len); break;
    case SHE_MOUSE:
        if (len >= 28 && (rd32(p + 20) & rd32(p + 24))) arrive_skip();    /* a click ends the arrival */
        ev_mouse(p, len);
        break;
    case SHE_KEY: {
        arrive_skip();
        struct input_key k;
        if (len < sizeof k) break;
        memcpy(&k, p, sizeof k);
        if (!wm_key(&k) && !qs_key(&k)) sm_key(&k);
        break;
    }
    case SHE_LEVELS: qs_levels(p, len); break;
    case SHE_START:
        qs_close();
        if (len >= 4 && rd32(p) == 1) { if (!sm_is_open()) tb_use_primary(); sm_toggle(); }   /* the Super key: the primary's */
        else sm_close();
        break;
    case SHE_WALLPAPER:
        if (len >= 8 && desk_layer && rd32(p) == sh_layer_id(desk_layer)) desk_wallpaper_done((int)rd32(p + 4));
        break;
    case SHE_WINPTR:
        if (len >= 40) wm_ev_winptr(rd32(p), (int)rd32(p + 4), gfx_lx((int)rd32(p + 8)), gfx_lx((int)rd32(p + 12)), gfx_lx((int)rd32(p + 16)),
                                    gfx_lx((int)rd32(p + 20)), rd32(p + 24), rd32(p + 28), (int)rd32(p + 32), rd32(p + 36));
        break;
    case SHE_DECO: if (len >= 16) wm_ev_deco(rd32(p), rd32(p + 4), (int)rd32(p + 8), (int)rd32(p + 12)); break;
    case SHE_KMENU: wm_ev_kmenu(p, len); break;
    case SHE_NOTE: wm_ev_note(p, len); break;
    case SHE_HOTKEY: if (len >= 4) wm_ev_hotkey((int)rd32(p)); break;
    case SHE_OUTPUTS: tile_ev_outputs(p, len); break;          /* wm-tiling: the monitors (sh_tile.c) */
    case SHE_APPTRAY: tb_apptray(p, len); break;                /* a program's tray icon: Discord's (dvtray.h) */
    case SHE_BYE:
        klog(KLOG_WARN, "dv-shell: the kernel took the desktop back (%s)", len ? (const char *)p : "");
        dv_exit_group(0);
        break;
    default:
        break;
    }
}

static void dispatch_buf(const uint8_t *b, long n)
{
    for (long k = 0; k + 8 <= n; ) {
        uint32_t op = rd32(b + k), len = rd32(b + k + 4);
        if (k + 8 + (long)len > n) break;
        dispatch(op, b + k + 8, len);
        k += 8 + (long)len;
    }
}

static void read_events(void)
{
    if (npend) {
        uint8_t *q = pend;
        uint32_t n = npend;
        pend = 0;
        npend = 0;
        dispatch_buf(q, n);
        kmfree(q);
    }
    long n = dv_read(shfd, evbuf, EVBUF);
    if (n > 0) dispatch_buf(evbuf, n);
}

/* ------------------------------------------------------------------ layers (the toolkit's backend) */
static struct ui_layer lys[NLAYERS_SH];
static uint32_t ly_bytes[NLAYERS_SH];
static int ly_sent_vis[NLAYERS_SH], ly_sent_r[NLAYERS_SH], ly_sent_sh[NLAYERS_SH];

uint32_t sh_layer_id(struct ui_layer *l)
{
    if (!l || l < lys || l >= lys + NLAYERS_SH) return 0;
    return (uint32_t)(l - lys) + 1;
}

/* wait for LAYERED id; other events wait in pend */
static int wait_layered(uint32_t id, int *stride)
{
    for (int tries = 0; tries < 40; tries++) {
        long n = dv_read(shfd, evbuf, EVBUF);
        if (n == -11 || n == 0) continue;           /* EAGAIN: the kernel's 250 ms */
        if (n < 0) return -1;
        for (long k = 0; k + 8 <= n; ) {
            uint32_t op = rd32(evbuf + k), len = rd32(evbuf + k + 4);
            if (k + 8 + (long)len > n) break;
            const uint8_t *p = evbuf + k + 8;
            if (op == SHE_LAYERED && len >= 16 && rd32(p) == id) {
                int w = (int)rd32(p + 4);
                *stride = (int)rd32(p + 12);
                /* keep what came after it */
                long rest = n - (k + 8 + (long)len);
                if (rest > 0) {
                    uint8_t *q = kmalloc(npend + (size_t)rest);
                    if (q) {
                        if (npend) memcpy(q, pend, npend);
                        memcpy(q + npend, evbuf + k + 8 + len, (size_t)rest);
                        kmfree(pend);
                        pend = q;
                        npend += (uint32_t)rest;
                    }
                }
                return w > 0 ? 0 : -1;
            }
            if (npend + 8 + len <= PENDING_MAX) {
                uint8_t *q = kmalloc(npend + 8 + len);
                if (q) {
                    if (npend) memcpy(q, pend, npend);
                    memcpy(q + npend, evbuf + k, 8 + len);
                    kmfree(pend);
                    pend = q;
                    npend += 8 + len;
                }
            }
            k += 8 + (long)len;
        }
    }
    return -1;
}

struct ui_layer *wm_layer_new(int kind, int x, int y, int w, int h, int argb)
{
    int k = -1;
    for (int i = 0; i < NLAYERS_SH; i++) if (!lys[i].used) { k = i; break; }
    if (k < 0 || w <= 0 || h <= 0) return 0;
    int pw = gfx_px(w), ph = gfx_px(h);              /* scaling: the buffer is real size, the gc draws logically */
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    uint32_t id = (uint32_t)k + 1;
    uint8_t b[44];
    wr32(b, id);
    wr32(b + 4, (uint32_t)kind);
    wr32(b + 8, (uint32_t)gfx_px(x));
    wr32(b + 12, (uint32_t)gfx_px(y));
    wr32(b + 16, (uint32_t)pw);
    wr32(b + 20, (uint32_t)ph);
    wr32(b + 24, (uint32_t)argb);
    wr32(b + 28, 0);
    wr32(b + 32, 0);
    wr32(b + 36, 0);
    wr32(b + 40, 0);
    sh_request(SHQ_LAYER, b, sizeof b);
    int stride = pw;
    if (wait_layered(id, &stride)) { klog(KLOG_WARN, "dv-shell: layer %u (%dx%d) refused", id, pw, ph); return 0; }
    uint32_t bytes = ((uint32_t)pw * (uint32_t)ph * 4 + 4095) & ~4095u;
    void *px = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, shfd, (long)id << SH_LAYER_SPAN_SHIFT);
    if (px == DV_MAP_FAILED || ((long)px < 0 && (long)px > -4096)) {
        klog(KLOG_WARN, "dv-shell: mmap of layer %u failed", id);
        sh_simple(SHQ_LFREE, id);
        return 0;
    }
    struct ui_layer *l = &lys[k];
    memset(l, 0, sizeof *l);
    l->used = 1;
    l->kind = kind;
    l->x = x; l->y = y; l->w = w; l->h = h;
    l->px = px;
    l->pw = stride; l->ph = ph;
    l->argb = argb;
    l->opacity = 256;
    l->dr.x = x; l->dr.y = y; l->dr.w = w; l->dr.h = h;
    l->da = 256;
    ly_bytes[k] = bytes;
    ly_sent_vis[k] = 0;
    ly_sent_r[k] = 0;
    ly_sent_sh[k] = 0;
    return l;
}

static void ly_sync(struct ui_layer *l, int raise)
{
    int k = (int)(l - lys);
    if (!raise && ly_sent_vis[k] == l->visible && ly_sent_r[k] == l->radius && ly_sent_sh[k] == l->shadow) return;
    uint8_t b[28];
    wr32(b, (uint32_t)k + 1);
    wr32(b + 4, (uint32_t)gfx_px(l->x));
    wr32(b + 8, (uint32_t)gfx_px(l->y));
    wr32(b + 12, (uint32_t)l->visible);
    wr32(b + 16, (uint32_t)raise);
    wr32(b + 20, (uint32_t)gfx_pw(l->radius));
    wr32(b + 24, (uint32_t)l->shadow);
    sh_request(SHQ_LSET, b, sizeof b);
    ly_sent_vis[k] = l->visible;
    ly_sent_r[k] = l->radius;
    ly_sent_sh[k] = l->shadow;
}

static void ly_forget(struct ui_layer *l)
{
    int k = (int)(l - lys);
    if (l->px) dv_munmap(l->px, ly_bytes[k]);
    memset(l, 0, sizeof *l);
}

void wm_layer_free(struct ui_layer *l)
{
    if (!l || !l->used || l < lys || l >= lys + NLAYERS_SH) return;
    sh_simple(SHQ_LFREE, sh_layer_id(l));
    ly_forget(l);
}

void wm_layer_damage_rect(struct ui_layer *l, int x, int y, int w, int h)
{
    if (!l || !l->used || l < lys || l >= lys + NLAYERS_SH) return;
    ly_sync(l, 0);
    uint8_t b[20];
    if (gfx_draw_pct != 100 && w > 0 && h > 0) {     /* scaling: in buffer pixels, a pixel more for the larger glyphs */
        int x0 = gfx_px(x), y0 = gfx_px(y);
        w = gfx_px(x + w) - x0 + 1;
        h = gfx_px(y + h) - y0 + 1;
        x = x0;
        y = y0;
    }
    wr32(b, sh_layer_id(l));
    wr32(b + 4, (uint32_t)x);
    wr32(b + 8, (uint32_t)y);
    wr32(b + 12, (uint32_t)w);
    wr32(b + 16, (uint32_t)h);
    sh_request(SHQ_DAMAGE, b, sizeof b);
}

void wm_layer_damage(struct ui_layer *l) { wm_layer_damage_rect(l, 0, 0, 0, 0); }

int wm_layer_resize(struct ui_layer *l, int w, int h) { (void)l; (void)w; (void)h; return -EINVAL; }
void wm_layer_move(struct ui_layer *l, int x, int y) { if (!l) return; l->x = x; l->y = y; l->dr.x = x; l->dr.y = y; ly_sync(l, 1); }
void wm_layer_show(struct ui_layer *l, int on) { if (!l) return; l->visible = on; ly_sync(l, 0); }
void wm_layer_raise(struct ui_layer *l) { if (l) ly_sync(l, 1); }
void wm_layer_gc(struct ui_layer *l, ui_gc *g) { gfx_gc_init(g, l->px, l->pw, gfx_px(l->w), l->ph, l->argb); }

/* the kernel animates; a done callback means "free it after", wm_layer_hide_after "hide it after" */
void wm_layer_hide_after(struct ui_layer *l) { (void)l; }
void wm_layer_animate(struct ui_layer *l, int kind, int dur, struct ui_rect from, struct ui_rect to,
                      int a_from, int a_to, void (*done)(struct ui_layer *))
{
    if (!l || !l->used || l < lys || l >= lys + NLAYERS_SH) return;
    ly_sync(l, 0);
    uint8_t b[56];
    wr32(b, sh_layer_id(l));
    wr32(b + 4, (uint32_t)kind);
    wr32(b + 8, (uint32_t)dur);
    wr32(b + 12, (uint32_t)gfx_px(from.x)); wr32(b + 16, (uint32_t)gfx_px(from.y));
    wr32(b + 20, (uint32_t)gfx_px(from.w)); wr32(b + 24, (uint32_t)gfx_px(from.h));
    wr32(b + 28, (uint32_t)gfx_px(to.x)); wr32(b + 32, (uint32_t)gfx_px(to.y));
    wr32(b + 36, (uint32_t)gfx_px(to.w)); wr32(b + 40, (uint32_t)gfx_px(to.h));
    wr32(b + 44, (uint32_t)a_from);
    wr32(b + 48, (uint32_t)a_to);
    wr32(b + 52, !done ? 0u : done == wm_layer_hide_after ? 1u : 2u);
    sh_request(SHQ_ANIM, b, sizeof b);
    if (done && done != wm_layer_hide_after) ly_forget(l);                         /* the kernel frees it when the animation ends */
}

/* ------------------------------------------------------------------ the rest of the backend */
uint64_t wm_now(void) { return clock_ms(); }
int wm_anim_ms(int ms) { return ms; }               /* the kernel scales it (ui.anim_scale, animations off) */
int wm_screen_w(void) { return mn_r ? mn_r : sh_scr_w; }
int wm_work_h(void) { return mn_b ? mn_b : sh_work_h; }
void ui_screen_size(int *w, int *h) { if (w) *w = sh_scr_w; if (h) *h = sh_scr_h; }
void wm_pointer(int *x, int *y) { *x = ptr_x; *y = ptr_y; }
void taskbar_update(void) { tb_dirty(); }
void wm_theme_changed(void) { tb_dirty(); tb_repaint(); desk_repaint(); wm_frames_theme(); }
struct ui_window *wm_win(ui_window *h) { (void)h; return 0; }
ui_window *wm_handle(struct ui_window *w) { (void)w; return 0; }
struct ui_window *wm_focused(void) { return 0; }
struct ui_window *wm_win_by_index(int k) { (void)k; return 0; }
int wm_send(struct ui_window *w, struct ui_event *ev) { (void)w; (void)ev; return 0; }
void wm_content_rect(struct ui_window *w, struct ui_rect *r) { (void)w; r->x = r->y = r->w = r->h = 0; }
int wm_content_top(struct ui_window *w) { (void)w; return 0; }
void wm_log_geometry(struct ui_window *w) { (void)w; }
void *ui_window_user(ui_window *h) { (void)h; return 0; }
ui_window *ui_window_open(const struct ui_window_desc *d) { (void)d; return 0; }
void ui_window_close(ui_window *h) { (void)h; }
void ui_window_invalidate(ui_window *h, int x, int y, int cw, int ch) { (void)h; (void)x; (void)y; (void)cw; (void)ch; }
int ui_backend_launch(const char *id, const char *arg) { sh_launch(id, arg); return 0; }

int sh_fd(void) { return shfd; }

/* ------------------------------------------------------------------ autostart */
#define AUTOSTART_MARK "/tmp/.dv-shell-autostart"
static uint64_t autostart_at;          /* wm_now() when to look; 0: done */

static int desktop_autostart(const char *id)
{
    char path[128];
    void *d;
    size_t n;
    ksnprintf(path, sizeof path, "/usr/share/applications/%s.desktop", id);
    if (vfs_read_all(path, &d, &n, 16384)) return 0;
    int yes = 0, group = 0;
    for (const char *s = (const char *)d, *end = s + n; s < end; ) {
        const char *e = s;
        while (e < end && *e != '\n') e++;
        while (s < e && (*s == ' ' || *s == '\t')) s++;
        if (s < e && *s == '[') group = e - s >= 15 && !strncmp(s, "[Desktop Entry]", 15);
        else if (group && e - s >= 19 && !strncmp(s, "X-DeviOS-Autostart", 18)) {
            const char *v = s + 18;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            if (v < e && *v == '=') {
                v++;
                while (v < e && (*v == ' ' || *v == '\t')) v++;
                yes = (e - v >= 4 && !strncmp(v, "true", 4)) || (v < e && *v == '1');
            }
        }
        s = e < end ? e + 1 : e;
    }
    kmfree(d);
    return yes;
}

/* /etc/devios/autostart.conf, "ID=on|off" lines (docs/settings-list.md): what the user decided;
 * without a line for it the program's own file does.  Settings > Programs and the Task Manager write it. */
static int wants_autostart(const char *id)
{
    void *d = 0;
    size_t n = 0, il = strlen(id);
    int v = -1;
    if (!vfs_read_all("/etc/devios/autostart.conf", &d, &n, 65536))
        for (const char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
            if (!strncmp(l, id, il) && l[il] == '=') v = !strncmp(l + il + 1, "on", 2);
    kmfree(d);
    return v >= 0 ? v : desktop_autostart(id);
}

static void autostart(void);
/* the accounts (docs/accounts.md): each one's programs start at its first sign-in of this start of the computer; its
 * autostart.conf is the system's while it is on the screen (dv-compositor swaps it) */
static int auto_uids[ACCT_MAX], n_auto;
static uint64_t auto_t;
static void auto_uid_seen(void)
{
    struct acct a;
    if (acct_current(&a) || n_auto >= ACCT_MAX) return;
    for (int i = 0; i < n_auto; i++) if (auto_uids[i] == a.uid) return;
    auto_uids[n_auto++] = a.uid;
}
static void auto_accounts(void)
{
    struct acct a;
    if (autostart_at || wm_now() - auto_t < 1000) return;
    auto_t = wm_now();
    if (acct_current(&a)) return;
    for (int i = 0; i < n_auto; i++) if (auto_uids[i] == a.uid) return;
    if (!n_auto) { auto_uid_seen(); return; }        /* the first one had the start's autostart */
    auto_uid_seen();
    ui_mk("shell: the programs at sign-in of another account");
    autostart();
}

static void autostart(void)
{
    int fd = dv_open(AUTOSTART_MARK, 0, 0), again = fd >= 0;       /* again: done earlier this boot, this is a restarted or a new shell */
    if (!again) fd = dv_open(AUTOSTART_MARK, 1 | 0x40 /*O_WRONLY|O_CREAT*/, 0644);
    if (fd >= 0) dv_close(fd);
    for (int i = 0; i < sh_napps; i++) {
        const struct sh_app *a = &sh_apps[i];
        if (!(a->flags & SH_APP_MANIFEST) || !a->id[0] || !wants_autostart(a->id)) continue;
        /* "Close them and finish" in Software closes the chat too: its bubble comes back with the new shell.  Only what
         * belongs to the desktop by its own file does; a program that the owner chose in Settings starts once */
        if (again && !desktop_autostart(a->id)) continue;
        int running = 0;
        for (int k = 0; k < sh_nwidgets; k++) if (!strcmp(sh_widgets[k].app, a->id)) running = 1;
        for (int k = 0; k < sh_nwins; k++) if (sh_wins[k].app_tag == i + 1) running = 1;
        if (running) { ui_mk("shell: autostart %s: already running", a->id); continue; }
        ui_mk("shell: autostart %s", a->id);
        sh_launch(a->id, 0);
    }
}

static void sess_answer(void)                      /* the session's prepare (an update, a core swap): ready */
{
    static uint8_t sb[4096];
    long k = dv_read(sessfd, sb, sizeof sb);
    for (long i = 0; i + 8 <= k; ) {
        uint32_t op = rd32(sb + i), len = rd32(sb + i + 4);
        if (i + 8 + (long)len > k) break;
        if (op == 106 && len >= 4) {
            uint8_t r[12];
            wr32(r, 6);                             /* RQ_READY */
            wr32(r + 4, 4);
            memcpy(r + 8, sb + i + 8, 4);
            write_all(sessfd, r, sizeof r);
        }
        i += 8 + (long)len;
    }
}

/* scaling: Settings (or the session) wrote another scale: once a second UI_SCALE_FILE is read again; on a change the
 * popups close (at the old scale), then everything is laid out and drawn again at the new one */
/* the main screen's size changed (several monitors: dv-compositor gives the primary output's size, docs/multi-monitor.md):
 * the taskbar, the desktop and the menus are made again at the new size, as for a new display scale */
static void screen_changed(void)
{
    ui_menu_close_all();
    qs_close();
    sm_close();
    if (wins_raw_len) ev_wins(wins_raw, wins_raw_len);
    ui_mk("shell: screen %dx%d", sh_scr_w, sh_scr_h);
    wm_rescale();
    desk_rescale();
    tb_rescale();
    wm_grab_sync();
}

static void scale_check(void)
{
    static uint64_t at;
    uint64_t now = wm_now();
    if (now < at) return;
    at = now + 1000;
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(UI_SCALE_FILE, &d, &n, 64) || !d) return;
    char b[16];
    size_t k = n < sizeof b - 1 ? n : sizeof b - 1;
    memcpy(b, d, k);
    b[k] = 0;
    kmfree(d);
    char *e;
    int pct = (int)kstrtol(b, &e, 10);
    if (e == b) return;
    if (pct < 100) pct = 100;
    if (pct > 200) pct = 200;
    if (pct == ui_scale()) return;
    ui_menu_close_all();
    qs_close();
    sm_close();
    ui_set_scale(pct);
    screen_logical();
    if (wins_raw_len) ev_wins(wins_raw, wins_raw_len);
    ui_mk("shell: scale %d%% (%dx%d)", pct, sh_scr_w, sh_scr_h);
    wm_rescale();
    desk_rescale();
    tb_rescale();
    wm_grab_sync();
}

static void iterate(int timeout_ms)
{
    struct dv_pollfd pf[3 + 12];
    int n = 0;
    pf[n].fd = shfd; pf[n].events = DV_POLLIN; pf[n].revents = 0; n++;
    if (sessfd >= 0) { pf[n].fd = sessfd; pf[n].events = DV_POLLIN; pf[n].revents = 0; n++; }
    int sess = n, snd = vp_fd(), sndi = n;
    if (snd >= 0) { pf[n].fd = snd; pf[n].events = DV_POLLIN; pf[n].revents = 0; n++; }     /* dv-sound's news */
    int nv0 = n, nnv = note_fds(pf + n, 12);                 /* the notifications socket (sh_note.c) */
    n += nnv;
    if (npend) timeout_ms = 0;
    dv_poll(pf, n, timeout_ms);
    vp_tick(snd >= 0 ? pf[sndi].revents : 0);
    if (nnv) note_ready(pf + nv0, nnv);
    if (npend || (pf[0].revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR))) read_events();
    if (pf[0].revents & (DV_POLLHUP | DV_POLLERR)) { klog(KLOG_WARN, "dv-shell: /dev/shell hung up"); dv_exit_group(0); }
    if (sess > 1 && (pf[1].revents & DV_POLLIN)) sess_answer();
    tb_tick();
    desk_tick();
    arrive_tick();
    sm_tick();
    qs_tick();
    sh_wm_tick();
    scale_check();
    simple_check(0);                                 /* the Simple desktop (sh_home.c): the account or its desktop.conf changed */
    home_tick();
    if (autostart_at && wm_now() >= autostart_at) {
        struct vfs_stat st;                          /* at the sign-in screen it waits for the first sign-in */
        static uint64_t wait0;
        if (!wait0) wait0 = wm_now();
        /* the sign-in screen, or an account that signs in by itself in a moment (60 s at most): its programs then */
        if (!vfs_lstat(LA_WAIT, &st) || (acct_signin_pending() && wm_now() - wait0 < 60000)) autostart_at = wm_now() + 500;
        else { autostart_at = 0; autostart(); auto_uid_seen(); }
    }
    auto_accounts();
}

void desktop_iterate(void) { iterate(0); }

/* ------------------------------------------------------------------ --fb: /dev/fb and /dev/input */
static int fb_test(void)
{
    int fd = dv_open("/dev/fb", 2, 0);
    if (fd < 0) { klog(KLOG_ERR, "shell: no /dev/fb (%d)", fd); return 1; }
    struct fbio_size sz;
    if (dv_syscall(16, fd, FBIO_GETSIZE, (long)&sz, 0, 0, 0)) { klog(KLOG_ERR, "shell: FBIO_GETSIZE failed"); return 1; }
    size_t bytes = ((size_t)sz.stride * (size_t)sz.h * 4 + 4095) & ~(size_t)4095;
    uint32_t *bb = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, fd, 0);
    if (bb == DV_MAP_FAILED) { klog(KLOG_ERR, "shell: mmap /dev/fb failed"); return 1; }
    int in = dv_open("/dev/input", 0, 0);
    if (in < 0) { klog(KLOG_ERR, "shell: no /dev/input (%d)", in); return 1; }
    dv_syscall(16, fd, FBIO_ACQUIRE, 1, 0, 0, 0);
    dv_syscall(16, in, DVIN_GRAB, 1, 0, 0, 0);
    ui_gc g;
    gfx_gc_init(&g, bb, sz.stride, sz.w, sz.h, 0);
    ui_gradient(&g, 0, 0, sz.w, sz.h, ui_tint(UI_T_FB0), ui_tint(UI_T_BAR));
    const struct font *f = ui_font(UI_FONT_BOLD);
    ui_text(&g, f, 40, 40, "dv-shell --fb: /dev/fb and /dev/input (Esc gives them back)", -1, ui_tint(UI_T_LIGHT));
    struct fbio_rect all = { 0, 0, 0, 0 };
    dv_syscall(16, fd, FBIO_PRESENT, (long)&all, 0, 0, 0);
    klog(KLOG_INFO, "shell: fb %dx%d stride %d: desktop up (fb)", sz.w, sz.h, sz.stride);
    uint32_t *save = kmalloc(21 * 21 * 4);
    int px = -1, py = -1, events = 0;
    for (;;) {
        struct input_event ev[32];
        long n = dv_read(in, ev, sizeof ev);
        if (n <= 0) continue;
        for (long i = 0; i < n / (long)sizeof ev[0]; i++) {
            events++;
            if (ev[i].type == INPUT_KEY && ev[i].key.down && ev[i].key.code == KEY_ESC) {
                klog(KLOG_INFO, "shell: fb test done, %d input events", events);
                dv_syscall(16, in, DVIN_GRAB, 0, 0, 0, 0);
                dv_syscall(16, fd, FBIO_ACQUIRE, 0, 0, 0, 0);
                return 0;
            }
            if (ev[i].type != INPUT_MOUSE) continue;
            int x = ev[i].mouse.x - 10, y = ev[i].mouse.y - 10;
            if (x < 0 || y < 0 || x + 21 > sz.w || y + 21 > sz.h) continue;
            if (px >= 0) {                          /* put back what was under the pointer */
                for (int r = 0; r < 21; r++) memcpy(bb + (size_t)(py + r) * sz.stride + px, save + r * 21, 21 * 4);
                struct fbio_rect o = { px, py, 21, 21 };
                dv_syscall(16, fd, FBIO_PRESENT, (long)&o, 0, 0, 0);
            }
            for (int r = 0; r < 21; r++) memcpy(save + r * 21, bb + (size_t)(y + r) * sz.stride + x, 21 * 4);
            ui_fill(&g, x + 9, y, 3, 21, ui_tint(UI_T_LIGHT));
            ui_fill(&g, x, y + 9, 21, 3, ui_tint(UI_T_LIGHT));
            struct fbio_rect o = { x, y, 21, 21 };
            dv_syscall(16, fd, FBIO_PRESENT, (long)&o, 0, 0, 0);
            px = x; py = y;
        }
    }
}

/* ------------------------------------------------------------------ main */
/* ------------------------------------------------------------------ only a terminal */
static int term_wins, term_hello;
static void only_dispatch(const uint8_t *b, long n)
{
    for (long k = 0; k + 8 <= n; ) {
        uint32_t op = rd32(b + k), len = rd32(b + k + 4);
        const uint8_t *p = b + k + 8;
        if (k + 8 + (long)len > n) break;
        if (op == SHE_SCREEN) term_hello = 1;
        if (op == SHE_WINS && len >= 4) term_wins = (int)rd32(p);
        if (op == SHE_BYE) dv_exit_group(0);
        k += 8 + (long)len;
    }
}

static void only_log(void)
{
    static uint32_t old;
    void *d = 0;
    size_t n = 0;
    uint32_t h = 2166136261u;
    if (vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) || !d) return;
    for (size_t i = 0; i < n; i++) h = (h ^ ((uint8_t *)d)[i]) * 16777619u;
    if (h != old) {
        struct vfs_stat mark;                        /* /tmp is new at every start: this is not a second dv-shell */
        if (!old && vfs_stat("/tmp/.dv-shell-log", &mark)) {
            vfs_write_all("/tmp/.dv-shell-log", "", 0);
            vfs_mkdir_p("/var/log", 0755);
            dv_rename("/var/log/boot.log", "/var/log/boot.1.log");
        }
        if (vfs_write_all("/var/log/boot.new", d, n) == 0) dv_rename("/var/log/boot.new", "/var/log/boot.log");
        dv_syscall(162, 0, 0, 0, 0, 0, 0);          /* sync: the power may go */
        old = h;
    }
    kmfree(d);
}

/* a program that does not come up is started again after 5 s; six times in a row, and the kernel's rescue screen has
 * the display (this program ends, and devshell.c gives up on it after a few starts) */
static void only_terminal(void)
{
    uint64_t next = 0, log_at = 0;
    int tries = 0, n = 0, ready = 0;
    ui_mk("shell: only a terminal (pid %d)", dv_getpid());
    for (;;) {
        struct dv_pollfd pf[2] = { { shfd, DV_POLLIN, 0 }, { sessfd, DV_POLLIN, 0 } };
        uint64_t now;
        dv_poll(pf, sessfd >= 0 ? 2 : 1, 250);
        if (pf[0].revents & (DV_POLLHUP | DV_POLLERR)) dv_exit_group(0);
        if (pf[0].revents & DV_POLLIN) {
            long k = dv_read(shfd, evbuf, EVBUF);
            if (k > 0) only_dispatch(evbuf, k);
        }
        if (sessfd >= 0 && (pf[1].revents & DV_POLLIN)) sess_answer();
        now = wm_now();
        if (now >= log_at) { only_log(); log_at = now + (now < 120000 ? 2000 : 10000); }
        if (!term_hello) continue;
        if (!ready) { ready = 1; sh_request(SHQ_READY, 0, 0); next = now + 300; }
        if (term_wins) { tries = 0; next = now + 300; continue; }
        if (now < next) continue;
        if (tries++ >= 6) { klog(KLOG_ERR, "dv-shell: the Terminal does not come up"); dv_exit_group(1); }
        ui_mk("shell: a terminal (%d)", ++n);
        sh_launch("terminal", 0);
        next = now + 5000;
    }
}

int main(int argc, char **argv)
{
    int fb = 0;                                     /* the kernel passes --fb when the command line has shell.fb=1 */
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--fb")) fb = 1;
    if (fb) {
        ui_theme_init();
        ui_fonts_load();
        for (int r = 1; r <= 18; r++) gfx_corner(r);
        return fb_test();
    }
    evbuf = kmalloc(EVBUF);
    shfd = dv_open("/dev/shell", 2, 0);
    if (!evbuf || shfd < 0) { klog(KLOG_ERR, "dv-shell: no /dev/shell (%d)", shfd); return 0; }
    sessfd = dv_open("/dev/dvsession", 2, 0);
    if (sessfd >= 0) {
        const char *id = "dvshell";
        uint8_t b[8 + 8];
        wr32(b, 1);                                 /* RQ_IDENTIFY */
        wr32(b + 4, 8);
        memcpy(b + 8, id, 8);
        write_all(sessfd, b, sizeof b);
    }
    struct vfs_stat only;
    if (!vfs_stat("/var/lib/devios/terminal-only", &only)) { sh_simple(SHQ_HELLO, SH_PROTO); only_terminal(); }
    ui_theme_init();
    ui_set_scale(ui_scale_read());                   /* scaling: logical pixels from here on (100: as before) */
    ui_fonts_load();
    for (int r = 1; r <= 18; r++) gfx_corner(r);
    gfx_icons_init();
    sh_simple(SHQ_HELLO, SH_PROTO);
    for (int i = 0; i < 40 && !(got_screen && got_theme); i++) {   /* the kernel answers at once */
        struct dv_pollfd pf = { shfd, DV_POLLIN, 0 };
        dv_poll(&pf, 1, 250);
        read_events();
    }
    if (!got_screen) { klog(KLOG_ERR, "dv-shell: the kernel did not answer hello (shell=kernel?)"); return 0; }
    ui_mk("shell: up as pid %d (%dx%d)", dv_getpid(), sh_scr_w, sh_scr_h);
    if (ui_scale() != 100) ui_mk("shell: scale %d%%", ui_scale());
    simple_check(1);
    arrive_decide();                                 /* machine-color: the desktop arrives after the boot intro */
    desk_init();
    tb_init();
    sh_request(SHQ_READY, 0, 0);
    sm_prepare();
    shell_up = 1;
    autostart_at = wm_now() + 1500;                  /* after the kernel's app list and a session restore */
    desk_wallpaper();                                /* the kernel's copy of the picture */
    for (;;) {
        uint64_t now = wm_now();
        int t = 250;
        if (now - last_paint < 1000) t = 100;
        iterate(arrive_timeout(tile_timeout(t)));
        last_paint = now;
    }
    return 0;
}
