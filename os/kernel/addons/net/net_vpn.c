/* net_vpn.c -- (part of the module net.ko) windscribe: VPN interfaces, routes and rules, the kill switch.
 *
 * A VPN program (openvpn, wireguard-go, Windscribe's helper) opens /dev/net/tun with IFF_TUN (linux.ko, net_tun.c): that
 * makes an interface here, tun0, in a free place of netp_ifs.  What DeviOS sends into it is an IPv4 packet for the
 * program (vpn_drv_tx: no ARP, no Ethernet); what the program writes comes in as if a card had received it (vpn_send).
 * It has its own address (set by netlink or SIOCSIFADDR), no gateway of the interfaces' kind (gw_watch and the address
 * switch leave it alone) and its own MTU.
 *
 * ROUTES AND RULES, as Linux's `ip route` and `ip rule` (netlink: ux_netlink.c).  Without any of them a packet goes the
 * way it always did (netp_route_main in net_ip.c: the interfaces' subnets and their gateways, by rank).  With them:
 *   - the rules in the order of their priority: the fixed "main" at 32766, and what programs added (wg-quick and
 *     Windscribe: "not fwmark 51820 lookup 51820", "lookup main suppress_prefixlength 0");
 *   - a rule's table: its routes, longest prefix first; table main also has the interfaces' own routes (the subnet, and
 *     the default through the gateway with metric 100 + index); an added route wins over them at the same length;
 *   - suppress_prefixlength N refuses an answer of N bits or fewer, a throw route goes on to the next rule.
 * The mark is the socket's (SO_MARK: vpn_mark_now while its packet is routed).  So the VPN program's own packets, marked,
 * leave by the card, and everything else by the tunnel.  openvpn's 0.0.0.0/1 and 128.0.0.0/1 work the same way: longer
 * than the gateway's default.
 *
 * EVERYTHING GOES BACK.  What is added while a VPN interface is open belongs to that session: when the last one closes
 * (the program ended it or died) its routes and rules go too, and its name servers with its interface.
 *
 * THE KILL SWITCH (/proc/vpn "kill on ..."): while it holds, nothing leaves by a card but ARP, DHCP,
 * packets of marked sockets (the VPN program's), packets to the allowed addresses (the VPN servers) and, with "lan", the
 * local networks.  It holds while a VPN interface is open, and after the last one closed or after it was turned on
 * without one, until a VPN comes back or "kill off" (security fix: it let go by itself after VPN_GRACE, so a VPN that
 * died sent everything in clear a minute later).  The VPN programs write "kill off" when they are ended by hand
 * (ws_vpn.c, nftstub.c); a restart ends it too.  After VPN_GRACE without a VPN the log says so, once.
 *
 * NAME SERVERS: "dns tun0 A [B]" (the resolvconf shim): while that interface is up, /etc/resolv.conf (linux.ko) and
 * dv-netd's resolver use those servers alone (no question leaks past the tunnel); the interface's close takes them away.
 *
 * /proc/vpn, read: the VPN interfaces, the rules, the routes that were added, the kill switch.  Write (one line):
 *   kill on [lan] [ADDR[/BITS] ...]   kill off   dns IFNAME ADDR [ADDR]   dns IFNAME -
 * The log names no address and no server: only counts and interface names (it goes to the PC). */
#include "netvpn.h"

#define VPN_TUNS  2
#define VPN_Q     128                        /* packets waiting for the program */
#define VPN_RT    32
#define VPN_RULES 8
#define VPN_ALLOW 16
#define VPN_GRACE 60000                      /* ms: without a VPN this long, the log says the kill switch still holds */

struct netvpn_tun {
    struct netp_if *n;
    int k, gone, mtu;
    uint32_t r, w;
    uint64_t lost;
    void (*kick)(void *arg);
    void *arg;
    uint16_t len[VPN_Q];
    uint8_t (*q)[NETVPN_MTU_MAX];
};
struct vpn_rt { uint8_t used, plen, type, proto, scope, sess; int8_t k; uint32_t table, dst, gw, metric, prefsrc; };
struct vpn_rule { uint8_t used, invert, action, has_mark, sess; int suppress; uint32_t prio, table, mark, mask; };

static struct netvpn_tun *vpn_tuns[VPN_TUNS];
static uint8_t vpn_slot[NET_IF_MAX];         /* 1: that place of netp_ifs is (or was) a VPN interface's */
static struct vpn_rt vpn_rts[VPN_RT];
static struct vpn_rule vpn_rules[VPN_RULES];
static int vpn_nrt, vpn_nrule;               /* used entries: 0 and 0 is the old routing, unchanged */
static struct { uint32_t a, m; } vpn_allow[VPN_ALLOW];
static int vpn_nallow;
static uint8_t vpn_kill, vpn_kill_lan;
static uint64_t vpn_kill_until;              /* no VPN interface: the log says so then; ~0: it has said so */
static uint64_t vpn_kill_drops;
static uint32_t vpn_peer[NET_IF_MAX];        /* a point-to-point VPN interface's other end (ip addr add A peer B), 0: none */
/* what never goes through a VPN (docs/vpn.md, "Left out of the VPN"): multicast, broadcast and the list `direct` sets
 * (dv-netd writes it from /etc/devios/vpn-direct: the addresses of the names and networks there).  No network is built in: nothing else
 * is left out unless that list names it.  They go by the card as with no VPN, and the kill switch lets them out. */
