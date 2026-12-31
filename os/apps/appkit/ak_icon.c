/* ak_icon.c -- app-gaps: an app's icon written as text, icon.txt (appkit.h; the guide's "The icon").  The model writes only
 * text, so its icons were a drawn letter; this is a small picture language that a model writes reliably: a few shapes on
 * 128 x 128 (x to the right, y down), each a line of words, and rows of characters for pixel art.  The kit draws it 4 times
 * as large, each pixel of that inside or outside a shape, and makes it smaller: the edges come out smooth.  No floating point
 * (appkit is built without it).  A line it cannot read is skipped and said as "warning icon.txt:LINE: why", so a build tells the
 * model what to mend; the rest is drawn all the same.
 *
 *   tile COLOUR                  the rounded tile of the letter icons, lighter at the top
 *   back COLOUR                  the whole square
 *   rect X Y W H COLOUR [R]      R: round corners
 *   circle X Y R COLOUR          a disc: its middle and radius
 *   ring X Y R W COLOUR          a circle's line, W wide
 *   line X Y X2 Y2 W COLOUR      W wide, round ends
 *   tri X Y X2 Y2 X3 Y3 COLOUR   a triangle
 *   text X Y H COLOUR WORDS      letters H high, their middle at X Y (narrowed to the square)
 *   color C COLOUR               the colour of the character C in a grid
 *   grid X Y CELL                then rows of characters, one CELL square each; "." is empty
 * COLOUR: #RRGGBB, #RRGGBBAA (AA: 00 clear to FF solid), #RGB, or white black grey red orange yellow green teal blue purple pink brown.
 * Characters with a colour from the start: w k e r o y g t b p (white black grey red orange yellow green teal blue purple). */
#include "appkit.h"
#include "image.h"
#include "font.h"

#define ICON_LINES 300
#define GRID_ROWS  64

struct pic { uint32_t *px; int S; int nwarn; int report; int line; };     /* S x S pixels; 128 units are S */

static void warn(struct pic *c, const char *fmt, ...)
{
    char b[300];
    va_list ap;
    c->nwarn++;
    if (!c->report || c->nwarn > 12) return;
    va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    say("warning icon.txt:%d: %s", c->line, b);
}

static void plot(uint32_t *d, uint32_t c)                /* c over d, both 0xAARRGGBB, not premultiplied */
{
    uint32_t sa = c >> 24, da = *d >> 24, oa, r = 0;
    if (!sa) return;
    if (sa == 255 || !da) { *d = c; return; }
    oa = sa + da * (255 - sa) / 255;
    for (int s = 16; s >= 0; s -= 8) {
        uint32_t sc = c >> s & 255, dc = *d >> s & 255;
        uint32_t v = (sc * sa * 255 + dc * da * (255 - sa)) / (oa * 255);
        r |= (v > 255 ? 255 : v) << s;
    }
    *d = oa << 24 | r;
}

/* q: eighths of a big pixel; a value in 128 units becomes q */
static int64_t Q(const struct pic *c, int v) { return (int64_t)v * c->S * 8 / 128; }

/* the big pixels whose middle may lie in [x0, x1) x [y0, y1) (in q) */
static void span(const struct pic *c, int64_t x0, int64_t y0, int64_t x1, int64_t y1, int *a, int *b, int *e, int *f)
{
    *a = (int)KCLAMP(x0 / 8 - 1, 0, c->S); *b = (int)KCLAMP(y0 / 8 - 1, 0, c->S);
    *e = (int)KCLAMP(x1 / 8 + 2, 0, c->S); *f = (int)KCLAMP(y1 / 8 + 2, 0, c->S);
}

