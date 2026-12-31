/* comp_main.c -- dv-compositor's main loop and its side of /dev/wm
 * (kernel/devwm.h).
 *
 * One thread does it all, as the kernel's desktop loop did: it waits in
 * poll() on /dev/wm, /dev/input and the Wayland sockets, then runs the
 * window manager's tick, composes the damage and presents it.  Big frames
 * are composed in bands by helper threads (comp_sys.c smp_run).
 *
 * The kernel mirrors our window list (WMQ_WINS, sent when it changes) for
 * the session manager and dv-shell's taskbar; windows the kernel made
 * (dvsession programs, the session's ghosts) have kernel handles (WM_KID)
 * that we map to our own.
 *
 * Markers: "comp: up WxH", "comp: hello from the kernel (suspended N)". */
#include "ui_priv.h"
#include "devshell.h"
#include "devwm.h"
#include "dvseat.h"
#include "input.h"
#include "comp.h"
#include "lock.h"
#include "comp_sess.h"
#include "machcolor.h"                                       /* machine-color: the computer's own colour */

int comp_wm_fd = -1, comp_fb_fd = -1;
static int in_fd = -1;
static int suspended, hello;
static char wp_want[256];
static int wp_due, restart;                                   /* a wallpaper to load (it can take seconds from a slow disk) */
static int wins_dirty = 1;
static uint32_t opseq_done;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

int comp_suspended(void) { return suspended; }
void comp_wins_dirty(void) { wins_dirty = 1; }

/* ------------------------------------------------------------------ requests */
static void write_all(const uint8_t *b, size_t n)
{
    while (n) {
        long r = dv_write(comp_wm_fd, b, n);
        if (r == -4) continue;                       /* EINTR */
        if (r == -12) {                              /* ENOMEM (no byte was taken): the kernel's heap short for a moment */
            static int said;
            if (!said) { said = 1; klog(KLOG_WARN, "comp: /dev/wm write: the kernel is short of memory, trying again"); }
            dv_sleep_ms(20);
            continue;
        }
        if (r <= 0) { klog(KLOG_ERR, "comp: /dev/wm write failed (%ld)", r); dv_exit_group(3); }
        b += r;
        n -= (size_t)r;
    }
}

void comp_send2(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    static uint8_t m[8 + 8192 + 64 * 128];
    uint32_t len = alen + blen;
    if (8 + len > sizeof m) return;
    wr32(m, op);
    wr32(m + 4, len);
    if (alen) memcpy(m + 8, a, alen);
    if (blen) memcpy(m + 8 + alen, b, blen);
    write_all(m, 8 + len);
}

void comp_send(uint32_t op, const void *p, uint32_t len) { comp_send2(op, p, len, 0, 0); }

/* ------------------------------------------------------------------ kernel buffers */
void *comp_buf_map(int id, size_t bytes)
{
    if (id <= 0 || !bytes) return 0;
    bytes = (bytes + 4095) & ~(size_t)4095;
    void *p = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, comp_wm_fd, (long)id << WM_BUF_SHIFT);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) {
        klog(KLOG_WARN, "comp: buffer %d: mmap failed (%ld)", id, (long)p);
        return 0;
    }
    return p;
}

void comp_buf_unmap(void *p, size_t bytes)
{
    if (p) dv_munmap(p, (bytes + 4095) & ~(size_t)4095);
}

/* ------------------------------------------------------------------ kernel handles */
#define KW_MAX 32
struct ckw {
    int used;
    uint32_t kid;
    ui_window *h;                /* ours */
    int ghost_only;              /* a ghost the session opened (no pixels of its own) */
    uint32_t *px;                /* the kernel's buffer, mapped */
    int buf, w, h_px;
    size_t bytes;
    char app[48];
};
static struct ckw kws[KW_MAX];
static char cls[64][48];         /* a Wayland window's app id, by our slot, */
static char prog[64][48];        /* and its program in the core's list: the name of its .desktop file ("": it has none) */

static struct ckw *kw_of_kid(uint32_t kid)
{
    for (int i = 0; i < KW_MAX; i++) if (kws[i].used && kws[i].kid == kid) return &kws[i];
    return 0;
}
static struct ckw *kw_of_h(ui_window *h)
{
    for (int i = 0; i < KW_MAX; i++) if (kws[i].used && kws[i].h == h) return &kws[i];
    return 0;
}

