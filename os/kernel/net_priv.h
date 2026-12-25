/* net_priv.h -- internals shared by net.c, net_*.c and e1000.c.
 * Not a contract.
 *
 * Frames are built in caller buffers of NETP_FRAME bytes with the headers in
 * front: an IP payload starts at buf + NETP_IPH (Ethernet 14 + IPv4 20), a
 * UDP payload at buf + NETP_UDPH.  Addresses are host byte order. */
#ifndef NET_PRIV_H
#define NET_PRIV_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "net.h"
#include "pci.h"

#define NETP_FRAME   1514
#define NETP_IPH     34
#define NETP_UDPH    42
#define NETP_MSS     1460
#define NETP_SRC_NONE 1u             /* netp_ip_out/udp_out src: really 0.0.0.0 (DHCP) */

#define NETP_LINK_UP 1
#define NETP_LINK_FD 2               /* full duplex; Mb/s in bits 8+ */
#define NETP_LINK_BUSY 4             /* enough frames wait in the card: bulk senders hold back */
#define NETP_LINK_LATER 8            /* no link yet, and it takes seconds (10 Gbit/s over copper): the start does not wait for it */

struct netp_if;
struct netp_drv {
    const char *name;
    int  (*tx)(struct netp_if *n, const void *frame, int len);   /* 0, or -ENOBUFS */
    int  (*rx)(struct netp_if *n, uint8_t *buf, int cap);        /* a frame's length, 0 = none */
    int  (*rx_ready)(struct netp_if *n);
    int  (*link)(struct netp_if *n);
    void (*wol)(struct netp_if *n);
    void (*phy_dump)(struct netp_if *n, char *buf, int cap);     /* may be 0 */
};

struct module;
struct netp_if {
    struct net_ifinfo i;
    const struct netp_drv *drv;      /* 0 while no driver is attached (a module reloading) */
    struct module *owner;            /* the driver's module (module.h), 0 = built in */
    const struct pci_dev *pdev;      /* the device: a driver attaching to it again gets this interface */
    uint8_t admin_up, static_cfg, link_was;
    uint32_t hwid;                   /* RTL8169 TxConfig (chip version), for the heartbeat */
    uint32_t dhcp_xid, dhcp_server, dhcp_offer;
    uint64_t dhcp_next, dhcp_t1, dhcp_t2, dhcp_end, dhcp_bound_at;
    int dhcp_tries;
};
extern struct netp_if netp_ifs[NET_IF_MAX];
extern int netp_nifs;
extern int netp_tx_off;              /* netfuzz: drop every transmission */

/* net_if.c.  Drivers (modules) attach to the interface of
 * their PCI device: the same one again after a reload or a crash (its name,
 * addresses, DHCP lease, routes and sockets carry on),
 * or a new ethN.  While no driver is attached, frames to send wait in a
 * short queue (sent when one attaches) and the link state is held.  0 when
 * NET_IF_MAX interfaces exist. */
struct netp_if *netp_attach(const struct netp_drv *drv, const struct pci_dev *d, const uint8_t mac[6],
                            struct module *owner);
void netp_detach(struct netp_if *n);
struct netp_if *netp_add_if(const struct netp_drv *drv, const struct pci_dev *d, const uint8_t mac[6]);
int  netp_tx(struct netp_if *n, const void *frame, int len);
int  netp_if_rank(const struct netp_if *n);       /* which interface to use: the highest */
int  netp_deaf(const struct netp_if *n);          /* a link, but its gateway does not answer */
void netp_gw_heard(struct netp_if *n);            /* its gateway answered an ARP request of ours */
void netp_configured(struct netp_if *n);          /* an address was set: gratuitous ARP, NTP */
/* the drivers (e1000.c, net_rtl.c) are modules (module.h) */

/* net_ip.c: Ethernet, ARP, IPv4, ICMP, routing */
void     netp_rx_frame(struct netp_if *n, const uint8_t *f, int len);
uint16_t netp_csum(const void *p, int len, uint32_t sum);
uint32_t netp_pseudo(uint32_t src, uint32_t dst, int proto, int len);
/* route dst: interface, next hop and source address; 0 or -ENETUNREACH */
int  netp_route(uint32_t dst, struct netp_if **n, uint32_t *hop, uint32_t *src);
/* send an IP packet whose payload (len bytes) is at buf + NETP_IPH; src 0 =
 * the route's; n/hop 0 = routed.  ARP-resolves (queues while it waits). */
int  netp_ip_out(struct netp_if *n, uint32_t src, uint32_t dst, uint32_t hop, int proto, uint8_t *buf, int len);
int  netp_udp_out(struct netp_if *n, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                  uint32_t hop, uint8_t *buf, int len);  /* payload at buf + NETP_UDPH */
int  netp_arp_lookup(const struct netp_if *n, uint32_t ip, uint8_t mac[6]);   /* on n (0: any interface) */
void netp_arp_request(struct netp_if *n, uint32_t ip, uint32_t src);
void netp_arp_flush(void);
void netp_ip_tick(uint64_t now);
int  netp_ours(struct netp_if *n, uint32_t ip);  /* n's address, or one it took over */

/* net_switch.c: a lost interface's address moves to another one */
struct netp_if *netp_holder(uint32_t addr);      /* who sends from addr and answers for it, or 0 */
int  netp_lent(const struct netp_if *n, uint32_t addr);       /* n's own address is with another interface */
struct netp_if *netp_home(struct netp_if *n, uint32_t addr);  /* the interface addr belongs to (n holds it) */
void netp_sw_gw(struct netp_if *n, uint32_t tpa);             /* n's gateway answered an ARP request from tpa */
int  netp_sw_ask(struct netp_if *n, int silent, uint64_t now);  /* n's address is lent: ask its gateway in its name; 0: not now */
void netp_sw_tick(uint64_t now);

/* net_sock.c: UDP and TCP sockets */
void netp_udp_input(struct netp_if *n, uint32_t src, uint32_t dst, const uint8_t *u, int len);
void netp_tcp_input(struct netp_if *n, uint32_t src, uint32_t dst, const uint8_t *t, int len);
void netp_sock_tick(uint64_t now);
int  netp_sock_busy(void);
int  netp_sock_count(void);                      /* sockets in use (leak checks) */

/* netd.c: DHCP, DNS and NTP are dv-netd's (ring 3, netctl.h).
 * The dhcp_* fields of struct netp_if stay where they were (module layout);
 * the kernel keeps only dhcp_server and dhcp_end (the lease's end). */
void netd_if_event(struct netp_if *n, int how);    /* NCI_* (netctl.h) */
void netd_dhcp_in(struct netp_if *n, const uint8_t *p, int len);
void netd_lease_tick(uint64_t now);
int  netd_up(void);
int  netd_upcall(uint32_t kind, uint32_t arg, const char *text, void *out, uint32_t cap, uint32_t timeout_ms);
int  netd_notify(uint32_t kind, const char *text);

void netp_test_init(void);

#endif
