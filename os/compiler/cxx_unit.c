/* cxx_unit.c -- the C++ translation unit: what goes into the object file.
 *
 * cx_unit() reads the whole file first.  Then it asks for what must be there (functions and
 * variables other files can see, classes whose key function is here), and works the
 * queues off: a function is lowered when it is needed, and lowering asks for what the
 * function uses (cx_low_fn(), cx_low_var(), cx_low_vtable(), ...).  At the end comes the
 * function that initializes this file's variables.
 *
 * Inline functions and variables, and everything made from templates, is "vague":
 * every file that uses it has it, in a section group (COMDAT) of which the linker keeps
 * one.  The groups are g++'s, so objects of both fit together.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

static Node *prog, *progtail;

enum { UV_CHECKED = 1, UV_DYN = 2, UV_LISTED = 4, UV_NEED = 8, UV_DONE = 16, UV_INIT = 32 };
enum { LK_LOCAL = 1, LK_EXT, LK_VAGUE };


/* ------------------------------------------------------------------ */
/* external names: one CcSym for each */
typedef struct Ext Ext;
struct Ext { const char *name; CcSym *s; Ext *next; };
static Ext **exts;
static uint32_t extcap, nexts;
static Ext **ext_slot(const char *a)
{
    Ext **p = &exts[cx_atomhash(a) & (extcap - 1)];
    while (*p && (*p)->name != a) p = &(*p)->next;
    return p;
}
CcSym *cx_extern_sym(const char *name, int kind, Type *t)
{
    const char *a = cx_intern(name);
    if (nexts * 2 >= extcap) {
        uint32_t nc = extcap ? extcap * 2 : 1024, oc = extcap;
        Ext **old = exts;
        exts = (Ext **)zalloc(nc * (uint32_t)sizeof(Ext *));
        extcap = nc;
        for (uint32_t i = 0; i < oc; i++) for (Ext *e = old[i], *nx; e; e = nx) { nx = e->next; e->next = 0; *ext_slot(e->name) = e; }
    }
    Ext **p = ext_slot(a);
    if (*p) {
        CcSym *s = (*p)->s;
        if (s->kind != kind && !s->type) s->kind = kind;
        if (!s->type) s->type = t;
        return s;
    }
    Ext *e = (Ext *)zalloc(sizeof(Ext));
    e->name = a;
    e->s = new_sym(a, kind, t, 0);
    e->s->is_extern = 1;
    add_global(e->s);
    *p = e;
    nexts++;
    return e->s;
}
static CcSym *local_sym(const char *name, int kind, Type *t)
{
    CcSym *s = new_sym(name, kind, t, 0);
    s->is_static = 1;
    add_global(s);
    return s;
}

/* ------------------------------------------------------------------ */
/* linkage */
static int has_anon(const char *m)
{
    for (; m && *m; m++) if (m[0] == '_' && m[1] == 'G' && p_prefix(m, "_GLOBAL__N_1")) return 1;
    return 0;
}
static int linkage(CxSym *s);
static int type_linkage(Type *t);
static int class_linkage(CxClass *c)
{
    if (c->lk) return c->lk;
    c->lk = LK_EXT;                             /* asked for inside itself */
    int r = LK_EXT;
    CxSym *s = c->sym;
    if (cx_internal(s->scope)) r = LK_LOCAL;
    else {
        CxClass *k = c;
        while (k && !k->sym->infn && k->enclosing) k = k->enclosing;
        if (k && k->sym->infn) r = linkage(k->sym->infn) == LK_VAGUE ? LK_VAGUE : LK_LOCAL;
        else if (c->unnamed && !c->tdname && !c->enclosing) r = LK_LOCAL;
        else if (c->enclosing) r = class_linkage(c->enclosing);
        if (r != LK_LOCAL && s->tmpl) {
            r = LK_VAGUE;
            for (int i = 0; i < 16; i++) { Type *a = cx_tmpl_arg_type(s, i); if (a && type_linkage(a) == LK_LOCAL) r = LK_LOCAL; }
        }
    }
    c->lk = (uint8_t)r;
    return r;
}
static int type_linkage(Type *t)
{
    while (t && (t->kind == T_ptr || t->kind == T_array || t->cx == CX_MEMPTR || t->cx == CX_MEMFN)) t = t->kind == T_array ? t->elem : t->ptr_to;
    if (!t) return LK_EXT;
    if (t->kind == T_func) {
        if (t->fret && type_linkage(t->fret) == LK_LOCAL) return LK_LOCAL;
        for (Node *p = t->fparams; p; p = p->next) if (type_linkage(p->type) == LK_LOCAL) return LK_LOCAL;
        return LK_EXT;
    }
    if (cx_is_enum(t)) {
        CxSym *e = t->cs;
        if (cx_internal(e->scope)) return LK_LOCAL;
        if (e->infn) return linkage(e->infn) == LK_VAGUE ? LK_VAGUE : LK_LOCAL;
        return e->scope && e->scope->kind == SC_CLASS ? class_linkage(e->scope->sym->cls) : LK_EXT;
    }
    CxClass *c = cx_class_of(t);
    return c ? class_linkage(c) : LK_EXT;
}
static int vague(CxSym *s) { return (s->fl & (SF_INLINE | SF_IMPLICIT)) || (s->tmpl && !cx_is_expl(s)); }
static int in_tmpl(CxClass *c)
{
    for (; c; c = c->enclosing) if (c->sym->tmpl) return !cx_is_expl(c->sym);
    return 0;
}
/* who can see a function or variable */
static int linkage(CxSym *s)
{
    int r = LK_EXT;
    int member = s->scope && s->scope->kind == SC_CLASS;
    if (s->lk) return s->lk;
    if (cx_internal(s->scope)) r = LK_LOCAL;
    else if (s->kind == CS_VAR && s->infn) r = linkage(s->infn) == LK_VAGUE ? LK_VAGUE : LK_LOCAL;      /* a local static */
    else if (member) {
        r = class_linkage(s->scope->sym->cls);
        if (r != LK_LOCAL) r = vague(s) || (in_tmpl(s->scope->sym->cls) && !cx_is_expl(s)) ? LK_VAGUE : LK_EXT;
    } else if (s->fl & SF_STATIC) r = LK_LOCAL;
    else r = vague(s) ? LK_VAGUE : LK_EXT;
    if (r != LK_LOCAL && !(s->fl & SF_EXTC) && has_anon(cx_mangle(s, s->kind == CS_FUNC && s->fn->what == FN_CTOR ? MV_C1 : s->kind == CS_FUNC && s->fn->what == FN_DTOR ? MV_D1 : 0))) r = LK_LOCAL;
    if (r != LK_LOCAL && s->kind == CS_VAR && !(s->fl & SF_EXTC) && !s->infn && type_linkage(s->type) == LK_LOCAL) r = LK_LOCAL;        /* nobody else can name its type */
    if (r != LK_LOCAL && s->tmpl)
        for (int i = 0; i < 16; i++) { Type *a = cx_tmpl_arg_type(s, i); if (a && type_linkage(a) == LK_LOCAL) r = LK_LOCAL; }
    s->lk = (uint8_t)r;
    return r;
}

