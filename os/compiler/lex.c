/* lex.c -- the lexer: pp-tokens (pp.c, pp_dir.c) into the parser's tokens, C's and C++'s.
 *
 * lex(src, &out, &count): pp_unit() preprocesses the source and everything it
 * includes into one list of pp-tokens (comments and line splices removed first,
 * macros rescanned with hidesets, nothing substituted inside literals; every
 * token knows its file and line), and pp_to_tokens() makes the parser's Token[]
 * of it: keywords, literal values, operators, ending with TOK_EOF.
 * cc_preprocess() writes the pp-tokens out as text instead (cc -E).
 *
 * This file also holds the options and the error buffer (cc.h part 5).
 *
 * This file is freestanding: no libc.  It uses heap_alloc for all allocation
 * and syscall_read_file to pull in #include'd files, so the same source builds
 * both for the OS (runtime.c) and for the PC (host_runtime.c). */
#include "lex.h"

int cc_cxx;                     /* C++: the standard's year, 0 = C (cc.h section 8) */
int cc_cxx_noexc, cc_cxx_nortti;

const char *cc_builtin_inc = "compiler";
const char *cc_src_inc     = ".";
const char *cc_src_name    = "<input>";
/* preprocessing assembly (`cc -c x.S`): '$' is no name character and
 * '#' lines that are no directive are comments */
int cc_pp_asm;
int cc_ldbl64;
int cc_hosted;
int cc_no_sse;
char        cc_errmsg[CC_ERRMSG_MAX];
int         cc_nerrors;

/* ------------------------------------------------------------------ */
/* diagnostics: "<file>:<line>: error: <message>\n" lines in cc_errmsg (gcc's form) */
static uint32_t err_len;

static void err_put(const char *s)
{
    while (s && *s && err_len + 1 < CC_ERRMSG_MAX) cc_errmsg[err_len++] = *s++;
    cc_errmsg[err_len] = 0;
}
static void err_num(int v)
{
    char d[12];
    int k = 0;
    uint32_t u = (uint32_t)v;
    if (v < 0) { err_put("-"); u = 0u - u; }
    do { d[k++] = (char)('0' + u % 10); u /= 10; } while (u && k < 11);
    char r[12];
    int j = 0;
    while (k) r[j++] = d[--k];
    r[j] = 0;
    err_put(r);
}

void cc_error(const char *file, int line, const char *a, const char *b, const char *c)
{
    cc_nerrors++;
    if (cc_nerrors > (cc_cxx ? 1 : 20)) return;            /* the first errors are the useful ones; C++: the first one */
    uint32_t start = err_len;
    err_put(file ? file : cc_src_name);
    err_put(":");
    err_num(line);
    err_put(": error: ");
    err_put(a);
    err_put(b);
    err_put(c);
    err_put("\n");
    /* drop a line that is already in the log, so each problem is reported once */
    uint32_t n = err_len - start;
    for (uint32_t i = 0; i + n <= start; ) {
        if (p_eqn(cc_errmsg + i, cc_errmsg + start, n)) { err_len = start; cc_errmsg[err_len] = 0; return; }
        while (i < start && cc_errmsg[i] != '\n') i++;
        i++;
    }
}

static void err_reset(void)
{
    cc_nerrors = 0;
    err_len = 0;
    cc_errmsg[0] = 0;
}

/* ------------------------------------------------------------------ */
/* growable byte buffer */

void buf_grow(Buf *b)
{
    uint32_t nc = b->cap ? b->cap * 2 : 512;
    char *nd = (char *)heap_alloc(nc);
    for (uint32_t i = 0; i < b->n; i++) nd[i] = b->d[i];
    b->d = nd; b->cap = nc;
}
void buf_puts(Buf *b, const char *s, uint32_t n)
{ for (uint32_t i = 0; i < n; i++) buf_putc(b, s[i]); }
void buf_z(Buf *b) { buf_putc(b, 0); }
void buf_num(Buf *b, uint32_t v)
{
    char d[12];
    int k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 11);
    while (k) buf_putc(b, d[--k]);
}

