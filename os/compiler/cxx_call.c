/* cxx_call.c -- overload resolution, the tree of a conversion, and calls: default arguments, arguments
 * converted to the parameters' types. */
#include "cxx_conv.h"

/* ------------------------------------------------------------------ */
/* overload resolution */
/* ic[]: for the comparison; use[]: in the order of f's own parameters; f = 0: the built-in operator for the types bi[] */
/* mv: a copy or move constructor (1) whose argument comes from a conversion function: 2 = one that gives the object itself, so
 * that nothing is moved (core issue 2327), 3 = an explicit one; + 4: it gives the object itself */
typedef struct { CxSym *f, *orig; CxIcs *ic, *use; int n, rew, mv; CxIcs obj; Type *bi[2]; } Cand;            /* obj: that function's object */
/* f copies or moves an object of its class */
int copies(CxSym *f)
{
    CxParam *p = f->fn->params;
    return f->fn->what == FN_CTOR && p && f->fn->nreq <= 1 && cx_is_ref(p->type) && cx_class_of(p->type->ptr_to) == f->fn->cls;
}
static int moves_result(CxSym *f, CxIcs *a)
{
    if (!copies(f)) return 0;
    if (a->kind != IC_USER || a->ambig || !a->conv || a->conv->fn->what != FN_CONV) return 1;
    int own = !cx_is_ref(a->conv->type->fret) && cx_class_of(a->conv->type->fret) == f->fn->cls ? 4 : 0;
    return own | (a->conv->fl & SF_EXPLICIT ? 3 : own ? 2 : 1);
}

/* F1 better than F2: -1, worse: 1, neither: 0 ([over.match.best]) */
static int cand_cmp(Cand *a, Cand *b, int nargs)
{
    int r = 0;
    for (int i = 0; i <= nargs; i++) {
        if (!a->ic[i].kind || !b->ic[i].kind) continue;         /* a static member's missing object */
        int k = cx_ics_cmp(&a->ic[i], &b->ic[i]);
        if (!k) continue;
        if (r && r != k) {
            /* `bool operator==(const T &)' without a const of its own against itself with exchanged operands: g++ takes the one as
             * it is written, and so do many programs from before C++20 */
            if (a->f && b->f && a->rew != b->rew && (a->rew == 2 || b->rew == 2) && (a->f == b->f || cx_same_fn(a->f->type, b->f->type))) return a->rew == 2 ? 1 : -1;
            return 0;
        }
        r = k;
    }
    if (r) return r;
    if (!a->f || !b->f) return !a->f && !b->f ? 0 : a->rew != b->rew ? (a->rew ? 1 : -1) : 0;
    /* T x(e): T's constructors against the conversion function that gives the T.  The standard calls it ambiguous; g++, whose
     * order this is, takes such a function before another constructor, and one that is explicit after it */
    if (!a->mv != !b->mv) { int k = (a->mv | b->mv) & 3; if (k > 1) return (k == 2) == (a->mv != 0) ? -1 : 1; }
    else if (((a->mv | b->mv) & 4) && a->obj.kind && b->obj.kind && a->ic[1].conv != b->ic[1].conv) return cx_ics_cmp(&a->obj, &b->obj);
    CxSym *fa = a->f, *fb = b->f;
    while (fa->fn->inherited) fa = fa->fn->inherited;
    while (fb->fn->inherited) fb = fb->fn->inherited;
    if (!fa->tmpl != !fb->tmpl) return fa->tmpl ? 1 : -1;
    if (fa->tmpl && fb->tmpl) { r = cx_tmpl_order(fa, fb); if (r) return r; }
    else if (fa->fn->tokreq || fb->fn->tokreq) { r = cx_con_order(fa, fb); if (r) return r; }
    /* an inherited constructor is worse than one of the class itself */
    if (a->f->fn->what == FN_CTOR && b->f->fn->what == FN_CTOR && !a->f->fn->inherited != !b->f->fn->inherited) return a->f->fn->inherited ? 1 : -1;
    /* C++20: as written before rewritten, that before exchanged */
    if (a->rew != b->rew) return a->rew < b->rew ? -1 : 1;
    return 0;
}

static char *arg_types(Node *args)
{
    char *s = cx_fmt("");
    for (Node *a = args; a; a = a->next) {
        const char *one = cx_is_ilist(a) ? "{...}" : NK(a) == N_cxover ? "<overloaded function>" : cx_tname(a->type);
        s = cx_fmt("%s%s%s", s, a == args ? "" : ", ", one);
    }
    return s;
}

/* the functions of a set that can be called with obj and args, added to cs.  rew: 1 = rewritten, 2 = and with exchanged
 * operands (args are b, a then; ic[] is kept in the order a, b) */
