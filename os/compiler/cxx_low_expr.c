/* cxx_low_expr.c -- the lowering of expressions (cxx_lower.c): names, values, arguments and calls, objects built
 * in their places, new and delete. */
#include "cxx_lower.h"

/* ------------------------------------------------------------------ */
/* names */
static CcSym *mapped(CcSym *s)          /* a local made at parse time: one of its own in every function */
{
    for (SymMap *m = L.map; m; m = m->next) if (m->from == s) return m->to;
    SymMap *m = (SymMap *)zalloc(sizeof(SymMap));
    m->from = s;
    m->to = tmp(s->type);
    m->next = L.map;
    L.map = m;
    return m->to;
}
static Node *name(Node *n)
{
    CxSym *v = n->cs;
    if (!v) {
        if (n->cxf2 == 2) return rd(cx_raw_fn(n->name, n->type));
        if (!n->sym) { cx_err_at(n, "internal error: a name without a symbol"); return rd(tmp(ty_int)); }
        return rd(n->sym->kind == SK_LOCAL ? mapped(n->sym) : n->sym);
    }
    if (v->kind == CS_FUNC) return rd(cx_low_fn(v, NEED_FN));
    if (v->kind != CS_VAR) { cx_err_at(n, "internal error: '%s' has no place in memory", v->name ? v->name : "?"); return rd(tmp(ty_int)); }
    CcSym *s = v->low;
    if (cx_automatic(v)) {
        if (!s) { cx_err_at(n, "internal error: the variable '%s' has no place in this function", v->name ? v->name : "?"); return rd(tmp(ty_int)); }
        if (v->ind) return dr(pt(rd(s), ptr_to(n->type)), cx_addcv(n->type, cx_cv(v->type) & 2));
    } else {
        if (cx_tls_wrapped(v)) {
            /* a thread's own object that may still have to be made: a function gives its address */
            return dr(rcall(cx_low_tlswrap(v), ptr_to(n->type), 0), cx_addcv(n->type, cx_cv(cx_noref(v->type)) & 2));
        }
        cx_need_var(v);
        s = cx_low_var(v);
    }
    if (cx_is_ref(v->type)) return dr(rd(s), cx_addcv(n->type, cx_cv(v->type->ptr_to) & 2));
    return rd(s);
}

/* a class glvalue or pointer as one of its bases, or back: p = the address */
static Node *base_adr(Node *n, Node *p, Type *t, Node **pre)
{
    long long o = n->op ? -(long long)n->ival : (long long)n->ival;
    if (n->strct) {
        /* the offset of a virtual base stands in the virtual table */
        CxClass *c = cx_class_of(cx_is_class(n->a->type) ? n->a->type : n->a->type->ptr_to);
        Type *cp = cptr();
        p = hold(pre, p);
        Node *vo_ = dr(off(dr(pt(dup(p), ptr_to(cp)), cp), cx_vbase_slot(c, n->strct->cls), ptr_to(ty_long)), ty_long);
        p = bin(OP_ADD, pt(p, cp), vo_, cp);
    }
    return off(p, o, t);
}
/* a temporary object */
static Node *temp_obj(Node *n, Node **pre)
{
    Type *t = plain(n->a->type);
    CcSym *s;
    if ((n->cxf & CXF_EXTEND) && L.stat) {
        s = cx_low_reftemp(L.stat, t);
        *pre = cm(*pre, build(n->a, at_sym(s)));
        *pre = cm(*pre, cx_atexit(s, t, (L.stat->fl & SF_THREAD) != 0));
        return rd(s);
    }
    s = local("__tmp", t, 0);
    *pre = cm(*pre, build(n->a, at_sym(s)));
    owned(at_sym(s), t, pre, (n->cxf & CXF_EXTEND) != 0);
    return rd(s);
}

int cx_call_ref(Node *n)           /* a call whose result is a reference (n may be its value, loaded) */
{
    Type *f = n->a ? n->a->type : 0;
    if (f && f->kind == T_ptr) f = f->ptr_to;
    return f && f->kind == T_func && cx_is_ref(f->fret);
}

static Node *lasg(Node *n, Node **again);
static Node *lincdec(Node *n, Node **again);
static Node *lcall(Node *n, CxPlace *to_);

Node *glv(Node *n, Node **pre)
{
    Node *sv = L.at, *r = 0;
    if (n->line) L.at = n;
    switch (NK(n)) {
    case N_ident: r = name(n); break;
    case N_strlit: r = nn(N_strlit, n->type); r->ival = n->ival; r->sval = n->sval; r->slen = n->slen; break;
    case N_member: {
        Node *o = glv(n->a, pre);
        int v = (cx_cv(n->a->type) | cx_cv(n->type)) & 2;
        r = nn(N_member, 0);
        r->a = o;
        r->field = n->field;
        r->name = n->field->name;
        if (n->cs && n->cs->type) v |= cx_is_ref(n->cs->type) ? 0 : cx_cv(n->cs->type) & 2;
        if (n->cs && cx_is_ref(n->cs->type)) { r->type = n->cs->type; r = dr(r, cx_addcv(n->type, cx_cv(n->cs->type->ptr_to) & 2)); }
        else if (n->field->is_bitfield) r->type = v ? qualify(lty(bitfield_type(n->field)), 0, 1) : lty(bitfield_type(n->field));
        else r->type = lty(cx_addcv(n->type, v));
        break;
    }
    case N_deref: {
        Node *p = val(n->a);
        while (p->kind == N_comma) { *pre = cm(*pre, p->a); p = p->b; }
        r = dr(p, cx_addcv(n->type, n->a->type->kind == T_ptr ? cx_cv(n->a->type->ptr_to) & 2 : 0));
        break;
    }
    case N_cxtemp: r = temp_obj(n, pre); break;
    case N_cxtypeid: r = ltypeid(n, pre); break;
    case N_cxdyncast: r = dr(ldyncast(n, pre), n->type); break;
    case N_cxthrow: *pre = cm(*pre, lthrow(n)); r = dr(lit(0, cptr()), ty_char); break;
    case N_assign: *pre = cm(*pre, lasg(n, &r)); break;
    case N_preinc: *pre = cm(*pre, lincdec(n, &r)); break;
    case N_comma: *pre = cm(*pre, eff(n->a)); r = glv(n->b, pre); break;
    case N_ternary: {
        Type *t = ptr_to(n->type);
        Node *c = val(n->a), *p1 = 0, *p2 = 0;
        L.cond++;
        Node *a = ad(glv(n->b, &p1), t), *b = ad(glv(n->c, &p2), t);
        L.cond--;
        r = dr(tern(c, cm(p1, a), cm(p2, b), t), n->type);
        break;
    }
    case N_cxbase: {
        Node *o = glv(n->a, pre);
        r = dr(base_adr(n, ad(o, ptr_to(n->a->type)), ptr_to(n->type), pre), n->type);
        break;
    }
    case N_call: {
        Node *c = lcall(n, 0);
        if (!cx_call_ref(n)) {
            /* a class value without a temporary around it */
            while (c->kind == N_comma) { *pre = cm(*pre, c->a); c = c->b; }
            r = c;
        } else r = dr(c, n->type);
        break;
    }
    default:
        if (n->type->kind == T_struct || n->type->kind == T_array) {
            CcSym *s = local("__tmp", plain(n->type), 0);
            *pre = cm(*pre, build(n, at_sym(s)));
            owned(at_sym(s), n->type, pre, 0);
            r = rd(s);
            break;
        }
        no_value(n);
        r = rd(tmp(ty_int));
    }
    L.at = sv;
    return r;
}
static Node *adr(Node *n)
{
    Node *pre = 0, *lv = glv(n, &pre);
    return cm(pre, ad(lv, ptr_to(n->type)));
}

