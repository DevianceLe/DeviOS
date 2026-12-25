/* cxx_name.c -- names in C++: unqualified, qualified, member and argument-
 * dependent lookup, access, and the parsing of A::B::name.  See cxx.h. */
#include "cxx.h"

/* ------------------------------------------------------------------ */
/* what a lookup may see */
CxSym *cx_strip_using(CxSym *s)
{
    while (s && s->kind == CS_USING) s = s->under;
    return s;
}
/* two-phase lookup: a body parsed later than it stands (a member function, a
 * template) does not see what was declared after it */
static int seen(CxSym *s)
{
    if (s->fl & SF_HIDDEN) return 0;
    return !cx_limit || s->seq <= cx_limit || !s->scope || s->scope->kind != SC_NS;
}
static int is_type_sym(CxSym *s)
{
    s = cx_strip_using(s);
    return s && (s->kind == CS_CLASS || s->kind == CS_ENUM || s->kind == CS_TYPEDEF || s->kind == CS_NS ||
                 s->kind == CS_TPARAM || (s->kind == CS_TMPL && s->type == 0));
}
/* types: 1 = only types and namespaces, 2 = only namespaces */
static int wanted(CxSym *s, int types) { return !types || (types == 2 ? cx_strip_using(s)->kind == CS_NS : is_type_sym(s)); }
static int is_fn_sym(CxSym *s)
{
    s = cx_strip_using(s);
    return s && (s->kind == CS_FUNC || (s->kind == CS_TMPL && s->type != 0));
}
static int same_entity(CxSym *a, CxSym *b)
{
    a = cx_strip_using(a); b = cx_strip_using(b);
    if (a == b) return 1;
    Type *x = cx_sym_type(a), *y = cx_sym_type(b);
    return x && y && cx_same(x, y);
}

static void look_clear(CxLook *r)
{
    r->sym = 0; r->set.v = 0; r->set.n = 0; r->set.cap = 0; r->set.adl = 0; r->set.targs = 0;
    r->cls = 0; r->in = 0; r->ambiguous = 0; r->amb = 0;
}
void cx_look_add(CxLook *r, CxSym *s)
{
    if (is_fn_sym(s)) {
        if (r->sym && !is_fn_sym(r->sym)) { r->ambiguous = 1; r->amb = s; return; }
        if (!r->sym) r->sym = s;
        cx_set_add(&r->set, s);
        return;
    }
    if (!r->sym) { r->sym = s; return; }
    if (same_entity(r->sym, s)) return;
    r->ambiguous = 1; r->amb = s;
}
/* a lookup that found two things: an error, 1 */
int cx_look_amb(CxLook *r, const char *name, Token *t)
{
    if (!r->ambiguous) return 0;
    cx_err(t, "reference to '%s' is ambiguous: '%y' and '%y'", name, cx_strip_using(r->sym), cx_strip_using(r->amb));
    return 1;
}
/* what a binding shows; types: only types and namespaces */
static int take(CxBind *b, CxLook *r, int types)
{
    int got = 0;
    if (!b) return 0;
    for (CxSym *s = b->sym; s; s = s->next) {
        if (!seen(s) || !wanted(s, types)) continue;
        if (!is_fn_sym(s) && got) continue;
        cx_look_add(r, s);
        got = 1;
    }
    if (!got && b->tag && types != 2 && seen(b->tag)) { cx_look_add(r, b->tag); got = 1; }
    return got;
}

/* ------------------------------------------------------------------ */
/* namespaces */
static int ns_own(CxScope *ns, const char *name, CxLook *r, int types)
{
    int got = take(cx_find_here(ns, name), r, types);
    for (int i = 0; i < ns->ninl; i++) got |= ns_own(ns->inl[i], name, r, types);
    return got;
}
/* the namespaces a walk came by */
static CxScope **been;
static int nbeen, capbeen;
static int visit(CxScope *ns)
{
    for (int i = 0; i < nbeen; i++) if (been[i] == ns) return 0;
    if (nbeen >= capbeen) {
        CxScope **n = (CxScope **)heap_alloc((uint32_t)(capbeen * 2 + 32) * (uint32_t)sizeof(CxScope *));
        for (int i = 0; i < nbeen; i++) n[i] = been[i];
        been = n; capbeen = capbeen * 2 + 32;
    }
    been[nbeen++] = ns;
    return 1;
}
/* NS::name: the namespace's own names, else those of the namespaces it uses */
static int ns_qual(CxScope *ns, const char *name, CxLook *r, int types);
static int quses(CxScope *ns, const char *name, CxLook *r, int types)
{
    int got = 0;
    for (int i = 0; i < ns->nuse; i++) got |= ns_qual(ns->use[i], name, r, types);
    for (int i = 0; i < ns->ninl; i++) got |= quses(ns->inl[i], name, r, types);
    return got;
}
static int ns_qual(CxScope *ns, const char *name, CxLook *r, int types)
{
    if (!visit(ns)) return 0;
    if (ns_own(ns, name, r, types)) return 1;
    return quses(ns, name, r, types);
}
/* the nearest namespace that encloses both */
static CxScope *common_ns(CxScope *a, CxScope *b)
{
    a = cx_ns_of(a); b = cx_ns_of(b);
    while (a != b) { if (a->depth >= b->depth && a->up) a = cx_ns_of(a->up); else if (b->up) b = cx_ns_of(b->up); else return cx_global; }
    return a;
}

