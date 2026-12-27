/* sh_icons.c -- pictures dv-shell draws itself in the style of DeviOS's icon set (tools/mkicons.py: shapes in a
 * 48-unit square, a rounded tile with a light-to-deep gradient, a white sign on it), in the colour of the account's
 * accent, light or dark: the files, a globe (Chrome's entry too: no file of its own to load), a play sign and a
 * magnifier.  Each is drawn at the size it is shown in screen pixels (4 x 4 samples), whole numbers only, and kept. */
#include "sh.h"

enum { OP_RRECT, OP_DISC, OP_RING, OP_ELLRING, OP_TRI, OP_SEG };
struct op {
    int kind;
    int a[6];                    /* in 1/256 design units (one unit = 1/48 of the picture) */
    uint32_t c0, c1;             /* ARGB, top and bottom of the gradient */
    int y0, y1;                  /* the gradient's rows */
    int clip;                    /* 1: only inside the globe's disc */
};
#define U(v) ((v) * 256)                 /* whole units */
#define T(v) ((v) * 256 / 10)            /* tenths */
#define NOPS 12

static int64_t sq(int64_t v) { return v * v; }

static int inside(const struct op *o, int x, int y)
{
    const int *a = o->a;
    if (o->clip && sq(x - U(24)) + sq(y - U(24)) > sq(U(20))) return 0;
    switch (o->kind) {
    case OP_RRECT: {
        if (x < a[0] || x >= a[2] || y < a[1] || y >= a[3]) return 0;
        int r = a[4];
        int dx = x < a[0] + r ? a[0] + r - x : x > a[2] - r ? x - (a[2] - r) : 0;
        int dy = y < a[1] + r ? a[1] + r - y : y > a[3] - r ? y - (a[3] - r) : 0;
        return sq(dx) + sq(dy) <= sq(r);
    }
    case OP_DISC: return sq(x - a[0]) + sq(y - a[1]) <= sq(a[2]);
    case OP_RING: { int64_t d = sq(x - a[0]) + sq(y - a[1]); return d > sq(a[2]) && d <= sq(a[3]); }
    case OP_ELLRING: {                           /* centre a0,a1; outer half axes a2,a3; inner a4,a5 */
        int64_t dx = x - a[0], dy = y - a[1];
        if (sq(dx) * sq(a[3]) + sq(dy) * sq(a[2]) > sq(a[2]) * sq(a[3])) return 0;
        return sq(dx) * sq(a[5]) + sq(dy) * sq(a[4]) > sq(a[4]) * sq(a[5]);
    }
    case OP_TRI: {
        int64_t e0 = (int64_t)(a[2] - a[0]) * (y - a[1]) - (int64_t)(a[3] - a[1]) * (x - a[0]);
        int64_t e1 = (int64_t)(a[4] - a[2]) * (y - a[3]) - (int64_t)(a[5] - a[3]) * (x - a[2]);
        int64_t e2 = (int64_t)(a[0] - a[4]) * (y - a[5]) - (int64_t)(a[1] - a[5]) * (x - a[4]);
        return (e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0);
    }
    case OP_SEG: {                               /* a0,a1 to a2,a3, a4 wide, round ends */
        int64_t vx = a[2] - a[0], vy = a[3] - a[1], px = x - a[0], py = y - a[1];
        int64_t L = vx * vx + vy * vy, d = px * vx + py * vy, h = sq(a[4] / 2);
        if (d <= 0 || !L) return px * px + py * py <= h;
        if (d >= L) return sq(x - a[2]) + sq(y - a[3]) <= h;
        int64_t cr = px * vy - py * vx;
        return cr * cr <= h * L;
    }
    }
    return 0;
}

static uint32_t mixc(uint32_t a, uint32_t b, int t)          /* t 0..256 from a to b, alpha from a */
{
    uint32_t o = a & 0xFF000000u;
    for (int s = 0; s < 24; s += 8) {
        int ca = (int)(a >> s & 255), cb = (int)(b >> s & 255);
        o |= (uint32_t)(ca + (cb - ca) * t / 256) << s;
    }
    return o;
}

