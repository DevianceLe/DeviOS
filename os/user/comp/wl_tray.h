/* wl_tray.h -- programs' icons in the taskbar's tray: dv_tray_v1 (user/include/dvtray.h has the protocol).  Included by wl_server.c.
 *
 * A program gives us an icon, a tooltip and a menu for each of its items; we hand each to dv-shell (SHE_APPTRAY), which draws them beside
 * the clock, and its clicks come back here (SHQ_WOP, SH_WOP_TRAY: comp_tray_click) and go to the program as events.  Discord's stayer is the
 * one that uses it today (user/discord/dc_tray.c: Discord's StatusNotifierItem on its session bus).
 *
 * WHO.  Our own programs, and of the fenced ones only a package's own (fence_known): it is the package's picture and name that is drawn when
 * it gives no pixels, and DeviBuilder's apps (fenced, no package) get no icon down there at all.  A fenced client has DVT_FENCED items at most,
 * and what it sends reaches the shell at most every TRAY_EVERY_MS for each item: the shell draws the taskbar again for each.
 *
 * A CLICK on the icon is the owner's: the program's windows (the clients of its fence) count as in use for a moment, so that the window it shows
 * for it comes to the front (fence_ahead); and a left click brings its window that is there to the front, a minimised one too, as its taskbar
 * button would (a program on Wayland cannot raise its own window: Discord's show() and focus() alone would leave it behind or minimised).
 *
 * Nothing of what it gives is logged: not the tooltip, not the menu's words (dv-shell leaves them out of its markers too). */
#include "dvtray.h"

#define DVT_FENCED    2
#define TRAY_EVERY_MS 100
struct titem {
    int used, dirty;
    uint32_t id, key;                                     /* ours (the shell's), the program's */
    struct wlo *o;                                        /* its dv_tray_v1 */
    uint32_t state;
    char tip[DVT_TIP_MAX], app[48];
    int w, h, nw, nh;                                     /* shown; coming */
    uint32_t got;                                         /* bytes of the coming icon so far */
    uint32_t px[DVT_ICON_MAX * DVT_ICON_MAX], npx[DVT_ICON_MAX * DVT_ICON_MAX];
    uint8_t menu[DVT_MENU_MAX];
    uint32_t nmenu;
    uint64_t sent_ms;
};
static struct titem titems[DVT_ITEMS];
static uint32_t tray_next_id;
static int tray_shell_up;                                 /* comp_tray_shell: the shell is there to hear it */

static void tray_send(struct titem *t)
{
    static uint8_t b[SHE_APPTRAY_HEAD + DVT_MENU_MAX + DVT_ICON_MAX * DVT_ICON_MAX * 4];
    uint32_t n = 0, np = (uint32_t)(t->w * t->h);
    t->dirty = 0;
    t->sent_ms = clock_ms();
    if (!tray_shell_up) return;
    memset(b, 0, SHE_APPTRAY_HEAD);
    memcpy(b, &t->id, 4);
    memcpy(b + 4, &t->state, 4);
    memcpy(b + 8, &t->w, 4);
    memcpy(b + 12, &t->h, 4);
    strlcpy((char *)b + 16, t->tip, 64);
    strlcpy((char *)b + 80, t->app, 48);
    memcpy(b + 128, &t->nmenu, 4);
    n = SHE_APPTRAY_HEAD;
    memcpy(b + n, t->menu, t->nmenu);
    n += t->nmenu;
    memcpy(b + n, t->px, np * 4);
    n += np * 4;
    comp_shell_ev(SHE_APPTRAY, b, n);
}
static void tray_gone(struct titem *t)                    /* the shell forgets it */
{
    t->state = DVT_ST_GONE;
    t->w = t->h = 0;
    t->nmenu = 0;
    tray_send(t);
    klog(KLOG_INFO, "tray: an icon of %s gone", t->app[0] ? t->app : "a program");
    memset(t, 0, sizeof *t);
}
static void tray_changed(struct titem *t)
{
    if (t->o && t->o->c->fenced && clock_ms() - t->sent_ms < TRAY_EVERY_MS) { t->dirty = 1; return; }      /* tray_tick sends it */
    tray_send(t);
}
static struct titem *tray_of(struct wlo *o, uint32_t key)
{
    for (int i = 0; i < DVT_ITEMS; i++) if (titems[i].used && titems[i].o == o && titems[i].key == key) return &titems[i];
    return 0;
}
static void tray_text(char *d, size_t cap, const char *s)  /* whole characters, nothing below a space */
{
    size_t n = utf8_cpy(d, s ? s : "", cap);
    for (size_t i = 0; i < n; i++) if ((uint8_t)d[i] < ' ') d[i] = ' ';
}
static int tray_menu_ok(const uint8_t *p, uint32_t n)     /* every entry whole, its label ended where it says */
{
    uint32_t at = 0, k = 0;
    if (n > DVT_MENU_MAX || (n & 3)) return 0;
    while (at < n) {
        uint32_t fl, l;
        if (n - at < 12 || ++k > DVT_MENU_ITEMS) return 0;
        memcpy(&fl, p + at + 4, 4);
        memcpy(&l, p + at + 8, 4);
        at += 12;
        if (l > 64 || ((l + 3) & ~3u) > n - at || (l && p[at + l - 1]) || (!l && !(fl & DVT_MI_SEP))) return 0;
        at += (l + 3) & ~3u;
    }
    return 1;
}

