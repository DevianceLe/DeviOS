/* original art).
 *
 * The owner: "I want a new bootscreen like we are transforming into a new universe and into the desktop".
 * One continuous shot from power-on to the desktop, drawn from numbers (integer maths only):
 *
 *     0 -  950 ms  the void: darkness, then a single point of light that gathers itself, two heartbeats
 *   950 - 2300     the birth: a flash and a ring of light rush outwards; stars stream past (we travel),
 *                  slow down and settle into a starfield
 *  1150 - 2900     a galaxy forms around the light: scattered dust swirls into two arms and a glowing heart,
 *                  in the accent's colours (teal, or the account's: Purple for the sign-in screen)
 *  2600 - 3750     the new world: the galaxy winds into its heart, which becomes the sun; the planet's
 *                  horizon rises from below with its grid, catches the sun at its rim; the sky dawns, the faint
 *                  stars fade.  What is left is the desktop's own picture ("Teal Horizon", tools/mkwallpaper.py:
 *                  the same horizon row, sun, grid and colours)
 *  3750 -          the calm: stars twinkle, the sun's glow breathes, now and then a shooting star; the
 *                  progress line and the build under it
 *  hand-over       the desktop is born from the sun's light: a soft wave runs out from the sun and the
 *                  desktop's first frame (or the sign-in screen) is there inside it
 *
 * Everything scales with the screen's height (designed at 1080 lines) and centres on its width, so any
 * BIOS (VBE) or UEFI (GOP) mode works.  A frame is table lookups and adds: distances come from tables
 * indexed by the squared distance, the nebula is drawn at a quarter of the size and enlarged.
 *
 * This file needs only <stdint.h>, <stddef.h>, introops.h's struct intro_frame and two calls from the file
 * that includes it: uv_alloc(n) and uv_free(p).  intro_mod.c includes it into intro.ko; the PC's picture
 * harness includes it as it is. */

/* ------------------------------------------------------------------ the timeline (ms) */
#define T_DROP0    150          /* a drop of light starts to fall into dark water */
#define T_IMPACT   800          /* it meets its reflection: ripples */
#define T_BURST    950          /* the ripple stands up: the birth */
#define T_GAL0     1150         /* dust starts to swirl */
#define T_GALF     2500         /* the galaxy has formed */
#define T_COL0     2700         /* it winds into its heart ... */
#define T_COL1     3450         /* ... which is the sun */
#define T_RISE0    2600         /* the horizon rises ... */
#define T_RISE1    3700         /* ... and stands */
#define T_DAWN0    2750
#define T_DAWN1    3700
#define T_REST     3750         /* the scene is the desktop's picture: the hand-over may start */
#define T_FADE     800          /* the hand-over: the sun's wave; the desktop then arrives (dv-shell, /proc/intro) */

/* ------------------------------------------------------------------ the look's colours */
struct uv_pal {
    uint32_t top, mid, hor;     /* the sky: top, middle, at the horizon */
    uint32_t floor0, floor1;    /* the ground: at the horizon, at the bottom */
    uint32_t orb, orbhi;        /* the sun, and the light at its top */
    uint32_t grid, glow, line;  /* grid lines, their glow, the horizon line */
    uint32_t neb1, neb2, neb3;  /* the nebula: arms, outer dust, the heart */
    uint32_t star;
    uint32_t neb4;              /* machine-color: a third tone of the dust and the heart's halo (uv_more_colour) */
};
#define NPAL 15
/* tools/mkwallpaper.py's "dusk" (Teal Horizon, /pictures/wallpaper.bmp) and "purple" (Dusk Horizon, Purple's picture) */
static const struct uv_pal pal_teal = {
    0x06191C, 0x0B3A40, 0x17A79F, 0x082629, 0x040F11, 0x7FF0DC, 0xC8FFF4, 0x22C4B8, 0x2BD0BE, 0xC8FFF4,
    0x1FB8A8, 0x2A6FD0, 0xB4FFF0, 0xEBDCFF, 0 };
static const struct uv_pal pal_purple = {
    0x120A22, 0x2A1450, 0xB04ACF, 0x1A0B30, 0x0B0614, 0xF07AC8, 0xFFE6F6, 0xC25BEA, 0xE35FB8, 0xFFC4F0,
    0xA04AD8, 0x4A3AD8, 0xFFD2F4, 0xEBDCFF, 0 };

/* the universal look ("Have a universal boot startup and shutdown not based on the appearance color"): the
 * boot and the shutdown are these colours on every machine and for every account.  Deep-space blues, a teal sea of
 * light, a gold sun, magenta and gold in the galaxy.  The desktop's picture (the same scene) is in each machine's own
 * colour (uv_look, dv-compositor's comp_wallgen.c), and the hand-over's wave recolours the one into the other. */
static const struct uv_pal pal_universal = {
    0x040818, 0x0D1F56, 0x1FA6D8, 0x0A1840, 0x03060F, 0xFFD685, 0xFFF8E4, 0x2F9FE6, 0x2CC8E0, 0xD2F7FF,
    0x22C0D8, 0xD84CC8, 0xFFE6B4, 0xEBDCFF, 0xF2B84A };

/* ------------------------------------------------------------------ state */
static int W, H;                        /* the screen */
static int hy, ox, oy, R;               /* the final horizon row, the sun's centre and radius (px) */
static int sh_o, sh_d;                  /* the distance tables' shifts */
static uint16_t *dO;                    /* distance to the sun's centre, 1/4 px, by d2 >> sh_o */
static uint8_t *hlO;                    /* the sun's halo by the same index (0..140) */
static uint16_t *dD;                    /* distance, 1/4 px, by d2 >> sh_d (any centre on the screen) */
static int32_t *vc, *vr;                /* the vignette: column and row parts, 1/65536 */
static uint16_t *colh;                  /* the horizon line's fall-off to the sides, 0..256 */
static uint16_t *edgec;                 /* the grid's fall-off to the sides, 0..256 */
static uint32_t *skyrow;                /* the sky's colour per row, this frame */
static int sintab[1025];                /* a turn in 1024 steps, x16384 */
static uint32_t ext[1025];              /* e^(-k/64), 16.16 */
static uint8_t glow_lut[256];           /* a line's soft glow by its distance (1/4 px) */
#define SPARK_TAB 8192
static uint16_t spark_tab[SPARK_TAB];   /* this frame's halo of the point of light by distance (1/2 px), 0..1024 */
static int spark_box;                   /* its reach, px */
static uint16_t core_lut[64];           /* a line's core by its distance (1/16 px), 0..256 */
static int lw16;                        /* the lines' half width, 1/16 px */
static uint32_t *cache;                 /* the still scene (sky, sun, ground), kept once it stands: a frame is a copy then */
static int cache_state, cache_key;      /* 0 none, 1 filled by the last frame, 2 good; for this look */
static int setup_done;

/* the look that comes next: rooted() (intro_mod.c) sets it once; prepare() fades to it */
static struct uv_pal pal_start;         /* the universal look: the intro's and the shutdown's colours (no uv_look in the kernel) */
static struct uv_pal pal_want;
static volatile int pal_gen;            /* 0: teal; > 0: pal_want is set (written before the generation) */
static int pal_seen, pal_t0 = -1;
static struct uv_pal P;                 /* this frame's colours */

/* ------------------------------------------------------------------ numbers */
static uint32_t uv_isqrt(uint64_t v)
{
    uint64_t r = 0, b = (uint64_t)1 << 62;
    while (b > v) b >>= 2;
    while (b) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return (uint32_t)r;
}

static int fsin(uint32_t ph)            /* ph: 1/65536 turn; -16384..16384 */
{
    ph &= 0xFFFF;
    int i = (int)(ph >> 6), f = (int)(ph & 63);
    return sintab[i] + (((sintab[i + 1] - sintab[i]) * f) >> 6);
}
static int fcos(uint32_t ph) { return fsin(ph + 16384); }

static uint32_t expq(int k)             /* e^(-k/64), 16.16; k >= 0 */
{
    if (k < 0) return 65536;
    return k > 1024 ? 0 : ext[k];
}

static int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }

static int ph(int t, int a, int b)      /* 0..1024 between a and b */
{
    if (t <= a) return 0;
    if (t >= b) return 1024;
    return (int)((int64_t)(t - a) * 1024 / (b - a));
}
static int smooth(int k) { k = clampi(k, 0, 1024); return (int)((int64_t)k * k * (3072 - 2 * k) >> 20); }
static int ease_out(int k) { k = clampi(k, 0, 1024); int u = 1024 - k; return 1024 - (int)((int64_t)u * u / 1024 * u / 1024); }
static int ease_in(int k) { k = clampi(k, 0, 1024); return (int)((int64_t)k * k / 1024 * k / 1024); }

static int U(int px) { return (int)((int64_t)px * H / 1080); }  /* a length on a 1080-line screen, on this one */

static uint32_t mixc(uint32_t a, uint32_t b, int k)            /* k 0..256 */
{
    int r = (int)(a >> 16 & 255), g = (int)(a >> 8 & 255), bl = (int)(a & 255);
    r += (((int)(b >> 16 & 255) - r) * k) >> 8;
    g += (((int)(b >> 8 & 255) - g) * k) >> 8;
    bl += (((int)(b & 255) - bl) * k) >> 8;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)bl;
}
static uint32_t scalec(uint32_t c, int k)                      /* k 0..256 */
{
    return (((c >> 16 & 255) * (uint32_t)k >> 8) << 16) | (((c >> 8 & 255) * (uint32_t)k >> 8) << 8) | ((c & 255) * (uint32_t)k >> 8);
}
static inline uint32_t addc(uint32_t c, int r, int g, int b)
{
    r += (int)(c >> 16 & 255); g += (int)(c >> 8 & 255); b += (int)(c & 255);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}
static inline uint32_t addk(uint32_t c, uint32_t col, int k)   /* c + col * k / 256, k 0..1024 */
{
    return addc(c, (int)(col >> 16 & 255) * k >> 8, (int)(col >> 8 & 255) * k >> 8, (int)(col & 255) * k >> 8);
}

static uint32_t rs;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static int rndn(int n) { return n > 0 ? (int)(rnd() % (uint32_t)n) : 0; }

