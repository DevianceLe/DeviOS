/* login_bg.c -- the sign-in screen's moving sky, drawn from numbers (dv-login --screen; dv_login.c draws the clock,
 * the accounts and the buttons over it).  Always the Purple look's dusk, whatever the computer's or the account's look:
 *   - the still scene: a deep violet night with stars over the boot animation's horizon and grid (kernel/intro.c);
 *   - three veils of soft light (violet, orchid, indigo) that sway and drift slowly across the sky;
 *   - a few small glowing motes that rise from the horizon, sway a little, and fade away.
 * It is meant to be calm: slow, dim, nothing that flashes.  At most 30 frames a second (LBG_FRAME_MS): the motes move
 * every frame and only the boxes around them are drawn again; the veils change slowly, so their band of the sky is
 * drawn again every VEIL_EVERY frames (6 times a second), from numbers worked out once per column for that frame.
 * The widgets lie over the sky as two pictures of them, on black and on white (lbg_compose). */
#include "klib.h"
#include "ui_priv.h"
#include "login_bg.h"

#define NV          3                   /* veils */
#define NM          26                  /* motes */
#define VEIL_EVERY  5                   /* frames */

static int W, H, hy;
static uint32_t *base;                  /* the still scene */
static uint32_t *srow;                  /* one row of the sky being made */
static uint64_t at, last;               /* the animation's own time (ms); the clock at the last step */
static int frame;

/* ------------------------------------------------------------------ numbers */
static int sintab[1025];                /* a full turn in 1024 steps, x16384 (Bhaskara's sine, as kernel/intro.c) */
static void sin_init(void)
{
    for (int i = 0; i <= 1024; i++) {
        int64_t a = (int64_t)(i & 511) * 180, p = a * (92160 - a);
        int v = (int)(4 * p * 16384 / (40500LL * 512 * 512 - p));
        sintab[i] = (i & 512) ? -v : v;
    }
}

static int fsin(uint32_t ph)            /* ph: 1/65536 turn; -16384..16384 */
{
    ph &= 0xFFFF;
    int i = (int)(ph >> 6), f = (int)(ph & 63);
    return sintab[i] + (((sintab[i + 1] - sintab[i]) * f) >> 6);
}

static uint32_t rs = 0x2545F491u;
static int rnd(int n)
{
    rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5;
    return n > 0 ? (int)(rs % (uint32_t)n) : 0;
}

static int U(int px) { return px * H / 1080; }  /* a length on a 1080-line screen, on this one */

