/* nethook.c -- the core's side of the network module (netmod.h has the design). Each function here is a name
 * the core or another module calls; net.ko does the work. */
#include "klib.h"
#include "debug.h"
#include "netmod.h"
#include "modlive.h"

static const struct net_ops *ops;

void (*net_icmp_tap)(uint32_t src, const uint8_t *ip, int iplen);    /* linux.ko sets it, net.ko calls it */
int netp_viewer_on;                      /* net.ko: a viewer watches the screen (net_screen_dirty is on every draw) */

/* interfaces, sockets and dv-netd hold its state: a version with other data waits for the next start */
static int nm_busy(char *msg, int cap) { strlcpy(msg, "the network runs in it", (size_t)cap); return ops != 0; }
static const struct mod_live_ops nm_live = { 0, 0, nm_busy };

int net_ops_register(struct module *self, const struct net_ops *o)
{
    if (o->version != NETMOD_VERSION || o->size != sizeof *o) {
        klog(KLOG_ERR, "net: net.ko speaks version %u to this core's %u: not used", o->version, NETMOD_VERSION);
        return -EPROTO;
    }
    ops = o;
    return mod_live_register(mod_name(self), &nm_live);
}
void net_ops_unregister(void) { ops = 0; }

int net_format_ip(uint32_t ip, char *buf, size_t cap)
{
    return ksnprintf(buf, cap, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
}

#define VOID(name, op, args, call) void name args { if (ops) ops->op call; }
#define RET(type, name, op, args, call, none) type name args { return ops ? ops->op call : (type)(none); }

RET(struct netp_if *, netp_attach, attach, (const struct netp_drv *v, const struct pci_dev *d, const uint8_t mac[6], struct module *m), (v, d, mac, m), 0)
RET(struct netp_if *, netp_add_if, attach, (const struct netp_drv *v, const struct pci_dev *d, const uint8_t mac[6]), (v, d, mac, 0), 0)
VOID(netp_detach, detach, (struct netp_if *n), (n))
VOID(net_flush, flush, (void), ())
VOID(net_flush_wait, flush_wait, (uint32_t ms), (ms))
VOID(net_panic_flush, panic_flush, (uint32_t ms), (ms))
VOID(net_arm_wol, arm_wol, (void), ())
void net_screen_dirty(int x, int y, int w, int h) { if (netp_viewer_on && ops) ops->screen_dirty(x, y, w, h); }
VOID(net_cmdline_reapply, cmdline_reapply, (void), ())
VOID(netd_clock_note, clock_note, (const char *what), (what))
RET(int, netpanel_wifi_signal, wifi_signal, (void), (), 0)
RET(int, net_if_count, if_count, (void), (), 0)
RET(int, net_if_info, if_info, (int i, struct net_ifinfo *out), (i, out), -ENODEV)
RET(int, net_if_admin, if_admin, (int i), (i), 0)
RET(int, net_if_up, if_up, (int i, int up), (i, up), -ENODEV)
RET(int, net_if_set_static, if_set_static, (int i, uint32_t a, uint32_t m, uint32_t g, uint32_t d), (i, a, m, g, d), -ENODEV)
RET(int, net_if_dhcp, if_dhcp, (int i), (i), -ENODEV)
RET(int, net_wait_configured, wait_configured, (uint32_t ms), (ms), -ENETDOWN)
RET(int, net_icmp_send, icmp_send, (uint32_t dst, const void *p, int n), (dst, p, n), -ENETDOWN)
RET(net_sock, net_socket, socket, (int type), (type), -ENETDOWN)
RET(int, net_bind, bind, (net_sock s, uint32_t a, uint16_t p), (s, a, p), -ENETDOWN)
RET(int, net_connect, connect, (net_sock s, uint32_t a, uint16_t p, uint32_t ms), (s, a, p, ms), -ENETDOWN)
RET(ssize_t, net_send, send, (net_sock s, const void *b, size_t n, int f), (s, b, n, f), -ENETDOWN)
RET(ssize_t, net_recv, recv, (net_sock s, void *b, size_t n, int f, uint32_t ms), (s, b, n, f, ms), -ENETDOWN)
RET(ssize_t, net_sendto, sendto, (net_sock s, const void *b, size_t n, uint32_t a, uint16_t p), (s, b, n, a, p), -ENETDOWN)
RET(ssize_t, net_recvfrom, recvfrom, (net_sock s, void *b, size_t n, int f, uint32_t ms, uint32_t *a, uint16_t *p), (s, b, n, f, ms, a, p), -ENETDOWN)
RET(int, net_shutdown, shutdown, (net_sock s, int how), (s, how), -ENETDOWN)
RET(int, net_close, close, (net_sock s), (s), 0)
RET(int, net_sock_poll, sock_poll, (net_sock s), (s), NET_POLLERR | NET_POLLHUP)
RET(int, net_listen, listen, (net_sock s, int n), (s, n), -ENETDOWN)
RET(net_sock, net_accept, accept, (net_sock s, uint32_t *a, uint16_t *p, uint32_t ms), (s, a, p, ms), -ENETDOWN)
RET(int, net_sock_info, sock_info, (net_sock s, struct net_sockinfo *o), (s, o), -EBADF)
RET(int, net_sock_list, sock_list, (net_sock *o, int max), (o, max), 0)
