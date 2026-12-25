// SPDX-License-Identifier: GPL-2.0
/* phy_setup follows Linux's r8169: Copyright (c) 2002 ShuChen, 2003 - 2007 Francois Romieu, and others. */
/* The rest: Copyright (c) 2026 DevianceLe. */
/* net_rtl.c -- Realtek NICs with RTL8169-style descriptor rings, polled
 * through their I/O BAR (net_priv.h driver):
 *   10ec:8136 RTL8101E/8102E/8103E/8105E/8106E (10/100; the test laptop's)
 *   10ec:8168, 8161, 8167, 8169  RTL8111/8168/8169 (gigabit)
 *   10ec:8139 rev >= 0x20  RTL8139C+ (QEMU's rtl8139): the same descriptors,
 *     a different transmit poll register and MII registers.
 * One device.  The MAC is reset; the PHY keeps what the PXE ROM set up.
 * A link at 10 Mb/s is renegotiated for 100 at run time; a 100 link that
 * keeps dropping goes through the steps above r_link.  The PHY registers are logged.
 *
 * THE MODULE rtl81xx.  The interface keeps the
 * driver name "rtl8169" (its log lines are unchanged).  Rings and buffers
 * are one block of the module's DMA memory.  On `modreload rtl81xx` the old
 * instance leaves the MAC running and saves its ring positions; the new one
 * carries on at the same descriptors and attaches to the same interface.  A cold start resets the MAC only,
 * as at boot; the PHY and so the link are never touched.
 *
 * Interrupts (irq.h): when the core has irq_request, the 8169-style
 * chips' receive and link causes (IMR: ROK, RER, RDU, LinkChg, FOVW) wake the
 * main loop through MSI (the test laptop's RTL8136), else MSI-X, else nothing: the
 * legacy line is not used on real hardware (IRQ_F_NO_INTX; its 8259 routing
 * is a guess there).  r_ack clears ISR with IMR briefly 0, so a cause that
 * came in meanwhile raises a fresh MSI.  "net.noirq" on the command line, an
 * older core or a failed setup: polling only, as before. */
#include <stdint.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "net_priv.h"
#include "module.h"
#include "irq.h"

enum { K_8169 = 1, K_8139CP };
#define R_MAR0     0x08
#define R_CHIPCMD  0x37
#define R_TXCFG    0x40
#define R_RXCFG    0x44
#define R_IMR      0x3C
#define R_ISR      0x3E
#define IMR_BITS   0x0073     /* ROK | RER | RDU | LinkChg | FOVW */
#define R_9346     0x50
#define R_CONFIG1  0x52
#define R_CONFIG3  0x54
#define R_CONFIG5  0x56
#define R_PHYAR    0x60
#define R_PHYSTAT  0x6C
#define R_RXMAX    0xDA
#define R_CPCMD    0xE0
#define R_TXMAX    0xEC
#define RXCFG_VAL  0x0000E70Eu    /* no FIFO threshold, unlimited DMA, broadcast + multicast + mine */
#define TXCFG_VAL  0x03000700u

#define NTX 64
#define NRX 512   /* deep enough for a whole TCP receive window (net_sock.c, 512 KiB) of
                  full-size segments: a long main-loop pass (a disk write, a big
                  redraw) between two polls loses nothing at 100 Mb/s */
#define BUFSZ 2048
#define OWN 0x80000000u
#define EOR 0x40000000u
#define FS  0x20000000u
#define LS  0x10000000u
struct desc { volatile uint32_t opts1, opts2, lo, hi; };
/* the DMA block: the rings (transmit 1 KiB, receive 8 KiB, 256-aligned), then the buffers */
#define DESC_BYTES ((NTX * 16 + NRX * 16 + 4095) & ~4095)
#define DMA_BYTES (DESC_BYTES + (NTX + NRX) * BUFSZ)
static uint8_t *blk;
static struct desc *txd, *rxd;
static uint8_t (*txb)[BUFSZ], (*rxb)[BUFSZ];
static int kind, tx_i, rx_i, pm_cap;
static uint16_t io;
static const struct pci_dev *pdev;
static uint32_t xid;
static struct module *self_m;
static struct netp_if *nif;
static uint8_t mac[6];
static int irq_h = -1;

