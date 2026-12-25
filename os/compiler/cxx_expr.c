/* cxx_expr.c -- expressions: reading them, literals, sizeof and its like, new and delete.  What the
 * operators and casts make of their operands is in cxx_expr_op.c, calls and builtins in cxx_expr_call.c.
 *
 * Recursive descent over T[P], with the types and the overloads settled on the
 * way.  What comes out is the tree cxx.h describes: C's nodes with C++ types and a
 * value category (Node.cat), the N_cx* kinds for the rest.  A node that names an
 * object has cs = its CxSym (sym = 0); "the value of" a glvalue is a copy of its
 * node with cat = CAT_PR (cx_rvalue()).
 *
 * Pointer arithmetic counts elements here (Node.cxf2 = 1; lowering scales it);
 * C's nodes, from builtin_call(), are scaled already (cxf2 = 0).
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx_expr.h"

Token *amp_at;           /* the operand of an unary & starts here: &C::m needs no object */
int amp_null;            /* it was used so */
Token *id_at;            /* where the name in hand starts */

/* ------------------------------------------------------------------ */
/* operators and their tokens */
int op_tok(int op)
{
    switch (op) {
    case OP_ADD: return TOK_PLUS; case OP_SUB: return TOK_MINUS; case OP_MUL: return TOK_STAR; case OP_DIV: return TOK_SLASH;
    case OP_MOD: return TOK_PCT; case OP_LT: return TOK_LT; case OP_LE: return TOK_LE; case OP_GT: return TOK_GT; case OP_GE: return TOK_GE;
    case OP_EQ: return TOK_EQ; case OP_NE: return TOK_NE; case OP_LAND: return TOK_LAND; case OP_LOR: return TOK_LOR;
    case OP_BAND: return TOK_AMP; case OP_BOR: return TOK_OR; case OP_XOR: return TOK_XOR; case OP_SHL: return TOK_SHL; case OP_SHR: return TOK_SHR;
    case OP_CMP3: return TOK_SPACESHIP;
    }
    return 0;
}
int opassign_tok(int op)
{
    switch (op) {
    case OP_ASSIGN: return TOK_ASSIGN; case OP_ADD: return TOK_PLUSASSIGN; case OP_SUB: return TOK_MINUSASSIGN; case OP_MUL: return TOK_STARASSIGN;
    case OP_DIV: return TOK_SLASHASSIGN; case OP_MOD: return TOK_PCTASSIGN; case OP_BAND: return TOK_AMPASSIGN; case OP_BOR: return TOK_ORASSIGN;
    case OP_XOR: return TOK_XORASSIGN; case OP_SHL: return TOK_SHLASSIGN; case OP_SHR: return TOK_SHRASSIGN;
    }
    return 0;
}
/* the binary operator at P and its precedence; 0 = none.  *len = its tokens */
static int binop_at(int *prec, int *len)
{
    TokenKind k = peek();
    *len = 1;
    switch (k) {
    case TOK_STAR: *prec = 12; return OP_MUL;
    case TOK_SLASH: *prec = 12; return OP_DIV;
    case TOK_PCT: *prec = 12; return OP_MOD;
    case TOK_PLUS: *prec = 11; return OP_ADD;
    case TOK_MINUS: *prec = 11; return OP_SUB;
    case TOK_SHL: *prec = 10; return OP_SHL;
    case TOK_SHR: *prec = 10; return cx_nogt ? 0 : OP_SHR;
    case TOK_SPACESHIP: *prec = 9; return OP_CMP3;
    case TOK_LT: *prec = 8; return OP_LT;
    case TOK_LE: *prec = 8; return OP_LE;
    case TOK_GE: *prec = 8; return OP_GE;
    case TOK_GT:
        if (cx_nogt) return 0;
        if (cur()->lflags == 1 && peek_at(1) == TOK_GT) { *len = 2; *prec = 10; return OP_SHR; }        /* >> is two tokens (lex.c) */
        *prec = 8;
        return OP_GT;
    case TOK_EQ: *prec = 7; return OP_EQ;
    case TOK_NE: *prec = 7; return OP_NE;
    case TOK_AMP: *prec = 6; return OP_BAND;
    case TOK_XOR: *prec = 5; return OP_XOR;
    case TOK_OR: *prec = 4; return OP_BOR;
    case TOK_LAND: *prec = 3; return OP_LAND;
    case TOK_LOR: *prec = 2; return OP_LOR;
    default: return 0;
    }
}

