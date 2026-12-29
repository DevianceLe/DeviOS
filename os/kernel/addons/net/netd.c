/* netd.c -- (part of the module net.ko: netmod.h) the kernel's side of the ring-3 network daemons.
 *
 *  /dev/netctl   dv-netd's channel (netctl.h): DHCP messages both ways, the
 *                leases it sets, the upcalls (DNS, NTP, clock settings) the
 *                kernel's own code makes, the time zone it hands down.
 *  supervisor    starts /usr/bin/dv-netd early at boot (and again when it
 *                ends), and /usr/bin/dv-wifi while the Wi-Fi driver's
 *                /dev/wifi exists (wifictl.h).  netd=0 on the command line
 *                starts neither (tests).  After three ends in ten minutes the
 *                previous version (kept by the updater) runs, if there is one.
 *
 * The kernel keeps every address it was given when dv-netd ends: open
 * connections carry on, and the restarted daemon takes the
 * lease over (NCI_SYNC).
 *
 * Markers: "netd: dv-netd starts (pid N)", "netd: dv-netd is up (protocol
 * N)", "netd: dv-netd (pid N) ended (status S)", the same for dv-wifi. */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "session.h"
#include "net_priv.h"
#include "../spawnwarm.h"          /* the daemon's file read by a task before the main loop starts it */
#include "netctl.h"
#include "module.h"

/* clock.c's half (not in clock.h: only this file hands them over) */
void clock_netd_set(const struct nc_clock *c, uint32_t len);
int64_t clock_ntp_adjust(int64_t offset_us);

/* SNTP's result: clock.c takes the offset, the log line is ours (from clock.c) */
static void ntp_done(const struct nc_ntp *n)
{
    int64_t rtc_before = clock_ntp_adjust(n->offset_us), now = clock_time();
    char ip[16];
    net_format_ip(n->server_ip, ip, sizeof ip);
    klog(KLOG_INFO, "ntp: synced to %s offset %ld ms", n->server, (long)(n->offset_us / 1000));
    klog(KLOG_INFO, "ntp: server %s stratum %d delay %ld us, rtc was %ld s off, now %ld.%03lu",
         ip, (int)n->stratum, (long)n->delay_us, (long)(rtc_before - now), (long)now, (unsigned long)(clock_time_ms() % 1000));
}

/* ------------------------------------------------------------ the channel */
#define EVQ (64 * 1024)
struct ncl { int pid, hello; uint8_t *ev; uint32_t evn, dropped; struct waitq q; };
static struct ncl *cl;                  /* the one client */
static uint64_t nc_seen;                /* when it last asked for something: it does so five times a second */
static kspinlock lk;

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* one record to dv-netd; 0, or -ENOTCONN (no daemon) / -ENOBUFS (it is not reading) */
static int ev_push(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    int rc = 0;
    kspin_lock(&lk);
    struct ncl *c = cl;
    if (!c || !c->hello) rc = -ENOTCONN;
    else if (c->evn + 8 + alen + blen > EVQ) {
        if (!c->dropped++) klog(KLOG_WARN, "netd: dv-netd is not reading its events: dropping");
        rc = -ENOBUFS;
    } else {
        uint8_t *p = c->ev + c->evn;
        put32(p, op); put32(p + 4, alen + blen);
        if (alen) memcpy(p + 8, a, alen);
        if (blen) memcpy(p + 8 + alen, b, blen);
        c->evn += 8 + alen + blen;
    }
    kspin_unlock(&lk);
    if (!rc) waitq_wake_all(&c->q);
    return rc;
}

int netd_up(void) { return cl && cl->hello; }

