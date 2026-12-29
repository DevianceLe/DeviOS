/* term_vt.h -- the terminal emulator core (INTERNAL, not a contract).
 *
 * An xterm-256color subset: programs' output goes in through vt_write, the
 * Terminal window (term.c) reads the grid back to draw it.  No drawing, no
 * kernel services beyond kmalloc/kzalloc/kmfree and mem*: the same file is
 * built on the host for the unit test. */
#ifndef TERM_VT_H
#define TERM_VT_H
#include <stdint.h>

/* a cell: ch is the code point (0 = blank never written, drawn as space)
 * with the attributes in the top 11 bits */
#define VT_CH(c)        ((c) & 0x1FFFFFu)
#define VT_A_BOLD       (1u << 21)
#define VT_A_DIM        (1u << 22)
#define VT_A_ITALIC     (1u << 23)
#define VT_A_UNDER      (1u << 24)
#define VT_A_BLINK      (1u << 25)
#define VT_A_INVERSE    (1u << 26)
#define VT_A_HIDDEN     (1u << 27)
#define VT_A_STRIKE     (1u << 28)
#define VT_A_WIDE       (1u << 29)   /* the left half of a double-width character */
#define VT_A_WIDE2      (1u << 30)   /* the right half (ch 0) */
#define VT_A_MASK       0x7FE00000u
/* colours: VT_COL_DEFAULT, an index 0..255, or VT_COL_RGB | 0xRRGGBB */
#define VT_COL_DEFAULT  0xFFFFFFFFu
#define VT_COL_RGB      0x01000000u
struct vt_cell { uint32_t ch, fg, bg; };

#define VT_M_APPCURSOR  0x001     /* ?1 DECCKM */
#define VT_M_AUTOWRAP   0x002     /* ?7 */
#define VT_M_CURSOR     0x004     /* ?25 the cursor shows */
#define VT_M_ALTSCREEN  0x008     /* ?1049 / ?47 / ?1047 */
#define VT_M_BPASTE     0x010     /* ?2004 bracketed paste */
#define VT_M_INSERT     0x020     /* 4 IRM */
#define VT_M_APPKEYPAD  0x040     /* ESC = */
#define VT_M_ORIGIN     0x080     /* ?6 DECOM */
#define VT_M_MOUSE      0x100     /* ?1000/?1002 */
#define VT_M_MOUSE_SGR  0x200     /* ?1006 */
#define VT_M_CURBLINK   0x400     /* ?12 */

struct vt_line { int n; struct vt_cell c[]; };     /* scrollback line (trimmed) */

struct vt {
    int rows, cols;
    struct vt_cell *scr[2];       /* main and alternate screens, rows*cols */
    int alt;                      /* the alternate screen is shown */
    int cx, cy;                   /* cursor (0-based) */
    int wrapnext;                 /* pending wrap: the cursor sits past the last column */
    int top, bot;                 /* scroll region, inclusive */
    uint32_t attr, fg, bg;        /* current SGR */
    uint32_t modes;
    struct { int cx, cy, wrapnext, g0; uint32_t attr, fg, bg; int origin; } saved[2];
    int g0_dec;                   /* G0 is DEC special graphics (ESC ( 0) */
    uint8_t *tabs;                /* cols bytes: 1 = a tab stop */
    /* scrollback ring (main screen only) */
    struct vt_line **sb;
    int sb_cap, sb_n, sb_head;    /* sb_head: index of the oldest line */
    /* parser */
    int state;
    int params[16], np, priv, inter;
    char osc[256];
    int oscn;
    uint32_t utf, utf_need;
    uint32_t lastch;
    /* outputs */
    char title[128];
    int title_changed;
    uint8_t *dirty;               /* rows bytes */
    int scrolled;                 /* lines scrolled since the last vt_take_scrolled */
    void (*reply)(void *ctx, const char *s, int n);   /* DSR/DA answers to the program */
    void (*bell)(void *ctx);
    void *ctx;
    /* what OSC 10/11/12 queries are told (0xRRGGBB, the window's default
     * foreground, background and cursor; vt_new sets light grey on black) */
    uint32_t col_fg, col_bg, col_cursor;
    int osc_bel;                  /* the OSC string being read ended with BEL (else ST) */
};

struct vt *vt_new(int rows, int cols, int scrollback);
void vt_free(struct vt *v);
void vt_write(struct vt *v, const char *buf, int n);
void vt_resize(struct vt *v, int rows, int cols);
void vt_reset(struct vt *v);
/* Line y of the view: y >= 0 is the screen, y < 0 the scrollback (-1 = the
 * newest).  *n = its cell count (may be < cols for scrollback). 0 if none. */
const struct vt_cell *vt_row(struct vt *v, int y, int *n);
int  vt_sb_lines(struct vt *v);
int  vt_wcwidth(uint32_t cp);
/* Text of a cell range [x0,y0]..[x1,y1] (view coordinates, inclusive) as
 * UTF-8, rows joined by '\n' (trailing blanks dropped); returns the length,
 * NUL-terminated in buf. */
int  vt_text(struct vt *v, int x0, int y0, int x1, int y1, char *buf, int cap);
#endif
