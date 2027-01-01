/* wm.c -- the window manager and compositor; The heart
 * of dv-compositor (ring 3).
 *
 * the frames go to the kernel's back buffer (mmap of /dev/fb) and
 * the screen with FBIO_PRESENTV (comp_sys.c: the kernel flips or copies them
 * with the display driver's engine, as before); the pointer is the kernel's
 * (kcursor.c: it moves with the input, here we pick its shape).  The bands
 * of a big frame are composed by helper threads (comp_sys.c smp_run).
 *
 * Every window, the taskbar, the start menu, menus, toasts and the Alt+Tab
 * overlay is a layer: a surface of its own (its backing store) plus where it
 * is drawn, how opaque, its corner radius and its shadow.  Apps paint into
 * their window's surface when asked (UI_EV_PAINT); the compositor only ever
 * recomposes damaged rectangles: wallpaper, then each layer's shadow and
 * surface bottom to top, split into bands of rows across every CPU
 * (smp_run), then copies the rectangles to the screen and puts the pointer
 * back on top.  Nothing damaged = nothing drawn, so an idle desktop sleeps.
 *
 * Window handles are encoded (generation << 8 | slot + 1) so a stale handle
 * is recognised (ui_window_alive) and ignored everywhere.  Closing is
 * deferred to the next tick: DESTROY goes out there, while the layer lives
 * on for the close animation. */
#pragma GCC optimize ("Os", "no-tree-loop-distribute-patterns")
#include "ui_priv.h"
#include "devshell.h"
#include "input.h"
#include "comp.h"
#include "comp_out.h"     /* multimon: the outputs */
#include "lock.h"         /* the sign-in screen and the lock */
#include "comp_sess.h"    /* the sessions of the accounts */
#include "utf8cut.h"      /* titles cut at a character */
void smp_run(void (*fn)(int part, int parts, void *arg), void *arg);   /* comp_sys.c: helper threads */
struct module;                    /* comp_sys.c: no modules in ring 3 (w->mod is never set) */
long mod_call(struct module *m, const void *fn, long a, long b, long c, long d);
int  mod_on_gone(void (*fn)(struct module *m, int handover));
int  update_toast_click(struct ui_layer *l, int x, int y);

/* ------------------------------------------------------------------ state */
#define LAYER_MAX 64
#define WIN_MAX   32
#define DMG_MAX   48
#define TIMER_MAX 48

static struct ui_layer layers[LAYER_MAX];
static struct ui_layer *zl[LAYER_MAX];          /* bottom to top */
static int nz;
static struct ui_window wins[WIN_MAX];
static uint32_t win_seq;
static struct ui_window *focus_win;
static struct ui_rect dmg[DMG_MAX];
static int ndmg;
uint32_t *wm_wallpaper;
static int wp_is_image;
int wm_compose_us_last;
int install_active(void);       /* install.c: installer mode, its screen is all that shows (desktop.c) */
int ui_launching_app;
int wm_build_requested;
static int present_on;                          /* off until the intro hands over */
static int scr_w, scr_h;

struct ui_timer_rec { ui_window *win; int id; uint32_t interval; uint64_t due; int repeat; };
static struct ui_timer_rec timers[TIMER_MAX];

/* pointer and dragging */
static int ptr_x, ptr_y;
static uint8_t ptr_btn;
static struct ui_window *cap_win;               /* pressed in its content */
static int drag_kind;                           /* 1 move, 2 resize (edge bits in drag_edges) */
static int drag_edges;                          /* 1 left 2 right 4 top 8 bottom */
static struct ui_window *drag_win;
static int drag_dx, drag_dy;
static struct ui_rect drag_r0;
static int drag_px, drag_py;
static uint64_t last_click_t;
static int last_click_x, last_click_y, last_click_btn, click_count;
static int super_alone;
/* fullscreen windows (wm_fullscreen) */
static struct { int cw, ch, x, y, max; } fs_was[WIN_MAX];   /* before: the content's size, the place, maximised */
static int fs_cover;                            /* the focused window has the whole screen: no taskbar */
static void fs_update(void);
static int fs_hides(const struct ui_layer *l);

/* ------------------------------------------------------------------ helpers */
void ui_mk(const char *fmt, ...)
{
    if (!wl_log_ok()) return;
    char b[UI_MKR_MAX + 2];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b - 1, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_INFO, "%s", b);
}

int ui_ease(int t)
{
    if (t <= 0) return 0;
    if (t >= 1024) return 1024;
    int u = 1024 - t;                    /* 1 - (1-t)^3 */
    return 1024 - (int)((int64_t)u * u / 1024 * u / 1024);
}

uint64_t wm_now(void) { return clock_ms(); }

int ui_anim_scale = 1;
int wm_anim_ms(int ms)
{
    if (!ui_cur_theme.animations) return 0;
    return ms * ui_anim_scale;
}

int wm_screen_w(void) { return scr_w; }
/* multimon (docs/multi-monitor.md): the output a window is on (most of its frame; 0: the primary) and
 * its rectangle; work = 1: without the taskbar, which is on the primary.  With one output this is the
 * screen, (0, 0, scr_w, scr_h) or (0, 0, scr_w, wm_work_h()) as before. */
static void out_area_of(int x, int y, int w, int h, int work, struct ui_rect *r)
{
    comp_out_rect(comp_out_of_rect(x, y, w, h), work, UI_TB_H, &r->x, &r->y, &r->w, &r->h);
}
static void out_area(struct ui_window *w, int work, struct ui_rect *r)
{
    if (!w) { comp_out_rect(comp_out_primary(), work, UI_TB_H, &r->x, &r->y, &r->w, &r->h); return; }
    out_area_of(w->x, w->y, w->cw, wm_content_top(w) + w->ch, work, r);
}
void wm_out_size(struct ui_window *h, int work, int *w, int *hh)
{
    struct ui_rect r;
    out_area(h ? wm_win(h) : 0, work, &r);
    *w = r.w; *hh = r.h;
}
int wm_work_h(void) { return scr_h - UI_TB_H; }
void ui_screen_size(int *w, int *h) { if (w) *w = scr_w; if (h) *h = scr_h; }

/* ------------------------------------------------------------------ damage */
static void damage_add(int x, int y, int w, int h)
{
    struct ui_rect r = { x, y, w, h }, s = { 0, 0, scr_w, scr_h };
    if (!ui_rect_isect(&r, &r, &s)) return;
    for (int i = 0; i < ndmg; i++) {
        struct ui_rect u = dmg[i];
        ui_rect_union(&u, &r);
        /* merge when the union wastes little */
        if ((int64_t)u.w * u.h <= ((int64_t)dmg[i].w * dmg[i].h + (int64_t)r.w * r.h) * 5 / 4) { dmg[i] = u; return; }
    }
    if (ndmg == DMG_MAX) {
        for (int i = 1; i < ndmg; i++) ui_rect_union(&dmg[0], &dmg[i]);
        ndmg = 1;
        ui_rect_union(&dmg[0], &r);
        return;
    }
    dmg[ndmg++] = r;
}

/* the lock: behind the lock nothing changes on the screen */
void wm_damage(int x, int y, int w, int h) { if (!lock_is_on) damage_add(x, y, w, h); }
void wm_lock_damage(int x, int y, int w, int h) { damage_add(x, y, w, h); }
void wm_damage_all(void) { ndmg = 0; damage_add(0, 0, scr_w, scr_h); }

/* ------------------------------------------------------------------ layers */
static void layer_extent(struct ui_layer *l, struct ui_rect *e)
{
    *e = l->dr;
    if (l->shadow) gfx_shadow_extent(l->shadow, e);
}

static void shd_dirty(const struct ui_layer *l, int x, int y, int w, int h);

void wm_layer_damage(struct ui_layer *l)
{
    struct ui_rect e;
    if (l) shd_dirty(l, 0, 0, 0, 0);
    if (!l || !l->visible) return;
    layer_extent(l, &e);
    wm_damage(e.x, e.y, e.w, e.h);
}

void wm_layer_damage_rect(struct ui_layer *l, int x, int y, int w, int h)
{
    if (l) shd_dirty(l, x, y, w, h);
    if (!l || !l->visible) return;
    if (l->anim || l->dr.w != l->w || l->dr.h != l->h) { wm_layer_damage(l); return; }
    wm_damage(l->dr.x + x, l->dr.y + y, w, h);
}

static void z_remove(struct ui_layer *l)
{
    int j = 0;
    for (int i = 0; i < nz; i++) if (zl[i] != l) zl[j++] = zl[i];
    nz = j;
}

static void z_insert_top(struct ui_layer *l)
{
    int at = nz;
    while (at > 0 && zl[at - 1]->band > l->band) at--;
    for (int i = nz; i > at; i--) zl[i] = zl[i - 1];
    zl[at] = l;
    nz++;
}

/* the graphics engine cannot reach the shell's own buffers (dv-shell draws the desktop into a
 * layer of its own, the whole screen behind every window), so the desktop layer gets a copy in the engine's
 * pool, brought up to date from the shell's damage (SHQ_DAMAGE -> wm_layer_damage_rect) before the engine
 * copies from it.  The wallpaper, which that layer hides, leaves the pool to make room. */
#define SHD_MAX 2
static struct { const uint32_t *ext; uint32_t *copy; int pw, h; struct ui_rect dirty; int any; } shd[SHD_MAX];

static int shd_find(const uint32_t *ext)
{
    for (int i = 0; i < SHD_MAX; i++) if (shd[i].copy && shd[i].ext == ext) return i;
    return -1;
}

static void shd_dirty(const struct ui_layer *l, int x, int y, int w, int h)
{
    int i;
    if (!l->ext || (i = shd_find(l->px)) < 0) return;
    struct ui_rect r = { x, y, w, h }, all = { 0, 0, shd[i].pw, shd[i].h }, c;
    if (w <= 0 || h <= 0) r = all;
    if (!ui_rect_isect(&c, &r, &all)) return;
    if (shd[i].any) ui_rect_union(&shd[i].dirty, &c);
    else shd[i].dirty = c;
    shd[i].any = 1;
}

static void shd_drop(const uint32_t *ext)
{
    int i = shd_find(ext);
    if (i < 0) return;
    gxa_free(shd[i].copy);
    memset(&shd[i], 0, sizeof shd[i]);
}

/* the pool's copy of an opaque shell layer, up to date, or 0 */
static const uint32_t *shd_src(const struct ui_layer *l)
{
    if (!l->ext || l->kind != LK_DESKTOP || !gxa_ready()) return 0;
    int i = shd_find(l->px);
    if (i < 0) {
        for (i = 0; i < SHD_MAX && shd[i].copy; i++) {}
        if (i == SHD_MAX) return 0;
        size_t n = (size_t)l->pw * (size_t)l->h * 4;
        if (gxa_in_pool(wm_wallpaper, 4)) {     /* hidden behind the desktop: room for the copy */
            uint32_t *wp = kmalloc((size_t)vga_w * (size_t)vga_h * 4);
            if (wp) {
                wm_worker_wait();
                memcpy(wp, wm_wallpaper, (size_t)vga_w * (size_t)vga_h * 4);
                gxa_free(wm_wallpaper);
                wm_wallpaper = wp;
            }
        }
        uint32_t *c = gxa_alloc(n);
        if (!c) return 0;
        shd[i].ext = l->px; shd[i].copy = c; shd[i].pw = l->pw; shd[i].h = l->h;
        shd[i].dirty = (struct ui_rect){ 0, 0, l->pw, l->h };
        shd[i].any = 1;
        klog(KLOG_INFO, "gxa: the shell's desktop (%dx%d) gets a copy in the engine's pool", l->w, l->h);
    }
    if (shd[i].pw != l->pw || shd[i].h < l->h) return 0;
    if (shd[i].any) {
        const struct ui_rect *d = &shd[i].dirty;
        for (int y = d->y; y < d->y + d->h; y++)
            memcpy(shd[i].copy + (size_t)y * (size_t)shd[i].pw + (size_t)d->x, l->px + (size_t)y * (size_t)l->pw + (size_t)d->x, (size_t)d->w * 4);
        shd[i].any = 0;
    }
    return shd[i].copy;
}

static struct ui_layer *layer_new(int kind, int x, int y, int w, int h, int argb, uint32_t *ext)
{
    struct ui_layer *l = 0;
    if (kind != LK_WINDOW && install_active()) return 0;  /* installer mode: no taskbar, menus, toasts, tips */
    for (int i = 0; i < LAYER_MAX; i++) if (!layers[i].used) { l = &layers[i]; break; }
    if (!l || w <= 0 || h <= 0) return 0;
    memset(l, 0, sizeof *l);
    if (ext) {
        l->px = ext;
        l->ext = 1;
    } else {
        l->px = gxa_alloc((size_t)w * (size_t)h * 4);   /* where the graphics engine reaches it */
        if (!l->px) l->px = kmalloc((size_t)w * (size_t)h * 4);
        if (!l->px) return 0;
        memset(l->px, 0, (size_t)w * (size_t)h * 4);
    }
    l->used = 1;
    l->kind = kind;
    l->band = kind == LK_DESKTOP ? 0 : kind;           /* the shell's desktop under every window */
    l->x = x; l->y = y; l->w = w; l->h = h;
    l->pw = w; l->ph = h;
    l->argb = argb;
    l->opacity = 256;
    l->dr.x = x; l->dr.y = y; l->dr.w = w; l->dr.h = h;
    l->da = 256;
    z_insert_top(l);
    return l;
}

struct ui_layer *wm_layer_new(int kind, int x, int y, int w, int h, int argb) { return layer_new(kind, x, y, w, h, argb, 0); }
struct ui_layer *wm_layer_new_ext(int kind, int x, int y, int w, int h, int argb, uint32_t *px)
{
    return px ? layer_new(kind, x, y, w, h, argb, px) : 0;
}

void wm_layer_free(struct ui_layer *l)
{
    if (!l || !l->used) return;
    wm_layer_damage(l);
    z_remove(l);
    wm_worker_wait();                        /* its pixels may be in the worker's frame */
    if (l->ext) shd_drop(l->px);
    if (!l->ext && !gxa_free(l->px)) kmfree(l->px);
    memset(l, 0, sizeof *l);
}

/* ptr-offset (the test PC, DeviBuilder): an animation that ends on the layer's own rect (opening, maximising, restoring,
 * sliding up) must follow a move or a resize while it runs.  It ended on the rect from before: the taskbar's DeviBuilder
 * button moves the window it started above itself (sh_taskbar.c's db_tick) within the 180 ms of its opening, so the window
 * was drawn where it had opened and the pointer found it where it was moved to (a click 152 px right and 108 px down of the
 * place it was meant for, the close box answering beside the drawn one).  A resize then left it drawn scaled.  Animations
 * that end elsewhere (to the taskbar, a close) are left as they are. */
static int anim_ends_home(const struct ui_layer *l)
{
    return l->anim && l->r1.x == l->x && l->r1.y == l->y && l->r1.w == l->w && l->r1.h == l->h;
}

int wm_layer_resize(struct ui_layer *l, int w, int h)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if ((w > l->pw || h > l->ph) && l->ext) return -EINVAL;   /* not ours to grow */
    if (w > l->pw || h > l->ph) {
        int nw = w > l->pw ? (w + 255) & ~255 : l->pw, nh = h > l->ph ? (h + 127) & ~127 : l->ph;
        if (nw > scr_w + 64 && w <= scr_w + 64) nw = scr_w + 64;
        if (nh > scr_h + 64 && h <= scr_h + 64) nh = scr_h + 64;
        uint32_t *p = gxa_alloc((size_t)nw * (size_t)nh * 4);
        if (!p) p = kmalloc((size_t)nw * (size_t)nh * 4);
        if (!p) return -ENOMEM;
        memset(p, 0, (size_t)nw * (size_t)nh * 4);
        wm_worker_wait();
        if (!gxa_free(l->px)) kmfree(l->px);
        l->px = p;
        l->pw = nw; l->ph = nh;
    }
    wm_layer_damage(l);
    if (anim_ends_home(l)) { l->r1.w = w; l->r1.h = h; }     /* ptr-offset: the animation ends at the new size */
    l->w = w; l->h = h;
    if (!l->anim) { l->dr.w = w; l->dr.h = h; }
    wm_layer_damage(l);
    return 0;
}

void wm_layer_move(struct ui_layer *l, int x, int y)
{
    if (l->x == x && l->y == y) return;
    wm_layer_damage(l);
    if (anim_ends_home(l)) {                       /* ptr-offset: the animation goes on at the new place */
        int dx = x - l->x, dy = y - l->y;
        l->r0.x += dx; l->r0.y += dy;
        l->r1.x += dx; l->r1.y += dy;
        l->dr.x += dx; l->dr.y += dy;
    }
    l->x = x; l->y = y;
    if (!l->anim) { l->dr.x = x; l->dr.y = y; }
    wm_layer_damage(l);
}

void wm_layer_show(struct ui_layer *l, int on)
{
    if (!l || l->visible == on) return;
    if (!on) wm_layer_damage(l);
    l->visible = on;
    if (on) wm_layer_damage(l);
}

void wm_layer_raise(struct ui_layer *l)
{
    if (!l) return;
    z_remove(l);
    z_insert_top(l);
    wm_layer_damage(l);
}

void wm_layer_gc(struct ui_layer *l, ui_gc *g)
{
    wm_worker_wait();                        /* nobody paints a layer the worker is composing */
    gfx_gc_init(g, l->px, l->pw, l->w, l->h, l->argb);
}

void wm_layer_animate(struct ui_layer *l, int kind, int dur, struct ui_rect from, struct ui_rect to,
                      int a_from, int a_to, void (*done)(struct ui_layer *))
{
    wm_layer_damage(l);
    if (dur <= 0) {
        l->anim = 0;
        l->dr = to;
        l->da = a_to;
        wm_layer_damage(l);
        if (done) done(l);
        return;
    }
    l->anim = kind;
    l->t0 = wm_now();
    l->dur = dur;
    l->r0 = from; l->r1 = to;
    l->a0 = a_from; l->a1 = a_to;
    l->done = done;
    l->dr = from;
    l->da = a_from;
    wm_layer_damage(l);
}

static void layers_tick(void)
{
    uint64_t now = wm_now();
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *l = &layers[i];
        if (!l->used || !l->anim) continue;
        wm_layer_damage(l);
        int t = (int)((now - l->t0) * 1024 / (uint64_t)l->dur);
        if (t >= 1024) {
            l->anim = 0;
            l->dr = l->r1;
            l->da = l->a1;
            wm_layer_damage(l);
            void (*done)(struct ui_layer *) = l->done;
            l->done = 0;
            if (done) done(l);
            continue;
        }
        int e = ui_ease(t);
#define LERP(a, b) ((a) + (int)((int64_t)((b) - (a)) * e / 1024))
        l->dr.x = LERP(l->r0.x, l->r1.x);
        l->dr.y = LERP(l->r0.y, l->r1.y);
        l->dr.w = LERP(l->r0.w, l->r1.w);
        l->dr.h = LERP(l->r0.h, l->r1.h);
        l->da = LERP(l->a0, l->a1);
#undef LERP
        wm_layer_damage(l);
    }
}

int wm_animating(void)
{
    for (int i = 0; i < LAYER_MAX; i++) if (layers[i].used && layers[i].anim) return 1;
    return 0;
}

