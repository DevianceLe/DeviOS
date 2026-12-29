/* pw_core.c -- screen-share, libpipewire-0.3.so.0 for Discord (pw.h): pw_context, the core and its connection, the registry,
 * nodes and proxies.
 *
 * THE CONNECTION.  The portal (dv-discord, user/discord/dc_portal.c) gives Discord, as "the PipeWire remote", a socket connected
 * to dv-compositor; pw_context_connect_fd() makes the core on it.  On it we speak Wayland: the registry, dv_cast_v1 bound
 * (user/comp/wl_cast.h), and the shares that fence may open, which the compositor lists right after the bind.  Those are the
 * nodes PipeWire's registry shows.  Until that is done (two round trips) whatever Discord asked for waits, in order, in the
 * core's queue: a sync's done comes after the registry's globals, as with PipeWire.
 *
 * Everything that calls Discord back runs from the loop (pwi_iterate), never inside a call of Discord's, except a stream's
 * first state change in pw_stream_connect, as libpipewire does it too. */
#include "pw.h"

enum { NR_read = 0, NR_write = 1, NR_sendmsg = 46, NR_recvmsg = 47, NR_fcntl = 72 };
enum { E_AGAIN = 11, E_INTR = 4, E_NOTSUP = 95, E_PIPE = 32, E_PERM = 1, E_INVAL = 22, E_NOENT = 2, E_CONNREFUSED = 111 };
enum { P_CORE = 1, P_REGISTRY, P_NODE, P_OTHER };
enum { WL_GLOBALS = 1, WL_SHARES, WL_READY };
enum { EV_INFO = 1, EV_DONE, EV_GLOBALS, EV_NODE_INFO, EV_NODE_PARAM, EV_ERROR, EV_BOUND, EV_GONE };
#define NODES 4
#define WL_IDS 64

struct pwi_proxy {
    struct spa_interface iface;      /* first: what a pw_proxy *, pw_core *, pw_registry * or pw_node * points at */
    int kind, gone;
    uint32_t id, bound, version;
    const char *type;
    struct spa_list plist;           /* pw_proxy_events */
    struct spa_list olist;           /* the object's own: core, registry or node events */
    struct pwi_core *core;
    struct pwi_proxy *next;          /* the core's proxies */
};
struct pwi_node { uint32_t id, w, h; int gone; };
struct pwi_ev { struct pwi_ev *next; int what; struct pwi_proxy *p; uint32_t a, b; int res; const char *msg; };
struct pwi_ctx { struct pwi_loop *l; struct pw_properties *props; int cores; };
struct pwi_core {
    struct pwi_proxy px;             /* first: the core is the proxy of id 0 */
    struct pwi_ctx *ctx;
    struct pwi_loop *l;
    struct pwi_src *src;
    struct pw_properties *props;
    int fd, wl, failed, err_sent, info_sent;
    const char *why;                 /* failed: what, in English, for the log and the core's error */
    uint32_t reg_id, cast_name, cast_id, cb_id, seq, ids[WL_IDS / 32], next_pid;
    uint8_t in[8192];
    uint32_t nin;
    int infd[32], ninfd;
    uint8_t out[4096];
    uint32_t nout;
    struct pwi_node nodes[NODES];
    int nnodes;
    struct pwi_ev *evq, **evtail;
    struct pwi_stream *streams;
    struct pwi_proxy *proxies;
    struct spa_dict_item info_items[2];
    struct spa_dict info_dict;
    struct pw_core_info info;
};

static struct pw_core_methods m_core;
static struct pw_registry_methods m_registry;
static struct pw_node_methods m_node;
static uint32_t m_none[8];                                /* a proxy of anything else: a table with no methods */

