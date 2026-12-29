/* btusb.c -- Bluetooth controllers on USB: HCI over USB (Bluetooth Core 5.x, Vol 4 Part B), the
 * transport only.  docs/bluetooth.md.
 *
 * The Bluetooth host itself -- the vendor's firmware download (Intel's, for the AX200/AX210/AX211),
 * HCI, LE scanning and connections, L2CAP, ATT/GATT -- is a ring-3 daemon, dvbt (user/bt).  This
 * add-on gives it each controller as a character device, /dev/hci0 .. hci3, carrying HCI packets in
 * H4 framing (kernel/btctl.h says how): a command goes out as a class request on endpoint 0, ACL
 * data on the bulk OUT endpoint; events come in on the interrupt endpoint and ACL data on bulk IN.
 *
 * Which devices:  The
 * controllers' second interface (SCO voice, isochronous) is left alone: no audio here.
 *
 * Receiving: three transfers wait on each IN endpoint, each one USB packet long, so a packet is
 * handed on as soon as it arrives; events and ACL packets are put back together from their headers
 * (a packet may span several USB packets) and queued for the reader, 64 KiB at most: when nobody
 * reads, the oldest stay and new ones are dropped and counted.  Nothing is queued while the node is
 * closed.  A stalled endpoint is reset in the usb task, at most 20 times in a row, then it stays
 * stopped and the log says so.
 *
 * Intel's bootloader takes the firmware's Secure Send commands (FC09) on bulk OUT and answers on
 * bulk IN too: BTCTL_MODE switches that on for the download, as Linux's btusb does.
 *
 * Markers: "bt: hci<N> <vid>:<pid> ...", "bt: hci<N> unplugged", "bt: hci<N> endpoint <addr> keeps
 * failing: stopped". */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "usb.h"
#include "vfs.h"
#include "task.h"
#include "r3apps.h"             /* proc_block */
#include "proc.h"               /* proc_self */
#include "uproc.h"              /* ucopy_out */
#include "btctl.h"
#ifdef MODULE
#include "module.h"
#include "drvmod.h"
static struct module *bt_self;
#endif

#define BT_SLOTS  8             /* devices, unplugged ones still open included */
#define BT_NQ     3             /* transfers waiting on each IN endpoint */
#define BT_RING   65536
#define BT_ACLMAX 1028          /* 4-byte header + 1024 */
#define BT_FAILS  20

struct reasm { uint8_t buf[BT_ACLMAX]; uint32_t len; };

struct btpipe {
    struct usb_ep *ep;
    uint8_t *buf[BT_NQ];
    uint16_t blen;
    uint8_t  run[BT_NQ];
    struct usb_xfer x[BT_NQ];
};

struct btdev {
    int used, num, gone, open, pid;
    struct usb_dev *d;
    struct usb_intf *in;
    struct btpipe evp, aclp;
    struct usb_ep *ao;
    uint8_t *tx;                /* DMA, BT_ACLMAX + 4 */
    int txbusy;
    uint8_t mode;
    int fails;
    struct reasm rev, racl, rbev;   /* events (interrupt), ACL (bulk IN), events on bulk IN (Intel bootloader) */
    uint8_t ring[BT_RING];
    uint32_t head, tail;        /* free-running byte counts */
    struct waitq q;
    char path[16];
    uint16_t vid, pid_;
    uint32_t rx_events, rx_acl, tx_cmds, tx_acl, dropped, errors;
};
static struct btdev *bts[BT_SLOTS];

/* --------------------------------------------------------------------------- the reader's queue */
/* a record: length (2 bytes, = 1 + the packet's), the H4 type, the packet */
static void ring_put(struct btdev *b, const void *p, uint32_t n)
{
    const uint8_t *s = p;
    for (uint32_t i = 0; i < n; i++) b->ring[(b->tail + i) % BT_RING] = s[i];
    b->tail += n;
}

