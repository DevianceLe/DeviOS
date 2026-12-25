/* cxx_expr_op.c -- expressions with operators: names and members, argument lists, the composite pointer type,
 * binary and unary operators, assignment, ?:, casts. */
#include "cxx_expr.h"

/* ------------------------------------------------------------------ */
/* small makers */
Node *comma(Node *a, Node *b, Token *t)
{
    Node *n = cx_mk(N_comma, b->type, b->cat, t);
    n->a = a; n->b = b;
    return n;
}
Node *mkbin(int op, Node *a, Node *b, Type *ty, Token *t)
{
    Node *n = cx_mk(N_binop, ty, CAT_PR, t);
    n->op = op; n->a = a; n->b = b;
    return n;
}
Field *bitf(Node *n) { return cx_bitfield_of(n); }
/* a pointer to e can be moved.  A void * goes by bytes, as g++ and C have it */
static int steps(Type *e, Token *t)
{
    if (e->kind == T_void && cx_trap) { cx_err(t, "arithmetic on a pointer to 'void'"); return 0; }     /* only tried: the standard's answer */
    if (e->kind == T_void) return 1;
    if (e->kind == T_func) { cx_err(t, "arithmetic on a pointer to '%t'", e); return 0; }
    return cx_need_complete(e, t);
}
/* the value after the integral promotions */
Node *prom(Node *n)
{
    n = cx_rvalue(n);
    if (perr) return n;
    Type *t = n->type;
    if (cx_is_int(t) || (cx_is_enum(t) && !cx_is_scoped(t))) {
        Field *bf = bitf(n);
        if (bf && !cx_is_enum(t) && cc64_size(t) <= 4 && (bf->bit_width < 32 || !cx_unsigned(t))) return cx_cast(n, ty_int);
        return cx_cast(n, cx_promoted(t));
    }
    return n;
}
static int lit2(Node *a, Node *b) { return a->kind == N_intlit && b->kind == N_intlit; }

/* a op b for operands already of one type (shifts: each promoted); folded when both are
 * literals and nothing is wrong with it (what is, the evaluator reports) */
static Node *arith(int op, Node *a, Node *b, Type *ty, Token *t)
{
    int cmp = op >= OP_LT && op <= OP_NE;
    Type *rt = cmp ? ty_bool : ty;
    if (lit2(a, b) && !a->type->is_i128) {
        if (cx_is_flt(ty)) {
            if (cc64_is_flt(ty)) {
                Node *r = fbinop(op, a, b, ty, t);
                if (r->kind == N_intlit) {
                    r->type = rt; r->cat = CAT_PR;
                    if (!(op == OP_DIV && fp_iszero(fpk(ty), b->val64))) return r;
                }
            }
        } else {
            long long x = (long long)a->val64, y = (long long)b->val64, r = 0;
            unsigned long long ux = a->val64, uy = b->val64;
            int uns = cx_unsigned(ty), ok = 1, bits = (int)cc64_size(ty) * 8;
            switch (op) {
            case OP_ADD: r = (long long)(ux + uy); if (!uns && bits == 64) ok = !(((x ^ r) & (y ^ r)) < 0); break;
            case OP_SUB: r = (long long)(ux - uy); if (!uns && bits == 64) ok = !(((x ^ y) & (x ^ r)) < 0); break;
            case OP_MUL:
                r = (long long)(ux * uy);
                if (!uns && bits == 64) ok = x == 0 || ((x > -2147483648LL && x < 2147483648LL) && (y > -2147483648LL && y < 2147483648LL));
                break;
            case OP_DIV: case OP_MOD:
                if (!y || (!uns && y == -1)) { ok = y == -1 && x != -9223372036854775807LL - 1 && !(bits == 32 && x == -2147483648LL); if (ok) r = op == OP_DIV ? -x : 0; break; }
                if (uns) { unsigned long long rem, q = cc64_udiv(ux, uy, &rem); r = (long long)(op == OP_DIV ? q : rem); }
                else r = sdivmod(x, y, op == OP_MOD);
                break;
            case OP_BAND: r = x & y; break;
            case OP_BOR: r = x | y; break;
            case OP_XOR: r = x ^ y; break;
            case OP_SHL:
                if (y < 0 || y >= bits) { ok = 0; break; }
                r = (long long)(ux << y);
                if (!uns) ok = x >= 0 && (bits == 64 ? (r >> y) == x && r >= 0 : r <= 0xFFFFFFFFLL);
                if (cc_cxx >= 20 && y >= 0 && y < bits) ok = 1;
                if (ok) r = trunc_to(r, ty);
                break;
            case OP_SHR:
                if (y < 0 || y >= bits) { ok = 0; break; }
                r = uns ? (long long)(ux >> y) : x >> y;
                break;
            case OP_LT: r = uns ? ux < uy : x < y; break;
            case OP_LE: r = uns ? ux <= uy : x <= y; break;
            case OP_GT: r = uns ? ux > uy : x > y; break;
            case OP_GE: r = uns ? ux >= uy : x >= y; break;
            case OP_EQ: r = ux == uy; break;
            case OP_NE: r = ux != uy; break;
            default: ok = 0;
            }
            if (ok && !cmp && bits < 64 && op != OP_SHL) { long long q = trunc_to(r, ty); if (!uns && q != r) ok = 0; r = q; }
            if (ok) return cx_int(r, rt, t);
        }
    }
    return mkbin(op, a, b, rt, t);
}

/* ------------------------------------------------------------------ */
/* names */
Node *cx_this(Token *t)
{
    Type *ty = 0;
    if (cx_f && cx_f->thisv) ty = cx_f->thisv->type;
    else if (cx_uneval && cx_lambda_this()) ty = cx_lambda_this();
    else if (cx_f && cx_f->fn && !cx_uneval) {
        Node *n = cx_capture(0, t);
        if (n || perr) return n ? n : cx_zero(t);
    }
    if (!ty && cx_this_type) ty = ptr_to(cx_this_type);
    if (!ty) { cx_err(t, "'this' outside a non-static member function"); return cx_zero(t); }
    return cx_mk(N_cxthis, cx_setcv(ty, 0), CAT_PR, t);
}
static int have_this(void) { return (cx_f && cx_f->thisv) || (!cx_f && cx_this_type) || (cx_f && !cx_f->thisv && cx_can_capture_this()); }
static Type *this_class(void)
{
    if (cx_f && cx_f->thisv) return cx_f->thisv->type->ptr_to;
    if (cx_f && cx_can_capture_this()) return cx_lambda_this()->ptr_to;
    return cx_this_type;
}

Node *cx_var_ref(CxSym *v, Token *t)
{
    if ((v->fl & SF_LOCAL) && !cx_uneval && v->infn && v->infn != (cx_f ? cx_f->fn : 0)) {
        Node *c = cx_capture(v, t);
        if (perr) return cx_zero(t);
        if (c) return c;
        if ((cx_cv(v->type) & 1) && v->init && cx_eval_var(v)) {
            Node *k = cx_cval_node(v->cval, 0, cx_setcv(v->type, 0), t);
            if (k) return k;
        }
        cx_err(t, cx_in_lambda() ? "'%s' is not captured by the lambda" : "'%s' is an automatic variable of another function", v->name);
        return cx_zero(t);
    }
    if (cx_is_auto(v->type)) { cx_err(t, "'%s' is used before its type is deduced", v->name); return cx_zero(t); }
    Node *n = cx_mk(N_ident, cx_noref(v->type), CAT_LV, t);
    n->cs = v;
    n->name = v->name;
    return n;
}

Node *over_node(CxSet *s, const char *name, Token *t)
{
    Node *n = cx_mk(N_cxover, ty_void, CAT_LV, t);
    CxSet *c = (CxSet *)heap_alloc(sizeof(CxSet));
    *c = *s;
    n->sval = (const char *)(void *)c;
    n->name = name;
    return n;
}