/* ------------------------------------------------------------------ */
/* keyword + operator tables */
static const struct { const char *name; TokenKind kind; } keywords[] = {
    {"void",TOK_VOID},{"char",TOK_CHAR},{"int",TOK_INT},
    {"signed",TOK_SIGNED},{"unsigned",TOK_UNSIGNED},{"short",TOK_SHORT},{"long",TOK_LONG},
    {"static",TOK_STATIC},{"inline",TOK_INLINE},{"const",TOK_CONST},{"volatile",TOK_VOLATILE},
    {"struct",TOK_STRUCT},{"union",TOK_UNION},{"typedef",TOK_TYPEDEF},{"enum",TOK_ENUM},
    {"if",TOK_IF},{"else",TOK_ELSE},{"for",TOK_FOR},{"while",TOK_WHILE},{"do",TOK_DO},
    {"switch",TOK_SWITCH},{"case",TOK_CASE},{"default",TOK_DEFAULT},
    {"break",TOK_BREAK},{"continue",TOK_CONTINUE},{"return",TOK_RETURN},{"goto",TOK_GOTO},
    {"sizeof",TOK_SIZEOF},{"extern",TOK_EXTERN},
    {"__attribute__",TOK_ATTRIBUTE},{"__asm__",TOK_ASM},{"asm",TOK_ASM},
};
#define NKW ((int)(sizeof keywords / sizeof keywords[0]))

/* gcc's alternate keyword spellings */
static const struct { const char *name; TokenKind kind; } keywords64[] = {
    {"__volatile__",TOK_VOLATILE},{"__volatile",TOK_VOLATILE},
    {"__inline__",TOK_INLINE},{"__inline",TOK_INLINE},
    {"__const",TOK_CONST},{"__const__",TOK_CONST},
    {"__signed__",TOK_SIGNED},{"__signed",TOK_SIGNED},
    {"__asm",TOK_ASM},{"__attribute",TOK_ATTRIBUTE},
};
#define NKW64 ((int)(sizeof keywords64 / sizeof keywords64[0]))

/* two-/three-char operators first so longest-match wins */
static const struct { const char *text; TokenKind kind; } ops[] = {
    {"<<=",TOK_SHLASSIGN},{">>=",TOK_SHRASSIGN},
    {"->",TOK_ARROW},{"++",TOK_INC},{"--",TOK_DEC},{"&&",TOK_LAND},{"||",TOK_LOR},
    {"<<",TOK_SHL},{">>",TOK_SHR},{"<=",TOK_LE},{">=",TOK_GE},{"==",TOK_EQ},{"!=",TOK_NE},
    {"+=",TOK_PLUSASSIGN},{"-=",TOK_MINUSASSIGN},{"*=",TOK_STARASSIGN},{"/=",TOK_SLASHASSIGN},
    {"%=",TOK_PCTASSIGN},{"&=",TOK_AMPASSIGN},{"|=",TOK_ORASSIGN},{"^=",TOK_XORASSIGN},
    {"(",TOK_LPAR},{")",TOK_RPAR},{"{",TOK_LBRACE},{"}",TOK_RBRACE},
    {"[",TOK_LBRACK},{"]",TOK_RBRACK},
    {";",TOK_SEMI},{",",TOK_COMMA},{":",TOK_COLON},{"?",TOK_QUESTION},{".",TOK_DOT},
    {"&",TOK_AMP},{"|",TOK_OR},{"^",TOK_XOR},{"*",TOK_STAR},{"+",TOK_PLUS},{"-",TOK_MINUS},{"~",TOK_TILDE},{"!",TOK_BANG},
    {"/",TOK_SLASH},{"%",TOK_PCT},{"<",TOK_LT},{">",TOK_GT},{"=",TOK_ASSIGN},
};
#define NOPS ((int)(sizeof ops / sizeof ops[0]))

