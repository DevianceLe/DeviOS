/* layout.c -- turns a styled document into a display list.  Block
 * formatting with margin collapsing, inline formatting with line breaking
 * (at spaces, and inside words too long for a line), floats, list markers,
 * pre, br, inline images and inline-blocks, simple form controls, and
 * tables with auto column widths (colspan, rowspan).  Items carry page
 * coordinates; link rectangles come from the first fragment of each link.
 * Portable. */
#include "browser.h"
#include "ui.h"

#define MAX_DEPTH   100
#define MAX_FLOATS  48
#define MAX_ITEMS   (1 << 21)
#define MAX_LINKS   30000
#define MAX_COLS    64

/* -------------------------------------------------------------- helpers */
struct flt { int x, y, w, h; int right; };
struct bfc { struct flt f[MAX_FLOATS]; int n; };
struct mrg { int pos, neg; };

enum { I_TEXT, I_ATOM, I_IMG, I_BR, I_SPACE, I_FLOAT };
struct it {
    uint8_t kind, ws;
    int16_t link;
    const struct br_style *st;
    uint32_t bg;
    const char *s;
    int n;
    int w, h;                 /* atoms, images; I_SPACE: w */
    int from, to;             /* atoms: their items, laid out at (0,0) */
    struct br_node *node;
    struct br_img *img;
};

struct ifc { struct it *v; int n, cap; int space; int oom; };

struct icache { const struct br_node *n; int mn, mx; };
#define ICACHE 8192

struct lctx {
    struct br_layout *l;
    struct br_doc *d;
    struct br_img **imgs;
    struct br_arena *a;
    int vw, depth;
    int link;
    uint32_t ibg;
    int *wait[MAX_DEPTH * 2 + 16];
    int nwait, wbase;
    const struct br_node *mk;         /* list item whose marker is pending */
    int mk_x;
    const struct br_node *last_li;    /* counter cache */
    int last_num;
    struct icache *ic;
    int table_w;                      /* the last table's border-box width */
    const struct br_node *canvas_el;  /* the element whose background is the canvas */
};

static int add_item(struct lctx *c, int kind)
{
    struct br_layout *l = c->l;
    if (l->nitems >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 512;
        if (nc > MAX_ITEMS) { l->oom = 1; return -1; }
        struct br_item *n = krealloc(l->items, sizeof *n * (size_t)nc);
        if (!n) { l->oom = 1; return -1; }
        l->items = n;
        l->cap = nc;
    }
    struct br_item *it = &l->items[l->nitems];
    memset(it, 0, sizeof *it);
    it->kind = (uint8_t)kind;
    it->link = -1;
    return l->nitems++;
}

static int add_rect(struct lctx *c, int x, int y, int w, int h, uint32_t color)
{
    if (!(color >> 24) || w <= 0 || h <= 0) return -1;
    int i = add_item(c, BR_IT_RECT);
    if (i < 0) return -1;
    struct br_item *it = &c->l->items[i];
    it->x = x; it->y = y; it->w = w; it->h = h;
    it->color = color;
    return i;
}

static void shift_items(struct lctx *c, int from, int to, int dx, int dy)
{
    for (int i = from; i < to && i < c->l->nitems; i++) {
        c->l->items[i].x += dx;
        c->l->items[i].y += dy;
    }
}

static int add_link(struct lctx *c, const char *href)
{
    struct br_layout *l = c->l;
    if (l->nlinks >= MAX_LINKS) return -1;
    if (l->nlinks >= l->lcap) {
        int nc = l->lcap ? l->lcap * 2 : 64;
        struct br_link *n = krealloc(l->links, sizeof *n * (size_t)nc);
        if (!n) return -1;
        l->links = n;
        l->lcap = nc;
    }
    char *abs = kmalloc(BR_URL_MAX);
    if (!abs) return -1;
    const char *h = href;
    if (br_url_resolve(c->d->base, href, abs, BR_URL_MAX) == 0) h = abs;
    struct br_link *k = &l->links[l->nlinks];
    memset(k, 0, sizeof *k);
    k->href = br_strdup(c->a, h);
    k->y = -(1 << 30);             /* during layout: the y of its last text fragment */
    kmfree(abs);
    if (!k->href) return -1;
    return l->nlinks++;
}

static void link_text(struct lctx *c, int link, const char *s, int n)
{
    if (link < 0) return;
    struct br_link *k = &c->l->links[link];
    size_t have = strlen(k->text);
    if (have >= sizeof k->text - 1) return;
    size_t room = sizeof k->text - 1 - have;
    size_t m = (size_t)n < room ? (size_t)n : room;
    /* never cut a UTF-8 sequence */
    while (m && m < (size_t)n && ((uint8_t)s[m] & 0xC0) == 0x80) m--;
    for (size_t i = 0; i < m; i++) {
        char ch = s[i];
        if (ch == '"' ) ch = '\'';
        if ((uint8_t)ch < ' ') ch = ' ';
        k->text[have + i] = ch;
    }
    k->text[have + m] = 0;
}

static int lenv(const struct br_len *m, int cw)
{
    if (m->u == LU_PCT) return (int)((long)m->v * cw / 10000);
    if (m->u == LU_AUTO) return 0;
    return m->v;
}

static void madd(struct mrg *p, int m)
{
    if (m > p->pos) p->pos = m;
    if (m < p->neg) p->neg = m;
}

static int resolve(struct lctx *c, int y, struct mrg *p)
{
    y += p->pos + p->neg;
    p->pos = p->neg = 0;
    for (int i = c->wbase; i < c->nwait; i++) *c->wait[i] = y;
    c->nwait = c->wbase;
    return y;
}

static void unwait(struct lctx *c, int *top)
{
    if (c->nwait > c->wbase && c->wait[c->nwait - 1] == top) c->nwait--;
}

const struct font *br_font(const struct br_style *s)
{
    int fam = s->family == FF_MONO ? UI_FAMILY_MONO : s->family == FF_SERIF ? UI_FAMILY_SERIF : UI_FAMILY_SANS;
    int px = s->font_px;
    if (s->family == FF_MONO && px == 16) px = 13;     /* monospace's smaller default, like browsers */
    return ui_font_find(fam, px * 136 / 100, s->weight >= 600, s->italic);
}

static int vis(const struct br_style *s) { return !s->visibility_hidden; }

/* ------------------------------------------------------------- floats */
static void range(const struct bfc *b, int y, int h, int x0, int x1, int *l, int *r)
{
    *l = x0;
    *r = x1;
    if (!b) return;
    if (h < 1) h = 1;
    for (int i = 0; i < b->n; i++) {
        const struct flt *f = &b->f[i];
        if (f->y >= y + h || f->y + f->h <= y) continue;
        if (f->right) { if (f->x < *r) *r = f->x; }
        else if (f->x + f->w > *l) *l = f->x + f->w;
    }
}

/* the lowest bottom among floats overlapping [y, y+h) in x0..x1, or -1 */
static int next_float_bottom(const struct bfc *b, int y, int h)
{
    int best = -1;
    for (int i = 0; b && i < b->n; i++) {
        const struct flt *f = &b->f[i];
        if (f->y >= y + h || f->y + f->h <= y) continue;
        int bot = f->y + f->h;
        if (best < 0 || bot < best) best = bot;
    }
    return best;
}

static int floats_bottom(const struct bfc *b, int side)   /* side 1 left, 2 right, 3 both */
{
    int m = 0;
    for (int i = 0; b && i < b->n; i++) {
        const struct flt *f = &b->f[i];
        if (((side & 1) && !f->right) || ((side & 2) && f->right)) m = KMAX(m, f->y + f->h);
    }
    return m;
}

/* ------------------------------------------------------------ images */
static struct br_img *find_img(struct lctx *c, struct br_node *e)
{
    const char *src = br_attr(e, "src");
    if (!src || !*src) {
        const char *ss = br_attr(e, "srcset");
        if (!ss || !*ss) return 0;
        src = ss;          /* first candidate: cut at the space below */
    }
    char *abs = kmalloc(BR_URL_MAX);
    if (!abs) return 0;
    char tmp[BR_URL_MAX];
    size_t n = 0;
    while (src[n] && src[n] != ' ' && n + 1 < sizeof tmp) { tmp[n] = src[n]; n++; }
    tmp[n] = 0;
    if (br_url_resolve(c->d->base, tmp, abs, BR_URL_MAX)) { kmfree(abs); return 0; }
    struct br_img *im;
    for (im = *c->imgs; im; im = im->next)
        if (!strcmp(im->url, abs)) { kmfree(abs); return im; }
    im = kzalloc(sizeof *im);
    if (!im) { kmfree(abs); return 0; }
    im->url = kstrdup(abs);
    kmfree(abs);
    if (!im->url) { kmfree(im); return 0; }
    const char *alt = br_attr(e, "alt");
    if (alt && *alt) im->alt = kstrdup(alt);
    int pct;
    const char *w = br_attr(e, "width"), *h = br_attr(e, "height");
    if (w) im->want_w = (int)kstrtol(w, 0, 10);
    if (h) im->want_h = (int)kstrtol(h, 0, 10);
    (void)pct;
    /* append (keeps document order for loading) */
    struct br_img **t = c->imgs;
    while (*t) t = &(*t)->next;
    *t = im;
    return im;
}

/* the size an image is shown at (content box) */
static void img_size(const struct br_style *s, const struct br_img *im, int cw, int *w, int *h)
{
    int nw = 0, nh = 0;
    if (im && im->state == 2) { nw = im->img.w; nh = im->img.h; }
    int cssw = s->width.u == LU_PX ? s->width.v : s->width.u == LU_PCT && cw > 0 ? lenv(&s->width, cw) : -1;
    int cssh = s->height.u == LU_PX ? s->height.v : -1;
    if (s->box_border) {
        if (cssw >= 0) cssw = KMAX(0, cssw - s->bw[1] - s->bw[3] - lenv(&s->pad[1], cw) - lenv(&s->pad[3], cw));
        if (cssh >= 0) cssh = KMAX(0, cssh - s->bw[0] - s->bw[2] - lenv(&s->pad[0], cw) - lenv(&s->pad[2], cw));
    }
    if (cssw >= 0 && cssh >= 0) { *w = cssw; *h = cssh; }
    else if (cssw >= 0) { *w = cssw; *h = nw ? (int)((long)cssw * nh / nw) : (im && im->want_h ? im->want_h : 0); }
    else if (cssh >= 0) { *h = cssh; *w = nh ? (int)((long)cssh * nw / nh) : (im && im->want_w ? im->want_w : 0); }
    else if (nw) { *w = nw; *h = nh; }
    else { *w = 0; *h = 0; }
    int mx = s->max_w.u == LU_PX ? s->max_w.v : s->max_w.u == LU_PCT && cw > 0 ? lenv(&s->max_w, cw) : -1;
    if (mx >= 0 && *w > mx) {
        if (*w) *h = (int)((long)*h * mx / *w);
        *w = mx;
    }
    if (*w > 16384) *w = 16384;
    if (*h > 16384) *h = 16384;
}

