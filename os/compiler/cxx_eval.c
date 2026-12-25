/* cxx_eval.c -- constant evaluation: runs the tree of an expression, and of the
 * functions it calls.  The objects, the arithmetic and the calls are in cxx_eval_obj.c.
 *
 * An object is its bytes (CvObj): b[] holds them, set[] says which have a value, and a
 * pointer is an entry in rel (into which object, at which offset).  A scalar in
 * between is a Val: integers extended to 64 bits as their type says, floating point
 * values as their bits, pointers as object + offset.
 *
 * ex() computes a scalar, lv() finds the place a glvalue names, bld() makes an object from
 * its initializer, xs() runs a statement.  All give 0 (xs: X_FAIL) when the expression is
 * not a constant, and the reason stays for cx_eval_why().  Nothing is reported here, and
 * what is not known to be right is not a constant: then the program computes it.
 *
 * An evaluation changes only what it made itself (CvObj.id >= base).
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx_eval.h"

Env  *env;  int nenv, capenv;
Tmp  *tmps; int ntmp, captmp;
CTmp  ctmp[64]; int nctmp;
Fr   *fr;
static Node *seek;              /* a switch looks for this case */
int   ids, base;
int   steps, limit, depth;
int   nheap;
int   manifest;          /* what __builtin_is_constant_evaluated() gives; 0 = nobody knows yet */
const char *whyf;
static CxSym *whys;
CvObj *freeo;

int bad(const char *f) { if (!whyf) { whyf = f; whys = 0; } return 0; }
int bad_s(const char *f, CxSym *s) { if (!whyf) { whyf = f; whys = s; } return 0; }
const char *cx_eval_why(void)
{
    if (!whyf) return 0;
    if (!whys) return whyf;
    if (whys->name || whys->kind == CS_FUNC) return cx_fmt(whyf, whys);
    return "it uses an unnamed variable";
}

/* ------------------------------------------------------------------ */
/* places */
static int ptr_ref(Val *p, Ref *r)
{
    if (!p->o) return bad(p->v ? "it uses an address made from an integer" : "it uses a null pointer");
    r->o = p->o; r->off = (long long)p->v; r->bf = 0;
    return 1;
}
static CvObj *ctmp_obj(CcSym *s)
{
    for (int i = nctmp - 1; i >= 0; i--) if (ctmp[i].s == s && ctmp[i].fr == fr) return ctmp[i].o;
    if (nctmp >= 64) { bad("an expression with too many temporaries"); return 0; }
    CvObj *o = mkobj(s->type, cc64_size(s->type));
    o->ref = 1;
    ctmp[nctmp].s = s; ctmp[nctmp].fr = fr; ctmp[nctmp++].o = o;
    return o;
}
static int temp(Node *n, Ref *r)                /* an N_cxtemp */
{
    Type *t = n->a->type;
    CvObj *o = mkobj(t, cx_sizeof(t));
    o->ref = 1;
    if (!bld(n->a, o, 0)) return 0;
    r->o = o; r->off = 0; r->bf = 0;
    if (!(n->cxf & CXF_EXTEND)) push_tmp(o, t);
    else if (fr->fn || fr->up) push_env(0, o, has_dtor(t) ? t : 0);
    /* else it is a part of the result */
    return 1;
}

static int assign(Node *n, Ref *r, Val *v);
static int incdec(Node *n, Ref *r, Val *old, Val *now);

int lv(Node *n, Ref *r)
{
    Val p;
    if (!step()) return 0;
    r->bf = 0; r->off = 0;
    switch (NK(n)) {
    case N_ident: {
        CxSym *v = n->cs;
        if (!v) {
            if (!n->sym || n->sym->kind != SK_LOCAL) return bad("it uses a symbol of C");
            r->o = ctmp_obj(n->sym);
            return r->o != 0;
        }
        if (v->kind == CS_FUNC) { r->o = sym_obj(v); return 1; }
        if (v->kind != CS_VAR) return bad_s("it uses '%y'", v);
        if (v->ev) r->o = v->ev;
        else {
            CxClass *k = cx_automatic(v) && !cx_is_ref(v->type) ? cx_class_of(v->type) : 0;
            if (k && k->is_empty && k->complete && !usable(v)) {
                /* there is no value in it to know: a function object, a lambda without captures */
                r->o = mkobj(v->type, cx_sizeof(v->type));
                r->o->ref = 1;
                for (uint32_t i = 0; i < r->o->size; i++) r->o->set[i] = 1;
                push_tmp(r->o, ty_int);
                return 1;
            }
            if (cx_automatic(v) && !(usable(v) && cx_eval_var(v))) { whyf = 0; return bad_s("it uses '%y', whose value is known only when the program runs", v); }
            r->o = sym_obj(v);
        }
        if (cx_is_ref(v->type)) { if (!load(r, v->type, &p)) return 0; return ptr_ref(&p, r); }
        return 1;
    }
    case N_strlit: r->o = str_obj(n); return 1;
    case N_member:
        if (n->cs && n->cs->infn && !fr->self.o && n->a->kind == N_deref && NK(n->a->a) == N_cxthis) {
            /* in a lambda's body that is being parsed: what is captured, when it is a constant */
            CxSym *v = n->cs->infn;
            if (v->kind == CS_BIND) return lv(v->init, r);
            Node *i = cx_mk(N_ident, cx_noref(v->type), CAT_LV, cx_tok(n));
            i->cs = v;
            return lv(i, r);
        }
        if (!lv(n->a, r)) return 0;
        r->off += n->field->offset;
        if (n->field->is_bitfield) r->bf = n->field;
        else if (n->cs && cx_is_ref(n->cs->type)) { if (!load(r, n->cs->type, &p)) return 0; return ptr_ref(&p, r); }
        return 1;
    case N_deref: return ex(n->a, &p) && ptr_ref(&p, r);
    case N_cxtemp: return temp(n, r);
    case N_assign: { Val v; return assign(n, r, &v); }
    case N_preinc: { Val o; return incdec(n, r, &o, &p); }
    case N_comma: return dis(n->a) && lv(n->b, r);
    case N_ternary: {
        int c;
        return ex(n->a, &p) && truth(&p, n->a->type, &c) && lv(c ? n->b : n->c, r);
    }
    case N_cxbase:
        if (n->strct) return bad("it uses a virtual base");
        if (!lv(n->a, r)) return 0;
        r->off += n->op ? -(long long)n->ival : (long long)n->ival;
        return 1;
    case N_call:
        if (n->cat == CAT_PR) break;
        return call(n, 0, 0, &p) && ptr_ref(&p, r);
    default: break;
    }
    if (n->type->kind == T_struct || n->type->kind == T_array) {
        CvObj *o = mkobj(n->type, cx_sizeof(n->type));
        o->ref = 1;
        if (!bld(n, o, 0)) return 0;
        r->o = o;
        push_tmp(o, n->type);
        return 1;
    }
    return bad("an expression the compiler does not evaluate");
}