/* ------------------------------------------------------------------ */
/* lexer: scan the cleaned buffer into a growable Token[] array */
typedef struct { Token *d; int n, cap; } TokBuf;
static void tok_push(TokBuf *tb, Token *t)
{
    if (tb->n >= tb->cap) {
        int nc = tb->cap ? tb->cap * 2 : 256;
        Token *nd = (Token *)heap_alloc((uint32_t)nc * sizeof(Token));
        for (int i = 0; i < tb->n; i++) nd[i] = tb->d[i];
        tb->d = nd; tb->cap = nc;
    }
    tb->d[tb->n++] = *t;
}

static void tok_clear(Token *t)
{
    t->kind = TOK_EOF; t->text = 0; t->ival = 0; t->sval = 0; t->slen = 0; t->line = 1;
    t->ival64 = 0; t->lflags = 0; t->file = 0; t->pack = 0; t->udl = 0; t->raw = 0;
}

int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* one C escape sequence's value, not yet cut to a unit; *sp points just past the backslash */
static uint32_t escape_val(const char **sp)
{
    const char *s = *sp;
    char e = *s++;
    uint32_t v;
    if (e >= '0' && e <= '7') {
        v = (uint32_t)(e - '0');
        for (int k = 0; k < 2 && *s >= '0' && *s <= '7'; k++) v = v * 8 + (uint32_t)(*s++ - '0');
    } else if (e == 'x') {
        v = 0;
        while (hexval(*s) >= 0) v = v * 16 + (uint32_t)hexval(*s++);
    } else {
        v = (e=='n')?10:(e=='t')?9:(e=='r')?13:(e=='a')?7:(e=='b')?8:(e=='f')?12:
            (e=='v')?11:(uint32_t)(unsigned char)e;
    }
    *sp = s;
    return v;
}

/* one C escape sequence (x86-64 rules); *sp points just past the backslash */
uint32_t escape64(const char **sp) { return escape_val(sp) & 0xFF; }

/* string and character literals with an encoding prefix (L u U u8) */

/* the prefix of a literal token's spelling: its CC_ENC_*, 0 for none; *plen = its length */
int lit_prefix(const char *s, uint32_t *plen)
{
    *plen = 0;
    if (s[0] == '"' || s[0] == '\'') return 0;
    *plen = 1;
    if (s[0] == 'L') return CC_ENC_W;
    if (s[0] == 'U') return CC_ENC_32;
    if (s[1] == '8') { *plen = 2; return CC_ENC_8; }
    return CC_ENC_16;
}

static uint32_t lit_esz(int enc) { return (enc == CC_ENC_W || enc == CC_ENC_32) ? 4 : enc == CC_ENC_16 ? 2 : 1; }

/* one UTF-8 sequence of the source as a code point (a stray byte stands for itself) */
static uint32_t utf8_next(const char **sp)
{
    const unsigned char *s = (const unsigned char *)*sp;
    uint32_t c = s[0], v;
    int n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
    v = n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
    for (int i = 1; i <= n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *sp = (const char *)s + 1; return c; }
        v = (v << 6) | (uint32_t)(s[i] & 0x3F);
    }
    if (!n) v = c;
    *sp = (const char *)s + n + 1;
    return v;
}

static void put_unit(Buf *b, uint32_t v, uint32_t esz)
{
    for (uint32_t i = 0; i < esz; i++) { buf_putc(b, (char)(v & 0xFF)); v >>= 8; }
}

/* the character (code point) c in encoding enc: UTF-8, UTF-16 or itself */
static void put_char(Buf *b, uint32_t c, int enc)
{
    uint32_t esz = lit_esz(enc);
    if (esz == 4) { put_unit(b, c, 4); return; }
    if (esz == 2) {
        if (c >= 0x10000 && c <= 0x10FFFF) {
            c -= 0x10000;
            put_unit(b, 0xD800 + (c >> 10), 2);
            put_unit(b, 0xDC00 + (c & 0x3FF), 2);
        } else put_unit(b, c, 2);
        return;
    }
    if (c < 0x80) { buf_putc(b, (char)c); return; }
    if (c < 0x800) buf_putc(b, (char)(0xC0 | (c >> 6)));
    else {
        if (c < 0x10000) buf_putc(b, (char)(0xE0 | (c >> 12)));
        else { buf_putc(b, (char)(0xF0 | (c >> 18))); buf_putc(b, (char)(0x80 | ((c >> 12) & 0x3F))); }
        buf_putc(b, (char)(0x80 | ((c >> 6) & 0x3F)));
    }
    buf_putc(b, (char)(0x80 | (c & 0x3F)));
}

