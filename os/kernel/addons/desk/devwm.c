/* devwm.c -- /dev/wm, the kernel's side of dv-compositor.  The
 * protocol, and what still goes through the kernel and why, are in devwm.h.
 *
 * Requests that act on the kernel (launch, notify, theme, the build) are
 * queued and run from devwm_tick on CPU 0's loop, as dv-shell's are; the
 * window list, the shell relay and the session calls run at once.
 *
 * Markers: "wm: dv-compositor pid N attached (protocol P)", "wm: dv-compositor
 * pid N detached", "wl: started <prog> pid N" (wl.run / wl-autostart). */
#include "ui_priv.h"
#include "devwm.h"
#include "devshell.h"
#include "session.h"
#include "r3apps.h"
#include "proc.h"
#include "uproc.h"
#include "vfs.h"
#include "kdisp.h"
#include "names.h"
#include "desk_int.h"

#define WM_EVQ      (2 * 1024 * 1024)
#define WM_PAY_MAX  (8 + 4 + WM_WIN_MAX * (uint32_t)sizeof(struct wm_wrec) + 64)
#define WM_NACT     32
#define KW_MAX   32
#define TOK_MAX  32
#define WM_CL_MAX   32

struct wmc {
    int pid, hello;
    struct waitq q;
    uint8_t hdr[8];
    uint32_t hn, op, len, got;
    uint8_t *pay;
};

static struct wmc *wm_cur;
static uint8_t *evq;
static uint32_t evn;
static int ev_dropped, suspended;
static uint32_t opseq, opseq_done;
static uint32_t wl_count;       /* WMQ_WLCOUNT */
static int wl_listening;        /* WMQ_LISTEN: Wayland programs can connect */


int devwm_live(void) { return wm_cur && wm_cur->hello; }
int devwm_pid(void) { return devwm_live() ? wm_cur->pid : 0; }

/* ------------------------------------------------------------------ events */
static void ev_put2(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    if (!devwm_live() || !evq) return;
    uint32_t len = alen + blen;
    if (evn + 8 + len > WM_EVQ) {
        if (!ev_dropped++) klog(KLOG_WARN, "wm: dv-compositor pid %d is not reading its events: dropping", wm_cur->pid);
        return;
    }
    wr32(evq + evn, op);
    wr32(evq + evn + 4, len);
    if (alen) memcpy(evq + evn + 8, a, alen);
    if (blen) memcpy(evq + evn + 8 + alen, b, blen);
    evn += 8 + len;
    waitq_wake_all(&wm_cur->q);
}
static void wm_ev_put(uint32_t op, const void *p, uint32_t len) { ev_put2(op, p, len, 0, 0); }

/* ------------------------------------------------------------------ buffers
 * desk-scatter: a buffer's frames need not lie in a row, and since this version they do not.  Nothing reads one by
 * its physical address: dv-shell and dv-compositor map it page by page (VFS_IOC_MMAP's list, devwm_buf_list),
 * session_dev.c copies into it with devwm_buf_write, and the graphics engine copies only from its own pool
 * (comp_gxa.c). "vm: no 1894 pages in a row", then "shell: layer 7: no memory for 1908x1016" nine times;
 * and a run that is found costs moving program pages with the kernel lock held (15 ms there).  So the frames come
 * one by one (pm_alloc) and wb_pg lists them.
 *
 * bufs keeps its form for the live swap (modlive.h): a buffer of a version before this one is a run (wb_pg 0: pa,
 * np); one made here has its frames in wb_pg[i] (wb_np[i] of them), and bufs[i] shows an older version (after a
 * rollback) its first frame only (np 1), so that it maps no more than that and frees that one: the others are lost
 * then, nothing is freed or mapped that is not the buffer's. */
static struct wbuf { int used; uint64_t pa, np; } bufs[WM_BUF_MAX];
static uint64_t *wb_pg[WM_BUF_MAX];
static uint64_t wb_np[WM_BUF_MAX];

static int wb_ok(int id) { return id > 0 && id < WM_BUF_MAX && bufs[id].used; }
static uint64_t wb_pages(int id) { return wb_pg[id] ? wb_np[id] : bufs[id].np; }
static uint64_t wb_page(int id, uint64_t k) { return wb_pg[id] ? wb_pg[id][k] : bufs[id].pa + (k << 12); }

int devwm_buf_new(uint64_t bytes)
{
    uint64_t np = (bytes + 4095) >> 12;
    if (!np || np > (1ull << (WM_BUF_SHIFT - 12))) return -EINVAL;
    int i = 1;
    while (i < WM_BUF_MAX && bufs[i].used) i++;
    if (i == WM_BUF_MAX) return -ENOSPC;
    uint64_t *pg = kmalloc((size_t)np * sizeof *pg);
    if (!pg) return -ENOMEM;
    for (uint64_t k = 0; k < np; k++) {
        pg[k] = pm_alloc(0, 0);                          /* zeroed; a frame that stays where it is; never waits */
        if (!pg[k]) {
            while (k) pm_free(pg[--k]);
            kmfree(pg);
            klog(KLOG_WARN, "wm: no memory for a buffer of %llu pages", (unsigned long long)np);
            return -ENOMEM;
        }
    }
    bufs[i].used = 1;
    bufs[i].pa = pg[0];
    bufs[i].np = 1;
    wb_pg[i] = pg;
    wb_np[i] = np;
    return i;
}

void devwm_buf_free(int id)
{
    if (!wb_ok(id)) return;
    uint64_t *pg = wb_pg[id], n = wb_pages(id);
    for (uint64_t k = 0; k < n; k++) pm_free(pg ? pg[k] : bufs[id].pa + (k << 12));   /* a mapping keeps its own references */
    kmfree(pg);
    wb_pg[id] = 0;
    wb_np[id] = 0;
    memset(&bufs[id], 0, sizeof bufs[id]);
}

