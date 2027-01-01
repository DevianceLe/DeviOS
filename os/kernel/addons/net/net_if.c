/* net_if.c -- (part of the module net.ko: netmod.h, net_mod.c)
 * the network's front door (net.h): finding the NICs, the
 * interface table and the poller.
 *
 * Drivers: e1000.c (Intel, QEMU's default NIC) and net_rtl.c (Realtek, the
 * RTL8136 family).  The stack is in net_ip.c (Ethernet, ARP, IPv4, ICMP),
 * net_sock.c (UDP, TCP); netd.c talks to dv-netd (ring 3: the DHCP client,
 * the resolver, NTP; user/netd, netctl.h); what the ring-3 network commands
 * use (user/net, /usr/bin/dvnet) in net_linux.c. */
#include <stdint.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "input.h"
#include "pci.h"
#include "vga.h"
#include "net_priv.h"
#include "netctl.h"          /* NCI_* */
#include "module.h"
#include "netonce.h"
/* usb.h no longer needed (the USB rescan is usbcore's) */
#include "vfs.h"
#include "mem.h"

struct netp_if netp_ifs[NET_IF_MAX];
int netp_nifs, netp_tx_off;

/* ------------------------------------------------------------ interfaces */
static void first_attach(struct netp_if *n);
static void why_tick(uint64_t now);              /* net_why.c */
static int netp_tx_card(struct netp_if *n, const void *frame, int len);
static void txq_flush(struct netp_if *n, int send);

/* A driver (a module) attaches to its PCI device's interface:
 * the same one after a reload or a crash, so eth0 keeps its name, address,
 * lease, routes and sockets; else a new ethN, brought up
 * at once (boot, or a USB NIC that enumerates late). */
struct netp_if *netp_attach(const struct netp_drv *drv, const struct pci_dev *d, const uint8_t mac[6],
                            struct module *owner)
{
    struct netp_if *n = 0;
    for (int i = 0; i < netp_nifs && !n; i++)
        if (netp_ifs[i].pdev == d && !netp_ifs[i].drv) n = &netp_ifs[i];
    if (n) {
        int moved = memcmp(n->i.mac, mac, 6) != 0;
        n->drv = drv;
        n->owner = owner;
        strlcpy(n->i.driver, drv->name, sizeof n->i.driver);
        big_attach(n);
        if (moved) memcpy(n->i.mac, mac, 6);
        klog(KLOG_INFO, "net: %s attached to %s again (%s%s)", n->i.name, drv->name,
             n->i.link_up ? "link held" : "no link", moved ? ", new MAC" : "");
        txq_flush(n, 1);
        return n;
    }
    if (netp_nifs >= NET_IF_MAX) return 0;
    n = &netp_ifs[netp_nifs];
    memset(n, 0, sizeof *n);
    ksnprintf(n->i.name, sizeof n->i.name, "eth%d", netp_nifs);
    strlcpy(n->i.driver, drv->name, sizeof n->i.driver);
    n->i.pci_vendor = d->vendor; n->i.pci_device = d->device;
    memcpy(n->i.mac, mac, 6);
    n->drv = drv;
    n->owner = owner;
    n->pdev = d;
    n->admin_up = 1;
    netp_nifs++;
    first_attach(n);
    return n;
}

/* The driver lets go (its remove: an unload or a reload).  The interface and
 * everything on it stay; frames sent meanwhile wait (netp_tx). */
void netp_detach(struct netp_if *n)
{
    if (!n || !n->drv) return;
    n->drv = 0;
    n->owner = 0;
    more_fn[n - netp_ifs] = 0;
}