/* a literal's body (q .. qe, between the quotes) appended to b as units of encoding enc:
 * \x and octal escapes are one unit, \u / \U and the source's characters are encoded */
static void lit_body(Buf *b, const char *q, const char *qe, int enc)
{
    uint32_t esz = lit_esz(enc);
    while (q < qe) {
        if (*q == '\\') {
            q++;
            if (*q == 'u' || *q == 'U') {
                int nd = *q == 'u' ? 4 : 8, k;
                const char *h = q + 1;
                uint32_t c = 0;
                for (k = 0; k < nd && hexval(*h) >= 0; k++) c = c * 16 + (uint32_t)hexval(*h++);
                if (k == nd) { put_char(b, c, enc); q = h; continue; }
            }
            uint32_t v = escape_val(&q);
            put_unit(b, esz == 4 ? v : esz == 2 ? (v & 0xFFFF) : (v & 0xFF), esz);
        } else if (esz == 1) buf_putc(b, *q++);
        else put_char(b, utf8_next(&q), enc);
    }
}

/* unit i of a decoded literal (esz-byte little-endian units) */
static uint32_t lit_unit(Buf *b, uint32_t esz, uint32_t i)
{
    uint32_t v = 0;
    for (uint32_t k = esz; k > 0; k--) v = (v << 8) | (unsigned char)b->d[i * esz + k - 1];
    return v;
}

/* a prefixed character constant L'x' u'x' U'x': its value (wchar_t is a signed int,
 * char16_t and char32_t unsigned) and number of units */
long long lit_charval(const char *s, uint32_t n, int enc, uint32_t *nunits)
{
    uint32_t pl, esz = lit_esz(enc);
    lit_prefix(s, &pl);
    Buf cb; cb.d = 0; cb.n = 0; cb.cap = 0;
    lit_body(&cb, s + pl + 1, s + n - 1, enc);
    *nunits = cb.n / esz;
    uint32_t v = cb.n ? lit_unit(&cb, esz, 0) : 0;
    if (enc == CC_ENC_W) return (long long)(int32_t)v;
    return (long long)v;
}

/* integer literal, x86-64 rules: value, suffix flags, errors */
static const char *lex_int64(const char *s, Token *t, const char *file, int line)
{
    unsigned long long v = 0;
    int flags = 0;
    const char *st = s;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (hexval(*s) < 0) cc_error(file, line, "malformed hex literal", 0, 0);
        while (hexval(*s) >= 0) { v = v * 16 + (unsigned long long)hexval(*s); s++; }
        flags |= CC_LIT_NONDEC;
    } else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B') && (s[2] == '0' || s[2] == '1')) {
        s += 2;                                   /* 0b101: C23 / GNU binary literal */
        while (*s == '0' || *s == '1') { v = v * 2 + (unsigned long long)(*s - '0'); s++; }
        flags |= CC_LIT_NONDEC;
    } else if (s[0] == '0') {
        while (*s >= '0' && *s <= '7') { v = v * 8 + (unsigned long long)(*s - '0'); s++; }
        flags |= CC_LIT_NONDEC;
    } else {
        while (isdig(*s)) { v = v * 10 + (unsigned long long)(*s - '0'); s++; }
    }
    if (*s == '.' || *s == 'e' || *s == 'E' || isdig(*s)) {
        cc_error(file, line, "floating-point literals are not supported", 0, 0);
        while (isidch(*s) || *s == '.') s++;
    }
    for (;;) {
        if ((*s == 'u' || *s == 'U') && !(flags & CC_LIT_U)) { flags |= CC_LIT_U; s++; continue; }
        if ((*s == 'l' || *s == 'L') && !(flags & (CC_LIT_L | CC_LIT_LL))) {
            if (s[1] == s[0]) { flags |= CC_LIT_LL; s += 2; } else { flags |= CC_LIT_L; s++; }
            continue;
        }
        break;
    }
    if (isidch(*s)) {
        while (isidch(*s)) s++;
        cc_error(file, line, "invalid integer literal '", p_dupn(st, (uint32_t)(s - st)), "'");
    }
    t->kind = TOK_INTLIT;
    t->ival64 = v;
    t->ival = (uint32_t)v;
    t->lflags = flags;
    return s;
}