static void push(struct btdev *b, uint8_t type, const uint8_t *p, uint32_t n)
{
    if (type == BT_H4_EVT) b->rx_events++; else b->rx_acl++;
    if (!b->open) return;
    if (BT_RING - (b->tail - b->head) < n + 3) { b->dropped++; return; }
    uint8_t h[3] = { (uint8_t)(n + 1), (uint8_t)((n + 1) >> 8), type };
    ring_put(b, h, 3);
    ring_put(b, p, n);
    waitq_wake_all(&b->q);
}

/* events: a 2-byte header, the second byte the parameters' length */
static void feed_evt(struct btdev *b, struct reasm *r, const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t need = r->len < 2 ? 2 - r->len : 2u + r->buf[1] - r->len;
        uint32_t k = n < need ? n : need;
        memcpy(r->buf + r->len, p, k);
        r->len += k; p += k; n -= k;
        if (r->len >= 2 && r->len == 2u + r->buf[1]) { push(b, BT_H4_EVT, r->buf, r->len); r->len = 0; }
    }
}

/* ACL data: a 4-byte header, the last two the data's length */
static void feed_acl(struct btdev *b, struct reasm *r, const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t need = r->len < 4 ? 4 - r->len : 4u + get_le16(r->buf + 2) - r->len;
        uint32_t k = n < need ? n : need;
        memcpy(r->buf + r->len, p, k);
        r->len += k; p += k; n -= k;
        if (r->len < 4) continue;
        uint32_t want = 4u + get_le16(r->buf + 2);
        if (want > BT_ACLMAX) { b->errors++; r->len = 0; return; }   /* nonsense: drop the rest of this transfer */
        if (r->len == want) { push(b, BT_H4_ACL, r->buf, r->len); r->len = 0; }
    }
}

/* --------------------------------------------------------------------------- receiving */
static void arm(struct btdev *b, struct btpipe *pp, int i);

static void rx_cb(struct usb_xfer *x)
{
    struct btdev *b = x->ctx;
    struct btpipe *pp = x >= b->evp.x && x < b->evp.x + BT_NQ ? &b->evp : &b->aclp;
    int i = (int)(x - pp->x);
    pp->run[i] = 0;
    if (b->gone || b->d->gone || x->status == -ENODEV || x->status == -ECANCELED) return;
    if (x->status) {
        b->errors++;
        b->in->want_service = 1;
        usb_service_kick();
        return;
    }
    b->fails = 0;
    if (pp == &b->evp) feed_evt(b, &b->rev, pp->buf[i], x->actual);
    else if (b->mode & BTCTL_M_BULKEVT) feed_evt(b, &b->rbev, pp->buf[i], x->actual);
    else feed_acl(b, &b->racl, pp->buf[i], x->actual);
    arm(b, pp, i);
}

static void arm(struct btdev *b, struct btpipe *pp, int i)
{
    if (pp->run[i] || b->gone || b->d->gone || pp->ep->halted || b->fails > BT_FAILS) return;
    memset(&pp->x[i], 0, sizeof pp->x[i]);
    pp->x[i].cb = rx_cb;
    pp->x[i].ctx = b;
    if (usb_submit(&pp->x[i], pp->ep, 0, 0, pp->buf[i], pp->blen) == 0) pp->run[i] = 1;
    else { b->in->want_service = 1; usb_service_kick(); }
}

static void stop_pipe(struct btpipe *pp)
{
    for (int i = 0; i < BT_NQ; i++) pp->x[i].cb = 0;
    for (int i = 0; i < BT_NQ; i++)
        if (pp->run[i]) { xhci_abort_xfer(&pp->x[i]); pp->run[i] = 0; }
}

/* the usb task: an IN endpoint failed or a transfer could not be queued */
static void bt_service(struct usb_dev *d, struct usb_intf *in)
{
    struct btdev *b = in->priv;
    if (!b || b->gone || d->gone) return;
    struct btpipe *pipes[2] = { &b->evp, &b->aclp };
    for (int k = 0; k < 2; k++) {
        struct btpipe *pp = pipes[k];
        int idle = 0;
        for (int i = 0; i < BT_NQ; i++) idle += !pp->run[i];
        if (!pp->ep->halted && !idle) continue;
        if (++b->fails > BT_FAILS) {
            if (b->fails == BT_FAILS + 1) klog(KLOG_WARN, "bt: hci%d endpoint %02x keeps failing: stopped", b->num, pp->ep->addr);
            return;
        }
        stop_pipe(pp);
        if (pp->ep->halted) usb_clear_halt(d, pp->ep);
        if (pp == &b->evp) b->rev.len = 0;
        else { b->racl.len = 0; b->rbev.len = 0; }
        usb_sleep(5);
        for (int i = 0; i < BT_NQ; i++) arm(b, pp, i);
    }
}

