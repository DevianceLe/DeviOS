/* cxx_conv.c -- conversions; cxx_call.c has overload resolution and calls, cxx_init.c initialization.
 *
 * An implicit conversion sequence (CxIcs) is computed first and only looked at
 * (cx_ics(), [over.best.ics]); cx_apply() then builds the tree for it.
 * cx_resolve() picks the best function of a set by comparing the sequences.
 *
 * Initialization (cx_init(), cx_list_init()) gives what lowering stores: "a prvalue
 * of the type"; for a reference its address (a pointer prvalue); 0 = nothing to do.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx_conv.h"

int cx_nargs(Node *args) { int n = 0; for (; args; args = args->next) n++; return n; }
int cx_arr_of_unknown(Type *t) { return t->kind == T_array && !t->arr_len && !t->align; }
int is_zero(Node *n) { return n && n->kind == N_intlit && (n->cxf & CXF_ZERO) != 0; }

/* the bit-field a glvalue names, or 0 */
Field *bf_of(Node *n) { return cx_bitfield_of(n); }
Field *cx_bitfield_of(Node *n)
{
    for (;;) {
        if (!n) return 0;
        if (n->kind == N_member) return n->field && n->field->is_bitfield ? n->field : 0;
        if (n->kind == N_comma) n = n->b;
        else if (n->kind == N_assign || n->kind == N_preinc) n = n->a;
        else if (n->kind == N_ternary && (n->b->cat == CAT_PR || n->c->cat == CAT_PR)) return 0;
        else if (n->kind == N_ternary) { Field *f = cx_bitfield_of(n->b); return f ? f : cx_bitfield_of(n->c); }
        else if (n->kind == N_ident && n->cs && n->cs->kind == CS_BIND) n = n->cs->init;
        else return 0;
    }
}

/* ------------------------------------------------------------------ */
/* nodes for values and places */
Node *cx_lref(Node *p, int cat)
{
    Type *to = p->type->ptr_to;
    if (p->kind == N_addr && p->a->type && cx_same(p->a->type, to)) {
        if (p->a->cat == cat) return p->a;
        Node *c = cx_copy(p->a);
        c->cat = (uint8_t)cat;
        return c;
    }
    Node *n = cx_mk(N_deref, to, cat, cx_tok(p));
    n->a = p;
    return n;
}
Node *cx_addr_of(Node *n)
{
    if (n->kind == N_deref && cx_is_ptr(n->a->type) && cx_same(n->a->type->ptr_to, n->type)) return n->a;
    Node *a = cx_mk(N_addr, ptr_to(n->type), CAT_PR, cx_tok(n));
    a->a = n;
    return a;
}
Node *cx_materialize(Node *n)
{
    if (n->cat != CAT_PR) return n;
    Node *t = cx_mk(N_cxtemp, n->type, CAT_XV, cx_tok(n));
    t->a = n;
    return t;
}
Node *cx_xvalue(Node *n)
{
    if (n->cat == CAT_PR) return cx_materialize(n);
    if (n->cat == CAT_XV || n->type->kind == T_func) return n;
    Node *c = cx_copy(n);
    c->cat = CAT_XV;
    c->cxf |= CXF_PAREN;        /* no longer a name */
    return c;
}

/* n's type, for a message */
const char *type_of(Node *n)
{
    if (cx_is_ilist(n)) return "a braced list";
    if (NK(n) == N_cxover) return cx_fmt("the function '%s'", NSET(n)->v[0]->name);
    return cx_fmt("'%t'", n->type);
}
/* a floating point literal that the integer type u cannot hold: its value is no constant */
static int too_big(Node *a, Type *u)
{
    int k, ok = 1;
    uint64_t b;
    if (!cx_is_flt(a->type) || cx_is_flt(u) || u->is_bool || u->is_i128 || !fconst(a, &k, &b)) return 0;
    fp_to_int(k, b, (int)cc64_size(u), cc64_is_signed(u), &ok);
    return !ok;
}
/* a scalar conversion, folded when a is a literal; no check */
Node *cx_cast(Node *a, Type *t)
{
    Type *u = cx_setcv(t, 0);
    if (perr) return a;
    if (cx_same(a->type, u)) return a;
    if (a->kind == N_intlit) {
        if (a->type->kind == T_ptr || u->kind == T_ptr || u->cx == CX_MEMPTR || a->type->cx == CX_MEMPTR) {
            if (!cx_is_flt(a->type) && !cx_is_flt(u) && !cx_is_memfn(u) && !(u->is_i128 || a->type->is_i128)) {
                if (u->is_bool && a->type->cx == CX_MEMPTR) return cx_int((long long)a->val64 != -1, u, cx_tok(a));
                return cx_int(trunc_to((long long)a->val64, u), u, cx_tok(a));
            }
        } else if (!cx_is_memfn(u) && !a->type->is_i128 && !too_big(a, u)) return mkcast(a, u);
    }
    if (u->is_bool && cx_is_memptr(a->type)) {
        Node *c = cx_mk(N_binop, u, CAT_PR, cx_tok(a));
        c->op = OP_NE; c->a = a; c->b = cx_int(-1, a->type, cx_tok(a));
        return c;
    }
    if (cx_is_flt(u) && !cc64_is_flt(u)) { cx_err_at(a, "long double values need -mlong-double-64"); return a; }
    if ((cx_is_flt(u) && a->type->is_i128) || (u->is_i128 && cx_is_flt(a->type))) { cx_err_at(a, "conversions between __int128 and floating point are not supported"); return a; }
    Node *n = cx_mk(N_cast, u, CAT_PR, cx_tok(a));
    n->a = a;
    return n;
}