/* the accent's hue: the teal look turned to another colour (as the desktop turns its built-in picture) */
static void rgb_hsv(uint32_t c, int *h, int *s, int *v)       /* h 0..1535, s, v 0..255 */
{
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b), d = mx - mn;
    *v = mx;
    *s = mx ? d * 255 / mx : 0;
    if (!d) { *h = 0; return; }
    if (mx == r) *h = (256 * (g - b) / d + 1536) % 1536;
    else if (mx == g) *h = 512 + 256 * (b - r) / d;
    else *h = 1024 + 256 * (r - g) / d;
}
static uint32_t hsv_rgb(int h, int s, int v)
{
    h = ((h % 1536) + 1536) % 1536;
    int sec = h >> 8, f = h & 255;
    int p = v * (255 - s) / 255, q = v * (255 - s * f / 255) / 255, t = v * (255 - s * (255 - f) / 255) / 255, r, g, b;
    switch (sec) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
    }
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* machine-color, "you are allowed to give it more color": the galaxy and the ripples' light get two more
 * tones beside the look's own, from the accent's hue: the outer dust and the rims its split complement (teal: a
 * magenta), a part of the arms and the heart's halo the third of a triad (teal: a gold).  Only the nebula, the
 * rings and the drops use them: the still scene (the desktop's picture) has none of them. */
static void uv_more_colour(struct uv_pal *p, uint32_t accent)
{
    int h, s, v;
    rgb_hsv(accent & 0xFFFFFF, &h, &s, &v);
    if (s < 40) rgb_hsv(0x14A3A0, &h, &s, &v);
    p->neb2 = hsv_rgb(h + 640, 185, 230);
    p->neb4 = hsv_rgb(h + 1024, 165, 245);
}

/* the colours for an accent: Purple's own picture for Purple, the teal one turned for any other */
static void uv_pal_for(uint32_t accent, struct uv_pal *out)
{
    accent &= 0xFFFFFF;
    if (accent == 0xA855D9) { *out = pal_purple; uv_more_colour(out, accent); return; }
    *out = pal_teal;
    int ah, as, av, th, ts, tv;
    rgb_hsv(accent, &ah, &as, &av);
    rgb_hsv(0x14A3A0, &th, &ts, &tv);
    if (as >= 40 && accent != 0x14A3A0) {                       /* teal itself, or no colour to turn to: as it is */
        uint32_t *c = &out->top;
        for (int i = 0; i < NPAL; i++) {
            int h, s, v;
            if (c[i] == pal_teal.star) continue;
            rgb_hsv(c[i], &h, &s, &v);
            c[i] = hsv_rgb(h + ah - th, s, v);
        }
    }
    uv_more_colour(out, accent);
}

/* ------------------------------------------------------------------ the stars */
#define NSTAR 640
#define NKEEP 46                         /* the ones the desktop's sky keeps */
struct uv_star {
    int fx, fy;                         /* where it ends, px (relative to the final centre: dx, dy) */
    int zf;                             /* its depth there, 16.16 */
    uint8_t bw, bf, sz, keep;           /* brightness while we travel, at the end (keepers), size class */
    uint16_t ph;                        /* twinkle phase */
};
static struct uv_star *stars;
static int zn = 13107, zr = 52429;      /* depths 0.2 .. 1.0 */
#define V0 5                            /* the travel's start speed, depth units a second */
#define TAU 380                         /* its slowing, ms */
static int64_t dtot;                    /* the whole travel, 16.16 */

/* where a star is now: px, 1/16 (head), its tail, brightness 0..256 */
struct uv_spot { int x0, y0, x1, y1; int b; uint32_t col; uint8_t sz; uint8_t line; uint8_t low; };   /* low: on the ground too */
static struct uv_spot *spots;
static int nspots;

/* rings of light: the ripples of the first drop, which stand up into the birth's ring; the ripples on the sea */
struct uv_ring { int cx16, cy16, r4, w4, b, asp; uint32_t ci, co; int floor; };   /* asp: height / width, 1/256 */
#define NRING 12
static struct uv_ring rings[NRING];
static int nrings;

/* falling drops: a teardrop that bends what is behind it (upside down, as a lens), a rim and a highlight */
struct uv_drop { int x16, y16, r16, b, glow; };
#define NDROP 6
static struct uv_drop drops[NDROP];
static int ndrops;

/* ------------------------------------------------------------------ the galaxy */
#define NGAL 2200
#define NPUFF 420
struct uv_dust { int16_t r; uint16_t th0, sth; int16_t rs; uint16_t w; uint8_t b, sz, ci; };
static struct uv_dust *dust, *puffs;
static uint16_t *neb;                   /* the nebula at a quarter of the size: r, g, b per pixel */
static int LW, LH;
static int nb_x0, nb_x1, nb_y0, nb_y1;  /* what this frame touched (quarter pixels) */

/* ------------------------------------------------------------------ the words: "DeviOS · Build 293.1"
 * The owner: "Make sure it says DeviOS with the Build Number".  Original lettering: monoline strokes (lines, arcs and
 * dots on a cap height of 100 units, round pen ends).  A line of words is a distance map (1/4 px, 255 = far) made
 * once; a frame looks the letters and their glow up in two tables.  "DeviOS" rises with the sun and stays through the
 * calm; the build (the release file's number and point, rooted()) joins it when the root is mounted, the name sliding
 * aside if that comes late; the hand-over takes both into the desktop.  The shutdown keeps them, with its line. */
#define T_TITLE0  3000
#define T_TITLE1  3650
enum { GL_END = 0, GL_LINE = 1, GL_ARC = 2, GL_DOT = 3 };
/* each: the character, its advance, then strokes: LINE x0 y0 x1 y1, ARC cx cy rx ry a0 a1 (degrees, 90 is down),
 * DOT x y; y 0 is the cap's top, 100 the baseline, 30 the lower case's top; '*' is the middle dot */
static const int16_t uv_glyphs[] = {
    'D', 80, GL_LINE, 0, 0, 0, 100, GL_LINE, 0, 0, 30, 0, GL_LINE, 0, 100, 30, 100, GL_ARC, 30, 50, 42, 50, -90, 90, GL_END,
    'O', 96, GL_ARC, 46, 50, 46, 50, 0, 360, GL_END,
    'S', 70, GL_ARC, 34, 26, 32, 26, -25, -270, GL_ARC, 34, 76, 34, 24, -90, 150, GL_END,
    'B', 74, GL_LINE, 0, 0, 0, 100, GL_LINE, 0, 0, 34, 0, GL_LINE, 0, 48, 36, 48, GL_LINE, 0, 100, 38, 100,
         GL_ARC, 34, 24, 24, 24, -90, 90, GL_ARC, 38, 74, 26, 26, -90, 90, GL_END,
    'R', 72, GL_LINE, 0, 100, 0, 0, GL_LINE, 0, 0, 34, 0, GL_ARC, 34, 25, 26, 25, -90, 90, GL_LINE, 34, 50, 0, 50,
         GL_LINE, 30, 50, 64, 100, GL_END,
    'a', 68, GL_ARC, 30, 65, 30, 35, 0, 360, GL_LINE, 60, 30, 60, 100, GL_END,
    'd', 70, GL_ARC, 30, 65, 30, 35, 0, 360, GL_LINE, 60, 0, 60, 100, GL_END,
    'e', 74, GL_LINE, 2, 65, 68, 65, GL_ARC, 35, 65, 33, 35, 0, -300, GL_END,
    'g', 68, GL_ARC, 30, 63, 30, 33, 0, 360, GL_LINE, 60, 30, 60, 108, GL_ARC, 30, 108, 30, 22, 0, 150, GL_END,
    'h', 66, GL_LINE, 0, 0, 0, 100, GL_ARC, 30, 60, 30, 30, 180, 360, GL_LINE, 60, 60, 60, 100, GL_END,
    'i', 20, GL_LINE, 6, 30, 6, 100, GL_DOT, 6, 8, GL_END,
    'l', 20, GL_LINE, 6, 0, 6, 100, GL_END,
    'n', 66, GL_LINE, 0, 30, 0, 100, GL_ARC, 30, 60, 30, 30, 180, 360, GL_LINE, 60, 60, 60, 100, GL_END,
    'o', 72, GL_ARC, 34, 65, 34, 35, 0, 360, GL_END,
    'r', 46, GL_LINE, 0, 30, 0, 100, GL_ARC, 28, 64, 28, 34, 180, 285, GL_END,
    's', 60, GL_ARC, 29, 47, 26, 17, -20, -270, GL_ARC, 29, 82, 28, 18, -90, 150, GL_END,
    't', 44, GL_LINE, 14, 8, 14, 86, GL_ARC, 28, 86, 14, 14, 180, 75, GL_LINE, 0, 32, 38, 32, GL_END,
    'u', 70, GL_LINE, 0, 30, 0, 70, GL_ARC, 30, 70, 30, 30, 180, 0, GL_LINE, 60, 30, 60, 100, GL_END,
    'v', 66, GL_LINE, 0, 30, 31, 100, GL_LINE, 31, 100, 62, 30, GL_END,
    'w', 92, GL_LINE, 0, 30, 22, 100, GL_LINE, 22, 100, 45, 42, GL_LINE, 45, 42, 68, 100, GL_LINE, 68, 100, 90, 30, GL_END,
    '0', 68, GL_ARC, 32, 50, 30, 50, 0, 360, GL_END,
    '1', 50, GL_LINE, 6, 20, 28, 0, GL_LINE, 28, 0, 28, 100, GL_END,
    '2', 68, GL_ARC, 31, 29, 29, 29, -165, 35, GL_LINE, 55, 46, 2, 100, GL_LINE, 2, 100, 62, 100, GL_END,
    '3', 68, GL_ARC, 31, 26, 28, 25, -160, 90, GL_ARC, 31, 75, 31, 24, -90, 160, GL_END,
    '4', 68, GL_LINE, 46, 100, 46, 0, GL_LINE, 46, 0, 0, 70, GL_LINE, 0, 70, 64, 70, GL_END,
    '5', 68, GL_LINE, 58, 0, 6, 0, GL_LINE, 6, 0, 9, 44, GL_ARC, 31, 67, 31, 33, -135, 150, GL_END,
    '6', 68, GL_ARC, 32, 67, 30, 33, 0, 360, GL_LINE, 48, 0, 4, 60, GL_END,
    '7', 64, GL_LINE, 0, 0, 60, 0, GL_LINE, 60, 0, 18, 100, GL_END,
    '8', 68, GL_ARC, 32, 25, 26, 25, 0, 360, GL_ARC, 32, 75, 30, 25, 0, 360, GL_END,
    '9', 68, GL_ARC, 32, 33, 30, 33, 0, 360, GL_LINE, 60, 40, 16, 100, GL_END,
    '.', 22, GL_DOT, 6, 100, GL_END,
    '*', 26, GL_DOT, 10, 55, GL_END,
    ' ', 30, GL_END,
    0
};

static const int16_t *glyph_of(int c)
{
    for (const int16_t *g = uv_glyphs; *g; ) {
        if (*g == c) return g;
        g += 2;
        while (*g != GL_END) g += *g == GL_LINE ? 5 : *g == GL_ARC ? 7 : 3;
        g++;
    }
    return 0;
}

struct uv_words {
    int w, h, ox, oy, adv;                  /* the map; where the line's pen starts in it (cap top); its width, px */
    uint8_t *d;                             /* distance to the nearest stroke, 1/4 px */
    uint8_t core[256], glow[256];           /* by distance: the letters' cover and their glow, 0..255 */
};

/* one stroke piece into the map: (ax, ay)-(bx, by) in 1/16 px of the map; grow16 makes it fatter (the dots) */
static void words_seg(struct uv_words *o, int ax, int ay, int bx, int by, int reach16, int grow16)
{
    int xa = ((ax < bx ? ax : bx) - reach16) >> 4, xb = ((ax > bx ? ax : bx) + reach16) / 16 + 1;
    int ya = ((ay < by ? ay : by) - reach16) >> 4, yb = ((ay > by ? ay : by) + reach16) / 16 + 1;
    if (xa < 0) xa = 0;
    if (ya < 0) ya = 0;
    if (xb > o->w) xb = o->w;
    if (yb > o->h) yb = o->h;
    int64_t dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy, r2 = (int64_t)reach16 * reach16;
    for (int y = ya; y < yb; y++) {
        uint8_t *row = o->d + (size_t)y * (size_t)o->w;
        for (int x = xa; x < xb; x++) {
            int64_t qx = x * 16 + 8 - ax, qy = y * 16 + 8 - ay, ex = qx, ey = qy;
            if (l2) {
                int64_t tq = qx * dx + qy * dy;
                if (tq > 0) {
                    if (tq >= l2) { ex = qx - dx; ey = qy - dy; }
                    else { ex = qx - dx * tq / l2; ey = qy - dy * tq / l2; }
                }
            }
            int64_t e2 = ex * ex + ey * ey;
            if (e2 >= r2) continue;
            int d16 = (int)uv_isqrt((uint64_t)e2) - grow16;
            int d4 = d16 < 0 ? 0 : d16 / 4;
            if (d4 > 254) d4 = 254;
            if (d4 < row[x]) row[x] = (uint8_t)d4;
        }
    }
}

/* a line of words at cap16 (1/16 px), pen half width hw16, glow glow16; 0, or -1 (no memory) */
static int words_make(struct uv_words *o, const char *s, int cap16, int hw16, int glow16, int track)
{
    int adv = 0, n = 0;
    for (const char *c = s; *c; c++) { const int16_t *g = glyph_of(*c); if (g) { adv += g[1] + track; n++; } }
    if (n) adv -= track;
    int reach16 = hw16 + glow16 * 3 + 16, pad = reach16 / 16 + 2;
    o->adv = (int)((int64_t)adv * cap16 / 1600);
    o->w = o->adv + 2 * pad;
    o->h = cap16 * 130 / 1600 + 2 * pad;                                 /* g goes below the line */
    o->ox = pad;
    o->oy = pad;
    o->d = uv_alloc((size_t)o->w * (size_t)o->h);
    if (!o->d) return -1;
    memset(o->d, 255, (size_t)o->w * (size_t)o->h);
    int64_t pen = 0;                                                     /* units x 64 */
    for (const char *c = s; *c; c++) {
        const int16_t *g = glyph_of(*c);
        if (!g) continue;
        const int16_t *k = g + 2;
#define WX(u64) (pad * 16 + (int)(((pen) + (u64)) * cap16 / 6400))
#define WY(u64) (pad * 16 + (int)((int64_t)(u64) * cap16 / 6400))
        while (*k != GL_END) {
            if (*k == GL_LINE) {
                words_seg(o, WX(k[1] * 64), WY(k[2] * 64), WX(k[3] * 64), WY(k[4] * 64), reach16, 0);
                k += 5;
            } else if (*k == GL_DOT) {
                words_seg(o, WX(k[1] * 64), WY(k[2] * 64), WX(k[1] * 64), WY(k[2] * 64), reach16, hw16 * 2 / 5);
                k += 3;
            } else {
                int a0 = k[5], a1 = k[6], span = a1 > a0 ? a1 - a0 : a0 - a1, steps = span / 8 + 1;
                int px = 0, py = 0;
                for (int i = 0; i <= steps; i++) {
                    uint32_t ph_ = (uint32_t)(int32_t)((int64_t)(a0 + (a1 - a0) * i / steps) * 65536 / 360);
                    int x64 = k[1] * 64 + (int)((int64_t)k[3] * 64 * fcos(ph_) / 16384);
                    int y64 = k[2] * 64 + (int)((int64_t)k[4] * 64 * fsin(ph_) / 16384);
                    int X = WX(x64), Y = WY(y64);
                    if (i) words_seg(o, px, py, X, Y, reach16, 0);
                    px = X; py = Y;
                }
                k += 7;
            }
        }
#undef WX
#undef WY
        pen += (int64_t)(g[1] + track) * 64;
    }
    int gs = glow16 > 0 ? glow16 : 1;
    int64_t edge = expq((reach16 - 16 - hw16) * 64 / gs);                 /* the glow ends at the map's reach: from there 0 */
    for (int i = 0; i < 256; i++) {
        int d16 = i * 4;
        int c = (hw16 + 8 - d16) * 16;
        o->core[i] = (uint8_t)(c <= 0 ? 0 : c >= 255 ? 255 : c);
        int e = d16 - hw16;
        int64_t v = e <= 0 ? 65536 : (int64_t)expq(e * 64 / gs);
        v = v <= edge ? 0 : (v - edge) * 255 / (65536 - edge);
        o->glow[i] = (uint8_t)(i == 255 ? 0 : v);
    }
    return 0;
}

static void words_free(struct uv_words *o) { uv_free(o->d); o->d = 0; }

/* the words of a frame: "DeviOS" (A), the build (B, from rooted()), the shutdown's line (C) */
static struct uv_words wA, wB, wC;
static volatile int wB_gen;             /* > 0: wB is made (written before the generation) */
static int wB_seen, wB_t0;

/* lay them over rows [y0, y1): map m at (x, y), alpha a 0..256, letters in tc, glow in gc */
static void words_rows(uint32_t *buf, int y0, int y1, const struct uv_words *m, int x, int y, int a, uint32_t tc, uint32_t gc, int gk)
{
    if (!m->d || a <= 0) return;
    int ya = y < y0 ? y0 : y, yb = y + m->h > y1 ? y1 : y + m->h, xa = x < 0 ? 0 : x, xb = x + m->w > W ? W : x + m->w;
    for (int yy = ya; yy < yb; yy++) {
        uint32_t *row = buf + (size_t)yy * (size_t)W;
        const uint8_t *d = m->d + (size_t)(yy - y) * (size_t)m->w - x;
        for (int xx = xa; xx < xb; xx++) {
            int k = d[xx];
            if (k == 255) continue;
            uint32_t c = row[xx];
            int g = m->glow[k] * a >> 8;
            if (g) c = addk(c, gc, g * gk >> 8);
            int v = m->core[k] * a >> 8;
            if (v) c = mixc(c, tc, v + (v >> 7));
            row[xx] = c;
        }
    }
}

/* ------------------------------------------------------------------ this frame */
static struct {
    int t, still;
    int cx16, cy16;                     /* the centre of the cosmos, 1/16 px */
    int yh;                             /* the horizon's row now (H or more: not up yet) */
    int zs;                             /* the grid's offset, 16.16 (0 at rest) */
    int dawn, orbA, haloG, lineG;       /* 0..256 */
    int flash;                          /* added light 0..255 */
    int spark_b, spark_rh4;             /* the point of light: brightness 0..1024, halo radius 1/4 px */
    int sx16, sy16;                     /* where it is (it falls first) */
    int core;                           /* 1: its hard core shows (after the drop has landed) */
    int surf_y, surf_b;                 /* the dark water's surface at the start: its row, its sheen 0..256 */
    int wave;                           /* the ground is water while it rises: 0..1024, 0 at rest */
    int glit;                           /* the sun's glitter on that water, 0..256 */
    int neb_on;                         /* 0..256 */
    int cache;                          /* 0: draw the scene; 1: draw it and keep it; 2: copy it */
    int bar_a, prog;
    const uint32_t *cap; int cap_w, cap_h;
    int cap_x0;                         /* the caption from this column on (the title shows the build: only its hint) */
    uint32_t disc_col[3];               /* precomputed per frame */
    int ta, tA_x, tA_y, tB_x, tB_y, tB_a, tC_x, tC_y;   /* the words: alpha 0..256, where their maps go */
    int rev, rev_end, rev_u;            /* the shutdown: the story backwards; its last part (the drop), ms into it */
} F;
static int REV;                         /* uv_sd_prepare: this frame is the shutdown's */

/* ------------------------------------------------------------------ setup */
static void uv_free_all(void)
{
    uv_free(dO); uv_free(hlO); uv_free(dD); uv_free(vc); uv_free(vr); uv_free(colh); uv_free(edgec);
    uv_free(skyrow); uv_free(stars); uv_free(spots); uv_free(dust); uv_free(puffs); uv_free(neb); uv_free(cache);
    dO = 0; hlO = 0; dD = 0; vc = 0; vr = 0; colh = 0; edgec = 0; skyrow = 0; stars = 0; spots = 0; dust = 0; puffs = 0; neb = 0;
    cache = 0;
    cache_state = 0;
    words_free(&wA); words_free(&wB); words_free(&wC);
    wB_gen = 0; wB_seen = 0;
    setup_done = 0;
}

static int shift_for(uint64_t maxd2)
{
    int s = 0;
    while ((maxd2 >> s) >= 65535) s++;
    return s;
}

static int uv_setup(int w, int h)
{
    if (w < 64 || h < 64 || w > 8192 || h > 8192) return -1;
    if (setup_done && w == W && h == H) return 0;
    uv_free_all();
    W = w; H = h;
    hy = H * 64 / 100;
    ox = W / 2;
    oy = hy - H * 3 / 100;
    R = H * 20 / 100;
    for (int i = 0; i <= 1024; i++) {                                    /* Bhaskara's sine */
        int64_t a = (int64_t)(i & 511) * 180, p = a * (92160 - a);
        int v = (int)(4 * p * 16384 / (40500LL * 512 * 512 - p));
        sintab[i] = (i & 512) ? -v : v;
    }
    ext[0] = 65536;
    for (int k = 1; k <= 1024; k++) ext[k] = (uint32_t)(((uint64_t)ext[k - 1] * 64528 + 32768) >> 16);   /* e^(-1/64) */
    int sig4 = U(5) * 4 + 4;                                             /* a line's glow: sigma 5 px */
    for (int d = 0; d < 256; d++) {
        int q = d * d * 32 / (sig4 * sig4);                              /* d^2 / (2 sigma^2) in 1/64 */
        glow_lut[d] = (uint8_t)(expq(q) * 26 >> 16);
    }
    lw16 = U(11) * 16 / 10 + 8;                                          /* 1.1 px */
    if (lw16 > 63) lw16 = 63;
    for (int d = 0; d < 64; d++) core_lut[d] = (uint16_t)(d < lw16 ? (lw16 - d) * 256 / lw16 : 0);
    /* distance tables */
    int fx = ox > W - ox ? ox : W - ox, fy = oy > H - oy ? oy : H - oy;
    uint64_t m2 = (uint64_t)(fx + 2) * (uint64_t)(fx + 2) + (uint64_t)(fy + 2) * (uint64_t)(fy + 2);
    sh_o = shift_for(m2);
    uint64_t m2d = (uint64_t)(W + 2) * (uint64_t)(W + 2) + (uint64_t)(H + 2) * (uint64_t)(H + 2);
    sh_d = shift_for(m2d);
    dO = uv_alloc(65536 * 2); hlO = uv_alloc(65536); dD = uv_alloc(65536 * 2);
    vc = uv_alloc((size_t)W * 4); vr = uv_alloc((size_t)H * 4); colh = uv_alloc((size_t)W * 2); edgec = uv_alloc((size_t)W * 2);
    skyrow = uv_alloc((size_t)H * 4);
    stars = uv_alloc(sizeof *stars * NSTAR);
    spots = uv_alloc(sizeof *spots * (NSTAR + NGAL + 8));
    dust = uv_alloc(sizeof *dust * NGAL);
    puffs = uv_alloc(sizeof *puffs * NPUFF);
    LW = (W + 3) / 4 + 3; LH = (H + 3) / 4 + 3;
    neb = uv_alloc((size_t)LW * (size_t)LH * 3 * 2);
    cache = uv_alloc((size_t)W * (size_t)H * 4);                         /* without it every frame is drawn whole */
    if (!dO || !hlO || !dD || !vc || !vr || !colh || !edgec || !skyrow || !stars || !spots || !dust || !puffs || !neb) {
        uv_free_all();
        return -1;
    }
    int hr = H * 16 / 100;                                               /* the halo's fall-off, 0.16 of the height */
    for (int i = 0; i < 65536; i++) {
        uint64_t d2 = ((uint64_t)i << sh_o) + ((uint64_t)1 << sh_o >> 1);
        uint32_t d4 = uv_isqrt(d2 * 16);
        dO[i] = (uint16_t)(d4 > 65535 ? 65535 : d4);
        int over4 = (int)d4 - R * 4;
        hlO[i] = (uint8_t)(over4 <= 0 ? 140 : (expq(over4 * 16 / hr) * 140) >> 16);
        uint64_t e2 = ((uint64_t)i << sh_d) + ((uint64_t)1 << sh_d >> 1);
        uint32_t e4 = uv_isqrt(e2 * 16);
        dD[i] = (uint16_t)(e4 > 65535 ? 65535 : e4);
    }
    for (int x = 0; x < W; x++) {
        int64_t vx = (int64_t)(x - ox) * 65536 / (W * 3 / 4 > 0 ? W * 3 / 4 : 1);
        vc[x] = (int32_t)(vx * vx >> 16);
        int u = 256 - (int)((int64_t)(x > ox ? x - ox : ox - x) * 256 / (W * 3 / 4 > 0 ? W * 3 / 4 : 1));
        u = clampi(u, 0, 256);
        colh[x] = (uint16_t)(u * 3 / 4 + (int)uv_isqrt((uint64_t)u * 256) / 4);     /* ~ u^0.8 */
        int e = (int)((int64_t)(x > ox ? x - ox : ox - x) * 256 / (W * 55 / 100 > 0 ? W * 55 / 100 : 1));
        e = clampi(e, 0, 256);
        edgec[x] = (uint16_t)(256 - 141 * e * e / 65536);
    }
    for (int y = 0; y < H; y++) {
        int64_t vy = (int64_t)(y - H / 2) * 65536 / (H * 9 / 10);
        vr[y] = (int32_t)(vy * vy >> 16);
    }
    /* the stars: chosen by where they end (spread over the screen), then sent back along their line of sight */
    rs = 0x2545F491u;
    int keep = 0;
    int64_t vt = (int64_t)V0 * 65536 * TAU / 1000;
    dtot = vt;
    for (int i = 0; i < NSTAR; i++) {
        struct uv_star *s = &stars[i];
        int x = rndn(W), y = rndn(H);
        s->fx = x - ox; s->fy = y - oy;
        s->zf = zn + rndn(zr);
        s->bw = (uint8_t)(110 + rndn(146));
        s->sz = (uint8_t)(rndn(10) < 7 ? 0 : rndn(3) ? 1 : 2);
        s->ph = (uint16_t)rnd();
        s->keep = 0;
        s->bf = 0;
        if (keep < NKEEP && y < hy * 7 / 10 && rndn(100) < 30) {         /* the desktop's sky: about 40 soft stars */
            s->keep = 1;
            keep++;
            s->bf = (uint8_t)((90 + rndn(140)) * (hy - y) / hy);
            s->sz = (uint8_t)rndn(3);
        }
    }
    /* the galaxy: two arms of dust and a heart; and soft puffs of nebula along the same arms */
    for (int i = 0; i < NGAL; i++) {
        struct uv_dust *d = &dust[i];
        int u = rndn(1024);
        int r = (u * (int)uv_isqrt((uint64_t)u * 1024)) >> 10;            /* u^1.5: more of it near the heart */
        int disk = rndn(100) < 22;
        int arm = i & 1;
        int spread = (disk ? 32768 : 2600 + 6000 * (1024 - r) / 1024);
        int jit = (int)(rnd() % (uint32_t)(spread * 2 + 1)) - spread;
        d->r = (int16_t)(r + rndn(40) - 20 < 6 ? 6 : r + rndn(40) - 20);
        d->th0 = (uint16_t)(arm * 32768 + r * 150 + jit);                /* the arm winds 2.3 turns */
        d->rs = (int16_t)(r + 280 + rndn(700));
        d->sth = (uint16_t)(rnd());
        d->w = (uint16_t)(5400 * 256 / (r + 200));                        /* inner parts turn faster */
        d->b = (uint8_t)(70 + rndn(150));
        d->sz = (uint8_t)(rndn(8) ? 0 : 1);
        d->ci = (uint8_t)(r < 180 ? 0 : i % 5 == 2 ? 3 : r < 620 ? 1 : 2);   /* every fifth of the arms the third tone */
    }
    for (int i = 0; i < NPUFF; i++) {
        struct uv_dust *d = &puffs[i];
        int u = 40 + rndn(984);
        int r = (u + (int)uv_isqrt((uint64_t)u * 1024)) / 2;
        int arm = i & 1;
        int jit = (int)(rnd() % 6001) - 3000;
        d->r = (int16_t)r;
        d->th0 = (uint16_t)(arm * 32768 + r * 150 + jit);
        d->rs = (int16_t)(r + 200 + rndn(500));
        d->sth = (uint16_t)rnd();
        d->w = (uint16_t)(5400 * 256 / (r + 200));
        d->b = (uint8_t)(7 + rndn(13));
        d->sz = (uint8_t)(10 + rndn(18) + (1024 - r) / 90);              /* radius, quarter pixels at 1080 lines */
        int ci = rndn(3) ? 1 : 2;
        d->ci = (uint8_t)(i % 4 == 1 ? 3 : ci);
    }
    pal_start = pal_universal;
    P = pal_start;
    setup_done = 1;
    return 0;
}

/* ------------------------------------------------------------------ prepare: one frame's numbers */
static uint32_t pal_col(int ci)
{
    return ci == 0 ? P.neb3 : ci == 1 ? P.neb1 : ci == 2 ? P.neb2 : P.neb4;
}

static void nb_splat(int cx4, int cy4, int r4, uint32_t col, int b)    /* a soft puff into the quarter-size nebula; cx4, cy4 in 1/16 quarter px */
{
    if (r4 < 1 || b <= 0) return;
    int x0 = (cx4 >> 4) - r4, x1 = (cx4 >> 4) + r4 + 1, y0 = (cy4 >> 4) - r4, y1 = (cy4 >> 4) + r4 + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LW) x1 = LW;
    if (y1 > LH) y1 = LH;
    if (x0 >= x1 || y0 >= y1) return;
    if (x0 < nb_x0) nb_x0 = x0;
    if (x1 > nb_x1) nb_x1 = x1;
    if (y0 < nb_y0) nb_y0 = y0;
    if (y1 > nb_y1) nb_y1 = y1;
    int rr = r4 * 16 * r4 * 16, cr = (int)(col >> 16 & 255) * b, cg = (int)(col >> 8 & 255) * b, cb = (int)(col & 255) * b;
    int64_t inv = ((int64_t)256 << 24) / rr;
    for (int y = y0; y < y1; y++) {
        int dy = y * 16 + 8 - cy4;
        uint16_t *row = neb + ((size_t)y * (size_t)LW + (size_t)x0) * 3;
        for (int x = x0; x < x1; x++, row += 3) {
            int dx = x * 16 + 8 - cx4, d2 = dx * dx + dy * dy;
            if (d2 >= rr) continue;
            int u = 256 - (int)((int64_t)d2 * inv >> 24);
            int k = u * u >> 8;                                              /* (1 - d^2/r^2)^2 */
            int v;
            v = row[0] + (cr * k >> 8); row[0] = (uint16_t)(v > 60000 ? 60000 : v);       /* 8.8 */
            v = row[1] + (cg * k >> 8); row[1] = (uint16_t)(v > 60000 ? 60000 : v);
            v = row[2] + (cb * k >> 8); row[2] = (uint16_t)(v > 60000 ? 60000 : v);
        }
    }
}

