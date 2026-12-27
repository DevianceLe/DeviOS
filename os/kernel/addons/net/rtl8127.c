// SPDX-License-Identifier: GPL-2.0-only
/* rtl8127.c -- the Realtek RTL8127A (PCI 10ec:8127), 10 Gbit/s down to 10 Mbit/s over copper (the RTL8127ATF: an SFP+ cage),
 * polled and with MSI-X or MSI (net_priv.h driver, module rtl8127).
 *
 * The hardware's side (registers, the MAC's set-up, the PHY's parameters and firmware, negotiation) is rtl8127_hw.c, from
 * Linux 7.3's r8169 driver and its Realtek PHY driver (GPL-2.0; the authors are named there).  The rings, the steps, the
 * watch over the link, the module's take-over and the log are DeviOS's.  The test laptop's Realtek driver (net_rtl.c, rtl81xx)
 * is another module and does not know this card.
 *
 * FIRMWARE: /firmware/rtl_nic/rtl8127a-1.fw (package firmware-rtl8127, from linux-firmware; Realtek's licence beside it), the
 * PHY's and the MAC's microcode patch.  Linux goes on without it, and so does this driver, with a warning.
 *
 * THE START (start(), about 0.2 s, in the probe and again when the card is started anew) logs numbered steps; the last number
 * says where it stopped:
 *   [1 found] [2 chip] [3 reset] [4 address] [5 firmware] [6 PHY] [7 set up]   then, as they come:
 *   [8 link] [9 sent] [10 received] [11 interrupt] [12 DHCP]
 * and lines with the counts 5 s, 30 s and 10 minutes after the link, then every hour.  ERR and WARN lines say what is wrong.
 *
 * WHAT IT LOOKS AFTER (r_link, twice a second): negotiation offers every speed up to rtl8127.maxspeed (10000).  No link for
 * 15 s while the other side answers: the highest speed is no longer offered (10000 > 5000 > 2500 > 1000), as when a link drops
 * 3 times in a minute; both are logged.  No link for 60 s, or a link and no address for 45 s: the card starts anew (after 4
 * times only every 5 minutes; with no link at any speed it offers all of them again).  Frames the card does not take for 3 s, or nothing received for 40 s
 * while sending: a new
 * start.  No interrupts: MSI instead of MSI-X, then polling.  A NEW VERSION (modreload) that follows one that worked and
 * hears nothing for 25 s ends itself with a fault, and the loader puts the version before it back.
 *
 * Frames up to 1514 bytes each way, or up to what net_big.c asks for (rtl8127_mtu, 9014 at most); a larger one is dropped.
 * A received frame larger than one buffer (2 KiB) comes in several descriptors and is put together here; Linux has 16 KiB
 * buffers and drops such a frame.
 *
 * Command line: rtl8127.noirq (polling), rtl8127.msi (MSI, not MSI-X), rtl8127.maxspeed=N (offer N Mbit/s at most).
 * cat /proc/rtl8127: the chip, the PHY, the link, the registers and the card's own counters. */
#include <stdint.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "net_priv.h"
#include "module.h"
#include "irq.h"
#include "vfs.h"
#include "ptext.h"

/* ---------------------------------------------------------------- state */
#define NRX   1024
#define NTX   512
#define BUFSZ 2048                   /* one descriptor's buffer; larger frames take several, each way */
struct desc { volatile uint32_t opts1, opts2; volatile uint64_t addr; };
#define RING_BYTES  ((NRX + NTX) * 16)           /* 24 KiB: the rings stay 256-aligned */
#define CNT_BYTES   256                          /* the tally counters (rtl8169_counters, 192 bytes) */
#define DMA_BYTES   (RING_BYTES + CNT_BYTES + (NRX + NTX) * BUFSZ)
#define RX_MAX      16384                        /* RxMaxSize as Linux sets it ("Low hurts"): larger frames come in pieces */
#define FW_PATH     "/firmware/rtl_nic/rtl8127a-1.fw"
static uint8_t *blk;
static struct desc *rxr, *txr;
static uint8_t *rxbuf, *txbuf, *cnt;
static volatile uint8_t *mmio;
static int rx_i, tx_i, tx_head, tx_more, tx_due;
static struct module *self_m;
static const struct pci_dev *pdev;
static struct netp_if *nif;
static uint8_t mac[6];
static int have_mac, mac_from;
static int irq_h = -1, irq_kind, irq_no;
static uint32_t xid, txconfig, phy_id, waits_failed, ocp_errors;
static int sfp, pause_on = 1, promisc_on;
static uint16_t cp_cmd;
static uint8_t *fw_data;             /* the firmware file, kept for the next start */
static size_t fw_len;
static int fw_writes = -2;           /* -2 not tried, -1 failed */
static char fw_ver[33];

enum { S_OFF, S_RUN, S_FAILED };
static int st;
static uint64_t t_start, t_retry;
static int starts, fails;
static const char *why;
static int mbps, fd, had_link, adv_cap = 10000, adv_max = 10000;
static uint64_t t_link, t_first, t_tick, t_hang, t_heard, t_told, t_net, t_nolink, t_gone;
static uint64_t drops_t[3];
static int hang_head, gone, proven, again;
static uint32_t quiet_ms = 40000;
static uint32_t n_tx, n_rx, n_big, n_bad, n_irq, n_full, n_frag, tx_unheard;
static int max_frame = 1518;
static uint64_t probation;
static uint32_t bars[6];
static int have_bars;
#define FEW (again < 4)
#define TELL(level, ...) do { if (FEW) klog(level, __VA_ARGS__); } while (0)
#define SAID_TX    1
#define SAID_RX    2
#define SAID_5S    4
#define SAID_30S   8
#define SAID_10M   16
#define SAID_ASK   32
#define SAID_OFFER 64
#define SAID_ACK   128
#define SAID_IRQ   256
#define SAID_BIG   512
#define SAID_BAD   1024
#define SAID_FRAG  2048
#define SAID_CABLE 4096
static int said;

static uint8_t  r8(int r)  { return *(volatile uint8_t *)(mmio + r); }
static uint16_t r16(int r) { return *(volatile uint16_t *)(mmio + r); }
static uint32_t r32(int r) { return *(volatile uint32_t *)(mmio + r); }
static void w8(int r, uint8_t v)   { *(volatile uint8_t *)(mmio + r) = v; }
static void w16(int r, uint16_t v) { *(volatile uint16_t *)(mmio + r) = v; }
static void w32(int r, uint32_t v) { *(volatile uint32_t *)(mmio + r) = v; }
#define BARRIER() __asm__ volatile ("" ::: "memory")

#include "rtl8127_hw.c"

