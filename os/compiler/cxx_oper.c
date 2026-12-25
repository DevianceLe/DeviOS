/* cxx_oper.c -- operators with an operand of class or enumeration type: [over.match.oper].
 *
 * All candidates go into one competition (cx_resolve_oper(), cxx_call.c):
 *   the functions the user wrote for the operator, members and others;
 *   from C++20 on the rewritten ones: a != b as !(a == b), a < b as (a <=> b) < 0, and both with the
 *   operands exchanged;
 *   the built-in operators ([over.built]) for what the operands can be converted to.
 * When a built-in operator wins, an operand of class type is replaced by what its conversion function gives,
 * and the caller goes on as for any scalar.
 *
 * Here are, too: calls of class objects (operator() and conversions to a function pointer), and the conversions
 * a switch, new[] and delete ask for ([conv]/5).
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

static CxClass *class_op(Node *n) { return n && n->type && !cx_is_ilist(n) && NK(n) != N_cxover ? cx_class_of(n->type) : 0; }
int cx_udt(Node *n) { return n && n->type && !cx_is_ilist(n) && NK(n) != N_cxover && (cx_is_class(n->type) || cx_is_enum(n->type)); }

/* ------------------------------------------------------------------ */
/* the user's functions */
/* the operands a and b (or one) of an operator token: the functions that could do it.
 * The members take a as their object. */
void cx_op_set(int tok, Node *a, Node *b, CxSet *s, int members_only)
{
    const char *name = cx_opname(tok);
    CxLook lk;
    s->v = 0; s->n = 0; s->cap = 0; s->adl = 0; s->targs = 0;
    CxClass *c = class_op(a);
    if (c && cx_complete(a->type) && cx_lookup_class(c, name, &lk, 0) && !cx_look_amb(&lk, name, cur())) {
        for (int i = 0; i < lk.set.n; i++) cx_set_add(s, lk.set.v[i]);
        if (!lk.set.n && lk.sym) cx_set_add(s, lk.sym);
    }
    if (members_only) return;
    /* the members of the class around are not looked at */
    CxScope *sv = cx_scope;
    while (cx_scope && cx_scope->kind != SC_NS && cx_scope->kind != SC_BLOCK && cx_scope->kind != SC_FUNC) cx_scope = cx_scope->up;
    int found = cx_lookup(name, &lk, 0);
    if (found && lk.cls) { cx_scope = cx_ns_of(cx_scope); found = cx_lookup(name, &lk, 0); }
    cx_scope = sv;
    if (found) {
        for (int i = 0; i < lk.set.n; i++) cx_set_add(s, lk.set.v[i]);
        if (!lk.set.n && lk.sym) cx_set_add(s, lk.sym);
    }
    Node x, y;
    x = *a; x.next = 0;
    if (b) { y = *b; y.next = 0; x.next = &y; }
    cx_adl(name, &x, s);
}
/* f is an operator==: is there an operator!= with the same parameters beside it?  Then == is not used for !=, and
 * not with its operands exchanged ([over.match.oper]/4) */
static int has_ne(CxSym *f)
{
    if (f->kind != CS_FUNC || !f->scope) return 0;
    CxBind *b = cx_find_here(f->scope, cx_opname(TOK_NE));
    for (CxSym *g = b ? b->sym : 0; g; g = g->next) {
        CxSym *h = cx_strip_using(g);
        if (h->kind == CS_FUNC && cx_same_fn(h->type, f->type)) return 1;
    }
    return 0;
}
static void eq_targets(CxSet *s)
{
    int n = 0;
    for (int i = 0; i < s->n; i++) if (!has_ne(cx_strip_using(s->v[i]))) s->v[n++] = s->v[i];
    s->n = n;
}

