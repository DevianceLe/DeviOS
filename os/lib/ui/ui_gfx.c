/* ui_gfx.c -- the pixel work (built -O2): the ui.h drawing calls on a
 * ui_gc, text, icons, and the compositor's layer blits and soft shadows.
 * Pure functions over the buffers they are given: the compositor calls the
 * blit/shadow helpers from every CPU at once (smp_run), each on its own rows. */
#include "ui_priv.h"
#include "font_tt.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"
#endif

/* ------------------------------------------------------------------ display scale The ui_* calls take
 * logical coordinates; with gfx_draw_pct != 100 each public call maps its rectangle to target pixels (edges
 * with gfx_px, so neighbours still meet; thicknesses and radii with gfx_pw) and runs again on target pixels
 * (gfx_raw), so calls inside it are not scaled twice.  Only toolkit programs draw scaled, from their UI
 * thread; at 100 every path is the one from before. */
int gfx_draw_pct = 100;
int ui_scale_draws = 1;
static int gfx_raw;
static int sess_pct = 100, sess_read;
#define SC() (gfx_draw_pct != 100 && !gfx_raw)
#define RAW(call) do { gfx_raw++; call; gfx_raw--; } while (0)

int gfx_px(int v)
{
    if (gfx_draw_pct == 100) return v;
    long p = (long)v * gfx_draw_pct;
    return (int)(p >= 0 ? p / 100 : -((-p + 99) / 100));
}

int gfx_lx(int p)
{
    if (gfx_draw_pct == 100) return p;
    long v = (long)p * 100;
    return (int)(v >= 0 ? v / gfx_draw_pct : -((-v + gfx_draw_pct - 1) / gfx_draw_pct));
}

int gfx_pw(int v)
{
    if (gfx_draw_pct == 100 || v <= 0) return v;
    int p = (v * gfx_draw_pct + 50) / 100;
    return p < 1 ? 1 : p;
}

static void sc_rect(int *x, int *y, int *w, int *h)
{
    int x0 = gfx_px(*x), y0 = gfx_px(*y);
    *w = gfx_px(*x + *w) - x0;
    *h = gfx_px(*y + *h) - y0;
    *x = x0;
    *y = y0;
}

static int scale_clamp(int pct)
{
    if (pct < 100) return 100;
    if (pct > 200) return 200;
    return pct;
}

static int scale_parse(const char *b)
{
    int v = 0, n = 0;
    while (*b == ' ' || *b == '\t') b++;
    while (*b >= '0' && *b <= '9' && n < 4) { v = v * 10 + (*b++ - '0'); n++; }
    return n ? v : 0;
}

static int scale_file(const char *path)
{
    void *data = 0;
    size_t len = 0;
    if (vfs_read_all(path, &data, &len, 64) || !data) return 0;
    char b[16];
    size_t k = len < sizeof b - 1 ? len : sizeof b - 1;
    memcpy(b, data, k);
    b[k] = 0;
    kmfree(data);
    return scale_parse(b);
}

int ui_scale_read(void)
{
    int v = 0;
#ifdef UI_BACKEND_WAYLAND
    const char *e = dv_getenv("DV_SCALE");
    if (e) v = scale_parse(e);
#endif
    if (!v) v = scale_file(UI_SCALE_FILE);
    if (!v) v = scale_file(UI_SCALE_MACHINE);
    return v ? scale_clamp(v) : 100;
}

int ui_scale(void)
{
    return sess_pct;
}

void ui_set_scale(int pct)
{
    sess_pct = scale_clamp(pct);
    sess_read = 1;
    gfx_draw_pct = ui_scale_draws ? sess_pct : 100;
}

int ui_scale_poll(void)
{
    static uint64_t last;
    uint64_t now = clock_ms();
    if (last && now - last < 1000) return 0;
    last = now;
    int v = scale_file(UI_SCALE_FILE);
    if (!v) return 0;
    v = scale_clamp(v);
    if (v == sess_pct) return 0;
    ui_set_scale(v);
    return 1;
}

int ui_scale_write(int pct)
{
    char b[8];
    int n = ksnprintf(b, sizeof b, "%d\n", scale_clamp(pct));
    int e = vfs_write_all(UI_SCALE_MACHINE, b, (size_t)n);
    vfs_mkdir_p("/run/devios", 0755);
    int e2 = vfs_write_all(UI_SCALE_FILE, b, (size_t)n);
    return e ? e : e2;
}

/* ------------------------------------------------------------------ gc */
void gfx_gc_init(ui_gc *g, uint32_t *px, int stride, int w, int h, int argb)
{
    g->px = px;
    g->stride = stride;
    g->bw = w;
    g->bh = h;
    g->ox = g->oy = 0;
    g->clip.x = 0; g->clip.y = 0; g->clip.w = w; g->clip.h = h;
    g->argb = argb;
    g->depth = 0;
}

int ui_rect_isect(struct ui_rect *o, const struct ui_rect *a, const struct ui_rect *b)
{
    int x0 = a->x > b->x ? a->x : b->x, y0 = a->y > b->y ? a->y : b->y;
    int x1 = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;
    o->x = x0; o->y = y0; o->w = x1 - x0; o->h = y1 - y0;
    if (o->w <= 0 || o->h <= 0) { o->w = o->h = 0; return 0; }
    return 1;
}

void ui_rect_union(struct ui_rect *a, const struct ui_rect *b)
{
    if (b->w <= 0 || b->h <= 0) return;
    if (a->w <= 0 || a->h <= 0) { *a = *b; return; }
    int x0 = a->x < b->x ? a->x : b->x, y0 = a->y < b->y ? a->y : b->y;
    int x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    a->x = x0; a->y = y0; a->w = x1 - x0; a->h = y1 - y0;
}