struct ui_layer *wm_layer_at(int x, int y)
{
    for (int i = nz - 1; i >= 0; i--) {
        struct ui_layer *l = zl[i];
        if (!l->visible || l->kind == LK_TIP) continue;
        if (fs_hides(l)) continue;
        if (l->kind == LK_WINDOW && l->owner && csess_hides(l->owner)) continue;   /* another account's */
        if (l->anim == AN_CLOSE || l->anim == AN_MIN || l->anim == AN_FADE_OUT) continue;
        if (x >= l->x && y >= l->y && x < l->x + l->w && y < l->y + l->h) {
            if (l->kind == LK_TASKBAR && !taskbar_hit(x, y)) continue;   /* the gaps show what is below */
            return l;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ compose */
/* 1 when layer l paints every pixel of r with no
 * blending: opaque surface, full opacity, not scaled, r inside the rows its
 * rounded corners leave alone (the taskbar's islands show what is below) */
static int layer_covers(const struct ui_layer *l, const struct ui_rect *r)
{
    if (!l->visible || l->argb || l->da < 256 || l->kind == LK_TASKBAR || !l->px) return 0;
    if (l->dr.w != l->w || l->dr.h != l->h) return 0;
    int rad = l->radius > 0 ? l->radius : 0;
    return r->x >= l->dr.x && r->x + r->w <= l->dr.x + l->dr.w &&
           r->y >= l->dr.y + rad && r->y + r->h <= l->dr.y + l->dr.h - rad;
}

/* pixel work a window's PAINT handler hands
 * to the worker (wm_paint_defer), run in order before the frame is composed */
#define DP_MAX 32
static struct wm_dpaint dp[DP_MAX];
static int ndp, dp_on;
struct wm_dpaint *wm_paint_defer(void (*fn)(struct wm_dpaint *op), const ui_gc *g)
{
    if (!dp_on || ndp >= DP_MAX || !fn || !g) return 0;
    struct wm_dpaint *op = &dp[ndp++];
    memset(op, 0, sizeof *op);
    op->fn = fn;
    op->g = *g;
    return op;
}
static void dp_run(void)
{
    for (int i = 0; i < ndp; i++) dp[i].fn(&dp[i]);
    ndp = 0;
}
static void dp_outline(struct wm_dpaint *op)
{
    ui_frame_round(&op->g, 0, 0, op->a, op->b, UI_WIN_RADIUS, 1, op->col);
}

/* what compose_rect draws is a snapshot of
 * the visible layers taken on CPU 0 when the frame is handed over, so the
 * compositor's worker CPU (wm_worker.c) never reads the live layer list */
static struct ui_layer snap[LAYER_MAX];
static int nsnap;
static void snap_take(void)
{
    nsnap = 0;
    if (wm_blank_on) return;                                  /* the screen is off: nothing but black (compose_from) */
    if (lock_is_on) {                                         /* the lock: the lock's picture and nothing else */
        struct ui_layer *l = lock_layer();
        if (l && l->px) snap[nsnap++] = *l;
        return;
    }
    for (int i = 0; i < nz; i++) {
        struct ui_layer *l = zl[i];
        if (!l->visible || l->da <= 0 || l->dr.w <= 0 || l->dr.h <= 0 || !l->px) continue;
        if (fs_hides(l)) continue;
        if (l->kind == LK_WINDOW && l->owner && csess_hides(l->owner)) continue;
        snap[nsnap++] = *l;
    }
}

static int cover_index(const struct ui_rect *r)    /* the topmost layer that hides everything under r, or -1 */
{
    for (int i = nsnap - 1; i >= 0; i--)
        if (layer_covers(&snap[i], r)) return i;
    return -1;
}

/* r from layer start up (first: the covering layer, or -1: the wallpaper first; -2: the wallpaper is in
 * the scene already, the graphics engine copied it */
static void compose_from(const struct ui_rect *r, int first, int start)
{
    uint32_t *bb = vga_backbuf_rw();
    if (wm_blank_on) {                                        /* the screen is off: black, without the pointer or the corner text */
        for (int y = r->y; y < r->y + r->h; y++) memset(bb + (size_t)y * (size_t)vga_w + r->x, 0, (size_t)r->w * 4);
        return;
    }
    if (first < 0 && lock_is_on) {                            /* the lock: no memory for its picture: dark */
        for (int y = r->y; y < r->y + r->h; y++) memset(bb + (size_t)y * (size_t)vga_w + r->x, 0, (size_t)r->w * 4);
    } else if (first < 0) {
        if (first == -1) gfx_copy_rect(bb, vga_w, wm_wallpaper, vga_w, r);
        wm_stats_paint(bb, vga_w, r);        /* the corner text, under every layer */
    }
    for (int i = start; i < nsnap; i++) {
        struct ui_layer *l = &snap[i];
        struct ui_rect e, c;
        if (!l->visible || l->da <= 0 || l->dr.w <= 0 || l->dr.h <= 0) continue;
        layer_extent(l, &e);
        if (!ui_rect_isect(&c, &e, r)) continue;
        if (l->shadow && i != first)
            gfx_shadow(bb, vga_w, &c, l->shadow, l->dr.x, l->dr.y, l->dr.w, l->dr.h, l->radius, l->argb ? 255 : l->da);
        struct gfx_blit b = { l->px, l->pw, l->argb, l->w, l->h, l->dr.x, l->dr.y, l->dr.w, l->dr.h, l->radius, l->da };
        gfx_blit_layer(bb, vga_w, &c, &b);
        if (l->kind == LK_DESKTOP) wm_stats_paint(bb, vga_w, r);   /* the corner text over the shell's desktop */
    }
    comp_ptr_paint(bb, vga_w, r);                                   /* an account's larger pointer, over everything (comp_ptr.c) */
}

static void compose_rect(const struct ui_rect *r)
{
    int first = cover_index(r);
    compose_from(r, first, first < 0 ? 0 : first);
}

static struct ui_rect job[DMG_MAX];
static int njob;
static struct ui_rect *cjob = job;           /* what the CPU composes (job, or the split's share) */
static int ncjob;

static void compose_band(int part, int parts, void *arg)
{
    (void)arg;
    for (int i = 0; i < ncjob; i++) {
        struct ui_rect r = cjob[i];
        int y0 = r.y + r.h * part / parts, y1 = r.y + r.h * (part + 1) / parts;
        if (y1 <= y0) continue;
        r.y = y0; r.h = y1 - y0;
        compose_rect(&r);
    }
}

/* ------------------------------------------------------------------ the graphics engine's share
 * The frame's damage is split into rectangles whose whole content is one plain copy -- the inside of an
 * opaque, unscaled window in the engine's pool with nothing above it, or the wallpaper with nothing on it
 * -- and the rest.  The copies go to the engine (comp_gxa.c) in one batch; the CPU composes the rest
 * meanwhile (they do not overlap), then waits for the engine.  "Under" rectangles: the wallpaper by the
 * engine, then the CPU draws what lies on it.  Whatever the engine does not take or fails, the CPU composes
 * from scratch, so the frame is always the one the CPU alone would have drawn. */
#define GJ_MAX 128
#define CJ_MAX 320
static struct ui_rect gjob[GJ_MAX], cjob_buf[CJ_MAX];
static struct { const uint32_t *px; int pitch, sx, sy, under; } gsrc[GJ_MAX];
static int ngj, ncj, split_full;
static struct ui_rect stats_r;
static int stats_on;

static void cpu_add(const struct ui_rect *r)
{
    if (r->w <= 0 || r->h <= 0) return;
    if (ncj >= CJ_MAX) { split_full = 1; return; }
    cjob_buf[ncj++] = *r;
}

static int gpu_add(const struct ui_rect *r, const uint32_t *px, int pitch, int sx, int sy, int under)
{
    if (ngj >= GJ_MAX || (int64_t)r->w * r->h < gxa_min_px) return -1;
    if (!gxa_in_pool(px + (size_t)sy * (size_t)pitch + (size_t)sx, ((size_t)(r->h - 1) * (size_t)pitch + (size_t)r->w) * 4)) return -1;
    gjob[ngj] = *r;
    gsrc[ngj].px = px; gsrc[ngj].pitch = pitch; gsrc[ngj].sx = sx; gsrc[ngj].sy = sy; gsrc[ngj].under = under;
    ngj++;
    return 0;
}

/* the pieces of r outside s (s inside r) */
static int rect_minus(const struct ui_rect *r, const struct ui_rect *s, struct ui_rect *out)
{
    int n = 0;
    if (s->y > r->y) out[n++] = (struct ui_rect){ r->x, r->y, r->w, s->y - r->y };
    if (s->y + s->h < r->y + r->h) out[n++] = (struct ui_rect){ r->x, s->y + s->h, r->w, r->y + r->h - s->y - s->h };
    if (s->x > r->x) out[n++] = (struct ui_rect){ r->x, s->y, s->x - r->x, s->h };
    if (s->x + s->w < r->x + r->w) out[n++] = (struct ui_rect){ s->x + s->w, s->y, r->x + r->w - s->x - s->w, s->h };
    return n;
}

static int stats_hit(const struct ui_rect *r)
{
    struct ui_rect t;
    return stats_on && ui_rect_isect(&t, &stats_r, r);
}

/* the wallpaper alone under r: the engine copies it, then (under) the CPU draws what lies on it */
static void wall_or_cpu(const struct ui_rect *r, int under)
{
    if (stats_hit(r) || gpu_add(r, wm_wallpaper, vga_w, r->x, r->y, under)) cpu_add(r);
}

/* r, where only snap[0 .. top) may lie */
static void split(const struct ui_rect *r, int top)
{
    struct ui_rect e, E;
    int i;
    if (split_full || r->w <= 0 || r->h <= 0) return;
    for (i = top - 1; i >= 0; i--) {
        layer_extent(&snap[i], &e);
        if (ui_rect_isect(&E, &e, r)) break;
    }
    if (i < 0) { wall_or_cpu(r, 0); return; }
    const struct ui_layer *l = &snap[i];
    int rad = l->radius > 0 ? l->radius : 0;
    struct ui_rect in = { l->dr.x, l->dr.y + rad, l->dr.w, l->dr.h - 2 * rad }, I;
    int copyable = !l->argb && l->da >= 256 && l->kind != LK_TASKBAR && l->px && l->dr.w == l->w && l->dr.h == l->h && in.h > 0;
    const uint32_t *src = copyable && l->ext ? shd_src(l) : l->px;       /* a shell layer: its copy in the pool */
    if (copyable && src && ui_rect_isect(&I, &in, &E) && !(l->kind == LK_DESKTOP && stats_hit(&I)) &&
        gpu_add(&I, src, l->pw, I.x - l->dr.x, I.y - l->dr.y, 0) == 0) {
        struct ui_rect p[4];
        int n = rect_minus(&E, &I, p);
        for (int k = 0; k < n; k++) cpu_add(&p[k]);
    } else if (cover_index(&E) < 0 && E.w * E.h >= gxa_min_px)
        wall_or_cpu(&E, 1);                  /* nothing opaque here: the wallpaper by the engine, the rest on it */
    else cpu_add(&E);
    struct ui_rect p[4];
    int n = rect_minus(r, &E, p);
    for (int k = 0; k < n; k++) split(&p[k], i);
}

static uint32_t *chk_buf;
static uint64_t chk_rects, chk_px, chk_bad, gx_log_ms, gx_under;

/* comp.gxa_check=1: what the engine drew against what the CPU draws there; the CPU's stays */
static void gx_check(const struct ui_rect *r)
{
    uint32_t *bb = vga_backbuf_rw();
    size_t n = (size_t)r->w * (size_t)r->h;
    if (!chk_buf) chk_buf = kmalloc((size_t)vga_w * (size_t)vga_h * 4);
    if (!chk_buf) return;
    for (int y = 0; y < r->h; y++) memcpy(chk_buf + (size_t)y * (size_t)r->w, bb + (size_t)(r->y + y) * (size_t)vga_w + (size_t)r->x, (size_t)r->w * 4);
    compose_rect(r);
    uint64_t bad = 0;
    for (int y = 0; y < r->h; y++) {
        const uint32_t *a = chk_buf + (size_t)y * (size_t)r->w, *b = bb + (size_t)(r->y + y) * (size_t)vga_w + (size_t)r->x;
        for (int x = 0; x < r->w; x++) bad += a[x] != b[x];
    }
    if (bad && !chk_bad) klog(KLOG_INFO, "gxa: check: first difference in %d,%d %dx%d: %llu pixels", r->x, r->y, r->w, r->h, (unsigned long long)bad);
    chk_rects++;
    chk_px += n;
    chk_bad += bad;
}

static uint64_t gx_logged;
static void gx_log(int force)
{
    uint64_t now = clock_ms();
    if (!force && now - gx_log_ms < 10000) return;
    gx_log_ms = now;
    if (!force && gxa_frames == gx_logged) return;
    gx_logged = gxa_frames;
    klog(KLOG_INFO, "gxa: %llu frames, %llu rectangles (%llu Mpx; %llu of them the wallpaper under other layers) by the engine %s, "
         "%llu by the CPU, %llu refused, %llu failed batches", (unsigned long long)gxa_frames, (unsigned long long)gxa_rects,
         (unsigned long long)(gxa_px >> 20), (unsigned long long)gx_under, gxa_engine() ? gxa_engine() : "(off)",
         (unsigned long long)gxa_cpu_rects, (unsigned long long)gxa_refused, (unsigned long long)gxa_fails);
    if (gxa_check_on)
        klog(KLOG_INFO, "gxa: check: %llu rectangles, %llu pixels by the engine, %llu pixels differ", (unsigned long long)chk_rects,
              (unsigned long long)chk_px, (unsigned long long)chk_bad);
}

/* the frame's damage (job) composed: 1 when the engine took a share */
static int compose_accel(int64_t area)
{
    ngj = ncj = split_full = 0;
    stats_on = wm_stats_rect(&stats_r);
    for (int i = 0; i < njob && !split_full; i++) split(&job[i], nsnap);
    if (split_full || !ngj) return 0;
    gxa_begin();
    int nq = 0;
    while (nq < ngj && gxa_add_copy(gsrc[nq].px, gsrc[nq].pitch, gsrc[nq].sx, gsrc[nq].sy, gjob[nq].x, gjob[nq].y, gjob[nq].w, gjob[nq].h) == 0) nq++;
    int q = nq ? gxa_run() : 0;
    if (q < 0) q = 0;
    /* what the engine did not take: the CPU composes it from scratch */
    for (int i = q; i < ngj; i++) cjob_buf[ncj < CJ_MAX ? ncj++ : ncj - 1] = gjob[i];
    if (ncj >= CJ_MAX && q < ngj) {          /* no room: everything by the CPU (the engine's copies are overwritten) */
        if (q) gxa_sync();
        return 0;
    }
    cjob = cjob_buf;
    ncjob = ncj;
    if (area > 60000) smp_run(compose_band, 0);
    else compose_band(0, 1, 0);
    cjob = job;
    ncjob = njob;
    if (q && gxa_sync() < 0) {
        klog(KLOG_INFO, "gxa: the engine failed in a frame: its %d rectangles composed by the CPU before the frame is shown", q);
        for (int i = 0; i < q; i++) compose_rect(&gjob[i]);
    } else {
        for (int i = 0; i < q; i++) {
            struct ui_rect pt;
            if (gsrc[i].under) { compose_from(&gjob[i], -2, 0); gx_under++; }   /* the wallpaper is there: the layers on it */
            else if (comp_ptr_hits(&gjob[i], &pt)) compose_rect(&pt);        /* a plain copy under the larger pointer: it again, with it */
            if (gxa_check_on) gx_check(&gjob[i]);
            gxa_px += (uint64_t)gjob[i].w * (uint64_t)gjob[i].h;
        }
        gxa_rects += (uint64_t)q;
    }
    gxa_cpu_rects += (uint64_t)ncj;
    gxa_frames++;
    gx_log(0);
    return 1;
}

/* the engine only while it is the faster way.  the test PC's Intel blitter (the CPU writes back and drops
 * the cache lines of every rectangle around each batch, then waits) composed its frames in 28 ms where the CPU alone took 14
 * for the same frames (`dvsys gfxaccel off` for 30 s), and the waiting counted as CPU time: a third of a CPU.  Frames of at
 * least ACC_MIN_PX are timed (compose only, per megapixel) on the way they went; the faster one is kept (15% margin), and
 * every ACC_PROBE_MS the other gets ACC_TRIES big frames again (a window over another, the clock, the engine itself change).
 * Whatever the engine does not take the CPU draws anyway, so the picture is the same either way. */
#define ACC_MIN_PX   250000
#define ACC_PROBE_MS 60000
#define ACC_TRIES    12
static uint64_t acc_us[2], acc_px[2];        /* decayed sums: [0] the CPU alone, [1] with the engine */
static int acc_n[2], acc_cpu, acc_probe;     /* acc_cpu: the CPU composes, it was faster; acc_probe: big frames left the other way */
static uint64_t acc_probe_ms;
static int acc_use_engine(void) { return !acc_cpu ^ (acc_probe > 0); }
static uint64_t acc_rate(int k) { return acc_px[k] ? acc_us[k] * 1000000ull / acc_px[k] : 0; }   /* us a megapixel */
static void acc_note(int eng, uint64_t us, int64_t px)
{
    uint64_t now = clock_ms();
    acc_us[eng] = acc_us[eng] - acc_us[eng] / 8 + us;
    acc_px[eng] = acc_px[eng] - acc_px[eng] / 8 + (uint64_t)px;
    if (acc_n[eng] < 1000) acc_n[eng]++;
    if (acc_probe > 0) { if (!--acc_probe) acc_probe_ms = now; return; }
    int cur = !acc_cpu, other = !cur;
    if (acc_n[other] < ACC_TRIES) {             /* the other way not measured yet: its frames now */
        if (acc_n[cur] >= ACC_TRIES) acc_probe = ACC_TRIES;
        return;
    }
    uint64_t c = acc_rate(0), e = acc_rate(1);
    int want_cpu = c * 115 < e * 100 ? 1 : e * 115 < c * 100 ? 0 : acc_cpu;
    if (want_cpu != acc_cpu) {
        acc_cpu = want_cpu;
        klog(KLOG_INFO, "gxa: %s composes: %llu us a megapixel by the CPU alone, %llu with the engine %s (both timed again every %d s)",
             want_cpu ? "the CPU" : "the engine", (unsigned long long)c, (unsigned long long)e, gxa_engine() ? gxa_engine() : "",
             ACC_PROBE_MS / 1000);
    }
    if (now - acc_probe_ms >= ACC_PROBE_MS) acc_probe = ACC_TRIES;
}

static void paint_windows(void);

static int compose_frame(void);
uint64_t wm_paint_us;                        /* of which painting windows (wm.statlog) */
uint64_t wm_compose_cpu_us;                  /* time wm_compose took on its caller's CPU (wm.statlog) */
int wm_compose(void)
{
    uint64_t t = clock_us();
    int r = compose_frame();
    wm_compose_cpu_us += clock_us() - t;
    return r;
}

/* the frame's rectangles onto the screen (CPU 0, or the worker) */
uint64_t wm_present_us, wm_busy_skips;      /* presenting frames; frames put off (the worker busy) */
static void frame_present(void)
{
    uint64_t t0 = clock_us();
    int frame = vga_present_begin();       /* one page flip per frame with a display driver */
    for (int i = 0; i < njob; i++) vga_present_rect(job[i].x, job[i].y, job[i].w, job[i].h);   /* comp_sys.c: one FBIO_PRESENTV */
    if (frame) vga_present_end();
    wm_stats_frame(job, njob);           /* fps for the corner text */
    wm_present_us += clock_us() - t0;
}

/* wm_worker.c, on the worker CPU: the frame CPU 0 handed over.  A display
 * driver in a module (amdgpu) is called on CPU 0 only, where module calls are
 * guarded (a crash there drops the driver instead of stopping the kernel):
 * then CPU 0 presents the composed frame at its next wm_compose
 * (wm.worker_present=1: the worker presents through it too). */
static volatile int present_due;
static int worker_present = -1;
void wm_worker_frame(void)
{
    uint64_t t0 = clock_us();
    dp_run();                                /* the windows' deferred painting (Wayland surfaces) */
    compose_band(0, 1, 0);
    if (worker_present <= 0) present_due = 1;
    else frame_present();
    wm_compose_us_last = (int)(clock_us() - t0);
}

static int compose_frame(void)
{
    if (wm_worker_busy()) { wm_busy_skips++; return 0; }   /* it still has the last frame; paint after it */
    if (present_due) { present_due = 0; if (present_on) frame_present(); }
    fs_update();
    if (worker_present < 0) worker_present = (int)kcmdline_int("wm.worker_present", 0);
    uint64_t tp = clock_us();
    dp_on = present_on && wm_worker_running() && !install_active();
    paint_windows();
    dp_on = 0;
    wm_paint_us += clock_us() - tp;
    if (!ndmg) { dp_run(); return 0; }
    uint64_t t0 = clock_us();
    /* make the rectangles disjoint (overlaps merge into their union) */
    for (int changed = 1; changed; ) {
        changed = 0;
        for (int i = 0; i < ndmg && !changed; i++)
            for (int j = i + 1; j < ndmg; j++) {
                struct ui_rect t;
                if (ui_rect_isect(&t, &dmg[i], &dmg[j])) {
                    ui_rect_union(&dmg[i], &dmg[j]);
                    dmg[j] = dmg[--ndmg];
                    changed = 1;
                    break;
                }
            }
    }
    int64_t area = 0;
    njob = ndmg;
    for (int i = 0; i < ndmg; i++) { job[i] = dmg[i]; area += (int64_t)dmg[i].w * dmg[i].h; }
    ndmg = 0;
    snap_take();
    cjob = job;
    ncjob = njob;
    if (present_on && !install_active()) {
        if (wm_worker_post()) return 1;      /* the worker CPU composes and presents it */
    }
    dp_run();
    int eng = 0, can = present_on && gxa_ready() && !wm_blank_on;
    uint64_t tc = clock_us();
    if (!(can && acc_use_engine() && (eng = compose_accel(area)) != 0)) {   /* the graphics engine's share (not for black: it would copy the wallpaper) */
        if (area > 60000) smp_run(compose_band, 0);
        else compose_band(0, 1, 0);
    }
    if (can && area >= ACC_MIN_PX) acc_note(eng, clock_us() - tc, area);   /* which way is faster here */
    if (present_on) frame_present();
    wm_compose_us_last = (int)(clock_us() - t0);
    return 1;
}

void wm_present_enable(int on)
{
    wm_worker_wait();
    present_on = on;
    if (on && lock_ready()) { vga_present_rect(0, 0, scr_w, scr_h); wm_cursor_update(); }   /* the lock: not before the login picture */
}

/* ------------------------------------------------------------------ wallpaper */
/* cover: scale to fill one output's rectangle of the wallpaper, crop the overflow, centred */
static void wallpaper_img_on(const struct image *img, int ox0, int oy0, int ow, int oh)
{
    int64_t sx = ((int64_t)img->w << 16) / ow, sy = ((int64_t)img->h << 16) / oh;
    int64_t s = sx < sy ? sx : sy;
    int64_t ox = (((int64_t)img->w << 16) - s * ow) / 2, oy = (((int64_t)img->h << 16) - s * oh) / 2;
    uint32_t *base = wm_wallpaper + (size_t)oy0 * (size_t)vga_w + (size_t)ox0;
    ui_gc g;
    gfx_gc_init(&g, base, vga_w, ow, oh, 0);
    if (s == 65536 && !ox && !oy) {
        for (int y = 0; y < oh; y++)
            for (int x = 0; x < ow; x++) base[(size_t)y * (size_t)vga_w + x] = img->px[(size_t)y * (size_t)img->stride + x] & 0xFFFFFF;
    } else {
        /* draw the whole image scaled so its visible part lands on the output */
        int dw = (int)(((int64_t)img->w << 16) / s), dh = (int)(((int64_t)img->h << 16) / s);
        ui_image_scaled(&g, -(int)(ox / s), -(int)(oy / s), dw, dh, img);
    }
}

int wm_set_wallpaper_img(const struct image *img)
{
    if (!img || !img->px || img->w <= 0 || img->h <= 0 || !wm_wallpaper) return -EINVAL;
    wm_worker_wait();                        /* the worker may be reading the wallpaper */
    for (int i = 0; i < comp_nout; i++) {    /* multimon: each output its own whole picture */
        struct ui_rect r;
        comp_out_rect(i, 0, 0, &r.x, &r.y, &r.w, &r.h);
        wallpaper_img_on(img, r.x, r.y, r.w, r.h);
    }
    wp_is_image = 1;
    wm_damage_all();
    return 0;
}

int wm_wallpaper_is_image(void) { return wp_is_image; }

void wm_wallpaper_gradient(void)
{
    ui_gc g;
    if (!wm_wallpaper) return;
    wm_worker_wait();
    for (int i = 0; i < comp_nout; i++) {    /* multimon: one gradient an output */
        struct ui_rect r;
        comp_out_rect(i, 0, 0, &r.x, &r.y, &r.w, &r.h);
        gfx_gc_init(&g, wm_wallpaper + (size_t)r.y * (size_t)vga_w + (size_t)r.x, vga_w, r.w, r.h, 0);
        ui_gradient(&g, 0, 0, r.w, r.h, ui_tint(UI_T_DESK0), ui_tint(UI_T_DESK1));   /* appearance: from the accent */
    }
    wp_is_image = 0;
    wm_damage_all();
}

/* ------------------------------------------------------------------ windows */
struct ui_window *wm_win(ui_window *h)
{
    uintptr_t v = (uintptr_t)h;
    int slot = (int)(v & 0xFF) - 1;
    if (!h || slot < 0 || slot >= WIN_MAX) return 0;
    struct ui_window *w = &wins[slot];
    if (!w->used || w->closing || w->gen != (uint16_t)(v >> 8)) return 0;
    return w;
}

ui_window *wm_handle(struct ui_window *w)
{
    if (!w) return 0;
    return (ui_window *)(uintptr_t)((uintptr_t)w->gen << 8 | (uintptr_t)(w - wins + 1));
}

struct ui_window *wm_focused(void) { return focus_win && focus_win->used && !focus_win->closing ? focus_win : 0; }

int wm_win_count(void)
{
    int n = 0;
    for (int i = 0; i < WIN_MAX; i++) if (wins[i].used && !wins[i].closing) n++;
    return n;
}

/* ------------------------------------------------------------------ could the owner read it?
 * dv_screen_v1's "clear" (wl_clip.h): a click on a card counts only when that part of the window with the focus was in plain
 * sight for the last half second.  The tick runs after every frame and at the question: in between nothing changes on the
 * screen, so what was so at the last tick was so until now. */
#define CLEAR_MS 500
static struct { struct ui_rect now, was; uint64_t until; } cov[LAYER_MAX];       /* each layer: what it hides; what it hid, until when */
static struct { ui_window *h; struct ui_rect at; uint64_t bad; int is_bad, held; } clr;      /* the focused window; bad: when last not */

void wm_clear_tick(void)
{
    uint64_t now = wm_now();
    struct ui_window *w = wm_focused();
    struct ui_rect at = { 0, 0, 0, 0 }, r[LAYER_MAX];
    if (w) wm_content_rect(w, &at);
    int changed = wm_handle(w) != clr.h || memcmp(&at, &clr.at, sizeof at);
    int bad = !w || !w->L || !w->L->visible || w->L->anim || w->minimized || w->ghost || w->modal_count || !present_on || comp_suspended();
    if (changed || bad || clr.is_bad) clr.bad = now;
    clr.h = wm_handle(w);
    clr.at = at;
    clr.is_bad = bad;
    /* the click that brought the window to the front, however long it is held, and one made before the half second was over */
    if ((ptr_btn & 7) && now - clr.bad < CLEAR_MS) clr.held = 1;
    if (clr.held) clr.bad = now;
    if (!(ptr_btn & 7)) clr.held = 0;
    memset(r, 0, sizeof r);
    for (int i = nz - 1; i >= 0 && w && zl[i] != w->L; i--) {
        struct ui_layer *l = zl[i];
        if (!l->visible || fs_hides(l)) continue;
        struct ui_rect *q = &r[l - layers];
        *q = (struct ui_rect){ l->x, l->y, l->w, l->h };
        if (l->anim) ui_rect_union(q, &l->dr);
    }
    for (int i = 0; i < LAYER_MAX; i++) {
        if (!memcmp(&r[i], &cov[i].now, sizeof r[i])) continue;
        if (cov[i].now.w > 0) {
            if (now - cov[i].until < CLEAR_MS) ui_rect_union(&cov[i].was, &cov[i].now);
            else cov[i].was = cov[i].now;
            cov[i].until = now;
        }
        cov[i].now = r[i];
    }
}

/* 1: w has the focus, and x, y, cw, ch of its content was free of everything else, for the last half second */
int wm_was_clear(struct ui_window *w, int x, int y, int cw, int ch)
{
    wm_clear_tick();
    uint64_t now = wm_now();
    if (!w || w != wm_focused() || clr.is_bad || now - clr.bad < CLEAR_MS) return 0;
    if (x < 0 || y < 0 || cw <= 0 || ch <= 0 || cw > w->cw - x || ch > w->ch - y) return 0;
    struct ui_rect q = { clr.at.x + x, clr.at.y + y, cw, ch }, t;
    if (q.x < 0 || q.y < 0 || q.x + q.w > scr_w || q.y + q.h > scr_h) return 0;
    for (int i = 0; i < LAYER_MAX; i++)
        if (ui_rect_isect(&t, &cov[i].now, &q) || (now - cov[i].until < CLEAR_MS && ui_rect_isect(&t, &cov[i].was, &q))) return 0;
    return 1;
}

/* the window's place among the window layers, bottom = 0 (-1: none) */
int wm_z_index(struct ui_window *w)
{
    int z = 0;
    for (int i = 0; i < nz; i++) {
        if (!zl[i]->owner || zl[i]->kind != LK_WINDOW) continue;
        if (zl[i] == w->L) return z;
        z++;
    }
    return -1;
}

struct ui_window *wm_win_by_index(int k)
{
    uint32_t last = 0;
    for (int n = 0; n <= k; n++) {
        struct ui_window *best = 0;
        for (int i = 0; i < WIN_MAX; i++) {
            struct ui_window *w = &wins[i];
            if (!w->used || w->closing || w->seq <= last) continue;
            if (!best || w->seq < best->seq) best = w;
        }
        if (!best) return 0;
        if (n == k) return best;
        last = best->seq;
    }
    return 0;
}

/* deco-csd: a window that draws its own title bar (UI_WIN_NO_FRAME) has no DeviOS frame, as a fullscreen one */
#define NO_FRAME(w) (((w)->flags & (UI_WIN_FULLSCREEN | UI_WIN_NO_FRAME)) != 0)
int wm_content_top(struct ui_window *w) { return NO_FRAME(w) ? 0 : UI_TITLE_H + w->mb_h; }

void wm_frame_rect(struct ui_window *w, struct ui_rect *r)
{
    r->x = w->x; r->y = w->y;
    r->w = w->cw;
    r->h = wm_content_top(w) + w->ch;
}

void wm_content_rect(struct ui_window *w, struct ui_rect *r)
{
    r->x = w->x; r->y = w->y + wm_content_top(w);
    r->w = w->cw; r->h = w->ch;
}

int wm_send(struct ui_window *w, struct ui_event *ev)
{
    if (!w || !w->on_event) return 0;
    ev->win = wm_handle(w);
    if (w->mod) return (int)mod_call(w->mod, (const void *)(uintptr_t)w->on_event, (long)(uintptr_t)ev, 0, 0, 0);
    return w->on_event(ev);
}

/* a window's title as the log shows it.  A Linux program's titles are its user's
 * data (chat names, page titles) and the log goes to the log: those windows
 * (UI_WIN_PRIVATE_TITLE, set by the Wayland server) show as "title (N chars)". */
const char *wm_log_title(const struct ui_window *w)
{
    static char b[4][32];
    static int k;
    if (!w) return "";
    static int all = -1;                       /* cmdline wl.log_titles=1: every title (tests) */
    if (all < 0) all = (int)kcmdline_int("wl.log_titles", 0);
    if (!(w->flags & UI_WIN_PRIVATE_TITLE) || all) return w->title;
    int n = 0;
    for (const unsigned char *q = (const unsigned char *)w->title; *q; q++) n += (*q & 0xC0) != 0x80;
    char *o = b[k++ & 3];
    ksnprintf(o, sizeof b[0], "title (%d chars)", n);
    return o;
}

static void title_esc(char *out, const char *t)
{
    int n = 0;
    for (; *t && n < 62; t++) out[n++] = *t == '"' ? '\'' : *t;
    out[n] = 0;
}

static int title_buttons(struct ui_window *w);
static void title_button_centre(struct ui_window *w, int b, int *cx, int *cy);
/* sweep3: a window whose title changes again and again (a program's spinner in a Terminal's title, once a second for
 * hours) logged its frame's markers each time: 30,000 times in a night on the test PC, three quarters of its log.  A new
 * title is logged at once when the last one is 5 s old, else the newest 5 s after the last one logged (wm_tick, title_log_tick). */
#define TITLE_LOG_MS 5000
static uint64_t title_log_ms[WIN_MAX];
static uint8_t title_log_due[WIN_MAX];

void wm_log_geometry(struct ui_window *w)
{
    struct ui_rect f, c;
    char t[64];
    if (w >= wins && w < wins + WIN_MAX) title_log_due[w - wins] = 0;     /* sweep3: the markers carry the title now */
    title_esc(t, wm_log_title(w));
    wm_frame_rect(w, &f);
    wm_content_rect(w, &c);
    ui_mk("wm: open \"%s\" %d,%d,%d,%d", t, f.x, f.y, f.w, f.h);
    ui_mk("ui: content \"%s\" %d,%d,%d,%d", t, c.x, c.y, c.w, c.h);
    if (!(w->flags & UI_WIN_FULLSCREEN)) {
        static const char *const bn[4] = { 0, "closebox", "maxbox", "minbox" };
        int n = title_buttons(w);
        if (!NO_FRAME(w)) ui_mk("wm: titlebar \"%s\" %d,%d,%d,%d", t, f.x, f.y, f.w - 16 - n * 30, UI_TITLE_H);
        for (int b = 1; b <= n; b++) {
            int bb = (n == 2 && b == 2) ? 3 : b, cx, cy;
            title_button_centre(w, b, &cx, &cy);
            ui_mk("wm: %s \"%s\" %d,%d,%d,%d", bn[bb], t, f.x + cx - 9, f.y + cy - 9, 18, 18);
        }
        if ((w->flags & UI_WIN_RESIZABLE) && !w->maximized)
            ui_mk("wm: grip \"%s\" %d,%d,%d,%d", t, f.x + f.w - 14, f.y + f.h - 14, 12, 12);
        ui_menubar_log(w, t);
    }
    ui_widgets_log(w);
}

void wm_invalidate_frame(struct ui_window *w) { w->frame_dirty = 1; }

static void win_invalidate_all(struct ui_window *w)
{
    w->frame_dirty = 1;
    w->dirty.x = 0; w->dirty.y = 0; w->dirty.w = w->cw; w->dirty.h = w->ch;
    w->has_dirty = 1;
}

static int win_shadow(struct ui_window *w)
{
    if (w->flags & UI_WIN_FULLSCREEN) return 0;
    if (w->maximized) return 0;
    return w == focus_win ? GFX_SH_ACTIVE : GFX_SH_INACTIVE;
}

static void win_set_shadow(struct ui_window *w)
{
    if (!w->L) return;
    int s = win_shadow(w);
    if (w->L->shadow != s) { wm_layer_damage(w->L); w->L->shadow = s; wm_layer_damage(w->L); }
    w->L->radius = (w->flags & UI_WIN_FULLSCREEN) || w->maximized ? 0 : UI_WIN_RADIUS;
}

/* raise w and the dialogs it owns, then focus (the topmost modal, if any) */
static void win_raise(struct ui_window *w)
{
    wm_layer_raise(w->L);
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *d = &wins[i];
        if (d->used && !d->closing && d->L && wm_win(d->owner) == w) wm_layer_raise(d->L);
    }
}

static ui_window *lock_focus;                                 /* the lock: who has the focus when the lock opens */
static void win_focus(struct ui_window *w)
{
    if (w && w->modal_count) {
        for (int i = WIN_MAX - 1; i >= 0; i--) {
            struct ui_window *d = &wins[i];
            if (d->used && !d->closing && (d->flags & UI_WIN_MODAL) && wm_win(d->owner) == w) { w = d; break; }
        }
    }
    if (w && csess_hides(w)) return;                          /* another account's window */
    if (lock_is_on) {                                         /* the lock: it gets the focus after the unlock */
        if (w) { lock_focus = wm_handle(w); win_raise(w); }
        return;
    }
    if (w == focus_win) { if (w) win_raise(w); return; }
    struct ui_window *old = focus_win;
    focus_win = w;
    if (old && old->used && !old->closing) {
        struct ui_event ev = { .type = UI_EV_BLUR };
        old->frame_dirty = 1;
        win_set_shadow(old);
        wm_send(old, &ev);
        if (old->focus) ui_widget_blur(old->focus);
    }
    if (w) {
        struct ui_window *o = wm_win(w->owner);
        if (o && !(w->flags & UI_WIN_DIALOG)) o = 0;
        if (o) win_raise(o);
        win_raise(w);
        w->frame_dirty = 1;
        win_set_shadow(w);
        char t[64];
        title_esc(t, wm_log_title(w));
        ui_mk("wm: focus \"%s\"", t);
        struct ui_event ev = { .type = UI_EV_FOCUS };
        wm_send(w, &ev);
        if (w->focus) ui_widget_invalidate(w->focus);
    }
    taskbar_update();
}

/* the topmost window that is not minimised (after w goes away) */
static void focus_next(struct ui_window *except)
{
    if (devshell_wm()) { win_focus(0); return; }    /* the shell picks the next one */
    for (int i = nz - 1; i >= 0; i--) {
        struct ui_layer *l = zl[i];
        struct ui_window *w = l->kind == LK_WINDOW ? l->owner : 0;
        if (w && w != except && w->used && !w->closing && !w->minimized) { win_focus(w); return; }
    }
    win_focus(0);
}

static struct ui_rect scaled_rect(struct ui_rect r, int permille)
{
    struct ui_rect o;
    o.w = r.w * permille / 1000;
    o.h = r.h * permille / 1000;
    o.x = r.x + (r.w - o.w) / 2;
    o.y = r.y + (r.h - o.h) / 2;
    return o;
}

/* l under the window that has the focus and the windows it belongs to */
int wm_open_behind;
static void z_insert_behind(struct ui_layer *l)
{
    struct ui_window *b = focus_win, *o;
    int at = 0;
    for (int k = 0; k < WIN_MAX && (o = wm_win(b->owner)) && o->L; k++) b = o;
    while (at < nz && zl[at] != b->L) at++;
    if (at == nz) { z_insert_top(l); return; }
    for (int i = nz; i > at; i--) zl[i] = zl[i - 1];
    zl[at] = l;
    nz++;
}

static int cascade_n;
/* a module went away: its windows close (no more events into it) */
static void wm_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = 0; i < WIN_MAX; i++)
        if (wins[i].used && wins[i].mod == m) {
            wins[i].on_event = 0;
            wins[i].mod = 0;
            if (!wins[i].closing) ui_window_close(wm_handle(&wins[i]));
        }
}