/* the first n frames of buffer id, for an mmap (VFS_IOC_MMAP: the ABI frees the list) */
int devwm_buf_list(int id, uint64_t n, uint64_t **pages)
{
    if (!wb_ok(id) || !n || n > wb_pages(id)) return -ENXIO;
    uint64_t *p = kmalloc((size_t)n * 8);
    if (!p) return -ENOMEM;
    for (uint64_t k = 0; k < n; k++) p[k] = wb_page(id, k);
    *pages = p;
    return 0;
}

/* bytes [off, off + n) of buffer id from or to the kernel's p, page by page (the kernel's RAM is identity-mapped) */
static int wb_copy(int id, uint64_t off, uint8_t *p, uint64_t n, int to_buf)
{
    if (!wb_ok(id) || off + n < off || off + n > wb_pages(id) << 12) return -EINVAL;
    while (n) {
        uint64_t in = off & 4095, take = 4096 - in;
        if (take > n) take = n;
        uint8_t *q = (uint8_t *)(uintptr_t)(wb_page(id, off >> 12) + in);
        if (to_buf) memcpy(q, p, (size_t)take);
        else memcpy(p, q, (size_t)take);
        p += take;
        off += take;
        n -= take;
    }
    return 0;
}
int devwm_buf_write(int id, uint64_t off, const void *src, uint64_t n) { return wb_copy(id, off, (uint8_t *)(uintptr_t)src, n, 1); }
int devwm_buf_read(int id, uint64_t off, void *dst, uint64_t n) { return wb_copy(id, off, dst, n, 0); }

/* ------------------------------------------------------------------ the mirror */
struct mrec { int used; uint32_t h; int z, top, deco_rev; uint32_t gseq; int hidden; char cls[48]; int cls_icon; };
static struct ui_window mw[WM_WIN_MAX];
static struct mrec mr[WM_WIN_MAX];
static uint32_t focused_h;

static int mslot(uint32_t h)
{
    for (int i = 0; i < WM_WIN_MAX; i++) if (mr[i].used && mr[i].h == h) return i;
    return -1;
}

static int mnew(uint32_t h)
{
    int s = mslot(h);
    if (s >= 0) return s;
    for (int i = 0; i < WM_WIN_MAX; i++)
        if (!mr[i].used) {
            memset(&mr[i], 0, sizeof mr[i]);
            memset(&mw[i], 0, sizeof mw[i]);
            mr[i].used = 1;
            mr[i].h = h;
            mw[i].used = 1;
            return i;
        }
    return -1;
}

static void mfree(int s) { memset(&mr[s], 0, sizeof mr[s]); memset(&mw[s], 0, sizeof mw[s]); }

int devwm_owns(const struct ui_window *w) { return w >= mw && w < mw + WM_WIN_MAX; }
struct ui_window *devwm_win(uint32_t h)
{
    int s = mslot(h);
    return s >= 0 && !mw[s].closing ? &mw[s] : 0;
}
uint32_t devwm_handle(struct ui_window *w) { return devwm_owns(w) ? mr[w - mw].h : 0; }
int devwm_top(struct ui_window *w) { return devwm_owns(w) ? mr[w - mw].top : 0; }
int devwm_z(struct ui_window *w) { return devwm_owns(w) ? mr[w - mw].z : -1; }
int devwm_deco_rev(struct ui_window *w) { return devwm_owns(w) ? mr[w - mw].deco_rev : 0; }
int devwm_hidden(struct ui_window *w) { return devwm_owns(w) ? mr[w - mw].hidden : 0; }
struct ui_window *devwm_focused(void) { return focused_h ? devwm_win(focused_h) : 0; }
int devwm_ghost_kind(uint32_t h) { struct ui_window *w = devwm_win(h); return w ? w->ghost : 0; }

/* The k-th window in opening order.  The key is (seq, slot): placeholder
 * ("ghost") windows all have seq 0x7FFFFFFF (they sort after the real ones),
 * so the slot breaks the tie and every one of them is walked.  seq 0 is a
 * window the compositor has not numbered yet: not listed. */
struct ui_window *devwm_win_by_index(int k)
{
    uint32_t lseq = 0;
    int li = WM_WIN_MAX;
    for (int n = 0; n <= k; n++) {
        int b = -1;
        for (int i = 0; i < WM_WIN_MAX; i++) {
            struct ui_window *w = &mw[i];
            if (!mr[i].used || w->closing || !w->seq) continue;
            if (w->seq < lseq || (w->seq == lseq && i <= li)) continue;      /* at or before the last one */
            if (b < 0 || w->seq < mw[b].seq) b = i;                         /* equal seq: the lower slot (found first) */
        }
        if (b < 0) return 0;
        if (n == k) return &mw[b];
        lseq = mw[b].seq;
        li = b;
    }
    return 0;
}

