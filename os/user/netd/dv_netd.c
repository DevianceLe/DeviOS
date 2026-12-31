/* dv_netd.c -- dv-netd, DeviOS's network daemon (ring 3).
 *
 *   DHCP     net_dhcp.c (moved from the kernel unchanged) on a mirror of the
 *            kernel's interfaces; messages and leases through /dev/netctl.
 *   DNS      net_dns.c (moved from the kernel): the resolver and its cache.
 *            The kernel's own net_resolve/net_dns_query ask here (upcalls);
 *            Linux programs read /etc/resolv.conf (the kernel writes it from
 *            the servers this daemon's leases carry) and ask those servers.
 *   NTP      SNTP (moved from clock.c) after the first address, then hourly
 *            (every minute after a failure, up to 5); the kernel applies the
 *            offset and writes the RTC.
 *   address /etc/devios/network.conf (Settings > Network): "eth0.addr=192.168.1.20/24",
 *            "eth0.gw=", "eth0.dns=A[,B]" (dns also without addr: the own name server beside DHCP).
 *            /tmp/network.trial, the same lines, counts instead for 15 s after it appears, then it is
 *            removed here: a change that cuts the owner off goes back by itself, Settings running or not
 *   clock    /etc/devios/clock.conf (tz, tzset, hour12, rtc, ntp, ntpsync), the zone
 *            table (kernel/clock.c's ring-3 half), the default zone; the
 *            kernel gets the zone as offsets.
 *   Wi-Fi    at start-up (from the kernel's netpanel.c): when
 *            /etc/devios/wifi.conf says autoconnect=1 and holds a network,
 *            10 s after the start it loads the ath10k module (/proc/devctl
 *            modload) and turns Wi-Fi on (/proc/wifi); dv-wifi, which the
 *            kernel starts once /dev/wifi exists, joins the saved network.
 * The protocol is kernel/netctl.h.  The kernel starts this program at boot
 * (kernel/addons/net/netd.c) and again if it ends.  `dv-netd --selftest` checks the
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

/* ------------------------------------------------- fixed addresses */
#define NETCONF "/etc/devios/network.conf"
#define TRIAL   "/tmp/network.trial"
struct fixed { uint32_t addr, mask, gw, dns[2]; };
static struct fixed fx[NET_IF_MAX];
static uint32_t lease_dns[NET_IF_MAX][2];              /* what DHCP said, while an own name server is used */
static uint8_t own_dns[NET_IF_MAX], is_fixed[NET_IF_MAX];

