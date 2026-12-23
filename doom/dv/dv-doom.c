/* dv-doom.c -- /usr/bin/dv-doom: Doom in a Wayland window.
 *
 * The game draws 320x200 in 256 colours; here each picture is compared with the last one, and only the
 * rows that changed are written, enlarged by a whole number, into a wl_shm buffer.  All waiting is a poll()
 * on the compositor's socket.  Without the focus the game stands still (its clock too) and the picture is
 * dimmed; nothing runs then.
 *
 * Options: Doom's own (-iwad FILE, -warp E M, -skill N, -timedemo demo1 ...).  The WAD is
 * /usr/share/games/doom/doom1.wad; settings and saved games are in ~/.doom. */
#include "klib.h"
#include "debug.h"
#include "dvsys.h"
#include "dvwl.h"
#include "dvwl_protocols.h"
#include "dv.h"

/* ---- the two mouse protocols of games, which libdvwl has no tables for: the pointer stays where it is while
 * one plays, and tells how far the mouse moved */
extern const struct dvwl_interface if_relptr, if_locked;
static const struct dvwl_interface *const t_relptr[] = { &if_relptr, &dvwl_iface_wl_pointer };
static const struct dvwl_interface *const t_lock[] = { &if_locked, &dvwl_iface_wl_surface, &dvwl_iface_wl_pointer, &dvwl_iface_wl_region, 0 };
static const struct dvwl_msg m_destroy[] = { { "destroy", "", 0, 1, 1 } };
static const struct dvwl_msg m_relmgr[] = { { "destroy", "", 0, 1, 1 }, { "get_relative_pointer", "no", t_relptr, 1, 0 } };
static const struct dvwl_msg e_relptr[] = { { "relative_motion", "uuffff", 0, 1, 0 } };
static const struct dvwl_msg m_cons[] = { { "destroy", "", 0, 1, 1 }, { "lock_pointer", "noo?ou", t_lock, 1, 0 } };
static const struct dvwl_msg e_locked[] = { { "locked", "", 0, 1, 0 }, { "unlocked", "", 0, 1, 0 } };
static const struct dvwl_interface dvwl_iface_zwp_relative_pointer_manager_v1 = { "zwp_relative_pointer_manager_v1", 1, 2, m_relmgr, 0, 0 };
static const struct dvwl_interface dvwl_iface_zwp_pointer_constraints_v1 = { "zwp_pointer_constraints_v1", 1, 2, m_cons, 0, 0 };
const struct dvwl_interface if_relptr = { "zwp_relative_pointer_v1", 1, 1, m_destroy, 1, e_relptr };
const struct dvwl_interface if_locked = { "zwp_locked_pointer_v1", 1, 1, m_destroy, 2, e_locked };

#define NBUF 2
struct buf { struct dvwl_obj *b; uint32_t *px; size_t size; int busy; uint32_t stamp; };

static struct dvwl_conn *C;
static struct dvwl_obj *comp, *shm, *wmb, *seat, *deco, *sess, *shapes, *ptr, *kbd, *shapedev, *relmgr, *cons, *relptr, *lock;
static struct dvwl_obj *surf, *xs, *top, *frame_cb;
static struct buf bufs[NBUF];
static int win_w = 640, win_h = 400, pend_w, pend_h, buf_w, buf_h;
static int configured, focused, was_focused, closing;
static uint32_t enter_serial;
static int ptr_x, ptr_in, cursor_hidden = -1, locked;

/* the picture: the last one shown, and when each row last changed */
static uint8_t shown[DV_W * DV_H];
static uint32_t rowstamp[DV_H], stamp = 1, sent_stamp;
static uint32_t pal[256], palnow[256];
static int have_picture;

/* ---- the clock: stands still while the game does */
static uint64_t frozen_ns, freeze_from, focus_ns;
uint32_t dv_ms(void) { return (uint32_t)(((freeze_from ? freeze_from : dv_mono_ns()) - frozen_ns) / 1000000); }

/* ---- buffers */
static void on_buffer(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)o; (void)op; (void)a;
    ((struct buf *)data)->busy = 0;
}

static void bufs_free(void)
{
    int i;
    for (i = 0; i < NBUF; i++) {
        struct buf *b = &bufs[i];
        if (b->b) { dvwl_send(b->b, WL_BUFFER_DESTROY); dvwl_forget(b->b); }
        if (b->px) dv_munmap(b->px, b->size);
        memset(b, 0, sizeof *b);
    }
}