typedef struct { Cand *v; int n, cap; CxSym *only; int nfun; } Cands;
/* the lists are given back: most calls have dozens of candidates and one function */
static Cands cand_had[8];
static int ncand_had;
static void cands_end(Cands *cs) { if (cs->cap && ncand_had < 8) cand_had[ncand_had++] = *cs; }
static Cand *cand_new(Cands *cs)
{
    if (!cs->cap && ncand_had) { ncand_had--; cs->v = cand_had[ncand_had].v; cs->cap = cand_had[ncand_had].cap; }
    if (cs->n == cs->cap) {
        int k = cs->cap ? cs->cap * 2 : 4;
        Cand *v = (Cand *)heap_alloc((uint32_t)k * (uint32_t)sizeof(Cand));
        for (int i = 0; i < cs->n; i++) v[i] = cs->v[i];
        cs->v = v; cs->cap = k;
    }
    Cand *c = &cs->v[cs->n++];
    c->f = 0; c->orig = 0; c->ic = 0; c->use = 0; c->n = 0; c->rew = 0; c->mv = 0; c->obj = ics_none(); c->bi[0] = 0; c->bi[1] = 0;
    return c;
}
/* a parameter of type p for an operand that is an enumeration e: of its type or a reference to it */
static int enum_param(CxParam *p, Type *e) { return p && cx_is_enum(e) && cx_same_uq(cx_noref(p->type), e); }
static int add_cands(Cands *cs, CxSet *set, Node *obj, Node *all, int flags, int rew)
{
    int na = cx_nargs(all), first = cs->n;
    CxIcs *room = 0;
    for (int i = 0; i < set->n; i++) {
        CxSym *orig = set->v[i], *f = cx_strip_using(orig);
        Node *args = all;
        if (f->kind == CS_TMPL) {
            /* a member template as an operator: the first operand is its object */
            int m = (flags & CF_OPER) && f->scope && f->scope->kind == SC_CLASS;
            if (m && (cx_is_ilist(args) || NK(args) == N_cxover)) continue;
            f = cx_tmpl_candidate(f, set->targs, m ? args : obj, m ? args->next : args, flags);
            if (perr) return 0;
            if (!f) continue;
        } else if (set->targs) continue;
        if (f->kind != CS_FUNC) continue;
        if (f->fn->tokreq && !f->tmpl && !cx_fn_fits(f)) continue;
        cs->nfun++; cs->only = f;
        if ((f->fl & SF_EXPLICIT) && (flags & CF_COPYLIST) == 0 && !(flags & CF_EXPLICIT) && f->fn->what == FN_CTOR) continue;
        CxFunc *fn = f->fn;
        int mem = (flags & CF_OPER) && fn->cls && !(f->fl & SF_STATIC);
        if (na - mem < fn->nreq || (na - mem > fn->nparams && !f->type->fvariadic)) continue;
        if ((flags & CF_ENUMOP) && !mem && !enum_param(fn->params, args->type) &&
            !(args->next && fn->params && !cx_is_ilist(args->next) && enum_param(fn->params->next, args->next->type))) continue;
        CxIcs *ic = room ? room : (CxIcs *)heap_alloc((uint32_t)(na + 1) * (uint32_t)sizeof(CxIcs));
        room = ic;
        ic[0] = ics_none();
        int ok = 1;
        if (mem) {
            /* an operator as a member: the first operand is the object */
            if (cx_is_ilist(args) || NK(args) == N_cxover) continue;
            ic[1] = this_ics(f, args);
            if (!ic[1].kind) ok = 0;
            args = args->next;
        } else if (fn->cls && !(f->fl & SF_STATIC) && fn->what != FN_CTOR && obj) {
            CxClass *oc = cx_class_of(obj->type);
            if (oc == fn->cls || cx_derives(oc, fn->cls)) {
                ic[0] = this_ics(f, obj);
                if (orig->kind == CS_USING && ic[0].kind) { ic[0].rank = RK_EXACT; ic[0].cvt = CK_NONE; ic[0].depth = 0; }
                /* the object seen as the class the name was found in: hiding took care of the rest */
            }
            if (!ic[0].kind) ok = 0;
        }
        CxParam *p = fn->params;
        int k = 1 + mem;
        for (Node *a = args; ok && a; a = a->next, k++) {
            if (p) {
                int cp = na == 1 && copies(f);
                ic[k] = cx_ics(a, p->type, (flags & ~(CF_EXPLICIT | CF_COPYLIST | CF_NARROW | CF_OPER | CF_ENUMOP)) | (cp && (flags & CF_EXPLICIT) ? CF_XCONV : 0));
                /* not X(X &&) for an X another constructor makes of the argument: that one takes it itself */
                if (cp && ic[k].kind == IC_USER && !cx_is_ilist(a) && ic[k].conv && ic[k].conv->fn->what == FN_CTOR && ic[k].conv->fn->cls == fn->cls) ok = 0;
                p = p->next;
            }
            else { ic[k] = ics_none(); ic[k].kind = IC_ELLIPSIS; if (cx_is_ilist(a)) ok = 0; }
            if (!ic[k].kind) ok = 0;
            if (perr) return 0;
        }
        if (!ok) continue;
        int dup = 0;
        for (int j = first; j < cs->n; j++) if (cs->v[j].f == f) dup = 1;
        if (dup) continue;
        Cand *c = cand_new(cs);
        room = 0;
        c->f = f; c->orig = orig; c->n = na; c->rew = rew;
        c->mv = na == 1 && (flags & CF_EXPLICIT) ? moves_result(f, &ic[1]) : 0;
        if (c->mv && ic[1].kind == IC_USER && ic[1].conv && ic[1].conv->fn->what == FN_CONV && !ic[1].ambig) c->obj = this_ics(ic[1].conv, args);
        c->ic = c->use = ic;
        if (rew == 2) {
            c->ic = (CxIcs *)heap_alloc(3 * (uint32_t)sizeof(CxIcs));
            c->ic[0] = ic[0]; c->ic[1] = ic[2]; c->ic[2] = ic[1];
        }
    }
    return 1;
}
/* the best one; *other: >= 0 = one that is as good */
static int best_cand(Cands *cs, int na, int *other)
{
    int b = 0;
    *other = -1;
    for (int i = 1; i < cs->n; i++) if (cand_cmp(&cs->v[i], &cs->v[b], na) < 0) b = i;
    for (int i = 0; i < cs->n; i++) if (i != b && cand_cmp(&cs->v[b], &cs->v[i], na) >= 0) { *other = i; break; }
    return b;
}
static const char *cand_name(Cand *c)
{
    if (c->f) return cx_fmt("'%y'", c->f);
    return c->bi[1] ? cx_fmt("the built-in one for '%t' and '%t'", c->bi[0], c->bi[1]) : cx_fmt("the built-in one for '%t'", c->bi[0]);
}
/* an operator (cxx_oper.c): the user's functions s[0], the rewritten ones s[1] and s[2] (operands exchanged), the built-in ones
 * bi[].  1: *r says which; 0: none fits; -1: ambiguous (an error) */