static int fx_value(const char *t, const char *ifn, const char *key, char *out, size_t cap)
{
    char k[32];
    size_t n = (size_t)ksnprintf(k, sizeof k, "%s.%s=", ifn, key), i = 0;
    out[0] = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, k, n)) continue;
        for (i = 0; l[n + i] && l[n + i] != '\n' && l[n + i] != '\r' && i < cap - 1; i++) out[i] = l[n + i];
        out[i] = 0;
    }
    return out[0] != 0;
}
static void fx_apply(int k)
{
    struct netp_if *n = &netp_ifs[k];
    const struct fixed *f = &fx[k];
    if (n->static_cfg) return;                       /* net.static= and ifconfig stay above this */
    if (f->addr) {
        if (is_fixed[k] && n->i.addr == f->addr && n->i.netmask == f->mask && n->i.gateway == f->gw && n->i.configured) return;
        netp_dhcp_stop(n);
        n->i.addr = f->addr; n->i.netmask = f->mask; n->i.gateway = f->gw;
        if (!f->dns[0]) { n->i.dns[0] = f->gw; n->i.dns[1] = 0; }
        n->i.configured = 1;
        is_fixed[k] = 1;
        netp_configured(n);
        klog(KLOG_INFO, "net: %s has the address from the settings", n->i.name);
    } else if (is_fixed[k]) {
        is_fixed[k] = 0;
        n->i.configured = 0;
        n->i.addr = n->i.netmask = n->i.gateway = n->i.dns[0] = n->i.dns[1] = 0;
        klog(KLOG_INFO, "net: %s asks for an address again (DHCP)", n->i.name);
        if (n->i.link_up && n->has_drv) netp_dhcp_start(n);
    }
}
static void fx_dns(int k)                            /* before every push: the own name server over the lease's */
{
    struct netp_if *n = &netp_ifs[k];
    const uint32_t *d = fx[k].dns;
    if (d[0] && n->i.configured && !n->static_cfg) {
        if (n->i.dns[0] == d[0] && n->i.dns[1] == d[1]) return;
        lease_dns[k][0] = n->i.dns[0]; lease_dns[k][1] = n->i.dns[1];
        n->i.dns[0] = d[0]; n->i.dns[1] = d[1];
        own_dns[k] = 1;
        netp_dns_flush();
    } else if (!d[0] && own_dns[k]) {
        own_dns[k] = 0;
        if (n->i.configured && !is_fixed[k]) { n->i.dns[0] = lease_dns[k][0]; n->i.dns[1] = lease_dns[k][1]; }
        else if (is_fixed[k]) { n->i.dns[0] = fx[k].gw; n->i.dns[1] = 0; }
        netp_dns_flush();
    }
}
static void fx_load(const char *path)
{
    void *d = 0;
    size_t len = 0;
    char v[64];
    if (vfs_read_all(path, &d, &len, 8192)) d = 0;
    for (int k = 0; k < netp_nifs; k++) {
        struct fixed f;
        memset(&f, 0, sizeof f);
        const char *nm = netp_ifs[k].i.name;
        if (d && fx_value(d, nm, "addr", v, sizeof v)) {
            char *s = strchr(v, '/');
            int bits = s ? (int)kstrtol(s + 1, 0, 10) : 24;
            if (s) *s = 0;
            if (bits < 1 || bits > 30 || net_parse_ip(v, &f.addr)) f.addr = 0;
            f.mask = 0xFFFFFFFFu << (32 - (bits < 1 || bits > 30 ? 24 : bits));
            if (f.addr && fx_value(d, nm, "gw", v, sizeof v) && net_parse_ip(v, &f.gw)) f.gw = 0;
        }
        if (d && fx_value(d, nm, "dns", v, sizeof v)) {
            char *s = strchr(v, ',');
            if (s) *s++ = 0;
            if (net_parse_ip(v, &f.dns[0])) f.dns[0] = 0;
            if (!f.dns[0] || !s || net_parse_ip(s, &f.dns[1])) f.dns[1] = 0;
        }
        fx[k] = f;
        fx_apply(k);
    }
    kmfree(d);
}
/* every half second: is one of the two files another one now? */
static void fx_look(uint64_t now)
{
    static uint64_t next, trial_end, ino, mt;
    static int nifs, on_trial = -1;
    struct vfs_stat st;
    if (now < next) return;
    next = now + 500;
    int tr = !vfs_stat(TRIAL, &st);
    if (tr && on_trial == 1 && now >= trial_end) {
        klog(KLOG_NOTICE, "net: nobody kept the new address settings: back to the ones before");
        dv_unlink(TRIAL);
        tr = 0;
    }
    if (!tr && vfs_stat(NETCONF, &st)) memset(&st, 0, sizeof st);
    if (tr == on_trial && (uint64_t)st.ino == ino && (uint64_t)st.mtime == mt && nifs == netp_nifs) return;
    if (tr && (on_trial != 1 || (uint64_t)st.ino != ino)) trial_end = now + 15000;
    on_trial = tr;
    ino = (uint64_t)st.ino; mt = (uint64_t)st.mtime;
    nifs = netp_nifs;
    fx_load(tr ? TRIAL : NETCONF);
}

/* every two seconds: has the computer another name now? (Settings, hostname) */
static void name_look(uint64_t now)
{
    static uint64_t next, ino, mt;
    static int first = 1;
    struct vfs_stat st;
    if (now < next) return;
    next = now + 2000;
    if (vfs_stat("/etc/hostname", &st)) memset(&st, 0, sizeof st);
    if (!first && (uint64_t)st.ino == ino && (uint64_t)st.mtime == mt) return;
    first = 0;
    ino = (uint64_t)st.ino; mt = (uint64_t)st.mtime;
    void *d = 0;
    size_t n = 0;
    char b[80];
    if (vfs_read_all("/etc/hostname", &d, &n, 256)) { d = 0; n = 0; }
    if (n > sizeof b - 1) n = sizeof b - 1;
    if (d) memcpy(b, d, n);
    b[n] = 0;
    kmfree(d);
    netp_dhcp_name(b);
}

