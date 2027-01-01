/* usb_hid.c -- USB HID keyboards, mice and tablets (input.h).
 *
 * Every HID interface's report descriptor is read and walked (hid_walk) for
 * what DeviOS can use:
 * Keyboards: the keys a report carries (usage page 7: the modifier bits, a
 * 6-key array, or an N-key bitmap; page 0x0C: the volume, media and
 * brightness keys; ASUS's page 0xFF31: the Fn hotkeys), wherever they sit
 * and with report IDs, in the report protocol a device is in after its
 * reset.  Each report is diffed with the last one of its report ID into
 * press and release events; Caps/Num Lock LEDs follow input_mods() through
 * the descriptor's LED output report.  A keyboard whose descriptor cannot be
 * read, or whose reports keep failing in the report protocol, gets the boot
 * protocol (SET_PROTOCOL 0, the fixed 8-byte report) as before.  Autorepeat
 * is input.c's job.  usbhid.mode=boot on the command line: the boot
 * protocol for every boot keyboard (the way before asus-input). The feature reports 5a, 5d, 5e
 * their descriptor has get ASUS's greeting "ASUS Tech.Inc.", which switches
 * the Fn hotkeys on (what Linux's hid-asus sends; the bytes are ASUS's).
 * Pointers: the report descriptor is parsed for buttons, X, Y, wheel and
 * AC Pan (report IDs too), so boot mice, wheel mice and QEMU's usb-tablet
 * (absolute X/Y, scaled to the screen) all work; a mouse whose descriptor
 * makes no sense falls back to the boot protocol.
 * An interface whose descriptor has no input report at all (the N-KEY
 * Device's interface 1: lighting, feature reports only, though it calls
 * itself a boot mouse) is left alone.
 * One interrupt IN transfer is always queued per interface (the controller
 * polls it at the endpoint's interval); its callback, in the poller, pushes
 * the events and queues the next.  A failing endpoint is cleared and tried
 * again; the log names the interface and the controller's completion code.
 * Nothing a report carries is logged (it is what the owner types): only
 * that reports arrive, their ID and length.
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
#include "clock.h"
#include "lights_proto.c"

#define HID_KBD 1
#define HID_PTR 2

#define MODE_BOOT   0
#define MODE_REPORT 1

#define KF_MAX     16           /* key items an interface may have */
#define KF_LIST    8            /* usages a key item may list one by one */
#define PRESS_MAX  48           /* keys held at once, all report IDs together */
#define FEAT_MAX   12

struct hfield {
    uint16_t bit;
    uint8_t size;               /* 0 = absent */
    int32_t lmin, lmax;
};

/* an Input item that carries keys */
struct kfield {
    uint8_t rid, var, size, nlist;  /* var: one bit (or value) per usage; else an array of usage indices */
    uint16_t bit, count;
    uint32_t umin, umax;            /* page << 16 | usage, when nlist is 0 */
    uint32_t list[KF_LIST];
    int32_t lmin, lmax;
};

struct hid {
    struct usb_dev *d;
    struct usb_intf *in;
    struct usb_ep *ep;
    uint8_t kind, boot, rid, abs, touch, running, errors;
    uint8_t mode, has_rid, tried_boot, seen, last_cc;
    int last_status;
    uint8_t *buf;
    uint16_t blen;
    struct usb_xfer x;
    /* keyboard */
    struct kfield kf[KF_MAX];
    uint8_t nkf;
    uint32_t held[PRESS_MAX];       /* rid << 24 | page-and-usage key (pkey) */
    uint8_t nheld;
    uint8_t leds, led_sent, led_busy, led_rid, led_len, led_have;
    uint16_t led_bit[2];            /* Num Lock, Caps Lock: bit in the output report (after the ID byte) */
    uint8_t *ledbuf;
    struct usb_xfer lx;
    uint8_t feat_rid[FEAT_MAX], nfeat;
    uint16_t feat_len[FEAT_MAX];    /* bytes after the ID byte */
    /* native USB lighting (lights_native.inc) */
    uint8_t light_kind, light_mode, light_level, light_ready;
    uint8_t light_rgb[3];
    /* pointer */
    struct hfield fx, fy, fw, fh, fb;
    uint8_t nbtn;
    int16_t tx, ty;             /* last touch position (a lift may report 0,0) */
    /* a keyboard behind a hub's TT (tt_start): read by GET_REPORT on EP0 until its interrupt endpoint brings a report */
    uint8_t poll, poll_busy, poll_errs, poll_seen, npoll_rid, poll_i, tt_test, idle_pending, px_idle;
    uint64_t tt_end;
    uint8_t poll_rid[4];
    uint8_t *pbuf;
    struct usb_xfer px;
};

/* ------------------------------------------------- report descriptor walk */
static int32_t sext(uint32_t v, int bytes)
{
    if (bytes == 1) return (int8_t)v;
    if (bytes == 2) return (int16_t)v;
    return (int32_t)v;
}

/* one Input (tag 8), Output (9) or Feature (11) main item, as hid_walk sees it */
struct hitem {
    uint8_t tag;
    uint32_t flags;             /* bit 0 constant, bit 1 variable, bit 2 relative */
    uint32_t rid, rsize, rcount;
    int32_t lmin, lmax;
    uint32_t usages[16];
    int nu, have_range;
    uint32_t umin, umax;
    uint32_t app;               /* the usage of the application collection it is in */
    uint16_t bit;               /* where it starts in its report, after the ID byte */
};

/* the usage of element k of an item */
static uint32_t item_usage(const struct hitem *it, uint32_t k)
{
    if (k < (uint32_t)it->nu) return it->usages[k];
    if (it->have_range && it->umin + k <= it->umax) return it->umin + k;
    return it->nu ? it->usages[it->nu - 1] : 0;
}

