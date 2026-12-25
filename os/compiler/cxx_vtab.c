/* cxx_vtab.c -- virtual functions: the slots of a class's virtual table, the
 * final overriders, the virtual table group (primary and secondary tables, virtual base
 * and virtual call offsets), the tables a constructor uses while its object is a base of
 * something bigger (the VTT), and the thunks.
 *
 * The Itanium C++ ABI, 2.5 and 2.6.  A class's subobjects are a tree (CxSub) in the
 * order of the inheritance graph; a virtual base is one node several others point to.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

typedef struct CxSub CxSub;
typedef struct CxTree CxTree;
struct CxSub {
    CxClass *cls;
    CxSub   *up;                /* whose base it is (a virtual base: the first one met) */
    CxSub  **b;                 /* its bases, as in cls->bases */
    int      virt;
    long long off;              /* from the start of the tree's root */
    CxSub   *next;              /* the order of the inheritance graph */
    CxTree  *t;
};
struct CxTree { CxSub *root, *tail; CxSub **vb; int nvb; CxClass *most; long long base; };


/* ------------------------------------------------------------------ */
/* the tree of c, whose virtual bases lie where most has them; c itself is at base in most */
static CxSub *vsub(CxTree *t, CxClass *c)
{
    for (int i = 0; i < t->nvb; i++) if (t->vb[i]->cls == c) return t->vb[i];
    return 0;
}
static long long vb_off(CxClass *most, CxClass *v)
{
    for (int i = 0; i < most->nvb; i++) if (most->vb[i].cls == v) return most->vb[i].off;
    return 0;
}
static CxSub *grow(CxTree *t, CxClass *c, CxSub *up, int virt, long long off)
{
    CxSub *s = (CxSub *)zalloc(sizeof(CxSub));
    s->cls = c; s->up = up; s->virt = virt; s->off = off; s->t = t;
    if (t->tail) t->tail->next = s; else t->root = s;
    t->tail = s;
    if (virt) t->vb[t->nvb++] = s;
    s->b = (CxSub **)zalloc((uint32_t)(c->nbases + 1) * (uint32_t)sizeof(CxSub *));
    for (int i = 0; i < c->nbases; i++) {
        CxBase *b = &c->bases[i];
        if (b->virt) {
            CxSub *v = vsub(t, b->cls);
            s->b[i] = v ? v : grow(t, b->cls, s, 1, vb_off(t->most, b->cls) - t->base);
        } else s->b[i] = grow(t, b->cls, s, 0, off + b->off);
    }
    return s;
}
static CxTree *tree_of(CxClass *c, CxClass *most, long long base)
{
    if (c == most && c->tree) return c->tree;
    CxTree *t = (CxTree *)zalloc(sizeof(CxTree));
    t->most = most; t->base = base;
    t->vb = (CxSub **)zalloc((uint32_t)(c->nvb + 1) * (uint32_t)sizeof(CxSub *));
    grow(t, c, 0, 0, 0);
    if (c == most) c->tree = t;
    return t;
}
/* the primary base of s, where it is in this tree (a virtual one can be elsewhere: s has lost it) */
static CxSub *primary_of(CxSub *s)
{
    CxClass *p = s->cls->primary;
    if (!p) return 0;
    if (s->cls->primary_virt) return vsub(s->t, p);
    for (int i = 0; i < s->cls->nbases; i++) if (s->b[i]->cls == p && !s->cls->bases[i].virt) return s->b[i];
    return 0;
}
/* a virtual base that shares its virtual pointer with a class it is the primary base of */
static int shared(CxSub *v)
{
    for (CxSub *s = v->t->root; s; s = s->next) if (s != v && s->off == v->off && s->cls->primary_virt && s->cls->primary == v->cls) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* final overriders */
static int reaches(CxSub *t, CxSub *s)                  /* s is t or a base of it */
{
    if (t == s) return 1;
    for (int i = 0; i < t->cls->nbases; i++) if (reaches(t->b[i], s)) return 1;
    return 0;
}
static CxSym *declares(CxClass *c, CxSym *g)            /* c's own function that is g or overrides it */
{
    CxBind *b = cx_find_here(c->scope, g->name);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) if (x->kind == CS_FUNC && (x->fl & SF_VIRTUAL) && cx_overrides(x, g)) return x;
    return 0;
}
typedef struct { CxSub *s; CxSym *f; } Over;
#define MAXOVER 32
static void over_rec(CxSub *t, CxSub *s, CxSym *g, Over *o, int *n)
{
    if (!reaches(t, s)) return;
    CxSym *f = declares(t->cls, g);
    if (f) {
        for (int i = 0; i < *n; i++) if (o[i].s == t) return;
        if (*n < MAXOVER) { o[*n].s = t; o[*n].f = f; (*n)++; }
        return;
    }
    for (int i = 0; i < t->cls->nbases; i++) over_rec(t->b[i], s, g, o, n);
}
/* the final overrider in the whole object of g, a function of s; n > 1: there is none */
static Over overrider(CxSub *s, CxSym *g, int *cnt)
{
    Over o[MAXOVER];
    int n = 0;
    o[0].s = s; o[0].f = g;
    over_rec(s->t->root, s, g, o, &n);
    for (int i = 0; i < n && n > 1; i++)
        for (int j = 0; j < n; j++)
            if (i != j && reaches(o[j].s, o[i].s)) { for (int k = i; k + 1 < n; k++) o[k] = o[k + 1]; n--; i = -1; break; }
    *cnt = n;
    return o[0];
}