/* ---- the driver's operations, through its module's guard (module.h) */
static int d_tx(struct netp_if *n, const void *frame, int len)
{
    NL_HELD();
    if (!n->drv) return -ENETDOWN;
    return (int)mod_call(n->owner, (const void *)(uintptr_t)n->drv->tx, (long)(uintptr_t)n, (long)(uintptr_t)frame, len, 0);
}
/* several frames in a row for a fast card: 1 before them, 0 after them (it hears of them together) */
void netp_more(struct netp_if *n, int on)
{
    const void *fn = more_fn[n - netp_ifs];
    if (fn && n->drv) mod_call(n->owner, fn, (long)(uintptr_t)n, on, 0, 0);
}
static int d_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    NL_HELD();
    if (!n->drv) return 0;
    int r = (int)mod_call(n->owner, (const void *)(uintptr_t)n->drv->rx, (long)(uintptr_t)n, (long)(uintptr_t)buf, cap, 0);
    return r < 0 ? 0 : r;
}
static int d_rx_ready(struct netp_if *n)
{
    if (!n->drv) return 0;
    return (int)mod_call(n->owner, (const void *)(uintptr_t)n->drv->rx_ready, (long)(uintptr_t)n, 0, 0, 0) > 0;
}

/* frames sent while no driver is attached (a module reloading): sent when one is */
#define TXQ 16
static uint8_t txq[TXQ][NETP_FRAME];
static int txq_len[TXQ], txq_n;
static struct netp_if *txq_if[TXQ];

static void txq_flush(struct netp_if *n, int send)
{
    int k = 0;
    for (int i = 0; i < txq_n; i++) {
        if (txq_if[i] != n) {
            if (k != i) { memcpy(txq[k], txq[i], (size_t)txq_len[i]); txq_len[k] = txq_len[i]; txq_if[k] = txq_if[i]; }
            k++;
        } else if (send && n->drv && !d_tx(n, txq[i], txq_len[i])) {
            n->i.tx_packets++;
            n->i.tx_bytes += (uint64_t)txq_len[i];
        }
    }
    txq_n = k;
}

static struct netp_if *br_if;                    /* net_bridge.c: the card with virtual machines on it, or 0 */
static int br_rx(const uint8_t *f, int len);
static int br_tx(const uint8_t *f, int len);
static void br_tick(void);

static int vpn_blocks(struct netp_if *n, const uint8_t *f, int len);     /* windscribe, net_vpn.c: the kill switch */
static void vpn_tick(uint64_t now);
int netp_tx(struct netp_if *n, const void *frame, int len)
{
    if (netp_tx_off || !n->admin_up) return 0;
    if (vpn_blocks(n, frame, len)) return 0;
    if (n == br_if && br_tx(frame, len)) return 0;
    return netp_tx_card(n, frame, len);
}

static int netp_tx_card(struct netp_if *n, const void *frame, int len)
{
    if (netp_tx_off || !n->admin_up) return 0;
    if (!n->drv) {
        if (txq_n < TXQ && len > 0 && len <= NETP_FRAME) {
            memcpy(txq[txq_n], frame, (size_t)len);
            txq_len[txq_n] = len;
            txq_if[txq_n++] = n;
            return 0;
        }
        n->i.tx_errors++;
        return -ENOBUFS;
    }
    int rc = d_tx(n, frame, len);
    if (rc) { n->i.tx_errors++; return rc; }
    n->i.tx_packets++;
    n->i.tx_bytes += (uint64_t)len;
    return 0;
}

static int link_update(struct netp_if *n)                    /* what the driver said, 0 without one */
{
    if (!n->drv) return 0;                                   /* detached: hold the last state */
    int l = (int)mod_call(n->owner, (const void *)(uintptr_t)n->drv->link, (long)(uintptr_t)n, 0, 0, 0);
    if (l < 0) return 0;
    n->i.link_up = l & NETP_LINK_UP;
    n->i.full_duplex = !!(l & NETP_LINK_FD);
    n->i.mbps = (uint16_t)(l & NETP_LINK_UP ? l >> 8 : 0);
    return l;
}

