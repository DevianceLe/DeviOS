/* sh_expand.c -- word expansion (POSIX 2.6): tilde, parameters, command
 * substitution, arithmetic, field splitting, pathname expansion and quote
 * removal; plus sh_fnmatch and sh_glob.
 *
 * Expansion builds a buffer of characters with a flag per character:
 * XQ quoted (no splitting, no globbing), XS produced by an unquoted
 * expansion (subject to field splitting), and two zero-width markers: XE
 * "a quote was here" (so "" makes an empty field) and XB a hard field break
 * ("$@"). */
#include "sh.h"

#define XQ 1
#define XS 2
#define XE 4
#define XB 8
struct xb { char *s; uint8_t *f; int n, cap; };

static void xb_add(struct xb *b, const char *s, int n, uint8_t fl)
{
    if (n < 0) n = (int)strlen(s);
    if (b->n + n + 1 > b->cap) {
        int nc = b->cap ? b->cap * 2 : 64;
        while (nc < b->n + n + 1) nc *= 2;
        char *ns = krealloc(b->s, (size_t)nc);
        uint8_t *nf = krealloc(b->f, (size_t)nc);
        if (!ns || !nf) { if (ns) b->s = ns; if (nf) b->f = nf; return; }
        b->s = ns; b->f = nf; b->cap = nc;
    }
    memcpy(b->s + b->n, s, (size_t)n);
    memset(b->f + b->n, fl, (size_t)n);
    b->n += n;
    b->s[b->n] = 0;
}
static void xb_mark(struct xb *b, uint8_t fl) { char z = 0; xb_add(b, &z, 1, fl); }
static void xb_free(struct xb *b) { kmfree(b->s); kmfree(b->f); b->s = 0; b->f = 0; b->n = b->cap = 0; }
/* the plain text (markers dropped; XB as a space) */
static char *xb_str(struct xb *b)
{
    struct sbuf o = {0};
    for (int i = 0; i < b->n; i++) {
        if (b->f[i] & XE) continue;
        if (b->f[i] & XB) { sb_ch(&o, ' '); continue; }
        sb_ch(&o, b->s[i]);
    }
    return sb_take(&o);
}
/* a glob pattern: quoted specials escaped */
static char *xb_pattern(struct xb *b, int from, int to, int *magic)
{
    struct sbuf o = {0};
    if (magic) *magic = 0;
    for (int i = from; i < to; i++) {
        if (b->f[i] & (XE | XB)) continue;
        char c = b->s[i];
        if (b->f[i] & XQ) { if (c == '\\' || c == '*' || c == '?' || c == '[' || c == ']') sb_ch(&o, '\\'); }
        else if (magic && (c == '*' || c == '?' || c == '[')) *magic = 1;
        sb_ch(&o, c);
    }
    return sb_take(&o);
}

/* -------------------------------------------------------------- fnmatch */
static int class_match(const char *name, int nl, int c)
{
#define CL(n, e) if (nl == (int)sizeof(n) - 1 && !memcmp(name, n, (size_t)nl)) return (e);
    CL("alpha", k_isalpha(c)) CL("digit", k_isdigit(c)) CL("alnum", k_isalnum(c)) CL("upper", k_isupper(c))
    CL("lower", k_islower(c)) CL("space", k_isspace(c)) CL("blank", c == ' ' || c == '\t')
    CL("punct", k_isprint(c) && !k_isalnum(c) && c != ' ') CL("print", k_isprint(c))
    CL("graph", k_isprint(c) && c != ' ') CL("cntrl", c < 32 || c == 127) CL("xdigit", k_isxdigit(c))
    return 0;
}
/* [...] at p (after '['): 1 match, 0 no, -1 not a valid bracket; *end past ']' */
static int bracket(const char *p, int c, int flags, const char **end)
{
    int neg = 0, ok = 0, first = 1;
    if (*p == '!' || *p == '^') { neg = 1; p++; }
    if (flags & FNM_CASEFOLD) c = k_tolower(c);
    for (;;) {
        if (!*p) return -1;
        if (*p == ']' && !first) { p++; break; }
        first = 0;
        if (p[0] == '[' && p[1] == ':') {
            const char *e = strstr(p + 2, ":]");
            if (!e) return -1;
            if (class_match(p + 2, (int)(e - p - 2), c)) ok = 1;
            p = e + 2;
            continue;
        }
        int lo = (uint8_t)*p;
        if (lo == '\\' && !(flags & FNM_NOESCAPE) && p[1]) lo = (uint8_t)*++p;
        p++;
        int hi = lo;
        if (p[0] == '-' && p[1] && p[1] != ']') {
            hi = (uint8_t)p[1];
            p += 2;
            if (hi == '\\' && !(flags & FNM_NOESCAPE) && *p) hi = (uint8_t)*p++;
        }
        if (flags & FNM_CASEFOLD) { lo = k_tolower(lo); hi = k_tolower(hi); }
        if (c >= lo && c <= hi) ok = 1;
    }
    *end = p;
    return ok ^ neg;
}
int sh_fnmatch(const char *pat, const char *s, int flags)
{
    const char *sp = 0, *ss = 0;            /* backtrack point for the last '*' */
    const char *s0 = s;
    for (;;) {
        int pc = (uint8_t)*pat;
        if (!pc) {
            if (!*s) return 0;
            goto back;
        }
        if (pc == '*') {
            while (*pat == '*') pat++;
            if ((flags & FNM_PERIOD) && *s == '.' && (s == s0 || ((flags & FNM_PATHNAME) && s[-1] == '/'))) goto back;
            sp = pat;
            ss = s;
            continue;
        }
        if (!*s) return 1;
        if ((flags & FNM_PATHNAME) && *s == '/' && pc != '/') goto back;
        if ((flags & FNM_PERIOD) && *s == '.' && s == s0 && pc != '.') goto back;
        if (pc == '?') { pat++; s++; continue; }
        if (pc == '[') {
            const char *e;
            int r = bracket(pat + 1, (uint8_t)*s, flags, &e);
            if (r < 0) { if (*s != '[') goto back; pat++; s++; continue; }
            if (!r) goto back;
            pat = e;
            s++;
            continue;
        }
        if (pc == '\\' && !(flags & FNM_NOESCAPE) && pat[1]) pc = (uint8_t)*++pat;
        if (pc == (uint8_t)*s || ((flags & FNM_CASEFOLD) && k_tolower(pc) == k_tolower((uint8_t)*s))) { pat++; s++; continue; }
    back:
        if (!sp || !*ss) return 1;
        if ((flags & FNM_PATHNAME) && *ss == '/') return 1;
        pat = sp;
        s = ++ss;
    }
}

