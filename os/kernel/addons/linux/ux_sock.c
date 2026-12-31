/* ux_sock.c -- sockets for Linux programs.  Part of
 * linux.ko (linux_mod.c); the kernel's own socket API
 * (usock_*, for the in-kernel Wayland server) is gone: dv-compositor uses
 * real sockets, and wl.h's usock_* are its own (user/comp/comp_sys.c).
 *
 * AF_UNIX: SOCK_STREAM, SOCK_SEQPACKET and SOCK_DGRAM; socketpair; bind,
 * listen, connect, accept on file system paths and abstract names; sendmsg
 * and recvmsg with SCM_RIGHTS (fds travel as open-file references) and
 * SCM_CREDENTIALS; SO_PEERCRED, SO_PASSCRED and the usual options; shutdown;
 * nonblocking mode, MSG_DONTWAIT/PEEK/WAITALL/TRUNC/NOSIGNAL/CMSG_CLOEXEC.
 *
 * AF_INET / AF_INET6 (v4-mapped addresses and ::1): TCP and UDP.  Traffic
 * to this machine (127.0.0.0/8, ::1, the interfaces' own addresses) never
 * reaches the IP stack: it uses the same in-memory connections as AF_UNIX.
 * Everything else goes through the OS's own stack (net_sock.c: net_socket,
 * net_connect, net_listen/net_accept, net_send/recv, net_sendto/recvfrom).
 *
 * Every socket is a struct usock.  A program's socket is owned by its open
 * file (kobj.h, released when the last fd goes).  Connections not accepted yet are owned by
 * their listener's queue.  Peers point at each other and are detached when
 * either side goes.  Messages carry their data, the fds sent with them
 * (struct pfile references) and the sender's credentials and name.
 *
 * All of this runs on CPU 0: a program's K task (may block, signal-aware)
 * or task 0 (the Wayland server: never blocks). */
#include "uproc.h"
#include "linux_int.h"
#include "kobj.h"
#include "proc.h"
#include "r3apps.h"
#include "ux_int.h"
#include "net.h"
#include "clock.h"
#include "debug.h"
#include "dvnet.h"          /* interface ioctls, ICMP sockets */

#define AF_UNIX   1
#define AF_INET   2
#define AF_INET6  10
#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_SEQPACKET 5
#define SOCK_NONBLOCK  04000
#define SOCK_CLOEXEC   02000000
#define MSG_OOB        0x01
#define MSG_PEEK       0x02
#define MSG_CTRUNC     0x08
#define MSG_TRUNC      0x20
#define MSG_DONTWAIT   0x40
#define MSG_EOR        0x80
#define MSG_WAITALL    0x100
#define MSG_NOSIGNAL   0x4000
#define MSG_CMSG_CLOEXEC 0x40000000
#define SOL_SOCKET     1
#define SCM_RIGHTS     1
#define SCM_CREDENTIALS 2
#define ENOPROTOOPT    92
#define EPROTOTYPE     91
#define EDESTADDRREQ   89
#define ESOCKTNOSUPPORT 94
#define SCM_MAX_FD     253
#define UNIX_BUF       212992u          /* a receive queue's byte limit (Linux's default) */
#define DGRAM_QMAX     64               /* datagrams queued per socket */
#define PIECE          65536u
#define EPHEM_LO       32768
#define EPHEM_HI       60999

#define ST_NEW        0
#define ST_LISTEN     1
#define ST_CONNECTING 2
#define ST_CONNECTED  3
#define ST_CLOSED     4                  /* was connected; the peer is gone or reset */

struct saddr {
    int kind;                            /* 0 none, 1 unix path, 2 unix abstract, 3 inet */
    int len;                             /* unix: name bytes (abstract: without the leading 0) */
    char name[108];
    uint8_t ip[16];                      /* inet: IPv6 form (v4 = ::ffff:a.b.c.d) */
    uint16_t port;
};

struct umsg {
    struct umsg *next;
    uint32_t len, off;
    struct pfile **fds;
    int nfds;
    int has_cred, cpid, cuid, cgid;
    struct saddr from;
    uint8_t data[];
};

struct usock {
    int family, type, proto;
    int state;
    int kernel;                          /* the fenced app it counts for (fence_owner), 0 = none */
    struct saddr name;                   /* bound name (or autobound); accepted sockets: the listener's */
    int bound;                           /* the name is in the registry (bind, autobind) */
    struct saddr pname;                  /* the peer's name */
    struct usock *peer;                  /* stream/seqpacket: the other end; dgram: the connected peer */
    struct umsg *rq, *rq_tail;
    uint32_t rq_bytes, rq_n;
    uint32_t rcvbuf, sndbuf;             /* as set (reported doubled, as Linux) */
    int shut_rd, shut_wr;                /* our shutdowns */
    int peer_eof;                        /* the peer will send nothing more */
    int peer_gone;                       /* writes fail with EPIPE */
    int dgram_lost;                      /* dgram: the connected peer closed (the next send: ECONNREFUSED) */
    int err;                             /* SO_ERROR */
    struct usock *acq, *acq_tail;        /* listener: connections not accepted yet */
    int nacq, backlog;
    struct usock *listener;              /* a pending connection: its listener */
    struct usock *acq_next;
    int pid, peer_pid, has_peer;         /* credentials: ours, the peer's */
    int passcred, reuseaddr, reuseport, keepalive, v6only, nodelay, broadcast, oobinline, rcvlowat;
    uint32_t rcvtimeo_ms, sndtimeo_ms;
    uint32_t seq_in, seq_out;
    struct waitq q;
    struct usock *next_all;
    /* the IP stack */
    int ns;                              /* net_sock, -1 none */
    int ns_last;                         /* last net_sock_poll (the watcher kicks on change) */
    int conn_task;                       /* a nonblocking connect in progress */
    uint32_t conn_ip;
    uint16_t conn_port;
    int icmp;                            /* 1 raw ICMP socket, 2 ping socket (type is SOCK_DGRAM) */
};

static struct usock *all_socks;
/* windscribe: netlink sockets (ux_netlink.c) and SO_MARK.  struct usock keeps its form (a live update keeps the open
 * sockets): a mark stands beside it here until the socket has its net.ko socket, which then carries it (netvpn.h) */
