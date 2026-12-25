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

struct usb_dev *usb_devs;
static int enum_running, usb_kick, init_logged;
static uint64_t init_t0;
static int usb_ndev;            /* devices enumerated (alive) */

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
            if (d->speed >= USB_SPEED_HS) ep->interval = (uint8_t)(bi ? (bi > 16 ? 15 : bi - 1) : 0);
            else if (type == 3) {
                int fr = bi ? bi : 1, iv = 3;
                while (iv < 10 && (1 << (iv + 1)) <= fr * 8) iv++;
                ep->interval = (uint8_t)iv;
            } else ep->interval = (uint8_t)(bi + 2);
            if (!ep->esit || d->speed < USB_SPEED_SS) ep->esit = (uint16_t)(ep->mps * (ep->burst + 1));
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
    d->port = (uint8_t)port;
    d->speed = (uint8_t)speed;
    if (!parent) {
        d->root_port = (uint8_t)port;
        ksnprintf(d->name, sizeof d->name, "%d-%d", hc->bus, port);
    } else {
        d->root_port = parent->root_port;
        d->depth = (uint8_t)(parent->depth + 1);
        d->route = parent->route | (uint32_t)(port > 15 ? 15 : port) << (4 * parent->depth);
        ksnprintf(d->name, sizeof d->name, "%s.%d", parent->name, port);
        if (parent->speed == USB_SPEED_HS && (speed == USB_SPEED_FS || speed == USB_SPEED_LS)) {
            d->tt_slot = parent->slot;
            d->tt_port = (uint8_t)port;
            d->mtt = parent->mtt;
        } else {
            d->tt_slot = parent->tt_slot;
            d->tt_port = parent->tt_port;
            d->mtt = parent->mtt && speed < USB_SPEED_HS;
        }
    }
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
                for (int j = 0; j < 4; j++) if (ep->pend[j]) ep->pend[j]->cb = 0;
                if (!d->gone) for (int j = 0; j < 4; j++) if (ep->pend[j]) { xhci_abort_xfer(ep->pend[j]); break; }
            }
            for (int j = 0; j < 4; j++) if (d->ep[1].pend[j]) d->ep[1].pend[j]->cb = 0;
            klog(KLOG_WARN, "usb: %s: its driver %s went away without letting go; its transfers are cancelled",
                 d->name, drv->name);
        }
    }
}

static void usb_detach(struct usb_dev *d, int log);

static int usb_attach(struct xhci *hc, struct usb_dev *parent, int port, int speed)
{
    struct usb_dev *d = dev_new(hc, parent, port, speed);
    if (!d) return -ENOMEM;
    if (!parent) hc->port_dev[port - 1] = d;
    else parent->child[port] = d;
    uint8_t b[16];
    const char *what = "address";
    int r = xhci_dev_setup(d);
    if (r) goto fail;
    what = "device descriptor";
    r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, b, 8, 1000);
    if (r < 8) { usb_sleep(20); r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, b, 8, 1000); }
    if (r < 8) goto fail;
    int mps0 = speed >= USB_SPEED_SS ? 1 << (b[7] & 15) : b[7];
    if (mps0 >= 8 && mps0 != d->ep[1].mps && (r = xhci_set_mps0(d, mps0))) goto fail;
    r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, d->dd, 18, 1000);
    if (r < 18) goto fail;
    what = "configuration";
    r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, b, 9, 1000);
    if (r < 9) goto fail;
    uint16_t total = get_le16(b + 2);
    if (total > 4096) total = 4096;
    if (total < 9) { r = -EIO; goto fail; }
    d->config = kmalloc(total);
    if (!d->config) { r = -ENOMEM; goto fail; }
    r = usb_control(d, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, d->config, total, 1000);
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
    klog(KLOG_INFO, "usb: %s %04x:%04x \"%s\" %s class %u", d->name, get_le16(d->dd + 8), get_le16(d->dd + 10),
         d->product[0] ? d->product : "", usb_speed_name(speed), d->dd[4] ? d->dd[4] : d->nintf ? d->intf[0].cls : 0);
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
    klog(KLOG_WARN, "usb: %s enumeration failed at the %s (%s)", d->name, what, kstrerror(r < 0 ? r : -EIO));
    usb_detach(d, 0);
    return r < 0 ? r : -EIO;
}

/* The device is gone (or failed): children first, then cancel its
 * transfers, tell its drivers, disable the slot.  The memory goes in
 * usb_reap once nobody is in a call on it. */
