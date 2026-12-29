// SPDX-License-Identifier: GPL-2.0-only
/* aqc113.c -- the Aquantia/Marvell AQC113 family (AQC113C: PCI 1d6a:14c0), 10 Gbit/s down to 10 Mbit/s over copper, polled and
 * with MSI-X or MSI (net_priv.h driver, module aqc113).
 *
 * The hardware's side (the firmware's mailbox, the set-up, the filters) is aqc113_hw.c, from Linux 7.3's "atlantic"
 * (GPL-2.0, Copyright (C) 2014-2019 aQuantia Corporation, 2019-2020 Marvell International Ltd.); the reset in step() and
 * the descriptors follow it too.  The rings, the steps, polling, the module's take-over and the log are DeviOS's.
 *
 * THE CARD has a firmware of its own in flash; nothing is loaded from here.  It runs the PHY and the link by itself: we
 * write our wishes into a mailbox and read the state there.  The reset asks its boot code to start the firmware again, which
 * brings the card into order whatever a system before us left.  Nothing in it lasts: Linux does the same reset at its start.
 *
 * THE START is a row of steps that wait without holding the computer up (step(), from net_if.c's polls); only the probe
 * waits for them, 5 s at most.  A start that fails is tried again after 2, 4, ... 60 s, for ever: this card can be the only
 * way into a computer.  The log numbers the steps, so that the last number says where it got stuck:
 *   [1 found] [2 reset] [3 firmware] [4 address] [5 set up] [6 link] [7 sent] [8 received] [9 interrupt] [10 DHCP]
 * then lines that count what the card and what we have seen, 5 s, 30 s, 10 min after the link and every hour.  Lines with ERR
 * or WARN level tell what is wrong.
 *
 * WHAT IT LOOKS AFTER ITSELF (a_link, twice a second): no link for 20 s: negotiate again; for 60 s: a new start, then every
 * 5 minutes (a pulled cable: every 5 minutes only).  Frames that do not leave for 3 s, or nothing received for 40 s while
 * we ask: a new start (then after 80 s, 160 s, ... 10 minutes).  No interrupts: MSI in place of MSI-X, then polling.
 * A NEW VERSION of this driver (modreload) that follows one that worked and hears nothing for 25 s ends itself with a fault
 * (on_probation): the loader, module.c, then puts the version before it back, as after any crash in the first 60 s.
 *
 * Frames up to 1514 bytes each way, or up to what net_big.c asks for (aqc113_mtu, 9014 at most); a larger one is dropped as a
 * whole and counted.
 *
 * Command line: aqc113.noirq (polling), aqc113.msi (MSI, not MSI-X).
 * Tests. */
#include <stdint.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "net_priv.h"
#include "module.h"
#include "irq.h"

/* ---------------------------------------------------------------- state */
#define NRX   2048
#define NTX   512
#define BUFSZ 2048                   /* a frame that needs more takes several descriptors, each way */
/* a descriptor: we write an address; the card writes over a receive descriptor when it has filled it */
struct desc { volatile uint64_t a, b; };
#define RX_DD       1u               /* b: bits 0-15 status, 16-31 the frame's length (in its last descriptor) */
#define RX_EOP      2u
#define RX_MACERR   4u
#define RX_DMAERR   0x1000u          /* a, low half */
#define TX_DATA     1u               /* b, low half; bits 4-19 the piece's length; high half, from bit 14: the frame's length */
#define TX_EOP      (1u << 21)
#define TX_WB       (1u << 27)
#define RING_BYTES  ((NRX + NTX) * 16)           /* a whole number of pages */
#define DMA_BYTES   (RING_BYTES + (NRX + NTX) * BUFSZ)
#define RX_BATCH    32               /* descriptors read before they go back to the card */
static uint8_t *blk;
static struct desc *rxr, *txr;
static uint8_t *rxbuf, *txbuf;
static volatile uint8_t *mmio;
static int rx_i, tx_i, tx_head, rx_due;
static int tx_more, tx_due;                      /* frames follow at once; frames in the ring that the card was not told of */
static struct module *self_m;
static const struct pci_dev *pdev;
static struct netp_if *nif;
static uint8_t mac[6];
static int have_mac;
static int irq_h = -1, irq_kind, irq_no;         /* IRQ_KIND_*; what did not work (IRQ_F_NO_*) */

enum { S_OFF, S_RESET, S_BOOT, S_ACTIVE, S_RUN, S_FAILED };
static int st;                       /* where the start is */
static uint64_t t_step, t_start, t_retry;
static uint32_t boot_ms;
static int starts, fails;            /* since the module was loaded; in a row */

static int mbps, had_link, tries;    /* the link; since the last start; what was tried without one */
static uint32_t link_raw;
static uint64_t t_link, t_first, t_tick, t_hang, t_heard, t_told;
static int hang_head;
static uint32_t quiet_ms;            /* how long without a frame before the next new start */
static uint32_t n_tx, n_rx, n_big, n_bad, n_irq, n_full, tx_unheard;
static int gone, all_frames, proven;
static int max_frame = 1518;         /* a VLAN tag more than 1514 */
static uint64_t probation;           /* since when this version has to show that it works; 0: it has, or it is no new one */
static uint32_t health;
/* A NETWORK THAT DOES NOT COME UP (a start with a desktop and no network, and nobody could see why): whatever it was,
 * everything from the card's reset on is done again, for as long as it takes.  Without a link after 30 s; with one but without
 * an address after 45 s, because a switch with spanning tree keeps a new port shut for its first 30 s and a new start would
 * begin that again.  After four times more rarely, and with one line in the log each.  A card that does not answer at all is
 * looked for every 10 s. */
static int again;                    /* new starts in a row without a network */
static uint64_t t_net;               /* the network worked, or the card was set up, or got its first link since then */
static uint64_t t_gone;
static const char *why;              /* the last start that failed */
static uint32_t bars[6];
static int have_bars;
#define FEW (again < 4)
#define TELL(level, ...) do { if (FEW) klog(level, __VA_ARGS__); } while (0)
#define SAID_TX    1                 /* log lines written since the start */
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
static int said;