/* ------------------------------------------------------------------ */
/* static data: C's initializer items */
static Node *cn(int k, Type *t)
{
    Node *n = (Node *)zalloc(sizeof(Node));
    n->kind = (NodeKind)k;
    n->type = t;
    return n;
}
static Node *num(long long v, Type *t)
{
    Node *n = cn(N_intlit, t);
    n->val64 = (unsigned long long)v;
    n->ival = (uint32_t)v;
    return n;
}
static Type *vptr_t(void) { return ptr_to(ty_void); }
static Node *plus(Node *a, long long add)
{
    if (!add) return a;
    Node *p = cn(N_binop, a->type);
    p->op = OP_ADD; p->a = a; p->b = num(add, ty_long);
    return p;
}
static Node *addr(CcSym *s, long long add)
{
    Node *i = cn(N_ident, s->type), *a = cn(s->kind == SK_FUNC ? N_cast : N_addr, vptr_t());
    i->sym = s;
    i->name = s->name;
    a->a = i;
    return plus(a, add);
}
typedef struct { Node *h, *t; } Items;
static void item(Items *l, uint32_t off, Type *t, Node *b)
{
    Node *n = cn(N_assign, t);
    n->ival = off;
    n->b = b;
    if (l->t) l->t->next = n; else l->h = n;
    l->t = n;
}
static void set_data(CcSym *s, Items *l)
{
    s->init = l->h;
    s->defined = 1;
    s->is_extern = 0;
}
/* the virtual table pointers in a constant object */
static void vptrs(Items *l, Type *t, uint32_t off)
{
    if (cx_is_ref(t)) return;
    if (t->kind == T_array) {
        Type *e = t;
        while (e->kind == T_array) e = e->elem;
        if (!cx_class_of(e)) return;
        uint32_t s = cx_sizeof(t->elem);
        for (uint32_t i = 0; i < t->arr_len; i++) vptrs(l, t->elem, off + i * s);
        return;
    }
    CxClass *c = cx_class_of(t);
    if (!c || c->is_union) return;
    if (c->dyn) {
        CxVptr *v;
        int n = cx_vptrs(c, &v);
        for (int i = 0; i < n; i++) if (v[i].idx >= 0) item(l, off + (uint32_t)v[i].off, vptr_t(), addr(cx_low_vtable(c), 8LL * v[i].idx));
    }
    for (int i = 0; i < c->nbases; i++) {
        /* members of the bases */
        CxClass *b = c->bases[i].cls;
        if (c->bases[i].virt) continue;
        for (CxSym *m = b->members; m; m = m->mnext) if (m->kind == CS_FIELD) vptrs(l, m->type, off + c->bases[i].off + m->field->offset);
        for (int k = 0; k < b->nbases; k++) if (!b->bases[k].virt && b->bases[k].cls->members)
            for (CxSym *m = b->bases[k].cls->members; m; m = m->mnext) if (m->kind == CS_FIELD && cx_class_of(m->type) && cx_class_of(m->type)->dyn) { cx_err(cx_tok_of(c->sym), "a constant object of '%y' with polymorphic members in a base of a base is not supported", c->sym); return; }
    }
    for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD) vptrs(l, m->type, off + m->field->offset);
}
static int cconst(Type *t)              /* const, and nothing in it ever changes */
{
    if (!(cx_cv(t) & 1) || (cx_cv(t) & 2)) return 0;
    while (t->kind == T_array) t = t->elem;
    CxClass *c = cx_class_of(t);
    return !c || (!c->has_mutable && !cx_dtor(c));
}
static Type *ctype(Type *t, int ro)     /* the C type of an object; ro: it goes into .rodata */
{
    if (cx_is_ref(t)) return ptr_to(t->ptr_to);
    int cv = cx_cv(t) & 2;
    Type *u = cx_setcv(t, 0);
    if (u->is_bool) u = ty_uchar;
    if (ro && cconst(t)) cv |= 1;
    return cv ? cx_setcv(u, cv) : u;
}
static int ntmps;
static CcSym *obj_sym(CvObj *o)
{
    if (o->low) return o->low;
    o->low = local_sym(cx_fmt("C.%d", ntmps++), SK_OBJ, ctype(o->type, 1));
    cx_emit_obj(o->low, o);
    return o->low;
}
void cx_emit_obj(CcSym *s, CvObj *o)
{
    Items l;
    int any = 0;
    l.h = l.t = 0;
    for (uint32_t i = 0; i < o->size && !any; i++) if (o->set[i] && o->b[i]) any = 1;
    if (any) {
        Node *b = cn(N_strlit, array_of(ty_char, o->size));
        char *d = (char *)heap_alloc(o->size);
        for (uint32_t i = 0; i < o->size; i++) d[i] = o->set[i] ? (char)o->b[i] : 0;
        b->sval = d;
        b->slen = o->size;
        item(&l, 0, b->type, b);
    }
    s->defined = 1;                     /* it may refer to itself */
    for (CvRel *r = o->rel; r && !perr; r = r->next) {
        CvObj *x = r->obj;
        if (x->var && x->var->kind == CS_FUNC) {
            if (x->var->fl & SF_VIRTUAL) item(&l, r->off, ty_long, num(8LL * x->var->fn->vslot + 1, ty_long));    /* a member pointer */
            else item(&l, r->off, vptr_t(), addr(cx_low_fn(x->var, NEED_FN), r->add));
        } else if (x->var) { cx_need_var(x->var); item(&l, r->off, vptr_t(), addr(cx_low_var(x->var), r->add)); }
        else if (x->str) {
            Node *a = cn(N_addr, vptr_t()), *q = cx_copy(x->str);
            q->next = 0;
            a->a = q;
            item(&l, r->off, vptr_t(), plus(a, r->add));
        } else item(&l, r->off, vptr_t(), addr(obj_sym(x), r->add));
    }
    if (o->type) vptrs(&l, o->type, 0);
    set_data(s, &l);
}
CcSym *cx_low_const(CvObj *o, Type *t)
{
    if (!o->low) {
        o->low = local_sym(cx_fmt("C.%d", ntmps++), SK_OBJ, ctype(cx_addcv(t, 1), 1));
        cx_emit_obj(o->low, o);
    }
    return o->low;
}