/* ------------------------------------------------------------------ */
/* the built-in operators */
typedef struct { Type *v[64]; int n; } Tys;
static void ty_add(Tys *l, Type *t)
{
    for (int i = 0; i < l->n; i++) if (cx_same(l->v[i], t)) return;
    if (l->n < 64) l->v[l->n++] = t;
}
static int is_num(Type *t) { return !cx_is_nullptr(t) && !cx_is_memptr(t) && (cx_is_arith(t) || (cx_is_enum(t) && !cx_is_scoped(t))); }
static int is_ptrish(Type *t) { return cx_is_ptr(t) || cx_is_nullptr(t) || cx_is_memptr(t) || cx_is_memfn(t); }
static Type *decayed(Type *t)
{
    t = cx_noref(t);
    return t->kind == T_array ? ptr_to(t->elem) : t->kind == T_func ? ptr_to(t) : cx_setcv(t, 0);
}
/* what the operand n can be: the arithmetic types after the promotions into ar, enumerations and pointers of all
 * kinds into sc.  Like g++ this looks only at the types the conversion functions give, not at all those the second
 * conversion could make of them: some operators the standard calls ambiguous are taken so, none gets another meaning */
static void operand(Node *n, Tys *ar, Tys *sc)
{
    CxClass *c = class_op(n);
    ar->n = 0; sc->n = 0;
    if (!n || cx_is_ilist(n)) return;
    if (!c) {
        if (NK(n) == N_cxover) {
            CxSet *s = NSET(n);
            CxSym *f = s->n == 1 ? cx_strip_using(s->v[0]) : 0;
            if (f && f->kind == CS_FUNC && !(f->fn->cls && !(f->fl & SF_STATIC))) ty_add(sc, ptr_to(f->type));
            return;
        }
        Type *t = decayed(n->type);
        if (is_num(t)) { Field *bf = cx_bitfield_of(n); ty_add(ar, bf && !cx_is_enum(t) && cc64_size(t) <= 4 && (bf->bit_width < 32 || !cx_unsigned(t)) ? ty_int : cx_promoted(t)); }
        if (cx_is_enum(t) || is_ptrish(t)) ty_add(sc, t);
        return;
    }
    if (!cx_complete(n->type)) return;
    int any = 0;
    for (int i = 0; i < c->convs.n; i++) {
        CxSym *f = cx_strip_using(c->convs.v[i]);
        if (f->kind == CS_TMPL) { any = 1; continue; }
        if (f->kind != CS_FUNC) continue;               /* the type of an explicit one counts, too: so it is in g++ */
        if (cx_is_auto(f->type->fret)) { cx_need_body(f); if (perr) return; }
        Type *t = decayed(f->type->fret);
        if (is_num(t)) ty_add(ar, cx_promoted(t));
        if (cx_is_enum(t) || is_ptrish(t)) ty_add(sc, t);
    }
    if (any) {
        ty_add(ar, ty_int); ty_add(ar, ty_uint); ty_add(ar, ty_long); ty_add(ar, ty_ulong); ty_add(ar, ty_llong); ty_add(ar, ty_ullong);
        ty_add(ar, ty_float); ty_add(ar, ty_double); ty_add(ar, ty_ldouble);
    }
}
typedef struct { Type *(*v)[2]; int n, cap; } Bis;
static void bi_add(Bis *l, Type *x, Type *y)
{
    for (int i = 0; i < l->n; i++) if (cx_same(l->v[i][0], x) && (!y || cx_same(l->v[i][1], y))) return;
    if (l->n == l->cap) {
        int k = l->cap ? l->cap * 2 : 96;
        Type *(*v)[2] = (Type *(*)[2])heap_alloc((uint32_t)k * 2 * (uint32_t)sizeof(Type *));
        for (int i = 0; i < l->n; i++) { v[i][0] = l->v[i][0]; v[i][1] = l->v[i][1]; }
        l->v = v; l->cap = k;
    }
    l->v[l->n][0] = x; l->v[l->n][1] = y;
    l->n++;
}
static int obj_ptr(Type *t) { return cx_is_ptr(t) && !cx_is_nullptr(t) && t->ptr_to->kind != T_void && t->ptr_to->kind != T_func; }
static void pairs(Bis *l, Tys *x, Tys *y, int integral)
{
    for (int i = 0; i < x->n; i++) for (int j = 0; j < y->n; j++)
        if (!integral || (!cx_is_flt(x->v[i]) && !cx_is_flt(y->v[j]))) bi_add(l, x->v[i], y->v[j]);
}
/* two of one enumeration, or pointers: both of the type they have in common.  With a null pointer constant or a nullptr_t
 * on one side both have the type of the other.  (The standard has T op(T, T) for every pointer type T; like g++ this looks
 * only at the one the built-in operator will use) */
