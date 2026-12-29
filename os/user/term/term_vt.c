/* term_vt.c -- the terminal emulator core: an xterm-256color subset
 * (ECMA-48 / VT100 / xterm), see term_vt.h.
 *
 * Supported: C0 BEL BS HT LF VT FF CR (SO/SI ignored); ESC 7 8 c D E M H = >
 * ( 0 / ( B; CSI A B C D E F G H f d ` a e J K L M @ P X S T r s u m h l n c
 * b g t(18 answered, the rest ignored) with ?1 ?6 ?7 ?12 ?25 ?47 ?1047 ?1048
 * ?1049 ?1000 ?1002 ?1006 ?2004 and 4 (IRM); SGR 0-9 21-29 30-37 38;5;n
 * 38;2;r;g;b 39 40-47 48;... 49 90-97 100-107; DSR 5/6; DA (primary and
 * secondary); XTVERSION (CSI > q); DECRQM (CSI ? n $ p, CSI n $ p); OSC 0/2
 * (title), OSC 10/11/12 ? (the colours); other OSC/DCS/APC/PM/SOS strings
 * are skipped; UTF-8 with
 * double-width characters; a scrollback ring for the main screen; xterm's
 * pending-wrap rule; background colour erase. */
#ifdef VT_HOST
#include <stdlib.h>
#include <string.h>
#define kmalloc(n) malloc(n)
#define kzalloc(n) calloc(1, (n))
#define kmfree(p)  free(p)
#else
#include "klib.h"
#endif
#include "term_vt.h"

enum { S_GROUND, S_ESC, S_ESCI, S_CSI, S_OSC, S_OSCESC, S_STR, S_STRESC };

static struct vt_cell *row_of(struct vt *v, int y) { return v->scr[v->alt] + (long)y * v->cols; }
static void dirty(struct vt *v, int y0, int y1)
{
    for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < v->rows; y++) v->dirty[y] = 1;
}
static void blank(struct vt *v, struct vt_cell *c, int n)
{
    for (int i = 0; i < n; i++) { c[i].ch = 0; c[i].fg = VT_COL_DEFAULT; c[i].bg = v->bg; }
}

int vt_wcwidth(uint32_t cp)
{
    static const uint32_t zero[][2] = {
        {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x0610, 0x061A}, {0x064B, 0x065F},
        {0x0E31, 0x0E31}, {0x0E34, 0x0E3A}, {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064},
        {0x20D0, 0x20FF}, {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF}, {0xE0100, 0xE01EF} };
    static const uint32_t wide[][2] = {
        {0x1100, 0x115F}, {0x2329, 0x232A}, {0x2E80, 0x303E}, {0x3041, 0x33FF}, {0x3400, 0x4DBF},
        {0x4E00, 0x9FFF}, {0xA000, 0xA4CF}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE30, 0xFE4F},
        {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x1F300, 0x1F64F}, {0x1F900, 0x1F9FF}, {0x20000, 0x2FFFD},
        {0x30000, 0x3FFFD} };
    if (cp < 0x300) return 1;
    for (unsigned i = 0; i < sizeof zero / sizeof zero[0]; i++)
        if (cp >= zero[i][0] && cp <= zero[i][1]) return 0;
    for (unsigned i = 0; i < sizeof wide / sizeof wide[0]; i++)
        if (cp >= wide[i][0] && cp <= wide[i][1]) return 2;
    return 1;
}

/* ------------------------------------------------------------ scrollback */
static void sb_push(struct vt *v, const struct vt_cell *c)
{
    if (!v->sb_cap) return;
    int n = v->cols;
    while (n > 0 && !c[n - 1].ch && c[n - 1].bg == VT_COL_DEFAULT) n--;
    struct vt_line *l = kmalloc(sizeof *l + sizeof(struct vt_cell) * (size_t)(n ? n : 1));
    if (!l) return;
    l->n = n;
    memcpy(l->c, c, sizeof(struct vt_cell) * (size_t)n);
    if (v->sb_n == v->sb_cap) {
        kmfree(v->sb[v->sb_head]);
        v->sb[v->sb_head] = l;
        v->sb_head = (v->sb_head + 1) % v->sb_cap;
    } else {
        v->sb[(v->sb_head + v->sb_n) % v->sb_cap] = l;
        v->sb_n++;
    }
}
int vt_sb_lines(struct vt *v) { return v->alt ? 0 : v->sb_n; }