int ui_rect_hit(const struct ui_rect *r, int x, int y)
{
    return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

void gfx_gc_clip(ui_gc *g, int x, int y, int w, int h)
{
    struct ui_rect r = { x, y, w, h };
    ui_rect_isect(&g->clip, &g->clip, &r);
}

/* narrow the clip to a rect in gc (logical) coordinates */
void gfx_gc_clip_l(ui_gc *g, int x, int y, int w, int h)
{
    if (SC()) sc_rect(&x, &y, &w, &h);
    gfx_gc_clip(g, g->ox + x, g->oy + y, w, h);
}

void ui_push(ui_gc *g, int x, int y, int w, int h)
{
    if (SC()) sc_rect(&x, &y, &w, &h);
    if (g->depth < 8) {
        g->st[g->depth].ox = g->ox;
        g->st[g->depth].oy = g->oy;
        g->st[g->depth].clip = g->clip;
    }
    g->depth++;
    g->ox += x;
    g->oy += y;
    gfx_gc_clip(g, g->ox, g->oy, w, h);
}

void ui_pop(ui_gc *g)
{
    if (g->depth <= 0) return;
    g->depth--;
    if (g->depth < 8) {
        g->ox = g->st[g->depth].ox;
        g->oy = g->st[g->depth].oy;
        g->clip = g->st[g->depth].clip;
    }
}

uint32_t *ui_gc_pixels(ui_gc *g, int *stride, int *x0, int *y0, struct ui_rect *clip)
{
    if (stride) *stride = g->stride;
    if (x0) *x0 = g->ox;
    if (y0) *y0 = g->oy;
    if (clip) *clip = g->clip;
    return g->px;
}

/* ------------------------------------------------------------------ colour */
uint32_t gfx_lerp(uint32_t a, uint32_t b, int t)
{
    uint32_t o = 0;
    for (int s = 0; s < 32; s += 8) {
        int x = (int)(a >> s & 255), y = (int)(b >> s & 255);
        o |= (uint32_t)(x + ((y - x) * t >> 8)) << s;
    }
    return o;
}

uint32_t gfx_alpha(uint32_t c, int a)
{
    uint32_t ca = (c >> 24) * (uint32_t)a >> 8;
    return (c & 0xFFFFFF) | ca << 24;
}

/* blend colour c (rgb) with weight a (0..256) into *p */
static inline void put(const ui_gc *g, uint32_t *p, uint32_t c, int a)
{
    if (a <= 0) return;
    if (!g->argb) {
        *p = a >= 256 ? (c & 0xFFFFFF) : gfx_mix(*p, c, a);
        return;
    }
    uint32_t d = *p;
    int da = (int)(d >> 24);
    int sa = a >= 256 ? 255 : a * 255 >> 8;
    int oa = sa + (da * (255 - sa) + 127) / 255;
    if (oa <= 0) { *p = 0; return; }
    uint32_t o = (uint32_t)oa << 24;
    for (int s = 0; s < 24; s += 8) {
        int sc = (int)(c >> s & 255), dc = (int)(d >> s & 255);
        int v = (sc * sa + dc * da * (255 - sa) / 255) / oa;
        o |= (uint32_t)(v > 255 ? 255 : v) << s;
    }
    *p = o;
}

static inline int a256(uint32_t c) { int a = (int)(c >> 24); return a + (a >> 7); }

/* the clipped target rectangle for (x,y,w,h) in gc coordinates */
static int crect(const ui_gc *g, int x, int y, int w, int h, struct ui_rect *o)
{
    struct ui_rect r = { g->ox + x, g->oy + y, w, h };
    return ui_rect_isect(o, &r, &g->clip);
}

/* set pixels (no blending): clears a translucent surface before a repaint */
void gfx_clear(ui_gc *g, int x, int y, int w, int h, uint32_t v)
{
    struct ui_rect r;
    if (SC()) sc_rect(&x, &y, &w, &h);
    if (!crect(g, x, y, w, h, &r)) return;
    if (!g->argb) v &= 0xFFFFFF;
    for (int j = 0; j < r.h; j++) {
        uint32_t *p = g->px + (r.y + j) * g->stride + r.x;
        for (int i = 0; i < r.w; i++) p[i] = v;
    }
}

void ui_fill(ui_gc *g, int x, int y, int w, int h, ui_color c)
{
    struct ui_rect r;
    int a = a256(c);
    if (SC()) sc_rect(&x, &y, &w, &h);
    if (!a || !crect(g, x, y, w, h, &r)) return;
    if (a >= 256 && !g->argb) {
        uint32_t v = c & 0xFFFFFF;
        for (int j = 0; j < r.h; j++) {
            uint32_t *p = g->px + (r.y + j) * g->stride + r.x;
            for (int i = 0; i < r.w; i++) p[i] = v;
        }
        return;
    }
    if (g->argb && a >= 256) {
        for (int j = 0; j < r.h; j++) {
            uint32_t *p = g->px + (r.y + j) * g->stride + r.x;
            for (int i = 0; i < r.w; i++) p[i] = c;
        }
        return;
    }
    for (int j = 0; j < r.h; j++) {
        uint32_t *p = g->px + (r.y + j) * g->stride + r.x;
        for (int i = 0; i < r.w; i++) put(g, p + i, c, a);
    }
}

/* ------------------------------------------------------------------ corners */
#define CORNER_MAX 40
static uint8_t *corner_tab[CORNER_MAX + 1];
static uint8_t corner_mem[CORNER_MAX * (CORNER_MAX + 1) * (2 * CORNER_MAX + 1) / 6 + 64];
static int corner_used;
static kspinlock corner_lock = KSPINLOCK_INIT;

const uint8_t *gfx_corner(int r)
{
    if (r <= 0) return 0;
    if (r > CORNER_MAX) r = CORNER_MAX;
    if (corner_tab[r]) return corner_tab[r];
    kspin_lock(&corner_lock);
    if (!corner_tab[r]) {
        uint8_t *t = corner_mem + corner_used;
        int R = r * 16;
        for (int j = 0; j < r; j++)
            for (int i = 0; i < r; i++) {
                int n = 0;
                for (int sj = 0; sj < 8; sj++)
                    for (int si = 0; si < 8; si++) {
                        int dx = i * 16 + si * 2 + 1 - R, dy = j * 16 + sj * 2 + 1 - R;
                        if (dx * dx + dy * dy <= R * R) n++;
                    }
                t[j * r + i] = (uint8_t)(n * 255 / 64);
            }
        corner_used += r * r;
        __atomic_store_n(&corner_tab[r], t, __ATOMIC_RELEASE);
    }
    kspin_unlock(&corner_lock);
    return corner_tab[r];
}

/* coverage (0..255) of pixel (i, j) of a w x h rounded rect with radius r */
static inline int rr_cov(const uint8_t *T, int r, int w, int h, int i, int j)
{
    int ci, cj;
    if (i < r) ci = i; else if (i >= w - r) ci = w - 1 - i; else ci = -1;
    if (j < r) cj = j; else if (j >= h - r) cj = h - 1 - j; else cj = -1;
    if (ci < 0 || cj < 0) return 255;
    return T[cj * r + ci];
}

void ui_fill_round(ui_gc *g, int x, int y, int w, int h, int r, ui_color c)
{
    if (SC()) { sc_rect(&x, &y, &w, &h); RAW(ui_fill_round(g, x, y, w, h, gfx_pw(r), c)); return; }
    struct ui_rect cr;
    int a = a256(c);
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r > CORNER_MAX) r = CORNER_MAX;
    if (r <= 0) { ui_fill(g, x, y, w, h, c); return; }
    if (!a || !crect(g, x, y, w, h, &cr)) return;
    const uint8_t *T = gfx_corner(r);
    int X = g->ox + x, Y = g->oy + y;
    for (int ty = cr.y; ty < cr.y + cr.h; ty++) {
        int j = ty - Y;
        uint32_t *row = g->px + ty * g->stride;
        int corner_row = j < r || j >= h - r;
        if (!corner_row) {
            if (a >= 256 && !g->argb) {
                uint32_t v = c & 0xFFFFFF;
                for (int tx = cr.x; tx < cr.x + cr.w; tx++) row[tx] = v;
            } else for (int tx = cr.x; tx < cr.x + cr.w; tx++) put(g, row + tx, c, a);
            continue;
        }
        for (int tx = cr.x; tx < cr.x + cr.w; tx++) {
            int i = tx - X;
            int cov = rr_cov(T, r, w, h, i, j);
            if (cov) put(g, row + tx, c, cov == 255 ? a : (cov * a) >> 8);
        }
    }
}

void ui_frame(ui_gc *g, int x, int y, int w, int h, int t, ui_color c)
{
    if (SC()) { sc_rect(&x, &y, &w, &h); RAW(ui_frame(g, x, y, w, h, gfx_pw(t), c)); return; }
    if (t <= 0) return;
    ui_fill(g, x, y, w, t, c);
    ui_fill(g, x, y + h - t, w, t, c);
    ui_fill(g, x, y + t, t, h - 2 * t, c);
    ui_fill(g, x + w - t, y + t, t, h - 2 * t, c);
}

void ui_frame_round(ui_gc *g, int x, int y, int w, int h, int r, int t, ui_color c)
{
    if (SC()) { sc_rect(&x, &y, &w, &h); RAW(ui_frame_round(g, x, y, w, h, gfx_pw(r), gfx_pw(t), c)); return; }
    struct ui_rect cr;
    int a = a256(c);
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r > CORNER_MAX) r = CORNER_MAX;
    if (r <= t) { ui_frame(g, x, y, w, h, t, c); return; }
    if (!a || !crect(g, x, y, w, h, &cr)) return;
    const uint8_t *TO = gfx_corner(r), *TI = gfx_corner(r - t);
    int ri = r - t, X = g->ox + x, Y = g->oy + y;
    for (int ty = cr.y; ty < cr.y + cr.h; ty++) {
        int j = ty - Y;
        uint32_t *row = g->px + ty * g->stride;
        for (int tx = cr.x; tx < cr.x + cr.w; tx++) {
            int i = tx - X;
            if (j >= r && j < h - r && i >= t && i < w - t) { tx = X + w - t - 1; continue; }   /* nothing inside: on to the right edge */
            int outer = rr_cov(TO, r, w, h, i, j);
            int inner;
            int ii = i - t, jj = j - t, iw = w - 2 * t, ih = h - 2 * t;
            if (ii < 0 || jj < 0 || ii >= iw || jj >= ih) inner = 0;
            else inner = rr_cov(TI, ri, iw, ih, ii, jj);
            int cov = outer - inner;
            if (cov > 0) put(g, row + tx, c, cov >= 255 ? a : (cov * a) >> 8);
            else if (j >= t && j < h - t && i == t - 1 + 1 && 0) break;
        }
    }
}

/* paint the area outside a rounded rect (inside its bounding box) with
 * `outside`, AA at the edge: used to cut a surface's corners to a colour */
void gfx_round_corners(ui_gc *g, int x, int y, int w, int h, int r, uint32_t outside)
{
    if (SC()) { sc_rect(&x, &y, &w, &h); r = gfx_pw(r); }
    if (r <= 0) return;
    if (r > CORNER_MAX) r = CORNER_MAX;
    const uint8_t *T = gfx_corner(r);
    for (int q = 0; q < 4; q++) {
        int bx = q & 1 ? x + w - r : x, by = q & 2 ? y + h - r : y;
        for (int j = 0; j < r; j++)
            for (int i = 0; i < r; i++) {
                int ci = q & 1 ? r - 1 - i : i, cj = q & 2 ? r - 1 - j : j;
                int cov = 255 - T[cj * r + ci];
                if (!cov) continue;
                int tx = g->ox + bx + i, ty = g->oy + by + j;
                if (tx < g->clip.x || ty < g->clip.y || tx >= g->clip.x + g->clip.w || ty >= g->clip.y + g->clip.h)
                    continue;
                put(g, g->px + ty * g->stride + tx, outside, cov + (cov >> 7));
            }
    }
}

void ui_gradient(ui_gc *g, int x, int y, int w, int h, ui_color top, ui_color bottom)
{
    struct ui_rect r;
    if (SC()) sc_rect(&x, &y, &w, &h);
    if (h <= 0 || !crect(g, x, y, w, h, &r)) return;
    int Y = g->oy + y;
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        int t = h > 1 ? (ty - Y) * 256 / (h - 1) : 0;
        uint32_t c = gfx_lerp(top, bottom, t);
        int a = a256(c);
        uint32_t *p = g->px + ty * g->stride;
        if (a >= 256 && !g->argb) { uint32_t v = c & 0xFFFFFF; for (int tx = r.x; tx < r.x + r.w; tx++) p[tx] = v; }
        else for (int tx = r.x; tx < r.x + r.w; tx++) put(g, p + tx, c, a);
    }
}

void gfx_hgradient(ui_gc *g, int x, int y, int w, int h, ui_color left, ui_color right)
{
    struct ui_rect r;
    if (SC()) sc_rect(&x, &y, &w, &h);
    if (w <= 0 || !crect(g, x, y, w, h, &r)) return;
    int X = g->ox + x;
    for (int tx = r.x; tx < r.x + r.w; tx++) {
        int t = w > 1 ? (tx - X) * 256 / (w - 1) : 0;
        uint32_t c = gfx_lerp(left, right, t);
        int a = a256(c);
        for (int ty = r.y; ty < r.y + r.h; ty++) put(g, g->px + ty * g->stride + tx, c, a);
    }
}

static uint32_t isqrt64(uint64_t v)
{
    uint64_t r = 0, b = (uint64_t)1 << 62;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
        b >>= 2;
    }
    return (uint32_t)r;
}

