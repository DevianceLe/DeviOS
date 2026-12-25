/* intro.c -- the boot intro (built -O2): a neon "D" monogram and the
 * "DEVIOS" wordmark drawing themselves over a scrolling perspective
 * grid that runs to a glowing horizon, then a slow breathing glow and a thin
 * progress line until the desktop is ready; then a 700 ms smoothstep
 * cross-fade into the first desktop frame (already composed in the back
 * buffer).  Everything is integer maths at run time: the logo's strokes are
 * turned once into a distance field (distance to the nearest stroke, where
 * along the drawing path that stroke lies, which colour group it is), so a
 * frame is table lookups and adds.
 *
 * Timeline (ms of animation time): 0-400 fade in from black; 400-1800 the
 * strokes draw (the grid scrolls throughout); 1800 the reveal (a flash, the
 * chime); then breathing.  It lasts at least INTRO_MIN_MS.
 *
 * Where it runs: intro_begin draws on CPU 0; each intro_progress call draws
 * a frame on CPU 0 until smp_init has run, then the animation moves to an AP
 * (smp_spawn_ap); with no AP to spare (the stub returns -1) it stays a frame
 * per intro_progress call, and intro_finish plays the rest (bands on every
 * CPU through smp_run) before the fade.
 *
 * Test hooks: intro.hold=t1,t2,... freezes the animation clock at each time
 * for 2 s ("intro: hold t=<ms>"); intro.hold=fade:<ms> freezes the fade
 * ("intro: hold fade=<ms>").  With any hold set, the fade starts from the
 * frame at a fixed time (3000 ms, progress full), so separate boots give the
 * same fade frames.
 *
 * the kernel has no toolkit and no font pack any more, so
 * the words (the caption, the shutdown and status screens) are drawn here in
 * the one built-in face (font_data.c's mono ASCII), headings twice as big. */
#include "ui_priv.h"
#include "io.h"
#include "mem.h"
#include "smp.h"

#define INTRO_MIN_MS 2600
#define FADE_MS 700
#define CANON_MS 3000
#define DESIGN_H 1080

static uint32_t *ib;                    /* the intro frame, vga_w x vga_h */
static int W, H, hy;                    /* screen, horizon row */
static int active;                      /* 1 from intro_begin until intro_finish returns */
static uint64_t t0_ms, clk_real;
static int clk_vt;                      /* the animation clock, ms */
static volatile int prog_permille;
static volatile int ap_stop, ap_cpu = -1;
static int revealed, chimed, smp_ok;
static uint64_t last_frame_ms;
static int holds[8], nholds, hold_k, fade_hold = -1;
static int nframes;
static uint64_t held_ms;                /* real time spent in holds (not counted against the time limit) */
static int cur_t;                       /* the animation time of the frame in ib */
static uint32_t *cap_px;                /* the caption ("DeviOS Build 101"): white on black, R = coverage */
static int cap_w, cap_h;
static volatile int cap_ready;

/* ------------------------------------------------------------------ maths */
static int isin(int ph)                 /* ph: 1/1024 turn; result -1024..1024 (Bhaskara) */
{
    ph &= 1023;
    int neg = ph >= 512;
    if (neg) ph -= 512;
    int d = ph * 180 / 512;             /* degrees 0..180 */
    int v = 4 * d * (180 - d) * 1024 / (40500 - d * (180 - d));
    return neg ? -v : v;
}

static uint32_t isqrt32(uint32_t v)
{
    uint32_t r = 0, b = 1u << 30;
    while (b > v) b >>= 2;
    while (b) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return r;
}

static int ease_out(int t)              /* cubic ease-out, 0..1024 (was ui_ease) */
{
    if (t <= 0) return 0;
    if (t >= 1024) return 1024;
    int u = 1024 - t;
    return 1024 - (int)((int64_t)u * u / 1024 * u / 1024);
}

/* ------------------------------------------------------------------ words */
#define TXT_H(sc) (font_mono.line_h * (sc))
static int txt_w(const char *s, int sc)
{
    int w = 0;
    for (; *s; s++) {
        const struct font_glyph *g = font_glyph(&font_mono, (unsigned char)*s < 32 || (unsigned char)*s > 126 ? '?' : (unsigned char)*s);
        if (g) w += g->adv * sc;
    }
    return w;
}
/* s at (x, y) (the top of its line) into buf (bw x bh), colour argb (alpha = opacity), sc times as big */
static void txt(uint32_t *buf, int bw, int bh, int x, int y, const char *s, uint32_t argb, int sc)
{
    int al = (int)(argb >> 24);
    al += al >> 7;
    for (; *s; s++) {
        unsigned c = (unsigned char)*s;
        const struct font_glyph *g = font_glyph(&font_mono, c < 32 || c > 126 ? '?' : c);
        if (!g) continue;
        const uint8_t *a = font_mono.a + g->off;
        for (int j = 0; j < g->h * sc; j++) {
            int py = y + g->by * sc + j;
            if ((unsigned)py >= (unsigned)bh) continue;
            uint32_t *row = buf + (size_t)py * (size_t)bw;
            for (int i = 0; i < g->w * sc; i++) {
                int px = x + g->bx * sc + i, v = a[(j / sc) * g->w + i / sc];
                if (!v || (unsigned)px >= (unsigned)bw) continue;
                row[px] = vga_mix(row[px], argb & 0xFFFFFF, (v + (v >> 7)) * al >> 8);
            }
        }
        x += g->adv * sc;
    }
}
/* a translucent rectangle with round corners (radius r) */
static void fill_round(uint32_t *buf, int bw, int bh, int x, int y, int w, int h, int r, uint32_t argb)
{
    int al = (int)(argb >> 24);
    al += al >> 7;
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if ((unsigned)py >= (unsigned)bh) continue;
        int dy = j < r ? r - j : j >= h - r ? j - (h - r - 1) : 0;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            if ((unsigned)px >= (unsigned)bw) continue;
            int dx = i < r ? r - i : i >= w - r ? i - (w - r - 1) : 0;
            if (dx && dy && dx * dx + dy * dy > r * r) continue;
            buf[(size_t)py * (size_t)bw + (size_t)px] = vga_mix(buf[(size_t)py * (size_t)bw + (size_t)px], argb & 0xFFFFFF, al);
        }
    }
}
static int smooth(int t)                /* smoothstep, 0..1024 */
{
    if (t <= 0) return 0;
    if (t >= 1024) return 1024;
    return (int)((int64_t)t * t * (3072 - 2 * t) >> 20);
}