/* ------------------------------------------------------------------ */
/* values */
static int assign(Node *n, Ref *r, Val *v)
{
    Type *t = n->a->type;
    if (cx_is_class(t) || t->kind == T_array) {
        Ref s;
        if (!lv(n->b, &s) || !lv(n->a, r)) return 0;
        return copy(r->o, r->off, s.o, s.off, own_size(t));
    }
    Val b;
    if (!ex(n->b, &b) || !lv(n->a, r)) return 0;
    if (n->op == OP_ASSIGN) {
        *v = b;
        if (!cx_same_uq(n->b->type, t) && !vconv(v, n->b->type, t)) return 0;
        return store(r, t, v);
    }
    Val a, x;
    if (!load(r, t, &a)) return 0;
    if (t->kind == T_ptr) {
        if (n->cxf2 != 1) return bad("an expression the compiler does not evaluate");
        x = a;
        if (!advance(&x, n->op == OP_SUB ? -(long long)b.v : (long long)b.v, t->ptr_to)) return 0;
    } else {
        Type *o = n->optype;
        if (!vconv(&a, t, o)) return 0;
        if (n->op != OP_SHL && n->op != OP_SHR && !cx_same_uq(n->b->type, o) && !vconv(&b, n->b->type, o)) return 0;
        if (!binop(n->op, &a, &b, o, &x) || !vconv(&x, o, t)) return 0;
    }
    if (!store(r, t, &x)) return 0;
    if (r->bf) return load(r, t, v);
    *v = x;
    return 1;
}
static int incdec(Node *n, Ref *r, Val *old, Val *now)
{
    Type *t = n->a->type;
    if (!lv(n->a, r) || !load(r, t, old)) return 0;
    *now = *old;
    if (t->kind == T_ptr) { if (n->cxf2 != 1 || !advance(now, n->op == OP_SUB ? -1 : 1, t->ptr_to)) return bad("an expression the compiler does not evaluate"); }
    else {
        Type *o = cx_is_flt(t) ? t : cx_promoted(t);
        Val one;
        one.o = 0; one.hi = 0;
        one.v = cx_is_flt(t) ? fp_from_int(fpk(t), 1, 1) : 1;
        if (t->is_bool) { now->v = 1; now->o = 0; }
        else if (!vconv(now, t, o) || !binop(n->op == OP_SUB ? OP_SUB : OP_ADD, now, &one, o, now) || !vconv(now, o, t)) return 0;
    }
    if (!store(r, t, now)) return 0;
    return !r->bf || load(r, t, now);
}
/* a value as a sign and a magnitude (at most 64 bits) */
static int mag(Val *v, Type *t, unsigned long long *m)
{
    int neg = !cx_unsigned(t) && (long long)v->v < 0;
    *m = neg ? 0 - v->v : v->v;
    return neg;
}
static int overflow(Node *n, Val *r)
{
    Val a, b, p;
    Ref q;
    unsigned long long x, y, lo, hi = 0;
    int nx, ny, neg;
    Type *t = n->c->type->ptr_to;
    if (!ex(n->a, &a) || !ex(n->b, &b) || !ex(n->c, &p)) return 0;
    nx = mag(&a, n->a->type, &x); ny = mag(&b, n->b->type, &y);
    if (n->op == OP_MUL) { cc64_mul(x, y, &lo, &hi); neg = nx != ny; }
    else {
        if (n->op == OP_SUB) ny = !ny;
        if (nx == ny) { lo = x + y; hi = lo < x; neg = nx; }
        else if (x >= y) { lo = x - y; neg = nx; }
        else { lo = y - x; neg = ny; }
    }
    if (!lo && !hi) neg = 0;
    int bits = (int)cx_sizeof(t) * 8, ovf;
    unsigned long long max = cx_unsigned(t) ? (bits == 64 ? ~0ULL : (1ULL << bits) - 1) : (1ULL << (bits - 1)) - 1;
    ovf = hi || (neg ? cx_unsigned(t) || lo > max + 1 : lo > max);
    a.o = 0; a.hi = 0;
    a.v = (unsigned long long)trunc_to((long long)(neg ? 0 - lo : lo), t);
    if (!p.o) return bad("it writes through a null pointer");
    q.o = p.o; q.off = (long long)p.v; q.bf = 0;
    if (!store(&q, t, &a)) return 0;
    r->o = 0; r->hi = 0; r->v = (unsigned long long)ovf;
    return 1;
}
static int intrin(Node *n, Val *r)
{
    Val a, b;
    b.v = 0;
    if (!n->a || !ex(n->a, &a) || (n->b && !ex(n->b, &b))) return bad("a builtin function the compiler does not evaluate");
    int k = cx_is_flt(n->a->type) ? fpk(n->a->type) : 0;
    unsigned long long sign = k == FP_F32 ? 1ULL << 31 : 1ULL << 63;
    r->o = 0; r->hi = 0;
    if (n->op >= INTR_BSWAP16 && n->op <= INTR_POPCNT64) {
        unsigned long long v = a.v;
        if (cx_sizeof(n->a->type) == 4) v &= 0xFFFFFFFFu;
        if (!v && (n->op == INTR_CTZ32 || n->op == INTR_CTZ64 || n->op == INTR_CLZ32 || n->op == INTR_CLZ64)) return bad("it counts the zeros of 0");
        r->v = (unsigned long long)trunc_to(fold_intrin(n->op, v), n->type);
        return 1;
    }
    if (!k) return bad("a builtin function the compiler does not evaluate");
    switch (n->op) {
    case INTR_FABS: r->v = a.v & ~sign; return 1;
    case INTR_COPYSIGN: r->v = (a.v & ~sign) | (b.v & sign); return 1;
    case INTR_ISNAN: r->v = fp_isnan(k, a.v) != 0; return 1;
    case INTR_ISINF: r->v = fp_isinf(k, a.v) != 0; return 1;
    case INTR_ISFINITE: r->v = !fp_isnan(k, a.v) && !fp_isinf(k, a.v); return 1;
    case INTR_ISGREATER: r->v = fp_cmp(k, a.v, b.v) == FP_GT; return 1;
    case INTR_ISLESS: r->v = fp_cmp(k, a.v, b.v) == FP_LT; return 1;
    case INTR_ISUNORDERED: r->v = fp_cmp(k, a.v, b.v) == FP_UN; return 1;
    default: return bad("a builtin function the compiler does not evaluate");
    }
}
static int newobj(Node *n, Val *r)
{
    Type *el = n->type->ptr_to;
    unsigned long long cnt = 1, s = cx_sizeof(el), k = 0;
    if (n->a) { Val c; if (!ex(n->a, &c)) return 0; cnt = c.v; if (cnt > 0x1000000) return bad("it takes too much memory"); }
    if (is_place(n->cs)) {
        if (!is_op_new(n->cs) || !n->params->next || !ex(n->params->next, r)) return bad("a placement new it cannot follow");
        if (!r->o) return bad("it uses a null pointer");
    } else {
        if (!is_op_new(n->cs) || n->cs->fn->nparams > 1 + (n->params->next != 0)) return bad("a new-expression it cannot follow");
        if (!allocate(cnt * s, n->a ? array_of(el, (uint32_t)cnt) : el, r)) return 0;
    }
    if (!n->a) return !n->b || bld(n->b, r->o, (long long)r->v);
    if (n->c) { k = n->c->type->arr_len; if (k > cnt || !bld(n->c, r->o, (long long)r->v)) return bad("a new-expression it cannot follow"); }
    if (n->b) for (; k < cnt; k++) if (!fullb(n->b, r->o, (long long)(r->v + k * s))) return 0;
    return 1;
}
static int delobj(Node *n)
{
    Val p;
    CxClass *c;
    long long at = 0;
    if (!ex(n->a, &p)) return 0;
    if (!p.o) return 1;
    if (!is_op_del(n->cs) || !p.o->heap || p.o->dead || !p.o->type) return bad("a delete-expression it cannot follow");
    Type *t = p.o->type;
    if (n->b && (n->cxf & CXF_VIRT)) {
        if (!find_dyn(t, 0, (long long)p.v, cx_class_of(n->a->type->ptr_to), &c, &at)) return bad("a delete-expression it cannot follow");
        p.v = (unsigned long long)at;
    }
    if (p.v || (t->kind == T_array && t->elem == n->a->type->ptr_to) != (n->op == 1)) return bad("a delete-expression it cannot follow");
    if (!destroy(p.o, 0, t)) return 0;
    return release(&p);
}