/* AA disc: centre (cx2/2, cy2/2), radius r2/2, in half pixels */
void gfx_circle(ui_gc *g, int cx2, int cy2, int r2, ui_color c)
{
    gfx_ring(g, cx2, cy2, r2, 0, c);
}

/* AA ring of thickness t2/2 (0 = filled disc) */
void gfx_ring(ui_gc *g, int cx2, int cy2, int r2, int t2, ui_color c)
{
    if (SC()) {
        cx2 = cx2 * gfx_draw_pct / 100; cy2 = cy2 * gfx_draw_pct / 100; r2 = r2 * gfx_draw_pct / 100;
        if (t2 > 0) { t2 = t2 * gfx_draw_pct / 100; if (t2 < 1) t2 = 1; }
        RAW(gfx_ring(g, cx2, cy2, r2, t2, c));
        return;
    }
    int a = a256(c);
    int x0 = (cx2 - r2) / 2 - 1, y0 = (cy2 - r2) / 2 - 1, x1 = (cx2 + r2) / 2 + 2, y1 = (cy2 + r2) / 2 + 2;
    struct ui_rect cr;
    if (!a || !crect(g, x0, y0, x1 - x0, y1 - y0, &cr)) return;
    int R = r2 * 8, Ri = (r2 - t2) * 8;       /* radii in 1/16 px */
    for (int ty = cr.y; ty < cr.y + cr.h; ty++)
        for (int tx = cr.x; tx < cr.x + cr.w; tx++) {
            int px = (tx - g->ox) * 16 + 8 - cx2 * 8, py = (ty - g->oy) * 16 + 8 - cy2 * 8;
            int d = (int)isqrt64((uint64_t)((int64_t)px * px + (int64_t)py * py));
            int cov = R - d + 8;                 /* 16 = fully inside */
            if (cov > 16) cov = 16;
            if (t2 > 0) {
                int ci = d - Ri + 8;
                if (ci > 16) ci = 16;
                if (ci < cov) cov = ci;
            }
            if (cov <= 0) continue;
            put(g, g->px + ty * g->stride + tx, c, cov * a >> 4);
        }
}

