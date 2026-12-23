/* dv_netd.c -- dv-netd, DeviOS's network daemon (ring 3).
 *
 *   DHCP     net_dhcp.c (moved from the kernel unchanged) on a mirror of the
 *            kernel's interfaces; messages and leases through /dev/netctl.
 *   DNS      net_dns.c (moved from the kernel): the resolver and its cache.
 *            The kernel's own net_resolve/net_dns_query ask here (upcalls);
 *            Linux programs read /etc/resolv.conf (the kernel writes it from
 *            the servers this daemon's leases carry) and ask those servers.
 *   NTP      runs dv-ntp (package net-time), if it is installed, after the
 *            first address, then hourly
 *            (every minute after a failure, up to 5); the kernel applies the
 *            offset and writes the RTC.
 *   clock    /etc/devios/clock.conf (tz, tzset, hour12, rtc, ntp), the zone
 *            table (kernel/clock.c's ring-3 half), the default zone; the
 *            kernel gets the zone as offsets .
 *            /etc/devios/wifi.conf says autoconnect=1 and holds a network,
 *            10 s after the start it loads the ath10k module (/proc/devctl
 *            modload) and turns Wi-Fi on (/proc/wifi); dv-wifi, which the
 *            kernel starts once /dev/wifi exists, joins the saved network.
 * The protocol is kernel/netctl.h.  The kernel starts this program at boot
 * (kernel/netd.c) and again if it ends.  `dv-netd --selftest` checks the
 * zone table (the vectors the kernel's clock self-test had).
 *
 * Threads: the main one reads /dev/netctl and runs DHCP (it never blocks
 * long); NWORK workers answer the kernel's DNS and NTP questions. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "net.h"
#include "tls.h"
#include "dvsys.h"
#include "netctl.h"
#include "crypto.h"          /* crypto_wipe */
#include "netsys.h"
#include "net_priv.h"

struct netp_if netp_ifs[NET_IF_MAX];
int netp_nifs;
static int nc = -1;                       /* /dev/netctl */
static struct nc_lease pushed[NET_IF_MAX];

static struct dv_mutex cache_mx;
void netd_lock(void) { dv_mutex_lock(&cache_mx); }
void netd_unlock(void) { dv_mutex_unlock(&cache_mx); }

/* ------------------------------------------------------- the kernel's side */
int netp_udp_out(struct netp_if *n, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                 uint32_t hop, uint8_t *buf, int len)
{
    (void)sport; (void)dport; (void)hop;
    struct nc_dhcp_out h = { 0, n != 0, src == NETP_SRC_NONE ? 0 : src, dst, (uint32_t)len };
    if (n) h.idx = (uint32_t)(n - netp_ifs);
    else
        for (int i = 0; i < netp_nifs; i++) if (netp_ifs[i].i.configured && netp_ifs[i].i.addr == src) h.idx = (uint32_t)i;
    return netsys_send(nc, NCC_DHCP_OUT, &h, sizeof h, buf + NETP_UDPH, (uint32_t)len);
}

static uint64_t ntp_next;                 /* 0: not yet (no address so far) */
void netp_configured(struct netp_if *n)
{
    n->announce = 1;
    if (!ntp_next) ntp_next = 1;          /* the first address: sync the clock now */
}

/* what the DHCP code changed in n goes to the kernel */
static void push(struct netp_if *n)
{
    int k = (int)(n - netp_ifs);
    struct nc_lease l;
    memset(&l, 0, sizeof l);
    l.idx = (uint32_t)k;
    l.flags = n->announce ? NCL_ANNOUNCE : 0;
    if (n->i.configured) {
        l.addr = n->i.addr; l.netmask = n->i.netmask; l.gateway = n->i.gateway;
        l.dns[0] = n->i.dns[0]; l.dns[1] = n->i.dns[1];
        l.lease_s = n->i.lease_s;
        l.server = n->dhcp_server;
    }
    l.dhcp_state = n->i.dhcp_state;
    uint64_t now = clock_ms();
    l.lease_left_s = n->i.configured && n->dhcp_end > now ? (uint32_t)((n->dhcp_end - now) / 1000) : 0;
    struct nc_lease a = l, b = pushed[k];
    a.lease_left_s = b.lease_left_s = 0;
    a.flags = b.flags = 0;
    if (!memcmp(&a, &b, sizeof a) && !n->announce) return;
    if (!n->i.configured && !n->static_cfg && !pushed[k].addr && !l.dhcp_state && !pushed[k].dhcp_state) return;
    n->announce = 0;
    pushed[k] = l;
    if (!n->static_cfg) netsys_send(nc, NCC_LEASE, &l, sizeof l, 0, 0);
}