static inline uint32_t addc(uint32_t c, int r, int g, int b)
{
    r += (int)(c >> 16 & 255); g += (int)(c >> 8 & 255); b += (int)(c & 255);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* ------------------------------------------------------------------ the logo */
/* strokes in design pixels (1080p), relative to the logo centre; each list
 * is a polyline, -9999 ends a polyline, -9998 ends a group */
#define END -9999
#define GRP -9998
static const short logo_pts[] = {
    /* group 0: the outer D */
    -130, 150, -130, -150, -20, -150,
    19, -145, 55, -130, 86, -106, 110, -75, 125, -39, 130, 0, 125, 39, 110, 75, 86, 106, 55, 130, 19, 145,
    -20, 150, -130, 150, END,
    GRP,
    /* group 1: the inner D, offset up-right: the "deviant" shift */
    -84, 104, -84, -116, -12, -116,
    17, -112, 44, -100, 66, -80, 81, -55, 88, -27, 88, 4, 81, 32, 66, 57, 44, 78, 17, 92, -12, 98, -84, 98, END,
    GRP,
    /* group 2: DEVIOS (36 x 56 letters), placed by letter_x below */
    GRP,
    /* group 3: the spark */
    150, -196, 150, -132, END, 118, -164, 182, -164, END, 136, -178, 164, -150, END, 164, -178, 136, -150, END,
    GRP,
};
static const short glyph_D[] = { 0, 56, 0, 0, 18, 0, 28, 4, 34, 14, 36, 28, 34, 42, 28, 52, 18, 56, 0, 56, END, GRP };
static const short glyph_E[] = { 36, 0, 0, 0, 0, 56, 36, 56, END, 0, 28, 28, 28, END, GRP };
static const short glyph_V[] = { 0, 0, 18, 56, 36, 0, END, GRP };
static const short glyph_I[] = { 18, 0, 18, 56, END, 8, 0, 28, 0, END, 8, 56, 28, 56, END, GRP };
static const short glyph_A[] = { 0, 56, 18, 0, 36, 56, END, 8, 36, 28, 36, END, GRP };
static const short glyph_N[] = { 0, 56, 0, 0, 36, 56, 36, 0, END, GRP };
static const short glyph_C[] = { 36, 7, 27, 1, 13, 1, 4, 9, 0, 28, 4, 47, 13, 55, 27, 55, 36, 49, END, GRP };
static const short glyph_O[] = { 18, 0, 31, 3, 36, 15, 36, 41, 31, 53, 18, 56, 5, 53, 0, 41, 0, 15, 5, 3, 18, 0, END, GRP };
static const short glyph_S[] = { 35, 7, 28, 0, 8, 0, 1, 7, 1, 21, 8, 28, 28, 28, 35, 35, 35, 49, 28, 56, 8, 56, 0, 49, END, GRP };

static const short *glyph_of(char c)
{
    switch (c) {
    case 'A': return glyph_A;
    case 'C': return glyph_C;
    case 'D': return glyph_D;
    case 'E': return glyph_E;
    case 'I': return glyph_I;
    case 'N': return glyph_N;
    case 'O': return glyph_O;
    case 'S': return glyph_S;
    case 'V': return glyph_V;
    }
    return 0;
}

struct seg { int x0, y0, x1, y1; int grp; int p0, p1; };   /* screen-scaled, 1/16 px */
#define SEG_MAX 160
static struct seg segs[SEG_MAX];
static int nsegs;

/* the field: per pixel of the logo box, d (1/4 px, 255 = far), group, p (0..1023) */
static uint8_t *fd, *fg;
static uint16_t *fp;
static int bx0, by0, bw, bh;            /* box, screen */
static int lcx, lcy;                    /* logo centre, screen */
static int scale;                       /* screen px per design px, 1/1024 */
static const int grp_w[4] = { 18, 15, 9, 8 };      /* stroke half-width, 1/4 px at 1080p */
static const int grp_r[4] = { 120, 100, 56, 64 };  /* glow radius, 1/4 px at 1080p */
static uint8_t core_lut[4][256], glow_lut[4][256];
static const uint32_t core_rgb[4] = { 0xE6FFFA, 0xE2F8FF, 0xF2FFFD, 0xFFF1D6 };
static const uint32_t glow_rgb[4] = { 0x14C8B4, 0x1E8FC8, 0x2BD6C6, 0xE8A23A };

static void add_seg(int x0, int y0, int x1, int y1, int grp)
{
    if (nsegs >= SEG_MAX) return;
    struct seg *s = &segs[nsegs++];
    s->x0 = lcx * 16 + x0 * scale * 16 / 1024; s->y0 = lcy * 16 + y0 * scale * 16 / 1024;
    s->x1 = lcx * 16 + x1 * scale * 16 / 1024; s->y1 = lcy * 16 + y1 * scale * 16 / 1024;
    s->grp = grp;
}

static void add_poly(const short *p, int ox, int oy, int grp)
{
    while (*p != GRP) {
        int x = p[0], y = p[1];
        p += 2;
        while (*p != END) { add_seg(ox + x, oy + y, ox + p[0], oy + p[1], grp); x = p[0]; y = p[1]; p += 2; }
        p++;
    }
}

static void build_segments(void)
{
    nsegs = 0;
    /* groups 0, 1 and 3 from logo_pts; group 2 is the wordmark */
    const short *p = logo_pts;
    int grp = 0;
    while (grp < 4) {
        if (grp == 2) { p++; grp++; continue; }     /* the empty wordmark slot */
        while (*p != GRP) {
            int x = p[0], y = p[1];
            p += 2;
            while (*p != END) { add_seg(x, y, p[0], p[1], grp); x = p[0]; y = p[1]; p += 2; }
            p++;
        }
        p++;
        grp++;
        if (grp == 2) {
            /* the wordmark, centred: a letter is 36 wide with 22 between
             * letters, a space (or a letter without a glyph) 34 more */
            static const char word[] = "DEVIOS";
            int letters = 0, spaces = 0;
            for (int i = 0; word[i]; i++) {
                if (glyph_of(word[i])) letters++;
                else spaces++;
            }
            int total = letters * (36 + 22) + spaces * (56 - 22) - 22, x = -total / 2;
            for (int i = 0; word[i]; i++) {
                const short *gl = glyph_of(word[i]);
                if (!gl) { x += 56 - 22; continue; }
                add_poly(gl, x, 236, 2);
                x += 36 + 22;
            }
        }
    }
    /* the drawing order is the segment order: give each its slice of the
     * path, by length, D first (55 %), the wordmark next, the spark last */
    int64_t len[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < nsegs; i++) {
        int dx = segs[i].x1 - segs[i].x0, dy = segs[i].y1 - segs[i].y0;
        len[segs[i].grp] += isqrt32((uint32_t)(dx * dx + dy * dy)) + 1;
    }
    static const int span0[4] = { 0, 300, 600, 960 }, span1[4] = { 420, 640, 960, 1023 };
    int64_t acc[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < nsegs; i++) {
        struct seg *s = &segs[i];
        int dx = s->x1 - s->x0, dy = s->y1 - s->y0, g = s->grp;
        int l = (int)isqrt32((uint32_t)(dx * dx + dy * dy)) + 1;
        int a = span0[g], b = span1[g];
        s->p0 = a + (int)((b - a) * acc[g] / (len[g] ? len[g] : 1));
        acc[g] += l;
        s->p1 = a + (int)((b - a) * acc[g] / (len[g] ? len[g] : 1));
    }
}

static void build_field(void)
{
    scale = H * 1024 / DESIGN_H;
    lcx = W / 2;
    lcy = H * 31 / 100;
    build_segments();
    int R = 30 * scale / 1024 + 2;
    bx0 = lcx - (330 * scale >> 10); by0 = lcy - (210 * scale >> 10);
    bw = (660 * scale >> 10); bh = (520 * scale >> 10);
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx0 + bw > W) bw = W - bx0;
    if (by0 + bh > H) bh = H - by0;
    size_t n = (size_t)bw * (size_t)bh;
    uint32_t *d2 = kalloc_big(n * 4);
    fd = kalloc_big(n); fg = kalloc_big(n); fp = kalloc_big(n * 2);
    if (!d2 || !fd || !fg || !fp) { fd = 0; return; }
    for (size_t i = 0; i < n; i++) { d2[i] = 0xFFFFFFFFu; fg[i] = 0; fp[i] = 0; }
    for (int k = 0; k < nsegs; k++) {
        struct seg *s = &segs[k];
        int r = grp_r[s->grp] * scale / 4096 + 2;
        if (r > R) r = R;
        int xa = (s->x0 < s->x1 ? s->x0 : s->x1) / 16 - r, xb = (s->x0 > s->x1 ? s->x0 : s->x1) / 16 + r;
        int ya = (s->y0 < s->y1 ? s->y0 : s->y1) / 16 - r, yb = (s->y0 > s->y1 ? s->y0 : s->y1) / 16 + r;
        if (xa < bx0) xa = bx0;
        if (ya < by0) ya = by0;
        if (xb >= bx0 + bw) xb = bx0 + bw - 1;
        if (yb >= by0 + bh) yb = by0 + bh - 1;
        int64_t vx = s->x1 - s->x0, vy = s->y1 - s->y0, l2 = vx * vx + vy * vy;
        for (int y = ya; y <= yb; y++)
            for (int x = xa; x <= xb; x++) {
                int64_t wx = x * 16 + 8 - s->x0, wy = y * 16 + 8 - s->y0;
                int64_t t = l2 ? (wx * vx + wy * vy) * 1024 / l2 : 0;
                if (t < 0) t = 0;
                if (t > 1024) t = 1024;
                int64_t qx = wx - vx * t / 1024, qy = wy - vy * t / 1024;
                uint32_t dd = (uint32_t)(qx * qx + qy * qy);          /* 1/256 px^2 */
                size_t i = (size_t)(y - by0) * (size_t)bw + (size_t)(x - bx0);
                if (dd < d2[i]) {
                    d2[i] = dd;
                    fg[i] = (uint8_t)s->grp;
                    fp[i] = (uint16_t)(s->p0 + (s->p1 - s->p0) * t / 1024);
                }
            }
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t q = d2[i] == 0xFFFFFFFFu ? 255 : isqrt32(d2[i]) / 4;     /* 1/16 px -> 1/4 px */
        fd[i] = (uint8_t)(q > 255 ? 255 : q);
    }
    /* d2 stays allocated: boot-time memory, a few MB */
    for (int g = 0; g < 4; g++) {
        int w = grp_w[g] * scale / 1024, r = grp_r[g] * scale / 1024;
        if (w < 3) w = 3;
        if (r < 8) r = 8;
        for (int d = 0; d < 256; d++) {
            int c = (w + 4 - d) * 64;                      /* one pixel of anti-aliasing */
            core_lut[g][d] = (uint8_t)(c < 0 ? 0 : c > 255 ? 255 : c);
            int u = d >= r ? 0 : (r - d) * 256 / r;
            glow_lut[g][d] = (uint8_t)(u * u >> 8);
        }
    }
}