static int nops;
static struct op ops[NOPS];
static void add(int kind, int a0, int a1, int a2, int a3, int a4, int a5, uint32_t c0, uint32_t c1, int clip)
{
    if (nops >= NOPS) return;
    struct op *o = &ops[nops++];
    o->kind = kind;
    o->a[0] = a0; o->a[1] = a1; o->a[2] = a2; o->a[3] = a3; o->a[4] = a4; o->a[5] = a5;
    o->c0 = c0; o->c1 = c1;
    o->clip = clip;
    switch (kind) {                              /* the gradient over the shape's own height */
    case OP_RRECT: o->y0 = a1; o->y1 = a3; break;
    case OP_DISC: case OP_RING: o->y0 = a1 - (kind == OP_DISC ? a2 : a3); o->y1 = a1 + (kind == OP_DISC ? a2 : a3); break;
    case OP_ELLRING: o->y0 = a1 - a3; o->y1 = a1 + a3; break;
    case OP_TRI: o->y0 = KMIN(a1, KMIN(a3, a5)); o->y1 = KMAX(a1, KMAX(a3, a5)); break;
    default: o->y0 = KMIN(a1, a3) - a4 / 2; o->y1 = KMAX(a1, a3) + a4 / 2; break;
    }
}

/* the shapes of one picture, in the accent's colours */
static void shapes(int kind, uint32_t acc, int dark)
{
    uint32_t W = 0xFFFFFFFFu, K = 0xFF000000u;
    acc |= 0xFF000000u;
    uint32_t t0 = mixc(acc, W, dark ? 72 : 96), t1 = mixc(acc, K, dark ? 72 : 36);   /* the tile: light top, deep foot */
    uint32_t s0 = W, s1 = mixc(W, acc, 40);                                          /* the sign on it */
    nops = 0;
    switch (kind) {
    case SI_FILES:                               /* tools/mkicons.py ic_files */
        add(OP_RRECT, U(4), U(4), U(44), U(44), U(10), 0, t0, t1, 0);
        add(OP_RRECT, U(10), U(14), U(22), U(20), U(2), 0, mixc(W, acc, 30), mixc(W, acc, 30), 0);
        add(OP_RRECT, U(10), U(17), U(38), U(36), U(3), 0, s0, s1, 0);
        add(OP_SEG, U(15), U(27), U(33), U(27), T(24), 0, t1, t1, 0);
        break;
    case SI_GLOBE: {                             /* ic_browser: a globe, its lines a little see-through */
        uint32_t w = (W & 0x00FFFFFFu) | 0xE6000000u;
        add(OP_DISC, U(24), U(24), U(20), 0, 0, 0, t0, t1, 0);
        add(OP_RING, U(24), U(24), T(176), U(20), 0, 0, w, w, 0);
        add(OP_SEG, U(4), U(24), U(44), U(24), T(22), 0, w, w, 1);
        add(OP_SEG, U(24), U(4), U(24), U(44), T(22), 0, w, w, 1);
        add(OP_RING, U(24), U(-2), T(329), U(34), 0, 0, w, w, 1);
        add(OP_RING, U(24), U(50), T(329), U(34), 0, 0, w, w, 1);
        add(OP_ELLRING, U(24), U(24), U(10), U(20), T(78), T(178), w, w, 1);
        break;
    }
    case SI_PLAY:
        add(OP_RRECT, U(4), U(4), U(44), U(44), U(10), 0, t0, t1, 0);
        add(OP_TRI, U(19), U(14), U(19), U(34), U(35), U(24), s0, s1, 0);
        break;
    case SI_SEARCH:                              /* ic_search's magnifier on a tile */
        add(OP_RRECT, U(4), U(4), U(44), U(44), U(10), 0, t0, t1, 0);
        add(OP_RING, U(21), U(21), U(7), T(115), 0, 0, s0, s1, 0);
        add(OP_SEG, U(29), U(29), T(365), T(365), U(5), 0, s1, s1, 0);
        break;
    }
}