int ex(Node *n, Val *r)
{
    Type *t = n->type;
    Ref p;
    int c;
    if (!step()) return 0;
    r->o = 0; r->v = 0; r->hi = 0;
    switch (NK(n)) {
    case N_intlit: case N_charlit:
        r->v = n->val64;
        if (t->is_i128 && !cx_unsigned(t) && (long long)r->v < 0) r->hi = ~0ULL;
        return 1;
    case N_cxisconst:
        if (!manifest) return bad("it asks whether it is evaluated by the compiler");
        r->v = 1;
        return 1;
    case N_cxzero:
        if (t->kind == T_array || cx_is_class(t)) break;
        r->v = cx_is_memptr(t) ? ~0ULL : 0;
        return 1;
    case N_cxthis:
        *r = fr->self;
        if (!r->o) return bad("it uses 'this'");
        return 1;
    case N_ident: case N_member: case N_deref: case N_cxtemp:
        if (cx_cv(t) & 2) return bad("it reads a volatile object");
        if (n->kind == N_deref && n->a->type->kind == T_ptr && (cx_cv(n->a->type->ptr_to) & 2)) return bad("it reads a volatile object");
        if (n->kind == N_ident && n->cs && n->cs->kind == CS_VAR && (cx_cv(cx_noref(n->cs->type)) & 2)) return bad("it reads a volatile object");
        return lv(n, &p) && load(&p, t, r);
    case N_strlit: break;
    case N_addr:
        if (cx_is_memfn(t)) { r->o = sym_obj(n->a->cs); return 1; }
        if (!lv(n->a, &p)) return 0;
        if (p.bf) return bad("the address of a bit-field");
        p.o->ref = 1;
        r->o = p.o; r->v = (unsigned long long)p.off;
        return 1;
    case N_cast: {
        Type *f = n->a->type;
        if (cx_is_void(t)) return dis(n->a);
        if (f->kind == T_array || f->kind == T_func) {
            if (!lv(n->a, &p)) return 0;
            p.o->ref = 1;
            r->o = p.o; r->v = (unsigned long long)p.off;
            return is_p(t) || vconv(r, ptr_to(f), t);
        }
        if (!ex(n->a, r)) return 0;
        if (n->op == 1) {
            if (cx_is_memfn(t)) { if (r->o) r->v += n->val64; return 1; }
            if (cx_is_memptr(t)) { if (r->v != ~0ULL) r->v += n->val64; return 1; }
        }
        if ((cx_is_memfn(t) && cx_is_memfn(f)) || (cx_is_memptr(t) && cx_is_memptr(f))) return 1;
        return vconv(r, f, t);
    }
    case N_unop:
        if (!ex(n->a, r)) return 0;
        if (n->op == U_LNOT) { if (!truth(r, n->a->type, &c)) return 0; r->o = 0; r->hi = 0; r->v = !c; return 1; }
        if (n->op == U_NEG && cx_is_flt(t)) { r->v = fp_neg(fpk(t), r->v); return 1; }
        if (r->o) return bad("it computes with an address");
        if (n->op == U_NEG) {
            Val z;
            z.o = 0; z.v = 0; z.hi = 0;
            if (!cx_same_uq(n->a->type, t) && !vconv(r, n->a->type, t)) return 0;
            if (t->is_i128) { neg128(&r->v, &r->hi); return 1; }
            return binop(OP_SUB, &z, r, t, r);
        }
        if (n->op == U_BNOT) { r->v = ~r->v; r->hi = ~r->hi; if (!t->is_i128) { r->hi = 0; r->v = (unsigned long long)trunc_to((long long)r->v, t); } return 1; }
        return bad("an expression the compiler does not evaluate");
    case N_binop: {
        Val a, b;
        long long k = 0;
        if (n->op == OP_LAND || n->op == OP_LOR) {
            if (!ex(n->a, &a) || !truth(&a, n->a->type, &c)) return 0;
            if (c == (n->op == OP_LOR)) { r->v = (unsigned long long)c; return 1; }
            if (!ex(n->b, &b) || !truth(&b, n->b->type, &c)) return 0;
            r->v = (unsigned long long)c;
            return 1;
        }
        if (n->cxf & CXF_RORDER) { if (!ex(n->b, &b) || !ex(n->a, &a)) return 0; }
        else if (!ex(n->a, &a) || !ex(n->b, &b)) return 0;
        if ((n->op >= OP_LT && n->op <= OP_NE) || n->op == OP_CMP3) {
            if (!compare(n->op, &a, &b, n->a->type, &k)) return 0;
            r->v = (unsigned long long)k;
            return 1;
        }
        if (n->cxf2 == 1) {
            if (is_p(t)) { *r = a; return advance(r, n->op == OP_SUB ? -(long long)b.v : (long long)b.v, t->ptr_to); }
            /* a difference */
            long long s = (long long)cx_sizeof(n->a->type->ptr_to);
            if (a.o != b.o) return bad("it subtracts addresses in different objects");
            r->v = (unsigned long long)(((long long)a.v - (long long)b.v) / (s ? s : 1));
            return 1;
        }
        if (is_p(t)) return bad("an expression the compiler does not evaluate");
        if (n->op != OP_SHL && n->op != OP_SHR) {
            if (!cx_same_uq(n->a->type, t) && !vconv(&a, n->a->type, t)) return 0;
            if (!cx_same_uq(n->b->type, t) && !vconv(&b, n->b->type, t)) return 0;
        }
        return binop(n->op, &a, &b, t, r);
    }
    case N_assign: return assign(n, &p, r);
    case N_preinc: { Val o; return incdec(n, &p, &o, r); }
    case N_postinc: { Val now; return incdec(n, &p, r, &now); }
    case N_comma: return dis(n->a) && ex(n->b, r);
    case N_ternary: {
        Val a;
        if (!ex(n->a, &a) || !truth(&a, n->a->type, &c)) return 0;
        Node *b = c ? n->b : n->c;
        if (cx_is_void(t)) return dis(b);
        if (!ex(b, r)) return 0;
        return cx_same_uq(b->type, t) || is_p(t) || vconv(r, b->type, t);
    }
    case N_call:
        if (cx_is_class(t)) break;
        if (cx_call_ref(n)) return call(n, 0, 0, r) && ptr_ref(r, &p) && load(&p, t, r);          /* what the reference refers to */
        return call(n, 0, 0, r);
    case N_cxbase: {
        if (cx_is_class(t)) break;
        if (n->strct) return bad("it uses a virtual base");
        if (!ex(n->a, r)) return 0;
        if (r->o) r->v += n->op ? 0 - (unsigned long long)n->ival : (unsigned long long)n->ival;
        return 1;
    }
    case N_cxnew: return newobj(n, r);
    case N_cxdelete: return delobj(n);
    case N_cxdtor: {
        Val o;
        CxClass *k = n->cs->fn->cls;
        long long at;
        if (!ex(n->a, &o)) return 0;
        if (!o.o) return bad("it uses a null pointer");
        if (n->cxf & CXF_VIRT) { if (!o.o->type || !find_dyn(o.o->type, 0, (long long)o.v, k, &k, &at)) return bad("a virtual call it cannot follow"); o.v = (unsigned long long)at; }
        return destroy(o.o, (long long)o.v, k->type);
    }
    case N_cxbitcast:
        if (cx_is_class(t) || t->kind == T_array) break;
        return lv(n->a, &p) && load(&p, t, r);
    case N_intrin: return intrin(n, r);
    case N_cxovf: return overflow(n, r);
    case N_stmtexpr: {
        int m = nenv, x = X_OK;
        for (Node *s = n->a->decls; s && x == X_OK; s = s->next) x = xs(s);
        if (x == X_FAIL) return 0;
        if (x != X_OK) return bad("a jump out of an expression");
        if (n->b && !(cx_is_void(t) ? fulld(n->b) : fullx(n->b, r))) return 0;
        return pop_env(m, 1);
    }
    case N_cxthrow: return bad("it throws an exception");
    default: break;
    }
    return bad("an expression the compiler does not evaluate");
}
int dis(Node *n)
{
    Val v;
    Ref r;
    Type *t = n->type;
    if (!step()) return 0;
    if (n->kind == N_cast && cx_is_void(t)) return dis(n->a);
    if (n->kind == N_comma) return dis(n->a) && dis(n->b);
    if (NK(n) == N_cxagg || NK(n) == N_cxctor || cx_is_class(t) || (t && t->kind == T_array)) return lv(n, &r);
    if (n->cat != CAT_PR && n->kind != N_call) return lv(n, &r);
    if (t->kind == T_func) return lv(n, &r);
    return ex(n, &v);
}

