/* parse64_const.c -- C expressions, the parts of a tree: conversions and arithmetic made explicit, literals,
 * and constant expressions folded (64 and 128 bits). */
#include "parse64_int.h"

/* ------------------------------------------------------------------ */
/* expression typing helpers */
Node *new_intlit(long long v, Type *t, Token *tk)
{
    Node *n = mk(N_intlit, tk);
    n->type = t;
    n->val64 = (unsigned long long)v;
    n->ival = (uint32_t)v;
    return n;
}

long long trunc_to(long long v, Type *t)
{
    uint32_t s = cc64_size(t);
    int sg = cc64_is_signed(t);
    if (t->kind == T_ptr) { s = 8; sg = 0; }
    if (t->is_bool) return v != 0;
    if (s == 1) return sg ? (long long)(signed char)v : (long long)(unsigned char)v;
    if (s == 2) return sg ? (long long)(short)v : (long long)(unsigned short)v;
    if (s == 4) return sg ? (long long)(int)v : (long long)(unsigned int)v;
    return v;
}

/* a floating constant is an N_intlit of floating type whose val64
 * holds the bit pattern (fpconst.h) */
Node *new_fltlit(uint64_t bits, Type *t, Node *at)
{
    Node *n = mk(N_intlit, 0);
    n->line = at->line; n->file = at->file;
    n->type = t;
    n->val64 = bits;
    n->ival = (uint32_t)bits;
    return n;
}
int fconst(Node *n, int *k, uint64_t *b)
{
    if (!n || n->kind != N_intlit || !cc64_is_flt(n->type)) return 0;
    *k = fpk(n->type);
    *b = n->val64;
    return 1;
}
void fp_error(Node *a, const char *msg)
{
    if (!perr) cc_error(a->file, a->line, msg, 0, 0);
    perr = 1;
}

Node *mkcast(Node *a, Type *t)
{
    if (t->is_float && !cc64_is_flt(t)) fp_error(a, "long double values need -mlong-double-64");
    if ((cc64_is_flt(t) && a->type->kind == T_ptr) || (t->kind == T_ptr && cc64_is_flt(a->type)))
        fp_error(a, "invalid conversion between a pointer and a floating type");
    if ((cc64_is_flt(t) && a->type->is_i128) || (t->is_i128 && cc64_is_flt(a->type)))
        fp_error(a, "conversions between __int128 and floating point are not supported");
    if (cc64_is_flt(t) && a->type->kind == T_struct) fp_error(a, "invalid conversion of a struct to a floating type");
    if (perr) return a;
    {
        /* floating constants fold, as gcc folds them */
        int k;
        uint64_t b;
        long long v;
        if (cc64_is_flt(t) && fconst(a, &k, &b)) {
            uint64_t r = fp_convert(fpk(t), k, b);
            return new_fltlit(fp_gcc_fold_nan(fpk(t), 'c', b, 0, r), t, a);
        }
        if (cc64_is_flt(t) && cc64_is_int(a->type) && ceval(a, &v))
            return new_fltlit(fp_from_int(fpk(t), (uint64_t)v, cc64_is_signed(a->type)), t, a);
        if (cc64_is_int(t) && fconst(a, &k, &b)) {
            int ok;
            long long r = t->is_bool ? !fp_iszero(k, b)
                                     : (long long)fp_to_int(k, b, (int)cc64_size(t), cc64_is_signed(t), &ok);
            Node *n = new_intlit(r, t, 0);
            n->line = a->line; n->file = a->file;
            return n;
        }
    }
    /* never folded into a 128-bit literal: N_intlit holds 64 bits */
    if (a->kind == N_intlit && (cc64_is_int(t) || t->kind == T_ptr) && cc64_is_int(a->type) && !t->is_i128 && !a->type->is_i128) {
        Node *n = new_intlit(trunc_to((long long)a->val64, t), t, 0);
        n->line = a->line; n->file = a->file;
        return n;
    }
    Node *n = mk(N_cast, 0);
    n->line = a->line; n->file = a->file;
    n->a = a;
    n->type = t;
    return n;
}

