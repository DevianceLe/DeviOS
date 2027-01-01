/* usb.c -- the USB core.  usb_init, the kloop poller, waits with
 * timeouts, control and bulk transfers, enumeration (descriptors, strings,
 * SET_CONFIGURATION, driver binding), hubs (USB 2 and SuperSpeed), hot-plug
 * (attach, detach, freeing everything once nobody uses the device) and the
 * lsusb command.
 *
 * Who runs what: the poller ("usb", every main-loop pass) drains every
 * controller's event ring, which completes transfers and notes port
 * changes.  Anything that blocks -- port resets, enumeration, hub ports,
 * detach, endpoint recovery -- runs in the "usb" task, which the poller
 * starts when there is such work and which ends when there is none.
 *
 * bootsettle: the first pass is quick.  The ports something is plugged into are debounced together (100 ms for all of
 * them, from when each was seen), then reset and addressed one at a time; a hub's power-on wait no longer holds the
 * task up (its ports are looked at once it is over, while other ports go on).  "The ports waiting for their turn"
 * below.  /proc/usbcore says whether the first pass is over (bootsettle.h: dv-session waits for it before the desktop).
 *
 * Log markers: "usb: <bus>-<port> <vid:pid> \"<product>\" <speed> class <c>",
 * "usb: <bus>-<port> disconnected", "usb: init done ...". */
#include "usb.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "proc.h"
#include "modcmd.h"
#include "module.h"
#include "drvmod.h"         /* HID, sticks and webcams are modules */
#include "bootsettle.h"     /* BS_USB */

struct usb_dev *usb_devs;
static int enum_running, usb_kick, init_logged;
static uint64_t init_t0;
static int usb_ndev;            /* devices enumerated (alive) */
static uint32_t usb_first_ms;   /* bootsettle: how long the first pass took (with init_logged) */

#define FOUR_G 0x100000000ull

/* ------------------------------------------------------------ DMA memory */
void *usb_dma(size_t n)
{
    size_t al = 64;
    while (al < n && al < 4096) al <<= 1;      /* rings never cross 64 KiB */
    return dma_alloc(n, al);
}
void usb_dmafree(void *p, size_t n) { if (p) dma_free(p, n); }

/* ----------------------------------------------------------------- waits */
void usb_poll_all(void)
{
    static int in_poll;
    if (in_poll) return;
    in_poll = 1;
    for (int i = 0; i < xhci_nctl; i++) xhci_poll(xhci_ctl[i]);
    in_poll = 0;
}

static void usb_yield(void)
{
    if (task_in_main()) __asm__ volatile ("pause");
    else task_yield();
}

void usb_sleep(uint32_t ms)
{
    if (task_in_main()) {
        uint64_t end = clock_ms() + ms;
        while (clock_ms() < end) usb_poll_all();
    } else {
        task_sleep_ms(ms);
    }
}

int usb_wait(struct usb_xfer *x, uint32_t ms)
{
    uint64_t t0 = clock_ms();
    struct usb_dev *d = x->ep->dev;
    while (!x->done) {
        usb_poll_all();
        if (x->done) break;
        if (clock_ms() - t0 >= ms || d->hc->dead) {
            xhci_abort_xfer(x);
            return x->status = d->hc->dead ? -ENODEV : -ETIMEDOUT;
        }
        usb_yield();
    }
    return x->status;
}

void usb_service_kick(void) { usb_kick = 1; }

void usb_mark_root_pending(struct xhci *hc, int port)
{
    hc->port_pending |= 1ull << (port - 1);
    usb_kick = 1;
}

/* ------------------------------------------------------------- transfers */
int usb_control(struct usb_dev *d, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                void *buf, uint16_t len, uint32_t ms)
{
    if (d->gone) return -ENODEV;
    uint8_t setup[8] = { rt, req, (uint8_t)val, (uint8_t)(val >> 8), (uint8_t)idx, (uint8_t)(idx >> 8),
                         (uint8_t)len, (uint8_t)(len >> 8) };
    uint8_t *b = 0;
    if (len) {
        b = usb_dma(len);
        if (!b) return -ENOMEM;
        if (!(rt & 0x80)) memcpy(b, buf, len);
    }
    struct usb_xfer x;
    memset(&x, 0, sizeof x);
    d->busy++;
    int r = usb_submit(&x, &d->ep[1], 1, setup, b, len);
    if (!r) r = usb_wait(&x, ms);
    if ((r == -EPIPE || d->ep[1].halted) && !d->gone) xhci_ep_recover(&d->ep[1]);
    if (!r && (rt & 0x80) && x.actual) memcpy(buf, b, x.actual);
    usb_dmafree(b, len);
    d->busy--;
    return r < 0 ? r : (int)x.actual;
}

int usb_bulk(struct usb_ep *ep, void *buf, uint32_t len, uint32_t *actual, uint32_t ms)
{
    struct usb_dev *d = ep->dev;
    void *b = buf;
    int bounce = len && !d->hc->ac64 && (uint64_t)(uintptr_t)buf + len > FOUR_G;
    if (actual) *actual = 0;
    if (d->gone) return -ENODEV;
    if (bounce) {
        b = usb_dma(len);
        if (!b) return -ENOMEM;
        if (!(ep->addr & 0x80)) memcpy(b, buf, len);
    }
    struct usb_xfer x;
    memset(&x, 0, sizeof x);
    d->busy++;
    int r = usb_submit(&x, ep, 0, 0, b, len);
    if (!r) r = usb_wait(&x, ms);
    if (actual) *actual = x.actual;
    if (bounce) {
        if (!r && (ep->addr & 0x80)) memcpy(buf, b, x.actual);
        usb_dmafree(b, len);
    }
    d->busy--;
    return r;
}

int usb_clear_halt(struct usb_dev *d, struct usb_ep *ep)
{
    int r = xhci_ep_recover(ep);
    if (r) return r;
    r = usb_control(d, 0x02, USB_REQ_CLEAR_FEATURE, 0, ep->addr, 0, 0, 1000);
    return r < 0 ? r : 0;
}

/* ------------------------------------------------------------- endpoints */
struct usb_ep *usb_find_ep(struct usb_dev *d, struct usb_intf *in, int type, int dir_in)
{
    const uint8_t *p = in->desc, *end = in->desc + in->desc_len;
    for (p += p[0]; p + 2 <= end && p[0] >= 2; p += p[0]) {
        if (p[1] != USB_DT_ENDPOINT || p[0] < 7) continue;
        if ((p[3] & 3) != type || !!(p[2] & 0x80) != !!dir_in) continue;
        int num = p[2] & 15;
        if (!num) continue;
        int dci = num * 2 + (dir_in ? 1 : 0);
        struct usb_ep *ep = &d->ep[dci];
        uint16_t w = get_le16(p + 4);
        ep->addr = p[2];
        ep->type = (uint8_t)type;
        ep->dci = (uint8_t)dci;
        ep->mps = w & 0x7FF;
        ep->burst = 0;
        ep->esit = 0;
        int bi = p[6];
        if (d->speed >= USB_SPEED_SS) {
            const uint8_t *c = p + p[0];
            if (c + 6 <= end && c[1] == USB_DT_SS_EP_COMP) {
                ep->burst = c[2];
                ep->esit = get_le16(c + 4);
            }
        } else if (d->speed == USB_SPEED_HS && (type == 1 || type == 3)) {
            ep->burst = (w >> 11) & 3;
        }
        if (type == 1 || type == 3) {
            ep->interval = usb_ep_interval(d->speed, type, bi);         /* xhci_ctx.h */
            if (d->speed < USB_SPEED_SS) ep->esit = usb_ep_esit(d->speed, w);
            else if (!ep->esit) ep->esit = (uint16_t)(ep->mps * (ep->burst + 1));
        } else {
            ep->interval = 0;
            ep->esit = 0;
        }
        return ep;
    }
    return 0;
}