static void rq_wins(const uint8_t *p, uint32_t len)
{
    if (len < 8) return;
    uint32_t done = rd32(p), n = rd32(p + 4);
    if (n > WM_WIN_MAX || len < 8 + n * sizeof(struct wm_wrec)) return;
    opseq_done = done;
    uint8_t seen[WM_WIN_MAX];
    memset(seen, 0, sizeof seen);
    focused_h = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct wm_wrec r;
        memcpy(&r, p + 8 + i * sizeof r, sizeof r);
        r.app[sizeof r.app - 1] = 0;
        r.cls[sizeof r.cls - 1] = 0;
        r.title[sizeof r.title - 1] = 0;
        int s = mnew(r.h);
        if (s < 0) continue;
        seen[s] = 1;
        struct ui_window *w = &mw[s];
        w->x = r.x; w->y = r.y; w->cw = r.cw; w->ch = r.ch;
        w->restore.x = r.rx; w->restore.y = r.ry; w->restore.w = r.rw; w->restore.h = r.rh;
        w->flags = r.flags;
        w->maximized = (r.st & WMR_MAX) != 0;
        w->minimized = (r.st & WMR_MIN) != 0;
        w->closing = (r.st & WMR_CLOSING) != 0;
        if (mr[s].gseq <= done) w->ghost = (int)(r.st >> 8 & 0xFF);   /* not while an op of ours is on its way */
        w->seq = r.seq;
        w->min_w = r.min_w; w->min_h = r.min_h;
        w->mb_h = r.mb_h;
        w->owner = (ui_window *)(uintptr_t)r.owner;
        w->modal_count = r.modal;
        strlcpy(w->title, r.title, sizeof w->title);
        int tag = r.app[0] ? ui_app_find(r.app) : -1;
        w->app_tag = tag + 1;
        const struct ui_app_rec *a = ui_app_get(tag);
        int ic = r.icon > 0 && r.icon < UI_ICON_DYN ? r.icon : 0;
        if (!ic && r.cls[0] && strcmp(mr[s].cls, r.cls)) {   /* looked up once per app id */
            strlcpy(mr[s].cls, r.cls, sizeof mr[s].cls);
            mr[s].cls_icon = ui_app_icon_id(r.cls);
        }
        if (!ic && r.cls[0]) ic = mr[s].cls_icon;
        w->icon = ic > 0 ? ic : a && a->app.icon > 0 ? a->app.icon : UI_ICON_PROGRAM;
        mr[s].z = r.z;
        mr[s].top = r.top;
        mr[s].deco_rev = (int)r.deco_rev;
        mr[s].hidden = (r.st & WMR_HIDDEN) != 0;
        if (r.st & WMR_FOCUSED) focused_h = r.h;
    }
    for (int i = 0; i < WM_WIN_MAX; i++)
        if (mr[i].used && !seen[i] && mr[i].gseq <= done) mfree(i);   /* gone (not one we just opened) */
}

/* ------------------------------------------------------------------ window ops */
static struct { int used; void (*cb)(void *, int); void *arg; uint32_t h; } toks[TOK_MAX];

void devwm_wop(uint32_t h, uint32_t op, int a, int b, int c, int d, int e, const char *text,
               const char *const *btn, int nbtn, const char *app)
{
    struct wm_wop o;
    memset(&o, 0, sizeof o);
    o.h = h; o.op = op; o.seq = ++opseq;
    o.a = a; o.b = b; o.c = c; o.d = d; o.e = e;
    if (text) strlcpy(o.text, text, sizeof o.text);
    for (int i = 0; i < nbtn && i < 2; i++) strlcpy(o.btn[i], btn[i] ? btn[i] : "", sizeof o.btn[i]);
    if (app) strlcpy(o.app, app, sizeof o.app);
    int s = mslot(h);
    if (s >= 0) {                                   /* what the session asked for, at once */
        if (op == WMW_GHOST) { mw[s].ghost = a; mr[s].gseq = o.seq; }
        else if (op == WMW_PLACEHOLD) { mw[s].ghost = WM_GHOST_PLACEHOLDER; mr[s].gseq = o.seq; }
        else if (op == WMW_CLAIM) { mw[s].ghost = 0; mr[s].gseq = o.seq; }
        else if (op == WMW_CLOSE) { mw[s].closing = 1; mr[s].gseq = o.seq; }
    }
    wm_ev_put(WME_WOP, &o, sizeof o);
}

void wm_ghost_placeholder(ui_window *hh, const char *text, const char *const *buttons, int nbuttons,
                          void (*cb)(void *arg, int button), void *arg)
{
    uint32_t h = (uint32_t)(uintptr_t)hh;
    if (!devwm_win(h)) return;
    int t = -1;
    for (int i = 0; i < TOK_MAX; i++) if (toks[i].used && toks[i].h == h) t = i;
    for (int i = 0; i < TOK_MAX && t < 0; i++) if (!toks[i].used) t = i;
    if (t < 0) return;
    toks[t].used = 1; toks[t].cb = cb; toks[t].arg = arg; toks[t].h = h;
    devwm_wop(h, WMW_PLACEHOLD, nbuttons, t + 1, 0, 0, 0, text, buttons, nbuttons, 0);
}

static void tok_fire(int t, int button)
{
    if (t < 1 || t > TOK_MAX || !toks[t - 1].used) return;
    void (*cb)(void *, int) = toks[t - 1].cb;
    void *arg = toks[t - 1].arg;
    if (button < 0) toks[t - 1].used = 0;
    if (cb) cb(arg, button);
}

/* a restarted app's new window takes the ghost over.  A Wayland
 * client's ghost is claimed in the compositor (WMI_SHOWN answers 1); a
 * kernel-made window's (dvsession) gets WMW_CLAIM. */
static int claim_kid(const struct ui_event *ev) { (void)ev; return 0; }
devwm_handler devwm_claim_fn(void) { return claim_kid; }

int wm_ghost_claim(ui_window *hh, ui_handler on_event, void *user)
{
    uint32_t h = (uint32_t)(uintptr_t)hh;
    int s = mslot(h);
    if (s < 0) return -EINVAL;
    if (on_event == claim_kid) devwm_wop(h, WMW_CLAIM, (int)(uintptr_t)user, 0, 0, 0, 0, 0, 0, 0, 0);
    else { mw[s].ghost = 0; mr[s].gseq = opseq; }
    return 0;
}

