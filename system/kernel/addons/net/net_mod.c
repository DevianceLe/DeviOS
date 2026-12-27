/* net_mod.c -- THE MODULE net (net.ko, package mod-net): the network,
 * out of the core.  netmod.h has the design; one translation unit:
 *   net_ip.c    Ethernet, ARP, IPv4, ICMP, routing
 *   net_sock.c  UDP and TCP sockets
 *   net_bridge.c  virtual machines on the network with addresses of their own
 *   net_switch.c  a lost interface: its address and connections move to another
 *   netd.c      dv-netd's channel (DHCP, DNS, NTP), its and dv-wifi's supervisor
 *   netonce.c   network boot once (/proc/netonce, the PC's reboot-net)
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
#include "crypto.h"

#ifndef NETKO_VERSION
#define NETKO_VERSION "1.0"             /* test builds: -DNETKO_VERSION='"1.1"' */
#endif

static struct module *net_self;

/* TCP listen/accept (listening sockets for programs) */
#define NETP_LISTEN 1

#define crypto_chacha20_block net_chacha20_block
#define crypto_chacha20_xor net_chacha20_xor
#define crypto_poly1305_init net_poly1305_init
#define crypto_poly1305_update net_poly1305_update
#define crypto_poly1305_final net_poly1305_final
#define crypto_chachapoly_seal net_chachapoly_seal
#define crypto_chachapoly_open net_chachapoly_open
#include "crypto_chacha.c"
/* and the HMAC (it left the core), over the core's SHA-256 */
#define crypto_hmac_init net_hmac_init
#define crypto_hmac_update net_hmac_update
#define crypto_hmac_final net_hmac_final
#define CRYPTO_HMAC_ONLY
#include "crypto_hash.c"

#include "net_ip.c"
#include "net_sock.c"
#include "net_if.c"
#include "net_switch.c"
#include "net_bridge.c"
#undef P
#if defined(__GNUC__) && !defined(__DEVIOS_CC__)
#pragma GCC push_options
#pragma GCC optimize("O2", "no-tree-loop-distribute-patterns")
#endif
#include "net.c"
#if defined(__GNUC__) && !defined(__DEVIOS_CC__)
#pragma GCC pop_options
#endif
#undef P
#include "netd.c"
#include "netonce.c"
#include "net_why.c"

static const struct net_ops net_ko_ops = {
    .version = NETMOD_VERSION, .size = sizeof(struct net_ops),
    .attach = netp_attach, .detach = netp_detach,
    .flush = net_flush, .flush_wait = net_flush_wait, .panic_flush = net_panic_flush, .arm_wol = net_arm_wol,
    .screen_dirty = net_screen_dirty, .cmdline_reapply = net_cmdline_reapply, .clock_note = netd_clock_note,
    .wifi_signal = netpanel_wifi_signal,
    .if_count = net_if_count, .if_info = net_if_info, .if_admin = net_if_admin, .if_up = net_if_up,
    .if_set_static = net_if_set_static, .if_dhcp = net_if_dhcp, .wait_configured = net_wait_configured,
    .icmp_send = net_icmp_send,
    .socket = net_socket, .bind = net_bind, .connect = net_connect, .send = net_send, .recv = net_recv,
    .sendto = net_sendto, .recvfrom = net_recvfrom, .shutdown = net_shutdown, .close = net_close,
    .sock_poll = net_sock_poll, .listen = net_listen, .accept = net_accept, .sock_info = net_sock_info,
    .sock_list = net_sock_list,
};

static int nm_init(struct module *self)
{
    int how = mod_live_reason(self);
    net_self = self;
    int rc = net_ops_register(self, &net_ko_ops);
    if (rc) return rc;
    net_start(self, how);
    netd_start(self, how);
    netonce_init(self, how);
    big_start(self, how);
    why_start(self);
    br_init(self);
    return 0;
}

static void nm_exit(struct module *self, int handover)
{
    (void)self;
    if (handover) return;                /* a reload: the next version takes over */
    net_ops_unregister();
    vfs_synth_remove(NETCTL_PATH);
    vfs_synth_remove("/proc/netonce");
    vfs_synth_remove("/proc/netmtu");
    vfs_synth_remove("/proc/netwhy");
    vfs_synth_remove(NETBR_STATUS);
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

/* for selftest-net (net_test.c) */
MOD_EXPORT(netp_ifs)
MOD_EXPORT(netp_tx_off)
MOD_EXPORT(netp_arp_flush)
MOD_EXPORT(netp_arp_lookup)
MOD_EXPORT(netp_csum)
MOD_EXPORT(netp_pseudo)
MOD_EXPORT(netp_rx_frame)
MOD_EXPORT(netp_sock_count)
MOD_EXPORT(netp_sock_heap)
MOD_EXPORT(netp_sock_seqs)
MOD_EXPORT(net_poll)
MOD_EXPORT(net_ping)
MOD_EXPORT(net_resolve)
MOD_EXPORT(net_dns_query)
MOD_EXPORT(clock_ntp_sync)
MOD_EXPORT(netp_bridge_ops)             /* netbr.h: linux.ko's /dev/net/tun looks it up */

MOD_INFO_BEGIN("net", NETKO_VERSION, "The network: IP, TCP, UDP, sockets")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = nm_init,
    .exit = nm_exit,
    .hooks = nm_hooks,
MOD_INFO_END
