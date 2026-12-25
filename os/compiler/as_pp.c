/* as_pp.c -- the assembler's preprocessor (the NASM subset the tree uses).
 *
 *   %define NAME [body]     %define NAME(a,b) body    %xdefine    %undef
 *   %assign NAME expr       %macro NAME n[-m][+] [defaults] ... %endmacro
 *   %if / %elif expr        %ifdef / %ifndef / %elifdef / %elifndef NAME
 *   %ifidn / %ifidni a, b   %ifmacro NAME   %else   %endif
 *   %rep n ... %endrep (%exitrep)           %include "file"
 *   %error / %warning / %fatal "message"    %line, %pragma (ignored)
 * In a macro body: %1.. %9 (and %{N}), %0, %%label (-> ..@N.label).
 * %+ pastes the tokens on either side.  Single-line macros are expanded
 * everywhere outside strings and rescanned; a line whose first word (after
 * an optional `label:`) names a multi-line macro is replaced by its body.
 *
 * pp_getline() hands out one line at a time, so the assembler's first pass
 * can define equ's before a later %if reads them (as nasm does). */
#include "as.h"

/* ------------------------------------------------------------------ */
typedef struct SMac SMac;
struct SMac {
    char  *name;
    int    nparams;          /* -1 = object-like */
    char **params;
    char  *body;
    int    busy;
};

typedef struct MMac MMac;
struct MMac {
    char  *name;
    int    casei;
    int    minp, maxp;       /* maxp = 1000000 for * */
    int    greedy;
    char **defaults;
    int    ndefaults;
    char **lines;
    int   *linenos;
    int    nlines;
    const char *file;
    MMac  *next;
};

typedef struct MacCall MacCall;
struct MacCall {
    char **args;
    int    nargs;
    u64    unique;
};

enum { RD_FILE = 1, RD_LINES };
typedef struct Reader Reader;
struct Reader {
    int    kind;
    /* RD_FILE */
    char  *text;
    u64    pos;
    /* RD_LINES */
    char **lines;
    int   *linenos;
    int    nlines;
    int    idx;
    int    reps;             /* %rep: repetitions still to start after this one */
    MacCall *mc;             /* a macro expansion: the arguments */
    int    is_rep;
    int    condbase;         /* the %if depth when it started */
    /* both */
    const char *fname;
    int    lineno;           /* RD_FILE: the current line; RD_LINES: the invocation line */
    Reader *up;
};

static Map smacs;
static MMac *mmacs;
static Reader *rd;
static char **incdirs;
static int nincdirs;
static u64 unique_ctr;

/* the %if stack */
enum { C_TRUE = 1, C_SEEK, C_DONE, C_SKIP };
#define MAXCOND 256
static int cond[MAXCOND];
static int ncond;

static char *pending;           /* a line to hand out next (a macro call's label) */
static const char *pending_file;
static int pending_line;

/* ------------------------------------------------------------------ */

static int is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

static const char *skipws(const char *p)
{
    while (is_space((u8)*p)) p++;
    return p;
}

static char *trim(const char *s, u64 n)
{
    while (n && is_space((u8)*s)) { s++; n--; }
    while (n && is_space((u8)s[n - 1])) n--;
    return xstrndup(s, n);
}

/* the length of a quoted string starting at p (its quote char), or the rest */
static u64 quoted_len(const char *p)
{
    char q = p[0];
    u64 i = 1;
    while (p[i] && p[i] != q) {
        if (q == '`' && p[i] == '\\' && p[i + 1]) i++;
        i++;
    }
    if (p[i]) i++;
    return i;
}

/* the line without its ; comment */
static char *strip_comment(const char *s)
{
    u64 i = 0;
    while (s[i]) {
        if (s[i] == '\'' || s[i] == '"' || s[i] == '`') { i += quoted_len(s + i); continue; }
        if (s[i] == ';') break;
        i++;
    }
    return xstrndup(s, i);
}

/* ------------------------------------------------------------------ */
void pp_add_incdir(const char *dir)
{
    char **n = (char **)xalloc(sizeof(char *) * (u64)(nincdirs + 1));
    int i;
    for (i = 0; i < nincdirs; i++) n[i] = incdirs[i];
    n[nincdirs++] = xstrdup(dir);
    incdirs = n;
}

static char *try_path(const char *dir, const char *name)
{
    char *p;
    u64 dl = xstrlen(dir);
    long fd;
    if (dl && dir[dl - 1] != '/') p = xstrcat3(dir, "/", name);
    else p = xstrcat3(dir, "", name);
    fd = aio_open(p, 0);
    if (fd < 0) return 0;
    aio_close(fd);
    return p;
}