typedef void (*hitem_fn)(struct hid *h, const struct hitem *it);

/* Walks a report descriptor; fn sees each main item of kind Input, Output and Feature.  The number of items, or -1 when
 * the descriptor is cut off in the middle of an item. */
static int hid_walk(struct hid *h, const uint8_t *p, int n, hitem_fn fn)
{
    uint32_t page = 0, rsize = 0, rcount = 0, rid = 0;
    int32_t lmin = 0, lmax = 0;
    uint32_t stack[2][6];
    int sp = 0, items = 0;
    uint16_t bits[3][256];      /* input, output, feature: the next bit per report id */
    struct hitem it;
    memset(bits, 0, sizeof bits);
    memset(&it, 0, sizeof it);
    for (int i = 0; i < n; ) {
        uint8_t pre = p[i++];
        if (pre == 0xFE) { if (i + 1 < n) i += 2 + p[i]; else break; continue; }   /* long item */
        int sz = pre & 3;
        if (sz == 3) sz = 4;
        if (i + sz > n) return -1;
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
            if (tag == 0 && it.nu < 16) it.usages[it.nu++] = u;
            else if (tag == 1) { it.umin = u; it.have_range = 1; }
            else if (tag == 2) { it.umax = u; it.have_range = 1; }
        } else if (type == 0) {                 /* main */
            if (tag == 10 && v == 1) it.app = it.nu ? it.usages[0] : 0;    /* Collection (Application) */
            int k = tag == 8 ? 0 : tag == 9 ? 1 : tag == 11 ? 2 : -1;
            if (k >= 0 && rid < 256) {
                it.tag = (uint8_t)tag;
                it.flags = v;
                it.rid = rid; it.rsize = rsize; it.rcount = rcount;
                it.lmin = lmin; it.lmax = lmax;
                it.bit = bits[k][rid];
                bits[k][rid] = (uint16_t)(bits[k][rid] + rsize * rcount);
                if (rid) h->has_rid = 1;
                fn(h, &it);
                items++;
            }
            uint32_t app = it.app;
            memset(&it, 0, sizeof it);
            it.app = app;
        }
    }
    return items;
}

/* ---------------------------------------------------------- what keys are */
#define PG_KEY   0x07
#define PG_LED   0x08
#define PG_CONS  0x0C
#define PG_ASUS  0xFF31

static int key_page(uint32_t u)
{
    uint32_t pg = u >> 16;
    return pg == PG_KEY || pg == PG_CONS || pg == PG_ASUS;
}

/* page and usage -> KEY_* (0: none) */
static uint16_t usage_key(uint32_t u)
{
    uint32_t pg = u >> 16, id = u & 0xFFFF;
    if (pg == PG_KEY) return (uint16_t)(id >= 4 && id <= 0xE7 ? id : 0);
    if (pg == PG_CONS) {
        switch (id) {
        case 0xE2: return KEY_MUTE;
        case 0xE9: return KEY_VOLUMEUP;
        case 0xEA: return KEY_VOLUMEDOWN;
        case 0xCD: return KEY_PLAYPAUSE;
        case 0xB5: return KEY_NEXTSONG;
        case 0xB6: return KEY_PREVSONG;
        case 0x6F: return KEY_BRIGHTNESSUP;
        case 0x70: return KEY_BRIGHTNESSDOWN;
        }
        return 0;
    }
    if (pg == PG_ASUS) {                        /* ASUS's Fn hotkeys (the codes hid-asus maps) */
        switch (id) {
        case 0x10: return KEY_BRIGHTNESSDOWN;
        case 0x20: return KEY_BRIGHTNESSUP;
        }
        return 0;
    }
    return 0;
}

/* ------------------------------------------------- the descriptor's parts */
static struct hfield tip_f;
static int ptr_rid, tip_rid, n_inputs;          /* hid_walk's state while one descriptor is read (probes run one at a time) */

