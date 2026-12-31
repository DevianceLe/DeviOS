/* comp_shell.c -- dv-shell's window half, in dv-compositor (it
 * was the kernel's devshell.c).
 *
 * dv-shell still talks to the kernel's /dev/shell (kernel/addons/desk/devshell.c, the
 * protocol is devshell.h): the kernel answers its system requests and relays
 * the window ones here (WME_SHREQ), and what we have for the shell goes back
 * through the kernel (WMQ_SHEV).  Here:
 *  - its layers (taskbar, Start menu, desktop, menus, toasts, Alt+Tab): wm.c
 *    layers whose pixels are the kernel's buffers (dv-shell maps the same
 *    pages through /dev/shell);
 *  - the pointer and keys on them and on window frames (SHE_MOUSE,
 *    SHE_WINPTR, SHE_KEY, SHE_HOTKEY), the version-2 window policy
 *    (SHQ_WOP, SHQ_ACTIVATE), grabs (SHQ_GRAB);
 *  - the title bars it draws: one kernel buffer per window slot (WMIO_BUF
 *    kind 1, mapped by the shell at SH_DECO_MAP + slot).
 * The window list it sees (SHE_WINS) the kernel builds from our list
 * (WMQ_WINS), so its handles are the kernel's: comp_ext_handle / comp_int_handle. */
#include "ui_priv.h"
#include "devshell.h"
#include "devwm.h"
#include "input.h"
#include "comp.h"
#include "dvtray.h"
#include "comp_out.h"

#define NLAYER 32

void wm_shell_op(uint32_t id, int op, int x, int y, int fw, int fh);   /* wm.c */

struct shl { int used; uint32_t id; struct ui_layer *l; uint32_t *px; size_t bytes; };
static struct shl lys[NLAYER];
static int state;                      /* 0 no shell, 1 hello, 2 ready */
static uint32_t proto;
static int start_open, grab;
static uint32_t hover_id;
struct btn { uint32_t kind, key; int x, y, w, h; };
static struct btn btns[48];
static int nbtns;
struct deco { int used; uint32_t win; int buf; uint32_t *px; size_t bytes; int stride; int icon; uint32_t rev; int drawn_w; uint32_t drawn_rev; };
static struct deco decos[32];
static uint32_t deco_rev;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void ev_put(uint32_t op, const void *p, uint32_t len)
{
    uint8_t h[4];
    wr32(h, op);
    comp_send2(WMQ_SHEV, h, 4, p, len);
}
void comp_shell_ev(uint32_t op, const void *p, uint32_t len) { if (state >= 1) ev_put(op, p, len); }

int devshell_on(void) { return state >= 1; }
int devshell_wm(void) { return state == 2 && proto >= 2; }
int devshell_grab(void) { return devshell_wm() ? grab : 0; }
int devshell_menu(int x, int y, const struct ui_menu_item *items, int n, const char *title, struct ui_window *win,
                  void (*cb)(void *, int, int), void *arg, int min_w, int above_y)
{
    (void)x; (void)y; (void)items; (void)n; (void)title; (void)win; (void)cb; (void)arg; (void)min_w; (void)above_y;
    return 0;                                       /* our own menus (wm.c's) */
}

/* ------------------------------------------------------------------ layers */
static struct shl *ly_of(uint32_t id) { return id && id < NLAYER && lys[id].used ? &lys[id] : 0; }
static struct shl *ly_of_layer(struct ui_layer *l)
{
    for (int i = 1; i < NLAYER; i++) if (lys[i].used && lys[i].l == l) return &lys[i];
    return 0;
}
int devshell_is_layer(struct ui_layer *l) { return l && state && ly_of_layer(l) != 0; }

static void tb_marks(void);
static void ly_free(struct shl *s)
{
    if (!s || !s->used) return;
    int tb = s->l && s->l->kind == LK_TASKBAR;
    if (s->l) wm_layer_free(s->l);
    comp_buf_unmap(s->px, s->bytes);
    if (hover_id == s->id) hover_id = 0;
    memset(s, 0, sizeof *s);
    if (tb) tb_marks();
}

static void layers_free_all(void)
{
    for (int i = 1; i < NLAYER; i++) ly_free(&lys[i]);
    hover_id = 0;
}