int usb_ep_open(struct usb_dev *d, struct usb_intf *in, struct usb_ep *ep)
{
    (void)d; (void)in;
    return xhci_ep_init(ep);
}

const char *usb_speed_name(int s)
{
    switch (s) {
    case USB_SPEED_LS: return "low-speed";
    case USB_SPEED_FS: return "full-speed";
    case USB_SPEED_HS: return "high-speed";
    case USB_SPEED_SS: return "super-speed";
    case USB_SPEED_SSP: return "super-speed-plus";
    default: return "unknown-speed";
    }
}
static const char *speed_mbps(int s)
{
    switch (s) {
    case USB_SPEED_LS: return "1.5M";
    case USB_SPEED_FS: return "12M";
    case USB_SPEED_HS: return "480M";
    case USB_SPEED_SS: return "5000M";
    case USB_SPEED_SSP: return "10000M";
    default: return "?";
    }
}

/* ------------------------------------------------------------ enumeration */
static void get_string(struct usb_dev *d, int idx, uint16_t lang, char *out, int cap)
{
    uint8_t b[256];
    out[0] = 0;
    if (!idx) return;
    int r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DT_STRING << 8 | idx), lang, b, 255, 1000);
    if (r < 4 || b[1] != USB_DT_STRING) return;
    int n = (b[0] < r ? b[0] : r);
    int k = 0;
    for (int i = 2; i + 1 < n && k < cap - 1; i += 2) {
        uint16_t c = (uint16_t)(b[i] | b[i + 1] << 8);
        out[k++] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
}

static struct usb_dev *dev_new(struct xhci *hc, struct usb_dev *parent, int port, int speed)
{
    struct usb_dev *d = kzalloc(sizeof *d);
    if (!d) return 0;
    d->hc = hc;
    d->parent = parent;
    usb_dev_place(d, parent, port, speed);          /* route, root port, TT (xhci_ctx.h) */
    if (!parent) ksnprintf(d->name, sizeof d->name, "%d-%d", hc->bus, port);
    else ksnprintf(d->name, sizeof d->name, "%s.%d", parent->name, port);
    for (int i = 0; i < 32; i++) d->ep[i].dev = d;
    d->next = usb_devs;
    usb_devs = d;
    return d;
}

static void parse_interfaces(struct usb_dev *d)
{
    const uint8_t *p = d->config, *end = d->config + d->config_len;
    struct usb_intf *cur = 0;
    d->nintf = 0;
    for (; p + 2 <= end && p[0] >= 2; p += p[0]) {
        if (p[1] == USB_DT_INTERFACE && p[0] >= 9) {
            if (cur) cur->desc_len = (uint16_t)(p - cur->desc);
            cur = 0;
            if (p[3] != 0 || d->nintf >= USB_MAX_INTF) continue;     /* alternate settings: not used */
            cur = &d->intf[d->nintf++];
            cur->num = p[2]; cur->alt = p[3]; cur->nep = p[4];
            cur->cls = p[5]; cur->sub = p[6]; cur->proto = p[7];
            cur->desc = p;
        }
    }
    if (cur) cur->desc_len = (uint16_t)(end - cur->desc);
}

/* the hub driver is the only built-in one; HID (usb-hid), sticks (usb-storage) and
 * webcams (uvcvideo) are modules that register below (drvmod.h) */
static const struct usb_driver *const drivers[] = { &usb_hub_driver };

/* Drivers a module registers at load time (usb_add_driver): matched after the
 * built-ins, so a USB NIC whose module loaded before enumeration still finds
 * its device, and interfaces already on the bus that no built-in claimed are
 * probed the moment a module registers. */
#define USB_REG_MAX 8
static const struct usb_driver *registered[USB_REG_MAX];
static struct module *reg_owner[USB_REG_MAX];
static int n_registered;

static void probe_intfs(struct usb_dev *d)
{
    for (int i = 0; i < d->nintf; i++) {
        struct usb_intf *in = &d->intf[i];
        for (size_t k = 0; k < KARRAY_SIZE(drivers) + n_registered && !in->drv && !d->gone; k++) {
            const struct usb_driver *dv = k < KARRAY_SIZE(drivers)
                ? drivers[k] : registered[k - KARRAY_SIZE(drivers)];
            int pr = dv->probe(d, in);
            if (pr == 0) { in->drv = dv; continue; }
            if (in->priv && dv->release) dv->release(d, in);
            in->priv = 0;
            if (pr != -ENODEV)
                klog(KLOG_WARN, "usb: %s interface %u: %s: %s", d->name, in->num, dv->name, kstrerror(pr));
        }
    }
}

static void usb_mod_gone(struct module *m, int handover);

void usb_add_driver(const struct usb_driver *drv) { usb_add_driver_mod(drv, 0); }

void usb_add_driver_mod(const struct usb_driver *drv, struct module *owner)
{
    static int hooked;
    if (owner && !hooked) hooked = mod_on_gone(usb_mod_gone) == 0;
    if (!drv || n_registered >= USB_REG_MAX) return;
    for (int i = 0; i < n_registered; i++) if (registered[i] == drv) return;
    reg_owner[n_registered] = owner;
    registered[n_registered++] = drv;
    klog(KLOG_INFO, "usb: %s driver registered for USB devices", drv->name);
    int n = 0;
    /* oldest device first (the list is newest first): after a reload the sticks get their names back */
    struct usb_dev *order[64];
    int nd = 0;
    for (struct usb_dev *d = usb_devs; d && nd < 64; d = d->next) order[nd++] = d;
    while (nd-- > 0) {
        struct usb_dev *d = order[nd];
        if (d->gone) continue;
        int k = 0;
        for (int i = 0; i < d->nintf; i++) if (!d->intf[i].drv) k++;
        n += k;
        if (k) probe_intfs(d);
    }
    if (n) klog(KLOG_INFO, "usb: %s re-checked %d interface%s already on the bus", drv->name, n, n == 1 ? "" : "s");
}

/* a driver leaves (its module's exit): every interface it has is let go while its code
 * is still there -- detach (stop: the device itself stays), then release (free) */
void usb_del_driver(const struct usb_driver *drv)
{
    int k = -1, n = 0;
    for (int i = 0; i < n_registered; i++) if (registered[i] == drv) k = i;
    if (k < 0) return;
    for (int i = k; i < n_registered - 1; i++) registered[i] = registered[i + 1], reg_owner[i] = reg_owner[i + 1];
    n_registered--;
    for (struct usb_dev *d = usb_devs; d; d = d->next)
        for (int i = 0; i < d->nintf; i++) {
            struct usb_intf *in = &d->intf[i];
            if (in->drv != drv) continue;
            if (!d->gone && drv->detach) drv->detach(d, in);
            if (drv->release) drv->release(d, in);
            in->drv = 0;
            in->priv = 0;
            in->want_service = 0;
            n++;
        }
    klog(KLOG_INFO, "usb: %s driver gone (%d interface%s let go)", drv->name, n, n == 1 ? "" : "s");
}

/* a module went without usb_del_driver (it crashed): its callbacks must never run again.
 * Every transfer and stream on the devices it drove is cancelled with no callback, and its
 * interfaces are dropped (their memory stays: only its code knew it). */