static void same_pairs(Bis *l, Tys *x, Tys *y, int tok)
{
    int eq = tok == TOK_EQ || tok == TOK_NE, cond = tok == TOK_QUESTION, sub = tok == TOK_MINUS;
    for (int i = 0; i < x->n; i++) for (int j = 0; j < y->n; j++) {
        Type *p = x->v[i], *q = y->v[j], *c;
        if (cx_is_enum(p) || cx_is_enum(q)) { if (!sub && cx_same(p, q) && !(cond && !cx_is_scoped(p))) bi_add(l, p, q); continue; }
        if (cx_is_nullptr(p) || cx_is_nullptr(q)) { if (sub) continue; c = cx_is_nullptr(p) ? q : p; }
        else c = cx_same(p, q) ? p : cx_composite(p, q);
        if (c && (eq || cond || (sub ? obj_ptr(c) : cx_is_ptr(c) && !cx_is_nullptr(c)))) bi_add(l, c, c);
    }
    if (sub || (x->n && y->n)) return;
    for (int k = 0; k < 2; k++, x = y) for (int i = 0; i < x->n; i++) {
        Type *p = x->v[i];
        if (!cx_is_enum(p) && (eq || cond || (cx_is_ptr(p) && !cx_is_nullptr(p)))) bi_add(l, p, p);
    }
}
/* a conversion function that gives a T & to change, T a number or an object pointer: the type T & */
static Type *gives_lref(CxSym *s)
{
    CxSym *f = cx_strip_using(s);
    Type *r = f->kind == CS_FUNC && !(f->fl & SF_EXPLICIT) ? f->type->fret : 0;
    if (!r || r->cx != CX_LREF || (cx_cv(r->ptr_to) & 1)) return 0;
    return obj_ptr(r->ptr_to) || (cx_is_arith(r->ptr_to) && !cx_is_enum(r->ptr_to)) ? r : 0;
}
static int some_int(Tys *x);
/* the right operands of L &op= for the left type r = L & */
static void op_assign(int tok, Type *r, Tys *y, Bis *l)
{
    Type *t = r->ptr_to;
    int integral = tok == TOK_PCTASSIGN || tok == TOK_AMPASSIGN || tok == TOK_ORASSIGN || tok == TOK_XORASSIGN || tok == TOK_SHLASSIGN || tok == TOK_SHRASSIGN;
    if (obj_ptr(t)) { if ((tok == TOK_PLUSASSIGN || tok == TOK_MINUSASSIGN) && some_int(y)) bi_add(l, r, ty_long); return; }
    if (!is_num(t) || (integral && cx_is_flt(t))) return;
    for (int i = 0; i < y->n; i++) if (!integral || !cx_is_flt(y->v[i])) bi_add(l, r, y->v[i]);
}
/* a pointer goes with an operand that can be an integer; one that is only a float is none (g++; the standard would convert it) */
static int some_int(Tys *x)
{
    for (int i = 0; i < x->n; i++) if (!cx_is_flt(x->v[i])) return 1;
    return 0;
}
static void built_in(int tok, Node *a, Node *b, Bis *l)
{
    Tys x, y, p, q;
    if (tok == TOK_BANG) { bi_add(l, ty_bool, 0); return; }
    if (tok == TOK_LAND || tok == TOK_LOR) { bi_add(l, ty_bool, ty_bool); return; }
    if (tok == TOK_COMMA || tok == TOK_ARROW || tok == TOK_ASSIGN || (tok == TOK_AMP && !b)) return;
    CxClass *ac = class_op(a);
    if (tok == TOK_INC || tok == TOK_DEC) {
        for (int i = 0; ac && i < ac->convs.n; i++) { Type *r = gives_lref(ac->convs.v[i]); if (r && !r->ptr_to->is_bool) bi_add(l, r, 0); }
        return;
    }
    operand(a, &x, &p);
    operand(b, &y, &q);
    if (perr) return;
    if (!b) {
        for (int i = 0; i < x.n; i++) if (tok != TOK_STAR && (tok != TOK_TILDE || !cx_is_flt(x.v[i]))) bi_add(l, x.v[i], 0);
        for (int i = 0; i < p.n; i++)
            if (cx_is_ptr(p.v[i]) && !cx_is_nullptr(p.v[i]) && (tok == TOK_PLUS || (tok == TOK_STAR && p.v[i]->ptr_to->kind != T_void))) bi_add(l, p.v[i], 0);
        return;
    }
    switch (tok) {
    case TOK_STAR: case TOK_SLASH: pairs(l, &x, &y, 0); return;
    case TOK_PCT: case TOK_AMP: case TOK_OR: case TOK_XOR: case TOK_SHL: case TOK_SHR: pairs(l, &x, &y, 1); return;
    case TOK_PLUS: case TOK_MINUS: case TOK_LBRACK:
        if (tok != TOK_LBRACK) pairs(l, &x, &y, 0);
        for (int i = 0; i < p.n && some_int(&y); i++) if (obj_ptr(p.v[i])) bi_add(l, p.v[i], ty_long);
        for (int i = 0; i < q.n && tok != TOK_MINUS && some_int(&x); i++) if (obj_ptr(q.v[i])) bi_add(l, ty_long, q.v[i]);
        if (tok == TOK_MINUS) same_pairs(l, &p, &q, tok);
        return;
    case TOK_EQ: case TOK_NE: case TOK_LT: case TOK_GT: case TOK_LE: case TOK_GE: case TOK_SPACESHIP: case TOK_QUESTION:
        pairs(l, &x, &y, 0);
        same_pairs(l, &p, &q, tok);
        return;
    case TOK_ARROWSTAR:
        for (int i = 0; i < p.n; i++) for (int j = 0; j < q.n; j++) {
            CxClass *c = obj_ptr(p.v[i]) ? cx_class_of(p.v[i]->ptr_to) : 0, *d = cx_is_memptr(q.v[j]) || cx_is_memfn(q.v[j]) ? cx_class_of(q.v[j]->mcls) : 0;
            if (c && d && (c == d || (cx_complete(p.v[i]->ptr_to), cx_derives(c, d)))) bi_add(l, p.v[i], q.v[j]);
        }
        return;
    default: break;
    }
    /* L &op=(L &, R) */
    if (ac) for (int i = 0; i < ac->convs.n; i++) { Type *r = gives_lref(ac->convs.v[i]); if (r) op_assign(tok, r, &y, l); }
    else if (a->type && a->cat == CAT_LV && !cx_is_enum(a->type)) op_assign(tok, cx_ref(a->type, 0), &y, l);
}

