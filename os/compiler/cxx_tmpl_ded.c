/* cxx_tmpl_ded.c -- deduction: the arguments of a function template from a call, a conversion or a target,
 * and which of two templates is more specialized. */
#include "cxx_tmpl.h"

/* ------------------------------------------------------------------ */
/* deduction */
enum { M_CVOK = 1, M_LOOSE = 2 };           /* the pattern can have more const and volatile; conversions of pointers are allowed */
static int bind_ded(Ded *d, int i, TArg *v)
{
    TArg *s = &d->d->v[i];
    TParm *p = &d->ps->v[i];
    if (p->pack) {
        if (d->pk < 0) return 0;
        if (!s->el) s->el = args_new(0);
        s->pack = 1; s->kind = p->kind;
        while (s->el->n <= d->pk) { TArg *z = arg_new(s->el); z->kind = 0; }
        s = &s->el->v[d->pk];
    }
    if (s->kind) return arg_same(s, v);
    *s = *v;
    s->tok = 0;
    return 1;
}

static int pack_len_type(Ded *d, Type *t, int n);
static int match(Ded *d, Type *p, Type *a, int fl);

static int one_len(Ded *d, CxSym *s, int n)
{
    if (!s || s->val < 0 || s->targs != d->ps || !d->ps->v[s->val].pack) return 1;
    TArg *x = &d->d->v[s->val];
    if (!x->el) x->el = args_new(0);
    x->pack = 1; x->kind = d->ps->v[s->val].kind;
    return x->el->n <= n;
}
static int pack_len_arg(Ded *d, TArg *a, int n)
{
    if (a->pack) { for (int i = 0; i < a->el->n; i++) if (!pack_len_arg(d, &a->el->v[i], n)) return 0; return 1; }
    if (a->exp) return 1;
    if (a->kind == TP_TYPE) return pack_len_type(d, a->type, n);
    if (a->dep == 1) return one_len(d, a->sym, n);
    return 1;
}
/* the packs in p have n elements now */
static int pack_len_type(Ded *d, Type *t, int n)
{
    for (;;) {
        if (!t || t->cx == CX_TEXP) return 1;
        if (t->cx == CX_TPARM) return one_len(d, t->cs, n);
        if (t->mcls && !pack_len_type(d, t->mcls, n)) return 0;
        if (t->cx == CX_MEMPTR || t->cx == CX_MEMFN || t->kind == T_ptr) { t = t->ptr_to; continue; }
        if (t->kind == T_array) { if (t->cs && !one_len(d, t->cs, n)) return 0; t = t->elem; continue; }
        if (t->kind == T_func) { for (Node *p = t->fparams; p; p = p->next) if (!pack_len_type(d, p->type, n)) return 0; t = t->fret; continue; }
        CxClass *c = dep_class(t);
        if (c) { TArgs *a = TI(c)->a; for (int i = 0; i < a->n; i++) if (!pack_len_arg(d, &a->v[i], n)) return 0; }
        return 1;
    }
}
static int match_arg(Ded *d, TArg *p, TArg *a)
{
    if (p->pack || a->pack) return p->pack && a->pack && match_args(d, p->el, a->el);
    if (p->kind != a->kind) return 0;
    if (p->kind == TP_TYPE) return match(d, p->type, a->type, 0);
    if (p->kind == TP_VAL) {
        if (p->dep == 2) return 1;
        if (p->dep == 1) {
            if (p->sym->targs != d->ps) return a->dep == 1 && a->sym == p->sym;
            return bind_ded(d, (int)p->sym->val, a);
        }
        return arg_same(p, a);
    }
    if (p->sym && TM(p->sym)->kind == TK_PARM && TM(p->sym)->of == d->ps) return bind_ded(d, TM(p->sym)->idx, a);
    return p->sym == a->sym;
}
int match_args(Ded *d, TArgs *p, TArgs *a)
{
    int i = 0, pn = p ? p->n : 0, an = a ? a->n : 0;
    for (; i < pn && !p->v[i].exp; i++) {
        if (i >= an || a->v[i].exp) return 0;
        if (!match_arg(d, &p->v[i], &a->v[i])) return 0;
    }
    if (i == pn) return an == pn;
    if (i + 1 != pn) return 1;                  /* something behind the expansion: not deduced */
    int sv = d->pk;
    TArg e = p->v[i];
    e.exp = 0;
    for (int j = i; j < an; j++) {
        TArg x = a->v[j];
        d->pk = j - i;
        if (e.pack) return 0;
        if (x.exp && !(e.kind == TP_TYPE && e.type->cx == CX_TPARM)) { x.exp = 0; if (!match_arg(d, &e, &x)) { d->pk = sv; return 0; } continue; }
        if (x.exp) { if (!bind_ded(d, (int)e.type->cs->val, &x)) { d->pk = sv; return 0; } continue; }
        if (!match_arg(d, &e, &x)) { d->pk = sv; return 0; }
    }
    d->pk = sv;
    return pack_len_arg(d, &e, an - i);
}
static int match(Ded *d, Type *p, Type *a, int fl)
{
    if (!p || !a) return p == a;
    if (!cx_dep_type(p)) {
        if (fl & M_LOOSE) return cx_same_uq(p, a) || cx_similar(p, a) || (p->kind == T_func && a->kind == T_func) || (cx_class_of(p) && cx_class_of(a)) || p->kind == T_void;
        return cx_same(p, a) || ((fl & M_CVOK) && cx_same_uq(p, a) && !(cx_cv(a) & ~cx_cv(p)));
    }
    if (p->cx == CX_TPARM) {
        if (p->cs->val < 0) return 1;
        if (p->cs->targs != d->ps) return cx_same(p, a);
        int cv = cx_cv(p), ac = cx_cv(a);
        if (cv && (cx_is_ref(a) || a->kind == T_func) && !(fl & M_CVOK)) return 0;
        if ((cv & ~ac) && !(fl & M_CVOK)) return 0;
        TArg v;
        for (uint32_t k = 0; k < sizeof v; k++) ((char *)&v)[k] = 0;
        v.kind = TP_TYPE;
        v.type = cx_setcv(a, ac & ~cv);
        return bind_ded(d, (int)p->cs->val, &v);
    }
    if (p->kind == T_array) {
        if (a->kind != T_array) return 0;
        if (p->cs) {
            if (!a->arr_len && !a->cs) return 0;
            if (p->cs->val >= 0 && p->cs->targs == d->ps) {
                TArg v;
                for (uint32_t k = 0; k < sizeof v; k++) ((char *)&v)[k] = 0;
                if (a->cs) { v.kind = TP_VAL; v.dep = 1; v.sym = a->cs; }
                else { v.kind = TP_VAL; v.val = a->arr_len; v.type = 0; }
                if (!bind_ded(d, (int)p->cs->val, &v)) return 0;
            }
        } else if (p->arr_len != a->arr_len || a->cs || (!p->arr_len && !p->align != !a->align)) return 0;
        return match(d, p->elem, a->elem, fl & M_CVOK);
    }
    if (p->cx == CX_MEMPTR || p->cx == CX_MEMFN) {
        if (a->cx != p->cx && !(p->cx == CX_MEMPTR && a->cx == CX_MEMFN)) return 0;        /* R C::* takes functions, too */
        return match(d, p->mcls, a->mcls, 0) && match(d, p->ptr_to, a->ptr_to, fl & M_LOOSE);
    }
    if (cx_is_ref(p)) return a->cx == p->cx && match(d, p->ptr_to, a->ptr_to, 0);
    if (p->kind == T_ptr) {
        if (a->kind != T_ptr || a->cx != 0) {
            /* &x::f may be a pointer to function for a pattern M */
            return 0;
        }
        if (cx_cv(p) != cx_cv(a) && ((cx_cv(a) & ~cx_cv(p)) || !(fl & M_CVOK)) && !(fl & M_LOOSE)) return 0;
        return match(d, p->ptr_to, a->ptr_to, fl & M_LOOSE ? M_LOOSE | M_CVOK : 0);
    }
    if (p->kind == T_func) {
        if (a->kind != T_func || (p->fq & ~FQ_NOEXCEPT) != (a->fq & ~FQ_NOEXCEPT) || !p->fvariadic != !a->fvariadic) return 0;
        if ((p->fq & FQ_NOEXCEPT) != (a->fq & FQ_NOEXCEPT) && !((fl & M_LOOSE) && !(p->fq & FQ_NOEXCEPT))) return 0;
        if (!match(d, p->fret, a->fret, 0)) return 0;
        Node *x = p->fparams, *y = a->fparams;
        for (; x; x = x->next) {
            if (x->type->cx == CX_TEXP) {
                if (x->next) return 1;
                int sv = d->pk, n = 0;
                for (; y; y = y->next, n++) {
                    d->pk = n;
                    Type *at = y->type->cx == CX_TEXP ? y->type->ptr_to : y->type;
                    if (!match(d, x->type->ptr_to, at, 0)) { d->pk = sv; return 0; }
                }
                d->pk = sv;
                return pack_len_type(d, x->type->ptr_to, n);
            }
            if (!y || y->type->cx == CX_TEXP || !match(d, x->type, y->type, 0)) return 0;
            y = y->next;
        }
        return y == 0;
    }
    CxClass *pc = dep_class(p), *ac = cx_class_of(a);
    if (!pc || !ac || !ac->sym->tmpl) return 0;
    if (cx_cv(p) != cx_cv(a) && ((cx_cv(a) & ~cx_cv(p)) || !(fl & M_CVOK))) return 0;
    Tmpl *pt = TI(pc)->t;
    TArgs *pa = TI(pc)->a, *aa = TA(ac->sym);
    if (pt->kind == TK_PARM) {
        if (pt->of != d->ps) return ac->sym->tmpl == pt->sym && match_args(d, pa, aa);
        TArg v;
        for (uint32_t k = 0; k < sizeof v; k++) ((char *)&v)[k] = 0;
        v.kind = TP_TMPL;
        v.sym = ac->sym->tmpl;
        if (!bind_ded(d, pt->idx, &v)) return 0;
        /* its arguments as they were written: a pack counts as its elements */
        TArgs flat;
        flat.n = 0; flat.cap = 0; flat.v = 0;
        for (int i = 0; i < aa->n; i++) {
            if (aa->v[i].pack) for (int k = 0; k < aa->v[i].el->n; k++) *arg_new(&flat) = aa->v[i].el->v[k];
            else *arg_new(&flat) = aa->v[i];
        }
        if (pa->n < flat.n && !(pa->n && pa->v[pa->n - 1].exp)) flat.n = pa->n;         /* the others have defaults */
        return match_args(d, pa, &flat);
    }
    return pt->sym == ac->sym->tmpl && match_args(d, pa, aa);
}