static long nl_socket(struct uthread *t, int type, int proto, int flags);
static long nl_sys(struct uthread *t, long nr, int fd, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
extern const struct kobj_ops nl_ops;
#define US_MARKS 32
static struct { struct usock *s; uint32_t mark; } us_marks[US_MARKS];
static uint32_t us_mark_of(struct usock *s)
{
    for (int i = 0; i < US_MARKS; i++) if (us_marks[i].s == s) return us_marks[i].mark;
    return 0;
}
static int us_mark_set(struct usock *s, uint32_t mark)
{
    int free = -1;
    for (int i = 0; i < US_MARKS; i++) {
        if (us_marks[i].s == s) { if (mark) us_marks[i].mark = mark; else us_marks[i].s = 0; free = -2; break; }
        if (!us_marks[i].s && free < 0) free = i;
    }
    if (free == -1 && mark) return -ENOMEM;
    if (free >= 0 && mark) { us_marks[free].s = s; us_marks[free].mark = mark; }
    const struct netvpn_ops *v = vpn_ops();
    if (v && s->ns >= 0) v->sock_mark(s->ns, mark);
    return 0;
}
static uint16_t ephem_next = EPHEM_LO;
const struct kobj_ops sock_ops;

static int is_inet(struct usock *s) { return s->family == AF_INET || s->family == AF_INET6; }
static int is_conn(struct usock *s) { return s->type == SOCK_STREAM || s->type == SOCK_SEQPACKET; }

static void wake(struct usock *s)
{
    if (!s) return;
    waitq_wake_all(&s->q);
    kpoll_kick_obj(s);                        /* only the waiters that watch s */
}

/* ------------------------------------------------------------ messages */
static struct umsg *msg_new(uint32_t len)
{
    struct umsg *m = kmalloc(sizeof *m + len);
    if (!m) return 0;
    memset(m, 0, sizeof *m);
    m->len = len;
    return m;
}
static void msg_free(struct umsg *m)
{
    for (int i = 0; i < m->nfds; i++) proc_pfile_put(m->fds[i]);
    kmfree(m->fds);
    kmfree(m);
}
static void q_add(struct usock *s, struct umsg *m)       /* ln_lock */
{
    m->next = 0;
    if (s->rq_tail) s->rq_tail->next = m;
    else s->rq = m;
    s->rq_tail = m;
    s->rq_bytes += m->len;
    s->rq_n++;
    s->seq_in++;
}
static void q_push(struct usock *s, struct umsg *m)
{
    ln_get();
    q_add(s, m);
    ln_put();
}
static void q_pop(struct usock *s)
{
    ln_get();
    struct umsg *m = s->rq;
    s->rq = m->next;
    if (!s->rq) s->rq_tail = 0;
    s->rq_bytes -= m->len - m->off;
    s->rq_n--;
    ln_put();
    msg_free(m);
}
static void q_flush(struct usock *s)
{
    ln_get();                     /* and a send without the kernel's lock that still saw s is over */
    struct umsg *m = s->rq;
    s->rq = s->rq_tail = 0;
    s->rq_bytes = s->rq_n = 0;
    ln_put();
    while (m) { struct umsg *n = m->next; msg_free(m); m = n; }
}

/* ------------------------------------------------------------ addresses */
static const uint8_t v4map[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
static int ip_mapped(const uint8_t *ip) { return !memcmp(ip, v4map, 12); }
static uint32_t ip_v4(const uint8_t *ip) { return ((uint32_t)ip[12] << 24) | ((uint32_t)ip[13] << 16) | ((uint32_t)ip[14] << 8) | ip[15]; }
static void ip_set_v4(uint8_t *ip, uint32_t a)
{
    memcpy(ip, v4map, 12);
    ip[12] = (uint8_t)(a >> 24); ip[13] = (uint8_t)(a >> 16); ip[14] = (uint8_t)(a >> 8); ip[15] = (uint8_t)a;
}
static int ip_any(const uint8_t *ip)
{
    static const uint8_t z[16];
    return !memcmp(ip, z, 16) || (ip_mapped(ip) && !ip_v4(ip));
}
static int ip_is_loop6(const uint8_t *ip)
{
    static const uint8_t l[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    return !memcmp(ip, l, 16);
}
/* this machine: 127/8, ::1, an interface's address */
static int ip_local(const uint8_t *ip)
{
    if (ip_is_loop6(ip)) return 1;
    if (!ip_mapped(ip)) return 0;
    uint32_t a = ip_v4(ip);
    if ((a >> 24) == 127 || a == 0) return 1;
    for (int i = 0; i < net_if_count(); i++) {
        struct net_ifinfo inf;
        if (!net_if_info(i, &inf) && inf.configured && inf.addr == a) return 1;
    }
    return 0;
}

/* a program's sockaddr -> saddr; 0 or -errno */
static int addr_in(struct usock *s, const uint8_t *a, uint32_t len, struct saddr *o, int for_bind)
{
    memset(o, 0, sizeof *o);
    if (len < 2) return -EINVAL;
    uint16_t fam;
    memcpy(&fam, a, 2);
    if (s->family == AF_UNIX) {
        if (fam != AF_UNIX) return -EINVAL;
        if (len > 110) return -EINVAL;
        if (len == 2) return for_bind ? 1 : -EINVAL;     /* autobind */
        if (a[2] == 0) {
            o->kind = 2;
            o->len = (int)len - 3;
            memcpy(o->name, a + 3, (size_t)o->len);
        } else {
            o->kind = 1;
            size_t n = 0;
            while (n < len - 2 && a[2 + n]) n++;
            if (n >= 108) return -EINVAL;
            char rel[110];
            memcpy(rel, a + 2, n);
            rel[n] = 0;
            int r = p_abspath(rel, o->name, sizeof o->name);
            if (r) return r == -ENAMETOOLONG ? -EINVAL : r;
            o->len = (int)strlen(o->name);
        }
        return 0;
    }
    o->kind = 3;
    if (fam == AF_INET) {
        if (len < 16) return -EINVAL;
        if (s->family == AF_INET6 && s->v6only) return -EAFNOSUPPORT;
        o->port = (uint16_t)((a[2] << 8) | a[3]);
        ip_set_v4(o->ip, ((uint32_t)a[4] << 24) | ((uint32_t)a[5] << 16) | ((uint32_t)a[6] << 8) | a[7]);
        return 0;
    }
    if (fam == AF_INET6 && s->family == AF_INET6) {
        if (len < 24) return -EINVAL;
        o->port = (uint16_t)((a[2] << 8) | a[3]);
        memcpy(o->ip, a + 8, 16);
        if (s->v6only && ip_mapped(o->ip)) return for_bind ? -EINVAL : -ENETUNREACH;
        return 0;
    }
    if (fam == 0 && !for_bind) { o->kind = 0; return 0; }   /* AF_UNSPEC: dissolve (dgram connect) */
    return s->family == AF_INET ? -EAFNOSUPPORT : -EINVAL;
}

/* saddr -> a program's sockaddr in s's family; the length */
static uint32_t addr_out(struct usock *s, const struct saddr *a, uint8_t *o)
{
    memset(o, 0, 128);
    if (s->family == AF_UNIX) {
        uint16_t f = AF_UNIX;
        memcpy(o, &f, 2);
        if (a->kind == 1) { memcpy(o + 2, a->name, (size_t)a->len); return 2 + (uint32_t)a->len + 1; }
        if (a->kind == 2) { memcpy(o + 3, a->name, (size_t)a->len); return 3 + (uint32_t)a->len; }
        return 2;
    }
    if (s->family == AF_INET) {
        uint16_t f = AF_INET;
        memcpy(o, &f, 2);
        o[2] = (uint8_t)(a->port >> 8); o[3] = (uint8_t)a->port;
        if (a->kind == 3) memcpy(o + 4, a->ip + 12, 4);
        return 16;
    }
    uint16_t f = AF_INET6;
    memcpy(o, &f, 2);
    o[2] = (uint8_t)(a->port >> 8); o[3] = (uint8_t)a->port;
    if (a->kind == 3) {
        if (ip_mapped(a->ip) && !ip_v4(a->ip)) memset(o + 8, 0, 16);   /* 0.0.0.0 -> :: */
        else memcpy(o + 8, a->ip, 16);
    }
    return 28;
}

/* the name a socket shows for itself (inet: unbound = 0.0.0.0:0 / ::) */
static void own_name(struct usock *s, struct saddr *o)
{
    *o = s->name;
    if (is_inet(s) && o->kind != 3) { memset(o, 0, sizeof *o); o->kind = 3; if (s->family == AF_INET) ip_set_v4(o->ip, 0); }
}

/* ------------------------------------------------------------ the name registry */
/* does bound socket b's name cover address ip (inet) */
static int inet_covers(struct usock *b, const uint8_t *ip)
{
    if (b->name.kind != 3) return 0;
    const uint8_t *bi = b->name.ip;
    int mapped = ip_mapped(ip);
    if (b->family == AF_INET) return mapped && (!ip_v4(bi) || !memcmp(bi, ip, 16));
    if (ip_any(bi) && !ip_mapped(bi)) return b->v6only ? !mapped : 1;     /* :: */
    if (ip_mapped(bi) && !ip_v4(bi)) return mapped;                     /* ::ffff:0.0.0.0 */
    return !memcmp(bi, ip, 16);
}
static int inet_domain_overlap(struct usock *a, struct usock *b)
{
    /* both wildcards: v4 covers mapped, v6 covers everything (v6only: not mapped) */
    int a4 = a->family == AF_INET || ip_mapped(a->name.ip), b4 = b->family == AF_INET || ip_mapped(b->name.ip);
    int a6only = a->family == AF_INET6 && a->v6only, b6only = b->family == AF_INET6 && b->v6only;
    if ((a4 && b6only) || (b4 && a6only)) return 0;
    return 1;
}
static struct usock *inet_conflict(struct usock *s, const struct saddr *a, int type)
{
    for (struct usock *b = all_socks; b; b = b->next_all) {
        if (b == s || !is_inet(b) || !b->bound || b->name.kind != 3 || b->name.port != a->port) continue;
        if ((b->type == SOCK_DGRAM) != (type == SOCK_DGRAM)) continue;
        int bw = ip_any(b->name.ip), aw = ip_any(a->ip);
        struct usock tmp = *s;
        tmp.name = *a;
        if (aw && bw) { if (inet_domain_overlap(&tmp, b)) return b; continue; }
        if (inet_covers(b, a->ip) || inet_covers(&tmp, b->name.ip)) return b;
    }
    return 0;
}
static uint16_t ephemeral(struct usock *s, int type)
{
    for (int i = 0; i <= EPHEM_HI - EPHEM_LO; i++) {
        uint16_t p = ephem_next++;
        if (ephem_next > EPHEM_HI) ephem_next = EPHEM_LO;
        int used = 0;
        for (struct usock *b = all_socks; b && !used; b = b->next_all)
            used = b != s && is_inet(b) && b->bound && b->name.kind == 3 && b->name.port == p && (b->type == SOCK_DGRAM) == (type == SOCK_DGRAM);
        if (!used) return p;
    }
    return 0;
}
static struct usock *unix_lookup(const struct saddr *a, int type)
{
    for (struct usock *b = all_socks; b; b = b->next_all)
        if (b->family == AF_UNIX && b->bound && b->name.kind == a->kind && b->name.len == a->len &&
            !memcmp(b->name.name, a->name, (size_t)a->len) && (!type || b->type == type))
            return b;
    return 0;
}
static struct usock *unix_bound(const struct saddr *a)
{
    for (struct usock *b = all_socks; b; b = b->next_all)
        if (b->family == AF_UNIX && b->bound && b->name.kind == a->kind && b->name.len == a->len &&
            !memcmp(b->name.name, a->name, (size_t)a->len))
            return b;
    return 0;
}
/* wg-laptop: is the absolute path abs the name a socket is bound to?  Its file is a plain empty file on DeviOS's file
 * systems; stat calls it a socket then, as Linux's socket node is one (wg finds wireguard-go's /var/run/wireguard/NAME.sock
 * only so: S_ISSOCK, else it asks the kernel's WireGuard by generic netlink) */
int ux_sock_named(const char *abs)
{
    size_t n = strlen(abs);
    for (struct usock *b = all_socks; b; b = b->next_all)
        if (b->family == AF_UNIX && b->bound && b->name.kind == 1 && (size_t)b->name.len == n && !memcmp(b->name.name, abs, n))
            return 1;
    return 0;
}

/* ------------------------------------------------------------ life */
static struct usock *us_new(int family, int type, int proto)
{
    struct usock *s = kzalloc(sizeof *s);
    if (!s) return 0;
    s->family = family;
    s->type = type;
    s->proto = proto;
    s->ns = -1;
    s->rcvbuf = UNIX_BUF / 2;
    s->sndbuf = UNIX_BUF / 2;
    s->pid = proc_self();
    s->kernel = fence_owner();
    s->next_all = all_socks;
    all_socks = s;
    return s;
}

static void us_detach_peer(struct usock *s)
{
    struct usock *p = s->peer;
    if (p && p->peer == s) {
        p->peer = 0;
        if (is_conn(p)) {
            p->peer_eof = 1;
            p->peer_gone = 1;
            if (p->state == ST_CONNECTED) p->state = ST_CLOSED;
            if (p->rq && is_inet(p)) { }            /* data still readable, then EOF */
        }
        else p->dgram_lost = 1;
        p->seq_in++;
        p->seq_out++;
        wake(p);
    }
    s->peer = 0;
    /* datagram sockets connected to s */
    for (struct usock *o = all_socks; o; o = o->next_all)
        if (o->peer == s) { o->peer = 0; if (o->type == SOCK_DGRAM && o->family == AF_UNIX) o->dgram_lost = 1; wake(o); }
}

static void us_free(struct usock *s)
{
    for (struct usock **pp = &all_socks; *pp; pp = &(*pp)->next_all)
        if (*pp == s) { *pp = s->next_all; break; }
    ln_drop_obj(s);
    for (int i = 0; i < US_MARKS; i++) if (us_marks[i].s == s) us_marks[i].s = 0;    /* windscribe */
    kmfree(s);
}

static void us_close(struct usock *s)
{
    /* pending connections of a listener: their clients see a reset */
    while (s->acq) {
        struct usock *c = s->acq;
        s->acq = c->acq_next;
        c->listener = 0;
        us_close(c);
    }
    if (s->listener) {                        /* (a pending connection closed by its listener) */
        struct usock *l = s->listener;
        for (struct usock **pp = &l->acq; *pp; pp = &(*pp)->acq_next)
            if (*pp == s) { *pp = s->acq_next; l->nacq--; break; }
        s->listener = 0;
    }
    if (s->peer && is_conn(s) && s->rq) {     /* closing with unread data: the peer gets ECONNRESET (TCP) */
        if (is_inet(s) && s->peer->peer == s) s->peer->err = ECONNRESET;
    }
    us_detach_peer(s);                        /* (wakes the peer and the datagram sockets connected to s) */
    q_flush(s);                               /* (may close the peer: its last file can wait in s's queue) */
    int ns = s->ns;
    if (s->ns >= 0) { net_close(s->ns); s->ns = -1; }
    s->state = ST_CLOSED;
    s->conn_task = 0;
    if (ns >= 0) ln_wake(LN_NSKEY(ns));       /* p1-ipc: threads parked for its TCP connection (smp-net) */
    wake(s);                                  /* p1-ipc: s's own waiters (the peer's: us_detach_peer), not every waiter on the computer */
    us_free(s);
}

/* ------------------------------------------------------------ connections (in memory) */
static int queue_room(struct usock *r)
{
    uint32_t cap = r->rcvbuf * 2 > UNIX_BUF ? r->rcvbuf * 2 : UNIX_BUF;
    if (r->rq_n >= FENCE_QUEUE && r->peer && r->peer->kernel) return 0;
    return r->rq_bytes >= cap ? 0 : (int)(cap - r->rq_bytes);
}

/* /proc/net/tcp and udp, from line sl on: the sockets that live here alone (127.0.0.1, or both ends on this computer).
 * One bound to ::1 is not there: that would be tcp6, which there is not */
static int local_text(int tcp, int sl, char *b, int o, int cap)
{
    for (struct usock *s = all_socks; s && o < cap - 200; s = s->next_all) {
        if (!is_inet(s) || s->ns >= 0 || s->icmp || s->name.kind != 3 || (s->type == SOCK_STREAM) != tcp) continue;
        if (!ip_any(s->name.ip) && !ip_mapped(s->name.ip)) continue;
        int con = s->state == ST_CONNECTED && s->pname.kind == 3 && ip_mapped(s->pname.ip);
        if (tcp && s->state != ST_LISTEN && !con) continue;
        o += ksnprintf(b + o, (size_t)(cap - o), "%4d: %08X:%04X %08X:%04X %02X %08X:%08X 00:00000000 %08X     0        0 0\n",
                       sl++, le_ip(ip_v4(s->name.ip)), s->name.port, con ? le_ip(ip_v4(s->pname.ip)) : 0, con ? s->pname.port : 0,
                       s->state == ST_LISTEN ? 0x0A : con ? 1 : 7, 0, s->rq_bytes, 0);
    }
    return o;
}

/* a pair of connected sockets: s (the client or socketpair end) and n */
static void link_pair(struct usock *a, struct usock *b)
{
    a->peer = b;
    b->peer = a;
    a->state = b->state = ST_CONNECTED;
    a->has_peer = b->has_peer = 1;
}

/* connect s to the listener l (in memory): a new pending socket in l's queue */
static int mem_connect(struct usock *s, struct usock *l, const struct saddr *dst)
{
    if (fence_apart(s, l)) return -EACCES;
    if (l->nacq >= (l->backlog > 0 ? l->backlog : 1) + 1) return -EAGAIN;   /* backlog full */
    struct usock *n = us_new(l->family, s->type, l->proto);
    if (!n) return -ENOMEM;
    n->listener = l;
    n->kernel = l->kernel;                     /* this end is the desktop's (0), or a large program's own */
    n->pid = l->pid;
    n->v6only = l->v6only;
    n->passcred = l->passcred;
    n->name = l->name;
    if (is_inet(l)) {                          /* the accepted socket's own address: where the client went */
        n->name.kind = 3;
        memcpy(n->name.ip, dst->ip, 16);
        n->name.port = l->name.port;
    }
    link_pair(s, n);
    s->peer_pid = l->pid;
    n->peer_pid = s->pid;
    own_name(s, &n->pname);
    s->pname = n->name;
    if (s->family == AF_UNIX) { s->pname = l->name; }
    n->acq_next = 0;
    if (l->acq_tail && l->acq) l->acq_tail->acq_next = n;
    else l->acq = n;
    l->acq_tail = n;
    l->nacq++;
    l->seq_in++;
    wake(l);
    return 0;
}

/* ------------------------------------------------------------ send/receive (in memory) */
struct sendinfo {
    struct pfile **fds;                  /* references owned by the call until queued */
    int nfds;
    int has_cred, cpid, cuid, cgid;
    const struct saddr *to;              /* dgram: the destination name */
};

static int cred_wanted(struct usock *r) { return r->passcred; }

static void fill_cred(struct umsg *m, struct sendinfo *si)
{
    if (si && si->has_cred) { m->has_cred = 1; m->cpid = si->cpid; m->cuid = si->cuid; m->cgid = si->cgid; }
    else { m->has_cred = 1; m->cpid = proc_self(); m->cuid = 0; m->cgid = 0; }
}

static void attach_fds(struct umsg *m, struct sendinfo *si)
{
    if (!si || !si->nfds) return;
    m->fds = si->fds;
    m->nfds = si->nfds;
    si->fds = 0;
    si->nfds = 0;
}

static uint32_t timeo(uint32_t ms) { return ms; }

/* stream: queue up to n bytes for the peer; blocking unless nonblock */
static long stream_send(struct usock *s, const uint8_t *buf, size_t n, struct sendinfo *si, int nonblock)
{
    size_t done = 0;
    uint64_t t0 = clock_ms();
    for (;;) {
        struct usock *r = s->peer;
        if (s->shut_wr || s->peer_gone || (r && r->shut_rd)) return done ? (long)done : -EPIPE;
        if (s->state != ST_CONNECTED || !r) {
            if (s->err) { int e = s->err; s->err = 0; return done ? (long)done : -e; }
            return done ? (long)done : (is_inet(s) ? -EPIPE : -ENOTCONN);
        }
        if (done >= n && (done || n)) break;
        if (!n) return 0;
        int room = queue_room(r);
        if (room <= 0) {
            if (nonblock) return done ? (long)done : -EAGAIN;
            /* smp-net 3: blocking, it waits until all of it went, as Linux; a part only when a signal or SO_SNDTIMEO ends the
             * wait.  It gave back what went once it had to wait: a write over 212992 bytes (UNIX_BUF) came back short */
            uint32_t ms = timeo(s->sndtimeo_ms);   /* recv-spin: SO_SNDTIMEO is for the whole wait */
            if (ms) {
                uint64_t gone = clock_ms() - t0;
                if (gone >= ms) return done ? (long)done : -EAGAIN;
                ms -= (uint32_t)gone;
            }
            struct lnw lw;
            lnw_add(&lw, s);
            int w = queue_room(r) > 0 ? 0 : ux_wait(&s->q, ms);
            lnw_del(&lw);
            if (w == -EINTR) return done ? (long)done : -EINTR;
            if (w == -ETIMEDOUT || w == -EAGAIN) return done ? (long)done : -EAGAIN;
            continue;
        }
        size_t c = n - done;
        if (c > (size_t)room) c = (size_t)room;
        if (c > PIECE) c = PIECE;
        struct umsg *m = msg_new((uint32_t)c);
        if (!m) return done ? (long)done : -ENOMEM;
        memcpy(m->data, buf + done, c);
        if (!done) attach_fds(m, si);
        if (cred_wanted(r) || (si && si->has_cred)) fill_cred(m, si);
        q_push(r, m);
        wake(r);
        done += c;
    }
    return (long)done;
}

/* seqpacket/dgram: one message, whole */
static long dgram_deliver(struct usock *s, struct usock *r, const uint8_t *buf, size_t n, struct sendinfo *si, int nonblock)
{
    for (;;) {
        if (r->rq_n < DGRAM_QMAX && (queue_room(r) >= (int)n || !r->rq)) break;
        if (nonblock) return -EAGAIN;
        int w = ux_wait(&s->q, timeo(s->sndtimeo_ms));
        if (w == -EINTR) return -EINTR;
        if (w) return -EAGAIN;
        if ((s->type == SOCK_SEQPACKET || s->kernel) && (s->peer != r || s->peer_gone)) return -EPIPE;     /* another may live at r's address now */
        int alive = 0;
        for (struct usock *o = all_socks; o; o = o->next_all) if (o == r) alive = 1;
        if (!alive) return -ECONNREFUSED;
    }
    struct umsg *m = msg_new((uint32_t)n);
    if (!m) return -ENOMEM;
    memcpy(m->data, buf, n);
    attach_fds(m, si);
    if (cred_wanted(r) || (si && si->has_cred)) fill_cred(m, si);
    own_name(s, &m->from);
    if (s->family == AF_UNIX && s->name.kind == 0) m->from.kind = 0;
    q_push(r, m);
    wake(r);
    return (long)n;
}

struct recvinfo {
    struct pfile **fds;                  /* taken from the message (caller installs or drops them) */
    int nfds;
    int has_cred, cpid, cuid, cgid;
    struct saddr from;
    int flags;                           /* MSG_TRUNC / MSG_CTRUNC out */
};

static void take_fds(struct umsg *m, struct recvinfo *ri)
{
    if (!m->nfds) return;
    if (ri && !ri->nfds) {
        ri->fds = m->fds;
        ri->nfds = m->nfds;
    } else {
        for (int i = 0; i < m->nfds; i++) proc_pfile_put(m->fds[i]);
        kmfree(m->fds);
    }
    m->fds = 0;
    m->nfds = 0;
}

/* wait until s has something to read (or EOF/error); 0 ready, 1 EOF, -errno */
static int wait_readable1(struct usock *s, int nonblock);
static int wait_readable(struct usock *s, int nonblock)
{
    if (s->rq) return 0;
    struct lnw w;                               /* known before it looks: a send on another CPU goes the old way and wakes it */
    lnw_add(&w, s);
    int r = wait_readable1(s, nonblock);
    lnw_del(&w);
    return r;
}
static int wait_readable1(struct usock *s, int nonblock)
{
    uint64_t t0 = clock_ms();
    for (;;) {
        if (s->rq) return 0;
        if (s->err && (s->type == SOCK_DGRAM || !s->rq)) { int e = s->err; s->err = 0; return -e; }
        if (s->shut_rd) return 1;
        if (is_conn(s)) {
            if (s->peer_eof) return 1;
            if (s->state == ST_NEW || s->state == ST_LISTEN) return s->family == AF_UNIX ? -EINVAL : -ENOTCONN;
            if (s->state == ST_CLOSED) return 1;
        }
        if (nonblock) return -EAGAIN;
        uint32_t ms = timeo(s->rcvtimeo_ms);       /* recv-spin: SO_RCVTIMEO is for the whole wait; each wake-up */
        if (ms) {                                  /* (a write or read of the other end) began it anew */
            uint64_t gone = clock_ms() - t0;
            if (gone >= ms) return -EAGAIN;
            ms -= (uint32_t)gone;
        }
        int w = ux_wait(&s->q, ms);
        if (w == -EINTR) return -EINTR;
        if (w == -ETIMEDOUT || w == -EAGAIN) return -EAGAIN;
    }
}

static long stream_recv(struct usock *s, uint8_t *buf, size_t n, int flags, int nonblock, struct recvinfo *ri)
{
    size_t copied = 0;
    int got_cred = 0, ccpid = 0, other = 0;
    for (;;) {
        int w = wait_readable(s, nonblock || (copied && !(flags & MSG_WAITALL)));
        if (w < 0) return copied ? (long)copied : w;
        if (w == 1) return (long)copied;
        struct umsg *gone = 0;                  /* freed after ln_lock: files in them may be sockets that close */
        struct pfile **ffds = 0;
        int nffds = 0;
        ln_get();
        struct umsg *m = s->rq;
        if (!m) { ln_put(); continue; }                  /* another thread took it without the kernel's lock */
        int peek_skip = 0;
        uint32_t cap0 = s->rcvbuf * 2 > UNIX_BUF ? s->rcvbuf * 2 : UNIX_BUF;   /* see the wake below */
        int room0 = queue_room(s), room_half = (int)(cap0 / 2);
        while (m && copied < n) {
            if (s->passcred) {
                if (got_cred && m->has_cred && m->cpid != ccpid) { other = 1; break; }   /* never glue different writers */
                if (!got_cred) {
                    got_cred = 1;
                    ccpid = m->has_cred ? m->cpid : 0;
                    if (ri) {
                        ri->has_cred = 1;
                        ri->cpid = m->has_cred ? m->cpid : 0;
                        ri->cuid = m->cuid; ri->cgid = m->cgid;
                    }
                }
            }
            uint32_t avail = m->len - m->off - (flags & MSG_PEEK ? (uint32_t)peek_skip : 0);
            size_t c = n - copied < avail ? n - copied : avail;
            memcpy(buf + copied, m->data + m->off + ((flags & MSG_PEEK) ? peek_skip : 0), c);
            copied += c;
            if (flags & MSG_PEEK) {
                peek_skip = 0;
                m = m->next;
                continue;
            }
            m->off += (uint32_t)c;
            s->rq_bytes -= (uint32_t)c;
            int had_fds = m->nfds > 0;
            if (had_fds) { ffds = m->fds; nffds = m->nfds; m->fds = 0; m->nfds = 0; }
            if (m->off < m->len) break;
            s->rq = m->next;
            if (!s->rq) s->rq_tail = 0;
            s->rq_n--;
            m->len = m->off;
            m->next = gone;
            gone = m;
            m = s->rq;
            if (had_fds) break;
        }
        ln_put();
        if (nffds) {
            struct umsg fm;
            memset(&fm, 0, sizeof fm);
            fm.fds = ffds;
            fm.nfds = nffds;
            take_fds(&fm, ri);
        }
        while (gone) { struct umsg *x = gone->next; msg_free(gone); gone = x; }
        if (!(flags & MSG_PEEK)) {
            s->seq_out++;
            /* the sender only hears about the room if it may have been
             * short of it (under half the buffer free before); every read used
             * to wake it (the compositor ~70 times a second per client) */
            if (s->peer) { s->peer->seq_out++; if (room0 < room_half) wake(s->peer); }
            wake(s);
        }
        if (copied >= n || !(flags & MSG_WAITALL) || (flags & MSG_PEEK)) break;
        if (ri && ri->nfds) break;
        if (other) break;                       /* recv-spin: MSG_WAITALL went round and round without waiting (the next writer's data stood first) */
    }
    return (long)copied;
}

static long dgram_recv(struct usock *s, uint8_t *buf, size_t n, int flags, int nonblock, struct recvinfo *ri)
{
    int w = wait_readable(s, nonblock);
    if (w < 0) return w;
    if (w == 1) return 0;
    struct umsg *m = s->rq;
    size_t c = m->len < n ? m->len : n;
    memcpy(buf, m->data, c);
    if (ri) {
        ri->from = m->from;
        if (m->len > n) ri->flags |= MSG_TRUNC;
        if (s->passcred) {
            ri->has_cred = 1;
            ri->cpid = m->has_cred ? m->cpid : 0;
            ri->cuid = m->cuid; ri->cgid = m->cgid;
        }
    }
    long len = (long)m->len;
    if (!(flags & MSG_PEEK)) {
        take_fds(m, ri);
        q_pop(s);
        s->seq_out++;
        for (struct usock *o = all_socks; o; o = o->next_all) if (o->peer == s || s->peer == o) wake(o);
        wake(s);
    }
    return (flags & MSG_TRUNC) ? len : (long)c;
}

/* ------------------------------------------------------------ the IP stack */
/* make s's net_sock for UDP/TCP, bound to its name when it has one */
static int ns_open(struct usock *s)
{
    if (s->ns >= 0) return 0;
    int ns = net_socket(s->type == SOCK_DGRAM ? NET_UDP : NET_TCP);
    if (ns < 0) return -ENOBUFS;
    if (s->name.kind == 3 && s->name.port) {
        uint32_t a = ip_mapped(s->name.ip) ? ip_v4(s->name.ip) : 0;
        if (ip_local(s->name.ip) && (a >> 24) == 127) a = 0;
        int r = net_bind(ns, a, s->name.port);
        if (r) { net_close(ns); return r; }
    }
    s->ns = ns;
    s->ns_last = net_sock_poll(ns);
    uint32_t mark = us_mark_of(s);                       /* windscribe: SO_MARK came first */
    const struct netvpn_ops *v = mark ? vpn_ops() : 0;
    if (v) v->sock_mark(ns, mark);
    return 0;
}

static void conn_task_fn(void *arg)
{
    struct usock *s = arg;
    int ns = s->ns;
    int r = net_connect(ns, s->conn_ip, s->conn_port, 20000);
    /* the socket may have been closed meanwhile */
    int alive = 0;
    for (struct usock *o = all_socks; o; o = o->next_all) if (o == s && o->ns == ns && o->conn_task) alive = 1;
    if (!alive) return;
    s->conn_task = 0;
    if (r) { s->err = r == -ETIMEDOUT ? ETIMEDOUT : r == -EHOSTUNREACH ? EHOSTUNREACH : ECONNREFUSED; s->state = ST_NEW; }
    else s->state = ST_CONNECTED;
    s->seq_out++;
    wake(s);
}

static long net_stream_connect(struct usock *s, const struct saddr *d, int nonblock)
{
    if (!ip_mapped(d->ip)) return -ENETUNREACH;
    int r = ns_open(s);
    if (r) return r;
    s->pname = *d;
    s->conn_ip = ip_v4(d->ip);
    s->conn_port = d->port;
    if (nonblock || s->kernel) {
        s->state = ST_CONNECTING;
        s->conn_task = 1;
        if (task_spawn("tcp-connect", conn_task_fn, s, 0) < 0) { s->conn_task = 0; s->state = ST_NEW; return -ENOMEM; }
        if (!nonblock) return fence_connecting(s);
        return -EINPROGRESS;
    }
    s->state = ST_CONNECTING;
    r = net_connect(s->ns, s->conn_ip, s->conn_port, 20000);
    if (r) { s->state = ST_NEW; return r == -ETIMEDOUT ? -ETIMEDOUT : r == -EHOSTUNREACH ? -EHOSTUNREACH : r == -EINTR ? -EINTR : -ECONNREFUSED; }
    s->state = ST_CONNECTED;
    struct net_sockinfo inf;
    if (!net_sock_info(s->ns, &inf)) {
        s->name.kind = 3;
        ip_set_v4(s->name.ip, inf.laddr);
        s->name.port = inf.lport;
        s->bound = 1;
    }
    return 0;
}

/* wait for the IP stack (it cannot kick): proc_block with a short timeout */
static int net_wait(struct usock *s)
{
    int w = ux_wait(&s->q, 5);
    return w == -EINTR ? -EINTR : 0;
}

/* a program that got less than it asked for waits for the next edge (EPOLLET: tokio, so Discord's updater).
 * net_watch only sees the socket now and then: data that came between the read and its next look was no edge, and the
 * download hung.  Forgetting the bit makes the next look count one if the socket is ready (again). */
static void ns_rearm(struct usock *s, int bit) { __atomic_and_fetch(&s->ns_last, ~bit, __ATOMIC_SEQ_CST); }   /* (a TCP lane clears bits too: ux_lane.c) */

/* The same for a read that was cut: the caller had room for more than the kernel's buffer takes at once.  tokio takes a read that did not
 * fill its buffer for the last one and waits for the next edge; with the queue full nothing new comes, and the download stood still */
static void sock_cut(struct usock *s)
{
    if (s->type != SOCK_STREAM) return;
    if (s->ns >= 0 && !s->peer) ns_rearm(s, NET_POLLIN);
    else if (s->rq) { s->seq_in++; wake(s); }
}

static long net_send_bytes(struct usock *s, const uint8_t *buf, size_t n, int nonblock)
{
    uint64_t t0 = clock_ms();
    size_t done = 0;
    while (done < n) {
        if (s->shut_wr) return done ? (long)done : -EPIPE;
        ssize_t r = net_send(s->ns, buf + done, n - done, NET_NONBLOCK);
        if (r > 0) { done += (size_t)r; continue; }
        if (r != -EAGAIN && r != 0) return done ? (long)done : (r == -ECONNRESET ? -ECONNRESET : -EPIPE);
        ns_rearm(s, NET_POLLOUT);
        if (nonblock) return done ? (long)done : -EAGAIN;
        if (s->sndtimeo_ms && clock_ms() - t0 >= s->sndtimeo_ms) return done ? (long)done : -EAGAIN;
        if (net_wait(s)) return done ? (long)done : -EINTR;
    }
    return (long)done;
}

static long net_recv_bytes(struct usock *s, uint8_t *buf, size_t n, int flags, int nonblock, struct recvinfo *ri)
{
    uint64_t t0 = clock_ms();
    size_t got = 0;
    for (;;) {
        if (s->shut_rd) return (long)got;
        ssize_t r;
        if (s->type == SOCK_DGRAM) {
            uint32_t a = 0;
            uint16_t p = 0;
            r = net_recvfrom(s->ns, buf, n, NET_NONBLOCK | ((flags & MSG_PEEK) ? NET_PEEK : 0), 0, &a, &p);
            if (r >= 0) {
                ns_rearm(s, NET_POLLIN);
                if (ri) { ri->from.kind = 3; ip_set_v4(ri->from.ip, a); ri->from.port = p; }
                return r;
            }
        } else {
            r = net_recv(s->ns, buf + got, n - got, NET_NONBLOCK | ((flags & MSG_PEEK) ? NET_PEEK : 0), 0);
            if (r > 0) {
                got += (size_t)r;
                if (got < n) ns_rearm(s, NET_POLLIN);
                if (!(flags & MSG_WAITALL) || got >= n || (flags & MSG_PEEK)) return (long)got;
                continue;
            }
            if (r == 0) return (long)got;
        }
        if (r != -EAGAIN) return got ? (long)got : (r == -ECONNRESET ? -ECONNRESET : r);
        ns_rearm(s, NET_POLLIN);
        if (got) return (long)got;
        if (nonblock) return -EAGAIN;
        if (s->rcvtimeo_ms && clock_ms() - t0 >= s->rcvtimeo_ms) return -EAGAIN;
        if (net_wait(s)) return -EINTR;
    }
}

/* the IP stack cannot kick: watch its sockets from the main loop */
static int net_watch(void *arg)
{
    (void)arg;
    for (struct usock *s = all_socks; s; s = s->next_all) {
        if (s->ns < 0) continue;
        uint32_t eats = __atomic_load_n(&ln_tcp_eats, __ATOMIC_ACQUIRE);     /* smp-net: a lane may clear a bit meanwhile */
        int m = net_sock_poll(s->ns), changed = 0;
        if (m == s->ns_last) continue;
        ln_get();
        if (ln_tcp_eats == eats) {                                           /* else the next round looks again */
            if ((m & NET_POLLIN) && !(s->ns_last & NET_POLLIN)) s->seq_in++;
            if ((m & NET_POLLOUT) && !(s->ns_last & NET_POLLOUT)) s->seq_out++;
            s->ns_last = m;
            changed = 1;
        }
        ln_put();
        if (changed) wake(s);
    }
    return 0;
}

/* ------------------------------------------------------------ readiness */
static int us_poll_bits(struct usock *s)
{
    int m = 0;
    if (s->state == ST_LISTEN) {
        if (s->acq) m |= KP_IN | KP_RDNORM;
        if (s->ns >= 0 && (net_sock_poll(s->ns) & NET_POLLIN)) m |= KP_IN | KP_RDNORM;
        return m;
    }
    if (s->ns >= 0 && !s->peer) {
        if (s->state == ST_CONNECTING) return s->err ? KP_ERR | KP_OUT : 0;
        if (s->rq) m |= KP_IN | KP_RDNORM;               /* UDP: loopback datagrams too */
        int n = net_sock_poll(s->ns);
        if (n & NET_POLLIN) m |= KP_IN | KP_RDNORM;
        if (n & NET_POLLOUT) m |= KP_OUT | KP_WRNORM;
        if (n & NET_POLLERR) m |= KP_ERR;
        if (n & NET_POLLHUP) m |= KP_HUP | KP_IN | KP_RDHUP;
        if (s->err) m |= KP_ERR;
        if (s->shut_rd) m |= KP_RDHUP | KP_IN;
        return m;
    }
    if (s->rq) m |= KP_IN | KP_RDNORM;
    if (s->err) m |= KP_ERR;
    if (s->type == SOCK_DGRAM) {
        struct usock *r = s->peer;
        if (!r || (queue_room(r) > 0 && r->rq_n < DGRAM_QMAX)) m |= KP_OUT | KP_WRNORM;
        if (s->shut_rd) m |= KP_RDHUP | KP_IN;
        return m;
    }
    if (s->state == ST_CONNECTING && s->conn_task) return m;
    if (s->state == ST_NEW) return m | KP_OUT | KP_HUP;   /* unconnected stream: Linux says OUT|HUP */
    if (s->shut_rd || s->peer_eof) m |= KP_RDHUP | KP_IN | KP_RDNORM;
    /* HUP: nothing can come in and nothing can go out (own shutdowns and the peer's) */
    int rcv_closed = s->shut_rd || s->peer_eof;
    int snd_closed = s->shut_wr || s->peer_gone || (s->peer && s->peer->shut_rd);
    if ((rcv_closed && snd_closed) || s->peer_gone || s->state == ST_CLOSED) m |= KP_HUP;
    if (s->peer_gone && s->state == ST_CLOSED && !s->rq) m |= KP_IN;
    if (s->state == ST_CONNECTED && s->peer && !s->shut_wr && queue_room(s->peer) > 0) m |= KP_OUT | KP_WRNORM;
    if (s->peer_gone || s->shut_wr) m |= KP_OUT | KP_WRNORM;      /* writes fail at once: "ready" */
    return m;
}

/* ------------------------------------------------------------ fd object */
static ssize_t so_read(void *o, void *buf, size_t n, int ff)
{
    struct usock *s = o;
    if (s->ns >= 0 && !s->peer) return net_recv_bytes(s, buf, n, 0, ff & O_NONBLOCK, 0);
    if (s->type == SOCK_STREAM) return stream_recv(s, buf, n, 0, ff & O_NONBLOCK, 0);
    if (is_conn(s) && s->state != ST_CONNECTED && s->state != ST_CLOSED) return -ENOTCONN;
    return dgram_recv(s, buf, n, 0, ff & O_NONBLOCK, 0);
}
static long so_send(struct usock *s, const uint8_t *buf, size_t n, int flags, int nonblock, struct sendinfo *si);
static ssize_t so_write(void *o, const void *buf, size_t n, int ff)
{
    return so_send((struct usock *)o, buf, n, 0, ff & O_NONBLOCK, 0);
}
static int so_poll(void *o) { return us_poll_bits((struct usock *)o); }
static int so_stat(void *o, struct vfs_stat *st)
{
    st->mode = S_IFSOCK | 0777;
    st->ino = (uint64_t)(uintptr_t)o & 0xFFFFFFF;
    st->dev = 8;
    return 0;
}
static uint32_t so_seq(void *o, int out) { struct usock *s = o; return out ? s->seq_out : s->seq_in; }
static void so_release(void *o) { us_close((struct usock *)o); }
static int so_slow(void *o) { return ((struct usock *)o)->ns >= 0; }   /* the IP stack does not kick */
const struct kobj_ops sock_ops = {
    .name = "socket", .kind = KO_SOCKET,
    .read = so_read, .write = so_write, .poll = so_poll, .stat = so_stat, .release = so_release, .seq = so_seq,
    .slow = so_slow,
};
void ux_sock_cut(int fd)                                        /* linux_fs.c: read(2) */
{
    void *o = 0;
    if (proc_fd_ops(fd, &o) == &sock_ops) sock_cut(o);
}

int ux_sock_whole(int fd)                                       /* linux_fs.c */
{
    void *o = 0;
    return proc_fd_ops(fd, &o) == &sock_ops && ((struct usock *)o)->type != SOCK_STREAM;
}

static struct usock *sock_of(int fd, long *err)
{
    void *o = 0;
    const struct kobj_ops *ops = proc_fd_ops(fd, &o);
    if (ops == &sock_ops) return o;
    *err = proc_fd_kind(fd) ? -ENOTSOCK : -EBADF;
    return 0;
}
/* a socket whose sends or receives have a time limit (linux.c, restartable) */
static int sock_limited(int fd, int sends)
{
    long err;
    struct usock *s = sock_of(fd, &err);
    return s && (sends ? s->sndtimeo_ms : s->rcvtimeo_ms) != 0;
}

/* ------------------------------------------------------------ operations */
static uint32_t autobind_seq = 0x10000;  /* named (not a static local): linux.ko adopts statics by name */
static long so_bind(struct usock *s, struct saddr *a, int autobind)
{
    if (s->name.kind) return -EINVAL;
    if (s->family == AF_UNIX) {
        if (autobind) {                       /* an abstract name of 5 hex digits */
            for (int tries = 0; tries < 0x10000; tries++) {
                memset(a, 0, sizeof *a);
                a->kind = 2;
                a->len = ksnprintf(a->name, sizeof a->name, "%05x", (autobind_seq++) & 0xFFFFF);
                if (!unix_bound(a)) break;
            }
        } else if (a->kind == 2) {
            if (unix_bound(a)) return -EADDRINUSE;
        } else {
            struct vfs_stat st;
            if (!vfs_stat(a->name, &st)) return -EADDRINUSE;
            char dir[108];
            strlcpy(dir, a->name, sizeof dir);
            char *sl = strrchr(dir, '/');
            if (sl && sl != dir) { *sl = 0; if (vfs_stat(dir, &st) || !S_ISDIR(st.mode)) return -ENOENT; }
            int e = 0;
            vfs_file *f = vfs_open(a->name, O_CREAT | O_EXCL | O_WRONLY, 0777 | UX_SOCK_MARK, &e);   /* wine-files: stays a socket's */
            if (f) vfs_close(f);
            else if (e == -EEXIST) return -EADDRINUSE;
            else if (e == -ENOENT || e == -ENOTDIR) return e;
            /* a read-only file system: the name lives only in the registry */
        }
        s->name = *a;
        s->bound = 1;
        return 0;
    }
    /* inet */
    if (!ip_any(a->ip) && !ip_local(a->ip)) return -EADDRNOTAVAIL;
    if (!a->port) {
        a->port = ephemeral(s, s->type);
        if (!a->port) return -EADDRINUSE;
    } else if (inet_conflict(s, a, s->type)) return -EADDRINUSE;
    s->name = *a;
    s->bound = 1;
    if (s->type == SOCK_DGRAM && (ip_any(a->ip) || !((ip_v4(a->ip) >> 24) == 127 || ip_is_loop6(a->ip)))) {
        if (ns_open(s)) { }                  /* no stack socket: loopback only */
    }
    return 0;
}

static int inet_autobind(struct usock *s, const uint8_t *toward)
{
    if (s->name.kind == 3) return 0;
    struct saddr a;
    memset(&a, 0, sizeof a);
    a.kind = 3;
    if (toward && ip_is_loop6(toward)) memcpy(a.ip, toward, 16);
    else ip_set_v4(a.ip, 0);
    return (int)so_bind(s, &a, 0);
}

/* the local socket an inet loopback datagram / connection goes to */
static struct usock *inet_find(const struct saddr *d, int type, int listening)
{
    struct usock *best = 0;
    for (struct usock *b = all_socks; b; b = b->next_all) {
        if (!is_inet(b) || b->name.kind != 3 || b->name.port != d->port || b->listener) continue;
        if ((b->type == SOCK_DGRAM) != (type == SOCK_DGRAM)) continue;
        if (listening && b->state != ST_LISTEN) continue;
        if (!inet_covers(b, d->ip) && !(ip_local(d->ip) && ip_any(b->name.ip) && inet_covers(b, d->ip))) continue;
        if (!best || (!ip_any(b->name.ip) && ip_any(best->name.ip))) best = b;
    }
    return best;
}

static long so_connect(struct usock *s, struct saddr *d, int nonblock)
{
    if (s->icmp) { s->pname = *d; s->state = d->kind ? ST_CONNECTED : ST_NEW; return 0; }
    if (s->family == AF_UNIX) {
        if (s->type == SOCK_DGRAM) {
            if (d->kind == 0) { s->peer = 0; memset(&s->pname, 0, sizeof s->pname); return 0; }
            struct usock *r = unix_lookup(d, SOCK_DGRAM);
            if (!r) {
                struct vfs_stat st;
                return d->kind == 1 && vfs_stat(d->name, &st) ? -ENOENT : -ECONNREFUSED;
            }
            s->peer = r;
            s->pname = r->name;
            return 0;
        }
        if (s->state == ST_CONNECTED || s->state == ST_CLOSED) return -EISCONN;
        if (s->state == ST_LISTEN) return -EINVAL;
        struct usock *l = unix_lookup(d, 0);
        if (!l || l->type != s->type || l->state != ST_LISTEN) {
            struct vfs_stat st;
            if (d->kind == 1 && vfs_stat(d->name, &st)) return -ENOENT;
            return l && l->type != s->type && l->state == ST_LISTEN ? -EPROTOTYPE : -ECONNREFUSED;
        }
        for (;;) {
            int r = mem_connect(s, l, d);
            if (r != -EAGAIN) return r;
            if (nonblock) return -EAGAIN;
            int w = ux_wait(&l->q, 10);
            if (w == -EINTR) return -EINTR;
            l = unix_lookup(d, 0);
            if (!l || l->state != ST_LISTEN) return -ECONNREFUSED;
        }
    }
    /* inet */
    if (s->type == SOCK_DGRAM) {
        if (d->kind == 0) { s->peer = 0; memset(&s->pname, 0, sizeof s->pname); s->state = ST_NEW; return 0; }
        int r = inet_autobind(s, d->ip);
        if (r) return r;
        if (s->family == AF_INET6 && ip_any(d->ip)) ip_set_v4(d->ip, 0x7F000001);
        s->pname = *d;
        s->state = ST_CONNECTED;
        if (ip_local(d->ip)) s->peer = 0;
        return 0;
    }
    if (s->state == ST_CONNECTED || s->state == ST_CLOSED) return -EISCONN;
    if (s->state == ST_CONNECTING) return s->conn_task ? -EALREADY : -EISCONN;
    if (s->state == ST_LISTEN) return -EISCONN;
    if (ip_any(d->ip)) { if (ip_mapped(d->ip)) ip_set_v4(d->ip, 0x7F000001); else d->ip[15] = 1; }
    if (ip_local(d->ip)) {
        int r = inet_autobind(s, d->ip);
        if (r) return r;
        if (ip_any(s->name.ip)) {             /* the address it connects from: loopback of the same kind */
            if (ip_is_loop6(d->ip)) memcpy(s->name.ip, d->ip, 16);
            else ip_set_v4(s->name.ip, (ip_v4(d->ip) >> 24) == 127 ? 0x7F000001 : ip_v4(d->ip));
        }
        struct usock *l = inet_find(d, SOCK_STREAM, 1);
        if (!l) {
            if (nonblock) { s->err = ECONNREFUSED; s->state = ST_NEW; wake(s); return -EINPROGRESS; }     /* p1-ipc: s alone */
            return -ECONNREFUSED;
        }
        r = mem_connect(s, l, d);
        if (r == -EAGAIN) return nonblock ? -EAGAIN : -ECONNREFUSED;
        if (r) return r;
        s->pname = *d;
        return 0;
    }
    return net_stream_connect(s, d, nonblock);
}

static long so_listen(struct usock *s, int backlog)
{
    if (!is_conn(s)) return -EOPNOTSUPP;
    if (s->state == ST_CONNECTED || s->state == ST_CLOSED || s->state == ST_CONNECTING) return -EINVAL;
    if (s->family == AF_UNIX && !s->name.kind) return -EINVAL;
    if (is_inet(s) && s->name.kind != 3) {
        int r = inet_autobind(s, 0);
        if (r) return r;
    }
    if (backlog < 0 || backlog > 4096) backlog = 4096;
    s->backlog = backlog;
    s->pid = proc_self();
    if (s->state != ST_LISTEN && is_inet(s) && s->type == SOCK_STREAM && s->ns < 0 &&
        ip_mapped(s->name.ip) && (ip_any(s->name.ip) || (ip_v4(s->name.ip) >> 24) != 127)) {
        int ns = net_socket(NET_TCP);           /* the network side too (a miss is not an error) */
        if (ns >= 0) {
            if (net_bind(ns, ip_v4(s->name.ip), s->name.port) || net_listen(ns, backlog)) net_close(ns);
            else s->ns = ns;
        }
    }
    s->state = ST_LISTEN;
    wake(s);
    return 0;
}

/* take a connection: the new socket, or -errno */
static struct usock *so_accept(struct usock *s, int nonblock, long *err)
{
    if (s->state != ST_LISTEN) { *err = -EINVAL; return 0; }
    for (;;) {
        if (s->acq) {
            struct usock *n = s->acq;
            s->acq = n->acq_next;
            if (!s->acq) s->acq_tail = 0;
            s->nacq--;
            n->listener = 0;
            n->acq_next = 0;
            wake(s);
            return n;
        }
        if (s->ns >= 0 && (net_sock_poll(s->ns) & NET_POLLIN) && !task_in_main()) {
            uint32_t a = 0;
            uint16_t p = 0;
            int c = net_accept(s->ns, &a, &p, 1);
            if (c >= 0) {
                struct usock *n = us_new(s->family, s->type, s->proto);
                if (!n) { net_close(c); *err = -ENOMEM; return 0; }
                n->ns = c;
                n->state = ST_CONNECTED;
                n->pname.kind = 3;
                ip_set_v4(n->pname.ip, a);
                n->pname.port = p;
                struct net_sockinfo inf;
                n->name.kind = 3;
                if (!net_sock_info(c, &inf)) { ip_set_v4(n->name.ip, inf.laddr); n->name.port = inf.lport; }
                n->ns_last = net_sock_poll(c);
                return n;
            }
        }
        if (nonblock) { *err = -EAGAIN; return 0; }
        int w = ux_wait(&s->q, s->ns >= 0 ? 5 : 0);
        if (w == -EINTR) { *err = -EINTR; return 0; }
        if (s->state != ST_LISTEN) { *err = -EINVAL; return 0; }
    }
}

/* ------------------------------------------------- ICMP sockets
 * socket(AF_INET, SOCK_RAW, IPPROTO_ICMP): every ICMP message that arrives
 * (but echo requests, which the stack answers), whole IP packet; what the
 * program sends is the ICMP message with its checksum.  socket(AF_INET,
 * SOCK_DGRAM, IPPROTO_ICMP), Linux's "ping socket": echo replies (and errors
 * quoting an echo) with this socket's id, without the IP header; on send the
 * kernel puts in the id and the checksum.  Kept as SOCK_DGRAM sockets with
 * s->icmp set; the stack hands messages over through net_icmp_tap (net.h).
 * Echo requests to this machine are answered here. */
static uint16_t icmp_ident = 0x4000;

static uint16_t netp_csum16(const uint8_t *p, int len)   /* the Internet checksum */
{
    uint32_t sum = 0;
    for (int i = 0; i + 1 < len; i += 2) sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (len & 1) sum += (uint32_t)p[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static void icmp_deliver(uint32_t src, const uint8_t *ip, int iplen)
{
    int ihl = (ip[0] & 15) * 4;
    if (iplen < ihl + 8) return;
    const uint8_t *p = ip + ihl;
    int len = iplen - ihl;
    for (struct usock *s = all_socks; s; s = s->next_all) {
        if (!s->icmp || s->shut_rd || s->rq_n >= DGRAM_QMAX) continue;
        const uint8_t *d = ip;
        int dl = iplen;
        if (s->icmp == 2) {                              /* ping socket: its own echoes only */
            const uint8_t *e = p;
            if (p[0] == 3 || p[0] == 11) {
                if (len < 8 + 20 + 8) continue;
                e = p + 8 + (p[8] & 15) * 4;
                if (e + 8 > p + len || e[0] != 8) continue;
            } else if (p[0] != 0) continue;
            if (get_be16(e + 4) != s->name.port) continue;
            d = p; dl = len;
        }
        if (queue_room(s) < dl) continue;
        struct umsg *m = msg_new((uint32_t)dl);
        if (!m) return;
        memcpy(m->data, d, (size_t)dl);
        m->from.kind = 3;
        ip_set_v4(m->from.ip, src);
        q_push(s, m);
        wake(s);
    }
}

static long icmp_send(struct usock *s, const uint8_t *buf, size_t n, struct sendinfo *si)
{
    const struct saddr *d = si && si->to ? si->to : s->state == ST_CONNECTED ? &s->pname : 0;
    if (!d) return -EDESTADDRREQ;
    if (d->kind != 3 || !ip_mapped(d->ip)) return -EINVAL;
    if (n < 8 || n > 1472) return -EMSGSIZE;
    uint8_t *k = kmalloc(n + 20);
    if (!k) return -ENOMEM;
    uint8_t *icmp = k + 20;
    memcpy(icmp, buf, n);
    if (s->icmp == 2) {                                   /* ping socket: echo requests, our id, our checksum */
        if (icmp[0] != 8) { kmfree(k); return -EINVAL; }
        put_be16(icmp + 4, (uint16_t)s->name.port);
        put_be16(icmp + 2, 0);
        put_be16(icmp + 2, netp_csum16(icmp, (int)n));
    }
    uint32_t dst = ip_v4(d->ip);
    long r = (long)n;
    if (ip_local(d->ip)) {                                /* to this machine: the stack would not loop it back */
        if (icmp[0] == 8) {
            icmp[0] = 0;
            put_be16(icmp + 2, 0);
            put_be16(icmp + 2, netp_csum16(icmp, (int)n));
            memset(k, 0, 20);
            k[0] = 0x45; put_be16(k + 2, (uint16_t)(n + 20)); k[8] = 64; k[9] = 1;
            put_be32(k + 12, dst); put_be32(k + 16, dst);
            icmp_deliver(dst, k, (int)n + 20);
        }
    } else {
        int e = net_icmp_send(dst, icmp, (int)n);
        if (e < 0) r = e;
    }
    kmfree(k);
    return r;
}

static long so_send(struct usock *s, const uint8_t *buf, size_t n, int flags, int nonblock, struct sendinfo *si)
{
    if (s->icmp) return icmp_send(s, buf, n, si);
    if (flags & MSG_DONTWAIT) nonblock = 1;
    if (flags & MSG_OOB) return -EOPNOTSUPP;
    if (s->ns >= 0 && !s->peer && s->type != SOCK_DGRAM) {
        if (s->state == ST_CONNECTING) return nonblock ? -EAGAIN : -ENOTCONN;
        return net_send_bytes(s, buf, n, nonblock);
    }
    if (s->type == SOCK_STREAM) {
        if (s->state == ST_CONNECTING) return nonblock ? -EAGAIN : -ENOTCONN;
        return stream_send(s, buf, n, si, nonblock);
    }
    if (s->type == SOCK_SEQPACKET) {
        if (s->shut_wr || s->peer_gone) return -EPIPE;
        if (s->state != ST_CONNECTED || !s->peer) return -ENOTCONN;
        if (n > UNIX_BUF) return -EMSGSIZE;
        return dgram_deliver(s, s->peer, buf, n, si, nonblock);
    }
    /* datagrams */
    if (s->shut_wr) return -EPIPE;
    if (s->family == AF_UNIX) {
        struct usock *r = s->peer;
        if (si && si->to) {
            r = unix_lookup(si->to, SOCK_DGRAM);
            if (!r) {
                struct vfs_stat st;
                return si->to->kind == 1 && vfs_stat(si->to->name, &st) ? -ENOENT : -ECONNREFUSED;
            }
        } else if (!r) {
            if (s->err) { int e = s->err; s->err = 0; return -e; }
            if (s->dgram_lost) { s->dgram_lost = 0; memset(&s->pname, 0, sizeof s->pname); return -ECONNREFUSED; }
            return -ENOTCONN;
        }
        if (r->peer && r->peer != s && r != s->peer) return -EPERM;     /* it is connected to someone else */
        if (n > UNIX_BUF) return -EMSGSIZE;
        return dgram_deliver(s, r, buf, n, si, nonblock);
    }
    /* UDP */
    const struct saddr *to = si && si->to ? si->to : 0;
    struct saddr d;
    if (!to) {
        if (s->state != ST_CONNECTED) return -EDESTADDRREQ;
        d = s->pname;
    } else {
        d = *to;
    }
    if (n > 65507) return -EMSGSIZE;
    if (ip_any(d.ip)) { if (ip_mapped(d.ip)) ip_set_v4(d.ip, 0x7F000001); else d.ip[15] = 1; }
    int r = inet_autobind(s, d.ip);
    if (r) return r;
    if (s->err && !to) { int e = s->err; s->err = 0; return -e; }
    struct usock *rcv = ip_local(d.ip) ? inet_find(&d, SOCK_DGRAM, 0) : 0;
    /* self-screen: no socket here on an interface's own address: net.ko delivers it here (netp_udp_out), or drops it as this
     * did */
    int to_stack = !rcv && ip_mapped(d.ip) && ip_v4(d.ip) && ip_v4(d.ip) >> 24 != 127;
    if (ip_local(d.ip) && !to_stack) {
        if (!rcv) {
            if (!to) { s->err = ECONNREFUSED; s->seq_in++; wake(s); }   /* "port unreachable" */
            return (long)n;
        }
        if (rcv->rq_n >= DGRAM_QMAX || queue_room(rcv) < (int)n) return (long)n;   /* dropped, as UDP does */
        struct umsg *m = msg_new((uint32_t)n);
        if (!m) return -ENOMEM;
        memcpy(m->data, buf, n);
        m->from.kind = 3;
        m->from.port = s->name.port;
        if (ip_any(s->name.ip)) {
            if (ip_is_loop6(d.ip)) memcpy(m->from.ip, d.ip, 16);
            else ip_set_v4(m->from.ip, (ip_v4(d.ip) >> 24) == 127 ? 0x7F000001 : ip_v4(d.ip));
        } else memcpy(m->from.ip, s->name.ip, 16);
        q_push(rcv, m);
        wake(rcv);
        return (long)n;
    }
    if (!ip_mapped(d.ip)) return -ENETUNREACH;
    r = ns_open(s);
    if (r) return r;
    ssize_t w = net_sendto(s->ns, buf, n, ip_v4(d.ip), d.port);
    if (w < 0) return w == -EMSGSIZE ? -EMSGSIZE : w == -ENETUNREACH ? -ENETUNREACH : -EHOSTUNREACH;
    struct net_sockinfo inf;
    if (!net_sock_info(s->ns, &inf) && inf.lport && !s->name.port) s->name.port = inf.lport;
    return (long)n;
}

static long so_recv(struct usock *s, uint8_t *buf, size_t n, int flags, int nonblock, struct recvinfo *ri)
{
    if (flags & MSG_DONTWAIT) nonblock = 1;
    if (flags & MSG_OOB) return -EINVAL;
    if (s->state == ST_LISTEN) return -ENOTCONN;
    if (is_inet(s) && s->type == SOCK_DGRAM) {
        /* loopback datagrams first, then the stack's */
        uint64_t t0 = clock_ms();
        for (;;) {
            if (s->rq || s->err) return dgram_recv(s, buf, n, flags, 1, ri);
            if (s->ns >= 0) {
                long r = net_recv_bytes(s, buf, n, flags, 1, ri);
                if (r != -EAGAIN) return r;
            }
            if (s->shut_rd) return 0;
            if (nonblock) return -EAGAIN;
            int w = ux_wait(&s->q, s->ns >= 0 ? 5 : timeo(s->rcvtimeo_ms));
            if (w == -EINTR) return -EINTR;
            if (w == -ETIMEDOUT && s->ns < 0) return -EAGAIN;
            if (s->rcvtimeo_ms && clock_ms() - t0 >= s->rcvtimeo_ms) return -EAGAIN;   /* a lost answer waited for ever */
        }
    }
    if (s->ns >= 0 && !s->peer) {
        if (s->state == ST_CONNECTING) return nonblock ? -EAGAIN : -ENOTCONN;
        if (s->state == ST_NEW) return -ENOTCONN;
        return net_recv_bytes(s, buf, n, flags, nonblock, ri);
    }
    if (s->type == SOCK_STREAM) {
        if (s->state == ST_NEW) return s->family == AF_UNIX ? -EINVAL : -ENOTCONN;
        if (s->state == ST_CONNECTING && s->conn_task) return nonblock ? -EAGAIN : -ENOTCONN;
        return stream_recv(s, buf, n, flags, nonblock, ri);
    }
    if (s->type == SOCK_SEQPACKET && s->state == ST_NEW) return -ENOTCONN;
    return dgram_recv(s, buf, n, flags, nonblock, ri);
}

/* ------------------------------------------------------------ system calls */

static long sys_socket(int family, int type, int proto)
{
    int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    type &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (family != AF_UNIX && family != AF_INET && family != AF_INET6) return -EAFNOSUPPORT;
    if (family == AF_INET && proto == 1 && (type == 3 || type == SOCK_DGRAM)) {   /* ICMP */
        struct usock *s = us_new(family, SOCK_DGRAM, proto);
        if (!s) return -ENOMEM;
        s->icmp = type == 3 ? 1 : 2;
        if (s->icmp == 2) s->name.port = icmp_ident++;
        if (icmp_ident < 0x4000) icmp_ident = 0x4000;
        int fd = proc_fd_new_obj(&sock_ops, s, O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), (flags & SOCK_CLOEXEC) != 0);
        if (fd < 0) us_free(s);
        return fd;
    }
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET) return -EINVAL;
    if (family != AF_UNIX) {
        if (type == SOCK_SEQPACKET) return -ESOCKTNOSUPPORT;
        if (proto && proto != (type == SOCK_STREAM ? 6 : 17)) return -EPROTONOSUPPORT;
    } else if (proto && proto != 1) return -EPROTONOSUPPORT;   /* PF_UNIX's own number */
    struct usock *s = us_new(family, type, proto);
    if (!s) return -ENOMEM;
    int fd = proc_fd_new_obj(&sock_ops, s, O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), (flags & SOCK_CLOEXEC) != 0);
    if (fd < 0) us_free(s);
    return fd;
}

static long sys_socketpair(struct uthread *t, int family, int type, int proto, uint64_t usv)
{
    int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    type &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (family != AF_UNIX) return family == AF_INET || family == AF_INET6 ? -EOPNOTSUPP : -EAFNOSUPPORT;
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET) return -EINVAL;
    if (proto && proto != 1) return -EPROTONOSUPPORT;
    struct usock *a = us_new(family, type, proto), *b = us_new(family, type, proto);
    if (!a || !b) { if (a) us_free(a); if (b) us_free(b); return -ENOMEM; }
    link_pair(a, b);
    a->peer_pid = b->peer_pid = proc_self();
    int of = O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), ce = (flags & SOCK_CLOEXEC) != 0;
    int fa = proc_fd_new_obj(&sock_ops, a, of, ce);
    if (fa < 0) { us_free(a); us_free(b); return fa; }
    int fb = proc_fd_new_obj(&sock_ops, b, of, ce);
    if (fb < 0) { p_close(fa); us_free(b); return fb; }
    int fds[2] = { fa, fb };
    if (ucopy_out(MM(t), usv, fds, 8, 1)) { p_close(fa); p_close(fb); return -EFAULT; }
    return 0;
}

