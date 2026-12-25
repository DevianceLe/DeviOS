/* cxx_base.c -- the C++ front end's ground: atoms, scopes, symbols, types and
 * messages.  See cxx.h and docs/cxx.md. */
#include "cxx.h"

CxScope *cx_global, *cx_scope, *cx_std;
CxScope *cx_cnames;                /* the functions and variables with C linkage: one of a name, whichever namespaces declare it */
CxFn    *cx_f;
CxClass *cx_cls;
int cx_uneval, cx_nogt, cx_limit, cx_seq, cx_access_off, cx_constctx, cx_langc, cx_trap, cx_indef;

Type *ty_llong, *ty_ullong, *ty_wchar, *ty_char8, *ty_char16, *ty_char32, *ty_nullptr, *ty_auto, *ty_dauto;

const char *cx_n_ctor, *cx_n_dtor, *cx_n_conv, *cx_n_std, *cx_n_begin, *cx_n_end, *cx_n_this, *cx_n_init_list,
           *cx_n_final, *cx_n_override, *cx_n_get, *cx_n_anon, *cx_n_type_info, *cx_n_tuple_size, *cx_n_tuple_element,
           *cx_n_value, *cx_n_type, *cx_n_main;

/* ------------------------------------------------------------------ */
/* atoms: one address for one spelling.  The text follows its CxAtom, so the hash
 * of a name is found from the name itself. */
typedef struct CxAtom CxAtom;
struct CxAtom { CxAtom *next; uint32_t hash; uint32_t n; long kw; };
static CxAtom **atab;
static uint32_t acap, acount;