/* p from a, or (a class) from one of a's base classes */
static int match_class(Ded *d, Type *p, Type *a, int fl, int lvl)
{
    CxClass *own = cx_class_of(p->kind == T_ptr && !p->cx && a->kind == T_ptr && !a->cx ? a->ptr_to : a);
    if (!own || (own->complete && !own->nbases)) return match(d, p, a, fl);
    TArgs *sv = args_copy(d->d);
    if (match(d, p, a, fl)) { args_free(sv); return 1; }
    Type *q = p->kind == T_ptr && !p->cx ? p->ptr_to : p, *b = p->kind == T_ptr && !p->cx ? (a->kind == T_ptr && !a->cx ? a->ptr_to : 0) : a;
    if (!dep_class(q) || !b || !cx_class_of(b) || lvl > 40) { args_free(sv); return 0; }
    CxClass *c = cx_class_of(b);
    if (!cx_complete(c->type)) { args_free(sv); return 0; }
    for (int i = 0; i < c->nbases; i++) {
        d->d->n = sv->n;
        TArgs *cp = args_copy(sv);
        for (int k = 0; k < sv->n; k++) d->d->v[k] = cp->v[k];
        args_free(cp);
        Type *bt = cx_setcv(c->bases[i].cls->type, cx_cv(b));
        if (match_class(d, p, q == p ? bt : ptr_to(bt), fl, lvl + 1)) return 1;
    }
    args_free(sv);
    return 0;
}
CxClass *std_class(Type *t, const char *name)
{
    CxClass *c = cx_class_of(t);
    if (!c || !c->sym->tmpl || c->sym->name != name || !c->sym->scope || cx_ns_of(c->sym->scope) != cx_std) return 0;
    return c;
}

