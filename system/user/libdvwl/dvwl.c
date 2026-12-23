/* dvwl.c -- libdvwl: the Wayland wire protocol, the object map and fd passing
 * .  dvwl.h documents the interface.
 *
 * Wire format (Wayland): each message is the object id (u32), then
 * (size << 16 | opcode) (u32), then the arguments, every one 32-bit aligned:
 * int/uint/fixed 4 bytes; string = length with its NUL (u32, 0 = null), the
 * bytes, padding; object and new_id = an id; array = length, bytes, padding;
 * fd = nothing in the bytes, the descriptor travels in SCM_RIGHTS ancillary
 * data, in order.  Client ids count up from 2 (1 is wl_display); server ids
 * start at 0xFF000000.  An id comes back for reuse with wl_display.delete_id. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "dvsys.h"
#include "dvwl.h"
#include "dvwl_protocols.h"

#define IN_CAP   32768
#define OUT_CAP  8192
#define MAX_FDS  28
#define MAX_ARGS 24
#define SERVER_ID 0xFF000000u

struct dvwl_conn {
    int fd;
    int err;
    uint8_t in[IN_CAP];
    size_t in_len;
    int in_fds[128];
    int nin_fds;
    uint8_t out[OUT_CAP];
    size_t out_len;
    int out_fds[MAX_FDS];
    int nout_fds;
    struct dvwl_obj **cobj;          /* client ids: cobj[id] */
    uint32_t ncobj;
    struct dvwl_obj **sobj;          /* server ids: sobj[id - SERVER_ID] */
    uint32_t nsobj;
    uint32_t *free_ids;
    uint32_t nfree, capfree;
    struct dvwl_obj display;
    int debug;
};

/* ------------------------------------------------------------ the object map */
static int map_put(struct dvwl_conn *c, uint32_t id, struct dvwl_obj *o)
{
    struct dvwl_obj ***tab = id >= SERVER_ID ? &c->sobj : &c->cobj;
    uint32_t *n = id >= SERVER_ID ? &c->nsobj : &c->ncobj;
    uint32_t k = id >= SERVER_ID ? id - SERVER_ID : id;
    if (k >= *n) {
        uint32_t nn = *n ? *n : 64;
        while (nn <= k) nn *= 2;
        struct dvwl_obj **t = krealloc(*tab, nn * sizeof *t);
        if (!t) return -ENOMEM;
        memset(t + *n, 0, (nn - *n) * sizeof *t);
        *tab = t;
        *n = nn;
    }
    (*tab)[k] = o;
    return 0;
}

static struct dvwl_obj *map_get(struct dvwl_conn *c, uint32_t id)
{
    if (id >= SERVER_ID) { uint32_t k = id - SERVER_ID; return k < c->nsobj ? c->sobj[k] : 0; }
    return id < c->ncobj ? c->cobj[id] : 0;
}

static uint32_t new_client_id(struct dvwl_conn *c)
{
    if (c->nfree) return c->free_ids[--c->nfree];
    uint32_t id = 2;
    while (id < c->ncobj && c->cobj[id]) id++;
    return id;
}

static void id_release(struct dvwl_conn *c, uint32_t id)
{
    struct dvwl_obj *o = map_get(c, id);
    map_put(c, id, 0);
    if (o && o != &c->display) kmfree(o);
    if (id >= SERVER_ID || id < 2) return;
    if (c->nfree == c->capfree) {
        uint32_t nc = c->capfree ? c->capfree * 2 : 64;
        uint32_t *f = krealloc(c->free_ids, nc * sizeof *f);
        if (!f) return;
        c->free_ids = f;
        c->capfree = nc;
    }
    c->free_ids[c->nfree++] = id;
}

static struct dvwl_obj *obj_new(struct dvwl_conn *c, uint32_t id, const struct dvwl_interface *iface, uint32_t version)
{
    struct dvwl_obj *o = kzalloc(sizeof *o);
    if (!o) return 0;
    o->c = c;
    o->id = id;
    o->iface = iface;
    o->version = version;
    if (map_put(c, id, o)) { kmfree(o); return 0; }
    return o;
}