static int render(int kind, int S, uint32_t acc, int dark, struct image *out)
{
    memset(out, 0, sizeof *out);
    uint32_t *px = kmalloc((size_t)S * (size_t)S * 4);
    if (!px) return -ENOMEM;
    shapes(kind, acc, dark);
    for (int py = 0; py < S; py++)
        for (int qx = 0; qx < S; qx++) {
            uint32_t ac[4] = { 0, 0, 0, 0 };     /* premultiplied sums of 16 samples: a r g b */
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) {
                    int x = (int)((int64_t)(qx * 8 + 2 * i + 1) * U(48) / (8 * S));
                    int y = (int)((int64_t)(py * 8 + 2 * j + 1) * U(48) / (8 * S));
                    uint32_t a = 0, r = 0, g = 0, b = 0;           /* premultiplied, 0..255 */
                    for (int k = 0; k < nops; k++) {
                        const struct op *o = &ops[k];
                        if (!inside(o, x, y)) continue;
                        int t = o->y1 > o->y0 ? (int)((int64_t)(y - o->y0) * 256 / (o->y1 - o->y0)) : 0;
                        t = t < 0 ? 0 : t > 256 ? 256 : t;
                        uint32_t c = gfx_lerp(o->c0, o->c1, t), ca = c >> 24;
                        r = ((c >> 16 & 255) * ca + r * (255 - ca)) / 255;
                        g = ((c >> 8 & 255) * ca + g * (255 - ca)) / 255;
                        b = ((c & 255) * ca + b * (255 - ca)) / 255;
                        a = ca + a * (255 - ca) / 255;
                    }
                    ac[0] += a; ac[1] += r; ac[2] += g; ac[3] += b;
                }
            uint32_t a = ac[0] / 16, o = 0;
            if (ac[0]) o = a << 24 | (ac[1] * 255 / ac[0]) << 16 | (ac[2] * 255 / ac[0]) << 8 | (ac[3] * 255 / ac[0]);
            px[(size_t)py * (size_t)S + (size_t)qx] = o;
        }
    out->w = out->h = out->stride = S;
    out->px = px;
    out->has_alpha = 1;
    return 0;
}

#define NCACHE 12
static struct { int kind, s, dark; uint32_t acc; struct image img; } cache[NCACHE];
static int ncache, cnext;

void sh_style_icon(ui_gc *g, int kind, int size, int x, int y)
{
    int S = gfx_draw_pct == 100 ? size : gfx_px(size);
    if (S <= 0 || S > 512) return;
    uint32_t acc = ui_cur_theme.accent & 0xFFFFFFu;
    int dark = ui_cur_theme.dark ? 1 : 0, k;
    for (k = 0; k < ncache; k++)
        if (cache[k].kind == kind && cache[k].s == S && cache[k].acc == acc && cache[k].dark == dark) break;
    if (k == ncache) {
        if (ncache < NCACHE) k = ncache++;
        else { k = cnext; cnext = (cnext + 1) % NCACHE; image_free(&cache[k].img); }
        cache[k].kind = kind; cache[k].s = S; cache[k].acc = acc; cache[k].dark = dark;
        if (render(kind, S, acc, dark, &cache[k].img)) { cache[k].s = 0; return; }
    }
    ui_image_scaled(g, x, y, size, size, &cache[k].img);
}

/* the picture of an account's own icon or tile that is a web page: its word, else from the address */
int sh_web_picture(const char *word, const char *url)
{
    if (word && !strcmp(word, "play")) return SI_PLAY;
    if (word && !strcmp(word, "search")) return SI_SEARCH;
    if (word && !strcmp(word, "globe")) return SI_GLOBE;
    char host[96];
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    size_t n = 0;
    while (s[n] && s[n] != '/' && s[n] != ':' && n < sizeof host - 1) { host[n] = (char)k_tolower((uint8_t)s[n]); n++; }
    host[n] = 0;
    const char *path = s + n;
    if (strstr(host, "youtube.") || !strcmp(host, "youtu.be")) return SI_PLAY;
    if ((!strncmp(host, "www.google.", 11) || !strncmp(host, "google.", 7)) && (!*path || !strcmp(path, "/"))) return SI_SEARCH;
    return SI_GLOBE;
}