static void usb_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int k = 0; k < n_registered;) {
        if (reg_owner[k] != m) { k++; continue; }
        const struct usb_driver *drv = registered[k];
        for (int i = k; i < n_registered - 1; i++) registered[i] = registered[i + 1], reg_owner[i] = reg_owner[i + 1];
        n_registered--;
        for (struct usb_dev *d = usb_devs; d; d = d->next) {
            int mine = 0;
            for (int i = 0; i < d->nintf; i++)
                if (d->intf[i].drv == drv) { d->intf[i].drv = 0; d->intf[i].priv = 0; d->intf[i].want_service = 0; mine = 1; }
            if (!mine) continue;
            for (int e = 2; e < 32; e++) {
                struct usb_ep *ep = &d->ep[e];
                if (ep->iso && !d->gone) usb_iso_stop(ep);
                xhci_ep_orphan(ep, !d->gone);
            }
            xhci_ep_orphan(&d->ep[1], 0);
            klog(KLOG_WARN, "usb: %s: its driver %s went away without letting go; its transfers are cancelled",
                 d->name, drv->name);
        }
    }
}

static void usb_detach(struct usb_dev *d, int log);

/* ------------------------------------------------------------ usb-address: Linux's way of addressing a device
 * Linux's hub_port_connect and hub_port_init (drivers/usb/core/hub.c) try a device that was plugged in 4 times, every
 * try after a port reset and 50 ms of reset recovery (TRSTRCY 10 ms and 40 more), in two ways ("schemes"):
 *   - the new scheme (Windows' order; the first two tries, never SuperSpeed): Address Device with BSR=1 sets the slot
 *     up and sends nothing; GET_DESCRIPTOR(64) at address 0 gives bMaxPacketSize0; the port is reset again; then
 *     SET_ADDRESS (Address Device, BSR=0);
 *   - the old scheme (the last two tries): SET_ADDRESS first (a second time 200 ms later), 10 ms, GET_DESCRIPTOR(8).
 * A failed try disables the port (the device loses whatever address it got), halfway through the port's power is
 * switched off and on, and the next try resets it again. "Address Device failed: transaction error" at every try,
 * every boot). Here the first try is the way of before (every device that enumerated still does it the same way); a
 * failed one switches a USB 2 root port off, so the next try resets it, with 50 ms of recovery; tries 2 and 3 are the
 * new scheme, try 4 the old one again.  The tries take turns with the other waiting ports (100 ms apart,
 * cand_attach), so a device that never answers holds no other device up; after the 4th the port's backoff (bo_failed)
 * goes on as before. No power cycle.  usb_attach is one try. */
#define ENUM_TRIES 4
int  xhci_dev_address(struct usb_dev *d, int bsr);     /* xhci.c: 0, -errno, -(1000 + completion code) */
void xhci_port_disable(struct xhci *hc, int port);

static int addr_err(int r) { return r <= -1000 ? -EIO : r; }
static const char *addr_str(int r) { return r <= -1000 ? xhci_cc_name(-r - 1000) : kstrerror(r); }

/* GET_DESCRIPTOR(DEVICE, len) at the device's address (0 before SET_ADDRESS): bMaxPacketSize0 (9 for SuperSpeed's
 * exponent) or -errno; tried 3 times as Linux's get_bMaxPacketSize0, which takes only a device descriptor's type
 * and a valid size (a timeout ends it at once, as Linux's first read of a high-speed device) */
static int get_mps0(struct usb_dev *d, uint8_t *b, uint16_t len)
{
    int r = -EIO;
    for (int i = 0; i < 3; i++) {
        b[1] = b[7] = 0;
        r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, b, len, 1000);
        if (r == -ENODEV || r == -ETIMEDOUT) return r;      /* a device that does not answer is not asked 3 s long */
        if (r >= 8 && b[1] == USB_DT_DEVICE && (b[7] == 8 || b[7] == 16 || b[7] == 32 || b[7] == 64 || b[7] == 9))
            return b[7];
        if (r >= 0) r = -EPROTO;
    }
    return r;
}

/* GET_DESCRIPTOR as Linux's usb_get_descriptor: up to 3 times when it fails (not after a timeout), and only the
 * descriptor of the type asked for */
static int get_desc(struct usb_dev *d, int type, void *buf, uint16_t len)
{
    int r = -EIO;
    for (int i = 0; i < 3; i++) {
        memset(buf, 0, len);
        r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, (uint16_t)(type << 8), 0, buf, len, 1000);
        if (r == -ENODEV || r == -ETIMEDOUT) return r;
        if (r <= 0) continue;
        if (r > 1 && ((uint8_t *)buf)[1] != type) { r = -ENODATA; continue; }
        return r;
    }
    return r;
}

static int hub_port_reset(struct usb_dev *h, int port, int *speed);

/* the port of d reset again (the new scheme's second reset), 50 ms of recovery; -EIO when its speed changed */
static int port_reset_again(struct usb_dev *d)
{
    int speed = d->speed, r;
    if (d->parent) r = hub_port_reset(d->parent, d->port, &speed);
    else {
        r = xhci_port_reset(d->hc, d->port, 0);
        if (!r) speed = (int)(xhci_portsc(d->hc, d->port) >> 10) & 15;
    }
    if (r) return r;
    usb_sleep(50);
    return speed == d->speed ? 0 : -EIO;
}

static int usb_attach(struct xhci *hc, struct usb_dev *parent, int port, int speed, int tryn)
{
    struct usb_dev *d = dev_new(hc, parent, port, speed);
    if (!d) return -ENOMEM;
    if (!parent) hc->port_dev[port - 1] = d;
    else parent->child[port] = d;
    uint8_t b[64];
    int newscheme = speed < USB_SPEED_SS && (tryn == 1 || tryn == 2), mps0 = -EIO, r;
    const char *what = "address";
    /* ep0's first guess: the first try's as before; then Linux's, 64 for full speed too (the 64-byte read takes any
     * bMaxPacketSize0) */
    d->ep[1].mps = speed >= USB_SPEED_SS ? 512 : speed == USB_SPEED_HS || (tryn && speed != USB_SPEED_LS) ? 64 : 8;
    if (newscheme) {
        r = xhci_dev_address(d, 1);
        if (r) { what = "address (the slot, BSR=1)"; goto fail; }
        what = "device descriptor at address 0";
        for (int i = 0; i < 2; i++) {
            if (i) usb_sleep(100);
            mps0 = get_mps0(d, b, 64);
            if (mps0 == -ENODEV) { r = mps0; goto fail; }
            r = port_reset_again(d);
            if (r) { what = "second port reset"; goto fail; }
            if (mps0 > 0) break;
        }
        if (mps0 < 0) { r = mps0; goto fail; }
        what = "address";
    }
    for (int i = 0; i < 2; i++) {
        if (i) usb_sleep(200);
        r = xhci_dev_address(d, 0);
        if (!r || r == -ENODEV) break;
    }
    if (r) goto fail;
    usb_sleep(10);                              /* SET_ADDRESS settles */
    if (!newscheme) {
        what = "device descriptor";
        mps0 = get_mps0(d, b, 8);
        if (mps0 < 0 && mps0 != -ENODEV) { usb_sleep(100); mps0 = get_mps0(d, b, 8); }
        if (mps0 < 0) { r = mps0; goto fail; }
    }
    what = "device descriptor";
    mps0 = speed >= USB_SPEED_SS ? 1 << (mps0 & 15) : mps0;
    if (mps0 >= 8 && mps0 != d->ep[1].mps && (r = xhci_set_mps0(d, mps0))) goto fail;
    r = get_desc(d, USB_DT_DEVICE, d->dd, 18);
    if (r < 18) goto fail;
    what = "configuration";
    r = get_desc(d, USB_DT_CONFIG, b, 9);
    if (r < 9) goto fail;
    uint16_t total = get_le16(b + 2);
    if (total > 4096) total = 4096;
    if (total < 9) { r = -EIO; goto fail; }
    d->config = kmalloc(total);
    if (!d->config) { r = -ENOMEM; goto fail; }
    r = get_desc(d, USB_DT_CONFIG, d->config, total);
    if (r < 9) goto fail;
    d->config_len = (uint16_t)r;
    d->config_value = b[5];
    uint16_t lang = 0x0409;
    if (d->dd[14] || d->dd[15] || d->dd[16]) {
        uint8_t l[4];
        if (usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_STRING << 8, 0, l, 4, 1000) >= 4) lang = get_le16(l + 2);
        get_string(d, d->dd[14], lang, d->mfr, sizeof d->mfr);
        get_string(d, d->dd[15], lang, d->product, sizeof d->product);
        get_string(d, d->dd[16], lang, d->serial, sizeof d->serial);
    }
    r = usb_control(d, 0x00, USB_REQ_SET_CONFIGURATION, d->config_value, 0, 0, 0, 1000);
    if (r < 0) goto fail;
    parse_interfaces(d);
    d->devnum = (uint8_t)(++hc->ndevnum + 1);
    usb_ndev++;
    char tt[40] = "";
    if (d->tt_slot) ksnprintf(tt, sizeof tt, ", slot %u, TT of slot %u port %u%s", d->slot, d->tt_slot, d->tt_port,
                              d->mtt ? " (MTT)" : "");
    klog(KLOG_INFO, "usb: %s %04x:%04x \"%s\" %s class %u, configuration %u of %u%s", d->name, get_le16(d->dd + 8),
         get_le16(d->dd + 10), d->product[0] ? d->product : "", usb_speed_name(speed),
         d->dd[4] ? d->dd[4] : d->nintf ? d->intf[0].cls : 0, d->config_value, d->dd[17], tt);
    probe_intfs(d);
    /* No built-in driver claimed any interface: ask the module autoload to
     * pull in a module whose USB ID table matches this device (rtl81xx for
     * the test laptop's USB RTL8152, for example). */
    {
        /* any interface left over (HID, sticks and webcams are modules), by its class */
        uint8_t cls[USB_MAX_INTF];
        int nfree = 0;
        for (int i = 0; i < d->nintf; i++) if (!d->intf[i].drv) cls[nfree++] = d->intf[i].cls;
        if (nfree)
            mod_check_usb_intf(get_le16(d->dd + 8), get_le16(d->dd + 10), cls, nfree);
    }
    return 0;
