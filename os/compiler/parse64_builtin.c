/* parse64_builtin.c -- the __builtin_*, __atomic_* and __sync_* functions, va_arg. */
#include "parse64_int.h"

static int builtin_is(const char *nm, const char *w) { return p_streq(nm, w); }

/* va_arg(ap, T) of a struct, union or __int128, by the System V rules:
 * when its eightbytes' classes fit in the registers left, each eightbyte comes from
 * the register save area (INTEGER: gp_offset, 8 bytes; SSE: fp_offset, 16) into a
 * 16-byte temporary; otherwise (or over 16 bytes) T is in overflow_arg_area, aligned
 * to 16 when T needs it, which then moves on by T's size rounded up to 8 */
static Node *va_arg_aggr(Node *ap, Type *ty, Token *t)
{
    if (is_struct(ty) && !ty->strct->complete) { err_tok(t, "va_arg of an incomplete type", 0, 0); return 0; }
    int cls[2], nint, nsse;
    int nr = cc64_classify(ty, cls, &nint, &nsse);
    uint32_t sz = cc64_size(ty), al = cc64_align(ty) > 8 ? 16 : 8;
    if (cc_cxx && is_struct(ty) && cx_abi_empty(ty)) {            /* nothing was passed */
        Node *e = new_temp(array_of(ty_ulong, sz / 8 + 1), t);
        return perr ? 0 : comma_node(ap, deref(mkcast(rv(temp_use(e, t)), ptr_to(ty)), t), t);
    }
    Type *cp = ptr_to(ty_char), *lp = ptr_to(ty_ulong);
    Node *p = new_temp(ap->type, t);
    if (perr) return 0;
    Node *init = set_node(temp_use(p, t), ap, t);
    /* the overflow area: addr = align(overflow_arg_area), overflow_arg_area = addr + size */
    Node *oa = mkcast(tfield(p, "overflow_arg_area", t), cp);
    if (al == 16)
        oa = mkcast(make_binop(OP_BAND, make_binop(OP_ADD, mkcast(oa, ty_ulong), new_intlit(15, ty_ulong, t), t),
                               new_intlit(-16, ty_long, t), t), cp);
    Node *ot = new_temp(cp, t);
    Node *el = comma_node(set_node(temp_use(ot, t), oa, t),
                          comma_node(set_node(tfield(p, "overflow_arg_area", t),
                                              make_binop(OP_ADD, temp_use(ot, t), new_intlit((sz + 7) / 8 * 8, ty_long, t), t), t),
                                     temp_use(ot, t), t), t);
    if (!nr) return comma_node(init, deref(mkcast(el, ptr_to(ty)), t), t);
    /* in registers: gp_offset <= 48 - 8 * nint && fp_offset <= 176 - 16 * nsse */
    Node *cond = 0;
    if (nint) cond = make_binop(OP_LE, tfield(p, "gp_offset", t), new_intlit(48 - 8 * nint, ty_int, t), t);
    if (nsse) {
        Node *c2 = make_binop(OP_LE, tfield(p, "fp_offset", t), new_intlit(176 - 16 * nsse, ty_int, t), t);
        cond = cond ? make_binop(OP_LAND, cond, c2, t) : c2;
    }
    Node *buf = new_temp(array_of(ty_ulong, 2), t);
    if (perr) return 0;
    Node *th = 0;
    for (int k = 0; k < nr; k++) {
        if (!cls[k]) continue;
        const char *off = cls[k] == CC64_SSE ? "fp_offset" : "gp_offset";
        Node *src = mkcast(make_binop(OP_ADD, mkcast(tfield(p, "reg_save_area", t), cp), tfield(p, off, t), t), lp);
        Node *dst = deref(make_binop(OP_ADD, rv(temp_use(buf, t)), new_intlit(k, ty_int, t), t), t);
        Node *e = comma_node(set_node(dst, deref(src, t), t),
                             set_node(tfield(p, off, t),
                                      make_binop(OP_ADD, tfield(p, off, t), new_intlit(cls[k] == CC64_SSE ? 16 : 8, ty_int, t), t), t), t);
        th = th ? comma_node(th, e, t) : e;
    }
    th = comma_node(th, mkcast(rv(temp_use(buf, t)), cp), t);
    Node *addr = ternary_node(cond, th, el, cp, t);
    return comma_node(init, deref(mkcast(addr, ptr_to(ty)), t), t);
}