/* 1 px anti-aliased line (Wu) */
void ui_line(ui_gc *g, int x0, int y0, int x1, int y1, ui_color c)
{
    if (SC()) {
        if (x0 == x1 || y0 == y1) {              /* a rule: the logical pixel row/column, so it thickens */
            int x = x0 < x1 ? x0 : x1, y = y0 < y1 ? y0 : y1;
            ui_fill(g, x, y, (x1 > x0 ? x1 - x0 : x0 - x1) + 1, (y1 > y0 ? y1 - y0 : y0 - y1) + 1, c);
            return;
        }
        int t = gfx_pw(1), steep = (y1 > y0 ? y1 - y0 : y0 - y1) > (x1 > x0 ? x1 - x0 : x0 - x1);
        x0 = gfx_px(x0); y0 = gfx_px(y0); x1 = gfx_px(x1); y1 = gfx_px(y1);
        gfx_raw++;
        for (int k = 0; k < t; k++) {
            if (steep) ui_line(g, x0 + k, y0, x1 + k, y1, c);
            else ui_line(g, x0, y0 + k, x1, y1 + k, c);
        }
        gfx_raw--;
        return;
    }
    int a = a256(c);
    int dx = x1 - x0, dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    if (!a) return;
    if (!dx || !dy) {
        int x = dx < 0 ? x1 : x0, y = dy < 0 ? y1 : y0;
        ui_fill(g, x, y, adx + 1, ady + 1, c);
        return;
    }
#define PLOT(px_, py_, w_) do { int X_ = g->ox + (px_), Y_ = g->oy + (py_); \
        if (X_ >= g->clip.x && Y_ >= g->clip.y && X_ < g->clip.x + g->clip.w && Y_ < g->clip.y + g->clip.h) \
            put(g, g->px + Y_ * g->stride + X_, c, (w_) * a >> 8); } while (0)
    if (adx >= ady) {
        if (x1 < x0) { int t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
        int grad = ((y1 - y0) << 16) / (x1 - x0);
        int yf = y0 << 16;
        for (int x = x0; x <= x1; x++) {
            int yi = yf >> 16, f = (yf >> 8) & 255;
            PLOT(x, yi, 256 - f);
            PLOT(x, yi + 1, f);
            yf += grad;
        }
    } else {
        if (y1 < y0) { int t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
        int grad = ((x1 - x0) << 16) / (y1 - y0);
        int xf = x0 << 16;
        for (int y = y0; y <= y1; y++) {
            int xi = xf >> 16, f = (xf >> 8) & 255;
            PLOT(xi, y, 256 - f);
            PLOT(xi + 1, y, f);
            xf += grad;
        }
    }
#undef PLOT
}

/* thick strokes for glyph-like marks: a run of discs along the segment */
static void stroke(ui_gc *g, int x0_2, int y0_2, int x1_2, int y1_2, int w2, ui_color c)
{
    int dx = x1_2 - x0_2, dy = y1_2 - y0_2;
    int len = (int)isqrt64((uint64_t)((int64_t)dx * dx + (int64_t)dy * dy));
    int steps = len / 1 + 1;
    for (int k = 0; k <= steps; k++) {
        int px = x0_2 + dx * k / steps, py = y0_2 + dy * k / steps;
        gfx_circle(g, px, py, w2 / 2, c);
    }
}

void gfx_check(ui_gc *g, int x, int y, int s, ui_color c)
{
    if (SC()) { RAW(gfx_check(g, gfx_px(x), gfx_px(y), gfx_pw(s), c)); return; }
    /* a tick in an s x s box, coordinates in half pixels */
    int w2 = s >= 14 ? 4 : 3;
    int ax = 2 * x + s * 2 * 22 / 100, ay = 2 * y + s * 2 * 52 / 100;
    int bx = 2 * x + s * 2 * 42 / 100, by = 2 * y + s * 2 * 72 / 100;
    int cx = 2 * x + s * 2 * 78 / 100, cy = 2 * y + s * 2 * 30 / 100;
    /* lines of discs would blend repeatedly; draw into a mask instead */
    uint8_t m[40 * 40];
    if (s > 40) s = 40;
    for (int i = 0; i < s * s; i++) m[i] = 0;
    for (int seg = 0; seg < 2; seg++) {
        int x0 = seg ? bx : ax, y0 = seg ? by : ay, x1 = seg ? cx : bx, y1 = seg ? cy : by;
        for (int j = 0; j < s; j++)
            for (int i = 0; i < s; i++) {
                int px = (2 * (x + i) + 1) * 8, py = (2 * (y + j) + 1) * 8;   /* 1/16 px */
                int X0 = x0 * 8, Y0 = y0 * 8, X1 = x1 * 8, Y1 = y1 * 8;
                int64_t vx = X1 - X0, vy = Y1 - Y0, wx = px - X0, wy = py - Y0;
                int64_t l2 = vx * vx + vy * vy, t = l2 ? (wx * vx + wy * vy) * 1024 / l2 : 0;
                if (t < 0) t = 0;
                if (t > 1024) t = 1024;
                int64_t qx = X0 + vx * t / 1024 - px, qy = Y0 + vy * t / 1024 - py;
                int d = (int)isqrt64((uint64_t)(qx * qx + qy * qy));
                int cov = (w2 * 4 - d + 8) * 16;
                if (cov > 255) cov = 255;
                if (cov > m[j * s + i]) m[j * s + i] = (uint8_t)(cov < 0 ? 0 : cov);
            }
    }
    int a = a256(c);
    for (int j = 0; j < s; j++)
        for (int i = 0; i < s; i++) {
            int v = m[j * s + i];
            if (!v) continue;
            int X = g->ox + x + i, Y = g->oy + y + j;
            if (X < g->clip.x || Y < g->clip.y || X >= g->clip.x + g->clip.w || Y >= g->clip.y + g->clip.h) continue;
            put(g, g->px + Y * g->stride + X, c, (v + (v >> 7)) * a >> 8);
        }
}

void gfx_chevron(ui_gc *g, int cx, int cy, int s, int dir, ui_color c)
{
    if (SC()) { RAW(gfx_chevron(g, gfx_px(cx), gfx_px(cy), gfx_pw(s), dir, c)); return; }
    /* two AA lines meeting at a point, doubled for weight (more at a larger scale) */
    int h = s / 2, q = s / 4, nk = gfx_draw_pct != 100 && s >= 20 ? 3 : 2;
    for (int k = 0; k < nk; k++) {
        if (dir == 0) { ui_line(g, cx - h, cy - q + k, cx, cy + q + k, c); ui_line(g, cx, cy + q + k, cx + h, cy - q + k, c); }
        else if (dir == 1) { ui_line(g, cx - h, cy + q - k, cx, cy - q - k, c); ui_line(g, cx, cy - q - k, cx + h, cy + q - k, c); }
        else if (dir == 2) { ui_line(g, cx - q + k, cy - h, cx + q + k, cy, c); ui_line(g, cx + q + k, cy, cx - q + k, cy + h, c); }
        else { ui_line(g, cx + q - k, cy - h, cx - q - k, cy, c); ui_line(g, cx - q - k, cy, cx + q - k, cy + h, c); }
    }
    (void)stroke;
}

/* ------------------------------------------------------------------ text */
int ui_utf8_next(const char *s, int n, int *i)
{
    uint32_t cp;
    int k = utf8_decode(s + *i, (size_t)(n - *i), &cp);
    if (k <= 0) k = 1;
    *i += k;
    return (int)cp;
}

static inline int slen(const char *s, int n) { return n < 0 ? (int)strlen(s) : n; }

/* (unicode; docs/fonts.md) A character the face lacks comes from the fallback chain (lib/ui/font_fb.c):
 * other installed fonts by coverage, colour emoji, and a box only when no font has it.  Text is measured, drawn and
 * cut a character (cluster) at a time: a letter with its marks, an emoji with its variation selector, skin tone and
 * joiners, a flag.  ASCII and what the face has go the way they always went. */
#define TEXT_COLD __attribute__((noinline, cold))          /* out of the way of the ASCII loops */
static TEXT_COLD int text_cluster_w(const struct font *f, const char *s, int len);
static TEXT_COLD int text_cluster_draw(ui_gc *g, const struct font *f, int x, int y, const char *s, int len, ui_color c);

/* a code point the face has no glyph for: the fallback chain's width, or a box's */
static TEXT_COLD int text_cp_missing_w(const struct font *f, uint32_t cp)
{
    if (cp < 0x20 || cp == 0x7F) return f->px * 6 / 10 + 2;
    char u[4];
    return text_cluster_w(f, u, utf8_encode(cp, u));
}

int gfx_text_width_cp(const struct font *f, uint32_t cp)
{
    if (cp == '\t') { const struct font_glyph *sp = font_glyph(f, ' '); return sp ? sp->adv * 4 : 16; }
    const struct font_glyph *gl = font_glyph(f, cp);
    if (gl) return gl->adv;
    return text_cp_missing_w(f, cp);
}

/* the character (cluster) at s[*i] of n bytes: its width; *i moves past it */
static int text_next_w(const struct font *f, const char *s, int n, int *i)
{
    int j = *i;
    if ((unsigned char)s[j] < 0x80 && (j + 1 >= n || (unsigned char)s[j + 1] < 0x80)) {
        *i = j + 1;
        return gfx_text_width_cp(f, (unsigned char)s[j]);
    }
    int e = fx_cluster_end(s, n, j);
    uint32_t cp;
    *i = e;
    if (utf8_decode(s + j, (size_t)(e - j), &cp) == e - j) return gfx_text_width_cp(f, cp);
    return text_cluster_w(f, s + j, e - j);
}

int ui_font_height(const struct font *f) { return f->line_h; }
int ui_font_ascent(const struct font *f) { return f->ascent; }

int ui_text_width(const struct font *f, const char *s, int n)
{
    int w = 0, i = 0;
    n = slen(s, n);
    while (i < n) {
        unsigned char b = (unsigned char)s[i];
        if (b == '\n') break;
        if (b < 0x80 && (i + 1 >= n || (unsigned char)s[i + 1] < 0x80)) { w += gfx_text_width_cp(f, b); i++; continue; }
        w += text_next_w(f, s, n, &i);
    }
    return w;
}

int ui_text_fit(const struct font *f, const char *s, int n, int max_w)
{
    int w = 0, i = 0;
    n = slen(s, n);
    while (i < n) {                                  /* whole characters only: never inside one, nor between an emoji and its joiners */
        int j = i;
        int cw = text_next_w(f, s, n, &j);
        if (w + cw > max_w) break;
        w += cw;
        i = j;
    }
    return i;
}

/* a glyph's coverage at target (X, Y), enlarged to tw x th when they differ from its size (no larger face) */
static void glyph_blit(ui_gc *g, const struct font *f, const struct font_glyph *gl, int X, int Y, int tw, int th,
                       int fake_bold, ui_color c)
{
    int a = a256(c);
    const uint8_t *cov = f->a + gl->off;
    int cx0 = g->clip.x, cy0 = g->clip.y, cx1 = g->clip.x + g->clip.w, cy1 = g->clip.y + g->clip.h;
    if (!(X < cx1 && Y < cy1 && X + tw + fake_bold > cx0 && Y + th > cy0)) return;
    for (int j = 0; j < th; j++) {
        int ty = Y + j;
        if (ty < cy0 || ty >= cy1) continue;
        uint32_t *row = g->px + ty * g->stride;
        const uint8_t *cr = cov + (th == gl->h ? j : j * gl->h / th) * gl->w;
        for (int i = 0; i < tw + fake_bold; i++) {
            int si = tw == gl->w ? i : i * gl->w / tw;
            int v = i < tw ? cr[si] : 0;
            if (fake_bold && i > 0) { int pi = tw == gl->w ? i - 1 : (i - 1) * gl->w / tw; if (cr[pi] > v) v = cr[pi]; }
            int tx = X + i;
            if (!v || tx < cx0 || tx >= cx1) continue;
            put(g, row + tx, c, (v + (v >> 7)) * a >> 8);
        }
    }
}

/* the box of a character no font has */
static TEXT_COLD int text_box(ui_gc *g, const struct font *f, int x, int y, ui_color c)
{
    int bw = f->px * 6 / 10 + 2;
    ui_frame(g, x + 1, y + f->ascent - f->px * 7 / 10, bw - 2, f->px * 7 / 10, 1, c);
    return x + bw;
}

/* a fallback glyph's coverage, or its colours (emoji: blended with the text colour's alpha), top-left at target (X, Y) */
static TEXT_COLD void fx_blit(ui_gc *g, const struct tt_bitmap *b, int X, int Y, ui_color c)
{
    int a = a256(c);
    int cx0 = g->clip.x, cy0 = g->clip.y, cx1 = g->clip.x + g->clip.w, cy1 = g->clip.y + g->clip.h;
    if (!(X < cx1 && Y < cy1 && X + b->w > cx0 && Y + b->h > cy0)) return;
    for (int j = 0; j < b->h; j++) {
        int ty = Y + j;
        if (ty < cy0 || ty >= cy1) continue;
        uint32_t *row = g->px + ty * g->stride;
        int i0 = X < cx0 ? cx0 - X : 0, i1 = X + b->w > cx1 ? cx1 - X : b->w;
        if (b->color) {
            const uint32_t *sp = b->px + (size_t)j * (size_t)b->w;
            for (int i = i0; i < i1; i++) {
                int sa = (int)(sp[i] >> 24);
                if (sa) put(g, row + X + i, sp[i], (sa + (sa >> 7)) * a >> 8);
            }
        } else {
            const uint8_t *cr = b->cov + (size_t)j * (size_t)b->w;
            for (int i = i0; i < i1; i++) {
                int v = cr[i];
                if (v) put(g, row + X + i, c, (v + (v >> 7)) * a >> 8);
            }
        }
    }
}

static int piece_w(const struct font *f, const struct fx_piece *p)
{
    if (p->kind == FXP_PACK) {
        const struct font_glyph *gl = font_glyph(f, p->cp);
        return gl ? gl->adv : gfx_text_width_cp(f, p->cp);   /* only \t \n \r come here without a glyph */
    }
    if (p->kind == FXP_FONT) return fx_advance(f, p, 0);
    if (p->kind == FXP_BOX) return f->px * 6 / 10 + 2;
    return 0;
}

static TEXT_COLD int text_cluster_w(const struct font *f, const char *s, int len)
{
    struct fx_piece p[FX_PIECES];
    int k = fx_resolve(f, s, len, p), w = 0;
    for (int i = 0; i < k; i++) w += piece_w(f, &p[i]);
    return w;
}

static TEXT_COLD int text_cluster_draw(ui_gc *g, const struct font *f, int x, int y, const char *s, int len, ui_color c)
{
    struct fx_piece p[FX_PIECES];
    int k = fx_resolve(f, s, len, p);
    int bx0 = x, bslot = -1;                     /* the last base: where it starts, and its font (-1 the face's) */
    for (int i = 0; i < k; i++) {
        int x0 = x;
        if (p[i].kind == FXP_PACK) { x = gfx_text_cp(g, f, x, y, p[i].cp, c); bx0 = x0; bslot = -1; continue; }
        if (p[i].kind == FXP_BOX) { x = text_box(g, f, x, y, c); bx0 = x0; bslot = -1; continue; }
        if (p[i].kind != FXP_FONT) continue;
        int dx, adv = fx_advance(f, &p[i], &dx), em = SC() ? (f->px * gfx_draw_pct + 50) / 100 : f->px;
        fx_lock();
        const struct tt_bitmap *b = fx_glyph(&p[i], em);
        if (b && b->w && b->h) {
            int X, Y = SC() ? g->oy + gfx_px(y + f->ascent) + b->by : g->oy + y + f->ascent + b->by;
            if (!adv && i && bslot != p[i].slot && x > bx0)
                /* a mark on a base from another face (e + U+0301, the base from the interface face): its own place
                 * is made for its font's letters, so it goes centred over the base */
                X = SC() ? g->ox + (gfx_px(bx0) + gfx_px(x) - b->w) / 2 : g->ox + (bx0 + x - b->w) / 2;
            else X = SC() ? g->ox + gfx_px(x + dx) + b->bx : g->ox + x + dx + b->bx;
            fx_blit(g, b, X, Y, c);
        }
        fx_unlock();
        if (adv) { bx0 = x0; bslot = p[i].slot; }
        x += adv;
    }
    return x;
}

/* a code point the face has no glyph for: the fallback chain's, or a box */
static TEXT_COLD int text_cp_missing(ui_gc *g, const struct font *f, int x, int y, uint32_t cp, ui_color c)
{
    if (cp == '\t' || cp == '\n' || cp == '\r') return x + gfx_text_width_cp(f, cp);
    if (cp < 0x20 || cp == 0x7F) return text_box(g, f, x, y, c);
    char u[4];
    return text_cluster_draw(g, f, x, y, u, utf8_encode(cp, u), c);
}

int gfx_text_cp(ui_gc *g, const struct font *f, int x, int y, uint32_t cp, ui_color c)
{
    const struct font_glyph *gl = font_glyph(f, cp);
    int a = a256(c);
    if (!gl) return text_cp_missing(g, f, x, y, cp, c);
    if (SC()) {                                  /* logical pen and line; the glyph from the larger face */
        if (gl->w) {
            const struct font *hf = ui_font_hi(f);
            const struct font_glyph *hg = hf ? font_glyph(hf, cp) : 0;
            int fb = (f->flags & 0x80) != 0;
            if (hg && hg->w)
                glyph_blit(g, hf, hg, g->ox + gfx_px(x) + hg->bx, g->oy + gfx_px(y + f->ascent) - hf->ascent + hg->by,
                           hg->w, hg->h, fb ? gfx_pw(1) : 0, c);
            else if (!hg) {
                int X0 = gfx_px(x + gl->bx), Y0 = gfx_px(y + gl->by);
                glyph_blit(g, f, gl, g->ox + X0, g->oy + Y0, gfx_px(x + gl->bx + gl->w) - X0,
                           gfx_px(y + gl->by + gl->h) - Y0, fb, c);
            }
        }
        return x + gl->adv;
    }
    if (gl->w) {
        int X = g->ox + x + gl->bx, Y = g->oy + y + gl->by;
        const uint8_t *cov = f->a + gl->off;
        int cx0 = g->clip.x, cy0 = g->clip.y, cx1 = g->clip.x + g->clip.w, cy1 = g->clip.y + g->clip.h;
        if (X < cx1 && Y < cy1 && X + gl->w > cx0 && Y + gl->h > cy0) {
            int fake_bold = (f->flags & 0x80) != 0;
            for (int j = 0; j < gl->h; j++) {
                int ty = Y + j;
                if (ty < cy0 || ty >= cy1) continue;
                uint32_t *row = g->px + ty * g->stride;
                const uint8_t *cr = cov + j * gl->w;
                for (int i = 0; i < gl->w + fake_bold; i++) {
                    int v = i < gl->w ? cr[i] : 0;
                    if (fake_bold && i > 0 && cr[i - 1] > v) v = cr[i - 1];
                    int tx = X + i;
                    if (!v || tx < cx0 || tx >= cx1) continue;
                    put(g, row + tx, c, (v + (v >> 7)) * a >> 8);
                }
            }
        }
    }
    return x + gl->adv;
}

int gfx_text_n(ui_gc *g, const struct font *f, int x, int y, const char *s, int n, ui_color c)
{
    int i = 0;
    n = slen(s, n);
    int clip_r = g->clip.x + g->clip.w - g->ox;
    if (SC()) clip_r = gfx_lx(clip_r) + 1;
    while (i < n) {
        if (s[i] == '\n') break;
        if (x > clip_r) { x += text_next_w(f, s, n, &i); continue; }
        int j = i;
        if ((unsigned char)s[j] < 0x80 && (j + 1 >= n || (unsigned char)s[j + 1] < 0x80)) {
            i = j + 1;
            x = gfx_text_cp(g, f, x, y, (unsigned char)s[j], c);
            continue;
        }
        int e = fx_cluster_end(s, n, j);
        uint32_t cp;
        i = e;
        if (utf8_decode(s + j, (size_t)(e - j), &cp) == e - j) x = gfx_text_cp(g, f, x, y, cp, c);
        else x = text_cluster_draw(g, f, x, y, s + j, e - j, c);
    }
    return x;
}

int ui_text(ui_gc *g, const struct font *f, int x, int y, const char *s, int n, ui_color c)
{
    if (!f) f = &font_body;
    if (SC() ? gfx_px(y) >= g->clip.y + g->clip.h - g->oy || gfx_px(y + f->line_h) + 2 <= g->clip.y - g->oy
             : y >= g->clip.y + g->clip.h - g->oy || y + f->line_h <= g->clip.y - g->oy)
        return x + ui_text_width(f, s, n);
    return gfx_text_n(g, f, x, y, s, n, c);
}

static int line_x(struct ui_rect box, int w, uint32_t flags)
{
    if (flags & UI_ALIGN_CENTER) return box.x + (box.w - w) / 2;
    if (flags & UI_ALIGN_RIGHT) return box.x + box.w - w;
    return box.x;
}

int ui_text_box(ui_gc *g, const struct font *f, struct ui_rect box, const char *s, ui_color c, uint32_t flags)
{
    if (!f) f = &font_body;
    int n = (int)strlen(s), lh = f->line_h;
    if (!(flags & UI_TEXT_WRAP)) {
        int len = n;
        const char *nl = strchr(s, '\n');
        if (nl) len = (int)(nl - s);
        int w = ui_text_width(f, s, len);
        int y = box.y;
        if (flags & UI_VALIGN_MIDDLE) y = box.y + (box.h - lh) / 2;
        else if (flags & UI_VALIGN_BOTTOM) y = box.y + box.h - lh;
        if (w > box.w && (flags & UI_TEXT_ELLIPSIS)) {
            int ew = ui_text_width(f, "\xE2\x80\xA6", -1);
            int k = ui_text_fit(f, s, len, box.w - ew);
            int x = box.x;
            if (g) { x = ui_text(g, f, x, y, s, k, c); ui_text(g, f, x, y, "\xE2\x80\xA6", -1, c); }
        } else if (g) ui_text(g, f, line_x(box, w, flags), y, s, len, c);
        return lh;
    }
    /* word wrap: first count the lines, then draw them */
    int pass, lines = 0, total = 0;
    for (pass = 0; pass < 2; pass++) {
        int y = box.y;
        if (pass == 1) {
            if (flags & UI_VALIGN_MIDDLE) y = box.y + (box.h - total) / 2;
            else if (flags & UI_VALIGN_BOTTOM) y = box.y + box.h - total;
        }
        int i = 0;
        lines = 0;
        while (i <= n) {
            int start = i, last_space = -1, w = 0, j = i;
            while (j < n && s[j] != '\n') {
                int k = j, sp = s[j] == ' ';
                int cw = text_next_w(f, s, n, &k);
                if (w + cw > box.w && j > start) break;
                if (sp) last_space = j;
                w += cw;
                j = k;
            }
            int end = j, next = j;
            if (j < n && s[j] != '\n' && last_space > start) { end = last_space; next = last_space + 1; }
            else if (j < n && s[j] == '\n') next = j + 1;
            else if (j >= n) next = n + 1;
            if (pass == 1 && g) {
                int lw = ui_text_width(f, s + start, end - start);
                ui_text(g, f, line_x(box, lw, flags), y, s + start, end - start, c);
            }
            y += lh;
            lines++;
            i = next;
            if (next == n && (n == 0 || s[n - 1] != '\n')) break;
        }
        total = lines * lh;
        if (!g) break;
    }
    return total;
}

/* ------------------------------------------------------------------ images */
static inline uint32_t argb_over_rgb(uint32_t d, uint32_t s, int op)
{
    int a = (int)(s >> 24);
    a = (a + (a >> 7)) * op >> 8;
    return a >= 256 ? (s & 0xFFFFFF) : gfx_mix(d, s, a);
}

void ui_image(ui_gc *g, int x, int y, const struct image *img)
{
    struct ui_rect r;
    if (SC()) { if (img) ui_image_scaled(g, x, y, img->w, img->h, img); return; }
    if (!img || !img->px || !crect(g, x, y, img->w, img->h, &r)) return;
    int X = g->ox + x, Y = g->oy + y;
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        const uint32_t *s = img->px + (size_t)(ty - Y) * (size_t)img->stride + (r.x - X);
        uint32_t *d = g->px + ty * g->stride + r.x;
        if (!img->has_alpha && !g->argb) { for (int i = 0; i < r.w; i++) d[i] = s[i] & 0xFFFFFF; continue; }
        for (int i = 0; i < r.w; i++) {
            int a = (int)(s[i] >> 24);
            if (a) put(g, d + i, s[i], a + (a >> 7));
        }
    }
}

