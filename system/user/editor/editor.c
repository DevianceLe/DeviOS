/* editor.c -- the Editor app : a plain-text editor on ui.h.
 *
 * The text is an array of lines (UTF-8 bytes, no '\n'); a file "a\nb\n" is
 * the lines "a", "b", "" and saves back byte for byte.  Undo/redo keep
 * insert/delete records in groups (typing groups by word; every other edit
 * is its own group).  Painting draws only the visible lines of a scrolling
 * canvas, so a 1 MiB file opens and scrolls at once.  Tabs show as 4-column
 * stops.  Menus: File (New, Open, Save, Save As, Close), Edit (Undo, Redo,
 * Cut, Copy, Paste, Select All), Search (Find, Find Next, Replace All, Go to
 * Line).  Closing with unsaved changes asks Save / Don't save / Cancel.
 *
 * The Editor is also the text viewer (the Text Viewer was merged into
 * it).  A file it can't write (read-only mount, no write permission, not a
 * regular file) or one with zero bytes in it opens read-only: a "Read-only"
 * note across the top, edits refused, Save does Save As (a copy that can be
 * edited).  `textview FILE` (and launching app "textview", or "--read-only=FILE"
 * as the argument) opens a file read-only on purpose; then the note has an
 * Edit button when the file can be written.  Read-only, Space pages down and
 * Esc closes the window, as the Text Viewer did.
 *
 * Markers: "editor: open <path> <bytes> bytes <lines> lines <ms> ms[ read-only (<why>)]",
 * "editor: editable <path>",
 * "editor: saved <path> <bytes> bytes", "editor: undo <n left>",
 * "editor: redo", "editor: found <line>:<col>", "editor: not found",
 * "editor: replaced <n>", "editor: ask save", "editor: close". */
#include "r3apps.h"
#include "ui.h"
#include "font.h"
#include "vfs.h"
#include "clock.h"
#include "debug.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"              /* ring 3 : the state file's fd */
#endif

#define E_MAXFILE (16u << 20)
#define E_TAB 4
#define E_STATUS_H 28
#define E_UNDO_MAX 2000
#define E_BAR_H 34              /* the read-only note */
#define E_RO_ARG "--read-only="  /* editor_launch's argument for a read-only open (ui_app.c's "textview") */
#define E_RO_ARG_N 12

/* why a window is read-only (0: it is not) */
enum { E_RO_ASKED = 1, E_RO_FILE, E_RO_BINARY };

enum {
    C_NEW = 1, C_OPEN, C_SAVE, C_SAVEAS, C_CLOSE, C_UNDO, C_REDO, C_CUT, C_COPY, C_PASTE, C_ALL,
    C_FIND, C_FINDNEXT, C_REPLACE, C_GOTO, C_EDIT,
    C_ASK_CLOSE = 100, C_OPEN_PATH, C_SAVE_PATH, C_FIND_TEXT, C_REPL_FROM, C_REPL_TO, C_GOTO_LINE, C_SAVE_THEN_CLOSE
};

struct eline { char *s; int n, cap; };
struct uop { char ins; int y, x; char *s; int n; int group; };

struct ed {
    ui_window *win;
    ui_widget *cv, *status;
    struct eline *L;
    int nl, capl;
    int cy, cx;                 /* the cursor: line, byte */
    int ay, ax, sel;            /* the selection's anchor */
    int want_vc;                /* the column up/down keep to */
    int maxw;                   /* widest line in columns (only grows) */
    int cw, lh, gutter;
    char path[VFS_PATH_MAX];
    int dirty, closing, drag;
    int counted;                /* auto-update: counted in n_unsaved */
    struct uop *u;              /* undo records [0, nu), redo [nu, nu_all) */
    int nu, nu_all, capu, group, typing_y, typing_x, typing;
    char find[128], repl_from[128];
    int ro;                     /* E_RO_*: read-only, and why */
    ui_widget *bar, *bar_btn;   /* the read-only note across the top, its Edit button */
};

static void e_update(struct ed *e);
static void e_try_close(struct ed *e);

/* ----------------------------------------------------------------- lines */
static int l_reserve(struct eline *l, int n)
{
    if (n + 1 <= l->cap) return 0;
    int c = l->cap ? l->cap : 16;
    while (c < n + 1) c *= 2;
    char *s = krealloc(l->s, (size_t)c);
    if (!s) return -ENOMEM;
    l->s = s;
    l->cap = c;
    return 0;
}
static int lines_insert(struct ed *e, int at, int count)
{
    if (e->nl + count > e->capl) {
        int c = e->capl ? e->capl : 64;
        while (c < e->nl + count) c *= 2;
        struct eline *n = krealloc(e->L, sizeof *n * (size_t)c);
        if (!n) return -ENOMEM;
        e->L = n;
        e->capl = c;
    }
    memmove(e->L + at + count, e->L + at, sizeof *e->L * (size_t)(e->nl - at));
    memset(e->L + at, 0, sizeof *e->L * (size_t)count);
    e->nl += count;
    return 0;
}
static void lines_remove(struct ed *e, int at, int count)
{
    for (int i = at; i < at + count; i++) kmfree(e->L[i].s);
    memmove(e->L + at, e->L + at + count, sizeof *e->L * (size_t)(e->nl - at - count));
    e->nl -= count;
}
static void lines_free(struct ed *e)
{
    for (int i = 0; i < e->nl; i++) kmfree(e->L[i].s);
    kmfree(e->L);
    e->L = 0;
    e->nl = e->capl = 0;
}
static int vcols(const char *s, int n)          /* display columns of n bytes */
{
    int vc = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] == '\t') vc = (vc / E_TAB + 1) * E_TAB;
        else if (((uint8_t)s[i] & 0xC0) != 0x80) vc++;
    }
    return vc;
}
static int byte_at_vc(const struct eline *l, int want)   /* the byte whose column is nearest want */
{
    int vc = 0, i = 0;
    while (i < l->n) {
        int nvc = l->s[i] == '\t' ? (vc / E_TAB + 1) * E_TAB : vc + 1;
        if (nvc > want) { if (want - vc > nvc - want) { i++; while (i < l->n && ((uint8_t)l->s[i] & 0xC0) == 0x80) i++; } break; }
        vc = nvc;
        i++;
        while (i < l->n && ((uint8_t)l->s[i] & 0xC0) == 0x80) i++;
    }
    return i;
}
static void e_note_width(struct ed *e, int y)
{
    int w = vcols(e->L[y].s, e->L[y].n);
    if (w > e->maxw) e->maxw = w;
}

