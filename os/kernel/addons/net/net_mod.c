/* net_mod.c -- THE MODULE net (net.ko, package mod-net): the network,
 * out of the core.  netmod.h has the design; one translation unit:
 *   net_ip.c    Ethernet, ARP, IPv4, ICMP, routing
 *   net_sock.c  UDP and TCP sockets
 *   net_if.c    interfaces, the poller
 *   net_bridge.c  virtual machines on the network with addresses of their own
 *   net_switch.c  a lost interface: its address and connections move to another
 *   netd.c      dv-netd's channel (DHCP, DNS, NTP), its and dv-wifi's supervisor
 *   netonce.c   network boot once (/proc/netonce)
 *
 * MOD_F_LIVE: a new version takes over at once with the running one's data;
 * a call that waits inside the old version (a program in recv) ends in the old
 * code, whose image stays.  So the structs those calls share may not change
 * without a new state_version: such a version waits for the next start.
 * The nodes /dev/netctl and /proc/netonce are this module's: a crash in a call
 * is its own, and dv-netd keeps its open file across a reload (vfs.c). */
#include "module.h"
#include "modlive.h"
#include "netmod.h"
#include "netpanel.h"
#include "vfs.h"
#include "netctl.h"

#ifndef NETKO_VERSION
#define NETKO_VERSION "1.0"             /* test builds: -DNETKO_VERSION='"1.1"' */
#endif

static struct module *net_self;

/* TCP listen/accept (listening sockets for programs) */
#define NETP_LISTEN 1

#include "net_lock.c"                  /* smp-net: the network's lock; every task_wait_until below goes through it */
#include "net_ip.c"
#define netp_tcp_input netp_tcp_input_raw     /* net_fast.c's netp_tcp_input calls it, then kicks the socket's threads */
#include "net_sock.c"
#undef netp_tcp_input
#include "net_if.c"
#include "net_switch.c"
#define netp_bridge_ops netp_bridge_ops_raw   /* net_fast.c's tables call these with the network's lock */
#include "net_bridge.c"
#undef netp_bridge_ops
#define netp_vpn_ops netp_vpn_ops_raw
#include "net_vpn.c"
#undef netp_vpn_ops
#include "netd.c"
#include "netonce.c"
#include "net_why.c"
#include "net_fast.c"

/* smp-net: every call with the network's lock (net_fast.c's _nl wrappers) */
static const struct net_ops net_ko_ops = {
    .version = NETMOD_VERSION, .size = sizeof(struct net_ops),
    .attach = netp_attach_nl, .detach = netp_detach_nl,
    .arm_wol = net_arm_wol_nl, .cmdline_reapply = net_cmdline_reapply_nl, .clock_note = netd_clock_note_nl,
    .wifi_signal = netpanel_wifi_signal_nl,
    .if_count = net_if_count_nl, .if_info = net_if_info_nl, .if_admin = net_if_admin_nl, .if_up = net_if_up_nl,
    .if_set_static = net_if_set_static_nl, .if_dhcp = net_if_dhcp_nl, .wait_configured = net_wait_configured_nl,
    .icmp_send = net_icmp_send_nl,
    .socket = net_socket_nl, .bind = net_bind_nl, .connect = net_connect_nl, .send = net_send_nl, .recv = net_recv_nl,
    .sendto = net_sendto_nl, .recvfrom = net_recvfrom_nl, .shutdown = net_shutdown_nl, .close = net_close_nl,
    .sock_poll = net_sock_poll_nl, .listen = net_listen_nl, .accept = net_accept_nl, .sock_info = net_sock_info_nl,
    .sock_list = net_sock_list_nl,
};

static int nm_init(struct module *self)
{
    int how = mod_live_reason(self);
    net_self = self;
    nl_find_bkl();                       /* smp-net: before any entry can come (net_lock.c) */
    int rc = net_ops_register(self, &net_ko_ops);
    if (rc) return rc;
    net_start(self, how);
    netd_start(self, how);
    netonce_init(self, how);
    big_start(self, how);
    why_start(self);
    br_init(self);
    vpn_init(self);
    nf_start(self, how);                 /* smp-net: the network's CPU, /proc/netfast, linux.ko's table */
    return 0;
}

static void nm_exit(struct module *self, int handover)
{
    (void)self;
    nf_end(handover);                    /* smp-net: the network's CPU ends in this version's code */
    if (handover) return;                /* a reload: the next version takes over */
    net_ops_unregister();
    vfs_synth_remove(NETCTL_PATH);
    vfs_synth_remove("/proc/netonce");
    vfs_synth_remove("/proc/netmtu");
    vfs_synth_remove("/proc/netwhy");
    vfs_synth_remove(NETBR_STATUS);
    vfs_synth_remove(NETVPN_STATUS);
}

/* modunload: never; interfaces, open sockets and dv-netd hold its state */
static int nm_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    if (reload) return 0;
    strlcpy(msg, "the network runs in it (modreload net swaps in another version)", (size_t)cap);
    return -EBUSY;
}
static const struct mod_hook nm_hooks[] = { { "busy", (const void *)nm_busy }, { 0, 0 } };

/* for test add-ons */
MOD_EXPORT(netp_ifs)
MOD_EXPORT(netp_tx_off)
MOD_EXPORT(netp_arp_flush)
MOD_EXPORT(netp_arp_lookup)
MOD_EXPORT(netp_csum)
MOD_EXPORT(netp_pseudo)
MOD_EXPORT(netp_rx_frame)
MOD_EXPORT(netp_sock_count)
MOD_EXPORT(netp_sock_heap)
MOD_EXPORT(netp_sock_grows)              /* linux.ko's fence: the socket table grows (socks-grow) */
MOD_EXPORT(netp_sock_seqs)
MOD_EXPORT(net_poll)
MOD_EXPORT(net_ping)
MOD_EXPORT(net_resolve)
MOD_EXPORT(net_dns_query)
MOD_EXPORT(clock_ntp_sync)
MOD_EXPORT(netp_bridge_ops)             /* netbr.h: linux.ko's /dev/net/tun looks it up */
MOD_EXPORT(netp_vpn_ops)                /* netvpn.h: linux.ko's IFF_TUN, netlink and SO_MARK look it up */
MOD_EXPORT(netp_fast_tab)               /* netfast.h: linux.ko's lanes for TCP (smp-net) */

MOD_INFO_BEGIN("net", NETKO_VERSION, "The network: IP, TCP, UDP, sockets")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = nm_init,
    .exit = nm_exit,
    .hooks = nm_hooks,
MOD_INFO_END
