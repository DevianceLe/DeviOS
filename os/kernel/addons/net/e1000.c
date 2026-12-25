/* e1000.c -- Intel 8254x/82574 gigabit Ethernet, polled (net_priv.h driver).
 *
 * 8086:100e is the 82540EM, QEMU's default NIC; 100f 82545EM and 10d3 82574L work the same way
 * with legacy descriptors.  One device.  MMIO through BAR0; 512 receive and
 * 64 transmit descriptors of 2 KiB buffers in the module's DMA block
 * (identity-mapped, so the addresses are physical).  512 receive buffers
 * hold a whole TCP receive window (net_sock.c, 512 KiB) of full-size
 * segments, so a main-loop pass that runs long loses none.  The poller reads the descriptor status bytes.
 *
 * Interrupts (irq.h): when the core has irq_request, the card's receive and link causes
 * (IMS: RXT0, RXO, RXDMT0, LSC) wake the main loop through MSI (the 82574) or its legacy line (the
 * 82540EM, QEMU's e1000); e_ack reads ICR, which clears the cause.  ITR caps the card at ~20000
 * interrupts a second.  Without them (an older core, no usable line) IMC masks everything and the
 * main loop's poll is all there is, as before.
 *
 * WAKING QEMU.  QEMU's user network (-netdev user) handles a frame at once, but it looks
 * at the sockets behind it only when QEMU's own loop runs, and that sleeps up to half a second when
 * nothing wakes it: every new connection took 498 ms, a name lookup up to that, a quarter of a UDP
 * stream was lost and a download got 11 MB/s.  A write to the receive tail wakes that loop, also one
 * that changes nothing, so e_tx writes it with every frame.  Under KVM the 82540EM's tail writes
 * are gathered (coalesced MMIO) until the next write to a register that is not, such as TDT: there
 * the one before TDT counts (QEMU sees both in one go).  The 82574 and a QEMU without KVM see each
 * write by itself: there the one after TDT counts.
 *
 * THE MODULE e1000.  The rings and buffers are one
 * block of the module's DMA memory; the interface (eth0, its addresses,
 * lease, sockets) is the core's (netp_attach).  On `modreload e1000` the
 * old instance leaves the card running (the receive ring keeps filling) and
 * saves where it is in the rings; the new one takes the card over at the
 * same descriptors and attaches to the same interface, so nothing is reset
 * and the link never drops. */
#include <stdint.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "net_priv.h"
#include "module.h"
#include "irq.h"

#define CTRL   0x0000
#define STATUS 0x0008
#define EERD   0x0014
#define ICR    0x00C0
#define ITR    0x00C4
#define IMS    0x00D0
#define IMC    0x00D8
#define IMS_BITS 0x000000D4u     /* LSC | RXDMT0 | RXO | RXT0 */
#define ITR_VAL  196             /* x 256 ns = 50 us between interrupts at least */
#define RCTL   0x0100
#define TCTL   0x0400
#define TIPG   0x0410
#define RDBAL  0x2800
#define RDBAH  0x2804
#define RDLEN  0x2808
#define RDH    0x2810
#define RDT    0x2818
#define TDBAL  0x3800
#define TDBAH  0x3804
#define TDLEN  0x3808
#define TDH    0x3810
#define TDT    0x3818
#define MTA    0x5200
#define RAL0   0x5400
#define RAH0   0x5404

#define NRX 512
#define NTX 64
struct rxd { volatile uint64_t addr; volatile uint16_t len, csum; volatile uint8_t status, err; volatile uint16_t special; };
struct txd { volatile uint64_t addr; volatile uint16_t len; volatile uint8_t cso, cmd, status, css; volatile uint16_t special; };
/* the DMA block: the rings (receive 8 KiB, transmit 1 KiB), then the buffers */
#define RING_OFF_RX  0
#define RING_OFF_TX  (NRX * 16)
#define RING_BYTES   ((NRX * 16 + NTX * 16 + 4095) & ~4095)
#define BUF_OFF_RX   RING_BYTES
#define BUF_OFF_TX   (RING_BYTES + NRX * 2048)
#define DMA_BYTES    (RING_BYTES + (NRX + NTX) * 2048)
static uint8_t *blk;
static struct rxd *rxr;
static struct txd *txr;
static uint8_t (*rxbuf)[2048];
static uint8_t (*txbuf)[2048];
static volatile uint8_t *mmio;
static int rx_i, tx_i, is_82574;
#define RX_BATCH 32              /* frames read before their buffers go back to the card (each write leaves the guest) */
static int rx_due, rx_run;       /* read, not handed back yet; handed back since the last access QEMU surely saw */
static struct module *self_m;
static const struct pci_dev *pdev;
static struct netp_if *nif;
static uint8_t mac[6];
static int irq_h = -1;