void ui_image_scaled(ui_gc *g, int x, int y, int w, int h, const struct image *img)
{
    struct ui_rect r;
    if (SC()) { sc_rect(&x, &y, &w, &h); RAW(ui_image_scaled(g, x, y, w, h, img)); return; }
    if (!img || !img->px || w <= 0 || h <= 0 || !crect(g, x, y, w, h, &r)) return;
    if (w == img->w && h == img->h) { ui_image(g, x, y, img); return; }
    int X = g->ox + x, Y = g->oy + y;
    int64_t stx = ((int64_t)img->w << 16) / w, sty = ((int64_t)img->h << 16) / h;
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        int64_t sy = (ty - Y) * sty + sty / 2 - 32768;
        if (sy < 0) sy = 0;
        int y0 = (int)(sy >> 16), fy = (int)(sy >> 8 & 255);
        int y1 = y0 + 1 < img->h ? y0 + 1 : y0;
        if (y0 >= img->h) y0 = y1 = img->h - 1;
        const uint32_t *r0 = img->px + (size_t)y0 * (size_t)img->stride, *r1 = img->px + (size_t)y1 * (size_t)img->stride;
        uint32_t *d = g->px + ty * g->stride;
        for (int tx = r.x; tx < r.x + r.w; tx++) {
            int64_t sx = (tx - X) * stx + stx / 2 - 32768;
            if (sx < 0) sx = 0;
            int x0 = (int)(sx >> 16), fx = (int)(sx >> 8 & 255);
            int x1 = x0 + 1 < img->w ? x0 + 1 : x0;
            if (x0 >= img->w) x0 = x1 = img->w - 1;
            uint32_t a = gfx_lerp(r0[x0], r0[x1], fx), b = gfx_lerp(r1[x0], r1[x1], fx);
            uint32_t s = gfx_lerp(a, b, fy);
            int al = (int)(s >> 24);
            if (!img->has_alpha) al = 255;
            if (al) put(g, d + tx, s, al + (al >> 7));
        }
    }
}

/* ------------------------------------------------------------------ icons */
static uint32_t *icon_px[ICON_TOTAL][4];     /* 16 24 32 48 */
static const int icon_sizes[4] = { 16, 24, 32, 48 };