fail:
    klog(KLOG_WARN, "usb: %s try %d of %d (%s scheme) failed at the %s (%s)", d->name, tryn + 1, ENUM_TRIES,
         speed >= USB_SPEED_SS ? "SuperSpeed" : newscheme ? "Linux's new" : "Linux's old", what,
         r < 0 ? addr_str(r) : "too short");
    usb_detach(d, 0);
    return r < 0 ? addr_err(r) : -EIO;
}

/* The device is gone (or failed): children first, then cancel its
 * transfers, tell its drivers, disable the slot.  The memory goes in
 * usb_reap once nobody is in a call on it. */
static void cand_drop_hub(struct usb_dev *hub);
static void hub_pwr_drop(struct usb_dev *hub);

static void usb_detach(struct usb_dev *d, int log)
{
    if (d->gone) return;
    cand_drop_hub(d);                       /* bootsettle: its ports wait no more */
    hub_pwr_drop(d);
    for (int p = 1; p <= USB_HUB_MAX_PORTS; p++)
        if (d->child[p]) usb_detach(d->child[p], log);
    d->gone = 1;
    if (log && d->devnum) klog(KLOG_INFO, "usb: %s disconnected", d->name);
    if (d->devnum) usb_ndev--;
    xhci_cancel_dev(d, -ENODEV);
    for (int i = 0; i < d->nintf; i++)
        if (d->intf[i].drv && d->intf[i].drv->detach) d->intf[i].drv->detach(d, &d->intf[i]);
    xhci_dev_disable(d);
    if (!d->parent) { if (d->hc->port_dev[d->port - 1] == d) d->hc->port_dev[d->port - 1] = 0; }
    else if (d->parent->child[d->port] == d) d->parent->child[d->port] = 0;
}

static void usb_reap(void)
{
    for (struct usb_dev **pp = &usb_devs; *pp; ) {
        struct usb_dev *d = *pp;
        if (!d->gone || d->busy) { pp = &d->next; continue; }
        *pp = d->next;
        for (int i = 0; i < d->nintf; i++)
            if (d->intf[i].drv && d->intf[i].drv->release) d->intf[i].drv->release(d, &d->intf[i]);
        xhci_dev_free(d);
        kmfree(d->config);
        kmfree(d);
        struct heap_stats hs;
        heap_stats(&hs);
        klog(KLOG_DEBUG, "usb: device freed, heap %llu bytes in use, %llu reserved", (unsigned long long)hs.used_bytes,
             (unsigned long long)hs.total_bytes);
    }
}

/* A root port whose device never enumerates (the test PC's 1-9: "Address Device failed" at every rescan, every minute for hours):
 * after 3 failed tries it waits a minute, then 5, then it is left alone until something is plugged in again (a connect change).  One
 * line for each step, naming only the port. */
static struct port_bo { uint8_t fails, step; uint64_t next; } port_bo[XHCI_MAX][XHCI_MAX_PORTS];
static struct port_bo *bo_of(struct xhci *hc, int port)
{
    return hc->bus >= 1 && hc->bus <= XHCI_MAX && port >= 1 && port <= XHCI_MAX_PORTS ? &port_bo[hc->bus - 1][port - 1] : 0;
}
static void bo_failed(struct xhci *hc, int port, struct port_bo *b)
{
    if (!b || (++b->fails < 3 && !b->step)) return;
    b->fails = 0;
    if (++b->step < 3) {
        b->next = clock_ms() + (b->step == 1 ? 60000 : 300000);
        klog(KLOG_WARN, "usb: %d-%d: the device there did not enumerate %s; the next try in %s", hc->bus, port,
             b->step == 1 ? "3 times" : "again", b->step == 1 ? "a minute" : "5 minutes");
    } else klog(KLOG_WARN, "usb: %d-%d: the device there did not enumerate in 5 tries; the port is left alone until something is "
                "plugged in again", hc->bus, port);
}

/* ------------------------------------------------------------ bootsettle: the ports waiting for their turn
 * Something is plugged into a port (a root port or a hub's): it is debounced for 100 ms from when it was seen, every such
 * port at the same time (it was one port after the other, 100 ms each, and a hub's power-on wait held the task too:
 * xHCI allows one device at address 0 at a time (Linux's address0_mutex for the same reason), and a USB 2 root port's
 * reset is 50 ms by itself.  A USB 3 root port needs no debounce: it goes first.  Between two devices the task looks at
 * new changes and at the hubs whose ports have their power, so their debounce runs while other devices are set up.
 * The table is new data beside the structs of before (usb.h, struct hub keep their form: a live patch can bring it). */
#define USB_DEBOUNCE_MS 100
#define CAND_MAX 64
struct usb_cand { struct xhci *hc; struct usb_dev *hub; uint8_t port, usb3; uint64_t at; };
static struct usb_cand usb_cand[CAND_MAX];
static int usb_ncand;