/* what the using directives add: the names of ns, seen as if they stood in at */
typedef struct { CxScope *ns, *at; } CxPend;
static CxPend *pend;
static int npend, cappend;
static void pend_uses(CxScope *from, CxScope *ns);
static void pend_add(CxScope *from, CxScope *ns)
{
    for (int i = 0; i < npend; i++) if (pend[i].ns == ns) return;
    if (npend >= cappend) {
        CxPend *n = (CxPend *)heap_alloc((uint32_t)(cappend * 2 + 32) * (uint32_t)sizeof(CxPend));
        for (int i = 0; i < npend; i++) n[i] = pend[i];
        pend = n; cappend = cappend * 2 + 32;
    }
    int k = npend++;
    pend[k].ns = ns; pend[k].at = common_ns(from, ns);
    pend_uses(from, ns);
}
/* the directives of ns and of its inline namespaces */
static void pend_uses(CxScope *from, CxScope *ns)
{
    for (int i = 0; i < ns->nuse; i++) pend_add(from, ns->use[i]);
    for (int i = 0; i < ns->ninl; i++) pend_uses(from, ns->inl[i]);
}

int cx_lookup(const char *name, CxLook *r, int types)
{
    look_clear(r);
    npend = 0;
    for (CxScope *s = cx_scope; s; s = s->up) {
        for (int i = 0; i < s->nuse; i++) pend_add(s, s->use[i]);
        if (s->kind == SC_CLASS) {
            if (types != 2 && s->sym && s->sym->cls && cx_lookup_class(s->sym->cls, name, r, types)) return 1;
            continue;
        }
        if (s->kind == SC_LOOK) {
            for (CxClass *c = s->sym->cls; c; c = c->enclosing) if (cx_lookup_class(c, name, r, types)) return 1;
            continue;
        }
        if (s->kind != SC_NS) {
            if (take(cx_find_here(s, name), r, types)) return 1;
            continue;
        }
        int got = ns_own(s, name, r, types);
        for (int i = 0; i < s->ninl; i++) pend_uses(s, s->inl[i]);
        for (int i = 0; i < npend; i++) if (pend[i].at == s) got |= ns_own(pend[i].ns, name, r, types);
        if (got) return 1;
    }
    return 0;
}

int cx_lookup_in(CxScope *s, const char *name, CxLook *r, int types)
{
    look_clear(r);
    if (types == 2 && s->kind != SC_NS) return 0;
    if (s->kind == SC_CLASS && s->sym && s->sym->cls) return cx_lookup_class(s->sym->cls, name, r, types);
    if (s->kind == SC_NS) {
        nbeen = 0;
        return ns_qual(s, name, r, types);
    }
    return take(cx_find_here(s, name), r, types);
}

/* ------------------------------------------------------------------ */
/* classes: the name in the class, else in its bases ([class.member.lookup]) */
typedef struct { CxClass *cls; CxBind *b; CxClass *vb; uint32_t off; } CFound;
#define MAXFOUND 32
static int bind_matches(CxBind *b, int types)
{
    if (!b) return 0;
    if (!types) return b->sym != 0 || b->tag != 0;
    for (CxSym *s = b->sym; s; s = s->next) if (is_type_sym(s)) return 1;
    return b->tag != 0;
}
static void cfind(CxClass *c, const char *name, int types, CxClass *vb, uint32_t off, CFound *f, int *n, int lvl)
{
    CxBind *b = c->scope ? cx_find_here(c->scope, name) : 0;
    if (bind_matches(b, types)) {
        for (int i = 0; i < *n; i++) if (f[i].cls == c && f[i].vb == vb && f[i].off == off) return;
        if (*n < MAXFOUND) { f[*n].cls = c; f[*n].b = b; f[*n].vb = vb; f[*n].off = off; (*n)++; }
        return;
    }
    if (lvl > 200) { cx_err(cur(), "'%y' stands more than 200 classes deep", c->sym); return; }
    for (int i = 0; i < c->nbases; i++) {
        CxBase *bs = &c->bases[i];
        cfind(bs->cls, name, types, bs->virt ? bs->cls : vb, bs->virt ? 0 : off + bs->off, f, n, lvl + 1);
    }
}
static int has_vbase(CxClass *c, CxClass *v)
{
    for (int i = 0; i < c->nvb; i++) if (c->vb[i].cls == v) return 1;
    for (int i = 0; i < c->nbases; i++) {
        if (c->bases[i].virt && c->bases[i].cls == v) return 1;
        if (has_vbase(c->bases[i].cls, v)) return 1;
    }
    return 0;
}
int cx_lookup_class(CxClass *c, const char *name, CxLook *r, int types)
{
    CFound f[MAXFOUND];
    int n = 0;
    look_clear(r);
    if (!c->complete && !c->defining && c->sym && c->sym->tmpl) cx_tmpl_complete(c);
    cfind(c, name, types, 0, 0, f, &n, 0);
    r->in = c;
    if (!n) return 0;
    /* a name found in a virtual base is hidden by one in a class derived from it */
    for (int i = 0; i < n && n > 1; i++)
        for (int j = 0; j < n; j++)
            if (i != j && f[i].vb && f[i].cls != f[j].cls && has_vbase(f[j].cls, f[i].vb)) { f[i] = f[--n]; i = -1; break; }
    r->cls = f[0].cls;
    take(f[0].b, r, types);
    if (!r->sym && f[0].b->sym) return 0;
    for (int i = 1; i < n; i++) {
        if (f[i].cls == f[0].cls) continue;             /* another subobject: the conversion to it finds out */
        CxLook o;
        look_clear(&o);
        take(f[i].b, &o, types);
        if (o.sym && r->sym && same_entity(o.sym, r->sym)) continue;
        r->ambiguous = 1; r->amb = o.sym;
    }
    return r->sym != 0;
}