#define VPN_DIRECT 64
static struct { uint32_t a, m; } vpn_direct[VPN_DIRECT];
static int vpn_ndirect;
static uint64_t vpn_direct_out;              /* packets that went past the VPN that way, for /proc/vpn */

static struct netvpn_tun *vpn_of(const struct netp_if *n)
{
    for (int i = 0; i < VPN_TUNS; i++) if (vpn_tuns[i] && vpn_tuns[i]->n == n && !vpn_tuns[i]->gone) return vpn_tuns[i];
    return 0;
}
static int vpn_open_count(void)
{
    int c = 0;
    for (int i = 0; i < VPN_TUNS; i++) c += vpn_tuns[i] && !vpn_tuns[i]->gone;
    return c;
}
static int vpn_is_if(const struct netp_if *n) { return vpn_of(n) != 0; }
static int vpn_if_mtu(const struct netp_if *n)                    /* net_big.c's netp_mtu: 0 for a card */
{
    struct netvpn_tun *t = vpn_of(n);
    return t ? t->mtu : 0;
}
static int vpn_plen(uint32_t m) { int b = 0; while (m & 0x80000000u) { b++; m <<= 1; } return b; }
static uint32_t vpn_mask(int plen) { return plen <= 0 ? 0 : plen >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> plen); }
static struct netp_if *vpn_if_at(int ifindex) { return ifindex >= 1 && ifindex <= netp_nifs ? &netp_ifs[ifindex - 1] : 0; }

/* ------------------------------------------------------------ the driver */
/* DeviOS sends a frame into the interface: the IPv4 packet in it waits for the program */
static int vpn_drv_tx(struct netp_if *n, const void *frame, int len)
{
    struct netvpn_tun *t = vpn_of(n);
    const uint8_t *f = frame;
    if (!t || len < 14 + 20 || get_be16(f + 12) != 0x0800) return 0;   /* ARP and the like mean nothing here */
    len -= 14;
    if (len > t->mtu) { n->i.tx_errors++; return 0; }
    if (t->w - t->r >= VPN_Q) { t->lost++; return 0; }
    int empty = t->w == t->r;
    uint32_t s = t->w % VPN_Q;
    memcpy(t->q[s], f + 14, (size_t)len);
    t->len[s] = (uint16_t)len;
    t->w++;
    if (empty && t->kick) t->kick(t->arg);
    return 0;
}
static int vpn_drv_rx(struct netp_if *n, uint8_t *buf, int cap) { (void)n; (void)buf; (void)cap; return 0; }   /* vpn_send gives it at once */
static int vpn_drv_ready(struct netp_if *n) { (void)n; return 0; }
static int vpn_drv_link(struct netp_if *n) { return vpn_of(n) ? NETP_LINK_UP | NETP_LINK_FD | (1000 << 8) : 0; }
static void vpn_drv_wol(struct netp_if *n) { (void)n; }
static const struct netp_drv vpn_drv = { "tun", vpn_drv_tx, vpn_drv_rx, vpn_drv_ready, vpn_drv_link, vpn_drv_wol, 0 };

/* ------------------------------------------------------------ open, close */
static int vpn_name_free(const char *name)
{
    for (int i = 0; i < netp_nifs; i++)
        if (!strcmp(netp_ifs[i].i.name, name) && (!vpn_slot[i] || vpn_of(&netp_ifs[i]))) return 0;
    return 1;
}
static struct netvpn_tun *vpn_open(const char *want, char *name, void (*kick)(void *arg), void *arg, int *err)
{
    char nm[16] = "";
    int ti = -1, k = -1;
    *err = 0;
    for (int i = 0; i < VPN_TUNS && ti < 0; i++) if (!vpn_tuns[i]) ti = i;
    if (ti < 0) { *err = -EBUSY; return 0; }
    if (!want[0] || strchr(want, '%')) {
        const char *pat = want[0] ? want : "tun%d";
        const char *pc = strchr(pat, '%');
        if (pc[1] != 'd' || strchr(pc + 1, '%') || pc - pat > 6) { *err = -EINVAL; return 0; }
        for (int u = 0; u < 10 && !nm[0]; u++) {
            ksnprintf(nm, sizeof nm, "%.*s%d", (int)(pc - pat), pat, u);
            if (!vpn_name_free(nm)) nm[0] = 0;
        }
        if (!nm[0]) { *err = -EBUSY; return 0; }
    } else {
        size_t l = strlen(want);
        if (l >= sizeof ((struct net_ifinfo *)0)->name) { *err = -EINVAL; return 0; }   /* net.h has 8 bytes for a name */
        for (size_t i = 0; i < l; i++) if (want[i] <= ' ' || want[i] == '/' || want[i] == ':') { *err = -EINVAL; return 0; }
        if (!vpn_name_free(want)) { *err = -EBUSY; return 0; }
        strlcpy(nm, want, sizeof nm);
    }
    for (int i = 0; i < netp_nifs && k < 0; i++) if (vpn_slot[i] && !vpn_of(&netp_ifs[i])) k = i;    /* a VPN's old place */
    if (k < 0 && netp_nifs >= NET_IF_MAX) { *err = -EBUSY; return 0; }
    struct netvpn_tun *t = kzalloc(sizeof *t);
    if (t) t->q = kmalloc((size_t)VPN_Q * NETVPN_MTU_MAX);
    if (!t || !t->q) { if (t) kmfree(t); *err = -ENOMEM; return 0; }
    if (k < 0) k = netp_nifs;
    struct netp_if *n = &netp_ifs[k];
    memset(n, 0, sizeof *n);
    strlcpy(n->i.name, nm, sizeof n->i.name);
    strlcpy(n->i.driver, "tun", sizeof n->i.driver);
    n->i.mac[0] = 0x02; n->i.mac[5] = (uint8_t)(k + 1);   /* a local MAC of its own: frames to it are "for us" */
    n->drv = &vpn_drv;
    n->admin_up = 1;
    n->static_cfg = 1;                       /* dv-netd and DHCP leave it alone */
    n->i.link_up = 1;
    n->link_was = 1;
    memset(&gwh[k], 0, sizeof gwh[k]);
    memset(&sw[k], 0, sizeof sw[k]);
    memset(&swa[k], 0, sizeof swa[k]);
    big_mtu[k] = 0;
    more_fn[k] = 0;
    t->n = n;
    t->k = k;
    t->mtu = NETVPN_MTU_MAX;
    t->kick = kick;
    t->arg = arg;
    vpn_slot[k] = 1;
    vpn_tuns[ti] = t;
    if (k == netp_nifs) netp_nifs++;
    strlcpy(name, nm, 16);
    klog(KLOG_INFO, "vpn: %s is there (a VPN program opened it)", nm);
    netd_if_event(n, NCI_FLAGS);
    return t;
}