/* obj.m for a member found in the class in (obj's class or a base of it) */
Node *cx_member(Node *obj, CxSym *m, CxClass *in, Token *t)
{
    CxSym *r = cx_strip_using(m);
    if (perr) return obj;
    if (r->kind == CS_ENUMC || r->kind == CS_VAR) {
        Node *v = r->kind == CS_VAR ? cx_var_ref(r, t) : cx_int(r->val, r->type, t);
        return cx_has_effects(obj) ? comma(obj, v, t) : v;
    }
    if (r->kind == CS_BIND) return r->init;
    if (r->kind != CS_FIELD) { cx_err(t, "'%s' is not a data member", m->name); return obj; }
    if (r->under) {
        /* a member of an anonymous union or struct */
        obj = cx_member(obj, r->under, in, t);
        if (perr) return obj;
        return cx_member(obj, r->enext, cx_class_of(obj->type), t);
    } else {
        CxClass *own = r->scope && r->scope->kind == SC_CLASS ? r->scope->sym->cls : in;
        if (obj->cat == CAT_PR) obj = cx_materialize(obj);
        if (own && own != cx_class_of(obj->type)) { obj = cx_to_base(obj, own, t, 1); if (perr) return obj; }       /* the name's own access was checked */
    }
    Type *ty = cx_noref(r->type);
    Node *n = cx_mk(N_member, ty, obj->cat == CAT_LV ? CAT_LV : CAT_XV, t);
    if (cx_is_ref(r->type)) n->cat = CAT_LV;
    else {
        int cv = cx_cv(obj->type);
        if (r->fl & SF_MUTABLE) cv &= ~1;
        n->type = cx_addcv(ty, cv);
    }
    n->a = obj;
    n->field = r->field;
    n->cs = r;
    n->name = r->name;
    return n;
}

Node *cx_ident(CxLook *lk, CxName *nm, Token *t)
{
    CxSym *s = lk->sym, *r = cx_strip_using(s);
    if (perr) return cx_zero(t);
    if (cx_look_amb(lk, nm->name, t)) return cx_zero(t);
    CxClass *naming = nm->cls ? nm->cls : lk->in;
    int pm = nm->scope && amp_at && amp_at == id_at;    /* &C::m */
    switch (r->kind) {
    case CS_ENUMC:
        if (naming && s->scope && s->scope->kind == SC_CLASS) cx_check_access(s, naming, 0, t);
        return cx_int(r->val, r->type, t);
    case CS_VAR:
        if (naming && r->scope && r->scope->kind == SC_CLASS) cx_check_access(s, naming, 0, t);
        return cx_var_ref(r, t);
    case CS_BIND: {
        if ((r->under && (r->under->fl & SF_LOCAL)) && !cx_uneval && r->under->infn && r->under->infn != (cx_f ? cx_f->fn : 0)) {
            Node *c = cx_capture(r, t);
            if (c || perr) return c ? c : cx_zero(t);
            cx_err(t, cx_in_lambda() ? "'%s' is not captured by the lambda" : "'%s' is an automatic variable of another function", r->name);
            return cx_zero(t);
        }
        Node *n = cx_copy(r->init);
        n->line = t->line; n->file = t->file;
        return n;
    }
    case CS_FIELD: {
        Node *obj;
        if (have_this() && cx_class_of(this_class()) && cx_derives(cx_class_of(this_class()), r->under ? lk->cls : r->scope->sym->cls)) {
            /* (*this).C::m */
            if (nm->cls && !cx_uneval && !pm && !cx_derives(cx_class_of(this_class()), nm->cls)) { cx_err(t, "'%y' is not a base of '%y'", nm->cls->sym, cx_class_of(this_class())->sym); return cx_zero(t); }
            Node *th = cx_this(t);
            if (perr) return cx_zero(t);
            obj = cx_lref(th, CAT_LV);
        } else if (cx_uneval) obj = cx_lref(cx_int(0, ptr_to(naming->type), t), CAT_LV);
        else if (pm) { amp_null = 1; obj = cx_lref(cx_int(0, ptr_to(naming->type), t), CAT_LV); }     /* &C::m */
        else { cx_err(t, "invalid use of the non-static data member '%s'", r->name); return cx_zero(t); }
        cx_check_access(s, naming, pm ? 0 : obj->type, t);
        Node *n = cx_member(obj, s, lk->cls, t);
        if (nm->scope && !perr) { n = cx_copy(n); n->cxf |= CXF_QUAL; }       /* &C::m makes a member pointer */
        return n;
    }
    case CS_FUNC: case CS_TMPL: {
        if (r->kind == CS_TMPL && !r->type && !lk->set.n) { cx_err(t, "the template '%s' without its arguments", r->name); return cx_zero(t); }
        CxSet set = lk->set;
        if (!set.n) cx_set_add(&set, s);
        set.targs = nm->targs;
        Node *n = over_node(&set, nm->name, t);
        if (nm->scope) n->cxf |= CXF_QUAL;
        if (lk->cls) {
            n->cxf |= CXF_NOADL;
            n->optype = naming->type;
            if (have_this() && cx_class_of(this_class()) && cx_derives(cx_class_of(this_class()), nm->cls ? nm->cls : lk->cls)) {
                int inst = 0;
                for (int i = 0; i < set.n; i++) { CxSym *f = cx_strip_using(set.v[i]); if (f->kind == CS_TMPL || !(f->fl & SF_STATIC)) inst = 1; }
                if (inst) {
                    Node *th = cx_this(t);
                    if (perr) return cx_zero(t);
                    n->a = cx_lref(th, CAT_LV);
                    n->cxf |= CXF_IMPLICIT;
                }
            }
        }
        return n;
    }
    case CS_NS: cx_err(t, "the namespace '%s' is no value", r->name); return cx_zero(t);
    default: cx_err(t, "the type '%s' is no value", r->name); return cx_zero(t);
    }
}

/* ------------------------------------------------------------------ */
/* arguments and lists */
Node *cx_init_clause(void)
{
    if (peek() == TOK_LBRACE) return cx_braced();
    return cx_assign();
}
Node *cx_args(TokenKind close)
{
    Node *head = 0, *tail = 0;
    int sg = cx_nogt;
    cx_nogt = 0;
    while (!perr && peek() != close) {
        CxExpand e;
        int x = cx_exp_begin(&e, 0), cnt = x ? e.n : 1;
        for (int i = 0; i < cnt && !perr; i++) {
            if (x) cx_exp_at(&e, i);
            Node *n = cx_init_clause();
            if (perr) break;
            n = cx_copy(n);
            if (tail) tail->next = n; else head = n;
            tail = n;
        }
        if (x) cx_exp_end(&e);
        else if (!perr && peek() == TOK_ELLIPSIS) cx_err(cur(), "'...' without a parameter pack in front of it");
        if (perr) break;
        if (!accept(TOK_COMMA)) break;
    }
    cx_nogt = sg;
    expect(close, close == TOK_RPAR ? ")" : close == TOK_RBRACK ? "]" : "}");
    return perr ? 0 : head;
}
Node *cx_braced(void)
{
    Token *t = cur();
    Node *head = 0, *tail = 0;
    int sg = cx_nogt;
    expect(TOK_LBRACE, "{");
    cx_nogt = 0;
    while (!perr && peek() != TOK_RBRACE) {
        Node *n;
        Token *dt = cur();
        if (peek() == TOK_DOT && peek_at(1) == TOK_IDENT) {
            P++;
            n = cx_mk(N_cxdesig, ty_void, CAT_PR, dt);
            n->name = cur()->text;
            P++;
            if (peek() == TOK_DOT || peek() == TOK_LBRACK) { cx_err(cur(), "nested designators are not C++"); break; }
            if (peek() == TOK_LBRACE) n->a = cx_braced();
            else { expect(TOK_ASSIGN, "="); if (perr) break; n->a = cx_init_clause(); }
        } else if (peek() == TOK_IDENT && peek_at(1) == TOK_COLON && peek_at(2) != TOK_COLON) {
            cx_err(dt, "the designator 'name:' is not C++");
            break;
        } else {
            CxExpand e;
            int x = cx_exp_begin(&e, 0), cnt = x ? e.n : 1;
            n = 0;
            for (int i = 0; i < cnt && !perr; i++) {
                if (n) { if (tail) tail->next = n; else head = n; tail = n; }
                if (x) cx_exp_at(&e, i);
                n = cx_init_clause();
                if (perr) break;
                n = cx_copy(n);
            }
            if (x) cx_exp_end(&e);
            else if (!perr && peek() == TOK_ELLIPSIS) cx_err(cur(), "'...' without a parameter pack in front of it");
            if (perr) break;
            if (!n) { if (!accept(TOK_COMMA)) break; continue; }
        }
        if (perr) break;
        if (tail) tail->next = n; else head = n;
        tail = n;
        if (!accept(TOK_COMMA)) break;
    }
    cx_nogt = sg;
    expect(TOK_RBRACE, "}");
    return cx_list_node(perr ? 0 : head, t);
}