/* ------------------------------------------------------------ the queue of what Discord hears next */
static void ev_add(struct pwi_core *c, int what, struct pwi_proxy *p, uint32_t a, uint32_t b, int res, const char *msg)
{
    struct pwi_ev *e = pwi_alloc(sizeof *e);
    if (!e) { pwi_log("no memory for an event"); return; }
    e->what = what; e->p = p; e->a = a; e->b = b; e->res = res; e->msg = msg;
    *c->evtail = e;
    c->evtail = &e->next;
    pwi_wake(c->l);
}
static void ev_forget(struct pwi_core *c, struct pwi_proxy *p) { for (struct pwi_ev *e = c->evq; e; e = e->next) if (e->p == p) e->p = 0; }
int pwi_core_streams_work(struct pwi_core *c);
int pwi_core_work(struct pwi_core *c)
{
    if (!c || c->px.gone) return 0;
    int up = c->wl == WL_READY || c->failed;
    return (up && (c->evq || !c->info_sent)) || pwi_core_streams_work(c);
}
struct pwi_loop *pwi_core_loop(struct pwi_core *c) { return c->l; }

/* ------------------------------------------------------------ Wayland, our side */
static uint32_t id_new(struct pwi_core *c)
{
    for (uint32_t i = 2; i < WL_IDS; i++) if (!(c->ids[i / 32] & (1u << (i % 32)))) { c->ids[i / 32] |= 1u << (i % 32); return i; }
    return 0;
}
uint32_t pwi_core_newid(struct pwi_core *c) { return c->failed ? 0 : id_new(c); }
static void fail(struct pwi_core *c, const char *why)
{
    if (c->failed) return;
    c->failed = 1;
    c->why = why;
    pwi_log("core: %s", why);
    ev_add(c, EV_ERROR, &c->px, 0, 0, -E_PIPE, why);
    for (struct pwi_stream *s = c->streams; s; s = s->next) pwi_stream_core_gone(s, why);    /* they hear it from the loop */
    pwi_ours_off(c->src);                                           /* a broken socket would wake poll() for ever */
}
void pwi_core_flush(struct pwi_core *c)
{
    while (c->nout && !c->failed) {
        long r = pwi_sys(NR_write, c->fd, (long)c->out, c->nout, 0, 0, 0);
        if (r == -E_INTR) continue;
        if (r == -E_AGAIN) break;
        if (r <= 0) { fail(c, "the connection to dv-compositor broke"); return; }
        pwi_cpy(c->out, c->out + r, c->nout - (uint32_t)r);
        c->nout -= (uint32_t)r;
    }
    if (c->src) pwi_ours_mask(c->src, c->nout ? 1 | 4 : 1);    /* POLLIN, and POLLOUT while something waits */
}
/* a request: u (uint or new_id), s (a string) */
int pwi_core_send(struct pwi_core *c, uint32_t id, uint32_t op, const char *sig, ...)
{
    if (c->failed || !id) return -E_PIPE;
    uint8_t m[256];
    uint32_t n = 8;
    __builtin_va_list ap;
    __builtin_va_start(ap, sig);
    for (const char *p = sig; *p; p++) {
        if (*p == 's') {
            const char *s = __builtin_va_arg(ap, const char *);
            uint32_t l = (uint32_t)pwi_len(s) + 1, pad = (l + 3) & ~3u;
            if (n + 4 + pad > sizeof m) { __builtin_va_end(ap); return -E_INVAL; }
            pwi_cpy(m + n, &l, 4);
            pwi_set(m + n + 4, 0, pad);
            pwi_cpy(m + n + 4, s, l - 1);
            n += 4 + pad;
        } else {
            uint32_t v = __builtin_va_arg(ap, uint32_t);
            if (n + 4 > sizeof m) { __builtin_va_end(ap); return -E_INVAL; }
            pwi_cpy(m + n, &v, 4);
            n += 4;
        }
    }
    __builtin_va_end(ap);
    uint32_t h1 = (n << 16) | op;
    pwi_cpy(m, &id, 4);
    pwi_cpy(m + 4, &h1, 4);
    if (c->nout + n > sizeof c->out) { fail(c, "dv-compositor does not read what we send"); return -E_PIPE; }
    pwi_cpy(c->out + c->nout, m, n);
    c->nout += n;
    pwi_core_flush(c);
    return c->failed ? -E_PIPE : 0;
}
int pwi_core_cast(struct pwi_core *c) { return c->failed ? -1 : c->wl == WL_READY ? (int)c->cast_id : 0; }

