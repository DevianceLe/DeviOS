// SPDX-License-Identifier: GPL-2.0
/* i219.c -- the Intel I219 (the network port built into Intel's chipsets: 100 to 400 series), 1 Gbit, polled and
 * with MSI (net_priv.h driver, module i219).
 *
 * The hardware's side (PHY, resets, link) is i219_hw.c, from Linux's e1000e; rings_flush, configure and the wait for the
 * engine in e_link follow Linux's netdev.c too (Linux 7.3, GPL-2.0, Copyright(c) 1999 - 2018 Intel Corporation).  The
 * rings, polling, the module's take-over and the log are DeviOS's.
 *
 * The controller (MAC) sits in the chipset, the PHY beside it; its rings, descriptors and most registers are those of
 * the 82574 (e1000.c).  What is special here:
 *
 *  - THE PHY IS SHARED with the management engine (ME).  Its bus (MDIO) is used only while EXTCNF_CTRL.SWFLAG is ours
 *    (own/disown).  FWSM.RSPCIPHY 0: the ME holds the PHY (a remote session), no reset of it from here.
 *  - ULP, the PHY's deepest sleep: Linux leaves the PHY there on a shutdown with wake-on-LAN by magic packet, and so do
 *    we (stop(1), from the power-off's net_arm_wol): the PHY wakes the computer on a magic packet.
 *  - A PHY that does not answer: its bus as SMBus, then a pulse on LANPHYPC (its power pin).
 *  - MAC AND PHY ARE RESET TOGETHER: after a reset of the MAC alone the way between them is not in order.
 *  - THE SENDER goes on only when there is a link and MAC and PHY are set for its speed.
 *  - K1, the sleep of the link between the MAC and the PHY, stays as the chipset set it up; `i219.k1=off` ends it.
 *  - THE RINGS MUST BE EMPTY before a reset: config space 0xE4 bit 8 says that they are not, and a reset then hangs the
 *    unit until the computer is switched off.  rings_flush empties them.
 *  - CTRL_EXT.DRV_LOAD tells the ME that a driver has the port.
 *
 * THE START (hw_start): interrupts off, rings stopped and emptied, the PHY reached, all reset, the chipset's bits,
 * negotiation, rings.  Without a link: at 8 s negotiation again, at 16 s a new start (unless a cable was pulled: then
 * the PHY finds the next one by itself, and only every 5 minutes there is a new start).
 *
 * THE LOG numbers the steps, so that the last number says where a start got stuck:
 *   [1 found] [2 sleep] [3 flag] [4 PHY] [5 reset] [6 set up] [7 link] [8 sent] [9 received] [10 DHCP]
 * and 5 and 30 s after a link one line counts what the card and what we have seen.  Lines with ERR or WARN level tell
 * what is wrong.  The registers of a working 1 Gbit link under Linux on a desktop PC (8086:15bb):
 *   CTRL 58180240  STATUS 40080083  RCTL 0400801A (promiscuous for a bridge; here 04008002)  TCTL 3103F0FA
 *   PCI 04: 0506   PM (cc) 2008     flush (e4) 0000    platform latency (a8) 1003 1003
 *   (CTRL here without 40000000 VLAN, 18000000 flow control, 00100000 wake-up: 00080240.)
 *
 * Tests: -DI219_TEST takes QEMU's 82574 for the rings and MSI). */
#include <stdint.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "net_priv.h"
#include "module.h"
#include "irq.h"

/* ------------------------------------------------------------ registers */
#define CTRL        0x0000
#define  C_GIO_DIS    (1u << 2)      /* no new bus master requests */
#define  C_SLU        (1u << 6)      /* set link up */
#define  C_FRCSPD     (1u << 11)
#define  C_FRCDPX     (1u << 12)
#define  C_PHYPC_OVR  (1u << 16)     /* LANPHYPC by hand */
#define  C_PHYPC_VAL  (1u << 17)
#define  C_MEHE       (1u << 19)     /* memory error handling */
#define  C_D3WUC      (1u << 20)
#define  C_RST        (1u << 26)
#define  C_RFCE       (1u << 27)
#define  C_TFCE       (1u << 28)
#define  C_VME        (1u << 30)
#define  C_PHY_RST    (1u << 31)
#define STATUS      0x0008
#define  S_LU         (1u << 1)
#define  S_INIT_DONE  (1u << 9)      /* the PHY's basic configuration is in */
#define  S_PHYRA      (1u << 10)
#define  S_GIO_EN     (1u << 19)
#define  S_DMOFF      (1u << 30)     /* the MAC's memory asleep (or, on the 7060, always set) */
#define FEXTNVM5    0x0014
#define CTRL_EXT    0x0018
#define  X_SMBUS      (1u << 11)     /* talk SMBus to the PHY */
#define  X_LPCD       (1u << 2)      /* LANPHYPC cycle done */
#define  X_SPD_BYPS   (1u << 15)
#define  X_RO_DIS     (1u << 17)
#define  X_PHYPDEN    (1u << 20)
#define  X_DRV_LOAD   (1u << 28)
#define MDIC        0x0020
#define FEXTNVM4    0x0024
#define FEXTNVM     0x0028
#define KMRN        0x0034
#define FEXTNVM3    0x003C
#define ICR         0x00C0
#define  I_LSC        (1u << 2)
#define  I_ECCER      (1u << 22)
#define ITR         0x00C4
#define IMS         0x00D0
#define IMC         0x00D8
#define IMS_BITS    (0x000000D4u | I_ECCER)      /* LSC | RXDMT0 | RXO | RXT0, a memory error */
#define ITR_VAL     196              /* x 256 ns = 50 us between interrupts at least */
#define FEXTNVM7    0x00E4
#define RCTL        0x0100
#define TCTL        0x0400
#define TIPG        0x0410
#define EXTCNF      0x0F00
#define  E_SWFLAG     (1u << 5)
#define  E_GATE_PHY   (1u << 7)      /* no automatic PHY configuration after its reset */
#define PHY_CTRL    0x0F10
#define  P_D0_LPLU    (1u << 1)      /* link at the lowest speed */
#define  P_GBE_DIS    (1u << 6)
#define PCIEANA     0x0F18
#define IOSFPC      0x0F28
#define PBA         0x1000
#define PBECCSTS    0x100C
#define CRCERRS     0x4000           /* counters: reading clears them */
#define MPC         0x4010           /* no room in the card */
#define GPRC        0x4074
#define GPTC        0x4080
#define RNBC        0x40A0           /* no free buffer */
#define MGTPRC      0x40B4           /* taken by the engine */
#define RDBAL       0x2800
#define RDBAH       0x2804
#define RDLEN       0x2808
#define RDH         0x2810
#define RDT         0x2818
#define RXDCTL      0x2828
#define KABGTXD     0x3004
#define TDBAL       0x3800
#define TDBAH       0x3804
#define TDLEN       0x3808
#define TDH         0x3810
#define TDT         0x3818
#define TXDCTL      0x3828
#define TARC0       0x3840
#define TXDCTL1     0x3928
#define TARC1       0x3940
#define RFCTL       0x5008
#define MTA         0x5200
#define RAL0        0x5400
#define RAH0        0x5404
#define WUC         0x5800
#define WUFC        0x5808
#define WUS         0x5810
#define MANC        0x5820
#define H2ME        0x5B50
#define  H_ULP        (1u << 11)
#define  H_ENFORCE    (1u << 12)
#define FWSM        0x5B54
#define  F_RSPCIPHY   (1u << 6)      /* the host may reset the PHY */
#define  F_ULP_DONE   (1u << 10)
#define  F_VALID      (1u << 15)     /* there is an ME */
#define FEXTNVM9    0x5BB4
#define FEXTNVM11   0x5BBC
#define FEXTNVM6    0x0010
#define PCI_FLUSH   0xE4             /* config space: bit 8: the rings must be emptied */

