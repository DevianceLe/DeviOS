/* pp.c -- the preprocessor, a C11 preprocessor proper: the command line's options, macros,
 * text into pp-tokens, files, macro expansion; pp_dir.c has the directives and a whole unit.
 *
 * Translation phases 1-4 on preprocessing tokens:
 *   - pp_tokenize() splits a file into pp-tokens (line splices removed and
 *     the lost newlines added back at the end of the logical line, so every
 *     later line keeps its number; comments become whitespace).  Each token
 *     knows whether it starts a line (bol) and has whitespace before it.
 *   - pp_run() walks the token list: directives (a '#' that starts a line)
 *     are carried out, other tokens are macro-expanded and appended to the
 *     output list.
 *   - Macro expansion follows C99 6.10.3 with Prosser's hideset algorithm:
 *     object-like and function-like macros, variadic macros (__VA_ARGS__,
 *     named GNU `args...`, GNU `, ## __VA_ARGS__`), '#' stringizing, '##'
 *     pasting with placemarkers, arguments fully expanded before
 *     substitution (except next to # and ##), and rescanning.
 *   - #if / #elif evaluate the full C integer constant expression grammar in
 *     intmax_t / uintmax_t arithmetic, with defined.
 *   - The output tokens become the parser's Token[] (pp_to_tokens), or text
 *     for `cc -E` (cc_preprocess).
 * Written in the plain C subset compiler accepts (no
 * function-like macros, designated initializers, compound literals, struct
 * values, 64-bit division), because the compiler must build itself. */
#include "lex.h"

/* ------------------------------------------------------------------ */
/* source files seen (for the line markers) */
const char *pp_files[MAXFILES];
int pp_nfiles;

/* build "dir/file" on the heap; file is a length-limited slice (not NUL-terminated) */
char *mkpath(const char *dir, const char *file, uint32_t fl)
{
    uint32_t dl = p_slen(dir);
    char *p = (char *)heap_alloc(dl + fl + 2);
    uint32_t i = 0;
    for (uint32_t k = 0; k < dl; k++) p[i++] = dir[k];
    p[i++] = '/';
    for (uint32_t k = 0; k < fl; k++) p[i++] = file[k];
    p[i] = 0;
    return p;
}

/* the command line (-D, -U, -include, -I) in order, set before lex() */
int pp_optkind[PP_MAXOPT];
const char *pp_opttext[PP_MAXOPT];
int pp_nopt;
const char *pp_incdirs[PP_MAXINC];
int pp_ninc;
const char *pp_afterdirs[PP_MAXINC];     /* -idirafter: after the compiler's own headers */
int pp_nafter;
const char *pp_sysdirs[PP_MAXINC];       /* -isystem: after every -I dir */
int pp_nsys;

const char *cc_date = "Jan  1 1970";
const char *cc_time = "00:00:00";

void cc_pp_option(int kind, const char *text)
{
    if (kind == 'I') {
        if (pp_ninc < PP_MAXINC) pp_incdirs[pp_ninc++] = text;
        return;
    }
    if (kind == 'A') {
        if (pp_nafter < PP_MAXINC) pp_afterdirs[pp_nafter++] = text;
        return;
    }
    if (kind == 'S') {
        if (pp_nsys < PP_MAXINC) pp_sysdirs[pp_nsys++] = text;
        return;
    }
    if (pp_nopt < PP_MAXOPT) { pp_optkind[pp_nopt] = kind; pp_opttext[pp_nopt] = text; pp_nopt++; }
}
void cc_pp_reset_options(void) { pp_nopt = 0; pp_ninc = 0; pp_nafter = 0; pp_nsys = 0; }

/* ------------------------------------------------------------------ */
/* macro table: a hash of PMacro chains */
#define PM_HASH 1024
static PMacro *pm_tab[PM_HASH];

static uint32_t pm_hash(const char *s, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) { h ^= (uint32_t)(unsigned char)s[i]; h *= 16777619u; }
    return h & (PM_HASH - 1);
}
static PMacro *pm_lookup(const char *s, uint32_t n)
{
    for (PMacro *m = pm_tab[pm_hash(s, n)]; m; m = m->hnext)
        if (m->nl == n && p_eqn(m->name, s, n)) return m;
    return 0;
}
PMacro *pm_find(const char *s, uint32_t n)
{
    PMacro *m = pm_lookup(s, n);
    return (m && m->defined) ? m : 0;
}
PMacro *pm_get(const char *s, uint32_t n)
{
    PMacro *m = pm_lookup(s, n);
    if (m) return m;
    m = (PMacro *)heap_alloc(sizeof(PMacro));
    m->name = p_dupn(s, n); m->nl = n;
    m->func = 0; m->nparams = 0; m->variadic = 0; m->pname = 0; m->pnl = 0;
    m->body = 0; m->builtin = 0; m->defined = 0;
    uint32_t h = pm_hash(s, n);
    m->hnext = pm_tab[h];
    pm_tab[h] = m;
    return m;
}
void pm_reset(void)
{
    for (int i = 0; i < PM_HASH; i++) pm_tab[i] = 0;
}

