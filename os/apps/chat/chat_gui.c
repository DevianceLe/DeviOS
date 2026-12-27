/* chat_gui.c -- the Window look's own drawing (chat.h): DeviBuilder's icons, the spinner, a card, and the panel of monospace lines in which a diff
 * or a command's output stands.  The icons are line art of our own, laid out on a grid of 32 half-units in the icon's box and drawn as one
 * anti-aliased mask (each pixel takes the strongest coverage of the strokes over it, so crossings do not darken), then in the colour asked for. */
#include "chat.h"

/* ------------------------------------------------------------ the mask: coordinates in 1/16 px from the box's top-left */
#define MS 48
static uint8_t mk[MS * MS];
static int ms;                                               /* the box's size in pixels */
static int hw;                                               /* half the stroke's width, 1/16 px */

static int64_t isq(int64_t v)
{
    if (v <= 0) return 0;
    int64_t r = 0, b = (int64_t)1 << 40;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
        b >>= 2;
    }
    return r;
}
static int u(int h) { return h * ms / 2; }                   /* half-units of the grid -> 1/16 px */
static void put_cov(int i, int j, int cov)                   /* cov 0..16 */
{
    if (cov <= 0) return;
    int v = cov >= 16 ? 255 : cov * 16;
    if (v > mk[j * ms + i]) mk[j * ms + i] = (uint8_t)v;
}

static void seg(int ax, int ay, int bx, int by)              /* a stroke from a to b, in half-units */
{
    int64_t X0 = u(ax), Y0 = u(ay), X1 = u(bx), Y1 = u(by), vx = X1 - X0, vy = Y1 - Y0, l2 = vx * vx + vy * vy;
    for (int j = 0; j < ms; j++) for (int i = 0; i < ms; i++) {
        int64_t px = i * 16 + 8, py = j * 16 + 8, wx = px - X0, wy = py - Y0, t = l2 ? (wx * vx + wy * vy) * 4096 / l2 : 0;
        if (t < 0) t = 0;
        if (t > 4096) t = 4096;
        int64_t qx = X0 + vx * t / 4096 - px, qy = Y0 + vy * t / 4096 - py;
        put_cov(i, j, (int)(hw - isq(qx * qx + qy * qy) + 8));
    }
}
static void poly(const int *p, int n, int closed)            /* x, y pairs */
{
    for (int k = 0; k + 1 < n; k++) seg(p[2 * k], p[2 * k + 1], p[2 * k + 2], p[2 * k + 3]);
    if (closed && n > 2) seg(p[2 * n - 2], p[2 * n - 1], p[0], p[1]);
}
static void ring(int cx, int cy, int r, int fill)            /* a circle's line, or the disc */
{
    int64_t X = u(cx), Y = u(cy), R = u(r);
    for (int j = 0; j < ms; j++) for (int i = 0; i < ms; i++) {
        int64_t dx = i * 16 + 8 - X, dy = j * 16 + 8 - Y, d = isq(dx * dx + dy * dy);
        put_cov(i, j, fill ? (int)(R - d + 8) : (int)(hw - (d > R ? d - R : R - d) + 8));
    }
}
static void box(int x0, int y0, int x1, int y1, int r, int fill)     /* a rounded box (the distance to its edge) */
{
    int64_t cx = (u(x0) + u(x1)) / 2, cy = (u(y0) + u(y1)) / 2, hx = (u(x1) - u(x0)) / 2, hy = (u(y1) - u(y0)) / 2, R = u(r);
    for (int j = 0; j < ms; j++) for (int i = 0; i < ms; i++) {
        int64_t qx = (i * 16 + 8 - cx), qy = (j * 16 + 8 - cy);
        if (qx < 0) qx = -qx;
        if (qy < 0) qy = -qy;
        qx -= hx - R;
        qy -= hy - R;
        int64_t ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0, in = qx > qy ? qx : qy;
        int64_t d = isq(ox * ox + oy * oy) + (in < 0 ? in : 0) - R;
        put_cov(i, j, fill ? (int)(-d + 8) : (int)(hw - (d < 0 ? -d : d) + 8));
    }
}
static void tri(int ax, int ay, int bx, int by, int cx, int cy)      /* filled, its corners clockwise */
{
    int64_t P[6] = { u(ax), u(ay), u(bx), u(by), u(cx), u(cy) };
    for (int j = 0; j < ms; j++) for (int i = 0; i < ms; i++) {
        int64_t px = i * 16 + 8, py = j * 16 + 8, m = 1 << 20;
        for (int e = 0; e < 3; e++) {
            int64_t x0 = P[2 * e], y0 = P[2 * e + 1], x1 = P[(2 * e + 2) % 6], y1 = P[(2 * e + 3) % 6], ex = x1 - x0, ey = y1 - y0;
            int64_t len = isq(ex * ex + ey * ey), d = len ? ((px - x0) * ey - (py - y0) * ex) / len : 0;    /* inside: negative */
            if (-d < m) m = -d;
        }
        put_cov(i, j, (int)(m + 8));
    }
}