/* ------------------------------------------------------------------ stars */
#define NSTARS 260
static struct { short x, y; uint8_t b, ph; } stars[NSTARS];

static void build_stars(void)
{
    uint32_t s = 0x9E3779B9u;
    for (int i = 0; i < NSTARS; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        stars[i].x = (short)(s % (uint32_t)W);
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        stars[i].y = (short)(s % (uint32_t)(hy - 40 > 1 ? hy - 40 : 1));
        stars[i].b = (uint8_t)(60 + (s >> 8) % 160);
        stars[i].ph = (uint8_t)(s >> 20);
    }
}

/* ------------------------------------------------------------------ a frame */
struct fparams { int t; int b; int prog; int gain; int flash; int scroll; int bar_a; int bar_p; };
static struct fparams fpar;

static void sky_row(int y, uint32_t *row, const struct fparams *P)
{
    /* top #030D0F -> #0A3236 just above the horizon, plus the horizon glow */
    int u = y * 256 / (hy ? hy : 1);
    int r = 3 + (0x0A - 3) * u / 256, g = 13 + (0x32 - 13) * u / 256, b = 15 + (0x36 - 15) * u / 256;
    int dist = hy - y;
    int gl = dist < 220 ? (220 - dist) * (220 - dist) / 190 : 0;     /* 0..254 */
    r += gl * 0x30 / 600; g += gl * 0xC0 / 400; b += gl * 0xB0 / 400;
    (void)P;
    uint32_t c = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
    for (int x = 0; x < W; x++) row[x] = c;
}