/* ------------------------------------------------------------------ */
/* literals */
static Type *lit_int_type(Token *t)
{
    unsigned long long v = t->ival64;
    int fl = t->lflags, u = fl & CC_LIT_U, l = fl & CC_LIT_L, ll = fl & CC_LIT_LL, nd = fl & CC_LIT_NONDEC;
    if (ll) return !u && v <= 0x7FFFFFFFFFFFFFFFULL ? ty_llong : ty_ullong;
    if (!l && !u && v <= 0x7FFFFFFFULL) return ty_int;
    if (!l && (u || nd) && v <= 0xFFFFFFFFULL) return ty_uint;
    if (!u && v <= 0x7FFFFFFFFFFFFFFFULL) return ty_long;
    return ty_ulong;
}
static Type *char_lit_type(int enc)
{
    return enc == CC_ENC_W ? ty_wchar : enc == CC_ENC_16 ? ty_char16 : enc == CC_ENC_32 ? ty_char32 : enc == CC_ENC_8 ? (cc_cxx >= 20 ? ty_char8 : ty_char) : enc == CC_ENC_MULTI ? ty_int : ty_char;
}
/* a literal with a user-defined suffix: operator""SFX */
static Node *user_lit(const char *sfx, Node *lit, const char *raw, int what, uint32_t len, Token *t)
{
    CxLook lk;
    const char *name = cx_intern(cx_fmt("operator\"\"%s", sfx));
    if (!cx_lookup(name, &lk, 0)) { cx_err(t, "unknown literal suffix '%s': no '%s'", sfx, name); return lit; }
    CxSet s = lk.set;
    if (!s.n) cx_set_add(&s, lk.sym);
    CxSym *f = 0;
    Node *args = 0;
    for (int i = 0; i < s.n && !f; i++) {
        CxSym *g = cx_strip_using(s.v[i]);
        if (g->kind != CS_FUNC || !g->fn->params) continue;
        Type *p = cx_setcv(g->fn->params->type, 0);
        if (what == 0 && cx_is_int(p) && p->kind == T_ulong) { f = g; args = cx_int((long long)lit->val64, p, t); }
        else if (what == 1 && cx_is_flt(p) && p->is_ldbl) { f = g; args = lit; }
        else if (what == 2 && cx_same_uq(p, lit->type)) { f = g; args = lit; }
        else if (what == 3 && g->fn->nparams == 2 && cx_is_ptr(p) && cx_same_uq(p->ptr_to, lit->type->elem)) { f = g; args = cx_copy(lit); args->next = cx_int(len, ty_ulong, t); }
    }
    for (int i = 0; i < s.n && !f && what < 2 && raw; i++) {
        CxSym *g = cx_strip_using(s.v[i]);
        if (g->kind == CS_FUNC && g->fn->nparams == 1 && cx_is_ptr(g->fn->params->type)) { f = g; args = new_strlit_of(raw, p_slen(raw), cx_addcv(ty_char, 1), t); args->cat = CAT_LV; }
    }
    if (!f) {
        Node *r = cx_tmpl_literal(&s, what < 2 ? raw : 0, what == 3 ? lit : 0, t);
        if (r || perr) return r ? r : lit;
        cx_err(t, "no '%s' takes this literal", name);
        return lit;
    }
    return cx_call_fn(f, 0, args, 0, 0, t);
}
static Node *literal(Token *t)
{
    switch (t->kind) {
    case TOK_INTLIT: {
        P++;
        Node *n = cx_int((long long)t->ival64, lit_int_type(t), t);
        if (t->udl) return user_lit(t->udl, n, t->raw, 0, 0, t);
        if (!t->ival64) n->cxf |= CXF_ZERO;
        return n;
    }
    case TOK_CHARLIT: {
        P++;
        Type *ty = char_lit_type(t->lflags);
        Node *n = cx_int(trunc_to((long long)t->ival64, ty), ty, t);
        return t->udl ? user_lit(t->udl, n, 0, 2, 0, t) : n;
    }
    case TOK_FLTLIT: {
        P++;
        Type *ty = (t->lflags & CC_LIT_F) ? ty_float : (t->lflags & CC_LIT_L) || t->udl ? ty_ldouble : ty_double;
        uint64_t bits = 0;
        if (!cc64_is_flt(ty)) { cx_err(t, "long double constants need -mlong-double-64"); return cx_zero(t); }
        if (cc_no_sse && !cx_uneval) { cx_err(t, "floating point with -mgeneral-regs-only / -mno-sse"); return cx_zero(t); }
        if (fp_parse(t->text, t->slen, fpk(ty), &bits)) { cx_err(t, "invalid floating constant '%s'", t->text); return cx_zero(t); }
        Node *n = new_fltlit(bits, ty, cx_int(0, ty_int, t));
        return t->udl ? user_lit(t->udl, n, t->raw, 1, 0, t) : n;
    }
    default: {
        uint32_t total = 0;
        int k = P, enc = 0;
        const char *udl = 0;
        for (; k < NT && T[k].kind == TOK_STRLIT; k++) { total += T[k].slen; if (T[k].lflags) enc = T[k].lflags; if (T[k].udl) udl = T[k].udl; }
        Type *el = enc == CC_ENC_W ? ty_wchar : enc == CC_ENC_16 ? ty_char16 : enc == CC_ENC_32 ? ty_char32 : enc == CC_ENC_8 && cc_cxx >= 20 ? ty_char8 : ty_char;
        uint32_t w = cc64_size(el), mul = 1;
        for (int i = P; i < k; i++) if (w > 1 && !T[i].lflags) mul = w;
        char *buf = (char *)heap_alloc(total * mul + 4);
        uint32_t at = 0;
        for (; P < k; P++)
            for (uint32_t i = 0; i < T[P].slen; i++) {
                buf[at++] = T[P].sval[i];
                if (w > 1 && !T[P].lflags) {            /* "a" next to L"b" */
                    if ((unsigned char)T[P].sval[i] >= 128) { cx_err(t, "a string joined from different kinds holds a character outside ASCII"); return cx_zero(t); }
                    for (uint32_t j = 1; j < w; j++) buf[at++] = 0;
                }
            }
        for (uint32_t j = 0; j < 4; j++) buf[at + j < total * mul + 4 ? at + j : at] = 0;
        Node *n = new_strlit_of(buf, at, cx_addcv(el, 1), t);
        n->cat = CAT_LV;
        return udl ? user_lit(udl, n, 0, 3, at / w, t) : n;
    }
    }
}

/* ------------------------------------------------------------------ */
/* sizeof, alignof, noexcept, decltype */
/* a set with one function, not called: an lvalue; &f and &C::f: a pointer */
Node *one_function(Node *n)
{
    int addr = n->op;
    n = cx_rvalue(n);
    return perr || addr || n->type->kind != T_ptr ? n : cx_lref(n, CAT_LV);
}
Type *cx_decltype(void)
{
    Token *t = cur();
    if (P >= 2 && T[P - 2].kind == TOK_DECLTYPE && p_streq(T[P - 2].text, "__underlying_type")) {
        /* __underlying_type(E): the same places, another question */
        Type *e = cx_type_id();
        if (perr) return ty_int;
        expect(TOK_RPAR, ")");
        if (!cx_is_enum(e)) { cx_err(t, "'%t' is not an enumeration", e); return ty_int; }
        if (!(e->cs->val & 4)) { cx_err(t, "'%t' is an incomplete type", e); return ty_int; }
        return cx_enum_under(e);
    }
    Type *r = 0;
    int p = P, sn = cx_nogt;
    cx_uneval++;
    cx_nogt = 0;
    /* a name or a member access without parentheses: what it was declared as */
    CxName n;
    CxLook lk;
    int simple = 0;
    if (peek() == TOK_IDENT || peek() == TOK_COLCOL) {
        if (cx_parse_name(&n, PN_QUIET) && peek() == TOK_RPAR && n.kind == NM_ID && !n.tmpl) {
            int ok = n.scope ? cx_lookup_in(n.scope, n.name, &lk, 0) : cx_lookup(n.name, &lk, 0);
            CxSym *s = ok && !cx_look_amb(&lk, n.name, n.tok) ? cx_strip_using(lk.sym) : 0;
            if (s && (s->kind == CS_VAR || s->kind == CS_FIELD || s->kind == CS_BIND)) { r = s->type; simple = 1; if (cx_is_auto(r)) { cx_err(t, "'%s' is used before its type is deduced", n.name); } }
            else if (s && s->kind == CS_FUNC && lk.set.n <= 1) { r = cx_fn_ref(s, t)->type; simple = 1; }
        }
        if (!simple) P = p;
    }
    if (!simple && !perr) {
        Node *e = cx_expr();
        int fn = NK(e) == N_cxover && !e->op && !(e->cxf & CXF_PAREN);         /* f<int> */
        if (!perr && NK(e) == N_cxover) e = one_function(e);
        if (!perr && NK(e) == N_cxpmcall) cx_rvalue(e);         /* an error */
        if (!perr) {
            if (fn) r = e->type;
            else if (e->kind == N_member && e->cs && !(e->cxf & CXF_PAREN) && e->cs->kind == CS_FIELD) r = e->cs->type;
            else if (e->kind == N_ident && e->cs && e->cs->kind == CS_VAR && !(e->cxf & CXF_PAREN)) r = e->cs->type;
            else if (e->cat == CAT_LV) r = cx_ref(e->type, 0);
            else if (e->cat == CAT_XV) r = cx_ref(e->type, 1);
            else r = e->type;
        }
    }
    cx_uneval--;
    cx_nogt = sn;
    expect(TOK_RPAR, ")");
    return r ? r : ty_int;
}
static Node *size_of(Token *t, int align)
{
    Type *ty;
    P++;
    if (peek() == TOK_ELLIPSIS) return cx_int(cx_sizeof_pack(t), ty_ulong, t);
    int sp = P;
    if (peek() == TOK_LPAR && (P++, cx_is_type_id())) {
        ty = cx_type_id();
        expect(TOK_RPAR, ")");
        if (perr) return cx_zero(t);
        if (peek() == TOK_LBRACE && !align) { P = sp; ty = 0; }
    } else { P = sp; ty = 0; }
    if (!ty) {
        cx_uneval++;
        Node *e = cx_unary();
        cx_uneval--;
        if (perr) return cx_zero(t);
        if (NK(e) == N_cxover && e->op) { e = cx_rvalue(e); if (perr) return cx_zero(t); }         /* &f, &C::f */
        if (NK(e) == N_cxover) { cx_err(t, "'%s' of a function", align ? "alignof" : "sizeof"); return cx_zero(t); }
        if (bitf(e)) { cx_err(t, "'%s' of a bit-field", align ? "alignof" : "sizeof"); return cx_zero(t); }
        if (align && e->cs && e->cs->align > cc64_align(e->type)) return cx_int(e->cs->align, ty_ulong, t);
        ty = e->type;
    }
    ty = cx_noref(ty);
    if (align && (ty->kind == T_void || ty->kind == T_func)) { cx_err(t, "'alignof' of '%t'", ty); return cx_zero(t); }
    if (ty->kind == T_void || ty->kind == T_func) return cx_int(1, ty_ulong, t);        /* as g++ (with a warning) */
    if (cx_arr_of_unknown(ty) && align) ty = ty->elem;
    if (!cx_need_complete(ty, t)) return cx_zero(t);
    return cx_int(align ? (long long)cc64_align(ty) : (long long)cx_sizeof(ty), ty_ulong, t);
}