static int get_u(const uint8_t *p, uint32_t n, uint32_t *at, uint32_t *v)
{
    if (*at + 4 > n) return -1;
    pwi_cpy(v, p + *at, 4);
    *at += 4;
    return 0;
}
static const char *get_s(const uint8_t *p, uint32_t n, uint32_t *at, char *b, uint32_t cap)    /* copied, cut to cap */
{
    uint32_t l;
    if (get_u(p, n, at, &l) || l > n - *at) return 0;
    uint32_t k = l && l <= cap ? l - 1 : l ? cap - 1 : 0;
    pwi_cpy(b, p + *at, k);
    b[k] = 0;
    *at += (l + 3) & ~3u;
    return *at <= n ? b : 0;
}

static struct pwi_node *node_of(struct pwi_core *c, uint32_t id)
{
    for (int i = 0; i < c->nnodes; i++) if (c->nodes[i].id == id && !c->nodes[i].gone) return &c->nodes[i];
    return 0;
}
void pwi_core_node_gone(struct pwi_core *c, uint32_t id)
{
    struct pwi_node *n = node_of(c, id);
    if (!n) return;
    n->gone = 1;
    for (struct pwi_proxy *p = c->proxies; p; p = p->next) if (p->kind == P_REGISTRY && !p->gone) ev_add(c, EV_GONE, p, id, 0, 0, 0);
}

static void wl_event(struct pwi_core *c, uint32_t id, uint32_t op, const uint8_t *p, uint32_t n)
{
    uint32_t at = 0, a, b, v;
    char s[96];
    if (id == 1 && op == 0) {                                  /* wl_display.error */
        get_u(p, n, &at, &a); get_u(p, n, &at, &b);
        pwi_log("dv-compositor: error %u on %u: %s", b, a, get_s(p, n, &at, s, sizeof s) ? s : "?");
        fail(c, "dv-compositor refused a request");
    } else if (id == 1 && op == 1) {                           /* wl_display.delete_id */
        if (!get_u(p, n, &at, &a) && a > 1 && a < WL_IDS) c->ids[a / 32] &= ~(1u << (a % 32));
    } else if (id == c->reg_id && op == 0) {                   /* wl_registry.global */
        if (get_u(p, n, &at, &a) || !get_s(p, n, &at, s, sizeof s) || get_u(p, n, &at, &v)) return;
        if (!pwi_cmp(s, "dv_cast_v1")) c->cast_name = a;
    } else if (id == c->cb_id && op == 0) {                    /* wl_callback.done: a round trip is over */
        c->cb_id = 0;
        if (c->wl == WL_GLOBALS) {
            if (!c->cast_name) { fail(c, "dv-compositor has no dv_cast_v1 for this program (not in its fence?)"); return; }
            c->cast_id = id_new(c);
            c->cb_id = id_new(c);
            c->wl = WL_SHARES;
            pwi_core_send(c, c->reg_id, 0, "usuu", c->cast_name, "dv_cast_v1", 1, c->cast_id);
            pwi_core_send(c, 1, 0, "u", c->cb_id);
        } else if (c->wl == WL_SHARES) {
            c->wl = WL_READY;
            pwi_log("core: ready, %d share(s)", c->nnodes);
            for (struct pwi_stream *st = c->streams; st; st = st->next) pwi_stream_core_up(st);
            pwi_wake(c->l);
        }
    } else if (id == c->cast_id && op == 0) {                  /* dv_cast_v1.share */
        if (get_u(p, n, &at, &a) || get_u(p, n, &at, &v) || get_u(p, n, &at, &b)) return;
        if (c->nnodes < NODES && !node_of(c, a)) { c->nodes[c->nnodes].id = a; c->nodes[c->nnodes].w = v; c->nodes[c->nnodes].h = b; c->nnodes++; }
        pwi_log("core: share %u, %ux%u", a, v, b);
    } else {
        int fd = -1;
        if (c->ninfd && op == 0) { fd = c->infd[0]; c->ninfd--; pwi_cpy(c->infd, c->infd + 1, (size_t)c->ninfd * sizeof(int)); }
        int took = 0;
        for (struct pwi_stream *st = c->streams; st && !took; st = st->next) took = pwi_stream_event(st, id, op, p, n, fd);
        if (!took && fd >= 0) { pwi_close(fd); pwi_log("an fd for nobody (object %u)", id); }
    }
}

