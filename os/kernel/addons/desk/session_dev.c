/* session_dev.c -- /dev/dvsession, the stub transport that
 * carries dv_session_v1 for ring-3 apps
 * compositor exists, plus the minimum of a window protocol: one toplevel per
 * window, pixel uploads, input events.  the server replaces it by
 * calling the same sess_* functions (session.h).
 *
 * One connection per process (keyed by pid; no per-open context in synth
 * nodes).  Little-endian records { u32 op; u32 len; payload[len] } both
 * ways.  write() takes any number of requests, split anywhere (the VFS hands
 * big writes over in 64 KiB pieces; COMMIT pixels stream straight into the
 * surface).  read() returns whole events: blocks up to 250 ms (O_NONBLOCK:
 * not at all), then -EAGAIN.  poll() says POLLIN while events wait.
 *
 * Requests                                       Events
 *   1 IDENTIFY  char app_id[]                      101 ASSIGN_KEY u32 id, char key[64], u32 restored
 *   2 TOPLEVEL  u32 id, i32 w, h, u32 flags,       102 CONFIGURE  u32 id, i32 w, h
 *               char key[64], title[64]            103 MOUSE      u32 id, i32 x, y, u32 kind (1 down 2 up
 *   3 COMMIT    u32 id, i32 x, y, w, h,                           3 move 4 leave), button, buttons, mods, clicks
 *               u32 px[w*h] (0x00RRGGBB)           104 KEY        u32 id, code, down, mods, ch
 *   4 TITLE     u32 id, char title[64]             105 CLOSE      u32 id
 *   5 DESTROY   u32 id                             106 PREPARE    u32 serial, char reason[16]
 *   6 READY     u32 serial                         107 OPEN       char arg[256]
 *   7 KEEP_FD   i32 fd (-1: forget), char name[32] 108 KEPT_FD    i32 fd, char name[32]
 *   8 NOTIFY    char title[64], body[160], icon[16] 109 FOCUS     u32 id, u32 on
 *   9 LOG       char text[]                        110 WHEEL      u32 id, i32 x, y, dy, dx, u32 mods
 * TOPLEVEL flags: 1 resizable.  A TOPLEVEL whose key names a ghost of the
 * app takes the ghost's window (its size comes back in CONFIGURE). */
#include "ui_priv.h"
#include "desk_int.h"
#include "session.h"
#include "proc.h"
#include "r3apps.h"
#include "devwm.h"

#define DVC_MAX   16
#define DVS_MAX   48
#define DS_EVQ       16384
#define DS_PAY_MAX   512

#define RQ_IDENTIFY 1
#define RQ_TOPLEVEL 2
#define RQ_COMMIT   3
#define RQ_TITLE    4
#define RQ_DESTROY  5
#define RQ_READY    6
#define RQ_KEEP_FD  7
#define RQ_NOTIFY   8
#define RQ_LOG      9
#define RQ_WIDGET   10
#define RQ_VIS      11

#define EV_ASSIGN_KEY 101
#define EV_CONFIGURE  102
#define EV_MOUSE      103
#define EV_KEY        104
#define EV_CLOSE      105
#define EV_PREPARE    106
#define EV_OPEN       107
#define EV_KEPT_FD    108
#define EV_FOCUS      109
#define EV_WHEEL      110
#define EV_WIDGET     111

struct dvs;

struct dvc {
    int used;
    int pid;
    struct sess_client *sc;
    char app[48];
    struct waitq q;
    uint8_t *ev;                     /* DS_EVQ bytes, kmalloc'd at the slot's first open and kept */
    uint32_t evn;
    /* the request being parsed */
    uint8_t hdr[8];
    uint32_t hn;
    uint32_t op, len, got;
    uint8_t pay[DS_PAY_MAX];
    struct dvs *cs;                  /* COMMIT target (0: discard the pixels) */
    int cx, cy, cw, chh;
    int dropped;
    uint64_t commits;
};