/* `cc -E`: the preprocessed text, with # line markers */
char *cc_preprocess(const char *src, uint32_t *len)
{
    err_reset();
    PTok *t = pp_unit(src);
    Buf b; b.d = 0; b.n = 0; b.cap = 0;
    int file = -1, line = 0;
    for (; t->kind != PK_EOF; t = t->next) {
        if (t->file != file || t->line < line || t->line > line + 8) {
            if (b.n && b.d[b.n - 1] != '\n') buf_putc(&b, '\n');
            buf_puts(&b, "# ", 2);
            buf_num(&b, (uint32_t)t->line);
            buf_putc(&b, ' ');
            const char *q = pp_quote(pp_fname(t->file));
            buf_puts(&b, q, p_slen(q));
            buf_putc(&b, '\n');
            file = t->file; line = t->line;
        } else if (t->line > line) {
            while (line < t->line) { buf_putc(&b, '\n'); line++; }
        } else if (t->space && t->kind != PK_PACK) buf_putc(&b, ' ');
        if (t->kind == PK_PACK && b.n && b.d[b.n - 1] != '\n') { buf_putc(&b, '\n'); line++; }
        buf_puts(&b, t->s, t->n);
    }
    buf_putc(&b, '\n');
    *len = b.n;
    buf_z(&b);
    return b.d;
}

/* a pp-number that is a floating constant: a '.', or an exponent
 * (e / E in a decimal one, p / P in a hex one) */
static int pp_is_float(const char *s, uint32_t n)
{
    int hex = n > 1 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    for (uint32_t i = hex ? 2 : 0; i < n; i++) {
        if (s[i] == '.') return 1;
        if (!hex && (s[i] == 'e' || s[i] == 'E')) return 1;
        if (hex && (s[i] == 'p' || s[i] == 'P')) return 1;
    }
    return 0;
}

/* the tokens that C++ has in another form: names are atoms (one
 * address for one spelling, with the keyword's kind; cxx_base.c), operators, and
 * literals with a user-defined suffix, digit separators or a raw string body.
 * 1: *t is the token (2: the first half of >>), 0: C's rules apply to it, -1: no token.  *pp moves to the
 * last pp-token used. */
