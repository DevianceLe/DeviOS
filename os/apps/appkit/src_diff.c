/* src_diff.c -- what is different between two texts, line by line, and a three-way merge (src.h).  The same merge takes a
 * change back (base: after it, theirs: before it) and brings it to a newer original (base: before it, theirs: after it). */
#include "src.h"

struct ln { const char *s; uint32_t n, h; };
static struct ln *lines(const char *t, size_t n, int *count)
{
    int k = 0;
    for (size_t i = 0; i < n; i++) k += t[i] == '\n';
    struct ln *v = kmalloc((size_t)(k + 2) * sizeof *v);
    k = 0;
    for (const char *p = t, *e = t + n; v && p < e; k++) {
        const char *z = memchr(p, '\n', (size_t)(e - p));
        z = z ? z + 1 : e;
        v[k].s = p;
        v[k].n = (uint32_t)(z - p);
        uint32_t h = 2166136261u;
        for (const char *q = p; q < z; q++) h = (h ^ (uint8_t)*q) * 16777619u;
        v[k].h = h;
        p = z;
    }
    *count = k;
    return v;
}
static int eq(const struct ln *a, const struct ln *b) { return a->h == b->h && a->n == b->n && !memcmp(a->s, b->s, a->n); }

/* m[i]: the line of b that a's line i is, -1 none.  Myers, from both ends in; beyond DMAX differences the middle counts as all new */
#define DMAX 3000
static int match(const struct ln *a, int an, const struct ln *b, int bn, int *m)
{
    int s = 0, e = 0;
    for (int i = 0; i < an; i++) m[i] = -1;
    while (s < an && s < bn && eq(&a[s], &b[s])) { m[s] = s; s++; }
    while (e < an - s && e < bn - s && eq(&a[an - 1 - e], &b[bn - 1 - e])) { m[an - 1 - e] = bn - 1 - e; e++; }
    int n = an - s - e, k2 = bn - s - e, max = KMIN(n + k2, DMAX);
    if (!n || !k2) return 0;
    a += s;
    b += s;
    int *v = kzalloc((size_t)(2 * max + 3) * sizeof *v), **tr = kzalloc((size_t)(max + 1) * sizeof *tr), d, k, x, y, done = 0;
    if (!v || !tr) { kmfree(v); kmfree(tr); return -ENOMEM; }
    int *z = v + max + 1;
    for (d = 0; d <= max && !done; d++) {
        if (!(tr[d] = kmalloc((size_t)(2 * d + 3) * sizeof(int)))) break;
        memcpy(tr[d], z - d - 1, (size_t)(2 * d + 3) * sizeof(int));
        for (k = -d; k <= d; k += 2) {
            x = k == -d || (k != d && z[k - 1] < z[k + 1]) ? z[k + 1] : z[k - 1] + 1;
            y = x - k;
            while (x < n && y < k2 && eq(&a[x], &b[y])) x++, y++;
            z[k] = x;
            if (x >= n && y >= k2) { done = 1; break; }
        }
    }
    if (done) {
        x = n;
        y = k2;
        for (d--; d >= 0; d--) {
            int *w = tr[d] + d + 1, px, py;
            k = x - y;
            int pk = k == -d || (k != d && w[k - 1] < w[k + 1]) ? k + 1 : k - 1;
            px = d ? w[pk] : 0;
            py = d ? px - pk : 0;
            while (x > px && y > py && x > 0 && y > 0 && eq(&a[x - 1], &b[y - 1])) { x--; y--; m[s + x] = s + y; }
            x = px;
            y = py;
        }
    }
    for (int i = 0; i <= max && tr[i]; i++) kmfree(tr[i]);
    kmfree(tr);
    kmfree(v);
    return 0;
}

struct buf { char *p; size_t n, cap; int bad; };
static void add(struct buf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) { char *m = krealloc(b->p, b->cap = b->cap * 2 + n + 4096); if (!m) { b->bad = 1; return; } b->p = m; }
    memcpy(b->p + b->n, s, n);
    b->p[b->n += n] = 0;
}
static void adds(struct buf *b, const struct ln *l, int from, int to) { for (; from < to; from++) add(b, l[from].s, l[from].n); }
static void mark(struct buf *b, const char *m, const char *who)
{
    if (b->n && b->p[b->n - 1] != '\n') add(b, "\n", 1);
    add(b, m, 7);
    if (who) { add(b, " ", 1); add(b, who, strlen(who)); }
    add(b, "\n", 1);
}
static int range_eq(const struct ln *a, int a0, int a1, const struct ln *b, int b0, int b1)
{
    if (a1 - a0 != b1 - b0) return 0;
    for (; a0 < a1; a0++, b0++) if (!eq(&a[a0], &b[b0])) return 0;
    return 1;
}

