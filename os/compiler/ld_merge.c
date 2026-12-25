/* ld_merge.c -- SHF_MERGE sections, merged the way GNU ld 2.47 (BFD's
 * merge.c) does it, so the bytes come out the same:
 *
 * - Sections are grouped by (MERGE|STRINGS flags, entsize, alignment,
 *   output section); a section with relocations, no contents or a size that
 *   is not a multiple of entsize is left alone.
 * - Each section is cut into blobs: strings up to and including their NUL
 *   (every padding zero is an empty string of its own), or entsize-byte
 *   constants.  A blob's alignment is the lowest set bit of its offset,
 *   capped at the section's alignment.  Equal blobs share one entry, which
 *   keeps the place of its first occurrence and the largest alignment.
 * - String groups then share tails: the entries are sorted by their
 *   reversed bytes (glibc's merge sort, BFD's comparators) and a string
 *   that ends another one (with compatible alignment) points into it.
 * - The kept entries are laid out in first-occurrence order, each at its
 *   alignment, all in the group's first section; the other sections of the
 *   group become empty and take no space.  The total is padded to the
 *   section alignment when every input's size is a multiple of it.
 * - An offset into an input section maps to the blob containing it. */
#include "ld.h"

static MGroup *groups;

static u64 lowbit(u64 x)
{
    return x & ((u64)0 - x);
}

