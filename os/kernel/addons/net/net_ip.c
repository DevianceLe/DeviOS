/* net_ip.c -- Ethernet, ARP, IPv4, ICMP and routing.
 *
 * ARP: a 64-entry cache, an entry per interface and address (entries live 10 minutes; requests are retried once
 * a second, three times), answers for our addresses, gratuitous ARP when an
 * address is set.  Frames whose next hop is not resolved yet wait in an
 * 8-frame queue.  IPv4: header checksum, TTL 64 out, DF set, fragments
 * dropped.  ICMP: echo replies, and net_ping. */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "net_priv.h"
#include "net_mcast.h"                     /* hub: multicast to the group's own address */

struct arp_ent { uint32_t ip; uint8_t mac[6], state, tries; struct netp_if *n; uint64_t t; };
enum { A_FREE, A_WAIT, A_OK };
static struct arp_ent arp[64];
static struct { struct netp_if *n; uint32_t hop; int len; uint8_t f[NETP_FRAME]; } pq[8];
static int pq_used[8];
static uint16_t ip_id;
static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
/* windscribe (net_vpn.c): VPN interfaces, routes and rules */
static uint32_t vpn_mark_now;            /* the mark (SO_MARK) of the socket whose packet is being routed or sent */
static int vpn_route(uint32_t dst, uint32_t mark, struct netp_if **pn, uint32_t *hop, uint32_t *src);
static int vpn_is_if(const struct netp_if *n);
static int vpn_if_mtu(const struct netp_if *n);
static uint8_t vpn_no_tun;               /* netp_route_main for a destination left out of the VPN: never a VPN interface */

uint16_t netp_csum(const void *p, int len, uint32_t sum)
{
    /* eight bytes at a time, each with its carry; in the CPU's byte order the sum is the same with its two bytes swapped
     * (RFC 1071).  It is most of what a frame costs, so the adding is in assembler, where the carry goes from one adc to the
     * next: get_le64 is a call for each eight bytes with -Os.  The loop itself is C: our own compiler takes no jumps in here. */
    const uint8_t *b = p;
    uint64_t s = 0, w;
    for (; len >= 64; b += 64, len -= 64)
        __asm__ volatile ("addq (%1), %0\n\tadcq 8(%1), %0\n\tadcq 16(%1), %0\n\tadcq 24(%1), %0\n\t"
                          "adcq 32(%1), %0\n\tadcq 40(%1), %0\n\tadcq 48(%1), %0\n\tadcq 56(%1), %0\n\t"
                          "adcq $0, %0" : "+&r"(s) : "r"(b) : "cc", "memory");
    for (; len >= 8; b += 8, len -= 8) { w = get_le64(b); s += w; s += s < w; }
    if (len > 0) {
        w = 0;
        for (int i = 0; i < len; i++) w |= (uint64_t)b[i] << 8 * i;
        s += w; s += s < w;
    }
    s = (s >> 32) + (s & 0xFFFFFFFF);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    sum = (sum >> 16) + (sum & 0xFFFF) + (uint32_t)(s >> 8 | (s & 0xFF) << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}
uint32_t netp_pseudo(uint32_t s, uint32_t d, int proto, int len)
{
    return (s >> 16) + (s & 0xFFFF) + (d >> 16) + (d & 0xFFFF) + (uint32_t)proto + (uint32_t)len;
}

int netp_ours(struct netp_if *n, uint32_t ip)
{
    return (n->i.configured && ip == n->i.addr) || (ip && netp_holder(ip) == n);   /* or taken over */
}
/* wg-laptop: dst is n's subnet broadcast.  A /31 or /32 has none: before, a /32's own address counted as its broadcast, so TCP and
 * ping to it were dropped (a VPN interface's address is a /32 in Windscribe's WireGuard files and in wg-quick's usual ones) */
static int netp_bcast_of(const struct netp_if *n, uint32_t dst)
{
    return n->i.configured && n->i.netmask && n->i.netmask < 0xFFFFFFFEu && dst == (n->i.addr | ~n->i.netmask);
}

/* with wired and Wi-Fi both configured (often on the same home
 * network), an interface whose link is up wins, and wired wins over Wi-Fi
 * (wlan0); among equals, the first.  Before, the first configured one won
 * even with its cable out.  and one whose gateway answers wins over
 * one with a link that carries nothing (netp_if_rank, net_if.c).
 * a subnet whose own interface has no link (or, for the
 * gateway itself, does not answer) is tried through the default route. */

static int netp_route_main(uint32_t dst, struct netp_if **pn, uint32_t *hop, uint32_t *src)
{
    struct netp_if *gw = 0, *on = 0;
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (!n->i.configured || !n->admin_up || (vpn_no_tun && vpn_is_if(n))) continue;    /* left out of the VPN */
        if ((dst == 0xFFFFFFFFu || !((dst ^ n->i.addr) & n->i.netmask)) && (!on || netp_if_rank(n) > netp_if_rank(on))) on = n;
        if (n->i.gateway && (!gw || netp_if_rank(n) > netp_if_rank(gw))) gw = n;
    }
    if (on && gw && gw != on && dst != 0xFFFFFFFFu && gw->i.link_up &&
        (!on->i.link_up || (dst == on->i.gateway && netp_deaf(on) && !netp_deaf(gw)))) on = 0;
    if (on) {
        *pn = on; *hop = dst; *src = on->i.addr;
        return 0;
    }
    if (!gw) return -ENETUNREACH;
    *pn = gw; *hop = gw->i.gateway; *src = gw->i.addr;
    return 0;
}
/* windscribe: the rules and routes of a VPN first (net_vpn.c); without any, the interfaces as before */
int netp_route(uint32_t dst, struct netp_if **pn, uint32_t *hop, uint32_t *src)
{
    int rc = vpn_route(dst, vpn_mark_now, pn, hop, src);
    return rc <= 0 ? rc : netp_route_main(dst, pn, hop, src);
}