static long get_addr(struct uthread *t, struct usock *s, uint64_t ua, uint32_t len, struct saddr *o, int bind)
{
    uint8_t k[128];
    if (len > 128) len = 128;
    if (len && ucopy_in(MM(t), k, ua, len, 1)) return -EFAULT;
    int r = addr_in(s, k, len, o, bind);
    int no = r >= 0 && FENCED(t) ? fence_addr(t, s, o, bind, r) : 0;
    return no ? no : r;
}

static long put_addr(struct uthread *t, struct usock *s, const struct saddr *a, uint64_t ua, uint64_t ulen)
{
    if (!ua) return 0;
    uint32_t cap;
    if (ucopy_in(MM(t), &cap, ulen, 4, 1)) return -EFAULT;
    if ((int32_t)cap < 0) return -EINVAL;
    uint8_t k[128];
    uint32_t n = addr_out(s, a, k);
    if (ucopy_out(MM(t), ua, k, n < cap ? n : cap, 1)) return -EFAULT;
    if (ucopy_out(MM(t), ulen, &n, 4, 1)) return -EFAULT;
    return 0;
}

static long sys_bind(struct uthread *t, int fd, uint64_t ua, uint32_t len)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    struct saddr a;
    long r = get_addr(t, s, ua, len, &a, 1);
    if (r < 0) return r;
    if (is_inet(s) && s->family == AF_INET && a.kind == 3) { }
    return so_bind(s, &a, r == 1);
}