static uint32_t rd(int r) { return *(volatile uint32_t *)(mmio + r); }
static void wr(int r, uint32_t v) { *(volatile uint32_t *)(mmio + r) = v; }

/* the receive tail: the card may fill the ring up to the last frame we read */
static void rx_tail(void)
{
    rx_run += rx_due;
    rx_due = 0;
    __asm__ volatile ("" ::: "memory");
    wr(RDT, (uint32_t)((rx_i + NRX - 1) % NRX));
}

static int e_tx(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    uint64_t t0 = 0;
    while (txr[tx_i].cmd && !(txr[tx_i].status & 1)) {     /* still owned by the card */
        if (!t0) t0 = clock_ms();
        else if (clock_ms() - t0 > 20) return -ENOBUFS;
    }
    if (len > 2048) return -EMSGSIZE;
    memcpy(txbuf[tx_i], frame, (size_t)len);
    txr[tx_i].len = (uint16_t)len;
    txr[tx_i].status = 0;
    txr[tx_i].cmd = 0x0B;                                    /* EOP | IFCS | RS */
    __asm__ volatile ("" ::: "memory");
    tx_i = (tx_i + 1) % NTX;
    if (!is_82574) rx_tail();                                /* WAKING QEMU, above */
    wr(TDT, (uint32_t)tx_i);
    rx_run = 0;
    rx_tail();
    return 0;
}

static int e_rx_ready(struct netp_if *n) { (void)n; return mmio && (rxr[rx_i].status & 1); }

static int e_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    while (e_rx_ready(n)) {
        struct rxd *d = &rxr[rx_i];
        int len = d->len, ok = (d->status & 2) && !d->err && len <= cap && len >= 14;   /* EOP, no errors */
        if (ok) memcpy(buf, rxbuf[rx_i], (size_t)len);
        d->status = 0;
        rx_i = (rx_i + 1) % NRX;
        if (++rx_due >= RX_BATCH) rx_tail();                 /* hand the descriptors back */
        if (ok) return len;
        n->i.rx_dropped++;
    }
    if (rx_due) rx_tail();
    if (rx_run >= NRX / 2) { rx_run = 0; (void)rd(STATUS); }  /* gathered writes: a full ring must not wait for them */
    return 0;
}

static int e_link(struct netp_if *n)
{
    (void)n;
    uint32_t s = rd(STATUS);
    if (!(s & 2)) return 0;
    int sp = (s >> 6) & 3;
    return NETP_LINK_UP | (s & 1 ? NETP_LINK_FD : 0) | (sp == 0 ? 10 : sp == 1 ? 100 : 1000) << 8;
}

/* net_bridge.c looks this up by name and asks again twice a second: every frame, whoever it is for, or only ours */
int e1000_promisc(struct netp_if *n, int on)
{
    (void)n;
    if (!mmio) return -ENODEV;
    uint32_t all = 1u << 3 | 1u << 4, v = rd(RCTL), want = (v & ~all) | (on ? all : 0);      /* UPE | MPE */
    if (v != want) wr(RCTL, want);
    return 0;
}
MOD_EXPORT(e1000_promisc)

static const struct netp_drv drv = { "e1000", e_tx, e_rx, e_rx_ready, e_link, 0, 0 };

static int dma_get(void)
{
    if (!blk && !(blk = mod_dma_alloc(self_m, DMA_BYTES, 4096))) return -ENOMEM;
    rxr = (struct rxd *)(blk + RING_OFF_RX);
    txr = (struct txd *)(blk + RING_OFF_TX);
    rxbuf = (uint8_t (*)[2048])(blk + BUF_OFF_RX);
    txbuf = (uint8_t (*)[2048])(blk + BUF_OFF_TX);
    return 0;
}