static uint32_t kid_next = 1;
uint32_t devwm_open_ghost(const char *title, const char *app, int x, int y, int cw, int ch, int maximized)
{
    if (!devwm_live()) return 0;
    uint32_t kid = WM_KID | (kid_next++ & 0xFFFFFF);
    int s = mnew(kid);
    if (s < 0) return 0;
    struct ui_window *w = &mw[s];
    strlcpy(w->title, title ? title : "", sizeof w->title);
    w->x = x < 0 ? 0 : x; w->y = y < 0 ? 0 : y; w->cw = cw; w->ch = ch;
    w->maximized = maximized;
    w->ghost = WM_GHOST_RESTARTING;
    w->seq = 0x7FFFFFFF;
    w->flags = UI_WIN_RESIZABLE;
    w->app_tag = ui_app_find(app) + 1;
    mr[s].top = UI_TITLE_H;
    devwm_wop(kid, WMW_OPENGHOST, x, y, cw, ch, maximized, title, 0, 0, app);
    mr[s].gseq = opseq;
    return kid;
}

/* ------------------------------------------------------------------ kernel-made windows (dvsession) */
static struct kw {
    int used;
    uint32_t kid;
    devwm_kev_fn fn;
    void *user;
    struct wm_kwin open;          /* to open it again in a new compositor */
    char title[64];
    int buf, w, h, hidden;
} kws[KW_MAX];

static struct kw *kw_of(uint32_t kid)
{
    for (int i = 0; i < KW_MAX; i++) if (kws[i].used && kws[i].kid == kid) return &kws[i];
    return 0;
}

static void kw_send_open(struct kw *k, uint32_t claim)
{
    struct wm_kwin o = k->open;
    o.a = k->buf; o.b = k->w; o.c = k->h;
    o.d = (o.d & 1) | (k->hidden ? 2 : 0);
    o.e = (int32_t)claim;
    strlcpy(o.title, k->title, sizeof o.title);
    wm_ev_put(WME_KWIN, &o, sizeof o);
}

uint32_t devwm_kwin_open(const char *app, const char *title, int icon, int w, int h, uint32_t flags, int buf,
                         uint32_t claim, devwm_kev_fn fn, void *user)
{
    struct kw *k = claim ? kw_of(claim) : 0;      /* a ghost of one of ours: the same entry again */
    for (int i = 0; i < KW_MAX && !k; i++) if (!kws[i].used) k = &kws[i];
    if (!k) return 0;
    memset(k, 0, sizeof *k);
    k->used = 1;
    k->kid = claim ? 0 : WM_KID | (kid_next++ & 0xFFFFFF);
    k->fn = fn;
    k->user = user;
    k->buf = buf; k->w = w; k->h = h;
    k->hidden = (flags & 2) != 0;
    strlcpy(k->title, title ? title : "", sizeof k->title);
    k->open.op = WMK_OPEN;
    k->open.d = (int32_t)(flags & 1);
    k->open.icon = icon;
    strlcpy(k->open.app, app ? app : "", sizeof k->open.app);
    if (claim) k->kid = claim;                       /* a ghost's window: it keeps the ghost's handle */
    k->open.kid = k->kid;
    int s = mnew(k->kid);
    if (s >= 0) {
        struct ui_window *mwp = &mw[s];
        strlcpy(mwp->title, k->title, sizeof mwp->title);
        mwp->cw = w; mwp->ch = h;
        mwp->seq = mwp->seq ? mwp->seq : 0x7FFFFFF0;
        mwp->app_tag = ui_app_find(app) + 1;
        mr[s].top = UI_TITLE_H;
        mr[s].gseq = opseq + 1;
    }
    opseq++;
    kw_send_open(k, claim);
    return k->kid;
}

void devwm_kwin(uint32_t kid, uint32_t op, int a, int b, int c, int d, const char *title)
{
    struct kw *k = kw_of(kid);
    if (!k) return;
    struct wm_kwin o;
    memset(&o, 0, sizeof o);
    o.kid = kid; o.op = op;
    o.a = a; o.b = b; o.c = c; o.d = d;
    if (op == WMK_BUF) { k->buf = a; k->w = b; k->h = c; }
    if (op == WMK_TITLE && title) { strlcpy(k->title, title, sizeof k->title); strlcpy(o.title, title, sizeof o.title); }
    if (op == WMK_SLIDE) k->hidden = !a;
    if (op == WMK_CLOSE) {
        int s = mslot(kid);
        if (s >= 0) mw[s].closing = 1;
        k->used = 0;
    }
    wm_ev_put(WME_KWIN, &o, sizeof o);
}

void devwm_kwin_user(uint32_t kid, devwm_kev_fn fn, void *user)
{
    struct kw *k = kw_of(kid);
    if (k) { k->fn = fn; k->user = user; }
}

static void rq_kev(const uint8_t *p, uint32_t len)
{
    struct wm_kev e;
    if (len < sizeof e) return;
    memcpy(&e, p, sizeof e);
    struct kw *k = kw_of(e.kid);
    if (!k) return;
    if (e.kind == WMV_GONE) k->used = 0;
    if (k->fn) k->fn(k->user, &e);
}

/* ------------------------------------------------------------------ the session's Wayland clients */
static struct wcl { int used; struct sess_client *sc; } cls[WM_CL_MAX];

