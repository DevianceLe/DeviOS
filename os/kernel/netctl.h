/* netctl.h -- /dev/netctl, between the kernel's network stack and
 * dv-netd, the ring-3 network daemon (DHCP client, DNS resolver and cache,
 * NTP, the clock's settings and time zones).  Shared by kernel/addons/net/netd.c and
 * user/netd/ (both include it; plain C, no kernel-only types).
 *
 * WHO DOES WHAT (as on Linux: the kernel moves packets, daemons decide).
 *   kernel  the IP stack, sockets, the NIC drivers, the
 *           interface table (an address set here is used at once), the
 *           wall clock and the RTC, the arithmetic of a time-zone rule.
 *   dv-netd the DHCP state machine (it sends and gets DHCP through this
 *           device: the kernel's sockets cannot send from 0.0.0.0), the
 *           DNS resolver and its cache (UDP sockets), SNTP (UDP sockets;
 *           the offset is applied here), /etc/devios/clock.conf and the
 *           zone table.
 * Kernel code that resolves names (net_resolve, net_dns_query) or syncs the
 * clock (clock_ntp_sync) asks dv-netd through this device (an upcall, as
 * Linux's dns_resolver asks request-key); without dv-netd they fail with
 * -ENETUNREACH (DNS) / -EAGAIN (NTP).  An address stays when dv-netd ends:
 * the kernel never drops a lease by itself;
 * the supervisor in netd.c starts dv-netd again and it takes the lease over.
 *
 * WIRE.  Records both ways: u32 op, u32 len (little endian), then len bytes.
 * Every write() carries whole records; read() returns whole records.  One
 * client at a time (a second open gets -EBUSY).  The first record a client
 * writes is NCC_HELLO; the kernel then sends NCE_IF (how NCI_SYNC) for every
 * interface and NCE_CLOCK_REQ for the settings it wants saved since boot. */
#ifndef NETCTL_H
#define NETCTL_H
#include <stdint.h>

#define NETCTL_PATH  "/dev/netctl"
#define NETCTL_PROTO 1
#define NETCTL_MAXREC 8192                /* payload bytes */

/* ------------------------------------------------------- kernel -> dv-netd */
#define NCE_IF       1     /* struct nc_if: an interface's state, and what to do (how) */
#define NCE_DHCP_IN  2     /* struct nc_dhcp_in + the DHCP message (UDP 67 -> 68) */
#define NCE_REQ      3     /* struct nc_req + text: an upcall (answer with NCC_ANSWER) */

#define NCI_SYNC     0     /* dv-netd just said hello: take the interface over */
#define NCI_START    1     /* a driver attached with a link: start DHCP (netp_dhcp_start) */
#define NCI_BACK     2     /* the link came back */
#define NCI_RESTART  3     /* net_if_dhcp / net.dhcp: forget the state, start over */
#define NCI_FLAGS    4     /* only the flags changed (link, admin, static) */

#define NCF_LINK     0x01
#define NCF_ADMIN    0x02
#define NCF_STATIC   0x04
#define NCF_CONF     0x08  /* has an address */
#define NCF_DRV      0x10  /* a driver is attached */
#define NCF_DEAF     0x20  /* a link, but the gateway does not answer */
#define NCF_VPN      0x40  /* windscribe: a VPN interface (tun0): its name servers alone while it has some */

struct nc_if {
    uint32_t idx, how, flags;
    uint8_t  mac[6];
    char     name[8];
    uint8_t  dhcp_state, pad;
    uint32_t addr, netmask, gateway, dns[2];
    uint32_t lease_s, lease_left_s, server;
};

struct nc_dhcp_in { uint32_t idx, len; };    /* then len bytes */

#define NCR_RESOLVE  1     /* text: host name; answer: u32 addresses (count = rc) */
#define NCR_QUERY    2     /* text: name, arg = DNS type; answer: struct net_dns_rr[rc] (net.h) */
#define NCR_NTP      3     /* text: server ("" = the configured one); answer: i64 offset ms */
#define NCR_CLOCK    4     /* text: "tz <zone>" | "hour12 0|1" | "rtc local|utc": save (and apply) a setting */
struct nc_req { uint32_t id, kind, arg, timeout_ms; };   /* then the text, no NUL */

/* ------------------------------------------------------- dv-netd -> kernel */
#define NCC_HELLO    101   /* u32 NETCTL_PROTO */
#define NCC_DHCP_OUT 102   /* struct nc_dhcp_out + the DHCP message: UDP 68 -> 67 */
#define NCC_LEASE    103   /* struct nc_lease: the interface's address (addr 0 = none) */
#define NCC_ANSWER   104   /* struct nc_ans + data */
#define NCC_NTP      105   /* struct nc_ntp: apply an SNTP offset to the wall clock */
#define NCC_CLOCK    106   /* struct nc_clock: the zone (offsets now and next) and the settings; sent again at each change */
#define NCC_TZNAMES  107   /* the zone table's names (kernels; ignored now) */
#define NCC_LOG      108   /* u32 level (KLOG_*), then the text: one kernel log line */

struct nc_dhcp_out {
    uint32_t idx;
    uint32_t bcast;        /* 1: to 255.255.255.255 on idx; 0: unicast to dst, routed */
    uint32_t src;          /* 0: from 0.0.0.0 (no address yet) */
    uint32_t dst;
    uint32_t len;          /* then len bytes */
};

#define NCL_ANNOUNCE 0x01  /* a new or changed address: gratuitous ARP (netp_configured) */
struct nc_lease {
    uint32_t idx, flags;
    uint32_t addr, netmask, gateway, dns[2];
    uint32_t lease_s, lease_left_s, server;
    uint32_t dhcp_state;   /* NET_DHCP_* (net.h) */
};

struct nc_ans { uint32_t id; int32_t rc; uint32_t len; };   /* then len bytes */

struct nc_ntp {
    int64_t  offset_us, delay_us;
    uint32_t server_ip, stratum;
    char     server[64];
};

/* the clock's settings and the zone.  the kernel does not
 * evaluate rules any more: dv-netd sends the offset in effect now, the next
 * change (UTC seconds, 0 none) with the offset after it, and sends the record
 * again once that change has come.  rule[] stays filled for older kernels;
 * a record of NC_CLOCK_V1 bytes (an older dv-netd) carries only the settings. */
struct nc_clock {
    char     tz_name[48];
    uint8_t  rule[64];     /* struct clock_tzrule (sizeof <= 64): what kernels applied */
    uint32_t hour12, rtc_local, tzset;
    int32_t  off_now, off_next;          /* seconds east of UTC */
    int64_t  next_change;
    char     abbr_now[8], abbr_next[8];
    uint32_t dst_now, dst_next;
};
#define NC_CLOCK_V1 124    /* the record up to tzset */

#endif /* NETCTL_H */