static uint16_t eeprom(int a)
{
    wr(EERD, is_82574 ? (uint32_t)a << 2 | 1 : (uint32_t)a << 8 | 1);
    for (int t = 0; t < 10000; t++) {
        uint32_t v = rd(EERD);
        if (v & (is_82574 ? 2u : 0x10u)) return (uint16_t)(v >> 16);
        delay_us(1);
    }
    return 0;
}

/* a cold start: reset the card, the rings from scratch */
static int start_cold(const struct pci_dev *d)
{
    if (dma_get()) return -ENOMEM;
    is_82574 = d->device == 0x10D3;
    pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);
    mmio = (volatile uint8_t *)pci_map_bar(d, 0);
    if (!mmio) return -ENODEV;
    wr(IMC, 0xFFFFFFFF);
    wr(CTRL, rd(CTRL) | (1u << 26));                         /* reset */
    delay_us(10000);
    for (int t = 0; t < 1000 && (rd(CTRL) & (1u << 26)); t++) delay_us(100);
    wr(IMC, 0xFFFFFFFF);
    wr(CTRL, (rd(CTRL) | 0x60) & ~(1u << 3 | 1u << 31 | 1u << 7));   /* SLU | ASDE; no LRST, PHY_RST, ILOS */
    uint32_t lo = rd(RAL0), hi = rd(RAH0);
    if (!(hi & 0x80000000u) || !(lo | (hi & 0xFFFF))) {     /* no valid receive address: the EEPROM */
        for (int i = 0; i < 3; i++) { uint16_t w = eeprom(i); mac[2 * i] = (uint8_t)w; mac[2 * i + 1] = (uint8_t)(w >> 8); }
        lo = get_le32(mac);
        hi = get_le16(mac + 4) | 0x80000000u;
        wr(RAL0, lo);
        wr(RAH0, hi);
    }
    put_le32(mac, lo);
    put_le16(mac + 4, (uint16_t)hi);
    for (int i = 0; i < 128; i++) wr(MTA + 4 * i, 0);
    memset(blk, 0, RING_BYTES);
    for (int i = 0; i < NRX; i++) { rxr[i].addr = (uint64_t)(uintptr_t)rxbuf[i]; rxr[i].status = 0; }
    for (int i = 0; i < NTX; i++) { txr[i].addr = (uint64_t)(uintptr_t)txbuf[i]; txr[i].cmd = 0; txr[i].status = 1; }
    wr(RDBAL, (uint32_t)(uintptr_t)rxr); wr(RDBAH, 0);
    wr(RDLEN, NRX * sizeof(struct rxd)); wr(RDH, 0); wr(RDT, NRX - 1);
    wr(TDBAL, (uint32_t)(uintptr_t)txr); wr(TDBAH, 0);
    wr(TDLEN, NTX * sizeof(struct txd)); wr(TDH, 0); wr(TDT, 0);
    rx_i = tx_i = rx_due = rx_run = 0;
    wr(RCTL, 1u << 1 | 1u << 15 | 1u << 26);                 /* EN | BAM | SECRC, 2 KiB buffers */
    wr(TIPG, 0x0060200A);
    wr(TCTL, 1u << 1 | 1u << 3 | 0x10u << 4 | 0x40u << 12);  /* EN | PSP | CT | COLD */
    return 0;
}

/* ------------------------------------------------------------- the state */
#define E_STATE_VERSION 2       /* 2: 512 receive descriptors (an older instance's block is smaller) */
#define E_STATE_MAGIC   0x53303031u     /* "100S" */
struct e_state {
    uint32_t magic, size;
    uint8_t  bus, dev, fn, pad;
    uint16_t vendor, device;
    uint64_t blk;
    int32_t  rx_i, tx_i, is_82574, pad2;
    uint8_t  mac[6], pad3[2];
};
static struct e_state adopt_buf;
static int adopt;

static long e_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct e_state *s = buf;
    if (!mmio || !pdev || cap < sizeof *s) return -1;
    rx_tail();
    memset(s, 0, sizeof *s);
    s->magic = E_STATE_MAGIC;
    s->size = sizeof *s;
    s->bus = pdev->bus; s->dev = pdev->dev; s->fn = pdev->fn;
    s->vendor = pdev->vendor; s->device = pdev->device;
    s->blk = (uintptr_t)blk;
    s->rx_i = rx_i; s->tx_i = tx_i; s->is_82574 = is_82574;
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