static int cl_index(void *ctx) { return (int)((struct wcl *)ctx - cls); }
static void sess_ev(void *ctx, uint32_t op, uint32_t top, int a, int b, const char *s)
{
    uint8_t m[20 + 256];
    memset(m, 0, sizeof m);
    wr32(m, (uint32_t)cl_index(ctx));
    wr32(m + 4, op);
    wr32(m + 8, top);
    wr32(m + 12, (uint32_t)a);
    wr32(m + 16, (uint32_t)b);
    if (s) strlcpy((char *)m + 20, s, 256);
    wm_ev_put(WME_SESS, m, sizeof m);
}
static void so_prepare(void *ctx, uint32_t serial, const char *reason) { sess_ev(ctx, WMS_PREPARE, 0, (int)serial, 0, reason); }
static void so_open(void *ctx, const char *arg) { sess_ev(ctx, WMS_OPEN, 0, 0, 0, arg ? arg : ""); }
static void so_kept_fd(void *ctx, const char *name, void *ref)
{
    int fd = ref && proc_self() == devwm_pid() ? proc_fd_install(ref) : -1;   /* the compositor's own fd table */
    if (fd < 0) { if (ref) proc_fd_unref(ref); klog(KLOG_WARN, "wm: kept fd \"%s\" not handed over", name); return; }
    sess_ev(ctx, WMS_KEPT_FD, 0, fd, 0, name);
}
static void so_assign(void *ctx, uint32_t top, const char *key, int restored) { sess_ev(ctx, WMS_ASSIGN, top, restored, 0, key); }
static void so_configure(void *ctx, uint32_t top, int cw, int ch) { sess_ev(ctx, WMS_CONFIGURE, top, cw, ch, 0); }
static void so_close(void *ctx, uint32_t top) { sess_ev(ctx, WMS_CLOSE, top, 0, 0, 0); }
static const struct sess_client_ops cl_ops = { so_prepare, so_open, so_kept_fd, so_assign, so_configure, so_close };

static struct sess_client *cl_sc(uint32_t i) { return i < WM_CL_MAX && cls[i].used ? cls[i].sc : 0; }

/* how many Wayland programs the compositor has (the updater asks
 * before it restarts dv-compositor: a restart drops their connections) */
int devwm_wl_listening(void) { return devwm_live() && wl_listening; }

/* every Wayland connection the compositor reports (WMQ_WLCOUNT: Firefox too,
 * which has no DeviOS session), or at least the session clients */
int devwm_wl_clients(void)
{
    int n = 0;
    if (!devwm_live()) return 0;
    for (int i = 0; i < WM_CL_MAX; i++) n += cls[i].used != 0;
    return (int)wl_count > n ? (int)wl_count : n;
}

static void cls_drop_all(void)
{
    for (int i = 0; i < WM_CL_MAX; i++)
        if (cls[i].used) { struct sess_client *sc = cls[i].sc; cls[i].used = 0; if (sc) sess_client_gone(sc); }
}

static int io_sess(struct wmio_sess *q)
{
    q->s[sizeof q->s - 1] = 0; q->t[sizeof q->t - 1] = 0; q->u[sizeof q->u - 1] = 0;
    struct sess_client *sc = q->op == WMI_IDENTIFY ? 0 : cl_sc(q->client);
    if (q->op != WMI_IDENTIFY && !sc) return -ENOENT;
    switch (q->op) {
    case WMI_IDENTIFY: {
        int i;
        for (i = 0; i < WM_CL_MAX && cls[i].used; i++) { }
        if (i == WM_CL_MAX) return -ENOSPC;
        cls[i].used = 1;
        cls[i].sc = sess_identify(q->a, q->s, &cl_ops, &cls[i]);
        if (!cls[i].sc) { cls[i].used = 0; return -EPERM; }
        return i;
    }
    case WMI_TOPLEVEL: {
        ui_window *win = 0;
        int cw = 0, ch = 0;
        int r = sess_toplevel(sc, q->top, q->s, &win, &cw, &ch);
        q->a = (int32_t)(uint32_t)(uintptr_t)win;
        q->b = cw; q->c = ch;
        return r;
    }
    case WMI_MAPPED: sess_toplevel_mapped(sc, q->top, (ui_window *)(uintptr_t)(uint32_t)q->a); return 0;
    case WMI_SHOWN: return sess_toplevel_shown(sc, q->top, 0, 0);
    case WMI_GONE: sess_toplevel_gone(sc, q->top); return 0;
    case WMI_READY: sess_ready(sc, (uint32_t)q->a); return 0;
    case WMI_KEEP_FD: {
        void *ref = q->a >= 0 ? proc_fd_ref(q->a) : 0;
        if (q->a >= 0 && !ref) return -EBADF;
        sess_keep_fd(sc, q->s, ref);
        return 0;
    }
    case WMI_NOTIFY: sess_notify(sc, q->s, q->t, q->u); return 0;
    case WMI_WIDGET: sess_widget(sc, q->s, q->t); return 0;
    case WMI_CLGONE: cls[q->client].used = 0; sess_client_gone(sc); return 0;
    }
    return -EINVAL;
}

/* ------------------------------------------------------------------ dv-shell's relay */
static int shell_state;
static uint32_t shell_proto;
void devwm_shell_state(int state, uint32_t proto)
{
    shell_state = state;
    shell_proto = proto;
    uint8_t b[8];
    wr32(b, (uint32_t)state);
    wr32(b + 4, proto);
    wm_ev_put(WME_SHELL, b, sizeof b);
}

void devwm_shell_req(uint32_t op, const void *p, uint32_t len, int buf)
{
    uint8_t h[4], t[4];
    wr32(h, op);
    if (len > 8192) return;
    uint8_t *m = kmalloc(4 + len + 4);
    if (!m) return;
    memcpy(m, h, 4);
    if (len) memcpy(m + 4, p, len);
    wr32(t, (uint32_t)buf);
    memcpy(m + 4 + len, t, 4);
    wm_ev_put(WME_SHREQ, m, 4 + len + (buf ? 4 : 0));
    kmfree(m);
}

