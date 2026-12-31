/* cdc_ncm.c -- the module cdc-ncm: USB network adapters that speak the USB standard's own network protocols, CDC-NCM
 * (frames packed many to a transfer) and CDC-ECM (one frame a transfer).
 * Like its 2.5G and 1G siblings (RTL8156 0bda:8156,
 * RTL8153 0bda:8153) it comes up in Realtek's own protocol: configuration 1, one interface of class ff, which Linux
 * drives with r8152 and its register tables, PHY set-up and firmware.  Its other configurations speak NCM and/or ECM:
 * there the adapter's own firmware runs the PHY and the link, so the driver needs none of Realtek's registers.  So
 * this driver reads every configuration, takes NCM (else ECM) and switches the adapter over (SET_CONFIGURATION), as
 * Linux does when r8152 is not there.  Any other adapter that already shows an NCM or ECM interface (class 02,
 * subclass 0d or 06) works the same.  Docs: docs/usb-net.md.
 *
 * The parts:
 *  - cn_switch: the configurations, the switch, d->config and d->intf as usb.c would have made them;
 *  - cn_start: the descriptors (cdc_ncm_fmt.c), the NTB sizes (GET_NTB_PARAMETERS, SET_NTB_INPUT_SIZE), the data
 *    interface's setting, the packet filter, the MAC (iMACAddress), then net_if.c's interface (netp_attach);
 *  - receiving: CN_NRXB buffers in a ring, CN_NRX of them on the endpoint at once (usbcore takes USB_EP_MAXPEND an
 *    endpoint, 4 before usbdeep: past that it says -EBUSY and the buffer waits), the others full and waiting for net.ko,
 *    so the endpoint never runs dry while net.ko reads; a block that comes in puts the next free buffer on at once.
 *    rx() hands net.ko one frame at a time out of the block that came first;
 *  - sending: frames go into a block (NTB16, up to the adapter's dwNtbOutMaxSize) that goes out as soon as the endpoint
 *    has room; while CN_TXFLY blocks are in flight the next ones fill on (CN_NTXB in all), so a burst travels many frames
 *    to a transfer (cdc_ncm_more: net.ko says when a burst starts and ends).  Frames of the main loop's pass collect in
 *    one block that the add-on's poller sends at the end of the pass.  When every block is taken a frame WAITS for the
 *    adapter (the main loop polls usbcore, at most CN_TXWAIT ms, CN_WAITMAX in any CN_WAITWIN: "stalled"); only then is
 *    it dropped ("no room");
 *  - the poller (cn_poll): while blocks wait or travel, and for CN_RXTAIL ms after a block came in, it keeps the main
 *    loop going round, so that usbcore's poller takes the adapter's answers at once instead of at the next tick;
 *  - the link: the adapter's notifications on the interrupt endpoint (NETWORK_CONNECTION, CONNECTION_SPEED_CHANGE);
 *  - errors: a halted endpoint is reset in the usb task (cn_service), never in a transfer's callback;
 *  - unplugged: the interface (ethN, its address and routes) stays with its link down; the same adapter plugged in
 *    again comes back to it and DHCP checks the lease (net_if.c's link_back).
 * Log lines start "cdc-ncm:"; cat /proc/cdc-ncm shows each adapter and its counters. */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "net_priv.h"
#include "module.h"
#include "usb.h"
#include "drvmod.h"             /* usb_add_driver_mod, usb_del_driver */
#include "ptext.h"
#include "task.h"               /* task_in_main */

#include "cdc_ncm_fmt.c"

#define CN_MAXDEV  2            /* adapters at once */
/* usbcore takes USB_EP_MAXPEND (16) transfers an endpoint since usbdeep, 4 before it.  An older usbcore says -EBUSY
 * past its 4: the block or buffer then waits for the next completion, so this add-on runs on either.  Each transfer
 * takes 1 or 2 of the ring's TRBs (a buffer of at most 64 KiB, 4 KiB aligned), well within its room */
#define CN_NRX     8            /* bulk IN transfers on the endpoint at once */
#define CN_NRXB    16           /* receive buffers (a power of 2): CN_NRX on the endpoint, the rest full and waiting */
#define CN_RXBUF   65536        /* one block (we ask for no more), or one ECM frame */
#define CN_NTXB    32           /* blocks to send (a power of 2): in flight, closed and waiting, the one being filled */
#define CN_TXBUF   32768        /* a block's buffer; the adapter's dwNtbOutMaxSize is the limit (the RTL8157's: 17404) */
#define CN_TXFLY   16           /* bulk OUT transfers in flight */
#define CN_TXWAIT  4            /* ms a frame may wait for a free block (the main loop only) before it is dropped */
#define CN_WAITWIN 20           /* and in any CN_WAITWIN ms the main loop waits CN_WAITMAX at most (it holds the kernel's */
#define CN_WAITMAX 8            /*   lock meanwhile); past that a frame is refused at once, TCP sends it next round */
#define CN_TXIDLE  20           /* ms the poller keeps the main loop going for blocks the adapter does not take */
#define CN_RXTAIL  2            /* ms the poller keeps the main loop going after a block came in */
#define CN_INTBUF  1024         /* one notification packet (an interrupt endpoint's packet is 1024 bytes at most) */
#define CN_FRAME   1518         /* the largest frame we send (1514, or 1518 with a VLAN tag) */

#if CN_NRX > USB_EP_MAXPEND || CN_TXFLY > USB_EP_MAXPEND || CN_NRX >= CN_NRXB || CN_TXFLY >= CN_NTXB
#error "cdc-ncm: more transfers an endpoint than usbcore takes, or no buffer left to wait or fill"
#endif

#define CN_FILTER  0x0E         /* directed, broadcast (DHCP, ARP), all multicast (IPv6, mDNS) */

enum { B_IDLE, B_BUSY, B_FULL, B_READY, B_DONE };

struct cn_dev;
struct cn_buf {
    struct usb_xfer x;
    uint8_t *b;                 /* DMA */
    uint32_t len;
    uint8_t st;                 /* B_* */
    struct cn_dev *c;
};