/* the PHY: (page, register); pages from 768 on answer at MDIO address 1, page 0 at address 2 */
#define PH_BMCR     0, 0
#define PH_BMSR     0, 1
#define PH_ID1      0, 2
#define PH_ID2      0, 3
#define PH_ANAR     0, 4
#define PH_LPAR     0, 5
#define PH_GCTL     0, 9
#define PH_GSTAT    0, 10
#define PH_EMI_ADDR 0, 16
#define PH_EMI_DATA 0, 17
#define PH_MDIX     0, 18
#define PH_CFG      0, 22
#define PH_STAT2    0, 26
#define PH_OEM      768, 25          /* 4: lowest speed, 0x40: no 1 Gbit, 0x400: negotiate again */
#define PH_SMB_ADDR 768, 26
#define PH_PORT_GEN 769, 17          /* 4: the wake-up page (800) open, 0x10: the PHY wakes the host */
#define PH_SMB_CTRL 769, 23          /* 1: SMBus only */
#define PH_PM       770, 17          /* 0x200: K1 clock request, 0x4000: K1 on */
#define PH_LPI      772, 20
#define PH_PLL_GATE 772, 28
#define PH_PTR_GAP  776, 20
#define PH_ULP      779, 16
#define EMI_EEE_ADV 0x8001
#define EMI_RX_CFG  0xB20C

/* ---------------------------------------------------------------- state */
#define NRX 512
#define NTX 64
struct rxd { volatile uint64_t addr; volatile uint16_t len, csum; volatile uint8_t status, err; volatile uint16_t special; };
struct txd { volatile uint64_t addr; volatile uint16_t len; volatile uint8_t cso, cmd, status, css; volatile uint16_t special; };
/* the DMA block: the rings (receive 8 KiB, transmit 1 KiB), then the buffers */
#define RING_OFF_TX  (NRX * 16)
#define RING_BYTES   ((NRX * 16 + NTX * 16 + 4095) & ~4095)
#define BUF_OFF_TX   (RING_BYTES + NRX * 2048)
#define DMA_BYTES    (RING_BYTES + (NRX + NTX) * 2048)
static uint8_t *blk;
static struct rxd *rxr;
static struct txd *txr;
static uint8_t (*rxbuf)[2048];
static uint8_t (*txbuf)[2048];
static volatile uint8_t *mmio;
static int rx_i, tx_i, rx_due;
#define RX_BATCH 32                  /* frames read before their buffers go back to the card */
static struct module *self_m;
static const struct pci_dev *pdev;
static struct netp_if *nif;
static uint8_t mac[6];
static int irq_h = -1;
static int is_spt, is_test;          /* 100/200 series (needs two more workarounds); QEMU's 82574 (no such PHY) */

static int link_on, tuned, had_link; /* STATUS.LU as last seen; the PHY is set for this link; since the last start */
static int steps;                    /* what was tried since the last start without a link */
static uint64_t t_link, t_start, t_tick, t_hang;     /* the last change; the last start; ... */
/* sweep3: a port with no cable was reset in full every 5 minutes for ever (MAC and PHY, 66-107 ms on the main loop and
 * 12 log lines each time: the test PC and the test PC use their 10-gigabit card).  The wait doubles after each, up to
 * an hour; a link brings it back to 5 minutes */
static uint64_t relink_ms = 300000;
static uint32_t hang_tdh;
static int gone, ecc;
static int armed;                    /* the power goes off, wake-up is armed: nothing more from this driver */
static uint64_t t_dmoff;             /* since when a link waits for the MAC's memory */
static int tune_tries;
static uint32_t n_tx, n_rx, c_tx, c_rx, c_crc, c_mpc, c_rnbc, c_me;      /* since the start: frames here, the card's counts */
static uint64_t t_first;             /* the first link since the start */
#define SAID_TX   1                  /* log lines written since the start */
#define SAID_RX   2
#define SAID_5S   4
#define SAID_30S  8
#define SAID_ASK  16
#define SAID_OFFER 32
#define SAID_ACK  64
static int said, said_bad;
#define RCTL_ALL  (1u << 3 | 1u << 4)    /* every frame, whoever it is for: any address, any group */
static uint32_t rx_all_macs;         /* RCTL_ALL while net.ko's bridge wants it (i219_promisc), also after a new start */