/* ------------------------------------------------------------------ */
/* [expr.type]: the composite type of two pointers, 0 = none */
Type *cx_composite(Type *x, Type *y)
{
    if (cx_is_ptr(x) && cx_is_ptr(y)) {
        Type *p = x->ptr_to, *q = y->ptr_to;
        int cv = cx_cv(p) | cx_cv(q);
        if (cx_same_uq(p, q)) return p->kind == T_func ? cx_setcv(x, 0) : ptr_to(cx_setcv(p, cv));
        if (p->kind == T_void && q->kind != T_func) return ptr_to(cx_setcv(p, cv));
        if (q->kind == T_void && p->kind != T_func) return ptr_to(cx_setcv(q, cv));
        CxClass *c = cx_class_of(p), *d = cx_class_of(q);
        if (c && d) {
            cx_complete(p); cx_complete(q);
            if (cx_derives(c, d)) return ptr_to(cx_setcv(q, cv));
            if (cx_derives(d, c)) return ptr_to(cx_setcv(p, cv));
        }
        if (p->kind == T_func && q->kind == T_func && cx_same_fn(p, q) && cx_same(p->fret, q->fret)) return (p->fq & FQ_NOEXCEPT) ? cx_setcv(y, 0) : cx_setcv(x, 0);
        /* int ** and const int ** : const at every level */
        if (cx_is_ptr(p) && cx_is_ptr(q)) {
            Type *in = cx_composite(p, q);
            if (in) return ptr_to(cx_same(in, cx_setcv(p, 0)) && cx_same(in, cx_setcv(q, 0)) ? cx_setcv(in, cv) : cx_setcv(in, cv | 1));
        }
        return 0;
    }
    if (cx_is_memptr(x) && cx_is_memptr(y)) {
        CxClass *c = cx_class_of(x->mcls), *d = cx_class_of(y->mcls);
        if (!cx_same_uq(x->ptr_to, y->ptr_to) || !c || !d) return 0;
        Type *u = cx_setcv(x->ptr_to, cx_cv(x->ptr_to) | cx_cv(y->ptr_to));
        if (cx_derives(c, d)) return cx_memptr(x->mcls, u);
        if (cx_derives(d, c)) return cx_memptr(y->mcls, u);
        return 0;
    }
    if (cx_is_memfn(x) && cx_is_memfn(y)) {
        CxClass *c = cx_class_of(x->mcls), *d = cx_class_of(y->mcls);
        if (!cx_same_fn(x->ptr_to, y->ptr_to) || !cx_same(x->ptr_to->fret, y->ptr_to->fret) || !c || !d) return 0;
        Type *u = (x->ptr_to->fq & FQ_NOEXCEPT) ? y->ptr_to : x->ptr_to;
        if (cx_derives(c, d)) return cx_memptr(x->mcls, u);
        if (cx_derives(d, c)) return cx_memptr(y->mcls, u);
    }
    return 0;
}
/* 0 or a nullptr_t */
static int is_null_const(Node *a) { return NK(a) != N_cxover && (cx_is_nullptr(a->type) || (a->kind == N_intlit && (a->cxf & CXF_ZERO))); }
static Type *composite(Node *a, Node *b)
{
    Type *x = a->type, *y = b->type;
    int za = is_null_const(a), zb = is_null_const(b);
    if (za && zb) return ty_nullptr;
    if (za || zb) { Type *u = cx_setcv(za ? y : x, 0); return cx_is_ptr(u) || cx_is_memptr(u) || cx_is_memfn(u) ? u : 0; }
    return cx_composite(x, y);
}

static Node *bad_op(int op, Node *a, Node *b, Token *t)
{
    static const char *const nm[] = { "?", "+", "-", "*", "/", "%", "<", "<=", ">", ">=", "==", "!=", "&&", "||", "&", "|", "^", "<<", ">>" };
    if (perr) return a;
    if (NK(a) == N_cxover) cx_rvalue(a);
    if (!perr && NK(b) == N_cxover) cx_rvalue(b);
    if (!perr) cx_err(t, "no match for 'operator%s' (operand types are '%t' and '%t')", op == OP_CMP3 ? "<=>" : nm[op], a->type, b->type);
    return a;
}

/* std::strong_ordering and the others for a built-in <=> */
static Node *ordering(const char *what, Node *v, Token *t)
{
    CxLook lk;
    Type *ty = 0;
    if (cx_lookup_in(cx_std, cx_intern(what), &lk, 1)) ty = cx_sym_type(lk.sym);
    if (!ty || !cx_class_of(ty) || !cx_complete(ty)) { cx_err(t, "the type 'std::%s' of the result needs '#include <compare>'", what); return v; }
    CxSym *m = 0;
    for (CxSym *x = cx_class_of(ty)->members; x; x = x->mnext) if (x->kind == CS_FIELD) { m = x; break; }
    if (!m || cx_sizeof(ty) != 1) { cx_err(t, "'std::%s' is not made as the compiler expects it", what); return v; }
    Node *n = cx_mk(N_cxagg, cx_setcv(ty, 0), CAT_PR, t), *i = cx_mk(N_cxitem, m->type, CAT_PR, t);
    i->b = v;
    n->params = i;
    return n;
}