/* f<int> with nothing to choose by: the one function it means, when it is one */
Node *cx_only_fn(Node *n)
{
    CxSet *s = NSET(n), *o;
    if (!s->targs) return n;
    CxSym *f = cx_tmpl_only(s);
    if (!f) return n;
    o = (CxSet *)heap_alloc(sizeof(CxSet));
    *o = *s;
    o->v = 0; o->n = 0; o->cap = 0; o->targs = 0;
    cx_set_add(o, f);
    n = cx_copy(n);
    n->sval = (char *)(void *)o;
    return n;
}
/* [conv.lval], [conv.array], [conv.func]: the value.  Classes stay as they are. */
Node *cx_rvalue(Node *n)
{
    if (perr || !n) return n;
    if (NK(n) == N_cxover) {
        n = cx_only_fn(n);
        if (perr) return n;
        CxSet *s = NSET(n);
        CxSym *f = s->n == 1 ? cx_strip_using(s->v[0]) : 0;
        if (!f || f->kind != CS_FUNC) { cx_err_at(n, "the overloaded function '%s' without a type to choose by", s->n ? s->v[0]->name : "?"); return n; }
        if (f->fn->cls && !(f->fl & SF_STATIC)) {
            if (!n->op || !(n->cxf & CXF_QUAL)) { cx_err_at(n, "invalid use of the non-static member function '%y'", f); return n; }
            return cx_pick_overload(n, 0, cx_tok(n), 0) ? cx_apply(n, cx_memptr(f->fn->cls->type, f->type), 0, 0, cx_tok(n)) : n;
        }
        if (!cx_pick_overload(n, 0, cx_tok(n), 0)) return n;
        n = cx_fn_ref(f, cx_tok(n));
    }
    if (NK(n) == N_cxpmcall) { cx_err_at(n, "the member function of a member pointer can only be called"); return n; }
    if (cx_is_ilist(n)) { cx_err_at(n, "a braced list is no expression"); return n; }
    Type *t = n->type;
    if (t->kind == T_func) {
        Node *c = cx_mk(N_cast, ptr_to(t), CAT_PR, cx_tok(n));
        c->a = n;
        return c;
    }
    if (t->kind == T_array) {
        if (n->cat == CAT_PR) n = cx_materialize(n);
        Node *c = cx_mk(N_cast, ptr_to(t->elem), CAT_PR, cx_tok(n));
        c->a = n;
        return c;
    }
    if (n->cat == CAT_PR || cx_is_class(t) || t->kind == T_void) return n;
    if (NK(n) == N_cxtemp) return n->a->cat == CAT_PR ? n->a : cx_rvalue(n->a);
    if (cx_is_nullptr(t)) {
        /* its value is known; the operand is evaluated */
        Node *z = cx_int(0, ty_nullptr, cx_tok(n));
        if (!cx_has_effects(n)) return z;
        Node *c = cx_mk(N_comma, ty_nullptr, CAT_PR, cx_tok(n));
        c->a = n; c->b = z;
        return c;
    }
    if (n->kind == N_ident && n->cs && n->cs->kind == CS_VAR && !cx_uneval && (cx_cv(n->cs->type) & 3) == 1 && !cx_is_ref(n->cs->type)) {
        /* a constant: its value (no use of the object) */
        CxSym *v = n->cs;
        if (!(v->fl & SF_DEFINING) && v->init && (cx_is_arith(t) || cx_is_enum(t)) && !t->is_i128 && (!cx_is_flt(t) || (v->fl & SF_CONSTEXPR)) && cx_eval_var(v) && v->cval) {
            Node *c = cx_cval_node(v->cval, 0, cx_setcv(t, 0), cx_tok(n));
            if (c) return c;
        }
    }
    if (n->kind == N_comma) {
        Node *c = cx_copy(n);
        c->b = cx_rvalue(n->b);
        c->type = c->b->type; c->cat = CAT_PR;
        return c;
    }
    if (n->kind == N_ternary) {
        Node *c = cx_copy(n);
        c->b = cx_rvalue(n->b); c->c = cx_rvalue(n->c);
        c->type = c->b->type; c->cat = CAT_PR;
        return c;
    }
    Node *c = cx_copy(n);
    c->cat = CAT_PR;
    c->type = cx_setcv(t, 0);
    return c;
}

/* ------------------------------------------------------------------ */
/* base classes */
Node *cx_to_base(Node *n, CxClass *b, Token *t, int nocheck)
{
    int isp = cx_is_ptr(n->type) && n->cat == CAT_PR && !cx_is_class(n->type);
    if (!isp && n->cat == CAT_PR) n = cx_materialize(n);
    Type *ct = isp ? n->type->ptr_to : n->type;
    CxClass *d = cx_class_of(ct);
    if (perr || !d || d == b) return n;
    CxPath p;
    int k = cx_base_path(d, b, &p);
    if (k == 0) { cx_err(t, "'%y' is not a base of '%y'", b->sym, d->sym); return n; }
    if (k == 2) { cx_err(t, "'%y' is an ambiguous base of '%y'", b->sym, d->sym); return n; }
    if (!nocheck && !cx_base_ok(d, b)) { cx_err(t, "'%y' is an inaccessible base of '%y'", b->sym, d->sym); return n; }
    Type *bt = cx_setcv(b->type, cx_cv(ct));
    Node *r = cx_mk(N_cxbase, isp ? ptr_to(bt) : bt, isp ? CAT_PR : n->cat, t);
    r->a = n;
    r->ival = p.off;
    r->strct = p.vb ? p.vb->sd : 0;
    if (!isp || NK(n) == N_cxthis || n->kind == N_addr) r->cxf |= CXF_NOTNULL;
    return r;
}
/* the class glvalue n as its direct base number i, or (i < 0) as its virtual base b: the very one,
 * also when it has other bases of that class */