static const struct { const char *s; TokenKind k; int std; } kwtab[] = {
    {"void",TOK_VOID,0},{"char",TOK_CHAR,0},{"int",TOK_INT,0},{"signed",TOK_SIGNED,0},{"unsigned",TOK_UNSIGNED,0},
    {"short",TOK_SHORT,0},{"long",TOK_LONG,0},{"static",TOK_STATIC,0},{"inline",TOK_INLINE,0},{"const",TOK_CONST,0},
    {"volatile",TOK_VOLATILE,0},{"struct",TOK_STRUCT,0},{"union",TOK_UNION,0},{"typedef",TOK_TYPEDEF,0},{"enum",TOK_ENUM,0},
    {"if",TOK_IF,0},{"else",TOK_ELSE,0},{"for",TOK_FOR,0},{"while",TOK_WHILE,0},{"do",TOK_DO,0},{"switch",TOK_SWITCH,0},
    {"case",TOK_CASE,0},{"default",TOK_DEFAULT,0},{"break",TOK_BREAK,0},{"continue",TOK_CONTINUE,0},{"return",TOK_RETURN,0},
    {"goto",TOK_GOTO,0},{"sizeof",TOK_SIZEOF,0},{"extern",TOK_EXTERN,0},{"__attribute__",TOK_ATTRIBUTE,0},
    {"__attribute",TOK_ATTRIBUTE,0},{"asm",TOK_ASM,0},{"__asm__",TOK_ASM,0},{"__asm",TOK_ASM,0},
    {"__volatile__",TOK_VOLATILE,0},{"__volatile",TOK_VOLATILE,0},{"__inline__",TOK_INLINE,0},{"__inline",TOK_INLINE,0},
    {"__const",TOK_CONST,0},{"__const__",TOK_CONST,0},{"__signed__",TOK_SIGNED,0},{"__signed",TOK_SIGNED,0},
    {"bool",TOK_BOOL,0},{"_Bool",TOK_BOOL,0},{"true",TOK_TRUE,0},{"false",TOK_FALSE,0},{"nullptr",TOK_NULLPTR,0},
    {"__nullptr",TOK_NULLPTR,0},{"__null",TOK_NULLPTR,0},
    {"wchar_t",TOK_WCHAR_T,0},{"char8_t",TOK_CHAR8_T,20},{"char16_t",TOK_CHAR16_T,0},{"char32_t",TOK_CHAR32_T,0},
    {"float",TOK_FLOAT,0},{"double",TOK_DOUBLE,0},{"__int128",TOK_INT128,0},{"auto",TOK_AUTO,0},
    {"decltype",TOK_DECLTYPE,0},{"__decltype",TOK_DECLTYPE,0},{"__underlying_type",TOK_DECLTYPE,0},{"__typeof__",TOK_TYPEOF,0},{"__typeof",TOK_TYPEOF,0},{"typeof",TOK_TYPEOF,0},
    {"class",TOK_CLASS,0},{"public",TOK_PUBLIC,0},{"private",TOK_PRIVATE,0},{"protected",TOK_PROTECTED,0},
    {"virtual",TOK_VIRTUAL,0},{"friend",TOK_FRIEND,0},{"explicit",TOK_EXPLICIT,0},{"mutable",TOK_MUTABLE,0},
    {"operator",TOK_OPERATOR,0},{"this",TOK_THIS,0},{"new",TOK_NEW,0},{"delete",TOK_DELETE,0},{"namespace",TOK_NAMESPACE,0},
    {"using",TOK_USING,0},{"template",TOK_TEMPLATE,0},{"typename",TOK_TYPENAME,0},{"concept",TOK_CONCEPT,20},
    {"requires",TOK_REQUIRES,20},{"constexpr",TOK_CONSTEXPR,0},{"consteval",TOK_CONSTEVAL,20},{"constinit",TOK_CONSTINIT,20},
    {"static_assert",TOK_STATIC_ASSERT,0},{"_Static_assert",TOK_STATIC_ASSERT,0},{"noexcept",TOK_NOEXCEPT,0},
    {"alignas",TOK_ALIGNAS,0},{"_Alignas",TOK_ALIGNAS,0},{"alignof",TOK_ALIGNOF,0},{"__alignof__",TOK_ALIGNOF,0},
    {"__alignof",TOK_ALIGNOF,0},{"_Alignof",TOK_ALIGNOF,0},{"thread_local",TOK_THREAD_LOCAL,0},{"__thread",TOK_THREAD_LOCAL,0},
    {"_Thread_local",TOK_THREAD_LOCAL,0},{"register",TOK_REGISTER,0},{"__restrict",TOK_RESTRICT,0},{"__restrict__",TOK_RESTRICT,0},
    {"__extension__",TOK_EXTENSION,0},{"static_cast",TOK_STATIC_CAST,0},{"const_cast",TOK_CONST_CAST,0},
    {"reinterpret_cast",TOK_REINTERPRET_CAST,0},{"dynamic_cast",TOK_DYNAMIC_CAST,0},{"typeid",TOK_TYPEID,0},{"try",TOK_TRY,0},
    {"catch",TOK_CATCH,0},{"throw",TOK_THROW,0},{"export",TOK_EXPORT,0},{"co_await",TOK_CO_AWAIT,20},{"co_yield",TOK_CO_YIELD,20},
    {"co_return",TOK_CO_RETURN,20},
    /* operators */
    {"<<=",TOK_SHLASSIGN,0},{">>=",TOK_SHRASSIGN,0},{"->",TOK_ARROW,0},{"++",TOK_INC,0},{"--",TOK_DEC,0},{"&&",TOK_LAND,0},
    {"||",TOK_LOR,0},{"<<",TOK_SHL,0},{">>",TOK_SHR,0},{"<=",TOK_LE,0},{">=",TOK_GE,0},{"==",TOK_EQ,0},{"!=",TOK_NE,0},
    {"+=",TOK_PLUSASSIGN,0},{"-=",TOK_MINUSASSIGN,0},{"*=",TOK_STARASSIGN,0},{"/=",TOK_SLASHASSIGN,0},{"%=",TOK_PCTASSIGN,0},
    {"&=",TOK_AMPASSIGN,0},{"|=",TOK_ORASSIGN,0},{"^=",TOK_XORASSIGN,0},{"(",TOK_LPAR,0},{")",TOK_RPAR,0},{"{",TOK_LBRACE,0},
    {"}",TOK_RBRACE,0},{"[",TOK_LBRACK,0},{"]",TOK_RBRACK,0},{";",TOK_SEMI,0},{",",TOK_COMMA,0},{":",TOK_COLON,0},
    {"?",TOK_QUESTION,0},{".",TOK_DOT,0},{"&",TOK_AMP,0},{"|",TOK_OR,0},{"^",TOK_XOR,0},{"*",TOK_STAR,0},{"+",TOK_PLUS,0},
    {"-",TOK_MINUS,0},{"~",TOK_TILDE,0},{"!",TOK_BANG,0},{"/",TOK_SLASH,0},{"%",TOK_PCT,0},{"<",TOK_LT,0},{">",TOK_GT,0},
    {"=",TOK_ASSIGN,0},{"...",TOK_ELLIPSIS,0},{"::",TOK_COLCOL,0},{".*",TOK_DOTSTAR,0},{"->*",TOK_ARROWSTAR,0},{"<=>",TOK_SPACESHIP,20},
};

static uint32_t hash_n(const char *s, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) { h ^= (uint32_t)(unsigned char)s[i]; h *= 16777619u; }
    return h ^ (h >> 15);
}
uint32_t cx_hash_str(const char *s) { return hash_n(s, p_slen(s)); }
uint32_t cx_atomhash(const char *atom) { return ((CxAtom *)(void *)atom)[-1].hash; }

static CxAtom *atom_get(const char *s, uint32_t n)
{
    uint32_t h = hash_n(s, n);
    if (acap) {
        for (CxAtom *a = atab[h & (acap - 1)]; a; a = a->next) {
            if (a->hash != h || a->n != n) continue;
            const char *t = (const char *)(a + 1);
            uint32_t i = 0;
            while (i < n && t[i] == s[i]) i++;
            if (i == n) return a;
        }
    }
    if (acount * 2 >= acap) {
        uint32_t nc = acap ? acap * 2 : 4096;
        CxAtom **nt = (CxAtom **)zalloc(nc * (uint32_t)sizeof(CxAtom *));
        for (uint32_t i = 0; i < acap; i++)
            for (CxAtom *a = atab[i], *nx; a; a = nx) { nx = a->next; a->next = nt[a->hash & (nc - 1)]; nt[a->hash & (nc - 1)] = a; }
        atab = nt; acap = nc;
    }
    CxAtom *a = (CxAtom *)heap_alloc((uint32_t)sizeof(CxAtom) + n + 1);
    char *t = (char *)(a + 1);
    for (uint32_t i = 0; i < n; i++) t[i] = s[i];
    t[n] = 0;
    a->hash = h; a->n = n; a->kw = 0;
    a->next = atab[h & (acap - 1)];
    atab[h & (acap - 1)] = a;
    acount++;
    return a;
}

