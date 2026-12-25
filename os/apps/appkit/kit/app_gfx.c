/* app_gfx.c -- the toolkit's drawing as the kit links it: lib/ui/ui_gfx.c, not changed but #included.  When
 * `appkit look` has an app paint its canvas once more (app_ui.c, k_probe), the texts it draws are told to app_kit_text:
 * what stands on a canvas is in no list of widgets.
 * Text in any size ("make the numbers bigger"): the desktop has letters of 15, 22 and 40 pixels; app_font makes
 * the others from them, each letter when it is first drawn. */
#define ui_text k_gfx_text
#define ui_text_box k_gfx_box
#include "ui_gfx.c"
#undef ui_text
#undef ui_text_box
#include "app_int.h"
int ui_text(ui_gc *g, const struct font *f, int x, int y, const char *s, int n, ui_color c);
int ui_text_box(ui_gc *g, const struct font *f, struct ui_rect b, const char *s, ui_color c, uint32_t flags);

void (*app_kit_text)(ui_gc *g, int x, int y, int w, int h, const char *s, int n);

/* ------------------------------------------------------------------ text in any size */
#define SIZES 63                                 /* a label keeps the number of its size in the flags 0x0400 to 0x8000: the toolkit hands them on to ui_text_box and uses none of them */
static struct size { struct font f; const struct font *of; uint8_t *done; } sizes[SIZES];
static int nsizes;

static int down(double v) { int i = (int)v; return i > v ? i - 1 : i; }      /* no C library here: `appkit` is linked with this file too */
static double cubic(double d)                    /* how much a point counts at the distance d (Catmull-Rom) */
{
    if (d < 0) d = -d;
    return d < 1 ? (1.5 * d - 2.5) * d * d + 1 : d < 2 ? ((-0.5 * d + 2.5) * d - 4) * d + 2 : 0;
}

/* One letter from the smaller one: smooth between its points, and the edges, which that makes soft, steep again. */
static void letter(struct size *z, int k)
{
    const struct font_glyph *a = &z->of->g[k], *b = &z->f.g[k];
    const uint8_t *from = z->of->a + a->off;
    uint8_t *to = (uint8_t *)z->f.a + b->off;
    double s = (double)z->f.px / z->of->px, steep = s > 1 ? s : 1, wx[255][4];
    int ix[255];
    z->done[k] = 1;
    for (int i = 0; i < b->w; i++) {
        double x = (b->bx + i + 0.5) / s - a->bx - 0.5;
        ix[i] = down(x) - 1;
        for (int t = 0; t < 4; t++) wx[i][t] = cubic(x - (ix[i] + t));
    }
    for (int j = 0; j < b->h; j++) {
        double y = (b->by + j + 0.5) / s - a->by - 0.5;
        int iy = down(y) - 1;
        for (int i = 0; i < b->w; i++) {
            double v = 0;
            for (int u = 0; u < 4; u++) {
                double r = 0;
                if (iy + u < 0 || iy + u >= a->h) continue;
                for (int t = 0; t < 4; t++) if (ix[i] + t >= 0 && ix[i] + t < a->w) r += wx[i][t] * from[(iy + u) * a->w + ix[i] + t];
                v += r * cubic(y - (iy + u));
            }
            v = (v - 127.5) * steep + 127.5;
            to[j * b->w + i] = v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5);
        }
    }
}

int app_kit_size(int px)                         /* the size's number: 1 to SIZES; 0: no memory */
{
    static const int role[4] = { UI_FONT_SMALL, UI_FONT_BODY, UI_FONT_HEADING, UI_FONT_TITLE };
    const struct font *of = 0;
    px = KCLAMP(px, 10, 120);
    for (int i = 0; i < nsizes; i++) if (sizes[i].f.px == px) return i + 1;
    if (nsizes == SIZES) return SIZES;           /* the app makes text grow step by step: the last size stays */
    for (int i = 0; i < 4 && (!of || of->px < px); i++) of = ui_font(role[i]);      /* the next larger one; past 40 that one */
    struct size *z = &sizes[nsizes];
    z->f = *of;
    z->of = of;
    if (of->px == px) { z->done = 0; return ++nsizes; }
    double s = (double)px / of->px;
    struct font_glyph *g = kzalloc(of->nglyphs * sizeof *g);
    size_t n = 0;
    if (!g) return 0;
    for (int k = 0; k < of->nglyphs; k++) {
        const struct font_glyph *a = &of->g[k];
        int x = down(a->bx * s + 0.001), y = down(a->by * s + 0.001);
        g[k].bx = (int8_t)KMAX(x, -128);
        g[k].by = (int8_t)KCLAMP(y, -128, 127);
        g[k].w = a->w ? (uint8_t)KMIN(-down(-(a->bx + a->w) * s + 0.001) - g[k].bx, 255) : 0;
        g[k].h = a->h ? (uint8_t)KMIN(-down(-(a->by + a->h) * s + 0.001) - g[k].by, 255) : 0;
        g[k].adv = (uint8_t)KMIN((int)(a->adv * s + 0.5), 255);
        g[k].off = (uint32_t)n;
        n += (size_t)g[k].w * g[k].h;
    }
    uint8_t *a = kzalloc(n + 1);
    z->done = kzalloc(of->nglyphs);
    if (!a || !z->done) { kmfree(a); kmfree(z->done); kmfree(g); return 0; }
    z->f.px = (uint16_t)px;
    z->f.g = g;
    z->f.a = a;
    z->f.ascent = (uint8_t)KMIN((int)(of->ascent * s + 0.5), 255);
    z->f.line_h = (uint8_t)KMIN((int)(of->line_h * s + 0.5), 255);
    return ++nsizes;
}

