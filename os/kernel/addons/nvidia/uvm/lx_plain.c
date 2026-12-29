// SPDX-License-Identifier: MIT
/* lx_plain.c -- bits, bitmaps, the red-black tree, the radix tree, sort, hash (lx_plain.h) */
#include "lx_plain.h"
#define LX_EEXIST 17
#define LX_ENOMEM 12

/* ------------------------------------------------------------ bits */
static unsigned long next_bit(const unsigned long *p, unsigned long n, unsigned long from, unsigned long inv)
{
    if (from >= n) return n;
    unsigned long i = from >> 6, w = (p[i] ^ inv) & (~0ul << (from & 63));
    while (!w) {
        if (++i >= BITS_TO_LONGS(n)) return n;
        w = p[i] ^ inv;
    }
    from = (i << 6) + __ffs(w);
    return from < n ? from : n;
}
unsigned long find_next_bit(const unsigned long *p, unsigned long n, unsigned long from) { return next_bit(p, n, from, 0); }
unsigned long find_next_zero_bit(const unsigned long *p, unsigned long n, unsigned long from) { return next_bit(p, n, from, ~0ul); }
unsigned long find_last_bit(const unsigned long *p, unsigned long n)
{
    if (!n) return n;
    unsigned long i = (n - 1) >> 6, w = p[i] & LX_LAST(n);
    while (!w) { if (!i--) return n; w = p[i]; }
    return (i << 6) + __fls(w);
}

#define WORDS(n) BITS_TO_LONGS(n)
void bitmap_zero(unsigned long *d, unsigned n) { for (unsigned i = 0; i < WORDS(n); i++) d[i] = 0; }
void bitmap_fill(unsigned long *d, unsigned n)
{
    if (!n) return;
    for (unsigned i = 0; i < WORDS(n); i++) d[i] = ~0ul;
    d[WORDS(n) - 1] = LX_LAST(n);
}
void bitmap_copy(unsigned long *d, const unsigned long *a, unsigned n) { for (unsigned i = 0; i < WORDS(n); i++) d[i] = a[i]; }
/* the last word is cut to n bits in every result */
#define OP(expr) unsigned long any = 0; for (unsigned i = 0; i < WORDS(n); i++) { d[i] = (expr) & (i == WORDS(n) - 1 ? LX_LAST(n) : ~0ul); any |= d[i]; }
bool bitmap_and(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n) { OP(a[i] & b[i]) return any != 0; }
void bitmap_or(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n) { OP(a[i] | b[i]) (void)any; }
void bitmap_xor(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n) { OP(a[i] ^ b[i]) (void)any; }
bool bitmap_andnot(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n) { OP(a[i] & ~b[i]) return any != 0; }
void bitmap_complement(unsigned long *d, const unsigned long *a, unsigned n) { OP(~a[i]) (void)any; }
#define ALL(expr) for (unsigned i = 0; i < WORDS(n); i++) if ((expr) & (i == WORDS(n) - 1 ? LX_LAST(n) : ~0ul))
bool bitmap_equal(const unsigned long *a, const unsigned long *b, unsigned n) { ALL(a[i] ^ b[i]) return false; return true; }
bool bitmap_intersects(const unsigned long *a, const unsigned long *b, unsigned n) { ALL(a[i] & b[i]) return true; return false; }
bool bitmap_subset(const unsigned long *a, const unsigned long *b, unsigned n) { ALL(a[i] & ~b[i]) return false; return true; }
unsigned bitmap_weight(const unsigned long *a, unsigned n)
{
    unsigned w = 0;
    for (unsigned i = 0; i < WORDS(n); i++) w += hweight64(a[i] & (i == WORDS(n) - 1 ? LX_LAST(n) : ~0ul));
    return w;
}
static void range(unsigned long *d, unsigned from, unsigned n, int on)
{
    while (n) {
        unsigned b = from & 63, c = 64 - b < n ? 64 - b : n;
        unsigned long m = (c == 64 ? ~0ul : (1ul << c) - 1) << b;
        if (on) d[from >> 6] |= m; else d[from >> 6] &= ~m;
        from += c;
        n -= c;
    }
}
void bitmap_set(unsigned long *d, unsigned from, unsigned n) { range(d, from, n, 1); }
void bitmap_clear(unsigned long *d, unsigned from, unsigned n) { range(d, from, n, 0); }
/* d may be a */
void bitmap_shift_right(unsigned long *d, const unsigned long *a, unsigned by, unsigned n)
{
    unsigned w = WORDS(n), o = by >> 6, b = by & 63;
    for (unsigned i = 0; i < w; i++) {
        unsigned long lo = i + o < w ? a[i + o] & (i + o == w - 1 ? LX_LAST(n) : ~0ul) : 0;
        unsigned long hi = b && i + o + 1 < w ? a[i + o + 1] & (i + o + 1 == w - 1 ? LX_LAST(n) : ~0ul) : 0;
        d[i] = lo >> b | (b ? hi << (64 - b) : 0);
    }
}
void bitmap_shift_left(unsigned long *d, const unsigned long *a, unsigned by, unsigned n)
{
    unsigned w = WORDS(n), o = by >> 6, b = by & 63;
    for (unsigned i = w; i-- > 0;) {
        unsigned long hi = i >= o ? a[i - o] : 0, lo = b && i >= o + 1 ? a[i - o - 1] : 0;
        d[i] = hi << b | (b ? lo >> (64 - b) : 0);
    }
    if (w) d[w - 1] &= LX_LAST(n);
}

