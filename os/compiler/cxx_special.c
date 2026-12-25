/* cxx_special.c -- the special members: which ones a class gets, whether they are deleted, trivial or
 * throw, inherited constructors, what a constructor initializes, the bodies of implicit and defaulted members. */
#include "cxx_class.h"

/* ------------------------------------------------------------------ */
/* the special members */

int ctor_kind(CxClass *c, CxSym *f)              /* CT_*, or -1 */
{
    CxParam *p = f->fn->params;
    if (f->fn->inherited) return -1;
    if (f->fn->nreq == 0) return CT_DEFAULT;
    if (f->fn->nreq == 1 && !f->type->fvariadic && cx_is_ref(p->type) && cx_class_of(p->type->ptr_to) == c) return p->type->cx == CX_LREF ? CT_COPY : CT_MOVE;
    return -1;
}
/* 1 copy, 2 move assignment, else 0 */
int assign_kind(CxClass *c, CxSym *f)
{
    CxParam *p = f->fn->params;
    if (f->fn->op != TOK_ASSIGN || !p || p->next || (f->fl & SF_STATIC) || f->type->fvariadic) return 0;
    if (cx_is_ref(p->type)) return cx_class_of(p->type->ptr_to) != c ? 0 : p->type->cx == CX_LREF ? 1 : 2;
    return cx_class_of(p->type) == c;
}
static int const_param(CxSym *f)
{
    CxParam *p = f->fn->params;
    return !p || !cx_is_ref(p->type) || (cx_cv(p->type->ptr_to) & 1);
}
/* special members with a requires clause: those that do not hold, and those another one of the same kind that does
 * is more constrained than, are as good as not there */
static void fit_list(CxClass *c, const char *name, int dt)
{
    CxBind *b = cx_find_here(c->scope, name);
    int any = 0;
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
        if (x->kind != CS_FUNC || !x->fn->tokreq || (!dt && ctor_kind(c, x) < 0 && !assign_kind(c, x))) continue;
        any = 1;
        if (!cx_fn_fits(x)) x->fl |= SF_HIDDEN;
    }
    if (!any) return;
    for (CxSym *x = b->sym; x; x = x->next) for (CxSym *y = b->sym; y; y = y->next) {
        if (x == y || x->kind != CS_FUNC || y->kind != CS_FUNC || ((x->fl | y->fl) & SF_HIDDEN) || (!x->fn->tokreq && !y->fn->tokreq) || !cx_same_fn(x->type, y->type)) continue;
        if (cx_con_order(x, y) < 0) y->fl |= SF_HIDDEN;
    }
    if (dt) for (CxSym *x = b->sym; x; x = x->next) if (x->kind == CS_FUNC && !(x->fl & SF_HIDDEN)) c->dtor = x;
}
static void fit_specials(CxClass *c)
{
    fit_list(c, cx_n_ctor, 0);
    fit_list(c, cx_opname(TOK_ASSIGN), 0);
    fit_list(c, cx_n_dtor, 1);
}
CxSym *cx_find_ctor(CxClass *c, int which)
{
    CxBind *b = cx_find_here(c->scope, cx_n_ctor);
    CxSym *r = 0;
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
        if (x->kind != CS_FUNC || (x->fl & SF_HIDDEN) || ctor_kind(c, x) != which) continue;
        if (which != CT_COPY || const_param(x)) return x;
        r = x;
    }
    if (!r && which == CT_COPY) {
        /* X(const X & = something) is one, too */
        for (CxSym *x = b ? b->sym : 0; x; x = x->next)
            if (x->kind == CS_FUNC && x->fn->params && x->fn->nreq == 0 && cx_is_ref(x->fn->params->type) && x->fn->params->type->cx == CX_LREF && cx_class_of(x->fn->params->type->ptr_to) == c) return x;
    }
    return r;
}
static CxSym *find_assign(CxClass *c, int move)
{
    CxBind *b = cx_find_here(c->scope, cx_opname(TOK_ASSIGN));
    CxSym *r = 0;
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
        if (x->kind != CS_FUNC || (x->fl & SF_HIDDEN) || assign_kind(c, x) != (move ? 2 : 1)) continue;
        if (move || const_param(x)) return x;
        r = x;
    }
    return r;
}
CxSym *sub_special(CxClass *m, int k)
{
    CxSym *f = 0;
    switch (k) {
    case SM_DEF:
        f = cx_find_ctor(m, CT_DEFAULT);
        if (!f && m->tmplctor) {
            CxPos sv;
            cx_save(&sv);
            cx_trap++;
            f = cx_ctor_for(m, 0, CF_EXPLICIT, 0);
            cx_restore(&sv);
        }
        return f;
    case SM_COPY: return cx_find_ctor(m, CT_COPY);
    case SM_MOVE: f = cx_find_ctor(m, CT_MOVE); return f ? f : cx_find_ctor(m, CT_COPY);
    case SM_CASSIGN: return find_assign(m, 0);
    case SM_MASSIGN: f = find_assign(m, 1); return f ? f : find_assign(m, 0);
    default: return m->dtor;
    }
}

typedef struct { int triv, del, mut; } Facts;           /* mut: the copy takes X&, not const X& */
static void fact_sub(CxClass *c, CxClass *m, int k, CxSym *fld, Facts *r)
{
    CxSym *f = sub_special(m, k);
    int cv = fld ? cx_cv(fld->type) : 0;
    Type *obj = fld ? m->type : c->type;
    if (k == SM_DEF && fld && fld->tokinit) { r->triv = 0; }
    else {
        if (k == SM_DEF && c->is_union && (!f || !(f->fl & SF_TRIVIAL))) {
            int any = 0;
            for (CxSym *x = c->members; x; x = x->mnext) if (x->kind == CS_FIELD && x->tokinit) any = 1;
            r->triv = 0;
            if (!any) r->del = 1;
            return;
        }
        if (!f || (f->fl & SF_DELETED) || !cx_accessible(f, m, obj)) r->del = 1;
        else if (!(f->fl & SF_TRIVIAL)) { r->triv = 0; if (c->is_union && k != SM_DEF) r->del = 1; }
        if (f && !const_param(f) && (k == SM_COPY || k == SM_CASSIGN)) r->mut = 1;
        if (k == SM_DEF && (cv & 1) && f && !(f->fl & SF_USERPROV) && !cx_const_default(m)) r->del = 1;
        if ((k == SM_CASSIGN || k == SM_MASSIGN) && (cv & 1)) r->del = 1;
    }
    if (k <= SM_MOVE && m->dtor && ((m->dtor->fl & SF_DELETED) || !cx_accessible(m->dtor, m, obj))) r->del = 1;
}
/* what the implicit or defaulted special member k of c would be like */
static Facts facts(CxClass *c, int k)
{
    Facts r;
    r.triv = 1; r.del = 0; r.mut = 0;
    if (k != SM_DTOR && c->dyn) r.triv = 0;
    for (int i = 0; i < c->nbases; i++) fact_sub(c, c->bases[i].cls, k, 0, &r);
    for (int i = 0; i < c->nvb; i++) if (!c->is_abstract) fact_sub(c, c->vb[i].cls, k, 0, &r);
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
        Type *e = elem_of(m->type);
        if (cx_is_ref(m->type)) {
            if (k == SM_DEF) { r.triv = 0; if (!m->tokinit) r.del = 1; }
            else if (k == SM_COPY) { if (m->type->cx == CX_RREF) r.del = 1; }
            else if (k == SM_CASSIGN || k == SM_MASSIGN) r.del = 1;
            continue;
        }
        CxClass *mc = cx_class_of(e);
        if (mc) { fact_sub(c, mc, k, m, &r); continue; }
        if (k == SM_DEF) {
            if (m->tokinit) r.triv = 0;
            else if ((cx_cv(m->type) & 1) && !c->is_union) r.del = 1;
        } else if ((k == SM_CASSIGN || k == SM_MASSIGN) && (cx_cv(m->type) & 1)) r.del = 1;
    }
    return r;
}
/* the exception specifier of a destructor that says nothing: noexcept, unless that of a member or base is not */
int cx_dtor_implicit_nothrow(CxClass *c)
{
    for (int i = 0; i < c->nbases; i++) if (!cx_dtor_nothrow(c->bases[i].cls)) return 0;
    for (CxSym *m = c->members; m; m = m->mnext) {
        CxClass *k = m->kind == CS_FIELD && !cx_is_ref(m->type) ? cx_class_of(elem_of(m->type)) : 0;
        if (k && !cx_dtor_nothrow(k)) return 0;
    }
    return 1;
}