int cx_has_effects(Node *n)
{
    for (; n; n = 0) {
        switch (NK(n)) {
        case N_intlit: case N_charlit: case N_strlit: case N_cxthis: case N_cxover: case N_cxzero: case N_cxconst: case N_cxisconst: return 0;
        case N_ident: return (cx_cv(n->type) & 2) != 0;
        case N_deref: case N_member:
            if (cx_cv(n->type) & 2) return 1;
            return cx_has_effects(n->a);
        case N_addr: case N_cast: case N_unop: case N_cxbase: case N_cxload: case N_cxbitcast: return cx_has_effects(n->a);
        case N_binop: case N_comma: return cx_has_effects(n->a) || cx_has_effects(n->b);
        case N_ternary: return cx_has_effects(n->a) || cx_has_effects(n->b) || cx_has_effects(n->c);
        case N_cxtemp: return cx_has_effects(n->a) || (n->type && !cx_is_trivial_dtor(n->type));
        case N_cxagg: for (Node *i = n->params; i; i = i->next) if (cx_has_effects(i->b)) return 1; return 0;
        case N_cxfill: return cx_has_effects(n->a);
        default: return 1;
        }
    }
    return 0;
}
/* no part of it can throw */
int cx_noexcept_full(Node *n)
{
    if (!cx_noexcept_of(n)) return 0;
    Type *t = n && n->cat == CAT_PR && NK(n) != N_cxover ? n->type : 0;
    while (t && t->kind == T_array) t = t->elem;
    CxClass *c = t ? cx_class_of(t) : 0;
    return !c || !cx_dtor(c) || cx_dtor_nothrow(c);
}
static int noex_list(Node *a)
{
    for (; a; a = a->next) if (!cx_noexcept_full(a)) return 0;
    return 1;
}
int cx_noexcept_of(Node *n)
{
    if (!n) return 1;
    switch (NK(n)) {
    case N_intlit: case N_charlit: case N_strlit: case N_ident: case N_cxthis: case N_cxover: case N_cxzero: case N_cxconst: case N_cxisconst: case N_cxvastart: return 1;
    case N_call: {
        Type *f = NK(n->a) == N_cxpmcall ? n->a->type : n->cs ? n->cs->type : cx_is_ptr(n->a->type) ? n->a->type->ptr_to : n->a->type;
        if (n->cs && n->cs->fn->toknoex) { cx_noexcept_parse(n->cs); f = n->cs->type; }
        if (!(f->fq & FQ_NOEXCEPT) && !(n->cs && NK(n->a) != N_cxpmcall && cx_nothrow_special(n->cs))) return 0;
        if (NK(n->a) == N_cxpmcall && (!cx_noexcept_of(n->a->a) || !cx_noexcept_of(n->a->b))) return 0;
        return (n->cs || cx_noexcept_of(n->a)) && noex_list(n->params);
    }
    case N_cxctor:
        if (n->cs->fn->toknoex) cx_noexcept_parse(n->cs);
        if (!(n->cs->type->fq & FQ_NOEXCEPT) && !cx_nothrow_special(n->cs)) return 0;
        return noex_list(n->params);
    case N_cxtemp: {
        CxClass *c = cx_class_of(n->type);
        if (c && cx_dtor(c) && !cx_dtor_nothrow(c)) return 0;
        return cx_noexcept_of(n->a);
    }
    case N_cxnew:
        if (!(n->cs->type->fq & FQ_NOEXCEPT)) return 0;
        return cx_noexcept_of(n->a) && cx_noexcept_of(n->b) && cx_noexcept_of(n->c) && noex_list(n->params);
    case N_cxdelete: case N_cxdtor: {
        CxSym *d = NK(n) == N_cxdtor ? n->cs : n->b ? n->b->cs : 0;
        if (d && d->fn->toknoex) cx_noexcept_parse(d);
        return (!d || (d->type->fq & FQ_NOEXCEPT)) && cx_noexcept_of(n->a);
    }
    case N_cxthrow: case N_stmtexpr: return 0;
    case N_cxdyncast: return cx_is_ptr(n->type) && cx_noexcept_of(n->a);
    case N_cxtypeid: return cx_noexcept_of(n->a);
    case N_comma: return cx_noexcept_full(n->a) && cx_noexcept_of(n->b);
    case N_cast: return cx_is_void(n->type) ? cx_noexcept_full(n->a) : cx_noexcept_of(n->a);
    case N_cxagg: case N_cxlist: for (Node *i = n->params; i; i = i->next) if (!cx_noexcept_of(NK(i) == N_cxitem ? i->b : i)) return 0; return 1;
    default:
        return cx_noexcept_of(n->a) && cx_noexcept_of(n->b) && cx_noexcept_of(n->c);
    }
}

