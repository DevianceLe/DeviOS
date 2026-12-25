/* parse64_type.c -- the C front end's ground: the tokens, types with their sizes and System V classes, scopes and
 * symbols, attributes. */
#include "parse64_int.h"

/* signed division or remainder without libgcc */
long long sdivmod(long long a, long long b, int want_mod)
{
    unsigned long long ua = a < 0 ? 0 - (unsigned long long)a : (unsigned long long)a;
    unsigned long long ub = b < 0 ? 0 - (unsigned long long)b : (unsigned long long)b;
    unsigned long long r = 0;
    unsigned long long q = cc64_udiv(ua, ub, &r);
    if (want_mod) return a < 0 ? (long long)(0 - r) : (long long)r;
    return ((a < 0) != (b < 0)) ? (long long)(0 - q) : (long long)q;
}

/* ------------------------------------------------------------------ */
/* parser state */
Token *T;
int    NT;
int    P;
int    perr;

TokenKind peek_at(int k)
{
    int i = P + k;
    if (i >= NT) i = NT - 1;
    return perr ? TOK_EOF : T[i].kind;
}

void err_tok(Token *t, const char *a, const char *b, const char *c)
{
    if (!perr) cc_error(t ? t->file : 0, t ? t->line : 0, a, b, c);
    perr = 1;
}
const char *tok_spell(Token *t)
{
    if (t->kind == TOK_EOF) return "end of input";
    if (t->kind == TOK_STRLIT) return "string literal";
    if (t->kind == TOK_INTLIT || t->kind == TOK_CHARLIT || t->kind == TOK_FLTLIT) return "constant";
    return t->text ? t->text : "?";
}
void expect(TokenKind k, const char *what)
{
    if (accept(k)) return;
    err_tok(cur(), "expected '", what, "'");
}

Node *mk(NodeKind k, Token *t)
{
    Node *n = (Node *)zalloc(sizeof(Node));
    n->kind = k;
    if (t) { n->line = t->line; n->file = t->file; }
    return n;
}

/* ------------------------------------------------------------------ */
/* types */
Type *ty_void, *ty_char, *ty_schar, *ty_uchar, *ty_short, *ty_ushort;
Type *ty_int, *ty_uint, *ty_long, *ty_ulong;
Type *ty_bool, *ty_i128, *ty_u128, *ty_float, *ty_double, *ty_ldouble;

Type *mktype(TypeKind k, uint32_t size, uint32_t align, int sign)
{
    Type *t = (Type *)zalloc(sizeof(Type));
    t->kind = k; t->size = size; t->align = align; t->is_signed = sign;
    return t;
}
Type *ptr_to(Type *b) { Type *t = mktype(T_ptr, 8, 8, 0); t->ptr_to = b; return t; }
Type *array_of(Type *e, uint32_t n)
{
    Type *t = mktype(T_array, 0, 0, 0);
    t->elem = e; t->arr_len = n;
    return t;
}
/* typedef T name __attribute__((aligned(n))): a copy of T aligned to n
 * (on a typedef gcc lets it lower the alignment too) */
Type *typedef_aligned(Type *b, uint32_t n)
{
    if (!n || b->kind == T_func || b->kind == T_void) return b;
    Type *t = (Type *)zalloc(sizeof(Type));
    *t = *b;
    t->talign = n;
    return t;
}

Type *qualify(Type *b, int c, int v)
{
    if ((!c || b->is_const) && (!v || b->is_volatile)) return b;
    Type *t = (Type *)zalloc(sizeof(Type));
    *t = *b;
    if (c) t->is_const = 1;
    if (v) t->is_volatile = 1;
    return t;
}

