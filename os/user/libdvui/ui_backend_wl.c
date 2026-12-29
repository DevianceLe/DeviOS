/* ui_backend_wl.c -- libdvui's backend: the toolkit (lib/ui, built
 * -DUI_BACKEND_WAYLAND) as a Wayland client in ring 3.  It is the
 * ring-3 replacement for wm.c and desktop.c: windows, layers, timers, input
 * routing and painting, with the compositor (the server in wm.c,
 * or any Wayland compositor) doing the frames, stacking and the screen.
 *
 * COORDINATES
 *   The compositor places windows; the app never learns where.  The toolkit
 *   keeps working in "screen" coordinates all the same, in a virtual space
 *   where every window's surface starts at (0, 0): a window's frame origin is
 *   (0, -UI_TITLE_H) (the title bar is the compositor's, above the surface),
 *   its menu bar is the surface's top UI_MENUBAR_H rows and its content
 *   follows.  So the markers (ui: widget, ui: menu, ui: menubar) are in
 *   SURFACE coordinates; the compositor's own "ui: content" marker for the
 *   window gives the surface's place on the screen.
 *   Menus and tooltips are layers with virtual screen positions; each becomes
 *   an xdg_popup placed at its position relative to its parent surface (the
 *   window that got the last input, or the menu it hangs from).  The virtual
 *   screen is huge, so the toolkit never clamps a menu; the compositor slides
 *   or flips it into view (constraint adjustment).
 *
 * PAINTING
 *   As in the core: each window has a retained surface (its layer's pixels)
 *   that the toolkit paints dirty parts of.  A commit copies the damage into
 *   a wl_shm buffer (up to three per surface; a reused buffer also gets what
 *   changed since it was last shown), attaches it and asks for a frame
 *   callback; the next paint waits for that callback (DVUI_UNPACED=1: it does
 *   not, for measuring).  Opaque windows use XRGB8888; translucent windows
 *   and rounded popups ARGB8888, premultiplied here.
 *
 * INPUT
 *   wl_pointer / wl_keyboard events become the core's routing (menus first,
 *   then the menu bar's accelerators, the focused widget, the window's
 *   handler, Tab/Enter/Esc).  Keys arrive as evdev codes and are mapped to
 *   the HID usage codes of input.h; the character comes from the US layout
 *   (the same table as input.c); autorepeat is ours (repeat_info).
 *
 * THE MAIN LOOP
 *   ui_run(): poll over the Wayland socket, the ui_post pipe and the app's
 *   fds (ui_watch_fd), with the next timer as the timeout.  One pass is
 *   desktop_iterate(), which the dialogs' _wait forms also call (they may run
 *   on the UI thread in ring 3).  The toolkit is used from the UI thread only. */
#include "ui_priv.h"
#include "input.h"
#include "dvsys.h"
#include "dvwl.h"
#include "dvwl_protocols.h"
#include "ui_clip.h"

#define LAYER_MAX 64
#define WIN_MAX   32
#define TIMER_MAX 64
#define NBUF      3
#define NDMG      8
#define VIRT_BIG  (1 << 20)
#define WATCH_MAX 16
#define RESTORE_MAX 8

/* ------------------------------------------------------------------ display scale The toolkit lays out
 * in logical pixels; a layer's pixels and the shm buffers are real size (gfx_px of the logical rect),
 * the gc over them scales (ui_gfx.c).  The surface tells the compositor its logical size with a
 * wp_viewport destination (or buffer_scale at 200 % without a viewporter); input and configure sizes
 * come in logical pixels.  At 100 % every size below is the logical one. */
#define SP(v) gfx_px(v)

/* ------------------------------------------------------------------ state */
static struct dvwl_conn *C;
static struct dvwl_obj *g_reg, *g_comp, *g_shm, *g_wmb, *g_deco, *g_seat, *g_ptr, *g_kbd, *g_out, *g_ddm;
static struct dvwl_obj *g_sess, *g_shell;
static struct dvwl_obj *g_vp;                  /* wp_viewporter (display scale) */
static uint32_t seat_ver;
static int out_w = 1280, out_h = 800;
static char app_id[64] = "app";
static int unpaced;
static int quit_req, ever_opened;
static int theme_remote;

uint32_t *wm_wallpaper;
int wm_compose_us_last;
uint64_t wm_idle_us;
int ui_launching_app;
int wm_build_requested;
int ui_anim_scale = 1;

struct wbuf {
    struct dvwl_obj *b;
    uint32_t *px;
    size_t size;
    int w, h, busy;
    struct ui_rect stale[NDMG];
    int nstale, all_stale;
};

struct wsurf {
    struct dvwl_obj *s, *xs, *top, *pop, *deco, *cb;
    struct ui_layer *parent;        /* popups: the layer it hangs from */
    int ox, oy, w, h;               /* the surface = this rect of the layer's pixels */
    int argb;                       /* buffer format chosen at the first buffer */
    int configured, mapped, dormant;
    int cfg_w, cfg_h, cfg_max, cfg_full, cfg_act;
    int want_frame;
    struct dvwl_obj *vp;            /* display scale: its wp_viewport (destination = the logical size) */
    int vp_w, vp_h, bscale;
    struct wbuf buf[NBUF];
    struct ui_rect dmg[NDMG];
    int ndmg;
};

static struct ui_layer layers[LAYER_MAX];
static struct wsurf surfs[LAYER_MAX];
#define SURF(l) (&surfs[(l) - layers])

static struct ui_window wins[WIN_MAX];
static uint32_t win_seq;
static struct ui_window *focus_win;
static struct ui_window *input_win;             /* the window that got the last input */

struct ui_timer_rec { ui_window *win; int id; uint32_t interval; uint64_t due; int repeat; };
static struct ui_timer_rec timers[TIMER_MAX];

/* per-window extras (indexed like wins[]) */
static struct wextra {
    char key[64];                   /* session key ("<app id>/<n>"), "" none */
    int restore_pending;            /* UI_EV_RESTORE_STATE before the first paint */
    int painted;
    int state_dirty;
    int last_mb;                    /* menu bar height the min size was sent for */
    uint64_t title_ms;              /* sweep3: when the markers were last logged for a new title; title_due: a newer waits */
    int title_due;
} wx[WIN_MAX];
#define WX(w) (&wx[(w) - wins])

/* pointer */
static struct ui_layer *ptr_layer;              /* the surface under the pointer */
static int ptr_x = -1000, ptr_y = -1000;        /* virtual screen */
static uint8_t ptr_btn;
static uint32_t ptr_enter_serial, last_serial;
static struct ui_window *cap_win;
static uint64_t last_click_t;
static int last_click_x, last_click_y, last_click_btn, click_count;
static int axis_acc[2], axis_disc[2], axis_have_disc[2];

/* keyboard */
static uint16_t kmods;
static uint32_t xkb_dep, xkb_lock;
static uint8_t held[8];                         /* modifier keys held: LCTRL..RMETA */
static uint16_t rep_code;
static uint64_t rep_next;
static int rep_rate = 30, rep_delay = 500;

/* session */
static char restore_keys[RESTORE_MAX][64];
static int nrestore, restore_next;
static uint64_t last_autosave;

/* the post queue and watched fds */
struct post { void (*fn)(void *); void *arg; struct post *next; };
static struct dv_mutex post_mu;
static struct post *post_head, *post_tail;
static int post_pipe[2] = { -1, -1 };
static struct { int fd, events; void (*cb)(int, int, void *); void *arg; } watches[WATCH_MAX];

static void key_event(const struct input_key *k);
static void surf_destroy(struct ui_layer *l);
static void cursor_update(void);
static void win_focus(struct ui_window *w);

/* ------------------------------------------------------------------ helpers (wm.c's) */
void ui_mk(const char *fmt, ...)
{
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
    int u = 1024 - t;
    return 1024 - (int)((int64_t)u * u / 1024 * u / 1024);
}

uint64_t wm_now(void) { return clock_ms(); }
int wm_anim_ms(int ms) { return ui_cur_theme.animations ? ms * ui_anim_scale : 0; }
int wm_screen_w(void) { return VIRT_BIG; }
int wm_work_h(void) { return VIRT_BIG; }
void ui_screen_size(int *w, int *h) { if (w) *w = gfx_lx(out_w); if (h) *h = gfx_lx(out_h); }
void wm_damage(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void wm_damage_all(void) { }
int  wm_animating(void) { return 0; }
void wm_present_enable(int on) { (void)on; }
int  wm_set_wallpaper_img(const struct image *img) { (void)img; return 0; }
int  wm_wallpaper_is_image(void) { return 1; }
void wm_wallpaper_gradient(void) { }
void taskbar_update(void) { }
void wm_init(void) { }
void wm_pointer(int *x, int *y) { *x = ptr_x; *y = ptr_y; }
void wm_set_capture_none(void) { cap_win = 0; }
void wm_taskbar_button_rect(struct ui_window *w, struct ui_rect *r) { (void)w; r->x = r->y = r->w = r->h = 0; }
struct ui_layer *wm_layer_at(int x, int y) { (void)x; (void)y; return 0; }
int ui_toast_animating(void) { return 0; }
void ui_toast_tick(void) { }

ui_color ui_title_c0(int active)
{
    return ui_tint(active ? UI_T_TITLE_ACT0 : UI_T_TITLE_IN0);       /* appearance: from the accent */
}

ui_color ui_title_c1(int active)
{
    return ui_tint(active ? UI_T_TITLE_ACT1 : UI_T_TITLE_IN1);
}

static void rect_add(struct ui_rect *list, int *n, struct ui_rect r)
{
    if (r.w <= 0 || r.h <= 0) return;
    for (int i = 0; i < *n; i++) {
        struct ui_rect u = list[i];
        ui_rect_union(&u, &r);
        if ((int64_t)u.w * u.h <= ((int64_t)list[i].w * list[i].h + (int64_t)r.w * r.h) * 5 / 4) { list[i] = u; return; }
    }
    if (*n == NDMG) {
        for (int i = 1; i < *n; i++) ui_rect_union(&list[0], &list[i]);
        *n = 1;
        ui_rect_union(&list[0], &r);
        return;
    }
    list[(*n)++] = r;
}

static int title_h(struct ui_window *w) { return (w->flags & UI_WIN_FULLSCREEN) ? 0 : UI_TITLE_H; }

/* ------------------------------------------------------------------ layers */
static void surf_damage(struct ui_layer *l, int x, int y, int w, int h)
{
    struct wsurf *s = SURF(l);
    struct ui_rect r = { x - s->ox, y - s->oy, w, h }, all = { 0, 0, s->w, s->h };
    if (!ui_rect_isect(&r, &r, &all)) return;
    rect_add(s->dmg, &s->ndmg, r);
}

void wm_layer_damage(struct ui_layer *l)
{
    if (!l || !l->used) return;
    struct wsurf *s = SURF(l);
    surf_damage(l, s->ox, s->oy, s->w, s->h);
}

void wm_layer_damage_rect(struct ui_layer *l, int x, int y, int w, int h)
{
    if (l && l->used) surf_damage(l, x, y, w, h);
}

static void popup_create(struct ui_layer *l);

struct ui_layer *wm_layer_new(int kind, int x, int y, int w, int h, int argb)
{
    struct ui_layer *l = 0;
    for (int i = 0; i < LAYER_MAX; i++) if (!layers[i].used) { l = &layers[i]; break; }
    if (!l || w <= 0 || h <= 0) return 0;
    memset(l, 0, sizeof *l);
    struct wsurf *s = SURF(l);
    memset(s, 0, sizeof *s);
    l->px = kzalloc((size_t)SP(w) * (size_t)SP(h) * 4);
    if (!l->px) return 0;
    l->used = 1;
    l->kind = kind;
    l->band = kind;
    l->x = x; l->y = y; l->w = w; l->h = h;
    l->pw = SP(w); l->ph = SP(h);
    l->argb = argb;
    l->opacity = 256;
    l->dr.x = x; l->dr.y = y; l->dr.w = w; l->dr.h = h;
    l->da = 256;
    s->w = w; s->h = h;
    if (kind == LK_MENU || kind == LK_TIP) popup_create(l);
    return l;
}

static void buf_free(struct wbuf *b)
{
    if (b->b) { dvwl_send(b->b, WL_BUFFER_DESTROY); dvwl_forget(b->b); }
    if (b->px) dv_munmap(b->px, b->size);
    memset(b, 0, sizeof *b);
}

void wm_layer_free(struct ui_layer *l)
{
    if (!l || !l->used) return;
    surf_destroy(l);
    if (ptr_layer == l) ptr_layer = 0;
    kmfree(l->px);
    memset(l, 0, sizeof *l);
}

int wm_layer_resize(struct ui_layer *l, int w, int h)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int rw = SP(w), rh = SP(h);
    if (rw > l->pw || rh > l->ph) {
        int nw = rw > l->pw ? (rw + 255) & ~255 : l->pw, nh = rh > l->ph ? (rh + 127) & ~127 : l->ph;
        uint32_t *p = kzalloc((size_t)nw * (size_t)nh * 4);
        if (!p) return -ENOMEM;
        kmfree(l->px);
        l->px = p;
        l->pw = nw; l->ph = nh;
    }
    l->w = w; l->h = h;
    l->dr.w = w; l->dr.h = h;
    struct wsurf *s = SURF(l);
    s->w = w - s->ox;
    s->h = h - s->oy;
    wm_layer_damage(l);
    return 0;
}