static void wl_read(struct pwi_core *c)
{
    struct { void *base; size_t len; } iov;
    uint8_t cm[24 + 4 * 28];
    struct { void *name; uint32_t namelen; void *iov; size_t iovlen; void *control; size_t controllen; int flags; } mh;
    for (;;) {
        if (c->nin >= sizeof c->in) { fail(c, "a message from dv-compositor too long"); return; }
        iov.base = c->in + c->nin;
        iov.len = sizeof c->in - c->nin;
        pwi_set(&mh, 0, sizeof mh);
        mh.iov = &iov;
        mh.iovlen = 1;
        mh.control = cm;
        mh.controllen = sizeof cm;
        long r = pwi_sys(NR_recvmsg, c->fd, (long)&mh, 0x40000000, 0, 0, 0);    /* MSG_CMSG_CLOEXEC */
        if (r == -E_INTR) continue;
        if (r == -E_AGAIN) break;
        if (r <= 0) { fail(c, r ? "reading from dv-compositor failed" : "dv-compositor closed the connection"); return; }
        c->nin += (uint32_t)r;
        for (size_t o = 0; o + 16 <= mh.controllen;) {         /* cmsghdr: len (8), level, type */
            uint64_t len;
            int lv, ty;
            pwi_cpy(&len, cm + o, 8); pwi_cpy(&lv, cm + o + 8, 4); pwi_cpy(&ty, cm + o + 12, 4);
            if (len < 16 || o + len > mh.controllen) break;
            for (size_t k = 16; lv == 1 && ty == 1 && k + 4 <= len; k += 4) {       /* SOL_SOCKET, SCM_RIGHTS */
                int fd;
                pwi_cpy(&fd, cm + o + k, 4);
                if (c->ninfd < (int)(sizeof c->infd / sizeof c->infd[0])) c->infd[c->ninfd++] = fd; else pwi_close(fd);
            }
            o += (len + 7) & ~(uint64_t)7;
        }
    }
    uint32_t at = 0;
    while (!c->failed && at + 8 <= c->nin) {
        uint32_t id, h;
        pwi_cpy(&id, c->in + at, 4);
        pwi_cpy(&h, c->in + at + 4, 4);
        uint32_t sz = h >> 16;
        if (sz < 8 || (sz & 3)) { fail(c, "a message from dv-compositor makes no sense"); return; }
        if (at + sz > c->nin) break;
        wl_event(c, id, h & 0xFFFF, c->in + at + 8, sz - 8);
        at += sz;
    }
    if (at && !c->failed) { pwi_cpy(c->in, c->in + at, c->nin - at); c->nin -= at; }
}

