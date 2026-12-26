/* sw_ui.c -- the form the pages of Software are drawn with (sw_ui.h says how it is used).
 *
 * After Settings' set_form.c: rows in one of two buffers, compared, painted when something changed.  Different here:
 * more than one form in a window; the scroll bar lies over the margin and is there only when there is something to
 * scroll; the keyboard's focus is on a small canvas below the form (kb), so that the toolkit's frame around a whole
 * canvas does not show, only the ring around the part that Enter presses. */
#include "sw_ui.h"
#include "ui_priv.h"
#include "input.h"
#include "sw.h"
#include "pkg.h"
#include "vfs.h"

enum { R_HEAD, R_GAP, R_NOTE, R_STATE, R_SWITCH, R_CHOICE, R_BUTTON, R_ITEM, R_PROGRESS, R_CHIPS, R_HERO, R_TEXT, R_DOT, R_SUB };
#define PADX 18
#define RAD 10
#define HPAD 22                 /* the hero's */
#define PIC 64
#define BTN 34
#define HBTN 36
#define CHUNK 16000
#define NO_RUN (-3)
#define CMD_MENU 60             /* a choice's menu: the window's ids 60 to 83 */
#define MENU_MAX 24
#define T_ANIM 2                /* the window's timer 2: what moves */

struct row {
    int kind, id, arg, icon, v, n, press, off, open, run, tone;     /* open: 0 no, 1 closed, 2 open */
    const char *label, *note, *right, *b1, *b2, *busy;
    const char *const *opts;
    struct hero *hero;
    int y, h, card, ind;                                        /* card: 1 first, 2 last of its card (bits); ind: words below an open item's name */
};
struct chunk { struct chunk *next; size_t used; char d[CHUNK]; };
struct rows { struct row *r; int n, cap, height; struct chunk *a, *at; };
struct form {
    const char *name;
    ui_window *w;
    ui_widget *cv, *kb;
    void (*build)(void);
    void (*event)(int id, int arg, int v);
    struct rows b[2], *cur, *nxt;
    int on, maxw, fresh;                                        /* fresh: nothing on the screen can stay */
    int fr, fpart, fkeys, focus;                                /* the row with the focus, its part; shown after a key */
    int lost, lost_arg;                                         /* the focus was on this row, and nothing can be pressed there now */
    int hot, hot_part, held, held_part, mx, my;                 /* mx, my: the mouse, in the view */
    int mark;                                                   /* form_find: marked until something is pressed */
    int drag, drag_at;                                          /* the scroll bar */
    struct form *next;
};
static struct form *forms, *B;                                  /* B: the form whose build() runs */
static struct { struct form *f; int id, arg, n; } menu;
static int tabbed, moving, marks_on = -1;
static struct row dummy;

/* ------------------------------------------------------------ rows */
static void *room(size_t l)
{
    struct rows *s = B->nxt;
    struct chunk *c = s->at;
    l = (l + 7) & ~(size_t)7;
    if (l > CHUNK) return 0;
    if (!c || c->used + l > CHUNK) {
        struct chunk *k = c ? c->next : s->a;
        if (!k) {
            k = kmalloc(sizeof *k);
            if (!k) return 0;
            k->next = 0;
            if (c) c->next = k; else s->a = k;
        }
        k->used = 0;
        s->at = c = k;
    }
    void *d = c->d + c->used;
    c->used += l;
    return d;
}
static const char *keep(const char *s)
{
    if (!s || !*s || !B) return "";
    size_t l = strlen(s) + 1;
    if (l > CHUNK) l = CHUNK;
    char *d = room(l);
    if (!d) return "";
    memcpy(d, s, l);
    d[l - 1] = 0;
    return d;
}
static struct row *add(int kind, int id, int arg, const char *label, const char *note)
{
    struct rows *s = B ? B->nxt : 0;
    if (!s) return &dummy;
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 64;
        struct row *r = kmalloc((size_t)cap * sizeof *r);
        if (!r) return &dummy;
        if (s->r) memcpy(r, s->r, (size_t)s->n * sizeof *r);
        kmfree(s->r);
        s->r = r;
        s->cap = cap;
    }
    struct row *r = &s->r[s->n++];
    memset(r, 0, sizeof *r);
    r->kind = kind; r->id = id; r->arg = arg;
    r->label = keep(label); r->note = keep(note);
    r->right = r->b1 = r->b2 = r->busy = "";
    r->run = NO_RUN;
    r->tone = -1;
    return r;
}
static struct row *last(void) { return B && B->nxt->n ? &B->nxt->r[B->nxt->n - 1] : &dummy; }
static int pm(int v) { return v < 0 ? -1 : v > 1000 ? 1000 : v; }

void f_head(const char *t) { add(R_HEAD, 0, 0, t, 0); }
void f_gap(void) { add(R_GAP, 0, 0, 0, 0); }
void f_note(const char *t) { add(R_NOTE, 0, 0, 0, t); }
void f_text(const char *t) { add(R_TEXT, 0, 0, 0, t); }
void f_dot(const char *t) { add(R_DOT, 0, 0, 0, t); }
void f_sub(const char *t) { add(R_SUB, 0, 0, t, 0); }
void f_state(int id, const char *l, const char *v) { struct row *r = add(R_STATE, id, 0, l, 0); r->right = keep(v); }
void f_switch(int id, int arg, const char *l, const char *note, int on) { add(R_SWITCH, id, arg, l, note)->v = !!on; }
void f_choice(int id, int arg, const char *l, const char *note, const char *const *opts, int n, int sel)
{
    struct row *r = add(R_CHOICE, id, arg, l, note);
    r->opts = opts; r->n = n > MENU_MAX ? MENU_MAX : n; r->v = sel;
    r->right = sel >= 0 && sel < n ? keep(opts[sel]) : "Choose";
}
void f_button(int id, int arg, const char *l, const char *note, const char *b) { struct row *r = add(R_BUTTON, id, arg, l, note); r->b1 = keep(b); }
void f_item(int id, int arg, int icon, const char *name, const char *note, const char *right, const char *b1, const char *b2, int press)
{
    struct row *r = add(R_ITEM, id, arg, name, note);
    r->icon = icon; r->right = keep(right); r->b1 = keep(b1); r->b2 = keep(b2); r->press = press;
}
void f_progress(const char *l, const char *right, int permille, const char *note)
{
    struct row *r = add(R_PROGRESS, 0, 0, l, note);
    r->right = keep(right); r->run = pm(permille);
}
void f_chips(int id, const char *const *names, int n, int sel)
{
    struct row *r = add(R_CHIPS, id, 0, 0, 0);
    const char **o = B ? room(8 * sizeof *o) : 0;
    r->n = !o ? 0 : n > 8 ? 8 : n;
    for (int i = 0; i < r->n; i++) o[i] = keep(names[i]);
    r->opts = o; r->v = sel;
}
void f_hero(int id, const struct hero *h)
{
    struct row *r = add(R_HERO, id, 0, h->title, h->text);
    struct hero *c = B ? room(sizeof *c) : 0;
    if (!c) return;
    *c = *h;
    c->title = r->label; c->text = r->note;
    r->b1 = c->b1 = keep(h->b1); r->b2 = c->b2 = keep(h->b2);
    c->left = keep(h->left); c->right = keep(h->right);
    r->hero = c;
}
void f_busy(const char *t) { last()->busy = keep(t); }
void f_off(int on) { last()->off = !!on; }
void f_open(int open) { last()->open = open ? 2 : 1; }
void f_run(int permille) { last()->run = pm(permille); }
void f_tone(int tone) { last()->tone = tone; }