static void project(int r, uint32_t th, int gr, int *x16, int *y16)  /* r 0..1024 of gr px; th 1/65536 turn */
{
    int64_t X = (int64_t)r * fcos(th) / 16384 * gr / 64;               /* 1/16 px */
    int64_t Y = (int64_t)r * fsin(th) / 16384 * gr / 64 * 34 / 100;   /* seen from the side */
    /* the disk leans 10 degrees */
    int c = fcos(63716), s = fsin(63716);
    *x16 = F.cx16 + (int)((X * c - Y * s) / 16384);
    *y16 = F.cy16 + (int)((X * s + Y * c) / 16384);
}

/* a drop onto the sea: it falls for 340 ms, then two rings run out on the water and fade.  xf: across, 1/1000 of
 * the width; u: from the horizon (0) to the screen's bottom (1000) */
static void sea_drop(int t, int t0, int xf, int u)
{
    if (t < t0 - 340 || t >= t0 + 1900 || F.yh >= H - 4) return;
    int K = H * 42 / 100;
    int xi = W * xf / 1000, yi = F.yh + (H - F.yh) * u / 1000, dep = yi - F.yh;
    if (t < t0) {
        if (ndrops >= NDROP) return;
        int s = ph(t, t0 - 340, t0), hf = U(420) * (300 + u) / 1000;
        struct uv_drop *d = &drops[ndrops++];
        d->x16 = xi * 16;
        d->y16 = (yi - hf + (int)((int64_t)hf * s / 1024 * s / 1024)) * 16;
        d->r16 = (U(3) * 16 + U(6) * 16 * u / 1000) + 16;
        d->b = ph(t, t0 - 340, t0 - 260) / 4;
        d->glow = 40;
        return;
    }
    int asp = dep * 256 / (K * 11 / 10);
    asp = clampi(asp, 18, 150);
    for (int k = 0; k < 2 && nrings < NRING; k++) {
        int sr = ph(t, t0 + k * 230, t0 + k * 230 + 1500);
        if (t < t0 + k * 230 || sr >= 1024) continue;
        struct uv_ring *g = &rings[nrings++];
        g->cx16 = xi * 16; g->cy16 = yi * 16;
        g->r4 = (U(6) + (int)((int64_t)U(250) * ease_out(sr) / 1024 * (250 + u) / 1000)) * 4;
        g->w4 = U(2) * 4 + 2 + g->r4 / 60;
        int f = 1024 - sr;
        g->b = (int)((int64_t)f * f / 1024 * (105 - k * 40) / 1024 * (450 + u) / 1000) * ph(t, t0 + k * 230, t0 + k * 230 + 50) / 1024;
        g->asp = asp;
        g->ci = mixc(P.glow, P.line, 110); g->co = mixc(P.glow, P.neb2, 80);
        g->floor = 1;
    }
    if (t < t0 + 160 && nspots < NSTAR + NGAL + 4) {                     /* the splash */
        struct uv_spot *q = &spots[nspots++];
        q->low = 1;
        q->x0 = q->x1 = xi * 16; q->y0 = q->y1 = yi * 16 - 16;
        q->line = 0; q->sz = 2; q->b = 220 * (160 - (t - t0)) / 160; q->col = P.line;
    }
}