char *pp_find_include(const char *name)
{
    long fd = aio_open(name, 0);
    int i;
    if (fd >= 0) { aio_close(fd); return xstrdup(name); }
    if (name[0] == '/') return 0;
    for (i = 0; i < nincdirs; i++) {
        char *p = try_path(incdirs[i], name);
        if (p) return p;
    }
    if (rd && rd->fname) {
        const char *f = rd->fname;
        u64 n = xstrlen(f);
        while (n && f[n - 1] != '/') n--;
        if (n) {
            char *p = try_path(xstrndup(f, n), name);
            if (p) return p;
        }
    }
    return 0;
}

static void push_file(const char *path, char *text)
{
    Reader *r = (Reader *)xalloc(sizeof(Reader));
    r->kind = RD_FILE;
    r->text = text;
    r->fname = path;
    r->condbase = ncond;
    r->up = rd;
    rd = r;
}

void pp_init(const char *srcpath)
{
    char *text = read_file(srcpath, 0);
    if (!text) as_fatal("unable to open input file `", srcpath, "'");
    push_file(xstrdup(srcpath), text);
}

/* ------------------------------------------------------------------ */
/* single-line macros */
static void smac_define(const char *name, u64 nl, int nparams, char **params, const char *body)
{
    SMac *m = (SMac *)xalloc(sizeof(SMac));
    m->name = xstrndup(name, nl);
    m->nparams = nparams;
    m->params = params;
    m->body = xstrdup(body);
    map_put(&smacs, name, nl, m);
}

static SMac *smac_find(const char *name, u64 nl)
{
    SMac *m = (SMac *)map_get(&smacs, name, nl);
    if (m && m->body) return m;
    return 0;
}

static void smac_undef(const char *name, u64 nl)
{
    SMac *m = (SMac *)map_get(&smacs, name, nl);
    if (m) m->body = 0;
}

void pp_define_cmdline(const char *def)
{
    u64 i = 0;
    while (def[i] && def[i] != '=') i++;
    if (def[i] == '=') smac_define(def, i, -1, 0, def + i + 1);
    else smac_define(def, i, -1, 0, "");
}

/* substitute the parameters of m in its body */
static char *subst_params(SMac *m, char **args)
{
    Buf b;
    const char *p = m->body;
    xmemset(&b, 0, sizeof(b));
    while (*p) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            u64 l = quoted_len(p);
            buf_put(&b, p, l);
            p += l;
            continue;
        }
        if (is_idstart((u8)*p)) {
            const char *s = p;
            int i, done = 0;
            while (is_idchar((u8)*p)) p++;
            for (i = 0; i < m->nparams; i++) {
                if (xstrlen(m->params[i]) == (u64)(p - s) && !xstrncmp(m->params[i], s, (u64)(p - s))) {
                    buf_str(&b, args[i]);
                    done = 1;
                    break;
                }
            }
            if (!done) buf_put(&b, s, (u64)(p - s));
            continue;
        }
        buf_byte(&b, (u8)*p);
        p++;
    }
    buf_byte(&b, 0);
    return (char *)b.p;
}

static char *expand_smacros(const char *line, int depth);

/* expand into b; returns the input position after the macro use */
static const char *expand_one(Buf *b, SMac *m, const char *after, int depth)
{
    char *body;
    char *ex;
    if (m->nparams >= 0) {
        const char *q = skipws(after);
        char **args;
        int nargs = 0, lvl = 0;
        const char *as;
        if (*q != '(') {
            buf_str(b, m->name);
            return after;
        }
        args = (char **)xalloc(sizeof(char *) * (u64)(m->nparams + 1));
        q++;
        as = q;
        for (;;) {
            if (!*q) { as_error("unterminated macro call `", m->name, "'"); return q; }
            if (*q == '\'' || *q == '"' || *q == '`') { q += quoted_len(q); continue; }
            if (*q == '(') { lvl++; q++; continue; }
            if (*q == ')' && lvl > 0) { lvl--; q++; continue; }
            if ((*q == ',' || *q == ')') && lvl == 0) {
                char *a = trim(as, (u64)(q - as));
                if (!(*q == ')' && nargs == 0 && a[0] == 0)) {
                    if (nargs < m->nparams) args[nargs] = a;
                    nargs++;
                }
                if (*q == ')') { q++; break; }
                as = q + 1;
            }
            q++;
        }
        if (nargs != m->nparams) {
            as_error("wrong number of arguments to macro `", m->name, "'");
            return q;
        }
        body = subst_params(m, args);
        after = q;
    } else {
        body = m->body;
    }
    m->busy = 1;
    ex = expand_smacros(body, depth + 1);
    m->busy = 0;
    buf_str(b, ex);
    return after;
}