ui_window *ui_window_open(const struct ui_window_desc *d)
{
    struct ui_window *w = 0;
    int slot;
    if (install_active() && wm_win_count()) return 0;   /* installer mode: the install screen stays the only window */
    for (slot = 0; slot < WIN_MAX; slot++) if (!wins[slot].used) { w = &wins[slot]; break; }
    if (!w || !d) return 0;
    uint16_t gen = (uint16_t)(w->gen + 1);
    if (!gen) gen = 1;
    memset(w, 0, sizeof *w);
    w->gen = gen;
    w->used = 1;
    title_log_ms[slot] = 0;                               /* sweep3 */
    title_log_due[slot] = 0;
    csess_tag(w);                                         /* the session it belongs to (comp_sess.c) */
    utf8_cpy(w->title, d->title, sizeof w->title);         /* cut at a character, not inside one (utf8cut.h) */
    w->flags = d->flags;
    w->icon = d->icon;
    w->owner = d->owner;
    w->on_event = d->on_event;
    w->user = d->user;
    w->mod = d->mod;
    static int hooked;
    if (w->mod && !hooked) hooked = mod_on_gone(wm_mod_gone) == 0;
    w->mb_open = -1;
    w->mb_hover = -1;
    w->cw = d->w > 0 ? d->w : 400;
    w->ch = d->h > 0 ? d->h : 300;
    w->min_w = d->min_w > 0 ? d->min_w : 160;
    w->min_h = d->min_h > 0 ? d->min_h : 60;
    if (w->min_w < 160) w->min_w = 160;
    struct ui_rect oa, of;                                  /* multimon: the owner's output, else the primary */
    out_area(wm_win(d->owner), 1, &oa);
    out_area(wm_win(d->owner), 0, &of);
    if (w->flags & UI_WIN_FULLSCREEN) { w->x = of.x; w->y = of.y; w->cw = of.w; w->ch = of.h; }
    int fh = wm_content_top(w) + w->ch;
    if (w->cw > oa.w) w->cw = oa.w;
    if (!(w->flags & UI_WIN_FULLSCREEN)) {
        if (fh > oa.h) { w->ch -= fh - oa.h; fh = oa.h; }
        struct ui_window *o = wm_win(d->owner);
        if (d->x == UI_POS_CENTER || (d->x == UI_POS_CASCADE && o && (d->flags & UI_WIN_DIALOG))) {
            if (o) {
                struct ui_rect orc;
                wm_frame_rect(o, &orc);
                w->x = orc.x + (orc.w - w->cw) / 2;
                w->y = orc.y + (orc.h - fh) / 3;
            } else {
                w->x = oa.x + (oa.w - w->cw) / 2;
                w->y = oa.y + (oa.h - fh) / 2;
            }
        } else if (d->x == UI_POS_CASCADE || d->x < 0) {
            w->x = oa.x + 160 + 36 * (cascade_n % 10);
            w->y = oa.y + 72 + 36 * (cascade_n % 10);
            cascade_n++;
        } else { w->x = d->x; w->y = d->y; }
        out_area_of(w->x, w->y, w->cw, fh, 1, &oa);         /* kept inside the output it is on */
        if (w->x + w->cw > oa.x + oa.w) w->x = oa.x + oa.w - w->cw;
        if (w->y + fh > oa.y + oa.h) w->y = oa.y + oa.h - fh;
        if (w->x < oa.x) w->x = oa.x;
        if (w->y < oa.y) w->y = oa.y;
    }
    if (w->flags & UI_WIN_FULLSCREEN) memset(&fs_was[slot], 0, sizeof fs_was[slot]);   /* nothing to go back to */
    w->seq = ++win_seq;
    w->app_tag = ui_launching_app;
    { struct ui_window *o = wm_win(d->owner); if (o) w->app_tag = o->app_tag; }
    struct ui_layer *L = wm_layer_new(LK_WINDOW, w->x, w->y, w->cw, fh, (w->flags & UI_WIN_TRANSLUCENT) != 0);
    if (!L) { w->used = 0; return 0; }
    L->owner = w;
    w->L = L;
    if (d->owner && (d->flags & UI_WIN_MODAL)) { struct ui_window *o = wm_win(d->owner); if (o) o->modal_count++; }
    win_set_shadow(w);
    win_invalidate_all(w);
    L->visible = 1;
    struct ui_rect r1 = { w->x, w->y, w->cw, fh };
    wm_layer_animate(L, AN_OPEN, wm_anim_ms(180), scaled_rect(r1, 940), r1, 0, 256, 0);
    wm_log_geometry(w);
    if (wm_open_behind && focus_win) { z_remove(L); z_insert_behind(L); }
    else win_focus(w);
    taskbar_update();
    return wm_handle(w);
}