/* ------------------------------------------------------- interfaces, DHCP */
static void if_rec(struct netp_if *n, int how, struct nc_if *r)
{
    memset(r, 0, sizeof *r);
    r->idx = (uint32_t)(n - netp_ifs);
    r->how = (uint32_t)how;
    r->flags = (n->i.link_up ? NCF_LINK : 0) | (n->admin_up ? NCF_ADMIN : 0) | (n->static_cfg ? NCF_STATIC : 0) |
               (n->i.configured ? NCF_CONF : 0) | (n->drv ? NCF_DRV : 0) | (netp_deaf(n) ? NCF_DEAF : 0) |
               (vpn_is_if(n) ? NCF_VPN : 0);
    memcpy(r->mac, n->i.mac, 6);
    memcpy(r->name, n->i.name, sizeof r->name);
    r->dhcp_state = n->i.dhcp_state;
    r->addr = n->i.addr; r->netmask = n->i.netmask; r->gateway = n->i.gateway;
    r->dns[0] = n->i.dns[0]; r->dns[1] = n->i.dns[1];
    r->lease_s = n->i.lease_s; r->lease_left_s = n->i.lease_left_s;
    r->server = n->dhcp_server;
}

/* net_if.c: something happened to interface n (NCI_*) */
void netd_if_event(struct netp_if *n, int how)
{
    struct nc_if r;
    if_rec(n, how, &r);
    ev_push(NCE_IF, &r, sizeof r, 0, 0);
}

/* net_sock.c: a DHCP message for us (UDP 67 -> 68) */
void netd_dhcp_in(struct netp_if *n, const uint8_t *p, int len)
{
    if (len <= 0 || len > NETCTL_MAXREC - 16) return;
    struct nc_dhcp_in h = { (uint32_t)(n - netp_ifs), (uint32_t)len };
    ev_push(NCE_DHCP_IN, &h, sizeof h, p, (uint32_t)len);
}

/* the lease's seconds left, kept by the kernel between dv-netd's pushes */
void netd_lease_tick(uint64_t now)
{
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (n->static_cfg || !n->i.configured || !n->dhcp_end) continue;
        n->i.lease_left_s = n->dhcp_end > now ? (uint32_t)((n->dhcp_end - now) / 1000) : 0;
    }
}

static void do_dhcp_out(const uint8_t *p, uint32_t len)
{
    struct nc_dhcp_out h;
    if (len < sizeof h) return;
    memcpy(&h, p, sizeof h);
    if (h.idx >= (uint32_t)netp_nifs || h.len != len - sizeof h || h.len > 1400) return;
    struct netp_if *n = &netp_ifs[h.idx];
    if (n->static_cfg || !n->admin_up) return;
    static uint8_t dhcp_f[NETP_FRAME];
    uint8_t *f = dhcp_f;
    memset(f, 0, NETP_UDPH);
    memcpy(f + NETP_UDPH, p + sizeof h, h.len);
    if (h.bcast) netp_udp_out(n, h.src ? h.src : NETP_SRC_NONE, 68, 0xFFFFFFFFu, 67, 0, f, (int)h.len);
    else {                                         /* a lease is renewed on its own interface only */
        uint32_t hop = ((h.dst ^ n->i.addr) & n->i.netmask) && n->i.gateway ? n->i.gateway : h.dst;
        netp_udp_out(n, n->i.addr, 68, h.dst, 67, hop, f, (int)h.len);
    }
}

static void do_lease(const uint8_t *p, uint32_t len)
{
    struct nc_lease l;
    if (len < sizeof l) return;
    memcpy(&l, p, sizeof l);
    if (l.idx >= (uint32_t)netp_nifs) return;
    struct netp_if *n = &netp_ifs[l.idx];
    if (n->static_cfg) return;                     /* a static address wins (net.static, ifconfig) */
    n->i.dhcp_state = (uint8_t)l.dhcp_state;
    if (!l.addr) {                                 /* unbound: the lease ran out, a NAK */
        n->i.configured = 0;
        n->i.addr = n->i.netmask = n->i.gateway = n->i.dns[0] = n->i.dns[1] = 0;
        n->i.lease_s = n->i.lease_left_s = 0;
        n->dhcp_end = 0;
        return;
    }
    n->i.addr = l.addr; n->i.netmask = l.netmask; n->i.gateway = l.gateway;
    n->i.dns[0] = l.dns[0]; n->i.dns[1] = l.dns[1];
    n->i.lease_s = l.lease_s; n->i.lease_left_s = l.lease_left_s;
    n->dhcp_server = l.server;
    n->dhcp_end = clock_ms() + (uint64_t)l.lease_left_s * 1000;
    n->i.configured = 1;
    if (l.flags & NCL_ANNOUNCE) netp_configured(n);
}