static void vpn_rt_drop(int i) { if (vpn_rts[i].used) { vpn_rts[i].used = 0; vpn_nrt--; } }
static void vpn_rule_drop(int i) { if (vpn_rules[i].used) { vpn_rules[i].used = 0; vpn_nrule--; } }

/* the interface goes (close, or ip link del): its routes with it; the last one takes the whole session */
static void vpn_gone(struct netvpn_tun *t)
{
    if (t->gone) return;
    struct netp_if *n = t->n;
    int k = t->k;
    t->gone = 1;
    for (int i = 0; i < VPN_RT; i++) if (vpn_rts[i].used && vpn_rts[i].k == k) vpn_rt_drop(i);
    int left = vpn_open_count(), r = 0, u = 0;
    if (!left) {
        for (int i = 0; i < VPN_RT; i++) if (vpn_rts[i].used && vpn_rts[i].sess) { vpn_rt_drop(i); r++; }
        for (int i = 0; i < VPN_RULES; i++) if (vpn_rules[i].used && vpn_rules[i].sess) { vpn_rule_drop(i); u++; }
        if (vpn_kill) vpn_kill_until = clock_ms() + VPN_GRACE;
    }
    arp_flush_if(n);
    n->i.configured = 0;
    n->i.addr = n->i.netmask = n->i.gateway = n->i.dns[0] = n->i.dns[1] = 0;
    n->admin_up = 0;
    n->i.link_up = 0;
    n->link_was = 0;
    netd_if_event(n, NCI_FLAGS);
    while (netp_nifs > 0 && vpn_slot[netp_nifs - 1] && !vpn_of(&netp_ifs[netp_nifs - 1])) netp_nifs--;   /* the last places: gone from the list */
    klog(KLOG_INFO, "vpn: %s is gone%s", n->i.name, left ? "" : ", and with it what the VPN had set up");
    if (!left && (r || u)) klog(KLOG_INFO, "vpn: %d routes and %d rules taken back", r, u);
    if (!left && vpn_kill) klog(KLOG_INFO, "vpn: the kill switch holds until the VPN comes back or \"kill off\"");
}
static void vpn_close(struct netvpn_tun *t)
{
    vpn_gone(t);
    for (int i = 0; i < VPN_TUNS; i++) if (vpn_tuns[i] == t) vpn_tuns[i] = 0;
    kmfree(t->q);
    kmfree(t);
}

/* a packet from the program: in as from a card */
static int vpn_send(struct netvpn_tun *t, const uint8_t *ip, int len)
{
    static uint8_t vpn_rxf[14 + NETVPN_MTU_MAX];
    if (t->gone) return -EIO;
    if (!t->n->admin_up) return 0;           /* down: lost, as Linux does */
    if (len < 20 || len > t->mtu || (ip[0] >> 4) != 4) return (ip[0] >> 4) == 6 && len >= 40 ? 0 : -EINVAL;   /* IPv6: DeviOS has none, dropped */
    memcpy(vpn_rxf, t->n->i.mac, 6);
    memset(vpn_rxf + 6, 0, 6);
    put_be16(vpn_rxf + 12, 0x0800);
    memcpy(vpn_rxf + 14, ip, (size_t)len);
    netp_rx_frame(t->n, vpn_rxf, 14 + len);
    return 0;
}
static int vpn_recv(struct netvpn_tun *t, uint8_t *ip, int cap)
{
    if (t->gone) return -EIO;
    if (t->w == t->r) return 0;
    uint32_t s = t->r % VPN_Q;
    int len = t->len[s];
    if (len > cap) len = cap;                /* as Linux: the rest of a packet that does not fit is lost */
    memcpy(ip, t->q[s], (size_t)len);
    t->r++;
    return len;
}
static int vpn_waiting(const struct netvpn_tun *t) { return t->gone || t->w != t->r; }
static int vpn_state(const struct netvpn_tun *t) { return t->gone ? -EIO : t->n->admin_up ? 1 : 0; }