/* ----------------------------------------------------------------- glob */
struct gl { char **v; int n, cap; };
static void gl_add(struct gl *g, const char *s)
{
    if (g->n + 2 > g->cap) {
        int nc = g->cap ? g->cap * 2 : 16;
        char **nv = krealloc(g->v, sizeof(char *) * (size_t)nc);
        if (!nv) return;
        g->v = nv;
        g->cap = nc;
    }
    g->v[g->n++] = kstrdup(s);
    g->v[g->n] = 0;
}
static int has_magic(const char *s, int n)
{
    for (int i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) { i++; continue; }
        if (s[i] == '*' || s[i] == '?' || s[i] == '[') return 1;
    }
    return 0;
}
static void unescape(char *d, const char *s, int n)
{
    int o = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) i++;
        d[o++] = s[i];
    }
    d[o] = 0;
}
static void glob_rec(const char *pfx, const char *pat, struct gl *g)
{
    while (*pat == '/') pat++;
    const char *e = strchr(pat, '/');
    int cl = e ? (int)(e - pat) : (int)strlen(pat);
    char comp[256];
    if (cl >= (int)sizeof comp) return;
    char path[VFS_PATH_MAX], abs[VFS_PATH_MAX];
    struct vfs_stat st;
    if (!has_magic(pat, cl)) {
        unescape(comp, pat, cl);
        ksnprintf(path, sizeof path, "%s%s%s", pfx, *pfx && pfx[strlen(pfx) - 1] != '/' ? "/" : "", comp);
        if (p_abspath(path, abs, sizeof abs) || p_lstat(abs, &st)) return;
        if (!e) { gl_add(g, path); return; }
        if (S_ISDIR(st.mode) || S_ISLNK(st.mode)) glob_rec(path, e + 1, g);
        return;
    }
    memcpy(comp, pat, (size_t)cl);
    comp[cl] = 0;
    if (p_abspath(*pfx ? pfx : ".", abs, sizeof abs)) return;
    int err;
    vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) return;
    struct gl names = {0};
    struct vfs_dirent de;
    while (vfs_readdir(d, &de) == 1) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) { if (comp[0] != '.') continue; }
        if (!sh_fnmatch(comp, de.name, FNM_PERIOD)) gl_add(&names, de.name);
    }
    vfs_close(d);
    for (int i = 0; i < names.n; i++) {
        ksnprintf(path, sizeof path, "%s%s%s", pfx, *pfx && pfx[strlen(pfx) - 1] != '/' ? "/" : "", names.v[i]);
        if (!e) gl_add(g, path);
        else {
            char a2[VFS_PATH_MAX];
            if (!p_abspath(path, a2, sizeof a2) && !p_stat(a2, &st) && S_ISDIR(st.mode)) {
                if (!e[1]) { char t[VFS_PATH_MAX + 1]; ksnprintf(t, sizeof t, "%s/", path); gl_add(g, t); }
                else glob_rec(path, e + 1, g);
            }
        }
        kmfree(names.v[i]);
    }
    kmfree(names.v);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
int sh_glob(const char *pat, char ***out, int *n)
{
    struct gl g = {0};
    glob_rec(pat[0] == '/' ? "/" : "", pat, &g);
    if (g.n > 1) kqsort(g.v, (size_t)g.n, sizeof(char *), cmp_str);
    *out = g.v;
    *n = g.n;
    return g.n;
}