/* ------------------------------------------------------------------ */
/* hidesets */
static int hs_has(PHide *h, PMacro *m)
{
    for (; h; h = h->next) if (h->m == m) return 1;
    return 0;
}
static PHide *hs_add(PHide *h, PMacro *m)
{
    if (hs_has(h, m)) return h;
    PHide *n = (PHide *)heap_alloc(sizeof(PHide));
    n->m = m; n->next = h;
    return n;
}
static PHide *hs_union(PHide *a, PHide *b)
{
    for (; b; b = b->next) a = hs_add(a, b->m);
    return a;
}
static PHide *hs_isect(PHide *a, PHide *b)
{
    PHide *r = 0;
    for (; a; a = a->next) if (hs_has(b, a->m)) r = hs_add(r, a->m);
    return r;
}

/* ------------------------------------------------------------------ */
/* tokens */
PTok *pt_new(int kind, const char *s, uint32_t n, int file, int line)
{
    PTok *t = (PTok *)heap_alloc(sizeof(PTok));
    t->kind = kind; t->s = s; t->n = n;
    t->bol = 0; t->space = 0; t->file = file; t->line = line;
    t->hs = 0; t->next = 0;
    return t;
}
PTok *pt_copy(PTok *o)
{
    PTok *t = (PTok *)heap_alloc(sizeof(PTok));
    *t = *o;
    t->next = 0;
    return t;
}
PTok *pt_eof(int file, int line)
{
    PTok *t = pt_new(PK_EOF, "", 0, file, line);
    t->bol = 1;
    return t;
}
int pt_is(PTok *t, const char *p)
{
    uint32_t n = p_slen(p);
    return t && (t->kind == PK_PUNCT || t->kind == PK_IDENT) && t->n == n && p_eqn(t->s, p, n);
}
int pt_ident(PTok *t, const char *p)
{
    return t && t->kind == PK_IDENT && pt_is(t, p);
}
char *pt_str(PTok *t) { return p_dupn(t->s, t->n); }

const char *pp_fname(int f) { return (f >= 0 && f < pp_nfiles) ? pp_files[f] : cc_src_name; }
void pp_err(PTok *t, const char *a, const char *b, const char *c)
{
    cc_error(t ? pp_fname(t->file) : cc_src_name, t ? t->line : 0, a, b, c);
}

/* the punctuators, longest first */
static const char *const pp_puncts[] = {
    "<<=", ">>=", "...", "->", "++", "--", "&&", "||", "<<", ">>", "<=", ">=", "==", "!=",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "##",
    "(", ")", "[", "]", "{", "}", ";", ",", ":", "?", ".", "&", "|", "^", "*", "+", "-", "~",
    "!", "/", "%", "<", ">", "=", "#",
};
#define PP_NPUNCT ((int)(sizeof pp_puncts / sizeof pp_puncts[0]))

static uint32_t cxx_rawstr(const char *s);

/* remove line splices; the newlines they held are added back after the end of
 * the logical line, so the lines after it keep their numbers */
