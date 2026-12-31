/* dc_bus.c -- screen-share: the session bus (D-Bus) of Discord's processes, served by the stayer inside the fence (dc_main.c), with one service besides
 * the bus itself: the desktop portal's ScreenCast (dc_portal.c).  docs/screen-sharing.md.
 *
 * WHY.  Discord shows a screen as it does on any Linux desktop with Wayland: it asks org.freedesktop.portal.Desktop on the session bus which screen,
 * and gets a PipeWire connection and a node.  DeviOS has no D-Bus, and the fence refuses the system's; so the stayer is a bus, at DC_BUS, which
 * DBUS_SESSION_BUS_ADDRESS names for Discord alone.
 *
 * WHAT IT IS.  Enough of a bus for the client libraries (zbus, libdbus, GDBus): the authentication (EXTERNAL or ANONYMOUS; unix fds), little-endian
 * messages (a big-endian one ends that connection), the driver org.freedesktop.DBus (Hello, match rules, names: the portal is :1.0, the only name with
 * an owner besides the driver; RequestName says yes and changes nothing) and the portal.  Nothing goes from one client to another: a call to any other
 * name gets ServiceUnknown, as on a bus where nobody has it, and a signal goes nowhere.  Every call gets an answer unless it asks for none: a program
 * that waits for one would wait for ever.
 *
 * WHO MAY CONNECT.  Discord's processes only: the PipeWire connection the portal hands out counts as Discord's in dv-compositor.  linux.ko already
 * keeps everybody outside off a large program's own sockets (ux_fence.c, fence_apart), and lets open files go among its own processes (fence_may_pass);
 * the bus looks once more: SO_PEERCRED must name the stayer or a process of its fence, or it is closed before a word.  The stayer is inside the fence
 * itself, where the fence's own call is refused (DVF_WHO: -EPERM); what tells it there is /proc, which shows a fenced program the processes of its own
 * fence and no others (fence_proc).  Build 304.9 asked DVF_WHO and so closed every connection of Discord's: "Portal not available" (peer_test.c).
 *
 * AS dc_pulse.c: nothing a client sends makes it crash (every length is looked at), a client that sends nonsense is closed, and one that does not read
 * what it is sent is closed when that passes BUS_OUT_MAX.  The stayer must never fall: when it ends, all of Discord ends. */
#include "discord.h"

#define NR_socket     41
#define NR_bind       49
#define NR_listen     50
#define NR_accept4   288
#define NR_sendmsg    46
#define NR_recvmsg    47
#define NR_getsockopt 55
#define BUS_CL        12                                /* connections at once */
#define BUS_IN_MAX    (64 * 1024)                       /* a message at most */
#define BUS_OUT_MAX   (1024 * 1024)                     /* not read yet, for one client */
#define BUS_FDS       8
#define DRIVER        "org.freedesktop.DBus"
#define PORTAL        "org.freedesktop.portal.Desktop"
#define NOTIF         "org.freedesktop.Notifications"   /* dc_notify.c: the desktop's toasts */
#define WATCHER       "org.kde.StatusNotifierWatcher"   /* dc_tray.c: Discord's icon in the taskbar's tray, while dv-compositor has one for it */

struct bmsg { struct bmsg *next; uint8_t *b; uint32_t n, off; int fd; };
struct bcl {
    int fd, run, unix_fds, hello, bad;
    uint32_t id;                                        /* its name is :1.id */
    uint8_t *in;
    uint32_t nin;
    char line[512];                                     /* the authentication's line so far */
    uint32_t nline;
    int got_nul;
    int fds[BUS_FDS], nfds;                             /* sent to us with a message: we keep none */
    struct bmsg *out, **tail;
    uint32_t outn, serial;
};
static struct bcl bcl[BUS_CL];
static int lfd = -1, nwho;
static int who[BUS_CL + 1];
static uint32_t next_id = 1;
static char guid[33];

