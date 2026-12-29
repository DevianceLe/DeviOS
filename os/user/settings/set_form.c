/* set_form.c -- the form every page of Settings is drawn with (set.h).
 *
 * One scrolling canvas.  A page says its rows with f_*(); they are laid out in cards and kept in one of two
 * buffers, so a new build is compared with the one on the screen and only a changed page is painted.
 * Mouse and keyboard work alike: Tab, Shift+Tab, Up and Down go through what can be changed, Space and Enter press it,
 * Left and Right move a slider or take the next choice, Page Up/Down and Home/End scroll. */
#include "set.h"

enum { R_HEAD, R_NOTE, R_STATE, R_SWITCH, R_CHOICE, R_SLIDER, R_BUTTON, R_COLORS, R_PICS, R_ITEM, R_BAR, R_DRAW };
#define MAXR 420
#define ARENA (96 * 1024)
#define MARGIN 28
#define MAXW 760
#define PADX 18
#define THUMB_W 160
#define THUMB_H 90
struct row {
    int kind, id, arg, icon, min, max, v, n, press, busy, off, late;
    const char *label, *note, *right, *b1, *b2;
    const char *const *opts;
    const uint32_t *rgb;
    const struct image *imgs;
    const struct f_drawn *draw;                                 /* R_DRAW: the page paints and takes the mouse */
    int y, h, card;                                             /* card: 1 first, 2 last of its card (bits) */
};
struct form { struct row r[MAXR]; int n, used, height; char a[ARENA]; };
static struct form *cur, *nxt;
static const struct page *page;
static ui_widget *cv;
static int fr = -1, fpart, fkeys;                               /* the row with the focus, its part; shown after a key */
static int has_focus, hot = -1, hot_part, held = -1, held_part;

static int mark_id = -1;                                        /* a search hit: marked until something is pressed */
static struct { int id, arg, n; } menu;

/* ------------------------------------------------------------ rows */
static const char *keep(const char *s)
{
    if (!s) return "";
    size_t l = strlen(s) + 1;
    if (nxt->used + (int)l > ARENA) return "";
    char *d = nxt->a + nxt->used;
    memcpy(d, s, l);
    nxt->used += (int)l;
    return d;
}
static struct row dummy;
static struct row *add(int kind, int id, int arg, const char *label, const char *note)
{
    if (!nxt || nxt->n >= MAXR) return &dummy;
    struct row *r = &nxt->r[nxt->n++];
    memset(r, 0, sizeof *r);
    r->kind = kind; r->id = id; r->arg = arg;
    r->label = keep(label); r->note = keep(note);
    r->right = r->b1 = r->b2 = "";
    return r;
}
void f_head(const char *t) { add(R_HEAD, 0, 0, t, 0); }
void f_note(const char *t) { add(R_NOTE, 0, 0, 0, t); }
void f_state(int id, const char *l, const char *v) { struct row *r = add(R_STATE, id, 0, l, 0); r->right = keep(v); }
void f_switch(int id, int arg, const char *l, const char *note, int on) { add(R_SWITCH, id, arg, l, note)->v = !!on; }
void f_choice(int id, int arg, const char *l, const char *note, const char *const *opts, int n, int sel)
{
    struct row *r = add(R_CHOICE, id, arg, l, note);
    r->opts = opts; r->n = n; r->v = sel;
    r->right = sel >= 0 && sel < n ? keep(opts[sel]) : "Choose";
}
void f_slider(int id, int arg, const char *l, const char *note, int min, int max, int v, const char *unit)
{
    struct row *r = add(R_SLIDER, id, arg, l, note);
    r->min = min; r->max = max; r->v = v < min ? min : v > max ? max : v; r->right = keep(unit);
}
void f_button(int id, int arg, const char *l, const char *note, const char *b) { add(R_BUTTON, id, arg, l, note)->b1 = keep(b); }
void f_colors(int id, const char *l, const uint32_t *rgb, const char *const *names, int n, int sel)
{
    struct row *r = add(R_COLORS, id, 0, l, 0);
    r->rgb = rgb; r->opts = names; r->n = n; r->v = sel;
}
void f_pictures(int id, const char *const *names, const struct image *imgs, int n, int sel)
{
    struct row *r = add(R_PICS, id, 0, 0, 0);
    r->opts = names; r->imgs = imgs; r->n = n; r->v = sel;
}
void f_item(int id, int arg, int icon, const char *name, const char *note, const char *right, const char *b1, const char *b2, int press)
{
    struct row *r = add(R_ITEM, id, arg, name, note);
    r->icon = icon; r->right = keep(right); r->b1 = keep(b1); r->b2 = keep(b2); r->press = press;
}
void f_draw(int id, int h, const struct f_drawn *d, int sig)
{
    struct row *r = add(R_DRAW, id, 0, 0, 0);
    r->draw = d; r->min = h; r->v = sig;
}
void f_bar(const char *l, const char *note, int pm) { add(R_BAR, 0, 0, l, note)->v = pm < 0 ? 0 : pm > 1000 ? 1000 : pm; }
void f_pic(const struct image *img) { if (nxt && nxt->n && img && img->px) { nxt->r[nxt->n - 1].imgs = img; nxt->r[nxt->n - 1].icon = -1; } }
void f_busy(int on) { if (nxt && nxt->n) nxt->r[nxt->n - 1].busy = !!on; }
void f_off(int on) { if (nxt && nxt->n) nxt->r[nxt->n - 1].off = !!on; }