void wm_layer_move(struct ui_layer *l, int x, int y) { l->x = x; l->y = y; l->dr.x = x; l->dr.y = y; }
void wm_layer_show(struct ui_layer *l, int on) { if (l) l->visible = on; }
void wm_layer_raise(struct ui_layer *l) { (void)l; }
void wm_layer_gc(struct ui_layer *l, ui_gc *g) { gfx_gc_init(g, l->px, l->pw, SP(l->w), SP(l->h), l->argb); }

/* the surface's real size (its logical rect of the layer, mapped) */
static int surf_rw(const struct wsurf *s) { return SP(s->ox + s->w) - SP(s->ox); }
static int surf_rh(const struct wsurf *s) { return SP(s->oy + s->h) - SP(s->oy); }
/* a logical surface rect -> real pixels of the buffer */
static struct ui_rect surf_rr(const struct wsurf *s, struct ui_rect r)
{
    if (gfx_draw_pct == 100) return r;
    int x0 = SP(s->ox + r.x) - SP(s->ox), y0 = SP(s->oy + r.y) - SP(s->oy);
    struct ui_rect o = { x0, y0, SP(s->ox + r.x + r.w) - SP(s->ox) - x0, SP(s->oy + r.y + r.h) - SP(s->oy) - y0 };
    return o;
}

void wm_layer_animate(struct ui_layer *l, int kind, int dur, struct ui_rect from, struct ui_rect to,
                      int a_from, int a_to, void (*done)(struct ui_layer *))
{
    (void)kind; (void)dur; (void)from; (void)a_from;
    l->anim = 0;
    l->dr = to;
    l->da = a_to;
    wm_layer_damage(l);
    if (done) done(l);
}

/* ------------------------------------------------------------------ shm buffers */
static int buf_make(struct wsurf *s, struct wbuf *b)
{
    int rw = surf_rw(s), rh = surf_rh(s);
    size_t stride = (size_t)rw * 4, size = stride * (size_t)rh;
    int fd = dv_shm_create("dvui", size);
    if (fd < 0) return fd;
    void *p = dv_mmap(0, size, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, fd, 0);
    if (p == DV_MAP_FAILED) { dv_close(fd); return -ENOMEM; }
    struct dvwl_obj *pool = dvwl_send(g_shm, WL_SHM_CREATE_POOL, fd, (int32_t)size);
    dv_close(fd);
    if (!pool) { dv_munmap(p, size); return -EPIPE; }
    b->b = dvwl_send(pool, WL_SHM_POOL_CREATE_BUFFER, 0, rw, rh, (int32_t)stride,
                     (uint32_t)(s->argb ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888));
    dvwl_send(pool, WL_SHM_POOL_DESTROY);
    dvwl_forget(pool);
    b->px = p;
    b->size = size;
    b->w = rw; b->h = rh;
    b->busy = 0;
    b->all_stale = 1;
    b->nstale = 0;
    return b->b ? 0 : -EPIPE;
}

static void buf_released(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)o; (void)op; (void)a;
    ((struct wbuf *)data)->busy = 0;
}

/* coverage of pixel (i, j) of a w x h rounded rect, radius r (ui_gfx.c's rr_cov) */
static int rr_cov(const uint8_t *T, int r, int w, int h, int i, int j)
{
    int ci, cj;
    if (i < r) ci = i; else if (i >= w - r) ci = w - 1 - i; else ci = -1;
    if (j < r) cj = j; else if (j >= h - r) cj = h - 1 - j; else cj = -1;
    if (ci < 0 || cj < 0) return 255;
    return T[cj * r + ci];
}

static uint32_t premul(uint32_t c, int a)
{
    if (a >= 255) return c | 0xFF000000u;
    if (a <= 0) return 0;
    uint32_t rb = ((c & 0xFF00FF) * (uint32_t)a + 0x800080) >> 8 & 0xFF00FF;
    uint32_t g = ((c & 0x00FF00) * (uint32_t)a + 0x008000) >> 8 & 0x00FF00;
    return (uint32_t)a << 24 | rb | g;
}

/* the layer's pixels in r (surface coordinates) into the buffer */
static void buf_copy(struct ui_layer *l, struct wsurf *s, struct wbuf *b, struct ui_rect r)
{
    struct ui_rect all = { 0, 0, b->w, b->h };
    r = surf_rr(s, r);
    if (!ui_rect_isect(&r, &r, &all)) return;
    int rad = gfx_pw(l->radius);
    const uint8_t *T = rad > 0 ? gfx_corner(rad) : 0;
    for (int j = r.y; j < r.y + r.h; j++) {
        const uint32_t *src = l->px + (size_t)(SP(s->oy) + j) * (size_t)l->pw + SP(s->ox) + r.x;
        uint32_t *dst = b->px + (size_t)j * (size_t)b->w + r.x;
        if (!s->argb) { memcpy(dst, src, (size_t)r.w * 4); continue; }
        for (int i = 0; i < r.w; i++) {
            uint32_t c = src[i];
            int a = l->argb ? (int)(c >> 24) : 255;
            if (T) {
                int cov = rr_cov(T, rad, b->w, b->h, r.x + i, j);
                if (cov < 255) a = a * cov / 255;
            }
            dst[i] = premul(c & 0xFFFFFF, a);
        }
    }
}

static void frame_done(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)op; (void)a;
    struct wsurf *s = data;
    if (s->cb == o) { s->cb = 0; s->want_frame = 0; }
    dvwl_forget(o);
}

static int surf_can_commit(struct ui_layer *l)
{
    struct wsurf *s = SURF(l);
    if (!s->s || !s->configured || s->dormant) return 0;
    if (s->want_frame && !unpaced) return 0;
    return 1;
}

static int commits;

/* copy the damage out and commit; 1 if it did */
static int surf_commit(struct ui_layer *l)
{
    struct wsurf *s = SURF(l);
    if (!s->ndmg || !surf_can_commit(l) || s->w <= 0 || s->h <= 0) return 0;
    if (l->kind != LK_WINDOW && !l->visible) return 0;
    if (!s->mapped) s->argb = l->argb || l->radius > 0;
    struct wbuf *b = 0;
    for (int i = 0; i < NBUF; i++) {
        struct wbuf *c = &s->buf[i];
        if (c->b && !c->busy && (c->w != surf_rw(s) || c->h != surf_rh(s))) buf_free(c);
    }
    for (int i = 0; i < NBUF && !b; i++) if (s->buf[i].b && !s->buf[i].busy) b = &s->buf[i];
    for (int i = 0; i < NBUF && !b; i++) {
        if (s->buf[i].b) continue;
        if (buf_make(s, &s->buf[i])) return 0;
        b = &s->buf[i];
        dvwl_set_dispatch(b->b, buf_released, b);
    }
    if (!b) return 0;                     /* all three still with the compositor */
    if (b->all_stale) {
        struct ui_rect all = { 0, 0, s->w, s->h };
        buf_copy(l, s, b, all);
    } else {
        for (int i = 0; i < b->nstale; i++) buf_copy(l, s, b, b->stale[i]);
        for (int i = 0; i < s->ndmg; i++) buf_copy(l, s, b, s->dmg[i]);
    }
    b->all_stale = 0;
    b->nstale = 0;
    for (int i = 0; i < NBUF; i++) {
        struct wbuf *o = &s->buf[i];
        if (o == b || !o->b || o->all_stale) continue;
        for (int k = 0; k < s->ndmg; k++) rect_add(o->stale, &o->nstale, s->dmg[k]);
    }
    dvwl_send(s->s, WL_SURFACE_ATTACH, b->b, 0, 0);
    if (gfx_draw_pct != 100) {                /* the logical size, for a buffer at the display scale */
        if (g_vp && !s->vp) s->vp = dvwl_send(g_vp, WP_VIEWPORTER_GET_VIEWPORT, s->s);
        if (s->vp && (s->vp_w != s->w || s->vp_h != s->h)) {
            dvwl_send(s->vp, WP_VIEWPORT_SET_DESTINATION, s->w, s->h);
            s->vp_w = s->w; s->vp_h = s->h;
        } else if (!s->vp && gfx_draw_pct % 100 == 0 && s->bscale != gfx_draw_pct / 100) {
            dvwl_send(s->s, WL_SURFACE_SET_BUFFER_SCALE, gfx_draw_pct / 100);
            s->bscale = gfx_draw_pct / 100;
        }
    } else if (s->vp && s->vp_w) {            /* back at 100 % */
        dvwl_send(s->vp, WP_VIEWPORT_SET_DESTINATION, -1, -1);
        s->vp_w = s->vp_h = 0;
    } else if (s->bscale > 1) {
        dvwl_send(s->s, WL_SURFACE_SET_BUFFER_SCALE, 1);
        s->bscale = 1;
    }
    if (!s->mapped) dvwl_send(s->s, WL_SURFACE_DAMAGE_BUFFER, 0, 0, b->w, b->h);
    else for (int i = 0; i < s->ndmg; i++) {
        struct ui_rect d = surf_rr(s, s->dmg[i]);
        dvwl_send(s->s, WL_SURFACE_DAMAGE_BUFFER, d.x, d.y, d.w, d.h);
    }
    s->ndmg = 0;
    if (!unpaced) {
        s->cb = dvwl_send(s->s, WL_SURFACE_FRAME);
        dvwl_set_dispatch(s->cb, frame_done, s);
        s->want_frame = 1;
    }
    dvwl_send(s->s, WL_SURFACE_COMMIT);
    b->busy = 1;
    s->mapped = 1;
    commits++;
    return 1;
}

