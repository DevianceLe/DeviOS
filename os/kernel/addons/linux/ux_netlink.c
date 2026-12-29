/* ux_netlink.c -- windscribe: AF_NETLINK sockets for Linux programs (part of linux.ko, linux_mod.c includes it).
 *
 * NETLINK_ROUTE, what `ip` (iproute2), openvpn, wireguard-go, wg-quick, Windscribe's helper, Go's net package and
 * Chromium use: the interfaces (RTM_GETLINK, NEWLINK/SETLINK: up, down, MTU; DELLINK of a VPN interface), their
 * addresses (GETADDR; NEWADDR/DELADDR on a VPN interface), routes (GETROUTE dump and "ip route get", NEWROUTE,
 * DELROUTE, with tables) and rules (GETRULE, NEWRULE, DELRULE: priority, table, fwmark, suppress_prefixlength).  The
 * routing itself is net.ko's (netvpn.h, addons/net/net_vpn.c).  IPv6 requests that change something answer 0 and do
 * nothing (DeviOS has no IPv6, so nothing can leak by it); IPv6 dumps are empty.  Changes go to the listeners of the
 * groups RTMGRP_LINK, RTMGRP_IPV4_IFADDR and RTMGRP_IPV4_ROUTE as Linux sends them.
 * NETLINK_NETFILTER, only the question nftables' library asks first: "is this chain there" (NFT_MSG_GETCHAIN): the
 * table "windscribe" with the chain "output" is there while net.ko's kill switch holds (Windscribe's helper asks it).
 * Other kinds of netlink: EAFNOSUPPORT as before.
 *
 * the loopback "lo" (number NL_LO_INDEX, the cards are numbered
 * from 1 as SIOCGIFINDEX does) with 127.0.0.1/8 and ::1 in the dumps, and the default routes from the cards' gateways when net.ko has no
 * VPN table (an older net.ko): .NET's interface list (Jellyfin) and musl's getifaddrs/if_nameindex need no more than the dumps.
 *
 * A program behind the fence gets EAFNOSUPPORT as before: it neither learns the interfaces nor changes them.
 * Replies are datagrams of at most NL_DGRAM bytes (Go reads a page at a time); a dump ends with NLMSG_DONE. */

#define NL_DGRAM  3584
#define NL_QMAX   (256u * 1024)
#define NLMSG_NOOP  1
#define NLMSG_ERROR 2
#define NLMSG_DONE  3
#define NLF_REQUEST 0x1
#define NLF_MULTI   0x2
#define NLF_ACK     0x4
#define NLF_DUMP    0x300
#define NLF_REPLACE 0x100
#define NLF_EXCL    0x200
#define NLF_CREATE  0x400
#define NL_IFF_UP        0x1
#define NL_IFF_BROADCAST 0x2
#define NL_IFF_P2P       0x10
#define NL_IFF_RUNNING   0x40
#define NL_IFF_NOARP     0x80
#define NL_IFF_MULTICAST 0x1000
#define NL_IFF_LOWER_UP  0x10000

struct nlq { struct nlq *next; uint32_t len; uint8_t d[]; };
struct nlsock {
    int proto;
    uint32_t pid, groups, dpid, dgroups;          /* ours; the peer connect() named */
    struct nlq *q, *qt;
    uint32_t qbytes, seq_in, rcvbuf;
    struct waitq wq;
    struct nlsock *next;
};
static struct nlsock *nl_all;
static uint32_t nl_next_pid = 0x7FFF0000u;
const struct kobj_ops nl_ops;

/* ------------------------------------------------------------ the queue */
static void nl_enqueue(struct nlsock *s, const uint8_t *d, uint32_t len)
{
    if (!len || s->qbytes + len > NL_QMAX) return;          /* as Linux: a full receive queue loses it (ENOBUFS there) */
    struct nlq *m = kmalloc(sizeof *m + len);
    if (!m) return;
    m->next = 0;
    m->len = len;
    memcpy(m->d, d, len);
    if (s->qt) s->qt->next = m; else s->q = m;
    s->qt = m;
    s->qbytes += len;
    s->seq_in++;
    waitq_wake_all(&s->wq);
    kpoll_kick_obj(s);
}