/* ------------------------------------------------------------------ */
/* functions */
typedef struct { CxSym *f; int v; } FnJob;
static FnJob *fq;
static int nfq, fqcap, fqat;
typedef struct { CxSym *v; CcSym *w; } TlsJob;
static TlsJob *twq;                     /* thread_local objects whose access function has to be written */
static int ntwq, twqcap, twqat;
static int cdtor(CxSym *f) { return f->fn->what == FN_CTOR || f->fn->what == FN_DTOR; }
static int norm(CxSym *f, int v)
{
    if (!cdtor(f)) return NEED_FN;
    if (v == NEED_BASE && !f->fn->cls->nvb) return NEED_FN;     /* C1 and C2 are one */
    return v;
}
void cx_need_fn(CxSym *f, int v)
{
    v = norm(f, v);
    if (f->fn->need & v) return;
    f->fn->need |= v;
    fq = (FnJob *)cc_grow(fq, nfq, &fqcap, sizeof(FnJob));
    fq[nfq].f = f;
    fq[nfq++].v = v;
}
static CcSym *fn_sym(CxSym *f, int variant, int mv)
{
    const char *n = cx_mangle(f, mv);
    CcSym *s;
    if (linkage(f) == LK_LOCAL) s = local_sym(n, SK_FUNC, 0);
    else s = cx_extern_sym(n, SK_FUNC, 0);
    s->kind = SK_FUNC;
    s->type = cx_low_ftype(f, variant);
    s->file = f->file;
    s->line = f->line;
    if (f->fl & SF_WEAK) s->is_weak = 1;
    if (f->vis) s->visibility = f->vis - 1;
    return s;
}
CcSym *cx_low_fn(CxSym *f, int variant)
{
    CxFunc *fn = f->fn;
    cx_need_fn(f, variant);
    int ne = (f->type->fq & FQ_NOEXCEPT) != 0;
    if (fn->what != FN_CTOR && fn->what != FN_DTOR) {
        if (!f->low) f->low = fn_sym(f, NEED_FN, MV_NONE);
        f->low->nothrow = ne;
        return f->low;
    }
    int d = fn->what == FN_DTOR;
    if (variant == NEED_DEL) {
        if (!fn->low0) fn->low0 = fn_sym(f, NEED_DEL, MV_D0);
        fn->low0->nothrow = ne;
        return fn->low0;
    }
    if (!f->low) f->low = fn_sym(f, NEED_FN, d ? MV_D1 : MV_C1);
    if (!fn->low2) {
        fn->low2 = fn_sym(f, NEED_BASE, d ? MV_D2 : MV_C2);
        if (!fn->cls->nvb && !f->alias) f->low->also = fn->low2;
    }
    f->low->nothrow = fn->low2->nothrow = ne;
    return variant == NEED_BASE ? fn->low2 : f->low;
}
static const char *sec(const char *pre, const char *n) { return cx_fmt("%s%s", pre, n); }
static void in_group(CcSym *s, const char *group, const char *section)
{
    s->is_weak = 1;
    s->comdat = group;
    s->cosect = section;
}
void cx_add_fn(Node *fn)
{
    if (progtail) progtail->next = fn; else prog->decls = fn;
    progtail = fn;
}
static CcSym *thunk_sym(CxVComp *k, int mv)
{
    const char *n = cx_mangle_thunk(k, mv);
    CcSym *s;
    if (linkage(k->fn) == LK_LOCAL) {
        /* one for each name in this file, too */
        s = cx_extern_sym(n, SK_FUNC, 0);
        s->is_static = 1;
    } else s = cx_extern_sym(n, SK_FUNC, 0);
    if (!s->type) s->type = cx_low_ftype(k->fn, NEED_FN);
    return s;
}
static void make_thunks(CxSym *f, int variant, const char *group)
{
    CxVComp *k;
    int d = f->fn->what == FN_DTOR ? (variant == NEED_DEL ? 2 : 1) : 0;
    if (!(f->fl & SF_VIRTUAL) || variant == NEED_BASE) return;         /* D2 is in no table */
    int n = cx_thunks(f, d, &k);
    for (int i = 0; i < n && !perr; i++) {
        CcSym *s = thunk_sym(&k[i], d == 2 ? MV_D0 : d == 1 ? MV_D1 : MV_NONE), *to = cx_low_fn(f, variant);
        if (s->defined) continue;
        if (group) { in_group(s, group, sec(".text.", s->elfname)); s->is_inline = 1; s->ext_decl = 1; }
        else if (to->is_weak) s->is_weak = 1;
        s->section = to->section;
        if (k[i].rcov) { cx_lower_thunk(f, variant, &k[i], s); continue; }
        CcThunk *t = (CcThunk *)zalloc(sizeof(CcThunk));
        t->to = to;
        t->mem = !cdtor(f) && cx_ret_mem(f->type->fret);
        t->adj = k[i].adj;
        t->vcall = k[i].vcall;
        s->thunk = t;
        s->defined = 1;
    }
}
static void make_fn(CxSym *f, int v)
{
    CxFunc *fn = f->fn;
    const char *group = 0;
    if ((fn->done & v) || (f->fl & (SF_DELETED | SF_PURE)) == SF_DELETED) return;
    fn->done |= v;
    if (f->alias) {
        CcSym *s = cx_low_fn(f, v);
        s->alias = f->alias;
        s->defined = 1;
        return;
    }
    cx_need_body(f);
    if (!perr && fn->body != BODY_DONE && linkage(f) == LK_LOCAL) cx_err(cx_tok_of(f), "'%y' is used but never defined, and no other file can define it", f);
    if (perr || fn->body != BODY_DONE) return;
    CcSym *s = cx_low_fn(f, v);
    if (s->defined) { cx_err(cx_tok_of(f), "'%y' has the same name in the object file as another function (%s)", f, s->elfname); return; }
    if (linkage(f) == LK_VAGUE) {
        int d = fn->what == FN_DTOR, one = cdtor(f) && !fn->cls->nvb;
        group = one ? cx_mangle(f, d ? MV_D5 : MV_C5) : s->elfname;
        /* the linker keeps one group of each name, perhaps this one: D0 has to be in it for the others */
        if (one && d && (f->fl & SF_VIRTUAL)) { cx_need_fn(f, NEED_DEL); cx_need_fn(f, NEED_FN); }
        for (CcSym *x = s; x; x = x->also) {
            in_group(x, group, sec(".text.", one && v != NEED_DEL ? fn->low2->elfname : s->elfname));
            x->is_inline = 1;
            x->ext_decl = 1;
        }
    }
    for (CcSym *x = s; x; x = x->also) { if (f->section) x->section = f->section; if (f->fl & SF_USED) x->is_used = 1; x->is_extern = 0; }
    cx_lower_fn(f, v);
    if (perr) return;
    make_thunks(f, v, group);
}