struct dvs {
    int used;
    struct dvc *c;                   /* 0: the client is gone, the window waits for the session */
    uint32_t id;
    ui_window *win;                  /* a devwm.c handle (the window is dv-compositor's) */
    uint32_t *px;                    /* desk-scatter: unused (0; a version before kept the buffer's run here) */
    int buf;                         /* a devwm.c buffer: the compositor maps the same pages, the kernel copies in (devwm_buf_write) */
    int pw, ph;
    int shown;
    int last_btn;
};

static struct dvc dvcs[DVC_MAX];
static struct dvs dvss[DVS_MAX];
static uint64_t ds_reap_t;



static struct dvc *dvc_of(int pid)
{
    for (int i = 0; i < DVC_MAX; i++) if (dvcs[i].used && dvcs[i].pid == pid) return &dvcs[i];
    return 0;
}

/* ------------------------------------------------------------------ events */
static void ds_ev_put(struct dvc *c, uint32_t op, const void *p, uint32_t len)
{
    if (!c || !c->used) return;
    if (c->evn + 8 + len > DS_EVQ) {
        if (!c->dropped++) klog(KLOG_WARN, "dvsession: %s pid %d is not reading its events: dropping", c->app, c->pid);
        return;
    }
    wr32(c->ev + c->evn, op);
    wr32(c->ev + c->evn + 4, len);
    memcpy(c->ev + c->evn + 8, p, len);
    c->evn += 8 + len;
    waitq_wake_all(&c->q);
}

/* the session's calls into the client (ops) */
static void op_prepare(void *ctx, uint32_t serial, const char *reason)
{
    uint8_t b[20];
    memset(b, 0, sizeof b);
    wr32(b, serial);
    strlcpy((char *)b + 4, reason, 16);
    ds_ev_put(ctx, EV_PREPARE, b, sizeof b);
}
static void op_open(void *ctx, const char *arg)
{
    uint8_t b[256];
    memset(b, 0, sizeof b);
    strlcpy((char *)b, arg, sizeof b);
    ds_ev_put(ctx, EV_OPEN, b, sizeof b);
}
static void op_kept_fd(void *ctx, const char *name, void *ref)
{
    /* identify runs in the client's own task (a write to the device): the
     * file goes straight into its fd table */
    int fd = proc_fd_install(ref);
    if (fd < 0) {
        klog(KLOG_WARN, "dvsession: kept fd \"%s\": %s", name, kstrerror(fd));
        proc_fd_unref(ref);
        return;
    }
    klog(KLOG_INFO, "dvsession: kept fd \"%s\" is fd %d of pid %d", name, fd, proc_self());
    uint8_t b[36];
    memset(b, 0, sizeof b);
    wr32(b, (uint32_t)fd);
    strlcpy((char *)b + 4, name, 32);
    ds_ev_put(ctx, EV_KEPT_FD, b, sizeof b);
}
static void op_assign_key(void *ctx, uint32_t top, const char *key, int restored)
{
    uint8_t b[72];
    memset(b, 0, sizeof b);
    wr32(b, top);
    strlcpy((char *)b + 4, key, 64);
    wr32(b + 68, (uint32_t)restored);
    ds_ev_put(ctx, EV_ASSIGN_KEY, b, sizeof b);
}
static void op_configure(void *ctx, uint32_t top, int cw, int ch)
{
    uint8_t b[12];
    wr32(b, top);
    wr32(b + 4, (uint32_t)cw);
    wr32(b + 8, (uint32_t)ch);
    ds_ev_put(ctx, EV_CONFIGURE, b, sizeof b);
}
static void op_close(void *ctx, uint32_t top)
{
    uint8_t b[4];
    wr32(b, top);
    ds_ev_put(ctx, EV_CLOSE, b, sizeof b);
}
static const struct sess_client_ops dv_ops = { op_prepare, op_open, op_kept_fd, op_assign_key, op_configure, op_close };