/* raw edits (no undo record): insert text at (y,x), returns the end */
static int raw_insert(struct ed *e, int y, int x, const char *s, int n, int *ey, int *ex)
{
    const char *nl = memchr(s, '\n', (size_t)n);
    struct eline *l = &e->L[y];
    if (!nl) {
        if (l_reserve(l, l->n + n)) return -ENOMEM;
        memmove(l->s + x + n, l->s + x, (size_t)(l->n - x));
        memcpy(l->s + x, s, (size_t)n);
        l->n += n;
        e_note_width(e, y);
        *ey = y; *ex = x + n;
        return 0;
    }
    int count = 0;
    for (int i = 0; i < n; i++) count += s[i] == '\n';
    if (lines_insert(e, y + 1, count)) return -ENOMEM;
    l = &e->L[y];
    /* the tail of line y goes to the end of the last new line */
    int tail = l->n - x;
    const char *p = s;
    int first = (int)(nl - s);
    struct eline *last = &e->L[y + count];
    const char *lastseg = s;
    for (int i = n - 1; i >= 0; i--) if (s[i] == '\n') { lastseg = s + i + 1; break; }
    int lastn = (int)(s + n - lastseg);
    if (l_reserve(last, lastn + tail)) return -ENOMEM;
    memcpy(last->s, lastseg, (size_t)lastn);
    memcpy(last->s + lastn, l->s + x, (size_t)tail);
    last->n = lastn + tail;
    l->n = x;
    if (l_reserve(l, x + first)) return -ENOMEM;
    memcpy(l->s + x, p, (size_t)first);
    l->n = x + first;
    p = nl + 1;
    for (int k = 1; k < count; k++) {
        const char *q = memchr(p, '\n', (size_t)(s + n - p));
        int len = (int)(q - p);
        struct eline *m = &e->L[y + k];
        if (l_reserve(m, len)) return -ENOMEM;
        memcpy(m->s, p, (size_t)len);
        m->n = len;
        e_note_width(e, y + k);
        p = q + 1;
    }
    e_note_width(e, y);
    e_note_width(e, y + count);
    *ey = y + count; *ex = lastn;
    return 0;
}
/* the text of a range, kmalloc'd */
static char *range_text(struct ed *e, int y0, int x0, int y1, int x1, int *len)
{
    size_t n = 0;
    for (int y = y0; y <= y1; y++) n += (size_t)e->L[y].n + 1;
    char *b = kmalloc(n + 1), *p = b;
    if (!b) { *len = 0; return 0; }
    for (int y = y0; y <= y1; y++) {
        int a = y == y0 ? x0 : 0, z = y == y1 ? x1 : e->L[y].n;
        memcpy(p, e->L[y].s + a, (size_t)(z - a));
        p += z - a;
        if (y != y1) *p++ = '\n';
    }
    *p = 0;
    *len = (int)(p - b);
    return b;
}
static void raw_delete(struct ed *e, int y0, int x0, int y1, int x1)
{
    struct eline *a = &e->L[y0], *b = &e->L[y1];
    if (y0 == y1) {
        memmove(a->s + x0, a->s + x1, (size_t)(a->n - x1));
        a->n -= x1 - x0;
        return;
    }
    int tail = b->n - x1;
    if (l_reserve(a, x0 + tail)) return;
    b = &e->L[y1];
    memcpy(a->s + x0, b->s + x1, (size_t)tail);
    a->n = x0 + tail;
    lines_remove(e, y0 + 1, y1 - y0);
}

/* ------------------------------------------------------------------ undo */
static void u_push(struct ed *e, int ins, int y, int x, const char *s, int n, int group)
{
    for (int i = e->nu; i < e->nu_all; i++) kmfree(e->u[i].s);   /* a new edit drops the redo list */
    e->nu_all = e->nu;
    if (e->nu == E_UNDO_MAX) {                                     /* forget the oldest group */
        int g = e->u[0].group, k = 0;
        while (k < e->nu && e->u[k].group == g) kmfree(e->u[k++].s);
        memmove(e->u, e->u + k, sizeof *e->u * (size_t)(e->nu - k));
        e->nu -= k;
        e->nu_all = e->nu;
    }
    if (e->nu == e->capu) {
        int c = e->capu ? e->capu * 2 : 64;
        struct uop *u = krealloc(e->u, sizeof *u * (size_t)c);
        if (!u) return;
        e->u = u;
        e->capu = c;
    }
    char *c = kmalloc((size_t)n + 1);
    if (!c) return;
    memcpy(c, s, (size_t)n);
    c[n] = 0;
    e->u[e->nu++] = (struct uop){ (char)ins, y, x, c, n, group };
    e->nu_all = e->nu;
}
static void e_title(struct ed *e)
{
    char t[VFS_PATH_MAX + 32];
    const char *base = e->path[0] ? strrchr(e->path, '/') : 0;
    ksnprintf(t, sizeof t, "%s%s%s - Editor", e->dirty ? "*" : "", base ? base + 1 : e->path[0] ? e->path : "Untitled",
              e->ro ? " (read-only)" : "");
    ui_window_set_title(e->win, t);
}
/* auto-update: how many windows have changes that are not saved; the toolkit tells the updater (ui_app_set_unsaved) */
static int n_unsaved;
static void e_count(struct ed *e, int d)
{
    if (e->counted == d) return;
    e->counted = d;
    n_unsaved += d ? 1 : -1;
#ifdef UI_BACKEND_WAYLAND
    ui_app_set_unsaved(n_unsaved > 0);
#endif
}
static void e_set_dirty(struct ed *e, int d)
{
    e_count(e, d);
    if (e->dirty == d) return;
    e->dirty = d;
    e_title(e);
}
/* edits with undo */
static void e_insert(struct ed *e, const char *s, int n, int group)
{
    int ey, ex;
    if (raw_insert(e, e->cy, e->cx, s, n, &ey, &ex)) return;
    u_push(e, 1, e->cy, e->cx, s, n, group);
    e->cy = ey; e->cx = ex;
    e_set_dirty(e, 1);
}
static void e_delete(struct ed *e, int y0, int x0, int y1, int x1, int group)
{
    if (y0 == y1 && x0 == x1) return;
    int n;
    char *t = range_text(e, y0, x0, y1, x1, &n);
    if (!t) return;
    raw_delete(e, y0, x0, y1, x1);
    u_push(e, 0, y0, x0, t, n, group);
    kmfree(t);
    e->cy = y0; e->cx = x0;
    e_set_dirty(e, 1);
}
static void end_of(const char *s, int n, int y, int x, int *ey, int *ex)
{
    *ey = y; *ex = x;
    for (int i = 0; i < n; i++) { if (s[i] == '\n') { (*ey)++; *ex = 0; } else (*ex)++; }
}
static void e_undo(struct ed *e, int redo)
{
    e->typing = 0;
    e->sel = 0;
    if (!redo) {
        if (!e->nu) return;
        int g = e->u[e->nu - 1].group;
        while (e->nu && e->u[e->nu - 1].group == g) {
            struct uop *o = &e->u[--e->nu];
            int ey, ex;
            if (o->ins) { end_of(o->s, o->n, o->y, o->x, &ey, &ex); raw_delete(e, o->y, o->x, ey, ex); e->cy = o->y; e->cx = o->x; }
            else { raw_insert(e, o->y, o->x, o->s, o->n, &ey, &ex); e->cy = ey; e->cx = ex; }
        }
        klog(KLOG_INFO, "editor: undo %d", e->nu);
    } else {
        if (e->nu == e->nu_all) return;
        int g = e->u[e->nu].group;
        while (e->nu < e->nu_all && e->u[e->nu].group == g) {
            struct uop *o = &e->u[e->nu++];
            int ey, ex;
            if (o->ins) { raw_insert(e, o->y, o->x, o->s, o->n, &ey, &ex); e->cy = ey; e->cx = ex; }
            else { end_of(o->s, o->n, o->y, o->x, &ey, &ex); raw_delete(e, o->y, o->x, ey, ex); e->cy = o->y; e->cx = o->x; }
        }
        klog(KLOG_INFO, "editor: redo");
    }
    e_set_dirty(e, 1);
    e_update(e);
}

