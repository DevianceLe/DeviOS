/* hid_tp.c -- part of i2c-hid (i2c_hid_mod.c includes it): a touchpad's HID report descriptor, and its reports into
 * DeviOS's pointer (input.h).  Written from the public HID specifications (HID 1.11, the HID Usage Tables) and
 * Microsoft's description of a Windows Precision Touchpad (PTP): no code borrowed.
 *
 * THE DESCRIPTOR (tp_parse) gives, when it has them:
 *   - the touchpad's input report (application Digitizer / Touch Pad, 0x0D:0x05): per finger collection (0x0D:0x22)
 *     its tip switch, confidence, contact id, X and Y; the contact count, the pad's buttons, the scan time; X's and
 *     Y's physical size (Physical Minimum/Maximum, Unit, Unit Exponent), so a millimetre on the pad is a millimetre;
 *   - the feature report with Input Mode (0x0D:0x52, in Device Configuration 0x0D:0x0E): 3 switches the pad from its
 *     mouse emulation to reporting fingers; Surface Switch and Button Switch (0x0D:0x57/0x58) to 1 (both on);
 *   - a mouse collection (Generic Desktop / Mouse): buttons, relative X and Y, wheel: what the pad sends before Input
 *     Mode is set, the fallback when it has no touchpad collection or will not switch.
 *
 * THE GESTURES (tp_frame, tp_tick), on the fingers whose tip is down and whose confidence is not 0 (a palm):
 *   - one finger moves the pointer: millimetres times a speed that grows with the finger's speed (TP_* below;
 *     i2chid.speed=PERCENT on the command line scales it);
 *   - a tap (down and up within TP_TAP_MS, moved less than TP_TAP_UM): one finger the left button, two the right, three
 *     the middle one.  The left button of a tap is let go TP_DRAG_MS later, or, if a finger comes down again before
 *     that, when that finger lifts: tap, then touch and move, drags;
 *   - two fingers moving together scroll (natural: the page follows the fingers), one wheel step per TP_SCROLL_UM;
 *   - the pad's own button (a clickpad's press): the right button when two fingers are down or the finger is in the
 *     bottom right corner (the right 45 %, the bottom 25 %), else the left; the pointer still moves with one finger.
 * A report frame may come in several reports (the pad's hybrid mode: the contact count in the first, 0 in the rest). */

#define TP_FINGERS     5
#define TP_TAP_MS      180
#define TP_DRAG_MS     180
#define TP_TAP_UM      1500        /* a tap moves less than 1.5 mm */
#define TP_SCROLL_UM   2000        /* a wheel step per 2 mm of two fingers */
#define TP_PX_PER_MM   7           /* at 1920 pixels across, slow; up to 4 times that when fast */

#ifndef INPUT_SRC_I2C
#define INPUT_SRC_I2C  5           /* input.h has no I2C source; nothing in DeviOS reads the source of a pointer event */
#endif

struct tp_field { uint16_t bit; uint8_t size; int32_t lmin, lmax; };
struct tp_finger_f { struct tp_field tip, conf, id, x, y; };

struct tp_desc {
    int has_rid;
    /* the touchpad's input report */
    int ptp_rid;                    /* -1: none */
    int nslots;
    struct tp_finger_f f[TP_FINGERS];
    struct tp_field count, btn[3], scan;
    int32_t x_upm, y_upm;           /* logical units per mm, times 256 */
    int32_t xmin, xmax, ymin, ymax; /* the first finger's X and Y ranges */
    /* Input Mode and the switches (features) */
    int mode_rid, mode_len;         /* mode_len: the feature report's bytes after its ID */
    struct tp_field mode;
    int sel_rid, sel_len;
    struct tp_field surface, button;
    /* the mouse collection */
    int mouse_rid;
    struct tp_field mbtn[3], mx, my, mwheel;
};

struct tp_contact { int id, tip, conf, x, y; };

struct tp_state {
    const struct tp_desc *d;
    int px_per_mm256;               /* the slow speed, pixels per mm times 256 */
    /* the frame being put together */
    struct tp_contact fr[TP_FINGERS * 2];
    int nfr, want;
    int frame_btn;
    /* the last frame */
    struct tp_contact last[TP_FINGERS * 2];
    int nlast;
    uint64_t last_ms;
    /* a touch, from the first finger down to the last up */
    int touching, maxf, used_button;
    uint64_t t_down;
    int64_t travel_um;              /* the most any finger moved, from where it came down */
    int sx[TP_FINGERS * 2], sy[TP_FINGERS * 2], sid[TP_FINGERS * 2], ns;
    /* output */
    uint8_t buttons;                /* held: INPUT_BTN_* */
    uint8_t pad_btn;                /* the pad's button as last reported, and which button it pressed */
    uint8_t pad_as;
    int tap_hold;                   /* a tap's left button is held until tap_release_ms */
    uint64_t tap_release_ms;
    int dragging;
    int rem_x, rem_y;               /* sub-pixel remainders, 1/256 pixel */
    int64_t scroll_x, scroll_y;     /* um */
    uint32_t frames, taps, scrolls;
};

