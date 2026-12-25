/* layout_paint.c -- paints a display list into a ui_gc (rectangles,
 * bullets and images straight into the 0x00RRGGBB pixels, text through
 * ui_text), hit-tests links and prepares scaled images. */
#include "browser.h"
#include "ui.h"

struct pctx {
    uint32_t *px;
    int stride, x0, y0;
    int cx0, cy0, cx1, cy1;      /* clip, buffer coordinates, exclusive end */
};

static inline uint32_t blend(uint32_t d, uint32_t s, uint32_t a)
{
    uint32_t rb = (((s & 0xFF00FF) * a + (d & 0xFF00FF) * (255 - a)) + 0x800080) >> 8 & 0xFF00FF;
    uint32_t g = (((s & 0x00FF00) * a + (d & 0x00FF00) * (255 - a)) + 0x008000) >> 8 & 0x00FF00;
    return rb | g;
}

static void fill(struct pctx *p, int x, int y, int w, int h, uint32_t c)
{
    int a = (int)(c >> 24);
    if (!a || w <= 0 || h <= 0) return;
    int bx0 = KMAX(p->x0 + x, p->cx0), by0 = KMAX(p->y0 + y, p->cy0);
    int bx1 = KMIN(p->x0 + x + w, p->cx1), by1 = KMIN(p->y0 + y + h, p->cy1);
    if (bx0 >= bx1 || by0 >= by1) return;
    uint32_t col = c & 0xFFFFFF;
    for (int yy = by0; yy < by1; yy++) {
        uint32_t *row = p->px + (size_t)yy * (size_t)p->stride;
        if (a == 255) for (int xx = bx0; xx < bx1; xx++) row[xx] = col;
        else for (int xx = bx0; xx < bx1; xx++) row[xx] = blend(row[xx], col, (uint32_t)a);
    }
}

static void bullet(struct pctx *p, const struct br_item *it)
{
    int d = it->w;
    if (it->deco == LS_SQUARE) { fill(p, it->x, it->y, d, d, it->color); return; }
    if (it->deco == 9) {                          /* the select's arrow */
        for (int r = 0; r < it->h; r++) fill(p, it->x + r, it->y + r, it->w - 2 * r, 1, it->color);
        return;
    }
    /* disc / circle with 2x2 supersampled coverage */
    int r2 = d * d;                               /* radius d/2, in half-pixel units: (2x - d)^2 */
    for (int yy = 0; yy < d; yy++)
        for (int xx = 0; xx < d; xx++) {
            int cov = 0;
            for (int sy = 0; sy < 2; sy++)
                for (int sx = 0; sx < 2; sx++) {
                    int fx = 4 * xx + 2 * sx + 1 - 2 * d, fy = 4 * yy + 2 * sy + 1 - 2 * d;   /* units of 1/4 px */
                    int q = fx * fx + fy * fy;
                    int in = q <= 4 * r2;
                    if (it->deco == LS_CIRCLE) {
                        int ri = d - 3 > 0 ? d - 3 : 0;
                        in = in && q >= 4 * ri * ri;
                    }
                    cov += in;
                }
            if (cov) fill(p, it->x + xx, it->y + yy, 1, 1, (it->color & 0xFFFFFF) | (uint32_t)(cov * 255 / 4) << 24);
        }
}

static void image(struct pctx *p, ui_gc *g, const struct br_item *it)
{
    const struct br_img *im = it->img;
    const struct image *src = &im->img;
    int nearest = 1;
    if (im->scaled.px && im->scaled.w == it->w && im->scaled.h == it->h) { src = &im->scaled; nearest = 0; }
    else if (src->w == it->w && src->h == it->h) nearest = 0;
    if (!src->px || src->w <= 0 || src->h <= 0) return;
    if (!p->px) { ui_image_scaled(g, it->x, it->y, it->w, it->h, src); return; }
    int bx0 = KMAX(p->x0 + it->x, p->cx0), by0 = KMAX(p->y0 + it->y, p->cy0);
    int bx1 = KMIN(p->x0 + it->x + it->w, p->cx1), by1 = KMIN(p->y0 + it->y + it->h, p->cy1);
    for (int yy = by0; yy < by1; yy++) {
        int sy = yy - p->y0 - it->y;
        if (nearest) sy = (int)((long)sy * src->h / it->h);
        const uint32_t *srow = src->px + (size_t)sy * (size_t)src->stride;
        uint32_t *row = p->px + (size_t)yy * (size_t)p->stride;
        for (int xx = bx0; xx < bx1; xx++) {
            int sx = xx - p->x0 - it->x;
            if (nearest) sx = (int)((long)sx * src->w / it->w);
            uint32_t s = srow[sx];
            uint32_t a = s >> 24;
            if (!src->has_alpha || a == 255) row[xx] = s & 0xFFFFFF;
            else if (a) row[xx] = blend(row[xx], s & 0xFFFFFF, a);
        }
    }
}

