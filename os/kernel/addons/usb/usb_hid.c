/* usb_hid.c -- USB HID keyboards, mice and tablets (input.h).
 *
 * Keyboards: boot protocol (SET_PROTOCOL 0, SET_IDLE 0); each 8-byte
 * report is diffed with the last one (the modifier byte and the 6-key
 * array) into press and release events; Caps/Num Lock LEDs follow
 * input_mods().  Autorepeat is input.c's job.
 * Pointers: the report descriptor is parsed for buttons, X, Y, wheel and
 * AC Pan (report IDs too), so boot mice, wheel mice and QEMU's usb-tablet
 * (absolute X/Y, scaled to the screen) all work; a mouse whose descriptor
 * makes no sense falls back to the boot protocol.
 * One interrupt IN transfer is always queued per device (the controller
 * polls it at the endpoint's interval); its callback, in the poller, pushes
 * the events and queues the next.
 *
 * the module `usb-hid` (kernel/mod/usb-hid.ko,
 * package mod-usb-hid), loaded by the USB autoload for an interface of class
 * 3.  `modreload usb-hid` is cold: the old instance lets its interfaces go
 * (transfers cancelled, held keys and buttons released) and the new one
 * probes them again, tens of ms.  The test laptop's own keyboard is PS/2 (ps2.c,
 * in the core): it works with no module. */
#include "usb.h"
#include "klib.h"
#include "debug.h"
#include "input.h"
#include "vga.h"

#define HID_KBD 1
#define HID_PTR 2

struct hfield {
    uint16_t bit;
    uint8_t size;               /* 0 = absent */
    int32_t lmin, lmax;
};

struct hid {
    struct usb_dev *d;
    struct usb_intf *in;
    struct usb_ep *ep;
    uint8_t kind, boot, rid, abs, touch, running, errors;
    uint8_t *buf;
    uint16_t blen;
    struct usb_xfer x;
    uint8_t prev[8];
    uint8_t leds, led_sent, led_busy;
    uint8_t *ledbuf;
    struct usb_xfer lx;
    struct hfield fx, fy, fw, fh, fb;
    uint8_t nbtn;
    int16_t tx, ty;             /* last touch position (a lift may report 0,0) */
};

/* ------------------------------------------------- report descriptor parse */
static int32_t sext(uint32_t v, int bytes)
{
    if (bytes == 1) return (int8_t)v;
    if (bytes == 2) return (int16_t)v;
    return (int32_t)v;
}

/* Finds the pointer fields; 1 if X and Y were found. */
static int parse_report(struct hid *h, const uint8_t *p, int n)
{
    uint32_t page = 0, rsize = 0, rcount = 0, rid = 0;
    int32_t lmin = 0, lmax = 0;
    uint32_t usages[16], umin = 0, umax = 0;
    int nu = 0, have_range = 0;
    uint32_t stack[2][6];
    int sp = 0;
    uint16_t bits[256];         /* input bit position per report id */
    int ptr_rid = -1, tip_rid = -1;
    uint32_t app = 0;           /* usage of the current application collection */
    struct hfield tip = { 0, 0, 0, 0 };
    memset(bits, 0, sizeof bits);
    for (int i = 0; i < n; ) {
        uint8_t pre = p[i++];
        if (pre == 0xFE) { if (i + 1 < n) i += 2 + p[i]; else break; continue; }   /* long item */
        int sz = pre & 3;
        if (sz == 3) sz = 4;
        if (i + sz > n) break;
        uint32_t v = 0;
        for (int k = 0; k < sz; k++) v |= (uint32_t)p[i + k] << (8 * k);
        i += sz;
        int type = (pre >> 2) & 3, tag = pre >> 4;
        if (type == 1) {                        /* global */
            switch (tag) {
            case 0: page = v; break;
            case 1: lmin = sext(v, sz); break;
            case 2: lmax = sext(v, sz); if (lmax < lmin) lmax = (int32_t)v; break;
            case 7: rsize = v; break;
            case 8: rid = v; break;
            case 9: rcount = v; break;
            case 10: if (sp < 2) { uint32_t *s = stack[sp++]; s[0] = page; s[1] = (uint32_t)lmin; s[2] = (uint32_t)lmax; s[3] = rsize; s[4] = rcount; s[5] = rid; } break;
            case 11: if (sp > 0) { uint32_t *s = stack[--sp]; page = s[0]; lmin = (int32_t)s[1]; lmax = (int32_t)s[2]; rsize = s[3]; rcount = s[4]; rid = s[5]; } break;
            }
        } else if (type == 2) {                 /* local */
            uint32_t u = sz == 4 ? v : (page << 16 | v);
            if (tag == 0 && nu < 16) usages[nu++] = u;
            else if (tag == 1) { umin = u; have_range = 1; }
            else if (tag == 2) { umax = u; have_range = 1; }
        } else if (type == 0) {                 /* main */
            if (tag == 10 && v == 1) app = nu ? usages[0] : 0;     /* Collection (Application) */
            if (tag == 8 && rid < 256) {        /* Input */
                for (uint32_t k = 0; k < rcount; k++) {
                    uint32_t u = k < (uint32_t)nu ? usages[k] : have_range && umin + k <= umax ? umin + k :
                                 nu ? usages[nu - 1] : 0;
                    uint16_t at = bits[rid];
                    bits[rid] = (uint16_t)(bits[rid] + rsize);
                    if (v & 1) continue;        /* constant: padding */
                    if (ptr_rid >= 0 && (int)rid != ptr_rid) continue;
                    struct hfield f = { at, (uint8_t)(rsize > 32 ? 32 : rsize), lmin, lmax };
                    if (u >> 16 == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 8) {
                        if ((u & 0xFFFF) == 1) h->fb = f;
                        if ((u & 0xFFFF) > h->nbtn) h->nbtn = (uint8_t)(u & 0xFFFF);
                    } else if (u == 0xD0042 && tip_rid < 0) {          /* digitizer Tip Switch */
                        tip = f; tip_rid = (int)rid;
                    } else if (u == 0x10030 && !h->fx.size) {
                        h->fx = f; h->abs = !(v & 4); ptr_rid = (int)rid; h->touch = app >> 16 == 0x0D;
                    } else if (u == 0x10031 && !h->fy.size) h->fy = f;
                    else if (u == 0x10038 && !h->fw.size) h->fw = f;
                    else if (u == 0xC0238 && !h->fh.size) h->fh = f;
                }
            }
            nu = 0; have_range = 0; umin = umax = 0;
        }
    }
    h->rid = (uint8_t)(ptr_rid > 0 ? ptr_rid : 0);
    if (!h->fb.size && tip.size && tip_rid == ptr_rid) { h->fb = tip; h->nbtn = 1; }  /* a touch is a click */
    return h->fx.size && h->fy.size;
}

