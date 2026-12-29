/* netvpn.h -- windscribe: VPN interfaces (tun0), routes and rules, between net.ko and linux.ko.
 *
 * net.ko has the interfaces and the routing (addons/net/net_vpn.c: what a VPN interface is, how a packet is routed,
 * the kill switch, the VPN's name servers, /proc/vpn); linux.ko has the programs' side: /dev/net/tun with IFF_TUN
 * (addons/linux/net_tun.c), the netlink route socket (addons/linux/ux_netlink.c) and SO_MARK.  linux.ko finds the table
 * below with mod_symbol(NETVPN_SYMBOL): with an older net.ko there is none, and a program is told it cannot be done.
 *
 * Interfaces are named by their index as Linux programs see it: the net.h index + 1 (SIOCGIFINDEX, netlink).
 * Addresses are IPv4 in host order.  Everything runs on CPU 0 and never sleeps.
 *
 * AN UPDATE WHILE A VPN RUNS: an open tun keeps the table it was opened with (the older net.ko's code stays in memory).
 * Never move or change a member of struct netvpn_ops: a new one goes to the end and is called only when ->size reaches it. */
#ifndef NETVPN_H
#define NETVPN_H
#include <stdint.h>
#include <stddef.h>

#define NETVPN_SYMBOL   "netp_vpn_ops"
#define NETVPN_VERSION  1
#define NETVPN_MTU_MAX  1500
#define NETVPN_MTU_MIN  576
#define NETVPN_STATUS   "/proc/vpn"      /* text: interfaces, rules, routes, kill switch; commands: see net_vpn.c */
#define NETVPN_MAIN     254              /* RT_TABLE_MAIN */
/* the names and networks left out of the VPN (docs/vpn.md): words (host names, A.B.C.D, A.B.C.D/BITS) in this file, '#' to the
 * end of a line; with no file the default.  dv-netd resolves the names while a VPN is up and writes `direct set ...` to /proc/vpn;
 * dv-windscribe's window edits the file. */
#define NETVPN_DIRECT_FILE    "/etc/devios/vpn-direct"
#define NETVPN_DIRECT_DEFAULT ""
#define NETVPN_DIRECT_EVERY   300000     /* ms: the names are asked again this often while a VPN is up */

/* a route as netlink names it.  ifindex 0: none given.  type: RTN_* (1 unicast, 2 local, 6 blackhole, 7 unreachable,
 * 8 prohibit, 9 throw).  The interfaces' own routes (their subnet, the DHCP default) come back from route_get with
 * own = 1; they cannot be changed, and deleting one answers 0 and does nothing. */
struct netvpn_route {
    uint32_t table, dst, gw, metric, prefsrc;
    int ifindex;
    uint8_t plen, type, proto, scope, own;
};
/* a policy rule (ip rule).  suppress: suppress_prefixlength, -1 none.  action: FR_ACT_* (1 to a table, 6 blackhole,
 * 7 unreachable, 8 prohibit).  The fixed rules 0 (local), 32766 (main) and 32767 (default) come back from rule_get with own = 1. */
struct netvpn_rule {
    uint32_t prio, table, mark, mask;
    int suppress;
    uint8_t invert, action, has_mark, own;
};

struct netvpn_tun;
struct netvpn_ops {
    uint32_t version, size;
    /* a new VPN interface: want its name, or "" or "tun%d" for the next free one; name (16 bytes) gets it.  kick(arg):
     * the first packet waits in an empty queue.  0 and *err: -EBUSY (the name is taken, or no place: net.h's
     * NET_IF_MAX), -EINVAL (the name), -ENOMEM */
    struct netvpn_tun *(*open)(const char *want, char *name, void (*kick)(void *arg), void *arg, int *err);
    void (*close)(struct netvpn_tun *t);  /* the interface goes, and with it its routes; the last one: all a VPN set up */
    int  (*send)(struct netvpn_tun *t, const uint8_t *ip, int len);   /* an IPv4 packet from the program: 0, -EINVAL, -EIO (gone) */
    int  (*recv)(struct netvpn_tun *t, uint8_t *ip, int cap);         /* the next packet for the program: its length, 0 none, -EIO gone */
    int  (*waiting)(const struct netvpn_tun *t);
    int  (*state)(const struct netvpn_tun *t);                        /* 1 up, 0 down (ip link set down), -EIO gone */
    /* interfaces by index */
    int  (*is_tun)(int ifindex);
    int  (*mtu)(int ifindex);                                         /* 1500 for a card, or what its driver takes */
    int  (*set_mtu)(int ifindex, int mtu);                            /* a VPN interface's; a card: 0 when it is that already */
    int  (*set_addr)(int ifindex, uint32_t addr, int plen, uint32_t peer);   /* a VPN interface's address; addr 0: none */
    int  (*del_link)(int ifindex);                                    /* a VPN interface goes now: the program's reads end (-EIO) */
    /* routes and rules (struct netvpn_route, netvpn_rule) */
    int  (*route_add)(const struct netvpn_route *r, int replace);     /* 0, -EEXIST, -ENOSPC, -ENODEV, -EINVAL */
    int  (*route_del)(const struct netvpn_route *r);                  /* fields 0 match anything (but plen and dst); -ESRCH */
    int  (*route_get)(int i, struct netvpn_route *r);                 /* the i-th of all; -ENOENT after the last */
    int  (*route_lookup)(uint32_t dst, uint32_t mark, struct netvpn_route *r);   /* ip route get: -ENETUNREACH */
    int  (*rule_add)(const struct netvpn_rule *r);
    int  (*rule_del)(const struct netvpn_rule *r, int has_prio, int has_table);  /* -ENOENT */
    int  (*rule_get)(int i, struct netvpn_rule *r);
    /* a socket (net.h's net_sock) with a mark: rules with fwmark see it, and the kill switch lets it out (SO_MARK) */
    void (*sock_mark)(int ns, uint32_t mark);
    int  (*kill_on)(void);                                            /* 1 while the kill switch holds */
    /* the neighbour table for /proc/net/arp: the i-th entry, -ENOENT after the last.  complete: 1 the MAC is known,
     * 0 still asked for.  ifindex as above.  Called only when ->size reaches it (NETVPN_HAS_ARP) */
    int  (*arp_get)(int i, uint32_t *ip, uint8_t mac[6], int *ifindex, int *complete);
};
#define NETVPN_SIZE_1   offsetof(struct netvpn_ops, arp_get)            /* the table's size before arp_get */
#define NETVPN_HAS_ARP(v) ((v)->size >= offsetof(struct netvpn_ops, arp_get) + sizeof(void *))
#endif /* NETVPN_H */