Node *cx_to_direct(Node *n, CxClass *b, int i, Token *t)
{
    CxClass *d = cx_class_of(n->type);
    int virt = i < 0 || d->bases[i].virt;
    Node *r = cx_mk(N_cxbase, cx_setcv(b->type, cx_cv(n->type)), n->cat, t);
    r->a = n;
    r->ival = virt ? 0 : d->bases[i].off;
    r->strct = virt ? b->sd : 0;
    r->cxf |= CXF_NOTNULL;
    return r;
}
Node *cx_to_derived(Node *n, CxClass *d, Token *t)
{
    int isp = cx_is_ptr(n->type);
    if (!isp && n->cat == CAT_PR) n = cx_materialize(n);
    Type *ct = isp ? n->type->ptr_to : n->type;
    CxClass *b = cx_class_of(ct);
    CxPath p;
    if (perr || !b || d == b) return n;
    int k = cx_base_path(d, b, &p);
    if (k != 1) { cx_err(t, k ? "'%y' is an ambiguous base of '%y'" : "'%y' is not a base of '%y'", b->sym, d->sym); return n; }
    if (!cx_base_ok(d, b)) { cx_err(t, "'%y' is an inaccessible base of '%y'", b->sym, d->sym); return n; }
    if (p.vb) { cx_err(t, "cannot convert from the virtual base '%y' to '%y' with static_cast", b->sym, d->sym); return n; }
    Type *dt = cx_setcv(d->type, cx_cv(ct));
    Node *r = cx_mk(N_cxbase, isp ? ptr_to(dt) : dt, isp ? CAT_PR : n->cat, t);
    r->op = 1;
    r->a = n;
    r->ival = p.off;
    if (!isp) r->cxf |= CXF_NOTNULL;
    return r;
}

/* ------------------------------------------------------------------ */
/* standard conversions */
/* [conv.qual]: from (a pointer) converts to to by adding cv; *q = something was added */
static int qual_conv(Type *from, Type *to, int *q)
{
    int all = 1;
    *q = 0;
    while ((cx_is_ptr(from) && cx_is_ptr(to)) ||
           (cx_is_memptr(from) && cx_is_memptr(to) && from->mcls->strct == to->mcls->strct)) {
        Type *f = from->ptr_to, *t = to->ptr_to;
        int cf = cx_cv(f), ct = cx_cv(t);
        if (cf & ~ct) return 0;
        if (cf != ct) { if (!all) return 0; *q = 1; }
        if (!(ct & 1)) all = 0;
        from = f; to = t;
        if (from->kind == T_array && to->kind == T_array) {
            if (from->arr_len != to->arr_len) return 0;
            from = from->elem; to = to->elem;
        }
    }
    return cx_same_uq(from, to);
}
/* function types equal but for a noexcept that to lacks */
static int noex_conv(Type *f, Type *t)
{
    return f->kind == T_func && t->kind == T_func && (f->fq & FQ_NOEXCEPT) && !(t->fq & FQ_NOEXCEPT) && cx_same(f->fret, t->fret) && cx_same_fn(f, t);
}
static int base_depth(CxClass *d, CxClass *b)
{
    if (d == b) return 0;
    int best = 1000;
    for (int i = 0; i < d->nbases; i++) {
        if (!cx_derives(d->bases[i].cls, b)) continue;
        int k = base_depth(d->bases[i].cls, b) + 1;
        if (k < best) best = k;
    }
    return best;
}
static int std_conv(Node *n, Type *f, Type *t, CxIcs *ic, int flags)
{
    int q;
    ic->kind = IC_STD;
    ic->rank = RK_CONV;
    ic->from = f; ic->to = t;
    if (cx_same_uq(f, t)) { ic->rank = RK_EXACT; ic->cvt = CK_NONE; return 1; }
    if (t->is_bool) {
        if (cx_is_arith(f) || (cx_is_enum(f) && !cx_is_scoped(f)) || cx_is_ptr(f) || cx_is_memptr(f) || cx_is_memfn(f)) { ic->cvt = CK_BOOL; return 1; }
        if (cx_is_nullptr(f) && (flags & CF_EXPLICIT)) { ic->cvt = CK_BOOL; return 1; }
        return 0;
    }
    if (cx_is_int(t)) {
        if (cx_is_int(f) || (cx_is_enum(f) && !cx_is_scoped(f))) {
            Field *bf = bf_of(n);
            if (cx_same_uq(cx_promoted(f), t) || (cx_is_enum(f) && (f->cs->val & 2) && cx_same_uq(cx_enum_under(f), t)) ||
                (bf && t == ty_int && bf->bit_width < 32)) { ic->rank = RK_PROMO; ic->cvt = CK_PROMO; ic->depth = cx_is_enum(f) && !cx_same_uq(cx_enum_under(f), t); return 1; }
            ic->cvt = CK_INT;
            return 1;
        }
        if (cx_is_flt(f)) { ic->cvt = CK_FLTINT; return 1; }
        return 0;
    }
    if (cx_is_flt(t)) {
        if (cx_is_flt(f)) {
            if (f->size == 4 && !t->is_ldbl && t->size == 8) { ic->rank = RK_PROMO; ic->cvt = CK_FPROMO; } else ic->cvt = CK_FLT;
            return 1;
        }
        if (cx_is_int(f) || (cx_is_enum(f) && !cx_is_scoped(f))) { ic->cvt = CK_FLTINT; return 1; }
        return 0;
    }
    if (cx_is_enum(t)) return 0;
    if (cx_is_nullptr(t)) { if (is_zero(n)) { ic->cvt = CK_NULL; return 1; } return 0; }
    if (cx_is_ptr(t)) {
        if (is_zero(n) || cx_is_nullptr(f)) { ic->cvt = CK_NULL; return 1; }
        if (!cx_is_ptr(f)) return 0;
        Type *fp = f->ptr_to, *tp = t->ptr_to;
        if (qual_conv(f, t, &q)) { ic->rank = RK_EXACT; ic->cvt = CK_NONE; ic->qual = (uint8_t)q; return 1; }
        if (noex_conv(fp, tp)) { ic->rank = RK_EXACT; ic->cvt = CK_NOEX; ic->qual = 1; return 1; }
        /* "abc" as a char *: C has it, C++ no longer; g++ warns and takes it, and so do many programs */
        if (n && n->kind == N_strlit && cx_cv(fp) == 1 && !cx_cv(tp) && cx_same_uq(fp, tp)) { ic->rank = RK_EXACT; ic->cvt = CK_STR; return 1; }
        if (tp->kind == T_void && fp->kind != T_func) {
            if (cx_cv(fp) & ~cx_cv(tp)) return 0;
            ic->cvt = CK_VOIDP; ic->qual = cx_cv(fp) != cx_cv(tp);
            return 1;
        }
        CxClass *d = cx_class_of(fp), *b = cx_class_of(tp);
        if (d && b && d != b && (cx_complete(fp), cx_derives(d, b))) {
            if (cx_cv(fp) & ~cx_cv(tp)) return 0;
            ic->cvt = CK_BASE; ic->qual = cx_cv(fp) != cx_cv(tp); ic->depth = base_depth(d, b);
            return 1;
        }
        return 0;
    }
    if (cx_is_memptr(t) || cx_is_memfn(t)) {
        if (is_zero(n) || cx_is_nullptr(f)) { ic->cvt = CK_NULL; return 1; }
        if (f->cx != t->cx) return 0;
        CxClass *fc = cx_class_of(f->mcls), *tc = cx_class_of(t->mcls);
        int same = fc == tc, ok, noex = 0;
        q = 0;
        if (cx_is_memptr(t)) {
            Type *a = ptr_to(f->ptr_to), *b = ptr_to(t->ptr_to);
            ok = qual_conv(a, b, &q);
        } else { ok = cx_same(f->ptr_to, t->ptr_to); if (!ok) ok = noex = noex_conv(f->ptr_to, t->ptr_to); }
        if (!ok) return 0;
        if (same) { ic->rank = RK_EXACT; ic->cvt = noex ? CK_NOEX : CK_NONE; ic->qual = (uint8_t)(q || noex); return 1; }
        if (fc && tc && (cx_complete(t->mcls), cx_derives(tc, fc))) { ic->cvt = CK_MEMPTR; ic->qual = (uint8_t)(q || noex); ic->depth = base_depth(tc, fc); return 1; }
        return 0;
    }
    return 0;
}