/* ------------------------------------------------------------ reading what was sent */
void dbr_pad(struct dbr *r, uint32_t a)
{
    uint32_t to = (r->at + a - 1) & ~(a - 1);
    if (to > r->n || to < r->at) r->bad = 1; else r->at = to;
}
uint32_t dbr_u8(struct dbr *r)
{
    if (r->bad || r->at >= r->n) { r->bad = 1; return 0; }
    return r->b[r->at++];
}
uint32_t dbr_u32(struct dbr *r)
{
    uint32_t v = 0;
    dbr_pad(r, 4);
    if (r->bad || r->n - r->at < 4) { r->bad = 1; return 0; }
    memcpy(&v, r->b + r->at, 4);
    r->at += 4;
    return v;
}
static const char *dbr_text(struct dbr *r, uint32_t l)    /* l bytes and a NUL, none inside */
{
    if (r->bad || l >= r->n - r->at || r->b[r->at + l] || memchr(r->b + r->at, 0, l)) { r->bad = 1; return ""; }
    const char *s = (const char *)r->b + r->at;
    r->at += l + 1;
    return s;
}
const char *dbr_str(struct dbr *r) { uint32_t l = dbr_u32(r); return r->bad ? "" : dbr_text(r, l); }
const char *dbr_sig(struct dbr *r) { uint32_t l = dbr_u8(r); return r->bad ? "" : dbr_text(r, l); }
static uint32_t align_of(char t)
{
    return t == 'y' || t == 'g' || t == 'v' ? 1 : t == 'n' || t == 'q' ? 2 : t == 'x' || t == 't' || t == 'd' || t == '(' || t == '{' ? 8 : 4;
}
static const char *sig_next(const char *s, int depth)  /* the end of one complete type, from the signature alone; 0: not one */
{
    if (depth > 32 || !s) return 0;
    if (*s == 'a') return sig_next(s + 1, depth + 1);
    if (*s == '(') {
        for (s++; *s && *s != ')';) if (!(s = sig_next(s, depth + 1))) return 0;
        return *s ? s + 1 : 0;
    }
    if (*s == '{') {
        s = sig_next(sig_next(s + 1, depth + 1), depth + 1);
        return s && *s == '}' ? s + 1 : 0;
    }
    return *s && strchr("ybnqiuxtdsoghv", *s) ? s + 1 : 0;
}
const char *dbr_skip(struct dbr *r, const char *sig, int depth)     /* past one value of type sig: what follows it in sig; 0, r->bad: nonsense */
{
    if (depth > 32 || r->bad || !sig || !*sig) { r->bad = 1; return 0; }
    char t = *sig++;
    uint32_t a = align_of(t);
    switch (t) {
    case 'y': dbr_u8(r); return sig;
    case 'b': case 'i': case 'u': case 'h': dbr_u32(r); return sig;
    case 'n': case 'q': case 'x': case 't': case 'd':
        dbr_pad(r, a);
        if (r->bad || r->n - r->at < a) { r->bad = 1; return 0; }
        r->at += a;
        return sig;
    case 's': case 'o': dbr_str(r); return sig;
    case 'g': dbr_sig(r); return sig;
    case 'v': {
        const char *vs = dbr_sig(r), *e = r->bad ? 0 : dbr_skip(r, vs, depth + 1);
        if (!e || *e) { r->bad = 1; return 0; }        /* a variant holds one complete type */
        return sig;
    }
    case 'a': {
        uint32_t len = dbr_u32(r);
        const char *end = sig_next(sig, depth + 1);
        dbr_pad(r, align_of(*sig));
        if (r->bad || !end || len > r->n - r->at) { r->bad = 1; return 0; }
        uint32_t stop = r->at + len;
        while (!r->bad && r->at < stop) if (dbr_skip(r, sig, depth + 1) != end) r->bad = 1;
        if (r->at != stop) r->bad = 1;
        return r->bad ? 0 : end;
    }
    case '(': case '{':
        dbr_pad(r, 8);
        while (!r->bad && *sig && *sig != (t == '(' ? ')' : '}')) sig = dbr_skip(r, sig, depth + 1);
        if (r->bad || !sig || !*sig) { r->bad = 1; return 0; }
        return sig + 1;
    }
    r->bad = 1;
    return 0;
}
/* an a{sv}: f is called with each key, the value's signature and the reader at the value; what it does not read is skipped */
void dbr_dict(struct dbr *r, void (*f)(void *d, const char *key, const char *vsig, struct dbr *r), void *d)
{
    uint32_t len = dbr_u32(r);
    dbr_pad(r, 8);
    if (r->bad || len > r->n - r->at) { r->bad = 1; return; }
    uint32_t stop = r->at + len;
    while (!r->bad && r->at < stop) {
        dbr_pad(r, 8);
        const char *k = dbr_str(r), *vs = dbr_sig(r);
        if (r->bad) return;
        struct dbr v = *r;
        f(d, k, vs, &v);
        const char *e = dbr_skip(r, vs, 1);
        if (!e || *e) r->bad = 1;
    }
    if (r->at != stop) r->bad = 1;
}