static void close_done(struct ui_layer *l) { wm_layer_free(l); }

static void timers_drop(ui_window *h)
{
    for (int i = 0; i < TIMER_MAX; i++) if (timers[i].win == h) timers[i].win = 0;
}

void ui_window_close(ui_window *h)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    char t[64];
    title_esc(t, wm_log_title(w));
    ui_mk("wm: close \"%s\"", t);
    w->closing = 1;
    if (cap_win == w) cap_win = 0;
    if (drag_win == w) { drag_win = 0; drag_kind = 0; }
    struct ui_window *o = wm_win(w->owner);
    if (o && (w->flags & UI_WIN_MODAL) && o->modal_count > 0) o->modal_count--;
    ui_menu_drop();
    if (w->L) {
        struct ui_layer *L = w->L;
        L->owner = 0;
        if (w->minimized) wm_layer_free(L);
        else wm_layer_animate(L, AN_CLOSE, wm_anim_ms(140), L->dr, scaled_rect(L->dr, 940), L->da, 0, close_done);
        w->L = 0;
    }
    if (focus_win == w) {
        focus_win = 0;
        if (o && !o->minimized) win_focus(o);
        else focus_next(w);
    }
    taskbar_update();
}

/* runs from wm_tick: DESTROY, then the slot is free */
static void win_reap(void)
{
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || !w->closing || w->destroyed) continue;
        w->destroyed = 1;
        struct ui_event ev = { .type = UI_EV_DESTROY };
        if (w->on_event) { ev.win = wm_handle(w); wm_send(w, &ev); }
        ui_dialog_window_closed(w);
        timers_drop(wm_handle(w));
        ui_widgets_free(w);
        if (w->L) { wm_layer_free(w->L); w->L = 0; }
        w->used = 0;
        w->closing = 0;
        w->destroyed = 0;
    }
}

void wm_request_close(struct ui_window *w)
{
    if (!w || w->closing) return;
    if (w->flags & UI_WIN_NO_CLOSE) return;
    if (w->modal_count) { win_focus(w); return; }
    struct ui_event ev = { .type = UI_EV_CLOSE };
    if (wm_send(w, &ev)) return;
    ui_window_close(wm_handle(w));
}

int ui_window_alive(ui_window *h) { return wm_win(h) != 0; }
/* the user pointer stays readable while the window closes, so the DESTROY
 * handler can free what it points at */
void *ui_window_user(ui_window *h)
{
    uintptr_t v = (uintptr_t)h;
    int slot = (int)(v & 0xFF) - 1;
    if (!h || slot < 0 || slot >= WIN_MAX) return 0;
    struct ui_window *w = &wins[slot];
    return w->used && w->gen == (uint16_t)(v >> 8) ? w->user : 0;
}

void ui_window_set_title(ui_window *h, const char *title)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    char t[sizeof w->title];
    utf8_cpy(t, title, sizeof t);                         /* a long title cut at a character, not inside one: utf8cut.h */
    if (!strcmp(w->title, t)) return;                     /* (cut first: a long title that did not change is no change) */
    memcpy(w->title, t, sizeof w->title);
    w->frame_dirty = 1;
    taskbar_update();
    int slot = (int)(w - wins);
    uint64_t now = wm_now();
    if (title_log_ms[slot] && now - title_log_ms[slot] < TITLE_LOG_MS) { title_log_due[slot] = 1; return; }   /* sweep3 */
    title_log_ms[slot] = now;
    wm_log_geometry(w);         /* the markers carry the title: log them under the new one */
}

/* sweep3: a title that changed within 5 s of the one logged before it, 5 s after the last one logged: the newest */
static void title_log_tick(void)
{
    uint64_t now = wm_now();
    for (int i = 0; i < WIN_MAX; i++) {
        if (!title_log_due[i] || now - title_log_ms[i] < TITLE_LOG_MS) continue;
        if (wins[i].used && !wins[i].closing) {
            title_log_ms[i] = now;
            wm_log_geometry(&wins[i]);
        }
        title_log_due[i] = 0;
    }
}

/* ui.h addition: the content's top-left on screen */
int ui_window_content_pos(ui_window *h, int *sx, int *sy)
{
    struct ui_window *w = wm_win(h);
    if (!w) return -EINVAL;
    if (sx) *sx = w->x;
    if (sy) *sy = w->y + wm_content_top(w);
    return 0;
}

void ui_window_size(ui_window *h, int *cw, int *ch)
{
    struct ui_window *w = wm_win(h);
    if (cw) *cw = w ? w->cw : 0;
    if (ch) *ch = w ? w->ch : 0;
}

/* set the frame geometry (content size cw x ch at x, y) */
static void win_geometry(struct ui_window *w, int x, int y, int cw, int ch, int log)
{
    if (cw < w->min_w) cw = w->min_w;
    if (ch < w->min_h) ch = w->min_h;
    int top = wm_content_top(w);
    struct ui_rect oa;
    out_area_of(x, y, cw, top + ch, !(w->flags & UI_WIN_FULLSCREEN), &oa);   /* multimon: no larger than its output */
    if (cw > oa.w) cw = oa.w;
    if (!(w->flags & UI_WIN_FULLSCREEN) && top + ch > oa.h) ch = oa.h - top;
    int resized = cw != w->cw || ch != w->ch;
    if (resized) {
        if (wm_layer_resize(w->L, cw, top + ch)) return;
        int ow = w->cw, oh = w->ch;
        w->cw = cw; w->ch = ch;
        ui_widgets_relayout(w, ow, oh);
        win_invalidate_all(w);
        struct ui_event ev = { .type = UI_EV_RESIZE };
        ev.resize.w = cw; ev.resize.h = ch;
        wm_send(w, &ev);
    }
    w->x = x; w->y = y;
    wm_layer_move(w->L, x, y);
    if (log) wm_log_geometry(w);
}

void ui_window_resize(ui_window *h, int cw, int ch)
{
    struct ui_window *w = wm_win(h);
    if (w && !(w->flags & UI_WIN_FULLSCREEN)) win_geometry(w, w->x, w->y, cw, ch, 1);
}

void ui_window_move(ui_window *h, int x, int y)
{
    struct ui_window *w = wm_win(h);
    if (w && !(w->flags & UI_WIN_FULLSCREEN)) win_geometry(w, x, y, w->cw, w->ch, 1);
}

void ui_window_focus(ui_window *h)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    if (w->minimized) wm_restore(w);
    win_focus(w);
}

static void max_done(struct ui_layer *l) { (void)l; }

/* ---- fullscreen (a Wayland client's request)
 * The window covers the screen with no frame, and the taskbar is not drawn or hit while that
 * window has the focus: the Super key's Start menu, or another window, brings it back. */
int wm_fullscreen(ui_window *h, int on)
{
    struct ui_window *w = wm_win(h);
    if (!w || !w->L || !!on == !!(w->flags & UI_WIN_FULLSCREEN)) return -1;
    int i = (int)(w - wins), known = 1;
    struct ui_rect from = w->L->dr;
    if (on) {
        int max = w->maximized, top = wm_content_top(w);
        struct ui_rect of;
        out_area(w, 0, &of);                                  /* multimon: the output it is on */
        fs_was[i].max = max;
        fs_was[i].x = max ? w->restore.x : w->x;
        fs_was[i].y = max ? w->restore.y : w->y;
        fs_was[i].cw = max ? w->restore.w : w->cw;
        fs_was[i].ch = max ? w->restore.h - top : w->ch;
        w->maximized = 0;
        w->flags |= UI_WIN_FULLSCREEN;
        win_set_shadow(w);
        win_geometry(w, of.x, of.y, of.w, of.h, 0);
    } else {
        int cw = fs_was[i].cw, ch = fs_was[i].ch, x = fs_was[i].x, y = fs_was[i].y;
        struct ui_rect of, oa;
        out_area(w, 0, &of);
        out_area(w, 1, &oa);
        w->flags &= ~UI_WIN_FULLSCREEN;
        int top = wm_content_top(w);
        if (cw <= 0 || ch <= 0) {                             /* it opened fullscreen */
            cw = of.w * 2 / 3; ch = of.h * 2 / 3;
            x = of.x + (of.w - cw) / 2; y = oa.y + (oa.h - top - ch) / 2;
            known = 0;
        }
        w->restore = (struct ui_rect){ x, y, cw, top + ch };
        w->maximized = fs_was[i].max;
        win_set_shadow(w);
        if (w->maximized) win_geometry(w, oa.x, oa.y, oa.w, oa.h - top, 0);
        else win_geometry(w, x, y, cw, ch, 0);
        fs_was[i].cw = fs_was[i].ch = fs_was[i].max = 0;
    }
    w->frame_dirty = 1;
    struct ui_rect to = { w->x, w->y, w->cw, wm_content_top(w) + w->ch };
    wm_layer_animate(w->L, AN_MAX, w->minimized ? 0 : wm_anim_ms(150), from, to, 256, 256, max_done);
    ui_mk("wm: fullscreen %s \"%s\"", on ? "on" : "off", wm_log_title(w));
    wm_log_geometry(w);
    taskbar_update();
    return known;
}

static void fs_update(void)
{
    struct ui_window *w = wm_focused();
    int on = w && (w->flags & UI_WIN_FULLSCREEN) && !w->minimized && !start_menu_open() && !(devshell_grab() & 1);
    if (on == fs_cover) return;
    fs_cover = on;
    for (int i = 0; i < nz; i++) if (zl[i]->kind == LK_TASKBAR) wm_layer_damage(zl[i]);
}

/* multimon-taskbar: the fullscreen window hides the taskbar of its own monitor only (one monitor: the taskbar, as before) */
static int fs_hides(const struct ui_layer *l)
{
    if (!fs_cover || l->kind != LK_TASKBAR) return 0;
    struct ui_window *w = wm_focused();
    if (!w || comp_nout < 2) return 1;
    return comp_out_of_rect(l->x, l->y, l->w, l->h) == comp_out_of_rect(w->x, w->y, w->cw, wm_content_top(w) + w->ch);
}

/* multimon-taskbar: a monitor's work area changed (the shell's taskbar came to its foot or went): its maximised windows fill it again */
void wm_refit_max(void)
{
    int n = 0;
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || w->closing || !w->L || !w->maximized || (w->flags & UI_WIN_FULLSCREEN)) continue;
        struct ui_rect oa;
        int top = wm_content_top(w);
        out_area(w, 1, &oa);
        if (w->x == oa.x && w->y == oa.y && w->cw == oa.w && top + w->ch == oa.h) continue;
        win_geometry(w, oa.x, oa.y, oa.w, oa.h - top, 0);
        w->frame_dirty = 1;
        n++;
    }
    if (n) { klog(KLOG_INFO, "wm: %d maximised window%s fit the work area again", n, n == 1 ? "" : "s"); wm_damage_all(); }
}

void ui_window_maximize(ui_window *h, int on)
{
    struct ui_window *w = wm_win(h);
    if (!w || (w->flags & UI_WIN_DIALOG) || !(w->flags & UI_WIN_RESIZABLE)) return;
    if (w->flags & UI_WIN_FULLSCREEN) { fs_was[w - wins].max = !!on; return; }   /* when that ends */
    if (!!on == w->maximized) return;
    struct ui_rect from = w->L->dr;
    int top = wm_content_top(w);
    if (on) {
        struct ui_rect oa;
        out_area(w, 1, &oa);                                  /* multimon: the output it is on */
        wm_frame_rect(w, &w->restore);
        w->maximized = 1;
        win_set_shadow(w);
        win_geometry(w, oa.x, oa.y, oa.w, oa.h - top, 0);
    } else {
        w->maximized = 0;
        win_set_shadow(w);
        win_geometry(w, w->restore.x, w->restore.y, w->restore.w, w->restore.h - top, 0);
    }
    struct ui_rect to = { w->x, w->y, w->cw, top + w->ch };
    wm_layer_animate(w->L, AN_MAX, wm_anim_ms(200), from, to, 256, 256, max_done);
    ui_mk("wm: %s \"%s\"", on ? "maximize" : "unmaximize", wm_log_title(w));
    wm_log_geometry(w);
}

/* deco-csd: the DeviOS frame of a window on or off.  Off (UI_WIN_NO_FRAME, a Wayland program that draws its own title
 * bar): no title bar, no outline, the content is the whole window; its edges still resize it, maximize fills the
 * output's work area, the taskbar, Alt+Tab and the focus are as for any window.  The content keeps its place on the
 * screen; a maximised window fills its output again.  0 done (or nothing to do), -1 not. */
int wm_frame_set(ui_window *h, int on)
{
    struct ui_window *w = wm_win(h);
    if (!w || w->closing || !w->L) return -1;
    if (!on == !!(w->flags & UI_WIN_NO_FRAME)) return 0;
    int t0 = wm_content_top(w), dd = UI_TITLE_H + w->mb_h;
    if (on) w->flags &= ~(uint32_t)UI_WIN_NO_FRAME;
    else w->flags |= UI_WIN_NO_FRAME;
    int t1 = wm_content_top(w);
    if (w->maximized) w->restore.h += on ? dd : -dd;     /* restore is a frame rectangle */
    if (t1 != t0) {                                       /* not fullscreen: the frame's height changes */
        struct ui_rect oa;
        out_area(w, 1, &oa);
        if (w->maximized) win_geometry(w, oa.x, oa.y, oa.w, oa.h - t1, 0);
        else {
            int y = w->y + t0 - t1;
            if (y < oa.y) y = oa.y;
            if (wm_layer_resize(w->L, w->cw, t1 + w->ch)) { w->flags ^= UI_WIN_NO_FRAME; return -1; }   /* no memory: as it was */
            win_invalidate_all(w);
            w->y = y;
            wm_layer_move(w->L, w->x, y);
        }
    }
    w->frame_dirty = 1;
    wm_layer_damage(w->L);
    ui_mk("wm: frame %s \"%s\"", on ? "on" : "off", wm_log_title(w));
    wm_log_geometry(w);
    comp_wins_dirty();
    return 0;
}