static void rq_layer(const uint8_t *p, uint32_t len)
{
    if (len < 48) return;
    uint32_t id = rd32(p), kind = rd32(p + 4);
    int x = (int)rd32(p + 8), y = (int)rd32(p + 12), w = (int)rd32(p + 16), h = (int)rd32(p + 20);
    int buf = (int)rd32(p + 44);
    if (!id || id >= NLAYER || w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    ly_free(&lys[id]);
    size_t bytes = (size_t)w * (size_t)h * 4;
    uint32_t *px = comp_buf_map(buf, bytes);
    if (!px) return;
    struct ui_layer *l = wm_layer_new_ext((int)kind, x, y, w, h, (int)rd32(p + 24), px);
    if (!l) { comp_buf_unmap(px, bytes); return; }
    l->radius = (int)rd32(p + 28);
    l->shadow = (int)rd32(p + 32);
    l->visible = rd32(p + 36) != 0;
    l->owner = 0;
    struct shl *s = &lys[id];
    s->used = 1;
    s->id = id;
    s->l = l;
    s->px = px;
    s->bytes = bytes;
    if (l->visible) wm_layer_damage(l);
    if (l->kind == LK_TASKBAR) tb_marks();
}

static void anim_hide(struct ui_layer *l) { wm_layer_show(l, 0); }
static void anim_free(struct ui_layer *l)
{
    struct shl *s = ly_of_layer(l);
    if (s) ly_free(s);
    else wm_layer_free(l);
}

static void rq_anim(const uint8_t *p, uint32_t len)
{
    if (len < 56) return;
    struct shl *s = ly_of(rd32(p));
    if (!s) return;
    struct ui_rect from = { (int)rd32(p + 12), (int)rd32(p + 16), (int)rd32(p + 20), (int)rd32(p + 24) };
    struct ui_rect to = { (int)rd32(p + 28), (int)rd32(p + 32), (int)rd32(p + 36), (int)rd32(p + 40) };
    uint32_t then = rd32(p + 52);
    if (!s->l->visible) s->l->visible = 1;
    wm_layer_animate(s->l, (int)rd32(p + 4), wm_anim_ms((int)rd32(p + 8)), from, to, (int)rd32(p + 44), (int)rd32(p + 48),
                     then == 2 ? anim_free : then == 1 ? anim_hide : 0);
}

/* ------------------------------------------------------------------ title bars */
static int win_slot(struct ui_window *w) { return (int)((uintptr_t)wm_handle(w) & 0xFF) - 1; }

static void deco_free(int sl)
{
    struct deco *d = &decos[sl];
    if (!d->used) return;
    comp_buf_unmap(d->px, d->bytes);
    struct wmio_buf q = { 1, (uint32_t)sl, 0, 0, 0 };
    dv_syscall(16, comp_wm_fd, WMIO_BUF, (long)&q, 0, 0, 0);
    memset(d, 0, sizeof *d);
}

static void decos_free_all(void)
{
    for (int i = 0; i < 32; i++) {
        if (!decos[i].used) continue;
        struct ui_window *w = wm_win((ui_window *)(uintptr_t)decos[i].win);
        if (w) w->frame_dirty = 1;                  /* our own title bar again */
        deco_free(i);
    }
}

static void deco_icons(struct deco *d, int icon)
{
    ui_gc g;
    uint32_t *px = d->px + (size_t)UI_TITLE_H * (size_t)d->stride;
    for (int y = 0; y < 48; y++) memset(px + (size_t)y * (size_t)d->stride, 0, 64 * 4);
    if (icon > 0) {
        gfx_gc_init(&g, px, d->stride, 64, 48, 1);
        ui_icon(&g, icon, 16, 0, 0);
        ui_icon(&g, icon, 48, 16, 0);
    }
    d->icon = icon;
    d->rev = ++deco_rev;
    comp_wins_dirty();
}

static void decos_tick(void)
{
    if (!devshell_wm()) return;
    for (int i = 0; i < 32; i++)
        if (decos[i].used && !wm_win((ui_window *)(uintptr_t)decos[i].win)) deco_free(i);
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        int sl = win_slot(w);
        if (sl < 0 || sl >= 32 || w->closing || !wm_content_top(w)) continue;
        struct deco *d = &decos[sl];
        uint32_t id = (uint32_t)(uintptr_t)wm_handle(w);
        if (d->used && d->win != id) deco_free(sl);
        if (!d->used) {
            int stride = wm_screen_w();
            size_t bytes = (size_t)stride * SH_DECO_ROWS * 4;
            struct wmio_buf q = { 1, (uint32_t)sl, bytes, 0, 0 };
            if (dv_syscall(16, comp_wm_fd, WMIO_BUF, (long)&q, 0, 0, 0) < 0) continue;
            uint32_t *px = comp_buf_map((int)q.id, bytes);
            if (!px) continue;
            d->used = 1;
            d->win = id;
            d->buf = (int)q.id;
            d->px = px;
            d->bytes = bytes;
            d->stride = stride;
            deco_icons(d, w->icon);
            uint8_t b[20];
            wr32(b, comp_ext_handle(w));
            wr32(b + 4, (uint32_t)(SH_DECO_MAP + sl));
            wr32(b + 8, (uint32_t)stride);
            wr32(b + 12, SH_DECO_ROWS);
            wr32(b + 16, d->rev);
            ev_put(SHE_DECO, b, sizeof b);
        } else if (d->icon != w->icon) deco_icons(d, w->icon);
    }
}