static uint32_t rgb(int r, int g, int b)
{
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

static inline uint32_t addc(uint32_t c, int r, int g, int b)    /* light added, each channel at most 255 */
{
    r += (int)(c >> 16 & 255);
    g += (int)(c >> 8 & 255);
    b += (int)(c & 255);
    return (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
}

/* ------------------------------------------------------------------ the still scene */
static void scene(void)
{
    for (int y = 0; y < hy; y++) {                                   /* the sky: violet black, a glow at the horizon */
        int u = y * 256 / hy, dist = hy - y, gl = dist < U(250) ? (U(250) - dist) * 256 / U(250) : 0;
        gl = gl * gl / 256;
        uint32_t c = rgb(0x0B + 0x1B * u / 256 + gl * 0x5C / 256, 0x06 + 0x0C * u / 256 + gl * 0x1A / 256,
                         0x18 + 0x30 * u / 256 + gl * 0x80 / 256);
        for (int x = 0; x < W; x++) base[(size_t)y * (size_t)W + (size_t)x] = c;
    }
    uint32_t s = 0x9E3779B9u;                                        /* the stars, where the boot animation has them */
    for (int i = 0; i < 260; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        int x = (int)(s % (uint32_t)W);
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        int y = (int)(s % (uint32_t)(hy - 40 > 1 ? hy - 40 : 1)), a = 40 + (int)((s >> 8) % 160) * 3 / 4;
        uint32_t *d = &base[(size_t)y * (size_t)W + (size_t)x];
        *d = gfx_mix(*d, 0xF2E8FF, a);
        if (a > 120 && x + 1 < W) d[1] = gfx_mix(d[1], 0xF2E8FF, a / 3);
    }
    int K = (H - hy) * 3 / 2, F = W / 8;                             /* the ground and its grid in perspective */
    for (int y = hy; y < H; y++) {
        int dy = y - hy + 1;
        uint32_t *row = base + (size_t)y * (size_t)W;
        int64_t z = ((int64_t)K << 16) / dy, dz = z - ((int64_t)K << 16) / (dy + 1);
        if (dz < 1) dz = 1;
        int near = dy < 140 ? (140 - dy) * 255 / 140 : 0;
        uint32_t gnd = rgb(0x0E + near * 0x2E / 255, 0x07 + near * 0x10 / 255, 0x1C + near * 0x44 / 255);
        int fade = KMIN(dy * dy * 256 / (150 * 150), 256);
        int64_t t = z & 0xFFFF, dv = t < 0x8000 ? t : 0x10000 - t;
        int hc = 24 - (int)(dv * 16 / dz);
        hc = (hc < 0 ? 0 : hc > 16 ? 256 : hc * 16) * fade >> 8;
        int64_t wx = (int64_t)(-W / 2) * z / F, step = z / F, unit = ((int64_t)F << 32) / z;
        for (int x = 0; x < W; x++, wx += step) {
            int64_t u = wx & 0xFFFF, du = u < 0x8000 ? u : 0x10000 - u;
            int vc = 22 - (int)((du * unit) >> 28);
            vc = (vc < 0 ? 0 : vc > 16 ? 256 : vc * 16) * fade >> 8;
            int c = hc > vc ? hc : vc;
            row[x] = c ? gfx_mix(gnd, 0xA855D9, c * 150 / 256) : gnd;
        }
    }
    for (int x = 0; x < W; x++) {                                    /* the horizon's line, brightest in the middle */
        int d = (x < W / 2 ? W / 2 - x : x - W / 2) * 256 / (W / 2);
        for (int k = -1; k <= 1; k++) {
            uint32_t *p = &base[(size_t)(hy + k) * (size_t)W + (size_t)x];
            *p = gfx_mix(*p, 0xE6C4FF, (256 - d * 3 / 4) * (k ? 90 : 230) / 256);
        }
    }
}

/* ------------------------------------------------------------------ the veils */
struct veil {
    int y0, a1, a2;                     /* the line the light hangs from: its height, two sways (px) */
    int k1, k2, kr1, kr2;               /* waves across the screen, turns per screen width x256: the sways, the light */
    int w1, w2, wr1, wr2, wb;           /* their speeds, 1/65536 turn a second; wb: the whole veil breathes */
    int up, down;                       /* how far the light reaches above and below the line (px) */
    uint32_t rgb;
    int peak;                           /* 0..256 */
    int cr, cg, cb;
    int *cy;                            /* per column: the line */
    uint8_t *ce;                        /* per column: the light 0..255 */
    uint8_t *prof;                      /* up + down + 1 rows: how the light falls off */
    int ymin, ymax;                     /* the rows it lights in this frame */
};
static struct veil vl[NV] = {
    /*  y0 a1 a2  k1   k2  kr1  kr2    w1    w2  wr1    wr2   wb  up down  colour   peak */
    {   44, 46, 18, 150, 420, 190, 900,  500, -900, 700, -1400, 600, 170, 34, 0x8A50F0, 96 },
    {   66, 30, 12, 210, 520, 160, 760, -420,  700, -560, 1100, 450, 120, 28, 0xD064D8, 64 },
    {   24, 38, 14, 120, 360, 230, 980,  360, -640, 820, -1700, 520, 150, 30, 0x5A60F0, 72 },
};
static int zt, zb;                      /* the rows any veil can ever light */

static int veils_init(void)
{
    zt = hy;
    zb = 0;
    for (int k = 0; k < NV; k++) {
        struct veil *v = &vl[k];
        v->y0 = hy * v->y0 / 100;
        v->a1 = U(v->a1);
        v->a2 = U(v->a2);
        v->up = U(v->up);
        v->down = U(v->down);
        if (v->up < 2) v->up = 2;
        if (v->down < 2) v->down = 2;
        v->cr = (int)(v->rgb >> 16 & 255);
        v->cg = (int)(v->rgb >> 8 & 255);
        v->cb = (int)(v->rgb & 255);
        v->cy = kmalloc((size_t)W * sizeof(int));
        v->ce = kmalloc((size_t)W);
        v->prof = kmalloc((size_t)(v->up + v->down + 1));
        if (!v->cy || !v->ce || !v->prof) return -1;
        for (int i = 0; i <= v->up + v->down; i++) {                 /* a soft bump: long above, short below */
            int d = i - v->up, t = d <= 0 ? -d * 256 / v->up : d * 256 / v->down;
            int b = 256 - t * t / 256;
            v->prof[i] = (uint8_t)(b * b / 256 > 255 ? 255 : b * b / 256);
        }
        zt = KMIN(zt, v->y0 - v->a1 - v->a2 - v->up - 1);
        zb = KMAX(zb, v->y0 + v->a1 + v->a2 + v->down + 2);
    }
    zt = KMAX(zt, 0);
    zb = KMIN(zb, hy);
    return 0;
}

static uint32_t at_ph(int w) { return (uint32_t)((int64_t)at * w / 1000); }

static void veil_cols(void)
{
    for (int k = 0; k < NV; k++) {
        struct veil *v = &vl[k];
        int pk = v->peak * (232 + 24 * fsin(at_ph(v->wb)) / 16384) / 256;
        uint32_t t1 = at_ph(v->w1), t2 = at_ph(v->w2), r1 = at_ph(v->wr1), r2 = at_ph(v->wr2);
        v->ymin = H;
        v->ymax = 0;
        for (int x = 0; x < W; x++) {
            uint32_t xs = (uint32_t)((int64_t)x * 65536 / W);
            int c = v->y0 + (v->a1 * fsin(xs * (uint32_t)v->k1 / 256 + t1) + v->a2 * fsin(xs * (uint32_t)v->k2 / 256 + t2)) / 16384;
            int e = 150 + (70 * fsin(xs * (uint32_t)v->kr1 / 256 + r1) + 45 * fsin(xs * (uint32_t)v->kr2 / 256 + r2)) / 16384;
            e = e < 0 ? 0 : e > 255 ? 255 : e;
            v->cy[x] = c;
            v->ce[x] = (uint8_t)(e * pk / 256);
            if (c - v->up < v->ymin) v->ymin = c - v->up;
            if (c + v->down > v->ymax) v->ymax = c + v->down;
        }
    }
}

static void veil_row(int y, int x0, int n, const uint32_t *b, uint32_t *o)
{
    const struct veil *on[NV];
    int non = 0;
    for (int k = 0; k < NV; k++) if (y >= vl[k].ymin && y <= vl[k].ymax) on[non++] = &vl[k];
    if (!non) { memcpy(o, b, (size_t)n * 4); return; }
    for (int i = 0; i < n; i++) {
        int x = x0 + i, r = 0, g = 0, bl = 0;
        for (int k = 0; k < non; k++) {
            const struct veil *v = on[k];
            unsigned d = (unsigned)(y - v->cy[x] + v->up);
            if (d > (unsigned)(v->up + v->down)) continue;
            int L = v->prof[d] * v->ce[x];                           /* 0..65025 */
            r += L * v->cr;
            g += L * v->cg;
            bl += L * v->cb;
        }
        o[i] = (r | g | bl) >> 16 ? addc(b[i], r >> 16, g >> 16, bl >> 16) : b[i];
    }
}

/* ------------------------------------------------------------------ the motes */
struct mote {
    int x0, y0;                         /* where it rose from (px x256) */
    int vy;                             /* how fast it rises (px x256 a second) */
    int sa, sw;                         /* its sway: how far (px), how fast (1/65536 turn a second) */
    uint32_t sp, tp;                    /* the sway's and the twinkle's phase */
    int rg;                             /* the glow's radius (px) */
    int life, age;                      /* ms */
    uint32_t rgb;
    int peak;                           /* 0..256 */
    uint32_t rec;                       /* 2^32 / (rg^2 x 256): a distance squared to the light table */
    int cx, cy, a;                      /* now: the centre (px x256), how bright 0..256 */
    struct ui_rect box;                 /* where it is drawn now */
};
static struct mote mo[NM];
static uint8_t mlut[256];               /* the light at a distance (squared, 256 = the glow's edge): a core and a halo */

static void mote_new(struct mote *m, int spread)
{
    static const uint32_t col[3] = { 0xE2C4FF, 0xF2A8E8, 0xB4A0FF };
    m->x0 = rnd(W) * 256;
    m->y0 = (hy - U(8) - rnd(U(170) + 1)) * 256;
    m->vy = U(9 + rnd(15)) * 256;
    m->sa = U(6 + rnd(18));
    m->sw = 400 + rnd(700);
    m->sp = (uint32_t)rnd(65536);
    m->tp = (uint32_t)rnd(65536);
    m->rg = U(5 + rnd(7) + rnd(8));
    if (m->rg < 3) m->rg = 3;
    m->rec = (uint32_t)((1ull << 32) / ((uint64_t)m->rg * (uint64_t)m->rg * 256));
    m->life = 16000 + rnd(16000);
    m->age = spread ? rnd(m->life) : 0;
    m->rgb = col[rnd(3)];
    m->peak = 130 + rnd(100);
}

static void mote_place(struct mote *m)
{
    m->cy = m->y0 - (int)((int64_t)m->vy * m->age / 1000);
    m->cx = m->x0 + m->sa * fsin(m->sp + at_ph(m->sw)) / 64;           /* x256 / 16384 */
    int p = (int)((int64_t)m->age * 256 / m->life), a;
    a = p < 64 ? p * 4 : p > 154 ? (256 - p) * 256 / 102 : 256;        /* in over a quarter, out over two fifths */
    a = a < 0 ? 0 : a > 256 ? 256 : a;
    a = a * a / 256 * (768 - 2 * a) / 256;                             /* eased */
    a = a * m->peak / 256 * (224 + 32 * fsin(m->tp + at_ph(700)) / 16384) / 256;
    m->a = a;
    int r = m->rg + 1;
    m->box = (struct ui_rect){ (m->cx >> 8) - r, (m->cy >> 8) - r, 2 * r + 1, 2 * r + 1 };
}

static void mote_row(const struct mote *m, int y, int x0, int n, uint32_t *o)
{
    if (y < m->box.y || y >= m->box.y + m->box.h) return;
    int xa = KMAX(x0, m->box.x), xb = KMIN(x0 + n, m->box.x + m->box.w);
    int dy = y * 256 + 128 - m->cy;
    uint32_t dy2 = (uint32_t)(dy * dy);
    int R = (int)(m->rgb >> 16 & 255), G = (int)(m->rgb >> 8 & 255), B = (int)(m->rgb & 255);
    for (int x = xa; x < xb; x++) {
        int dx = x * 256 + 128 - m->cx;
        uint64_t q = ((uint64_t)((uint32_t)(dx * dx) + dy2) * m->rec) >> 32;
        if (q > 255) continue;
        int L = mlut[q] * m->a;                                      /* 0..65280 */
        if (L < 256) continue;
        o[x - x0] = addc(o[x - x0], R * L >> 16, G * L >> 16, B * L >> 16);
    }
}

/* ------------------------------------------------------------------ the frame */
/* machine-color: the sign-in panel rises out of the sea at the start (dv_login.c, lbg_rise): the rows [ry0, ry1) are
 * drawn rdy lower, cut at ry1 and at alpha ra; the rest of the widgets at alpha rb */
static int rdy, ry0, ry1, ra = 256, rb = 256;
void lbg_rise(int dy, int a, int y0, int y1, int b) { rdy = dy; ra = a; ry0 = y0; ry1 = y1; rb = b; }

static void overlay(uint32_t *o, const uint32_t *k0, const uint32_t *k1, const uint32_t *s, int n, int al)
{
    if (al <= 0) { memcpy(o, s, (size_t)n * 4); return; }
    for (int i = 0; i < n; i++) {
        uint32_t a = k0[i] & 0xFFFFFF, b = k1[i] & 0xFFFFFF;
        if (!a && b == 0xFFFFFF) { o[i] = s[i]; continue; }          /* nothing drawn here */
        if (a == b) { o[i] = al >= 256 ? a : gfx_mix(s[i], a, al); continue; }   /* drawn over fully */
        uint32_t c = s[i], v = 0;
        for (int sh = 0; sh < 24; sh += 8) {                         /* a + sky x (b - a) / 255 */
            int c0 = (int)(a >> sh & 255), t = (int)(b >> sh & 255) - c0;
            int x = (int)(c >> sh & 255) * (t < 0 ? 0 : t), q = c0 + ((x + 1 + (x >> 8)) >> 8);
            v |= (uint32_t)(q > 255 ? 255 : q) << sh;
        }
        o[i] = al >= 256 ? v : gfx_mix(s[i], v, al);
    }
}

void lbg_compose(uint32_t *out, const uint32_t *k0, const uint32_t *k1, const struct ui_rect *rr)
{
    struct ui_rect r, s = { 0, 0, W, H }, c;
    if (!base || !ui_rect_isect(&r, rr, &s)) return;
    int ids[NM], n = 0;
    for (int i = 0; i < NM; i++)
        if (mo[i].a > 0 && ui_rect_isect(&c, &mo[i].box, &r)) ids[n++] = i;
    for (int y = r.y; y < r.y + r.h; y++) {
        size_t o = (size_t)y * (size_t)W + (size_t)r.x;
        if (y >= zt && y < zb) veil_row(y, r.x, r.w, base + o, srow);
        else memcpy(srow, base + o, (size_t)r.w * 4);
        for (int j = 0; j < n; j++) mote_row(&mo[ids[j]], y, r.x, r.w, srow);
        if (rdy || ra < 256 || rb < 256) {                           /* the panel rising */
            int sy = y - rdy, in = y >= ry0 && y < ry1 + rdy;
            if (!in) overlay(out + o, k0 + o, k1 + o, srow, r.w, rb);
            else if (sy < ry0 || sy >= ry1 || y >= ry1) memcpy(out + o, srow, (size_t)r.w * 4);
            else {
                size_t so = (size_t)sy * (size_t)W + (size_t)r.x;
                int cut = ry1 - y, al = cut >= U(24) ? ra : ra * cut / U(24);   /* soft where it comes out */
                overlay(out + o, k0 + so, k1 + so, srow, r.w, al);
            }
            continue;
        }
        overlay(out + o, k0 + o, k1 + o, srow, r.w, 256);
    }
}

void lbg_add(struct lbg_list *l, struct ui_rect r)
{
    struct ui_rect s = { 0, 0, W, H };
    if (r.w <= 0 || r.h <= 0 || !ui_rect_isect(&r, &r, &s)) return;
    for (int again = 1; again;) {                                    /* a grown one may reach the next */
        again = 0;
        for (int i = 0; i < l->n; i++) {
            struct ui_rect u = l->r[i];
            ui_rect_union(&u, &r);
            if ((int64_t)u.w * u.h <= ((int64_t)l->r[i].w * l->r[i].h + (int64_t)r.w * r.h) * 5 / 4) {
                r = u;
                l->r[i] = l->r[--l->n];
                again = 1;
                break;
            }
        }
    }
    if (l->n < LBG_RECTS) { l->r[l->n++] = r; return; }
    int best = 0;
    int64_t grow = -1;
    for (int i = 0; i < l->n; i++) {                                 /* full: into the one that grows least */
        struct ui_rect u = l->r[i];
        ui_rect_union(&u, &r);
        int64_t gr = (int64_t)u.w * u.h - (int64_t)l->r[i].w * l->r[i].h;
        if (grow < 0 || gr < grow) { grow = gr; best = i; }
    }
    ui_rect_union(&l->r[best], &r);
}

void lbg_step(uint64_t now, struct lbg_list *l)
{
    int dt = last && now > last ? (int)(now - last) : 0;
    if (dt > 100) dt = 100;                                          /* after a pause it goes on where it stopped */
    last = now;
    at += (uint64_t)dt;
    frame++;
    for (int i = 0; i < NM; i++) {
        struct mote *m = &mo[i];
        struct ui_rect was = m->box;
        int wa = m->a;
        m->age += dt;
        if (m->age >= m->life) mote_new(m, 0);
        mote_place(m);
        if (wa > 0) lbg_add(l, was);
        if (m->a > 0) lbg_add(l, m->box);
    }
    if (frame % VEIL_EVERY == 0) {
        veil_cols();
        lbg_add(l, (struct ui_rect){ 0, zt, W, zb - zt });
    }
}

int lbg_init(int w, int h, int horizon)
{
    W = w;
    H = h;
    hy = horizon;
    base = kmalloc((size_t)W * (size_t)H * 4);
    srow = kmalloc((size_t)W * 4);
    if (!base || !srow) return -1;
    sin_init();
    scene();
    if (veils_init()) return -1;
    for (int q = 0; q < 256; q++) {
        int h3 = (256 - q) * (256 - q) / 256 * (256 - q) / 256, core = q < 20 ? (20 - q) * (20 - q) * 166 / 400 : 0;
        int v = h3 * 90 / 256 + core;
        mlut[q] = (uint8_t)(v > 255 ? 255 : v);
    }
    at = 20000;                                                      /* not every wave at its start */
    for (int i = 0; i < NM; i++) { mote_new(&mo[i], 1); mote_place(&mo[i]); }
    veil_cols();
    return 0;
}