const char *cx_atom(const char *s, uint32_t n, int *kw)
{
    if (!acap) {
        for (uint32_t i = 0; i < sizeof kwtab / sizeof kwtab[0]; i++)
            if (cc_cxx >= kwtab[i].std) atom_get(kwtab[i].s, p_slen(kwtab[i].s))->kw = kwtab[i].k;
    }
    CxAtom *a = atom_get(s, n);
    *kw = (int)a->kw;
    return (const char *)(a + 1);
}
const char *cx_intern(const char *s) { int kw; return cx_atom(s, p_slen(s), &kw); }

static const char *opnames[TOK_CO_RETURN + 1];
const char *cx_opname(int op)
{
    if (opnames[op]) return opnames[op];
    const char *s = 0;
    if (op == TOK_LPAR) s = "()";
    else if (op == TOK_LBRACK) s = "[]";
    else if (op == TOK_NEW) s = " new";
    else if (op == TOK_DELETE) s = " delete";
    else if (op == TOK_TYPEID) s = " new[]";            /* new[] and delete[] have no token of their own: */
    else if (op == TOK_THROW) s = " delete[]";          /* typeid and throw stand for them */
    else for (uint32_t i = 0; i < sizeof kwtab / sizeof kwtab[0]; i++) if ((int)kwtab[i].k == op) { s = kwtab[i].s; break; }
    if (!s) s = "?";
    char b[32];
    uint32_t n = 0;
    for (const char *p = "operator"; *p; p++) b[n++] = *p;
    for (; *s; s++) b[n++] = *s;
    b[n] = 0;
    opnames[op] = cx_intern(b);
    return opnames[op];
}

/* ------------------------------------------------------------------ */
/* messages */
typedef struct { char *d; uint32_t n, cap; } SBuf;
static void sb_c(SBuf *b, char c)
{
    if (b->n + 1 >= b->cap) {
        uint32_t nc = b->cap ? b->cap * 2 : 128;
        char *d = (char *)heap_alloc(nc);
        for (uint32_t i = 0; i < b->n; i++) d[i] = b->d[i];
        b->d = d; b->cap = nc;
    }
    b->d[b->n++] = c;
    b->d[b->n] = 0;
}
static void sb_s(SBuf *b, const char *s) { if (s) while (*s) sb_c(b, *s++); }
static void sb_d(SBuf *b, long long v)
{
    char t[24];
    int n = 0;
    unsigned long long u = v < 0 ? 0 - (unsigned long long)v : (unsigned long long)v;
    do { unsigned long long q = u / 10; t[n++] = (char)('0' + (int)(u - q * 10)); u = q; } while (u);
    if (v < 0) sb_c(b, '-');
    while (n) sb_c(b, t[--n]);
}

static void type_str(SBuf *b, Type *t);
static void sym_str(SBuf *b, CxSym *s, int params);

/* %s a string, %d an int, %l a long long, %t a Type, %y a CxSym, %k a Token */
static void vfmt(SBuf *b, const char *f, __builtin_va_list ap)
{
    for (; *f; f++) {
        if (*f != '%') { sb_c(b, *f); continue; }
        f++;
        if (*f == 's') sb_s(b, __builtin_va_arg(ap, const char *));
        else if (*f == 'd') sb_d(b, __builtin_va_arg(ap, int));
        else if (*f == 'l') sb_d(b, __builtin_va_arg(ap, long long));
        else if (*f == 't') type_str(b, __builtin_va_arg(ap, Type *));
        else if (*f == 'y') sym_str(b, __builtin_va_arg(ap, CxSym *), 1);
        else if (*f == 'k') sb_s(b, tok_spell(__builtin_va_arg(ap, Token *)));
        else sb_c(b, *f);
    }
}
char *cx_fmt(const char *fmt, ...)
{
    SBuf b; b.d = 0; b.n = 0; b.cap = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vfmt(&b, fmt, ap);
    __builtin_va_end(ap);
    if (!b.d) sb_s(&b, " ");
    return b.d;
}
/* a message is one line, whatever text of the program stands in it */
static char *one_line(char *s)
{
    for (char *p = s; p && *p; p++) if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
    return s;
}
int cx_hard;
void cx_err(Token *t, const char *fmt, ...)
{
    if (perr) return;
#ifdef TRAPLOG
    if (cx_trap) { SBuf b; b.d = 0; b.n = 0; b.cap = 0; __builtin_va_list ap; __builtin_va_start(ap, fmt); vfmt(&b, fmt, ap); __builtin_va_end(ap); extern int dprintf(int, const char *, ...); dprintf(2, "trap %s:%d: %s\n", t && t->file ? t->file : "?", t ? t->line : 0, one_line(b.d)); }
#endif
    if (cx_trap) { perr = 1; return; }
    cx_hard = 1;
    SBuf b; b.d = 0; b.n = 0; b.cap = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vfmt(&b, fmt, ap);
    __builtin_va_end(ap);
    err_tok(t, one_line(b.d), 0, 0);
}
void cx_err_at(Node *n, const char *fmt, ...)
{
    if (perr) return;
    if (cx_trap) { perr = 1; return; }
    cx_hard = 1;
    SBuf b; b.d = 0; b.n = 0; b.cap = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vfmt(&b, fmt, ap);
    __builtin_va_end(ap);
    err_tok(cx_tok(n), one_line(b.d), 0, 0);
}
void cx_nyi(Token *t, const char *what) { cx_err(t, "%s are not supported", what); }