/* ------------------------------------------------------------------ the descriptor */
static int32_t tp_sext(uint32_t v, int bytes)
{
    if (bytes == 1) return (int8_t)v;
    if (bytes == 2) return (int16_t)v;
    return (int32_t)v;
}

/* logical units per mm times 256 from a field's physical size; 0 when the descriptor does not say */
static int32_t tp_upm(int32_t lmin, int32_t lmax, int32_t pmin, int32_t pmax, uint32_t unit, int32_t uexp)
{
    int64_t lr = (int64_t)lmax - lmin, pr = (int64_t)pmax - pmin;
    if (lr <= 0 || pr <= 0) return 0;
    int64_t um;                                     /* the physical range in micrometres */
    if ((unit & 0xFF) == 0x11) um = pr * 10000;     /* SI linear, centimetres */
    else if ((unit & 0xFF) == 0x13) um = pr * 25400; /* English linear, inches */
    else return 0;
    if (uexp & 8) uexp -= 16;                       /* a 4-bit two's complement */
    for (; uexp < 0; uexp++) um /= 10;
    for (; uexp > 0; uexp--) um *= 10;
    if (um < 10000 || um > 1000000) return 0;       /* 1 cm .. 1 m: anything else is a mistake */
    return (int32_t)(lr * 1000 * 256 / um);
}

static void tp_set(struct tp_field *f, uint16_t bit, uint32_t size, int32_t lmin, int32_t lmax)
{
    if (f->size) return;                            /* the first one wins */
    f->bit = bit;
    f->size = (uint8_t)(size > 32 ? 32 : size);
    f->lmin = lmin;
    f->lmax = lmax;
}