/* array / function designators decay to pointers in value contexts */
Node *rv(Node *n)
{
    if (!n || !n->type) return n;
    if (n->type->is_float && !cc64_is_flt(n->type)) { fp_error(n, "long double values need -mlong-double-64"); return n; }
    if (n->type->is_float && cc_no_sse) { fp_error(n, "floating point with -mgeneral-regs-only / -mno-sse"); return n; }
    if (n->type->kind == T_array) return mkcast(n, ptr_to(n->type->elem));
    if (n->type->kind == T_func) return mkcast(n, ptr_to(n->type));
    return n;
}

Node *promote(Node *n)
{
    n = rv(n);
    if (cc64_is_int(n->type) && rank(n->type) < 3) return mkcast(n, ty_int);
    if (n->type->is_enum) return mkcast(n, n->type->kind == T_int ? ty_int : n->type->kind == T_long ? ty_long :
                                           n->type->kind == T_ulong ? ty_ulong : ty_uint);   /* GNU long enums */
    return n;
}

Node *conv(Node *n, Type *t)
{
    n = rv(n);
    if (!n || !t) return n;
    if (n->type == t) return n;
    if (t->kind == T_struct || n->type->kind == T_struct) return n;
    if (t->kind == T_void) return mkcast(n, t);
    if (cc64_is_int(t) && cc64_is_int(n->type) && t->kind == n->type->kind &&
        t->is_i128 == n->type->is_i128 && (!t->is_bool || n->type->is_bool)) return n;
    if (t->kind == T_ptr && n->type->kind == T_ptr) {
        if (n->type->ptr_to == t->ptr_to) return n;
        return mkcast(n, t);
    }
    return mkcast(n, t);
}

Type *common_type(Type *x, Type *y)
{
    int rx = rank(x), ry = rank(y);
    if (rx < 3) rx = 3;
    if (ry < 3) ry = 3;
    int sx = cc64_is_signed(x) || rank(x) < 3, sy = cc64_is_signed(y) || rank(y) < 3;
    if (rx == ry) return base_int(rx, sx && sy);
    if (rx > ry) return base_int(rx, sx);
    return base_int(ry, sy);
}

/* the usual arithmetic conversions when an operand is floating:
 * long double > double > float */
Type *flt_common(Type *x, Type *y)
{
    int rx = cc64_is_flt(x) ? (x->is_ldbl ? 3 : x->size == 8 ? 2 : 1) : 0;
    int ry = cc64_is_flt(y) ? (y->is_ldbl ? 3 : y->size == 8 ? 2 : 1) : 0;
    int r = rx > ry ? rx : ry;
    return r == 3 ? ty_ldouble : r == 2 ? ty_double : ty_float;
}

int is_null_const(Node *n)
{
    long long v;
    if (n->kind == N_intlit) return cc64_is_int(n->type) && n->val64 == 0;
    if (!cc64_is_int(n->type)) return 0;
    return ceval(n, &v) && v == 0;
}

Node *binop_node(int op, Node *a, Node *b, Type *t, Token *tk)
{
    Node *n = mk(N_binop, tk);
    n->op = op; n->a = a; n->b = b; n->type = t;
    return n;
}

/* p + i (sign = +1) or p - i (sign = -1), scaled by the pointee size */
static Node *ptr_add(Node *p, Node *i, int sub, Token *tk)
{
    Type *pt = p->type->ptr_to;
    uint32_t es = cc64_size(pt);
    if (pt->kind == T_struct && !pt->strct->complete)
        { err_tok(tk, "arithmetic on a pointer to an incomplete type", 0, 0); }
    Node *idx = conv(promote(i), cc64_is_signed(promote(i)->type) ? ty_long : ty_ulong);
    if (idx->type != ty_long) idx = mkcast(idx, ty_long);
    if (pt->vla) idx = binop_node(OP_MUL, idx, mkcast(rt_size(pt, tk), ty_long), ty_long, tk);
    else if (es != 1) idx = binop_node(OP_MUL, idx, new_intlit(es, ty_long, tk), ty_long, tk);
    return binop_node(sub ? OP_SUB : OP_ADD, p, idx, p->type, tk);
}

/* a floating binary operation (a and b converted to their common
 * type already), folded when both are constants; comparisons give int */
