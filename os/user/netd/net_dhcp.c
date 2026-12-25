/* net_dhcp.c -- the DHCP client (RFC 2131), one state machine per interface,
 * driven from the network poller (it never blocks).
 * moved out of the kernel unchanged; it runs in dv-netd (ring 3),
 * on the mirror of the kernel's interface table (user/netd/net_priv.h), and
 * its messages go through /dev/netctl (kernel/netctl.h).
 *
 * DISCOVER -> OFFER -> REQUEST -> ACK, retried after 1, 2, 4, 8 s (then every
 * 16 s; "dhcp: no answer" after the fourth try).  Options used: 1 subnet mask,
 * 3 router, 6 DNS, 51 lease, 54 server id, 58/59 T1/T2.  Renewal: unicast
 * REQUEST at T1, broadcast at T2, the address dropped at the lease's end.
 * NAK: start over.
 * Link back (a Wi-Fi reconnect, a cable put back): with a lease
 * the address and route stay; an INIT-REBOOT REQUEST (ciaddr 0, option 50,
 * no server id) checks it at 1, 2, 4, 8 s: ACK keeps it, a NAK from any
 * server starts over, no answer asks for a lease again (DISCOVER) while the
 * old address stays in use.
 * Unicast first: the DISCOVER/REQUEST ask for a unicast
 * answer (BROADCAST flag clear), since the home network's mesh extender drops
 * broadcast DHCP replies.  After two DISCOVERs with no offer every other try
 * asks for a broadcast answer, for servers that cannot unicast to a client
 * with no address; a REQUEST keeps the flag of the DISCOVER that got its
 * offer.  The test laptop uses DHCP like any machine (no static address).
 * Option 12 is the computer's name (/etc/hostname, Settings).  A new name is told
 * at once: the lease is renewed early, the address stays. */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "tls.h"
#include "net_priv.h"

enum { T_DISCOVER = 1, T_OFFER, T_REQUEST, T_DECLINE, T_ACK, T_NAK };
enum { S_INIT, S_SELECT, S_REQUEST, S_REBOOT, S_BOUND, S_RENEW, S_REBIND };
static uint8_t st[NET_IF_MAX], bflag[NET_IF_MAX];

static void fmt(uint32_t ip, char *b) { net_format_ip(ip, b, 16); }

static char host[64] = "devios";

/* the name for option 12: letters, digits and -, up to the first dot */
void netp_dhcp_name(const char *t)
{
    char b[64];
    size_t k = 0;
    for (; t && *t && *t != '.' && *t != '\n' && k < sizeof b - 1; t++) if (k_isalnum((uint8_t)*t) || (*t == '-' && k)) b[k++] = *t;
    while (k && b[k - 1] == '-') k--;
    b[k] = 0;
    if (!k) strlcpy(b, "devios", sizeof b);
    if (!strcmp(b, host)) return;
    strlcpy(host, b, sizeof host);
    for (int i = 0; i < netp_nifs; i++)
        if (st[i] == S_BOUND && netp_ifs[i].i.link_up) netp_ifs[i].dhcp_t1 = 0;
}

static void send_msg(struct netp_if *n, int type, int bcast)
{
    static uint8_t f[NETP_FRAME];
    uint8_t *p = f + NETP_UDPH;
    memset(p, 0, 400);
    p[0] = 1; p[1] = 1; p[2] = 6;
    put_be32(p + 4, n->dhcp_xid);
    int renewing = st[n - netp_ifs] >= S_BOUND;
    if (!renewing && bflag[n - netp_ifs]) put_be16(p + 10, 0x8000);   /* the broadcast fallback (see the top) */
    if (renewing) put_be32(p + 12, n->i.addr);             /* ciaddr */
    memcpy(p + 28, n->i.mac, 6);
    put_be32(p + 236, 0x63825363);
    uint8_t *o = p + 240;
    *o++ = 53; *o++ = 1; *o++ = (uint8_t)type;
    if (type == T_REQUEST && !renewing) {
        *o++ = 50; *o++ = 4; put_be32(o, n->dhcp_offer); o += 4;
        if (st[n - netp_ifs] != S_REBOOT) { *o++ = 54; *o++ = 4; put_be32(o, n->dhcp_server); o += 4; }
    }
    static const uint8_t prl[] = { 55, 7, 1, 3, 6, 15, 51, 58, 59 };
    memcpy(o, prl, sizeof prl); o += sizeof prl;
    size_t hl = strlen(host);
    *o++ = 12; *o++ = (uint8_t)hl; memcpy(o, host, hl); o += hl;
    *o++ = 255;
    int len = (int)(o - p);
    if (len < 300) len = 300;
    if (bcast) netp_udp_out(n, renewing ? n->i.addr : NETP_SRC_NONE, 68, 0xFFFFFFFFu, 67, 0, f, len);
    else netp_udp_out(0, n->i.addr, 68, n->dhcp_server, 67, 0, f, len);
}

static void unbind(struct netp_if *n)
{
    n->i.configured = 0;
    n->i.addr = n->i.netmask = n->i.gateway = n->i.dns[0] = n->i.dns[1] = 0;
    n->i.lease_s = 0;
}