/* ------------------------------------------------------------------ */
/* objects from their initializers */
int bld(Node *n, CvObj *o, long long off)
{
    Type *t = n->type;
    Ref s;
    Val v;
    if (!step()) return 0;
    switch (NK(n)) {
    case N_cxzero: return zero(o, off, t);
    case N_cxctor:
        if (n->op && !zero(o, off, t)) return 0;
        return run_ctor(n->cs, o, off, n->params);
    case N_cxagg: {
        if (n->op && !zero(o, off, t)) return 0;
        for (Node *i = n->params; i; i = i->next) {
            long long at = off + (long long)i->val64;
            Val me = fr->self;
            int ok = 1;
            if (!i->b) continue;
            if (i->op == 1) { fr->self.o = o; fr->self.v = (unsigned long long)off; fr->self.hi = 0; o->ref = 1; }
            if (i->field && i->field->is_bitfield) {
                s.o = o; s.off = at; s.bf = i->field;
                ok = ex(i->b, &v) && store(&s, i->b->type, &v);
            } else if (i->b->kind == N_strlit && i->type->kind == T_array) {
                uint32_t len = cx_sizeof(i->type), have;
                CvObj *q = str_obj(i->b);
                have = q->size < len ? q->size : len;
                ok = copy(o, at, q, 0, have);
                if (ok && len > have) {
                    if (!in_bounds(o, at, len)) return 0;
                    for (uint32_t k = have; k < len; k++) bytes_out(o, at + k, 1, 0);
                }
            } else {
                uint32_t rep = i->ival > 1 ? i->ival : 1, sz = cx_is_ref(i->type) ? 8 : cx_sizeof(i->type);
                for (uint32_t k = 0; k < rep && ok; k++) ok = rep > 1 ? fullb(i->b, o, at + (long long)k * sz) : bld(i->b, o, at);
            }
            fr->self = me;
            if (!ok) return 0;
        }
        return 1;
    }
    case N_cxfill:
        for (uint32_t i = 0; i < t->arr_len; i++) if (!fullb(n->a, o, off + (long long)i * cx_sizeof(t->elem))) return 0;
        return 1;
    case N_cxacopy: {
        if (!lv(n->a, &s)) return 0;
        long long z = cx_sizeof(t->elem);
        CvObj *e = mkobj(n->cs->type, 8);
        int m = nenv;
        push_env(n->cs, e, 0);
        for (uint32_t i = 0; i < t->arr_len; i++) {
            Ref er;
            er.o = e; er.off = 0; er.bf = 0;
            v.o = s.o; v.v = (unsigned long long)(s.off + (long long)i * z); v.hi = 0;
            if (!store(&er, n->cs->type, &v) || !fullb(n->b, o, off + (long long)i * z)) return 0;
        }
        return pop_env(m, 1);
    }
    case N_cxload: return lv(n->a, &s) && copy(o, off, s.o, s.off, own_size(t));
    case N_cxbitcast:
        if (!cx_is_class(t) && t->kind != T_array) break;
        return lv(n->a, &s) && copy(o, off, s.o, s.off, own_size(t));
    case N_cxconst: {
        CvObj *k = (CvObj *)(void *)n->sval;
        return copy(o, off, k, 0, own_size(t));
    }
    case N_cxinitlist: {
        Ref w;
        w.o = o; w.off = off; w.bf = 0;
        v.o = 0; v.v = 0; v.hi = 0;
        if (n->a) {
            CvObj *a = mkobj(n->a->type, cx_sizeof(n->a->type));
            a->ref = 1;
            if (!bld(n->a, a, 0)) return 0;
            if (!(n->cxf & CXF_EXTEND)) push_tmp(a, n->a->type);
            else if (fr->fn || fr->up) push_env(0, a, has_dtor(n->a->type) ? n->a->type : 0);
            v.o = a;
        }
        if (!store(&w, ptr_to(ty_void), &v)) return 0;
        w.off = off + 8;
        v.o = 0; v.v = n->ival;
        return store(&w, ty_ulong, &v);
    }
    case N_comma: return dis(n->a) && bld(n->b, o, off);
    case N_ternary: {
        int c;
        if (!cx_is_class(t) && t->kind != T_array) break;
        return ex(n->a, &v) && truth(&v, n->a->type, &c) && bld(c ? n->b : n->c, o, off);
    }
    case N_call:
        if (!cx_is_class(t) || n->cat != CAT_PR) break;
        return call(n, o, off, 0);
    case N_cxthrow: return bad("it throws an exception");
    default: break;
    }
    if (cx_is_class(t) || t->kind == T_array) {
        if (NK(n) != N_assign && NK(n) != N_ident && NK(n) != N_member && NK(n) != N_deref && NK(n) != N_cxbase && NK(n) != N_cxtemp) return bad("an expression the compiler does not evaluate");
        return lv(n, &s) && copy(o, off, s.o, s.off, own_size(t));
    }
    if (cx_is_void(t)) return dis(n);
    s.o = o; s.off = off; s.bf = 0;
    return ex(n, &v) && store(&s, t, &v);
}