/* --------------------------------------------------------------- scrolling */
static void scroll_up(struct vt *v, int top, int bot, int n)
{
    if (n <= 0) return;
    int h = bot - top + 1;
    if (n > h) n = h;
    if (!v->alt && top == 0)
        for (int i = 0; i < n; i++) sb_push(v, row_of(v, i));
    memmove(row_of(v, top), row_of(v, top + n), sizeof(struct vt_cell) * (size_t)((h - n) * v->cols));
    blank(v, row_of(v, bot - n + 1), n * v->cols);
    dirty(v, top, bot);
    v->scrolled += n;
}
static void scroll_down(struct vt *v, int top, int bot, int n)
{
    if (n <= 0) return;
    int h = bot - top + 1;
    if (n > h) n = h;
    memmove(row_of(v, top + n), row_of(v, top), sizeof(struct vt_cell) * (size_t)((h - n) * v->cols));
    blank(v, row_of(v, top), n * v->cols);
    dirty(v, top, bot);
}
static void index_down(struct vt *v)            /* LF / IND */
{
    if (v->cy == v->bot) scroll_up(v, v->top, v->bot, 1);
    else if (v->cy < v->rows - 1) v->cy++;
}
static void index_up(struct vt *v)              /* RI */
{
    if (v->cy == v->top) scroll_down(v, v->top, v->bot, 1);
    else if (v->cy > 0) v->cy--;
}

/* ------------------------------------------------------------------ setup */
static void tabs_reset(struct vt *v)
{
    for (int i = 0; i < v->cols; i++) v->tabs[i] = i && !(i % 8);
}
static void soft_state(struct vt *v)
{
    v->attr = 0;
    v->fg = v->bg = VT_COL_DEFAULT;
    v->top = 0;
    v->bot = v->rows - 1;
    v->modes = VT_M_AUTOWRAP | VT_M_CURSOR;
    v->g0_dec = 0;
    v->wrapnext = 0;
}
void vt_reset(struct vt *v)
{
    v->alt = 0;
    soft_state(v);
    blank(v, v->scr[0], v->rows * v->cols);
    blank(v, v->scr[1], v->rows * v->cols);
    v->cx = v->cy = 0;
    memset(v->saved, 0, sizeof v->saved);
    for (int i = 0; i < 2; i++) { v->saved[i].fg = v->saved[i].bg = VT_COL_DEFAULT; }
    tabs_reset(v);
    v->state = S_GROUND;
    v->utf_need = 0;
    v->title[0] = 0;
    v->title_changed = 1;
    dirty(v, 0, v->rows - 1);
}
struct vt *vt_new(int rows, int cols, int scrollback)
{
    if (rows < 1) rows = 1;
    if (cols < 2) cols = 2;
    struct vt *v = kzalloc(sizeof *v);
    if (!v) return 0;
    v->rows = rows;
    v->cols = cols;
    v->scr[0] = kmalloc(sizeof(struct vt_cell) * (size_t)(rows * cols));
    v->scr[1] = kmalloc(sizeof(struct vt_cell) * (size_t)(rows * cols));
    v->tabs = kmalloc((size_t)cols);
    v->dirty = kzalloc((size_t)rows);
    if (scrollback > 0) v->sb = kzalloc(sizeof(struct vt_line *) * (size_t)scrollback);
    if (!v->scr[0] || !v->scr[1] || !v->tabs || !v->dirty || (scrollback > 0 && !v->sb)) { vt_free(v); return 0; }
    v->sb_cap = scrollback > 0 ? scrollback : 0;
    v->col_fg = v->col_cursor = 0xE5E5E5;
    v->col_bg = 0x000000;
    vt_reset(v);
    return v;
}
void vt_free(struct vt *v)
{
    if (!v) return;
    for (int i = 0; i < v->sb_n; i++) kmfree(v->sb[(v->sb_head + i) % v->sb_cap]);
    kmfree(v->sb);
    kmfree(v->scr[0]);
    kmfree(v->scr[1]);
    kmfree(v->tabs);
    kmfree(v->dirty);
    kmfree(v);
}
void vt_resize(struct vt *v, int rows, int cols)
{
    if (rows < 1) rows = 1;
    if (cols < 2) cols = 2;
    if (rows == v->rows && cols == v->cols) return;
    struct vt_cell *ns[2];
    uint8_t *nt = kmalloc((size_t)cols), *nd = kzalloc((size_t)rows);
    ns[0] = kmalloc(sizeof(struct vt_cell) * (size_t)(rows * cols));
    ns[1] = kmalloc(sizeof(struct vt_cell) * (size_t)(rows * cols));
    if (!nt || !nd || !ns[0] || !ns[1]) { kmfree(nt); kmfree(nd); kmfree(ns[0]); kmfree(ns[1]); return; }
    uint32_t bg = v->bg;
    v->bg = VT_COL_DEFAULT;
    /* the main screen: lines that no longer fit above the cursor go to the
     * scrollback, so the cursor's line stays on screen */
    for (int k = 0; k < 2; k++) {
        int shift = 0, cy = k == v->alt ? v->cy : v->saved[k].cy;
        if (cy >= rows) shift = cy - rows + 1;
        int savealt = v->alt;
        v->alt = k;
        if (k == 0) for (int y = 0; y < shift; y++) sb_push(v, row_of(v, y));
        v->alt = savealt;
        blank(v, ns[k], rows * cols);
        for (int y = 0; y < rows && y + shift < v->rows; y++) {
            const struct vt_cell *src = v->scr[k] + (long)(y + shift) * v->cols;
            int n = cols < v->cols ? cols : v->cols;
            memcpy(ns[k] + (long)y * cols, src, sizeof(struct vt_cell) * (size_t)n);
            if (n < v->cols && (ns[k][(long)y * cols + n - 1].ch & VT_A_WIDE))   /* a cut wide char */
                blank(v, ns[k] + (long)y * cols + n - 1, 1);
        }
        if (k == v->alt) v->cy -= shift; else v->saved[k].cy -= shift;
        kmfree(v->scr[k]);
        v->scr[k] = ns[k];
    }
    v->bg = bg;
    kmfree(v->tabs);
    kmfree(v->dirty);
    v->tabs = nt;
    v->dirty = nd;
    v->rows = rows;
    v->cols = cols;
    tabs_reset(v);
    v->top = 0;
    v->bot = rows - 1;
    if (v->cx >= cols) v->cx = cols - 1;
    if (v->cy >= rows) v->cy = rows - 1;
    if (v->cy < 0) v->cy = 0;
    for (int k = 0; k < 2; k++) {
        if (v->saved[k].cx >= cols) v->saved[k].cx = cols - 1;
        if (v->saved[k].cy >= rows) v->saved[k].cy = rows - 1;
        if (v->saved[k].cy < 0) v->saved[k].cy = 0;
    }
    v->wrapnext = 0;
    dirty(v, 0, rows - 1);
}