struct cn_dev {
    struct usb_dev *d;          /* the adapter; 0 while it is unplugged (its interface waits with its link down) */
    struct netp_if *nif;
    struct pci_dev key;         /* net_if.c knows an interface by its device: this one stands for the adapter */
    const struct pci_dev *keyp; /* the one its interface was made with (key, or an instance before this one's) */
    struct cn_desc ds;
    uint8_t mac[6];
    uint16_t vid, pid;
    struct usb_ep *ep_in, *ep_out, *ep_int;
    uint32_t dcis;              /* their xHCI contexts (bit n = DCI n) */
    struct cn_txp txp;
    uint32_t rx_size;
    int stopping, fix, more;
    uint64_t fix_ms;
    /* the link, from the notifications */
    int link, notes, assumed;
    uint32_t mbps, down_raw, up_raw;
    uint64_t t_start;
    /* receiving: [r_next, r_sub) went on the endpoint in this order (full, or still there: r_fly of them), the rest idle */
    struct cn_buf rx[CN_NRXB];
    uint32_t r_next, r_sub;     /* the buffer whose data comes next; the next to go on the endpoint */
    int r_fly, r_most;          /* r_most: the most on the endpoint at once (/proc/cdc-ncm) */
    struct cn_rx it;            /* the block being handed out */
    int it_on;
    /* sending: [t_done, t_sub) in flight, [t_sub, t_fill) closed and waiting, t_fill filling while fill_on */
    struct cn_buf tx[CN_NTXB];
    uint32_t t_done, t_sub, t_fill;
    int t_most;                 /* the most in flight at once */
    struct cn_tx tb;
    int fill_on;
    uint16_t seq;
    int nowait;                 /* a wait for room ran out: none until the adapter takes a block again */
    uint32_t waited;            /* ms waited for room since wait_win */
    uint64_t wait_win;
    uint64_t t_prog, rx_last;   /* when a block last went in or out, when one last came in (cn_poll) */
    /* notifications */
    struct usb_xfer ix;
    uint8_t *ib;
    int i_busy;
    /* counters (/proc/cdc-ncm) */
    uint64_t rx_blocks, rx_frames, rx_bytes, rx_bad, rx_skip, rx_big, rx_err;
    uint64_t tx_blocks, tx_frames, tx_bytes, tx_full, tx_err, halts, plugs;
    uint64_t stalled;           /* times a frame found every block taken and waited for the adapter */
    /* the log (rtl8157: loud, for logs read blind): firsts, the first errors, a summary at 10 s, 30 s, 60 s, then 5 minutes */
    int said_rx, said_tx, said_err, said_note, said_odd, said_stall, stat_n;
    uint64_t t_stat;
};
static struct cn_dev cn[CN_MAXDEV];
static struct module *cn_self;
static int cn_polling;          /* cn_poll is registered: a block of the main loop's frames may wait for the end of its pass */
static uint64_t cn_poll_ms;     /* when cn_poll last ran */

static const char *cn_kind_name(int k) { return k == CN_NCM ? "NCM" : k == CN_ECM ? "ECM" : "none"; }
static const char *cn_name(const struct cn_dev *c) { return c->nif ? c->nif->i.name : c->d ? c->d->name : "?"; }

static struct cn_dev *cn_by_dev(const struct usb_dev *d)
{
    for (int i = 0; i < CN_MAXDEV; i++) if (cn[i].d == d) return &cn[i];
    return 0;
}
static struct cn_dev *cn_attaching;    /* inside netp_attach: its first link() comes before it returns the interface */
static struct cn_dev *cn_by_if(const struct netp_if *n)
{
    for (int i = 0; i < CN_MAXDEV; i++) if (cn[i].nif == n) return &cn[i];
    if (cn_attaching) { cn_attaching->nif = (struct netp_if *)n; return cn_attaching; }
    return 0;
}
static int cn_live(const struct cn_dev *c) { return c->d && !c->d->gone && !c->stopping; }

/* Realtek's adapters that start in their own protocol and have NCM/ECM configurations besides */
static int cn_realtek(uint16_t vid, uint16_t pid)
{
    return vid == 0x0BDA && (pid == 0x8157 || pid == 0x8156 || pid == 0x8153);
}

/* ------------------------------------------------------------------ errors: the usb task */
static void cn_want_fix(struct cn_dev *c)
{
    c->fix = 1;
    if (!c->d) return;
    for (int i = 0; i < c->d->nintf; i++)
        if (c->d->intf[i].num == c->ds.ctrl_if) c->d->intf[i].want_service = 1;
    usb_service_kick();
}
static void cn_xfer_err(struct cn_dev *c, int st)
{
    if (st == -ENODEV || st == -ECANCELED || !cn_live(c)) return;
    cn_want_fix(c);
}

/* ------------------------------------------------------------------ receiving */
static void cn_rx_fill(struct cn_dev *c);
static void cn_tx_pump(struct cn_dev *c, int close);
static void rx_cb(struct usb_xfer *x)
{
    struct cn_buf *b = x->ctx;
    struct cn_dev *c = b->c;
    if (c->r_fly > 0) c->r_fly--;
    b->st = B_FULL;                                          /* in its place: the blocks after it still come in order */
    if (!x->status) {
        b->len = x->actual;
        c->rx_last = clock_ms();
        if (!c->said_rx++)
            klog(KLOG_INFO, "cdc-ncm: %s: the first transfer from the adapter came: %u bytes, %u s after the start", cn_name(c),
                 (unsigned)x->actual, (unsigned)((clock_ms() - c->t_start) / 1000));
        cn_rx_fill(c);                                       /* a free buffer onto the endpoint at once */
        return;
    }
    b->len = 0;                                              /* failed: an empty block, passed over */
    if (x->status != -ENODEV && x->status != -ECANCELED) {
        c->rx_err++;
        if (c->said_err++ < 6)
            klog(KLOG_WARN, "cdc-ncm: %s: a transfer from the adapter failed: %s (xHCI code %u)", cn_name(c),
                 kstrerror(x->status), (unsigned)x->cc);
    }
    cn_xfer_err(c, x->status);
}
static int cn_rx_submit(struct cn_dev *c, struct cn_buf *b)
{
    if (!cn_live(c)) return -ENODEV;
    b->x.cb = rx_cb;
    b->x.ctx = b;
    b->st = B_BUSY;
    int r = usb_submit(&b->x, c->ep_in, 0, 0, b->b, c->rx_size);
    if (r) {
        b->st = B_IDLE;
        if (r == -EPIPE) cn_want_fix(c);
    }
    return r;
}
/* free buffers onto the endpoint in ring order from r_sub (so the data comes in that order), CN_NRX there at most */
static void cn_rx_fill(struct cn_dev *c)
{
    while (c->r_fly < CN_NRX && c->r_sub - c->r_next < CN_NRXB) {
        struct cn_buf *b = &c->rx[c->r_sub % CN_NRXB];
        if (b->st != B_IDLE || cn_rx_submit(c, b)) break;
        c->r_sub++;
        if (++c->r_fly > c->r_most) c->r_most = c->r_fly;
    }
}
static void cn_rx_done(struct cn_dev *c, struct cn_buf *b)
{
    b->st = B_IDLE;
    c->it_on = 0;
    c->r_next++;
    cn_rx_fill(c);
}