static CxSym *implicit(CxClass *c, const char *name, int what, Type *ret, Type *param)
{
    Token *t = cx_tok_of(c->sym);
    Node *pn = param ? cx_param_node(param) : 0;
    CxSym *f = cx_new_func(name, cx_func_type(ret, pn, 0, 0), c->scope, t, what);
    f->fl = SF_IMPLICIT | SF_INLINE | SF_DEFAULTED | SF_DEFINED | SF_CONSTEXPR;
    f->fn->body = BODY_SYNTH;
    if (param) {
        CxParam *p = (CxParam *)zalloc(sizeof(CxParam));
        p->type = param;
        p->tok = t;
        f->fn->params = p;
        f->fn->nparams = 1;
        f->fn->nreq = 1;
    }
    if (what == FN_PLAIN) f->fn->op = TOK_ASSIGN;
    cx_add(c->scope, f, t);
    add_member(c, f);
    return f;
}
static void set_special(CxSym *f, Facts r)
{
    if (r.del) f->fl |= SF_DELETED;
    if (r.triv && !(f->fl & SF_USERPROV)) f->fl |= SF_TRIVIAL;
}

int cx_overrides(CxSym *a, CxSym *b)
{
    if (a->kind != CS_FUNC || b->kind != CS_FUNC || a->name != b->name || a->fn->what != b->fn->what) return 0;
    if (a->fn->what == FN_DTOR) return 1;
    if (a->fn->what == FN_CONV && !cx_same(a->type->fret, b->type->fret)) return 0;
    return cx_same_fn(a->type, b->type);
}
static int covariant_ok(CxClass *c, Type *d, Type *b)
{
    if (cx_same(d, b)) return 1;
    if (d->kind != T_ptr || b->kind != T_ptr || d->cx != b->cx || d->cx == CX_NULLPTR) return 0;
    Type *x = d->ptr_to, *y = b->ptr_to;
    CxClass *k = cx_class_of(x), *l = cx_class_of(y);
    CxPath p;
    if (!k || !l || (cx_cv(x) & ~cx_cv(y)) || (!cx_is_ref(d) && cx_cv(d) != cx_cv(b))) return 0;
    if (k == l) return 1;
    if (k != c && !cx_complete(x)) return 0;
    return cx_base_path(k, l, &p) == 1 && cx_base_ok(k, l);
}
/* the virtual functions of b and its bases that f overrides: checked, and counted */
static int check_over(CxClass *c, CxClass *b, CxSym *f)
{
    int n = 0;
    Token *t = cx_tok_of(f);
    CxBind *h = b->is_poly ? cx_find_here(b->scope, f->name) : 0;
    for (CxSym *x = h ? h->sym : 0; x && !perr; x = x->next) {
        if (x->kind != CS_FUNC || !(x->fl & SF_VIRTUAL) || !cx_overrides(f, x)) continue;
        n++;
        if (x->fl & SF_FINAL) { cx_err(t, "'%y' overrides the final function '%y'", f, x); return n; }
        if (f->fn->what != FN_DTOR && !covariant_ok(c, f->type->fret, x->type->fret)) { cx_err(t, "the return type of '%y' does not go with that of '%y'", f, x); return n; }
        if (f->fn->toknoex) cx_noexcept_parse(f);
        if (x->fn->toknoex) cx_noexcept_parse(x);
        if ((x->type->fq & FQ_NOEXCEPT) && !(f->type->fq & FQ_NOEXCEPT) && !(f->fl & SF_DELETED)) { cx_err(t, "'%y' may throw, '%y' may not", f, x); return n; }
        if (!(x->fl & SF_DELETED) != !(f->fl & SF_DELETED)) { cx_err(t, f->fl & SF_DELETED ? "the deleted function '%y' overrides '%y'" : "'%y' overrides the deleted function '%y'", f, x); return n; }
    }
    if (n) return n;
    for (int i = 0; i < b->nbases && !perr; i++) n += check_over(c, b->bases[i].cls, f);
    return n;
}
static void mark_virtual(CxClass *c, CxSym *f)
{
    int n = 0;
    Token *t = cx_tok_of(f);
    if (f->fn->what == FN_CTOR || (f->fl & SF_STATIC)) {
        if (f->fl & (SF_OVERRIDE | SF_FINAL | SF_PURE)) cx_err(t, "'%y' is not virtual", f);
        return;
    }
    if (c->is_poly) for (int i = 0; i < c->nbases && !perr; i++) n += check_over(c, c->bases[i].cls, f);
    if (perr) return;
    if (n) f->fl |= SF_VIRTUAL;
    if ((f->fl & SF_OVERRIDE) && !n) { cx_err(t, "'%y' is marked 'override' but overrides nothing", f); return; }
    if ((f->fl & SF_FINAL) && !(f->fl & SF_VIRTUAL)) { cx_err(t, "'%y' is marked 'final' but is not virtual", f); return; }
    if ((f->fl & SF_PURE) && !(f->fl & SF_VIRTUAL)) { cx_err(t, "'%y' is pure but not virtual", f); return; }
    if (f->fl & SF_VIRTUAL) {
        if (c->is_union) { cx_err(t, "a union cannot have virtual functions"); return; }
        c->is_poly = 1;
    }
}