static void min_done(struct ui_layer *l)
{
    l->visible = 0;
    l->dr.x = l->x; l->dr.y = l->y; l->dr.w = l->w; l->dr.h = l->h;
    l->da = 256;
}

void wm_taskbar_button_rect(struct ui_window *w, struct ui_rect *r)
{
    taskbar_button_rect(w, r);
    if (r->w <= 0) { r->x = scr_w / 2 - 24; r->y = scr_h - UI_TB_H; r->w = 48; r->h = 48; }
}

void wm_minimize(struct ui_window *w)
{
    if (!w || w->minimized || (w->flags & (UI_WIN_DIALOG | UI_WIN_NO_TASKBAR))) return;
    w->minimized = 1;
    struct ui_rect b;
    wm_taskbar_button_rect(w, &b);
    struct ui_rect to = { b.x + b.w / 2 - w->L->w / 16, b.y, w->L->w / 8, w->L->h / 8 };
    ui_mk("wm: minimize \"%s\"", wm_log_title(w));
    wm_layer_animate(w->L, AN_MIN, wm_anim_ms(220), w->L->dr, to, 256, 0, min_done);
    if (focus_win == w) { focus_win = 0; focus_next(w); }
    taskbar_update();
}

void wm_restore(struct ui_window *w)
{
    if (!w || !w->minimized) return;
    w->minimized = 0;
    struct ui_rect b, to = { w->L->x, w->L->y, w->L->w, w->L->h };
    wm_taskbar_button_rect(w, &b);
    struct ui_rect from = { b.x + b.w / 2 - to.w / 16, b.y, to.w / 8, to.h / 8 };
    w->L->visible = 1;
    ui_mk("wm: restore \"%s\"", wm_log_title(w));
    wm_layer_animate(w->L, AN_RESTORE, wm_anim_ms(220), from, to, 0, 256, 0);
    win_focus(w);
}

/* the chat bubble's panel.  show slides the window up from behind the
 * taskbar to its place (x is the frame's left, or < 0 to keep it); hide slides
 * it back down behind the taskbar and then unmaps it. */
static void slide_hide_done(struct ui_layer *l)
{
    wm_layer_show(l, 0);
    taskbar_update();                                  /* a hidden panel has no task button */
}

void wm_win_slide(struct ui_window *w, int show, int x, int dur)
{
    w = wm_win(w);
    if (!w || !w->used || !w->L || w->minimized || w->closing || w->destroyed) return;
    if (x >= 0) {
        if (x + w->cw > scr_w) x = scr_w - w->cw;
        if (x < 0) x = 0;
    } else {
        x = w->x;
    }
    if (show) {
        int ty = wm_work_h() - w->L->h;
        if (ty < 0) ty = 0;
        win_geometry(w, x, ty, w->cw, w->ch, 1);
        struct ui_rect to = { x, ty, w->L->w, w->L->h };
        struct ui_rect from = { x, wm_work_h(), w->L->w, w->L->h };
        w->L->visible = 1;
        ui_mk("wm: slide up \"%s\"", wm_log_title(w));
        wm_layer_animate(w->L, AN_SLIDE, dur, from, to, 256, 256, 0);
        win_focus(w);
    } else {
        struct ui_rect from = { w->L->dr.x, w->L->dr.y, w->L->w, w->L->h };
        struct ui_rect to = { w->L->dr.x, wm_work_h(), w->L->w, w->L->h };
        ui_mk("wm: slide down \"%s\"", wm_log_title(w));
        wm_layer_animate(w->L, AN_SLIDE, dur, from, to, 256, 0, slide_hide_done);
        if (focus_win == w) { focus_win = 0; focus_next(w); }
    }
}

void ui_window_invalidate(ui_window *h, int x, int y, int cw, int ch)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    struct ui_rect r = { x, y, cw, ch }, all = { 0, 0, w->cw, w->ch };
    if (cw < 0 || ch < 0) r = all;
    if (!ui_rect_isect(&r, &r, &all)) return;
    if (w->has_dirty) ui_rect_union(&w->dirty, &r);
    else { w->dirty = r; w->has_dirty = 1; }
}

void ui_window_set_cursor(ui_window *h, int cursor)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    w->cursor = cursor;
    wm_cursor_update();
}

/* ------------------------------------------------------------------ timers */
int ui_timer_start(ui_window *h, int id, uint32_t interval_ms, int repeat)
{
    if (!wm_win(h)) return -EINVAL;
    if (!interval_ms) interval_ms = 1;
    struct ui_timer_rec *t = 0;
    for (int i = 0; i < TIMER_MAX; i++) if (timers[i].win == h && timers[i].id == id) t = &timers[i];
    for (int i = 0; i < TIMER_MAX && !t; i++) if (!timers[i].win) t = &timers[i];
    if (!t) return -ENOSPC;
    t->win = h; t->id = id; t->interval = interval_ms; t->repeat = repeat;
    t->due = wm_now() + interval_ms;
    return 0;
}

void ui_timer_stop(ui_window *h, int id)
{
    for (int i = 0; i < TIMER_MAX; i++) if (timers[i].win == h && timers[i].id == id) timers[i].win = 0;
}

static void timers_tick(void)
{
    uint64_t now = wm_now();
    for (int i = 0; i < TIMER_MAX; i++) {
        struct ui_timer_rec *t = &timers[i];
        if (!t->win || now < t->due) continue;
        struct ui_window *w = wm_win(t->win);
        if (!w) { t->win = 0; continue; }
        int id = t->id;
        if (t->repeat) { t->due += t->interval; if (t->due < now) t->due = now + t->interval; }
        else t->win = 0;
        struct ui_event ev = { .type = UI_EV_TIMER };
        ev.timer.id = id;
        wm_send(w, &ev);
    }
}

/* ms until the next timer is due (for the idle decision), or -1 */
int wm_next_timer_ms(void)
{
    uint64_t now = wm_now();
    int best = -1;
    for (int i = 0; i < TIMER_MAX; i++) {
        if (!timers[i].win) continue;
        int d = timers[i].due > now ? (int)(timers[i].due - now) : 0;
        if (best < 0 || d < best) best = d;
    }
    return best;
}

/* ------------------------------------------------------------------ painting */
ui_color ui_title_c0(int active)
{
    return ui_tint(active ? UI_T_TITLE_ACT0 : UI_T_TITLE_IN0);       /* appearance: from the accent */
}

ui_color ui_title_c1(int active)
{
    return ui_tint(active ? UI_T_TITLE_ACT1 : UI_T_TITLE_IN1);
}

static void title_button_centre(struct ui_window *w, int b, int *cx, int *cy)
{
    *cx = w->cw - 26 - (b - 1) * 30;
    *cy = UI_TITLE_H / 2;
}

static int title_buttons(struct ui_window *w)
{
    if (NO_FRAME(w)) return 0;
    if (w->flags & UI_WIN_DIALOG) return (w->flags & UI_WIN_NO_CLOSE) ? 0 : 1;
    return (w->flags & UI_WIN_RESIZABLE) ? 3 : ((w->flags & UI_WIN_NO_TASKBAR) ? 1 : 2);
}

/* which title button (1 close, 2 maximise, 3 minimise) is at frame x, y */
static int title_button_at(struct ui_window *w, int x, int y)
{
    int n = title_buttons(w);
    for (int b = 1; b <= 3; b++) {
        int bb = b;
        if (n == 2 && b == 2) bb = 3;           /* no maximise: minimise sits next to close */
        if (b > n) break;
        int cx, cy;
        title_button_centre(w, b, &cx, &cy);
        if (x >= cx - 13 && x < cx + 13 && y >= cy - 13 && y < cy + 13) return bb;
    }
    return 0;
}

static void paint_title(struct ui_window *w, ui_gc *g)
{
    int active = w == focus_win;
    int W = w->cw;
    ui_color c0 = ui_title_c0(active), c1 = ui_title_c1(active);
    gfx_hgradient(g, 0, 0, W, UI_TITLE_H, c0, c1);
    if (active) ui_fill(g, 0, 0, W, UI_TITLE_H / 2, UI_ARGB(18, 255, 255, 255));
    ui_fill(g, 0, 0, W, 1, UI_ARGB(active ? 60 : 30, 255, 255, 255));
    ui_color tc = active ? ui_tint(UI_T_TITLE_TEXT) : ui_color_of(UI_C_TEXT_DIM);
    int x = 14;
    if (w->icon > 0) {
        ui_icon(g, w->icon, 16, x, (UI_TITLE_H - 16) / 2);
        x += 24;
    }
    const struct font *f = ui_font(UI_FONT_BOLD);
    int nb = title_buttons(w);
    struct ui_rect tb = { x, (UI_TITLE_H - f->line_h) / 2, W - x - 16 - nb * 30, f->line_h };
    ui_text_box(g, f, tb, w->title, tc, UI_TEXT_ELLIPSIS);
    for (int b = 1; b <= nb; b++) {
        int kind = b;
        if (nb == 2 && b == 2) kind = 3;
        int cx, cy;
        title_button_centre(w, b, &cx, &cy);
        int hot = w->hover_btn == kind, pressed = hot && w->press_btn == kind;
        ui_color bg;
        if (hot) bg = kind == 1 ? UI_HEX(0xF0506E) : kind == 2 ? UI_HEX(0x34C3A0) : UI_HEX(0xF2B544);
        else bg = active ? UI_ARGB(70, 255, 255, 255) : (ui_cur_theme.dark ? UI_ARGB(40, 255, 255, 255) : UI_ARGB(40, 60, 30, 90));
        if (pressed) bg = gfx_lerp(bg, UI_HEX(0x000000), 50) | 0xFF000000u;
        gfx_circle(g, cx * 2, cy * 2, 18, bg);
        ui_color gc = hot ? UI_HEX(0x0C2526) : (active ? UI_ARGB(230, 255, 255, 255) : ui_color_of(UI_C_TEXT_DIM));
        if (kind == 1) {
            ui_line(g, cx - 3, cy - 3, cx + 3, cy + 3, gc);
            ui_line(g, cx - 3, cy + 3, cx + 3, cy - 3, gc);
            ui_line(g, cx - 3, cy - 2, cx + 2, cy + 3, gfx_alpha(gc, 120));
            ui_line(g, cx - 2, cy - 3, cx + 3, cy + 2, gfx_alpha(gc, 120));
        } else if (kind == 2) {
            if (w->maximized) {
                ui_frame(g, cx - 3, cy - 1, 5, 5, 1, gc);
                ui_frame(g, cx - 1, cy - 3, 5, 5, 1, gfx_alpha(gc, 160));
            } else ui_frame(g, cx - 4, cy - 4, 8, 8, 1, gc);
        } else ui_fill(g, cx - 4, cy, 8, 2, gc);
    }
    if (!w->mb_h) ui_fill(g, 0, UI_TITLE_H - 1, W, 1, ui_cur_theme.dark ? UI_ARGB(120, 0, 0, 0) : UI_ARGB(40, 40, 0, 80));
}

static void paint_outline(struct ui_window *w, ui_gc *g)
{
    if (NO_FRAME(w) || w->maximized) return;             /* deco-csd: no outline round a program's own frame either */
    ui_color c = UI_TINT_A(UI_T_OUTLINE, ui_cur_theme.dark ? 150 : 120);
    ui_frame_round(g, 0, 0, w->L->w, w->L->h, UI_WIN_RADIUS, 1, c);
}

static void paint_window(struct ui_window *w)
{
    struct ui_layer *L = w->L;
    ui_gc g;
    if (!L) return;
    int top = wm_content_top(w);
    if (w->frame_dirty && top) {
        wm_layer_gc(L, &g);
        gfx_gc_clip(&g, 0, 0, w->cw, top);
        if (!devshell_deco_paint(w, g.px, g.stride)) paint_title(w, &g);   /* the shell draws it */
        if (w->mb_h) {
            ui_push(&g, 0, UI_TITLE_H, w->cw, w->mb_h);
            ui_menubar_paint(w, &g);
            ui_pop(&g);
        }
        paint_outline(w, &g);
        wm_layer_damage_rect(L, 0, 0, w->cw, top);
    }
    w->frame_dirty = 0;
    if (w->has_dirty) {
        struct ui_rect d = w->dirty;
        w->has_dirty = 0;
        wm_layer_gc(L, &g);
        ui_push(&g, 0, top, w->cw, w->ch);
        gfx_gc_clip(&g, g.ox + d.x, g.oy + d.y, d.w, d.h);
        if (w->flags & UI_WIN_TRANSLUCENT) {
            for (int y = g.clip.y; y < g.clip.y + g.clip.h; y++)
                for (int x = g.clip.x; x < g.clip.x + g.clip.w; x++) g.px[y * g.stride + x] = 0;
        } else if (!(w->flags & UI_WIN_SELF_FILL))     /* a Wayland client covers it itself */
            ui_fill(&g, d.x, d.y, d.w, d.h, ui_color_of(UI_C_WINDOW));
        struct ui_event ev = { .type = UI_EV_PAINT };
        ev.paint.gc = &g;
        ev.paint.x = d.x; ev.paint.y = d.y; ev.paint.w = d.w; ev.paint.h = d.h;
        int nd0 = ndp;
        wm_send(w, &ev);
        ui_widgets_paint(w, &g, &d);
        ui_pop(&g);
        ui_gc og;
        wm_layer_gc(L, &og);
        gfx_gc_clip(&og, d.x, top + d.y, d.w, d.h);
        struct wm_dpaint *op;
        if (ndp > nd0 && !NO_FRAME(w) && !w->maximized &&
            (op = wm_paint_defer(dp_outline, &og)) != 0) {   /* after the deferred content */
            op->a = L->w; op->b = L->h;
            op->col = UI_TINT_A(UI_T_OUTLINE, ui_cur_theme.dark ? 150 : 120);
        } else {
            if (ndp > nd0) dp_run();         /* no room: the content now, then the outline over it */
            paint_outline(w, &og);
        }
        wm_layer_damage_rect(L, d.x, top + d.y, d.w, d.h);
    }
}

static void paint_windows(void)
{
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (w->used && !w->closing && (w->frame_dirty || w->has_dirty)) paint_window(w);
    }
}

void wm_theme_changed(void)
{
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || w->closing) continue;
        struct ui_event ev = { .type = UI_EV_THEME };
        wm_send(w, &ev);
        win_invalidate_all(w);
    }
    wm_damage_all();
}

/* ------------------------------------------------------------------ ghosts
 * while an app restarts, each of its windows
 * stays where it is as a ghost: the last frame, dimmed, with a spinner and
 * "Updating..." (or "Restarting..." after a crash).  The ghost owns the
 * window's handler: input is dropped (the pointer shows WAIT), the close
 * button is refused, and PAINT draws the snapshot.  wm_ghost_claim gives the
 * window to the new instance: it keeps its place, size, z-order, maximised
 * state and focus, and a copy of the ghost fades out over it in 150 ms. */
#define GHOST_TIMER 0x6A05
#define GHOST_CMD0  0x6A10
#define GHOST_PILL_H 56

static int ghost_event(const struct ui_event *ev);

int wm_ghost_kind(ui_window *h)
{
    struct ui_window *w = wm_win(h);
    return w ? w->ghost : 0;
}

int wm_ghost_count(void)
{
    int n = 0;
    for (int i = 0; i < WIN_MAX; i++) if (wins[i].used && !wins[i].closing && wins[i].ghost) n++;
    return n;
}

struct ui_window *wm_win_slot(int slot)
{
    return slot >= 0 && slot < WIN_MAX && wins[slot].used ? &wins[slot] : 0;
}

/* 8 dots on a circle, brightest at the phase (90 ms a step) */
void wm_spinner(ui_gc *g, int cx, int cy, int r, ui_color c)
{
    static const int ux[8] = { 0, 181, 256, 181, 0, -181, -256, -181 };   /* cos/sin x 256 */
    static const int uy[8] = { -256, -181, 0, 181, 256, 181, 0, -181 };
    int phase = (int)(wm_now() / 90 % 8);
    int dot = r / 4 + 1;
    for (int i = 0; i < 8; i++) {
        int age = (phase - i + 8) % 8;                 /* 0 = the head */
        int a = 255 - age * 28;
        int x2 = cx * 2 + ux[i] * r * 2 / 256, y2 = cy * 2 + uy[i] * r * 2 / 256;
        gfx_circle(g, x2, y2, dot * 2, gfx_alpha(c, a));
    }
}

static void ghost_text_for(struct ui_window *w)
{
    if (w->ghost == WM_GHOST_UPDATING) strlcpy(w->ghost_text, "Updating\xE2\x80\xA6", sizeof w->ghost_text);
    else if (w->ghost == WM_GHOST_RESTARTING) strlcpy(w->ghost_text, "Restarting\xE2\x80\xA6", sizeof w->ghost_text);
}

/* the rounded pill in the middle that carries the spinner and the words */
static void ghost_pill(struct ui_window *w, struct ui_rect *r)
{
    const struct font *f = ui_font(UI_FONT_BOLD);
    int tw = ui_text_width(f, w->ghost_text, -1);
    r->w = 20 + 32 + 12 + tw + 24;
    r->h = GHOST_PILL_H;
    if (r->w > w->cw - 16) r->w = w->cw - 16;
    r->x = (w->cw - r->w) / 2;
    r->y = (w->ch - r->h) / 2;
}

static void ghost_paint(struct ui_window *w, ui_gc *g, const struct ui_rect *d)
{
    if (w->ghost == WM_GHOST_PLACEHOLDER) {
        ui_fill(g, d->x, d->y, d->w, d->h, ui_color_of(UI_C_WINDOW));
        const struct font *f = ui_font(UI_FONT_HEADING);
        int ty = w->ch / 2 - 60;
        if (ty < 8) ty = 8;
        ui_icon(g, UI_ICON_WARNING, 32, (w->cw - 32) / 2, ty - 44 > 0 ? ty - 44 : 0);
        struct ui_rect tb = { 16, ty, w->cw - 32, f->line_h * 2 + 4 };
        ui_text_box(g, f, tb, w->ghost_text, ui_color_of(UI_C_TEXT), UI_ALIGN_CENTER | UI_TEXT_WRAP);
        return;
    }
    /* the snapshot, already dimmed */
    int stride, x0, y0;
    struct ui_rect clip;
    uint32_t *px = ui_gc_pixels(g, &stride, &x0, &y0, &clip);
    if (px && w->ghost_px)
        for (int y = clip.y; y < clip.y + clip.h; y++) {
            int sy = y - y0;
            if (sy < 0 || sy >= w->ghost_h) continue;
            for (int x = clip.x; x < clip.x + clip.w; x++) {
                int sx = x - x0;
                px[y * stride + x] = sx >= 0 && sx < w->ghost_w ? w->ghost_px[sy * w->ghost_w + sx] : 0x140A24;
            }
        }
    else ui_fill(g, d->x, d->y, d->w, d->h, ui_tint(UI_T_SHADE));
    struct ui_rect p;
    ghost_pill(w, &p);
    ui_fill_round(g, p.x, p.y, p.w, p.h, p.h / 2, UI_TINT_A(UI_T_PILL, 220));
    ui_frame_round(g, p.x, p.y, p.w, p.h, p.h / 2, 1, gfx_alpha(ui_cur_theme.accent, 170));
    wm_spinner(g, p.x + 20 + 16, p.y + p.h / 2, 12, ui_tint(UI_T_LIGHT));
    const struct font *f = ui_font(UI_FONT_BOLD);
    struct ui_rect tb = { p.x + 20 + 32 + 12, p.y + (p.h - f->line_h) / 2, p.w - 20 - 32 - 12 - 16, f->line_h };
    ui_text_box(g, f, tb, w->ghost_text, ui_tint(UI_T_LIGHT), UI_TEXT_ELLIPSIS);
}