/* ------------------------------------------------------------------ */
/* new and delete */
CxSym *cx_op_delete(CxClass *c, Type *ty, int arr, int global, Token *tok)
{
    const char *name = cx_opname(arr ? TOK_THROW : TOK_DELETE);
    CxLook lk;
    int in_cls = !global && c && cx_lookup_class(c, name, &lk, 0);
    if (!in_cls && !cx_lookup_in(cx_global, name, &lk, 0)) { cx_err(tok, "no '%s'", name); return 0; }
    if (cx_look_amb(&lk, name, tok)) return 0;
    uint32_t al = cc64_align(ty);
    int cookie = arr && c && cx_dtor(c), over = al > 16;
    CxSym *best = 0;
    int bs = -1;
    int cnt = lk.set.n ? lk.set.n : 1;
    for (int i = 0; i < cnt; i++) {
        CxSym *f = cx_strip_using(lk.set.n ? lk.set.v[i] : lk.sym);
        if (f->kind != CS_FUNC || !f->fn->nparams || !cx_is_ptr(f->fn->params->type)) continue;
        CxParam *p = f->fn->params->next;
        int sized = 0, aligned = 0, ok = 1;
        for (; p; p = p->next) {
            if (cx_same_uq(p->type, ty_ulong) && !sized && !aligned) sized = 1;
            else if (cx_is_scoped(p->type) && !aligned) aligned = 1;
            else ok = 0;
        }
        if (!ok) continue;
        int s = (aligned == over ? 4 : 0) + (in_cls ? !sized : (sized == (!arr || cookie)));
        if (s > bs) { bs = s; best = f; }
    }
    if (!best) { cx_err(tok, "no usable '%s' for '%t'", name, ty); return 0; }
    if (in_cls) cx_check_access(best, c, 0, tok);
    if (best->fl & SF_DELETED) { cx_err(tok, "use of the deleted function '%y'", best); return 0; }
    return best;
}
static Node *over_align(uint32_t al, Token *t)
{
    CxLook lk;
    if (!cx_lookup_in(cx_std, cx_intern("align_val_t"), &lk, 1)) { cx_err(t, "'std::align_val_t' is missing"); return 0; }
    return cx_int(al, cx_sym_type(lk.sym), t);
}
/* the operator delete with the parameters of a placement operator new (called when the
 * constructor throws); 0 = there is none */