static long sys_connect(struct uthread *t, int fd, uint64_t ua, uint32_t len)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    struct saddr a;
    long r = get_addr(t, s, ua, len, &a, 0);
    if (r < 0) return r;
    return so_connect(s, &a, (proc_fd_getflags(fd) & O_NONBLOCK) != 0);
}

static long sys_accept(struct uthread *t, int fd, uint64_t ua, uint64_t ulen, int flags)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (!is_conn(s)) return -EOPNOTSUPP;
    struct usock *n = so_accept(s, (proc_fd_getflags(fd) & O_NONBLOCK) != 0, &err);
    if (!n) return err;
    int nfd = proc_fd_new_obj(&sock_ops, n, O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), (flags & SOCK_CLOEXEC) != 0);
    if (nfd < 0) { us_close(n); return nfd; }
    if (ua) {
        long r = put_addr(t, n, &n->pname, ua, ulen);
        if (r) return r;
    }
    return nfd;
}

static long sys_getname(struct uthread *t, int fd, uint64_t ua, uint64_t ulen, int peer)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    struct saddr a;
    if (peer) {
        if (s->type == SOCK_DGRAM ? !s->pname.kind || (s->family == AF_UNIX && !s->peer)
                                  : (s->state != ST_CONNECTED && s->state != ST_CLOSED) || (s->state == ST_CLOSED && !s->pname.kind))
            return -ENOTCONN;
        a = s->pname;
    } else {
        own_name(s, &a);
    }
    return put_addr(t, s, &a, ua, ulen);
}