static int cand_find(struct xhci *hc, struct usb_dev *hub, int port)
{
    for (int i = 0; i < usb_ncand; i++)
        if (usb_cand[i].hc == hc && usb_cand[i].hub == hub && usb_cand[i].port == port) return i;
    return -1;
}
static void cand_del(int i)
{
    for (; i < usb_ncand - 1; i++) usb_cand[i] = usb_cand[i + 1];
    usb_ncand--;
}
static void cand_drop(struct xhci *hc, struct usb_dev *hub, int port)
{
    int i = cand_find(hc, hub, port);
    if (i >= 0) cand_del(i);
}
/* usb-address: how many tries a port has had (usb_attach's tryn); a side table, struct usb_cand keeps its form */
#define ETRY_MAX 16
static struct { struct xhci *hc; struct usb_dev *hub; uint8_t port, n; } etry[ETRY_MAX];
static int etry_get(struct xhci *hc, struct usb_dev *hub, int port)
{
    for (int i = 0; i < ETRY_MAX; i++)
        if (etry[i].hc == hc && etry[i].hub == hub && etry[i].port == port) return etry[i].n;
    return 0;
}
/* n 0: forget the port.  -ENOSPC when the table is full (then it has no more quick tries, as before) */
static int etry_set(struct xhci *hc, struct usb_dev *hub, int port, int n)
{
    for (int i = 0; i < ETRY_MAX; i++)
        if (etry[i].hc == hc && etry[i].hub == hub && etry[i].port == port) {
            if (n) etry[i].n = (uint8_t)n;
            else etry[i].hc = 0, etry[i].hub = 0, etry[i].port = 0, etry[i].n = 0;
            return 0;
        }
    if (!n) return 0;
    for (int i = 0; i < ETRY_MAX; i++)
        if (!etry[i].hc) { etry[i].hc = hc; etry[i].hub = hub; etry[i].port = (uint8_t)port; etry[i].n = (uint8_t)n; return 0; }
    return -ENOSPC;
}
static void cand_drop_hub(struct usb_dev *hub)
{
    for (int i = 0; i < usb_ncand;)
        if (usb_cand[i].hub == hub) cand_del(i);
        else i++;
    for (int i = 0; i < ETRY_MAX; i++) if (etry[i].hub == hub) etry[i].hc = 0, etry[i].hub = 0, etry[i].n = 0;
}
/* 0 it waits now (again: its debounce starts over), 1 it waited already, -ENOSPC */
static int cand_add(struct xhci *hc, struct usb_dev *hub, int port, int usb3, int again)
{
    uint64_t at = clock_ms() + (usb3 ? 0 : USB_DEBOUNCE_MS);
    int i = cand_find(hc, hub, port);
    if (i >= 0) {
        if (!again) return 1;
        usb_cand[i].at = at;
        return 0;
    }
    if (usb_ncand >= CAND_MAX) return -ENOSPC;
    usb_cand[usb_ncand++] = (struct usb_cand){ hc, hub, (uint8_t)port, (uint8_t)usb3, at };
    return 0;
}
/* the port whose debounce ended first, -1 none yet; *next: the earliest time one ends (unchanged when none waits) */
static int cand_due(uint64_t now, uint64_t *next)
{
    int k = -1;
    for (int i = 0; i < usb_ncand;) {
        struct usb_cand *c = &usb_cand[i];
        if (c->hc->dead || (c->hub && c->hub->gone)) { cand_del(i); continue; }
        if (c->at <= now) { if (k < 0 || c->at < usb_cand[k].at) k = i; }
        else if (!*next || c->at < *next) *next = c->at;
        i++;
    }
    return k;
}

/* A hub's ports are looked at once their power is good (hub_probe): until then its service waits, the task does other
 * work.  A side table (struct hub keeps its form); full: hub_probe waits as before. */
#define HUBPWR_MAX 16
static struct { struct usb_dev *d; uint64_t at; } hub_pwr[HUBPWR_MAX];
static int hub_pwr_set(struct usb_dev *hub, uint64_t at)
{
    for (int i = 0; i < HUBPWR_MAX; i++)
        if (!hub_pwr[i].d || hub_pwr[i].d == hub) { hub_pwr[i].d = hub; hub_pwr[i].at = at; return 0; }
    return -ENOSPC;
}
static void hub_pwr_drop(struct usb_dev *hub)
{
    for (int i = 0; i < HUBPWR_MAX; i++) if (hub_pwr[i].d == hub) hub_pwr[i].d = 0;
}
/* 1: this interface is a hub whose ports have no good power yet (*next: when they will) */
static int hub_pwr_waits(struct usb_dev *hub, uint64_t now, uint64_t *next)
{
    for (int i = 0; i < HUBPWR_MAX; i++) {
        if (hub_pwr[i].d != hub) continue;
        if (now >= hub_pwr[i].at) { hub_pwr[i].d = 0; return 0; }
        if (!*next || hub_pwr[i].at < *next) *next = hub_pwr[i].at;
        return 1;
    }
    return 0;
}

static void root_port_look(struct xhci *hc, int port)
{
    uint32_t sc = xhci_portsc(hc, port);
    xhci_port_ack(hc, port);
    struct usb_dev *d = hc->port_dev[port - 1];
    int conn = sc & 1, again = !!(sc & (1u << 17));
    if (d && (!conn || again)) { usb_detach(d, 1); d = 0; }
    struct port_bo *b = bo_of(hc, port);
    if (b && (!conn || again)) memset(b, 0, sizeof *b);    /* unplugged, or plugged in again: from the start */
    if (!conn || again) etry_set(hc, 0, port, 0);
    if (!conn || d) { cand_drop(hc, 0, port); return; }
    if (b && (b->step >= 3 || (b->step && clock_ms() < b->next))) return;  /* backing off: a rescan came too early */
    int usb3 = hc->port_proto[port - 1] == 3;
    int r = cand_add(hc, 0, port, usb3, again);
    if (r == 1) return;
    if (r < 0) { klog(KLOG_WARN, "usb: %d-%d: more than %d ports wait at once: this one is left out until it is plugged in again", hc->bus, port, CAND_MAX); return; }
    klog(KLOG_INFO, "usb: %d-%d something is plugged in (USB %d port, PORTSC %08x, speed id %u%s)", hc->bus, port,
         usb3 ? 3 : 2, sc, (sc >> 10) & 15, sc & 2 ? ", enabled" : "");
}

/* its debounce is over: reset (unless enabled), address, enumerate.  0 also when it went meanwhile */
static int root_port_attach(struct xhci *hc, int port, int usb3, int tryn)
{
    uint32_t sc = xhci_portsc(hc, port);
    if (hc->port_dev[port - 1]) return 0;
    if (!usb3) {
        if (!(sc & 1)) return 0;                /* gone during the debounce */
        if (sc & (1u << 17)) {                  /* it bounced: the debounce starts over */
            xhci_port_ack(hc, port);
            cand_add(hc, 0, port, 0, 1);
            return 0;
        }
    }
    if (!(xhci_portsc(hc, port) & 2)) {
        if (usb3) {
            uint64_t t0 = clock_ms();
            while (!(xhci_portsc(hc, port) & 2) && clock_ms() - t0 < 300) usb_sleep(5);
        }
        if (!(xhci_portsc(hc, port) & 2)) {
            int r = xhci_port_reset(hc, port, 0);
            if (r && usb3) r = xhci_port_reset(hc, port, 1);
            if (r) {
                klog(KLOG_WARN, "usb: %d-%d port reset failed (%s), PORTSC %08x", hc->bus, port, kstrerror(r),
                     xhci_portsc(hc, port));
                return r;
            }
            usb_sleep(tryn ? 50 : 10);          /* reset recovery (TRSTRCY, and Linux's 40 ms more after a failed try) */
        }
    }
    sc = xhci_portsc(hc, port);
    int r = usb_attach(hc, 0, port, (sc >> 10) & 15, tryn);
    if (r && !usb3) xhci_port_disable(hc, port);   /* the device loses what address it took: the next try resets it */
    return r;
}