/* ------------------------------------------------------------------ surfaces */
static struct dvs *dvs_of(struct dvc *c, uint32_t id)
{
    for (int i = 0; i < DVS_MAX; i++) if (dvss[i].used && dvss[i].c == c && dvss[i].id == id) return &dvss[i];
    return 0;
}

static void dvs_free(struct dvs *s)
{
    devwm_buf_free(s->buf);                         /* the compositor's mapping keeps its own references */
    memset(s, 0, sizeof *s);
}

static uint32_t kid_of(struct dvs *s) { return (uint32_t)(uintptr_t)s->win; }

static int dvs_size(struct dvs *s, int w, int h)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 4096 || h > 4096) return -EINVAL;
    if (w == s->pw && h == s->ph && s->buf > 0) return 0;
    /* desk-scatter: the buffer's frames are not in a row: row by row, what the old one had, the rest the background */
    uint32_t *row = kmalloc((size_t)w * 4);
    if (!row) return -ENOMEM;
    int buf = devwm_buf_new((uint64_t)w * (uint64_t)h * 4);
    if (buf < 0) { kmfree(row); return buf; }
    int keep = s->buf > 0 ? (w < s->pw ? w : s->pw) : 0;
    for (int y = 0; y < h; y++) {
        int k = y < s->ph ? keep : 0;
        if (k && devwm_buf_read(s->buf, (uint64_t)y * (uint64_t)s->pw * 4, row, (uint64_t)k * 4)) k = 0;
        for (int x = k; x < w; x++) row[x] = 0x00F4F1F8;
        devwm_buf_write(buf, (uint64_t)y * (uint64_t)w * 4, row, (uint64_t)w * 4);
    }
    kmfree(row);
    devwm_buf_free(s->buf);
    s->px = 0;
    s->buf = buf;
    s->pw = w;
    s->ph = h;
    if (s->win) devwm_kwin(kid_of(s), WMK_BUF, buf, w, h, 0, 0);
    return 0;
}

static void mouse_ev(struct dvs *s, uint32_t kind, const struct wm_kev *e)
{
    uint8_t b[32];
    wr32(b, s->id);
    wr32(b + 4, (uint32_t)e->a);
    wr32(b + 8, (uint32_t)e->b);
    wr32(b + 12, kind);
    wr32(b + 16, (uint32_t)e->d);
    wr32(b + 20, (uint32_t)e->e);
    wr32(b + 24, (uint32_t)e->f);
    wr32(b + 28, (uint32_t)e->g);
    ds_ev_put(s->c, EV_MOUSE, b, sizeof b);
}

/* what dv-compositor sends for a client's toplevel (it draws the
 * pixels straight from the buffer) */
static void kev(void *user, const struct wm_kev *e)
{
    struct dvs *s = user;
    if (!s || !s->used || kid_of(s) != e->kid) return;
    switch (e->kind) {
    case WMV_MOUSE: if (s->c && e->c >= 1 && e->c <= 4) mouse_ev(s, (uint32_t)e->c, e); break;
    case WMV_WHEEL: {
        if (!s->c) break;
        uint8_t b[24];
        wr32(b, s->id);
        wr32(b + 4, (uint32_t)e->a);
        wr32(b + 8, (uint32_t)e->b);
        wr32(b + 12, (uint32_t)e->c);
        wr32(b + 16, (uint32_t)e->d);
        wr32(b + 20, (uint32_t)e->f);
        ds_ev_put(s->c, EV_WHEEL, b, sizeof b);
        break;
    }
    case WMV_KEY: {
        if (!s->c) break;
        uint8_t b[20];
        wr32(b, s->id);
        wr32(b + 4, (uint32_t)e->a);
        wr32(b + 8, (uint32_t)e->b);
        wr32(b + 12, (uint32_t)e->f);
        wr32(b + 16, (uint32_t)e->c);
        ds_ev_put(s->c, EV_KEY, b, sizeof b);
        break;
    }
    case WMV_FOCUS: {
        if (!s->c) break;
        uint8_t b[8];
        wr32(b, s->id);
        wr32(b + 4, (uint32_t)(e->a != 0));
        ds_ev_put(s->c, EV_FOCUS, b, sizeof b);
        break;
    }
    case WMV_RESIZE:
        if (!dvs_size(s, e->a, e->b) && s->c) op_configure(s->c, s->id, s->pw, s->ph);
        break;
    case WMV_CLOSE:
        if (s->c) op_close(s->c, s->id);            /* the app decides (DESTROY, or exit) */
        else ui_window_close(s->win);
        break;
    case WMV_GONE: dvs_free(s); break;
    }
}

