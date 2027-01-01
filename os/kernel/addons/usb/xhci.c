/* xhci.c -- the xHCI host controller driver (xHCI 0.96-1.2).
 *
 * Per controller: the BIOS handoff (USBLEGSUP) before the reset, then the
 * reset, the device context base array with scratchpad buffers, a command
 * ring and one event ring (interrupter 0, interrupts off: events are
 * polled from the kloop poller and from every wait).  Per device: a slot,
 * an output and an input context, and one transfer ring per endpoint.
 *
 * Every wait has a timeout.  A controller that stops answering (USBSTS
 * HSE/HCE, all-ones reads, a command that never completes) is logged and
 * marked dead; nothing waits on it again.
 *
 * Log markers: "xhci: <bdf> BIOS handoff ...", "xhci: <bdf> started,
 * <n> ports ...", "xhci: <bdf> dead ...". */
#include "usb.h"
#include "xhci_ctx.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"

struct xhci *xhci_ctl[XHCI_MAX];
int xhci_nctl;

/* TRB types */
#define TRB_NORMAL      1
#define TRB_SETUP       2
#define TRB_ISOCH       5
#define TRB_DATA        3
#define TRB_STATUS      4
#define TRB_LINK        6
#define TRB_ENABLE_SLOT 9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS_DEV 11
#define TRB_CONFIG_EP   12
#define TRB_EVAL_CTX    13
#define TRB_RESET_EP    14
#define TRB_STOP_EP     15
#define TRB_SET_DEQ     16
#define TRB_EV_XFER     32
#define TRB_EV_CMD      33
#define TRB_EV_PORT     34
#define TRB_EV_HC       37
/* TRB control bits */
#define TRB_C    (1u << 0)
#define TRB_TC   (1u << 1)
#define TRB_ISP  (1u << 2)
#define TRB_CH   (1u << 4)
#define TRB_IOC  (1u << 5)
#define TRB_IDT  (1u << 6)
#define TRB_DIR_IN (1u << 16)
#define TRB_BSR    (1u << 9)        /* Address Device: Block Set Address Request */
#define TRB_SIA    (1u << 31)       /* Isoch: start as soon as possible */
/* completion codes */
#define CC_SUCCESS 1
#define CC_DATA_BUF 2
#define CC_BABBLE  3
#define CC_TRANSACTION 4
#define CC_TRB     5
#define CC_STALL   6
#define CC_SHORT   13
#define CC_CTX_STATE 19
#define CC_RING_UNDERRUN 20
#define CC_RING_OVERRUN  21
#define CC_MISSED_SERVICE 23
/* operational registers */
#define USBCMD   0x00
#define USBSTS   0x04
#define PAGESIZE 0x08
#define CRCR     0x18
#define DCBAAP   0x30
#define CONFIG   0x38
#define CMD_RS    (1u << 0)
#define CMD_HCRST (1u << 1)
#define STS_HCH   (1u << 0)
#define STS_HSE   (1u << 2)
#define STS_CNR   (1u << 11)
#define STS_HCE   (1u << 12)
/* PORTSC */
#define PORT_CCS  (1u << 0)
#define PORT_PED  (1u << 1)
#define PORT_PR   (1u << 4)
#define PORT_PP   (1u << 9)
#define PORT_PRC  (1u << 21)
#define PORT_WRC  (1u << 19)
#define PORT_WPR  (1u << 31)
#define PORT_CHANGES (0x7Fu << 17)
#define PORT_KEEP (PORT_PP | (3u << 14) | (7u << 25))

#define EVT_N  1024     /* 128 ms of a webcam's event per microframe before the ring is full */
#define CMD_N  64
#define FOUR_G 0x100000000ull