uint32_t cc64_size(Type *t)
{
    if (!t) return 0;
    switch (t->kind) {
    case T_void: return 1;
    case T_char: case T_schar: case T_uchar: return 1;
    case T_short: case T_ushort: return 2;
    case T_int: case T_uint: return 4;
    case T_long: case T_ulong: return (t->is_i128 || t->is_float) ? t->size : 8;
    case T_ptr: return 8;
    case T_array: return cc64_size(t->elem) * t->arr_len;
    case T_struct: return t->strct ? t->strct->size : 0;
    case T_func: return 1;
    }
    return 0;
}
uint32_t cc64_align(Type *t)
{
    if (!t) return 1;
    if (t->talign) return t->talign;
    if (t->kind == T_array) return cc64_align(t->elem);
    if (t->kind == T_struct) return t->strct && t->strct->align ? t->strct->align : 1;
    if (t->kind == T_func || t->kind == T_void) return 1;
    return cc64_size(t);
}
int cc64_is_int(Type *t) { return t && t->kind >= T_char && t->kind <= T_ulong && !t->is_float; }
/* floating point: float, double, and long double under -mlong-double-64 */
int cc64_is_flt(Type *t) { return t && t->is_float && t->size <= 8; }
int cc64_has_float(Type *t)
{
    if (!t) return 0;
    if (t->is_float) return 1;
    if (t->kind == T_array) return cc64_has_float(t->elem);
    if (t->kind == T_struct && t->strct)
        for (Field *f = t->strct->fields; f; f = f->next) if (cc64_has_float(f->type)) return 1;
    return 0;
}
int is_arith(Type *t) { return cc64_is_int(t) || cc64_is_flt(t); }
/* the fpconst.h format of a floating type */
int fpk(Type *t) { return t->size == 4 ? FP_F32 : FP_F64; }
int cc64_is_scalar(Type *t) { return t && ((t->kind >= T_char && t->kind <= T_ulong) || t->kind == T_ptr); }
int cc64_is_signed(Type *t)
{
    if (!t) return 0;
    return t->kind == T_char || t->kind == T_schar || t->kind == T_short || t->kind == T_int || t->kind == T_long;
}
int is_ptr(Type *t) { return t && t->kind == T_ptr; }
int is_struct(Type *t) { return t && t->kind == T_struct; }
int is_charlike(Type *t) { return t && (t->kind == T_char || t->kind == T_schar || t->kind == T_uchar); }
int rank(Type *t)
{
    if (t->is_i128) return 5;
    switch (t->kind) {
    case T_char: case T_schar: case T_uchar: return 1;
    case T_short: case T_ushort: return 2;
    case T_int: case T_uint: return 3;
    default: return 4;
    }
}
Type *base_int(int r, int sign)
{
    if (r <= 3) return sign ? ty_int : ty_uint;
    if (r == 5) return sign ? ty_i128 : ty_u128;
    return sign ? ty_long : ty_ulong;
}

/* ------------------------------------------------------------------ */
/* scopes: ordinary identifiers (ns 0) and tags (ns 1) */
Ent *ents;
int nents, entcap, depth;

void declare(const char *name, int ns, CcSym *sym, Type *tag)
{
    if (nents >= entcap) {
        int nc = entcap ? entcap * 2 : 512;
        Ent *nd = (Ent *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(Ent));
        for (int i = 0; i < nents; i++) nd[i] = ents[i];
        ents = nd; entcap = nc;
    }
    Ent *e = &ents[nents++];
    e->name = name; e->ns = ns; e->depth = depth; e->sym = sym; e->tag = tag;
}
Ent *lookup(const char *name, int ns)
{
    for (int i = nents - 1; i >= 0; i--)
        if (ents[i].ns == ns && p_streq(ents[i].name, name)) return &ents[i];
    return 0;
}
Ent *lookup_here(const char *name, int ns)
{
    for (int i = nents - 1; i >= 0 && ents[i].depth == depth; i--)
        if (ents[i].ns == ns && p_streq(ents[i].name, name)) return &ents[i];
    return 0;
}
void scope_push(void) { depth++; }
void scope_pop(void)
{
    while (nents > 0 && ents[nents - 1].depth >= depth) nents--;
    depth--;
}