/* ------------------------------------------------------------------ surfaces */
static void surface_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o; (void)op; (void)a;          /* enter/leave outputs, preferred scale: ignored */
}

static struct ui_layer *layer_of_surface(struct dvwl_obj *s)
{
    if (!s) return 0;
    for (int i = 0; i < LAYER_MAX; i++) if (layers[i].used && surfs[i].s == s) return &layers[i];
    return 0;
}

static void xsurf_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a);

static int surf_new(struct ui_layer *l)
{
    struct wsurf *s = SURF(l);
    s->s = dvwl_send(g_comp, WL_COMPOSITOR_CREATE_SURFACE);
    if (!s->s) return -EPIPE;
    dvwl_set_dispatch(s->s, surface_ev, l);
    s->xs = dvwl_send(g_wmb, XDG_WM_BASE_GET_XDG_SURFACE, s->s);
    dvwl_set_dispatch(s->xs, xsurf_ev, l);
    return s->xs ? 0 : -EPIPE;
}

/* every popup hanging (directly or not) from l goes first: xdg-shell wants them destroyed top-down */
static void popups_under_destroy(struct ui_layer *l)
{
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *c = &layers[i];
        if (!c->used || c == l || SURF(c)->parent != l || !SURF(c)->pop) continue;
        popups_under_destroy(c);
        surf_destroy(c);
        SURF(c)->dormant = 1;
    }
}

static void surf_destroy(struct ui_layer *l)
{
    struct wsurf *s = SURF(l);
    popups_under_destroy(l);
    if (s->cb) { dvwl_forget(s->cb); s->cb = 0; }
    if (s->deco) { dvwl_send(s->deco, ZXDG_TOPLEVEL_DECORATION_V1_DESTROY); dvwl_forget(s->deco); }
    if (s->pop) { dvwl_send(s->pop, XDG_POPUP_DESTROY); dvwl_forget(s->pop); }
    if (s->top) { dvwl_send(s->top, XDG_TOPLEVEL_DESTROY); dvwl_forget(s->top); }
    if (s->xs) { dvwl_send(s->xs, XDG_SURFACE_DESTROY); dvwl_forget(s->xs); }
    if (s->vp) { dvwl_send(s->vp, WP_VIEWPORT_DESTROY); dvwl_forget(s->vp); s->vp = 0; s->vp_w = s->vp_h = 0; }
    s->bscale = 0;
    if (s->s) { dvwl_send(s->s, WL_SURFACE_DESTROY); dvwl_forget(s->s); }
    for (int i = 0; i < NBUF; i++) buf_free(&s->buf[i]);
    s->s = s->xs = s->top = s->pop = s->deco = 0;
    s->configured = s->mapped = s->want_frame = 0;
    s->ndmg = 0;
    s->parent = 0;
}

/* ------------------------------------------------------------------ popups (menus, tooltips) */
static struct ui_layer *top_menu_popup(struct ui_layer *except)
{
    struct ui_layer *best = 0;
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *c = &layers[i];
        if (!c->used || c == except || c->kind != LK_MENU || !SURF(c)->pop) continue;
        /* the deepest: the one nothing else hangs from */
        int has_child = 0;
        for (int k = 0; k < LAYER_MAX; k++)
            if (layers[k].used && &layers[k] != except && SURF(&layers[k])->parent == c && SURF(&layers[k])->pop) has_child = 1;
        if (!has_child) best = c;
    }
    return best;
}

static struct ui_window *parent_window(void)
{
    if (input_win && input_win->used && !input_win->closing && input_win->L) return input_win;
    if (focus_win && focus_win->used && !focus_win->closing && focus_win->L) return focus_win;
    for (int i = 0; i < WIN_MAX; i++) if (wins[i].used && !wins[i].closing && wins[i].L) return &wins[i];
    return 0;
}

static void popup_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct ui_layer *l = data;
    (void)o; (void)a;
    if (op == XDG_POPUP_EV_POPUP_DONE) {
        if (l->kind == LK_MENU) { ui_mk("ui: menu dismissed"); ui_menu_close_all(); }
        else { surf_destroy(l); SURF(l)->dormant = 1; }
    }
}

static void popup_create(struct ui_layer *l)
{
    struct wsurf *s = SURF(l);
    struct ui_layer *pl = 0;
    int px, py;
    if (l->kind == LK_TIP && top_menu_popup(l)) { s->dormant = 1; return; }   /* no tooltips over a menu */
    if (l->kind == LK_MENU) {
        /* a menu: tooltips go, a submenu hangs from the menu it opens from */
        for (int i = 0; i < LAYER_MAX; i++)
            if (layers[i].used && layers[i].kind == LK_TIP && surfs[i].pop) { surf_destroy(&layers[i]); surfs[i].dormant = 1; }
        pl = top_menu_popup(l);
    }
    if (pl) { px = pl->x; py = pl->y; }
    else {
        struct ui_window *w = parent_window();
        if (!w) { s->dormant = 1; return; }
        pl = w->L;
        px = w->x;
        py = w->y + title_h(w);
    }
    if (surf_new(l)) return;
    s->parent = pl;
    struct dvwl_obj *pos = dvwl_send(g_wmb, XDG_WM_BASE_CREATE_POSITIONER);
    int rx = l->x - px, ry = l->y - py;
    dvwl_send(pos, XDG_POSITIONER_SET_SIZE, l->w, l->h);
    dvwl_send(pos, XDG_POSITIONER_SET_ANCHOR_RECT, rx, ry, 1, 1);
    dvwl_send(pos, XDG_POSITIONER_SET_ANCHOR, (uint32_t)XDG_POSITIONER_ANCHOR_TOP_LEFT);
    dvwl_send(pos, XDG_POSITIONER_SET_GRAVITY, (uint32_t)XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    dvwl_send(pos, XDG_POSITIONER_SET_CONSTRAINT_ADJUSTMENT,
              (uint32_t)(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y |
                         XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y));
    s->pop = dvwl_send(s->xs, XDG_SURFACE_GET_POPUP, SURF(pl)->xs, pos);
    dvwl_set_dispatch(s->pop, popup_ev, l);
    dvwl_send(pos, XDG_POSITIONER_DESTROY);
    dvwl_forget(pos);
    if (l->kind == LK_MENU && g_seat) dvwl_send(s->pop, XDG_POPUP_GRAB, g_seat, last_serial);
    dvwl_send(s->s, WL_SURFACE_COMMIT);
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

int wm_content_top(struct ui_window *w) { return (w->flags & UI_WIN_FULLSCREEN) ? 0 : UI_TITLE_H + w->mb_h; }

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
    return w->on_event(ev);
}

static void title_esc(char *out, const char *t)
{
    int n = 0;
    for (; *t && n < 62; t++) out[n++] = *t == '"' ? '\'' : *t;
    out[n] = 0;
}

/* markers: surface coordinates (see the top of this file) */
void wm_log_geometry(struct ui_window *w)
{
    char t[64];
    if (w >= wins && w < wins + WIN_MAX) WX(w)->title_due = 0;      /* sweep3: the markers carry the title now */
    title_esc(t, w->title);
    ui_mk("ui: surface \"%s\" %s %d,%d,%d,%d", t, app_id, 0, 0, w->cw, w->mb_h + w->ch);
    ui_mk("ui: content \"%s\" surface %d,%d,%d,%d", t, 0, w->mb_h, w->cw, w->ch);
    ui_menubar_log(w, t);
    ui_widgets_log(w);
}

void wm_invalidate_frame(struct ui_window *w) { w->frame_dirty = 1; }

static void win_invalidate_all(struct ui_window *w)
{
    w->frame_dirty = 1;
    w->dirty.x = 0; w->dirty.y = 0; w->dirty.w = w->cw; w->dirty.h = w->ch;
    w->has_dirty = 1;
}

static void win_focus(struct ui_window *w)
{
    if (w && w->modal_count) {
        for (int i = WIN_MAX - 1; i >= 0; i--) {
            struct ui_window *d = &wins[i];
            if (d->used && !d->closing && (d->flags & UI_WIN_MODAL) && wm_win(d->owner) == w) { w = d; break; }
        }
    }
    if (w == focus_win) return;
    struct ui_window *old = focus_win;
    focus_win = w;
    if (old && old->used && !old->closing) {
        struct ui_event ev = { .type = UI_EV_BLUR };
        wm_send(old, &ev);
        if (old->focus) ui_widget_blur(old->focus);
    }
    if (w) {
        char t[64];
        title_esc(t, w->title);
        ui_mk("wm: focus \"%s\"", t);
        struct ui_event ev = { .type = UI_EV_FOCUS };
        wm_send(w, &ev);
        if (w->focus) ui_widget_invalidate(w->focus);
    }
}

static void toplevel_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a);
static void deco_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o; (void)op; (void)a;
}

static void send_min_size(struct ui_window *w)
{
    struct wsurf *s = SURF(w->L);
    if (!s->top) return;
    int mb = w->mb_h;
    if (w->flags & UI_WIN_RESIZABLE) {
        dvwl_send(s->top, XDG_TOPLEVEL_SET_MIN_SIZE, w->min_w, w->min_h + mb);
        dvwl_send(s->top, XDG_TOPLEVEL_SET_MAX_SIZE, 0, 0);
    } else {
        dvwl_send(s->top, XDG_TOPLEVEL_SET_MIN_SIZE, w->cw, w->ch + mb);
        dvwl_send(s->top, XDG_TOPLEVEL_SET_MAX_SIZE, w->cw, w->ch + mb);
    }
    WX(w)->last_mb = mb;
}