#ifdef AQC113_MODEL
static uint32_t rd(int r);
static void wr(int r, uint32_t v);
#elif defined AQC113_GUEST           /* the model inside a guest */
uint32_t fakeaqc_rd(int r);
void fakeaqc_wr(int r, uint32_t v);
#define rd fakeaqc_rd
#define wr fakeaqc_wr
#else
static uint32_t rd(int r) { return *(volatile uint32_t *)(mmio + r); }
static void wr(int r, uint32_t v) { *(volatile uint32_t *)(mmio + r) = v; }
#endif

#include "aqc113_hw.c"

/* -------------------------------------------------------------- the log */
static void log_regs(const char *when)
{
    uint32_t m[2], p[2];
    if (!FEW) return;
    fw_read(O_MAC_HEALTH, m, 2);
    fw_read(O_PHY_HEALTH, p, 2);
    klog(KLOG_INFO, "aqc113: %s: BOOT %08x request %x mailbox %x/%x mode %08x MTU %u wishes %08x link %08x can %08x partner %08x MAC %08x %08x PHY %08x %08x (%u C)",
         when, rd(R_BOOT), rd(R_FW_REQ), rd(R_FW_WROTE), rd(R_FW_BUSY), rd(IN(I_CONTROL)), rd(IN(I_MTU)), rd(IN(I_LINK)), rd(OUT(O_LINK)),
         rd(OUT(O_CAPS)), rd(OUT(O_PARTNER)), m[0], m[1], p[0], p[1], p[0] >> 8 & 0xFF);
    klog(KLOG_INFO, "aqc113: %s: receive 5100 %08x 5104 %08x 5280 %08x 5700 %08x 5710 %08x 5714 %08x 5580 %08x 5590 %08x 55b0 %08x ring %08x %08x %08x head %x tail %x buffer %08x dropped %u",
         when, rd(R_L2), rd(R_RPF2), rd(R_VLAN), rd(R_RPB), rd(R_RPB_SIZE), rd(R_RPB_XOFF), rd(R_RPO), rd(R_LRO_EN), rd(0x55B0), rd(R_RX_LO(0)), rd(R_RX_HI),
         rd(R_RX_CTL(0)), rd(R_RX_HEAD), rd(R_RX_TAIL), rd(R_RX_BUF), rd(R_RX_DROP));
    klog(KLOG_INFO, "aqc113: %s: send 7800 %08x 7900 %08x 7910 %08x 7914 %08x 7a1c %08x 7b04 %08x 7b40 %08x ring %08x %08x %08x head %x tail %x; interrupts 2000 %08x 2060 %08x 2090 %08x 2100 %08x 2180 %08x 2300 %08x 5a30 %08x",
         when, rd(R_TPO), rd(R_TPB), rd(R_TPB_SIZE), rd(R_TPB_WM), rd(R_LT_CTL), rd(R_TDM_LIM), rd(R_TX_INT), rd(R_TX_LO(0)), rd(R_TX_HI), rd(R_TX_CTL(0)),
         rd(R_TX_HEAD), rd(R_TX_TAIL), rd(R_ISR), rd(R_IMSR), rd(R_IAMR), rd(R_IMAP), rd(R_IMAP_GEN), rd(R_IGCR), rd(R_RX_INT));
}

static void log_pci(void)
{
    int c = pci_find_cap(pdev, PCI_CAP_PCIE), pm = pci_find_cap(pdev, PCI_CAP_PM);
    klog(KLOG_INFO, "aqc113: PCI 04 %04x 06 %04x, PCIe control %04x status %04x, link %04x (x%d, generation %d) control %04x, power %04x, MSI at %x, MSI-X at %x, extended tags %x",
         pci_read16(pdev, 4), pci_read16(pdev, 6), c ? pci_read16(pdev, (uint16_t)(c + 8)) : 0, c ? pci_read16(pdev, (uint16_t)(c + 10)) : 0,
         c ? pci_read16(pdev, (uint16_t)(c + 18)) : 0, c ? pci_read16(pdev, (uint16_t)(c + 18)) >> 4 & 63 : 0, c ? pci_read16(pdev, (uint16_t)(c + 18)) & 15 : 0,
         c ? pci_read16(pdev, (uint16_t)(c + 16)) : 0, pm ? pci_read16(pdev, (uint16_t)(pm + 4)) : 0, pci_find_cap(pdev, PCI_CAP_MSI),
         pci_find_cap(pdev, PCI_CAP_MSIX), rd(R_PCI_CTL) >> 5 & 1);
}

/* what the firmware counted since its start: sent, not sent, received, damaged */
static void fw_counts(uint32_t c[4])
{
    uint32_t v[29], ver = 0;
    fw_read(O_VERSION + 12, &ver, 1);
    fw_read(O_STATS, v, 29);
    if (ver & 15) { c[0] = v[18]; c[1] = v[20]; c[2] = v[4]; c[3] = v[6]; }                          /* statistics_b0_s */
    else { c[0] = v[23]; c[1] = v[17]; c[2] = v[24]; c[3] = v[22]; }                                 /* statistics_a0_s */
}

static void log_counts(const char *when, int level)
{
    uint32_t c[4];
    fw_counts(c);
    klog(level, "aqc113: %s: sent %u (card %u, failed %u), received %u (card %u, to memory %u), damaged %u (card %u), too large %u, no buffer %u, ring full %u, "
         "interrupts %u, starts %d; receive ring %d (card %x), send ring %d (card %x)", when, n_tx, c[0], c[1], n_rx, c[2], rd(R_RX_FRAMES), n_bad, c[3], n_big,
         rd(R_RX_DROP), n_full, n_irq, starts, rx_i, rd(R_RX_HEAD), tx_i, rd(R_TX_HEAD));
}