uint32_t comp_ext_handle(struct ui_window *w)
{
    ui_window *h = wm_handle(w);
    struct ckw *k = h ? kw_of_h(h) : 0;
    return k ? k->kid : (uint32_t)(uintptr_t)h;
}

void *comp_int_handle(uint32_t h)
{
    if (!(h & WM_KID)) return (void *)(uintptr_t)h;
    struct ckw *k = kw_of_kid(h);
    return k ? k->h : 0;
}

/* most app ids are the file's name; else the file names them (StartupWMClass=), or only the capitals differ */
static void program_of(const char *id, char *b, size_t cap)
{
    static const char dir[] = "/usr/share/applications";
    char p[128];
    struct vfs_stat st;
    struct ui_dent *v;
    size_t idl = strlen(id);
    b[0] = 0;
    if (!idl || strchr(id, '/')) return;
    ksnprintf(p, sizeof p, "%s/%s.desktop", dir, id);
    if (!vfs_stat(p, &st)) { strlcpy(b, id, cap); return; }
    int n = ui_dir_read(dir, &v);
    for (int i = 0; i < n && !b[0]; i++) {
        size_t l = strlen(v[i].name), len = 0;
        void *d = 0;
        if (v[i].dir || l <= 8 || l - 8 >= cap || strcmp(v[i].name + l - 8, ".desktop")) continue;
        ksnprintf(p, sizeof p, "%s/%s", dir, v[i].name);
        v[i].name[l - 8] = 0;
        if (!strcasecmp(v[i].name, id)) strlcpy(b, v[i].name, cap);
        else if (!vfs_read_all(p, &d, &len, 65536)) {
            const char *q = strstr(d, "\nStartupWMClass=");
            if (q && !strncasecmp(q + 16, id, idl) && (unsigned char)q[16 + idl] <= ' ') strlcpy(b, v[i].name, cap);
            kmfree(d);
        }
    }
    if (n > 0) kmfree(v);
}

void comp_set_class(void *h, const char *app_id)
{
    int slot = (int)((uintptr_t)h & 0xFF) - 1;
    if (slot < 0 || slot >= 64) return;
    strlcpy(cls[slot], app_id ? app_id : "", sizeof cls[slot]);
    program_of(cls[slot], prog[slot], sizeof prog[slot]);
}

/* notresp: the name the Start menu shows for a Wayland window's program, for a notice about it */
int comp_prog_name(void *h, char *b, size_t cap)
{
    int slot = (int)((uintptr_t)h & 0xFF) - 1;
    char p[128];
    void *d = 0;
    size_t len = 0;
    b[0] = 0;
    if (slot < 0 || slot >= 64 || !prog[slot][0]) return 0;
    ksnprintf(p, sizeof p, "/usr/share/applications/%s.desktop", prog[slot]);
    if (vfs_read_all(p, &d, &len, 65536) || !d) return 0;
    const char *q = strstr(d, "\nName=");                 /* [Desktop Entry] comes first; Name[xx]= are other lines */
    if (q) {
        q += 6;
        size_t n = 0;
        while (q[n] && q[n] != '\n' && q[n] != '\r') n++;
        if (n >= cap) n = cap - 1;
        memcpy(b, q, n);
        b[n] = 0;
    }
    kmfree(d);
    return b[0] != 0;
}

static void kev(struct ckw *k, uint32_t kind, int a, int b, int c, int d, int e, int f, int g)
{
    struct wm_kev v = { k->kid, kind, a, b, c, d, e, f, g };
    comp_send(WMQ_KEV, &v, sizeof v);
}

static void kw_unmap(struct ckw *k)
{
    comp_buf_unmap(k->px, k->bytes);
    k->px = 0;
    k->bytes = 0;
}

static void kw_free(struct ckw *k)
{
    kw_unmap(k);
    memset(k, 0, sizeof *k);
}

static void kw_set_buf(struct ckw *k, int buf, int w, int h)
{
    kw_unmap(k);
    k->buf = buf;
    k->w = w;
    k->h_px = h;
    k->bytes = (size_t)w * (size_t)h * 4;
    k->px = comp_buf_map(buf, k->bytes);
}