/* Reads a report descriptor into d.  1 when it has a touchpad report or a mouse report, else 0. */
static int tp_parse(struct tp_desc *d, const uint8_t *p, int n)
{
    uint32_t page = 0, rsize = 0, rcount = 0, rid = 0, unit = 0;
    int32_t lmin = 0, lmax = 0, pmin = 0, pmax = 0, uexp = 0;
    uint32_t usages[16], umin = 0, umax = 0;
    int nu = 0, have_range = 0;
    uint32_t gstack[2][9];
    int gsp = 0;
    int depth = 0, app = -1, finger = -1, in_finger = -1;   /* in_finger: the depth of the finger collection we are in */
    uint32_t app_usage = 0;
    static uint16_t bits[3][256];
    memset(bits, 0, sizeof bits);
    memset(d, 0, sizeof *d);
    d->ptp_rid = d->mode_rid = d->sel_rid = d->mouse_rid = -1;
    for (int i = 0; i < n; ) {
        uint8_t pre = p[i++];
        if (pre == 0xFE) { if (i + 1 < n) i += 2 + p[i]; else break; continue; }
        int sz = pre & 3;
        if (sz == 3) sz = 4;
        if (i + sz > n) break;
        uint32_t v = 0;
        for (int k = 0; k < sz; k++) v |= (uint32_t)p[i + k] << (8 * k);
        i += sz;
        int type = (pre >> 2) & 3, tag = pre >> 4;
        if (type == 1) {
            switch (tag) {
            case 0: page = v; break;
            case 1: lmin = tp_sext(v, sz); break;
            case 2: lmax = tp_sext(v, sz); if (lmax < lmin) lmax = (int32_t)v; break;
            case 3: pmin = tp_sext(v, sz); break;
            case 4: pmax = tp_sext(v, sz); if (pmax < pmin) pmax = (int32_t)v; break;
            case 5: uexp = (int32_t)(v & 15); break;
            case 6: unit = v; break;
            case 7: rsize = v; break;
            case 8: rid = v; if (rid) d->has_rid = 1; break;
            case 9: rcount = v; break;
            case 10: if (gsp < 2) { uint32_t *s = gstack[gsp++]; s[0] = page; s[1] = (uint32_t)lmin; s[2] = (uint32_t)lmax; s[3] = rsize; s[4] = rcount; s[5] = rid; s[6] = (uint32_t)pmin; s[7] = (uint32_t)pmax; s[8] = unit; } break;
            case 11: if (gsp > 0) { uint32_t *s = gstack[--gsp]; page = s[0]; lmin = (int32_t)s[1]; lmax = (int32_t)s[2]; rsize = s[3]; rcount = s[4]; rid = s[5]; pmin = (int32_t)s[6]; pmax = (int32_t)s[7]; unit = s[8]; } break;
            }
            continue;
        }
        if (type == 2) {
            uint32_t u = sz == 4 ? v : (page << 16 | v);
            if (tag == 0 && nu < 16) usages[nu++] = u;
            else if (tag == 1) { umin = u; have_range = 1; }
            else if (tag == 2) { umax = u; have_range = 1; }
            continue;
        }
        if (type != 0) continue;
        if (tag == 10) {                            /* Collection */
            uint32_t u = nu ? usages[0] : 0;
            if (v == 1 && app < 0) { app = depth; app_usage = u; finger = -1; }
            if (v == 2 && u == 0xD0022 && app_usage == 0xD0005 && in_finger < 0) { finger++; in_finger = depth; }   /* a finger */
            depth++;
        } else if (tag == 12) {                     /* End Collection */
            if (depth > 0) depth--;
            if (depth == in_finger) in_finger = -1;
            if (depth == app) { app = -1; app_usage = 0; in_finger = -1; }
        } else if ((tag == 8 || tag == 11) && rid < 256) {
            int kind = tag == 8 ? 0 : 2;
            uint16_t at = bits[kind][rid];
            bits[kind][rid] = (uint16_t)(at + rsize * rcount);
            if (!(v & 1)) {
                for (uint32_t k = 0; k < rcount && k < 64; k++) {
                    uint32_t u = k < (uint32_t)nu ? usages[k] : have_range && umin + k <= umax ? umin + k : nu ? usages[nu - 1] : 0;
                    uint16_t b = (uint16_t)(at + k * rsize);
                    if (tag == 11) {                /* features */
                        if (u == 0xD0052 && d->mode_rid < 0) { d->mode_rid = (int)rid; tp_set(&d->mode, b, rsize, lmin, lmax); }
                        if ((u == 0xD0057 || u == 0xD0058) && (d->sel_rid < 0 || d->sel_rid == (int)rid)) {
                            d->sel_rid = (int)rid;
                            tp_set(u == 0xD0057 ? &d->surface : &d->button, b, rsize, lmin, lmax);
                        }
                        continue;
                    }
                    if (app_usage == 0xD0005) {     /* the touchpad */
                        if (d->ptp_rid >= 0 && d->ptp_rid != (int)rid) continue;
                        if (in_finger >= 0 && finger < TP_FINGERS) {
                            struct tp_finger_f *f = &d->f[finger];
                            int known = 1;
                            if (u == 0xD0042) tp_set(&f->tip, b, rsize, lmin, lmax);
                            else if (u == 0xD0047) tp_set(&f->conf, b, rsize, lmin, lmax);
                            else if (u == 0xD0051) tp_set(&f->id, b, rsize, lmin, lmax);
                            else if (u == 0x10030) {
                                tp_set(&f->x, b, rsize, lmin, lmax);
                                if (!finger) { d->x_upm = tp_upm(lmin, lmax, pmin, pmax, unit, uexp); d->xmin = lmin; d->xmax = lmax; }
                            } else if (u == 0x10031) {
                                tp_set(&f->y, b, rsize, lmin, lmax);
                                if (!finger) { d->y_upm = tp_upm(lmin, lmax, pmin, pmax, unit, uexp); d->ymin = lmin; d->ymax = lmax; }
                            } else known = 0;
                            if (known) { d->ptp_rid = (int)rid; if (finger + 1 > d->nslots) d->nslots = finger + 1; }
                        } else if (u == 0xD0054) tp_set(&d->count, b, rsize, lmin, lmax);
                        else if (u == 0xD0056) tp_set(&d->scan, b, rsize, lmin, lmax);
                        else if (u >> 16 == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 3) tp_set(&d->btn[(u & 0xFFFF) - 1], b, rsize, 0, 1);
                    } else if (app_usage == 0x10002) {  /* the mouse */
                        if (d->mouse_rid >= 0 && d->mouse_rid != (int)rid) continue;
                        int known = 1;
                        if (u >> 16 == 9 && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 3) tp_set(&d->mbtn[(u & 0xFFFF) - 1], b, rsize, 0, 1);
                        else if (u == 0x10030 && (v & 4)) tp_set(&d->mx, b, rsize, lmin, lmax);
                        else if (u == 0x10031 && (v & 4)) tp_set(&d->my, b, rsize, lmin, lmax);
                        else if (u == 0x10038) tp_set(&d->mwheel, b, rsize, lmin, lmax);
                        else known = 0;
                        if (known) d->mouse_rid = (int)rid;
                    }
                }
            }
        } else if (tag == 9 && rid < 256) {
            bits[1][rid] = (uint16_t)(bits[1][rid] + rsize * rcount);
        }
        nu = 0; have_range = 0; umin = umax = 0;
    }
    if (d->mode_rid >= 0) d->mode_len = (bits[2][d->mode_rid] + 7) / 8;
    if (d->sel_rid >= 0) d->sel_len = (bits[2][d->sel_rid] + 7) / 8;
    /* a finger without X and Y is no slot */
    while (d->nslots > 0 && !(d->f[d->nslots - 1].x.size && d->f[d->nslots - 1].y.size)) d->nslots--;
    if (!d->nslots) d->ptp_rid = -1;
    if (d->ptp_rid >= 0) {
        int32_t xr = d->xmax - d->xmin, yr = d->ymax - d->ymin;
        if (!d->x_upm) d->x_upm = xr > 0 ? (int32_t)((int64_t)xr * 256 / 100) : 256;   /* unknown: 100 mm across */
        if (!d->y_upm) d->y_upm = d->x_upm;
        if (yr <= 0) d->y_upm = d->x_upm;
    }
    if (!(d->mx.size && d->my.size)) d->mouse_rid = -1;
    return d->ptp_rid >= 0 || d->mouse_rid >= 0;
}