static long sys_shutdown(int fd, int how)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    if (how < 0 || how > 2) return -EINVAL;
    if (is_conn(s) && s->state != ST_CONNECTED && s->state != ST_CLOSED && !(s->state == ST_LISTEN))
        return -ENOTCONN;
    if (how != 1) s->shut_rd = 1;
    if (how != 0) s->shut_wr = 1;
    if (s->ns >= 0 && !s->peer && s->type != SOCK_DGRAM) net_shutdown(s->ns, how == 0 ? NET_SHUT_RD : how == 1 ? NET_SHUT_WR : NET_SHUT_RDWR);
    struct usock *p = s->peer;
    if (p && is_conn(s)) {
        if (how != 0) { p->peer_eof = 1; p->seq_in++; }
        if (how != 1 && s->family == AF_UNIX) { p->seq_out++; }
        wake(p);
    }
    if (s->state == ST_LISTEN && how != 1) {
        while (s->acq) { struct usock *c = s->acq; s->acq = c->acq_next; c->listener = 0; us_close(c); }
        s->nacq = 0;
        s->acq_tail = 0;
    }
    s->seq_in++;
    s->seq_out++;
    wake(s);
    return 0;
}

/* gather a msghdr's iovecs */
static long iov_total(struct uthread *t, uint64_t uiov, uint64_t cnt, uint64_t *iov, size_t *total)
{
    if (cnt > 1024) return -EMSGSIZE;
    *total = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        if (ucopy_in(MM(t), iov + 2 * i, uiov + 16 * i, 16, 1)) return -EFAULT;
        if ((int64_t)iov[2 * i + 1] < 0) return -EINVAL;
        *total += iov[2 * i + 1];
    }
    return 0;
}
static long iov_in(struct uthread *t, const uint64_t *iov, uint64_t cnt, size_t skip, uint8_t *k, size_t n)
{
    size_t got = 0;
    for (uint64_t i = 0; i < cnt && got < n; i++) {
        uint64_t b = iov[2 * i], l = iov[2 * i + 1];
        if (skip >= l) { skip -= l; continue; }
        size_t c = (size_t)(l - skip);
        if (c > n - got) c = n - got;
        if (ucopy_in(MM(t), k + got, b + skip, c, 1)) return -EFAULT;
        got += c;
        skip = 0;
    }
    return (long)got;
}
static long iov_out(struct uthread *t, const uint64_t *iov, uint64_t cnt, const uint8_t *k, size_t n)
{
    size_t put = 0;
    for (uint64_t i = 0; i < cnt && put < n; i++) {
        size_t c = (size_t)iov[2 * i + 1];
        if (c > n - put) c = n - put;
        if (c && ucopy_out(MM(t), iov[2 * i], k + put, c, 1)) return -EFAULT;
        put += c;
    }
    return 0;
}