/* ------------------------------------------------------------- printing */
static const uint16_t dec_gfx[32] = {          /* ESC ( 0: 0x5F..0x7E */
    0x00A0, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518,
    0x2510, 0x250C, 0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534,
    0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7 };

static void fix_wide(struct vt *v, struct vt_cell *r, int x)
{
    /* overwriting half of a double-width character blanks the other half */
    if (r[x].ch & VT_A_WIDE2 && x > 0) blank(v, &r[x - 1], 1);
    if (r[x].ch & VT_A_WIDE && x + 1 < v->cols) blank(v, &r[x + 1], 1);
}
static void put_char(struct vt *v, uint32_t cp)
{
    if (v->g0_dec && cp >= 0x5F && cp <= 0x7E) cp = dec_gfx[cp - 0x5F];
    int w = vt_wcwidth(cp);
    if (w == 0) return;                       /* combining marks: not drawn */
    if (v->wrapnext) {
        if (v->modes & VT_M_AUTOWRAP) { v->cx = 0; index_down(v); }
        v->wrapnext = 0;
    }
    if (w == 2 && v->cx == v->cols - 1) {     /* does not fit: wrap first */
        if (v->modes & VT_M_AUTOWRAP) {
            struct vt_cell *r = row_of(v, v->cy);
            fix_wide(v, r, v->cx);
            blank(v, &r[v->cx], 1);
            v->cx = 0;
            index_down(v);
        } else {
            v->cx = v->cols - 2;
        }
    }
    struct vt_cell *r = row_of(v, v->cy);
    if (v->modes & VT_M_INSERT) {
        int n = v->cols - v->cx - w;
        if (n > 0) memmove(&r[v->cx + w], &r[v->cx], sizeof *r * (size_t)n);
    }
    fix_wide(v, r, v->cx);
    if (w == 2) fix_wide(v, r, v->cx + 1);
    r[v->cx].ch = cp | v->attr | (w == 2 ? VT_A_WIDE : 0);
    r[v->cx].fg = v->fg;
    r[v->cx].bg = v->bg;
    if (w == 2) {
        r[v->cx + 1].ch = v->attr | VT_A_WIDE2;
        r[v->cx + 1].fg = v->fg;
        r[v->cx + 1].bg = v->bg;
    }
    v->dirty[v->cy] = 1;
    v->lastch = cp;
    v->cx += w;
    if (v->cx >= v->cols) {
        v->cx = v->cols - 1;
        if (v->modes & VT_M_AUTOWRAP) v->wrapnext = 1;
    }
}

/* --------------------------------------------------------------- replies */
static void reply(struct vt *v, const char *s)
{
    int n = 0;
    while (s[n]) n++;
    if (v->reply) v->reply(v->ctx, s, n);
}
static char *utoa_(char *p, unsigned u)
{
    char t[12];
    int n = 0;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (n) *p++ = t[--n];
    return p;
}