/* functions defined here, in order */
static CxSym **fns;
static int nfns, fnscap;
void cx_note_fn(CxSym *f)
{
    fns = (CxSym **)cc_grow(fns, nfns, &fnscap, sizeof(CxSym *));
    fns[nfns++] = f;
}
static void want_fn(CxSym *f)
{
    if (f->fl & SF_DELETED) return;
    cx_need_fn(f, NEED_FN);
    if (cdtor(f) && f->fn->cls->nvb) cx_need_fn(f, NEED_BASE);
    if (f->fn->what == FN_DTOR && (f->fl & SF_VIRTUAL)) cx_need_fn(f, NEED_DEL);
}

/* ------------------------------------------------------------------ */
/* variables */
static CxSym **vars;
static int nvars, varscap;
static CxSym **vq;
static int nvq, vqcap, vqat;
void cx_note_var(CxSym *v)
{
    if (v->ustate & UV_LISTED) return;
    v->ustate |= UV_LISTED;
    cx_extend(v->init);
    vars = (CxSym **)cc_grow(vars, nvars, &varscap, sizeof(CxSym *));
    vars[nvars++] = v;
}
int cx_static_init(CxSym *v)
{
    if (v->ustate & UV_CHECKED) return (v->ustate & UV_DYN) != 0;
    v->ustate |= UV_CHECKED;
    if (v->cstate == CV_NOT) v->cstate = CV_UNKNOWN;            /* what it needs may be known by now */
    if (cx_eval_var(v) || !v->init || perr) return 0;
    v->ustate |= UV_DYN;
    return 1;
}
static int here(CxSym *v) { return (v->fl & SF_DEFINED) && !(v->fl & SF_EXTERN && !v->init); }
CcSym *cx_low_var(CxSym *v)
{
    cx_need_var(v);
    if (v->low) return v->low;
    const char *n = cx_mangle(v, 0);
    int lk = linkage(v), ro = 0;
    CcSym *s = lk == LK_LOCAL ? local_sym(n, SK_OBJ, 0) : cx_extern_sym(n, SK_OBJ, 0);
    v->low = s;
    s->kind = SK_OBJ;
    if (here(v)) ro = !cx_static_init(v);
    s->type = ctype(v->type, ro);
    s->file = v->file;
    s->line = v->line;
    s->align_attr = v->align;
    s->is_tls = (v->fl & SF_THREAD) != 0;
    if (v->fl & SF_WEAK) s->is_weak = 1;
    if (v->fl & SF_USED) s->is_used = 1;
    if (v->vis) s->visibility = v->vis - 1;
    if (v->section) s->section = v->section;
    if (here(v) && lk == LK_VAGUE) in_group(s, n, 0);
    return s;
}
void cx_need_var(CxSym *v)
{
    if (v->ustate & UV_NEED) return;
    v->ustate |= UV_NEED;
    if (!(v->fl & SF_DEFINED)) cx_tmpl_var(v);
    vq = (CxSym **)cc_grow(vq, nvq, &vqcap, sizeof(CxSym *));
    vq[nvq++] = v;
}
static void make_var(CxSym *v)
{
    if (v->ustate & UV_DONE) return;
    v->ustate |= UV_DONE;
    if (v->alias) { CcSym *s = cx_low_var(v); s->alias = v->alias; s->defined = 1; return; }
    if (!here(v)) { if (linkage(v) == LK_LOCAL) cx_err(cx_tok_of(v), "'%y' is used but never defined, and no other file can define it", v); return; }
    CcSym *s = cx_low_var(v);
    if (s->defined) { cx_err(cx_tok_of(v), "'%y' has the same name in the object file as another object (%s)", v, s->elfname); return; }
    if (!cx_static_init(v) && v->cval && v->cstate == CV_CONST) cx_emit_obj(s, v->cval);
    else {
        CvObj *z = cx_null_obj(v->type);
        Items l;
        l.h = l.t = 0;
        if (z) cx_emit_obj(s, z); else set_data(s, &l);
    }
}
CcSym *cx_low_guard(CxSym *v)
{
    const char *n = cx_mangle_guard(v, "GV");
    int lk = linkage(v), tls = (v->fl & SF_THREAD) != 0;
    CcSym *s;
    if (lk == LK_LOCAL) { s = cx_extern_sym(n, SK_OBJ, tls ? ty_uchar : ty_long); s->is_static = 1; }
    else s = cx_extern_sym(n, SK_OBJ, tls ? ty_uchar : ty_long);
    s->is_tls = tls;
    s->is_extern = 0;
    s->defined = 1;
    if (lk == LK_VAGUE) in_group(s, n, 0);
    return s;
}
/* ------------------------------------------------------------------ */
/* thread_local outside of functions, the way g++ has it: a function __tls_init in each file makes
 * all such objects of the file for the thread that calls it first (guarded by __tls_guard), and
 * everybody gets at such an object through a function _ZTW<name>, one of them in every file that uses
 * it (COMDAT), which calls _ZTH<name>: another name of the __tls_init of the file with the object.
 * When that file knows that nothing has to run there is no _ZTH: the reference to it is a weak one. */