static char *pp_unsplice(const char *src)
{
    uint32_t n = p_slen(src);
    char *d = (char *)heap_alloc(n + 1);
    uint32_t i = 0, j = 0;
    int pending = 0;
    int q = 0;                          /* in C++: ' " in a literal, / * in a comment */
    while (i < n) {
        if (cc_cxx) {
            char c = src[i];
            if (q == '/' && c == '\n') q = 0;
            else if (q == '*') { if (c == '*' && src[i + 1] == '/') { d[j++] = src[i++]; d[j++] = src[i++]; q = 0; continue; } }
            else if ((q == '"' || q == '\'') && (c == q || c == '\n')) q = 0;
            else if ((q == '"' || q == '\'') && c == '\\' && src[i + 1] != '\n' && src[i + 1] != '\r' && src[i + 1]) {
                d[j++] = src[i++]; d[j++] = src[i++];
                continue;
            } else if (!q) {
                if (c == '/' && src[i + 1] == '/') q = '/';
                else if (c == '/' && src[i + 1] == '*') { d[j++] = src[i++]; d[j++] = src[i++]; q = '*'; continue; }
                else if (c == '"' && i > 0 && src[i - 1] == 'R') {
                    /* a raw string: R, uR, u8R, UR or LR not inside a longer name */
                    uint32_t k = i - 1;
                    if (k >= 2 && src[k - 1] == '8' && src[k - 2] == 'u') k -= 2;
                    else if (k >= 1 && (src[k - 1] == 'u' || src[k - 1] == 'U' || src[k - 1] == 'L')) k--;
                    uint32_t l = (k == 0 || !isidch(src[k - 1])) ? cxx_rawstr(src + i) : 0;
                    if (l) { while (l--) d[j++] = src[i++]; continue; }
                    q = '"';
                } else if (c == '"') q = '"';
                else if (c == '\'' && !(i > 0 && isidch(src[i - 1]) && isidch(src[i + 1]) && src[i + 2] != '\'')) q = '\'';
            }
        }
        if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') { i += 2; pending++; continue; }
        if (src[i] == '\\' && i + 2 < n && src[i + 1] == '\r' && src[i + 2] == '\n') { i += 3; pending++; continue; }
        if (src[i] == '\n') {
            d[j++] = '\n';
            i++;
            /* the buffer has room: every pending newline came from a 2-byte splice */
            while (pending) { d[j++] = '\n'; pending--; }
            continue;
        }
        d[j++] = src[i++];
    }
    while (pending) { d[j++] = '\n'; pending--; }
    d[j] = 0;
    return d;
}

/* ------------------------------------------------------------------ */
/* C++ (cc_cxx): raw strings, the punctuators :: .* ->* <=>, the
 * alternative tokens, user-defined suffixes, digit separators */

/* the length of a raw string's "delim( ... )delim" at s (its opening quote), 0 = none */
static uint32_t cxx_rawstr(const char *s)
{
    uint32_t dl = 0, i;
    if (s[0] != '"') return 0;
    while (s[1 + dl] && s[1 + dl] != '(') {
        char c = s[1 + dl];
        if (dl >= 16 || c == ' ' || c == ')' || c == '\\' || c == '"' || c == '\n' || c == '\t') return 0;
        dl++;
    }
    if (!s[1 + dl]) return 0;
    for (i = dl + 2; s[i]; i++) {
        uint32_t k = 0;
        if (s[i] != ')') continue;
        while (k < dl && s[i + 1 + k] == s[1 + k]) k++;
        if (k == dl && s[i + 1 + dl] == '"') return i + dl + 2;
    }
    return 0;
}

/* the length of the punctuator at p (0 = none) */
static uint32_t cxx_punct(const char *p)
{
    char c = p[0], d = p[1], e = d ? p[2] : 0;
    switch (c) {
    case '(': case ')': case '[': case ']': case '{': case '}': case ';': case ',': case '?': case '~':
        return 1;
    case ':': return d == ':' ? 2 : 1;
    case '.': return d == '.' && e == '.' ? 3 : d == '*' ? 2 : 1;
    case '-': return d == '>' ? (e == '*' ? 3 : 2) : (d == '-' || d == '=') ? 2 : 1;
    case '+': return (d == '+' || d == '=') ? 2 : 1;
    case '&': return (d == '&' || d == '=') ? 2 : 1;
    case '|': return (d == '|' || d == '=') ? 2 : 1;
    case '<': return d == '<' ? (e == '=' ? 3 : 2) : d == '=' ? (e == '>' ? 3 : 2) : 1;
    case '>': return d == '>' ? (e == '=' ? 3 : 2) : d == '=' ? 2 : 1;
    case '*': case '/': case '%': case '^': case '=': case '!':
        return d == '=' ? 2 : 1;
    case '#': return d == '#' ? 2 : 1;
    default: return 0;
    }
}

/* and, or, not ... are other spellings of operators */
static const char *cxx_alt_token(const char *s, uint32_t n)
{
    static const char *const alt[] = {
        "and", "&&", "or", "||", "not", "!", "xor", "^", "bitand", "&", "bitor", "|", "compl", "~",
        "and_eq", "&=", "or_eq", "|=", "xor_eq", "^=", "not_eq", "!=", 0 };
    char c = s[0];
    if (n < 2 || n > 6 || (c != 'a' && c != 'o' && c != 'n' && c != 'x' && c != 'b' && c != 'c')) return 0;
    for (int i = 0; alt[i]; i += 2) if (p_slen(alt[i]) == n && p_eqn(alt[i], s, n)) return alt[i + 1];
    return 0;
}