void netp_dhcp_start(struct netp_if *n)
{
    int k = (int)(n - netp_ifs);
    if (st[k] == S_BOUND || st[k] == S_RENEW || st[k] == S_REBIND || st[k] == S_REBOOT) return;
    st[k] = S_SELECT;
    n->i.dhcp_state = NET_DHCP_DISCOVER;
    n->dhcp_xid = rng_u32();
    n->dhcp_tries = 0;
    n->dhcp_next = clock_ms();
}

/* the link came back (net_if.c link_back): check the lease we hold, or start */
void netp_dhcp_link_back(struct netp_if *n)
{
    int k = (int)(n - netp_ifs);
    if (st[k] < S_BOUND || !n->i.configured) { netp_dhcp_start(n); return; }
    char a[16];
    fmt(n->i.addr, a);
    klog(KLOG_INFO, "dhcp: %s is back: checking that %s is still ours", n->i.name, a);
    st[k] = S_REBOOT;
    n->dhcp_offer = n->i.addr;
    n->dhcp_xid = rng_u32();
    n->dhcp_tries = 0;
    n->dhcp_next = clock_ms();
}

/* dv-netd (re)started while the kernel holds this lease (its
 * address, server and seconds left are in n): bound, renewing at T1 as usual */
void netp_dhcp_adopt(struct netp_if *n)
{
    int k = (int)(n - netp_ifs);
    uint64_t now = clock_ms(), left = n->i.lease_left_s ? n->i.lease_left_s : 60;
    st[k] = S_BOUND;
    n->i.dhcp_state = NET_DHCP_BOUND;
    n->dhcp_end = now + left * 1000;
    n->dhcp_t1 = now + 3000;                                /* soon: the router may know another name from the one before */
    n->dhcp_t2 = now + left * 875;
    n->dhcp_bound_at = now;
}

int net_if_dhcp(int idx)
{
    if (idx < 0 || idx >= netp_nifs) return -ENODEV;
    struct netp_if *n = &netp_ifs[idx];
    n->static_cfg = 0;
    st[idx] = S_INIT;
    netp_dhcp_start(n);
    return 0;
}

/* a fixed address (network.conf): no DHCP on n until netp_dhcp_start again */
void netp_dhcp_stop(struct netp_if *n)
{
    st[n - netp_ifs] = S_INIT;
    n->i.dhcp_state = NET_DHCP_OFF;
    n->dhcp_server = 0;
    n->dhcp_end = 0;
    n->i.lease_s = 0;
}

void netp_dhcp_tick(struct netp_if *n, uint64_t now)
{
    int k = (int)(n - netp_ifs);
    if (n->static_cfg || !n->admin_up || st[k] == S_INIT) return;
    if (st[k] == S_REBOOT) {
        if (now < n->dhcp_next) return;
        if (n->dhcp_tries >= 4) {               /* no answer: the address stays while we ask for a lease */
            char a[16];
            fmt(n->i.addr, a);
            klog(KLOG_INFO, "dhcp: no answer to the check on %s: keeping %s and asking for a lease", n->i.name, a);
            st[k] = S_SELECT;
            n->dhcp_xid = rng_u32();
            n->dhcp_tries = 0;
            n->dhcp_next = now;
            return;
        }
        n->dhcp_tries++;
        send_msg(n, T_REQUEST, 1);
        n->dhcp_next = now + (1000u << (n->dhcp_tries - 1)) + rng_u32() % 250;
        return;
    }
    if (st[k] >= S_BOUND) {
        if (now >= n->dhcp_end) {
            char a[16];
            fmt(n->i.addr, a);
            klog(KLOG_WARN, "dhcp: lease of %s on %s ran out", a, n->i.name);
            unbind(n);
            st[k] = S_INIT;
            netp_dhcp_start(n);
            return;
        }
        n->i.lease_left_s = (uint32_t)((n->dhcp_end - now) / 1000);
        if (st[k] == S_BOUND && now >= n->dhcp_t1) { st[k] = S_RENEW; n->dhcp_xid = rng_u32(); n->dhcp_next = now; }
        if (st[k] == S_RENEW && now >= n->dhcp_t2) { st[k] = S_REBIND; n->dhcp_next = now; }
        if (st[k] != S_BOUND && now >= n->dhcp_next) {
            send_msg(n, T_REQUEST, st[k] == S_REBIND);
            uint64_t left = ((st[k] == S_RENEW ? n->dhcp_t2 : n->dhcp_end) - now) / 2;
            n->dhcp_next = now + (left < 10000 ? 10000 : left);
        }
        return;
    }
    if (now < n->dhcp_next) return;
    if (st[k] == S_REQUEST && n->dhcp_tries >= 3) { st[k] = S_SELECT; n->dhcp_tries = 0; n->dhcp_xid = rng_u32(); }
    n->dhcp_tries++;
    if (st[k] == S_SELECT) {
        bflag[k] = n->dhcp_tries >= 3 && (n->dhcp_tries & 1);
        if (n->dhcp_tries == 3) klog(KLOG_INFO, "dhcp: no offer to unicast on %s, also asking for broadcast answers", n->i.name);
    }
    if (st[k] == S_SELECT && n->dhcp_tries == 5) {
        klog(KLOG_WARN, "dhcp: no answer on %s (still trying)", n->i.name);
        n->i.dhcp_state = NET_DHCP_FAILED;
    }
    send_msg(n, st[k] == S_SELECT ? T_DISCOVER : T_REQUEST, 1);
    int sh = n->dhcp_tries - 1 < 4 ? n->dhcp_tries - 1 : 4;
    n->dhcp_next = now + (1000u << sh) + rng_u32() % 500;
}