/* ------------------------------------------------------------------ */
/* values */
static int is01(Node *v)                /* the value is 0 or 1 */
{
    if (v->kind == N_intlit) return v->val64 <= 1 && !v->type->is_float;
    if (v->kind == N_binop) return (v->op >= OP_LT && v->op <= OP_LOR) || ((v->op == OP_BAND || v->op == OP_BOR || v->op == OP_XOR) && is01(v->a) && is01(v->b));
    if (v->kind == N_unop) return v->op == U_LNOT;
    if (v->kind == N_comma) return is01(v->b);
    if (v->kind == N_cast) return v->a->type->kind != T_void && !v->type->is_float && !v->a->type->is_float && v->type->kind != T_void && is01(v->a);
    return 0;
}
static Node *ne0(Node *v)
{
    if (is01(v)) return v;
    if (v->kind == N_comma) return cm(v->a, ne0(v->b));
    if (v->type->is_float || v->type->kind == T_ptr) return bin(OP_NE, v, lit(0, plain(v->type)), ty_int);
    if (cc64_size(v->type) < 4) v = to(v, ty_int);
    return bin(OP_NE, v, lit(0, plain(v->type)), ty_int);
}
/* the address of 16 bytes that hold a pointer to a member function */
static Node *memfn_adr(Node *n, Node **pre)
{
    int k = NK(n);
    if (n->cat != CAT_PR || k == N_ident || k == N_member || k == N_deref || k == N_strlit || (k == N_call && cx_call_ref(n))) return hold(pre, adr(n));
    CcSym *s = tmp(n->type);
    *pre = cm(*pre, build(n, at_sym(s)));
    return ad(rd(s), ptr_to(s->type));
}
static Node *word(Node *p, int i) { return dr(off(dup(p), 8 * i, ptr_to(ty_long)), ty_long); }

/* the index of a pointer operation in bytes */
static Node *scaled(Node *i, Type *ptr)
{
    uint32_t s = cx_sizeof(ptr->ptr_to);
    i = to(i, ty_long);
    if (i->kind == N_intlit) return lit((long long)i->val64 * (long long)s, ty_long);
    return s == 1 ? i : bin(OP_MUL, i, lit(s, ty_long), ty_long);
}
static Node *lbin(Node *n)
{
    int op = n->op;
    Node *pre = 0, *a, *b;
    if (op == OP_LAND || op == OP_LOR) {
        a = val(n->a);
        L.cond++;
        b = val(n->b);
        L.cond--;
        return bin(op, a, b, ty_int);
    }
    if (cx_is_memfn(n->a->type)) {
        /* equal: the same function, and the same adjustment unless both are null */
        a = memfn_adr(n->a, &pre);
        b = memfn_adr(n->b, &pre);
        Node *e = bin(OP_LAND, bin(OP_EQ, word(a, 0), word(b, 0), ty_int),
                      bin(OP_LOR, bin(OP_EQ, word(a, 0), lit(0, ty_long), ty_int), bin(OP_EQ, word(a, 1), word(b, 1), ty_int), ty_int), ty_int);
        if (op == OP_NE) { Node *u = nn(N_unop, ty_int); u->op = U_LNOT; u->a = e; e = u; }
        return cm(pre, e);
    }
    int back = (n->cxf & CXF_RORDER) != 0;              /* b before a */
    if (back) { b = val(n->b); a = val(n->a); } else { a = val(n->a); b = val(n->b); }
    if (op == OP_CMP3) {
        a = hold(&pre, a);
        b = hold(&pre, b);
        int fl = a->type->is_float;
        Node *lt = bin(OP_LT, dup(a), dup(b), ty_int), *gt = bin(OP_GT, dup(a), dup(b), ty_int);
        if (!fl) return cm(pre, bin(OP_SUB, gt, lt, ty_int));
        Node *eq = bin(OP_EQ, dup(a), dup(b), ty_int);
        return cm(pre, tern(lt, lit(-1, ty_int), tern(gt, lit(1, ty_int), tern(eq, lit(0, ty_int), lit(2, ty_int), ty_int), ty_int), ty_int));
    }
    pre = back ? first(&b, fx(a)) : first(&a, fx(b));
    if (n->cxf2 == 1) {
        if (n->type->kind == T_ptr) return cm(pre, bin(op, a, scaled(b, n->type), n->type));
        uint32_t s = cx_sizeof(n->a->type->ptr_to);
        Node *d = bin(OP_SUB, to(a, ty_long), to(b, ty_long), ty_long);
        if (s > 1) d = bin(OP_DIV, d, lit(s, ty_long), ty_long);
        return cm(pre, d);
    }
    if (op >= OP_LT && op <= OP_NE) {
        if (cc64_size(a->type) < 4) a = to(a, ty_int);
        if (cc64_size(b->type) < 4) b = to(b, ty_int);
        return cm(pre, bin(op, a, b, ty_int));
    }
    if (op == OP_SHL || op == OP_SHR) return cm(pre, bin(op, to(a, n->type), to(b, ty_int), lty(plain(n->type))));
    return cm(pre, bin(op, to(a, n->type), to(b, n->type), lty(plain(n->type))));
}
/* a = b and a op= b.  The right side comes first.  again: gets the lvalue once more */
static Node *lasg(Node *n, Node **again)
{
    Node *pre = 0, *p1 = 0, *a, *b, *r;
    Type *t = n->a->type;
    if (cx_is_class(t) || t->kind == T_array || cx_is_memfn(t)) {
        Node *d, *s = cx_is_memfn(t) ? memfn_adr(n->b, &pre) : adr(n->b);
        while (s->kind == N_comma) { pre = cm(pre, s->a); s = s->b; }
        d = adr(n->a);
        p1 = first(&s, fx(d));
        pre = cm(pre, p1);
        if (again) { d = hold(&pre, d); *again = dr(dup(d), t); }
        return cm(pre, copy_obj(d, s, plain(t)));
    }
    b = val(n->b);
    a = glv(n->a, &p1);
    if (disturb(fx(b), fx(p1) | fx_adr(a))) b = into(&pre, b);
    int bl = t->is_bool && n->op != OP_ASSIGN;
    if ((again || bl) && !stable_lv(a)) {
        Node *p = into(&p1, ad(a, ptr_to(a->type)));
        a = dr(p, a->type);
    }
    if (again) *again = dup(a);
    if (bl) {
        /* bool op= x: the result is converted to bool */
        Node *x = to(dup(a), n->optype);
        r = set(a, to(ne0(bin(n->op, x, to(b, n->op == OP_SHL || n->op == OP_SHR ? ty_int : n->optype), lty(n->optype))), a->type));
        return cm(pre, cm(p1, r));
    }
    r = nn(N_assign, a->type);
    r->op = n->op;
    r->a = a;
    if (n->op == OP_ASSIGN) { r->b = to(b, a->type); r->optype = a->type; }
    else if (n->cxf2 == 1) { r->b = scaled(b, t); r->optype = lty(plain(t)); }
    else {
        r->optype = lty(plain(n->optype));
        r->b = n->op == OP_SHL || n->op == OP_SHR ? to(b, ty_int) : to(b, r->optype);
    }
    return cm(pre, cm(p1, r));
}
static Node *lincdec(Node *n, Node **again)
{
    Node *p1 = 0, *a = glv(n->a, &p1);
    if (again && !stable_lv(a)) {
        Node *p = into(&p1, ad(a, ptr_to(a->type)));
        a = dr(p, a->type);
    }
    if (again) *again = dup(a);
    Node *r = nn(n->kind, a->type);
    r->op = n->op;
    r->a = a;
    r->ival = n->cxf2 == 1 && n->a->type->kind == T_ptr ? cx_sizeof(n->a->type->ptr_to) : n->ival;
    return cm(p1, r);
}