Token *cx_tok(Node *n)
{
    static Token tk[8];
    static int i;
    Token *t = &tk[i++ & 7];
    *t = T[0];
    t->line = n ? n->line : 0;
    t->file = n ? n->file : 0;
    t->text = 0;
    return t;
}

/* ------------------------------------------------------------------ */
/* the parser's place */
void cx_save(CxPos *p)
{
    p->p = P; p->err = perr; p->scope = cx_scope; p->f = cx_f; p->cls = cx_cls; p->uneval = cx_uneval;
    p->indef = cx_indef;
    p->nogt = cx_nogt; p->limit = cx_limit; p->trap = cx_trap; p->access_off = cx_access_off; p->constctx = cx_constctx;
}
void cx_restore(CxPos *p)
{
    P = p->p; perr = p->err || cx_hard; cx_scope = p->scope; cx_f = p->f; cx_cls = p->cls; cx_uneval = p->uneval;
    cx_indef = p->indef;
    cx_nogt = p->nogt; cx_limit = p->limit; cx_trap = p->trap; cx_access_off = p->access_off; cx_constctx = p->constctx;
}

/* ------------------------------------------------------------------ */
/* scopes and symbols */
CxScope *cx_new_scope(int kind, CxScope *up, CxSym *sym)
{
    CxScope *s = (CxScope *)zalloc(sizeof(CxScope));
    s->kind = kind; s->up = up; s->sym = sym;
    s->depth = up ? up->depth + 1 : 0;
    return s;
}
CxBind *cx_find_here(CxScope *s, const char *name)
{
    if (!s->n) return 0;
    for (uint32_t i = cx_atomhash(name) & (s->cap - 1);; i = (i + 1) & (s->cap - 1)) {
        if (s->tab[i].name == name) return &s->tab[i];
        if (!s->tab[i].name) return 0;
    }
}
CxBind *cx_bind(CxScope *s, const char *name)
{
    CxBind *b = cx_find_here(s, name);
    if (b) return b;
    if ((s->n + 1) * 4 > s->cap * 3) {
        uint32_t nc = s->cap ? s->cap * 2 : 8;
        CxBind *nt = (CxBind *)zalloc(nc * (uint32_t)sizeof(CxBind));
        for (uint32_t i = 0; i < s->cap; i++) {
            if (!s->tab[i].name) continue;
            uint32_t k = cx_atomhash(s->tab[i].name) & (nc - 1);
            while (nt[k].name) k = (k + 1) & (nc - 1);
            nt[k] = s->tab[i];
        }
        s->tab = nt; s->cap = nc;
    }
    uint32_t k = cx_atomhash(name) & (s->cap - 1);
    while (s->tab[k].name) k = (k + 1) & (s->cap - 1);
    s->tab[k].name = name;
    s->n++;
    return &s->tab[k];
}
CxSym *cx_new_sym(int kind, const char *name, Type *t, Token *tok)
{
    CxSym *s = (CxSym *)zalloc(sizeof(CxSym));
    s->kind = kind; s->name = name; s->type = t; s->seq = ++cx_seq;
    if (tok) { s->file = tok->file; s->line = tok->line; }
    return s;
}
void cx_add_use(CxScope *s, CxScope *ns)
{
    if (s == ns) return;
    for (int i = 0; i < s->nuse; i++) if (s->use[i] == ns) return;
    if (s->nuse >= s->capuse) {
        int nc = s->capuse ? s->capuse * 2 : 4;
        CxScope **n = (CxScope **)heap_alloc((uint32_t)nc * (uint32_t)sizeof(CxScope *));
        for (int i = 0; i < s->nuse; i++) n[i] = s->use[i];
        s->use = n; s->capuse = nc;
    }
    s->use[s->nuse++] = ns;
}
void cx_set_add(CxSet *s, CxSym *f)
{
    for (int i = 0; i < s->n; i++) if (s->v[i] == f) return;
    if (s->n >= s->cap) {
        int nc = s->cap ? s->cap * 2 : 8;
        CxSym **n = (CxSym **)heap_alloc((uint32_t)nc * (uint32_t)sizeof(CxSym *));
        for (int i = 0; i < s->n; i++) n[i] = s->v[i];
        s->v = n; s->cap = nc;
    }
    s->v[s->n++] = f;
}
CxScope *cx_ns_of(CxScope *s)
{
    while (s && s->kind != SC_NS) s = s->up;
    return s ? s : cx_global;
}