Node *cx_binop(int op, Node *a, Node *b, Token *t)
{
    if (perr) return a;
    if (cx_is_ilist(a) || cx_is_ilist(b)) { cx_err(t, "a braced list as an operand"); return a; }
    if (cx_udt(a) || cx_udt(b)) {
        int tok = op_tok(op);
        Node *r = cx_oper(tok, &a, &b, op == OP_SHL || op == OP_SHR || op == OP_LAND || op == OP_LOR ? CXF_ORDER : 0, t);
        if (r || perr) return r ? r : a;
    }
    if (op == OP_LAND || op == OP_LOR) {
        a = cx_to_bool(a, t);
        b = cx_to_bool(b, t);
        if (perr) return a;
        if (a->kind == N_intlit && b->kind == N_intlit) return cx_int(op == OP_LAND ? a->val64 && b->val64 : a->val64 || b->val64, ty_bool, t);
        return mkbin(op, a, b, ty_bool, t);
    }
    int cmp = (op >= OP_LT && op <= OP_NE) || op == OP_CMP3;
    int want = op == OP_MOD || op == OP_BAND || op == OP_BOR || op == OP_XOR || op == OP_SHL || op == OP_SHR ? 1 : op == OP_MUL || op == OP_DIV ? 2 : 3;
    if (cx_is_class(a->type) || cx_is_class(b->type)) return bad_op(op, a, b, t);
    if (op == OP_CMP3 && a->type->kind == T_array && b->type->kind == T_array) return bad_op(op, a, b, t);
    a = cx_rvalue(a); b = cx_rvalue(b);
    if (perr) return a;
    Type *x = a->type, *y = b->type;
    if (x->kind == T_void || y->kind == T_void) { cx_err(t, "a value of type 'void' is used"); return a; }
    int ax = cx_is_arith(x) || (cx_is_enum(x) && !cx_is_scoped(x)), ay = cx_is_arith(y) || (cx_is_enum(y) && !cx_is_scoped(y));
    if (op == OP_SHL || op == OP_SHR) {
        if (!ax || !ay || cx_is_flt(x) || cx_is_flt(y)) return bad_op(op, a, b, t);
        a = prom(a); b = prom(b);
        if (perr) return a;
        return arith(op, a, cx_cast(b, ty_int), a->type, t);
    }
    if (ax && ay && !(cx_is_nullptr(x) || cx_is_nullptr(y))) {
        if (want == 1 && (cx_is_flt(x) || cx_is_flt(y))) return bad_op(op, a, b, t);
        /* <=> ([expr.spaceship]): bool only with bool, an enum with its own kind or an integer */
        if (op == OP_CMP3 && (!x->is_bool != !y->is_bool || (cx_is_enum(x) && (cx_is_enum(y) ? !cx_same_uq(x, y) : cx_is_flt(y))) || (cx_is_enum(y) && cx_is_flt(x)))) return bad_op(op, a, b, t);
        a = prom(a); b = prom(b);
        if (perr) return a;
        Type *ct = cx_common(a->type, b->type);
        if (op == OP_CMP3) {
            /* ... and no narrowing but that of an integer to a floating-point type */
            for (int i = 0; i < 2; i++) {
                Node *n = i ? b : a;
                if (!(cx_is_int(n->type) && cx_is_flt(ct)) && cx_narrows(n, ct)) { cx_err(t, "a narrowing conversion from '%t' to '%t' for '<=>'", n->type, ct); return a; }
            }
            a = cx_cast(a, ct); b = cx_cast(b, ct);
            Node *v = mkbin(OP_CMP3, a, b, ty_schar, t);
            return perr ? a : ordering(cx_is_flt(ct) ? "partial_ordering" : "strong_ordering", v, t);
        }
        a = cx_cast(a, ct); b = cx_cast(b, ct);
        if (perr) return a;
        if ((op == OP_DIV || op == OP_MOD) && ct->is_i128) { cx_err(t, "division of 128-bit integers is not supported"); return a; }
        return arith(op, a, b, ct, t);
    }
    if (cx_is_scoped(x) && cx_same_uq(x, y) && cmp) {
        Type *u = cx_promoted(cx_enum_under(x));
        a = cx_cast(a, u); b = cx_cast(b, u);
        if (op == OP_CMP3) return ordering("strong_ordering", mkbin(OP_CMP3, a, b, ty_schar, t), t);
        return arith(op, a, b, u, t);
    }
    int px = cx_is_ptr(x), py = cx_is_ptr(y);
    if ((op == OP_ADD && ((px && ay && !cx_is_flt(y)) || (py && ax && !cx_is_flt(x)))) || (op == OP_SUB && px && ay && !cx_is_flt(y))) {
        if (!px) { Node *s = a; a = b; b = s; }
        Type *e = a->type->ptr_to;
        if (e->kind == T_void && cx_is_enum(b->type)) return bad_op(op, a, b, t);         /* g++'s extension is one for numbers only */
        if (!steps(e, t)) return a;
        Node *n = mkbin(op, a, cx_cast(prom(b), ty_long), a->type, t);
        n->cxf2 = 1;
        return n;
    }
    if (op == OP_SUB && px && py) {
        if (!cx_same_uq(x->ptr_to, y->ptr_to) || x->ptr_to->kind == T_void) return bad_op(op, a, b, t);
        if (!steps(x->ptr_to, t)) return a;
        Node *n = mkbin(OP_SUB, a, b, ty_long, t);
        n->cxf2 = 1;
        return n;
    }
    if (cmp) {
        Type *c = composite(a, b);
        if (!c || ((cx_is_memptr(c) || cx_is_memfn(c)) && op != OP_EQ && op != OP_NE)) {
            if (px && py && !c) cx_err(t, "comparison of the distinct pointer types '%t' and '%t'", x, y);
            return bad_op(op, a, b, t);
        }
        if (cx_is_nullptr(c)) {
            if (op != OP_EQ && op != OP_NE) return bad_op(op, a, b, t);
            Node *r = cx_int(op == OP_EQ, ty_bool, t);
            if (cx_has_effects(b)) r = comma(b, r, t);
            if (cx_has_effects(a)) r = comma(a, r, t);
            return r;
        }
        /* the order of a pointer and a null pointer constant: there is none */
        if (op != OP_EQ && op != OP_NE && !(px && py)) return bad_op(op, a, b, t);
        if (op == OP_CMP3 && c->kind == T_ptr && c->ptr_to->kind == T_func) return bad_op(op, a, b, t);     /* functions have no order */
        a = cx_conv_scalar(a, c); b = cx_conv_scalar(b, c);
        if (perr) return a;
        if (op == OP_CMP3) return ordering("strong_ordering", mkbin(OP_CMP3, a, b, ty_schar, t), t);
        return mkbin(op, a, b, ty_bool, t);
    }
    return bad_op(op, a, b, t);
}

/* ------------------------------------------------------------------ */
/* assignment, ++ and -- */
static int modifiable(Node *a, Token *t)
{
    if (a->cat != CAT_LV) { cx_err(t, "an lvalue is needed as the left operand of an assignment"); return 0; }
    if (cx_cv(a->type) & 1) {
        if (a->cs && a->cs->name && a->kind != N_deref) cx_err(t, "assignment to the read-only %s '%s'", a->cs->kind == CS_FIELD ? "member" : "variable", a->cs->name);
        else cx_err(t, "assignment to a read-only place of type '%t'", a->type);
        return 0;
    }
    if (a->type->kind == T_array) { cx_err(t, "an array cannot be assigned to"); return 0; }
    if (a->type->kind == T_func) { cx_err(t, "a function cannot be assigned to"); return 0; }
    return 1;
}
Node *cx_assign_op(int op, Node *a, Node *b, Token *t)
{
    if (perr) return a;
    if (cx_is_ilist(a)) { cx_err(t, "a braced list is no place to assign to"); return a; }
    if (NK(a) == N_cxover && (op == OP_ASSIGN || !cx_udt(b))) { cx_err(t, "a function cannot be assigned to"); return a; }
    if (NK(a) == N_cxover || cx_is_class(a->type) || (op != OP_ASSIGN && (cx_is_enum(a->type) || cx_udt(b)))) {
        if (cx_is_class(a->type) && !cx_need_complete(a->type, t)) return a;
        Node *r = cx_oper(opassign_tok(op), &a, &b, CXF_RORDER, t);
        if (perr) return a;
        if (r) {
            CxSym *f = r->cs;
            if (op == OP_ASSIGN && r->kind == N_call && f && (f->fl & SF_TRIVIAL) && r->params && r->params->next) {
                /* a trivial assignment: the bytes */
                Node *n = cx_mk(N_assign, r->type, CAT_LV, t);
                n->op = OP_ASSIGN;
                n->a = cx_lref(r->params, CAT_LV);
                n->b = cx_lref(cx_copy(r->params->next), CAT_LV);
                n->cs = f;
                return n;
            }
            return r;
        }
        if (NK(a) == N_cxover) { cx_err(t, "a function cannot be assigned to"); return a; }
        if (cx_is_class(a->type)) {
            if (op == OP_ASSIGN) {
                CxSet s;
                CxIcs *ics;
                cx_op_set(TOK_ASSIGN, a, b, &s, 1);
                Node *x = cx_copy(b);
                x->next = 0;
                cx_resolve(&s, a, x, 0, &ics, t, "operator=");
                if (!perr) cx_err(t, "no match for 'operator=' for '%t'", a->type);
            } else {
                cx_err(t, "no match for 'operator%s' (operand types are '%t' and '%t')", cx_opname(opassign_tok(op)) + 8, a->type, cx_is_ilist(b) ? ty_void : b->type);
            }
            return a;
        }
    }
    if (!modifiable(a, t)) return a;
    Node *n = cx_mk(N_assign, a->type, CAT_LV, t);
    n->op = op;
    n->a = a;
    if (op == OP_ASSIGN) {
        n->b = cx_is_ilist(b) ? cx_list_init(cx_setcv(a->type, 0), b, 1, t) : cx_convert(b, cx_setcv(a->type, 0), 0, t);
        return n;
    }
    if (cx_udt(b) && cx_is_class(b->type)) return bad_op(op, a, b, t);
    b = cx_rvalue(b);
    if (perr) return a;
    Type *x = a->type;
    if (cx_is_ptr(x)) {
        if ((op != OP_ADD && op != OP_SUB) || !(cx_is_int(b->type) || (cx_is_enum(b->type) && !cx_is_scoped(b->type)))) return bad_op(op, a, b, t);
        if (x->ptr_to->kind == T_void && cx_is_enum(b->type)) return bad_op(op, a, b, t);
        if (!steps(x->ptr_to, t)) return a;
        n->b = cx_cast(prom(b), ty_long);
        n->optype = cx_setcv(x, 0);
        n->cxf2 = 1;
        return n;
    }
    if (!cx_is_arith(x) || !(cx_is_arith(b->type) || (cx_is_enum(b->type) && !cx_is_scoped(b->type)))) return bad_op(op, a, b, t);
    int integral = op == OP_MOD || op == OP_BAND || op == OP_BOR || op == OP_XOR || op == OP_SHL || op == OP_SHR;
    if (integral && (cx_is_flt(x) || cx_is_flt(b->type))) return bad_op(op, a, b, t);
    b = prom(b);
    if (perr) return a;
    if (op == OP_SHL || op == OP_SHR) { n->optype = cx_promoted(x); n->b = cx_cast(b, ty_int); return n; }
    Type *pt = cx_promoted(x);
    Field *bf = bitf(a);
    if (bf && cc64_size(x) <= 4 && (bf->bit_width < 32 || !cx_unsigned(x))) pt = ty_int;
    n->optype = cx_common(pt, b->type);
    if ((op == OP_DIV || op == OP_MOD) && n->optype->is_i128) { cx_err(t, "division of 128-bit integers is not supported"); return a; }
    n->b = cx_cast(b, n->optype);
    return n;
}