static Node *lconv(Node *n)
{
    Type *t = n->type;
    Node *a = n->a, *pre = 0;
    if (t->kind == T_void) return vo(eff(a));
    if (a->type->kind == T_array || a->type->kind == T_func) { Node *p = adr(a); return p->kind == N_comma || p->type->kind != T_ptr ? to(p, t) : pt(p, t); }
    if (cx_is_memfn(a->type)) {                         /* to bool */
        Node *m = memfn_adr(a, &pre);
        return cm(pre, bin(OP_NE, word(m, 0), lit(0, ty_long), ty_int));
    }
    Node *v = val(a);
    if (cx_is_memptr(a->type)) {                        /* -1 is the null one */
        if (t->is_bool) return bin(OP_NE, v, lit(-1, v->type), ty_int);
        if (n->op) {
            v = hold(&pre, v);
            return cm(pre, tern(bin(OP_EQ, dup(v), lit(-1, v->type), ty_int), lit(-1, v->type), bin(OP_ADD, dup(v), lit((long long)n->val64, v->type), v->type), v->type));
        }
    }
    if (t->is_bool && !a->type->is_bool) return ne0(v);
    return to(v, t);
}

/* __builtin_add_overflow(a, b, p) */
static Node *loverflow(Node *n)
{
    Type *ta = n->a->type, *tb = n->b->type, *t = n->c->type->ptr_to, *pt_ = ptr_to(lty(plain(t)));
    Node *pre = 0;
    int us = cx_unsigned(ta) && cx_unsigned(tb), wide = cc64_size(ta) == 8 || cc64_size(tb) == 8;
    int same = cx_unsigned(ta) == cx_unsigned(tb) && cx_unsigned(ta) == cx_unsigned(t) && cc64_size(t) == 8 && wide;
    Node *a = val(n->a), *b, *p, *ov;
    if (fx(a)) a = into(&pre, a);
    b = val(n->b);
    if (fx(b)) b = into(&pre, b);
    p = hold(&pre, val(n->c));
    if (same && (us || n->op != OP_MUL)) {
        /* 64 bits throughout: no wider type is needed */
        Node *r;
        a = hold(&pre, to(a, ty_ulong)); b = hold(&pre, to(b, ty_ulong));
        r = into(&pre, bin(n->op, dup(a), dup(b), ty_ulong));
        if (us) ov = n->op == OP_ADD ? bin(OP_LT, dup(r), dup(a), ty_int) : n->op == OP_SUB ? bin(OP_LT, dup(a), dup(b), ty_int) :
                tern(bin(OP_NE, dup(b), lit(0, ty_ulong), ty_int), bin(OP_NE, bin(OP_DIV, dup(r), dup(b), ty_ulong), dup(a), ty_int), lit(0, ty_int), ty_int);
        else {
            Node *x = bin(OP_XOR, dup(a), n->op == OP_ADD ? dup(r) : dup(b), ty_ulong), *y = bin(OP_XOR, n->op == OP_ADD ? dup(b) : dup(a), dup(r), ty_ulong);
            ov = bin(OP_LT, to(bin(OP_BAND, x, y, ty_ulong), ty_long), lit(0, ty_long), ty_int);
        }
        return cm(pre, cm(set(dr(pt(p, pt_), t), to(dup(r), t)), ov));
    }
    Type *w = wide ? us ? ty_u128 : ty_i128 : us ? ty_ulong : ty_long;
    Node *r = into(&pre, bin(n->op, to(a, w), to(b, w), w));
    ov = bin(OP_NE, to(to(dup(r), t), w), dup(r), ty_int);
    return cm(pre, cm(set(dr(pt(p, pt_), t), to(dup(r), t)), ov));
}

static Node *lnew(Node *n);
static Node *ldelete(Node *n);
static Node *ldtor(Node *n);