void dvwl_set_dispatch(struct dvwl_obj *o, dvwl_dispatch_fn fn, void *data)
{
    if (!o) return;
    o->fn = fn;
    o->data = data;
}

void dvwl_forget(struct dvwl_obj *o)
{
    if (!o || o == &o->c->display) return;
    int deleted = o->dead == 2;            /* delete_id came already */
    o->dead = 1;
    o->fn = 0;
    o->data = 0;
    /* the memory and the id stay until the compositor's delete_id; a server
     * id never gets one, so it goes now */
    if (o->id >= SERVER_ID || deleted) id_release(o->c, o->id);
}

/* ------------------------------------------------------------ connecting */
static void display_dispatch(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a);

struct dvwl_conn *dvwl_connect(const char *name, int *err)
{
    struct dv_sockaddr_un sa;
    const char *dir = dv_getenv("XDG_RUNTIME_DIR");
    if (!name) name = dv_getenv("WAYLAND_DISPLAY");
    if (!name || !*name) name = "wayland-0";
    if (!dir || !*dir) dir = "/run/user/0";
    memset(&sa, 0, sizeof sa);
    sa.family = DV_AF_UNIX;
    int n = name[0] == '/' ? ksnprintf(sa.path, sizeof sa.path, "%s", name)
                           : ksnprintf(sa.path, sizeof sa.path, "%s/%s", dir, name);
    if (n >= (int)sizeof sa.path) { if (err) *err = -ENAMETOOLONG; return 0; }
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) { if (err) *err = fd; return 0; }
    int e = dv_connect(fd, &sa, (uint32_t)(2 + strlen(sa.path) + 1));
    if (e < 0) { dv_close(fd); if (err) *err = e; return 0; }
    struct dvwl_conn *c = kzalloc(sizeof *c);
    if (!c) { dv_close(fd); if (err) *err = -ENOMEM; return 0; }
    c->fd = fd;
    c->display.c = c;
    c->display.id = 1;
    c->display.iface = &dvwl_iface_wl_display;
    c->display.version = 1;
    c->display.fn = display_dispatch;
    map_put(c, 1, &c->display);
    const char *dbg = dv_getenv("DVWL_DEBUG");
    c->debug = dbg && *dbg && *dbg != '0';
    if (err) *err = 0;
    return c;
}

void dvwl_disconnect(struct dvwl_conn *c)
{
    if (!c) return;
    dv_close(c->fd);
    for (int i = 0; i < c->nin_fds; i++) dv_close(c->in_fds[i]);
    for (int i = 0; i < c->nout_fds; i++) dv_close(c->out_fds[i]);
    for (uint32_t i = 2; i < c->ncobj; i++) kmfree(c->cobj[i]);
    for (uint32_t i = 0; i < c->nsobj; i++) kmfree(c->sobj[i]);
    kmfree(c->cobj);
    kmfree(c->sobj);
    kmfree(c->free_ids);
    kmfree(c);
}

int dvwl_fd(struct dvwl_conn *c) { return c->fd; }
struct dvwl_obj *dvwl_display(struct dvwl_conn *c) { return &c->display; }
int dvwl_error(struct dvwl_conn *c) { return c->err; }

static void fail(struct dvwl_conn *c, int e)
{
    if (!c->err) c->err = e;
}