/* the parameters of an explicitly defaulted function are those of a function that can be */
int defaultable(CxClass *c, CxSym *f)
{
    if (f->fn->what == FN_DTOR) return SM_DTOR;
    if (f->fn->what == FN_CTOR) { int k = ctor_kind(c, f); return k == CT_DEFAULT && f->fn->nparams ? -1 : k == CT_DEFAULT ? SM_DEF : k == CT_COPY ? SM_COPY : k == CT_MOVE ? SM_MOVE : -1; }
    if (f->fn->op == TOK_ASSIGN) { int k = assign_kind(c, f); return k == 1 ? SM_CASSIGN : k == 2 ? SM_MASSIGN : -1; }
    if (f->fn->op == TOK_EQ || f->fn->op == TOK_NE || f->fn->op == TOK_SPACESHIP || f->fn->op == TOK_LT || f->fn->op == TOK_LE || f->fn->op == TOK_GT || f->fn->op == TOK_GE)
        return cc_cxx >= 20 ? 100 : -1;
    return -1;
}
void cx_check_defaulted(CxSym *f, Token *t)
{
    CxClass *c = f->fn->cls;
    int k = c ? defaultable(c, f) : -1;
    if (k < 0) { cx_err(t, "'%y' cannot be defaulted", f); return; }
    if (k == 100) return;
    Facts r = facts(c, k);
    if (r.del) cx_err(t, "'%y' is defaulted, but it would be deleted", f);
}

/* using Base::Base: at the end of the class */
static CxSym **inh;
static int ninh, capinh;
void cx_inherit_ctors(CxSym *u)
{
    CxClass *b = (CxClass *)u->tinfo, *c = cx_cls;
    int ok = 0;
    for (int i = 0; i < c->nbases; i++) if (c->bases[i].cls == b) ok = 1;
    if (!ok) { cx_err(cx_tok_of(u), "'%y' is not a direct base of '%y'", b->sym, c->sym); return; }
    inh = (CxSym **)cc_grow(inh, ninh, &capinh, (uint32_t)sizeof(CxSym *));
    u->scope = c->scope;
    inh[ninh++] = u;
}
/* c's constructor that hands on to the base's x */
CxSym *cx_inherit_ctor(CxClass *c, CxSym *x, CxSym *u)
{
    CxSym *f = cx_new_func(cx_n_ctor, x->type, c->scope, cx_tok_of(u), FN_CTOR);
    f->fl = SF_IMPLICIT | SF_INLINE | SF_DEFINED | (x->fl & (SF_CONSTEXPR | SF_CONSTEVAL | SF_EXPLICIT | SF_DELETED));
    f->access = x->access;
    f->fn->body = BODY_SYNTH;
    f->fn->inherited = x;
    f->fn->nparams = x->fn->nparams;
    f->fn->nreq = x->fn->nreq;
    CxParam *tail = 0;
    for (CxParam *p = x->fn->params; p; p = p->next) {
        CxParam *q = (CxParam *)heap_alloc(sizeof(CxParam));
        *q = *p;
        q->next = 0; q->var = 0; q->name = 0;
        if (tail) tail->next = q; else f->fn->params = q;
        tail = q;
    }
    return f;
}
static void inherit(CxClass *c)
{
    for (int i = 0; i < ninh; i++) {
        CxSym *u = inh[i];
        if (!u || u->scope != c->scope) continue;
        inh[i] = 0;
        CxClass *b = (CxClass *)u->tinfo;
        CxBind *h = cx_find_here(b->scope, cx_n_ctor);
        CxSym *last = 0;
        for (CxSym *x = h ? h->sym : 0; x; x = x->next) last = x;
        for (CxSym *x = h ? h->sym : 0; x; x = x->next) {
            if (x->kind == CS_TMPL) cx_inherit_tmpl(c, x, u);
            if (x->kind == CS_FUNC && ctor_kind(b, x) < 0 && !(x->fl & SF_HIDDEN)) {
                CxBind *m = cx_find_here(c->scope, cx_n_ctor);
                int dup = 0;
                for (CxSym *y = m ? m->sym : 0; y; y = y->next) if (y->kind == CS_FUNC && cx_same_fn(y->type, x->type)) dup = 1;
                if (x->type->fvariadic) { cx_nyi(cx_tok_of(u), "inherited constructors with '...'"); return; }
                if (!dup) {
                    CxSym *f = cx_inherit_ctor(c, x, u);
                    cx_add(c->scope, f, cx_tok_of(u));
                    add_member(c, f);
                }
            }
            if (x == last) break;
        }
    }
    while (ninh && !inh[ninh - 1]) ninh--;
}

/* the members the compiler declares, and what the others are like */
/* a class that is a base of c more than once */
static int repeated(CxClass *c, CxClass *k)
{
    CxPath p;
    for (int i = 0; i < k->nbases; i++) if (cx_base_path(c, k->bases[i].cls, &p) == 2 || repeated(c, k->bases[i].cls)) return 1;
    return 0;
}

