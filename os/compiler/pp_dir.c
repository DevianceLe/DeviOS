/* pp_dir.c -- the preprocessor's directives: #if expressions, #define, #include, #pragma, conditional groups; and
 * a whole file with everything it includes (pp_unit). */
#include "lex.h"

/* ------------------------------------------------------------------ */
/* conditional inclusion: the stack of open #if groups */
#define PP_MAXCOND 128
static int pc_ctx[PP_MAXCOND];        /* 0 then, 1 elif, 2 else */
static int pc_incl[PP_MAXCOND];       /* some group of this #if was taken */
static PTok *pc_tok[PP_MAXCOND];
static int npc;

static PTok *pp_line_end(PTok *t)
{
    while (t->kind != PK_EOF && !t->bol) t = t->next;
    return t;
}
static int pp_is_dir(PTok *t, const char *w)
{
    return t->bol && pt_is(t, "#") && !t->hs && t->next->kind == PK_IDENT && !t->next->bol && pt_is(t->next, w);
}
/* skip a group whose condition is false: to the #elif / #else / #endif that
 * belongs to it (nested #if groups are skipped whole) */
static PTok *pp_skip_group(PTok *t)
{
    int d = 0;
    while (t->kind != PK_EOF) {
        if (pp_is_dir(t, "if") || pp_is_dir(t, "ifdef") || pp_is_dir(t, "ifndef")) { d++; t = t->next->next; continue; }
        if (d > 0 && pp_is_dir(t, "endif")) { d--; t = t->next->next; continue; }
        if (d == 0 && (pp_is_dir(t, "elif") || pp_is_dir(t, "else") || pp_is_dir(t, "endif"))) return t;
        t = t->next;
    }
    return t;
}

/* ------------------------------------------------------------------ */
/* #if expressions: intmax_t / uintmax_t arithmetic */
typedef struct { PTok *t; int bad; PTok *where; int skip; } PEx;   /* skip: an operand that is not evaluated */

static long long pe_cond(PEx *x, int *uns);

static long long pe_charval(PTok *t, int *uns)
{
    const char *s = t->s + 1;
    long long v = 0;
    uint32_t pl, nu;
    int enc = lit_prefix(t->s, &pl);
    if (enc) {                     /* L'x' is an int, u'x' / U'x' unsigned */
        *uns = enc != CC_ENC_W;
        return lit_charval(t->s, t->n, enc, &nu);
    }
    if (*s == '\\') { s++; v = (long long)(signed char)(unsigned char)escape64(&s); }
    else v = (long long)(signed char)(unsigned char)*s;
    return v;
}

static long long pe_num(PEx *x, PTok *t, int *uns)
{
    char *s = pt_str(t);
    unsigned long long v = 0;
    uint32_t i = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        i = 2;
        while (hexval(s[i]) >= 0) { v = v * 16 + (unsigned long long)hexval(s[i]); i++; }
    } else if (s[0] == '0') {
        while (s[i] >= '0' && s[i] <= '7') { v = v * 8 + (unsigned long long)(s[i] - '0'); i++; }
    } else {
        while (isdig(s[i])) { v = v * 10 + (unsigned long long)(s[i] - '0'); i++; }
    }
    *uns = 0;
    while (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L') {
        if (s[i] == 'u' || s[i] == 'U') *uns = 1;
        i++;
    }
    if (s[i]) { pp_err(t, "invalid integer constant '", s, "' in #if"); x->bad = 1; }
    if (v > 0x7FFFFFFFFFFFFFFFULL) *uns = 1;
    return (long long)v;
}

static long long pe_unary(PEx *x, int *uns)
{
    PTok *t = x->t;
    *uns = 0;
    if (t->kind == PK_EOF) { x->bad = 1; return 0; }
    if (t->kind == PK_PUNCT) {
        if (pt_is(t, "(")) {
            x->t = t->next;
            long long v = pe_cond(x, uns);
            if (pt_is(x->t, ")") && x->t->kind == PK_PUNCT) x->t = x->t->next; else x->bad = 1;
            return v;
        }
        if (pt_is(t, "!")) { x->t = t->next; long long v = pe_unary(x, uns); *uns = 0; return !v; }
        if (pt_is(t, "-")) { x->t = t->next; long long v = pe_unary(x, uns); return (long long)(0 - (unsigned long long)v); }
        if (pt_is(t, "+")) { x->t = t->next; return pe_unary(x, uns); }
        if (pt_is(t, "~")) { x->t = t->next; long long v = pe_unary(x, uns); return ~v; }
        x->bad = 1;
        return 0;
    }
    x->t = t->next;
    if (t->kind == PK_NUM) return pe_num(x, t, uns);
    if (t->kind == PK_CHAR) return pe_charval(t, uns);
    if (t->kind == PK_IDENT) return cc_cxx && pt_is(t, "true");    /* an identifier left after expansion */
    x->bad = 1;
    return 0;
}

static int pe_prec(PTok *t)
{
    static const char *const ops[] = { "*", "/", "%", "+", "-", "<<", ">>", "<", ">", "<=", ">=",
                                       "==", "!=", "&", "^", "|", "&&", "||" };
    static const int pr[] = { 10, 10, 10, 9, 9, 8, 8, 7, 7, 7, 7, 6, 6, 5, 4, 3, 2, 1 };
    if (t->kind != PK_PUNCT) return 0;
    for (int i = 0; i < 18; i++) if (pt_is(t, ops[i])) return pr[i];
    return 0;
}