/* -------------------------------------------------------------- the log */
static void log_regs(const char *when)
{
    if (!FEW || !mmio) return;
    klog(KLOG_INFO, "rtl8127: %s: command %02x txconfig %08x rxconfig %08x mask %08x status %08x phystatus %08x c+ %04x config1-5 %02x %02x %02x %02x %02x misc %08x mcu %02x rxmax %u",
         when, r8(R_CHIPCMD), r32(R_TXCFG), r32(R_RXCFG), r32(R_IMR), r32(R_ISR), r32(R_PHYSTATUS), r16(R_CPCMD), r8(R_CONFIG1), r8(R_CONFIG2),
         r8(R_CONFIG3), r8(0x55), r8(R_CONFIG5), r32(R_MISC), r8(R_MCU), r16(R_RXMAX));
    klog(KLOG_INFO, "rtl8127: %s: PHY control %04x status %04x offers %04x/%04x/%04x partner %04x/%04x/%04x speed %04x (PHYSR %04x), receive %d send %d (oldest %d, its status %08x)",
         when, phy_rd(P_BMCR), phy_rd(P_BMSR), phy_rd(P_ANAR), phy_rd(P_CTRL1000), phy_ocp_rd(RTL_MDIO_AN_10GBT_CTRL), phy_rd(P_ANLPAR), phy_rd(P_STAT1000),
         phy_ocp_rd(RTL_MDIO_AN_10GBT_STAT), phy_ocp_rd(RTL_MDIO_PMA_SPEED), phy_rd(P_PHYSR), rx_i, tx_i, tx_head, txr ? txr[tx_head].opts1 : 0);
}

static void log_pci(void)
{
    int c = pci_find_cap(pdev, PCI_CAP_PCIE), pm = pci_find_cap(pdev, PCI_CAP_PM);
    uint16_t ls = c ? pci_read16(pdev, (uint16_t)(c + 18)) : 0;
    klog(KLOG_INFO, "rtl8127: PCI 04 %04x 06 %04x, PCIe device control %04x status %04x, link x%d generation %d (control %04x), power %04x, MSI at %x, MSI-X at %x",
         pci_read16(pdev, 4), pci_read16(pdev, 6), c ? pci_read16(pdev, (uint16_t)(c + 8)) : 0, c ? pci_read16(pdev, (uint16_t)(c + 10)) : 0,
         ls >> 4 & 63, ls & 15, c ? pci_read16(pdev, (uint16_t)(c + 16)) : 0, pm ? pci_read16(pdev, (uint16_t)(pm + 4)) : 0,
         pci_find_cap(pdev, PCI_CAP_MSI), pci_find_cap(pdev, PCI_CAP_MSIX));
}

/* the card's own counters (struct rtl8169_counters): 1 when they could be read */
static int tally(uint32_t v[12])
{
    if (!cnt || !counters_dump((uintptr_t)cnt)) return 0;
    v[0] = get_le32(cnt + 0); v[1] = get_le32(cnt + 8);          /* sent, received (low halves) */
    v[2] = get_le32(cnt + 24); v[3] = get_le16(cnt + 28);        /* receive errors, missed */
    v[4] = get_le32(cnt + 144); v[5] = get_le32(cnt + 148);      /* too long, runt */
    v[6] = get_le32(cnt + 160); v[7] = get_le32(cnt + 120);      /* pause frames received, sent (rx_pause_all, tx_pause_all) */
    v[8] = get_le32(cnt + 168); v[9] = get_le32(cnt + 176);      /* MAC errors, MAC missed */
    v[10] = get_le32(cnt + 188); v[11] = get_le32(cnt + 184);    /* no receive descriptor, no send descriptor */
    return 1;
}

static void log_counts(const char *when, int level)
{
    uint32_t v[12];
    int have = tally(v);
    if (!have) memset(v, 0, sizeof v);
    klog(level, "rtl8127: %s: sent %u (card %u), received %u (card %u), damaged %u (card: errors %u, missed %u, too long %u, runt %u, MAC %u/%u), too large %u, in pieces %u, "
         "ring full %u, interrupts %u, starts %d, pause in/out %u/%u, no descriptor rx/tx %u/%u%s",
         when, n_tx, v[0], n_rx, v[1], n_bad, v[2], v[3], v[4], v[5], v[8], v[9], n_big, n_frag, n_full, n_irq, starts, v[6], v[7], v[10], v[11],
         have ? "" : " (the card's counters could not be read)");
}

/* ------------------------------------------------------------ the rings */
static int dma_get(void)
{
    if (!blk && !(blk = mod_dma_alloc(self_m, DMA_BYTES, 4096))) return -ENOMEM;
    rxr = (struct desc *)blk;
    txr = rxr + NRX;
    cnt = blk + RING_BYTES;
    rxbuf = cnt + CNT_BYTES;
    txbuf = rxbuf + NRX * BUFSZ;
    return 0;
}

static void rx_give(int i)           /* rtl8169_mark_to_asic */
{
    rxr[i].opts2 = 0;
    rxr[i].addr = (uint64_t)(uintptr_t)(rxbuf + i * BUFSZ);
    BARRIER();
    rxr[i].opts1 = D_OWN | (i == NRX - 1 ? D_EOR : 0) | BUFSZ;
}

static void rings_base(void)
{
    memset(blk, 0, RING_BYTES);
    for (int i = 0; i < NRX; i++) rx_give(i);
    for (int i = 0; i < NTX; i++) txr[i].addr = (uint64_t)(uintptr_t)(txbuf + i * BUFSZ);
    rx_i = tx_i = tx_head = tx_due = tx_more = 0;
}

/* --------------------------------------------------- interrupts (irq.h) */
static int r_ack(void *arg)
{
    (void)arg;
    if (!mmio || gone || st != S_RUN) return 0;
    uint32_t s = r32(R_ISR);
    if (s == 0xffffffffu) return 0;
    w32(R_IMR, 0);                                           /* what is still set raises a new MSI when it comes back */
    if (s) w32(R_ISR, s);
    w32(R_IMR, IRQ_BITS);
    if (s && !n_irq++ && !(said & SAID_IRQ)) {
        said |= SAID_IRQ;
        klog(KLOG_INFO, "rtl8127: [11 interrupt] the first one came (causes %08x)", s);
    }
    return s != 0;
}

static void irq_off(void)
{
    if (mmio && !gone) { w32(R_IMR, 0); w32(R_ISR, 0xffffffffu); }
    if (irq_h < 0) return;
    void (*fr)(int) = (void (*)(int))mod_symbol("irq_free");
    if (fr) fr(irq_h);
    irq_h = -1;
}

/* after each start and after a take-over: MSI-X first, then MSI, as pci_alloc_irq_vectors does for Linux (one vector) */
static void irq_on(void)
{
    typedef int (*req_fn)(const struct pci_dev *, irq_ack_fn, void *, const char *, struct module *, unsigned);
    req_fn req = (req_fn)mod_symbol("irq_request");
    irq_off();
    irq_kind = 0;
    if (!kcmdline_has("rtl8127.noirq") && req) {
        if (kcmdline_has("rtl8127.msi")) irq_no |= IRQ_F_NO_MSIX;
        if (!(irq_no & IRQ_F_NO_MSIX) && (irq_h = req(pdev, r_ack, 0, "rtl8127", self_m, IRQ_F_NO_MSI | IRQ_F_NO_INTX)) >= 0) irq_kind = IRQ_KIND_MSIX;
        else if (!(irq_no & IRQ_F_NO_MSI) && (irq_h = req(pdev, r_ack, 0, "rtl8127", self_m, IRQ_F_NO_MSIX | IRQ_F_NO_INTX)) >= 0) irq_kind = IRQ_KIND_MSI;
    }
    if (!irq_kind) {
        irq_h = -1;
        klog(KLOG_INFO, "rtl8127: no device interrupts: polling");
        return;
    }
    w32(R_ISR, 0xffffffffu);
    w32(R_IMR, IRQ_BITS);
}