uint32_t comp_shell_deco_rev(struct ui_window *w)
{
    int sl = win_slot(w);
    return sl >= 0 && sl < 32 && decos[sl].used && decos[sl].win == (uint32_t)(uintptr_t)wm_handle(w) ? decos[sl].rev : 0;
}

int devshell_deco_paint(struct ui_window *w, uint32_t *px, int stride)
{
    if (!devshell_wm() || !w) return 0;
    int sl = win_slot(w);
    if (sl < 0 || sl >= 32) return 0;
    struct deco *d = &decos[sl];
    if (!d->used || d->win != (uint32_t)(uintptr_t)wm_handle(w) || d->drawn_w != w->cw || !d->drawn_rev) return 0;
    for (int y = 0; y < UI_TITLE_H; y++)
        memcpy(px + (size_t)y * (size_t)stride, d->px + (size_t)y * (size_t)d->stride, (size_t)w->cw * 4);
    return 1;
}

/* ------------------------------------------------------------------ the shell's window requests (WME_SHREQ) */
void comp_shell_req(const uint8_t *m, uint32_t mlen)
{
    if (mlen < 4) return;
    uint32_t op = rd32(m);
    const uint8_t *p = m + 4;
    uint32_t len = mlen - 4;
    switch (op) {
    case SHQ_LAYER: rq_layer(p, len); break;
    case SHQ_LFREE: if (len >= 4) ly_free(ly_of(rd32(p))); break;
    case SHQ_DAMAGE: {
        struct shl *s = len >= 20 ? ly_of(rd32(p)) : 0;
        if (!s) break;
        int w = (int)rd32(p + 12), h = (int)rd32(p + 16);
        if (w <= 0 || h <= 0) wm_layer_damage(s->l);
        else wm_layer_damage_rect(s->l, (int)rd32(p + 4), (int)rd32(p + 8), w, h);
        break;
    }
    case SHQ_LSET: {
        struct shl *s = len >= 20 ? ly_of(rd32(p)) : 0;
        if (!s) break;
        if (len >= 28 && ((int)rd32(p + 20) != s->l->radius || (int)rd32(p + 24) != s->l->shadow)) {
            wm_layer_damage(s->l);
            s->l->radius = (int)rd32(p + 20);
            s->l->shadow = (int)rd32(p + 24);
            wm_layer_damage(s->l);
        }
        wm_layer_move(s->l, (int)rd32(p + 4), (int)rd32(p + 8));
        wm_layer_show(s->l, rd32(p + 12) != 0);
        if (rd32(p + 16)) wm_layer_raise(s->l);
        break;
    }
    case SHQ_ANIM: rq_anim(p, len); break;
    case SHQ_BUTTONS: {
        uint32_t n = len >= 4 ? rd32(p) : 0;
        if (n > 48) n = 48;
        if (len < 4 + n * 24) break;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *e = p + 4 + i * 24;
            btns[i] = (struct btn){ rd32(e), rd32(e + 4), (int)rd32(e + 8), (int)rd32(e + 12), (int)rd32(e + 16), (int)rd32(e + 20) };
        }
        nbtns = (int)n;
        break;
    }
    case SHQ_STARTST: if (len >= 4) start_open = rd32(p) != 0; break;
    case SHQ_WALLPAPER: {
        struct shl *s = len >= 4 ? ly_of(rd32(p)) : 0;
        uint8_t b[8];
        if (!s || s->l->kind != LK_DESKTOP || !wm_wallpaper) break;
        int w = s->l->w < vga_w ? s->l->w : vga_w, h = s->l->h < vga_h ? s->l->h : vga_h;
        for (int y = 0; y < h; y++)
            memcpy(s->l->px + (size_t)y * (size_t)s->l->w, wm_wallpaper + (size_t)y * (size_t)vga_w, (size_t)w * 4);
        wr32(b, s->id);
        wr32(b + 4, (uint32_t)wm_wallpaper_is_image());
        ev_put(SHE_WALLPAPER, b, sizeof b);
        break;
    }
    case SHQ_GRAB: if (len >= 4) grab = (int)(rd32(p) & 3); break;
    case SHQ_DECO: {
        if (len < 12) break;
        ui_window *h = comp_int_handle(rd32(p));
        struct ui_window *w = wm_win(h);
        int sl = w ? win_slot(w) : -1;
        if (sl < 0 || sl >= 32 || !decos[sl].used || decos[sl].win != (uint32_t)(uintptr_t)h) break;
        decos[sl].drawn_w = (int)rd32(p + 4);
        decos[sl].drawn_rev = rd32(p + 8);
        w->frame_dirty = 1;
        break;
    }
    case SHQ_ACTIVATE: {
        if (len < 8) break;
        ui_window *h = comp_int_handle(rd32(p));
        struct ui_window *w = wm_win(h);
        if (!w) break;
        if (rd32(p + 4) == 1 || w->minimized) ui_window_focus(h);
        else if (w == wm_focused()) wm_minimize(w);
        else ui_window_focus(h);
        break;
    }
    case SHQ_WOP:
        if (len >= 24 && rd32(p + 4) == SH_WOP_TRAY) {      /* a click on a program's tray icon (wl_tray.h) */
            comp_tray_click(rd32(p), (int)rd32(p + 8), rd32(p + 12), (int)rd32(p + 16), (int)rd32(p + 20));
            break;
        }
        if (len >= 24)
            wm_shell_op((uint32_t)(uintptr_t)comp_int_handle(rd32(p)), (int)rd32(p + 4), (int)rd32(p + 8), (int)rd32(p + 12),
                        (int)rd32(p + 16), (int)rd32(p + 20));
        break;
    }
}