/* ------------------------------------------------------- classification */
static int block_level_disp(int d)
{
    return d == D_BLOCK || d == D_LIST_ITEM || d == D_TABLE || d == D_FLEX || d == D_TABLE_ROW_GROUP ||
           d == D_TABLE_ROW || d == D_TABLE_CELL || d == D_TABLE_CAPTION;
}

static int replaced(const struct br_node *e)
{
    return e->tag == T_IMG || e->tag == T_INPUT || e->tag == T_SELECT || e->tag == T_TEXTAREA;
}

/* an inline element with a block-level element inside */
static int has_block_inside(const struct br_node *e, int depth)
{
    if (depth > 8) return 0;
    for (const struct br_node *n = e->first; n; n = n->next) {
        if (n->type != BR_ELEM || !n->style) continue;
        const struct br_style *s = n->style;
        if (s->display == D_NONE || s->pos_abs || s->flt) continue;
        if (block_level_disp(s->display)) return 1;
        if (s->display == D_INLINE && !replaced(n) && has_block_inside(n, depth + 1)) return 1;
    }
    return 0;
}

static int is_block_level(const struct br_node *n)
{
    if (n->type != BR_ELEM || !n->style) return 0;
    const struct br_style *s = n->style;
    if (s->display == D_NONE || s->pos_abs || s->flt) return 0;
    if (block_level_disp(s->display)) return 1;
    return s->display == D_INLINE && !replaced(n) && n->first && has_block_inside(n, 0);
}

/* --------------------------------------------------- intrinsic widths */
static void intrinsic(struct lctx *c, struct br_node *e, int *mn, int *mx);

static int space_w(const struct font *f) { int w = ui_text_width(f, " ", 1); return w > 0 ? w : 4; }

static int hext(const struct br_style *s)
{
    int e = s->bw[1] + s->bw[3];
    if (s->pad[1].u == LU_PX) e += s->pad[1].v;
    if (s->pad[3].u == LU_PX) e += s->pad[3].v;
    if (s->margin[1].u == LU_PX) e += s->margin[1].v;
    if (s->margin[3].u == LU_PX) e += s->margin[3].v;
    return e;
}

struct iacc { int line, mn, mx; };

static void intr_text(const struct br_node *t, struct iacc *a)
{
    const struct br_style *s = t->style;
    if (!s) return;
    const struct font *f = br_font(s);
    int sw = space_w(f);
    const char *p = t->text;
    int n = t->len, i = 0;
    int pre = s->white_space == WS_PRE || s->white_space == WS_PRE_WRAP;
    int nowrap = s->white_space == WS_NOWRAP || s->white_space == WS_PRE;
    int word = 0;
    while (i < n) {
        if (pre && p[i] == '\n') { a->mx = KMAX(a->mx, a->line); a->mn = KMAX(a->mn, word); a->line = 0; word = 0; i++; continue; }
        if (k_isspace((unsigned char)p[i])) {
            int j = i;
            while (j < n && k_isspace((unsigned char)p[j]) && !(pre && p[j] == '\n')) j++;
            a->line += pre ? sw * (j - i) : sw;
            if (!nowrap) { a->mn = KMAX(a->mn, word); word = 0; }
            else word += sw;
            i = j;
            continue;
        }
        int j = i;
        while (j < n && !k_isspace((unsigned char)p[j])) j++;
        int w = ui_text_width(f, p + i, j - i);
        a->line += w;
        word += w;
        i = j;
    }
    a->mn = KMAX(a->mn, word);
}

static void intr_children(struct lctx *c, struct br_node *e, struct iacc *a, int depth)
{
    for (struct br_node *n = e->first; n; n = n->next) {
        if (n->type == BR_TEXT) { intr_text(n, a); continue; }
        const struct br_style *s = n->style;
        if (!s || s->display == D_NONE || s->pos_abs) continue;
        if (n->tag == T_BR) { a->mx = KMAX(a->mx, a->line); a->line = 0; continue; }
        if (block_level_disp(s->display) || s->flt || replaced(n) || s->display == D_INLINE_BLOCK ||
            depth > 30 || (s->display == D_INLINE && is_block_level(n))) {
            int m1, m2;
            intrinsic(c, n, &m1, &m2);
            a->mn = KMAX(a->mn, m1);
            if (block_level_disp(s->display) || s->flt) {
                a->mx = KMAX(a->mx, a->line);
                a->line = 0;
                a->mx = KMAX(a->mx, m2);
            } else a->line += m2;
            continue;
        }
        /* inline: its content joins the line */
        int ex = hext(s);
        a->line += ex;
        intr_children(c, n, a, depth + 1);
    }
}

struct grid;
static struct grid *table_grid(struct lctx *c, struct br_node *t);
static void grid_free(struct grid *g);
static void grid_intrinsic(struct grid *g, int *mn, int *mx);

static void intrinsic(struct lctx *c, struct br_node *e, int *mn, int *mx)
{
    *mn = *mx = 0;
    const struct br_style *s = e->style;
    if (!s || s->display == D_NONE || s->pos_abs) return;
    unsigned h = 0;
    if (c->ic) {
        h = (unsigned)(((uintptr_t)e >> 4) * 2654435761u) & (ICACHE - 1);
        for (unsigned k = 0; k < 8; k++) {
            struct icache *ce = &c->ic[(h + k) & (ICACHE - 1)];
            if (ce->n == e) { *mn = ce->mn; *mx = ce->mx; return; }
            if (!ce->n) break;
        }
    }
    int ex = hext(s);
    if (s->width.u == LU_PX && !replaced(e)) {
        int w = s->width.v;
        if (s->box_border) w -= s->bw[1] + s->bw[3] + (s->pad[1].u == LU_PX ? s->pad[1].v : 0) + (s->pad[3].u == LU_PX ? s->pad[3].v : 0);
        *mn = *mx = KMAX(w, 0) + ex;
    } else if (e->tag == T_IMG) {
        int w, hh;
        struct br_img *im = find_img(c, e);
        img_size(s, im, 0, &w, &hh);
        if (!w && im && im->state == 3 && im->alt) w = ui_text_width(br_font(s), im->alt, -1) + 8;
        *mn = *mx = w + ex;
    } else if (e->tag == T_INPUT || e->tag == T_SELECT || e->tag == T_TEXTAREA) {
        int w = s->width.u == LU_PX ? s->width.v : 150;
        *mn = *mx = w + ex;
    } else if (s->display == D_TABLE) {
        struct grid *g = table_grid(c, e);
        if (g) { grid_intrinsic(g, mn, mx); grid_free(g); }
        *mn += ex;
        *mx += ex;
    } else {
        struct iacc a = { 0, 0, 0 };
        if (c->depth < MAX_DEPTH) {
            c->depth++;
            intr_children(c, e, &a, 0);
            c->depth--;
        }
        a.mx = KMAX(a.mx, a.line);
        int cw = s->min_w.u == LU_PX ? s->min_w.v : 0;
        *mn = KMAX(a.mn, cw) + ex;
        *mx = KMAX(a.mx, cw) + ex;
        if (s->max_w.u == LU_PX && *mx > s->max_w.v + ex) *mx = KMAX(*mn, s->max_w.v + ex);
    }
    if (*mx < *mn) *mx = *mn;
    if (c->ic) {
        for (unsigned k = 0; k < 8; k++) {
            struct icache *ce = &c->ic[(h + k) & (ICACHE - 1)];
            if (!ce->n) { ce->n = e; ce->mn = *mn; ce->mx = *mx; break; }
        }
    }
}

/* ---------------------------------------------------------- the blocks */
#define F_ROOT  1         /* establishes a block formatting context */
#define F_WIDTH 2         /* fw is the border-box width to use */

struct bout { int x, top, h, w; int bgi, bdi; };

static void children(struct lctx *c, struct br_node *e, int x, int *yp, int w, struct mrg *p, struct bfc *bf);
static void inline_run(struct lctx *c, struct br_node *first, struct br_node *end, int x, int *yp, int w,
                       struct mrg *p, struct bfc *bf, const struct br_style *bs);
static void table(struct lctx *c, struct br_node *e, int x, int *yp, int cw, struct mrg *p, struct bfc *bf, int oof);
static void block(struct lctx *c, struct br_node *e, int x, int *yp, int cw, struct mrg *p, struct bfc *bf,
                  int flags, int fw, struct bout *o);

static void add_box(struct lctx *c, const struct br_node *e, int x, int y, int w)
{
    int i = add_item(c, BR_IT_BOX);
    if (i < 0) return;
    struct br_item *it = &c->l->items[i];
    it->x = x; it->y = y; it->w = w;
    it->text = e->name ? e->name : "?";
    it->len = (int)strlen(it->text);
    it->asc = c->depth;
}

static void borders(struct lctx *c, const struct br_style *s, int x, int y, int w, int h, struct bout *o)
{
    o->bdi = -1;
    if (!vis(s)) return;
    static const int order[4] = { 0, 2, 3, 1 };   /* top, bottom, left, right */
    for (int k = 0; k < 4; k++) {
        int side = order[k];
        int bw = s->bw[side];
        if (!bw || s->bstyle[side] == BS_NONE) continue;
        int i;
        switch (side) {
        case 0: i = add_rect(c, x, y, w, bw, s->bcolor[0]); break;
        case 2: i = add_rect(c, x, y + h - bw, w, bw, s->bcolor[2]); break;
        case 3: i = add_rect(c, x, y, bw, h, s->bcolor[3]); break;
        default: i = add_rect(c, x + w - bw, y, bw, h, s->bcolor[1]); break;
        }
        if (i >= 0) {
            c->l->items[i].deco = (uint8_t)(side + 1);          /* which side, for later patching */
            if (o->bdi < 0) o->bdi = i;
        }
    }
}

/* stretch a box's background and border items to a new height */
static void patch_height(struct lctx *c, struct bout *o, int top, int h)
{
    if (o->bgi >= 0) { c->l->items[o->bgi].y = top; c->l->items[o->bgi].h = h; }
    if (o->bdi >= 0) {
        for (int i = o->bdi; i < o->bdi + 4 && i < c->l->nitems; i++) {
            struct br_item *it = &c->l->items[i];
            if (it->kind != BR_IT_RECT || !it->deco) break;
            int side = it->deco - 1;
            if (side == 0) it->y = top;
            else if (side == 2) it->y = top + h - it->h;
            else { it->y = top; it->h = h; }
        }
    }
    o->top = top;
    o->h = h;
}

static void set_marker(struct lctx *c, struct br_node *e, int content_x)
{
    if (e->style->list_style == LS_NONE) return;
    c->mk = e;
    c->mk_x = content_x;
}

static int li_number(struct lctx *c, const struct br_node *li)
{
    const char *v = br_attr(li, "value");
    if (v) return (int)kstrtol(v, 0, 10);
    const struct br_node *p = li->prev;
    while (p && !(p->type == BR_ELEM && p->tag == T_LI)) p = p->prev;
    int num;
    if (!p) {
        num = 1;
        if (li->parent && li->parent->tag == T_OL) {
            const char *st = br_attr(li->parent, "start");
            if (st) num = (int)kstrtol(st, 0, 10);
        }
    } else if (p == c->last_li) num = c->last_num + 1;
    else num = li_number(c, p) + 1;
    c->last_li = li;
    c->last_num = num;
    return num;
}