/* ------------------------------------------------------------------ */
static Node *op_call(CxSym *f, CxIcs *ics, Node *a, Node *b, int cxf, Token *t)
{
    Node *y = b ? cx_copy(b) : 0;
    if (f->fn->cls && !(f->fl & SF_STATIC)) {
        cx_check_access(f, cx_class_of(a->type), a->type, t);
        return cx_call_fn(f, a, y, ics ? ics + 1 : 0, cxf, t);
    }
    Node *x = cx_copy(a);
    x->next = y;
    return cx_call_fn(f, 0, x, ics, cxf, t);
}
/* the operand n of a built-in operator: what its conversion function gives */
static Node *converted(Node *n, CxIcs *ic, Type *to, Token *t)
{
    if (!class_op(n) || perr) return n;
    if (ic->ambig || !ic->conv) { cx_err(t, "the conversion of '%t' to a built-in type is ambiguous", n->type); return n; }
    (void)to;
    return cx_call_fn(ic->conv, n->cat == CAT_PR ? cx_materialize(n) : n, 0, 0, 0, t);
}
Node *cx_oper(int tok, Node **pa, Node **pb, int cxf, Token *t)
{
    Node *a = *pa, *b = pb ? *pb : 0;
    CxSet s[3];
    Bis bi;
    CxOpSel r;
    if (perr || (!cx_udt(a) && !cx_udt(b))) return 0;
    int cls = class_op(a) != 0 || class_op(b) != 0;
    int mo = tok == TOK_ASSIGN || tok == TOK_LBRACK || tok == TOK_LPAR || tok == TOK_ARROW;
    int cmp = tok == TOK_LT || tok == TOK_GT || tok == TOK_LE || tok == TOK_GE, eq = tok == TOK_EQ || tok == TOK_NE;
    for (int i = 0; i < 3; i++) { s[i].v = 0; s[i].n = 0; s[i].cap = 0; s[i].adl = 0; s[i].targs = 0; }
    if (tok != TOK_QUESTION) cx_op_set(tok, a, b, &s[0], mo);
    if (cc_cxx >= 20 && b && (eq || cmp || tok == TOK_SPACESHIP)) {
        if (tok == TOK_NE || cmp) cx_op_set(eq ? TOK_EQ : TOK_SPACESHIP, a, b, &s[1], 0);
        cx_op_set(eq ? TOK_EQ : TOK_SPACESHIP, b, a, &s[2], 0);
        if (eq) { eq_targets(&s[1]); eq_targets(&s[2]); }
    }
    if (perr || (!cls && !s[0].n && !s[1].n && !s[2].n)) return 0;
    bi.v = 0; bi.n = 0; bi.cap = 0;
    built_in(tok, a, b, &bi);
    if (perr) return 0;
    int k = cx_resolve_oper(s, bi.v, bi.n, a, b, &r, t, tok == TOK_QUESTION ? "?:" : cx_opname(tok));
    if (k <= 0) return 0;
    if (!r.f) {
        /* the built-in one; && || ! convert to bool by themselves */
        if (tok == TOK_BANG || tok == TOK_LAND || tok == TOK_LOR) return 0;
        *pa = converted(a, &r.ics[0], r.bi[0], t);
        if (b) *pb = converted(b, &r.ics[1], r.bi[1], t);
        return 0;
    }
    if (!r.rew) return op_call(r.f, r.ics, a, b, cxf, t);
    Node *n = r.rew == 2 ? op_call(r.f, r.ics, b, a, 0, t) : op_call(r.f, r.ics, a, b, 0, t);
    if (perr) return n;
    if (eq) {
        if (!n->type->is_bool) { cx_err(t, "'%y' gives no 'bool': '%s' cannot be made from it", r.f, cx_opname(tok)); return n; }
        return tok == TOK_NE ? cx_unop(TOK_BANG, n, t, 0) : n;
    }
    Node *z = cx_zero(t);
    z->cxf |= CXF_ZERO;
    int op = tok == TOK_LT ? OP_LT : tok == TOK_GT ? OP_GT : tok == TOK_LE ? OP_LE : tok == TOK_GE ? OP_GE : OP_CMP3;
    return r.rew == 2 ? cx_binop(op, z, n, t) : cx_binop(op, n, z, t);          /* 0 < (b <=> a) */
}