static int buf_make(struct buf *b)
{
    size_t size = (size_t)win_w * 4 * (size_t)win_h;
    int fd = dv_shm_create("doom", size);           /* fresh: all black */
    struct dvwl_obj *pool;
    void *p;
    if (fd < 0) return fd;
    p = dv_mmap(0, size, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, fd, 0);
    if (p == DV_MAP_FAILED) { dv_close(fd); return -1; }
    pool = dvwl_send(shm, WL_SHM_CREATE_POOL, fd, (int32_t)size);
    dv_close(fd);
    if (!pool) { dv_munmap(p, size); return -1; }
    b->b = dvwl_send(pool, WL_SHM_POOL_CREATE_BUFFER, 0, win_w, win_h, win_w * 4, (uint32_t)WL_SHM_FORMAT_XRGB8888);
    dvwl_send(pool, WL_SHM_POOL_DESTROY);
    dvwl_forget(pool);
    if (b->b) dvwl_set_dispatch(b->b, on_buffer, b);
    b->px = p; b->size = size; b->busy = 0; b->stamp = 0;
    return b->b ? 0 : -1;
}

/* one row of 320 pixels, each S wide */
static void expand(uint32_t *d, const uint8_t *s, int n, int S)
{
    int i, k;
    if (S == 2) {                                   /* the usual window: two pixels in one store */
        uint64_t *q = (uint64_t *)d;
        for (i = 0; i < n; i++) { uint64_t c = palnow[s[i]]; q[i] = c << 32 | c; }
    } else if (S == 1) {
        for (i = 0; i < n; i++) d[i] = palnow[s[i]];
    } else {
        for (i = 0; i < n; i++) { uint32_t c = palnow[s[i]]; for (k = 0; k < S; k++) *d++ = c; }
    }
}

static void on_frame(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)op; (void)a;
    if (o == frame_cb) frame_cb = 0;
    dvwl_forget(o);
}

/* puts what changed on the screen, when the compositor is ready for it */
static void present(void)
{
    struct buf *b = 0;
    int i, y, S, x0, y0, first = -1, last = -1, n, rows, all = 0;
    if (!configured || !have_picture || frame_cb || closing) return;
    if (buf_w != win_w || buf_h != win_h) { bufs_free(); buf_w = win_w; buf_h = win_h; sent_stamp = 0; }
    if (sent_stamp == stamp) return;
    for (i = 0; i < NBUF && !b; i++) if (!bufs[i].busy) b = &bufs[i];
    if (!b) return;                                 /* a buffer comes back soon, and with it another try */
    if (!b->b) { if (buf_make(b) < 0) { klog(KLOG_INFO, "doom: no memory for the window"); closing = 1; return; } }
    all = !sent_stamp;
    S = win_w / DV_W < win_h / DV_H ? win_w / DV_W : win_h / DV_H;
    if (S < 1) S = 1;
    n = win_w < DV_W ? win_w : DV_W; rows = win_h < DV_H ? win_h : DV_H;
    x0 = (win_w - n * S) / 2; y0 = (win_h - rows * S) / 2;
    for (y = 0; y < rows; y++) {
        uint32_t *d;
        if (rowstamp[y] > sent_stamp) { if (first < 0) first = y; last = y; }
        if (rowstamp[y] <= b->stamp) continue;
        d = b->px + (y0 + y * S) * win_w + x0;
        expand(d, shown + y * DV_W, n, S);
        for (i = 1; i < S; i++) memcpy(d + i * win_w, d, (size_t)(n * S) * 4);
    }
    b->stamp = sent_stamp = stamp;
    b->busy = 1;
    dvwl_send(surf, WL_SURFACE_ATTACH, b->b, 0, 0);
    if (all) dvwl_send(surf, WL_SURFACE_DAMAGE, 0, 0, win_w, win_h);
    else if (first >= 0) dvwl_send(surf, WL_SURFACE_DAMAGE, x0, y0 + first * S, n * S, (last - first + 1) * S);
    frame_cb = dvwl_send(surf, WL_SURFACE_FRAME);
    if (frame_cb) dvwl_set_dispatch(frame_cb, on_frame, 0);
    dvwl_send(surf, WL_SURFACE_COMMIT);
    if (all) klog(KLOG_INFO, "doom: window %dx%d, picture x%d", win_w, win_h, S);
}