/* the type after [conv.array] / [conv.func], without cv */
static Type *lv_transform(Type *t, int *lvt)
{
    if (t->kind == T_array) { *lvt = 1; return ptr_to(t->elem); }
    if (t->kind == T_func) { *lvt = 1; return ptr_to(t); }
    return cx_setcv(t, 0);
}

/* "reference-related": the same class or a base of it */
/* the same but for const and volatile at any level ([conv.qual]) */
int cx_similar(Type *f, Type *t)
{
    for (;;) {
        if (cx_is_ptr(f) && cx_is_ptr(t)) { f = f->ptr_to; t = t->ptr_to; continue; }
        if (cx_is_memptr(f) && cx_is_memptr(t) && f->mcls->strct == t->mcls->strct) { f = f->ptr_to; t = t->ptr_to; continue; }
        if (f->kind == T_array && t->kind == T_array && f->arr_len == t->arr_len) { f = f->elem; t = t->elem; continue; }
        return cx_same_uq(f, t);
    }
}
int ref_related(Type *to, Type *from)
{
    if (cx_similar(to, from)) return 1;
    CxClass *b = cx_class_of(to), *d = cx_class_of(from);
    if (b && d && d != b) { cx_complete(from); return cx_derives(d, b); }
    if (to->kind == T_array && from->kind == T_array && cx_arr_of_unknown(to)) return cx_same_uq(to->elem, from->elem);
    return 0;
}
/* "reference-compatible": a reference to to binds to a glvalue of type from */
int cx_ref_binds(Type *to, Type *from)
{
    int q;
    if (ref_related(to, from)) {
        if (cx_cv(from) & ~cx_cv(to)) return 0;
        return cx_same_uq(to, from) || !(cx_is_ptr(to) || cx_is_memptr(to)) || qual_conv(ptr_to(from), ptr_to(to), &q);
    }
    return noex_conv(from, to);
}

/* ------------------------------------------------------------------ */
/* user-defined conversions */
CxIcs ics_none(void)
{
    CxIcs z;
    z.kind = 0; z.rank = 0; z.lvt = 0; z.cvt = 0; z.qual = 0; z.refb = 0; z.rval = 0; z.temp = 0; z.ambig = 0; z.list = 0;
    z.rank1 = 0; z.noqualref = 0; z.fcv = 0; z.depth = 0; z.from = 0; z.to = 0; z.conv = 0; z.mid = 0; z.bound = 0;
    return z;
}

static CxIcs list_ics(Node *l, Type *to, int flags);

int no_narrow;                   /* finding out what a braced list can be made into: narrowing is looked at later */

static CxIcs type_ics(Type *from, int cat, Type *to, int flags);

/* the implicit object parameter of f for the object obj */
CxIcs this_ics(CxSym *f, Node *obj)
{
    CxIcs ic = ics_none();
    CxClass *c = f->fn->cls, *d = cx_class_of(obj->type);
    int cv = ((f->type->fq & FQ_CONST) ? 1 : 0) | ((f->type->fq & FQ_VOLATILE) ? 2 : 0);
    if (!d || (d != c && !cx_derives(d, c))) return ic;
    if (cx_cv(obj->type) & ~cv) return ic;
    if ((f->type->fq & FQ_LREF) && obj->cat != CAT_LV && cv != 1) return ic;
    if ((f->type->fq & FQ_RREF) && obj->cat == CAT_LV) return ic;
    ic.kind = IC_STD;
    ic.rank = d == c ? RK_EXACT : RK_CONV;
    ic.cvt = d == c ? CK_NONE : CK_BASE;
    ic.depth = d == c ? 0 : base_depth(d, c);
    ic.refb = (f->type->fq & FQ_RREF) ? 2 : 1;
    ic.rval = obj->cat != CAT_LV;
    ic.noqualref = !(f->type->fq & (FQ_LREF | FQ_RREF));
    ic.from = cx_setcv(obj->type, 0);
    ic.to = cx_setcv(c->type, cv);
    return ic;
}

typedef struct { CxSym *f; CxIcs a, b; } UConv;
/* a better than b: < 0 */
static int uconv_cmp(UConv *x, UConv *y)
{
    int k = cx_ics_cmp(&x->a, &y->a);
    if (k) return k;
    if (x->f->fn->what == FN_CONV && y->f->fn->what == FN_CONV) {
        k = cx_ics_cmp(&x->b, &y->b);
        if (k) return k;
    }
    CxSym *fx = x->f, *fy = y->f;
    while (fx->fn->inherited) fx = fx->fn->inherited;
    while (fy->fn->inherited) fy = fy->fn->inherited;
    if (!fx->tmpl != !fy->tmpl) return fx->tmpl ? 1 : -1;
    if (fx->tmpl && fy->tmpl) return cx_tmpl_order(fx, fy);
    return 0;
}
static UConv *uconv_add(UConv *v, int *n, int *cap, UConv *c)
{
    if (*n == *cap) {
        UConv *w = (UConv *)heap_alloc((uint32_t)*cap * 4 * (uint32_t)sizeof(UConv));
        for (int i = 0; i < *n; i++) w[i] = v[i];
        v = w; *cap *= 4;
    }
    v[(*n)++] = *c;
    return v;
}
/* converting n to to (no reference) by a constructor of to's class or a conversion
 * function of n's class.  refto != 0: a reference binds directly to the result (a
 * conversion function giving a glvalue or class prvalue it can bind to) */