static void on_item(struct hid *h, const struct hitem *it)
{
    if (it->tag == 8) n_inputs++;
    if (it->tag == 11) {                        /* Feature: remember its report and length (ASUS's greeting) */
        int k;
        for (k = 0; k < h->nfeat && h->feat_rid[k] != it->rid; k++) { }
        if (k == h->nfeat && k < FEAT_MAX) { h->feat_rid[k] = (uint8_t)it->rid; h->feat_len[k] = 0; h->nfeat++; }
        if (k < h->nfeat) h->feat_len[k] = (uint16_t)((it->bit + it->rsize * it->rcount + 7) / 8);
        return;
    }
    if (it->tag == 9) {                         /* Output: the LEDs */
        if (!(it->flags & 1) && (it->flags & 2)) {
            for (uint32_t k = 0; k < it->rcount; k++) {
                uint32_t u = item_usage(it, k);
                if (u >> 16 != PG_LED || ((u & 0xFFFF) != 1 && (u & 0xFFFF) != 2)) continue;
                if (h->led_have && h->led_rid != it->rid) continue;
                h->led_have = 1;
                h->led_rid = (uint8_t)it->rid;
                h->led_bit[(u & 0xFFFF) - 1] = (uint16_t)(it->bit + k * it->rsize);
            }
        }
        if (h->led_have && h->led_rid == it->rid) h->led_len = (uint8_t)((it->bit + it->rsize * it->rcount + 7) / 8);
        return;
    }
    if (it->flags & 1) return;                  /* constant: padding */
    /* keys (absolute items only: a mouse's AC Pan is relative, on the consumer page too) */
    uint32_t first = it->flags & 2 ? item_usage(it, 0) : it->have_range ? it->umin : it->nu ? it->usages[0] : 0;
    if (it->tag == 8 && !(it->flags & 4) && key_page(first) && h->nkf < KF_MAX && it->rsize && it->rsize <= 32 && it->rcount) {
        struct kfield *f = &h->kf[h->nkf++];
        memset(f, 0, sizeof *f);
        f->rid = (uint8_t)it->rid;
        f->var = (uint8_t)!!(it->flags & 2);
        f->size = (uint8_t)it->rsize;
        f->bit = it->bit;
        f->count = (uint16_t)(it->rcount > 1024 ? 1024 : it->rcount);
        f->lmin = it->lmin;
        f->lmax = it->lmax;
        if (it->nu > 0 && it->nu <= KF_LIST && !it->have_range) {
            f->nlist = (uint8_t)it->nu;
            for (int k = 0; k < it->nu; k++) f->list[k] = it->usages[k];
        } else if (it->have_range) {
            f->umin = it->umin; f->umax = it->umax;
        } else {
            f->umin = f->umax = first;
        }
        return;
    }
    if (it->tag != 8) return;
    /* the pointer: buttons, X, Y, wheel, pan; a digitizer's tip switch */
    for (uint32_t k = 0; k < it->rcount; k++) {
        uint32_t u = item_usage(it, k);
        uint16_t at = (uint16_t)(it->bit + k * it->rsize);
        if (ptr_rid >= 0 && (int)it->rid != ptr_rid) continue;
        struct hfield f = { at, (uint8_t)(it->rsize > 32 ? 32 : it->rsize), it->lmin, it->lmax };
        if (u >> 16 == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 8) {
            if ((u & 0xFFFF) == 1) h->fb = f;
            if ((u & 0xFFFF) > h->nbtn) h->nbtn = (uint8_t)(u & 0xFFFF);
        } else if (u == 0xD0042 && tip_rid < 0) {          /* digitizer Tip Switch */
            tip_f = f; tip_rid = (int)it->rid;
        } else if (u == 0x10030 && !h->fx.size) {
            h->fx = f; h->abs = !(it->flags & 4); ptr_rid = (int)it->rid; h->touch = it->app >> 16 == 0x0D;
        } else if (u == 0x10031 && !h->fy.size) h->fy = f;
        else if (u == 0x10038 && !h->fw.size) h->fw = f;
        else if (u == 0xC0238 && !h->fh.size) h->fh = f;
    }
}

/* Reads the descriptor's parts into h: 1 parsed (h->kind says what it is, 0 when it has no input DeviOS uses), 0 not
 * parsable.  *inputs: how many input items it has (0: an interface of feature reports only) */
static int parse_report(struct hid *h, const uint8_t *p, int n, int *inputs)
{
    ptr_rid = -1; tip_rid = -1; n_inputs = 0;
    memset(&tip_f, 0, sizeof tip_f);
    h->nkf = 0; h->nfeat = 0; h->led_have = 0; h->has_rid = 0;
    h->kind = 0;
    int items = hid_walk(h, p, n, on_item);
    if (items < 0) return 0;
    *inputs = n_inputs;
    h->rid = (uint8_t)(ptr_rid > 0 ? ptr_rid : 0);
    if (!h->fb.size && tip_f.size && tip_rid == ptr_rid) { h->fb = tip_f; h->nbtn = 1; }   /* a touch is a click */
    if (h->fx.size && h->fy.size) h->kind |= HID_PTR;
    for (int k = 0; k < h->nkf; k++) {
        uint32_t u = h->kf[k].nlist ? h->kf[k].list[0] : h->kf[k].umin;
        if (u >> 16 == PG_KEY || u >> 16 == PG_CONS) h->kind |= HID_KBD;
    }
    if (!(h->kind & HID_KBD)) h->nkf = 0;       /* ASUS's hotkeys alone make no keyboard */
    return 1;
}

/* the boot protocol's keyboard report, as fields: 8 modifier bits, then six key indices after a reserved byte */
static void boot_kbd_fields(struct hid *h)
{
    memset(h->kf, 0, sizeof h->kf[0] * 2);
    h->kf[0].var = 1; h->kf[0].size = 1; h->kf[0].bit = 0; h->kf[0].count = 8;
    h->kf[0].umin = PG_KEY << 16 | 0xE0; h->kf[0].umax = PG_KEY << 16 | 0xE7;
    h->kf[0].lmin = 0; h->kf[0].lmax = 1;
    h->kf[1].var = 0; h->kf[1].size = 8; h->kf[1].bit = 16; h->kf[1].count = 6;
    h->kf[1].umin = PG_KEY << 16; h->kf[1].umax = PG_KEY << 16 | 0xFF;
    h->kf[1].lmin = 0; h->kf[1].lmax = 255;
    h->nkf = 2;
    h->has_rid = 0;
    h->led_have = 1; h->led_rid = 0; h->led_len = 1; h->led_bit[0] = 0; h->led_bit[1] = 1;
}

static uint32_t getbits(const uint8_t *r, int n, uint32_t bit, int size)
{
    if (!size || (bit + (uint32_t)size + 7) / 8 > (uint32_t)n) return 0;
    uint64_t v = 0;
    for (int b = 0; b < (size + (int)(bit & 7) + 7) / 8 && b < 5; b++) v |= (uint64_t)r[bit / 8 + b] << (8 * b);
    v >>= bit & 7;
    return (uint32_t)v & (size >= 32 ? 0xFFFFFFFFu : (1u << size) - 1);
}