static u32 blob_hash(const u8 *p, u32 n)
{
    u32 h = 2166136261u, i;
    for (i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void table_grow(MGroup *g)
{
    u32 nc = g->tcap ? g->tcap * 2 : 1024, i;
    MEnt **nt = (MEnt **)xalloc(sizeof(MEnt *) * nc);
    for (i = 0; i < g->tcap; i++) {
        MEnt *e = g->table[i];
        u32 k;
        if (!e) continue;
        k = e->hash & (nc - 1);
        while (nt[k]) k = (k + 1) & (nc - 1);
        nt[k] = e;
    }
    g->table = nt;
    g->tcap = nc;
}

static MEnt *lookup(MGroup *g, const u8 *p, u32 len, u32 alignment)
{
    u32 h = blob_hash(p, len), k;
    MEnt *e;
    if ((g->count + 1) * 2 > g->tcap) table_grow(g);
    k = h & (g->tcap - 1);
    while ((e = g->table[k]) != 0) {
        if (e->hash == h && e->len == len && !xmemcmp(e->str, p, len)) {
            if (e->alignment < alignment) e->alignment = alignment;
            return e;
        }
        k = (k + 1) & (g->tcap - 1);
    }
    e = (MEnt *)xalloc(sizeof(MEnt));
    e->str = p;
    e->len = len;
    e->hash = h;
    e->alignment = alignment;
    g->table[k] = e;
    g->count++;
    if (g->last) g->last->next = e;
    else g->first = e;
    g->last = e;
    return e;
}

static int mergeable(ISec *s)
{
    u64 align = s->align;
    if (!(s->flags & SHF_MERGE) || !s->out || s->discard) return 0;
    if (!s->size || !s->entsize || !s->data) return 0;
    if (s->nrela) return 0;
    if (s->size % s->entsize) return 0;
    if ((s->entsize < align && ((s->entsize & (s->entsize - 1)) || !(s->flags & SHF_STRINGS))) ||
        (s->entsize > align && (s->entsize & (align - 1))))
        return 0;
    return 1;
}

static void record(MGroup *g, ISec *s)
{
    const u8 *p = s->data, *end = s->data + s->size;
    u64 mask = s->align - 1, cap = 16;
    int strings = (g->flags & SHF_STRINGS) != 0;
    s->mapofs = (u64 *)xalloc(sizeof(u64) * cap);
    s->mapent = (MEnt **)xalloc(sizeof(MEnt *) * cap);
    s->nmap = 0;
    while (p < end) {
        u64 ofs = (u64)(p - s->data);
        u64 ea = lowbit(ofs);
        u32 len;
        MEnt *e;
        if (!ea || ea > mask) ea = mask + 1;
        if (strings) {
            const u8 *q = p;
            u64 es = g->entsize;
            if (es == 1) {
                while (q < end && *q) q++;
                len = (u32)(q - p) + 1;
                if (q >= end) len = (u32)(end - p);   /* no terminator: up to the end */
            } else {
                for (;;) {
                    u64 k, zero = 1;
                    if (q + es > end) { q = end; break; }
                    for (k = 0; k < es; k++) if (q[k]) zero = 0;
                    q += es;
                    if (zero) break;
                }
                len = (u32)(q - p);
            }
        } else {
            len = (u32)g->entsize;
        }
        e = lookup(g, p, len, (u32)ea);
        if (s->nmap == cap) {
            u64 nc = cap * 2;
            s->mapofs = (u64 *)xgrow(s->mapofs, 8 * cap, 8 * nc);
            s->mapent = (MEnt **)xgrow(s->mapent, sizeof(MEnt *) * cap, sizeof(MEnt *) * nc);
            cap = nc;
        }
        s->mapofs[s->nmap] = ofs;
        s->mapent[s->nmap] = e;
        s->nmap++;
        p += len;
    }
}

/* ---- BFD's comparators (lengths without the terminator) ---- */
static int strrevcmp(MEnt *A, MEnt *B)
{
    u32 la = A->len, lb = B->len;
    const u8 *s = A->str + la, *t = B->str + lb;
    u32 l = la < lb ? la : lb;
    while (l) {
        s--;
        t--;
        if (*s != *t) return (int)*s - (int)*t;
        l--;
    }
    return (int)la - (int)lb;
}

static int strrevcmp_align(MEnt *A, MEnt *B)
{
    u32 la = A->len, lb = B->len;
    const u8 *s = A->str + la, *t = B->str + lb;
    u32 l = la < lb ? la : lb;
    int tail = (int)(la & (A->alignment - 1)) - (int)(lb & (A->alignment - 1));
    if (tail) return tail;
    while (l) {
        s--;
        t--;
        if (*s != *t) return (int)*s - (int)*t;
        l--;
    }
    return (int)la - (int)lb;
}

static int use_align_cmp;

static int ecmp(MEnt *a, MEnt *b)
{
    return use_align_cmp ? strrevcmp_align(a, b) : strrevcmp(a, b);
}

/* glibc's qsort: a top-down merge sort, the left run wins ties */
static void msort(MEnt **b, u64 n, MEnt **tmp)
{
    u64 n1, n2, i = 0, k;
    MEnt **b1, **b2;
    if (n <= 1) return;
    n1 = n / 2;
    n2 = n - n1;
    b1 = b;
    b2 = b + n1;
    msort(b1, n1, tmp);
    msort(b2, n2, tmp);
    while (n1 > 0 && n2 > 0) {
        if (ecmp(*b1, *b2) <= 0) { tmp[i++] = *b1++; n1--; }
        else { tmp[i++] = *b2++; n2--; }
    }
    for (k = 0; k < n1; k++) tmp[i++] = b1[k];
    for (k = 0; k < i; k++) b[k] = tmp[k];
}

static int is_suffix(MEnt *A, MEnt *B)
{
    if (A->len <= B->len) return 0;
    return !xmemcmp(A->str + (A->len - B->len), B->str, B->len);
}

static void merge_strings(MGroup *g)
{
    MEnt **arr, **tmp, *e;
    u64 n = 0, i;
    u32 alignment = 0;
    for (e = g->first; e; e = e->next) n++;
    arr = (MEnt **)xalloc(sizeof(MEnt *) * (n + 1));
    tmp = (MEnt **)xalloc(sizeof(MEnt *) * (n + 1));
    n = 0;
    for (e = g->first; e; e = e->next) {
        if (!e->alignment) continue;
        arr[n++] = e;
        e->len -= (u32)g->entsize;
        if (alignment != e->alignment) {
            if (alignment == 0) alignment = e->alignment;
            else alignment = 0xffffffffu;
        }
    }
    use_align_cmp = alignment != 0xffffffffu && alignment > g->entsize;
    if (n) {
        MEnt *cur;
        msort(arr, n, tmp);
        i = n - 1;
        cur = arr[i];
        cur->len += (u32)g->entsize;
        while (i > 0) {
            MEnt *c;
            i--;
            c = arr[i];
            c->len += (u32)g->entsize;
            if (cur->alignment >= c->alignment && !((cur->len - c->len) & (c->alignment - 1)) && is_suffix(cur, c)) {
                c->suffix = cur;
                c->alignment = 0;
            } else {
                cur = c;
            }
        }
    }
}

static void layout_group(MGroup *g)
{
    MEnt *e;
    u64 size = 0, pad = 0;
    int i;
    if (g->flags & SHF_STRINGS) merge_strings(g);
    for (e = g->first; e; e = e->next) {
        if (!e->alignment) continue;
        size = (size + e->alignment - 1) & ~((u64)e->alignment - 1);
        e->index = size;
        size += e->len;
    }
    /* suffixes point into their string (chains resolve in order: a
     * suffix's target is always a kept entry) */
    for (e = g->first; e; e = e->next) {
        MEnt *t = e;
        u64 delta = 0;
        if (e->alignment) continue;
        while (!t->alignment && t->suffix) {
            delta += t->suffix->len - t->len;
            t = t->suffix;
        }
        e->index = t->index + delta;
    }
    /* when every input's size is a multiple of its alignment, so is the
     * merged one */
    pad = g->align;
    for (i = 0; i < g->nsecs; i++)
        if (g->secs[i]->rawsize & (g->secs[i]->align - 1)) pad = 0;
    if (pad > 1) size = (size + pad - 1) / pad * pad;
    g->repr = g->first ? g->secs[0] : 0;
    for (i = 0; i < g->nsecs; i++) {
        ISec *s = g->secs[i];
        s->repr = g->repr;
        if (s == g->repr) s->size = size;
        else { s->size = 0; s->excluded = 1; }
    }
}

void merge_sections(void)
{
    int fi, k;
    MGroup *g, **tail = &groups;
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++) {
            ISec *s = &f->secs[k];
            u64 fl;
            if (!mergeable(s)) continue;
            fl = s->flags & (SHF_MERGE | SHF_STRINGS);
            for (g = groups; g; g = g->next)
                if (g->flags == fl && g->entsize == s->entsize && g->align == s->align && g->out == s->out) break;
            if (!g) {
                g = (MGroup *)xalloc(sizeof(MGroup));
                g->flags = fl;
                g->entsize = s->entsize;
                g->align = s->align;
                g->out = s->out;
                *tail = g;
                tail = &g->next;
            }
            if (g->nsecs == g->capsecs) {
                int nc = g->capsecs ? g->capsecs * 2 : 8;
                g->secs = (ISec **)xgrow(g->secs, sizeof(ISec *) * (u64)g->capsecs, sizeof(ISec *) * (u64)nc);
                g->capsecs = nc;
            }
            g->secs[g->nsecs++] = s;
            s->mg = g;
        }
    }
    for (g = groups; g; g = g->next) {
        int i;
        for (i = 0; i < g->nsecs; i++) record(g, g->secs[i]);
        layout_group(g);
    }
}

u64 merge_offset(ISec **psec, u64 offset)
{
    ISec *s = *psec;
    u64 lo, hi;
    if (!s->mg) return offset;
    *psec = s->repr;
    if (!s->nmap) return 0;
    if (offset >= s->rawsize) {
        u64 k = s->nmap - 1;
        if (offset > s->rawsize) ld_error(s->file->name, ": access beyond the end of merged section ", s->name);
        return s->mapent[k]->index + (offset - s->mapofs[k]);
    }
    /* the last blob starting at or before offset */
    lo = 0;
    hi = s->nmap;
    while (hi - lo > 1) {
        u64 mid = (lo + hi) / 2;
        if (s->mapofs[mid] <= offset) lo = mid;
        else hi = mid;
    }
    return s->mapent[lo]->index + (offset - s->mapofs[lo]);
}

void merge_fill(ISec *repr, u8 *out)
{
    MEnt *e;
    if (!repr->mg) return;
    for (e = repr->mg->first; e; e = e->next)
        if (e->alignment) xmemcpy(out + e->index, e->str, e->len);
}