/* ----------------------------------------------------------- arithmetic */
struct ar { struct sh *sh; const char *s; int pos, err, noeval; char msg[64]; };
static long long ar_assign(struct ar *a);
static long long ar_comma(struct ar *a);
static void ar_ws(struct ar *a) { while (a->s[a->pos] == ' ' || a->s[a->pos] == '\t' || a->s[a->pos] == '\n') a->pos++; }
static int ar_is(struct ar *a, const char *op)
{
    ar_ws(a);
    size_t l = strlen(op);
    if (strncmp(a->s + a->pos, op, l)) return 0;
    /* don't take "<" from "<<" or "<=", "&" from "&&" etc. */
    char nx = a->s[a->pos + l];
    if (l == 1 && (op[0] == '<' || op[0] == '>') && (nx == op[0] || nx == '=')) return 0;
    if (l == 1 && (op[0] == '&' || op[0] == '|') && (nx == op[0] || nx == '=')) return 0;
    if (l == 1 && strchr("+-*/%^!=", op[0]) && nx == '=') return 0;
    if (l == 2 && (op[0] == '<' || op[0] == '>') && op[1] == op[0] && nx == '=') return 0;
    if (l == 1 && (op[0] == '+' || op[0] == '-') && nx == op[0]) return 0;
    a->pos += (int)l;
    return 1;
}
static void ar_fail(struct ar *a, const char *m) { if (!a->err) { a->err = 1; strlcpy(a->msg, m, sizeof a->msg); } }
static long long ar_var(struct ar *a, const char *name)
{
    const char *v = sh_getvar(a->sh, name);
    if (!v || !*v) {
        if (!v && (a->sh->opts & OPT_U)) ar_fail(a, "parameter not set");
        return 0;
    }
    char *e;
    long long r = kstrtoll(v, &e, 0);
    while (*e == ' ' || *e == '\t' || *e == '\n') e++;
    if (*e) ar_fail(a, "Illegal number");
    return r;
}
static void ar_setvar(struct ar *a, const char *name, long long v)
{
    if (a->noeval) return;
    char t[24];
    ksnprintf(t, sizeof t, "%lld", v);
    if (sh_setvar(a->sh, name, t, 0) < 0) ar_fail(a, "read-only variable");
}
static long long ar_primary(struct ar *a)
{
    if (p_stack_left() < SH_STACK_RESERVE) { ar_fail(a, "nested too deeply"); return 0; }
    ar_ws(a);
    const char *s = a->s;
    if (s[a->pos] == '(') {
        a->pos++;
        long long v = ar_comma(a);
        ar_ws(a);
        if (s[a->pos] != ')') { ar_fail(a, "expecting ')'"); return 0; }
        a->pos++;
        return v;
    }
    if (k_isdigit((uint8_t)s[a->pos])) {
        char *e;
        long long v = (long long)kstrtoull(s + a->pos, &e, 0);
        if (k_isalnum((uint8_t)*e) || *e == '_') { ar_fail(a, "Illegal number"); return 0; }
        a->pos = (int)(e - s);
        return v;
    }
    if (k_isalpha((uint8_t)s[a->pos]) || s[a->pos] == '_') {
        int st = a->pos;
        while (k_isalnum((uint8_t)s[a->pos]) || s[a->pos] == '_') a->pos++;
        char name[64];
        int l = a->pos - st;
        if (l >= (int)sizeof name) l = sizeof name - 1;
        memcpy(name, s + st, (size_t)l);
        name[l] = 0;
        ar_ws(a);
        static const char *const ops[] = { "<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "^=", "|=", "=", 0 };
        for (int i = 0; ops[i]; i++) {
            size_t ol = strlen(ops[i]);
            if (!strncmp(s + a->pos, ops[i], ol) && !(ol == 1 && s[a->pos + 1] == '=')) {
                a->pos += (int)ol;
                long long r = ar_assign(a), v = ol == 1 ? 0 : ar_var(a, name);
                switch (ops[i][0]) {
                case '=': v = r; break;
                case '+': v += r; break;
                case '-': v -= r; break;
                case '*': v *= r; break;
                case '/': case '%':
                    if (!r) { if (!a->noeval) ar_fail(a, "division by zero"); return 0; }
                    v = ops[i][0] == '/' ? v / r : v % r; break;
                case '<': v <<= r; break;
                case '>': v >>= r; break;
                case '&': v &= r; break;
                case '^': v ^= r; break;
                case '|': v |= r; break;
                }
                ar_setvar(a, name, v);
                return v;
            }
        }
        if (!strncmp(s + a->pos, "++", 2) || !strncmp(s + a->pos, "--", 2)) {
            long long v = ar_var(a, name);
            ar_setvar(a, name, s[a->pos] == '+' ? v + 1 : v - 1);
            a->pos += 2;
            return v;
        }
        return ar_var(a, name);
    }
    ar_fail(a, s[a->pos] ? "syntax error" : "expecting primary");
    return 0;
}
static long long ar_unary(struct ar *a)
{
    ar_ws(a);
    const char *s = a->s + a->pos;
    if ((s[0] == '+' && s[1] == '+') || (s[0] == '-' && s[1] == '-')) {
        a->pos += 2;
        ar_ws(a);
        int st = a->pos;
        while (k_isalnum((uint8_t)a->s[a->pos]) || a->s[a->pos] == '_') a->pos++;
        char name[64];
        int l = a->pos - st;
        if (!l || l >= 64) { ar_fail(a, "syntax error"); return 0; }
        memcpy(name, a->s + st, (size_t)l);
        name[l] = 0;
        long long v = ar_var(a, name) + (s[0] == '+' ? 1 : -1);
        ar_setvar(a, name, v);
        return v;
    }
    if (ar_is(a, "-")) return -ar_unary(a);
    if (ar_is(a, "+")) return ar_unary(a);
    if (ar_is(a, "!")) return !ar_unary(a);
    if (ar_is(a, "~")) return ~ar_unary(a);
    return ar_primary(a);
}
/* binary levels, lowest first: || && | ^ & (== !=) (< <= > >=) (<< >>) (+ -) (* / %) */
static long long ar_bin(struct ar *a, int lvl)
{
    if (lvl == 10) return ar_unary(a);
    if (lvl == 0 || lvl == 1) {
        long long l = ar_bin(a, lvl + 1);
        while (ar_is(a, lvl ? "&&" : "||")) {
            int skip = lvl ? !l : !!l;
            int save = a->noeval;
            if (skip) a->noeval = 1;
            long long r = ar_bin(a, lvl + 1);
            a->noeval = save;
            l = skip ? (lvl ? 0 : 1) : (r != 0);
        }
        return l;
    }
    long long l = ar_bin(a, lvl + 1);
    for (;;) {
        static const char *const ops[10][4] = { {0}, {0}, {"|"}, {"^"}, {"&"}, {"==", "!="}, {"<=", ">=", "<", ">"},
                                                {"<<", ">>"}, {"+", "-"}, {"*", "/", "%"} };
        int k;
        for (k = 0; k < 4 && ops[lvl][k]; k++) if (ar_is(a, ops[lvl][k])) break;
        if (k == 4 || !ops[lvl][k]) return l;
        const char *op = ops[lvl][k];
        long long r = ar_bin(a, lvl + 1);
        switch (lvl) {
        case 2: l |= r; break;
        case 3: l ^= r; break;
        case 4: l &= r; break;
        case 5: l = op[0] == '=' ? l == r : l != r; break;
        case 6: l = !strcmp(op, "<=") ? l <= r : !strcmp(op, ">=") ? l >= r : op[0] == '<' ? l < r : l > r; break;
        case 7: l = op[0] == '<' ? l << r : l >> r; break;
        case 8: l = op[0] == '+' ? l + r : l - r; break;
        case 9:
            if (op[0] != '*' && !r) { if (!a->noeval) ar_fail(a, "division by zero"); return 0; }
            l = op[0] == '*' ? l * r : op[0] == '/' ? l / r : l % r;
            break;
        }
    }
}
static long long ar_cond(struct ar *a)
{
    long long c = ar_bin(a, 0);
    if (!ar_is(a, "?")) return c;
    int save = a->noeval;
    if (!c) a->noeval = 1;
    long long x = ar_assign(a);
    a->noeval = save;
    if (!ar_is(a, ":")) { ar_fail(a, "expecting ':'"); return 0; }
    if (c) a->noeval = 1;
    long long y = ar_cond(a);
    a->noeval = save;
    return c ? x : y;
}
static long long ar_assign(struct ar *a) { return ar_cond(a); }
static long long ar_comma(struct ar *a)
{
    long long v = ar_assign(a);
    while (!a->err && ar_is(a, ",")) v = ar_assign(a);
    return v;
}
int sh_arith(struct sh *sh, const char *expr, long long *out)
{
    struct ar a = { .sh = sh, .s = expr };
    long long v = ar_comma(&a);
    ar_ws(&a);
    if (!a.err && a.s[a.pos]) ar_fail(&a, "syntax error");
    if (a.err) {
        sh_err(sh, "arithmetic expression: %s: \"%s\"", a.msg, expr);
        return -1;
    }
    *out = v;
    return 0;
}

/* ------------------------------------------------------------ expansion */
struct ex { struct sh *sh; int flags; int err; };
static int expand_part(struct ex *e, const char *w, int len, int ctx, struct xb *out);
#define CTX_NONE 0
#define CTX_DQ   1
#define CTX_HD   2

static int name_char(int c) { return k_isalnum(c) || c == '_'; }
/* the end of a ${...} body: index of the closing '}' */
static int brace_end(const char *w, int i, int len)
{
    int depth = 1;
    while (i < len) {
        char c = w[i];
        if (c == '\\') { i += 2; continue; }
        if (c == '\'') { i++; while (i < len && w[i] != '\'') i++; i++; continue; }
        if (c == '"') {
            i++;
            while (i < len && w[i] != '"') { if (w[i] == '\\') i++; i++; }
            i++;
            continue;
        }
        if (c == '$' && i + 1 < len && w[i + 1] == '{') { depth++; i += 2; continue; }
        if (c == '}' && --depth == 0) return i;
        i++;
    }
    return len;
}
static int paren_end(const char *w, int i, int len)      /* i just after "(": index of the matching ')' */
{
    int depth = 1;
    while (i < len) {
        char c = w[i];
        if (c == '\\') { i += 2; continue; }
        if (c == '\'') { i++; while (i < len && w[i] != '\'') i++; i++; continue; }
        if (c == '"') { i++; while (i < len && w[i] != '"') { if (w[i] == '\\') i++; i++; } i++; continue; }
        if (c == '(') depth++;
        else if (c == ')' && --depth == 0) return i;
        i++;
    }
    return len;
}
static void add_value(struct xb *out, const char *v, int ctx)
{
    if (v && *v) xb_add(out, v, -1, ctx ? XQ : XS);
}
static char *ifs_first(struct sh *sh)
{
    const char *ifs = sh_getvar(sh, "IFS");
    static char sp[2] = " ";
    static char none[1] = "";
    if (!ifs) return sp;
    if (!*ifs) return none;
    static char one[2];
    one[0] = ifs[0];
    return one;
}
static void add_params(struct ex *e, int star, int ctx, struct xb *out)
{
    struct sh *sh = e->sh;
    for (int i = 0; i < sh->npos; i++) {
        if (i) {
            if (ctx && star) { const char *f = ifs_first(sh); if (*f) xb_add(out, f, 1, XQ); }
            else xb_mark(out, XB);
        }
        if (ctx) xb_mark(out, XE);
        add_value(out, sh->pos[i], ctx);
    }
}
/* a special or positional parameter's value (static buffer or the string) */
static const char *param_value(struct sh *sh, const char *name, char *tmp, int *set)
{
    *set = 1;
    if (!name[1] || k_isdigit((uint8_t)name[0])) {
        switch (name[0]) {
        case '?': ksnprintf(tmp, 24, "%d", sh->status); return tmp;
        case '$': ksnprintf(tmp, 24, "%d", sh->pid ? sh->pid : p_getpid()); return tmp;
        case '!': if (!sh->lastbg) { *set = 0; return 0; } ksnprintf(tmp, 24, "%d", sh->lastbg); return tmp;
        case '#': ksnprintf(tmp, 24, "%d", sh->npos); return tmp;
        case '-': {
            int o = 0;
            static const char fl[] = "eufvCnm";
            static const int bits[] = { OPT_E, OPT_U, OPT_F, OPT_V, OPT_C, OPT_N, OPT_M };
            for (int i = 0; fl[i]; i++) if (sh->opts & bits[i]) tmp[o++] = fl[i];
            if (sh->opts & OPT_X) tmp[o++] = 'x';
            if (sh->interactive) tmp[o++] = 'i';
            tmp[o] = 0;
            return tmp; }
        }
        if (k_isdigit((uint8_t)name[0])) {
            long n = kstrtol(name, 0, 10);
            if (n == 0) return sh->arg0;
            if (n <= sh->npos) return sh->pos[n - 1];
            *set = 0;
            return 0;
        }
    }
    const char *v = sh_getvar(sh, name);
    if (!v) *set = 0;
    return v;
}
static int utf8_len(const char *s)
{
    int n = 0;
    for (; *s; s++) if (((uint8_t)*s & 0xC0) != 0x80) n++;
    return n;
}
/* expand a sub-word (an operator's word) to a plain string */
static char *expand_sub(struct ex *e, const char *w, int len, int ctx, int pattern)
{
    struct xb t = {0};
    if (expand_part(e, w, len, ctx == CTX_NONE ? CTX_NONE : CTX_DQ, &t) < 0) { xb_free(&t); return 0; }
    char *s = pattern ? xb_pattern(&t, 0, t.n, 0) : xb_str(&t);
    xb_free(&t);
    return s;
}
static int do_brace(struct ex *e, const char *w, int len, int ctx, struct xb *out)
{
    struct sh *sh = e->sh;
    char name[64], tmp[32];
    int i = 0, hash = 0;
    if (len > 1 && w[0] == '#') { hash = 1; i = 1; }
    int ns = i;
    if (i < len && (name_char((uint8_t)w[i]))) {
        if (k_isdigit((uint8_t)w[i])) while (i < len && k_isdigit((uint8_t)w[i])) i++;
        else while (i < len && name_char((uint8_t)w[i])) i++;
    } else if (i < len && strchr("?$!#*@-0", w[i])) i++;
    int nl = i - ns;
    if (!nl || nl >= (int)sizeof name) { sh_err(sh, "${%.*s}: Bad substitution", len, w); return -1; }
    memcpy(name, w + ns, (size_t)nl);
    name[nl] = 0;
    int is_at = !strcmp(name, "@") || !strcmp(name, "*");
    int set;
    const char *val = is_at ? (sh->npos ? "x" : 0) : param_value(sh, name, tmp, &set);
    set = is_at ? sh->npos > 0 : set;
    if (hash) {
        if (i != len) { sh_err(sh, "${%.*s}: Bad substitution", len, w); return -1; }
        if (is_at) ksnprintf(tmp, sizeof tmp, "%d", sh->npos);
        else {
            if (!set && (sh->opts & OPT_U)) { sh_err(sh, "%s: parameter not set", name); return -1; }
            ksnprintf(tmp, sizeof tmp, "%d", val ? utf8_len(val) : 0);
        }
        xb_add(out, tmp, -1, ctx ? XQ : XS);
        return 0;
    }
    if (i == len) {
        if (!set && !is_at && (sh->opts & OPT_U)) { sh_err(sh, "%s: parameter not set", name); return -1; }
        if (is_at) add_params(e, name[0] == '*', ctx, out);
        else add_value(out, val, ctx);
        return 0;
    }
    int colon = 0;
    if (w[i] == ':') { colon = 1; i++; }
    char op = i < len ? w[i] : 0;
    i++;
    if (op == '%' || op == '#') {
        int twice = i < len && w[i] == op;
        if (twice) i++;
        if (colon) { sh_err(sh, "${%.*s}: Bad substitution", len, w); return -1; }
        if (!set && (sh->opts & OPT_U)) { sh_err(sh, "%s: parameter not set", name); return -1; }
        char *pat = expand_sub(e, w + i, len - i, CTX_NONE, 1);
        if (!pat) return -1;
        const char *v = is_at ? "" : (val ? val : "");
        int vl = (int)strlen(v);
        char *buf = kstrdup(v);
        int cut_lo = 0, cut_hi = vl;           /* result = v[cut_lo .. cut_hi) */
        if (op == '#') {
            for (int k = twice ? vl : 0; twice ? k >= 0 : k <= vl; k += twice ? -1 : 1) {
                char c = buf[k];
                buf[k] = 0;
                int m = !sh_fnmatch(pat, buf, 0);
                buf[k] = c;
                if (m) { cut_lo = k; break; }
            }
        } else {
            for (int k = twice ? 0 : vl; twice ? k <= vl : k >= 0; k += twice ? 1 : -1)
                if (!sh_fnmatch(pat, buf + k, 0)) { cut_hi = k; break; }
        }
        if (cut_hi > cut_lo) xb_add(out, v + cut_lo, cut_hi - cut_lo, ctx ? XQ : XS);
        kmfree(buf);
        kmfree(pat);
        return 0;
    }
    if (op != '-' && op != '=' && op != '?' && op != '+') { sh_err(sh, "${%.*s}: Bad substitution", len, w); return -1; }
    int use = colon ? (set && val && *val) : set;
    const char *word = w + i;
    int wl = len - i;
    if (op == '+') {
        if (use) return expand_part(e, word, wl, ctx, out);
        return 0;
    }
    if (use) {
        if (is_at) add_params(e, name[0] == '*', ctx, out);
        else add_value(out, val, ctx);
        return 0;
    }
    if (op == '-') return expand_part(e, word, wl, ctx, out);
    if (op == '=') {
        if (is_at || k_isdigit((uint8_t)name[0]) || !sh_valid_name(name, nl)) { sh_err(sh, "%s: bad variable name", name); return -1; }   /* dash wording */
        char *v = expand_sub(e, word, wl, ctx, 0);
        if (!v) return -1;
        if (sh_setvar(sh, name, v, 0) < 0) { sh_err(sh, "%s: is read only", name); kmfree(v); return -1; }
        add_value(out, v, ctx);
        kmfree(v);
        return 0;
    }
    /* '?' */
    char *msg = wl ? expand_sub(e, word, wl, ctx, 0) : 0;
    sh_err(sh, "%s: %s", name, msg ? msg : "parameter not set");
    kmfree(msg);
    return -1;
}
static int do_cmdsub(struct ex *e, const char *src, int ctx, struct xb *out)
{
    char *res = 0;
    int r = sh_cmdsub(e->sh, src, &res);
    if (r < 0) { kmfree(res); return -1; }
    if (res) {
        int l = (int)strlen(res);
        while (l && res[l - 1] == '\n') l--;
        res[l] = 0;
        add_value(out, res, ctx);
        kmfree(res);
    }
    return 0;
}
static int do_dollar(struct ex *e, const char *w, int len, int *ip, int ctx, struct xb *out)
{
    struct sh *sh = e->sh;
    int i = *ip + 1;
    if (i >= len) { xb_add(out, "$", 1, ctx ? XQ : 0); *ip = i; return 0; }
    char c = w[i];
    if (c == '(' && i + 1 < len && w[i + 1] == '(') {
        int end = paren_end(w, i + 2, len);
        if (end + 1 < len && w[end + 1] == ')') {
            char *ex = expand_sub(e, w + i + 2, end - (i + 2), CTX_HD, 0);
            if (!ex) return -1;
            long long v;
            int r = sh_arith(sh, ex, &v);
            kmfree(ex);
            if (r) { e->err = 1; return -1; }
            char t[24];
            ksnprintf(t, sizeof t, "%lld", v);
            xb_add(out, t, -1, ctx ? XQ : XS);
            *ip = end + 2;
            return 0;
        }
    }
    if (c == '(') {
        int end = paren_end(w, i + 1, len);
        char *src = kstrndup(w + i + 1, (size_t)(end - i - 1));
        int r = do_cmdsub(e, src, ctx, out);
        kmfree(src);
        *ip = end + 1;
        return r;
    }
    if (c == '{') {
        int end = brace_end(w, i + 1, len);
        *ip = end + 1;
        return do_brace(e, w + i + 1, end - i - 1, ctx, out);
    }
    char name[64], tmp[32];
    int st = i;
    if (k_isalpha((uint8_t)c) || c == '_') {
        while (i < len && name_char((uint8_t)w[i])) i++;
    } else if (k_isdigit((uint8_t)c) || strchr("?$!#*@-", c)) {
        i++;
    } else {
        xb_add(out, "$", 1, ctx ? XQ : 0);
        *ip = i;
        return 0;
    }
    int nl = i - st < 63 ? i - st : 63;
    memcpy(name, w + st, (size_t)nl);
    name[nl] = 0;
    *ip = i;
    if (name[0] == '@' || name[0] == '*') { add_params(e, name[0] == '*', ctx, out); return 0; }
    int set;
    const char *v = param_value(sh, name, tmp, &set);
    if (!set && (sh->opts & OPT_U) && name[0] != '!' ) { sh_err(sh, "%s: parameter not set", name); return -1; }
    add_value(out, v, ctx);
    return 0;
}
static int do_backquote(struct ex *e, const char *w, int len, int *ip, int ctx, struct xb *out)
{
    struct sbuf src = {0};
    int i = *ip + 1;
    while (i < len && w[i] != '`') {
        if (w[i] == '\\' && i + 1 < len && (w[i + 1] == '\\' || w[i + 1] == '`' || w[i + 1] == '$' || (ctx && w[i + 1] == '"'))) i++;
        sb_ch(&src, w[i]);
        i++;
    }
    *ip = i + 1;
    char *s = sb_take(&src);
    int r = do_cmdsub(e, s, ctx, out);
    kmfree(s);
    return r;
}
static int home_of(const char *user, char *out, size_t cap)
{
    char *buf;
    size_t n;
    if (vfs_read_all("/etc/passwd", (void **)&buf, &n, 65536)) {
        if (!strcmp(user, "root")) { strlcpy(out, "/root", cap); return 0; }
        if (!strcmp(user, "user")) { strlcpy(out, "/home/user", cap); return 0; }
        return -1;
    }
    int ok = -1;
    for (char *l = buf; l && *l; ) {
        char *nl = memchr(l, '\n', n - (size_t)(l - buf));
        char *f[7];
        int k = 0;
        char *p = l, *end = nl ? nl : buf + n;
        while (k < 7 && p <= end) {
            f[k++] = p;
            char *c = memchr(p, ':', (size_t)(end - p));
            if (!c) break;
            p = c + 1;
        }
        if (k >= 6 && (size_t)(strchr(f[0], ':') - f[0]) == strlen(user) && !strncmp(f[0], user, strlen(user))) {
            char *he = memchr(f[5], ':', (size_t)(end - f[5]));
            size_t hl = (size_t)((he ? he : end) - f[5]);
            if (hl < cap) { memcpy(out, f[5], hl); out[hl] = 0; ok = 0; }
            break;
        }
        l = nl ? nl + 1 : 0;
    }
    kmfree(buf);
    return ok;
}
/* tilde prefix at w[0]; returns chars consumed (0 = not a tilde prefix) */
static int do_tilde(struct ex *e, const char *w, int len, struct xb *out)
{
    int i = 1;
    while (i < len && w[i] != '/' && !((e->flags & EXP_ASSIGN) && w[i] == ':')) {
        if (!name_char((uint8_t)w[i]) && w[i] != '-' && w[i] != '.') return 0;
        i++;
    }
    char home[VFS_PATH_MAX];
    if (i == 1) {
        const char *h = sh_getvar(e->sh, "HOME");
        if (!h) return 0;
        strlcpy(home, h, sizeof home);
    } else {
        char user[64];
        int ul = i - 1 < 63 ? i - 1 : 63;
        memcpy(user, w + 1, (size_t)ul);
        user[ul] = 0;
        if (home_of(user, home, sizeof home)) return 0;
    }
    xb_add(out, home, -1, XQ);
    xb_mark(out, XE);
    return i;
}
static int expand_part(struct ex *e, const char *w, int len, int ctx, struct xb *out)
{
    if (p_stack_left() < SH_STACK_RESERVE) { sh_err(e->sh, "expansion nested too deeply"); e->err = 1; return -1; }
    int i = 0;
    if (ctx == CTX_NONE && len && w[0] == '~' && !(e->flags & EXP_NOTILDE)) i = do_tilde(e, w, len, out);
    while (i < len) {
        char c = w[i];
        if (c == '$') { if (do_dollar(e, w, len, &i, ctx, out)) return -1; continue; }
        if (c == '`') { if (do_backquote(e, w, len, &i, ctx, out)) return -1; continue; }
        if (c == '\\') {
            if (i + 1 >= len) { xb_add(out, "\\", 1, ctx ? XQ : 0); i++; continue; }
            char d = w[i + 1];
            if (ctx == CTX_NONE) { xb_add(out, &d, 1, XQ); i += 2; continue; }
            if (d == '$' || d == '`' || d == '\\' || (ctx == CTX_DQ && d == '"')) { xb_add(out, &d, 1, XQ); i += 2; continue; }
            if (d == '\n') { i += 2; continue; }
            xb_add(out, "\\", 1, XQ);
            i++;
            continue;
        }
        if (ctx == CTX_NONE && c == '\'') {
            int s = ++i;
            while (i < len && w[i] != '\'') i++;
            xb_mark(out, XE);
            xb_add(out, w + s, i - s, XQ);
            i++;
            continue;
        }
        if (ctx == CTX_NONE && c == '"') {
            int s = ++i;
            while (i < len && w[i] != '"') {
                if (w[i] == '\\' && i + 1 < len) { i += 2; continue; }
                if (w[i] == '`') { i++; while (i < len && w[i] != '`') { if (w[i] == '\\') i++; i++; } i++; continue; }
                if (w[i] == '$' && i + 1 < len && (w[i + 1] == '(' || w[i + 1] == '{')) {
                    i = w[i + 1] == '(' ? paren_end(w, i + 2, len) + 1 : brace_end(w, i + 2, len) + 1;
                    continue;
                }
                i++;
            }
            int inner = i - s;
            /* "$@" with no parameters: nothing at all (no empty field) */
            int at_only = (inner == 2 && !memcmp(w + s, "$@", 2)) || (inner == 4 && !memcmp(w + s, "${@}", 4));
            if (!(at_only && e->sh->npos == 0)) xb_mark(out, XE);
            if (expand_part(e, w + s, inner, CTX_DQ, out)) return -1;
            i++;
            continue;
        }
        if ((e->flags & EXP_ASSIGN) && ctx == CTX_NONE && (c == ':' ) && i + 1 < len && w[i + 1] == '~') {
            xb_add(out, &c, 1, 0);
            i++;
            int k = do_tilde(e, w + i, len - i, out);
            if (k) { i += k; continue; }
            continue;
        }
        xb_add(out, &c, 1, ctx ? XQ : 0);
        i++;
    }
    return 0;
}

/* field splitting + globbing into a growing argv */
static void split_fields(struct sh *sh, struct xb *b, struct gl *fields, int do_glob)
{
    const char *ifs = sh_getvar(sh, "IFS");
    if (!ifs) ifs = " \t\n";
    int start = -1, exists = 0;
    struct xb cur = {0};
#define PUSH() do { \
        if (cur.n || exists) { \
            int magic = 0; char *pat = do_glob ? xb_pattern(&cur, 0, cur.n, &magic) : 0; \
            char **m = 0; int nm = 0; \
            if (magic && sh_glob(pat, &m, &nm) > 0) { for (int q = 0; q < nm; q++) { gl_add(fields, m[q]); kmfree(m[q]); } kmfree(m); } \
            else { kmfree(m); char *s = xb_str(&cur); gl_add(fields, s); kmfree(s); } \
            kmfree(pat); \
        } \
        xb_free(&cur); exists = 0; } while (0)
    (void)start;
    int i = 0;
    while (i < b->n) {
        uint8_t f = b->f[i];
        char c = b->s[i];
        if (f & XB) { exists |= 0; PUSH(); i++; continue; }
        if (f & XE) { exists = 1; i++; continue; }
        if ((f & XS) && c && strchr(ifs, c)) {
            int ws = c == ' ' || c == '\t' || c == '\n';
            if (ws) {
                PUSH();
                while (i < b->n && (b->f[i] & XS) && b->s[i] && strchr(ifs, b->s[i]) &&
                       (b->s[i] == ' ' || b->s[i] == '\t' || b->s[i] == '\n')) i++;
                if (i < b->n && (b->f[i] & XS) && b->s[i] && strchr(ifs, b->s[i])) {
                    /* a non-whitespace delimiter after whitespace: the same delimiter */
                    i++;
                    while (i < b->n && (b->f[i] & XS) && b->s[i] && strchr(ifs, b->s[i]) &&
                           (b->s[i] == ' ' || b->s[i] == '\t' || b->s[i] == '\n')) i++;
                }
                continue;
            }
            exists = 1;
            PUSH();
            i++;
            while (i < b->n && (b->f[i] & XS) && b->s[i] && strchr(ifs, b->s[i]) &&
                   (b->s[i] == ' ' || b->s[i] == '\t' || b->s[i] == '\n')) i++;
            continue;
        }
        xb_add(&cur, &c, 1, f);
        i++;
    }
    PUSH();
#undef PUSH
}
int sh_expand_words(struct sh *sh, char **words, int n, char ***out)
{
    struct gl fields = {0};
    struct ex e = { .sh = sh, .flags = EXP_FIELDS };
    for (int k = 0; k < n; k++) {
        struct xb b = {0};
        if (expand_part(&e, words[k], (int)strlen(words[k]), CTX_NONE, &b) < 0) {
            xb_free(&b);
            for (int q = 0; q < fields.n; q++) kmfree(fields.v[q]);
            kmfree(fields.v);
            *out = 0;
            return -1;
        }
        split_fields(sh, &b, &fields, !(sh->opts & OPT_F));
        xb_free(&b);
    }
    if (!fields.v) { fields.v = kzalloc(sizeof(char *)); }
    *out = fields.v;
    return fields.n;
}
int sh_expand_str(struct sh *sh, const char *word, int flags, char **out)
{
    struct ex e = { .sh = sh, .flags = flags };
    struct xb b = {0};
    int ctx = (flags & EXP_HEREDOC) ? CTX_HD : CTX_NONE;
    if (expand_part(&e, word, (int)strlen(word), ctx, &b) < 0) { xb_free(&b); *out = 0; return -1; }
    *out = (flags & EXP_PATTERN) ? xb_pattern(&b, 0, b.n, 0) : xb_str(&b);
    xb_free(&b);
    return 0;
}