static void blit(ui_gc *g, int x, int y, ui_color c)
{
    int a = (int)(c >> 24 & 255);
    for (int j = 0; j < ms; j++) for (int i = 0; i < ms; i++) {
        int v = mk[j * ms + i];
        if (v) ui_fill(g, x + i, y + j, 1, 1, (c & 0xFFFFFF) | (uint32_t)(v * a / 255) << 24);
    }
}

/* ------------------------------------------------------------ the icons */
static void shape(int icon)
{
    static const int edit[] = { 21, 6, 26, 11, 11, 26, 5, 27, 6, 21 }, shield[] = { 16, 3, 26, 7, 26, 15, 16, 28, 6, 15, 6, 7 }, check[] = { 7, 17, 13, 23, 25, 9 },
                     file[] = { 8, 3, 19, 3, 25, 9, 25, 29, 8, 29 }, fold[] = { 19, 3, 19, 9, 25, 9 }, send[] = { 9, 14, 16, 7, 23, 14 },
                     chr[] = { 12, 8, 20, 16, 12, 24 }, chd[] = { 8, 12, 16, 20, 24, 12 }, tail[] = { 9, 23, 9, 28, 15, 23 },
                     bolt[] = { 18, 3, 7, 18, 15, 18, 13, 29, 25, 13, 17, 13 }, hands[] = { 16, 9, 16, 16, 21, 19 },
                     star[] = { 16, 4, 19, 13, 28, 16, 19, 19, 16, 28, 13, 19, 4, 16, 13, 13 }, warn[] = { 16, 4, 29, 27, 3, 27 },
                     folder[] = { 3, 8, 12, 8, 15, 11, 29, 11, 29, 26, 3, 26 }, prompt[] = { 8, 12, 13, 16, 8, 20 },
                     gl[] = { 16, 4, 11, 10, 11, 22, 16, 28 }, gr[] = { 16, 4, 21, 10, 21, 22, 16, 28 },
                     uh[] = { 11, 8, 6, 13, 11, 18 }, ub[] = { 6, 13, 19, 13, 23, 15, 25, 19, 25, 24 }, rh[] = { 21, 8, 26, 13, 21, 18 }, rb[] = { 26, 13, 13, 13, 9, 15, 7, 19, 7, 24 };
    switch (icon) {
    case VI_READ: box(7, 3, 25, 29, 2, 0); seg(11, 11, 21, 11); seg(11, 16, 21, 16); seg(11, 21, 17, 21); break;
    case VI_EDIT: poly(edit, 5, 1); seg(18, 9, 23, 14); break;
    case VI_SEARCH: ring(14, 14, 8, 0); seg(20, 20, 27, 27); break;
    case VI_TERMINAL: box(3, 5, 29, 27, 3, 0); poly(prompt, 3, 0); seg(16, 21, 23, 21); break;
    case VI_PLAY: tri(10, 7, 25, 16, 10, 25); break;
    case VI_LIST: for (int k = 0; k < 3; k++) { ring(7, 9 + 7 * k, 1, 1); seg(12, 9 + 7 * k, 26, 9 + 7 * k); } break;
    case VI_GEAR: {
        static const int d[8][2] = { { 0, -12 }, { 9, -9 }, { 12, 0 }, { 9, 9 }, { 0, 12 }, { -9, 9 }, { -12, 0 }, { -9, -9 } };
        ring(16, 16, 9, 0);
        ring(16, 16, 4, 0);
        for (int k = 0; k < 8; k++) seg(16 + d[k][0] * 3 / 4, 16 + d[k][1] * 3 / 4, 16 + d[k][0] * 13 / 12, 16 + d[k][1] * 13 / 12);
        break;
    }
    case VI_SHIELD: poly(shield, 6, 1); break;
    case VI_CHECK: poly(check, 3, 0); break;
    case VI_CROSS: seg(9, 9, 23, 23); seg(23, 9, 9, 23); break;
    case VI_PLUS: seg(16, 7, 16, 25); seg(7, 16, 25, 16); break;
    case VI_SCREEN: box(3, 5, 29, 22, 2, 0); seg(16, 22, 16, 27); seg(10, 27, 22, 27); break;
    case VI_FILE: poly(file, 5, 1); poly(fold, 3, 0); break;
    case VI_CHIP:
        box(9, 9, 23, 23, 2, 0);
        for (int k = 13; k <= 19; k += 6) { seg(k, 4, k, 9); seg(k, 23, k, 28); seg(4, k, 9, k); seg(23, k, 28, k); }
        break;
    case VI_CLIP: box(7, 5, 25, 29, 2, 0); box(12, 3, 20, 8, 1, 1); break;
    case VI_SEND: seg(16, 26, 16, 7); poly(send, 3, 0); break;
    case VI_STOP: box(9, 9, 23, 23, 2, 1); break;
    case VI_CHEV_R: poly(chr, 3, 0); break;
    case VI_CHEV_D: poly(chd, 3, 0); break;
    case VI_CHAT: box(3, 5, 29, 23, 4, 0); poly(tail, 3, 0); break;
    case VI_APP: box(5, 5, 14, 14, 2, 0); box(18, 5, 27, 14, 2, 0); box(5, 18, 14, 27, 2, 0); box(18, 18, 27, 27, 2, 0); break;
    case VI_BOLT: poly(bolt, 6, 1); break;
    case VI_CLOCK: ring(16, 16, 12, 0); poly(hands, 3, 0); break;
    case VI_PANEL: box(3, 5, 29, 27, 3, 0); seg(20, 5, 20, 27); break;
    case VI_SPARK: poly(star, 8, 1); break;
    case VI_WARN: poly(warn, 3, 1); seg(16, 12, 16, 19); ring(16, 23, 1, 1); break;
    case VI_LOGO: box(0, 0, 32, 32, 7, 1); break;
    case VI_FOLDER: poly(folder, 6, 1); break;
    case VI_COPY: box(5, 5, 20, 20, 2, 0); box(11, 11, 27, 27, 2, 0); break;
    case VI_GLOBE: ring(16, 16, 12, 0); seg(4, 16, 28, 16); poly(gl, 4, 0); poly(gr, 4, 0); break;
    case VI_UNDO: poly(uh, 3, 0); poly(ub, 5, 0); break;
    case VI_REDO: poly(rh, 3, 0); poly(rb, 5, 0); break;
    }
}