static void floor_row(int y, uint32_t *row, const struct fparams *P)
{
    int dy = y - hy;                    /* > 0 */
    /* depth z = K / dy (16.16), K chosen so the nearest row is ~1 unit away */
    int K = (H - hy) * 3 / 2;
    int64_t z = ((int64_t)K << 16) / dy;
    int64_t dz = ((int64_t)K << 16) / dy - ((int64_t)K << 16) / (dy + 1);   /* per row */
    if (dz < 1) dz = 1;
    /* base: deep teal, a touch of the glow near the horizon */
    int near = dy < 140 ? (140 - dy) * 255 / 140 : 0;
    int br = 4 + near * 0x10 / 255, bg = 18 + near * 0x48 / 255, bb = 20 + near * 0x42 / 255;
    uint32_t base = (uint32_t)br << 16 | (uint32_t)bg << 8 | (uint32_t)bb;
    /* fade the lines into the horizon */
    int fade = dy * dy * 256 / (150 * 150);
    if (fade > 256) fade = 256;
    /* horizontal line: distance to the nearest integer depth, in rows */
    int64_t v = (z + P->scroll) & 0xFFFF;
    int64_t dv = v < 0x8000 ? v : 0x10000 - v;
    int hrow = (int)(dv * 16 / dz);     /* 1/16 row */
    int hcov = 24 - hrow;               /* 1.5 rows wide */
    hcov = hcov < 0 ? 0 : hcov > 16 ? 256 : hcov * 16;
    hcov = hcov * fade >> 8;
    /* vertical lines: world x = (x - cx) * z / F; spacing on screen F / z px */
    int F = W / 8;
    int64_t wx = (int64_t)(0 - W / 2) * z / F, wstep = z / F;   /* 16.16 per pixel */
    int64_t pxu = ((int64_t)F << 32) / (z ? z : 1);              /* pixels per world unit, 16.16 */
    for (int x = 0; x < W; x++, wx += wstep) {
        int64_t u = wx & 0xFFFF;
        int64_t du = u < 0x8000 ? u : 0x10000 - u;
        int px16 = (int)((du * pxu) >> 28);                      /* distance in 1/16 px */
        int vcov = 22 - px16;
        vcov = vcov < 0 ? 0 : vcov > 16 ? 256 : vcov * 16;
        vcov = vcov * fade >> 8;
        int c = hcov > vcov ? hcov : vcov;
        if (!c) { row[x] = base; continue; }
        /* line colour: teal near, aqua far */
        int lr = 0x28 + near / 6, lg = 0xD0, lb = 0xC4 + near / 6;
        row[x] = addc(base, lr * c >> 8, lg * c >> 8, lb * c >> 8);
    }
}