/* ------------------------------------------------------------------ theme, wallpaper, suspend */
void devwm_theme(void) { wm_ev_put(WME_THEME, &ui_cur_theme, sizeof ui_cur_theme); }
static char wp_path[256];
void devwm_wallpaper(const char *path)
{
    strlcpy(wp_path, path ? path : "", sizeof wp_path);
    wm_ev_put(WME_WALLPAPER, wp_path, sizeof wp_path);
}
void devwm_suspend(int on)
{
    suspended = on;
    uint8_t b[4];
    wr32(b, (uint32_t)on);
    wm_ev_put(WME_SUSPEND, b, sizeof b);
}

/* ------------------------------------------------------------------ stats (wl stats, linux.c) */
static char stats[1024] = "wl: no compositor\n";
const char *devwm_stats(void) { return stats; }
/* linux.c's (weak) /proc stats: what dv-compositor last sent */
int wl_stats_text(char *b, int cap)
{
    if (cap <= 0) return 0;
    strlcpy(b, stats, (size_t)cap);
    return (int)strlen(b);
}

/* ------------------------------------------------------------------ autostart (wl.run, /etc/devios/wl-autostart) */
static int wl_started;
static char alog_line[200];
static int alog_n;
static char alog_name[32] = "wl";
static ssize_t alog_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    const char *p = buf;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\n' || alog_n == (int)sizeof alog_line - 1) {
            alog_line[alog_n] = 0;
            klog(KLOG_INFO, "app %s: %s", alog_name, alog_line);
            alog_n = 0;
            if (p[i] == '\n') continue;
        }
        alog_line[alog_n++] = p[i];
    }
    return (ssize_t)n;
}
static ssize_t alog_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)buf; (void)n; (void)off; (void)flags;
    return 0;
}
static const struct vfs_node_ops alog_ops = { .read = alog_read, .write = alog_write };

static void autostart(void)
{
    if (wl_started++) return;
    const char *v = kcmdline_get("wl.run");
    char buf[200];
    if (v && *v) strlcpy(buf, v, sizeof buf);
    else {
        void *d = 0;
        size_t n = 0;
        if (v || vfs_read_all("/etc/devios/wl-autostart", &d, &n, 1024) || !d) return;
        strlcpy(buf, d, sizeof buf);
        kmfree(d);
        char *nl = strchr(buf, '\n');
        if (nl) *nl = 0;
        if (!buf[0]) return;
    }
    char *s = buf;
    while (*s) {
        char *e = s;
        while (*e && *e != ',') e++;
        char sep = *e;
        *e = 0;
        char *argv[8];
        int argc = 0;
        char *q = s;
        while (q && argc < 7) {
            argv[argc++] = q;
            q = strchr(q, ':');
            if (q) *q++ = 0;
        }
        argv[argc] = 0;
        const char *base = strrchr(argv[0], '/');
        strlcpy(alog_name, base ? base + 1 : argv[0], sizeof alog_name);
        char *envp[] = { "XDG_RUNTIME_DIR=/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "HOME=/home/user",
                                "PATH=/usr/bin:/bin", "USER=user",
                                "QT_WAYLAND_DISABLE_WINDOWDECORATION=1", 0 };
        char cmd[240];
        int k = ksnprintf(cmd, sizeof cmd, "exec");
        for (int i = 0; i < argc && k < (int)sizeof cmd - 2; i++) k += ksnprintf(cmd + k, sizeof cmd - (size_t)k, " %s", argv[i]);
        char *shv[] = { "sh", "-c", cmd, 0 };
        int pid = proc_spawn_on_tty("/bin/sh", shv, envp, "/dev/wlapplog", "/");
        klog(KLOG_INFO, "wl: started %s pid %d", argv[0], pid);
        s = sep ? e + 1 : e;
    }
}

/* ------------------------------------------------------------------ requests */
static struct wm_act { uint32_t op; uint32_t len; uint8_t *p; } wm_acts[WM_NACT];
static int wm_nacts;

static void wm_act_queue(uint32_t op, const uint8_t *p, uint32_t len)
{
    if (wm_nacts >= WM_NACT) { klog(KLOG_WARN, "wm: too many requests queued: dropped %u", op); return; }
    uint8_t *c = len ? kmalloc(len) : 0;
    if (len && !c) return;
    if (len) memcpy(c, p, len);
    wm_acts[wm_nacts].op = op;
    wm_acts[wm_nacts].len = len;
    wm_acts[wm_nacts].p = c;
    wm_nacts++;
}

static void wm_act_run(uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case WMQ_LISTEN: wl_listening = 1; autostart(); break;
    case WMQ_LAUNCH: {
        if (len < 308) break;
        char id[48], arg[256];
        cpy_str(id, sizeof id, p, 48);
        cpy_str(arg, sizeof arg, p + 48, 256);
        ui_app_launch(id, rd32(p + 304) ? arg : 0);
        break;
    }
    case WMQ_OPEN: {
        if (len < 516) break;
        char s[512];
        cpy_str(s, sizeof s, p + 4, 512);
        if (rd32(p) == 1) ui_open_url(s);
        else ui_open_path(s);
        break;
    }
    case WMQ_NOTIFY: {
        if (len < 228) break;
        char t[64], b[160];
        cpy_str(t, sizeof t, p, 64);
        cpy_str(b, sizeof b, p + 64, 160);
        ui_notify(t, b, (int)rd32(p + 224));
        break;
    }
    case WMQ_THEME: {
        struct ui_theme t;
        if (len < sizeof t) break;
        memcpy(&t, p, sizeof t);
        t.wallpaper[sizeof t.wallpaper - 1] = 0;
        ui_theme_set(&t);
        break;
    }
    case WMQ_BUILD: wm_build_requested = 1; break;
    case WMQ_HOTKEY: {
        uint32_t k = len >= 4 ? rd32(p) : 0;
        ui_app_launch(k == 2 ? "editor" : k == 3 ? "settings" : "terminal", 0);
        break;
    }
    case WMQ_GHBTN: if (len >= 8) tok_fire((int)rd32(p), (int)rd32(p + 4)); break;
    }
}