/* ------------------------------------------------------------ by index */
static struct netvpn_tun *vpn_at(int ifindex) { struct netp_if *n = vpn_if_at(ifindex); return n ? vpn_of(n) : 0; }
static int vpn_is_tun(int ifindex) { return vpn_at(ifindex) != 0; }
static int vpn_mtu(int ifindex)
{
    struct netp_if *n = vpn_if_at(ifindex);
    return n ? netp_mtu(n) : -ENODEV;
}
static int vpn_set_mtu(int ifindex, int mtu)
{
    struct netvpn_tun *t = vpn_at(ifindex);
    if (!t) return vpn_if_at(ifindex) ? (mtu == vpn_mtu(ifindex) ? 0 : -EOPNOTSUPP) : -ENODEV;
    if (mtu < NETVPN_MTU_MIN || mtu > NETVPN_MTU_MAX) return -EINVAL;
    t->mtu = mtu;
    return 0;
}
static int vpn_set_addr(int ifindex, uint32_t addr, int plen, uint32_t peer)
{
    struct netvpn_tun *t = vpn_at(ifindex);
    if (!t) return vpn_if_at(ifindex) ? -EOPNOTSUPP : -ENODEV;
    struct netp_if *n = t->n;
    if (plen < 0 || plen > 32) return -EINVAL;
    if (!addr) {
        n->i.configured = 0;
        n->i.addr = n->i.netmask = 0;
        vpn_peer[t->k] = 0;
    } else {
        n->i.addr = addr;
        n->i.netmask = vpn_mask(plen);
        n->i.configured = 1;
        vpn_peer[t->k] = peer != addr ? peer : 0;
    }
    netd_if_event(n, NCI_FLAGS);
    return 0;
}
static int vpn_del_link(int ifindex)
{
    struct netvpn_tun *t = vpn_at(ifindex);
    if (!t) return vpn_if_at(ifindex) ? -EOPNOTSUPP : -ENODEV;
    vpn_gone(t);
    if (t->kick) t->kick(t->arg);            /* its reader wakes and sees -EIO */
    return 0;
}

/* ------------------------------------------------------------ routes */
static int vpn_usable(int k)
{
    struct netp_if *n = &netp_ifs[k];
    if (k < 0 || k >= netp_nifs || !n->admin_up) return 0;
    return vpn_slot[k] ? vpn_of(n) != 0 : n->i.configured;
}
static int vpn_sess(void) { return vpn_open_count() > 0; }

static int vpn_route_add(const struct netvpn_route *r, int replace)
{
    int k = r->ifindex ? r->ifindex - 1 : -1, free = -1;
    if (r->plen > 32 || (r->dst & ~vpn_mask(r->plen))) return -EINVAL;
    if (k >= netp_nifs) return -ENODEV;
    if (k < 0 && r->type == 1) {             /* no device: the one whose subnet has the gateway */
        for (int i = 0; i < netp_nifs && k < 0; i++)
            if (r->gw && netp_ifs[i].i.configured && !((r->gw ^ netp_ifs[i].i.addr) & netp_ifs[i].i.netmask)) k = i;
        if (k < 0) return -ENETUNREACH;
    }
    uint32_t table = r->table ? r->table : NETVPN_MAIN;
    if (table == NETVPN_MAIN && r->type == 1) {        /* an interface's own route again (openvpn puts the default back): there */
        const struct netp_if *n = &netp_ifs[k];
        if (n->i.configured && !vpn_of(n) && ((!r->plen && r->gw && r->gw == n->i.gateway) ||
                                               (!r->gw && r->plen == vpn_plen(n->i.netmask) && r->dst == (n->i.addr & n->i.netmask))))
            return 0;
    }
    for (int i = 0; i < VPN_RT; i++) {
        struct vpn_rt *e = &vpn_rts[i];
        if (!e->used) { if (free < 0) free = i; continue; }
        if (e->table == table && e->dst == r->dst && e->plen == r->plen && e->metric == r->metric) {
            if (!replace) return -EEXIST;
            free = i;
            vpn_rt_drop(i);
            break;
        }
    }
    if (free < 0) return -ENOSPC;
    struct vpn_rt *e = &vpn_rts[free];
    memset(e, 0, sizeof *e);
    e->used = 1; e->plen = r->plen; e->type = r->type ? r->type : 1; e->proto = r->proto ? r->proto : 3;
    e->scope = r->scope; e->k = (int8_t)k; e->table = table; e->dst = r->dst; e->gw = r->gw; e->metric = r->metric;
    e->prefsrc = r->prefsrc; e->sess = (uint8_t)vpn_sess();
    vpn_nrt++;
    return 0;
}
static int vpn_route_del(const struct netvpn_route *r)
{
    uint32_t table = r->table ? r->table : NETVPN_MAIN;
    for (int i = 0; i < VPN_RT; i++) {
        struct vpn_rt *e = &vpn_rts[i];
        if (!e->used || e->table != table || e->dst != r->dst || e->plen != r->plen) continue;
        if ((r->ifindex && e->k != r->ifindex - 1) || (r->gw && e->gw != r->gw) || (r->metric && e->metric != r->metric)) continue;
        vpn_rt_drop(i);
        return 0;
    }
    if (table == NETVPN_MAIN)                /* the interfaces' own: they stay (openvpn's redirect-gateway deletes the default) */
        for (int i = 0; i < netp_nifs; i++) {
            struct netp_if *n = &netp_ifs[i];
            if (!n->i.configured) continue;
            if ((!r->plen && n->i.gateway) || (r->plen == vpn_plen(n->i.netmask) && r->dst == (n->i.addr & n->i.netmask))) return 0;
        }
    return -ESRCH;
}

