/* font_tt.h -- Unicode text for the toolkit ("need unicode font support and all that"; docs/fonts.md).
 *
 * The interface faces (font.h, devios-ui.dvf) keep drawing everything they have, as before.  A character they lack is
 * drawn from an installed TrueType / OpenType font (Noto, packages font-noto, font-noto-cjk, font-noto-emoji):
 *  - font_tt.c, the engine: one font file's face (TrueType glyf and CFF outlines, .ttc collections, colour emoji
 *    bitmaps CBDT/CBLC with PNGs), anti-aliased to 8-bit coverage at the real pixel size, and GSUB ligatures (emoji
 *    sequences, flags).  Integer arithmetic only (the OS compiler has no floating point), plain x86-64.
 *  - font_fb.c, the fallback chain: /etc/devios/fonts.conf or /usr/share/devios/fonts.conf, fonts opened (mapped) on
 *    first need, a character's font by coverage (cmap), the characters' clusters (a letter with its marks, an emoji
 *    with its variation selector, skin tone and joiners, a flag), and a bounded cache of drawn glyphs.
 * Ring 3 only: the kernel keeps its rescue face.  lib/ui/ui_gfx.c measures and draws with it. */
#ifndef FONT_TT_H
#define FONT_TT_H
#include <stdint.h>
#include "font.h"

/* ------------------------------------------------------------------ font_tt.c: one face of a font file */
struct tt_face;

/* a glyph drawn at one size: w x h pixels with the top-left at (pen + bx, baseline + by) (by < 0: above the baseline) */
struct tt_bitmap {
    int w, h, bx, by;
    int adv;                 /* pen advance in pixels at this size */
    int color;               /* 1: px[] (0xAARRGGBB, straight alpha), 0: cov[] (8-bit coverage) */
    uint8_t *cov;
    uint32_t *px;
};

struct tt_face *tt_open(const char *path, int index);     /* face `index` of a .ttf/.otf/.ttc; 0 if none */
void tt_close(struct tt_face *f);
int  tt_glyph(const struct tt_face *f, uint32_t cp);       /* the glyph of cp, 0 = none */
int  tt_is_color(const struct tt_face *f);                 /* colour bitmaps (CBDT) instead of outlines */
int  tt_is_bold(const struct tt_face *f);                  /* head.macStyle bold */
int  tt_advance(const struct tt_face *f, int gid, int px); /* pen advance in whole pixels at an em of px pixels */
/* gid drawn at an em of px pixels (emboldened by a pixel when bold): 0 and *out (free with tt_bitmap_free), or -errno */
int  tt_render(const struct tt_face *f, int gid, int px, int bold, struct tt_bitmap *out);
void tt_bitmap_free(struct tt_bitmap *b);
/* the face's GSUB ligatures (the lookups of its ccmp, liga and rlig features, type 4) over g[0..n): the new count;
 * src[] (may be 0) follows each glyph to the index of its first source glyph */
int  tt_liga(const struct tt_face *f, uint16_t *g, uint8_t *src, int n);

/* ------------------------------------------------------------------ font_fb.c: the fallback chain */
/* the byte after the character (cluster) that starts at s[i] of n bytes: a code point with what joins it (marks,
 * variation selectors, emoji modifiers and joiners, tags, a pair of regional indicators, CR LF); at least one byte */
int fx_cluster_end(const char *s, int n, int i);

#define FX_PIECES 8
#define FXP_PACK  0          /* the face's own glyph of cp */
#define FXP_FONT  1          /* glyph gid of chain font `slot` */
#define FXP_NONE  2          /* nothing: zero width (joiners, variation selectors, tags) */
#define FXP_BOX   3          /* no font has cp: the box */
struct fx_piece { uint8_t kind, slot, bold, color; uint16_t gid; uint32_t cp; };
/* how face f draws the cluster s[0..len): its pieces (at most FX_PIECES), left to right */
int fx_resolve(const struct font *f, const char *s, int len, struct fx_piece *p);
/* a FXP_FONT piece's logical advance for face f (at f->px; for a monospace face whole cells) and how far right
 * its glyph is set in that room (centred in the cells) */
int fx_advance(const struct font *f, const struct fx_piece *p, int *dx);
/* the piece's glyph at an em of px pixels; the pointer is good while the lock is held (fx_lock .. fx_unlock) */
void fx_lock(void);
void fx_unlock(void);
const struct tt_bitmap *fx_glyph(const struct fx_piece *p, int px);
/* what the chain holds: fonts listed, opened, glyphs cached and their bytes (for a status line or a test) */
void fx_stats(int *fonts, int *open, int *glyphs, int *bytes);

#endif