static uint32_t tp_bits(const uint8_t *r, int n, const struct tp_field *f)
{
    if (!f->size || (f->bit + f->size + 7) / 8 > n) return 0;
    uint64_t v = 0;
    for (int b = 0; b < (f->size + (f->bit & 7) + 7) / 8 && b < 5; b++) v |= (uint64_t)r[f->bit / 8 + b] << (8 * b);
    v >>= f->bit & 7;
    return (uint32_t)v & (f->size >= 32 ? 0xFFFFFFFFu : (1u << f->size) - 1);
}

static int32_t tp_val(const uint8_t *r, int n, const struct tp_field *f)
{
    uint32_t u = tp_bits(r, n, f);
    if (f->lmin < 0 && f->size && f->size < 32 && (u & (1u << (f->size - 1)))) return (int32_t)(u | ~((1u << f->size) - 1));
    return (int32_t)u;
}

/* ------------------------------------------------------------------ the gestures */
static void tp_init(struct tp_state *s, const struct tp_desc *d, int speed_pct)
{
    memset(s, 0, sizeof *s);
    s->d = d;
    if (speed_pct < 10 || speed_pct > 1000) speed_pct = 100;
    int w = vga_w > 0 ? vga_w : 1920;
    s->px_per_mm256 = TP_PX_PER_MM * 256 * w / 1920 * speed_pct / 100;
    if (s->px_per_mm256 < 64) s->px_per_mm256 = 64;
}

static void tp_push(struct tp_state *s, int dx, int dy, int wheel, int hwheel)
{
    input_push_mouse_rel(dx, dy, wheel, hwheel, s->buttons, INPUT_SRC_I2C);
}

static void tp_buttons(struct tp_state *s, uint8_t b)
{
    if (b == s->buttons) return;
    s->buttons = b;
    tp_push(s, 0, 0, 0, 0);
}

static void tp_click(struct tp_state *s, uint8_t b)
{
    tp_buttons(s, (uint8_t)(s->buttons | b));
    tp_buttons(s, (uint8_t)(s->buttons & ~b));
}

static int tp_find(const struct tp_contact *c, int n, int id)
{
    for (int i = 0; i < n; i++) if (c[i].id == id) return i;
    return -1;
}

/* The time goes by (each poll): a tap's held left button is let go when no finger came back in time. */
static void tp_tick(struct tp_state *s, uint64_t now)
{
    if (s->tap_hold && !s->dragging && now >= s->tap_release_ms) {
        s->tap_hold = 0;
        tp_buttons(s, (uint8_t)(s->buttons & ~INPUT_BTN_LEFT));
    }
}