static int cn_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    struct cn_dev *c = cn_by_if(n);
    if (!c || !cn_live(c)) return 0;
    for (int guard = 0; guard <= CN_NRXB; guard++) {
        struct cn_buf *b = &c->rx[c->r_next % CN_NRXB];
        if (c->r_next == c->r_sub || b->st != B_FULL) {
            cn_rx_fill(c);                                   /* (after a submit that failed) */
            if (c->fill_on) cn_tx_pump(c, 1);                /* all read: the answers to it go now */
            return 0;
        }
        if (c->ds.kind == CN_ECM) {                          /* one frame a transfer */
            int len = (int)b->len, ok = len >= CN_ETH_MIN && len <= cap;
            if (ok) { memcpy(buf, b->b, (size_t)len); c->rx_frames++; c->rx_bytes += (uint64_t)len; }
            else if (len) c->rx_big++;
            cn_rx_done(c, b);
            if (ok) return len;
            continue;
        }
        if (!c->it_on) {
            if (!b->len) { cn_rx_done(c, b); continue; }    /* a zero-length packet alone */
            c->rx_blocks++;
            if (cn_rx_begin(&c->it, b->b, b->len)) { c->rx_bad++; cn_rx_done(c, b); continue; }
            c->it_on = 1;
        }
        uint32_t off, fl;
        int r;
        while ((r = cn_rx_next(&c->it, &off, &fl)) == 1) {
            if ((int)fl > cap) { c->rx_big++; continue; }
            memcpy(buf, b->b + off, fl);
            c->rx_frames++;
            c->rx_bytes += fl;
            return (int)fl;
        }
        if (r < 0) c->rx_bad++;
        c->rx_skip += c->it.bad;
        cn_rx_done(c, b);
    }
    return 0;
}

static int cn_rx_ready(struct netp_if *n)
{
    struct cn_dev *c = cn_by_if(n);
    if (!c || !cn_live(c)) return 0;
    return c->it_on || (c->r_next != c->r_sub && c->rx[c->r_next % CN_NRXB].st == B_FULL);
}

/* ------------------------------------------------------------------ sending */
/* may the block being filled go now?  In the main loop (net.ko's pass) it waits for cn_poll at the end of the pass, so
 * that the pass's frames (a burst's tail, the answers to what came in) travel together; anywhere else it goes now, and
 * so it does when the pollers do not run (net_flush at a shutdown, the panic's flush) */
static int cn_close_now(void) { return !cn_polling || !task_in_main() || clock_ms() - cn_poll_ms > 2; }
static void tx_cb(struct usb_xfer *x)
{
    struct cn_buf *b = x->ctx;
    struct cn_dev *c = b->c;
    if (x->status) {
        if (x->status != -ENODEV && x->status != -ECANCELED) {
            c->tx_err++;
            if (c->said_err++ < 6)
                klog(KLOG_WARN, "cdc-ncm: %s: a transfer to the adapter failed: %s (xHCI code %u)", cn_name(c),
                     kstrerror(x->status), (unsigned)x->cc);
        }
        cn_xfer_err(c, x->status);
    } else {
        c->t_prog = clock_ms();
        c->nowait = 0;                                       /* it takes blocks: a full queue may wait for it again */
    }
    if (!x->status && !c->said_tx++) {
        uint32_t off = 0, fl = 0;
        struct cn_rx it;
        if (c->ds.kind == CN_NCM && !cn_rx_begin(&it, b->b, b->len)) cn_rx_next(&it, &off, &fl);
        const uint8_t *h = b->b;
        klog(KLOG_INFO, "cdc-ncm: %s: the first transfer to the adapter went: %u bytes; NTH %02x%02x%02x%02x len %u seq %u "
             "block %u table at %u; first frame at %u (%u bytes, payload at %u mod %u), from %02x:%02x:%02x:%02x:%02x:%02x",
             cn_name(c), (unsigned)x->actual, h[0], h[1], h[2], h[3], (unsigned)get_le16(h + 4), (unsigned)get_le16(h + 6),
             (unsigned)get_le16(h + 8), (unsigned)get_le16(h + 10), (unsigned)off, (unsigned)fl,
             (unsigned)(c->txp.div ? (off + 14) % c->txp.div : 0), (unsigned)c->txp.div, off + 12 <= b->len ? h[off + 6] : 0,
             off + 12 <= b->len ? h[off + 7] : 0, off + 12 <= b->len ? h[off + 8] : 0, off + 12 <= b->len ? h[off + 9] : 0,
             off + 12 <= b->len ? h[off + 10] : 0, off + 12 <= b->len ? h[off + 11] : 0);
    }
    b->st = B_DONE;
    while (c->t_done != c->t_sub && c->tx[c->t_done % CN_NTXB].st == B_DONE) {
        c->tx[c->t_done % CN_NTXB].st = B_IDLE;
        c->t_done++;
    }
    if (!x->status) cn_tx_pump(c, 1);
}
static void cn_tx_close(struct cn_dev *c)
{
    struct cn_buf *b = &c->tx[c->t_fill % CN_NTXB];
    b->len = cn_tx_end(&c->tb, c->seq++, c->ep_out->mps);
    b->st = B_READY;
    c->t_fill++;
    c->fill_on = 0;
    c->tx_blocks++;
    c->t_prog = clock_ms();
}
/* closed blocks onto the endpoint while it has room; the block being filled goes too when nothing waits before it
 * (close: it may go now, cn_close_now) */
static void cn_tx_pump(struct cn_dev *c, int close)
{
    if (!cn_live(c)) return;
    if (close && c->fill_on && !c->more && c->t_sub == c->t_fill && c->t_sub - c->t_done < CN_TXFLY) cn_tx_close(c);
    while (c->t_sub != c->t_fill && c->t_sub - c->t_done < CN_TXFLY) {
        struct cn_buf *b = &c->tx[c->t_sub % CN_NTXB];
        b->x.cb = tx_cb;
        b->x.ctx = b;
        b->st = B_BUSY;
        int r = usb_submit(&b->x, c->ep_out, 0, 0, b->b, b->len);
        if (r) {
            b->st = B_READY;
            if (r == -EPIPE) cn_want_fix(c);
            break;
        }
        c->t_sub++;
        if ((int)(c->t_sub - c->t_done) > c->t_most) c->t_most = (int)(c->t_sub - c->t_done);
    }
}

static int cn_tx_room(const struct cn_dev *c) { return c->t_fill - c->t_done < CN_NTXB; }
/* Every block is taken: wait for the adapter instead of dropping the frame, as the other cards' drivers wait for their
 * ring.  Only on the main loop (net.ko's pass), which may poll usbcore (usb_sleep: its answers come in, each finished
 * block lets the next waiting one out), and at most CN_TXWAIT ms; a task's frame is not held (TCP sends it again from
 * net.ko's next round).  1: there is room now. */