/* ------------------------------------------------------------------ */
/* f(args) for an object f of class type: its operator(), and the functions its conversion functions give
 * pointers to ([over.call.object]) */
Node *cx_call_object(Node *f, Node *args, Token *t)
{
    CxClass *c = cx_class_of(f->type);
    CxLook lk;
    CxSet s;
    if (!cx_need_complete(f->type, t)) return cx_zero(t);
    int have = cx_lookup_class(c, cx_opname(TOK_LPAR), &lk, 0), nsur = 0;
    s.v = 0; s.n = 0; s.cap = 0; s.adl = 0; s.targs = 0;
    for (int i = 0; i < c->convs.n; i++) {
        CxSym *g = cx_strip_using(c->convs.v[i]);
        Type *r = g->kind == CS_FUNC && !(g->fl & SF_EXPLICIT) ? decayed(g->type->fret) : 0;
        if (!r || !cx_is_ptr(r) || r->ptr_to->kind != T_func) continue;
        /* a stand-in: R call(pointer, P1, P2, ...) */
        CxSym *h = cx_new_func(cx_opname(TOK_LPAR), r->ptr_to, cx_global, t, FN_PLAIN);
        CxParam *p = (CxParam *)zalloc(sizeof(CxParam)), *tail = p;
        p->type = r; p->tok = t;
        h->fn->params = p;
        h->fn->nparams = 1;
        for (Node *q = r->ptr_to->fparams; q; q = q->next) {
            CxParam *w = (CxParam *)zalloc(sizeof(CxParam));
            w->type = q->type; w->tok = t;
            tail->next = w; tail = w;
            h->fn->nparams++;
        }
        h->fn->nreq = h->fn->nparams;
        h->under = g;
        cx_set_add(&s, h);
        nsur++;
    }
    if (!nsur && have) return cx_call_member(f, cx_opname(TOK_LPAR), args, t);
    if (!nsur) { cx_err(t, "an object of type '%t' cannot be called", f->type); return cx_zero(t); }
    if (have) {
        for (int i = 0; i < lk.set.n; i++) cx_set_add(&s, lk.set.v[i]);
        if (!lk.set.n && lk.sym) cx_set_add(&s, lk.sym);
    }
    Node *x = cx_copy(f);
    x->next = args;
    CxSym *g = cx_resolve(&s, 0, x, CF_OPER, 0, t, "operator()");
    if (!g || perr) return cx_zero(t);
    if (!g->under) return cx_call_member(f, cx_opname(TOK_LPAR), args, t);
    Node *p = cx_rvalue(cx_call_fn(g->under, f->cat == CAT_PR ? cx_materialize(f) : f, 0, 0, 0, t));
    return perr ? cx_zero(t) : cx_call(p, args, t);
}