/* ------------------------------------------------------------ the start */
static void failed(const char *reason)
{
    uint32_t wait = fails < 5 ? 2000u << fails : 60000u;
    fails++;
    st = S_FAILED;
    why = reason;
    t_retry = clock_ms() + wait;
    klog(KLOG_ERR, "rtl8127: the start FAILED: %s (command %02x, mcu %02x, waits that ran out %u); again in %u s", reason, r8(R_CHIPCMD), r8(R_MCU),
         waits_failed, wait / 1000);
}

/* the firmware file, once; then r8169_apply_firmware: its opcodes, the PHY back on its standard page, its reset done */
static void firmware(void)
{
    uint32_t start = 0, n = 0;
    if (!fw_data) {
        void *d = 0;
        size_t len = 0;
        if (vfs_read_all(FW_PATH, &d, &len, 65536) || !d) {
            if (fw_writes == -2) klog(KLOG_WARN, "rtl8127: [5 firmware] %s is NOT there: going on without it, as Linux does (the link may be worse or none)", FW_PATH);
            fw_writes = -1;
            return;
        }
        const char *bad = fw_check((const uint8_t *)d, len, &start, &n, fw_ver);
        if (bad) {
            klog(KLOG_ERR, "rtl8127: [5 firmware] %s is NOT usable: %s; going on without it", FW_PATH, bad);
            kmfree(d);
            fw_writes = -1;
            return;
        }
        fw_data = (uint8_t *)d;
        fw_len = len;
    }
    fw_check(fw_data, fw_len, &start, &n, fw_ver);
    uint64_t t0 = clock_ms();
    fw_writes = fw_write(fw_data + start, n);
    ocp_base = OCP_STD_PHY_BASE;
    int b = 0;
    for (int i = 0; i < 12 && (b = phy_rd(P_BMCR)) >= 0 && b & BMCR_RESET; i++) delay_us(50000);   /* phy_read_poll_timeout 600 ms */
    if (fw_writes < 0)
        TELL(KLOG_ERR, "rtl8127: [5 firmware] \"%s\", %u opcodes: a wait in it did NOT end (200000 jumps back), stopped after %u ms (PHY control %04x)",
             fw_ver[0] ? fw_ver : "no version", n, (uint32_t)(clock_ms() - t0), b & 0xffff);
    else
        TELL(KLOG_INFO, "rtl8127: [5 firmware] \"%s\", %u opcodes: done, %d writes in %u ms (PHY control %04x)", fw_ver[0] ? fw_ver : "no version", n, fw_writes,
             (uint32_t)(clock_ms() - t0), b & 0xffff);
}

/* PCIe: no ASPM from the card's side (Linux: pci_disable_link_state L1 unless the board says it is safe), read requests up to
 * 4 KiB (rtl_jumbo_config's pcie_set_readrq) */
static void pcie_setup(void)
{
    int c = pci_find_cap(pdev, PCI_CAP_PCIE);
    if (!c) return;
    uint16_t lc = pci_read16(pdev, (uint16_t)(c + 16)), dc = pci_read16(pdev, (uint16_t)(c + 8));
    if (lc & 3) pci_write16(pdev, (uint16_t)(c + 16), (uint16_t)(lc & ~3u));
    pci_write16(pdev, (uint16_t)(c + 8), (uint16_t)((dc & ~0x7000u) | 0x5000u));
}

/* everything from the MAC's reset on: rtl_init_one's part, then rtl8169_up (DASH, bus master, the PHY's resume, firmware,
 * parameters and reset), rtl_reset_work (the rings, rtl_hw_start) and phy_start's negotiation */
static void start(void)
{
    uint64_t t0 = clock_ms();
    char m[24];
    irq_off();
    mbps = fd = 0;
    starts++;
    t_start = t0;
    waits_failed = ocp_errors = 0;
    if (r32(R_TXCFG) == 0xffffffffu) { failed("the card does not answer"); return; }
    if (!cp_cmd) cp_cmd = (uint16_t)((r16(R_CPCMD) & CPCMD_MASK) | CPCMD_RXCSUM);   /* rtl_init_one, rtl8169_set_features */
    w32(R_RXCFG, RXCFG_BASE);                                    /* rtl_init_rxcfg */
    irq_mask_and_ack();
    hw_init_8125();                                              /* rtl_hw_initialize */
    int ok = hw_reset();
    TELL(ok && !waits_failed ? KLOG_INFO : KLOG_WARN, "rtl8127: [3 reset] %s (waits that ran out %u, mcu %02x, %u ms)", ok ? "done" : "did NOT end",
         waits_failed, r8(R_MCU), (uint32_t)(clock_ms() - t0));
    if (!ok) { failed("the MAC's reset did not end"); return; }
    uint8_t got[6];
    int real = read_mac(got, &mac_from);
    if (real) memcpy(mac, got, 6);
    else if (!have_mac) {                                        /* eth_random_addr */
        put_le32(mac + 2, (uint32_t)clock_tsc());
        mac[0] = 0x02;
        mac[1] = pdev->bus;
    }
    have_mac = 1;
    rar_set(mac);
    if (nif) memcpy(nif->i.mac, mac, 6);
    TELL(real ? KLOG_INFO : KLOG_ERR, "rtl8127: [4 address] %s", real ? (mac_from ? "from the card (MAC0)" : "from the card") : "the card has NONE of its own: made up");
    w16(R_CPCMD, cp_cmd);                                        /* rtl8169_set_features: VLAN tags stay (RxConfig, below) */
    pci_commit();
    w8(R_PMCH, (uint8_t)(r8(R_PMCH) | D3_NO_PLL_DOWN));          /* rtl_set_d3_pll_down, VER_80 */
    dash_driver(OOB_CMD_DRIVER_START);
    pci_enable(pdev, PCI_EN_MEM | PCI_EN_MASTER);
    phy_resume();
    firmware();
    phy_id = (uint32_t)(phy_rd(P_ID1) & 0xffff) << 16 | (uint32_t)(phy_rd(P_ID2) & 0xffff);
    rtl8127a_1_hw_phy_config();
    if (sfp) r8127_sfp_init_10g();
    int pr = phy_soft_reset(!sfp);
    int pma = phy_ocp_rd(RTL_MDIO_PMA_SPEED);
    TELL(pr && !ocp_errors ? KLOG_INFO : KLOG_WARN, "rtl8127: [6 PHY] id %08x, %s, its speeds %04x (10G %s, 5G %s, 2.5G %s), reset %s, %u ms after the start",
         phy_id, sfp ? "SFP+ (RTL8127ATF)" : "copper", pma & 0xffff, pma >= 0 && pma & PMA_10000 ? "yes" : "no", pma >= 0 && pma & PMA_5000 ? "yes" : "no",
         pma >= 0 && pma & PMA_2500 ? "yes" : "no", pr ? "done" : "did NOT end", (uint32_t)(clock_ms() - t0));
    if (!cleanup()) TELL(KLOG_WARN, "rtl8127: the reset before the rings did not end (waits that ran out %u)", waits_failed);
    rings_base();
    hw_start(cp_cmd, (uintptr_t)txr, (uintptr_t)rxr, RX_MAX, 1500, promisc_on);
    pcie_setup();
    n_tx = n_rx = n_big = n_bad = n_irq = n_full = n_frag = tx_unheard = 0;
    said = had_link = 0;
    t_first = 0;
    fails = 0;
    if (adv_cap > adv_max) adv_cap = adv_max;
    if (!sfp) phy_config_aneg(adv_cap, pause_on, 1);
    st = S_RUN;
    t_link = t_hang = t_tick = t_net = t_nolink = t_heard = clock_ms();
    irq_on();
    log_regs("set up");
    ksnprintf(m, sizeof m, "%d", adv_cap);
    TELL(waits_failed || ocp_errors ? KLOG_WARN : KLOG_INFO, "rtl8127: [7 set up] %d receive and %d send descriptors, %s, offering up to %s Mbit/s%s, %u ms in all%s; waiting for a link",
         NRX, NTX, irq_kind == IRQ_KIND_MSIX ? "MSI-X" : irq_kind ? "MSI" : "polling", sfp ? "10000 (fixed)" : m, pause_on ? " with pause frames" : "",
         (uint32_t)(clock_ms() - t0), waits_failed || ocp_errors ? " (some waits ran out: NOT all of it may have been taken)" : "");
}