static void logo_rows(int y0, int y1, const struct fparams *P)
{
    if (!fd) return;
    int ya = y0 > by0 ? y0 : by0, yb = y1 < by0 + bh ? y1 : by0 + bh;
    for (int y = ya; y < yb; y++) {
        uint32_t *row = ib + (size_t)y * (size_t)W + bx0;
        size_t base = (size_t)(y - by0) * (size_t)bw;
        for (int x = 0; x < bw; x++) {
            int d = fd[base + x];
            if (d == 255) continue;
            int p = fp[base + x];
            if (p > P->prog) continue;
            int g = fg[base + x];
            int core = core_lut[g][d], glow = glow_lut[g][d] * P->gain >> 8;
            if (P->prog - p < 14 && P->prog < 1023 && d < 48) core = core + (255 - core) / 2, glow += 60 - d;    /* the pen tip */
            if (!core && !glow) continue;
            uint32_t cc = core_rgb[g], gc = glow_rgb[g];
            int r = ((int)(cc >> 16) * core + (int)(gc >> 16) * glow) >> 8;
            int gg = ((int)(cc >> 8 & 255) * core + (int)(gc >> 8 & 255) * glow) >> 8;
            int b = ((int)(cc & 255) * core + (int)(gc & 255) * glow) >> 8;
            row[x] = addc(row[x], r, gg, b);
        }
    }
}

static void render_band(int part, int parts, void *arg)
{
    const struct fparams *P = arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    for (int y = y0; y < y1; y++) {
        uint32_t *row = ib + (size_t)y * (size_t)W;
        if (y < hy) sky_row(y, row, P);
        else if (y == hy) { for (int x = 0; x < W; x++) row[x] = 0x8CFFEC; }
        else floor_row(y, row, P);
    }
    /* stars (sky only) */
    for (int i = 0; i < NSTARS; i++) {
        int y = stars[i].y;
        if (y < y0 || y >= y1) continue;
        int tw = 160 + isin(stars[i].ph * 4 + P->t / 3) * 96 / 1024;
        int b = stars[i].b * tw >> 8;
        uint32_t *px = ib + (size_t)y * (size_t)W + stars[i].x;
        *px = addc(*px, b * 7 / 8, b, b);
    }
    logo_rows(y0, y1, P);
    /* the progress line */
    if (P->bar_a > 0) {
        int by = H - (90 * scale >> 10), bwid = W * 28 / 100, bxs = (W - bwid) / 2, fill = bwid * P->bar_p / 1000;
        for (int y = by; y < by + 3; y++) {
            if (y < y0 || y >= y1) continue;
            uint32_t *row = ib + (size_t)y * (size_t)W;
            for (int x = 0; x < bwid; x++) {
                int on = x < fill;
                int r = on ? 0x14 + (0x7A - 0x14) * x / bwid : 0x16, g = on ? 0xA3 + (0xF0 - 0xA3) * x / bwid : 0x46, b = on ? 0xA0 + (0xD2 - 0xA0) * x / bwid : 0x48;
                int a = P->bar_a;
                if (y != by + 1) a = a * 3 / 5;
                row[bxs + x] = gfx_mix(row[bxs + x], (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b, a);
            }
        }
    }
    /* the caption under the progress line, faded in with it */
    if (cap_ready && P->bar_a > 0) {
        int cy = H - (90 * scale >> 10) + (16 * scale >> 10), cx = (W - cap_w) / 2;
        for (int y = cy; y < cy + cap_h; y++) {
            if (y < y0 || y >= y1 || y >= H) continue;
            uint32_t *row = ib + (size_t)y * (size_t)W;
            const uint32_t *src = cap_px + (size_t)(y - cy) * (size_t)cap_w;
            for (int x = 0; x < cap_w; x++) {
                int a = (int)(src[x] >> 16 & 255) * P->bar_a / 255;
                if (a > 0 && cx + x >= 0 && cx + x < W) row[cx + x] = gfx_mix(row[cx + x], 0xE6FFFB, a * 7 / 8);
            }
        }
    }
    /* the reveal flash and the fade-in from black */
    if (P->flash > 0 || P->b < 256)
        for (int y = y0; y < y1; y++) {
            uint32_t *row = ib + (size_t)y * (size_t)W;
            for (int x = 0; x < W; x++) {
                uint32_t c = row[x];
                if (P->flash > 0) c = addc(c, P->flash / 6, P->flash / 3, P->flash / 3);
                if (P->b < 256) c = gfx_mix(0, c, P->b);
                row[x] = c;
            }
        }
}

static void params(int t, int permille, struct fparams *P)
{
    P->t = t;
    P->b = t >= 400 ? 256 : ease_out(t * 1024 / 400) / 4;
    P->scroll = (int)((int64_t)t * 0x10000 * 6 / 10 / 1000);      /* 0.6 grid rows per second */
    P->prog = t <= 400 ? -1 : t >= 1800 ? 1023 : ease_out((t - 400) * 1024 / 1400) * 1023 / 1024;
    if (t < 1800) P->gain = 80 + 176 * (t > 400 ? (t - 400) : 0) / 1400;
    else P->gain = 210 + isin((t - 1800) * 1024 / 2600 - 256) * 46 / 1024 + 46;
    int f = t - 1800;
    P->flash = f >= 0 && f < 600 ? (600 - f) * (600 - f) * 160 / 360000 : 0;
    P->bar_a = t < 1900 ? 0 : t > 2300 ? 256 : (t - 1900) * 256 / 400;
    P->bar_p = permille;
}

static void present_band(int part, int parts, void *arg)
{
    (void)arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *s = ib + (size_t)y * (size_t)W;
        for (int x = 0; x < W; x++) d[x] = s[x];
    }
}

