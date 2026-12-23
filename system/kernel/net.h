/* net.h -- round-3 contract: the network.  Replaces the round-2 kernel/net.h
 * (every declaration that file had is kept, with the same signature, so the
 * base tree's net.c, power.c, hwinfo.c, apps.c and desktop.c still build).
 *
 *           kernel/power.c; kernel/clock.c is in clock.h).
 *
 * ADDRESSES are IPv4 in HOST byte order (10.0.2.2 == 0x0A000202, as in
 * the round-2 net.c); ports in host order.  No IPv6 this round.
 *
 * BLOCKING: net_connect, net_send, net_recv*, net_resolve, net_ping and
 * net_wait_configured block by yielding (task.h) and may only be called from
 * a task; on task 0 they return -EAGAIN unless NET_NONBLOCK is used.  Every
 * blocking call takes a timeout and honours task_request_stop (-EINTR).
 *
 * NAT is fine too), RFC 6298 retransmission timer, a 64 KiB receive window
 * per socket, slow start / congestion avoidance, FIN/RST handling,
 * TIME_WAIT 2 s.  Listening sockets are a stretch goal (-EOPNOTSUPP until
 * then).  UDP: datagrams up to 1472 bytes (no fragmentation).
 *
 * REALHW build on an e1000.  QEMU tests must never give a NIC that MAC.  On
 * ("host=<ip>" and "port=<n>", default 6666); without that file it stays
 * off.  remote.py answers the source of each heartbeat.  For QEMU tests of
 *
 * INTERFACE NAMES: eth0, eth1 ... in PCI order.  Drivers: Intel e1000
 * family (82540EM 8086:100e is QEMU's default NIC; also 100f, 10d3 82574L)
 * 8139 C+).
 *
 * LOG MARKERS other packages and tests rely on:
 *   "net: eth0 <driver> mac <mac> link up <n> Mb/s"
 *   "dhcp: bound <ip>/<prefix> gw <gw> dns <dns> lease <s> s" */
#ifndef NET_H
#define NET_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"          /* ssize_t, errno values */

/* ------------------------------------------------- round-2 API, kept */
/* Bounded: never waits more than ~3 s for a link. */
void net_init(void);
/* Receive, answer, retransmit, send log / screen / heartbeat.  The kloop
 * poller; may also be called directly. */
void net_poll(void);
int  net_busy(void);                /* 1 while there is network work queued */
uint32_t net_key(void);             /* round-2 viewer key, or 0; returns 0 once
                                       the remote viewer's keys go through
                                       input_push_legacy_key (input.h) */
void net_screen_dirty(int x, int y, int w, int h);   /* any CPU; cheap with no viewer */
void net_flush_wait(uint32_t ms);  /* wait for a down link (up to ms), then flush */
void net_flush(void);               /* send the rest of the log (~0.3 s), before a reset */
void net_arm_wol(void);             /* before an ACPI power-off */
void net_status(char *buf, int cap);   /* one line: "eth0 RTL8136 10.0.2.15 100 Mb/s" */
/* Kept so old includes still see it; from round 3 it is DEFINED in debug.c
 * (debug.h), and net.c reads the log through klog_end/klog_read. */
void klog_putc(char c);
/* power.c */
void power_off(void);               /* ACPI S5; returns only if that failed */
void power_reboot(void);            /* 8042 pulse, then 0xCF9, then a triple fault */
void power_request(int reboot);     /* save, the shutdown screen and sound, then power off (0) or reboot (1) */
void power_init(void);              /* the power button and the poweroff command (after proc_init) */

/* Takes no lock that a halted CPU could hold (trylock and give up). Logs nothing. */
void net_panic_flush(uint32_t max_ms);

/* ---------------------------------------------------------- interfaces */
#define NET_IF_MAX 4
#define NET_DHCP_OFF       0
#define NET_DHCP_DISCOVER  1
#define NET_DHCP_REQUEST   2
#define NET_DHCP_BOUND     3
#define NET_DHCP_FAILED    4
struct net_ifinfo {
    char     name[8];               /* "eth0" */
    char     driver[16];            /* "e1000", "rtl8169" */
    uint16_t pci_vendor, pci_device;
    uint8_t  mac[6];
    uint8_t  link_up;
    uint8_t  full_duplex;
    uint16_t mbps;
    uint8_t  dhcp_state;            /* NET_DHCP_* */
    uint8_t  configured;            /* has an address */
    uint32_t addr, netmask, gateway;
    uint32_t dns[2];
    uint32_t lease_s, lease_left_s;
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
    uint64_t rx_dropped, tx_errors;
};
int net_if_count(void);
int net_if_info(int idx, struct net_ifinfo *out);          /* 0 or -ENODEV */
int net_if_up(int idx, int up);                            /* ip link set up/down */
int net_if_admin(int idx);                                 /* 1: set up (ip link), 0: down or no such  */
int net_if_set_static(int idx, uint32_t addr, uint32_t netmask, uint32_t gateway, uint32_t dns);
int net_if_dhcp(int idx);                                  /* (re)start DHCP */
/* Block until some interface has an address and a default route.  0 or
 * -ETIMEDOUT. */