/* the end of a literal's user-defined suffix at p, p if there is none.  A name that
 * does not start with '_' is a suffix only when the library has it ("abc"s, 5ms):
 * "%"PRId64 stays two tokens, as g++ takes it with a warning. */
const char *cxx_suffix(const char *p)
{
    static const char *const lib[] = { "s", "sv", "h", "min", "ms", "us", "ns", "d", "y", "i", "if", "il", 0 };
    const char *q = p;
    if (!isidst(*p)) return p;
    while (isidch(*q)) q++;
    if (*p == '_') return q;
    for (int i = 0; lib[i]; i++) if (p_slen(lib[i]) == (uint32_t)(q - p) && p_eqn(lib[i], p, (uint32_t)(q - p))) return q;
    return p;
}

/* split a whole text into pp-tokens; the list ends with a PK_EOF token.
 * An unterminated literal becomes a PK_OTHER token (an error only if it is
 * ever used: skipped #if branches may hold any text). */
PTok *pp_tokenize(const char *text, int fidx)
{
    const char *p = pp_unsplice(text);
    PTok head;
    PTok *tail = &head;
    head.next = 0;
    int line = 1, bol = 1, space = 0;
    while (*p) {
        char c = *p;
        if (c == '\n') { p++; line++; bol = 1; space = 0; continue; }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') { p++; space = 1; continue; }
        if (c == '/' && p[1] == '/') { while (*p && *p != '\n') p++; space = 1; continue; }
        if (c == '/' && p[1] == '*') {
            int l0 = line;
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) { if (*p == '\n') line++; p++; }
            if (!*p) { cc_error(pp_fname(fidx), l0, "unterminated comment", 0, 0); break; }
            p += 2;
            space = 1;
            continue;
        }
        const char *st = p;
        int kind;
        if (isidst(c) || (c == '$' && !cc_pp_asm)) {
            /* preprocessing assembly, '$' is not part of a name ($CONST) */
            while (isidch(*p) || (*p == '$' && !cc_pp_asm)) p++;
            kind = PK_IDENT;
            /* L"..." u"..." U"..." u8"..." L'x' u'x' U'x': one literal */
            uint32_t idn = (uint32_t)(p - st);
            if (!cc_pp_asm && (*p == '"' || (*p == '\'' && idn == 1)) &&
                ((idn == 1 && (c == 'L' || c == 'u' || c == 'U')) || (idn == 2 && c == 'u' && st[1] == '8'))) {
                char q = *p++;
                while (*p && *p != q && *p != '\n') { if (*p == '\\' && p[1] && p[1] != '\n') p++; p++; }
                if (*p == q) { p++; kind = (q == '"') ? PK_STR : PK_CHAR; }
                else kind = PK_OTHER;
                if (cc_cxx && kind != PK_OTHER) p = cxx_suffix(p);
            } else if (cc_cxx) {
                /* R"x(...)x" with an encoding prefix; u8'c'; and, or, not, ... */
                uint32_t rl = 0;
                if (*p == '"' && p[-1] == 'R' && (idn == 1 || (idn == 2 && (c == 'L' || c == 'u' || c == 'U')) || (idn == 3 && c == 'u' && st[1] == '8')))
                    rl = cxx_rawstr(p);
                if (rl) {
                    const char *e = p + rl;
                    for (; p < e; p++) if (*p == '\n') line++;
                    kind = PK_STR;
                    p = cxx_suffix(p);
                } else if (*p == '\'' && idn == 2 && c == 'u' && st[1] == '8') {
                    p++;
                    while (*p && *p != '\'' && *p != '\n') { if (*p == '\\' && p[1] && p[1] != '\n') p++; p++; }
                    if (*p == '\'') { p++; kind = PK_CHAR; p = cxx_suffix(p); } else kind = PK_OTHER;
                } else {
                    const char *alt = cxx_alt_token(st, idn);
                    if (alt) {
                        PTok *at = pt_new(PK_PUNCT, alt, p_slen(alt), fidx, line);
                        at->bol = bol; at->space = space;
                        bol = 0; space = 0;
                        tail->next = at;
                        tail = at;
                        continue;
                    }
                }
            }
        } else if (isdig(c) || (c == '.' && isdig(p[1]))) {
            for (;;) {
                char d = *p;
                if (cc_cxx && d == '\'' && isidch(p[1])) { p += 2; continue; }        /* 1'000 */
                if ((d == 'e' || d == 'E' || d == 'p' || d == 'P') && (p[1] == '+' || p[1] == '-')) { p += 2; continue; }
                if (isidch(d) || d == '.') { p++; continue; }
                break;
            }
            kind = PK_NUM;
        } else if (c == '"' || c == '\'') {
            p++;
            while (*p && *p != c && *p != '\n') { if (*p == '\\' && p[1] && p[1] != '\n') p++; p++; }
            if (*p == c) { p++; kind = (c == '"') ? PK_STR : PK_CHAR; if (cc_cxx) p = cxx_suffix(p); }
            else kind = PK_OTHER;
        } else if (cc_cxx) {
            uint32_t l = cxx_punct(p);
            kind = l ? PK_PUNCT : PK_OTHER;
            p += l ? l : 1;
        } else {
            kind = PK_OTHER;
            for (int i = 0; i < PP_NPUNCT; i++) {
                uint32_t l = p_slen(pp_puncts[i]);
                if (p_eqn(pp_puncts[i], p, l)) { p += l; kind = PK_PUNCT; break; }
            }
            if (kind == PK_OTHER) p++;
        }
        PTok *t = pt_new(kind, st, (uint32_t)(p - st), fidx, line);
        t->bol = bol; t->space = space;
        bol = 0; space = 0;
        tail->next = t;
        tail = t;
    }
    tail->next = pt_eof(fidx, line);
    return head.next;
}