/* ----------------------------------------------------------------- CSI */
static int P(struct vt *v, int i, int def) { return i < v->np && v->params[i] > 0 ? v->params[i] : def; }
static void clamp_cursor(struct vt *v)
{
    if (v->cx < 0) v->cx = 0;
    if (v->cx >= v->cols) v->cx = v->cols - 1;
    int lo = (v->modes & VT_M_ORIGIN) ? v->top : 0, hi = (v->modes & VT_M_ORIGIN) ? v->bot : v->rows - 1;
    if (v->cy < lo) v->cy = lo;
    if (v->cy > hi) v->cy = hi;
}
static void save_cursor(struct vt *v)
{
    int k = v->alt;
    v->saved[k].cx = v->cx; v->saved[k].cy = v->cy; v->saved[k].wrapnext = v->wrapnext;
    v->saved[k].attr = v->attr; v->saved[k].fg = v->fg; v->saved[k].bg = v->bg;
    v->saved[k].g0 = v->g0_dec;
    v->saved[k].origin = !!(v->modes & VT_M_ORIGIN);
}
static void restore_cursor(struct vt *v)
{
    int k = v->alt;
    v->cx = v->saved[k].cx; v->cy = v->saved[k].cy; v->wrapnext = v->saved[k].wrapnext;
    v->attr = v->saved[k].attr; v->fg = v->saved[k].fg; v->bg = v->saved[k].bg;
    v->g0_dec = v->saved[k].g0;
    if (v->saved[k].origin) v->modes |= VT_M_ORIGIN; else v->modes &= ~VT_M_ORIGIN;
    if (v->cx >= v->cols) v->cx = v->cols - 1;
    if (v->cy >= v->rows) v->cy = v->rows - 1;
}
static void set_alt(struct vt *v, int on, int clear)
{
    if (on == v->alt) return;
    v->alt = on;
    if (on && clear) blank(v, v->scr[1], v->rows * v->cols);
    if (on) v->modes |= VT_M_ALTSCREEN; else v->modes &= ~VT_M_ALTSCREEN;
    dirty(v, 0, v->rows - 1);
}
static void sgr(struct vt *v)
{
    if (!v->np) { v->np = 1; v->params[0] = 0; }
    for (int i = 0; i < v->np; i++) {
        int p = v->params[i] < 0 ? 0 : v->params[i];
        switch (p) {
        case 0: v->attr = 0; v->fg = v->bg = VT_COL_DEFAULT; break;
        case 1: v->attr |= VT_A_BOLD; break;
        case 2: v->attr |= VT_A_DIM; break;
        case 3: v->attr |= VT_A_ITALIC; break;
        case 4: v->attr |= VT_A_UNDER; break;
        case 5: case 6: v->attr |= VT_A_BLINK; break;
        case 7: v->attr |= VT_A_INVERSE; break;
        case 8: v->attr |= VT_A_HIDDEN; break;
        case 9: v->attr |= VT_A_STRIKE; break;
        case 21: v->attr |= VT_A_UNDER; break;        /* doubly underlined: shown as underlined */
        case 22: v->attr &= ~(VT_A_BOLD | VT_A_DIM); break;
        case 23: v->attr &= ~VT_A_ITALIC; break;
        case 24: v->attr &= ~VT_A_UNDER; break;
        case 25: v->attr &= ~VT_A_BLINK; break;
        case 27: v->attr &= ~VT_A_INVERSE; break;
        case 28: v->attr &= ~VT_A_HIDDEN; break;
        case 29: v->attr &= ~VT_A_STRIKE; break;
        case 39: v->fg = VT_COL_DEFAULT; break;
        case 49: v->bg = VT_COL_DEFAULT; break;
        case 38: case 48: {
            uint32_t col = VT_COL_DEFAULT;
            int mode = i + 1 < v->np ? v->params[i + 1] : -1;
            if (mode == 5 && i + 2 < v->np) { col = (uint32_t)(v->params[i + 2] & 255); i += 2; }
            else if (mode == 2 && i + 4 < v->np) {
                col = VT_COL_RGB | (uint32_t)(v->params[i + 2] & 255) << 16 | (uint32_t)(v->params[i + 3] & 255) << 8 |
                      (uint32_t)(v->params[i + 4] & 255);
                i += 4;
            } else { i = v->np; break; }
            if (p == 38) v->fg = col; else v->bg = col;
            break; }
        default:
            if (p >= 30 && p <= 37) v->fg = (uint32_t)(p - 30);
            else if (p >= 40 && p <= 47) v->bg = (uint32_t)(p - 40);
            else if (p >= 90 && p <= 97) v->fg = (uint32_t)(p - 90 + 8);
            else if (p >= 100 && p <= 107) v->bg = (uint32_t)(p - 100 + 8);
        }
    }
}
static void modes(struct vt *v, int on)
{
    for (int i = 0; i < (v->np ? v->np : 1); i++) {
        int p = v->params[i];
        if (!v->priv) {
            if (p == 4) { if (on) v->modes |= VT_M_INSERT; else v->modes &= ~VT_M_INSERT; }
            continue;
        }
        uint32_t m = 0;
        switch (p) {
        case 1: m = VT_M_APPCURSOR; break;
        case 6: m = VT_M_ORIGIN; break;
        case 7: m = VT_M_AUTOWRAP; break;
        case 12: m = VT_M_CURBLINK; break;
        case 25: m = VT_M_CURSOR; break;
        case 1000: case 1002: m = VT_M_MOUSE; break;
        case 1006: m = VT_M_MOUSE_SGR; break;
        case 2004: m = VT_M_BPASTE; break;
        case 47: case 1047: if (!on && p == 1047) blank(v, v->scr[1], v->rows * v->cols); set_alt(v, on, 0); continue;
        case 1048: if (on) save_cursor(v); else restore_cursor(v); continue;
        case 1049:
            if (on) { save_cursor(v); set_alt(v, 1, 1); }
            else { set_alt(v, 0, 0); restore_cursor(v); }
            continue;
        default: continue;
        }
        if (on) v->modes |= m; else v->modes &= ~m;
        if (p == 6) { v->cx = 0; v->cy = on ? v->top : 0; }
        if (p == 7 && !on) v->wrapnext = 0;
        if (p == 25) v->dirty[v->cy] = 1;
    }
}
/* DECRQM's answer for mode m (private when v->priv): 1 set, 2 reset, 0 not known.  Synchronized output
 * (?2026) is not done here. */