/* An update put a newer dv-netd in place: end, and net.ko starts that one, which takes the leases over (the addresses stay). */
static int newer_one(uint64_t now)
{
    static uint64_t next, ino, mt;
    static int have, seen;
    struct vfs_stat st;
    if (now < next) return 0;
    next = now + 2000;
    if (vfs_stat("/usr/bin/dv-netd", &st) || !st.size) return 0;
    if (!have) { have = 1; ino = (uint64_t)st.ino; mt = (uint64_t)st.mtime; }
    seen = (uint64_t)st.ino != ino || (uint64_t)st.mtime != mt ? seen + 1 : 0;
    return seen > 1;                                 /* twice: whoever writes it is done */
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
    uint32_t was_vpn_dns = n->vpn ? n->i.dns[0] : 0;
    n->vpn = (r->flags & NCF_VPN) != 0;
    if (r->how == NCI_SYNC || n->static_cfg) {       /* the kernel's word on the address */
        n->i.configured = (r->flags & NCF_CONF) != 0;
        n->i.addr = r->addr; n->i.netmask = r->netmask; n->i.gateway = r->gateway;
        n->i.dns[0] = r->dns[0]; n->i.dns[1] = r->dns[1];
        n->i.lease_s = r->lease_s; n->i.lease_left_s = r->lease_left_s;
        n->i.dhcp_state = r->dhcp_state;
        n->dhcp_server = r->server;
    }
    if (was_vpn_dns != (n->vpn ? n->i.dns[0] : 0)) netp_dns_flush();   /* windscribe: the VPN's name servers came or went */
    if (fx[r->idx].addr && !n->static_cfg) {         /* its address is fixed, DHCP stays out of it */
        if (r->how == NCI_SYNC) memset(&pushed[r->idx], 0, sizeof pushed[0]);
        is_fixed[r->idx] = 0;
        fx_apply((int)r->idx);
        return;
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
static int tzset, hour12 = 1, rtc_local, ntp_on = 1, ntp_busy;
static int64_t tz_resend;                      /* UTC seconds: the zone's next change (send again then) */

/* the Linux programs' zone.  glibc and musl read /etc/localtime when a program has no TZ (Firefox, what
 * dv-session and Software start, a shell's programs), and with no such file they show UTC: five hours off the taskbar
 * in New York.  So /etc/localtime is a link to the zone's tzdata file and /etc/timezone holds its name, made here at
 * the start and again when Settings > Date and time picks another zone: the Linux programs follow that page.  A
 * program that is running notices at its next localtime() (glibc) or when it starts again. */
#define ZONEINFO "/usr/share/zoneinfo/"
static int lx_zone_link(const char *tgt)       /* /etc/localtime: a link to tgt, or a copy where links are not */
{
    char cur[sizeof ZONEINFO + 48];
    long n = dv_syscall(89 /* readlink */, (long)"/etc/localtime", (long)cur, sizeof cur - 1, 0, 0, 0);
    if (n > 0 && n < (long)sizeof cur - 1) {
        cur[n] = 0;
        if (!strcmp(cur, tgt)) return 0;
    }
    dv_unlink("/etc/localtime.new");
    int r = (int)dv_syscall(88 /* symlink */, (long)tgt, (long)"/etc/localtime.new", 0, 0, 0, 0);
    if (!r) return dv_rename("/etc/localtime.new", "/etc/localtime");
    void *d;
    size_t len;
    if ((r = vfs_read_all(tgt, &d, &len, 1 << 20))) return r;
    r = vfs_write_all("/etc/localtime", d, len);
    kmfree(d);
    return r;
}
/* clock-tzif: a machine without tzdata (no alpine-base:  Then /etc/localtime is a small TZif file of our own: the zone's
 * standard time as its one type, one transition (1970) so that glibc and musl use the footer's rule for every time after it
 * (with none both keep the first type and never change to summer time), and the zone's POSIX rule as the footer.  ICU
 * (Firefox, Chrome) maps the libc's offset and names (EST/EDT) to the zone; /etc/timezone names it as well */
const char *clock_tz_posix(const char *name);           /* kernel/clock.c, ring 3 only */
static void tzif_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static int lx_zone_tzif(void)
{
    struct clock_tzrule z;
    const char *rule = clock_tz_posix(tzname);
    if (!rule || clock_tz_rule(tzname, &z)) return -EINVAL;
    uint8_t f[256];
    size_t n = 0, al = strnlen(z.abbr[0], sizeof z.abbr[0]) + 1;
    if (al > sizeof z.abbr[0] || strlen(rule) > 100) return -EINVAL;
    for (int v = 0; v < 2; v++) {                       /* the version 1 block, then the version 2 block (64-bit times) */
        static const uint32_t zero = 0;
        uint32_t cnt[6] = { 0, 0, 0, 1, 1, (uint32_t)al };  /* isutcnt isstdcnt leapcnt timecnt typecnt charcnt */
        memcpy(f + n, "TZif2", 5); n += 5;
        memset(f + n, 0, 15); n += 15;
        for (int i = 0; i < 6; i++) { tzif_be32(f + n, cnt[i]); n += 4; }
        for (int i = 0; i < (v ? 2 : 1); i++) { tzif_be32(f + n, zero); n += 4; }    /* the transition: 1970-01-01 */
        f[n++] = 0;                                     /* to type 0 */
        tzif_be32(f + n, (uint32_t)z.off[0]); n += 4;   /* type 0: seconds east of UTC, not summer time, its name at 0 */
        f[n++] = 0; f[n++] = 0;
        memcpy(f + n, z.abbr[0], al - 1); f[n + al - 1] = 0; n += al;
    }
    n += (size_t)ksnprintf((char *)f + n, sizeof f - n, "\n%s\n", rule);
    void *old = 0;
    size_t olen = 0;
    char cur[8];
    int same = dv_syscall(89 /* readlink */, (long)"/etc/localtime", (long)cur, sizeof cur, 0, 0, 0) < 0 &&
               !vfs_read_all("/etc/localtime", &old, &olen, 4096) && olen == n && !memcmp(old, f, n);
    kmfree(old);
    if (same) return 0;
    dv_unlink("/etc/localtime.new");
    int r = vfs_write_all("/etc/localtime.new", f, n);
    return r ? r : dv_rename("/etc/localtime.new", "/etc/localtime");
}
static void lx_zone(void)
{
    static char done[48];
    char tgt[sizeof ZONEINFO + 48], b[56];
    struct vfs_stat st;
    if (!strcmp(done, tzname)) return;
    strlcpy(done, tzname, sizeof done);                /* once a zone, failed or not: not again after each NTP sync */
    ksnprintf(tgt, sizeof tgt, ZONEINFO "%s", tzname);
    if (tzname[0] == '/' || strstr(tzname, "..")) {
        klog(KLOG_WARN, "clock: zone %s is not a name; Linux programs without TZ show UTC", tzname);
        return;
    }
    int tzdata = !vfs_stat(tgt, &st);
    int r = tzdata ? lx_zone_link(tgt) : lx_zone_tzif();
    if (!tzdata && !r) klog(KLOG_INFO, "clock: no tzdata here: /etc/localtime is DeviOS's own file for %s", tzname);
    if (!r) {
        int k = ksnprintf(b, sizeof b, "%s\n", tzname);
        void *old = 0;
        size_t olen = 0;
        int same = !vfs_read_all("/etc/timezone", &old, &olen, 256) && olen == (size_t)k && !memcmp(old, b, (size_t)k);
        kmfree(old);
        if (!same) r = vfs_write_all("/etc/timezone", b, (size_t)k);
    }
    if (r) klog(KLOG_WARN, "clock: could not give the Linux programs zone %s: %s", tzname, kstrerror(r));
    else klog(KLOG_INFO, "clock: Linux programs' zone is %s", tzname);
}

/* the settings and the zone as offsets (the kernel evaluates no
 * rules; it gets the offset now and the next change, and again at that change) */
static void clock_send(void)
{
    struct nc_clock c;
    struct clock_tzrule r;
    memset(&c, 0, sizeof c);
    if (clock_tz_rule(tzname, &r)) { strlcpy(tzname, "UTC", sizeof tzname); clock_tz_rule(tzname, &r); }
    lx_zone();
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

/* "ntp=SERVER" and "ntpsync=0|1" (the clock set from the network, or not) are Settings' to write: it puts
 * a new clock.conf in place, and this looks once a second whether the file is another one. */
static uint64_t cc_ino, cc_mt;
static int ntp_read(void)                      /* 1: they changed */
{
    struct vfs_stat st;
    char sv[64];
    void *d = 0;
    size_t len = 0;
    if (vfs_stat(CONF, &st) || ((uint64_t)st.ino == cc_ino && (uint64_t)st.mtime == cc_mt)) return 0;
    cc_ino = (uint64_t)st.ino;
    cc_mt = (uint64_t)st.mtime;
    if (vfs_read_all(CONF, &d, &len, 4096)) return 0;
    int was = ntp_on, diff = 0;
    ntp_on = !(strstr(d, "ntpsync=0"));
    for (char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, "ntp=", 4)) continue;
        size_t i = 0;
        for (; l[4 + i] && l[4 + i] != '\n' && i < sizeof sv - 1; i++) sv[i] = l[4 + i];
        sv[i] = 0;
        if (i && strcmp(sv, ntp_server)) { strlcpy(ntp_server, sv, sizeof ntp_server); diff = 1; }
    }
    kmfree(d);
    return diff || was != ntp_on;
}
static void ntp_look(uint64_t now)
{
    static uint64_t next;
    if (now < next) return;
    next = now + 1000;
    if (!ntp_read()) return;
    klog(KLOG_INFO, "ntp: %s", ntp_on ? "the clock is set from the network" : "the clock is not set from the network");
    if (ntp_on && !ntp_busy && ntp_next) ntp_next = 1;
}

static void conf_save(void)
{
    char b[256];
    ntp_read();                                /* what Settings wrote a moment ago stays */
    int n = ksnprintf(b, sizeof b, "tz=%s\ntzset=%d\nhour12=%d\nrtc=%s\nntp=%s\nntpsync=%d\n", tzname, tzset, hour12,
                      rtc_local ? "local" : "utc", ntp_server, ntp_on);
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
        ntp_read();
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

/* --------------------------------------------------------------------- SNTP */
static int64_t ntp_us(const uint8_t *p)        /* NTP timestamp -> UNIX microseconds */
{
    uint64_t s = get_be32(p), f = get_be32(p + 4);
    return (int64_t)(s - 2208988800u) * 1000000 + (int64_t)((f * 1000000) >> 32);
}

/* clock.c's clock_ntp_sync, moved: query server (0: the configured one), hand the offset to the kernel */
static int ntp_sync(const char *server, uint32_t timeout_ms, int64_t *offset_ms)
{
    if (!server || !*server) server = ntp_server;
    uint32_t addr[4];
    uint64_t end = clock_ms() + timeout_ms;
    int na = net_resolve(server, addr, 4, timeout_ms);
    if (na < 0) return na;
    net_sock s = net_socket(NET_UDP);
    if (s < 0) return s;
    int rc = -ETIMEDOUT;
    for (int tries = 0; tries < 4 && clock_ms() < end; tries++) {
        uint32_t a = addr[tries % na];
        uint8_t q[48], r[64];
        memset(q, 0, sizeof q);
        q[0] = 0x23;                           /* LI 0, version 4, client */
        int64_t t1 = netsys_real_us();
        put_be32(q + 40, (uint32_t)(t1 / 1000000 + 2208988800u));
        put_be32(q + 44, (uint32_t)(((uint64_t)(t1 % 1000000) << 32) / 1000000));
        if (net_sendto(s, q, 48, a, 123) < 0) continue;
        uint64_t left = end - clock_ms();
        uint32_t ra;
        uint16_t rp;
        ssize_t n = net_recvfrom(s, r, sizeof r, 0, left > 2000 ? 2000 : (uint32_t)left, &ra, &rp);
        int64_t t4 = netsys_real_us();
        if (n == -EINTR) { rc = (int)n; break; }
        if (n < 48 || ra != a || rp != 123) continue;
        if ((r[0] & 7) != 4 || (r[0] >> 6) == 3 || !r[1] || r[1] > 15 || memcmp(r + 24, q + 40, 8)) continue;
        int64_t t2 = ntp_us(r + 32), t3 = ntp_us(r + 40);
        int64_t off = ((t2 - t1) + (t3 - t4)) / 2, delay = (t4 - t1) - (t3 - t2);
        struct nc_ntp m;
        memset(&m, 0, sizeof m);
        m.offset_us = off; m.delay_us = delay; m.server_ip = a; m.stratum = r[1];
        strlcpy(m.server, server, sizeof m.server);
        netsys_send(nc, NCC_NTP, &m, sizeof m, 0, 0);   /* the kernel applies it, writes the RTC, logs it */
        tz_resend = 1;                                   /* the main loop sends the zone's offsets again for the new time */
        if (offset_ms) *offset_ms = off / 1000;
        rc = 0;
        break;
    }
    net_close(s);
    return rc;
}

/* ------------------------------------------------------------ the workers */
#define NWORK 4
#define NJOB  32
struct job { struct nc_req r; char text[1025]; };
static struct job jobs[NJOB];
static int jh, jt, ntp_fails;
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
    name_look(clock_ms());                             /* before the first question to the router */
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
        fx_look(now);
        name_look(now);
        netp_direct_look(now);                         /* names and networks left out of the VPN (net_direct.c) */
        if (newer_one(now)) { klog(KLOG_INFO, "dv-netd: a newer version is here: it takes over"); return 0; }
        ntp_look(now);
        if (tz_resend && clock_time() >= tz_resend) clock_send();   /* summer time began or ended */
        for (int i = 0; i < netp_nifs; i++) {
            netp_dhcp_tick(&netp_ifs[i], now);
            fx_dns(i);
            push(&netp_ifs[i]);
        }
        if (ntp_on && ntp_next && !ntp_busy && now >= ntp_next) {
            struct nc_req r = { 0, NCR_NTP, 0, 8000 };
            ntp_busy = 1;
            ntp_next = (uint64_t)-1;
            if (job_add(&r, "", 0)) { ntp_busy = 0; ntp_next = now + 60000; }
        }
    }
}