/* ------------------------------------------------------------------- hubs */
struct hub {
    struct usb_dev *d;
    struct usb_intf *in;
    struct usb_ep *ep;
    uint8_t *buf;
    struct usb_xfer x;
    int running, errors;
};

static void hub_cb(struct usb_xfer *x)
{
    struct hub *h = x->ctx;
    h->running = 0;
    if (h->d->gone || x->status == -ENODEV || x->status == -ECANCELED) return;
    if (!x->status) {
        for (uint32_t i = 0; i < x->actual * 8 && i <= USB_HUB_MAX_PORTS; i++)
            if (h->buf[i / 8] & (1 << (i % 8)) && i) h->d->hub_pending |= (uint16_t)(1u << i);
    }
    h->in->want_service = 1;
    usb_kick = 1;
}

static void hub_arm(struct hub *h)
{
    if (h->running || h->d->gone) return;
    memset(&h->x, 0, sizeof h->x);
    h->x.cb = hub_cb;
    h->x.ctx = h;
    uint32_t len = (uint32_t)(h->d->nports + 8) / 8;
    if (len > h->ep->mps) len = h->ep->mps;
    if (usb_submit(&h->x, h->ep, 0, 0, h->buf, len) == 0) h->running = 1;
}

/* the configuration has interface `num` with alternate setting `alt` */
static int has_alt(const struct usb_dev *d, int num, int alt)
{
    const uint8_t *p = d->config, *end = d->config + d->config_len;
    for (; p + 2 <= end && p[0] >= 2; p += p[0])
        if (p[1] == USB_DT_INTERFACE && p[0] >= 9 && p[2] == num && p[3] == alt) return 1;
    return 0;
}

static int hub_probe(struct usb_dev *d, struct usb_intf *in)
{
    if (in->cls != 9) return -ENODEV;
    struct usb_ep *ep = usb_find_ep(d, in, 3, 1);
    if (!ep) return -ENODEV;
    int ss = d->speed >= USB_SPEED_SS;
    uint8_t hd[16];
    if (ss) usb_control(d, 0x20, 12 /* SET_HUB_DEPTH */, d->depth, 0, 0, 0, 1000);
    int r = usb_control(d, 0xA0, USB_REQ_GET_DESCRIPTOR, (uint16_t)((ss ? USB_DT_SS_HUB : USB_DT_HUB) << 8), 0,
                        hd, sizeof hd, 1000);
    if (r < 7) return r < 0 ? r : -EIO;
    struct hub *h = kzalloc(sizeof *h);
    if (!h) return -ENOMEM;
    h->d = d; h->in = in; h->ep = ep;
    h->buf = usb_dma(8);
    d->nports = hd[2] > USB_HUB_MAX_PORTS ? USB_HUB_MAX_PORTS : hd[2];
    d->hub_ttt = (uint8_t)((get_le16(hd + 3) >> 5) & 3);
    d->is_hub = 1;
    in->priv = h;
    /* usbfix: a high-speed hub with one TT per port (bDeviceProtocol 2) runs them once its alternate setting 1
     * is on, as Linux's hub_configure does; its slot and the low/full-speed devices below it then say MTT */
    if (d->speed == USB_SPEED_HS && d->dd[6] == 2 && has_alt(d, in->num, 1)) {
        int sr = usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 1, in->num, 0, 0, 1000);
        d->mtt = sr >= 0;
        klog(KLOG_INFO, "usb: %s hub has a TT per port: %s", d->name, sr >= 0 ? "on" : kstrerror(sr));
    }
    if (!h->buf || usb_ep_open(d, in, ep) || xhci_configure(d, 1u << ep->dci)) return -EIO;
    for (int p = 1; p <= d->nports; p++)
        usb_control(d, 0x23, USB_REQ_SET_FEATURE, 8 /* PORT_POWER */, (uint16_t)p, 0, 0, 1000);
    uint32_t pwr = hd[5] * 2u > 100 ? hd[5] * 2u : 100;        /* bPwrOn2PwrGood, 100 ms at least */
    if (hub_pwr_set(d, clock_ms() + pwr)) usb_sleep(pwr);      /* bootsettle: the task goes on meanwhile (usb_task) */
    klog(KLOG_INFO, "usb: %s hub, %d ports%s%s (slot %u)", d->name, d->nports, ss ? ", SuperSpeed" : "",
         d->speed != USB_SPEED_HS ? "" : d->mtt ? ", a TT per port" : ", one TT", d->slot);
    d->hub_pending = (uint16_t)(((1u << (d->nports + 1)) - 1) & ~1u);
    in->want_service = 1;
    usb_kick = 1;
    return 0;
}

static int hub_status(struct usb_dev *h, int port, uint16_t *ps, uint16_t *pc)
{
    uint8_t st[4];
    int r = usb_control(h, 0xA3, USB_REQ_GET_STATUS, 0, (uint16_t)port, st, 4, 1000);
    if (r < 4) return r < 0 ? r : -EIO;
    *ps = get_le16(st);
    *pc = get_le16(st + 2);
    return 0;
}

/* a change on a hub's port: its child goes if it was unplugged (or plugged in again); something there without a
 * child waits for its turn (bootsettle: the debounce runs while the task does other work) */
static void hub_port_look(struct usb_dev *h, int port)
{
    static const uint8_t feat[8] = { 16, 17, 18, 19, 20, 29, 25, 26 };   /* C_PORT_* for change bits 0-7 */
    uint16_t ps, pc;
    if (hub_status(h, port, &ps, &pc)) return;
    for (int b = 0; b < 8; b++)
        if (pc & (1 << b)) usb_control(h, 0x23, USB_REQ_CLEAR_FEATURE, feat[b], (uint16_t)port, 0, 0, 1000);
    struct usb_dev *c = h->child[port];
    int conn = ps & 1;
    if (!conn || (pc & 1)) etry_set(h->hc, h, port, 0);
    if (c && (!conn || (pc & 1))) { usb_detach(c, 1); c = 0; }
    if (!conn || c) { cand_drop(h->hc, h, port); return; }
    if (cand_add(h->hc, h, port, 0, pc & 1) < 0)
        klog(KLOG_WARN, "usb: %s.%d: more than %d ports wait at once: this one is left out until it is plugged in again", h->name, port, CAND_MAX);
}

/* a hub's port reset: 0 and *speed, -ENODEV the hub does not answer, -EIO */
static int hub_port_reset(struct usb_dev *h, int port, int *speed)
{
    uint16_t ps = 0, pc = 0;
    usb_control(h, 0x23, USB_REQ_SET_FEATURE, 4 /* PORT_RESET */, (uint16_t)port, 0, 0, 1000);
    uint64_t t0 = clock_ms();
    usb_sleep(10);
    for (;;) {
        if (hub_status(h, port, &ps, &pc)) return -ENODEV;
        if ((pc & 0x10) || !(ps & 0x10)) break;
        if (clock_ms() - t0 > 500) break;
        usb_sleep(5);
    }
    usb_control(h, 0x23, USB_REQ_CLEAR_FEATURE, 20 /* C_PORT_RESET */, (uint16_t)port, 0, 0, 1000);
    if (!(ps & 1) || !(ps & 2)) {
        klog(KLOG_WARN, "usb: %s.%d port reset failed (status %04x)", h->name, port, ps);
        return -EIO;
    }
    *speed = h->speed >= USB_SPEED_SS ? USB_SPEED_SS : ps & 0x200 ? USB_SPEED_LS : ps & 0x400 ? USB_SPEED_HS : USB_SPEED_FS;
    return 0;
}