/* what is sent from one of our addresses leaves on the interface that holds it (with two networks the
 * other one's router would drop it, or answer to nowhere).  0, or -1: no such address or no way there, route it. */
static int route_from(uint32_t src, uint32_t dst, struct netp_if **pn, uint32_t *hop)
{
    struct netp_if *h = src == NETP_SRC_NONE ? 0 : netp_holder(src);
    if (!h || !h->admin_up) return -1;
    if (dst == 0xFFFFFFFFu || !((dst ^ h->i.addr) & h->i.netmask)) *hop = dst;
    else if (h->i.gateway) *hop = h->i.gateway;
    else return -1;
    *pn = h;
    return 0;
}

/* ------------------------------------------------------------------ ARP */
/* an entry belongs to the interface it was heard on (n 0: any).
 * The same machine can have another MAC on another interface:
 * the test laptop's Wi-Fi heard the PC through a repeater that puts its own MAC in,
 * and with one entry per address each broadcast heard there sent eth0's
 * frames for the PC to that MAC (90% lost, on both of the test laptop's addresses:
 * the replies for both go out on eth0). */
static struct arp_ent *arp_find(const struct netp_if *n, uint32_t ip)
{
    for (unsigned i = 0; i < KARRAY_SIZE(arp); i++)
        if (arp[i].state && arp[i].ip == ip && (!n || arp[i].n == n)) return &arp[i];
    return 0;
}
static struct arp_ent *arp_new(struct netp_if *n, uint32_t ip)
{
    struct arp_ent *e = arp_find(n, ip), *old = &arp[0];
    if (e) return e;
    for (unsigned i = 0; i < KARRAY_SIZE(arp); i++) {
        if (!arp[i].state) { e = &arp[i]; break; }
        if (arp[i].t < old->t) old = &arp[i];
    }
    if (!e) e = old;
    memset(e, 0, sizeof *e);
    e->ip = ip;
    e->n = n;
    return e;
}
int netp_arp_lookup(const struct netp_if *n, uint32_t ip, uint8_t mac[6])
{
    struct arp_ent *e = arp_find(n, ip);
    if (!e || e->state != A_OK) return 0;
    if (mac) memcpy(mac, e->mac, 6);
    return 1;
}
static void arp_frame(struct netp_if *n, const uint8_t *dst, int op, const uint8_t *tha, uint32_t tpa, uint32_t spa)
{
    uint8_t f[60];
    memset(f, 0, sizeof f);
    memcpy(f, dst, 6);
    memcpy(f + 6, n->i.mac, 6);
    put_be16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    put_be16(a, 1); put_be16(a + 2, 0x0800); a[4] = 6; a[5] = 4; put_be16(a + 6, (uint16_t)op);
    memcpy(a + 8, n->i.mac, 6); put_be32(a + 14, spa);
    if (op == 2) memcpy(a + 18, tha, 6);
    put_be32(a + 24, tpa);
    netp_tx(n, f, 60);
}
static void arp_send(struct netp_if *n, int op, const uint8_t *tha, uint32_t tpa, uint32_t spa)
{
    if (netp_lent(n, spa)) {                 /* another interface answers for it now */
        if (op != 1 || tpa == spa) return;
        spa = 0;                             /* ask as nobody (an ARP probe): no cache learns our MAC for it */
    }
    arp_frame(n, op == 1 ? bcast : tha, op, tha, tpa, spa);
}
void netp_arp_request(struct netp_if *n, uint32_t ip, uint32_t src)
{
    if (ip != src) {
        struct arp_ent *e = arp_new(n, ip);
        if (e->state == A_FREE) { e->state = A_WAIT; e->t = clock_ms(); e->tries = 1; }
    }
    arp_send(n, 1, 0, ip, src ? src : n->i.addr);
}
void netp_arp_flush(void)
{
    memset(arp, 0, sizeof arp);
    memset(pq_used, 0, sizeof pq_used);
}