static void fill_rect(struct pic *c, int x, int y, int w, int h, int rad, uint32_t col)
{
    int64_t x0 = Q(c, x), y0 = Q(c, y), x1 = Q(c, x + w), y1 = Q(c, y + h), R = Q(c, rad);
    int a, b, e, f;
    if (w <= 0 || h <= 0) return;
    if (R * 2 > x1 - x0) R = (x1 - x0) / 2;
    if (R * 2 > y1 - y0) R = (y1 - y0) / 2;
    span(c, x0, y0, x1, y1, &a, &b, &e, &f);
    for (int py = b; py < f; py++)
        for (int px = a; px < e; px++) {
            int64_t qx = px * 8 + 4, qy = py * 8 + 4;
            if (qx < x0 || qx >= x1 || qy < y0 || qy >= y1) continue;
            int64_t dx = qx < x0 + R ? x0 + R - qx : qx >= x1 - R ? qx - (x1 - R) : 0;
            int64_t dy = qy < y0 + R ? y0 + R - qy : qy >= y1 - R ? qy - (y1 - R) : 0;
            if (R && dx && dy && dx * dx + dy * dy > R * R) continue;
            plot(&c->px[py * c->S + px], col);
        }
}

static void fill_tile(struct pic *c, uint32_t col)       /* as ak_start.c's draw_icon: a margin of 8, corners of 25, +70 to -20 from top to bottom */
{
    int64_t x0 = Q(c, 8), x1 = Q(c, 120), R = Q(c, 25);
    for (int py = 0; py < c->S; py++)
        for (int px = 0; px < c->S; px++) {
            int64_t qx = px * 8 + 4, qy = py * 8 + 4;
            if (qx < x0 || qx >= x1 || qy < x0 || qy >= x1) continue;
            int64_t dx = qx < x0 + R ? x0 + R - qx : qx >= x1 - R ? qx - (x1 - R) : 0;
            int64_t dy = qy < x0 + R ? x0 + R - qy : qy >= x1 - R ? qy - (x1 - R) : 0;
            if (dx && dy && dx * dx + dy * dy > R * R) continue;
            int up = (int)(70 - 90 * (qy - x0) / (x1 - x0));
            uint32_t v = col >> 24;
            for (int s = 16; s >= 0; s -= 8) { int k = (int)(col >> s & 255) + up; v = v << 8 | (uint32_t)KCLAMP(k, 0, 255); }
            plot(&c->px[py * c->S + px], v);
        }
}

static void fill_circle(struct pic *c, int x, int y, int r, int w, uint32_t col)     /* w 0: a disc, else a ring w wide */
{
    int64_t cx = Q(c, x), cy = Q(c, y), out = w ? Q(c, r) + Q(c, w) / 2 : Q(c, r), in = w ? Q(c, r) - Q(c, w) / 2 : -1;
    int a, b, e, f;
    if (r <= 0) return;
    span(c, cx - out, cy - out, cx + out, cy + out, &a, &b, &e, &f);
    for (int py = b; py < f; py++)
        for (int px = a; px < e; px++) {
            int64_t dx = px * 8 + 4 - cx, dy = py * 8 + 4 - cy, d = dx * dx + dy * dy;
            if (d > out * out || (in >= 0 && d < in * in)) continue;
            plot(&c->px[py * c->S + px], col);
        }
}

static void fill_line(struct pic *c, int x, int y, int x2, int y2, int w, uint32_t col)
{
    int64_t ax = Q(c, x), ay = Q(c, y), bx = Q(c, x2), by = Q(c, y2), h = KMAX(Q(c, w) / 2, 4), vx = bx - ax, vy = by - ay, L = vx * vx + vy * vy;
    int a, b, e, f;
    span(c, KMIN(ax, bx) - h, KMIN(ay, by) - h, KMAX(ax, bx) + h, KMAX(ay, by) + h, &a, &b, &e, &f);
    for (int py = b; py < f; py++)
        for (int px = a; px < e; px++) {
            int64_t qx = px * 8 + 4 - ax, qy = py * 8 + 4 - ay, t = qx * vx + qy * vy, d;
            if (t <= 0 || !L) d = qx * qx + qy * qy;
            else if (t >= L) d = (qx - vx) * (qx - vx) + (qy - vy) * (qy - vy);
            else { int64_t cr = qx * vy - qy * vx; d = cr * cr / L; }
            if (d > h * h) continue;
            plot(&c->px[py * c->S + px], col);
        }
}