static char *expand_smacros(const char *line, int depth)
{
    Buf b;
    const char *p = line;
    if (depth > 64) { as_error("macro expansion too deep", "", ""); return xstrdup(line); }
    xmemset(&b, 0, sizeof(b));
    while (*p) {
        int c = (u8)*p;
        if (c == '\'' || c == '"' || c == '`') {
            u64 l = quoted_len(p);
            buf_put(&b, p, l);
            p += l;
            continue;
        }
        if (c >= '0' && c <= '9') {
            const char *s = p;
            while (is_idchar((u8)*p) && *p != '$') p++;
            buf_put(&b, s, (u64)(p - s));
            continue;
        }
        if (c == '%' && (p[1] == '%' || p[1] == '+' || p[1] == '$')) {
            /* %%x, %+, %$x: leave them (and the name after) */
            const char *s = p;
            p += 2;
            while (is_idchar((u8)*p)) p++;
            buf_put(&b, s, (u64)(p - s));
            continue;
        }
        if (is_idstart(c) || (c == '$' && is_idstart((u8)p[1]))) {
            const char *s = p;
            SMac *m;
            if (c == '$') p++;
            while (is_idchar((u8)*p)) p++;
            m = c == '$' ? 0 : smac_find(s, (u64)(p - s));
            if (m && !m->busy) p = expand_one(&b, m, p, depth);
            else buf_put(&b, s, (u64)(p - s));
            continue;
        }
        buf_byte(&b, c);
        p++;
    }
    buf_byte(&b, 0);
    return (char *)b.p;
}

/* a %+ b -> ab */
static char *paste_tokens(char *line)
{
    Buf b;
    const char *p = line;
    int any = 0;
    u64 i = 0;
    while (line[i]) {
        if (line[i] == '\'' || line[i] == '"' || line[i] == '`') { i += quoted_len(line + i); continue; }
        if (line[i] == '%' && line[i + 1] == '+') { any = 1; break; }
        i++;
    }
    if (!any) return line;
    xmemset(&b, 0, sizeof(b));
    while (*p) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            u64 l = quoted_len(p);
            buf_put(&b, p, l);
            p += l;
            continue;
        }
        if (*p == '%' && p[1] == '+') {
            while (b.len && is_space(b.p[b.len - 1])) b.len--;
            p = skipws(p + 2);
            continue;
        }
        buf_byte(&b, (u8)*p);
        p++;
    }
    buf_byte(&b, 0);
    return (char *)b.p;
}

/* ------------------------------------------------------------------ */
/* expressions in %if / %assign: evaluated by the assembler's evaluator, so
 * equ's defined earlier in this pass are visible */
static int pp_eval(const char *text, i64 *out)
{
    TokList tl;
    Expr *e;
    Val v;
    char *ex = paste_tokens(expand_smacros(text, 0));
    if (tokenize(ex, &tl) != 0) return -1;
    e = parse_expr(&tl, 0);
    if (!e) return -1;
    if (tl.t[tl.pos].kind != TK_EOL) { as_error("junk after the expression in a preprocessor directive", "", ""); return -1; }
    eval_expr(e, &v);
    if (!val_is_abs(&v)) {
        as_error("non-constant value in a preprocessor directive", "", "");
        return -1;
    }
    *out = v.off;
    return 0;
}

/* ------------------------------------------------------------------ */
/* line sources */
static void pop_reader(void)
{
    Reader *r = rd;
    if (ncond > r->condbase && r->kind == RD_FILE) {
        as_error("unterminated %if in ", r->fname, "");
        ncond = r->condbase;
    }
    rd = r->up;
}