Node *cx_place_delete(CxSym *f, CxClass *c, int arr, Token *t)
{
    const char *name = cx_opname(arr ? TOK_THROW : TOK_DELETE);
    CxLook lk;
    if (!(c && cx_lookup_class(c, name, &lk, 0)) && !cx_lookup_in(cx_global, name, &lk, 0)) return 0;
    if (cx_look_amb(&lk, name, t)) return 0;
    int cnt = lk.set.n ? lk.set.n : 1;
    for (int i = 0; i < cnt; i++) {
        CxSym *d = cx_strip_using(lk.set.n ? lk.set.v[i] : lk.sym);
        if (d->kind != CS_FUNC || d->fn->nparams != f->fn->nparams || !f->fn->nparams) continue;
        CxParam *p = d->fn->params->next, *q = f->fn->params->next;
        while (p && q && cx_same_uq(p->type, q->type)) { p = p->next; q = q->next; }
        if (!p && !q && !(d->fl & SF_DELETED)) return cx_fn_ref(d, t);
    }
    return 0;
}
Node *cx_new_expr(int global)
{
    Token *t = cur();
    Node *place = 0, *count = 0;
    Type *ty = 0;
    P++;
    if (peek() == TOK_LPAR) {
        int sp = P;
        P++;
        int isty = cx_is_type_id();
        if (isty) {
            /* (T) or a placement that looks like a type?  A type follows a placement */
            ty = cx_type_id();
            expect(TOK_RPAR, ")");
            if (perr) return cx_zero(t);
        } else {
            P = sp + 1;
            place = cx_args(TOK_RPAR);
            if (perr) return cx_zero(t);
            if (peek() == TOK_LPAR) { P++; ty = cx_type_id(); expect(TOK_RPAR, ")"); if (perr) return cx_zero(t); }
        }
    }
    if (!ty) {
        CxSpec s;
        Token *tt = cur();
        CxSym *ct = 0;
        int ce;
        if (cc_cxx >= 17 && (peek() == TOK_IDENT || peek() == TOK_COLCOL) && !cx_type_at(&ce) && !perr && (ct = cx_ctad_at(&ce)) != 0) { P = ce; s.type = cx_ctad_type(ct); }
        else if (!cx_specs(&s, SPW_TYPE) || !s.type) { cx_err(tt, "expected a type after 'new'"); return cx_zero(t); }
        ty = s.type;
        for (;;) {
            if (accept(TOK_STAR)) ty = ptr_to(ty);
            else if (accept(TOK_AMP) || accept(TOK_LAND)) { cx_err(tt, "'new' cannot make a reference"); return cx_zero(t); }
            else break;
            for (;;) { if (accept(TOK_CONST)) ty = cx_addcv(ty, 1); else if (accept(TOK_VOLATILE)) ty = cx_addcv(ty, 2); else break; }
        }
        if (peek() == TOK_LBRACK) {
            uint32_t dims[16];
            int nd = 0;
            P++;
            if (peek() != TOK_RBRACK) count = cx_expr();
            expect(TOK_RBRACK, "]");
            if (perr) return cx_zero(t);
            if (!count) count = cx_int(-1, ty_long, t);         /* new T[]{...} */
            while (accept(TOK_LBRACK)) {
                Token *dt = cur();
                long long v = cx_const_int(dt, 0);
                expect(TOK_RBRACK, "]");
                if (perr) return cx_zero(t);
                if (v <= 0 || v > 0x7FFFFFFF || nd >= 16) { cx_err(dt, "bad array size"); return cx_zero(t); }
                dims[nd++] = (uint32_t)v;
            }
            while (nd > 0) ty = array_of(ty, dims[--nd]);
        }
    }
    if (!count && ty->kind == T_array) {        /* new (T[n]), new A with typedef T A[n] */
        count = cx_int(cx_arr_of_unknown(ty) ? -1 : (long long)ty->arr_len, ty_long, t);
        ty = ty->elem;
    }
    if (cx_is_ref(ty) || cx_is_void(ty) || ty->kind == T_func) { cx_err(t, "'new' cannot make a '%t'", ty); return cx_zero(t); }
    /* the initializer */
    Node *in = 0, *args = 0;
    int how = IN_DEFAULT;
    Token *it = cur();
    if (peek() == TOK_LPAR) { P++; args = cx_args(TOK_RPAR); how = args ? IN_DIRECT : IN_VALUE; }
    else if (peek() == TOK_LBRACE) { args = cx_braced(); how = IN_LIST; }
    if (perr) return cx_zero(t);
    if (ty->cx == CX_AUTO && ty->cs) { ty = cx_ctad(ty, how == IN_DEFAULT ? IN_VALUE : how, args, t); if (perr) return cx_zero(t); }
    if (cx_is_auto(ty)) {
        if (!args || how == IN_DEFAULT || how == IN_VALUE) { cx_err(t, "'new auto' without an initializer"); return cx_zero(t); }
        ty = cx_auto_from(ty, args, t, how == IN_LIST ? 1 : 0);
        if (perr) return cx_zero(t);
    }
    if (!cx_need_complete(ty, t)) return cx_zero(t);
    Type *el = ty;
    while (el->kind == T_array) el = el->elem;
    CxClass *c = cx_class_of(el);
    Node *n = cx_mk(N_cxnew, ptr_to(ty), CAT_PR, t);
    if (count) {
        long long cv = 0;
        int known;
        if (cx_udt(count) && cx_is_class(count->type)) count = cx_convert(count, ty_ulong, 0, t);
        if (!perr) count = cx_rvalue(count);
        if (perr) return cx_zero(t);
        if (!cx_is_int(count->type) && !(cx_is_enum(count->type) && !cx_is_scoped(count->type))) { cx_err(t, "the size of an array of type '%t'", count->type); return cx_zero(t); }
        count = cx_fold(count);
        known = count->kind == N_intlit;
        if (known) cv = (long long)count->val64;
        if (known && cv == -1 && count->kind == N_intlit && count->type == ty_long) {
            /* the size from the list */
            if (how != IN_LIST && how != IN_DIRECT) { cx_err(t, "the size of the array is missing"); return cx_zero(t); }
            cv = how == IN_LIST ? (long long)args->ival : cx_nargs(args);
            if (how == IN_LIST && args->ival == 1 && args->params->kind == N_strlit) cv = args->params->type->arr_len;
            count = cx_int(cv, ty_long, t);
        }
        if (known && cv < 0) { cx_err(t, "the size of the array is negative"); return cx_zero(t); }
        if (known) count = cx_int(cv, ty_ulong, t);
        else count = cx_cast(prom(count), cx_unsigned(prom(count)->type) ? ty_ulong : ty_long);
        n->a = count;
        if (how == IN_LIST || (how == IN_DIRECT && cc_cxx >= 20)) {
            Node *l = how == IN_LIST ? args : cx_list_node(args, it);
            uint32_t k = l->ival;
            if (k == 1 && l->params->kind == N_strlit && el == ty && is_charlike(ty)) k = l->params->type->arr_len;
            if (known && (long long)k > cv) { cx_err(it, "too many initializers for an array of %d elements", (int)cv); return cx_zero(t); }
            if (k) { n->c = cx_list_init(array_of(ty, k), l, 0, it); if (perr) return cx_zero(t); }
            if (!known || (long long)k < cv) { n->b = cx_list_init(ty, cx_list_node(0, it), 1, it); if (perr) return cx_zero(t); }
        } else if (how == IN_DIRECT) { cx_err(it, "an array from 'new' cannot be initialized so"); return cx_zero(t); }
        else in = cx_init(ty, how, 0, it);
        if (!n->b) n->b = in;
    } else n->b = cx_init(ty, how, args, it);
    if (perr) return cx_zero(t);
    if (c && c->dtor && count) { if (c->dtor->fl & SF_DELETED) { cx_err(t, "use of the deleted function '%y'", c->dtor); return cx_zero(t); } cx_check_access(c->dtor, c, c->type, t); }
    /* operator new(size, [align,] placement...) */
    uint32_t al = cc64_align(ty);
    const char *name = cx_opname(count ? TOK_TYPEID : TOK_NEW);
    CxLook lk;
    int in_cls = !global && c && cx_lookup_class(c, name, &lk, 0);
    if (!in_cls && !cx_lookup_in(cx_global, name, &lk, 0)) { cx_err(t, "no '%s'", name); return cx_zero(t); }
    if (cx_look_amb(&lk, name, t)) return cx_zero(t);
    CxSet s = lk.set;
    if (!s.n) cx_set_add(&s, lk.sym);
    CxIcs *ics = 0;
    CxSym *f = 0;
    Node *size = cx_int(cx_sizeof(ty), ty_ulong, t);
    if (al > 16) {
        Node *av = over_align(al, t);
        if (perr) return cx_zero(t);
        size->next = av;
        av->next = place;
        f = cx_resolve(&s, 0, size, 0, &ics, 0, name);
        if (!f) size->next = 0;
    }
    if (!f) { size->next = place; f = cx_resolve(&s, 0, size, 0, &ics, t, name); }
    if (!f) return cx_zero(t);
    if (in_cls) cx_check_access(f, c, 0, t);
    Node *k = cx_call_fn(f, 0, size, ics, 0, t);
    if (perr) return cx_zero(t);
    n->cs = f;
    n->params = k->params;
    /* a cookie holds the count for delete[]: when there are destructors to run, unless
     * this is the operator new that gives back its own argument */
    if (count && c) {
        CxParam *p2 = f->fn->params ? f->fn->params->next : 0;
        int plain = f->fn->nparams == 2 && !f->fn->cls && cx_is_ptr(p2->type) && cx_is_void(p2->type->ptr_to) && f->scope == cx_global;
        CxSym *d = cx_dtor(c) ? c->dtor : 0;
        int sized = 0;
        if (in_cls) {
            /* a class's own operator delete[](void *, size_t) needs it, too */
            CxLook l2;
            if (cx_lookup_class(c, cx_opname(TOK_THROW), &l2, 0)) {
                CxSym *g = cx_strip_using(l2.sym);
                if (l2.set.n <= 1 && g->kind == CS_FUNC && g->fn->nparams == 2 && cx_same_uq(g->fn->params->next->type, ty_ulong)) sized = 1;
            }
        }
        if ((d || sized) && !plain) n->op = al > 8 ? (int)al : 8;
    }
    if (!place && !cc_cxx_noexc) {
        CxSym *od = cx_op_delete(c, ty, count != 0, global, t);
        if (perr) return cx_zero(t);
        n->default_case = cx_fn_ref(od, t);
    } else if (place) n->default_case = cx_place_delete(f, in_cls ? c : 0, count != 0, t);
    return n;
}
Node *cx_delete_expr(int global)
{
    Token *t = cur();
    int arr = 0;
    P++;
    if (peek() == TOK_LBRACK && peek_at(1) == TOK_RBRACK) { P += 2; arr = 1; }
    Node *e = cx_cast_expr();
    if (perr) return cx_zero(t);
    if (cx_udt(e) && cx_is_class(e->type)) { Node *p = cx_ctx_conv(e, 2, t); if (p) e = p; }
    if (!perr) e = cx_rvalue(e);
    if (perr) return cx_zero(t);
    if (!cx_is_ptr(e->type)) { cx_err(t, "'delete' on the type '%t'", e->type); return cx_zero(t); }
    Type *ty = e->type->ptr_to;
    if (cx_is_void(ty) || ty->kind == T_func) {
        if (ty->kind == T_func) { cx_err(t, "'delete' on a pointer to a function"); return cx_zero(t); }
    }
    Type *el = ty;
    while (el->kind == T_array) el = el->elem;
    CxClass *c = cx_class_of(el);
    /* an incomplete class: right when it has no destructor to call and no operator delete of its own ([expr.delete]/5) */
    int inc = c && !cx_complete(el);
    if (inc) c = 0;
    Node *n = cx_mk(N_cxdelete, ty_void, CAT_PR, t);
    n->a = e;
    n->op = arr;
    if (c && c->dtor) {
        if (c->dtor->fl & SF_DELETED) { cx_err(t, "use of the deleted function '%y'", c->dtor); return cx_zero(t); }
        cx_check_access(c->dtor, c, c->type, t);
        if (cx_dtor(c)) {
            n->b = cx_fn_ref(c->dtor, t);
            if ((c->dtor->fl & SF_VIRTUAL) && !arr && !c->is_final && !(c->dtor->fl & SF_FINAL)) n->cxf |= CXF_VIRT;
        }
    }
    CxSym *od;
    if (cx_is_void(ty) || inc) {
        CxLook lk;
        CxBind *b = cx_find_here(cx_global, cx_opname(arr ? TOK_THROW : TOK_DELETE));
        (void)lk;
        od = 0;
        for (CxSym *x = b ? b->sym : 0; x; x = x->next) if (x->kind == CS_FUNC && x->fn->nparams == 1) od = x;
        if (!od) { cx_err(t, "no 'operator delete'"); return cx_zero(t); }
    } else {
        od = cx_op_delete(c, ty, arr, global, t);
        if (perr || !od) return cx_zero(t);
    }
    n->cs = od;
    if (global) n->cxf |= CXF_QUAL;
    uint32_t al = cx_is_void(ty) ? 1 : cc64_align(ty);
    if (arr && c && (n->b || (od->fn->cls && od->fn->nparams == 2 && cx_same_uq(od->fn->params->next->type, ty_ulong)))) n->ival = al > 8 ? al : 8;
    return n;
}