/* ---------------------------------------------------------------- upcalls */
struct upc { uint32_t id; int done; int32_t rc; void *out; uint32_t cap; };
static struct upc *upcs[16];
static uint32_t upc_seq;

static int upc_done(void *a) { struct upc *u = a; return u->done || !netd_up(); }

/* ask dv-netd (task context): rc of the answer (its data in out, at most cap
 * bytes), or -ENOTCONN when there is no dv-netd, -ETIMEDOUT, -EINTR */
int netd_upcall(uint32_t kind, uint32_t arg, const char *text, void *out, uint32_t cap, uint32_t timeout_ms)
{
    if (!netd_up()) return -ENOTCONN;
    struct upc u = { 0, 0, 0, out, cap };
    int slot = -1;
    kspin_lock(&lk);
    for (int i = 0; i < 16 && slot < 0; i++) if (!upcs[i]) { upcs[i] = &u; slot = i; }
    u.id = ++upc_seq;
    kspin_unlock(&lk);
    if (slot < 0) return -EBUSY;
    struct nc_req r = { u.id, kind, arg, timeout_ms };
    size_t tl = text ? strlen(text) : 0;
    int rc = tl > 1024 ? -EINVAL : ev_push(NCE_REQ, &r, sizeof r, text, (uint32_t)tl);
    if (!rc) {
        rc = task_wait_until(upc_done, &u, timeout_ms + 2000);
        if (!rc) rc = u.done ? u.rc : -ENOTCONN;
    }
    kspin_lock(&lk);
    upcs[slot] = 0;
    kspin_unlock(&lk);
    return rc;
}

/* fire and forget (the clock's settings to save) */
int netd_notify(uint32_t kind, const char *text)
{
    struct nc_req r = { 0, kind, 0, 0 };
    return ev_push(NCE_REQ, &r, sizeof r, text, (uint32_t)strlen(text));
}

static void do_answer(const uint8_t *p, uint32_t len)
{
    struct nc_ans a;
    if (len < sizeof a) return;
    memcpy(&a, p, sizeof a);
    if (a.len > len - sizeof a) return;
    kspin_lock(&lk);
    for (int i = 0; i < 16; i++) {
        struct upc *u = upcs[i];
        if (!u || u->id != a.id || u->done) continue;
        if (u->out && u->cap) memcpy(u->out, p + sizeof a, a.len < u->cap ? a.len : u->cap);
        u->rc = a.rc;
        u->done = 1;
    }
    kspin_unlock(&lk);
}

/* --------------------------------------------------------------- the node */
static void hello(struct ncl *c, uint32_t proto)
{
    c->hello = 1;
    klog(KLOG_INFO, "netd: dv-netd is up (pid %d, protocol %u)", c->pid, proto);
    for (int i = 0; i < netp_nifs; i++) netd_if_event(&netp_ifs[i], NCI_SYNC);
}