static int resolve_oper(Cands *pc, CxSet *s, Type *(*bi)[2], int nbi, Node *a, Node *b, CxOpSel *r, Token *t, const char *what)
{
    int na = b ? 2 : 1, other, fl = CF_OPER;
    r->f = 0; r->ics = 0; r->rew = 0; r->bi[0] = 0; r->bi[1] = 0;
    if (perr) return 0;
    if (!(a->type && !cx_is_ilist(a) && NK(a) != N_cxover && cx_is_class(a->type)) && !(b && b->type && !cx_is_ilist(b) && NK(b) != N_cxover && cx_is_class(b->type))) fl |= CF_ENUMOP;
    for (int i = 0; i < 3; i++) {
        if (!s[i].n) continue;
        Node *x = cx_copy(i == 2 ? b : a);
        x->next = 0;
        if (b) { x->next = cx_copy(i == 2 ? a : b); x->next->next = 0; }
        if (!add_cands(pc, &s[i], 0, x, fl, i)) return 0;
    }
    if ((fl & CF_ENUMOP) && !pc->n) return 0;            /* only the built-in one is left */
    int user = pc->n, bf = bi && nbi && bi[0][0]->is_bool ? CF_EXPLICIT | CF_BOOLCTX : 0;
    for (int i = 0; i < nbi; i++) {
        int hid = 0;
        for (int k = 0; k < user && !hid; k++) {
            CxSym *f = pc->v[k].f;
            CxParam *p = f->fn->params, *q = p ? p->next : 0;
            if (pc->v[k].rew || f->tmpl || f->fn->cls || f->fn->nparams != na) continue;
            hid = cx_same(cx_setcv(p->type, 0), bi[i][0]) && (!b || !bi[i][1] || cx_same(cx_setcv(q->type, 0), bi[i][1]));
        }
        if (hid) continue;
        CxIcs *ic = (CxIcs *)heap_alloc(3 * (uint32_t)sizeof(CxIcs));
        ic[0] = ics_none();
        ic[1] = cx_ics(a, bi[i][0], bf);
        if (!ic[1].kind || perr) continue;
        ic[2] = ics_none();
        if (b && bi[i][1]) { ic[2] = cx_ics(b, bi[i][1], bf); if (!ic[2].kind) continue; }        /* x++ has none for its 0 */
        Cand *c = cand_new(pc);
        c->n = na; c->ic = c->use = ic; c->bi[0] = bi[i][0]; c->bi[1] = b ? bi[i][1] : 0;
    }
    if (perr || !pc->n) return 0;
    int k = best_cand(pc, na, &other);
    if (other >= 0) {
        Node *x = cx_copy(a);
        x->next = b ? cx_copy(b) : 0;
        if (b) x->next->next = 0;
        cx_err(t, "'%s' is ambiguous for (%s): %s or %s", what, arg_types(x), cand_name(&pc->v[k]), cand_name(&pc->v[other]));
        return -1;
    }
    r->f = pc->v[k].f; r->rew = pc->v[k].rew;
    r->ics = pc->v[k].f ? pc->v[k].use : pc->v[k].use + 1;
    r->bi[0] = pc->v[k].bi[0]; r->bi[1] = pc->v[k].bi[1];
    return 1;
}
int cx_resolve_oper(CxSet *s, Type *(*bi)[2], int nbi, Node *a, Node *b, CxOpSel *r, Token *t, const char *what)
{
    Cands cs;
    cs.v = 0; cs.n = 0; cs.cap = 0; cs.only = 0; cs.nfun = 0;
    int k = resolve_oper(&cs, s, bi, nbi, a, b, r, t, what);
    cands_end(&cs);
    return k;
}
static CxSym *resolve(Cands *pc, CxSet *set, Node *obj, Node *args, int flags, CxIcs **ics, Token *t, const char *what)
{
    int na = cx_nargs(args), quiet = t == 0, other;
    if (perr || !add_cands(pc, set, obj, args, flags, 0)) return 0;
    CxSym *only = pc->only;
    int nfun = pc->nfun;
    if (!pc->n) {
        if (quiet) return 0;
        if (nfun == 1 && only && na < only->fn->nreq) cx_err(t, "too few arguments to '%y' (%d given)", only, na);
        else if (nfun == 1 && only && na > only->fn->nparams && !only->type->fvariadic) cx_err(t, "too many arguments to '%y' (%d given)", only, na);
        else if (nfun == 1 && only) {
            CxParam *p = only->fn->params;
            for (Node *a = args; a && p; a = a->next, p = p->next)
                if (!cx_can_convert(a, p->type, flags & ~CF_EXPLICIT)) {
                    if (cx_is_ilist(a) || NK(a) == N_cxover) cx_err(t, "no matching function for call to '%s(%s)': no conversion to '%t'", what, arg_types(args), p->type);
                    else cx_err(t, "cannot convert '%t' to '%t' for a parameter of '%y'", a->type, p->type, only);
                    return 0;
                }
            if (obj && only->fn->cls && !(only->fl & SF_STATIC)) cx_err(t, "'%y' cannot be called for an object of type '%t'", only, obj->type);
            else cx_err(t, "no matching function for call to '%s(%s)'", what, arg_types(args));
        } else cx_err(t, "no matching function for call to '%s(%s)'", what, arg_types(args));
        return 0;
    }
    int b = best_cand(pc, na, &other);
    if (other >= 0) {
        if (!quiet) cx_err(t, "the call of overloaded '%s(%s)' is ambiguous: '%y' and '%y'", what, arg_types(args), pc->v[b].f, pc->v[other].f);
        else set->adl = -1;             /* tell the caller it was ambiguous */
        return 0;
    }
    if (ics) *ics = pc->v[b].use;
    return pc->v[b].f;
}
CxSym *cx_resolve(CxSet *set, Node *obj, Node *args, int flags, CxIcs **ics, Token *t, const char *what)
{
    Cands cs;
    cs.v = 0; cs.n = 0; cs.cap = 0; cs.only = 0; cs.nfun = 0;
    CxSym *f = resolve(&cs, set, obj, args, flags, ics, t, what);
    cands_end(&cs);
    return f;
}