static int toplevel_create(struct ui_window *w)
{
    struct ui_layer *L = w->L;
    struct wsurf *s = SURF(L);
    if (surf_new(L)) return -EPIPE;
    s->top = dvwl_send(s->xs, XDG_SURFACE_GET_TOPLEVEL);
    dvwl_set_dispatch(s->top, toplevel_ev, w);
    dvwl_send(s->top, XDG_TOPLEVEL_SET_TITLE, w->title);
    dvwl_send(s->top, XDG_TOPLEVEL_SET_APP_ID, app_id);
    struct ui_window *o = wm_win(w->owner);
    if (o && o->L && SURF(o->L)->top) dvwl_send(s->top, XDG_TOPLEVEL_SET_PARENT, SURF(o->L)->top);
    send_min_size(w);
    if (w->flags & UI_WIN_FULLSCREEN) dvwl_send(s->top, XDG_TOPLEVEL_SET_FULLSCREEN, (struct dvwl_obj *)0);
    if (g_deco && !(w->flags & UI_WIN_FULLSCREEN)) {
        s->deco = dvwl_send(g_deco, ZXDG_DECORATION_MANAGER_V1_GET_TOPLEVEL_DECORATION, s->top);
        dvwl_set_dispatch(s->deco, deco_ev, w);
        dvwl_send(s->deco, ZXDG_TOPLEVEL_DECORATION_V1_SET_MODE, (uint32_t)ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    /* a session key: the n-th window takes the n-th key of DV_RESTORE (dialogs take none: an error box
     * shown while restoring must not take a window's key) */
    struct wextra *e = WX(w);
    if (g_sess && restore_next < nrestore && !(w->flags & UI_WIN_DIALOG)) {
        strlcpy(e->key, restore_keys[restore_next++], sizeof e->key);
        dvwl_send(g_sess, DV_SESSION_V1_TOPLEVEL_KEY, s->top, e->key);
        e->restore_pending = 1;
    }
    dvwl_send(s->s, WL_SURFACE_COMMIT);
    return 0;
}

ui_window *ui_window_open(const struct ui_window_desc *d)
{
    struct ui_window *w = 0;
    for (int slot = 0; slot < WIN_MAX; slot++) if (!wins[slot].used) { w = &wins[slot]; break; }
    if (!w || !d || !C) return 0;
    uint16_t gen = (uint16_t)(w->gen + 1);
    if (!gen) gen = 1;
    memset(w, 0, sizeof *w);
    memset(WX(w), 0, sizeof *WX(w));
    w->gen = gen;
    w->used = 1;
    strlcpy(w->title, d->title ? d->title : "", sizeof w->title);
    w->flags = d->flags;
    w->icon = d->icon;
    w->owner = d->owner;
    w->on_event = d->on_event;
    w->user = d->user;
    w->mb_open = -1;
    w->mb_hover = -1;
    w->cw = d->w > 0 ? d->w : 400;
    w->ch = d->h > 0 ? d->h : 300;
    w->min_w = d->min_w > 0 ? d->min_w : 160;
    w->min_h = d->min_h > 0 ? d->min_h : 60;
    if (w->min_w < 160) w->min_w = 160;
    if (w->flags & UI_WIN_FULLSCREEN) { w->cw = out_w; w->ch = out_h; }
    w->x = 0;
    w->y = -title_h(w);
    w->seq = ++win_seq;
    w->app_tag = ui_launching_app;
    struct ui_layer *L = wm_layer_new(LK_WINDOW, w->x, w->y, w->cw, wm_content_top(w) + w->ch,
                                      (w->flags & UI_WIN_TRANSLUCENT) != 0);
    if (!L) { w->used = 0; return 0; }
    L->owner = w;
    L->visible = 1;
    w->L = L;
    struct wsurf *s = SURF(L);
    s->ox = 0;
    s->oy = title_h(w);
    s->w = w->cw;
    s->h = L->h - s->oy;
    if (d->owner && (d->flags & UI_WIN_MODAL)) { struct ui_window *o = wm_win(d->owner); if (o) o->modal_count++; }
    if (toplevel_create(w)) { wm_layer_free(L); w->L = 0; w->used = 0; return 0; }
    win_invalidate_all(w);
    ever_opened = 1;
    char t[64];
    title_esc(t, w->title);
    ui_mk("ui: open \"%s\" %s %dx%d", t, app_id, w->cw, w->ch);
    wm_log_geometry(w);
    win_focus(w);
    return wm_handle(w);
}

static void timers_drop(ui_window *h)
{
    for (int i = 0; i < TIMER_MAX; i++) if (timers[i].win == h) timers[i].win = 0;
}

static void focus_next(struct ui_window *except)
{
    struct ui_window *best = 0;
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (w != except && w->used && !w->closing && (!best || w->seq > best->seq)) best = w;
    }
    win_focus(best);
}

void ui_window_close(ui_window *h)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    char t[64];
    title_esc(t, w->title);
    ui_mk("wm: close \"%s\"", t);
    w->closing = 1;
    if (cap_win == w) cap_win = 0;
    if (input_win == w) input_win = 0;
    struct ui_window *o = wm_win(w->owner);
    if (o && (w->flags & UI_WIN_MODAL) && o->modal_count > 0) o->modal_count--;
    ui_menu_drop();
    if (w->L) {
        if (ptr_layer == w->L) ptr_layer = 0;
        wm_layer_free(w->L);
        w->L = 0;
    }
    if (focus_win == w) {
        focus_win = 0;
        if (o) win_focus(o);
        else focus_next(w);
    }
}

static void win_reap(void)
{
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || !w->closing || w->destroyed) continue;
        w->destroyed = 1;
        struct ui_event ev = { .type = UI_EV_DESTROY };
        if (w->on_event) { ev.win = wm_handle(w); w->on_event(&ev); }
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
    if (!strcmp(w->title, title ? title : "")) return;
    strlcpy(w->title, title ? title : "", sizeof w->title);
    if (w->L && SURF(w->L)->top) dvwl_send(SURF(w->L)->top, XDG_TOPLEVEL_SET_TITLE, w->title);
    /* sweep3: a title that changes every second (a spinner in a Terminal's title: 34,000 times in a night on the test PC)
     * logged the markers each time; a new one within 5 s of the last logged waits: the newest goes 5 s after the last logged (wm_tick) */
    struct wextra *x = WX(w);
    uint64_t now = clock_ms();
    if (x->title_ms && now - x->title_ms < 5000) { x->title_due = 1; return; }
    x->title_ms = now;
    wm_log_geometry(w);
}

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

static void win_geometry(struct ui_window *w, int cw, int ch, int log)
{
    if (cw < w->min_w) cw = w->min_w;
    if (ch < w->min_h) ch = w->min_h;
    if (cw == w->cw && ch == w->ch) return;
    if (wm_layer_resize(w->L, cw, wm_content_top(w) + ch)) return;
    int ow = w->cw, oh = w->ch;
    w->cw = cw; w->ch = ch;
    ui_widgets_relayout(w, ow, oh);
    win_invalidate_all(w);
    struct ui_event ev = { .type = UI_EV_RESIZE };
    ev.resize.w = cw; ev.resize.h = ch;
    wm_send(w, &ev);
    if (!(w->flags & UI_WIN_RESIZABLE)) send_min_size(w);
    if (log) wm_log_geometry(w);
}

void ui_window_resize(ui_window *h, int cw, int ch)
{
    struct ui_window *w = wm_win(h);
    if (w && !w->maximized && !(w->flags & UI_WIN_FULLSCREEN)) win_geometry(w, cw, ch, 1);
}

void ui_window_move(ui_window *h, int x, int y)
{
    (void)h; (void)x; (void)y;              /* the compositor places windows */
}

void ui_window_focus(ui_window *h)
{
    struct ui_window *w = wm_win(h);
    if (w) win_focus(w);                    /* raising is the compositor's (no activation protocol yet) */
}

void ui_window_maximize(ui_window *h, int on)
{
    struct ui_window *w = wm_win(h);
    if (!w || (w->flags & (UI_WIN_DIALOG | UI_WIN_FULLSCREEN)) || !(w->flags & UI_WIN_RESIZABLE)) return;
    if (!w->L || !SURF(w->L)->top) return;
    dvwl_send(SURF(w->L)->top, on ? XDG_TOPLEVEL_SET_MAXIMIZED : XDG_TOPLEVEL_UNSET_MAXIMIZED);
    ui_mk("wm: %s \"%s\"", on ? "maximize" : "unmaximize", w->title);
}

void wm_minimize(struct ui_window *w)
{
    if (!w || !w->L || !SURF(w->L)->top || (w->flags & (UI_WIN_DIALOG | UI_WIN_FULLSCREEN))) return;
    dvwl_send(SURF(w->L)->top, XDG_TOPLEVEL_SET_MINIMIZED);
    ui_mk("wm: minimize \"%s\"", w->title);
}

void wm_restore(struct ui_window *w) { (void)w; }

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
    cursor_update();
}

/* the compositor's configure: size, maximised, activated */
static void toplevel_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct ui_window *w = data;
    (void)o;
    if (!w->used || w->closing || !w->L) return;
    struct wsurf *s = SURF(w->L);
    if (op == XDG_TOPLEVEL_EV_CONFIGURE) {
        s->cfg_w = a[0].i;
        s->cfg_h = a[1].i;
        s->cfg_max = s->cfg_full = s->cfg_act = 0;
        const uint32_t *st = a[2].a.data;
        for (uint32_t i = 0; i < a[2].a.size / 4; i++) {
            uint32_t v;
            memcpy(&v, st + i, 4);
            if (v == XDG_TOPLEVEL_STATE_MAXIMIZED) s->cfg_max = 1;
            if (v == XDG_TOPLEVEL_STATE_FULLSCREEN) s->cfg_full = 1;
            if (v == XDG_TOPLEVEL_STATE_ACTIVATED) s->cfg_act = 1;
        }
    } else if (op == XDG_TOPLEVEL_EV_CLOSE) {
        char t[64];
        title_esc(t, w->title);
        ui_mk("wm: closebox \"%s\"", t);
        wm_request_close(w);
    }
}

static void xsurf_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct ui_layer *l = data;
    if (op != XDG_SURFACE_EV_CONFIGURE) return;
    dvwl_send(o, XDG_SURFACE_ACK_CONFIGURE, a[0].u);
    if (!l->used) return;
    struct wsurf *s = SURF(l);
    int first = !s->configured;
    s->configured = 1;
    if (l->kind == LK_WINDOW && l->owner) {
        struct ui_window *w = l->owner;
        int was_max = w->maximized;
        w->maximized = s->cfg_max;
        if (s->cfg_w > 0 && s->cfg_h > 0) win_geometry(w, s->cfg_w, s->cfg_h - w->mb_h, 1);
        if (s->cfg_act && focus_win != w) win_focus(w);
        if (was_max != w->maximized) w->frame_dirty = 1;
    }
    if (first) wm_layer_damage(l);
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

/* ------------------------------------------------------------------ session state */
/* /var/lib/devios/session/<key>.state; DV_STATE_DIR moves it (tests on the PC) */
static void state_path(const char *key, char *out, size_t cap, int tmp)
{
    const char *d = dv_getenv("DV_STATE_DIR");
    ksnprintf(out, cap, "%s/%s.state%s", d && *d ? d : "/var/lib/devios/session", key, tmp ? ".tmp" : "");
}

static void state_save(struct ui_window *w)
{
    struct wextra *e = WX(w);
    /* not before the window got its saved state back: that would overwrite what it is about to read */
    if (!e->key[0] || !w->on_event || e->restore_pending) return;
    char p[160], q[160], dir[160];
    state_path(e->key, p, sizeof p, 1);
    state_path(e->key, q, sizeof q, 0);
    ui_path_parent(dir, sizeof dir, p);
    vfs_mkdir_p(dir, 0755);
    e->state_dirty = 0;
    int fd = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd < 0) { ui_mk("ui: state %s not saved: %s", e->key, kstrerror(fd)); return; }
    struct ui_event ev = { .type = UI_EV_SAVE_STATE };
    ev.state.fd = fd;
    ev.state.key = e->key;
    int handled = wm_send(w, &ev);
    dv_close(fd);
    if (!handled) { dv_unlink(p); return; }        /* a window with no state of its own (a dialog) */
    int r = dv_rename(p, q);
    ui_mk("ui: state saved %s%s", e->key, r ? " (rename failed)" : "");
}

static void state_restore(struct ui_window *w)
{
    struct wextra *e = WX(w);
    e->restore_pending = 0;
    char p[160];
    state_path(e->key, p, sizeof p, 0);
    int fd = dv_open(p, DV_O_CLOEXEC, 0);
    if (fd < 0) { ui_mk("ui: state %s: none (%d)", e->key, fd); return; }
    struct ui_event ev = { .type = UI_EV_RESTORE_STATE };
    ev.state.fd = fd;
    ev.state.key = e->key;
    wm_send(w, &ev);
    dv_close(fd);
    ui_mk("ui: state restored %s", e->key);
}