/* the previous instance's card, still running: carry on at its descriptors */
static int take_over(const struct pci_dev *d)
{
    const struct e_state *s = &adopt_buf;
    adopt = 0;
    if (s->bus != d->bus || s->dev != d->dev || s->fn != d->fn || s->device != d->device) return -ENODEV;
    if (dma_get()) return -ENOMEM;
    mmio = (volatile uint8_t *)pci_map_bar(d, 0);
    if (!mmio) return -ENODEV;
    if (!(rd(RCTL) & 2) || rd(RDBAL) != (uint32_t)(uintptr_t)rxr) {
        mmio = 0;
        return -EIO;
    }
    rx_i = s->rx_i; tx_i = s->tx_i; is_82574 = s->is_82574;
    rx_due = rx_run = 0;
    memcpy(mac, s->mac, 6);
    return 0;
}

/* ----------------------------------------------------- interrupts (irq.h) */
static int e_ack(void *arg)
{
    (void)arg;
    if (!mmio) return 0;
    uint32_t icr = rd(ICR);                                  /* reading clears it */
    return icr != 0 && icr != 0xFFFFFFFFu;
}

/* looked up, not linked: this module still loads (polling) in a core without irq.c */
static void irq_on(const struct pci_dev *d)
{
    typedef int (*req_fn)(const struct pci_dev *, irq_ack_fn, void *, const char *, struct module *, unsigned);
    req_fn req = (req_fn)mod_symbol("irq_request");
    if (!req || kcmdline_has("e1000.noirq")) {
        klog(KLOG_INFO, "e1000: no device interrupts (%s): polling", req ? "e1000.noirq" : "this core has no irq_request");
        return;
    }
    wr(IMC, 0xFFFFFFFF);
    rd(ICR);
    irq_h = req(d, e_ack, 0, "e1000", self_m, 0);
    if (irq_h < 0) return;
    wr(ITR, ITR_VAL);
    wr(IMS, IMS_BITS);
}

static void irq_off(void)
{
    if (irq_h < 0) return;
    if (mmio) wr(IMC, 0xFFFFFFFF);
    void (*fr)(int) = (void (*)(int))mod_symbol("irq_free");
    if (fr) fr(irq_h);
    irq_h = -1;
}

/* ------------------------------------------------------- entry points */
static int e_init(struct module *self)
{
    self_m = self;
    return 0;
}

static int e_probe(struct module *self, const struct pci_dev *d)
{
    if (mmio) return -EBUSY;                                 /* one card */
    int warm = adopt && take_over(d) == 0;
    if (!warm && start_cold(d)) {
        mmio = 0;
        return -ENODEV;
    }
    pdev = d;
    nif = netp_attach(&drv, d, mac, self);
    if (!nif) {
        wr(RCTL, 0);
        wr(TCTL, 0);
        mmio = 0;
        pdev = 0;
        return -ENOSPC;
    }
    if (warm) klog(KLOG_INFO, "e1000: took over the running card (rx %d, tx %d)", rx_i, tx_i);
    irq_on(d);
    return 0;
}

static void e_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self;
    if (d != pdev) return;
    irq_off();
    netp_detach(nif);
    nif = 0;
    if (!handover && mmio) {                                 /* stop receiving and sending */
        wr(IMC, 0xFFFFFFFF);
        wr(RCTL, 0);
        wr(TCTL, 0);
        delay_us(1000);
    }
    mmio = 0;
    pdev = 0;
}

MOD_INFO_BEGIN("e1000", "1.0", "Intel 8254x/82574 gigabit Ethernet (QEMU's NIC)")
    .state_version = E_STATE_VERSION,
    .npci = 3,
    .pci = { { 0x8086, 0x100E, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 }, { 0x8086, 0x100F, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { 0x8086, 0x10D3, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
    .init = e_init,
    .probe = e_probe,
    .remove = e_remove,
    .save_state = e_save,
    .load_state = e_load,
MOD_INFO_END