/* ------------------------------------------------------------------ */
/* types */
static Type *dup_type(Type *t)
{
    Type *n = (Type *)heap_alloc(sizeof(Type));
    *n = *t;
    return n;
}
int cx_is_ref(Type *t) { return t && (t->cx == CX_LREF || t->cx == CX_RREF); }
Type *cx_noref(Type *t) { return cx_is_ref(t) ? t->ptr_to : t; }
Type *cx_ref(Type *t, int rv)
{
    if (t->cx == CX_LREF) return t;
    if (t->cx == CX_RREF) { if (rv) return t; t = t->ptr_to; }
    Type *r = mktype(T_ptr, 8, 8, 0);
    r->ptr_to = t;
    r->cx = rv ? CX_RREF : CX_LREF;
    return r;
}
int cx_cv(Type *t)
{
    while (t->kind == T_array) t = t->elem;
    return (t->is_const ? 1 : 0) | (t->is_volatile ? 2 : 0);
}
/* cv of an array is that of its elements; references and functions have none */
Type *cx_setcv(Type *t, int cv)
{
    if (cx_is_ref(t) || t->kind == T_func) return t;
    if (cx_cv(t) == cv) return t;
    Type *n = dup_type(t);
    if (t->kind == T_array) { n->elem = cx_setcv(t->elem, cv); return n; }
    n->is_const = cv & 1; n->is_volatile = (cv >> 1) & 1;
    return n;
}
Type *cx_addcv(Type *t, int cv) { return cx_setcv(t, cx_cv(t) | cv); }
Type *cx_bare(Type *t) { return cx_setcv(cx_noref(t), 0); }

static int same_core(Type *a, Type *b)
{
    if (a->kind != b->kind || a->cx != b->cx) return 0;
    if (a->cx == CX_TPARM) return a->cs == b->cs;
    if (a->cx == CX_TEXP) return cx_same(a->ptr_to, b->ptr_to);
    if (a->mcls && b->mcls && (a->cx == CX_MEMFN || a->cx == CX_MEMPTR) && !a->mcls->strct != !b->mcls->strct) return 0;
    if (a->mcls && b->mcls && (a->cx == CX_MEMFN || a->cx == CX_MEMPTR) && !a->mcls->strct) return cx_same(a->mcls, b->mcls) && cx_same(a->ptr_to, b->ptr_to);
    switch (a->kind) {
    case T_void: return 1;
    case T_ptr:
        if (a->cx == CX_NULLPTR) return 1;
        return cx_same(a->ptr_to, b->ptr_to);
    case T_array: return a->arr_len == b->arr_len && a->cs == b->cs && cx_same(a->elem, b->elem);
    case T_struct:
        if (a->cx == CX_MEMFN) return a->mcls->strct == b->mcls->strct && cx_same(a->ptr_to, b->ptr_to);
        return a->strct == b->strct;
    case T_func: {
        if (a->fq != b->fq || !a->fvariadic != !b->fvariadic || !cx_same(a->fret, b->fret)) return 0;
        Node *p = a->fparams, *q = b->fparams;
        for (; p && q; p = p->next, q = q->next) if (!cx_same(p->type, q->type)) return 0;
        return !p && !q;
    }
    default:
        if (a->cx == CX_MEMPTR) return a->mcls->strct == b->mcls->strct && cx_same(a->ptr_to, b->ptr_to);
        if (a->is_enum || b->is_enum) return a->cs == b->cs;
        return !a->is_bool == !b->is_bool && !a->is_i128 == !b->is_i128 && !a->is_float == !b->is_float &&
               !a->is_ldbl == !b->is_ldbl && a->strct == b->strct;
    }
}
int cx_same(Type *a, Type *b)
{
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (a->kind != T_array && (!a->is_const != !b->is_const || !a->is_volatile != !b->is_volatile)) return 0;
    return same_core(a, b);
}
int cx_same_uq(Type *a, Type *b)
{
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (a->kind == T_array && b->kind == T_array) return a->arr_len == b->arr_len && cx_same_uq(a->elem, b->elem);
    return same_core(a, b);
}
int cx_same_fn(Type *a, Type *b)
{
    if ((a->fq & ~FQ_NOEXCEPT) != (b->fq & ~FQ_NOEXCEPT) || !a->fvariadic != !b->fvariadic) return 0;
    Node *p = a->fparams, *q = b->fparams;
    for (; p && q; p = p->next, q = q->next) if (!cx_same(p->type, q->type)) return 0;
    return !p && !q;
}