int ui_restore_pending(void)
{
    return g_sess ? nrestore - restore_next : 0;
}

long ui_restore_peek(void *buf, size_t cap)
{
    if (!ui_restore_pending()) return -ENOENT;
    char p[160];
    state_path(restore_keys[restore_next], p, sizeof p, 0);
    int fd = dv_open(p, DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    size_t n = 0;
    while (n < cap) {
        long r = dv_read(fd, (char *)buf + n, cap - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    dv_close(fd);
    return (long)n;
}

void ui_restore_skip(void)
{
    if (!ui_restore_pending()) return;
    ui_mk("ui: state %s: not restored (skipped)", restore_keys[restore_next]);
    restore_next++;
}

void ui_state_changed(ui_window *h)
{
    struct ui_window *w = wm_win(h);
    if (w) WX(w)->state_dirty = 1;
}

static void state_autosave(void)
{
    uint64_t now = clock_ms();
    if (now - last_autosave < 1000) return;
    for (int i = 0; i < WIN_MAX; i++)
        if (wins[i].used && !wins[i].closing && wx[i].state_dirty) { last_autosave = now; state_save(&wins[i]); }
}

/* ------------------------------------------------------------------ painting */
static void paint_window(struct ui_window *w)
{
    struct ui_layer *L = w->L;
    ui_gc g;
    if (!L) return;
    struct wextra *e = WX(w);
    if (e->restore_pending) state_restore(w);
    int top = wm_content_top(w);
    if (w->mb_h != e->last_mb) send_min_size(w);
    if (w->frame_dirty && w->mb_h) {
        wm_layer_gc(L, &g);
        gfx_gc_clip_l(&g, 0, top - w->mb_h, w->cw, w->mb_h);
        ui_push(&g, 0, top - w->mb_h, w->cw, w->mb_h);
        ui_menubar_paint(w, &g);
        ui_pop(&g);
        wm_layer_damage_rect(L, 0, top - w->mb_h, w->cw, w->mb_h);
    }
    w->frame_dirty = 0;
    if (w->has_dirty) {
        struct ui_rect d = w->dirty;
        w->has_dirty = 0;
        wm_layer_gc(L, &g);
        ui_push(&g, 0, top, w->cw, w->ch);
        gfx_gc_clip_l(&g, d.x, d.y, d.w, d.h);
        if (w->flags & UI_WIN_TRANSLUCENT) {
            for (int y = g.clip.y; y < g.clip.y + g.clip.h; y++)
                for (int x = g.clip.x; x < g.clip.x + g.clip.w; x++) g.px[y * g.stride + x] = 0;
        } else ui_fill(&g, d.x, d.y, d.w, d.h, ui_color_of(UI_C_WINDOW));
        struct ui_event ev = { .type = UI_EV_PAINT };
        ev.paint.gc = &g;
        ev.paint.x = d.x; ev.paint.y = d.y; ev.paint.w = d.w; ev.paint.h = d.h;
        wm_send(w, &ev);
        ui_widgets_paint(w, &g, &d);
        ui_pop(&g);
        wm_layer_damage_rect(L, d.x, top + d.y, d.w, d.h);
    }
    e->painted = 1;
}

static int win_needs_paint(struct ui_window *w)
{
    return w->used && !w->closing && w->L && (w->frame_dirty || w->has_dirty);
}

/* paint what is dirty and commit what can be; 1 if anything was committed */
int wm_compose(void)
{
    uint64_t t0 = clock_us();
    int drew = 0;
    for (int i = 0; i < WIN_MAX; i++) {
        struct ui_window *w = &wins[i];
        if (win_needs_paint(w) && surf_can_commit(w->L)) paint_window(w);
    }
    for (int i = 0; i < LAYER_MAX; i++)
        if (layers[i].used && surfs[i].ndmg) drew |= surf_commit(&layers[i]);
    if (drew) wm_compose_us_last = (int)(clock_us() - t0);
    return drew;
}

static int work_ready(void)
{
    for (int i = 0; i < WIN_MAX; i++)
        if (win_needs_paint(&wins[i]) && surf_can_commit(wins[i].L)) return 1;
    for (int i = 0; i < LAYER_MAX; i++)
        if (layers[i].used && surfs[i].ndmg && surf_can_commit(&layers[i]) &&
            (layers[i].kind == LK_WINDOW || layers[i].visible)) return 1;
    return 0;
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
    if (!theme_remote && g_shell) {
        /* appearance: ONE request with every field ("theme=..\naccent=#..\nanimations=..[\nwallpaper=..]"); one a
         * field made the compositor set (and the kernel save and every window paint) the old accent first */
        char b[64 + sizeof ui_cur_theme.wallpaper];
        static char wp_sent[sizeof ui_cur_theme.wallpaper];
        static int wp_once;
        ksnprintf(b, sizeof b, "theme=%s\naccent=#%06X\nanimations=%d", ui_cur_theme.dark ? "dusk" : "lilac",
                  ui_cur_theme.accent & 0xFFFFFF, ui_cur_theme.animations ? 1 : 0);
        if (!wp_once || strcmp(wp_sent, ui_cur_theme.wallpaper)) {     /* the wallpaper when it changed */
            wp_once = 1;
            strlcpy(wp_sent, ui_cur_theme.wallpaper, sizeof wp_sent);
            strlcat(b, "\nwallpaper=", sizeof b);
            strlcat(b, ui_cur_theme.wallpaper, sizeof b);
        }
        dvwl_send(g_shell, DV_SHELL_V1_SET_THEME, b);
    }
}

/* ------------------------------------------------------------------ the pointer's look */
#define SPR 24
static uint32_t spr[5][SPR * SPR];          /* premultiplied ARGB */
static int spr_hx[5], spr_hy[5];
static struct dvwl_obj *cur_surf;
static struct wbuf cur_buf[5];
static int cur_shape = -1;

static int spr_inside(const int *p, int n, int x, int y)
{
    int in = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        int xi = p[2 * i], yi = p[2 * i + 1], xj = p[2 * j], yj = p[2 * j + 1];
        if ((yi > y) != (yj > y) && x < (int)((int64_t)(xj - xi) * (y - yi) / (yj - yi)) + xi) in = !in;
    }
    return in;
}

static void spr_poly(uint8_t *m, const int *pts, int n, int ox, int oy)
{
    int p[32];
    for (int i = 0; i < 2 * n; i++) p[i] = pts[i] * 8 + (i & 1 ? oy : ox) * 16;
    for (int y = 0; y < SPR; y++)
        for (int x = 0; x < SPR; x++) {
            int c = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) c += spr_inside(p, n, x * 16 + sx * 4 + 2, y * 16 + sy * 4 + 2);
            int v = m[y * SPR + x] + c * 255 / 16;
            m[y * SPR + x] = (uint8_t)(v > 255 ? 255 : v);
        }
}

static void spr_rect(uint8_t *m, int x, int y, int w, int h)
{
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) if (i >= 0 && j >= 0 && i < SPR && j < SPR) m[j * SPR + i] = 255;
}

static void spr_finish(int k, const uint8_t *m, int hx, int hy)
{
    for (int y = 0; y < SPR; y++)
        for (int x = 0; x < SPR; x++) {
            int o = 0;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= SPR || yy >= SPR) continue;
                    int v = m[yy * SPR + xx];
                    if (dx && dy) v = v * 3 / 4;
                    if (v > o) o = v;
                }
            int in = m[y * SPR + x];
            int a = o > in ? o : in;
            if (!a) { spr[k][y * SPR + x] = 0; continue; }
            uint32_t c = gfx_mix(0x1A0E2A, 0xFFFFFF, in * 256 / a);
            spr[k][y * SPR + x] = premul(c, a);
        }
    spr_hx[k] = hx; spr_hy[k] = hy;
}

static void cursor_init(void)
{
    static const int arrow[] = { 0, 0, 0, 32, 8, 25, 14, 38, 19, 36, 13, 23, 23, 23 };
    uint8_t m[SPR * SPR];
    memset(m, 0, sizeof m);
    spr_poly(m, arrow, 7, 1, 1);
    spr_finish(0, m, 1, 1);
    memset(m, 0, sizeof m);
    spr_rect(m, 10, 3, 2, 16); spr_rect(m, 7, 2, 3, 1); spr_rect(m, 12, 2, 3, 1);
    spr_rect(m, 7, 19, 3, 1); spr_rect(m, 12, 19, 3, 1);
    spr_finish(1, m, 11, 11);
    memset(m, 0, sizeof m);
    spr_rect(m, 11, 2, 2, 20); spr_rect(m, 2, 11, 20, 2);
    spr_finish(2, m, 12, 12);
    memset(m, 0, sizeof m);
    static const int al[] = { 4, 24, 14, 14, 14, 34 }, ar[] = { 44, 24, 34, 14, 34, 34 };
    spr_rect(m, 6, 11, 12, 2);
    spr_poly(m, al, 3, 0, 0); spr_poly(m, ar, 3, 0, 0);
    spr_finish(3, m, 12, 12);
    memset(m, 0, sizeof m);
    static const int au[] = { 24, 4, 14, 14, 34, 14 }, ad[] = { 24, 44, 14, 34, 34, 34 };
    spr_rect(m, 11, 6, 2, 12);
    spr_poly(m, au, 3, 0, 0); spr_poly(m, ad, 3, 0, 0);
    spr_finish(4, m, 12, 12);
}

static int shape_slot(int c)
{
    switch (c) {
    case UI_CURSOR_IBEAM: return 1;
    case UI_CURSOR_CROSS: return 2;
    case UI_CURSOR_RESIZE_H: return 3;
    case UI_CURSOR_RESIZE_V: return 4;
    default: return 0;
    }
}

static int want_shape(void)
{
    struct ui_window *w = cap_win;
    if (!w && ptr_layer && ptr_layer->kind == LK_WINDOW) w = ptr_layer->owner;
    if (!w || !w->used || w->closing) return 0;
    struct ui_rect c;
    wm_content_rect(w, &c);
    if (ui_rect_hit(&c, ptr_x, ptr_y) || cap_win) {
        ui_widget *wd = ui_widget_at(w, ptr_x - c.x, ptr_y - c.y);
        if (wd && wd->type == WT_TEXTFIELD && wd->enabled) return 1;
        return shape_slot(w->cursor);
    }
    return 0;
}

static void cursor_set(int shape, int force)
{
    if (!g_ptr || !ptr_enter_serial || (!force && shape == cur_shape)) return;
    if (!cur_surf) cur_surf = dvwl_send(g_comp, WL_COMPOSITOR_CREATE_SURFACE);
    struct wbuf *b = &cur_buf[shape];
    if (!b->b) {
        struct wsurf tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.w = SPR; tmp.h = SPR; tmp.argb = 1;
        if (buf_make(&tmp, b)) return;
        memcpy(b->px, spr[shape], sizeof spr[shape]);
    }
    dvwl_send(cur_surf, WL_SURFACE_ATTACH, b->b, 0, 0);
    dvwl_send(cur_surf, WL_SURFACE_DAMAGE_BUFFER, 0, 0, SPR, SPR);
    dvwl_send(cur_surf, WL_SURFACE_COMMIT);
    dvwl_send(g_ptr, WL_POINTER_SET_CURSOR, ptr_enter_serial, cur_surf, spr_hx[shape], spr_hy[shape]);
    cur_shape = shape;
}