/* the function of a set whose type to asks for (0: the only one) */
CxSym *cx_pick_overload(Node *n, Type *to, Token *t, int quiet)
{
    CxSet *s = NSET(n);
    CxSym *r = 0;
    Type *ft = 0;
    int tomem = 0;
    if (to) {
        Type *u = cx_is_ref(to) ? to->ptr_to : to;
        if (cx_is_ptr(u) || cx_is_memfn(u)) ft = u->ptr_to;
        else if (u->kind == T_func) ft = u;
        if (!ft || ft->kind != T_func || (n->op && u->kind == T_func)) { if (!quiet) cx_err(t, "the overloaded function '%s' cannot be converted to '%t'", s->v[0]->name, to); return 0; }
        tomem = cx_is_memfn(u);
    }
    int cnt = 0;
    for (int i = 0; i < s->n; i++) {
        CxSym *f = cx_strip_using(s->v[i]);
        int again = 0;
        for (int j = 0; j < i; j++) if (cx_strip_using(s->v[j]) == f) again = 1;
        if (again) continue;            /* by two using-declarations */
        if (f->kind == CS_TMPL) {
            if (!ft) continue;
            f = cx_tmpl_target(f, s->targs, ft);
            if (!f) continue;
            if (r && !r->tmpl) continue;
        }
        if (f->kind != CS_FUNC) continue;
        if (ft) {
            int mem = f->fn->cls && !(f->fl & SF_STATIC);
            if (mem != tomem) continue;
            if (cx_is_auto(f->type->fret)) { cx_need_body(f); if (perr) return 0; }
            if (!(cx_same_fn(f->type, ft) && cx_same(f->type->fret, ft->fret))) continue;
            if ((ft->fq & FQ_NOEXCEPT) && !(f->type->fq & FQ_NOEXCEPT)) continue;
        }
        if (r == f) continue;           /* found twice: the name and a using-declaration */
        if (r && r->tmpl && !f->tmpl) cnt = 0;
        r = f; cnt++;
    }
    if (cnt == 1) {
        /* the function was named in the class optype */
        if (!quiet && n->optype && cx_class_of(n->optype) && r->fn && r->fn->cls)
            for (int i = 0; i < s->n; i++) if (cx_strip_using(s->v[i]) == (r->tmpl ? r->tmpl : r)) { cx_check_access(s->v[i], cx_class_of(n->optype), 0, t); if (perr) return 0; break; }
        return r;
    }
    if (!quiet) cx_err(t, cnt ? "the overloaded function '%s' is ambiguous here" : "no function '%s' matches the type '%t'", s->v[0]->name, to);
    return 0;
}

Node *cx_fn_ref(CxSym *f, Token *t)
{
    if (cx_is_auto(f->type->fret) && !(f->fn->body == BODY_BUSY)) cx_need_body(f);
    if ((f->fl & SF_DELETED) && !cx_uneval) { cx_err(t, "use of the deleted function '%y'", f); }
    if (f->fn->toknoex && !(f->fn->cls && !f->fn->cls->complete)) cx_noexcept_parse(f);
    Node *n = cx_mk(N_ident, f->type, CAT_LV, t);
    n->cs = f;
    n->name = f->name;
    return n;
}