static CxSym *one_spec(CxSym *f, TArgs *raw);

/* a function argument n for the parameter type p */
static int ded_arg(Ded *d, Type *p, Node *n)
{
    if (!cx_dep_type(p)) return 1;
    if (NK(n) == N_cxlist) {
        Type *q = cx_noref(p), *el = 0;
        CxClass *c = std_class(cx_setcv(q, 0), cx_n_init_list);
        if (c && dep_class(c->type)) el = TA(c->sym)->n ? TA(c->sym)->v[0].type : 0;
        else if (q->kind == T_array && cx_is_ref(p)) {
            el = q->elem;
            if (q->cs && q->cs->val >= 0 && q->cs->targs == d->ps && n->ival) {
                TArg v;
                for (uint32_t k = 0; k < sizeof v; k++) ((char *)&v)[k] = 0;
                v.kind = TP_VAL; v.val = n->ival;
                if (!bind_ded(d, (int)q->cs->val, &v)) return 0;
            }
        }
        if (!el) return 1;
        for (Node *x = n->params; x; x = x->next) if (NK(x) == N_cxdesig || !ded_arg(d, el, x)) return 0;
        return 1;
    }
    if (NK(n) == N_cxover) {
        CxSet *s = NSET(n);
        Type *hit = 0;
        TArgs *best = 0;
        int cnt = 0;
        Type *q = cx_noref(p);
        for (int i = 0; i < s->n; i++) {
            CxSym *f = cx_strip_using(s->v[i]);
            if (f->kind == CS_TMPL) {
                f = s->targs ? one_spec(f, (TArgs *)s->targs) : 0;
                if (perr) return 0;
                if (!f) { if (s->n == 1 && !s->targs) return 1; if (!s->targs) return 1; continue; }
            }
            if (f->kind != CS_FUNC) continue;
            if (cx_is_auto(f->type->fret)) { cx_need_body(f); if (perr) return 0; }
            Type *ft = f->type, *a;
            if (f->fn->toknoex) cx_noexcept_parse(f);
            if (f->fn->cls && !(f->fl & SF_STATIC)) a = cx_memptr(f->fn->cls->type, ft);
            else a = cx_is_ref(p) && q->kind != T_ptr && !n->op ? ft : ptr_to(ft);
            Ded x = *d;
            x.d = args_copy(d->d);
            Type *pp = q;
            if (cx_is_ref(p) && a->kind == T_func && p->cx == CX_RREF && q->cx == CX_TPARM) a = cx_ref(a, 0);
            if (!match(&x, pp, a, M_CVOK | M_LOOSE)) { args_free(x.d); continue; }
            hit = a; best = x.d; cnt++;
        }
        if (cnt > 1 || (!cnt && s->n)) return cnt > 1 && s->n > 1 ? 1 : 0;
        if (hit) for (int i = 0; i < best->n; i++) d->d->v[i] = best->v[i];
        return 1;
    }
    Type *a = n->type, *q = p;
    int fl = M_LOOSE;
    if (!a) return 0;
    if (cx_is_ref(p)) {
        q = p->ptr_to;
        if (p->cx == CX_RREF && q->cx == CX_TPARM && q->cs->val >= 0 && q->cs->targs == d->ps && !cx_cv(q) && (n->cat == CAT_LV || a->kind == T_func)) a = cx_ref(a, 0);
        fl |= M_CVOK;
    } else {
        if (a->kind == T_array) a = ptr_to(a->elem);
        else if (a->kind == T_func) a = ptr_to(a);
        else a = cx_setcv(a, 0);
        q = cx_setcv(p, 0);
    }
    if (dep_class(q) || (q->kind == T_ptr && !q->cx && dep_class(q->ptr_to))) return match_class(d, q, a, fl, 0);
    return match(d, q, a, fl);
}