static void arp_flush_if(const struct netp_if *n)      /* the other interfaces keep working */
{
    for (unsigned i = 0; i < KARRAY_SIZE(arp); i++) if (arp[i].n == n) arp[i].state = A_FREE;
    for (unsigned i = 0; i < KARRAY_SIZE(pq); i++) if (pq[i].n == n) pq_used[i] = 0;
}

static void pq_flush(struct netp_if *n, uint32_t ip, const uint8_t *mac, int drop)
{
    for (unsigned i = 0; i < KARRAY_SIZE(pq); i++) {
        if (!pq_used[i] || pq[i].hop != ip || pq[i].n != n) continue;
        pq_used[i] = 0;
        if (drop) { pq[i].n->i.tx_errors++; continue; }
        memcpy(pq[i].f, mac, 6);
        netp_tx(pq[i].n, pq[i].f, pq[i].len);
    }
}

static void arp_input(struct netp_if *n, const uint8_t *f, int len)
{
    if (len < 42) return;
    const uint8_t *a = f + 14;
    if (get_be16(a) != 1 || get_be16(a + 2) != 0x0800 || a[4] != 6 || a[5] != 4) return;
    int op = get_be16(a + 6);
    uint32_t spa = get_be32(a + 14), tpa = get_be32(a + 24);
    if (!spa || spa == 0xFFFFFFFFu || (a[8] & 1)) return;
    int to_us = netp_ours(n, tpa) ||                       /* or the answer to a probe (0), or to netp_sw_ask */
                (op == 2 && (!tpa || netp_lent(n, tpa)) && !memcmp(a + 18, n->i.mac, 6));
    if (op == 2 && to_us && spa == n->i.gateway) { netp_gw_heard(n); netp_sw_gw(n, tpa); }
    struct arp_ent *e = arp_find(n, spa);
    if (e || to_us) {
        if (!e) e = arp_new(n, spa);
        memcpy(e->mac, a + 8, 6);
        e->state = A_OK; e->t = clock_ms();
        pq_flush(n, spa, e->mac, 0);
    }
    if (op == 1 && to_us && spa != tpa) arp_send(n, 2, a + 8, spa, tpa);
}

/* --------------------------------------------------------------- IPv4 */
#include "net_big.c"

int netp_ip_out(struct netp_if *n, uint32_t src, uint32_t dst, uint32_t hop, int proto, uint8_t *buf, int len)
{
    if (!n) {
        uint32_t rs;
        int rc = src && !route_from(src, dst, &n, &hop) ? 0 : netp_route(dst, &n, &hop, &rs);
        if (rc) return rc;
        if (!src) src = rs;
    }
    if (!hop) hop = dst;
    if (src == NETP_SRC_NONE) src = 0;
    else if (!src && n->i.configured) src = n->i.addr;
    if (len > netp_mtu(n) - 20) return -EMSGSIZE;
    uint8_t *ip = buf + 14;
    ip[0] = 0x45; ip[1] = 0; put_be16(ip + 2, (uint16_t)(20 + len)); put_be16(ip + 4, ip_id++);
    put_be16(ip + 6, 0x4000); ip[8] = netp_mcast(dst) ? 1 : 64; ip[9] = (uint8_t)proto; put_be16(ip + 10, 0);   /* hub: TTL 1 to a group */
    put_be32(ip + 12, src); put_be32(ip + 16, dst);
    put_be16(ip + 10, netp_csum(ip, 20, 0));
    memcpy(buf + 6, n->i.mac, 6);
    put_be16(buf + 12, 0x0800);
    int flen = NETP_IPH + len;
    if (vpn_is_if(n)) return netp_tx(n, buf, flen);        /* windscribe: a VPN interface has no ARP */
    if (netp_mcast(dst)) {                                  /* hub: a group's own address (net_mcast.h), never the gateway's */
        netp_mcast_mac(dst, buf);
        return netp_tx(n, buf, flen);
    }
    if (dst == 0xFFFFFFFFu || netp_bcast_of(n, dst)) {
        memcpy(buf, bcast, 6);
        return netp_tx(n, buf, flen);
    }
    if (netp_arp_lookup(n, hop, buf)) return netp_tx(n, buf, flen);
    int slot = -1;
    if (flen > NETP_FRAME) netp_arp_request(n, hop, src);    /* too large to wait here: it is sent again */
    else for (unsigned i = 0; i < KARRAY_SIZE(pq) && slot < 0; i++) if (!pq_used[i]) slot = (int)i;
    if (slot < 0) { n->i.tx_errors++; return -ENOBUFS; }
    pq_used[slot] = 1; pq[slot].n = n; pq[slot].hop = hop; pq[slot].len = flen;
    memcpy(pq[slot].f, buf, (size_t)flen);
    struct arp_ent *e = arp_find(n, hop);
    if (!e || e->state != A_WAIT) netp_arp_request(n, hop, src);
    return 0;
}