/* ------------------------------------------------------------ writing */
void dbw_pad(struct dbw *w, uint32_t a) { while (w->n % a) dbw_u8(w, 0); }
void dbw_u8(struct dbw *w, uint32_t v) { if (w->n >= sizeof w->b) w->bad = 1; else w->b[w->n++] = (uint8_t)v; }
void dbw_u32(struct dbw *w, uint32_t v)
{
    dbw_pad(w, 4);
    if (sizeof w->b - w->n < 4) { w->bad = 1; return; }
    memcpy(w->b + w->n, &v, 4);
    w->n += 4;
}
static void dbw_bytes(struct dbw *w, const char *s, uint32_t l)
{
    if (sizeof w->b - w->n < l + 1) { w->bad = 1; return; }
    memcpy(w->b + w->n, s, l);
    w->b[w->n + l] = 0;
    w->n += l + 1;
}
void dbw_str(struct dbw *w, const char *s) { uint32_t l = (uint32_t)strlen(s); dbw_u32(w, l); dbw_bytes(w, s, l); }
void dbw_sig(struct dbw *w, const char *s) { uint32_t l = (uint32_t)strlen(s); if (l > 255) { w->bad = 1; return; } dbw_u8(w, l); dbw_bytes(w, s, l); }
uint32_t dbw_arr(struct dbw *w, char elem)               /* an array begins: give dbw_arr_end what this returns */
{
    dbw_u32(w, 0);
    uint32_t at = w->n - 4;
    dbw_pad(w, align_of(elem));
    return at;
}
void dbw_arr_end(struct dbw *w, uint32_t at, char elem)
{
    uint32_t start = (at + 4 + align_of(elem) - 1) & ~(align_of(elem) - 1), len = w->n - start;
    if (!w->bad && at + 4 <= w->n) memcpy(w->b + at, &len, 4);
}
void dbw_entry(struct dbw *w, const char *key, const char *vsig)    /* {sv}: the key and the variant's signature; its value follows */
{
    dbw_pad(w, 8);
    dbw_str(w, key);
    dbw_sig(w, vsig);
}