/* --------------------------------------------------------------------------- the node */
static void *bt_open(void *ctx, int flags, int *err)
{
    (void)flags;
    struct btdev *b = ctx;
    if (b->gone) { *err = -ENODEV; return 0; }
    if (b->open) { *err = -EBUSY; return 0; }
    b->open = 1;
    b->pid = proc_self();
    b->head = b->tail = 0;
    b->mode = 0;
    return b;
}

static void bt_close(void *ctx)
{
    struct btdev *b = ctx;
    b->open = 0;
    b->mode = 0;
    waitq_wake_all(&b->q);
}

static ssize_t bt_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct btdev *b = ctx;
    if (b->gone) return -ENODEV;
    if (b->head == b->tail) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int e = proc_block(&b->q, 250);
        if (e == -EINTR) return -EINTR;
        if (b->gone) return -ENODEV;
        if (b->head == b->tail) return -EAGAIN;
    }
    uint8_t *o = buf;
    size_t k = 0;
    while (b->head != b->tail) {
        uint32_t len = (uint32_t)b->ring[b->head % BT_RING] | (uint32_t)b->ring[(b->head + 1) % BT_RING] << 8;
        uint32_t take = len;
        if (k + len > n) {
            if (k) break;
            take = (uint32_t)n;                 /* longer than the whole buffer: cut */
        }
        for (uint32_t i = 0; i < take; i++) o[k + i] = b->ring[(b->head + 2 + i) % BT_RING];
        k += take;
        b->head += 2 + len;
    }
    return (ssize_t)k;
}

static ssize_t bt_bulk_out(struct btdev *b, const uint8_t *p, size_t n)
{
    if (n > BT_ACLMAX) return -EMSGSIZE;
    uint32_t got = 0;
    memcpy(b->tx, p, n);
    int r = usb_bulk(b->ao, b->tx, (uint32_t)n, &got, 2000);
    if (r == -EPIPE || b->ao->halted) { b->errors++; usb_clear_halt(b->d, b->ao); }
    return r < 0 ? r : (ssize_t)n;
}

static ssize_t bt_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct btdev *b = ctx;
    const uint8_t *p = buf;
    if (b->gone || b->d->gone) return -ENODEV;
    if (n < 1) return -EINVAL;
    if (b->txbusy) return -EBUSY;
    ssize_t r;
    b->txbusy = 1;
    if (p[0] == BT_H4_CMD) {
        if (n < 4 || n != 4u + p[3]) { b->txbusy = 0; return -EINVAL; }
        if ((b->mode & BTCTL_M_BULKCMD) && get_le16(p + 1) == 0xFC09) r = bt_bulk_out(b, p + 1, n - 1);
        else {
            int c = usb_control(b->d, 0x20, 0x00, 0, b->in->num, (void *)(p + 1), (uint16_t)(n - 1), 1000);
            r = c < 0 ? c : (ssize_t)(n - 1);
        }
        if (r >= 0) b->tx_cmds++;
    } else if (p[0] == BT_H4_ACL) {
        if (n < 5 || n != 5u + get_le16(p + 3)) { b->txbusy = 0; return -EINVAL; }
        r = bt_bulk_out(b, p + 1, n - 1);
        if (r >= 0) b->tx_acl++;
    } else {
        r = -EINVAL;
    }
    b->txbusy = 0;
    return r < 0 ? r : (ssize_t)n;
}

static int bt_poll(void *ctx)
{
    struct btdev *b = ctx;
    if (b->gone) return VFS_POLLHUP;
    return VFS_POLLOUT | (b->head != b->tail ? VFS_POLLIN : 0);
}