static void phy_write(int reg, uint32_t val);
static uint32_t phy_read(int reg);
static int r_link_raw(void)
{
    if (kind == K_8139CP) return (inw(io + 0x64) & 0x04) ? NETP_LINK_UP | NETP_LINK_FD | 100 << 8 : 0;
    uint8_t s = inb(io + R_PHYSTAT);
    if (!(s & 0x02)) return 0;
    int sp = (s & 0x10) ? 1000 : (s & 0x08) ? 100 : 10;      /* PHYStatus: 1000M, 100M, 10M bits */
    return NETP_LINK_UP | ((s & 0x01) ? NETP_LINK_FD : 0) | sp << 8;
}

/* 100 Mb/s at run time (the PC's eno1 now offers 10+100): net.c
 * polls r_link every 500 ms, so this is a small state machine there, which
 * also runs after a live `modreload rtl81xx`.  A link at 10 Mb/s on a PHY
 * that can do 100 gets ANAR 10/100 full+half and an auto-negotiation
 * restart, once.  If the 100 Mb/s link then drops twice within 15 s (the
 * old cable trouble), the PHY goes back to advertising 10 only, and stays.
 * "net.aneg10" on the command line turns the attempt off.  Every speed or
 * duplex change is logged; net.c takes the new mbps for the heartbeat. */
/* The RTL8136 family's PHY setup from Linux r8169 (rtl8105e/rtl8106e
 * hw_phy_config, without the firmware patch): ALDPS (link-down power
 * saving) off, and the page-4 registers (EEE/green off).  Done once per
 * driver instance, cold or warm, before any 100 Mb/s attempt. */
static int phy_setup_done;
static void phy_setup(void)
{
    if (phy_setup_done || kind != K_8169 || pdev->device != 0x8136) return;
    phy_setup_done = 1;
    phy_write(0x1f, 0x0000);
    phy_write(0x18, 0x0310);                                  /* ALDPS off */
    delay_us(100000);
    phy_write(0x1f, 0x0004);
    phy_write(0x10, 0xc07f);
    phy_write(0x19, 0x7030);
    phy_write(0x1f, 0x0000);
    klog(KLOG_INFO, "net: RTL8136 PHY: ALDPS and EEE off (reg18 %04x)", phy_read(0x18));
}

/* Steps when 100 Mb/s keeps dropping (3 drops within 30 s): 1 advertise
 * 100 full only; 2 advertise 10 only and stay there.  Auto-negotiation is
 * never turned off (forced 100 left the link down).  And
 * whatever the step: a link that has been down for 5 s gets the default
 * back (auto-negotiation, 10/100 full+half, restarted), at most every 5 s. */
enum { AN_IDLE, AN_WATCH, AN_DONE };
static int an_st, an_drops, an_last, an_step;
static uint64_t an_t0, an_down_at, an_reset_at;
static void an_restart(uint32_t adv)
{
    uint32_t anar = phy_read(4);
    phy_write(4, (anar & ~0x0DE0u) | adv | 1);
    phy_write(0, 0x1200);                                     /* AN enable + restart */
}
static void an_next(struct netp_if *n)
{
    an_step++;
    if (an_step == 1) an_restart(0x0100);
    else { an_restart(0x0060); an_st = AN_DONE; }
    klog(KLOG_WARN, "net: %s link dropped %d times: step %d (%s)", n->i.name, an_drops, an_step,
         an_step == 1 ? "advertise 100 full only" : "advertise 10 only");
    an_drops = 0; an_t0 = clock_ms();
}
static int r_link(struct netp_if *n)
{
    phy_setup();
    int l = r_link_raw();
    uint64_t now = clock_ms();
    if (l != an_last) {
        if (l & NETP_LINK_UP)
            klog(KLOG_INFO, "net: %s link %d Mb/s %s duplex (phy BMCR %04x ANAR %04x ANLPAR %04x)", n->i.name, l >> 8,
                 l & NETP_LINK_FD ? "full" : "half", phy_read(0), phy_read(4), phy_read(5));
        if ((an_last & NETP_LINK_UP) && !(l & NETP_LINK_UP)) {
            an_down_at = now;
            if (an_st != AN_WATCH || now - an_t0 > 30000) { an_st = an_st == AN_DONE ? AN_DONE : AN_WATCH; an_drops = 0; an_t0 = now; }
            an_drops++;
        }
        an_last = l;
    }
    if (kind != K_8169) return l;
    if (!(l & NETP_LINK_UP)) {
        if (!an_down_at) an_down_at = now;
        if (now - an_down_at >= 5000 && now - an_reset_at >= 5000) {
            uint32_t bmcr = phy_read(0), anar = phy_read(4);
            if (!(bmcr & 0x1000) || (anar & 0x01E0) != 0x01E0) {
                klog(KLOG_WARN, "net: %s no link for 5 s (BMCR %04x ANAR %04x): back to auto-negotiation 10/100",
                     n->i.name, bmcr, anar);
                an_restart(0x01E0);
            }
            an_reset_at = now;
        }
        return l;
    }
    an_down_at = 0;
    if (kcmdline_has("net.aneg10")) return l;
    /* A link sitting at 10 Mb/s on a PHY that can do 100 gets ANAR 10/100
     * full+half and an auto-negotiation restart, once per driver instance.
     * The restart is NOT skipped just because ANAR already advertises 100:
     * the PXE ROM can leave ANAR 0x01e1 with the link still negotiated down
     * to 10 (the test laptop), and only a restart climbs to 100.
     * an_st == AN_IDLE keeps it to one attempt; the drop ladder below takes
     * over if 100 then keeps dropping. */
    if (an_st == AN_IDLE && (l >> 8) == 10 && (phy_read(1) & 0x6000)) {
        klog(KLOG_INFO, "net: %s at 10 Mb/s: advertising 10/100 and restarting auto-negotiation (ANLPAR %04x)", n->i.name, phy_read(5));
        an_restart(0x01E0);
        an_st = AN_WATCH; an_drops = 0; an_t0 = now;
    } else if (an_st == AN_WATCH && an_drops >= 3) an_next(n);
    return l;
}