static int cxx_token(PTok **pp, Token *t, const char *file, int line)
{
    PTok *pt = *pp;
    uint32_t n = pt->n;
    if (pt->kind == PK_IDENT) {
        int kw;
        t->text = cx_atom(pt->s, n, &kw);
        t->slen = n;
        t->kind = kw ? (TokenKind)kw : TOK_IDENT;
        return 1;
    }
    if (pt->kind == PK_PUNCT) {
        int kw;
        if (n == 2 && pt->s[0] == '>' && pt->s[1] == '>') {
            /* >> closes two template argument lists, or is an operator: two tokens, the first says so */
            t->text = cx_atom(pt->s, 1, &kw);
            t->slen = 1;
            t->kind = (TokenKind)kw;
            t->lflags = 1;
            return 2;
        }
        t->text = cx_atom(pt->s, n, &kw);
        t->slen = n;
        if (!kw) { cc_error(file, line, "stray '", p_dupn(pt->s, n), "' in program"); return -1; }
        t->kind = (TokenKind)kw;
        return 1;
    }
    if (pt->kind == PK_NUM) {
        /* the digits without separators, and the suffix */
        char *d = (char *)heap_alloc(n + 1);
        uint32_t k = 0, i;
        int hex = n > 1 && pt->s[0] == '0' && (pt->s[1] == 'x' || pt->s[1] == 'X');
        for (i = 0; i < n; i++) if (pt->s[i] != '\'') d[k++] = pt->s[i];
        d[k] = 0;
        i = (hex || (k > 1 && d[0] == '0' && (d[1] == 'b' || d[1] == 'B'))) ? 2 : 0;
        while (i < k) {
            if (isdig(d[i]) || d[i] == '.' || (hex && hexval(d[i]) >= 0)) { i++; continue; }
            if ((hex ? (d[i] == 'p' || d[i] == 'P') : (d[i] == 'e' || d[i] == 'E')) &&
                (isdig(d[i + 1]) || ((d[i + 1] == '+' || d[i + 1] == '-') && isdig(d[i + 2])))) { i += 2; continue; }
            break;
        }
        const char *sfx = d + i, *e = cxx_suffix(sfx);
        if (e != sfx && !*e) {
            int kw;
            t->udl = cx_atom(sfx, p_slen(sfx), &kw);
            t->raw = p_dupn(d, i);
            d[i] = 0;
            k = i;
        }
        if (pp_is_float(d, k)) {
            int fl = 0;
            if (k > 1 && !t->udl && (d[k - 1] == 'f' || d[k - 1] == 'F')) { fl = CC_LIT_F; k--; }
            else if (k > 1 && !t->udl && (d[k - 1] == 'l' || d[k - 1] == 'L')) { fl = CC_LIT_L; k--; }
            t->kind = TOK_FLTLIT; t->text = p_dupn(d, k); t->slen = k; t->lflags = fl;
        } else {
            const char *r = lex_int64(d, t, file, line);
            if (*r && !cc_nerrors) cc_error(file, line, "invalid integer literal '", p_dupn(pt->s, n), "'");
        }
        return 1;
    }
    if (pt->kind == PK_CHAR) {
        const char *q = pt->s + n;
        uint32_t pl, nu;
        while (q > pt->s && q[-1] != '\'') q--;
        if (q < pt->s + n) { int kw; t->udl = cx_atom(q, (uint32_t)(pt->s + n - q), &kw); }
        n = (uint32_t)(q - pt->s);
        int enc = pt->s[0] == '\'' ? 0 : lit_prefix(pt->s, &pl);
        long long v;
        if (enc && enc != CC_ENC_8) v = lit_charval(pt->s, n, enc, &nu);
        else {
            Buf cb; cb.d = 0; cb.n = 0; cb.cap = 0;
            uint32_t p0 = enc ? 2 : 0;
            lit_body(&cb, pt->s + p0 + 1, pt->s + n - 1, enc);
            nu = cb.n;
            v = nu ? (long long)(signed char)cb.d[0] : 0;
            if (enc) v &= 0xFF;
            else if (nu > 1 && nu <= 4) {                  /* 'ab': an int, as g++ builds it */
                v = 0;
                for (uint32_t i = 0; i < nu; i++) v = (v << 8) | (unsigned char)cb.d[i];
                v = (long long)(int)v;
                t->lflags = CC_ENC_MULTI;
                nu = 1;
            }
        }
        if (!nu) cc_error(file, line, "empty character constant", 0, 0);
        else if (nu > 1) cc_error(file, line, "character constant too long for its type", 0, 0);
        t->kind = TOK_CHARLIT; t->ival64 = (unsigned long long)v; t->ival = (uint32_t)v;
        if (enc) t->lflags = enc;
        return 1;
    }
    if (pt->kind == PK_STR) {
        /* adjacent literals are one; a prefix or a suffix on one of them is for all */
        Buf sb; sb.d = 0; sb.n = 0; sb.cap = 0;
        int enc = 0;
        PTok *e;
        for (e = pt; e->kind == PK_STR; e = e->next) {
            int en = 0;
            const char *s = e->s;
            if (s[0] == 'u' && s[1] == '8') en = CC_ENC_8;
            else if (s[0] == 'L') en = CC_ENC_W;
            else if (s[0] == 'u') en = CC_ENC_16;
            else if (s[0] == 'U') en = CC_ENC_32;
            if (en && enc && en != enc) cc_error(file, line, "concatenation of string literals with different encodings", 0, 0);
            if (en) enc = en;
        }
        for (;;) {
            const char *s = pt->s, *q = pt->s + pt->n;
            int raw = 0;
            while (*s != '"') { if (*s == 'R') raw = 1; s++; }
            while (q[-1] != '"') q--;
            if (q < pt->s + pt->n) {
                int kw;
                const char *u = cx_atom(q, (uint32_t)(pt->s + pt->n - q), &kw);
                if (t->udl && t->udl != u) cc_error(file, line, "string literals with different suffixes", 0, 0);
                t->udl = u;
            }
            if (raw) {
                uint32_t dl = 0;
                while (s[1 + dl] != '(') dl++;
                const char *b = s + dl + 2, *be = q - dl - 2;
                uint32_t esz = lit_esz(enc);
                while (b < be) { if (esz == 1) buf_putc(&sb, *b++); else put_char(&sb, utf8_next(&b), enc); }
            } else lit_body(&sb, s + 1, q - 1, enc);
            if (pt->next == e) break;
            pt = pt->next;
        }
        buf_z(&sb);
        t->kind = TOK_STRLIT; t->sval = sb.d; t->slen = sb.n - 1;
        t->lflags = enc;
        *pp = pt;
        return 1;
    }
    return 0;
}

