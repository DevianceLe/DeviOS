/* dc_portal.c -- screen-share: the desktop portal's ScreenCast for Discord, on the stayer's bus (dc_bus.c), with dv-compositor's dv_cast_v1 behind it
 * (user/comp/wl_cast.h).  docs/screen-sharing.md.
 *
 * Discord (ashpd, in its voice module) calls CreateSession, SelectSources, Start and OpenPipeWireRemote on /org/freedesktop/portal/desktop.  The
 * first three answer with a request's path at once, and with a Request.Response signal on that path, which Discord works out itself
 * (.../request/SENDER/TOKEN) and listens on before it calls.  Start asks dv-compositor (dv_cast_v1.ask): it shows its own picker, and says which
 * screen with a node number, or no.  OpenPipeWireRemote gives a new socket connected to dv-compositor: on it libpipewire's stand-in
 * (user/discord/pw/) speaks dv_cast_v1, a client of this fence, which may open what this fence was granted.
 * The owner's Stop sharing (or the screen gone) ends the grant: Session.Closed.  Discord's Session.Close, or Discord gone from the bus: the grant
 * is destroyed, which ends the share in dv-compositor too.  The compositor's connection is opened at the first Start and kept: a grant lives as
 * long as the connection that asked for it. */
#include "discord.h"

#define PS       4                                      /* sessions at once */
#define DESKTOP  "/org/freedesktop/portal/desktop"
#define SC       "org.freedesktop.portal.ScreenCast"
enum { S_NEW = 1, S_SELECTED, S_ASKING, S_STARTED };
struct psess {
    uint32_t owner;                                     /* the bus's client; 0: free */
    int state;
    char path[128], req[128];                           /* the session; the request of a Start that waits ("": none, or it was closed) */
    uint32_t grant, node;                               /* the dv_cast_grant_v1 (0 none); the share's number */
    int x, y, w, h;
};
static struct psess ps[PS];
static uint32_t ntok;

/* ------------------------------------------------------------ dv-compositor */
enum { C_REG = 2, C_SYNC = 3, C_CAST = 4, C_SYNC2 = 5 };
static int cfd = -1, cstate;                            /* 1 the registry, 2 the bind, 3 ready */
static uint32_t cname, cids[2];
static uint8_t cin[4096];
static uint32_t ncin;

static int csend(uint32_t id, int op, const char *sig, ...)
{
    uint8_t b[256];
    uint32_t n = 8;
    __builtin_va_list ap;
    if (cfd < 0) return -1;
    __builtin_va_start(ap, sig);
    for (; *sig; sig++) {
        if (*sig == 's') {
            const char *s = __builtin_va_arg(ap, const char *);
            uint32_t l = (uint32_t)strlen(s) + 1, p = (l + 3) & ~3u;
            if (n + 4 + p > sizeof b) { __builtin_va_end(ap); return -1; }
            memcpy(b + n, &l, 4);
            memset(b + n + 4, 0, p);
            memcpy(b + n + 4, s, l);
            n += 4 + p;
        } else {
            uint32_t v = __builtin_va_arg(ap, uint32_t);
            memcpy(b + n, &v, 4);
            n += 4;
        }
    }
    __builtin_va_end(ap);
    uint32_t h = n << 16 | (uint32_t)op;
    memcpy(b, &id, 4);
    memcpy(b + 4, &h, 4);
    for (uint32_t k = 0; k < n;) {
        long r = dv_write(cfd, b + k, n - k);
        if (r == -EINTR) continue;
        if (r <= 0) return -1;                          /* a few bytes the compositor does not take: it is stuck or gone */
        k += (uint32_t)r;
    }
    return 0;
}
static int comp_socket(void)                            /* a new connection to dv-compositor: fd or -errno */
{
    const char *dir = dv_getenv("XDG_RUNTIME_DIR"), *sock = dv_getenv("WAYLAND_DISPLAY");
    struct dv_sockaddr_un a = { DV_AF_UNIX, "" };
    ksnprintf(a.path, sizeof a.path, "%s/%s", dir ? dir : "/run/user/0", sock ? sock : "wayland-0");
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    int r = dv_connect(fd, &a, (uint32_t)(2 + strlen(a.path) + 1));
    if (r) { dv_close(fd); return r < 0 ? r : -EIO; }
    return fd;
}
static uint32_t id_new(void)
{
    for (uint32_t i = 6; i < 64; i++) if (!(cids[i / 32] & 1u << (i % 32))) { cids[i / 32] |= 1u << (i % 32); return i; }
    return 0;
}