/* ------------------------------------------------------------------ the shutdown: the story backwards (uv_sd_prepare)
 * The owner: "also animate the shutdown as well".  The desktop's horizon sinks into the sea (drops fall into it, it
 * sways again), the sun opens into a galaxy, the galaxy winds inward while the stars stream back into a single point
 * of light; the point falls as a drop into dark water, its ripples run out and fade: dark.  Story time is 0..S_STORY
 * whatever the shutdown takes (power.ko scales it to the shutdown sound); after S_STORY the dark water waits. */
#define S_SINK   850            /* the horizon sinks, the sun becomes a galaxy (the boot's 3750 -> 2500) */
#define S_WIND   1500           /* the galaxy winds in, the stars stream back into the point (2500 -> 950) */
#define S_FALL   350            /* then the point falls into the water ... */
#define S_STORY  2400           /* ... and its ripples fade */
static int rev_s;               /* this frame's story time */
static void uv_prepare(const struct intro_frame *fr);

/* the end: the point of light falls from the middle into dark water lower down, ripples run out and fade */
static void rev_light(int *sb, int *srh)
{
    int u = F.rev_u, ys = H * 70 / 100, y0 = H / 2;
    F.surf_y = ys;
    F.sx16 = ox * 16;
    if (u < S_FALL) {
        int fs = ph(u, 0, S_FALL);
        int y = y0 + (int)((int64_t)(ys - y0) * fs / 1024 * fs / 1024);                         /* gravity */
        F.sy16 = y * 16;
        *sb = 300 + (1324 * (1024 - ph(u, 0, 140)) >> 10);                 /* the fold's glare settles into the point */
        *srh = U(15) + U(30) * (1024 - ph(u, 0, 160)) / 1024;
        F.surf_b = 10 + fs * fs / 1024 * fs / 1024 * 62 / 1024;
        F.core = 0;
        struct uv_drop *d = &drops[ndrops++];
        d->x16 = F.sx16; d->y16 = F.sy16; d->r16 = U(6) * 16 + 24;
        d->b = ph(u, 30, 150) / 4; d->glow = 150;
        return;
    }
    int v = u - S_FALL;
    F.sy16 = ys * 16;
    F.core = v < 160;
    *sb = (int)((int64_t)520 * (1024 - ph(v, 0, 520)) / 1024);
    *srh = U(16) + U(12) * ph(v, 0, 300) / 1024;
    F.surf_b = 12 + 60 * (1024 - ph(v, 0, 900)) / 1024;
    for (int i = 0; i < 3 && nrings < NRING; i++) {
        int rv = v - i * 90;
        if (rv < 0) continue;
        int b = (150 - i * 40) * ph(rv, 0, 60) / 1024 * (1024 - ph(rv, 0, 900)) / 1024;
        if (b <= 0) continue;
        struct uv_ring *g = &rings[nrings++];
        g->cx16 = ox * 16; g->cy16 = ys * 16;
        g->r4 = (U(16) + (int)((int64_t)rv * U(210) / 1000)) * 4;
        g->w4 = U(2) * 4 + 2 + g->r4 / 70;
        g->b = b; g->asp = 66;
        g->ci = mixc(P.neb1, P.neb3, 128); g->co = mixc(P.neb2, 0xFFFFFF, 96);
        g->floor = 0;
    }
}

/* ... and the falling light's reflection in it */
static void rev_reflect(void)
{
    int u = F.rev_u, ys = H * 70 / 100, y = F.sy16 >> 4;
    if (u >= S_FALL + 40 || nspots >= NSTAR + NGAL) return;
    int fs = ph(u, 0, S_FALL), ry = ys + (ys - y) * 85 / 100;
    struct uv_spot *q = &spots[nspots];
    q->low = 0;
    q->x0 = ox * 16; q->y0 = ry * 16; q->x1 = q->x0; q->y1 = (ry + U(10)) * 16;
    q->line = 1; q->b = (60 + fs * 120 / 1024) * ph(u, 30, 200) / 1024;
    q->col = mixc(P.neb3, P.neb1, 128); q->sz = 2;
    if (ry < H + U(40) && q->b > 2) nspots++;
}

/* the core's caption ("DeviOS Build 293     F8: Recovery"): the title says the build bigger, so only what follows a
 * wide gap (the hint) is drawn; the column it starts at, cap_w when there is none */
static int caption_hint(const uint32_t *cap, int w, int h)
{
    if (!cap || w <= 0 || h <= 0) return w;
    int first = -1, run = 0, best = 0, best_end = w;
    for (int x = 0; x < w; x++) {
        int ink = 0;
        for (int y = 0; y < h && !ink; y++) ink = (int)(cap[(size_t)y * (size_t)w + (size_t)x] >> 16 & 255) > 24;
        if (!ink) { run++; continue; }
        if (first >= 0 && run > best) { best = run; best_end = x; }
        if (first < 0) first = x;
        run = 0;
    }
    return best > h ? best_end : w;
}

/* the words' places for this frame (F.t*) */
static int U16(int px10) { return (int)((int64_t)px10 * H * 16 / 10800); }     /* tenths of a px at 1080 lines -> 1/16 px */
static void words_frame(int t, int bar)
{
    int g = wB_gen;
    if (g != wB_seen) { wB_seen = g; wB_t0 = t; }                       /* the build is known from this frame */
    F.ta = 0;
    if (!REV && !(bar && t >= 2000)) return;
    if (!wA.d && words_make(&wA, "DeviOS", U16(760), U16(36), U16(95), 9)) return;   /* made early, shown from T_TITLE0 */
    F.ta = REV ? 256 : smooth(ph(t, T_TITLE0, T_TITLE1)) / 4;
    int bk = wB_seen && wB.d ? (REV ? 1024 : smooth(ph(t, wB_t0, wB_t0 + 600))) : 0;
    int rise = REV ? 0 : (int)((int64_t)U(18) * (1024 - ease_out(ph(t, T_TITLE0, T_TITLE1))) / 1024);
    int yb = U(330) + rise, gap = U(26);
    int xa1 = (W - wA.adv) / 2, xa2 = wB.d ? (W - (wA.adv + gap + wB.adv)) / 2 : xa1;
    int xa = xa1 + (int)((int64_t)(xa2 - xa1) * bk / 1024);
    F.tA_x = xa - wA.ox; F.tA_y = yb - U16(760) / 16 - wA.oy;
    F.tB_x = xa + wA.adv + gap - wB.ox; F.tB_y = yb - U16(360) / 16 - wB.oy;
    F.tB_a = F.ta * bk / 1024;
    F.tC_x = (W - wC.adv) / 2 - wC.ox; F.tC_y = yb + U(66) - U16(300) / 16 - wC.oy;
}

/* rooted(): the build as people see it ("* Build 293.1", '*' the middle dot), joined to the title; CPU 0, once */
__attribute__((unused)) static void uv_build_words(const char *text)
{
    if (!setup_done || wB_gen || !text || !*text) return;
    if (words_make(&wB, text, U16(360), U16(21), U16(60), 8)) return;
    __asm__ volatile ("" ::: "memory");
    wB_gen = wB_gen + 1;
}

/* the shutdown's frames: its line, and the story at s ms (0..S_STORY, then the dark water waits) */
__attribute__((unused)) static int uv_sd_begin(int reboot)
{
    if (!setup_done) return -1;
    if (!wC.d) words_make(&wC, reboot ? "Restarting..." : "Shutting down...", U16(300), U16(17), U16(50), 8);
    return 0;
}

__attribute__((unused)) static void uv_sd_prepare(int s)
{
    int t;
    if (s < 0) s = 0;
    rev_s = s;
    if (s < S_SINK) t = T_REST - (int)((int64_t)s * (T_REST - T_GALF) / S_SINK);
    else if (s < S_WIND) t = T_GALF - (int)((int64_t)(s - S_SINK) * (T_GALF - T_BURST) / (S_WIND - S_SINK));
    else t = 700;                                                       /* before the boot's drop landed: nothing of it */
    F.rev_end = s >= S_WIND;
    F.rev_u = s - S_WIND;
    struct intro_frame fr = { t, 0, 0, 0, 0, 0, 0 };
    REV = 1;
    uv_prepare(&fr);
    REV = 0;
}