static CxIcs user_ics(Node *n, Type *to, int flags, Type *refto)
{
    CxIcs r = ics_none();
    UConv buf[8], *all = buf, c;
    int have = 0, cap = 8;
    CxClass *tc = refto ? 0 : cx_class_of(to), *fc = n->type ? cx_class_of(n->type) : 0;
    if (tc && !cx_complete(to)) tc = 0;
    if (fc && !cx_complete(n->type)) fc = 0;
    if (tc) {
        CxBind *b = cx_find_here(tc->scope, cx_n_ctor);
        for (CxSym *s = b ? b->sym : 0; s; s = s->next) {
            CxSym *f = cx_strip_using(s);
            if (f->kind == CS_TMPL) { f = cx_tmpl_candidate(f, 0, 0, n->next ? cx_copy(n) : n, flags | CF_NOUSER); if (!f) continue; }
            if (f->kind != CS_FUNC || ((f->fl & SF_EXPLICIT) && !(flags & CF_EXPLICIT))) continue;
            CxFunc *fn = f->fn;
            if (fn->nreq > 1 || (fn->nparams < 1 && !f->type->fvariadic)) continue;
            c.f = f;
            if (fn->nparams) c.a = cx_ics(n, fn->params->type, (flags & ~(CF_EXPLICIT | CF_CSTYLE)) | CF_NOUSER);
            else { c.a = ics_none(); c.a.kind = IC_ELLIPSIS; }
            if (!c.a.kind) continue;
            c.b = ics_none(); c.b.kind = IC_STD; c.b.from = c.b.to = to;
            all = uconv_add(all, &have, &cap, &c);
        }
    }
    /* a T & or const T & is bound to an lvalue first, and only without one to something else ([dcl.init.ref]) */
    int two = refto && refto->cx == CX_LREF;
    for (int pass = 1; fc && pass <= 1 + two && !(pass == 2 && have); pass++) {
        if (fc->lam) cx_lambda_conv(fc, to);
        for (int i = 0; i < fc->convs.n; i++) {
            CxSym *f = cx_strip_using(fc->convs.v[i]);
            if (f->kind == CS_TMPL) { f = cx_tmpl_conv(f, refto ? refto : to, n, flags); if (!f) continue; }
            if (f->kind != CS_FUNC || ((f->fl & SF_EXPLICIT) && !(flags & (CF_EXPLICIT | CF_XCONV)))) continue;
            c.f = f;
            c.a = this_ics(f, n);
            if (!c.a.kind) continue;
            if (cx_is_auto(f->type->fret)) { cx_need_body(f); if (perr) return r; }
            Type *ret = f->type->fret;
            int cat = !cx_is_ref(ret) ? CAT_PR : ret->cx == CX_LREF || ret->ptr_to->kind == T_func ? CAT_LV : CAT_XV;
            Type *rt = cx_noref(ret);
            if (two && (cat == CAT_LV) != (pass == 1)) continue;
            if (pass == 2 && (f->fl & SF_EXPLICIT) && !(flags & CF_XCONV)) continue;            /* const T &r(e): only those that give an lvalue */
            if ((flags & CF_GLV) && cat != (two ? CAT_LV : CAT_XV)) continue;
            if ((f->fl & SF_EXPLICIT) && !cx_same_uq(rt, cx_noref(refto ? refto : to))) {
                /* explicit: only when what it gives needs no more than a qualification conversion */
                int q;
                if (!(cx_is_ptr(rt) && cx_is_ptr(to) && qual_conv(rt, to, &q))) continue;
            }
            if (refto) {
                Type *x = refto->ptr_to;
                if (refto->cx == CX_LREF && !(cx_cv(x) == 1 || 0)) { if (cat != CAT_LV) continue; }
                if (refto->cx == CX_LREF && (cx_cv(x) & 1) && cat != CAT_LV && !(cx_is_class(rt) || cat == CAT_XV)) continue;
                if (refto->cx == CX_RREF && cat == CAT_LV && rt->kind != T_func) continue;
                if (refto->cx == CX_RREF && cat == CAT_PR && !cx_is_class(rt) && !cx_same_uq(x, rt)) continue;
                if (!cx_ref_binds(x, rt)) continue;
                c.b = ics_none();
                c.b.kind = IC_STD;
                c.b.rank = cx_same_uq(x, rt) ? RK_EXACT : RK_CONV;
                c.b.cvt = cx_same_uq(x, rt) || !cx_is_class(rt) ? CK_NONE : CK_BASE;
                if (c.b.cvt == CK_BASE) c.b.depth = base_depth(cx_class_of(rt), cx_class_of(x));
                c.b.refb = refto->cx == CX_LREF ? 1 : 2;
                c.b.rval = cat != CAT_LV;
                c.b.from = rt; c.b.to = x;
            } else {
                c.b = type_ics(rt, cat, to, (flags & CF_BOOLCTX) | CF_NOUSER);
                if (!c.b.kind) continue;
            }
            all = uconv_add(all, &have, &cap, &c);
        }
    }
    if (!have) return r;
    /* better than every other one, or it is ambiguous */
    int b = 0, amb = 0;
    for (int i = 1; i < have; i++) if (uconv_cmp(&all[i], &all[b]) < 0) b = i;
    for (int i = 0; i < have && !amb; i++) if (i != b && all[i].f != all[b].f && uconv_cmp(&all[b], &all[i]) >= 0) amb = 1;
    UConv best = all[b];
    r = best.b;
    r.kind = IC_USER;
    r.conv = best.f;
    r.rank1 = best.a.rank;
    r.mid = best.f->fn->what == FN_CONV ? best.f->type->fret : to;
    r.ambig = (uint8_t)amb;
    if (!r.to) r.to = to;
    return r;
}