static void phy_write(int reg, uint32_t val)
{
    if (kind == K_8139CP) { outw((uint16_t)(io + 0x62 + 2 * (reg == 0 ? 0 : reg == 4 ? 2 : 3)), (uint16_t)val); return; }
    outl(io + R_PHYAR, 0x80000000u | (uint32_t)(reg & 31) << 16 | (val & 0xFFFF));
    for (int t = 0; t < 2000 && (inl(io + R_PHYAR) & 0x80000000u); t++) delay_us(10);
    delay_us(20);
}
static uint32_t phy_read(int reg)
{
    if (kind == K_8139CP) {                     /* MII registers mapped at 0x62.. */
        static const uint8_t m[6] = { 0x62, 0x64, 0, 0, 0x66, 0x68 };
        return reg < 6 && m[reg] ? inw((uint16_t)(io + m[reg])) : 0;
    }
    outl(io + R_PHYAR, (uint32_t)(reg & 31) << 16);
    for (int t = 0; t < 2000 && !(inl(io + R_PHYAR) & 0x80000000u); t++) delay_us(10);
    delay_us(20);
    return inl(io + R_PHYAR) & 0xFFFF;
}

static void r_phy_dump(struct netp_if *n, char *buf, int cap)
{
    (void)n;
    ksnprintf(buf, (size_t)cap, "BMCR %04x BMSR %04x ANAR %04x ANLPAR %04x",
              phy_read(0), phy_read(1), phy_read(4), phy_read(5));
}

static int r_tx(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    uint64_t t0 = 0;
    while (txd[tx_i].opts1 & OWN) {
        if (!t0) t0 = clock_ms();
        else if (clock_ms() - t0 > 20) return -ENOBUFS;
    }
    if (len > BUFSZ) return -EMSGSIZE;
    uint8_t *b = txb[tx_i];
    memcpy(b, frame, (size_t)len);
    while (len < 60) b[len++] = 0;
    txd[tx_i].lo = (uint32_t)(uintptr_t)b;
    __asm__ volatile ("" ::: "memory");
    txd[tx_i].opts1 = OWN | FS | LS | (tx_i == NTX - 1 ? EOR : 0) | (uint32_t)len;
    __asm__ volatile ("" ::: "memory");
    outb(io + (kind == K_8139CP ? 0xD9 : 0x38), 0x40);      /* normal-priority poll */
    tx_i = (tx_i + 1) % NTX;
    return 0;
}

static int r_rx_ready(struct netp_if *n) { (void)n; return kind && !(rxd[rx_i].opts1 & OWN); }