/* ------------------------------------------------------------------ */
/* primary expressions */
static Node *name_expr(void)
{
    Token *t = cur();
    CxName n;
    CxLook lk;
    Node *out = 0;
    if (t->kind == TOK_IDENT) {
        if (cx_trait(t, &out)) return out;
        if (t->text[0] == '_' && t->text[1] == '_') {
            if (p_streq(t->text, "__func__") || p_streq(t->text, "__FUNCTION__") || p_streq(t->text, "__PRETTY_FUNCTION__")) { P++; return func_name(t); }
            if ((p_prefix(t->text, "__builtin_") || p_prefix(t->text, "__atomic_") || p_prefix(t->text, "__sync_")) && peek_at(1) == TOK_LPAR && !cx_lookup(t->text, &lk, 0)) { P++; return builtin(t); }
        }
    }
    if (!cx_parse_name(&n, 0)) return cx_zero(t);
    if (n.kind == NM_DTOR) { cx_err(n.tok, "a destructor needs an object"); return cx_zero(t); }
    if (n.tmpl && n.type) {
        if (peek() != TOK_LPAR && peek() != TOK_LBRACE) { cx_err(n.tok, "the type '%t' is no value", n.type); return cx_zero(t); }
        return cx_functional(n.type, t);
    }
    if (n.kind == NM_CTOR) { cx_err(n.tok, "'%y' names the constructor", n.cls->sym); return cx_zero(t); }
    if (!cx_qual_access(n.tok)) return cx_zero(t);
    int ok = n.scope ? cx_lookup_in(n.scope, n.name, &lk, 0) : cx_lookup(n.name, &lk, 0);
    if (perr) return cx_zero(t);
    if (!ok) {
        if (!n.scope && peek() == TOK_LPAR && (n.kind == NM_ID || n.kind == NM_OPER)) {
            /* only the arguments can tell where it is */
            CxSet s;
            s.v = 0; s.n = 0; s.cap = 0; s.adl = 0; s.targs = 0;
            return over_node(&s, n.name, t);
        }
        if (n.scope && n.scope->sym) cx_err(n.tok, "'%s' is not a member of '%y'", n.name, n.scope->sym);
        else cx_err(n.tok, "'%s' was not declared in this scope", n.name);
        return cx_zero(t);
    }
    if (cx_look_amb(&lk, n.name, n.tok)) return cx_zero(t);
    CxSym *s = cx_strip_using(lk.sym);
    if (s->kind == CS_TMPL && peek() == TOK_LT && !n.tmpl) {
        n.targs = cx_tmpl_explicit(&lk.set, t);
        if (perr) return cx_zero(t);
    }
    if (s->kind == CS_TMPL) { Node *v = cx_var_tmpl(s, n.targs, &n, t); if (v || perr) return v ? v : cx_zero(t); }
    if (s->kind == CS_TMPL && !s->type && (peek() == TOK_LPAR || peek() == TOK_LBRACE)) return cx_functional(cx_ctad_type(s), t);
    Type *ty = cx_sym_type(lk.sym);
    if (ty) {
        if (lk.in) cx_check_access(lk.sym, lk.in, 0, n.tok);
        if (perr) return cx_zero(t);
        if (peek() == TOK_LPAR || peek() == TOK_LBRACE) return cx_functional(ty, t);
        cx_err(n.tok, "the type '%s' is no value", n.name);
        return cx_zero(t);
    }
    id_at = t;
    return cx_ident(&lk, &n, n.tok);
}
static int type_start(TokenKind k)
{
    switch (k) {
    case TOK_VOID: case TOK_CHAR: case TOK_INT: case TOK_SIGNED: case TOK_UNSIGNED: case TOK_SHORT: case TOK_LONG: case TOK_BOOL: case TOK_WCHAR_T:
    case TOK_CHAR8_T: case TOK_CHAR16_T: case TOK_CHAR32_T: case TOK_FLOAT: case TOK_DOUBLE: case TOK_INT128: case TOK_AUTO: case TOK_TYPENAME: case TOK_TYPEOF:
        return 1;
    default: return 0;
    }
}
static Node *stmt_expr(Token *t)
{
    /* ({ ... }) */
    if (!cx_f) { cx_err(t, "a statement expression outside a function"); return cx_zero(t); }
    Node *b = cx_block();
    expect(TOK_RPAR, ")");
    if (perr) return cx_zero(t);
    Node *n = cx_mk(N_stmtexpr, ty_void, CAT_PR, t), *prev = 0, *last = b->decls;
    while (last && last->next) { prev = last; last = last->next; }
    n->a = b;
    if (last && last->kind == N_exprstmt && last->a) {
        Node *v = last->a;
        if (NK(v) == N_cast && v->type->kind == T_void && (v->cxf & CXF_IMPLICIT)) v = v->a;
        if (cx_is_class(v->type)) { cx_nyi(t, "statement expressions with a value of class type"); return cx_zero(t); }
        v = v->type->kind == T_void ? v : cx_rvalue(v);
        if (perr) return cx_zero(t);
        if (v->type->kind != T_void) {
            if (prev) prev->next = 0; else b->decls = 0;
            n->b = v;
            n->type = v->type;
        }
    }
    return n;
}
static Node *primary(void)
{
    Token *t = cur();
    TokenKind k = peek();
    switch (k) {
    case TOK_INTLIT: case TOK_CHARLIT: case TOK_FLTLIT: case TOK_STRLIT: return literal(t);
    case TOK_TRUE: P++; return cx_int(1, ty_bool, t);
    case TOK_FALSE: P++; return cx_int(0, ty_bool, t);
    case TOK_NULLPTR: P++; return cx_int(0, ty_nullptr, t);
    case TOK_THIS: P++; return cx_this(t);
    case TOK_LPAR: {
        if (peek_at(1) == TOK_LBRACE) { P++; return stmt_expr(t); }
        int sg = cx_nogt;
        P++;
        cx_nogt = 0;
        if (cx_is_fold()) { Node *f = cx_fold_expr(t); cx_nogt = sg; return f; }
        Node *n = cx_expr();
        cx_nogt = sg;
        expect(TOK_RPAR, ")");
        if (perr) return cx_zero(t);
        if (n->kind == N_ident || n->kind == N_member || NK(n) == N_cxover || n->kind == N_strlit) { n = cx_copy(n); n->cxf |= CXF_PAREN; }
        if (n->kind == N_intlit && (n->cxf & CXF_ZERO)) { }             /* (0) is a null pointer constant, too */
        return n;
    }
    case TOK_LBRACK: return cx_lambda();
    case TOK_REQUIRES: return cx_requires_expr();
    case TOK_IDENT: case TOK_COLCOL: case TOK_OPERATOR: case TOK_TILDE:
        if (k == TOK_COLCOL && peek_at(1) == TOK_NEW) { P++; return cx_new_expr(1); }
        if (k == TOK_COLCOL && peek_at(1) == TOK_DELETE) { P++; return cx_delete_expr(1); }
        if (k == TOK_TILDE) break;
        return name_expr();
    case TOK_DECLTYPE: {
        /* decltype(x)::name or decltype(x)(...) */
        int p = P;
        P++;
        if (peek() == TOK_LPAR && cx_match[P] && T[cx_match[P] + 1].kind == TOK_COLCOL) { P = p; return name_expr(); }
        P = p;
        break;
    }
    case TOK_LBRACE: cx_err(t, "a braced list is not allowed here"); return cx_zero(t);
    default: break;
    }
    if (type_start(k) || k == TOK_DECLTYPE || k == TOK_CONST || k == TOK_VOLATILE) {
        /* int(x), typename T::x(y) */
        CxSpec s;
        if (!cx_specs(&s, SPW_TYPE) || !s.type) { cx_err(t, "expected an expression, got '%k'", t); return cx_zero(t); }
        if (perr) return cx_zero(t);
        if (peek() != TOK_LPAR && peek() != TOK_LBRACE) { cx_err(cur(), "expected '(' or '{' after the type '%t', got '%k'", s.type, cur()); return cx_zero(t); }
        return cx_functional(s.type, t);
    }
    if (k == TOK_EOF) cx_err(t, "expected an expression at the end of the file");
    else cx_err(t, "expected an expression, got '%k'", t);
    return cx_zero(t);
}