/* ------------------------------------------------------------------ requests */
static void rq_toplevel(struct dvc *c, const uint8_t *p, uint32_t len)
{
    if (len < 144 || !c->sc) return;
    uint32_t id = rd32(p);
    int w = (int)rd32(p + 4), h = (int)rd32(p + 8);
    uint32_t flags = rd32(p + 12);
    char key[64], title[64];
    cpy_str(key, sizeof key, p + 16, 64);
    cpy_str(title, sizeof title, p + 80, 64);
    if (dvs_of(c, id)) { klog(KLOG_WARN, "dvsession: %s: toplevel %u exists", c->app, id); return; }
    struct dvs *s = 0;
    for (int i = 0; i < DVS_MAX; i++) if (!dvss[i].used) { s = &dvss[i]; break; }
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->c = c;
    s->id = id;
    ui_window *win = 0;
    int cw = w, ch = h;
    int claimed = sess_toplevel(c->sc, id, key, &win, &cw, &ch);
    const struct ui_app_rec *a = ui_app_get(ui_app_find(c->app));
    const char *t = title[0] ? title : (a && a->app.name ? a->app.name : c->app);
    int icon = a && a->app.icon > 0 ? a->app.icon : UI_ICON_PROGRAM;
    if (claimed < 0) { s->used = 0; return; }
    if (dvs_size(s, claimed == 1 && win ? cw : w, claimed == 1 && win ? ch : h)) { dvs_free(s); return; }
    if (claimed == 1 && win) {
        /* the ghost's window: it gets this buffer now and is claimed at the first frame */
        uint32_t kid = devwm_kwin_open(c->app, t, icon, s->pw, s->ph, flags & 1, s->buf, (uint32_t)(uintptr_t)win, kev, s);
        if (!kid) { dvs_free(s); return; }
        s->win = win;
        return;
    }
    uint32_t kid = devwm_kwin_open(c->app, t, icon, s->pw, s->ph, flags & 3, s->buf, 0, kev, s);
    if (!kid) { dvs_free(s); return; }
    s->win = (ui_window *)(uintptr_t)kid;
    if (flags & 2) klog(KLOG_INFO, "dvsession: %s toplevel %u starts hidden", c->app, id);
    sess_toplevel_mapped(c->sc, id, s->win);
    op_configure(c, id, s->pw, s->ph);
}

/* show or hide a toplevel with the bubble's slide.  payload: top u32,
 * show u32, x i32 (the frame's left, or -1 to keep it). */
static void rq_vis(struct dvc *c, const uint8_t *p, uint32_t len)
{
    if (len < 12 || !c->sc) return;
    struct dvs *s = dvs_of(c, rd32(p));
    if (!s || !s->win) return;
    int show = (int)rd32(p + 4);
    int x = (int)rd32(p + 8);
    devwm_kwin(kid_of(s), WMK_SLIDE, show, x, wm_anim_ms(220), 0, 0);
}

/* the taskbar's widget click: tell the app that registered the widget so it can
 * slide its panel up (or down).  0 when no client of that app is connected. */
int dvsession_widget_click(const char *app)
{
    for (int i = 0; i < DVC_MAX; i++) {
        struct dvc *c = &dvcs[i];
        if (!c->used || strcmp(c->app, app)) continue;
        uint32_t top = 0;
        for (int k = 0; k < DVS_MAX; k++)
            if (dvss[k].used && dvss[k].c == c) { top = dvss[k].id; break; }
        uint8_t b[4];
        wr32(b, top);
        ds_ev_put(c, EV_WIDGET, b, sizeof b);
        return 1;
    }
    return 0;
}