static int32_t getf(const uint8_t *r, int n, const struct hfield *f)
{
    if (!f->size || (f->bit + f->size + 7) / 8 > n) return 0;
    uint32_t m = f->size >= 32 ? 0xFFFFFFFFu : (1u << f->size) - 1;
    uint32_t u = getbits(r, n, f->bit, f->size);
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
    if (!h->led_have || h->led_busy || h->d->gone || h->d->ep[1].halted) return;
    int idb = h->led_rid ? 1 : 0, len = h->led_len + idb;
    if (len < 1 || len > 8) return;
    uint8_t setup[8] = { 0x21, 0x09, h->led_rid, 0x02, h->in->num, 0, (uint8_t)len, 0 };   /* SET_REPORT output */
    memset(h->ledbuf, 0, 8);
    if (idb) h->ledbuf[0] = h->led_rid;
    for (int k = 0; k < 2; k++)
        if (h->leds & (1 << k)) h->ledbuf[idb + h->led_bit[k] / 8] |= (uint8_t)(1 << (h->led_bit[k] & 7));
    h->led_sent = h->leds;
    memset(&h->lx, 0, sizeof h->lx);
    h->lx.cb = led_cb;
    h->lx.ctx = h;
    if (usb_submit(&h->lx, &h->d->ep[1], 1, setup, h->ledbuf, (uint32_t)len) == 0) h->led_busy = 1;
    klog(KLOG_DEBUG, "usb: %s keyboard LEDs num %s caps %s", h->d->name, h->leds & 1 ? "on" : "off",
         h->leds & 2 ? "on" : "off");
}

static int held_has(const uint32_t *a, int n, uint32_t k)
{
    for (int i = 0; i < n; i++) if (a[i] == k) return 1;
    return 0;
}

/* the keys report `rid` holds: pkeys into out (rid << 24 | key code); -1 for a phantom (rollover) state */
static int keys_in(struct hid *h, uint8_t rid, const uint8_t *r, int n, uint32_t *out, int cap)
{
    int no = 0;
    for (int i = 0; i < h->nkf; i++) {
        const struct kfield *f = &h->kf[i];
        if (f->rid != rid) continue;
        for (uint32_t k = 0; k < f->count; k++) {
            uint32_t v = getbits(r, n, f->bit + k * f->size, f->size), u;
            if (f->var) {
                if (!v) continue;
                u = f->nlist ? (k < f->nlist ? f->list[k] : f->list[f->nlist - 1]) : f->umin + k;
                if (!f->nlist && u > f->umax) continue;
            } else {
                int32_t iv = f->lmin < 0 && f->size < 32 && (v & (1u << (f->size - 1))) ? (int32_t)(v | ~((1u << f->size) - 1)) : (int32_t)v;
                if (iv < f->lmin || iv > f->lmax) continue;            /* nothing in this slot */
                uint32_t ix = (uint32_t)(iv - f->lmin);
                if (f->nlist) { if (ix >= f->nlist) continue; u = f->list[ix]; }
                else { u = f->umin + ix; if (u > f->umax) continue; }
                if (u == (PG_KEY << 16 | 1)) return -1;               /* ErrorRollOver: too many keys */
            }
            uint16_t code = usage_key(u);
            if (!code) {
                if (u >> 16 == PG_ASUS && (u & 0xFFFF))
                    klog(KLOG_DEBUG, "usb: %s ASUS hotkey %02x has no key in DeviOS", h->d->name, (unsigned)(u & 0xFFFF));
                continue;
            }
            uint32_t pk = (uint32_t)rid << 24 | code;
            if (no < cap && !held_has(out, no, pk)) out[no++] = pk;
        }
    }
    return no;
}

static void kbd_report(struct hid *h, uint8_t rid, const uint8_t *r, int n)
{
    uint32_t now[PRESS_MAX];
    int nn = keys_in(h, rid, r, n, now, PRESS_MAX);
    if (nn < 0) return;
    /* releases: what this report ID held and holds no more */
    int k = 0;
    for (int i = 0; i < h->nheld; i++) {
        uint32_t pk = h->held[i];
        if ((uint8_t)(pk >> 24) == rid && !held_has(now, nn, pk)) { input_push_key((uint16_t)(pk & 0xFFFF), 0, INPUT_SRC_USB); continue; }
        h->held[k++] = pk;
    }
    h->nheld = (uint8_t)k;
    /* presses: modifiers first, so a key pressed with Shift in the same report types the capital */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < nn; i++) {
            uint16_t code = (uint16_t)(now[i] & 0xFFFF);
            int mod = code >= KEY_LEFTCTRL && code <= KEY_RIGHTMETA;
            if (mod != !pass || held_has(h->held, h->nheld, now[i])) continue;
            if (h->nheld >= PRESS_MAX) break;
            h->held[h->nheld++] = now[i];
            input_push_key(code, 1, INPUT_SRC_USB);
        }
    uint16_t m = input_mods();
    h->leds = (uint8_t)((m & MOD_NUM ? 1 : 0) | (m & MOD_CAPS ? 2 : 0));
    if (h->leds != h->led_sent) led_send(h);
}

/* the input layer keeps one button
 * state for the computer, and each pointer's report set it to that device's own buttons.  With two pointers (a gaming mouse and
 * a Razer mouse mat that is also a "mouse", or a mouse's second interface) a button held on one was let go by every report of
 * the other and pressed again by the next of its own: a click each time.  So each pointer's buttons are kept here, by device,
 * and the input layer gets them all together.  A table of its own (not in struct hid, which a live swap keeps the same size). */