static int fmt_mac(const uint8_t *m, char *b)
{
    return ksnprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* NTP after the first address is dv-netd's now */
void netp_configured(struct netp_if *n)
{
    netp_arp_request(n, n->i.addr, n->i.addr);              /* gratuitous ARP */
}

int net_if_count(void) { return netp_nifs; }
int net_if_info(int idx, struct net_ifinfo *out)
{
    if (idx < 0 || idx >= netp_nifs) return -ENODEV;
    link_update(&netp_ifs[idx]);
    *out = netp_ifs[idx].i;
    return 0;
}
int net_if_admin(int idx) { return idx >= 0 && idx < netp_nifs ? netp_ifs[idx].admin_up : 0; }
int net_if_up(int idx, int up)
{
    if (idx < 0 || idx >= netp_nifs) return -ENODEV;
    netp_ifs[idx].admin_up = (uint8_t)!!up;
    netd_if_event(&netp_ifs[idx], NCI_FLAGS);
    return 0;
}
int net_if_set_static(int idx, uint32_t addr, uint32_t netmask, uint32_t gateway, uint32_t dns)
{
    if (idx < 0 || idx >= netp_nifs) return -ENODEV;
    struct netp_if *n = &netp_ifs[idx];
    n->static_cfg = 1;
    n->i.addr = addr; n->i.netmask = netmask; n->i.gateway = gateway;
    n->i.dns[0] = dns; n->i.dns[1] = 0;
    n->i.configured = addr != 0;
    n->i.dhcp_state = NET_DHCP_OFF;
    n->i.lease_s = n->i.lease_left_s = 0;
    if (addr) netp_configured(n);
    netd_if_event(n, NCI_FLAGS);                            /* dv-netd leaves it alone */
    return 0;
}
/* (re)start DHCP: dv-netd's */
int net_if_dhcp(int idx)
{
    if (idx < 0 || idx >= netp_nifs) return -ENODEV;
    struct netp_if *n = &netp_ifs[idx];
    n->static_cfg = 0;
    netd_if_event(n, NCI_RESTART);
    return netd_up() ? 0 : -ENOTCONN;
}
static int any_configured(void *a)
{
    (void)a;
    for (int i = 0; i < netp_nifs; i++)
        if (netp_ifs[i].i.configured && netp_ifs[i].i.gateway &&
            (netp_ifs[i].static_cfg || netp_ifs[i].i.dhcp_state == NET_DHCP_BOUND)) return 1;
    return 0;
}
int net_wait_configured(uint32_t timeout_ms)
{
    if (any_configured(0)) return 0;
    return task_wait_until(any_configured, 0, timeout_ms);
}

/* ------------------------------------------------------------ the poller */
static int in_poll;
static uint8_t rxf[2048];

static void rx_all(int budget)
{
    for (int i = 0; i < netp_nifs; i++) {
        if (nf_owns(&netp_ifs[i])) continue;                     /* net-10g: the network's CPU takes this card's frames (net_fast.c) */
        for (int b = 0; b < budget; b++) {
            uint8_t *f = big_mtu[i] ? big_rx : rxf;
            int len = d_rx(&netp_ifs[i], f, big_mtu[i] ? (int)sizeof big_rx : (int)sizeof rxf);
            if (len <= 0) break;
            if (&netp_ifs[i] == br_if && !br_rx(f, len)) continue;     /* a virtual machine's */
            netp_rx_frame(&netp_ifs[i], f, len);
        }
    }
}

/* when a link comes back after a drop the
 * network is set up again at once: stale ARP entries go, DHCP runs again
 * (or the static address is announced with a gratuitous
 * ARP), TCP connections retransmit now instead of at their backed-off
 * timer, and once the gateway answers ARP the updater checks at once.
 * "net: link back, network ready in N ms" is logged then. */
void netp_sock_link_back(uint64_t now);
void update_net_back(void);              /* devupd.c (the core) */
static uint64_t back_t0, back_ask;       /* since when; when the gateway is asked next */
static struct netp_if *back_if;
static void link_back(struct netp_if *n, uint64_t now)
{
    arp_flush_if(n);
    if (n->i.configured && n->static_cfg) netp_configured(n);
    else netd_if_event(n, NCI_BACK);                        /* dv-netd checks the lease */
    if (n->i.configured && n->i.gateway) netp_arp_request(n, n->i.gateway, n->i.addr);
    netp_sock_link_back(now);
    back_t0 = now ? now : 1; back_if = n;
    back_ask = now + 1000;
}
static void back_check(uint64_t now)
{
    struct netp_if *n = back_if;
    uint32_t hop = n && n->i.configured ? n->i.gateway : 0;
    if (n && n->i.link_up && hop && netp_arp_lookup(n, hop, 0)) {
        klog(KLOG_INFO, "net: link back, network ready in %llu ms", (unsigned long long)(now - back_t0));
        back_t0 = 0;
        netp_sock_link_back(now);
        update_net_back();
    } else if (now - back_t0 > 30000) {
        klog(KLOG_WARN, "net: link back, but no answer from the gateway after 30 s");
        back_t0 = 0;
    } else if (n && n->i.link_up && hop && now >= back_ask) {
        /* once a second.  It was "in the first 20 ms of each second", which is every pass of the main loop in them:
         * The test laptop's Wi-Fi sent 4400 requests in 30 s beside the cable */
        back_ask = now + 1000;
        netp_arp_request(n, hop, n->i.addr);
    }
}

/* a link that is up can still carry nothing.  (Build
 * 215) the test laptop's bad cable had a link and a lease for 15 minutes while most
 * or all frames on it were lost; Wi-Fi worked beside it, but the wire ranks
 * first, so the update checks went into the wire.
 * While two or more interfaces are up with a gateway, each asks its gateway
 * by ARP every GW_MS; one that misses GW_BAD of its last 8 ranks below one
 * that answers, until all 8 are answered again (16 s).  A link that
 * comes back beside a working one starts at the bottom: it has to answer
 * first (the wire also drops about 1 s after each link-up).  When none
 * answers (the router is off) the order is as before. */
#define GW_MS  2000
#define GW_BAD 4
static struct { uint8_t miss, waiting, deaf; } gwh[NET_IF_MAX];      /* miss: the last 8, a bit each */
static uint64_t gw_next;
static int gw_usable(const struct netp_if *n)
{
    return n->drv && n->admin_up && n->i.link_up && n->i.configured && n->i.gateway;
}
int netp_if_rank(const struct netp_if *n)
{
    int up = n->i.link_up && n->link_was;        /* up once net_poll saw it come back (gw_link_back) */
    return (up ? 4 : 0) + (up && !gwh[n - netp_ifs].deaf ? 2 : 0) + (n->i.name[0] != 'w');
}
void netp_gw_heard(struct netp_if *n) { gwh[n - netp_ifs].waiting = 0; }
static void gw_link_back(struct netp_if *n)
{
    int other = 0;
    for (int i = 0; i < netp_nifs; i++) if (&netp_ifs[i] != n && gw_usable(&netp_ifs[i]) && !gwh[i].deaf) other = 1;
    gwh[n - netp_ifs].waiting = 0;
    gwh[n - netp_ifs].deaf = (uint8_t)other;
    gwh[n - netp_ifs].miss = other ? 0xff : 0;
}
int netp_deaf(const struct netp_if *n) { return gwh[n - netp_ifs].deaf; }
static void gw_watch(uint64_t now)
{
    int up = 0;
    for (int i = 0; i < netp_nifs; i++) up += gw_usable(&netp_ifs[i]);
    if (up < 2)                                              /* the only one left: used at once, whatever was said about it */
        for (int i = 0; i < netp_nifs; i++) {
            int was = gwh[i].deaf;
            gwh[i].waiting = gwh[i].miss = gwh[i].deaf = 0;
            if (was) netd_if_event(&netp_ifs[i], NCI_FLAGS);
        }
    if (now < gw_next) return;
    gw_next = now + GW_MS;
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (up < 2 || !gw_usable(n)) { gwh[i].waiting = 0; continue; }
        gwh[i].miss = (uint8_t)(gwh[i].miss << 1 | gwh[i].waiting);
        int bad = 0;
        for (int b = 0; b < 8; b++) bad += gwh[i].miss >> b & 1;
        if (!gwh[i].deaf && bad >= GW_BAD) {
            gwh[i].deaf = 1;
            klog(KLOG_WARN, "net: %s has a link but its gateway does not answer: other interfaces go first", n->i.name);
            netd_if_event(n, NCI_FLAGS);
        } else if (gwh[i].deaf && !gwh[i].miss) {
            gwh[i].deaf = 0;
            klog(KLOG_INFO, "net: %s: its gateway answers", n->i.name);
            netd_if_event(n, NCI_FLAGS);
        }
        int silent = gwh[i].waiting;
        gwh[i].waiting = 1;
        if (!netp_sw_ask(n, silent, now)) netp_arp_request(n, n->i.gateway, n->i.addr);
    }
}