/* ------------------------------------------------------------------ */
/* [conv]/5: an object of class type where the language wants an integer or enumeration (what = 1) or a pointer to an
 * object (2): the one type its conversion functions offer for it.  0 = none (nothing is said) */
Node *cx_ctx_conv(Node *n, int what, Token *t)
{
    CxClass *c = class_op(n);
    Type *to = 0;
    if (!c || perr) return n;
    if (!cx_need_complete(n->type, t)) return n;
    for (int i = 0; i < c->convs.n; i++) {
        CxSym *f = cx_strip_using(c->convs.v[i]);
        if (f->kind != CS_FUNC || (f->fl & SF_EXPLICIT)) continue;
        if (cx_is_auto(f->type->fret)) { cx_need_body(f); if (perr) return n; }
        Type *r = cx_bare(f->type->fret);
        if (what == 1 ? cx_is_memptr(r) || cx_is_nullptr(r) || (!cx_is_int(r) && !cx_is_enum(r)) : !cx_is_ptr(r) || cx_is_nullptr(r) || r->ptr_to->kind == T_func) continue;
        if (to && !cx_same(to, r)) { cx_err(t, "the conversion of '%t' is ambiguous here: '%t' or '%t'", n->type, to, r); return n; }
        to = r;
    }
    return to ? cx_convert(n, to, 0, t) : 0;
}