/* static_cast<T>(x) and the others */
static Node *named_cast(void)
{
    Token *t = cur();
    TokenKind k = peek();
    P++;
    expect(TOK_LT, "<");
    int sg = cx_nogt;
    cx_nogt = 1;
    if (perr) return cx_zero(t);
    Type *ty = cx_type_id();
    cx_nogt = sg;
    expect(TOK_GT, ">");
    expect(TOK_LPAR, "(");
    if (perr) return cx_zero(t);
    cx_nogt = 0;
    Node *e = cx_expr();
    cx_nogt = sg;
    expect(TOK_RPAR, ")");
    if (perr) return cx_zero(t);
    Node *r;
    switch (k) {
    case TOK_STATIC_CAST: return cx_static_cast(e, ty, t, 0);
    case TOK_CONST_CAST: r = const_cast_(e, ty, t, 0); return r ? r : cx_zero(t);
    case TOK_REINTERPRET_CAST: r = reinterpret_(e, ty, t, 0, 0); return r ? r : cx_zero(t);
    default: return cx_dyncast(e, ty, t);
    }
}

static Node *postfix(Node *n)
{
    for (;;) {
        if (perr) return n;
        Token *t = cur();
        switch (peek()) {
        case TOK_LPAR: n = call(n, t); break;
        case TOK_LBRACK: {
            P++;
            Node *i = cx_args(TOK_RBRACK);
            if (perr) return n;
            if (!i || i->next) { cx_err(t, "a subscript needs one value"); return n; }
            if (NK(n) == N_cxover) n = cx_rvalue(n);
            if (NK(i) == N_cxover) i = cx_rvalue(i);
            if (perr) return n;
            n = cx_subscript(n, i, t);
            break;
        }
        case TOK_DOT: n = member_access(n, 0, t); break;
        case TOK_ARROW: n = member_access(n, 1, t); break;
        case TOK_INC: case TOK_DEC: P++; n = cx_unop(t->kind, n, t, 1); break;
        default: return n;
        }
    }
}

Node *cx_unary(void)
{
    Token *t = cur();
    TokenKind k = peek();
    switch (k) {
    case TOK_INC: case TOK_DEC: { P++; Node *e = cx_cast_expr(); return cx_unop(k, e, t, 0); }
    case TOK_AMP: {
        Token *at = amp_at;
        int an = amp_null;                  /* those of an & around this one: &C::a[&x] */
        P++;
        amp_at = cur();
        amp_null = 0;
        Node *e = cx_cast_expr();
        int nul = amp_null;
        amp_at = at; amp_null = an;
        if (perr) return e;
        if (nul && !(e->kind == N_member && (e->cxf & CXF_QUAL) && !(e->cxf & CXF_PAREN))) { cx_err(t, "invalid use of a non-static data member"); return cx_zero(t); }
        return cx_unop(k, e, t, 0);
    }
    case TOK_STAR: case TOK_PLUS: case TOK_MINUS: case TOK_BANG: case TOK_TILDE: { P++; Node *e = cx_cast_expr(); return cx_unop(k, e, t, 0); }
    case TOK_LAND: cx_err(t, "the address of a label is not supported"); return cx_zero(t);
    case TOK_SIZEOF: return size_of(t, 0);
    case TOK_ALIGNOF: return size_of(t, 1);
    case TOK_NOEXCEPT: {
        P++;
        expect(TOK_LPAR, "(");
        int sg = cx_nogt;
        cx_nogt = 0;
        cx_uneval++;
        Node *e = perr ? 0 : cx_expr();
        cx_uneval--;
        cx_nogt = sg;
        expect(TOK_RPAR, ")");
        if (perr) return cx_zero(t);
        return cx_int(cx_noexcept_full(e), ty_bool, t);
    }
    case TOK_NEW: return cx_new_expr(0);
    case TOK_DELETE: return cx_delete_expr(0);
    case TOK_EXTENSION: P++; return cx_cast_expr();
    case TOK_CO_AWAIT: cx_nyi(t, "coroutines"); return cx_zero(t);
    case TOK_STATIC_CAST: case TOK_CONST_CAST: case TOK_REINTERPRET_CAST: case TOK_DYNAMIC_CAST: return postfix(named_cast());
    case TOK_TYPEID: return postfix(cx_typeid());
    default: break;
    }
    return postfix(primary());
}