/* ------------------------------------------------------------ the rings */
static int dma_get(void)
{
    if (!blk && !(blk = mod_dma_alloc(self_m, DMA_BYTES, 4096))) return -ENOMEM;
    rxr = (struct desc *)blk;
    txr = rxr + NRX;
    rxbuf = blk + RING_BYTES;
    txbuf = rxbuf + NRX * BUFSZ;
    return 0;
}

static void rx_give(int i)           /* a receive descriptor for the card again */
{
    rxr[i].b = 0;
    rxr[i].a = (uint64_t)(uintptr_t)(rxbuf + i * BUFSZ);
}

static void rx_tail(void)
{
    rx_due = 0;
    __asm__ volatile ("" ::: "memory");
    wr(R_RX_TAIL, (uint32_t)((rx_i + NRX - 1) % NRX));       /* the card may fill the ring up to the last one we read */
}

static void rings_base(void)
{
    memset(blk, 0, RING_BYTES);
    for (int i = 0; i < NRX; i++) rx_give(i);
    rx_i = tx_i = tx_head = rx_due = tx_due = tx_more = 0;
}

/* --------------------------------------------------- interrupts (irq.h) */
static int a_ack(void *arg)
{
    (void)arg;
    if (!mmio || gone || st != S_RUN) return 0;
    uint32_t s = rd(R_ISR);
    if (s == 0xFFFFFFFFu) return 0;
    if (!n_irq++ && !(said & SAID_IRQ)) {
        said |= SAID_IRQ;
        klog(KLOG_INFO, "aqc113: [9 interrupt] the first one came (causes %08x)", s);
    }
    wr(R_ISCR, s);
    wr(R_IMSR, 1);                                           /* the card masked it when it sent it */
    return 1;
}

static void irq_off(void)
{
    if (mmio) { wr(R_IMCR, 0xFFFFFFFF); wr(R_ISCR, 0xFFFFFFFF); }
    if (irq_h < 0) return;
    void (*fr)(int) = (void (*)(int))mod_symbol("irq_free");
    if (fr) fr(irq_h);
    irq_h = -1;
}

/* after each reset of the card, and after a take-over: it may have forgotten its table */
static void irq_on(void)
{
    typedef int (*req_fn)(const struct pci_dev *, irq_ack_fn, void *, const char *, struct module *, unsigned);
    req_fn req = (req_fn)mod_symbol("irq_request");
    irq_off();
    irq_kind = 0;
    if (!kcmdline_has("aqc113.noirq") && req) {
        if (kcmdline_has("aqc113.msi")) irq_no |= IRQ_F_NO_MSIX;
        if (!(irq_no & IRQ_F_NO_MSIX) && (irq_h = req(pdev, a_ack, 0, "aqc113", self_m, IRQ_F_NO_MSI | IRQ_F_NO_INTX)) >= 0) irq_kind = IRQ_KIND_MSIX;
        else if (!(irq_no & IRQ_F_NO_MSI) && (irq_h = req(pdev, a_ack, 0, "aqc113", self_m, IRQ_F_NO_MSIX | IRQ_F_NO_INTX)) >= 0) irq_kind = IRQ_KIND_MSI;
    }
    if (!irq_kind) {
        irq_h = -1;
        klog(KLOG_INFO, "aqc113: no device interrupts: polling");
        return;
    }
    wr(R_IGCR, irq_kind == IRQ_KIND_MSIX ? 0x20000022 : 0x20000021);
    wr(R_IMSR, 1);
}

/* ------------------------------------------------------------ the start */
/* the firmware is asked to start again; step() goes on */
static void begin(void)
{
    uint64_t now = clock_ms();
    mbps = 0;
    link_raw = 0;
    irq_off();
    rings_stop(0);
    wr(R_FW_REQCLR, 1);
    wr(R_BOOT, B_REBOOT);                                    /* hw_atl2_utils_soft_reset */
    st = S_RESET;
    t_step = t_start = now;
    starts++;
}

static void failed(const char *reason)
{
    uint32_t wait = fails < 5 ? 2000u << fails : 60000u;
    fails++;
    st = S_FAILED;
    why = reason;
    t_retry = clock_ms() + wait;
    klog(KLOG_ERR, "aqc113: the start FAILED: %s (BOOT %08x request %x mailbox %x/%x alive %08x); again in %u s", reason, rd(R_BOOT), rd(R_FW_REQ),
         rd(R_FW_WROTE), rd(R_FW_BUSY), rd(R_ALIVE), wait / 1000);
}

/* the firmware runs: who it is, then "active" and the largest frame (aq_a2_fw_init) */
static void fw_hello(void)
{
    uint32_t v[4], f[3];
    int rc = fw_read(O_VERSION, v, 4), rc2 = filter_caps(f);
    TELL(rc || rc2 ? KLOG_WARN : KLOG_INFO, "aqc113: [3 firmware] version %u.%u.%u (MAC %u.%u.%u, PHY %u.%u.%u), interface %u, chip %08x, filters %08x %08x %08x (ours from %d, address %d)%s",
         v[0] & 0xFF, v[0] >> 8 & 0xFF, v[0] >> 16, v[1] & 0xFF, v[1] >> 8 & 0xFF, v[1] >> 16, v[2] & 0xFF, v[2] >> 8 & 0xFF, v[2] >> 16, v[3] & 15,
         rd(R_HW_VER), f[0], f[1], f[2], art_base, uc_base, rc || rc2 ? ": its answers do NOT settle" : "");
    wr(IN(I_CONTROL), (rd(IN(I_CONTROL)) & ~15u) | MODE_ACTIVE);
    wr(IN(I_MTU), 16352);
    fld(R_FW_WROTE, 1, 0, 1);
}