static Node *incdec(Node *a, TokenKind k, int post, Token *t)
{
    if (perr) return a;
    if (cx_udt(a)) {
        Node *z = post ? cx_zero(t) : 0;
        Node *r = cx_oper(k, &a, post ? &z : 0, 0, t);
        if (r || perr) return r ? r : a;
        if (cx_is_class(a->type)) { cx_err(t, "no 'operator%s' for the type '%t'", k == TOK_INC ? "++" : "--", a->type); return a; }
    }
    if (NK(a) == N_cxover) { cx_err(t, "'%s' on a function", k == TOK_INC ? "++" : "--"); return a; }
    if (!modifiable(a, t)) return a;
    Type *x = a->type;
    if (x->is_bool) { cx_err(t, "'%s' on a 'bool'", k == TOK_INC ? "++" : "--"); return a; }
    if (!cx_is_arith(x) && !cx_is_ptr(x)) { cx_err(t, "'%s' on the type '%t'", k == TOK_INC ? "++" : "--", x); return a; }
    if (cx_is_ptr(x)) {
        if (!steps(x->ptr_to, t)) return a;
    }
    Node *n = cx_mk(post ? N_postinc : N_preinc, post ? cx_setcv(x, 0) : x, post ? CAT_PR : CAT_LV, t);
    n->op = k == TOK_INC ? OP_ADD : OP_SUB;
    n->a = a;
    n->ival = 1;
    n->cxf2 = 1;
    return n;
}

Node *cx_deref(Node *p, Token *t)
{
    if (perr) return p;
    p = cx_rvalue(p);
    if (perr) return p;
    if (!cx_is_ptr(p->type)) { cx_err(t, "'*' on the type '%t'", p->type); return p; }
    if (p->type->ptr_to->kind == T_void) { cx_err(t, "'*' on a pointer to 'void'"); return p; }
    if (p->kind == N_cast && p->a->type->kind == T_func) return p->a;
    if (p->kind == N_addr) return cx_lref(p, CAT_LV);
    Node *n = cx_mk(N_deref, p->type->ptr_to, CAT_LV, t);
    n->a = p;
    return n;
}

Node *cx_unop(TokenKind k, Node *a, Token *t, int post)
{
    if (perr) return a;
    if (cx_is_ilist(a)) { cx_err(t, "a braced list as an operand"); return a; }
    if (k == TOK_INC || k == TOK_DEC) return incdec(a, k, post, t);
    if (cx_udt(a)) {
        Node *r = cx_oper(k, &a, 0, 0, t);
        if (r || perr) return r ? r : a;
    }
    switch (k) {
    case TOK_BANG:
        a = cx_to_bool(a, t);
        if (perr) return a;
        if (a->kind == N_intlit) return cx_int(!a->val64, ty_bool, t);
        { Node *n = cx_mk(N_unop, ty_bool, CAT_PR, t); n->op = U_LNOT; n->a = a; return n; }
    case TOK_AMP: {
        if (NK(a) == N_cxover) {
            Node *n = cx_copy(a);
            n->op = 1;
            if (!(n->cxf & CXF_QUAL)) {
                CxSet *s = NSET(n);
                int mem = 0;
                for (int i = 0; i < s->n; i++) { CxSym *f = cx_strip_using(s->v[i]); if (f->kind == CS_FUNC && f->fn->cls && !(f->fl & SF_STATIC)) mem = 1; }
                if (mem && s->n == 1) { cx_err(t, "'&' of a member function needs its class: '&%y'", cx_strip_using(s->v[0])); return a; }
            }
            if (NSET(n)->n == 1) {
                CxSym *f = cx_strip_using(NSET(n)->v[0]);
                if (f->kind == CS_FUNC && f->fn->cls && !(f->fl & SF_STATIC) && n->optype) cx_check_access(NSET(n)->v[0], cx_class_of(n->optype), 0, t);
            }
            return n;
        }
        if (a->kind == N_member && (a->cxf & CXF_QUAL) && !(a->cxf & CXF_PAREN) && a->cs && a->cs->kind == CS_FIELD) {
            /* &C::m: a pointer to member */
            CxSym *m = a->cs;
            CxClass *c = m->scope && m->scope->kind == SC_CLASS ? m->scope->sym->cls : cx_class_of(a->a->type);
            uint32_t off = m->field->offset;
            if (m->field->is_bitfield) { cx_err(t, "the address of a bit-field"); return a; }
            if (cx_is_ref(m->type)) { cx_err(t, "a pointer to the reference member '%s'", m->name); return a; }
            for (Node *o = a->a; m->under || (o && o->kind == N_member && !o->cs->name); o = o->a) {
                if (!o || o->kind != N_member) break;
                off += o->field->offset;
                m = o->cs;
                c = m->scope && m->scope->kind == SC_CLASS ? m->scope->sym->cls : c;
            }
            return cx_int(off, cx_memptr(c->type, a->cs->type), t);
        }
        if (a->type->kind == T_func) return cx_rvalue(a);
        if (a->cat != CAT_LV) { cx_err(t, "'&' needs an lvalue"); return a; }
        if (bitf(a)) { cx_err(t, "the address of a bit-field"); return a; }
        return cx_addr_of(a);
    }
    case TOK_STAR:
        return cx_deref(a, t);
    case TOK_PLUS: case TOK_MINUS: case TOK_TILDE: {
        if (cx_udt(a) && cx_is_class(a->type)) { cx_err(t, "no match for 'operator%s' (the operand type is '%t')", k == TOK_PLUS ? "+" : k == TOK_MINUS ? "-" : "~", a->type); return a; }
        a = prom(a);
        if (perr) return a;
        if (k == TOK_PLUS && cx_is_ptr(a->type)) return a;
        if (!cx_is_arith(a->type) || (k == TOK_TILDE && cx_is_flt(a->type))) { cx_err(t, "'%s' on the type '%t'", k == TOK_PLUS ? "+" : k == TOK_MINUS ? "-" : "~", a->type); return a; }
        if (k == TOK_PLUS) { if (a->cxf & CXF_ZERO) { a = cx_copy(a); a->cxf &= (uint16_t)~CXF_ZERO; } return a; }
        if (a->kind == N_intlit && !a->type->is_i128) {
            if (cx_is_flt(a->type)) return new_fltlit(fp_neg(fpk(a->type), a->val64), a->type, a);
            long long v = (long long)a->val64;
            if (k == TOK_TILDE) return cx_int(trunc_to(~v, a->type), a->type, t);
            long long r = trunc_to((long long)(0 - (unsigned long long)v), a->type);
            if (cx_unsigned(a->type) || r != v || !v) return cx_int(r, a->type, t);
        }
        Node *n = cx_mk(N_unop, a->type, CAT_PR, t);
        n->op = k == TOK_MINUS ? U_NEG : U_BNOT;
        n->a = a;
        return n;
    }
    default: break;
    }
    cx_err(t, "bad operator");
    return a;
}