/* ------------------------------------------------------------- selection */
static int sel_range(struct ed *e, int *y0, int *x0, int *y1, int *x1)
{
    if (!e->sel || (e->ay == e->cy && e->ax == e->cx)) return 0;
    if (e->ay < e->cy || (e->ay == e->cy && e->ax < e->cx)) { *y0 = e->ay; *x0 = e->ax; *y1 = e->cy; *x1 = e->cx; }
    else { *y0 = e->cy; *x0 = e->cx; *y1 = e->ay; *x1 = e->ax; }
    return 1;
}
static int e_del_sel(struct ed *e, int group)
{
    int y0, x0, y1, x1;
    if (!sel_range(e, &y0, &x0, &y1, &x1)) { e->sel = 0; return 0; }
    e_delete(e, y0, x0, y1, x1, group);
    e->sel = 0;
    return 1;
}
static void e_copy(struct ed *e, int cut)
{
    int y0, x0, y1, x1, n;
    if (!sel_range(e, &y0, &x0, &y1, &x1)) return;
    char *t = range_text(e, y0, x0, y1, x1, &n);
    if (t) { ui_clipboard_set(t, (size_t)n); kmfree(t); }
    if (cut) { e_del_sel(e, ++e->group); e->typing = 0; e_update(e); }
}
static void e_paste(struct ed *e)
{
    int n = ui_clipboard_get(0, 0);
    if (n <= 0) return;
    char *b = kmalloc((size_t)n + 1);
    if (!b) return;
    ui_clipboard_get(b, (size_t)n + 1);
    int k = 0;
    for (int i = 0; i < n; i++) if (b[i] != '\r') b[k++] = b[i];   /* CRLF from elsewhere */
    int g = ++e->group;
    e_del_sel(e, g);
    e_insert(e, b, k, g);
    kmfree(b);
    e->typing = 0;
    e_update(e);
}

/* ------------------------------------------------------------------ view */
static void e_status(struct ed *e)
{
    char s[VFS_PATH_MAX + 96];
    int col = vcols(e->L[e->cy].s, e->cx) + 1;
    ksnprintf(s, sizeof s, "%sLn %d, Col %d    %d lines    %s%s", e->ro ? "Read-only    " : "", e->cy + 1, col, e->nl,
              e->path[0] ? e->path : "Untitled", e->dirty ? "  (modified)" : "");
    ui_widget_set_text(e->status, s);
}
static void e_update(struct ed *e)
{
#ifdef UI_BACKEND_WAYLAND
    ui_state_changed(e->win);   /* the session keeps the cursor, and the text while it is unsaved */
#endif
    if (e->cy >= e->nl) e->cy = e->nl - 1;
    if (e->cx > e->L[e->cy].n) e->cx = e->L[e->cy].n;
    ui_canvas_set_extent(e->cv, e->gutter + (e->maxw + 4) * e->cw, e->nl * e->lh + 8);
    /* keep the cursor in view */
    int vw, vh, sx, sy;
    ui_canvas_size(e->cv, &vw, &vh);
    ui_canvas_scroll(e->cv, &sx, &sy);
    int px = e->gutter + vcols(e->L[e->cy].s, e->cx) * e->cw, py = e->cy * e->lh;
    int nsx = sx, nsy = sy;
    if (py < sy) nsy = py;
    else if (py + e->lh > sy + vh) nsy = py + e->lh - vh + 4;
    if (px < sx + e->gutter) nsx = KMAX(0, px - e->gutter - 8 * e->cw);
    else if (px + e->cw > sx + vw) nsx = px + 8 * e->cw - vw;
    if (nsx != sx || nsy != sy) ui_canvas_scroll_to(e->cv, nsx, nsy);
    ui_canvas_invalidate(e->cv, 0, 0, -1, -1);
    e_status(e);
}
static void e_paint(struct ed *e, const struct ui_event *ev)
{
    ui_gc *g = ev->paint.gc;
    const struct font *f = ui_font(UI_FONT_MONO);
    int x0 = ev->paint.x, y0 = ev->paint.y, w = ev->paint.w, h = ev->paint.h;
    ui_fill(g, x0, y0, w, h, ui_color_of(UI_C_SURFACE));
    int first = KMAX(0, y0 / e->lh), last = KMIN(e->nl - 1, (y0 + h) / e->lh + 1);
    int sy0, sx0, sy1, sx1, has_sel = sel_range(e, &sy0, &sx0, &sy1, &sx1);
    ui_color tx = ui_color_of(UI_C_TEXT), selc = ui_color_of(UI_C_SELECTION);
    for (int y = first; y <= last; y++) {
        int py = y * e->lh;
        struct eline *l = &e->L[y];
        if (y == e->cy && !has_sel) ui_fill(g, x0, py, w, e->lh, ui_color_of(UI_C_RAISED));
        if (has_sel && y >= sy0 && y <= sy1) {
            int a = y == sy0 ? vcols(l->s, sx0) : 0, b = y == sy1 ? vcols(l->s, sx1) : vcols(l->s, l->n) + 1;
            ui_fill(g, e->gutter + a * e->cw, py, (b - a) * e->cw, e->lh, selc);
        }
        int vc = 0, first_vc = KMAX(0, (x0 - e->gutter) / e->cw - 1), last_vc = (x0 + w - e->gutter) / e->cw + 1;
        for (int i = 0; i < l->n; ) {
            uint32_t cp;
            int k = utf8_decode(l->s + i, (size_t)(l->n - i), &cp);
            if (k <= 0) { k = 1; cp = 0xFFFD; }
            if (cp == '\t') { vc = (vc / E_TAB + 1) * E_TAB; i += k; continue; }
            if (vc >= first_vc && vc <= last_vc && cp > ' ' && cp != 0x7F)
                ui_text(g, f, e->gutter + vc * e->cw, py, l->s + i, k, tx);
            if (vc > last_vc) break;
            vc++;
            i += k;
        }
        if (y == e->cy) ui_fill(g, e->gutter + vcols(l->s, e->cx) * e->cw - 1, py + 2, 2, e->lh - 4, ui_color_of(UI_C_ACCENT));
    }
    /* the gutter stays at the left edge */
    ui_fill(g, x0, y0, e->gutter - 6, h, ui_color_of(UI_C_WINDOW));
    ui_fill(g, x0 + e->gutter - 6, y0, 1, h, ui_color_of(UI_C_BORDER));
    const struct font *sf = ui_font(UI_FONT_MONO);
    for (int y = first; y <= last; y++) {
        char num[16];
        int k = ksnprintf(num, sizeof num, "%d", y + 1);
        ui_text(g, sf, x0 + e->gutter - 12 - k * e->cw, y * e->lh, num, k,
                ui_color_of(y == e->cy ? UI_C_TEXT : UI_C_TEXT_DIM));
    }
}