static int mode_state(struct vt *v, int m)
{
    uint32_t b = 0;
    if (!v->priv) return m == 4 ? ((v->modes & VT_M_INSERT) ? 1 : 2) : 0;
    switch (m) {
    case 1: b = VT_M_APPCURSOR; break;
    case 6: b = VT_M_ORIGIN; break;
    case 7: b = VT_M_AUTOWRAP; break;
    case 12: b = VT_M_CURBLINK; break;
    case 25: b = VT_M_CURSOR; break;
    case 1000: case 1002: b = VT_M_MOUSE; break;
    case 1006: b = VT_M_MOUSE_SGR; break;
    case 2004: b = VT_M_BPASTE; break;
    case 47: case 1047: case 1049: return v->alt ? 1 : 2;
    default: return 0;
    }
    return (v->modes & b) ? 1 : 2;
}
static void csi(struct vt *v, int f)
{
    struct vt_cell *r;
    int n;
    if (!strchr("mncpqt", f)) v->wrapnext = 0;   /* (most moves cancel a pending wrap; not the answers or modes) */
    switch (f) {
    case 'A': v->cy -= P(v, 0, 1); if (v->cy < v->top && v->cy + P(v, 0, 1) >= v->top) v->cy = v->top; clamp_cursor(v); break;
    case 'B': case 'e': v->cy += P(v, 0, 1); if (v->cy > v->bot && v->cy - P(v, 0, 1) <= v->bot) v->cy = v->bot; clamp_cursor(v); break;
    case 'C': case 'a': v->cx += P(v, 0, 1); clamp_cursor(v); break;
    case 'D': v->cx -= P(v, 0, 1); clamp_cursor(v); break;
    case 'E': v->cy += P(v, 0, 1); if (v->cy > v->bot && v->cy - P(v, 0, 1) <= v->bot) v->cy = v->bot; v->cx = 0; clamp_cursor(v); break;
    case 'F': v->cy -= P(v, 0, 1); if (v->cy < v->top && v->cy + P(v, 0, 1) >= v->top) v->cy = v->top; v->cx = 0; clamp_cursor(v); break;
    case 'G': case '`': v->cx = P(v, 0, 1) - 1; clamp_cursor(v); break;
    case 'H': case 'f':
        v->cy = P(v, 0, 1) - 1 + ((v->modes & VT_M_ORIGIN) ? v->top : 0);
        v->cx = P(v, 1, 1) - 1;
        clamp_cursor(v);
        break;
    case 'd': v->cy = P(v, 0, 1) - 1 + ((v->modes & VT_M_ORIGIN) ? v->top : 0); clamp_cursor(v); break;
    case 'J':
        n = P(v, 0, 0);
        if (n == 0) {
            r = row_of(v, v->cy);
            blank(v, r + v->cx, v->cols - v->cx);
            if (v->cy + 1 < v->rows) blank(v, row_of(v, v->cy + 1), (v->rows - v->cy - 1) * v->cols);
            dirty(v, v->cy, v->rows - 1);
        } else if (n == 1) {
            if (v->cy) blank(v, row_of(v, 0), v->cy * v->cols);
            blank(v, row_of(v, v->cy), v->cx + 1);
            dirty(v, 0, v->cy);
        } else if (n == 2) {
            blank(v, row_of(v, 0), v->rows * v->cols);
            dirty(v, 0, v->rows - 1);
        } else if (n == 3 && !v->alt) {          /* xterm: the saved lines only */
            for (int i = 0; i < v->sb_n; i++) kmfree(v->sb[(v->sb_head + i) % v->sb_cap]);
            v->sb_n = v->sb_head = 0;
            v->scrolled = 0;
        }
        break;
    case 'K':
        n = P(v, 0, 0);
        r = row_of(v, v->cy);
        if (n == 0) blank(v, r + v->cx, v->cols - v->cx);
        else if (n == 1) blank(v, r, v->cx + 1);
        else blank(v, r, v->cols);
        v->dirty[v->cy] = 1;
        break;
    case 'L':
        if (v->cy < v->top || v->cy > v->bot) break;
        scroll_down(v, v->cy, v->bot, P(v, 0, 1));
        v->cx = 0;
        break;
    case 'M':                      /* DL: never feeds the scrollback */
        if (v->cy < v->top || v->cy > v->bot) break;
        { int h = v->bot - v->cy + 1, k = P(v, 0, 1);
          if (k > h) k = h;
          memmove(row_of(v, v->cy), row_of(v, v->cy + k), sizeof(struct vt_cell) * (size_t)((h - k) * v->cols));
          blank(v, row_of(v, v->bot - k + 1), k * v->cols);
          dirty(v, v->cy, v->bot); }
        v->cx = 0;
        break;
    case '@':
        n = P(v, 0, 1);
        r = row_of(v, v->cy);
        if (n > v->cols - v->cx) n = v->cols - v->cx;
        memmove(r + v->cx + n, r + v->cx, sizeof *r * (size_t)(v->cols - v->cx - n));
        blank(v, r + v->cx, n);
        v->dirty[v->cy] = 1;
        break;
    case 'P':
        n = P(v, 0, 1);
        r = row_of(v, v->cy);
        if (n > v->cols - v->cx) n = v->cols - v->cx;
        memmove(r + v->cx, r + v->cx + n, sizeof *r * (size_t)(v->cols - v->cx - n));
        blank(v, r + v->cols - n, n);
        v->dirty[v->cy] = 1;
        break;
    case 'X':
        n = P(v, 0, 1);
        if (n > v->cols - v->cx) n = v->cols - v->cx;
        blank(v, row_of(v, v->cy) + v->cx, n);
        v->dirty[v->cy] = 1;
        break;
    case 'S': if (!v->priv) scroll_up(v, v->top, v->bot, P(v, 0, 1)); break;
    case 'T': if (!v->priv && v->np <= 1) scroll_down(v, v->top, v->bot, P(v, 0, 1)); break;
    case 'b':
        n = P(v, 0, 1);
        if (n > 65535) n = 65535;
        for (int i = 0; i < n && v->lastch; i++) put_char(v, v->lastch);
        break;
    case 'r':
        if (v->priv) break;
        { int t = P(v, 0, 1) - 1, b = P(v, 1, v->rows) - 1;
          if (b >= v->rows) b = v->rows - 1;
          if (t < b) { v->top = t; v->bot = b; v->cx = 0; v->cy = (v->modes & VT_M_ORIGIN) ? t : 0; } }
        break;
    case 's': if (!v->priv) save_cursor(v); break;
    case 'u': if (!v->priv) restore_cursor(v); break;
    case 'm': if (!v->priv && !v->inter) sgr(v); break;
    case 'h': modes(v, 1); break;
    case 'l': modes(v, 0); break;
    case 'g':
        n = P(v, 0, 0);
        if (n == 0) v->tabs[v->cx] = 0;
        else if (n == 3) memset(v->tabs, 0, (size_t)v->cols);
        break;
    case 'n':
        if (v->priv) break;
        if (P(v, 0, 0) == 5) reply(v, "\033[0n");
        else if (P(v, 0, 0) == 6) {
            char b[32], *p = b;
            *p++ = 27; *p++ = '[';
            p = utoa_(p, (unsigned)(v->cy + 1 - ((v->modes & VT_M_ORIGIN) ? v->top : 0)));
            *p++ = ';';
            p = utoa_(p, (unsigned)(v->cx + 1));
            *p++ = 'R';
            *p = 0;
            reply(v, b);
        }
        break;
    case 'c':
        if (v->priv == '>') reply(v, "\033[>0;276;0c");
        else if (!v->priv && P(v, 0, 0) == 0) reply(v, "\033[?62;22c");
        break;
    case 'q':                      /* XTVERSION (CSI SP q, the cursor's shape, stays ignored) */
        if (v->priv == '>' && !v->inter && P(v, 0, 0) == 0) reply(v, "\033P>|DeviOS Terminal\033\\");
        break;
    case 'p':                      /* DECRQM, is mode n set (1), reset (2), not known (0) */
        if (v->inter == '$' && (!v->priv || v->priv == '?')) {
            char b[32], *p = b;
            int m = P(v, 0, 0);
            *p++ = 27; *p++ = '[';
            if (v->priv) *p++ = '?';
            p = utoa_(p, (unsigned)m);
            *p++ = ';';
            *p++ = (char)('0' + mode_state(v, m));
            *p++ = '$'; *p++ = 'y';
            *p = 0;
            reply(v, b);
        }
        break;
    case 't':                      /* 18 = the text area in characters; other window ops ignored */
        if (!v->priv && !v->inter && P(v, 0, 0) == 18) {
            char b[32], *p = b;
            *p++ = 27; *p++ = '['; *p++ = '8'; *p++ = ';';
            p = utoa_(p, (unsigned)v->rows);
            *p++ = ';';
            p = utoa_(p, (unsigned)v->cols);
            *p++ = 't';
            *p = 0;
            reply(v, b);
        }
        break;
    default:
        break;                     /* other window ops, p ...: ignored */
    }
    if (v->cy >= 0 && v->cy < v->rows) v->dirty[v->cy] = 1;
}