static inline uint32_t r32(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void w32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static inline void w64(volatile uint8_t *b, uint32_t o, uint64_t v)
{
    w32(b, o, (uint32_t)v);
    w32(b, o + 4, (uint32_t)(v >> 32));
}
static inline uint64_t phys(const void *p) { return (uint64_t)(uintptr_t)p; }
#define barrier() __asm__ volatile ("" ::: "memory")
#define mfence()  __asm__ volatile ("mfence" ::: "memory")

struct xhci_cmdwait {
    uint64_t trb;
    volatile uint8_t done;
    uint8_t cc, slot;
};

static const char *bdf(struct xhci *hc)
{
    static char b[4][12];
    static int k;
    char *s = b[k++ & 3];
    ksnprintf(s, 12, "%02x:%02x.%u", hc->pci->bus, hc->pci->dev, hc->pci->fn);
    return s;
}

const char *xhci_cc_name(int cc)
{
    switch (cc) {
    case CC_SUCCESS: return "success";
    case CC_DATA_BUF: return "data buffer error";
    case CC_BABBLE: return "babble";
    case CC_TRANSACTION: return "transaction error";
    case CC_TRB: return "TRB error";
    case CC_STALL: return "stall";
    case 7: return "resource error";
    case 8: return "bandwidth error";
    case 9: return "no slots";
    case 11: return "slot not enabled";
    case 12: return "endpoint not enabled";
    case CC_SHORT: return "short packet";
    case 17: return "parameter error";
    case CC_RING_UNDERRUN: return "ring underrun";
    case CC_RING_OVERRUN: return "ring overrun";
    case 22: return "isoch buffer overrun";
    case CC_MISSED_SERVICE: return "missed service";
    case CC_CTX_STATE: return "context state error";
    case 26: case 27: return "stopped";
    default: return "error";
    }
}

static int cc_errno(int cc)
{
    switch (cc) {
    case CC_STALL: return -EPIPE;
    case CC_BABBLE: return -EOVERFLOW;
    case CC_TRB: case 17: return -EINVAL;
    case 26: case 27: case 28: return -ECANCELED;
    default: return -EIO;
    }
}

/* spin on task 0 at boot (controller bring-up only) */
static int spin_until(volatile uint8_t *b, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
    uint64_t t0 = clock_ms();
    while ((r32(b, off) & mask) != want) {
        if (clock_ms() - t0 > ms) return -ETIMEDOUT;
        __asm__ volatile ("pause");
    }
    return 0;
}

/* ------------------------------------------------------------------ rings */
static int ring_init(struct xring *r, uint32_t n)
{
    r->trb = usb_dma(n * sizeof(struct xtrb));
    if (!r->trb) return -ENOMEM;
    r->n = n;
    r->enq = 0;
    r->cycle = 1;
    r->trb[n - 1].param = phys(r->trb);
    r->trb[n - 1].control = TRB_LINK << 10 | TRB_TC;
    return 0;
}

/* n bytes (a power of two, 4 KiB .. 64 KiB) aligned to n, so they never
 * cross a 64 KiB boundary (dma_alloc aligns to 4 KiB at most); freed with
 * usb_dmafree(p, n). */
static void *dma_aligned(size_t n)
{
    size_t all = n + n - 4096;
    uint8_t *p = dma_alloc(all, 4096);
    if (!p) return 0;
    uint8_t *q = (uint8_t *)(((uintptr_t)p + n - 1) & ~(uintptr_t)(n - 1));
    if (q > p) dma_free(p, (size_t)(q - p));
    if (p + all > q + n) dma_free(q + n, (size_t)(p + all - (q + n)));
    return q;
}

/* Write one TRB at the enqueue pointer.  hold: give it the wrong cycle bit
 * (the caller flips it once the whole TD is written). */
static struct xtrb *ring_put(struct xring *r, uint64_t param, uint32_t status, uint32_t ctrl, int hold)
{
    struct xtrb *t = &r->trb[r->enq];
    t->param = param;
    t->status = status;
    barrier();
    t->control = (ctrl & ~TRB_C) | (hold ? !r->cycle : r->cycle);
    if (++r->enq == r->n - 1) {
        struct xtrb *l = &r->trb[r->n - 1];
        l->param = phys(r->trb);
        l->status = 0;
        barrier();
        l->control = TRB_LINK << 10 | TRB_TC | (ctrl & TRB_CH) | r->cycle;
        r->enq = 0;
        r->cycle ^= 1;
    }
    return t;
}

int xhci_ep_init(struct usb_ep *ep)
{
    if (ep->ring.trb) return 0;
    return ring_init(&ep->ring, ep->type == 2 ? 128 : 64);
}

/* --------------------------------------------------------------- commands */
static int xhci_cmd(struct xhci *hc, uint64_t param, uint32_t ctrl, uint8_t *slot)
{
    if (hc->dead) return -ENODEV;
    struct xhci_cmdwait cw;
    memset(&cw, 0, sizeof cw);
    int k;
    for (k = 0; k < 8 && hc->cw[k]; k++) { }
    if (k == 8) return -EBUSY;
    struct xtrb *t = ring_put(&hc->cmd, param, 0, ctrl, 0);
    cw.trb = phys(t);
    hc->cw[k] = &cw;
    mfence();
    w32(hc->db, 0, 0);
    uint64_t t0 = clock_ms();
    while (!cw.done) {
        usb_poll_all();
        if (cw.done) break;
        if (clock_ms() - t0 > 3000 || hc->dead) {
            hc->cw[k] = 0;
            klog(KLOG_ERR, "xhci: %s command %u timed out", bdf(hc), (ctrl >> 10) & 63);
            /* abort the command ring so the next command can run */
            w32(hc->op, CRCR, 1u << 2);
            w32(hc->op, CRCR + 4, 0);
            return -ETIMEDOUT;
        }
        if (task_in_main()) __asm__ volatile ("pause");
        else task_yield();
    }
    if (slot) *slot = cw.slot;
    if (cw.cc != CC_SUCCESS) return -(1000 + cw.cc);   /* the caller logs xhci_cc_name(-r - 1000) */
    return 0;
}

static int cmd_err(int r) { return r <= -1000 ? -EIO : r; }
static const char *cmd_str(int r) { return r <= -1000 ? xhci_cc_name(-r - 1000) : kstrerror(r); }

/* an endpoint takes
 * USB_EP_MAXPEND transfers at once, no longer 4.  struct usb_ep keeps its pend[4]: its form is part of struct usb_dev,
 * which the core's module.c and every USB add-on read, so a larger one would be a new core and every USB add-on at
 * once.  An endpoint that goes past 4 gets a record here for the rest (a new variable, so no running data changes its
 * form and this goes in as a live patch too); the record stays with the endpoint until its device is freed.  Only
 * cdc-ncm goes past 4 so far: 2 adapters with 2 bulk endpoints each.
 * The ring: usb_submit keeps the TRBs in flight within the ring's room less one transfer's worth (USB_XFER_MAXTRB), so
 * that a transfer written from a completion's callback never lands on the TRBs of the one that just ended, which the
 * controller may still name in a second event (a short packet's, then its last TRB's). */
#define EP_DEEP_MAX 16
struct ep_deep {
    struct usb_ep *ep;
    struct usb_xfer *x[USB_EP_MAXPEND - 4];
};
static struct ep_deep ep_deep[EP_DEEP_MAX];
static int ep_deep_full_said;

static struct ep_deep *deep_of(const struct usb_ep *ep)
{
    for (int i = 0; i < EP_DEEP_MAX; i++)
        if (ep_deep[i].ep == ep) return &ep_deep[i];
    return 0;
}
static struct ep_deep *deep_new(struct usb_ep *ep)
{
    for (int i = 0; i < EP_DEEP_MAX; i++)
        if (!ep_deep[i].ep) {
            memset(&ep_deep[i], 0, sizeof ep_deep[i]);
            ep_deep[i].ep = ep;
            return &ep_deep[i];
        }
    if (!ep_deep_full_said++)
        klog(KLOG_WARN, "xhci: %d endpoints have more than 4 transfers on the way already: %s's endpoint %02x stays at 4",
             EP_DEEP_MAX, ep->dev ? ep->dev->name : "?", ep->addr);
    return 0;
}
/* slot k (< nslots) of ep's transfers in flight */
static int nslots(const struct ep_deep *dp) { return dp ? USB_EP_MAXPEND : 4; }
static struct usb_xfer **slot_at(struct usb_ep *ep, struct ep_deep *dp, int k)
{
    return k < 4 ? &ep->pend[k] : &dp->x[k - 4];
}
static void unslot(struct usb_ep *ep, struct usb_xfer *x)
{
    struct ep_deep *dp = deep_of(ep);
    for (int k = 0; k < nslots(dp); k++) {
        struct usb_xfer **s = slot_at(ep, dp, k);
        if (*s == x) *s = 0;
    }
}

int xhci_ep_inflight(struct usb_ep *ep)
{
    struct ep_deep *dp = deep_of(ep);
    int n = 0;
    for (int k = 0; k < nslots(dp); k++) n += *slot_at(ep, dp, k) != 0;
    return n;
}

/* ---------------------------------------------------------------- events */
static void finish(struct usb_xfer *x, int status, int cc)
{
    unslot(x->ep, x);
    x->status = status;
    x->cc = (uint8_t)cc;
    barrier();
    x->done = 1;
    if (x->cb) x->cb(x);
}

static void iso_event(struct xhci *hc, struct usb_ep *ep, struct xtrb *e);

static void ev_xfer(struct xhci *hc, struct xtrb *e)
{
    uint8_t slot = (uint8_t)(e->control >> 24), dci = (e->control >> 16) & 31;
    uint8_t cc = (uint8_t)(e->status >> 24);
    uint32_t resid = e->status & 0xFFFFFF;
    struct usb_dev *d = hc->slot_dev[slot];
    if (!d || dci < 1 || (e->control & 4)) return;
    struct usb_ep *ep = &d->ep[dci];
    if (ep->iso) { iso_event(hc, ep, e); return; }
    struct ep_deep *dp = deep_of(ep);
    for (int k = 0; k < nslots(dp); k++) {
        struct usb_xfer *x = *slot_at(ep, dp, k);
        if (!x) continue;
        int i;
        for (i = 0; i < x->ntrb && x->trb[i] != e->param; i++) { }
        if (i == x->ntrb) continue;
        int last = i == x->ntrb - 1;
        if (cc == CC_SUCCESS || cc == CC_SHORT) {
            if (cc == CC_SHORT || resid) {
                uint32_t a = 0;
                for (int j = 0; j < i; j++) a += x->tlen[j];
                a += x->tlen[i] - (resid < x->tlen[i] ? resid : x->tlen[i]);
                x->actual = a;
                x->short_seen = 1;
                if (x->control && !last) return;      /* the status stage follows */
                finish(x, 0, cc);
            } else if (last) {
                if (!x->short_seen) x->actual = x->len;
                finish(x, 0, cc);
            }
            return;
        }
        if (cc == CC_STALL || cc == CC_BABBLE || cc == CC_TRANSACTION || cc == CC_DATA_BUF)
            ep->halted = 1;
        finish(x, cc_errno(cc), cc);
        return;
    }
}

static void ev_cmd(struct xhci *hc, struct xtrb *e)
{
    for (int k = 0; k < 8; k++) {
        struct xhci_cmdwait *cw = hc->cw[k];
        if (cw && cw->trb == e->param) {
            cw->cc = (uint8_t)(e->status >> 24);
            cw->slot = (uint8_t)(e->control >> 24);
            hc->cw[k] = 0;
            barrier();
            cw->done = 1;
            return;
        }
    }
}

static void hc_died(struct xhci *hc, uint32_t sts)
{
    hc->dead = 1;
    klog(KLOG_ERR, "xhci: %s dead (USBSTS %08x): its devices are dropped", bdf(hc), sts);
    for (struct usb_dev *d = usb_devs; d; d = d->next)
        if (d->hc == hc) xhci_cancel_dev(d, -ENODEV);
}

int xhci_poll(struct xhci *hc)
{
    if (hc->dead) return 0;
    int n = 0;
    for (;;) {
        struct xtrb *e = &hc->evt[hc->evt_deq];
        uint32_t c = e->control;
        if ((c & 1) != hc->evt_cycle) break;
        barrier();
        switch ((c >> 10) & 63) {
        case TRB_EV_XFER: ev_xfer(hc, e); break;
        case TRB_EV_CMD: ev_cmd(hc, e); break;
        case TRB_EV_PORT: {
            int port = (int)(e->param >> 24);
            if (port >= 1 && port <= hc->nports) usb_mark_root_pending(hc, port);
            break;
        }
        case TRB_EV_HC:
            klog(KLOG_WARN, "xhci: %s host controller event: %s", bdf(hc), xhci_cc_name(e->status >> 24));
            break;
        default: break;
        }
        n++;
        if (++hc->evt_deq == hc->evt_n) { hc->evt_deq = 0; hc->evt_cycle ^= 1; }
    }
    if (n) w64(hc->rt, 0x20 + 0x18, phys(&hc->evt[hc->evt_deq]) | 8);
    uint64_t now = clock_ms();
    if (now - hc->sts_check_ms >= 250) {
        hc->sts_check_ms = now;
        uint32_t s = r32(hc->op, USBSTS);
        if (s == 0xFFFFFFFFu || (s & (STS_HSE | STS_HCE))) hc_died(hc, s);
    }
    return n;
}

/* ------------------------------------------------------------- transfers */
int usb_submit(struct usb_xfer *x, struct usb_ep *ep, int has_setup, const uint8_t *setup, void *buf, uint32_t len)
{
    struct usb_dev *d = ep->dev;
    struct xhci *hc = d->hc;
    if (d->gone || hc->dead) return -ENODEV;
    if (ep->halted) return -EPIPE;
    if (!ep->ring.trb) return -EINVAL;
    uint64_t bp = phys(buf);
    if (len && !hc->ac64 && bp + len > FOUR_G) return -EFAULT;
    /* a free slot, and the TRBs the ring holds for the transfers on it */
    struct ep_deep *dp = deep_of(ep);
    int k = -1, used = 0;
    for (int j = 0; j < nslots(dp); j++) {
        struct usb_xfer *p = *slot_at(ep, dp, j);
        if (!p) { if (k < 0) k = j; continue; }
        if (p == x) return -EBUSY;                      /* on its way already */
        used += p->ntrb;
    }
    if (k < 0 && !dp && (dp = deep_new(ep))) k = 4;
    if (k < 0) return -EBUSY;
    /* how many data TRBs: split at every 64 KiB boundary */
    int ndata = 0;
    for (uint64_t a = bp, left = len; left; ndata++) {
        uint64_t piece = 0x10000 - (a & 0xFFFF);
        if (piece > left) piece = left;
        a += piece; left -= piece;
    }
    if (!len && !has_setup) ndata = 1;
    if (ndata + (has_setup ? 2 : 0) > USB_XFER_MAXTRB) return -E2BIG;
    if (used + ndata + (has_setup ? 2 : 0) > (int)ep->ring.n - 1 - USB_XFER_MAXTRB) return -EBUSY;   /* the ring is full */

    x->ep = ep;
    x->ntrb = 0;
    x->done = 0;
    x->status = 0;
    x->actual = 0;
    x->short_seen = 0;
    x->len = len;
    x->control = (uint8_t)has_setup;
    struct xring *r = &ep->ring;
    struct xtrb *first = 0, *t;
    int in = has_setup ? setup[0] & 0x80 : ep->addr & 0x80;
    uint32_t mps = ep->mps ? ep->mps : 8;

    if (has_setup) {
        uint64_t sp = 0;
        memcpy(&sp, setup, 8);
        uint32_t trt = len ? (in ? 3u : 2u) : 0u;
        first = t = ring_put(r, sp, 8, TRB_SETUP << 10 | TRB_IDT | trt << 16, 1);
        x->trb[x->ntrb] = phys(t); x->tlen[x->ntrb++] = 0;
    }
    uint64_t a = bp, left = len;
    for (int i = 0; i < ndata; i++) {
        uint32_t piece = (uint32_t)(0x10000 - (a & 0xFFFF));
        if (piece > left) piece = (uint32_t)left;
        uint32_t rest = (uint32_t)(left - piece);
        uint32_t tds = hc->version >= 0x100 ? (rest + mps - 1) / mps : rest >> 10;
        if (tds > 31) tds = 31;
        if (i == ndata - 1) tds = 0;
        uint32_t ctrl;
        if (has_setup)
            ctrl = (i == 0 ? TRB_DATA << 10 | (in ? TRB_DIR_IN : 0) : TRB_NORMAL << 10) | (i < ndata - 1 ? TRB_CH : 0);
        else
            ctrl = TRB_NORMAL << 10 | (i < ndata - 1 ? TRB_CH : TRB_IOC);
        if (in) ctrl |= TRB_ISP;
        t = ring_put(r, a, piece | tds << 17, ctrl, first == 0);
        if (!first) first = t;
        x->trb[x->ntrb] = phys(t); x->tlen[x->ntrb++] = piece;
        a += piece; left -= piece;
    }
    if (has_setup) {
        t = ring_put(r, 0, 0, TRB_STATUS << 10 | TRB_IOC | (len && in ? 0 : TRB_DIR_IN), 0);
        x->trb[x->ntrb] = phys(t); x->tlen[x->ntrb++] = 0;
    }
    *slot_at(ep, dp, k) = x;
    barrier();
    first->control ^= TRB_C;
    mfence();
    w32(hc->db, 4u * d->slot, ep->dci);
    return 0;
}

static int set_deq(struct usb_ep *ep)
{
    struct usb_dev *d = ep->dev;
    uint64_t dq = phys(&ep->ring.trb[ep->ring.enq]) | ep->ring.cycle;
    return xhci_cmd(d->hc, dq, TRB_SET_DEQ << 10 | (uint32_t)ep->dci << 16 | (uint32_t)d->slot << 24, 0);
}

static void cancel_ep(struct usb_ep *ep, int err)
{
    struct ep_deep *dp = deep_of(ep);
    for (int k = 0; k < nslots(dp); k++) {
        struct usb_xfer *x = *slot_at(ep, dp, k);
        if (x) finish(x, err, 0);
    }
}

/* A halted (stalled) endpoint: Reset Endpoint, then move the dequeue
 * pointer past whatever was on the ring. */
int xhci_ep_recover(struct usb_ep *ep)
{
    struct usb_dev *d = ep->dev;
    if (d->gone || d->hc->dead) return -ENODEV;
    int r = xhci_cmd(d->hc, 0, TRB_RESET_EP << 10 | (uint32_t)ep->dci << 16 | (uint32_t)d->slot << 24, 0);
    if (r && r != -(1000 + CC_CTX_STATE)) return cmd_err(r);
    cancel_ep(ep, -EPIPE);
    r = set_deq(ep);
    ep->halted = 0;
    return cmd_err(r);
}

/* A transfer that timed out: Stop Endpoint (Reset if it halted), skip it. */
void xhci_abort_xfer(struct usb_xfer *x)
{
    if (x->done) return;
    struct usb_ep *ep = x->ep;
    struct usb_dev *d = ep->dev;
    unslot(ep, x);
    x->status = -ETIMEDOUT;
    x->done = 1;
    if (d->gone || d->hc->dead) return;
    int r = xhci_cmd(d->hc, 0, TRB_STOP_EP << 10 | (uint32_t)ep->dci << 16 | (uint32_t)d->slot << 24, 0);
    if (r == -(1000 + CC_CTX_STATE))
        xhci_cmd(d->hc, 0, TRB_RESET_EP << 10 | (uint32_t)ep->dci << 16 | (uint32_t)d->slot << 24, 0);
    cancel_ep(ep, -ECANCELED);
    set_deq(ep);
    ep->halted = 0;
}

void xhci_cancel_dev(struct usb_dev *d, int err)
{
    for (int i = 1; i < 32; i++) cancel_ep(&d->ep[i], err);
}

/* a driver went without letting go (usb.c's usb_mod_gone): none of its callbacks may run again */
void xhci_ep_orphan(struct usb_ep *ep, int abort)
{
    struct ep_deep *dp = deep_of(ep);
    struct usb_xfer *first = 0;
    for (int k = 0; k < nslots(dp); k++) {
        struct usb_xfer *x = *slot_at(ep, dp, k);
        if (!x) continue;
        x->cb = 0;
        if (!first) first = x;
    }
    if (abort && first) xhci_abort_xfer(first);
}

/* -------------------------------------------------------------- contexts */
static uint32_t *ctx(void *base, int i, int csz) { return (uint32_t *)((uint8_t *)base + i * csz); }

/* usbfix */
static void fill_slot(struct usb_dev *d, uint32_t *s, int entries) { xctx_slot(d, s, entries); }

static void fill_ep(struct usb_ep *ep, uint32_t *c)
{
    xctx_ep(ep, phys(&ep->ring.trb[ep->ring.enq]) | ep->ring.cycle, c);
}

static int max_dci(struct usb_dev *d, uint32_t except)
{
    int m = 1;
    for (int i = 2; i < 32; i++) if (d->ep[i].ring.trb && !(except & (1u << i))) m = i;
    return m;
}

/* usb-address: Address Device the way Linux's xhci_setup_device (drivers/usb/host/xhci.c) does it.  bsr 1 only sets
 * the slot up (Default state: nothing goes to the device, it stays at address 0, where Linux's "new scheme" asks it for
 * its descriptor first); bsr 0 sends SET_ADDRESS (from the Enabled or the Default state).  A slot that is not enabled
 * yet is enabled first, ep0's max packet is the caller's guess (by the speed when 0).  ep0's dequeue pointer is where
 * its ring stands now, so the second Address Device after the first one's GET_DESCRIPTOR starts on a clean ring.
 * A Transaction Error (the device did not answer the SET_ADDRESS) disables the slot, as Linux: the next call takes a
 * new one.  Nothing is logged here.  0, -errno, or -(1000 + completion code) (xhci_cc_name(-r - 1000)). */
int xhci_dev_address(struct usb_dev *d, int bsr)
{
    struct xhci *hc = d->hc;
    struct usb_ep *ep0 = &d->ep[1];
    if (d->gone || hc->dead) return -ENODEV;
    if (!d->slot) {
        uint8_t slot = 0;
        int stype = d->root_port ? hc->port_slot_type[d->root_port - 1] : 0;
        int r = xhci_cmd(hc, 0, TRB_ENABLE_SLOT << 10 | (uint32_t)stype << 16, &slot);
        if (r || !slot) return r ? r : -EIO;
        if (!d->out_ctx) d->out_ctx = usb_dma(32 * (size_t)hc->csz);
        if (!d->in_ctx) d->in_ctx = usb_dma(33 * (size_t)hc->csz);
        ep0->dci = 1;
        ep0->type = 0;
        if (!ep0->mps) ep0->mps = d->speed >= USB_SPEED_SS ? 512 : d->speed == USB_SPEED_HS ? 64 : 8;
        d->slot = slot;
        hc->slot_dev[slot] = d;
        if (!d->out_ctx || !d->in_ctx || xhci_ep_init(ep0)) { xhci_dev_disable(d); return -ENOMEM; }
        memset(d->out_ctx, 0, 32 * (size_t)hc->csz);
        hc->dcbaa[slot] = phys(d->out_ctx);
    }
    memset(d->in_ctx, 0, 33 * (size_t)hc->csz);
    ctx(d->in_ctx, 0, hc->csz)[1] = 3;
    fill_slot(d, ctx(d->in_ctx, 1, hc->csz), 1);
    fill_ep(ep0, ctx(d->in_ctx, 2, hc->csz));
    int r = xhci_cmd(hc, phys(d->in_ctx), TRB_ADDRESS_DEV << 10 | (bsr ? TRB_BSR : 0) | (uint32_t)d->slot << 24, 0);
    if (r == -(1000 + CC_TRANSACTION)) xhci_dev_disable(d);
    return r;
}

int xhci_dev_setup(struct usb_dev *d)
{
    int r = xhci_dev_address(d, 0);
    if (r) klog(KLOG_ERR, "usb: %s Address Device failed: %s", d->name, cmd_str(r));
    return cmd_err(r);
}

int xhci_set_mps0(struct usb_dev *d, int mps)
{
    struct xhci *hc = d->hc;
    d->ep[1].mps = (uint16_t)mps;
    memset(d->in_ctx, 0, 33 * (size_t)hc->csz);
    ctx(d->in_ctx, 0, hc->csz)[1] = 2;
    fill_ep(&d->ep[1], ctx(d->in_ctx, 2, hc->csz));
    int r = xhci_cmd(hc, phys(d->in_ctx), TRB_EVAL_CTX << 10 | (uint32_t)d->slot << 24, 0);
    if (r) klog(KLOG_ERR, "usb: %s Evaluate Context failed: %s", d->name, cmd_str(r));
    return cmd_err(r);
}

int xhci_configure(struct usb_dev *d, uint32_t add)
{
    return xhci_configure_ep(d, 0, add);
}

/* Configure Endpoint: drop the endpoints in `drop` (bit n = DCI n; their
 * rings stay allocated, the caller frees them), add those in `add`. */
int xhci_configure_ep(struct usb_dev *d, uint32_t drop, uint32_t add)
{
    struct xhci *hc = d->hc;
    if (d->gone || hc->dead || !d->slot) return -ENODEV;
    drop &= ~3u;
    memset(d->in_ctx, 0, 33 * (size_t)hc->csz);
    ctx(d->in_ctx, 0, hc->csz)[0] = drop;
    ctx(d->in_ctx, 0, hc->csz)[1] = 1 | add;
    ctx(d->in_ctx, 0, hc->csz)[7] = d->config_value;
    fill_slot(d, ctx(d->in_ctx, 1, hc->csz), max_dci(d, drop & ~add));
    for (int i = 2; i < 32; i++)
        if (add & (1u << i)) fill_ep(&d->ep[i], ctx(d->in_ctx, i + 1, hc->csz));
    int r = xhci_cmd(hc, phys(d->in_ctx), TRB_CONFIG_EP << 10 | (uint32_t)d->slot << 24, 0);
    if (r) klog(KLOG_ERR, "usb: %s Configure Endpoint failed: %s", d->name, cmd_str(r));
    return cmd_err(r);
}

/* Disable the slot (the controller lets go of the contexts and rings),
 * then free them.  The caller makes sure nobody is still waiting. */
void xhci_dev_disable(struct usb_dev *d)
{
    struct xhci *hc = d->hc;
    if (!d->slot) return;
    if (!hc->dead) {
        int r = xhci_cmd(hc, 0, TRB_DISABLE_SLOT << 10 | (uint32_t)d->slot << 24, 0);
        if (r) klog(KLOG_WARN, "usb: %s Disable Slot: %s", d->name, cmd_str(r));
    }
    hc->dcbaa[d->slot] = 0;
    hc->slot_dev[d->slot] = 0;
    d->slot = 0;
}

void xhci_dev_free(struct usb_dev *d)
{
    struct xhci *hc = d->hc;
    xhci_dev_disable(d);
    for (int i = 1; i < 32; i++) {
        struct usb_ep *ep = &d->ep[i];
        if (ep->iso) usb_iso_free(ep);
        if (ep->ring.trb) usb_dmafree(ep->ring.trb, ep->ring.n * sizeof(struct xtrb));
        ep->ring.trb = 0;
        struct ep_deep *dp = deep_of(ep);
        if (dp) memset(dp, 0, sizeof *dp);
    }
    if (d->out_ctx) usb_dmafree(d->out_ctx, 32 * (size_t)hc->csz);
    if (d->in_ctx) usb_dmafree(d->in_ctx, 33 * (size_t)hc->csz);
    d->out_ctx = d->in_ctx = 0;
}

/* ------------------------------------------------------------------ ports */
uint32_t xhci_portsc(struct xhci *hc, int port)
{
    return r32(hc->op, 0x400 + 0x10 * (uint32_t)(port - 1));
}

static void port_wr(struct xhci *hc, int port, uint32_t set)
{
    uint32_t v = xhci_portsc(hc, port);
    w32(hc->op, 0x400 + 0x10 * (uint32_t)(port - 1), (v & PORT_KEEP) | set);
}

void xhci_port_ack(struct xhci *hc, int port)
{
    port_wr(hc, port, xhci_portsc(hc, port) & PORT_CHANGES);
}

int xhci_port_reset(struct xhci *hc, int port, int warm)
{
    uint32_t done = warm ? PORT_WRC : PORT_PRC;
    port_wr(hc, port, warm ? PORT_WPR : PORT_PR);
    uint64_t t0 = clock_ms();
    for (;;) {
        uint32_t v = xhci_portsc(hc, port);
        if (v == 0xFFFFFFFFu) return -ENODEV;
        if ((v & done) && !(v & PORT_PR)) break;
        if (clock_ms() - t0 > 500) return -ETIMEDOUT;
        usb_sleep(1);
    }
    port_wr(hc, port, PORT_PRC | PORT_WRC);
    return xhci_portsc(hc, port) & PORT_PED ? 0 : -EIO;
}

/* usb-address: a USB 2 root port whose device failed is disabled (PED written 1), as Linux's hub_port_disable
 * (xhci-hub.c's xhci_disable_port: never a USB 3 port): the device loses the address it may have got, and the next
 * try finds the port off and resets it */
void xhci_port_disable(struct xhci *hc, int port)
{
    if (hc->dead || hc->port_proto[port - 1] == 3) return;
    uint32_t v = xhci_portsc(hc, port);
    if (v != 0xFFFFFFFFu && (v & PORT_PED)) port_wr(hc, port, PORT_PED);
}

/* ------------------------------------------------------------- bring-up */
static void handoff(struct xhci *hc, uint32_t off)
{
    uint32_t v = r32(hc->cap, off);
    uint64_t t0 = clock_ms();
    if (!(v & (1u << 16))) {
        w32(hc->cap, off, v | (1u << 24));
        klog(KLOG_INFO, "xhci: %s BIOS handoff: not owned by the BIOS", bdf(hc));
    } else {
        w32(hc->cap, off, v | (1u << 24));
        int r = spin_until(hc->cap, off, 1u << 16, 0, 1000);
        if (r) {
            w32(hc->cap, off, (r32(hc->cap, off) & ~(1u << 16)) | (1u << 24));
            klog(KLOG_WARN, "xhci: %s BIOS handoff: the BIOS did not let go in 1000 ms, taken", bdf(hc));
        } else {
            klog(KLOG_INFO, "xhci: %s BIOS handoff done in %u ms", bdf(hc), (unsigned)(clock_ms() - t0));
        }
    }
    /* no more SMIs from this controller */
    uint32_t c = r32(hc->cap, off + 4);
    w32(hc->cap, off + 4, (c & 0x000E1FEEu) | 0xE0000000u);
}

int xhci_start(const struct pci_dev *p, int bus)
{
    struct xhci *hc = kzalloc(sizeof *hc);
    if (!hc) return -ENOMEM;
    hc->pci = p;
    hc->bus = bus;
    if (p->bar_io[0] || !p->bar_size[0]) {
        klog(KLOG_ERR, "xhci: %s has no memory BAR", bdf(hc));
        kmfree(hc);
        return -ENODEV;
    }
    pci_enable(p, PCI_EN_MEM | PCI_EN_MASTER);
    hc->cap = (volatile uint8_t *)pci_map_bar(p, 0);
    if (!hc->cap || r32(hc->cap, 0) == 0xFFFFFFFFu) {
        klog(KLOG_ERR, "xhci: %s BAR0 does not answer", bdf(hc));
        kmfree(hc);
        return -ENODEV;
    }
    uint32_t c0 = r32(hc->cap, 0), hcs1 = r32(hc->cap, 4), hcs2 = r32(hc->cap, 8), hcc1 = r32(hc->cap, 0x10);
    hc->version = (uint16_t)(c0 >> 16);
    hc->op = hc->cap + (c0 & 0xFF);
    hc->db = hc->cap + (r32(hc->cap, 0x14) & ~3u);
    hc->rt = hc->cap + (r32(hc->cap, 0x18) & ~0x1Fu);
    hc->nslots = hcs1 & 0xFF;
    hc->nports = (int)(hcs1 >> 24);
    if (hc->nports > XHCI_MAX_PORTS) hc->nports = XHCI_MAX_PORTS;
    hc->csz = hcc1 & 4 ? 64 : 32;
    hc->ac64 = hcc1 & 1;

    /* extended capabilities: legacy support and the protocol of each port */
    uint32_t x = (hcc1 >> 16) << 2;
    for (int guard = 0; x && guard < 64; guard++) {
        uint32_t v = r32(hc->cap, x);
        if ((v & 0xFF) == 1) handoff(hc, x);
        else if ((v & 0xFF) == 2) {
            uint32_t d2 = r32(hc->cap, x + 8), d3 = r32(hc->cap, x + 12);
            uint32_t o = d2 & 0xFF, n = (d2 >> 8) & 0xFF;
            /* rtl8157: each port range and its speed ids in the log (a USB 3.2 port's ids can be the controller's own) */
            char psi[96];
            int pl = 0;
            psi[0] = 0;
            for (uint32_t k = 0; k < (d2 >> 28) && k < 8 && pl < (int)sizeof psi - 24; k++) {
                uint32_t e = r32(hc->cap, x + 16 + 4 * k);
                static const char *const unit[4] = { "b", "K", "M", "G" };
                pl += ksnprintf(psi + pl, sizeof psi - (size_t)pl, " %u=%u%s%s", e & 15, e >> 16, unit[(e >> 4) & 3],
                                (e >> 6 & 3) == 2 ? "tx" : (e >> 6 & 3) == 1 ? "rx" : "");
            }
            klog(KLOG_INFO, "xhci: %s ports %u-%u USB %x.%02x, slot type %u%s%s", bdf(hc), o, o + n - 1, v >> 24,
                 (v >> 16) & 0xFF, d3 & 0x1F, psi[0] ? ", speed ids" : "", psi);
            for (uint32_t i = o; i < o + n && i <= (uint32_t)hc->nports; i++) {
                if (!i) continue;
                hc->port_proto[i - 1] = (uint8_t)(v >> 24);
                hc->port_slot_type[i - 1] = (uint8_t)(d3 & 0x1F);
            }
        }
        uint32_t nx = (v >> 8) & 0xFF;
        if (!nx) break;
        x += nx << 2;
    }

    /* stop, reset */
    if (!(r32(hc->op, USBSTS) & STS_HCH)) {
        w32(hc->op, USBCMD, r32(hc->op, USBCMD) & ~CMD_RS);
        if (spin_until(hc->op, USBSTS, STS_HCH, STS_HCH, 100))
            klog(KLOG_WARN, "xhci: %s did not halt", bdf(hc));
    }
    if (spin_until(hc->op, USBSTS, STS_CNR, 0, 1000) == 0) {
        w32(hc->op, USBCMD, CMD_HCRST);
        delay_us(1000);
    }
    if (spin_until(hc->op, USBCMD, CMD_HCRST, 0, 1000) || spin_until(hc->op, USBSTS, STS_CNR, 0, 1000)) {
        klog(KLOG_ERR, "xhci: %s reset timed out: skipped", bdf(hc));
        kmfree(hc);
        return -ETIMEDOUT;
    }

    /* memory: DCBAA, scratchpads, command ring, event ring */
    hc->dcbaa = usb_dma(((size_t)hc->nslots + 1) * 8);
    uint32_t nsp = ((hcs2 >> 21) & 0x1F) << 5 | hcs2 >> 27;
    uint32_t psz = 4096;
    uint32_t pg = r32(hc->op, PAGESIZE) & 0xFFFF;
    for (int b = 0; b < 16; b++) if (pg & (1u << b)) { psz = 4096u << b; break; }
    int ok = hc->dcbaa && !ring_init(&hc->cmd, CMD_N);
    if (ok && nsp) {
        uint64_t *arr = usb_dma(nsp * 8);
        ok = arr != 0;
        for (uint32_t i = 0; ok && i < nsp; i++) {
            void *b = dma_alloc(psz, psz > 4096 ? 4096 : psz);
            if (!b) { ok = 0; break; }
            memset(b, 0, psz);
            arr[i] = phys(b);
        }
        if (ok) hc->dcbaa[0] = phys(arr);
    }
    hc->evt_n = EVT_N;
    hc->evt = dma_aligned(EVT_N * sizeof(struct xtrb));
    hc->erst = usb_dma(16);
    if (!ok || !hc->evt || !hc->erst) {
        klog(KLOG_ERR, "xhci: %s out of DMA memory", bdf(hc));
        return -ENOMEM;
    }
    hc->evt_cycle = 1;
    hc->erst[0] = phys(hc->evt);
    hc->erst[1] = EVT_N;
    if (!hc->ac64 && (phys(hc->evt) >= FOUR_G || phys(hc->dcbaa) >= FOUR_G || phys(hc->cmd.trb) >= FOUR_G)) {
        klog(KLOG_ERR, "xhci: %s has 32-bit DMA but the DMA pool is above 4 GiB: skipped", bdf(hc));
        return -EFAULT;
    }
    w32(hc->op, CONFIG, (r32(hc->op, CONFIG) & ~0xFFu) | hc->nslots);
    w64(hc->op, DCBAAP, phys(hc->dcbaa));
    w64(hc->op, CRCR, phys(hc->cmd.trb) | 1);
    volatile uint8_t *ir = hc->rt + 0x20;
    w32(ir, 0x00, 1);                       /* IMAN: clear IP, interrupts off */
    w32(ir, 0x04, 0);
    w32(ir, 0x08, 1);                       /* ERSTSZ */
    w64(ir, 0x18, phys(hc->evt));           /* ERDP */
    w64(ir, 0x10, phys(hc->erst));          /* ERSTBA (last) */
    w32(hc->op, USBCMD, CMD_RS);
    if (spin_until(hc->op, USBSTS, STS_HCH, 0, 100)) {
        klog(KLOG_ERR, "xhci: %s did not start: skipped", bdf(hc));
        return -EIO;
    }
    /* port power */
    int powered = 0;
    if (hcc1 & (1u << 3))
        for (int i = 1; i <= hc->nports; i++)
            if (!(xhci_portsc(hc, i) & PORT_PP)) { port_wr(hc, i, PORT_PP); powered = 1; }
    if (powered) delay_us(20000);

    int n2 = 0, n3 = 0;
    for (int i = 0; i < hc->nports; i++) {
        if (hc->port_proto[i] == 3) n3++;
        else n2++;
    }
    klog(KLOG_INFO, "xhci: %s %04x:%04x is bus %d: started, %d ports (%d USB 2, %d USB 3), %d slots, xHCI %x.%02x%s, %u scratchpads",
         bdf(hc), p->vendor, p->device, bus, hc->nports, n2, n3, hc->nslots, hc->version >> 8, hc->version & 0xFF,
         hc->ac64 ? ", 64-bit" : "", nsp);
    xhci_ctl[xhci_nctl++] = hc;
    return 0;
}

#ifdef USB_MODULE
/* the usbcore module goes (an unload or a reload of usbcore.c):
 * Run/Stop off (the controller's DMA ends with it), then its rings, scratchpads
 * and context array go back.  The devices on it were let go first (usbcore.c);
 * the next instance resets the controller again (xhci_start). */
void xhci_stop(struct xhci *hc)
{
    hc->dead = 1;
    if (r32(hc->op, USBSTS) == 0xFFFFFFFFu) {
        klog(KLOG_WARN, "xhci: %s does not answer; its memory is kept", bdf(hc));
        return;
    }
    w32(hc->op, USBCMD, r32(hc->op, USBCMD) & ~CMD_RS);
    if (spin_until(hc->op, USBSTS, STS_HCH, STS_HCH, 100)) {
        klog(KLOG_WARN, "xhci: %s did not halt; its memory is kept", bdf(hc));
        return;
    }
    uint32_t hcs2 = r32(hc->cap, 8), nsp = ((hcs2 >> 21) & 0x1F) << 5 | hcs2 >> 27;
    uint32_t psz = 4096, pg = r32(hc->op, PAGESIZE) & 0xFFFF;
    for (int b = 0; b < 16; b++) if (pg & (1u << b)) { psz = 4096u << b; break; }
    if (hc->dcbaa) {
        uint64_t *arr = (uint64_t *)(uintptr_t)hc->dcbaa[0];
        if (arr && nsp) {
            for (uint32_t i = 0; i < nsp; i++) if (arr[i]) dma_free((void *)(uintptr_t)arr[i], psz);
            usb_dmafree(arr, nsp * 8);
        }
        usb_dmafree(hc->dcbaa, ((size_t)hc->nslots + 1) * 8);
        hc->dcbaa = 0;
    }
    if (hc->cmd.trb) usb_dmafree(hc->cmd.trb, hc->cmd.n * sizeof(struct xtrb));
    if (hc->evt) dma_free(hc->evt, (size_t)hc->evt_n * sizeof(struct xtrb));
    if (hc->erst) usb_dmafree(hc->erst, 16);
    hc->cmd.trb = 0;
    hc->evt = 0;
    hc->erst = 0;
    klog(KLOG_INFO, "xhci: %s stopped", bdf(hc));
}
#endif

/* ------------------------------------------------------------ isochronous
 * One TD per service interval, each a single Isoch TRB with its own DMA
 * buffer; TD k always sits in ring slot k.  The ring holds n slots and n - 1
 * TDs: one slot is always a gap (the producer's enqueue pointer).  When
 * slot k completes, the gap slot (completed before it) is queued again and
 * slot k becomes the gap, and the doorbell is rung.  Never filling the last
 * slot keeps the link TRB's cycle bit from changing before the controller
 * has passed it (a full ring does that: QEMU's nec-usb-xhci stalled after
 * two laps).  Every TD asks for an event (IOC, and ISP for short packets),
 * which gives the length of each packet.  A TD the controller skipped
 * (Missed Service, or no event before a later TD's) is handed to the
 * callback as lost.  (usb.h: usb_iso_*; the webcam driver, usb_uvc.c, is
 * the user.) */
struct usb_iso {
    uint32_t n;                 /* TDs = ring slots in use (the ring has n + 1 entries) */
    uint32_t len;               /* bytes per TD */
    uint32_t done;              /* the slot whose event comes next */
    uint32_t ctrl;              /* the Isoch TRB's control word, cycle bit aside */
    int      in, started, stopping;
    uint8_t *buf;               /* one DMA block for every TD */
    size_t   buf_size;
    usb_iso_cb cb;
    void    *ctx;
    struct usb_iso_stats st;
    uint16_t *olen;             /* usbfix: OUT only, [n]: the bytes each TD sends (usb_iso_set_len); else len */
    uint16_t mps;
    uint64_t addr[1];           /* [n]: each TD's buffer, inside buf */
};

#define ISO_RING_BYTES 8192     /* up to 511 TDs */

static void iso_put(struct usb_ep *ep, uint32_t slot)
{
    struct usb_iso *s = ep->iso;
    if (!s->olen) {
        ring_put(&ep->ring, s->addr[slot], s->len, s->ctrl, 0);
        return;
    }
    /* usbfix: an OUT TD of its own length (an audio packet: 47, 48 or 49 frames); TLBPC follows it (xHCI 1.0+,
     * below SuperSpeed: packets - 1).  A length of 0 sends a zero-length packet. */
    uint32_t len = s->olen[slot], ctrl = s->ctrl;
    if (ep->dev->hc->version >= 0x100 && ep->dev->speed < USB_SPEED_SS) {
        uint32_t pk = s->mps ? (len + s->mps - 1) / s->mps : 1;
        ctrl = (ctrl & ~(15u << 16)) | ((pk ? pk - 1 : 0) & 15) << 16;
    }
    ring_put(&ep->ring, s->addr[slot], len, ctrl, 0);
}

/* usbfix: an OUT stream's TD at buf sends len bytes the next time it goes on the ring (up to the stream's size per TD) */
int usb_iso_set_len(struct usb_ep *ep, const uint8_t *buf, uint32_t len)
{
    struct usb_iso *s = ep->iso;
    if (!s || !s->olen || len > s->len) return -EINVAL;
    uint64_t a = phys(buf);
    for (uint32_t i = 0; i < s->n; i++)
        if (s->addr[i] == a) { s->olen[i] = (uint16_t)len; return 0; }
    return -EINVAL;
}

int usb_iso_alloc(struct usb_ep *ep, int ntd)
{
    struct usb_dev *d = ep->dev;
    struct xhci *hc = d->hc;
    if (ep->iso || ep->type != 1 || d->gone || hc->dead) return -EINVAL;
    if (ntd < 2) ntd = 2;
    if (ntd > ISO_RING_BYTES / 16 - 1) ntd = ISO_RING_BYTES / 16 - 1;
    uint32_t len = ep->esit ? ep->esit : (uint32_t)ep->mps * (ep->burst + 1u);
    if (!len || len > 0x10000) return -EINVAL;
    struct usb_iso *s = kzalloc(sizeof *s + (size_t)ntd * 8);
    if (!s) return -ENOMEM;
    s->n = (uint32_t)ntd;
    s->len = len;
    s->in = (ep->addr & 0x80) != 0;
    s->mps = ep->mps;
    if (!s->in) {
        s->olen = kzalloc((size_t)ntd * sizeof *s->olen);
        if (!s->olen) { kmfree(s); return -ENOMEM; }
        for (int i = 0; i < ntd; i++) s->olen[i] = (uint16_t)len;
    }
    /* buffers: packed, but never across a 64 KiB boundary (a TRB's buffer must not cross one) */
    uint32_t step = (len + 63) & ~63u;
    s->buf_size = (size_t)step * (size_t)ntd + ((size_t)step * (size_t)ntd / 0x10000 + 2) * step;
    s->buf = dma_alloc(s->buf_size, 4096);
    struct xtrb *ring = dma_aligned(ISO_RING_BYTES);
    if (!s->buf || !ring || (!hc->ac64 && (phys(s->buf) + s->buf_size > FOUR_G || phys(ring) >= FOUR_G))) {
        if (s->buf) dma_free(s->buf, s->buf_size);
        if (ring) usb_dmafree(ring, ISO_RING_BYTES);
        kmfree(s->olen);
        kmfree(s);
        return -ENOMEM;
    }
    uint64_t a = phys(s->buf);
    for (int i = 0; i < ntd; i++) {
        if ((a & 0xFFFF) + len > 0x10000) a = (a + 0xFFFF) & ~0xFFFFull;
        s->addr[i] = a;
        a += step;
    }
    /* the Isoch TRB: TBC and TLBPC (xHCI 1.0+), ISP for short IN packets, an event for each TD */
    uint32_t mps = ep->mps ? ep->mps : 1024, pk = (len + mps - 1) / mps, tbc = 0, tlbpc = 0;
    if (hc->version >= 0x100) {
        if (d->speed >= USB_SPEED_SS) {
            uint32_t mb = ep->burst, res = pk % (mb + 1);
            tbc = (pk + mb) / (mb + 1) - 1;
            tlbpc = res ? res - 1 : mb;
        } else {
            tlbpc = pk ? pk - 1 : 0;
        }
    }
    s->ctrl = TRB_ISOCH << 10 | TRB_IOC | (s->in ? TRB_ISP : 0) | (tbc & 3) << 7 | (tlbpc & 15) << 16 | TRB_SIA;
    ep->ring.trb = ring;
    ep->ring.n = (uint32_t)ntd + 1;
    ep->ring.enq = 0;
    ep->ring.cycle = 1;
    ring[ntd].param = phys(ring);
    ring[ntd].control = TRB_LINK << 10 | TRB_TC;
    ep->iso = s;
    return 0;
}

int usb_iso_start(struct usb_ep *ep, usb_iso_cb cb, void *ctx)
{
    struct usb_iso *s = ep->iso;
    struct usb_dev *d = ep->dev;
    if (!s || s->started) return -EINVAL;
    if (d->gone || d->hc->dead) return -ENODEV;
    s->cb = cb;
    s->ctx = ctx;
    s->done = 0;
    s->started = 1;
    /* usbfix: an OUT stream's driver fills each TD before it goes out (status USB_ISO_FILL) */
    if (!s->in && cb)
        for (uint32_t i = 0; i < s->n; i++) cb(ctx, s->buf + (s->addr[i] - phys(s->buf)), 0, USB_ISO_FILL);
    for (uint32_t i = 0; i + 1 < s->n; i++) iso_put(ep, i);     /* slot n - 1 is the gap */
    mfence();
    w32(d->hc->db, 4u * d->slot, ep->dci);
    return 0;
}

static void iso_give(struct usb_ep *ep, uint32_t slot, uint32_t len, int status)
{
    struct usb_iso *s = ep->iso;
    s->st.tds++;
    if (s->cb) s->cb(s->ctx, s->buf + (s->addr[slot] - phys(s->buf)), len, status);
    if (ep->ring.enq != slot) iso_put(ep, ep->ring.enq);    /* the gap goes back; slot is the new gap */
    s->done = slot + 1 == s->n ? 0 : slot + 1;
}

static void iso_event(struct xhci *hc, struct usb_ep *ep, struct xtrb *e)
{
    struct usb_iso *s = ep->iso;
    uint8_t cc = (uint8_t)(e->status >> 24);
    uint32_t resid = e->status & 0xFFFFFF;
    if (cc == CC_RING_UNDERRUN || cc == CC_RING_OVERRUN) { s->st.overrun++; return; }
    if (!s->started || s->stopping) return;
    uint64_t base = phys(ep->ring.trb), pa = e->param;
    if (pa < base || pa >= base + (uint64_t)s->n * 16 || ((pa - base) & 15)) {
        if (cc == CC_MISSED_SERVICE) s->st.missed++;
        else if (cc != CC_SUCCESS && cc != CC_SHORT) { s->st.errors++; s->st.last_cc = cc; }
        return;
    }
    uint32_t slot = (uint32_t)((pa - base) / 16);
    if ((slot + s->n - s->done) % s->n > s->n / 2) { s->st.stale++; return; }   /* already given back */
    /* TDs before this one that got no event were skipped by the controller */
    for (uint32_t guard = 0; s->done != slot && guard < s->n; guard++) {
        s->st.missed++;
        iso_give(ep, s->done, 0, -ENODATA);
    }
    if (s->done != slot) return;
    if (cc == CC_SUCCESS || cc == CC_SHORT) {
        iso_give(ep, slot, s->len - (resid < s->len ? resid : s->len), 0);
    } else {
        if (cc == CC_MISSED_SERVICE) s->st.missed++;
        else { s->st.errors++; s->st.last_cc = cc; }
        iso_give(ep, slot, 0, cc == CC_MISSED_SERVICE ? -ENODATA : -EIO);
    }
    mfence();
    w32(hc->db, 4u * ep->dev->slot, ep->dci);
}

/* Stop Endpoint: the controller lets go of the ring; no more callbacks. */
void usb_iso_stop(struct usb_ep *ep)
{
    struct usb_iso *s = ep->iso;
    struct usb_dev *d = ep->dev;
    if (!s || s->stopping) return;
    s->stopping = 1;
    if (!s->started || d->gone || d->hc->dead || !d->slot) return;
    int r = xhci_cmd(d->hc, 0, TRB_STOP_EP << 10 | (uint32_t)ep->dci << 16 | (uint32_t)d->slot << 24, 0);
    if (r && r != -(1000 + CC_CTX_STATE))
        klog(KLOG_WARN, "usb: %s isoch endpoint %02x: Stop Endpoint: %s", d->name, ep->addr, cmd_str(r));
}

/* After the endpoint is dropped (or the slot disabled): ring and buffers. */
void usb_iso_free(struct usb_ep *ep)
{
    struct usb_iso *s = ep->iso;
    if (!s) return;
    s->stopping = 1;
    ep->iso = 0;
    if (ep->ring.trb) usb_dmafree(ep->ring.trb, ISO_RING_BYTES);
    ep->ring.trb = 0;
    ep->ring.n = 0;
    dma_free(s->buf, s->buf_size);
    kmfree(s->olen);
    kmfree(s);
}

void usb_iso_get_stats(struct usb_ep *ep, struct usb_iso_stats *st)
{
    if (ep->iso) *st = ep->iso->st;
    else memset(st, 0, sizeof *st);
}