/* ------------------------------------------------------------------ */
/* building the tree of a conversion */
static Node *fn_value(CxSym *f, Type *to, Token *t)
{
    if (cx_is_memfn(to)) {
        Node *a = cx_mk(N_addr, cx_memptr(f->fn->cls->type, f->type), CAT_PR, t);
        a->a = cx_fn_ref(f, t);
        return a;
    }
    Node *c = cx_mk(N_cast, ptr_to(f->type), CAT_PR, t);
    c->a = cx_fn_ref(f, t);
    return c;
}
/* a scalar prvalue to another scalar type, any allowed step */
Node *cx_conv_scalar(Node *n, Type *to)
{
    Type *t = cx_setcv(to, 0);
    n = cx_rvalue(n);
    if (perr || cx_same(n->type, t)) return n;
    Type *f = n->type;
    if (cx_is_ptr(t) && cx_is_ptr(f)) {
        CxClass *d = cx_class_of(f->ptr_to), *b = cx_class_of(t->ptr_to);
        if (d && b && d != b && cx_derives(d, b)) {
            Node *r = cx_to_base(n, b, cx_tok(n), 0);
            return perr ? n : cx_cast(r, t);
        }
        return cx_cast(n, t);
    }
    if (cx_is_memptr(t) || cx_is_memfn(t)) {
        if (cx_is_nullptr(f) || is_zero(n)) {
            Node *z;
            if (cx_is_memptr(t)) z = cx_int(-1, t, cx_tok(n));
            else z = cx_mk(N_cxzero, t, CAT_PR, cx_tok(n));
            if (!cx_has_effects(n)) return z;
            Node *c = cx_mk(N_comma, t, CAT_PR, cx_tok(n));
            c->a = n; c->b = z;
            return c;
        }
        /* a member of a base as one of the derived class: the base's offset is added */
        CxClass *fc = cx_class_of(f->mcls), *tc = cx_class_of(t->mcls);
        long long add = 0;
        if (fc != tc && fc && tc) {
            CxPath p;
            int up = cx_derives(tc, fc), k = up ? cx_base_path(tc, fc, &p) : cx_base_path(fc, tc, &p);
            if (k != 1) { cx_err_at(n, "'%y' is an ambiguous base", up ? fc->sym : tc->sym); return n; }
            if (!cx_base_ok(up ? tc : fc, up ? fc : tc)) { cx_err_at(n, "'%y' is an inaccessible base of '%y'", up ? fc->sym : tc->sym, up ? tc->sym : fc->sym); return n; }
            if (p.vb) { cx_err_at(n, "a pointer to a member of the virtual base '%y' cannot be converted", up ? fc->sym : tc->sym); return n; }
            add = up ? (long long)p.off : -(long long)p.off;
        }
        if (cx_is_memptr(t)) {
            if (n->kind == N_intlit) return cx_int((long long)n->val64 == -1 ? -1 : (long long)n->val64 + add, t, cx_tok(n));
            Node *c = cx_mk(N_cast, t, CAT_PR, cx_tok(n));
            c->a = n; c->val64 = (unsigned long long)add; c->op = add != 0;
            return c;
        }
        Node *c = cx_mk(N_cast, t, CAT_PR, cx_tok(n));
        c->a = n; c->val64 = (unsigned long long)add; c->op = add != 0;
        return c;
    }
    if (cx_is_nullptr(f) && (cx_is_ptr(t) || t->is_bool)) {
        Node *z = cx_int(0, t, cx_tok(n));
        if (!cx_has_effects(n)) return z;
        Node *c = cx_mk(N_comma, t, CAT_PR, cx_tok(n));
        c->a = n; c->b = z;
        return c;
    }
    if (cx_is_enum(t) || cx_is_enum(f) || cx_is_arith(t) || cx_is_arith(f) || cx_is_ptr(f) || cx_is_ptr(t) || cx_is_nullptr(t)) return cx_cast(n, t);
    return cx_cast(n, t);
}
/* an object of class type copied or moved: a class prvalue from a glvalue */
Node *cx_class_copy(Node *n, Type *to, Token *t)
{
    CxClass *c = cx_class_of(to);
    if (perr) return n;
    if (n->cat == CAT_PR && cx_class_of(n->type) == c) return n;
    if (!cx_need_complete(to, t)) return n;
    if (c->is_abstract) { cx_err(t, "'%t' is an abstract class", to); return n; }
    Node *args = n->next ? cx_copy(n) : n;
    CxSet s;
    CxIcs *ics;
    ctor_set(c, &s);
    CxSym *f = cx_resolve(&s, 0, args, CF_NOUSER, &ics, t, c->sym->name);
    if (!f) return n;
    return cx_call_fn(f, 0, args, ics, 0, t);
}