/* ------------------------------------------------------------------ */
/* the conversion of a covariant result from d (the overrider's) to b (what the caller of the slot expects) */
static int ret_adjust(Type *d, Type *b, long long *radj, long long *rvb)
{
    CxPath p;
    *radj = 0; *rvb = 0;
    if (d->kind != T_ptr || b->kind != T_ptr) return 0;
    CxClass *k = cx_class_of(d->ptr_to), *l = cx_class_of(b->ptr_to);
    if (!k || !l || k == l) return 0;
    if (cx_base_path(k, l, &p) != 1) return 0;
    if (p.vb) { *rvb = cx_vbase_slot(k, p.vb); *radj = p.off; return 1; }
    *radj = p.off;
    return p.off != 0;
}

/* the slots of c's primary virtual table: those of its primary base, then one for every function it
 * declares that has none there yet; a destructor takes two */
static void new_slot(CxClass *c, CxSym *f, int dtor)
{
    c->slot = (CxVSlot *)cc_grow(c->slot, c->nslot, &c->capslot, (uint32_t)sizeof(CxVSlot));
    CxVSlot *s = &c->slot[c->nslot++];
    s->fn = f; s->intro = f; s->dtor = (uint8_t)dtor;
}
void cx_class_virtuals(CxClass *c, Token *t)
{
    if (c->primary)
        for (int i = 0; i < c->primary->nslot; i++) { new_slot(c, c->primary->slot[i].fn, c->primary->slot[i].dtor); c->slot[i].intro = c->primary->slot[i].intro; }
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FUNC || !(m->fl & SF_VIRTUAL)) continue;
        int dt = m->fn->what == FN_DTOR, at = -1;
        for (int i = c->nslot - 1; i >= 0; i--) {
            CxVSlot *s = &c->slot[i];
            if (!cx_overrides(m, s->intro)) continue;
            if (dt) { at = i - 1; break; }              /* the pair ends with the deleting one */
            long long a, b;
            /* another result type that has to be adjusted: an entry of its own */
            if (at < 0 && !ret_adjust(m->type->fret, s->intro->type->fret, &a, &b)) at = i;
        }
        if (at < 0) { at = c->nslot; new_slot(c, m, dt ? 1 : 0); if (dt) new_slot(c, m, 2); }
        m->fn->vslot = at;
        c->slot[at].fn = m;
        if (dt) c->slot[at + 1].fn = m;
    }
    /* what each slot calls, seen from this class; a pure function left over makes it abstract */
    CxTree *tr = tree_of(c, c, 0);
    int n;
    for (int i = 0; i < c->nslot; i++) {
        CxSub *s = tr->root;
        while (s && !declares(s->cls, c->slot[i].intro)) s = primary_of(s);
        if (s) c->slot[i].fn = overrider(s, c->slot[i].intro, &n).f;
    }
    c->is_abstract = 0;
    for (CxSub *s = tr->root; s; s = s->next) {
        if (!s->cls->is_poly) continue;
        for (CxSym *g = s->cls->members; g; g = g->mnext) {
            if (g->kind != CS_FUNC || !(g->fl & SF_VIRTUAL)) continue;
            Over o = overrider(s, g, &n);
            if (n > 1) { cx_err(t, "no unique final overrider for '%y' in '%y'", g, c->sym); return; }
            if (o.f->fl & SF_PURE) c->is_abstract = 1;
        }
    }
}
CxSym *cx_final_overrider(CxClass *c, CxSym *f)
{
    CxTree *t = tree_of(c, c, 0);
    int n;
    for (CxSub *s = t->root; s; s = s->next) if (s->cls == f->fn->cls) return overrider(s, f, &n).f;
    return 0;
}