/* the window of a kernel-made one: its pixels are the kernel buffer's */
static int kw_event(const struct ui_event *ev)
{
    struct ckw *k = ui_window_user(ev->win);
    if (!k || !k->used || k->h != ev->win) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        int stride, x0, y0;
        struct ui_rect clip;
        uint32_t *px = ui_gc_pixels(g, &stride, &x0, &y0, &clip);
        int ax = ev->paint.x, ay = ev->paint.y, aw = ev->paint.w, ah = ev->paint.h;
        ui_fill(g, ax, ay, aw, ah, UI_C_WINDOW);
        if (!k->px) return 1;
        for (int y = ay; y < ay + ah && y < k->h_px; y++) {
            int by = y0 + y;
            if (y < 0 || by < clip.y || by >= clip.y + clip.h) continue;
            int xa = ax > 0 ? ax : 0, xb = ax + aw < k->w ? ax + aw : k->w;
            if (x0 + xa < clip.x) xa = clip.x - x0;
            if (x0 + xb > clip.x + clip.w) xb = clip.x + clip.w - x0;
            for (int x = xa; x < xb; x++)
                px[(size_t)by * (size_t)stride + (size_t)(x0 + x)] = k->px[(size_t)y * (size_t)k->w + (size_t)x] & 0xFFFFFF;
        }
        return 1;
    }
    case UI_EV_MOUSE_DOWN: case UI_EV_MOUSE_UP: case UI_EV_MOUSE_MOVE: case UI_EV_MOUSE_LEAVE: {
        int kind = ev->type == UI_EV_MOUSE_DOWN ? 1 : ev->type == UI_EV_MOUSE_UP ? 2 : ev->type == UI_EV_MOUSE_MOVE ? 3 : 4;
        kev(k, WMV_MOUSE, ev->mouse.x, ev->mouse.y, kind, ev->mouse.button, ev->mouse.buttons, ev->mouse.mods, ev->mouse.clicks);
        return 1;
    }
    case UI_EV_WHEEL: kev(k, WMV_WHEEL, ev->wheel.x, ev->wheel.y, ev->wheel.dy, ev->wheel.dx, 0, ev->wheel.mods, 0); return 1;
    case UI_EV_KEY: kev(k, WMV_KEY, ev->key.code, ev->key.down, (int)ev->key.ch, 0, 0, ev->key.mods, 0); return 1;
    case UI_EV_FOCUS: case UI_EV_BLUR: kev(k, WMV_FOCUS, ev->type == UI_EV_FOCUS, 0, 0, 0, 0, 0, 0); return 1;
    case UI_EV_RESIZE: kev(k, WMV_RESIZE, ev->resize.w, ev->resize.h, 0, 0, 0, 0, 0); return 1;
    case UI_EV_CLOSE:
        if (k->ghost_only) return 0;
        kev(k, WMV_CLOSE, 0, 0, 0, 0, 0, 0, 0);
        return 1;                                       /* the app decides */
    case UI_EV_DESTROY:
        kev(k, WMV_GONE, 0, 0, 0, 0, 0, 0, 0);
        kw_free(k);
        return 1;
    default:
        return 0;
    }
}

static struct ckw *kw_new(uint32_t kid)
{
    struct ckw *k = kw_of_kid(kid);
    for (int i = 0; i < KW_MAX && !k; i++) if (!kws[i].used) k = &kws[i];
    if (!k) return 0;
    if (!k->used) { memset(k, 0, sizeof *k); k->used = 1; k->kid = kid; }
    return k;
}