static int32_t getf(const uint8_t *r, int n, const struct hfield *f)
{
    if (!f->size || (f->bit + f->size + 7) / 8 > n) return 0;
    uint64_t v = 0;
    for (int b = 0; b < (f->size + (f->bit & 7) + 7) / 8 && b < 5; b++) v |= (uint64_t)r[f->bit / 8 + b] << (8 * b);
    v >>= f->bit & 7;
    uint32_t m = f->size >= 32 ? 0xFFFFFFFFu : (1u << f->size) - 1;
    uint32_t u = (uint32_t)v & m;
    if (f->lmin < 0 && f->size < 32 && (u & (1u << (f->size - 1)))) return (int32_t)(u | ~m);
    return (int32_t)u;
}

/* ----------------------------------------------------------------- events */
static void led_send(struct hid *h);

static void led_cb(struct usb_xfer *x)
{
    struct hid *h = x->ctx;
    h->led_busy = 0;
    if (h->d->gone) return;
    if (x->status) { h->in->want_service = 1; usb_service_kick(); return; }
    if (h->leds != h->led_sent) led_send(h);
}

static void led_send(struct hid *h)
{
    if (h->led_busy || h->d->gone || h->d->ep[1].halted) return;
    uint8_t setup[8] = { 0x21, 0x09, 0x00, 0x02, h->in->num, 0, 1, 0 };   /* SET_REPORT output */
    h->ledbuf[0] = h->leds;
    h->led_sent = h->leds;
    memset(&h->lx, 0, sizeof h->lx);
    h->lx.cb = led_cb;
    h->lx.ctx = h;
    if (usb_submit(&h->lx, &h->d->ep[1], 1, setup, h->ledbuf, 1) == 0) h->led_busy = 1;
    klog(KLOG_DEBUG, "usb: %s keyboard LEDs num %s caps %s", h->d->name, h->leds & 1 ? "on" : "off",
         h->leds & 2 ? "on" : "off");
}

static int has_key(const uint8_t *a, uint8_t k)
{
    for (int i = 0; i < 6; i++) if (a[i] == k) return 1;
    return 0;
}