int cx_is_class(Type *t) { return t && t->kind == T_struct && t->cx == 0; }
CxClass *cx_class_of(Type *t) { return cx_is_class(t) && t->strct ? t->strct->cls : 0; }
int cx_is_enum(Type *t) { return t && t->is_enum; }
int cx_is_scoped(Type *t) { return t && t->is_enum && t->cs && (t->cs->val & 1); }
int cx_is_int(Type *t) { return t && t->kind >= T_char && t->kind <= T_ulong && !t->is_float && !t->is_enum && t->cx != CX_MEMPTR && t->cx != CX_TPARM && t->cx != CX_AUTO; }
int cx_is_flt(Type *t) { return t && t->is_float; }
int cx_is_arith(Type *t) { return cx_is_int(t) || cx_is_flt(t); }
int cx_is_ptr(Type *t) { return t && t->kind == T_ptr && t->cx == 0; }
int cx_is_nullptr(Type *t) { return t && t->cx == CX_NULLPTR; }
int cx_is_memptr(Type *t) { return t && t->cx == CX_MEMPTR; }
int cx_is_memfn(Type *t) { return t && t->cx == CX_MEMFN; }
int cx_is_scalar(Type *t)
{
    return cx_is_arith(t) || cx_is_enum(t) || cx_is_ptr(t) || cx_is_nullptr(t) || cx_is_memptr(t) || cx_is_memfn(t);
}
int cx_is_void(Type *t) { return t && t->kind == T_void; }
int cx_is_auto(Type *t)
{
    for (; t; t = t->kind == T_ptr ? t->ptr_to : t->kind == T_array ? t->elem : t->kind == T_func ? t->fret : 0)
        if (t->cx == CX_AUTO || t->cx == CX_DAUTO) return 1;
    return 0;
}
int cx_unsigned(Type *t) { return !cc64_is_signed(t); }

Type *cx_memptr(Type *cls, Type *t)
{
    Type *r;
    if (t->kind == T_func) {
        static StructDef *sd;
        if (!sd) {
            /* {ptr, adj}: ptr = the function, or 1 + the offset in the virtual table; adj is added to this */
            sd = (StructDef *)zalloc(sizeof(StructDef));
            sd->tag = "__ptrmemfunc";
            Field *f = (Field *)zalloc(sizeof(Field)), *g = (Field *)zalloc(sizeof(Field));
            f->name = "ptr"; f->type = ty_long; g->name = "adj"; g->type = ty_long; g->offset = 8;
            f->next = g;
            sd->fields = f; sd->nfields = 2; sd->size = 16; sd->align = 8; sd->complete = 1;
        }
        r = mktype(T_struct, 16, 8, 0);
        r->strct = sd;
        r->cx = CX_MEMFN;
    } else {
        r = mktype(T_long, 8, 8, 1);
        r->cx = CX_MEMPTR;
    }
    r->ptr_to = t;
    r->mcls = cx_setcv(cls, 0);
    return r;
}
Type *cx_func_type(Type *ret, Node *params, int variadic, int fq)
{
    Type *t = mktype(T_func, 1, 1, 0);
    t->fret = ret; t->fparams = params; t->fproto = 1; t->fvariadic = variadic; t->fq = (uint8_t)fq;
    return t;
}
Type *cx_enum_under(Type *t) { return t->ptr_to ? t->ptr_to : ty_int; }

/* [conv.prom] */
Type *cx_promoted(Type *t)
{
    if (cx_is_flt(t)) return t->is_ldbl ? ty_ldouble : t->size == 4 ? ty_float : ty_double;
    if (cx_is_enum(t)) {
        if (cx_is_scoped(t)) return t;
        return t->cs && t->cs->prom ? t->cs->prom : cx_promoted(cx_enum_under(t));
    }
    if (!cx_is_int(t)) return cx_setcv(t, 0);
    if (t->is_i128) return cx_unsigned(t) ? ty_u128 : ty_i128;
    switch (t->kind) {
    case T_long: return t->cx == CX_LLONG ? ty_llong : ty_long;
    case T_ulong: return t->cx == CX_LLONG ? ty_ullong : ty_ulong;
    case T_uint: return ty_uint;
    default: return ty_int;
    }
}
static int cxrank(Type *t) { return t->is_i128 ? 6 : t->kind == T_long || t->kind == T_ulong ? (t->cx == CX_LLONG ? 5 : 4) : 3; }
Type *cx_common(Type *a, Type *b)
{
    a = cx_promoted(a); b = cx_promoted(b);
    if (cx_is_flt(a) || cx_is_flt(b)) {
        if ((cx_is_flt(a) && a->is_ldbl) || (cx_is_flt(b) && b->is_ldbl)) return ty_ldouble;
        if ((cx_is_flt(a) && a->size == 8) || (cx_is_flt(b) && b->size == 8)) return ty_double;
        return ty_float;
    }
    int ra = cxrank(a), rb = cxrank(b), ua = cx_unsigned(a), ub = cx_unsigned(b);
    if (ua == ub) return ra >= rb ? a : b;
    if (ub) { Type *t = a; int r = ra; a = b; b = t; ra = rb; rb = r; }      /* a is the unsigned one */
    if (ra >= rb) return a;
    if (cc64_size(b) > cc64_size(a)) return b;
    return rb == 5 ? ty_ullong : rb == 4 ? ty_ulong : ty_uint;
}

uint32_t cx_sizeof(Type *t)
{
    t = cx_noref(t);
    return cc64_size(t);
}
/* an anonymous union: its members are nobody's to destroy */
int cx_in_anon_union(Type *t)
{
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(t);
    return c && c->anon && c->is_union;
}
int cx_complete(Type *t)
{
    while (t && t->kind == T_array) { if (!t->arr_len) return 0; t = t->elem; }
    if (!t || t->kind == T_void) return 0;
    if (cx_is_class(t)) {
        CxClass *c = cx_class_of(t);
        if (!t->strct->complete && c && c->sym && (c->sym->tmpl || c->enclosing) && !c->defining) return cx_tmpl_complete(c);
        return t->strct->complete;
    }
    if (cx_is_enum(t) && t->cs) return (t->cs->val & 6) != 0;
    return 1;
}
int cx_need_complete(Type *t, Token *tok)
{
    if (cx_complete(t)) return 1;
    if (t->kind == T_void) cx_err(tok, "'void' is not a complete type");
    else cx_err(tok, "'%t' is an incomplete type", t);
    return 0;
}