static void rec(struct ncl *c, uint32_t op, const uint8_t *p, uint32_t len)
{
    if (op == NCC_HELLO) { hello(c, len >= 4 ? get32(p) : 0); return; }
    if (!c->hello) return;
    switch (op) {
    case NCC_DHCP_OUT: do_dhcp_out(p, len); break;
    case NCC_LEASE: do_lease(p, len); break;
    case NCC_ANSWER: do_answer(p, len); break;
    case NCC_NTP:
        if (len >= sizeof(struct nc_ntp)) { struct nc_ntp n; memcpy(&n, p, sizeof n); n.server[63] = 0; ntp_done(&n); }
        break;
    case NCC_CLOCK:
        if (len >= NC_CLOCK_V1) {                     /* the offsets came later (v1: settings only) */
            struct nc_clock k;
            memset(&k, 0, sizeof k);
            memcpy(&k, p, len < sizeof k ? len : sizeof k);
            k.tz_name[47] = 0;
            clock_netd_set(&k, len);
        }
        break;
    case NCC_TZNAMES: break;                          /* Settings has its own list (ring 3) */
    case NCC_LOG:
        if (len > 4) {
            char t[512];
            uint32_t n = len - 4 < sizeof t - 1 ? len - 4 : (uint32_t)sizeof t - 1;
            memcpy(t, p + 4, n);
            t[n] = 0;
            while (n && (t[n - 1] == '\n' || t[n - 1] == '\r')) t[--n] = 0;
            int lv = (int)get32(p);
            klog(lv < KLOG_EMERG || lv > KLOG_DEBUG ? KLOG_INFO : lv, "%s", t);
        }
        break;
    default: break;
    }
}

static void *nc_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    int pid = proc_self();
    if (pid <= 0) { *err = -EPERM; return 0; }
    if (cl) { *err = -EBUSY; return 0; }
    struct ncl *c = kzalloc(sizeof *c);
    if (!c || !(c->ev = kmalloc(EVQ))) { kmfree(c); *err = -ENOMEM; return 0; }
    c->pid = pid;
    cl = c;
    return c;
}

static void nc_close(void *ctx)
{
    struct ncl *c = ctx;
    if (!c) return;
    kspin_lock(&lk);
    if (cl == c) cl = 0;
    kspin_unlock(&lk);
    if (c->hello) klog(KLOG_INFO, "netd: dv-netd closed %s (the addresses stay)", NETCTL_PATH);
    waitq_wake_all(&c->q);
    kmfree(c->ev);
    kmfree(c);
}

static ssize_t nc_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct ncl *c = ctx;
    const uint8_t *b = buf;
    size_t i = 0;
    while (i + 8 <= n) {
        uint32_t op = get32(b + i), len = get32(b + i + 4);
        if (len > NETCTL_MAXREC || i + 8 + len > n) return -EINVAL;
        rec(c, op, b + i + 8, len);
        i += 8 + len;
    }
    return i == n ? (ssize_t)n : -EINVAL;
}

static ssize_t nc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct ncl *c = ctx;
    if (!c->evn) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int r = proc_block(&c->q, 250);
        if (r == -EINTR) return -EINTR;
        if (!c->evn) return -EAGAIN;
    }
    kspin_lock(&lk);
    uint32_t k = 0;
    while (k < c->evn) {
        uint32_t l = 8 + get32(c->ev + k + 4);
        if (k + l > n) break;
        k += l;
    }
    if (k) {
        memcpy(buf, c->ev, k);
        memmove(c->ev, c->ev + k, c->evn - k);
        c->evn -= k;
        if (!c->evn) c->dropped = 0;
    }
    kspin_unlock(&lk);
    return k ? (ssize_t)k : -EINVAL;
}

static int nc_poll(void *ctx)
{
    struct ncl *c = ctx;
    nc_seen = clock_ms();
    return VFS_POLLOUT | (c->evn ? VFS_POLLIN : 0);
}

NL_OP_READ(nc_read, nc_read_nl) NL_OP_WRITE(nc_write, nc_write_nl) NL_OP_POLL(nc_poll, nc_poll_nl) NL_OP_CLOSE(nc_close, nc_close_nl)
NL_OP_OPENP(nc_open, nc_open_nl)                         /* smp-net: with the network's lock (net_lock.c) */
static const struct vfs_node_ops nc_ops = { .read = nc_read_nl, .write = nc_write_nl, .poll = nc_poll_nl, .close = nc_close_nl,
                                            .open_priv = nc_open_nl };