int netp_udp_out(struct netp_if *n, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                 uint32_t hop, uint8_t *buf, int len)
{
    /* to one of this computer's own addresses: delivered here, as Linux's "lo" does; on the wire nobody would answer the ARP.  From the
     * address itself unless the socket is bound to another of ours.  linux.ko loops back to its own sockets before this */
    struct netp_if *own = netp_holder(dst);
    if (own) {
        if (src == NETP_SRC_NONE || !netp_holder(src)) src = dst;
        n = own;
    }
    if (!n) {
        uint32_t rs;
        int rc = src && !route_from(src, dst, &n, &hop) ? 0 : netp_route(dst, &n, &hop, &rs);
        if (rc) return rc;
        if (!src) src = rs;
    }
    if (!src && n->i.configured) src = n->i.addr;
    uint32_t psrc = src == NETP_SRC_NONE ? 0 : src;
    uint8_t *u = buf + NETP_IPH;
    put_be16(u, sport); put_be16(u + 2, dport); put_be16(u + 4, (uint16_t)(8 + len)); put_be16(u + 6, 0);
    uint16_t c = netp_csum(u, 8 + len, netp_pseudo(psrc, dst, 17, 8 + len));
    put_be16(u + 6, c ? c : 0xFFFF);
    if (own) { netp_udp_input(own, psrc, dst, u, 8 + len); return 0; }
    return netp_ip_out(n, src, dst, hop, 17, buf, 8 + len);
}

/* --------------------------------------------------------------- ICMP */
static struct { uint16_t id, seq; uint8_t used, done, ttl, unreach; uint64_t t0, rtt; } pings[8];

/* ---------------------------------------------- ICMP for raw/ping sockets
 * (here: linux.ko's ux_sock.c uses them) */
/* (net_icmp_tap is the core's: nethook.c) */

int net_icmp_send(uint32_t dst, const void *icmp, int len)
{
    static uint8_t own[NETP_FRAME];
    if (len < 8 || len > NETP_BIG - NETP_IPH) return -EMSGSIZE;
    uint8_t *f = netp_buf(own, NETP_IPH + len);
    memcpy(f + NETP_IPH, icmp, (size_t)len);
    int rc = netp_ip_out(0, 0, dst, 0, 1, f, len);
    return rc == -ENETUNREACH ? -EHOSTUNREACH : rc;
}

static void icmp_input(struct netp_if *n, uint32_t src, uint32_t dst, const uint8_t *ip, const uint8_t *p, int len)
{
    if (len < 8 || netp_csum(p, len, 0)) return;
    if (net_icmp_tap && p[0] != 8) net_icmp_tap(src, ip, (int)(p - ip) + len);   /* raw/ping sockets */
    if (p[0] == 0 && len > NETP_FRAME) big_answer(n, src, p, len);
    if (p[0] == 8 && len <= NETP_BIG - NETP_IPH && netp_ours(n, dst)) {     /* echo request */
        static uint8_t own[NETP_FRAME];
        uint8_t *f = netp_buf(own, NETP_IPH + len);
        memcpy(f + NETP_IPH, p, (size_t)len);
        f[NETP_IPH] = 0; put_be16(f + NETP_IPH + 2, 0);
        put_be16(f + NETP_IPH + 2, netp_csum(f + NETP_IPH, len, 0));
        netp_ip_out(0, dst, src, 0, 1, f, len);
        return;
    }
    const uint8_t *e = p;                         /* echo reply, or an error quoting our request */
    int unreach = p[0] == 3 || p[0] == 11;
    if (unreach) {
        if (len < 36 || p[8 + 9] != 1) return;
        e = p + 8 + (p[8] & 15) * 4;
        if (e + 8 > p + len || e[0] != 8) return;
    } else if (p[0] != 0) return;
    for (unsigned i = 0; i < KARRAY_SIZE(pings); i++)
        if (pings[i].used && !pings[i].done && pings[i].id == get_be16(e + 4) && pings[i].seq == get_be16(e + 6)) {
            pings[i].done = 1; pings[i].unreach = (uint8_t)unreach;
            pings[i].rtt = clock_us() - pings[i].t0; pings[i].ttl = ip[8];
        }
}
static int ping_done(void *a) { return ((uint8_t *)a)[0]; }