/* the interfaces' own routes, in order: for each configured one its subnet (or its peer), then its default */
static int vpn_own_route(int i, struct netvpn_route *o)
{
    for (int k = 0; k < netp_nifs; k++) {
        struct netp_if *n = &netp_ifs[k];
        if (!n->i.configured || !n->admin_up) continue;
        int peer = vpn_slot[k] && vpn_peer[k];
        if (n->i.netmask != 0xFFFFFFFFu || peer) {
            if (!i--) {
                memset(o, 0, sizeof *o);
                o->table = NETVPN_MAIN; o->ifindex = k + 1; o->type = 1; o->proto = 2; o->scope = 253; o->own = 1;
                o->dst = peer ? vpn_peer[k] : n->i.addr & n->i.netmask;
                o->plen = (uint8_t)(peer ? 32 : vpn_plen(n->i.netmask));
                o->prefsrc = n->i.addr;
                o->metric = vpn_slot[k] ? 0 : 100u + (uint32_t)k;
                return 0;
            }
        }
        if (n->i.gateway) {
            if (!i--) {
                memset(o, 0, sizeof *o);
                o->table = NETVPN_MAIN; o->ifindex = k + 1; o->type = 1; o->proto = n->static_cfg ? 4 : 16; o->own = 1;
                o->gw = n->i.gateway; o->prefsrc = n->i.addr;
                o->metric = 100u + (uint32_t)k;
                return 0;
            }
        }
    }
    return -ENOENT;
}
static int vpn_route_get(int i, struct netvpn_route *o)
{
    int own = 0;
    while (!vpn_own_route(own, o)) { if (own == i) return 0; own++; }
    i -= own;
    for (int j = 0; j < VPN_RT; j++) {
        struct vpn_rt *e = &vpn_rts[j];
        if (!e->used || i--) continue;
        memset(o, 0, sizeof *o);
        o->table = e->table; o->dst = e->dst; o->gw = e->gw; o->metric = e->metric; o->prefsrc = e->prefsrc;
        o->ifindex = e->k >= 0 ? e->k + 1 : 0; o->plen = e->plen; o->type = e->type; o->proto = e->proto; o->scope = e->scope;
        return 0;
    }
    return -ENOENT;
}

/* the best route of one table for dst: 1 and *pn, *hop, *src, *plen; 0 none; -1 the table says no (blackhole ...);
 * 2: a throw route (go on to the next rule).  supp: suppress_prefixlength, -1 none */
static int vpn_table(uint32_t table, uint32_t dst, int supp, struct netp_if **pn, uint32_t *hop, uint32_t *src)
{
    struct vpn_rt *best = 0;
    for (int i = 0; i < VPN_RT; i++) {
        struct vpn_rt *e = &vpn_rts[i];
        if (!e->used || e->table != table || ((dst ^ e->dst) & vpn_mask(e->plen))) continue;
        if (e->type == 1 && (e->k < 0 || !vpn_usable(e->k))) continue;
        if (!best || e->plen > best->plen || (e->plen == best->plen && e->metric < best->metric)) best = e;
    }
    int mplen = -1;
    struct netp_if *mn = 0;
    uint32_t mhop = 0, msrc = 0;
    if (table == NETVPN_MAIN && !netp_route_main(dst, &mn, &mhop, &msrc)) {
        mplen = mhop == dst ? vpn_plen(mn->i.netmask) : 0;
    }
    for (int k = 0; table == NETVPN_MAIN && k < netp_nifs; k++)         /* a point-to-point VPN interface's other end */
        if (vpn_slot[k] && vpn_peer[k] == dst && dst && vpn_usable(k)) {
            mplen = 32; mn = &netp_ifs[k]; mhop = dst; msrc = mn->i.addr;
        }
    if (best && (best->plen > mplen || (best->plen == mplen && best->metric < 100))) {
        if (supp >= 0 && best->plen <= supp) return 0;
        if (best->type == 9) return 2;
        if (best->type != 1) return -1;
        struct netp_if *n = &netp_ifs[best->k];
        *pn = n;
        *hop = vpn_is_if(n) || !best->gw ? dst : best->gw;
        *src = best->prefsrc ? best->prefsrc : n->i.addr;
        return 1;
    }
    if (mplen < 0 || (supp >= 0 && mplen <= supp)) return 0;
    *pn = mn; *hop = mhop; *src = msrc;
    return 1;
}

static int vpn_rule_matches(const struct vpn_rule *u, uint32_t mark)
{
    int m = !u->has_mark || (mark & u->mask) == u->mark;
    return u->invert ? !m : m;
}
/* the fixed rules: 0 local, 32766 main, 32767 default */
static const struct vpn_rule vpn_fixed[3] = {
    { 1, 0, 1, 0, 0, -1, 0, 255, 0, 0 }, { 1, 0, 1, 0, 0, -1, 32766, NETVPN_MAIN, 0, 0 }, { 1, 0, 1, 0, 0, -1, 32767, 253, 0, 0 },
};
/* all rules by priority (a fixed one before an added one of the same priority) into s; the count */
static int vpn_rule_order(const struct vpn_rule **s)
{
    int n = 0;
    for (int f = 0; f < 3; f++) s[n++] = &vpn_fixed[f];
    for (int j = 0; j < VPN_RULES; j++) if (vpn_rules[j].used) s[n++] = &vpn_rules[j];
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && s[j]->prio < s[j - 1]->prio; j--) { const struct vpn_rule *x = s[j]; s[j] = s[j - 1]; s[j - 1] = x; }
    return n;
}
/* dst is left out of the VPN (the list `direct`).  A card's own network needs nothing here: its route is the
 * longest there is (wg-quick's suppress_prefixlength 0, openvpn's def1), and the kill switch lets it out with `lan` */