static void rq_commit_begin(struct dvc *c, const uint8_t *p)
{
    struct dvs *s = dvs_of(c, rd32(p));
    c->cs = s;
    c->cx = (int)rd32(p + 4);
    c->cy = (int)rd32(p + 8);
    c->cw = (int)rd32(p + 12);
    c->chh = (int)rd32(p + 16);
    if (c->cw < 0 || c->chh < 0 || (uint64_t)c->cw * (uint64_t)c->chh * 4 + 20 != c->len) c->cs = 0;
}

/* pixel bytes [off, off + n) of the COMMIT being parsed */
static void rq_commit_pixels(struct dvc *c, const uint8_t *b, uint32_t off, uint32_t n)
{
    struct dvs *s = c->cs;
    if (!s || s->buf <= 0 || !c->cw) return;
    while (n >= 4 || (off & 3)) {
        if (off & 3) {                              /* the client split a pixel: skip it (writes come in 64 KiB pieces) */
            uint32_t k = 4 - (off & 3);
            if (k > n) return;
            b += k; off += k; n -= k;
            continue;
        }
        uint32_t i = off / 4;
        int64_t x = (int64_t)c->cx + (int64_t)(i % (uint32_t)c->cw), y = (int64_t)c->cy + (int64_t)(i / (uint32_t)c->cw);
        /* a run on this row, cut to the buffer (desk-scatter: one copy, page by page) */
        uint32_t run = (uint32_t)c->cw - i % (uint32_t)c->cw;
        if (run > n / 4) run = n / 4;
        int64_t x0 = x < 0 ? 0 : x, x1 = x + (int64_t)run;
        if (x1 > s->pw) x1 = s->pw;
        if (y >= 0 && y < s->ph && x1 > x0)
            devwm_buf_write(s->buf, ((uint64_t)y * (uint64_t)s->pw + (uint64_t)x0) * 4, b + (x0 - x) * 4, (uint64_t)(x1 - x0) * 4);
        b += run * 4;
        off += run * 4;
        n -= run * 4;
    }
}

static void rq_commit_end(struct dvc *c)
{
    struct dvs *s = c->cs;
    c->cs = 0;
    if (!s || !wm_win(s->win)) return;
    c->commits++;
    if (!s->shown) {
        s->shown = 1;
        /* a claimed ghost: WMW_CLAIM, the compositor crossfades (repaints all) */
        if (sess_toplevel_shown(c->sc, s->id, (ui_handler)devwm_claim_fn(), (void *)(uintptr_t)kid_of(s))) return;
    }
    if (wm_ghost_kind(s->win)) return;              /* the old instance still draws under its ghost */
    devwm_kwin(kid_of(s), WMK_DAMAGE, c->cx, c->cy, c->cw, c->chh, 0);
}