void f_late(void) { if (nxt && nxt->n) nxt->r[nxt->n - 1].late = 1; }
void form_repaint(void) { if (cv) ui_canvas_invalidate(cv, 0, 0, -1, -1); }

/* ------------------------------------------------------------ geometry */
static int view_w(void) { int w, h; ui_canvas_size(cv, &w, &h); return w; }
static int col_w(void) { int w = view_w() - 2 * MARGIN; return w > MAXW ? MAXW : w; }
static int slw(void) { int w = col_w() / 2 - 60; return w > 254 ? 254 : w; }         /* a slider's width: shorter in a small window */
static int wrapped(const char *s, int w)                        /* the height of s in w */
{
    const struct font *f = ui_font(UI_FONT_SMALL);
    int lines = 0, lh = ui_font_height(f);
    while (*s) {
        const char *nl = strchr(s, '\n');
        int n = nl ? (int)(nl - s) : (int)strlen(s), k = ui_text_fit(f, s, n, w);
        if (k < n) { int j = k; while (j > 0 && s[j] != ' ') j--; if (j > 0) k = j; if (k <= 0) k = 1; }
        lines++;
        s += k;
        while (*s == ' ') s++;
        if (nl && s >= nl) s = nl + 1;
    }
    return lines * lh;
}
static int btn_w(const char *t) { int w = ui_text_width(ui_font(UI_FONT_BODY), t, -1) + 32; return w < 84 ? 84 : w; }
/* the width the control at the right needs */
static int right_w(const struct row *r)
{
    int w;
    switch (r->kind) {
    case R_SWITCH: return 46;
    case R_CHOICE: w = ui_text_width(ui_font(UI_FONT_BODY), r->right, -1) + 52; return w < 170 ? 170 : w > 330 ? 330 : w;
    case R_SLIDER: return slw() + 76;
    case R_BUTTON: return btn_w(r->b1);
    case R_ITEM: w = 0;
        if (r->b1[0]) w += btn_w(r->b1);
        if (r->b2[0]) w += 10 + btn_w(r->b2);
        if (r->right[0]) w += (w ? 14 : 0) + ui_text_width(ui_font(UI_FONT_SMALL), r->right, -1);
        return w;
    }
    return 0;
}
static int cols(void) { return (col_w() - 2 * PADX + 14) / (THUMB_W + 14); }
static int row_h(const struct row *r)
{
    int fh = ui_font_height(ui_font(UI_FONT_BODY)), w = col_w() - 2 * PADX, h;
    switch (r->kind) {
    case R_HEAD: return ui_font_height(ui_font(UI_FONT_BOLD)) + 34;
    case R_NOTE: return wrapped(r->note, w) + 20;
    case R_COLORS: return 60;
    case R_DRAW: return r->min;
    case R_PICS: return (r->n + cols() - 1) / cols() * (THUMB_H + 38) + 10;
    case R_BAR: return fh + 14 + 8 + (r->note[0] ? wrapped(r->note, w) + 6 : 0) + 20;
    case R_STATE:
        h = wrapped(r->right, w - w * 2 / 5) + 24;
        return h < fh + 24 ? fh + 24 : h;
    }
    h = fh + 26;
    if (r->note[0]) h += wrapped(r->note, w - right_w(r) - 24 - (r->imgs ? 52 : r->icon ? 44 : 0)) + 3;
    return h < 54 ? 54 : h;
}
static int in_card(const struct row *r) { return r->kind != R_HEAD && r->kind != R_NOTE; }
static void layout(struct form *f)
{
    int y = 14 + ui_font_height(ui_font(UI_FONT_HEADING)) + 4;
    for (int i = 0; i < f->n; i++) {
        struct row *r = &f->r[i];
        r->y = y;
        r->h = row_h(r);
        r->card = 0;
        if (in_card(r)) r->card = (!i || !in_card(r - 1) ? 1 : 0) | (i == f->n - 1 || !in_card(r + 1) ? 2 : 0);
        y += r->h;
    }
    f->height = y + 28;
}

