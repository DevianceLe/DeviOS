/* cxx_std.c -- the library's names the language itself uses:
 * std::initializer_list<E> for { a, b }, std::tuple_size, std::tuple_element and
 * get<i>() for structured bindings.
 *
 * They are templates, so they are asked for the way a program would: a few tokens
 * stand behind the end of the file (cx_std_tokens()), and the parser goes there with
 * the type, the number and the object bound to names no program can have.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

static const char *const texts[] = {
    "initializer_list", "<", "$E", ">", ";",                                    /* 0 */
    "tuple_size", "<", "$E", ">", ";",                                          /* 5 */
    "tuple_size", "<", "$E", ">", "::", "value", ";",                           /* 10 */
    "tuple_element", "<", "$I", ",", "$E", ">", "::", "type", ";",              /* 17 */
    "get", "<", "$I", ">", "(", "$X", ")", ";",                                 /* 26 */
    "$X", ".", "get", "<", "$I", ">", "(", ")", ";", 0 };                       /* 34 */
enum { AT_IL = 0, AT_TS = 5, AT_TV = 10, AT_TE = 17, AT_GET = 26, AT_MGET = 34, NEXTRA = 43 };
static int base;                /* the first of them in T[] */

/* before the file is parsed: behind its TOK_EOF, up to another one */
void cx_std_tokens(void)
{
    Token *t = (Token *)zalloc((uint32_t)(NT + NEXTRA + 1) * (uint32_t)sizeof(Token));
    for (int i = 0; i < NT; i++) t[i] = T[i];
    base = NT;
    for (int i = 0; i < NEXTRA; i++) {
        Token *k = &t[base + i];
        int kw = 0;
        k->file = T[NT - 1].file;
        k->line = T[NT - 1].line;
        k->text = cx_atom(texts[i], p_slen(texts[i]), &kw);
        k->slen = p_slen(texts[i]);
        k->kind = kw ? (TokenKind)kw : TOK_IDENT;
        if (texts[i][0] == '<') k->kind = TOK_LT;
        if (texts[i][0] == '>') k->kind = TOK_GT;
        if (texts[i][0] == ';') k->kind = TOK_SEMI;
        if (texts[i][0] == '(') k->kind = TOK_LPAR;
        if (texts[i][0] == ')') k->kind = TOK_RPAR;
        if (texts[i][0] == ',') k->kind = TOK_COMMA;
        if (texts[i][0] == '.') k->kind = TOK_DOT;
        if (texts[i][0] == ':') k->kind = TOK_COLCOL;
    }
    t[base + NEXTRA] = T[NT - 1];
    T = t;
    NT = base + NEXTRA + 1;
}
static void bind(CxScope *s, const char *name, CxSym *v) { v->scope = s; cx_bind(s, cx_intern(name))->sym = v; }
/* go to the tokens at `at`, in std, with $E = e, $I = i, $X = x */
static void enter(int at, Type *e, long long i, Node *x, Token *t)
{
    CxScope *s = cx_new_scope(SC_BLOCK, cx_std, 0);
    if (e) bind(s, "$E", cx_new_sym(CS_TYPEDEF, cx_intern("$E"), e, t));
    CxSym *n = cx_new_sym(CS_ENUMC, cx_intern("$I"), ty_ulong, t);
    n->val = i;
    bind(s, "$I", n);
    if (x) {
        CxSym *b = cx_new_sym(CS_BIND, cx_intern("$X"), x->type, t);
        b->init = x;
        bind(s, "$X", b);
    }
    for (int k = base; k < base + NEXTRA; k++) { T[k].line = t->line; T[k].file = t->file; }
    P = base + at;
    cx_scope = s;
    cx_nogt = 0; cx_constctx = 0;
    cx_limit = 0;
}
static void leave(CxPos *sv) { int e = perr; cx_restore(sv); if (e) perr = 1; }
static CxSym *std_tmpl(const char *name)
{
    CxLook lk;
    if (!cx_std || !cx_lookup_in(cx_std, cx_intern(name), &lk, 0) || !lk.sym) return 0;
    CxSym *s = cx_strip_using(lk.sym);
    return s->kind == CS_TMPL ? s : 0;
}

/* std::initializer_list<E> as a type */
Type *cx_initlist_of(Type *e, Token *t)
{
    CxPos sv;
    if (!std_tmpl("initializer_list")) { cx_err(t, "a braced list as an object needs '#include <initializer_list>'"); return ty_int; }
    cx_save(&sv);
    enter(AT_IL, e, 0, 0, t);
    Type *r = cx_type_id();
    leave(&sv);
    if (perr) return ty_int;
    if (!cx_need_complete(r, t)) return ty_int;
    return r;
}

/* structured bindings of tuple-like types: 1 = std::tuple_size<t> is complete, its value in *n */
int cx_tuple_size(Type *ty, long long *n, Token *t)
{
    CxPos sv;
    if (perr || !std_tmpl("tuple_size")) return 0;
    cx_save(&sv);
    enter(AT_TS, ty, 0, 0, t);
    Type *r = cx_type_id();
    int ok = !perr && cx_is_class(r) && cx_complete(r);
    if (ok) {
        CxLook lk;
        ok = cx_lookup_class(cx_class_of(r), cx_n_value, &lk, 0);
        if (ok) { P = base + AT_TV; *n = cx_const_int(t, 0); }
    }
    leave(&sv);
    return ok && !perr;
}

/* get<i>(e), and std::tuple_element<i, t>::type in *el */
Node *cx_tuple_get(Type *ty, Node *e, int i, Type **el, Token *t)
{
    CxPos sv;
    CxLook lk;
    *el = ty_int;
    cx_save(&sv);
    enter(AT_TE, ty, i, 0, t);
    *el = cx_type_id();
    leave(&sv);
    if (perr) return e;
    int m = cx_lookup_class(cx_class_of(ty), cx_n_get, &lk, 0) && lk.sym && cx_strip_using(lk.sym)->kind == CS_TMPL;
    cx_save(&sv);
    int own = !m && !std_tmpl("get") && cx_class_of(ty) && cx_class_of(ty)->sym->scope;
    enter(m ? AT_MGET : AT_GET, 0, i, e, t);
    if (own) cx_scope->up = cx_ns_of(cx_class_of(ty)->sym->scope);
    Node *r = cx_expr();
    leave(&sv);
    return perr ? e : r;
}