/* ------------------------------------------------------------- the link */
static void progress(uint64_t now)
{
    static const struct { int bit; uint32_t ms; const char *t; } at[] = {
        { SAID_5S, 5000, "5 s with a link" }, { SAID_30S, 30000, "30 s with a link" }, { SAID_10M, 600000, "10 minutes with a link" } };
    if (!(said & SAID_TX) && n_tx && tx_head != 0) {
        said |= SAID_TX;
        klog(KLOG_INFO, "rtl8127: [9 sent] the card has taken the first frame (%u ms after the link)", (uint32_t)(now - t_first));
    }
    for (int i = 0; i < 3; i++) {
        if (said & at[i].bit || now - t_first < at[i].ms) continue;
        said |= at[i].bit;
        t_told = now;
        int bad = !n_rx || (n_tx && !(said & SAID_TX)) || (said & SAID_ASK && !(said & SAID_ACK)) || n_bad;
        log_counts(at[i].t, bad ? KLOG_WARN : KLOG_INFO);
        if (bad && i < 2) log_regs(!n_rx ? "NOTHING RECEIVED" : !(said & SAID_TX) ? "NOTHING SENT" : "not all is well");
        if (irq_kind && !n_irq && n_rx) {
            klog(KLOG_WARN, "rtl8127: no interrupts by %s: %s", irq_kind == IRQ_KIND_MSIX ? "MSI-X" : "MSI", irq_no ? "polling" : "the other kind");
            irq_no |= irq_kind == IRQ_KIND_MSIX ? IRQ_F_NO_MSIX : IRQ_F_NO_MSI;
            irq_on();
        }
        return;
    }
    if (now - t_told >= 3600000) { t_told = now; log_counts("the last hour", KLOG_INFO); }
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
    if (type == 6) klog(KLOG_WARN, "rtl8127: [12 DHCP] the server refuses");
    if (!bit || said & bit) return;
    said |= bit;
    klog(KLOG_INFO, "rtl8127: [12 DHCP] %s (%u ms after the link)", out ? "asked for an address" : type == 2 ? "a server offers one" : "the server gave it",
         (uint32_t)(clock_ms() - t_first));
}

static int lower(int s) { return s > 5000 ? 5000 : s > 2500 ? 2500 : 1000; }

/* the highest speed is no longer offered; 0 when there is nothing lower to go to */
static int step_down(const char *reason)
{
    if (sfp || adv_cap <= 1000) return 0;
    int was = adv_cap;
    adv_cap = lower(adv_cap);
    klog(KLOG_WARN, "rtl8127: %s at up to %d Mbit/s: now offering up to %d (the other side offers %04x/%04x/%04x)", reason, was, adv_cap,
         phy_rd(P_ANLPAR), phy_rd(P_STAT1000), phy_ocp_rd(RTL_MDIO_AN_10GBT_STAT));
    phy_config_aneg(adv_cap, pause_on, 1);
    return 1;
}

/* no link: the cable, or a speed the cable does not carry; 1: the card starts anew */
static int no_link(uint64_t now)
{
    uint32_t t = (uint32_t)(now - t_nolink);
    if (t < 15000) return 0;
    int lp = phy_rd(P_ANLPAR), lp10 = phy_ocp_rd(RTL_MDIO_AN_10GBT_STAT);
    int partner = (lp > 0 && lp & 0x1fe0) || (lp10 > 0 && lp10 & (LP_2500 | LP_5000 | LP_10000));
    if (partner && step_down("the other side answers, but no link comes up")) { t_nolink = now; return 0; }
    if (!partner && !(said & SAID_CABLE)) {
        said |= SAID_CABLE;
        log_regs("no link");
        TELL(KLOG_WARN, "rtl8127: no [8 link] after 15 s and nobody answers on the cable: is it in, and the other end on?");
    }
    return 0;
}

/* no network yet, or no more; 1: the card starts anew */
static int no_net(uint64_t now)
{
    if (nif && !nif->admin_up) { t_net = now; return 0; }
    if (mbps && (!nif || nif->i.configured)) {
        if (again) klog(KLOG_NOTICE, "rtl8127: the network works after %d new starts of the card", again);
        again = 0;
        t_net = now;
        return 0;
    }
    if (!mbps && no_link(now)) return 1;
    uint32_t t = (uint32_t)(now - t_net), most = FEW ? (mbps ? 45000 : 60000) : 300000;
    if (t < most) return 0;
    if (!mbps && adv_cap < adv_max) {                        /* the lower speeds gave no link either: the cause is elsewhere */
        klog(KLOG_INFO, "rtl8127: no link at lower speeds either: offering up to %d Mbit/s again", adv_max);
        adv_cap = adv_max;
    }
    klog(KLOG_WARN, "rtl8127: %s for %u s (sent %u, received %u): starting the card anew, for the %d. time", mbps ? "a link but NO ADDRESS" : "NO LINK",
         t / 1000, n_tx, n_rx, again + 1);
    log_regs(mbps ? "no address" : "still no link");
    again++;
    start();
    return 1;
}

static void tx_tell(void)
{
    if (!tx_due) return;
    tx_due = 0;
    BARRIER();
    if (st == S_RUN && !gone) w16(R_TXPOLL, 1);                 /* rtl8169_doorbell */
}