/* ------------------------------------------------------------ what Discord hears */
static void respond(struct psess *s, uint32_t code, int streams)
{
    static struct dbw b;
    if (!s->req[0]) return;                             /* closed: it hears nothing more of it */
    b.n = 0;
    b.bad = 0;
    dbw_u32(&b, code);
    uint32_t d = dbw_arr(&b, '{');
    if (streams) {
        dbw_entry(&b, "streams", "a(ua{sv})");
        uint32_t a = dbw_arr(&b, '(');
        dbw_pad(&b, 8);
        dbw_u32(&b, s->node);
        uint32_t p = dbw_arr(&b, '{');
        dbw_entry(&b, "position", "(ii)"); dbw_pad(&b, 8); dbw_u32(&b, (uint32_t)s->x); dbw_u32(&b, (uint32_t)s->y);
        dbw_entry(&b, "size", "(ii)"); dbw_pad(&b, 8); dbw_u32(&b, (uint32_t)s->w); dbw_u32(&b, (uint32_t)s->h);
        dbw_entry(&b, "source_type", "u"); dbw_u32(&b, 1);                  /* MONITOR */
        dbw_arr_end(&b, p, '{');
        dbw_arr_end(&b, a, '(');
    }
    dbw_arr_end(&b, d, '{');
    bus_signal(s->owner, s->req, "org.freedesktop.portal.Request", "Response", "ua{sv}", &b);
    s->req[0] = 0;
}
static void sess_free(struct psess *s, int tell)        /* tell: Session.Closed, as the portal ended it */
{
    static struct dbw b;
    if (s->grant) { csend(s->grant, 0, ""); s->grant = 0; }
    if (s->state == S_ASKING) respond(s, 2, 0);
    if (tell && s->owner) {
        b.n = 0;
        b.bad = 0;
        uint32_t d = dbw_arr(&b, '{');
        dbw_arr_end(&b, d, '{');
        bus_signal(s->owner, s->path, "org.freedesktop.portal.Session", "Closed", "a{sv}", &b);
    }
    memset(s, 0, sizeof *s);
}
static void comp_lost(const char *why)
{
    if (cfd >= 0) { dv_close(cfd); klog(KLOG_WARN, "discord portal: dv-compositor: %s", why); }
    cfd = -1;
    cstate = 0;
    cname = 0;
    ncin = 0;
    cids[0] = cids[1] = 0;
    for (int i = 0; i < PS; i++) {
        struct psess *s = &ps[i];
        s->grant = 0;
        if (s->state == S_ASKING) { respond(s, 2, 0); s->state = S_SELECTED; }
        else if (s->state == S_STARTED) sess_free(s, 1);
    }
}
static void ask(struct psess *s)
{
    if (cstate != 3 || s->grant) return;
    if (!(s->grant = id_new()) || csend(C_CAST, 1, "u", s->grant)) { s->grant = 0; respond(s, 2, 0); s->state = S_SELECTED; }
}
static void comp_event(uint32_t id, uint32_t op, const uint8_t *p, uint32_t n)
{
    uint32_t v[5] = { 0, 0, 0, 0, 0 };
    for (uint32_t i = 0; i < 5 && i * 4 + 4 <= n; i++) memcpy(&v[i], p + i * 4, 4);
    if (id == 1 && op == 0) { comp_lost("it refused a request"); return; }
    if (id == 1 && op == 1) { if (v[0] >= 6 && v[0] < 64) cids[v[0] / 32] &= ~(1u << (v[0] % 32)); return; }
    if (id == C_REG && op == 0) {
        uint32_t l = v[1];
        if (n >= 8 && l == sizeof "dv_cast_v1" && l <= n - 8 && !memcmp(p + 8, "dv_cast_v1", l)) cname = v[0];
        return;
    }
    if (id == C_SYNC && op == 0) {
        if (!cname) { comp_lost("it has no dv_cast_v1 (an older DeviOS: update it)"); return; }
        if (csend(C_REG, 0, "usuu", cname, "dv_cast_v1", 1u, (uint32_t)C_CAST) || csend(1, 0, "u", (uint32_t)C_SYNC2)) { comp_lost("it does not listen"); return; }
        cstate = 2;
        return;
    }
    if (id == C_SYNC2 && op == 0) {
        cstate = 3;
        for (int i = 0; i < PS; i++) if (ps[i].owner && ps[i].state == S_ASKING) ask(&ps[i]);
        return;
    }
    if (id == C_CAST) return;                           /* share: the shares there are already; ours are ours */
    struct psess *s = 0;
    for (int i = 0; i < PS && !s; i++) if (ps[i].owner && ps[i].grant == id) s = &ps[i];
    if (!s) return;
    if (op == 0 && s->state == S_ASKING && n >= 24) {   /* granted: node x y w h name */
        s->node = v[0];
        s->x = (int)v[1]; s->y = (int)v[2]; s->w = (int)v[3]; s->h = (int)v[4];
        s->state = S_STARTED;
        klog(KLOG_INFO, "discord portal: a screen is shared (%dx%d)", s->w, s->h);
        respond(s, 0, 1);
    } else if (op == 1) {                               /* refused: the owner said no, or could not be asked */
        csend(s->grant, 0, "");
        s->grant = 0;
        if (s->state == S_ASKING) { respond(s, 1, 0); s->state = S_SELECTED; }
    } else if (op == 2) {                               /* ended: Stop sharing, or the screen is gone */
        klog(KLOG_INFO, "discord portal: the share ended");
        sess_free(s, 1);
    }
}
int portal_fds(struct dv_pollfd *q, int cap)
{
    if (cfd < 0 || cap < 1) return 0;
    q[0].fd = cfd;
    q[0].events = DV_POLLIN;
    q[0].revents = 0;
    return 1;
}
void portal_ready(const struct dv_pollfd *q, int n)
{
    if (n < 1 || cfd < 0 || q[0].fd != cfd || !q[0].revents) return;
    long r = dv_read(cfd, cin + ncin, sizeof cin - ncin);
    if (r == -EINTR || r == -EAGAIN) return;
    if (r <= 0) { comp_lost("the connection closed"); return; }
    ncin += (uint32_t)r;
    uint32_t at = 0;
    while (cfd >= 0 && ncin - at >= 8) {
        uint32_t id, h;
        memcpy(&id, cin + at, 4);
        memcpy(&h, cin + at + 4, 4);
        uint32_t sz = h >> 16;
        if (sz < 8 || sz > sizeof cin || (sz & 3)) { comp_lost("it sent nonsense"); return; }
        if (ncin - at < sz) break;
        comp_event(id, h & 0xFFFF, cin + at + 8, sz - 8);
        at += sz;
    }
    if (cfd >= 0 && at) { memmove(cin, cin + at, ncin - at); ncin -= at; }
}
static int comp_open(void)
{
    if (cfd >= 0) return 0;
    int fd = comp_socket();
    if (fd < 0) return fd;
    dv_fcntl(fd, DV_F_SETFL, DV_O_NONBLOCK);            /* the stayer never waits for it: what it does not take ends the connection (csend) */
    cfd = fd;
    cids[0] = cids[1] = 0;
    ncin = 0;
    cname = 0;
    if (csend(1, 1, "u", (uint32_t)C_REG) || csend(1, 0, "u", (uint32_t)C_SYNC)) { comp_lost("it does not listen"); return -EIO; }
    cstate = 1;
    return 0;
}