#define PTR_BTN_MAX 16
static struct { const struct hid *h; uint8_t btn; } ptr_btns[PTR_BTN_MAX];
static uint8_t ptr_merge(const struct hid *h, uint8_t btn, int gone)
{
    int at = -1, free_at = -1;
    for (int i = 0; i < PTR_BTN_MAX; i++) {
        if (ptr_btns[i].h == h) at = i;
        else if (!ptr_btns[i].h && free_at < 0) free_at = i;
    }
    if (gone) { if (at >= 0) { ptr_btns[at].h = 0; ptr_btns[at].btn = 0; } }
    else if (at >= 0) ptr_btns[at].btn = btn;
    else if (free_at >= 0) { ptr_btns[free_at].h = h; ptr_btns[free_at].btn = btn; }
    else return btn;                                    /* more pointers than the table: as before */
    uint8_t all = 0;
    for (int i = 0; i < PTR_BTN_MAX; i++) if (ptr_btns[i].h) all |= ptr_btns[i].btn;
    return all;
}

static void ptr_report(struct hid *h, uint8_t rid, const uint8_t *r, int n)
{
    if (h->boot) {
        if (n < 3) return;
        input_push_mouse_rel((int8_t)r[1], (int8_t)r[2], n > 3 ? (int8_t)r[3] : 0, 0, ptr_merge(h, r[0] & 7, 0), INPUT_SRC_USB);
        return;
    }
    if (h->has_rid && rid != h->rid) return;
    uint8_t btn = 0;
    for (int b = 0; b < h->nbtn && b < 8 && h->fb.size; b++) {
        struct hfield f = h->fb;
        f.bit = (uint16_t)(f.bit + b * f.size);
        f.lmin = 0;
        if (getf(r, n, &f)) btn |= (uint8_t)(1 << b);
    }
    uint8_t all = ptr_merge(h, btn, 0);                 /* click-burst: every pointer's buttons together */
    int32_t x = getf(r, n, &h->fx), y = getf(r, n, &h->fy);
    int32_t w = getf(r, n, &h->fw), hw = getf(r, n, &h->fh);
    if (h->abs) {
        int64_t rx = (int64_t)h->fx.lmax - h->fx.lmin + 1, ry = (int64_t)h->fy.lmax - h->fy.lmin + 1;
        if (rx <= 0 || ry <= 0) return;
        int sx = (int)((int64_t)(x - h->fx.lmin) * vga_w / rx), sy = (int)((int64_t)(y - h->fy.lmin) * vga_h / ry);
        if (h->touch && !btn) { sx = h->tx; sy = h->ty; }
        else { h->tx = (int16_t)sx; h->ty = (int16_t)sy; }
        input_push_mouse_abs(KCLAMP(sx, 0, vga_w - 1), KCLAMP(sy, 0, vga_h - 1), w, all, INPUT_SRC_USB);
    } else {
        input_push_mouse_rel(x, y, w, hw, all, INPUT_SRC_USB);
    }
}

static void hid_report(struct hid *h, const uint8_t *r, int n)
{
    uint8_t rid = 0;
    if (h->has_rid && h->mode == MODE_REPORT) {
        if (n < 1) return;
        rid = r[0];
        r++; n--;
    }
    if (h->kind & HID_KBD) kbd_report(h, rid, r, n);
    if (h->kind & HID_PTR) ptr_report(h, rid, r, n);
}

static void hid_arm(struct hid *h);