/* ------------------------------------------------------------------ */
/* base class paths */
typedef struct { CxClass *vb; uint32_t off; unsigned long long id; } PFound;
/* id: which subobject, also before the class has a layout */
static void pfind(CxClass *c, CxClass *b, CxClass *vb, uint32_t off, PFound *f, int *n, int lvl, unsigned long long id)
{
    if (c == b) {
        for (int i = 0; i < *n; i++) if (f[i].id == id) return;
        if (*n < MAXFOUND) { f[*n].vb = vb; f[*n].off = off; f[*n].id = id; (*n)++; }
        return;
    }
    if (lvl > 200) { cx_err(cur(), "'%y' stands more than 200 classes deep", c->sym); return; }
    for (int i = 0; i < c->nbases; i++) {
        CxBase *bs = &c->bases[i];
        pfind(bs->cls, b, bs->virt ? bs->cls : vb, bs->virt ? 0 : off + bs->off, f, n, lvl + 1, bs->virt ? (unsigned long long)(unsigned long)bs->cls : id * 67 + (unsigned long long)i + 1);
    }
}
int cx_base_path(CxClass *d, CxClass *b, CxPath *p)
{
    PFound f[MAXFOUND];
    int n = 0;
    if (!d->complete && !d->defining && d->sym && d->sym->tmpl) cx_tmpl_complete(d);
    pfind(d, b, 0, 0, f, &n, 0, 1);
    p->n = n;
    if (!n) return 0;
    p->vb = f[0].vb; p->off = f[0].off;
    return n == 1 ? 1 : 2;
}
int cx_derives(CxClass *d, CxClass *b)
{
    if (d == b) return 1;
    if (!d->complete && !d->defining && d->sym && d->sym->tmpl) cx_tmpl_complete(d);
    for (int i = 0; i < d->nbases; i++) if (cx_derives(d->bases[i].cls, b)) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* access ([class.access]) */
#define MAXHERE 64
/* what cx_type_access() asks for: a member class in front of a :: that the code may not name; the class the type was looked up in */
static CxSym *bad_q;
static CxClass *type_in;
int cx_any_base;
typedef struct { CxClass *cl[MAXHERE]; CxSym *fn[MAXHERE]; int ncl, nfn; } Here;
/* who is a friend of which class */
typedef struct { CxSym *who; CxClass *c; } Friend;
static Friend *friends;
static int nfriends, capfriends;

void cx_note_friend(CxSym *who, CxClass *c)
{
    if (nfriends >= capfriends) {
        Friend *n = (Friend *)heap_alloc((uint32_t)(capfriends * 2 + 32) * (uint32_t)sizeof(Friend));
        for (int i = 0; i < nfriends; i++) n[i] = friends[i];
        friends = n; capfriends = capfriends * 2 + 32;
    }
    friends[nfriends].who = who;
    friends[nfriends++].c = c;
}
/* where the code stands: the classes it is in a member of and the functions it is in, the innermost first */
static void here_class(Here *h, CxClass *c)
{
    for (int i = 0; i < h->ncl; i++) if (h->cl[i] == c) return;
    if (h->ncl < MAXHERE) h->cl[h->ncl++] = c;
}
static void here(Here *h)
{
    h->ncl = 0; h->nfn = 0;
    for (CxClass *k = cx_cls; k; k = k->enclosing) here_class(h, k);
    if (cx_f && cx_f->fn) h->fn[h->nfn++] = cx_f->fn;
    for (CxScope *s = cx_scope; s; s = s->up) {
        if (s->kind == SC_CLASS && s->sym && s->sym->cls) for (CxClass *k = s->sym->cls; k; k = k->enclosing) here_class(h, k);
        if (s->kind == SC_FUNC && s->sym && h->nfn < MAXHERE) h->fn[h->nfn++] = s->sym;
    }
}
static int same_or_of(CxSym *f, CxSym *s) { return f == s || (s && s->tmpl && f == s->tmpl); }
static int is_here(Here *h, CxSym *f)
{
    for (int i = 0; i < h->ncl; i++) if (same_or_of(f, h->cl[i]->sym)) return 1;
    for (int i = 0; i < h->nfn; i++) if (same_or_of(f, h->fn[i])) return 1;
    return 0;
}
/* the code stands in a member or friend of c */
int cx_is_friend(CxClass *c)
{
    Here h;
    if (cx_access_off) return 1;
    here(&h);
    for (int i = 0; i < h.ncl; i++) if (h.cl[i] == c) return 1;
    for (int i = 0; i < c->nfriends; i++) if (is_here(&h, c->friends[i])) return 1;
    return 0;
}
/* the classes derived from n that the code stands in a member or friend of: number i, or 0 */
static CxClass *derived_here(CxClass *n, int i)
{
    Here h;
    here(&h);
    for (int k = 0; k < h.ncl; k++) if (h.cl[k] != n && cx_derives(h.cl[k], n) && i-- == 0) return h.cl[k];
    for (int k = 0; k < nfriends; k++) if (friends[k].c != n && cx_derives(friends[k].c, n) && is_here(&h, friends[k].who) && i-- == 0) return friends[k].c;
    return 0;
}
/* m as a member of n: AC_*, or 3 when it cannot be reached at all */
static int access_in(CxClass *n, CxSym *m, int lvl)
{
    CxClass *own = m->scope && m->scope->kind == SC_CLASS && m->scope->sym ? m->scope->sym->cls : 0;
    if (own == n || !own) return m->access;
    int best = 3;
    if (lvl > 100) return 3;
    for (int i = 0; i < n->nbases; i++) {
        if (!cx_derives(n->bases[i].cls, own)) continue;
        int a = access_in(n->bases[i].cls, m, lvl + 1);
        if (a >= AC_PRIVATE) a = 3;
        else if (n->bases[i].access > a) a = n->bases[i].access;
        if (a < best) best = a;
    }
    return best;
}
/* the same of a public member of n's base b */
static int base_in(CxClass *n, CxClass *b, int lvl)
{
    if (n == b) return AC_PUBLIC;
    int best = 3;
    if (lvl > 100) return 3;
    for (int i = 0; i < n->nbases; i++) {
        if (!cx_derives(n->bases[i].cls, b)) continue;
        int a = base_in(n->bases[i].cls, b, lvl + 1);
        if (a >= AC_PRIVATE) a = 3;
        else if (n->bases[i].access > a) a = n->bases[i].access;
        if (a < best) best = a;
    }
    return best;
}
/* is b an accessible base of n here? ([class.access.base]/4)  o: through a derived class only for objects of that class */
static int base_ok(CxClass *n, CxClass *b, CxClass *o)
{
    CxClass *p;
    if (cx_access_off || cx_any_base || n == b) return 1;
    int a = base_in(n, b, 0);
    if (a == AC_PUBLIC || (a <= AC_PRIVATE && cx_is_friend(n))) return 1;
    if (a == AC_PROTECTED) for (int i = 0; (p = derived_here(n, i)) != 0; i++) if (base_in(p, b, 0) <= AC_PRIVATE && (!o || cx_derives(o, p))) return 1;
    for (int i = 0; i < n->nbases; i++) {
        CxClass *s = n->bases[i].cls;
        if (s != b && cx_derives(s, b) && base_ok(n, s, o) && base_ok(s, b, o)) return 1;
    }
    return 0;
}
int cx_base_ok(CxClass *n, CxClass *b) { return base_ok(n, b, 0); }
/* [class.access.base]/5.  o: the class of the object, 0 = nothing to say about it */
static int accessible(CxSym *m, CxClass *n, CxClass *own, CxClass *o)
{
    CxClass *p;
    int a = access_in(n, m, 0);
    if (a == AC_PUBLIC || (a <= AC_PRIVATE && cx_is_friend(n))) return 1;
    /* through a derived class p of which this is a member or friend: only for objects of p ([class.protected]);
     * that m has to be seen in p, too, is not looked at, as in g++ */
    if (a == AC_PROTECTED) for (int i = 0; (p = derived_here(n, i)) != 0; i++) if (!o || cx_derives(o, p)) return 1;
    for (int i = 0; i < n->nbases; i++) {
        CxClass *b = n->bases[i].cls;
        if (cx_derives(b, own) && base_ok(n, b, a == AC_PROTECTED ? o : 0) && accessible(m, b, own, o)) return 1;
    }
    return 0;
}
/* may m be named here as a member of n?  obj: the type of the object; 0: a pointer to member */
int cx_accessible(CxSym *m, CxClass *n, Type *obj)
{
    if (cx_access_off || !n) return 1;
    CxClass *own = m->scope && m->scope->kind == SC_CLASS && m->scope->sym ? m->scope->sym->cls : 0;
    if (!own) return 1;
    if (own == n && m->access == AC_PUBLIC) return 1;
    CxSym *r = cx_strip_using(m);
    CxClass *o = 0;
    if ((r->kind == CS_FIELD || r->kind == CS_FUNC) && !(r->fl & SF_STATIC)) o = obj ? cx_class_of(cx_noref(obj)) : n;
    int sv = cx_any_base;
    cx_any_base = 0;
    int ok = accessible(m, n, own, o);
    cx_any_base = sv;
    return ok;
}
void cx_check_access(CxSym *s, CxClass *naming, Type *obj, Token *t)
{
    if (perr || cx_accessible(s, naming, obj)) return;
    CxSym *r = cx_strip_using(s);
    int a = access_in(naming, s, 0);
    if (a == AC_PUBLIC || s->access == AC_PUBLIC) cx_err(t, "'%y' cannot be named here: it comes from an inaccessible base of '%y'", r, naming->sym);
    else cx_err(t, "'%y' is %s within this context", r, a == AC_PROTECTED ? "protected" : "private");
}
/* behind cx_parse_name(): a class in front of a :: that the code may not name is an error */
int cx_qual_access(Token *t)
{
    if (bad_q) cx_err(t, "'%y' is private or protected within this context", bad_q);
    return !bad_q;
}
/* behind cx_type_at(): may the code name the type s, and what stood in front of it? */
void cx_type_access(CxSym *s, Token *t)
{
    if (!cx_qual_access(t)) return;
    if (s->scope && s->scope->kind == SC_CLASS) cx_check_access(s, type_in, 0, t);
}

/* ------------------------------------------------------------------ */
/* argument-dependent lookup ([basic.lookup.argdep]) */
typedef struct { CxScope *ns[64]; int nns; CxClass *cl[128]; int ncl; Type *seen[64]; int nseen; } Assoc;
static void assoc_ns(Assoc *a, CxScope *s)
{
    s = cx_ns_of(s);
    while (s->is_inline && s->up) s = cx_ns_of(s->up);
    for (int i = 0; i < a->nns; i++) if (a->ns[i] == s) return;
    if (a->nns < 64) a->ns[a->nns++] = s;
}
static void assoc_class(Assoc *a, CxClass *c)
{
    for (int i = 0; i < a->ncl; i++) if (a->cl[i] == c) return;
    if (a->ncl >= 128) return;
    a->cl[a->ncl++] = c;
    if (!c->complete && !c->defining && c->sym && c->sym->tmpl) cx_tmpl_complete(c);
    if (c->sym && c->sym->scope) assoc_ns(a, c->sym->scope);
    for (int i = 0; i < c->nbases; i++) assoc_class(a, c->bases[i].cls);
    if (c->enclosing) {
        int dup = 0;
        for (int i = 0; i < a->ncl; i++) if (a->cl[i] == c->enclosing) dup = 1;
        if (!dup && a->ncl < 128) a->cl[a->ncl++] = c->enclosing;
    }
}
void cx_assoc_targs(void *assoc, CxSym *s, void (*add)(void *, Type *));
static void assoc_type(Assoc *a, Type *t);
static void assoc_add(void *a, Type *t) { assoc_type((Assoc *)a, t); }
static void assoc_type(Assoc *a, Type *t)
{
    if (!t || a->nseen >= 64) return;
    for (int i = 0; i < a->nseen; i++) if (a->seen[i] == t) return;
    a->seen[a->nseen++] = t;
    if (t->mcls) assoc_type(a, t->mcls);
    if (cx_is_class(t)) {
        CxClass *c = cx_class_of(t);
        if (c) { assoc_class(a, c); if (c->sym && c->sym->targs) cx_assoc_targs(a, c->sym, assoc_add); }
        return;
    }
    if (cx_is_enum(t)) {
        if (t->cs && t->cs->scope) {
            assoc_ns(a, t->cs->scope);
            if (t->cs->scope->kind == SC_CLASS && t->cs->scope->sym->cls && a->ncl < 128) a->cl[a->ncl++] = t->cs->scope->sym->cls;
        }
        return;
    }
    if (t->kind == T_ptr || t->cx == CX_MEMPTR || t->cx == CX_MEMFN) { assoc_type(a, t->ptr_to); return; }
    if (t->kind == T_array) { assoc_type(a, t->elem); return; }
    if (t->kind == T_func) {
        assoc_type(a, t->fret);
        for (Node *p = t->fparams; p; p = p->next) assoc_type(a, p->type);
    }
}
static void adl_ns(CxScope *ns, const char *name, Assoc *a, CxSet *set)
{
    CxBind *b = cx_find_here(ns, name);
    if (b)
        for (CxSym *s = b->sym; s; s = s->next) {
            if (!is_fn_sym(s)) continue;
            if (s->fl & SF_HIDDEN) {
                /* a friend seen only through its class */
                int ok = 0;
                for (int i = 0; i < a->ncl && !ok; i++) {
                    CxClass *c = a->cl[i];
                    for (int k = 0; k < c->nfriends; k++) if (c->friends[k] == s) { ok = 1; break; }
                }
                if (!ok) continue;
            }
            cx_set_add(set, s);
        }
    for (int i = 0; i < ns->ninl; i++) adl_ns(ns->inl[i], name, a, set);
}
void cx_adl(const char *name, Node *args, CxSet *set)
{
    Assoc a;
    a.nns = 0; a.ncl = 0; a.nseen = 0;
    for (Node *n = args; n; n = n->next) {
        if (NK(n) == N_cxover) {
            CxSet *s = NSET(n);
            for (int i = 0; i < s->n; i++) { CxSym *f = cx_strip_using(s->v[i]); if (f && f->kind == CS_FUNC) assoc_type(&a, f->type); }
            continue;
        }
        if (n->type) assoc_type(&a, cx_noref(n->type));
    }
    for (int i = 0; i < a.nns; i++) adl_ns(a.ns[i], name, &a, set);
}

/* ------------------------------------------------------------------ */
/* A::B::name */
Type *cx_sym_type(CxSym *s)
{
    s = cx_strip_using(s);
    if (!s) return 0;
    if (s->kind == CS_CLASS || s->kind == CS_ENUM || s->kind == CS_TYPEDEF || (s->kind == CS_TPARAM && !s->init)) return s->type;
    return 0;
}
/* the scope a name in front of :: names, or 0 */
CxScope *cx_name_scope(CxSym *s)
{
    s = cx_strip_using(s);
    if (!s) return 0;
    if (s->kind == CS_NS) return s->ns;
    Type *t = cx_sym_type(s);
    if (!t) return 0;
    if (cx_is_class(t)) {
        CxClass *c = cx_class_of(t);
        if (!c) return 0;
        if (!c->complete && !c->defining) cx_complete(t);
        return c->scope;
    }
    if (cx_is_enum(t) && t->cs) return t->cs->members;
    return 0;
}

/* the tokens that can be an operator function's name */
static int is_op_tok(TokenKind k)
{
    switch (k) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_PCT: case TOK_XOR: case TOK_AMP: case TOK_OR:
    case TOK_TILDE: case TOK_BANG: case TOK_ASSIGN: case TOK_LT: case TOK_GT: case TOK_PLUSASSIGN: case TOK_MINUSASSIGN:
    case TOK_STARASSIGN: case TOK_SLASHASSIGN: case TOK_PCTASSIGN: case TOK_XORASSIGN: case TOK_AMPASSIGN: case TOK_ORASSIGN:
    case TOK_SHL: case TOK_SHR: case TOK_SHLASSIGN: case TOK_SHRASSIGN: case TOK_EQ: case TOK_NE: case TOK_LE: case TOK_GE:
    case TOK_SPACESHIP: case TOK_LAND: case TOK_LOR: case TOK_INC: case TOK_DEC: case TOK_COMMA: case TOK_ARROWSTAR: case TOK_ARROW:
        return 1;
    default: return 0;
    }
}
/* after `operator` */
static int op_name(CxName *n)
{
    Token *t = cur();
    TokenKind k = peek();
    n->kind = NM_OPER;
    if (k == TOK_NEW || k == TOK_DELETE) {
        P++;
        n->op = k;
        if (peek() == TOK_LBRACK && peek_at(1) == TOK_RBRACK) { P += 2; n->op = k == TOK_NEW ? TOK_TYPEID : TOK_THROW; }
    } else if (k == TOK_GT && t->lflags == 1 && peek_at(1) == TOK_GT) { P += 2; n->op = TOK_SHR; }
    else if (k == TOK_LPAR && peek_at(1) == TOK_RPAR) { P += 2; n->op = TOK_LPAR; }
    else if (k == TOK_LBRACK && peek_at(1) == TOK_RBRACK) { P += 2; n->op = TOK_LBRACK; }
    else if (is_op_tok(k)) { P++; n->op = k; }
    else if (k == TOK_STRLIT) {
        /* operator""_x, operator"" _x */
        const char *sfx = t->udl;
        if (t->slen) { cx_err(t, "expected an empty string after 'operator'"); return 0; }
        P++;
        if (!sfx) { if (peek() != TOK_IDENT) { cx_err(cur(), "expected a suffix"); return 0; } sfx = cur()->text; P++; }
        n->kind = NM_LITOP;
        n->name = cx_intern(cx_fmt("operator\"\"%s", sfx));
        return 1;
    } else {
        /* a conversion function: type-specifiers and pointer operators only */
        CxSpec sp;
        if (!cx_specs(&sp, SPW_TYPE) || perr || !sp.type) { cx_err(t, "expected a type or an operator after 'operator'"); return 0; }
        Type *ty = cx_ptr_ops(sp.type);
        if (perr) return 0;
        n->kind = NM_CONV;
        n->type = ty;
        n->name = cx_n_conv;
        return 1;
    }
    n->name = cx_opname(n->op);
    return 1;
}