static int cn_tx_wait(struct cn_dev *c)
{
    if (c->nowait || !task_in_main()) return 0;
    uint64_t t0 = clock_ms();
    if (t0 - c->wait_win >= CN_WAITWIN) { c->wait_win = t0; c->waited = 0; }
    if (c->waited >= CN_WAITMAX) return 0;
    c->stalled++;
    if (!c->said_stall++)
        klog(KLOG_INFO, "cdc-ncm: %s: all %d send blocks taken: frames wait for the adapter (up to %d ms) instead of being "
             "dropped", cn_name(c), CN_NTXB, CN_TXWAIT);
    while (!cn_tx_room(c) && cn_live(c) && clock_ms() - t0 < CN_TXWAIT) usb_sleep(1);
    c->waited += (uint32_t)(clock_ms() - t0);
    if (!cn_live(c)) return 0;
    if (cn_tx_room(c)) return 1;
    c->nowait = 1;                                           /* it took nothing: no more waits until it takes a block */
    return 0;
}

static int cn_tx(struct netp_if *n, const void *frame, int len)
{
    struct cn_dev *c = cn_by_if(n);
    if (!c || !cn_live(c)) return -ENETDOWN;
    if (len < CN_ETH_MIN || len > CN_FRAME) return -EINVAL;
    if (c->ds.kind == CN_ECM) {
        if (!cn_tx_room(c) && !cn_tx_wait(c)) {
            if (!cn_live(c)) return -ENETDOWN;
            c->tx_full++;
            return -ENOBUFS;
        }
        struct cn_buf *b = &c->tx[c->t_fill % CN_NTXB];
        memcpy(b->b, frame, (size_t)len);
        b->len = (uint32_t)len;
        if (c->ep_out->mps && b->len % c->ep_out->mps == 0) b->b[b->len++] = 0;   /* a short packet ends it */
        b->st = B_READY;
        c->t_fill++;
        c->tx_blocks++;
    } else {
        if (c->fill_on && cn_tx_add(&c->tb, frame, (uint32_t)len)) {
            cn_tx_close(c);                                  /* full: it goes as soon as the endpoint has room */
            cn_tx_pump(c, 0);
        }
        if (!c->fill_on) {
            if (!cn_tx_room(c) && !cn_tx_wait(c)) {
                if (!cn_live(c)) return -ENETDOWN;
                c->tx_full++;
                return -ENOBUFS;
            }
            cn_tx_begin(&c->tb, c->tx[c->t_fill % CN_NTXB].b, &c->txp);
            c->fill_on = 1;
            if (cn_tx_add(&c->tb, frame, (uint32_t)len)) { c->fill_on = 0; return -EINVAL; }
        }
    }
    c->tx_frames++;
    c->tx_bytes += (uint64_t)len;
    cn_tx_pump(c, cn_close_now());                           /* the block being filled waits while net.ko says more come */
    return 0;
}

/* net.ko (net_big.c) on a link of 2500 Mb/s or more: 1 before a burst of frames, 0 after it */
int cdc_ncm_more(struct netp_if *n, int on)
{
    struct cn_dev *c = cn_by_if(n);
    if (!c) return 0;
    c->more = on;
    if (!on) cn_tx_pump(c, cn_close_now());
    return 0;
}
MOD_EXPORT(cdc_ncm_more)

/* ------------------------------------------------------------------ the link */
static void int_cb(struct usb_xfer *x);
static void cn_int_arm(struct cn_dev *c)
{
    if (!c->ep_int || c->i_busy || !cn_live(c)) return;
    uint32_t n = c->ep_int->mps;
    if (!n || n > CN_INTBUF) n = CN_INTBUF;
    c->ix.cb = int_cb;
    c->ix.ctx = c;
    c->i_busy = 1;
    int r = usb_submit(&c->ix, c->ep_int, 0, 0, c->ib, n);
    if (r) {
        c->i_busy = 0;
        if (r == -EPIPE) cn_want_fix(c);
    }
}
static void cn_notice(struct cn_dev *c, const uint8_t *b, uint32_t len)
{
    struct cn_note n;
    int k = cn_parse_note(b, len, &n);
    if (!c->said_note++)
        klog(KLOG_INFO, "cdc-ncm: %s: the first notification: %u bytes, %02x %02x %02x %02x %02x %02x %02x %02x", cn_name(c),
             (unsigned)len, len > 0 ? b[0] : 0, len > 1 ? b[1] : 0, len > 2 ? b[2] : 0, len > 3 ? b[3] : 0,
             len > 4 ? b[4] : 0, len > 5 ? b[5] : 0, len > 6 ? b[6] : 0, len > 7 ? b[7] : 0);
    if (k != 1) {
        if (c->said_odd++ < 4)
            klog(KLOG_INFO, "cdc-ncm: %s: a notification not used: %u bytes, kind %02x", cn_name(c), (unsigned)len,
                 len > 1 ? b[1] : 0);
        return;
    }
    c->notes++;
    if (n.code == 0x00) {
        if (n.up != c->link)
            klog(KLOG_INFO, "cdc-ncm: %s: the adapter says its link is %s", cn_name(c), n.up ? "up" : "down");
        c->link = n.up;
        c->assumed = 0;
        return;
    }
    uint32_t m = cn_mbps(n.down_bps);
    if (n.down_bps != c->down_raw || n.up_bps != c->up_raw)
        klog(KLOG_INFO, "cdc-ncm: %s: link speed %u Mb/s (the adapter says %u bit/s down, %u up)", cn_name(c),
             (unsigned)m, (unsigned)n.down_bps, (unsigned)n.up_bps);
    c->down_raw = n.down_bps;
    c->up_raw = n.up_bps;
    c->mbps = m;
}
static void int_cb(struct usb_xfer *x)
{
    struct cn_dev *c = x->ctx;
    c->i_busy = 0;
    if (x->status) { cn_xfer_err(c, x->status); return; }
    cn_notice(c, c->ib, x->actual);
    cn_int_arm(c);
}

/* Stop an endpoint of the adapter's: one of this add-on's transfers on it is aborted, which stops the endpoint and
 * cancels the rest (usbcore's own list of them is its business: past its first 4 they are not in struct usb_ep) */
static void cn_abort_ep(struct cn_dev *c, struct usb_ep *ep)
{
    if (!ep) return;
    for (int i = 0; i < CN_NRXB + CN_NTXB; i++) {
        struct cn_buf *b = i < CN_NRXB ? &c->rx[i] : &c->tx[i - CN_NRXB];
        if (b->st == B_BUSY && b->x.ep == ep && !b->x.done) { xhci_abort_xfer(&b->x); return; }
    }
    if (c->i_busy && c->ix.ep == ep && !c->ix.done) xhci_abort_xfer(&c->ix);
}
static void cn_summary(struct cn_dev *c)
{
    klog(KLOG_INFO, "cdc-ncm: %s after %u s: link %s %u Mb/s (notifications %d), in %llu transfers %llu blocks %llu frames, "
         "out %llu blocks %llu frames, errors in %llu out %llu, damaged %llu, no room %llu, stalled %llu, resets %llu; waiting "
         "in %d/out %d/notify %d, queued out %u%s%s", cn_name(c), (unsigned)((clock_ms() - c->t_start) / 1000),
         c->link ? "up" : "down", (unsigned)c->mbps, c->notes, (unsigned long long)c->said_rx, (unsigned long long)c->rx_blocks,
         (unsigned long long)c->rx_frames, (unsigned long long)c->tx_blocks, (unsigned long long)c->tx_frames,
         (unsigned long long)c->rx_err, (unsigned long long)c->tx_err, (unsigned long long)c->rx_bad,
         (unsigned long long)c->tx_full, (unsigned long long)c->stalled, (unsigned long long)c->halts, c->r_fly,
         (int)(c->t_sub - c->t_done), c->i_busy, (unsigned)(c->t_fill - c->t_done),
         c->ep_in && c->ep_in->halted ? ", in HALTED" : "", c->ep_out && c->ep_out->halted ? ", out HALTED" : "");
}