/* what the card has sent goes back to us (rtl_tx); with frames still waiting, the doorbell again (Linux's "8168 hack") */
static int tx_reclaim(void)
{
    int moved = 0;
    while (tx_head != tx_i && !(txr[tx_head].opts1 & D_OWN)) { tx_head = (tx_head + 1) % NTX; moved = 1; }
    if (moved && tx_head != tx_i && st == S_RUN) w16(R_TXPOLL, 1);
    return moved;
}

/* the link works, but do frames pass? */
static void watch(uint64_t now)
{
    tx_reclaim();
    if (tx_head == tx_i || tx_head != hang_head) { hang_head = tx_head; t_hang = now; }
    else if (now - t_hang > 1000) w16(R_TXPOLL, 1);
    if (now - t_hang > 3000) {
        klog(KLOG_ERR, "rtl8127: the card does not send (oldest %d, next %d, its status %08x): starting anew", tx_head, tx_i, txr[tx_head].opts1);
        log_regs("stuck");
        start();
        return;
    }
    if (now - t_heard < quiet_ms || tx_unheard < 5) return;
    klog(KLOG_ERR, "rtl8127: nothing received for %u s, %u frames sent: starting anew", (uint32_t)((now - t_heard) / 1000), tx_unheard);
    log_counts("deaf", KLOG_WARN);
    log_regs("deaf");
    quiet_ms = quiet_ms < 300000 ? quiet_ms * 2 : 600000;
    t_heard = now;
    start();
}

static void link_change(int s, int f, uint64_t now)
{
    int was = mbps;
    mbps = s;
    fd = f;
    t_link = t_hang = t_heard = now;
    tx_unheard = 0;
    if (!s) {
        t_nolink = now;
        drops_t[0] = drops_t[1];
        drops_t[1] = drops_t[2];
        drops_t[2] = now;
        klog(KLOG_WARN, "rtl8127: the link is gone (was %d Mbit/s; PHY status %04x, PHYSR %04x)", was, phy_rd(P_BMSR), phy_rd(P_PHYSR));
        if (drops_t[0] && now - drops_t[0] < 60000 && was > 1000 && was >= adv_cap) {
            drops_t[0] = drops_t[1] = drops_t[2] = 0;
            step_down("the link dropped 3 times in a minute");
        }
        return;
    }
    tx_lpi_off();                                            /* r8169_phylink_handler */
    if (!had_link) t_net = now;
    had_link = 1;
    if (!t_first) t_first = t_told = now;
    TELL(KLOG_INFO, "rtl8127: [8 link] link up %d Mbit/s %s duplex, %u ms after the start (PHYSR %04x, the other side offers %04x/%04x/%04x, pause %s)", s,
         f ? "full" : "half", (uint32_t)(now - t_start), phy_rd(P_PHYSR), phy_rd(P_ANLPAR), phy_rd(P_STAT1000), phy_ocp_rd(RTL_MDIO_AN_10GBT_STAT),
         r32(R_PHYSTATUS) & 0x60 ? "on" : "off");
    log_regs("link");
}

/* the top of this file: nothing heard since this version came, over a card that worked */
static void on_probation(uint64_t now)
{
    if (now - probation < 25000) return;
    probation = 0;
    klog(KLOG_ERR, "rtl8127: the version before this one had a working network, this one has heard nothing for 25 s (%s): back to the one before",
         st != S_RUN ? "the card did not start" : mbps ? "it has a link" : "no link");
    log_counts("deaf", KLOG_WARN);
    log_regs("deaf");
    __asm__ volatile ("ud2");
}

/* out of D3, its registers in place; was: its power state before */
static int wake(const struct pci_dev *d)
{
    int pm = pci_find_cap(d, PCI_CAP_PM), was = 0;
    if (!have_bars) for (int i = 0; i < 6; i++) bars[i] = pci_read32(d, (uint16_t)(0x10 + 4 * i));
    have_bars = 1;
    if (pm) {
        uint16_t v = pci_read16(d, (uint16_t)(pm + 4));
        was = v & 3;
        pci_write16(d, (uint16_t)(pm + 4), (uint16_t)((v & ~0x0103u) | 0x8000u));
        if (was) delay_us(20000);
    }
    for (int i = 0; i < 6; i++) if (pci_read32(d, (uint16_t)(0x10 + 4 * i)) != bars[i]) pci_write32(d, (uint16_t)(0x10 + 4 * i), bars[i]);
    pci_enable(d, PCI_EN_MEM);
    return was;
}

static void look_gone(uint64_t now)
{
    if (now - t_gone < 10000) return;
    t_gone = now;
    if (pci_read16(pdev, 0) != pdev->vendor) return;
    wake(pdev);
    if (r32(R_TXCFG) == 0xffffffffu) return;
    klog(KLOG_NOTICE, "rtl8127: the card answers again: starting it");
    gone = 0;
    start();
}

/* net_if.c asks twice a second, more often at a start */
static int r_link(struct netp_if *n)
{
    (void)n;
    if (!mmio) return 0;
    uint64_t now = clock_ms();
    if (gone) { look_gone(now); return NETP_LINK_LATER; }
    if (probation) on_probation(now);
    if (st == S_FAILED) { if (now >= t_retry) start(); return NETP_LINK_LATER; }
    if (st != S_RUN) return NETP_LINK_LATER;
    if (r32(R_TXCFG) == 0xffffffffu) {
        gone = 1;
        mbps = 0;
        t_gone = now;
        klog(KLOG_ERR, "rtl8127: the card does not answer any more, it is looked for every 10 s (PCI %04x:%04x, 04 %04x)", pci_read16(pdev, 0), pci_read16(pdev, 2),
             pci_read16(pdev, 4));
        return 0;
    }
    int f = 0, s = phy_link(&f, sfp);
    if (s != mbps) link_change(s, f, now);
    if (now - t_tick >= 400) {
        t_tick = now;
        if (irq_kind) w32(R_IMR, IRQ_BITS);                      /* should one have been lost */
        if (!no_net(now) && mbps) { progress(now); watch(now); }
        if (st != S_RUN) return NETP_LINK_LATER;
    }
    return mbps ? NETP_LINK_UP | (fd ? NETP_LINK_FD : 0) | mbps << 8 : NETP_LINK_LATER;
}

/* ------------------------------------------------------------ the frames */
static int tx_free(void) { return (tx_head + NTX - 1 - tx_i) % NTX; }

/* room for k descriptors?  The card's progress is in the descriptors (no register to read) */
static int tx_room(int k)
{
    if (tx_free() >= k) return 1;
    tx_reclaim();
    if (tx_free() >= k) return 1;
    tx_tell();
    for (int t = 0; t < 200; t++) {                          /* 2 ms: the whole ring at 10 Gbit/s is 0.6 */
        delay_us(10);
        tx_reclaim();
        if (tx_free() >= k) return 1;
        if (clock_ms() - t_hang > 100 && tx_head == hang_head) break;   /* it stands: do not wait each time */
    }
    return tx_free() >= k;
}