static void name_clear(CxName *n)
{
    n->kind = NM_NONE; n->name = 0; n->tok = cur(); n->op = 0; n->type = 0; n->scope = 0; n->global = 0;
    n->cls = 0; n->tmpl = 0; n->targs = 0; n->spec = 0;
}

/* what a name in front of '<' means: a class's own name inside it is the template it was made from */
CxSym *cx_tmpl_of(CxSym *s)
{
    s = cx_strip_using(s);
    return s && s->kind == CS_CLASS && s->tmpl ? s->tmpl : s;
}
/* a possibly qualified name at P.  PN_QUIET: 0 without a message when it is none.
 * The name itself is not looked up, only what stands before each :: */
CxClass *cx_first_in;
const char *cx_last_comp;       /* the name in front of the last '::' of what cx_parse_name() read: using X::X is the constructor whatever X stands for */
static int look_first(CxClass *c, const char *name, CxLook *lk, int types) { return (c && cx_lookup_class(c, name, lk, types)) || cx_lookup(name, lk, types); }
int cx_parse_name(CxName *n, int flags)
{
    int quiet = flags & PN_QUIET, start = P;
    CxClass *first = cx_first_in;
    cx_first_in = 0;
    name_clear(n);
    bad_q = 0;
    cx_last_comp = 0;
    if (accept(TOK_COLCOL)) { n->global = 1; n->scope = cx_global; }
    for (;;) {
        Token *t = cur();
        TokenKind k = peek();
        if (perr) return 0;
        if (k == TOK_TEMPLATE && (n->scope || first)) { P++; continue; }
        if (k == TOK_IDENT) {
            CxLook lk;
            TokenKind k1 = peek_at(1);
            if (k1 == TOK_COLCOL && peek_at(2) != TOK_STAR) {
                int ok = n->scope ? cx_lookup_in(n->scope, t->text, &lk, 1) : look_first(first, t->text, &lk, 1);
                if (ok && cx_pat && cx_strip_using(lk.sym)->kind == CS_TYPEDEF && cx_dep_type(cx_sym_type(cx_strip_using(lk.sym)))) { P++; n->name = t->text; return cx_pat_name(n, start); }
                CxScope *s = ok ? cx_name_scope(lk.sym) : 0;
                if (!s) {
                    if (quiet) { P = start; return 0; }
                    if (ok) cx_err(t, "'%s' is not a class, namespace, or enumeration", t->text);
                    else cx_err(t, "'%s' has not been declared", t->text);
                    return 0;
                }
                if (cx_look_amb(&lk, t->text, t)) return 0;
                if (!bad_q && lk.in && !cx_accessible(lk.sym, lk.in, 0)) bad_q = cx_strip_using(lk.sym);
                n->scope = s;
                n->cls = s->kind == SC_CLASS && s->sym ? s->sym->cls : 0;
                cx_last_comp = t->text;
                P += 2;
                continue;
            }
            if (k1 == TOK_LT) {
                /* a template with its arguments */
                int ok = n->scope ? cx_lookup_in(n->scope, t->text, &lk, 0) : look_first(first, t->text, &lk, 0);
                CxSym *s = ok ? cx_tmpl_of(lk.sym) : 0;
                /* f<int>: a function template's arguments are read by its caller (cx_tmpl_explicit()) */
                if (s && s->kind == CS_TMPL && !s->type) {
                    P++;
                    Type *ty = cx_template_id(s, t);
                    if (perr) return 0;
                    if (peek() == TOK_COLCOL && peek_at(1) != TOK_STAR && ty) {
                        if (cx_pat && cx_dep_type(ty)) { n->name = t->text; return cx_pat_name(n, start); }
                        CxClass *c = cx_class_of(ty);
                        if (!c) { cx_err(t, "'%t' is not a class", ty); return 0; }
                        if (!c->complete && !c->defining) cx_complete(ty);
                        n->scope = c->scope; n->cls = c;
                        cx_last_comp = t->text;
                        P++;
                        continue;
                    }
                    n->kind = NM_ID; n->name = t->text; n->tok = t; n->tmpl = 1; n->type = ty;
                    return 1;
                }
            }
            n->kind = NM_ID;
            n->name = t->text;
            n->tok = t;
            P++;
            /* A::A names the constructor */
            if (n->cls && n->cls->sym && n->cls->sym->name == t->text) n->kind = NM_CTOR;
            return 1;
        }
        if (k == TOK_OPERATOR) {
            n->tok = t;
            P++;
            /* the type of A::operator T is looked up in A, too, that of x.operator T in the class of x */
            CxScope *sv = cx_scope;
            if (n->cls || first) cx_scope = cx_new_scope(SC_LOOK, cx_scope, (n->cls ? n->cls : first)->sym);
            int r = op_name(n);
            cx_scope = sv;
            return r;
        }
        if (k == TOK_TILDE && (peek_at(1) == TOK_IDENT || peek_at(1) == TOK_DECLTYPE)) {
            n->tok = t;
            P++;
            n->kind = NM_DTOR;
            n->name = cx_n_dtor;
            if (accept(TOK_DECLTYPE)) { expect(TOK_LPAR, "("); n->type = cx_decltype(); return !perr; }
            Token *id = cur();
            CxLook lk;
            P++;
            if (n->cls && n->cls->sym && n->cls->sym->name == id->text) { n->type = n->cls->type; return 1; }
            int ok = (n->scope && cx_lookup_in(n->scope, id->text, &lk, 1)) || look_first(first, id->text, &lk, 1);
            if (ok && cx_look_amb(&lk, id->text, id)) return 0;
            if (ok && peek() == TOK_LT && cx_tmpl_of(lk.sym)->kind == CS_TMPL) n->type = cx_template_id(cx_tmpl_of(lk.sym), id);
            else if (ok) n->type = cx_sym_type(lk.sym);
            if (!n->type) { if (quiet) { P = start; return 0; } cx_err(id, "'%s' does not name a type", id->text); return 0; }
            return 1;
        }
        if (k == TOK_DECLTYPE && !n->scope) {
            P++;
            expect(TOK_LPAR, "(");
            Type *ty = cx_decltype();
            if (perr) return 0;
            if (peek() == TOK_COLCOL) {
                CxClass *c = cx_class_of(cx_noref(ty));
                if (!c) { cx_err(t, "'%t' is not a class", ty); return 0; }
                cx_complete(c->type);
                P++;
                n->scope = c->scope; n->cls = c;
                continue;
            }
            if (quiet) { P = start; return 0; }
            cx_err(t, "expected '::' after decltype");
            return 0;
        }
        if (quiet) { P = start; return 0; }
        cx_err(t, "expected a name, got '%k'", t);
        return 0;
    }
}