static void ghost_buttons_layout(struct ui_window *w)
{
    int bw = 0, gap = 12;
    for (int i = 0; i < w->ghost_nbtn; i++) bw += ui_widget_rect(w->ghost_btn[i]).w + (i ? gap : 0);
    int x = (w->cw - bw) / 2, y = w->ch / 2 + 16;
    if (y + UI_CTRL_H > w->ch - 8) y = w->ch - 8 - UI_CTRL_H;
    for (int i = 0; i < w->ghost_nbtn; i++) {
        struct ui_rect r = ui_widget_rect(w->ghost_btn[i]);
        ui_widget_move(w->ghost_btn[i], x, y, r.w, UI_CTRL_H);
        x += r.w + gap;
    }
}

static void ghost_drop_buttons(struct ui_window *w)
{
    for (int i = 0; i < w->ghost_nbtn; i++) if (w->ghost_btn[i]) ui_widget_destroy(w->ghost_btn[i]);
    w->ghost_nbtn = 0;
}

static int ghost_event(const struct ui_event *ev)
{
    uintptr_t v = (uintptr_t)ev->win;
    struct ui_window *w = wm_win_slot((int)(v & 0xFF) - 1);
    if (!w || w->gen != (uint16_t)(v >> 8)) return 1;
    switch (ev->type) {
    case UI_EV_PAINT:
        ghost_paint(w, ev->paint.gc, &(struct ui_rect){ ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h });
        return 1;
    case UI_EV_TIMER:
        if (ev->timer.id == GHOST_TIMER && w->ghost != WM_GHOST_PLACEHOLDER) {
            struct ui_rect p;
            ghost_pill(w, &p);
            ui_window_invalidate(ev->win, p.x + 4, p.y + 4, 40, p.h - 8);
        }
        return 1;
    case UI_EV_CLOSE:
        return w->ghost != WM_GHOST_PLACEHOLDER;   /* a restarting window cannot be closed */
    case UI_EV_COMMAND:
        if (w->ghost == WM_GHOST_PLACEHOLDER && w->ghost_cb && ev->command.id >= GHOST_CMD0 &&
            ev->command.id < GHOST_CMD0 + w->ghost_nbtn) {
            char t[64];
            title_esc(t, wm_log_title(w));
            ui_mk("app: ghost \"%s\" button %d", t, ev->command.id - GHOST_CMD0);
            w->ghost_cb(w->ghost_arg, ev->command.id - GHOST_CMD0);
        }
        return 1;
    case UI_EV_RESIZE:
        if (w->ghost == WM_GHOST_PLACEHOLDER) ghost_buttons_layout(w);
        ui_window_invalidate(ev->win, 0, 0, -1, -1);
        return 1;
    case UI_EV_DESTROY: {
        void (*cb)(void *, int) = w->ghost_cb;
        void *arg = w->ghost_arg;
        kmfree(w->ghost_px);
        w->ghost_px = 0;
        w->ghost = 0;
        w->ghost_cb = 0;
        if (cb) cb(arg, -1);
        return 1;
    }
    default:
        return 1;                                  /* input to a ghost is dropped */
    }
}

int wm_ghost_begin(ui_window *h, int kind)
{
    struct ui_window *w = wm_win(h);
    if (!w || !w->L || kind < WM_GHOST_UPDATING || kind > WM_GHOST_RESTARTING) return -EINVAL;
    if (!w->ghost) {
        /* the content as it is on screen now: the layer surface below the title */
        int top = wm_content_top(w), cw = w->cw, ch = w->ch;
        uint32_t *snap = kmalloc((size_t)cw * (size_t)ch * 4);
        if (!snap) return -ENOMEM;
        for (int y = 0; y < ch; y++) {
            const uint32_t *src = w->L->px + (size_t)(top + y) * (size_t)w->L->pw;
            uint32_t *dst = snap + (size_t)y * (size_t)cw;
            for (int x = 0; x < cw; x++) dst[x] = gfx_mix(src[x] & 0xFFFFFF, ui_tint(UI_T_SHADE) & 0xFFFFFF, 118);
        }
        w->ghost_px = snap;
        w->ghost_w = cw;
        w->ghost_h = ch;
        w->ghost_t0 = wm_now();
        /* the app's handler is out of the picture until the claim */
        w->on_event = ghost_event;
        w->user = 0;
        ui_widgets_free(w);
        w->focus = w->hover = w->capture = w->def_button = 0;
        if (cap_win == w) cap_win = 0;
        w->menus = 0;
        w->nmenus = 0;
    }
    if (w->ghost == WM_GHOST_PLACEHOLDER) {           /* back to waiting (Reopen) */
        ghost_drop_buttons(w);
        w->ghost_cb = 0;
        w->ghost_arg = 0;
    }
    w->ghost = kind;
    ghost_text_for(w);
    w->cursor = UI_CURSOR_WAIT;
    ui_timer_start(h, GHOST_TIMER, 90, 1);
    win_invalidate_all(w);
    taskbar_update();
    wm_cursor_update();
    char t[64];
    title_esc(t, wm_log_title(w));
    ui_mk("wm: ghost \"%s\" %s", t, kind == WM_GHOST_UPDATING ? "updating" : "restarting");
    return 0;
}

void wm_ghost_placeholder(ui_window *h, const char *text, const char *const *buttons, int nbuttons,
                          void (*cb)(void *arg, int button), void *arg)
{
    struct ui_window *w = wm_win(h);
    if (!w || !w->ghost) return;
    ghost_drop_buttons(w);
    w->ghost = WM_GHOST_PLACEHOLDER;
    strlcpy(w->ghost_text, text ? text : "", sizeof w->ghost_text);
    w->ghost_cb = cb;
    w->ghost_arg = arg;
    w->cursor = UI_CURSOR_ARROW;
    ui_timer_stop(h, GHOST_TIMER);
    char t[64];
    title_esc(t, wm_log_title(w));
    ui_mk("wm: ghost \"%s\" placeholder \"%s\"", t, w->ghost_text);
    if (nbuttons > 3) nbuttons = 3;
    for (int i = 0; i < nbuttons; i++) {
        const struct font *f = ui_font(UI_FONT_BODY);
        int bw = ui_text_width(f, buttons[i], -1) + 40;
        w->ghost_btn[i] = ui_button(h, 0, 0, bw, UI_CTRL_H, buttons[i], GHOST_CMD0 + i);
        if (i == 0 && w->ghost_btn[i]) ui_button_set_style(w->ghost_btn[i], UI_BUTTON_DEFAULT);
        if (w->ghost_btn[i]) w->ghost_nbtn = i + 1;
    }
    ghost_buttons_layout(w);
    ui_widgets_log(w);
    win_invalidate_all(w);
    taskbar_update();
    wm_cursor_update();
}

static void xfade_done(struct ui_layer *l) { wm_layer_free(l); }

int wm_ghost_claim(ui_window *h, ui_handler on_event, void *user)
{
    struct ui_window *w = wm_win(h);
    if (!w || !w->ghost || !w->L) return -EINVAL;
    /* a copy of the whole window as it looks now, faded out over the new content */
    struct ui_layer *L = w->L;
    if (wm_anim_ms(150) > 0 && !w->minimized) {
        struct ui_layer *o = wm_layer_new(LK_WINDOW, L->x, L->y, L->w, L->h, L->argb);
        if (o) {
            for (int y = 0; y < L->h; y++)
                memcpy(o->px + (size_t)y * (size_t)o->pw, L->px + (size_t)y * (size_t)L->pw, (size_t)L->w * 4);
            o->radius = L->radius;
            o->shadow = GFX_SH_NONE;
            o->visible = 1;
            z_remove(o);                               /* right above the window, not on top of everything */
            int at = 0;
            while (at < nz && zl[at] != L) at++;
            at = at < nz ? at + 1 : nz;
            for (int i = nz; i > at; i--) zl[i] = zl[i - 1];
            zl[at] = o;
            nz++;
            struct ui_rect r = { L->x, L->y, L->w, L->h };
            wm_layer_animate(o, AN_FADE_OUT, wm_anim_ms(150), r, r, 256, 0, xfade_done);
        }
    }
    ui_timer_stop(h, GHOST_TIMER);
    ghost_drop_buttons(w);
    kmfree(w->ghost_px);
    w->ghost_px = 0;
    w->ghost = 0;
    w->ghost_cb = 0;
    w->ghost_arg = 0;
    w->on_event = on_event;
    w->user = user;
    w->cursor = UI_CURSOR_ARROW;
    win_invalidate_all(w);
    taskbar_update();
    wm_cursor_update();
    char t[64];
    title_esc(t, wm_log_title(w));
    ui_mk("wm: ghost \"%s\" claimed", t);
    return 0;
}

/* ------------------------------------------------------------------ the pointer
 * the kernel draws it (kcursor.c, the display driver's cursor
 * plane when there is one) and moves it with the input; we pick the shape. */
static int shape_slot(int c)
{
    switch (c) {
    case UI_CURSOR_IBEAM: return 1;
    case UI_CURSOR_CROSS: return 2;
    case UI_CURSOR_RESIZE_H: return 3;
    case UI_CURSOR_RESIZE_V: return 4;
    case UI_CURSOR_WAIT: return 5;
    default: return 0;
    }
}

static int want_shape(void)
{
    if (lock_is_on) return 0;
    if (drag_kind == 2) {
        if ((drag_edges & 3) && (drag_edges & 12)) return 2;
        return (drag_edges & 3) ? 3 : 4;
    }
    struct ui_layer *l = wm_layer_at(ptr_x, ptr_y);
    struct ui_window *w = l && l->kind == LK_WINDOW ? l->owner : 0;
    if (cap_win) w = cap_win;
    if (w) {
        struct ui_rect c;
        wm_content_rect(w, &c);
        if (ui_rect_hit(&c, ptr_x, ptr_y) || cap_win) {
            ui_widget *wd = ui_widget_at(w, ptr_x - c.x, ptr_y - c.y);
            if (wd && wd->type == WT_TEXTFIELD && wd->enabled) return 1;
            int cs = wl_cursor_of(w);
            if (cs > -2) return cs;
            return shape_slot(w->cursor);
        }
    }
    return 0;
}

int wm_ptr_shape = -1;                    /* the shape shown now, -1 hidden */
void wm_cursor_update(void)
{
    if (!present_on || install_active()) return;
    if (wm_blank_on) { wm_ptr_shape = -1; comp_cursor(-1); return; }
    int s = wl_pointer_locked() ? -1 : want_shape();
    wm_ptr_shape = s;
    if ((!lock_is_on || comp_ptr_force) && comp_ptr_wanted()) {          /* the account's larger pointer: ours, the kernel's hidden (comp_ptr.c) */
        comp_ptr_set(ptr_x, ptr_y, s);
        comp_cursor(-1);
        return;
    }
    comp_ptr_off();
    if (s >= 0 && comp_ptr_moving()) return;         /* not where the kernel's one went meanwhile */
    comp_cursor(s);                       /* comp_sys.c: FBIO_CURSOR when it changed */
}

void wm_pointer(int *x, int *y) { *x = ptr_x; *y = ptr_y; }
void wm_pointer_warp(int x, int y) { ptr_x = x; ptr_y = y; }

/* ------------------------------------------------------------------ Alt+Tab */
static struct ui_layer *at_layer;
static struct ui_window *at_list[16];
static int at_n, at_sel, at_on;

static void alttab_paint(void)
{
    ui_gc g;
    wm_layer_gc(at_layer, &g);
    int W = at_layer->w, H = at_layer->h;
    gfx_clear(&g, 0, 0, W, H, 0);
    ui_fill_round(&g, 0, 0, W, H, 18, UI_TINT_A(UI_T_PANEL, ui_cur_theme.dark ? 235 : 240));
    ui_frame_round(&g, 0, 0, W, H, 18, 1, ui_color_of(UI_C_BORDER));
    const struct font *f = ui_font(UI_FONT_SMALL);
    for (int i = 0; i < at_n; i++) {
        int x = 20 + i * 132, y = 20;
        struct ui_window *w = at_list[i];
        if (i == at_sel) {
            ui_fill_round(&g, x, y, 124, 136, 12, gfx_alpha(ui_cur_theme.accent, 90));
            ui_frame_round(&g, x, y, 124, 136, 12, 2, ui_cur_theme.accent);
        }
        ui_icon(&g, w->icon > 0 ? w->icon : UI_ICON_PROGRAM, 48, x + 38, y + 22);
        struct ui_rect tb = { x + 8, y + 88, 108, f->line_h * 2 };
        ui_text_box(&g, f, tb, w->title, ui_color_of(UI_C_TEXT), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    }
    wm_layer_damage(at_layer);
}

static void alttab_start(int back)
{
    at_n = 0;
    for (int i = nz - 1; i >= 0 && at_n < 12; i--) {
        struct ui_layer *l = zl[i];
        struct ui_window *w = l->kind == LK_WINDOW ? l->owner : 0;
        if (w && w->used && !w->closing && !(w->flags & UI_WIN_NO_TASKBAR) && !wm_win(w->owner)) at_list[at_n++] = w;
    }
    for (int i = 0; i < WIN_MAX && at_n < 12; i++) {      /* minimised ones last */
        struct ui_window *w = &wins[i];
        int seen = 0;
        for (int k = 0; k < at_n; k++) seen |= at_list[k] == w;
        if (!seen && w->used && !w->closing && w->minimized && !(w->flags & UI_WIN_NO_TASKBAR)) at_list[at_n++] = w;
    }
    if (at_n < 2) { at_n = 0; return; }
    at_on = 1;
    at_sel = back ? at_n - 1 : 1;
    int W = 24 + at_n * 132 + 16, H = 176;
    at_layer = wm_layer_new(LK_ALTTAB, (scr_w - W) / 2, (wm_work_h() - H) / 2, W, H, 1);
    if (!at_layer) { at_on = 0; return; }
    at_layer->radius = 18;
    at_layer->shadow = GFX_SH_SMALL;
    at_layer->visible = 1;
    alttab_paint();
    ui_mk("wm: alttab n=%d sel=\"%s\"", at_n, wm_log_title(at_list[at_sel]));
}

static void alttab_step(int back)
{
    at_sel = (at_sel + (back ? at_n - 1 : 1)) % at_n;
    alttab_paint();
    ui_mk("wm: alttab sel=\"%s\"", wm_log_title(at_list[at_sel]));
}

static void alttab_end(int commit)
{
    if (!at_on) return;
    at_on = 0;
    struct ui_window *w = at_list[at_sel];
    wm_layer_free(at_layer);
    at_layer = 0;
    if (commit && w->used && !w->closing) ui_window_focus(wm_handle(w));
}

/* ------------------------------------------------------------------ input */
static void send_mouse(struct ui_window *w, int type, int sx, int sy, uint8_t button, uint16_t mods, int clicks)
{
    struct ui_rect c;
    wm_content_rect(w, &c);
    struct ui_event ev = { .type = type };
    ev.mouse.x = sx - c.x; ev.mouse.y = sy - c.y;
    ev.mouse.button = button;
    ev.mouse.buttons = ptr_btn;
    ev.mouse.mods = mods;
    ev.mouse.clicks = clicks;
    ui_widget *wd = w->capture ? w->capture : ui_widget_at(w, ev.mouse.x, ev.mouse.y);
    if (type == UI_EV_MOUSE_DOWN && w->capture == 0 && wd) w->capture = wd;
    if (type == UI_EV_MOUSE_MOVE) {
        ui_widget *h = ui_widget_at(w, ev.mouse.x, ev.mouse.y);
        if (h != w->hover) {
            if (w->hover) { w->hover->hover = 0; w->hover->hot = -1; ui_widget_invalidate(w->hover); }
            w->hover = h;
            if (h) { h->hover = 1; ui_widget_invalidate(h); }
        }
    }
    if (wd && ui_widget_mouse(wd, &ev)) { if (type == UI_EV_MOUSE_UP) w->capture = 0; return; }
    if (type == UI_EV_MOUSE_UP) w->capture = 0;
    if (type == UI_EV_MOUSE_DOWN && w->focus && w->focus != wd) {
        ui_widget *f = w->focus;
        w->focus = 0;
        ui_widget_blur(f);
    }
    wm_send(w, &ev);
}

static int hit_edges(struct ui_window *w, int x, int y)
{
    if (!(w->flags & UI_WIN_RESIZABLE) || w->maximized || (w->flags & UI_WIN_FULLSCREEN)) return 0;
    struct ui_rect f;
    wm_frame_rect(w, &f);
    int lx = x - f.x, ly = y - f.y, e = 0;
    if (lx >= f.w - UI_GRIP && ly >= f.h - UI_GRIP) return 2 | 8;
    if (lx < UI_EDGE) e |= 1;
    if (lx >= f.w - UI_EDGE) e |= 2;
    if (ly < 3) e |= 4;
    if (ly >= f.h - UI_EDGE) e |= 8;
    return e;
}

static void begin_drag(struct ui_window *w, int kind, int edges)
{
    if (lock_is_on) return;
    drag_win = w;
    drag_kind = kind;
    drag_edges = edges;
    wm_frame_rect(w, &drag_r0);
    drag_px = ptr_x; drag_py = ptr_y;
    drag_dx = ptr_x - w->x; drag_dy = ptr_y - w->y;
    ui_mk(kind == 1 ? "wm: titlebar \"%s\"" : "wm: grip \"%s\"", wm_log_title(w));
}

static void drag_motion(void)
{
    struct ui_window *w = drag_win;
    if (!w || !w->used || w->closing) { drag_kind = 0; return; }
    if (drag_kind == 1) {
        int nx = ptr_x - drag_dx, ny = ptr_y - drag_dy;
        if (ny < 0) ny = 0;
        if (ny > wm_work_h() - 24) ny = wm_work_h() - 24;
        if (w->maximized) {                     /* dragging a maximised window restores it under the pointer */
            int rw = w->restore.w;
            w->maximized = 0;
            win_set_shadow(w);
            drag_dx = rw * drag_dx / (w->cw ? w->cw : 1);
            nx = ptr_x - drag_dx;
            win_geometry(w, nx, ny, rw, w->restore.h - wm_content_top(w), 0);
            w->frame_dirty = 1;
            return;
        }
        win_geometry(w, nx, ny, w->cw, w->ch, 0);
    } else {
        int dx = ptr_x - drag_px, dy = ptr_y - drag_py;
        struct ui_rect r = drag_r0;
        int top = wm_content_top(w);
        if (drag_edges & 2) r.w += dx;
        if (drag_edges & 8) r.h += dy;
        if (drag_edges & 1) { int nw = r.w - dx; if (nw < w->min_w) nw = w->min_w; r.x += r.w - nw; r.w = nw; }
        if (drag_edges & 4) { int nh = r.h - dy; if (nh < w->min_h + top) nh = w->min_h + top; r.y += r.h - nh; r.h = nh; }
        win_geometry(w, r.x, r.y, r.w, r.h - top, 0);
    }
}

/* the left button is up: the move or resize ends */
static void drag_end(void)
{
    struct ui_window *w = drag_win;
    int kind = drag_kind;
    drag_kind = 0;
    drag_win = 0;
    if (w && w->used && !w->closing) {
        struct ui_rect f;
        wm_frame_rect(w, &f);
        ui_mk("wm: %s \"%s\" from %d,%d,%d,%d to %d,%d,%d,%d", kind == 1 ? "moved" : "resized", wm_log_title(w),
              drag_r0.x, drag_r0.y, drag_r0.w, drag_r0.h, f.x, f.y, f.w, f.h);
        wm_log_geometry(w);
    }
}

static void pointer_motion_hover(void)
{
    /* title button hover */
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || w->closing || !w->L) continue;
        int hb = 0;
        if (!devshell_wm() && wm_layer_at(ptr_x, ptr_y) == w->L && ptr_y - w->y < UI_TITLE_H && !NO_FRAME(w))
            hb = title_button_at(w, ptr_x - w->x, ptr_y - w->y);
        if (hb != w->hover_btn) { w->hover_btn = hb; w->frame_dirty = 1; }
        /* leaving the content */
        struct ui_rect c;
        wm_content_rect(w, &c);
        int in = wm_layer_at(ptr_x, ptr_y) == w->L && ui_rect_hit(&c, ptr_x, ptr_y);
        if (w->ptr_in && !in && cap_win != w) {
            w->ptr_in = 0;
            if (w->hover) { w->hover->hover = 0; w->hover->hot = -1; ui_widget_invalidate(w->hover); w->hover = 0; }
            struct ui_event ev = { .type = UI_EV_MOUSE_LEAVE };
            wm_send(w, &ev);
        } else if (in) w->ptr_in = 1;
    }
}