static void get_mac(void)
{
    uint8_t m[8];
    put_le32(m, rd(IN(I_MAC)));
    put_le32(m + 4, rd(IN(I_MAC + 4)));
    int ok = (m[0] | m[1] | m[2]) && !(m[0] & 1);            /* aq_nic_is_valid_ether_addr */
    if (ok) memcpy(mac, m, 6);
    else if (!have_mac) {                                    /* Linux takes a random one here */
        put_le32(mac + 2, (uint32_t)clock_tsc());
        mac[0] = 0x02;
        mac[1] = pdev->bus;
    }
    have_mac = 1;
    TELL(ok ? KLOG_INFO : KLOG_ERR, "aqc113: [4 address] %s", ok ? "from the card" : "the card has NONE of its own: made up");
    if (nif) memcpy(nif->i.mac, mac, 6);
}

static void set_up(void)
{
    get_mac();
    n_tx = n_rx = n_big = n_bad = n_irq = n_full = tx_unheard = 0;
    said = had_link = tries = 0;
    fails = 0;
    t_first = 0;
    int bad = chip_init(mac);
    rings_base();
    ring_regs((uintptr_t)rxr, NRX, (uintptr_t)txr, NTX, BUFSZ / 1024);
    rx_tail();
    if (filter_set(all_frames)) bad |= 8;
    rings_go();
    itr_set(0);
    st = S_RUN;
    t_link = t_hang = t_tick = t_net = clock_ms();
    irq_on();
    log_regs("set up");
    TELL(bad ? KLOG_ERR : KLOG_INFO, "aqc113: [5 set up] %s (%x), %d receive and %d send descriptors, %s, %u ms after the reset; waiting for a link",
         bad ? "NOT all of it was taken" : "done", bad, NRX, NTX, irq_kind == IRQ_KIND_MSIX ? "MSI-X" : irq_kind ? "MSI" : "polling",
         (uint32_t)(clock_ms() - t_start));
}

/* hw_atl2_utils_soft_reset's waits, one look at a time */
static void step(void)
{
    uint64_t now = clock_ms();
    uint32_t t = (uint32_t)(now - t_step), b, r;
    if (gone || st == S_OFF || st == S_RUN) return;
    if (st == S_FAILED) { if (now >= t_retry) begin(); return; }
    b = rd(R_BOOT);
    if (st == S_RESET) {
        if (b != 0xFFFFFFFFu && b & B_STARTED) { st = S_BOOT; boot_ms = t; t_step = now; }
        else if (t > 500) failed("the card's boot code does not answer");
    } else if (st == S_BOOT) {
        r = rd(R_FW_REQ) & 1;
        if (b == 0xFFFFFFFFu) b = 0;
        if (b & B_BAD) failed("its firmware did not start");
        else if (r) failed("it has no firmware in its flash");
        else if (b & B_DONE) {
            TELL(KLOG_INFO, "aqc113: [2 reset] the firmware started again (boot code %u ms, firmware %u ms, BOOT %08x)", boot_ms, t, b);
            fw_hello();
            st = S_ACTIVE;
            t_step = now;
        } else if (t > 3000) failed("its firmware does not come up");
    } else if (st == S_ACTIVE) {
        if (!(rd(R_FW_BUSY) & 1)) set_up();
        else if (t > 5000) failed("the firmware does not take \"active\"");
    }
}