/* ------------------------------------------------------------ the supervisor */
struct dmn {
    const char *name, *exe, *prev, *needs;     /* needs: run only while this node exists */
    int pid, missing_said;
    uint64_t next, ends[3];
};
static struct dmn dmns[2] = {
    { "dv-netd", "/usr/bin/dv-netd", "/var/lib/dvpkg/previous/pkg-netd/files/usr/bin/dv-netd", 0, 0, 0, 0, { 0, 0, 0 } },
    { "dv-wifi", "/usr/bin/dv-wifi", "/var/lib/dvpkg/previous/pkg-netd/files/usr/bin/dv-wifi", "/dev/wifi", 0, 0, 0,
      { 0, 0, 0 } },
};

static int file_ok(const char *p)
{
    struct vfs_stat sb;
    return !vfs_stat(p, &sb) && S_ISREG(sb.mode) && sb.size > 0;
}

static void d_start(struct dmn *d, uint64_t now)
{
    const char *exe = d->exe;
    if (!sw_ready(net_self, exe)) return;                 /* spawnwarm.h: a task reads its file; the next pass starts it */
    if (d->ends[2] && now - d->ends[2] < 600000 && file_ok(d->prev)) {
        exe = d->prev;
        klog(KLOG_WARN, "netd: %s ended 3 times in 10 minutes: the previous version runs", d->name);
    }
    if (!file_ok(exe)) {
        if (!d->missing_said++) klog(KLOG_WARN, "netd: %s is missing (package pkg-netd): no %s", exe,
                                     d == &dmns[0] ? "DHCP, DNS or NTP" : "Wi-Fi sign-in");
        d->next = now + 10000;
        return;
    }
    char *argv[] = { (char *)d->name, "--daemon", 0 };
    char *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn_io(exe, argv, envp, &o, io);
    if (pid < 0) {
        klog(KLOG_WARN, "netd: %s did not start: %s", d->name, kstrerror(pid));
        d->next = now + 10000;
        return;
    }
    d->pid = pid;
    d->missing_said = 0;
    if (d == &dmns[0]) nc_seen = now;
    klog(KLOG_INFO, "netd: %s starts (pid %d)", d->name, pid);
}

static int d_poll(void *arg)
{
    (void)arg;
    static uint64_t d_last;
    uint64_t now = clock_ms();
    if (now - d_last < 500) return 0;
    d_last = now;
    if (kcmdline_has("netd") && kcmdline_int("netd", 1) == 0) return 0;
    for (int i = 0; i < 2; i++) {
        struct dmn *d = &dmns[i];
        const struct vfs_node_ops *o;
        void *x;
        int wanted = !d->needs || !vfs_synth_lookup(d->needs, &o, &x);
        if (d->pid > 0) {
            int st = 0, r = proc_exit_status(d->pid, &st);
            if (r == 0) {
                if (i || now - nc_seen < 120000) continue;
                nc_seen = now;
                klog(KLOG_ERR, "netd: %s (pid %d) has not asked for anything for 2 minutes: ended, a new one starts (the addresses stay)", d->name, d->pid);
                proc_kill(d->pid, 9);
                continue;
            }
            if (r == 1) proc_reap(d->pid);
            klog(KLOG_WARN, "netd: %s (pid %d) ended (status %d)", d->name, d->pid, st);
            d->pid = 0;
            if (st) { d->ends[2] = d->ends[1]; d->ends[1] = d->ends[0]; d->ends[0] = now; }
            d->next = now + 2000;
            continue;
        }
        if (wanted && now >= d->next) d_start(d, now);
    }
    return 0;
}

static void netd_start(struct module *self, int how)
{
    if (how == 2) lk.locked = 0;                 /* the crashed call held it */
    nc_seen = clock_ms();
    if (!how) vfs_synth_remove(NETCTL_PATH);     /* fresh data: a file open from another version is not for it */
    vfs_synth_node_mod(NETCTL_PATH, S_IFCHR | 0600, (10u << 8) | 220, &nc_ops, 0, self);   /* a crash in a call is net.ko's */
    mod_poller_add(self, d_poll, 0);
}

