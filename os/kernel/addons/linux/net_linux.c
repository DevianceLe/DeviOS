/* net_linux.c -- the network's Linux-facing side for ring-3
 * programs (dvnet.h).  The commands that were here (net_cmd.c: ip, ifconfig,
 * ping, host, nslookup, ntpdate, ss, netstat) are ring-3 programs now
 * (user/net, /usr/bin/dvnet); this is what they read and set:
 *   - the interface ioctls (net_linux_ifreq, net_linux_ifconf; ux_sock.c
 *     copies the struct ifreq in and out of the program);
 *   - /proc/net/dev, /proc/net/route, /proc/net/tcp, /proc/net/udp.
 * Part of linux.ko (linux_mod.c includes it; ux_sock.c's
 * init calls net_linux_init), on net.h's public calls only.  ICMP for raw
 * and ping sockets (net_icmp_send, the net_icmp_tap hook) stays in the
 * core's net_ip.c. */
#include <stdint.h>
#include "klib.h"
#include "vfs.h"
#include "net.h"
#include "dvnet.h"
#include "netvpn.h"
#include "module.h"

/* ------------------------------------------------------------ ifreq */
#define IFR_SIZE 40
#define IFF_UP        0x1
#define IFF_BROADCAST 0x2
#define IFF_RUNNING   0x40
#define IFF_MULTICAST 0x1000
#define IFF_POINTOPOINT 0x10
#define IFF_NOARP     0x80

/* windscribe: net.ko's VPN table (netvpn.h), 0 with an older net.ko */
static const struct netvpn_ops *vpn_ops(void)
{
    const struct netvpn_ops *v = mod_symbol(NETVPN_SYMBOL);
    return v && v->version == NETVPN_VERSION && v->size >= NETVPN_SIZE_1 ? v : 0;     /* arp_get: NETVPN_HAS_ARP */
}
static int vpn_tun_if(int i) { const struct netvpn_ops *v = vpn_ops(); return v && v->is_tun(i + 1); }
static int mask_bits(uint32_t m) { int b = 0; while (m & 0x80000000u) { b++; m <<= 1; } return b; }

static int if_by_name(const uint8_t *r)
{
    char name[17];
    memcpy(name, r, 16);
    name[16] = 0;
    struct net_ifinfo f;
    for (int i = 0, n = net_if_count(); i < n; i++)
        if (!net_if_info(i, &f) && !strcmp(f.name, name)) return i;
    return -ENODEV;
}
static void put_sin(uint8_t *p, uint32_t ip)            /* struct sockaddr_in at ifr_addr */
{
    memset(p, 0, 16);
    p[0] = 2;                                           /* AF_INET (little-endian u16) */
    put_be32(p + 4, ip);
}
static uint32_t get_sin(const uint8_t *p) { return get_be32(p + 4); }

static void net_linux_info(int i, struct dvnet_ifinfo *o)
{
    struct net_ifinfo f;
    memset(o, 0, sizeof *o);
    net_if_info(i, &f);
    o->version = 1;
    strlcpy(o->name, f.name, sizeof o->name);
    strlcpy(o->driver, f.driver, sizeof o->driver);
    o->pci_vendor = f.pci_vendor; o->pci_device = f.pci_device;
    memcpy(o->mac, f.mac, 6);
    o->admin_up = (uint8_t)net_if_admin(i); o->link_up = f.link_up; o->full_duplex = f.full_duplex;
    o->dhcp_state = f.dhcp_state; o->configured = f.configured; o->mbps = f.mbps;
    o->addr = f.addr; o->netmask = f.netmask; o->gateway = f.gateway;
    o->dns[0] = f.dns[0]; o->dns[1] = f.dns[1];
    o->lease_s = f.lease_s; o->lease_left_s = f.lease_left_s;
    o->rx_packets = f.rx_packets; o->tx_packets = f.tx_packets; o->rx_bytes = f.rx_bytes;
    o->tx_bytes = f.tx_bytes; o->rx_dropped = f.rx_dropped; o->tx_errors = f.tx_errors;
}

static int set_static(int i, uint32_t ip, uint32_t mask, uint32_t gw, uint32_t dns)
{
    struct net_ifinfo f;
    if (!mask) mask = 0xFFFFFF00u;
    if (!ip || (mask & 0xFFFFFFFFu) == 0xFFFFFFFFu) return -EINVAL;
    net_if_info(i, &f);
    if (!gw) gw = f.gateway && !((f.gateway ^ ip) & mask) ? f.gateway : (ip & mask) | 1;
    if (!dns) dns = f.dns[0] ? f.dns[0] : gw;
    return net_if_set_static(i, ip, mask, gw, dns);
}

/* One interface ioctl on the kernel's copy of the struct ifreq (40 bytes).
 * Returns 1 when r must go back to the program, 0 when not, or -errno.
 * DVNET_SIOC_INFO fills *info instead (ux_sock.c copies it to ifr_data). */