/* ------------------------------------------------------------ sending */
static struct bcl *by_id(uint32_t id)
{
    for (int i = 0; i < BUS_CL; i++) if (bcl[i].fd >= 0 && bcl[i].run && bcl[i].id == id) return &bcl[i];
    return 0;
}
const char *bus_name(uint32_t id, char *b, size_t cap) { ksnprintf(b, cap, ":1.%u", id); return b; }
static void field(struct dbw *h, int code, const char *sig, const char *s, uint32_t u)
{
    dbw_pad(h, 8);
    dbw_u8(h, (uint32_t)code);
    dbw_sig(h, sig);
    if (sig[0] == 'u') dbw_u32(h, u); else if (sig[0] == 'g') dbw_sig(h, s); else dbw_str(h, s);
}
static void cl_flush(struct bcl *c)
{
    while (c->out && !c->bad) {
        struct bmsg *m = c->out;
        long r;
        struct { void *base; size_t len; } iov = { m->b + m->off, m->n - m->off };
        uint64_t cm[3] = { 20, 0x100000001ull, 0 };     /* cmsghdr: len 20, SOL_SOCKET, SCM_RIGHTS; the fd */
        struct { void *name; uint32_t namelen; uint32_t pad0; void *iov; size_t iovlen; void *control; size_t controllen; int flags; } mh;
        memset(&mh, 0, sizeof mh);
        mh.iov = &iov;
        mh.iovlen = 1;
        if (!m->off && m->fd >= 0) {
            memcpy((uint8_t *)cm + 16, &m->fd, 4);
            mh.control = cm;
            mh.controllen = 24;
        }
        r = dv_syscall(NR_sendmsg, c->fd, (long)&mh, 0x4000, 0, 0, 0);    /* MSG_NOSIGNAL */
        if (r == -EINTR) continue;
        if (r == -EAGAIN) return;
        if (r <= 0) { c->bad = 1; return; }
        if (m->fd >= 0) { dv_close(m->fd); m->fd = -1; }  /* it has gone with the first piece */
        m->off += (uint32_t)r;
        if (m->off < m->n) continue;
        c->outn -= m->n;
        c->out = m->next;
        if (!c->out) c->tail = &c->out;
        kmfree(m->b);
        kmfree(m);
    }
}
static void queue(struct bcl *c, const uint8_t *b, uint32_t n, int fd)
{
    struct bmsg *m = kmalloc(sizeof *m);
    uint8_t *p = m ? kmalloc(n) : 0;
    if (!p || c->outn + n > BUS_OUT_MAX) {
        kmfree(m);
        if (fd >= 0) dv_close(fd);
        c->bad = 1;
        return;
    }
    memcpy(p, b, n);
    m->next = 0; m->b = p; m->n = n; m->off = 0; m->fd = fd;
    *c->tail = m;
    c->tail = &m->next;
    c->outn += n;
    cl_flush(c);
}
/* a message to client `to`: type 2 return, 3 error, 4 signal; fd: one to go with it (it is ours from here on), or -1 */
static uint32_t post(struct bcl *c, int type, uint32_t reply, const char *sender, const char *path, const char *iface, const char *member,
                     const char *err, const char *sig, const struct dbw *body, int fd)
{
    static struct dbw h;
    char me[24];
    if (!c || c->bad) { if (fd >= 0) dv_close(fd); return 0; }
    if (fd >= 0 && !c->unix_fds) { dv_close(fd); fd = -1; type = 3; err = "org.freedesktop.DBus.Error.NotSupported"; sig = "s"; body = 0; }
    h.n = 0;
    h.bad = 0;
    dbw_u8(&h, 'l'); dbw_u8(&h, (uint32_t)type); dbw_u8(&h, type == 1 ? 0 : 1); dbw_u8(&h, 1);   /* little-endian, NO_REPLY_EXPECTED (a call: 0), version 1 */
    dbw_u32(&h, body && sig && sig[0] ? body->n : 0);
    dbw_u32(&h, ++c->serial ? c->serial : ++c->serial);
    uint32_t at = dbw_arr(&h, '(');
    if (path) field(&h, 1, "o", path, 0);
    if (iface) field(&h, 2, "s", iface, 0);
    if (member) field(&h, 3, "s", member, 0);
    if (err) field(&h, 4, "s", err, 0);
    if (reply) field(&h, 5, "u", 0, reply);
    field(&h, 6, "s", bus_name(c->id, me, sizeof me), 0);
    field(&h, 7, "s", sender, 0);
    if (sig && sig[0]) field(&h, 8, "g", sig, 0);
    if (fd >= 0) field(&h, 9, "u", 0, 1);
    dbw_arr_end(&h, at, '(');
    dbw_pad(&h, 8);
    if (body && sig && sig[0]) {
        if (h.n + body->n > sizeof h.b) h.bad = 1;
        else { memcpy(h.b + h.n, body->b, body->n); h.n += body->n; }
    }
    if (h.bad || (body && body->bad)) { klog(KLOG_WARN, "discord bus: a message too long, not sent"); if (fd >= 0) dv_close(fd); return 0; }
    uint32_t serial = c->serial;
    queue(c, h.b, h.n, fd);
    return c->bad ? 0 : serial;
}
static const char *answerer(const struct dbm *m) { return m->dest && !strcmp(m->dest, DRIVER) ? DRIVER : ":1.0"; }
void bus_return(const struct dbm *m, const char *sig, const struct dbw *body, int fd)
{
    if (m->flags & 1) { if (fd >= 0) dv_close(fd); return; }    /* NO_REPLY_EXPECTED */
    post(by_id(m->from), 2, m->serial, answerer(m), 0, 0, 0, 0, sig, body, fd);
}
void bus_error(const struct dbm *m, const char *name, const char *text)
{
    static struct dbw b;
    if (m->flags & 1) return;
    b.n = 0;
    b.bad = 0;
    dbw_str(&b, text);
    post(by_id(m->from), 3, m->serial, answerer(m), 0, 0, 0, name, "s", &b, -1);
}
void bus_signal(uint32_t to, const char *path, const char *iface, const char *member, const char *sig, const struct dbw *body)
{
    post(by_id(to), 4, 0, ":1.0", path, iface, member, 0, sig, body, -1);
}
/* dc_tray.c: a call of ours to a client's object (Discord's StatusNotifierItem and its menu): its serial, which its answer names; 0: not sent */
uint32_t bus_call(uint32_t to, const char *path, const char *iface, const char *member, const char *sig, const struct dbw *body)
{
    return post(by_id(to), 1, 0, ":1.0", path, iface, member, 0, sig, body, -1);
}