void comp_kwin(const uint8_t *p, uint32_t len)
{
    struct wm_kwin o;
    if (len < sizeof o) return;
    memcpy(&o, p, sizeof o);
    o.app[sizeof o.app - 1] = 0;
    o.title[sizeof o.title - 1] = 0;
    struct ckw *k = kw_of_kid(o.kid);
    switch (o.op) {
    case WMK_OPEN: {
        if (k && k->h && wm_win(k->h)) {
            /* a ghost's window (o.e) or one we have from before a restart of ours: new pixels */
            k->ghost_only = 0;
            kw_set_buf(k, o.a, o.b, o.c);
            strlcpy(k->app, o.app, sizeof k->app);
            if (!wm_ghost_kind(k->h)) { ui_window_set_title(k->h, o.title); ui_window_invalidate(k->h, 0, 0, -1, -1); }
            comp_wins_dirty();
            break;
        }
        k = kw_new(o.kid);
        if (!k) break;
        strlcpy(k->app, o.app, sizeof k->app);
        kw_set_buf(k, o.a, o.b, o.c);
        struct ui_window_desc d = { o.title, UI_POS_CASCADE, 0, o.b, o.c, 160, 100, (o.d & 1) ? UI_WIN_RESIZABLE : 0,
                                    o.icon > 0 ? o.icon : UI_ICON_PROGRAM, 0, kw_event, k };
        k->h = ui_window_open(&d);
        if (!k->h) { kev(k, WMV_GONE, 0, 0, 0, 0, 0, 0, 0); kw_free(k); break; }
        if (o.d & 2) wm_win_slide(k->h, 0, -1, 0);
        comp_wins_dirty();
        break;
    }
    case WMK_BUF:
        if (!k) break;
        kw_set_buf(k, o.a, o.b, o.c);
        if (k->h && !wm_ghost_kind(k->h)) ui_window_invalidate(k->h, 0, 0, -1, -1);
        break;
    case WMK_DAMAGE:
        if (k && k->h && !wm_ghost_kind(k->h)) ui_window_invalidate(k->h, o.a, o.b, o.c, o.d);
        break;
    case WMK_TITLE:
        if (k && k->h && !wm_ghost_kind(k->h)) ui_window_set_title(k->h, o.title);
        break;
    case WMK_CLOSE:
        if (k && k->h) ui_window_close(k->h);
        break;
    case WMK_SLIDE:
        if (k && k->h) wm_win_slide(k->h, o.a, o.b, o.c);
        break;
    }
}

/* ------------------------------------------------------------------ window ops from the kernel */
static void ph_cb(void *arg, int button)
{
    uint8_t b[8];
    wr32(b, (uint32_t)(uintptr_t)arg);
    wr32(b + 4, (uint32_t)button);
    comp_send(WMQ_GHBTN, b, sizeof b);
}

static int ghost_dummy(const struct ui_event *ev)
{
    if (ev->type == UI_EV_DESTROY) {
        struct ckw *k = kw_of_h(ev->win);
        if (k) { kev(k, WMV_GONE, 0, 0, 0, 0, 0, 0, 0); kw_free(k); }
    }
    return 0;
}

void comp_wop(const uint8_t *p, uint32_t len)
{
    struct wm_wop o;
    if (len < sizeof o) return;
    memcpy(&o, p, sizeof o);
    o.text[sizeof o.text - 1] = 0;
    o.btn[0][31] = o.btn[1][31] = 0;
    o.app[sizeof o.app - 1] = 0;
    opseq_done = o.seq;
    comp_wins_dirty();
    if (o.op == WMW_OPENGHOST) {
        struct ckw *k = kw_new(o.h);
        if (!k) return;
        k->ghost_only = 1;
        strlcpy(k->app, o.app, sizeof k->app);
        struct ui_window_desc d = { o.text, o.a < 0 ? UI_POS_CENTER : o.a, o.b < 0 ? UI_POS_CENTER : o.b, o.c, o.d, 0, 0,
                                    o.c == 460 && o.d == 220 && o.a < 0 ? 0 : UI_WIN_RESIZABLE, UI_ICON_PROGRAM, 0,
                                    ghost_dummy, 0 };
        k->h = ui_window_open(&d);
        if (!k->h) { kev(k, WMV_GONE, 0, 0, 0, 0, 0, 0, 0); kw_free(k); return; }
        if (o.e) ui_window_maximize(k->h, 1);
        wm_ghost_begin(k->h, WM_GHOST_RESTARTING);
        return;
    }
    ui_window *h = comp_int_handle(o.h);
    struct ui_window *w = wm_win(h);
    if (!w) return;
    switch (o.op) {
    case WMW_FOCUS: if (w->minimized) wm_restore(w); ui_window_focus(h); break;
    case WMW_CLOSE: ui_window_close(h); break;
    case WMW_MAXIMIZE: ui_window_maximize(h, o.a); break;
    case WMW_MOVE: ui_window_move(h, o.a, o.b); break;
    case WMW_RESIZE: ui_window_resize(h, o.a, o.b); break;
    case WMW_MINIMIZE: wm_minimize(w); break;
    case WMW_GHOST: wm_ghost_begin(h, o.a); break;
    case WMW_PLACEHOLD: {
        const char *btns[2] = { o.btn[0], o.btn[1] };
        wm_ghost_placeholder(h, o.text, btns, o.a > 2 ? 2 : o.a, ph_cb, (void *)(uintptr_t)o.b);
        break;
    }
    case WMW_CLAIM: {
        struct ckw *k = kw_of_kid((uint32_t)o.a);
        if (k) { k->h = h; k->ghost_only = 0; wm_ghost_claim(h, kw_event, k); ui_window_invalidate(h, 0, 0, -1, -1); }
        else wm_ghost_claim(h, 0, 0);
        break;
    }
    }
}