/* SCM_RIGHTS / SCM_CREDENTIALS from a program's control buffer */
static long cmsg_in(struct uthread *t, uint64_t uc, uint64_t clen, struct sendinfo *si)
{
    if (!clen) return 0;
    if (clen > 4096) return -ENOBUFS;
    uint8_t *k = kmalloc((size_t)clen);
    if (!k) return -ENOMEM;
    long r = 0;
    if (ucopy_in(MM(t), k, uc, (size_t)clen, 1)) r = -EFAULT;
    for (uint64_t off = 0; !r && off + 16 <= clen; ) {
        uint64_t len;
        int level, type;
        memcpy(&len, k + off, 8);
        memcpy(&level, k + off + 8, 4);
        memcpy(&type, k + off + 12, 4);
        if (len < 16 || off + len > clen) { r = -EINVAL; break; }
        if (level != SOL_SOCKET) { r = -EINVAL; break; }
        if (type == SCM_RIGHTS) {
            int n = (int)((len - 16) / 4);
            if (n <= 0) { off += (len + 7) & ~7ull; continue; }
            if (si->nfds + n > SCM_MAX_FD) { r = -EINVAL; break; }
            struct pfile **nf = kmalloc((size_t)(si->nfds + n) * sizeof *nf);
            if (!nf) { r = -ENOMEM; break; }
            if (si->nfds) memcpy(nf, si->fds, (size_t)si->nfds * sizeof *nf);
            kmfree(si->fds);
            si->fds = nf;
            for (int i = 0; i < n; i++) {
                int fd;
                memcpy(&fd, k + off + 16 + 4 * i, 4);
                struct pfile *f = proc_fd_get(fd);
                if (!f) { r = -EBADF; break; }
                si->fds[si->nfds++] = f;
            }
        } else if (type == SCM_CREDENTIALS) {
            if (len < 16 + 12) { r = -EINVAL; break; }
            int c[3];
            memcpy(c, k + off + 16, 12);
            if (c[0] != proc_self()) { r = -EPERM; break; }
            si->has_cred = 1;
            si->cpid = c[0]; si->cuid = c[1]; si->cgid = c[2];
        } else { r = -EINVAL; break; }
        off += (len + 7) & ~7ull;
    }
    kmfree(k);
    return r;
}
static void sendinfo_drop(struct sendinfo *si)
{
    for (int i = 0; i < si->nfds; i++) proc_pfile_put(si->fds[i]);
    kmfree(si->fds);
    si->fds = 0;
    si->nfds = 0;
}