/* ------------------------------------------------------------ the driver */
static int has_owner(const char *n, uint32_t *id)
{
    *id = 0;
    if (!strcmp(n, DRIVER) || !strcmp(n, PORTAL) || !strcmp(n, NOTIF) || !strcmp(n, ":1.0")) return 1;
    if (!strcmp(n, WATCHER)) return tray_there();       /* no tray to show it in: Discord keeps its window (no "minimize to tray" without a way back) */
    if (strncmp(n, ":1.", 3)) return 0;
    uint32_t v = 0;
    const char *p = n + 3;
    for (; *p >= '0' && *p <= '9' && v < 100000000u; p++) v = v * 10 + (uint32_t)(*p - '0');
    if (*p || p == n + 3 || !by_id(v)) return 0;
    *id = v;
    return 1;
}
static void driver(struct bcl *c, const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    char nm[24];
    const char *mb = m->member, *ifc = m->iface ? m->iface : DRIVER;
    uint32_t id;
    b.n = 0;
    b.bad = 0;
    if (!strcmp(ifc, "org.freedesktop.DBus.Peer")) {
        if (!strcmp(mb, "Ping")) { bus_return(m, "", 0, -1); return; }
        if (!strcmp(mb, "GetMachineId")) { dbw_str(&b, guid); bus_return(m, "s", &b, -1); return; }
    }
    if (strcmp(ifc, DRIVER)) { bus_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "the bus has no such interface"); return; }
    if (!strcmp(mb, "Hello")) {
        if (c->hello) { bus_error(m, "org.freedesktop.DBus.Error.Failed", "Hello again"); return; }
        c->hello = 1;
        dbw_str(&b, bus_name(c->id, nm, sizeof nm));
        bus_return(m, "s", &b, -1);
        post(c, 4, 0, DRIVER, "/org/freedesktop/DBus", DRIVER, "NameAcquired", 0, "s", &b, -1);
        return;
    }
    if (!strcmp(mb, "AddMatch") || !strcmp(mb, "RemoveMatch")) { dbr_str(r); bus_return(m, "", 0, -1); return; }   /* signals go to whom they are for */
    if (!strcmp(mb, "GetNameOwner")) {
        const char *n = dbr_str(r);
        if (r->bad || !has_owner(n, &id)) { bus_error(m, "org.freedesktop.DBus.Error.NameHasNoOwner", "nobody has that name"); return; }
        dbw_str(&b, !strcmp(n, DRIVER) ? DRIVER : id ? n : ":1.0");
        bus_return(m, "s", &b, -1);
        return;
    }
    if (!strcmp(mb, "NameHasOwner")) { const char *n = dbr_str(r); dbw_u32(&b, !r->bad && has_owner(n, &id)); bus_return(m, "b", &b, -1); return; }
    if (!strcmp(mb, "StartServiceByName")) {
        const char *n = dbr_str(r);
        if (r->bad || !has_owner(n, &id)) { bus_error(m, "org.freedesktop.DBus.Error.ServiceUnknown", "no such service here"); return; }
        dbw_u32(&b, 2);                                   /* DBUS_START_REPLY_ALREADY_RUNNING */
        bus_return(m, "u", &b, -1);
        return;
    }
    if (!strcmp(mb, "ListNames") || !strcmp(mb, "ListActivatableNames")) {
        uint32_t at = dbw_arr(&b, 's');
        dbw_str(&b, DRIVER);
        if (mb[4] == 'N') {
            dbw_str(&b, PORTAL);
            dbw_str(&b, NOTIF);
            if (tray_there()) dbw_str(&b, WATCHER);
            dbw_str(&b, ":1.0");
            for (int i = 0; i < BUS_CL; i++) if (bcl[i].fd >= 0 && bcl[i].run) dbw_str(&b, bus_name(bcl[i].id, nm, sizeof nm));
        }
        dbw_arr_end(&b, at, 's');
        bus_return(m, "as", &b, -1);
        return;
    }
    if (!strcmp(mb, "ReleaseName")) { const char *n = dbr_str(r); if (!r->bad) tray_released(c->id, n); }     /* an item's name: its icon goes */
    if (!strcmp(mb, "RequestName") || !strcmp(mb, "ReleaseName")) { dbw_u32(&b, 1); bus_return(m, "u", &b, -1); return; }   /* yes: nobody else asks */
    if (!strcmp(mb, "GetId")) { dbw_str(&b, guid); bus_return(m, "s", &b, -1); return; }
    bus_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "the bus does not have that");
}