long net_linux_ifreq(uint32_t req, uint8_t *r, struct dvnet_ifinfo *info)
{
    struct net_ifinfo f;
    if (req == 0x8910) {                                /* SIOCGIFNAME: by ifr_ifindex */
        int idx = (int)get_le32(r + 16) - 1;
        if (net_if_info(idx, &f)) return -ENODEV;
        memset(r, 0, 16);
        strlcpy((char *)r, f.name, 16);
        return 1;
    }
    int i = if_by_name(r);
    if (i < 0) return i;
    net_if_info(i, &f);
    switch (req) {
    case 0x8933:                                        /* SIOCGIFINDEX */
        memset(r + 16, 0, 24); put_le32(r + 16, (uint32_t)(i + 1)); return 1;
    case 0x8913: {                                      /* SIOCGIFFLAGS */
        uint32_t fl = vpn_tun_if(i) ? IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST : IFF_BROADCAST | IFF_MULTICAST;
        if (net_if_admin(i)) fl |= IFF_UP | (f.link_up ? IFF_RUNNING : 0);
        memset(r + 16, 0, 24); r[16] = (uint8_t)fl; r[17] = (uint8_t)(fl >> 8); return 1; }
    case 0x8914:                                        /* SIOCSIFFLAGS: IFF_UP only */
        return net_if_up(i, r[16] & IFF_UP) ? -EIO : 0;
    case 0x8915:                                        /* SIOCGIFADDR */
        if (!f.configured) return -EADDRNOTAVAIL;
        put_sin(r + 16, f.addr); return 1;
    case 0x891b:                                        /* SIOCGIFNETMASK */
        if (!f.configured) return -EADDRNOTAVAIL;
        put_sin(r + 16, f.netmask); return 1;
    case 0x8919:                                        /* SIOCGIFBRDADDR */
        if (!f.configured) return -EADDRNOTAVAIL;
        put_sin(r + 16, f.addr | ~f.netmask); return 1;
    case 0x8916:                                        /* SIOCSIFADDR */
        if (vpn_tun_if(i))                              /* windscribe: a VPN's interface has no gateway of a card's kind */
            return vpn_ops()->set_addr(i + 1, get_sin(r + 16), f.configured ? mask_bits(f.netmask) : 32, 0);
        return set_static(i, get_sin(r + 16), f.configured ? f.netmask : 0, 0, 0) ? -EINVAL : 0;
    case 0x891c:                                        /* SIOCSIFNETMASK */
        if (!f.configured) return -EADDRNOTAVAIL;
        if (vpn_tun_if(i)) return vpn_ops()->set_addr(i + 1, f.addr, mask_bits(get_sin(r + 16)), 0);
        return set_static(i, f.addr, get_sin(r + 16), 0, 0) ? -EINVAL : 0;
    case 0x8921: {                                      /* SIOCGIFMTU */
        const struct netvpn_ops *v = vpn_ops();
        memset(r + 16, 0, 24); put_le32(r + 16, v ? (uint32_t)v->mtu(i + 1) : 1500); return 1; }
    case 0x8922: {                                      /* SIOCSIFMTU (wireguard-go, openvpn) */
        const struct netvpn_ops *v = vpn_ops();
        int m = (int)get_le32(r + 16);
        return v ? v->set_mtu(i + 1, m) : m == 1500 ? 0 : -EOPNOTSUPP; }
    case 0x8927:                                        /* SIOCGIFHWADDR */
        memset(r + 16, 0, 24);
        if (vpn_tun_if(i)) { r[16] = 0xFE; r[17] = 0xFF; return 1; }   /* ARPHRD_NONE */
        r[16] = 1;                                      /* ARPHRD_ETHER */
        memcpy(r + 18, f.mac, 6); return 1;
    case DVNET_SIOC_INFO:
        net_linux_info(i, info); return 0;
    case DVNET_SIOC_DHCP:
        return net_if_dhcp(i) ? -EIO : 0;
    case DVNET_SIOC_STATIC:
        if (vpn_tun_if(i)) return -EOPNOTSUPP;
        return set_static(i, get_le32(r + 16), get_le32(r + 20), get_le32(r + 24), get_le32(r + 28)) ? -EINVAL : 0;
    }
    return -ENOTTY;
}

/* SIOCGIFCONF: an ifreq (name + address) for every interface with an
 * address, into buf (cap bytes; buf 0 = only the length).  Returns the bytes. */
int net_linux_ifconf(uint8_t *buf, int cap)
{
    int n = 0;
    for (int i = 0, ni = net_if_count(); i < ni; i++) {
        struct net_ifinfo f;
        net_if_info(i, &f);
        if (!f.configured) continue;
        if (buf) {
            if (n + IFR_SIZE > cap) break;
            memset(buf + n, 0, IFR_SIZE);
            strlcpy((char *)buf + n, f.name, 16);
            put_sin(buf + n + 16, f.addr);
        }
        n += IFR_SIZE;
    }
    return n;
}

/* ------------------------------------------------------------ /proc/net */
static uint32_t le_ip(uint32_t ip) { return (ip >> 24) | ((ip >> 8) & 0xFF00u) | ((ip << 8) & 0xFF0000u) | (ip << 24); }