static void desktop_menu_cb(void *arg, int command, int index)
{
    (void)arg; (void)index;
    struct ui_theme t;
    switch (command) {
    case 1: ui_app_launch("files", 0); break;
    case 2: ui_theme_get(&t); t.dark = !t.dark; ui_theme_set(&t); break;
    case 3: ui_app_launch("about", 0); break;
    case 4: ui_app_launch("gallery", 0); break;
    }
}

static void desktop_menu(int x, int y)
{
    static struct ui_menu_item items[5];
    items[0] = (struct ui_menu_item){ "Open Files", 1, 0, 0, 0, 0, 0 };
    items[1] = (struct ui_menu_item){ ui_cur_theme.dark ? "Light theme" : "Dark theme", 2, 0, 0, 0, 0, 0 };
    items[2] = (struct ui_menu_item){ "Widget gallery", 4, 0, 0, 0, 0, 0 };
    items[3] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    items[4] = (struct ui_menu_item){ "About DeviOS", 3, 0, 0, 0, 0, 0 };
    ui_menu_popup_cb(x, y, items, 5, "Desktop", desktop_menu_cb, 0, 200);
}

/* ------------------------------------------------------------------ the shell's window policy
 * Under a version-2 dv-shell (stage 3) the frames, focus, raising, moving,
 * resizing, minimising and maximising are the shell's: a press or hover on a
 * title bar or a resize edge goes to it (WINPTR; after a press on the frame
 * every event until the buttons are up), a press in the content goes to the
 * app as before and to the shell (it focuses and raises).  The shell answers
 * with wm_shell_op. */
static struct ui_window *fr_hover, *fr_grab;

int wm_pointer_in(struct ui_window *w)               /* a client may take the pointer now */
{
    struct ui_rect c;
    wm_content_rect(w, &c);
    return w->L && wm_layer_at(ptr_x, ptr_y) == w->L && ui_rect_hit(&c, ptr_x, ptr_y) && !fr_grab && !drag_kind &&
           (!cap_win || cap_win == w);
}

/* deco-csd: xdg_toplevel.move (kind 1) or resize (kind 2, edges: 1 left 2 right 4 top 8 bottom) from a program that
 * draws its own title bar.  The left button that pressed on w's content is still down: that press becomes a drag of
 * the window, as one on the DeviOS title bar or a resize edge would (begin_drag, drag_motion; under dv-shell too, which
 * never saw this press).  0: it started; -1: no such press, or the window is fullscreen, or a maximised one to resize. */
int wm_begin_grab(ui_window *h, int kind, int edges)
{
    struct ui_window *w = wm_win(h);
    if (!w || w->closing || !w->L || w->minimized || lock_is_on || (w->flags & UI_WIN_FULLSCREEN)) return -1;
    if (cap_win != w || !(ptr_btn & INPUT_BTN_LEFT) || drag_kind || fr_grab || (devshell_grab() & 1)) return -1;
    edges &= 15;
    if (kind != 1 && (kind != 2 || !edges || !(w->flags & UI_WIN_RESIZABLE) || w->maximized)) return -1;
    cap_win = 0;                                    /* the program gets no more of this press */
    begin_drag(w, kind, kind == 2 ? edges : 0);
    wm_cursor_update();
    return drag_kind ? 0 : -1;
}

static int frame_part(struct ui_window *w, int x, int y)
{
    if (w->flags & UI_WIN_FULLSCREEN) return 0;
    int e = hit_edges(w, x, y);
    if (e) return 2 | e << 8;                       /* deco-csd: a window without our frame keeps its resize edges */
    return !NO_FRAME(w) && y - w->y < UI_TITLE_H ? 1 : 0;
}

static void click_count_at(int x, int y, uint8_t bit)
{
    uint64_t now = wm_now();
    int dxc = x - last_click_x, dyc = y - last_click_y;
    if (bit == last_click_btn && now - last_click_t < 450 && dxc * dxc + dyc * dyc < 36) click_count++;
    else click_count = 1;
    if (click_count > 3) click_count = 1;
    last_click_t = now; last_click_x = x; last_click_y = y; last_click_btn = bit;
}

static void mouse_shell(const struct input_event *ie, int x, int y, int moved, uint8_t pressed, uint8_t released,
                        uint16_t mods)
{
    const struct input_mouse *m = &ie->mouse;
    for (int b = 0; b < 3; b++) {
        uint8_t bit = (uint8_t)(1 << b);
        if (pressed & bit) { click_count_at(x, y, bit); ui_mk("wm: click %d,%d%s", x, y, bit == 1 ? "" : bit == 2 ? " right" : " middle"); }
    }
    if (drag_kind) {                                /* deco-csd: a program's own title bar or edge moves or resizes it */
        if (moved) drag_motion();
        if (!(ptr_btn & INPUT_BTN_LEFT)) drag_end();
        return;
    }
    if (devshell_grab() & 1) { devshell_grab_mouse(ie, x, y, click_count); return; }      /* its menus, Alt+Tab */
    if (fr_grab) {                                  /* a press on a frame: all of it to the shell */
        if (fr_grab->used && !fr_grab->closing) devshell_winptr(fr_grab, 5, ie, x, y, click_count);
        if (!(ptr_btn & 7)) fr_grab = 0;
        return;
    }
    if (ui_menu_open_any() && ui_menu_route_mouse(ie, x, y)) return;      /* a menu bar's menu (the app's) */
    struct ui_layer *l = wm_layer_at(x, y);
    struct ui_window *w = l && l->kind == LK_WINDOW ? l->owner : 0;
    int part = w && !w->modal_count ? frame_part(w, x, y) : 0;
    if (moved) {
        if (cap_win && cap_win->used && !cap_win->closing) send_mouse(cap_win, UI_EV_MOUSE_MOVE, x, y, 0, mods, 0);
        else {
            devshell_mouse(ie, x, y);               /* its layers: hover and leave */
            if (w && part) devshell_winptr(w, part, ie, x, y, 0);
            else if (w) {
                struct ui_rect c;
                wm_content_rect(w, &c);
                if (ui_rect_hit(&c, x, y) && !w->modal_count) send_mouse(w, UI_EV_MOUSE_MOVE, x, y, 0, mods, 0);
            }
            struct ui_window *fh = w && part ? w : 0;
            if (fr_hover && fr_hover != fh && fr_hover->used && !fr_hover->closing) devshell_winptr(fr_hover, 4, ie, x, y, 0);
            fr_hover = fh;
        }
        pointer_motion_hover();
    }
    if ((m->wheel || m->hwheel) && (!cap_win || cap_win == w)) {   /* also with a button held */
        if (devshell_is_layer(l)) devshell_mouse(ie, x, y);
        else if (w && !w->modal_count) {
            struct ui_rect c;
            wm_content_rect(w, &c);
            struct ui_event ev = { .type = UI_EV_WHEEL };
            ev.wheel.x = x - c.x; ev.wheel.y = y - c.y; ev.wheel.dy = m->wheel; ev.wheel.dx = m->hwheel; ev.wheel.mods = mods;
            ui_widget *wd = ui_widget_at(w, ev.wheel.x, ev.wheel.y);
            if (!wd || !ui_widget_mouse(wd, &ev)) wm_send(w, &ev);
        }
    }
    for (int b = 0; b < 3; b++) {
        uint8_t bit = (uint8_t)(1 << b);
        if (pressed & bit) {
            if (start_menu_open() && (!l || l->kind != LK_START)) {
                struct ui_rect sb;
                taskbar_button_rect(0, &sb);
                start_menu_close();
                if (ui_rect_hit(&sb, x, y)) continue;
            }
            if (devshell_is_layer(l)) { devshell_desktop_mouse(ie, x, y, click_count); continue; }
            if (l && l->kind == LK_TOAST) { if (bit == INPUT_BTN_LEFT) update_toast_click(l, x, y); continue; }
            if (!w) { devshell_desktop_mouse(ie, x, y, click_count); continue; }
            if (part && bit != INPUT_BTN_MIDDLE) {
                devshell_winptr(w, part, ie, x, y, click_count);
                fr_grab = w;
                continue;
            }
            devshell_winptr(w, 3, ie, x, y, click_count);       /* the shell focuses and raises it */
            if (w->modal_count) continue;
            int fy = y - w->y;
            if (bit == INPUT_BTN_LEFT && w->mb_h && fy >= UI_TITLE_H && fy < UI_TITLE_H + w->mb_h) {
                ui_menubar_mouse(w, x - w->x, fy - UI_TITLE_H, 1);
                continue;
            }
            if (fy >= wm_content_top(w)) {
                cap_win = w;
                send_mouse(w, UI_EV_MOUSE_DOWN, x, y, bit, mods, click_count);
            }
        }
        if (released & bit) {
            if (devshell_is_layer(l)) devshell_desktop_mouse(ie, x, y, click_count);
            if (cap_win) {
                struct ui_window *cw = cap_win;
                if (!(ptr_btn & 7)) cap_win = 0;
                if (cw->used && !cw->closing) send_mouse(cw, UI_EV_MOUSE_UP, x, y, bit, mods, click_count);
            }
        }
    }
}

/* the keys whose policy is the shell's; 1 = it took the key */
static int key_shell(const struct input_key *k)
{
    if (devshell_grab() & 2) return devshell_key_fwd(k);
    uint16_t mods = k->mods;
    if (!k->down) return 0;
    if (k->code == KEY_TAB && (mods & MOD_ALT) && !(mods & MOD_CTRL)) {
        ui_menu_close_all();
        start_menu_close();
        devshell_hotkey((mods & MOD_SHIFT) ? 2 : 1);
        return 1;
    }
    if (k->code == KEY_F4 && (mods & MOD_ALT)) { devshell_hotkey(3); return 1; }
    if (k->code == KEY_UP && (mods & MOD_GUI)) { devshell_hotkey(4); return 1; }
    if (k->code == KEY_DOWN && (mods & MOD_GUI)) { devshell_hotkey(5); return 1; }
    /* wm-tiling: snapping to halves (+Shift: to the monitor beside), the tabs of a group, tiling (the shell's; an older
     * one leaves them) */
    if ((mods & MOD_GUI) && !(mods & (MOD_CTRL | MOD_ALT))) {
        if (k->code == KEY_LEFT) { devshell_hotkey((mods & MOD_SHIFT) ? 11 : 6); return 1; }
        if (k->code == KEY_RIGHT) { devshell_hotkey((mods & MOD_SHIFT) ? 12 : 7); return 1; }
        if (k->code == KEY_PAGEUP) { devshell_hotkey(8); return 1; }
        if (k->code == KEY_PAGEDOWN) { devshell_hotkey(9); return 1; }
        if (k->code == KEY_T && !k->repeat) { devshell_hotkey(10); return 1; }
    }
    return 0;
}

/* what the shell decided (devshell.c runs it in the desktop task) */
void wm_shell_op(uint32_t id, int op, int x, int y, int fw, int fh)
{
    struct ui_window *w = wm_win((ui_window *)(uintptr_t)id);
    if (!w || w->closing) return;
    if ((w->flags & UI_WIN_FULLSCREEN) && (op == SH_WOP_MOVE || op == SH_WOP_GEOM || op == SH_WOP_UNMAX_AT)) return;
    int top = wm_content_top(w);
    switch (op) {
    case SH_WOP_FOCUS: ui_window_focus(wm_handle(w)); break;
    case SH_WOP_MIN: wm_minimize(w); break;
    case SH_WOP_RESTORE: wm_restore(w); break;
    case SH_WOP_MAX: ui_window_maximize(wm_handle(w), x); break;
    case SH_WOP_CLOSE: wm_request_close(w); break;
    case SH_WOP_MOVE: {
        struct ui_rect oa;                                    /* multimon: the title bar stays on an output */
        out_area_of(x, y, w->cw, 24, 1, &oa);
        if (y < oa.y) y = oa.y;
        if (y > oa.y + oa.h - 24) y = oa.y + oa.h - 24;
        win_geometry(w, x, y, w->cw, w->ch, 0);
        break;
    }
    case SH_WOP_GEOM:
        if (w->maximized) { w->maximized = 0; win_set_shadow(w); w->frame_dirty = 1; }
        win_geometry(w, x, y, fw, fh - top, 0);
        break;
    case SH_WOP_LOG: wm_log_geometry(w); break;
    case SH_WOP_UNMAX_AT: {
        if (!w->maximized) break;
        int rw = w->restore.w, dx = rw * fw / (w->cw ? w->cw : 1);
        w->maximized = 0;
        win_set_shadow(w);
        win_geometry(w, x - dx, y, rw, w->restore.h - top, 0);
        w->frame_dirty = 1;
        break;
    }
    case SH_WOP_TABHIDE: {                                    /* wm-tiling: a tab behind another one of its group */
        if (!w->L || w->minimized) break;
        if (x) {
            if (!w->L->visible) break;
            wm_layer_show(w->L, 0);
            wm_damage(w->L->x - 40, w->L->y - 40, w->L->w + 80, w->L->h + 80);   /* its shadow too */
            ui_mk("wm: tab hidden \"%s\"", wm_log_title(w));
            if (focus_win == w) { focus_win = 0; focus_next(w); }
        } else {
            if (!w->L->visible) {
                wm_layer_show(w->L, 1);
                ui_mk("wm: tab shown \"%s\"", wm_log_title(w));
            }
            win_focus(w);
            wm_layer_damage(w->L);
        }
        taskbar_update();
        comp_wins_dirty();
        break;
    }
    }
}

/* /etc/devios/mouse.conf (Settings > Mouse and keyboard): "swap=1" the right button is the main one,
 * "reverse=1" the page follows the fingers.  Looked at with the mouse's own events, at most once a second. */
static int mouse_swap, mouse_reverse;
static void mouse_conf(void)
{
    static uint64_t next, ino, mt;
    uint64_t now = wm_now();
    struct vfs_stat st;
    if (now < next) return;
    next = now + 1000;
    if (vfs_stat("/etc/devios/mouse.conf", &st)) { mouse_swap = mouse_reverse = 0; ino = 0; return; }
    if ((uint64_t)st.ino == ino && (uint64_t)st.mtime == mt) return;
    ino = (uint64_t)st.ino;
    mt = (uint64_t)st.mtime;
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all("/etc/devios/mouse.conf", &d, &n, 4096)) return;
    mouse_swap = strstr(d, "swap=1") != 0;
    mouse_reverse = strstr(d, "reverse=1") != 0;
    kmfree(d);
    klog(KLOG_INFO, "wm: mouse swap %d reverse %d", mouse_swap, mouse_reverse);
}
static uint8_t swap12(uint8_t b) { return (uint8_t)((b & ~3) | (b & 1) << 1 | (b >> 1 & 1)); }