Node *fbinop(int op, Node *a, Node *b, Type *t, Token *tk)
{
    int k, kb;
    uint64_t x, y;
    if (!fconst(a, &k, &x) || !fconst(b, &kb, &y)) return binop_node(op, a, b, t, tk);
    uint64_t r;
    int c = fp_cmp(k, x, y), oc;
    switch (op) {
    case OP_ADD: r = fp_add(k, x, y); oc = '+'; break;
    case OP_SUB: r = fp_sub(k, x, y); oc = '-'; break;
    case OP_MUL: r = fp_mul(k, x, y); oc = '*'; break;
    case OP_DIV: r = fp_div(k, x, y); oc = '/'; break;
    case OP_LT: return new_intlit(c == FP_LT, ty_int, tk);
    case OP_LE: return new_intlit(c == FP_LT || c == FP_EQ, ty_int, tk);
    case OP_GT: return new_intlit(c == FP_GT, ty_int, tk);
    case OP_GE: return new_intlit(c == FP_GT || c == FP_EQ, ty_int, tk);
    case OP_EQ: return new_intlit(c == FP_EQ, ty_int, tk);
    case OP_NE: return new_intlit(c != FP_EQ, ty_int, tk);
    default: return binop_node(op, a, b, t, tk);
    }
    return new_fltlit(fp_gcc_fold_nan(k, oc, x, y, r), t, a);
}

static Node *arith(int op, Node *a, Node *b, Token *tk)
{
    a = promote(a); b = promote(b);
    if (perr) return a;
    if (cc64_is_flt(a->type) || cc64_is_flt(b->type)) {
        if (!is_arith(a->type) || !is_arith(b->type) || !(op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV))
            { err_tok(tk, "invalid operands to a binary operator", 0, 0); return a; }
        Type *ft = flt_common(a->type, b->type);
        a = conv(a, ft); b = conv(b, ft);
        if (perr) return a;
        return fbinop(op, a, b, ft, tk);
    }
    if (!cc64_is_int(a->type) || !cc64_is_int(b->type)) { err_tok(tk, "invalid operands to a binary operator", 0, 0); return a; }
    Type *t = common_type(a->type, b->type);
    return binop_node(op, conv(a, t), conv(b, t), t, tk);
}

Node *make_binop(int op, Node *a, Node *b, Token *tk)
{
    if (perr) return a;
    switch (op) {
    case OP_ADD:
        a = rv(a); b = rv(b);
        if (is_ptr(a->type) && cc64_is_int(b->type)) return ptr_add(a, b, 0, tk);
        if (cc64_is_int(a->type) && is_ptr(b->type)) return ptr_add(b, a, 0, tk);
        return arith(op, a, b, tk);
    case OP_SUB:
        a = rv(a); b = rv(b);
        if (is_ptr(a->type) && cc64_is_int(b->type)) return ptr_add(a, b, 1, tk);
        if (is_ptr(a->type) && is_ptr(b->type)) {
            uint32_t es = cc64_size(a->type->ptr_to);
            Node *d = binop_node(OP_SUB, mkcast(a, ty_long), mkcast(b, ty_long), ty_long, tk);
            if (a->type->ptr_to->vla) d = binop_node(OP_DIV, d, mkcast(rt_size(a->type->ptr_to, tk), ty_long), ty_long, tk);
            else if (es > 1) d = binop_node(OP_DIV, d, new_intlit(es, ty_long, tk), ty_long, tk);
            return d;
        }
        return arith(op, a, b, tk);
    case OP_MUL: case OP_DIV: case OP_MOD: case OP_BAND: case OP_BOR: case OP_XOR:
        return arith(op, a, b, tk);
    case OP_SHL: case OP_SHR:
        a = promote(a); b = promote(b);
        if (!cc64_is_int(a->type) || !cc64_is_int(b->type)) { err_tok(tk, "invalid operands to a shift", 0, 0); return a; }
        return binop_node(op, a, conv(b, ty_int), a->type, tk);
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_EQ: case OP_NE: {
        a = rv(a); b = rv(b);
        if (is_ptr(a->type) || is_ptr(b->type)) {
            if (is_ptr(a->type) && !is_ptr(b->type)) b = mkcast(promote(b), a->type);
            else if (!is_ptr(a->type) && is_ptr(b->type)) a = mkcast(promote(a), b->type);
            return binop_node(op, a, b, ty_int, tk);
        }
        a = promote(a); b = promote(b);
        if (perr) return a;
        if ((cc64_is_flt(a->type) || cc64_is_flt(b->type)) && is_arith(a->type) && is_arith(b->type)) {
            Type *ft = flt_common(a->type, b->type);
            a = conv(a, ft); b = conv(b, ft);
            if (perr) return a;
            return fbinop(op, a, b, ty_int, tk);
        }
        if (!cc64_is_int(a->type) || !cc64_is_int(b->type)) { err_tok(tk, "invalid operands to a comparison", 0, 0); return a; }
        Type *t = common_type(a->type, b->type);
        return binop_node(op, conv(a, t), conv(b, t), ty_int, tk);
    }
    case OP_LAND: case OP_LOR:
        a = rv(a); b = rv(b);
        if (!cc64_is_scalar(a->type) || !cc64_is_scalar(b->type)) { err_tok(tk, "invalid operands to && / ||", 0, 0); return a; }
        return binop_node(op, a, b, ty_int, tk);
    }
    return a;
}