/* ------------------------------------------------------------------ the window list for the kernel */
static uint8_t wl_last[8 + WM_WIN_MAX * sizeof(struct wm_wrec)];
static uint32_t wl_last_n;

static void wins_send(void)
{
    static uint8_t b[8 + WM_WIN_MAX * sizeof(struct wm_wrec)];
    uint32_t n = 0;
    struct ui_window *f = wm_focused();
    for (int i = 0; n < WM_WIN_MAX; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        struct wm_wrec r;
        memset(&r, 0, sizeof r);
        ui_window *h = wm_handle(w);
        struct ckw *k = kw_of_h(h);
        r.h = comp_ext_handle(w);
        r.x = w->x; r.y = w->y; r.cw = w->cw; r.ch = w->ch;
        r.rx = w->restore.x; r.ry = w->restore.y; r.rw = w->restore.w; r.rh = w->restore.h;
        r.flags = w->flags;
        r.st = (w->maximized ? WMR_MAX : 0) | (w->minimized ? WMR_MIN : 0) | (w == f ? WMR_FOCUSED : 0) |
               (w->closing ? WMR_CLOSING : 0) | (w->L && !w->L->visible && !w->minimized ? WMR_HIDDEN : 0) |
               ((uint32_t)(w->ghost & 0xFF) << 8);
        if (csess_hides(w)) r.st = (r.st & ~(uint32_t)(WMR_MIN | WMR_FOCUSED)) | WMR_HIDDEN;   /* another account's: no task button */
        r.seq = w->seq;
        r.z = wm_z_index(w);
        r.top = wm_content_top(w);
        r.icon = w->icon > 0 && w->icon < UI_ICON_DYN ? w->icon : 0;
        r.min_w = w->min_w; r.min_h = w->min_h; r.mb_h = w->mb_h; r.modal = w->modal_count;
        struct ui_window *o = wm_win(w->owner);
        r.owner = o ? comp_ext_handle(o) : 0;
        r.deco_rev = comp_shell_deco_rev(w);
        int slot = (int)((uintptr_t)h & 0xFF) - 1;
        if (k) strlcpy(r.app, k->app, sizeof r.app);
        else if (slot >= 0 && slot < 64) {                /* its program too: the shell has the picture for it */
            strlcpy(r.app, prog[slot], sizeof r.app);
            strlcpy(r.cls, cls[slot], sizeof r.cls);
        }
        strlcpy(r.title, w->title, sizeof r.title);
        memcpy(b + 8 + n * sizeof r, &r, sizeof r);
        n++;
    }
    wr32(b, opseq_done);
    wr32(b + 4, n);
    uint32_t len = 8 + n * (uint32_t)sizeof(struct wm_wrec);
    if (len == wl_last_n && !memcmp(b, wl_last, len)) return;
    memcpy(wl_last, b, len);
    wl_last_n = len;
    comp_send(WMQ_WINS, b, len);
}

/* ------------------------------------------------------------------ machine-color
 * The computer's colour (kernel/machcolor.h) is looked at once a second (/etc/devios/machine-color and /etc/hostname):
 * when it changes and the look on the screen follows it (its accent is the old colour), the kernel is asked for the
 * same look in the new colour (it saves it as the computer's again and sends it to everybody), so the desktop, its
 * wallpaper and every window change without a restart.  An account's own accent stays. */
static uint32_t mc_now;
static uint64_t mc_sig;

static uint64_t mc_files(void)
{
    static const char *const f[2] = { MC_FILE, MC_HOSTNAME };
    uint64_t s = 1469598103934665603ull;
    for (int i = 0; i < 2; i++) {
        struct vfs_stat st;
        if (vfs_stat(f[i], &st)) memset(&st, 0, sizeof st);
        s = (s ^ (uint64_t)st.mtime) * 1099511628211ull;
        s = (s ^ st.size ^ st.ino << 20) * 1099511628211ull;
    }
    return s;
}