/* the streams and palette come from ICON_PACK_PATH (icons.h) */
static void rle_decode(const uint8_t *p, const uint8_t *end, const uint32_t *pal, int n, uint32_t *out)
{
    int k = 0;
    while (k < n * n && p + 2 <= end) {
        int cnt = *p++, idx = *p++;
        uint32_t c = get_le32(pal + idx);
        while (cnt-- && k < n * n) out[k++] = c;
    }
    while (k < n * n) out[k++] = 0;
}

/* no icon file: a plain rounded tile in the desktop's purple, so every
 * place that draws an icon still shows something */
static void plain_icon(uint32_t *out, int n)
{
    int r = n / 5, in = n / 8;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            int dx = x < in + r ? in + r - x : x > n - 1 - in - r ? x - (n - 1 - in - r) : 0;
            int dy = y < in + r ? in + r - y : y > n - 1 - in - r ? y - (n - 1 - in - r) : 0;
            int inside = x >= in && x < n - in && y >= in && y < n - in && dx * dx + dy * dy <= r * r;
            out[y * n + x] = inside ? 0xF08E6BBFu : 0;
        }
}

/* area-averaging downscale with premultiplied alpha: sn x sn -> dn x dn */
static void box_down(const uint32_t *src, int sn, uint32_t *dst, int dn)
{
    for (int y = 0; y < dn; y++)
        for (int x = 0; x < dn; x++) {
            /* source span [x*sn/dn, (x+1)*sn/dn) in 1/256 units */
            int sx0 = x * sn * 256 / dn, sx1 = (x + 1) * sn * 256 / dn;
            int sy0 = y * sn * 256 / dn, sy1 = (y + 1) * sn * 256 / dn;
            uint64_t acc[4] = { 0, 0, 0, 0 }, wsum = 0;
            for (int j = sy0 >> 8; j < (sy1 + 255) >> 8 && j < sn; j++) {
                int wy = (j + 1) * 256 < sy1 ? (j + 1) * 256 : sy1;
                wy -= j * 256 > sy0 ? j * 256 : sy0;
                for (int i = sx0 >> 8; i < (sx1 + 255) >> 8 && i < sn; i++) {
                    int wx = (i + 1) * 256 < sx1 ? (i + 1) * 256 : sx1;
                    wx -= i * 256 > sx0 ? i * 256 : sx0;
                    uint64_t w = (uint64_t)(wx * wy);
                    uint32_t c = src[j * sn + i];
                    uint32_t a = c >> 24;
                    acc[3] += a * w;
                    acc[0] += (c >> 16 & 255) * a * w;
                    acc[1] += (c >> 8 & 255) * a * w;
                    acc[2] += (c & 255) * a * w;
                    wsum += w;
                }
            }
            uint32_t a = wsum ? (uint32_t)(acc[3] / wsum) : 0;
            uint32_t o = a << 24;
            if (acc[3]) {
                o |= (uint32_t)(acc[0] / acc[3]) << 16 | (uint32_t)(acc[1] / acc[3]) << 8 | (uint32_t)(acc[2] / acc[3]);
            }
            dst[y * dn + x] = o;
        }
}

void gfx_icons_init(void)
{
    void *data = 0;
    size_t len = 0;
    const uint8_t *b = 0, *pal = 0, *src = 0, *rle = 0, *end = 0;
    if (icon_px[1][0]) return;                                     /* once */
    int e = vfs_read_all(ICON_PACK_PATH, &data, &len, 1u << 20);
    if (!e) {
        b = (const uint8_t *)data;
        uint32_t nic = len >= 16 ? get_le32(b + 8) : 0, nrle = len >= 16 ? get_le32(b + 12) : 0;
        if (len >= 16 + 1024 && !memcmp(b, "DVIC", 4) && get_le32(b + 4) == 1 && nic >= ICON_TOTAL &&
            (uint64_t)16 + 1024 + (uint64_t)nic * 8 + nrle <= len) {
            pal = b + 16;
            src = pal + 1024;
            rle = src + (size_t)nic * 8;
            end = rle + nrle;
        }
    }
    if (!rle) ui_mk("ui: icons: no usable %s (%d): plain tiles", ICON_PACK_PATH, e);
    for (int i = 1; i < ICON_TOTAL; i++) {
        uint32_t *m = kmalloc((16 * 16 + 24 * 24 + 32 * 32 + 48 * 48) * 4);
        if (!m) break;
        icon_px[i][0] = m;
        icon_px[i][1] = m + 256;
        icon_px[i][2] = m + 256 + 576;
        icon_px[i][3] = m + 256 + 576 + 1024;
        uint32_t o48 = rle ? get_le32(src + i * 8) : 0, o16 = rle ? get_le32(src + i * 8 + 4) : 0;
        if (rle && o48 < (uint32_t)(end - rle) && o16 < (uint32_t)(end - rle)) {
            rle_decode(rle + o16, end, (const uint32_t *)pal, 16, icon_px[i][0]);
            rle_decode(rle + o48, end, (const uint32_t *)pal, 48, icon_px[i][3]);
        } else {
            plain_icon(icon_px[i][0], 16);
            plain_icon(icon_px[i][3], 48);
        }
        box_down(icon_px[i][3], 48, icon_px[i][1], 24);
        box_down(icon_px[i][3], 48, icon_px[i][2], 32);
    }
    kmfree(data);
}

int gfx_icon_symbolic(int icon)
{
    switch (icon) {
    case UI_ICON_VOLUME: case UI_ICON_BACK: case UI_ICON_FORWARD: case UI_ICON_RELOAD:
    case ICON_X_UP: case ICON_X_POWER: case ICON_X_RESTART: case ICON_X_SEARCH:
        return 1;
    }
    return 0;
}

static int size_slot(int size)
{
    if (size <= 16) return 0;
    if (size <= 24) return 1;
    if (size <= 32) return 2;
    return 3;
}

/* apps' own icons (ui_icon_add) as icon numbers from UI_ICON_DYN,
 * scaled once to the four sizes, so every ui_icon() caller (title bars, the
 * taskbar, the Start menu, lists, the switcher) draws them */
#define DYN_MAX 64
static uint32_t *dyn_px[DYN_MAX][4];
static struct image dyn_big[DYN_MAX];   /* display scale: a copy of its biggest source over 48 px (at most 256) */
static int ndyn;

/* the source closest to n (the smallest at least n, else the biggest), fitted
 * into an n x n square (centred, aspect kept); box filter down, bilinear up */
static int dyn_size(uint32_t *out, int n, const struct image *const *imgs, int nimg)
{
    const struct image *best = 0;
    for (int i = 0; i < nimg; i++) {
        const struct image *m = imgs[i];
        if (!m || !m->px || m->w <= 0 || m->h <= 0) continue;
        int ms = m->w > m->h ? m->w : m->h, bs = best ? (best->w > best->h ? best->w : best->h) : 0;
        if (!best || (ms >= n && (bs < n || ms < bs)) || (bs < n && ms > bs)) best = m;
    }
    if (!best) return -EINVAL;
    int w = n, h = n;
    if (best->w > best->h) h = n * best->h / best->w; else if (best->h > best->w) w = n * best->w / best->h;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    struct image sc;
    const struct image *src = best;
    if (best->w != w || best->h != h) {
        if (image_scale(best, w, h, &sc)) return -ENOMEM;
        src = &sc;
    }
    memset(out, 0, (size_t)n * n * 4);
    int ox = (n - w) / 2, oy = (n - h) / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = src->px[(size_t)y * src->stride + x];
            out[(oy + y) * n + ox + x] = src->has_alpha ? c : (c | 0xFF000000u);
        }
    if (src == &sc) image_free(&sc);
    return 0;
}

int ui_icon_add(const struct image *const *imgs, int nimg)
{
    if (ndyn >= DYN_MAX || !imgs || nimg <= 0) return 0;
    uint32_t *m = kmalloc((16 * 16 + 24 * 24 + 32 * 32 + 48 * 48) * 4);
    if (!m) return 0;
    uint32_t *p[4] = { m, m + 256, m + 256 + 576, m + 256 + 576 + 1024 };
    for (int s = 0; s < 4; s++)
        if (dyn_size(p[s], icon_sizes[s], imgs, nimg)) { kmfree(m); return 0; }
    for (int s = 0; s < 4; s++) dyn_px[ndyn][s] = p[s];
    const struct image *big = 0;
    for (int i = 0; i < nimg; i++)
        if (imgs[i] && imgs[i]->px && imgs[i]->w > 48 && imgs[i]->w == imgs[i]->h && (!big || imgs[i]->w > big->w)) big = imgs[i];
    /* a copy: the callers free their pictures once this returns (theme icons: Chrome's one big PNG
     * was read back zeroed at 175 %, w 0) */
    memset(&dyn_big[ndyn], 0, sizeof dyn_big[ndyn]);
    if (big) {
        int n = big->w > 256 ? 256 : big->w;
        if (image_scale(big, n, n, &dyn_big[ndyn])) memset(&dyn_big[ndyn], 0, sizeof dyn_big[ndyn]);
    }
    return UI_ICON_DYN + ndyn++;
}

/* ------------------------------------------------------------------ icons in the accent
 * The icon set is drawn in teal (tools/mkicons.py).  A program that asks (ui_icons_accent: dv-shell) gets its teal
 * family turned to the accent's hue at load time, the rest (white, grey, red, amber) as drawn; the teal accent, or
 * none asked: the pictures as drawn, the same pixels.  App pictures of DeviOS's own follow when marked
 * (ui_icon_follow_accent). */
#define ICON_BLOCK (16 * 16 + 24 * 24 + 32 * 32 + 48 * 48)
#define TEAL_RGB 0x14A3A0u                            /* the default accent, the set's own colour */
static const int slot_off[4] = { 0, 256, 256 + 576, 256 + 576 + 1024 };
static int acc_on, acc_h, teal_h;
static uint32_t acc_rgb;
static uint32_t *icon_tpx[ICON_TOTAL], *dyn_tpx[DYN_MAX];
static struct image dyn_tbig[DYN_MAX];
static unsigned char dyn_follow[DYN_MAX];