void netp_dhcp_input(struct netp_if *n, const uint8_t *p, int len)
{
    int k = (int)(n - netp_ifs);
    if (len < 240 || p[0] != 2 || get_be32(p + 4) != n->dhcp_xid || memcmp(p + 28, n->i.mac, 6) ||
        get_be32(p + 236) != 0x63825363 || n->static_cfg)
        return;
    int type = 0;
    uint32_t mask = 0, router = 0, dns[2] = { 0, 0 }, server = 0, lease = 0, t1 = 0, t2 = 0;
    for (const uint8_t *o = p + 240, *e = p + len; o < e && *o != 255;) {
        if (*o == 0) { o++; continue; }
        if (o + 2 > e || o + 2 + o[1] > e) break;
        int c = o[0], l = o[1];
        const uint8_t *v = o + 2;
        if (c == 53 && l >= 1) type = v[0];
        else if (l >= 4) {
            if (c == 1) mask = get_be32(v);
            else if (c == 3) router = get_be32(v);
            else if (c == 6) { dns[0] = get_be32(v); if (l >= 8) dns[1] = get_be32(v + 4); }
            else if (c == 51) lease = get_be32(v);
            else if (c == 54) server = get_be32(v);
            else if (c == 58) t1 = get_be32(v);
            else if (c == 59) t2 = get_be32(v);
        }
        o += 2 + l;
    }
    uint32_t yi = get_be32(p + 16);
    char a[16], b[16], c2[16], d[16], e2[16];
    if (type == T_OFFER && st[k] == S_SELECT && yi && server) {
        n->dhcp_offer = yi; n->dhcp_server = server;
        st[k] = S_REQUEST;
        n->i.dhcp_state = NET_DHCP_REQUEST;
        n->dhcp_tries = 1;
        send_msg(n, T_REQUEST, 1);
        n->dhcp_next = clock_ms() + 1000;
        return;
    }
    if (type == T_NAK && st[k] != S_SELECT && (st[k] == S_REBOOT || !server || server == n->dhcp_server)) {
        fmt(server, a);
        klog(KLOG_WARN, "dhcp: NAK from %s on %s, starting over", a, n->i.name);
        if (st[k] >= S_BOUND || st[k] == S_REBOOT) unbind(n);
        st[k] = S_INIT;
        netp_dhcp_start(n);
        return;
    }
    if (type != T_ACK || st[k] == S_SELECT || st[k] == S_BOUND || !yi) return;
    int first = st[k] == S_REQUEST;
    if (!lease) lease = 3600;
    if (lease < 60) lease = 60;
    if (!t1 || t1 >= lease) t1 = lease / 2;
    if (!t2 || t2 >= lease || t2 <= t1) t2 = lease / 8 * 7;
    uint64_t now = clock_ms();
    int changed = n->i.addr != yi || !n->i.configured;
    n->i.addr = yi;
    n->i.netmask = mask ? mask : 0xFFFFFF00u;
    n->i.gateway = router;
    n->i.dns[0] = dns[0]; n->i.dns[1] = dns[1];
    n->i.lease_s = lease; n->i.lease_left_s = lease;
    n->i.configured = 1;
    n->i.dhcp_state = NET_DHCP_BOUND;
    if (server) n->dhcp_server = server;
    n->dhcp_bound_at = now;
    n->dhcp_t1 = now + (uint64_t)t1 * 1000;
    n->dhcp_t2 = now + (uint64_t)t2 * 1000;
    n->dhcp_end = now + (uint64_t)lease * 1000;
    st[k] = S_BOUND;
    int prefix = 0;
    for (uint32_t m = n->i.netmask; m & 0x80000000u; m <<= 1) prefix++;
    fmt(yi, a); fmt(router, b); fmt(dns[0], c2); fmt(dns[1], d); fmt(n->dhcp_server, e2);
    if (first || changed)
        klog(KLOG_INFO, "dhcp: bound %s/%d gw %s dns %s%s%s lease %u s on %s from %s (%s)", a, prefix, b, c2,
             dns[1] ? "," : "", dns[1] ? d : "", lease, n->i.name, e2, bflag[k] ? "broadcast" : "unicast");
    else
        klog(KLOG_INFO, "dhcp: renewed %s on %s, lease %u s", a, n->i.name, lease);
    if (first || changed) netp_configured(n);
}