/* ------------------------------------------------------------ red-black tree */
#define BLACK 1ul
#define is_black(n) (!(n) || ((n)->up & BLACK))
#define is_red(n) (!is_black(n))
static void set_parent(struct rb_node *n, struct rb_node *p) { n->up = (unsigned long)p | (n->up & 3); }
static void set_black(struct rb_node *n) { n->up |= BLACK; }
static void set_red(struct rb_node *n) { n->up &= ~BLACK; }

static void put_at(struct rb_node *o, struct rb_node *n, struct rb_node *p, struct rb_root *r)
{
    if (!p) r->rb_node = n;
    else if (p->rb_left == o) p->rb_left = n;
    else p->rb_right = n;
}
static void turn_left(struct rb_node *x, struct rb_root *r)
{
    struct rb_node *y = x->rb_right, *p = rb_parent(x);
    if ((x->rb_right = y->rb_left)) set_parent(y->rb_left, x);
    y->rb_left = x;
    put_at(x, y, p, r);
    set_parent(y, p);
    set_parent(x, y);
}
static void turn_right(struct rb_node *x, struct rb_root *r)
{
    struct rb_node *y = x->rb_left, *p = rb_parent(x);
    if ((x->rb_left = y->rb_right)) set_parent(y->rb_right, x);
    y->rb_right = x;
    put_at(x, y, p, r);
    set_parent(y, p);
    set_parent(x, y);
}
void rb_insert_color(struct rb_node *n, struct rb_root *r)
{
    struct rb_node *p, *g, *u;
    set_red(n);
    while ((p = rb_parent(n)) && is_red(p)) {
        g = rb_parent(p);                                   /* a red node is never the root */
        int left = p == g->rb_left;
        u = left ? g->rb_right : g->rb_left;
        if (is_red(u)) {
            set_black(p); set_black(u); set_red(g);
            n = g;
            continue;
        }
        if (n == (left ? p->rb_right : p->rb_left)) {
            if (left) turn_left(p, r); else turn_right(p, r);
            struct rb_node *t = p; p = n; n = t;
        }
        set_black(p);
        set_red(g);
        if (left) turn_right(g, r); else turn_left(g, r);
    }
    set_black(r->rb_node);
}
void rb_erase(struct rb_node *z, struct rb_root *r)
{
    struct rb_node *x, *p, *s;
    int black;
    if (!z->rb_left || !z->rb_right) {
        x = z->rb_left ? z->rb_left : z->rb_right;
        p = rb_parent(z);
        black = is_black(z);
        put_at(z, x, p, r);
        if (x) set_parent(x, p);
    } else {
        struct rb_node *y = z->rb_right;                    /* the next one takes z's place and colour */
        while (y->rb_left) y = y->rb_left;
        black = is_black(y);
        x = y->rb_right;
        p = rb_parent(y);
        if (p == z) p = y;
        else {
            p->rb_left = x;
            if (x) set_parent(x, p);
            y->rb_right = z->rb_right;
            set_parent(y->rb_right, y);
        }
        put_at(z, y, rb_parent(z), r);
        y->up = z->up;
        y->rb_left = z->rb_left;
        set_parent(y->rb_left, y);
    }
    if (!black) return;
    while (x != r->rb_node && is_black(x)) {                /* x's side has one black too few; p is its parent */
        int left = x == p->rb_left;
        s = left ? p->rb_right : p->rb_left;
        if (is_red(s)) {
            set_black(s); set_red(p);
            if (left) turn_left(p, r); else turn_right(p, r);
            s = left ? p->rb_right : p->rb_left;
        }
        if (is_black(s->rb_left) && is_black(s->rb_right)) {
            set_red(s);
            x = p;
            p = rb_parent(x);
            continue;
        }
        if (is_black(left ? s->rb_right : s->rb_left)) {
            set_black(left ? s->rb_left : s->rb_right);
            set_red(s);
            if (left) turn_right(s, r); else turn_left(s, r);
            s = left ? p->rb_right : p->rb_left;
        }
        if (is_black(p)) set_black(s); else set_red(s);
        set_black(p);
        set_black(left ? s->rb_right : s->rb_left);
        if (left) turn_left(p, r); else turn_right(p, r);
        x = r->rb_node;
        break;
    }
    if (x) set_black(x);
}
struct rb_node *rb_first(const struct rb_root *r) { struct rb_node *n = r->rb_node; while (n && n->rb_left) n = n->rb_left; return n; }
struct rb_node *rb_last(const struct rb_root *r) { struct rb_node *n = r->rb_node; while (n && n->rb_right) n = n->rb_right; return n; }
struct rb_node *rb_next(const struct rb_node *n)
{
    struct rb_node *p;
    if (n->rb_right) { p = n->rb_right; while (p->rb_left) p = p->rb_left; return p; }
    while ((p = rb_parent(n)) && n == p->rb_right) n = p;
    return p;
}
struct rb_node *rb_prev(const struct rb_node *n)
{
    struct rb_node *p;
    if (n->rb_left) { p = n->rb_left; while (p->rb_right) p = p->rb_right; return p; }
    while ((p = rb_parent(n)) && n == p->rb_left) n = p;
    return p;
}
void rb_replace_node(struct rb_node *o, struct rb_node *n, struct rb_root *r)
{
    *n = *o;
    put_at(o, n, rb_parent(o), r);
    if (n->rb_left) set_parent(n->rb_left, n);
    if (n->rb_right) set_parent(n->rb_right, n);
}

