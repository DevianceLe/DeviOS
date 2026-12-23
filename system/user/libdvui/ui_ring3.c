/* ui_ring3.c -- the few core functions the toolkit files call that live
 * outside them in the kernel (vga.c), for libdvui in ring 3 . */
#include "font.h"

/* vga.c's: the glyph for cp, or 0 */
const struct font_glyph *font_glyph(const struct font *f, uint32_t cp)
{
    for (int i = 0; i < f->nranges; i++) {
        const struct font_range *r = &f->r[i];
        if (cp >= r->first && cp < r->first + r->count) return &f->g[r->base + (cp - r->first)];
    }
    return 0;
}