Node *cx_apply(Node *n, Type *to, CxIcs *ic, int flags, Token *t)
{
    CxIcs one;
    if (perr) return n;
    if (!ic) { one = cx_ics(n, to, flags); ic = &one; }
    if (!ic->kind) { cx_err(t, "no conversion"); return n; }
    if (ic->ambig) { cx_err(t, "the conversion from %s to '%t' is ambiguous", type_of(n), to); return n; }
    if (cx_is_ilist(n)) return cx_list_init(to, n, 1, t);
    if (ic->kind == IC_ELLIPSIS) return n;
    if (cx_is_ref(to)) {
        Type *x = to->ptr_to;
        if (ic->temp) {
            Node *v = cx_init(cx_setcv(x, 0), IN_COPY, n, t);
            if (perr) return n;
            if (!v) v = cx_mk(N_cxzero, cx_setcv(x, 0), CAT_PR, t);
            Node *m = cx_mk(N_cxtemp, x, CAT_XV, t);
            m->a = v;
            return cx_addr_of(m);
        }
        if (ic->kind == IC_USER) {
            /* bound to what a conversion function gives */
            n = cx_call_fn(ic->conv, n->cat == CAT_PR ? cx_materialize(n) : n, 0, 0, 0, t);
            if (perr) return n;
        }
        if (NK(n) == N_cxover) {
            CxSym *f = cx_pick_overload(n, to, t, 0);
            if (!f) return n;
            Node *c = cx_mk(N_cast, ptr_to(x), CAT_PR, t);
            c->a = cx_fn_ref(f, t);
            return c;
        }
        if (bf_of(n)) { cx_err(t, "cannot bind a bit-field to '%t'", to); return n; }
        if (n->cat == CAT_PR) n = cx_materialize(n);
        CxClass *b = cx_class_of(x), *d = cx_class_of(n->type);
        if (b && d && b != d) { n = cx_to_base(n, b, t, (flags & CF_CSTYLE) != 0); if (perr) return n; }
        Node *a = cx_addr_of(n);
        if (n->type->kind == T_func) { a = cx_mk(N_cast, ptr_to(x), CAT_PR, t); a->a = n; return a; }
        if (!cx_same(a->type->ptr_to, x)) {
            /* the address with the cv of the reference */
            if (a->kind == N_addr) { a = cx_copy(a); a->type = ptr_to(x); }
            else { Node *c = cx_mk(N_cast, ptr_to(x), CAT_PR, t); c->a = a; a = c; }
        }
        return a;
    }
    Type *u = cx_setcv(to, 0);
    if (cx_is_class(u)) {
        if (ic->kind == IC_STD) {
            if (n->cat == CAT_PR && cx_class_of(n->type) == cx_class_of(u)) return n;
            return cx_class_copy(n, u, t);
        }
        if (ic->conv->fn->what == FN_CTOR) {
            CxFunc *fn = ic->conv->fn;
            CxIcs k[2];
            k[0] = ics_none();
            if (fn->nparams) k[1] = cx_ics(n, fn->params->type, CF_NOUSER | (flags & CF_CSTYLE));
            else { k[1] = ics_none(); k[1].kind = IC_ELLIPSIS; }
            Node *a = n->next ? cx_copy(n) : n;
            return cx_call_fn(ic->conv, 0, a, k, 0, t);
        }
        Node *r = cx_call_fn(ic->conv, n->cat == CAT_PR ? cx_materialize(n) : n, 0, 0, 0, t);
        if (perr) return n;
        if (r->cat == CAT_PR && cx_class_of(r->type) == cx_class_of(u)) return r;
        return cx_class_copy(r, u, t);
    }
    if (ic->kind == IC_USER) {
        Node *r = cx_call_fn(ic->conv, n->cat == CAT_PR ? cx_materialize(n) : n, 0, 0, 0, t);
        if (perr) return n;
        return cx_conv_scalar(r, u);
    }
    if (NK(n) == N_cxover) {
        if (cx_same_uq(u, ty_bool)) n = cx_only_fn(n);
        Node *v = only_fn(n, u);
        if (v) return cx_conv_scalar(v, u);
        CxSym *f = cx_pick_overload(n, u, t, 0);
        if (!f) return n;
        if (cx_is_memfn(u) && (n->cxf & CXF_QUAL) && !n->op) { cx_err(t, "'&' is needed for a pointer to the member function '%y'", f); return n; }
        return cx_conv_scalar(fn_value(f, u, t), u);
    }
    return cx_conv_scalar(n, u);
}

/* a narrowing conversion that is an error: that of a constant.  Any other one g++ takes with a warning; where
 * a mistake only rules a candidate out it counts, too */
int bad_narrow(Node *n, Type *to)
{
    if (no_narrow || !cx_narrows(n, to)) return 0;
    if (cx_trap || perr) return 1;
    if (NK(n) == N_cxover) return cx_is_memfn(cx_ics(n, ty_bool, 0).from);              /* &C::f as a bool */
    if (!n->type || cx_is_class(n->type)) return 0;
    Node *v = cx_rvalue(n);
    if (perr) return 1;
    v = cx_fold(v);
    return v && (v->kind == N_intlit || v->kind == N_charlit);
}
Node *cx_convert(Node *n, Type *to, int flags, Token *t)
{
    if (perr) return n;
    CxIcs ic = cx_ics(n, to, flags);
    if (perr) return n;
    if (!ic.kind) {
        if (cx_is_ilist(n)) { cx_list_init(to, n, 1, t); if (!perr) cx_err(t, "cannot convert a braced list to '%t'", to); return n; }
        if (NK(n) == N_cxover) { if (cx_pick_overload(n, to, t, 0) && !perr) cx_err(t, "cannot convert the function '%s' to '%t'", NSET(n)->v[0]->name, to); return n; }
        if (cx_is_ref(to) && ref_related(to->ptr_to, n->type)) {
            if (cx_cv(n->type) & ~cx_cv(to->ptr_to)) cx_err(t, "binding a reference of type '%t' to '%t' discards qualifiers", to, n->type);
            else if (bf_of(n)) cx_err(t, "cannot bind a bit-field to '%t'", to);
            else cx_err(t, "cannot bind a reference of type '%t' to %s of type '%t'", to, n->cat == CAT_LV ? "an lvalue" : "an rvalue", n->type);
        } else if (n->type->kind == T_void) cx_err(t, "a value of type 'void' is used");
        else if (cx_is_class(n->type) && !cx_complete(n->type)) cx_err(t, "'%t' is an incomplete type", n->type);
        else if (cx_is_class(cx_noref(to)) && !cx_complete(cx_noref(to))) cx_err(t, "'%t' is an incomplete type", cx_noref(to));
        else cx_err(t, "cannot convert '%t' to '%t'", n->type, to);
        return n;
    }
    if (ic.ambig) { cx_err(t, "the conversion from %s to '%t' is ambiguous", type_of(n), to); return n; }
    if ((flags & CF_NARROW) && bad_narrow(n, to)) { cx_err(t, "a narrowing conversion from %s to '%t' in a braced list", type_of(n), cx_noref(to)); return n; }
    return cx_apply(n, to, &ic, flags, t);
}
Node *cx_to_bool(Node *n, Token *t)
{
    if (perr) return n;
    if (n->type && n->type->is_bool && n->cat == CAT_PR) return n;
    return cx_convert(n, ty_bool, CF_EXPLICIT | CF_BOOLCTX, t);
}