void cx_class_special(CxClass *c)
{
    Type *cr = cx_ref(cx_setcv(c->type, 1), 0), *mr = cx_ref(c->type, 0), *rr = cx_ref(c->type, 1);
    CxSym *sp[6];
    CxClass *svc = cx_cls;
    for (int i = 0; i < 6; i++) sp[i] = 0;
    cx_cls = c;
    /* what the user declared: provided by him unless it is = default or = delete right there */
    int userprov = 0, explicitc = 0;
    for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FUNC && !(m->fl & (SF_DEFAULTED | SF_DELETED | SF_IMPLICIT))) m->fl |= SF_USERPROV;
    CxBind *b = cx_find_here(c->scope, cx_n_ctor);
    for (CxSym *f = b ? b->sym : 0; f; f = f->next) {
        c->decl_ctor = 1;
        if (f->kind == CS_TMPL) { c->tmplctor = 1; userprov = 1; continue; }
        if (f->kind != CS_FUNC) continue;
        if (f->fl & SF_USERPROV) userprov = 1;
        if (f->fl & SF_EXPLICIT) explicitc = 1;
        int k = ctor_kind(c, f);
        if (k == CT_COPY) c->decl_copy = 1;
        if (k == CT_MOVE) c->decl_move = 1;
        CxParam *p = f->fn->params;
        if (p && !cx_is_ref(p->type) && cx_class_of(p->type) == c && f->fn->nreq <= 1) { cx_err(cx_tok_of(f), "the constructor '%y' needs a reference", f); break; }
    }
    c->user_ctor = (uint8_t)userprov;
    b = cx_find_here(c->scope, cx_opname(TOK_ASSIGN));
    for (CxSym *f = b ? b->sym : 0; f; f = f->next) {
        if (f->kind != CS_FUNC) continue;
        int k = assign_kind(c, f);
        if (k == 1) c->decl_cassign = 1;
        if (k == 2) c->decl_massign = 1;
    }
    if (cc_cxx >= 20) fit_specials(c);
    if (c->dtor) c->decl_dtor = 1;
    int decl_any_ctor = c->decl_ctor;
    inherit(c);
    if (perr) { cx_cls = svc; return; }
    if (!decl_any_ctor && !c->nocreate) sp[SM_DEF] = implicit(c, cx_n_ctor, FN_CTOR, ty_void, 0);
    if (!c->decl_copy) {
        Facts r = facts(c, SM_COPY);
        sp[SM_COPY] = implicit(c, cx_n_ctor, FN_CTOR, ty_void, r.mut ? mr : cr);
        if (c->decl_move || c->decl_massign) sp[SM_COPY]->fl |= SF_DELETED;
    }
    int nomove = c->decl_copy || c->decl_move || c->decl_cassign || c->decl_massign || c->decl_dtor;
    if (!nomove && !facts(c, SM_MOVE).del) sp[SM_MOVE] = implicit(c, cx_n_ctor, FN_CTOR, ty_void, rr);
    if (!c->decl_cassign) {
        Facts r = facts(c, SM_CASSIGN);
        sp[SM_CASSIGN] = implicit(c, cx_opname(TOK_ASSIGN), FN_PLAIN, mr, r.mut ? mr : cr);
        if (c->decl_move || c->decl_massign) sp[SM_CASSIGN]->fl |= SF_DELETED;
    }
    if (!nomove && !facts(c, SM_MASSIGN).del) sp[SM_MASSIGN] = implicit(c, cx_opname(TOK_ASSIGN), FN_PLAIN, mr, rr);
    if (!c->dtor) c->dtor = implicit(c, cx_n_dtor, FN_DTOR, ty_void, 0);
    if (!c->dtor->fn->noexspec) {
        if (cx_dtor_implicit_nothrow(c)) c->dtor->type->fq |= FQ_NOEXCEPT; else c->dtor->type->fq &= (uint8_t)~FQ_NOEXCEPT;
    }
    for (CxSym *m = c->members; m && !perr; m = m->mnext) if (m->kind == CS_FUNC) mark_virtual(c, m);
    if (perr) { cx_cls = svc; return; }
    c->dyn = c->is_poly || c->nvb;

    /* trivial? deleted? */
    for (CxSym *m = c->members; m && !perr; m = m->mnext) {
        if (m->kind != CS_FUNC || !(m->fl & SF_DEFAULTED) || m->fn->inherited) continue;
        int k = defaultable(c, m);
        if (k < 0) { cx_err(cx_tok_of(m), "'%y' cannot be defaulted", m); break; }
        if (k == 100) continue;
        Facts r = facts(c, k);
        if (k == SM_DTOR && (m->fl & SF_VIRTUAL)) r.triv = 0;
        set_special(m, r);
        /* a defaulted move that is deleted is left out of overload resolution */
        if ((k == SM_MOVE || k == SM_MASSIGN) && r.del) m->fl |= SF_HIDDEN;
    }
    if (perr) { cx_cls = svc; return; }
    CxSym *f;
    f = cx_find_ctor(c, CT_DEFAULT); c->triv_ctor = f && (f->fl & SF_TRIVIAL) && !(f->fl & SF_DELETED);
    CxSym *cc = cx_find_ctor(c, CT_COPY), *mc = cx_find_ctor(c, CT_MOVE);
    c->triv_copy = cc && (cc->fl & SF_TRIVIAL) && !(cc->fl & SF_DELETED);
    c->triv_move = mc && (mc->fl & SF_TRIVIAL) && !(mc->fl & SF_DELETED);
    f = find_assign(c, 0); c->triv_cassign = f && (f->fl & SF_TRIVIAL) && !(f->fl & SF_DELETED);
    f = find_assign(c, 1); c->triv_massign = f && (f->fl & SF_TRIVIAL) && !(f->fl & SF_DELETED);
    c->triv_dtor = (c->dtor->fl & SF_TRIVIAL) != 0;
    c->user_dtor = (c->dtor->fl & SF_USERPROV) != 0;
    /* by address when the bytes alone do not make a copy */
    int some = 0, bad = !c->triv_dtor;
    b = cx_find_here(c->scope, cx_n_ctor);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
        if (x->kind != CS_FUNC) continue;
        int k = ctor_kind(c, x);
        if (k != CT_COPY && k != CT_MOVE) continue;
        if (x->fl & (SF_DELETED | SF_HIDDEN)) continue;
        some = 1;
        if (!(x->fl & SF_TRIVIAL)) bad = 1;
    }
    c->nontriv_call = bad || !some;

    /* an aggregate? standard layout? a POD for the layout of what contains it? */
    int priv = 0, pub = 0, prot = 0, fields = 0, basefields = 0;
    c->is_agg = !userprov && !explicitc && !c->is_poly && !c->nvb && !(cc_cxx >= 20 && decl_any_ctor);       /* a virtual base further up counts, too, as in g++ */
    c->is_stdlayout = !c->dyn;
    c->is_pod = !userprov && !explicitc && !c->dyn && !c->nbases && !c->user_dtor && !c->has_nsdmi;
    b = cx_find_here(c->scope, cx_n_ctor);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) if ((x->kind == CS_FUNC && x->fn->inherited) || (x->kind == CS_TMPL && x->under)) c->is_agg = 0;
    b = cx_find_here(c->scope, cx_opname(TOK_ASSIGN));
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) if (x->kind == CS_FUNC && assign_kind(c, x) == 1 && (x->fl & SF_USERPROV)) c->is_pod = 0;
    int empty = !c->dyn, nearly = c->dyn, nnear = 0;
    c->has_empty = 0;
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD) continue;
        Field *fl = m->field;
        CxClass *k = cx_is_ref(m->type) ? 0 : cx_class_of(elem_of(m->type));
        if (fl->is_bitfield && !m->name) {
            if (fl->bit_width) empty = nearly = 0;
            fields++;
            if (m->access == AC_PUBLIC) pub = 1; else if (m->access == AC_PROTECTED) prot = 1; else priv = 1;
            continue;
        }
        if (!((m->val & 1) && k && k->is_empty && m->type->kind != T_array)) empty = nearly = 0;
        fields++;
        if (m->access == AC_PUBLIC) pub = 1; else if (m->access == AC_PROTECTED) prot = 1; else priv = 1;
        if (cx_is_ref(m->type)) { c->is_pod = 0; c->is_stdlayout = 0; c->has_ref = 1; continue; }
        if (m->val & 1) c->is_pod = 0;          /* [[no_unique_address]] */
        if (m->fl & SF_MUTABLE) c->has_mutable = 1;
        if (cx_cv(m->type) & 1) c->has_constm = 1;
        if (!k) continue;
        if (!k->is_pod) c->is_pod = 0;
        if (!k->is_stdlayout) c->is_stdlayout = 0;
        if (k->has_empty) c->has_empty = 1;
        if (k->has_mutable) c->has_mutable = 1;
    }
    if (priv || prot) { c->is_agg = 0; c->is_pod = 0; }
    if (priv + prot + pub > 1) c->is_stdlayout = 0;
    for (int i = 0; i < c->nbases; i++) {
        CxClass *k = c->bases[i].cls;
        if (c->bases[i].virt || c->bases[i].access != AC_PUBLIC) c->is_agg = 0;
        if (!k->is_empty) empty = 0;
        if (!k->is_empty || k->has_fields) basefields++;
        if (!c->bases[i].virt && !k->is_empty) { if (!k->nearly || nnear) nearly = 0; else nnear = 1; }
        if (!k->is_stdlayout) c->is_stdlayout = 0;
        if (k->has_empty) c->has_empty = 1;
        if (k->has_mutable) c->has_mutable = 1;
    }
    if (basefields > 1 || (basefields && fields)) c->is_stdlayout = 0;
    if (c->is_stdlayout && c->nbases) {
        /* no base is of the type of the first member, or there twice */
        CxSym *m = c->members;
        while (m && m->kind != CS_FIELD) m = m->mnext;
        CxClass *k = m && !cx_is_ref(m->type) ? cx_class_of(m->type) : 0;
        for (int i = 0; i < c->nbases; i++) if (k == c->bases[i].cls) c->is_stdlayout = 0;
        if (repeated(c, c)) c->is_stdlayout = 0;
    }
    c->has_fields = fields != 0;
    c->is_empty = (uint8_t)empty;
    c->nearly = (uint8_t)nearly;             /* (the layout has a word in it, too) */
    if (empty) c->has_empty = 1;
    /* conversion functions, those of the bases, too */
    b = cx_find_here(c->scope, cx_n_conv);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) cx_set_add(&c->convs, x);
    for (int i = 0; i < c->nbases; i++) {
        CxClass *k = c->bases[i].cls;
        for (int j = 0; j < k->convs.n; j++) {
            CxSym *x = k->convs.v[j], *g = cx_strip_using(x);
            int hid = 0;
            for (CxSym *y = b ? b->sym : 0; y; y = y->next) {
                CxSym *h = cx_strip_using(y);
                if (h->kind == CS_FUNC && g->kind == CS_FUNC && cx_same(h->type->fret, g->type->fret)) hid = 1;
            }
            if (!hid) cx_set_add(&c->convs, x);
        }
    }
    cx_cls = svc;
}