static int vpn_is_direct(uint32_t dst)
{
    if ((dst >> 28) == 0xE || dst == 0xFFFFFFFFu) return 1;            /* multicast and broadcast: the LAN's (SSDP, mDNS) */
    for (int i = 0; i < vpn_ndirect; i++) if (!((dst ^ vpn_direct[i].a) & vpn_direct[i].m)) return 1;
    return 0;
}
/* the routing with rules: 0, -ENETUNREACH, or 1: no rule and no added route counts, the old way decides */
static int vpn_route(uint32_t dst, uint32_t mark, struct netp_if **pn, uint32_t *hop, uint32_t *src)
{
    if (!vpn_nrt && !vpn_nrule) return 1;
    if (vpn_open_count() && vpn_is_direct(dst)) {            /* by the card, whatever the VPN's rules say */
        vpn_no_tun = 1;
        int rc = netp_route_main(dst, pn, hop, src);
        vpn_no_tun = 0;
        if (!rc) vpn_direct_out++;
        return rc;
    }
    const struct vpn_rule *s[VPN_RULES + 3];
    int n = vpn_rule_order(s);
    for (int i = 0; i < n; i++) {
        const struct vpn_rule *u = s[i];
        if (u->table == 255 || u->table == 253 || !vpn_rule_matches(u, mark)) continue;   /* local and default: nothing in them here */
        if (u->action != 1) {
            if (u->action >= 6 && u->action <= 8) return -ENETUNREACH;
            continue;
        }
        int rc = vpn_table(u->table, dst, u->suppress, pn, hop, src);
        if (rc == 1) return 0;
        if (rc < 0) return -ENETUNREACH;
    }
    return -ENETUNREACH;
}
static int vpn_route_lookup(uint32_t dst, uint32_t mark, struct netvpn_route *o)
{
    struct netp_if *n;
    uint32_t hop, src;
    uint32_t om = vpn_mark_now;
    vpn_mark_now = mark;
    int rc = netp_route(dst, &n, &hop, &src);
    vpn_mark_now = om;
    if (rc) return rc;
    memset(o, 0, sizeof *o);
    o->table = NETVPN_MAIN; o->dst = dst; o->plen = 32; o->ifindex = (int)(n - netp_ifs) + 1; o->type = 1;
    o->gw = hop != dst ? hop : 0; o->prefsrc = src;
    return 0;
}

/* ------------------------------------------------------------ rules */
static int vpn_rule_add(const struct netvpn_rule *r)
{
    int free = -1;
    uint32_t prio = r->prio;
    if (!prio) {                             /* as Linux: just before the first rule after 0 */
        prio = 32766;
        for (int i = 0; i < VPN_RULES; i++) if (vpn_rules[i].used && vpn_rules[i].prio && vpn_rules[i].prio < prio) prio = vpn_rules[i].prio;
        prio--;
    }
    for (int i = 0; i < VPN_RULES && free < 0; i++) if (!vpn_rules[i].used) free = i;
    if (free < 0) return -ENOSPC;
    if (r->action == 1 && !r->table) return -EINVAL;
    struct vpn_rule *e = &vpn_rules[free];
    memset(e, 0, sizeof *e);
    e->used = 1; e->prio = prio; e->table = r->table; e->mark = r->mark; e->mask = r->has_mark ? (r->mask ? r->mask : 0xFFFFFFFFu) : 0;
    e->has_mark = r->has_mark; e->invert = r->invert; e->action = r->action ? r->action : 1; e->suppress = r->suppress;
    e->sess = (uint8_t)vpn_sess();
    vpn_nrule++;
    return 0;
}
static int vpn_rule_del(const struct netvpn_rule *r, int has_prio, int has_table)
{
    for (int i = 0; i < VPN_RULES; i++) {
        struct vpn_rule *e = &vpn_rules[i];
        if (!e->used || (has_prio && e->prio != r->prio) || (has_table && e->table != r->table)) continue;
        if (r->has_mark && (!e->has_mark || e->mark != r->mark)) continue;
        if (r->suppress >= 0 && e->suppress != r->suppress) continue;
        if (r->invert && !e->invert) continue;
        vpn_rule_drop(i);
        return 0;
    }
    return -ENOENT;
}
static int vpn_rule_get(int i, struct netvpn_rule *o)
{
    const struct vpn_rule *s[VPN_RULES + 3];
    int n = vpn_rule_order(s);
    if (i < 0 || i >= n) return -ENOENT;
    const struct vpn_rule *u = s[i];
    memset(o, 0, sizeof *o);
    o->prio = u->prio; o->table = u->table; o->mark = u->mark; o->mask = u->mask; o->suppress = u->suppress;
    o->invert = u->invert; o->action = u->action; o->has_mark = u->has_mark;
    o->own = u >= &vpn_fixed[0] && u < &vpn_fixed[3];
    return 0;
}