static void hid_cb(struct usb_xfer *x)
{
    struct hid *h = x->ctx;
    h->running = 0;
    if (h->d->gone || x->status == -ENODEV || x->status == -ECANCELED) return;
    if (x->status) {
        h->last_cc = x->cc;
        h->last_status = x->status;
        h->in->want_service = 1;
        usb_service_kick();
        return;
    }
    h->errors = 0;
    if (!h->seen) {                             /* its ID and length only: a report is what the owner types */
        h->seen = 1;
        if (h->has_rid && h->mode == MODE_REPORT && x->actual)
            klog(KLOG_INFO, "usb: %s interface %u: reports arrive (the first: report %u, %u bytes)", h->d->name,
                 h->in->num, h->buf[0], (unsigned)x->actual);
        else
            klog(KLOG_INFO, "usb: %s interface %u: reports arrive (the first: %u bytes)", h->d->name, h->in->num,
                 (unsigned)x->actual);
    }
    hid_report(h, h->buf, (int)x->actual);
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

/* its descriptors come (control
 * transfers through the TT work), but in most starts not one interrupt transfer of either interface ever completes, typed
 * or not, with the same usb-hid code that had its keys on other starts.  So a keyboard behind a TT is read at once by
 * GET_REPORT (input) on its control endpoint, one request after the other, each report as if it came from the interrupt
 * endpoint, and is asked for its report every 500 ms (SET_IDLE) meanwhile.  An interrupt report within 1.5 s: that endpoint
 * is served, the reading by GET_REPORT stops.  None: the reading goes on.  Either way the idle rate goes back to 0.  Nothing
 * waits for it (a probe that waited paused a live reload of usb-hid for 4 s).  The interrupt endpoint stays armed: should it
 * come to life later, the reading stops then; meanwhile the same state twice presses nothing twice (kbd_report works on the
 * state). */
static void poll_send(struct hid *h);

static void poll_cb(struct usb_xfer *x)
{
    struct hid *h = x->ctx;
    int was_idle = h->px_idle;
    h->poll_busy = 0;
    h->px_idle = 0;
    if (h->d->gone || x->status == -ENODEV || x->status == -ECANCELED) return;
    if (x->status) {
        if (++h->poll_errs >= 8) {
            h->poll = h->idle_pending = 0;
            klog(KLOG_WARN, "usb: %s interface %u: GET_REPORT keeps failing (%s): the keyboard is not read", h->d->name,
                 h->in->num, kstrerror(x->status));
            return;
        }
        h->in->want_service = 1;                /* hid_service mends EP0 and asks again */
        usb_service_kick();
        return;
    }
    h->poll_errs = 0;
    if (was_idle) h->idle_pending = 0;
    else if (x->actual && h->poll) {
        hid_report(h, h->pbuf, (int)x->actual);
        if (!h->poll_seen && h->nheld) {        /* that keys come, never which */
            h->poll_seen = 1;
            klog(KLOG_INFO, "usb: %s interface %u: keys arrive through GET_REPORT", h->d->name, h->in->num);
        }
    }
    if (h->poll && h->seen) {                   /* the interrupt endpoint brings reports: it alone from now on */
        h->poll = h->idle_pending = 0;
        if (h->tt_test) h->idle_pending = 1;
        h->tt_test = 0;
        klog(KLOG_INFO, "usb: %s interface %u: behind the hub's TT, its interrupt reports come", h->d->name, h->in->num);
    } else if (h->tt_test && clock_ms() > h->tt_end) {
        h->tt_test = 0;
        h->idle_pending = 1;
        klog(KLOG_WARN, "usb: %s interface %u: behind the hub's TT, no interrupt report in 1.5 s at a 500 ms idle rate: "
             "that endpoint is not served; read by GET_REPORT on the control endpoint (%u report%s)", h->d->name,
             h->in->num, h->npoll_rid ? h->npoll_rid : 1, h->npoll_rid > 1 ? "s" : "");
    }
    poll_send(h);
}

static void poll_send(struct hid *h)
{
    if ((!h->poll && !h->idle_pending) || h->poll_busy || h->d->gone || h->d->ep[1].halted) return;
    uint8_t setup[8] = { 0x21, 0x0A, 0, 0, h->in->num, 0, 0, 0 };          /* SET_IDLE 0 */
    uint32_t len = 0;
    if (h->idle_pending) h->px_idle = 1;
    else {
        uint8_t rid = h->npoll_rid ? h->poll_rid[h->poll_i++ % h->npoll_rid] : 0;
        uint8_t g[8] = { 0xA1, 0x01, rid, 0x01, h->in->num, 0, 64, 0 };    /* GET_REPORT, input report rid */
        memcpy(setup, g, 8);
        len = 64;
    }
    memset(&h->px, 0, sizeof h->px);
    h->px.cb = poll_cb;
    h->px.ctx = h;
    if (usb_submit(&h->px, &h->d->ep[1], 1, setup, len ? h->pbuf : 0, len) == 0) h->poll_busy = 1;
    else h->px_idle = 0;
}

static void tt_start(struct hid *h)
{
    if (!(h->pbuf = usb_dma(64))) return;
    h->npoll_rid = 0;
    for (int i = 0; i < h->nkf && h->has_rid && h->mode == MODE_REPORT; i++) {
        int k;
        for (k = 0; k < h->npoll_rid && h->poll_rid[k] != h->kf[i].rid; k++) { }
        if (k == h->npoll_rid && h->npoll_rid < 4) h->poll_rid[h->npoll_rid++] = h->kf[i].rid;
    }
    /* SET_IDLE 500 ms: a keyboard that refuses it is read by GET_REPORT until an interrupt report comes */
    h->tt_test = usb_control(h->d, 0x21, 0x0A, 125 << 8, h->in->num, 0, 0, 1000) >= 0;
    h->tt_end = clock_ms() + 1500;
    h->poll = 1;
    poll_send(h);
}

/* the xHCI completion codes a HID endpoint can end with (usbcore does not export its table) */
static const char *cc_name(int cc)
{
    switch (cc) {
    case 0: return "no completion code (the transfer did not start)";
    case 2: return "data buffer error";
    case 3: return "babble";
    case 4: return "transaction error";
    case 5: return "TRB error";
    case 6: return "stall";
    case 13: return "short packet";
    case 21: return "ring underrun";
    case 22: return "ring overrun";
    case 23: return "missed service";
    case 26: case 27: return "stopped";
    }
    return "an error";
}

/* ----------------------------------------------------------------- driver */
static const char *kind_name(const struct hid *h)
{
    if ((h->kind & (HID_KBD | HID_PTR)) == (HID_KBD | HID_PTR)) return "keyboard and pointer";
    return h->kind & HID_KBD ? "keyboard" : h->touch ? "touchscreen" : h->abs ? "tablet" : "mouse";
}

static int set_protocol(struct hid *h, int report)
{
    return usb_control(h->d, 0x21, 0x0B, (uint16_t)report, h->in->num, 0, 0, 1000);
}

static void use_boot_kbd(struct hid *h)
{
    h->kind = HID_KBD;
    h->mode = MODE_BOOT;
    h->boot = 1;
    boot_kbd_fields(h);
    set_protocol(h, 0);
}

/* what the keyboard's descriptor gave, for the log: "6-key array, 104-key bitmap, consumer keys, ASUS hotkeys, LEDs" */
static void kbd_summary(const struct hid *h, char *s, int cap)
{
    int arr = 0, bitmap = 0, cons = 0, asus = 0, k = 0;
    for (int i = 0; i < h->nkf; i++) {
        const struct kfield *f = &h->kf[i];
        uint32_t pg = (f->nlist ? f->list[0] : f->umin) >> 16;
        if (pg == PG_KEY && f->var && f->count > 8) bitmap += f->count;
        else if (pg == PG_KEY && !f->var) arr += f->count;
        else if (pg == PG_CONS) cons = 1;
        else if (pg == PG_ASUS) asus = 1;
    }
    s[0] = 0;
    if (arr) k += ksnprintf(s + k, (size_t)(cap - k), "%d-key array", arr);
    if (bitmap && k < cap) k += ksnprintf(s + k, (size_t)(cap - k), "%s%d-key bitmap", k ? ", " : "", bitmap);
    if (cons && k < cap) k += ksnprintf(s + k, (size_t)(cap - k), "%sconsumer keys", k ? ", " : "");
    if (asus && k < cap) k += ksnprintf(s + k, (size_t)(cap - k), "%sASUS hotkeys", k ? ", " : "");
    if (h->led_have && k < cap) k += ksnprintf(s + k, (size_t)(cap - k), "%sLEDs", k ? ", " : "");
    if (h->has_rid && k < cap) ksnprintf(s + k, (size_t)(cap - k), "%sreport IDs", k ? ", " : "");
}

/* ASUS keyboards: the greeting on each of the feature reports 5a, 5d, 5e the descriptor has (hid-asus sends the same) */
static void asus_greet(struct hid *h)
{
    static const uint8_t greet[] = { 'A', 'S', 'U', 'S', ' ', 'T', 'e', 'c', 'h', '.', 'I', 'n', 'c', '.', 0 };
    static const uint8_t ids[] = { 0x5A, 0x5D, 0x5E };
    if (get_le16(h->d->dd + 8) != 0x0B05) return;
    for (unsigned i = 0; i < sizeof ids; i++) {
        int k;
        for (k = 0; k < h->nfeat && h->feat_rid[k] != ids[i]; k++) { }
        if (k == h->nfeat) continue;
        int len = 1 + h->feat_len[k];
        if (len < 1 + (int)sizeof greet) len = 1 + (int)sizeof greet;
        if (len > 64) len = 64;
        uint8_t b[64];
        memset(b, 0, sizeof b);
        b[0] = ids[i];
        memcpy(b + 1, greet, sizeof greet);
        int r = usb_control(h->d, 0x21, 0x09, (uint16_t)(0x0300 | ids[i]), h->in->num, b, (uint16_t)len, 1000);
        klog(KLOG_INFO, "usb: %s interface %u: ASUS keyboard: the greeting on feature report %02x (%d bytes): %s",
             h->d->name, h->in->num, ids[i], len, r < 0 ? kstrerror(r) : "taken");
    }
}

#include "lights_native.inc"

static int hid_probe(struct usb_dev *d, struct usb_intf *in)
{
    int light_kind = light_kind_for(d, in);
    if (in->cls != 3 && !(light_kind == LIGHT_AURA && in->cls == 0xff)) return -ENODEV;
    struct usb_ep *ep = usb_find_ep(d, in, 3, 1);
    if (!ep || !ep->mps) {
        if (light_kind == LIGHT_AURA && in->cls == 0xff) {
            struct hid *h = kzalloc(sizeof *h);
            if (!h) return -ENOMEM;
            h->d = d; h->in = in; h->light_kind = light_kind;
            in->priv = h;
            light_init(h);
            return 0;
        }
        return -ENODEV;
    }
    struct hid *h = kzalloc(sizeof *h);
    if (!h) return -ENOMEM;
    in->priv = h;
    h->d = d; h->in = in; h->ep = ep;
    h->light_kind = light_kind;
    h->blen = ep->mps > 64 ? 64 : ep->mps;
    h->buf = usb_dma(64);
    h->ledbuf = usb_dma(8);
    if (!h->buf || !h->ledbuf) return -ENOMEM;
    int boot_kbd = in->sub == 1 && in->proto == 1, boot_mouse = in->sub == 1 && in->proto == 2;
    const char *m = kcmdline_get("usbhid.mode");
    int ok = 0, inputs = -1;
    if (boot_kbd && m && !strcmp(m, "boot")) {
        use_boot_kbd(h);
        ok = 1;
    } else {
        uint16_t rlen = 0;
        const uint8_t *p = in->desc, *end = in->desc + in->desc_len;
        for (p += p[0]; p + 9 <= end && p[0] >= 2; p += p[0])
            if (p[1] == USB_DT_HID && p[6] == USB_DT_REPORT) { rlen = get_le16(p + 7); break; }
        if (rlen && rlen <= 4096) {
            uint8_t *rd = kmalloc(rlen);
            if (rd) {
                int r = usb_control(d, 0x81, USB_REQ_GET_DESCRIPTOR, USB_DT_REPORT << 8, in->num, rd, rlen, 1000);
                if (r > 0) ok = parse_report(h, rd, r, &inputs) && h->kind;
                for (int o = 0; o < r; o += 32) {                   /* for loglevel=7: new devices */
                    char hx[65];
                    int k = 0;
                    for (int j = o; j < r && j < o + 32; j++) {
                        hx[k++] = "0123456789abcdef"[rd[j] >> 4];
                        hx[k++] = "0123456789abcdef"[rd[j] & 15];
                    }
                    hx[k] = 0;
                    klog(KLOG_DEBUG, "usb: %s interface %u report descriptor %03x: %s", d->name, in->num, o, hx);
                }
                kmfree(rd);
            }
        }
        if (ok) {
            /* No GET_PROTOCOL and no SET_PROTOCOL here, as Linux's usbhid: a device fresh from its reset is in the report
             * protocol.
             * Every start where that request went out had no key, every start without it had keys. */
            h->mode = MODE_REPORT;
        } else if (inputs == 0) {
            if (light_kind) {
                light_init(h);
                return 0;
            }
            klog(KLOG_INFO, "usb: %s HID interface %u: no input reports (lighting or settings only): left alone",
                 d->name, in->num);
            return -ENODEV;
        } else if (boot_kbd) {
            use_boot_kbd(h);
        } else if (boot_mouse) {
            h->kind = HID_PTR;
            h->boot = 1;
            h->mode = MODE_BOOT;
            set_protocol(h, 0);
        } else {
            klog(KLOG_INFO, "usb: %s HID interface %u: not a keyboard or pointer, ignored", d->name, in->num);
            return -ENODEV;
        }
    }
    usb_control(d, 0x21, 0x0A, 0, in->num, 0, 0, 1000);            /* SET_IDLE 0 (may stall) */
    /* usbfix: an endpoint the controller still has (a reload of usb-hid) is dropped and added again, as Linux
     * reconfigures one; a fresh one is only added */
    int had = ep->ring.trb != 0;
    if (usb_ep_open(d, in, ep) || xhci_configure_ep(d, had ? 1u << ep->dci : 0, 1u << ep->dci)) return -EIO;
    if (h->kind & HID_KBD) {
        char s[96];
        kbd_summary(h, s, sizeof s);
        klog(KLOG_INFO, "usb: %s interface %u: keyboard (%s protocol: %s; endpoint %02x, %u bytes)", d->name, in->num,
             h->mode == MODE_BOOT ? "boot" : "report", s, ep->addr, ep->mps);
    }
    if (h->kind & HID_PTR)
        klog(KLOG_INFO, "usb: %s %s (%s%s%s, %u buttons)", d->name, h->kind & HID_KBD ? "pointer" : kind_name(h),
             h->boot ? "boot protocol" : h->abs ? "absolute" : "relative", h->fw.size ? ", wheel" : "",
             h->fh.size ? ", pan" : "", h->boot ? 3 : h->nbtn);
    if (h->kind & HID_KBD) asus_greet(h);
    light_init(h);
    hid_arm(h);
    if ((h->kind & HID_KBD) && d->tt_slot) tt_start(h);
    return 0;
}

static void hid_service(struct usb_dev *d, struct usb_intf *in)
{
    struct hid *h = in->priv;
    if (!h) return;
    if (d->ep[1].halted) xhci_ep_recover(&d->ep[1]);
    if ((h->poll || h->idle_pending) && !h->poll_busy) poll_send(h);
    if (h->ep->halted || !h->running) {
        if (!h->errors)
            klog(KLOG_WARN, "usb: %s interface %u (%s, endpoint %02x): a transfer failed: %s (%s); cleared, again",
                 d->name, in->num, kind_name(h), h->ep->addr, cc_name(h->last_cc), kstrerror(h->last_status));
        if (++h->errors > 8) {
            /* a boot keyboard that fails in the report protocol: once more in the boot protocol */
            if ((h->kind & HID_KBD) && h->mode == MODE_REPORT && !h->tried_boot && in->sub == 1 && in->proto == 1) {
                h->tried_boot = 1;
                klog(KLOG_WARN, "usb: %s interface %u: the keyboard keeps failing in the report protocol (%s): "
                     "the boot protocol instead", d->name, in->num, cc_name(h->last_cc));
                for (int i = 0; i < h->nheld; i++) input_push_key((uint16_t)(h->held[i] & 0xFFFF), 0, INPUT_SRC_USB);
                h->nheld = 0;
                if (h->ep->halted) usb_clear_halt(d, h->ep);
                use_boot_kbd(h);
                h->errors = 0;
                hid_arm(h);
                return;
            }
            if (h->errors == 9) klog(KLOG_WARN, "usb: %s interface %u HID endpoint %02x keeps failing (%s): stopped",
                                     d->name, in->num, h->ep->addr, cc_name(h->last_cc));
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
        if (h->poll_busy) { h->px.cb = 0; xhci_abort_xfer(&h->px); h->poll_busy = 0; }
        h->poll = h->idle_pending = 0;
    }
    for (int i = 0; i < h->nheld; i++) input_push_key((uint16_t)(h->held[i] & 0xFFFF), 0, INPUT_SRC_USB);
    h->nheld = 0;
    if (h->kind & HID_PTR)                              /* click-burst: its buttons leave the others' (none stays held) */
        input_push_mouse_rel(0, 0, 0, 0, ptr_merge(h, 0, 1), INPUT_SRC_USB);   /* nothing is sent when nothing changes */
}

static void hid_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct hid *h = in->priv;
    if (!h) return;
    usb_dmafree(h->buf, 64);
    usb_dmafree(h->ledbuf, 8);
    if (h->pbuf) usb_dmafree(h->pbuf, 64);
    kmfree(h);
    in->priv = 0;
}

const struct usb_driver usb_hid_driver = { "usbhid", hid_probe, hid_detach, hid_release, hid_service };

#ifdef MODULE
#include "module.h"
#include "drvmod.h"
MOD_EXPORT(lights_usb_command)
MOD_EXPORT(lights_usb_has_kbd)
static int hid_init(struct module *self) { ptext_add(&lights_file, self); usb_add_driver_mod(&usb_hid_driver, self); return 0; }
static void hid_exit(struct module *self, int handover) { (void)self; (void)handover; usb_del_driver(&usb_hid_driver); }
MOD_INFO_BEGIN("usb-hid", "1.1", "USB keyboards, mice, tablets and touchscreens (HID)")
    .depends = "usbcore",                /* the USB core is a module */
    .nusb = 1, .usb = { { MOD_ANY_ID, MOD_ANY_ID, 3, MOD_ANY_CLASS, 0 } },
    .init = hid_init,
    .exit = hid_exit,
MOD_INFO_END
#endif