/* WME_SHELL: the shell came, is ready, or went */
void comp_shell_state(uint32_t st, uint32_t pr)
{
    if (st == 0 && state) {
        state = 0;                             /* nothing more for it (tb_marks) */
        layers_free_all();
        decos_free_all();
        start_open = 0;
        nbtns = 0;
        grab = 0;
    }
    if (st == 1 && state == 0) { decos_free_all(); }
    state = (int)st;
    proto = pr;
    comp_tray_shell(st >= 1);                  /* the programs' tray icons again for a new shell (wl_tray.h) */
    comp_wins_dirty();
    if (st == 1) comp_shell_screen();          /* after the kernel's own size, which the hello got */
}

/* The shell (taskbar, Start menu, desktop) draws at the canvas's 0,0.  The kernel tells it the kernel's screen size at its
 * hello; then the shell gets the primary's size, here, when it says hello and whenever
 * the outputs are set up again.  Only a primary at 0,0 (Settings > Displays puts the main screen there). */
/* wm-tiling: every monitor and its work area (SHE_OUTPUTS), the primary first: the shell snaps and tiles windows on the
 * monitor they are on.  An older shell leaves the event alone. */
static void shell_outputs(void)
{
    uint8_t b[4 + COMP_OUT_MAX * 32 + 4];
    int n = 0, pri = comp_out_primary();
    for (int k = 0; k < comp_nout && n < COMP_OUT_MAX; k++) {
        int i = k == 0 ? pri : k == pri ? 0 : k;            /* the primary first */
        int v[8];
        comp_out_rect(i, 0, UI_TB_H, &v[0], &v[1], &v[2], &v[3]);
        comp_out_rect(i, 1, UI_TB_H, &v[4], &v[5], &v[6], &v[7]);
        if (v[2] <= 0 || v[3] <= 0) continue;
        for (int j = 0; j < 8; j++) wr32(b + 4 + n * 32 + j * 4, (uint32_t)v[j]);
        n++;
    }
    wr32(b, (uint32_t)n);
    wr32(b + 4 + n * 32, SH_OUTS_TASKBARS);                /* multimon-taskbar: a taskbar on every monitor is welcome */
    ev_put(SHE_OUTPUTS, b, 4 + (uint32_t)n * 32 + 4);
}