/* from a value of a type (no expression at hand) */
static CxIcs type_ics(Type *from, int cat, Type *to, int flags)
{
    Node n = *cx_mk(N_deref, from, cat, 0);
    return cx_ics(&n, to, flags);
}

/* the name of a function that is not overloaded, wanted as something else than a function
 * pointer (`if (f)`): its value; 0 = no such name */
Node *only_fn(Node *n, Type *to)
{
    CxSet *s = NSET(n);
    CxSym *f = s->n == 1 ? cx_strip_using(s->v[0]) : 0;
    if (!f || f->kind != CS_FUNC || (cx_is_ptr(to) && to->ptr_to->kind == T_func) || cx_is_memfn(to)) return 0;
    if (f->fn->cls && !(f->fl & SF_STATIC) && !(n->op && (n->cxf & CXF_QUAL))) return 0;
    return cx_rvalue(n);
}
static CxIcs ref_ics(Node *n, Type *to, int flags)
{
    CxIcs ic = ics_none();
    Type *t1 = to->ptr_to, *t2 = n->type;
    int cat = n->cat, lref = to->cx == CX_LREF;
    if (NK(n) == N_cxover) {
        if (t1->kind != T_func) {
            if (!(lref && !(cx_cv(t1) & 1))) {
                ic = cx_ics(n, cx_setcv(t1, 0), flags);
                if (ic.kind) { ic.refb = lref ? 1 : 2; ic.rval = 1; ic.temp = 1; ic.to = t1; }
            }
            return ic;
        }
        CxSym *f = cx_pick_overload(n, to, 0, 1);
        if (!f) return ic;
        t2 = f->type; cat = CAT_LV;
    }
    int rel = ref_related(t1, t2), comp = cx_ref_binds(t1, t2), bf = bf_of(n) != 0;
    ic.from = cx_setcv(t2, 0); ic.to = t1; ic.fcv = (uint8_t)cx_cv(t2);
    ic.refb = lref ? 1 : 2;
    ic.rval = cat != CAT_LV;
    int direct = 0;
    if (comp) {
        if (lref && cat == CAT_LV && !bf) direct = 1;
        else if (lref && cat == CAT_LV && bf) { if ((cx_cv(t1) & 3) != 1) direct = 1; }         /* the best one, and then an error */
        else if (lref && (cx_cv(t1) & 3) != 1) direct = -1;
        else if (!lref && cat == CAT_LV && t1->kind != T_func) direct = -1;
        else if (cat == CAT_XV || cx_is_class(t2) || t2->kind == T_array || (t1->kind == T_func)) direct = !bf;
    } else if (rel && (cx_cv(t2) & ~cx_cv(t1))) return ic;                  /* it would drop const */
    if (direct < 0) return ic;
    if (direct) {
        ic.kind = IC_STD;
        if (cx_is_class(t1) && cx_class_of(t1) != cx_class_of(t2)) { ic.rank = RK_CONV; ic.cvt = CK_BASE; ic.depth = base_depth(cx_class_of(t2), cx_class_of(t1)); }
        else ic.cvt = !cx_same_uq(t1, t2) && t1->kind == T_func ? CK_NOEX : CK_NONE;
        if (cx_is_ptr(t1) && !cx_same_uq(t1, t2)) ic.qual = 1;
        return ic;
    }
    if (cx_is_class(t2) && !rel && !(flags & CF_NOUSER)) {
        CxIcs u = user_ics(n, t1, flags, to);
        if (u.kind) { u.refb = lref ? 1 : 2; u.to = t1; return u; }
    }
    if (lref && (cx_cv(t1) & 3) != 1) return ic;
    if (t1->kind == T_func || (t1->kind == T_array && t2->kind != T_array)) return ic;
    if (rel && !lref && cat == CAT_LV) return ic;
    /* a temporary of type t1, copy-initialized */
    CxIcs v = cx_ics(n, cx_setcv(t1, 0), flags & ~(CF_EXPLICIT | CF_XCONV));
    if (!v.kind) return ic;
    if (v.kind == IC_USER && !v.ambig && v.conv && v.conv->fn->what == FN_CONV) {
        /* what the conversion function gives is what the reference has to be bound to: no T && to an lvalue T, no const lost */
        Type *r = v.conv->type->fret, *rt = cx_noref(r);
        if (ref_related(t1, rt) && ((!lref && r->cx == CX_LREF) || ((cx_is_ref(r) || cx_is_class(rt)) && (cx_cv(rt) & ~cx_cv(t1))))) return ic;
    }
    v.refb = lref ? 1 : 2; v.rval = 1; v.temp = 1;
    v.to = t1;
    return v;
}

CxIcs cx_ics(Node *n, Type *to, int flags)
{
    CxIcs ic = ics_none();
    if (perr) return ic;
    if (NK(n) == N_cxover && cx_same_uq(to, ty_bool)) n = cx_only_fn(n);
    if (cx_is_ilist(n)) return list_ics(n, to, flags);
    if (NK(n) == N_cxpmcall) return ic;
    if (cx_is_ref(to)) return ref_ics(n, to, flags);
    Type *t = cx_setcv(to, 0), *f = n->type;
    int lvt = 0;
    if (t->kind == T_void) { if (cx_is_void(f)) { ic.kind = IC_STD; ic.from = ic.to = t; } return ic; }
    if (NK(n) == N_cxover) {
        Node *v = only_fn(n, t);
        if (v) return cx_ics(v, to, flags);
        CxSym *s = cx_pick_overload(n, t, 0, 1);
        if (!s) return ic;
        if (cx_is_memfn(t)) f = cx_memptr(s->fn->cls->type, s->type);
        else f = ptr_to(s->type);
        if (std_conv(0, f, t, &ic, flags)) { ic.lvt = 1; return ic; }
        return ics_none();
    }
    if (f->kind == T_void) return ic;
    CxClass *tc = cx_class_of(t), *fc = cx_class_of(f);
    if (tc) {
        if (fc && fc == tc) { ic.kind = IC_STD; ic.from = ic.to = t; return ic; }
        if (fc && (cx_complete(f), cx_derives(fc, tc))) {
            ic.kind = IC_STD; ic.rank = RK_CONV; ic.cvt = CK_BASE; ic.depth = base_depth(fc, tc);
            ic.from = cx_setcv(f, 0); ic.to = t; ic.fcv = (uint8_t)cx_cv(f);
            return ic;
        }
        return (flags & CF_NOUSER) ? ic : user_ics(n, t, flags, 0);
    }
    if (fc) return (flags & CF_NOUSER) ? ic : user_ics(n, t, flags, 0);
    if (t->kind == T_array || t->kind == T_func) return ic;
    f = lv_transform(f, &lvt);
    if (std_conv(n, f, t, &ic, flags)) { ic.lvt = (uint8_t)lvt; return ic; }
    return ics_none();
}
int cx_can_convert(Node *n, Type *to, int flags)
{
    CxIcs ic = cx_ics(n, to, flags);
    return ic.kind != 0 && !ic.ambig;
}