/* ---------------------------------------------------------------- moving */
static int is_word(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || ((uint8_t)c & 0x80); }
static void e_move(struct ed *e, int code, int ctrl, int pagelines)
{
    struct eline *l = &e->L[e->cy];
    int keep_vc = 0;
    switch (code) {
    case KEY_LEFT:
        if (ctrl) {
            if (e->cx == 0 && e->cy > 0) { e->cy--; e->cx = e->L[e->cy].n; break; }
            while (e->cx > 0 && !is_word(l->s[e->cx - 1])) e->cx--;
            while (e->cx > 0 && is_word(l->s[e->cx - 1])) e->cx--;
        } else if (e->cx > 0) { e->cx--; while (e->cx > 0 && ((uint8_t)l->s[e->cx] & 0xC0) == 0x80) e->cx--; }
        else if (e->cy > 0) { e->cy--; e->cx = e->L[e->cy].n; }
        break;
    case KEY_RIGHT:
        if (ctrl) {
            if (e->cx == l->n && e->cy + 1 < e->nl) { e->cy++; e->cx = 0; break; }
            while (e->cx < l->n && !is_word(l->s[e->cx])) e->cx++;
            while (e->cx < l->n && is_word(l->s[e->cx])) e->cx++;
        } else if (e->cx < l->n) { e->cx++; while (e->cx < l->n && ((uint8_t)l->s[e->cx] & 0xC0) == 0x80) e->cx++; }
        else if (e->cy + 1 < e->nl) { e->cy++; e->cx = 0; }
        break;
    case KEY_UP: case KEY_DOWN: case KEY_PAGEUP: case KEY_PAGEDOWN: {
        int d = code == KEY_UP ? -1 : code == KEY_DOWN ? 1 : code == KEY_PAGEUP ? -pagelines : pagelines;
        e->cy = KCLAMP(e->cy + d, 0, e->nl - 1);
        e->cx = byte_at_vc(&e->L[e->cy], e->want_vc);
        keep_vc = 1;
        break; }
    case KEY_HOME:
        if (ctrl) { e->cy = 0; e->cx = 0; break; }
        {   /* smart home: first non-blank, then column 0 */
            int k = 0;
            while (k < l->n && (l->s[k] == ' ' || l->s[k] == '\t')) k++;
            e->cx = e->cx == k ? 0 : k;
        }
        break;
    case KEY_END:
        if (ctrl) e->cy = e->nl - 1;
        e->cx = e->L[e->cy].n;
        break;
    }
    if (!keep_vc) e->want_vc = vcols(e->L[e->cy].s, e->cx);
}

static int e_key(struct ed *e, const struct input_key *k)
{
    if (!k->down) return 1;
    int ctrl = (k->mods & MOD_CTRL) != 0, shift = (k->mods & MOD_SHIFT) != 0;
    int vw, vh;
    ui_canvas_size(e->cv, &vw, &vh);
    switch (k->code) {
    case KEY_LEFT: case KEY_RIGHT: case KEY_UP: case KEY_DOWN: case KEY_HOME: case KEY_END: case KEY_PAGEUP: case KEY_PAGEDOWN:
        if (shift && !e->sel) { e->sel = 1; e->ay = e->cy; e->ax = e->cx; }
        else if (!shift && e->sel) {
            int y0, x0, y1, x1;
            if ((k->code == KEY_LEFT || k->code == KEY_RIGHT) && !ctrl && sel_range(e, &y0, &x0, &y1, &x1)) {
                if (k->code == KEY_LEFT) { e->cy = y0; e->cx = x0; } else { e->cy = y1; e->cx = x1; }
                e->sel = 0;
                e->want_vc = vcols(e->L[e->cy].s, e->cx);
                e->typing = 0;
                e_update(e);
                return 1;
            }
            e->sel = 0;
        }
        e_move(e, k->code, ctrl, KMAX(1, vh / e->lh - 1));
        e->typing = 0;
        e_update(e);
        return 1;
    case KEY_BACKSPACE: case KEY_DELETE: {
        if (e->ro) return 1;
        int g = ++e->group;
        e->typing = 0;
        if (!e_del_sel(e, g)) {
            int y0 = e->cy, x0 = e->cx, y1 = e->cy, x1 = e->cx;
            struct eline *l = &e->L[e->cy];
            if (k->code == KEY_BACKSPACE) {
                if (ctrl) { e_move(e, KEY_LEFT, 1, 0); y0 = e->cy; x0 = e->cx; }
                else if (x0 > 0) { x0--; while (x0 > 0 && ((uint8_t)l->s[x0] & 0xC0) == 0x80) x0--; }
                else if (y0 > 0) { y0--; x0 = e->L[y0].n; }
            } else {
                if (ctrl) { e_move(e, KEY_RIGHT, 1, 0); y1 = e->cy; x1 = e->cx; }
                else if (x1 < l->n) { x1++; while (x1 < l->n && ((uint8_t)l->s[x1] & 0xC0) == 0x80) x1++; }
                else if (y1 + 1 < e->nl) { y1++; x1 = 0; }
            }
            e_delete(e, y0, x0, y1, x1, g);
        }
        e->want_vc = vcols(e->L[e->cy].s, e->cx);
        e_update(e);
        return 1; }
    case KEY_ENTER: case KEY_KPENTER: {
        if (e->ro) return 1;
        int g = ++e->group;
        e_del_sel(e, g);
        struct eline *l = &e->L[e->cy];
        char ind[130];
        int n = 0;
        ind[n++] = '\n';
        while (n < 128 && n - 1 < l->n && n - 1 < e->cx && (l->s[n - 1] == ' ' || l->s[n - 1] == '\t')) { ind[n] = l->s[n - 1]; n++; }
        e_insert(e, ind, n, g);
        e->typing = 0;
        e->want_vc = vcols(e->L[e->cy].s, e->cx);
        e_update(e);
        return 1; }
    case KEY_ESC:
        if (e->sel) { e->sel = 0; e_update(e); }
        else if (e->ro) e_try_close(e);         /* as the Text Viewer did */
        return 1;
    }
    if (ctrl || (k->mods & MOD_LALT)) return 0;
    if (e->ro) {                                /* typing does nothing; Space pages, as in the Text Viewer */
        if (k->code == KEY_SPACE) {
            e->sel = 0;
            e_move(e, shift ? KEY_PAGEUP : KEY_PAGEDOWN, 0, KMAX(1, vh / e->lh - 1));
            e_update(e);
        }
        return 1;
    }
    uint32_t ch = k->code == KEY_TAB ? '\t' : k->ch;
    if (!ch || ch == 0x7F || (ch < 0x20 && ch != '\t')) return 0;
    char u[4];
    int n = utf8_encode(ch, u);
    int g = e->group;
    if (e->sel || !e->typing || e->typing_y != e->cy || e->typing_x != e->cx) g = ++e->group;
    e_del_sel(e, g);
    e_insert(e, u, n, g);
    e->typing = ch != ' ' && ch != '\t';      /* a word ends its undo step */
    if (!e->typing) e->group++;
    e->typing_y = e->cy; e->typing_x = e->cx;
    e->want_vc = vcols(e->L[e->cy].s, e->cx);
    e_update(e);
    return 1;
}