int net_ping(uint32_t dst, uint16_t id, uint16_t seq, uint32_t timeout_ms, uint32_t *rtt_us, uint8_t *ttl)
{
    int s = -1;
    for (unsigned i = 0; i < KARRAY_SIZE(pings) && s < 0; i++) if (!pings[i].used) s = (int)i;
    if (s < 0) return -ENOBUFS;
    static uint8_t ping_f[NETP_IPH + 64];
    uint8_t *f = ping_f;
    uint8_t *p = f + NETP_IPH;
    memset(p, 0, 64);
    p[0] = 8; put_be16(p + 4, id); put_be16(p + 6, seq);
    put_be64(p + 8, clock_time_ms());
    for (int i = 16; i < 64; i++) p[i] = (uint8_t)i;
    put_be16(p + 2, netp_csum(p, 64, 0));
    pings[s].used = 1; pings[s].done = 0; pings[s].id = id; pings[s].seq = seq; pings[s].t0 = clock_us();
    int rc = netp_ip_out(0, 0, dst, 0, 1, f, 64);
    if (!rc) rc = task_wait_until(ping_done, &pings[s].done, timeout_ms);
    if (!rc && pings[s].unreach) rc = -EHOSTUNREACH;
    if (!rc) { if (rtt_us) *rtt_us = (uint32_t)pings[s].rtt; if (ttl) *ttl = pings[s].ttl; }
    pings[s].used = 0;
    return rc == -ENETUNREACH ? -EHOSTUNREACH : rc;
}

/* ------------------------------------------------------------ receive */
static void ip_input(struct netp_if *n, const uint8_t *f, int len)
{
    const uint8_t *ip = f + 14;
    int l = len - 14;
    if (l < 20 || (ip[0] >> 4) != 4) return;
    int ihl = (ip[0] & 15) * 4, tot = get_be16(ip + 2);
    if (ihl < 20 || tot < ihl || tot > l || netp_csum(ip, ihl, 0)) return;
    if (get_be16(ip + 6) & 0x3FFF) return;                 /* a fragment: dropped */
    uint32_t src = get_be32(ip + 12), dst = get_be32(ip + 16);
    const uint8_t *p = ip + ihl;
    int pl = tot - ihl;
    int bc = dst == 0xFFFFFFFFu || netp_bcast_of(n, dst);
    int dhcp = ip[9] == 17 && pl >= 8 && get_be16(p + 2) == 68;
    if (!bc && !dhcp && !netp_ours(n, dst)) {
        if (!netp_lent(n, dst)) return;
        n = netp_holder(dst);                              /* the gateway took n for it for a moment (netp_sw_ask) */
    }
    if (ip[9] == 1 && !bc) icmp_input(n, src, dst, ip, p, pl);
    else if (ip[9] == 6 && !bc) netp_tcp_input(n, src, dst, p, pl);
    else if (ip[9] == 17) netp_udp_input(n, src, dst, p, pl);
}

void netp_rx_frame(struct netp_if *n, const uint8_t *f, int len)
{
    n->i.rx_packets++;
    n->i.rx_bytes += (uint64_t)len;
    if (len < 14 || (!(f[0] & 1) && memcmp(f, n->i.mac, 6))) return;
    int type = get_be16(f + 12);
    if (type == 0x0806) arp_input(n, f, len);
    else if (type == 0x0800) ip_input(n, f, len);
}

void netp_ip_tick(uint64_t now)
{
    for (unsigned i = 0; i < KARRAY_SIZE(arp); i++) {
        struct arp_ent *e = &arp[i];
        if (e->state == A_WAIT && now - e->t >= 1000) {
            if (e->tries >= 3) { pq_flush(e->n, e->ip, 0, 1); e->state = A_FREE; continue; }
            e->tries++; e->t = now;
            arp_send(e->n, 1, 0, e->ip, e->n->i.configured ? e->n->i.addr : 0);
        } else if (e->state == A_OK && now - e->t > 600000) e->state = A_FREE;
    }
}