/* ------------------------------------------------------------------ */
/* statements */
static int cond(Node *n, int *c)
{
    Val v;
    return fullx(n, &v) && truth(&v, n->type, c);
}
int xs(Node *n)
{
    int c, r, m;
    if (!step()) return X_FAIL;
    if (seek && n->kind != N_block && n->kind != N_case && n->kind != N_default && n->kind != N_label && n->kind != N_if && n->kind != N_while && n->kind != N_do && n->kind != N_for) {
        /* on the way to a case; a variable without an initializer is there all the same */
        if (NK(n) == N_cxdecl && !n->a) { CvObj *o = mkobj(n->cs->type, cx_sizeof(n->cs->type)); push_env(n->cs, o, 0); }
        return X_OK;
    }
    switch (NK(n)) {
    case N_block:
        m = nenv;
        r = X_OK;
        for (Node *s = n->decls; s && r == X_OK; s = s->next) r = xs(s);
        if (r == X_FAIL) return r;
        return pop_env(m, 1) ? r : X_FAIL;
    case N_exprstmt: return !n->a || fulld(n->a) ? X_OK : X_FAIL;
    case N_nullstmt: return X_OK;
    case N_cxtry: return xs(n->b);              /* nothing throws in a constant */
    case N_cxdecl: {
        CxSym *v = n->cs;
        CvObj *o = mkobj(v->type, cx_is_ref(v->type) ? 8 : cx_sizeof(v->type));
        o->var = 0;
        push_env(v, o, 0);
        m = nenv - 1;
        if (n->a && !fullb(n->a, o, 0)) return X_FAIL;
        if (n->b) env[m].dt = v->type;
        return X_OK;
    }
    case N_cxstatic: bad("a variable with static storage in a function"); return X_FAIL;
    case N_if:
        if (seek) {
            r = xs(n->b);
            if (r != X_OK || !seek) return r;
            return n->c ? xs(n->c) : X_OK;
        }
        if (!cond(n->a, &c)) return X_FAIL;
        if (c) return xs(n->b);
        return n->c ? xs(n->c) : X_OK;
    case N_while:
        for (;;) {
            if (!seek) { if (!cond(n->a, &c)) return X_FAIL; if (!c) return X_OK; }
            int was = seek != 0;
            r = xs(n->b);
            if (was && seek) return r;
            if (r == X_BREAK) return X_OK;
            if (r == X_RET || r == X_FAIL) return r;
        }
    case N_do:
        for (;;) {
            int was = seek != 0;
            r = xs(n->b);
            if (was && seek) return r;
            if (r == X_BREAK) return X_OK;
            if (r == X_RET || r == X_FAIL) return r;
            if (!cond(n->a, &c)) return X_FAIL;
            if (!c) return X_OK;
        }
    case N_for:
        m = nenv;
        if (!seek) for (Node *s = n->decls; s; s = s->next) { r = xs(s); if (r != X_OK) return r; }
        r = X_OK;
        for (;;) {
            int was = seek != 0;
            if (!was && n->a) { if (!cond(n->a, &c)) return X_FAIL; if (!c) break; }
            r = xs(n->c);
            if (was && seek) break;
            if (r == X_BREAK) { r = X_OK; break; }
            if (r == X_RET) break;
            if (r == X_FAIL) return r;
            r = X_OK;
            if (n->b && !fulld(n->b)) return X_FAIL;
        }
        return pop_env(m, 1) ? r : X_FAIL;
    case N_switch: {
        Val v;
        Node *to = 0, *def = 0;
        if (!fullx(n->a, &v)) return X_FAIL;
        int uns = cx_unsigned(n->a->type);
        for (Node *k = n->case_next; k; k = k->case_next) {
            if (k->kind == N_default) { def = k; continue; }
            if (!k->b) { if (k->val64 == v.v) to = k; }
            else if (uns ? v.v >= k->val64 && v.v <= k->b->val64 : (long long)v.v >= (long long)k->val64 && (long long)v.v <= (long long)k->b->val64) to = k;
        }
        if (!to) to = def ? def : n->default_case;
        if (!to) return X_OK;
        seek = to;
        r = xs(n->b);
        if (r == X_FAIL) return r;
        if (seek) { bad("a switch the compiler does not evaluate"); return X_FAIL; }
        return r == X_BREAK ? X_OK : r;
    }
    case N_case: case N_default:
        if (seek == n) seek = 0;
        return xs(n->a);
    case N_label: return xs(n->a);
    case N_break: return X_BREAK;
    case N_continue: return X_CONT;
    case N_return: {
        if (!n->a) return X_RET;
        Type *t = n->a->type;
        if (fr->ro && cx_is_class(t)) return fullb(n->a, fr->ro, fr->roff) ? X_RET : X_FAIL;
        if (cx_is_void(t)) return fulld(n->a) ? X_RET : X_FAIL;
        if (cx_is_class(t)) { m = ntmp; Ref q; return lv(n->a, &q) && flush(m) ? X_RET : X_FAIL; }
        return fullx(n->a, &fr->rv) ? X_RET : X_FAIL;
    }
    case N_goto: bad("a goto"); return X_FAIL;
    case N_asm: bad("inline assembly"); return X_FAIL;
    default: bad("a statement the compiler does not evaluate"); return X_FAIL;
    }
}