/* the macro arguments substituted into a body line */
static char *subst_macro_args(const char *s, MacCall *mc)
{
    Buf b;
    const char *p = s;
    xmemset(&b, 0, sizeof(b));
    while (*p) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            u64 l = quoted_len(p);
            buf_put(&b, p, l);
            p += l;
            continue;
        }
        if (*p == '%') {
            if (p[1] == '%' && is_idstart((u8)p[2])) {
                char num[24];
                buf_str(&b, "..@");
                buf_str(&b, fmt_u64(num, mc->unique));
                buf_byte(&b, '.');
                p += 2;
                while (is_idchar((u8)*p)) { buf_byte(&b, (u8)*p); p++; }
                continue;
            }
            if ((p[1] >= '0' && p[1] <= '9') || (p[1] == '{' && p[2] >= '0' && p[2] <= '9')) {
                int n = 0, brace = p[1] == '{';
                const char *q = p + 1 + brace;
                while (*q >= '0' && *q <= '9') { n = n * 10 + (*q - '0'); q++; }
                if (brace) {
                    if (*q != '}') { buf_byte(&b, '%'); p++; continue; }
                    q++;
                }
                if (n == 0) {
                    char num[24];
                    buf_str(&b, fmt_u64(num, (u64)mc->nargs));
                } else if (n <= mc->nargs) {
                    buf_str(&b, mc->args[n - 1]);
                }
                p = q;
                continue;
            }
        }
        buf_byte(&b, (u8)*p);
        p++;
    }
    buf_byte(&b, 0);
    return (char *)b.p;
}

/* the next raw line (comment stripped) of the top reader, or 0 when it is done */
static char *raw_line(const char **file, int *line)
{
    Reader *r = rd;
    if (!r) return 0;
    if (r->kind == RD_FILE) {
        Buf b;
        const char *t = r->text + r->pos;
        if (!*t) return 0;
        xmemset(&b, 0, sizeof(b));
        r->lineno++;
        *line = r->lineno;
        *file = r->fname;
        for (;;) {
            u64 i = 0;
            while (t[i] && t[i] != '\n') i++;
            /* a backslash at the end of a line continues it */
            {
                u64 e = i;
                while (e && (t[e - 1] == '\r' || t[e - 1] == ' ' || t[e - 1] == '\t')) e--;
                if (e && t[e - 1] == '\\' && t[i]) {
                    buf_put(&b, t, e - 1);
                    t += i + 1;
                    r->lineno++;
                    continue;
                }
            }
            buf_put(&b, t, i);
            t += i;
            if (*t == '\n') t++;
            break;
        }
        r->pos = (u64)(t - r->text);
        buf_byte(&b, 0);
        return strip_comment((const char *)b.p);
    }
    for (;;) {
        if (r->idx < r->nlines) {
            const char *s = r->lines[r->idx];
            *line = r->linenos ? r->linenos[r->idx] : r->lineno;
            *file = r->fname;
            r->idx++;
            if (r->mc) return subst_macro_args(s, r->mc);
            return xstrdup(s);
        }
        if (r->is_rep && r->reps > 0) {
            r->reps--;
            r->idx = 0;
            continue;
        }
        return 0;
    }
}

/* the directive word of a line starting with %, lower-cased, or 0 */
static int directive(const char *s, char *word, u64 cap, const char **rest)
{
    const char *p = skipws(s);
    u64 n = 0;
    if (*p != '%') return 0;
    p++;
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))) return 0;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')) {
        if (n + 1 < cap) word[n++] = (char)xtolower((u8)*p);
        p++;
    }
    word[n] = 0;
    *rest = skipws(p);
    return 1;
}

static int skipping(void)
{
    return ncond > 0 && cond[ncond - 1] != C_TRUE;
}

static void cond_push(int v)
{
    if (ncond >= MAXCOND) { as_fatal("%if nested too deeply", "", ""); return; }
    if (skipping()) cond[ncond++] = C_SKIP;
    else cond[ncond++] = v ? C_TRUE : C_SEEK;
}

/* gather a block's lines up to its end directive (nested ones counted) */
static void collect(const char *open1, const char *open2, const char *close1, const char *close2,
                    char ***lines, int **linenos, int *nlines)
{
    int depth = 1, cap = 0, n = 0;
    char **ls = 0;
    int *ln = 0;
    for (;;) {
        const char *f;
        int l;
        char word[32];
        const char *rest;
        char *s = raw_line(&f, &l);
        if (!s) { as_error("missing %", close1, ""); break; }
        if (directive(s, word, sizeof(word), &rest)) {
            if (!xstrcmp(word, open1) || (open2 && !xstrcmp(word, open2))) depth++;
            else if (!xstrcmp(word, close1) || (close2 && !xstrcmp(word, close2))) {
                depth--;
                if (depth == 0) break;
            }
        }
        if (n == cap) {
            int nc = cap ? cap * 2 : 16;
            ls = (char **)xgrow(ls, sizeof(char *) * (u64)cap, sizeof(char *) * (u64)nc);
            ln = (int *)xgrow(ln, sizeof(int) * (u64)cap, sizeof(int) * (u64)nc);
            cap = nc;
        }
        ls[n] = s;
        ln[n] = l;
        n++;
    }
    *lines = ls;
    *linenos = ln;
    *nlines = n;
}