/* ------------------------------------------------------------ the calls */
struct opts { char token[64], stoken[64]; };
static void opt(void *d, const char *key, const char *vsig, struct dbr *v)
{
    struct opts *o = d;
    char *to = !strcmp(key, "handle_token") ? o->token : !strcmp(key, "session_handle_token") ? o->stoken : 0;
    if (!to || strcmp(vsig, "s")) return;
    const char *s = dbr_str(v);
    size_t k = 0;
    for (; *s && k + 1 < sizeof o->token; s++)          /* a token becomes part of a path: letters, digits and _ only */
        if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_') to[k++] = *s;
    to[k] = 0;
}
static void handle(char *out, size_t cap, const char *kind, uint32_t client, const char *token)    /* .../KIND/SENDER/TOKEN */
{
    char nm[24], snd[24];
    bus_name(client, nm, sizeof nm);
    size_t k = 0;
    for (const char *p = nm + 1; *p && k + 1 < sizeof snd; p++) snd[k++] = *p == '.' ? '_' : *p;
    snd[k] = 0;
    if (token[0]) ksnprintf(out, cap, DESKTOP "/%s/%s/%s", kind, snd, token);
    else ksnprintf(out, cap, DESKTOP "/%s/%s/dv%u", kind, snd, ++ntok);
}
static void ret_path(const struct dbm *m, const char *path)
{
    static struct dbw b;
    b.n = 0;
    b.bad = 0;
    dbw_str(&b, path);
    bus_return(m, "o", &b, -1);
}
static struct psess *sess_of(const struct dbm *m, const char *path)
{
    for (int i = 0; i < PS; i++) if (ps[i].owner && !strcmp(ps[i].path, path)) return ps[i].owner == m->from ? &ps[i] : 0;
    return 0;
}
static void props(const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    b.n = 0;
    b.bad = 0;
    const char *ifc = dbr_str(r);
    if (strcmp(m->path, DESKTOP) || strcmp(ifc, SC)) { bus_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "this portal has ScreenCast only"); return; }
    if (!strcmp(m->member, "GetAll")) {
        uint32_t d = dbw_arr(&b, '{');
        dbw_entry(&b, "version", "u"); dbw_u32(&b, 4);
        dbw_entry(&b, "AvailableSourceTypes", "u"); dbw_u32(&b, 1);              /* screens; no windows */
        dbw_entry(&b, "AvailableCursorModes", "u"); dbw_u32(&b, 1 | 2);          /* hidden, embedded: where dv-compositor draws it into the picture */
        dbw_arr_end(&b, d, '{');
        bus_return(m, "a{sv}", &b, -1);
        return;
    }
    if (strcmp(m->member, "Get")) { bus_error(m, "org.freedesktop.DBus.Error.PropertyReadOnly", "nothing here can be changed"); return; }
    const char *p = dbr_str(r);
    uint32_t v = !strcmp(p, "version") ? 4 : !strcmp(p, "AvailableSourceTypes") ? 1 : !strcmp(p, "AvailableCursorModes") ? 3 : 0;
    if (r->bad || !v) { bus_error(m, "org.freedesktop.DBus.Error.UnknownProperty", "no such property"); return; }
    dbw_sig(&b, "u");
    dbw_u32(&b, v);
    bus_return(m, "v", &b, -1);
}
void portal_call(const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    const char *ifc = m->iface ? m->iface : "", *mb = m->member;
    struct opts o;
    char req[128];
    memset(&o, 0, sizeof o);
    if (!strcmp(ifc, "org.freedesktop.DBus.Properties")) { props(m, r); return; }
    if (!strcmp(ifc, "org.freedesktop.DBus.Peer") && !strcmp(mb, "Ping")) { bus_return(m, "", 0, -1); return; }
    if (!strcmp(ifc, "org.freedesktop.DBus.Introspectable") && !strcmp(mb, "Introspect")) {
        b.n = 0;
        b.bad = 0;
        dbw_str(&b, "<node><interface name=\"" SC "\">"
                    "<method name=\"CreateSession\"><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                    "<method name=\"SelectSources\"><arg type=\"o\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                    "<method name=\"Start\"><arg type=\"o\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/>"
                    "<arg type=\"o\" direction=\"out\"/></method>"
                    "<method name=\"OpenPipeWireRemote\"><arg type=\"o\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"h\" direction=\"out\"/></method>"
                    "<property name=\"AvailableSourceTypes\" type=\"u\" access=\"read\"/><property name=\"AvailableCursorModes\" type=\"u\" access=\"read\"/>"
                    "<property name=\"version\" type=\"u\" access=\"read\"/></interface></node>");
        bus_return(m, "s", &b, -1);
        return;
    }
    if (!strcmp(ifc, "org.freedesktop.portal.Session") && !strcmp(mb, "Close")) {
        struct psess *s = sess_of(m, m->path);
        if (s) { s->req[0] = 0; sess_free(s, 0); }
        bus_return(m, "", 0, -1);
        return;
    }
    if (!strcmp(ifc, "org.freedesktop.portal.Request") && !strcmp(mb, "Close")) {
        for (int i = 0; i < PS; i++) if (ps[i].owner == m->from && ps[i].req[0] && !strcmp(ps[i].req, m->path)) {
            ps[i].req[0] = 0;                           /* it hears no answer, and the picker goes */
            if (ps[i].state == S_ASKING) { if (ps[i].grant) csend(ps[i].grant, 0, ""); ps[i].grant = 0; ps[i].state = S_SELECTED; }
        }
        bus_return(m, "", 0, -1);
        return;
    }
    if (strcmp(ifc, SC) || strcmp(m->path, DESKTOP)) { bus_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "this portal has ScreenCast only"); return; }

    if (!strcmp(mb, "CreateSession")) {
        struct psess *s = 0;
        dbr_dict(r, opt, &o);
        for (int i = 0; i < PS && !s; i++) if (!ps[i].owner) s = &ps[i];
        if (r->bad) { bus_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "a{sv} expected"); return; }
        if (!s) { bus_error(m, "org.freedesktop.DBus.Error.LimitsExceeded", "too many sessions"); return; }
        memset(s, 0, sizeof *s);
        s->owner = m->from;
        s->state = S_NEW;
        handle(s->path, sizeof s->path, "session", m->from, o.stoken);
        handle(s->req, sizeof s->req, "request", m->from, o.token);
        ret_path(m, s->req);
        b.n = 0;
        b.bad = 0;
        dbw_u32(&b, 0);
        uint32_t d = dbw_arr(&b, '{');
        dbw_entry(&b, "session_handle", "s");           /* a string, as xdg-desktop-portal sends it */
        dbw_str(&b, s->path);
        dbw_arr_end(&b, d, '{');
        bus_signal(s->owner, s->req, "org.freedesktop.portal.Request", "Response", "ua{sv}", &b);
        s->req[0] = 0;
        return;
    }
    if (strcmp(mb, "SelectSources") && strcmp(mb, "Start") && strcmp(mb, "OpenPipeWireRemote")) {
        bus_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "ScreenCast has no such method here");
        return;
    }
    const char *sp = dbr_str(r);
    struct psess *s = r->bad ? 0 : sess_of(m, sp);
    if (!s) { bus_error(m, "org.freedesktop.DBus.Error.AccessDenied", "no such session of yours"); return; }
    if (!strcmp(mb, "SelectSources")) {
        dbr_dict(r, opt, &o);
        handle(req, sizeof req, "request", m->from, o.token);
        ret_path(m, req);
        strlcpy(s->req, req, sizeof s->req);
        if (s->state == S_NEW) s->state = S_SELECTED;
        respond(s, s->state == S_SELECTED ? 0 : 2, 0);
        return;
    }
    if (!strcmp(mb, "Start")) {
        dbr_str(r);                                     /* parent_window: our picker is the compositor's own, in front of everything */
        dbr_dict(r, opt, &o);
        handle(req, sizeof req, "request", m->from, o.token);
        ret_path(m, req);
        strlcpy(s->req, req, sizeof s->req);
        int busy = 0;
        for (int i = 0; i < PS; i++) busy |= ps[i].owner && ps[i].state == S_ASKING;
        if (r->bad || busy || (s->state != S_NEW && s->state != S_SELECTED)) { respond(s, 2, 0); return; }
        s->state = S_ASKING;
        if (comp_open()) { respond(s, 2, 0); s->state = S_SELECTED; return; }
        ask(s);
        return;
    }
    if (!strcmp(mb, "OpenPipeWireRemote")) {
        if (s->state != S_STARTED) { bus_error(m, "org.freedesktop.portal.Error.NotAllowed", "the session has not been started"); return; }
        int fd = comp_socket();
        if (fd < 0) { bus_error(m, "org.freedesktop.portal.Error.Failed", "dv-compositor cannot be reached"); return; }
        b.n = 0;
        b.bad = 0;
        dbw_u32(&b, 0);                                 /* the first fd of the message */
        bus_return(m, "h", &b, fd);
    }
}
void portal_gone(uint32_t client)
{
    for (int i = 0; i < PS; i++) if (ps[i].owner == client) { ps[i].req[0] = 0; ps[i].owner = 0; sess_free(&ps[i], 0); }
}