static void send_hello(void)
{
    uint8_t b[16];
    wr32(b, (uint32_t)vga_w);
    wr32(b + 4, (uint32_t)vga_h);
    wr32(b + 8, (uint32_t)suspended);
    wr32(b + 12, (uint32_t)kdisp_live());
    wm_ev_put(WME_HELLO, b, sizeof b);
    devwm_theme();
    devwm_wallpaper(ui_cur_theme.wallpaper[0] ? ui_cur_theme.wallpaper : "/pictures/wallpaper.bmp");
    devshell_relay_resend();                        /* dv-shell's state, its layers */
    for (int i = 0; i < KW_MAX; i++) if (kws[i].used) kw_send_open(&kws[i], 0);   /* dvsession windows come back */
}

static void wm_rq_done(struct wmc *c)
{
    const uint8_t *p = c->pay;
    uint32_t len = c->len;
    if (c->op == WMQ_HELLO) {
        if (wm_cur && wm_cur != c && wm_cur->hello) { klog(KLOG_WARN, "wm: hello from pid %d refused (pid %d is the compositor)", c->pid, wm_cur->pid); return; }
        wm_cur = c;
        c->hello = 1;
        evn = 0;
        ev_dropped = 0;
        klog(KLOG_INFO, "wm: dv-compositor pid %d attached (protocol %u)", c->pid, len >= 4 ? rd32(p) : 0);
        send_hello();
        return;
    }
    if (c != wm_cur || !c->hello) return;
    switch (c->op) {
    case WMQ_LOG: {
        char t[256];
        cpy_str(t, sizeof t, p, len);
        klog(KLOG_INFO, "%s", t);
        break;
    }
    case WMQ_WINS: rq_wins(p, len); break;
    case WMQ_SHEV: if (len >= 4) devshell_event(rd32(p), p + 4, len - 4); break;
    case WMQ_KEV: rq_kev(p, len); break;
    case WMQ_STATS: cpy_str(stats, sizeof stats, p, len); break;
    case WMQ_KMAP: break;
    case WMQ_WLCOUNT: if (len >= 4) wl_count = rd32(p); break;
    default:
        if (c->op >= WMQ_LISTEN && c->op <= WMQ_HOTKEY) wm_act_queue(c->op, p, len);
        else klog(KLOG_WARN, "wm: unknown request %u", c->op);
    }
}

/* ------------------------------------------------------------------ the node */
static void detach(struct wmc *c, const char *why)
{
    if (c != wm_cur) return;
    if (desk_swap_now()) klog(KLOG_INFO, "wm: dv-compositor pid %d detached (%s): the planned swap of an update", c->pid, why);
    else klog(KLOG_WARN, "wm: dv-compositor pid %d detached (%s)", c->pid, why);
    wm_cur = 0;
    evn = 0;
    wl_count = 0;
    wl_listening = 0;
    cls_drop_all();
    for (int i = 0; i < WM_WIN_MAX; i++) if (mr[i].used && !kw_of(mr[i].h)) mfree(i);   /* its windows went with it */
    for (int i = 0; i < TOK_MAX; i++) toks[i].used = 0;
    focused_h = 0;
    for (int i = 0; i < wm_nacts; i++) kmfree(wm_acts[i].p);
    wm_nacts = 0;
    strlcpy(stats, "wl: no compositor\n", sizeof stats);
}

static void *wm_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    int pid = proc_self();
    if (pid <= 0) { *err = -EPERM; return 0; }
    struct wmc *c = kzalloc(sizeof *c);
    if (!c) { *err = -ENOMEM; return 0; }
    c->pay = kmalloc(WM_PAY_MAX);
    if (!c->pay) { kmfree(c); *err = -ENOMEM; return 0; }
    c->pid = pid;
    if (!evq) evq = kmalloc(WM_EVQ);
    return c;
}

static void wm_close(void *ctx)
{
    struct wmc *c = ctx;
    if (!c) return;
    detach(c, "closed");
    waitq_wake_all(&c->q);
    kmfree(c->pay);
    kmfree(c);
}

static ssize_t wm_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct wmc *c = ctx;
    const uint8_t *b = buf;
    size_t i = 0;
    while (i < n) {
        if (c->hn < 8) {
            c->hdr[c->hn++] = b[i++];
            if (c->hn == 8) {
                c->op = rd32(c->hdr);
                c->len = rd32(c->hdr + 4);
                c->got = 0;
                if (c->len > WM_PAY_MAX) {
                    klog(KLOG_WARN, "wm: request %u too long (%u)", c->op, c->len);
                    c->hn = 0;
                    return -EINVAL;
                }
                if (!c->len) { c->hn = 0; wm_rq_done(c); }
            }
            continue;
        }
        uint32_t want = c->len - c->got;
        uint32_t take = (uint32_t)(n - i) < want ? (uint32_t)(n - i) : want;
        memcpy(c->pay + c->got, b + i, take);
        c->got += take;
        i += take;
        if (c->got == c->len) { c->hn = 0; wm_rq_done(c); }      /* taken before it runs: after a crash in it the next call starts anew */
    }
    return (ssize_t)n;
}