/* ------------------------------------------------------------- the link */
/* the steps after the link, once each; then the counts */
static void progress(uint64_t now)
{
    static const struct { int bit; uint32_t ms; const char *t; } at[] = {
        { SAID_5S, 5000, "5 s with a link" }, { SAID_30S, 30000, "30 s with a link" }, { SAID_10M, 600000, "10 minutes with a link" } };
    if (!(said & SAID_TX) && n_tx && rd(R_TX_HEAD) & 0x1FFF) {
        said |= SAID_TX;
        klog(KLOG_INFO, "aqc113: [7 sent] the card has taken the first frame (%u ms after the link, head %x, written back %d)",
             (uint32_t)(now - t_first), rd(R_TX_HEAD), (int)((uint32_t)txr[0].b >> 20 & 1));
    }
    for (int i = 0; i < 3; i++) {
        if (said & at[i].bit || now - t_first < at[i].ms) continue;
        said |= at[i].bit;
        t_told = now;
        int bad = !n_rx || (n_tx && !(said & SAID_TX)) || (said & SAID_ASK && !(said & SAID_ACK)) || n_bad;
        log_counts(at[i].t, bad ? KLOG_WARN : KLOG_INFO);
        if (bad && i < 2) log_regs(!n_rx ? "NOTHING RECEIVED" : !(said & SAID_TX) ? "NOTHING SENT" : "not all is well");
        if (irq_kind && !n_irq && n_rx) {
            klog(KLOG_WARN, "aqc113: no interrupts by %s: %s", irq_kind == IRQ_KIND_MSIX ? "MSI-X" : "MSI", irq_no ? "polling" : "the other kind");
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
    if (type == 6) klog(KLOG_WARN, "aqc113: [10 DHCP] the server refuses");
    if (!bit || said & bit) return;
    said |= bit;
    klog(KLOG_INFO, "aqc113: [10 DHCP] %s (%u ms after the link)", out ? "asked for an address" : type == 2 ? "a server offers one" : "the server gave it",
         (uint32_t)(clock_ms() - t_first));
}

/* no network yet, or no more; 1: the card starts again */
static int no_net(uint64_t now)
{
    if (nif && !nif->admin_up) { t_net = now; return 0; }                           /* turned off by hand */
    if (mbps && (!nif || nif->i.configured)) {
        if (again) klog(KLOG_NOTICE, "aqc113: the network works after %d new starts of the card", again);
        again = 0;
        t_net = now;
        return 0;
    }
    uint32_t t = (uint32_t)(now - t_net), most = FEW ? (mbps ? 45000 : 30000) : mbps ? 300000 : 120000;
    if (!mbps && !tries && t >= 15000) {
        tries = 1;
        log_regs("no link");
        TELL(KLOG_WARN, "aqc113: no [6 link] after 15 s: %s", had_link ? "waiting for the cable" : "negotiating again");
        if (!had_link) fw_again();
    }
    if (t < most) return 0;
    klog(KLOG_WARN, "aqc113: %s for %u s (sent %u, received %u): starting the card again, for the %d. time", mbps ? "a link but NO ADDRESS" : "NO LINK",
         t / 1000, n_tx, n_rx, again + 1);
    log_regs(mbps ? "no address" : "still no link");
    again++;
    begin();
    return 1;
}

/* the firmware's own view: a fault, too hot */
static void look_health(void)
{
    uint32_t m[2], p[2];
    if (fw_read(O_MAC_HEALTH, m, 2) || fw_read(O_PHY_HEALTH, p, 2)) return;
    uint32_t h = (m[0] & 2) | (p[0] & 6) << 4;
    if (h == health) return;
    health = h;
    klog(h ? KLOG_ERR : KLOG_INFO, "aqc113: the firmware says: MAC %s (code %x), PHY %s (code %x), %u degrees%s", m[0] & 2 ? "FAULT" : "good", m[1] & 0xFFFF,
         p[0] & 2 ? "FAULT" : "good", p[1] & 0xFFFF, p[0] >> 8 & 0xFF, p[0] & 4 ? ", TOO HOT" : "");
}

/* the link works, but do frames pass? */
static void watch(uint64_t now)
{
    int h = (int)(rd(R_TX_HEAD) & 0x1FFF);
    if (h == tx_i || h != hang_head) { hang_head = h; t_hang = now; }
    if (now - t_hang > 3000) {
        klog(KLOG_ERR, "aqc113: the card does not send (head %x, tail %x): starting again", h, tx_i);
        log_regs("stuck");
        begin();
        return;
    }
    if (now - t_heard < quiet_ms || tx_unheard < 5) return;
    klog(KLOG_ERR, "aqc113: nothing received for %u s, %u frames sent: starting again", (uint32_t)((now - t_heard) / 1000), tx_unheard);
    log_counts("deaf", KLOG_WARN);
    log_regs("deaf");
    quiet_ms = quiet_ms < 300000 ? quiet_ms * 2 : 600000;
    t_heard = now;
    begin();
}

static int speed(uint32_t v)
{
    static const uint16_t s[8] = { 0, 10, 100, 1000, 2500, 5000, 10000, 0 };
    return v >> 4 & 8 ? 0 : s[v >> 4 & 7];
}

static void link_change(uint32_t v, uint64_t now)
{
    int s = speed(v);
    link_raw = v;
    if (s == mbps) return;
    int was = mbps;
    mbps = s;
    t_link = t_hang = t_heard = now;
    tx_unheard = 0;
    tries = 0;
    if (!s) {
        klog(KLOG_WARN, "aqc113: the link is gone (was %d Mbit/s, status %08x, PHY %08x)", was, v, rd(OUT(O_PHY_HEALTH)));
        return;
    }
    if (!had_link) t_net = now;
    had_link = 1;
    if (!t_first) t_first = t_told = now;
    itr_set(s);
    tx_shares();
    TELL(KLOG_INFO, "aqc113: [6 link] %d Mbit/s %s duplex, %u ms after the reset (status %08x: state %u, pause %s%s, EEE %u; the other side offers %08x)", s,
         v & 1u << 11 ? "full" : "half", (uint32_t)(now - t_start), v, v & 15, v & 1u << 9 ? "in" : "-", v & 1u << 8 ? " out" : "", v >> 10 & 1, rd(OUT(O_PARTNER)));
    log_regs("link");
}

/* the top of this file: nothing heard since this version came, over a card that worked */
static void on_probation(uint64_t now)
{
    if (now - probation < 25000) return;
    probation = 0;
    klog(KLOG_ERR, "aqc113: the version before this one had a working network, this one has heard nothing for 25 s (%s): back to the one before",
         st != S_RUN ? "the card did not start" : mbps ? "it has a link" : "no link");
    log_counts("deaf", KLOG_WARN);
    log_regs("deaf");
    __asm__ volatile ("ud2");
}

/* out of D3, its registers in place, no wake-up signal waiting; was: its power state before */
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

/* from nothing: another system's rings off before the card may write to memory */
static void cold(void)
{
    rings_stop(1);
    pci_enable(pdev, PCI_EN_MASTER);
    begin();
}

/* the card did not answer: does it now? */
static void look_gone(uint64_t now)
{
    if (now - t_gone < 10000) return;
    t_gone = now;
    if (pci_read16(pdev, 0) != pdev->vendor) return;
    wake(pdev);
    if (rd(R_ALIVE) == 0xFFFFFFFFu && rd(R_BOOT) == 0xFFFFFFFFu) return;
    klog(KLOG_NOTICE, "aqc113: the card answers again: starting it");
    gone = 0;
    cold();
}

/* net_if.c asks twice a second, more often at a start: the place for everything that has to be looked after */
static int a_link(struct netp_if *n)
{
    (void)n;
    if (!mmio) return 0;
    if (gone) { look_gone(clock_ms()); return NETP_LINK_LATER; }
    if (probation) on_probation(clock_ms());
    if (st != S_RUN) { step(); return NETP_LINK_LATER; }
    uint32_t v = rd(OUT(O_LINK));
    uint64_t now = clock_ms();
    if (v == 0xFFFFFFFFu && rd(R_ALIVE) == 0xFFFFFFFFu) {
        gone = 1;
        mbps = 0;
        t_gone = now;
        klog(KLOG_ERR, "aqc113: the card does not answer any more, it is looked for every 10 s (PCI %04x:%04x, 04 %04x)", pci_read16(pdev, 0), pci_read16(pdev, 2), pci_read16(pdev, 4));
        return 0;
    }
    if (v != link_raw) link_change(v, now);
    if (now - t_tick >= 400) {
        uint32_t s0 = (uint32_t)(t_tick / 10000);
        t_tick = now;
        if (irq_kind) wr(R_IMSR, 1);                         /* should one have been lost */
        if (now / 10000 != s0) look_health();
        if (!no_net(now) && mbps) { progress(now); watch(now); }
        if (st != S_RUN) return NETP_LINK_LATER;
    }
    return mbps ? NETP_LINK_UP | (link_raw & 1u << 11 ? NETP_LINK_FD : 0) | mbps << 8 : NETP_LINK_LATER;                /* about 8 s after the reset on the first real one */
}

/* ------------------------------------------------------------ the frames */
static int tx_free(void) { return (tx_head + NTX - 1 - tx_i) % NTX; }

/* net_sock.c says when several frames come in a row (aqc113_more): the card hears of 16 at a time, and of the rest after
 * the last.  Nobody is in the middle of that when the card is asked for received frames. */
#define TX_BATCH 16
static void tx_tell(void)
{
    if (!tx_due) return;
    tx_due = 0;
    __asm__ volatile ("" ::: "memory");
    if (st == S_RUN && !gone) wr(R_TX_TAIL, (uint32_t)tx_i);
}

/* room for k descriptors?  Reading the card's position takes about as long as sending a frame: only when it is needed */
static int tx_room(int k)
{
    if (tx_free() >= k) return 1;
    tx_tell();
    for (int t = 0; t < 200; t++) {                          /* 2 ms: the whole ring at 10 Gbit/s is 0.6 */
        int h = (int)(rd(R_TX_HEAD) & 0x1FFF);
        if (h < NTX) tx_head = h;
        if (tx_free() >= k + NTX / 8 || (t && tx_free() >= k)) return 1;
        if (clock_ms() - t_hang > 100 && h == hang_head) break;                      /* it stands: do not wait each time */
        delay_us(10);
    }
    return tx_free() >= k;
}

/* smp-net: net.ko's own CPU and programs' threads call a_tx and a_rx without the kernel's lock (under net.ko's lock, which
 * a reload's save_state does not take): a_save closes the rings to them and waits for the call inside to end */
static volatile int a_saving, a_inside;
static int a_in(void)
{
    __atomic_add_fetch(&a_inside, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&a_saving, __ATOMIC_SEQ_CST)) return 1;
    __atomic_sub_fetch(&a_inside, 1, __ATOMIC_RELEASE);
    return 0;
}
static void a_out(void) { __atomic_sub_fetch(&a_inside, 1, __ATOMIC_RELEASE); }

static int a_tx_ring(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    if (st != S_RUN || !mbps || gone) return -ENOBUFS;       /* without a link nothing leaves the ring */
    if (len < 14 || len > max_frame) return -EMSGSIZE;
    if (!tx_room((len + BUFSZ - 1) / BUFSZ)) { n_full++; return -ENOBUFS; }
    if (!(said & SAID_ASK)) look(frame, len, 1);
    int all = len < 60 ? 60 : len;
    for (int at = 0;;) {                                     /* a piece in each descriptor */
        uint8_t *b = txbuf + tx_i * BUFSZ;
        int l = all - at < BUFSZ ? all - at : BUFSZ, last = at + l == all;
        if (len < 60) memset(b + len, 0, (size_t)(60 - len));
        memcpy(b, (const uint8_t *)frame + at, (size_t)(len < 60 ? len : l));
        txr[tx_i].a = (uint64_t)(uintptr_t)b;
        txr[tx_i].b = (uint64_t)((uint32_t)all << 14) << 32 | TX_DATA | (uint32_t)l << 4 | (last ? TX_EOP | TX_WB : 0);
        if (last) break;
        at += l;
        tx_i = (tx_i + 1) % NTX;
    }
    __asm__ volatile ("" ::: "memory");
    n_tx++;
    tx_unheard++;
    tx_i = (tx_i + 1) % NTX;
    if (++tx_due >= TX_BATCH || !tx_more) tx_tell();
    return 0;
}

static int a_rx_ready(struct netp_if *n) { (void)n; return mmio && st == S_RUN && !a_saving && (rxr[rx_i].b & RX_DD); }

/* the frame at rx_i, in one or more descriptors: its length, 0 when it is not complete yet, -1 when it was dropped */
static int rx_one(uint8_t *buf, int cap)
{
    int k = 0, total = 0, bad = 0, at = 0;
    uint64_t b;
    for (;; k++) {                                           /* up to its last descriptor */
        b = rxr[(rx_i + k) % NRX].b;
        if (!(b & RX_DD)) return 0;
        __asm__ volatile ("" ::: "memory");
        if (b & RX_MACERR || (uint32_t)rxr[(rx_i + k) % NRX].a & RX_DMAERR) bad = 1;
        if (b & RX_EOP || k >= NRX - 2) break;
    }
    total = (int)(b >> 16 & 0xFFFF);
    if (!(b & RX_EOP) || total < 14 || total <= k * BUFSZ || total > (k + 1) * BUFSZ) bad = 1;
    int big = !bad && total > cap;
    for (int i = 0; i <= k; i++) {
        int l = i < k ? BUFSZ : total - k * BUFSZ;
        if (!bad && !big) { memcpy(buf + at, rxbuf + rx_i * BUFSZ, (size_t)l); at += l; }
        rx_give(rx_i);
        rx_i = (rx_i + 1) % NRX;
        if (++rx_due >= RX_BATCH) rx_tail();
    }
    if (bad) {
        n_bad++;
        if (!(said & SAID_BAD)) klog(KLOG_WARN, "aqc113: a damaged frame (status %04x, %d bytes in %d pieces)", (uint32_t)b & 0xFFFF, total, k + 1);
        said |= SAID_BAD;
    } else if (big) {
        n_big++;
        if (!(said & SAID_BIG)) klog(KLOG_INFO, "aqc113: a frame of %d bytes is too large for us (%d): dropped, as all like it", total, cap);
        said |= SAID_BIG;
    }
    return bad || big ? -1 : total;
}

static int a_rx_ring(struct netp_if *n, uint8_t *buf, int cap)
{
    if (st != S_RUN) {
        if (mmio && st != S_OFF) step();
        return 0;
    }
    if (tx_more) { tx_more = 0; tx_tell(); }                 /* net.ko ended in the middle of a burst */
    while (a_rx_ready(n)) {
        int len = rx_one(buf, cap < max_frame ? cap : max_frame);
        if (!len) break;
        t_heard = clock_ms();
        tx_unheard = 0;
        if (!mbps) link_change(rd(OUT(O_LINK)), t_heard);    /* there must be a link: frames come before net_if.c asks */
        if (len < 0) { n->i.rx_dropped++; continue; }
        if (!n_rx++) {
            said |= SAID_RX;
            klog(KLOG_INFO, "aqc113: [8 received] the first frame came in (%u ms after the link, %d bytes, type %02x%02x)",
                 (uint32_t)(t_first ? t_heard - t_first : 0), len, buf[12], buf[13]);
        }
        proven = 1;
        probation = 0;
        quiet_ms = 40000;
        if (!(said & SAID_ACK)) look(buf, len, 0);
        return len;
    }
    if (rx_due) rx_tail();
    return 0;
}

static int a_tx(struct netp_if *n, const void *frame, int len)
{
    if (!a_in()) return -ENOBUFS;
    int r = a_tx_ring(n, frame, len);
    a_out();
    return r;
}
static int a_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    if (!a_in()) return 0;
    int r = a_rx_ring(n, buf, cap);
    a_out();
    return r;
}