static void use_palette(int dim)
{
    int i;
    stamp++;
    for (i = 0; i < 256; i++) palnow[i] = dim ? (pal[i] >> 1 & 0x7f7f7f) : pal[i];
    for (i = 0; i < DV_H; i++) rowstamp[i] = stamp;
}

void dv_show(const uint8_t *px, const uint32_t *newp, int newpal)
{
    int y, k, changed = 0;
    if (newpal || !have_picture) {
        for (k = 0; k < 256; k++) pal[k] = newp[k];
        use_palette(0);
    }
    for (y = 0; y < DV_H; y++) {
        const uint64_t *a = (const uint64_t *)(px + y * DV_W);
        uint64_t *b = (uint64_t *)(shown + y * DV_W);
        for (k = 0; k < DV_W / 8 && a[k] == b[k]; k++) { }
        if (k == DV_W / 8) continue;
        for (; k < DV_W / 8; k++) b[k] = a[k];
        if (!changed) { stamp++; changed = 1; }
        rowstamp[y] = stamp;
    }
    have_picture = 1;
    present();
    dvwl_flush(C);
}

/* ---- input */
static void on_lock(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)a;
    if (o == lock) locked = op == 0;
}
static void on_relptr(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    static int rest;                                /* less than a whole step, in 1/256 */
    int d;
    (void)data; (void)o;
    if (op != 0 || !locked || !focused) return;
    d = rest + a[2].f;
    rest = d % 256;
    if (d / 256) dv_motion(d / 256);
}

/* in play the pointer is hidden and held; a menu, a pause or another window gets it back */
static void cursor_update(void)
{
    int hide = dv_in_play() && focused;
    if (cons && relptr && ptr && hide != (lock != 0)) {
        if (hide) {
            lock = dvwl_send(cons, 1, surf, ptr, (struct dvwl_obj *)0, 2u);     /* 2: for as long as it exists */
            if (lock) dvwl_set_dispatch(lock, on_lock, 0);
        } else {
            dvwl_send(lock, 0);
            dvwl_forget(lock);
            lock = 0;
            locked = 0;
        }
    }
    if (!ptr || !ptr_in || hide == cursor_hidden) return;
    cursor_hidden = hide;
    if (hide) dvwl_send(ptr, WL_POINTER_SET_CURSOR, enter_serial, (struct dvwl_obj *)0, 0, 0);
    else if (shapedev) dvwl_send(shapedev, WP_CURSOR_SHAPE_DEVICE_V1_SET_SHAPE, enter_serial, (uint32_t)WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}

/* where the pointer is in the 320x200 picture */
static void point_at(int x, int y)
{
    int S = win_w / DV_W < win_h / DV_H ? win_w / DV_W : win_h / DV_H;
    if (S < 1) S = 1;
    ptr_x = x;
    x -= (win_w - (win_w < DV_W ? win_w : DV_W) * S) / 2;
    y -= (win_h - (win_h < DV_H ? win_h : DV_H) * S) / 2;
    dv_point(x < 0 ? -1 : x / S, y < 0 ? -1 : y / S);
}

static void on_pointer(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    switch (op) {
    case WL_POINTER_EV_ENTER:
        enter_serial = a[0].u;
        point_at(dvwl_fixed_to_int(a[2].f), dvwl_fixed_to_int(a[3].f));
        ptr_in = 1;
        cursor_hidden = -1;
        cursor_update();
        break;
    case WL_POINTER_EV_LEAVE: ptr_in = 0; break;
    case WL_POINTER_EV_MOTION: {
        int x = dvwl_fixed_to_int(a[1].f);
        if (focused && !locked && x != ptr_x) dv_motion(x - ptr_x);
        point_at(x, dvwl_fixed_to_int(a[2].f));
        break;
    }
    case WL_POINTER_EV_BUTTON:                      /* 0x110 left, 0x111 right, 0x112 middle */
        if (a[3].u && dv_in_play() && dv_mono_ns() - focus_ns < 80000000) break;   /* this click only chose the window */
        if (focused || !a[3].u) dv_button((int)a[2].u - 0x110, a[3].u != 0);
        break;
    }
}

static void set_focus(int on)
{
    if (on == focused) return;
    focused = on;
    if (on) {
        if (was_focused) focus_ns = dv_mono_ns();
        was_focused = 1;
        if (freeze_from) {
            frozen_ns += dv_mono_ns() - freeze_from;
            freeze_from = 0;
            if (have_picture) use_palette(0);
        }
    } else {
        dv_release_all();
        cursor_update();
        freeze_from = dv_mono_ns();
        if (have_picture) use_palette(1);
    }
    present();
}

static void on_keyboard(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    switch (op) {
    case WL_KEYBOARD_EV_KEYMAP: if (a[1].h >= 0) dv_close(a[1].h); break;
    case WL_KEYBOARD_EV_ENTER: set_focus(1); break;
    case WL_KEYBOARD_EV_LEAVE: set_focus(0); break;
    case WL_KEYBOARD_EV_KEY: if (a[3].u < 2) dv_key((int)a[2].u, a[3].u == 1); break;
    }
}

static void on_seat(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op != WL_SEAT_EV_CAPABILITIES) return;
    if ((a[0].u & WL_SEAT_CAPABILITY_POINTER) && !ptr) {
        ptr = dvwl_send(o, WL_SEAT_GET_POINTER);
        dvwl_set_dispatch(ptr, on_pointer, 0);
        if (relmgr) { relptr = dvwl_send(relmgr, 1, ptr); if (relptr) dvwl_set_dispatch(relptr, on_relptr, 0); }
        if (shapes) shapedev = dvwl_send(shapes, WP_CURSOR_SHAPE_MANAGER_V1_GET_POINTER, ptr);
    }
    if ((a[0].u & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) {
        kbd = dvwl_send(o, WL_SEAT_GET_KEYBOARD);
        dvwl_set_dispatch(kbd, on_keyboard, 0);
    }
}

/* ---- the window */
static void on_wmbase(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op == XDG_WM_BASE_EV_PING) dvwl_send(o, XDG_WM_BASE_PONG, a[0].u);
}
static void on_xsurface(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op != XDG_SURFACE_EV_CONFIGURE) return;
    if (pend_w > 0) win_w = pend_w > 4096 ? 4096 : pend_w;
    if (pend_h > 0) win_h = pend_h > 4096 ? 4096 : pend_h;
    dvwl_send(o, XDG_SURFACE_ACK_CONFIGURE, a[0].u);
    configured = 1;
    present();
}
static void on_toplevel(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    if (op == XDG_TOPLEVEL_EV_CONFIGURE) { pend_w = a[0].i; pend_h = a[1].i; }
    else if (op == XDG_TOPLEVEL_EV_CLOSE) closing = 1;
}
static void on_session(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op == DV_SESSION_V1_EV_PREPARE) dvwl_send(o, DV_SESSION_V1_READY, a[0].u);
    else if (op == DV_SESSION_V1_EV_KEPT_FD && a[1].h >= 0) dv_close(a[1].h);
}