/* a reply being built: messages into datagrams */
struct nlout { struct nlsock *to; uint32_t group; uint32_t len, msg; uint8_t b[NL_DGRAM + 512]; };
static void nlo_deliver(struct nlout *o)
{
    if (!o->len) return;
    if (o->to) nl_enqueue(o->to, o->b, o->len);
    else for (struct nlsock *s = nl_all; s; s = s->next)
        if (s->proto == 0 && (s->groups & o->group)) nl_enqueue(s, o->b, o->len);
    o->len = 0;
}
static uint8_t *nlo_begin(struct nlout *o, uint16_t type, uint16_t flags, uint32_t seq, const void *hdr, uint32_t hl)
{
    if (o->len > NL_DGRAM - 512) nlo_deliver(o);
    o->msg = o->len;
    uint8_t *h = o->b + o->len;
    put_le32(h, 16 + hl); put_le16(h + 4, type); put_le16(h + 6, flags); put_le32(h + 8, seq);
    put_le32(h + 12, o->to ? o->to->pid : 0);
    memcpy(h + 16, hdr, hl);
    o->len += (16 + hl + 3) & ~3u;
    return h;
}
static void nlo_attr(struct nlout *o, uint16_t type, const void *d, uint32_t n)
{
    if (o->len + 4 + n + 3 > sizeof o->b) return;
    uint8_t *a = o->b + o->len;
    put_le16(a, (uint16_t)(4 + n)); put_le16(a + 2, type);
    memcpy(a + 4, d, n);
    memset(a + 4 + n, 0, ((4 + n + 3) & ~3u) - (4 + n));
    o->len += (4 + n + 3) & ~3u;
    put_le32(o->b + o->msg, o->len - o->msg);
}
static void nlo_u32(struct nlout *o, uint16_t type, uint32_t v) { nlo_attr(o, type, &v, 4); }
static void nlo_u8(struct nlout *o, uint16_t type, uint8_t v) { nlo_attr(o, type, &v, 1); }
static void nlo_ip(struct nlout *o, uint16_t type, uint32_t ip) { uint8_t b[4]; put_be32(b, ip); nlo_attr(o, type, b, 4); }
static void nlo_str(struct nlout *o, uint16_t type, const char *s) { nlo_attr(o, type, s, (uint32_t)strlen(s) + 1); }
static void nlo_done(struct nlout *o, uint32_t seq)
{
    uint32_t z = 0;
    nlo_begin(o, NLMSG_DONE, NLF_MULTI, seq, &z, 4);
    nlo_deliver(o);
}
static void nlo_error(struct nlout *o, int err, const uint8_t *req)
{
    uint8_t e[20];
    put_le32(e, (uint32_t)err);
    memcpy(e + 4, req, 16);
    nlo_begin(o, NLMSG_ERROR, 0x100, get_le32(req + 8), e, 20);   /* NLM_F_CAPPED: the request's header, not its payload */
    put_le32(o->b + o->msg + 12, o->to ? o->to->pid : 0);
}

/* the attributes after a fixed header: tb[type] points at the data (len in tl[type]) */
#define NL_TB 32
static void nl_attrs(const uint8_t *p, int len, const uint8_t **tb, int *tl)
{
    for (int i = 0; i < NL_TB; i++) { tb[i] = 0; tl[i] = 0; }
    while (len >= 4) {
        int al = get_le16(p), ty = get_le16(p + 2) & 0x3FFF;
        if (al < 4 || al > len) break;
        if (ty < NL_TB) { tb[ty] = p + 4; tl[ty] = al - 4; }
        al = (al + 3) & ~3;
        p += al;
        len -= al;
    }
}
static uint32_t nl_u32(const uint8_t *a, int l) { return a && l >= 4 ? get_le32(a) : 0; }
static uint32_t nl_ipa(const uint8_t *a, int l) { return a && l >= 4 ? get_be32(a) : 0; }

/* ------------------------------------------------------------ route: interfaces */
static int nl_if_by_name(const uint8_t *a, int l)
{
    char name[17];
    if (!a || l < 1) return -1;
    int n = l < 16 ? l : 16;
    memcpy(name, a, (size_t)n);
    name[n] = 0;
    struct net_ifinfo f;
    for (int i = 0; i < net_if_count(); i++) if (!net_if_info(i, &f) && !strcmp(f.name, name)) return i;
    return -1;
}
/* constants at file level with names of their own: a static local renumbers linux.c's (name.N), which then lose their data
 * in a live update of linux.ko */