static void uv_prepare(const struct intro_frame *fr)
{
    if (!setup_done) return;
    int t = fr->t;
    F.t = t;
    F.still = fr->still;
    F.rev = REV;
    if (!REV) F.rev_end = 0;
    /* the colours: teal, then the next screen's look as soon as it is known */
    int g = pal_gen;
    if (g != pal_seen) { pal_seen = g; pal_t0 = t; }
    int pk = pal_seen ? (F.still || REV ? 256 : ph(t, pal_t0, pal_t0 + 900) / 4) : 0;
    {
        const uint32_t *a = &pal_start.top, *b = &pal_want.top;
        uint32_t *o = &P.top;
        for (int i = 0; i < NPAL; i++) o[i] = pk ? mixc(a[i], b[i], smooth(pk * 4) / 4) : a[i];
    }
    /* before the galaxy the light has hardly any colour (the look may not be known yet): it blooms with the galaxy */
    int nz = F.still || REV ? 0 : (1024 - ph(t, T_GAL0 - 100, T_GAL0 + 800)) * 170 / 1024;
    if (nz > 0) {
        uint32_t *c = &P.neb1;
        for (int i = 0; i < 3; i++) {
            int g = ((int)(c[i] >> 16 & 255) + (int)(c[i] >> 8 & 255) + (int)(c[i] & 255)) / 3 + 40;
            if (g > 255) g = 255;
            c[i] = mixc(c[i], (uint32_t)(g * 94 / 100) << 16 | (uint32_t)g << 8 | (uint32_t)g, nz);
        }
    }
    /* the centre glides from the middle of the screen down to the sun's place */
    int cg = smooth(ph(t, 1300, 2900));
    F.cx16 = ox * 16;
    F.cy16 = (H * 8) + (int)((int64_t)(oy * 16 - H * 8) * cg / 1024);
    /* the horizon */
    int rk = ease_out(ph(t, T_RISE0, T_RISE1));
    F.yh = H + U(60) - (int)((int64_t)(H + U(60) - hy) * rk / 1024);
    F.zs = (int)((int64_t)(1024 - rk) * 7 * 65536 / 1024);                /* the grid comes towards us and stops */
    F.dawn = smooth(ph(t, T_DAWN0, T_DAWN1)) / 4;
    F.orbA = smooth(ph(t, 2850, T_COL1 + 100)) / 4;
    F.haloG = F.orbA;
    F.lineG = 256 + (int)((int64_t)(1024 - rk) * 380 / 1024) * (t > T_RISE0 - 200 ? 1 : 0);
    /* the start: a drop of light falls into dark water, meets its reflection, and its ripples stand up into the
     * ring that opens the universe */
    int fb = t - T_BURST;
    nrings = 0;
    ndrops = 0;
    F.flash = fb >= 0 && fb < 420 ? (int)((int64_t)(420 - fb) * (420 - fb) * 34 / (420 * 420)) : 0;
    if (fb >= -50 && fb < 0) F.flash = (50 + fb) * 20 / 50;
    if (REV) F.flash = F.flash * 2 / 3;                                 /* the shutdown: the universe folds into its point */
    F.surf_y = H / 2;
    F.surf_b = 0;
    F.core = t >= T_IMPACT;
    int sb = 0, srh = U(24);
    F.sx16 = ox * 16;
    F.sy16 = H * 8;
    if (F.rev_end) rev_light(&sb, &srh);                                /* the shutdown's end: the point falls into the water */
    else if (t >= T_DROP0 && t < T_IMPACT) {
        int fs = ph(t, T_DROP0, T_IMPACT);
        int yt = -U(40), y = yt + (int)((int64_t)(H / 2 - yt) * fs / 1024 * fs / 1024);   /* gravity */
        F.sy16 = y * 16;
        sb = 260 + fs * 200 / 1024;
        srh = U(15);
        F.surf_b = fs * fs / 1024 * fs / 1024 * 70 / 1024 + ph(t, T_DROP0, T_DROP0 + 300) * 8 / 1024;
        struct uv_drop *d = &drops[ndrops++];
        d->x16 = F.sx16; d->y16 = F.sy16; d->r16 = U(6) * 16 + 24;
        d->b = ph(t, T_DROP0, T_DROP0 + 120) / 4; d->glow = 150;
    } else if (t >= T_IMPACT && t < T_BURST) {
        int k = ph(t, T_IMPACT, T_BURST);
        sb = 460 + (int)((int64_t)ease_in(k) * 560 / 1024);           /* the light gathers */
        srh = U(16) + U(10) * k / 1024;
        F.surf_b = 70 - k * 30 / 1024;
    } else if (t >= T_BURST) {
        int k = ph(t, T_BURST, T_BURST + 900);
        sb = 1024 + 600 - (int)((int64_t)1600 * ease_out(k) / 1024);
        if (sb < 0) sb = 0;
        srh = U(26) + (int)((int64_t)U(230) * ease_out(k) / 1024);
        int heart = ph(t, T_GAL0, T_GALF) * (1024 - ph(t, T_COL0, T_COL1)) / 1024;
        if (sb < heart * 45 / 100) { sb = heart * 45 / 100; srh = U(40); }
        if (fb < 300) F.surf_b = 40 - fb * 40 / 300;
    }
    /* the ripples: flat rings on the water at first; at the birth the first one rises and grows round */
    if (t >= T_IMPACT && fb < 1100) {
        int half = (int)uv_isqrt((uint64_t)W * W + (uint64_t)H * H) / 2;
        for (int i = 0; i < 3; i++) {
            int st = T_IMPACT + i * 70;
            if (t < st) continue;
            struct uv_ring *g = &rings[nrings];
            int r0 = U(16) + (int)((int64_t)(t - st) * U(170) / 1000);  /* the ripple's own pace */
            int r_b = U(16) + (int)((int64_t)(T_BURST - st) * U(170) / 1000);
            int asp = 66, b = (150 - i * 40) * ph(t, st, st + 60) / 1024;
            if (fb >= 0) {
                int kk = ease_out(fb * 1024 / 1100);
                int main4 = (int)((int64_t)kk * half * 4 * 11 / 10 / 1024);
                r0 = r_b + main4 / 4 * (100 - i * 18) / 100;
                asp = 66 + (int)((int64_t)(256 - 66) * smooth(ph(fb, 0, 380)) / 1024);
                int u = 1024 - fb * 1024 / 1100;
                b = (int)((int64_t)u * u / 1024 * u / 1024 * (150 - i * 55) / 1024);
                if (REV) b = b * ph(fb, 0, 220) / 1024;                 /* backwards they close in and fade */
            }
            if (b <= 0) continue;
            g->cx16 = ox * 16; g->cy16 = H * 8;
            g->r4 = r0 * 4;
            g->w4 = U(2) * 4 + 2 + g->r4 / 70;
            g->b = b; g->asp = asp;
            g->ci = mixc(P.neb1, P.neb3, 128); g->co = mixc(P.neb2, 0xFFFFFF, 96);
            g->floor = 0;
            nrings++;
        }
    }
    if (t >= T_IMPACT) { F.sx16 = F.cx16; F.sy16 = F.cy16; }
    F.spark_b = sb;
    F.spark_rh4 = srh * 4;
    spark_box = 0;
    if (sb > 0) {
        int64_t inv = ((int64_t)64 << 16) / (srh * 2 > 0 ? srh * 2 : 1);  /* e^(-d/rh), d in 1/2 px */
        for (int i = 0; i < SPARK_TAB; i++) {
            int k = (int)(expq((int)((int64_t)i * inv >> 16)) * 160 >> 16) * sb >> 10;
            spark_tab[i] = (uint16_t)k;
            if (k > 0) spark_box = i / 2 + 2;
        }
    }
    /* the sky's rows */
    for (int y = 0; y < H; y++) {
        uint32_t c = 0;
        if (F.dawn) {
            int s = y * 1024 / (hy ? hy : 1);
            if (s > 1024) s = 1024;
            int a = clampi(s * 1024 / 635, 0, 1024), b = clampi((s - 635) * 1024 / 389, 0, 1024);
            b = (int)((int64_t)b * b / 1024 * (870 + 154 * b / 1024) / 1024);       /* ~ b^2.2 */
            uint32_t sk = mixc(P.top, P.mid, a / 4);
            sk = mixc(sk, P.hor, b / 4);
            c = scalec(sk, F.dawn);
        }
        skyrow[y] = c;
    }
    /* the disc's colour: brighter at its top */
    F.disc_col[0] = P.orb;
    /* the stars */
    nspots = 0;
    int64_t dnow = 0, v16 = 0;
    if (t > T_BURST) {
        int e = (t - T_BURST) * 64 / TAU;
        dnow = dtot - (int64_t)dtot * (int64_t)expq(e) / 65536;
        v16 = (int64_t)V0 * 65536 * (int64_t)expq(e) / 65536;            /* depth units a second, 16.16 */
    }
    int starsA = ph(t, T_BURST, T_BURST + 160);
    int fade_faint = ph(t, T_DAWN0, T_DAWN1);
    for (int i = 0; i < NSTAR && starsA; i++) {
        const struct uv_star *s = &stars[i];
        int b;
        if (s->keep) b = (int)s->bw + (((int)s->bf - (int)s->bw) * fade_faint >> 10);
        else b = (int)s->bw * (1024 - fade_faint) >> 10;
        b = b * starsA >> 10;
        if (b <= 2) continue;
        int64_t z = (int64_t)s->zf + (dtot - dnow) - zn;
        z = zn + z % zr;
        int64_t zt = REV ? z - v16 * 50 / 1000 : z + v16 * 50 / 1000;     /* 50 ms of travel: the streak (backwards: behind) */
        int zfar = zn + zr;
        if (zt > zfar) zt = zfar;
        if (zt < zn) zt = zn;
        /* far ones are faint: they fade in when they come round again */
        int fin = (int)((zfar - z) * 1024 / 9000);
        if (fin < 1024) b = b * (fin < 0 ? 0 : fin) >> 10;
        if (t > T_REST && !F.still) {
            int tw = fsin((uint32_t)(s->ph + (uint32_t)((int64_t)t * (40 + (s->ph & 63)) / 2)));
            b = b * (216 + tw * 40 / 16384) >> 8;
        }
        if (b <= 2) continue;
        struct uv_spot *p = &spots[nspots];
        p->low = 0;
        p->x0 = F.cx16 + (int)((int64_t)s->fx * 16 * s->zf / z);
        p->y0 = F.cy16 + (int)((int64_t)s->fy * 16 * s->zf / z);
        p->x1 = F.cx16 + (int)((int64_t)s->fx * 16 * s->zf / zt);
        p->y1 = F.cy16 + (int)((int64_t)s->fy * 16 * s->zf / zt);
        int ddx = p->x0 - p->x1, ddy = p->y0 - p->y1;
        p->line = (ddx > 24 || ddx < -24 || ddy > 24 || ddy < -24);
        if (p->x0 < -U(80) * 16 || p->x0 > (W + U(80)) * 16 || p->y0 < -U(80) * 16 || p->y0 > (H + U(80)) * 16) {
            if (!p->line) continue;
        }
        if (F.orbA) {                                                   /* none in front of the sun */
            int64_t ex = (p->x0 >> 4) - ox, ey = (p->y0 >> 4) - oy;
            if (ex * ex + ey * ey < (int64_t)(R + 3) * (R + 3)) b = b * (256 - F.orbA) >> 8;
            if (b <= 2) continue;
        }
        p->b = b;
        p->col = P.star;
        p->sz = s->sz;
        nspots++;
    }
    /* the galaxy */
    F.neb_on = 0;
    int ga = ph(t, T_GAL0, T_GAL0 + 700);
    int col = ease_in(ph(t, T_COL0, T_COL1));
    int gone = ph(t, T_COL1 - 150, T_COL1 + 150);
    nb_x0 = LW; nb_x1 = 0; nb_y0 = LH; nb_y1 = 0;
    int galaxy = ga > 0 && gone < 1024;
    if (galaxy || spark_box > 0) {
        memset(neb, 0, (size_t)LW * (size_t)LH * 3 * 2);
        F.neb_on = 1;
    }
    if (galaxy) {
        int gr = W * 40 / 100 < H * 75 / 100 ? W * 40 / 100 : H * 75 / 100;
        int form = ease_out(ph(t, T_GAL0, T_GALF));
        int run = t - T_GAL0;
        uint32_t spin = (uint32_t)(col * 26 / 1024 * 1024);                /* it spins up as it falls in */
        for (int i = 0; i < NGAL; i++) {
            const struct uv_dust *d = &dust[i];
            int r = REV ? (int)d->r * form >> 10 : d->rs + (((int)d->r - d->rs) * form >> 10);
            r = r * (1024 - col * 97 / 100) >> 10;
            uint32_t th = (uint32_t)d->th0 + (uint32_t)((int64_t)d->w * run / 256) + spin * (uint32_t)(1100 - r) / 1100 * 16
                          + (REV ? (uint32_t)(1024 - form) * 44 * (uint32_t)(1100 - r) / 1100        /* backwards: winds into the point */
                                 : (uint32_t)((int64_t)(int16_t)(d->sth - d->th0) * (1024 - form) / 1024));
            int b = d->b * ga >> 10;
            b = b * (1024 - gone) >> 10;
            if (col > 0) b = b * (1024 - col * col / 1024 * 6 / 10) >> 10;
            if (b <= 2) continue;
            struct uv_spot *p = &spots[nspots];
        p->low = 0;
            project(r, th, gr, &p->x0, &p->y0);
            p->x1 = p->x0; p->y1 = p->y0;
            p->line = 0;
            p->b = b;
            p->col = pal_col(d->ci);
            p->sz = d->sz;
            nspots++;
        }
        /* the nebula: the puffs and the heart */
        int sc = H * 1024 / 1080;
        for (int i = 0; i < NPUFF; i++) {
            const struct uv_dust *d = &puffs[i];
            int r = REV ? (int)d->r * form >> 10 : d->rs + (((int)d->r - d->rs) * form >> 10);
            r = r * (1024 - col * 97 / 100) >> 10;
            uint32_t th = (uint32_t)d->th0 + (uint32_t)((int64_t)d->w * run / 256) + spin * (uint32_t)(1100 - r) / 1100 * 16
                          + (REV ? (uint32_t)(1024 - form) * 44 * (uint32_t)(1100 - r) / 1100
                                 : (uint32_t)((int64_t)(int16_t)(d->sth - d->th0) * (1024 - form) / 1024));
            int x16, y16;
            project(r, th, gr, &x16, &y16);
            int b = d->b * ga >> 10;
            b = b * (1024 - gone) >> 10;
            b = b * (1024 - col * 7 / 10) >> 10;
            int rad = ((int)d->sz * sc >> 10) * (1024 - col / 2) >> 10;
            nb_splat(x16 / 4, y16 / 4, rad < 2 ? 2 : rad, pal_col(d->ci), b);
        }
        int hb = (130 + col * 30 / 1024) * ga >> 10;
        hb = hb * (1024 - gone) >> 10;
        int hr = (U(70) / 4) * (1024 - col * 6 / 10) >> 10;
        nb_splat(F.cx16 / 4, F.cy16 / 4, hr < 3 ? 3 : hr, P.neb3, hb);
        nb_splat(F.cx16 / 4, F.cy16 / 4, (hr < 3 ? 3 : hr) * 3, P.neb1, hb / 4);
        nb_splat(F.cx16 / 4, F.cy16 / 4, (hr < 3 ? 3 : hr) * 5, P.neb4, hb / 7);         /* machine-color: a halo of the third tone */
    }
    if (spark_box > 0) {                                                /* the point of light's halo is soft: a quarter of the size will do */
        uint32_t hc = mixc(P.neb3, P.neb1, 90);
        int hr_ = (int)(hc >> 16 & 255), hg_ = (int)(hc >> 8 & 255), hb_ = (int)(hc & 255);
        int cx = F.sx16 >> 4, cy = F.sy16 >> 4;
        int lx0 = (cx - spark_box) / 4 - 1, lx1 = (cx + spark_box) / 4 + 2, ly0 = (cy - spark_box) / 4 - 1, ly1 = (cy + spark_box) / 4 + 2;
        if (lx0 < 0) lx0 = 0;
        if (ly0 < 0) ly0 = 0;
        if (lx1 > LW) lx1 = LW;
        if (ly1 > LH) ly1 = LH;
        if (lx0 < nb_x0) nb_x0 = lx0;
        if (lx1 > nb_x1) nb_x1 = lx1;
        if (ly0 < nb_y0) nb_y0 = ly0;
        if (ly1 > nb_y1) nb_y1 = ly1;
        for (int ly = ly0; ly < ly1; ly++) {
            int64_t dy16 = (int64_t)ly * 64 + 24 - F.sy16;              /* the quarter pixel's centre is at 4j + 1.5 */
            uint16_t *row = neb + ((size_t)ly * (size_t)LW + (size_t)lx0) * 3;
            for (int lx = lx0; lx < lx1; lx++, row += 3) {
                int64_t dx16 = (int64_t)lx * 64 + 24 - F.sx16;
                int64_t d2 = (dx16 * dx16 + dy16 * dy16) >> 8;
                int idx = (int)(d2 >> sh_d);
                int ti = (idx < 65536 ? dD[idx] : 65535) >> 1;
                int k = ti < SPARK_TAB ? spark_tab[ti] : 0;
                if (!k) continue;
                int v;
                v = row[0] + hr_ * k; row[0] = (uint16_t)(v > 60000 ? 60000 : v);
                v = row[1] + hg_ * k; row[1] = (uint16_t)(v > 60000 ? 60000 : v);
                v = row[2] + hb_ * k; row[2] = (uint16_t)(v > 60000 ? 60000 : v);
            }
        }
    }
    /* a shooting star now and then while we wait */
    if (t > T_REST + 1600 && !F.still) {
        int k = (t - T_REST - 1600) / 4300, u = (t - T_REST - 1600) % 4300;
        uint32_t hs = (uint32_t)k * 2654435761u;
        hs ^= hs >> 15;
        if (u < 700) {
            int sx = W * (15 + (int)(hs % 70)) / 100, sy = H * (5 + (int)(hs >> 8) % 20) / 100;
            int dir = (hs >> 16) & 1 ? 1 : -1;
            int len = U(300), fall = U(80);
            int k1 = u * 1024 / 700, k0 = k1 - 300 < 0 ? 0 : k1 - 300;
            struct uv_spot *p = &spots[nspots];
        p->low = 0;
            p->x0 = (sx + dir * len * k1 / 1024) * 16; p->y0 = (sy + fall * k1 / 1024) * 16;
            p->x1 = (sx + dir * len * k0 / 1024) * 16; p->y1 = (sy + fall * k0 / 1024) * 16;
            p->line = 1;
            p->b = (int)(fsin((uint32_t)(k1 * 32)) * 200 / 16384);
            p->col = P.line;
            p->sz = 0;
            if (p->b > 4) nspots++;
        }
    }
    /* water: the first drop's reflection; the sea the world rises from, its glitter, and drops on it */
    if (F.rev_end) rev_reflect();
    else if (t >= T_DROP0 && t < T_IMPACT + 40 && nspots < NSTAR + NGAL) {
        int fs = ph(t, T_DROP0, T_IMPACT);
        int yt = -U(40), y = yt + (int)((int64_t)(H / 2 - yt) * fs / 1024 * fs / 1024);
        int ry = H / 2 + (H / 2 - y) * 85 / 100;                        /* a little shorter: the water is not a mirror */
        struct uv_spot *q = &spots[nspots];
        q->low = 0;
        q->x0 = ox * 16; q->y0 = ry * 16; q->x1 = q->x0; q->y1 = (ry + U(10)) * 16;
        q->line = 1; q->b = (70 + fs * 110 / 1024) * ph(t, T_DROP0, T_DROP0 + 200) / 1024;
        q->col = mixc(P.neb3, P.neb1, 128); q->sz = 2;
        if (ry < H + U(40)) nspots++;
        if (nspots < NSTAR + NGAL) {                                    /* and its soft glow there */
            q = &spots[nspots];
            *q = spots[nspots - 1];
            q->line = 0; q->y0 = ry * 16; q->b = q->b * 2 / 3;
            if (ry < H + U(40)) nspots++;
        }
    }
    F.wave = t < T_RISE0 ? 1024 : (int)((int64_t)(1024 - ph(t, T_RISE0 + 300, T_REST)) * (1024 - ph(t, T_RISE0 + 300, T_REST)) / 1024);
    if (F.still) F.wave = 0;
    F.glit = F.wave * F.orbA >> 10;
    if (REV && !F.rev_end) {                                            /* the shutdown: drops fall into the sinking sea */
        static const short sink[4][3] = { { 340, 330, 520 }, { 520, 690, 380 }, { 700, 470, 700 }, { 860, 180, 450 } };
        for (int i = 0; i < 4; i++) sea_drop(rev_s, sink[i][0], sink[i][1], sink[i][2]);
    }
    if (!F.still && !REV) {
        static const short rise[3][3] = { { 3000, 300, 560 }, { 3260, 690, 380 }, { 3560, 450, 780 } };
        for (int i = 0; i < 3; i++) sea_drop(t, rise[i][0], rise[i][1], rise[i][2]);
        int base = T_REST + 900, per = 2700;
        if (t >= base) {
            int k = (t - base) / per;
            for (int j = k - 1; j <= k; j++) {
                if (j < 0) continue;
                uint32_t hs = (uint32_t)(j + 7) * 2246822519u;
                hs ^= hs >> 13; hs *= 3266489917u; hs ^= hs >> 16;
                sea_drop(t, base + j * per + 340, 150 + (int)(hs % 700), 200 + (int)((hs >> 10) % 650));
            }
        }
    }
    /* once it stands (and the look has arrived) the scene is kept and copied */
    int settled = !REV && t >= T_REST && !F.still && (!pal_seen || pk >= 256) && cache;
    if (!settled) F.cache = 0;
    else if (cache_key == pal_seen && cache_state) { cache_state = 2; F.cache = 2; }
    else { cache_state = 1; cache_key = pal_seen; F.cache = 1; }
    F.bar_a = fr->bar ? smooth(ph(t, T_REST, T_REST + 500)) / 4 : 0;
    F.prog = fr->prog;
    F.cap = fr->cap; F.cap_w = fr->cap_w; F.cap_h = fr->cap_h;
    words_frame(t, fr->bar);
    {
        static const uint32_t *cap_src;
        static int cap_cut;
        if (fr->cap != cap_src) { cap_src = fr->cap; cap_cut = caption_hint(fr->cap, fr->cap_w, fr->cap_h); }
        F.cap_x0 = wB_seen ? cap_cut : 0;
    }
}