/* ------------------------------------------------------------ the kill switch */
static int vpn_private(uint32_t a)
{
    return (a >> 24) == 10 || (a >> 20) == 0xAC1 || (a >> 16) == 0xC0A8 || (a >> 16) == 0xA9FE || (a >> 28) == 0xE;
}
/* netp_tx: 1 = this frame must not leave by card n */
static int vpn_blocks(struct netp_if *n, const uint8_t *f, int len)
{
    if (!vpn_kill || vpn_slot[n - netp_ifs] || len < 14) return 0;
    int type = get_be16(f + 12);
    if (type == 0x0806) return 0;                         /* ARP */
    if (type != 0x0800 || len < 34) { vpn_kill_drops++; return 1; }
    const uint8_t *ip = f + 14;
    uint32_t dst = get_be32(ip + 16);
    int ihl = (ip[0] & 15) * 4;
    if (ip[9] == 17 && len >= 14 + ihl + 4 && get_be16(ip + ihl) == 68 && get_be16(ip + ihl + 2) == 67) return 0;   /* DHCP */
    if (vpn_mark_now) return 0;                           /* the VPN program's own socket */
    for (int i = 0; i < vpn_nallow; i++) if (!((dst ^ vpn_allow[i].a) & vpn_allow[i].m)) return 0;
    if (vpn_is_direct(dst)) return 0;                     /* left out of the VPN (the list `direct`) */
    if (vpn_kill_lan && (vpn_private(dst) || dst == 0xFFFFFFFFu || (n->i.configured && !((dst ^ n->i.addr) & n->i.netmask)))) return 0;
    vpn_kill_drops++;
    return 1;
}
static int vpn_kill_on(void) { return vpn_kill; }
static void vpn_tick(uint64_t now)                         /* net_poll, twice a second */
{
    if (!vpn_kill) return;
    if (vpn_open_count()) { vpn_kill_until = 0; return; }
    if (!vpn_kill_until) vpn_kill_until = now + VPN_GRACE;
    if (now >= vpn_kill_until) {                            /* security fix: it holds; it only says so, once (~0 never comes) */
        vpn_kill_until = ~0ull;
        klog(KLOG_WARN, "vpn: no VPN for %d s: the kill switch still holds (%llu packets held back); \"kill off\" in /proc/vpn lets go",
             VPN_GRACE / 1000, (unsigned long long)vpn_kill_drops);
    }
}