/* ------------------------------------------------------------------ */
/* one evaluation from outside */
typedef struct { int nenv, ntmp, nctmp, base, steps, limit, depth, nheap, manifest; Fr *fr; Node *seek; Fr me; } Run;
static void start(Run *r, int lim, int man)
{
    r->nenv = nenv; r->ntmp = ntmp; r->nctmp = nctmp; r->base = base; r->steps = steps; r->limit = limit;
    r->depth = depth; r->nheap = nheap; r->manifest = manifest; r->fr = fr; r->seek = seek;
    r->me.fn = 0; r->me.up = 0; r->me.making = 0; r->me.ro = 0; r->me.roff = 0;
    r->me.self.o = 0; r->me.self.v = 0; r->me.self.hi = 0;
    base = ids + 1;
    steps = 0; limit = lim; nheap = 0; manifest = man;
    fr = &r->me;
    seek = 0;
    whyf = 0; whys = 0;
}
static void stop(Run *r)
{
    pop_env(r->nenv, 0);
    ntmp = r->ntmp; nctmp = r->nctmp; base = r->base; steps = r->steps; limit = r->limit;
    depth = r->depth; nheap = r->nheap; manifest = r->manifest; fr = r->fr; seek = r->seek;
}
/* the result may only refer to what stays */
static int settle(CvObj *o, int stat)
{
    for (CvRel *l = o->rel; l; l = l->next) {
        CvObj *x = l->obj;
        if (x->dead) return bad("the result refers to an object that is gone");
        if (x->var) {
            if (x->var->kind == CS_FUNC) continue;
            if (cx_automatic(x->var)) return bad_s("the result is the address of '%y', which has no fixed place", x->var);
            if (x->var->fl & SF_THREAD) return bad_s("the result is the address of '%y', which every thread has for itself", x->var);
            continue;
        }
        if (x->str) continue;
        if (x->heap) return bad("the result refers to memory from new");
        if (!stat) return bad("the result refers to a temporary object");
        if (!x->stat) { x->stat = 1; if (!settle(x, stat)) return 0; }
    }
    return 1;
}
enum { LIM_CONST = 40000000, LIM_TRY = 1000000 };