/* the parts of a row that can be pressed, canvas coordinates */
static int parts(const struct row *r)
{
    if (r->off || r->busy) return 0;
    switch (r->kind) {
    case R_SWITCH: case R_CHOICE: case R_SLIDER: case R_BUTTON: return 1;
    case R_COLORS: case R_PICS: return r->n;
    case R_ITEM: return r->b1[0] ? (r->b2[0] ? 2 : 1) : r->press ? 1 : 0;
    case R_DRAW: return r->draw ? 1 : 0;
    }
    return 0;
}
static struct ui_rect part_rect(const struct row *r, int k)
{
    int x0 = MARGIN, w = col_w(), xr = x0 + w - PADX, cy = r->y + r->h / 2;
    switch (r->kind) {
    case R_DRAW: return (struct ui_rect){ x0 + PADX, r->y + 10, w - 2 * PADX, r->h - 20 };
    case R_SWITCH: return (struct ui_rect){ xr - 46, cy - 13, 46, 26 };
    case R_CHOICE: { int cw = right_w(r); return (struct ui_rect){ xr - cw, cy - 17, cw, 34 }; }
    case R_SLIDER: return (struct ui_rect){ xr - slw() - 76, cy - 16, slw(), 32 };
    case R_BUTTON: { int bw = btn_w(r->b1); return (struct ui_rect){ xr - bw, cy - 17, bw, 34 }; }
    case R_COLORS: return (struct ui_rect){ xr - (r->n - k) * 44, cy - 17, 34, 34 };
    case R_PICS: { int c = cols(); return (struct ui_rect){ x0 + PADX + k % c * (THUMB_W + 14), r->y + 12 + k / c * (THUMB_H + 38), THUMB_W, THUMB_H }; }
    case R_ITEM: {
        if (!r->b1[0]) return (struct ui_rect){ x0 + 1, r->y + 1, w - 2, r->h - 2 };
        int w1 = btn_w(r->b1), w2 = r->b2[0] ? btn_w(r->b2) + 10 : 0;
        if (k) return (struct ui_rect){ xr - w2 + 10, cy - 17, w2 - 10, 34 };
        return (struct ui_rect){ xr - w2 - w1, cy - 17, w1, 34 };
    }
    }
    return (struct ui_rect){ 0, 0, 0, 0 };
}

/* ------------------------------------------------------------ build */
static int rows_same(const struct form *a, const struct form *b)
{
    if (!a || a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++) {
        const struct row *p = &a->r[i], *q = &b->r[i];
        if (p->kind != q->kind || p->id != q->id || p->arg != q->arg || p->icon != q->icon || p->min != q->min || p->max != q->max ||
            p->v != q->v || p->n != q->n || p->press != q->press || p->busy != q->busy || p->off != q->off || p->imgs != q->imgs || p->draw != q->draw ||
            strcmp(p->label, q->label) || strcmp(p->note, q->note) || strcmp(p->right, q->right) || strcmp(p->b1, q->b1) || strcmp(p->b2, q->b2))
            return 0;
    }
    return 1;
}
static void marks(void)
{
    if (!set_marks) return;
    int sx, sy;
    ui_canvas_scroll(cv, &sx, &sy);
    struct ui_rect c = ui_widget_rect(cv);
    klog(KLOG_INFO, "settings: marks %s scroll %d", page->id, sy);
    for (int i = 0; i < cur->n; i++)
        for (int k = 0; k < parts(&cur->r[i]); k++) {
            struct ui_rect p = part_rect(&cur->r[i], k);
            klog(KLOG_INFO, "settings: at %s %d.%d.%d %d,%d,%d,%d %d", page->id, cur->r[i].id, cur->r[i].arg, k,
                 c.x + p.x, c.y + p.y - sy, p.w, p.h, cur->r[i].v);
        }
}
int form_busy_mouse(void) { return held >= 0; }
void form_refresh(void)
{
    if (!page || !cv || held >= 0) return;
    if (!nxt && !(nxt = kzalloc(sizeof *nxt))) return;
    nxt->n = nxt->used = 0;
    page->build();
    layout(nxt);
    if (rows_same(cur, nxt)) {                                  /* the options' own arrays may be new */
        for (int i = 0; i < cur->n; i++) { cur->r[i].opts = nxt->r[i].opts; cur->r[i].rgb = nxt->r[i].rgb; }
        if (cur->height == nxt->height) return;
    }
    int fid = 0, farg = 0;                                      /* the focus stays with its row */
    if (fr >= 0 && cur && fr < cur->n) { fid = cur->r[fr].id; farg = cur->r[fr].arg; }
    struct form *t = cur;
    cur = nxt;
    nxt = t;
    hot = -1;
    if (fr >= 0) {
        fr = -1;
        for (int i = 0; i < cur->n && fr < 0; i++) if (fid && cur->r[i].id == fid && cur->r[i].arg == farg && parts(&cur->r[i])) fr = i;
        if (fr >= 0 && fpart >= parts(&cur->r[fr])) fpart = 0;
    }
    ui_canvas_set_extent(cv, view_w(), cur->height);
    ui_canvas_invalidate(cv, 0, 0, -1, -1);
    marks();
}
void form_page(const struct page *p)
{
    page = p;
    fr = held = hot = -1;
    fpart = 0;
    mark_id = -1;
    if (cur) cur->n = -1;                                       /* nothing is the same */
    form_refresh();
    ui_canvas_scroll_to(cv, 0, 0);
}