/* the masks made last, by icon and size: the window is drawn again five times a second while the model answers */
#define CACHE 40
static struct { int icon, s; uint8_t m[MS * MS]; } cache[CACHE];
static int cache_next;
static void make(int icon, int s)                            /* mk[] for this icon at this size; VI_COUNT + VI_LOGO: the logo's bricks */
{
    for (int i = 0; i < CACHE; i++) if (cache[i].icon == icon && cache[i].s == s) { memcpy(mk, cache[i].m, (size_t)(s * s)); return; }
    memset(mk, 0, (size_t)(ms * ms));
    if (icon == VI_COUNT + VI_LOGO) {                        /* DeviBuilder's mark: three blocks stacked like bricks, on its colour */
        box(8, 8, 24, 13, 1, 1);
        box(8, 15, 15, 20, 1, 1);
        box(17, 15, 24, 20, 1, 1);
        box(8, 22, 24, 26, 1, 1);
    } else shape(icon);
    cache[cache_next].icon = icon;
    cache[cache_next].s = s;
    memcpy(cache[cache_next].m, mk, (size_t)(s * s));
    cache_next = (cache_next + 1) % CACHE;
}

void view_icon(int icon, int x, int y, int s, ui_color c)
{
    if (icon <= VI_NONE || icon >= VI_COUNT || s < 6) return;
    ms = KMIN(s, MS);
    hw = ms * 3 / 4;                                         /* a stroke of 1.5 px at 16 */
    make(icon, ms);
    blit(&view_gc, x, y, c);
    if (icon == VI_LOGO) {
        make(VI_COUNT + VI_LOGO, ms);
        blit(&view_gc, x, y, view_col(VC_ONFILL));
    }
}