/* ------------------------------------------------------------------ */
/* names of types and symbols for messages (and __PRETTY_FUNCTION__) */
static void scope_str(SBuf *b, CxScope *s)
{
    if (!s || !s->sym || s->kind == SC_TMPL) { if (s && s->up) scope_str(b, s->up); return; }
    scope_str(b, s->up);
    if (s->kind == SC_BLOCK) return;
    if (s->sym->name == cx_n_anon) sb_s(b, "{anonymous}");
    else sym_str(b, s->sym, 0);
    sb_s(b, "::");
}
static void params_str(SBuf *b, Type *f)
{
    sb_c(b, '(');
    int n = 0;
    for (Node *p = f->fparams; p; p = p->next) { if (n++) sb_s(b, ", "); type_str(b, p->type); }
    if (f->fvariadic) sb_s(b, n ? ", ..." : "...");
    sb_c(b, ')');
    if (f->fq & FQ_CONST) sb_s(b, " const");
    if (f->fq & FQ_VOLATILE) sb_s(b, " volatile");
    if (f->fq & FQ_LREF) sb_s(b, " &");
    if (f->fq & FQ_RREF) sb_s(b, " &&");
}
static void sym_str(SBuf *b, CxSym *s, int full)
{
    if (!s) { sb_s(b, "?"); return; }
    if (full && s->scope && s->kind != CS_VAR + 100 && !(s->fl & (SF_LOCAL | SF_PARAM))) scope_str(b, s->scope);
    if (s->kind == CS_FUNC && s->fn && s->fn->what != FN_PLAIN) {
        if (s->fn->what == FN_CONV) { sb_s(b, "operator "); type_str(b, s->type->fret); }
        else {
            if (s->fn->what == FN_DTOR) sb_c(b, '~');
            sb_s(b, s->fn->cls && s->fn->cls->sym ? s->fn->cls->sym->name : "?");
        }
    } else if (s->kind == CS_CLASS && s->cls && s->cls->unnamed) sb_s(b, s->cls->tdname ? s->cls->tdname : s->cls->is_union ? "<unnamed union>" : "<unnamed struct>");
    else sb_s(b, s->name ? s->name : s->kind == CS_ENUM ? "<unnamed enum>" : "<unnamed>");
    if (s->tmpl) sb_s(b, cx_targs_str(s));
    if (full && s->kind == CS_FUNC && s->type) params_str(b, s->type);
}

/* the declarator parts: what stands before and after a name */
static void type_pre(SBuf *b, Type *t);
static void type_post(SBuf *b, Type *t);
static void cv_str(SBuf *b, Type *t)
{
    if (t->is_const) sb_s(b, " const");
    if (t->is_volatile) sb_s(b, " volatile");
}
static void type_pre(SBuf *b, Type *t)
{
    if (t->kind == T_array) { type_pre(b, t->elem); return; }
    if (t->kind == T_func) { type_pre(b, t->fret); sb_c(b, ' '); return; }
    if ((t->kind == T_ptr && t->cx != CX_NULLPTR) || t->cx == CX_MEMPTR || t->cx == CX_MEMFN) {
        Type *u = t->ptr_to;
        type_pre(b, u);
        if (u->kind == T_array) sb_c(b, ' ');
        if (u->kind == T_func || u->kind == T_array) sb_c(b, '(');
        if (t->mcls) { if (u->kind != T_func && u->kind != T_array) sb_c(b, ' '); type_str(b, t->mcls); sb_s(b, "::"); }
        sb_s(b, t->cx == CX_LREF ? "&" : t->cx == CX_RREF ? "&&" : "*");
        cv_str(b, t);
        return;
    }
    if (t->is_const) sb_s(b, "const ");
    if (t->is_volatile) sb_s(b, "volatile ");
    if (t->cx == CX_AUTO) { sb_s(b, t->cs ? t->cs->name : "auto"); return; }
    if (t->cx == CX_TEXP) { type_str(b, t->ptr_to); sb_s(b, "..."); return; }
    if (t->cx == CX_DAUTO) { sb_s(b, "decltype(auto)"); return; }
    if (t->cx == CX_NULLPTR) { sb_s(b, "std::nullptr_t"); return; }
    if (t->cs) { sym_str(b, t->cs, 1); return; }
    if (t->kind == T_struct) { sb_s(b, t->strct && t->strct->tag ? t->strct->tag : "<unnamed>"); return; }
    if (t->is_float) { sb_s(b, t->is_ldbl ? "long double" : t->size == 4 ? "float" : "double"); return; }
    if (t->is_bool) { sb_s(b, "bool"); return; }
    if (t->is_i128) { sb_s(b, t->kind == T_ulong ? "__int128 unsigned" : "__int128"); return; }
    if (t->cx == CX_WCHAR) { sb_s(b, "wchar_t"); return; }
    if (t->cx == CX_CHAR8) { sb_s(b, "char8_t"); return; }
    if (t->cx == CX_CHAR16) { sb_s(b, "char16_t"); return; }
    if (t->cx == CX_CHAR32) { sb_s(b, "char32_t"); return; }
    static const char *const nm[] = { "void", "char", "signed char", "unsigned char", "short int", "short unsigned int",
                                      "int", "unsigned int", "long int", "long unsigned int" };
    if (t->cx == CX_LLONG) { sb_s(b, t->kind == T_long ? "long long int" : "long long unsigned int"); return; }
    sb_s(b, t->kind <= T_ulong ? nm[t->kind] : "?");
}
static void type_post(SBuf *b, Type *t)
{
    if (t->kind == T_array) {
        sb_s(b, " [");
        if (t->arr_len) sb_d(b, t->arr_len);
        sb_c(b, ']');
        type_post(b, t->elem);
        return;
    }
    if (t->kind == T_func) { params_str(b, t); type_post(b, t->fret); return; }
    if ((t->kind == T_ptr && t->cx != CX_NULLPTR) || t->cx == CX_MEMPTR || t->cx == CX_MEMFN) {
        if (t->ptr_to->kind == T_func || t->ptr_to->kind == T_array) sb_c(b, ')');
        type_post(b, t->ptr_to);
    }
}
static void type_str(SBuf *b, Type *t)
{
    if (!t) { sb_s(b, "?"); return; }
    type_pre(b, t);
    type_post(b, t);
}
const char *cx_tname(Type *t) { return cx_fmt("%t", t); }