static long long pe_bin(PEx *x, int minp, int *uns)
{
    long long a = pe_unary(x, uns);
    for (;;) {
        PTok *op = x->t;
        int p = pe_prec(op);
        if (!p || p < minp) return a;
        x->t = op->next;
        int ub = 0;
        long long b;
        if (pt_is(op, "&&") || pt_is(op, "||")) {
            /* the right operand is not evaluated when the left decides: 0 && 1/0 */
            int sk = pt_is(op, "&&") ? !a : a != 0;
            x->skip += sk;
            b = pe_bin(x, p + 1, &ub);
            x->skip -= sk;
            a = pt_is(op, "&&") ? (a && b) : (a || b);
            *uns = 0;
            continue;
        }
        b = pe_bin(x, p + 1, &ub);
        int u = *uns || ub;
        unsigned long long ua = (unsigned long long)a, ubv = (unsigned long long)b, r = 0;
        long long v = 0;
        if (pt_is(op, "*")) v = (long long)(ua * ubv);
        else if (pt_is(op, "/") || pt_is(op, "%")) {
            if (b == 0 && x->skip) { a = 0; *uns = u; continue; }
            if (b == 0) { pp_err(op, "division by zero in #if", 0, 0); x->bad = 1; return 0; }
            int mod = pt_is(op, "%");
            if (u) { unsigned long long q = cc64_udiv(ua, ubv, &r); v = (long long)(mod ? r : q); }
            else {
                unsigned long long na = a < 0 ? 0 - ua : ua, nb = b < 0 ? 0 - ubv : ubv;
                unsigned long long q = cc64_udiv(na, nb, &r);
                if (mod) v = a < 0 ? (long long)(0 - r) : (long long)r;
                else v = ((a < 0) != (b < 0)) ? (long long)(0 - q) : (long long)q;
            }
        }
        else if (pt_is(op, "+")) v = (long long)(ua + ubv);
        else if (pt_is(op, "-")) v = (long long)(ua - ubv);
        else if (pt_is(op, "<<")) { v = (long long)(ua << (ubv & 63)); u = *uns; }
        else if (pt_is(op, ">>")) { v = *uns ? (long long)(ua >> (ubv & 63)) : (a >> (ubv & 63)); u = *uns; }
        else if (pt_is(op, "<")) { v = u ? ua < ubv : a < b; u = 0; }
        else if (pt_is(op, ">")) { v = u ? ua > ubv : a > b; u = 0; }
        else if (pt_is(op, "<=")) { v = u ? ua <= ubv : a <= b; u = 0; }
        else if (pt_is(op, ">=")) { v = u ? ua >= ubv : a >= b; u = 0; }
        else if (pt_is(op, "==")) { v = a == b; u = 0; }
        else if (pt_is(op, "!=")) { v = a != b; u = 0; }
        else if (pt_is(op, "&")) v = a & b;
        else if (pt_is(op, "^")) v = a ^ b;
        else if (pt_is(op, "|")) v = a | b;
        a = v;
        *uns = u;
    }
}

static long long pe_cond(PEx *x, int *uns)
{
    long long c = pe_bin(x, 1, uns);
    if (!(pt_is(x->t, "?") && x->t->kind == PK_PUNCT)) return c;
    x->t = x->t->next;
    int u1 = 0, u2 = 0;
    x->skip += !c;
    long long a = pe_cond(x, &u1);
    x->skip -= !c;
    if (pt_is(x->t, ":") && x->t->kind == PK_PUNCT) x->t = x->t->next; else { x->bad = 1; return 0; }
    x->skip += c != 0;
    long long b = pe_cond(x, &u2);
    x->skip -= c != 0;
    *uns = u1 || u2;
    return c ? a : b;
}

/* #include_next: the search goes on after the list's entry the current file came
 * from; pp_inc_dir[] has that entry + 1 for every file, 0 = not found through the list */
static int pp_inc_dir[MAXFILES];
static int pp_inc_next, pp_inc_found;

static char *pp_find_include(const char *f, uint32_t fl, int quoted, int from_file, char **path_out);

/* the attributes and builtins the compiler implements (or accepts and
 * ignores), for __has_attribute / __has_builtin; "__x__" spellings too */
static const char *const pp_attrs[] = {
    "aligned", "packed", "section", "used", "weak", "unused", "maybe_unused", "noreturn", "noinline",
    "always_inline", "cold", "hot", "format", "nonnull", "warn_unused_result", "fallthrough",
    "deprecated", "const", "pure", "malloc", "returns_nonnull", "sentinel", "no_instrument_function",
    "optimize", "gnu_inline", "artificial", "flatten", "leaf", "nothrow", "may_alias", 0 };
static const char *const pp_builtins[] = {
    "__builtin_va_start", "__builtin_va_arg", "__builtin_va_end", "__builtin_va_copy",
    "__builtin_frame_address", "__builtin_return_address", "__builtin_bswap16", "__builtin_bswap32",
    "__builtin_alloca",
    "__builtin_bswap64", "__builtin_ctz", "__builtin_ctzl", "__builtin_ctzll", "__builtin_clz",
    "__builtin_clzl", "__builtin_clzll", "__builtin_popcount", "__builtin_popcountl",
    "__builtin_popcountll", "__builtin_ffs", "__builtin_ffsl", "__builtin_ffsll", "__builtin_expect",
    "__builtin_unreachable", "__builtin_trap", "__builtin_offsetof", "__builtin_constant_p",
    "__builtin_memcpy", "__builtin_memmove", "__builtin_memset", "__builtin_memcmp", "__builtin_strlen",
    "__builtin_strcmp", "__builtin_strncmp", "__builtin_strcpy", "__builtin_strncpy", "__builtin_strchr",
    "__builtin_strrchr", "__builtin_strcat", "__builtin_abort", "__atomic_load_n", "__atomic_store_n",
    "__atomic_exchange_n", "__atomic_compare_exchange_n", "__atomic_fetch_add", "__atomic_fetch_sub",
    "__atomic_fetch_and", "__atomic_fetch_or", "__atomic_fetch_xor", "__atomic_add_fetch",
    "__atomic_sub_fetch", "__atomic_and_fetch", "__atomic_or_fetch", "__atomic_xor_fetch",
    "__atomic_thread_fence", "__atomic_signal_fence", "__sync_synchronize",
    /* floating point and the generic atomics */
    "__builtin_inf", "__builtin_inff", "__builtin_infl", "__builtin_huge_val", "__builtin_huge_valf",
    "__builtin_huge_vall", "__builtin_nan", "__builtin_nanf", "__builtin_nanl", "__builtin_fabs",
    "__builtin_fabsf", "__builtin_fabsl", "__builtin_copysign", "__builtin_copysignf", "__builtin_copysignl",
    "__builtin_sqrt", "__builtin_sqrtf", "__builtin_isnan", "__builtin_isinf", "__builtin_isfinite",
    "__builtin_signbit", "__builtin_isgreater", "__builtin_isgreaterequal", "__builtin_isless",
    "__builtin_islessequal", "__builtin_islessgreater", "__builtin_isunordered",
    "__atomic_load", "__atomic_store", "__atomic_exchange", "__atomic_compare_exchange", 0 };