static void fill_tri(struct pic *c, const int *v, uint32_t col)
{
    int64_t X[3], Y[3];
    for (int i = 0; i < 3; i++) { X[i] = Q(c, v[2 * i]); Y[i] = Q(c, v[2 * i + 1]); }
    int a, b, e, f;
    span(c, KMIN(KMIN(X[0], X[1]), X[2]), KMIN(KMIN(Y[0], Y[1]), Y[2]), KMAX(KMAX(X[0], X[1]), X[2]), KMAX(KMAX(Y[0], Y[1]), Y[2]), &a, &b, &e, &f);
    for (int py = b; py < f; py++)
        for (int px = a; px < e; px++) {
            int64_t qx = px * 8 + 4, qy = py * 8 + 4;
            int neg = 0, pos = 0;
            for (int i = 0; i < 3; i++) {
                int j = (i + 1) % 3;
                int64_t s = (X[j] - X[i]) * (qy - Y[i]) - (Y[j] - Y[i]) * (qx - X[i]);
                neg |= s < 0;
                pos |= s > 0;
            }
            if (!(neg && pos)) plot(&c->px[py * c->S + px], col);
        }
}

/* letters H high (from the top of the highest to the foot of the lowest), their middle at x y; narrowed to 124 wide */
static void fill_text(struct pic *c, int x, int y, int h, uint32_t col, const char *t)
{
    font_pack_load();
    const struct font *f = font_pack_face(6);
    uint32_t cp[48];
    int n = 0, w = 0, top = 999, bot = -999;
    if (!f) f = &font_mono;
    for (const char *s = t; *s && n < 48; n++) s += KMAX(utf8_decode(s, strlen(s), &cp[n]), 1);
    for (int i = 0; i < n; i++) {
        const struct font_glyph *g = font_glyph(f, cp[i]);
        if (!g) continue;
        w += g->adv;
        if (g->h && g->by < top) top = g->by;
        if (g->h && g->by + g->h > bot) bot = g->by + g->h;
    }
    if (!w || bot <= top || h <= 0) return;
    int64_t num = Q(c, h) / 8, den = bot - top;          /* big pixels for a pixel of the font */
    if (w * num / den > Q(c, 124) / 8) { num = Q(c, 124) / 8; den = w; }
    if (num < 1) return;
    int64_t ox = Q(c, x) / 8 - w * num / den / 2, oy = Q(c, y) / 8 - (bot - top) * num / den / 2;
    int pen = 0;
    for (int i = 0; i < n; i++) {
        const struct font_glyph *g = font_glyph(f, cp[i]);
        if (!g) continue;
        int x0 = (int)(ox + (pen + g->bx) * num / den), y0 = (int)(oy + (g->by - top) * num / den), gw = (int)(g->w * num / den), gh = (int)(g->h * num / den);
        const uint8_t *A = f->a + g->off;
        for (int yy = 0; yy < gh; yy++)
            for (int xx = 0; xx < gw; xx++) {
                int fx = (int)(xx * 256 * den / num), fy = (int)(yy * 256 * den / num), gx = fx >> 8, gy = fy >> 8, X = x0 + xx, Y = y0 + yy;
                if (X < 0 || Y < 0 || X >= c->S || Y >= c->S || gx >= g->w || gy >= g->h) continue;
                int a00 = A[gy * g->w + gx], a01 = gx + 1 < g->w ? A[gy * g->w + gx + 1] : 0;
                int a10 = gy + 1 < g->h ? A[(gy + 1) * g->w + gx] : 0, a11 = gx + 1 < g->w && gy + 1 < g->h ? A[(gy + 1) * g->w + gx + 1] : 0;
                int u = fx & 255, v = fy & 255, al = ((a00 * (256 - u) + a01 * u) * (256 - v) + (a10 * (256 - u) + a11 * u) * v) >> 16;
                al = KCLAMP((al - 128) * 5 + 128, 0, 255);
                if (al) plot(&c->px[Y * c->S + X], (uint32_t)((col >> 24) * (uint32_t)al / 255) << 24 | (col & 0xFFFFFF));
            }
        pen += g->adv;
    }
}