static void on_if(const struct nc_if *r)
{
    if (r->idx >= NET_IF_MAX) return;
    struct netp_if *n = &netp_ifs[r->idx];
    if ((int)r->idx >= netp_nifs) netp_nifs = (int)r->idx + 1;
    memcpy(n->i.mac, r->mac, 6);
    memcpy(n->i.name, r->name, sizeof n->i.name);
    n->i.name[sizeof n->i.name - 1] = 0;
    n->i.link_up = (r->flags & NCF_LINK) != 0;
    n->admin_up = (r->flags & NCF_ADMIN) != 0;
    n->static_cfg = (r->flags & NCF_STATIC) != 0;
    n->has_drv = (r->flags & NCF_DRV) != 0;
    n->deaf = (r->flags & NCF_DEAF) != 0;
    if (r->how == NCI_SYNC || n->static_cfg) {       /* the kernel's word on the address */
        n->i.configured = (r->flags & NCF_CONF) != 0;
        n->i.addr = r->addr; n->i.netmask = r->netmask; n->i.gateway = r->gateway;
        n->i.dns[0] = r->dns[0]; n->i.dns[1] = r->dns[1];
        n->i.lease_s = r->lease_s; n->i.lease_left_s = r->lease_left_s;
        n->i.dhcp_state = r->dhcp_state;
        n->dhcp_server = r->server;
    }
    if (r->how == NCI_SYNC) {
        memset(&pushed[r->idx], 0, sizeof pushed[0]);
        if (n->static_cfg) return;
        if (n->i.configured && n->dhcp_server) {
            char a[16];
            net_format_ip(n->i.addr, a, sizeof a);
            klog(KLOG_INFO, "dhcp: %s keeps %s (%u s left): dv-netd takes the lease over", n->i.name, a,
                 n->i.lease_left_s);
            netp_dhcp_adopt(n);
            pushed[r->idx].addr = 1;                 /* push once: the kernel learns the state */
            if (!ntp_next) ntp_next = 1;
        } else if (n->i.link_up && n->has_drv) netp_dhcp_start(n);
        return;
    }
    if (r->how == NCI_START) netp_dhcp_start(n);
    else if (r->how == NCI_BACK) netp_dhcp_link_back(n);
    else if (r->how == NCI_RESTART) net_if_dhcp((int)r->idx);
}

/* ------------------------------------------------------- the clock's settings */
#define CONF "/etc/devios/clock.conf"
#define TZ_DEFAULT "America/New_York"
static char tzname[48] = "UTC", ntp_server[64] = "pool.ntp.org";
static int tzset, hour12 = 1, rtc_local;
static int64_t tz_resend;                      /* UTC seconds: the zone's next change (send again then) */

/* the settings and the zone as offsets (the kernel evaluates no
 * rules; it gets the offset now and the next change, and again at that change) */
static void clock_send(void)
{
    struct nc_clock c;
    struct clock_tzrule r;
    memset(&c, 0, sizeof c);
    if (clock_tz_rule(tzname, &r)) { strlcpy(tzname, "UTC", sizeof tzname); clock_tz_rule(tzname, &r); }
    strlcpy(c.tz_name, tzname, sizeof c.tz_name);
    memcpy(c.rule, &r, sizeof r);
    c.hour12 = (uint32_t)hour12;
    c.rtc_local = (uint32_t)rtc_local;
    c.tzset = (uint32_t)tzset;
    int dst = 0;
    int64_t now = clock_time(), next = clock_tz_next(&r, now, &dst);
    c.dst_now = (uint32_t)dst;
    c.off_now = r.off[dst];
    memcpy(c.abbr_now, r.abbr[dst], 8);
    c.dst_next = next ? (uint32_t)!dst : (uint32_t)dst;
    c.off_next = r.off[c.dst_next];
    memcpy(c.abbr_next, r.abbr[c.dst_next], 8);
    c.next_change = next;
    tz_resend = next;
    netsys_send(nc, NCC_CLOCK, &c, sizeof c, 0, 0);
}