/* ... and what C++ has besides */
static const char *const pp_cxx_builtins[] = {
    "__builtin_addressof", "__builtin_is_constant_evaluated", "__builtin_launder", "__builtin_bit_cast", "__builtin_LINE",
    "__builtin_FILE", "__builtin_FUNCTION", "__builtin_add_overflow", "__builtin_sub_overflow", "__builtin_mul_overflow",
    "__builtin_operator_new", "__builtin_operator_delete", "__builtin_memchr", "__builtin_nans", "__builtin_nansf", "__builtin_nansl", "__builtin_signbitf", "__builtin_signbitl", "__builtin_abs", "__builtin_labs", "__builtin_llabs",
    "__is_same", "__is_class", "__is_union", "__is_enum", "__underlying_type", "__is_empty", "__is_polymorphic", "__is_abstract",
    "__is_final", "__is_aggregate", "__is_base_of", "__is_standard_layout", "__is_trivial", "__is_trivially_copyable",
    "__is_literal_type", "__is_pod", "__has_virtual_destructor", "__has_trivial_destructor", "__is_constructible",
    "__is_nothrow_constructible", "__is_trivially_constructible", "__is_assignable", "__is_nothrow_assignable",
    "__is_trivially_assignable", "__is_convertible_to", "__has_unique_object_representations", 0 };

static int pp_name_in(PTok *n, const char *const *list, int strip)
{
    const char *s = n->s;
    uint32_t l = n->n;
    if (strip && l > 4 && s[0] == '_' && s[1] == '_' && s[l - 1] == '_' && s[l - 2] == '_') { s += 2; l -= 4; }
    for (int i = 0; list[i]; i++)
        if (p_slen(list[i]) == l && p_eqn(list[i], s, l)) return 1;
    return 0;
}

/* __has_include ( "f" | <f> ), __has_attribute ( x ), ... at t: the value, *after = past ')' */
static int pp_has(PTok *dir, PTok *t, PTok *end, PTok **after)
{
    PTok *n = t->next;
    int v = 0;
    *after = end;
    if (n == end || !pt_is(n, "(")) { pp_err(t, "'(' expected after '", pt_str(t), "'"); return 0; }
    n = n->next;
    if (pt_ident(t, "__has_include") || pt_ident(t, "__has_include_next")) {
        const char *f = 0;
        uint32_t fl = 0;
        int quoted = 0;
        if (n != end && n->kind == PK_STR) { f = n->s + 1; fl = n->n - 2; quoted = 1; n = n->next; }
        else if (n != end && pt_is(n, "<")) {
            Buf b; b.d = 0; b.n = 0; b.cap = 0;
            PTok *q = n->next;
            int first = 1;
            while (q != end && !pt_is(q, ">")) {
                if (!first && q->space) buf_putc(&b, ' ');
                first = 0;
                buf_puts(&b, q->s, q->n);
                q = q->next;
            }
            if (q == end) { pp_err(dir, "missing '>' in __has_include", 0, 0); return 0; }
            buf_z(&b);
            f = b.d; fl = b.n - 1;
            n = q->next;
        } else { pp_err(t, "__has_include expects \"FILE\" or <FILE>", 0, 0); return 0; }
        char *path = 0;
        pp_inc_next = pt_ident(t, "__has_include_next") && pp_inc_dir[dir->file];
        v = pp_find_include(f, fl, quoted, dir->file, &path) != 0;
        pp_inc_next = 0;
    } else {
        if (n == end || n->kind != PK_IDENT) { pp_err(t, "a name expected in '", pt_str(t), "'"); return 0; }
        if (pt_ident(t, "__has_attribute")) v = pp_name_in(n, pp_attrs, 1);
        else if (pt_ident(t, "__has_builtin")) v = pp_name_in(n, pp_builtins, 0) || (cc_cxx && pp_name_in(n, pp_cxx_builtins, 0));
        n = n->next;
    }
    if (n == end || !pt_is(n, ")")) { pp_err(t, "missing ')' after '", pt_str(t), "'"); return 0; }
    *after = n->next;
    return v;
}

/* the value of the #if / #elif whose tokens are t..end */
static int pp_if_value(PTok *dir, PTok *t, PTok *end)
{
    /* `defined X` / `defined(X)` first, then expand, then evaluate */
    PTok head;
    PTok *tail = &head;
    head.next = 0;
    while (t != end) {
        if (pt_ident(t, "defined")) {
            PTok *n = t->next;
            int par = 0;
            if (n != end && pt_is(n, "(") && n->kind == PK_PUNCT) { par = 1; n = n->next; }
            if (n == end || n->kind != PK_IDENT) { pp_err(t, "'defined' needs a macro name", 0, 0); return 0; }
            int v = pm_find(n->s, n->n) != 0;
            n = n->next;
            if (par) {
                if (n == end || !pt_is(n, ")")) { pp_err(t, "missing ')' after 'defined'", 0, 0); return 0; }
                n = n->next;
            }
            PTok *x = pt_new(PK_NUM, v ? "1" : "0", 1, t->file, t->line);
            tail->next = x; tail = x;
            t = n;
            continue;
        }
        if (t->kind == PK_IDENT && t->n > 6 && p_eqn(t->s, "__has_", 6)) {
            PMacro *hm = pm_find(t->s, t->n);
            if (hm && hm->builtin == PB_HAS) {
                PTok *after;
                int v = pp_has(dir, t, end, &after);
                PTok *x = pt_new(PK_NUM, v ? "1" : "0", 1, t->file, t->line);
                tail->next = x; tail = x;
                t = after;
                continue;
            }
        }
        PTok *x = pt_copy(t);
        x->bol = 0;
        tail->next = x; tail = x;
        t = t->next;
    }
    tail->next = pt_eof(dir->file, dir->line);
    pp_in_if = 1;
    PTok *e = pp_expand_all(head.next);
    pp_in_if = 0;
    /* __has_*( ) that macros produced (glibc: __glibc_has_attribute) */
    tail = &head;
    head.next = 0;
    while (e->kind != PK_EOF) {
        PMacro *hm = e->kind == PK_IDENT ? pm_find(e->s, e->n) : 0;
        if (hm && hm->builtin == PB_HAS) {
            PTok *eof = e;
            while (eof->kind != PK_EOF) eof = eof->next;
            PTok *after;
            int v = pp_has(dir, e, eof, &after);
            PTok *n = pt_new(PK_NUM, v ? "1" : "0", 1, e->file, e->line);
            tail->next = n; tail = n;
            e = after;
            continue;
        }
        tail->next = e; tail = e;
        e = e->next;
    }
    tail->next = e;
    e = head.next;
    PEx x;
    x.t = e; x.bad = 0; x.where = dir; x.skip = 0;
    int uns = 0;
    long long v = pe_cond(&x, &uns);
    if (x.bad || x.t->kind != PK_EOF) {
        if (!cc_nerrors) pp_err(dir, "invalid #if expression", 0, 0);
        else cc_error(pp_fname(dir->file), dir->line, "invalid #if expression", 0, 0);
        return 0;
    }
    return v != 0;
}