/* ------------------------------------------------------------ a whole message */
static int parse(const uint8_t *p, uint32_t n, struct dbm *m, struct dbr *body)
{
    struct dbr r = { p, n, 12, 0 };
    memset(m, 0, sizeof *m);
    m->type = p[1];
    m->flags = p[2];
    memcpy(&m->serial, p + 8, 4);
    uint32_t flen = dbr_u32(&r), stop = r.at + flen;
    if (p[0] != 'l' || p[3] != 1 || !m->serial || m->type < 1 || m->type > 4 || stop > n) return -1;
    while (!r.bad && r.at < stop) {
        dbr_pad(&r, 8);
        uint32_t code = dbr_u8(&r);
        const char *vs = dbr_sig(&r);
        if (r.bad) return -1;
        if (code >= 1 && code <= 9) {                       /* PATH o, INTERFACE MEMBER ERROR_NAME s, REPLY_SERIAL u, DESTINATION SENDER s, SIGNATURE g, UNIX_FDS u */
            char t = code == 1 ? 'o' : code == 5 || code == 9 ? 'u' : code == 8 ? 'g' : 's';
            if (vs[0] != t || vs[1]) return -1;
            if (t == 'u') { uint32_t v = dbr_u32(&r); if (code == 5) m->reply = v; else m->nfds = v; }
            else if (t == 'g') m->sig = dbr_sig(&r);
            else {
                const char *s = dbr_str(&r);
                if (code == 1) m->path = s; else if (code == 2) m->iface = s; else if (code == 3) m->member = s;
                else if (code == 4) m->err = s; else if (code == 6) m->dest = s; else m->sender = s;
            }
        } else if (!dbr_skip(&r, vs, 1)) return -1;
    }
    if (r.bad || r.at != stop) return -1;
    if (!m->sig) m->sig = "";
    if ((m->type == 1 && (!m->path || !m->member)) || (m->type == 4 && (!m->path || !m->iface || !m->member))) return -1;
    uint32_t hend = (stop + 7) & ~7u;
    body->b = p + hend;
    body->n = n - hend;
    body->at = 0;
    body->bad = 0;
    return 0;
}
static void deliver(struct bcl *c, const uint8_t *p, uint32_t n)
{
    struct dbm m;
    struct dbr body;
    if (parse(p, n, &m, &body)) { c->bad = 1; return; }
    m.from = c->id;
    if (!c->hello && !(m.type == 1 && m.dest && !strcmp(m.dest, DRIVER) && !strcmp(m.member, "Hello"))) { c->bad = 1; return; }   /* Hello first */
    if (m.type == 2 || m.type == 3) { tray_reply(&m, &body); return; }    /* answers: only the tray calls clients (dc_tray.c) */
    if (m.type == 4) { tray_signal(&m, &body); return; }                   /* signals: the tray hears its items' (NewIcon ...); else nobody */
    if (!m.dest) { bus_error(&m, "org.freedesktop.DBus.Error.ServiceUnknown", "a call needs a destination"); return; }
    if (!strcmp(m.dest, DRIVER)) driver(c, &m, &body);
    else if (!strcmp(m.dest, WATCHER) || (!strcmp(m.dest, ":1.0") && m.path && !strcmp(m.path, "/StatusNotifierWatcher"))) tray_call(&m, &body);
    else if (!strcmp(m.dest, NOTIF) || (!strcmp(m.dest, ":1.0") && m.iface && !strcmp(m.iface, NOTIF))) notif_call(&m, &body);
    else if (!strcmp(m.dest, PORTAL) || !strcmp(m.dest, ":1.0")) portal_call(&m, &body);
    else bus_error(&m, "org.freedesktop.DBus.Error.ServiceUnknown", "nobody on this bus has that name");
}

