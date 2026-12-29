/* net_mcast.h -- hub: IPv4 multicast on the LAN.  A datagram to a group (224.0.0.0/4) goes to the group's own Ethernet
 * address, 01:00:5e and the group's low 23 bits (RFC 1112, 6.4), with TTL 1 as Linux's default (IP_MULTICAST_TTL); before, it went to
 * the gateway's address and nobody heard it (the Govee lamps' scan to 239.255.255.250, SSDP, mDNS).  net_ip.c's netp_ip_out. */
#ifndef NET_MCAST_H
#define NET_MCAST_H
#include <stdint.h>
static inline int netp_mcast(uint32_t dst) { return (dst >> 28) == 0xE; }
static inline void netp_mcast_mac(uint32_t dst, uint8_t *mac)
{
    mac[0] = 0x01; mac[1] = 0x00; mac[2] = 0x5E;
    mac[3] = (uint8_t)((dst >> 16) & 0x7F); mac[4] = (uint8_t)(dst >> 8); mac[5] = (uint8_t)dst;
}
#endif