/* the parameters nothing was found for: their defaults; the values get their types */
int ded_rest(Ded *d, CxScope *home, int limit, Token *t)
{
    TParms *ps = d->ps;
    CxScope *sc = 0;
    int nb = 0;
    for (int i = 0; i < ps->n; i++) {
        TArg *o = &d->d->v[i];
        TParm *p = &ps->v[i];
        if (ps->self && i == ps->self->ps->n) { sc = scope_so_far(sc, &nb, ps, d->d, i, home); bind_self(sc, ps, d->d, i); }
        if (wants_scope(p)) sc = scope_so_far(sc, &nb, ps, d->d, i, home);
        if (p->pack) {
            o->pack = 1; o->kind = p->kind; o->fixed = 0;
            if (!o->el) o->el = args_new(0);
            for (int k = 0; k < o->el->n; k++) {
                if (!o->el->v[k].kind) return 0;
                o->el->v[k].fixed = 0;
                if (p->kind == TP_VAL && !o->el->v[k].dep) { Type *ty = value_type(p, sc); if (!ty || !value_arg(&o->el->v[k], ty, t)) return 0; }
                if (p->ctok && !concept_ok(p, &o->el->v[k], sc)) return 0;
            }
        } else if (!o->kind) {
            if (!p->deftok || !default_arg(ps, i, d->d, home, limit, o, t)) return 0;
        } else {
            o->fixed = 0;
            if (p->kind == TP_VAL && !o->dep) { Type *ty = value_type(p, sc); if (!ty || !value_arg(o, ty, t)) return 0; if (!o->type) o->type = ty_ulong; }
            if (p->ctok && !concept_ok(p, o, sc)) return 0;
        }
        if (perr) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
Autos *autos_now;        /* the declaration being read: 'auto' at tok[i] is the parameter base + i */
const char *auto_name(int p)
{
    for (int i = 0; autos_now && i < autos_now->n; i++) if (autos_now->tok[i] == p) return cx_intern(cx_fmt("auto:%d", autos_now->idx[i]));
    return 0;
}
Type *cx_auto_parm(int p)
{
    CxLook lk;
    const char *nm = auto_name(p);
    return nm && cx_lookup(nm, &lk, 0) ? cx_sym_type(cx_strip_using(lk.sym)) : 0;
}
/* the pattern of a function template */
int pattern(Tmpl *t)
{
    if (t->patst) return t->patst == 1;
    CxSpec sp;
    CxDecl d;
    Env e;
    env_save(&e);
    enter(pat_scope(t->ps, t->home), t->home, t->decl, t->limit);
    cx_trap = 1;
    if (!cx_cls) cx_out_names = cx_scope;
    d.tokreq = 0; d.nm.kind = NM_ID;
    cx_pat = 1;
    t->patst = 2;
    Autos *sa = autos_now;
    autos_now = t->autos;
    if (!t->lambda && !t->gof) cx_specs(&sp, cx_cls ? SPW_CLASS : SPW_NS);
    if (!perr) {
        int mut, ce;
        Type *ty = t->gof ? guide_head(t, &d, 0) : t->lambda ? cx_lambda_head(&d, &mut, &ce) : cx_declarator(sp.type, &d, 0);
        if (!perr && ty->kind == T_func) {
            t->pat = ty;
            t->patst = 1;
            t->conv = d.nm.kind == NM_CONV;
            t->tokreq = d.tokreq; t->reqend = d.reqend;
            int i = 0;
            for (CxParam *p = d.params; p; p = p->next) {
                if (p->type->cx == CX_TEXP) { t->haspack = 1; continue; }
                i++;
                if (!p->deftok) t->nreq = i;
            }
            t->npar = i;
        }
    }
    autos_now = sa;
    env_back(&e, 1);
    return t->patst == 1;
}

static int all_fixed(Ded *d, Type *t);

static int all_fixed_args(Ded *d, TArgs *a)
{
    for (int i = 0; i < a->n; i++) {
        TArg *x = &a->v[i];
        if (x->pack) { if (!all_fixed_args(d, x->el)) return 0; continue; }
        if (x->dep == 2) continue;              /* nothing is deduced from it */
        if (x->exp && !(x->kind == TP_TYPE && x->type->cx == CX_TPARM && x->type->cs->val < 0)) return 0;
        if (x->dep == 1 && !(x->sym->targs == d->ps && d->d->v[x->sym->val].fixed && !d->d->v[x->sym->val].pack)) return 0;
        if (x->kind == TP_TYPE && !all_fixed(d, x->type)) return 0;
        if (x->kind == TP_TMPL && x->sym && TM(x->sym)->kind == TK_PARM && !d->d->v[TM(x->sym)->idx].fixed) return 0;
    }
    return 1;
}
/* every parameter in t was given by the user: nothing to deduce from it, conversions are allowed */
static int all_fixed(Ded *d, Type *t)
{
    for (;;) {
        if (!t) return 1;
        if (t->cx == CX_TEXP) return 0;
        if (t->cx == CX_TPARM && t->cs->val < 0) return 1;
        if (t->cx == CX_TPARM) return t->cs->targs == d->ps && d->d->v[t->cs->val].fixed && (!d->d->v[t->cs->val].pack || (d->pk >= 0 && d->pk < d->d->v[t->cs->val].el->n));
        if (t->mcls && !all_fixed(d, t->mcls)) return 0;
        if (t->cx == CX_MEMPTR || t->cx == CX_MEMFN || t->kind == T_ptr) { t = t->ptr_to; continue; }
        if (t->kind == T_array) { if (t->cs) return 0; t = t->elem; continue; }
        if (t->kind == T_func) { for (Node *p = t->fparams; p; p = p->next) if (!all_fixed(d, p->type)) return 0; t = t->fret; continue; }
        CxClass *c = dep_class(t);
        return !c || all_fixed_args(d, TI(c)->a);
    }
}

static int nbusy;               /* how often a function was asked for that is being made */
/* the function made of t with the arguments a; 0: there is none (the substitution failed) */
static CxSym *inst_func(Tmpl *t, TArgs *a)
{
    TInst *in = inst_get(t, a);
    if (in->state == 3) nbusy++;
    if (in->state) return in->state == 1 ? in->s : 0;
    CxSpec sp;
    CxDecl d;
    Env e;
    CxSym *f = 0;
    in->state = 3;
    env_save(&e);
    CxScope *sc = bind_scope(t->ps, a, t->home);
    enter(sc, t->home, t->decl, t->limit);
    cx_trap = 1;
    cx_access = t->sym->access;
    cx_langc = 0;
    if (++depth > MAXDEPTH) { cx_trap = 0; cx_err(cur(), "templates are instantiated more than %d deep", MAXDEPTH); }
    if (!perr && t->ps->req && !req_ok(t->ps->req, sc, t->home, t->limit)) perr = 1;
    if (!perr && t->gof && t->arrow <= 0 && t->gof->ps->req && t->gof->ps->req != t->ps->req && !req_ok(t->gof->ps->req, sc, t->home, t->limit)) perr = 1;
    Autos *sa = autos_now;
    int mut = 0, ce = 0;
    autos_now = t->autos;
    if (t->lambda || t->gof) { cx_clear_spec(&sp); d.at = sp.attr; d.nm.spec = 0; d.nm.targs = 0; d.nm.scope = 0; d.nm.cls = 0; d.nm.kind = t->gof ? NM_ID : NM_OPER; d.nm.op = t->gof ? 0 : TOK_LPAR; d.nm.name = t->sym->name; d.nm.tok = cur(); d.virt = 0; d.noreturn = 0; d.toknoex = 0; d.noex = 0; d.tokreq = 0; d.trailing = 0; d.packs = 0; }
    else if (!perr) cx_specs(&sp, cx_cls ? SPW_CLASS : SPW_NS);
    if (!perr) {
        Type *ty = t->gof ? guide_head(t, &d, a) : t->lambda ? cx_lambda_head(&d, &mut, &ce) : cx_declarator(sp.type, &d, 0);
        if (t->gof && t->expl) sp.sp |= SP_EXPLICIT;
        if (t->lambda) sp.sp |= SP_CONSTEXPR;
        if (ce) sp.sp |= SP_CONSTEVAL;
        if (!perr && ty->kind != T_func) perr = 1;
        CxScope *is = t->sym->scope;
        if (!perr && d.nm.kind == NM_CONV) ty = cx_with_ret(ty, d.nm.type);
        if (!perr) cx_attrs_decl(&d);
        if (!perr && d.tokreq && !req_ok(d.tokreq, cx_param_scope(&d), t->home, t->limit)) perr = 1;
        if (!perr) {
            /* no parameter can be of type void or an abstract class */
            f = cx_declare_func(&sp, &d, ty, is, 3);
        }
        if (!perr && f) {
            CxFunc *fn = f->fn;
            f->tmpl = t->sym; f->targs = a;
            f->scope = is;
            f->access = t->sym->access;
            f->line = t->sym->line; f->file = t->sym->file;
            fn->scope = cx_scope;
            fn->limit = t->limit;
            for (CxParam *p = fn->params; p; p = p->next) if (p->deftok) p->defscope = cx_scope;
            TokenKind k = t->gof ? TOK_SEMI : peek();
            if (k == TOK_LBRACE || k == TOK_COLON || k == TOK_TRY) {
                fn->tokbody = P;
                fn->body = BODY_TOKENS;
                f->fl |= SF_DEFINED | SF_USERPROV;
            } else if (k == TOK_ASSIGN && peek_at(1) == TOK_DELETE) f->fl |= SF_DELETED | SF_DEFINED | SF_INLINE;
            else if (k == TOK_ASSIGN) { cx_trap = 0; cx_nyi(cur(), "defaulted function templates"); }
        }
    }
    depth--;
    autos_now = sa;
    in->state = 0;
    if (!perr && f) { in->s = f; in->state = 1; }
    else f = 0;
    env_back(&e, 1);
    if (perr) return 0;
    if (f && f->fn->body == BODY_TOKENS) cx_note_fn(f);
    return f;
}

static int start_ded(Ded *d, Tmpl *t, void *targs, Token *tk)
{
    d->ps = t->ps;
    d->pk = -1;
    d->d = targs ? all_args(t->ps, (TArgs *)targs, t->home, t->limit, 1, tk) : args_new(t->ps->n);
    return d->d != 0;
}
static CxSym *finish_ded(Ded *d, Tmpl *t, Token *tk)
{
    /* the same arguments again give the same function, or none again */
    TArgs *key = args_copy(d->d);
    uint32_t h = args_hash(key) & 63;
    if (!t->memo) t->memo = (Memo **)zalloc(64 * (uint32_t)sizeof(Memo *));
    for (Memo *m = t->memo[h]; m; m = m->next) if (args_same(m->key, key)) return m->f;
    int busy = nbusy;
    CxSym *f = ded_rest(d, t->home, t->limit, tk) ? inst_func(t, d->d) : 0;
    if (perr && cx_hard) return 0;
    if (f || (!cx_indef && nbusy == busy)) {
        Memo *m = (Memo *)zalloc(sizeof(Memo));
        m->key = key; m->f = f; m->next = t->memo[h];
        t->memo[h] = m;
    }
    return f;
}
/* the parameters of the pattern from the arguments of a call */
static int ded_call(Ded *d, Type *pat, Node *args, int npar, int nreq, int haspack)
{
    int n = cx_nargs(args);
    if (n < nreq || (n > npar && !haspack && !pat->fvariadic)) return 0;
    Node *p = pat->fparams, *a = args;
    for (; p; p = p->next) {
        if (p->type->cx == CX_TEXP) {
            if (p->next) { /* not deduced */ if (d->d) continue; }
            int k = 0;
            Type *q = p->type->ptr_to;
            for (; a; a = a->next, k++) {
                d->pk = k;
                if (!all_fixed(d, q) && !ded_arg(d, q, a)) { d->pk = -1; return 0; }
                if (perr) { d->pk = -1; return 0; }
            }
            d->pk = -1;
            return pack_len_type(d, q, k);
        }
        if (!a) return 1;
        if (!all_fixed(d, p->type) && !ded_arg(d, p->type, a)) return 0;
        if (perr) return 0;
        a = a->next;
    }
    return 1;
}
void cx_inherit_tmpl(CxClass *c, CxSym *tmpl, CxSym *u)
{
    Tmpl *t = (Tmpl *)zalloc(sizeof(Tmpl));
    CxSym *s = cx_new_sym(CS_TMPL, cx_n_ctor, 0, cx_tok_of(u));
    s->tinfo = t;
    s->access = tmpl->access;
    s->type = tmpl->type;
    s->scope = c->scope;
    t->sym = s; t->kind = TK_FUNC; t->from = tmpl; t->fromu = u; t->fromc = c;
    cx_add(c->scope, s, cx_tok_of(u));
    c->tmplctor = 1;
}
static CxSym *inherited_one(Tmpl *t, CxSym *x)
{
    Type *me = t->fromc->type;
    /* no copy or move constructor comes this way */
    if (x->type->fparams && !x->type->fparams->next && (cx_same_uq(cx_noref(x->type->fparams->type), me) || cx_same_uq(cx_noref(x->type->fparams->type), x->fn->cls->type))) return 0;
    for (Inh *i = t->inh; i; i = i->next) if (i->x == x) return i->f;
    Inh *i = (Inh *)zalloc(sizeof(Inh));
    i->x = x;
    i->f = cx_inherit_ctor(t->fromc, x, t->fromu);
    i->f->scope = t->fromc->scope;
    i->next = t->inh;
    t->inh = i;
    cx_note_fn(i->f);
    return i->f;
}
CxSym *cx_tmpl_candidate(CxSym *tmpl, void *targs, Node *obj, Node *args, int flags)
{
    Tmpl *t = TM(tmpl);
    CxPos sv;
    Ded d;
    CxSym *f = 0;
    (void)obj; (void)flags;
    if (!t || t->kind != TK_FUNC || perr) return 0;
    if (t->from) { f = cx_tmpl_candidate(t->from, targs, obj, args, flags); return f ? inherited_one(t, f) : 0; }
    if (!pattern(t)) return 0;
    int n = cx_nargs(args);
    if (n < t->nreq || (n > t->npar && !t->haspack && !t->pat->fvariadic)) return 0;
    cx_save(&sv);
    cx_trap++;
    if (start_ded(&d, t, targs, cx_tok_of(tmpl))) {
        if (ded_call(&d, t->pat, args, t->npar, t->nreq, t->haspack)) f = finish_ded(&d, t, cx_tok_of(tmpl));
        else args_free(d.d);
    }
    cx_restore(&sv);
    return perr ? 0 : f;
}
CxSym *cx_tmpl_conv(CxSym *tmpl, Type *to, Node *obj, int flags)
{
    Tmpl *t = TM(tmpl);
    CxPos sv;
    Ded d;
    CxSym *f = 0;
    (void)obj; (void)flags;
    if (!t || t->kind != TK_FUNC || !pattern(t) || !t->conv) return 0;
    cx_save(&sv);
    cx_trap++;
    start_ded(&d, t, 0, cx_tok_of(tmpl));
    Type *p = t->pat->fret, *a = to;
    if (cx_is_ref(p)) p = p->ptr_to;
    if (!cx_is_ref(a)) { if (p->kind == T_array) p = ptr_to(p->elem); else if (p->kind == T_func) p = ptr_to(p); else if (!cx_is_ref(t->pat->fret)) p = cx_setcv(p, 0); a = cx_setcv(a, 0); }
    else a = a->ptr_to;
    if (match(&d, p, a, M_CVOK)) f = finish_ded(&d, t, cx_tok_of(tmpl));
    cx_restore(&sv);
    return perr ? 0 : f;
}
CxSym *cx_tmpl_target(CxSym *tmpl, void *targs, Type *ft)
{
    Tmpl *t = TM(tmpl);
    CxPos sv;
    Ded d;
    CxSym *f = 0;
    if (!t || t->kind != TK_FUNC || !pattern(t)) return 0;
    if (ft && (ft->kind == T_ptr || ft->cx == CX_MEMFN)) ft = ft->ptr_to;
    cx_save(&sv);
    cx_trap++;
    if (start_ded(&d, t, targs, cx_tok_of(tmpl))) {
        Type *p = t->pat;
        if (cx_is_auto(p->fret)) p = cx_with_ret(p, ft->fret);
        if (match(&d, p, ft, M_LOOSE)) f = finish_ded(&d, t, cx_tok_of(tmpl));
        if (f && !cx_same_fn(f->type, ft)) f = 0;
    }
    cx_restore(&sv);
    return perr ? 0 : f;
}
/* f<...> where the arguments written are enough, 0 = they are not */
static CxSym *one_spec(CxSym *f, TArgs *raw)
{
    Tmpl *t = TM(f);
    CxPos sv;
    Ded d;
    CxSym *r = 0;
    if (!t || t->kind != TK_FUNC || !pattern(t)) return 0;
    cx_save(&sv);
    cx_trap++;
    if (start_ded(&d, t, raw, cx_tok_of(f))) r = finish_ded(&d, t, cx_tok_of(f));
    cx_restore(&sv);
    return perr ? 0 : r;
}
CxSym *cx_tmpl_only(CxSet *s)
{
    CxSym *r = 0;
    for (int i = 0; i < s->n; i++) {
        CxSym *f = cx_strip_using(s->v[i]);
        if (f->kind != CS_TMPL) { if (s->targs) continue; return 0; }
        f = one_spec(f, s->targs ? (TArgs *)s->targs : args_new(0));
        if (perr) return 0;
        if (f && r) return 0;
        if (f) r = f;
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* which template is more specialized */
static Type *order_type(Type *t, int *ref, int *cv)
{
    *ref = cx_is_ref(t) ? (t->cx == CX_LREF ? 1 : 2) : 0;
    if (*ref) t = t->ptr_to;
    *cv = t->kind == T_array || t->kind == T_func ? 0 : cx_cv(t);
    return t->kind == T_array || t->kind == T_func ? t : cx_setcv(t, 0);
}
/* every type of a fits b's pattern; *tie: < 0 a wins by its references and const, > 0 b */
static int at_least(Type *a, Type *b, TParms *bps, int ret, int *tie)
{
    Ded d;
    d.d = args_new(bps->n); d.ps = bps; d.pk = -1;
    *tie = 0;
    if (ret) { int r, c; return match(&d, order_type(b->fret, &r, &c), order_type(a->fret, &r, &c), 0); }
    Node *x = a->fparams, *y = b->fparams;
    for (; x && y; x = x->next) {
        int xe = x->type->cx == CX_TEXP, ye = y->type->cx == CX_TEXP, r1, r2, c1, c2;
        if (xe && !ye) return 0;
        Type *p = order_type(ye ? y->type->ptr_to : y->type, &r1, &c1), *q = order_type(xe ? x->type->ptr_to : x->type, &r2, &c2);
        if (ye) d.pk++;
        if (!match(&d, p, q, 0)) return 0;
        if (r1 && r2) {
            if (r2 == 1 && r1 == 2) (*tie)--;
            else if (r2 == 2 && r1 == 1) (*tie)++;
            else if (c1 != c2) { if (!(c1 & ~c2)) (*tie)--; else if (!(c2 & ~c1)) (*tie)++; }
        }
        if (!ye) y = y->next;
        else if (xe) y = y->next;
    }
    if (x && x->type->cx != CX_TEXP) return 1;
    if (y && y->type->cx != CX_TEXP) return 1;
    return 1;
}
static int has_texp(Type *f) { for (Node *p = f->fparams; p; p = p->next) if (p->type->cx == CX_TEXP) return 1; return 0; }
static int constrained(Tmpl *t)
{
    int n = 0;
    if (t->ps->req) n++;
    if (t->tokreq) n++;
    for (int i = 0; i < t->ps->n; i++) if (t->ps->v[i].ctok) n++;
    return n;
}
int cx_tmpl_order(CxSym *a, CxSym *b)
{
    if (!a->tmpl || !b->tmpl || a->tmpl == b->tmpl) return 0;
    Tmpl *x = TM(a->tmpl), *y = TM(b->tmpl);
    if (!x || !y || x->kind != TK_FUNC || y->kind != TK_FUNC || !pattern(x) || !pattern(y)) return 0;
    int t1, t2, r = x->conv && y->conv;
    int al = at_least(x->pat, y->pat, y->ps, r, &t1), bl = at_least(y->pat, x->pat, x->ps, r, &t2);
    if (al != bl) return al ? -1 : 1;
    if (!al) return 0;
    if (t1) return t1 < 0 ? -1 : 1;
    int xe = has_texp(x->pat), ye = has_texp(y->pat);
    if (xe != ye) return xe ? 1 : -1;
    return constrained(x) || constrained(y) ? cx_con_order(a, b) : 0;
}