static int bt_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct btdev *b = ctx;
    if (req == VFS_IOC_MMAP) { ((struct vfs_mmap *)arg)->err = -ENXIO; return 0; }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (b->gone) return -ENODEV;
    if (li->req == BTCTL_INFO) {
        struct btctl_info o;
        memset(&o, 0, sizeof o);
        o.vendor = b->vid;
        o.product = b->pid_;
        o.bus = (uint8_t)b->d->hc->bus;
        o.speed = b->d->speed;
        o.mode = b->mode;
        strlcpy(o.place, b->d->name, sizeof o.place);
        strlcpy(o.product_name, b->d->product, sizeof o.product_name);
        o.rx_events = b->rx_events; o.rx_acl = b->rx_acl; o.tx_cmds = b->tx_cmds; o.tx_acl = b->tx_acl;
        o.dropped = b->dropped; o.errors = b->errors;
        return ucopy_out(li->mm, li->arg, &o, sizeof o, 1) ? -EFAULT : 0;
    }
    if (li->req == BTCTL_MODE) {
        uint8_t m = (uint8_t)(li->arg & (BTCTL_M_BULKEVT | BTCTL_M_BULKCMD));
        if ((m ^ b->mode) & BTCTL_M_BULKEVT) { b->racl.len = 0; b->rbev.len = 0; }
        b->mode = m;
        return 0;
    }
    return -ENOTTY;
}

static const struct vfs_node_ops bt_ops = { .read = bt_read, .write = bt_write, .ioctl = bt_ioctl, .poll = bt_poll,
                                            .close = bt_close, .open_priv = bt_open };

/* --------------------------------------------------------------------------- the driver */
static void free_bufs(struct btdev *b)
{
    for (int i = 0; i < BT_NQ; i++) {
        if (b->evp.buf[i]) usb_dmafree(b->evp.buf[i], b->evp.blen);
        if (b->aclp.buf[i]) usb_dmafree(b->aclp.buf[i], b->aclp.blen);
        b->evp.buf[i] = b->aclp.buf[i] = 0;
    }
    if (b->tx) usb_dmafree(b->tx, BT_ACLMAX + 4);
    b->tx = 0;
}

static int num_taken(int n)
{
    for (int s = 0; s < BT_SLOTS; s++)
        if (bts[s] && bts[s]->used && !bts[s]->gone && bts[s]->num == n) return 1;
    return 0;
}

static int bt_probe(struct usb_dev *d, struct usb_intf *in)
{
    if (in->cls != 0xE0 || in->sub != 0x01 || in->proto != 0x01) return -ENODEV;
    struct usb_ep *ev = usb_find_ep(d, in, 3, 1), *ai = usb_find_ep(d, in, 2, 1), *ao = usb_find_ep(d, in, 2, 0);
    if (!ev || !ai || !ao || !ev->mps || !ai->mps || !ao->mps) return -ENODEV;   /* the SCO interface, say */
    int s = 0, n = 0;
    while (s < BT_SLOTS && bts[s] && (bts[s]->used || bts[s]->open)) s++;
    while (n < BTCTL_MAX && num_taken(n)) n++;
    if (s == BT_SLOTS || n == BTCTL_MAX) {
        klog(KLOG_WARN, "bt: %s %04x:%04x: no room (at most %d controllers)", d->name, get_le16(d->dd + 8), get_le16(d->dd + 10), BTCTL_MAX);
        return -ENOSPC;
    }
    struct btdev *b = bts[s];
    if (!b && !(b = bts[s] = kzalloc(sizeof *b))) return -ENOMEM;
    memset(b, 0, sizeof *b);
    b->used = 1;
    b->num = n;
    b->d = d; b->in = in;
    b->evp.ep = ev; b->aclp.ep = ai; b->ao = ao;
    b->evp.blen = ev->mps;
    b->aclp.blen = ai->mps;
    b->vid = get_le16(d->dd + 8);
    b->pid_ = get_le16(d->dd + 10);
    in->priv = b;
    int ok = (b->tx = usb_dma(BT_ACLMAX + 4)) != 0;
    for (int i = 0; ok && i < BT_NQ; i++)
        ok = (b->evp.buf[i] = usb_dma(b->evp.blen)) && (b->aclp.buf[i] = usb_dma(b->aclp.blen));
    if (!ok) { free_bufs(b); b->used = 0; in->priv = 0; return -ENOMEM; }
    if (usb_ep_open(d, in, ev) || usb_ep_open(d, in, ai) || usb_ep_open(d, in, ao) ||
        xhci_configure(d, 1u << ev->dci | 1u << ai->dci | 1u << ao->dci)) {
        free_bufs(b); b->used = 0; in->priv = 0;
        return -EIO;
    }
    ksnprintf(b->path, sizeof b->path, "/dev/hci%d", n);
#ifdef MODULE
    int r = vfs_synth_node_mod(b->path, S_IFCHR | 0600, (245u << 8) | (uint32_t)n, &bt_ops, b, bt_self);
#else
    int r = vfs_synth_node(b->path, S_IFCHR | 0600, (245u << 8) | (uint32_t)n, &bt_ops, b);
#endif
    if (r) klog(KLOG_WARN, "bt: %s: cannot make it: %s", b->path, kstrerror(r));
    for (int i = 0; i < BT_NQ; i++) { arm(b, &b->evp, i); arm(b, &b->aclp, i); }
    klog(KLOG_INFO, "bt: hci%d %04x:%04x \"%s\" on USB %s %s, interface %u (events %02x, ACL %02x/%02x)", n, b->vid, b->pid_,
         d->product, d->name, usb_speed_name(d->speed), in->num, ev->addr, ai->addr, ao->addr);
    return 0;
}