static void mc_tick(void)
{
    static uint64_t t;
    uint64_t now = clock_ms();
    if (t && now - t < 1000) return;
    t = now;
    uint64_t sig = mc_files();
    if (sig == mc_sig) return;
    mc_sig = sig;
    int from = 0;
    uint32_t c = mc_machine(&from), was = mc_now;
    mc_now = c;
    if (c == was || !hello) return;
    klog(KLOG_INFO, "comp: the computer's colour is #%06X now (%s)", (unsigned)c, from == 1 ? "machine-color" : from == 2 ? "its name" : "the name's hash");
    if ((ui_cur_theme.accent & 0xFFFFFF) != was) return;          /* the account chose its own */
    struct ui_theme th = ui_cur_theme;
    th.accent = UI_HEX(c);
    comp_theme_request(&th);
}

/* ------------------------------------------------------------------ events from the kernel */
static void theme_apply(const uint8_t *p, uint32_t len)
{
    struct ui_theme t;
    if (len < sizeof t) return;
    memcpy(&t, p, sizeof t);
    t.wallpaper[sizeof t.wallpaper - 1] = 0;
    int dark_changed = t.dark != ui_cur_theme.dark;
    int accent_changed = ((t.accent ^ ui_cur_theme.accent) & 0xFFFFFF) != 0;
    ui_theme_apply(&t);                              /* the palette, wm_theme_changed */
    if ((dark_changed || accent_changed) && !wm_wallpaper_is_image()) wm_wallpaper_gradient();
    /* appearance: the built-in picture follows the accent (ui_wallpaper_apply turns it), so decode it again */
    else if (accent_changed && wp_want[0] && ui_wallpaper_is_builtin(wp_want)) ui_wallpaper_apply(wp_want);
}

static void ev_one(uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case WME_HELLO:
        if (len < 12) break;
        if (!hello) klog(KLOG_INFO, "comp: hello from the kernel (suspended %u)", rd32(p + 8));
        hello = 1;
        suspended = (int)rd32(p + 8);
        lock_suspend(suspended);
        restart = len >= 16 && rd32(p + 12);
        if (restart) lock_restarted();
        wm_present_enable(!suspended);
        wm_damage_all();
        wins_dirty = 1;
        wl_last_n = 0;
        break;
    case WME_THEME: theme_apply(p, len); break;
    case WME_WALLPAPER: {
        char path[256];
        size_t k = 0;
        while (k < len && k + 1 < sizeof path && p[k]) { path[k] = (char)p[k]; k++; }
        path[k] = 0;
        memcpy(wp_want, path, sizeof wp_want);
        if (!restart && !lock_on()) ui_wallpaper_apply(wp_want);   /* at boot the intro waits for it: "wp: bmp WxH path" */
        else wp_due = 1;                             /* a restart, or the login screen: that first, the picture after the frame */
        break;
    }
    case WME_SHELL: if (len >= 8) comp_shell_state(rd32(p), rd32(p + 4)); break;
    case WME_SHREQ: comp_shell_req(p, len); break;
    case WME_KWIN: comp_kwin(p, len); break;
    case WME_WOP: comp_wop(p, len); break;
    case WME_SESS: comp_sess_event(p, len); break;
    case WME_SUSPEND:
        if (len < 4) break;
        suspended = (int)rd32(p);
        wm_present_enable(!suspended);
        if (!suspended) wm_damage_all();
        else wl_input_suspend();
        lock_suspend(suspended);
        break;
    }
}

static void wm_events(void)
{
    static uint8_t buf[512 * 1024];
    static int short_said;                            /* ENOMEM said for this stretch */
    for (;;) {
        long n = dv_read(comp_wm_fd, buf, sizeof buf);
        if (n == -11 || n == -4) return;             /* EAGAIN, EINTR */
        /* The events wait in /dev/wm: a short pause, and the next round reads them */
        if (n == -12) {
            if (!short_said) { short_said = 1; klog(KLOG_WARN, "comp: /dev/wm read: the kernel is short of memory, trying again"); }
            dv_sleep_ms(20);
            return;
        }
        if (n <= 0) { klog(KLOG_ERR, "comp: /dev/wm read failed (%ld)", n); dv_exit_group(3); }
        if (short_said) { short_said = 0; klog(KLOG_INFO, "comp: /dev/wm read again"); }
        uint32_t k = 0;
        while (k + 8 <= (uint32_t)n) {
            uint32_t op = rd32(buf + k), len = rd32(buf + k + 4);
            if (k + 8 + len > (uint32_t)n) break;
            ev_one(op, buf + k + 8, len);
            k += 8 + len;
        }
        if ((size_t)n < sizeof buf / 2) return;
    }
}