/* ------------------------------------------------------------------ */
/* calls */
Node *cx_default_arg(CxSym *f, CxParam *p, int i, Token *t)
{
    if (p->def) return p->def;
    if (!p->deftok) { cx_err(t, "argument %d of '%y' is missing", i, f); return 0; }
    if (f->fn->cls && f->fn->cls->defining && !f->fn->cls->complete) { cx_err(t, "the default argument of '%y' is used before its class is complete", f); return 0; }
    Token *sv = cx_loc_tok;
    CxSym *sf = cx_loc_fn;
    if (!cx_loc_tok) { cx_loc_tok = t; cx_loc_fn = cx_f ? cx_f->fn : 0; }
    cx_parse_default(f, p);
    cx_loc_tok = sv;
    cx_loc_fn = sf;
    return p->def ? p->def : p->defloc;
}

/* an argument for the ... of a function */
static Node *vararg(Node *a, Token *t)
{
    if (NK(a) == N_cxover) a = cx_rvalue(a);
    if (perr) return a;
    Type *y = a->type;
    if (cx_is_class(y)) {
        CxClass *c = cx_class_of(y);
        if (!cx_need_complete(y, t)) return a;
        if (c->nontriv_call) { cx_err(t, "an object of the type '%t', which cannot be copied bytewise, goes through '...'", y); return a; }
        return a->cat == CAT_PR ? a : cx_class_copy(a, cx_setcv(y, 0), t);
    }
    a = cx_rvalue(a);
    if (perr) return a;
    y = a->type;
    if (y->kind == T_void) { cx_err(t, "a value of type 'void' is used"); return a; }
    if (cx_is_nullptr(y)) return cx_cast(a, ptr_to(ty_void));
    if (cx_is_flt(y)) return y->size == 4 ? cx_cast(a, ty_double) : a;
    if (cx_is_scoped(y)) return a;
    if (cx_is_int(y) || cx_is_enum(y)) return cx_cast(a, cx_promoted(y));
    return a;
}

/* the arguments a function gets, converted; ics[1...] = their sequences or 0 */
static Node *convert_args(CxSym *f, Node *args, CxIcs *ics, Token *t)
{
    Node *head = 0, *tail = 0, *nx;
    CxParam *p = f->fn->params;
    int i = 1;
    for (Node *a = args; a && !perr; a = nx, i++) {
        nx = a->next;
        Node *in = a, *r;
        if (nx) in = cx_copy(a);
        if (p) {
            Token *at = cx_is_ilist(a) ? t : t;
            if (ics && ics[i].kind) r = cx_apply(in, p->type, &ics[i], 0, at);
            else r = cx_convert(in, p->type, 0, at);
            if (perr) return 0;
            if (!cx_is_ref(p->type) && cx_is_class(p->type)) {
                CxClass *c = cx_class_of(p->type);
                if (c && c->is_abstract) { cx_err(t, "a parameter of the abstract type '%t'", p->type); return 0; }
            }
            p = p->next;
        } else {
            if (!f->type->fvariadic) { cx_err(t, "too many arguments to '%y'", f); return 0; }
            r = vararg(in, t);
        }
        if (perr) return 0;
        if (r->next || r == a) r = cx_copy(r);
        if (tail) tail->next = r; else head = r;
        tail = r;
    }
    for (; p && !perr; p = p->next, i++) {
        Node *d = cx_default_arg(f, p, i, t);
        if (perr) return 0;
        if (!d) d = cx_mk(N_cxzero, cx_setcv(p->type, 0), CAT_PR, t);
        d = cx_copy(d);
        if (tail) tail->next = d; else head = d;
        tail = d;
    }
    return head;
}