#define TX_BATCH 16
static int r_tx(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    if (st != S_RUN || !mbps || gone) return -ENOBUFS;
    if (len < 14 || len > max_frame) return -EMSGSIZE;
    int all = len < 60 ? 60 : len, k = (all + BUFSZ - 1) / BUFSZ;
    if (!tx_room(k)) { n_full++; return -ENOBUFS; }
    if (!(said & SAID_ASK)) look(frame, len, 1);
    int first = tx_i;
    for (int at = 0, piece = 0;; piece++) {                  /* rtl8169_start_xmit with its fragments: the first one is the card's last */
        uint8_t *b = txbuf + tx_i * BUFSZ;
        int l = all - at < BUFSZ ? all - at : BUFSZ, last = at + l == all;
        int copy = len - at < l ? len - at : l;
        memcpy(b, (const uint8_t *)frame + at, (size_t)copy);
        if (copy < l) memset(b + copy, 0, (size_t)(l - copy));
        txr[tx_i].addr = (uint64_t)(uintptr_t)b;
        txr[tx_i].opts2 = 0;
        txr[tx_i].opts1 = (uint32_t)l | (tx_i == NTX - 1 ? D_EOR : 0) | (piece ? D_OWN : D_FS) | (last ? D_LS : 0);
        tx_i = (tx_i + 1) % NTX;
        if (last) break;
        at += l;
    }
    BARRIER();
    txr[first].opts1 |= D_OWN;
    n_tx++;
    tx_unheard++;
    if (++tx_due >= TX_BATCH || !tx_more) tx_tell();
    return 0;
}

static int r_rx_ready(struct netp_if *n) { (void)n; return mmio && st == S_RUN && !(rxr[rx_i].opts1 & D_OWN); }

/* the frame at rx_i, in one or more descriptors (FS ... LS): its length without the CRC, 0 when it is not complete yet,
 * -1 when it was dropped.  The last descriptor's length is the whole frame's or its own piece's: the datasheets say the
 * first; a value no larger than one buffer behind full ones can only be the second. */
#define MAXPIECES (RX_MAX / BUFSZ)
static int rx_one(uint8_t *buf, int cap)
{
    int k = 0, bad = 0, at = 0;
    uint32_t s = 0, first = rxr[rx_i].opts1;
    if (!(first & D_FS)) {                                   /* not the start of a frame: one descriptor away */
        rx_give(rx_i);
        rx_i = (rx_i + 1) % NRX;
        n_bad++;
        if (!(said & SAID_BAD)) klog(KLOG_WARN, "rtl8127: a receive descriptor without its frame's start (status %08x)", first);
        said |= SAID_BAD;
        return -1;
    }
    for (;; k++) {
        s = rxr[(rx_i + k) % NRX].opts1;
        if (s & D_OWN) return 0;
        BARRIER();
        if (s & D_LS || k >= MAXPIECES - 1) break;
    }
    int field = (int)(s & 0x3fff);
    int total = k && field <= BUFSZ ? k * BUFSZ + field : field;
    if (!(s & D_LS) || s & RX_RES || total < 18 || total > (k + 1) * BUFSZ || (k && total <= k * BUFSZ)) bad = 1;
    total -= 4;                                              /* the CRC */
    int big = !bad && total > cap;
    for (int i = 0; i <= k; i++) {
        int l = total - at < BUFSZ ? total - at : BUFSZ;
        if (!bad && !big && l > 0) { memcpy(buf + at, rxbuf + rx_i * BUFSZ, (size_t)l); at += l; }
        rx_give(rx_i);
        rx_i = (rx_i + 1) % NRX;
    }
    if (bad) {
        n_bad++;
        if (!(said & SAID_BAD)) klog(KLOG_WARN, "rtl8127: a damaged frame (status %08x, %d bytes in %d pieces%s)", s, field, k + 1, s & RX_CRC ? ", CRC" : "");
        said |= SAID_BAD;
        return -1;
    }
    if (k) {
        n_frag++;
        if (!(said & SAID_FRAG)) klog(KLOG_INFO, "rtl8127: the first frame in %d pieces (%d bytes; the last one says %d: %s)", k + 1, total, field,
                                      field > BUFSZ ? "the whole frame" : "its own piece");
        said |= SAID_FRAG;
    }
    if (big) {
        n_big++;
        if (!(said & SAID_BIG)) klog(KLOG_WARN, "rtl8127: a frame of %d bytes is too large for us (%d): dropped, as all like it", total, cap);
        said |= SAID_BIG;
        return -1;
    }
    return total;
}

static int r_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    if (st != S_RUN) return 0;
    if (tx_more) { tx_more = 0; tx_tell(); }                 /* net.ko ended in the middle of a burst */
    while (r_rx_ready(n)) {
        int len = rx_one(buf, cap < max_frame ? cap : max_frame);
        if (!len) break;
        t_heard = clock_ms();
        tx_unheard = 0;
        if (len < 0) { n->i.rx_dropped++; continue; }
        if (!n_rx++) {
            said |= SAID_RX;
            klog(KLOG_INFO, "rtl8127: [10 received] the first frame came in (%u ms after the link, %d bytes, type %02x%02x)",
                 (uint32_t)(t_first ? t_heard - t_first : 0), len, buf[12], buf[13]);
        }
        proven = 1;
        probation = 0;
        quiet_ms = 40000;
        if (!(said & SAID_ACK)) look(buf, len, 0);
        return len;
    }
    return 0;
}

/* net_bridge.c looks this up by name and asks again twice a second */
int rtl8127_promisc(struct netp_if *n, int on)
{
    (void)n;
    if (!mmio || gone) return -ENODEV;
    promisc_on = !!on;
    if (st == S_RUN) w32(R_RXCFG, (r32(R_RXCFG) & ~(uint32_t)ACCEPT_ALL) | (on ? ACCEPT_ALL : 0));
    return 0;
}
MOD_EXPORT(rtl8127_promisc)

/* net_if.c looks this up by name: 1 before several frames, 0 after them */
int rtl8127_more(struct netp_if *n, int on)
{
    (void)n;
    tx_more = on;
    if (!on) tx_tell();
    return 0;
}
MOD_EXPORT(rtl8127_more)

/* net_big.c looks this up by name and asks again twice a second: the largest packet that it may send and receive.  As in
 * Linux's rtl_jumbo_config, pause frames are no longer offered once frames are larger (the chip cannot do both): the link
 * negotiates again, once. */
int rtl8127_mtu(struct netp_if *n, int mtu)
{
    (void)n;
    max_frame = (mtu < 1500 ? 1500 : mtu > 9000 ? 9000 : mtu) + 18;
    if (max_frame > 1518 && pause_on && !sfp) {
        pause_on = 0;
        if (mmio && !gone && st == S_RUN) {
            klog(KLOG_INFO, "rtl8127: frames up to %d bytes: no pause frames any more, as in Linux; the link negotiates again", max_frame - 18);
            phy_config_aneg(adv_cap, 0, 1);
        }
    }
    return max_frame - 18;
}
MOD_EXPORT(rtl8127_mtu)