/* ------------------------------------------------------------------ reading */
static const struct { const char *name; uint32_t v; } NAMED[] = {
    { "white", 0xFFFFFF }, { "black", 0x101010 }, { "grey", 0x8A9090 }, { "gray", 0x8A9090 }, { "red", 0xE04848 }, { "orange", 0xF08A24 },
    { "yellow", 0xF2CE3C }, { "green", 0x46B65A }, { "teal", 0x149C98 }, { "blue", 0x3A7BE0 }, { "purple", 0x8A55C8 }, { "pink", 0xF07AB0 },
    { "brown", 0x8A5A32 }, { 0, 0 } };

static int hexv(char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }

static int colour(const char *s, uint32_t *out)          /* 1: read */
{
    size_t n = strlen(s);
    uint32_t v = 0;
    if (s[0] == '#') {
        if (n != 4 && n != 7 && n != 9) return 0;
        for (size_t i = 1; i < n; i++) { int h = hexv(s[i]); if (h < 0) return 0; v = v << 4 | (uint32_t)h; }
        if (n == 4) v = (v >> 8 & 15) * 0x110000 + (v >> 4 & 15) * 0x1100 + (v & 15) * 0x11;
        *out = n == 9 ? (v & 0xFF) << 24 | v >> 8 : 0xFF000000 | v;
        return 1;
    }
    for (int i = 0; NAMED[i].name; i++) if (!strcasecmp(s, NAMED[i].name)) { *out = 0xFF000000 | NAMED[i].v; return 1; }
    return 0;
}

/* the words of a line; 0-terminated in place */
static int words(char *s, char **w, int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t') *s++ = 0;
        if (!*s) break;
        w[n++] = s;
        while (*s && *s != ' ' && *s != '\t') s++;
    }
    return n;
}

static int num(const char *s, int *v)
{
    char *e;
    long x = kstrtol(s, &e, 10);
    if (!*s || *e || x < -1000 || x > 1000) return 0;
    *v = (int)x;
    return 1;
}

static int is_row(const char *s)                         /* a row of a grid: no blanks, no word of the language */
{
    if (!*s || strchr(s, ' ') || strchr(s, '\t')) return 0;
    for (; *s; s++) if ((unsigned char)*s <= 32 || (unsigned char)*s >= 127) return 0;
    return 1;
}