static void kbd_report(struct hid *h, const uint8_t *r, int n)
{
    uint8_t rep[8] = { 0 };
    memcpy(rep, r, n < 8 ? n : 8);
    if (rep[2] == 1 && rep[3] == 1) return;     /* phantom (rollover) state */
    uint8_t ch = rep[0] ^ h->prev[0];
    for (int b = 0; b < 8; b++)
        if (ch & (1 << b)) input_push_key((uint16_t)(KEY_LEFTCTRL + b), rep[0] >> b & 1, INPUT_SRC_USB);
    for (int i = 2; i < 8; i++)
        if (h->prev[i] > 3 && !has_key(rep + 2, h->prev[i])) input_push_key(h->prev[i], 0, INPUT_SRC_USB);
    for (int i = 2; i < 8; i++)
        if (rep[i] > 3 && !has_key(h->prev + 2, rep[i])) input_push_key(rep[i], 1, INPUT_SRC_USB);
    memcpy(h->prev, rep, 8);
    uint16_t m = input_mods();
    h->leds = (uint8_t)((m & MOD_NUM ? 1 : 0) | (m & MOD_CAPS ? 2 : 0));
    if (h->leds != h->led_sent) led_send(h);
}

static void ptr_report(struct hid *h, const uint8_t *r, int n)
{
    if (h->boot) {
        if (n < 3) return;
        input_push_mouse_rel((int8_t)r[1], (int8_t)r[2], n > 3 ? (int8_t)r[3] : 0, 0, r[0] & 7, INPUT_SRC_USB);
        return;
    }
    if (h->rid) {
        if (n < 1 || r[0] != h->rid) return;
        r++; n--;
    }
    uint8_t btn = 0;
    for (int b = 0; b < h->nbtn && b < 8 && h->fb.size; b++) {
        struct hfield f = h->fb;
        f.bit = (uint16_t)(f.bit + b * f.size);
        f.lmin = 0;
        if (getf(r, n, &f)) btn |= (uint8_t)(1 << b);
    }
    int32_t x = getf(r, n, &h->fx), y = getf(r, n, &h->fy);
    int32_t w = getf(r, n, &h->fw), hw = getf(r, n, &h->fh);
    if (h->abs) {
        int64_t rx = (int64_t)h->fx.lmax - h->fx.lmin + 1, ry = (int64_t)h->fy.lmax - h->fy.lmin + 1;
        if (rx <= 0 || ry <= 0) return;
        int sx = (int)((int64_t)(x - h->fx.lmin) * vga_w / rx), sy = (int)((int64_t)(y - h->fy.lmin) * vga_h / ry);
        if (h->touch && !btn) { sx = h->tx; sy = h->ty; }
        else { h->tx = (int16_t)sx; h->ty = (int16_t)sy; }
        input_push_mouse_abs(KCLAMP(sx, 0, vga_w - 1), KCLAMP(sy, 0, vga_h - 1), w, btn, INPUT_SRC_USB);
    } else {
        input_push_mouse_rel(x, y, w, hw, btn, INPUT_SRC_USB);
    }
}

static void hid_arm(struct hid *h);

static void hid_cb(struct usb_xfer *x)
{
    struct hid *h = x->ctx;
    h->running = 0;
    if (h->d->gone || x->status == -ENODEV || x->status == -ECANCELED) return;
    if (x->status) { h->in->want_service = 1; usb_service_kick(); return; }
    h->errors = 0;
    if (h->kind == HID_KBD) kbd_report(h, h->buf, (int)x->actual);
    else ptr_report(h, h->buf, (int)x->actual);
    hid_arm(h);
}

static void hid_arm(struct hid *h)
{
    if (h->running || h->d->gone) return;
    memset(&h->x, 0, sizeof h->x);
    h->x.cb = hid_cb;
    h->x.ctx = h;
    if (usb_submit(&h->x, h->ep, 0, 0, h->buf, h->blen) == 0) h->running = 1;
}