/* ------------------------------------------------------------------ */
/* nodes */
Node *cx_mk(int k, Type *t, int cat, Token *tok)
{
    Node *n = mk((NodeKind)k, tok);
    n->type = t;
    n->cat = (uint8_t)cat;
    return n;
}
Node *cx_copy(Node *n)
{
    Node *c = (Node *)heap_alloc(sizeof(Node));
    *c = *n;
    c->next = 0;
    return c;
}
Node *cx_int(long long v, Type *t, Token *tok) { return new_intlit(v, t, tok); }

/* ------------------------------------------------------------------ */
static Type *distinct(TypeKind k, uint32_t size, int sign, int cx)
{
    Type *t = mktype(k, size, size, sign);
    t->cx = (uint8_t)cx;
    return t;
}
void cx_base_init(void)
{
    ty_llong = distinct(T_long, 8, 1, CX_LLONG);
    ty_ullong = distinct(T_ulong, 8, 0, CX_LLONG);
    ty_wchar = distinct(T_int, 4, 1, CX_WCHAR);
    ty_char8 = distinct(T_uchar, 1, 0, CX_CHAR8);
    ty_char16 = distinct(T_ushort, 2, 0, CX_CHAR16);
    ty_char32 = distinct(T_uint, 4, 0, CX_CHAR32);
    ty_nullptr = distinct(T_ptr, 8, 0, CX_NULLPTR);
    ty_nullptr->ptr_to = ty_void;
    ty_auto = distinct(T_int, 4, 1, CX_AUTO);
    ty_dauto = distinct(T_int, 4, 1, CX_DAUTO);
    cx_n_ctor = cx_intern("(ctor)");
    cx_n_dtor = cx_intern("(dtor)");
    cx_n_conv = cx_intern("(conversion)");
    cx_n_std = cx_intern("std");
    cx_n_begin = cx_intern("begin");
    cx_n_end = cx_intern("end");
    cx_n_this = cx_intern("this");
    cx_n_init_list = cx_intern("initializer_list");
    cx_n_final = cx_intern("final");
    cx_n_override = cx_intern("override");
    cx_n_get = cx_intern("get");
    cx_n_anon = cx_intern("_GLOBAL__N_1");
    cx_n_type_info = cx_intern("type_info");
    cx_n_tuple_size = cx_intern("tuple_size");
    cx_n_tuple_element = cx_intern("tuple_element");
    cx_n_value = cx_intern("value");
    cx_n_type = cx_intern("type");
    cx_n_main = cx_intern("main");
    cx_f = 0; cx_cls = 0; cx_uneval = 0; cx_nogt = 0; cx_limit = 0; cx_seq = 0; cx_access_off = 0; cx_constctx = 0;
    cx_langc = 0; cx_trap = 0;
    cx_global = cx_new_scope(SC_NS, 0, 0);
    cx_cnames = cx_new_scope(SC_NS, 0, 0);
    cx_scope = cx_global;
    CxSym *std = cx_new_sym(CS_NS, cx_n_std, 0, 0);
    std->scope = cx_global;
    std->ns = cx_new_scope(SC_NS, cx_global, std);
    cx_bind(cx_global, cx_n_std)->sym = std;
    cx_std = std->ns;
}

/* the chain n goes to the end of a list */
void cx_append(Node **head, Node **tail, Node *n)
{
    while (n) { Node *nx = n->next; n->next = 0; if (*tail) (*tail)->next = n; else *head = n; *tail = n; n = nx; }
}