static ssize_t wm_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct wmc *c = ctx;
    if (c != wm_cur) return -EAGAIN;
    if (!evn) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int r = proc_block(&c->q, 250);
        if (r == -EINTR) return -EINTR;
        if (c != wm_cur || !evn) return -EAGAIN;
    }
    uint32_t k = 0;
    while (k < evn) {
        uint32_t l = 8 + rd32(evq + k + 4);
        if (k + l > n) break;
        k += l;
    }
    if (!k) return -EINVAL;
    memcpy(buf, evq, k);
    memmove(evq, evq + k, evn - k);
    evn -= k;
    if (!evn) ev_dropped = 0;
    return (ssize_t)k;
}

static int wm_poll(void *ctx)
{
    struct wmc *c = ctx;
    return VFS_POLLOUT | (c == wm_cur && evn ? VFS_POLLIN : 0);
}

static int wm_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct wmc *c = ctx;
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        int id = (int)(m->off >> WM_BUF_SHIFT);
        uint64_t n = (m->len + 4095) >> 12;
        if (c != wm_cur || (m->off & ((1ull << WM_BUF_SHIFT) - 1))) { m->err = -ENXIO; return 0; }
        m->err = devwm_buf_list(id, n, &m->pages);       /* desk-scatter: the buffer's frames, not a run */
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (c != wm_cur) return -EPERM;
    switch (li->req) {
    case WMIO_BUF: {
        struct wmio_buf q;
        if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
        if (q.kind != 1) return -EINVAL;
        int id = devshell_deco_buf((int)q.idx, q.bytes);
        if (id < 0) return id;
        q.id = (uint32_t)id;
        return ucopy_out(li->mm, li->arg, &q, sizeof q, 1) ? -EFAULT : 0;
    }
    case WMIO_SESS: {
        struct wmio_sess q;
        if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
        int r = io_sess(&q);
        if (ucopy_out(li->mm, li->arg, &q, sizeof q, 1)) return -EFAULT;
        return r;
    }
    }
    return -ENOTTY;
}

static const struct vfs_node_ops wm_ops = { .read = wm_read, .write = wm_write, .ioctl = wm_ioctl, .poll = wm_poll,
                                            .close = wm_close, .open_priv = wm_open };

void devwm_tick(void)
{
    while (wm_nacts) {
        struct wm_act a = wm_acts[0];
        for (int i = 1; i < wm_nacts; i++) wm_acts[i - 1] = wm_acts[i];
        wm_nacts--;
        wm_act_run(a.op, a.p, a.len);
        kmfree(a.p);
    }
    if (wm_cur) {
        int st;
        if (!proc_alive(wm_cur->pid) || proc_exit_status(wm_cur->pid, &st) == 1) detach(wm_cur, "process ended");
    }
}

void devwm_init(void)
{
    vfs_synth_node("/dev/wm", S_IFCHR | 0666, (10u << 8) | 201, &wm_ops, 0);
    vfs_synth_node("/dev/wlapplog", S_IFCHR | 0666, (1 << 8) | 250, &alog_ops, 0);
}

/* ------------------------------------------------------------------ the compositor's windows, for session.c and devshell.c
 * these were rescue.c's, which also had the kernel's own windows; the core has
 * none now, so every handle is a compositor window (the mirror above) and every call a window op. */
struct ui_window *wm_win(ui_window *h) { return h ? devwm_win((uint32_t)(uintptr_t)h) : 0; }
ui_window *wm_handle(struct ui_window *w) { return w ? (ui_window *)(uintptr_t)devwm_handle(w) : 0; }
struct ui_window *wm_focused(void) { return devwm_live() ? devwm_focused() : 0; }
struct ui_window *wm_win_by_index(int k) { return devwm_live() ? devwm_win_by_index(k) : 0; }
int wm_z_index(struct ui_window *w) { return devwm_z(w); }
int wm_content_top(struct ui_window *w) { return devwm_top(w); }
int wm_screen_w(void) { return vga_w; }
int wm_work_h(void) { return vga_h; }
int wm_anim_ms(int ms) { return ui_cur_theme.animations ? ms * ui_anim_scale : 0; }

void ui_window_size(ui_window *h, int *cw, int *ch)
{
    struct ui_window *w = wm_win(h);
    if (cw) *cw = w ? w->cw : 0;
    if (ch) *ch = w ? w->ch : 0;
}
static void wop(ui_window *h, uint32_t op, int a, int b)
{
    if (h) devwm_wop((uint32_t)(uintptr_t)h, op, a, b, 0, 0, 0, 0, 0, 0, 0);
}
void ui_window_close(ui_window *h) { wop(h, WMW_CLOSE, 0, 0); }
void ui_window_focus(ui_window *h) { wop(h, WMW_FOCUS, 0, 0); }
void ui_window_maximize(ui_window *h, int on) { wop(h, WMW_MAXIMIZE, on, 0); }
void ui_window_move(ui_window *h, int x, int y) { wop(h, WMW_MOVE, x, y); }
void ui_window_resize(ui_window *h, int cw, int ch) { wop(h, WMW_RESIZE, cw, ch); }

int wm_ghost_begin(ui_window *h, int kind)
{
    if (!h || !devwm_win((uint32_t)(uintptr_t)h)) return -EINVAL;
    wop(h, WMW_GHOST, kind, 0);
    return 0;
}
int wm_ghost_kind(ui_window *h) { return h ? devwm_ghost_kind((uint32_t)(uintptr_t)h) : 0; }