/* ------------------------------------------------------------------ */
/* directives */
static PTok *pp_def_macro(PTok *t, PTok *end)
{
    if (t == end || t->kind != PK_IDENT) { pp_err(t, "#define needs a macro name", 0, 0); return end; }
    PTok *nm = t;
    if (pt_ident(nm, "defined")) { pp_err(t, "'defined' cannot be used as a macro name", 0, 0); return end; }
    PMacro *m = pm_get(nm->s, nm->n);
    m->func = 0; m->nparams = 0; m->variadic = 0; m->builtin = 0;
    t = t->next;
    if (t != end && t->kind == PK_PUNCT && pt_is(t, "(") && !t->space) {
        const char *pn[64];
        uint32_t pl[64];
        int np = 0;
        m->func = 1;
        t = t->next;
        if (t != end && pt_is(t, ")")) t = t->next;
        else for (;;) {
            if (t == end) { pp_err(nm, "unterminated parameter list of macro '", m->name, "'"); return end; }
            if (np >= 63) { pp_err(nm, "too many macro parameters", 0, 0); return end; }
            if (pt_is(t, "...") && t->kind == PK_PUNCT) {
                pn[np] = "__VA_ARGS__"; pl[np] = 11; np++;
                m->variadic = 1;
                t = t->next;
            } else if (t->kind == PK_IDENT) {
                pn[np] = t->s; pl[np] = t->n; np++;
                t = t->next;
                if (t != end && pt_is(t, "...") && t->kind == PK_PUNCT) { m->variadic = 1; t = t->next; }
            } else { pp_err(t, "bad parameter in macro '", m->name, "'"); return end; }
            if (t != end && pt_is(t, ")")) { t = t->next; break; }
            if (m->variadic || t == end || !pt_is(t, ",")) { pp_err(nm, "bad parameter list of macro '", m->name, "'"); return end; }
            t = t->next;
        }
        m->nparams = np;
        m->pname = (const char **)heap_alloc((uint32_t)(np + 1) * (uint32_t)sizeof(char *));
        m->pnl = (uint32_t *)heap_alloc((uint32_t)(np + 1) * 4);
        for (int i = 0; i < np; i++) { m->pname[i] = pn[i]; m->pnl[i] = pl[i]; }
    }
    /* the body: the rest of the line */
    PTok *head = 0, *tail = 0;
    for (; t != end; t = t->next) {
        PTok *x = pt_copy(t);
        x->bol = 0;
        if (!head) { head = x; x->space = 0; } else tail->next = x;
        tail = x;
    }
    m->body = head;
    m->defined = 1;
    if (m->func) {
        for (PTok *b = head; b; b = b->next)
            if (pt_is(b, "#") && b->kind == PK_PUNCT && pp_param(m, b->next) < 0) {
                pp_err(b, "'#' is not followed by a macro parameter", 0, 0);
                break;
            }
    }
    if (head && pt_is(head, "##")) pp_err(head, "'##' cannot appear at either end of a macro expansion", 0, 0);
    if (tail && pt_is(tail, "##")) pp_err(tail, "'##' cannot appear at either end of a macro expansion", 0, 0);
    return end;
}

static void pp_define_text(const char *def)
{
    /* NAME[=VALUE] from the command line */
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    buf_puts(&b, "#define ", 8);
    const char *s = def;
    while (*s && *s != '=') buf_putc(&b, *s++);
    buf_putc(&b, ' ');
    if (*s == '=') { s++; while (*s) buf_putc(&b, *s++); }
    else buf_putc(&b, '1');
    buf_putc(&b, '\n');
    buf_z(&b);
    PTok *t = pp_tokenize(b.d, pp_file_add("<command line>"));
    PTok *end = pp_line_end(t->next->next);
    pp_def_macro(t->next->next, end);
}

static void pp_predef(const char *name, const char *val)
{
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    buf_puts(&b, name, p_slen(name));
    buf_putc(&b, '=');
    buf_puts(&b, val, p_slen(val));
    buf_z(&b);
    pp_define_text(b.d);
}
static void pp_builtin(const char *name, int kind)
{
    PMacro *m = pm_get(name, p_slen(name));
    m->builtin = kind;
    m->defined = 1;
}

/* find an include file: "x" next to the including file first, then each -I
 * dir, then each -isystem dir (like gcc), then the compiler's own include dirs,
 * then each -idirafter dir */
/* the search list: -I, -isystem, (C++) <include>/c++, the compiler's own, -idirafter; 0 past its end */
static const char *pp_search_dir(int i)
{
    if (i < pp_ninc) return pp_incdirs[i];
    i -= pp_ninc;
    if (i < pp_nsys) return pp_sysdirs[i];
    i -= pp_nsys;
    if (cc_cxx) { if (i == 0) return mkpath(cc_builtin_inc, "include/c++", 11); i--; }
    if (i == 0) return mkpath(cc_builtin_inc, "include", 7);
    if (i == 1) return cc_builtin_inc;
    i -= 2;
    return i < pp_nafter ? pp_afterdirs[i] : 0;
}
static char *pp_find_include(const char *f, uint32_t fl, int quoted, int from_file, char **path_out)
{
    char *path;
    char *body;
    const char *d;
    int i = 0;
    pp_inc_found = 0;
    if (pp_inc_next) i = pp_inc_dir[from_file];
    else if (quoted) {
        const char *dir = (from_file == 0) ? cc_src_inc : pp_dirname(pp_files[from_file]);
        path = pp_join(dir, f, fl);
        body = pp_readfile(path);
        if (body) { pp_inc_found = pp_inc_dir[from_file]; *path_out = path; return body; }
    }
    for (; (d = pp_search_dir(i)) != 0; i++) {
        path = pp_join(d, f, fl);
        body = pp_readfile(path);
        if (body) { pp_inc_found = i + 1; *path_out = path; return body; }
    }
    return 0;
}

/* the tokens of a file, ready to splice in front of `rest` */
static PTok *pp_splice_file(PTok *ft, PTok *rest)
{
    if (ft->kind == PK_EOF) return rest;
    PTok *t = ft;
    while (t->next->kind != PK_EOF) t = t->next;
    t->next = rest;
    return ft;
}