/* split "a, b, {c, d}" into trimmed arguments; greedy_from >= 0 makes that
 * argument take the rest of the line */
static int split_args(const char *s, char ***out, int greedy_from)
{
    char **args = 0;
    int n = 0, cap = 0;
    const char *p = skipws(s);
    if (!*p) { *out = 0; return 0; }
    for (;;) {
        const char *a = p;
        Buf b;
        xmemset(&b, 0, sizeof(b));
        if (greedy_from >= 0 && n == greedy_from) {
            buf_str(&b, a);
            p = a + xstrlen(a);
        } else {
            p = skipws(p);
            if (*p == '{') {
                int lvl = 0;
                p++;
                while (*p && !(*p == '}' && lvl == 0)) {
                    if (*p == '{') lvl++;
                    if (*p == '}') lvl--;
                    buf_byte(&b, (u8)*p);
                    p++;
                }
                if (*p == '}') p++;
                p = skipws(p);
            } else {
                while (*p && *p != ',') {
                    if (*p == '\'' || *p == '"' || *p == '`') {
                        u64 l = quoted_len(p);
                        buf_put(&b, p, l);
                        p += l;
                        continue;
                    }
                    buf_byte(&b, (u8)*p);
                    p++;
                }
            }
        }
        buf_byte(&b, 0);
        if (n == cap) {
            int nc = cap ? cap * 2 : 8;
            args = (char **)xgrow(args, sizeof(char *) * (u64)cap, sizeof(char *) * (u64)nc);
            cap = nc;
        }
        args[n++] = trim((const char *)b.p, b.len - 1);
        if (*p == ',') { p++; continue; }
        break;
    }
    *out = args;
    return n;
}

static void do_macro_def(const char *rest, int casei, const char *file, int line)
{
    MMac *m = (MMac *)xalloc(sizeof(MMac));
    const char *p = rest, *s;
    s = p;
    while (*p && !is_space((u8)*p)) p++;
    m->name = xstrndup(s, (u64)(p - s));
    m->casei = casei;
    p = skipws(p);
    m->minp = 0;
    while (*p >= '0' && *p <= '9') { m->minp = m->minp * 10 + (*p - '0'); p++; }
    m->maxp = m->minp;
    if (*p == '-') {
        p++;
        if (*p == '*') { m->maxp = 1000000; p++; }
        else {
            m->maxp = 0;
            while (*p >= '0' && *p <= '9') { m->maxp = m->maxp * 10 + (*p - '0'); p++; }
        }
    }
    if (*p == '+') { m->greedy = 1; p++; }
    if (!xstrncasecmp(p, ".nolist", 7)) p += 7;
    p = skipws(p);
    if (*p) m->ndefaults = split_args(p, &m->defaults, -1);
    m->file = file;
    (void)line;
    collect("macro", "imacro", "endmacro", 0, &m->lines, &m->linenos, &m->nlines);
    m->next = mmacs;
    mmacs = m;
}

static MMac *mmac_find(const char *name, u64 nl, int nargs)
{
    MMac *m;
    for (m = mmacs; m; m = m->next) {
        int ok = m->casei ? (xstrlen(m->name) == nl && !xstrncasecmp(m->name, name, nl))
                          : (xstrlen(m->name) == nl && !xstrncmp(m->name, name, nl));
        if (!ok) continue;
        if (nargs < 0) return m;
        if (nargs >= m->minp - 0 && (nargs <= m->maxp || m->greedy)) return m;
        if (nargs < m->minp && m->minp - nargs <= m->ndefaults) return m;
    }
    return 0;
}

static int mmac_exists(const char *name, u64 nl)
{
    return mmac_find(name, nl, -1) != 0;
}