/* the same number of lines, and none of them changed by both: they only stand beside each other */
static int beside(const struct ln *b, int i, int j, const struct ln *y, int o, int oe, const struct ln *z, int t, int te)
{
    if (oe - o != j - i || te - t != j - i) return 0;
    for (int k = 0; k < j - i; k++) if (!eq(&b[i + k], &y[o + k]) && !eq(&b[i + k], &z[t + k]) && !eq(&y[o + k], &z[t + k])) return 0;
    return 1;
}

/* kmalloc'd; 0: no memory */
char *merge3(const char *bt, size_t bn, const char *ot, size_t on, const char *tt, size_t tn, size_t *rn, int *clashes, const char *ours, const char *theirs)
{
    int nb, no, nt, i = 0, o = 0, t = 0;
    struct ln *b = lines(bt, bn, &nb), *y = lines(ot, on, &no), *z = lines(tt, tn, &nt);
    int *mo = kmalloc((size_t)(nb + 1) * sizeof(int)), *mt = kmalloc((size_t)(nb + 1) * sizeof(int));
    struct buf r = { 0 };
    *clashes = 0;
    if (!b || !y || !z || !mo || !mt || match(b, nb, y, no, mo) || match(b, nb, z, nt, mt)) r.bad = 1;
    while (!r.bad && (i < nb || o < no || t < nt)) {
        if (i < nb && mo[i] == o && mt[i] == t) { add(&r, y[o].s, y[o].n); i++; o++; t++; continue; }      /* all three */
        int j = i;                                           /* up to the next line that all three have */
        while (j < nb && !(mo[j] >= o && mt[j] >= t)) j++;
        int oe = j < nb ? mo[j] : no, te = j < nb ? mt[j] : nt;
        if (range_eq(b, i, j, y, o, oe)) adds(&r, z, t, te);
        else if (range_eq(b, i, j, z, t, te) || range_eq(y, o, oe, z, t, te)) adds(&r, y, o, oe);
        else if (beside(b, i, j, y, o, oe, z, t, te)) for (int k = 0; k < j - i; k++) {
            const struct ln *l = eq(&b[i + k], &y[o + k]) ? &z[t + k] : &y[o + k];
            add(&r, l->s, l->n);
        } else {
            ++*clashes;
            mark(&r, "<<<<<<<", ours);
            adds(&r, y, o, oe);
            mark(&r, "=======", 0);
            adds(&r, z, t, te);
            mark(&r, ">>>>>>>", theirs);
        }
        i = j; o = oe; t = te;
    }
    kmfree(b); kmfree(y); kmfree(z); kmfree(mo); kmfree(mt);
    if (r.bad) { kmfree(r.p); return 0; }
    if (!r.p) r.p = kzalloc(1);
    *rn = r.n;
    return r.p;
}

static int shown, most;
static void one(char c, const struct ln *l)
{
    if (++shown == most + 1) say("(more is different: the rest is left out)");
    if (shown <= most) say("%c%.*s", c, (int)KMIN(l->n - (l->n && l->s[l->n - 1] == '\n'), 240u), l->s);
}

int diff_say(const char *name, const char *at, size_t an, const char *bt, size_t bn, int max)
{
    int na, nb, k = 0, i = 0, j = 0;
    struct ln *a = lines(at, an, &na), *b = lines(bt, bn, &nb);
    int *m = kmalloc((size_t)(na + 1) * sizeof(int));
    shown = 0;
    most = max;
    if (a && b && m && !match(a, na, b, nb, m)) {
        while (i < na || j < nb) {
            if (i < na && m[i] == j) { i++; j++; continue; }
            int i1 = i, j1;
            while (i1 < na && m[i1] < 0) i1++;
            j1 = i1 < na ? m[i1] : nb;
            if (!k) say("--- %s", name);
            say("@@ line %d", j + 1);
            for (int c = KMAX(j - 2, 0); c < j; c++) one(' ', &b[c]);
            k += i1 - i + j1 - j;
            for (; i < i1; i++) one('-', &a[i]);
            for (; j < j1; j++) one('+', &b[j]);
            for (int c = j; c < KMIN(j + 2, nb) && i + c - j < na && m[i + c - j] == c; c++) one(' ', &b[c]);
        }
    }
    kmfree(a); kmfree(b); kmfree(m);
    return k;
}