/* ------------------------------------------------------------ /proc/vpn */
static void vpn_ip(char *b, uint32_t a) { net_format_ip(a, b, 16); }
static void vpn_text(struct ptext *t)
{
    char a[16], g[16];
    for (int i = 0; i < VPN_TUNS; i++) {
        struct netvpn_tun *v = vpn_tuns[i];
        if (!v || v->gone) continue;
        struct netp_if *n = v->n;
        vpn_ip(a, n->i.addr);
        ptext_printf(t, "tun %s %s/%d mtu %d %s in %llu out %llu lost %llu", n->i.name, a, vpn_plen(n->i.netmask), v->mtu,
                     n->admin_up ? "up" : "down", (unsigned long long)n->i.rx_packets, (unsigned long long)n->i.tx_packets,
                     (unsigned long long)v->lost);
        for (int j = 0; j < 2; j++) if (n->i.dns[j]) { vpn_ip(a, n->i.dns[j]); ptext_printf(t, " dns %s", a); }
        ptext_printf(t, "\n");
    }
    for (int i = 0; i < VPN_RULES; i++) {
        struct vpn_rule *e = &vpn_rules[i];
        if (!e->used) continue;
        ptext_printf(t, "rule %u %s", e->prio, e->invert ? "not " : "");
        if (e->has_mark) ptext_printf(t, "fwmark 0x%x/0x%x ", e->mark, e->mask);
        ptext_printf(t, "table %u", e->table);
        if (e->suppress >= 0) ptext_printf(t, " suppress_prefixlength %d", e->suppress);
        ptext_printf(t, "%s\n", e->sess ? " (vpn)" : "");
    }
    for (int i = 0; i < VPN_RT; i++) {
        struct vpn_rt *e = &vpn_rts[i];
        if (!e->used) continue;
        vpn_ip(a, e->dst);
        vpn_ip(g, e->gw);
        ptext_printf(t, "route %s/%d table %u type %d dev %s%s%s metric %u%s\n", a, e->plen, e->table, e->type,
                     e->k >= 0 ? netp_ifs[e->k].i.name : "-", e->gw ? " via " : "", e->gw ? g : "", e->metric, e->sess ? " (vpn)" : "");
    }
    ptext_printf(t, "direct");
    for (int i = 0; i < vpn_ndirect; i++) { vpn_ip(a, vpn_direct[i].a); ptext_printf(t, " %s/%d", a, vpn_plen(vpn_direct[i].m)); }
    ptext_printf(t, " past the VPN %llu\n", (unsigned long long)vpn_direct_out);
    ptext_printf(t, "kill %s", vpn_kill ? "on" : "off");
    if (vpn_kill) {
        ptext_printf(t, "%s", vpn_kill_lan ? " lan" : "");
        for (int i = 0; i < vpn_nallow; i++) { vpn_ip(a, vpn_allow[i].a); ptext_printf(t, " %s/%d", a, vpn_plen(vpn_allow[i].m)); }
        if (vpn_kill_until) ptext_printf(t, " (no VPN: it holds until a VPN comes back or \"kill off\")");
        ptext_printf(t, " held %llu", (unsigned long long)vpn_kill_drops);
    }
    ptext_printf(t, "\n");
}
static int vpn_parse_net(const char *s, uint32_t *a, uint32_t *m)
{
    char b[24];
    strlcpy(b, s, sizeof b);
    char *sl = strchr(b, '/');
    int plen = 32;
    if (sl) { *sl = 0; plen = (int)kstrtol(sl + 1, 0, 10); if (plen < 0 || plen > 32) return -EINVAL; }
    if (net_parse_ip(b, a)) return -EINVAL;
    *m = vpn_mask(plen);
    *a &= *m;
    return 0;
}
static int vpn_cmd(struct ptext *t, char *line)
{
    char *w[VPN_DIRECT + 4];
    int nw = ptext_words(line, w, VPN_DIRECT + 4);
    (void)t;
    if (nw >= 2 && !strcmp(w[0], "direct")) {                /* direct set|add A[/BITS] ..., direct clear */
        int add = !strcmp(w[1], "add");
        if (!strcmp(w[1], "clear")) { vpn_ndirect = 0; return 0; }
        if (!add && strcmp(w[1], "set")) return -EINVAL;
        uint32_t aa[VPN_DIRECT], mm[VPN_DIRECT];
        int na = 0, have = add ? vpn_ndirect : 0;
        for (int i = 2; i < nw; i++) {
            if (have + na >= VPN_DIRECT) return -ENOSPC;
            if (vpn_parse_net(w[i], &aa[na], &mm[na])) return -EINVAL;
            if (!mm[na]) return -EINVAL;                      /* 0.0.0.0/0 would leave the whole internet out */
            na++;
        }
        for (int i = 0; i < na; i++) { vpn_direct[have + i].a = aa[i]; vpn_direct[have + i].m = mm[i]; }
        vpn_ndirect = have + na;
        return 0;
    }
    if (nw >= 2 && !strcmp(w[0], "kill")) {
        if (!strcmp(w[1], "off")) {
            if (vpn_kill) klog(KLOG_INFO, "vpn: the kill switch is off (%llu packets were held back)", (unsigned long long)vpn_kill_drops);
            vpn_kill = 0; vpn_kill_until = 0;
            return 0;
        }
        if (strcmp(w[1], "on")) return -EINVAL;
        int lan = 0, na = 0;
        uint32_t aa[VPN_ALLOW], mm[VPN_ALLOW];
        for (int i = 2; i < nw; i++) {
            if (!strcmp(w[i], "lan")) { lan = 1; continue; }
            if (na >= VPN_ALLOW || vpn_parse_net(w[i], &aa[na], &mm[na])) return -EINVAL;
            na++;
        }
        for (int i = 0; i < na; i++) { vpn_allow[i].a = aa[i]; vpn_allow[i].m = mm[i]; }
        vpn_nallow = na;
        if (!vpn_kill) vpn_kill_drops = 0;
        vpn_kill_lan = (uint8_t)lan;
        vpn_kill_until = vpn_open_count() ? 0 : clock_ms() + VPN_GRACE;
        if (!vpn_kill) klog(KLOG_INFO, "vpn: the kill switch is on (%d addresses let through%s)", na, lan ? ", and the local networks" : "");
        vpn_kill = 1;
        return 0;
    }
    if (nw >= 3 && !strcmp(w[0], "dns")) {
        struct netp_if *n = 0;
        for (int i = 0; i < netp_nifs && !n; i++) if (!strcmp(netp_ifs[i].i.name, w[1]) && vpn_is_if(&netp_ifs[i])) n = &netp_ifs[i];
        if (!n) return -ENODEV;
        uint32_t d[2] = { 0, 0 };
        if (strcmp(w[2], "-")) {
            if (net_parse_ip(w[2], &d[0]) || (nw > 3 && net_parse_ip(w[3], &d[1]))) return -EINVAL;
        }
        int was = n->i.dns[0] != 0;
        n->i.dns[0] = d[0]; n->i.dns[1] = d[1];
        netd_if_event(n, NCI_FLAGS);
        if (was != (d[0] != 0)) klog(KLOG_INFO, "vpn: name servers %s %s", d[0] ? "through" : "no longer through", n->i.name);
        return 0;
    }
    return -EINVAL;
}
static struct ptext_file vpn_file;

/* net_ip.c's neighbour table for linux.ko's /proc/net/arp */
static int vpn_arp_get(int i, uint32_t *ip, uint8_t mac[6], int *ifindex, int *complete)
{
    for (unsigned k = 0; k < KARRAY_SIZE(arp); k++) {
        if (arp[k].state == A_FREE || !arp[k].n || i--) continue;
        *ip = arp[k].ip;
        memcpy(mac, arp[k].mac, 6);
        *ifindex = (int)(arp[k].n - netp_ifs) + 1;
        *complete = arp[k].state == A_OK;
        return 0;
    }
    return -ENOENT;
}

static void vpn_sock_mark(int ns, uint32_t mark);          /* net_sock.c */

const struct netvpn_ops netp_vpn_ops = {
    NETVPN_VERSION, sizeof(struct netvpn_ops),
    vpn_open, vpn_close, vpn_send, vpn_recv, vpn_waiting, vpn_state,
    vpn_is_tun, vpn_mtu, vpn_set_mtu, vpn_set_addr, vpn_del_link,
    vpn_route_add, vpn_route_del, vpn_route_get, vpn_route_lookup, vpn_rule_add, vpn_rule_del, vpn_rule_get,
    vpn_sock_mark, vpn_kill_on,
    vpn_arp_get,
};

/* net_mod.c's init, at every start */
NL_PT_TEXT(vpn_text, vpn_text_nl) NL_PT_CMD(vpn_cmd, vpn_cmd_nl)     /* smp-net: with the network's lock (net_lock.c) */
static void vpn_init(struct module *self)
{
    vpn_file.path = NETVPN_STATUS;
    vpn_file.text = vpn_text_nl;
    vpn_file.cmd = vpn_cmd_nl;
    ptext_add(&vpn_file, self);
}