/* /dev/dvseat (dvseat.h; linux.ko has it).  The kernel moves its own pointer with the mouse
 * whatever we do; where a game held ours, or it left a confined one's region, `put` brings it to ours.
 * Until that comes back as an event, the events are from before it: only their movement counts. */
static int put_want, puts_out;
static uint64_t put_t;

static int seat_write(const char *c, int n)
{
    static int told;
    int fd = dv_open(DVSEAT_DEV, 1 | DV_O_CLOEXEC, 0);      /* each time: linux.ko can be updated meanwhile */
    long r = fd < 0 ? fd : dv_write(fd, c, (size_t)n);
    if (fd >= 0) dv_close(fd);
    if (r < 0 && !told++) klog(KLOG_WARN, "comp: %s: %ld", DVSEAT_DEV, r);
    return r < 0 ? (int)r : 0;
}
void comp_active(void) { seat_write("awake", 5); lock_activity(); }
void comp_ptr_put(void) { put_want = 1; }
int comp_ptr_moving(void) { return put_want || puts_out; }

static void put_flush(void)
{
    if (put_want) {
        char c[40];
        int x, y;
        wm_pointer(&x, &y);
        put_want = 0;
        if (!seat_write(c, ksnprintf(c, sizeof c, "put %d %d", x, y))) { puts_out++; put_t = clock_ms(); }
        else if (!puts_out) wm_cursor_update();
    } else if (puts_out && clock_ms() - put_t > 500) {      /* the event was lost (a full queue, the rescue screen) */
        puts_out = 0;
        wm_cursor_update();
    }
}

/* 1: the event was /dev/dvseat's */
static int put_event(struct input_event *e)
{
    if (e->type != INPUT_MOUSE) return 0;
    if (e->source == DVSEAT_SRC) {
        if (e->mouse.wheel == DVSEAT_KEYS) lock_keys();
        if (e->mouse.wheel == DVSEAT_PUT && puts_out && !--puts_out) wm_cursor_update();
        return 1;
    }
    if (comp_ptr_moving()) {
        int x, y;
        wm_pointer(&x, &y);
        e->mouse.x = x + e->mouse.dx;
        e->mouse.y = y + e->mouse.dy;
    }
    return 0;
}

static void input_events(void)
{
    struct input_event ev[64];
    for (;;) {
        long n = dv_read(in_fd, ev, sizeof ev);
        if (n <= 0) return;
        int k = (int)(n / (long)sizeof ev[0]);
        for (int i = 0; i < k; i++) {
            if (put_event(&ev[i])) continue;
            if (ev[i].type == INPUT_KEY) comp_input_key_mods(ev[i].key.mods);
            lock_activity();
            if (!suspended) wm_route(&ev[i]);
        }
        if (k < 64) return;
    }
}

/* multimon (comp_outputs_reload): everything that follows the canvas's size */
void comp_relayout(int was_w, int was_h)
{
    gxa_relayout();
    if (was_w != vga_w || was_h != vga_h) { wm_relayout(); lock_relayout(); }
    /* the picture again, decoded for each screen, before the next frame: a frame of the gradient first would flash on the
     * screens that showed the picture (and the monitors that just lit are still finding the signal).  Behind the sign-in
     * screen it waits for that screen's frame, as at a start */
    if (wm_wallpaper_is_image() && wp_want[0] && !lock_on() && !ui_wallpaper_apply(wp_want)) wp_due = 0;
    else if (wm_wallpaper_is_image() && wp_want[0]) { wm_wallpaper_gradient(); wp_due = 1; }
    else wm_wallpaper_gradient();
    wm_damage_all();
}

/* ------------------------------------------------------------------ main */
static void stats_send(void)
{
    static uint64_t next;
    uint64_t now = clock_ms();
    if (now < next) return;
    next = now + 2000;
    char b[1024];
    int l = wl_stats_text(b, (int)sizeof b - 2);
    comp_send(WMQ_STATS, b, (uint32_t)l + 1);
}