/* ------------------------------------------------------------ geometry */
static const struct font *body(void) { return ui_font(UI_FONT_BODY); }
static const struct font *small(void) { return ui_font(UI_FONT_SMALL); }
static int fh(const struct font *f) { return ui_font_height(f); }
static int view_w(const struct form *f) { int w = 0, h = 0; ui_canvas_size(f->cv, &w, &h); return w; }
static int view_h(const struct form *f) { int w = 0, h = 0; ui_canvas_size(f->cv, &w, &h); return h; }
static int scrolled(const struct form *f) { int x = 0, y = 0; ui_canvas_scroll(f->cv, &x, &y); return y; }
static int col_w(const struct form *f) { int v = view_w(f), w = v - 2 * (v < 700 ? 20 : 28); return w > f->maxw ? f->maxw : w; }
static int col_x(const struct form *f) { return (view_w(f) - col_w(f)) / 2; }
static int tall(const struct font *f, const char *s, int w)     /* the height of s in w */
{
    struct ui_rect b = { 0, 0, w < 40 ? 40 : w, 0 };
    return s && *s ? ui_text_box(0, f, b, s, 0, UI_TEXT_WRAP) : 0;
}
static int wide(const struct font *f, const char *s) { return ui_text_width(f, s, -1); }
static int btn_w(const char *t) { int w = wide(body(), t) + 32; return w < 84 ? 84 : w; }
static int is_text(const struct row *r) { return r->kind == R_TEXT || r->kind == R_DOT || r->kind == R_SUB; }
static int in_card(const struct row *r) { return r->kind != R_HEAD && r->kind != R_NOTE && r->kind != R_GAP && r->kind != R_HERO && r->kind != R_CHIPS; }
/* the width the control at the right needs */
static int right_w(const struct row *r)
{
    int w = 0;
    if (r->busy[0] && r->kind != R_STATE) return wide(small(), r->busy) + (r->open ? 28 : 0);
    switch (r->kind) {
    case R_SWITCH: return 46;
    case R_CHOICE: w = wide(body(), r->right) + 52; return w < 170 ? 170 : w > 330 ? 330 : w;
    case R_BUTTON: return btn_w(r->b1);
    case R_ITEM:
        if (r->b1[0]) w += btn_w(r->b1);
        if (r->b2[0]) w += 10 + btn_w(r->b2);
        if (r->open) w += w ? 28 : 14;
        if (r->right[0]) w += (w ? 14 : 0) + wide(small(), r->right);
    }
    return w;
}
/* the hero's parts: the column of its buttons, the words, the bar */
struct hbox { int bw, tx, tw, th, sh, ty, by; };
static struct hbox hero_box(const struct form *f, const struct row *r)
{
    struct hbox b;
    int w = col_w(f), x = col_x(f), any = r->b1[0] || r->b2[0];
    b.bw = w / 5 + 20;
    if (b.bw < 140) b.bw = 140;
    if (b.bw > 176) b.bw = 176;
    b.tx = x + HPAD + PIC + 20;
    b.tw = x + w - HPAD - (any ? b.bw + 20 : 0) - b.tx;
    b.th = tall(ui_font(UI_FONT_HEADING), r->label, b.tw);
    b.sh = r->note[0] ? tall(body(), r->note, b.tw) + 5 : 0;
    b.ty = 24 + (b.th + b.sh < PIC ? (PIC - b.th - b.sh) / 2 : -3);
    b.by = b.ty + b.th + b.sh;
    int bb = 24 + (r->b2[0] ? 2 * HBTN + 8 : PIC);
    if (b.by < bb) b.by = bb;
    b.by += 18;
    return b;
}
static int row_h(const struct form *f, const struct row *r, int first)
{
    int w = col_w(f) - 2 * PADX - r->ind, h, b = fh(body());
    switch (r->kind) {
    case R_HEAD: return fh(ui_font(UI_FONT_BOLD)) + (first ? 14 : 34);
    case R_GAP: return first ? 0 : 14;
    case R_NOTE: return tall(small(), r->note, col_w(f) - 8) + 18;
    case R_CHIPS: return BTN + 12;
    case R_HERO: {
        struct hbox x = hero_box(f, r);
        return x.by + (r->hero && r->hero->bar != BAR_NONE ? 8 + 6 + fh(small()) + 18 : 4);
    }
    case R_TEXT: return tall(body(), r->note, w);
    case R_DOT: return tall(body(), r->note, w - 18);
    case R_SUB: return fh(small()) + 4;
    case R_PROGRESS: return 12 + b + 8 + 8 + (r->note[0] ? tall(small(), r->note, w) + 6 : 0) + 14;
    case R_STATE:
        h = tall(small(), r->right, w - w * 2 / 5) + 24;
        return h < b + 24 ? b + 24 : h;
    }
    h = b + 26;
    if (r->note[0]) h += tall(small(), r->note, w - right_w(r) - 24 - (r->icon ? 44 : 0)) + 3;
    if (r->run != NO_RUN) h += 12;
    return h < 54 ? 54 : h;
}
/* the words of a card stand close together, with air before what is not words */
static int air_above(const struct rows *s, int i) { return !is_text(&s->r[i]) ? 0 : (s->r[i].card & 1) ? 15 : !is_text(&s->r[i - 1]) ? 4 : s->r[i].kind == R_SUB ? 12 : s->r[i - 1].kind == R_SUB ? 1 : 5; }
static int air_below(const struct rows *s, int i) { return !is_text(&s->r[i]) ? 0 : (s->r[i].card & 2) || !is_text(&s->r[i + 1]) ? 15 : 0; }
static void layout(const struct form *f, struct rows *s)
{
    int y = 18;
    for (int i = 0; i < s->n; i++) {
        struct row *r = &s->r[i];
        r->card = !in_card(r) ? 0 : (!i || !in_card(r - 1) ? 1 : 0) | (i == s->n - 1 || !in_card(r + 1) ? 2 : 0);
        r->ind = !is_text(r) || (r->card & 1) ? 0 : is_text(r - 1) ? r[-1].ind : r[-1].open == 2 && r[-1].icon ? 44 : 0;
    }
    for (int i = 0; i < s->n; i++) {
        struct row *r = &s->r[i];
        r->y = y;
        r->h = row_h(f, r, !i) + air_above(s, i) + air_below(s, i);
        y += r->h;
    }
    s->height = y + 28;
}
static int chip_x(const struct form *f, const struct row *r, int k)
{
    int x = col_x(f);
    for (int i = 0; i < k; i++) x += wide(body(), r->opts[i]) + 28 + 8;
    return x;
}
/* the parts of a row that can be pressed, in the keyboard's order: an item that opens is itself the first one, then its
 * buttons.  value() is what event() gets for a part */
static int blocked(const struct row *r) { return r->off || (r->busy[0] && r->kind != R_HERO); }
static int whole(const struct row *r) { return r->kind == R_ITEM && (r->open || (r->press && !blocked(r))); }
static int parts(const struct row *r)
{
    if (r->kind == R_ITEM) return whole(r) + (blocked(r) ? 0 : (r->b1[0] != 0) + (r->b2[0] != 0));
    if (blocked(r)) return 0;
    switch (r->kind) {
    case R_SWITCH: case R_CHOICE: case R_BUTTON: return 1;
    case R_CHIPS: return r->n;
    case R_HERO: return r->b2[0] ? 2 : r->b1[0] ? 1 : 0;
    }
    return 0;
}
static int value(const struct row *r, int k) { return !whole(r) ? k : k ? k - 1 : r->b1[0] ? 2 : 0; }
static int part_on(const struct row *r, int k) { return r->kind != R_HERO || !r->hero ? 1 : k ? !r->hero->off2 : r->b1[0] && !r->hero->off1; }
static struct ui_rect rect_of(const struct form *f, const struct row *r, int k)
{
    int x0 = col_x(f), w = col_w(f), xr = x0 + w - PADX, cy = r->y + r->h / 2, a;
    struct ui_rect p = { 0, 0, 0, 0 };
    switch (r->kind) {
    case R_SWITCH: p = (struct ui_rect){ xr - 46, cy - 13, 46, 26 }; break;
    case R_CHOICE: a = right_w(r); p = (struct ui_rect){ xr - a, cy - BTN / 2, a, BTN }; break;
    case R_BUTTON: a = btn_w(r->b1); p = (struct ui_rect){ xr - a, cy - BTN / 2, a, BTN }; break;
    case R_CHIPS: p = (struct ui_rect){ chip_x(f, r, k), r->y + 2, wide(body(), r->opts[k]) + 28, BTN }; break;
    case R_HERO: { struct hbox b = hero_box(f, r); p = (struct ui_rect){ x0 + w - HPAD - b.bw, r->y + 24 + (r->b2[0] ? k * (HBTN + 8) : (PIC - HBTN) / 2), b.bw, HBTN }; break; }
    case R_ITEM:                                                /* k: 0, 1 a button, -1 the row */
        if (k < 0) { p = (struct ui_rect){ x0 + 1, r->y + 1, w - 2, r->h - 2 }; break; }
        if (r->open) xr -= 28;
        a = r->b2[0] ? btn_w(r->b2) + 10 : 0;
        if (k) p = (struct ui_rect){ xr - a + 10, cy - BTN / 2, a - 10, BTN };
        else p = (struct ui_rect){ xr - a - btn_w(r->b1), cy - BTN / 2, btn_w(r->b1), BTN };
        break;
    }
    return p;
}
static struct ui_rect part_rect(const struct form *f, const struct row *r, int k) { return rect_of(f, r, whole(r) ? k - 1 : k); }