/* net_why.c looks this up by name: how far the card is, in plain English, for ifconfig and Settings */
int rtl8127_state(struct netp_if *n, char *b, int cap)
{
    (void)n;
    uint64_t now = clock_ms();
    int l;
    if (!mmio) return 0;
    if (gone) l = ksnprintf(b, (size_t)cap, "the network card does not answer; it is looked for every 10 s");
    else if (st == S_FAILED) l = ksnprintf(b, (size_t)cap, "the network card did not start: %s; again in %u s", why, now < t_retry ? (uint32_t)(t_retry - now) / 1000 : 0);
    else if (st != S_RUN) l = ksnprintf(b, (size_t)cap, "the network card starts");
    else if (!mbps) l = ksnprintf(b, (size_t)cap, "the network card runs, but has no link for %u s: is the cable in, and the other end on?", (uint32_t)(now - t_nolink) / 1000);
    else l = ksnprintf(b, (size_t)cap, "a link of %d Mbit/s, %u frames sent, %u received", mbps, n_tx, n_rx);
    if (again && l > 0 && l < cap) l += ksnprintf(b + l, (size_t)(cap - l), " (started anew %d times)", again);
    return l;
}
MOD_EXPORT(rtl8127_state)

/* nothing in or out any more: at an unload (rtl8169_down) or before the power goes (rtl_shutdown: a magic packet wakes it) */
static void stop(int power_off)
{
    if (!mmio || gone || st == S_OFF) return;
    irq_off();
    if (sfp) r8127_sfp_sds_phy_reset();                          /* rtl8169_down: the fibre link goes down */
    cleanup();
    mac_ocp_mod(0xc0ac, 0x1f80, 0);                              /* rtl_disable_exit_l1 */
    if (power_off) wol_magic();
    else {
        phy_mod(P_BMCR, 0, BMCR_PDOWN);                          /* phy_suspend */
        dash_driver(OOB_CMD_DRIVER_STOP);
    }
    rar_set(mac);
    st = S_OFF;
    mbps = 0;
    pci_write16(pdev, 4, (uint16_t)(pci_read16(pdev, 4) & ~4));
    int pm = pci_find_cap(pdev, PCI_CAP_PM);
    klog(KLOG_INFO, "rtl8127: stopped (%s)", power_off ? "a magic packet wakes the computer" : "shut down");
    if (power_off && pm) pci_write16(pdev, (uint16_t)(pm + 4), 0x8103);              /* PME on, D3hot */
}

static void r_wol(struct netp_if *n) { (void)n; stop(1); }

static void r_phy_dump(struct netp_if *n, char *b, int cap)
{
    (void)n;
    ksnprintf(b, (size_t)cap, "BMCR %04x BMSR %04x ANAR %04x ANLPAR %04x 10G %04x/%04x PHYSR %04x", phy_rd(P_BMCR), phy_rd(P_BMSR), phy_rd(P_ANAR),
              phy_rd(P_ANLPAR), phy_ocp_rd(RTL_MDIO_AN_10GBT_CTRL), phy_ocp_rd(RTL_MDIO_AN_10GBT_STAT), phy_rd(P_PHYSR));
}

static const struct netp_drv drv = { "rtl8127", r_tx, r_rx, r_rx_ready, r_link, r_wol, r_phy_dump };

/* ----------------------------------------------------------- /proc/rtl8127 */
static void proc_text(struct ptext *t)
{
    uint32_t v[12];
    if (!mmio) { ptext_printf(t, "state no card\n"); return; }
    ptext_printf(t, "chip RTL8127A xid %03x revision %02x txconfig %08x dash %d/%d %s\n", xid, pdev->revision, txconfig, dash_type, dash_on, sfp ? "sfp" : "copper");
    ptext_printf(t, "state %s%s%s starts %d again %d\n", gone ? "gone" : st == S_RUN ? "running" : st == S_FAILED ? "failed" : "off", st == S_FAILED ? ": " : "",
                 st == S_FAILED ? why : "", starts, again);
    ptext_printf(t, "link %d full %d offered %d pause %d interrupts %s %u\n", mbps, fd, adv_cap, pause_on, irq_kind == IRQ_KIND_MSIX ? "msi-x" : irq_kind ? "msi" : "polling", n_irq);
    ptext_printf(t, "firmware %s writes %d\n", fw_ver[0] ? fw_ver : "none", fw_writes);
    if (gone) return;
    ptext_printf(t, "phy id %08x bmcr %04x bmsr %04x anar %04x anlpar %04x ctrl1000 %04x stat1000 %04x 10gctrl %04x 10gstat %04x pma %04x physr %04x\n", phy_id,
                 phy_rd(P_BMCR), phy_rd(P_BMSR), phy_rd(P_ANAR), phy_rd(P_ANLPAR), phy_rd(P_CTRL1000), phy_rd(P_STAT1000), phy_ocp_rd(RTL_MDIO_AN_10GBT_CTRL),
                 phy_ocp_rd(RTL_MDIO_AN_10GBT_STAT), phy_ocp_rd(RTL_MDIO_PMA_SPEED), phy_rd(P_PHYSR));
    ptext_printf(t, "mac command %02x rxconfig %08x mask %08x status %08x phystatus %08x cplus %04x mcu %02x rxmax %u\n", r8(R_CHIPCMD), r32(R_RXCFG),
                 r32(R_IMR), r32(R_ISR), r32(R_PHYSTATUS), r16(R_CPCMD), r8(R_MCU), r16(R_RXMAX));
    ptext_printf(t, "rings receive %d send %d oldest %d free %d largest %d\n", rx_i, tx_i, tx_head, tx_free(), max_frame - 18);
    ptext_printf(t, "counts sent %u received %u damaged %u toolarge %u pieces %u ringfull %u\n", n_tx, n_rx, n_bad, n_big, n_frag, n_full);
    if (tally(v))
        ptext_printf(t, "card sent %u received %u rxerrors %u missed %u toolong %u runt %u pausein %u pauseout %u macerrors %u macmissed %u nodescrx %u nodesctx %u\n",
                     v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11]);
}
static struct ptext_file proc_file = { "/proc/rtl8127", proc_text, 0, 0, 0 };

/* ------------------------------------------------- the state of a reload
 * the card runs on, the next instance goes on at the same descriptors */
#define R_STATE_VERSION 1
#define R_STATE_MAGIC   0x37323152u  /* "R127" */
struct r_state {
    uint32_t magic, size;
    uint8_t  bus, dev, fn, proven;
    uint16_t vendor, device;
    uint64_t blk;
    int32_t  nrx, ntx, bufsz, rx_i, tx_i, tx_head, irq_no, starts, mbps, fd, adv_cap, sfp, dash_type, pause_on, promisc, max_frame;
    uint32_t xid, txconfig, phy_id;
    uint8_t  mac[6], pad[2];
};
static struct r_state adopt_buf;
static int adopt;