static void mouse_event1(const struct input_event *ie);
static void mouse_event(const struct input_event *ie)
{
    mouse_conf();
    if (!mouse_swap && !mouse_reverse) { mouse_event1(ie); return; }
    struct input_event e = *ie;
    if (mouse_swap) { e.mouse.buttons = swap12(e.mouse.buttons); e.mouse.changed = swap12(e.mouse.changed); }
    if (mouse_reverse) { e.mouse.wheel = -e.mouse.wheel; e.mouse.hwheel = -e.mouse.hwheel; }
    mouse_event1(&e);
}
static void mouse_event1(const struct input_event *ie)
{
    const struct input_mouse *m = &ie->mouse;
    uint16_t mods = input_mods();
    int nx = m->x, ny = m->y;
    if (wl_pointer_event(ie, &nx, &ny)) {               /* a game holds it */
        ptr_btn = m->buttons;
        wm_cursor_update();
        return;
    }
    int moved = nx != ptr_x || ny != ptr_y;
    ptr_x = nx; ptr_y = ny;
    if (ptr_x < 0) ptr_x = 0;
    if (ptr_y < 0) ptr_y = 0;
    if (ptr_x >= scr_w) ptr_x = scr_w - 1;
    if (ptr_y >= scr_h) ptr_y = scr_h - 1;
    if (comp_out_multi()) {                             /* multimon: never in a gap between outputs */
        int cx = ptr_x, cy = ptr_y;
        comp_out_clamp(&cx, &cy);
        if (cx != ptr_x || cy != ptr_y) { ptr_x = cx; ptr_y = cy; comp_ptr_put(); }
    }
    uint8_t pressed = m->changed & m->buttons, released = m->changed & ~m->buttons;
    ptr_btn = m->buttons;
    int x = ptr_x, y = ptr_y;
    if (wl_grab_mouse(x, y, pressed, released, m->wheel, m->hwheel, moved)) { wm_cursor_update(); return; }
    if ((m->changed & 0x18) && !(devshell_grab() & 1) && !ui_menu_open_any()) {
        struct ui_layer *l = wm_layer_at(x, y);
        struct ui_window *w = l && l->kind == LK_WINDOW ? l->owner : 0;
        wl_side_buttons(w && !w->modal_count ? w : 0, x, y, m->changed, m->buttons);
    }
    if (devshell_wm()) { mouse_shell(ie, x, y, moved, pressed, released, mods); wm_cursor_update(); return; }

    if (moved) {
        if (drag_kind) drag_motion();
        else if (cap_win && cap_win->used && !cap_win->closing) send_mouse(cap_win, UI_EV_MOUSE_MOVE, x, y, 0, mods, 0);
        else if (!ui_menu_open_any() || !ui_menu_route_mouse(ie, x, y)) {
            struct ui_layer *l = wm_layer_at(x, y);
            if (l && l->kind == LK_TASKBAR) taskbar_mouse(ie, x, y);
            else if (l && l->kind == LK_START) start_menu_mouse(ie, x, y);
            else if (l && l->kind == LK_WINDOW && l->owner) {
                struct ui_window *w = l->owner;
                struct ui_rect c;
                wm_content_rect(w, &c);
                if (ui_rect_hit(&c, x, y) && !w->modal_count) send_mouse(w, UI_EV_MOUSE_MOVE, x, y, 0, mods, 0);
            }
            if (!l || l->kind != LK_TASKBAR) taskbar_mouse(0, x, y);
        }
        pointer_motion_hover();
    }
    if (m->wheel) {
        struct ui_layer *l = wm_layer_at(x, y);
        if (ui_menu_open_any() && ui_menu_route_mouse(ie, x, y)) { }
        else if (l && l->kind == LK_START) start_menu_mouse(ie, x, y);
        else if (l && l->kind == LK_WINDOW && l->owner && !((struct ui_window *)l->owner)->modal_count) {
            struct ui_window *w = l->owner;
            struct ui_rect c;
            wm_content_rect(w, &c);
            struct ui_event ev = { .type = UI_EV_WHEEL };
            ev.wheel.x = x - c.x; ev.wheel.y = y - c.y; ev.wheel.dy = m->wheel; ev.wheel.dx = m->hwheel; ev.wheel.mods = mods;
            ui_widget *wd = ui_widget_at(w, ev.wheel.x, ev.wheel.y);
            if (!wd || !ui_widget_mouse(wd, &ev)) wm_send(w, &ev);
        }
    }
    for (int b = 0; b < 3; b++) {
        uint8_t bit = (uint8_t)(1 << b);
        if (pressed & bit) {
            uint64_t now = wm_now();
            int dxc = x - last_click_x, dyc = y - last_click_y;
            if (bit == last_click_btn && now - last_click_t < 450 && dxc * dxc + dyc * dyc < 36) click_count++;
            else click_count = 1;
            if (click_count > 3) click_count = 1;
            last_click_t = now; last_click_x = x; last_click_y = y; last_click_btn = bit;
            ui_mk("wm: click %d,%d%s", x, y, bit == 1 ? "" : bit == 2 ? " right" : " middle");
            if (ui_menu_open_any() && ui_menu_route_mouse(ie, x, y)) continue;
            struct ui_layer *l = wm_layer_at(x, y);
            if (start_menu_open() && (!l || l->kind != LK_START)) {
                struct ui_rect sb;
                taskbar_button_rect(0, &sb);
                start_menu_close();
                if (ui_rect_hit(&sb, x, y)) continue;      /* the start button toggles it shut */
            }
            if (l && l->kind == LK_TASKBAR) { taskbar_mouse(ie, x, y); continue; }
            if (l && l->kind == LK_START) { start_menu_mouse(ie, x, y); continue; }
            if (l && (l->kind == LK_TOAST)) { if (bit == INPUT_BTN_LEFT) update_toast_click(l, x, y); continue; }
            struct ui_window *w = l && l->kind == LK_WINDOW ? l->owner : 0;
            if (!w) {
                if (devshell_on()) devshell_desktop_mouse(ie, x, y, click_count);   /* dv-shell's desktop */
                else if (bit == INPUT_BTN_RIGHT) desktop_menu(x, y);
                continue;
            }
            if (w->modal_count) { win_focus(w); continue; }
            win_focus(w);
            int fx = x - w->x, fy = y - w->y;
            if (bit == INPUT_BTN_LEFT && !(w->flags & UI_WIN_FULLSCREEN)) {
                int e = hit_edges(w, x, y);
                if (e) { begin_drag(w, 2, e); continue; }
                if (fy < UI_TITLE_H && !NO_FRAME(w)) {
                    int tbn = title_button_at(w, fx, fy);
                    if (tbn) { w->press_btn = tbn; w->frame_dirty = 1; continue; }
                    if (click_count == 2 && (w->flags & UI_WIN_RESIZABLE)) {
                        ui_window_maximize(wm_handle(w), !w->maximized);
                        continue;
                    }
                    begin_drag(w, 1, 0);
                    continue;
                }
                if (w->mb_h && fy < UI_TITLE_H + w->mb_h) { ui_menubar_mouse(w, fx, fy - UI_TITLE_H, 1); continue; }
            }
            if (fy >= wm_content_top(w)) {
                cap_win = w;
                send_mouse(w, UI_EV_MOUSE_DOWN, x, y, bit, mods, click_count);
            }
        }
        if (released & bit) {
            if (drag_kind && bit == INPUT_BTN_LEFT) { drag_end(); continue; }
            if (ui_menu_open_any() && ui_menu_route_mouse(ie, x, y)) continue;
            for (int i = 0; i < WIN_MAX; i++) {
                struct ui_window *w = &wins[i];
                if (!w->used || w->closing || !w->press_btn || bit != INPUT_BTN_LEFT) continue;
                int b2 = w->press_btn;
                w->press_btn = 0;
                w->frame_dirty = 1;
                if (title_button_at(w, x - w->x, y - w->y) != b2) continue;
                if (b2 == 1) { ui_mk("wm: closebox \"%s\"", wm_log_title(w)); wm_request_close(w); }
                else if (b2 == 2) { ui_mk("wm: maxbox \"%s\"", wm_log_title(w)); ui_window_maximize(wm_handle(w), !w->maximized); }
                else { ui_mk("wm: minbox \"%s\"", wm_log_title(w)); wm_minimize(w); }
            }
            struct ui_layer *l = wm_layer_at(x, y);
            if (l && l->kind == LK_TASKBAR) taskbar_mouse(ie, x, y);
            else if (l && l->kind == LK_START) start_menu_mouse(ie, x, y);
            if (cap_win) {
                struct ui_window *w = cap_win;
                if (!(ptr_btn & 7)) cap_win = 0;
                if (w->used && !w->closing) send_mouse(w, UI_EV_MOUSE_UP, x, y, bit, mods, click_count);
            }
        }
    }
    wm_cursor_update();
}

static int key_window_default(struct ui_window *w, const struct input_key *k)
{
    if (!k->down) return 0;
    if (k->code == KEY_TAB && !(k->mods & (MOD_CTRL | MOD_ALT))) { ui_widget_focus_next(w, (k->mods & MOD_SHIFT) != 0); return 1; }
    if ((k->code == KEY_ENTER || k->code == KEY_KPENTER) && w->def_button && w->def_button->enabled) {
        struct ui_event ev = { .type = UI_EV_COMMAND };
        ev.widget = w->def_button;
        ev.command.id = w->def_button->command;
        ui_mk("ui: button \"%s\" \"%s\"", wm_log_title(w), w->def_button->text ? w->def_button->text : "");
        wm_send(w, &ev);
        return 1;
    }
    if (k->code == KEY_ESC && (w->flags & UI_WIN_DIALOG)) { wm_request_close(w); return 1; }
    return 0;
}

static void key_event(const struct input_key *k)
{
    if (install_active()) {     /* installer mode: every key to the install screen, no shortcuts */
        struct ui_window *w = wm_focused();
        struct ui_event ev = { .type = UI_EV_KEY };
        ev.key = *k;
        if (w) wm_send(w, &ev);
        return;
    }
    int super = k->code == KEY_LEFTMETA || k->code == KEY_RIGHTMETA;
    if (k->down && !super) super_alone = 0;         /* also for Super+arrows, which key_shell takes */
    if (k->down && k->code == KEY_ESC && (k->mods & MOD_CTRL) && (k->mods & MOD_SHIFT) && !(k->mods & (MOD_ALT | MOD_GUI))) {
        if (!k->repeat) ui_app_launch("tasks", 0);  /* the Task Manager, whatever has the keys */
        return;
    }
    if (k->down && !k->repeat && k->code == KEY_L && (k->mods & MOD_GUI) && !(k->mods & (MOD_CTRL | MOD_ALT)) && lock_wanted()) {
        lock_now("Super+L");                        /* the lock (lock.c) */
        return;
    }
    if (k->down && k->code == KEY_SYSRQ && !(k->mods & (MOD_CTRL | MOD_GUI))) {    /* screenshots (comp_shot.c), whatever has the keys */
        if (!k->repeat) comp_shot_take(k->mods & MOD_ALT ? SHOT_WINDOW : k->mods & MOD_SHIFT ? SHOT_SCREEN : SHOT_DESKTOP);
        return;
    }
    if (devshell_wm() && key_shell(k)) return;      /* Alt+Tab, Alt+F4, Super+arrows, its grabs */
    uint16_t mods = k->mods;
    if (super) {
        if (k->down && !k->repeat) super_alone = 1;
        else if (!k->down && super_alone) { super_alone = 0; start_menu_toggle(); }
        return;
    }
    /* Alt+Tab */
    if (at_on) {
        if (!k->down && (k->code == KEY_LEFTALT || k->code == KEY_RIGHTALT)) { alttab_end(1); return; }
        if (k->down && k->code == KEY_TAB) { alttab_step((mods & MOD_SHIFT) != 0); return; }
        if (k->down && k->code == KEY_ESC) { alttab_end(0); return; }
        return;
    }
    if (k->down && k->code == KEY_TAB && (mods & MOD_ALT) && !(mods & MOD_CTRL)) {
        ui_menu_close_all();
        start_menu_close();
        alttab_start((mods & MOD_SHIFT) != 0);
        return;
    }
    if (!k->down) {
        struct ui_window *w = wm_focused();
        if (w) {
            if (w->focus && ui_widget_key(w->focus, &(struct ui_event){ .type = UI_EV_KEY, .key = *k })) return;
            struct ui_event ev = { .type = UI_EV_KEY };
            ev.key = *k;
            wm_send(w, &ev);
        }
        return;
    }
    if (k->code == KEY_F4 && (mods & MOD_ALT)) {
        struct ui_window *w = wm_focused();
        ui_mk("wm: alt+f4");
        if (w) wm_request_close(w);
        return;
    }
    if (k->code == KEY_T && (mods & MOD_CTRL) && (mods & MOD_ALT)) {    /* +Shift = the Rescue Terminal */
        if (!(mods & MOD_SHIFT)) ui_app_launch("terminal", 0);   /* +Shift: kdisp.c takes it before input comes here */
        return;
    }
    /* the Ctrl+Alt+E Editor and Ctrl+Alt+S Settings (its stub desktop had them) */
    if ((k->code == KEY_E || k->code == KEY_S) && (mods & MOD_CTRL) && (mods & MOD_ALT)) {
        ui_app_launch(k->code == KEY_E ? "editor" : "settings", 0);
        return;
    }
    if (k->code == KEY_UP && (mods & MOD_GUI)) {
        struct ui_window *w = wm_focused();
        if (w) ui_window_maximize(wm_handle(w), !w->maximized);
        return;
    }
    if (k->code == KEY_DOWN && (mods & MOD_GUI)) {
        struct ui_window *w = wm_focused();
        if (w && w->maximized) ui_window_maximize(wm_handle(w), 0);
        else if (w) wm_minimize(w);
        return;
    }
    if (k->code == KEY_F1 && !(mods & (MOD_CTRL | MOD_ALT | MOD_SHIFT)) && !wl_own_f1(wm_focused())) { wm_build_requested = 1; return; }
    if (ui_menu_open_any() && ui_menu_route_key(k)) return;
    if (start_menu_open() && start_menu_key(k)) return;
    struct ui_window *w = wm_focused();
    if (!w) return;
    if (w->mb_h && ui_menubar_accel(w, k)) return;
    struct ui_event ev = { .type = UI_EV_KEY };
    ev.key = *k;
    if (w->focus && w->focus->enabled && ui_widget_key(w->focus, &ev)) return;
    if (wm_send(w, &ev)) return;
    key_window_default(w, k);
}

/* declared in ui_priv.h long ago; a popup grab ends the press */
void wm_set_capture_none(void) { cap_win = 0; }

/* the lock (lock.c): on, everything the user was in the middle of ends and nobody has the focus; off, the
 * window that had it (or that asked for it meanwhile) gets it */
void wm_lock(int on)
{
    struct ui_window *w = focus_win;
    if (on) {
        ui_menu_close_all();
        start_menu_close();
        alttab_end(0);
        if (devshell_grab() & 2) {                   /* the shell's Alt+Tab waits for Alt's release */
            struct input_key k;
            memset(&k, 0, sizeof k);
            k.code = KEY_LEFTALT;
            devshell_key_fwd(&k);
        }
        drag_kind = 0;
        drag_win = 0;
        cap_win = 0;
        fr_grab = 0;
        super_alone = 0;
        lock_focus = w ? wm_handle(w) : 0;
        focus_win = 0;
        if (w && w->used && !w->closing) {
            struct ui_event ev = { .type = UI_EV_BLUR };
            w->frame_dirty = 1;
            win_set_shadow(w);
            wm_send(w, &ev);
            if (w->focus) ui_widget_blur(w->focus);
        }
        wl_lock();
        taskbar_update();
        return;
    }
    w = lock_focus ? wm_win(lock_focus) : 0;
    lock_focus = 0;
    if (w && (w->closing || w->minimized || csess_hides(w))) w = 0;
    for (int i = nz - 1; i >= 0 && !w; i--) {
        struct ui_window *o = zl[i]->kind == LK_WINDOW ? zl[i]->owner : 0;
        if (o && o->used && !o->closing && !o->minimized && !csess_hides(o)) w = o;
    }
    if (w) win_focus(w);
    wl_unlock();
    wm_cursor_update();
}
int wm_lock_busy(void) { return wm_win_count(); }

/* the whole screen black and the pointer hidden, as a monitor switched off would look; DeviOS's
 * display drivers have no power saving of the monitor itself, so it stays lit (a laptop's backlight goes down too:
 * It ends with "unblank" on /run/dv-lock or with any key or movement here, as a monitor wakes; that event itself goes to nobody. */
int wm_blank_on;
void wm_blank(int on, const char *why)
{
    if (!on == !wm_blank_on) return;
    wm_blank_on = on;
    if (on) vfs_write_all("/run/dv-screen-off", "1\n", 2); else dv_unlink("/run/dv-screen-off");
    klog(KLOG_INFO, "comp: screen %s (%s)", on ? "off" : "on", why);
    wm_lock_damage(0, 0, vga_w, vga_h);
    if (on) comp_cursor(-1); else wm_cursor_update();
}

void wm_route(const struct input_event *ev)
{
    if (wm_blank_on) {                               /* a key or the pointer wakes the screen; the event itself goes to nobody */
        if (ev->type == INPUT_KEY || (ev->type == INPUT_MOUSE && (ev->mouse.dx || ev->mouse.dy || ev->mouse.changed || ev->mouse.wheel))) wm_blank(0, "input");
        return;
    }
    if (lock_is_on) { lock_input(ev); return; }      /* the lock: no program, menu or shortcut */
    if (ev->type == INPUT_MOUSE) mouse_event(ev);
    else if (ev->type == INPUT_KEY) {
        wl_key_state(&ev->key);                      /* what is held, whoever takes the event */
        key_event(&ev->key);
        wl_key_sync();
    }
}

/* ------------------------------------------------------------------ tick + init */
/* an engine that came after the compositor started: the wallpaper and the layers move into its pool */
static void gx_adopt(void)
{
    size_t wb = (size_t)vga_w * (size_t)vga_h * 4;
    int moved = 0;
    wm_worker_wait();
    for (int i = 0; i < SHD_MAX; i++) if (shd[i].copy) shd_drop(shd[i].ext);   /* a pool before this one: made again */
    uint32_t *wp = gxa_alloc(wb);
    if (wp && wm_wallpaper) { memcpy(wp, wm_wallpaper, wb); if (!gxa_free(wm_wallpaper)) kmfree(wm_wallpaper); wm_wallpaper = wp; moved++; }
    else if (wp) gxa_free(wp);
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *l = &layers[i];
        if (!l->used || l->ext || !l->px || gxa_in_pool(l->px, 4)) continue;
        size_t n = (size_t)l->pw * (size_t)l->ph * 4;
        uint32_t *p = gxa_alloc(n);
        if (!p) continue;
        memcpy(p, l->px, n);
        if (!gxa_free(l->px)) kmfree(l->px);  /* an earlier pool's block stays where it is */
        l->px = p;
        moved++;
    }
    klog(KLOG_INFO, "gxa: an engine came (after the desktop, or its driver again): %d surfaces moved into its pool", moved);
    wm_damage_all();
}

void wm_tick(void)
{
    if (gxa_tick()) gx_adopt();
    gx_log(0);                               /* the engine's share, every 10 s while it changes */
    win_reap();
    title_log_tick();                        /* sweep3 */
    timers_tick();
    layers_tick();
    ui_widgets_tick();
    ui_toast_tick();
    if (!install_active()) taskbar_tick();
    if (!install_active()) wm_stats_tick();   /* the corner text, once a second */
}

/* multimon: the canvas has a new size (comp_outputs_reload): the wallpaper's memory, the check buffer, windows that are
 * on no output now (to the primary), the pointer.  The wallpaper's picture is drawn again by comp_relayout. */
void wm_relayout(void)
{
    wm_worker_wait();
    scr_w = vga_w; scr_h = vga_h;
    if (wm_wallpaper && !gxa_free(wm_wallpaper)) kmfree(wm_wallpaper);
    wm_wallpaper = gxa_alloc((size_t)vga_w * (size_t)vga_h * 4);
    if (!wm_wallpaper) wm_wallpaper = kmalloc((size_t)vga_w * (size_t)vga_h * 4);
    if (wm_wallpaper) memset(wm_wallpaper, 0, (size_t)vga_w * (size_t)vga_h * 4);
    if (chk_buf) { kmfree(chk_buf); chk_buf = 0; }
    int moved = 0;
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || w->closing) continue;
        if (comp_out_at(w->x + 24, w->y + 8) >= 0) continue;     /* its title bar is on a screen */
        struct ui_rect a;
        comp_out_rect(comp_out_primary(), 1, UI_TB_H, &a.x, &a.y, &a.w, &a.h);
        ui_window_move(wm_handle(w), a.x + 40 + 32 * (moved % 8), a.y + 40 + 32 * (moved % 8));
        moved++;
    }
    comp_out_clamp(&ptr_x, &ptr_y);
    if (moved) klog(KLOG_INFO, "wm: %d windows moved to the primary screen (theirs went)", moved);
    wm_damage_all();
}

void wm_init(void)
{
    scr_w = vga_w; scr_h = vga_h;
    gxa_init();                              /* the graphics engine's pool first, the wallpaper goes there */
    wm_wallpaper = gxa_alloc((size_t)vga_w * (size_t)vga_h * 4);
    if (!wm_wallpaper) wm_wallpaper = kmalloc((size_t)vga_w * (size_t)vga_h * 4);
    gfx_shadow_init();
    for (int r = 1; r <= 18; r++) gfx_corner(r);
    gfx_icons_init();
    ptr_x = scr_w / 2; ptr_y = scr_h / 2;
    wm_wallpaper_gradient();
    vfs_write_all("/tmp/.dv-mouse-conf", "1\n", 2);  /* Settings shows its two switches for the mouse only with this; it may open before the mouse moves */
}