#ifdef I219_MODEL
static uint32_t rd(int r);
static void wr(int r, uint32_t v);
#else
static uint32_t rd(int r) { return *(volatile uint32_t *)(mmio + r); }
static void wr(int r, uint32_t v) { *(volatile uint32_t *)(mmio + r) = v; }
#endif
static void set(int r, uint32_t bits) { wr(r, rd(r) | bits); }
static void clr(int r, uint32_t bits) { wr(r, rd(r) & ~bits); }
static void ms(uint32_t n) { delay_us(n * 1000); }

#include "i219_hw.c"

/* -------------------------------------------------------------- the log */
static void log_regs(const char *when)
{
    klog(KLOG_INFO, "i219: %s: CTRL %08x STATUS %08x CTRL_EXT %08x FWSM %08x H2ME %08x EXTCNF_CTRL %08x PHY_CTRL %08x MANC %08x",
         when, rd(CTRL), rd(STATUS), rd(CTRL_EXT), rd(FWSM), rd(H2ME), rd(EXTCNF), rd(PHY_CTRL), rd(MANC));
    klog(KLOG_INFO, "i219: %s: RCTL %08x RXDCTL %08x RDH %x RDT %x TCTL %08x TXDCTL %08x TDH %x TDT %x TIPG %08x TARC %08x %08x PBA %08x RFCTL %08x",
         when, rd(RCTL), rd(RXDCTL), rd(RDH), rd(RDT), rd(TCTL), rd(TXDCTL), rd(TDH), rd(TDT), rd(TIPG), rd(TARC0), rd(TARC1),
         rd(PBA), rd(RFCTL));
    if (is_test) return;
    klog(KLOG_INFO, "i219: %s: FEXTNVM %08x 3 %08x 4 %08x 5 %08x 6 %08x 7 %08x 9 %08x 11 %08x KABGTXD %08x PCI 04 %04x e4 %04x", when,
         rd(FEXTNVM), rd(FEXTNVM3), rd(FEXTNVM4), rd(FEXTNVM5), rd(FEXTNVM6), rd(FEXTNVM7), rd(FEXTNVM9), rd(FEXTNVM11), rd(KABGTXD),
         pci_read16(pdev, 4), pci_read16(pdev, PCI_FLUSH));
}

/* own() held */
static void log_phy(const char *when)
{
    phy_rd(PH_BMSR);                                         /* its link bit remembers a loss: the second read is now */
    klog(KLOG_INFO, "i219: %s: PHY %04x %04x control %04x status %04x offers %04x %04x partner %04x %04x state %04x cfg %04x mdix %04x",
         when, phy_rd(PH_ID1), phy_rd(PH_ID2), phy_rd(PH_BMCR), phy_rd(PH_BMSR), phy_rd(PH_ANAR), phy_rd(PH_GCTL), phy_rd(PH_LPAR),
         phy_rd(PH_GSTAT), phy_rd(PH_STAT2), phy_rd(PH_CFG), phy_rd(PH_MDIX));
    klog(KLOG_INFO, "i219: %s: PHY OEM %04x wake %04x SMBus %04x ULP %04x K1 %04x (MAC %04x) PLL %04x gap %04x EEE %04x LPI %04x",
         when, phy_rd(PH_OEM), phy_rd(PH_PORT_GEN), phy_rd(PH_SMB_CTRL), phy_rd(PH_ULP), phy_rd(PH_PM), kmrn_rd(7),
         phy_rd(PH_PLL_GATE), phy_rd(PH_PTR_GAP), emi_rd(EMI_EEE_ADV), phy_rd(PH_LPI));
}

/* ------------------------------------------------------------ the rings */
static int dma_get(void)
{
    if (!blk && !(blk = mod_dma_alloc(self_m, DMA_BYTES, 4096))) return -ENOMEM;
    rxr = (struct rxd *)blk;
    txr = (struct txd *)(blk + RING_OFF_TX);
    rxbuf = (uint8_t (*)[2048])(blk + RING_BYTES);
    txbuf = (uint8_t (*)[2048])(blk + BUF_OFF_TX);
    return 0;
}

/* both rings empty and ours, the receiver and the sender off */
static void rings_base(void)
{
    memset(blk, 0, RING_BYTES);
    for (int i = 0; i < NRX; i++) rxr[i].addr = (uint64_t)(uintptr_t)rxbuf[i];
    for (int i = 0; i < NTX; i++) { txr[i].addr = (uint64_t)(uintptr_t)txbuf[i]; txr[i].status = 1; }
    rx_i = tx_i = rx_due = 0;
    __asm__ volatile ("" ::: "memory");
    wr(RDBAL, (uint32_t)(uintptr_t)rxr); wr(RDBAH, (uint32_t)((uint64_t)(uintptr_t)rxr >> 32));
    wr(RDLEN, NRX * sizeof(struct rxd)); wr(RDH, 0); wr(RDT, 0);
    wr(TDBAL, (uint32_t)(uintptr_t)txr); wr(TDBAH, (uint32_t)((uint64_t)(uintptr_t)txr >> 32));
    wr(TDLEN, NTX * sizeof(struct txd)); wr(TDH, 0); wr(TDT, 0);
}

/* Before a reset: empty what the card still holds of its rings (the top of this file).  The rings in the card may be
 * another system's, whose memory is ours now: it gets our own first, with nothing to receive into. */