static void cursor_update(void) { cursor_set(want_shape(), 0); }
void wm_cursor_update(void) { cursor_update(); }

/* ------------------------------------------------------------------ pointer input (wm.c's mouse_event) */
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

static void leave_window(struct ui_window *w)
{
    if (!w || !w->used || !w->ptr_in || cap_win == w) return;
    w->ptr_in = 0;
    if (w->hover) { w->hover->hover = 0; w->hover->hot = -1; ui_widget_invalidate(w->hover); w->hover = 0; }
    struct ui_event ev = { .type = UI_EV_MOUSE_LEAVE };
    wm_send(w, &ev);
}

/* the window whose surface is under the pointer (0 over a popup or nothing) */
static struct ui_window *ptr_window(void)
{
    if (!ptr_layer || ptr_layer->kind != LK_WINDOW) return 0;
    struct ui_window *w = ptr_layer->owner;
    return w && w->used && !w->closing ? w : 0;
}

static void mouse_input(int dx_wheel, int dy_wheel, uint8_t changed, int moved)
{
    struct input_event ie;
    memset(&ie, 0, sizeof ie);
    ie.type = INPUT_MOUSE;
    ie.source = INPUT_SRC_USB;
    ie.mouse.x = ptr_x; ie.mouse.y = ptr_y;
    ie.mouse.buttons = ptr_btn;
    ie.mouse.changed = changed;
    ie.mouse.wheel = (int8_t)dy_wheel;
    ie.mouse.hwheel = (int8_t)dx_wheel;
    uint16_t mods = kmods;
    uint8_t pressed = changed & ptr_btn, released = changed & ~ptr_btn;
    int x = ptr_x, y = ptr_y;
    struct ui_window *pw = ptr_window();
    /* with a menu open, a foreign window's coordinates mean "outside the menus" */
    if (moved) {
        if (cap_win && cap_win->used && !cap_win->closing) send_mouse(cap_win, UI_EV_MOUSE_MOVE, x, y, 0, mods, 0);
        else if (!ui_menu_open_any() || !ui_menu_route_mouse(&ie, x, y)) {
            if (pw) {
                struct ui_rect c;
                wm_content_rect(pw, &c);
                if (ui_rect_hit(&c, x, y) && !pw->modal_count) { pw->ptr_in = 1; send_mouse(pw, UI_EV_MOUSE_MOVE, x, y, 0, mods, 0); }
                else leave_window(pw);
            }
        }
    }
    if (dy_wheel || dx_wheel) {
        if (ui_menu_open_any() && ui_menu_route_mouse(&ie, x, y)) { }
        else if (pw && !pw->modal_count) {
            struct ui_rect c;
            wm_content_rect(pw, &c);
            struct ui_event ev = { .type = UI_EV_WHEEL };
            ev.wheel.x = x - c.x; ev.wheel.y = y - c.y; ev.wheel.dy = dy_wheel; ev.wheel.dx = dx_wheel; ev.wheel.mods = mods;
            ui_widget *wd = ui_widget_at(pw, ev.wheel.x, ev.wheel.y);
            if (!wd || !ui_widget_mouse(wd, &ev)) wm_send(pw, &ev);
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
            ui_mk("ui: click %d,%d%s", x, y - (pw ? pw->y + title_h(pw) : 0), bit == 1 ? "" : bit == 2 ? " right" : " middle");
            if (ui_menu_open_any() && ui_menu_route_mouse(&ie, x, y)) continue;
            struct ui_window *w = pw;
            if (!w) continue;
            input_win = w;
            if (w->modal_count) { win_focus(w); continue; }
            win_focus(w);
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
            if (ui_menu_open_any() && ui_menu_route_mouse(&ie, x, y)) {
                /* the press opened a menu: the window that took it lets go, so the menu gets the motion
                 * (wm.c keeps cap_win here, and its menus see no hover until the next click) */
                if (cap_win && !(ptr_btn & 7)) { cap_win->capture = 0; cap_win = 0; }
                continue;
            }
            if (cap_win) {
                struct ui_window *w = cap_win;
                if (!(ptr_btn & 7)) cap_win = 0;
                if (w->used && !w->closing) send_mouse(w, UI_EV_MOUSE_UP, x, y, bit, mods, click_count);
            }
        }
    }
    cursor_update();
}

/* surface coordinates (24.8 fixed) to the virtual screen */
static void ptr_to_virtual(int32_t fx, int32_t fy)
{
    int sx = fx / 256, sy = fy / 256;
    if (!ptr_layer) { ptr_x = -VIRT_BIG; ptr_y = -VIRT_BIG; return; }
    struct wsurf *s = SURF(ptr_layer);
    if (ptr_layer->kind == LK_WINDOW) {
        struct ui_window *w = ptr_layer->owner;
        /* with a menu open, another window's surface is "far away" for the menus */
        if (ui_menu_open_any() && input_win && w != input_win) { ptr_x = -VIRT_BIG; ptr_y = -VIRT_BIG; return; }
        ptr_x = ptr_layer->x + s->ox + sx;
        ptr_y = ptr_layer->y + s->oy + sy;
    } else {
        ptr_x = ptr_layer->x + sx;
        ptr_y = ptr_layer->y + sy;
    }
}

static void pointer_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    switch (op) {
    case WL_POINTER_EV_ENTER: {
        ptr_enter_serial = a[0].u;
        ptr_layer = layer_of_surface(a[1].o);
        ptr_to_virtual(a[2].f, a[3].f);
        if (ptr_layer && ptr_layer->kind == LK_WINDOW) input_win = ptr_layer->owner;
        cursor_set(want_shape(), 1);
        mouse_input(0, 0, 0, 1);
        break;
    }
    case WL_POINTER_EV_LEAVE: {
        struct ui_window *w = ptr_window();
        ptr_layer = 0;
        if (w) leave_window(w);
        ptr_x = ptr_y = -VIRT_BIG;
        break;
    }
    case WL_POINTER_EV_MOTION:
        ptr_to_virtual(a[1].f, a[2].f);
        mouse_input(0, 0, 0, 1);
        break;
    case WL_POINTER_EV_BUTTON: {
        uint8_t bit = a[2].u == 0x110 ? INPUT_BTN_LEFT : a[2].u == 0x111 ? INPUT_BTN_RIGHT : a[2].u == 0x112 ? INPUT_BTN_MIDDLE : 0;
        if (!bit) break;
        if (a[3].u == WL_POINTER_BUTTON_STATE_PRESSED) { ptr_btn |= bit; last_serial = a[0].u; }
        else ptr_btn &= (uint8_t)~bit;
        mouse_input(0, 0, bit, 0);
        break;
    }
    case WL_POINTER_EV_AXIS: {
        int ax = a[1].u == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
        axis_acc[ax] += a[2].f;
        if (seat_ver < 5) {                       /* no frame event: one detent per 10 units */
            int det = axis_acc[ax] / (10 * 256);
            if (det) { axis_acc[ax] -= det * 10 * 256; mouse_input(ax ? det : 0, ax ? 0 : -det, 0, 0); }
        }
        break;
    }
    case WL_POINTER_EV_AXIS_DISCRETE: {
        int ax = a[0].u == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
        axis_disc[ax] += a[1].i;
        axis_have_disc[ax] = 1;
        break;
    }
    case WL_POINTER_EV_FRAME:
        for (int ax = 0; ax < 2; ax++) {
            int det = 0;
            if (axis_have_disc[ax]) { det = axis_disc[ax]; axis_acc[ax] = 0; }
            else { det = axis_acc[ax] / (15 * 256); axis_acc[ax] -= det * 15 * 256; }
            axis_disc[ax] = 0;
            axis_have_disc[ax] = 0;
            /* Wayland: positive = down/right; the toolkit: +1 = up */
            if (det) mouse_input(ax ? det : 0, ax ? 0 : -det, 0, 0);
        }
        break;
    case WL_POINTER_EV_AXIS_STOP:
        axis_acc[a[1].u == WL_POINTER_AXIS_HORIZONTAL_SCROLL] = 0;
        break;
    }
}

/* ------------------------------------------------------------------ keyboard input */
/* evdev (linux/input-event-codes.h) to HID usage (input.h) */
static const uint8_t ev2hid[128] = {
    0, 0x29, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x2E, 0x2A, 0x2B,
    0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30, 0x28, 0xE0, 0x04, 0x16,
    0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34, 0x35, 0xE1, 0x31, 0x1D, 0x1B, 0x06, 0x19,
    0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xE5, 0x55, 0xE2, 0x2C, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E,
    0x3F, 0x40, 0x41, 0x42, 0x43, 0x53, 0x47, 0x5F, 0x60, 0x61, 0x56, 0x5C, 0x5D, 0x5E, 0x57, 0x59,
    0x5A, 0x5B, 0x62, 0x63, 0, 0, 0x64, 0x44, 0x45, 0, 0, 0, 0, 0, 0, 0,
    0x58, 0xE4, 0x54, 0x46, 0xE6, 0, 0x4A, 0x52, 0x4B, 0x50, 0x4F, 0x4D, 0x51, 0x4E, 0x49, 0x4C,
    0, 0x7F, 0x81, 0x80, 0x66, 0x67, 0, 0x48, 0, 0, 0, 0, 0, 0xE3, 0xE7, 0x65,
};

static uint16_t evdev_to_hid(uint32_t k)
{
    if (k < 128) return ev2hid[k];
    switch (k) {
    case 163: return KEY_NEXTSONG;
    case 164: return KEY_PLAYPAUSE;
    case 165: return KEY_PREVSONG;
    case 224: return KEY_BRIGHTNESSDOWN;
    case 225: return KEY_BRIGHTNESSUP;
    }
    return 0;
}