/* the row to light up: the toolkit says when the mouse leaves the window, and paints a part anew when it goes to another one,
 * but does not tell the part that it went */
static int over(const struct form *f) { return f->cv->hover ? f->hot : -1; }

/* ------------------------------------------------------------ pictures: thick round lines and arcs, whole numbers only */
struct seg { int x0, y0, x1, y1; };                             /* in 1/2 px from the picture's centre */
static void lines(ui_gc *g, int cx, int cy, const struct seg *s, int n, int width2, ui_color c)
{
    int R = PIC / 2 + 2, a = (int)(c >> 24);
    for (int j = -R; j < R; j++)
        for (int i = -R; i < R; i++) {
            int best = 0;
            for (int k = 0; k < n && best < 16; k++) {
                int64_t px = i * 16 + 8 - s[k].x0 * 8, py = j * 16 + 8 - s[k].y0 * 8;
                int64_t vx = (s[k].x1 - s[k].x0) * 8, vy = (s[k].y1 - s[k].y0) * 8, l2 = vx * vx + vy * vy;
                int64_t t = l2 ? (px * vx + py * vy) * 256 / l2 : 0;
                t = t < 0 ? 0 : t > 256 ? 256 : t;
                px -= vx * t / 256; py -= vy * t / 256;
                int64_t d2 = px * px + py * py;
                int cov;
                if (d2 > (int64_t)(width2 * 4 + 8) * (width2 * 4 + 8)) continue;
                for (cov = 0; cov < 16 && (int64_t)(width2 * 4 + 8 - cov - 1) * (width2 * 4 + 8 - cov - 1) >= d2; ) cov++;
                if (cov > best) best = cov;
            }
            if (best) ui_fill(g, cx + i, cy + j, 1, 1, (c & 0xFFFFFF) | (uint32_t)(a * best / 16) << 24);
        }
}
static void strokes(ui_gc *g, int cx, int cy, const struct seg *s, int n, int width2, int z, ui_color c)    /* drawn for PIC, shown at z */
{
    struct seg t[8];
    for (int i = 0; i < n && i < 8; i++) t[i] = (struct seg){ s[i].x0 * z / PIC, s[i].y0 * z / PIC, s[i].x1 * z / PIC, s[i].y1 * z / PIC };
    width2 = width2 * z / PIC;
    lines(g, cx, cy, t, n, width2 < 4 ? 4 : width2, c);
}
static const int16_t sin60[16] = { 0, 27, 53, 79, 104, 128, 150, 171, 190, 207, 222, 234, 243, 250, 255, 256 };    /* sin(6 degrees * k) * 256 */
static int isin(int k) { k = (k % 60 + 60) % 60; return k <= 15 ? sin60[k] : k <= 30 ? sin60[30 - k] : k <= 45 ? -sin60[k - 30] : -sin60[60 - k]; }
static int icos(int k) { return isin(k + 15); }
/* a piece of a ring, clockwise from the top: `from` and `len` in 60ths */
static void arc(ui_gc *g, int cx, int cy, int r2, int width2, int from, int len, ui_color c)
{
    struct seg s[60];
    if (len > 59) { gfx_ring(g, 2 * cx, 2 * cy, r2 + width2 / 2, width2, c); return; }
    for (int k = 0; k < len; k++)
        s[k] = (struct seg){ isin(from + k) * r2 / 256, -icos(from + k) * r2 / 256, isin(from + k + 1) * r2 / 256, -icos(from + k + 1) * r2 / 256 };
    if (len > 0) lines(g, cx, cy, s, len, width2, c);
}
static void picture(ui_gc *g, const struct hero *h, int x, int y, int z)
{
    int cx = x + z / 2, cy = y + z / 2, turn = (int)(clock_ms() / 25 % 60);
    ui_color acc = ui_color_of(UI_C_ACCENT), on = ui_color_of(UI_C_ACCENT_TEXT), amber = UI_HEX(0xC98A1E), calm = ui_color_of(UI_C_RAISED);
    ui_color text = ui_color_of(UI_C_TEXT), disc = acc, ink = on;
    if (h->pic == PIC_ICON) { ui_icon(g, h->icon, 48, cx - 24, cy - 24); return; }
    if (h->pic == PIC_COUNT) {
        char b[12];
        int of = h->of > 0 ? h->of : 60, len = h->secs * 60 / of;
        const struct font *f = ui_font(UI_FONT_TITLE);
        gfx_ring(g, 2 * cx, 2 * cy, z, 8, gfx_alpha(acc, 70));
        arc(g, cx, cy, z - 4, 8, 0, len > 60 ? 60 : len < 1 ? 1 : len, acc);
        if (h->secs > 99) f = ui_font(UI_FONT_HEADING);
        ksnprintf(b, sizeof b, "%d", h->secs);
        ui_text(g, f, cx - wide(f, b) / 2, cy - fh(f) / 2, b, -1, text);
        return;
    }
    int busy = h->pic == PIC_LOOK || h->pic == PIC_DOWN || h->pic == PIC_WORK;
    if (h->pic == PIC_LOOK || h->pic == PIC_AWAY || h->pic == PIC_PAUSE || h->pic == PIC_NET || h->pic == PIC_BACK) { disc = calm; ink = text; }
    if (h->pic == PIC_WARN || h->pic == PIC_WAIT || h->pic == PIC_RESTART) disc = amber;
    if (h->pic == PIC_BAD) disc = ui_color_of(UI_C_ERROR);
    gfx_circle(g, 2 * cx, 2 * cy, busy ? z - 14 : z, disc);
    if (disc == calm) gfx_ring(g, 2 * cx, 2 * cy, busy ? z - 14 : z, 2, ui_color_of(UI_C_BORDER));
    if (busy) {
        gfx_ring(g, 2 * cx, 2 * cy, z, 6, gfx_alpha(acc, 60));
        arc(g, cx, cy, z - 3, 6, turn, 15, acc);
    }
    static const struct seg check[] = { { -24, 2, -8, 18 }, { -8, 18, 24, -16 } };
    static const struct seg down[] = { { 0, -24, 0, 10 }, { -14, -4, 0, 10 }, { 14, -4, 0, 10 }, { -20, 24, 20, 24 } };
    static const struct seg list[] = { { -18, -12, 18, -12 }, { -18, 0, 18, 0 }, { -18, 12, 6, 12 } };
    static const struct seg head[] = { { -4, -40, 8, -28 }, { 8, -28, -4, -16 } };
    static const struct seg hands[] = { { 0, -18, 0, 0 }, { 0, 0, 12, 8 } };
    static const struct seg pause[] = { { -10, -18, -10, 18 }, { 10, -18, 10, 18 } };
    static const struct seg mark[] = { { 0, -24, 0, 4 }, { 0, 21, 0, 21 } };
    static const struct seg back[] = { { -22, 0, 22, 0 }, { -22, 0, -6, -16 }, { -22, 0, -6, 16 } };
    static const struct seg away[] = { { -26, 24, 26, -28 } };
    static const struct seg glass[] = { { 8, 8, 20, 20 } };
#define Z(v) ((v) * z / PIC)
#define DRAW(a, w2) strokes(g, cx, cy, a, (int)(sizeof a / sizeof a[0]), w2, z, ink)
    switch (h->pic) {
    case PIC_OK: DRAW(check, 9); break;
    case PIC_NEW: DRAW(down, 8); break;
    case PIC_DOWN: DRAW(down, 7); break;
    case PIC_WORK: DRAW(list, 7); break;
    case PIC_LOOK: gfx_ring(g, 2 * cx - Z(5), 2 * cy - Z(5), Z(20), Z(7), ink); DRAW(glass, 8); break;
    case PIC_RESTART: arc(g, cx, cy, Z(28), Z(8), 11, 49, ink); DRAW(head, 8); break;
    case PIC_WAIT: gfx_ring(g, 2 * cx, 2 * cy, Z(36), Z(8), ink); DRAW(hands, 8); break;
    case PIC_PAUSE: DRAW(pause, 11); break;
    case PIC_WARN: case PIC_BAD: DRAW(mark, 10); break;
    case PIC_BACK: DRAW(back, 8); break;
    case PIC_NET: ui_icon(g, UI_ICON_NETWORK, z > 48 ? 32 : 16, cx - (z > 48 ? 16 : 8), cy - (z > 48 ? 16 : 8)); break;
    case PIC_AWAY:                                              /* a cloud, crossed out */
        gfx_circle(g, 2 * cx - Z(13), 2 * cy + Z(5), Z(15), ink); gfx_circle(g, 2 * cx + Z(2), 2 * cy - Z(5), Z(21), ink);
        gfx_circle(g, 2 * cx + Z(17), 2 * cy + Z(6), Z(14), ink);
        ui_fill(g, cx - Z(7), cy + Z(2), Z(16), Z(8), ink);
        strokes(g, cx, cy, away, 1, 15, z, disc);
        strokes(g, cx, cy, away, 1, 6, z, ink);
        break;
    }
}