static const uint8_t nl_bcast_mac[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t nl_lo6[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
static void nl_link(struct nlout *o, int i, uint16_t type, uint16_t flags, uint32_t seq)
{
    struct net_ifinfo f;
    if (net_if_info(i, &f)) return;
    const struct netvpn_ops *v = vpn_ops();
    int tun = v && v->is_tun(i + 1), up = net_if_admin(i), run = up && f.link_up;
    uint8_t h[16];
    uint32_t fl = (up ? NL_IFF_UP : 0) | (run ? NL_IFF_RUNNING | NL_IFF_LOWER_UP : 0) | NL_IFF_MULTICAST |
                  (tun ? NL_IFF_P2P | NL_IFF_NOARP : NL_IFF_BROADCAST);
    memset(h, 0, sizeof h);
    put_le16(h + 2, tun ? 0xFFFE : 1);                 /* ARPHRD_NONE, ARPHRD_ETHER */
    put_le32(h + 4, (uint32_t)(i + 1));
    put_le32(h + 8, fl);
    nlo_begin(o, type, flags, seq, h, 16);
    nlo_str(o, 3, f.name);                              /* IFLA_IFNAME */
    nlo_u32(o, 13, tun ? 500 : 1000);                   /* IFLA_TXQLEN */
    nlo_u8(o, 16, run ? 6 : 2);                         /* IFLA_OPERSTATE: up, down */
    nlo_u8(o, 17, 0);                                   /* IFLA_LINKMODE */
    nlo_u32(o, 4, v ? (uint32_t)v->mtu(i + 1) : 1500);  /* IFLA_MTU */
    nlo_u32(o, 50, 68);                                 /* IFLA_MIN_MTU */
    nlo_u32(o, 51, tun ? NETVPN_MTU_MAX : 9000);        /* IFLA_MAX_MTU */
    nlo_u32(o, 27, 0);                                  /* IFLA_GROUP */
    nlo_u32(o, 30, 0);                                  /* IFLA_PROMISCUITY */
    nlo_u32(o, 31, 1);                                  /* IFLA_NUM_TX_QUEUES */
    nlo_u32(o, 32, 1);                                  /* IFLA_NUM_RX_QUEUES */
    nlo_u8(o, 33, (uint8_t)run);                        /* IFLA_CARRIER */
    nlo_str(o, 6, tun ? "noqueue" : "fq_codel");        /* IFLA_QDISC */
    if (!tun) {
        nlo_attr(o, 1, f.mac, 6);                       /* IFLA_ADDRESS */
        nlo_attr(o, 2, nl_bcast_mac, 6);                /* IFLA_BROADCAST */
    }
    uint64_t st[24];
    memset(st, 0, sizeof st);
    st[0] = f.rx_packets; st[1] = f.tx_packets; st[2] = f.rx_bytes; st[3] = f.tx_bytes; st[5] = f.tx_errors; st[6] = f.rx_dropped;
    nlo_attr(o, 23, st, sizeof st);                     /* IFLA_STATS64 */
}
static void nl_addr(struct nlout *o, int i, uint16_t type, uint16_t flags, uint32_t seq)
{
    struct net_ifinfo f;
    if (net_if_info(i, &f) || !f.configured) return;
    int tun = vpn_tun_if(i), plen = mask_bits(f.netmask);
    uint8_t h[8] = { 2, (uint8_t)plen, 0x80, 0, 0, 0, 0, 0 };         /* AF_INET, IFA_F_PERMANENT, scope universe */
    put_le32(h + 4, (uint32_t)(i + 1));
    nlo_begin(o, type, flags, seq, h, 8);
    nlo_ip(o, 1, f.addr);                               /* IFA_ADDRESS */
    nlo_ip(o, 2, f.addr);                               /* IFA_LOCAL */
    if (!tun && plen < 31) nlo_ip(o, 4, f.addr | ~f.netmask);           /* IFA_BROADCAST */
    nlo_str(o, 3, f.name);                              /* IFA_LABEL */
    nlo_u32(o, 8, 0x80);                                /* IFA_FLAGS */
    uint32_t ci[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0 };
    if (f.lease_left_s && !tun) ci[0] = ci[1] = f.lease_left_s;
    nlo_attr(o, 6, ci, 16);                             /* IFA_CACHEINFO */
}
/* the loopback, as Linux shows it (jellyfin's 0351d56f) */
#define NL_LO_INDEX 127
static void nl_lo_link(struct nlout *o, uint16_t type, uint16_t flags, uint32_t seq)
{
    uint8_t h[16];
    memset(h, 0, sizeof h);
    put_le16(h + 2, 772);                               /* ARPHRD_LOOPBACK */
    put_le32(h + 4, NL_LO_INDEX);
    put_le32(h + 8, NL_IFF_UP | 0x8 | NL_IFF_RUNNING | NL_IFF_LOWER_UP);   /* IFF_LOOPBACK */
    nlo_begin(o, type, flags, seq, h, 16);
    nlo_str(o, 3, "lo");                                /* IFLA_IFNAME */
    nlo_u32(o, 13, 1000);                               /* IFLA_TXQLEN */
    nlo_u8(o, 16, 0);                                   /* IFLA_OPERSTATE: unknown, as Linux's lo */
    nlo_u32(o, 4, 65536);                               /* IFLA_MTU */
    nlo_u8(o, 33, 1);                                   /* IFLA_CARRIER */
    nlo_str(o, 6, "noqueue");                           /* IFLA_QDISC */
}
static void nl_lo_addr(struct nlout *o, int family, uint32_t seq)
{
    if (family == 0 || family == 2) {
        uint8_t h[8] = { 2, 8, 0x80, 254, 0, 0, 0, 0 };   /* AF_INET /8, IFA_F_PERMANENT, RT_SCOPE_HOST */
        put_le32(h + 4, NL_LO_INDEX);
        nlo_begin(o, 20, NLF_MULTI, seq, h, 8);
        nlo_ip(o, 1, 0x7F000001u);                      /* IFA_ADDRESS */
        nlo_ip(o, 2, 0x7F000001u);                      /* IFA_LOCAL */
        nlo_str(o, 3, "lo");                            /* IFA_LABEL */
    }
    if (family == 0 || family == 10) {                  /* ::1, the one IPv6 address there is */
        uint8_t h[8] = { 10, 128, 0x80, 254, 0, 0, 0, 0 };
        put_le32(h + 4, NL_LO_INDEX);
        nlo_begin(o, 20, NLF_MULTI, seq, h, 8);
        nlo_attr(o, 1, nl_lo6, 16);                        /* IFA_ADDRESS */
    }
}
/* with no VPN table in net.ko, the dump of the routes is the cards' default routes (jellyfin's 0351d56f) */
static void nl_plain_routes(struct nlout *o, uint32_t seq)
{
    struct net_ifinfo f;
    for (int i = 0; i < net_if_count(); i++) {
        if (net_if_info(i, &f) || !f.configured || !f.gateway) continue;
        uint8_t h[12] = { 2, 0, 0, 0, 254, 3, 0, 1, 0, 0, 0, 0 };   /* main table, RTPROT_BOOT, scope universe, unicast */
        nlo_begin(o, 24, NLF_MULTI, seq, h, 12);
        nlo_u32(o, 15, 254);                            /* RTA_TABLE */
        nlo_ip(o, 5, f.gateway);                        /* RTA_GATEWAY */
        nlo_u32(o, 4, (uint32_t)(i + 1));               /* RTA_OIF */
    }
}

static void nl_route_msg(struct nlout *o, const struct netvpn_route *r, uint16_t type, uint16_t flags, uint32_t seq, int cloned)
{
    uint8_t h[12] = { 2, r->plen, 0, 0, (uint8_t)(r->table < 256 ? r->table : 252), r->proto, r->scope, r->type, 0, 0, 0, 0 };
    if (cloned) h[9] = 0x02;                            /* RTM_F_CLONED (0x200) */
    nlo_begin(o, type, flags, seq, h, 12);
    nlo_u32(o, 15, r->table);                           /* RTA_TABLE */
    if (r->plen || cloned) nlo_ip(o, 1, r->dst);        /* RTA_DST */
    if (r->metric) nlo_u32(o, 6, r->metric);            /* RTA_PRIORITY */
    if (r->gw) nlo_ip(o, 5, r->gw);                     /* RTA_GATEWAY */
    if (r->ifindex) nlo_u32(o, 4, (uint32_t)r->ifindex);   /* RTA_OIF */
    if (r->prefsrc) nlo_ip(o, 7, r->prefsrc);           /* RTA_PREFSRC */
}
static void nl_rule_msg(struct nlout *o, const struct netvpn_rule *r, uint16_t flags, uint32_t seq)
{
    uint8_t h[12] = { 2, 0, 0, 0, (uint8_t)(r->table < 256 ? r->table : 252), 0, 0, r->action, 0, 0, 0, 0 };
    if (r->invert) h[8] = 0x02;                         /* FIB_RULE_INVERT */
    nlo_begin(o, 32, flags, seq, h, 12);                /* RTM_NEWRULE */
    nlo_u32(o, 15, r->table);                           /* FRA_TABLE */
    if (r->prio) nlo_u32(o, 6, r->prio);                /* FRA_PRIORITY */
    if (r->has_mark) { nlo_u32(o, 10, r->mark); nlo_u32(o, 16, r->mask); }    /* FRA_FWMARK, FRA_FWMASK */
    if (r->suppress >= 0) nlo_u32(o, 14, (uint32_t)r->suppress);            /* FRA_SUPPRESS_PREFIXLEN */
    nlo_u8(o, 21, r->own ? 2 : 3);                      /* FRA_PROTOCOL: kernel, boot */
}

/* tell the listeners (RTMGRP_LINK 1, RTMGRP_IPV4_IFADDR 0x10, RTMGRP_IPV4_ROUTE 0x40) */
static void nl_notify_link(int i)
{
    struct nlout *o = kmalloc(sizeof *o);
    if (!o) return;
    o->to = 0; o->group = 1; o->len = 0;
    nl_link(o, i, 16, 0, 0);
    nlo_deliver(o);
    kmfree(o);
}
static void nl_notify_addr(int i, int del)
{
    struct nlout *o = kmalloc(sizeof *o);
    if (!o) return;
    o->to = 0; o->group = 0x10; o->len = 0;
    if (del) {
        struct net_ifinfo f;
        if (!net_if_info(i, &f)) {
            uint8_t h[8] = { 2, 32, 0x80, 0, 0, 0, 0, 0 };
            put_le32(h + 4, (uint32_t)(i + 1));
            nlo_begin(o, 21, 0, 0, h, 8);
            nlo_str(o, 3, f.name);
        }
    } else nl_addr(o, i, 20, 0, 0);
    nlo_deliver(o);
    kmfree(o);
}
static void nl_notify_route(const struct netvpn_route *r, int del)
{
    struct nlout *o = kmalloc(sizeof *o);
    if (!o) return;
    o->to = 0; o->group = 0x40; o->len = 0;
    nl_route_msg(o, r, del ? 25 : 24, 0, 0, 0);
    nlo_deliver(o);
    kmfree(o);
}

/* one request of NETLINK_ROUTE: replies into o; the error to answer (0: an ACK if asked) or 1: answered already */
static int nl_route_req(struct nlsock *s, struct nlout *o, const uint8_t *m, int len)
{
    int type = get_le16(m + 4), flags = get_le16(m + 6);
    uint32_t seq = get_le32(m + 8);
    const uint8_t *p = m + 16, *tb[NL_TB];
    int pl = len - 16, tl[NL_TB];
    const struct netvpn_ops *v = vpn_ops();
    int dump = (flags & NLF_DUMP) == NLF_DUMP;
    int family = pl >= 1 ? p[0] : 0;
    switch (type) {
    case 18:                                            /* RTM_GETLINK */
        if (dump) {
            nl_lo_link(o, 16, NLF_MULTI, seq);
            for (int i = 0; i < net_if_count(); i++) nl_link(o, i, 16, NLF_MULTI, seq);
            nlo_done(o, seq);
            return 1;
        } else {
            if (pl < 16) return -EINVAL;
            nl_attrs(p + 16, pl - 16, tb, tl);
            int i = (int)get_le32(p + 4) - 1;
            if (i + 1 == NL_LO_INDEX || (i < 0 && tb[3] && tl[3] >= 2 && !memcmp(tb[3], "lo", 2) && (tl[3] == 2 || !tb[3][2]))) {
                nl_lo_link(o, 16, 0, seq);
                return 1;
            }
            if (i < 0) i = nl_if_by_name(tb[3], tl[3]);
            if (i < 0 || i >= net_if_count()) return -ENODEV;
            nl_link(o, i, 16, 0, seq);
            return 1;
        }
    case 16: case 19: {                                 /* RTM_NEWLINK, RTM_SETLINK */
        if (pl < 16) return -EINVAL;
        nl_attrs(p + 16, pl - 16, tb, tl);
        int i = (int)get_le32(p + 4) - 1;
        if (i < 0) i = nl_if_by_name(tb[3], tl[3]);
        if (i < 0 || i >= net_if_count()) return flags & NLF_CREATE ? -EOPNOTSUPP : -ENODEV;   /* ip link add ... type wireguard */
        if ((flags & NLF_CREATE) && (flags & NLF_EXCL)) return -EEXIST;
        if (tb[18] && (flags & NLF_CREATE)) return -EOPNOTSUPP;      /* IFLA_LINKINFO: a new kind of interface */
        uint32_t chg = get_le32(p + 12), fl = get_le32(p + 8);
        if (tb[3] && get_le32(p + 4)) {                 /* a new name: not here */
            struct net_ifinfo f;
            net_if_info(i, &f);
            char nm[17];
            int n = tl[3] < 16 ? tl[3] : 16;
            memcpy(nm, tb[3], (size_t)n); nm[n] = 0;
            if (strcmp(nm, f.name)) return -EOPNOTSUPP;
        }
        if (tb[4]) {                                    /* IFLA_MTU */
            int rc = v ? v->set_mtu(i + 1, (int)nl_u32(tb[4], tl[4])) : nl_u32(tb[4], tl[4]) == 1500 ? 0 : -EOPNOTSUPP;
            if (rc) return rc;
        }
        if (chg & NL_IFF_UP || (!chg && type == 16 && (fl & NL_IFF_UP))) net_if_up(i, (fl & NL_IFF_UP) != 0);
        nl_notify_link(i);
        return 0; }
    case 17: {                                          /* RTM_DELLINK: a VPN interface only */
        if (pl < 16) return -EINVAL;
        nl_attrs(p + 16, pl - 16, tb, tl);
        int i = (int)get_le32(p + 4) - 1;
        if (i < 0) i = nl_if_by_name(tb[3], tl[3]);
        if (i < 0 || i >= net_if_count()) return -ENODEV;
        return v ? v->del_link(i + 1) : -EOPNOTSUPP; }
    case 22:                                            /* RTM_GETADDR */
        nl_lo_addr(o, family, seq);
        if (family == 0 || family == 2)
            for (int i = 0; i < net_if_count(); i++) nl_addr(o, i, 20, NLF_MULTI, seq);
        nlo_done(o, seq);
        return 1;
    case 20: case 21: {                                 /* RTM_NEWADDR, RTM_DELADDR */
        if (pl < 8) return -EINVAL;
        if (family == 10) return 0;                     /* IPv6: nothing to do, nothing can leak */
        if (family != 2) return -EAFNOSUPPORT;
        nl_attrs(p + 8, pl - 8, tb, tl);
        int i = (int)get_le32(p + 4) - 1;
        if (i < 0 || i >= net_if_count()) return -ENODEV;
        if (!v || !v->is_tun(i + 1)) return -EOPNOTSUPP;   /* the cards' addresses are dv-netd's and Settings' */
        uint32_t local = tb[2] ? nl_ipa(tb[2], tl[2]) : nl_ipa(tb[1], tl[1]), peer = tb[1] ? nl_ipa(tb[1], tl[1]) : local;
        int rc = type == 20 ? v->set_addr(i + 1, local, p[1], peer) : v->set_addr(i + 1, 0, 0, 0);
        if (!rc) nl_notify_addr(i, type == 21);
        return rc; }
    case 26: {                                          /* RTM_GETROUTE */
        if (dump || pl < 12) {
            struct netvpn_route r;
            if (v && (family == 0 || family == 2)) for (int i = 0; !v->route_get(i, &r); i++) nl_route_msg(o, &r, 24, NLF_MULTI, seq, 0);
            else if (!v && (family == 0 || family == 2)) nl_plain_routes(o, seq);
            nlo_done(o, seq);
            return 1;
        }
        if (family == 10) return -ENETUNREACH;
        nl_attrs(p + 12, pl - 12, tb, tl);
        struct netvpn_route r;
        if (!v) return -EOPNOTSUPP;
        int rc = v->route_lookup(nl_ipa(tb[1], tl[1]), nl_u32(tb[16], tl[16]), &r);  /* RTA_DST, RTA_MARK */
        if (rc) return rc;
        nl_route_msg(o, &r, 24, 0, seq, 1);
        return 1; }
    case 24: case 25: {                                 /* RTM_NEWROUTE, RTM_DELROUTE */
        if (pl < 12) return -EINVAL;
        if (family == 10) return 0;
        if (family != 2) return -EAFNOSUPPORT;
        if (!v) return -EOPNOTSUPP;
        nl_attrs(p + 12, pl - 12, tb, tl);
        struct netvpn_route r;
        memset(&r, 0, sizeof r);
        r.plen = p[1]; r.table = tb[15] ? nl_u32(tb[15], tl[15]) : p[4]; r.proto = p[5]; r.scope = p[6]; r.type = p[7];
        r.dst = nl_ipa(tb[1], tl[1]); r.gw = nl_ipa(tb[5], tl[5]); r.ifindex = (int)nl_u32(tb[4], tl[4]);
        r.metric = nl_u32(tb[6], tl[6]); r.prefsrc = nl_ipa(tb[7], tl[7]);
        if (type == 25 && !r.table) r.table = NETVPN_MAIN;
        int rc = type == 24 ? v->route_add(&r, (flags & NLF_REPLACE) != 0) : v->route_del(&r);
        if (!rc) nl_notify_route(&r, type == 25);
        return rc; }
    case 34: {                                          /* RTM_GETRULE */
        struct netvpn_rule r;
        if (v && (family == 0 || family == 2)) for (int i = 0; !v->rule_get(i, &r); i++) nl_rule_msg(o, &r, NLF_MULTI, seq);
        nlo_done(o, seq);
        return 1; }
    case 32: case 33: {                                 /* RTM_NEWRULE, RTM_DELRULE */
        if (pl < 12) return -EINVAL;
        if (family == 10) return 0;
        if (family != 2) return -EAFNOSUPPORT;
        if (!v) return -EOPNOTSUPP;
        nl_attrs(p + 12, pl - 12, tb, tl);
        if (p[1] || p[2] || tb[1] || tb[2] || tb[3] || tb[17] || tb[20] || tb[22] || tb[23] || tb[24]) return -EOPNOTSUPP;   /* from, to, iif, oif, uid, ports */
        struct netvpn_rule r;
        memset(&r, 0, sizeof r);
        r.table = tb[15] ? nl_u32(tb[15], tl[15]) : p[4];
        r.prio = nl_u32(tb[6], tl[6]);
        r.has_mark = tb[10] != 0; r.mark = nl_u32(tb[10], tl[10]); r.mask = tb[16] ? nl_u32(tb[16], tl[16]) : 0xFFFFFFFFu;
        r.suppress = tb[14] && nl_u32(tb[14], tl[14]) != 0xFFFFFFFFu ? (int)nl_u32(tb[14], tl[14]) : -1;
        r.invert = (p[8] & 2) != 0; r.action = p[7];
        if (type == 32) return v->rule_add(&r);
        return v->rule_del(&r, tb[6] != 0, r.table != 0); }
    case 30: case 38: case 42: case 58: case 82: case 90: case 94:     /* neighbours, qdiscs, ... : nothing to tell */
        if (dump) { nlo_done(o, seq); return 1; }
        return -EOPNOTSUPP;
    }
    return -EOPNOTSUPP;
}

/* one request of NETLINK_NETFILTER: nftables asks whether its chain is there (Windscribe's helper: its kill switch) */
static int nl_nft_req(struct nlsock *s, struct nlout *o, const uint8_t *m, int len)
{
    int type = get_le16(m + 4), flags = get_le16(m + 6);
    uint32_t seq = get_le32(m + 8);
    (void)s;
    if (type == 0x10 || type == 0x11) return 1;          /* NFNL_MSG_BATCH_BEGIN, END: nothing to answer */
    if (type != 0x0A04 || len < 20) return -EOPNOTSUPP;   /* NFT_MSG_GETCHAIN only */
    const uint8_t *tb[NL_TB];
    int tl[NL_TB];
    nl_attrs(m + 20, len - 20, tb, tl);
    const struct netvpn_ops *v = vpn_ops();
    int on = v && v->kill_on();
    int want = (!tb[1] || (tl[1] >= 11 && !memcmp(tb[1], "windscribe", 11))) && (!tb[3] || (tl[3] >= 7 && !memcmp(tb[3], "output", 7)));
    if ((flags & NLF_DUMP) != NLF_DUMP && (!on || !want)) return -ENOENT;
    if (on && want) {
        uint8_t h[4] = { m[16] ? m[16] : 1, 0, 0, 0 };   /* NFPROTO_INET */
        nlo_begin(o, 0x0A03, (flags & NLF_DUMP) == NLF_DUMP ? NLF_MULTI : 0, seq, h, 4);   /* NFT_MSG_NEWCHAIN */
        nlo_str(o, 1, "windscribe");
        nlo_str(o, 3, "output");
    }
    if ((flags & NLF_DUMP) == NLF_DUMP) nlo_done(o, seq);
    else nlo_deliver(o);
    return 1;
}

/* everything one send() brings: each message answered in order */
static void nl_input(struct nlsock *s, const uint8_t *b, uint32_t n)
{
    struct nlout *o = kmalloc(sizeof *o);
    if (!o) return;
    o->to = s; o->group = 0; o->len = 0;
    while (n >= 16) {
        uint32_t ml = get_le32(b);
        if (ml < 16 || ml > n) break;
        int flags = get_le16(b + 6), type = get_le16(b + 4);
        if (flags & NLF_REQUEST && type >= 16) {
            int rc = s->proto == 0 ? nl_route_req(s, o, b, (int)ml) : nl_nft_req(s, o, b, (int)ml);
            if (rc <= 0 && (rc || (flags & NLF_ACK))) nlo_error(o, rc, b);
            nlo_deliver(o);
        }
        ml = (ml + 3) & ~3u;
        if (ml >= n) break;
        b += ml;
        n -= ml;
    }
    kmfree(o);
}

/* ------------------------------------------------------------ the object */
static ssize_t nl_recv(struct nlsock *s, uint8_t *buf, size_t n, int flags, int nonblock, uint32_t *full)
{
    for (;;) {
        struct nlq *m = s->q;
        if (m) {
            size_t c = m->len < n ? m->len : n;
            memcpy(buf, m->d, c);
            *full = m->len;
            if (!(flags & MSG_PEEK)) {
                s->q = m->next;
                if (!s->q) s->qt = 0;
                s->qbytes -= m->len;
                kmfree(m);
            }
            return (ssize_t)c;
        }
        if (nonblock || (flags & MSG_DONTWAIT)) return -EAGAIN;
        int r = ux_wait(&s->wq, 0);
        if (r == -EINTR || r == -EAGAIN) return r;
    }
}
static ssize_t nl_read(void *o, void *buf, size_t n, int ff)
{
    uint32_t full;
    return nl_recv(o, buf, n, 0, ff & O_NONBLOCK, &full);
}
static ssize_t nl_write(void *o, const void *buf, size_t n, int ff)
{
    (void)ff;
    nl_input(o, buf, (uint32_t)n);
    return (ssize_t)n;
}
static int nl_poll(void *o) { return KP_OUT | KP_WRNORM | (((struct nlsock *)o)->q ? KP_IN | KP_RDNORM : 0); }
static int nl_stat(void *o, struct vfs_stat *st)
{
    st->mode = S_IFSOCK | 0777;
    st->ino = (uint64_t)(uintptr_t)o & 0xFFFFFFF;
    st->dev = 8;
    return 0;
}
static uint32_t nl_seq(void *o, int out) { return out ? 0 : ((struct nlsock *)o)->seq_in; }
static void nl_release(void *o)
{
    struct nlsock *s = o;
    for (struct nlsock **pp = &nl_all; *pp; pp = &(*pp)->next) if (*pp == s) { *pp = s->next; break; }
    while (s->q) { struct nlq *m = s->q; s->q = m->next; kmfree(m); }
    kmfree(s);
}
const struct kobj_ops nl_ops = {
    .name = "socket", .kind = KO_SOCKET,
    .read = nl_read, .write = nl_write, .poll = nl_poll, .stat = nl_stat, .release = nl_release, .seq = nl_seq,
};

/* ux_sock.c's sys_socket: socket(AF_NETLINK, ...) */
static long nl_socket(struct uthread *t, int type, int proto, int flags)
{
    if ((proto != 0 && proto != 12) || FENCED(t)) return -EAFNOSUPPORT;          /* NETLINK_ROUTE, NETLINK_NETFILTER; the rest as before */
    if (type != SOCK_DGRAM && type != 3) return -ESOCKTNOSUPPORT;  /* SOCK_RAW */
    struct nlsock *s = kzalloc(sizeof *s);
    if (!s) return -ENOMEM;
    s->proto = proto;
    s->pid = nl_next_pid++;
    s->rcvbuf = 212992;
    int fd = proc_fd_new_obj(&nl_ops, s, O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), (flags & SOCK_CLOEXEC) != 0);
    if (fd < 0) { kmfree(s); return fd; }
    s->next = nl_all;
    nl_all = s;
    return fd;
}

static long nl_put_addr(struct uthread *t, uint64_t ua, uint64_t ulen, uint32_t pid, uint32_t groups)
{
    if (!ua || !ulen) return 0;
    uint32_t l;
    uint8_t a[12];
    if (ucopy_in(MM(t), &l, ulen, 4, 1)) return -EFAULT;
    memset(a, 0, sizeof a);
    put_le16(a, 16);
    put_le32(a + 4, pid);
    put_le32(a + 8, groups);
    if (l && ucopy_out(MM(t), ua, a, l < 12 ? l : 12, 1)) return -EFAULT;
    l = 12;
    return ucopy_out(MM(t), ulen, &l, 4, 1) ? -EFAULT : 0;
}

/* ux_sock.c's ux_sys_sock: the socket calls on a netlink socket; -ENOSYS: not one */
static long nl_sys(struct uthread *t, long nr, int fd, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    void *ob = 0;
    if (!nl_all || proc_fd_ops(fd, &ob) != &nl_ops) return -ENOSYS;
    struct nlsock *s = ob;
    int nonblock = (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    switch (nr) {
    case 49: case 42: {                                 /* bind, connect: struct sockaddr_nl */
        uint8_t a[12];
        if (a2 < 12) return -EINVAL;
        if (ucopy_in(MM(t), a, a1, 12, 1)) return -EFAULT;
        if (get_le16(a) != 16) return -EINVAL;
        if (nr == 42) { s->dpid = get_le32(a + 4); s->dgroups = get_le32(a + 8); return 0; }
        if (get_le32(a + 4)) s->pid = get_le32(a + 4);
        s->groups = get_le32(a + 8);
        return 0; }
    case 51: return nl_put_addr(t, a1, a2, s->pid, s->groups);   /* getsockname */
    case 52: return nl_put_addr(t, a1, a2, 0, 0);       /* getpeername: the kernel */
    case 48: return 0;                                  /* shutdown */
    case 50: case 43: case 288: return -EOPNOTSUPP;
    case 44: case 46: {                                 /* sendto, sendmsg */
        uint64_t iov[2 * 64], cnt = 1, total = 0;
        if (nr == 44) { iov[0] = a1; iov[1] = a2; }
        else {
            uint8_t mh[56];
            if (ucopy_in(MM(t), mh, a1, 56, 1)) return -EFAULT;
            cnt = get_le64(mh + 24);
            if (cnt > 64) return -EMSGSIZE;
            if (cnt && ucopy_in(MM(t), iov, get_le64(mh + 16), (size_t)cnt * 16, 1)) return -EFAULT;
        }
        for (uint64_t i = 0; i < cnt; i++) { total += iov[2 * i + 1]; if (iov[2 * i + 1] > 65536) return -EMSGSIZE; }
        if (total > 65536) return -EMSGSIZE;
        uint8_t *k = kmalloc(total ? (size_t)total : 1);
        if (!k) return -ENOMEM;
        size_t at = 0;
        for (uint64_t i = 0; i < cnt; i++) {
            if (iov[2 * i + 1] && ucopy_in(MM(t), k + at, iov[2 * i], (size_t)iov[2 * i + 1], 1)) { kmfree(k); return -EFAULT; }
            at += (size_t)iov[2 * i + 1];
        }
        nl_input(s, k, (uint32_t)total);
        kmfree(k);
        return (long)total; }
    case 45: case 47: {                                 /* recvfrom, recvmsg */
        uint64_t iov[2 * 64], cnt = 1, total = 0, mhp = 0;
        int flags = (int)(nr == 45 ? a3 : a2);
        uint8_t mh[56];
        if (nr == 45) { iov[0] = a1; iov[1] = a2; }
        else {
            mhp = a1;
            if (ucopy_in(MM(t), mh, mhp, 56, 1)) return -EFAULT;
            cnt = get_le64(mh + 24);
            if (cnt > 64) return -EMSGSIZE;
            if (cnt && ucopy_in(MM(t), iov, get_le64(mh + 16), (size_t)cnt * 16, 1)) return -EFAULT;
        }
        for (uint64_t i = 0; i < cnt; i++) total += iov[2 * i + 1];
        if (total > 1u << 20) total = 1u << 20;
        uint8_t *k = kmalloc(total ? (size_t)total : 1);
        if (!k) return -ENOMEM;
        uint32_t full = 0;
        long r = nl_recv(s, k, (size_t)total, flags, nonblock, &full);
        if (r < 0) { kmfree(k); return r; }
        size_t at = 0;
        for (uint64_t i = 0; i < cnt && at < (size_t)r; i++) {
            size_t c = (size_t)r - at < iov[2 * i + 1] ? (size_t)r - at : (size_t)iov[2 * i + 1];
            if (c && ucopy_out(MM(t), iov[2 * i], k + at, c, 1)) { kmfree(k); return -EFAULT; }
            at += c;
        }
        kmfree(k);
        if (nr == 45) { long e = nl_put_addr(t, a4, a5, 0, 0); if (e) return e; }
        else {
            uint8_t a[12];
            memset(a, 0, sizeof a);
            put_le16(a, 16);
            uint64_t name = get_le64(mh);
            uint32_t nl = get_le32(mh + 8);
            if (name && nl) { if (ucopy_out(MM(t), name, a, nl < 12 ? nl : 12, 1)) return -EFAULT; nl = 12; }
            else nl = 0;
            put_le32(mh + 8, nl);
            put_le64(mh + 40, 0);                       /* msg_controllen */
            put_le32(mh + 48, full > (uint32_t)r ? MSG_TRUNC : 0);
            if (ucopy_out(MM(t), mhp, mh, 56, 1)) return -EFAULT;
        }
        return (flags & MSG_TRUNC) ? (long)full : r; }
    case 54: {                                          /* setsockopt */
        int level = (int)a1, opt = (int)a2;
        if (level == 270) {                             /* SOL_NETLINK */
            uint32_t v = 0;
            if (a4 >= 4 && ucopy_in(MM(t), &v, a3, 4, 1)) return -EFAULT;
            if (opt == 1 && v && v <= 32) s->groups |= 1u << (v - 1);       /* NETLINK_ADD_MEMBERSHIP */
            if (opt == 2 && v && v <= 32) s->groups &= ~(1u << (v - 1));    /* NETLINK_DROP_MEMBERSHIP */
            return 0;                                   /* PKTINFO, CAP_ACK, EXT_ACK, GET_STRICT_CHK ...: taken */
        }
        if (level == 1) {
            uint32_t v = 0;
            if (a4 >= 4 && ucopy_in(MM(t), &v, a3, 4, 1)) return -EFAULT;
            if (opt == 8 || opt == 33) s->rcvbuf = v;
            return 0;
        }
        return -ENOPROTOOPT; }
    case 55: {                                          /* getsockopt */
        int level = (int)a1, opt = (int)a2;
        uint32_t v = 0, l;
        if (ucopy_in(MM(t), &l, a4, 4, 1)) return -EFAULT;
        if (level == 1) {
            if (opt == 3) v = 3;                        /* SO_TYPE: SOCK_RAW */
            else if (opt == 4) v = 0;                   /* SO_ERROR */
            else if (opt == 8 || opt == 7) v = s->rcvbuf * 2;
            else if (opt == 39) v = 16;                 /* SO_DOMAIN */
            else if (opt == 38) v = (uint32_t)s->proto; /* SO_PROTOCOL */
            else return -ENOPROTOOPT;
        } else if (level == 270) v = 0;
        else return -ENOPROTOOPT;
        if (l > 4) l = 4;
        if (ucopy_out(MM(t), a3, &v, l, 1) || ucopy_out(MM(t), a4, &l, 4, 1)) return -EFAULT;
        return 0; }
    case 299: case 307: return -EOPNOTSUPP;
    }
    return -ENOSYS;
}