static void frame(int t, int all_cpus)
{
    params(t, prog_permille, &fpar);
    if (all_cpus) { smp_run(render_band, &fpar); smp_run(present_band, 0); }
    else { render_band(0, 1, &fpar); present_band(0, 1, 0); }
    cur_t = t;
    nframes++;
}

/* ------------------------------------------------------------------ the clock and holds */
static void parse_holds(void)
{
    const char *v = kcmdline_get("intro.hold");
    nholds = 0;
    fade_hold = -1;
    if (!v) return;
    if (!strncmp(v, "fade:", 5)) { fade_hold = (int)kstrtol(v + 5, 0, 10); return; }
    while (*v && nholds < 8) {
        char *e;
        holds[nholds++] = (int)kstrtol(v, &e, 10);
        v = e;
        while (*v == ',') v++;
        if (e == v && *v && *v != ',') break;
    }
}

/* The animation clock follows real time, but a gap between two frames
 * counts for at most GAP_MAX ms: when CPU 0 draws a frame per
 * intro_progress call and a boot step takes seconds (a big file read over
 * ATA PIO), the logo carries on from where the screen last showed it
 * instead of jumping to the end. */
#define GAP_MAX 120
static int anim_now(void)
{
    uint64_t r = clock_ms(), d = r - clk_real;
    clk_real = r;
    clk_vt += (int)(d > GAP_MAX ? GAP_MAX : d);
    return clk_vt;
}

static void wait_ms(int ms)
{
    uint64_t end = clock_ms() + (uint64_t)ms;
    while (clock_ms() < end) __asm__ volatile ("pause");
}

/* draw the frame for now; handles holds; returns the frame's time */
static int step(int all_cpus)
{
    int t = anim_now();
    if (hold_k < nholds && t >= holds[hold_k]) {
        int h = holds[hold_k++];
        frame(h, all_cpus);
        klog(KLOG_INFO, "intro: hold t=%d", h);
        wait_ms(2000);
        held_ms += 2000;
        clk_real = clock_ms();
        clk_vt = h;
        t = h;
    } else frame(t, all_cpus);
    if (!revealed && t >= 1800) { revealed = 1; klog(KLOG_INFO, "intro: reveal t=%d", t); }
    last_frame_ms = clock_ms();
    return t;
}

static void chime(void)
{
    if (revealed && !chimed && sound_ready()) {
        chimed = 1;
        if (sound_startup())
            sound_play_event(SOUND_EV_BOOT);
        else
            klog(KLOG_INFO, "sound: startup sound off");
    }
}

static void ap_loop(void *arg)
{
    (void)arg;
    while (!ap_stop) {
        step(0);
        if (cur_t > 9000 && prog_permille >= 1000) break;
    }
}

/* ------------------------------------------------------------------ hooks */
void intro_begin(void)
{
    W = vga_w; H = vga_h;
    hy = H * 64 / 100;
    ib = kalloc_big((size_t)W * (size_t)H * 4);
    if (!ib) { dbg_print("intro: no memory, skipped\n"); return; }
    active = 1;
    t0_ms = clk_real = clock_ms();
    clk_vt = 0;
    parse_holds();
    build_field();
    build_stars();
    klog(KLOG_INFO, "intro: start %dx%d", W, H);
    step(0);
}

/* kern.c, once the root is mounted: the build under the progress line */
void intro_caption(const char *text)
{
    if (!active || cap_ready || !text || !*text) return;
    int w = txt_w(text, 1) + 4, h = TXT_H(1) + 2;
    uint32_t *px = kmalloc((size_t)w * (size_t)h * 4);
    if (!px) return;
    for (int i = 0; i < w * h; i++) px[i] = 0xFF000000u;
    txt(px, w, h, 2, 1, text, 0xFFFFFFFFu, 1);
    cap_px = px;
    cap_w = w;
    cap_h = h;
    __asm__ volatile ("" ::: "memory");
    cap_ready = 1;
    klog(KLOG_INFO, "intro: caption \"%s\"", text);
}