/* ------------------------------------------------------------ what Discord hears */
static void emit_globals(struct pwi_core *c, struct pwi_proxy *r)
{
    for (int i = 0; i < c->nnodes && !r->gone; i++) {
        struct pwi_node *n = &c->nodes[i];
        if (n->gone) continue;
        char num[12], *o = num + sizeof num - 1;
        uint32_t v = n->id;
        *o = 0;
        do { *--o = (char)('0' + v % 10); v /= 10; } while (v);
        struct spa_dict_item it[5];
        it[0].key = "media.class";  it[0].value = "Video/Source";
        it[1].key = "node.name";    it[1].value = "dv-cast";
        it[2].key = "node.description"; it[2].value = "DeviOS screen";
        it[3].key = "object.serial"; it[3].value = o;
        it[4].key = "media.role";   it[4].value = "Screen";
        struct spa_dict d;
        d.flags = 0; d.n_items = 5; d.items = it;
        PWI_EMIT(&r->olist, !r->gone, struct pw_registry_events, global, n->id, 0x1C8u, PW_TYPE_NODE, 3, &d);
    }
}
static void emit_node_info(struct pwi_core *c, struct pwi_proxy *p)
{
    struct pwi_node *n = node_of(c, p->bound);
    struct spa_dict_item it[2];
    it[0].key = "media.class"; it[0].value = "Video/Source";
    it[1].key = "node.name";   it[1].value = "dv-cast";
    struct spa_dict d;
    d.flags = 0; d.n_items = 2; d.items = it;
    struct spa_param_info pi[2];
    pwi_set(pi, 0, sizeof pi);
    pi[0].id = SPA_PARAM_EnumFormat; pi[0].flags = 2;                 /* SPA_PARAM_INFO_READ */
    pi[1].id = SPA_PARAM_Format;     pi[1].flags = 2;
    struct pw_node_info ni;
    pwi_set(&ni, 0, sizeof ni);
    ni.id = p->bound;
    ni.max_output_ports = ni.n_output_ports = 1;
    ni.change_mask = 0x1F;
    ni.state = n ? 3 : -1;                                           /* RUNNING; ERROR: gone */
    ni.error = n ? 0 : "the share ended";
    ni.props = &d;
    ni.params = pi;
    ni.n_params = 2;
    PWI_EMIT(&p->olist, !p->gone, struct pw_node_events, info, &ni);
}
static void emit_node_param(struct pwi_core *c, struct pwi_proxy *p, int seq, uint32_t id)
{
    struct pwi_node *n = node_of(c, p->bound);
    uint8_t b[256];
    if (!n || (id != SPA_PARAM_EnumFormat && id != SPA_PARAM_Format)) return;
    int len = pwi_pod_format(b, sizeof b, id, SPA_VIDEO_FORMAT_BGRx, n->w, n->h);
    if (len > 0) PWI_EMIT(&p->olist, !p->gone, struct pw_node_events, param, seq, id, 0, 1, (const struct spa_pod *)b);
}
static void core_run(struct pwi_core *c)
{
    if (!c->info_sent && (c->wl == WL_READY || c->failed)) {
        c->info_sent = 1;
        PWI_EMIT(&c->px.olist, !c->px.gone, struct pw_core_events, info, &c->info);
    }
    while (c->evq && (c->wl == WL_READY || c->failed) && !c->px.gone) {
        struct pwi_ev *e = c->evq;
        c->evq = e->next;
        if (!c->evq) c->evtail = &c->evq;
        struct pwi_proxy *p = e->p;
        if (p && !p->gone) {
            if (e->what == EV_DONE) {
                PWI_EMIT(&c->px.olist, !c->px.gone, struct pw_core_events, done, e->a, (int)e->b);
            } else if (e->what == EV_ERROR) {
                PWI_EMIT(&c->px.olist, !c->px.gone, struct pw_core_events, error, e->a, (int)e->b, e->res, e->msg);
                if (p != &c->px) PWI_EMIT(&p->plist, !p->gone, struct pw_proxy_events, error, (int)e->b, e->res, e->msg);
            } else if (e->what == EV_GLOBALS) emit_globals(c, p);
            else if (e->what == EV_GONE) PWI_EMIT(&p->olist, !p->gone, struct pw_registry_events, global_remove, e->a);
            else if (e->what == EV_NODE_INFO) emit_node_info(c, p);
            else if (e->what == EV_NODE_PARAM) emit_node_param(c, p, (int)e->a, e->b);
            else if (e->what == EV_BOUND) PWI_EMIT(&p->plist, !p->gone, struct pw_proxy_events, bound, e->a);
        }
        pwi_free(e);
    }
    for (struct pwi_stream *s = c->streams; s; s = s->next) if (pwi_stream_work(s)) pwi_stream_run(s);
}
void pwi_core_ready(struct pwi_loop *l, void *d, int fd, uint32_t revents)
{
    (void)l; (void)fd;
    struct pwi_core *c = d;
    if (c->px.gone) return;
    if (revents & 4) pwi_core_flush(c);
    if (revents & (1 | 8 | 16)) wl_read(c);                          /* POLLIN, POLLERR, POLLHUP */
    core_run(c);
}
int pwi_core_streams_work(struct pwi_core *c)
{
    for (struct pwi_stream *s = c->streams; s; s = s->next) if (pwi_stream_work(s)) return 1;
    return 0;
}