static long do_sendmsg(struct uthread *t, int fd, uint64_t umsg, int flags)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    uint64_t h[7];
    if (ucopy_in(MM(t), h, umsg, 56, 1)) return -EFAULT;
    uint64_t iov[2048];
    size_t total;
    long r = iov_total(t, h[2], h[3], iov, &total);
    if (r) return r;
    struct sendinfo si;
    memset(&si, 0, sizeof si);
    struct saddr to;
    if (h[0] && (uint32_t)h[1]) {
        r = get_addr(t, s, h[0], (uint32_t)h[1], &to, 0);
        if (r < 0) return r;
        if (is_conn(s)) { if (s->state != ST_CONNECTED && s->family == AF_UNIX) return -ENOTCONN; }
        else si.to = &to;
    }
    r = cmsg_in(t, h[4], h[5], &si);
    if (r) { sendinfo_drop(&si); return r; }
    if (si.nfds && s->family != AF_UNIX) { sendinfo_drop(&si); return -EINVAL; }
    if (si.nfds && FENCED(t) && !fence_may_pass(s, si.fds, si.nfds)) { sendinfo_drop(&si); return -EPERM; }
    int nonblock = (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    long res;
    if (s->type == SOCK_STREAM) {
        size_t done = 0;
        res = 0;
        uint8_t *k = kmalloc(PIECE);
        if (!k) { sendinfo_drop(&si); return -ENOMEM; }
        do {
            size_t c = total - done > PIECE ? PIECE : total - done;
            long g = iov_in(t, iov, h[3], done, k, c);
            if (g < 0) { res = done ? (long)done : g; break; }
            long w = so_send(s, k, c, flags, nonblock, &si);
            if (w < 0) { res = done ? (long)done : w; break; }
            done += (size_t)w;
            res = (long)done;
            if ((size_t)w < c) break;
        } while (done < total);
        kmfree(k);
    } else {
        if (total > UNIX_BUF + 1024) { sendinfo_drop(&si); return -EMSGSIZE; }
        uint8_t *k = kmalloc(total ? total : 1);
        if (!k) { sendinfo_drop(&si); return -ENOMEM; }
        long g = iov_in(t, iov, h[3], 0, k, total);
        res = g < 0 ? g : so_send(s, k, total, flags, nonblock, &si);
        kmfree(k);
    }
    sendinfo_drop(&si);
    if (res == -EPIPE && !(flags & MSG_NOSIGNAL)) proc_kill(proc_self(), 13);
    return res;
}

static long do_recvmsg(struct uthread *t, int fd, uint64_t umsg, int flags)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    uint64_t h[7];
    if (ucopy_in(MM(t), h, umsg, 56, 1)) return -EFAULT;
    uint64_t iov[2048];
    size_t total;
    long r = iov_total(t, h[2], h[3], iov, &total);
    if (r) return r;
    size_t cap = total > 262144 ? 262144 : total;
    uint8_t *k = kmalloc(cap ? cap : 1);
    if (!k) return -ENOMEM;
    struct recvinfo ri;
    memset(&ri, 0, sizeof ri);
    long n = so_recv(s, k, cap, flags & ~MSG_CMSG_CLOEXEC, (proc_fd_getflags(fd) & O_NONBLOCK) != 0, &ri);
    if (total > cap && n == (long)cap) sock_cut(s);
    if (n >= 0 && iov_out(t, iov, h[3], k, (size_t)n > cap ? cap : (size_t)n)) n = -EFAULT;
    kmfree(k);
    if (n < 0) {
        for (int i = 0; i < ri.nfds; i++) proc_pfile_put(ri.fds[i]);
        kmfree(ri.fds);
        return n;
    }
    /* the sender's name */
    if (h[0]) {
        uint32_t nl = 0;
        if (s->type == SOCK_DGRAM || (is_inet(s) && ri.from.kind)) {
            uint8_t a[128];
            nl = addr_out(s, &ri.from, a);
            if (s->family == AF_UNIX && ri.from.kind == 0) nl = 0;
            uint32_t c = nl < (uint32_t)h[1] ? nl : (uint32_t)h[1];
            if (c && ucopy_out(MM(t), h[0], a, c, 1)) n = -EFAULT;
        }
        h[1] = (h[1] & ~0xFFFFFFFFull) | nl;
    }
    /* control messages: credentials first, then the fds */
    uint64_t clen = h[5], used = 0;
    int oflags = ri.flags;
    uint8_t *c = clen ? kzalloc((size_t)(clen > 8192 ? 8192 : clen)) : 0;
    if (clen > 8192) clen = 8192;
    if (ri.has_cred) {
        if (clen - used >= 16 + 12 && c) {
            uint64_t l = 16 + 12;
            int lv = SOL_SOCKET, ty = SCM_CREDENTIALS;
            memcpy(c + used, &l, 8); memcpy(c + used + 8, &lv, 4); memcpy(c + used + 12, &ty, 4);
            int cr[3] = { ri.cpid, ri.cuid, ri.cgid };
            memcpy(c + used + 16, cr, 12);
            used += 32;
            if (used > clen) used = clen;
        } else oflags |= MSG_CTRUNC;
    }
    if (ri.nfds) {
        int fit = clen > used + 16 && c ? (int)((clen - used - 16) / 4) : 0;
        if (fit < ri.nfds) oflags |= MSG_CTRUNC;
        int placed = 0;
        for (int i = 0; i < ri.nfds; i++) {
            if (i < fit) {
                int nfd = proc_pfile_install(ri.fds[i], (flags & MSG_CMSG_CLOEXEC) != 0);
                if (nfd < 0) { proc_pfile_put(ri.fds[i]); oflags |= MSG_CTRUNC; fit = i; continue; }
                if (FENCED(t) && (nfd = fence_got_fd(s, nfd, (flags & MSG_CMSG_CLOEXEC) != 0)) < 0) { oflags |= MSG_CTRUNC; fit = i; continue; }
                memcpy(c + used + 16 + 4 * placed, &nfd, 4);
                placed++;
            } else proc_pfile_put(ri.fds[i]);
        }
        kmfree(ri.fds);
        if (placed) {
            uint64_t l = 16 + 4 * (uint64_t)placed;
            int lv = SOL_SOCKET, ty = SCM_RIGHTS;
            memcpy(c + used, &l, 8); memcpy(c + used + 8, &lv, 4); memcpy(c + used + 12, &ty, 4);
            used += (l + 7) & ~7ull;
            if (used > clen) used = clen;
        }
    }
    if (used && ucopy_out(MM(t), h[4], c, (size_t)used, 1)) n = -EFAULT;
    kmfree(c);
    h[5] = used;
    h[6] = (h[6] & ~0xFFFFFFFFull) | (uint32_t)oflags;
    if (ucopy_out(MM(t), umsg + 8, &h[1], 4, 1) || ucopy_out(MM(t), umsg + 40, &h[5], 8, 1) ||
        ucopy_out(MM(t), umsg + 48, &h[6], 4, 1))
        n = -EFAULT;
    return n;
}

static long sys_sendto(struct uthread *t, int fd, uint64_t ubuf, uint64_t n, int flags, uint64_t ua, uint32_t alen)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    struct sendinfo si;
    memset(&si, 0, sizeof si);
    struct saddr to;
    if (ua && alen && !is_conn(s)) {
        long r = get_addr(t, s, ua, alen, &to, 0);
        if (r < 0) return r;
        si.to = &to;
    } else if (ua && alen && is_conn(s) && s->state != ST_CONNECTED && s->family != AF_UNIX) {
        long r = get_addr(t, s, ua, alen, &to, 0);
        if (r < 0) return r;
    }
    int nonblock = (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    long res;
    if (s->type == SOCK_STREAM) {
        size_t done = 0;
        uint8_t *k = kmalloc(PIECE);
        if (!k) return -ENOMEM;
        res = 0;
        do {
            size_t c = n - done > PIECE ? PIECE : (size_t)(n - done);
            if (c && ucopy_in(MM(t), k, ubuf + done, c, 1)) { res = done ? (long)done : -EFAULT; break; }
            long w = so_send(s, k, c, flags, nonblock, 0);
            if (w < 0) { res = done ? (long)done : w; break; }
            done += (size_t)w;
            res = (long)done;
            if ((size_t)w < c || !c) break;
        } while (done < n);
        kmfree(k);
    } else {
        if (n > UNIX_BUF + 1024 && s->family == AF_UNIX) return -EMSGSIZE;
        if (n > 65536 && is_inet(s)) return -EMSGSIZE;
        uint8_t *k = kmalloc(n ? (size_t)n : 1);
        if (!k) return -ENOMEM;
        if (n && ucopy_in(MM(t), k, ubuf, (size_t)n, 1)) res = -EFAULT;
        else res = so_send(s, k, (size_t)n, flags, nonblock, &si);
        kmfree(k);
    }
    if (res == -EPIPE && !(flags & MSG_NOSIGNAL)) proc_kill(proc_self(), 13);
    return res;
}

static long sys_recvfrom(struct uthread *t, int fd, uint64_t ubuf, uint64_t n, int flags, uint64_t ua, uint64_t ulen)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    size_t cap = n > 262144 ? 262144 : (size_t)n;
    uint8_t *k = kmalloc(cap ? cap : 1);
    if (!k) return -ENOMEM;
    struct recvinfo ri;
    memset(&ri, 0, sizeof ri);
    uint32_t gen = kpoll_gen();
    int nonblock = (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    long r = so_recv(s, k, cap, flags, nonblock, &ri);
    /* both ends are here (what comes over the network moves no kpoll_gen) */
    if (r == -EAGAIN && (nonblock || (flags & MSG_DONTWAIT)) && s->peer && is_conn(s)) ask_note(t, fd, flags, gen);
    for (int i = 0; i < ri.nfds; i++) proc_pfile_put(ri.fds[i]);   /* recv(2) has no room for fds */
    kmfree(ri.fds);
    if (n > cap && r == (long)cap) sock_cut(s);
    if (r > 0 && ucopy_out(MM(t), ubuf, k, (size_t)r > cap ? cap : (size_t)r, 1)) r = -EFAULT;
    kmfree(k);
    if (r >= 0 && ua) {
        if (s->type == SOCK_DGRAM || ri.from.kind) {
            if (s->family == AF_UNIX && ri.from.kind == 0) {
                uint32_t z = 0;
                if (ucopy_out(MM(t), ulen, &z, 4, 1)) r = -EFAULT;
            } else if (put_addr(t, s, &ri.from, ua, ulen)) r = -EFAULT;
        } else if (s->type != SOCK_DGRAM && s->family == AF_UNIX) {
            uint32_t z = 0;
            if (ucopy_out(MM(t), ulen, &z, 4, 1)) r = -EFAULT;
        } else if (put_addr(t, s, &s->pname, ua, ulen)) r = -EFAULT;
    }
    return r;
}