static void roman(int n, char *out, int upper)
{
    static const int val[] = { 1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1 };
    static const char *const sym[] = { "m", "cm", "d", "cd", "c", "xc", "l", "xl", "x", "ix", "v", "iv", "i" };
    int k = 0;
    if (n <= 0 || n >= 4000) { ksnprintf(out, 16, "%d", n); return; }
    for (int i = 0; i < 13; i++)
        while (n >= val[i] && k < 14) {
            for (const char *s = sym[i]; *s && k < 14; s++) out[k++] = upper ? (char)k_toupper(*s) : *s;
            n -= val[i];
        }
    out[k] = 0;
}

/* the marker of c->mk, for a line whose top is y and baseline at y + base */
static void emit_marker(struct lctx *c, int y, int base)
{
    const struct br_node *li = c->mk;
    c->mk = 0;
    if (!li) return;
    const struct br_style *s = li->style;
    if (!vis(s)) return;
    const struct font *f = br_font(s);
    int asc = ui_font_ascent(f);
    if (s->list_style == LS_DISC || s->list_style == LS_CIRCLE || s->list_style == LS_SQUARE) {
        int d = KMAX(4, s->font_px * 34 / 100);
        int i = add_item(c, BR_IT_BULLET);
        if (i < 0) return;
        struct br_item *it = &c->l->items[i];
        it->deco = s->list_style;
        it->w = it->h = d;
        it->x = c->mk_x - d - KMAX(6, s->font_px / 2);
        it->y = y + base - s->font_px * 30 / 100 - d / 2;
        it->color = s->color;
        return;
    }
    char buf[24];
    int n = li_number(c, li);
    if (s->list_style == LS_DECIMAL) ksnprintf(buf, sizeof buf, "%d.", n);
    else if (s->list_style == LS_LOWER_ALPHA || s->list_style == LS_UPPER_ALPHA) {
        char t[8];
        int k = 0, v = n;
        if (v < 1) v = 1;
        while (v > 0 && k < 7) { t[k++] = (char)((s->list_style == LS_LOWER_ALPHA ? 'a' : 'A') + (v - 1) % 26); v = (v - 1) / 26; }
        int j = 0;
        while (k) buf[j++] = t[--k];
        buf[j++] = '.';
        buf[j] = 0;
    } else {
        roman(n, buf, s->list_style == LS_UPPER_ROMAN);
        strlcat(buf, ".", sizeof buf);
    }
    int i = add_item(c, BR_IT_TEXT);
    if (i < 0) return;
    struct br_item *it = &c->l->items[i];
    it->text = br_strdup(c->a, buf);
    it->len = (int)strlen(buf);
    it->font = f;
    it->asc = asc;
    it->w = ui_text_width(f, buf, it->len);
    it->h = ui_font_height(f);
    it->x = c->mk_x - it->w - KMAX(6, s->font_px / 2);
    it->y = y + base - asc;
    it->color = s->color;
    if (!it->text) it->len = 0;
}

/* lay out an out-of-flow box (float, inline-block, cell) at (0, 0) */
static void out_of_flow(struct lctx *c, struct br_node *e, int cw, int fw, struct bout *o)
{
    int wb = c->wbase;
    const struct br_node *mk = c->mk;
    c->wbase = c->nwait;
    c->mk = 0;
    struct mrg m = { 0, 0 };
    int y = 0;
    if (e->style->display == D_TABLE) {
        table(c, e, 0, &y, cw, &m, 0, 1);
        o->x = 0; o->top = 0; o->h = y; o->w = c->table_w;
        o->bgi = o->bdi = -1;
    } else {
        block(c, e, 0, &y, cw, &m, 0, F_ROOT | F_WIDTH, fw, o);
    }
    c->nwait = c->wbase;
    c->wbase = wb;
    c->mk = mk;
}

/* the border-box width a shrink-to-fit box takes in cw */
static int shrink_width(struct lctx *c, struct br_node *e, int cw)
{
    const struct br_style *s = e->style;
    int ml = s->margin[3].u == LU_AUTO ? 0 : lenv(&s->margin[3], cw);
    int mr = s->margin[1].u == LU_AUTO ? 0 : lenv(&s->margin[1], cw);
    int ext = s->bw[1] + s->bw[3] + lenv(&s->pad[1], cw) + lenv(&s->pad[3], cw);
    if (s->width.u != LU_AUTO) {
        int w = lenv(&s->width, cw);
        if (!s->box_border) w += ext;
        return KMAX(w, ext);
    }
    int mn, mx;
    intrinsic(c, e, &mn, &mx);
    /* intrinsic includes px margins: take them off again */
    int pm = (s->margin[1].u == LU_PX ? s->margin[1].v : 0) + (s->margin[3].u == LU_PX ? s->margin[3].v : 0);
    mn -= pm;
    mx -= pm;
    int avail = cw - ml - mr;
    int w = KMIN(KMAX(mn, avail), mx);
    if (s->max_w.u != LU_AUTO) w = KMIN(w, lenv(&s->max_w, cw) + (s->box_border ? 0 : ext));
    return KMAX(w, ext);
}

static void place_float(struct lctx *c, struct br_node *e, int x0, int w0, int y, struct bfc *bf)
{
    const struct br_style *s = e->style;
    int fw = shrink_width(c, e, w0);
    int ml = lenv(&s->margin[3], w0), mr = lenv(&s->margin[1], w0);
    int mt = lenv(&s->margin[0], w0), mb = lenv(&s->margin[2], w0);
    int from = c->l->nitems;
    struct bout o;
    out_of_flow(c, e, w0, fw, &o);
    int to = c->l->nitems;
    int tw = (o.w ? o.w : fw) + ml + mr, th = o.h + mt + mb;
    int fx = x0;
    for (int guard = 0; guard < 64; guard++) {
        int l, r;
        range(bf, y, th, x0, x0 + w0, &l, &r);
        if (r - l >= tw || (l == x0 && r == x0 + w0)) {
            fx = s->flt == FL_RIGHT ? r - tw : l;
            break;
        }
        int nb = next_float_bottom(bf, y, th);
        if (nb < 0 || nb <= y) { fx = s->flt == FL_RIGHT ? r - tw : l; break; }
        y = nb;
    }
    shift_items(c, from, to, fx + ml, y + mt);
    if (bf && bf->n < MAX_FLOATS) {
        struct flt *f = &bf->f[bf->n++];
        f->x = fx; f->y = y; f->w = tw; f->h = th;
        f->right = s->flt == FL_RIGHT;
    }
}

/* ---------------------------------------------------- inline collection */
static void ipush(struct ifc *f, const struct it *v)
{
    if (f->oom) return;
    if (f->n >= f->cap) {
        int nc = f->cap ? f->cap * 2 : 32;
        struct it *n = krealloc(f->v, sizeof *n * (size_t)nc);
        if (!n) { f->oom = 1; return; }
        f->v = n;
        f->cap = nc;
    }
    f->v[f->n++] = *v;
}

/* whitespace processing of a text node into the arena */
static void collect_text(struct lctx *c, struct ifc *f, struct br_node *t, int first_in_pre)
{
    const struct br_style *s = t->style;
    if (!s || !t->len) return;
    int ws = s->white_space;
    int pre = ws == WS_PRE || ws == WS_PRE_WRAP;
    const char *p = t->text;
    int n = t->len, k = 0, col = 0;
    size_t cap = (size_t)n + 1;
    if (pre && memchr(p, '\t', (size_t)n)) cap = (size_t)n * 8 + 1;
    char *buf = br_alloc(c->a, cap);
    if (!buf) return;
    int i = 0;
    if (pre && first_in_pre && n && p[0] == '\n') i = 1;
    struct it v;
    memset(&v, 0, sizeof v);
    v.kind = I_TEXT;
    v.ws = (uint8_t)ws;
    v.link = (int16_t)c->link;
    v.st = s;
    v.bg = c->ibg;
    int start = 0;
    for (; i < n; i++) {
        unsigned char ch = (unsigned char)p[i];
        if (ch == 0xC2 && i + 1 < n && (unsigned char)p[i + 1] == 0xAD) { i++; continue; }   /* soft hyphen */
        if (pre) {
            if (ch == '\r') continue;
            if (ch == '\n') {
                v.s = buf + start; v.n = k - start;
                if (v.n) ipush(f, &v);
                struct it br = v;
                br.kind = I_BR;
                ipush(f, &br);
                start = k;
                col = 0;
                continue;
            }
            if (ch == '\t') {
                int sp = 8 - col % 8;
                while (sp-- && (size_t)k + 1 < cap) { buf[k++] = ' '; col++; }
                continue;
            }
            buf[k++] = (char)ch;
            if ((ch & 0xC0) != 0x80) col++;
            continue;
        }
        if (ch == '\n' && ws == WS_PRE_LINE) {
            v.s = buf + start; v.n = k - start;
            if (v.n) ipush(f, &v);
            struct it br = v;
            br.kind = I_BR;
            ipush(f, &br);
            start = k;
            f->space = 1;
            continue;
        }
        if (k_isspace(ch)) {
            if (f->space) continue;
            buf[k++] = ' ';
            f->space = 1;
            continue;
        }
        buf[k++] = (char)ch;
        f->space = 0;
    }
    if (pre) f->space = 0;
    v.s = buf + start;
    v.n = k - start;
    if (v.n) ipush(f, &v);
}

static void collect(struct lctx *c, struct ifc *f, struct br_node *n, int cw);