void br_paint(struct br_layout *l, ui_gc *g, int cx, int cy, int cw, int ch)
{
    struct pctx p;
    struct ui_rect clip;
    memset(&p, 0, sizeof p);
    p.px = ui_gc_pixels(g, &p.stride, &p.x0, &p.y0, &clip);
    if (p.px) {
        p.cx0 = KMAX(clip.x, p.x0 + cx);
        p.cy0 = KMAX(clip.y, p.y0 + cy);
        p.cx1 = KMIN(clip.x + clip.w, p.x0 + cx + cw);
        p.cy1 = KMIN(clip.y + clip.h, p.y0 + cy + ch);
        if (p.cx0 >= p.cx1 || p.cy0 >= p.cy1) return;
        fill(&p, cx, cy, cw, ch, l->bg | 0xFF000000u);
    } else ui_fill(g, cx, cy, cw, ch, l->bg | 0xFF000000u);
    for (int i = 0; i < l->nitems; i++) {
        const struct br_item *it = &l->items[i];
        if (it->y >= cy + ch || it->y + it->h + 2 <= cy || it->x >= cx + cw || it->x + it->w <= cx) continue;
        switch (it->kind) {
        case BR_IT_RECT:
            if (p.px) fill(&p, it->x, it->y, it->w, it->h, it->color);
            else ui_fill(g, it->x, it->y, it->w, it->h, it->color);
            break;
        case BR_IT_TEXT: {
            if (!it->len || !it->font) break;
            ui_text(g, it->font, it->x, it->y, it->text, it->len, it->color | 0xFF000000u);
            if (it->deco && p.px) {
                int th = KMAX(1, it->h / 18);
                if (it->deco & TD_UNDERLINE) fill(&p, it->x, it->y + it->asc + KMAX(1, it->h / 14), it->w, th, it->color | 0xFF000000u);
                if (it->deco & TD_LINE_THROUGH) fill(&p, it->x, it->y + it->asc * 64 / 100, it->w, th, it->color | 0xFF000000u);
                if (it->deco & TD_OVERLINE) fill(&p, it->x, it->y, it->w, th, it->color | 0xFF000000u);
            }
            break;
        }
        case BR_IT_IMAGE:
            if (it->img) image(&p, g, it);
            break;
        case BR_IT_FRAME:
            if (p.px) {
                fill(&p, it->x, it->y, it->w, 1, it->color);
                fill(&p, it->x, it->y + it->h - 1, it->w, 1, it->color);
                fill(&p, it->x, it->y, 1, it->h, it->color);
                fill(&p, it->x + it->w - 1, it->y, 1, it->h, it->color);
            } else ui_frame(g, it->x, it->y, it->w, it->h, 1, it->color);
            break;
        case BR_IT_BULLET:
            if (p.px) bullet(&p, it);
            break;
        }
    }
}

int br_link_at(struct br_layout *l, int x, int y)
{
    if (!l) return -1;
    for (int i = l->nitems - 1; i >= 0; i--) {
        const struct br_item *it = &l->items[i];
        if (it->link < 0 || it->kind == BR_IT_BOX || it->kind == BR_IT_RECT) continue;
        if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h) return it->link;
    }
    return -1;
}

void br_layout_scale_images(struct br_layout *l)
{
    for (int i = 0; l && i < l->nitems; i++) {
        struct br_item *it = &l->items[i];
        if (it->kind != BR_IT_IMAGE || !it->img) continue;
        struct br_img *im = it->img;
        if (im->state != 2 || (im->img.w == it->w && im->img.h == it->h)) continue;
        if (im->scaled.px && im->scaled.w == it->w && im->scaled.h == it->h) continue;
        if ((long)it->w * it->h > 4096L * 4096L || it->w <= 0 || it->h <= 0) continue;
        image_free(&im->scaled);
        image_scale(&im->img, it->w, it->h, &im->scaled);
    }
}