Node *cx_subscript(Node *a, Node *i, Token *t)
{
    if (perr) return a;
    if ((cx_udt(a) && cx_is_class(a->type)) || (cx_udt(i) && cx_is_class(i->type))) {
        Node *r = cx_oper(TOK_LBRACK, &a, &i, CXF_ORDER, t);
        if (r || perr) return r ? r : a;
        if (cx_is_class(i->type) && !cx_is_class(a->type)) { cx_err(t, "a subscript of type '%t'", i->type); return a; }
        if (cx_is_class(a->type)) { cx_err(t, "no 'operator[]' for the type '%t'", a->type); return a; }
    }
    if (cx_is_ilist(i)) { cx_err(t, "a braced list as a subscript"); return a; }
    int swap = cx_is_ptr(i->type) || i->type->kind == T_array;
    if (swap) { Node *s = a; a = i; i = s; }
    if (cx_is_scoped(i->type)) { cx_err(t, "a subscript of type '%t'", i->type); return a; }
    if (cx_is_enum(i->type)) i = prom(i);               /* no operator+ of the user's is asked */
    if (a->type->kind == T_array) {
        /* the element of an array: a glvalue of the array's category */
        int cat = a->cat == CAT_LV ? CAT_LV : CAT_XV;
        Node *p = cx_binop(OP_ADD, a, i, t);
        if (perr) return a;
        if (swap && p->kind == N_binop) p->cxf |= CXF_RORDER;
        Node *n = cx_mk(N_deref, p->type->ptr_to, cat, t);
        n->a = p;
        return n;
    }
    Node *q = cx_rvalue(a);
    if (perr) return a;
    if (!cx_is_ptr(q->type)) { cx_err(t, "a subscript on the type '%t'", a->type); return a; }
    q = cx_binop(OP_ADD, q, i, t);
    if (swap && !perr && q->kind == N_binop) q->cxf |= CXF_RORDER;       /* 1[p]: the 1 comes first */
    return cx_deref(q, t);
}

/* ------------------------------------------------------------------ */
/* ?: */
static Node *tern(Node *c, Node *a, Node *b, Type *ty, int cat, Token *t)
{
    Node *n = cx_mk(N_ternary, ty, cat, t);
    n->a = c; n->b = a; n->c = b;
    return n;
}
/* can a be converted to match b ([expr.cond]/4)?  *to = the target */
/* can a become what b is?  2: yes, but it is ambiguous how */
static int cond_target(Node *a, Node *b, Type **to)
{
    CxIcs ic;
    if (b->cat != CAT_PR) {
        /* a reference bound to an object of the same kind that is there already, not to a value */
        *to = cx_ref(b->type, b->cat == CAT_XV);
        ic = cx_ics(a, *to, 0);
        if (ic.kind && !ic.temp && !ic.ambig && (ic.kind == IC_USER ? ic.conv && ic.conv->type->fret->cx == (*to)->cx : a->cat == b->cat)) return 1;
    }
    CxClass *x = cx_class_of(a->type), *y = cx_class_of(b->type);
    if (x && y && (x == y || (cx_complete(a->type), cx_derives(x, y)))) {
        if (cx_cv(a->type) & ~cx_cv(b->type)) return 0;
        *to = b->type;
        return cx_can_convert(a, cx_setcv(b->type, 0), 0);
    }
    if (x && y && (cx_complete(b->type), cx_derives(y, x))) return 0;
    *to = b->type->kind == T_array ? ptr_to(b->type->elem) : b->type->kind == T_func ? ptr_to(b->type) : y ? b->type : cx_setcv(b->type, 0);
    ic = cx_ics(a, cx_setcv(*to, 0), 0);
    return ic.kind ? ic.ambig ? 2 : 1 : 0;
}
Node *cond_op(Node *c, Node *a, Node *b, Token *t)
{
    if (NK(a) == N_cxthrow || NK(b) == N_cxthrow) {
        if (NK(a) == N_cxthrow && NK(b) == N_cxthrow) return tern(c, a, b, ty_void, CAT_PR, t);
        Node *v = NK(a) == N_cxthrow ? b : a;
        if (NK(v) == N_cxover || (v->type->kind == T_array || v->type->kind == T_func)) v = cx_rvalue(v);
        if (perr) return a;
        return tern(c, NK(a) == N_cxthrow ? a : v, NK(a) == N_cxthrow ? v : b, v->type, v->cat, t);
    }
    /* the other operand does not choose from several functions ([over.over]) */
    if (NK(a) == N_cxover) a = one_function(a);
    if (!perr && NK(b) == N_cxover) b = one_function(b);
    if (perr) return a;
    if (a->type->kind == T_void || b->type->kind == T_void) {
        if (a->type->kind != b->type->kind) { cx_err(t, "'?:' with a value and 'void'"); return a; }
        return tern(c, a, b, ty_void, CAT_PR, t);
    }
    if (!cx_same(a->type, b->type) && (cx_is_class(a->type) || cx_is_class(b->type))) {
        Type *ta = 0, *tb = 0;
        int ka = cond_target(a, b, &ta), kb = cond_target(b, a, &tb);
        if (perr) return a;
        if (ka && kb) { cx_err(t, "the operands of '?:' have the types '%t' and '%t', each convertible to the other", a->type, b->type); return a; }
        if (ka == 2 || kb == 2) { cx_err(t, "'?:': the conversion from '%t' to '%t' is ambiguous", ka ? a->type : b->type, ka ? ta : tb); return a; }
        if (ka) { int r = cx_is_ref(ta); int cat = b->cat; a = cx_convert(a, r ? ta : cx_setcv(ta, 0), 0, t); if (r && !perr) a = cx_lref(a, cat); }
        else if (kb) { int r = cx_is_ref(tb); int cat = a->cat; b = cx_convert(b, r ? tb : cx_setcv(tb, 0), 0, t); if (r && !perr) b = cx_lref(b, cat); }
        if (perr) return a;
    } else if (!cx_same(a->type, b->type) && a->cat == b->cat && a->cat != CAT_PR && cx_same_uq(a->type, b->type)) {
        /* the same but for cv: the more qualified one, when it holds the other */
        int x = cx_cv(a->type), y = cx_cv(b->type);
        if (!(x & ~y)) { a = cx_copy(a); a->type = b->type; }
        else if (!(y & ~x)) { b = cx_copy(b); b->type = a->type; }
    }
    if (a->cat != CAT_PR && a->cat == b->cat && cx_same(a->type, b->type) && !(bitf(a) || bitf(b))) return tern(c, a, b, a->type, a->cat, t);
    if (cx_is_class(a->type) || cx_is_class(b->type)) {
        if (cx_class_of(a->type) != cx_class_of(b->type)) {
            cx_oper(TOK_QUESTION, &a, &b, 0, t);
            if (perr) return a;
            if (cx_is_class(a->type) || cx_is_class(b->type)) { cx_err(t, "the operands of '?:' have the different types '%t' and '%t'", a->type, b->type); return a; }
        } else {
            /* a value of class type keeps its const */
            Type *u = cx_setcv(a->type, 0);
            int x = cx_cv(a->type), y = cx_cv(b->type);
            if ((x & ~y) && (y & ~x)) { cx_err(t, "the operands of '?:' have the different types '%t' and '%t'", a->type, b->type); return a; }
            a = cx_class_copy(a, u, t);
            b = cx_class_copy(b, u, t);
            return tern(c, a, b, cx_setcv(u, x | y), CAT_PR, t);
        }
    }
    a = cx_rvalue(a); b = cx_rvalue(b);
    if (perr) return a;
    Type *x = a->type, *y = b->type, *r = 0;
    if (cx_same(x, y)) r = x;
    else if ((cx_is_arith(x) || (cx_is_enum(x) && !cx_is_scoped(x))) && (cx_is_arith(y) || (cx_is_enum(y) && !cx_is_scoped(y)))) {
        if (cx_is_ptr(x)) r = 0;
        else { r = cx_common(prom(a)->type, prom(b)->type); }
        if ((cx_is_nullptr(x) || cx_is_nullptr(y))) r = 0;
    }
    if (!r) r = composite(a, b);
    if (!r) { cx_err(t, "the operands of '?:' have the different types '%t' and '%t'", x, y); return a; }
    a = cx_conv_scalar(a, r); b = cx_conv_scalar(b, r);
    if (perr) return a;
    if (c->kind == N_intlit) return c->val64 ? a : b;
    return tern(c, a, b, r, CAT_PR, t);
}