static Node *val1(Node *n)
{
    Node *r, *pre = 0;
    Type *t = n->type;
    switch (NK(n)) {
    case N_intlit: case N_charlit:
        r = nn(N_intlit, lty(plain(t)));
        r->val64 = n->val64; r->ival = n->ival;
        return r;
    case N_cxisconst: return lit(0, ty_int);
    case N_cxthis:
        if (!L.self) { cx_err_at(n, "internal error: 'this' has no place in this function"); return lit(0, t); }
        return pt(rd(L.self), t);
    case N_ident: case N_member: case N_deref: case N_strlit: case N_cxtemp:
        r = glv(n, &pre);
        r = cm(pre, r);
        if (n->kind == N_member && n->field->is_bitfield) r = to(r, t);
        return r;
    case N_addr:
        if (!cx_is_memfn(t)) { r = adr(n->a); return r->type->kind == T_ptr ? pt(r, t) : r; }
        break;
    case N_cxbase:
        if (cx_is_class(t)) { r = glv(n, &pre); return cm(pre, r); }
        {
            Node *p = val(n->a);
            if ((n->cxf & CXF_NOTNULL) || (!n->strct && !n->ival)) { r = base_adr(n, p, t, &pre); return cm(pre, r); }
            p = hold(&pre, p);
            Node *q = 0, *x = base_adr(n, dup(p), t, &q);
            return cm(pre, tern(bin(OP_NE, p, lit(0, p->type), ty_int), cm(q, x), lit(0, t), t));
        }
    case N_cast:
        if (cx_is_memfn(t)) break;
        return lconv(n);
    case N_unop: {
        Node *a = val(n->a);
        r = nn(N_unop, n->op == U_LNOT ? ty_int : lty(plain(t)));
        r->op = n->op;
        if (n->op == U_LNOT) { if (cc64_size(a->type) < 4) a = to(a, ty_int); r->a = a; }
        else r->a = to(a, t);
        return r;
    }
    case N_binop: return lbin(n);
    case N_assign:
        if (cx_is_class(t) || cx_is_memfn(t)) { Node *lv; pre = lasg(n, &lv); return cm(pre, lv); }
        return to(lasg(n, 0), t);
    case N_preinc: return to(lincdec(n, 0), t);
    case N_postinc: return to(lincdec(n, 0), t);
    case N_comma: { Node *a = eff(n->a); return cm(a, val(n->b)); }
    case N_ternary: {
        if (t->kind == T_struct) break;
        Node *c = val(n->a);
        L.cond++;
        Node *a = t->kind == T_void ? eff(n->b) : val(n->b), *b = t->kind == T_void ? eff(n->c) : val(n->c);
        L.cond--;
        if (t->kind == T_void) return tern(c, vo(a), vo(b), ty_void);
        if (NK(n->b) == N_cxthrow) a = cm(a, lit(0, b->type));
        if (NK(n->c) == N_cxthrow) b = cm(b, lit(0, a->type));
        if (t->is_bool) { if (a->type->kind != b->type->kind) { a = to(a, ty_int); b = to(b, ty_int); } return tern(c, a, b, a->type); }
        return tern(c, to(a, t), to(b, t), lty(plain(t)));
    }
    case N_call:
        if (!cx_call_ref(n)) return lcall(n, 0);
        r = glv(n, &pre);
        return cm(pre, r);
    case N_cxload: r = glv(n->a, &pre); return cm(pre, r);
    case N_cxzero: if (t->kind != T_struct && t->kind != T_array) return lit(cx_is_memptr(t) ? -1 : 0, lty(plain(t))); break;
    case N_cxnew: return lnew(n);
    case N_cxthrow: return lthrow(n);
    case N_cxtypeid: r = glv(n, &pre); return cm(pre, r);
    case N_cxdyncast: r = n->ival ? glv(n, &pre) : ldyncast(n, &pre); return cm(pre, r);
    case N_cxovf: return loverflow(n);
    case N_cxdelete: return ldelete(n);
    case N_cxdtor: return ldtor(n);
    case N_cxbitcast:
        if (t->kind == T_struct) break;
        r = adr(n->a);
        return dr(to(r, ptr_to(t)), t);
    case N_cxvastart: {
        Node *p = hold(&pre, val(n->a)), *e, *fa = nn(N_frameaddr, ptr_to(ty_void)), *in = nn(N_frameaddr, ptr_to(ty_void));
        in->op = 1;
        e = set(dr(off(dup(p), 0, ptr_to(ty_uint)), ty_uint), lit(8 * cur_va_gp, ty_uint));
        e = cm(e, set(dr(off(dup(p), 4, ptr_to(ty_uint)), ty_uint), lit(48 + 16 * cur_va_sse, ty_uint)));
        e = cm(e, set(dr(off(dup(p), 8, ptr_to(cptr())), cptr()), bin(OP_ADD, pt(in, cptr()), lit(16 + 8 * cur_va_stack, ty_long), cptr())));
        e = cm(e, set(dr(off(dup(p), 16, ptr_to(cptr())), cptr()), bin(OP_ADD, pt(fa, cptr()), lit(cur_va_save, ty_long), cptr())));
        return vo(cm(pre, e));
    }
    case N_stmtexpr: {
        List l, *so = L.out;
        CxClean *m = L.cl;
        Full f;
        Node *v = 0;
        l.head = l.tail = 0;
        L.out = &l;
        full_begin(&f);
        for (Node *s = n->a->decls; s; s = s->next) stmt(s);
        if (n->b) {
            v = t->kind == T_void ? full_eff(n->b) : full_val(n->b);
            if (t->kind == T_void) { put_e(v); v = 0; }
            else if (L.cl != m) { CcSym *k = tmp(v->type); put_e(set_any(rd(k), v)); v = rd(k); }
        }
        for (CxClean *c = L.cl; c != m; c = c->up) { L.cl = c->up; if (!c->ehonly) put_e(cx_clean_code(c)); }
        L.cl = m;
        L.flags = f.flags; L.cond = f.cond;
        L.out = so;
        return sexpr(&l, v, v ? v->type : ty_void);
    }
    case N_intrin: case N_atomic: case N_frameaddr:
        r = nn(n->kind, lty(plain(t)));
        r->op = n->op; r->ival = n->ival;
        if (n->a) r->a = val(n->a);
        if (n->b) r->b = val(n->b);
        if (n->c) r->c = val(n->c);
        return r;
    case N_cxover: cx_err_at(n, "'%s' names more than one function here", n->name ? n->name : "?"); return lit(0, ty_int);
    default: break;
    }
    if (t && (t->kind == T_struct || t->kind == T_array)) {
        /* a class prvalue as a value: a temporary of its own */
        r = glv(cx_is_class(t) || t->kind == T_array ? n : n, &pre);
        return cm(pre, r);
    }
    no_value(n);
    return lit(0, ty_int);
}
Node *val(Node *n)
{
    Node *sv = L.at;
    if (perr) return lit(0, ty_int);
    if (n->line) L.at = n;
    /* pointers to member functions are structs that no glvalue names */
    if (cx_is_memfn(n->type) && NK(n) != N_ident && NK(n) != N_member && NK(n) != N_deref && NK(n) != N_call && NK(n) != N_assign && NK(n) != N_comma) {
        CcSym *s = tmp(n->type);
        Node *e = build(n, at_sym(s));
        L.at = sv;
        return cm(e, rd(s));
    }
    Node *r = val1(n);
    L.at = sv;
    return r;
}

/* only what it does */
Node *eff(Node *n)
{
    Node *sv = L.at, *r = 0, *pre = 0;
    if (perr) return 0;
    if (n->line) L.at = n;
    switch (NK(n)) {
    case N_intlit: case N_charlit: case N_strlit: case N_cxthis: case N_cxisconst: case N_cxzero: case N_cxconst: case N_frameaddr: break;
    case N_ident:
        if (n->cat == CAT_PR && n->cs && n->cs->kind == CS_VAR && (cx_cv(cx_noref(n->cs->type)) & 2)) r = val(n);
        break;
    case N_member: case N_deref: {
        Node *lv = glv(n, &pre);
        if (n->cat == CAT_PR && lv->type->is_volatile) r = cm(pre, lv);
        else r = fx_adr(lv) & 2 ? cm(pre, ad(lv, ptr_to(lv->type))) : pre;
        break;
    }
    case N_cast: case N_unop: case N_cxload: case N_addr: case N_cxbitcast:
        r = eff(n->a);
        break;
    case N_cxbase: r = eff(n->a); break;
    case N_binop:
        if (n->op == OP_LAND || n->op == OP_LOR) {
            Node *a = val(n->a);
            L.cond++;
            Node *b = eff(n->b);
            L.cond--;
            if (!b) r = fx(a) & 2 ? a : 0;
            else r = n->op == OP_LAND ? tern(a, vo(b), vo(0), ty_void) : tern(a, vo(0), vo(b), ty_void);
        } else { r = eff(n->a); r = cm(r, eff(n->b)); }
        break;
    case N_comma: r = eff(n->a); r = cm(r, eff(n->b)); break;
    case N_ternary: {
        Node *c = val(n->a);
        L.cond++;
        Node *a = eff(n->b), *b = eff(n->c);
        L.cond--;
        if (!a && !b) r = fx(c) & 2 ? c : 0;
        else r = tern(c, vo(a), vo(b), ty_void);
        break;
    }
    case N_assign: r = lasg(n, 0); break;
    case N_postinc: {
        Node *k = cx_copy(n);
        k->kind = N_preinc;
        r = lincdec(k, 0);
        break;
    }
    case N_cxtemp: temp_obj(n, &r); break;
    default:
        if (n->type && (n->type->kind == T_struct || n->type->kind == T_array) && NK(n) != N_call) { glv(n, &r); break; }
        r = val(n);
    }
    L.at = sv;
    return r;
}

/* ------------------------------------------------------------------ */
/* arguments: in[i] initializes a parameter of type ty[i]; out[i] = what is passed, 0 = nothing.
 * order: 0 from right to left, 1 the first one first, 2 from left to right */