/* one pass of the loop (also the toolkit's modal dialogs' inner loop) */
void desktop_iterate(void)
{
    struct dv_pollfd pf[WLC_MAX + 48];               /* room for every Wayland client (was 80 with 32 of them) */
    const int npf = (int)(sizeof pf / sizeof pf[0]);
    int np = 0;
    pf[np].fd = comp_wm_fd; pf[np].events = DV_POLLIN; pf[np].revents = 0; np++;
    pf[np].fd = in_fd; pf[np].events = DV_POLLIN; pf[np].revents = 0; np++;
    np += lock_poll_fds(pf + np, npf - np);
    np += wl_poll_fds(pf + np, npf - np);
    uint32_t wl_ms = 1000;
    int work = wl_step(&wl_ms);
    int ms = (int)wm_next_timer_ms();
    if (ms < 0 || ms > (int)wl_ms) ms = (int)wl_ms;
    if (ms > lock_wait_ms()) ms = lock_wait_ms();
    if (wm_animating()) ms = 8;
    int wo = comp_outputs_wait_ms();                 /* multimon: heads on their way are taken at once */
    if (wo >= 0 && ms > wo) ms = wo;
    int so = comp_shot_wait_ms();                    /* screenshots: the toast soon after the file is written */
    if (so >= 0 && ms > so) ms = so;
    int cw = cast_wait_ms();                         /* screen-share: a picture due for a stream */
    if (cw >= 0 && ms > cw) ms = cw;
    if (work) ms = 0;
    put_flush();
    if (puts_out && ms > 500) ms = 500;
    dv_poll(pf, np, ms);
    wm_events();
    input_events();
    wl_step(&wl_ms);
    put_flush();
    wm_tick();
    comp_outputs_tick();                              /* multimon: heads that came late, a new outputs.conf */
    if (ui_scale_poll()) comp_shell_rescale();       /* Settings changed the display scale */
    comp_shell_tick();
    lock_tick();
    if (!suspended && lock_ready()) wm_compose();   /* the first picture is the sign-in screen's: the intro fades into it */
    comp_shot_tick();                                /* screenshots: from the frame just composed (comp_shot.c) */
    cast_tick();                                     /* screen-share: what was just presented, to the streams that show it */
    wm_clear_tick();
    if (wm_build_requested) { wm_build_requested = 0; comp_send(WMQ_BUILD, 0, 0); }
    if (wins_dirty) { wins_dirty = 0; wins_send(); }
    else { static uint64_t t; uint64_t now = clock_ms(); if (now - t > 250) { t = now; wins_send(); } }
    stats_send();
    mc_tick();
    if (wp_due && lock_drawn()) {                                    /* after the frame: the screen is ours already */
        wp_due = 0;
        ui_wallpaper_apply(wp_want);                 /* decodes it here: "wp: bmp WxH path" */
    }
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    comp_sys_init();
    comp_wm_fd = dv_open("/dev/wm", 2 | DV_O_NONBLOCK | DV_O_CLOEXEC, 0);   /* (F_SETFL does not reach a device's read) */
    if (comp_wm_fd < 0) { klog(KLOG_ERR, "comp: no /dev/wm (%d)", comp_wm_fd); return 2; }
    if (comp_fb_init()) return 2;
    in_fd = dv_open("/dev/input", DV_O_NONBLOCK | DV_O_CLOEXEC, 0);
    if (in_fd < 0) { klog(KLOG_ERR, "comp: no /dev/input (%d)", in_fd); return 2; }
    dv_syscall(16, in_fd, DVIN_GRAB, 1, 0, 0, 0);   /* the kernel's own desktop gets no events while we run */
    ui_scale_draws = 0;                               /* display scale: our coordinates are screen pixels */
    ui_set_scale(ui_scale_read());
    ui_theme_init();
    ui_fonts_load();
    ui_wallpaper_make = comp_wallgen;                 /* machine-color: the built-in picture is the intro's horizon, in the accent */
    mc_sig = mc_files();
    mc_now = mc_machine(0);
    wm_init();
    comp_band_init();
    lock_start();                                     /* before anything can show: login screen, locked, or open */
    uint8_t hb[4];
    wr32(hb, WM_PROTO);
    comp_send(WMQ_HELLO, hb, sizeof hb);
    struct dv_pollfd hp = { comp_wm_fd, DV_POLLIN, 0 };
    dv_poll(&hp, 1, 2000);                            /* the kernel answers at once */
    wm_present_enable(1);                             /* the kernel shows our frames once the intro is done */
    wm_events();                                      /* HELLO, the theme, the wallpaper's name */
    wl_server_start();
    comp_send(WMQ_LISTEN, 0, 0);
    klog(KLOG_INFO, "comp: up %dx%d", vga_w, vga_h);
    if (ui_scale() != 100) klog(KLOG_INFO, "comp: display scale %d%%", ui_scale());
    for (;;) desktop_iterate();
}