static PTok *pp_include(PTok *dir, PTok *t, PTok *end)
{
    const char *f = 0;
    uint32_t fl = 0;
    int quoted = 0;
    if (t != end && t->kind == PK_STR) {
        f = t->s + 1; fl = t->n - 2; quoted = 1;
    } else if (t != end && pt_is(t, "<")) {
        Buf b; b.d = 0; b.n = 0; b.cap = 0;
        PTok *q = t->next;
        int first = 1;
        while (q != end && !pt_is(q, ">")) {
            if (!first && q->space) buf_putc(&b, ' ');
            first = 0;
            buf_puts(&b, q->s, q->n);
            q = q->next;
        }
        if (q == end) { pp_err(dir, "missing '>' in #include", 0, 0); return end; }
        buf_z(&b);
        f = b.d; fl = b.n - 1;
    } else {
        /* #include MACRO */
        PTok *e = pp_expand_all(pp_copy_range(t, end, dir));
        if (e->kind == PK_STR) { f = e->s + 1; fl = e->n - 2; quoted = 1; }
        else if (pt_is(e, "<")) {
            Buf b; b.d = 0; b.n = 0; b.cap = 0;
            PTok *q = e->next;
            while (q->kind != PK_EOF && !pt_is(q, ">")) { if (q->space && b.n) buf_putc(&b, ' '); buf_puts(&b, q->s, q->n); q = q->next; }
            buf_z(&b);
            f = b.d; fl = b.n - 1;
        } else { pp_err(dir, "#include expects \"FILE\" or <FILE>", 0, 0); return end; }
    }
    if (++pp_depth_inc > 20000) { pp_err(dir, "#include nested too deeply", 0, 0); return end; }
    char *path = 0;
    char *body = pp_find_include(f, fl, quoted, dir->file, &path);
    if (!body) { pp_err(dir, "cannot open include file '", p_dupn(f, fl), "'"); return end; }
    for (int i = 0; i < pp_nonce; i++) if (p_streq(pp_once[i], path)) return end;
    int fidx = pp_file_add(path);
    pp_inc_dir[fidx] = pp_inc_found;
    PTok *ft = pp_tokenize(body, fidx);
    return pp_splice_file(ft, end);
}

/* #pragma pack: (N) () (push[, N]) (pop) as gcc, an identifier after
 * push / pop ignored.  The value goes into the output as a PK_PACK marker, which
 * pp_to_tokens turns into Token.pack of the tokens after it */
#define PP_MAXPACK 64
static int pp_pack, pp_npack, pp_packs[PP_MAXPACK];
static int pp_pack_num(PTok *q) { int v = 0; for (uint32_t i = 0; i < q->n && isdig(q->s[i]); i++) v = v * 10 + (q->s[i] - '0'); return v; }
static PTok *pp_pragma_pack(PTok *hash, PTok *a, PTok *end)
{
    PTok *q = a->next;
    if (q != end && pt_is(q, "(")) {
        q = q->next;
        if (q != end && pt_ident(q, "push")) {
            if (pp_npack < PP_MAXPACK) pp_packs[pp_npack++] = pp_pack;
            q = q->next;
            while (q != end && pt_is(q, ",")) {
                q = q->next;
                if (q != end && q->kind == PK_NUM) pp_pack = pp_pack_num(q);
                if (q != end) q = q->next;
            }
        } else if (q != end && pt_ident(q, "pop")) {
            if (pp_npack > 0) pp_pack = pp_packs[--pp_npack];
        } else if (q != end && q->kind == PK_NUM) pp_pack = pp_pack_num(q);
        else if (q != end && pt_is(q, ")")) pp_pack = 0;
    }
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    buf_puts(&b, "#pragma", 7);
    for (PTok *r = a; r != end; r = r->next) { if (r == a || r->space) buf_putc(&b, ' '); buf_puts(&b, r->s, r->n); }
    PTok *m = pt_new(PK_PACK, b.d, b.n, hash->file, hash->line);
    m->bol = 1;
    m->hs = (PHide *)0;
    m->space = pp_pack;
    m->next = end;
    return m;
}

/* carry out the directive at t ('#'); returns where to go on */
static PTok *pp_directive(PTok *t)
{
    PTok *hash = t;
    PTok *d = t->next;
    if (d->bol || d->kind == PK_EOF) return d;                 /* null directive */
    PTok *end = pp_line_end(d);
    PTok *a = d->next;
    if (d->kind != PK_IDENT) {
        if (d->kind == PK_NUM) return end;                     /* # 12 "file" line markers */
        if (cc_pp_asm) return end;                             /* an assembly comment */
        pp_err(d, "invalid preprocessing directive", 0, 0);
        return end;
    }
    if (pt_is(d, "define")) return pp_def_macro(a, end);
    if (pt_is(d, "undef")) {
        if (a == end || a->kind != PK_IDENT) { pp_err(d, "#undef needs a macro name", 0, 0); return end; }
        PMacro *m = pm_find(a->s, a->n);
        if (m) m->defined = 0;
        return end;
    }
    if (pt_is(d, "include")) return pp_include(hash, a, end);
    if (pt_is(d, "include_next")) {
        pp_inc_next = 1;
        PTok *r = pp_include(hash, a, end);
        pp_inc_next = 0;
        return r;
    }
    if (pt_is(d, "if") || pt_is(d, "ifdef") || pt_is(d, "ifndef")) {
        int v;
        if (pt_is(d, "if")) v = pp_if_value(hash, a, end);
        else {
            if (a == end || a->kind != PK_IDENT) { pp_err(d, "#", pt_str(d), " needs a macro name"); v = 0; }
            else v = pm_find(a->s, a->n) != 0;
            if (pt_is(d, "ifndef")) v = !v;
        }
        if (npc >= PP_MAXCOND) { pp_err(d, "conditionals nested too deeply", 0, 0); return end; }
        pc_ctx[npc] = 0; pc_incl[npc] = v; pc_tok[npc] = hash; npc++;
        if (!v) return pp_skip_group(end);
        return end;
    }
    if (pt_is(d, "elif")) {
        if (npc == 0 || pc_ctx[npc - 1] == 2) { pp_err(d, "#elif without #if", 0, 0); return end; }
        pc_ctx[npc - 1] = 1;
        if (!pc_incl[npc - 1] && pp_if_value(hash, a, end)) { pc_incl[npc - 1] = 1; return end; }
        return pp_skip_group(end);
    }
    if (pt_is(d, "else")) {
        if (npc == 0 || pc_ctx[npc - 1] == 2) { pp_err(d, "#else without #if", 0, 0); return end; }
        pc_ctx[npc - 1] = 2;
        if (pc_incl[npc - 1]) return pp_skip_group(end);
        pc_incl[npc - 1] = 1;
        return end;
    }
    if (pt_is(d, "endif")) {
        if (npc == 0) { pp_err(d, "#endif without #if", 0, 0); return end; }
        npc--;
        return end;
    }
    if (pt_is(d, "error")) {
        Buf b; b.d = 0; b.n = 0; b.cap = 0;
        for (PTok *q = a; q != end; q = q->next) { if (q != a && q->space) buf_putc(&b, ' '); buf_puts(&b, q->s, q->n); }
        buf_z(&b);
        pp_err(d, "#error ", b.d, 0);
        return end;
    }
    if (pt_is(d, "pragma")) {
        if (a != end && pt_ident(a, "once") && pp_nonce < PP_MAXONCE) pp_once[pp_nonce++] = pp_fname(hash->file);
        if (a != end && pt_ident(a, "pack") && !cc_pp_asm) return pp_pragma_pack(hash, a, end);
        return end;
    }
    if (pt_is(d, "line") && a != end && a->kind == PK_NUM && !cc_pp_asm) {
        /* #line N ["file"]: the next line is N (of file); bison output has them */
        int n = 0, nf = -1;
        for (uint32_t i = 0; i < a->n && isdig(a->s[i]); i++) n = n * 10 + (a->s[i] - '0');
        if (a->next != end && a->next->kind == PK_STR && a->next->s[0] == '"' && a->next->n >= 2)
            nf = pp_file_add(p_dupn(a->next->s + 1, a->next->n - 2));
        int f = hash->file, delta = n - (hash->line + 1);
        for (PTok *q = end; q->kind != PK_EOF; q = q->next)
            if (q->file == f) { q->line += delta; if (nf >= 0) q->file = nf; }
        return end;
    }
    if (pt_is(d, "warning") || pt_is(d, "line") || pt_is(d, "ident") || pt_is(d, "sccs")) return end;
    if (cc_pp_asm) return end;                                 /* an assembly comment */
    pp_err(d, "unsupported preprocessor directive '#", pt_str(d), "'");
    return end;
}