/* draws text onto an S x S picture; the number of lines it could not read */
static int draw(struct pic *c, const char *text)
{
    static const char *const shapes[] = { "rect", "circle", "ring", "line", "tri", 0 };
    static const int nums[] = { 4, 3, 4, 5, 6 };
    uint32_t pal[128];
    char *t = kmalloc(strlen(text) + 1), *s = t;
    int gx = 0, gy = 0, cell = 0, row = -1, any = 0;
    if (!t) return 1;
    strlcpy(t, text, strlen(text) + 1);
    memset(pal, 0, sizeof pal);
    static const char defs[] = "wkerogytbp";
    static const char *const defn[] = { "white", "black", "grey", "red", "orange", "yellow", "green", "teal", "blue", "purple" };
    for (int i = 0; defs[i]; i++) colour(defn[i], &pal[(int)defs[i]]);
    for (c->line = 1; s && *s && c->line <= ICON_LINES; c->line++) {
        char *e = strchr(s, '\n'), *w[12];
        if (e) *e = 0;
        size_t l = strlen(s);
        while (l && (s[l - 1] == '\r' || s[l - 1] == ' ' || s[l - 1] == '\t')) s[--l] = 0;
        char *a = s;
        while (*a == ' ' || *a == '\t') a++;
        s = e ? e + 1 : 0;
        if (row >= 0 && is_row(a)) {                     /* a row of the grid */
            if (row >= GRID_ROWS) { warn(c, "a grid has %d rows at most", GRID_ROWS); continue; }
            for (int i = 0; a[i] && i < GRID_ROWS; i++) {
                unsigned char ch = (unsigned char)a[i];
                if (ch == '.') continue;
                if (!pal[ch]) { warn(c, "the character '%c' has no colour: a line \"color %c #RRGGBB\" before the grid gives it one", ch, ch); continue; }
                fill_rect(c, gx + i * cell, gy + row * cell, cell, cell, 0, pal[ch]);
            }
            row++;
            any = 1;
            continue;
        }
        row = -1;
        if (!*a || *a == '#') continue;
        if (!strncmp(a, "text ", 5) || !strncmp(a, "text\t", 5)) {      /* its words keep their blanks */
            char *p = a + 5, *v[4];
            int k = 0, x, y, h;
            uint32_t col;
            for (; k < 4; k++) {
                while (*p == ' ' || *p == '\t') p++;
                if (!*p) break;
                v[k] = p;
                while (*p && *p != ' ' && *p != '\t') p++;
                if (*p) *p++ = 0;
            }
            while (*p == ' ' || *p == '\t') p++;
            if (k < 4 || !*p) { warn(c, "text X Y HEIGHT COLOUR WORDS: something is missing"); continue; }
            if (!num(v[0], &x) || !num(v[1], &y) || !num(v[2], &h)) { warn(c, "text X Y HEIGHT COLOUR WORDS: X, Y and HEIGHT are whole numbers"); continue; }
            if (!colour(v[3], &col)) { warn(c, "\"%s\" is no colour: #RRGGBB, or a name like white or teal", v[3]); continue; }
            fill_text(c, x, y, h, col, p);
            any = 1;
            continue;
        }
        int n = words(a, w, 12), v[8], k;
        uint32_t col;
        if (!strcmp(w[0], "tile") || !strcmp(w[0], "back")) {
            if (n != 2 || !colour(w[1], &col)) { warn(c, "%s COLOUR: one colour, #RRGGBB or a name", w[0]); continue; }
            if (w[0][0] == 't') fill_tile(c, col); else fill_rect(c, 0, 0, 128, 128, 0, col);
            any = 1;
            continue;
        }
        if (!strcmp(w[0], "color") || !strcmp(w[0], "colour")) {
            if (n != 3 || strlen(w[1]) != 1 || w[1][0] == '.' || (unsigned char)w[1][0] >= 127 || !colour(w[2], &col)) { warn(c, "color C COLOUR: one character (not .) and one colour"); continue; }
            pal[(int)w[1][0]] = col;
            continue;
        }
        if (!strcmp(w[0], "grid")) {
            if (n != 4 || !num(w[1], &gx) || !num(w[2], &gy) || !num(w[3], &cell) || cell < 1) { warn(c, "grid X Y CELL: three whole numbers, then the rows on the lines after it"); continue; }
            row = 0;
            continue;
        }
        for (k = 0; shapes[k] && strcmp(shapes[k], w[0]); k++) ;
        if (!shapes[k]) {
            warn(c, "\"%s\" is not a word of icon.txt: tile, back, rect, circle, ring, line, tri, text, color, grid", w[0]);
            continue;
        }
        int want = nums[k], ok = n >= want + 2;
        for (int i = 0; ok && i < want; i++) ok = num(w[1 + i], &v[i]);
        if (!ok) {
            static const char *const forms[] = { "rect X Y W H COLOUR [ROUND]", "circle X Y R COLOUR", "ring X Y R WIDTH COLOUR", "line X Y X2 Y2 WIDTH COLOUR", "tri X Y X2 Y2 X3 Y3 COLOUR" };
            warn(c, "%s: whole numbers, then a colour", forms[k]);
            continue;
        }
        if (!colour(w[1 + want], &col)) { warn(c, "\"%s\" is no colour: #RRGGBB, or a name like white or teal", w[1 + want]); continue; }
        int round = 0;
        if (n > want + 2 && (k != 0 || n != want + 3 || !num(w[2 + want], &round))) { warn(c, "%s has too many words", w[0]); continue; }
        if (k == 0) fill_rect(c, v[0], v[1], v[2], v[3], round, col);
        else if (k == 1) fill_circle(c, v[0], v[1], v[2], 0, col);
        else if (k == 2) fill_circle(c, v[0], v[1], v[2], KMAX(v[3], 1), col);
        else if (k == 3) fill_line(c, v[0], v[1], v[2], v[3], v[4], col);
        else fill_tri(c, v, col);
        any = 1;
    }
    if (c->line > ICON_LINES && s && *s) warn(c, "only the first %d lines are drawn", ICON_LINES);
    if (!any) { c->line = 1; warn(c, "nothing is drawn: begin with \"tile #149C98\" and put shapes on it"); }
    kmfree(t);
    return c->nwarn;
}