static void atom_control(struct lctx *c, struct br_node *e, int cw, struct it *v)
{
    const struct br_style *s = e->style;
    const struct font *f = br_font(s);
    const char *type = br_attr(e, "type");
    const char *text = 0;
    int w, h = ui_font_height(f) + 4;
    int pl = lenv(&s->pad[3], cw), pr = lenv(&s->pad[1], cw);
    int button = 0;
    if (e->tag == T_INPUT && type && (!strcasecmp(type, "checkbox") || !strcasecmp(type, "radio"))) {
        int d = 13;
        v->w = d + 6;
        v->h = d;
        v->from = c->l->nitems;
        int i = add_rect(c, 3, 0, d, d, 0xFFFFFFFFu);
        (void)i;
        int k = add_item(c, BR_IT_FRAME);
        if (k >= 0) {
            struct br_item *it = &c->l->items[k];
            it->x = 3; it->y = 0; it->w = d; it->h = d; it->color = 0xFF767676u;
        }
        if (br_attr(e, "checked")) add_rect(c, 6, 3, d - 6, d - 6, 0xFF404040u);
        v->to = c->l->nitems;
        return;
    }
    if (e->tag == T_INPUT && type && (!strcasecmp(type, "submit") || !strcasecmp(type, "button") ||
                                      !strcasecmp(type, "reset") || !strcasecmp(type, "image"))) {
        text = br_attr(e, "value");
        if (!text) text = !strcasecmp(type, "reset") ? "Reset" : "Submit";
        button = 1;
    } else if (e->tag == T_INPUT) {
        text = br_attr(e, "value");
        if (!text || !*text) text = br_attr(e, "placeholder");
    } else if (e->tag == T_SELECT) {
        const struct br_node *opt = 0, *sel = 0;
        for (const struct br_node *o = e->first; o; o = o->next) {
            const struct br_node *x = o->tag == T_OPTGROUP ? o->first : o;
            for (; x; x = o->tag == T_OPTGROUP ? x->next : 0) {
                if (x->tag != T_OPTION) continue;
                if (!opt) opt = x;
                if (!sel && br_attr(x, "selected")) sel = x;
            }
        }
        if (sel) opt = sel;
        if (opt && opt->first && opt->first->type == BR_TEXT) text = opt->first->text;
    } else if (e->tag == T_TEXTAREA) {
        if (e->first && e->first->type == BR_TEXT) text = e->first->text;
    }
    int tw = text ? ui_text_width(f, text, -1) : 0;
    if (s->width.u != LU_AUTO) {
        w = lenv(&s->width, cw);
        if (!s->box_border) w += pl + pr + s->bw[1] + s->bw[3];
    } else if (button || e->tag == T_SELECT) w = tw + pl + pr + s->bw[1] + s->bw[3] + (e->tag == T_SELECT ? 24 : 12);
    else w = 150;
    if (s->height.u == LU_PX) h = s->height.v;
    if (w < 8) w = 8;
    v->w = w;
    v->h = h;
    v->from = c->l->nitems;
    uint32_t bg = s->bg >> 24 ? s->bg : button ? 0xFFEFEFEFu : 0xFFFFFFFFu;
    add_rect(c, 0, 0, w, h, bg);
    int k = add_item(c, BR_IT_FRAME);
    if (k >= 0) {
        struct br_item *it = &c->l->items[k];
        it->x = 0; it->y = 0; it->w = w; it->h = h;
        it->color = s->bw[0] ? s->bcolor[0] : 0xFF767676u;
    }
    if (text && *text) {
        int i = add_item(c, BR_IT_TEXT);
        if (i >= 0) {
            struct br_item *it = &c->l->items[i];
            int avail = w - 8;
            int n = (int)strlen(text);
            const char *nl = strchr(text, '\n');
            if (nl) n = (int)(nl - text);
            int fit = ui_text_fit(f, text, n, KMAX(avail, 0));
            it->text = text;
            it->len = fit;
            it->font = f;
            it->asc = ui_font_ascent(f);
            it->w = ui_text_width(f, text, fit);
            it->h = ui_font_height(f);
            it->x = button ? (w - it->w) / 2 : 4 + s->bw[3];
            it->y = (h - it->h) / 2;
            it->color = (e->tag == T_INPUT && !button && !br_attr(e, "value")) ? 0xFF757575u : s->color;
        }
    }
    if (e->tag == T_SELECT) {
        int i = add_item(c, BR_IT_BULLET);
        if (i >= 0) {
            struct br_item *it = &c->l->items[i];
            it->deco = 9;              /* a small down arrow */
            it->w = 8; it->h = 5;
            it->x = w - 14; it->y = h / 2 - 2;
            it->color = s->color;
        }
    }
    v->to = c->l->nitems;
}

static void collect_children(struct lctx *c, struct ifc *f, struct br_node *e, int cw)
{
    for (struct br_node *n = e->first; n; n = n->next) collect(c, f, n, cw);
}

static void collect(struct lctx *c, struct ifc *f, struct br_node *n, int cw)
{
    if (n->type == BR_TEXT) {
        const struct br_node *par = n->parent;
        int first_pre = par && n == par->first && (par->tag == T_PRE || par->tag == T_TEXTAREA);
        collect_text(c, f, n, first_pre);
        return;
    }
    const struct br_style *s = n->style;
    if (!s || s->display == D_NONE || s->pos_abs) return;
    struct it v;
    memset(&v, 0, sizeof v);
    v.link = (int16_t)c->link;
    v.st = s;
    v.node = n;
    if (s->flt) {
        v.kind = I_FLOAT;
        ipush(f, &v);
        return;
    }
    if (n->tag == T_BR) {
        v.kind = I_BR;
        ipush(f, &v);
        f->space = 1;
        return;
    }
    int old_link = c->link;
    if (n->tag == T_A) {
        const char *href = br_attr(n, "href");
        if (href && strncasecmp(href, "javascript:", 11)) {
            c->link = add_link(c, href);
            v.link = (int16_t)c->link;
        }
    }
    if (n->tag == T_IMG) {
        v.kind = I_IMG;
        v.img = find_img(c, n);
        img_size(s, v.img, cw, &v.w, &v.h);
        const char *alt = v.img ? v.img->alt : br_attr(n, "alt");
        if (!v.w && !v.h && alt && *alt && (!v.img || v.img->state == 3)) {
            /* a broken picture without a size: its alt text, sitting on the baseline */
            v.w = ui_text_width(br_font(s), alt, -1) + 4;
            v.h = ui_font_ascent(br_font(s));
        }
        int ext = s->bw[1] + s->bw[3] + lenv(&s->pad[1], cw) + lenv(&s->pad[3], cw) +
                  lenv(&s->margin[1], cw) + lenv(&s->margin[3], cw);
        v.w += ext;
        v.h += s->bw[0] + s->bw[2] + lenv(&s->pad[0], cw) + lenv(&s->pad[2], cw) +
               lenv(&s->margin[0], cw) + lenv(&s->margin[2], cw);
        if (v.w > ext || v.h > 0 || (v.img && v.img->state == 3 && v.img->alt) || (!v.img && br_attr(n, "alt"))) ipush(f, &v);
        f->space = 0;
        c->link = old_link;
        return;
    }
    if (n->tag == T_INPUT || n->tag == T_SELECT || n->tag == T_TEXTAREA) {
        v.kind = I_ATOM;
        atom_control(c, n, cw, &v);
        int ml = lenv(&s->margin[3], cw), mr = lenv(&s->margin[1], cw);
        shift_items(c, v.from, v.to, ml, lenv(&s->margin[0], cw));
        v.w += ml + mr;
        v.h += lenv(&s->margin[0], cw) + lenv(&s->margin[2], cw);
        ipush(f, &v);
        f->space = 0;
        c->link = old_link;
        return;
    }
    if (s->display == D_INLINE_BLOCK || s->display == D_TABLE || block_level_disp(s->display)) {
        /* an atomic inline (block-level children never get here) */
        v.kind = I_ATOM;
        int fw = shrink_width(c, n, cw);
        struct bout o;
        v.from = c->l->nitems;
        uint32_t ibg = c->ibg;
        c->ibg = 0;
        out_of_flow(c, n, cw, fw, &o);
        c->ibg = ibg;
        v.to = c->l->nitems;
        int ml = lenv(&s->margin[3], cw), mr = lenv(&s->margin[1], cw);
        int mt = lenv(&s->margin[0], cw), mb = lenv(&s->margin[2], cw);
        shift_items(c, v.from, v.to, ml, mt);
        v.w = (o.w ? o.w : fw) + ml + mr;
        v.h = o.h + mt + mb;
        ipush(f, &v);
        f->space = 0;
        c->link = old_link;
        return;
    }
    /* a plain inline element */
    int lead = lenv(&s->margin[3], cw) + s->bw[3] + lenv(&s->pad[3], cw);
    int trail = lenv(&s->margin[1], cw) + s->bw[1] + lenv(&s->pad[1], cw);
    uint32_t ibg = c->ibg;
    if (s->bg >> 24) c->ibg = s->bg;
    if (lead > 0) { v.kind = I_SPACE; v.w = lead; ipush(f, &v); }
    if (c->depth < MAX_DEPTH * 2) {
        c->depth++;
        collect_children(c, f, n, cw);
        c->depth--;
    }
    if (trail > 0) { v.kind = I_SPACE; v.w = trail; v.link = (int16_t)c->link; ipush(f, &v); }
    c->ibg = ibg;
    c->link = old_link;
}

/* --------------------------------------------------------- line boxes */
struct frag { int it; int off, n; int x, w; };

struct lb {
    struct lctx *c;
    struct ifc *f;
    struct bfc *bf;
    const struct br_style *bs;
    int x0, w0;
    int y;
    int left, right;
    int x;
    int nf, cap;
    struct frag *fr;
    int first, lines;
    int glue;                 /* the last text on the line did not end in a space */
    int strut_h;
    int pend[16], npend;      /* floats waiting for the next line */
};

static void metrics(const struct br_style *s, const struct font *f, int *top, int *bot)
{
    int a = ui_font_ascent(f), h = ui_font_height(f);
    int d = h - a;
    int lh = s->line_h > 0 ? s->line_h : h;
    int half = (lh - h) / 2;
    *top = a + half;
    *bot = d + (lh - h - half);
}

static void new_line(struct lb *b)
{
    for (int guard = 0; guard < 64; guard++) {
        range(b->bf, b->y, b->strut_h, b->x0, b->x0 + b->w0, &b->left, &b->right);
        if (b->right - b->left >= KMIN(b->w0, 40)) break;
        int nb = next_float_bottom(b->bf, b->y, b->strut_h);
        if (nb <= b->y) break;
        b->y = nb;
    }
    b->x = 0;
    if (b->first && b->bs->text_indent.u != LU_AUTO) b->x = lenv(&b->bs->text_indent, b->w0);
    b->glue = 0;
}

static void add_frag(struct lb *b, int item, int off, int n, int w)
{
    if (b->nf && b->fr[b->nf - 1].it == item && b->fr[b->nf - 1].off + b->fr[b->nf - 1].n == off) {
        b->fr[b->nf - 1].n += n;
        b->fr[b->nf - 1].w += w;
        b->x += w;
        return;
    }
    if (b->nf >= b->cap) {
        int nc = b->cap ? b->cap * 2 : 32;
        struct frag *nf = krealloc(b->fr, sizeof *nf * (size_t)nc);
        if (!nf) return;
        b->fr = nf;
        b->cap = nc;
    }
    struct frag *fr = &b->fr[b->nf++];
    fr->it = item; fr->off = off; fr->n = n; fr->x = b->x; fr->w = w;
    b->x += w;
}

static void float_now(struct lb *b, int item);