/* ------------------------------------------------------------------ band: the rows */
/* one pixel of the sky: its row's colour, the sun's halo, the disc, the vignette */
struct sky_ctx { int br, bg, bb, hr, hg, hb, halo, disc, dka, vs, rv, R4, inv_aa; uint32_t dc; };
static inline uint32_t sky_px(const struct sky_ctx *c, int64_t d2, int vcx)
{
    int r = c->br, g = c->bg, b = c->bb;
    if (c->halo) {
        int idx = (int)(d2 >> sh_o);
        int h = hlO[idx];
        r += c->hr * h >> 8; g += c->hg * h >> 8; b += c->hb * h >> 8;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        if (c->disc) {
            int cov = (c->R4 - (int)dO[idx]) * c->inv_aa >> 8;
            if (cov > 0) {
                if (cov > 256) cov = 256;
                int k = cov * c->dka >> 8;
                r += (((int)(c->dc >> 16 & 255) - r) * k) >> 8;
                g += (((int)(c->dc >> 8 & 255) - g) * k) >> 8;
                b += (((int)(c->dc & 255) - b) * k) >> 8;
            }
        }
    }
    if (c->vs) {
        int v = vcx + c->rv;
        if (v > 65536) v = 65536;
        int f = 256 - (c->vs * v >> 16);
        r = r * f >> 8; g = g * f >> 8; b = b * f >> 8;
    }
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

static void sky_rows(uint32_t *buf, int y0, int y1)
{
    int ya = y0, yb = y1 < F.yh ? y1 : F.yh;
    struct sky_ctx c;
    c.hr = c.hg = c.hb = 0;
    if (F.haloG) {
        c.hr = (int)(P.orb >> 16 & 255) * 6 / 10 * F.haloG >> 8;
        c.hg = (int)(P.orb >> 8 & 255) * 6 / 10 * F.haloG >> 8;
        c.hb = (int)(P.orb & 255) * 6 / 10 * F.haloG >> 8;
    }
    c.halo = F.haloG != 0;
    c.vs = 90 * F.dawn >> 8;                                            /* the vignette: 0.35 at full dawn */
    c.R4 = R * 4;
    c.inv_aa = 65536 / (U(3) / 2 * 4 + 2);
    c.dka = F.orbA * 218 >> 8;                                          /* 0.85 */
    int near = R + U(30);                                               /* the halo bends at the disc's rim: drawn pixel by pixel there */
    for (int y = ya; y < yb; y++) {
        uint32_t *row = buf + (size_t)y * (size_t)W;
        uint32_t base = skyrow[y];
        /* the horizon's wide glow, above it too */
        int dh = F.yh - y;
        if (F.yh < H + U(40) && dh < U(200)) {
            int k = (int)(expq(dh * 64 / (H * 35 / 1000 + 1)) * 90 >> 16) * F.lineG >> 8;
            base = addk(base, P.glow, k);
        }
        if (!c.halo && !c.vs) {
            for (int x = 0; x < W; x++) row[x] = base;
            continue;
        }
        int dy = y - oy;
        int64_t dy2 = (int64_t)dy * dy;
        c.disc = dy > -R - 3 && dy < R + 3 && F.orbA;
        int sh2 = y < oy - R ? 0 : (int)((int64_t)(y - (oy - R)) * 256 / (2 * R));      /* the disc: brighter at the top */
        int shade = 256 - sh2;
        if (shade < 90) shade = 90;
        c.dc = mixc(scalec(P.orbhi, 77), P.orb, shade);
        c.rv = vr[y];
        c.br = (int)(base >> 16 & 255); c.bg = (int)(base >> 8 & 255); c.bb = (int)(base & 255);
        /* near the sun every pixel; elsewhere the sky is smooth: every 8th, and lines between them */
        int za = W, zb = W;
        if (c.halo && dy > -near && dy < near) {
            int hw = (int)uv_isqrt((uint64_t)((int64_t)near * near - dy2)) + 2;
            za = ox - hw; zb = ox + hw;
            if (za < 0) za = 0;
            if (zb > W) zb = W;
        }
        int w = W;
        const int32_t *vcx = vc;
        int x = 0;
        while (x < w) {
            if (x >= za && x < zb) {
                int64_t ddx = x - ox;
                for (; x < zb; x++, ddx++) row[x] = sky_px(&c, ddx * ddx + dy2, vcx[x]);
                continue;
            }
            int end = x < za ? za : w;
            int n = end - x > 8 ? 8 : end - x;
            int xe = x + n;
            int64_t ax = x - ox, bx = (xe < w ? xe : w - 1) - ox;
            uint32_t c0 = sky_px(&c, ax * ax + dy2, vcx[x]);
            uint32_t c1 = sky_px(&c, bx * bx + dy2, vcx[xe < w ? xe : w - 1]);
            int r = (int)(c0 >> 16 & 255) << 8, g = (int)(c0 >> 8 & 255) << 8, b = (int)(c0 & 255) << 8;
            int dr = (((int)(c1 >> 16 & 255) << 8) - r) / 8, dg = (((int)(c1 >> 8 & 255) << 8) - g) / 8, db = (((int)(c1 & 255) << 8) - b) / 8;
            for (; x < xe; x++, r += dr, g += dg, b += db) row[x] = (uint32_t)(r >> 8) << 16 | (uint32_t)(g >> 8) << 8 | (uint32_t)(b >> 8);
        }
    }
}

/* one pixel of the ground: its row's colour, the grid's lines and glow, the horizon line, the vignette */
struct floor_ctx { int br, bg, bb, ch, sh, bv, avgv, amp, line, vs, rv; int64_t inv;
                   int gr, gg, gb, lr, lg, lb, pr, pg, pb; };
static inline uint32_t floor_px(const struct floor_ctx *c, int x, int64_t wx)
{
    int64_t fu = wx & 0xFFFF, fv = fu < 0x8000 ? fu : 0x10000 - fu;
    int64_t p16 = fv * c->inv >> 16;
    int cv = p16 < 64 ? core_lut[p16] : 0;
    int sv = p16 < 1024 ? glow_lut[p16 >> 2] : 0;
    if (c->bv) { cv = (cv * (256 - c->bv) + c->avgv * c->bv) >> 8; sv = sv * (256 - c->bv) >> 8; }
    int cc = c->ch > cv ? c->ch : cv, ss = c->sh > sv ? c->sh : sv;
    int e = c->amp * edgec[x] >> 8;
    cc = cc * e >> 8;
    ss = ss * e >> 8;
    int r = c->br + ((c->gr * cc + c->lr * ss) >> 8), g = c->bg + ((c->gg * cc + c->lg * ss) >> 8), b = c->bb + ((c->gb * cc + c->lb * ss) >> 8);
    if (c->line) {
        int k = c->line * colh[x] >> 8;
        r += c->pr * k >> 8; g += c->pg * k >> 8; b += c->pb * k >> 8;
    }
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (c->vs) {
        int v = vc[x] + c->rv;
        if (v > 65536) v = 65536;
        int f = 256 - (c->vs * v >> 16);
        r = r * f >> 8; g = g * f >> 8; b = b * f >> 8;
    }
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

static void floor_rows(uint32_t *buf, int y0, int y1)
{
    int ya = y0 > F.yh ? y0 : F.yh;
    if (ya < 0) ya = 0;
    int K = H * 42 / 100;
    struct floor_ctx c;
    c.vs = 90 * F.dawn >> 8;
    c.gr = (int)(P.grid >> 16 & 255) * 230 >> 8; c.gg = (int)(P.grid >> 8 & 255) * 230 >> 8; c.gb = (int)(P.grid & 255) * 230 >> 8;
    c.lr = (int)(P.glow >> 16 & 255) * 282 >> 8; c.lg = (int)(P.glow >> 8 & 255) * 282 >> 8; c.lb = (int)(P.glow & 255) * 282 >> 8;
    c.pr = (int)(P.line >> 16 & 255); c.pg = (int)(P.line >> 8 & 255); c.pb = (int)(P.line & 255);
    for (int y = ya; y < y1; y++) {
        uint32_t *row = buf + (size_t)y * (size_t)W;
        int dep16 = (y - F.yh) * 16 + 8;
        int u = (int)((int64_t)(y - F.yh) * 256 / (H - F.yh > 1 ? H - F.yh : 1));
        if (u > 256) u = 256;
        int f7 = (u * 4 / 10) + ((int)uv_isqrt((uint64_t)u * 256) * 6 / 10);        /* ~ u^0.7 */
        uint32_t base = mixc(P.floor0, P.floor1, f7);
        int fogu = (int)((int64_t)(y - F.yh) * 256 / (H * 30 / 100));
        if (fogu > 256) fogu = 256;
        int fog = fogu * 6 / 10 + (int)uv_isqrt((uint64_t)fogu * 256) * 4 / 10;      /* ~ u^0.8 */
        /* the horizon line and its glow below */
        int dh = y - F.yh;
        c.line = dh < U(10) + 2 ? (int)(expq(dh * 64 * 10 / (U(12) + 1)) * 230 >> 16) * F.lineG >> 8 : 0;
        if (dh < U(200)) base = addk(base, P.glow, (int)(expq(dh * 64 / (H * 35 / 1000 + 1)) * 90 >> 16) * F.lineG >> 8);
        /* depth of this row and its horizontal line */
        int64_t z = ((int64_t)K << 20) / dep16;                         /* 16.16 */
        int64_t zz = z - F.zs, fr = zz & 0xFFFF, f = fr < 0x8000 ? fr : 0x10000 - fr;
        int64_t pix16 = f * dep16 / K * dep16 >> 20;                    /* 1/16 px */
        c.ch = (int)(pix16 < lw16 ? (lw16 - pix16) * 256 / lw16 : 0);
        c.sh = glow_lut[pix16 / 4 > 255 ? 255 : pix16 / 4];
        /* far away the lines are closer than a few pixels: their average, as the picture's (drawn larger and
         * made smaller) has, instead of a flicker of whole lines */
        int64_t sp16 = (int64_t)dep16 * dep16 / K / 16;                  /* the rows between two lines, 1/16 px */
        int avg = sp16 > 0 ? (int)((int64_t)lw16 * 256 / sp16) : 256;
        if (avg > 200) avg = 200;
        int bh = sp16 < 64 ? (int)((64 - sp16) * 256 / 48) : 0;
        if (bh > 256) bh = 256;
        if (bh > 0) { c.ch = (c.ch * (256 - bh) + avg * bh) >> 8; c.sh = c.sh * (256 - bh) >> 8; }
        int sv16 = dep16 * 10 / 24;                                     /* the pixels between two upright lines, 1/16 */
        c.avgv = sv16 > 0 ? lw16 * 256 / sv16 : 256;
        if (c.avgv > 200) c.avgv = 200;
        c.bv = sv16 < 64 ? (64 - sv16) * 256 / 48 : 0;
        if (c.bv > 256) c.bv = 256;
        c.amp = fog * 192 >> 8;                                         /* 0.75 */
        c.rv = vr[y];
        c.br = (int)(base >> 16 & 255); c.bg = (int)(base >> 8 & 255); c.bb = (int)(base & 255);
        /* the upright lines: world x = (x - ox) * z / K * 2.4 */
        int64_t dwx = z * 24 / 10 / K;                                  /* 16.16 per pixel */
        if (dwx < 1) dwx = 1;
        c.inv = ((int64_t)16 << 16) / dwx;                               /* 1/16 px per 1/65536 of a unit, 16.16 */
        int64_t wx0 = (int64_t)(0 - ox) * dwx;
        if (F.wave) {                                                   /* still water at rest; waves running towards us while it rises */
            int64_t off = (int64_t)F.wave * 7000 / 1024 * fsin((uint32_t)((z >> 4) * 3 + F.t * 26)) / 16384;
            wx0 += off;
            zz = z - F.zs + off / 3;
            fr = zz & 0xFFFF; f = fr < 0x8000 ? fr : 0x10000 - fr;
            pix16 = f * dep16 / K * dep16 >> 20;
            c.ch = (int)(pix16 < lw16 ? (lw16 - pix16) * 256 / lw16 : 0);
            c.sh = glow_lut[pix16 / 4 > 255 ? 255 : pix16 / 4];
            if (bh > 0) { c.ch = (c.ch * (256 - bh) + avg * bh) >> 8; c.sh = c.sh * (256 - bh) >> 8; }
        }
        int w = W;
        for (int x = 0; x < w; x++, wx0 += dwx) row[x] = floor_px(&c, x, wx0);
    }
}

/* the horizon line itself is also a touch above its row */
static void horizon_above(uint32_t *buf, int y0, int y1)
{
    if (F.yh >= H) return;
    for (int k = 1; k <= 3; k++) {
        int y = F.yh - k;
        if (y < y0 || y >= y1 || y < 0) continue;
        int line = (int)(expq(k * 64 * 10 / (U(12) + 1)) * 230 >> 16) * F.lineG >> 8;
        uint32_t *row = buf + (size_t)y * (size_t)W;
        int pr = (int)(P.line >> 16 & 255), pg = (int)(P.line >> 8 & 255), pb = (int)(P.line & 255);
        for (int x = 0; x < W; x++) {
            int q = line * colh[x] >> 8;
            row[x] = addc(row[x], pr * q >> 8, pg * q >> 8, pb * q >> 8);
        }
    }
}

static void nebula_rows(uint32_t *buf, int y0, int y1)
{
    if (!F.neb_on || nb_x1 <= nb_x0) return;
    int ya = y0, yb = y1 < F.yh ? y1 : F.yh;
    int ymin = nb_y0 * 4 - 4, ymax = nb_y1 * 4 + 4;
    if (ya < ymin) ya = ymin;
    if (yb > ymax) yb = ymax;
    if (ya < 0) ya = 0;
    /* output pixel x is quarter pixel (x + 0.5) / 4 - 0.5: pixels 4j+2 .. 4j+5 lie between quarter columns j and j+1,
     * at 1/8, 3/8, 5/8 and 7/8 of the way */
    int j0 = nb_x0 - 1, j1 = nb_x1;
    if (j0 < 0) j0 = 0;
    if (j1 > LW - 1) j1 = LW - 1;
    int lw = LW;
    for (int y = ya; y < yb; y++) {
        int fy = y * 64 + 32 - 128;                                     /* the quarter row, 1/256 */
        if (fy < 0) fy = 0;
        int i0 = fy >> 8, wy = fy & 255;
        if (i0 + 1 >= LH) continue;
        const uint16_t *ra = neb + (size_t)i0 * (size_t)lw * 3, *rb = ra + (size_t)lw * 3;
        uint32_t *row = buf + (size_t)y * (size_t)W;
        int w = W;
        for (int j = j0; j < j1; j++) {
            const uint16_t *a0 = ra + j * 3, *b0 = rb + j * 3;
            int l0 = a0[0] + ((b0[0] - a0[0]) * wy >> 8), l1 = a0[1] + ((b0[1] - a0[1]) * wy >> 8), l2 = a0[2] + ((b0[2] - a0[2]) * wy >> 8);
            int m0 = a0[3] + ((b0[3] - a0[3]) * wy >> 8), m1 = a0[4] + ((b0[4] - a0[4]) * wy >> 8), m2 = a0[5] + ((b0[5] - a0[5]) * wy >> 8);
            if (!(l0 | l1 | l2 | m0 | m1 | m2)) continue;
            /* 8.8 values: the first pixel at 1/8, then steps of 1/4 */
            int d0 = m0 - l0, d1 = m1 - l1, d2 = m2 - l2;
            int v0 = l0 * 8 + d0, v1 = l1 * 8 + d1, v2 = l2 * 8 + d2;  /* x8 */
            int x = 4 * j + 2;
            for (int k = 0; k < 4; k++, x++, v0 += d0 * 2, v1 += d1 * 2, v2 += d2 * 2) {
                if ((unsigned)x >= (unsigned)w) continue;
                int r = v0 >> 11, g = v1 >> 11, b = v2 >> 11;               /* x8 and 8.8 */
                if (!(r | g | b)) continue;
                uint32_t c = row[x];
                r += (int)(c >> 16 & 255); g += (int)(c >> 8 & 255); b += (int)(c & 255);
                row[x] = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
            }
        }
        /* the two leftmost pixels lie before quarter column 0's centre */
        if (j0 == 0) {
            const uint16_t *a0 = ra, *b0 = rb;
            int r = (a0[0] + ((b0[0] - a0[0]) * wy >> 8)) >> 8, g = (a0[1] + ((b0[1] - a0[1]) * wy >> 8)) >> 8, b = (a0[2] + ((b0[2] - a0[2]) * wy >> 8)) >> 8;
            for (int x = 0; x < 2 && x < w; x++) if (r | g | b) row[x] = addc(row[x], r, g, b);
        }
    }
}

static void flash_rows(uint32_t *buf, int y0, int y1)
{
    if (F.flash <= 0) return;
    int fr = F.flash * (int)(P.neb3 >> 16 & 255) / 255, fg = F.flash * (int)(P.neb3 >> 8 & 255) / 255, fb = F.flash * (int)(P.neb3 & 255) / 255;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = buf + (size_t)y * (size_t)W;
        for (int x = 0; x < W; x++) row[x] = addc(row[x], fr, fg, fb);
    }
}

/* the light around the centre: the point of light, the birth's glow, the galaxy's heart */
static void spark_rows(uint32_t *buf, int y0, int y1)
{
    if (F.spark_b <= 0 || !F.core) return;
    int cx = F.sx16 >> 4, cy = F.sy16 >> 4;
    int box = U(3) * 3 + 4;                                             /* the core; the halo is in the nebula's picture */
    int ya = cy - box, yb = cy + box + 1;
    if (ya < y0) ya = y0;
    if (yb > y1) yb = y1;
    if (yb > F.yh) yb = F.yh;
    int xa = cx - box, xb = cx + box + 1;
    if (xa < 0) xa = 0;
    if (xb > W) xb = W;
    int core4 = U(3) * 4 + 4, sb = F.spark_b, sh = sh_d, w = W, cx16 = F.sx16;
    int64_t inv_c2 = ((int64_t)64 << 16) / ((int64_t)core4 * core4);
    uint32_t cc = mixc(P.neb3, 0xFFFFFF, 160);
    const uint16_t *dl = dD;
    (void)w;
    for (int y = ya; y < yb; y++) {
        uint32_t *row = buf + (size_t)y * (size_t)W;
        int64_t dy16 = (int64_t)y * 16 + 8 - F.sy16;
        for (int x = xa; x < xb; x++) {
            int64_t dx16 = (int64_t)x * 16 + 8 - cx16;
            int64_t d2 = dx16 * dx16 + dy16 * dy16;                     /* 1/256 px^2 */
            int idx = (int)((d2 >> 8) >> sh);
            int d4 = idx < 65536 ? dl[idx] : 65535;
            if ((d2 >> 8) < 4096) d4 = (int)uv_isqrt((uint64_t)d2) / 4;   /* exact near the centre */
            uint32_t c = row[x];
            if (d4 < core4 * 3) {
                int bc = (int)(expq((int)((int64_t)d4 * d4 * inv_c2 >> 16)) * 900 >> 16) * sb >> 10;
                if (bc > 0) c = addk(c, cc, bc);
            }
            row[x] = c;
        }
    }
}

static void ring_rows(uint32_t *buf, int y0, int y1)
{
    for (int n = 0; n < nrings; n++) {
        const struct uv_ring *g = &rings[n];
        if (g->b <= 0) continue;
        int r4 = g->r4, w4 = g->w4 > 4 ? g->w4 : 4, asp = g->asp < 8 ? 8 : g->asp;
        int outer = (r4 + w4 * 3) / 4 + 2, inner = (r4 - w4 * 3) / 4 - 2;
        int cy = g->cy16 >> 4, cx = g->cx16 >> 4;
        int vy = outer * asp / 256 + 2;                                 /* its height on the screen */
        int ya = cy - vy, yb = cy + vy + 1;
        if (ya < y0) ya = y0;
        if (yb > y1) yb = y1;
        if (g->floor) { if (ya <= F.yh) ya = F.yh + 1; }
        else if (yb > F.yh) yb = F.yh;
        int64_t inv_w2 = ((int64_t)64 << 16) / ((int64_t)w4 * w4);
        int64_t inv_asp = ((int64_t)256 << 16) / asp;
        int cir = (int)(g->ci >> 16 & 255), cig = (int)(g->ci >> 8 & 255), cib = (int)(g->ci & 255);
        int cor = (int)(g->co >> 16 & 255), cog = (int)(g->co >> 8 & 255), cob = (int)(g->co & 255);
        for (int y = ya; y < yb; y++) {
            int64_t dyn16 = (((int64_t)y * 16 + 8 - g->cy16) * inv_asp) >> 16;   /* the row as if the ring were round, 1/16 px */
            int dyn = (int)(dyn16 / 16);
            if (dyn >= outer || -dyn >= outer) continue;
            int xo = (int)uv_isqrt((uint64_t)((int64_t)outer * outer - (int64_t)dyn * dyn));
            int xi = inner > 0 && dyn < inner && -dyn < inner ? (int)uv_isqrt((uint64_t)((int64_t)inner * inner - (int64_t)dyn * dyn)) : -1;
            uint32_t *row = buf + (size_t)y * (size_t)W;
            for (int side = 0; side < 2; side++) {
                int xa, xb;
                if (xi < 0) { if (side) break; xa = cx - xo; xb = cx + xo; }
                else if (!side) { xa = cx - xo; xb = cx - xi; }
                else { xa = cx + xi; xb = cx + xo; }
                if (xa < 0) xa = 0;
                if (xb > W - 1) xb = W - 1;
                for (int x = xa; x <= xb; x++) {
                    int64_t dx16 = (int64_t)x * 16 + 8 - g->cx16;
                    int64_t d2 = (dx16 * dx16 + dyn16 * dyn16) >> 8;
                    int idx = (int)(d2 >> sh_d);
                    int d4 = idx < 65536 ? dD[idx] : 65535;
                    int e = d4 - r4, a = e < 0 ? -e : e;
                    int k = (int)(expq((int)((int64_t)a * a * inv_w2 >> 16)) * g->b >> 16) * 3;
                    if (k <= 3) continue;
                    uint32_t c = row[x];
                    int r = (int)(c >> 16 & 255) + ((e < 0 ? cir : cor) * k >> 8), gg = (int)(c >> 8 & 255) + ((e < 0 ? cig : cog) * k >> 8),
                        b = (int)(c & 255) + ((e < 0 ? cib : cob) * k >> 8);
                    row[x] = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(gg > 255 ? 255 : gg) << 8 | (uint32_t)(b > 255 ? 255 : b);
                }
            }
        }
    }
}

/* the dark water's sheen at the start, and the sun's glitter on the sea while the world rises */
static void water_rows(uint32_t *buf, int y0, int y1)
{
    if (F.surf_b > 0) {
        uint32_t sc = mixc(P.neb1, P.neb3, 100);
        int scr = (int)(sc >> 16 & 255), scg = (int)(sc >> 8 & 255), scb = (int)(sc & 255);
        int span = U(5) + 2;
        for (int y = F.surf_y - span; y <= F.surf_y + span; y++) {
            if (y < y0 || y >= y1 || y < 0) continue;
            int dy = y - F.surf_y, ady = dy < 0 ? -dy : dy;
            int k = (int)(expq(ady * 64 * 10 / (U(14) + 1)) * (uint32_t)F.surf_b >> 16);
            uint32_t *row = buf + (size_t)y * (size_t)W;
            for (int x = 0; x < W; x++) {
                int q = k * colh[x] >> 8;
                if (q > 0) row[x] = addc(row[x], scr * q >> 8, scg * q >> 8, scb * q >> 8);
            }
        }
    }
    if (F.glit > 0 && F.yh < H) {
        int hr_ = (int)(P.orbhi >> 16 & 255), hg_ = (int)(P.orbhi >> 8 & 255), hb_ = (int)(P.orbhi & 255);
        for (int y = (y0 > F.yh + 1 ? y0 : F.yh + 1); y < y1; y++) {
            int q = (y - F.yh) * 1024 / (H - F.yh);
            int hw = R * 30 / 100 + (int)((int64_t)R * 80 / 100 * q / 1024);
            /* broken bright strokes: a few rows lit, the rest dark, moving */
            int f = fsin((uint32_t)(y * 4100 + F.t * 23)) + fsin((uint32_t)(y * 9700 - F.t * 31)) / 2;
            if (f < 9000) continue;
            int k = (f - 9000) * 256 / 15600;
            k = k * F.glit >> 8;
            k = k * (1024 - q) >> 10;
            if (k <= 0) continue;
            uint32_t *row = buf + (size_t)y * (size_t)W;
            int xa = ox - hw, xb = ox + hw;
            if (xa < 0) xa = 0;
            if (xb > W) xb = W;
            for (int x = xa; x < xb; x++) {
                int ax = x > ox ? x - ox : ox - x;
                int m = k * (hw - ax) / hw;
                int sp = fsin((uint32_t)(x * 2900 + y * 1300 + F.t * 9));
                if (sp < 0) m = m / 3;
                if (m > 0) row[x] = addc(row[x], hr_ * m >> 8, hg_ * m >> 8, hb_ * m >> 8);
            }
        }
    }
}

/* the falling drops: a lens that shows what is behind it upside down, a cool rim and a highlight */
static void drop_rows(uint32_t *buf, int y0, int y1)
{
    for (int n = 0; n < ndrops; n++) {
        const struct uv_drop *d = &drops[n];
        if (d->b <= 0) continue;
        int r16 = d->r16, cx = d->x16 >> 4, cy = d->y16 >> 4, r = (r16 >> 4) + 1;
        int ya = cy - r * 24 / 10 - 2, yb = cy + r + 2, xa = cx - r - 2, xb = cx + r + 3;
        if (ya < y0) ya = y0;
        if (yb > y1) yb = y1;
        if (xa < 0) xa = 0;
        if (xb > W) xb = W;
        int tail = r16 * 23 / 10;
        uint32_t tint = P.neb3;
        int tr = (int)(tint >> 16 & 255) * d->glow >> 8, tg = (int)(tint >> 8 & 255) * d->glow >> 8, tb = (int)(tint & 255) * d->glow >> 8;
        int lr = (int)(P.line >> 16 & 255), lg = (int)(P.line >> 8 & 255), lb = (int)(P.line & 255);
        int hx = -r16 * 33 / 100, hyy = -r16 * 38 / 100, hr2 = (r16 * 24 / 100) * (r16 * 24 / 100) + 16;
        for (int y = ya; y < yb; y++) {
            uint32_t *row = buf + (size_t)y * (size_t)W;
            int dy = y * 16 + 8 - d->y16;
            for (int x = xa; x < xb; x++) {
                int dx = x * 16 + 8 - d->x16;
                int dd = (int)uv_isqrt((uint64_t)((int64_t)dx * dx + (int64_t)dy * dy));
                int sd = r16 - dd;                                      /* inside the round part, 1/16 px */
                if (dy < 0 && dy > -tail) {                             /* the point on top */
                    int hw = (int)((int64_t)r16 * 9 / 10 * (tail + dy) / tail);
                    int s2 = hw - (dx < 0 ? -dx : dx);
                    if (s2 > sd) sd = s2;
                }
                int cov = (sd + 8) * 16;
                if (cov <= 0) continue;
                if (cov > 256) cov = 256;
                cov = cov * d->b >> 8;
                /* the lens: the point opposite, a little beyond the rim */
                int sdist = r16 * 115 / 100 + dd * 15 / 10;
                int sxp = cx, syp = cy - r16 * 115 / 100 / 16;
                if (dd > 0) { sxp = cx - (int)((int64_t)dx * sdist / dd / 16); syp = cy - (int)((int64_t)dy * sdist / dd / 16); }
                sxp = clampi(sxp, 0, W - 1);
                syp = clampi(syp, y0, y1 - 1);
                uint32_t sc = buf[(size_t)syp * (size_t)W + (size_t)sxp];
                int r_ = ((int)(sc >> 16 & 255) * 200 >> 8) + tr, g_ = ((int)(sc >> 8 & 255) * 200 >> 8) + tg, b_ = ((int)(sc & 255) * 200 >> 8) + tb;
                /* the rim catches the light, most at the bottom */
                int rim = dd > r16 - 40 ? (dd - (r16 - 40)) * 4 : 0;
                if (dy > 0) rim += dy * 64 / (r16 + 1);
                if (rim > 200) rim = 200;
                r_ += lr * rim >> 8; g_ += lg * rim >> 8; b_ += lb * rim >> 8;
                int ex = dx - hx, ey = dy - hyy, h2 = ex * ex + ey * ey;
                if (h2 < hr2 * 4) { int hk = (int)(expq(h2 * 64 / hr2) * 230 >> 16); r_ += hk; g_ += hk; b_ += hk; }
                if (r_ > 255) r_ = 255;
                if (g_ > 255) g_ = 255;
                if (b_ > 255) b_ = 255;
                row[x] = mixc(row[x], (uint32_t)r_ << 16 | (uint32_t)g_ << 8 | (uint32_t)b_, cov);
            }
        }
    }
}

/* a soft dot (sz 0..2) or a streak, rows [y0, y1) only, never below the horizon */
static void spot_rows(uint32_t *buf, int y0, int y1all)
{
    int y1sky = y1all < F.yh ? y1all : F.yh;
    static const int rad16[3] = { 13, 19, 28 };                         /* the dots' radius at 1080 lines, 1/16 px */
    for (int i = 0; i < nspots; i++) {
        const struct uv_spot *p = &spots[i];
        int y1 = p->low ? y1all : y1sky;
        if (y0 >= y1) continue;
        uint32_t col = p->col;
        int cr = (int)(col >> 16 & 255), cg = (int)(col >> 8 & 255), cb = (int)(col & 255);
        if (!p->line) {
            int r16 = rad16[p->sz] * H / 1080 + 6;
            int ext = (r16 * 3) >> 4, inv_r2 = (64 << 16) / (r16 * r16);
            int yc = p->y0 >> 4, xc = p->x0 >> 4;
            if (yc + ext + 1 < y0 || yc - ext - 1 >= y1) continue;
            for (int y = yc - ext; y <= yc + ext + 1; y++) {
                if (y < y0 || y >= y1) continue;
                int dy = y * 16 + 8 - p->y0;
                uint32_t *row = buf + (size_t)y * (size_t)W;
                for (int x = xc - ext; x <= xc + ext + 1; x++) {
                    if ((unsigned)x >= (unsigned)W) continue;
                    int dx = x * 16 + 8 - p->x0;
                    int q = (int)((int64_t)(dx * dx + dy * dy) * inv_r2 >> 16);
                    int k = (int)(expq(q) * (uint32_t)p->b >> 16);
                    if (k > 0) row[x] = addc(row[x], cr * k >> 8, cg * k >> 8, cb * k >> 8);
                }
            }
            continue;
        }
        /* a streak from the tail (x1, y1: dim) to the head (x0, y0: bright), anti-aliased on its minor axis */
        int ax = p->x1, ay = p->y1, bx = p->x0, by = p->y0;
        int dx = bx - ax, dy = by - ay;
        int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
        if ((ay < by ? ay : by) / 16 - 2 >= y1 || (ay > by ? ay : by) / 16 + 2 < y0) continue;
        if (adx >= ady) {
            int n = adx / 16 + 1;
            int xs = (ax < bx ? ax : bx) >> 4, xe = (ax > bx ? ax : bx) >> 4;
            if (xs < 0) xs = 0;
            if (xe > W - 1) xe = W - 1;
            for (int x = xs; x <= xe; x++) {
                int64_t tt = adx ? ((int64_t)(x * 16 + 8 - ax) * 1024 / dx) : 1024;   /* 0 tail .. 1024 head */
                if (tt < 0 || tt > 1024) continue;
                int yy = ay + (int)((int64_t)dy * tt / 1024);
                int yi = (yy - 8) >> 4, fr = (yy - 8) & 15;
                int k = (int)(p->b * tt >> 10);
                if (n < 3) k = p->b;
                for (int j = 0; j < 2; j++) {
                    int y = yi + j;
                    if (y < y0 || y >= y1) continue;
                    int w = j ? fr * 16 : (16 - fr) * 16;
                    int q = k * w >> 8;
                    uint32_t *px = buf + (size_t)y * (size_t)W + x;
                    *px = addc(*px, cr * q >> 8, cg * q >> 8, cb * q >> 8);
                }
            }
        } else {
            int ys = (ay < by ? ay : by) >> 4, ye = (ay > by ? ay : by) >> 4;
            if (ys < y0) ys = y0;
            if (ye > y1 - 1) ye = y1 - 1;
            for (int y = ys; y <= ye; y++) {
                int64_t tt = (int64_t)(y * 16 + 8 - ay) * 1024 / dy;
                if (tt < 0 || tt > 1024) continue;
                int xx = ax + (int)((int64_t)dx * tt / 1024);
                int xi = (xx - 8) >> 4, fr = (xx - 8) & 15;
                int k = (int)(p->b * tt >> 10);
                uint32_t *row = buf + (size_t)y * (size_t)W;
                for (int j = 0; j < 2; j++) {
                    int x = xi + j;
                    if ((unsigned)x >= (unsigned)W) continue;
                    int w = j ? fr * 16 : (16 - fr) * 16;
                    int q = k * w >> 8;
                    row[x] = addc(row[x], cr * q >> 8, cg * q >> 8, cb * q >> 8);
                }
            }
        }
    }
}

/* the progress line and the build under it */
static void bar_rows(uint32_t *buf, int y0, int y1)
{
    if (F.bar_a <= 0) return;
    int by = H - U(90), bw = W * 26 / 100, bx = (W - bw) / 2, fill = bw * clampi(F.prog, 0, 1000) / 1000;
    int th = U(3) > 2 ? U(3) : 2;
    for (int y = by; y < by + th; y++) {
        if (y < y0 || y >= y1) continue;
        uint32_t *row = buf + (size_t)y * (size_t)W + bx;
        int a = F.bar_a * (y == by + th / 2 ? 256 : 160) >> 8;
        for (int x = 0; x < bw; x++) {
            uint32_t c = x < fill ? mixc(P.grid, P.line, x * 256 / (bw ? bw : 1)) : scalec(P.grid, 70);
            row[x] = mixc(row[x], c, a);
        }
    }
    if (F.cap && F.cap_x0 < F.cap_w) {
        int cy = by + U(18), cx = (W - (F.cap_w - F.cap_x0)) / 2 - F.cap_x0;
        for (int y = cy; y < cy + F.cap_h; y++) {
            if (y < y0 || y >= y1 || y >= H) continue;
            uint32_t *row = buf + (size_t)y * (size_t)W;
            const uint32_t *src = F.cap + (size_t)(y - cy) * (size_t)F.cap_w;
            for (int x = F.cap_x0; x < F.cap_w; x++) {
                int a = (int)(src[x] >> 16 & 255) * F.bar_a >> 8;
                if (a > 0 && cx + x >= 0 && cx + x < W) row[cx + x] = mixc(row[cx + x], mixc(P.line, 0xFFFFFF, 128), a * 7 / 8);
            }
        }
    }
}

static void uv_band(uint32_t *buf, int y0, int y1)
{
    if (!setup_done) return;
    if (y0 < 0) y0 = 0;
    if (y1 > H) y1 = H;
    if (F.cache == 2) memcpy(buf + (size_t)y0 * (size_t)W, cache + (size_t)y0 * (size_t)W, (size_t)(y1 - y0) * (size_t)W * 4);
    else {
        sky_rows(buf, y0, y1);
        floor_rows(buf, y0, y1);
        horizon_above(buf, y0, y1);
        if (F.cache == 1) memcpy(cache + (size_t)y0 * (size_t)W, buf + (size_t)y0 * (size_t)W, (size_t)(y1 - y0) * (size_t)W * 4);
    }
    nebula_rows(buf, y0, y1);
    water_rows(buf, y0, y1);
    spark_rows(buf, y0, y1);
    ring_rows(buf, y0, y1);
    spot_rows(buf, y0, y1);
    drop_rows(buf, y0, y1);
    flash_rows(buf, y0, y1);
    bar_rows(buf, y0, y1);
    if (F.ta > 0) {                                                     /* the words */
        words_rows(buf, y0, y1, &wA, F.tA_x, F.tA_y, F.ta, mixc(P.line, 0xFFFFFF, 110), P.glow, 210);
        words_rows(buf, y0, y1, &wB, F.tB_x, F.tB_y, F.tB_a, mixc(P.line, P.grid, 60), P.glow, 150);
        if (F.rev) words_rows(buf, y0, y1, &wC, F.tC_x, F.tC_y, F.ta, mixc(P.line, P.grid, 90), P.glow, 110);
    }
}

/* ------------------------------------------------------------------ the hand-over: the desktop is born from the sun's light */
static void uv_fade(uint32_t *dst, int pitch, const uint32_t *from, const uint32_t *to, int y0, int y1, int k)
{
    if (!setup_done) {
        for (int y = y0; y < y1; y++)
            for (int x = 0; x < W; x++) dst[(size_t)y * (size_t)pitch + (size_t)x] = mixc(from[(size_t)y * (size_t)W + (size_t)x], to[(size_t)y * (size_t)W + (size_t)x], smooth(k) / 4);
        return;
    }
    int e = smooth(k);
    int fx = ox > W - ox ? ox : W - ox, fy = oy > H - oy ? oy : H - oy;
    int far4 = (int)uv_isqrt((uint64_t)fx * fx + (uint64_t)fy * fy) * 4;
    int edge4 = U(220) * 4;
    int rw4 = (int)((int64_t)(far4 + edge4 + R * 4) * e / 1024) - R * 2;    /* starts inside the sun */
    int rim = (1024 - e) * 3 / 4;                                       /* the wave's bright rim fades as it goes */
    int glr = (int)(P.line >> 16 & 255), glg = (int)(P.line >> 8 & 255), glb = (int)(P.line & 255);
    int rim4 = edge4 / 3;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = dst + (size_t)y * (size_t)pitch;
        const uint32_t *a = from + (size_t)y * (size_t)W, *b = to + (size_t)y * (size_t)W;
        int dy = y - oy;
        int64_t d2 = (int64_t)ox * ox + (int64_t)dy * dy, dd = -2 * (int64_t)ox + 1;
        for (int x = 0; x < W; x++, d2 += dd, dd += 2) {
            int idx = (int)(d2 >> sh_o);
            int d4 = idx < 65536 ? dO[idx] : 65535;
            int m = (rw4 - d4) * 1024 / edge4;                          /* 0 outside the wave .. 1024 well inside */
            uint32_t c;
            if (m >= 1024) c = b[x];
            else if (m <= 0) c = a[x];
            else c = mixc(a[x], b[x], smooth(m) / 4);
            int rd = rw4 - d4 - rim4;
            if (rim > 0 && rd > -rim4 * 2 && rd < rim4 * 2) {
                int q = rd < 0 ? -rd : rd;
                int g = (rim4 * 2 - q) * 256 / (rim4 * 2);
                g = (g * g >> 8) * rim >> 10;
                c = addc(c, glr * g >> 9, glg * g >> 9, glb * g >> 9);
            }
            d[x] = c;
        }
    }
}

/* rooted(): the look of what comes next (intro_mod.c decides it) */
static void uv_look(uint32_t accent)
{
    struct uv_pal p;
    uv_pal_for(accent, &p);
    pal_want = p;
    __asm__ volatile ("" ::: "memory");
    pal_gen = pal_gen + 1;
}
