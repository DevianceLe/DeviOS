/* ui_clip.c -- ui_clipboard_set/get for the toolkit's Wayland programs : text copied here can be pasted
 * in Firefox, the Editor, the Terminal and every other window, and the other way round.
 *
 * Built with -DUI_CLIP_SHARED, which leaves out ui_dialog.c's own pair.  The text copied here is kept in this
 * program; the compositor tells the others that it is there, and each reader gets it through a pipe.  So what was
 * copied is gone when the program that copied it ends.
 *
 * Reading waits for the other program: at most WAIT_MS for the next piece, READ_MS in all, then nothing is pasted.
 * Text only, at most CLIP_MAX bytes each way; a longer copy stays inside this program.  What is copied is never
 * logged.  UI thread only (or with ui_lock held), like the rest of the toolkit. */
#include "klib.h"
#include "debug.h"
#include "ui.h"
#include "dvsys.h"
#include "dvwl_protocols.h"
#include "ui_clip.h"

#define CLIP_MAX (4 << 20)
#define WAIT_MS  1500
#define READ_MS  5000
#define NSEND    4

static const char *const mimes[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", 0 };      /* the best first */

/* what another program offers; kept as its object's data */
struct offer { struct dvwl_obj *o; int rank; char mime[32]; };

static char *clip;                               /* copied here */
static size_t clip_n;
static struct dvwl_conn *C;
static const struct ui_clip_ops wl_ops = { WL_DATA_DEVICE_SET_SELECTION, WL_DATA_DEVICE_EV_SELECTION, WL_DATA_SOURCE_EV_SEND,
                                          WL_DATA_SOURCE_EV_CANCELLED, WL_DATA_OFFER_RECEIVE, WL_DATA_OFFER_DESTROY };
static const struct ui_clip_ops *P = &wl_ops;
static struct dvwl_obj *g_mgr, *g_dev;
static struct dvwl_obj *mine;                    /* our source, while the clipboard is ours */
static struct offer *cur, *pend;                 /* the clipboard's offer, and the newest one announced */
static char *got;                                /* cur's text, once read */
static size_t got_n;
static const uint32_t *last_serial;
static int (*watch_fd)(int, int, void (*)(int, int, void *), void *);
static void (*unwatch_fd)(int);

static struct send { int fd; char *t; size_t n, off; uint32_t age; } sends[NSEND];      /* t: in use */
static uint32_t send_age;

/* ------------------------------------------------------------ giving */
static void send_end(struct send *s)
{
    unwatch_fd(s->fd);
    dv_close(s->fd);
    kmfree(s->t);
    s->t = 0;
}

/* as much as the pipe takes now.  A reader that went away must not end this program: SIGPIPE is off meanwhile */
static void send_more(struct send *s)
{
    uint64_t off[4] = { 1, 0, 0, 0 }, was[4] = { 0, 0, 0, 0 };
    long r = 0;
    dv_syscall(13, 13, (long)off, (long)was, 8, 0, 0);
    while (s->off < s->n) {
        r = dv_write(s->fd, s->t + s->off, s->n - s->off);
        if (r == -EINTR) continue;
        if (r <= 0) break;
        s->off += (size_t)r;
    }
    dv_syscall(13, 13, (long)was, 0, 8, 0, 0);
    if (s->off < s->n && r == -EAGAIN) return;
    send_end(s);
}

static void send_ready(int fd, int revents, void *arg)
{
    struct send *s = arg;
    if (!s->t || s->fd != fd) return;
    if (revents & (DV_POLLERR | DV_POLLNVAL)) send_end(s);
    else send_more(s);
}

static void send_start(int fd)
{
    struct send *s = &sends[0];
    for (int i = 0; i < NSEND; i++) {
        if (!sends[i].t) { s = &sends[i]; break; }
        if (sends[i].age < s->age) s = &sends[i];
    }
    if (s->t) send_end(s);                       /* all busy: the oldest reader has stopped reading */
    char *t = kmalloc(clip_n);
    if (!t) { dv_close(fd); return; }
    memcpy(t, clip, clip_n);
    dv_fcntl(fd, DV_F_SETFL, DV_O_WRONLY | DV_O_NONBLOCK);
    s->fd = fd; s->t = t; s->n = clip_n; s->off = 0; s->age = ++send_age;
    send_more(s);
    if (s->t && watch_fd(fd, DV_POLLOUT, send_ready, s)) send_end(s);
}

static void source_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op == P->ev_send) {
        if (a[1].h < 0) return;
        if (o == mine && clip_n) send_start(a[1].h);
        else dv_close(a[1].h);
    } else if (op == P->ev_cancelled) {          /* somebody else copied something */
        if (o == mine) mine = 0;
        dvwl_send(o, WL_DATA_SOURCE_DESTROY);
        dvwl_forget(o);
    }
}

/* ------------------------------------------------------------ taking */
static void offer_drop(struct offer **p)
{
    struct offer *f = *p;
    *p = 0;
    if (!f) return;
    if (f == cur) cur = 0;
    if (f == pend) pend = 0;
    dvwl_send(f->o, P->offer_destroy);
    dvwl_forget(f->o);
    kmfree(f);
}

static void got_drop(void) { kmfree(got); got = 0; got_n = 0; }