CvObj *cx_eval_obj(Node *init, Type *t, CxSym *var, int strict, Token *tok)
{
    Run r;
    CvObj *o = 0;
    int ok;
    (void)tok;
    if (perr) return 0;
    start(&r, strict ? LIM_CONST : LIM_TRY, 1);
    if (var) {
        o = sym_obj(var);
        o->type = var->type;
        o->size = cx_is_ref(var->type) ? 8 : cx_sizeof(var->type);
        o->b = 0;
        need_bytes(o);
        o->id = ++ids;
        o->rel = 0; o->relend = 0;
        for (uint32_t i = 0; i < o->size; i++) o->set[i] = 0;
    } else { o = mkobj(t, cx_is_ref(t) ? 8 : cx_sizeof(t)); o->ref = 1; }
    if (var && !cx_automatic(var)) {
        for (uint32_t i = 0; i < o->size; i++) o->b[i] = 0;
        if (cx_has_memptr(var->type)) minus_ones(o, 0, var->type, 0);
    }
    CvObj *was = var ? var->ev : 0;
    if (var) var->ev = o;
    ok = (!init || fullb(init, o, 0));
    if (ok && nheap) ok = bad("memory from new is not freed");
    if (ok && !settle(o, var ? !cx_automatic(var) : 0)) ok = 0;
    if (var) { var->ev = was; o->id = 0; }
    stop(&r);
    if (perr || !ok) {
        if (var) { o->rel = 0; o->relend = 0; for (uint32_t i = 0; i < o->size; i++) o->set[i] = 0; }
        return 0;
    }
    return o;
}
/* an object with static storage before its initialization, or 0 when that is nothing but zeros */
CvObj *cx_null_obj(Type *t)
{
    if (!cx_has_memptr(t)) return 0;
    CvObj *o = mkobj(t, cx_sizeof(t));
    o->ref = 1;
    minus_ones(o, 0, t, 0);
    o->type = 0;
    return o;
}
/* the value of a variable with a constant initializer */
int cx_eval_var(CxSym *v)
{
    if (v->cstate == CV_CONST) return 1;
    if (v->cstate || v->kind != CS_VAR || perr || (v->fl & SF_DEFINING)) return 0;
    if (!v->init && !(v->fl & (SF_DEFINED | SF_LOCAL))) { cx_tmpl_var(v); if (perr) return 0; }
    if (!v->init) {
        /* zero, or a default initialization that does nothing */
        if (cx_automatic(v) || !(v->fl & SF_DEFINED) || cx_is_ref(v->type)) return 0;
    }
    v->cstate = CV_BUSY;
    int sv = lax, strict = (v->fl & (SF_CONSTEXPR | SF_CONSTINIT)) != 0;
    lax = !strict;
    CvObj *o = cx_eval_obj(v->init, v->type, v, strict, 0);
    lax = sv;
    v->cstate = o ? CV_CONST : CV_NOT;
    return o != 0;
}