/* ------------------------------------------------------------ radix tree */
struct rent { struct rb_node n; unsigned long i; void *item; };
static struct rent *rfind(const struct radix_tree_root *r, unsigned long i, int next)
{
    struct rent *best = 0;
    for (struct rb_node *n = r->t.rb_node; n;) {
        struct rent *e = rb_entry(n, struct rent, n);
        if (e->i == i) return e;
        if (e->i > i) { best = e; n = n->rb_left; } else n = n->rb_right;
    }
    return next ? best : 0;
}
int radix_tree_insert(struct radix_tree_root *r, unsigned long i, void *item)
{
    struct rb_node **l = &r->t.rb_node, *p = 0;
    while (*l) {
        struct rent *e = rb_entry(p = *l, struct rent, n);
        if (e->i == i) return -LX_EEXIST;
        l = i < e->i ? &p->rb_left : &p->rb_right;
    }
    struct rent *e = lx_plain_alloc(sizeof *e);
    if (!e) return -LX_ENOMEM;
    e->i = i;
    e->item = item;
    rb_link_node(&e->n, p, l);
    rb_insert_color(&e->n, &r->t);
    return 0;
}
void *radix_tree_lookup(const struct radix_tree_root *r, unsigned long i) { struct rent *e = rfind(r, i, 0); return e ? e->item : 0; }
void *radix_tree_delete(struct radix_tree_root *r, unsigned long i)
{
    struct rent *e = rfind(r, i, 0);
    if (!e) return 0;
    void *x = e->item;
    rb_erase(&e->n, &r->t);
    lx_plain_free(e);
    return x;
}
void **lx_radix_from(struct radix_tree_root *r, struct radix_tree_iter *it, unsigned long from)
{
    struct rent *e = rfind(r, from, 1);
    if (!e) return 0;
    it->index = e->i;
    return &e->item;
}

/* ------------------------------------------------------------ heap sort */
static void swap_bytes(void *a, void *b, int n) { char *x = a, *y = b; while (n--) { char t = *x; *x++ = *y; *y++ = t; } }
void sort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *), void (*swp)(void *, void *, int))
{
    char *b = base;
    if (n < 2) return;
    if (!swp) swp = swap_bytes;
    for (size_t start = n / 2, end = n; end > 1;) {
        if (start) start--;
        else { end--; swp(b, b + end * size, (int)size); }
        for (size_t p = start, c; (c = 2 * p + 1) < end; p = c) {
            if (c + 1 < end && cmp(b + c * size, b + (c + 1) * size) < 0) c++;
            if (cmp(b + p * size, b + c * size) >= 0) break;
            swp(b + p * size, b + c * size, (int)size);
        }
    }
}

/* any good mix does: nothing outside sees these numbers */
u32 jhash(const void *key, u32 len, u32 seed)
{
    const u8 *k = key;
    u64 h = 0xcbf29ce484222325ull ^ seed;
    while (len--) h = (h ^ *k++) * 0x100000001b3ull;
    h ^= h >> 32;
    h *= 0x9E3779B97F4A7C15ull;
    return (u32)(h >> 32);
}