/* the type named at P (a class, enum, typedef; qualified or not), without moving:
 * *end = the token after it; 0 when what stands there is no type */
static CxSym *type_at(int *end, int own)
{
    CxName n;
    CxLook lk;
    int start = P;
    TokenKind k = peek();
    *end = P;
    bad_q = 0;
    type_in = 0;
    if (k == TOK_IDENT && peek_at(1) != TOK_COLCOL && peek_at(1) != TOK_LT) {
        /* the common case */
        if (!cx_lookup(cur()->text, &lk, 0)) return 0;
        CxSym *s = cx_strip_using(lk.sym);
        if (lk.ambiguous && ((s && cx_sym_type(s)) || cx_sym_type(lk.amb))) { cx_look_amb(&lk, cur()->text, cur()); return 0; }
        if (!s || !cx_sym_type(s)) return 0;
        *end = P + 1;
        type_in = lk.in;
        return lk.sym;
    }
    if (k != TOK_IDENT && k != TOK_COLCOL && k != TOK_DECLTYPE) return 0;
    if (!cx_parse_name(&n, PN_QUIET)) { P = start; return 0; }
    int e = P;
    P = start;
    if (n.tmpl) {
        if (!n.type) return 0;
        CxSym *s = cx_new_sym(CS_TYPEDEF, n.name, n.type, n.tok);
        *end = e;
        return s;
    }
    if (n.kind != NM_ID && n.kind != NM_CTOR) return 0;
    int ok = n.scope ? cx_lookup_in(n.scope, n.name, &lk, 0) : cx_lookup(n.name, &lk, 0);
    if (!ok) return 0;
    CxSym *s = cx_strip_using(lk.sym);
    if (lk.ambiguous && ((s && cx_sym_type(s)) || cx_sym_type(lk.amb))) { cx_look_amb(&lk, n.name, n.tok); return 0; }
    if (!s || !cx_sym_type(s)) return 0;
    if (n.kind == NM_CTOR && !own) return 0;     /* A::A is its constructor */
    *end = e;
    type_in = lk.in;
    return lk.sym;
}
CxSym *cx_type_at(int *end) { return type_at(end, 0); }
/* where only a type can stand (a base class, behind typename), A::A is the class */
CxSym *cx_class_at(int *end) { return type_at(end, 1); }