/* preprocess a token list into the output list */
static PTok *pp_run(PTok *t)
{
    PTok head;
    PTok *tail = &head;
    head.next = 0;
    while (t->kind != PK_EOF) {
        if (cc_nerrors > 20) break;
        if (t->bol && t->kind == PK_PUNCT && pt_is(t, "#") && !t->hs) { t = pp_directive(t); continue; }
        if (pp_expand(&t)) continue;
        tail->next = t;
        tail = t;
        t = t->next;
    }
    if (npc > 0) pp_err(pc_tok[npc - 1], "unterminated #if/#ifdef/#ifndef", 0, 0);
    tail->next = t;
    return head.next;
}

/* the whole translation unit: predefined macros, the command line, then src */
PTok *pp_unit(const char *src)
{
    pm_reset();
    npc = 0;
    pp_nonce = 0;
    pp_pack = 0; pp_npack = 0;
    pp_counter = 0;
    pp_depth_inc = 0;
    pp_nfiles = 0;
    int fmain = pp_file_add(cc_src_name);          /* index 0: the main file */
    pp_inc_dir[fmain] = 0;
    pp_inc_next = 0;
    pp_predef("__x86_64__", "1");
    pp_predef("__x86_64", "1");
    pp_predef("__amd64__", "1");
    pp_predef("__amd64", "1");
    pp_predef("__LP64__", "1");
    pp_predef("_LP64", "1");
    /* the target, as gcc for x86_64-linux (ports read them; the OS runs Linux programs) */
    pp_predef("__linux__", "1");
    pp_predef("__linux", "1");
    pp_predef("__gnu_linux__", "1");
    pp_predef("__unix__", "1");
    pp_predef("__unix", "1");
    pp_predef("__ELF__", "1");
    pp_predef("__STDC__", "1");
    if (cc_cxx) {
        /* the language level, and what of it the compiler has */
        static const char *const cxd[] = {
            "_GNU_SOURCE", "1", "__STDCPP_DEFAULT_NEW_ALIGNMENT__", "16", "__STDCPP_THREADS__", "1", "__WCHAR_TYPE__", "wchar_t",
            "__SIZE_TYPE__", "long unsigned int", "__PTRDIFF_TYPE__", "long int", "__WINT_TYPE__", "unsigned int",
            "__INTMAX_TYPE__", "long int", "__UINTMAX_TYPE__", "long unsigned int", "__INTPTR_TYPE__", "long int", "__UINTPTR_TYPE__", "long unsigned int",
            "__INT8_TYPE__", "signed char", "__INT16_TYPE__", "short int", "__INT32_TYPE__", "int", "__INT64_TYPE__", "long int",
            "__UINT8_TYPE__", "unsigned char", "__UINT16_TYPE__", "short unsigned int", "__UINT32_TYPE__", "unsigned int", "__UINT64_TYPE__", "long unsigned int",
            "__CHAR8_TYPE__", "unsigned char", "__CHAR16_TYPE__", "short unsigned int", "__CHAR32_TYPE__", "unsigned int", "__SIG_ATOMIC_TYPE__", "int",
            "__INT8_MAX__", "0x7f", "__INT16_MAX__", "0x7fff", "__INT32_MAX__", "0x7fffffff", "__INT64_MAX__", "0x7fffffffffffffffL",
            "__UINT8_MAX__", "0xff", "__UINT16_MAX__", "0xffff", "__UINT32_MAX__", "0xffffffffU", "__UINT64_MAX__", "0xffffffffffffffffUL",
            "__INTMAX_MAX__", "0x7fffffffffffffffL", "__UINTMAX_MAX__", "0xffffffffffffffffUL", "__PTRDIFF_MAX__", "0x7fffffffffffffffL",
            "__INTPTR_MAX__", "0x7fffffffffffffffL", "__UINTPTR_MAX__", "0xffffffffffffffffUL", "__WINT_MAX__", "0xffffffffU", "__WCHAR_MIN__", "(-2147483647 - 1)",
            "__SCHAR_WIDTH__", "8", "__SHRT_WIDTH__", "16", "__INT_WIDTH__", "32", "__LONG_WIDTH__", "64", "__LONG_LONG_WIDTH__", "64",
            "__SIZE_WIDTH__", "64", "__PTRDIFF_WIDTH__", "64", "__WCHAR_WIDTH__", "32", "__INTMAX_WIDTH__", "64", "__SIZEOF_WINT_T__", "4",
            "__BIGGEST_ALIGNMENT__", "16", "__STDC_UTF_16__", "1", "__STDC_UTF_32__", "1",
            "__GCC_ATOMIC_BOOL_LOCK_FREE", "2", "__GCC_ATOMIC_CHAR_LOCK_FREE", "2", "__GCC_ATOMIC_CHAR16_T_LOCK_FREE", "2",
            "__GCC_ATOMIC_CHAR32_T_LOCK_FREE", "2", "__GCC_ATOMIC_CHAR8_T_LOCK_FREE", "2", "__GCC_ATOMIC_WCHAR_T_LOCK_FREE", "2",
            "__GCC_ATOMIC_SHORT_LOCK_FREE", "2", "__GCC_ATOMIC_INT_LOCK_FREE", "2", "__GCC_ATOMIC_LONG_LOCK_FREE", "2",
            "__GCC_ATOMIC_LLONG_LOCK_FREE", "2", "__GCC_ATOMIC_POINTER_LOCK_FREE", "2",
            "__cpp_rvalue_reference", "200610L", "__cpp_nested_namespace_definitions", "201411L", "__cpp_constexpr_in_decltype", "201711L",
            "__SIZEOF_WCHAR_T__", "4", "__WCHAR_MAX__", "2147483647", "__GXX_ABI_VERSION", "1021",
            "__cpp_aggregate_bases", "201603L", "__cpp_aggregate_nsdmi", "201304L", "__cpp_alias_templates", "200704L",
            "__cpp_attributes", "200809L", "__cpp_binary_literals", "201304L", "__cpp_capture_star_this", "201603L",
            "__cpp_constexpr", "201603L", "__cpp_decltype", "200707L", "__cpp_decltype_auto", "201304L",
            "__cpp_delegating_constructors", "200604L", "__cpp_digit_separators", "201309L",
            "__cpp_enumerator_attributes", "201411L", "__cpp_guaranteed_copy_elision", "201606L", "__cpp_hex_float", "201603L",
            "__cpp_inheriting_constructors", "201511L", "__cpp_lambdas", "200907L", "__cpp_init_captures", "201304L", "__cpp_initializer_lists", "200806L", "__cpp_inline_variables", "201606L",
            "__cpp_namespace_attributes", "201411L", "__cpp_noexcept_function_type", "201510L", "__cpp_nsdmi", "200809L",
            "__cpp_range_based_for", "201603L", "__cpp_raw_strings", "200710L", "__cpp_ref_qualifiers", "200710L",
            "__cpp_return_type_deduction", "201304L", "__cpp_rvalue_references", "200610L", "__cpp_sized_deallocation", "201309L",
            "__cpp_static_assert", "201411L", "__cpp_structured_bindings", "201606L", "__cpp_threadsafe_static_init", "200806L",
            "__cpp_unicode_characters", "200704L", "__cpp_unicode_literals", "200710L", "__cpp_user_defined_literals", "200809L",
            "__cpp_variable_templates", "201304L", "__cpp_variadic_templates", "200704L", "__cpp_variadic_using", "201611L",
            "__cpp_aligned_new", "201606L", "__cpp_constexpr_dynamic_alloc", "201907L",
            0 };
        for (int i = 0; cxd[i]; i += 2) pp_predef(cxd[i], cxd[i + 1]);
        pp_predef("__cplusplus", cc_cxx >= 20 ? "202002L" : cc_cxx >= 17 ? "201703L" : cc_cxx >= 14 ? "201402L" : "201103L");
        if (!cc_cxx_noexc) { pp_predef("__cpp_exceptions", "199711L"); pp_predef("__EXCEPTIONS", "1"); }
        if (!cc_cxx_nortti) { pp_predef("__cpp_rtti", "199711L"); pp_predef("__GXX_RTTI", "1"); }
        if (cc_cxx >= 14) pp_predef("__cpp_generic_lambdas", cc_cxx >= 20 ? "201707L" : "201304L");
        if (cc_cxx >= 17) {
            pp_predef("__cpp_deduction_guides", "201703L");
            pp_predef("__cpp_fold_expressions", "201603L");
            pp_predef("__cpp_if_constexpr", "201606L");
            pp_predef("__cpp_nontype_template_args", cc_cxx >= 20 ? "201911L" : "201411L");
            pp_predef("__cpp_nontype_template_parameter_auto", "201606L");
            pp_predef("__cpp_template_auto", "201606L");
            pp_predef("__cpp_template_template_args", "201611L");
        }
        if (cc_cxx >= 20) {
            pp_predef("__cpp_concepts", "202002L");
            pp_predef("__cpp_char8_t", "201811L");
            pp_predef("__cpp_designated_initializers", "201707L");
            pp_predef("__cpp_using_enum", "201907L");
            pp_predef("__cpp_consteval", "201811L");
            pp_predef("__cpp_constinit", "201907L");
            pp_predef("__cpp_impl_three_way_comparison", "201907L");
            pp_predef("__cpp_concepts", "201907L");
            pp_predef("__cpp_aggregate_paren_init", "201902L");
            pp_predef("__cpp_conditional_explicit", "201806L");
        }
    } else
    pp_predef("__STDC_VERSION__", "201112L");
    pp_predef("__STDC_HOSTED__", (cc_cxx || cc_hosted) ? "1" : "0");
    pp_predef("__DEVIOS_CC__", "1");
    pp_predef("__CHAR_BIT__", "8");
    pp_predef("__SIZEOF_SHORT__", "2");
    pp_predef("__SIZEOF_INT__", "4");
    pp_predef("__SIZEOF_LONG__", "8");
    pp_predef("__SIZEOF_LONG_LONG__", "8");
    pp_predef("__SIZEOF_POINTER__", "8");
    pp_predef("__SIZEOF_SIZE_T__", "8");
    pp_predef("__SIZEOF_PTRDIFF_T__", "8");
    pp_predef("__SIZEOF_INT128__", "16");
    pp_predef("__ORDER_LITTLE_ENDIAN__", "1234");
    pp_predef("__ORDER_BIG_ENDIAN__", "4321");
    pp_predef("__BYTE_ORDER__", "__ORDER_LITTLE_ENDIAN__");
    pp_predef("__ATOMIC_RELAXED", "0");
    pp_predef("__ATOMIC_CONSUME", "1");
    pp_predef("__ATOMIC_ACQUIRE", "2");
    pp_predef("__ATOMIC_RELEASE", "3");
    pp_predef("__ATOMIC_ACQ_REL", "4");
    pp_predef("__ATOMIC_SEQ_CST", "5");
    pp_predef("__INT_MAX__", "0x7fffffff");
    pp_predef("__LONG_MAX__", "0x7fffffffffffffffL");
    pp_predef("__LONG_LONG_MAX__", "0x7fffffffffffffffLL");
    pp_predef("__SCHAR_MAX__", "0x7f");
    pp_predef("__SHRT_MAX__", "0x7fff");
    pp_predef("__SIZE_MAX__", "0xffffffffffffffffUL");
    /* floating point: gcc -m64's values (SSE, FLT_EVAL_METHOD 0) */
    {
        static const char *const fpd[] = {
            "__FLT_EVAL_METHOD__", "0", "__FLT_EVAL_METHOD_TS_18661_3__", "0", "__FLT_RADIX__", "2",
            "__SIZEOF_FLOAT__", "4", "__SIZEOF_DOUBLE__", "8",
            "__FLT_MANT_DIG__", "24", "__FLT_DIG__", "6", "__FLT_MIN_EXP__", "(-125)",
            "__FLT_MIN_10_EXP__", "(-37)", "__FLT_MAX_EXP__", "128", "__FLT_MAX_10_EXP__", "38",
            "__FLT_DECIMAL_DIG__", "9",
            "__FLT_MAX__", "3.40282346638528859811704183484516925e+38F",
            "__FLT_NORM_MAX__", "3.40282346638528859811704183484516925e+38F",
            "__FLT_MIN__", "1.17549435082228750796873653722224568e-38F",
            "__FLT_EPSILON__", "1.19209289550781250000000000000000000e-7F",
            "__FLT_DENORM_MIN__", "1.40129846432481707092372958328991613e-45F",
            "__FLT_HAS_DENORM__", "1", "__FLT_HAS_INFINITY__", "1", "__FLT_HAS_QUIET_NAN__", "1",
            "__FLT_IS_IEC_60559__", "1",
            "__DBL_MANT_DIG__", "53", "__DBL_DIG__", "15", "__DBL_MIN_EXP__", "(-1021)",
            "__DBL_MIN_10_EXP__", "(-307)", "__DBL_MAX_EXP__", "1024", "__DBL_MAX_10_EXP__", "308",
            "__DBL_DECIMAL_DIG__", "17",
            "__DBL_MAX__", "((double)1.79769313486231570814527423731704357e+308)",
            "__DBL_NORM_MAX__", "((double)1.79769313486231570814527423731704357e+308)",
            "__DBL_MIN__", "((double)2.22507385850720138309023271733240406e-308)",
            "__DBL_EPSILON__", "((double)2.22044604925031308084726333618164062e-16)",
            "__DBL_DENORM_MIN__", "((double)4.94065645841246544176568792868221372e-324)",
            "__DBL_HAS_DENORM__", "1", "__DBL_HAS_INFINITY__", "1", "__DBL_HAS_QUIET_NAN__", "1",
            "__DBL_IS_IEC_60559__", "1", "__GCC_IEC_559", "2",
            0 };
        /* -mlong-double-64: long double is IEEE double (as gcc -mlong-double-64) */
        static const char *const ldd[] = {
            "__SIZEOF_LONG_DOUBLE__", "8", "__DECIMAL_DIG__", "17",
            "__LDBL_MANT_DIG__", "53", "__LDBL_DIG__", "15", "__LDBL_MIN_EXP__", "(-1021)",
            "__LDBL_MIN_10_EXP__", "(-307)", "__LDBL_MAX_EXP__", "1024", "__LDBL_MAX_10_EXP__", "308",
            "__LDBL_DECIMAL_DIG__", "17",
            "__LDBL_MAX__", "1.79769313486231570814527423731704357e+308L",
            "__LDBL_NORM_MAX__", "1.79769313486231570814527423731704357e+308L",
            "__LDBL_MIN__", "2.22507385850720138309023271733240406e-308L",
            "__LDBL_EPSILON__", "2.22044604925031308084726333618164062e-16L",
            "__LDBL_DENORM_MIN__", "4.94065645841246544176568792868221372e-324L",
            "__LDBL_HAS_DENORM__", "1", "__LDBL_HAS_INFINITY__", "1", "__LDBL_HAS_QUIET_NAN__", "1",
            "__LDBL_IS_IEC_60559__", "1",
            0 };
        for (int i = 0; fpd[i]; i += 2) pp_predef(fpd[i], fpd[i + 1]);
        if (cc_ldbl64) for (int i = 0; ldd[i]; i += 2) pp_predef(ldd[i], ldd[i + 1]);
    }
    pp_builtin("__FILE__", PB_FILE);
    pp_builtin("__LINE__", PB_LINE);
    pp_builtin("__DATE__", PB_DATE);
    pp_builtin("__TIME__", PB_TIME);
    pp_builtin("__COUNTER__", PB_COUNTER);
    pp_builtin("_Pragma", PB_PRAGMA);
    pp_builtin("__has_include", PB_HAS);
    pp_builtin("__has_include_next", PB_HAS);
    pp_builtin("__has_attribute", PB_HAS);
    pp_builtin("__has_builtin", PB_HAS);
    pp_builtin("__has_feature", PB_HAS);
    pp_builtin("__has_extension", PB_HAS);
    pp_builtin("__has_c_attribute", PB_HAS);
    pp_builtin("__BASE_FILE__", PB_BASE_FILE);
    /* -D / -U in command-line order; -include files come before the source */
    PTok *pre = 0, *pretail = 0;
    for (int i = 0; i < pp_nopt; i++) {
        if (pp_optkind[i] == 'D') pp_define_text(pp_opttext[i]);
        else if (pp_optkind[i] == 'U') {
            PMacro *m = pm_find(pp_opttext[i], p_slen(pp_opttext[i]));
            if (m) m->defined = 0;
        } else if (pp_optkind[i] == 'i') {
            const char *f = pp_opttext[i];
            char *path = 0;
            char *body = pp_find_include(f, p_slen(f), 1, 0, &path);
            if (!body) { cc_error(cc_src_name, 0, "cannot open -include file '", f, "'"); continue; }
            PTok *ft = pp_tokenize(body, pp_file_add(path));
            if (ft->kind == PK_EOF) continue;
            PTok *last = ft;
            while (last->next->kind != PK_EOF) last = last->next;
            if (pretail) pretail->next = ft; else pre = ft;
            pretail = last;
        }
    }
    PTok *mt = pp_tokenize(src, 0);
    if (pretail) { pretail->next = mt; mt = pre; }
    return pp_run(mt);
}