static int cn_link(struct netp_if *n)
{
    struct cn_dev *c = cn_by_if(n);
    if (!c || !cn_live(c)) return 0;                        /* unplugged: down */
    if (clock_ms() >= c->t_stat) {
        static const uint32_t at_s[] = { 10, 30, 60 };
        cn_summary(c);
        c->t_stat = c->t_start + 1000ull * (c->stat_n < 3 ? at_s[c->stat_n] : 60 + 300ull * (uint64_t)(c->stat_n - 2));
        c->stat_n++;
    }
    if (c->more) { c->more = 0; cn_tx_pump(c, 1); }         /* net.ko ended in the middle of a burst */
    if (!c->link && !c->notes && !c->assumed && clock_ms() - c->t_start > 5000) {
        c->assumed = 1;
        c->link = 1;
        klog(KLOG_INFO, "cdc-ncm: %s: no word from the adapter about its link in 5 s: taken as up", n->i.name);
    }
    if (!c->link) return NETP_LINK_LATER;                   /* first_attach does not wait for it */
    /* busy when half the send blocks are taken: net.ko's bulk senders (the remote viewer's screen, the log) hold back and
     * leave the rest to the connections */
    return NETP_LINK_UP | NETP_LINK_FD | (int)(c->mbps << 8) | (c->t_fill - c->t_done >= CN_NTXB / 2 ? NETP_LINK_BUSY : 0);
}

static const struct netp_drv cn_drv_ncm = {
    .name = "cdc_ncm", .tx = cn_tx, .rx = cn_rx, .rx_ready = cn_rx_ready, .link = cn_link,
};
static const struct netp_drv cn_drv_ecm = {
    .name = "cdc_ecm", .tx = cn_tx, .rx = cn_rx, .rx_ready = cn_rx_ready, .link = cn_link,
};

/* ------------------------------------------------------------------ the configuration */
#include "cdc_switch.c"

/* ------------------------------------------------------------------ starting */
static int cn_read_mac(struct usb_dev *d, int idx, uint8_t mac[6])
{
    uint8_t l[4], s[64];
    uint16_t lang = 0x0409;
    if (usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_STRING << 8, 0, l, 4, 1000) >= 4) lang = get_le16(l + 2);
    int r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DT_STRING << 8 | idx), lang, s, sizeof s, 1000);
    return r > 0 && !cn_mac_from_string(s, (uint32_t)r, mac) ? 0 : -EIO;
}

/* An interface that lost its driver (this module was reloaded, or restarted after a crash) and has this MAC: the key it
 * was made with, so that netp_attach gives it back with its name, address and lease.  net.ko's table is looked up by
 * name, not linked: this module must not hold net.ko (its updates replace it while drivers stay). */
static const struct pci_dev *cn_old_key(const uint8_t mac[6])
{
    const struct netp_if *ifs = (const struct netp_if *)mod_symbol("netp_ifs");
    if (!ifs) return 0;
    for (int i = 0; i < NET_IF_MAX; i++)
        if (!ifs[i].drv && ifs[i].pdev && !memcmp(ifs[i].i.mac, mac, 6)) return ifs[i].pdev;
    return 0;
}

/* the slot for an adapter: its own if it was here before, else an empty one, else one whose adapter is unplugged */
static struct cn_dev *cn_slot(const uint8_t mac[6])
{
    for (int i = 0; i < CN_MAXDEV; i++) if (!cn[i].d && cn[i].nif && !memcmp(cn[i].mac, mac, 6)) return &cn[i];
    for (int i = 0; i < CN_MAXDEV; i++) if (!cn[i].d && !cn[i].nif) return &cn[i];
    for (int i = 0; i < CN_MAXDEV; i++) if (!cn[i].d) return &cn[i];
    return 0;
}

static void cn_free_bufs(struct cn_dev *c)
{
    for (int i = 0; i < CN_NRXB; i++) { if (c->rx[i].b) mod_dma_free(cn_self, c->rx[i].b); c->rx[i].b = 0; }
    for (int i = 0; i < CN_NTXB; i++) { if (c->tx[i].b) mod_dma_free(cn_self, c->tx[i].b); c->tx[i].b = 0; }
    if (c->ib) mod_dma_free(cn_self, c->ib);
    c->ib = 0;
}
static int cn_bufs(struct cn_dev *c)
{
    if (c->ib) return 0;
    int ok = 1;
    for (int i = 0; i < CN_NRXB; i++) { c->rx[i].c = c; if (!(c->rx[i].b = mod_dma_alloc(cn_self, CN_RXBUF, 4096))) ok = 0; }
    for (int i = 0; i < CN_NTXB; i++) { c->tx[i].c = c; if (!(c->tx[i].b = mod_dma_alloc(cn_self, CN_TXBUF, 4096))) ok = 0; }
    if (!(c->ib = mod_dma_alloc(cn_self, CN_INTBUF, 64))) ok = 0;
    if (!ok) { cn_free_bufs(c); return -ENOMEM; }
    return 0;
}

static void cn_reset(struct cn_dev *c)
{
    for (int i = 0; i < CN_NRXB; i++) c->rx[i].st = B_IDLE;
    for (int i = 0; i < CN_NTXB; i++) c->tx[i].st = B_IDLE;
    c->r_next = c->r_sub = c->t_done = c->t_sub = c->t_fill = 0;
    c->it_on = c->fill_on = c->i_busy = c->more = c->fix = c->r_fly = c->nowait = 0;
}