static CxIcs worst(CxIcs a, CxIcs b)
{
    if (!a.kind || !b.kind) return ics_none();
    return cx_ics_cmp(&a, &b) > 0 || (a.kind == b.kind && a.rank > b.rank) ? a : b;
}
/* {e} for a reference: bound to what a conversion function of e's gives when that is an lvalue (for a T &&: an xvalue) of the
 * type.  The standard always makes a temporary from the list; g++ does this, and then a member `const T &r' lives */
CxIcs list_ref_ics(Node *e, Type *to, int flags)
{
    CxClass *c = e->type && NK(e) != N_cxover ? cx_class_of(e->type) : 0;
    if (!c || (flags & CF_NOUSER) || !cx_complete(e->type) || !c->convs.n) return ics_none();
    CxIcs u = user_ics(e, to->ptr_to, flags | CF_GLV, to);
    if (u.kind) { u.refb = to->cx == CX_LREF ? 1 : 2; u.to = to->ptr_to; }
    return u;
}
static CxIcs list_ics(Node *l, Type *to, int flags)
{
    CxIcs ic = ics_none();
    Type *x = cx_noref(to);
    int ref = cx_is_ref(to);
    Node *e = l->ival == 1 ? l->params : 0;
    if (e && NK(e) == N_cxdesig) e = 0;
    if (e && cx_is_ilist(e)) e = 0;
    if (e && e->type && cx_is_class(x) && (cx_same_uq(e->type, x) || (cx_class_of(e->type) && cx_complete(e->type) && cx_derives(cx_class_of(e->type), cx_class_of(x))))) return cx_ics(e, to, flags);
    if (ref && e && e->type && NK(e) != N_cxover && ref_related(x, e->type)) return cx_ics(e, to, flags);
    if (ref && e) { CxIcs u = list_ref_ics(e, to, flags); if (u.kind) return u; }
    if (ref && to->cx == CX_LREF && (cx_cv(x) & 3) != 1) return ic;
    Type *t = cx_setcv(x, 0);
    if (t->kind == T_array) {
        if (e && e->kind == N_strlit && is_charlike(t->elem)) { ic.kind = IC_STD; }
        else {
            ic.kind = IC_STD;
            if (!cx_arr_of_unknown(t) && l->ival > t->arr_len) return ics_none();
            for (Node *k = l->params; k; k = k->next) { CxIcs v = cx_ics(k, t->elem, flags); if (!v.kind) return ics_none(); ic = worst(ic, v); }
        }
        ic.bound = cx_arr_of_unknown(t) ? l->ival : t->arr_len;
        ic.list = 1;
    } else if (cx_is_class(t)) {
        CxClass *c = cx_class_of(t);
        if (!cx_complete(t)) return ic;
        Type *el = cx_initlist_elem(t);
        if (el) {
            ic.kind = IC_STD;
            for (Node *k = l->params; k; k = k->next) { CxIcs v = cx_ics(k, el, flags); if (!v.kind) return ics_none(); ic = worst(ic, v); }
            ic.list = 2;
            ic.from = ic.to = t;
        } else if (c->is_agg) {
            /* can it be initialized so? */
            CxPos sv;
            cx_save(&sv);
            cx_trap++;
            cx_uneval++;
            no_narrow++;
            cx_list_init(t, l, 1, cx_tok(l));
            int ok = !perr;
            no_narrow--;
            cx_restore(&sv);
            if (!ok) return ic;
            ic.kind = IC_USER; ic.list = 1; ic.mid = ic.to = t;
        } else {
            if (flags & CF_NOUSER) return ic;
            int il = 0, amb = 0;
            CxSym *f = list_ctor(c, l, flags, &il, &amb, 0);
            if (!f && !amb) return ic;
            ic.kind = IC_USER; ic.list = 1; ic.conv = f; ic.mid = ic.to = t; ic.ambig = (uint8_t)amb;
        }
    } else {
        if (l->ival > 1 || (l->ival == 1 && !e)) return ic;
        if (l->ival == 0) { ic.kind = IC_STD; ic.from = ic.to = t; }
        else ic = cx_ics(e, t, flags);
        if (!ic.kind) return ic;
        ic.list = 1;
    }
    if (ref) { ic.refb = to->cx == CX_LREF ? 1 : 2; ic.rval = 1; ic.temp = 1; ic.to = x; }
    if (!ic.to) ic.to = x;
    return ic;
}