static int ceval128(Node *n, unsigned long long *lo, unsigned long long *hi);

/* ------------------------------------------------------------------ */
/* constant expressions */

static int is_i128_node(Node *n) { return n && n->type && n->type->is_i128; }
/* the truth value of an integer constant, __int128 ones too */
static int ctruth(Node *n, int *t)
{
    unsigned long long lo, hi;
    long long v;
    if (is_i128_node(n)) { if (!ceval128(n, &lo, &hi)) return 0; *t = (lo | hi) != 0; return 1; }
    if (!ceval(n, &v)) return 0;
    *t = v != 0;
    return 1;
}

static int addr_off(Node *n, long long *v);

/* the value of a pointer built on an integer constant, as in the
 * offsetof of headers without __builtin_offsetof:
 * (size_t)((char *)&((T *)0)->a.b[3] - (char *)0), (size_t)&((T *)0)->m.
 * The address of a named object is never a constant here. */
static int pconst(Node *n, long long *v)
{
    long long a, b;
    if (!n || !n->type) return 0;
    if (n->type->kind == T_array) return addr_off(n, v);            /* decays */
    switch (n->kind) {
    case N_intlit:
        *v = (long long)n->val64;
        return 1;
    case N_addr:
        return addr_off(n->a, v);
    case N_cast:
        if (n->a->type && (n->a->type->kind == T_ptr || n->a->type->kind == T_array)) return pconst(n->a, v);
        return n->a->type && cc64_is_int(n->a->type) && ceval(n->a, v);
    case N_binop:                                   /* p + i, p - i (i already scaled) */
        if (n->type->kind != T_ptr || (n->op != OP_ADD && n->op != OP_SUB)) return 0;
        if (!pconst(n->a, &a) || !ceval(n->b, &b)) return 0;
        *v = (long long)(n->op == OP_ADD ? (unsigned long long)a + (unsigned long long)b
                                         : (unsigned long long)a - (unsigned long long)b);
        return 1;
    default:
        return 0;
    }
}
static int addr_off(Node *n, long long *v)
{
    long long a;
    if (n->kind == N_deref) return pconst(n->a, v);
    if (n->kind == N_member && n->field && !n->field->is_bitfield) {
        if (!addr_off(n->a, &a)) return 0;
        *v = (long long)((unsigned long long)a + n->field->offset);
        return 1;
    }
    return 0;
}

