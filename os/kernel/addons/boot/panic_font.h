/* A glyph is its ink rectangle (w x h) stored as 4-bit coverage, two pixels
 * per byte (low nibble first), rows packed back to back from a[off].  It is
 * drawn with its top-left at (pen_x + bx, line_top + by), then the pen moves
 * right by adv.  Characters outside [first, first+count) draw nothing.
 * The data is kernel/addons/boot/panic_font.c (tools/mkpanicfont.py). */
#ifndef PANIC_FONT_H
#define PANIC_FONT_H
#include <stdint.h>

struct pfont_glyph {
    uint16_t off;          /* first byte of the coverage in a[] */
    uint8_t  w, h;         /* ink size in pixels (0 for a space) */
    int8_t   bx;           /* ink's left edge relative to the pen */
    uint8_t  by;           /* ink's top edge below the top of the line */
    uint8_t  adv;          /* pen advance */
};

struct pfont {
    uint8_t first, count;  /* character range */
    uint8_t line_h;        /* line height (ascent + descent) */
    uint8_t ascent;        /* baseline, below the top of the line */
    const struct pfont_glyph *g;
    const uint8_t *a;
};

extern const struct pfont panic_font_body, panic_font_bold, panic_font_head;

#endif