static void usb_detach(struct usb_dev *d, int log)
{
    if (d->gone) return;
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

static void root_port_change(struct xhci *hc, int port)
{
    uint32_t sc = xhci_portsc(hc, port);
    xhci_port_ack(hc, port);
    struct usb_dev *d = hc->port_dev[port - 1];
    int conn = sc & 1;
    if (d && (!conn || (sc & (1u << 17)))) { usb_detach(d, 1); d = 0; }
    if (!conn || d) return;
    int usb3 = hc->port_proto[port - 1] == 3;
    if (!usb3) {
        usb_sleep(100);                         /* debounce */
        if (!(xhci_portsc(hc, port) & 1)) return;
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
                return;
            }
            usb_sleep(10);                      /* reset recovery */
        }
    }
    sc = xhci_portsc(hc, port);
    usb_attach(hc, 0, port, (sc >> 10) & 15);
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
    if (!h->buf || usb_ep_open(d, in, ep) || xhci_configure(d, 1u << ep->dci)) return -EIO;
    for (int p = 1; p <= d->nports; p++)
        usb_control(d, 0x23, USB_REQ_SET_FEATURE, 8 /* PORT_POWER */, (uint16_t)p, 0, 0, 1000);
    usb_sleep(hd[5] * 2u > 100 ? hd[5] * 2u : 100);
    klog(KLOG_INFO, "usb: %s hub, %d ports%s", d->name, d->nports, ss ? ", SuperSpeed" : "");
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

static void hub_port(struct usb_dev *h, int port)
{
    static const uint8_t feat[8] = { 16, 17, 18, 19, 20, 29, 25, 26 };   /* C_PORT_* for change bits 0-7 */
    uint16_t ps, pc;
    if (hub_status(h, port, &ps, &pc)) return;
    for (int b = 0; b < 8; b++)
        if (pc & (1 << b)) usb_control(h, 0x23, USB_REQ_CLEAR_FEATURE, feat[b], (uint16_t)port, 0, 0, 1000);
    struct usb_dev *c = h->child[port];
    int conn = ps & 1;
    if (c && (!conn || (pc & 1))) { usb_detach(c, 1); c = 0; }
    if (!conn || c) return;
    usb_sleep(100);                             /* debounce */
    usb_control(h, 0x23, USB_REQ_SET_FEATURE, 4 /* PORT_RESET */, (uint16_t)port, 0, 0, 1000);
    uint64_t t0 = clock_ms();
    for (;;) {
        usb_sleep(10);
        if (hub_status(h, port, &ps, &pc)) return;
        if ((pc & 0x10) || !(ps & 0x10)) break;
        if (clock_ms() - t0 > 500) break;
    }
    usb_control(h, 0x23, USB_REQ_CLEAR_FEATURE, 20 /* C_PORT_RESET */, (uint16_t)port, 0, 0, 1000);
    if (!(ps & 1) || !(ps & 2)) {
        klog(KLOG_WARN, "usb: %s.%d port reset failed (status %04x)", h->name, port, ps);
        return;
    }
    int speed = h->speed >= USB_SPEED_SS ? USB_SPEED_SS : ps & 0x200 ? USB_SPEED_LS : ps & 0x400 ? USB_SPEED_HS : USB_SPEED_FS;
    usb_sleep(10);
    usb_attach(h->hc, h, port, speed);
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
        hub_port(d, p);
    }
    hub_arm(h);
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

static void usb_task(void *arg)
{
    (void)arg;
    for (;;) {
        usb_kick = 0;
        int did = 0;
        for (int i = 0; i < xhci_nctl && !did; i++) {
            struct xhci *hc = xhci_ctl[i];
            if (hc->dead || !hc->port_pending) continue;
            int p = __builtin_ctzll(hc->port_pending);
            hc->port_pending &= ~(1ull << p);
            root_port_change(hc, p + 1);
            did = 1;
        }
        for (struct usb_dev *d = usb_devs; d && !did; d = d->next) {
            if (d->gone) continue;
            for (int i = 0; i < d->nintf && !did; i++) {
                struct usb_intf *in = &d->intf[i];
                if (!in->want_service) continue;
                in->want_service = 0;
                if (in->drv && in->drv->service) in->drv->service(d, in);
                did = 1;
            }
        }
        if (!did && !work_pending()) break;
    }
    if (!init_logged) {
        init_logged = 1;
        klog(KLOG_INFO, "usb: init done, %d controller%s, %d device%s, %u ms", xhci_nctl, xhci_nctl == 1 ? "" : "s",
             usb_ndev, usb_ndev == 1 ? "" : "s", (unsigned)(clock_ms() - init_t0));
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

static void lsusb_out(const char *line, void *ctx) { (void)ctx; p_printf("%s\n", line); }

static int lsusb_main(int argc, char **argv)
{
    int t = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) t = 1;
        else { p_dprintf(2, "lsusb: invalid option %s\n", argv[i]); return 2; }
    }
    usb_lsusb(t, lsusb_out, 0);
    return 0;
}

MODCMD(lsusb, lsusb_main)              /* the program is ring 3: user/sys/addon.c */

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