/* ------------------------------------------------------------------ */
/* files */
void (*pp_trace)(const char *path, int found);

char *pp_readfile(const char *path)
{
    uint32_t cap = 128 * 1024;
    for (;;) {
        char *buf = (char *)heap_alloc(cap + 1);
        uint32_t len = cap;
        if (syscall_read_file(path, buf, &len) != 0) { if (pp_trace) pp_trace(path, 0); return 0; }
        if (len < cap) { buf[len] = 0; if (pp_trace) pp_trace(path, 1); return buf; }
        cap *= 4;
        if (cap > 256u * 1024 * 1024) return 0;
    }
}
char *pp_dirname(const char *path)
{
    uint32_t n = p_slen(path), k = n;
    while (k > 0 && path[k - 1] != '/') k--;
    if (k == 0) return p_dupn(".", 1);
    if (k == 1) return p_dupn("/", 1);
    return p_dupn(path, k - 1);
}
char *pp_join(const char *dir, const char *f, uint32_t fl)
{
    if (fl && f[0] == '/') return p_dupn(f, fl);
    return mkpath(dir, f, fl);
}
int pp_file_add(const char *name)
{
    if (pp_nfiles >= MAXFILES) return MAXFILES - 1;
    pp_files[pp_nfiles] = name;
    return pp_nfiles++;
}
const char *pp_once[PP_MAXONCE];
int pp_nonce;

/* ------------------------------------------------------------------ */
/* macro expansion */
int pp_counter;
int pp_depth_inc;           /* #includes done (a runaway include loop stops) */
int pp_in_if;            /* expanding an #if / #elif line */

/* a copy of t..end (exclusive) ending with a fresh EOF token */
PTok *pp_copy_range(PTok *t, PTok *end, PTok *where)
{
    PTok head;
    PTok *tail = &head;
    head.next = 0;
    for (; t && t != end && t->kind != PK_EOF; t = t->next) { tail->next = pt_copy(t); tail = tail->next; }
    tail->next = pt_eof(where ? where->file : 0, where ? where->line : 0);
    return head.next;
}
static PTok *pp_copy_list(PTok *t, PTok *where)
{
    return pp_copy_range(t, 0, where);
}

/* fully macro-expand an EOF-terminated list (no directives) */
PTok *pp_expand_all(PTok *t)
{
    PTok head;
    PTok *tail = &head;
    head.next = 0;
    while (t->kind != PK_EOF) {
        if (pp_expand(&t)) continue;
        tail->next = t;
        tail = t;
        t = t->next;
    }
    tail->next = t;
    return head.next;
}