static void d_tray(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct titem *t = op >= DVT_RQ_SET ? tray_of(o, a[0].u) : 0;
    if (op == DVT_RQ_DESTROY) { obj_destroy(o); return; }
    if (op == DVT_RQ_SET) {
        if (!t) {
            int mine = 0;
            for (int i = 0; i < DVT_ITEMS; i++) {
                if (!titems[i].used) { if (!t) t = &titems[i]; continue; }
                mine += titems[i].o && titems[i].o->c == c;
            }
            if (!t || (c->fenced && mine >= DVT_FENCED)) {
                static uint64_t said;                     /* once in ten seconds: a program that asks again and again does not fill the log */
                if (!said || clock_ms() - said > 10000) { said = clock_ms(); klog(KLOG_WARN, "tray: too many icons, one of %s refused", c->known[0] ? c->known : "a program"); }
                return;
            }
            memset(t, 0, sizeof *t);
            t->used = 1;
            t->o = o;
            t->key = a[0].u;
            if (!++tray_next_id) tray_next_id = 1;
            t->id = tray_next_id;
            if (c->known[0]) strlcpy(t->app, c->known, sizeof t->app);
            else if (c->app_id[0] && !c->fenced) tray_text(t->app, sizeof t->app, c->app_id);
            klog(KLOG_INFO, "tray: an icon of %s", t->app[0] ? t->app : "a program");
        }
        t->state = a[1].u & (DVT_ST_SHOWN | DVT_ST_ATTENTION | DVT_ST_MENU);
        tray_text(t->tip, sizeof t->tip, a[2].s);
        tray_changed(t);
        return;
    }
    if (!t) return;                                       /* an item it does not have (any more): nothing */
    if (op == DVT_RQ_ICON) {
        uint32_t w = a[1].u, h = a[2].u, off = a[3].u, n = a[4].an;
        if (!w || !h) { if (t->w) { t->w = t->h = 0; tray_changed(t); } return; }
        if (w > DVT_ICON_MAX || h > DVT_ICON_MAX || (n & 3) || (off && (w != (uint32_t)t->nw || h != (uint32_t)t->nh || off != t->got)) || n > w * h * 4 - off) {
            t->got = 0; t->nw = t->nh = 0;                /* out of order or too big: this icon is dropped, the shown one stays */
            return;
        }
        if (!off) { t->nw = (int)w; t->nh = (int)h; }
        memcpy((uint8_t *)t->npx + off, a[4].ap, n);
        t->got = off + n;
        if (t->got == w * h * 4) {
            memcpy(t->px, t->npx, t->got);
            t->w = (int)w; t->h = (int)h;
            t->got = 0; t->nw = t->nh = 0;
            tray_changed(t);
        }
        return;
    }
    if (op == DVT_RQ_MENU) {
        if (!tray_menu_ok(a[1].ap, a[1].an)) return;     /* a menu that does not read: the one it had stays */
        memcpy(t->menu, a[1].ap, a[1].an);
        t->nmenu = a[1].an;
        tray_changed(t);
        return;
    }
    if (op == DVT_RQ_REMOVE) tray_gone(t);
}
static void x_tray(struct wlo *o)                         /* its object went, or its client: its items with it */
{
    for (int i = 0; i < DVT_ITEMS; i++) if (titems[i].used && titems[i].o == o) tray_gone(&titems[i]);
}
static const char *const r_tray[] = { "", "uus", "uuuua", "ua", "u" };
const struct wli I_tray = { DVT_NAME, N(r_tray), r_tray, d_tray, x_tray };