static void on_registry(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    const char *n = a[1].s;
    uint32_t name = a[0].u, v = a[2].u;
    (void)data;
    if (op != WL_REGISTRY_EV_GLOBAL || !n) return;
#define BIND(var, iface, max) if (!var && !strcmp(n, #iface)) var = dvwl_send(o, WL_REGISTRY_BIND, name, &dvwl_iface_##iface, v < (max) ? v : (uint32_t)(max))
    BIND(comp, wl_compositor, 4);
    BIND(shm, wl_shm, 1);
    BIND(wmb, xdg_wm_base, 3);
    BIND(deco, zxdg_decoration_manager_v1, 1);
    BIND(sess, dv_session_v1, 1);
    BIND(shapes, wp_cursor_shape_manager_v1, 1);
    BIND(relmgr, zwp_relative_pointer_manager_v1, 1);
    BIND(cons, zwp_pointer_constraints_v1, 1);
    BIND(seat, wl_seat, 5);
#undef BIND
}

void dv_open_window(const char *title)
{
    const char *id = dv_getenv("DV_APP_ID"), *key = dv_getenv("DV_RESTORE");
    struct dvwl_obj *reg;
    int err = 0;
    C = dvwl_connect(0, &err);
    if (!C) { klog(KLOG_INFO, "doom: no Wayland display (%s)", kstrerror(err)); dv_exit_group(1); }
    if (!id || !*id) id = "doom";
    reg = dvwl_send(dvwl_display(C), WL_DISPLAY_GET_REGISTRY);
    dvwl_set_dispatch(reg, on_registry, 0);
    dvwl_roundtrip(C);
    if (!comp || !shm || !wmb) { klog(KLOG_INFO, "doom: the compositor lacks something the window needs"); dv_exit_group(1); }
    dvwl_set_dispatch(wmb, on_wmbase, 0);
    if (seat) dvwl_set_dispatch(seat, on_seat, 0);
    if (sess) { dvwl_set_dispatch(sess, on_session, 0); dvwl_send(sess, DV_SESSION_V1_IDENTIFY, id); }
    surf = dvwl_send(comp, WL_COMPOSITOR_CREATE_SURFACE);
    xs = dvwl_send(wmb, XDG_WM_BASE_GET_XDG_SURFACE, surf);
    dvwl_set_dispatch(xs, on_xsurface, 0);
    top = dvwl_send(xs, XDG_SURFACE_GET_TOPLEVEL);
    dvwl_set_dispatch(top, on_toplevel, 0);
    dvwl_send(top, XDG_TOPLEVEL_SET_TITLE, title);
    dvwl_send(top, XDG_TOPLEVEL_SET_APP_ID, id);
    if (sess && key && *key) {                      /* a restored window goes back to its place */
        char k[64];
        int i = 0;
        while (key[i] && key[i] != ',' && i < 63) { k[i] = key[i]; i++; }
        k[i] = 0;
        dvwl_send(sess, DV_SESSION_V1_TOPLEVEL_KEY, top, k);
    }
    dvwl_send(top, XDG_TOPLEVEL_SET_MIN_SIZE, DV_W, DV_H);
    if (deco) {
        struct dvwl_obj *d = dvwl_send(deco, ZXDG_DECORATION_MANAGER_V1_GET_TOPLEVEL_DECORATION, top);
        dvwl_send(d, ZXDG_TOPLEVEL_DECORATION_V1_SET_MODE, (uint32_t)ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    dvwl_send(surf, WL_SURFACE_COMMIT);
    dvwl_roundtrip(C);
}

/* waits for the compositor at most ms (-1 = until something comes) and takes what it says */
static void pump(int ms)
{
    struct dv_pollfd p;
    int fr = dvwl_flush(C);
    p.fd = dvwl_fd(C);
    p.events = DV_POLLIN;
    if (fr == -EAGAIN) p.events |= DV_POLLOUT;
    p.revents = 0;
    dv_poll(&p, 1, ms);
    if (p.revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR)) while (dvwl_read(C) > 0) { }
    dvwl_dispatch_pending(C);
    if (dvwl_error(C)) dv_exit_group(1);            /* the desktop went away */
    present();
    dvwl_flush(C);
}

/* The clock may stop in here (the focus goes): then this waits for it to run again. */
void dv_wait(int ms)
{
    uint32_t end = dv_ms() + (uint32_t)(ms > 0 ? ms : 0);
    int left;
    while (!closing && (left = (int)(end - dv_ms())) > 0) pump(freeze_from ? -1 : left);
}

void *dv_map_file(const char *path, size_t *len)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    long n, got = 0;
    char *p;
    if (fd < 0) return 0;
    n = dv_syscall(8, fd, 0, 2, 0, 0, 0);           /* lseek to the end */
    if (n <= 0) { dv_close(fd); return 0; }
    p = dv_mmap(0, (size_t)n, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE, fd, 0);
    if (p == DV_MAP_FAILED) {                       /* a file system that cannot map: read it */
        p = dv_mmap(0, (size_t)n, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
        if (p == DV_MAP_FAILED) { dv_close(fd); return 0; }
        dv_syscall(8, fd, 0, 0, 0, 0, 0);
        while (got < n) {
            long r = dv_read(fd, p + got, (size_t)(n - got));
            if (r <= 0) { dv_munmap(p, (size_t)n); dv_close(fd); return 0; }
            got += r;
        }
    }
    dv_close(fd);
    *len = (size_t)n;
    return p;
}

int main(int argc, char **argv)
{
    extern int myargc;
    extern char **myargv;
    myargc = argc;
    myargv = argv;
    dv_open_window("Doom");
    D_DoomMain();
    while (!closing) {
        if (freeze_from) { pump(-1); continue; }
        if (dv_standing_still()) pump(110);         /* a menu's blinking skull is all that moves */
        if (closing || freeze_from) continue;
        doomgeneric_Tick();
        cursor_update();
    }
    klog(KLOG_INFO, "doom: closed");
    I_Quit();                                       /* writes the settings */
    return 0;
}