int cx_tls_wrapped(CxSym *v)
{
    if (!(v->fl & SF_THREAD) || v->infn) return 0;
    if (!here(v)) return 1;
    if (cx_static_init(v)) return 1;
    Type *t = v->type;
    while (t->kind == T_array) t = t->elem;
    return !cx_is_ref(t) && cx_class_of(t) && cx_dtor(cx_class_of(t));
}
static CcSym *tls_init_name(CxSym *v)
{
    CcSym *h = cx_extern_sym(cx_mangle_guard(v, "TH"), SK_FUNC, 0);
    if (!h->type) h->type = cx_ginit_sym(1)->type;
    return h;
}
CcSym *cx_low_tlswrap(CxSym *v)
{
    const char *n = cx_mangle_guard(v, "TW");
    CcSym *w = cx_extern_sym(n, SK_FUNC, 0);
    if (w->type) return w;
    w->type = cx_low_fntype(ptr_to(cx_noref(v->type)));
    w->is_inline = 1;
    w->ext_decl = 1;
    if (linkage(v) == LK_LOCAL) w->is_static = 1;
    else { in_group(w, n, cx_fmt(".text.%s", n)); w->visibility = OBJ_VIS_HIDDEN; }
    cx_need_var(v);
    twq = (TlsJob *)cc_grow(twq, ntwq, &twqcap, sizeof(TlsJob));
    twq[ntwq].v = v;
    twq[ntwq++].w = w;
    return w;
}
static void make_tlswrap(TlsJob j)
{
    int mine = here(j.v);
    CcSym *h = mine ? cx_ginit_sym(1) : tls_init_name(j.v);
    if (!mine) h->is_weak = 1;
    cx_lower_tlswrap(j.v, j.w, h, !mine);
}
CcSym *cx_low_reftemp(CxSym *v, Type *t)
{
    CcSym *s = local_sym(cx_fmt("%s.%d", cx_mangle_guard(v, "GR"), ntmps++), SK_OBJ, ctype(t, 0));
    s->is_tls = (v->fl & SF_THREAD) != 0;
    s->defined = 1;
    return s;
}

/* ------------------------------------------------------------------ */
/* virtual tables and type information */
static CxClass **classes;
static int nclasses, clscap;
static CxClass **cq;
static int ncq, cqcap, cqat;
void cx_note_class(CxClass *c)
{
    if (!c->dyn) return;
    /* the key function: the first virtual one that is neither pure nor inline; the file that defines it
     * has the class's tables */
    if (!in_tmpl(c))
        for (CxSym *m = c->members; m; m = m->mnext) {
            if (m->kind != CS_FUNC || !(m->fl & SF_VIRTUAL) || (m->fl & (SF_PURE | SF_INLINE | SF_IMPLICIT | SF_DELETED | SF_CONSTEXPR))) continue;
            if (m->fn->cls != c) continue;
            c->keyfn = m;
            break;
        }
    classes = (CxClass **)cc_grow(classes, nclasses, &clscap, sizeof(CxClass *));
    classes[nclasses++] = c;
}
static int tables_here(CxClass *c) { return !c->keyfn || (c->keyfn->fl & SF_DEFINED); }
static void need_class(CxClass *c)
{
    if (c->need_vtab) return;
    c->need_vtab = 1;
    cq = (CxClass **)cc_grow(cq, ncq, &cqcap, sizeof(CxClass *));
    cq[ncq++] = c;
}
static CcSym *data_sym(const char *n, int lk, Type *t)
{
    CcSym *s = cx_extern_sym(n, SK_OBJ, t);
    if (lk == LK_LOCAL) s->is_static = 1;
    return s;
}
CcSym *cx_low_vtable(CxClass *c)
{
    if (!c->vtab) c->vtab = data_sym(cx_mangle_special("TV", c->type), class_linkage(c), array_of(vptr_t(), 1));
    need_class(c);
    return c->vtab;
}
CcSym *cx_low_vtt(CxClass *c)
{
    if (!c->vtt) c->vtt = data_sym(cx_mangle_special("TT", c->type), class_linkage(c), array_of(vptr_t(), 1));
    need_class(c);
    return c->vtt;
}
static void table_data(CcSym *s, CxVInfo *v, CxClass *rtti, int lk, const char *group)
{
    Items l;
    l.h = l.t = 0;
    s->type = array_of(vptr_t(), (uint32_t)(v->n ? v->n : 1));
    for (int i = 0; i < v->n && !perr; i++) {
        CxVComp *k = &v->c[i];
        Node *b = 0;
        int variant = k->kind == VC_DTOR0 ? NEED_DEL : NEED_FN;
        switch (k->kind) {
        case VC_VCALL: case VC_VBASE: case VC_TOP: if (k->val) b = num(k->val, ty_long); break;
        case VC_RTTI: if (!cc_cxx_nortti) b = addr(cx_low_typeinfo(rtti->type), 0); break;
        case VC_FUNC: case VC_DTOR1: case VC_DTOR0:
            if (k->adj || k->vcall || k->rcov) {
                cx_need_fn(k->fn, variant);
                b = addr(thunk_sym(k, k->kind == VC_DTOR0 ? MV_D0 : k->kind == VC_DTOR1 ? MV_D1 : MV_NONE), 0);
            } else b = addr(cx_low_fn(k->fn, variant), 0);
            break;
        case VC_PURE: {
            CcSym *p = cx_extern_sym(k->fn && (k->fn->fl & SF_DELETED) ? "__cxa_deleted_virtual" : "__cxa_pure_virtual", SK_FUNC, 0);
            if (!p->type) { p->type = mktype(T_func, 0, 1, 0); p->type->fret = ty_void; p->type->fproto = 1; }
            b = addr(p, 0);
            break;
        }
        default: break;
        }
        if (b) item(&l, (uint32_t)(8 * i), b->type, b);
    }
    set_data(s, &l);
    s->cosect = sec(".data.rel.ro.", s->elfname);
    if (lk != LK_LOCAL) in_group(s, group, s->cosect);
}
static void make_basics(void);
static void make_class(CxClass *c)
{
    if (!tables_here(c) || c->vtab_state) return;
    c->vtab_state = 1;
    int lk = class_linkage(c);
    CcSym *vt = cx_low_vtable(c);
    table_data(vt, cx_vtable(c), c, lk, vt->elfname);
    if (!cc_cxx_nortti && p_streq(vt->elfname, "_ZTVN10__cxxabiv123__fundamental_type_infoE")) make_basics();
    if (!c->nvb) return;
    CxVtt *t = cx_vtt(c);
    CcSym *tt = cx_low_vtt(c);
    Items l;
    l.h = l.t = 0;
    tt->type = array_of(vptr_t(), (uint32_t)t->n);
    for (int i = 0; i < t->n && !perr; i++) {
        CxVttEnt *e = &t->e[i];
        CcSym *in = vt;
        if (e->in) {
            in = data_sym(cx_mangle_ctorvt(c, e->inoff, e->in), lk, array_of(vptr_t(), 1));
            if (!in->defined) { table_data(in, cx_ctor_vtable(e->in, e->inoff, c), e->in, lk, vt->elfname); in->visibility = OBJ_VIS_HIDDEN; }
        }
        item(&l, (uint32_t)(8 * i), vptr_t(), addr(in, 8LL * e->idx));
    }
    set_data(tt, &l);
    tt->cosect = sec(".data.rel.ro.", tt->elfname);
    if (lk != LK_LOCAL) in_group(tt, vt->elfname, tt->cosect);
}