/* ------------------------------------------------------------ proxies */
static struct pwi_proxy *proxy_new(struct pwi_core *c, int kind, const void *methods, const char *type, uint32_t version, uint32_t bound)
{
    struct pwi_proxy *p = pwi_alloc(sizeof *p);
    if (!p) return 0;
    p->iface.type = type;
    p->iface.version = version;
    p->iface.cb.funcs = methods;
    p->iface.cb.data = p;
    p->kind = kind;
    p->type = type;
    p->version = version;
    p->bound = bound;
    p->id = ++c->next_pid;
    p->core = c;
    p->plist.next = p->plist.prev = &p->plist;
    p->olist.next = p->olist.prev = &p->olist;
    p->next = c->proxies;
    c->proxies = p;
    return p;
}
static void proxy_gone(struct pwi_proxy *p)                      /* off the core's list; listeners told; freed after the pass */
{
    if (p->gone) return;
    PWI_EMIT(&p->plist, 1, struct pw_proxy_events, destroy);
    p->gone = 1;
    pwi_hooks_clean(&p->plist);
    pwi_hooks_clean(&p->olist);
    struct pwi_core *c = p->core;
    if (c && p != &c->px) {
        ev_forget(c, p);
        for (struct pwi_proxy **pp = &c->proxies; *pp; pp = &(*pp)->next) if (*pp == p) { *pp = p->next; break; }
        if (pwi_busy) pwi_later(p, pwi_free); else pwi_free(p);
    }
}
void pw_proxy_add_listener(void *proxy, struct spa_hook *h, const void *events, void *data)
{
    struct pwi_proxy *p = proxy;
    if (p && h) pwi_hook_add(&p->plist, h, events, data);
}
void pw_proxy_destroy(void *proxy) { if (proxy && proxy != (void *)&((struct pwi_proxy *)proxy)->core->px) proxy_gone(proxy); }
uint32_t pw_proxy_get_id(void *proxy) { return proxy ? ((struct pwi_proxy *)proxy)->id : PW_ID_ANY; }
const char *pw_proxy_get_type(void *proxy, uint32_t *version)
{
    struct pwi_proxy *p = proxy;
    if (version) *version = p ? p->version : 0;
    return p ? p->type : 0;
}

/* core methods */
static int core_add_listener(void *o, struct spa_hook *h, const struct pw_core_events *e, void *d) { pwi_hook_add(&((struct pwi_proxy *)o)->olist, h, e, d); return 0; }
static int core_hello(void *o, uint32_t v) { (void)o; (void)v; return 0; }
static int core_sync(void *o, uint32_t id, int seq)
{
    (void)seq;
    struct pwi_core *c = ((struct pwi_proxy *)o)->core;
    uint32_t s = 0x40000000u | (++c->seq & 0x3FFFFFFFu);           /* SPA_RESULT_RETURN_ASYNC: what done carries back */
    ev_add(c, EV_DONE, &c->px, id, s, 0, 0);
    return (int)s;
}
static int core_ok(void *o, uint32_t id, int seq) { (void)o; (void)id; (void)seq; return 0; }
static int core_error(void *o, uint32_t id, int seq, int res, const char *m) { (void)o; (void)id; (void)seq; (void)res; (void)m; return 0; }
static void *core_get_registry(void *o, uint32_t version, size_t user_size)
{
    (void)user_size;
    struct pwi_core *c = ((struct pwi_proxy *)o)->core;
    struct pwi_proxy *r = proxy_new(c, P_REGISTRY, &m_registry, PW_TYPE_REGISTRY, version, 0);
    if (r) ev_add(c, EV_GLOBALS, r, 0, 0, 0, 0);
    pwi_log("get_registry: %p", r);
    return r;
}
static void *core_create_object(void *o, const char *f, const char *t, uint32_t v, const struct spa_dict *pr, size_t us)
{
    (void)o; (void)f; (void)v; (void)pr; (void)us;
    pwi_log("create_object %s: not here", t);
    return 0;
}
static int core_destroy(void *o, void *proxy) { (void)o; pw_proxy_destroy(proxy); return 0; }

/* registry methods */
static int reg_add_listener(void *o, struct spa_hook *h, const struct pw_registry_events *e, void *d) { pwi_hook_add(&((struct pwi_proxy *)o)->olist, h, e, d); return 0; }
static void *reg_bind(void *o, uint32_t id, const char *type, uint32_t version, size_t user_size)
{
    (void)user_size;
    struct pwi_core *c = ((struct pwi_proxy *)o)->core;
    int node = !pwi_cmp(type, PW_TYPE_NODE) && node_of(c, id);
    struct pwi_proxy *p = proxy_new(c, node ? P_NODE : P_OTHER, node ? (const void *)&m_node : (const void *)m_none, type, version, id);
    pwi_log("bind %u (%s): %s", id, type, node ? "a share" : "nothing of ours");
    if (!p) return 0;
    if (node) { ev_add(c, EV_BOUND, p, id, 0, 0, 0); ev_add(c, EV_NODE_INFO, p, 0, 0, 0, 0); }
    else ev_add(c, EV_ERROR, p, p->id, 0, -E_NOENT, "no such object");
    return p;
}
static int reg_destroy(void *o, uint32_t id) { (void)o; (void)id; return -E_PERM; }