static void rings_flush(void)
{
    if (is_test) return;
    set(FEXTNVM11, 1u << 13);                                /* the first step, needed or not */
    if (!rd(TDLEN) || !(pci_read16(pdev, PCI_FLUSH) & 0x100)) return;
    klog(KLOG_NOTICE, "i219: the rings are not empty: flushed before the reset");
    uint32_t rctl = rd(RCTL) & ~2u;
    if (rd(TDBAL) != (uint32_t)(uintptr_t)txr) rings_base();
    uint32_t t = rd(TDT) % NTX;
    txr[t].addr = (uint64_t)(uintptr_t)txbuf[t];
    txr[t].len = 512;
    txr[t].status = 0;
    txr[t].cmd = 0x02;                                       /* no end of packet: nothing goes out on the wire */
    __asm__ volatile ("" ::: "memory");
    set(TCTL, 2);
    wr(TDT, (t + 1) % NTX);
    (void)rd(STATUS);
    delay_us(250);
    if (pci_read16(pdev, PCI_FLUSH) & 0x100) {               /* the receive side too */
        wr(RCTL, rctl);
        (void)rd(STATUS);
        delay_us(150);
        wr(RXDCTL, (rd(RXDCTL) & 0xFFFFC000u) | 0x1F | 1u << 8 | 1u << 24);
        wr(RCTL, rctl | 2);                                  /* on for a moment: that takes the new thresholds */
        (void)rd(STATUS);
        delay_us(150);
        wr(RCTL, rctl);
        (void)rd(STATUS);
    }
    if (pci_read16(pdev, PCI_FLUSH) & 0x100) klog(KLOG_WARN, "i219: the rings did not get empty (e4 %04x)", pci_read16(pdev, PCI_FLUSH));
}

/* nothing in or out any more */
static void quiet(void)
{
    wr(IMC, 0xFFFFFFFF);
    clr(RCTL, 2);
    clr(TCTL, 2);
    (void)rd(STATUS);
    ms(10);
    rings_flush();
    clr(TCTL, 2);
}

/* ------------------------------------------------------------ the start */
static int no_irq;

static void irq_arm(void)
{
    if (irq_h < 0) {
        if (no_irq && !is_test) {                            /* e1000e_reset, without MSI: these clocks run on */
            set(FEXTNVM7, 1u << 2);
            set(FEXTNVM9, 0x1800);
        }
        return;
    }
    wr(ITR, ITR_VAL);
    wr(IMS, is_test ? IMS_BITS & ~I_ECCER : IMS_BITS);
}

/* Is the PHY there after the reset?  Not Linux's: with an engine that forbids a reset, a PHY left talking SMBus still
 * does; spoken to that way, it can be told to stop. */
static int phy_after_reset(void)
{
    if (own(1000)) return 0;
    int ok = phy_there();
    if (!ok) {
        uint16_t v;
        set(CTRL_EXT, X_SMBUS);
        ms(50);
        if (phy_there() && !RPHY(PH_SMB_CTRL, &v)) phy_wr(PH_SMB_CTRL, v & ~1);
        clr(CTRL_EXT, X_SMBUS);
        ms(1);
        ok = phy_there();
        klog(ok ? KLOG_WARN : KLOG_ERR, "i219: after the reset the PHY %s", ok ? "still talked SMBus: told to stop" : "does not answer");
    }
    disown();
    return ok;
}

/* everything from the start: e1000_probe, e1000e_reset, e1000_configure.  deep: reach the PHY first, whatever state it
 * is in (the first start, and when there is no link) */
static void hw_start(int deep)
{
    int alive = 1, neg = 0, wide = 0;
    link_on = tuned = had_link = tune_tries = said = 0;
    n_tx = n_rx = c_tx = c_rx = c_crc = c_mpc = c_rnbc = c_me = 0;
    t_first = t_dmoff = 0;
    wr(PBA, 26);                                             /* KiB of its memory for receiving; the reset takes it */
    quiet();
    if (deep && !is_test) phy_reach();
    reset_hw();
    if (!is_test) alive = phy_after_reset();
    set(CTRL_EXT, X_DRV_LOAD);
    wr(WUC, 0);
    wr(WUFC, 0);
    wr(WUS, 0xFFFFFFFF);
    hw_bits();
    const char *k1 = kcmdline_get("i219.k1");
    if (alive && k1 && !strcmp(k1, "off") && !own(1000)) { k1_off(); disown(); }
    uint32_t lo = rd(RAL0), hi = rd(RAH0);
    if (hi & 0x80000000u && lo | (hi & 0xFFFF)) {
        put_le32(mac, lo);
        put_le16(mac + 4, (uint16_t)hi);
    } else {                                                 /* the one from before the reset */
        wr(RAL0, get_le32(mac));
        (void)rd(STATUS);
        wr(RAH0, get_le16(mac + 4) | 0x80000000u);
        (void)rd(STATUS);
    }
    for (int i = 0; i < (is_test ? 128 : 32); i++) wr(MTA + 4 * i, 0);
    clr(CTRL, C_PHYPC_OVR | C_PHYPC_VAL | C_D3WUC | C_VME | C_GIO_DIS);
    if (alive) neg = setup_link();
    init_hw();
    rings_base();
    tx_setup();
    if (alive && !is_test) wide = normal_frames();
    clr(RFCTL, 0x8000);                                      /* the plain descriptors */
    wr(RCTL, 1u << 1 | 1u << 15 | 1u << 26 | rx_all_macs);    /* on, broadcasts, no checksum at the end, 2 KiB buffers */
    (void)rd(STATUS);
    __asm__ volatile ("" ::: "memory");
    wr(RDT, NRX - 1);
    irq_arm();
    if (alive && !is_test && !own(1000)) { log_phy("set up"); disown(); }
    log_regs("set up");
    klog(!alive || neg || wide ? KLOG_ERR : KLOG_INFO, "i219: [6 set up] %s (%d, %d), %s, receiver on, waiting for a link",
         !alive ? "the PHY is out of reach: there will be no link" : neg || wide ? "not all of the PHY's settings were taken" : "negotiation started",
         neg, wide, hi & 0x80000000u ? "address from the card" : "address from before the reset");
    t_start = t_link = clock_ms();
    steps = 0;
    hang_tdh = ~0u;
}