void net_poll(void)
{
    static uint64_t last_link, last_ip;
    if (!in_poll) {
        in_poll = 1;
        uint64_t now = clock_ms();
        nf_drain();    /* smp-net: what the network's CPU left to the main loop, first (net_fast.c) */
        rx_all(512);   /* drain the whole rx ring per poll (NRX is 512) */
        nf_ntouch = 0;
        if (now - last_link >= 500) {
            nf_tick(now);                                    /* smp-net: the network's CPU */
            last_link = now;
            for (int i = 0; i < netp_nifs; i++) {
                struct netp_if *n = &netp_ifs[i];
                link_update(n);
                if (n->i.link_up != n->link_was) {
                    klog(KLOG_INFO, "net: %s link %s%s%d Mb/s", n->i.name, n->i.link_up ? "up " : "down", n->i.link_up ? "" : " ", n->i.mbps);
                    if (n->i.link_up) { gw_link_back(n); link_back(n, now); }
                    else netd_if_event(n, NCI_FLAGS);       /* dv-netd's DNS prefers linked servers */
                }
                n->link_was = n->i.link_up;
            }
            br_tick();
            big_tick(now);
            why_tick(now);
            gw_watch(now);
            netp_sw_tick(now);                               /* a lost interface's address moves */
            vpn_tick(now);                                   /* windscribe: the kill switch's wait for a VPN */
        }
        if (back_t0) back_check(now);
        if (now - last_ip >= 50) { last_ip = now; netp_ip_tick(now); netp_sw_tick(now); }
        netd_lease_tick(now);                                /* DHCP itself is dv-netd's */
        netp_sock_tick(now);
        in_poll = 0;
    }
}
/* the re-check of empty USB root ports for the test laptop's
 * RTL8152 ("net: usb rescan ...") went with the USB core into usbcore.c */