/* ------------------------------------------------------------ the spinner: eight dots going round, the newest the strongest */
void gui_spinner(ui_gc *g, int x, int y, int s, ui_color c, int step)
{
    static const int d[8][2] = { { 0, -100 }, { 71, -71 }, { 100, 0 }, { 71, 71 }, { 0, 100 }, { -71, 71 }, { -100, 0 }, { -71, -71 } };
    int cx = 2 * x + s, cy = 2 * y + s, r = s * 2 * 36 / 100, dot = KMAX(s * 2 * 10 / 100, 2);
    for (int k = 0; k < 8; k++) {
        int age = (step - k + 16) % 8, a = 255 - age * 28;
        gfx_circle(g, cx + d[k][0] * r / 100, cy + d[k][1] * r / 100, dot, (c & 0xFFFFFF) | (uint32_t)(a * (int)(c >> 24 & 255) / 255) << 24);
    }
}

void view_round(int x, int y, int w, int h, int r, ui_color fill, ui_color frame)
{
    if (w <= 0 || h <= 0) return;
    r = KMIN(r, KMIN(w, h) / 2);
    if (fill) ui_fill_round(&view_gc, x, y, w, h, r, fill);
    if (frame) ui_frame_round(&view_gc, x, y, w, h, r, 1, frame);
}

/* ------------------------------------------------------------ lines of a diff or of output, in monospace */
int gui_lines_count(const char *p, int n)
{
    int l = 0;
    for (int i = 0; i < n; i++) l += p[i] == '\n';
    return l + (n > 0 && p[n - 1] != '\n');
}