/* ------------------------------------------------------------- the link */
/* what the card itself counted (reading clears it) */
static void counts(void)
{
    c_tx += rd(GPTC); c_rx += rd(GPRC); c_crc += rd(CRCERRS); c_mpc += rd(MPC); c_rnbc += rd(RNBC); c_me += rd(MGTPRC);
}

/* the steps after the link, once each */
static void progress(uint64_t now)
{
    if (!(said & SAID_TX) && n_tx && (txr[0].status & 1 || n_tx > NTX)) {
        said |= SAID_TX;
        counts();
        klog(KLOG_INFO, "i219: [8 sent] the card reports the first frame as sent (%u ms after the link, TDH %x, card counts %u)",
             (uint32_t)(now - t_first), rd(TDH), c_tx);
    }
    int s5 = !(said & SAID_5S) && now - t_first >= 5000, s30 = !(said & SAID_30S) && now - t_first >= 30000;
    if (!s5 && !s30) return;
    said |= s5 ? SAID_5S : SAID_30S;
    int bad = !n_rx || (n_tx && !(said & SAID_TX)) || ((said & SAID_ASK) && !(said & SAID_ACK));
    if (!s5 && !bad) return;
    counts();
    klog(bad ? KLOG_WARN : KLOG_INFO, "i219: %d s with a link: sent %u (card %u), received %u (card %u), damaged %u, no room %u, no buffer %u, the engine's %u; "
         "RDH %x RDT %x TDH %x TDT %x%s%s", s5 ? 5 : 30, n_tx, c_tx, n_rx, c_rx, c_crc, c_mpc, c_rnbc, c_me, rd(RDH), rd(RDT), rd(TDH), rd(TDT),
         n_rx ? "" : " - NOTHING RECEIVED", n_tx && !(said & SAID_TX) ? " - NOTHING SENT" : "");
}

/* the steps of DHCP as they pass by, until there is an address; no addresses in the log */
static void look(const uint8_t *f, int len, int out)
{
    if (len < 286 || f[12] != 8 || f[13] || f[23] != 17) return;
    int u = 14 + (f[14] & 15) * 4, type = 0;
    int port = f[u + 2] << 8 | f[u + 3];
    if (port != (out ? 67 : 68) || get_le32(f + u + 36) != get_le32(mac)) return;
    for (int i = u + 248; i + 2 < len && f[i] != 255; i += f[i] ? 2 + f[i + 1] : 1)
        if (f[i] == 53) { type = f[i + 2]; break; }
    int bit = out ? SAID_ASK : type == 2 ? SAID_OFFER : type == 5 ? SAID_ACK : 0;
    if (type == 6) klog(KLOG_WARN, "i219: [10 DHCP] the server refuses");
    if (!bit || said & bit) return;
    said |= bit;
    klog(KLOG_INFO, "i219: [10 DHCP] %s (%u ms after the link)", out ? "asked for an address" : type == 2 ? "a server offers one" : "the server gave it",
         (uint32_t)(clock_ms() - t_first));
}

/* no link: what the top of this file says.  The PHY may have one that the MAC does not see. */
static void no_link(uint64_t now)
{
    uint64_t t = now - t_link;
    if (steps == 0 && t >= 8000) {
        steps = 1;
        if (is_test || own(50)) return;
        if (!phy_there()) {                                  /* else each question below takes 0.1 s */
            disown();
            klog(KLOG_WARN, "i219: no [7 link]: the PHY does not answer (MDIC %08x FWSM %08x EXTCNF_CTRL %08x)", rd(MDIC), rd(FWSM), rd(EXTCNF));
            return;
        }
        log_phy("no link");
        int phy_up = phy_rd(PH_BMSR) != 0xFFFF && phy_rd(PH_BMSR) & 4;
        if (!phy_up && !had_link) phy_mod(PH_BMCR, 0x4C00, 0x1200);
        disown();
        klog(KLOG_WARN, "i219: no [7 link] after %u s: %s", (uint32_t)(t / 1000), phy_up ? "the PHY has one, the MAC does not see it: starting again" :
             had_link ? "waiting for the cable" : "the PHY has none (no cable?): negotiating again");
        if (phy_up) { hw_start(0); steps = 1; }
    } else if (steps == 1 && t >= 16000 && !had_link) {
        log_regs("no link");
        klog(KLOG_WARN, "i219: still no link: starting again");
        hw_start(1);
        steps = 2;
    } else if (t >= relink_ms) {
        if (relink_ms < 3600000) relink_ms = relink_ms * 2 < 3600000 ? relink_ms * 2 : 3600000;    /* sweep3 */
        hw_start(1);
        steps = 2;
    }
}

/* e1000_watchdog_task, "DMoff": with an engine, a link waits until the MAC's memory is awake, and then the PHY is reset.
 * On one PC (8086:15bb) the bit is set all the time, under Linux too, which goes on after 1 to 2 s: so do we.  1: wait */
static int mac_asleep(uint32_t s, uint64_t now)
{
    if (is_test || !(rd(FWSM) & F_VALID)) return 0;
    if (s & S_DMOFF) {
        if (!t_dmoff) t_dmoff = now;
        return now - t_dmoff < 1000;
    }
    if (!t_dmoff) return 0;
    t_dmoff = 0;
    klog(KLOG_INFO, "i219: the MAC's memory woke up: the PHY is reset");
    phy_reset();
    post_phy_reset();
    setup_link();
    normal_frames();
    return 1;
}