static void e_hit(struct ed *e, int mx, int my, int *y, int *x)
{
    *y = KCLAMP(my / e->lh, 0, e->nl - 1);
    int vc = (mx - e->gutter + e->cw / 2) / e->cw;
    *x = byte_at_vc(&e->L[*y], vc < 0 ? 0 : vc);
}
static int e_mouse(struct ed *e, const struct ui_event *ev)
{
    int y, x;
    e_hit(e, ev->mouse.x, ev->mouse.y, &y, &x);
    if (ev->type == UI_EV_MOUSE_DOWN) {
        if (ev->mouse.button != INPUT_BTN_LEFT) return 1;
        if (ev->mouse.mods & MOD_SHIFT) { if (!e->sel) { e->sel = 1; e->ay = e->cy; e->ax = e->cx; } }
        else { e->sel = 0; e->ay = y; e->ax = x; }
        e->cy = y; e->cx = x;
        if (ev->mouse.clicks == 2) {
            struct eline *l = &e->L[y];
            int a = x, b = x;
            while (a > 0 && is_word(l->s[a - 1])) a--;
            while (b < l->n && is_word(l->s[b])) b++;
            e->sel = 1; e->ay = y; e->ax = a; e->cx = b;
        } else if (ev->mouse.clicks == 3) {
            e->sel = 1; e->ay = y; e->ax = 0;
            if (y + 1 < e->nl) { e->cy = y + 1; e->cx = 0; } else e->cx = e->L[y].n;
        }
        e->drag = ev->mouse.clicks == 1;
        e->typing = 0;
        e->want_vc = vcols(e->L[e->cy].s, e->cx);
        e_update(e);
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_MOVE && e->drag) {
        if (y != e->cy || x != e->cx) {
            e->sel = 1;
            e->cy = y; e->cx = x;
            e_update(e);
        }
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_UP) e->drag = 0;
    return 1;
}