static int hue_of(uint32_t c, int *mx, int *d)       /* 0..1535 (256 a sixth) */
{
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
    int M = r > g ? (r > b ? r : b) : (g > b ? g : b), m = r < g ? (r < b ? r : b) : (g < b ? g : b), h;
    *mx = M; *d = M - m;
    if (!*d) return 0;
    if (M == r) h = 256 * (g - b) / *d;
    else if (M == g) h = 512 + 256 * (b - r) / *d;
    else h = 1024 + 256 * (r - g) / *d;
    return h < 0 ? h + 1536 : h;
}

static uint32_t recolor(uint32_t c)
{
    int M, d, h = hue_of(c, &M, &d);
    if (!(c >> 24) || d * 100 < 12 * M) return c;     /* clear, white, grey: as drawn */
    int off = h - teal_h;
    if (off > 768) off -= 1536;
    if (off < -768) off += 1536;
    if (off < -86 || off > 86) return c;              /* outside the teal family (20 degrees each side) */
    h = (acc_h + off * 2 + 1536 * 2) % 1536;
    int m = M - d, f = h & 255, up = m + d * f / 256, dn = M - d * f / 256, r, g, b;
    switch (h >> 8) {
    case 0: r = M; g = up; b = m; break;
    case 1: r = dn; g = M; b = m; break;
    case 2: r = m; g = M; b = up; break;
    case 3: r = m; g = dn; b = M; break;
    case 4: r = up; g = m; b = M; break;
    default: r = M; g = m; b = dn; break;
    }
    return (c & 0xFF000000u) | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

static void tint_dyn(int k)
{
    if (!dyn_tpx[k]) dyn_tpx[k] = kmalloc(ICON_BLOCK * 4);
    if (dyn_tpx[k]) for (int i = 0; i < ICON_BLOCK; i++) dyn_tpx[k][i] = recolor(dyn_px[k][0][i]);
    image_free(&dyn_tbig[k]);
    const struct image *b = &dyn_big[k];
    if (!b->px || b->w <= 0 || b->h <= 0) return;
    uint32_t *px = kmalloc((size_t)b->w * (size_t)b->h * 4);
    if (!px) return;
    for (int y = 0; y < b->h; y++)
        for (int x = 0; x < b->w; x++) px[(size_t)y * (size_t)b->w + (size_t)x] = recolor(b->px[(size_t)y * (size_t)b->stride + (size_t)x]);
    dyn_tbig[k] = (struct image){ b->w, b->h, b->w, px, 1 };
}

int ui_icons_accent(uint32_t accent)
{
    uint32_t a = accent & 0xFFFFFFu;
    int M, d;
    if (a == TEAL_RGB) { int was = acc_on; acc_on = 0; return was; }
    if (acc_on && a == acc_rgb) return 0;
    teal_h = hue_of(TEAL_RGB, &M, &d);
    acc_h = hue_of(a, &M, &d);
    acc_rgb = a;
    for (int i = 1; i < ICON_TOTAL; i++) {
        if (!icon_px[i][0]) continue;
        if (!icon_tpx[i]) icon_tpx[i] = kmalloc(ICON_BLOCK * 4);
        if (icon_tpx[i]) for (int n = 0; n < ICON_BLOCK; n++) icon_tpx[i][n] = recolor(icon_px[i][0][n]);
    }
    for (int k = 0; k < ndyn; k++) if (dyn_follow[k]) tint_dyn(k);
    acc_on = 1;
    return 1;
}

int ui_icons_accent_on(void) { return acc_on; }

void ui_icon_follow_accent(int icon)
{
    int k = icon - UI_ICON_DYN;
    if (k < 0 || k >= ndyn || dyn_follow[k]) return;
    dyn_follow[k] = 1;
    if (acc_on) tint_dyn(k);
}

static const struct image *dyn_big_of(int k)
{
    return acc_on && dyn_follow[k] && dyn_tbig[k].px ? &dyn_tbig[k] : &dyn_big[k];
}

const uint32_t *gfx_icon_px(int icon, int size)
{
    if (icon >= UI_ICON_DYN && icon < UI_ICON_DYN + ndyn) {
        int k = icon - UI_ICON_DYN;
        if (acc_on && dyn_follow[k] && dyn_tpx[k]) return dyn_tpx[k] + slot_off[size_slot(size)];
        return dyn_px[k][size_slot(size)];
    }
    if (icon <= 0 || icon >= ICON_TOTAL) return 0;
    if (acc_on && icon_tpx[icon]) return icon_tpx[icon] + slot_off[size_slot(size)];
    return icon_px[icon][size_slot(size)];
}

/* display scale: an icon drawn S x S target pixels at (X, Y) from an n x n source (bilinear) */
static void icon_scaled(ui_gc *g, const uint32_t *p, int n, int stride, int X, int Y, int S, int tinted, ui_color tint)
{
    struct ui_rect r, b = { X, Y, S, S };
    if (!p || n <= 0 || stride < n || S <= 0) return;       /* an empty picture (w 0) read p[-1] at 175 % */
    if (!ui_rect_isect(&r, &b, &g->clip)) return;
    int ta = a256(tint);
    int64_t st = ((int64_t)n << 16) / S;
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        int64_t sy = (ty - Y) * st + st / 2 - 32768;
        if (sy < 0) sy = 0;
        int y0 = (int)(sy >> 16), fy = (int)(sy >> 8 & 255), y1 = y0 + 1 < n ? y0 + 1 : y0;
        if (y0 >= n) y0 = y1 = n - 1;
        const uint32_t *r0 = p + (size_t)y0 * stride, *r1 = p + (size_t)y1 * stride;
        uint32_t *d = g->px + ty * g->stride;
        for (int tx = r.x; tx < r.x + r.w; tx++) {
            int64_t sx = (tx - X) * st + st / 2 - 32768;
            if (sx < 0) sx = 0;
            int x0 = (int)(sx >> 16), fx = (int)(sx >> 8 & 255), x1 = x0 + 1 < n ? x0 + 1 : x0;
            if (x0 >= n) x0 = x1 = n - 1;
            /* premultiplied while mixing, so transparent neighbours do not darken the edge */
            uint32_t q[4] = { r0[x0], r0[x1], r1[x0], r1[x1] };
            int wq[4] = { (256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy };
            int64_t sa = 0, sr = 0, sg = 0, sb = 0;
            for (int k = 0; k < 4; k++) {
                int64_t al = (int64_t)(q[k] >> 24) * wq[k];
                sa += al; sr += (q[k] >> 16 & 255) * al; sg += (q[k] >> 8 & 255) * al; sb += (q[k] & 255) * al;
            }
            if (!sa) continue;
            uint32_t c = (uint32_t)(sr / sa) << 16 | (uint32_t)(sg / sa) << 8 | (uint32_t)(sb / sa);
            int a = (int)(sa >> 16);
            if (a > 255) a = 255;
            if (!a) continue;
            a += a >> 7;
            if (tinted) put(g, d + tx, tint, a * ta >> 8);
            else put(g, d + tx, c, a);
        }
    }
}

static void icon_draw(ui_gc *g, int icon, int size, int x, int y, int tinted, ui_color tint)
{
    if (SC()) {
        int S = gfx_pw(size), X = g->ox + gfx_px(x), Y = g->oy + gfx_px(y), k = 0;
        while (k < 3 && icon_sizes[k] < S) k++;
        int n = icon_sizes[k];
        if (n == S) { RAW(icon_draw(g, icon, n, gfx_px(x), gfx_px(y), tinted, tint)); return; }
        const struct image *big = icon >= UI_ICON_DYN && icon < UI_ICON_DYN + ndyn ? dyn_big_of(icon - UI_ICON_DYN) : 0;
        if (big && big->px && big->w > 0 && big->h > 0 && S > 48) { icon_scaled(g, big->px, big->w, big->stride, X, Y, S, tinted, tint); return; }
        const uint32_t *p = gfx_icon_px(icon, n);
        if (p) icon_scaled(g, p, n, n, X, Y, S, tinted, tint);
        return;
    }
    int s = size_slot(size), n = icon_sizes[s];
    const uint32_t *p = gfx_icon_px(icon, size);
    struct ui_rect r;
    if (!p || !crect(g, x, y, n, n, &r)) return;
    int X = g->ox + x, Y = g->oy + y;
    int ta = a256(tint);
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        const uint32_t *sr = p + (ty - Y) * n;
        uint32_t *d = g->px + ty * g->stride;
        for (int tx = r.x; tx < r.x + r.w; tx++) {
            uint32_t c = sr[tx - X];
            int a = (int)(c >> 24);
            if (!a) continue;
            a += a >> 7;
            if (tinted) put(g, d + tx, tint, a * ta >> 8);
            else put(g, d + tx, c, a);
        }
    }
}

void gfx_icon_tint(ui_gc *g, int icon, int size, int x, int y, ui_color tint)
{
    icon_draw(g, icon, size, x, y, 1, tint);
}

void ui_icon(ui_gc *g, int icon, int size, int x, int y)
{
    if (gfx_icon_symbolic(icon)) icon_draw(g, icon, size, x, y, 1, ui_color_of(UI_C_TEXT));
    else icon_draw(g, icon, size, x, y, 0, 0);
}

/* ------------------------------------------------------------------ compositor */
void gfx_copy_rect(uint32_t *dst, int dstride, const uint32_t *src, int sstride, const struct ui_rect *r)
{
    for (int j = 0; j < r->h; j++) {
        uint32_t *d = dst + (r->y + j) * dstride + r->x;
        const uint32_t *s = src + (r->y + j) * sstride + r->x;
        int n = r->w;
        if (n > 0) memcpy(d, s, (size_t)n * 4);
    }
}