static long sys_setsockopt(struct uthread *t, int fd, int level, int opt, uint64_t uv, uint32_t len)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    int v = 0;
    uint64_t tv[2] = { 0, 0 };
    if (level == SOL_SOCKET && (opt == 20 || opt == 21 || opt == 66 || opt == 67)) {
        if (len < 16) return -EINVAL;
        if (ucopy_in(MM(t), tv, uv, 16, 1)) return -EFAULT;
    } else if (len >= 4) {
        if (ucopy_in(MM(t), &v, uv, 4, 1)) return -EFAULT;
    } else if (len > 0) {
        uint8_t b;
        if (ucopy_in(MM(t), &b, uv, 1, 1)) return -EFAULT;
        v = b;
    } else if (!(level == SOL_SOCKET && opt == 25)) return -EINVAL;
    if (level == SOL_SOCKET) {
        if ((opt == 7 || opt == 8 || opt == 32 || opt == 33) && FENCED(t) && (uint32_t)v > UNIX_BUF / 2) v = UNIX_BUF / 2;   /* it is the kernel's memory */
        switch (opt) {
        case 2: s->reuseaddr = v != 0; return 0;
        case 15: s->reuseport = v != 0; return 0;
        case 9: s->keepalive = v != 0; return 0;
        case 6: s->broadcast = v != 0; return 0;
        case 10: s->oobinline = v != 0; return 0;
        case 7: case 32: s->sndbuf = v < 2304 ? 2304 : (uint32_t)v > 0x7FFFFFFF / 2 ? 0x7FFFFFFF / 2 : (uint32_t)v; return 0;
        case 8: case 33: s->rcvbuf = v < 2304 ? 1152 : (uint32_t)v > 0x7FFFFFFF / 2 ? 0x7FFFFFFF / 2 : (uint32_t)v; return 0;
        case 16: s->passcred = v != 0; return 0;
        case 18: s->rcvlowat = v; return 0;
        case 20: case 66: s->rcvtimeo_ms = (uint32_t)(tv[0] * 1000 + tv[1] / 1000); if (!s->rcvtimeo_ms && (tv[0] || tv[1])) s->rcvtimeo_ms = 1; return 0;
        case 21: case 67: s->sndtimeo_ms = (uint32_t)(tv[0] * 1000 + tv[1] / 1000); if (!s->sndtimeo_ms && (tv[0] || tv[1])) s->sndtimeo_ms = 1; return 0;
        case 36:                             /* windscribe: SO_MARK.  Behind the fence it means nothing: no way past the VPN */
            if (!is_inet(s) || FENCED(t)) return 0;
            return us_mark_set(s, (uint32_t)v);
        case 1: case 5: case 13: case 14: case 19: case 25: case 34: case 42: case 47: case 60: return 0;
        }
        return -ENOPROTOOPT;
    }
    if (!is_inet(s)) return -EOPNOTSUPP;
    if (level == 6) {                        /* IPPROTO_TCP */
        if (s->type != SOCK_STREAM) return -ENOPROTOOPT;
        if (opt == 1) { s->nodelay = v != 0; return 0; }
        return 0;
    }
    if (level == 41) {                       /* IPPROTO_IPV6 */
        if (s->family != AF_INET6) return -ENOPROTOOPT;
        if (opt == 26) {
            if (s->name.kind) return -EINVAL;
            s->v6only = v != 0;
            return 0;
        }
        return 0;
    }
    if (level == 0 || level == 17) return 0;   /* IPPROTO_IP, IPPROTO_UDP: accepted */
    return -ENOPROTOOPT;
}

static long sys_getsockopt(struct uthread *t, int fd, int level, int opt, uint64_t uv, uint64_t ulen)
{
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s) return err;
    uint32_t cap;
    if (ucopy_in(MM(t), &cap, ulen, 4, 1)) return -EFAULT;
    if ((int32_t)cap < 0) return -EINVAL;
    uint8_t k[64];
    memset(k, 0, sizeof k);
    uint32_t n = 4;
    int v = 0;
    if (level == SOL_SOCKET) {
        switch (opt) {
        case 2: v = s->reuseaddr; break;
        case 15: v = s->reuseport; break;
        case 3: v = s->type; break;
        case 4: v = s->err; s->err = 0; break;
        case 9: v = s->keepalive; break;
        case 6: v = s->broadcast; break;
        case 10: v = s->oobinline; break;
        case 7: v = (int)(s->sndbuf * 2); break;
        case 8: v = (int)(s->rcvbuf * 2); break;
        case 16: v = s->passcred; break;
        case 18: v = s->rcvlowat ? s->rcvlowat : 1; break;
        case 19: v = 1; break;
        case 30: v = s->state == ST_LISTEN; break;
        case 38: v = s->proto ? s->proto : is_inet(s) ? (s->type == SOCK_STREAM ? 6 : 17) : 0; break;
        case 39: v = s->family; break;
        case 17: {                           /* SO_PEERCRED */
            /* no peer (inet, unconnected): pid 0, the overflow ids, as Linux */
            int c[3] = { 0, 65534, 65534 };
            if (s->family == AF_UNIX && s->has_peer) { c[0] = s->peer_pid; c[1] = 0; c[2] = 0; }
            if (s->family == AF_UNIX && s->state == ST_LISTEN) { c[0] = s->pid; c[1] = 0; c[2] = 0; }
            memcpy(k, c, 12);
            n = 12;
            break; }
        case 20: case 21: case 66: case 67: {
            uint32_t ms = (opt == 20 || opt == 66) ? s->rcvtimeo_ms : s->sndtimeo_ms;
            uint64_t tv[2] = { ms / 1000, (ms % 1000) * 1000 };
            memcpy(k, tv, 16);
            n = 16;
            break; }
        case 13: n = 8; break;               /* SO_LINGER: off */
        case 36: v = (int)us_mark_of(s); break;          /* windscribe: SO_MARK */
        case 1: case 5: case 25: break;
        case 31: return -ENOPROTOOPT;
        case 59: return -ENODATA;
        default: return -ENOPROTOOPT;
        }
        if (n == 4) memcpy(k, &v, 4);
    } else if (is_inet(s) && level == 6) {
        if (s->type != SOCK_STREAM) return -ENOPROTOOPT;
        if (opt == 1) v = s->nodelay;
        else if (opt == 2) v = 1460;
        else if (opt == 11) { n = cap < 64 ? cap : 64; v = 0; k[0] = (uint8_t)(s->state == ST_CONNECTED ? 1 : 7); goto out; }
        else v = 0;
        memcpy(k, &v, 4);
    } else if (is_inet(s) && level == 41) {
        if (s->family != AF_INET6) return -ENOPROTOOPT;
        v = opt == 26 ? s->v6only : 0;
        memcpy(k, &v, 4);
    } else if (is_inet(s) && level == 0) {
        if (opt == 4) { n = 0; goto out; }           /* IP_OPTIONS: none.  sshd turns away a connection that has some */
        v = opt == 2 ? 64 : 0;
        memcpy(k, &v, 4);
    } else return -ENOPROTOOPT;
out:
    if (n > cap) n = cap;
    if (n && ucopy_out(MM(t), uv, k, n, 1)) return -EFAULT;
    if (ucopy_out(MM(t), ulen, &n, 4, 1)) return -EFAULT;
    return 0;
}

/* the interface ioctls (net_linux.c does the work on a kernel
 * copy of the struct ifreq; dvnet.h lists them) */
static long ux_ifioctl(uint32_t req, uint64_t arg, struct uthread *t)
{
    uint8_t r[40];
    if (req == 0x8912) {                     /* SIOCGIFCONF: struct ifconf { int len; void *buf; } */
        uint8_t c[16];
        if (ucopy_in(t->up->mm, c, arg, 16, 1)) return -EFAULT;
        int cap = (int)get_le32(c);
        uint64_t ub = get_le64(c + 8);
        int n;
        if (!ub) n = net_linux_ifconf(0, 0);
        else {
            if (cap < 0) return -EINVAL;
            if (cap > 40 * 8) cap = 40 * 8;
            uint8_t k[40 * 8];
            n = net_linux_ifconf(k, cap);
            if (n && ucopy_out(t->up->mm, ub, k, (size_t)n, 1)) return -EFAULT;
        }
        put_le32(c, (uint32_t)n);
        return ucopy_out(t->up->mm, arg, c, 4, 1) ? -EFAULT : 0;
    }
    if (ucopy_in(t->up->mm, r, arg, 40, 1)) return -EFAULT;
    struct dvnet_ifinfo info;
    long rc = net_linux_ifreq(req, r, &info);
    if (rc < 0) return rc;
    if (req == DVNET_SIOC_INFO)
        return ucopy_out(t->up->mm, get_le64(r + 16), &info, sizeof info, 1) ? -EFAULT : 0;
    if (rc == 1 && ucopy_out(t->up->mm, arg, r, 40, 1)) return -EFAULT;
    return 0;
}

long ux_sock_ioctl(int fd, uint32_t req, uint64_t arg, struct uthread *t)
{
    void *o = 0;
    const struct kobj_ops *ko = proc_fd_ops(fd, &o);
    if (ko == &nl_ops) return (req & 0xFF00) == 0x8900 ? ux_ifioctl(req, arg, t) : -ENOTTY;   /* windscribe: on a netlink socket too */
    if (ko != &sock_ops) return -ENOSYS;
    struct usock *s = o;
    int v = 0;
    if ((req & 0xFF00) == 0x8900 && req != 0x8905) return ux_ifioctl(req, arg, t);
    switch (req) {
    case 0x541B:                             /* FIONREAD / SIOCINQ */
        if (s->state == ST_LISTEN) return -EINVAL;
        if (s->rq) v = s->type == SOCK_STREAM ? (int)s->rq_bytes : (int)s->rq->len;
        else if (s->ns >= 0) {
            struct net_sockinfo inf;
            if (!net_sock_info(s->ns, &inf)) v = (int)inf.rx_queued;
        }
        break;
    case 0x5411:                             /* TIOCOUTQ / SIOCOUTQ */
        v = 0;
        break;
    case 0x8905:                             /* SIOCATMARK */
        v = 0;
        break;
    default:
        return -ENOTTY;
    }
    return ucopy_out(t->up->mm, arg, &v, 4, 1) ? -EFAULT : 0;
}

/* recvmmsg / sendmmsg: one message at a time through the plain calls */
static long sys_mmsg(struct uthread *t, int fd, uint64_t uvec, uint32_t vlen, int flags, int send)
{
    if (vlen > 1024) vlen = 1024;
    long done = 0;
    for (uint32_t i = 0; i < vlen; i++) {
        uint64_t m = uvec + 64 * (uint64_t)i;
        long r = send ? do_sendmsg(t, fd, m, flags) : do_recvmsg(t, fd, m, i ? (flags | MSG_DONTWAIT) : flags);
        if (r < 0) return done ? done : r;
        uint32_t len = (uint32_t)r;
        if (ucopy_out(MM(t), m + 56, &len, 4, 1)) return done ? done : -EFAULT;
        done++;
        if (!send && (flags & 0x10000)) flags |= MSG_DONTWAIT;   /* MSG_WAITFORONE */
    }
    return done;
}

static long sock_sys(struct uthread *t, long nr);
/* recv-spin: the calls whose first argument is a socket's fd */
static int sock_fd_call(long nr)
{
    return (nr >= 42 && nr <= 52) || nr == 54 || nr == 55 || nr == 288 || nr == 299 || nr == 307;
}
/* recv-spin: the open file a call is about stays open until the call is over, as on Linux (fence_pin does it for fenced
 * apps, do_read for every read).  Without it, close() in another thread freed the socket under a thread that waited in
 * recv: that one slept on a wait queue that was no longer there, so neither SIGKILL nor linux.ko's live update could
 * wake it ("busy: 1 inside the Linux layer: ... system call 45": a server whose frame loop closes a socket while
 * another thread waits in recv on it) */
long ux_sys_sock(struct uthread *t, long nr)
{
    struct pfile *pin = sock_fd_call(nr) ? proc_fd_get((int)UARG0(t)) : 0;
    long r = sock_sys(t, nr);
    if (pin) proc_pfile_put(pin);
    return r;
}
static long sock_sys(struct uthread *t, long nr)
{
    uint64_t a0 = UARG0(t), a1 = UARG1(t), a2 = UARG2(t), a3 = UARG3(t), a4 = UARG4(t), a5 = UARG5(t);
    int fd = (int)a0;
    if (nr != 41 && nr != 53) {                          /* windscribe: a netlink socket's calls */
        long r = nl_sys(t, nr, fd, a1, a2, a3, a4, a5);
        if (r != -ENOSYS) return r;
    }
    switch (nr) {
    case 41: if ((int)a0 == 16) return nl_socket(t, (int)a1 & ~(SOCK_NONBLOCK | SOCK_CLOEXEC), (int)a2, (int)a1 & (SOCK_NONBLOCK | SOCK_CLOEXEC));
             return sys_socket((int)a0, (int)a1, (int)a2);
    case 53: return sys_socketpair(t, (int)a0, (int)a1, (int)a2, a3);
    case 49: return sys_bind(t, fd, a1, (uint32_t)a2);
    case 42: return sys_connect(t, fd, a1, (uint32_t)a2);
    case 50: {
        long err = 0;
        struct usock *s = sock_of(fd, &err);
        return s ? so_listen(s, (int)a1) : err; }
    case 43: return sys_accept(t, fd, a1, a2, 0);
    case 288: return sys_accept(t, fd, a1, a2, (int)a3);
    case 51: return sys_getname(t, fd, a1, a2, 0);
    case 52: return sys_getname(t, fd, a1, a2, 1);
    case 48: return sys_shutdown(fd, (int)a1);
    case 44: return sys_sendto(t, fd, a1, a2, (int)a3, a4, (uint32_t)a5);
    case 45: return sys_recvfrom(t, fd, a1, a2, (int)a3, a4, a5);
    case 46: {
        long r = do_sendmsg(t, fd, a1, (int)a2);
        return r; }
    case 47: return do_recvmsg(t, fd, a1, (int)a2);
    case 54: return sys_setsockopt(t, fd, (int)a1, (int)a2, a3, (uint32_t)a4);
    case 55: return sys_getsockopt(t, fd, (int)a1, (int)a2, a3, a4);
    case 299: return sys_mmsg(t, fd, a1, (uint32_t)a2, (int)a3, 0);
    case 307: return sys_mmsg(t, fd, a1, (uint32_t)a2, (int)a3, 1);
    }
    return NEED_CPU0;
}

/* ------------------------------------------------------------ init */
/* linux.ko's init (linux_fs.c's ux_fs_init); linux_mod.c clears net_icmp_tap
 * when the module goes with no successor */
void ux_sock_init(void)
{
    kloop_add("ux-net-watch", net_watch, 0);
    net_icmp_tap = icmp_deliver;                 /* ICMP sockets */
    net_linux_init();                            /* /proc/net/* (net_linux.c) */
}