static void finish_line(struct lb *b, int forced)
{
    struct lctx *c = b->c;
    if (!b->nf && !forced) return;
    /* drop the trailing space */
    for (int k = b->nf - 1; k >= 0; k--) {
        struct frag *fr = &b->fr[k];
        struct it *v = &b->f->v[fr->it];
        if (v->kind == I_SPACE) continue;
        if (v->kind == I_TEXT && v->ws != WS_PRE && v->ws != WS_PRE_WRAP) {
            while (fr->n && v->s[fr->off + fr->n - 1] == ' ') {
                int sw = space_w(br_font(v->st));
                fr->n--;
                fr->w -= sw;
            }
        }
        break;
    }
    int used = 0;
    for (int k = 0; k < b->nf; k++) used = KMAX(used, b->fr[k].x + b->fr[k].w);
    /* vertical metrics */
    int top, bot;
    metrics(b->bs, br_font(b->bs), &top, &bot);
    int only_atoms = b->nf > 0;
    for (int k = 0; k < b->nf; k++) {
        struct it *v = &b->f->v[b->fr[k].it];
        if (v->kind == I_TEXT) only_atoms = 0;
    }
    if (only_atoms) {
        /* a line of only images: no strut descent below them if the block's text is empty (common for
         * image rows), but browsers keep it; keep the strut like they do */
    }
    for (int k = 0; k < b->nf; k++) {
        struct it *v = &b->f->v[b->fr[k].it];
        if (v->kind == I_TEXT) {
            int t, d;
            metrics(v->st, br_font(v->st), &t, &d);
            int sh = v->st->valign == VA_SUB ? v->st->font_px / 5 : v->st->valign == VA_SUPER ? -(v->st->font_px / 3) : 0;
            top = KMAX(top, t - sh);
            bot = KMAX(bot, d + sh);
        } else if (v->kind == I_ATOM || v->kind == I_IMG) {
            int va = v->st->valign;
            if (va == VA_MIDDLE) {
                int mid = ui_font_ascent(br_font(b->bs)) / 3;
                top = KMAX(top, v->h / 2 + mid);
                bot = KMAX(bot, v->h - v->h / 2 - mid);
            } else if (va == VA_TOP || va == VA_BOTTOM) {
                /* adjusted below */
            } else top = KMAX(top, v->h);
        }
    }
    int lh = top + bot;
    for (int k = 0; k < b->nf; k++) {
        struct it *v = &b->f->v[b->fr[k].it];
        if ((v->kind == I_ATOM || v->kind == I_IMG) && (v->st->valign == VA_TOP || v->st->valign == VA_BOTTOM) && v->h > lh) {
            if (v->st->valign == VA_TOP) bot += v->h - lh; else top += v->h - lh;
            lh = top + bot;
        }
    }
    int avail = b->right - b->left;
    int shift = 0;
    if (b->bs->text_align == TA_CENTER) shift = (avail - used) / 2;
    else if (b->bs->text_align == TA_RIGHT) shift = avail - used;
    if (shift < 0) shift = 0;
    int ly = b->y;
    if (c->mk) emit_marker(c, ly, top);
    for (int k = 0; k < b->nf; k++) {
        struct frag *fr = &b->fr[k];
        struct it *v = &b->f->v[fr->it];
        int x = b->left + fr->x + shift;
        if (v->kind == I_TEXT) {
            if (!fr->n || !vis(v->st)) continue;
            const struct font *f = br_font(v->st);
            int asc = ui_font_ascent(f), fh = ui_font_height(f);
            int sh = v->st->valign == VA_SUB ? v->st->font_px / 5 : v->st->valign == VA_SUPER ? -(v->st->font_px / 3) : 0;
            int ty = ly + top - asc + sh;
            if (v->bg >> 24) add_rect(c, x, ty, fr->w, fh, v->bg);
            int i = add_item(c, BR_IT_TEXT);
            if (i < 0) return;
            struct br_item *it = &c->l->items[i];
            it->x = x; it->y = ty; it->w = fr->w; it->h = fh;
            it->font = f;
            it->asc = asc;
            it->text = v->s + fr->off;
            it->len = fr->n;
            it->color = v->st->color;
            it->deco = v->st->deco | (v->link >= 0 ? TD_UNDERLINE : 0);
            it->link = v->link;
            if (v->link >= 0) {
                struct br_link *lk = &c->l->links[v->link];
                size_t tl = strlen(lk->text);
                if (tl && lk->y != ty && lk->text[tl - 1] != ' ') link_text(c, v->link, " ", 1);
                lk->y = ty;
                link_text(c, v->link, it->text, it->len);
            }
        } else if (v->kind == I_ATOM || v->kind == I_IMG) {
            int va = v->st->valign;
            int ay = va == VA_TOP ? ly : va == VA_BOTTOM ? ly + lh - v->h :
                     va == VA_MIDDLE ? ly + top - ui_font_ascent(br_font(b->bs)) / 3 - v->h / 2 : ly + top - v->h;
            if (v->kind == I_ATOM) {
                shift_items(c, v->from, v->to, x, ay);
                if (v->link >= 0) for (int i = v->from; i < v->to; i++) if (c->l->items[i].link < 0 && c->l->items[i].kind != BR_IT_BOX) c->l->items[i].link = v->link;
                continue;
            }
            /* an image (margins, borders and padding inside v->w/h) */
            const struct br_style *s = v->st;
            int ml = lenv(&s->margin[3], b->w0), mt = lenv(&s->margin[0], b->w0);
            int mr = lenv(&s->margin[1], b->w0), mb = lenv(&s->margin[2], b->w0);
            int bx = x + ml, by = ay + mt, bw = v->w - ml - mr, bh = v->h - mt - mb;
            if (!vis(s)) continue;
            struct bout o = { 0, 0, 0, 0, -1, -1 };
            borders(c, s, bx, by, bw, bh, &o);
            int ix = bx + s->bw[3] + lenv(&s->pad[3], b->w0), iy = by + s->bw[0] + lenv(&s->pad[0], b->w0);
            int iw = bw - s->bw[1] - s->bw[3] - lenv(&s->pad[1], b->w0) - lenv(&s->pad[3], b->w0);
            int ih = bh - s->bw[0] - s->bw[2] - lenv(&s->pad[0], b->w0) - lenv(&s->pad[2], b->w0);
            struct br_img *im = v->img;
            if (im && im->state == 2 && iw > 0 && ih > 0) {
                int i = add_item(c, BR_IT_IMAGE);
                if (i < 0) return;
                struct br_item *it = &c->l->items[i];
                it->x = ix; it->y = iy; it->w = iw; it->h = ih;
                it->img = im;
                it->link = v->link;
                if (v->link >= 0 && !c->l->links[v->link].text[0] && im->alt) link_text(c, v->link, im->alt, (int)strlen(im->alt));
            } else {
                const char *alt = im ? im->alt : br_attr(v->node, "alt");
                if (iw > 0 && ih > 0 && (!im || im->state < 3)) {
                    int i = add_item(c, BR_IT_FRAME);
                    if (i >= 0) {
                        struct br_item *it = &c->l->items[i];
                        it->x = ix; it->y = iy; it->w = iw; it->h = ih;
                        it->color = 0xFFB0B0B0u;
                        it->link = v->link;
                    }
                }
                if (alt && *alt && (!im || im->state == 3)) {
                    const struct font *f = br_font(s);
                    int i = add_item(c, BR_IT_TEXT);
                    if (i >= 0) {
                        struct br_item *it = &c->l->items[i];
                        int n = (int)strlen(alt);
                        int room = iw > 0 ? iw - 4 : ui_text_width(f, alt, n);
                        it->len = ui_text_fit(f, alt, n, KMAX(room, 0));
                        it->text = alt;
                        it->font = f;
                        it->asc = ui_font_ascent(f);
                        it->w = ui_text_width(f, alt, it->len);
                        it->h = ui_font_height(f);
                        it->x = ix + (iw > 0 ? 2 : 0);
                        it->y = iy + (ih > it->h ? 2 : 0);
                        it->color = s->color;
                        it->link = v->link;
                        if (v->link >= 0) link_text(c, v->link, alt, n);
                    }
                }
            }
        }
    }
    b->y += lh;
    b->nf = 0;
    b->first = 0;
    b->lines++;
    int np = b->npend;
    b->npend = 0;
    for (int k = 0; k < np; k++) float_now(b, b->pend[k]);
}

static void float_now(struct lb *b, int item)
{
    struct it *v = &b->f->v[item];
    place_float(b->c, v->node, b->x0, b->w0, b->y, b->bf);
    int l, r;
    range(b->bf, b->y, b->strut_h, b->x0, b->x0 + b->w0, &l, &r);
    b->left = l;
    b->right = r;
}

static void lb_float(struct lb *b, int item)
{
    struct it *v = &b->f->v[item];
    if (!b->nf) { float_now(b, item); return; }
    /* fits beside what is already on the line? */
    int fw = shrink_width(b->c, v->node, b->w0);
    if (b->x + fw <= b->right - b->left) { float_now(b, item); return; }
    if (b->npend < 16) b->pend[b->npend++] = item;
}

static int utf8_back(const char *s, int n)
{
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) n--;
    return n;
}

static void lb_text(struct lb *b, int item)
{
    struct it *v = &b->f->v[item];
    const struct font *f = br_font(v->st);
    int wrap = v->ws != WS_NOWRAP && v->ws != WS_PRE;
    int collapsible = v->ws != WS_PRE && v->ws != WS_PRE_WRAP;
    const char *s = v->s;
    int n = v->n, i = 0;
    int sw = space_w(f);
    while (i < n) {
        if (!b->nf && collapsible && s[i] == ' ') { i++; continue; }
        int j = i;
        while (j < n && s[j] != ' ') j++;
        int k = j;
        while (k < n && s[k] == ' ') k++;
        if (!wrap) {
            /* no breaks inside: the rest of the item is one word (its trailing spaces apart) */
            k = n;
            j = n;
            while (j > i && s[j - 1] == ' ') j--;
        }
        int ww = j > i ? ui_text_width(f, s + i, j - i) : 0;
        int spw = (k - j) * sw;
        int avail = b->right - b->left;
        int glued = i == 0 && b->glue && j > i;
        if (b->nf && b->x + ww > avail && !(glued && (j - i <= 3 || !wrap))) {
            finish_line(b, 0);
            new_line(b);
            avail = b->right - b->left;
            if (collapsible && s[i] == ' ') continue;
        }
        if (wrap && ww > avail - b->x && j > i) {
            /* too long for any line: break inside the word */
            int room = avail - b->x;
            int fit = ui_text_fit(f, s + i, j - i, KMAX(room, 0));
            fit = utf8_back(s + i, fit);
            if (fit <= 0) {
                if (b->nf) { finish_line(b, 0); new_line(b); continue; }
                uint32_t cp;
                fit = utf8_decode(s + i, (size_t)(j - i), &cp);
            }
            if (fit < j - i) {
                add_frag(b, item, i, fit, ui_text_width(f, s + i, fit));
                finish_line(b, 0);
                new_line(b);
                i += fit;
                continue;
            }
        }
        add_frag(b, item, i, k - i, ww + spw);
        b->glue = k == j;
        i = k;
    }
}