static void ds_rq_done(struct dvc *c)
{
    const uint8_t *p = c->pay;
    uint32_t len = c->len < DS_PAY_MAX ? c->len : DS_PAY_MAX;
    switch (c->op) {
    case RQ_IDENTIFY: {
        char id[48];
        cpy_str(id, sizeof id, p, len);
        if (c->sc) break;
        c->sc = sess_identify(c->pid, id, &dv_ops, c);
        strlcpy(c->app, id, sizeof c->app);
        if (!c->sc) klog(KLOG_WARN, "dvsession: pid %d: identify %s refused", c->pid, id);
        break;
    }
    case RQ_TOPLEVEL: rq_toplevel(c, p, len); break;
    case RQ_COMMIT: rq_commit_end(c); break;
    case RQ_TITLE: {
        struct dvs *s = len >= 68 ? dvs_of(c, rd32(p)) : 0;
        char t[64];
        if (!s) break;
        cpy_str(t, sizeof t, p + 4, 64);
        if (wm_win(s->win) && !wm_ghost_kind(s->win)) devwm_kwin(kid_of(s), WMK_TITLE, 0, 0, 0, 0, t);
        break;
    }
    case RQ_DESTROY: {
        struct dvs *s = len >= 4 ? dvs_of(c, rd32(p)) : 0;
        if (!s) break;
        ui_window *w = s->win;
        s->c = 0;                                   /* the session closes the window (DESTROY frees s) */
        sess_toplevel_gone(c->sc, rd32(p));
        if (!wm_win(w) || wm_ghost_kind(w)) dvs_free(s);
        break;
    }
    case RQ_READY: if (len >= 4) sess_ready(c->sc, rd32(p)); break;
    case RQ_KEEP_FD: {
        if (len < 36 || !c->sc) break;
        int fd = (int)rd32(p);
        char name[32];
        cpy_str(name, sizeof name, p + 4, 32);
        void *ref = fd >= 0 ? proc_fd_ref(fd) : 0;
        if (fd >= 0 && !ref) { klog(KLOG_WARN, "dvsession: %s keep_fd %d: not open", c->app, fd); break; }
        sess_keep_fd(c->sc, name, ref);
        break;
    }
    case RQ_NOTIFY: {
        if (len < 240) break;
        char t[64], b[160], ic[16];
        cpy_str(t, sizeof t, p, 64);
        cpy_str(b, sizeof b, p + 64, 160);
        cpy_str(ic, sizeof ic, p + 224, 16);
        sess_notify(c->sc, t, b, ic);
        break;
    }
    case RQ_LOG: {
        char t[200];
        cpy_str(t, sizeof t, p, len);
        klog(KLOG_INFO, "app %s: %s", c->app[0] ? c->app : "?", t);
        break;
    }
    case RQ_WIDGET: {
        if (len < 64 || !c->sc) break;
        char ic[16], lb[48];
        cpy_str(ic, sizeof ic, p, 16);
        cpy_str(lb, sizeof lb, p + 16, 48);
        sess_widget(c->sc, ic, lb);
        break;
    }
    case RQ_VIS: rq_vis(c, p, len); break;
    default:
        klog(KLOG_WARN, "dvsession: %s: unknown request %u", c->app, c->op);
    }
}

/* ------------------------------------------------------------------ the node */
static void ds_client_gone(struct dvc *c, const char *why)
{
    if (!c->used) return;
    klog(KLOG_INFO, "dvsession: %s pid %d disconnected (%s)", c->app[0] ? c->app : "?", c->pid, why);
    for (int i = 0; i < DVS_MAX; i++) {
        struct dvs *s = &dvss[i];
        if (!s->used || s->c != c) continue;
        s->c = 0;                                   /* the window stays: the session decides (crash -> ghost) */
        if (!wm_win(s->win) || wm_ghost_kind(s->win)) dvs_free(s);
    }
    if (c->sc) sess_client_gone(c->sc);
    waitq_wake_all(&c->q);
    uint8_t *ev = c->ev;
    memset(c, 0, sizeof *c);
    c->ev = ev;
}

static int dv_open(void *ctx, int flags)
{
    (void)ctx; (void)flags;
    int pid = proc_self();
    if (pid <= 0) return -EPERM;
    struct dvc *c = dvc_of(pid);
    if (c) ds_client_gone(c, "reopened");
    for (int i = 0; i < DVC_MAX; i++)
        if (!dvcs[i].used) {
            uint8_t *ev = dvcs[i].ev ? dvcs[i].ev : kmalloc(DS_EVQ);
            if (!ev) return -ENOMEM;
            memset(&dvcs[i], 0, sizeof dvcs[i]);
            dvcs[i].ev = ev;
            dvcs[i].used = 1;
            dvcs[i].pid = pid;
            return 0;
        }
    return -EMFILE;
}

static void dv_close(void *ctx)
{
    (void)ctx;
    struct dvc *c = dvc_of(proc_self());
    if (c) ds_client_gone(c, "closed");
}