/* US QWERTY, as input.c */
static const char us_plain[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
static const char us_shift[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";

static uint32_t layout_char(uint16_t code, uint16_t mods)
{
    int shift = (mods & MOD_SHIFT) != 0;
    if (code >= KEY_A && code <= KEY_SLASH) {
        int i = code - KEY_A;
        if (code <= KEY_Z && (mods & MOD_CAPS)) shift = !shift;
        return (uint8_t)(shift ? us_shift[i] : us_plain[i]);
    }
    switch (code) {
    case KEY_DELETE:     return 0x7F;
    case KEY_KPSLASH:    return '/';
    case KEY_KPASTERISK: return '*';
    case KEY_KPMINUS:    return '-';
    case KEY_KPPLUS:     return '+';
    case KEY_KPENTER:    return '\n';
    case KEY_102ND:      return shift ? '|' : '\\';
    }
    if (code >= KEY_KP1 && code <= KEY_KPDOT && (mods & MOD_NUM) && !shift)
        return (uint32_t)"1234567890."[code - KEY_KP1];
    return 0;
}

static void mods_compute(void)
{
    static const uint16_t bits[8] = { MOD_LCTRL, MOD_LSHIFT, MOD_LALT, MOD_LGUI, MOD_RCTRL, MOD_RSHIFT, MOD_RALT, MOD_RGUI };
    uint16_t m = 0;
    for (int i = 0; i < 8; i++) if (held[i]) m |= bits[i];
    /* the compositor's view covers keys held before we had the focus */
    if ((xkb_dep & 1) && !(m & MOD_SHIFT)) m |= MOD_LSHIFT;
    if ((xkb_dep & 4) && !(m & MOD_CTRL)) m |= MOD_LCTRL;
    if ((xkb_dep & 8) && !(m & MOD_ALT)) m |= MOD_LALT;
    if ((xkb_dep & 64) && !(m & MOD_GUI)) m |= MOD_LGUI;
    if ((xkb_dep & 128) && !(m & MOD_RALT)) m |= MOD_RALT;
    if (!(xkb_dep & 1)) m &= (uint16_t)~MOD_SHIFT;
    if (!(xkb_dep & 4)) m &= (uint16_t)~MOD_CTRL;
    if (xkb_lock & 2) m |= MOD_CAPS;
    if (xkb_lock & 16) m |= MOD_NUM;
    kmods = m;
}

static void key_emit(uint16_t code, int down, int repeat)
{
    struct input_key k;
    memset(&k, 0, sizeof k);
    k.code = code;
    k.down = (uint8_t)down;
    k.repeat = (uint8_t)repeat;
    k.mods = kmods;
    k.ch = down ? layout_char(code, kmods) : 0;
    key_event(&k);
}

static void keyboard_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    switch (op) {
    case WL_KEYBOARD_EV_KEYMAP:
        if (a[1].h >= 0) dv_close(a[1].h);        /* the US table is ours */
        break;
    case WL_KEYBOARD_EV_ENTER: {
        struct ui_layer *l = layer_of_surface(a[1].o);
        last_serial = a[0].u;
        rep_code = 0;           /* a window that closed with a key down (Enter in "Save as") gets no "leave", and the key's release is nobody's: it repeated
                                 * for ever in the window below */
        if (l && l->kind == LK_WINDOW && l->owner) { input_win = l->owner; win_focus(l->owner); }
        break;
    }
    case WL_KEYBOARD_EV_LEAVE: {
        struct ui_layer *l = layer_of_surface(a[1].o);
        rep_code = 0;
        memset(held, 0, sizeof held);
        xkb_dep = 0;
        mods_compute();
        if (l && l->kind == LK_WINDOW && l->owner == focus_win) win_focus(0);
        break;
    }
    case WL_KEYBOARD_EV_KEY: {
        uint16_t code = evdev_to_hid(a[2].u);
        int down = a[3].u != WL_KEYBOARD_KEY_STATE_RELEASED;
        if (!code) break;
        if (down) last_serial = a[0].u;
        if (code >= KEY_LEFTCTRL && code <= KEY_RIGHTMETA) {
            held[code - KEY_LEFTCTRL] = (uint8_t)down;
            mods_compute();
        }
        if (down && !(code >= KEY_LEFTCTRL && code <= KEY_RIGHTMETA) && rep_rate > 0) {
            rep_code = code;
            rep_next = clock_ms() + (uint64_t)rep_delay;
        } else if (!down && code == rep_code) rep_code = 0;
        key_emit(code, down, 0);
        break;
    }
    case WL_KEYBOARD_EV_MODIFIERS:
        xkb_dep = a[1].u | a[2].u;
        xkb_lock = a[3].u;
        mods_compute();
        break;
    case WL_KEYBOARD_EV_REPEAT_INFO:
        rep_rate = a[0].i;
        rep_delay = a[1].i;
        break;
    }
}

static void key_repeat_tick(void)
{
    if (!rep_code || !focus_win) return;
    uint64_t now = clock_ms();
    if (now < rep_next) return;
    rep_next = now + (uint64_t)(1000 / (rep_rate > 0 ? rep_rate : 30));
    key_emit(rep_code, 1, 1);
}

static int key_window_default(struct ui_window *w, const struct input_key *k)
{
    if (!k->down) return 0;
    if (k->code == KEY_TAB && !(k->mods & (MOD_CTRL | MOD_ALT))) { ui_widget_focus_next(w, (k->mods & MOD_SHIFT) != 0); return 1; }
    if ((k->code == KEY_ENTER || k->code == KEY_KPENTER) && w->def_button && w->def_button->enabled) {
        struct ui_event ev = { .type = UI_EV_COMMAND };
        ev.widget = w->def_button;
        ev.command.id = w->def_button->command;
        ui_mk("ui: button \"%s\" \"%s\"", w->title, w->def_button->text ? w->def_button->text : "");
        wm_send(w, &ev);
        return 1;
    }
    if (k->code == KEY_ESC && (w->flags & UI_WIN_DIALOG)) { wm_request_close(w); return 1; }
    return 0;
}

static void key_event(const struct input_key *k)
{
    if (!k->down) {
        struct ui_window *w = wm_focused();
        if (ui_menu_open_any()) { ui_menu_route_key(k); return; }
        if (w) {
            struct ui_event kev = { .type = UI_EV_KEY };
            kev.key = *k;
            if (w->focus && ui_widget_key(w->focus, &kev)) return;
            struct ui_event ev = { .type = UI_EV_KEY };
            ev.key = *k;
            wm_send(w, &ev);
        }
        return;
    }
    if (ui_menu_open_any() && ui_menu_route_key(k)) return;
    struct ui_window *w = wm_focused();
    if (!w) return;
    input_win = w;
    if (w->mb_h && ui_menubar_accel(w, k)) return;
    struct ui_event ev = { .type = UI_EV_KEY };
    ev.key = *k;
    if (w->focus && w->focus->enabled && ui_widget_key(w->focus, &ev)) return;
    if (wm_send(w, &ev)) return;
    key_window_default(w, k);
}

/* the core's routing entry: only keys make sense here (tests that inject input) */
void wm_route(const struct input_event *ev)
{
    if (ev->type == INPUT_KEY) key_event(&ev->key);
}

uint16_t input_mods(void) { return kmods; }

/* ------------------------------------------------------------------ seat, output, globals */
static void seat_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op != WL_SEAT_EV_CAPABILITIES) return;
    if ((a[0].u & WL_SEAT_CAPABILITY_POINTER) && !g_ptr) {
        g_ptr = dvwl_send(o, WL_SEAT_GET_POINTER);
        dvwl_set_dispatch(g_ptr, pointer_ev, 0);
    }
    if ((a[0].u & WL_SEAT_CAPABILITY_KEYBOARD) && !g_kbd) {
        g_kbd = dvwl_send(o, WL_SEAT_GET_KEYBOARD);
        dvwl_set_dispatch(g_kbd, keyboard_ev, 0);
    }
}

static void output_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    if (op == WL_OUTPUT_EV_MODE && (a[0].u & WL_OUTPUT_MODE_CURRENT)) { out_w = a[1].i; out_h = a[2].i; }
}

static void wmbase_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op == XDG_WM_BASE_EV_PING) dvwl_send(o, XDG_WM_BASE_PONG, a[0].u);
}

static void session_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    switch (op) {
    case DV_SESSION_V1_EV_ASSIGN_KEY:
        for (int i = 0; i < WIN_MAX; i++)
            if (wins[i].used && wins[i].L && SURF(wins[i].L)->top == a[0].o && a[1].s) {
                strlcpy(wx[i].key, a[1].s, sizeof wx[i].key);
                ui_mk("ui: key \"%s\" %s", wins[i].title, wx[i].key);
            }
        break;
    case DV_SESSION_V1_EV_PREPARE:
        ui_mk("ui: prepare %u %s", a[0].u, a[1].s ? a[1].s : "");
        for (int i = 0; i < WIN_MAX; i++) if (wins[i].used && !wins[i].closing) state_save(&wins[i]);
        dvwl_send(o, DV_SESSION_V1_READY, a[0].u);
        dvwl_flush(C);
        break;
    case DV_SESSION_V1_EV_KEPT_FD:
        ui_mk("ui: kept fd %s", a[0].s ? a[0].s : "");
        if (a[1].h >= 0) dv_close(a[1].h);
        break;
    case DV_SESSION_V1_EV_OPEN: {
        struct ui_window *w = wm_win_by_index(0);
        ui_mk("ui: open-arg \"%s\"", a[0].s ? a[0].s : "");
        if (w) {
            struct ui_event ev = { .type = UI_EV_OPEN };
            ev.open.arg = a[0].s;
            wm_send(w, &ev);
        }
        break;
    }
    case DV_SESSION_V1_EV_THEME: {
        struct ui_theme t;
        ui_theme_get(&t);
        t.dark = a[0].u != 0;
        t.accent = UI_HEX(a[1].u & 0xFFFFFF);
        t.animations = a[2].u != 0;
        theme_remote = 1;
        ui_theme_apply(&t);
        theme_remote = 0;
        break;
    }
    }
}

static void registry_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op != WL_REGISTRY_EV_GLOBAL) return;
    const char *n = a[1].s;
    uint32_t name = a[0].u, v = a[2].u;
    if (!n) return;
    if (!strcmp(n, "wl_compositor") && !g_comp)
        g_comp = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_wl_compositor, v < 4 ? v : 4u);
    else if (!strcmp(n, "wl_shm") && !g_shm)
        g_shm = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_wl_shm, 1u);
    else if (!strcmp(n, "xdg_wm_base") && !g_wmb) {
        g_wmb = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_xdg_wm_base, v < 3 ? v : 3u);
        dvwl_set_dispatch(g_wmb, wmbase_ev, 0);
    } else if (!strcmp(n, "zxdg_decoration_manager_v1") && !g_deco)
        g_deco = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_zxdg_decoration_manager_v1, 1u);
    else if (!strcmp(n, "wl_seat") && !g_seat) {
        seat_ver = v < 7 ? v : 7;
        g_seat = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_wl_seat, seat_ver);
        dvwl_set_dispatch(g_seat, seat_ev, 0);
    } else if (!strcmp(n, "wp_viewporter") && !g_vp) {
        g_vp = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_wp_viewporter, 1u);
    } else if (!strcmp(n, "wl_output") && !g_out) {
        g_out = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_wl_output, v < 2 ? v : 2u);
        dvwl_set_dispatch(g_out, output_ev, 0);
    } else if (!strcmp(n, "wl_data_device_manager") && !g_ddm) {
        g_ddm = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_wl_data_device_manager, v < 3 ? v : 3u);
    } else if (!strcmp(n, "dv_session_v1") && !g_sess) {
        g_sess = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_dv_session_v1, 1u);
        dvwl_set_dispatch(g_sess, session_ev, 0);
    } else if (!strcmp(n, "dv_shell_v1") && !g_shell)
        g_shell = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_dv_shell_v1, 1u);
}

/* ------------------------------------------------------------------ notifications, launching */
static const char *icon_name(int icon)
{
    switch (icon) {
    case UI_ICON_INFO: return "info";
    case UI_ICON_WARNING: return "warning";
    case UI_ICON_ERROR: return "error";
    case UI_ICON_QUESTION: return "question";
    case UI_ICON_NETWORK: return "network";
    case UI_ICON_DISK: return "disk";
    case UI_ICON_USB: return "usb";
    case UI_ICON_VOLUME: return "volume";
    default: return "";
    }
}

void ui_notify(const char *title, const char *body, int icon)
{
    ui_mk("ui: notify \"%s\"", title ? title : "");
    if (g_sess) dvwl_send(g_sess, DV_SESSION_V1_NOTIFY, title ? title : "", body ? body : "", icon_name(icon));
}

int ui_backend_launch(const char *id, const char *arg)
{
    if (!g_sess) { ui_mk("ui: launch %s: no session protocol", id ? id : ""); return -ENOSYS; }
    dvwl_send(g_sess, DV_SESSION_V1_LAUNCH, id ? id : "", arg ? arg : "");
    ui_mk("ui: launch \"%s\" \"%s\" (through the session)", id ? id : "", arg ? arg : "");
    return 0;
}