static void inline_run(struct lctx *c, struct br_node *first, struct br_node *end, int x, int *yp, int w,
                       struct mrg *p, struct bfc *bf, const struct br_style *bs)
{
    struct ifc f;
    memset(&f, 0, sizeof f);
    f.space = 1;
    for (struct br_node *n = first; n != end; n = n->next) collect(c, &f, n, w);
    int content = 0;
    for (int i = 0; i < f.n && !content; i++) {
        struct it *v = &f.v[i];
        if (v->kind == I_TEXT) { for (int k = 0; k < v->n; k++) if (v->s[k] != ' ') { content = 1; break; } }
        else if (v->kind == I_ATOM || v->kind == I_IMG || v->kind == I_BR) content = 1;
        else if (v->kind == I_SPACE && v->w > 0) { }
    }
    if (!content) {
        /* only floats (and spaces): place them where we are */
        for (int i = 0; i < f.n; i++)
            if (f.v[i].kind == I_FLOAT) place_float(c, f.v[i].node, x, w, *yp + p->pos + p->neg, bf);
        kmfree(f.v);
        return;
    }
    struct lb b;
    memset(&b, 0, sizeof b);
    b.c = c;
    b.f = &f;
    b.bf = bf;
    b.bs = bs;
    b.x0 = x;
    b.w0 = w;
    b.first = 1;
    int t, d;
    metrics(bs, br_font(bs), &t, &d);
    b.strut_h = t + d;
    b.y = resolve(c, *yp, p);
    new_line(&b);
    for (int i = 0; i < f.n; i++) {
        struct it *v = &f.v[i];
        switch (v->kind) {
        case I_TEXT: lb_text(&b, i); break;
        case I_BR:
            finish_line(&b, 1);
            new_line(&b);
            break;
        case I_SPACE:
            if (b.nf || b.x) add_frag(&b, i, 0, 0, v->w);
            else b.x += v->w;
            break;
        case I_FLOAT: lb_float(&b, i); break;
        default:
            if (b.nf && b.x + v->w > b.right - b.left) { finish_line(&b, 0); new_line(&b); }
            add_frag(&b, i, 0, 0, v->w);
            b.glue = 0;
            break;
        }
    }
    finish_line(&b, 0);
    for (int k = 0; k < b.npend; k++) float_now(&b, b.pend[k]);
    *yp = b.y;
    kmfree(b.fr);
    kmfree(f.v);
}

/* ------------------------------------------------------------- blocks */
static void children(struct lctx *c, struct br_node *e, int x, int *yp, int w, struct mrg *p, struct bfc *bf)
{
    struct br_node *n = e->first;
    while (n) {
        if (!is_block_level(n)) {
            struct br_node *first = n;
            while (n && !is_block_level(n)) n = n->next;
            inline_run(c, first, n, x, yp, w, p, bf, e->style);
            continue;
        }
        const struct br_style *s = n->style;
        if (s->clear) {
            int fb = floats_bottom(bf, s->clear);
            if (fb > *yp + p->pos + p->neg) { *yp = resolve(c, *yp, p); if (fb > *yp) *yp = fb; }
        }
        if (s->display == D_TABLE) table(c, n, x, yp, w, p, bf, 0);
        else {
            struct bout o;
            int fl = s->overflow_hidden ? F_ROOT : 0;
            block(c, n, x, yp, w, p, bf, fl, 0, &o);
        }
        n = n->next;
    }
}

/* display:flex in a row: the items side by side at their shrink-to-fit widths, wrapping */
static void flex_row(struct lctx *c, struct br_node *e, int x, int *yp, int w, struct mrg *p, struct bfc *bf)
{
    int y0 = -1, rowx = 0, rowh = 0, rowy = 0;
    for (struct br_node *n = e->first; n; n = n->next) {
        if (n->type == BR_TEXT) {
            int blank = 1;
            for (int k = 0; k < n->len; k++) if (!k_isspace((unsigned char)n->text[k])) { blank = 0; break; }
            if (blank) continue;
            /* loose text: its own row */
            if (y0 < 0) { y0 = resolve(c, *yp, p); rowy = y0; }
            int y = rowy + rowh;
            struct mrg m = { 0, 0 };
            inline_run(c, n, n->next, x, &y, w, &m, bf, e->style);
            rowy = y;
            rowx = rowh = 0;
            continue;
        }
        const struct br_style *s = n->style;
        if (!s || s->display == D_NONE || s->pos_abs) continue;
        if (y0 < 0) { y0 = resolve(c, *yp, p); rowy = y0; }
        int ml = s->margin[3].u == LU_AUTO ? 0 : lenv(&s->margin[3], w), mr = s->margin[1].u == LU_AUTO ? 0 : lenv(&s->margin[1], w);
        int mt = lenv(&s->margin[0], w), mb = lenv(&s->margin[2], w);
        int fw = shrink_width(c, n, w);
        if (fw > w - ml - mr) fw = KMAX(w - ml - mr, 0);
        struct bout o;
        int from = c->l->nitems;
        uint32_t ibg = c->ibg;
        int link = c->link;
        c->ibg = 0;
        if (n->tag == T_A && br_attr(n, "href")) c->link = add_link(c, br_attr(n, "href"));
        if (replaced(n)) {
            /* images and controls go through an inline run of their own */
            struct mrg m = { 0, 0 };
            int y = 0;
            inline_run(c, n, n->next, 0, &y, w, &m, 0, e->style);
            o.w = 0;
            for (int i = from; i < c->l->nitems; i++) if (c->l->items[i].kind != BR_IT_BOX) o.w = KMAX(o.w, c->l->items[i].x + c->l->items[i].w);
            o.h = y;
            ml = mr = mt = mb = 0;
        } else out_of_flow(c, n, w, fw, &o);
        if (c->link != link && c->link >= 0)
            for (int i = from; i < c->l->nitems; i++) if (c->l->items[i].link < 0 && c->l->items[i].kind == BR_IT_TEXT) c->l->items[i].link = (int16_t)c->link;
        c->link = link;
        c->ibg = ibg;
        int bw = (o.w ? o.w : fw) + ml + mr, bh = o.h + mt + mb;
        if (rowx && rowx + bw > w) { rowy += rowh; rowx = 0; rowh = 0; }
        shift_items(c, from, c->l->nitems, x + rowx + ml, rowy + mt);
        rowx += bw;
        rowh = KMAX(rowh, bh);
    }
    if (y0 >= 0) *yp = rowy + rowh;
}

static void content(struct lctx *c, struct br_node *e, int x, int *yp, int w, struct mrg *p, struct bfc *bf)
{
    if (e->style->display == D_FLEX && !e->style->flex_col) flex_row(c, e, x, yp, w, p, bf);
    else children(c, e, x, yp, w, p, bf);
}

static void block(struct lctx *c, struct br_node *e, int x, int *yp, int cw, struct mrg *p, struct bfc *bf,
                  int flags, int fw, struct bout *o)
{
    const struct br_style *s = e->style;
    int ml = lenv(&s->margin[3], cw), mr = lenv(&s->margin[1], cw);
    int mt = lenv(&s->margin[0], cw), mb = lenv(&s->margin[2], cw);
    int bl = s->bw[3], br = s->bw[1], bt = s->bw[0], bb = s->bw[2];
    int pl = lenv(&s->pad[3], cw), pr = lenv(&s->pad[1], cw), pt = lenv(&s->pad[0], cw), pb = lenv(&s->pad[2], cw);
    int ext = bl + br + pl + pr;
    int w;
    if (flags & F_WIDTH) {
        w = fw - ext;
        ml = mr = 0;          /* the caller placed the margin box */
    } else {
        int avail = cw;
        if ((flags & F_ROOT) && bf) {
            int l, r;
            range(bf, *yp + p->pos + p->neg, 1, x, x + cw, &l, &r);
            if (r - l < cw) { x = l; avail = r - l; }
        }
        if (s->width.u == LU_AUTO) {
            w = avail - (s->margin[3].u == LU_AUTO ? 0 : ml) - (s->margin[1].u == LU_AUTO ? 0 : mr) - ext;
            if (s->margin[3].u == LU_AUTO) ml = 0;
            if (s->margin[1].u == LU_AUTO) mr = 0;
        } else {
            w = lenv(&s->width, cw);
            if (s->box_border) w -= ext;
        }
        if (s->max_w.u != LU_AUTO) { int m = lenv(&s->max_w, cw) - (s->box_border ? ext : 0); if (w > m) w = m; }
        if (s->min_w.u != LU_AUTO) { int m = lenv(&s->min_w, cw) - (s->box_border ? ext : 0); if (w < m) w = m; }
        if (w < 0) w = 0;
        int rest = avail - w - ext;
        if (s->width.u != LU_AUTO || s->max_w.u != LU_AUTO) {
            int al = s->margin[3].u == LU_AUTO, ar = s->margin[1].u == LU_AUTO;
            if (al && ar) { ml = mr = KMAX(rest / 2, 0); }
            else if (al) ml = KMAX(rest - mr, 0);
        }
    }
    if (w < 0) w = 0;
    int bx = x + ml;
    int bwid = w + ext;
    o->x = bx;
    o->w = bwid;
    o->bgi = o->bdi = -1;
    int root = (flags & F_ROOT) != 0;
    int fixed_h = s->height.u == LU_PX ? s->height.v - (s->box_border ? bt + bb + pt + pb : 0) : -1;
    if (fixed_h != -1 && fixed_h < 0) fixed_h = 0;
    /* tiny clipped boxes (visually hidden text) are skipped */
    if (s->overflow_hidden && ((fixed_h >= 0 && fixed_h <= 1) || (s->width.u == LU_PX && w <= 1))) {
        o->top = *yp;
        o->h = 0;
        return;
    }
    if (!(flags & F_WIDTH)) madd(p, mt);
    if ((s->bg >> 24) && vis(s) && e != c->canvas_el) o->bgi = add_rect(c, bx, *yp, bwid, 1, s->bg);
    add_box(c, e, bx, *yp, bwid);
    int box_item = c->l->nitems - 1;
    int top = *yp, cy;
    int waiting = 0;
    if (bt || pt || root || fixed_h >= 0) {
        top = resolve(c, *yp, p);
        cy = top + bt + pt;
    } else {
        top = *yp;
        if (c->nwait < (int)KARRAY_SIZE(c->wait)) { c->wait[c->nwait++] = &top; waiting = 1; }
        cy = *yp;
    }
    if (s->display == D_LIST_ITEM) set_marker(c, e, bx + bl + pl);
    struct bfc *nb = bf;
    if (root || !bf) {
        nb = br_alloc(c->a, sizeof *nb);
    }
    if (c->depth < MAX_DEPTH) {
        c->depth++;
        if (bt || pt) {
            struct mrg inner = { 0, 0 };
            content(c, e, bx + bl + pl, &cy, w, &inner, nb);
            cy = resolve(c, cy, &inner);
        } else {
            content(c, e, bx + bl + pl, &cy, w, p, nb);
        }
        c->depth--;
    }
    int closes = bb || pb || root || fixed_h >= 0 || bt || pt;
    if (closes && !(bt || pt)) cy = resolve(c, cy, p);     /* also fixes our top if it still waited */
    if (waiting) unwait(c, &top);
    if (c->mk == e) emit_marker(c, top + bt + pt, ui_font_ascent(br_font(s)));
    int bottom;
    if (closes) {
        if (fixed_h >= 0) cy = top + bt + pt + fixed_h;
        if (root && nb) cy = KMAX(cy, floats_bottom(nb, 3));
        bottom = cy + pb + bb;
    } else {
        bottom = cy;
    }
    if (bottom < top) bottom = top;
    if (box_item >= 0 && box_item < c->l->nitems && c->l->items[box_item].kind == BR_IT_BOX) {
        c->l->items[box_item].y = top;
        c->l->items[box_item].h = bottom - top;
    }
    o->top = top;
    o->h = bottom - top;
    if (o->bgi >= 0) { c->l->items[o->bgi].y = top; c->l->items[o->bgi].h = bottom - top; }
    borders(c, s, bx, top, bwid, bottom - top, o);
    if (!(flags & F_WIDTH)) madd(p, mb);
    *yp = bottom;
}