/* ------------------------------------------------------------------ */
/* constructors: what they initialize, in which order */
typedef struct MI MI;
struct MI { CxClass *base; int virt; CxSym *m; int how; Node *args; Token *t; int used; MI *next; };

static void add_init(CxFunc *fn, CxMemInit **tail, CxClass *base, int virt, CxSym *m, Node *init)
{
    CxMemInit *i = (CxMemInit *)zalloc(sizeof(CxMemInit));
    i->base = base; i->virt = virt; i->member = m; i->init = init;
    if (*tail) (*tail)->next = i; else fn->inits = i;
    *tail = i;
}
static Node *mi_value(MI *i, Type *ty)
{
    Node *n = cx_init(ty, i->how, i->args, i->t);
    if (perr) return 0;
    if (cx_is_ref(ty)) {
        Node *a = n;
        while (a && a->kind == N_cast) a = a->a;
        if (a && a->kind == N_addr && NK(a->a) == N_cxtemp) { cx_err(i->t, "a reference member is bound to a temporary"); return 0; }
    }
    return n;
}
/* the anonymous union or struct field at the top of an alias */
static CxSym *top_field(CxSym *m) { while (m->under) m = m->under; return m; }

static void init_member(CxSym *f, CxClass *c, CxSym *m, CxClass *mc, MI *l, CxMemInit **tail, int anonu)
{
    CxFunc *fn = f->fn;
    Token *t = cx_tok_of(f);
    MI *i;
    if (perr) return;
    for (i = l; i; i = i->next) if (i->m && (i->m == m || (m->under && i->m->enext == m->enext && i->m->under == m->under))) break;
    if (i) {
        i->used = 1;
        Node *n = mi_value(i, m->type);
        if (perr) return;
        add_init(fn, tail, 0, 0, m, n);
        return;
    }
    CxClass *k = cx_is_ref(m->type) ? 0 : cx_class_of(m->type);
    if (k && k->anon && !m->name) {
        /* a member of it named in the list? */
        int any = 0;
        for (i = l; i; i = i->next) for (CxSym *x = i->m; x; x = x->under) if (x == m || (m->under && x->enext == m->enext && x->enext)) any = 1;
        if (!any) {
            CxSym *d = cx_find_ctor(k, CT_DEFAULT);
            if (!d || (d->fl & (SF_DELETED | SF_TRIVIAL))) return;
            Node *n = cx_init(m->type, IN_DEFAULT, 0, t);
            if (!perr && n) add_init(fn, tail, 0, 0, m, n);
            return;
        }
        for (CxSym *x = k->members; x && !perr; x = x->mnext) {
            if (x->kind != CS_FIELD || (!x->name && x->field->is_bitfield)) continue;
            CxSym *a = 0;
            if (x->name) { CxBind *b = cx_find_here(c->scope, x->name); for (CxSym *y = b ? b->sym : 0; y; y = y->next) if (y->kind == CS_FIELD && y->under == m) a = y; }
            if (!a) a = anon_alias(c, m, x, t);
            if (k->is_union) {
                int mine = 0;
                for (i = l; i; i = i->next) for (CxSym *y = i->m; y; y = y->under) if (y == a || y->enext == x) mine = 1;
                if (!mine) continue;
            }
            init_member(f, c, a, mc, l, tail, k->is_union);
        }
        return;
    }
    if (anonu) return;
    CxSym *own = m->enext && m->under ? m->enext : m;
    if (own->tokinit) {
        Node *n = cx_nsdmi(own, t);
        if (perr) return;
        if (n) add_init(fn, tail, 0, 0, m, n);
        return;
    }
    if (cx_is_ref(m->type)) { cx_err(t, "the constructor '%y' does not initialize the reference member '%s'", f, m->name); return; }
    Type *e = elem_of(m->type);
    if ((cx_cv(e) & 1) && !cx_is_class(e)) { cx_err(t, "the constructor '%y' does not initialize the const member '%s'", f, m->name); return; }
    if (!cx_is_class(e)) return;
    Node *n = cx_init(m->type, IN_DEFAULT, 0, t);
    if (!perr && n) add_init(fn, tail, 0, 0, m, n);
}