static int r_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    int got = 0;
    while (!got && r_rx_ready(n)) {
        uint32_t s = rxd[rx_i].opts1;
        __asm__ volatile ("" ::: "memory");
        int len = (int)(s & 0x1FFF) - 4;
        if ((s & (FS | LS)) == (FS | LS) && len >= 14 && len <= cap) { memcpy(buf, rxb[rx_i], (size_t)len); got = len; }
        else n->i.rx_dropped++;
        rxd[rx_i].opts2 = 0;
        rxd[rx_i].lo = (uint32_t)(uintptr_t)rxb[rx_i];
        __asm__ volatile ("" ::: "memory");
        rxd[rx_i].opts1 = OWN | (rx_i == NRX - 1 ? EOR : 0) | BUFSZ;
        rx_i = (rx_i + 1) % NRX;
    }
    if (!r_rx_ready(n)) {
        outw(io + R_ISR, 0xFFFF);                            /* clear overflow / ring-empty status */
        /* QEMU's rtl8139 holds back frames it once could not take until the
         * driver writes CAPR (the legacy ring's read pointer, unused in C+
         * mode): without this every reply that comes in late waited ~1 s */
        if (kind == K_8139CP) outw(io + 0x38, 0);
    }
    return got;
}

static void r_wol(struct netp_if *n)
{
    (void)n;
    if (kind != K_8169) return;
    outb(io + R_9346, 0xC0);
    outb(io + R_CONFIG1, inb(io + R_CONFIG1) | 0x01);       /* PMEnable */
    outb(io + R_CONFIG3, inb(io + R_CONFIG3) | 0x20);       /* MagicPacket */
    outb(io + R_CONFIG5, inb(io + R_CONFIG5) | 0x02);       /* LanWake */
    outb(io + R_9346, 0x00);
    outl(io + R_RXCFG, inl(io + R_RXCFG) | 0x0E);
    if (pm_cap) pci_write16(pdev, (uint16_t)(pm_cap + 4), (uint16_t)((pci_read16(pdev, (uint16_t)(pm_cap + 4)) & ~3u) | 0x8100u));
    klog(KLOG_INFO, "net: wake-on-LAN (magic packet) armed");
}

/* net_bridge.c looks this up by name and asks again twice a second: every frame, whoever it is for, or only ours.  The
 * group filter (MAR0-7) is opened for it as well. */
int rtl8169_promisc(struct netp_if *n, int on)
{
    (void)n;
    if (!kind) return -ENODEV;
    uint32_t v = inl(io + R_RXCFG), want = (v & ~1u) | (on ? 1u : 0);                        /* AcceptAllPhys */
    static uint32_t groups[2];
    if (v == want) return 0;
    for (int i = 0; i < 2; i++) {
        if (on) groups[i] = inl((uint16_t)(io + R_MAR0 + 4 * i));
        outl((uint16_t)(io + R_MAR0 + 4 * i), on ? 0xFFFFFFFFu : groups[i]);
    }
    outl(io + R_RXCFG, want);
    return 0;
}
MOD_EXPORT(rtl8169_promisc)

static const struct netp_drv drv = { "rtl8169", r_tx, r_rx, r_rx_ready, r_link, r_wol, r_phy_dump };

static int dma_get(void)
{
    if (!blk && !(blk = mod_dma_alloc(self_m, DMA_BYTES, 4096))) return -ENOMEM;
    txd = (struct desc *)blk;
    rxd = (struct desc *)(blk + NTX * 16);
    txb = (uint8_t (*)[BUFSZ])(blk + DESC_BYTES);
    rxb = (uint8_t (*)[BUFSZ])(blk + DESC_BYTES + NTX * BUFSZ);
    return 0;
}

static int kind_of(const struct pci_dev *d)
{
    uint16_t dv = d->device;
    if (d->vendor != 0x10EC) return 0;
    if (dv == 0x8136 || dv == 0x8168 || dv == 0x8161 || dv == 0x8167 || dv == 0x8169) return K_8169;
    if (dv == 0x8139 && d->revision >= 0x20) return K_8139CP;
    return 0;
}