/* a %-directive; returns 1 if handled */
static int do_directive(const char *line, const char *file, int lineno)
{
    char word[32];
    const char *rest;
    if (!directive(line, word, sizeof(word), &rest)) return 0;

    /* conditionals are tracked even while skipping */
    if (!xstrcmp(word, "if") || !xstrcmp(word, "ifdef") || !xstrcmp(word, "ifndef") ||
        !xstrcmp(word, "ifidn") || !xstrcmp(word, "ifidni") || !xstrcmp(word, "ifmacro") ||
        !xstrcmp(word, "ifnidn") || !xstrcmp(word, "ifnidni") || !xstrcmp(word, "ifnmacro") ||
        !xstrcmp(word, "ifempty") || !xstrcmp(word, "ifnempty") || !xstrcmp(word, "ifnum") ||
        !xstrcmp(word, "ifstr") || !xstrcmp(word, "ifid")) {
        int v = 0;
        if (skipping()) { cond_push(0); return 1; }
        if (!xstrcmp(word, "if")) {
            i64 x;
            if (pp_eval(rest, &x) == 0) v = x != 0;
        } else if (!xstrcmp(word, "ifdef") || !xstrcmp(word, "ifndef")) {
            char *nm = trim(rest, xstrlen(rest));
            v = smac_find(nm, xstrlen(nm)) != 0;
            if (word[2] == 'n') v = !v;
        } else if (!xstrcmp(word, "ifmacro") || !xstrcmp(word, "ifnmacro")) {
            const char *p = rest;
            while (*p && !is_space((u8)*p)) p++;
            v = mmac_exists(rest, (u64)(p - rest));
            if (word[2] == 'n') v = !v;
        } else if (!xstrcmp(word, "ifempty") || !xstrcmp(word, "ifnempty")) {
            char *ex = expand_smacros(rest, 0);
            v = *skipws(ex) == 0;
            if (word[2] == 'n') v = !v;
        } else if (!xstrcmp(word, "ifnum") || !xstrcmp(word, "ifstr") || !xstrcmp(word, "ifid")) {
            char *ex = trim(expand_smacros(rest, 0), xstrlen(expand_smacros(rest, 0)));
            if (word[2] == 'n') v = ex[0] >= '0' && ex[0] <= '9';
            else if (word[2] == 's') v = ex[0] == '\'' || ex[0] == '"' || ex[0] == '`';
            else v = is_idstart((u8)ex[0]);
        } else {
            /* %ifidn a, b */
            char **args;
            char *ex = expand_smacros(rest, 0);
            int n = split_args(ex, &args, -1), casei = word[xstrlen(word) - 1] == 'i';
            int neg = word[2] == 'n';
            if (n != 2) as_error("%", word, " needs two arguments");
            else {
                Buf a, b;
                const char *p;
                xmemset(&a, 0, sizeof(a));
                xmemset(&b, 0, sizeof(b));
                for (p = args[0]; *p; p++) if (!is_space((u8)*p)) buf_byte(&a, casei ? xtolower((u8)*p) : (u8)*p);
                for (p = args[1]; *p; p++) if (!is_space((u8)*p)) buf_byte(&b, casei ? xtolower((u8)*p) : (u8)*p);
                v = a.len == b.len && (a.len == 0 || !xmemcmp(a.p, b.p, a.len));
            }
            if (neg) v = !v;
        }
        cond_push(v);
        return 1;
    }
    if (!xstrcmp(word, "elif") || !xstrcmp(word, "elifdef") || !xstrcmp(word, "elifndef") ||
        !xstrcmp(word, "elifmacro") || !xstrcmp(word, "elifnmacro")) {
        int st;
        if (!ncond) { as_error("%", word, " without %if"); return 1; }
        st = cond[ncond - 1];
        if (st == C_TRUE) cond[ncond - 1] = C_DONE;
        else if (st == C_SEEK) {
            int v = 0;
            if (!xstrcmp(word, "elif")) {
                i64 x;
                if (pp_eval(rest, &x) == 0) v = x != 0;
            } else if (!xstrcmp(word, "elifdef") || !xstrcmp(word, "elifndef")) {
                char *nm = trim(rest, xstrlen(rest));
                v = smac_find(nm, xstrlen(nm)) != 0;
                if (word[4] == 'n') v = !v;
            } else {
                const char *p = rest;
                while (*p && !is_space((u8)*p)) p++;
                v = mmac_exists(rest, (u64)(p - rest));
                if (word[4] == 'n') v = !v;
            }
            if (v) cond[ncond - 1] = C_TRUE;
        }
        return 1;
    }
    if (!xstrcmp(word, "else")) {
        if (!ncond) { as_error("%else without %if", "", ""); return 1; }
        if (cond[ncond - 1] == C_TRUE) cond[ncond - 1] = C_DONE;
        else if (cond[ncond - 1] == C_SEEK) cond[ncond - 1] = C_TRUE;
        return 1;
    }
    if (!xstrcmp(word, "endif")) {
        if (!ncond) { as_error("%endif without %if", "", ""); return 1; }
        ncond--;
        return 1;
    }
    if (skipping()) return 1;

    if (!xstrcmp(word, "define") || !xstrcmp(word, "xdefine") || !xstrcmp(word, "idefine") ||
        !xstrcmp(word, "xidefine")) {
        const char *p = rest, *s = rest;
        int np = -1;
        char **params = 0;
        char *body;
        while (is_idchar((u8)*p) || (p == rest && *p == '$')) p++;
        if (p == s) { as_error("%define needs a name", "", ""); return 1; }
        if (*p == '(') {
            const char *q = p + 1;
            while (*q && *q != ')') q++;
            np = split_args(xstrndup(p + 1, (u64)(q - p - 1)), &params, -1);
            if (*q == ')') q++;
            body = trim(q, xstrlen(q));
        } else {
            body = trim(p, xstrlen(p));
        }
        if (word[0] == 'x') body = paste_tokens(expand_smacros(body, 0));
        smac_define(s, (u64)(p - s), np, params, body);
        return 1;
    }
    if (!xstrcmp(word, "undef")) {
        char *nm = trim(rest, xstrlen(rest));
        smac_undef(nm, xstrlen(nm));
        return 1;
    }
    if (!xstrcmp(word, "assign") || !xstrcmp(word, "iassign")) {
        const char *p = rest, *s = rest;
        i64 v;
        char num[32];
        while (is_idchar((u8)*p)) p++;
        if (p == s) { as_error("%assign needs a name", "", ""); return 1; }
        if (pp_eval(p, &v) != 0) return 1;
        smac_define(s, (u64)(p - s), -1, 0, fmt_i64(num, v));
        return 1;
    }
    if (!xstrcmp(word, "macro") || !xstrcmp(word, "imacro")) {
        do_macro_def(rest, word[0] == 'i', file, lineno);
        return 1;
    }
    if (!xstrcmp(word, "endmacro") || !xstrcmp(word, "endm")) {
        as_error("%endmacro without %macro", "", "");
        return 1;
    }
    if (!xstrcmp(word, "rep")) {
        i64 n;
        Reader *r;
        if (pp_eval(rest, &n) != 0) n = 0;
        r = (Reader *)xalloc(sizeof(Reader));
        r->kind = RD_LINES;
        r->is_rep = 1;
        collect("rep", 0, "endrep", "endr", &r->lines, &r->linenos, &r->nlines);
        if (n <= 0) return 1;
        r->reps = (int)(n - 1);
        r->fname = file;
        r->lineno = lineno;
        r->condbase = ncond;
        r->up = rd;
        rd = r;
        return 1;
    }
    if (!xstrcmp(word, "exitrep")) {
        Reader *r = rd;
        while (r && !r->is_rep) r = r->up;
        if (!r) { as_error("%exitrep outside %rep", "", ""); return 1; }
        r->reps = 0;
        r->idx = r->nlines;
        while (rd != r) pop_reader();
        return 1;
    }
    if (!xstrcmp(word, "endrep") || !xstrcmp(word, "endr")) {
        as_error("%endrep without %rep", "", "");
        return 1;
    }
    if (!xstrcmp(word, "include")) {
        char *ex = trim(expand_smacros(rest, 0), xstrlen(expand_smacros(rest, 0)));
        u64 n = xstrlen(ex);
        char *name, *path, *text;
        if (n >= 2 && (ex[0] == '"' || ex[0] == '\'' || ex[0] == '<')) name = xstrndup(ex + 1, n - 2);
        else name = ex;
        path = pp_find_include(name);
        text = path ? read_file(path, 0) : 0;
        if (!text) { as_fatal("unable to open include file `", name, "'"); return 1; }
        push_file(path, text);
        return 1;
    }
    if (!xstrcmp(word, "error") || !xstrcmp(word, "fatal")) {
        char *ex = expand_smacros(rest, 0);
        if (word[0] == 'f') as_fatal(ex, "", "");
        else as_error(ex, "", "");
        return 1;
    }
    if (!xstrcmp(word, "warning")) {
        as_warn(expand_smacros(rest, 0), "", "");
        return 1;
    }
    if (!xstrcmp(word, "line") || !xstrcmp(word, "pragma") || !xstrcmp(word, "clear") ||
        !xstrcmp(word, "use")) {
        return 1;
    }
    as_error("unknown preprocessor directive `%", word, "'");
    return 1;
}