/* ------------------------------------------------------------------ */
/* casts */
static Node *finish_cast(Node *addr, Type *to)
{
    return cx_lref(addr, to->cx == CX_LREF || to->ptr_to->kind == T_func ? CAT_LV : CAT_XV);
}
/* does a cast from f to t cast away const or volatile ([expr.const.cast]/8)?  Level by level, as deep as both go: each
 * keeps what it has, and behind a level that gets more every one but the first has to be const */
static int drops_cv(Type *f, Type *t)
{
    for (int allconst = 1, below = 0, lvl = 0;;) {
        int af = f->kind == T_array, at = t->kind == T_array;
        if (!(cx_is_ptr(f) || cx_is_memptr(f) || af) || !(cx_is_ptr(t) || cx_is_memptr(t) || at)) return 0;
        f = af ? f->elem : f->ptr_to;
        t = at ? t->elem : t->ptr_to;
        if (lvl++ == 0 && (f->kind == T_func || t->kind == T_func)) return 0;
        /* const for an array is const for its elements */
        if (f->kind == T_array) { below |= cx_cv(t); continue; }
        int a = cx_cv(f), b = cx_cv(t) | below;
        if ((a & ~b) || (a != b && !allconst)) return 1;
        if (!(b & 1)) allconst = 0;
        below = 0;
    }
}
Node *const_cast_(Node *n, Type *to, Token *t, int quiet)
{
    if (cx_is_ref(to)) {
        Type *x = to->ptr_to;
        if (!cx_similar(n->type, x) || (to->cx == CX_LREF && n->cat != CAT_LV) || x->kind == T_func || bitf(n) || (n->cat == CAT_PR && !cx_is_class(x) && x->kind != T_array)) { if (!quiet) cx_err(t, "const_cast from '%t' to '%t'", n->type, to); return 0; }
        Node *a = cx_addr_of(n->cat == CAT_PR ? cx_materialize(n) : n), *c = cx_mk(N_cast, ptr_to(x), CAT_PR, t);
        c->a = a;
        return finish_cast(c, to);
    }
    Node *v = cx_rvalue(n);
    if (perr) return 0;
    if ((!cx_is_ptr(to) && !cx_is_memptr(to)) || !cx_similar(v->type, to) || (cx_is_ptr(to) && to->ptr_to->kind == T_func)) { if (!quiet) cx_err(t, "const_cast from '%t' to '%t'", n->type, to); return 0; }
    return cx_cast(v, to);
}
Node *reinterpret_(Node *n, Type *to, Token *t, int quiet, int cstyle)
{
    if (cx_is_ref(to)) {
        Type *x = to->ptr_to;
        if (NK(n) == N_cxover) n = one_function(n);
        if (perr) return 0;
        if (n->cat == CAT_PR || bitf(n)) { if (!quiet) cx_err(t, "reinterpret_cast from an rvalue of type '%t' to '%t'", n->type, to); return 0; }
        if (!cstyle && drops_cv(ptr_to(n->type), ptr_to(x))) { if (!quiet) cx_err(t, "reinterpret_cast from '%t' to '%t' casts away qualifiers", n->type, to); return 0; }
        Node *c = cx_mk(N_cast, ptr_to(x), CAT_PR, t);
        c->a = n->type->kind == T_func ? cx_rvalue(n) : cx_addr_of(n);
        return finish_cast(c, to);
    }
    if (NK(n) == N_cxover && (cx_is_ptr(to) || cx_is_int(to))) { n = cx_rvalue(n); if (perr) return 0; }
    Node *v = cx_rvalue(n);
    if (perr) return 0;
    Type *f = v->type, *u = cx_setcv(to, 0);
    int ok = 0;
    if (cx_is_ptr(f) && cx_is_int(u) && !u->is_bool) { ok = cc64_size(u) >= 8; if (!ok) { if (!quiet) cx_err(t, "the cast from '%t' to '%t' loses bits", f, to); return 0; } }
    else if (cx_is_nullptr(f) && cx_is_int(u) && cc64_size(u) >= 8) ok = 1;
    else if ((cx_is_int(f) || cx_is_enum(f)) && cx_is_ptr(u)) ok = 1;
    else if (cx_is_ptr(f) && cx_is_ptr(u)) ok = 1;
    else if (cx_is_memptr(f) && cx_is_memptr(u)) ok = 1;
    else if (cx_is_memfn(f) && cx_is_memfn(u)) ok = 1;
    else if (cx_same_uq(f, u) && (cx_is_int(f) || cx_is_enum(f))) ok = 1;
    if (ok && !cstyle && drops_cv(f, u)) { if (!quiet) cx_err(t, "reinterpret_cast from '%t' to '%t' casts away qualifiers", f, to); return 0; }
    if (!ok) { if (!quiet) cx_err(t, "invalid cast from '%t' to '%t'", f, to); return 0; }
    if (cx_same(f, u)) return v;
    if (cx_is_int(f) && cx_is_ptr(u)) v = cx_cast(v, cx_unsigned(f) ? ty_ulong : ty_long);
    return cx_cast(v, u);
}

static Node *static_cast_(Node *n, Type *to, Token *t, int how);