/* multimon-taskbar: an output has a taskbar of the shell when one of its taskbar layers stands in the lower half of it (a layer is
 * made where it stays: the arrival only moves it, and that is not looked at).  The work area there leaves room for it (comp_out_rect):
 * the shell hears the new work areas, maximised windows fit them again.  The primary keeps its room as before, with or without one. */
static void tb_marks(void)
{
    int changed = 0;
    for (int i = 0; i < comp_nout; i++) {
        struct comp_out *o = &comp_outs[i];
        int on = 0;
        for (int k = 1; k < NLAYER && !on; k++) {
            struct ui_layer *l = lys[k].used ? lys[k].l : 0;
            if (!l || l->kind != LK_TASKBAR) continue;
            int cx = l->x + l->w / 2;
            on = cx >= o->x && cx < o->x + o->w && l->y >= o->y + o->h / 2 && l->y < o->y + o->h;
        }
        if (on != o->tb) { o->tb = on; changed = 1; }
    }
    if (!changed || comp_nout < 2) return;
    int n = 0;
    for (int i = 0; i < comp_nout; i++) n += comp_outs[i].tb;
    klog(KLOG_INFO, "comp: taskbars on %d of %d outputs", n, comp_nout);
    if (state) shell_outputs();
    wm_refit_max();
}

void comp_shell_screen(void)
{
    if (!state || comp_nout <= 0) return;
    for (int i = 0; i < comp_nout; i++) comp_outs[i].tb = 0;     /* the outputs were set up again: found again from the layers */
    tb_marks();
    shell_outputs();
    const struct comp_out *o = &comp_outs[comp_out_primary()];
    if (o->x || o->y || o->w < 320 || o->h < 200 || o->w > 4096 || o->h > 4096) return;
    uint8_t b[16];
    wr32(b, (uint32_t)o->w);
    wr32(b + 4, (uint32_t)o->h);
    wr32(b + 8, (uint32_t)(o->h - UI_TB_H));
    wr32(b + 12, UI_TB_H);
    ev_put(SHE_SCREEN, b, sizeof b);
}

void comp_shell_tick(void) { decos_tick(); }

/* the display scale changed: the title-bar buffers have a new height (SH_DECO_ROWS follows UI_TITLE_H), so they
 * are made again and announced to the shell; every frame is drawn again */
void comp_shell_rescale(void)
{
    klog(KLOG_INFO, "comp: display scale %d%%", ui_scale());
    decos_free_all();
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        if (w->L && !w->closing && !(w->flags & UI_WIN_FULLSCREEN)) wm_layer_resize(w->L, w->cw, wm_content_top(w) + w->ch);
        w->frame_dirty = 1;
    }
    wm_damage_all();
}

/* ------------------------------------------------------------------ pointer and keys for the shell */
static struct ui_layer *shell_layer_at(int x, int y, uint32_t *id)
{
    struct ui_layer *l = wm_layer_at(x, y);
    struct shl *s = l ? ly_of_layer(l) : 0;
    *id = s ? s->id : 0;
    return s ? l : 0;
}

static void mouse_rec(uint32_t id, struct ui_layer *l, const struct input_event *ev, int x, int y, int clicks)
{
    uint8_t b[40];
    wr32(b, id);
    wr32(b + 4, (uint32_t)(x - (l ? l->x : 0)));
    wr32(b + 8, (uint32_t)(y - (l ? l->y : 0)));
    wr32(b + 12, (uint32_t)x);
    wr32(b + 16, (uint32_t)y);
    wr32(b + 20, ev ? ev->mouse.buttons : 0);
    wr32(b + 24, ev ? ev->mouse.changed : 0);
    wr32(b + 28, (uint32_t)(ev ? ev->mouse.wheel : 0));
    wr32(b + 32, (uint32_t)clicks);
    wr32(b + 36, input_mods());
    ev_put(SHE_MOUSE, b, sizeof b);
}