static void lower_args(Node **in, Type **ty, int n, int order, Node **out, Node **pre)
{
    int seq[MAXARG], k = 0, seen = 0, inter = 0;
    Node *carry = 0;
    if (order == 2) for (int i = 0; i < n; i++) seq[k++] = i;
    else {
        if (order == 1 && n) seq[k++] = 0;
        for (int i = n - 1; i >= (order == 1); i--) seq[k++] = i;
    }
    for (int j = 0; j < n && !perr; j++) {
        int i = seq[j];
        Type *t = ty[i];
        Node *a = in[i], *v = 0, *p = 0;
        if (cx_is_ref(t) || t->kind != T_struct) v = to(val(a), param_ty(t));
        else if (cx_by_ref(t)) {
            CcSym *s = local("__arg", plain(t), 0);
            p = build(a, at_sym(s));
            owned(at_sym(s), t, &p, 0);
            v = cm(p, ad(rd(s), ptr_to(s->type)));
        } else {
            Type *c = param_ty(t);
            if (!c) {
                /* empty: only what its initializer does, together with the next one */
                CcSym *s = local("__arg", plain(t), 0);
                carry = cm(carry, build(a, at_sym(s)));
                out[i] = 0;
                continue;
            }
            Node *lv;
            if (NK(a) == N_cxload || (a->cat == CAT_PR && (a->kind == N_ident || a->kind == N_member || a->kind == N_deref))) lv = glv(NK(a) == N_cxload ? a->a : a, &p);
            else {
                CcSym *s = tmp(t);
                p = build(a, at_sym(s));
                lv = rd(s);
            }
            if (c->kind != T_struct) lv = dr(ad(lv, ptr_to(c)), c);
            v = cm(p, lv);
        }
        if (carry) { v = cm(carry, v); carry = 0; }
        out[i] = v;
    }
    if (perr) return;
    for (int j = 0; j < n; j++) {
        int f = out[seq[j]] ? fx(out[seq[j]]) : 0;
        if (disturb(seen, f)) inter = 1;
        seen |= f;
    }
    if (carry && disturb(seen, fx(carry))) inter = 1;
    if (inter && (order == 2 || carry)) {
        for (int j = 0; j < n; j++) { int i = seq[j]; if (out[i] && fx(out[i])) out[i] = into(pre, out[i]); }
    } else if (inter && order == 1 && out[0]) {
        int rest = 0;
        for (int i = 1; i < n; i++) if (out[i]) rest |= fx(out[i]);
        *pre = cm(*pre, first(&out[0], rest));
    }
    *pre = cm(*pre, carry);
    if (!inter) return;
    /* a value that is read only when all are computed: another argument may change it */
    for (int i = 1; i < n; i++) {
        int later = 0;
        if (!out[i] || !(fx(out[i]) & 2) || !late_read(out[i])) continue;
        for (int j = 0; j < i; j++) if (out[j]) later |= fx(out[j]);
        if (later & 2) { Node *p = 0; Node *v = into(&p, out[i]); out[i] = cm(p, v); }
    }
}
static Node *chain(Node **v, int n)
{
    Node *h = 0, *t = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i]) continue;
        v[i]->next = 0;
        if (t) t->next = v[i]; else h = v[i];
        t = v[i];
    }
    return h;
}
static Node *as_int(CxPlace p, Type *t, Type *c) { (void)t; return dr(pl_adr(p, c), c); }

/* a call; to = where a class result is built, 0 = in a temporary, whose value it is then */
static Node *lcall(Node *n, CxPlace *to_)
{
    CxSym *f = n->cs;
    Type *ft, *ty[MAXARG + 1], *rt;
    Node *in[MAXARG + 1], *out[MAXARG + 1], *pre = 0, *callee = 0, *res;
    int na = 0, meth = 0, order;
    if (perr) return lit(0, ty_int);
    if (f) { ft = f->type; meth = f->fn->cls && !(f->fl & SF_STATIC); }
    else if (NK(n->a) == N_cxpmcall || n->a->type->kind == T_func) ft = n->a->type;
    else ft = n->a->type->ptr_to;
    Node *q = ft->fparams;
    for (Node *p = n->params; p; p = p->next) {
        if (na >= MAXARG) { cx_err_at(n, "a call with more than %d arguments is not supported", MAXARG); return lit(0, ty_int); }
        in[na] = p;
        if (meth && !na) ty[na] = p->type;
        else if (q) { ty[na] = q->type; q = q->next; }
        else ty[na] = p->type;
        na++;
    }
    /* the function comes first */
    if (!f && NK(n->a) == N_cxpmcall) {
        /* (object.*m)(...): this += m.adj, an odd m.ptr is a slot of the virtual table + 1 */
        Node *obj = hold(&pre, val(n->a->a)), *m = memfn_adr(n->a->b, &pre), *w = into(&pre, word(m, 0));
        Type *cp = cptr(), *fp = ptr_to(low_type(ft, cx_class_of(n->a->b->type->mcls), 0, 0));
        Node *self = into(&pre, bin(OP_ADD, pt(obj, cp), word(m, 1), cp));
        callee = tern(bin(OP_BAND, dup(w), lit(1, ty_long), ty_long),
                      dr(bin(OP_ADD, to(dr(pt(dup(self), ptr_to(cp)), cp), ptr_to(fp)), bin(OP_SUB, dup(w), lit(1, ty_long), ty_long), ptr_to(fp)), fp),
                      to(dup(w), fp), fp);
        lower_args(in, ty, na, 0, out + 1, &pre);
        out[0] = self;
        na++;
        order = 0;
    } else {
        order = (n->cxf & CXF_LISTINIT) ? 2 : (n->cxf & CXF_RORDER) ? 0 : (meth || (n->cxf & CXF_ORDER)) ? 1 : 0;
        if (!f && !(n->a->kind == N_ident && n->a->type->kind == T_func)) callee = val(n->a);
        lower_args(in, ty, na, order, out, &pre);
        if (callee) {
            int all = fx(pre);
            for (int i = 0; i < na; i++) if (out[i]) all |= fx(out[i]);
            pre = cm(first(&callee, all), pre);
        }
    }
    if (perr) return lit(0, ty_int);
    if (f && (n->cxf & CXF_VIRT)) {
        out[0] = hold(&pre, out[0]);
        callee = vslot(out[0], f->fn->vslot, cx_low_ftype(f, NEED_FN));
        out[0] = dup(out[0]);
    }
    Node *c = nn(N_call, 0), *args = chain(out, na);
    int rk = ret_kind(ft->fret, &rt);
    CxPlace pl;
    if (callee) c->a = callee;
    else c->a = f ? rd(cx_low_fn(f, NEED_FN)) : name(n->a);
    c->op = ft->fvariadic;
    c->type = rt;
    c->sval = (const char *)(void *)L.cl;
    c->slen = (ft->fq & FQ_NOEXCEPT) || (c->a->kind == N_ident && c->a->sym->nothrow) ? CALL_NOTHROW : CALL_PASS;
    if (rk >= R_MEM) {
        Type *t = plain(ft->fret);
        if (to_) pl = *to_;
        else pl = at_sym(local("__tmp", t, 0));
        if (rk == R_MEM) { Node *h = pl_adr(pl, t); h->next = args; args = h; }
        else if (rk == R_STRUCT) c->frame_aux = alloc_local(array_of(ty_long, (cc64_size(t) + 7) / 8), cc64_align(t));
    }
    c->params = args;
    for (Node *a = args; a; a = a->next) {
        uint32_t al = a->type->kind == T_struct ? cc64_align(a->type) : 0;
        if (al > frame_maxal) frame_maxal = al;
        c->ival++;
    }
    if (rk < R_MEM) return cm(pre, c);
    Type *t = plain(ft->fret);
    if (rk == R_INT) res = set(as_int(pl, t, rt), c);
    else if (rk == R_STRUCT) {
        uint32_t bn = body_size(t);
        Type *r = raw(bn);
        res = set(dr(pl_adr(pl, r), r), c);
    } else res = c;
    res = cm(pre, res);
    if (to_) return res;
    owned(pl, t, &res, 0);
    return cm(res, pl_lv(pl, t));
}