/* ------------------------------------------------------------ sending */
int dvwl_flush(struct dvwl_conn *c)
{
    while (c->out_len || c->nout_fds) {
        struct dv_iovec iov;
        struct dv_msghdr m;
        uint64_t ctl[(16 + MAX_FDS * 4 + 7) / 8];
        memset(&m, 0, sizeof m);
        iov.base = c->out;
        iov.len = c->out_len;
        m.iov = &iov;
        m.iovlen = 1;
        if (c->nout_fds) {
            struct dv_cmsghdr *h = (struct dv_cmsghdr *)ctl;
            h->len = 16 + (size_t)c->nout_fds * 4;
            h->level = DV_SOL_SOCKET;
            h->type = DV_SCM_RIGHTS;
            memcpy((char *)ctl + 16, c->out_fds, (size_t)c->nout_fds * 4);
            m.control = ctl;
            m.controllen = (16 + (size_t)c->nout_fds * 4 + 7) & ~(size_t)7;
        }
        long r = dv_sendmsg(c->fd, &m, DV_MSG_DONTWAIT | DV_MSG_NOSIGNAL);
        if (r == -EINTR) continue;
        if (r < 0) {
            if (r != -EAGAIN) fail(c, (int)r);
            return (int)r;
        }
        for (int i = 0; i < c->nout_fds; i++) dv_close(c->out_fds[i]);
        c->nout_fds = 0;
        if ((size_t)r < c->out_len) memmove(c->out, c->out + r, c->out_len - (size_t)r);
        c->out_len -= (size_t)r;
    }
    return 0;
}