/* ------------------------------------------------------------------ the loop */
/* The UI lock: the UI thread holds it except while it waits in poll, so a worker thread that takes it
 * may call the toolkit as an in-kernel task did between two yields (camera.c's model). */
static struct dv_mutex ui_mu;
void ui_lock(void) { dv_mutex_lock(&ui_mu); }
void ui_unlock(void)
{
    dv_mutex_unlock(&ui_mu);
    char c = 1;                     /* the UI thread wakes up and paints what the worker changed */
    if (post_pipe[1] >= 0) dv_write(post_pipe[1], &c, 1);
}

void ui_post(void (*fn)(void *), void *arg)
{
    struct post *p = kmalloc(sizeof *p);
    if (!p) return;
    p->fn = fn; p->arg = arg; p->next = 0;
    dv_mutex_lock(&post_mu);
    if (post_tail) post_tail->next = p; else post_head = p;
    post_tail = p;
    dv_mutex_unlock(&post_mu);
    char c = 1;
    if (post_pipe[1] >= 0) dv_write(post_pipe[1], &c, 1);
}

static void post_run(void)
{
    char b[64];
    while (dv_read(post_pipe[0], b, sizeof b) > 0) { }
    for (;;) {
        dv_mutex_lock(&post_mu);
        struct post *p = post_head;
        if (p) { post_head = p->next; if (!post_head) post_tail = 0; }
        dv_mutex_unlock(&post_mu);
        if (!p) break;
        p->fn(p->arg);
        kmfree(p);
    }
}

int ui_watch_fd(int fd, int events, void (*cb)(int fd, int revents, void *arg), void *arg)
{
    for (int i = 0; i < WATCH_MAX; i++)
        if (!watches[i].cb || watches[i].fd == fd) {
            watches[i].fd = fd; watches[i].events = events; watches[i].cb = cb; watches[i].arg = arg;
            return 0;
        }
    return -ENOSPC;
}

void ui_unwatch_fd(int fd)
{
    for (int i = 0; i < WATCH_MAX; i++) if (watches[i].cb && watches[i].fd == fd) watches[i].cb = 0;
}

int ui_task_spawn(void (*fn)(void *), void *arg)
{
    return task_spawn("ui-task", fn, arg, 0);
}

void ui_quit(void) { quit_req = 1; }

/* how long the loop may sleep: -1 = until something arrives */
static int loop_timeout(void)
{
    if (work_ready()) return 0;
    int t = wm_next_timer_ms();
    if (rep_code && focus_win) {
        uint64_t now = clock_ms();
        int d = rep_next > now ? (int)(rep_next - now) : 0;
        if (t < 0 || d < t) t = d;
    }
    /* the caret blinks, tooltips wait 600 ms, indeterminate progress bars move */
    struct ui_window *fw = wm_focused();
    int tick = -1;
    if (fw && fw->focus && fw->focus->type == WT_TEXTFIELD) tick = 100;
    for (int i = 0; i < WIN_MAX && tick != 16; i++) {
        struct ui_window *w = &wins[i];
        if (!w->used || w->closing) continue;
        if (w->hover && w->hover->type == WT_ICONBTN) tick = 100;
        for (ui_widget *wd = w->widgets; wd; wd = wd->next)
            if (wd->type == WT_PROGRESS && wd->value < 0 && wd->visible) { tick = 16; break; }
    }
    if (tick >= 0 && (t < 0 || tick < t)) t = tick;
    for (int i = 0; i < WIN_MAX; i++)
        if (wins[i].used && (wx[i].state_dirty || wx[i].title_due)) { if (t < 0 || t > 1000) t = 1000; break; }   /* sweep3: title_due */
    return t;
}

void wm_tick(void)
{
    uint64_t now = clock_ms();
    for (int i = 0; i < WIN_MAX; i++)                     /* sweep3: a title that waited (ui_window_set_title) */
        if (wins[i].used && !wins[i].closing && wx[i].title_due && now - wx[i].title_ms >= 5000) {
            wx[i].title_ms = now;
            wm_log_geometry(&wins[i]);
        }
    win_reap();
    timers_tick();
    ui_widgets_tick();
    state_autosave();
}

static int conn_dead;

/* the display scale changed (Settings): every layer gets pixels of its new real size and is drawn again; the
 * logical sizes stay, so nothing moves.  Checked on any wake-up of the loop, at most once a second. */
static void scale_changed(void)
{
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *l = &layers[i];
        if (!l->used) continue;
        int rw = SP(l->w), rh = SP(l->h);
        if (rw > l->pw || rh > l->ph || rw * 2 < l->pw) {
            uint32_t *p = kzalloc((size_t)rw * (size_t)rh * 4);
            if (!p) continue;
            kmfree(l->px);
            l->px = p;
            l->pw = rw; l->ph = rh;
        }
        for (int k = 0; k < NBUF; k++) surfs[i].buf[k].all_stale = 1;
        surf_damage(l, 0, 0, l->w, l->h);
    }
    for (int i = 0; i < WIN_MAX; i++) if (wins[i].used && !wins[i].closing) win_invalidate_all(&wins[i]);
    ui_mk("ui: scale %d", ui_scale());
}

void desktop_iterate(void)
{
    if (!C || conn_dead) return;
    dvwl_dispatch_pending(C);
    int t = loop_timeout();
    int fr = dvwl_flush(C);
    struct dv_pollfd p[2 + WATCH_MAX];
    int n = 0, wi[WATCH_MAX];
    p[n].fd = dvwl_fd(C); p[n].events = DV_POLLIN | (fr == -EAGAIN ? DV_POLLOUT : 0); p[n].revents = 0; n++;
    p[n].fd = post_pipe[0]; p[n].events = DV_POLLIN; p[n].revents = 0; n++;
    for (int i = 0; i < WATCH_MAX; i++)
        if (watches[i].cb) { wi[n - 2] = i; p[n].fd = watches[i].fd; p[n].events = (short)watches[i].events; p[n].revents = 0; n++; }
    uint64_t t0 = clock_us();
    dv_mutex_unlock(&ui_mu);
    dv_poll(p, n, t);
    dv_mutex_lock(&ui_mu);
    wm_idle_us += clock_us() - t0;
    if (p[0].revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR)) {
        for (;;) {
            int r = dvwl_read(C);
            if (r <= 0) break;
        }
        dvwl_dispatch_pending(C);
    }
    if (dvwl_error(C)) {
        ui_mk("ui: the compositor connection is gone (%d)", dvwl_error(C));
        conn_dead = 1;
        return;
    }
    if (p[1].revents & DV_POLLIN) post_run();
    for (int i = 2; i < n; i++)
        if (p[i].revents) {
            int k = wi[i - 2];
            if (watches[k].cb) watches[k].cb(watches[k].fd, p[i].revents, watches[k].arg);
        }
    key_repeat_tick();
    if (ui_scale_poll()) scale_changed();
    wm_tick();
    wm_compose();
    dvwl_flush(C);
}

int ui_run(void)
{
    while (!quit_req && !conn_dead) {
        desktop_iterate();
        if (ever_opened && !wm_win_count()) {
            win_reap();
            break;
        }
    }
    if (C) { dvwl_flush(C); }
    ui_app_set_unsaved(0);                    /* auto-update: an app that ends has nothing that waits */
    ui_mk("ui: run done %s (%d commits)", app_id, commits);
    return conn_dead ? 1 : 0;
}

/* auto-update: "this app has unsaved work": a file /run/dv-unsaved/<pid> with the app id, there while it is so.  dv-software
 * restarts an updated app only when its file is gone (or its process is): nothing that is not saved is lost */
#define UNSAVED_DIR "/run/dv-unsaved"
void ui_app_set_unsaved(int on)
{
    static int was;
    char p[64];
    on = on ? 1 : 0;
    if (on == was) return;
    was = on;
    ksnprintf(p, sizeof p, UNSAVED_DIR "/%d", dv_getpid());
    if (!on) { dv_unlink(p); ui_mk("ui: %s has no unsaved work", app_id); return; }
    dv_mkdir(UNSAVED_DIR, 01777);
    int fd = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd >= 0) { dv_write(fd, app_id, strlen(app_id)); dv_close(fd); }
    ui_mk("ui: %s has unsaved work%s", app_id, fd < 0 ? " (not marked)" : "");
}

int ui_init(int argc, char **argv, const char *id)
{
    (void)argc; (void)argv;
    dv_mutex_lock(&ui_mu);          /* the UI thread holds the UI lock (ui_lock) */
    const char *e = dv_getenv("DV_APP_ID");
    strlcpy(app_id, e && *e ? e : id ? id : "app", sizeof app_id);
    e = dv_getenv("DVUI_UNPACED");
    unpaced = e && *e == '1';
    int err = 0;
    C = dvwl_connect(0, &err);
    if (!C) { ui_mk("ui: no Wayland display (%s)", kstrerror(err)); return err ? err : -ENOENT; }
    g_reg = dvwl_send(dvwl_display(C), WL_DISPLAY_GET_REGISTRY);
    dvwl_set_dispatch(g_reg, registry_ev, 0);
    dvwl_roundtrip(C);
    if (!g_comp || !g_shm || !g_wmb) {
        if (!g_comp && !g_shm && !g_wmb)          /* nothing at all: it closed the connection ("wl: too many clients") */
            ui_mk("ui: the compositor closed the connection before it named its globals (in its log: wl: too many clients?)");
        else
            ui_mk("ui: the compositor lacks wl_compositor, wl_shm or xdg_wm_base");
        dvwl_disconnect(C);
        C = 0;
        return -EOPNOTSUPP;
    }
    if (g_sess) dvwl_send(g_sess, DV_SESSION_V1_IDENTIFY, app_id);
    ui_clip_start(C, g_ddm, g_seat, 0, &last_serial, ui_watch_fd, ui_unwatch_fd);
    dvwl_roundtrip(C);                        /* seat capabilities, output mode */
    if (dv_pipe2(post_pipe, DV_O_CLOEXEC | DV_O_NONBLOCK) < 0) post_pipe[0] = post_pipe[1] = -1;
    /* DV_RESTORE=<key>,<key>: the n-th window takes the n-th key */
    e = dv_getenv("DV_RESTORE");
    while (e && *e && nrestore < RESTORE_MAX) {
        const char *c = e;
        while (*c && *c != ',') c++;
        size_t l = (size_t)(c - e);
        if (l && l < sizeof restore_keys[0]) { memcpy(restore_keys[nrestore], e, l); restore_keys[nrestore][l] = 0; nrestore++; }
        e = *c ? c + 1 : c;
    }
    ui_set_scale(ui_scale_read());           /* display scale: before the first window */
    ui_theme_init();
    ui_fonts_load();
    for (int r = 1; r <= 18; r++) gfx_corner(r);
    gfx_icons_init();
    cursor_init();
    ui_mk("ui: init %s output %dx%d seat v%u%s%s%s", app_id, out_w, out_h, seat_ver,
          g_deco ? " ssd" : "", g_sess ? " session" : "", unpaced ? " unpaced" : "");
    if (ui_scale() != 100) ui_mk("ui: scale %d%s", ui_scale(), g_vp ? " viewport" : "");
    return 0;
}