/* P at ':' when colon */
void cx_ctor_inits(CxSym *f, int colon)
{
    CxFunc *fn = f->fn;
    CxClass *c = fn->cls;
    MI *l = 0, *lt = 0;
    CxMemInit *tail = 0;
    Token *ft = cx_tok_of(f);
    fn->inits = 0;
    if (colon) {
        CxExpand ex;
        int x = 0, xi = 0;
        P++;
        do {
            if (!x) { x = cx_exp_begin(&ex, 0); xi = 0; }
            if (x) { if (xi == ex.n) goto next; cx_exp_at(&ex, xi++); }
            MI *i = (MI *)zalloc(sizeof(MI));
            Token *t = cur();
            CxBind *b;
            i->t = t;
            if (peek() == TOK_IDENT && (peek_at(1) == TOK_LPAR || peek_at(1) == TOK_LBRACE) && (b = cx_find_here(c->scope, t->text)) != 0 && b->sym && b->sym->kind == CS_FIELD) { i->m = b->sym; P++; }
            else {
                int end;
                accept(TOK_TYPENAME);
                Type *ty = 0;
                if (peek() == TOK_DECLTYPE) { P++; expect(TOK_LPAR, "("); ty = cx_decltype(); }
                else {
                    CxSym *s = cx_class_at(&end);
                    if (perr) return;
                    if (s) { ty = cx_sym_type(s); P = end; }
                }
                if (perr) return;
                CxClass *k = ty ? cx_class_of(ty) : 0;
                if (!k) { cx_err(t, "'%k' is not a member or base class of '%y'", t, c->sym); return; }
                if (k == c) i->base = c;
                else {
                    int dir = 0, vir = 0;
                    for (int j = 0; j < c->nbases; j++) if (c->bases[j].cls == k) { if (c->bases[j].virt) vir = 1; else dir = 1; }
                    for (int j = 0; j < c->nvb; j++) if (c->vb[j].cls == k) vir = 1;
                    if (!dir && !vir) { cx_err(t, "'%t' is not a direct base of '%y'", ty, c->sym); return; }
                    if (dir && vir) { cx_err(t, "'%t' is a direct and an inherited virtual base of '%y'", ty, c->sym); return; }
                    i->base = k; i->virt = vir;
                }
            }
            if (peek() == TOK_LBRACE) { i->how = IN_LIST; i->args = cx_braced(); }
            else {
                expect(TOK_LPAR, "(");
                if (perr) return;
                i->args = cx_args(TOK_RPAR);
                i->how = i->args ? IN_DIRECT : IN_VALUE;
            }
            if (perr) return;
            for (MI *o = l; o; o = o->next)
                if ((i->base && o->base == i->base) || (i->m && o->m == i->m)) { cx_err(t, "'%k' is initialized twice", t); return; }
            if (lt) lt->next = i; else l = i;
            lt = i;
next:
            if (perr) return;
            if (x && xi == ex.n) { cx_exp_end(&ex); x = 0; }
        } while (x || accept(TOK_COMMA));
    }
    if (l && l->base == c) {
        /* another constructor does it */
        if (l->next) { cx_err(l->t, "a delegating constructor has no other initializers"); return; }
        cx_init_base = 1;
        Node *n = cx_init(c->type, l->how, l->args, l->t);
        if (perr) return;
        fn->deleg = n && NK(n) == N_cxctor ? n->cs : f;
        if (fn->deleg == f && n && NK(n) == N_cxctor) { cx_err(l->t, "the constructor '%y' delegates to itself", f); return; }
        add_init(fn, &tail, c, 0, 0, n);
        return;
    }
    for (MI *i = l; i; i = i->next) if (i->base == c) { cx_err(i->t, "a delegating constructor has no other initializers"); return; }
    for (int k = 0; k < c->nvb + c->nbases && !perr; k++) {
        CxClass *b = k < c->nvb ? c->vb[k].cls : c->bases[k - c->nvb].cls;
        int virt = k < c->nvb;
        if (!virt && c->bases[k - c->nvb].virt) continue;
        MI *i;
        for (i = l; i; i = i->next) if (i->base == b) break;
        if (i) i->used = 1;
        if (virt && c->is_abstract && !i) continue;
        if (fn->inherited && fn->inherited->fn->cls == b) continue;     /* cx_synth_body() */
        cx_init_base = 1;
        Node *n = i ? mi_value(i, b->type) : cx_init(b->type, IN_DEFAULT, 0, ft);
        cx_init_base = 0;
        if (perr) return;
        if (n) add_init(fn, &tail, b, virt, 0, n);
    }
    if (c->is_union) {
        /* one member at most */
        MI *i = l;
        for (; i; i = i->next) if (i->m) break;
        if (i) {
            for (MI *o = i->next; o; o = o->next) if (o->m && top_field(o->m) != top_field(i->m)) { cx_err(o->t, "more than one member of a union is initialized"); return; }
            init_member(f, c, top_field(i->m), c, l, &tail, 0);
        } else
            for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD && m->tokinit) { init_member(f, c, m, c, l, &tail, 0); break; }
        return;
    }
    for (CxSym *m = c->members; m && !perr; m = m->mnext) {
        if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
        init_member(f, c, m, c, l, &tail, 0);
    }
}

/* ------------------------------------------------------------------ */
/* the bodies of implicit and defaulted members */
static Node *stmt(int k, Node *a, Token *t) { Node *n = cx_mk(k, 0, 0, t); n->a = a; return n; }
static void put(Node **head, Node **tail, Node *n)
{
    if (!n) return;
    if (*tail) (*tail)->next = n; else *head = n;
    *tail = n;
    while ((*tail)->next) *tail = (*tail)->next;
}
static Node *src_of(CxSym *f, int move, Token *t)
{
    Node *n = cx_var_ref(f->fn->params->var, t);
    return move ? cx_xvalue(n) : cx_lref(cx_addr_of(n), CAT_LV);
}
/* member m of the object o, as a move or copy sees it */
static Node *part(Node *o, CxSym *m, CxClass *c, int move, Token *t)
{
    Node *x = cx_member(cx_copy(o), m, c, t);
    if (move && m->type->cx == CX_RREF) x = cx_xvalue(x);
    return x;
}
static void copy_inits(CxSym *f, int move, Token *t)
{
    CxFunc *fn = f->fn;
    CxClass *c = fn->cls;
    CxMemInit *tail = 0;
    Node *o = src_of(f, move, t);
    for (int k = 0; k < c->nvb + c->nbases && !perr; k++) {
        CxClass *b = k < c->nvb ? c->vb[k].cls : c->bases[k - c->nvb].cls;
        int virt = k < c->nvb;
        if (!virt && c->bases[k - c->nvb].virt) continue;
        if (virt && c->is_abstract) continue;
        Node *src = cx_to_direct(cx_copy(o), b, virt ? -1 : k - c->nvb, t);
        cx_init_base = 1;
        Node *n = cx_init(b->type, IN_DIRECT, src, t);
        cx_init_base = 0;
        if (!perr && n) add_init(fn, &tail, b, virt, 0, n);
    }
    for (CxSym *m = c->members; m && !perr; m = m->mnext) {
        if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
        Node *x = part(o, m, c, move, t), *n;
        if (perr) return;
        n = m->type->kind == T_array ? cx_array_copy(x, m->type, t) : cx_init(m->type, IN_DIRECT, x, t);
        if (!perr && n) add_init(fn, &tail, 0, 0, m, n);
    }
}

/* for (i = 0; i < n; ++i) with the i-th elements of two arrays (flattened) */
typedef struct { CxSym *i; Node *a, *b; Node *loop; } Each;
static Node *elem_ptr(Node *arr, Type *el, CxSym *i, Token *t)
{
    Node *p = cx_mk(N_cast, ptr_to(cx_addcv(el, cx_cv(arr->type))), CAT_PR, t);
    p->a = arr;
    Node *e = cx_binop(OP_ADD, p, cx_var_ref(i, t), t);
    return cx_lref(e, arr->cat);
}
static Each each(Node *x, Node *y, Token *t)
{
    Each e;
    Type *el = x->type;
    unsigned long long n = 1;
    for (; el->kind == T_array; el = el->elem) n *= el->arr_len;
    el = cx_setcv(el, 0);
    CxSym *i = cx_new_sym(CS_VAR, cx_intern("(index)"), ty_ulong, t);
    i->fl = SF_LOCAL | SF_DEFINED;
    i->infn = cx_f ? cx_f->fn : 0;
    i->init = cx_int(0, ty_ulong, t);
    e.i = i;
    e.a = elem_ptr(x, el, i, t);
    e.b = elem_ptr(y, el, i, t);
    e.loop = cx_mk(N_for, 0, 0, t);
    e.loop->decls = cx_local_var(i, t);
    e.loop->a = cx_binop(OP_LT, cx_var_ref(i, t), cx_int((long long)n, ty_ulong, t), t);
    e.loop->b = cx_unop(TOK_INC, cx_var_ref(i, t), t, 0);
    return e;
}