/* ------------------------------------------------------------ the authentication: lines, then BEGIN */
static void say_line(struct bcl *c, const char *s) { queue(c, (const uint8_t *)s, (uint32_t)strlen(s), -1); }
static void auth_line(struct bcl *c, char *l)
{
    char b[64];
    if (!strncmp(l, "AUTH ", 5)) {
        char *mech = l + 5, *arg = strchr(mech, ' ');
        if (arg) *arg++ = 0;
        if (strcmp(mech, "EXTERNAL") && strcmp(mech, "ANONYMOUS")) { say_line(c, "REJECTED EXTERNAL ANONYMOUS\r\n"); return; }
        if (!arg && !strcmp(mech, "EXTERNAL")) { say_line(c, "DATA\r\n"); return; }     /* it says its uid next, or nothing */
        ksnprintf(b, sizeof b, "OK %s\r\n", guid);
        say_line(c, b);
    } else if (!strcmp(l, "AUTH")) say_line(c, "REJECTED EXTERNAL ANONYMOUS\r\n");
    else if (!strncmp(l, "DATA", 4)) { ksnprintf(b, sizeof b, "OK %s\r\n", guid); say_line(c, b); }
    else if (!strcmp(l, "NEGOTIATE_UNIX_FD")) { c->unix_fds = 1; say_line(c, "AGREE_UNIX_FD\r\n"); }
    else if (!strcmp(l, "BEGIN")) c->run = 1;
    else if (!strcmp(l, "CANCEL") || !strncmp(l, "ERROR", 5)) say_line(c, "REJECTED EXTERNAL ANONYMOUS\r\n");
    else say_line(c, "ERROR \"not understood\"\r\n");
}
static void cl_end(struct bcl *c)
{
    if (c->run) { portal_gone(c->id); notif_gone(c->id); tray_gone(c->id); }
    while (c->out) { struct bmsg *m = c->out; c->out = m->next; if (m->fd >= 0) dv_close(m->fd); kmfree(m->b); kmfree(m); }
    while (c->nfds) dv_close(c->fds[--c->nfds]);
    kmfree(c->in);
    dv_close(c->fd);
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->tail = &c->out;
}
static void cl_read(struct bcl *c)
{
    for (int rounds = 0; rounds < 16 && !c->bad; rounds++) {
        uint64_t cm[2 + BUS_FDS / 2 + 2];
        struct { void *base; size_t len; } iov;
        struct { void *name; uint32_t namelen; uint32_t pad0; void *iov; size_t iovlen; void *control; size_t controllen; int flags; } mh;
        if (c->nin >= BUS_IN_MAX) { c->bad = 1; return; }
        iov.base = c->in + c->nin;
        iov.len = BUS_IN_MAX - c->nin;
        memset(&mh, 0, sizeof mh);
        mh.iov = &iov;
        mh.iovlen = 1;
        mh.control = cm;
        mh.controllen = sizeof cm;
        long r = dv_syscall(NR_recvmsg, c->fd, (long)&mh, 0x40000000, 0, 0, 0);     /* MSG_CMSG_CLOEXEC */
        if (r == -EINTR) continue;
        if (r == -EAGAIN) break;
        if (r <= 0) { c->bad = 1; return; }
        for (size_t o = 0; o + 16 <= mh.controllen;) {   /* fds that came: kept until their message is read, then closed */
            uint64_t len;
            int lv, ty;
            memcpy(&len, (uint8_t *)cm + o, 8); memcpy(&lv, (uint8_t *)cm + o + 8, 4); memcpy(&ty, (uint8_t *)cm + o + 12, 4);
            if (len < 16 || o + len > mh.controllen) break;
            for (size_t k = 16; lv == 1 && ty == 1 && k + 4 <= len; k += 4) {
                int fd;
                memcpy(&fd, (uint8_t *)cm + o + k, 4);
                if (c->nfds < BUS_FDS) c->fds[c->nfds++] = fd; else dv_close(fd);
            }
            o += (len + 7) & ~(uint64_t)7;
        }
        c->nin += (uint32_t)r;
        uint32_t at = 0;
        while (!c->run && !c->bad && at < c->nin) {      /* the authentication: a NUL, then lines */
            uint8_t ch = c->in[at++];
            if (!c->got_nul) { if (ch) c->bad = 1; c->got_nul = 1; continue; }
            if (ch == '\n') {
                if (c->nline && c->line[c->nline - 1] == '\r') c->nline--;
                c->line[c->nline] = 0;
                c->nline = 0;
                auth_line(c, c->line);
            } else if (c->nline + 1 >= sizeof c->line || ch < 0x20) {
                if (ch != '\r' || c->nline + 1 >= sizeof c->line) c->bad = 1; else c->line[c->nline++] = (char)ch;
            } else c->line[c->nline++] = (char)ch;
        }
        while (c->run && !c->bad && c->nin - at >= 16) {    /* messages */
            uint32_t blen, flen;
            memcpy(&blen, c->in + at + 4, 4);
            memcpy(&flen, c->in + at + 12, 4);
            if (c->in[at] != 'l' || blen > BUS_IN_MAX || flen > BUS_IN_MAX) { c->bad = 1; break; }
            uint32_t need = ((16 + flen + 7) & ~7u) + blen;
            if (need > BUS_IN_MAX) { c->bad = 1; break; }
            if (c->nin - at < need) break;
            deliver(c, c->in + at, need);
            at += need;
            while (c->nfds) dv_close(c->fds[--c->nfds]);    /* nothing here takes an fd */
        }
        if (at) { memmove(c->in, c->in + at, c->nin - at); c->nin -= at; }
    }
}
static int peer_ok(int fd)
{
    struct { int pid, uid, gid; } cr = { 0, 0, 0 };
    uint32_t len = sizeof cr;
    char p[40];
    if (dv_syscall(NR_getsockopt, fd, 1, 17, (long)&cr, (long)&len, 0) < 0 || cr.pid <= 0) return 0;     /* SOL_SOCKET, SO_PEERCRED */
    int me = dv_getpid();
#ifdef DC_BUS_TEST
    return 1;                                           /* no fence there (peer_test.c checks this function) */
#endif
    if (cr.pid == me) return 1;
    long who = dv_fence(DVF_WHO, cr.pid);
    if (who != -EPERM) return who == me;                /* the stayer outside a fence: the fence says whose the process is */
    ksnprintf(p, sizeof p, "/proc/%d/status", cr.pid);  /* inside it: there only for a process of this fence */
    int f = dv_open(p, 0, 0);
    if (f < 0) return 0;
    dv_close(f);
    return 1;
}

