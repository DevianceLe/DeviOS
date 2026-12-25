/* dvnet.h -- what ring-3 network programs (user/net: ip,
 * ifconfig, ping, host, nslookup, ntpdate, ss, netstat) get from the kernel
 * beyond Linux's own interfaces.  Ring 3 and the kernel share this header;
 * the layout is an ABI (version field first; add fields only at the end).
 *
 * Linux interfaces the kernel answers (kernel/addons/linux/net_linux.c, ux_sock.c):
 *   - interface ioctls on any socket: SIOCGIFCONF, SIOCGIFNAME, SIOCGIFINDEX,
 *     SIOCGIFFLAGS/SIOCSIFFLAGS (IFF_UP), SIOCGIFADDR/SIOCSIFADDR,
 *     SIOCGIFNETMASK/SIOCSIFNETMASK, SIOCGIFBRDADDR, SIOCGIFHWADDR, SIOCGIFMTU;
 *   - /proc/net/dev, /proc/net/route, /proc/net/tcp, /proc/net/udp;
 *   - ICMP sockets: socket(AF_INET, SOCK_RAW, IPPROTO_ICMP) (receives whole IP
 *     packets: every ICMP message that arrives) and socket(AF_INET,
 *     SOCK_DGRAM, IPPROTO_ICMP) (a "ping socket": receives the ICMP message
 *     without the IP header; the kernel fills the checksum it sends);
 *   - clock_settime(CLOCK_REALTIME) and settimeofday (ntpdate).
 * The device-private ioctls below (Linux's SIOCDEVPRIVATE range) carry the
 * rest: DHCP, link speed, driver, and a static address in one call. */
#ifndef DVNET_H
#define DVNET_H
#include <stdint.h>

#define DVNET_SIOC_INFO    0x89F0   /* ifr_name; ifr_data (offset 16) -> struct dvnet_ifinfo */
#define DVNET_SIOC_DHCP    0x89F1   /* ifr_name: (re)start DHCP */
#define DVNET_SIOC_STATIC  0x89F2   /* ifr_name; offset 16: u32 addr, netmask, gateway, dns (host order);
                                     * gateway 0: the current one when it is on the new subnet, else .1;
                                     * dns 0: the current one, else the gateway */

#define DVNET_DHCP_OFF       0
#define DVNET_DHCP_DISCOVER  1
#define DVNET_DHCP_REQUEST   2
#define DVNET_DHCP_BOUND     3
#define DVNET_DHCP_FAILED    4

struct dvnet_ifinfo {
    uint32_t version;               /* 1 */
    char     name[16];              /* "eth0" */
    char     driver[16];            /* "e1000", "rtl8169" */
    uint16_t pci_vendor, pci_device;
    uint8_t  mac[6];
    uint8_t  admin_up, link_up, full_duplex, dhcp_state, configured, reserved;
    uint16_t mbps;
    uint32_t addr, netmask, gateway;          /* host order */
    uint32_t dns[2];
    uint32_t lease_s, lease_left_s;
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
    uint64_t rx_dropped, tx_errors;
};

#endif /* DVNET_H */