CcSym *glob_tail;
CcSym *new_sym(const char *name, int kind, Type *ty, Token *t)
{
    CcSym *s = (CcSym *)zalloc(sizeof(CcSym));
    s->name = name; s->elfname = name; s->kind = kind; s->type = ty; s->objsym = -1;
    if (t) { s->file = t->file; s->line = t->line; }
    return s;
}
void add_global(CcSym *s)
{
    if (glob_tail) glob_tail->next_global = s; else cc_unit.globals = s;
    glob_tail = s;
}
CcSym *typedef_sym(Token *t)
{
    if (!t || t->kind != TOK_IDENT) return 0;
    Ent *e = lookup(t->text, 0);
    return (e && e->sym && e->sym->kind == SK_TYPEDEF) ? e->sym : 0;
}

/* ------------------------------------------------------------------ */
/* attributes */
void attr_clear(Attr *a)
{
    a->aligned = 0; a->packed = 0; a->weak = 0; a->used = 0; a->section = 0;
    a->alias = 0; a->vis = 0;
}

/* the name of an attribute with the __x__ spelling reduced to x */
int attr_is(const char *s, const char *w)
{
    uint32_t n = p_slen(s), k = p_slen(w);
    if (n == k && p_streq(s, w)) return 1;
    if (n == k + 4 && s[0] == '_' && s[1] == '_' && s[n - 1] == '_' && s[n - 2] == '_') {
        for (uint32_t i = 0; i < k; i++) if (s[i + 2] != w[i]) return 0;
        return 1;
    }
    return 0;
}

void skip_parens(void)
{
    int d = 0;
    for (;;) {
        TokenKind k = peek();
        if (k == TOK_EOF) return;
        if (k == TOK_LPAR) d++;
        if (k == TOK_RPAR) { d--; if (d == 0) { P++; return; } }
        P++;
    }
}

/* zero or more __attribute__((...)) groups */
void attributes(Attr *a)
{
    while (peek() == TOK_ATTRIBUTE) {
        P++;
        expect(TOK_LPAR, "(");
        expect(TOK_LPAR, "(");
        while (peek() != TOK_RPAR && peek() != TOK_EOF) {
            Token *t = cur();
            if (!t->text) { err_tok(t, "bad attribute", 0, 0); return; }
            P++;
            const char *nm = t->text;
            if (attr_is(nm, "aligned")) {
                uint32_t v = 16;
                if (accept(TOK_LPAR)) { v = (uint32_t)const_expr(); expect(TOK_RPAR, ")"); }
                if (v > a->aligned) a->aligned = v;
            } else if (attr_is(nm, "packed")) {
                a->packed = 1;
            } else if (attr_is(nm, "weak")) {
                a->weak = 1;
            } else if (attr_is(nm, "used")) {
                a->used = 1;
            } else if (attr_is(nm, "section")) {
                expect(TOK_LPAR, "(");
                if (peek() == TOK_STRLIT) { a->section = p_dupn(cur()->sval, cur()->slen); P++; }
                else err_tok(cur(), "section attribute needs a string", 0, 0);
                expect(TOK_RPAR, ")");
            } else if (attr_is(nm, "alias")) {
                /* alias("target"): the target must be defined in this file */
                expect(TOK_LPAR, "(");
                if (peek() == TOK_STRLIT) { a->alias = p_dupn(cur()->sval, cur()->slen); P++; }
                else err_tok(cur(), "alias attribute needs a string", 0, 0);
                expect(TOK_RPAR, ")");
            } else if (attr_is(nm, "visibility")) {
                /* visibility("default" | "hidden" | "protected" | "internal") */
                expect(TOK_LPAR, "(");
                if (peek() == TOK_STRLIT) {
                    const char *v = p_dupn(cur()->sval, cur()->slen);
                    if (p_streq(v, "default")) a->vis = OBJ_VIS_DEFAULT + 1;
                    else if (p_streq(v, "hidden")) a->vis = OBJ_VIS_HIDDEN + 1;
                    else if (p_streq(v, "protected")) a->vis = OBJ_VIS_PROTECTED + 1;
                    else if (p_streq(v, "internal")) a->vis = OBJ_VIS_INTERNAL + 1;
                    else { err_tok(cur(), "unknown visibility '", v, "'"); return; }
                    P++;
                } else err_tok(cur(), "visibility attribute needs a string", 0, 0);
                expect(TOK_RPAR, ")");
            } else if (attr_is(nm, "ifunc") || attr_is(nm, "vector_size") ||
                       attr_is(nm, "mode") || attr_is(nm, "cleanup") || attr_is(nm, "naked")) {
                err_tok(t, "unsupported attribute '", nm, "'");
                return;
            } else {
                /* noreturn, unused, noinline, always_inline, cold, format(...), ... */
                if (peek() == TOK_LPAR) skip_parens();
            }
            if (!accept(TOK_COMMA)) break;
        }
        expect(TOK_RPAR, ")");
        expect(TOK_RPAR, ")");
    }
}