/* ------------------------------------------------------------------ */
/* building objects */
/* n elements from p on, each made by the initializer init */
static Node *fill(Node *init, Type *el, CxPlace p, unsigned long long n)
{
    uint32_t sz = cx_sizeof(el);
    List l, b, *sv = L.out;
    if (!n || perr) return 0;
    if (n == 1) return full_build(init, moved(p, 0));
    l.head = l.tail = 0; b.head = b.tail = 0;
    CcSym *q = tmp(ptr_to(plain(el)));
    L.out = &l;
    put_e(set(rd(q), pl_adr(p, el)));
    CxClean *m = L.cl;
    if (dtor_of(el)) { CxClean *c = push(CL_ARR, p, el); c->end = q; c->ehonly = 1; }
    L.out = &b;
    Node *x = full_build(init, at_ptr(q));
    L.cl = m;
    if (!x) { L.out = sv; return 0; }
    put_e(x);
    put_e(set(rd(q), off(rd(q), sz, q->type)));
    Node *d = nn(N_do, 0);
    d->b = block_of(&b);
    d->a = bin(OP_NE, rd(q), off(pl_adr(p, el), (long long)(n * sz), q->type), ty_int);
    L.out = &l;
    put(d);
    L.out = sv;
    return sexpr(&l, 0, ty_void);
}
static Node *array_from(Node *n, CxPlace p)
{
    Type *el = n->type->elem;
    unsigned long long cnt = n->type->arr_len;
    uint32_t sz = cx_sizeof(el);
    Node *pre = 0, *src = adr(n->a);
    List l, b, *sv = L.out;
    if (!cnt || perr) return fx(src) & 2 ? src : 0;
    l.head = l.tail = 0; b.head = b.tail = 0;
    CcSym *s = tmp(ptr_to(plain(el))), *q = tmp(ptr_to(plain(el)));
    pre = cm(set(rd(s), pt(src, s->type)), set(rd(q), pl_adr(p, el)));
    n->cs->low = s;
    n->cs->ind = 0;
    CxClean *m = L.cl;
    if (dtor_of(el)) { CxClean *c = push(CL_ARR, p, el); c->end = q; c->ehonly = 1; }
    L.out = &b;
    put_e(full_build(n->b, at_ptr(q)));
    L.cl = m;
    put_e(set(rd(s), off(rd(s), sz, s->type)));
    put_e(set(rd(q), off(rd(q), sz, q->type)));
    Node *d = nn(N_do, 0);
    d->b = block_of(&b);
    d->a = bin(OP_NE, rd(q), off(pl_adr(p, el), (long long)(cnt * sz), q->type), ty_int);
    L.out = &l;
    put(d);
    L.out = sv;
    return cm(pre, sexpr(&l, 0, ty_void));
}
static int says_this(Node *n)
{
    for (; n; n = n->next) {
        if (NK(n) == N_cxthis) return 1;
        if (says_this(n->a) || says_this(n->b) || says_this(n->c) || says_this(n->params)) return 1;
        if (NK(n) == N_cxnew && says_this(n->default_case)) return 1;
    }
    return 0;
}
/* one of the items from i on may throw */
static int later_throws(Node *i)
{
    if (cc_cxx_noexc) return 0;
    for (; i; i = i->next) if (i->b && !cx_noexcept_of(i->b)) return 1;
    return 0;
}
static Node *aggregate(Node *n, CxPlace p)
{
    Node *e = n->op ? zero_at(p, n->type) : 0;
    CcSym *self = L.self, *here = 0, *end = 0;
    /* when an exception leaves the initializer of one part, the ones before it are destroyed */
    Type *el = n->type->kind == T_array ? n->type->elem : 0;
    CxClean *made = 0, *eh[64];
    int neh = 0;
    if (el && dtor_of(el) && later_throws(n->params)) {
        end = tmp(ptr_to(plain(el)));
        e = cm(e, set(rd(end), pl_adr(p, el)));
        made = push(CL_ARR, p, el);
        made->end = end;
        made->ehonly = 1;
    }
    for (Node *i = n->params; i && !perr; i = i->next) {
        CxPlace q = moved(p, (long long)i->val64);
        Node *x = 0;
        if (i->op == 1 && i->b && says_this(i->b)) {
            /* a default member initializer: this is the object being made */
            if (!here) {
                if (p.ind && !p.off) here = p.s;
                else { here = tmp(ptr_to(plain(n->type))); e = cm(e, set(rd(here), pl_adr(p, plain(n->type)))); }
            }
            L.self = here;
        }
        if (i->field && i->field->is_bitfield) {
            Node *m = nn(N_member, lty(bitfield_type(i->field)));
            m->a = pl_lv(p, plain(n->type));
            m->field = i->field;
            m->name = i->field->name;
            Node *v = val(i->b);
            x = set(m, to(v, m->type));
        } else if (i->b && i->b->kind == N_strlit && i->type->kind == T_array) {
            Node *s = nn(N_strlit, i->b->type);
            s->ival = i->b->ival; s->sval = i->b->sval; s->slen = i->b->slen;
            uint32_t len = cx_sizeof(i->type), have = cx_sizeof(i->b->type);
            if (len > have) len = have;
            Type *r = len == 1 || len == 2 || len == 4 || len == 8 ? unit_of(len) : raw(len);
            if (len) x = set(dr(pl_adr(q, r), r), dr(ad(s, ptr_to(r)), r));
        } else if (i->b) x = i->ival > 1 ? fill(i->b, i->type, q, i->ival) : build(i->b, q);
        L.self = self;
        e = cm(e, x);
        if (perr || !later_throws(i->next)) continue;
        if (end) e = cm(e, set(rd(end), pl_adr(moved(p, (long long)i->val64 + (long long)cx_sizeof(el)), el)));
        else if (!el && i->b && i->type && !cx_is_ref(i->type) && dtor_of(i->type)) {
            if (neh >= 64) { cx_err_at(n, "an initializer with more than 64 members with destructors is not supported"); break; }
            CxClean *c = push(CL_DTOR, q, i->type);
            c->ehonly = 1;
            eh[neh++] = c;
        }
    }
    while (neh > 0 && !perr) drop(eh[--neh]);
    if (made && !perr) drop(made);
    return e;
}
static Node *constructor(Node *n, CxPlace p)
{
    CxSym *f = n->cs;
    CxClass *c = f->fn->cls;
    Node *in[MAXARG + 1], *out[MAXARG + 1], *pre = 0, *e = 0;
    Type *ty[MAXARG + 1];
    int na = 0;
    if (n->op) e = zero_at(p, n->type);
    Node *q = f->type->fparams;
    for (Node *a = n->params; a; a = a->next) {
        if (na >= MAXARG) { cx_err_at(n, "a call with more than %d arguments is not supported", MAXARG); return 0; }
        in[na] = a;
        ty[na++] = q ? q->type : a->type;
        if (q) q = q->next;
    }
    lower_args(in, ty, na, (n->cxf & CXF_LISTINIT) ? 2 : 0, out, &pre);
    if (perr) return 0;
    int base = p.base;
    CcSym *s = cx_low_fn(f, base ? NEED_BASE : NEED_FN);
    Node *obj = pl_adr(p, c->type), *args = chain(out, na);
    obj->next = args;
    if (base && c->nvb) { Node *v = vtt_at(p.vtt); v->next = args; obj->next = v; }
    return cm(e, cm(pre, rcall(s, ty_void, obj)));
}
Node *build(Node *n, CxPlace p)
{
    Type *t = n->type;
    Node *sv = L.at, *r = 0, *pre = 0;
    if (perr) return 0;
    if (n->line) L.at = n;
    switch (NK(n)) {
    case N_cxzero: r = zero_at(p, t); goto out;
    case N_cxctor: r = constructor(n, p); goto out;
    case N_cxagg: r = aggregate(n, p); goto out;
    case N_cxfill: r = fill(n->a, t->elem, p, t->arr_len); goto out;
    case N_cxacopy: r = array_from(n, p); goto out;
    case N_cxload: {
        Node *s = adr(n->a);
        r = copy_obj(pl_adr(p, plain(t)), s, plain(t));
        goto out;
    }
    case N_cxconst: {
        CvObj *o = (CvObj *)(void *)n->sval;
        Leaf v[8];
        int k = leaves(t, 0, v, 0, 8);
        if (k > 0) {
            int ok = 1;
            for (int i = 0; i < k && ok; i++) {
                Node *x = cx_cval_node(o, v[i].off, v[i].t, cx_tok(n));
                if (!x) { ok = 0; break; }
                r = cm(r, set(pl_lv(moved(p, v[i].off), v[i].t), to(val(x), v[i].t)));
            }
            if (ok) goto out;
            r = 0;
        }
        if (body_size(t)) r = copy_obj(pl_adr(p, plain(t)), ad(rd(cx_low_const(o, plain(t))), ptr_to(plain(t))), plain(t));
        goto out;
    }
    case N_cxinitlist: {
        /* { const E *first; size_t count; } over an array that lives as long */
        Node *a = 0;
        if (n->a) {
            Node *k = cx_copy(n);
            k->kind = (NodeKind)N_cxtemp;
            k->type = n->a->type;
            Node *lv = temp_obj(k, &pre);
            a = ad(lv, ptr_to(n->a->type->elem));
        } else a = lit(0, ptr_to(ty_void));
        r = cm(pre, cm(set(pl_lv(p, a->type), a), set(pl_lv(moved(p, 8), ty_ulong), lit(n->ival, ty_ulong))));
        goto out;
    }
    case N_comma: r = eff(n->a); r = cm(r, build(n->b, p)); goto out;
    case N_ternary: {
        if (t->kind != T_struct && t->kind != T_array) break;
        Node *c = val(n->a);
        L.cond++;
        Node *a = build(n->b, p), *b = build(n->c, p);
        L.cond--;
        r = tern(c, vo(a), vo(b), ty_void);
        goto out;
    }
    case N_call:
        if (t->kind != T_struct || n->cat != CAT_PR || cx_call_ref(n)) break;
        r = lcall(n, &p);
        goto out;
    case N_cxbitcast:
        if (t->kind != T_struct && t->kind != T_array) break;
        r = copy_obj(pl_adr(p, plain(t)), to(adr(n->a), ptr_to(plain(t))), plain(t));
        goto out;
    case N_addr:
        if (!cx_is_memfn(t)) break;
        {
            /* a pointer to a member function: its address, or its slot + 1 */
            CxSym *f = n->a->cs;
            Node *w = (f->fl & SF_VIRTUAL) ? lit(8LL * f->fn->vslot + 1, ty_long) : to(ad(rd(cx_low_fn(f, NEED_FN)), ptr_to(ty_void)), ty_long);
            r = cm(set(pl_lv(p, ty_long), w), set(pl_lv(moved(p, 8), ty_long), lit(0, ty_long)));
        }
        goto out;
    case N_cast:
        if (!cx_is_memfn(t)) break;
        if (cx_is_memfn(n->a->type)) {
            Node *m = memfn_adr(n->a, &pre);
            Node *adj = word(m, 1);
            if (n->op == 1 && n->val64) adj = bin(OP_ADD, adj, lit((long long)n->val64, ty_long), ty_long);
            r = cm(pre, cm(set(pl_lv(p, ty_long), word(m, 0)), set(pl_lv(moved(p, 8), ty_long), adj)));
        } else r = zero_at(p, t);
        goto out;
    default: break;
    }
    if (t->kind == T_struct) {
        /* the value of a member function pointer, or a struct of C */
        Node *lv = glv(n, &pre);
        r = cm(pre, copy_obj(pl_adr(p, plain(t)), ad(lv, ptr_to(plain(t))), plain(t)));
        goto out;
    }
    if (t->kind == T_void) { r = eff(n); goto out; }
    if (t->kind == T_array) { cx_err_at(n, "internal error: this array has no translation (%d)", NK(n)); goto out; }
    {
        Node *v = val(n), *lv = pl_lv(p, plain(t));
        r = set(lv, to(v, lv->type));
    }
out:
    L.at = sv;
    return r;
}