static int net_kloop(void *arg) { (void)arg; nl_enter(); net_poll(); int b = net_busy(); nl_leave(); return b; }

int net_busy(void)
{
    if (nf_dq_waiting()) return 1;
    for (int i = 0; i < netp_nifs; i++) if (!nf_owns(&netp_ifs[i]) && d_rx_ready(&netp_ifs[i])) return 1;
    return netp_sock_busy() != 0;
}

/* ------------------------------------------------------------ static IP
 * cmdline net.static=<ip> [net.mask=<mask>] [net.gw=<gw>] [net.dns=<dns>]
 * [net.static.if=<name>]: pin an interface to a fixed address and keep DHCP
 * off it; net.dhcp brings DHCP back. */
static uint32_t net_cmdline_ip(const char *key, uint32_t dflt)
{
    const char *v = kcmdline_get(key);
    if (!v || !*v) return dflt;
    uint32_t a = 0;
    return net_parse_ip(v, &a) ? dflt : a;
}
static void net_apply_static(void)
{
    const char *s = kcmdline_get("net.static");
    if (!s || !*s) return;
    struct netp_if *n = 0;
    const char *want = kcmdline_get("net.static.if");
    for (int i = 0; i < netp_nifs; i++)
        if (!want || !strcmp(netp_ifs[i].i.name, want)) { n = &netp_ifs[i]; break; }
    if (!n) n = &netp_ifs[0];
    if (!n || !n->drv) { klog(KLOG_WARN, "net: net.static: no interface to pin"); return; }
    uint32_t addr = 0;
    if (net_parse_ip(s, &addr)) { klog(KLOG_WARN, "net: net.static: bad address \"%s\"", s); return; }
    uint32_t mask = net_cmdline_ip("net.mask", 0xFFFFFF00u);
    uint32_t gw = net_cmdline_ip("net.gw", n->i.gateway);
    uint32_t dns = net_cmdline_ip("net.dns", n->i.dns[0]);
    net_if_set_static((int)(n - netp_ifs), addr, mask, gw, dns);
    klog(KLOG_INFO, "net: %s pinned to a static address; DHCP off (net.static)", n->i.name);
}
/* Re-apply the network policy from the command line once it is known: on a real
 * machine the command line only arrives with /etc/devios/cmdline at desktop up,
 * so this pins the static address (or brings DHCP back under net.dhcp) then. */