/* ------------------------------------------------------------ the stayer's wait */
int bus_open(const char *path)
{
    struct { uint16_t fam; char name[108]; } a = { 1, "" };
    long r;
    uint8_t rnd[16];
    for (int i = 0; i < BUS_CL; i++) { memset(&bcl[i], 0, sizeof bcl[i]); bcl[i].fd = -1; bcl[i].tail = &bcl[i].out; }
    if (strlcpy(a.name, path, sizeof a.name) >= sizeof a.name) return -ENAMETOOLONG;
    if (dv_syscall(318, (long)rnd, sizeof rnd, 0, 0, 0, 0) != (long)sizeof rnd) {      /* getrandom: the bus's id */
        uint64_t t = clock_ms() * 2654435761u ^ (uint64_t)dv_getpid();
        for (int i = 0; i < 16; i++) rnd[i] = (uint8_t)(t >> (i % 8 * 8)) ^ (uint8_t)i;
    }
    for (int i = 0; i < 16; i++) { guid[2 * i] = "0123456789abcdef"[rnd[i] >> 4]; guid[2 * i + 1] = "0123456789abcdef"[rnd[i] & 15]; }
    guid[32] = 0;
    int fd = (int)dv_syscall(NR_socket, 1, 1 | DV_O_NONBLOCK | DV_O_CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) return fd;
    dv_unlink(path);
    if ((r = dv_syscall(NR_bind, fd, (long)&a, sizeof a, 0, 0, 0)) < 0 || (r = dv_syscall(NR_listen, fd, 8, 0, 0, 0, 0)) < 0) { dv_close(fd); return (int)r; }
    lfd = fd;
    return 0;
}
static int nportal;                                     /* of bus_fds' fds: the portal's, then the tray's */
int bus_fds(struct dv_pollfd *q, int cap)
{
    int n = 0;
    nwho = 0;
    nportal = 0;
    if (lfd < 0) return 0;
    notif_tick();
    if (n < cap) { q[n].fd = lfd; q[n].events = DV_POLLIN; q[n].revents = 0; who[nwho++] = -1; n++; }
    for (int i = 0; i < BUS_CL && n < cap; i++) if (bcl[i].fd >= 0) {
        q[n].fd = bcl[i].fd; q[n].events = (short)(DV_POLLIN | (bcl[i].out ? DV_POLLOUT : 0)); q[n].revents = 0; who[nwho++] = i; n++; }
    nportal = portal_fds(q + n, cap - n);
    return n + nportal + tray_fds(q + n + nportal, cap - n - nportal);
}
void bus_ready(const struct dv_pollfd *q, int n)
{
    int k = n < nwho ? n : nwho;
    for (int i = 0; i < k; i++) {
        if (!q[i].revents) continue;
        if (who[i] >= 0) {
            struct bcl *c = &bcl[who[i]];
            if (c->fd != q[i].fd) continue;
            if (q[i].revents & DV_POLLOUT) cl_flush(c);
            if (q[i].revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR)) cl_read(c);
            continue;
        }
        int fd = (int)dv_syscall(NR_accept4, lfd, 0, 0, DV_O_NONBLOCK | DV_O_CLOEXEC, 0, 0), s = 0;
        if (fd < 0) continue;
        while (s < BUS_CL && bcl[s].fd >= 0) s++;
        uint8_t *in = s < BUS_CL && peer_ok(fd) ? kmalloc(BUS_IN_MAX) : 0;
        if (!in) {
            if (s < BUS_CL) klog(KLOG_WARN, "discord bus: a connection from outside Discord's fence, closed");
            dv_close(fd);
            continue;
        }
        memset(&bcl[s], 0, sizeof bcl[s]);
        bcl[s].fd = fd;
        bcl[s].in = in;
        bcl[s].tail = &bcl[s].out;
        bcl[s].id = next_id++;
    }
    if (n > nwho) portal_ready(q + nwho, nportal < n - nwho ? nportal : n - nwho);
    if (n > nwho + nportal) tray_ready(q + nwho + nportal, n - nwho - nportal);
    for (int i = 0; i < BUS_CL; i++) if (bcl[i].fd >= 0) { cl_flush(&bcl[i]); if (bcl[i].bad) cl_end(&bcl[i]); }
}