/* ------------------------------------------------------------- tables */
struct cell { struct br_node *n; int col, span, rspan; int mn, mx; };
struct row { struct br_node *tr; int c0, nc; };
struct grid {
    struct cell *cells;
    int ncells, ccap;
    struct row *rows;
    int nrows, rcap;
    int ncols;
    int colmin[MAX_COLS], colmax[MAX_COLS];
    int sp;
    struct br_node *caption;
    const struct br_style *ts;
};

static void grid_free(struct grid *g)
{
    if (!g) return;
    kmfree(g->cells);
    kmfree(g->rows);
    kmfree(g);
}

static void grid_row(struct lctx *c, struct grid *g, struct br_node *tr, int *occ)
{
    if (g->nrows >= 4000) return;
    if (g->nrows >= g->rcap) {
        int nc = g->rcap ? g->rcap * 2 : 16;
        struct row *r = krealloc(g->rows, sizeof *r * (size_t)nc);
        if (!r) return;
        g->rows = r;
        g->rcap = nc;
    }
    struct row *r = &g->rows[g->nrows++];
    r->tr = tr;
    r->c0 = g->ncells;
    r->nc = 0;
    int col = 0;
    for (struct br_node *n = tr->first; n; n = n->next) {
        if (n->type != BR_ELEM || !n->style || n->style->display == D_NONE) continue;
        if (n->style->display != D_TABLE_CELL && n->tag != T_TD && n->tag != T_TH) continue;
        while (col < MAX_COLS && occ[col] > 0) col++;
        if (col >= MAX_COLS) break;
        if (g->ncells >= g->ccap) {
            int nc = g->ccap ? g->ccap * 2 : 32;
            struct cell *cc = krealloc(g->cells, sizeof *cc * (size_t)nc);
            if (!cc) return;
            g->cells = cc;
            g->ccap = nc;
        }
        struct cell *ce = &g->cells[g->ncells++];
        r->nc++;
        ce->n = n;
        ce->col = col;
        const char *cs = br_attr(n, "colspan"), *rs = br_attr(n, "rowspan");
        ce->span = cs ? KCLAMP((int)kstrtol(cs, 0, 10), 1, MAX_COLS - col) : 1;
        ce->rspan = rs ? KCLAMP((int)kstrtol(rs, 0, 10), 1, 1000) : 1;
        if (rs && !strcmp(rs, "0")) ce->rspan = 1000;
        intrinsic(c, n, &ce->mn, &ce->mx);
        const struct br_style *s = n->style;
        if (s->width.u == LU_PX) {
            int ww = s->width.v + (s->box_border ? 0 : s->bw[1] + s->bw[3] + lenv(&s->pad[1], 0) + lenv(&s->pad[3], 0));
            ce->mx = KMAX(ce->mn, ww);
        }
        for (int k = 0; k < ce->span; k++) if (ce->rspan > 1) occ[col + k] = KMAX(occ[col + k], ce->rspan);
        col += ce->span;
    }
    if (col > g->ncols) g->ncols = KMIN(col, MAX_COLS);
    for (int k = 0; k < MAX_COLS; k++) if (occ[k] > 0) occ[k]--;
}

static void grid_rows(struct lctx *c, struct grid *g, struct br_node *e, int *occ, int depth)
{
    for (struct br_node *n = e->first; n; n = n->next) {
        if (n->type != BR_ELEM || !n->style || n->style->display == D_NONE) continue;
        int d = n->style->display;
        if (d == D_TABLE_ROW || n->tag == T_TR) grid_row(c, g, n, occ);
        else if ((d == D_TABLE_ROW_GROUP || n->tag == T_TBODY || n->tag == T_THEAD || n->tag == T_TFOOT) && depth < 2)
            grid_rows(c, g, n, occ, depth + 1);
        else if ((d == D_TABLE_CAPTION || n->tag == T_CAPTION) && !g->caption) g->caption = n;
        else if (n->tag == T_FORM && depth < 2) grid_rows(c, g, n, occ, depth + 1);   /* <table><form><tr> */
    }
}

static struct grid *table_grid(struct lctx *c, struct br_node *t)
{
    struct grid *g = kzalloc(sizeof *g);
    int *occ = kzalloc(sizeof(int) * MAX_COLS);
    if (!g || !occ) { kmfree(g); kmfree(occ); return 0; }
    g->ts = t->style;
    g->sp = t->style->collapse ? 0 : t->style->border_spacing;
    if (c->depth < MAX_DEPTH) {
        c->depth++;
        grid_rows(c, g, t, occ, 0);
        c->depth--;
    }
    kmfree(occ);
    /* column widths from single-column cells, then spread the spanning ones */
    for (int i = 0; i < g->ncells; i++) {
        struct cell *ce = &g->cells[i];
        if (ce->span != 1) continue;
        g->colmin[ce->col] = KMAX(g->colmin[ce->col], ce->mn);
        g->colmax[ce->col] = KMAX(g->colmax[ce->col], ce->mx);
    }
    for (int i = 0; i < g->ncells; i++) {
        struct cell *ce = &g->cells[i];
        if (ce->span == 1) continue;
        int smn = 0, smx = 0, n = KMIN(ce->span, g->ncols - ce->col);
        if (n <= 0) continue;
        for (int k = 0; k < n; k++) { smn += g->colmin[ce->col + k]; smx += g->colmax[ce->col + k]; }
        int inner = g->sp * (n - 1);
        if (ce->mn > smn + inner) { int add = (ce->mn - smn - inner) / n + 1; for (int k = 0; k < n; k++) g->colmin[ce->col + k] += add; }
        if (ce->mx > smx + inner) { int add = (ce->mx - smx - inner) / n + 1; for (int k = 0; k < n; k++) g->colmax[ce->col + k] += add; }
    }
    for (int k = 0; k < g->ncols; k++) if (g->colmax[k] < g->colmin[k]) g->colmax[k] = g->colmin[k];
    return g;
}

static void grid_intrinsic(struct grid *g, int *mn, int *mx)
{
    const struct br_style *s = g->ts;
    int ext = s->bw[1] + s->bw[3] + (s->pad[1].u == LU_PX ? s->pad[1].v : 0) + (s->pad[3].u == LU_PX ? s->pad[3].v : 0);
    int a = 0, b = 0;
    for (int k = 0; k < g->ncols; k++) { a += g->colmin[k]; b += g->colmax[k]; }
    int sp = g->sp * (g->ncols + 1);
    *mn = a + sp + ext;
    *mx = b + sp + ext;
    if (s->width.u == LU_PX) { int w = s->width.v; *mn = KMAX(*mn, w); *mx = KMAX(*mn, w); }
}