void intro_progress(int permille, const char *step_name)
{
    if (!active) return;
    static int said = -1;               /* the wait for the desktop's first frame calls this every round */
    if (permille != said) klog(KLOG_INFO, "intro: step %s %d t=%u", step_name ? step_name : "?", permille, (unsigned)(clock_ms() - t0_ms));
    said = permille;
    if (permille > prog_permille) prog_permille = permille > 1000 ? 1000 : permille;
    if (ap_cpu < 0 && smp_cpus() > 1 && !smp_ok) {
        smp_ok = 1;
        int c = smp_spawn_ap(ap_loop, 0);
        if (c >= 0) { ap_cpu = c; klog(KLOG_INFO, "intro: animating on CPU %d", c); }
    }
    if (ap_cpu < 0 && clock_ms() - last_frame_ms >= 15) step(smp_ok);
    chime();
}

static const uint32_t *fade_desk;
static int fade_s;
static void fade_band(int part, int parts, void *arg)
{
    (void)arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch(), s = fade_s;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *a = ib + (size_t)y * (size_t)W, *b = fade_desk + (size_t)y * (size_t)vga_w;
        for (int x = 0; x < W; x++) d[x] = gfx_mix(a[x], b[x], s);
    }
}

static void fade_frame(int f)
{
    fade_s = smooth(f * 1024 / FADE_MS) / 4;
    if (smp_cpus() > 1) smp_run(fade_band, 0);
    else fade_band(0, 1, 0);
}

void intro_finish(void)
{
    if (!active) { vga_present_rect(0, 0, vga_w, vga_h); return; }
    parse_holds();                      /* the command line may only now be readable */
    hold_k = 0;
    while (hold_k < nholds && holds[hold_k] <= cur_t) hold_k++;
    if (ap_cpu >= 0) {
        ap_stop = 1;
        while (smp_ap_running(ap_cpu)) __asm__ volatile ("pause");
    }
    prog_permille = 1000;
    /* play the rest of the logo (and any holds still due) */
    while (cur_t < INTRO_MIN_MS || hold_k < nholds) {
        step(smp_cpus() > 1);
        chime();
        if (cur_t > 9000 || clock_ms() - t0_ms > 9000 + held_ms) break;
    }
    if (!revealed) { revealed = 1; klog(KLOG_INFO, "intro: reveal t=%d", cur_t); }
    chime();
    if (nholds || fade_hold >= 0) frame(CANON_MS, smp_cpus() > 1);
    klog(KLOG_INFO, "intro: fade start t=%d", cur_t);
    fade_desk = vga_backbuf();
    uint64_t f0 = clock_ms();
    for (;;) {
        int f = (int)(clock_ms() - f0);
        if (fade_hold >= 0 && f >= fade_hold) {
            fade_frame(fade_hold);
            klog(KLOG_INFO, "intro: hold fade=%d", fade_hold);
            wait_ms(2000);
            f0 = clock_ms() - (uint64_t)fade_hold;
            fade_hold = -1;
            continue;
        }
        if (f >= FADE_MS) break;
        fade_frame(f);
    }
    vga_present_rect(0, 0, vga_w, vga_h);
    active = 0;
    klog(KLOG_INFO, "intro: done %u ms", (unsigned)(clock_ms() - t0_ms));
    klog(KLOG_INFO, "intro: %d frames, %s", nframes, ap_cpu >= 0 ? "animated on an AP" : "drawn on CPU 0");
}

/* ------------------------------------------------------------------ the shutdown screen
 * power.c shows it when the machine powers off or restarts (power_request),
 * while the safe shutdown runs: the intro's last frame, drawn by the code
 * above (the D, the wordmark, the stars and the grid; no progress line), with
 * "Powering Off" or "Restarting…" between the wordmark and the horizon.
 * power.c then fades it to black with intro_shutdown_level, paced to the
 * shutdown sound and held dim until the disks are clean.  The fade is ordered-dithered (4 x 4 Bayer, 12-bit
 * levels), so the dark gradients do not band as they dim.  The desktop stops
 * presenting while the screen is up (wm_present_enable(0)); a display
 * driver's hardware pointer gets an empty image.  Frames are drawn on every
 * CPU, like the intro's fade (busy CPUs sit out). */
static struct fparams sd_par;
static int sd_level, sd_on;
static const uint32_t sd_no_pointer[1] = { 0 };

static void sd_band(int part, int parts, void *arg)
{
    static const uint16_t bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
    (void)arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    uint32_t k = (uint32_t)sd_level;                /* 0..4096 */
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *s = ib + (size_t)y * (size_t)W;
        const uint16_t *bz = bayer + (y & 3) * 4;
        if (k >= 4096) {
            for (int x = 0; x < W; x++) d[x] = s[x];
            continue;
        }
        for (int x = 0; x < W; x++) {
            uint32_t c = s[x], e = (uint32_t)bz[x & 3] * 256 + 128;
            uint32_t r = ((c >> 16 & 255) * k + e) >> 12, g = ((c >> 8 & 255) * k + e) >> 12, b = ((c & 255) * k + e) >> 12;
            d[x] = r << 16 | g << 8 | b;
        }
    }
}

static void sd_present(int level)
{
    sd_level = level;
    if (smp_cpus() > 1) smp_run(sd_band, 0);
    else sd_band(0, 1, 0);
}