static int local_text(int tcp, int sl, char *b, int o, int cap);       /* ux_sock.c: sockets that the network add-on does not know */
static int procnet_text(int which, char *b, int cap)
{
    int o = 0;
    struct net_ifinfo f;
    if (which == 0) {                                   /* dev */
        o += ksnprintf(b + o, (size_t)(cap - o), "Inter-|   Receive                                                |  Transmit\n"
                       " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
        for (int i = 0; i < net_if_count() && o < cap - 200; i++) {
            net_if_info(i, &f);
            o += ksnprintf(b + o, (size_t)(cap - o), "%6s: %llu %llu 0 %llu 0 0 0 0 %llu %llu %llu 0 0 0 0 0\n", f.name,
                           (unsigned long long)f.rx_bytes, (unsigned long long)f.rx_packets, (unsigned long long)f.rx_dropped,
                           (unsigned long long)f.tx_bytes, (unsigned long long)f.tx_packets, (unsigned long long)f.tx_errors);
        }
    } else if (which == 1) {                            /* route */
        o += ksnprintf(b + o, (size_t)(cap - o), "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
        for (int i = 0; i < net_if_count() && o < cap - 200; i++) {
            net_if_info(i, &f);
            if (!f.configured || !net_if_admin(i)) continue;
            if (f.gateway)
                o += ksnprintf(b + o, (size_t)(cap - o), "%s\t00000000\t%08X\t0003\t0\t0\t%d\t00000000\t0\t0\t0\n",
                               f.name, le_ip(f.gateway), 100 + i);
            o += ksnprintf(b + o, (size_t)(cap - o), "%s\t%08X\t00000000\t0001\t0\t0\t%d\t%08X\t0\t0\t0\n",
                           f.name, le_ip(f.addr & f.netmask), 100 + i, le_ip(f.netmask));
        }
    } else if (which == 4) {                            /* arp, Linux's columns, from net.ko's neighbour table */
        const struct netvpn_ops *v = vpn_ops();
        o += ksnprintf(b + o, (size_t)(cap - o), "IP address       HW type     Flags       HW address            Mask     Device\n");
        uint32_t ip;
        uint8_t m[6];
        int ix, done;
        for (int i = 0; v && NETVPN_HAS_ARP(v) && !v->arp_get(i, &ip, m, &ix, &done) && o < cap - 200; i++) {
            char a[16], mac[18];
            net_format_ip(ip, a, sizeof a);
            ksnprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
            if (ix < 1 || net_if_info(ix - 1, &f)) continue;
            o += ksnprintf(b + o, (size_t)(cap - o), "%-16s 0x%-10x0x%-10x%-17s     %-8s %s\n", a, 1, done ? 2 : 0,
                           done ? mac : "00:00:00:00:00:00", "*", f.name);
        }
    } else {                                            /* tcp, udp */
        static const uint8_t lst[11] = { 7, 0x0A, 2, 3, 1, 4, 5, 8, 0x0B, 9, 6 };   /* RFC 793 order -> Linux */
        static net_sock list[160];
        int tcp = which == 2, n = net_sock_list(list, 160), sl = 0;
        o += ksnprintf(b + o, (size_t)(cap - o), "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt"
                       "   uid  timeout inode\n");
        for (int i = 0; i < n && o < cap - 200; i++) {
            struct net_sockinfo s;
            if (net_sock_info(list[i], &s) || (s.type == NET_TCP) != tcp) continue;
            int st = tcp ? lst[s.state < 0 || s.state > 10 ? 0 : s.state] : s.rport ? 1 : 7;
            o += ksnprintf(b + o, (size_t)(cap - o), "%4d: %08X:%04X %08X:%04X %02X %08X:%08X 00:00000000 %08X     0        0 0\n",
                           sl++, le_ip(s.laddr), s.lport, le_ip(s.raddr), s.rport, st, s.tx_queued, s.rx_queued, s.retransmits);
        }
        o = local_text(tcp, sl, b, o, cap);
    }
    return o < cap ? o : cap - 1;
}
static ssize_t procnet_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    int cap = 32768;
    char *t = kmalloc((size_t)cap);
    if (!t) return -ENOMEM;
    int l = procnet_text((int)(uintptr_t)ctx, t, cap);
    if (off >= (uint64_t)l) { kmfree(t); return 0; }
    if (n > (size_t)l - off) n = (size_t)l - (size_t)off;
    memcpy(buf, t + off, n);
    kmfree(t);
    return (ssize_t)n;
}
static const struct vfs_node_ops procnet_ops = { .read = procnet_read };

/* ux_sock.c's ux_sock_init (linux.ko's init): the nodes are the instance's
 * (linux_mod.c's vfs_synth_node), so a reload replaces them */
static void net_linux_init(void)
{
    static const char *const names[] = { "/proc/net/dev", "/proc/net/route", "/proc/net/tcp", "/proc/net/udp" };
    for (unsigned i = 0; i < KARRAY_SIZE(names); i++)
        vfs_synth_node(names[i], S_IFREG | 0444, 0, &procnet_ops, (void *)(uintptr_t)i);
    vfs_synth_node("/proc/net/arp", S_IFREG | 0444, 0, &procnet_ops, (void *)(uintptr_t)4);   /* hub */
}