/* node methods */
static int node_add_listener(void *o, struct spa_hook *h, const struct pw_node_events *e, void *d) { pwi_hook_add(&((struct pwi_proxy *)o)->olist, h, e, d); return 0; }
static int node_subscribe(void *o, const uint32_t *ids, uint32_t n)
{
    struct pwi_proxy *p = o;
    for (uint32_t i = 0; ids && i < n && i < 16; i++) ev_add(p->core, EV_NODE_PARAM, p, 0, ids[i], 0, 0);
    return 0;
}
static int node_enum(void *o, int seq, uint32_t id, uint32_t start, uint32_t num, const struct spa_pod *filter)
{
    (void)num; (void)filter;
    struct pwi_proxy *p = o;
    if (start == 0) ev_add(p->core, EV_NODE_PARAM, p, (uint32_t)seq, id, 0, 0);
    return 0;
}
static int node_set_param(void *o, uint32_t id, uint32_t flags, const struct spa_pod *param) { (void)o; (void)id; (void)flags; (void)param; return -E_NOTSUP; }
static int node_command(void *o, const void *cmd) { (void)o; (void)cmd; return -E_NOTSUP; }

void pwi_tables_core(void)
{
    m_core.version = 0;
    m_core.add_listener = core_add_listener;
    m_core.hello = core_hello;
    m_core.sync = core_sync;
    m_core.pong = core_ok;
    m_core.error = core_error;
    m_core.get_registry = core_get_registry;
    m_core.create_object = core_create_object;
    m_core.destroy = core_destroy;
    m_registry.version = 0;
    m_registry.add_listener = reg_add_listener;
    m_registry.bind = reg_bind;
    m_registry.destroy = reg_destroy;
    m_node.version = 0;
    m_node.add_listener = node_add_listener;
    m_node.subscribe_params = node_subscribe;
    m_node.enum_params = node_enum;
    m_node.set_param = node_set_param;
    m_node.send_command = node_command;
}