/* room for n more bytes and f more fds: flush (blocking if it must) */
static int need_room(struct dvwl_conn *c, size_t n, int f)
{
    while (c->out_len + n > OUT_CAP || c->nout_fds + f > MAX_FDS) {
        int r = dvwl_flush(c);
        if (r == -EAGAIN) {
            struct dv_pollfd p = { c->fd, DV_POLLOUT, 0 };
            dv_poll(&p, 1, 1000);
            continue;
        }
        if (r < 0) return r;
    }
    return 0;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void log_msg(struct dvwl_conn *c, const char *dir, struct dvwl_obj *o, const struct dvwl_msg *m,
                    const union dvwl_arg *a, int na)
{
    char b[600];
    int n = ksnprintf(b, sizeof b, "dvwl: %s %s@%u.%s(", dir, o->iface->name, o->id, m->name);
    const char *s = m->sig;
    for (int k = 0; k < na && n < (int)sizeof b - 40; s++) {
        if (*s == '?') continue;
        if (k) n += ksnprintf(b + n, sizeof b - (size_t)n, ", ");
        switch (*s) {
        case 'i': n += ksnprintf(b + n, sizeof b - (size_t)n, "%d", a[k].i); break;
        case 'u': n += ksnprintf(b + n, sizeof b - (size_t)n, "%u", a[k].u); break;
        case 'f': n += ksnprintf(b + n, sizeof b - (size_t)n, "%d/256", a[k].f); break;
        case 's': n += ksnprintf(b + n, sizeof b - (size_t)n, "\"%.60s\"", a[k].s ? a[k].s : "(null)"); break;
        case 'o': n += ksnprintf(b + n, sizeof b - (size_t)n, "%s@%u", a[k].o ? a[k].o->iface->name : "nil",
                                 a[k].o ? a[k].o->id : 0); break;
        case 'n': n += ksnprintf(b + n, sizeof b - (size_t)n, "new %s@%u", a[k].n ? a[k].n->iface->name : "?",
                                 a[k].n ? a[k].n->id : 0); break;
        case 'a': n += ksnprintf(b + n, sizeof b - (size_t)n, "array[%u]", a[k].a.size); break;
        case 'h': n += ksnprintf(b + n, sizeof b - (size_t)n, "fd %d", a[k].h); break;
        }
        k++;
    }
    if (n < (int)sizeof b - 2) ksnprintf(b + n, sizeof b - (size_t)n, ")");
    (void)c;
    klog(KLOG_DEBUG, "%s", b);
}

struct dvwl_obj *dvwl_send(struct dvwl_obj *o, uint32_t opcode, ...)
{
    if (!o || o->dead) return 0;
    struct dvwl_conn *c = o->c;
    if (c->err) return 0;
    if (opcode >= (uint32_t)o->iface->nreq) { klog(KLOG_ERR, "dvwl: %s has no request %u", o->iface->name, opcode); return 0; }
    const struct dvwl_msg *m = &o->iface->req[opcode];
    uint8_t body[4096];
    size_t len = 8;
    int fds[MAX_FDS], nfds = 0;
    union dvwl_arg logged[MAX_ARGS];
    int na = 0;
    struct dvwl_obj *made = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, opcode);
    const char *s = m->sig;
    int k = 0;                                      /* argument index (types[k]) */
    for (; *s; s++) {
        if (*s == '?') continue;
        if (len + 8 > sizeof body) break;
        const struct dvwl_interface *ty = m->types ? m->types[k] : 0;
        if (*s == 's' && s[1] == 'u' && s[2] == 'n' && (!m->types || !m->types[k + 2])) {
            /* bind: interface, version, new id */
            const struct dvwl_interface *bi = __builtin_va_arg(ap, const struct dvwl_interface *);
            uint32_t ver = __builtin_va_arg(ap, uint32_t);
            size_t l = strlen(bi->name) + 1;
            put32(body + len, (uint32_t)l);
            memcpy(body + len + 4, bi->name, l);
            len += 4 + ((l + 3) & ~(size_t)3);
            put32(body + len, ver);
            len += 4;
            made = obj_new(c, new_client_id(c), bi, ver);
            put32(body + len, made ? made->id : 0);
            len += 4;
            if (na < MAX_ARGS - 2) { logged[na++].s = bi->name; logged[na++].u = ver; logged[na++].n = made; }
            s += 2;
            k += 3;
            continue;
        }
        switch (*s) {
        case 'i': case 'u': case 'f': {
            uint32_t v = __builtin_va_arg(ap, uint32_t);
            put32(body + len, v);
            len += 4;
            if (na < MAX_ARGS) logged[na++].u = v;
            break;
        }
        case 's': {
            const char *str = __builtin_va_arg(ap, const char *);
            if (!str) { put32(body + len, 0); len += 4; }
            else {
                size_t l = strlen(str) + 1;
                if (len + 4 + l + 3 > sizeof body) { l = 0; }
                put32(body + len, (uint32_t)l);
                memcpy(body + len + 4, str, l);
                memset(body + len + 4 + l, 0, ((l + 3) & ~(size_t)3) - l);
                len += 4 + ((l + 3) & ~(size_t)3);
            }
            if (na < MAX_ARGS) logged[na++].s = str;
            break;
        }
        case 'o': {
            struct dvwl_obj *x = __builtin_va_arg(ap, struct dvwl_obj *);
            put32(body + len, x ? x->id : 0);
            len += 4;
            if (na < MAX_ARGS) logged[na++].o = x;
            break;
        }
        case 'n':
            made = obj_new(c, new_client_id(c), ty, o->version);
            put32(body + len, made ? made->id : 0);
            len += 4;
            if (na < MAX_ARGS) logged[na++].n = made;
            break;
        case 'a': {
            const struct dvwl_array *arr = __builtin_va_arg(ap, const struct dvwl_array *);
            uint32_t l = arr ? arr->size : 0;
            if (len + 4 + l + 3 > sizeof body) l = 0;
            put32(body + len, l);
            if (l) memcpy(body + len + 4, arr->data, l);
            memset(body + len + 4 + l, 0, ((l + 3) & ~3u) - l);
            len += 4 + ((l + 3) & ~3u);
            if (na < MAX_ARGS) { logged[na].a.size = l; logged[na].a.data = 0; na++; }
            break;
        }
        case 'h': {
            int fd = __builtin_va_arg(ap, int);
            int d = dv_fcntl(fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
            if (d >= 0 && nfds < MAX_FDS) fds[nfds++] = d;
            else klog(KLOG_ERR, "dvwl: cannot pass fd %d (%d)", fd, d);
            if (na < MAX_ARGS) logged[na++].h = fd;
            break;
        }
        }
        k++;
    }
    __builtin_va_end(ap);
    put32(body, o->id);
    put32(body + 4, (uint32_t)(len << 16 | (opcode & 0xFFFF)));
    if (c->debug) log_msg(c, "->", o, m, logged, na);
    if (need_room(c, len, nfds)) { for (int i = 0; i < nfds; i++) dv_close(fds[i]); return made; }
    memcpy(c->out + c->out_len, body, len);
    c->out_len += len;
    for (int i = 0; i < nfds; i++) c->out_fds[c->nout_fds++] = fds[i];
    return made;
}

/* ------------------------------------------------------------ receiving */
int dvwl_read(struct dvwl_conn *c)
{
    if (c->err) return c->err;
    if (c->in_len >= IN_CAP) return -ENOBUFS;
    struct dv_iovec iov;
    struct dv_msghdr m;
    uint64_t ctl[64];
    memset(&m, 0, sizeof m);
    iov.base = c->in + c->in_len;
    iov.len = IN_CAP - c->in_len;
    m.iov = &iov;
    m.iovlen = 1;
    m.control = ctl;
    m.controllen = sizeof ctl;
    long r;
    do r = dv_recvmsg(c->fd, &m, DV_MSG_DONTWAIT | DV_MSG_CMSG_CLOEXEC);
    while (r == -EINTR);
    if (r < 0) {
        if (r != -EAGAIN) fail(c, (int)r);
        return (int)r;
    }
    /* the descriptors that came with it, in order */
    size_t off = 0;
    while (m.controllen >= 16 && off + 16 <= m.controllen) {
        struct dv_cmsghdr *h = (struct dv_cmsghdr *)((char *)ctl + off);
        if (h->len < 16 || off + h->len > m.controllen) break;
        if (h->level == DV_SOL_SOCKET && h->type == DV_SCM_RIGHTS) {
            int nf = (int)((h->len - 16) / 4);
            for (int i = 0; i < nf; i++) {
                int fd;
                memcpy(&fd, (char *)h + 16 + i * 4, 4);
                if (c->nin_fds < (int)(sizeof c->in_fds / sizeof c->in_fds[0])) c->in_fds[c->nin_fds++] = fd;
                else dv_close(fd);
            }
        }
        off += (h->len + 7) & ~(size_t)7;
    }
    if (r == 0) { fail(c, -EPIPE); return 0; }
    c->in_len += (size_t)r;
    return (int)r;
}

static int take_fd(struct dvwl_conn *c)
{
    if (!c->nin_fds) return -1;
    int fd = c->in_fds[0];
    memmove(c->in_fds, c->in_fds + 1, (size_t)(c->nin_fds - 1) * sizeof c->in_fds[0]);
    c->nin_fds--;
    return fd;
}

static void display_dispatch(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct dvwl_conn *c = o->c;
    (void)data;
    if (op == WL_DISPLAY_EV_ERROR) {
        klog(KLOG_ERR, "dvwl: protocol error on %s@%u: code %u: %s", a[0].o ? a[0].o->iface->name : "?",
             a[0].o ? a[0].o->id : 0, a[1].u, a[2].s ? a[2].s : "");
        fail(c, -EPROTO);
    } else if (op == WL_DISPLAY_EV_DELETE_ID) {
        struct dvwl_obj *x = map_get(c, a[0].u);
        if (x && !x->dead) { x->dead = 2; return; }   /* the app still holds it: freed at dvwl_forget */
        id_release(c, a[0].u);
    }
}

/* one complete message at c->in + off (size bytes): decode and dispatch */
static int dispatch_one(struct dvwl_conn *c, const uint8_t *p, uint32_t size)
{
    uint32_t id = get32(p), op = get32(p + 4) & 0xFFFF;
    struct dvwl_obj *o = map_get(c, id);
    if (!o) {
        klog(KLOG_WARN, "dvwl: event %u for unknown object %u", op, id);
        return 0;           /* its fds, if any, stay queued: cannot know them; rare */
    }
    if (op >= (uint32_t)o->iface->nev) {
        klog(KLOG_ERR, "dvwl: %s@%u has no event %u", o->iface->name, id, op);
        fail(c, -EPROTO);
        return -EPROTO;
    }
    const struct dvwl_msg *m = &o->iface->ev[op];
    union dvwl_arg a[MAX_ARGS];
    int na = 0;
    uint32_t pos = 8;
    struct dvwl_obj *made[4];
    int nmade = 0;
    int k = 0;
    for (const char *s = m->sig; *s && na < MAX_ARGS; s++) {
        if (*s == '?') continue;
        const struct dvwl_interface *ty = m->types ? m->types[k] : 0;
        k++;
        if (*s == 'h') { a[na++].h = take_fd(c); continue; }
        if (pos + 4 > size) { fail(c, -EPROTO); return -EPROTO; }
        uint32_t v = get32(p + pos);
        pos += 4;
        switch (*s) {
        case 'i': a[na++].i = (int32_t)v; break;
        case 'u': a[na++].u = v; break;
        case 'f': a[na++].f = (int32_t)v; break;
        case 's':
            if (!v) { a[na++].s = 0; break; }
            if (pos + v > size || p[pos + v - 1]) { fail(c, -EPROTO); return -EPROTO; }
            a[na++].s = (const char *)(p + pos);
            pos += (v + 3) & ~3u;
            break;
        case 'o': {
            struct dvwl_obj *x = v ? map_get(c, v) : 0;
            a[na++].o = x && x->dead != 1 ? x : 0;
            break;
        }
        case 'n': {
            struct dvwl_obj *x = ty ? obj_new(c, v, ty, o->version) : 0;
            if (x && nmade < 4) made[nmade++] = x;
            a[na++].n = x;
            break;
        }
        case 'a':
            if (pos + v > size) { fail(c, -EPROTO); return -EPROTO; }
            a[na].a.size = v;
            a[na].a.data = (void *)(p + pos);
            na++;
            pos += (v + 3) & ~3u;
            break;
        }
    }
    if (c->debug) log_msg(c, "<-", o, m, a, na);
    if (o->dead == 1 || !o->fn) {
        /* nobody listens: close what it carried, drop objects it made */
        const char *s = m->sig;
        int j = 0;
        for (; *s; s++) { if (*s == '?') continue; if (*s == 'h' && a[j].h >= 0) dv_close(a[j].h); j++; }
        for (int i = 0; i < nmade; i++) made[i]->dead = 1;
        return 0;
    }
    o->fn(o->data, o, op, a);
    return 1;
}

int dvwl_dispatch_pending(struct dvwl_conn *c)
{
    size_t off = 0;
    int n = 0;
    while (!c->err && c->in_len - off >= 8) {
        uint32_t size = get32(c->in + off + 4) >> 16;
        if (size < 8 || (size & 3)) { fail(c, -EPROTO); break; }
        if (c->in_len - off < size) break;
        /* copy it out: a dispatch function may send, read or dispatch again */
        uint8_t msg[4096];
        if (size > sizeof msg) { fail(c, -EPROTO); break; }
        memcpy(msg, c->in + off, size);
        off += size;
        memmove(c->in, c->in + off, c->in_len - off);
        c->in_len -= off;
        off = 0;
        if (dispatch_one(c, msg, size) > 0) n++;
    }
    if (off) { memmove(c->in, c->in + off, c->in_len - off); c->in_len -= off; }
    return c->err ? c->err : n;
}

/* ------------------------------------------------------------ roundtrip */
static void sync_done(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)o; (void)op; (void)a;
    *(int *)data = 1;
}

int dvwl_roundtrip(struct dvwl_conn *c)
{
    int done = 0;
    struct dvwl_obj *cb = dvwl_send(&c->display, WL_DISPLAY_SYNC);
    if (!cb) return c->err ? c->err : -ENOMEM;
    dvwl_set_dispatch(cb, sync_done, &done);
    while (!done && !c->err) {
        int r = dvwl_flush(c);
        if (r < 0 && r != -EAGAIN) break;
        r = dvwl_dispatch_pending(c);
        if (r < 0 || done) break;
        struct dv_pollfd p = { c->fd, DV_POLLIN, 0 };
        dv_poll(&p, 1, 1000);
        r = dvwl_read(c);
        if (r == 0) break;
        if (r < 0 && r != -EAGAIN) break;
        dvwl_dispatch_pending(c);
    }
    dvwl_forget(cb);
    return c->err ? c->err : 0;
}