/* what a cast gives is a value of its type, no longer a bit-field that is promoted by its width */
static Node *no_bitfield(Node *n)
{
    if (perr || n->cat != CAT_PR || !cx_bitfield_of(n)) return n;
    Node *c = cx_mk(N_cast, n->type, CAT_PR, cx_tok(n));
    c->a = n;
    return c;
}
Node *cx_static_cast(Node *n, Type *to, Token *t, int how)
{
    int sv = cx_any_base;
    if (how) cx_any_base = 1;           /* C's cast goes to an inaccessible base, too */
    n = no_bitfield(static_cast_(n, to, t, how));
    cx_any_base = sv;
    return n;
}
/* how: 0 static_cast, 1 a cast in C's style or T(x) */
static Node *static_cast_(Node *n, Type *to, Token *t, int how)
{
    int fl = CF_EXPLICIT | (how ? CF_CSTYLE : 0);
    if (perr) return n;
    if (cx_is_void(to)) {
        if (NK(n) == N_cxover) { n = cx_rvalue(n); if (perr) return n; }
        Node *c = cx_mk(N_cast, ty_void, CAT_PR, t);
        c->a = n->cat == CAT_PR && cx_is_class(n->type) ? cx_materialize(n) : n;
        return c;
    }
    if (cx_is_ilist(n)) { cx_err(t, "a cast of a braced list"); return n; }
    if (cx_is_auto(to)) { to = cx_auto_from(to, n, t, 0); if (perr) return n; }
    if (cx_is_ref(to)) {
        Type *x = to->ptr_to;
        CxClass *d = cx_class_of(x), *b = NK(n) != N_cxover ? cx_class_of(n->type) : 0;
        if (b && d && b != d && cx_complete(x) && cx_complete(n->type) && cx_derives(d, b) && (n->cat == CAT_LV || (to->cx == CX_RREF))) {
            /* down to a derived class */
            if (!how && (cx_cv(n->type) & ~cx_cv(x))) { cx_err(t, "static_cast from '%t' to '%t' casts away qualifiers", n->type, to); return n; }
            Node *r = cx_to_derived(n, d, t);
            if (perr) return n;
            Node *a = cx_addr_of(r);
            a = cx_copy(a); a->type = ptr_to(x);
            return finish_cast(a, to);
        }
        /* a bit-field: its value ([expr.static.cast]/3) */
        if (to->cx == CX_RREF && NK(n) != N_cxover && n->cat != CAT_PR && bitf(n) && cx_ref_binds(x, n->type)) { n = cx_rvalue(n); if (perr) return n; }
        if (to->cx == CX_RREF && NK(n) != N_cxover && n->cat != CAT_PR && cx_ref_binds(x, n->type)) {
            /* an lvalue as an xvalue */
            if (n->type->kind == T_func) return n;
            Node *a = cx_addr_of(cx_class_of(x) ? cx_to_base(n, cx_class_of(x), t, how) : n);
            if (perr) return n;
            if (!cx_same(a->type->ptr_to, x)) { a = cx_copy(a); if (a->kind != N_addr) { Node *c = cx_mk(N_cast, ptr_to(x), CAT_PR, t); c->a = a; a = c; } else a->type = ptr_to(x); }
            Node *r = cx_lref(a, CAT_XV);
            if (r == a->a) r = cx_copy(r);
            r->cxf |= CXF_PAREN;
            return r;
        }
        CxIcs ic = cx_ics(n, to, fl);
        if (perr) return n;
        if (ic.kind && !ic.ambig) { Node *a = cx_apply(n, to, &ic, fl, t); return perr ? n : finish_cast(a, to); }        /* a temporary, too: (const long &)i is a long of its own */
        if (how) {
            Node *r = const_cast_(n, to, t, 1);
            if (r || perr) return r ? r : n;
            /* a static cast that also drops const */
            if (b && d && cx_complete(n->type) && cx_complete(x) && (b == d || cx_derives(b, d)) && n->cat != CAT_PR) {
                Node *a = cx_addr_of(cx_to_base(n, d, t, 1)), *c = cx_mk(N_cast, ptr_to(x), CAT_PR, t);
                c->a = a;
                return perr ? n : finish_cast(c, to);
            }
            r = reinterpret_(n, to, t, 0, 1);
            return r ? r : n;
        }
        cx_convert(n, to, fl, t);
        if (!perr) cx_err(t, "invalid static_cast from '%t' to '%t'", n->type, to);
        return n;
    }
    Type *u = cx_setcv(to, 0);
    if (u->kind == T_array || u->kind == T_func) { cx_err(t, "a cast to '%t'", to); return n; }
    if (cx_is_class(u)) return cx_init(u, IN_DIRECT, n->next ? cx_copy(n) : n, t);
    if (NK(n) == N_cxover) {
        if (cx_can_convert(n, u, fl)) return cx_convert(n, u, fl, t);
        CxClass *fc = cx_is_memfn(u) && NSET(n)->n ? cx_strip_using(NSET(n)->v[0])->kind == CS_FUNC ? cx_strip_using(NSET(n)->v[0])->fn->cls : 0 : 0;
        Type *own = fc ? cx_memptr(fc->type, u->ptr_to) : 0;
        if (own && fc != cx_class_of(u->mcls) && cx_can_convert(n, own, 0)) n = cx_convert(n, own, 0, t);          /* &D::f as an int (B::*)() */
        else {
            if (how) { Node *r = reinterpret_(n, u, t, 0, 1); return r ? r : n; }
            return cx_convert(n, u, fl, t);
        }
        if (perr) return n;
    }
    CxIcs ic = cx_ics(n, u, fl);
    if (perr) return n;
    if (ic.kind && !ic.ambig) {
        Node *r = cx_apply(n, u, &ic, fl, t);
        if (!perr && r->kind == N_intlit && (r->cxf & CXF_ZERO)) { r = cx_copy(r); r->cxf &= (uint16_t)~CXF_ZERO; }
        return r;
    }
    if (cx_is_class(n->type)) { cx_convert(n, u, fl, t); return n; }
    Node *v = cx_rvalue(n);
    if (perr) return n;
    Type *f = v->type;
    /* the inverses of the standard conversions, and to and from enumerations */
    if ((cx_is_enum(f) || cx_is_arith(f)) && (cx_is_enum(u) || cx_is_arith(u))) return cx_cast(v, u);
    if (cx_is_ptr(f) && cx_is_ptr(u)) {
        Type *p = f->ptr_to, *q = u->ptr_to;
        CxClass *b = cx_class_of(p), *d = cx_class_of(q);
        if (!how && drops_cv(f, u)) { cx_err(t, "static_cast from '%t' to '%t' casts away qualifiers", f, to); return n; }
        if (p->kind == T_void && q->kind != T_func) return cx_cast(v, u);
        if (b && d && b != d && cx_complete(p) && cx_complete(q)) {
            if (cx_derives(d, b)) { Node *r = cx_to_derived(v, d, t); return perr ? n : cx_cast(r, u); }
            if (how && cx_derives(b, d)) { Node *r = cx_to_base(v, d, t, 1); return perr ? n : cx_cast(r, u); }
        }
        if (how) return cx_cast(v, u);
        cx_err(t, "invalid static_cast from '%t' to '%t'", f, to);
        return n;
    }
    if ((cx_is_memptr(f) && cx_is_memptr(u)) || (cx_is_memfn(f) && cx_is_memfn(u))) {
        CxClass *a = cx_class_of(f->mcls), *b = cx_class_of(u->mcls);
        Type *p = f->ptr_to, *q = u->ptr_to;
        int same = cx_is_memfn(f) ? cx_same_fn(p, q) && cx_same(p->fret, q->fret) && ((p->fq & FQ_NOEXCEPT) || !(q->fq & FQ_NOEXCEPT)) : cx_same_uq(p, q);
        if (!how && same && cx_is_memptr(f) && drops_cv(f, u)) { cx_err(t, "static_cast from '%t' to '%t' casts away qualifiers", f, to); return n; }
        if (a && b && cx_complete(f->mcls) && cx_complete(u->mcls) && (cx_derives(a, b) || cx_derives(b, a)) && (how || same)) return cx_conv_scalar(v, u);
    }
    if (how) {
        Node *r = const_cast_(v, u, t, 1);
        if (r || perr) return r ? r : n;
        r = reinterpret_(v, u, t, 0, 1);
        return r ? r : n;
    }
    cx_err(t, "invalid static_cast from '%t' to '%t'", f, to);
    return n;
}

/* T(...) or T{...} */
Node *cx_functional(Type *ty, Token *t)
{
    if (peek() == TOK_LBRACE) {
        Node *l = cx_braced();
        if (perr) return cx_zero(t);
        if (ty->cx == CX_AUTO && ty->cs) { ty = cx_ctad(ty, IN_LIST, l, t); if (perr) return cx_zero(t); }
        if (cx_is_auto(ty)) {
            if (l->ival != 1) { cx_err(t, "'auto{...}' needs one value"); return cx_zero(t); }
            ty = cx_auto_from(ty, l->params, t, 0);
            if (perr) return cx_zero(t);
        }
        if (cx_is_void(ty)) { if (l->ival) cx_err(t, "'void{...}' with a value"); return cx_static_cast(cx_zero(t), ty_void, t, 0); }
        Node *n = cx_list_init(ty, l, 0, t);
        if (perr) return cx_zero(t);
        if (cx_is_ref(ty)) return finish_cast(n, ty);
        if (!n) n = cx_mk(N_cxzero, cx_setcv(ty, 0), CAT_PR, t);
        return no_bitfield(n);
    }
    expect(TOK_LPAR, "(");
    Node *a = cx_args(TOK_RPAR);
    if (perr) return cx_zero(t);
    if (ty->cx == CX_AUTO && ty->cs) { ty = cx_ctad(ty, IN_DIRECT, a, t); if (perr) return cx_zero(t); }
    if (a && !a->next) return cx_static_cast(a, ty, t, 1);
    if (cx_is_auto(ty)) { cx_err(t, "'auto(...)' needs one value"); return cx_zero(t); }
    if (cx_is_void(ty)) { if (a) cx_err(t, "'void(...)' with two values"); return cx_static_cast(cx_zero(t), ty_void, t, 0); }
    if (cx_is_ref(ty) || ty->kind == T_array) {
        if (ty->kind == T_array && a && cc_cxx >= 20) return cx_init(ty, IN_DIRECT, a, t);
        cx_err(t, "'%t(...)' without a value", ty);
        return cx_zero(t);
    }
    if (a && !cx_is_class(ty)) { cx_err(t, "too many values for '%t'", ty); return cx_zero(t); }
    Node *n = cx_init(cx_setcv(ty, 0), a ? IN_DIRECT : IN_VALUE, a, t);
    if (perr) return cx_zero(t);
    if (!n) n = cx_mk(N_cxzero, cx_setcv(ty, 0), CAT_PR, t);
    return n;
}