static void conf_save(void)
{
    char b[200];
    int n = ksnprintf(b, sizeof b, "tz=%s\ntzset=%d\nhour12=%d\nrtc=%s\nntp=%s\n", tzname, tzset, hour12,
                      rtc_local ? "local" : "utc", ntp_server);
    vfs_mkdir_p("/etc/devios", 0755);
    int r = vfs_write_all(CONF, b, (size_t)n);
    if (r) klog(KLOG_WARN, "clock: could not save %s: %s", CONF, kstrerror(r));
}

static void conf_load(void)
{
    void *d;
    size_t len;
    struct clock_tzrule r;
    if (vfs_read_all(CONF, &d, &len, 4096) == 0) {
        for (char *s = d; *s;) {
            char *e = s;
            while (*e && *e != '\n') e++;
            char c = *e;
            *e = 0;
            if (!strncmp(s, "tz=", 3)) { if (!clock_tz_rule(s + 3, &r)) strlcpy(tzname, s + 3, sizeof tzname); }
            else if (!strncmp(s, "rtc=", 4)) rtc_local = !strcmp(s + 4, "local");
            else if (!strncmp(s, "ntp=", 4) && s[4]) strlcpy(ntp_server, s + 4, sizeof ntp_server);
            else if (!strncmp(s, "tzset=", 6)) tzset = s[6] == '1';
            else if (!strncmp(s, "hour12=", 7)) hour12 = s[7] != '0';
            if (!c) break;
            s = e + 1;
        }
        kmfree(d);
        klog(KLOG_INFO, "clock: settings tz=%s tzset=%d hour12=%d rtc=%s ntp=%s", tzname, tzset, hour12,
             rtc_local ? "local" : "utc", ntp_server);
    }
    /* a zone nobody picked -- no clock.conf, or the old default tz=UTC without tzset=1 -- is Eastern */
    if (!tzset && !strcmp(tzname, "UTC")) {
        strlcpy(tzname, TZ_DEFAULT, sizeof tzname);
        clock_tz_rule(tzname, &r);
        klog(KLOG_NOTICE, "clock: zone %s (%s), the default (no zone was picked); Settings > Date & Time picks another",
             tzname, r.abbr[0]);
        conf_save();
    }
    const char *v[128];
    int nz = clock_timezone_list(v, 128);
    char *blob = kmalloc(4096);
    uint32_t o = 0;
    for (int i = 0; blob && i < nz; i++) {
        size_t l = strlen(v[i]) + 1;
        if (o + l > 4096) break;
        memcpy(blob + o, v[i], l);
        o += (uint32_t)l;
    }
    if (blob) netsys_send(nc, NCC_TZNAMES, blob, o, 0, 0);
    kmfree(blob);
    clock_send();
}

/* the kernel's NCR_CLOCK: a setting changed there (Settings): apply and save */
static void on_clock(const char *t)
{
    struct clock_tzrule r;
    if (!strncmp(t, "tz ", 3)) {
        if (clock_tz_rule(t + 3, &r)) { klog(KLOG_WARN, "clock: zone %s unknown", t + 3); return; }
        strlcpy(tzname, t + 3, sizeof tzname);
        tzset = 1;
        clock_send();
    } else if (!strncmp(t, "hour12 ", 7)) hour12 = t[7] != '0';
    else if (!strncmp(t, "rtc ", 4)) rtc_local = !strcmp(t + 4, "local");
    else return;
    conf_save();
}

/* --------------------------------------------------------------- Internet Time
 * A package of its own (user/net/dv_ntp.c): this daemon only runs it, once the
 * network is up and then hourly, and hands its answer to the kernel.  Without
 * the package no time server is ever asked. */
#define NTP_PROG "/usr/bin/dv-ntp"
static int ntp_installed(void)
{
    int fd = dv_open(NTP_PROG, DV_O_CLOEXEC, 0);
    if (fd >= 0) dv_close(fd);
    return fd >= 0;
}