/* um -> pixels with the speed curve; rem keeps the fraction */
static int tp_px(struct tp_state *s, int64_t um, int64_t speed_um_ms, int *rem)
{
    int64_t f256 = 256 + speed_um_ms * 256 / 80;            /* 1x slow, 4x at 240 um/ms (24 cm/s) and faster */
    if (f256 > 1024) f256 = 1024;
    int64_t v = um * s->px_per_mm256 / 1000 * f256 / 256 + *rem;   /* 1/256 px */
    int px = (int)(v / 256);
    *rem = (int)(v - (int64_t)px * 256);
    return px;
}

/* a whole frame: the fingers on the pad now, and whether the pad's button is down */
static void tp_frame(struct tp_state *s, const struct tp_contact *c, int nc, int btn, uint64_t now)
{
    const struct tp_desc *d = s->d;
    struct tp_contact on[TP_FINGERS * 2];
    int n = 0;
    for (int i = 0; i < nc && n < TP_FINGERS * 2; i++) if (c[i].tip && c[i].conf) on[n++] = c[i];
    s->frames++;
    int64_t dt = s->last_ms && now > s->last_ms ? (int64_t)(now - s->last_ms) : 8;
    if (dt > 100) dt = 100;
    if (n && !s->touching) {                                /* the first finger down */
        s->touching = 1;
        s->maxf = 0;
        s->used_button = 0;
        s->t_down = now;
        s->travel_um = 0;
        s->ns = 0;
        s->scroll_x = s->scroll_y = 0;
        if (s->tap_hold && now < s->tap_release_ms) s->dragging = 1;   /* tap, then down again: a drag */
    }
    if (n > s->maxf) s->maxf = n;
    if (s->dragging && n >= 2) {                            /* a second finger: no drag, but what two fingers do */
        s->dragging = 0;
        s->tap_hold = 0;
        tp_buttons(s, (uint8_t)(s->buttons & ~INPUT_BTN_LEFT));
    }
    /* how far each finger has gone from where it came down */
    for (int i = 0; i < n; i++) {
        int k = -1;
        for (int j = 0; j < s->ns; j++) if (s->sid[j] == on[i].id) k = j;
        if (k < 0 && s->ns < TP_FINGERS * 2) { k = s->ns++; s->sid[k] = on[i].id; s->sx[k] = on[i].x; s->sy[k] = on[i].y; }
        if (k < 0) continue;
        int64_t ux = (int64_t)(on[i].x - s->sx[k]) * 1000 * 256 / d->x_upm, uy = (int64_t)(on[i].y - s->sy[k]) * 1000 * 256 / d->y_upm;
        if (ux < 0) ux = -ux;
        if (uy < 0) uy = -uy;
        if (ux + uy > s->travel_um) s->travel_um = ux + uy;
    }
    /* the pad's button */
    if (btn && !s->pad_btn) {
        int right = n >= 2;
        if (!right && n == 1 && d->xmax > d->xmin && d->ymax > d->ymin) {
            int64_t fx = (int64_t)(on[0].x - d->xmin) * 100 / (d->xmax - d->xmin), fy = (int64_t)(on[0].y - d->ymin) * 100 / (d->ymax - d->ymin);
            right = fx >= 55 && fy >= 75;
        }
        s->pad_as = right ? INPUT_BTN_RIGHT : INPUT_BTN_LEFT;
        s->used_button = 1;
        tp_buttons(s, (uint8_t)(s->buttons | s->pad_as));
    } else if (!btn && s->pad_btn) {
        tp_buttons(s, (uint8_t)(s->buttons & ~s->pad_as));
    }
    s->pad_btn = (uint8_t)!!btn;
    /* movement: of the same fingers as in the last frame */
    int64_t mx = 0, my = 0;
    int same = 0;
    for (int i = 0; i < n; i++) {
        int j = tp_find(s->last, s->nlast, on[i].id);
        if (j < 0 || !s->last[j].tip || !s->last[j].conf) continue;
        mx += (int64_t)(on[i].x - s->last[j].x) * 1000 * 256 / d->x_upm;
        my += (int64_t)(on[i].y - s->last[j].y) * 1000 * 256 / d->y_upm;
        same++;
    }
    if (same) { mx /= same; my /= same; }
    if (n == 1 || (n >= 1 && s->pad_btn && n <= 2)) {        /* point (a press with a second finger keeps pointing) */
        if (same) {
            int64_t sp = (mx < 0 ? -mx : mx) + (my < 0 ? -my : my);
            int dx = tp_px(s, mx, sp / dt, &s->rem_x), dy = tp_px(s, my, sp / dt, &s->rem_y);
            if (dx || dy) tp_push(s, dx, dy, 0, 0);
        }
    } else if (n == 2 && same == 2 && !s->dragging) {      /* scroll: the page follows the fingers */
        s->scroll_y += my;
        s->scroll_x += mx;
        int wy = 0, wx = 0;
        while (s->scroll_y >= TP_SCROLL_UM) { wy++; s->scroll_y -= TP_SCROLL_UM; }
        while (s->scroll_y <= -TP_SCROLL_UM) { wy--; s->scroll_y += TP_SCROLL_UM; }
        while (s->scroll_x >= TP_SCROLL_UM) { wx--; s->scroll_x -= TP_SCROLL_UM; }
        while (s->scroll_x <= -TP_SCROLL_UM) { wx++; s->scroll_x += TP_SCROLL_UM; }
        if (wy || wx) { s->scrolls++; tp_push(s, 0, 0, wy, wx); }
    }
    /* the last finger up */
    if (!n && s->touching) {
        s->touching = 0;
        int quick = now - s->t_down <= TP_TAP_MS && s->travel_um < TP_TAP_UM && !s->used_button;
        if (s->dragging) {
            s->dragging = 0;
            s->tap_hold = 0;
            tp_buttons(s, (uint8_t)(s->buttons & ~INPUT_BTN_LEFT));
            if (quick && s->maxf == 1) { s->taps++; tp_click(s, INPUT_BTN_LEFT); }    /* a double tap */
        } else if (quick && s->maxf == 1) {
            s->taps++;
            if (s->tap_hold) tp_buttons(s, (uint8_t)(s->buttons & ~INPUT_BTN_LEFT));
            tp_buttons(s, (uint8_t)(s->buttons | INPUT_BTN_LEFT));
            s->tap_hold = 1;
            s->tap_release_ms = now + TP_DRAG_MS;
        } else if (quick && s->maxf == 2) {
            s->taps++;
            tp_click(s, INPUT_BTN_RIGHT);
        } else if (quick && s->maxf == 3) {
            s->taps++;
            tp_click(s, INPUT_BTN_MIDDLE);
        }
    }
    memcpy(s->last, on, sizeof on[0] * (size_t)n);
    s->nlast = n;
    s->last_ms = now;
}