static void offer_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct offer *f = data;
    (void)o;
    if (op != WL_DATA_OFFER_EV_OFFER || !a[0].s) return;
    for (int i = 0; mimes[i] && i < f->rank; i++)
        if (!strcasecmp(a[0].s, mimes[i])) { f->rank = i; strlcpy(f->mime, a[0].s, sizeof f->mime); }
}

static void device_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    if (op == WL_DATA_DEVICE_EV_DATA_OFFER) {
        if (pend) offer_drop(&pend);
        if (!a[0].n || !(pend = kzalloc(sizeof *pend))) return;
        pend->o = a[0].n;
        pend->rank = 99;
        dvwl_set_dispatch(a[0].n, offer_ev, pend);
    } else if (op == P->ev_selection) {
        if (cur) offer_drop(&cur);
        got_drop();
        if (a[0].o && pend && pend->o == a[0].o) { cur = pend; pend = 0; }
    }
}

/* cur's text into got */
static void offer_read(void)
{
    int p[2];
    if (got || cur->rank == 99 || dv_pipe2(p, DV_O_CLOEXEC) < 0) return;
    dv_fcntl(p[0], DV_F_SETFL, DV_O_NONBLOCK);
    dvwl_send(cur->o, P->receive, cur->mime, p[1]);
    dv_close(p[1]);
    uint64_t end = dv_mono_ns() / 1000000 + READ_MS;
    struct dv_pollfd w = { .fd = dvwl_fd(C), .events = DV_POLLOUT };
    int r;
    while ((r = dvwl_flush(C)) == -EAGAIN && dv_mono_ns() / 1000000 < end) dv_poll(&w, 1, 100);
    size_t n = 0, cap = 65536;
    char *b = r ? 0 : kmalloc(cap + 1);
    const char *why = b ? 0 : "no memory or no connection";
    while (b && !why) {
        if (n == cap) {
            char *q = cap >= CLIP_MAX ? 0 : krealloc(b, cap * 2 + 1);
            if (!q) { why = "it is too long"; break; }
            b = q;
            cap *= 2;
        }
        long k = dv_read(p[0], b + n, cap - n);
        if (!k) break;
        if (k > 0) { n += (size_t)k; continue; }
        if (k == -EINTR) continue;
        w.fd = p[0]; w.events = DV_POLLIN; w.revents = 0;
        if (k != -EAGAIN || dv_mono_ns() / 1000000 >= end || dv_poll(&w, 1, WAIT_MS) <= 0) why = "the program that copied it does not answer";
    }
    dv_close(p[0]);
    if (why) {
        klog(KLOG_WARN, "ui: nothing pasted: %s", why);
        kmfree(b);
        return;
    }
    size_t m = 0;                                /* other systems' line ends, and bytes that are no text */
    for (size_t i = 0; i < n; i++) if (b[i] && !(b[i] == '\r' && i + 1 < n && b[i + 1] == '\n')) b[m++] = b[i];
    b[m] = 0;
    got = b;
    got_n = m;
}

/* ------------------------------------------------------------ the toolkit's calls */
int ui_clipboard_set(const char *utf8, size_t n)
{
    char *c = kmalloc(n + 1);
    if (!c) return -ENOMEM;
    memcpy(c, utf8, n);
    c[n] = 0;
    kmfree(clip);
    clip = c;
    clip_n = n;
    if (!g_dev) return 0;
    if (cur) offer_drop(&cur);
    got_drop();
    mine = n && n <= CLIP_MAX ? dvwl_send(g_mgr, WL_DATA_DEVICE_MANAGER_CREATE_DATA_SOURCE) : 0;
    if (mine) {
        dvwl_set_dispatch(mine, source_ev, 0);
        for (int i = 0; mimes[i]; i++) dvwl_send(mine, WL_DATA_SOURCE_OFFER, mimes[i]);
    }
    dvwl_send(g_dev, P->set_selection, mine, last_serial ? *last_serial : 0u);   /* the source before this one is told */
    dvwl_flush(C);
    return 0;
}

int ui_clipboard_get(char *buf, size_t cap)
{
    const char *t = clip;
    size_t n = clip_n;
    if (!mine && cur) { offer_read(); t = got; n = got_n; }
    if (cap) {
        size_t m = n < cap - 1 ? n : cap - 1;
        if (t) memcpy(buf, t, m);
        buf[t ? m : 0] = 0;
    }
    return (int)n;
}

int ui_clip_has_text(void) { return !mine && cur ? cur->rank != 99 : clip_n > 0; }

void ui_clip_stop(void)
{
    kmfree(cur);
    kmfree(pend);
    cur = pend = 0;
    got_drop();
    mine = g_dev = g_mgr = 0;
    C = 0;
}

void ui_clip_start(struct dvwl_conn *c, struct dvwl_obj *mgr, struct dvwl_obj *seat, const struct ui_clip_ops *ops,
                   const uint32_t *serial,
                   int (*watch)(int fd, int events, void (*cb)(int fd, int revents, void *arg), void *arg),
                   void (*unwatch)(int fd))
{
    if (!c || !mgr || !seat) return;
    C = c;
    g_mgr = mgr;
    P = ops ? ops : &wl_ops;
    last_serial = serial;
    watch_fd = watch;
    unwatch_fd = unwatch;
    g_dev = dvwl_send(mgr, WL_DATA_DEVICE_MANAGER_GET_DATA_DEVICE, seat);
    dvwl_set_dispatch(g_dev, device_ev, 0);
}