int net_wait_configured(uint32_t timeout_ms);
/* "a.b.c.d" <-> address.  net_parse_ip returns 0 and *ip, or -EINVAL. */
int net_parse_ip(const char *s, uint32_t *ip);
int net_format_ip(uint32_t ip, char *buf, size_t cap);

#define NET_DNS_A     1
#define NET_DNS_CNAME 5
#define NET_DNS_AAAA  28
struct net_dns_rr {
    char     name[256];
    uint16_t type;                  /* NET_DNS_* */
    uint32_t ttl;
    uint32_t a;                     /* A */
    char     cname[256];            /* CNAME target */
};
/* Up to max A addresses for host.  Returns the count (> 0) or -ENOENT
 * (NXDOMAIN or no A record), -ETIMEDOUT, -ENETUNREACH. */
int net_resolve(const char *host, uint32_t *addrs, int max, uint32_t timeout_ms);
/* The raw answer section (for `host`/`nslookup`).  Count or -errno. */
int net_dns_query(const char *name, int type, struct net_dns_rr *out, int max, uint32_t timeout_ms);

/* ---------------------------------------------------------------- ICMP */
/* One echo request (56 data bytes).  0 with the round trip in *rtt_us and
 * the reply's TTL, -ETIMEDOUT, -EHOSTUNREACH. */
int net_ping(uint32_t dst, uint16_t id, uint16_t seq, uint32_t timeout_ms, uint32_t *rtt_us, uint8_t *ttl);

/* ------------------------------------------------------------- sockets */
typedef int net_sock;               /* >= 0 */
#define NET_TCP 1
#define NET_UDP 2
#define NET_NONBLOCK  0x1           /* flags for send/recv */
#define NET_PEEK      0x2
#define NET_SHUT_RD   0
#define NET_SHUT_WR   1
#define NET_SHUT_RDWR 2
#define NET_POLLIN    0x1
#define NET_POLLOUT   0x4
#define NET_POLLERR   0x8
#define NET_POLLHUP   0x10
net_sock net_socket(int type);      /* or -ENOBUFS (at most 64 sockets) */
int net_bind(net_sock s, uint32_t addr, uint16_t port);    /* port 0 = an ephemeral one */
/* TCP: three-way handshake, blocks until ESTABLISHED: 0, -ECONNREFUSED,
 * -ETIMEDOUT, -EHOSTUNREACH.  UDP: sets the default peer. */
int net_connect(net_sock s, uint32_t addr, uint16_t port, uint32_t timeout_ms);
/* TCP: queues all n bytes (blocking while the send buffer is full) and
 * returns n, or a short count with NET_NONBLOCK (-EAGAIN when nothing fit),
 * or -EPIPE / -ECONNRESET.  UDP: one datagram to the default peer. */
ssize_t net_send(net_sock s, const void *buf, size_t n, int flags);
/* > 0 bytes received; 0 = the peer closed (FIN, after all data); -EAGAIN
 * (NET_NONBLOCK, nothing there), -ETIMEDOUT (timeout_ms passed; 0 = wait
 * forever), -ECONNRESET. */
ssize_t net_recv(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms);
ssize_t net_sendto(net_sock s, const void *buf, size_t n, uint32_t addr, uint16_t port);
ssize_t net_recvfrom(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms,
                     uint32_t *addr, uint16_t *port);
int net_shutdown(net_sock s, int how);
int net_close(net_sock s);          /* TCP: FIN, then frees itself after TIME_WAIT */
int net_sock_poll(net_sock s);      /* NET_POLL* readiness now, never blocks */
int net_listen(net_sock s, int backlog);                   /* stretch: -EOPNOTSUPP until done */
net_sock net_accept(net_sock s, uint32_t *addr, uint16_t *port, uint32_t timeout_ms);
struct net_sockinfo {
    int      type;                  /* NET_TCP / NET_UDP */
    int      state;                 /* TCP state, RFC 793 order: 0 CLOSED .. 10 TIME_WAIT */
    uint32_t laddr, raddr;
    uint16_t lport, rport;
    uint32_t rx_queued, tx_queued;
    uint32_t srtt_ms, retransmits;
};
int net_sock_info(net_sock s, struct net_sockinfo *out);
int net_sock_list(net_sock *out, int max);                 /* for `ss`/netstat */

/* ------------------------------------------------- net_linux.c the Linux-facing side for ring-3 network
 * programs (dvnet.h); net_icmp_send and net_icmp_tap are the core's (net_ip.c). */
struct dvnet_ifinfo;
long net_linux_ifreq(uint32_t req, uint8_t *ifr40, struct dvnet_ifinfo *info);   /* 1: copy ifr back */
int  net_linux_ifconf(uint8_t *buf, int cap);                  /* SIOCGIFCONF: bytes */
int  net_icmp_send(uint32_t dst, const void *icmp, int len);   /* an ICMP message to dst */
/* called with every ICMP message that arrives (the whole IP packet); set by
 * the Linux layer's raw/ping sockets, 0 when none */
extern void (*net_icmp_tap)(uint32_t src, const uint8_t *ip, int iplen);

#endif /* NET_H */