/* a link: MAC and PHY set for its speed, the sender on; 0 when done */
static int link_up(uint32_t s, uint64_t now)
{
    if (mac_asleep(s, now)) return -EBUSY;
    int force = tune_tries >= 5;
    if (link_tune(s, force)) { tune_tries++; return -EBUSY; }
    tuned = had_link = 1;
    if (!t_first) t_first = now;
    klog(force ? KLOG_WARN : KLOG_INFO, "i219: [7 link] %d Mbit/s %s duplex, %u ms after the start%s (STATUS %08x TIPG %08x TCTL %08x LTRV %08x)",
         (s & 0xC0) >= 0x80 ? 1000 : s & 0x40 ? 100 : 10, s & 1 ? "full" : "half", (uint32_t)(now - t_start),
         force ? ", the PHY NOT set for it: the engine keeps its flag" : "", s, rd(TIPG), rd(TCTL), is_test ? 0 : rd(LTRV));
    tune_tries = 0;
    if (!is_test && !own(50)) { log_phy("link"); disown(); }
    log_regs("link");
    return 0;
}

/* net_if.c asks twice a second, more often at a start: the place for everything that has to be looked after */
static int e_link(struct netp_if *n)
{
    (void)n;
    if (!mmio || gone || armed) return 0;
    uint32_t s = rd(STATUS);
    uint64_t now = clock_ms();
    if (s == 0xFFFFFFFFu) {
        gone = 1;
        klog(KLOG_ERR, "i219: the card does not answer any more");
        return 0;
    }
    int up = !!(s & S_LU);
    if (up != link_on) {
        link_on = up;
        t_link = t_hang = now;
        if (up) relink_ms = 300000;                          /* sweep3 */
        tuned = steps = tune_tries = 0;
        t_dmoff = 0;
        if (!up) {
            klog(KLOG_INFO, "i219: the link is gone (STATUS %08x)", s);
            if (!is_test) latency(0);
            if (rd(TDH) != rd(TDT)) {                        /* without a link they never leave: Linux resets too */
                klog(KLOG_INFO, "i219: frames were waiting: starting again");
                hw_start(0);
                had_link = 1;
                return 0;
            }
        }
    }
    if (up && !tuned && link_up(s, now)) return 0;
    if (now - t_tick >= 400) {
        t_tick = now;
        uint32_t h = rd(TDH);
        if (!up) no_link(now);
        else if (h == rd(TDT) || h != hang_tdh) { hang_tdh = h; t_hang = now; }
        if (up) progress(now);
        if (up && (now - t_hang > 3000 || ecc) && now - t_start > 10000) {
            klog(KLOG_ERR, "i219: %s (PBECCSTS %08x): starting again", ecc ? "a memory error in the card" : "the card does not send", rd(PBECCSTS));
            log_regs("stuck");
            ecc = 0;
            hw_start(0);
        }
    }
    s = rd(STATUS);
    if (!(s & S_LU) || !tuned) return 0;
    int sp = (s >> 6) & 3;
    return NETP_LINK_UP | (s & 1 ? NETP_LINK_FD : 0) | (sp == 0 ? 10 : sp == 1 ? 100 : 1000) << 8;
}

/* ------------------------------------------------------------ the frames */
static void rx_tail(void)
{
    rx_due = 0;
    __asm__ volatile ("" ::: "memory");
    wr(RDT, (uint32_t)((rx_i + NRX - 1) % NRX));             /* the card may fill the ring up to the last frame we read */
}

static int e_tx(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    uint64_t t0 = 0;
    if (!link_on || !tuned || gone) return -ENOBUFS;         /* without a link nothing leaves the ring */
    if (len > 2048) return -EMSGSIZE;
    while (txr[tx_i].cmd && !(txr[tx_i].status & 1)) {       /* still the card's */
        if (!t0) t0 = clock_ms();
        else if (clock_ms() - t0 > 20) return -ENOBUFS;
    }
    memcpy(txbuf[tx_i], frame, (size_t)len);
    txr[tx_i].len = (uint16_t)len;
    txr[tx_i].status = 0;
    txr[tx_i].cmd = 0x0B;                                    /* EOP | IFCS | RS */
    __asm__ volatile ("" ::: "memory");
    if (!(said & SAID_ASK)) look(frame, len, 1);
    n_tx++;
    tx_i = (tx_i + 1) % NTX;
    wr(TDT, (uint32_t)tx_i);
    return 0;
}

static int e_rx_ready(struct netp_if *n) { (void)n; return mmio && (rxr[rx_i].status & 1); }

static int e_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    while (e_rx_ready(n)) {
        struct rxd *d = &rxr[rx_i];
        __asm__ volatile ("" ::: "memory");
        int len = d->len, ok = (d->status & 2) && !d->err && len <= cap && len >= 14;   /* EOP, no errors */
        if (ok) memcpy(buf, rxbuf[rx_i], (size_t)len);
        int st = d->status, er = d->err;
        d->status = 0;
        rx_i = (rx_i + 1) % NRX;
        if (++rx_due >= RX_BATCH) rx_tail();
        if (ok) {
            if (!n_rx++ && !(said & SAID_RX)) {
                said |= SAID_RX;
                klog(KLOG_INFO, "i219: [9 received] the first frame came in (%u ms after the link, %d bytes, type %02x%02x)",
                     (uint32_t)(clock_ms() - t_first), len, buf[12], buf[13]);
            }
            if (!(said & SAID_ACK)) look(buf, len, 0);
            return len;
        }
        if (!said_bad) klog(KLOG_WARN, "i219: a damaged frame (status %02x, errors %02x, %d bytes)", st, er, len);
        said_bad = 1;
        n->i.rx_dropped++;
    }
    if (rx_due) rx_tail();
    return 0;
}

/* net_bridge.c looks this up by name and asks again twice a second (a driver that was loaded again starts without it):
 * 0, or -ENODEV.  Linux sets the same two bits for its bridges on this chip. */
int i219_promisc(struct netp_if *n, int on)
{
    (void)n;
    if (!mmio || gone || armed) return -ENODEV;
    rx_all_macs = on ? RCTL_ALL : 0;
    uint32_t v = rd(RCTL);
    if ((v & RCTL_ALL) != rx_all_macs) wr(RCTL, (v & ~RCTL_ALL) | rx_all_macs);
    return 0;
}
MOD_EXPORT(i219_promisc)