/* net_bridge.c looks this up by name and asks again twice a second */
int aqc113_promisc(struct netp_if *n, int on)
{
    (void)n;
    if (!mmio || gone) return -ENODEV;
    if (!!on == all_frames) return 0;
    all_frames = !!on;
    return st == S_RUN && filter_set(all_frames) ? -EIO : 0;
}
MOD_EXPORT(aqc113_promisc)

/* net_if.c looks this up by name: 1 before several frames, 0 after them */
int aqc113_more(struct netp_if *n, int on)
{
    (void)n;
    tx_more = on;
    if (!on) tx_tell();
    return 0;
}
MOD_EXPORT(aqc113_more)

/* net_big.c looks this up by name and asks again twice a second: the largest packet that it may send and receive */
int aqc113_mtu(struct netp_if *n, int mtu)
{
    (void)n;
    max_frame = (mtu < 1500 ? 1500 : mtu > 9000 ? 9000 : mtu) + 18;
    return max_frame - 18;
}
MOD_EXPORT(aqc113_mtu)

/* net_why.c looks this up by name: how far the card is, in plain English, for ifconfig and Settings */
int aqc113_state(struct netp_if *n, char *b, int cap)
{
    (void)n;
    uint64_t now = clock_ms();
    int l;
    if (!mmio) return 0;
    if (gone) l = ksnprintf(b, (size_t)cap, "the network card does not answer; it is looked for every 10 s");
    else if (st == S_FAILED) l = ksnprintf(b, (size_t)cap, "the network card did not start: %s; again in %u s", why, now < t_retry ? (uint32_t)(t_retry - now) / 1000 : 0);
    else if (st != S_RUN) l = ksnprintf(b, (size_t)cap, "the network card starts");
    else if (!mbps) l = ksnprintf(b, (size_t)cap, "the network card runs, but has no link for %u s: is the cable in, and the other end on?", (uint32_t)(now - t_net) / 1000);
    else l = ksnprintf(b, (size_t)cap, "a link of %d Mbit/s, %u frames sent, %u received", mbps, n_tx, n_rx);
    if (again && l > 0 && l < cap) l += ksnprintf(b + l, (size_t)(cap - l), " (started again %d times)", again);
    return l;
}
MOD_EXPORT(aqc113_state)