/* a cold start: reset the MAC (the PHY keeps what the PXE ROM set up) */
static int start_cold(const struct pci_dev *d)
{
    if (dma_get()) return -ENOMEM;
    kind = kind_of(d);
    if (!kind) return -ENODEV;
    pdev = d;
    pci_enable(d, PCI_EN_IO | PCI_EN_MASTER);
    pm_cap = pci_find_cap(d, PCI_CAP_PM);
    if (pm_cap && (pci_read16(d, (uint16_t)(pm_cap + 4)) & 3)) {        /* not in D0: wake it */
        pci_write16(d, (uint16_t)(pm_cap + 4), (uint16_t)(pci_read16(d, (uint16_t)(pm_cap + 4)) & ~3u));
        delay_us(10000);
    }
    int bar = -1;
    for (int i = 0; i < 6 && bar < 0; i++) if (d->bar_io[i] && d->bar[i]) bar = i;
    if (bar < 0) { klog(KLOG_WARN, "net: Realtek BAR0 is not I/O, giving up"); kind = 0; return -ENODEV; }
    io = (uint16_t)d->bar[bar];
    for (int i = 0; i < 6; i++) mac[i] = inb((uint16_t)(io + i));
    if (kind == K_8169) xid = inl(io + R_TXCFG);
    outb(io + R_CHIPCMD, 0x10);                              /* reset the MAC */
    for (int t = 0; t < 1000 && (inb(io + R_CHIPCMD) & 0x10); t++) delay_us(100);
    if (inb(io + R_CHIPCMD) & 0x10) { klog(KLOG_WARN, "net: Realtek reset did not finish"); kind = 0; return -EIO; }
    outw(io + R_IMR, 0);
    outw(io + R_ISR, 0xFFFF);
    outb(io + R_9346, 0xC0);
    if (kind == K_8139CP) outw(io + R_CPCMD, 0x000B);
    else { outw(io + R_RXMAX, BUFSZ); outb(io + R_TXMAX, 0x3F); }
    for (int i = 0; i < NTX; i++) {
        txd[i].opts2 = 0; txd[i].hi = 0;
        txd[i].lo = (uint32_t)(uintptr_t)txb[i];
        txd[i].opts1 = i == NTX - 1 ? EOR : 0;
    }
    for (int i = 0; i < NRX; i++) {
        rxd[i].opts2 = 0; rxd[i].hi = 0;
        rxd[i].lo = (uint32_t)(uintptr_t)rxb[i];
        rxd[i].opts1 = OWN | (i == NRX - 1 ? EOR : 0) | BUFSZ;
    }
    tx_i = rx_i = 0;
    outl(io + 0x20, (uint32_t)(uintptr_t)txd); outl(io + 0x24, 0);
    outl(io + 0xE4, (uint32_t)(uintptr_t)rxd); outl(io + 0xE8, 0);
    outl(io + R_RXCFG, RXCFG_VAL);
    outl(io + R_TXCFG, TXCFG_VAL);
    outb(io + R_CHIPCMD, 0x0C);
    outl(io + R_RXCFG, RXCFG_VAL);
    outl(io + R_TXCFG, TXCFG_VAL);
    outb(io + R_9346, 0x00);
    return 0;
}

/* after a cold start: the PHY in the log */
static void phy_report(struct netp_if *n)
{
    uint16_t dv = pdev->device;
    char ph[64];
    r_phy_dump(n, ph, sizeof ph);
    klog(KLOG_INFO, "net: %s Realtek 10ec:%04x txconfig %08x phy %s", n->i.name, dv, xid, ph);
}

/* ------------------------------------------------------------- the state */
#define R_STATE_VERSION 2       /* 2: 512 receive descriptors (an older instance's block is smaller) */
#define R_STATE_MAGIC   0x534C5452u     /* "RTLS" */
struct r_state {
    uint32_t magic, size;
    uint8_t  bus, dev, fn, pad;
    uint16_t vendor, device;
    uint64_t blk;
    int32_t  kind, tx_i, rx_i, pm_cap;
    uint32_t xid;
    uint16_t io;
    uint8_t  mac[6];
};
static struct r_state adopt_buf;
static int adopt;

static long r_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct r_state *s = buf;
    if (!kind || !pdev || cap < sizeof *s) return -1;
    memset(s, 0, sizeof *s);
    s->magic = R_STATE_MAGIC;
    s->size = sizeof *s;
    s->bus = pdev->bus; s->dev = pdev->dev; s->fn = pdev->fn;
    s->vendor = pdev->vendor; s->device = pdev->device;
    s->blk = (uintptr_t)blk;
    s->kind = kind; s->tx_i = tx_i; s->rx_i = rx_i; s->pm_cap = pm_cap;
    s->xid = xid; s->io = io;
    memcpy(s->mac, mac, 6);
    return (long)sizeof *s;
}

static int r_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct r_state *s = buf;
    if (version != R_STATE_VERSION || len != sizeof *s || s->magic != R_STATE_MAGIC) return -EPROTO;
    adopt_buf = *s;
    adopt = 1;
    blk = (uint8_t *)(uintptr_t)s->blk;
    return 0;
}