static Node *assign_part(Node *d, Node *s, int base, Token *t)
{
    if (d->type->kind == T_array) {
        Type *el = elem_of(d->type);
        CxClass *k = cx_class_of(el);
        CxSym *g = k ? (s->cat == CAT_XV ? sub_special(k, SM_MASSIGN) : sub_special(k, SM_CASSIGN)) : 0;
        if (!k || (g && (g->fl & SF_TRIVIAL))) {
            Node *n = cx_mk(N_assign, d->type, CAT_LV, t);
            n->op = OP_ASSIGN; n->a = d; n->b = s;
            return stmt(N_exprstmt, n, t);
        }
        Each e = each(d, s, t);
        if (perr) return 0;
        Node *x = cx_assign_op(OP_ASSIGN, e.a, e.b, t);
        e.loop->c = stmt(N_exprstmt, x, t);
        Node *b = cx_mk(N_block, 0, 0, t);
        b->decls = e.loop;
        return b;
    }
    Node *x = cx_assign_op(OP_ASSIGN, d, s, t);
    if (perr) return 0;
    if (base && x->kind == N_call) x->cxf &= (uint16_t)~CXF_VIRT;
    return stmt(N_exprstmt, x, t);
}
static Node *assign_body(CxSym *f, int move, Token *t)
{
    CxClass *c = f->fn->cls;
    Node *head = 0, *tail = 0, *o = src_of(f, move, t), *self = cx_lref(cx_this(t), CAT_LV);
    if (perr) return 0;
    if (c->is_union || (move ? c->triv_massign : c->triv_cassign)) {
        Node *n = cx_mk(N_assign, c->type, CAT_LV, t);
        n->op = OP_ASSIGN; n->a = self; n->b = o;
        put(&head, &tail, stmt(N_exprstmt, n, t));
    } else {
        for (int i = 0; i < c->nbases && !perr; i++) {
            CxClass *b = c->bases[i].cls;
            if (b->is_empty && (sub_special(b, move ? SM_MASSIGN : SM_CASSIGN)->fl & SF_TRIVIAL)) continue;
            Node *d = cx_to_direct(cx_copy(self), b, i, t), *s = cx_to_direct(cx_copy(o), b, i, t);
            if (perr) return 0;
            /* that it may be named was looked at when the class was complete: fact_sub() */
            int sa = cx_access_off;
            cx_access_off = 1;
            put(&head, &tail, assign_part(d, s, 1, t));
            cx_access_off = sa;
        }
        for (CxSym *m = c->members; m && !perr; m = m->mnext) {
            if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
            put(&head, &tail, assign_part(cx_member(cx_copy(self), m, c, t), part(o, m, c, move, t), 0, t));
        }
    }
    if (perr) return 0;
    if (f->type->fret->kind != T_void) {
        Node *r = stmt(N_return, 0, t);
        r->a = cx_init(f->type->fret, IN_COPY, cx_lref(cx_this(t), CAT_LV), t);
        put(&head, &tail, r);
    }
    Node *b = cx_mk(N_block, 0, 0, t);
    b->decls = head;
    return b;
}