/* One input report of the touchpad (without its ID byte): fingers into the frame; a frame complete goes to tp_frame. */
static void tp_report(struct tp_state *s, const uint8_t *r, int n, uint64_t now)
{
    const struct tp_desc *d = s->d;
    int cnt = d->count.size ? (int)tp_bits(r, n, &d->count) : -1;
    if (cnt > 0 || cnt < 0) { s->nfr = 0; s->want = cnt > 0 ? cnt : d->nslots; s->frame_btn = 0; }
    for (int b = 0; b < 3; b++) if (d->btn[b].size && tp_bits(r, n, &d->btn[b])) s->frame_btn = 1;
    for (int i = 0; i < d->nslots && s->nfr < TP_FINGERS * 2; i++) {
        const struct tp_finger_f *f = &d->f[i];
        if (cnt >= 0 && s->nfr >= s->want) break;
        struct tp_contact c;
        c.tip = f->tip.size ? (int)tp_bits(r, n, &f->tip) : 1;
        c.conf = f->conf.size ? (int)tp_bits(r, n, &f->conf) : 1;
        c.id = f->id.size ? (int)tp_bits(r, n, &f->id) : i;
        c.x = tp_val(r, n, &f->x);
        c.y = tp_val(r, n, &f->y);
        if (cnt < 0 && !c.tip && !f->id.size) continue;
        s->fr[s->nfr++] = c;
    }
    if (cnt < 0 || s->nfr >= s->want) {
        tp_frame(s, s->fr, s->nfr, s->frame_btn, now);
        s->nfr = 0;
        s->want = 0;
    }
}

/* One report of the mouse collection (the pad in its mouse emulation) */
static void tp_mouse(struct tp_state *s, const uint8_t *r, int n)
{
    const struct tp_desc *d = s->d;
    uint8_t b = 0;
    for (int i = 0; i < 3; i++) if (d->mbtn[i].size && tp_bits(r, n, &d->mbtn[i])) b |= (uint8_t)(1 << i);
    s->buttons = b;
    tp_push(s, tp_val(r, n, &d->mx), tp_val(r, n, &d->my), d->mwheel.size ? tp_val(r, n, &d->mwheel) : 0, 0);
}