/* ------------------------------------------------------------ files */
static void e_set_text(struct ed *e, const char *b, size_t n)
{
    lines_free(e);
    int count = 1;
    for (size_t i = 0; i < n; i++) count += b[i] == '\n';
    e->L = kzalloc(sizeof *e->L * (size_t)count);
    e->capl = count;
    e->maxw = 0;
    size_t s = 0;
    for (int y = 0; y < count; y++) {
        size_t t = s;
        while (t < n && b[t] != '\n') t++;
        struct eline *l = &e->L[y];
        int len = (int)(t - s);
        l_reserve(l, len);
        memcpy(l->s, b + s, (size_t)len);
        l->n = len;
        int w = vcols(l->s, len);
        if (w > e->maxw) e->maxw = w;
        s = t + 1;
    }
    e->nl = count;
    e->cy = e->cx = 0;
    e->sel = 0;
    for (int i = 0; i < e->nu_all; i++) kmfree(e->u[i].s);
    e->nu = e->nu_all = 0;
    e->typing = 0;
}
/* ------------------------------------------------------------- menus */
static const struct ui_menu_item m_file[] = {
    { "New", C_NEW, MOD_LCTRL, KEY_N, 0, 0, 0 },
    { "Open...", C_OPEN, MOD_LCTRL, KEY_O, 0, 0, 0 },
    { "Save", C_SAVE, MOD_LCTRL, KEY_S, 0, 0, 0 },
    { "Save As...", C_SAVEAS, MOD_LCTRL | MOD_LSHIFT, KEY_S, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Close", C_CLOSE, MOD_LCTRL, KEY_W, 0, 0, 0 },
};
static const struct ui_menu_item m_edit[] = {
    { "Undo", C_UNDO, MOD_LCTRL, KEY_Z, 0, 0, 0 },
    { "Redo", C_REDO, MOD_LCTRL, KEY_Y, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Cut", C_CUT, MOD_LCTRL, KEY_X, 0, 0, 0 },
    { "Copy", C_COPY, MOD_LCTRL, KEY_C, 0, 0, 0 },
    { "Paste", C_PASTE, MOD_LCTRL, KEY_V, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Select All", C_ALL, MOD_LCTRL, KEY_A, 0, 0, 0 },
};
static const struct ui_menu_item m_search[] = {
    { "Find...", C_FIND, MOD_LCTRL, KEY_F, 0, 0, 0 },
    { "Find Next", C_FINDNEXT, 0, KEY_F3, 0, 0, 0 },
    { "Replace All...", C_REPLACE, MOD_LCTRL, KEY_H, 0, 0, 0 },
    { "Go to Line...", C_GOTO, MOD_LCTRL, KEY_G, 0, 0, 0 },
};
static const struct ui_menu e_menus[] = {
    { "File", m_file, 6 }, { "Edit", m_edit, 8 }, { "Search", m_search, 4 },
};
/* read-only: what would change the text is greyed out */
static const struct ui_menu_item m_edit_ro[] = {
    { "Undo", C_UNDO, MOD_LCTRL, KEY_Z, UI_MI_DISABLED, 0, 0 },
    { "Redo", C_REDO, MOD_LCTRL, KEY_Y, UI_MI_DISABLED, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Cut", C_CUT, MOD_LCTRL, KEY_X, UI_MI_DISABLED, 0, 0 },
    { "Copy", C_COPY, MOD_LCTRL, KEY_C, 0, 0, 0 },
    { "Paste", C_PASTE, MOD_LCTRL, KEY_V, UI_MI_DISABLED, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Select All", C_ALL, MOD_LCTRL, KEY_A, 0, 0, 0 },
};
static const struct ui_menu_item m_search_ro[] = {
    { "Find...", C_FIND, MOD_LCTRL, KEY_F, 0, 0, 0 },
    { "Find Next", C_FINDNEXT, 0, KEY_F3, 0, 0, 0 },
    { "Replace All...", C_REPLACE, MOD_LCTRL, KEY_H, UI_MI_DISABLED, 0, 0 },
    { "Go to Line...", C_GOTO, MOD_LCTRL, KEY_G, 0, 0, 0 },
};
static const struct ui_menu e_menus_ro[] = {
    { "File", m_file, 6 }, { "Edit", m_edit_ro, 8 }, { "Search", m_search_ro, 4 },
};

/* can the file be written?  1: yes, or it does not exist yet (Save creates it) */
static int e_can_write(const char *path)
{
    struct vfs_stat st;
    if (!path || !*path || vfs_stat(path, &st)) return 1;
    if (!S_ISREG(st.mode) || !(st.mode & 0222)) return 0;
    int err = 0;
    vfs_file *f = vfs_open(path, O_WRONLY, 0, &err);   /* a read-only mount says no here */
    if (!f) return 0;
    vfs_close(f);
    return 1;
}
static void e_set_ro(struct ed *e, int why)
{
    static const char *const names[] = { "", "asked", "file", "binary" };
    e->ro = why;
    e_title(e);                                 /* first: the widgets' markers carry the title */
    ui_widget_show(e->bar, why != 0);
    ui_widget_show(e->bar_btn, why == E_RO_ASKED && e_can_write(e->path));
    int cw, ch, top = why ? E_BAR_H : 0;
    ui_window_size(e->win, &cw, &ch);
    ui_widget_move(e->cv, 0, top, cw, ch - E_STATUS_H - top);
    ui_window_set_menubar(e->win, why ? e_menus_ro : e_menus, 3);
    if (why) e->typing = 0;
    klog(KLOG_INFO, "editor: %s %s%s%s", why ? "read-only" : "editable", e->path[0] ? e->path : "(untitled)", why ? " " : "",
          names[why]);
}
static void e_open_failed(struct ed *e, const char *path, int r);
static int e_load(struct ed *e, const char *path, int ro_asked)
{
    uint64_t t0 = clock_ms();
    char *b = 0;
    size_t n = 0;
    struct vfs_stat st;
    if (!vfs_stat(path, &st) && S_ISREG(st.mode) && st.size > E_MAXFILE) return -EFBIG;     /* not 16 MB read first to find out */
    int r = vfs_read_all(path, (void **)&b, &n, E_MAXFILE);
    if (r == -ENOENT) { b = 0; n = 0; }               /* a new file: save creates it */
    else if (r) return r;
    int ro = !e_can_write(path) ? E_RO_FILE : b && memchr(b, 0, KMIN(n, (size_t)65536)) ? E_RO_BINARY
           : ro_asked ? E_RO_ASKED : 0;
    e_set_text(e, b ? b : "", n);
    kmfree(b);
    strlcpy(e->path, path, sizeof e->path);
    e->dirty = 1;
    e_set_dirty(e, 0);
    static const char *const why[] = { "", " read-only (asked)", " read-only (file)", " read-only (binary)" };
    klog(KLOG_INFO, "editor: open %s %u bytes %d lines %u ms%s", path, (unsigned)n, e->nl, (unsigned)(clock_ms() - t0), why[ro]);
    if (ro != e->ro) e_set_ro(e, ro);
    return 0;
}
static int e_save(struct ed *e, const char *path)
{
    size_t n = 0;
    for (int y = 0; y < e->nl; y++) n += (size_t)e->L[y].n + (y + 1 < e->nl);
    char *b = kmalloc(n + 1), *p = b;
    if (!b) return -ENOMEM;
    for (int y = 0; y < e->nl; y++) {
        memcpy(p, e->L[y].s, (size_t)e->L[y].n);
        p += e->L[y].n;
        if (y + 1 < e->nl) *p++ = '\n';
    }
    int r = vfs_write_all(path, b, n);
    kmfree(b);
    if (r) {
        char m[VFS_PATH_MAX + 64];
        ksnprintf(m, sizeof m, "Could not save %s: error %d", path, r);
        ui_message_box(e->win, "Editor", m, UI_ICON_ERROR, 0, 0, 0);
        return r;
    }
    if (path != e->path) strlcpy(e->path, path, sizeof e->path);
    e->dirty = 1;
    e_set_dirty(e, 0);
    klog(KLOG_INFO, "editor: saved %s %u bytes", path, (unsigned)n);
    if (e->ro) e_set_ro(e, 0);                  /* Save As made a copy: that one can be edited */
    e_status(e);
    return 0;
}

/* ------------------------------------------------------------- search */
static int e_find_from(struct ed *e, const char *needle, int y, int x)
{
    int nn = (int)strlen(needle);
    if (!nn) return 0;
    for (int k = 0; k <= e->nl; k++) {
        int yy = (y + k) % e->nl;
        struct eline *l = &e->L[yy];
        for (int i = k == 0 ? x : 0; i + nn <= l->n; i++)
            if (!memcmp(l->s + i, needle, (size_t)nn)) {
                e->sel = 1; e->ay = yy; e->ax = i; e->cy = yy; e->cx = i + nn;
                e->want_vc = vcols(l->s, e->cx);
                klog(KLOG_INFO, "editor: found %d:%d", yy + 1, i + 1);
                e_update(e);
                return 1;
            }
    }
    klog(KLOG_INFO, "editor: not found");
    return 0;
}
static int e_replace_all(struct ed *e, const char *from, const char *to)
{
    int nf = (int)strlen(from), nt = (int)strlen(to), count = 0, g = ++e->group;
    if (!nf) return 0;
    for (int y = 0; y < e->nl; y++)
        for (int i = 0; i + nf <= e->L[y].n; ) {
            if (memcmp(e->L[y].s + i, from, (size_t)nf)) { i++; continue; }
            e->cy = y; e->cx = i;
            e_delete(e, y, i, y, i + nf, g);
            if (nt) e_insert(e, to, nt, g);
            i += nt;
            count++;
        }
    e->sel = 0;
    e->typing = 0;
    klog(KLOG_INFO, "editor: replaced %d", count);
    e_update(e);
    return count;
}

/* ------------------------------------------------------------- window */
static struct ed *e_new_window(void);
static void e_free(struct ed *e)
{
    e_count(e, 0);
    lines_free(e);
    for (int i = 0; i < e->nu_all; i++) kmfree(e->u[i].s);
    kmfree(e->u);
    kmfree(e);
}
static void e_try_close(struct ed *e)
{
    if (!e->dirty) { klog(KLOG_INFO, "editor: close"); ui_window_close(e->win); return; }
    static const char *const b[] = { "Save", "Don't save", "Cancel" };
    char m[VFS_PATH_MAX + 64];
    const char *base = e->path[0] ? strrchr(e->path, '/') : 0;
    ksnprintf(m, sizeof m, "Save the changes to %s before closing?", base ? base + 1 : e->path[0] ? e->path : "Untitled");
    klog(KLOG_INFO, "editor: ask save");
    ui_message_box(e->win, "Unsaved changes", m, UI_ICON_QUESTION, b, 3, C_ASK_CLOSE);
}
static void e_command(struct ed *e, int id, int value, const char *text)
{
    switch (id) {
    case C_NEW: e_new_window(); break;
    case C_OPEN: ui_file_dialog(e->win, UI_FD_OPEN, "Open", e->path[0] ? e->path : "/home/user/", 0, C_OPEN_PATH); break;
    case C_SAVE:
        if (e->ro) ui_file_dialog(e->win, UI_FD_SAVE, "Save a Copy As", e->path[0] ? e->path : "/home/user/", 0, C_SAVE_PATH);
        else if (e->path[0]) e_save(e, e->path);
        else ui_file_dialog(e->win, UI_FD_SAVE, "Save As", "/home/user/", 0, C_SAVE_PATH);
        break;
    case C_SAVEAS: ui_file_dialog(e->win, UI_FD_SAVE, "Save As", e->path[0] ? e->path : "/home/user/", 0, C_SAVE_PATH); break;
    case C_CLOSE: e_try_close(e); break;
    case C_UNDO: if (!e->ro) e_undo(e, 0); break;
    case C_REDO: if (!e->ro) e_undo(e, 1); break;
    case C_CUT: e_copy(e, !e->ro); break;
    case C_COPY: e_copy(e, 0); break;
    case C_PASTE: if (!e->ro) e_paste(e); break;
    case C_ALL:
        e->sel = 1; e->ay = 0; e->ax = 0; e->cy = e->nl - 1; e->cx = e->L[e->cy].n;
        e_update(e);
        break;
    case C_FIND: ui_input_dialog(e->win, "Find", "Find:", e->find, C_FIND_TEXT); break;
    case C_FINDNEXT:
        if (e->find[0]) e_find_from(e, e->find, e->cy, e->cx);
        else ui_input_dialog(e->win, "Find", "Find:", "", C_FIND_TEXT);
        break;
    case C_REPLACE: if (!e->ro) ui_input_dialog(e->win, "Replace All", "Find:", e->find, C_REPL_FROM); break;
    case C_EDIT:                                /* the note's Edit button: a file opened read-only on purpose */
        if (e->ro == E_RO_ASKED && e_can_write(e->path)) { e_set_ro(e, 0); e_update(e); ui_widget_focus(e->cv); }
        break;
    case C_GOTO: ui_input_dialog(e->win, "Go to Line", "Line number:", "", C_GOTO_LINE); break;
    case C_OPEN_PATH:
        if (value < 0 || !text || !*text) break;
        if (!e->dirty && !e->path[0] && e->nl == 1 && !e->L[0].n) {
            int r = e_load(e, text, 0);
            if (r) e_open_failed(e, text, r);
            else e_update(e);
        }
        else editor_launch(text);
        break;
    case C_SAVE_PATH:
        if (value < 0 || !text || !*text) { e->closing = 0; break; }
        if (e_save(e, text) == 0 && e->closing) { e->closing = 0; e_try_close(e); }
        break;
    case C_FIND_TEXT:
        if (value < 0 || !text) break;
        strlcpy(e->find, text, sizeof e->find);
        e_find_from(e, e->find, e->cy, e->cx);
        break;
    case C_REPL_FROM:
        if (value < 0 || !text || !*text) break;
        strlcpy(e->repl_from, text, sizeof e->repl_from);
        strlcpy(e->find, text, sizeof e->find);
        ui_input_dialog(e->win, "Replace All", "Replace with:", "", C_REPL_TO);
        break;
    case C_REPL_TO:
        if (value < 0 || !text || e->ro) break;
        e_replace_all(e, e->repl_from, text);
        break;
    case C_GOTO_LINE: {
        if (value < 0 || !text) break;
        long n = kstrtol(text, 0, 10);
        if (n < 1) break;
        e->cy = (int)KMIN(n - 1, e->nl - 1); e->cx = 0; e->sel = 0; e->want_vc = 0;
        e_update(e);
        break; }
    case C_ASK_CLOSE:
        if (value == 0) {                       /* Save */
            if (e->path[0]) { if (e_save(e, e->path) == 0) { klog(KLOG_INFO, "editor: close"); ui_window_close(e->win); } }
            else { e->closing = 1; ui_file_dialog(e->win, UI_FD_SAVE, "Save As", "/home/user/", 0, C_SAVE_PATH); }
        } else if (value == 1) {                /* Don't save */
            klog(KLOG_INFO, "editor: close (changes dropped)");
            ui_window_close(e->win);
        }
        break;
    }
}
#ifdef UI_BACKEND_WAYLAND
/* ---------------------------------------------------- ring 3: session state (contract 3.6)
 * "editor 1\npath P\ncursor Y X\ndirty D\nro R\ntext N\n" then N bytes of text when the
 * window has unsaved changes; a clean window reloads its file instead.  R is 1 when
 * the file was opened read-only on purpose (the other reasons are found again). */
static void e_state_save(struct ed *e, int fd)
{
    char h[VFS_PATH_MAX + 96];
    size_t n = 0;
    if (e->dirty) for (int y = 0; y < e->nl; y++) n += (size_t)e->L[y].n + (y + 1 < e->nl);
    int hn = ksnprintf(h, sizeof h, "editor 1\npath %s\ncursor %d %d\ndirty %d\nro %d\ntext %u\n", e->path,
                       e->cy, e->cx, e->dirty, e->ro == E_RO_ASKED, (unsigned)n);
    dv_write(fd, h, (size_t)hn);
    for (int y = 0; e->dirty && y < e->nl; y++) {
        dv_write(fd, e->L[y].s, (size_t)e->L[y].n);
        if (y + 1 < e->nl) dv_write(fd, "\n", 1);
    }
}
static const char *st_field(const char *b, const char *key)     /* the value after "key " on its own line */
{
    size_t k = strlen(key);
    for (const char *p = b; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0)
        if (!strncmp(p, key, k) && p[k] == ' ') return p + k + 1;
    return 0;
}
static void e_state_restore(struct ed *e, int fd)
{
    size_t cap = 4096, n = 0;
    char *b = kmalloc(cap + 1);
    for (;;) {
        if (!b) return;
        long r = dv_read(fd, b + n, cap - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n == cap) {
            if (cap >= E_MAXFILE + 4096) break;
            cap *= 2;
            b = krealloc(b, cap + 1);
        }
    }
    b[n] = 0;
    char *body = strstr(b, "\ntext ");
    if (strncmp(b, "editor 1\n", 9) || !body) { kmfree(b); return; }
    body = strchr(body + 1, '\n');
    *body++ = 0;                                 /* the header is a string now, body the text */
    const char *p = st_field(b, "path"), *c = st_field(b, "cursor"), *d = st_field(b, "dirty"), *t = st_field(b, "text");
    const char *ro = st_field(b, "ro");
    char path[VFS_PATH_MAX] = "";
    if (p) { size_t l = (size_t)(strchr(p, '\n') - p); if (l < sizeof path) { memcpy(path, p, l); path[l] = 0; } }
    int dirty = d && *d == '1';
    size_t tn = t ? (size_t)kstrtoul(t, 0, 10) : 0;
    if (dirty && tn <= (size_t)(b + n - body)) {
        e_set_text(e, body, tn);
        strlcpy(e->path, path, sizeof e->path);
        e->dirty = 0;
        e_set_dirty(e, 1);
    } else if (path[0]) {
        e_load(e, path, ro && *ro == '1');
    }
    if (c) {
        char *q;
        long y = kstrtol(c, &q, 10), x = kstrtol(q, 0, 10);
        e->cy = (int)KMAX(0, KMIN(y, e->nl - 1));
        e->cx = (int)KMAX(0, KMIN(x, e->L[e->cy].n));
    }
    klog(KLOG_INFO, "editor: restored %s %d lines cursor %d:%d%s", path[0] ? path : "(untitled)", e->nl, e->cy + 1,
         e->cx + 1, dirty ? " unsaved" : "");
    kmfree(b);
    e_update(e);
}
#endif

static int e_win_event(const struct ui_event *ev)
{
    struct ed *e = ui_window_user(ev->win);
    if (!e) return 0;
    switch (ev->type) {
    case UI_EV_COMMAND: e_command(e, ev->command.id, ev->command.value, ev->command.text); return 1;
    case UI_EV_CLOSE:
        if (!e->dirty) { klog(KLOG_INFO, "editor: close"); return 0; }
        e_try_close(e);
        return 1;
    case UI_EV_DESTROY: e_free(e); return 1;
    case UI_EV_THEME: case UI_EV_RESIZE: e_update(e); return 1;
#ifdef UI_BACKEND_WAYLAND
    case UI_EV_SAVE_STATE: e_state_save(e, ev->state.fd); return 1;
    case UI_EV_RESTORE_STATE: e_state_restore(e, ev->state.fd); return 1;
    case UI_EV_OPEN: editor_launch(ev->open.arg); return 1;     /* X-DeviOS-Instance=window */
#endif
    }
    return 0;
}
static int e_cv_event(const struct ui_event *ev)
{
    struct ed *e = ui_widget_user(ev->widget);
    if (!e) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: e_paint(e, ev); return 1;
    case UI_EV_KEY: return e_key(e, &ev->key);
    case UI_EV_MOUSE_DOWN: case UI_EV_MOUSE_MOVE: case UI_EV_MOUSE_UP: return e_mouse(e, ev);
    }
    return 0;
}
static int e_bar_event(const struct ui_event *ev)
{
    struct ed *e = ui_widget_user(ev->widget);
    if (!e || ev->type != UI_EV_PAINT) return 0;
    ui_gc *g = ev->paint.gc;
    int w, h;
    ui_canvas_size(ev->widget, &w, &h);
    ui_fill(g, 0, 0, w, h, ui_color_of(UI_C_RAISED));
    ui_fill(g, 0, 0, 4, h, ui_color_of(UI_C_ACCENT));
    ui_fill(g, 0, h - 1, w, 1, ui_color_of(UI_C_BORDER));
    const struct font *bf = ui_font(UI_FONT_BOLD), *f = ui_font(UI_FONT_BODY);
    int ty = (h - ui_font_height(f)) / 2;
    ui_text(g, bf, 16, ty, "Read-only", -1, ui_color_of(UI_C_TEXT));
    const char *why = e->ro == E_RO_BINARY ? "This is not a plain text file. Save As writes a copy."
                    : e->ro == E_RO_ASKED ? "Opened for viewing."
                    : "This file can't be changed here. Save As writes a copy you can edit.";
    ui_text(g, f, 24 + ui_text_width(bf, "Read-only", 9), ty, why, -1, ui_color_of(UI_C_TEXT_DIM));
    return 1;
}
static struct ed *e_new_window(void)
{
    struct ed *e = kzalloc(sizeof *e);
    if (!e) return 0;
    const struct font *f = ui_font(UI_FONT_MONO);
    e->cw = ui_text_width(f, "M", 1);
    e->lh = ui_font_height(f);
    e->gutter = 6 * e->cw + 18;
    e_set_text(e, "", 0);
    int sw = 0, sh = 0;
    ui_screen_size(&sw, &sh);
    int w = KMIN(960, sw - 120), h = KMIN(640, sh - 220);
    struct ui_window_desc d = { .title = "Untitled - Editor", .x = UI_POS_CASCADE, .y = UI_POS_CASCADE, .w = w, .h = h,
                                .min_w = 320, .min_h = 200, .flags = UI_WIN_RESIZABLE, .icon = UI_ICON_EDITOR,
                                .on_event = e_win_event, .user = e };
    e->win = ui_window_open(&d);
    if (!e->win) { e_free(e); return 0; }
    ui_window_set_menubar(e->win, e_menus, 3);
    int cw, ch;
    ui_window_size(e->win, &cw, &ch);
    e->cv = ui_canvas(e->win, 0, 0, cw, ch - E_STATUS_H, UI_CANVAS_FOCUSABLE | UI_CANVAS_VSCROLL | UI_CANVAS_HSCROLL, e_cv_event, e);
    ui_widget_set_anchor(e->cv, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    e->status = ui_label(e->win, 10, ch - E_STATUS_H, cw - 20, E_STATUS_H, "", UI_ALIGN_LEFT);
    ui_widget_set_anchor(e->status, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    /* the read-only note, shown by e_set_ro */
    e->bar = ui_canvas(e->win, 0, 0, cw, E_BAR_H, 0, e_bar_event, e);
    ui_widget_set_anchor(e->bar, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    e->bar_btn = ui_button(e->win, cw - 12 - 84, 5, 84, E_BAR_H - 10, "Edit", C_EDIT);
    ui_widget_set_anchor(e->bar_btn, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget_show(e->bar, 0);
    ui_widget_show(e->bar_btn, 0);
    ui_widget_focus(e->cv);
    ui_window_set_cursor(e->win, UI_CURSOR_IBEAM);
    e_update(e);
    return e;
}

/* a file that can't be opened: one over E_MAXFILE says so plainly with its size (files-copy: Files opened the 8 GB
 * /swapfile here, and the box said "File too large"); the box's text is logged, so it names no file */
static void e_open_failed(struct ed *e, const char *path, int r)
{
    char m[VFS_PATH_MAX + 64];
    struct vfs_stat st;
    if (r == -EFBIG && !vfs_stat(path, &st)) {
        static const char *const u[] = { "KB", "MB", "GB", "TB" };
        uint64_t d = 1024, w;
        int i = 0;
        while (i < 3 && st.size / d >= 1024) { d *= 1024; i++; }
        w = st.size / d;
        if (w < 100) ksnprintf(m, sizeof m, "This file is too big to open in the Editor (%llu.%llu %s).", (unsigned long long)w,
                               (unsigned long long)(st.size % d * 10 / d), u[i]);
        else ksnprintf(m, sizeof m, "This file is too big to open in the Editor (%llu %s).", (unsigned long long)w, u[i]);
    } else ksnprintf(m, sizeof m, "%s can't be opened: %s", path, kstrerror(r));
    ui_message_box(e->win, "Editor", m, UI_ICON_ERROR, 0, 0, 0);
}

/* path: a file, 0 for an empty window, or "--read-only=FILE" (E_RO_ARG) */
void editor_launch(const char *path)
{
    int ro = path && !strncmp(path, E_RO_ARG, E_RO_ARG_N);
    if (ro) path += E_RO_ARG_N;
    struct ed *e = e_new_window();
    if (!e || !path || !*path) return;
    int r = e_load(e, path, ro);
    if (r) e_open_failed(e, path, r);
    e_update(e);
}
static void editor_app_launch(const char *arg) { editor_launch(arg); }
static const struct ui_app app_editor = {
    .id = "editor", .name = "Editor", .category = "Accessories", .icon = UI_ICON_EDITOR,
    .exts = ".txt .c .h .md .sh .conf .asm .s .py .json .cfg .ini .log .xml .html .css .js", .launch = editor_app_launch };
void editor_register(void) { ui_app_register(&app_editor); }

#ifdef UI_BACKEND_WAYLAND
/* dv-editor : the Editor as its own program.  `dv-editor [--read-only] [FILE]`
 * (or "--read-only=FILE", how `textview FILE` arrives); started by the session with
 * DV_RESTORE it reopens each window it had, unsaved text included. */
int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "editor")) return 1;
    int n = ui_restore_pending(), ro = 0;
    const char *file = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--read-only") || !strcmp(argv[i], "-R")) ro = 1;
        else file = argv[i];
    }
    for (int i = 0; i < n; i++) e_new_window();
    if (ro && file && strncmp(file, E_RO_ARG, E_RO_ARG_N)) {
        static char arg[VFS_PATH_MAX + 16];
        ksnprintf(arg, sizeof arg, "%s%s", E_RO_ARG, file);
        file = arg;
    }
    if (!n || file) editor_launch(file);
    return ui_run();
}
#endif