static void table(struct lctx *c, struct br_node *e, int x, int *yp, int cw, struct mrg *p, struct bfc *bf, int oof)
{
    const struct br_style *s = e->style;
    struct grid *g = table_grid(c, e);
    c->table_w = 0;
    if (!g) return;
    int ml = lenv(&s->margin[3], cw), mr = lenv(&s->margin[1], cw);
    int mt = lenv(&s->margin[0], cw), mb = lenv(&s->margin[2], cw);
    if (oof) ml = mr = mt = mb = 0;      /* the caller places the margin box */
    int bl = s->bw[3], br = s->bw[1], bt = s->bw[0], bb = s->bw[2];
    int pl = lenv(&s->pad[3], cw), pr = lenv(&s->pad[1], cw), pt = lenv(&s->pad[0], cw), pb = lenv(&s->pad[2], cw);
    int ext = bl + br + pl + pr;
    int sp = g->sp;
    int nc = g->ncols;
    madd(p, mt);
    int top = resolve(c, *yp, p);
    /* room beside floats */
    int l = x, r = x + cw;
    if (bf) range(bf, top, 1, x, x + cw, &l, &r);
    int avail = r - l - (s->margin[3].u == LU_AUTO ? 0 : ml) - (s->margin[1].u == LU_AUTO ? 0 : mr);
    int summn = 0, summx = 0;
    for (int k = 0; k < nc; k++) { summn += g->colmin[k]; summx += g->colmax[k]; }
    int spall = sp * (nc + 1);
    int tw;                                 /* border-box width */
    if (s->width.u != LU_AUTO) {
        tw = lenv(&s->width, l == x && r == x + cw ? cw : r - l);
        if (s->box_border == 0 && s->width.u == LU_PX) { /* tables: width is the border box in practice */ }
        tw = KMAX(tw, summn + spall + ext);
    } else {
        tw = KMIN(summx + spall + ext, avail);
        tw = KMAX(tw, summn + spall + ext);
    }
    if (s->max_w.u != LU_AUTO) tw = KMAX(KMIN(tw, lenv(&s->max_w, cw)), summn + spall + ext);
    int inner = tw - ext - spall;
    int colw[MAX_COLS];
    if (nc > 0) {
        if (summx <= inner) {
            int extra = inner - summx;
            for (int k = 0; k < nc; k++) {
                int add = summx > 0 ? (int)((long)extra * g->colmax[k] / summx) : extra / nc;
                colw[k] = g->colmax[k] + add;
            }
        } else if (summn >= inner) {
            for (int k = 0; k < nc; k++) colw[k] = g->colmin[k];
        } else {
            int span = summx - summn, extra = inner - summn;
            for (int k = 0; k < nc; k++)
                colw[k] = g->colmin[k] + (int)((long)extra * (g->colmax[k] - g->colmin[k]) / (span ? span : 1));
        }
        /* rounding leftovers to the last column */
        int sum = 0;
        for (int k = 0; k < nc; k++) sum += colw[k];
        if (sum < inner) colw[nc - 1] += inner - sum;
    }
    int bx = l + (s->margin[3].u == LU_AUTO ? 0 : ml);
    int cent = (s->margin[3].u == LU_AUTO && s->margin[1].u == LU_AUTO);
    if (!cent && e->parent && e->parent->style && e->parent->style->text_align == TA_CENTER &&
        (e->parent->tag == T_CENTER || br_attr(e->parent, "align"))) cent = 1;
    if (oof) { bx = x; cent = 0; }
    else if (cent) bx = l + KMAX((r - l - tw) / 2, 0);
    else if (s->margin[3].u == LU_AUTO) bx = KMAX(l, r - (s->margin[1].u == LU_AUTO ? 0 : mr) - tw);
    c->table_w = tw;
    struct bout to = { bx, top, 0, tw, -1, -1 };
    if ((s->bg >> 24) && vis(s)) to.bgi = add_rect(c, bx, top, tw, 1, s->bg);
    add_box(c, e, bx, top, tw);
    int box_item = c->l->nitems - 1;
    int cy = top;
    if (g->caption) {
        struct mrg m = { 0, 0 };
        struct bout co;
        int wb = c->wbase;
        c->wbase = c->nwait;
        block(c, g->caption, bx, &cy, tw, &m, 0, 0, 0, &co);
        cy = resolve(c, cy, &m);
        c->nwait = c->wbase;
        c->wbase = wb;
    }
    int ttop = cy;
    cy += bt + pt + sp;
    /* rowspan bookkeeping: cells still spanning into later rows */
    struct span { struct bout o; int from, to, rows_left, h, top; };
    struct tcell { struct bout o; int from, to; int va; int rspan; };
    struct scratch { struct span spans[32]; struct tcell cl[MAX_COLS]; } *sc = kmalloc(sizeof *sc);
    if (!sc) { grid_free(g); return; }
    struct span *spans = sc->spans;
    struct tcell *cl = sc->cl;
    int nspans = 0;
    c->depth++;
    for (int ri = 0; ri < g->nrows; ri++) {
        struct row *rw = &g->rows[ri];
        const struct br_style *rs = rw->tr->style;
        int rbg = -1;
        if (rs && (rs->bg >> 24) && vis(rs)) rbg = add_rect(c, bx + bl + pl + sp, cy, tw - ext - 2 * sp, 1, rs->bg);
        int rowh = 0;
        int n = 0;
        for (int ci = 0; ci < rw->nc && n < MAX_COLS; ci++) {
            struct cell *ce = &g->cells[rw->c0 + ci];
            int span = KMIN(ce->span, nc - ce->col);
            if (span <= 0) continue;
            int cx = bx + bl + pl + sp;
            for (int k = 0; k < ce->col; k++) cx += colw[k] + sp;
            int cwid = sp * (span - 1);
            for (int k = 0; k < span; k++) cwid += colw[ce->col + k];
            int from = c->l->nitems;
            struct mrg m = { 0, 0 };
            int y = cy;
            int wb = c->wbase;
            const struct br_node *mk = c->mk;
            c->wbase = c->nwait;
            c->mk = 0;
            block(c, ce->n, cx, &y, cwid, &m, 0, F_ROOT | F_WIDTH, cwid, &cl[n].o);
            c->nwait = c->wbase;
            c->wbase = wb;
            c->mk = mk;
            cl[n].from = from;
            cl[n].to = c->l->nitems;
            int va = ce->n->style->valign;
            if (va == VA_BASELINE && rs) va = rs->valign;
            cl[n].va = va == VA_TOP || va == VA_BOTTOM ? va : VA_MIDDLE;
            cl[n].rspan = ce->rspan;
            if (ce->rspan > 1 && nspans < 32) {
                spans[nspans].o = cl[n].o;
                spans[nspans].from = from;
                spans[nspans].to = c->l->nitems;
                spans[nspans].rows_left = KMIN(ce->rspan, g->nrows - ri);
                spans[nspans].h = cl[n].o.h;
                spans[nspans].top = cy;
                nspans++;
            } else rowh = KMAX(rowh, cl[n].o.h);
            n++;
        }
        /* rows that end a rowspan must be tall enough for it */
        for (int k = 0; k < nspans; k++) {
            if (spans[k].rows_left == 1) {
                int need = spans[k].top + spans[k].h - cy;
                if (need > rowh) rowh = need;
            }
        }
        for (int k = 0; k < n; k++) {
            if (cl[k].rspan > 1) continue;
            int dy = 0, h = cl[k].o.h;
            if (cl[k].va == VA_MIDDLE) dy = (rowh - h) / 2;
            else if (cl[k].va == VA_BOTTOM) dy = rowh - h;
            if (dy > 0) {
                /* move the content, not the background and borders */
                for (int i = cl[k].from; i < cl[k].to; i++) {
                    if (i == cl[k].o.bgi) continue;
                    if (cl[k].o.bdi >= 0 && i >= cl[k].o.bdi && i < cl[k].o.bdi + 4 && c->l->items[i].kind == BR_IT_RECT && c->l->items[i].deco) continue;
                    c->l->items[i].y += dy;
                }
            }
            patch_height(c, &cl[k].o, cy, rowh);
        }
        for (int k = 0; k < nspans; k++) {
            if (--spans[k].rows_left == 0) {
                int h = cy + rowh - spans[k].top;
                patch_height(c, &spans[k].o, spans[k].top, h);
                spans[k] = spans[--nspans];
                k--;
            }
        }
        if (rbg >= 0) c->l->items[rbg].h = rowh;
        cy += rowh + sp;
    }
    c->depth--;
    for (int k = 0; k < nspans; k++) patch_height(c, &spans[k].o, spans[k].top, KMAX(spans[k].h, cy - sp - spans[k].top));
    int bottom = cy + pb + bb;
    if (s->height.u == LU_PX && bottom - ttop < s->height.v) bottom = ttop + s->height.v;
    if (to.bgi >= 0) { c->l->items[to.bgi].y = ttop; c->l->items[to.bgi].h = bottom - ttop; }
    if (box_item >= 0 && c->l->items[box_item].kind == BR_IT_BOX) { c->l->items[box_item].y = top; c->l->items[box_item].h = bottom - top; }
    borders(c, s, bx, ttop, tw, bottom - ttop, &to);
    madd(p, mb);
    *yp = bottom;
    kmfree(sc);
    grid_free(g);
}

/* ------------------------------------------------------------- the page */
struct br_layout *br_layout(struct br_doc *d, struct br_img **imgs, int viewport_w)
{
    struct br_layout *l = kzalloc(sizeof *l);
    struct lctx *c = kzalloc(sizeof *c);
    if (!l || !c) { kmfree(l); kmfree(c); return 0; }
    l->arena = br_arena_new();
    if (!l->arena) { kmfree(l); kmfree(c); return 0; }
    c->l = l;
    c->d = d;
    c->imgs = imgs;
    c->a = l->arena;
    c->vw = viewport_w;
    c->link = -1;
    c->ic = kzalloc(sizeof(struct icache) * ICACHE);
    l->width = viewport_w;
    /* the canvas: the root's background, else the body's */
    const struct br_style *rs = d->root ? d->root->style : 0;
    l->bg = 0xFFFFFFFFu;
    if (rs && (rs->bg >> 24)) { l->bg = rs->bg | 0xFF000000u; c->canvas_el = d->root; }
    else if (d->body && d->body->style && (d->body->style->bg >> 24)) { l->bg = d->body->style->bg | 0xFF000000u; c->canvas_el = d->body; }
    if (d->root && d->root->style) {
        struct mrg m = { 0, 0 };
        struct bout o;
        int y = 0;
        struct bfc *bf = br_alloc(c->a, sizeof *bf);
        block(c, d->root, 0, &y, viewport_w, &m, bf, F_ROOT, 0, &o);
        l->height = KMAX(y + m.pos, floats_bottom(bf, 3));
    }
    /* link rectangles: the first fragment of each */
    for (int i = 0; i < l->nitems; i++) {
        struct br_item *it = &l->items[i];
        l->height = KMAX(l->height, it->kind == BR_IT_BOX ? 0 : it->y + it->h);
        if (it->link < 0 || it->link >= l->nlinks || it->kind == BR_IT_BOX || it->kind == BR_IT_RECT) continue;
        struct br_link *k = &l->links[it->link];
        if (!k->have_rect && it->w > 0 && it->h > 0) {
            k->x = it->x; k->y = it->y; k->w = it->w; k->h = it->h;
            k->have_rect = 1;
        }
    }
    kmfree(c->ic);
    kmfree(c);
    return l;
}

void br_layout_free(struct br_layout *l)
{
    if (!l) return;
    kmfree(l->items);
    kmfree(l->links);
    br_arena_free(l->arena);
    kmfree(l);
}

#ifdef BR_HOST   /* the golden dumps are made on the host only */
/* --------------------------------------------------------------- dump */
static void dump_str(struct br_buf *o, const char *s, int n)
{
    br_buf_putc(o, '"');
    for (int i = 0; i < n; i++) {
        char ch = s[i];
        if (ch == '"' || ch == '\\') br_buf_putc(o, '\\');
        br_buf_putc(o, (uint8_t)ch < ' ' ? ' ' : ch);
    }
    br_buf_putc(o, '"');
}

void br_layout_dump(struct br_doc *d, struct br_layout *l, struct br_buf *o)
{
    char line[160];
    ksnprintf(line, sizeof line, "page %d x %d bg #%06x title ", l->width, l->height, (unsigned)(l->bg & 0xFFFFFF));
    br_buf_puts(o, line);
    dump_str(o, d && d->title ? d->title : "", d && d->title ? (int)strlen(d->title) : 0);
    br_buf_putc(o, '\n');
    int depth = 0;
    for (int i = 0; i < l->nitems; i++) {
        struct br_item *it = &l->items[i];
        if (it->kind == BR_IT_BOX) depth = it->asc;
        for (int k = 0; k < depth + (it->kind != BR_IT_BOX); k++) br_buf_puts(o, "  ");
        switch (it->kind) {
        case BR_IT_BOX:
            ksnprintf(line, sizeof line, "box %.*s %d,%d %dx%d\n", it->len, it->text, it->x, it->y, it->w, it->h);
            br_buf_puts(o, line);
            break;
        case BR_IT_RECT:
            ksnprintf(line, sizeof line, "rect %d,%d %dx%d #%08x\n", it->x, it->y, it->w, it->h, (unsigned)it->color);
            br_buf_puts(o, line);
            break;
        case BR_IT_TEXT:
            ksnprintf(line, sizeof line, "text %d,%d %dx%d #%06x%s%s ", it->x, it->y, it->w, it->h,
                      (unsigned)(it->color & 0xFFFFFF), it->deco & TD_UNDERLINE ? " u" : "", it->link >= 0 ? " link" : "");
            br_buf_puts(o, line);
            dump_str(o, it->text, it->len);
            br_buf_putc(o, '\n');
            break;
        case BR_IT_IMAGE:
            ksnprintf(line, sizeof line, "image %d,%d %dx%d\n", it->x, it->y, it->w, it->h);
            br_buf_puts(o, line);
            break;
        case BR_IT_FRAME:
            ksnprintf(line, sizeof line, "frame %d,%d %dx%d\n", it->x, it->y, it->w, it->h);
            br_buf_puts(o, line);
            break;
        case BR_IT_BULLET:
            ksnprintf(line, sizeof line, "bullet %d,%d %dx%d %d\n", it->x, it->y, it->w, it->h, it->deco);
            br_buf_puts(o, line);
            break;
        }
    }
    for (int i = 0; i < l->nlinks; i++) {
        struct br_link *k = &l->links[i];
        if (!k->have_rect) continue;
        ksnprintf(line, sizeof line, "link %d,%d %dx%d ", k->x, k->y, k->w, k->h);
        br_buf_puts(o, line);
        dump_str(o, k->text, (int)strlen(k->text));
        br_buf_putc(o, ' ');
        br_buf_puts(o, k->href);
        br_buf_putc(o, '\n');
    }
}
#endif