/* NCM's sizes: GET_NTB_PARAMETERS, no CRC, 16-bit blocks, the largest block it may send us */
static int cn_ncm_setup(struct cn_dev *c, struct usb_dev *d)
{
    uint8_t b[28];
    struct cn_ntb p;
    uint16_t ci = c->ds.ctrl_if;
    int r = usb_control(d, 0xA1, CN_GET_NTB_PARAMETERS, 0, ci, b, sizeof b, 1000);
    if (r < 28 || cn_parse_ntb(b, (uint32_t)r, &p)) {
        klog(KLOG_WARN, "cdc-ncm: %s: GET_NTB_PARAMETERS: %s", d->name, r < 0 ? kstrerror(r) : "not an answer");
        return -EIO;
    }
    if (c->ds.ncm_caps & 0x10) usb_control(d, 0x21, CN_SET_CRC_MODE, 0, ci, 0, 0, 1000);
    if (p.formats & 2) usb_control(d, 0x21, CN_SET_NTB_FORMAT, 0, ci, 0, 0, 1000);
    uint32_t in = p.in_max;
    if (in > CN_RXBUF || in < 2048) {
        uint8_t s[8];
        in = in < 2048 ? 2048 : CN_RXBUF;
        put_le32(s, in);
        put_le32(s + 4, 0);
        r = usb_control(d, 0x21, CN_SET_NTB_INPUT_SIZE, 0, ci, s, (c->ds.ncm_caps & 0x20) ? 8 : 4, 1000);
        if (r < 0) {
            klog(KLOG_WARN, "cdc-ncm: %s: the adapter sends blocks of %u bytes and keeps to it (SET_NTB_INPUT_SIZE %u: %s)",
                 d->name, (unsigned)p.in_max, (unsigned)in, kstrerror(r));
            if (p.in_max > CN_RXBUF) return -EIO;
            in = p.in_max;
        }
    }
    c->rx_size = in;
    /* the largest datagram (Linux's cdc_ncm_set_dgram_size): the Ethernet descriptor's wMaxSegmentSize, told to an
     * adapter that can be told (capability bit 3) and holds another value */
    uint16_t want = c->ds.max_seg >= 1514 && c->ds.max_seg <= 8192 ? c->ds.max_seg : 1514, had = 0;
    const char *dg = "not asked";
    if (c->ds.ncm_caps & 0x08) {
        uint8_t v[2];
        r = usb_control(d, 0xA1, CN_GET_MAX_DATAGRAM, 0, ci, v, 2, 1000);
        if (r == 2) {
            had = get_le16(v);
            dg = "already so";
            if (had != want) {
                put_le16(v, want);
                r = usb_control(d, 0x21, CN_SET_MAX_DATAGRAM, 0, ci, v, 2, 1000);
                dg = r < 0 ? "SET_MAX_DATAGRAM_SIZE refused" : "set";
            }
        } else {
            dg = "GET_MAX_DATAGRAM_SIZE refused";
        }
    }
    cn_tx_params(&p, CN_TXBUF, &c->txp);
    klog(KLOG_INFO, "cdc-ncm: %s: NCM %x.%02x, blocks in %u bytes (the adapter's largest %u), out %u (%u), "
         "%u frames a block, payloads at %u mod %u so frames at %u, tables at %u, capabilities %02x, largest datagram %u "
         "(it had %u: %s)", d->name, (unsigned)(c->ds.ncm_version >> 8),
         (unsigned)(c->ds.ncm_version & 0xFF), (unsigned)in, (unsigned)p.in_max, (unsigned)c->txp.cap,
         (unsigned)p.out_max, (unsigned)c->txp.maxn, (unsigned)c->txp.payload_rem, (unsigned)c->txp.div,
         (unsigned)c->txp.rem, (unsigned)c->txp.ndp_al, (unsigned)c->ds.ncm_caps, (unsigned)want, (unsigned)had, dg);
    usb_sleep(15);                                           /* some adapters need a moment before the data setting */
    return 0;
}