/* ------------------------------------------------------------ paint */
static void ring(ui_gc *g, struct ui_rect p, int r) { ui_frame_round(g, p.x - 3, p.y - 3, p.w + 6, p.h + 6, r + 3, 2, ui_color_of(UI_C_ACCENT)); }
static void button(ui_gc *g, struct ui_rect p, const char *t, int over, int off, int main)
{
    const struct font *f = body();
    ui_color acc = ui_color_of(UI_C_ACCENT);
    main = main && !off;
    ui_fill_round(g, p.x, p.y, p.w, p.h, 7, main ? acc : ui_color_of(UI_C_RAISED));
    if (over && !off) ui_fill_round(g, p.x, p.y, p.w, p.h, 7, main ? UI_ARGB(40, 255, 255, 255) : gfx_alpha(acc, 60));
    if (!main) ui_frame_round(g, p.x, p.y, p.w, p.h, 7, 1, ui_color_of(UI_C_BORDER));
    ui_text_box(g, f, (struct ui_rect){ p.x + 8, p.y + (p.h - fh(f)) / 2, p.w - 16, fh(f) }, t,
                ui_color_of(main ? UI_C_ACCENT_TEXT : off ? UI_C_TEXT_DISABLED : UI_C_TEXT), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
}
static void bar(ui_gc *g, int x, int y, int w, int h, int permille)
{
    ui_color acc = ui_color_of(UI_C_ACCENT);
    ui_fill_round(g, x, y, w, h, h / 2, gfx_alpha(ui_color_of(UI_C_TEXT), 34));
    if (permille < 0) {                                         /* a piece that goes through */
        int l = w / 4, at = (int)(clock_ms() % 1600 * (uint64_t)(w + l) / 1600) - l, a = at < 0 ? 0 : at, e = at + l > w ? w : at + l;
        if (e - a >= h) ui_fill_round(g, x + a, y, e - a, h, h / 2, acc);
        return;
    }
    int l = (int)((int64_t)w * permille / 1000);
    if (permille > 0) ui_fill_round(g, x, y, l < h ? h : l, h, h / 2, acc);
}
static ui_color tone(int t, ui_color dflt)
{
    return t == TONE_DIM ? ui_color_of(UI_C_TEXT_DIM) : t == TONE_GOOD ? ui_color_of(UI_C_SUCCESS) : t == TONE_WARN ? UI_HEX(ui_cur_theme.dark ? 0xE0A030 : 0x9A6200) :
           t == TONE_BAD ? ui_color_of(UI_C_ERROR) : t == TONE_ACCENT ? ui_color_of(UI_C_LINK) : dflt;
}
static void paint_hero(ui_gc *g, const struct form *f, int i)
{
    const struct row *r = &f->cur->r[i];
    const struct hero *h = r->hero;
    int x = col_x(f), w = col_w(f);
    ui_color dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_color_of(UI_C_ACCENT);
    struct hbox b = hero_box(f, r);
    ui_fill_round(g, x, r->y, w, r->h, RAD + 2, ui_color_of(UI_C_SURFACE));
    ui_gradient(g, x, r->y, w, r->h, gfx_alpha(acc, 52), gfx_alpha(acc, 4));
    gfx_round_corners(g, x, r->y, w, r->h, RAD + 2, ui_color_of(UI_C_WINDOW));
    if (!h) return;
    picture(g, h, x + HPAD, r->y + 24, PIC);
    ui_text_box(g, ui_font(UI_FONT_HEADING), (struct ui_rect){ b.tx, r->y + b.ty, b.tw, b.th }, h->title, ui_color_of(UI_C_TEXT), UI_TEXT_WRAP);
    if (b.sh) ui_text_box(g, body(), (struct ui_rect){ b.tx, r->y + b.ty + b.th + 5, b.tw, b.sh }, h->text, dim, UI_TEXT_WRAP);
    for (int k = 0; k < 2; k++)
        if ((k ? h->b2 : h->b1)[0]) button(g, part_rect(f, r, k), k ? h->b2 : h->b1, over(f) == i && f->hot_part == k, k ? h->off2 : h->off1, !k && !h->plain);
    if (h->bar == BAR_NONE) return;
    int by = r->y + b.by, bw = x + w - HPAD - b.tx;
    bar(g, b.tx, by, bw, 8, h->bar);
    int rw = h->right[0] ? wide(small(), h->right) : 0;
    ui_text_box(g, small(), (struct ui_rect){ b.tx, by + 14, bw - rw - 12, fh(small()) }, h->left, dim, UI_TEXT_ELLIPSIS);
    if (rw) ui_text(g, small(), b.tx + bw - rw, by + 14, h->right, -1, dim);
}
static void paint_row(ui_gc *g, const struct form *f, int i)
{
    const struct row *r = &f->cur->r[i];
    const struct font *n = body(), *s = small();
    int x0 = col_x(f), w = col_w(f), x = x0 + PADX, xr = x0 + w - PADX, cy = r->y + r->h / 2, nh = fh(n);
    ui_color text = ui_color_of(r->off && !r->open ? UI_C_TEXT_DISABLED : UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_color_of(UI_C_ACCENT);
    struct ui_rect p = part_rect(f, r, 0);
    int np = parts(r), focus = f->fr == i && f->fkeys && f->focus && f->fpart < np;
    switch (r->kind) {
    case R_HEAD: ui_text_box(g, ui_font(UI_FONT_BOLD), (struct ui_rect){ x0 + 4, r->y + r->h - fh(ui_font(UI_FONT_BOLD)) - 8, w - 8, 0 }, r->label, text, UI_TEXT_ELLIPSIS); return;
    case R_GAP: return;
    case R_NOTE: ui_text_box(g, s, (struct ui_rect){ x0 + 4, r->y + 8, w - 8, r->h }, r->note, dim, UI_TEXT_WRAP); return;
    case R_HERO: paint_hero(g, f, i); if (focus) ring(g, part_rect(f, r, f->fpart), 7); return;
    case R_CHIPS:
        for (int k = 0; k < r->n; k++) {
            p = part_rect(f, r, k);
            ui_fill_round(g, p.x, p.y, p.w, p.h, p.h / 2, k == r->v ? acc : ui_color_of(UI_C_SURFACE));
            if (over(f) == i && f->hot_part == k && k != r->v) ui_fill_round(g, p.x, p.y, p.w, p.h, p.h / 2, gfx_alpha(acc, 60));
            if (k != r->v) ui_frame_round(g, p.x, p.y, p.w, p.h, p.h / 2, 1, ui_color_of(UI_C_BORDER));
            ui_text(g, n, p.x + 14, p.y + (p.h - nh) / 2, r->opts[k], -1, ui_color_of(k == r->v ? UI_C_ACCENT_TEXT : UI_C_TEXT));
            if (focus && k == r->v) ring(g, p, p.h / 2);
        }
        return;
    }
    /* the card behind it */
    ui_color sf = ui_color_of(UI_C_SURFACE);
    if (!r->card) ui_fill(g, x0, r->y, w, r->h, sf);
    else {
        ui_fill_round(g, x0, r->y, w, r->h, RAD, sf);
        if (r->card == 1) ui_fill(g, x0, r->y + r->h - RAD, w, RAD, sf);
        if (r->card == 2) ui_fill(g, x0, r->y, w, RAD, sf);
    }
    if (!(r->card & 2) && !is_text(r + 1)) ui_fill(g, x, r->y + r->h - 1, w - 2 * PADX, 1, ui_color_of(UI_C_BORDER));
    if (r->id && f->mark == i) ui_fill_round(g, x0 + 5, r->y + 8, 4, r->h - 16, 2, acc);
    if (is_text(r)) {
        int ty = r->y + air_above(f->cur, i);
        x += r->ind;
        if (r->kind == R_SUB) { ui_text(g, s, x, ty, r->label, -1, dim); return; }
        if (r->kind == R_DOT) { gfx_circle(g, 2 * x + 7, 2 * ty + nh, 5, acc); x += 18; }
        ui_text_box(g, n, (struct ui_rect){ x, ty, xr - x, r->h }, r->note, tone(r->tone, text), UI_TEXT_WRAP);
        return;
    }
    if (whole(r) && over(f) == i && !f->hot_part) ui_fill_round(g, x0 + 4, r->y + 3, w - 8, r->h - 6, 8, gfx_alpha(ui_color_of(UI_C_TEXT), 16));
    if (r->icon > 0) { ui_icon(g, r->icon, 32, x, cy - 16); x += 44; }
    if (r->icon < 0) { struct hero o = { .pic = -r->icon }; picture(g, &o, x + 2, cy - 14, 28); x += 44; }
    if (r->kind == R_STATE) {
        ui_text(g, n, x, r->y + 12, r->label, -1, text);
        int vx = x0 + PADX + (w - 2 * PADX) * 2 / 5;
        ui_text_box(g, s, (struct ui_rect){ vx, r->y + 13, xr - vx, r->h }, r->right, tone(r->tone, dim), UI_TEXT_WRAP);
        return;
    }
    if (r->kind == R_PROGRESS) {
        int rw = r->right[0] ? wide(s, r->right) + 14 : 0, by = r->y + 12 + nh + 8;
        ui_text_box(g, n, (struct ui_rect){ x, r->y + 12, xr - x - rw, nh }, r->label, text, UI_TEXT_ELLIPSIS);
        if (rw) ui_text(g, s, xr - rw + 14, r->y + 13, r->right, -1, tone(r->tone, dim));
        bar(g, x, by, xr - x, 8, r->run);
        if (r->note[0]) ui_text_box(g, s, (struct ui_rect){ x, by + 14, xr - x, 200 }, r->note, dim, UI_TEXT_WRAP);
        return;
    }
    /* a name, what is known of it, how far it is */
    int rw = right_w(r), tw = xr - rw - 24 - x, th = r->note[0] ? tall(s, r->note, tw) + 3 : 0, run = r->run != NO_RUN ? 12 : 0;
    int ty = r->y + (r->h - nh - th - run) / 2;
    ui_text_box(g, n, (struct ui_rect){ x, ty, tw, nh }, r->label, text, UI_TEXT_ELLIPSIS);
    if (th) ui_text_box(g, s, (struct ui_rect){ x, ty + nh + 3, tw, th }, r->note, dim, UI_TEXT_WRAP);
    if (run) bar(g, x, ty + nh + th + 8, tw, 4, r->run);
    if (r->open) gfx_chevron(g, xr - 6, cy, 8, r->open == 2 ? 1 : 0, dim);
    if (r->busy[0]) ui_text(g, s, xr - rw, cy - fh(s) / 2, r->busy, -1, ui_color_of(UI_C_LINK));
    else switch (r->kind) {
    case R_SWITCH:
        ui_fill_round(g, p.x, p.y, p.w, p.h, 13, r->v ? (r->off ? gfx_alpha(acc, 110) : acc) : ui_color_of(UI_C_RAISED));
        if (!r->v) ui_frame_round(g, p.x, p.y, p.w, p.h, 13, 1, dim);
        gfx_circle(g, 2 * (r->v ? p.x + p.w - 13 : p.x + 13), 2 * (p.y + 13), 2 * 8, r->v ? ui_color_of(UI_C_ACCENT_TEXT) : dim);
        break;
    case R_CHOICE:
        button(g, p, "", over(f) == i, r->off, 0);
        ui_text_box(g, n, (struct ui_rect){ p.x + 12, p.y + (p.h - nh) / 2, p.w - 42, nh }, r->right, text, UI_TEXT_ELLIPSIS);
        gfx_chevron(g, p.x + p.w - 18, p.y + p.h / 2, 5, 0, dim);
        break;
    case R_BUTTON: button(g, p, r->b1, over(f) == i, r->off, 0); break;
    case R_ITEM: {
        int e = r->open ? xr - 28 : xr;
        for (int k = r->b2[0] ? 1 : 0; k >= 0 && r->b1[0]; k--) { p = rect_of(f, r, k); button(g, p, k ? r->b2 : r->b1, over(f) == i && f->hot_part == k + whole(r), r->off, 0); e = p.x - 14; }
        if (r->right[0]) ui_text(g, s, e - wide(s, r->right), cy - fh(s) / 2, r->right, -1, tone(r->tone, dim));
        break;
    }
    }
    if (focus) {
        p = part_rect(f, r, f->fpart);
        if (whole(r) && !f->fpart) ui_frame_round(g, x0 + 2, r->y + 2, w - 4, r->h - 4, 8, 2, acc);
        else ring(g, p, r->kind == R_SWITCH ? 13 : 7);
    }
}
static int thumb(const struct form *f, int *y, int *h)          /* the scroll bar's piece, in the view; 0: nothing to scroll */
{
    int vh = view_h(f), all = f->cur->height;
    if (all <= vh || vh < 60) return 0;
    *h = vh * vh / all;
    if (*h < 36) *h = 36;
    *y = 4 + (int)((int64_t)(vh - 8 - *h) * scrolled(f) / (all - vh));
    return 1;
}
static void paint(ui_gc *g, struct form *f, int y, int h)
{
    int ty, th;
    ui_fill(g, 0, y, view_w(f), h, ui_color_of(UI_C_WINDOW));
    for (int i = 0; i < f->cur->n; i++)
        if (f->cur->r[i].y - 6 < y + h && f->cur->r[i].y + f->cur->r[i].h + 6 > y) paint_row(g, f, i);
    if (thumb(f, &ty, &th)) ui_fill_round(g, view_w(f) - 11, scrolled(f) + ty, 6, th, 3, gfx_alpha(ui_color_of(UI_C_TEXT_DIM), f->drag ? 230 : 120));
}

/* ------------------------------------------------------------ build */
static int hero_same(const struct hero *a, const struct hero *b)
{
    if (!a || !b) return a == b;
    return a->pic == b->pic && a->icon == b->icon && a->plain == b->plain && a->off1 == b->off1 && a->off2 == b->off2 && a->bar == b->bar &&
           a->secs == b->secs && a->of == b->of && !strcmp(a->left, b->left) && !strcmp(a->right, b->right);
}
static int same(const struct rows *a, const struct rows *b)
{
    if (a->n != b->n || a->height != b->height) return 0;
    for (int i = 0; i < a->n; i++) {
        const struct row *p = &a->r[i], *q = &b->r[i];
        if (p->kind != q->kind || p->id != q->id || p->arg != q->arg || p->icon != q->icon || p->v != q->v || p->n != q->n || p->press != q->press ||
            p->off != q->off || p->open != q->open || p->run != q->run || p->tone != q->tone || !hero_same(p->hero, q->hero) || strcmp(p->label, q->label) ||
            strcmp(p->note, q->note) || strcmp(p->right, q->right) || strcmp(p->b1, q->b1) || strcmp(p->b2, q->b2) || strcmp(p->busy, q->busy))
            return 0;
        if (p->kind == R_CHIPS) for (int k = 0; k < p->n; k++) if (strcmp(p->opts[k], q->opts[k])) return 0;
    }
    return 1;
}
static void inval(struct form *f) { ui_canvas_invalidate(f->cv, 0, 0, -1, -1); }
static void marks(struct form *f)
{
    if (marks_on < 0) marks_on = (int)kcmdline_int("software.marks", 0);
    if (!marks_on || !f->on) return;
    struct ui_rect c = ui_widget_rect(f->cv);
    int sy = scrolled(f);
    klog(KLOG_INFO, "software: marks %s scroll %d of %d", f->name, sy, f->cur->height - view_h(f));
    for (int i = 0; i < f->cur->n; i++)
        for (int k = 0; k < parts(&f->cur->r[i]); k++) {
            struct ui_rect p = part_rect(f, &f->cur->r[i], k);
            if (part_on(&f->cur->r[i], k)) klog(KLOG_INFO, "software: at %s %d.%d.%d %d,%d,%d,%d %d", f->name, f->cur->r[i].id, f->cur->r[i].arg, value(&f->cur->r[i], k), c.x + p.x, c.y + p.y - sy, p.w, p.h, f->cur->r[i].v);
        }
}
static int hit(const struct form *f, int x, int y, int *part)
{
    for (int i = 0; i < f->cur->n; i++) {
        const struct row *r = &f->cur->r[i];
        if (y < r->y || y >= r->y + r->h) continue;
        for (int k = parts(r) - 1; k >= 0; k--) {               /* a button before the row it is on */
            struct ui_rect p = part_rect(f, r, k);
            if (part_on(r, k) && x >= p.x - 3 && x < p.x + p.w + 3 && y >= p.y - 3 && y < p.y + p.h + 3) { *part = k; return i; }
        }
        return -1;
    }
    return -1;
}
static void hover(struct form *f)                               /* what the mouse is over now, also after the rows changed */
{
    int k = 0, i = f->mx < 0 ? -1 : hit(f, f->mx, f->my + scrolled(f), &k);
    if (i == f->hot && k == f->hot_part) return;
    f->hot = i; f->hot_part = k;
    inval(f);
}
static int moves(const struct form *f, int *y, int *h)          /* the rows that move by themselves, 0: none is in view */
{
    int sy = scrolled(f), vh = view_h(f), a = 1 << 30, b = 0;
    for (int i = 0; i < f->cur->n; i++) {
        const struct row *r = &f->cur->r[i];
        const struct hero *p = r->hero;
        int m = r->run == -1 || (p && (p->bar == -1 || p->pic == PIC_LOOK || p->pic == PIC_DOWN || p->pic == PIC_WORK));
        if (!m || r->y > sy + vh || r->y + r->h < sy) continue;
        if (r->y < a) a = r->y;
        if (r->y + r->h > b) b = r->y + r->h;
    }
    *y = a; *h = b - a;
    return b > 0;
}
static void move_timer(void)
{
    int any = 0, y, h;
    ui_window *w = 0;
    for (struct form *f = forms; f; f = f->next) { w = f->w; if (f->on && moves(f, &y, &h)) any = 1; }
    if (any == moving || !w) return;
    moving = any;
    if (any) ui_timer_start(w, T_ANIM, 50, 1);
    else ui_timer_stop(w, T_ANIM);
}
void form_refresh(struct form *f)
{
    if (!f || !f->on || f->held >= 0 || B) return;
    f->nxt->n = 0;
    f->nxt->at = 0;
    B = f;
    f->build();
    B = 0;
    layout(f, f->nxt);
    if (!f->fresh && same(f->cur, f->nxt)) {                    /* the options' own arrays may be new */
        for (int i = 0; i < f->cur->n; i++) if (f->cur->r[i].kind == R_CHOICE) f->cur->r[i].opts = f->nxt->r[i].opts;
        return;
    }
    int sy = scrolled(f), aid = 0, aarg = 0, ay = 0;            /* what is looked at stays in its place when something above it grows */
    for (int i = 0; sy > 0 && i < f->cur->n && !aid; i++) {
        const struct row *r = &f->cur->r[i];
        if (r->id && r->y >= sy) { aid = r->id; aarg = r->arg; ay = r->y; }
    }
    int fid = 0, farg = 0, mid = 0, marg = 0;                   /* the focus and the mark stay with their row */
    if (f->fr >= 0 && f->fr < f->cur->n) { fid = f->cur->r[f->fr].id; farg = f->cur->r[f->fr].arg; }
    if (f->mark >= 0 && f->mark < f->cur->n) { mid = f->cur->r[f->mark].id; marg = f->cur->r[f->mark].arg; }
    struct rows *t = f->cur;
    f->cur = f->nxt;
    f->nxt = t;
    f->fresh = 0;
    f->fr = f->mark = -1;
    for (int i = 0; i < f->cur->n; i++) {
        const struct row *r = &f->cur->r[i];
        if (f->fr < 0 && fid && r->id == fid && r->arg == farg && parts(r)) f->fr = i;
        if (f->mark < 0 && mid && r->id == mid && r->arg == marg) f->mark = i;
    }
    if (f->fr >= 0) f->lost = 0;
    else if (fid) { f->lost = fid; f->lost_arg = farg; }
    for (int i = 0; f->lost && i < f->cur->n; i++) {            /* a button came back: so does the focus */
        const struct row *r = &f->cur->r[i];
        if (r->id == f->lost && r->arg == f->lost_arg && parts(r)) { f->fr = i; f->fpart = f->lost = 0; }
    }
    if (f->fr >= 0 && f->fpart >= parts(&f->cur->r[f->fr])) f->fpart = 0;
    ui_canvas_set_extent(f->cv, view_w(f), f->cur->height);
    for (int i = 0; aid && i < f->cur->n; i++) {
        const struct row *r = &f->cur->r[i];
        if (r->id != aid || r->arg != aarg) continue;
        int to = sy + r->y - ay;
        if (r->y != ay) ui_canvas_scroll_to(f->cv, 0, to < 24 ? 0 : to);        /* less than the margin at the top: all of it */
        break;
    }
    f->hot = -1;
    hover(f);
    inval(f);
    marks(f);
    move_timer();
}

/* ------------------------------------------------------------ what the user does */
static void scroll_to(struct form *f, int y)
{
    int was = scrolled(f);
    ui_canvas_scroll_to(f->cv, 0, y < 0 ? 0 : y);
    if (scrolled(f) != was) { hover(f); marks(f); move_timer(); }
}
static void into_view(struct form *f, int y, int h)
{
    int sy = scrolled(f), vh = view_h(f);
    if (y - 20 < sy) scroll_to(f, y - 20);
    else if (y + h + 20 > sy + vh) scroll_to(f, y + h + 20 - vh > y - 20 ? y - 20 : y + h + 20 - vh);
}
static void act(struct form *f, int i, int v)
{
    struct row *r = &f->cur->r[i];
    int id = r->id, arg = r->arg;
    f->mark = -1;
    klog(KLOG_INFO, "software: press %s %d.%d %d", f->name, id, arg, v);
    if (f->event) f->event(id, arg, v);
    form_refresh(f);
    for (int j = 0; j < f->cur->n; j++) {                       /* a bar it brought, and what it unfolded when nothing of that would be seen */
        r = &f->cur->r[j];
        if (r->id != id || r->arg != arg) continue;
        int e = r->y + r->h, end = e;
        if (r->run != NO_RUN) { into_view(f, r->y, r->h); break; }
        if (r->open != 2 || e + 40 <= scrolled(f) + view_h(f)) break;
        for (int q = j; q + 1 < f->cur->n && !(f->cur->r[q].card & 2) && end < e + 120; q++) end = f->cur->r[q + 1].y + f->cur->r[q + 1].h;
        into_view(f, r->y, end - r->y);
        break;
    }
}
static void press(struct form *f, int i, int k)
{
    struct row *r = &f->cur->r[i];
    if (!part_on(r, k)) return;
    if (r->kind == R_SWITCH) { act(f, i, !r->v); return; }
    if (r->kind != R_CHOICE) { act(f, i, value(r, k)); return; }
    static struct ui_menu_item it[MENU_MAX];
    for (int j = 0; j < r->n; j++) it[j] = (struct ui_menu_item){ .label = r->opts[j], .command = CMD_MENU + j, .flags = j == r->v ? UI_MI_CHECKED : 0 };
    menu.f = f; menu.id = r->id; menu.arg = r->arg; menu.n = r->n;
    struct ui_rect p = part_rect(f, r, 0), c = ui_widget_rect(f->cv);
    ui_popup_menu(f->w, c.x + p.x, c.y + p.y + p.h + 2 - scrolled(f), it, r->n);
}
static int step(struct form *f, int dir)                        /* the next or the previous part; 0 past the end */
{
    struct rows *s = f->cur;
    int i = f->fr, k = f->fpart + dir;
    if (s->n <= 0) return 0;
    if (i < 0) { i = dir > 0 ? 0 : s->n - 1; k = dir > 0 ? 0 : parts(&s->r[i]) - 1; }
    for (;;) {
        const struct row *r = &s->r[i];
        if (r->kind == R_CHIPS) { if (i != f->fr && parts(r)) { k = r->v; break; } }     /* one stop: Left and Right go through it */
        else {
            while (k >= 0 && k < parts(r) && !part_on(r, k)) k += dir;
            if (k >= 0 && k < parts(r)) break;
        }
        i += dir;
        if (i < 0 || i >= s->n) return 0;
        k = dir > 0 ? 0 : parts(&s->r[i]) - 1;
    }
    f->fr = i;
    f->fpart = k < 0 ? 0 : k;
    into_view(f, s->r[i].y, s->r[i].h);
    inval(f);
    return 1;
}
static int step_row(struct form *f, int dir)                    /* the same by whole rows */
{
    struct rows *s = f->cur;
    int i = f->fr < 0 ? (dir > 0 ? 0 : s->n - 1) : f->fr + dir;
    for (; i >= 0 && i < s->n; i += dir) {
        int k = s->r[i].kind == R_CHIPS ? s->r[i].v : 0;
        while (k < parts(&s->r[i]) && !part_on(&s->r[i], k)) k++;
        if (k < 0 || k >= parts(&s->r[i])) continue;
        f->fr = i;
        f->fpart = k;
        into_view(f, s->r[i].y, s->r[i].h);
        inval(f);
        return 1;
    }
    return 0;
}
int form_key(struct form *f, const struct input_key *k)
{
    if (!f || !f->on || !k->down || (k->mods & (MOD_ALT | MOD_CTRL))) return 0;
    int sy = scrolled(f), vh = view_h(f), d;
    struct row *r = f->fr >= 0 && f->fr < f->cur->n ? &f->cur->r[f->fr] : 0;
    switch (k->code) {
    case KEY_TAB: case KEY_DOWN: case KEY_UP: case KEY_LEFT: case KEY_RIGHT: case KEY_PAGEDOWN: case KEY_PAGEUP: case KEY_HOME: case KEY_END:
    case KEY_SPACE: case KEY_ENTER: case KEY_KPENTER: break;
    default: return 0;
    }
    if (!f->fkeys) { f->fkeys = 1; inval(f); if (r && k->code != KEY_SPACE && k->code != KEY_ENTER && k->code != KEY_KPENTER) f->fpart = f->fpart < parts(r) ? f->fpart : 0; }
    switch (k->code) {
    case KEY_TAB: if (step(f, k->mods & MOD_SHIFT ? -1 : 1)) return 1; f->fr = -1; inval(f); return 0;
    case KEY_DOWN: if (!step_row(f, 1)) scroll_to(f, sy + 60); return 1;
    case KEY_UP: if (!step_row(f, -1)) scroll_to(f, sy - 60); return 1;
    case KEY_PAGEDOWN: scroll_to(f, sy + vh - 60); return 1;
    case KEY_PAGEUP: scroll_to(f, sy - vh + 60); return 1;
    case KEY_HOME: scroll_to(f, 0); return 1;
    case KEY_END: scroll_to(f, f->cur->height); return 1;
    case KEY_LEFT: case KEY_RIGHT:
        d = k->code == KEY_LEFT ? -1 : 1;
        if (!r) return 1;
        if (r->kind == R_CHOICE || r->kind == R_CHIPS) { if (parts(r) && r->v + d >= 0 && r->v + d < r->n) { f->fpart = r->kind == R_CHIPS ? r->v + d : 0; act(f, f->fr, r->v + d); } }
        else if (f->fpart + d >= 0 && f->fpart + d < parts(r) && part_on(r, f->fpart + d)) { f->fpart += d; inval(f); }
        return 1;
    default: if (!k->repeat && r && f->fpart < parts(r)) press(f, f->fr, f->fpart); return 1;      /* a key held down presses once */
    }
}
static int on_kb(const struct ui_event *ev)                     /* the keyboard's own small canvas */
{
    struct form *f = ui_widget_user(ev->widget);
    if (!f) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: return 1;
    case UI_EV_KEY: return form_key(f, &ev->key);
    case UI_EV_FOCUS:
        f->focus = 1;
        if (tabbed) { f->fkeys = 1; f->fr = -1; step(f, tabbed); }
        tabbed = 0;
        inval(f);
        return 1;
    case UI_EV_BLUR: f->focus = 0; inval(f); return 1;
    }
    return 0;
}
static int on_view(const struct ui_event *ev)
{
    struct form *f = ui_widget_user(ev->widget);
    int k = 0, i, ty = 0, th = 0, sy;
    if (!f) return 0;
    sy = scrolled(f);
    switch (ev->type) {
    case UI_EV_PAINT: paint(ev->paint.gc, f, ev->paint.y, ev->paint.h); return 1;
    case UI_EV_WHEEL: scroll_to(f, sy - ev->wheel.dy * 56); return 1;
    case UI_EV_MOUSE_LEAVE: f->mx = -1; hover(f); return 1;
    case UI_EV_MOUSE_DOWN:
        ui_widget_focus(f->kb);
        f->fkeys = 0;
        if (ev->mouse.button != INPUT_BTN_LEFT) return 1;
        if (ev->mouse.x >= view_w(f) - 14 && thumb(f, &ty, &th)) {
            int at = ev->mouse.y - sy;
            if (at >= ty && at < ty + th) { f->drag = 1; f->drag_at = at - ty; inval(f); }
            else scroll_to(f, sy + (at < ty ? -view_h(f) : view_h(f)) * 9 / 10);
            return 1;
        }
        i = hit(f, ev->mouse.x, ev->mouse.y, &k);
        if (i >= 0) { f->fr = f->held = i; f->fpart = f->held_part = k; }
        inval(f);
        return 1;
    case UI_EV_MOUSE_MOVE:
        f->mx = ev->mouse.x; f->my = ev->mouse.y - sy;
        if (f->drag) {
            int vh = view_h(f), all = f->cur->height;
            if (thumb(f, &ty, &th) && vh - 8 > th) scroll_to(f, (int)((int64_t)(f->my - f->drag_at - 4) * (all - vh) / (vh - 8 - th)));
            return 1;
        }
        hover(f);
        ui_window_set_cursor(f->w, f->hot >= 0 ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
        return 1;
    case UI_EV_MOUSE_UP: {
        int h = f->held, hp = f->held_part;
        f->held = -1;
        if (f->drag) { f->drag = 0; inval(f); return 1; }
        if (h < 0) return 1;
        i = hit(f, ev->mouse.x, ev->mouse.y, &k);
        if (i == h && k == hp) press(f, i, k);
        return 1;
    }
    }
    return 0;
}

/* ------------------------------------------------------------ a form in a window */
struct form *form_new(ui_window *w, const char *name, void (*build)(void), void (*event)(int, int, int))
{
    struct form *f = kzalloc(sizeof *f);
    if (!f) return 0;
    f->name = name; f->w = w; f->build = build; f->event = event;
    f->cur = &f->b[0]; f->nxt = &f->b[1];
    f->maxw = 800;
    f->fr = f->hot = f->held = f->mark = f->mx = -1;
    f->fresh = 1;
    f->kb = ui_canvas(w, 0, 0, 1, 1, UI_CANVAS_FOCUSABLE, on_kb, f);     /* made first: the form is painted over it */
    f->cv = ui_canvas(w, 0, 0, 100, 100, 0, on_view, f);
    ui_widget_show(f->kb, 0);
    ui_widget_show(f->cv, 0);
    f->next = forms;
    forms = f;
    return f;
}
void form_place(struct form *f, struct ui_rect r)
{
    if (!f) return;
    ui_widget_move(f->kb, r.x + 1, r.y + 1, 1, 1);
    ui_widget_move(f->cv, r.x, r.y, r.w, r.h);
    f->fresh = 1;
    form_refresh(f);
}
void form_show(struct form *f, int on)
{
    if (!f || f->on == !!on) return;
    f->on = !!on;
    if (!on) { f->held = f->hot = f->mx = -1; f->drag = 0; }
    f->fresh = 1;
    form_refresh(f);
    ui_widget_show(f->cv, on);
    ui_widget_show(f->kb, on);
    move_timer();
}
void form_top(struct form *f) { if (f) { f->fr = f->mark = -1; f->lost = 0; scroll_to(f, 0); inval(f); } }
void form_find(struct form *f, int id, int arg)
{
    for (int i = 0; f && i < f->cur->n; i++) {
        struct row *r = &f->cur->r[i];
        if (r->id != id || r->arg != arg) continue;
        f->mark = i;
        into_view(f, r->y - 40, r->h + 80);
        if (parts(r)) { f->fr = i; f->fpart = 0; }
        inval(f);
        return;
    }
}
void form_focus(struct form *f) { if (f) ui_widget_focus(f->kb); }
void form_choose(struct form *f, int id)
{
    if (!f) return;
    f->fr = -1;
    f->fpart = f->fkeys = 0;
    f->lost = id;                                               /* no button there just now: when it comes back */
    f->lost_arg = 0;
    for (int i = 0; id && i < f->cur->n; i++) if (f->cur->r[i].id == id && !f->cur->r[i].arg && parts(&f->cur->r[i])) { f->fr = i; f->lost = 0; break; }
    inval(f);
}
void form_choose_second(struct form *f, int id)
{
    form_choose(f, id);
    if (f && f->fr >= 0 && parts(&f->cur->r[f->fr]) > 1) f->fpart = 1;
}
int form_chosen(const struct form *f, int id) { return f && f->fr >= 0 && f->fr < f->cur->n && f->cur->r[f->fr].id == id ? f->fpart : -1; }
int form_ring(const struct form *f) { return f && f->fr >= 0 && f->fkeys && f->focus; }
void form_max_width(struct form *f, int w) { if (f) { f->maxw = w; f->fresh = 1; form_refresh(f); } }
int form_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_KEY) { tabbed = ev->key.down && ev->key.code == KEY_TAB && !(ev->key.mods & (MOD_CTRL | MOD_ALT)) ? (ev->key.mods & MOD_SHIFT ? -1 : 1) : 0; return 0; }
    if (ev->type == UI_EV_TIMER && ev->timer.id == T_ANIM) {
        int y, h;
        for (struct form *f = forms; f; f = f->next) if (f->on && moves(f, &y, &h)) ui_canvas_invalidate(f->cv, 0, y, view_w(f), h);
        return 1;
    }
    if (ev->type == UI_EV_COMMAND && ev->command.id >= CMD_MENU && ev->command.id < CMD_MENU + MENU_MAX) {
        int k = ev->command.id - CMD_MENU;
        struct form *f = menu.f;
        if (f && k < menu.n) {
            klog(KLOG_INFO, "software: press %s %d.%d %d", f->name, menu.id, menu.arg, k);
            f->mark = -1;
            if (f->event) f->event(menu.id, menu.arg, k);
            form_refresh(f);
        }
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ words */
void sw_size(uint64_t b, char *out, size_t cap)
{
    if (b < 1048576) ksnprintf(out, cap, "%llu KB", (unsigned long long)((b + 1023) / 1024));
    else if (b >= 100 * 1048576ull && b < 1073741824ull) ksnprintf(out, cap, "%llu MB", (unsigned long long)(b / 1048576));
    else if (b < 1073741824ull) ksnprintf(out, cap, "%llu.%llu MB", (unsigned long long)(b / 1048576), (unsigned long long)(b % 1048576 * 10 / 1048576));
    else ksnprintf(out, cap, "%llu.%llu GB", (unsigned long long)(b / 1073741824ull), (unsigned long long)(b % 1073741824ull * 10 / 1073741824ull));
}
void sw_time(int64_t t, char *out, size_t cap)
{
    struct clock_tm tm;
    clock_localtime(t, &tm);
    clock_fmt_time(out, cap, &tm, 0);                           /* 12 or 24 hours, as set */
}
static int day_of(int64_t t, struct clock_tm *tm)               /* 0 today, -1 yesterday, 1 tomorrow, else 99 */
{
    struct clock_tm n, o;
    clock_localtime(t, tm);
    clock_localtime(clock_time(), &n);
    if (tm->year == n.year && tm->yday == n.yday) return 0;
    clock_localtime(clock_time() - 86400, &o);
    if (tm->year == o.year && tm->yday == o.yday) return -1;
    clock_localtime(clock_time() + 86400, &o);
    if (tm->year == o.year && tm->yday == o.yday) return 1;
    return 99;
}
void sw_when(int64_t t, char *out, size_t cap)
{
    struct clock_tm tm;
    char c[24], d[32];
    int k = day_of(t, &tm);
    clock_fmt_time(c, sizeof c, &tm, 0);
    if (k == 99) clock_strftime(d, sizeof d, "%b %e", &tm);
    ksnprintf(out, cap, "%s, %s", k == 0 ? "Today" : k == -1 ? "Yesterday" : k == 1 ? "Tomorrow" : d, c);
}
void sw_when_in(int64_t t, char *out, size_t cap)
{
    struct clock_tm tm;
    char c[24], d[48];
    int k = day_of(t, &tm);
    clock_fmt_time(c, sizeof c, &tm, 0);
    if (k != 99) { ksnprintf(out, cap, "%s at %s", k == 0 ? "today" : k == -1 ? "yesterday" : "tomorrow", c); return; }
    clock_strftime(d, sizeof d, t > clock_time() && t < clock_time() + 6 * 86400 ? "%A" : "%B %e", &tm);
    ksnprintf(out, cap, "on %s", d);
}
const char *sw_bname(char *out, size_t cap, const char *id, int number)
{
    char x[24];                                                 /* its name in the files is not for the screen; it says the point: */
    int point = 0;                                              /* the status knows the installed build's and the newest one's */
    if (number > 0 && id && id[0])
        point = !strcmp(id, sw_st.build) && number == sw_st.number ? UPD_POINT(&sw_st)
              : !strcmp(id, sw_st.latest) && number == sw_st.latest_number ? UPD_LPOINT(&sw_st) : 0;
    if (number > 0) ksnprintf(out, cap, "Build %s", build_num(x, sizeof x, number, point));
    else strlcpy(out, "a build without a number", cap);
    return out;
}
void sw_join(const char *v, char *out, size_t cap)
{
    size_t k = 0;
    out[0] = 0;
    for (const char *p = v; p && *p; ) {
        const char *e = strchr(p, '\x1f');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        const char *with = !k ? "" : e && e[1] ? ", " : " and ";
        if (k + l + 6 >= cap) { strlcpy(out + k, " and more", cap - k); return; }
        ksnprintf(out + k, cap - k, "%s%.*s", with, (int)l, p);
        k += strlen(with);
        if (k && !strncmp(p, "The ", 4)) out[k] = 't';
        k += l;
        p = e ? e + 1 : 0;
    }
}
const char *sw_cap(char *s) { if (s[0] >= 'a' && s[0] <= 'z') s[0] = (char)(s[0] - 32); return s; }

/* the release's own notes (/var/lib/dvpkg/notes/<build>.txt, the engine keeps them), else what the status has of the build
 * on offer, else the history's short ones.  "Merge <branch> (<commit>): a; b" is a list of commit titles */
char *sw_notes(const char *build, int *n)
{
    char p[96], *raw = 0;
    void *d = 0;
    size_t len = 0;
    *n = 0;
    if (!build || !*build || strchr(build, '/')) return 0;
    ksnprintf(p, sizeof p, "/var/lib/dvpkg/notes/%s.txt", build);
    if (!vfs_read_all(p, &d, &len, 256 * 1024) && len) raw = d;
    else {
        kmfree(d);
        if (!strcmp(build, sw_st.latest) && sw_st.notes[0]) raw = kstrdup(sw_st.notes);
        else {
            struct sw_hist *h = kmalloc(SWH_KEEP * sizeof *h);
            int k = h ? sw_hist_load(h, SWH_KEEP) : 0;
            for (int i = 0; i < k && !raw; i++) if (!strcmp(h[i].to, build) && h[i].kind == 'u' && h[i].notes[0]) raw = kstrdup(h[i].notes);
            kmfree(h);
            for (char *q = raw; q && *q; q++) if (*q == '\x1f') *q = '\n';
        }
    }
    if (!raw) return 0;
    char *out = kmalloc(2 * strlen(raw) + 2), *o = out;
    for (char *l = raw; out && *l; ) {
        char *e = strchr(l, '\n'), *c;
        if (e) *e = 0;
        int merge = !strncmp(l, "Merge ", 6) && (c = strstr(l, "): ")) != 0;
        if (merge) l = c + 3;
        while (*l) {
            char *z = merge ? strstr(l, "; ") : 0;
            if (z) *z = 0;
            while (*l == ' ' || *l == '-' || *l == '*') l++;
            size_t k = strlen(l);
            while (k && (l[k - 1] == ' ' || l[k - 1] == '\r')) k--;
            if (k) { memcpy(o, l, k); o[0] = *sw_cap(o); o += k; *o++ = '\n'; (*n)++; }
            l = z ? z + 2 : l + strlen(l);
        }
        l = e ? e + 1 : l;
    }
    if (out) { if (o > out) o--; *o = 0; }
    kmfree(raw);
    if (out && !*n) { kmfree(out); return 0; }
    return out;
}