static void tray_tick(void)                               /* wl_step: what waited for its turn */
{
    for (int i = 0; i < DVT_ITEMS; i++) if (titems[i].used && titems[i].dirty && clock_ms() - titems[i].sent_ms >= TRAY_EVERY_MS) tray_send(&titems[i]);
}

/* comp_shell.c: the shell came (all items again) or went */
void comp_tray_shell(int up)
{
    tray_shell_up = up;
    if (up) for (int i = 0; i < DVT_ITEMS; i++) if (titems[i].used) tray_send(&titems[i]);
}

/* comp_shell.c: the owner clicked one (SHQ_WOP, SH_WOP_TRAY) */
void comp_tray_click(uint32_t id, int how, uint32_t cmd, int x, int y)
{
    struct titem *t = 0;
    for (int i = 0; i < DVT_ITEMS && !t; i++) if (titems[i].used && titems[i].id == id) t = &titems[i];
    if (!t || !t->o || !t->o->c || t->o->c->closing) return;
    struct wlc *c = t->o->c;
    if (how == DVT_CL_PICK) {
        uint32_t at = 0, ok = 0;                          /* only a cmd its menu has, and not one that is off */
        while (!ok && at + 12 <= t->nmenu) {
            uint32_t k, fl, l;
            memcpy(&k, t->menu + at, 4); memcpy(&fl, t->menu + at + 4, 4); memcpy(&l, t->menu + at + 8, 4);
            ok = k == cmd && !(fl & (DVT_MI_DISABLED | DVT_MI_SEP));
            at += 12 + ((l + 3) & ~3u);
        }
        if (!ok) return;
        post(c, t->o->id, DVT_EV_PICK, "uu", t->key, cmd);
    } else if (how == DVT_CL_ACTIVATE || how == DVT_CL_SECONDARY || how == DVT_CL_CONTEXT) {
        post(c, t->o->id, how == DVT_CL_ACTIVATE ? DVT_EV_ACTIVATE : how == DVT_CL_SECONDARY ? DVT_EV_SECONDARY : DVT_EV_CONTEXT, "uii", t->key,
             (uint32_t)x, (uint32_t)y);
    } else return;
    flush(c);
    klog(KLOG_INFO, "tray: %s on an icon of %s", how == DVT_CL_PICK ? "a menu entry chosen" : how == DVT_CL_ACTIVATE ? "a click" :
         how == DVT_CL_SECONDARY ? "a middle click" : "a right click", t->app[0] ? t->app : "a program");
    if (!c->fenced) return;
    /* the owner's click, for the program's windows: they may come to the front for it; on a left click the one that is there comes */
    int fence = cast_fence(c);
    uint64_t now = clock_ms();
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].fenced && !clients[i].closing && cast_fence(&clients[i]) == fence) clients[i].input_ms = now;
    for (int i = 0; i < WL_TOPS && how == DVT_CL_ACTIVATE; i++) {
        struct wtop *w = &tops[i];
        struct ui_window *u = w->used && w->win && !w->parent && w->o && w->o->c && w->o->c->fenced ? wm_win(w->win) : 0;
        if (!u || (u->flags & UI_WIN_DIALOG) || cast_fence(w->o->c) != fence) continue;
        ui_window_focus(w->win);                          /* restores a minimised one (comp_shell.c's SHQ_ACTIVATE does the same) */
        break;
    }
}