/* nasm implements these directives as standard multi-line macros, so each
 * use takes a macro-local id (align and alignb take two: they call
 * sectalign); counting them keeps the ..@N.label names identical */
static const char *std_dirs[] = {
    "section", "segment", "absolute", "extern", "bits", "use16", "use32", "use64", "global", "static",
    "required", "common", "cpu", "default", "sectalign", "org", "float", 0
};

static void count_std_directive(const char *line)
{
    const char *p = skipws(line), *s;
    u64 n;
    int i;
    if (!is_idstart((u8)*p)) return;
    s = p;
    while (is_idchar((u8)*p)) p++;
    if (*p == ':') {
        p = skipws(p + 1);
        if (!is_idstart((u8)*p)) return;
        s = p;
        while (is_idchar((u8)*p)) p++;
    }
    if (*p && !is_space((u8)*p)) return;
    n = (u64)(p - s);
    if ((n == 5 && !xstrncasecmp(s, "align", 5)) || (n == 6 && !xstrncasecmp(s, "alignb", 6))) {
        unique_ctr += 2;
        return;
    }
    for (i = 0; std_dirs[i]; i++)
        if (xstrlen(std_dirs[i]) == n && !xstrncasecmp(s, std_dirs[i], n)) {
            unique_ctr++;
            return;
        }
}