/* (type) x */
Node *cx_cast_expr(void)
{
    int fold = 0;
    if (peek() == TOK_LPAR && peek_at(1) != TOK_RPAR) { P++; fold = cx_is_fold(); P--; }
    if (peek() == TOK_LPAR && !fold && cx_is_specifier(P + 1)) {
        Token *t = cur();
        int p = P;
        P++;
        int ok = cx_is_type_id() ;
        if (ok) {
            /* the type-id has to end at the ')' */
            int close = cx_match[p];
            CxPos sv;
            cx_save(&sv);
            sv.p = p;
            cx_trap++;
            Type *ty = cx_type_id();
            int e = perr, at = P;
            cx_trap--;
            if (e || at != close) { cx_restore(&sv); if (e && !(T[close + 1].kind == TOK_IDENT)) return cx_unary(); if (e) { P = p + 1; cx_type_id(); return cx_zero(t); } return cx_unary(); }
            P = close + 1;
            TokenKind k = peek();
            if (k == TOK_LBRACE) {
                /* a compound literal */
                Node *l = cx_braced();
                if (perr) return cx_zero(t);
                Node *n = cx_list_init(cx_setcv(ty, 0), l, 0, t);
                if (perr) return cx_zero(t);
                if (cx_is_ref(ty)) { cx_err(t, "a compound literal of the reference type '%t'", ty); return cx_zero(t); }
                if (!n) n = cx_mk(N_cxzero, cx_setcv(ty, 0), CAT_PR, t);
                return postfix(n);
            }
            /* f(int)-like things and "(T)" at the end of an expression are no casts: what follows starts no expression */
            int follows = !(k == TOK_RPAR || k == TOK_COMMA || k == TOK_SEMI || k == TOK_RBRACK || k == TOK_RBRACE || k == TOK_COLON || k == TOK_QUESTION || k == TOK_EOF ||
                            k == TOK_DOT || k == TOK_ARROW || k == TOK_DOTSTAR || k == TOK_ARROWSTAR || k == TOK_GT || k == TOK_LT || k == TOK_LE || k == TOK_GE || k == TOK_SPACESHIP ||
                            k == TOK_SLASH || k == TOK_PCT || k == TOK_EQ || k == TOK_NE || k == TOK_SHL || k == TOK_SHR || k == TOK_OR || k == TOK_XOR || k == TOK_LAND || k == TOK_LOR ||
                            k == TOK_ELLIPSIS || (k >= TOK_ASSIGN && k <= TOK_SHRASSIGN) || (k == TOK_LPAR && peek_at(1) == TOK_RPAR));
            if (!follows) {
                /* (int(x)) / y: a value in parentheses that could be a type, too */
                P = p + 1;
                if (cx_scan_specs() && (peek() == TOK_LPAR || peek() == TOK_LBRACE)) { P = p; return cx_unary(); }
            }
            if (!follows) { P = p; if (cx_is_type_id()) { } P = p + 1; cx_err(cur(), "expected an expression, got a type"); return cx_zero(t); }
            Node *e2 = cx_cast_expr();
            if (perr) return cx_zero(t);
            return cx_static_cast(e2, ty, t, 1);
        }
        P = p;
    }
    return cx_unary();
}

static Node *pm_expr(void)
{
    Node *a = cx_cast_expr();
    while (!perr && (peek() == TOK_DOTSTAR || peek() == TOK_ARROWSTAR)) {
        Token *t = cur();
        P++;
        Node *b = cx_cast_expr();
        a = ptr_member(a, b, t->kind == TOK_ARROWSTAR, t);
    }
    return a;
}
static Node *binary(int min)
{
    Node *a = pm_expr();
    for (;;) {
        int prec, len, op = perr ? 0 : binop_at(&prec, &len);
        if (!op || prec < min) return a;
        Token *t = cur();
        P += len;
        Node *b = binary(prec + 1);
        a = cx_binop(op, a, b, t);
    }
}
Node *cx_cond_part(void) { return binary(4); }          /* what stands between && and || */
Node *cx_cond(void)
{
    Node *c = binary(1);
    Token *t = cur();
    if (perr || peek() != TOK_QUESTION) return c;
    P++;
    c = cx_to_bool(c, t);
    int sg = cx_nogt;
    cx_nogt = 0;
    Node *a, *b;
    if (peek() == TOK_COLON) { cx_nyi(t, "'?:' without a middle operand"); return c; }
    a = cx_expr();
    cx_nogt = sg;
    expect(TOK_COLON, ":");
    if (perr) return c;
    b = cx_assign();
    if (perr) return c;
    return cond_op(c, a, b, t);
}
Node *cx_assign(void)
{
    if (peek() == TOK_THROW) return cx_throw();
    if (peek() == TOK_CO_YIELD) { cx_nyi(cur(), "coroutines"); return cx_zero(cur()); }
    Node *a = cx_cond();
    Token *t = cur();
    int op = perr ? 0 : assign_op(peek());
    if (!op) return a;
    P++;
    Node *b = cx_init_clause();
    return cx_assign_op(op, a, b, t);
}
static Node *comma_op(Node *a, Node *b, Token *t)
{
    if (cx_udt(a) || cx_udt(b)) { Node *r = cx_oper(TOK_COMMA, &a, &b, CXF_ORDER, t); if (perr) return a; if (r) return r; }
    if (NK(a) == N_cxover) { a = cx_rvalue(a); if (perr) return a; }
    if (cx_is_class(a->type) && a->cat == CAT_PR) a = cx_materialize(a);
    if (NK(b) == N_cxover) { b = one_function(b); if (perr) return a; }
    return comma(a, b, t);
}
Node *cx_fold_op(int at, Node *a, Node *b)
{
    int sp = P, sg = cx_nogt, prec, len, op;
    Token *t = &T[at];
    Node *r = a;
    P = at;
    cx_nogt = 0;
    if (peek() == TOK_COMMA) r = comma_op(a, b, t);
    else if ((op = assign_op(peek())) != 0 || peek() == TOK_ASSIGN) r = cx_assign_op(op, a, b, t);
    else if ((op = binop_at(&prec, &len)) != 0) r = cx_binop(op, a, b, t);
    else cx_err(t, "'%k' in a fold expression", t);
    P = sp;
    cx_nogt = sg;
    return r;
}
Node *cx_expr(void)
{
    Node *a = cx_assign();
    while (!perr && peek() == TOK_COMMA) {
        Token *t = cur();
        P++;
        Node *b = cx_assign();
        if (perr) return a;
        if (cx_udt(a) || cx_udt(b)) { Node *r = cx_oper(TOK_COMMA, &a, &b, CXF_ORDER, t); if (perr) return a; if (r) { a = r; continue; } }
        if (NK(a) == N_cxover) { a = cx_rvalue(a); if (perr) return a; }
        if (cx_is_class(a->type) && a->cat == CAT_PR) a = cx_materialize(a);
        if (NK(b) == N_cxover) { b = one_function(b); if (perr) return a; }
        a = comma(a, b, t);
    }
    return a;
}