/* "#arg": the spelling of the argument's tokens as a string literal */
static PTok *pp_stringize(PTok *arg, PTok *where)
{
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    buf_putc(&b, '"');
    int first = 1;
    for (PTok *t = arg; t->kind != PK_EOF; t = t->next) {
        if (!first && t->space) buf_putc(&b, ' ');
        first = 0;
        for (uint32_t i = 0; i < t->n; i++) {
            char c = t->s[i];
            /* \ is escaped inside string and character literals only (gcc) */
            int lit = t->kind == PK_STR || t->kind == PK_CHAR || (t->kind == PK_OTHER && (t->s[0] == '"' || t->s[0] == '\''));
            if ((lit && (c == '"' || c == '\\')) || (t->kind == PK_OTHER && c == '"')) buf_putc(&b, '\\');
            buf_putc(&b, c);
        }
    }
    buf_putc(&b, '"');
    PTok *s = pt_new(PK_STR, b.d, b.n, where->file, where->line);
    s->space = where->space;
    return s;
}

/* a ## b: their spellings joined must make exactly one token */
static PTok *pp_paste(PTok *a, PTok *b)
{
    uint32_t n = a->n + b->n;
    char *s = (char *)heap_alloc(n + 1);
    for (uint32_t i = 0; i < a->n; i++) s[i] = a->s[i];
    for (uint32_t i = 0; i < b->n; i++) s[a->n + i] = b->s[i];
    s[n] = 0;
    PTok *t = pp_tokenize(s, a->file);
    if (t->kind == PK_EOF || t->next->kind != PK_EOF) {
        pp_err(a, "pasting \"", pt_str(a), "\" does not give a valid preprocessing token");
        return pt_copy(a);
    }
    t->file = a->file; t->line = a->line;
    t->space = a->space; t->bol = 0;
    t->hs = a->hs;
    t->next = 0;
    return t;
}

int pp_param(PMacro *m, PTok *t)
{
    if (!t || t->kind != PK_IDENT) return -1;
    for (int i = 0; i < m->nparams; i++)
        if (m->pnl[i] == t->n && p_eqn(m->pname[i], t->s, t->n)) return i;
    return -1;
}