/* type_info objects (the Itanium C++ ABI, 2.9.5) */
static int basic(Type *t)               /* the run-time library has it */
{
    if (cx_is_enum(t) || cx_is_memptr(t) || cx_is_memfn(t)) return 0;
    return cx_is_void(t) || cx_is_nullptr(t) || cx_is_arith(t);
}
static int cv_flags(Type *t) { return cx_cv(t); }
static int unfinished(Type *t)          /* points to an incomplete class: 8 */
{
    while (t->kind == T_ptr && !cx_is_nullptr(t)) t = t->ptr_to;
    CxClass *c = cx_class_of(t);
    return c && !c->complete ? 8 : 0;
}
static void vmi_flags(CxClass *c, CxClass **seen, int *nseen, int max, int *fl)
{
    /* 1: a base class twice, not virtual; 2: one that is virtual, reached in two ways */
    for (int i = 0; i < c->nbases; i++) {
        CxClass *b = c->bases[i].cls;
        for (int k = 0; k < *nseen; k += 2) if (seen[k] == b) {
            if (c->bases[i].virt && seen[k + 1]) *fl |= 2; else *fl |= 1;
        }
        if (*nseen + 2 > max) return;
        seen[(*nseen)++] = b;
        seen[(*nseen)++] = c->bases[i].virt ? b : 0;
        vmi_flags(b, seen, nseen, max, fl);
    }
}
static Node *kind_ptr(const char *cls)
{
    return addr(cx_extern_sym(cx_fmt("_ZTVN10__cxxabiv1%d%sE", (int)p_slen(cls), cls), SK_OBJ, array_of(vptr_t(), 1)), 16);
}
static int basics;              /* this file has those of the basic types */
CcSym *cx_low_typeinfo(Type *t)
{
    t = cx_setcv(cx_noref(t), 0);
    CxClass *c = cx_class_of(t);
    const char *n = cx_mangle_special("TI", t), *kind;
    CcSym *s = cx_extern_sym(n, SK_OBJ, array_of(vptr_t(), 2));
    Items l;
    uint32_t sz = 16;
    int lk = 0;
    if (s->defined || (s->enumval && !basics)) return s;
    s->enumval = 1;                             /* asked for */
    if (basics && (basic(t) || (t->kind == T_ptr && basic(t->ptr_to)))) lk = LK_VAGUE;
    else if (basic(t) || (t->kind == T_ptr && basic(t->ptr_to) && !(cx_cv(t->ptr_to) & 2))) return s;
    if (c && c->complete && c->dyn && !tables_here(c)) return s;
    if (!lk) lk = type_linkage(t);
    l.h = l.t = 0;
    if (c && !c->complete) {
        lk = LK_LOCAL;                          /* only its address counts */
        kind = "17__class_type_info";
    }
    /* the name */
    const char *m = n + 4;                      /* after _ZTI */
    CcSym *ns = cx_extern_sym(cx_mangle_special("TS", t), SK_OBJ, 0);
    uint32_t k = p_slen(m), star = lk == LK_LOCAL;
    char *txt = (char *)heap_alloc(k + 2);
    if (star) txt[0] = '*';
    for (uint32_t i = 0; i <= k; i++) txt[i + star] = m[i];
    Node *q = cn(N_strlit, array_of(ty_char, k + star + 1));
    q->sval = txt;
    q->slen = k + star + 1;
    ns->type = cx_addcv(q->type, 1);
    Items nl;
    nl.h = nl.t = 0;
    item(&nl, 0, q->type, q);
    set_data(ns, &nl);
    if (lk == LK_LOCAL) ns->is_static = 1; else in_group(ns, ns->elfname, sec(".rodata.", ns->elfname));
    item(&l, 8, vptr_t(), addr(ns, 0));
    if (c && !c->complete) kind = "__class_type_info";
    else if (c) {
        CxBase *b = c->bases;
        if (!c->nbases) kind = "__class_type_info";
        else if (c->nbases == 1 && !b->virt && b->access == AC_PUBLIC && !b->off && (b->cls->is_empty || b->cls->dyn == c->dyn)) {
            kind = "__si_class_type_info";
            item(&l, 16, vptr_t(), addr(cx_low_typeinfo(b->cls->type), 0));
            sz = 24;
        } else {
            CxClass *seen[512];
            int nseen = 0, fl = 0;
            kind = "__vmi_class_type_info";
            vmi_flags(c, seen, &nseen, 512, &fl);
            item(&l, 16, ty_uint, num(fl, ty_uint));
            item(&l, 20, ty_uint, num(c->nbases, ty_uint));
            for (int i = 0; i < c->nbases; i++) {
                long long o = b[i].virt ? cx_vbase_slot(c, b[i].cls) : (long long)b[i].off;
                item(&l, (uint32_t)(24 + 16 * i), vptr_t(), addr(cx_low_typeinfo(b[i].cls->type), 0));
                item(&l, (uint32_t)(32 + 16 * i), ty_long, num(o * 256 + (b[i].virt ? 1 : 0) + (b[i].access == AC_PUBLIC ? 2 : 0), ty_long));
            }
            sz = (uint32_t)(24 + 16 * c->nbases);
        }
    } else if (cx_is_memptr(t) || cx_is_memfn(t)) {
        kind = "__pointer_to_member_type_info";
        item(&l, 16, ty_uint, num(cv_flags(t->ptr_to) | unfinished(t->ptr_to) | (cx_class_of(t->mcls)->complete ? 0 : 0x10) | (t->ptr_to->kind == T_func && (t->ptr_to->fq & FQ_NOEXCEPT) ? 0x40 : 0), ty_uint));
        item(&l, 24, vptr_t(), addr(cx_low_typeinfo(t->ptr_to), 0));
        item(&l, 32, vptr_t(), addr(cx_low_typeinfo(t->mcls), 0));
        sz = 40;
    } else if (t->kind == T_ptr) {
        kind = "__pointer_type_info";
        item(&l, 16, ty_uint, num(cv_flags(t->ptr_to) | unfinished(t->ptr_to) | (t->ptr_to->kind == T_func && (t->ptr_to->fq & FQ_NOEXCEPT) ? 0x40 : 0), ty_uint));
        item(&l, 24, vptr_t(), addr(cx_low_typeinfo(t->ptr_to), 0));
        sz = 32;
    } else if (basic(t)) kind = "__fundamental_type_info";
    else if (cx_is_enum(t)) kind = "__enum_type_info";
    else if (t->kind == T_array) kind = "__array_type_info";
    else kind = "__function_type_info";
    item(&l, 0, vptr_t(), kind_ptr(kind));
    s->type = array_of(vptr_t(), sz / 8);
    set_data(s, &l);
    s->cosect = sec(".data.rel.ro.", s->elfname);
    if (lk == LK_LOCAL) s->is_static = 1; else in_group(s, s->elfname, s->cosect);
    return s;
}
/* where the run-time library defines __fundamental_type_info: those of the basic types and pointers to them */
static void make_basics(void)
{
    Type *ts[] = { ty_void, ty_bool, ty_char, ty_schar, ty_uchar, ty_wchar, ty_char8, ty_char16, ty_char32, ty_short, ty_ushort, ty_int, ty_uint, ty_long, ty_ulong,
                   ty_llong, ty_ullong, ty_i128, ty_u128, ty_float, ty_double, ty_ldouble, ty_nullptr };
    basics = 1;
    for (int i = 0; i < (int)(sizeof ts / sizeof ts[0]) && !perr; i++) {
        if (!ts[i]) continue;
        cx_low_typeinfo(ts[i]);
        cx_low_typeinfo(ptr_to(ts[i]));
        cx_low_typeinfo(ptr_to(cx_addcv(ts[i], 1)));
    }
    basics = 0;
}