/* ----------------------------------------------------------------- driver */
static int hid_probe(struct usb_dev *d, struct usb_intf *in)
{
    if (in->cls != 3) return -ENODEV;
    struct usb_ep *ep = usb_find_ep(d, in, 3, 1);
    if (!ep || !ep->mps) return -ENODEV;
    struct hid *h = kzalloc(sizeof *h);
    if (!h) return -ENOMEM;
    in->priv = h;
    h->d = d; h->in = in; h->ep = ep;
    h->blen = ep->mps > 64 ? 64 : ep->mps;
    h->buf = usb_dma(64);
    h->ledbuf = usb_dma(8);
    if (!h->buf || !h->ledbuf) return -ENOMEM;
    if (in->sub == 1 && in->proto == 1) {
        h->kind = HID_KBD;
        h->boot = 1;
        usb_control(d, 0x21, 0x0B, 0, in->num, 0, 0, 1000);        /* SET_PROTOCOL boot */
    } else {
        uint16_t rlen = 0;
        const uint8_t *p = in->desc, *end = in->desc + in->desc_len;
        for (p += p[0]; p + 9 <= end && p[0] >= 2; p += p[0])
            if (p[1] == USB_DT_HID && p[6] == USB_DT_REPORT) { rlen = get_le16(p + 7); break; }
        int ok = 0;
        if (rlen && rlen <= 4096) {
            uint8_t *rd = kmalloc(rlen);
            if (rd) {
                int r = usb_control(d, 0x81, USB_REQ_GET_DESCRIPTOR, USB_DT_REPORT << 8, in->num, rd, rlen, 1000);
                if (r > 0) ok = parse_report(h, rd, r);
                for (int o = 0; o < r; o += 32) {                   /* for loglevel=7: new devices */
                    char hx[65];
                    int k = 0;
                    for (int j = o; j < r && j < o + 32; j++) {
                        hx[k++] = "0123456789abcdef"[rd[j] >> 4];
                        hx[k++] = "0123456789abcdef"[rd[j] & 15];
                    }
                    hx[k] = 0;
                    klog(KLOG_DEBUG, "usb: %s report descriptor %03x: %s", d->name, o, hx);
                }
                kmfree(rd);
            }
        }
        if (ok) {
            h->kind = HID_PTR;
        } else if (in->sub == 1 && in->proto == 2) {
            h->kind = HID_PTR;
            h->boot = 1;
            usb_control(d, 0x21, 0x0B, 0, in->num, 0, 0, 1000);    /* SET_PROTOCOL boot */
        } else {
            klog(KLOG_INFO, "usb: %s HID interface %u: not a keyboard or pointer, ignored", d->name, in->num);
            return -ENODEV;
        }
    }
    usb_control(d, 0x21, 0x0A, 0, in->num, 0, 0, 1000);            /* SET_IDLE 0 (may stall) */
    if (usb_ep_open(d, in, ep) || xhci_configure(d, 1u << ep->dci)) return -EIO;
    if (h->kind == HID_KBD) klog(KLOG_INFO, "usb: %s keyboard (boot protocol)", d->name);
    else klog(KLOG_INFO, "usb: %s %s (%s%s%s, %u buttons)", d->name, h->touch ? "touchscreen" : h->abs ? "tablet" : "mouse",
              h->boot ? "boot protocol" : h->abs ? "absolute" : "relative", h->fw.size ? ", wheel" : "",
              h->fh.size ? ", pan" : "", h->boot ? 3 : h->nbtn);
    hid_arm(h);
    return 0;
}

static void hid_service(struct usb_dev *d, struct usb_intf *in)
{
    struct hid *h = in->priv;
    if (!h) return;
    if (d->ep[1].halted) xhci_ep_recover(&d->ep[1]);
    if (h->ep->halted || !h->running) {
        if (++h->errors > 8) {
            if (h->errors == 9) klog(KLOG_WARN, "usb: %s HID endpoint keeps failing: stopped", d->name);
            return;
        }
        if (h->ep->halted) usb_clear_halt(d, h->ep);
        usb_sleep(10);
        hid_arm(h);
    }
}

/* the device went away, or the driver goes (usb_del_driver): stop, and let go of held keys */
static void hid_detach(struct usb_dev *d, struct usb_intf *in)
{
    struct hid *h = in->priv;
    if (!h) return;
    if (!d->gone) {
        if (h->running) { h->x.cb = 0; xhci_abort_xfer(&h->x); h->running = 0; }
        if (h->led_busy) { h->lx.cb = 0; xhci_abort_xfer(&h->lx); h->led_busy = 0; }
    }
    if (h->kind == HID_KBD) {
        for (int b = 0; b < 8; b++)
            if (h->prev[0] >> b & 1) input_push_key((uint16_t)(KEY_LEFTCTRL + b), 0, INPUT_SRC_USB);
        for (int i = 2; i < 8; i++)
            if (h->prev[i] > 3) input_push_key(h->prev[i], 0, INPUT_SRC_USB);
        memset(h->prev, 0, sizeof h->prev);
    }
}

static void hid_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct hid *h = in->priv;
    if (!h) return;
    usb_dmafree(h->buf, 64);
    usb_dmafree(h->ledbuf, 8);
    kmfree(h);
    in->priv = 0;
}

const struct usb_driver usb_hid_driver = { "usbhid", hid_probe, hid_detach, hid_release, hid_service };

#ifdef MODULE
#include "module.h"
#include "drvmod.h"
static int hid_init(struct module *self) { usb_add_driver_mod(&usb_hid_driver, self); return 0; }
static void hid_exit(struct module *self, int handover) { (void)self; (void)handover; usb_del_driver(&usb_hid_driver); }
MOD_INFO_BEGIN("usb-hid", "1.0", "USB keyboards, mice, tablets and touchscreens (HID)")
    .depends = "usbcore",                /* the USB core is a module */
    .nusb = 1, .usb = { { MOD_ANY_ID, MOD_ANY_ID, 3, MOD_ANY_CLASS, 0 } },
    .init = hid_init,
    .exit = hid_exit,
MOD_INFO_END
#endif