/* ------------------------------------------------------------------ */
/* new and delete */
static int zero_init(Node *n)
{
    if (NK(n) == N_cxzero) return !cx_has_memptr(n->type);
    return n->kind == N_intlit && !n->val64;
}
/* the memory of a new-expression whose constructor threw */
Node *free_new(CxClean *c)
{
    Node *n = c->call, *d = n->default_case;
    if (!d) return 0;
    CxSym *od = d->cs;
    uint32_t sz = cx_sizeof(n->type->ptr_to), al = cc64_align(n->type->ptr_to);
    if (n->params && n->params->next && !cx_is_scoped(n->params->next->type)) {
        /* a placement operator delete gets what the operator new got */
        Node *a = pt(rd(c->mem), ptr_to(ty_void)), *tail = a;
        for (Node *k = c->args; k; k = k->next) { tail->next = dup(k); tail = tail->next; tail->next = 0; }
        return rcall(cx_low_fn(od, NEED_FN), ty_void, a);
    }
    Node *bytes = c->cnt ? bin(OP_ADD, bin(OP_MUL, rd(c->cnt), lit(sz, ty_ulong), ty_ulong), lit(n->op, ty_ulong), ty_ulong) : lit(sz, ty_ulong);
    return del_call(od, rd(c->mem), bytes, al);
}
static Node *lnew(Node *n)
{
    Type *el = plain(n->type->ptr_to), *cp = cptr();
    uint32_t sz = cx_sizeof(el);
    int ck = n->op;
    CcSym *cnt = 0, *mem = tmp(cp);
    Node *in[MAXARG + 1], *out[MAXARG + 1], *pre = 0, *bytes, *e = 0;
    Type *ty[MAXARG + 1];
    unsigned long long known = 0, max = (0x7FFFFFFFFFFFFFFFULL - (unsigned long long)ck) / (sz ? sz : 1);
    int na = 0;
    if (n->a) {
        Node *c = to(val(n->a), ty_ulong);
        cnt = tmp(ty_ulong);
        if (c->kind == N_intlit) {
            known = c->val64;
            if (known > max) { cx_err_at(n, "the size of the array is too large"); return lit(0, n->type); }
            bytes = lit((long long)(known * sz + (unsigned long long)ck), ty_ulong);
        } else {
            pre = set(rd(cnt), c);
            bytes = bin(OP_ADD, bin(OP_MUL, rd(cnt), lit(sz, ty_ulong), ty_ulong), lit(ck, ty_ulong), ty_ulong);
            bytes = tern(bin(OP_GT, rd(cnt), lit((long long)max, ty_ulong), ty_int),
                         cm(rcall(rt_fn("__cxa_throw_bad_array_new_length", "v"), ty_void, 0), lit(0, ty_ulong)), bytes, ty_ulong);
            known = ~0ULL;
        }
    } else bytes = lit(sz, ty_ulong);
    CxSym *f = n->cs;
    CxParam *q = f->fn->params ? f->fn->params->next : 0;
    for (Node *a = n->params ? n->params->next : 0; a; a = a->next) {
        if (na >= MAXARG) { cx_err_at(n, "too many arguments"); return lit(0, n->type); }
        in[na] = a;
        ty[na++] = q ? q->type : a->type;
        if (q) q = q->next;
    }
    lower_args(in, ty, na, 0, out, &pre);
    if (perr) return lit(0, n->type);
    Node *kept = 0;
    if (n->default_case && (n->b || n->c) && n->params && n->params->next && !cx_is_scoped(n->params->next->type)) {
        /* for a placement operator delete, when the constructor throws */
        Node *tail = 0;
        for (int i = 0; i < na; i++) {
            if (!out[i]) continue;
            if (out[i]->type->kind == T_struct) { cx_err_at(n, "a class passed by value to a placement operator new with a matching operator delete is not supported"); return lit(0, n->type); }
            out[i] = hold(&pre, out[i]);
            Node *k = dup(out[i]);
            if (tail) tail->next = k; else kept = k;
            tail = k;
        }
    }
    bytes->next = chain(out, na);
    Node *call = rcall(cx_low_fn(f, NEED_FN), ptr_to(ty_void), bytes);
    pre = cm(pre, set(rd(mem), pt(call, cp)));
    /* an operator new that may give 0; the one that only gives back its argument never does */
    int plainp = f->fn->nparams == 2 && !f->fn->cls && f->scope == cx_global && cx_is_ptr(f->fn->params->next->type);
    int maybe0 = (f->type->fq & FQ_NOEXCEPT) && !plainp;
    CxPlace p = at_ptr(mem);
    p.off = ck;
    if (n->a && ck) {
        /* in front of the array: how many objects, all of them in T[n][3] */
        unsigned long long per = 1;
        for (Type *x = el; x->kind == T_array; x = x->elem) per *= x->arr_len;
        e = set(pl_lv(moved(p, -8), ty_ulong), known == ~0ULL ? per == 1 ? rd(cnt) : bin(OP_MUL, rd(cnt), lit((long long)per, ty_ulong), ty_ulong) : lit((long long)(known * per), ty_ulong));
    }
    int cond = maybe0 && (n->b || n->c || e);
    if (cond) L.cond++;
    CxClean *dl = 0;
    if (n->default_case && (n->b || n->c)) {
        dl = push(CL_DELETE, p, el);
        dl->ehonly = 1;
        dl->call = n;
        dl->mem = mem;
        dl->args = kept;
        dl->cnt = n->a && known == ~0ULL ? cnt : 0;
    }
    if (!n->a) { if (n->b) e = cm(e, build(n->b, p)); }
    else {
        unsigned long long k = 0;
        CxClean *m0 = L.cl;
        if (n->c) { k = n->c->type->arr_len; e = cm(e, build(n->c, p)); if (known != ~0ULL && k) partly(p, n->c->type); }
        if (n->b && known != ~0ULL) {
            CxPlace r = moved(p, (long long)(k * sz));
            if (zero_init(n->b)) { if (known > k) e = cm(e, fill_zero(pl_adr(r, el), lit((long long)((known - k) * sz), ty_ulong))); }
            else e = cm(e, fill(n->b, el, r, known - k));
        } else if (n->b && zero_init(n->b) && !k) {
            e = cm(e, fill_zero(pl_adr(p, el), bin(OP_MUL, rd(cnt), lit(sz, ty_ulong), ty_ulong)));
        } else if (n->b) {
            /* from the k-th on, as many as there are */
            List l, b, *sv = L.out;
            l.head = l.tail = 0; b.head = b.tail = 0;
            CcSym *it = tmp(ptr_to(el)), *end = tmp(ptr_to(el));
            L.out = &l;
            put_e(set(rd(it), pl_adr(moved(p, (long long)(k * sz)), el)));
            put_e(set(rd(end), bin(OP_ADD, pl_adr(p, el), to(bin(OP_MUL, rd(cnt), lit(sz, ty_ulong), ty_ulong), ty_long), ptr_to(el))));
            CxClean *m = L.cl;
            if (dtor_of(el)) { CxClean *c = push(CL_ARR, p, el); c->end = it; c->ehonly = 1; }
            Node *w = nn(N_while, 0);
            w->a = bin(k ? OP_LT : OP_NE, rd(it), rd(end), ty_int);
            L.out = &b;
            put_e(full_build(n->b, at_ptr(it)));
            L.cl = m;
            put_e(set(rd(it), off(rd(it), sz, it->type)));
            w->b = block_of(&b);
            L.out = &l;
            put(w);
            L.out = sv;
            e = cm(e, sexpr(&l, 0, ty_void));
        }
        drop_gone(m0);
    }
    if (dl) drop(dl);
    if (cond) L.cond--;
    if (cond && e) e = when(bin(OP_NE, rd(mem), lit(0, cp), ty_int), e);
    Node *v = off(rd(mem), ck, n->type);
    if (maybe0 && ck) v = tern(bin(OP_NE, rd(mem), lit(0, cp), ty_int), v, lit(0, n->type), n->type);
    return cm(pre, cm(e, v));
}
static Node *ldtor(Node *n)
{
    Node *pre = 0, *p = val(n->a);
    CxSym *d = n->cs;
    if (!(n->cxf & CXF_VIRT)) return dtor_one(d, p, 0, -1);
    p = hold(&pre, p);
    Node *f = vslot(p, d->fn->vslot, cx_low_ftype(d, NEED_FN));
    return cm(pre, icall(f, ty_void, dup(p)));
}
static Node *ldelete(Node *n)
{
    Node *pre = 0, *p = hold(&pre, val(n->a)), *e;
    Type *t = n->a->type->ptr_to, *el = t, *cp = cptr();
    CxSym *od = n->cs, *d = n->b ? n->b->cs : 0;
    while (el->kind == T_array) el = el->elem;
    int vd = cx_is_void(t) || (cx_class_of(el) && !cx_class_of(el)->complete);
    uint32_t sz = vd ? 1 : cx_sizeof(t), al = vd ? 1 : cc64_align(t);
    el = plain(el);
    if (!n->op) {
        if (d && (n->cxf & CXF_VIRT) && !(n->cxf & CXF_QUAL))
            e = icall(vslot(p, d->fn->vslot + 1, cx_low_ftype(d, NEED_FN)), ty_void, dup(p));
        else if (d && (n->cxf & CXF_VIRT)) {
            /* ::delete: the whole object's address comes from the virtual table */
            Node *q = 0;
            Node *top = dr(off(dr(pt(dup(p), ptr_to(cp)), cp), -16, ptr_to(ty_long)), ty_long);
            Node *all = into(&q, bin(OP_ADD, pt(dup(p), cp), top, cp));
            e = cm(q, cm(icall(vslot(p, d->fn->vslot, cx_low_ftype(d, NEED_FN)), ty_void, dup(p)), del_call(od, all, lit(sz, ty_ulong), al)));
        } else {
            e = d ? dtor_one(d, dup(p), 0, -1) : 0;
            e = cm(e, del_call(od, dup(p), lit(sz, ty_ulong), al));
        }
    } else if (n->ival) {
        int ck = (int)n->ival;
        Node *q = 0;
        uint32_t es = cx_sizeof(el);
        Node *cnt = into(&q, dr(off(dup(p), -8, ptr_to(ty_ulong)), ty_ulong));
        e = q;
        if (d) {
            CcSym *it = tmp(ptr_to(el));
            e = cm(e, set(rd(it), bin(OP_ADD, pt(dup(p), it->type), to(bin(OP_MUL, dup(cnt), lit(es, ty_ulong), ty_ulong), ty_long), it->type)));
            e = cm(e, destroy_down(d, el, dup(p), it));
        }
        Node *bytes = bin(OP_ADD, bin(OP_MUL, dup(cnt), lit(es, ty_ulong), ty_ulong), lit(ck, ty_ulong), ty_ulong);
        e = cm(e, del_call(od, off(dup(p), -ck, cp), bytes, al));
    } else e = del_call(od, dup(p), lit(sz, ty_ulong), al);
    return cm(pre, when(bin(OP_NE, dup(p), lit(0, plain(p->type)), ty_int), e));
}