/* The power goes off (Linux's e1000_shutdown, the card already quiet as e1000e_pm_freeze leaves it): __e1000_shutdown with
 * wake-up by magic packet, then the port the ME's again and no more bus mastering.  No reset: the PHY would forget.
 * The order is Linux's: no new bus master requests, ADVD3WUC, the PHY on and negotiating (e1000e_power_up_phy), the
 * workarounds for Sx (no 1 Gbit while asleep), the PHY's wake-up (addresses, filter, WUC/WUFC in MAC and PHY), ULP.
 * PME_En: WUC's PME_EN stands for it; set in config space too if it did not show there, as acpi.ko looks for it */
static void wake_arm(void)
{
    uint16_t cfg = 0;
    set(CTRL, C_GIO_DIS);                                    /* e1000e_disable_pcie_master */
    if (wait_reg(STATUS, S_GIO_EN, 0, 160)) klog(KLOG_WARN, "i219: bus mastering did not stop (STATUS %08x)", rd(STATUS));
    set(CTRL, C_D3WUC);
    int rc = own(1000), ulp = -1;                            /* without the PHY's flag nothing below can be done: one wait */
    if (!rc) {
        disown();
        setup_link();
        sx_workarounds();
        if (!(rc = own(1000))) {
            rc = phy_wakeup(WF_MAG, &cfg);
            disown();
        }
    }
    if (!rc) ulp = ulp_on();
    clr(CTRL_EXT, X_DRV_LOAD);                               /* e1000e_release_hw_control */
    pci_write16(pdev, 4, (uint16_t)(pci_read16(pdev, 4) & ~4));     /* pci_clear_master */
    int pm = pci_find_cap(pdev, PCI_CAP_PM);
    uint16_t pmcsr = pm ? pci_read16(pdev, (uint16_t)(pm + 4)) : 0;
    if (!rc && pm && !(pmcsr & 0x100)) pci_write16(pdev, (uint16_t)(pm + 4), (uint16_t)((pmcsr & ~0x8000u) | 0x100));
    if (pm) pmcsr = pci_read16(pdev, (uint16_t)(pm + 4));
    if (rc) klog(KLOG_WARN, "i219: stopped; wake on magic packet NOT armed: the PHY did not take it (%d, EXTCNF_CTRL %08x FWSM %08x)",
                 rc, rd(EXTCNF), rd(FWSM));
    else klog(KLOG_INFO, "i219: stopped; wake on magic packet armed (PHY wake-up %04x, WUFC %08x, WUC %08x, PCI PM %04x, CTRL %08x, "
              "PHY_CTRL %08x, deepest sleep %s)", cfg, rd(WUFC), rd(WUC), pmcsr, rd(CTRL), rd(PHY_CTRL),
              ulp ? "not taken" : rd(FWSM) & F_VALID ? "asked of the engine" : "on");
}

/* Nothing in or out any more.  power_off: the power goes now (net_arm_wol: this driver's wol): wake_arm.  Else an unload or
 * the end before a restart, as Linux closes it: the rings empty, all reset, the port the ME's again */
static void stop(int power_off)
{
    if (!mmio || gone || armed) return;
    if (power_off && !is_test) {
        armed = 1;                                           /* e_link and the rest stay out from now on */
        link_on = tuned = 0;
        latency(0);
        quiet();
        wake_arm();
        return;
    }
    if (!is_test) latency(0);
    quiet();
    reset_hw();
    clr(CTRL_EXT, X_DRV_LOAD);
    pci_write16(pdev, 4, (uint16_t)(pci_read16(pdev, 4) & ~4));
    link_on = tuned = 0;
    klog(KLOG_INFO, "i219: stopped");
}

static void e_wol(struct netp_if *n) { (void)n; stop(1); }

static const struct netp_drv drv = { "i219", e_tx, e_rx, e_rx_ready, e_link, e_wol, 0 };

/* ------------------------------------------------- the state of a reload
 * as e1000.c: the card runs on, the next instance goes on at the same descriptors */
#define E_STATE_VERSION 1
#define E_STATE_MAGIC   0x39313249u  /* "I219" */
struct e_state {
    uint32_t magic, size;
    uint8_t  bus, dev, fn, tuned;
    uint16_t vendor, device;
    uint64_t blk;
    int32_t  rx_i, tx_i;
    uint8_t  mac[6], had_link, pad;
};
static struct e_state adopt_buf;
static int adopt;

static long e_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct e_state *s = buf;
    if (!mmio || gone || !pdev || cap < sizeof *s) return -1;
    rx_tail();
    memset(s, 0, sizeof *s);
    s->magic = E_STATE_MAGIC;
    s->size = sizeof *s;
    s->bus = pdev->bus; s->dev = pdev->dev; s->fn = pdev->fn;
    s->vendor = pdev->vendor; s->device = pdev->device;
    s->blk = (uintptr_t)blk;
    s->rx_i = rx_i; s->tx_i = tx_i;
    s->tuned = (uint8_t)tuned; s->had_link = (uint8_t)had_link;
    memcpy(s->mac, mac, 6);
    return (long)sizeof *s;
}

static int e_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct e_state *s = buf;
    if (version != E_STATE_VERSION || len != sizeof *s || s->magic != E_STATE_MAGIC) return -EPROTO;
    adopt_buf = *s;
    adopt = 1;
    blk = (uint8_t *)(uintptr_t)s->blk;
    return 0;
}