/* ------------------------------------------------------------------ */
/* the entries in front of the address point, from it downwards: virtual base offsets and virtual
 * call offsets, those of the primary base first */
typedef struct { CxClass *vb; CxSym *fn; CxSub *at; } Neg;
typedef struct { Neg *v; int n, cap; } Negs;
static void neg_add(Negs *l, CxClass *vb, CxSym *fn, CxSub *at)
{
    l->v = (Neg *)cc_grow(l->v, l->n, &l->cap, (uint32_t)sizeof(Neg));
    l->v[l->n].vb = vb; l->v[l->n].fn = fn; l->v[l->n].at = at;
    l->n++;
}
static void vcalls(CxSub *s, CxSub *base, Negs *l)
{
    if (s->virt && s != base) return;                   /* its own entries are there already */
    CxSub *p = primary_of(s);
    if (p) vcalls(p, base, l);
    for (CxSym *m = s->cls->members; m; m = m->mnext) {
        if (m->kind != CS_FUNC || !(m->fl & SF_VIRTUAL)) continue;
        int have = 0;
        for (int i = 0; i < l->n && !have; i++) if (l->v[i].fn && cx_overrides(l->v[i].fn, m)) have = 1;
        if (!have) neg_add(l, 0, m, s);
    }
    for (int i = 0; i < s->cls->nbases; i++) if (s->b[i] != p) vcalls(s->b[i], base, l);
}
static void negs(CxSub *s, int virt, Negs *l)
{
    CxSub *p = primary_of(s);
    if (p) negs(p, s->cls->primary_virt, l);
    for (int i = 0; i < s->cls->nvb; i++) {
        int have = 0;
        for (int k = 0; k < l->n && !have; k++) if (l->v[k].vb == s->cls->vpre[i]) have = 1;
        if (!have) neg_add(l, s->cls->vpre[i], 0, s);
    }
    if (virt) vcalls(s, s, l);
}
int cx_vbase_slot(CxClass *c, CxClass *vb)
{
    Negs l;
    l.v = 0; l.n = 0; l.cap = 0;
    negs(tree_of(c, c, 0)->root, 0, &l);
    for (int i = 0; i < l.n; i++) if (l.v[i].vb == vb) return -8 * (3 + i);
    return 0;
}
static int vcall_slot(CxClass *v, CxSym *f)
{
    Negs l;
    l.v = 0; l.n = 0; l.cap = 0;
    CxSub *r = tree_of(v, v, 0)->root;
    CxSub *p = primary_of(r);
    /* as a virtual base */
    if (p) negs(p, v->primary_virt, &l);
    for (int i = 0; i < v->nvb; i++) {
        int have = 0;
        for (int k = 0; k < l.n && !have; k++) if (l.v[k].vb == v->vpre[i]) have = 1;
        if (!have) neg_add(&l, v->vpre[i], 0, r);
    }
    vcalls(r, r, &l);
    for (int i = 0; i < l.n; i++) if (l.v[i].fn && cx_overrides(l.v[i].fn, f)) return -8 * (3 + i);
    return 0;
}