static ssize_t dv_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    struct dvc *c = dvc_of(proc_self());
    if (!c) return -EBADF;
    const uint8_t *b = buf;
    size_t i = 0;
    while (i < n) {
        if (c->hn < 8) {
            c->hdr[c->hn++] = b[i++];
            if (c->hn == 8) {
                c->op = rd32(c->hdr);
                c->len = rd32(c->hdr + 4);
                c->got = 0;
                c->cs = 0;
                if (c->op != RQ_COMMIT && c->len > 64 * 1024) {
                    klog(KLOG_WARN, "dvsession: %s: request %u too long (%u)", c->app, c->op, c->len);
                    c->hn = 0;
                    return -EINVAL;
                }
                if (!c->len) { c->hn = 0; ds_rq_done(c); }
            }
            continue;
        }
        uint32_t want = c->len - c->got;
        uint32_t take = (uint32_t)(n - i) < want ? (uint32_t)(n - i) : want;
        if (c->op == RQ_COMMIT && c->got >= 20) {
            rq_commit_pixels(c, b + i, c->got - 20, take);
        } else {
            uint32_t lim = c->op == RQ_COMMIT ? 20 : DS_PAY_MAX;
            uint32_t k = c->got < lim ? lim - c->got : 0;
            if (k > take) k = take;
            memcpy(c->pay + c->got, b + i, k);
            if (c->op == RQ_COMMIT && c->got + k == 20) {
                rq_commit_begin(c, c->pay);
                take = k;                           /* the pixels start in the next round */
            }
        }
        c->got += take;
        i += take;
        if (c->got == c->len) { c->hn = 0; ds_rq_done(c); }
    }
    return (ssize_t)n;
}

static ssize_t dv_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off;
    struct dvc *c = dvc_of(proc_self());
    if (!c) return -EBADF;
    if (!c->evn) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int r = proc_block(&c->q, 250);
        c = dvc_of(proc_self());
        if (!c) return -EBADF;
        if (r == -EINTR) return -EINTR;
        if (!c->evn) return -EAGAIN;
    }
    /* whole events that fit */
    uint32_t k = 0;
    while (k < c->evn) {
        uint32_t l = 8 + rd32(c->ev + k + 4);
        if (k + l > n) break;
        k += l;
    }
    if (!k) return -EINVAL;
    memcpy(buf, c->ev, k);
    memmove(c->ev, c->ev + k, c->evn - k);
    c->evn -= k;
    if (!c->evn) c->dropped = 0;
    return (ssize_t)k;
}

static int dv_poll(void *ctx)
{
    (void)ctx;
    struct dvc *c = dvc_of(proc_self());
    if (!c) return VFS_POLLHUP;
    return VFS_POLLOUT | (c->evn ? VFS_POLLIN : 0);
}

static const struct vfs_node_ops dv_node = { dv_open, dv_read, dv_write, 0, dv_poll, dv_close, 0 };

/* the clients whose process ended without a close we saw (exit runs its
 * fd closes in another task), and surfaces left over after a ghost took
 * their window */
static int dv_reap(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (now - ds_reap_t < 50) return 0;
    ds_reap_t = now;
    for (int i = 0; i < DVC_MAX; i++) {
        struct dvc *c = &dvcs[i];
        int st;
        if (c->used && (!proc_alive(c->pid) || proc_exit_status(c->pid, &st) == 1)) ds_client_gone(c, "process ended");
    }
    for (int i = 0; i < DVS_MAX; i++) {
        struct dvs *s = &dvss[i];
        if (s->used && !s->c && (!wm_win(s->win) || wm_ghost_kind(s->win))) dvs_free(s);
    }
    return 0;
}

void session_dev_init(void)
{
    vfs_synth_node("/dev/dvsession", S_IFCHR | 0666, (1 << 8) | 201, &dv_node, 0);
    kloop_add("dvsession", dv_reap, 0);
}