/* nothing in or out any more, and what Linux tells the firmware: at an unload (aq_nic_stop, aq_nic_deinit), or before the
 * power goes (aq_pci_shutdown): asleep, a magic packet wakes the computer */
static void stop(int power_off)
{
    if (!mmio || gone || st == S_OFF) return;
    int ran = st == S_RUN || st == S_ACTIVE;
    irq_off();
    rings_stop(0);
    fld(R_TPB, 1, 0, 0);
    fld(R_RPB, 1, 0, 0);
    if (ran && power_off) fw_sleep(mac);
    else if (ran) fw_down();
    st = S_OFF;
    mbps = 0;
    pci_write16(pdev, 4, (uint16_t)(pci_read16(pdev, 4) & ~4));
    int pm = pci_find_cap(pdev, PCI_CAP_PM);
    klog(KLOG_INFO, "aqc113: stopped (%s, link %08x)", power_off ? "a magic packet wakes the computer" : "shut down", rd(OUT(O_LINK)));
    if (power_off && pm) pci_write16(pdev, (uint16_t)(pm + 4), 0x8103);              /* PME on, D3hot */
}

static void a_wol(struct netp_if *n) { (void)n; stop(1); }

static const struct netp_drv drv = { "aqc113", a_tx, a_rx, a_rx_ready, a_link, a_wol, 0 };

/* ------------------------------------------------- the state of a reload
 * as e1000.c: the card runs on, the next instance goes on at the same descriptors */
#define A_STATE_VERSION 1
#define A_STATE_MAGIC   0x33315141u  /* "AQ13" */
struct a_state {
    uint32_t magic, size;
    uint8_t  bus, dev, fn, proven;
    uint16_t vendor, device;
    uint64_t blk;
    int32_t  nrx, ntx, bufsz, rx_i, tx_i, art_base, uc_base, irq_no, all_frames, starts;
    uint32_t link_raw, pad;
    uint8_t  mac[6], pad2[2];
};
static struct a_state adopt_buf;
static int adopt;