/* ------------------------------------------------------------------ */
/* the tables */
static CxVComp *comp(CxVInfo *v, int kind, long long val)
{
    v->c = (CxVComp *)cc_grow(v->c, v->n, &v->cap, (uint32_t)sizeof(CxVComp));
    CxVComp *c = &v->c[v->n++];
    c->kind = kind; c->val = val;
    return c;
}
static void slot_comp(CxSub *s, int j, CxVComp *o)
{
    CxVSlot *sl = &s->cls->slot[j];
    CxSym *g = sl->intro;
    CxSub *d = s;
    int n;
    o->fn = 0; o->adj = 0; o->vcall = 0; o->radj = 0; o->rvb = 0; o->rcov = 0; o->val = 0;
    /* the class a caller converts to: s, or the primary base that declares the function */
    while (d && !declares(d->cls, g)) { d = primary_of(d); if (d && d->off != s->off) { o->kind = VC_NONE; return; } }
    if (!d) { o->kind = VC_NONE; return; }
    Over r = overrider(d, g, &n);
    o->fn = r.f;
    if (sl->dtor && s->t->root->cls->is_abstract) { o->kind = VC_NONE; return; }
    if (r.f->fl & (SF_PURE | SF_DELETED)) { if (!sl->dtor) { o->kind = VC_PURE; return; } }
    o->kind = sl->dtor == 1 ? VC_DTOR1 : sl->dtor == 2 ? VC_DTOR0 : VC_FUNC;
    CxSub *b = d, *vb = 0;
    for (; b && b != r.s; b = b->up) if (b->virt) { vb = b; break; }
    if (vb) { o->adj = vb->off - d->off; o->vcall = vcall_slot(vb->cls, g); }
    else o->adj = r.s->off - s->off;
    if (!sl->dtor && r.f != g) o->rcov = ret_adjust(r.f->type->fret, g->type->fret, &o->radj, &o->rvb);
}
static void table(CxVInfo *v, CxSub *s)
{
    Negs l;
    l.v = 0; l.n = 0; l.cap = 0;
    negs(s, s->virt, &l);
    for (int i = l.n - 1; i >= 0; i--) {
        if (l.v[i].vb) { CxSub *b = vsub(s->t, l.v[i].vb); comp(v, VC_VBASE, (b ? b->off : 0) - s->off); }
        else { int n; Over o = overrider(l.v[i].at, l.v[i].fn, &n); comp(v, VC_VCALL, o.s->off - s->off); }
    }
    comp(v, VC_TOP, -s->off);
    comp(v, VC_RTTI, 0);
    for (CxSub *d = s; d && d->off == s->off; d = primary_of(d)) {
        v->pt = (CxVPoint *)cc_grow(v->pt, v->npt, &v->cappt, (uint32_t)sizeof(CxVPoint));
        CxVPoint *p = &v->pt[v->npt++];
        p->cls = d->cls; p->off = d->off; p->idx = v->n; p->virt = d->virt;
    }
    for (int j = 0; j < s->cls->nslot; j++) {
        CxVComp c;
        slot_comp(s, j, &c);
        *comp(v, 0, 0) = c;
    }
}
static int via_virtual(CxSub *s) { for (; s; s = s->up) if (s->virt) return 1; return 0; }
static void group(CxVInfo *v, CxSub *s, int ctor)
{
    if (!s->cls->dyn) return;
    /* a constructor's table has only what depends on the object around */
    if (ctor && !s->cls->nvb && !via_virtual(s)) return;
    if (!(s->up && !s->virt && primary_of(s->up) == s)) table(v, s);
    for (int i = 0; i < s->cls->nbases; i++) if (!s->cls->bases[i].virt) group(v, s->b[i], ctor);
}
static CxVInfo *whole(CxTree *t, int ctor)
{
    CxVInfo *v = (CxVInfo *)zalloc(sizeof(CxVInfo));
    group(v, t->root, ctor);
    for (int i = 0; i < t->nvb; i++) if (t->vb[i]->cls->dyn && !shared(t->vb[i])) group(v, t->vb[i], ctor);
    return v;
}
CxVInfo *cx_vtable(CxClass *c)
{
    if (!c->vi) c->vi = whole(tree_of(c, c, 0), 0);
    return c->vi;
}
typedef struct CtorVt CtorVt;
struct CtorVt { CxClass *base, *most; long long off; CxVInfo *v; CtorVt *next; };
static CtorVt *ctorvts;
CxVInfo *cx_ctor_vtable(CxClass *base, long long off, CxClass *most)
{
    for (CtorVt *c = ctorvts; c; c = c->next) if (c->base == base && c->most == most && c->off == off) return c->v;
    CtorVt *c = (CtorVt *)zalloc(sizeof(CtorVt));
    c->base = base; c->most = most; c->off = off;
    c->v = whole(tree_of(base, most, off), 1);
    c->next = ctorvts;
    ctorvts = c;
    return c->v;
}
int cx_vpoint(CxVInfo *v, CxClass *c, long long off)
{
    for (int i = 0; i < v->npt; i++) if (v->pt[i].cls == c && v->pt[i].off == off) return v->pt[i].idx;
    return -1;
}