static void letters(const struct font *f, const char *s, int n)      /* those of this text, before they are drawn */
{
    struct size *z = (struct size *)f;           /* f is the first thing in it */
    if (z < sizes || z >= sizes + nsizes || !z->done || !s) return;
    for (int i = 0; i < n;) {
        const struct font_glyph *g = font_glyph(f, (uint32_t)ui_utf8_next(s, n, &i));
        if (g && !z->done[g - f->g]) letter(z, (int)(g - f->g));
    }
}

const struct font *app_font(int px)
{
    int k = app_kit_size(px);
    return k ? &sizes[k - 1].f : ui_font(UI_FONT_TITLE);
}

const struct font *app_kit_label_font(ui_widget *l)
{
    uint32_t k = l->flags >> 10 & 63;
    return k ? &sizes[k - 1].f : ui_font(l->flags & 0x10000 ? UI_FONT_HEADING : l->flags & 0x20000 ? UI_FONT_SMALL : UI_FONT_BODY);
}

int app_kit_cut(ui_widget *l)                    /* large text: is ink above or below its label? */
{
    const struct font *f = app_kit_label_font(l);
    int y = l->flags & UI_VALIGN_MIDDLE ? (l->h - f->line_h) / 2 : l->flags & UI_VALIGN_BOTTOM ? l->h - f->line_h : 0, n = (int)strlen(l->text);
    if (f->px <= 22) return 0;
    for (int i = 0; i < n;) {
        const struct font_glyph *g = font_glyph(f, (uint32_t)ui_utf8_next(l->text, n, &i));
        if (g && g->h && (y + g->by < -1 || y + g->by + g->h > l->h + 1)) return 1;
    }
    return 0;
}

int ui_text(ui_gc *g, const struct font *f, int x, int y, const char *s, int n, ui_color c)
{
    if (app_kit_text && g && s) app_kit_text(g, x, y, ui_text_width(f, s, n), ui_font_height(f), s, slen(s, n));
    if (s) letters(f, s, slen(s, n));
    return k_gfx_text(g, f, x, y, s, n, c);
}

int ui_text_box(ui_gc *g, const struct font *f, struct ui_rect b, const char *s, ui_color c, uint32_t flags)
{
    if ((flags >> 10 & 63) && (int)(flags >> 10 & 63) <= nsizes) f = &sizes[(flags >> 10 & 63) - 1].f;
    if (g && s) { letters(f, s, slen(s, -1)); letters(f, "\xE2\x80\xA6", 3); }
    if (app_kit_text && g && s) {
        const char *e = strchr(s, '\n');
        int n = e ? (int)(e - s) : (int)strlen(s), w = ui_text_width(f, s, n), h = ui_font_height(f), x;
        if (flags & UI_TEXT_WRAP) { n = (int)strlen(s); h = k_gfx_box(0, f, b, s, 0, UI_TEXT_WRAP); w = KMIN(w, b.w); }
        else if (flags & UI_TEXT_ELLIPSIS) w = KMIN(w, b.w);
        x = line_x(b, w, flags);
        app_kit_text(g, x, flags & UI_VALIGN_MIDDLE ? b.y + (b.h - h) / 2 : flags & UI_VALIGN_BOTTOM ? b.y + b.h - h : b.y, w, h, s, n);
    }
    return k_gfx_box(g, f, b, s, c, flags);
}