/* a scalar in t (at byte offset off) is not at a multiple of its size:
 * a packed struct's misaligned field (System V: the struct then goes in memory) */
static int misaligned_at(Type *t, uint32_t off)
{
    if (t->kind == T_struct && t->strct) {
        for (Field *f = t->strct->fields; f; f = f->next)
            if (!f->is_bitfield && !f->bit_width && misaligned_at(f->type, off + f->offset)) return 1;
        return 0;
    }
    if (cc_cxx && t->kind == T_array && !t->arr_len && !t->align) return 1;     /* a flexible array: g++ keeps such a class in memory, too */
    if (t->kind == T_array) return t->elem ? misaligned_at(t->elem, off) : 0;
    uint32_t a = cc64_size(t);
    return a > 1 && a <= 16 && off % a != 0;
}

int cc64_arg_regs(Type *t)
{
    if (t->kind == T_struct) {
        uint32_t sz = cc64_size(t);
        if (sz == 0 || sz > 16) return 0;
        if (misaligned_at(t, 0)) return 0;
        return (int)((sz + 7) / 8);
    }
    if (t->is_i128) return 2;
    return 1;
}

/* System V classification: merge the class of every scalar in t
 * (at byte offset off) into the eightbytes it overlaps; INTEGER wins */
static void classify_at(Type *t, uint32_t off, int *cls)
{
    if (t->kind == T_struct && t->strct) {
        for (Field *f = t->strct->fields; f; f = f->next) {
            if (f->is_bitfield || f->bit_width) {
                if (cc_cxx && f->bit_width) {              /* a packed one may lie in both */
                    uint32_t b0 = (off + f->offset) * 8 + (uint32_t)f->bit_off;
                    for (uint32_t b = b0 / 64; b < 2 && b <= (b0 + (uint32_t)f->bit_width - 1) / 64; b++) cls[b] = CC64_INT;
                } else if (f->bit_width) cls[(off + f->offset) / 8 < 2 ? (off + f->offset) / 8 : 1] = CC64_INT;
                continue;
            }
            classify_at(f->type, off + f->offset, cls);
        }
        return;
    }
    if (t->kind == T_array) {
        uint32_t es = cc64_size(t->elem);
        for (uint32_t i = 0; i < t->arr_len && es; i++) classify_at(t->elem, off + i * es, cls);
        return;
    }
    uint32_t sz = cc64_size(t);
    int c = cc64_is_flt(t) ? CC64_SSE : CC64_INT;
    for (uint32_t b = off / 8; b < 2 && b * 8 < off + sz; b++)
        if (c == CC64_INT || !cls[b]) cls[b] = c;
}
int cc64_classify(Type *t, int *cls, int *nint, int *nsse)
{
    int n = cc64_arg_regs(t);
    *nint = 0; *nsse = 0;
    cls[0] = 0; cls[1] = 0;
    if (!n) return 0;
    if (cc_no_sse) {
        for (int k = 0; k < n; k++) cls[k] = CC64_INT;
    } else if (t->kind == T_struct) {
        classify_at(t, 0, cls);
        /* C++: with padding and empty classes only it has no class and does not travel (0) */
        if (!cc_cxx) for (int k = 0; k < n; k++) if (!cls[k]) cls[k] = k ? cls[0] : CC64_SSE;   /* padding only */
    } else {
        for (int k = 0; k < n; k++) cls[k] = cc64_is_flt(t) ? CC64_SSE : CC64_INT;
    }
    for (int k = 0; k < n; k++) { if (cls[k] == CC64_SSE) (*nsse)++; else if (cls[k]) (*nint)++; }
    return n;
}