/* ------------------------------------------------------------------ */
/* the queues */
static void pump(void)
{
    while (!perr) {
        if (fqat < nfq) { FnJob j = fq[fqat++]; make_fn(j.f, j.v); }
        else if (vqat < nvq) make_var(vq[vqat++]);
        else if (cqat < ncq) make_class(cq[cqat++]);
        else if (twqat < ntwq) make_tlswrap(twq[twqat++]);
        else if (!cx_lower_more()) return;
    }
}
static int wanted(CxSym *v)
{
    if (v->ustate & UV_NEED) return 1;
    if (v->fl & SF_USED) return 1;
    int lk = linkage(v);
    if (lk == LK_EXT) return 1;
    if (v->tmpl || (v->scope && v->scope->kind == SC_CLASS && v->scope->sym->tmpl)) return 0;
    /* one nobody uses is still initialized and destroyed when somebody could see that */
    if (cx_static_init(v)) return 1;
    Type *t = v->type;
    while (t->kind == T_array) t = t->elem;
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(t);
    return c && cx_dtor(c);
}
static void globals(void)
{
    int again = 1;
    const char *first = 0;
    while (again && !perr) {
        again = 0;
        for (int i = 0; i < nvars && !perr; i++) {
            CxSym *v = vars[i];
            if ((v->ustate & UV_INIT) || !here(v) || !wanted(v)) continue;
            v->ustate |= UV_INIT;
            again = 1;
            cx_need_var(v);
            cx_ginit_var(v);
            /* the other files ask for it by the name of its initialization function */
            if (cx_tls_wrapped(v) && linkage(v) != LK_LOCAL && !perr) {
                CcSym *h = tls_init_name(v);
                h->alias = cx_ginit_sym(1)->elfname;
                h->defined = 1;
                h->is_weak = linkage(v) == LK_VAGUE;
            }
        }
        pump();
    }
    if (perr) return;
    cx_ginit_end(1, 0);
    for (CcSym *s = cc_unit.globals; s && !first; s = s->next_global) if (s->defined && !s->is_static) first = s->elfname;
    const char *n = cx_fmt("_GLOBAL__sub_I_%s", first ? first : "file");
    if (cx_ginit_end(0, n)) {
        CcSym *a = local_sym(".init_array.entry", SK_OBJ, vptr_t());
        Items l;
        l.h = l.t = 0;
        a->section = ".init_array";
        item(&l, 0, vptr_t(), addr(cx_ginit_sym(0), 0));
        set_data(a, &l);
    }
    pump();
}

/* ------------------------------------------------------------------ */
/* asm("..."); at namespace scope */
void cx_file_asm(void)
{
    Token *t = cur();
    P++;
    while (accept(TOK_VOLATILE)) { }
    expect(TOK_LPAR, "(");
    if (perr) return;
    if (peek() != TOK_STRLIT) { cx_err(cur(), "expected an asm string"); return; }
    Node *s = cx_unary();
    expect(TOK_RPAR, ")");
    expect(TOK_SEMI, ";");
    if (perr) return;
    if (s->kind != N_strlit) { cx_err(t, "expected an asm string"); return; }
    Node *n = mk(N_asm, t);
    n->op = 2;
    n->sval = s->sval;
    n->slen = s->slen;
    cx_add_fn(n);
}