/* substitute the arguments into a function-like macro's body */
static PTok *pp_subst(PMacro *m, PTok **raw, PTok *where)
{
    PTok head;
    PTok *tail = &head;
    head.next = 0;
    PTok *expd[64];
    for (int i = 0; i < m->nparams && i < 64; i++) expd[i] = 0;
    int pm = 0;          /* the left operand of a coming ## is a placemarker */
    PTok *t = m->body;
    while (t) {
        /* __VA_OPT__ ( content ): the content, substituted, when the variable
         * argument has tokens; nothing otherwise */
        if (m->variadic && t->kind == PK_IDENT && t->n == 10 && p_eqn(t->s, "__VA_OPT__", 10) &&
            t->next && pt_is(t->next, "(")) {
            PTok *c = t->next->next, *close = c;
            int depth = 1;
            for (; close; close = close->next) {
                if (pt_is(close, "(")) depth++;
                else if (pt_is(close, ")") && --depth == 0) break;
            }
            if (!close) { pp_err(where, "unterminated __VA_OPT__", 0, 0); break; }
            /* the variable argument's tokens after expansion: F(EMPTY) has none */
            int vi = m->nparams - 1;
            if (vi < 64 && !expd[vi]) expd[vi] = pp_expand_all(pp_copy_list(raw[vi], where));
            PTok *vx = vi < 64 ? expd[vi] : pp_expand_all(pp_copy_list(raw[vi], where));
            if (vx->kind != PK_EOF) {
                PMacro sub;
                PTok ch;
                PTok *ct = &ch;
                ch.next = 0;
                for (PTok *q = c; q != close; q = q->next) { ct->next = pt_copy(q); ct = ct->next; }
                ct->next = 0;
                sub.name = m->name; sub.nl = m->nl; sub.func = 1; sub.nparams = m->nparams;
                sub.variadic = m->variadic; sub.pname = m->pname; sub.pnl = m->pnl; sub.body = ch.next;
                sub.builtin = 0; sub.defined = 1; sub.hnext = 0;
                for (PTok *x = pp_subst(&sub, raw, where); x; x = x->next) { tail->next = x; tail = x; }
                pm = 0;
            } else {
                pm = 1;
            }
            t = close->next;
            continue;
        }
        int pi = pp_param(m, t->next);
        /* # param */
        if (pt_is(t, "#") && t->kind == PK_PUNCT && pi >= 0) {
            PTok *s = pp_stringize(raw[pi], t);
            tail->next = s; tail = s;
            pm = 0;
            t = t->next->next;
            continue;
        }
        /* GNU: , ## __VA_ARGS__ drops the comma when the variable argument is omitted
         * (f(a), not f(a,)), or is empty and the only parameter (gcc's rules) */
        if (pt_is(t, ",") && t->next && pt_is(t->next, "##") && m->variadic &&
            pp_param(m, t->next->next) == m->nparams - 1) {
            PTok *va = raw[m->nparams - 1];
            if (va->kind != PK_EOF || (va->bol != 2 && m->nparams > 1)) {
                PTok *c = pt_copy(t);
                tail->next = c; tail = c;
                for (PTok *a = va; a->kind != PK_EOF; a = a->next) { PTok *x = pt_copy(a); tail->next = x; tail = x; }
            }
            pm = 0;
            t = t->next->next->next;
            continue;
        }
        /* ## operand */
        if (pt_is(t, "##") && t->kind == PK_PUNCT) {
            PTok *r = t->next;
            if (!r) { pp_err(where, "'##' cannot appear at the end of a macro expansion", 0, 0); break; }
            int ri = pp_param(m, r);
            PTok *rt;
            if (ri >= 0) rt = raw[ri];
            else { rt = pt_copy(r); rt->next = pt_eof(r->file, r->line); }
            if (rt->kind != PK_EOF) {
                PTok *rest = rt->next;
                if (pm || tail == &head) {
                    PTok *x = pt_copy(rt);
                    tail->next = x; tail = x;
                } else {
                    /* replace the last emitted token by the pasted one */
                    PTok *p = &head;
                    while (p->next != tail) p = p->next;
                    PTok *x = pp_paste(tail, rt);
                    p->next = x; tail = x;
                }
                for (; rest->kind != PK_EOF; rest = rest->next) { PTok *x = pt_copy(rest); tail->next = x; tail = x; }
                pm = 0;
            }
            t = r->next;
            continue;
        }
        int ti = pp_param(m, t);
        if (ti >= 0) {
            if (t->next && pt_is(t->next, "##")) {
                /* an operand of ##: the argument as written */
                PTok *a = raw[ti];
                pm = (a->kind == PK_EOF);
                int first = 1;
                for (; a->kind != PK_EOF; a = a->next) {
                    PTok *x = pt_copy(a);
                    if (first) x->space = t->space;
                    first = 0;
                    tail->next = x; tail = x;
                }
            } else {
                if (ti < 64 && !expd[ti]) expd[ti] = pp_expand_all(pp_copy_list(raw[ti], where));
                PTok *a = (ti < 64) ? expd[ti] : pp_expand_all(pp_copy_list(raw[ti], where));
                int first = 1;
                for (; a->kind != PK_EOF; a = a->next) {
                    PTok *x = pt_copy(a);
                    if (first) x->space = t->space;
                    first = 0;
                    tail->next = x; tail = x;
                }
                pm = 0;
            }
            t = t->next;
            continue;
        }
        PTok *x = pt_copy(t);
        tail->next = x; tail = x;
        pm = 0;
        t = t->next;
    }
    tail->next = 0;
    return head.next;
}

char *pp_quote(const char *s)
{
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    buf_putc(&b, '"');
    for (; *s; s++) { if (*s == '"' || *s == '\\') buf_putc(&b, '\\'); buf_putc(&b, *s); }
    buf_putc(&b, '"');
    buf_z(&b);
    return b.d;
}
static char *pp_numstr(int v)
{
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    if (v < 0) { buf_putc(&b, '-'); v = -v; }
    buf_num(&b, (uint32_t)v);
    buf_z(&b);
    return b.d;
}