static int cn_start(struct usb_dev *d, struct usb_intf *ci)
{
    struct cn_desc ds;
    uint16_t vid = get_le16(d->dd + 8), pid = get_le16(d->dd + 10);
    if (!cn_parse_config(d->config, d->config_len, ci->num, &ds)) {
        klog(KLOG_WARN, "cdc-ncm: %s interface %u: no data interface with a bulk pair", d->name, (unsigned)ci->num);
        return -ENODEV;
    }
    uint8_t mac[6];
    if (!ds.imac || cn_read_mac(d, ds.imac, mac)) {
        /* none: a made-up one, locally administered, the same for this adapter on this port each time */
        mac[0] = 0x02; mac[1] = (uint8_t)(vid >> 8); mac[2] = (uint8_t)vid;
        mac[3] = (uint8_t)(pid >> 8); mac[4] = (uint8_t)pid; mac[5] = (uint8_t)(d->root_port << 4 | d->port);
        klog(KLOG_WARN, "cdc-ncm: %s: its MAC would not read (string %u): using a made-up one", d->name, (unsigned)ds.imac);
    }
    struct cn_dev *c = cn_slot(mac);
    if (!c) {
        klog(KLOG_WARN, "cdc-ncm: %s: %d adapters are driven already", d->name, CN_MAXDEV);
        return -ENOSPC;
    }
    if (cn_bufs(c)) return -ENOMEM;
    int back = c->nif && !memcmp(c->mac, mac, 6) && c->ds.kind == ds.kind;
    cn_reset(c);
    c->ds = ds;
    c->vid = vid;
    c->pid = pid;
    c->link = c->notes = c->assumed = 0;
    c->mbps = c->down_raw = c->up_raw = 0;

    struct usb_intf da;                                      /* the data interface's setting with the bulk pair */
    memset(&da, 0, sizeof da);
    da.num = ds.data_if;
    da.alt = ds.data_alt;
    da.desc = d->config + ds.data_off;
    da.desc_len = (uint16_t)ds.data_len;
    struct usb_ep *ein = usb_find_ep(d, &da, 2, 1), *eout = usb_find_ep(d, &da, 2, 0);
    struct usb_ep *eint = ds.ep_int ? usb_find_ep(d, ci, 3, 1) : 0;
    if (!ein || !eout) return -ENODEV;
    /* the data interface off and on (a fresh start), then off for the set-up */
    usb_control(d, 0x01, USB_REQ_SET_INTERFACE, ds.data_alt, ds.data_if, 0, 0, 1000);
    int r = usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 0, ds.data_if, 0, 0, 1000);
    if (r < 0) { klog(KLOG_WARN, "cdc-ncm: %s: SET_INTERFACE %u 0: %s", d->name, (unsigned)ds.data_if, kstrerror(r)); return r; }
    klog(KLOG_INFO, "cdc-ncm: %s: %s function: control interface %u, data interface %u setting %u, endpoints in %02x (%u bytes, "
         "burst %u) out %02x (%u) notify %02x (%u), MAC string %u", d->name, cn_kind_name(ds.kind), (unsigned)ds.ctrl_if,
         (unsigned)ds.data_if, (unsigned)ds.data_alt, (unsigned)ein->addr, (unsigned)ein->mps, (unsigned)ein->burst,
         (unsigned)eout->addr, (unsigned)eout->mps, (unsigned)(eint ? eint->addr : 0), (unsigned)(eint ? eint->mps : 0),
         (unsigned)ds.imac);
    if (ds.kind == CN_NCM) {
        if ((r = cn_ncm_setup(c, d))) return r;
    } else {
        c->rx_size = 2048;                                   /* a frame, in whole packets */
    }
    uint32_t mask = 1u << ein->dci | 1u << eout->dci | (eint ? 1u << eint->dci : 0);
    if (usb_ep_open(d, ci, ein) || usb_ep_open(d, ci, eout) || (eint && usb_ep_open(d, ci, eint))) return -ENOMEM;
    r = xhci_configure(d, mask);
    if (r) r = xhci_configure_ep(d, mask, mask);             /* still there from a driver before (a crash) */
    if (r) { klog(KLOG_WARN, "cdc-ncm: %s: the controller would not take the endpoints (%s)", d->name, kstrerror(r)); return -EIO; }
    r = usb_control(d, 0x01, USB_REQ_SET_INTERFACE, ds.data_alt, ds.data_if, 0, 0, 1000);
    if (r < 0) {
        klog(KLOG_WARN, "cdc-ncm: %s: SET_INTERFACE %u %u: %s", d->name, (unsigned)ds.data_if, (unsigned)ds.data_alt, kstrerror(r));
        xhci_configure_ep(d, mask, 0);
        return r;
    }
    r = usb_control(d, 0x21, CN_SET_PACKET_FILTER, CN_FILTER, ds.ctrl_if, 0, 0, 1000);
    if (r < 0) klog(KLOG_INFO, "cdc-ncm: %s: the packet filter is the adapter's own (%s)", d->name, kstrerror(r));
    klog(KLOG_INFO, "cdc-ncm: %s: endpoints in the controller, data setting %u on, packet filter %s", d->name,
         (unsigned)ds.data_alt, r < 0 ? "refused" : "set");

    c->d = d;
    c->ep_in = ein;
    c->ep_out = eout;
    c->ep_int = eint;
    c->dcis = mask;
    c->t_start = clock_ms();
    c->t_stat = c->t_start + 10000;
    c->stat_n = 1;
    c->said_rx = c->said_tx = c->said_err = c->said_note = c->said_odd = c->said_stall = 0;
    c->plugs++;
    cn_rx_fill(c);
    cn_int_arm(c);
    const struct netp_drv *drv = ds.kind == CN_NCM ? &cn_drv_ncm : &cn_drv_ecm;
    if (c->nif && !back) { netp_detach(c->nif); c->nif = 0; }    /* another adapter's interface: it takes this one */
    if (!c->nif) {
        const struct pci_dev *old = cn_old_key(mac);
        if (!c->keyp || old) {
            c->key.vendor = vid;
            c->key.device = pid;
            c->keyp = old ? old : &c->key;
        }
        cn_attaching = c;
        c->nif = netp_attach(drv, c->keyp, mac, cn_self);
        cn_attaching = 0;
        if (!c->nif) {
            klog(KLOG_WARN, "cdc-ncm: %s: no network interface (the network add-on is not there, or every one is taken)", d->name);
            c->stopping = 1;
            cn_abort_ep(c, ein);
            cn_abort_ep(c, eout);
            cn_abort_ep(c, eint);
            xhci_configure_ep(d, mask, 0);
            usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 0, ds.data_if, 0, 0, 1000);
            cn_reset(c);
            c->d = 0;
            c->stopping = 0;
            return -ENOSPC;
        }
    }
    memcpy(c->mac, mac, 6);
    klog(KLOG_INFO, "cdc-ncm: %s %04x:%04x \"%s\" %s: %s over %s%s, data interface %u setting %u, endpoints %02x/%02x%s",
         cn_name(c), vid, pid, d->product, d->name, cn_kind_name(ds.kind), usb_speed_name(d->speed),
         back ? " (the same adapter is back)" : "", (unsigned)ds.data_if, (unsigned)ds.data_alt, (unsigned)ein->addr,
         (unsigned)eout->addr, eint ? "" : ", no notifications");
    return 0;
}

/* Stop the adapter's transfers.  gone: it was unplugged (usb.c cancelled everything already).  Else its endpoints are
 * stopped and dropped and the data interface goes to setting 0, so that a driver after this one starts clean. */
static void cn_stop(struct cn_dev *c, int gone)
{
    struct usb_dev *d = c->d;
    if (!d) return;
    c->stopping = 1;
    if (!gone && !d->gone) {
        cn_abort_ep(c, c->ep_in);
        cn_abort_ep(c, c->ep_out);
        cn_abort_ep(c, c->ep_int);
        xhci_configure_ep(d, c->dcis, 0);
        usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 0, c->ds.data_if, 0, 0, 1000);
    }
    cn_reset(c);
    c->d = 0;
    c->link = 0;
    c->ep_in = c->ep_out = c->ep_int = 0;
    c->stopping = 0;
}

/* ------------------------------------------------------------------ usb.c's side */
/* modules.blacklist= or modules.deny= on the command line names r8152 */
static int cn_r8152_left_out(void)
{
    const char *keys[2] = { "modules.blacklist", "modules.deny" };
    for (int k = 0; k < 2; k++) {
        const char *v = kcmdline_get(keys[k]);
        for (const char *p = v; p && *p;) {
            const char *e = p;
            while (*e && *e != ',') e++;
            if (e - p == 5 && !memcmp(p, "r8152", 5)) return 1;
            p = *e ? e + 1 : e;
        }
    }
    return 0;
}

static int cn_probe(struct usb_dev *d, struct usb_intf *in)
{
    struct cn_dev *c = cn_by_dev(d);
    if (c) return in->num == c->ds.ctrl_if || in->num == c->ds.data_if ? 0 : -ENODEV;   /* the adapter's other one */
    if (in->cls == 0xFF) {
        if (!cn_realtek(get_le16(d->dd + 8), get_le16(d->dd + 10)) || in != &d->intf[0]) return -ENODEV;
        /* rtl8157: with r8152.vendor=1 the r8152 add-on tries the RTL8157 in Realtek's own protocol first (and switches
         * it to NCM itself when that fails): then this one waits, unless r8152 is left out on the command line */
        if (get_le16(d->dd + 10) != 0x8153 && kcmdline_int("r8152.vendor", 0) == 1 && !cn_r8152_left_out()) return -ENODEV;
        klog(KLOG_INFO, "cdc-ncm: %s %04x:%04x speaks Realtek's own protocol in configuration %u (of %u), %s: looking at the "
             "others", d->name, get_le16(d->dd + 8), get_le16(d->dd + 10), d->config_value, d->dd[17], usb_speed_name(d->speed));
        int r = cn_switch(d);
        if (r) return r;
        in = &d->intf[0];                                    /* the control interface, now */
    }
    if (in->cls != 2 || (in->sub != 0x0D && in->sub != 0x06)) return -ENODEV;
    return cn_start(d, in);
}