int ceval(Node *n, long long *out)
{
    if (!n) return 0;
    if (n->type && n->type->is_i128) return 0;      /* 64-bit folding here; ceval128 below */
    long long a, b, c;
    unsigned long long alo, ahi, blo, bhi;
    switch (n->kind) {
    case N_intlit:
        *out = (long long)n->val64;
        return 1;
    case N_cast:
        if (!(cc64_is_int(n->type) || n->type->kind == T_ptr)) return 0;
        if (n->a->type && n->a->type->is_float) return 0;  /* a non-constant one */
        if (is_i128_node(n->a)) {                   /* narrowing an __int128 constant */
            if (!ceval128(n->a, &alo, &ahi)) return 0;
            *out = n->type->is_bool ? ((alo | ahi) != 0) : trunc_to((long long)alo, n->type);
            return 1;
        }
        if (n->a->type && (n->a->type->kind == T_ptr || n->a->type->kind == T_array) && n->a->kind != N_intlit) {
            if (!pconst(n->a, &a)) return 0;       /* offsetof without the builtin */
            *out = n->type->is_bool ? a != 0 : trunc_to(a, n->type);
            return 1;
        }
        if (!cc64_is_int(n->a->type) && n->a->kind != N_intlit) return 0;
        if (!ceval(n->a, &a)) return 0;
        *out = trunc_to(a, n->type);
        return 1;
    case N_unop:
        if (n->a->type && n->a->type->is_float) return 0;
        if (n->op != U_NEG && n->op != U_BNOT) {             /* ! */
            int tv;
            if (!ctruth(n->a, &tv)) return 0;
            *out = !tv;
            return 1;
        }
        if (!ceval(n->a, &a)) return 0;
        if (n->op == U_NEG) *out = trunc_to(0 - a, n->type);
        else *out = trunc_to(~a, n->type);
        return 1;
    case N_ternary: {
        int fk;
        uint64_t fb;
        if (fconst(n->a, &fk, &fb)) return ceval(!fp_iszero(fk, fb) ? n->b : n->c, out);
        if (n->a->type && n->a->type->is_float) return 0;
        if (!ctruth(n->a, &fk)) return 0;
        return ceval(fk ? n->b : n->c, out);
    }
    case N_binop: {
        if (!cc64_is_int(n->a->type) || !cc64_is_int(n->b->type)) return 0;
        if (is_i128_node(n->a) && is_i128_node(n->b)) {   /* comparisons and && || of __int128 */
            if (!ceval128(n->a, &alo, &ahi) || !ceval128(n->b, &blo, &bhi)) return 0;
            int sg = cc64_is_signed(n->a->type);
            unsigned long long ah = ahi, bh = bhi;
            if (sg) { ah ^= 0x8000000000000000ULL; bh ^= 0x8000000000000000ULL; }
            int lt = ah < bh || (ah == bh && alo < blo), eq = ah == bh && alo == blo;
            switch (n->op) {
            case OP_LT: c = lt; break;
            case OP_LE: c = lt || eq; break;
            case OP_GT: c = !lt && !eq; break;
            case OP_GE: c = !lt; break;
            case OP_EQ: c = eq; break;
            case OP_NE: c = !eq; break;
            case OP_LAND: c = (alo | ahi) && (blo | bhi); break;
            case OP_LOR: c = (alo | ahi) || (blo | bhi); break;
            default: return 0;
            }
            *out = c;
            return 1;
        }
        if ((n->op == OP_LAND || n->op == OP_LOR) && (is_i128_node(n->a) || is_i128_node(n->b))) {
            int ta, tb;
            if (!ctruth(n->a, &ta)) return 0;
            if (n->op == OP_LAND && !ta) { *out = 0; return 1; }
            if (n->op == OP_LOR && ta) { *out = 1; return 1; }
            if (!ctruth(n->b, &tb)) return 0;
            *out = tb;
            return 1;
        }
        if (is_i128_node(n->a) || is_i128_node(n->b)) return 0;
        if (!ceval(n->a, &a)) return 0;
        if (n->op == OP_LAND && !a) { *out = 0; return 1; }
        if (n->op == OP_LOR && a) { *out = 1; return 1; }
        if (!ceval(n->b, &b)) return 0;
        Type *t = n->a->type;
        int sg = cc64_is_signed(t);
        unsigned long long ua = (unsigned long long)a, ub = (unsigned long long)b, r = 0;
        switch (n->op) {
        case OP_ADD: c = (long long)(ua + ub); break;
        case OP_SUB: c = (long long)(ua - ub); break;
        case OP_MUL: c = (long long)(ua * ub); break;
        case OP_DIV: case OP_MOD:
            if (b == 0) return 0;
            if (sg) c = sdivmod(a, b, n->op == OP_MOD);
            else { unsigned long long q = cc64_udiv(ua, ub, &r); c = (long long)(n->op == OP_MOD ? r : q); }
            break;
        case OP_BAND: c = a & b; break;
        case OP_BOR: c = a | b; break;
        case OP_XOR: c = a ^ b; break;
        case OP_SHL: c = (long long)(ua << (b & 63)); break;
        case OP_SHR: c = sg ? (a >> (b & 63)) : (long long)(ua >> (b & 63)); break;
        case OP_LT: c = sg ? a < b : ua < ub; break;
        case OP_LE: c = sg ? a <= b : ua <= ub; break;
        case OP_GT: c = sg ? a > b : ua > ub; break;
        case OP_GE: c = sg ? a >= b : ua >= ub; break;
        case OP_EQ: c = a == b; break;
        case OP_NE: c = a != b; break;
        case OP_LAND: c = (a && b); break;
        case OP_LOR: c = (a || b); break;
        default: return 0;
        }
        *out = trunc_to(c, n->type);
        return 1;
    }
    default:
        return 0;
    }
}