/* unplugged, or the add-on goes: stop the transfers; an open file keeps the slot until it closes */
static void bt_detach(struct usb_dev *d, struct usb_intf *in)
{
    struct btdev *b = in->priv;
    if (!b || b->gone) return;
    if (!d->gone) { stop_pipe(&b->evp); stop_pipe(&b->aclp); }
    b->gone = 1;
    vfs_synth_remove(b->path);
    waitq_wake_all(&b->q);
    klog(KLOG_INFO, "bt: hci%d unplugged", b->num);
}

static void bt_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct btdev *b = in->priv;
    if (!b) return;
    free_bufs(b);
    b->used = 0;                /* the slot is free again once its file (if any) closes */
    in->priv = 0;
}

static const struct usb_driver bt_usb = { "btusb", bt_probe, bt_detach, bt_release, bt_service };

/* --------------------------------------------------------------------------- status: /proc/btusb */
#ifdef MODULE
#include "ptext.h"
static void bt_text(struct ptext *t)
{
    for (int s = 0; s < BT_SLOTS; s++) {
        struct btdev *b = bts[s];
        if (!b || !b->used || b->gone) continue;
        ptext_printf(t, "hci%d %04x:%04x usb %s %s open %s mode %u\n", b->num, b->vid, b->pid_, b->d->name,
                     usb_speed_name(b->d->speed), b->open ? "yes" : "no", b->mode);
        ptext_printf(t, "hci%d events %u acl_in %u commands %u acl_out %u dropped %u errors %u\n", b->num, b->rx_events,
                     b->rx_acl, b->tx_cmds, b->tx_acl, b->dropped, b->errors);
    }
}
static struct ptext_file bt_file = { "/proc/btusb", bt_text, 0, 0, 0 };

static int bt_init(struct module *self)
{
    bt_self = self;
    ptext_add(&bt_file, self);
    usb_add_driver_mod(&bt_usb, self);        /* controllers already on the bus are probed now */
    return 0;
}

static void bt_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    usb_del_driver(&bt_usb);                  /* every controller: bt_detach, bt_release */
    for (int s = 0; s < BT_SLOTS; s++) { kmfree(bts[s]); bts[s] = 0; }
}

MOD_INFO_BEGIN("btusb", "1.0", "Bluetooth controllers on USB (HCI transport for dvbt)")
    .depends = "usbcore",
    .nusb = 1,
    .usb = { { MOD_ANY_ID, MOD_ANY_ID, 0xE0, 0x01, 0 } },     /* wireless controller / RF: Bluetooth */
    .init = bt_init,
    .exit = bt_exit,
MOD_INFO_END
#endif