static void cn_detach(struct usb_dev *d, struct usb_intf *in)
{
    struct cn_dev *c = cn_by_dev(d);
    if (!c || in->num != c->ds.ctrl_if) return;              /* once an adapter */
    int gone = d->gone;
    cn_stop(c, gone);
    if (gone && c->nif) klog(KLOG_INFO, "cdc-ncm: %s: the adapter was unplugged; %s waits for it", d->name, c->nif->i.name);
}

/* the usb task: a halted endpoint is reset, then every transfer goes back on */
static void cn_service(struct usb_dev *d, struct usb_intf *in)
{
    (void)in;
    struct cn_dev *c = cn_by_dev(d);
    if (!c || !c->fix || !cn_live(c)) return;
    if (clock_ms() - c->fix_ms < 100) usb_sleep(20);         /* an adapter that fails again and again: not faster */
    c->fix_ms = clock_ms();
    c->fix = 0;
    struct usb_ep *eps[3] = { c->ep_in, c->ep_out, c->ep_int };
    for (int i = 0; i < 3; i++) {
        if (!eps[i] || !eps[i]->halted || d->gone) continue;
        c->halts++;
        int r = usb_clear_halt(d, eps[i]);
        if (c->halts <= 5 || r)
            klog(KLOG_WARN, "cdc-ncm: %s: endpoint %02x stopped with an error%s%s", cn_name(c), (unsigned)eps[i]->addr,
                 r ? "; the reset failed: " : "; reset", r ? kstrerror(r) : "");
    }
    if (c->d != d || !cn_live(c)) return;
    cn_rx_fill(c);
    cn_int_arm(c);
    cn_tx_pump(c, 1);
}

static const struct usb_driver cn_usb = { "cdc-ncm", cn_probe, cn_detach, 0, cn_service };

/* ------------------------------------------------------------------ /proc/cdc-ncm */
static void cn_text(struct ptext *t)
{
    for (int i = 0; i < CN_MAXDEV; i++) {
        struct cn_dev *c = &cn[i];
        if (!c->nif && !c->d) continue;
        ptext_printf(t, "adapter %d\n", i);
        ptext_printf(t, "interface %s\n", c->nif ? c->nif->i.name : "none");
        if (c->d) ptext_printf(t, "usb %s %04x:%04x %s\n", c->d->name, c->vid, c->pid, usb_speed_name(c->d->speed));
        else ptext_printf(t, "usb unplugged\n");
        ptext_printf(t, "protocol %s\n", cn_kind_name(c->ds.kind));
        ptext_printf(t, "link %s %u%s\n", c->d && c->link ? "up" : "down", (unsigned)c->mbps, c->assumed ? " assumed" : "");
        ptext_printf(t, "speed_said %u %u\n", (unsigned)c->down_raw, (unsigned)c->up_raw);
        ptext_printf(t, "block_sizes %u %u\n", (unsigned)c->rx_size, (unsigned)c->txp.cap);
        ptext_printf(t, "received blocks %llu frames %llu bytes %llu damaged %llu skipped %llu too_large %llu errors %llu\n",
                     (unsigned long long)c->rx_blocks, (unsigned long long)c->rx_frames, (unsigned long long)c->rx_bytes,
                     (unsigned long long)c->rx_bad, (unsigned long long)c->rx_skip, (unsigned long long)c->rx_big,
                     (unsigned long long)c->rx_err);
        ptext_printf(t, "sent blocks %llu frames %llu bytes %llu no_room %llu errors %llu stalled %llu\n",
                     (unsigned long long)c->tx_blocks, (unsigned long long)c->tx_frames, (unsigned long long)c->tx_bytes,
                     (unsigned long long)c->tx_full, (unsigned long long)c->tx_err, (unsigned long long)c->stalled);
        int full = 0;
        for (uint32_t k = c->r_next; k != c->r_sub; k++) full += c->rx[k % CN_NRXB].st == B_FULL;
        ptext_printf(t, "queues out %u of %d blocks, in %d of %d full, %d on the adapter\n", (unsigned)(c->t_fill - c->t_done),
                     CN_NTXB, full, CN_NRXB, c->r_fly);
        ptext_printf(t, "deepest out %d of %d, in %d of %d\n", c->t_most, CN_TXFLY, c->r_most, CN_NRX);
        ptext_printf(t, "halts %llu plugged %llu\n", (unsigned long long)c->halts, (unsigned long long)c->plugs);
    }
}
static struct ptext_file cn_file = { "/proc/cdc-ncm", cn_text, 0, 0, 0 };

/* ------------------------------------------------------------------ the poller */
/* Once a pass of the main loop: the pass's block goes out; and the main loop goes round again at once (instead of
 * sleeping to the next tick, when usbcore's poller would see the adapter's answers) while blocks wait or travel and the
 * adapter takes them, and for CN_RXTAIL ms after a block came in.  usbcore has no interrupt and 4 transfers an endpoint:
 * how often it is polled is how fast this adapter is. */
static int cn_poll(void *arg)
{
    (void)arg;
    int busy = 0;
    uint64_t now = clock_ms();
    cn_poll_ms = now;
    for (int i = 0; i < CN_MAXDEV; i++) {
        struct cn_dev *c = &cn[i];
        if (!cn_live(c)) continue;
        if (c->fill_on) cn_tx_pump(c, 1);
        if (c->t_fill != c->t_done && now - c->t_prog < CN_TXIDLE) busy = 1;
        if (now - c->rx_last < CN_RXTAIL) busy = 1;
    }
    return busy;
}

/* ------------------------------------------------------------------ the module */
static int cn_init(struct module *self)
{
    cn_self = self;
    cn_polling = !mod_poller_add(self, cn_poll, 0);
    ptext_add(&cn_file, self);
    usb_add_driver_mod(&cn_usb, self);                       /* adapters already on the bus are probed now */
    return 0;
}

static void cn_exit(struct module *self, int handover)
{
    (void)self;
    (void)handover;
    usb_del_driver(&cn_usb);                                 /* every adapter: cn_detach, cn_stop */
    for (int i = 0; i < CN_MAXDEV; i++) {
        if (cn[i].nif) netp_detach(cn[i].nif);
        cn[i].nif = 0;
        cn_free_bufs(&cn[i]);
    }
}

MOD_INFO_BEGIN("cdc-ncm", "1.0", "USB network adapters: CDC-NCM, CDC-ECM (Realtek RTL8157)")
    .depends = "usbcore",
    .nusb = 4,
    .usb = { { 0x0BDA, 0x8157, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { 0x0BDA, 0x8156, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { 0x0BDA, 0x8153, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { MOD_ANY_ID, MOD_ANY_ID, 0x02, MOD_ANY_CLASS, 0 } },   /* any communications interface left over */
    .init = cn_init,
    .exit = cn_exit,
MOD_INFO_END