/* ------------------------------------------------------------- the parser */
static void control(struct vt *v, uint8_t c)
{
    switch (c) {
    case 7: if (v->bell) v->bell(v->ctx); break;
    case 8: v->wrapnext = 0; if (v->cx > 0) v->cx--; break;
    case 9:
        v->wrapnext = 0;
        while (v->cx < v->cols - 1) { v->cx++; if (v->tabs[v->cx]) break; }
        break;
    case 10: case 11: case 12: v->wrapnext = 0; index_down(v); break;
    case 13: v->wrapnext = 0; v->cx = 0; break;
    default: break;
    }
}
static void osc_done(struct vt *v)
{
    v->osc[v->oscn] = 0;
    int i = 0, ps = 0;
    while (v->osc[i] >= '0' && v->osc[i] <= '9') ps = ps * 10 + (v->osc[i++] - '0');
    if (v->osc[i] != ';') return;
    i++;
    if (ps == 0 || ps == 2) {
        int n = 0;
        while (v->osc[i] && n < (int)sizeof v->title - 1) v->title[n++] = v->osc[i++];
        v->title[n] = 0;
        v->title_changed = 1;
    } else if (ps >= 10 && ps <= 12 && v->osc[i] == '?' && !v->osc[i + 1]) {
        /* the default colours, as xterm says them (rgb:RRRR/GGGG/BBBB, the query's own ending) */
        static const char hx[] = "0123456789abcdef";
        uint32_t c = ps == 10 ? v->col_fg : ps == 11 ? v->col_bg : v->col_cursor;
        char b[40], *p = b;
        *p++ = 27; *p++ = ']'; *p++ = '1'; *p++ = (char)('0' + ps - 10); *p++ = ';';
        *p++ = 'r'; *p++ = 'g'; *p++ = 'b'; *p++ = ':';
        for (int k = 16; k >= 0; k -= 8) {
            unsigned x = (c >> k) & 0xFF;
            *p++ = hx[x >> 4]; *p++ = hx[x & 15]; *p++ = hx[x >> 4]; *p++ = hx[x & 15];
            *p++ = k ? '/' : 0;
        }
        p--;
        if (v->osc_bel) *p++ = 7;
        else { *p++ = 27; *p++ = '\\'; }
        *p = 0;
        reply(v, b);
    }
}
static void esc_final(struct vt *v, uint8_t c)
{
    if (v->inter == '(') { v->g0_dec = c == '0'; return; }
    if (v->inter) return;                      /* ESC ) x, ESC # 8 ...: ignored */
    switch (c) {
    case '7': save_cursor(v); break;
    case '8': restore_cursor(v); v->dirty[v->cy] = 1; break;
    case 'c': vt_reset(v); break;
    case 'D': v->wrapnext = 0; index_down(v); break;
    case 'E': v->wrapnext = 0; v->cx = 0; index_down(v); break;
    case 'M': v->wrapnext = 0; index_up(v); break;
    case 'H': v->tabs[v->cx] = 1; break;
    case '=': v->modes |= VT_M_APPKEYPAD; break;
    case '>': v->modes &= ~VT_M_APPKEYPAD; break;
    default: break;
    }
}
static void byte_in(struct vt *v, uint8_t c)
{
    if (c == 0x18 || c == 0x1A) { v->state = S_GROUND; return; }          /* CAN, SUB */
    switch (v->state) {
    case S_GROUND:
        if (c == 27) { v->state = S_ESC; v->inter = 0; return; }
        if (c < 0x20 || c == 0x7F) { control(v, c); return; }
        put_char(v, c);
        return;
    case S_ESC:
        if (c == 27) { v->inter = 0; return; }
        if (c < 0x20) { control(v, c); return; }
        if (c == '[') { v->state = S_CSI; v->np = 0; v->priv = 0; v->inter = 0; memset(v->params, 0, sizeof v->params); v->params[0] = -1; return; }
        if (c == ']') { v->state = S_OSC; v->oscn = 0; return; }
        if (c == 'P' || c == 'X' || c == '^' || c == '_') { v->state = S_STR; return; }
        if (c >= 0x20 && c <= 0x2F) { v->inter = c; v->state = S_ESCI; return; }
        v->state = S_GROUND;
        esc_final(v, c);
        return;
    case S_ESCI:
        if (c < 0x20) { control(v, c); return; }
        if (c >= 0x20 && c <= 0x2F) return;
        v->state = S_GROUND;
        esc_final(v, c);
        return;
    case S_CSI:
        if (c == 27) { v->state = S_ESC; v->inter = 0; return; }
        if (c < 0x20) { control(v, c); return; }
        if (c >= '0' && c <= '9') {
            if (!v->np) v->np = 1;
            int *p = &v->params[v->np - 1];
            if (*p < 0) *p = 0;
            if (*p < 100000) *p = *p * 10 + (c - '0');
            return;
        }
        if (c == ';' || c == ':') {
            if (!v->np) v->np = 1;
            if (v->np < 16) { v->np++; v->params[v->np - 1] = -1; }
            return;
        }
        if (c >= '<' && c <= '?') { v->priv = c; return; }
        if (c >= 0x20 && c <= 0x2F) { v->inter = c; return; }
        v->state = S_GROUND;
        for (int i = 0; i < v->np; i++) if (v->params[i] < 0) v->params[i] = 0;
        if (c >= 0x40 && c <= 0x7E) csi(v, c);
        return;
    case S_OSC:
        if (c == 7) { v->osc_bel = 1; osc_done(v); v->state = S_GROUND; return; }
        if (c == 27) { v->state = S_OSCESC; return; }
        if (v->oscn < (int)sizeof v->osc - 1) v->osc[v->oscn++] = (char)c;
        return;
    case S_OSCESC:
        v->state = S_GROUND;
        if (c == '\\') { v->osc_bel = 0; osc_done(v); }
        else byte_in(v, c);                   /* not ST: treat as a new ESC sequence */
        return;
    case S_STR:
        if (c == 27) v->state = S_STRESC;
        else if (c == 7) v->state = S_GROUND;
        return;
    case S_STRESC:
        v->state = c == '\\' ? S_GROUND : S_STR;
        return;
    }
}
void vt_write(struct vt *v, const char *buf, int n)
{
    const uint8_t *s = (const uint8_t *)buf;
    for (int i = 0; i < n; i++) {
        uint8_t c = s[i];
        if (v->utf_need) {
            if ((c & 0xC0) == 0x80) {
                v->utf = v->utf << 6 | (c & 0x3F);
                if (--v->utf_need == 0) {
                    uint32_t cp = v->utf;
                    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
                    if (v->state == S_GROUND) put_char(v, cp);
                    else if (v->state == S_OSC && v->oscn < (int)sizeof v->osc - 4) {
                        /* keep UTF-8 in titles */
                        if (cp < 0x800) { v->osc[v->oscn++] = (char)(0xC0 | cp >> 6); }
                        else if (cp < 0x10000) { v->osc[v->oscn++] = (char)(0xE0 | cp >> 12); v->osc[v->oscn++] = (char)(0x80 | ((cp >> 6) & 63)); }
                        else { v->osc[v->oscn++] = (char)(0xF0 | cp >> 18); v->osc[v->oscn++] = (char)(0x80 | ((cp >> 12) & 63)); v->osc[v->oscn++] = (char)(0x80 | ((cp >> 6) & 63)); }
                        v->osc[v->oscn++] = (char)(0x80 | (cp & 63));
                    }
                }
                continue;
            }
            v->utf_need = 0;
            if (v->state == S_GROUND) put_char(v, 0xFFFD);
        }
        if (c >= 0xC2 && c <= 0xF4) {
            v->utf_need = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
            v->utf = c & (c >= 0xF0 ? 0x07 : c >= 0xE0 ? 0x0F : 0x1F);
            continue;
        }
        if (c >= 0x80) { if (v->state == S_GROUND) put_char(v, 0xFFFD); continue; }
        byte_in(v, c);
    }
}