static long a_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct a_state *s = buf;
    if (!mmio || gone || !pdev || st != S_RUN || cap < sizeof *s) return -1;
    __atomic_store_n(&a_saving, 1, __ATOMIC_SEQ_CST);       /* smp-net: no call of another CPU in the rings from here on */
    for (uint64_t t0 = clock_us(); __atomic_load_n(&a_inside, __ATOMIC_SEQ_CST);) {
        if (clock_us() - t0 > 20000) { __atomic_store_n(&a_saving, 0, __ATOMIC_SEQ_CST); return -1; }  /* the next one starts cold */
        __asm__ volatile ("pause");
    }
    rx_tail();
    memset(s, 0, sizeof *s);
    s->magic = A_STATE_MAGIC;
    s->size = sizeof *s;
    s->bus = pdev->bus; s->dev = pdev->dev; s->fn = pdev->fn;
    s->vendor = pdev->vendor; s->device = pdev->device;
    s->proven = (uint8_t)(proven && mbps && clock_ms() - t_heard < 30000);
    s->blk = (uintptr_t)blk;
    s->nrx = NRX; s->ntx = NTX; s->bufsz = BUFSZ;
    s->rx_i = rx_i; s->tx_i = tx_i;
    s->art_base = art_base; s->uc_base = uc_base;
    s->irq_no = irq_no; s->all_frames = all_frames; s->starts = starts;
    s->link_raw = link_raw;
    memcpy(s->mac, mac, 6);
    return (long)sizeof *s;
}

static int a_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct a_state *s = buf;
    if (len >= 16 && s->magic == A_STATE_MAGIC) probation = s->proven ? clock_ms() : 0;   /* in every version's state */
    if (version != A_STATE_VERSION || len != sizeof *s || s->magic != A_STATE_MAGIC || s->nrx != NRX || s->ntx != NTX || s->bufsz != BUFSZ) return -EPROTO;
    adopt_buf = *s;
    adopt = 1;
    blk = (uint8_t *)(uintptr_t)s->blk;
    return 0;
}

static int take_over(const struct pci_dev *d)
{
    const struct a_state *s = &adopt_buf;
    adopt = 0;
    if (s->bus != d->bus || s->dev != d->dev || s->fn != d->fn || s->device != d->device || dma_get()) return -ENODEV;
    if (!(rd(R_RX_CTL(0)) >> 31) || !(rd(R_TX_CTL(0)) >> 31) || rd(R_RX_LO(0)) != (uint32_t)(uintptr_t)rxr) return -EIO;
    rx_i = s->rx_i;
    tx_i = s->tx_i;
    tx_head = (int)(rd(R_TX_HEAD) & 0x1FFF) % NTX;
    art_base = s->art_base; uc_base = s->uc_base;
    irq_no = s->irq_no; all_frames = s->all_frames; starts = s->starts;
    memcpy(mac, s->mac, 6);
    have_mac = 1;
    link_raw = s->link_raw;
    mbps = speed(link_raw);
    had_link = !!mbps;
    t_start = t_link = t_hang = t_first = t_told = t_tick = t_heard = t_net = clock_ms();
    said = ~(SAID_5S | SAID_30S | SAID_IRQ);                 /* it works: the first steps are not told again */
    st = S_RUN;
    return 0;
}

/* --------------------------------------------------------- entry points */
static int a_init(struct module *self)
{
    self_m = self;
    quiet_ms = 40000;
    return 0;
}

static int a_probe(struct module *self, const struct pci_dev *d)
{
    if (mmio) return -EBUSY;                                 /* one card */
    if (pci_read16(d, 0) != d->vendor) return -ENODEV;
    have_bars = again = 0;
    int was = wake(d);
    mmio = (volatile uint8_t *)pci_map_bar(d, 0);
    if (!mmio) return -ENODEV;
    pdev = d;
    gone = rd(R_ALIVE) == 0xFFFFFFFFu && rd(R_BOOT) == 0xFFFFFFFFu;
    t_gone = t_net = clock_ms();
    int warm = !gone && adopt && take_over(d) == 0;
    if (!warm) {
        if (dma_get()) goto fail;
        klog(KLOG_INFO, "aqc113: [1 found] 1d6a:%04x revision %02x, registers at %llx (%u KiB)%s", d->device, d->revision,
             (unsigned long long)d->bar[0], (uint32_t)(d->bar_size[0] >> 10), was ? ", it was asleep" : "");
        log_pci();
        log_regs("found");
        if (gone) klog(KLOG_ERR, "aqc113: the card does not answer (PCI 04 %04x, power state %d): it is looked for every 10 s", pci_read16(d, 4), was);
        else cold();
        for (uint64_t t0 = clock_ms(); !gone && st != S_RUN && st != S_FAILED && clock_ms() - t0 < 5000; delay_us(20)) step();
        if (!have_mac) {                                     /* it goes on trying: an interface has to be there */
            put_le32(mac + 2, (uint32_t)clock_tsc());
            mac[0] = 0x02;
            mac[1] = d->bus;
        }
    }
    nif = netp_attach(&drv, d, mac, self);
    if (!nif) { stop(0); goto fail; }
    if (warm) {
        klog(KLOG_INFO, "aqc113: took over the running card (receive %d, send %d, %d Mbit/s)%s", rx_i, tx_i, mbps, probation ? ", on probation" : "");
        irq_on();
    }
    return 0;
fail:
    mmio = 0;
    pdev = 0;
    return -ENODEV;
}

static void a_remove(struct module *self, const struct pci_dev *d, int handover)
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

#define ID(x) { 0x1D6A, x, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 }
MOD_INFO_BEGIN("aqc113", "1.3", "Aquantia/Marvell AQC113 10 Gbit Ethernet")
    .state_version = A_STATE_VERSION,
#ifdef AQC113_GUEST
    .npci = 1, .pci = { { 0x8086, 0x10D3, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
#else
    .npci = 5,                       /* AQC113C, 113, 113CS, 113CA, 114CS: one family for Linux too */
    .pci = { ID(0x14C0), ID(0x04C0), ID(0x94C0), ID(0x34C0), ID(0x93C0) },
#endif
    .init = a_init,
    .probe = a_probe,
    .remove = a_remove,
    .save_state = a_save,
    .load_state = a_load,
MOD_INFO_END