static Node *ret_value(CxSym *f, Node *v, Token *t)
{
    Node *r = stmt(N_return, 0, t);
    r->a = cx_init(f->type->fret, IN_COPY, v, t);
    if (!r->a && !perr) r->a = cx_mk(N_cxzero, cx_setcv(f->type->fret, 0), CAT_PR, t);
    return r;
}
static Node *std_order(const char *cls, const char *val, Token *t)
{
    CxLook lk;
    if (!cx_lookup_in(cx_std, cx_intern(cls), &lk, 1) || !cx_class_of(cx_sym_type(lk.sym))) { cx_err(t, "a defaulted '<=>' needs '#include <compare>'"); return 0; }
    CxClass *c = cx_class_of(cx_sym_type(lk.sym));
    if (!cx_complete(c->type) || !cx_lookup_class(c, cx_intern(val), &lk, 0)) { cx_err(t, "a defaulted '<=>' needs '#include <compare>'"); return 0; }
    return cx_var_ref(cx_strip_using(lk.sym), t);
}
/* one comparison of a defaulted operator: == : if (!(a == b)) return false;  <=> : if (auto c = a <=> b; c != 0) return c; */
static Node *cmp_part(CxSym *f, Node *a, Node *b, int three, int *order, Token *t)
{
    Node *i = cx_mk(N_if, 0, 0, t);
    if (perr) return 0;
    if (a->type->kind == T_array) {
        Each e = each(a, b, t);
        if (perr) return 0;
        e.loop->c = cmp_part(f, e.a, e.b, three, order, t);
        Node *k = cx_mk(N_block, 0, 0, t);
        k->decls = e.loop;
        return k;
    }
    if (!three) {
        i->a = cx_unop(TOK_BANG, cx_to_bool(cx_binop(OP_EQ, a, b, t), t), t, 0);
        i->b = ret_value(f, cx_int(0, ty_bool, t), t);
        return i;
    }
    Node *v = cx_binop(OP_CMP3, a, b, t);
    if (perr) return 0;
    CxClass *k = cx_class_of(v->type);
    const char *nm = k ? k->sym->name : "";
    int o = p_streq(nm, "partial_ordering") ? 3 : p_streq(nm, "weak_ordering") ? 2 : p_streq(nm, "strong_ordering") ? 1 : 0;
    if (!o) { cx_err(t, "the comparison of '%t' in a defaulted '<=>' gives '%t'", a->type, v->type); return 0; }
    if (o > *order) *order = o;
    CxSym *c = cx_new_sym(CS_VAR, cx_intern("(order)"), cx_setcv(v->type, 0), t);
    c->fl = SF_LOCAL | SF_DEFINED;
    c->infn = cx_f ? cx_f->fn : 0;
    c->init = cx_init(c->type, IN_COPY, v, t);
    Node *d = cx_local_var(c, t);
    Node *z = cx_int(0, ty_int, t);
    z->cxf |= CXF_ZERO;
    i->a = cx_to_bool(cx_binop(OP_NE, cx_var_ref(c, t), z, t), t);
    if (perr) return 0;
    if (cx_is_auto(f->type->fret)) { i->b = stmt(N_return, cx_var_ref(c, t), t); i->b->op = 77; }      /* converted when the type is known */
    else i->b = ret_value(f, cx_var_ref(c, t), t);
    Node *bl = cx_mk(N_block, 0, 0, t);
    bl->decls = d;
    d->next = i;
    return bl;
}
static void fix_returns(CxSym *f, Node *n, Token *t)
{
    for (; n && !perr; n = n->next) {
        if (n->kind == N_block || n->kind == N_for) fix_returns(f, n->decls, t);
        if (n->kind == N_for) fix_returns(f, n->c, t);
        if (n->kind == N_if) fix_returns(f, n->b, t);
        if (n->kind == N_return && n->op == 77) { n->op = 0; n->a = cx_init(f->type->fret, IN_COPY, n->a, t); }
    }
}
static Node *compare_body(CxSym *f, Token *t)
{
    CxFunc *fn = f->fn;
    CxClass *c = fn->cls ? fn->cls : (CxClass *)f->tinfo;
    CxParam *p = fn->params;
    Node *head = 0, *tail = 0, *x, *y;
    int op = fn->op, order = 1;
    if (!c || !p || (!fn->cls && !p->next)) { cx_err(t, "'%y' cannot be defaulted", f); return 0; }
    if (fn->cls) { x = cx_lref(cx_this(t), CAT_LV); y = cx_var_ref(p->var, t); }
    else { x = cx_var_ref(p->var, t); y = cx_var_ref(p->next->var, t); }
    if (perr) return 0;
    if (cx_class_of(x->type) != c || cx_class_of(y->type) != c) { cx_err(t, "'%y' cannot be defaulted", f); return 0; }
    Node *b = cx_mk(N_block, 0, 0, t);
    if (op != TOK_EQ && op != TOK_SPACESHIP) {
        /* !(a == b), (a <=> b) < 0 ... */
        Node *r;
        if (op == TOK_NE) r = cx_unop(TOK_BANG, cx_to_bool(cx_binop(OP_EQ, x, y, t), t), t, 0);
        else {
            Node *z = cx_int(0, ty_int, t);
            z->cxf |= CXF_ZERO;
            r = cx_binop(op == TOK_LT ? OP_LT : op == TOK_LE ? OP_LE : op == TOK_GT ? OP_GT : OP_GE, cx_binop(OP_CMP3, x, y, t), z, t);
        }
        if (perr) return 0;
        b->decls = ret_value(f, r, t);
        return b;
    }
    int three = op == TOK_SPACESHIP;
    if (c->is_union) { cx_err(t, "'%y' is defaulted for a union", f); return 0; }
    for (int i = 0; i < c->nbases && !perr; i++)
        put(&head, &tail, cmp_part(f, cx_to_direct(cx_copy(x), c->bases[i].cls, i, t), cx_to_direct(cx_copy(y), c->bases[i].cls, i, t), three, &order, t));
    for (CxSym *m = c->members; m && !perr; m = m->mnext) {
        if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
        put(&head, &tail, cmp_part(f, cx_member(cx_copy(x), m, c, t), cx_member(cx_copy(y), m, c, t), three, &order, t));
    }
    if (perr) return 0;
    if (three) {
        Node *e = std_order(order == 3 ? "partial_ordering" : order == 2 ? "weak_ordering" : "strong_ordering", order == 1 ? "equal" : "equivalent", t);
        if (perr) return 0;
        if (cx_is_auto(f->type->fret)) {
            f->type = cx_with_ret(f->type, cx_setcv(e->type, 0));
            fix_returns(f, head, t);
            if (perr) return 0;
        }
        put(&head, &tail, ret_value(f, e, t));
    } else put(&head, &tail, ret_value(f, cx_int(1, ty_bool, t), t));
    b->decls = head;
    return b;
}

void cx_synth_body(CxSym *f)
{
    CxFunc *fn = f->fn;
    CxClass *c = fn->cls;
    Token *t = cx_tok_of(f);
    CxFn *me = (CxFn *)zalloc(sizeof(CxFn));
    fn->body = BODY_BUSY;
    cx_scope = c ? c->scope : fn->scope;
    cx_cls = c ? c : (CxClass *)f->tinfo;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 0; cx_limit = 0;
    me->fn = f;
    me->ret = f->type->fret;
    me->is_ctor = fn->what == FN_CTOR;
    me->is_dtor = fn->what == FN_DTOR;
    cx_f = me;
    cx_push(SC_FUNC, f);
    cx_bind_params(f);
    if (perr) return;
    me->thisv = fn->thisv;
    cx_push(SC_BLOCK, 0);
    fn->tree = cx_mk(N_block, 0, 0, t);
    if (c && c->lam && (fn->what == FN_CONV || (fn->what == FN_PLAIN && !fn->op))) cx_lambda_synth(f, t);
    else if (fn->what == FN_CTOR && fn->inherited) {
        /* the base's constructor with the same arguments, everything else as by default */
        CxClass *b = fn->inherited->fn->cls;
        cx_ctor_inits(f, 0);
        if (perr) return;
        Node *args = 0, *tail = 0;
        for (CxParam *p = fn->params; p; p = p->next) {
            Node *v = cx_var_ref(p->var, t);
            if (!cx_is_ref(p->type) || p->type->cx == CX_RREF) v = cx_xvalue(v);
            put(&args, &tail, cx_copy(v));
        }
        int sa = cx_access_off;
        cx_access_off = 1;
        Node *n = cx_call_fn(fn->inherited, 0, args, 0, 0, t);
        cx_access_off = sa;
        if (perr) return;
        CxMemInit *i = fn->inits, *pr = 0;
        for (; i; pr = i, i = i->next) if (i->base == b) break;
        if (i) i->init = n;
        else {
            /* it has no default constructor of its own to replace: before what follows it */
            CxMemInit *k = (CxMemInit *)zalloc(sizeof(CxMemInit));
            k->base = b; k->init = n;
            pr = 0;
            for (i = fn->inits; i; pr = i, i = i->next) {
                if (i->member) break;
                int at = 0, bt = 0;
                for (int j = 0; j < c->nbases; j++) { if (c->bases[j].cls == i->base && !i->virt) at = j + 1; if (c->bases[j].cls == b) bt = j + 1; }
                if (at > bt) break;
            }
            k->next = i;
            if (pr) pr->next = k; else fn->inits = k;
        }
    } else if (fn->what == FN_CTOR) {
        int k = ctor_kind(c, f);
        if (k == CT_DEFAULT) cx_ctor_inits(f, 0);
        else if (c->is_union) {
            Node *n = cx_mk(N_assign, c->type, CAT_LV, t);
            n->op = OP_ASSIGN; n->a = cx_lref(cx_this(t), CAT_LV); n->b = src_of(f, k == CT_MOVE, t);
            fn->tree->decls = stmt(N_exprstmt, n, t);
        } else copy_inits(f, k == CT_MOVE, t);
    } else if (fn->what == FN_PLAIN && fn->op == TOK_ASSIGN) fn->tree = assign_body(f, assign_kind(c, f) == 2, t);
    else if (fn->what == FN_PLAIN) fn->tree = compare_body(f, t);
    if (perr) return;
    fn->body = BODY_DONE;
}