static int eval_scalar(Node *n, Val *v, int man, int lim)
{
    Run r;
    int ok;
    if (perr || !n || !n->type) return 0;
    start(&r, lim, man);
    ok = fullx(n, v);
    if (ok && nheap) ok = bad("memory from new is not freed");
    stop(&r);
    return ok && !perr;
}
int cx_eval_int(Node *n, long long *v)
{
    Val r;
    if (n->kind == N_intlit && !cx_is_flt(n->type)) { *v = (long long)n->val64; return 1; }
    if (!(cx_is_int(n->type) || cx_is_enum(n->type)) || !eval_scalar(n, &r, 1, LIM_CONST) || r.o) return 0;
    if (n->type->is_i128 && r.hi != ((long long)r.v < 0 && !cx_unsigned(n->type) ? ~0ULL : 0)) return bad("the value does not fit into 64 bits");
    *v = (long long)r.v;
    return 1;
}

/* quickly: can this never be a constant? */
static int hopeless(Node *n)
{
    for (int i = 0; n && i < 8; i++) {
        if (n->kind == N_ident) return n->cs && n->cs->kind == CS_VAR && !n->cs->ev && !usable(n->cs);
        if (n->kind == N_call) return n->cs && !(n->cs->fl & (SF_CONSTEXPR | SF_CONSTEVAL | SF_IMPLICIT | SF_DEFAULTED));
        if (n->kind == N_assign || NK(n) == N_cxthis || NK(n) == N_cxnew || NK(n) == N_cxdelete) return 1;
        if (n->kind == N_binop || n->kind == N_ternary || n->kind == N_comma || n->kind == N_cast || n->kind == N_unop || n->kind == N_deref || n->kind == N_member) n = n->a;
        else return 0;
    }
    return 0;
}

static Node *scalar_node(Val *v, Type *t, Token *tok);

Node *cx_fold(Node *n)
{
    Val v;
    Type *t = n->type;
    if (perr || n->kind == N_intlit || !t || n->cat != CAT_PR) return n;
    if (!(cx_is_arith(t) || cx_is_enum(t)) || t->is_i128 || hopeless(n)) return n;
    if (!eval_scalar(n, &v, 0, LIM_TRY) || v.o) return n;
    return scalar_node(&v, t, cx_tok(n));
}

/* ------------------------------------------------------------------ */
/* values as literals */
static Node *scalar_node(Val *v, Type *t, Token *tok)
{
    Type *u = cx_is_ref(t) ? ptr_to(t->ptr_to) : cx_setcv(t, 0);
    if (cx_is_memfn(u)) {
        if (!v->o) return cx_mk(N_cxzero, u, CAT_PR, tok);
        Node *i = cx_mk(N_ident, v->o->var->type, CAT_LV, tok), *a = cx_mk(N_addr, u, CAT_PR, tok);
        i->cs = v->o->var;
        i->name = v->o->var->name;
        a->a = i;
        if (!v->v) return a;
        Node *c = cx_mk(N_cast, u, CAT_PR, tok);
        c->a = a; c->op = 1; c->val64 = v->v;
        return c;
    }
    if (u->kind == T_ptr) {
        if (!v->o) return cx_int((long long)v->v, u, tok);
        CvObj *o = v->o;
        Node *a;
        if (o->var && o->var->kind == CS_FUNC) {
            Node *i = cx_mk(N_ident, o->var->type, CAT_LV, tok);
            i->cs = o->var;
            i->name = o->var->name;
            a = cx_mk(N_cast, ptr_to(o->var->type), CAT_PR, tok);
            a->a = i;
        } else if (o->var || o->str) {
            Node *i;
            if (o->str) { i = cx_copy(o->str); i->next = 0; }
            else {
                i = cx_mk(N_ident, o->var->type, CAT_LV, tok);
                i->cs = o->var;
                i->name = o->var->name;
            }
            a = cx_mk(N_addr, ptr_to(i->type), CAT_PR, tok);
            a->a = i;
        } else return 0;
        if (v->v) {
            Type *cp = ptr_to(ty_char);
            Node *c = cx_mk(N_cast, cp, CAT_PR, tok), *s = cx_mk(N_binop, cp, CAT_PR, tok);
            c->a = a;
            s->op = OP_ADD; s->a = c; s->b = cx_int((long long)v->v, ty_long, tok); s->cxf2 = 1;
            a = s;
        }
        if (cx_same(a->type, u)) return a;
        Node *c = cx_mk(N_cast, u, CAT_PR, tok);
        c->a = a;
        return c;
    }
    if (v->o || u->is_i128) return 0;
    Node *n = cx_mk(N_intlit, u, CAT_PR, tok);
    n->val64 = v->v;
    n->ival = (uint32_t)v->v;
    return n;
}
Node *cx_cval_node(CvObj *o, uint32_t off, Type *t, Token *tok)
{
    Ref r;
    Val v;
    const char *w = whyf;
    CxSym *ws = whys;
    int sb = base, ok;
    r.o = o; r.off = off; r.bf = 0;
    base = 0;                                   /* the object's value is known: no questions */
    ok = o->b && load(&r, t, &v);
    base = sb;
    whyf = w; whys = ws;
    if (!ok) return 0;
    return scalar_node(&v, t, tok);
}