/* if *rest starts a macro invocation, replace it by the expansion and return 1 */
int pp_expand(PTok **rest)
{
    PTok *tok = *rest;
    if (tok->kind != PK_IDENT) return 0;
    PMacro *m = pm_find(tok->s, tok->n);
    if (!m || hs_has(tok->hs, m)) return 0;
    if (m->builtin == PB_PRAGMA) {
        /* _Pragma ( "string" ): like a #pragma line, which is ignored (once aside) */
        PTok *l = tok->next, *str = l ? l->next : 0, *r = str ? str->next : 0;
        if (!l || !pt_is(l, "(") || !str || str->kind != PK_STR || !r || !pt_is(r, ")")) {
            pp_err(tok, "_Pragma takes a parenthesized string literal", 0, 0);
            *rest = tok->next;
            return 1;
        }
        if (str->n == 6 && p_eqn(str->s, "\"once\"", 6) && pp_nonce < PP_MAXONCE) pp_once[pp_nonce++] = pp_fname(tok->file);
        *rest = r->next;
        return 1;
    }
    if (m->builtin == PB_HAS) {
        if (pp_in_if) return 0;                  /* evaluated after the #if line is expanded */
        pp_err(tok, "'", pt_str(tok), "' may only appear in #if and #elif");
        *rest = tok->next;
        return 1;
    }
    if (m->builtin) {
        const char *s = "";
        int kind = PK_STR;
        if (m->builtin == PB_FILE) s = pp_quote(pp_fname(tok->file));
        else if (m->builtin == PB_BASE_FILE) s = pp_quote(cc_src_name);
        else if (m->builtin == PB_LINE) { s = pp_numstr(tok->line); kind = PK_NUM; }
        else if (m->builtin == PB_COUNTER) { s = pp_numstr(pp_counter++); kind = PK_NUM; }
        else if (m->builtin == PB_DATE) s = pp_quote(cc_date);
        else if (m->builtin == PB_TIME) s = pp_quote(cc_time);
        PTok *t = pt_new(kind, s, p_slen(s), tok->file, tok->line);
        t->bol = tok->bol; t->space = tok->space;
        t->next = tok->next;
        *rest = t;
        return 1;
    }
    if (!m->func) {
        /* the body copied, with ## pasting (# is no operator here) */
        PHide *hs = hs_add(tok->hs, m);
        PTok *body = pp_subst(m, 0, tok);
        PTok *tail = 0;
        for (PTok *b = body; b; b = b->next) {
            b->hs = hs_union(b->hs, hs);
            b->file = tok->file; b->line = tok->line;
            tail = b;
        }
        if (body) {
            body->bol = tok->bol;
            body->space = tok->space;
            tail->next = tok->next;
            *rest = body;
        } else {
            *rest = tok->next;
            if (!(*rest)->bol && tok->space) (*rest)->space = 1;
        }
        return 1;
    }
    /* function-like: only with an argument list */
    PTok *lp = tok->next;
    if (!(lp->kind == PK_PUNCT && pt_is(lp, "("))) return 0;
    PTok *raw[64];
    int nargs = 0, depth = 0;
    PTok *t = lp->next, *start = t;
    for (;;) {
        if (t->kind == PK_EOF) { pp_err(tok, "unterminated argument list invoking macro '", m->name, "'"); *rest = t; return 1; }
        if (t->kind == PK_PUNCT && (pt_is(t, "(") || pt_is(t, "[") || pt_is(t, "{"))) {
            if (pt_is(t, "(")) depth++;
        } else if (t->kind == PK_PUNCT && pt_is(t, ")")) {
            if (depth == 0) break;
            depth--;
        } else if (t->kind == PK_PUNCT && pt_is(t, ",") && depth == 0 &&
                   !(m->variadic && nargs == m->nparams - 1)) {
            if (nargs >= 63) { pp_err(tok, "too many arguments to macro '", m->name, "'"); *rest = t; return 1; }
            raw[nargs++] = pp_copy_range(start, t, t);
            start = t->next;
        }
        t = t->next;
    }
    PTok *rp = t;
    raw[nargs++] = pp_copy_range(start, rp, rp);
    if (m->nparams == 0 && nargs == 1 && raw[0]->kind == PK_EOF) nargs = 0;
    if (m->variadic && nargs == m->nparams - 1) {
        raw[nargs] = pt_eof(rp->file, rp->line);
        raw[nargs++]->bol = 2;                    /* the variable argument is omitted */
    }
    if (nargs != m->nparams) {
        pp_err(tok, nargs < m->nparams ? "too few arguments to macro '" : "too many arguments to macro '", m->name, "'");
        *rest = rp->next;
        return 1;
    }
    for (int i = 0; i < nargs; i++)
        for (PTok *a = raw[i]; a; a = a->next) { a->file = tok->file; a->line = tok->line; }
    PHide *hs = hs_add(hs_isect(tok->hs, rp->hs), m);
    PTok *body = pp_subst(m, raw, tok);
    PTok *tail = 0;
    for (PTok *b = body; b; b = b->next) {
        b->hs = hs_union(b->hs, hs);
        b->file = tok->file; b->line = tok->line;
        tail = b;
    }
    if (body) {
        body->bol = tok->bol;
        body->space = tok->space;
        tail->next = rp->next;
        *rest = body;
    } else {
        *rest = rp->next;
        if (!(*rest)->bol && tok->space) (*rest)->space = 1;
    }
    return 1;
}