static void into_view(int y, int h)
{
    int sx, sy, vw, vh;
    ui_canvas_scroll(cv, &sx, &sy);
    ui_canvas_size(cv, &vw, &vh);
    if (y - 20 < sy) sy = y - 20;
    else if (y + h + 20 > sy + vh) sy = y + h + 20 - vh;
    else return;
    ui_canvas_scroll_to(cv, 0, sy < 0 ? 0 : sy);
    marks();
}
void form_show(int id)
{
    if (!cur || !id) return;
    for (int i = 0; i < cur->n; i++)
        if (cur->r[i].id == id) {
            mark_id = id;
            into_view(cur->r[i].y - 60, cur->r[i].h + 120);
            if (parts(&cur->r[i])) { fr = i; fpart = 0; }
            ui_canvas_invalidate(cv, 0, 0, -1, -1);
            return;
        }
}

/* the toolkit says when the mouse leaves the window, and paints a part anew when it goes to another one, but does not tell the part */
static int over(int i) { return hot == i && cv->hover; }

/* ------------------------------------------------------------ paint */
static void ring(ui_gc *g, struct ui_rect p, int r) { ui_frame_round(g, p.x - 3, p.y - 3, p.w + 6, p.h + 6, r + 3, 2, ui_color_of(UI_C_ACCENT)); }
static void button(ui_gc *g, struct ui_rect p, const char *t, int over, int off)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    ui_fill_round(g, p.x, p.y, p.w, p.h, 7, ui_color_of(UI_C_RAISED));
    if (over && !off) ui_fill_round(g, p.x, p.y, p.w, p.h, 7, gfx_alpha(ui_color_of(UI_C_ACCENT), 60));
    ui_frame_round(g, p.x, p.y, p.w, p.h, 7, 1, ui_color_of(UI_C_BORDER));
    int tw = ui_text_width(f, t, -1);
    ui_text(g, f, p.x + (p.w - tw) / 2, p.y + (p.h - ui_font_height(f)) / 2, t, -1, ui_color_of(off ? UI_C_TEXT_DISABLED : UI_C_TEXT));
}
static void paint_row(ui_gc *g, int i)
{
    const struct row *r = &cur->r[i];
    const struct font *f = ui_font(UI_FONT_BODY), *s = ui_font(UI_FONT_SMALL);
    int x0 = MARGIN, w = col_w(), x = x0 + PADX, xr = x0 + w - PADX, cy = r->y + r->h / 2, fh = ui_font_height(f);
    ui_color text = ui_color_of(r->off ? UI_C_TEXT_DISABLED : UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_color_of(UI_C_ACCENT);
    if (r->kind == R_HEAD) { ui_text(g, ui_font(UI_FONT_BOLD), x0 + 4, r->y + r->h - ui_font_height(ui_font(UI_FONT_BOLD)) - 8, r->label, -1, ui_color_of(UI_C_TEXT)); return; }
    if (r->kind == R_NOTE) { ui_text_box(g, s, (struct ui_rect){ x0 + 4, r->y + 8, w - 8, r->h }, r->note, dim, UI_TEXT_WRAP); return; }
    /* the card behind it */
    ui_color sf = ui_color_of(UI_C_SURFACE);
    if (r->card == 3) ui_fill_round(g, x0, r->y, w, r->h, 10, sf);
    else if (r->card == 1) { ui_fill_round(g, x0, r->y, w, r->h, 10, sf); ui_fill(g, x0, r->y + r->h - 10, w, 10, sf); }
    else if (r->card == 2) { ui_fill_round(g, x0, r->y, w, r->h, 10, sf); ui_fill(g, x0, r->y, w, 10, sf); }
    else ui_fill(g, x0, r->y, w, r->h, sf);
    if (!(r->card & 2)) ui_fill(g, x, r->y + r->h - 1, w - 2 * PADX, 1, ui_color_of(UI_C_BORDER));
    if (r->id && r->id == mark_id) ui_fill_round(g, x0 + 5, r->y + 8, 4, r->h - 16, 2, acc);
    int np = parts(r);
    if (r->kind == R_DRAW) {
        struct ui_rect a = part_rect(r, 0);
        if (r->draw && r->draw->paint) r->draw->paint(g, a);
        if (fr == i && fkeys && has_focus) ring(g, a, 7);
        return;
    }
    if (r->kind == R_ITEM && !r->b1[0] && r->press && over(i)) ui_fill_round(g, x0 + 4, r->y + 3, w - 8, r->h - 6, 8, gfx_alpha(ui_color_of(UI_C_TEXT), 16));
    if (r->kind != R_PICS && r->imgs) { ui_image_scaled(g, x, cy - 20, 40, 40, r->imgs); x += 52; }   /* f_pic: a round picture */
    else if (r->icon) { if (r->icon >= UI_ICON_DYN || r->icon > 0) ui_icon(g, r->icon, 32, x, cy - 16); x += 44; }
    /* the words */
    int rw = right_w(r), tw = xr - rw - 24 - x;
    if (r->kind == R_STATE) {
        ui_text(g, f, x, r->y + 12, r->label, -1, text);
        int vx = x0 + PADX + (w - 2 * PADX) * 2 / 5;
        ui_text_box(g, s, (struct ui_rect){ vx, r->y + 13, xr - vx, r->h }, r->right, dim, UI_TEXT_WRAP);
        return;
    }
    if (r->kind == R_BAR) {
        ui_text(g, f, x, r->y + 12, r->label, -1, text);
        int by = r->y + 12 + fh + 6, bw = w - 2 * PADX;
        ui_fill_round(g, x, by, bw, 8, 4, ui_color_of(UI_C_RAISED));
        int fw = bw * r->v / 1000;
        if (fw > 0) ui_fill_round(g, x, by, fw < 8 ? 8 : fw, 8, 4, r->v > 900 ? ui_color_of(UI_C_ERROR) : acc);
        if (r->note[0]) ui_text_box(g, s, (struct ui_rect){ x, by + 14, bw, 200 }, r->note, dim, UI_TEXT_WRAP);
        return;
    }
    if (r->kind != R_PICS) {
        int nh = r->note[0] ? wrapped(r->note, tw) + 3 : 0, ty = r->y + (r->h - fh - nh) / 2;
        ui_text_box(g, f, (struct ui_rect){ x, ty, tw, fh }, r->label, text, UI_TEXT_ELLIPSIS);
        if (nh) ui_text_box(g, s, (struct ui_rect){ x, ty + fh + 3, tw, nh }, r->note, dim, UI_TEXT_WRAP);
    }
    struct ui_rect p = part_rect(r, 0);
    if (r->busy && r->kind != R_ITEM) { ui_text(g, s, xr - ui_text_width(s, "Working...", -1), cy - ui_font_height(s) / 2, "Working...", -1, acc); return; }
    switch (r->kind) {
    case R_SWITCH:
        ui_fill_round(g, p.x, p.y, p.w, p.h, 13, r->v ? (r->off ? gfx_alpha(acc, 110) : acc) : ui_color_of(UI_C_RAISED));
        if (!r->v) ui_frame_round(g, p.x, p.y, p.w, p.h, 13, 1, ui_color_of(UI_C_TEXT_DIM));
        gfx_circle(g, 2 * (r->v ? p.x + p.w - 13 : p.x + 13), 2 * (p.y + 13), 2 * 8, r->v ? ui_color_of(UI_C_ACCENT_TEXT) : ui_color_of(UI_C_TEXT_DIM));
        break;
    case R_CHOICE:
        button(g, p, "", over(i), r->off);
        ui_text_box(g, f, (struct ui_rect){ p.x + 12, p.y + (p.h - fh) / 2, p.w - 42, fh }, r->right, text, UI_TEXT_ELLIPSIS);
        gfx_chevron(g, p.x + p.w - 18, p.y + p.h / 2, 5, 0, dim);
        break;
    case R_SLIDER: {
        int span = p.w - 16, k = r->max > r->min ? (r->v - r->min) * span / (r->max - r->min) : 0;
        ui_fill_round(g, p.x, p.y + 13, p.w, 6, 3, ui_color_of(UI_C_RAISED));
        ui_fill_round(g, p.x, p.y + 13, k + 8, 6, 3, r->off ? dim : acc);
        gfx_circle(g, 2 * (p.x + 8 + k), 2 * (p.y + 16), 2 * (held == i ? 9 : 8), r->off ? dim : acc);
        char b[48];
        ksnprintf(b, sizeof b, "%d%s", r->v, r->right);
        ui_text(g, s, xr - ui_text_width(s, b, -1), cy - ui_font_height(s) / 2, b, -1, dim);
        break;
    }
    case R_BUTTON: button(g, p, r->b1, over(i), r->off); break;
    case R_COLORS:
        for (int k = 0; k < r->n; k++) {
            p = part_rect(r, k);
            gfx_circle(g, 2 * p.x + p.w, 2 * p.y + p.h, 2 * 12, UI_HEX(r->rgb[k]));
            if (k == r->v) gfx_ring(g, 2 * p.x + p.w, 2 * p.y + p.h, 2 * 16, 4, ui_color_of(UI_C_TEXT));
        }
        break;
    case R_PICS:
        for (int k = 0; k < r->n; k++) {
            p = part_rect(r, k);
            if (r->imgs && r->imgs[k].px) ui_image_scaled(g, p.x, p.y, p.w, p.h, &r->imgs[k]);
            else { ui_fill(g, p.x, p.y, p.w, p.h, ui_color_of(UI_C_RAISED)); ui_icon(g, UI_ICON_IMAGE, 32, p.x + p.w / 2 - 16, p.y + p.h / 2 - 16); }
            if (k == r->v) ui_frame_round(g, p.x - 3, p.y - 3, p.w + 6, p.h + 6, 4, 3, acc);
            else if (over(i) && hot_part == k) ui_frame_round(g, p.x - 2, p.y - 2, p.w + 4, p.h + 4, 3, 2, dim);
            ui_text_box(g, s, (struct ui_rect){ p.x, p.y + p.h + 5, p.w, ui_font_height(s) }, r->opts[k], dim, UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
        }
        break;
    case R_ITEM: {
        int e = xr;
        if (r->busy) { e -= ui_text_width(s, "Working...", -1); ui_text(g, s, e, cy - ui_font_height(s) / 2, "Working...", -1, acc); return; }
        for (int k = np - 1; k >= 0 && r->b1[0]; k--) { p = part_rect(r, k); button(g, p, k ? r->b2 : r->b1, over(i) && hot_part == k, 0); e = p.x - 14; }
        if (!np && r->b1[0]) for (int k = r->b2[0] ? 1 : 0; k >= 0; k--) { p = part_rect(r, k); button(g, p, k ? r->b2 : r->b1, 0, 1); e = p.x - 14; }
        if (r->right[0]) ui_text(g, s, e - ui_text_width(s, r->right, -1), cy - ui_font_height(s) / 2, r->right, -1, dim);
        break;
    }
    }
    if (fr == i && fkeys && has_focus && fpart < np) { p = part_rect(r, fpart); ring(g, p, r->kind == R_SWITCH ? 13 : r->kind == R_COLORS ? 17 : 7); }
}
static void paint(ui_gc *g, int y, int h)
{
    ui_fill(g, 0, y, view_w(), h, ui_color_of(UI_C_WINDOW));
    if (!page || !cur) return;
    ui_text(g, ui_font(UI_FONT_HEADING), MARGIN + 4, 16, page->name, -1, ui_color_of(UI_C_TEXT));
    for (int i = 0; i < cur->n; i++)
        if (cur->r[i].y < y + h && cur->r[i].y + cur->r[i].h > y) paint_row(g, i);
}

/* ------------------------------------------------------------ what the user does */
static void act(int i, int k, int v)
{
    struct row *r = &cur->r[i];
    mark_id = -1;
    int id = r->id, arg = r->arg;
    if (page->event) page->event(id, arg, v);
    form_refresh();
}
static void choice_menu(int i)
{
    struct row *r = &cur->r[i];
    static struct ui_menu_item it[24];
    if (r->n > 14) { menu.id = r->id; menu.arg = r->arg; menu.n = r->n; pick(r->label, r->opts, r->n, r->v, 0, 0); return; }
    for (int k = 0; k < r->n; k++) it[k] = (struct ui_menu_item){ .label = r->opts[k], .command = CMD_MENU + k, .flags = k == r->v ? UI_MI_CHECKED : 0 };
    menu.id = r->id; menu.arg = r->arg; menu.n = r->n;
    struct ui_rect p = part_rect(r, 0), c = ui_widget_rect(cv);
    int sx, sy;
    ui_canvas_scroll(cv, &sx, &sy);
    ui_popup_menu(set_win, c.x + p.x, c.y + p.y + p.h + 2 - sy, it, r->n);
}
void form_menu(int command)
{
    int k = command - CMD_MENU;
    if (k < 0 || k >= menu.n || !page) return;
    mark_id = -1;
    if (page->event) page->event(menu.id, menu.arg, k);
    form_refresh();
}
static void press(int i, int k)
{
    struct row *r = &cur->r[i];
    switch (r->kind) {
    case R_SWITCH: act(i, 0, !r->v); break;
    case R_CHOICE: choice_menu(i); break;
    case R_BUTTON: act(i, 0, 0); break;
    case R_COLORS: case R_PICS: case R_ITEM: act(i, k, k); break;
    }
}
static void slide_to(int i, int v)
{
    struct row *r = &cur->r[i];
    v = v < r->min ? r->min : v > r->max ? r->max : v;
    if (v == r->v) return;
    r->v = v;
    mark_id = -1;
    if (page->event && !(r->late && held == i)) page->event(r->id, r->arg, v);
    ui_canvas_invalidate(cv, 0, r->y, view_w(), r->h);
}
static void slide(int i, int x)
{
    struct row *r = &cur->r[i];
    struct ui_rect p = part_rect(r, 0);
    int span = p.w - 16;
    slide_to(i, r->min + ((x - p.x - 8) * (r->max - r->min) + span / 2) / span);
}
static int hit(int x, int y, int *part)
{
    for (int i = 0; cur && i < cur->n; i++) {
        if (y < cur->r[i].y || y >= cur->r[i].y + cur->r[i].h) continue;
        for (int k = 0; k < parts(&cur->r[i]); k++) {
            struct ui_rect p = part_rect(&cur->r[i], k);
            if (x >= p.x - 4 && x < p.x + p.w + 4 && y >= p.y - 4 && y < p.y + p.h + 4) { *part = k; return i; }
        }
        return -1;
    }
    return -1;
}
static int step(int dir)                                        /* the next or the previous part; 0 past the end */
{
    int i = fr, k = fpart + dir;
    if (i < 0) { i = dir > 0 ? 0 : cur->n - 1; k = dir > 0 ? 0 : parts(&cur->r[i]) - 1; if (cur->n <= 0) return 0; }
    for (;;) {
        if (cur->r[i].kind == R_COLORS || cur->r[i].kind == R_PICS) {   /* one stop: Left and Right go through it */
            if (i != fr && parts(&cur->r[i])) { fr = i; fpart = cur->r[i].v > 0 ? cur->r[i].v : 0; break; }
        } else if (k >= 0 && k < parts(&cur->r[i])) { fr = i; fpart = k; break; }
        i += dir;
        if (i < 0 || i >= cur->n) return 0;
        k = dir > 0 ? 0 : parts(&cur->r[i]) - 1;
    }
    into_view(cur->r[fr].y, cur->r[fr].h);
    ui_canvas_invalidate(cv, 0, 0, -1, -1);
    return 1;
}
static int key(const struct input_key *k)
{
    if (!k->down || !cur || (k->mods & (MOD_ALT | MOD_CTRL))) return 0;
    int sx, sy, vw, vh;
    ui_canvas_scroll(cv, &sx, &sy);
    ui_canvas_size(cv, &vw, &vh);
    if (!fkeys) { fkeys = 1; ui_canvas_invalidate(cv, 0, 0, -1, -1); }
    struct row *r = fr >= 0 && fr < cur->n ? &cur->r[fr] : 0;
    switch (k->code) {
    case KEY_TAB: if (step(k->mods & MOD_SHIFT ? -1 : 1)) return 1; fr = -1; ui_canvas_invalidate(cv, 0, 0, -1, -1); return 0;
    case KEY_DOWN: if (!step(1)) ui_canvas_scroll_to(cv, 0, sy + 60); return 1;
    case KEY_UP: if (!step(-1)) ui_canvas_scroll_to(cv, 0, sy - 60); return 1;
    case KEY_PAGEDOWN: ui_canvas_scroll_to(cv, 0, sy + vh - 60); return 1;
    case KEY_PAGEUP: ui_canvas_scroll_to(cv, 0, sy - vh + 60); return 1;
    case KEY_HOME: ui_canvas_scroll_to(cv, 0, 0); return 1;
    case KEY_END: ui_canvas_scroll_to(cv, 0, cur->height); marks(); return 1;
    case KEY_LEFT: case KEY_RIGHT: {
        int d = k->code == KEY_LEFT ? -1 : 1;
        if (!r) return 1;
        if (r->kind == R_SLIDER) { int st = (r->max - r->min) / 20; slide_to(fr, r->v + d * (st ? st : 1)); }
        else if (r->kind == R_COLORS || r->kind == R_PICS) { if (fpart + d >= 0 && fpart + d < r->n) { fpart += d; ui_canvas_invalidate(cv, 0, 0, -1, -1); } }
        else if (r->kind == R_CHOICE && r->v + d >= 0 && r->v + d < r->n) act(fr, 0, r->v + d);
        return 1;
    }
    case KEY_SPACE: case KEY_ENTER: if (!k->repeat && r && fpart < parts(r)) press(fr, fpart); return 1;     /* held down: once */
    }
    return 0;
}
static int on_event(const struct ui_event *ev)
{
    int k = 0, i;
    switch (ev->type) {
    case UI_EV_PAINT: paint(ev->paint.gc, ev->paint.y, ev->paint.h); return 1;
    case UI_EV_FOCUS:
        has_focus = 1;
        ui_canvas_invalidate(cv, 0, 0, -1, -1);
        return 1;
    case UI_EV_BLUR: has_focus = 0; ui_canvas_invalidate(cv, 0, 0, -1, -1); return 1;
    case UI_EV_KEY: return key(&ev->key);
    case UI_EV_WHEEL: return 0;                                 /* the canvas scrolls */
    case UI_EV_MOUSE_LEAVE: if (hot >= 0) { hot = -1; ui_canvas_invalidate(cv, 0, 0, -1, -1); } return 1;
    case UI_EV_MOUSE_DOWN:
        if (ev->mouse.button != INPUT_BTN_LEFT) return 1;
        i = hit(ev->mouse.x, ev->mouse.y, &k);
        fkeys = 0;
        if (i < 0) return 1;
        fr = held = i; fpart = held_part = k;
        if (cur->r[i].kind == R_SLIDER) slide(i, ev->mouse.x);
        if (cur->r[i].kind == R_DRAW && cur->r[i].draw->mouse) cur->r[i].draw->mouse(0, ev->mouse.x, ev->mouse.y, part_rect(&cur->r[i], 0));
        ui_canvas_invalidate(cv, 0, cur->r[i].y, view_w(), cur->r[i].h);
        return 1;
    case UI_EV_MOUSE_MOVE:
        if (held >= 0) {
            if (cur->r[held].kind == R_SLIDER) slide(held, ev->mouse.x);
            if (cur->r[held].kind == R_DRAW && cur->r[held].draw->mouse) {
                cur->r[held].draw->mouse(1, ev->mouse.x, ev->mouse.y, part_rect(&cur->r[held], 0));
                ui_canvas_invalidate(cv, 0, cur->r[held].y, view_w(), cur->r[held].h);
            }
            return 1;
        }
        i = hit(ev->mouse.x, ev->mouse.y, &k);
        if (i != hot || k != hot_part) { hot = i; hot_part = k; ui_canvas_invalidate(cv, 0, 0, -1, -1); }
        ui_window_set_cursor(set_win, i >= 0 ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
        return 1;
    case UI_EV_MOUSE_UP: {
        int h = held, hp = held_part;
        held = -1;
        if (h < 0) return 1;
        if (cur->r[h].kind == R_DRAW) {
            mark_id = -1;
            if (cur->r[h].draw->mouse) cur->r[h].draw->mouse(2, ev->mouse.x, ev->mouse.y, part_rect(&cur->r[h], 0));
            ui_canvas_invalidate(cv, 0, 0, -1, -1);
            form_refresh();
            return 1;
        }
        if (cur->r[h].kind == R_SLIDER) { ui_canvas_invalidate(cv, 0, 0, -1, -1); klog(KLOG_INFO, "settings: slider %s %d.%d %d", page->id, cur->r[h].id, cur->r[h].arg, cur->r[h].v); if (cur->r[h].late && page->event) page->event(cur->r[h].id, cur->r[h].arg, cur->r[h].v); form_refresh(); return 1; }
        i = hit(ev->mouse.x, ev->mouse.y, &k);
        if (i == h && k == hp) press(i, k);
        return 1;
    }
    }
    return 0;
}
ui_widget *form_new(ui_window *w, int x, int y, int cw, int ch)
{
    cv = ui_canvas(w, x, y, cw, ch, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, on_event, 0);
    ui_widget_set_anchor(cv, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    cur = kzalloc(sizeof *cur);
    nxt = kzalloc(sizeof *nxt);
    if (cur) cur->n = -1;
    return cv;
}