void net_cmdline_reapply(void)
{
    if (kcmdline_get("net.static")) { net_apply_static(); return; }
    if (kcmdline_get("net.dhcp")) {
        struct netp_if *n = netp_nifs ? &netp_ifs[0] : 0;
        if (n && n->drv && n->i.link_up) { n->static_cfg = 0; netd_if_event(n, NCI_RESTART); }
    }
}

/* An interface's first driver: wait a little for the link (as net_init did
 * before drivers were modules), log it, DHCP. */
static void first_attach(struct netp_if *n)
{
    char m[18];
    uint64_t t0 = clock_ms();
    if (!kcmdline_has("net.nowait"))
        for (int l = link_update(n); !n->i.link_up && !(l & NETP_LINK_LATER) && n->drv && clock_ms() - t0 < 3000; l = link_update(n)) delay_us(10000);
    fmt_mac(n->i.mac, m);
    n->link_was = n->i.link_up;
    if (n->i.link_up)
        klog(KLOG_INFO, "net: %s %s mac %s link up %d Mb/s %s duplex", n->i.name, n->i.driver, m, n->i.mbps,
             n->i.full_duplex ? "full" : "half");
    else
        klog(KLOG_INFO, "net: %s %s mac %s no link yet (will keep checking)", n->i.name, n->i.driver, m);
    netd_if_event(n, n->i.link_up && !n->static_cfg ? NCI_START : NCI_FLAGS);   /* DHCP is dv-netd's */
}

/* a driver's module went away without netp_detach (a crash) or for good */
static void net_mod_gone(struct module *m, int handover)
{
    nl_enter();                                  /* smp-net: the network's CPU must not be in the card's ring meanwhile */
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (n->owner != m || !m) continue;
        netp_detach(n);
        if (!handover) {
            if (n->i.link_up) klog(KLOG_INFO, "net: %s has no driver (link down until one attaches)", n->i.name);
            n->i.link_up = 0;
            n->link_was = 0;
            txq_flush(n, 0);
        }
    }
    nf_mod_gone(m, handover);                    /* smp-net: linux.ko's kick */
    nl_leave();
}

/* net_mod.c's init.  how: modlive.h's mod_live_reason (0 the first load; else a
 * new version, or the same after a crash, with the running one's data).  Drivers
 * are modules too: they attach from their probe, right after this. */
static void net_start(struct module *self, int how)
{
    if (how == 2) in_poll = 0;                              /* the crashed call was the poller */
    mod_on_gone(net_mod_gone);
    mod_poller_add(self, net_kloop, 0);
}

/* ---------------------------------------------------------------- power */
void net_arm_wol(void)
{
    for (int i = 0; i < netp_nifs; i++)
        if (netp_ifs[i].drv && netp_ifs[i].drv->wol)
            mod_call(netp_ifs[i].owner, (const void *)(uintptr_t)netp_ifs[i].drv->wol, (long)(uintptr_t)&netp_ifs[i], 0, 0, 0);
}