/* ---------------------------------------------------- the kernel's resolver
 * net.h's DNS calls for kernel code: dotted quads and "localhost" here, every
 * name through dv-netd (its cache, its servers). */
int net_parse_ip(const char *s, uint32_t *ip)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (!k_isdigit(*s)) return -EINVAL;
        uint32_t x = 0;
        for (int d = 0; k_isdigit(*s); d++, s++) { x = x * 10 + (uint32_t)(*s - '0'); if (d > 2 || x > 255) return -EINVAL; }
        v = v << 8 | x;
        if (i < 3 && *s++ != '.') return -EINVAL;
    }
    if (*s) return -EINVAL;
    *ip = v;
    return 0;
}

int net_resolve(const char *host, uint32_t *addrs, int max, uint32_t timeout_ms)
{
    if (max < 1) return -EINVAL;
    if (!net_parse_ip(host, addrs)) return 1;
    if (!strcasecmp(host, "localhost")) { addrs[0] = 0x7F000001u; return 1; }
    uint32_t a[4];
    int rc = netd_upcall(NCR_RESOLVE, 0, host, a, sizeof a, timeout_ms);
    if (rc == -ENOTCONN) return -ENETUNREACH;
    if (rc <= 0) return rc ? rc : -ENOENT;
    if (rc > 4) rc = 4;
    if (rc > max) rc = max;
    memcpy(addrs, a, (size_t)rc * 4);
    return rc;
}

int net_dns_query(const char *name, int type, struct net_dns_rr *out, int max, uint32_t timeout_ms)
{
    if (max < 1) return -EINVAL;
    int rc = netd_upcall(NCR_QUERY, (uint32_t)type, name, out, (uint32_t)max * (uint32_t)sizeof *out, timeout_ms);
    if (rc == -ENOTCONN) return -ENETUNREACH;
    return rc > max ? max : rc;
}

/* clock.h's SNTP for kernel code (ntpdate, the clock self-test) */
int clock_ntp_sync(const char *server, uint32_t timeout_ms, int64_t *offset_ms)
{
    int64_t off = 0;
    int rc = netd_upcall(NCR_NTP, 0, server ? server : "", &off, sizeof off, timeout_ms);
    if (rc == -ENOTCONN) return -EAGAIN;
    if (!rc && offset_ms) *offset_ms = off;
    return rc;
}

/* clock.c: a setting changed here (Settings, date): dv-netd saves it in clock.conf */
void netd_clock_note(const char *what)
{
    if (netd_notify(NCR_CLOCK, what) == -ENOTCONN)
        klog(KLOG_WARN, "clock: %s not saved: no dv-netd", what);
}

/* the tray's Wi-Fi signal
 * (devshell.c): 0 with no Wi-Fi link, else dBm from the driver's /proc/wifi,
 * read at most every 3 s */
int netpanel_wifi_signal(void)
{
    static uint64_t sig_last;
    static int sig;
    uint64_t now = clock_ms();
    if (now - sig_last < 3000) return sig;
    sig_last = now;
    sig = 0;
    struct net_ifinfo ni;
    int up = 0;
    for (int i = 0; i < NET_IF_MAX && !net_if_info(i, &ni); i++) if (!strcmp(ni.name, "wlan0") && ni.link_up) up = 1;
    if (!up || !mod_find("ath10k")) return 0;
    char *t = 0;
    size_t n = 0;
    if (!vfs_read_all("/proc/wifi", (void **)&t, &n, 16384) && t) {
        for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
            if (!strncmp(l, "signal ", 7)) { sig = (int)kstrtol(l + 7, 0, 10); break; }
        kmfree(t);
    }
    if (!sig) sig = -70;
    return sig;
}