/* its debounce is over: reset, address, enumerate (try tryn); 0 also when it went meanwhile */
static int hub_port_attach(struct usb_dev *h, int port, int tryn)
{
    uint16_t ps, pc;
    if (h->gone || h->child[port] || hub_status(h, port, &ps, &pc)) return 0;
    if (!(ps & 1)) return 0;                    /* gone during the debounce */
    if (pc & 1) {                               /* it bounced: the debounce starts over */
        usb_control(h, 0x23, USB_REQ_CLEAR_FEATURE, 16 /* C_PORT_CONNECTION */, (uint16_t)port, 0, 0, 1000);
        cand_add(h->hc, h, port, 0, 1);
        return 0;
    }
    int speed = 0, r = hub_port_reset(h, port, &speed);
    if (r) return r;
    usb_sleep(tryn ? 50 : 10);
    return usb_attach(h->hc, h, port, speed, tryn);
}

static void hub_service(struct usb_dev *d, struct usb_intf *in)
{
    struct hub *h = in->priv;
    if (h->ep->halted) {
        if (++h->errors > 5) { klog(KLOG_WARN, "usb: %s hub endpoint keeps failing: ignored", d->name); return; }
        usb_clear_halt(d, h->ep);
    }
    while (d->hub_pending && !d->gone) {
        int p = __builtin_ctz(d->hub_pending);
        d->hub_pending &= (uint16_t)~(1u << p);
        hub_port_look(d, p);
    }
    hub_arm(h);
}

/* bootsettle: a port's debounce is over (usb_task): the next device.  usb-address: a failed try (not a USB 3 root port)
 * waits for its next one as a new turn, ENUM_TRIES in all; then the root port's backoff as before */
static void cand_attach(int k)
{
    struct usb_cand c = usb_cand[k];
    cand_del(k);
    int n = etry_get(c.hc, c.hub, c.port), r;
    if (c.hub) r = hub_port_attach(c.hub, c.port, n);
    else r = root_port_attach(c.hc, c.port, c.usb3, n);
    if (r && r != -ENODEV && r != -ENOMEM && !c.usb3 && n + 1 < ENUM_TRIES && !etry_set(c.hc, c.hub, c.port, n + 1)) {
        if (!cand_add(c.hc, c.hub, c.port, 0, 1)) return;
    }
    etry_set(c.hc, c.hub, c.port, 0);
    if (c.hub) return;
    struct port_bo *b = bo_of(c.hc, c.port);
    if (b && r) bo_failed(c.hc, c.port, b);
    else if (b) memset(b, 0, sizeof *b);
}

static void hub_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct hub *h = in->priv;
    if (!h) return;
    usb_dmafree(h->buf, 8);
    kmfree(h);
    in->priv = 0;
}

const struct usb_driver usb_hub_driver = { "hub", hub_probe, 0, hub_release, hub_service };

/* ------------------------------------------------------------- the task */
static int work_pending(void)
{
    for (int i = 0; i < xhci_nctl; i++)
        if (xhci_ctl[i]->port_pending && !xhci_ctl[i]->dead) return 1;
    for (struct usb_dev *d = usb_devs; d; d = d->next) {
        if (d->gone) continue;
        for (int i = 0; i < d->nintf; i++) if (d->intf[i].want_service) return 1;
    }
    return 0;
}

/* bootsettle: what comes first.  Every root port's change, then every interface that asks (a hub looks at all its
 * ports: their debounce starts), except a hub whose ports have no good power yet; only then the next device whose
 * debounce is over.  So all the debounces and power-on waits run together, and the devices are set up one at a time.
 * Nothing to do but wait: it sleeps until the next debounce or power wait ends, or something new comes (usb_kick). */
static void usb_task(void *arg)
{
    (void)arg;
    for (;;) {
        usb_kick = 0;
        int did = 0;
        uint64_t now = clock_ms(), next = 0;
        for (int i = 0; i < xhci_nctl && !did; i++) {
            struct xhci *hc = xhci_ctl[i];
            if (hc->dead || !hc->port_pending) continue;
            int p = __builtin_ctzll(hc->port_pending);
            hc->port_pending &= ~(1ull << p);
            root_port_look(hc, p + 1);
            did = 1;
        }
        for (struct usb_dev *d = usb_devs; d && !did; d = d->next) {
            if (d->gone) continue;
            for (int i = 0; i < d->nintf && !did; i++) {
                struct usb_intf *in = &d->intf[i];
                if (!in->want_service) continue;
                if (in->drv == &usb_hub_driver && hub_pwr_waits(d, now, &next)) continue;
                in->want_service = 0;
                if (in->drv && in->drv->service) in->drv->service(d, in);
                did = 1;
            }
        }
        if (!did) {
            int k = cand_due(now, &next);
            if (k >= 0) { cand_attach(k); did = 1; }
        }
        if (did) continue;
        if (next) {                             /* a debounce or a hub's power-on wait is not over yet */
            while (clock_ms() < next && !usb_kick) usb_sleep(next - clock_ms() > 5 ? 5 : (uint32_t)(next - clock_ms()));
            continue;
        }
        if (!work_pending()) break;
    }
    if (!init_logged) {
        usb_first_ms = (uint32_t)(clock_ms() - init_t0);
        init_logged = 1;
        klog(KLOG_INFO, "usb: init done, %d controller%s, %d device%s, %u ms", xhci_nctl, xhci_nctl == 1 ? "" : "s",
             usb_ndev, usb_ndev == 1 ? "" : "s", (unsigned)usb_first_ms);
    }
    enum_running = 0;
}

static void start_task(void)
{
    enum_running = 1;
#ifdef USB_MODULE
    if (mod_task_spawn(usb_self, "usb", usb_task, 0, 0) < 0) enum_running = 0;   /* usbcore's task */
#else
    if (task_spawn("usb", usb_task, 0, 0) < 0) enum_running = 0;
#endif
}

static int usb_poller(void *arg)
{
    (void)arg;
    usb_poll_all();
    if (!enum_running && (usb_kick || work_pending())) start_task();
    if (!enum_running) usb_reap();
    /* spin the main loop for the usb task only during the boot's
     * enumeration; later (hotplug, rescans) the 1 kHz tick polls often enough,
     * and a usb task that sleeps no longer keeps CPU 0 out of hlt (88891
     * wake-ups in 30 s on the test laptop) */
    return enum_running && !init_logged;
}

int usb_init_done(void) { return init_logged; }
int usb_dev_count(void) { return usb_ndev; }

/* ------------------------------------------------------------------ lsusb */
static const char *class_name(int c)
{
    switch (c) {
    case 0x01: return "Audio";
    case 0x02: return "Communications";
    case 0x03: return "Human Interface Device";
    case 0x05: return "Physical Interface Device";
    case 0x06: return "Image";
    case 0x07: return "Printer";
    case 0x08: return "Mass Storage";
    case 0x09: return "Hub";
    case 0x0a: return "CDC Data";
    case 0x0b: return "Chip/SmartCard";
    case 0x0e: return "Video";
    case 0xe0: return "Wireless";
    case 0xef: return "Miscellaneous Device";
    case 0xfe: return "Application Specific Interface";
    case 0xff: return "Vendor Specific Class";
    default: return "[unknown]";
    }
}

