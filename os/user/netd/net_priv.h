/* user/netd/net_priv.h -- the slice of kernel/net_priv.h that the
 * DHCP client and the resolver (net_dhcp.c, net_dns.c, moved here from the
 * kernel) were written against, for dv-netd in ring 3.  The quotes in their
 * `#include "net_priv.h"` find this file first.
 *
 * netp_ifs[] mirrors the kernel's interface table (same indexes), filled from
 * NCE_IF records; what the DHCP code writes into it goes back to the kernel
 * as NCC_LEASE (dv_netd.c compares after every call).  netp_udp_out sends a
 * DHCP message through /dev/netctl (NCC_DHCP_OUT); the sockets of net.h
 * (net_socket ...) are Linux UDP sockets (netd_sys.c). */
#ifndef NETD_NET_PRIV_H
#define NETD_NET_PRIV_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "net.h"

#define NETP_FRAME   1514
#define NETP_IPH     34
#define NETP_UDPH    42
#define NETP_SRC_NONE 1u             /* from 0.0.0.0 (DHCP) */

struct netp_if {
    struct net_ifinfo i;
    uint8_t admin_up, static_cfg, link_was, has_drv, deaf;
    uint8_t vpn;                     /* windscribe: a VPN interface (NCF_VPN): its name servers alone */
    uint32_t dhcp_xid, dhcp_server, dhcp_offer;
    uint64_t dhcp_next, dhcp_t1, dhcp_t2, dhcp_end, dhcp_bound_at;
    int dhcp_tries;
    int announce;                    /* netp_configured was called: NCL_ANNOUNCE with the next push */
};
extern struct netp_if netp_ifs[NET_IF_MAX];
extern int netp_nifs;

int  netp_udp_out(struct netp_if *n, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                  uint32_t hop, uint8_t *buf, int len);    /* DHCP only: payload at buf + NETP_UDPH */
void netp_configured(struct netp_if *n);

/* net_dhcp.c */
void netp_dhcp_input(struct netp_if *n, const uint8_t *p, int len);
void netp_dhcp_tick(struct netp_if *n, uint64_t now);
void netp_dhcp_start(struct netp_if *n);
void netp_dhcp_link_back(struct netp_if *n);
void netp_dhcp_stop(struct netp_if *n);         /* a fixed address */
void netp_dhcp_name(const char *t);                      /* the name the router hears; a new one renews at once */
void netp_dhcp_adopt(struct netp_if *n);       /* a lease the kernel already holds */
/* net_dns.c */
void netp_dns_flush(void);
void netp_direct_look(uint64_t now);      /* net_direct.c, what stays out of the VPN */

/* dv_netd.c */
void netd_lock(void);                          /* the resolver's cache, between its threads */
void netd_unlock(void);

#endif