/* ------------------------------------------------------------------ */
/* the VTT: 1. the primary virtual pointer, 2. the VTTs of the direct non-virtual bases that have
 * virtual bases, 3. the secondary virtual pointers, 4. (the complete class only) the VTTs of the
 * virtual bases */
typedef struct { CxClass *cls; long long off, in; CxClass *vb; int at; } Sec;   /* a secondary pointer: what lowering needs */
typedef struct SecList { CxClass *c; Sec *v; int n, cap; struct SecList *next; } SecList;
static SecList *seclists;

static void vtt_ent(CxVtt *v, CxClass *in, long long inoff, int idx)
{
    v->e = (CxVttEnt *)cc_grow(v->e, v->n, &v->cap, (uint32_t)sizeof(CxVttEnt));
    CxVttEnt *e = &v->e[v->n++];
    e->in = in; e->inoff = inoff; e->idx = idx;
}
static void vtt_build(CxVtt *v, CxClass *most, CxClass *k, long long koff, int top, SecList *sl)
{
    CxTree *t = tree_of(k, most, koff);
    CxVInfo *g = k == most ? cx_vtable(k) : cx_ctor_vtable(k, koff, most);
    CxClass *in = k == most ? 0 : k;
    vtt_ent(v, in, koff, cx_vpoint(g, k, 0));
    for (int i = 0; i < k->nbases; i++) {
        CxClass *b = k->bases[i].cls;
        if (k->bases[i].virt || !b->nvb) continue;
        if (top) {
            v->s = (CxVttSub *)cc_grow(v->s, v->ns, &v->caps, (uint32_t)sizeof(CxVttSub));
            v->s[v->ns].cls = b; v->s[v->ns].virt = 0; v->s[v->ns++].at = v->n;
        }
        vtt_build(v, most, b, koff + k->bases[i].off, 0, 0);
    }
    for (CxSub *s = t->root->next; s; s = s->next) {
        if (!s->cls->dyn || (!s->cls->nvb && !via_virtual(s))) continue;
        if (!s->virt && primary_of(s->up) == s) continue;
        if (sl) {
            sl->v = (Sec *)cc_grow(sl->v, sl->n, &sl->cap, (uint32_t)sizeof(Sec));
            Sec *x = &sl->v[sl->n++];
            CxSub *vb = s;
            while (vb && !vb->virt) vb = vb->up;
            x->cls = s->cls; x->off = s->off; x->vb = vb ? vb->cls : 0; x->in = vb ? s->off - vb->off : s->off; x->at = v->n;
        }
        vtt_ent(v, in, koff, cx_vpoint(g, s->cls, s->off));
    }
    if (top)
        for (int i = 0; i < k->nvb; i++) {
            CxClass *b = k->vpre[i];
            if (!b->nvb) continue;
            v->s = (CxVttSub *)cc_grow(v->s, v->ns, &v->caps, (uint32_t)sizeof(CxVttSub));
            v->s[v->ns].cls = b; v->s[v->ns].virt = 1; v->s[v->ns++].at = v->n;
            vtt_build(v, most, b, vb_off(most, b), 0, 0);
        }
}
CxVtt *cx_vtt(CxClass *c)
{
    if (c->vttl) return c->vttl;
    SecList *l = (SecList *)zalloc(sizeof(SecList));
    l->c = c;
    l->next = seclists;
    seclists = l;
    c->vttl = (CxVtt *)zalloc(sizeof(CxVtt));
    vtt_build(c->vttl, c, c, 0, 1, l);
    return c->vttl;
}
int cx_vtt_sub(CxClass *c, CxClass *base, int virt)
{
    CxVtt *v = cx_vtt(c);
    for (int i = 0; i < v->ns; i++) if (v->s[i].cls == base && v->s[i].virt == virt) return v->s[i].at;
    return -1;
}