static void tree(struct usb_dev *d, int indent, void (*out)(const char *, void *), void *ctx)
{
    char l[160];
    for (int i = 0; i < d->nintf; i++) {
        struct usb_intf *in = &d->intf[i];
        ksnprintf(l, sizeof l, "%*s|__ Port %03d: Dev %03d, If %d, Class=%s, Driver=%s, %s", indent, "", d->port,
                  d->devnum, in->num, class_name(in->cls), in->drv ? in->drv->name : "[none]", speed_mbps(d->speed));
        out(l, ctx);
    }
    if (!d->nintf) {
        ksnprintf(l, sizeof l, "%*s|__ Port %03d: Dev %03d, %s", indent, "", d->port, d->devnum, speed_mbps(d->speed));
        out(l, ctx);
    }
    for (int p = 1; p <= USB_HUB_MAX_PORTS; p++)
        if (d->child[p] && !d->child[p]->gone && d->child[p]->devnum) tree(d->child[p], indent + 4, out, ctx);
}

void usb_lsusb(int t, void (*out)(const char *line, void *ctx), void *ctx)
{
    char l[160];
    for (int b = 0; b < xhci_nctl; b++) {
        struct xhci *hc = xhci_ctl[b];
        if (t) {
            ksnprintf(l, sizeof l, "/:  Bus %03d.Port 001: Dev 001, Class=root_hub, Driver=xhci_hcd/%dp, %s", hc->bus,
                      hc->nports, hc->dead ? "dead" : "5000M");
            out(l, ctx);
            for (int p = 0; p < hc->nports; p++)
                if (hc->port_dev[p] && !hc->port_dev[p]->gone && hc->port_dev[p]->devnum) tree(hc->port_dev[p], 4, out, ctx);
            continue;
        }
        ksnprintf(l, sizeof l, "Bus %03d Device 001: ID 1d6b:0003 DeviOS xHCI root hub", hc->bus);
        out(l, ctx);
        for (int n = 2; n < 256; n++)
            for (struct usb_dev *d = usb_devs; d; d = d->next) {
                if (d->hc != hc || d->gone || d->devnum != n) continue;
                int skip = d->mfr[0] && !strncmp(d->product, d->mfr, strlen(d->mfr));
                const char *m = skip ? "" : d->mfr;
                ksnprintf(l, sizeof l, "Bus %03d Device %03d: ID %04x:%04x%s%s%s%s", hc->bus, n, get_le16(d->dd + 8),
                          get_le16(d->dd + 10), m[0] || d->product[0] ? " " : "", m, m[0] && d->product[0] ? " " : "",
                          d->product);
                out(l, ctx);
            }
    }
}

/* usbfix: lsusb -c, what the controller holds for each device (its output contexts) beside what usbcore meant:
 * the slot (state, route, speed, TT, hub fields) and every endpoint (state, type, interval, max packet, where the
 * controller's dequeue pointer is against usbcore's enqueue, transfers waiting).  For a device that never reports. */
static void usb_ctxdump(void (*out)(const char *line, void *octx), void *octx)
{
    static const char *const sst[4] = { "disabled", "default", "addressed", "configured" };
    static const char *const est[8] = { "disabled", "running", "halted", "stopped", "error", "?5", "?6", "?7" };
    static const char *const ety[8] = { "-", "isoch-out", "bulk-out", "intr-out", "control", "isoch-in", "bulk-in", "intr-in" };
    char l[200];
    for (struct usb_dev *d = usb_devs; d; d = d->next) {
        if (d->gone || !d->slot || !d->out_ctx) continue;
        int csz = d->hc->csz;
        const volatile uint32_t *sc = ctx(d->out_ctx, 0, csz);
        uint32_t s0 = sc[0], s1 = sc[1], s2 = sc[2], s3 = sc[3];
        ksnprintf(l, sizeof l, "%s slot %u %s: route %05x speed %u%s%s entries %u root port %u ports %u TT slot %u port %u"
                  " TTT %u address %u", d->name, d->slot, sst[(s3 >> 27) & 3], s0 & 0xFFFFF, (s0 >> 20) & 15,
                  s0 & (1u << 25) ? " MTT" : "", s0 & (1u << 26) ? " hub" : "", s0 >> 27, (s1 >> 16) & 0xFF, s1 >> 24,
                  s2 & 0xFF, (s2 >> 8) & 0xFF, (s2 >> 16) & 3, s3 & 0xFF);
        out(l, octx);
        for (int i = 1; i < 32; i++) {
            struct usb_ep *ep = &d->ep[i];
            if (!ep->ring.trb) continue;
            const volatile uint32_t *c = ctx(d->out_ctx, i, csz);
            uint64_t dq = ((uint64_t)c[3] << 32 | c[2]) & ~0xFull;
            uint64_t enq = (uint64_t)(uintptr_t)&ep->ring.trb[ep->ring.enq];
            int np = xhci_ep_inflight(ep);
            ksnprintf(l, sizeof l, "  ep %02x dci %u %s %s interval %u (%u us) mps %u burst %u esit %u avg %u cerr %u:"
                      " dequeue %s enqueue (%lld TRBs), %d waiting%s%s", ep->addr, i, est[c[0] & 7], ety[(c[1] >> 3) & 7],
                      (c[0] >> 16) & 0xFF, 125u << ((c[0] >> 16) & 15), c[1] >> 16, (c[1] >> 8) & 0xFF, c[4] >> 16,
                      c[4] & 0xFFFF, (c[1] >> 1) & 3, dq == enq ? "at" : "behind",
                      (long long)((int64_t)(enq - dq) / 16), np, ep->halted ? ", halted" : "", ep->iso ? ", isoch stream" : "");
            out(l, octx);
        }
    }
}

static void lsusb_out(const char *line, void *ctx) { (void)ctx; p_printf("%s\n", line); }

static int lsusb_main(int argc, char **argv)
{
    int t = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) t = 1;
        else if (!strcmp(argv[i], "-c")) { usb_ctxdump(lsusb_out, 0); return 0; }
        else { p_dprintf(2, "lsusb: invalid option %s\n", argv[i]); return 2; }
    }
    usb_lsusb(t, lsusb_out, 0);
    return 0;
}

MODCMD(lsusb, lsusb_main)              /* the program is ring 3: user/sys/addon.c */

/* bootsettle: /proc/usbcore (bootsettle.h BS_USB), what dv-session waits for before the desktop.  First line
 * "first-pass done MS" (how long it took) or "first-pass running MS" (since usbcore started) */
static void usbstate_text(struct ptext *t)
{
    if (init_logged) ptext_printf(t, "first-pass done %u\n", (unsigned)usb_first_ms);
    else ptext_printf(t, "first-pass running %u\n", (unsigned)(clock_ms() - init_t0));
    ptext_printf(t, "controllers %d\ndevices %d\n", xhci_nctl, usb_ndev);
}
static struct ptext_file usbstate_file = { BS_USB, usbstate_text, 0, 0, 0 };

#ifndef USB_MODULE      /* the module usbcore (usbcore.c) starts it instead */
/* ------------------------------------------------------------------ init */
void usb_init(void)
{
    init_t0 = clock_ms();
    pci_scan();
    for (int i = 0; xhci_nctl < XHCI_MAX; i++) {
        const struct pci_dev *p = pci_find_class(0x0C, 0x03, 0x30, i);
        if (!p) break;
        xhci_start(p, xhci_nctl + 1);
    }
    ptext_add(&lsusb_file, 0);
    ptext_add(&usbstate_file, 0);
    kloop_add("usb", usb_poller, 0);
    if (!xhci_nctl) {
        init_logged = 1;
        klog(KLOG_INFO, "usb: init done, no xHCI controller, %u ms", (unsigned)(clock_ms() - init_t0));
        return;
    }
    for (int i = 0; i < xhci_nctl; i++)
        xhci_ctl[i]->port_pending = xhci_ctl[i]->nports >= 64 ? ~0ull : (1ull << xhci_ctl[i]->nports) - 1;
    start_task();
}
#endif