void devshell_winptr(struct ui_window *w, int part, const struct input_event *ev, int x, int y, int clicks)
{
    if (!devshell_wm() || !w) return;
    uint8_t b[40];
    wr32(b, comp_ext_handle(w));
    wr32(b + 4, (uint32_t)part);
    wr32(b + 8, (uint32_t)(x - w->x));
    wr32(b + 12, (uint32_t)(y - w->y));
    wr32(b + 16, (uint32_t)x);
    wr32(b + 20, (uint32_t)y);
    wr32(b + 24, ev ? ev->mouse.buttons : 0);
    wr32(b + 28, ev ? ev->mouse.changed : 0);
    wr32(b + 32, (uint32_t)clicks);
    wr32(b + 36, input_mods());
    ev_put(SHE_WINPTR, b, sizeof b);
}

void devshell_grab_mouse(const struct input_event *ev, int x, int y, int clicks)
{
    uint32_t id;
    struct ui_layer *l = shell_layer_at(x, y, &id);
    mouse_rec(id, l, ev, x, y, clicks);
}

void devshell_hotkey(int key)
{
    uint8_t b[4];
    wr32(b, (uint32_t)key);
    if (key == 1 || key == 2) grab |= 2;           /* Alt's release must reach the shell */
    ev_put(SHE_HOTKEY, b, sizeof b);
}

int devshell_key_fwd(const struct input_key *k)
{
    ev_put(SHE_KEY, k, sizeof *k);
    return 1;
}

int devshell_mouse(const struct input_event *ev, int x, int y)
{
    if (!state) return 0;
    uint32_t id;
    struct ui_layer *l = shell_layer_at(x, y, &id);
    if (hover_id && hover_id != id) {               /* the pointer left a shell layer */
        uint8_t b[40];
        memset(b, 0, sizeof b);
        wr32(b, hover_id);
        wr32(b + 4, (uint32_t)-1);
        wr32(b + 8, (uint32_t)-1);
        wr32(b + 12, (uint32_t)x);
        wr32(b + 16, (uint32_t)y);
        if (ly_of(hover_id)) ev_put(SHE_MOUSE, b, sizeof b);
        hover_id = 0;
    }
    if (!l) return 0;
    if (!ev && hover_id == id) return 1;
    hover_id = id;
    mouse_rec(id, l, ev, x, y, 1);
    return 1;
}

void devshell_desktop_mouse(const struct input_event *ev, int x, int y, int clicks)
{
    if (!state) return;
    uint32_t id;
    struct ui_layer *l = shell_layer_at(x, y, &id);
    if (!l) { mouse_rec(0, 0, ev, x, y, clicks); return; }   /* no desktop layer yet: layer 0, screen coordinates */
    mouse_rec(id, l, ev, x, y, clicks);
}

int devshell_hit(int x, int y)
{
    for (int i = 1; i < NLAYER; i++) {
        struct shl *s = &lys[i];
        if (!s->used || s->l->kind != LK_TASKBAR || !s->l->visible) continue;
        struct ui_layer *l = s->l;
        int lx = x - l->x, ly = y - l->y;
        if (lx < 0 || ly < 0 || lx >= l->w || ly >= l->h) continue;
        if (!l->argb || (l->px[(size_t)ly * (size_t)l->pw + (size_t)lx] >> 24)) return 1;
    }
    return 0;
}

void devshell_start(int action)
{
    if (!state) return;
    if (!action && !start_open) return;
    uint8_t b[4];
    wr32(b, (uint32_t)action);
    ev_put(SHE_START, b, sizeof b);
    if (!action) start_open = 0;
}

int devshell_start_open(void) { return state && start_open; }

int devshell_key(const struct input_key *k)
{
    if (!state || !start_open) return 0;
    ev_put(SHE_KEY, k, sizeof *k);
    return 1;
}

void devshell_button_rect(struct ui_window *w, struct ui_rect *r)
{
    r->w = 0;
    uint32_t hid = w ? comp_ext_handle(w) : 0;
    for (int i = 0; i < nbtns; i++) {
        struct btn *b = &btns[i];
        int match = w ? b->kind == 3 && b->key == hid : b->kind == 1;
        if (match) { r->x = b->x; r->y = b->y; r->w = b->w; r->h = b->h; return; }
    }
}