/* a base is being initialized: the class it is a base of */
Type *cx_whole;
Node *cx_call_fn(CxSym *f, Node *obj, Node *args, CxIcs *ics, int cxf, Token *t)
{
    CxFunc *fn = f->fn;
    if (perr) return obj ? obj : cx_int(0, ty_int, t);
    if (f->fl & SF_DELETED) { cx_err(t, "use of the deleted function '%y'", f); return cx_int(0, ty_int, t); }
    if (fn->what == FN_CONV && obj && cx_class_of(obj->type)) { cx_check_access(f, cx_class_of(obj->type), obj->type, t); if (perr) return cx_int(0, ty_int, t); }
    if (fn->what == FN_CTOR) {
        /* the constructor of a base: for an object of the class it is a base of */
        CxClass *c = fn->cls;
        Type *whole = cx_whole;
        cx_whole = 0;
        cx_check_access(f, c, whole ? whole : c->type, t);
        if (perr) return cx_int(0, ty_int, t);
        Node *a = convert_args(f, args, ics, t);
        if (perr) return cx_int(0, ty_int, t);
        if ((f->fl & SF_TRIVIAL) && a && !a->next) {
            /* a trivial copy or move: the bytes */
            Node *l = cx_mk(N_cxload, c->type, CAT_PR, t);
            l->a = cx_lref(a, CAT_LV);
            l->cs = f;
            return l;
        }
        Node *n = cx_mk(N_cxctor, c->type, CAT_PR, t);
        n->cs = f;
        n->params = a;
        n->ival = (uint32_t)cx_nargs(a);
        return n;
    }
    Node *self = 0;
    if (fn->cls && !(f->fl & SF_STATIC)) {
        if (!obj) { cx_err(t, "'%y' is called without an object", f); return cx_int(0, ty_int, t); }
        Node *o = obj->cat == CAT_PR ? cx_materialize(obj) : obj;
        o = cx_to_base(o, fn->cls, t, 1);
        if (perr) return obj;
        self = cx_addr_of(o);
        int cv = ((f->type->fq & FQ_CONST) ? 1 : 0) | ((f->type->fq & FQ_VOLATILE) ? 2 : 0);
        Type *want = ptr_to(cx_setcv(fn->cls->type, cv));
        if (!cx_same(self->type, want)) { self = cx_copy(self); self->type = want; }
    }
    if (cx_is_auto(f->type->fret)) {
        if (fn->body == BODY_BUSY) { cx_err(t, "'%y' is used before its return type is deduced", f); return cx_int(0, ty_int, t); }
        cx_need_body(f);
        if (perr) return cx_int(0, ty_int, t);
        if (cx_is_auto(f->type->fret)) { cx_err(t, "'%y' is used before its return type is deduced", f); return cx_int(0, ty_int, t); }
    }
    Node *a = convert_args(f, args, ics, t);
    if (perr) return cx_int(0, ty_int, t);
    Type *ret = f->type->fret, *rt = cx_noref(ret);
    int cat = !cx_is_ref(ret) ? CAT_PR : ret->cx == CX_LREF || rt->kind == T_func ? CAT_LV : CAT_XV;
    if (cat == CAT_PR && cx_is_class(rt) && !cx_uneval && !cx_need_complete(rt, t)) return cx_int(0, ty_int, t);
    if (cat == CAT_PR && !cx_is_class(rt)) rt = cx_setcv(rt, 0);
    Node *n = cx_mk(N_call, rt, cat, t);
    Node *c = cx_mk(N_ident, f->type, CAT_LV, t);
    c->cs = f; c->name = f->name;
    n->a = c;
    n->cs = f;
    n->params = a;
    if (self) { self = self->next ? cx_copy(self) : self; self->next = a; n->params = self; }
    n->ival = (uint32_t)cx_nargs(n->params);
    n->cxf = (uint16_t)(cxf & (CXF_ORDER | CXF_RORDER));
    if (self && (f->fl & SF_VIRTUAL) && !(cxf & CXF_QUAL)) {
        CxClass *d = cx_class_of(obj->type);
        int known = (f->fl & SF_FINAL) || (d && d->is_final) || obj->cat == CAT_PR || NK(obj) == N_cxtemp ||
                    (obj->kind == N_ident && obj->cs && obj->cs->kind == CS_VAR && !cx_is_ref(obj->cs->type) && !(obj->cs->fl & SF_EXTERN));
        if (known && d && d != fn->cls) {
            /* the final overrider for the class the object is known to have */
            known = 0;
        }
        if (!known) n->cxf |= CXF_VIRT;
        else if (f->fl & SF_PURE) n->cxf |= CXF_VIRT;
    }
    if ((f->fl & SF_CONSTEVAL) && !cx_uneval && !(cx_f && cx_f->fn && (cx_f->fn->fl & SF_CONSTEVAL)) && !cx_constctx) {
        CvObj *o;
        if (cx_is_void(rt)) return n;
        o = cx_eval_obj(n, rt, 0, 1, t);
        if (!o) {
            const char *why = cx_eval_why();
            cx_err(t, why ? "the call of the consteval function '%y' is not a constant expression: %s" : "the call of the consteval function '%y' is not a constant expression", f, why);
            return n;
        }
        if (cx_is_class(rt)) { Node *k = cx_mk(N_cxconst, rt, CAT_PR, t); k->sval = (const char *)(void *)o; return k; }
        Node *k = cx_cval_node(o, 0, rt, t);
        if (k) return k;
    }
    return n;
}

Node *cx_call_set(CxSet *set, Node *obj, Node *args, int cxf, Token *t)
{
    CxIcs *ics = 0;
    CxSym *f = cx_resolve(set, obj, args, 0, &ics, t, set->n ? set->v[0]->name : "?");
    if (!f) return cx_int(0, ty_int, t);
    return cx_call_fn(f, obj, args, ics, cxf, t);
}
static int member_set(Node *obj, const char *name, CxSet *s, CxLook *lk, Token *t)
{
    CxClass *c = cx_class_of(obj->type);
    if (!c || !cx_complete(obj->type) || !cx_lookup_class(c, name, lk, 0) || cx_look_amb(lk, name, t) || !lk->set.n) return 0;
    *s = lk->set;
    return 1;
}
Node *cx_call_member(Node *obj, const char *name, Node *args, Token *t)
{
    CxSet s;
    CxLook lk;
    CxIcs *ics = 0;
    if (perr) return obj;
    if (!member_set(obj, name, &s, &lk, t)) { if (!perr) cx_err(t, "'%t' has no member function '%s'", obj->type, name); return obj; }
    CxSym *f = cx_resolve(&s, obj, args, 0, &ics, t, name);
    if (!f) return obj;
    cx_check_access(f, cx_class_of(obj->type), obj->type, t);
    return cx_call_fn(f, obj, args, ics, 0, t);
}