void gfx_blit_layer(uint32_t *dst, int dstride, const struct ui_rect *clip, const struct gfx_blit *b)
{
    struct ui_rect dr = { b->dx, b->dy, b->dw, b->dh }, r;
    if (b->dw <= 0 || b->dh <= 0 || b->opacity <= 0 || !ui_rect_isect(&r, &dr, clip)) return;
    int rad = b->radius;
    if (rad > b->dw / 2) rad = b->dw / 2;
    if (rad > b->dh / 2) rad = b->dh / 2;
    if (rad > CORNER_MAX) rad = CORNER_MAX;
    const uint8_t *T = rad > 0 ? gfx_corner(rad) : 0;
    int op = b->opacity > 256 ? 256 : b->opacity;
    int scaled = b->dw != b->sw || b->dh != b->sh;
    int64_t stx = scaled ? ((int64_t)b->sw << 16) / b->dw : 65536;
    int64_t sty = scaled ? ((int64_t)b->sh << 16) / b->dh : 65536;
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        int j = ty - b->dy;
        int sy = scaled ? (int)((j * sty) >> 16) : j;
        if (sy >= b->sh) sy = b->sh - 1;
        const uint32_t *srow = b->px + (size_t)sy * (size_t)b->stride;
        uint32_t *drow = dst + ty * dstride;
        int cj = j < rad ? j : (j >= b->dh - rad ? b->dh - 1 - j : -1);
        int x0 = r.x, x1 = r.x + r.w;
        if (cj >= 0) {
            /* corner rows: the masked parts per pixel, the middle below */
            int lend = b->dx + rad, rbeg = b->dx + b->dw - rad;
            for (int tx = x0; tx < x1 && tx < lend; tx++) {
                int i = tx - b->dx;
                int sx = scaled ? (int)((i * stx) >> 16) : i;
                uint32_t s = srow[sx];
                int cov = T[cj * rad + i];
                int a = (cov + (cov >> 7)) * op >> 8;
                if (b->argb) { int sa = (int)(s >> 24); a = a * (sa + (sa >> 7)) >> 8; }
                if (a) drow[tx] = gfx_mix(drow[tx], s, a);
            }
            for (int tx = x1 - 1; tx >= x0 && tx >= rbeg; tx--) {
                int i = tx - b->dx;
                int sx = scaled ? (int)((i * stx) >> 16) : i;
                if (sx >= b->sw) sx = b->sw - 1;
                uint32_t s = srow[sx];
                int cov = T[cj * rad + (b->dw - 1 - i)];
                int a = (cov + (cov >> 7)) * op >> 8;
                if (b->argb) { int sa = (int)(s >> 24); a = a * (sa + (sa >> 7)) >> 8; }
                if (a) drow[tx] = gfx_mix(drow[tx], s, a);
            }
            if (x0 < lend) x0 = lend;
            if (x1 > rbeg) x1 = rbeg;
            if (x0 >= x1) continue;
        }
        if (!scaled) {
            const uint32_t *s = srow + (x0 - b->dx);
            uint32_t *d = drow + x0;
            int n = x1 - x0;
            if (op >= 256 && !b->argb) {
                if (n > 0) memcpy(d, s, (size_t)n * 4);
            } else if (!b->argb) {
                for (int i = 0; i < n; i++) d[i] = gfx_mix(d[i], s[i], op);
            } else {
                for (int i = 0; i < n; i++) {
                    int sa = (int)(s[i] >> 24);
                    int a = (sa + (sa >> 7)) * op >> 8;
                    if (a >= 256) d[i] = s[i] & 0xFFFFFF;
                    else if (a) d[i] = gfx_mix(d[i], s[i], a);
                }
            }
        } else {
            int64_t sxf = (int64_t)(x0 - b->dx) * stx;
            for (int tx = x0; tx < x1; tx++, sxf += stx) {
                int sx = (int)(sxf >> 16);
                if (sx >= b->sw) sx = b->sw - 1;
                uint32_t s = srow[sx];
                int a = op;
                if (b->argb) { int sa = (int)(s >> 24); a = a * (sa + (sa >> 7)) >> 8; }
                if (a >= 256) drow[tx] = s & 0xFFFFFF;
                else if (a) drow[tx] = gfx_mix(drow[tx], s, a);
            }
        }
    }
}

/* ------------------------------------------------------------------ shadows
 * Each kind is a 9-slice alpha map: a rounded rect blurred (three box passes
 * approximate a Gaussian), cut into corners, edges and a centre, so any size
 * of window gets its shadow from the same small table. */
struct shadow_map {
    int E;              /* blur extent beyond the rect edge */
    int R;              /* corner radius it was made for */
    int C;              /* map size (C x C) */
    int ox, oy;         /* offset */
    int alpha;          /* peak opacity 0..256 */
    uint8_t *m;
};
static struct shadow_map shadows[4];

static void blur_pass(uint8_t *src, uint8_t *dst, int C, int rad, int horiz)
{
    for (int a = 0; a < C; a++) {
        int sum = 0, n = 2 * rad + 1;
        for (int k = -rad; k <= rad; k++) {
            int b = k < 0 ? 0 : k >= C ? C - 1 : k;
            sum += horiz ? src[a * C + b] : src[b * C + a];
        }
        for (int b = 0; b < C; b++) {
            int v = sum / n;
            if (horiz) dst[a * C + b] = (uint8_t)v; else dst[b * C + a] = (uint8_t)v;
            int add = b + rad + 1, sub = b - rad;
            add = add >= C ? C - 1 : add;
            sub = sub < 0 ? 0 : sub;
            sum += (horiz ? src[a * C + add] : src[add * C + a]) - (horiz ? src[a * C + sub] : src[sub * C + a]);
        }
    }
}

static void shadow_make(int kind, int E, int R, int ox, int oy, int alpha)
{
    struct shadow_map *s = &shadows[kind];
    int S = 2 * (R + E) + 1;
    int C = 2 * E + S;
    uint8_t *m = kmalloc((size_t)C * (size_t)C), *t = kmalloc((size_t)C * (size_t)C);
    if (!m || !t) { kmfree(m); kmfree(t); return; }
    ui_gc g;
    uint32_t *tmp = kmalloc((size_t)C * (size_t)C * 4);
    if (!tmp) { kmfree(m); kmfree(t); return; }
    for (int i = 0; i < C * C; i++) tmp[i] = 0;
    gfx_gc_init(&g, tmp, C, C, C, 0);
    ui_fill_round(&g, E, E, S, S, R, 0xFFFFFFFFu);
    for (int i = 0; i < C * C; i++) m[i] = (uint8_t)(tmp[i] & 255);
    kmfree(tmp);
    int br = E / 3 > 0 ? E / 3 : 1;
    for (int p = 0; p < 3; p++) { blur_pass(m, t, C, br / 2 + 1, 1); blur_pass(t, m, C, br / 2 + 1, 0); }
    kmfree(t);
    s->E = E; s->R = R; s->C = C; s->ox = ox; s->oy = oy; s->alpha = alpha; s->m = m;
}

void gfx_shadow_init(void)
{
    shadow_make(GFX_SH_SMALL, 14, 10, 0, 4, 90);
    shadow_make(GFX_SH_INACTIVE, 20, 12, 0, 6, 64);
    shadow_make(GFX_SH_ACTIVE, 32, 12, 0, 10, 115);
}

int gfx_shadow_extent(int kind, struct ui_rect *r)
{
    if (kind <= 0 || kind > 3 || !shadows[kind].m) return 0;
    const struct shadow_map *s = &shadows[kind];
    r->x += s->ox - s->E;
    r->y += s->oy - s->E;
    r->w += 2 * s->E;
    r->h += 2 * s->E;
    return 1;
}

static inline int slice(int u, int span, int C)
{
    int half = C / 2;
    if (u < span / 2) return u < half ? u : half;
    int v = C - (span - u);
    return v > half ? v : half;
}

void gfx_shadow(uint32_t *dst, int dstride, const struct ui_rect *clip, int kind,
                int x, int y, int w, int h, int radius, int opacity)
{
    if (kind <= 0 || kind > 3 || !shadows[kind].m || opacity <= 0) return;
    const struct shadow_map *s = &shadows[kind];
    struct ui_rect sr = { x + s->ox - s->E, y + s->oy - s->E, w + 2 * s->E, h + 2 * s->E }, r;
    if (!ui_rect_isect(&r, &sr, clip)) return;
    int peak = s->alpha * opacity >> 8;
    /* the window itself covers its interior (inset by the radius) */
    int ix0 = x + radius, iy0 = y + radius, ix1 = x + w - radius, iy1 = y + h - radius;
    for (int ty = r.y; ty < r.y + r.h; ty++) {
        int v = slice(ty - sr.y, sr.h, s->C);
        const uint8_t *mrow = s->m + v * s->C;
        uint32_t *d = dst + ty * dstride;
        int inside_rows = ty >= iy0 && ty < iy1;
        for (int tx = r.x; tx < r.x + r.w; tx++) {
            if (inside_rows && tx >= ix0 && tx < ix1 && opacity >= 256) { tx = ix1 - 1; continue; }
            int a = mrow[slice(tx - sr.x, sr.w, s->C)] * peak >> 8;
            if (a) {
                uint32_t c = d[tx];
                uint32_t rb = (c & 0xFF00FF) * (uint32_t)(256 - a) >> 8 & 0xFF00FF;
                uint32_t gg = (c & 0x00FF00) * (uint32_t)(256 - a) >> 8 & 0x00FF00;
                d[tx] = rb | gg;
            }
        }
    }
}