/* ---------------------------------------------------------------- reading */
const struct vt_cell *vt_row(struct vt *v, int y, int *n)
{
    if (y >= 0) {
        if (y >= v->rows) return 0;
        *n = v->cols;
        return row_of(v, y);
    }
    if (v->alt) return 0;
    int i = v->sb_n + y;
    if (i < 0) return 0;
    struct vt_line *l = v->sb[(v->sb_head + i) % v->sb_cap];
    *n = l->n;
    return l->c;
}
static int put_utf8(char *p, uint32_t cp)
{
    if (cp < 0x80) { p[0] = (char)cp; return 1; }
    if (cp < 0x800) { p[0] = (char)(0xC0 | cp >> 6); p[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { p[0] = (char)(0xE0 | cp >> 12); p[1] = (char)(0x80 | ((cp >> 6) & 63)); p[2] = (char)(0x80 | (cp & 63)); return 3; }
    p[0] = (char)(0xF0 | cp >> 18); p[1] = (char)(0x80 | ((cp >> 12) & 63)); p[2] = (char)(0x80 | ((cp >> 6) & 63)); p[3] = (char)(0x80 | (cp & 63));
    return 4;
}
int vt_text(struct vt *v, int x0, int y0, int x1, int y1, char *buf, int cap)
{
    int o = 0;
    if (cap <= 0) return 0;
    for (int y = y0; y <= y1; y++) {
        int n = 0;
        const struct vt_cell *r = vt_row(v, y, &n);
        int a = y == y0 ? x0 : 0, b = y == y1 ? x1 : v->cols - 1;
        int line_start = o;
        for (int x = a; r && x <= b && x < n; x++) {
            if (r[x].ch & VT_A_WIDE2) continue;
            uint32_t cp = VT_CH(r[x].ch);
            if (!cp) cp = ' ';
            if (o + 5 >= cap) break;
            o += put_utf8(buf + o, cp);
        }
        while (o > line_start && buf[o - 1] == ' ') o--;
        if (y != y1 && o + 1 < cap) buf[o++] = '\n';
    }
    buf[o] = 0;
    return o;
}