/* ------------------------------------------------------------------ */
/* what every file knows without a declaration */
static void op_decl(int op, Type *ret, Type *a, Type *b, Type *c, int fq)
{
    Type *ty[3];
    Node *h = 0, *tail = 0;
    CxParam *ph = 0, *pt = 0;
    int n = 0;
    ty[0] = a; ty[1] = b; ty[2] = c;
    for (int i = 0; i < 3; i++) {
        if (!ty[i]) continue;
        Node *q = cx_param_node(ty[i]);
        CxParam *p = (CxParam *)zalloc(sizeof(CxParam));
        p->type = ty[i];
        if (tail) { tail->next = q; pt->next = p; } else { h = q; ph = p; }
        tail = q; pt = p;
        n++;
    }
    CxSym *f = cx_new_func(cx_opname(op), cx_func_type(ret, h, 0, fq), cx_global, 0, FN_PLAIN);
    f->fn->op = op;
    f->fn->params = ph;
    f->fn->nparams = f->fn->nreq = n;
    cx_add(cx_global, f, 0);
}
static void known_type(const char *name, Type *t)
{
    CxSym *s = cx_new_sym(CS_TYPEDEF, cx_intern(name), t, 0);
    cx_add(cx_global, s, 0);
}
static void va_class(void);
static void predeclare(void)
{
    va_class();
    known_type("__builtin_va_list", array_of(ty_va_tag, 1));
    known_type("__int128_t", ty_i128);
    known_type("__uint128_t", ty_u128);
    /* enum class std::align_val_t : size_t */
    CxSym *e = cx_new_sym(CS_ENUM, cx_intern("align_val_t"), 0, 0);
    Type *al = mktype(T_ulong, 8, 8, 0);
    al->is_enum = 1;
    al->cs = e;
    al->ptr_to = ty_ulong;
    e->type = al;
    e->val = 3;
    e->scope = cx_std;
    e->members = cx_new_scope(SC_ENUM, cx_std, e);
    cx_add(cx_std, e, 0);
    Type *vp = ptr_to(ty_void);
    static const int news[2] = { TOK_NEW, TOK_TYPEID }, dels[2] = { TOK_DELETE, TOK_THROW };
    for (int i = 0; i < 2; i++) {
        op_decl(news[i], vp, ty_ulong, 0, 0, 0);
        op_decl(news[i], vp, ty_ulong, al, 0, 0);
        op_decl(dels[i], ty_void, vp, 0, 0, FQ_NOEXCEPT);
        op_decl(dels[i], ty_void, vp, ty_ulong, 0, FQ_NOEXCEPT);
        op_decl(dels[i], ty_void, vp, al, 0, FQ_NOEXCEPT);
        op_decl(dels[i], ty_void, vp, ty_ulong, al, FQ_NOEXCEPT);
    }
}
static int match_all(void);
/* C's struct __va_list_tag as a class of C++, from its declaration */
static void va_class(void)
{
    static const char *const w[] = { "struct", "__va_list_tag", "{", "unsigned", "gp_offset", ";", "unsigned", "fp_offset", ";",
        "void", "*", "overflow_arg_area", ";", "void", "*", "reg_save_area", ";", "}", ";", 0 };
    Token *st = T;
    int sn = NT, sp = P, *sm = cx_match, n = 0;
    while (w[n]) n++;
    T = (Token *)zalloc((uint32_t)(n + 1) * (uint32_t)sizeof(Token));
    for (int i = 0; i <= n; i++) {
        int kw = 0;
        T[i].file = "<built-in>";
        T[i].line = 1;
        if (i == n) { T[i].kind = TOK_EOF; break; }
        T[i].text = cx_atom(w[i], p_slen(w[i]), &kw);
        T[i].slen = p_slen(w[i]);
        T[i].kind = kw ? (TokenKind)kw : TOK_IDENT;
    }
    NT = n + 1;
    P = 0;
    if (match_all()) {
        cx_top();
        CxBind *b = cx_find_here(cx_global, cx_intern("__va_list_tag"));
        if (b && b->sym && cx_sym_type(b->sym)) ty_va_tag = cx_sym_type(b->sym);
    }
    T = st; NT = sn; P = sp; cx_match = sm;
}
static int match_all(void)
{
    int cap = 256, n = 0;
    int *st = (int *)heap_alloc((uint32_t)cap * (uint32_t)sizeof(int));
    cx_match = (int *)zalloc((uint32_t)(NT + 1) * (uint32_t)sizeof(int));
    for (int i = 0; i < NT; i++) {
        TokenKind k = T[i].kind;
        if (k == TOK_LPAR || k == TOK_LBRACE || k == TOK_LBRACK) {
            if (n >= cap) {
                int *q = (int *)heap_alloc((uint32_t)cap * 2u * (uint32_t)sizeof(int));
                for (int j = 0; j < n; j++) q[j] = st[j];
                st = q;
                cap *= 2;
            }
            st[n++] = i;
        } else if (k == TOK_RPAR || k == TOK_RBRACE || k == TOK_RBRACK) {
            if (!n) { cx_err(&T[i], "'%k' without its opening bracket", &T[i]); return 0; }
            TokenKind o = T[st[n - 1]].kind;
            if ((k == TOK_RPAR) != (o == TOK_LPAR) || (k == TOK_RBRACE) != (o == TOK_LBRACE)) { cx_err(&T[i], "expected the bracket that closes '%k' of line %d, got '%k'", &T[st[n - 1]], T[st[n - 1]].line, &T[i]); return 0; }
            cx_match[st[--n]] = i;
        }
    }
    if (n) { cx_err(&T[st[n - 1]], "'%k' is never closed", &T[st[n - 1]]); return 0; }
    return 1;
}

Node *cx_unit(void)
{
    prog = mk(N_prog, &T[0]);
    progtail = 0;
    exts = 0; extcap = nexts = 0;
    cx_base_init();
    cx_std_tokens();
    if (!match_all()) return 0;
    predeclare();
    while (!perr && peek() != TOK_EOF) cx_top();
    if (perr || cc_nerrors) return 0;
    P = NT - 1;
    cx_scope = cx_global;
    for (int i = 0; i < nfns; i++) if (linkage(fns[i]) != LK_VAGUE && (linkage(fns[i]) == LK_EXT || !(fns[i]->fl & SF_INLINE))) want_fn(fns[i]);
        else if (fns[i]->fl & SF_USED) want_fn(fns[i]);
    cx_ginit_start();
    pump();
    for (int i = 0; i < nclasses && !perr; i++) if (classes[i]->keyfn && (classes[i]->keyfn->fl & SF_DEFINED) && class_linkage(classes[i]) != LK_LOCAL) need_class(classes[i]);
    pump();
    if (!perr) globals();
    if (perr || cc_nerrors) return 0;
    return prog;
}