static long r_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct r_state *s = buf;
    if (!mmio || gone || !pdev || st != S_RUN || cap < sizeof *s) return -1;
    memset(s, 0, sizeof *s);
    s->magic = R_STATE_MAGIC;
    s->size = sizeof *s;
    s->bus = pdev->bus; s->dev = pdev->dev; s->fn = pdev->fn;
    s->vendor = pdev->vendor; s->device = pdev->device;
    s->proven = (uint8_t)(proven && mbps && clock_ms() - t_heard < 30000);
    s->blk = (uintptr_t)blk;
    s->nrx = NRX; s->ntx = NTX; s->bufsz = BUFSZ;
    s->rx_i = rx_i; s->tx_i = tx_i; s->tx_head = tx_head;
    s->irq_no = irq_no; s->starts = starts; s->mbps = mbps; s->fd = fd; s->adv_cap = adv_cap; s->sfp = sfp; s->dash_type = dash_type;
    s->pause_on = pause_on; s->promisc = promisc_on; s->max_frame = max_frame;
    s->xid = xid; s->txconfig = txconfig; s->phy_id = phy_id;
    memcpy(s->mac, mac, 6);
    return (long)sizeof *s;
}

static int r_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct r_state *s = buf;
    if (len >= 16 && s->magic == R_STATE_MAGIC) probation = s->proven ? clock_ms() : 0;
    if (version != R_STATE_VERSION || len != sizeof *s || s->magic != R_STATE_MAGIC || s->nrx != NRX || s->ntx != NTX || s->bufsz != BUFSZ) return -EPROTO;
    adopt_buf = *s;
    adopt = 1;
    blk = (uint8_t *)(uintptr_t)s->blk;
    return 0;
}

static int take_over(const struct pci_dev *d)
{
    const struct r_state *s = &adopt_buf;
    adopt = 0;
    if (s->bus != d->bus || s->dev != d->dev || s->fn != d->fn || s->device != d->device || dma_get()) return -ENODEV;
    if ((r8(R_CHIPCMD) & (CMD_TXENB | CMD_RXENB)) != (CMD_TXENB | CMD_RXENB) || r32(R_RXD_LO) != (uint32_t)(uintptr_t)rxr) return -EIO;
    rx_i = s->rx_i; tx_i = s->tx_i; tx_head = s->tx_head;
    irq_no = s->irq_no; starts = s->starts; mbps = s->mbps; fd = s->fd; adv_cap = s->adv_cap; sfp = s->sfp; dash_type = s->dash_type;
    pause_on = s->pause_on; promisc_on = s->promisc; max_frame = s->max_frame;
    xid = s->xid; txconfig = s->txconfig; phy_id = s->phy_id;
    memcpy(mac, s->mac, 6);
    have_mac = 1;
    had_link = !!mbps;
    t_start = t_link = t_hang = t_first = t_told = t_tick = t_heard = t_net = t_nolink = clock_ms();
    said = ~(SAID_5S | SAID_30S | SAID_IRQ);
    st = S_RUN;
    return 0;
}

/* --------------------------------------------------------- entry points */
static int r_init(struct module *self)
{
    self_m = self;
    long ms = kcmdline_int("rtl8127.maxspeed", 10000);
    adv_max = ms >= 10000 ? 10000 : ms >= 5000 ? 5000 : ms >= 2500 ? 2500 : 1000;
    adv_cap = adv_max;
    ptext_add(&proc_file, self);
    return 0;
}

static int r_probe(struct module *self, const struct pci_dev *d)
{
    if (mmio) return -EBUSY;                                 /* one card */
    if (d->vendor != 0x10EC || d->device != 0x8127 || pci_read16(d, 0) != d->vendor) return -ENODEV;
    have_bars = again = 0;
    int was = wake(d), bar = -1;
    for (int i = 0; i < 6 && bar < 0; i++) if (!d->bar_io[i] && d->bar_size[i]) bar = i;   /* the first memory BAR, as Linux */
    if (bar < 0) { klog(KLOG_ERR, "rtl8127: the card has no memory BAR"); return -ENODEV; }
    mmio = (volatile uint8_t *)pci_map_bar(d, bar);
    if (!mmio) return -ENODEV;
    pdev = d;
    t_gone = t_net = clock_ms();
    txconfig = r32(R_TXCFG);
    gone = txconfig == 0xffffffffu;
    xid = txconfig >> 20 & 0xfcf;
    int warm = !gone && adopt && take_over(d) == 0;
    if (!warm) {
        if (dma_get()) goto fail;
        klog(KLOG_INFO, "rtl8127: [1 found] 10ec:%04x revision %02x, registers in BAR %d (%u KiB)%s", d->device, d->revision, bar, (uint32_t)(d->bar_size[bar] >> 10),
             was ? ", it was asleep" : "");
        log_pci();
        if (gone) klog(KLOG_ERR, "rtl8127: the card does not answer (PCI 04 %04x, power state %d): it is looked for every 10 s", pci_read16(d, 4), was);
        else {
            /* rtl8169_get_chip_version: { 0x7cf, 0x6c9, RTL_GIGA_MAC_VER_80, "RTL8127A" } */
            int known = (xid & 0x7cf) == 0x6c9;
            sfp = (mac_ocp_rd(0xd006) & 0xff) == 0x07;            /* rtl_init_one: sfp_mode */
            dash_type = d->revision == 0x04;                       /* rtl_get_dash_type: RTL_DASH_25_BP */
            dash_on = dash_type && eri_read(0x128, ERIAR_OOB) & 1; /* r8168ep_check_dash */
            klog(known ? KLOG_INFO : KLOG_WARN, "rtl8127: [2 chip] XID %03x (txconfig %08x): %s, %s, DASH %s%s", xid, txconfig,
                 known ? "RTL8127A" : "NOT the RTL8127A that Linux knows (trying anyway)", sfp ? "an SFP+ cage (RTL8127ATF)" : "copper",
                 !dash_type ? "none" : dash_on ? "on" : "off", adv_max < 10000 ? ", speed cut by rtl8127.maxspeed" : "");
            pci_enable(d, PCI_EN_MASTER);
            start();
        }
        if (!have_mac) {                                     /* it goes on trying: an interface has to be there */
            put_le32(mac + 2, (uint32_t)clock_tsc());
            mac[0] = 0x02;
            mac[1] = d->bus;
        }
    }
    nif = netp_attach(&drv, d, mac, self);
    if (!nif) { stop(0); goto fail; }
    nif->hwid = txconfig;
    if (warm) {
        klog(KLOG_INFO, "rtl8127: took over the running card (receive %d, send %d, %d Mbit/s)%s", rx_i, tx_i, mbps, probation ? ", on probation" : "");
        irq_on();
    }
    return 0;
fail:
    mmio = 0;
    pdev = 0;
    return -ENODEV;
}

static void r_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self;
    if (d != pdev) return;
    irq_off();
    netp_detach(nif);
    if (!handover) stop(0);
    nif = 0;
    mmio = 0;
    pdev = 0;
    st = S_OFF;
}

static void r_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    kmfree(fw_data);
    fw_data = 0;
}

MOD_INFO_BEGIN("rtl8127", "1.0", "Realtek RTL8127A 10 Gbit Ethernet")
    .state_version = R_STATE_VERSION,
    .npci = 1,
    .pci = { { 0x10EC, 0x8127, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
    .init = r_init,
    .exit = r_exit,
    .probe = r_probe,
    .remove = r_remove,
    .save_state = r_save,
    .load_state = r_load,
MOD_INFO_END