/* the pointer operand of an atomic builtin: a pointer to a 1/2/4/8-byte scalar */
static Node *atomic_ptr(Token *t, const char *nm)
{
    Node *ptr = rv(assign());
    if (perr) return ptr;
    if (!is_ptr(ptr->type) || !cc64_is_scalar(ptr->type->ptr_to) || ptr->type->ptr_to->is_i128) {
        err_tok(t, "first argument of '", nm, "' must point to an integer or a pointer");
        return ptr;
    }
    return ptr;
}
static void skip_order(void)
{
    /* a memory-order argument: evaluated by gcc at compile time; ignored */
    expect(TOK_COMMA, ",");
    assign();
}

static Node *atomic_node(int op, Node *ptr, Node *val, Type *rt, Token *t)
{
    Node *n = mk(N_atomic, t);
    n->op = op;
    n->a = ptr;
    n->b = val;
    n->type = rt;
    return n;
}

long long fold_intrin(int op, unsigned long long v)
{
    long long r = 0;
    int i;
    switch (op) {
    case INTR_BSWAP16: return (long long)(((v & 0xFF) << 8) | ((v >> 8) & 0xFF));
    case INTR_BSWAP32: return (long long)(((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF));
    case INTR_BSWAP64:
        for (i = 0; i < 8; i++) r = (long long)(((unsigned long long)r << 8) | ((v >> (8 * i)) & 0xFF));
        return r;
    case INTR_CTZ32: case INTR_CTZ64:
        for (i = 0; i < 64 && !((v >> i) & 1); i++) { }
        return i;
    case INTR_CLZ32:
        for (i = 31; i >= 0 && !((v >> i) & 1); i--) r++;
        return r;
    case INTR_CLZ64:
        for (i = 63; i >= 0 && !((v >> i) & 1); i--) r++;
        return r;
    case INTR_POPCNT32: case INTR_POPCNT64:
        for (i = 0; i < 64; i++) r += (long long)((v >> i) & 1);
        return r;
    }
    return 0;
}

/* __builtin_offsetof(type, a.b[3].c) */
static Node *builtin_offsetof(Token *t)
{
    Type *ty = type_name();
    expect(TOK_COMMA, ",");
    long long off = 0;
    for (int first = 1;; first = 0) {
        if (perr) return new_intlit(0, ty_ulong, t);
        if (first || accept(TOK_DOT)) {
            Token *nm = cur();
            expect(TOK_IDENT, "member name");
            if (perr) return new_intlit(0, ty_ulong, t);
            if (!is_struct(ty)) { err_tok(nm, "offsetof needs a struct or union", 0, 0); return new_intlit(0, ty_ulong, t); }
            long long fo = 0;
            Field *f = find_field_path(ty, nm->text, &fo);
            if (!f) { err_tok(nm, "no member named '", nm->text, "'"); return new_intlit(0, ty_ulong, t); }
            off += fo;
            ty = f->type;
        } else if (accept(TOK_LBRACK)) {
            long long i = const_expr();
            expect(TOK_RBRACK, "]");
            if (ty->kind != T_array) { err_tok(t, "offsetof: subscript of a non-array", 0, 0); return new_intlit(0, ty_ulong, t); }
            off += i * (long long)cc64_size(ty->elem);
            ty = ty->elem;
        } else break;
    }
    expect(TOK_RPAR, ")");
    return new_intlit(off, ty_ulong, t);
}

/* nm is base, base "f" or base "l": double, float or long double */
static Type *fsuffix(const char *nm, const char *base)
{
    uint32_t n = p_slen(base);
    if (!p_prefix(nm, base)) return 0;
    if (!nm[n]) return ty_double;
    if (nm[n + 1]) return 0;
    if (nm[n] == 'f') return ty_float;
    if (nm[n] == 'l') return ty_ldouble;
    return 0;
}
/* a type-generic operand: floating stays, an integer becomes double */
static Node *fgeneric(Node *x, Token *t)
{
    x = rv(x);
    if (perr) return x;
    if (cc64_is_int(x->type)) return conv(x, ty_double);
    if (!cc64_is_flt(x->type)) err_tok(t, "a floating argument is needed", 0, 0);
    return x;
}
static Node *fintrin(int op, Node *a, Node *b, Type *rt, Token *t)
{
    Node *n = mk(N_intrin, t);
    n->op = op; n->a = a; n->b = b; n->type = rt;
    return n;
}
/* the floating-point builtins (after '('); 0 if nm is not one */
static Node *float_builtin(Token *t, const char *nm)
{
    Type *ty;
    int k;
    uint64_t x, y;
    if ((ty = fsuffix(nm, "__builtin_inf")) || (ty = fsuffix(nm, "__builtin_huge_val"))) {
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        if (!cc64_is_flt(ty)) { err_tok(t, "long double needs -mlong-double-64", 0, 0); return 0; }
        Node *at = new_intlit(0, ty_int, t);
        return new_fltlit(fp_inf(fpk(ty)), ty, at);
    }
    int sig = p_prefix(nm, "__builtin_nans");           /* a signalling one */
    if ((ty = fsuffix(nm, "__builtin_nan")) || (ty = fsuffix(nm, "__builtin_nans"))) {
        Node *s = assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        while (cc_cxx && s->kind == N_cast) s = s->a;
        if (s->kind != N_strlit) { err_tok(t, "the argument of '", nm, "' must be a string constant"); return 0; }
        if (!cc64_is_flt(ty)) { err_tok(t, "long double needs -mlong-double-64", 0, 0); return 0; }
        /* the payload: a number as strtoull reads it (gcc's nan("1") is 0x7ff8000000000001) */
        unsigned long long pl = 0;
        const char *q = s->sval;
        uint32_t i = 0, n = s->slen, base = 10;
        if (n > 1 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) { base = 16; i = 2; }
        else if (n > 0 && q[0] == '0') base = 8;
        for (; i < n; i++) {
            char c = q[i];
            uint32_t d = (c >= '0' && c <= '9') ? (uint32_t)(c - '0') : (c >= 'a' && c <= 'f') ? (uint32_t)(c - 'a' + 10) :
                         (c >= 'A' && c <= 'F') ? (uint32_t)(c - 'A' + 10) : 99;
            if (d >= base) { err_tok(t, "invalid NaN payload in '", nm, "'"); return 0; }
            pl = pl * base + d;
        }
        uint64_t bits = fp_nan(fpk(ty));
        bits |= fpk(ty) == FP_F32 ? (pl & 0x3FFFFFULL) : (pl & 0x7FFFFFFFFFFFFULL);
        if (sig) {
            bits &= ~(fpk(ty) == FP_F32 ? 0x400000ULL : 0x8000000000000ULL);
            if (!pl) bits |= fpk(ty) == FP_F32 ? 0x200000ULL : 0x4000000000000ULL;
        }
        return new_fltlit(bits, ty, s);
    }
    if ((ty = fsuffix(nm, "__builtin_fabs")) || (ty = fsuffix(nm, "__builtin_sqrt"))) {
        int sq = p_prefix(nm, "__builtin_sqrt");
        Node *a = assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        a = rv(a);
        if (perr) return 0;
        if (!is_arith(a->type)) { err_tok(t, "the argument of '", nm, "' must be a number"); return 0; }
        a = conv(a, ty);
        if (perr) return 0;
        if (!sq && fconst(a, &k, &x)) return new_fltlit(x & (k == FP_F32 ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL), ty, a);
        return fintrin(sq ? INTR_SQRT : INTR_FABS, a, 0, ty, t);
    }
    if ((ty = fsuffix(nm, "__builtin_copysign"))) {
        Node *a = assign();
        expect(TOK_COMMA, ",");
        Node *b = assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        a = rv(a); b = rv(b);
        if (perr) return 0;
        if (!is_arith(a->type) || !is_arith(b->type)) { err_tok(t, "the arguments of '", nm, "' must be numbers"); return 0; }
        a = conv(a, ty); b = conv(b, ty);
        if (perr) return 0;
        if (fconst(a, &k, &x) && fconst(b, &k, &y)) {
            uint64_t sb = k == FP_F32 ? 0x80000000ULL : 0x8000000000000000ULL;
            return new_fltlit((x & ~sb) | (y & sb), ty, a);
        }
        return fintrin(INTR_COPYSIGN, a, b, ty, t);
    }
    {
        static const char *const one[4] = { "__builtin_isnan", "__builtin_isinf", "__builtin_isfinite", "__builtin_signbit" };
        static const int one_op[4] = { INTR_ISNAN, INTR_ISINF, INTR_ISFINITE, INTR_SIGNBIT };
        for (int i = 0; i < 4; i++) {
            if (!builtin_is(nm, one[i]) && !(i == 3 && (builtin_is(nm, "__builtin_signbitf") || builtin_is(nm, "__builtin_signbitl"))))
                continue;
            Node *a = assign();
            expect(TOK_RPAR, ")");
            if (perr) return 0;
            a = fgeneric(a, t);
            if (perr) return 0;
            if (fconst(a, &k, &x)) {
                int v = i == 0 ? fp_isnan(k, x) : i == 1 ? fp_isinf(k, x) : i == 2 ? (!fp_isnan(k, x) && !fp_isinf(k, x))
                                                                         : (int)(x >> (k == FP_F32 ? 31 : 63)) & 1;
                return new_intlit(v, ty_int, t);
            }
            return fintrin(one_op[i], a, 0, ty_int, t);
        }
    }
    {
        static const char *const two[6] = { "__builtin_isgreater", "__builtin_isgreaterequal", "__builtin_isless",
                                            "__builtin_islessequal", "__builtin_islessgreater", "__builtin_isunordered" };
        for (int i = 0; i < 6; i++) {
            if (!builtin_is(nm, two[i])) continue;
            Node *a = assign();
            expect(TOK_COMMA, ",");
            Node *b = assign();
            expect(TOK_RPAR, ")");
            if (perr) return 0;
            a = fgeneric(a, t); b = fgeneric(b, t);
            if (perr) return 0;
            Type *ct = flt_common(a->type, b->type);
            a = conv(a, ct); b = conv(b, ct);
            if (perr) return 0;
            if (fconst(a, &k, &x) && fconst(b, &k, &y)) {
                int c = fp_cmp(k, x, y);
                int v = i == 0 ? c == FP_GT : i == 1 ? (c == FP_GT || c == FP_EQ) : i == 2 ? c == FP_LT :
                        i == 3 ? (c == FP_LT || c == FP_EQ) : i == 4 ? (c == FP_LT || c == FP_GT) : c == FP_UN;
                return new_intlit(v, ty_int, t);
            }
            return fintrin(INTR_ISGREATER + i, a, b, ty_int, t);
        }
    }
    return 0;
}

Node *builtin_call(Token *t)
{
    const char *nm = t->text;
    /* __builtin_memcpy & co: the plain function */
    static const char *const plain[] = { "memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp",
                                         "strncmp", "strcpy", "strncpy", "strchr", "strrchr", "strcat", "abort" };
    for (uint32_t i = 0; i < sizeof plain / sizeof plain[0]; i++)
        if (p_prefix(nm, "__builtin_") && p_streq(nm + 10, plain[i])) {
            Ent *e = lookup(plain[i], 0);
            if (!e || !e->sym || e->sym->kind != SK_FUNC) { err_tok(t, "implicit declaration of '", plain[i], "'"); return 0; }
            Node *f = mk(N_ident, t);
            f->sym = e->sym; f->name = e->sym->name; f->type = e->sym->type;
            expect(TOK_LPAR, "(");
            if (perr) return 0;
            return call(f, t);
        }
    expect(TOK_LPAR, "(");
    if (perr) return 0;
    if (builtin_is(nm, "__builtin_alloca")) {
        /* 16-byte aligned stack memory, released when the function returns */
        Node *sz = rv(assign());
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        if (!cur_fn) { err_tok(t, "__builtin_alloca outside a function", 0, 0); return 0; }
        if (!cc64_is_int(sz->type)) { err_tok(t, "the size given to __builtin_alloca is not an integer", 0, 0); return 0; }
        return stack_intrin(INTR_ALLOCA, conv(sz, ty_ulong), ptr_to(ty_void), t);
    }
    if (builtin_is(nm, "__builtin_frame_address") || builtin_is(nm, "__builtin_return_address")) {
        Node *lv = assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        long long l;
        if (!ceval(promote(lv), &l) || l < 0 || l > 64) { err_tok(t, "the argument of '", nm, "' must be a small constant"); return 0; }
        Type *vpp = ptr_to(ptr_to(ty_void));
        Node *f = mk(N_frameaddr, t);
        f->type = ptr_to(ty_void);
        for (long long i = 0; i < l; i++) f = rv(deref(mkcast(f, vpp), t));     /* the saved rbp */
        if (builtin_is(nm, "__builtin_return_address"))
            f = rv(deref(mkcast(make_binop(OP_ADD, mkcast(f, ptr_to(ty_char)), new_intlit(8, ty_long, t), t), vpp), t));
        return mkcast(f, ptr_to(ty_void));
    }
    if (builtin_is(nm, "__builtin_va_start")) {
        Node *ap = rv(assign());
        expect(TOK_COMMA, ",");
        assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        if (!cur_variadic) { err_tok(t, "va_start used in a function without '...'", 0, 0); return 0; }
        if (!is_ptr(ap->type) || ap->type->ptr_to->kind != T_struct || ap->type->ptr_to->strct != ty_va_tag->strct)
            { err_tok(t, "va_start needs a va_list", 0, 0); return 0; }
        Node *p = new_temp(ap->type, t);
        Node *e = set_node(temp_use(p, t), ap, t);
        e = comma_node(e, set_node(tfield(p, "gp_offset", t), new_intlit(8 * cur_va_gp, ty_int, t), t), t);
        e = comma_node(e, set_node(tfield(p, "fp_offset", t), new_intlit(48 + 16 * cur_va_sse, ty_int, t), t), t);
        Node *in = frame_char(t);
        in->a->op = 1;                          /* the incoming frame (a realigned one's differs) */
        e = comma_node(e, set_node(tfield(p, "overflow_arg_area", t),
                                   make_binop(OP_ADD, in, new_intlit(16 + 8 * cur_va_stack, ty_long, t), t), t), t);
        e = comma_node(e, set_node(tfield(p, "reg_save_area", t),
                                   make_binop(OP_ADD, frame_char(t), new_intlit(cur_va_save, ty_long, t), t), t), t);
        return mkcast(e, ty_void);
    }
    if (builtin_is(nm, "__builtin_va_arg")) {
        Node *ap = rv(assign());
        expect(TOK_COMMA, ",");
        Type *ty = type_name();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        if (!is_ptr(ap->type) || ap->type->ptr_to->kind != T_struct || ap->type->ptr_to->strct != ty_va_tag->strct)
            { err_tok(t, "va_arg needs a va_list", 0, 0); return 0; }
        if (is_struct(ty) || ty->is_i128) return va_arg_aggr(ap, ty, t);
        if (!cc64_is_scalar(ty)) { err_tok(t, "va_arg of this type is not supported", 0, 0); return 0; }
        if (ty->is_float && (!cc64_is_flt(ty) || cc_no_sse)) { err_tok(t, "va_arg of this floating type is not supported here", 0, 0); return 0; }
        /* a floating argument: fp_offset, 16 bytes a register, up to 176 */
        const char *off = cc64_is_flt(ty) ? "fp_offset" : "gp_offset";
        int lim = cc64_is_flt(ty) ? 176 : 48, step = cc64_is_flt(ty) ? 16 : 8;
        Type *cp = ptr_to(ty_char);
        Node *p = new_temp(ap->type, t);
        Node *init = set_node(temp_use(p, t), ap, t);
        Node *cond = make_binop(OP_LT, tfield(p, off, t), new_intlit(lim, ty_int, t), t);
        Node *th = comma_node(set_node(tfield(p, off, t),
                                       make_binop(OP_ADD, tfield(p, off, t), new_intlit(step, ty_int, t), t), t),
                              make_binop(OP_SUB, make_binop(OP_ADD, mkcast(tfield(p, "reg_save_area", t), cp),
                                                            tfield(p, off, t), t),
                                         new_intlit(step, ty_int, t), t), t);
        Node *el = comma_node(set_node(tfield(p, "overflow_arg_area", t),
                                       make_binop(OP_ADD, mkcast(tfield(p, "overflow_arg_area", t), cp), new_intlit(8, ty_int, t), t), t),
                              make_binop(OP_SUB, mkcast(tfield(p, "overflow_arg_area", t), cp), new_intlit(8, ty_int, t), t), t);
        Node *addr = ternary_node(cond, th, el, cp, t);
        return comma_node(init, deref(mkcast(addr, ptr_to(ty)), t), t);
    }
    if (builtin_is(nm, "__builtin_va_end")) {
        Node *ap = rv(assign());
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        return mkcast(ap, ty_void);
    }
    if (builtin_is(nm, "__builtin_va_copy")) {
        Node *d = rv(assign());
        expect(TOK_COMMA, ",");
        Node *sr = rv(assign());
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        if (!is_ptr(d->type) || !is_ptr(sr->type) || d->type->ptr_to->kind != T_struct || sr->type->ptr_to->kind != T_struct)
            { err_tok(t, "va_copy needs two va_lists", 0, 0); return 0; }
        return mkcast(set_node(deref(d, t), deref(sr, t), t), ty_void);
    }
    {
        Node *f = float_builtin(t, nm);
        if (f || perr) return f;
    }
    {
        int op = 0;
        Type *at = 0, *rt = ty_int;
        if (builtin_is(nm, "__builtin_bswap16")) { op = INTR_BSWAP16; at = ty_ushort; rt = ty_ushort; }
        else if (builtin_is(nm, "__builtin_bswap32")) { op = INTR_BSWAP32; at = ty_uint; rt = ty_uint; }
        else if (builtin_is(nm, "__builtin_bswap64")) { op = INTR_BSWAP64; at = ty_ulong; rt = ty_ulong; }
        else if (builtin_is(nm, "__builtin_ctz")) { op = INTR_CTZ32; at = ty_uint; }
        else if (builtin_is(nm, "__builtin_ctzl") || builtin_is(nm, "__builtin_ctzll")) { op = INTR_CTZ64; at = ty_ulong; }
        else if (builtin_is(nm, "__builtin_clz")) { op = INTR_CLZ32; at = ty_uint; }
        else if (builtin_is(nm, "__builtin_clzl") || builtin_is(nm, "__builtin_clzll")) { op = INTR_CLZ64; at = ty_ulong; }
        else if (builtin_is(nm, "__builtin_popcount")) { op = INTR_POPCNT32; at = ty_uint; }
        else if (builtin_is(nm, "__builtin_popcountl") || builtin_is(nm, "__builtin_popcountll")) { op = INTR_POPCNT64; at = ty_ulong; }
        if (op) {
            Node *x = assign();
            expect(TOK_RPAR, ")");
            if (perr) return 0;
            x = rv(x);
            if (!cc64_is_int(x->type)) { err_tok(t, "the argument of '", nm, "' must be an integer"); return 0; }
            x = conv(promote(x), at);
            long long v;
            if (ceval(x, &v)) return new_intlit(trunc_to(fold_intrin(op, (unsigned long long)v), rt), rt, t);
            Node *n = mk(N_intrin, t);
            n->op = op; n->a = x; n->type = rt;
            return n;
        }
    }
    if (builtin_is(nm, "__builtin_ffs") || builtin_is(nm, "__builtin_ffsl") || builtin_is(nm, "__builtin_ffsll")) {
        /* 0 for 0, else 1 + the index of the lowest set bit: (tmp = x) ? ctz(tmp) + 1 : 0 */
        int wide = !builtin_is(nm, "__builtin_ffs");
        Type *at = wide ? ty_ulong : ty_uint;
        Node *x = assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        x = rv(x);
        if (!cc64_is_int(x->type)) { err_tok(t, "the argument of '", nm, "' must be an integer"); return 0; }
        x = conv(conv(promote(x), wide ? ty_long : ty_int), at);
        long long v;
        if (ceval(x, &v)) {
            unsigned long long u = (unsigned long long)v;
            int r = 0;
            if (u) { r = 1; while (!(u & 1)) { u >>= 1; r++; } }
            return new_intlit(r, ty_int, t);
        }
        Node *tmp = new_temp(at, t);
        Node *z = mk(N_intrin, t);
        z->op = wide ? INTR_CTZ64 : INTR_CTZ32;
        z->a = temp_use(tmp, t);
        z->type = ty_int;
        Node *one = binop_node(OP_ADD, z, new_intlit(1, ty_int, t), ty_int, t);
        return ternary_node(set_node(tmp, x, t), one, new_intlit(0, ty_int, t), ty_int, t);
    }
    if (builtin_is(nm, "__builtin_expect")) {
        Node *e = assign();
        expect(TOK_COMMA, ",");
        assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        e = rv(e);
        if (!cc64_is_scalar(e->type)) { err_tok(t, "__builtin_expect needs an integer", 0, 0); return 0; }
        return conv(promote(e), ty_long);
    }
    if (builtin_is(nm, "__builtin_unreachable")) {
        expect(TOK_RPAR, ")");
        return mkcast(new_intlit(0, ty_int, t), ty_void);
    }
    if (builtin_is(nm, "__builtin_trap")) {
        expect(TOK_RPAR, ")");
        Node *n = mk(N_intrin, t);
        n->op = INTR_TRAP; n->type = ty_void;
        return n;
    }
    if (builtin_is(nm, "__builtin_offsetof")) return builtin_offsetof(t);
    if (builtin_is(nm, "__builtin_constant_p")) {
        Node *e = assign();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        long long v;
        e = rv(e);
        return new_intlit(cc64_is_int(e->type) && ceval(e, &v), ty_int, t);
    }
    /* atomics: every one sequentially consistent */
    if (p_prefix(nm, "__atomic_") || p_prefix(nm, "__sync_")) {
        int sync = p_prefix(nm, "__sync_");
        const char *op = nm + (sync ? 7 : 9);
        if (p_streq(op, "thread_fence") || p_streq(op, "signal_fence") || p_streq(op, "synchronize")) {
            long long o = 5;
            if (!sync) { Node *ord = assign(); if (!perr && !ceval(promote(ord), &o)) o = 5; }
            expect(TOK_RPAR, ")");
            if (perr) return 0;
            if (p_streq(op, "signal_fence") || o != 5) return mkcast(new_intlit(0, ty_int, t), ty_void);
            return atomic_node(AT_FENCE, 0, 0, ty_void, t);
        }
        Node *ptr = atomic_ptr(t, nm);
        if (perr) return 0;
        Type *vt = ptr->type->ptr_to;
        Type *ut = unqual(vt);
        if (p_streq(op, "load_n")) {
            skip_order(); expect(TOK_RPAR, ")");
            return atomic_node(AT_LOAD, ptr, 0, ut, t);
        }
        if (p_streq(op, "lock_release")) {
            expect(TOK_RPAR, ")");
            return atomic_node(AT_STORE, ptr, conv(new_intlit(0, ty_int, t), ut), ty_void, t);
        }
        expect(TOK_COMMA, ",");
        Node *v = rv(assign());
        if (perr) return 0;
        /* the generic forms: values through pointers (CPython's pyatomic_gcc.h
         * uses them for float and double too) */
        if (!sync && (p_streq(op, "load") || p_streq(op, "store") || p_streq(op, "exchange"))) {
            if (!is_ptr(v->type) || cc64_size(v->type->ptr_to) != cc64_size(vt))
                { err_tok(t, "the second argument of '", nm, "' must point to the same type"); return 0; }
            if (p_streq(op, "load")) {
                skip_order(); expect(TOK_RPAR, ")");
                if (perr) return 0;
                return mkcast(set_node(deref(v, t), atomic_node(AT_LOAD, ptr, 0, ut, t), t), ty_void);
            }
            if (p_streq(op, "store")) {
                skip_order(); expect(TOK_RPAR, ")");
                if (perr) return 0;
                return atomic_node(AT_STORE, ptr, conv(rv(deref(v, t)), ut), ty_void, t);
            }
            expect(TOK_COMMA, ",");
            Node *r = rv(assign());
            skip_order(); expect(TOK_RPAR, ")");
            if (perr) return 0;
            if (!is_ptr(r->type) || cc64_size(r->type->ptr_to) != cc64_size(vt))
                { err_tok(t, "the third argument of '", nm, "' must point to the same type"); return 0; }
            return mkcast(set_node(deref(r, t), atomic_node(AT_XCHG, ptr, conv(rv(deref(v, t)), ut), ut, t), t), ty_void);
        }
        if (p_streq(op, "store_n")) {
            skip_order(); expect(TOK_RPAR, ")");
            return atomic_node(AT_STORE, ptr, conv(v, ut), ty_void, t);
        }
        if (p_streq(op, "exchange_n") || p_streq(op, "lock_test_and_set")) {
            if (!sync) skip_order();
            expect(TOK_RPAR, ")");
            return atomic_node(AT_XCHG, ptr, conv(v, ut), ut, t);
        }
        if (p_streq(op, "val_compare_and_swap") || p_streq(op, "bool_compare_and_swap")) {
            expect(TOK_COMMA, ",");
            Node *nv = rv(assign());
            expect(TOK_RPAR, ")");
            if (perr) return 0;
            Node *n = atomic_node(AT_CAS, ptr, conv(nv, ut), ut, t);
            n->c = conv(v, ut);
            if (p_streq(op, "bool_compare_and_swap")) { n->ival = 1; n->type = ty_int; }
            return n;
        }
        if (p_streq(op, "compare_exchange_n") || p_streq(op, "compare_exchange")) {
            /* (exp = expected, old = CAS(p, *exp, desired), old == *exp ? 1 : (*exp = old, 0));
             * the generic form takes the desired value through a pointer */
            Node *exp = v;
            expect(TOK_COMMA, ",");
            Node *des = rv(assign());
            skip_order(); skip_order(); skip_order();
            expect(TOK_RPAR, ")");
            if (perr) return 0;
            if (vt->is_float) { err_tok(t, "'", nm, "' on a floating object is not supported"); return 0; }
            if (p_streq(op, "compare_exchange")) {
                if (!is_ptr(des->type)) { err_tok(t, "third argument of '", nm, "' must be a pointer"); return 0; }
                des = rv(deref(des, t));
            }
            if (!is_ptr(exp->type)) { err_tok(t, "second argument of '", nm, "' must be a pointer"); return 0; }
            Node *te = new_temp(exp->type, t);
            Node *to = new_temp(ut, t);
            Node *e = set_node(temp_use(te, t), exp, t);
            Node *cas = atomic_node(AT_CAS, ptr, conv(des, ut), ut, t);
            cas->c = conv(rv(deref(temp_use(te, t), t)), ut);
            e = comma_node(e, set_node(temp_use(to, t), cas, t), t);
            Node *ok = make_binop(OP_EQ, temp_use(to, t), rv(deref(temp_use(te, t), t)), t);
            Node *fail = comma_node(set_node(deref(temp_use(te, t), t), temp_use(to, t), t), new_intlit(0, ty_int, t), t);
            return comma_node(e, ternary_node(ok, new_intlit(1, ty_int, t), fail, ty_int, t), t);
        }
        /* read-modify-write: fetch_OP returns the old value, OP_fetch the new one */
        int rop = 0, old = 0;
        if (p_streq(op, "fetch_add") || p_streq(op, "fetch_and_add")) { rop = OP_ADD; old = 1; }
        else if (p_streq(op, "fetch_sub") || p_streq(op, "fetch_and_sub")) { rop = OP_SUB; old = 1; }
        else if (p_streq(op, "fetch_and") || p_streq(op, "fetch_and_and")) { rop = OP_BAND; old = 1; }
        else if (p_streq(op, "fetch_or") || p_streq(op, "fetch_and_or")) { rop = OP_BOR; old = 1; }
        else if (p_streq(op, "fetch_xor") || p_streq(op, "fetch_and_xor")) { rop = OP_XOR; old = 1; }
        else if (p_streq(op, "add_fetch") || p_streq(op, "add_and_fetch")) rop = OP_ADD;
        else if (p_streq(op, "sub_fetch") || p_streq(op, "sub_and_fetch")) rop = OP_SUB;
        else if (p_streq(op, "and_fetch") || p_streq(op, "and_and_fetch")) rop = OP_BAND;
        else if (p_streq(op, "or_fetch") || p_streq(op, "or_and_fetch")) rop = OP_BOR;
        else if (p_streq(op, "xor_fetch") || p_streq(op, "xor_and_fetch")) rop = OP_XOR;
        if (!rop) { err_tok(t, "unsupported builtin '", nm, "'"); return 0; }
        if (vt->is_float) { err_tok(t, "floating operand of '", nm, "' is not supported"); return 0; }
        if (!sync) skip_order();
        expect(TOK_RPAR, ")");
        if (perr) return 0;
        if (vt->kind == T_ptr) {
            /* a pointer: the count is in bytes, as gcc has it */
            Node *n = atomic_node(rop, mkcast(ptr, ptr_to(ty_ulong)), conv(v, ty_ulong), ty_ulong, t);
            n->ival = (uint32_t)old;
            return mkcast(n, ut);
        }
        Node *n = atomic_node(rop, ptr, conv(v, ut), ut, t);
        n->ival = (uint32_t)old;
        return n;
    }
    err_tok(t, "unsupported builtin '", nm, "'");
    return 0;
}