static int take_over(const struct pci_dev *d)
{
    const struct e_state *s = &adopt_buf;
    adopt = 0;
    if (s->bus != d->bus || s->dev != d->dev || s->fn != d->fn || s->device != d->device || dma_get()) return -ENODEV;
    if (!(rd(RCTL) & 2) || rd(RDBAL) != (uint32_t)(uintptr_t)rxr) return -EIO;
    rx_i = s->rx_i; tx_i = s->tx_i;
    memcpy(mac, s->mac, 6);
    link_on = !!(rd(STATUS) & S_LU);
    tuned = link_on && s->tuned;
    had_link = s->had_link;
    t_start = t_link = t_hang = t_first = clock_ms();
    said = ~0;                                               /* it works: the first steps are not told again */
    hang_tdh = ~0u;
    return 0;
}

/* --------------------------------------------------- interrupts (irq.h) */
static int e_ack(void *arg)
{
    (void)arg;
    if (!mmio) return 0;
    uint32_t icr = rd(ICR);                                  /* reading clears it */
    if (icr == 0xFFFFFFFFu) return 0;
    if (icr & I_ECCER && !is_test) ecc = 1;
    return icr != 0;
}

static void irq_on(const struct pci_dev *d)
{
    typedef int (*req_fn)(const struct pci_dev *, irq_ack_fn, void *, const char *, struct module *, unsigned);
    req_fn req = (req_fn)mod_symbol("irq_request");
    if (!req || kcmdline_has("i219.noirq")) {
        klog(KLOG_INFO, "i219: no device interrupts: polling");
        no_irq = 1;
        irq_arm();
        return;
    }
    wr(IMC, 0xFFFFFFFF);
    (void)rd(ICR);
    irq_h = req(d, e_ack, 0, "i219", self_m, 0);
    no_irq = irq_h < 0;
    irq_arm();
}

static void irq_off(void)
{
    if (irq_h < 0) return;
    if (mmio) wr(IMC, 0xFFFFFFFF);
    void (*fr)(int) = (void (*)(int))mod_symbol("irq_free");
    if (fr) fr(irq_h);
    irq_h = -1;
}

/* --------------------------------------------------------- entry points */
static int e_init(struct module *self)
{
    self_m = self;
    return 0;
}

static int e_probe(struct module *self, const struct pci_dev *d)
{
    if (mmio) return -EBUSY;                                 /* one card */
    is_test = d->device == 0x10D3;
    is_spt = d->device == 0x156F || d->device == 0x1570 || (d->device >= 0x15B7 && d->device <= 0x15B9) ||
             (d->device >= 0x15D6 && d->device <= 0x15D8) || d->device == 0x15E3;
    int pm = pci_find_cap(d, PCI_CAP_PM);
    if (pm) {                                                /* awake, no wake-up signal waiting */
        uint32_t b0 = pci_read32(d, 0x10), b1 = pci_read32(d, 0x14);
        uint16_t v = pci_read16(d, (uint16_t)(pm + 4));
        pci_write16(d, (uint16_t)(pm + 4), (uint16_t)((v & ~0x0103u) | 0x8000u));
        if (v & 3) {
            ms(20);
            int lost = pci_read32(d, 0x10) != b0;            /* waking up is a reset for it (NoSoftRst-) */
            if (lost) { pci_write32(d, 0x10, b0); pci_write32(d, 0x14, b1); }
            klog(KLOG_INFO, "i219: the card was asleep (D%d)%s", v & 3, lost ? ", its place in memory given back" : "");
        }
    }
    pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);
    mmio = (volatile uint8_t *)pci_map_bar(d, 0);
    if (!mmio) return -ENODEV;
    pdev = d;
    gone = 0;
    if (rd(STATUS) == 0xFFFFFFFFu) {
        klog(KLOG_ERR, "i219: the card does not answer");
        goto fail;
    }
    int warm = adopt && take_over(d) == 0;
    if (!warm) {
        if (dma_get()) goto fail;
        put_le32(mac, rd(RAL0));
        put_le16(mac + 4, (uint16_t)rd(RAH0));
        uint32_t f = is_test ? 0 : rd(FWSM);
        klog(KLOG_INFO, "i219: [1 found] 8086:%04x revision %02x, management engine %s (FWSM %08x, mode %u), a reset of the PHY is %s", d->device,
             d->revision, f & F_VALID ? "there" : "not there", f, f >> 1 & 7, f & F_RSPCIPHY ? "allowed" : "forbidden");
        log_regs("found");
        hw_start(1);
    }
    if (!(get_le32(mac) | get_le16(mac + 4)) || mac[0] & 1) {
        klog(KLOG_ERR, "i219: the card has no address of its own");
        quiet();
        goto fail;
    }
    nif = netp_attach(&drv, d, mac, self);
    if (!nif) { quiet(); goto fail; }
    if (warm) klog(KLOG_INFO, "i219: took over the running card (rx %d, tx %d)", rx_i, tx_i);
    irq_on(d);
    return 0;
fail:
    mmio = 0;
    pdev = 0;
    return -ENODEV;
}

static void e_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self;
    if (d != pdev) return;
    irq_off();
    netp_detach(nif);
    if (!handover) stop(0);
    nif = 0;
    mmio = 0;
    pdev = 0;
}

#define ID(x) { 0x8086, x, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 }
MOD_INFO_BEGIN("i219", "1.1", "Intel I219 gigabit Ethernet (built into the chipset)")
    .state_version = E_STATE_VERSION,
#ifdef I219_TEST
    .npci = 1,
    .pci = { ID(0x10D3) },
#else
    .npci = 15,                      /* 300 and 400 series; 100 and 200 series */
    .pci = { ID(0x15BB), ID(0x15BC), ID(0x15BD), ID(0x15BE), ID(0x0D4E), ID(0x0D4F),
             ID(0x156F), ID(0x1570), ID(0x15B7), ID(0x15B8), ID(0x15B9), ID(0x15D7), ID(0x15D8), ID(0x15D6), ID(0x15E3) },
#endif
    .init = e_init,
    .probe = e_probe,
    .remove = e_remove,
    .save_state = e_save,
    .load_state = e_load,
MOD_INFO_END