int cx_vptrs(CxClass *c, CxVptr **out)
{
    CxTree *t = tree_of(c, c, 0);
    CxVInfo *g = cx_vtable(c);
    CxVptr *v = 0;
    int n = 0, cap = 0;
    SecList *l = 0;
    if (c->nvb) { cx_vtt(c); for (l = seclists; l && l->c != c; l = l->next) { } }
    for (CxSub *s = t->root; s; s = s->next) {
        if (!s->cls->dyn) continue;
        if (s->up && !s->virt && primary_of(s->up) == s) continue;
        int sh = s->virt && shared(s), vtt = s == t->root && c->nvb ? 0 : -1;
        if (l) for (int i = 0; i < l->n; i++) if (l->v[i].cls == s->cls && l->v[i].off == s->off) vtt = l->v[i].at;
        v = (CxVptr *)cc_grow(v, n, &cap, (uint32_t)sizeof(CxVptr));
        CxVptr *p = &v[n++];
        CxSub *vb = s;
        while (vb && !vb->virt) vb = vb->up;
        p->off = s->off;
        p->vb = vb ? vb->cls : 0;
        p->in = vb ? s->off - vb->off : s->off;
        p->idx = sh ? -1 : cx_vpoint(g, s->cls, s->off);        /* the complete object sets it once */
        p->vtt = vtt;
    }
    *out = v;
    return n;
}

/* ------------------------------------------------------------------ */
/* the thunks of f: they are made where f is, so all that any table of a class derived from f's can ask
 * for.  A virtual one (through a virtual call offset) is the same for all of them. */
int cx_thunks(CxSym *f, int dtor, CxVComp **out)
{
    CxClass *c = f->fn->cls;
    CxVComp *v = 0;
    int n = 0, cap = 0;
    *out = 0;
    if (!c || !(f->fl & SF_VIRTUAL) || !c->nbases || (f->fl & SF_PURE && !dtor)) return 0;
    CxTree *t = tree_of(c, c, 0);
    for (CxSub *s = t->root; s; s = s->next) {
        if (!s->cls->is_poly) continue;
        for (int j = 0; j < s->cls->nslot; j++) {
            CxVComp k;
            if (s->cls->slot[j].dtor != dtor || !cx_overrides(f, s->cls->slot[j].intro)) continue;
            slot_comp(s, j, &k);
            if (k.fn != f || k.kind == VC_PURE || (!k.adj && !k.vcall && !k.rcov)) continue;
            int have = 0;
            for (int i = 0; i < n; i++) if (v[i].adj == k.adj && v[i].vcall == k.vcall && v[i].rcov == k.rcov && v[i].radj == k.radj && v[i].rvb == k.rvb) have = 1;
            if (have) continue;
            v = (CxVComp *)cc_grow(v, n, &cap, (uint32_t)sizeof(CxVComp));
            v[n++] = k;
        }
    }
    *out = v;
    return n;
}