int cc64_ceval(Node *n, long long *out) { return ceval(n, out); }


/* any integer constant as 128 bits: its value, sign- or zero-extended by its type */
static int ceval_wide(Node *n, unsigned long long *lo, unsigned long long *hi)
{
    long long v;
    if (is_i128_node(n)) return ceval128(n, lo, hi);
    if (!ceval(n, &v)) return 0;
    *lo = (unsigned long long)v;
    *hi = (cc64_is_signed(n->type) && v < 0) ? ~0ULL : 0;
    return 1;
}

/* constant folding of an __int128 expression (lo, hi: the two halves);
 * no division (0: not a constant) */
static int ceval128(Node *n, unsigned long long *lo, unsigned long long *hi)
{
    unsigned long long al, ah, bl, bh;
    if (!n || !is_i128_node(n)) return n ? ceval_wide(n, lo, hi) : 0;
    int sg = cc64_is_signed(n->type);
    switch (n->kind) {
    case N_intlit:
        *lo = n->val64;
        *hi = (sg && (long long)n->val64 < 0) ? ~0ULL : 0;
        return 1;
    case N_cast:
        if (!cc64_is_int(n->a->type)) return 0;
        return ceval_wide(n->a, lo, hi);
    case N_unop:
        if (!ceval128(n->a, &al, &ah)) return 0;
        if (n->op == U_BNOT) { *lo = ~al; *hi = ~ah; return 1; }
        if (n->op == U_NEG) { *lo = ~al + 1; *hi = ~ah + (*lo == 0); return 1; }
        return 0;
    case N_ternary: {
        long long c;
        if (is_i128_node(n->a)) { if (!ceval128(n->a, &al, &ah)) return 0; c = (al | ah) != 0; }
        else if (!ceval(n->a, &c)) return 0;
        return ceval128(c ? n->b : n->c, lo, hi);
    }
    case N_binop: {
        if (!ceval_wide(n->a, &al, &ah) || !ceval_wide(n->b, &bl, &bh)) return 0;
        unsigned long long c = bl & 127;
        switch (n->op) {
        case OP_ADD: *lo = al + bl; *hi = ah + bh + (*lo < al); return 1;
        case OP_SUB: *lo = al - bl; *hi = ah - bh - (al < bl); return 1;
        case OP_MUL: cc64_mul(al, bl, lo, hi); *hi += al * bh + ah * bl; return 1;
        case OP_BAND: *lo = al & bl; *hi = ah & bh; return 1;
        case OP_BOR: *lo = al | bl; *hi = ah | bh; return 1;
        case OP_XOR: *lo = al ^ bl; *hi = ah ^ bh; return 1;
        case OP_SHL:
            if (c == 0) { *lo = al; *hi = ah; }
            else if (c >= 64) { *hi = al << (c - 64); *lo = 0; }
            else { *hi = (ah << c) | (al >> (64 - c)); *lo = al << c; }
            return 1;
        case OP_SHR: {
            unsigned long long fill = (sg && (long long)ah < 0) ? ~0ULL : 0;
            if (c == 0) { *lo = al; *hi = ah; }
            else if (c >= 64) { *lo = c == 64 ? ah : ((ah >> (c - 64)) | (fill << (128 - c))); *hi = fill; }
            else { *lo = (al >> c) | (ah << (64 - c)); *hi = (ah >> c) | (fill << (64 - c)); }
            return 1;
        }
        default:
            return 0;
        }
    }
    default:
        return 0;
    }
}

int cc64_ceval128(Node *n, unsigned long long *lo, unsigned long long *hi) { return ceval128(n, lo, hi); }

long long const_expr(void)
{
    Token *t = cur();
    Node *n = conditional();
    long long v = 0;
    if (perr) return 0;
    if (!cc64_is_int(n->type) || !ceval(n, &v)) { err_tok(t, "integer constant expression required", 0, 0); return 0; }
    return v;
}