/* icon.txt's text as a size x size picture; report: say each line it could not read.  0, or -errno.  *bad: those lines */
int icon_text(const char *text, int size, struct image *out, int report, int *bad)
{
    struct pic c = { 0, size * 4, 0, report, 0 };
    struct image big;
    if (size < 8 || size > 512) return -EINVAL;
    if (!(c.px = kzalloc((size_t)c.S * (size_t)c.S * 4))) return -ENOMEM;
    int n = draw(&c, text);
    if (bad) *bad = n;
    big.w = big.h = big.stride = c.S;
    big.px = c.px;
    big.has_alpha = 1;
    int e = image_scale(&big, size, size, out);
    kmfree(c.px);
    return e;
}

/* `appkit lookup icon`: for the model */
const char icon_help[] =
    "## icon.txt: the app's icon, drawn from shapes\n"
    "A file icon.txt in the project draws its icon in the Start menu: one shape a line, on 128 x 128 (x to the right, y down from the top left), the first line at the bottom.\n"
    "```\n"
    "tile #149C98                 the rounded tile, lighter at the top; or: back COLOUR (the whole square)\n"
    "rect X Y W H COLOUR [ROUND]  a rectangle, ROUND: round corners\n"
    "circle X Y R COLOUR          a disc: its middle and radius\n"
    "ring X Y R WIDTH COLOUR      a circle's line\n"
    "line X Y X2 Y2 WIDTH COLOUR  round ends\n"
    "tri X Y X2 Y2 X3 Y3 COLOUR   a triangle\n"
    "text X Y HEIGHT COLOUR WORDS letters HEIGHT high, their middle at X Y\n"
    "color C COLOUR               then: grid X Y CELL, and rows of characters below it, one CELL square each (. is empty)\n"
    "```\n"
    "COLOUR: #RRGGBB, #RRGGBBAA (AA: see-through 00 to solid FF), or white black grey red orange yellow green teal blue purple pink brown.\n"
    "Example, a clock: tile #3A7BE0 / circle 64 64 40 white / ring 64 64 40 4 #0E2A2A / line 64 64 64 36 6 #0E2A2A / line 64 64 84 72 5 #E04848\n"
    "Keep 10 free at the edges, use 2 to 4 colours and a few big shapes: it is seen at 48 pixels too. A line it cannot read is a warning of the build. "
    "look_at_app with the step icon shows the icon; an icon.png of the owner's comes first.\n";

/* `appkit build` reads it once: what cannot be read is said; nothing is written */
int icon_check(const char *dir)
{
    char f[P_MAX];
    struct image im;
    int bad = 0;
    ksnprintf(f, sizeof f, "%s/icon.txt", dir);
    char *t = is_file(f) ? rd(f, 0) : 0;
    if (!t) return 0;
    if (!icon_text(t, 32, &im, 1, &bad)) image_free(&im);
    kmfree(t);
    return bad;
}