int gui_lines(ui_gc *g, int x, int y, int w, const char *p, int n, int maxl, int clip0, int clip1, int draw)
{
    const struct font *f = ui_font(UI_FONT_MONO), *b = ui_font(UI_FONT_MONO_BOLD);
    int lh = ui_font_height(f) + 3, cw = KMAX(ui_text_width(f, "0", 1), 6), gw = 3 * cw, pad = 8, rows = gui_lines_count(p, n);
    if (maxl > 0 && rows > maxl) rows = maxl;
    int h = rows * lh + 2 * pad;
    if (!draw) return h;
    ui_color ok = view_col(VC_OK), bad = view_col(VC_BAD);
    const char *q = p, *e = p + n;
    for (int r = 0, ly = y + pad; r < rows && q < e; r++, ly += lh) {
        const char *nl = memchr(q, '\n', (size_t)(e - q));
        int len = (int)((nl ? nl : e) - q);
        if (len && q[len - 1] == '\r') len--;
        if (ly + lh > clip0 && ly < clip1) {
            int add = len && q[0] == '+' && !(len >= 3 && !memcmp(q, "+++", 3)), del = len && q[0] == '-' && !(len >= 2 && q[1] == '-'), head = len >= 2 && !memcmp(q, "@@", 2);
            const char *t = q + (add || del);
            int tn = len - (add || del);
            if (head) { t = q + 2; tn = len - 2; while (tn && *t == ' ') { t++; tn--; } }
            if (add || del) ui_fill(g, x, ly - 1, w, lh, ((add ? ok : bad) & 0xFFFFFF) | 0x2E000000u);
            if (head) ui_fill(g, x, ly - 1, w, lh, view_col(VC_HOVER));
            if (add || del) ui_text(g, f, x + cw, ly, add ? "+" : "-", 1, add ? ok : bad);
            int fit = ui_text_fit(head ? b : f, t, tn, w - gw - cw);
            ui_text(g, head ? b : f, x + gw, ly, t, fit, head ? view_col(VC_ACCENT) : add || del ? view_col(VC_TEXT) : view_col(VC_MUTED));
        }
        q = nl ? nl + 1 : e;
    }
    return h;
}

/* ------------------------------------------------------------ monospace text wrapped, not cut: a command, a command's output */
static int mono_cut(const char *q, int len, int cols)        /* bytes of the next row of a line: at most cols characters, at a space when one is near */
{
    int i = 0, c = 0, sp = -1;
    while (i < len && c < cols) {
        int l = 1;
        while (i + l < len && ((uint8_t)q[i + l] & 0xC0) == 0x80) l++;
        if (q[i] == ' ' || q[i] == '\t') sp = i + 1;
        i += l;
        c++;
    }
    if (i < len && sp > 0 && c - sp < cols / 3) return sp;
    return i ? i : KMIN(len, 1);
}

int gui_mono(ui_gc *g, int x, int y, int w, int lh, const char *p, int n, int skip, int maxl, ui_color c, int clip0, int clip1, int draw)
{
    const struct font *f = ui_font(UI_FONT_MONO);
    int cw = KMAX(ui_text_width(f, "0", 1), 6), cols = KMAX(w / cw, 8), row = 0, shown = 0;
    if (lh <= 0) lh = ui_font_height(f) + 3;
    const char *q = p, *e = p + n;
    while (q < e && (maxl <= 0 || shown < maxl)) {
        const char *nl = memchr(q, '\n', (size_t)(e - q));
        int len = (int)((nl ? nl : e) - q);
        if (len && q[len - 1] == '\r') len--;
        int at = 0;
        do {
            int k = len ? mono_cut(q + at, len - at, cols) : 0;
            if (row++ >= skip) {
                int ly = y + shown * lh;
                if (draw && k && ly + lh > clip0 && ly < clip1) ui_text(g, f, x, ly + (lh - ui_font_height(f)) / 2, q + at, k, c);
                shown++;
            }
            at += k;
        } while (at < len && (maxl <= 0 || shown < maxl));
        q = nl ? nl + 1 : e;
    }
    return shown * lh;
}

int gui_mono_rows(int w, const char *p, int n)
{
    const struct font *f = ui_font(UI_FONT_MONO);
    int cw = KMAX(ui_text_width(f, "0", 1), 6), cols = KMAX(w / cw, 8), rows = 0;
    const char *q = p, *e = p + n;
    while (q < e) {
        const char *nl = memchr(q, '\n', (size_t)(e - q));
        int len = (int)((nl ? nl : e) - q), at = 0;
        if (len && q[len - 1] == '\r') len--;
        do { at += len ? mono_cut(q + at, len - at, cols) : 0; rows++; } while (at < len);
        q = nl ? nl + 1 : e;
    }
    return rows;
}