/* Draw the screen at full brightness.  0, or -1 (the boot intro still owns
 * the screen, or no memory): the screen is left as it is. */
int intro_shutdown_show(int reboot)
{
    if (active || sd_on || !vga_fb() || vga_w <= 0 || vga_h <= 0) return -1;
    uint64_t t0 = clock_ms();
    if (!ib || W != vga_w || H != vga_h) {       /* no intro frame of this size yet */
        W = vga_w; H = vga_h;
        hy = H * 64 / 100;
        ib = kalloc_big((size_t)W * (size_t)H * 4);
        if (!ib) { klog(KLOG_WARN, "intro: no memory for the shutdown screen"); return -1; }
        build_field();
        build_stars();
    }
    params(CANON_MS, 1000, &sd_par);
    sd_par.bar_a = 0;                           /* no progress line */
    if (smp_cpus() > 1) smp_run(render_band, &sd_par);
    else render_band(0, 1, &sd_par);
    /* the words, centred between the wordmark (design rows 236-292 below
     * the logo's centre) and the horizon, with a soft shadow */
    const char *msg = reboot ? "Restarting..." : "Powering Off";
    int wb = lcy + (292 * scale >> 10), lh = TXT_H(2);
    int tx = (W - txt_w(msg, 2)) / 2, ty = wb + (hy - wb - lh) / 2;
    if (ty < wb + 4) ty = wb + 4;
    txt(ib, W, H, tx, ty + 2, msg, 0x8C041618u, 2);
    txt(ib, W, H, tx, ty, msg, 0xFFE6FFFBu, 2);
    vga_hw_cursor(sd_no_pointer, 1, 1, 0, 0, 0, 0);
    wm_present_enable(0);
    sd_on = 1;
    sd_present(4096);
    klog(KLOG_INFO, "intro: shutdown screen \"%s\" %dx%d in %u ms", reboot ? "Restarting" : "Powering Off",
         W, H, (unsigned)(clock_ms() - t0));
    return 0;
}

/* The status screen (the installer now, Recovery Mode later): the intro's
 * last frame with its progress line at permille (-1: none), a heading and a
 * line between the wordmark and the horizon.  Call again for every change;
 * intro_shutdown_end gives the screen back.  0, or -1 as above. */
int intro_status_detail(const char *head, const char *line, int permille, const char *const *det, int ndet);
int intro_status(const char *head, const char *line, int permille)
{
    return intro_status_detail(head, line, permille, 0, 0);
}

/* the same with detail lines under the horizon (small font; the first n_strong bright) */
int intro_status_detail(const char *head, const char *line, int permille, const char *const *det, int ndet)
{
    if (active || !vga_fb() || vga_w <= 0 || vga_h <= 0) return -1;
    if (!ib || W != vga_w || H != vga_h) {
        W = vga_w; H = vga_h;
        hy = H * 64 / 100;
        ib = kalloc_big((size_t)W * (size_t)H * 4);
        if (!ib) return -1;
        build_field();
        build_stars();
    }
    params(CANON_MS, permille < 0 ? 0 : permille > 1000 ? 1000 : permille, &sd_par);
    if (permille < 0) sd_par.bar_a = 0;
    if (smp_cpus() > 1) smp_run(render_band, &sd_par);
    else render_band(0, 1, &sd_par);
    int wb = lcy + (292 * scale >> 10), lh = TXT_H(2), lb = TXT_H(1);
    int ty = wb + 18 + (hy - wb - 18 - lh - lb - 10) / 2;
    if (ty < wb + 18) ty = wb + 18;
    const char *t[2] = { head, line };
    for (int i = 0; i < 2; i++) {
        if (!t[i] || !*t[i]) continue;
        int sc = i ? 1 : 2, tx = (W - txt_w(t[i], sc)) / 2, y = i ? ty + lh + 10 : ty;
        txt(ib, W, H, tx, y + 2, t[i], 0x8C041618u, sc);
        txt(ib, W, H, tx, y, t[i], i ? 0xFFC4ECE8u : 0xFFE6FFFBu, sc);
    }
    int ls = TXT_H(1) + 4, dy = hy + 24, dw = 0;
    for (int i = 0; i < ndet; i++) if (det[i]) { int w = txt_w(det[i], 1); if (w > dw) dw = w; }
    int dx = (W - dw) / 2;
    if (ndet > 0) fill_round(ib, W, H, dx - 16, dy - 10, dw + 32, ndet * ls + 16, 8, 0x96041416u);
    for (int i = 0; i < ndet && dy + ls < H; i++, dy += ls)
        if (det[i]) txt(ib, W, H, dx, dy, det[i], i < 4 ? 0xFFE6FFFBu : 0xFFA0CCC8u, 1);
    if (!sd_on) { vga_hw_cursor(sd_no_pointer, 1, 1, 0, 0, 0, 0); wm_present_enable(0); sd_on = 1; }
    sd_present(4096);
    return 0;
}

/* The screen at brightness k (0 black .. 4096 full); power.c times it. */
void intro_shutdown_level(int k)
{
    if (!sd_on) return;
    sd_present(k < 0 ? 0 : k > 4096 ? 4096 : k);
}

/* The power-off did not happen: give the screen back to the desktop. */
void intro_shutdown_end(void)
{
    if (!sd_on) return;
    sd_on = 0;
    wm_present_enable(1);
}