/* the x86-64 front end's tokens: the preprocessed pp-tokens converted to the
 * parser's Token[] (keywords, literal values, operators) */
static int pp_to_tokens(PTok *pt, Token **out, int *count)
{
    TokBuf tb; tb.d = 0; tb.n = 0; tb.cap = 0;
    const char *file = cc_src_name;
    int line = 1, pack = 0;
    for (; pt->kind != PK_EOF; pt = pt->next) {
        if (pt->kind == PK_PACK) { pack = pt->space; continue; }
        Token t;
        tok_clear(&t);
        t.pack = pack;
        file = pp_fname(pt->file);
        line = pt->line;
        t.line = line;
        t.file = file;
        if (cc_cxx) {
            int r = cxx_token(&pt, &t, file, line);
            if (r < 0) continue;
            if (r > 0) { tok_push(&tb, &t); if (r == 2) { t.lflags = 0; tok_push(&tb, &t); } continue; }
        }
        if (pt->kind == PK_IDENT) {
            uint32_t n = pt->n;
            t.text = p_dupn(pt->s, n); t.slen = n;
            t.kind = TOK_IDENT;
            for (int i = 0; i < NKW; i++)
                if (p_slen(keywords[i].name) == n && p_eqn(keywords[i].name, pt->s, n)) { t.kind = keywords[i].kind; break; }
            if (t.kind == TOK_IDENT)
                for (int i = 0; i < NKW64; i++)
                    if (p_slen(keywords64[i].name) == n && p_eqn(keywords64[i].name, pt->s, n)) { t.kind = keywords64[i].kind; break; }
        } else if (pt->kind == PK_NUM && pp_is_float(pt->s, pt->n)) {
            /* a floating constant: the parser converts its spelling */
            uint32_t n = pt->n;
            int fl = 0;
            int hex = n > 1 && pt->s[0] == '0' && (pt->s[1] == 'x' || pt->s[1] == 'X');
            (void)hex;                    /* a hex one ends in its exponent's digits: f is a suffix */
            if (n > 1 && (pt->s[n - 1] == 'f' || pt->s[n - 1] == 'F')) { fl = CC_LIT_F; n--; }
            else if (n > 1 && (pt->s[n - 1] == 'l' || pt->s[n - 1] == 'L')) { fl = CC_LIT_L; n--; }
            t.kind = TOK_FLTLIT; t.text = p_dupn(pt->s, n); t.slen = n; t.lflags = fl;
        } else if (pt->kind == PK_NUM) {
            char *s = p_dupn(pt->s, pt->n);
            const char *e = lex_int64(s, &t, file, line);
            if (*e && !cc_nerrors) cc_error(file, line, "invalid integer literal '", s, "'");
        } else if (pt->kind == PK_CHAR && pt->s[0] != '\'') {
            /* L'x' u'x' U'x' */
            uint32_t pl, nu;
            int enc = lit_prefix(pt->s, &pl);
            long long sv = lit_charval(pt->s, pt->n, enc, &nu);
            if (!nu) cc_error(file, line, "empty character constant", 0, 0);
            else if (nu > 1) cc_error(file, line, "multi-character constant", 0, 0);
            t.kind = TOK_CHARLIT; t.ival64 = (unsigned long long)sv; t.ival = (uint32_t)sv; t.lflags = enc;
        } else if (pt->kind == PK_CHAR) {
            const char *s = pt->s + 1;
            uint32_t v = 0;
            if (*s == '\\') { s++; v = escape64(&s); }
            else if (*s == '\'') cc_error(file, line, "empty character constant", 0, 0);
            else v = (uint32_t)(unsigned char)*s++;
            if (*s != '\'') cc_error(file, line, "multi-character constant", 0, 0);
            /* a char constant is an int holding the (signed) char's value */
            long long sv = (long long)(signed char)(unsigned char)v;
            t.kind = TOK_CHARLIT; t.ival64 = (unsigned long long)sv; t.ival = (uint32_t)sv;
        } else if (pt->kind == PK_STR) {
            /* adjacent string literals are one (translation phase 6); an
             * encoding prefix on one of them applies to all; sval holds the units */
            Buf sb; sb.d = 0; sb.n = 0; sb.cap = 0;
            int enc = 0;
            uint32_t pl;
            PTok *e;
            for (e = pt; e->kind == PK_STR; e = e->next) {
                int en = lit_prefix(e->s, &pl);
                if (en && enc && en != enc) cc_error(file, line, "concatenation of string literals with different encodings", 0, 0);
                if (en) enc = en;
            }
            for (;;) {
                lit_prefix(pt->s, &pl);
                lit_body(&sb, pt->s + pl + 1, pt->s + pt->n - 1, enc);
                if (pt->next == e) break;
                pt = pt->next;
            }
            buf_z(&sb);
            t.kind = TOK_STRLIT; t.sval = sb.d; t.slen = sb.n - 1;
            t.lflags = enc == CC_ENC_8 ? 0 : enc;
        } else if (pt->kind == PK_PUNCT && pt->n == 3 && p_eqn(pt->s, "...", 3)) {
            t.kind = TOK_ELLIPSIS; t.text = p_dupn(pt->s, 3); t.slen = 3;
        } else {
            int found = 0;
            if (pt->kind == PK_PUNCT)
                for (int i = 0; i < NOPS; i++)
                    if (p_slen(ops[i].text) == pt->n && p_eqn(ops[i].text, pt->s, pt->n)) {
                        t.kind = ops[i].kind; t.text = p_dupn(pt->s, pt->n); t.slen = pt->n;
                        found = 1;
                        break;
                    }
            if (!found) {
                if (pt->kind == PK_OTHER && (pt->s[0] == '"' || pt->s[0] == '\''))
                    cc_error(file, line, "unterminated literal", 0, 0);
                else cc_error(file, line, "stray '", p_dupn(pt->s, pt->n), "' in program");
                continue;
            }
        }
        tok_push(&tb, &t);
    }
    Token eof;
    tok_clear(&eof);
    eof.line = line;
    eof.file = file;
    tok_push(&tb, &eof);
    *out = tb.d; *count = tb.n;
    return cc_nerrors ? 1 : 0;
}

int lex(const char *src, Token **out, int *count)
{
    /* a fresh translation unit: no macros, files or open conditionals left
     * over from an earlier lex() in the same process */
    err_reset();
    pp_nfiles = 0;
    PTok *t = pp_unit(src);
    if (cc_nerrors) { *out = 0; *count = 0; return 1; }
    return pp_to_tokens(t, out, count);
}