/* ------------------------------------------------------------ context and core */
void *pw_context_new(struct pw_loop *main_loop, struct pw_properties *props, size_t user_size)
{
    (void)user_size;
    pw_tables();
    struct pwi_ctx *x = main_loop ? pwi_alloc(sizeof *x) : 0;
    if (!x) { pw_properties_free(props); return 0; }
    x->l = (struct pwi_loop *)main_loop;
    x->props = props ? props : pw_properties_new(0);
    pwi_log("pw_context_new %p", x);
    return x;
}
struct pw_properties *pw_context_get_properties(void *ctx) { return ctx ? ((struct pwi_ctx *)ctx)->props : 0; }
int pw_context_update_properties(void *ctx, const struct spa_dict *d)
{
    int n = 0;
    for (uint32_t i = 0; ctx && d && i < d->n_items; i++) n += pw_properties_set(((struct pwi_ctx *)ctx)->props, d->items[i].key, d->items[i].value);
    return n;
}
void pw_context_destroy(void *ctx)
{
    struct pwi_ctx *x = ctx;
    if (!x) return;
    pw_properties_free(x->props);
    if (pwi_busy) pwi_later(x, pwi_free); else pwi_free(x);
}
void *pw_context_connect(void *ctx, struct pw_properties *props, size_t user_size)
{
    (void)ctx; (void)user_size;
    pw_properties_free(props);
    pwi_log("pw_context_connect: there is no PipeWire daemon here (only the portal's connection)");
    return 0;
}
void *pw_context_connect_fd(void *ctx, int fd, struct pw_properties *props, size_t user_size)
{
    (void)user_size;
    struct pwi_ctx *x = ctx;
    struct pwi_core *c = x && fd >= 0 ? pwi_alloc(sizeof *c) : 0;
    if (!c) { pw_properties_free(props); pwi_close(fd); return 0; }
    c->px.iface.type = PW_TYPE_CORE;
    c->px.iface.version = 4;
    c->px.iface.cb.funcs = &m_core;
    c->px.iface.cb.data = &c->px;
    c->px.kind = P_CORE;
    c->px.type = PW_TYPE_CORE;
    c->px.version = 4;
    c->px.core = c;
    c->px.plist.next = c->px.plist.prev = &c->px.plist;
    c->px.olist.next = c->px.olist.prev = &c->px.olist;
    c->ctx = x;
    c->l = x->l;
    c->fd = fd;
    c->props = props ? props : pw_properties_new(0);
    c->evtail = &c->evq;
    c->ids[0] = 3;                                                  /* 0 and 1, the display */
    c->info_items[0].key = "core.name"; c->info_items[0].value = "pipewire-0";
    c->info_items[1].key = "core.daemon"; c->info_items[1].value = "false";
    c->info_dict.n_items = 2;
    c->info_dict.items = c->info_items;
    c->info.cookie = 0x44564F53u;
    c->info.user_name = "user";
    c->info.host_name = "devios";
    c->info.version = PW_VERSION_STR;
    c->info.name = "pipewire-0";
    c->info.change_mask = 1;
    c->info.props = &c->info_dict;
    long fl = pwi_sys(NR_fcntl, fd, 3, 0, 0, 0, 0);                  /* F_GETFL */
    if (fl >= 0) pwi_sys(NR_fcntl, fd, 4, fl | 04000, 0, 0, 0);      /* F_SETFL O_NONBLOCK */
    pwi_sys(NR_fcntl, fd, 2, 1, 0, 0, 0);                            /* F_SETFD FD_CLOEXEC */
    c->src = pwi_ours_add(c->l, fd, c);
    x->cores++;
    c->wl = WL_GLOBALS;
    c->reg_id = id_new(c);
    c->cb_id = id_new(c);
    pwi_core_send(c, 1, 1, "u", c->reg_id);                         /* wl_display.get_registry */
    pwi_core_send(c, 1, 0, "u", c->cb_id);                          /* wl_display.sync */
    pwi_log("pw_context_connect_fd %d: core %p", fd, c);
    if (!c->src) fail(c, "no memory");
    return c;
}
static void core_free(void *p)
{
    struct pwi_core *c = p;
    while (c->evq) { struct pwi_ev *e = c->evq; c->evq = e->next; pwi_free(e); }
    while (c->ninfd) pwi_close(c->infd[--c->ninfd]);
    pw_properties_free(c->props);
    pwi_free(c);
}
int pw_core_disconnect(void *core)
{
    struct pwi_core *c = core;
    if (!c || c->px.gone) return 0;
    pwi_log("pw_core_disconnect");
    while (c->streams) pwi_core_detach(c, c->streams);              /* their objects go with the connection */
    while (c->proxies) proxy_gone(c->proxies);
    proxy_gone(&c->px);
    if (c->src) { pwi_src_drop(c->src); c->src = 0; }
    pwi_close(c->fd);
    c->fd = -1;
    c->failed = 1;
    if (c->ctx) c->ctx->cores--;
    if (pwi_busy) pwi_later(c, core_free); else core_free(c);
    return 0;
}
void pwi_core_attach(struct pwi_core *c, struct pwi_stream *s) { s->core = c; s->next = c->streams; c->streams = s; }
void pwi_core_detach(struct pwi_core *c, struct pwi_stream *s)
{
    for (struct pwi_stream **pp = &c->streams; *pp; pp = &(*pp)->next) if (*pp == s) { *pp = s->next; break; }
    pwi_stream_core_gone(s, 0);                                     /* 0: it lets go of its pictures and its object, quietly */
    s->core = 0;
    s->next = 0;
}
int pwi_core_node_size(struct pwi_core *c, uint32_t id, uint32_t *w, uint32_t *h)
{
    struct pwi_node *n = node_of(c, id);
    if (!n) return -1;
    *w = n->w;
    *h = n->h;
    return 0;
}
uint32_t pwi_core_first_node(struct pwi_core *c)
{
    for (int i = 0; i < c->nnodes; i++) if (!c->nodes[i].gone) return c->nodes[i].id;
    return PW_ID_ANY;
}