/* the previous instance's MAC, still running: carry on at its descriptors */
static int take_over(const struct pci_dev *d)
{
    const struct r_state *s = &adopt_buf;
    adopt = 0;
    if (s->bus != d->bus || s->dev != d->dev || s->fn != d->fn || s->device != d->device) return -ENODEV;
    if (dma_get()) return -ENOMEM;
    io = s->io;
    if ((inb(io + R_CHIPCMD) & 0x0C) != 0x0C || inl(io + 0xE4) != (uint32_t)(uintptr_t)rxd) {
        klog(KLOG_WARN, "net: Realtek: the MAC was not running any more; starting cold");
        return -EIO;
    }
    kind = s->kind; tx_i = s->tx_i; rx_i = s->rx_i; pm_cap = s->pm_cap; xid = s->xid;
    memcpy(mac, s->mac, 6);
    return 0;
}

/* the RTL8152 on USB (the test laptop's second NIC) is its own
 * module now, r8152 (r8152.c), which needs usbcore; this one is PCI only. */

/* ------------------------------------------------- interrupts (irq.h) */
static int r_ack(void *arg)
{
    (void)arg;
    if (kind != K_8169) return 0;
    uint16_t st = inw(io + R_ISR);
    if (st == 0xFFFF) return 0;                              /* the card is gone */
    outw(io + R_IMR, 0);
    if (st) outw(io + R_ISR, st);
    outw(io + R_IMR, IMR_BITS);                              /* anything still set raises a new MSI */
    return st != 0;
}

/* looked up, not linked: this module still loads (polling) in a core without irq.c */
static void irq_on(const struct pci_dev *d)
{
    typedef int (*req_fn)(const struct pci_dev *, irq_ack_fn, void *, const char *, struct module *, unsigned);
    req_fn req = (req_fn)mod_symbol("irq_request");
    if (kind != K_8169) return;                              /* QEMU's rtl8139: polled */
    if (!req || kcmdline_has("net.noirq")) {
        klog(KLOG_INFO, "net: Realtek: no device interrupts (%s): polling", req ? "net.noirq" : "this core has no irq_request");
        return;
    }
    outw(io + R_IMR, 0);
    outw(io + R_ISR, 0xFFFF);
    irq_h = req(d, r_ack, 0, "rtl8169", self_m, IRQ_F_NO_INTX);
    if (irq_h >= 0) outw(io + R_IMR, IMR_BITS);
}

static void irq_off(void)
{
    if (irq_h < 0) return;
    if (kind) outw(io + R_IMR, 0);
    void (*fr)(int) = (void (*)(int))mod_symbol("irq_free");
    if (fr) fr(irq_h);
    irq_h = -1;
}

/* ------------------------------------------------- entry points */
static int r_init(struct module *self)
{
    self_m = self;
    return 0;
}

static int r_probe(struct module *self, const struct pci_dev *d)
{
    if (kind) return -EBUSY;                                 /* one card */
    if (!kind_of(d)) return -ENODEV;
    int warm = adopt && take_over(d) == 0;
    if (!warm && start_cold(d)) {
        kind = 0;
        return -ENODEV;
    }
    pdev = d;
    nif = netp_attach(&drv, d, mac, self);
    if (!nif) {
        outb(io + R_CHIPCMD, 0);
        kind = 0;
        pdev = 0;
        return -ENOSPC;
    }
    nif->hwid = xid;
    if (warm) klog(KLOG_INFO, "net: %s Realtek taken over running (rx %d, tx %d)", nif->i.name, rx_i, tx_i);
    else phy_report(nif);
    irq_on(d);
    return 0;
}

static void r_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self;
    if (d != pdev) return;
    irq_off();
    netp_detach(nif);
    nif = 0;
    if (!handover && kind) {                                 /* stop receiving and sending */
        outw(io + R_IMR, 0);
        outb(io + R_CHIPCMD, 0);
        delay_us(1000);
    }
    kind = 0;
    pdev = 0;
}

MOD_INFO_BEGIN("rtl81xx", "1.1", "Realtek RTL81xx PCI Ethernet")
    .state_version = R_STATE_VERSION,
    .npci = 6,
    .pci = { { 0x10EC, 0x8136, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 }, { 0x10EC, 0x8168, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { 0x10EC, 0x8161, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 }, { 0x10EC, 0x8167, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { 0x10EC, 0x8169, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 }, { 0x10EC, 0x8139, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
    .init = r_init,
    .probe = r_probe,
    .remove = r_remove,
    .save_state = r_save,
    .load_state = r_load,
MOD_INFO_END