static int ntp_sync(const char *server, uint32_t timeout_ms, int64_t *offset_ms)
{
    char ms[12], b[160], *e;
    int fds[2], n = 0, st = 0;
    if (!ntp_installed()) return -ENOENT;
    if (!server || !*server) server = ntp_server;
    ksnprintf(ms, sizeof ms, "%u", timeout_ms);
    char *av[] = { (char *)"dv-ntp", (char *)"-q", (char *)server, ms, 0 };
    int rc = dv_pipe2(fds, DV_O_CLOEXEC);
    if (rc < 0) return rc;
    long pid = dv_syscall(57 /* fork */, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        dv_syscall(33 /* dup2 */, fds[1], 1, 0, 0, 0, 0);
        dv_syscall(59 /* execve */, (long)NTP_PROG, (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(fds[1]);
    if (pid < 0) { dv_close(fds[0]); return (int)pid; }
    for (uint64_t end = clock_ms() + timeout_ms + 6000; n < (int)sizeof b - 1;) {
        struct dv_pollfd p = { fds[0], DV_POLLIN, 0 };
        if (clock_ms() >= end) { dv_kill((int)pid, 9); break; }
        if (dv_poll(&p, 1, 500) <= 0) continue;
        long k = dv_read(fds[0], b + n, sizeof b - 1 - (size_t)n);
        if (k == -EINTR) continue;
        if (k <= 0) break;
        n += (int)k;
    }
    b[n] = 0;
    dv_close(fds[0]);
    while (dv_syscall(61 /* wait4 */, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    if (st || !n) return st & 0x7f || !st || st >> 8 == 127 ? -EIO : -(st >> 8 & 255);
    struct nc_ntp m;
    memset(&m, 0, sizeof m);
    m.offset_us = kstrtol(b, &e, 10);
    m.delay_us = kstrtol(e, &e, 10);
    m.server_ip = (uint32_t)kstrtoul(e, &e, 10);
    m.stratum = (uint32_t)kstrtoul(e, &e, 10);
    strlcpy(m.server, server, sizeof m.server);
    netsys_send(nc, NCC_NTP, &m, sizeof m, 0, 0);   /* the kernel applies it, writes the RTC, logs it */
    tz_resend = 1;                                   /* the main loop sends the zone's offsets again for the new time */
    if (offset_ms) *offset_ms = m.offset_us / 1000;
    return 0;
}

/* ------------------------------------------------------------ the workers */
#define NWORK 4
#define NJOB  32
struct job { struct nc_req r; char text[1025]; };
static struct job jobs[NJOB];
static int jh, jt, ntp_busy, ntp_fails;
static volatile int jgen;
static struct dv_mutex jmx;

static void answer(uint32_t id, int32_t rc, const void *d, uint32_t len)
{
    struct nc_ans a = { id, rc, rc >= 0 ? len : 0 };
    netsys_send(nc, NCC_ANSWER, &a, sizeof a, d, a.len);
}

static void run_job(struct job *j)
{
    if (j->r.kind == NCR_RESOLVE) {
        uint32_t a[4];
        int rc = net_resolve(j->text, a, 4, j->r.timeout_ms);
        answer(j->r.id, rc, a, rc > 0 ? (uint32_t)rc * 4 : 0);
    } else if (j->r.kind == NCR_QUERY) {
        struct net_dns_rr *rr = kmalloc(12 * sizeof *rr);
        int rc = rr ? net_dns_query(j->text, (int)j->r.arg, rr, 12, j->r.timeout_ms) : -ENOMEM;
        answer(j->r.id, rc, rr, rc > 0 ? (uint32_t)rc * (uint32_t)sizeof *rr : 0);
        kmfree(rr);
    } else if (j->r.kind == NCR_NTP) {
        int64_t off = 0;
        int rc = ntp_sync(j->text, j->r.timeout_ms ? j->r.timeout_ms : 8000, &off);
        if (j->r.id) answer(j->r.id, rc, &off, sizeof off);
        else {                                           /* the periodic sync */
            if (rc) klog(KLOG_WARN, "ntp: sync with %s failed: %s", ntp_server, kstrerror(rc));
            ntp_fails = rc ? ntp_fails + 1 : 0;
            ntp_next = clock_ms() + (rc && ntp_fails < 5 ? 60000 : 3600000);
            ntp_busy = 0;
        }
    }
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        dv_mutex_lock(&jmx);
        int g = jgen;
        if (jh == jt) {
            dv_mutex_unlock(&jmx);
            dv_futex_wait(&jgen, g, 1000);
            continue;
        }
        struct job j = jobs[jh];
        jh = (jh + 1) % NJOB;
        dv_mutex_unlock(&jmx);
        run_job(&j);
        crypto_wipe(&j, sizeof j);
    }
}

static int job_add(const struct nc_req *r, const char *t, uint32_t tl)
{
    dv_mutex_lock(&jmx);
    int nt = (jt + 1) % NJOB;
    if (nt == jh) { dv_mutex_unlock(&jmx); return -EBUSY; }
    jobs[jt].r = *r;
    if (tl > 1024) tl = 1024;
    memcpy(jobs[jt].text, t, tl);
    jobs[jt].text[tl] = 0;
    jt = nt;
    jgen++;
    dv_mutex_unlock(&jmx);
    dv_futex_wake(&jgen, 1);
    return 0;
}

/* ------------------------------------------------------- Wi-Fi at start-up */
#define WIFI_MARK "/tmp/.dv-netd-startup-wifi"     /* once a boot, not again after a restart of this daemon */
static int wifi_cmd(const char *path, const char *cmd)
{
    int fd = dv_open(path, DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long w = dv_write(fd, cmd, strlen(cmd));
    dv_close(fd);
    return w < 0 ? (int)w : 0;
}
static void wifi_startup(void *arg)
{
    (void)arg;
    dv_sleep_ms(10000);                          /* the desktop settles first */
    char *b = 0;
    size_t n = 0;
    if (vfs_read_all("/etc/devios/wifi.conf", (void **)&b, &n, 16384) || !b) return;
    int on = strstr(b, "\nautoconnect=1") || !strncmp(b, "autoconnect=1", 13);
    int nets = strstr(b, "\nnetwork ") != 0;
    kmfree(b);
    if (!on || !nets) return;
    int mf = dv_open(WIFI_MARK, DV_O_WRONLY | DV_O_CREAT | 0200 /* O_EXCL */ | DV_O_CLOEXEC, 0644);
    if (mf < 0) return;                          /* done already this boot */
    dv_close(mf);
    klog(KLOG_INFO, "netpanel: start-up Wi-Fi (saved networks)");
    int rc = wifi_cmd("/proc/devctl", "modload ath10k\n");
    if (rc) { klog(KLOG_WARN, "netpanel: could not load the Wi-Fi driver: %s", kstrerror(rc)); return; }
    rc = wifi_cmd("/proc/wifi", "on");
    klog(rc ? KLOG_WARN : KLOG_INFO, "netpanel: wifi on: %s (%d)", rc ? kstrerror(rc) : "asked", rc);
}

/* -------------------------------------------------------------- the loop */
static void on_rec(uint32_t op, const uint8_t *p, uint32_t len)
{
    if (op == NCE_IF && len >= sizeof(struct nc_if)) {
        struct nc_if r;
        memcpy(&r, p, sizeof r);
        on_if(&r);
    } else if (op == NCE_DHCP_IN && len >= sizeof(struct nc_dhcp_in)) {
        struct nc_dhcp_in h;
        memcpy(&h, p, sizeof h);
        if (h.idx < (uint32_t)netp_nifs && h.len <= len - sizeof h) netp_dhcp_input(&netp_ifs[h.idx], p + sizeof h, (int)h.len);
    } else if (op == NCE_REQ && len >= sizeof(struct nc_req)) {
        struct nc_req r;
        memcpy(&r, p, sizeof r);
        const char *t = (const char *)p + sizeof r;
        uint32_t tl = len - (uint32_t)sizeof r;
        if (r.kind == NCR_CLOCK) {
            char b[128];
            if (tl >= sizeof b) tl = sizeof b - 1;
            memcpy(b, t, tl);
            b[tl] = 0;
            on_clock(b);
        } else if (job_add(&r, t, tl) && r.id) answer(r.id, -EBUSY, 0, 0);
    }
}

static int selftest(void)
{
    static const struct { const char *tz; int64_t t; const char *s; } z[] = {
        { "America/New_York", 1733832000, "2024-12-10 07:00 EST -0500" },
        { "America/New_York", 1720612800, "2024-07-10 08:00 EDT -0400" },
        { "Europe/London", 1720612800, "2024-07-10 13:00 BST +0100" },
        { "Australia/Sydney", 1733832000, "2024-12-10 23:00 AEDT +1100" },
        { "Asia/Kolkata", 1733832000, "2024-12-10 17:30 IST +0530" },
    };
    struct clock_tm tm;
    char b[48];
    int bad = 0;
    clock_localtime(0, &tm);                           /* the ring-3 half reads clock.conf once: done now */
    for (unsigned i = 0; i < KARRAY_SIZE(z); i++) {
        if (clock_set_timezone(z[i].tz)) { klog(KLOG_INFO, "clock: zone %s unknown", z[i].tz); bad++; continue; }
        clock_localtime(z[i].t, &tm);
        clock_strftime(b, sizeof b, "%Y-%m-%d %H:%M %Z %z", &tm);
        if (strcmp(b, z[i].s)) { klog(KLOG_INFO, "clock: %s gave %s, want %s", z[i].tz, b, z[i].s); bad++; }
    }
    klog(KLOG_INFO, "dv-netd: selftest: %d zone vectors, %d wrong", (int)KARRAY_SIZE(z), bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--selftest")) return selftest();
    for (int tries = 0; nc < 0; tries++) {
        nc = dv_open(NETCTL_PATH, 2 /* O_RDWR */ | DV_O_CLOEXEC, 0);
        if (nc >= 0) break;
        if (nc != -EBUSY || tries >= 20) { klog(KLOG_ERR, "dv-netd: %s: %s", NETCTL_PATH, kstrerror(nc)); return 1; }
        dv_sleep_ms(500);                              /* the one before us is still closing */
    }
    netsys_log_to(nc, NCC_LOG);
    uint32_t proto = NETCTL_PROTO;
    netsys_send(nc, NCC_HELLO, &proto, 4, 0, 0);
    conf_load();
    for (int i = 0; i < NWORK; i++) dv_thread_spawn(worker, 0, 128 * 1024);
    dv_thread_spawn(wifi_startup, 0, 64 * 1024);
    uint8_t *buf = kmalloc(65536 + 16);
    if (!buf) return 1;
    for (;;) {
        struct dv_pollfd pf = { nc, DV_POLLIN, 0 };
        dv_poll(&pf, 1, 200);
        long n = (pf.revents & DV_POLLIN) ? dv_read(nc, buf, 65536) : 0;
        if (n < 0 && n != -EAGAIN && n != -EINTR) { klog(KLOG_ERR, "dv-netd: reading %s: %s", NETCTL_PATH, kstrerror((int)n)); return 1; }
        for (long o = 0; n > 0 && o + 8 <= n;) {
            uint32_t op, len;
            memcpy(&op, buf + o, 4);
            memcpy(&len, buf + o + 4, 4);
            if (o + 8 + len > (uint64_t)n) break;
            on_rec(op, buf + o + 8, len);
            o += 8 + len;
        }
        uint64_t now = clock_ms();
        if (tz_resend && clock_time() >= tz_resend) clock_send();   /* summer time began or ended */
        for (int i = 0; i < netp_nifs; i++) {
            netp_dhcp_tick(&netp_ifs[i], now);
            push(&netp_ifs[i]);
        }
        if (ntp_next && !ntp_busy && now >= ntp_next && !ntp_installed()) ntp_next = now + 5000;   /* installed later: noticed then */
        else if (ntp_next && !ntp_busy && now >= ntp_next) {
            struct nc_req r = { 0, NCR_NTP, 0, 8000 };
            ntp_busy = 1;
            ntp_next = (uint64_t)-1;
            if (job_add(&r, "", 0)) { ntp_busy = 0; ntp_next = now + 60000; }
        }
    }
}