/* ------------------------------------------------------------------ */
/* [over.ics.rank]: < 0 = a is better, > 0 = b is better, 0 = neither */
static CxClass *base_target(CxIcs *a)
{
    Type *t = a->to;
    if (a->cvt == CK_BASE) return cx_is_ptr(t) ? cx_class_of(t->ptr_to) : cx_class_of(t);
    return 0;
}
/* s1's type is s2's with less cv (at some level): -1; more: 1; not comparable or the same: 0 */
static int less_cv(Type *a, Type *b)
{
    int r = 0;
    for (int first = 1;; first = 0) {
        int ca = first ? 0 : cx_cv(a), cb = first ? 0 : cx_cv(b);
        if (ca != cb) {
            int k = !(ca & ~cb) ? -1 : !(cb & ~ca) ? 1 : 2;
            if (k == 2 || (r && r != k)) return 0;
            r = k;
        }
        if ((cx_is_ptr(a) && cx_is_ptr(b)) || (cx_is_memptr(a) && cx_is_memptr(b))) { a = a->ptr_to; b = b->ptr_to; } else break;
    }
    return cx_same_uq(a, b) ? r : 0;
}
static int std_cmp(CxIcs *a, CxIcs *b)
{
    if (a->rank != b->rank) return a->rank < b->rank ? -1 : 1;
    if ((a->cvt == CK_STR) != (b->cvt == CK_STR)) return a->cvt == CK_STR ? 1 : -1;
    if ((a->cvt == CK_BOOL && a->from && !cx_is_arith(a->from) && !cx_is_enum(a->from)) != (b->cvt == CK_BOOL && b->from && !cx_is_arith(b->from) && !cx_is_enum(b->from)))
        return a->cvt == CK_BOOL && !cx_is_arith(a->from) && !cx_is_enum(a->from) ? 1 : -1;
    if (a->cvt == CK_PROMO && b->cvt == CK_PROMO && a->depth != b->depth && a->from && b->from && cx_same_uq(a->from, b->from)) return a->depth < b->depth ? -1 : 1;
    if (a->cvt == CK_VOIDP && b->cvt == CK_BASE) return 1;
    if (a->cvt == CK_BASE && b->cvt == CK_VOIDP) return -1;
    if (a->cvt == CK_VOIDP && b->cvt == CK_VOIDP && a->from && b->from) {        /* B * to void * is better than D * to void * */
        CxClass *x = cx_class_of(a->from->ptr_to), *y = cx_class_of(b->from->ptr_to);
        if (x && y && x != y) { if (cx_derives(y, x)) return -1; if (cx_derives(x, y)) return 1; }
    }
    if (a->cvt == CK_BASE && b->cvt == CK_BASE) {
        CxClass *x = base_target(a), *y = base_target(b);
        /* D by value and const B & : one is a conversion, the other a binding, and nothing in the standard ranks these;
         * g++ does so for an object that is not const */
        int mixed = !a->refb != !b->refb && a->to && b->to && cx_is_class(a->to) && cx_is_class(b->to) && (a->fcv | b->fcv);
        if (x && y && x != y && !mixed) { if (cx_derives(x, y)) return -1; if (cx_derives(y, x)) return 1; }
        if (x && x == y && a->from && b->from) {
            CxClass *fa = cx_class_of(cx_is_ptr(a->from) ? a->from->ptr_to : a->from), *fb = cx_class_of(cx_is_ptr(b->from) ? b->from->ptr_to : b->from);
            if (fa && fb && fa != fb) { if (cx_derives(fb, fa)) return -1; if (cx_derives(fa, fb)) return 1; }
        }
    }
    if (a->cvt == CK_MEMPTR && b->cvt == CK_MEMPTR) {
        CxClass *x = cx_class_of(a->to->mcls), *y = cx_class_of(b->to->mcls);
        if (x && y && x != y) { if (cx_derives(y, x)) return -1; if (cx_derives(x, y)) return 1; }
    }
    if (a->refb && b->refb) {
        if (!a->noqualref && !b->noqualref && a->refb != b->refb) {
            if (a->to && b->to && a->to->kind == T_func && b->to->kind == T_func) return a->refb == 1 ? -1 : 1;
            if (a->rval && b->rval) return a->refb == 2 ? -1 : 1;
        }
    }
    /* an identity is better than a qualification conversion; less cv is better */
    if (a->cvt == b->cvt && a->to && b->to) {
        int k = less_cv(a->to, b->to);
        int one = a->cvt != CK_NULL && a->from && b->from && cx_same_uq(a->from, b->from);     /* a null pointer to a const thing is one conversion, not two */
        if ((one || a->cvt == CK_NONE) && a->qual != b->qual) return a->qual ? 1 : -1;
        if (a->refb && b->refb) {
            /* the types referred to, the same but for top-level cv */
            int ca = cx_cv(a->to), cb = cx_cv(b->to);
            if (ca != cb && cx_same_uq(a->to, b->to)) { if (!(ca & ~cb)) return -1; if (!(cb & ~ca)) return 1; }
        }
        if (k && one) return k;
    }
    return 0;
}
/* `operator T &()' for one parameter and `operator T() const' for another that is a T &&, and the object is not const.  By the
 * standard neither is better; g++ looks at the better function only, and that gives no rvalue (`x = proxy' with both) */
static int lvalue_conv(CxIcs *a, CxIcs *b)
{
    CxSym *f = a->conv, *g = b->conv;
    if (a->refb == 2 || b->refb != 2 || !f || !g || f->fn->what != FN_CONV || g->fn->what != FN_CONV || f->fn->cls != g->fn->cls) return 0;
    int q = f->type->fq, r = g->type->fq, any = FQ_CONST | FQ_VOLATILE | FQ_LREF | FQ_RREF;
    return !(q & any) && (r & any) == FQ_CONST && f->type->fret->cx == CX_LREF && g->type->fret->cx != CX_LREF;
}
int cx_ics_cmp(CxIcs *a, CxIcs *b)
{
    if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
    if (a->list && b->list) {
        if (a->list == 2 && b->list != 2) return -1;
        if (b->list == 2 && a->list != 2) return 1;
        if (a->bound != b->bound && a->bound && b->bound) return a->bound < b->bound ? -1 : 1;
    }
    if (a->kind == IC_ELLIPSIS) return 0;
    if (a->kind == IC_USER) {
        if (a->ambig || b->ambig) return 0;
        if (lvalue_conv(a, b)) return -1;
        if (lvalue_conv(b, a)) return 1;
        if (a->conv != b->conv || (!a->conv && a->mid != b->mid && !(a->mid && b->mid && cx_same(a->mid, b->mid)))) return 0;
        return std_cmp(a, b);
    }
    return std_cmp(a, b);
}