/* a multi-line macro call: push its expansion; returns 1 if it was one */
static int try_mmacro(char *line, const char *file, int lineno)
{
    const char *p = skipws(line), *s, *labs = 0, *labe = 0;
    MMac *m;
    char **args;
    int nargs, i;
    MacCall *mc;
    Reader *r;
    if (!mmacs || !is_idstart((u8)*p)) return 0;
    s = p;
    while (is_idchar((u8)*p)) p++;
    if (*p == ':') {
        labs = s;
        labe = p + 1;
        p = skipws(p + 1);
        if (!is_idstart((u8)*p)) return 0;
        s = p;
        while (is_idchar((u8)*p)) p++;
    }
    if (*p && !is_space((u8)*p)) return 0;
    if (!mmac_exists(s, (u64)(p - s))) return 0;
    m = mmac_find(s, (u64)(p - s), -1);
    nargs = split_args(p, &args, m->greedy ? m->maxp - 1 : -1);
    m = mmac_find(s, (u64)(p - s), nargs);
    if (!m) {
        as_error("macro `", xstrndup(s, (u64)(p - s)), "' called with the wrong number of parameters");
        return 1;
    }
    if (nargs < m->minp || (nargs < m->maxp && m->ndefaults)) {
        int want = m->maxp < 1000000 ? m->maxp : nargs;
        char **na = (char **)xalloc(sizeof(char *) * (u64)(want + 1));
        for (i = 0; i < nargs; i++) na[i] = args[i];
        for (; i < want; i++) {
            int d = i - m->minp;
            na[i] = (d >= 0 && d < m->ndefaults) ? m->defaults[d] : xstrdup("");
        }
        args = na;
        nargs = want;
    }
    mc = (MacCall *)xalloc(sizeof(MacCall));
    mc->args = args;
    mc->nargs = nargs;
    mc->unique = unique_ctr++;
    r = (Reader *)xalloc(sizeof(Reader));
    r->kind = RD_LINES;
    r->lines = m->lines;
    r->linenos = 0;
    r->nlines = m->nlines;
    r->mc = mc;
    r->fname = file;
    r->lineno = lineno;
    r->condbase = ncond;
    r->up = rd;
    rd = r;
    if (labs) {
        pending = xstrndup(labs, (u64)(labe - labs));
        pending_file = file;
        pending_line = lineno;
    }
    return 1;
}

char *pp_getline(const char **file, int *line)
{
    for (;;) {
        char *s, *ex;
        const char *f = 0;
        int l = 0;
        if (pending) {
            s = pending;
            pending = 0;
            *file = pending_file;
            *line = pending_line;
            as_file = pending_file;
            as_line = pending_line;
            return s;
        }
        if (!rd) {
            if (ncond) { as_error("unterminated %if", "", ""); ncond = 0; }
            return 0;
        }
        s = raw_line(&f, &l);
        if (!s) { pop_reader(); continue; }
        as_file = f;
        as_line = l;
        if (do_directive(s, f, l)) continue;
        if (skipping()) continue;
        ex = paste_tokens(expand_smacros(s, 0));
        if (try_mmacro(ex, f, l)) continue;
        count_std_directive(ex);
        *file = f;
        *line = l;
        return ex;
    }
}
