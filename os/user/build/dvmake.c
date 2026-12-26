/* dvmake.c -- the OS's build tool, the portable core (dvmake.h).
 *
 * Reads a build file (build.dv) and the make files it includes, and runs the
 * build through struct dvm_host: a ring-3 program in the OS since stage 9
 * (user/build/dvbuild.c: `dvmake`, `devios-rebuild`, the self-build; package
 * pkg-build), libc on the PC.  The kernel has no
 * build code.  The built-ins ksyms and panicart do what tools/mksyms.py and
 * tools/art/mkpanicart.py do on the PC, so the OS needs no python.  The
 * built-in dvpatch runs user/build/dvpatch.c, so every host
 * links that file too (hostmake.c includes it and this file.
 *
 * Plain C of the round-start compiler's subset (see dvmake.h): it is part of
 * the toolchain, which an older OS must be able to build. */
#include "dvmake.h"
#include "dvpatch.h"

#define DV_OK       0
#define DV_FAIL     (-1)
#define DV_SETTLED  1           /* ksyms: the table is settled, leave `repeat` */
#define DV_SKIP     2           /* uptodate: skip the rest of this `for` pass */

#define MODE_DV     0           /* a build file */
#define MODE_MAKE   1           /* a Makefile / *.mk: variables only */

#define MAX_DEPTH   32
#define PATH_CAP    1024

/* ------------------------------------------------------------ strings */
static unsigned long s_len(const char *s)
{
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}
static int s_cmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
static int s_ncmp(const char *a, const char *b, unsigned long n)
{
    unsigned long i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}
static void m_copy(void *d, const void *s, unsigned long n)
{
    unsigned char *dd = (unsigned char *)d;
    const unsigned char *ss = (const unsigned char *)s;
    unsigned long i;
    for (i = 0; i < n; i++) dd[i] = ss[i];
}
static int m_cmp(const void *a, const void *b, unsigned long n)
{
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    unsigned long i;
    for (i = 0; i < n; i++) if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}
static void s_copy(char *d, const char *s, unsigned long cap)
{
    unsigned long i = 0;
    if (!cap) return;
    while (s[i] && i + 1 < cap) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static int is_space(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }

/* ------------------------------------------------------------- the build */
struct var {
    char *name;
    char *value;
    int recursive;              /* '=': expanded when used */
    int cmdline;                /* from the command line: the files cannot change it */
};

struct line {
    char *text;                 /* the logical line: continuations joined, comment cut */
    int no;                     /* its first physical line */
    int recipe;                 /* starts with a TAB (make files: a recipe) */
};

struct file {
    char name[256];
    struct line *lines;
    int n;
    char *buf;
    int mode;
};

struct dvm {
    struct dvm_host *h;
    const struct dvm_opts *o;
    struct dvm_result *r;
    struct var *vars;
    int nvars, capvars;
    char cwd[PATH_CAP];
    int depth;
    int oom;
    /* the step being run */
    char step[64];
    int step_line;              /* the line after its `step` in the build file */
    long step_t0;
    int in_step;
    int step_standin;           /* its tools are missing: stand-in lines only */
    int step_failed;            /* a run failed (stand-in mode keeps going) */
    char step_why[256];
    int step_carried;           /* a cache hit: skip the runs, restore outputs */
    int step_out0;              /* the step's first output: the cache holds its own only */
    char step_fp[24];           /* fingerprint of this step's command lines */
    int standin_pass;
    /* stand-ins and carried files: paths, for the outputs' "how" */
    char moved[DVM_MAX_OUTPUTS][128];
    char moved_how[DVM_MAX_OUTPUTS];
    int nmoved;
    struct file *main;
    int skip_steps;             /* `only` given: this step is not it */
};

struct sb {
    char *p;
    unsigned long n, cap;
};

static void *d_alloc(struct dvm *d, unsigned long n)
{
    void *p = d->h->alloc(d->h->ctx, n ? n : 1);
    if (!p) d->oom = 1;
    return p;
}
static void d_free(struct dvm *d, void *p) { if (p) d->h->release(d->h->ctx, p); }

static int sb_grow(struct dvm *d, struct sb *b, unsigned long more)
{
    unsigned long want = b->n + more + 1, cap;
    char *np;
    if (want <= b->cap) return 0;
    cap = b->cap ? b->cap : 64;
    while (cap < want) cap *= 2;
    np = (char *)d_alloc(d, cap);
    if (!np) return -1;
    if (b->p) { m_copy(np, b->p, b->n); d_free(d, b->p); }
    b->p = np;
    b->cap = cap;
    b->p[b->n] = 0;
    return 0;
}
static void sb_addn(struct dvm *d, struct sb *b, const char *s, unsigned long n)
{
    if (sb_grow(d, b, n)) return;
    m_copy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_add(struct dvm *d, struct sb *b, const char *s) { sb_addn(d, b, s, s_len(s)); }
static void sb_addc(struct dvm *d, struct sb *b, char c) { sb_addn(d, b, &c, 1); }
static void sb_addnum(struct dvm *d, struct sb *b, long v)
{
    char t[24];
    int i = 0, neg = v < 0;
    unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
    do { t[i++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) t[i++] = '-';
    while (i) sb_addc(d, b, t[--i]);
}
static void sb_addhex(struct dvm *d, struct sb *b, unsigned long v, int digits)
{
    static const char hx[] = "0123456789abcdef";
    int i;
    for (i = digits - 1; i >= 0; i--) sb_addc(d, b, hx[(v >> (i * 4)) & 15]);
}
static char *sb_take(struct dvm *d, struct sb *b)
{
    if (!b->p) { sb_grow(d, b, 0); }
    return b->p;
}
static void sb_free(struct dvm *d, struct sb *b) { d_free(d, b->p); b->p = 0; b->n = b->cap = 0; }

static char *d_strdup(struct dvm *d, const char *s)
{
    unsigned long n = s_len(s);
    char *p = (char *)d_alloc(d, n + 1);
    if (p) m_copy(p, s, n + 1);
    return p;
}
static char *d_strndup(struct dvm *d, const char *s, unsigned long n)
{
    char *p = (char *)d_alloc(d, n + 1);
    if (p) { m_copy(p, s, n); p[n] = 0; }
    return p;
}

static void logs(struct dvm *d, const char *s) { d->h->log(d->h->ctx, s); }

static int fail(struct dvm *d, const char *what, const char *detail)
{
    struct sb b;
    b.p = 0; b.n = b.cap = 0;
    sb_add(d, &b, what);
    if (detail) sb_add(d, &b, detail);
    s_copy(d->r->reason, b.p ? b.p : "out of memory", sizeof d->r->reason);
    sb_free(d, &b);
    return DV_FAIL;
}

/* "file:line: " in front of a failure */
static int fail_at(struct dvm *d, const struct file *f, int no, const char *what, const char *detail)
{
    struct sb b;
    b.p = 0; b.n = b.cap = 0;
    sb_add(d, &b, f ? f->name : "?");
    sb_addc(d, &b, ':');
    sb_addnum(d, &b, no);
    sb_add(d, &b, ": ");
    sb_add(d, &b, what);
    if (detail) sb_add(d, &b, detail);
    s_copy(d->r->reason, b.p ? b.p : "out of memory", sizeof d->r->reason);
    sb_free(d, &b);
    return DV_FAIL;
}

/* root + "/" + rel, or rel when it is absolute */
static void abs_path(struct dvm *d, const char *base, const char *rel, char *out, unsigned long cap)
{
    unsigned long n;
    if (rel[0] == '/') { s_copy(out, rel, cap); return; }
    s_copy(out, base, cap);
    n = s_len(out);
    if (n + 1 < cap && (n == 0 || out[n - 1] != '/')) { out[n++] = '/'; out[n] = 0; }
    s_copy(out + n, rel, cap - n);
    (void)d;
}
static void root_path(struct dvm *d, const char *rel, char *out, unsigned long cap)
{
    abs_path(d, d->o->root, rel, out, cap);
}

/* ----------------------------------------------------------- variables */
static struct var *var_find(struct dvm *d, const char *name, unsigned long n)
{
    int i;
    for (i = 0; i < d->nvars; i++)
        if (s_len(d->vars[i].name) == n && !s_ncmp(d->vars[i].name, name, n)) return &d->vars[i];
    return 0;
}

static struct var *var_new(struct dvm *d, const char *name, unsigned long n)
{
    struct var *v;
    if (d->nvars == d->capvars) {
        int cap = d->capvars ? d->capvars * 2 : 128;
        struct var *nv = (struct var *)d_alloc(d, (unsigned long)cap * sizeof(struct var));
        if (!nv) return 0;
        if (d->vars) { m_copy(nv, d->vars, (unsigned long)d->nvars * sizeof(struct var)); d_free(d, d->vars); }
        d->vars = nv;
        d->capvars = cap;
    }
    v = &d->vars[d->nvars++];
    v->name = d_strndup(d, name, n);
    v->value = d_strdup(d, "");
    v->recursive = 0;
    v->cmdline = 0;
    return v;
}

static void var_set(struct dvm *d, const char *name, const char *value, int recursive)
{
    struct var *v = var_find(d, name, s_len(name));
    if (!v) v = var_new(d, name, s_len(name));
    if (!v) return;
    d_free(d, v->value);
    v->value = d_strdup(d, value);
    v->recursive = recursive;
}

static int expand(struct dvm *d, const char *s, unsigned long n, struct sb *out);

/* the words of s: pointers into a copy, *count of them (at most max) */
static char **split_words(struct dvm *d, const char *s, int *count)
{
    unsigned long n = s_len(s), i;
    int c = 0, k = 0;
    char *copy, **w;
    for (i = 0; i < n; ) {
        while (i < n && is_space(s[i])) i++;
        if (i >= n) break;
        c++;
        while (i < n && !is_space(s[i])) i++;
    }
    w = (char **)d_alloc(d, (unsigned long)(c + 1) * sizeof(char *) + n + 1);
    if (!w) { *count = 0; return 0; }
    copy = (char *)(w + c + 1);
    m_copy(copy, s, n + 1);
    for (i = 0; i < n; ) {
        while (i < n && is_space(copy[i])) copy[i++] = 0;
        if (i >= n) break;
        w[k++] = copy + i;
        while (i < n && !is_space(copy[i])) i++;
    }
    w[k] = 0;
    *count = k;
    return w;
}

/* ------------------------------------------------------- the file system */
static int glob_match(const char *p, const char *s)
{
    if (!*p) return !*s;
    if (*p == '*') {
        for (;;) {
            if (glob_match(p + 1, s)) return 1;
            if (!*s) return 0;
            s++;
        }
    }
    if (!*s) return 0;
    if (*p == '?' || *p == *s) return glob_match(p + 1, s + 1);
    return 0;
}

static void sort_strs(char **a, int n)
{
    int i, j;
    for (i = 1; i < n; i++) {
        char *x = a[i];
        for (j = i - 1; j >= 0 && s_cmp(a[j], x) > 0; j--) a[j + 1] = a[j];
        a[j + 1] = x;
    }
}

/* the paths matching pattern (relative to the root unless absolute), sorted,
 * appended to out separated by spaces */
static void wildcard(struct dvm *d, const char *pat, struct sb *out, int *first)
{
    char dir[PATH_CAP], full[PATH_CAP], *names = 0, **list;
    const char *slash = 0, *p;
    int i, n, k = 0;
    long mt;
    unsigned long sz;
    for (p = pat; *p; p++) if (*p == '/') slash = p;
    for (p = slash ? slash + 1 : pat; *p; p++) if (*p == '*' || *p == '?') break;
    if (!*p) {
        root_path(d, pat, full, sizeof full);
        if (d->h->stat(d->h->ctx, full, &mt, &sz) > 0) {
            if (!*first) sb_addc(d, out, ' ');
            sb_add(d, out, pat);
            *first = 0;
        }
        return;
    }
    if (slash) {
        unsigned long l = (unsigned long)(slash - pat);
        char rel[PATH_CAP];
        if (l >= sizeof rel) return;
        m_copy(rel, pat, l);
        rel[l] = 0;
        root_path(d, rel, dir, sizeof dir);
    } else {
        s_copy(dir, d->o->root, sizeof dir);
    }
    n = d->h->list_dir(d->h->ctx, dir, &names);
    if (n <= 0 || !names) { d_free(d, names); return; }
    list = (char **)d_alloc(d, (unsigned long)n * sizeof(char *));
    if (!list) { d_free(d, names); return; }
    for (p = names, i = 0; *p && i < n; p += s_len(p) + 1, i++)
        if (p[0] != '.' && glob_match(slash ? slash + 1 : pat, p)) list[k++] = (char *)p;
    sort_strs(list, k);
    for (i = 0; i < k; i++) {
        if (!*first) sb_addc(d, out, ' ');
        if (slash) sb_addn(d, out, pat, (unsigned long)(slash - pat) + 1);
        sb_add(d, out, list[i]);
        *first = 0;
    }
    d_free(d, list);
    d_free(d, names);
}

/* --------------------------------------------------------------- expand */
/* the end of a $( ... ) starting at s[i] == open */
static unsigned long match_paren(const char *s, unsigned long n, unsigned long i)
{
    char open = s[i], close = open == '(' ? ')' : '}';
    int depth = 0;
    for (; i < n; i++) {
        if (s[i] == open) depth++;
        else if (s[i] == close && --depth == 0) return i;
    }
    return n;
}

/* split a function's raw arguments at top-level commas (at most max: the
 * last takes the rest) */
static int split_args(const char *s, unsigned long n, int max, unsigned long *st, unsigned long *en)
{
    int k = 0, depth = 0;
    unsigned long i, start = 0;
    for (i = 0; i < n; i++) {
        if (s[i] == '(' || s[i] == '{') depth++;
        else if (s[i] == ')' || s[i] == '}') depth--;
        else if (s[i] == ',' && depth == 0 && k < max - 1) {
            st[k] = start; en[k] = i; k++;
            start = i + 1;
        }
    }
    st[k] = start; en[k] = n; k++;
    return k;
}

/* expand a piece into a fresh string */
static char *expand_str(struct dvm *d, const char *s, unsigned long n)
{
    struct sb b;
    b.p = 0; b.n = b.cap = 0;
    expand(d, s, n, &b);
    return sb_take(d, &b);
}

/* % pattern matching: 1 and the stem in *stem, its length in *stemlen */
static int pat_match(const char *pat, const char *w, const char **stem, unsigned long *stemlen)
{
    const char *pc = pat;
    unsigned long pl = s_len(pat), wl = s_len(w), pre, suf;
    while (*pc && *pc != '%') pc++;
    if (!*pc) return !s_cmp(pat, w);
    pre = (unsigned long)(pc - pat);
    suf = pl - pre - 1;
    if (wl < pre + suf) return 0;
    if (s_ncmp(pat, w, pre) || s_ncmp(pc + 1, w + wl - suf, suf + 1)) return 0;
    if (stem) { *stem = w + pre; *stemlen = wl - pre - suf; }
    return 1;
}

static void add_word(struct dvm *d, struct sb *out, int *first, const char *w, unsigned long n)
{
    if (!*first) sb_addc(d, out, ' ');
    sb_addn(d, out, w, n);
    *first = 0;
}

static void subst_pat(struct dvm *d, struct sb *out, const char *repl, const char *stem, unsigned long sl)
{
    const char *r;
    for (r = repl; *r; r++) {
        if (*r == '%') { sb_addn(d, out, stem, sl); continue; }
        sb_addc(d, out, *r);
    }
}

/* make's functions; 1 when name is one */
static int call_function(struct dvm *d, const char *name, unsigned long nl, const char *a, unsigned long an,
                         struct sb *out)
{
    unsigned long st[3], en[3];
    int k, i, nw, first = 1;
    char *x, *y, *z, **w;
    if (nl == 5 && !s_ncmp(name, "shell", 5)) return 1;
    if (nl == 8 && !s_ncmp(name, "wildcard", 8)) {
        x = expand_str(d, a, an);
        w = split_words(d, x ? x : "", &nw);
        for (i = 0; i < nw; i++) wildcard(d, w[i], out, &first);
        d_free(d, w); d_free(d, x);
        return 1;
    }
    if ((nl == 4 && !s_ncmp(name, "sort", 4)) || (nl == 5 && !s_ncmp(name, "strip", 5))) {
        int sort = nl == 4;
        x = expand_str(d, a, an);
        w = split_words(d, x ? x : "", &nw);
        if (sort) sort_strs(w, nw);
        for (i = 0; i < nw; i++) {
            if (sort && i && !s_cmp(w[i], w[i - 1])) continue;
            add_word(d, out, &first, w[i], s_len(w[i]));
        }
        d_free(d, w); d_free(d, x);
        return 1;
    }
    if ((nl == 9 && !s_ncmp(name, "firstword", 9)) || (nl == 5 && !s_ncmp(name, "words", 5)) ||
        (nl == 6 && !s_ncmp(name, "notdir", 6)) || (nl == 8 && !s_ncmp(name, "basename", 8)) ||
        (nl == 3 && !s_ncmp(name, "dir", 3))) {
        x = expand_str(d, a, an);
        w = split_words(d, x ? x : "", &nw);
        if (name[0] == 'f') { if (nw) add_word(d, out, &first, w[0], s_len(w[0])); }
        else if (name[0] == 'w') sb_addnum(d, out, nw);
        else for (i = 0; i < nw; i++) {
            const char *s = w[i], *sl = 0, *dot = 0, *p;
            for (p = s; *p; p++) { if (*p == '/') { sl = p; dot = 0; } else if (*p == '.') dot = p; }
            if (name[0] == 'n') add_word(d, out, &first, sl ? sl + 1 : s, s_len(sl ? sl + 1 : s));
            else if (name[0] == 'b') add_word(d, out, &first, s, dot ? (unsigned long)(dot - s) : s_len(s));
            else if (sl) add_word(d, out, &first, s, (unsigned long)(sl - s) + 1);
            else add_word(d, out, &first, "./", 2);
        }
        d_free(d, w); d_free(d, x);
        return 1;
    }
    if (nl == 7 && !s_ncmp(name, "foreach", 7)) {
        struct var *v;
        char *old = 0;
        int oldrec = 0, had;
        if (split_args(a, an, 3, st, en) != 3) return 1;
        x = expand_str(d, a + st[0], en[0] - st[0]);
        y = expand_str(d, a + st[1], en[1] - st[1]);
        if (!x || !y) { d_free(d, x); d_free(d, y); return 1; }
        w = split_words(d, y, &nw);
        v = var_find(d, x, s_len(x));
        had = v != 0;
        if (v) { old = d_strdup(d, v->value); oldrec = v->recursive; }
        for (i = 0; i < nw; i++) {
            struct sb t;
            t.p = 0; t.n = t.cap = 0;
            var_set(d, x, w[i], 0);
            expand(d, a + st[2], en[2] - st[2], &t);
            if (t.n) add_word(d, out, &first, t.p, t.n);
            sb_free(d, &t);
        }
        if (had) { var_set(d, x, old ? old : "", oldrec); d_free(d, old); }
        else { v = var_find(d, x, s_len(x)); if (v) { d_free(d, v->value); v->value = d_strdup(d, ""); } }
        d_free(d, w); d_free(d, x); d_free(d, y);
        return 1;
    }
    if (nl == 2 && !s_ncmp(name, "if", 2)) {
        int has;
        k = split_args(a, an, 3, st, en);
        x = expand_str(d, a + st[0], en[0] - st[0]);
        has = 0;
        if (x) { char *p; for (p = x; *p; p++) if (!is_space(*p)) has = 1; }
        d_free(d, x);
        if (has && k >= 2) expand(d, a + st[1], en[1] - st[1], out);
        else if (!has && k >= 3) expand(d, a + st[2], en[2] - st[2], out);
        return 1;
    }
    if ((nl == 6 && !s_ncmp(name, "filter", 6)) || (nl == 10 && !s_ncmp(name, "filter-out", 10))) {
        int out_ = nl == 10, nps, j;
        char **ps;
        if (split_args(a, an, 2, st, en) != 2) return 1;
        x = expand_str(d, a + st[0], en[0] - st[0]);
        y = expand_str(d, a + st[1], en[1] - st[1]);
        ps = split_words(d, x ? x : "", &nps);
        w = split_words(d, y ? y : "", &nw);
        for (i = 0; i < nw; i++) {
            int m = 0;
            for (j = 0; j < nps && !m; j++) m = pat_match(ps[j], w[i], 0, 0);
            if (m != out_) add_word(d, out, &first, w[i], s_len(w[i]));
        }
        d_free(d, ps); d_free(d, w); d_free(d, x); d_free(d, y);
        return 1;
    }
    if ((nl == 9 && !s_ncmp(name, "addprefix", 9)) || (nl == 9 && !s_ncmp(name, "addsuffix", 9))) {
        int pre = name[3] == 'p';
        if (split_args(a, an, 2, st, en) != 2) return 1;
        x = expand_str(d, a + st[0], en[0] - st[0]);
        y = expand_str(d, a + st[1], en[1] - st[1]);
        w = split_words(d, y ? y : "", &nw);
        for (i = 0; i < nw; i++) {
            if (!first) sb_addc(d, out, ' ');
            first = 0;
            if (pre) { sb_add(d, out, x ? x : ""); sb_add(d, out, w[i]); }
            else { sb_add(d, out, w[i]); sb_add(d, out, x ? x : ""); }
        }
        d_free(d, w); d_free(d, x); d_free(d, y);
        return 1;
    }
    if (nl == 8 && !s_ncmp(name, "patsubst", 8)) {
        if (split_args(a, an, 3, st, en) != 3) return 1;
        x = expand_str(d, a + st[0], en[0] - st[0]);
        y = expand_str(d, a + st[1], en[1] - st[1]);
        z = expand_str(d, a + st[2], en[2] - st[2]);
        w = split_words(d, z ? z : "", &nw);
        for (i = 0; i < nw; i++) {
            const char *stem;
            unsigned long sl;
            if (!first) sb_addc(d, out, ' ');
            first = 0;
            if (x && y && pat_match(x, w[i], &stem, &sl)) {
                const char *pc = x;
                while (*pc && *pc != '%') pc++;
                if (*pc) subst_pat(d, out, y, stem, sl);
                else sb_add(d, out, y);
            } else sb_add(d, out, w[i]);
        }
        d_free(d, w); d_free(d, x); d_free(d, y); d_free(d, z);
        return 1;
    }
    if (nl == 5 && !s_ncmp(name, "subst", 5)) {
        unsigned long fl, j;
        if (split_args(a, an, 3, st, en) != 3) return 1;
        x = expand_str(d, a + st[0], en[0] - st[0]);
        y = expand_str(d, a + st[1], en[1] - st[1]);
        z = expand_str(d, a + st[2], en[2] - st[2]);
        if (x && y && z) {
            fl = s_len(x);
            for (j = 0; z[j]; ) {
                if (fl && !s_ncmp(z + j, x, fl)) { sb_add(d, out, y); j += fl; }
                else sb_addc(d, out, z[j++]);
            }
        }
        d_free(d, x); d_free(d, y); d_free(d, z);
        return 1;
    }
    return 0;
}

/* the value of a variable reference ("NAME" or "NAME:a=b") */
static void ref_var(struct dvm *d, const char *ref, struct sb *out)
{
    const char *colon = 0, *eq = 0, *p;
    struct var *v;
    unsigned long nl;
    for (p = ref; *p; p++) {
        if (*p == ':' && !colon) colon = p;
        else if (*p == '=' && colon && !eq) eq = p;
    }
    nl = colon && eq ? (unsigned long)(colon - ref) : s_len(ref);
    v = var_find(d, ref, nl);
    if (!v) return;
    if (!(colon && eq)) {
        if (v->recursive) expand(d, v->value, s_len(v->value), out);
        else sb_add(d, out, v->value);
        return;
    }
    {
        char *val, **w, *from, *to;
        int nw, i, first = 1;
        from = d_strndup(d, colon + 1, (unsigned long)(eq - colon - 1));
        to = d_strdup(d, eq + 1);
        val = v->recursive ? expand_str(d, v->value, s_len(v->value)) : d_strdup(d, v->value);
        w = split_words(d, val ? val : "", &nw);
        for (i = 0; i < nw && from && to; i++) {
            const char *pc = from;
            unsigned long fl = s_len(from), wl = s_len(w[i]);
            while (*pc && *pc != '%') pc++;
            if (!first) sb_addc(d, out, ' ');
            first = 0;
            if (*pc) {
                const char *stem;
                unsigned long sl;
                if (pat_match(from, w[i], &stem, &sl)) subst_pat(d, out, to, stem, sl);
                else sb_add(d, out, w[i]);
            } else if (wl >= fl && !s_cmp(w[i] + wl - fl, from)) {
                sb_addn(d, out, w[i], wl - fl);
                sb_add(d, out, to);
            } else sb_add(d, out, w[i]);
        }
        d_free(d, w); d_free(d, val); d_free(d, from); d_free(d, to);
    }
}

static int expand(struct dvm *d, const char *s, unsigned long n, struct sb *out)
{
    unsigned long i;
    if (++d->depth > MAX_DEPTH * 4) { d->depth--; return -1; }
    for (i = 0; i < n; i++) {
        if (s[i] != '$' || i + 1 >= n) { sb_addc(d, out, s[i]); continue; }
        if (s[i + 1] == '$') { sb_addc(d, out, '$'); i++; continue; }
        if (s[i + 1] == '(' || s[i + 1] == '{') {
            unsigned long e = match_paren(s, n, i + 1), b = i + 2, k = b;
            while (k < e && s[k] >= 'a' && s[k] <= 'z') k++;
            while (k < e && s[k] == '-') { k++; while (k < e && s[k] >= 'a' && s[k] <= 'z') k++; }
            if (k < e && k > b && (s[k] == ' ' || s[k] == '\t')) {
                unsigned long a = k + 1;
                while (a < e && (s[a] == ' ' || s[a] == '\t')) a++;
                if (call_function(d, s + b, k - b, s + a, e - a, out)) { i = e; continue; }
            }
            {
                char *ref = expand_str(d, s + b, e - b);
                if (ref) ref_var(d, ref, out);
                d_free(d, ref);
            }
            i = e;
            continue;
        }
        {
            char one[2];
            one[0] = s[i + 1]; one[1] = 0;
            ref_var(d, one, out);
            i++;
        }
    }
    d->depth--;
    return 0;
}

/* ------------------------------------------------------------- reading */
static struct file *read_build_file(struct dvm *d, const char *rel, int mode)
{
    char path[PATH_CAP];
    char *data = 0;
    unsigned long len = 0, i;
    struct file *f;
    int no = 1, nl = 0, cap = 0;
    root_path(d, rel, path, sizeof path);
    if (d->h->read_file(d->h->ctx, path, &data, &len) < 0 || !data) return 0;
    f = (struct file *)d_alloc(d, sizeof(struct file));
    if (!f) { d_free(d, data); return 0; }
    s_copy(f->name, rel, sizeof f->name);
    f->buf = data;
    f->mode = mode;
    for (i = 0; i < len; i++) if (data[i] == '\n') cap++;
    cap += 2;
    f->lines = (struct line *)d_alloc(d, (unsigned long)cap * sizeof(struct line));
    if (!f->lines) return f;
    /* join continuations in place: each logical line becomes a NUL-ended
     * string inside data */
    for (i = 0; i < len; ) {
        unsigned long st = i, w = i;
        int first_no = no, recipe = data[i] == '\t';
        for (;;) {
            unsigned long e = i, bs = 0;
            while (e < len && data[e] != '\n') e++;
            /* copy data[i..e) to w */
            while (i < e) data[w++] = data[i++];
            while (bs < w - st && data[w - 1 - bs] == '\\') bs++;
            if (e < len) { i = e + 1; no++; } else i = e;
            if ((bs & 1) && i <= len && e < len) {
                w--;                    /* drop the backslash */
                while (w > st && (data[w - 1] == ' ' || data[w - 1] == '\t')) w--;
                data[w++] = ' ';
                while (i < len && (data[i] == ' ' || data[i] == '\t')) i++;
                continue;
            }
            break;
        }
        data[w] = 0;
        /* the comment */
        {
            unsigned long k;
            for (k = st; k < w; k++)
                if (data[k] == '#' && (k == st || data[k - 1] != '\\')) { data[k] = 0; break; }
        }
        if (nl < cap) {
            f->lines[nl].text = data + st;
            f->lines[nl].no = first_no;
            f->lines[nl].recipe = recipe;
            nl++;
        }
    }
    f->n = nl;
    return f;
}

static void free_file(struct dvm *d, struct file *f)
{
    if (!f) return;
    d_free(d, f->lines);
    d_free(d, f->buf);
    d_free(d, f);
}

/* the first word of s: its length; *rest after the blanks behind it */
static unsigned long first_word(const char *s, const char **rest)
{
    unsigned long n = 0;
    while (s[n] && !is_space(s[n])) n++;
    if (rest) { const char *r = s + n; while (*r && is_space(*r)) r++; *rest = r; }
    return n;
}

static const char *skip_space(const char *s) { while (*s && is_space(*s)) s++; return s; }

/* an assignment?  1 with the name, op and value filled */
static int parse_assign(const char *s, const char **name, unsigned long *nlen, char *op, const char **value)
{
    const char *p = s, *e;
    int depth = 0;
    for (; *p; p++) {
        if (*p == '$' && (p[1] == '(' || p[1] == '{')) { depth++; p++; continue; }
        if ((*p == ')' || *p == '}') && depth) { depth--; continue; }
        if (depth) continue;
        if (*p == '=') break;
        if (*p == ':' && p[1] == '=') break;
        if (*p == ':' && p[1] == ':' && p[2] == '=') break;
        if (*p == ':') return 0;            /* a rule */
    }
    if (!*p) return 0;
    e = p;
    if (*p == ':') { *op = ':'; p += p[1] == ':' ? 3 : 2; }
    else if (e > s && (e[-1] == '+' || e[-1] == '?' || e[-1] == '!')) { *op = e[-1]; e--; p++; }
    else { *op = '='; p++; }
    while (e > s && is_space(e[-1])) e--;
    *name = s;
    *nlen = (unsigned long)(e - s);
    if (!*nlen) return 0;
    {
        unsigned long k;
        for (k = 0; k < *nlen; k++) if (is_space(s[k])) return 0;   /* "override X = 1" etc. */
    }
    *value = skip_space(p);
    return 1;
}

static void do_assign(struct dvm *d, const char *name, unsigned long nl, char op, const char *value, int cmdline)
{
    struct var *v = var_find(d, name, nl);
    if (v && v->cmdline && !cmdline) return;
    if (op == '?' && v) return;
    if (op == '!') op = ':', value = "";        /* != runs a shell: nothing here */
    if (!v) v = var_new(d, name, nl);
    if (!v) return;
    v->cmdline = cmdline;
    if (op == '+') {
        struct sb b;
        b.p = 0; b.n = b.cap = 0;
        sb_add(d, &b, v->value);
        if (b.n) sb_addc(d, &b, ' ');
        if (v->recursive) sb_add(d, &b, value);
        else {
            expand(d, value, s_len(value), &b);
            v = var_find(d, name, nl);          /* a foreach in it may have made a variable: the list can have moved */
        }
        d_free(d, v->value);
        v->value = sb_take(d, &b);
        return;
    }
    if (op == ':') {
        char *x = expand_str(d, value, s_len(value));      /* first: it may name the variable itself, or move the list */
        v = var_find(d, name, nl);
        d_free(d, v->value);
        v->value = x;
        v->recursive = 0;
    } else { d_free(d, v->value); v->value = d_strdup(d, value); v->recursive = 1; }
}

/* "ifeq (a,b)" / "ifeq 'a' 'b'": 1 when equal */
static int cond_eq(struct dvm *d, const char *args)
{
    char *x = 0, *y = 0;
    int eq = 0;
    args = skip_space(args);
    if (*args == '(') {
        unsigned long n = s_len(args), e = match_paren(args, n, 0), st[2], en[2];
        if (split_args(args + 1, e - 1, 2, st, en) == 2) {
            x = expand_str(d, args + 1 + st[0], en[0] - st[0]);
            y = expand_str(d, args + 1 + st[1], en[1] - st[1]);
        }
    } else if (*args == '"' || *args == '\'') {
        char q = *args;
        const char *a = args + 1, *ae = a, *b, *be;
        while (*ae && *ae != q) ae++;
        b = skip_space(*ae ? ae + 1 : ae);
        if (*b == '"' || *b == '\'') {
            char q2 = *b;
            b++;
            be = b;
            while (*be && *be != q2) be++;
            x = expand_str(d, a, (unsigned long)(ae - a));
            y = expand_str(d, b, (unsigned long)(be - b));
        }
    }
    if (x && y) {
        /* make strips the blanks around each argument */
        char *xs = x, *ys = y, *xe, *ye;
        while (is_space(*xs)) xs++;
        while (is_space(*ys)) ys++;
        xe = xs + s_len(xs); ye = ys + s_len(ys);
        while (xe > xs && is_space(xe[-1])) *--xe = 0;
        while (ye > ys && is_space(ye[-1])) *--ye = 0;
        eq = !s_cmp(xs, ys);
    }
    d_free(d, x); d_free(d, y);
    return eq;
}

/* ------------------------------------------------------------- running */
static int exec_lines(struct dvm *d, struct file *f, int from, int to, int top);

static int is_word(const char *s, unsigned long n, const char *w)
{
    return s_len(w) == n && !s_ncmp(s, w, n);
}

/* top: the include line is at the top level of its file (no loop, no conditional),
 * so the included build file may have steps of its own (build.dv includes ports/ports.dv).  Such a
 * step has no stand-in pass. */
static int include_files(struct dvm *d, const char *args, int must, int top)
{
    char *x = expand_str(d, args, s_len(args)), **w, **paths;
    int nw, i, rc = DV_OK;
    struct sb all;
    all.p = 0; all.n = all.cap = 0;
    w = split_words(d, x ? x : "", &nw);
    for (i = 0; i < nw; i++) {
        int first = all.n == 0;
        unsigned long before = all.n;
        wildcard(d, w[i], &all, &first);
        if (all.n == before && must) {
            const char *p;
            int pat = 0;
            for (p = w[i]; *p; p++) if (*p == '*' || *p == '?') pat = 1;
            if (!pat) { rc = fail(d, "no such build file: ", w[i]); break; }
        }
    }
    if (rc == DV_OK && all.p) {
        int np;
        paths = split_words(d, all.p, &np);
        for (i = 0; i < np && rc == DV_OK; i++) {
            unsigned long l = s_len(paths[i]);
            int mode = l > 3 && !s_cmp(paths[i] + l - 3, ".dv") ? MODE_DV : MODE_MAKE;
            struct file *inc = read_build_file(d, paths[i], mode);
            if (!inc) { if (must) rc = fail(d, "cannot read ", paths[i]); continue; }
            if (d->depth >= MAX_DEPTH) { free_file(d, inc); rc = fail(d, "includes nest too deep: ", paths[i]); break; }
            d->depth++;
            rc = exec_lines(d, inc, 0, inc->n, top && mode == MODE_DV);
            d->depth--;
            free_file(d, inc);
        }
        d_free(d, paths);
    }
    sb_free(d, &all);
    d_free(d, w);
    d_free(d, x);
    return rc;
}

static void log2s(struct dvm *d, const char *a, const char *b)
{
    struct sb t;
    t.p = 0; t.n = t.cap = 0;
    sb_add(d, &t, a);
    sb_add(d, &t, b);
    logs(d, t.p ? t.p : a);
    sb_free(d, &t);
}

/* room for more outputs: double the lists */
static int grow_outputs(struct dvm *d)
{
    struct dvm_result *r = d->r;
    int nc = r->outcap ? r->outcap * 2 : 256, i;
    char (*repo)[DVM_OUT_PATH], (*disk)[DVM_OUT_PATH], *how;
    if (nc > DVM_MAX_ALL_OUTPUTS) nc = DVM_MAX_ALL_OUTPUTS;
    repo = (char (*)[DVM_OUT_PATH])d->h->alloc(d->h->ctx, (unsigned long)nc * DVM_OUT_PATH);
    disk = (char (*)[DVM_OUT_PATH])d->h->alloc(d->h->ctx, (unsigned long)nc * DVM_OUT_PATH);
    how = (char *)d->h->alloc(d->h->ctx, (unsigned long)nc);
    if (!repo || !disk || !how) {
        if (repo) d->h->release(d->h->ctx, repo);
        if (disk) d->h->release(d->h->ctx, disk);
        if (how) d->h->release(d->h->ctx, how);
        return -1;
    }
    for (i = 0; i < r->noutputs; i++) {
        s_copy(repo[i], r->out_repo[i], DVM_OUT_PATH);
        s_copy(disk[i], r->out_disk[i], DVM_OUT_PATH);
        how[i] = r->out_how[i];
    }
    if (r->out_repo) d->h->release(d->h->ctx, r->out_repo);
    if (r->out_disk) d->h->release(d->h->ctx, r->out_disk);
    if (r->out_how) d->h->release(d->h->ctx, r->out_how);
    r->out_repo = repo;
    r->out_disk = disk;
    r->out_how = how;
    r->outcap = nc;
    return 0;
}

static void note_moved(struct dvm *d, const char *to, char how)
{
    int i;
    for (i = 0; i < d->r->noutputs; i++) if (!s_cmp(d->r->out_repo[i], to)) d->r->out_how[i] = how;
    for (i = 0; i < d->nmoved; i++) if (!s_cmp(d->moved[i], to)) { d->moved_how[i] = how; return; }
    if (d->nmoved < DVM_MAX_OUTPUTS) {
        s_copy(d->moved[d->nmoved], to, sizeof d->moved[0]);
        d->moved_how[d->nmoved++] = how;
    }
}

static int copy_file(struct dvm *d, const char *from, const char *to)
{
    char a[PATH_CAP], b[PATH_CAP], *data = 0;
    unsigned long len = 0;
    int rc;
    abs_path(d, d->cwd, from, a, sizeof a);
    abs_path(d, d->cwd, to, b, sizeof b);
    if (d->h->read_file(d->h->ctx, a, &data, &len) < 0 || !data) return fail(d, "cannot read ", a);
    {
        /* its directory */
        char dir[PATH_CAP];
        unsigned long k;
        s_copy(dir, b, sizeof dir);
        for (k = s_len(dir); k > 0 && dir[k - 1] != '/'; k--) ;
        if (k > 1) { dir[k - 1] = 0; d->h->mkdir_p(d->h->ctx, dir); }
    }
    rc = d->h->write_file(d->h->ctx, b, data, len, 0);
    d_free(d, data);
    return rc < 0 ? fail(d, "cannot write ", b) : DV_OK;
}

static int builtin_ksyms(struct dvm *d, int argc, char **argv);
static int builtin_panicart(struct dvm *d, int argc, char **argv);
static int builtin_kmax(struct dvm *d, int argc, char **argv);
static int builtin_kabi(struct dvm *d, int argc, char **argv);
static int builtin_elf2bin(struct dvm *d, int argc, char **argv);
static int builtin_packages(struct dvm *d, int argc, char **argv);
static int builtin_tar(struct dvm *d, int argc, char **argv);
static int builtin_dvpatch(struct dvm *d, int argc, char **argv);

/* declare an output (REPO path, DISK path or "-"): the `output` statement,
 * and built-ins whose outputs exist only sometimes (dvpatch's patch) */
static int add_output(struct dvm *d, const char *repo, const char *disk)
{
    struct dvm_result *r = d->r;
    int k;
    char how = 'b';
    for (k = 0; k < d->nmoved; k++) if (!s_cmp(d->moved[k], repo)) how = d->moved_how[k];
    for (k = 0; k < r->noutputs; k++) if (!s_cmp(r->out_repo[k], repo)) break;
    if (k == r->noutputs) {
        /* the output arrays grow: the ports install thousands of files */
        if (k >= DVM_MAX_ALL_OUTPUTS) return fail(d, "too many outputs", 0);
        if (k >= r->outcap && grow_outputs(d) < 0) return fail(d, "out of memory for the outputs", 0);
        r->noutputs++;
    }
    s_copy(r->out_repo[k], repo, sizeof r->out_repo[0]);
    s_copy(r->out_disk[k], disk, sizeof r->out_disk[0]);
    r->out_how[k] = how;
    return DV_OK;
}

/* run a program: the exit status, or < 0 */
static int run_prog(struct dvm *d, int argc, char **argv)
{
    struct sb cmd;
    int i, st;
    cmd.p = 0; cmd.n = cmd.cap = 0;
    sb_add(d, &cmd, "+ ");
    for (i = 0; i < argc; i++) { if (i) sb_addc(d, &cmd, ' '); sb_add(d, &cmd, argv[i]); }
    logs(d, cmd.p ? cmd.p : "+ ?");
    sb_free(d, &cmd);
    if (d->o->dry_run) return 0;
    d->r->runs++;
    st = d->h->run(d->h->ctx, d->cwd, argc, argv);
    if (st) d->r->run_failures++;
    return st;
}

/* ------------------------------------------- parallel loops */
static const struct dvm_par *g_par;

void dvm_set_par(const struct dvm_par *p) { g_par = p; }

#define PAR_MAX_CMDS 8          /* `run` lines in one pass of a parallel loop */
#define PAR_MAX_SLOTS 256

/* a loop body of only `uptodate` and `run` lines can run its passes at once */
static int par_body(struct file *f, int from, int to)
{
    int i, runs = 0;
    for (i = from; i < to; i++) {
        const char *t = skip_space(f->lines[i].text);
        unsigned long wl;
        if (!*t) continue;
        wl = first_word(t, 0);
        if (is_word(t, wl, "run")) runs++;
        else if (!is_word(t, wl, "uptodate")) return 0;
    }
    return runs > 0 && runs <= PAR_MAX_CMDS;
}

struct par_run {                /* a job that runs: its tag and its program's name */
    long tag;
    char prog[64];
};

static void par_failed(struct dvm *d, const char *prog, int st, int *rc)
{
    struct sb t;
    t.p = 0; t.n = t.cap = 0;
    d->r->run_failures++;
    sb_add(d, &t, prog);
    if (st < 0) sb_add(d, &t, " could not start");
    else { sb_add(d, &t, " exited with "); sb_addnum(d, &t, st); }
    if (*rc == DV_OK) *rc = fail(d, t.p ? t.p : "a run failed", 0);
    sb_free(d, &t);
}

static int par_wait_one(struct dvm *d, struct par_run *run, int *nrun, int *rc)
{
    long tag = -1;
    int st = 0, k;
    if (g_par->wait(g_par->ctx, &tag, &st) < 0) return -1;
    for (k = 0; k < *nrun; k++) {
        if (run[k].tag != tag) continue;
        if (st) par_failed(d, run[k].prog, st, rc);
        run[k] = run[--*nrun];
        return 0;
    }
    return 0;
}

/* `for VAR in ITEMS` with a par_body: each pass's `uptodate` is decided here,
 * its runs go to the host as one job; a failed job fails the step once the
 * running ones have ended (as one program at a time, the step stops there) */
static int par_for(struct dvm *d, struct file *f, int from, int to, const char *var, char **items, int n)
{
    struct par_run *run;
    int nrun = 0, slots = g_par->slots, rc = DV_OK, k, i;
    if (slots > PAR_MAX_SLOTS) slots = PAR_MAX_SLOTS;
    run = (struct par_run *)d_alloc(d, sizeof(struct par_run) * (unsigned long)slots);
    if (!run) return fail(d, "out of memory", 0);
    for (k = 0; k < n && rc == DV_OK; k++) {
        char **cmd[PAR_MAX_CMDS];
        int cargc[PAR_MAX_CMDS], ncmd = 0, skip = 0;
        if (d->h->interrupted(d->h->ctx)) { rc = fail(d, "interrupted", 0); break; }
        var_set(d, var, items[k], 0);
        for (i = from; i < to && !skip && rc == DV_OK; i++) {
            const char *t = skip_space(f->lines[i].text), *rest;
            unsigned long wl;
            char *x, **w;
            int argc;
            if (!*t) continue;
            wl = first_word(t, &rest);
            x = expand_str(d, rest, s_len(rest));
            if (!x) { rc = DV_FAIL; break; }
            w = split_words(d, x, &argc);
            d_free(d, x);
            if (!w) { rc = fail(d, "out of memory", 0); break; }
            if (is_word(t, wl, "uptodate")) {
                long mo, mi;
                unsigned long sz;
                char p[PATH_CAP];
                if (argc >= 2) {
                    abs_path(d, d->cwd, w[0], p, sizeof p);
                    if (d->h->stat(d->h->ctx, p, &mo, &sz) == 1) {
                        int j;
                        skip = 1;
                        for (j = 1; j < argc && skip; j++) {
                            abs_path(d, d->cwd, w[j], p, sizeof p);
                            if (d->h->stat(d->h->ctx, p, &mi, &sz) <= 0 || mi >= mo) skip = 0;
                        }
                    }
                }
                d_free(d, w);
            } else if (!argc) {
                d_free(d, w);
                rc = fail_at(d, f, f->lines[i].no, "run what?", 0);
            } else {
                struct sb c;
                int j;
                c.p = 0; c.n = c.cap = 0;
                sb_add(d, &c, "+ ");
                for (j = 0; j < argc; j++) { if (j) sb_addc(d, &c, ' '); sb_add(d, &c, w[j]); }
                logs(d, c.p ? c.p : "+ ?");
                sb_free(d, &c);
                d->r->runs++;
                cmd[ncmd] = w;
                cargc[ncmd++] = argc;
            }
        }
        if (rc == DV_OK && ncmd) {
            while (nrun >= slots && rc == DV_OK)
                if (par_wait_one(d, run, &nrun, &rc) < 0) nrun = 0;
            if (rc == DV_OK) {
                if (g_par->start(g_par->ctx, (long)k, d->cwd, ncmd, cargc, cmd) == 0) {
                    run[nrun].tag = (long)k;
                    s_copy(run[nrun].prog, cmd[0][0], sizeof run[nrun].prog);
                    nrun++;
                } else {
                    for (i = 0; i < ncmd && rc == DV_OK; i++) {
                        int st = d->h->run(d->h->ctx, d->cwd, cargc[i], cmd[i]);
                        if (st) par_failed(d, cmd[i][0], st, &rc);
                    }
                }
            }
        }
        for (i = 0; i < ncmd; i++) d_free(d, cmd[i]);
    }
    while (nrun > 0)
        if (par_wait_one(d, run, &nrun, &rc) < 0) break;
    d_free(d, run);
    return rc;
}

static void step_reason(struct dvm *d, const char *a, const char *b, long n)
{
    struct sb t;
    t.p = 0; t.n = t.cap = 0;
    sb_add(d, &t, a);
    if (b) sb_add(d, &t, b);
    if (n >= 0) sb_addnum(d, &t, n);
    if (!d->step_why[0]) s_copy(d->step_why, t.p ? t.p : a, sizeof d->step_why);
    sb_free(d, &t);
}

/* one directive or built-in of a build file */
/* who reads along: every statement with its words, as it is about to be done */
static const struct dvm_watch *g_watch;
void dvm_set_watch(const struct dvm_watch *w) { g_watch = w; }

static int exec_directive(struct dvm *d, struct file *f, struct line *ln, const char *word, unsigned long wl,
                          const char *rest)
{
    char *x, **w;
    int argc, rc = DV_OK, i;
    if (g_watch) {
        x = expand_str(d, rest, s_len(rest));
        w = split_words(d, x ? x : "", &argc);
        g_watch->line(g_watch->ctx, d->step, d->cwd, word, wl, argc, w);
        d_free(d, w); d_free(d, x);
    }
    /* a cache hit: the step's work is the cache's, so only the declarations and
     * the lines that touch nothing the runs made still run.  Not `rm`: it deletes
     * what the skipped runs would have remade (musl's `rm libc.a` before its `ar`
     * left later steps without libc.a) */
    if (d->step_carried && !(is_word(word, wl, "output") || is_word(word, wl, "cd") ||
                             is_word(word, wl, "mkdir") || is_word(word, wl, "echo")))
        return DV_OK;
    if (is_word(word, wl, "cd")) {
        x = expand_str(d, rest, s_len(rest));
        if (!x) return DV_FAIL;
        w = split_words(d, x, &argc);
        if (!argc || !s_cmp(w[0], ".")) s_copy(d->cwd, d->o->root, sizeof d->cwd);
        else root_path(d, w[0], d->cwd, sizeof d->cwd);
        d_free(d, w); d_free(d, x);
        return DV_OK;
    }
    if (is_word(word, wl, "need")) {
        x = expand_str(d, rest, s_len(rest));
        w = split_words(d, x ? x : "", &argc);
        for (i = 0; i < argc; i++) {
            char full[PATH_CAP];
            char *dst = 0;
            if (d->h->find_prog(d->h->ctx, w[i], full, sizeof full) < 0) {
                if (d->o->standin) {
                    d->step_standin = 1;
                    step_reason(d, "no ", w[i], -1);
                    log2s(d, "dvmake: stand-ins for this step: there is no ", w[i]);
                } else {
                    rc = fail(d, "there is no ", w[i]);
                }
                break;
            }
            if (!s_cmp(w[i], "cc") || (s_len(w[i]) > 3 && !s_cmp(w[i] + s_len(w[i]) - 3, "/cc"))) dst = d->r->cc;
            else if (!s_cmp(w[i], "as") || (s_len(w[i]) > 3 && !s_cmp(w[i] + s_len(w[i]) - 3, "/as"))) dst = d->r->as;
            else if (!s_cmp(w[i], "ld") || (s_len(w[i]) > 3 && !s_cmp(w[i] + s_len(w[i]) - 3, "/ld"))) dst = d->r->ld;
            if (dst) s_copy(dst, full, 256);
        }
        d_free(d, w); d_free(d, x);
        return rc;
    }
    if (is_word(word, wl, "output")) {
        x = expand_str(d, rest, s_len(rest));
        w = split_words(d, x ? x : "", &argc);
        if (argc != 2) rc = fail_at(d, f, ln->no, "output wants REPO-PATH DISK-PATH", 0);
        else rc = add_output(d, w[0], w[1]);
        d_free(d, w); d_free(d, x);
        return rc;
    }
    if (is_word(word, wl, "standin") || is_word(word, wl, "carry")) {
        if (d->step_carried) return DV_OK;   /* cache hit: outputs come from the cache */
        int carry = word[0] == 'c';
        if (!carry && !d->standin_pass) return DV_OK;
        x = expand_str(d, rest, s_len(rest));
        w = split_words(d, x ? x : "", &argc);
        if (argc != 2) rc = fail_at(d, f, ln->no, carry ? "carry" : "standin", " wants FROM TO");
        else {
            struct sb t;
            t.p = 0; t.n = t.cap = 0;
            sb_add(d, &t, carry ? "dvmake: carry " : "dvmake: stand-in ");
            sb_add(d, &t, w[1]);
            sb_add(d, &t, " <- ");
            sb_add(d, &t, w[0]);
            logs(d, t.p ? t.p : "dvmake: stand-in");
            sb_free(d, &t);
            if (!d->o->dry_run) rc = copy_file(d, w[0], w[1]);
            if (rc == DV_OK) note_moved(d, w[1], carry ? 'c' : 's');
        }
        d_free(d, w); d_free(d, x);
        return rc;
    }
    if (d->step_standin && !d->standin_pass) return DV_OK;     /* stand-in mode: the step's own work is skipped */

    x = expand_str(d, rest, s_len(rest));
    if (!x) return DV_FAIL;
    w = split_words(d, x, &argc);
    if (is_word(word, wl, "run")) {
        if (d->step_carried) return DV_OK;   /* cache hit: the runs are not redone */
        if (!argc) rc = fail_at(d, f, ln->no, "run what?", 0);
        else {
            int st = run_prog(d, argc, w);
            if (st) {
                struct sb t;
                t.p = 0; t.n = t.cap = 0;
                sb_add(d, &t, w[0]);
                if (st < 0) sb_add(d, &t, " could not start");
                else { sb_add(d, &t, " exited with "); sb_addnum(d, &t, st); }
                if (d->o->standin) {
                    d->step_failed++;
                    step_reason(d, t.p ? t.p : "a run failed", 0, -1);
                    logs(d, t.p ? t.p : "a run failed");
                } else {
                    rc = fail(d, t.p ? t.p : "a run failed", 0);
                }
                sb_free(d, &t);
            }
        }
    } else if (is_word(word, wl, "uptodate")) {
        long mo, mi;
        unsigned long sz;
        char p[PATH_CAP];
        if (argc >= 2) {
            abs_path(d, d->cwd, w[0], p, sizeof p);
            if (d->h->stat(d->h->ctx, p, &mo, &sz) == 1) {
                rc = DV_SKIP;
                for (i = 1; i < argc && rc == DV_SKIP; i++) {
                    abs_path(d, d->cwd, w[i], p, sizeof p);
                    if (d->h->stat(d->h->ctx, p, &mi, &sz) <= 0 || mi >= mo) rc = DV_OK;
                }
            }
        }
    } else if (is_word(word, wl, "mkdir")) {
        for (i = 0; i < argc; i++) {
            char p[PATH_CAP];
            abs_path(d, d->cwd, w[i], p, sizeof p);
            if (!d->o->dry_run && d->h->mkdir_p(d->h->ctx, p) < 0) { rc = fail(d, "cannot make ", p); break; }
        }
    } else if (is_word(word, wl, "rm")) {
        for (i = 0; i < argc; i++) {
            char p[PATH_CAP];
            abs_path(d, d->cwd, w[i], p, sizeof p);
            if (!d->o->dry_run) d->h->remove(d->h->ctx, p);
        }
    } else if (is_word(word, wl, "chmod")) {
        for (i = 1; i < argc; i++) {
            char p[PATH_CAP];
            abs_path(d, d->cwd, w[i], p, sizeof p);
            if (!d->o->dry_run && d->h->make_exec(d->h->ctx, p) < 0) { rc = fail(d, "cannot chmod ", p); break; }
        }
    } else if (is_word(word, wl, "cp")) {
        if (argc != 2) rc = fail_at(d, f, ln->no, "cp wants FROM TO", 0);
        else if (!d->o->dry_run) rc = copy_file(d, w[0], w[1]);
    } else if (is_word(word, wl, "echo")) {
        logs(d, skip_space(x));
    } else if (is_word(word, wl, "write")) {
        if (argc < 1) rc = fail_at(d, f, ln->no, "write wants FILE TEXT", 0);
        else if (!d->o->dry_run) {
            char p[PATH_CAP];
            const char *text = x;
            unsigned long fl;
            struct sb t;
            text = skip_space(text);
            fl = first_word(text, &text);
            (void)fl;
            t.p = 0; t.n = t.cap = 0;
            sb_add(d, &t, text);
            sb_addc(d, &t, '\n');
            abs_path(d, d->cwd, w[0], p, sizeof p);
            if (d->h->write_file(d->h->ctx, p, t.p ? t.p : "\n", t.n, 0) < 0) rc = fail(d, "cannot write ", p);
            sb_free(d, &t);
        }
    } else if (is_word(word, wl, "cmp")) {
        char a[PATH_CAP], b[PATH_CAP], *da = 0, *db = 0;
        unsigned long la = 0, lb = 0;
        if (argc != 2) rc = fail_at(d, f, ln->no, "cmp wants A B", 0);
        else if (!d->o->dry_run) {
            abs_path(d, d->cwd, w[0], a, sizeof a);
            abs_path(d, d->cwd, w[1], b, sizeof b);
            if (d->h->read_file(d->h->ctx, a, &da, &la) < 0 || d->h->read_file(d->h->ctx, b, &db, &lb) < 0)
                rc = fail(d, "cmp: cannot read ", w[0]);
            else if (la != lb || m_cmp(da, db, la)) rc = fail(d, "these differ: ", w[0]);
            else log2s(d, "dvmake: the same: ", w[0]);
            d_free(d, da); d_free(d, db);
        }
    } else if (is_word(word, wl, "kmax")) {
        rc = d->o->dry_run ? DV_OK : builtin_kmax(d, argc, w);
    } else if (is_word(word, wl, "kabi")) {
        rc = builtin_kabi(d, argc, w);
    } else if (is_word(word, wl, "elf2bin")) {
        rc = d->o->dry_run ? DV_OK : builtin_elf2bin(d, argc, w);
    } else if (is_word(word, wl, "ksyms")) {
        rc = d->o->dry_run ? (argc && !s_cmp(w[0], "--placeholder") ? DV_OK : DV_SETTLED) : builtin_ksyms(d, argc, w);
    } else if (is_word(word, wl, "panicart")) {
        rc = d->o->dry_run ? DV_OK : builtin_panicart(d, argc, w);
    } else if (is_word(word, wl, "packages")) {
        rc = d->o->dry_run ? DV_OK : builtin_packages(d, argc, w);
    } else if (is_word(word, wl, "tar")) {
        rc = d->o->dry_run ? DV_OK : builtin_tar(d, argc, w);
    } else if (is_word(word, wl, "dvpatch")) {
        rc = d->o->dry_run ? DV_OK : builtin_dvpatch(d, argc, w);
    } else {
        rc = fail_at(d, f, ln->no, "unknown statement: ", word);
    }
    if (rc == DV_FAIL && d->o->standin && !d->step_failed) {
        /* a built-in failed: in stand-in mode the step takes its stand-ins */
        d->step_failed++;
        step_reason(d, d->r->reason, 0, -1);
        logs(d, d->r->reason);
        rc = DV_OK;
    }
    d_free(d, w);
    d_free(d, x);
    return rc;
}

/* ---- per-step output cache (selfbuild/pkgcache): a step whose command lines
 * are unchanged since it last ran is carried from its cache instead of run
 * again, so python/git/musl/bash are not recompiled on every build. ---- */
static unsigned long dvm_fnv(unsigned long h, const char *s)
{
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211L; }
    return h;
}

static void dvm_step_fp(struct dvm *d, struct file *f, int from)
{
    unsigned long h = 1469598103985813035L;
    static const char *hx = "0123456789abcdef";
    int i, k;
    h = dvm_fnv(h, d->step);
    if (f && from > 0)
        for (i = from; i < f->n; i++) {
            const char *t = f->lines[i].text;
            while (*t == ' ' || *t == '\t') t++;
            if (t[0] == 's' && t[1] == 't' && t[2] == 'e' && t[3] == 'p'
                && (t[4] == 0 || t[4] == ' ' || t[4] == '\t')) break;
            /* hash the EXPANDED line, not the raw text: a change to a flag
               variable (KCFLAGS, DVUI_CFLAGS, ...) must invalidate the step,
               or a stale carry can ship a binary built with old flags */
            char *ex = expand_str(d, t, s_len(t));
            h = dvm_fnv(h, ex ? ex : t);
            d_free(d, ex);
        }
    for (k = 0; k < 16; k++) d->step_fp[k] = hx[(h >> (4 * (15 - k))) & 15];
    d->step_fp[16] = 0;
}

static void dvm_cache_path(struct dvm *d, struct sb *t, int idx)
{
    t->p = 0; t->n = t->cap = 0;
    sb_add(d, t, d->o->root);       /* under the tree (-C DIR), never the process's cwd */
    sb_add(d, t, "/selfbuild/pkgcache/");
    sb_add(d, t, d->step);
    if (idx >= 0) {
        char dig[5];
        dig[0] = '0' + (idx / 1000) % 10;
        dig[1] = '0' + (idx / 100) % 10;
        dig[2] = '0' + (idx / 10) % 10;
        dig[3] = '0' + idx % 10;
        dig[4] = 0;
        sb_add(d, t, "/");
        sb_add(d, t, dig);
    }
}

/* the end of the step: report it */
static int end_step(struct dvm *d)
{
    long ms;
    int rc = DV_OK;
    if (!d->in_step) return DV_OK;
    ms = d->h->now_ms(d->h->ctx) - d->step_t0;
    if (d->step_carried) {
        int i;
        for (i = d->step_out0; i < d->r->noutputs; i++) {
            struct sb t;
            char o[PATH_CAP];
            root_path(d, d->r->out_repo[i], o, sizeof o);     /* outputs are tree paths; cwd may be kernel/ */
            dvm_cache_path(d, &t, i - d->step_out0);
            copy_file(d, t.p, o);
            sb_free(d, &t);
            /* the cache keeps no file modes; a program restored to its
             * tree path (compiler/cc64.bin for /usr/bin/cc) must stay runnable, or a
             * later step's `need $(TCC)` finds no compiler */
            {
                const char *dp = d->r->out_disk[i];
                if (!s_ncmp(dp, "/usr/bin/", 9) || !s_ncmp(dp, "/bin/", 5) || !s_ncmp(dp, "/sbin/", 6) ||
                    !s_ncmp(dp, "/usr/sbin/", 10) || !s_ncmp(dp, "/usr/libexec/", 13))
                    d->h->make_exec(d->h->ctx, o);
            }
        }
    } else if (d->step_line < 0 && !d->step_standin && !d->step_failed && !d->o->dry_run) {   /* ports only (above); a dry run made nothing to cache */
        int i;
        char cdir[PATH_CAP];
        root_path(d, "selfbuild/pkgcache", cdir, sizeof cdir);
        d->h->mkdir_p(d->h->ctx, cdir);
        for (i = d->step_out0; i < d->r->noutputs; i++) {
            struct sb t;
            char o[PATH_CAP];
            root_path(d, d->r->out_repo[i], o, sizeof o);
            dvm_cache_path(d, &t, i - d->step_out0);
            copy_file(d, o, t.p);
            sb_free(d, &t);
        }
        {
            struct sb t;
            dvm_cache_path(d, &t, -1);
            sb_add(d, &t, ".fp");
            d->h->write_file(d->h->ctx, t.p, d->step_fp, 16, 0);
            sb_free(d, &t);
        }
        if (d->r->noutputs > d->step_out0) {
            struct sb t;
            t.p = 0; t.n = t.cap = 0;
            sb_add(d, &t, "dvmake: step ");
            sb_add(d, &t, d->step);
            sb_add(d, &t, " cached ");
            sb_addnum(d, &t, d->r->noutputs - d->step_out0);
            sb_add(d, &t, " outputs in selfbuild/pkgcache");
            logs(d, t.p);
            sb_free(d, &t);
        }
    }
    if (d->step_failed || d->step_standin) {
        /* stand-in mode: the step's stand-in lines, then it counts as done by stand-ins */
        int i, s = d->step_line, e = d->main->n;
        for (i = s; i >= 0 && i < d->main->n; i++) {
            const char *t = skip_space(d->main->lines[i].text);
            if (is_word(t, first_word(t, 0), "step")) { e = i; break; }
        }
        if (s >= 0) {
            int depth = 0;
            d->standin_pass = 1;
            for (i = s; i < e && rc == DV_OK; i++) {
                const char *rest, *t = skip_space(d->main->lines[i].text);
                unsigned long wl = first_word(t, &rest);
                if (is_word(t, wl, "for") || is_word(t, wl, "repeat")) { depth++; continue; }
                if (is_word(t, wl, "end")) { depth--; continue; }
                if (depth) continue;            /* loops are the step's own work */
                /* (outputs were noted in the step's own pass; conditionals are not
                 * evaluated here: keep standin/carry/chmod lines out of ifeq blocks) */
                if (is_word(t, wl, "standin") || is_word(t, wl, "carry") || is_word(t, wl, "chmod"))
                    rc = exec_directive(d, d->main, &d->main->lines[i], t, wl, rest);
            }
            d->standin_pass = 0;
        }
        if (rc == DV_OK) {
            d->r->standins++;
            d->h->step_end(d->h->ctx, d->step, 1, ms, d->step_why[0] ? d->step_why : "stand-ins");
        }
    } else if (d->step_carried) {
        d->h->step_end(d->h->ctx, d->step, 0, 0, "carried");
    } else {
        d->h->step_end(d->h->ctx, d->step, 0, ms, 0);
    }
    d->in_step = 0;
    return rc;
}

static int exec_lines(struct dvm *d, struct file *f, int from, int to, int top)
{
    int i, rc = DV_OK;
    int cond[MAX_DEPTH], ncond = 0;     /* 1 = this branch runs, 0 = skipped, 2 = done (else skipped) */
    int active = 1;
    int skip_next = 0;                  /* a top-level `uptodate` hit: skip the statement it guards */
    for (i = from; i < to && rc == DV_OK; i++) {
        struct line *ln = &f->lines[i];
        const char *t = skip_space(ln->text), *rest;
        unsigned long wl;
        if (d->oom) return fail(d, "out of memory", 0);
        if (d->h->interrupted(d->h->ctx)) return fail(d, "interrupted", 0);
        if (!*t) continue;
        if (f->mode == MODE_MAKE && ln->recipe) continue;
        wl = first_word(t, &rest);
        /* conditionals (both kinds of file) */
        if (is_word(t, wl, "ifeq") || is_word(t, wl, "ifneq") || is_word(t, wl, "ifdef") ||
            is_word(t, wl, "ifndef")) {
            int c = 0;
            if (ncond >= MAX_DEPTH) return fail_at(d, f, ln->no, "conditionals nest too deep", 0);
            if (active) {
                if (is_word(t, wl, "ifeq") || is_word(t, wl, "ifneq")) c = cond_eq(d, rest);
                else {
                    unsigned long n = first_word(rest, 0);
                    struct var *v = var_find(d, rest, n);
                    c = v && v->value[0];
                }
                if (t[2] == 'n') c = !c;
                cond[ncond++] = c ? 1 : 0;
            } else cond[ncond++] = 2;
            active = active && c;
            continue;
        }
        if (is_word(t, wl, "else")) {
            int j;
            if (!ncond) return fail_at(d, f, ln->no, "else without if", 0);
            if (cond[ncond - 1] == 1) cond[ncond - 1] = 2;
            else if (cond[ncond - 1] == 0) {
                /* "else ifeq ..." */
                const char *r2;
                unsigned long w2 = first_word(rest, &r2);
                if (w2) {
                    int c;
                    if (is_word(rest, w2, "ifeq") || is_word(rest, w2, "ifneq")) c = cond_eq(d, r2);
                    else { struct var *v = var_find(d, r2, first_word(r2, 0)); c = v && v->value[0]; }
                    if (rest[2] == 'n') c = !c;
                    cond[ncond - 1] = c ? 1 : 0;
                } else cond[ncond - 1] = 1;
            }
            active = 1;
            for (j = 0; j < ncond; j++) if (cond[j] != 1) active = 0;
            continue;
        }
        if (is_word(t, wl, "endif")) {
            int j;
            if (!ncond) return fail_at(d, f, ln->no, "endif without if", 0);
            ncond--;
            active = 1;
            for (j = 0; j < ncond; j++) if (cond[j] != 1) active = 0;
            continue;
        }
        if (!active) continue;
        if (is_word(t, wl, "include") || is_word(t, wl, "-include") || is_word(t, wl, "sinclude")) {
            rc = include_files(d, rest, t[0] != '-' && t[0] != 's', top && ncond == 0);
            continue;
        }
        if (f->mode == MODE_MAKE) {
            const char *name, *value;
            unsigned long nl;
            char op;
            if (is_word(t, wl, "export") || is_word(t, wl, "unexport") || is_word(t, wl, "override") ||
                is_word(t, wl, "define") || is_word(t, wl, "endef") || is_word(t, wl, "vpath"))
                continue;
            if (parse_assign(t, &name, &nl, &op, &value)) do_assign(d, name, nl, op, value, 0);
            continue;               /* rules and everything else: not ours */
        }
        /* a build file */
        if (is_word(t, wl, "step")) {
            unsigned long n = first_word(rest, 0);
            if (!top) return fail_at(d, f, ln->no, "step inside a block", 0);
            if ((rc = end_step(d)) != DV_OK) return rc;
            skip_next = 0;
            if (n >= sizeof d->step) n = sizeof d->step - 1;
            m_copy(d->step, rest, n);
            d->step[n] = 0;
            d->skip_steps = d->o->only && s_cmp(d->o->only, d->step);
            if (d->skip_steps) continue;
            d->in_step = 1;
            d->step_line = f == d->main ? i + 1 : -1;     /* -1: in an included file */
            d->step_out0 = d->r->noutputs;
            d->step_t0 = d->h->now_ms(d->h->ctx);
            d->step_standin = 0;
            d->step_failed = 0;
            d->step_why[0] = 0;
            d->step_carried = 0;
            dvm_step_fp(d, f, i + 1);
            {
                struct sb t;
                char *data = 0;
                unsigned long len = 0;
                dvm_cache_path(d, &t, -1);
                sb_add(d, &t, ".fp");
                /* only the ports' steps (an included file: ports/*.dv) are
                 * carried.  The fingerprint is the step's lines, not its inputs'
                 * contents, so a tree step (kernel-c, kernel-link, apps, tools2, ...)
                 * carried after a source change restored the OLD kernel and programs;
                 * their `uptodate` lines already skip what has not changed. */
                if (d->step_line < 0 && !d->o->dry_run && d->h->read_file(d->h->ctx, t.p, &data, &len) == 0 && data &&
                    len == 16 && !m_cmp(data, d->step_fp, 16))
                    d->step_carried = 1;
                d_free(d, data);
                sb_free(d, &t);
            }
            s_copy(d->r->failed_step, d->step, sizeof d->r->failed_step);
            if (d->step_carried) {
                struct sb t;
                t.p = 0; t.n = t.cap = 0;
                sb_add(d, &t, "dvmake: step ");
                sb_add(d, &t, d->step);
                sb_add(d, &t, " carried (cache hit: its runs are skipped, its outputs restored)");
                logs(d, t.p);
                sb_free(d, &t);
            } else {
                log2s(d, "dvmake: step ", d->step);
            }
            continue;
        }
        if (d->skip_steps) {
            /* not the one step asked for: assignments still count */
            const char *name, *value;
            unsigned long nl;
            char op;
            if (!is_word(t, wl, "for") && !is_word(t, wl, "repeat") && !is_word(t, wl, "end") &&
                !is_word(t, wl, "run") && parse_assign(t, &name, &nl, &op, &value))
                do_assign(d, name, nl, op, value, 0);
            continue;
        }
        if (is_word(t, wl, "for") || is_word(t, wl, "repeat")) {
            int depth = 1, j, e = -1;
            for (j = i + 1; j < to; j++) {
                const char *tt = skip_space(f->lines[j].text);
                unsigned long ww = first_word(tt, 0);
                if (is_word(tt, ww, "for") || is_word(tt, ww, "repeat")) depth++;
                else if (is_word(tt, ww, "end") && --depth == 0) { e = j; break; }
            }
            if (e < 0) return fail_at(d, f, ln->no, "no end for this ", t[0] == 'f' ? "for" : "repeat");
            if (t[0] == 'f') {
                const char *r2;
                unsigned long vn = first_word(rest, &r2), inl = first_word(r2, &r2);
                char *list, **items, var[64];
                int nitems, k;
                const char *inw = skip_space(rest + vn);
                if (!vn || vn >= sizeof var || !is_word(inw, inl, "in"))
                    return fail_at(d, f, ln->no, "for V in WORDS...", 0);
                m_copy(var, rest, vn);
                var[vn] = 0;
                list = expand_str(d, r2, s_len(r2));
                items = split_words(d, list ? list : "", &nitems);
                if (g_par && g_par->slots > 1 && nitems > 1 && !d->o->dry_run && !d->o->standin &&
                    f->mode == MODE_DV && par_body(f, i + 1, e)) {
                    rc = par_for(d, f, i + 1, e, var, items, nitems);
                    nitems = 0;
                }
                for (k = 0; k < nitems && rc == DV_OK; k++) {
                    var_set(d, var, items[k], 0);
                    rc = exec_lines(d, f, i + 1, e, 0);
                    if (rc == DV_SKIP) rc = DV_OK;
                }
                d_free(d, items);
                d_free(d, list);
            } else {
                char *nx = expand_str(d, rest, s_len(rest));
                long times = 0, k;
                const char *p;
                for (p = nx ? nx : ""; *p >= '0' && *p <= '9'; p++) times = times * 10 + (*p - '0');
                d_free(d, nx);
                if (times <= 0) times = 1;
                for (k = 0; k < times; k++) {
                    rc = exec_lines(d, f, i + 1, e, 0);
                    if (rc != DV_OK) break;
                }
                if (rc == DV_SETTLED) rc = DV_OK;
                else if (rc == DV_OK) {
                    if (d->step_carried) rc = DV_OK;   /* cache hit: ksyms was skipped, but the restored outputs are the settled ones */
                    else if (d->o->standin) { d->step_failed++; step_reason(d, "repeat: never settled", 0, -1); }
                    else rc = fail_at(d, f, ln->no, "repeat: it never settled", 0);
                }
            }
            i = e;
            continue;
        }
        if (is_word(t, wl, "end")) return fail_at(d, f, ln->no, "end without for", 0);
        {
            const char *name, *value;
            unsigned long nl;
            char op;
            static const char *const dirs[] = {
                "run", "cd", "need", "output", "standin", "carry", "uptodate", "mkdir", "rm", "chmod", "cp",
                "echo", "write", "cmp", "kmax", "kabi", "ksyms", "panicart", "elf2bin", "packages", "tar", "dvpatch", 0
            };
            int k, known = 0;
            for (k = 0; dirs[k]; k++) if (is_word(t, wl, dirs[k])) known = 1;
            if (!known) {
                if (parse_assign(t, &name, &nl, &op, &value)) { do_assign(d, name, nl, op, value, 0); continue; }
                return fail_at(d, f, ln->no, "unknown statement: ", t);
            }
            if (!d->in_step && !is_word(t, wl, "echo") && !is_word(t, wl, "cd"))
                return fail_at(d, f, ln->no, "outside a step: ", t);
            if (skip_next) { skip_next = 0; continue; }
            rc = exec_directive(d, f, ln, t, wl, rest);
            /* outside a `for`, DV_SKIP used to end the whole build file with
               "done" (exit 0) once e.g. gpudemo.o was up to date: there it
               skips only the next statement (the `run` it guards) */
            if (rc == DV_SKIP && top) { skip_next = 1; rc = DV_OK; }
        }
    }
    if (ncond && rc == DV_OK) return fail_at(d, f, to > from ? f->lines[to - 1].no : 0, "missing endif", 0);
    return rc;
}

int dvm_build(struct dvm_host *h, const struct dvm_opts *o, struct dvm_result *res)
{
    struct dvm dd, *d = &dd;
    int i, rc;
    unsigned char *z = (unsigned char *)&dd;
    for (i = 0; i < (int)sizeof dd; i++) z[i] = 0;
    z = (unsigned char *)res;
    for (i = 0; i < (int)sizeof *res; i++) z[i] = 0;
    d->h = h;
    d->o = o;
    d->r = res;
    s_copy(d->cwd, o->root, sizeof d->cwd);
    var_set(d, "ROOT", o->root, 0);
    var_set(d, "DVMAKE", "1", 0);
    for (i = 0; i < o->nvars; i++) {
        const char *name, *value;
        unsigned long nl;
        char op;
        if (parse_assign(o->vars[i], &name, &nl, &op, &value)) do_assign(d, name, nl, ':', value, 1);
    }
    d->main = read_build_file(d, o->file, MODE_DV);
    if (!d->main) {
        fail(d, "cannot read the build file ", o->file);
        s_copy(res->failed_step, "start", sizeof res->failed_step);
        return -1;
    }
    rc = exec_lines(d, d->main, 0, d->main->n, 1);
    if (rc == DV_OK) rc = end_step(d);
    if (rc == DV_OK && d->oom) rc = fail(d, "out of memory", 0);
    if (rc == DV_SKIP || rc == DV_SETTLED) rc = DV_OK;
    if (rc == DV_OK) {
        res->ok = 1;
        res->failed_step[0] = 0;
        res->reason[0] = 0;
    } else if (!res->failed_step[0]) {
        s_copy(res->failed_step, "start", sizeof res->failed_step);
    }
    for (i = 0; i < d->nvars; i++) { d_free(d, d->vars[i].name); d_free(d, d->vars[i].value); }
    d_free(d, d->vars);
    free_file(d, d->main);
    return rc == DV_OK ? 0 : -1;
}

/* ===================================================== the built-ins */
static unsigned long rd16(const unsigned char *p) { return (unsigned long)p[0] | (unsigned long)p[1] << 8; }
static unsigned long rd32(const unsigned char *p) { return rd16(p) | rd16(p + 2) << 16; }
static unsigned long rd64(const unsigned char *p) { return rd32(p) | rd32(p + 4) << 32; }
static unsigned long be32(const unsigned char *p)
{
    return (unsigned long)p[0] << 24 | (unsigned long)p[1] << 16 | (unsigned long)p[2] << 8 | p[3];
}

static int read_rel(struct dvm *d, const char *rel, char **data, unsigned long *len)
{
    char p[PATH_CAP];
    abs_path(d, d->cwd, rel, p, sizeof p);
    if (d->h->read_file(d->h->ctx, p, data, len) < 0 || !*data) return fail(d, "cannot read ", p);
    return DV_OK;
}

static int write_rel(struct dvm *d, const char *rel, const char *data, unsigned long len)
{
    char p[PATH_CAP];
    abs_path(d, d->cwd, rel, p, sizeof p);
    if (d->h->write_file(d->h->ctx, p, data, len, 0) < 0) return fail(d, "cannot write ", p);
    return DV_OK;
}

/* the same, but a file that holds these bytes already stays as it is (and as old as it
 * is: nothing made from it is made again) */
static int write_new(struct dvm *d, const char *rel, const char *data, unsigned long len)
{
    char p[PATH_CAP], *old = 0;
    unsigned long ol = 0;
    int same;
    abs_path(d, d->cwd, rel, p, sizeof p);
    if (d->h->read_file(d->h->ctx, p, &old, &ol) < 0) old = 0;
    same = old && ol == len && !m_cmp(old, data, len);
    d_free(d, old);
    return same ? DV_OK : write_rel(d, rel, data, len);
}

/* ---- packages PKGDIR OUTDIR LIST
 *
 * Every PKGDIR/<name>.pkg (assignments in make syntax, the build's variables
 * expanded) becomes OUTDIR/<name>.json, a package manifest with "version":
 * null and "notes": [] (the release tool sets both), and a line "<name> <kind>
 * OUTDIR/<name>.json" in LIST.  The keys: name kind summary section required
 * default depends conflicts app exec module files.  files: no size or hash here).
 * depends, conflicts: entries separated by commas; an entry without '=' may
 * also be several names separated by blanks.
 * abi, sums: for files that this build does not make (pkg_foreign). */

/* SHA-256 (FIPS 180-4), for the manifests' file hashes */
static const unsigned int sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static unsigned int sha_ror(unsigned int x, int n) { return ((x >> n) | (x << (32 - n))) & 0xffffffffu; }

static void sha_block(unsigned int *h, const unsigned char *p)
{
    unsigned int w[64], a, b, c, e, f, g, hh, dd, t1, t2, s0, s1;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (unsigned int)p[i * 4] << 24 | (unsigned int)p[i * 4 + 1] << 16 | (unsigned int)p[i * 4 + 2] << 8 |
               (unsigned int)p[i * 4 + 3];
    for (i = 16; i < 64; i++) {
        s0 = sha_ror(w[i - 15], 7) ^ sha_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        s1 = sha_ror(w[i - 2], 17) ^ sha_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xffffffffu;
    }
    a = h[0]; b = h[1]; c = h[2]; dd = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        s1 = sha_ror(e, 6) ^ sha_ror(e, 11) ^ sha_ror(e, 25);
        t1 = (hh + s1 + ((e & f) ^ (~e & g)) + sha_k[i] + w[i]) & 0xffffffffu;
        s0 = sha_ror(a, 2) ^ sha_ror(a, 13) ^ sha_ror(a, 22);
        t2 = (s0 + ((a & b) ^ (a & c) ^ (b & c))) & 0xffffffffu;
        hh = g; g = f; f = e; e = (dd + t1) & 0xffffffffu;
        dd = c; c = b; b = a; a = (t1 + t2) & 0xffffffffu;
    }
    h[0] = (h[0] + a) & 0xffffffffu; h[1] = (h[1] + b) & 0xffffffffu;
    h[2] = (h[2] + c) & 0xffffffffu; h[3] = (h[3] + dd) & 0xffffffffu;
    h[4] = (h[4] + e) & 0xffffffffu; h[5] = (h[5] + f) & 0xffffffffu;
    h[6] = (h[6] + g) & 0xffffffffu; h[7] = (h[7] + hh) & 0xffffffffu;
}

/* the SHA-256 of data[0..n) as 32 bytes in out (stage 9: the ring-3 host's
 * source, output and PREV checksums use it too) */
void dvm_sha256(const void *data, unsigned long n, unsigned char *out)
{
    const unsigned char *dp = (const unsigned char *)data;
    unsigned int h[8];
    unsigned char tail[128];
    unsigned long i, rest, tn;
    unsigned long long bits = (unsigned long long)n * 8;
    h[0] = 0x6a09e667; h[1] = 0xbb67ae85; h[2] = 0x3c6ef372; h[3] = 0xa54ff53a;
    h[4] = 0x510e527f; h[5] = 0x9b05688c; h[6] = 0x1f83d9ab; h[7] = 0x5be0cd19;
    for (i = 0; i + 64 <= n; i += 64) sha_block(h, dp + i);
    rest = n - i;
    for (tn = 0; tn < 128; tn++) tail[tn] = 0;
    m_copy(tail, dp + i, rest);
    tail[rest] = 0x80;
    tn = rest + 1 + 8 <= 64 ? 64 : 128;
    for (i = 0; i < 8; i++) tail[tn - 1 - i] = (unsigned char)(bits >> (i * 8));
    sha_block(h, tail);
    if (tn == 128) sha_block(h, tail + 64);
    for (i = 0; i < 32; i++) out[i] = (unsigned char)((h[i / 4] >> (24 - (i % 4) * 8)) & 255);
}

/* the SHA-256 of data[0..n) as 64 hex digits and a NUL in out */
static void sha256_hex(const char *data, unsigned long n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    unsigned char b[32];
    int i;
    dvm_sha256(data, n, b);
    for (i = 0; i < 32; i++) {
        out[i * 2] = hx[b[i] >> 4];
        out[i * 2 + 1] = hx[b[i] & 15];
    }
    out[64] = 0;
}

#define PKG_KEYS 15
static const char *const pkg_keys[PKG_KEYS + 1] = {
    "name", "kind", "summary", "section", "required", "default", "depends", "conflicts", "app", "exec", "module",
    "files", "optional", "abi", "sums", 0
};
#define PK_NAME 0
#define PK_KIND 1
#define PK_SUMMARY 2
#define PK_SECTION 3
#define PK_REQUIRED 4
#define PK_DEFAULT 5
#define PK_DEPENDS 6
#define PK_CONFLICTS 7
#define PK_APP 8
#define PK_EXEC 9
#define PK_MODULE 10
#define PK_FILES 11
#define PK_ABI 13           /* the package has add-ons that this build did not make: for this kernel (KABI_HASH) and no other */
#define PK_SUMS 14          /* DISK=SHA256 of files from the release tool: PKGDIR/alpine-files.txt has to say the
                             * same */
#define PK_OPTIONAL 12      /* 1: a package whose files are empty is left out, not an error */

static void json_str(struct dvm *d, struct sb *b, const char *s)
{
    sb_addc(d, b, '"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { sb_addc(d, b, '\\'); sb_addc(d, b, (char)c); }
        else if (c == '\n') sb_add(d, b, "\\n");
        else if (c == '\t') sb_add(d, b, "\\t");
        else if (c < 0x20) { sb_add(d, b, "\\u00"); sb_addhex(d, b, c, 2); }
        else sb_addc(d, b, (char)c);
    }
    sb_addc(d, b, '"');
}

static char *trim_in_place(char *s)
{
    char *e;
    while (*s && is_space(*s)) s++;
    e = s + s_len(s);
    while (e > s && is_space(e[-1])) *--e = 0;
    return s;
}

static int pkg_truth(const char *v)
{
    return !s_cmp(v, "1") || !s_cmp(v, "yes") || !s_cmp(v, "true");
}

/* depends / conflicts: a JSON array */
static void pkg_list_json(struct dvm *d, struct sb *b, char *v)
{
    int first = 1;
    char *p = v;
    sb_addc(d, b, '[');
    while (*p) {
        char *e = p, *one, *q;
        int has_eq = 0;
        while (*e && *e != ',') e++;
        if (*e) *e++ = 0;
        one = trim_in_place(p);
        for (q = one; *q; q++) if (*q == '=') has_eq = 1;
        if (has_eq) {
            if (*one) { if (!first) sb_add(d, b, ", "); json_str(d, b, one); first = 0; }
        } else {
            char **w;
            int n, i;
            w = split_words(d, one, &n);
            for (i = 0; w && i < n; i++) { if (!first) sb_add(d, b, ", "); json_str(d, b, w[i]); first = 0; }
            d_free(d, w);
        }
        p = e;
    }
    sb_addc(d, b, ']');
}

static int pkg_name_ok(const char *s)
{
    unsigned long i, n = s_len(s);
    if (!n || n > 47) return 0;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == '+')) return 0;
    }
    return 1;
}

static int pkg_disk_ok(const char *p)
{
    return p[0] == '/' && p[1] && !(p[1] == '.' && (p[2] == '/' || p[2] == 0));
}

/* every disk path so far (one package each) */
struct pkg_seen {
    char **path;
    char **owner;
    int n, cap;
};

static int pkg_claim(struct dvm *d, struct pkg_seen *s, const char *path, const char *owner)
{
    int i;
    for (i = 0; i < s->n; i++)
        if (!s_cmp(s->path[i], path)) {
            struct sb m;
            m.p = 0; m.n = m.cap = 0;
            sb_add(d, &m, path);
            sb_add(d, &m, " is in two packages: ");
            sb_add(d, &m, s->owner[i]);
            sb_add(d, &m, " and ");
            sb_add(d, &m, owner);
            fail(d, "packages: ", m.p);
            sb_free(d, &m);
            return DV_FAIL;
        }
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 256;
        char **np = (char **)d_alloc(d, (unsigned long)nc * sizeof(char *));
        char **no = (char **)d_alloc(d, (unsigned long)nc * sizeof(char *));
        if (!np || !no) { d_free(d, np); d_free(d, no); return fail(d, "out of memory", 0); }
        if (s->n) {
            m_copy(np, s->path, (unsigned long)s->n * sizeof(char *));
            m_copy(no, s->owner, (unsigned long)s->n * sizeof(char *));
        }
        d_free(d, s->path);
        d_free(d, s->owner);
        s->path = np;
        s->owner = no;
        s->cap = nc;
    }
    s->path[s->n] = d_strdup(d, path);
    s->owner[s->n] = d_strdup(d, owner);
    s->n++;
    return DV_OK;
}

/* one file entry of a manifest: REPO's bytes (relative to the root) */
static int pkg_file_json(struct dvm *d, struct sb *b, int *first, const char *disk, const char *repo,
                         struct pkg_seen *seen, const char *owner, unsigned long *nfiles)
{
    char p[PATH_CAP], hex[65];
    char *data = 0;
    unsigned long len = 0;
    int exe = 0;
    if (!pkg_disk_ok(disk)) return fail(d, "packages: a bad disk path: ", disk);
    if (pkg_claim(d, seen, disk, owner) != DV_OK) return DV_FAIL;
    if (!s_ncmp(disk, "/bin/", 5) || !s_ncmp(disk, "/sbin/", 6) || !s_ncmp(disk, "/usr/bin/", 9)) exe = 1;
    sb_add(d, b, *first ? "\n  " : ",\n  ");
    *first = 0;
    sb_add(d, b, "{\"path\": ");
    json_str(d, b, disk);
    if (!s_cmp(repo, "@deployer")) {
        sb_add(d, b, ", \"size\": null, \"sha256\": null, \"mode\": \"0644\", \"from\": \"deployer\"}");
        (*nfiles)++;
        return DV_OK;
    }
    root_path(d, repo, p, sizeof p);
    if (d->h->read_file(d->h->ctx, p, &data, &len) < 0 || !data) return fail(d, "packages: cannot read ", p);
    sha256_hex(data, len, hex);
    d_free(d, data);
    sb_add(d, b, ", \"size\": ");
    sb_addnum(d, b, (long)len);
    sb_add(d, b, ", \"sha256\": \"");
    sb_add(d, b, hex);
    sb_add(d, b, exe ? "\", \"mode\": \"0755\"}" : "\", \"mode\": \"0644\"}");
    (*nfiles)++;
    return DV_OK;
}

/* DISK/=REPO/: every file under REPO */
static int pkg_tree_json(struct dvm *d, struct sb *b, int *first, const char *disk, const char *repo,
                         struct pkg_seen *seen, const char *owner, unsigned long *nfiles, int depth)
{
    char p[PATH_CAP], *names = 0, **list, *s;
    int n, i, rc = DV_OK;
    if (depth > 16) return fail(d, "packages: directories nest too deep: ", repo);
    root_path(d, repo, p, sizeof p);
    n = d->h->list_dir(d->h->ctx, p, &names);
    if (n < 0) return fail(d, "packages: no such directory: ", p);
    list = (char **)d_alloc(d, (unsigned long)(n + 1) * sizeof(char *));
    if (!list) { d_free(d, names); return fail(d, "out of memory", 0); }
    s = names;
    for (i = 0; i < n; i++) { list[i] = s; s += s_len(s) + 1; }
    sort_strs(list, n);
    for (i = 0; i < n && rc == DV_OK; i++) {
        struct sb dk, rp;
        char full[PATH_CAP];
        long mt;
        unsigned long sz;
        int kind;
        if (list[i][0] == '.') continue;
        dk.p = 0; dk.n = dk.cap = 0;
        rp.p = 0; rp.n = rp.cap = 0;
        sb_add(d, &dk, disk);
        if (!dk.n || dk.p[dk.n - 1] != '/') sb_addc(d, &dk, '/');
        sb_add(d, &dk, list[i]);
        sb_add(d, &rp, repo);
        if (!rp.n || rp.p[rp.n - 1] != '/') sb_addc(d, &rp, '/');
        sb_add(d, &rp, list[i]);
        root_path(d, rp.p ? rp.p : "", full, sizeof full);
        kind = d->h->stat(d->h->ctx, full, &mt, &sz);
        if (kind == 2) rc = pkg_tree_json(d, b, first, dk.p, rp.p, seen, owner, nfiles, depth + 1);
        else if (kind == 1) rc = pkg_file_json(d, b, first, dk.p, rp.p, seen, owner, nfiles);
        sb_free(d, &dk);
        sb_free(d, &rp);
    }
    d_free(d, list);
    d_free(d, names);
    return rc;
}

/* abi and sums: a release never carries a file from the release tool that was made for another kernel, or another one than the package
 * means */
static int pkg_foreign(struct dvm *d, const char *rel, char *abi, const char *now, const char *sums)
{
    char dir[PATH_CAP], p[PATH_CAP], *t = 0, **w;
    unsigned long n = 0, i, k;
    int nw = 0, j, rc = DV_OK;
    if (abi && s_cmp(trim_in_place(abi), now))
        return fail(d, "packages: its add-ons were made for another kernel and have to be made anew (the package file says how): ", rel);
    if (!sums) return DV_OK;
    for (i = k = 0; rel[i]; i++) if (rel[i] == '/') k = i + 1;
    if (k + sizeof "alpine-files.txt" > sizeof dir) return fail(d, "packages: too long a path: ", rel);
    m_copy(dir, rel, k);
    s_copy(dir + k, "alpine-files.txt", sizeof "alpine-files.txt");
    root_path(d, dir, p, sizeof p);
    if (d->h->read_file(d->h->ctx, p, &t, &n) < 0 || !t) return fail(d, "packages: cannot read ", p);
    w = split_words(d, sums, &nw);
    for (j = 0; w && j < nw && rc == DV_OK; j++) {
        unsigned long pl = 0, l = s_len(w[j]);
        int hit = 0;
        while (w[j][pl] && w[j][pl] != '=') pl++;
        for (i = 0; i < n && l == pl + 65 && !hit; ) {      /* "DISK SIZE SHA256 ..." */
            unsigned long e = i, x;
            while (e < n && t[e] != '\n') e++;
            for (x = i + pl + 1; x < e && t[x] != ' '; x++) { }
            hit = x + 65 < e && t[i + pl] == ' ' && t[x + 65] == ' ' && !s_ncmp(t + i, w[j], pl) && !s_ncmp(t + x + 1, w[j] + pl + 1, 64);
            i = e + 1;
        }
        if (!hit) rc = fail(d, "packages: alpine-files.txt has no such file with this sum: ", w[j]);
    }
    d_free(d, w);
    d_free(d, t);
    return rc;
}

/* one .pkg file -> its manifest in b; name and kind out */
static int pkg_one(struct dvm *d, const char *rel, struct sb *b, char *name, char *kind, struct pkg_seen *seen,
                   unsigned long *nfiles, int *skip)
{
    struct file *f;
    char *val[PKG_KEYS];
    int i, k, rc = DV_OK, first = 1;
    static const char *const kinds[] = { "core", "core-patch", "module", "app", "program", "lib", "data", "meta", 0 };
    struct var *abi;
    char **w;
    int nw;
    for (k = 0; k < PKG_KEYS; k++) val[k] = 0;
    f = read_build_file(d, rel, MODE_MAKE);
    if (!f) return fail(d, "packages: cannot read ", rel);
    for (i = 0; i < f->n && rc == DV_OK; i++) {
        const char *t = skip_space(f->lines[i].text), *nm, *v;
        unsigned long nl;
        char op;
        if (!*t) continue;
        if (!parse_assign(t, &nm, &nl, &op, &v)) { rc = fail_at(d, f, f->lines[i].no, "packages: not KEY = VALUE: ", t); break; }
        for (k = 0; k < PKG_KEYS; k++) if (is_word(nm, nl, pkg_keys[k])) break;
        if (k == PKG_KEYS) { rc = fail_at(d, f, f->lines[i].no, "packages: unknown key: ", t); break; }
        {
            char *x = expand_str(d, v, s_len(v));
            if (!x) { rc = fail(d, "out of memory", 0); break; }
            if (op == '+' && val[k]) {
                struct sb j;
                j.p = 0; j.n = j.cap = 0;
                sb_add(d, &j, val[k]);
                sb_add(d, &j, k == PK_DEPENDS || k == PK_CONFLICTS ? ", " : " ");
                sb_add(d, &j, x);
                d_free(d, x);
                d_free(d, val[k]);
                val[k] = sb_take(d, &j);
            } else if (op != '?' || !val[k]) {
                d_free(d, val[k]);
                val[k] = x;
            } else d_free(d, x);
        }
    }
    if (rc == DV_OK) {
        char *nmv = val[PK_NAME] ? trim_in_place(val[PK_NAME]) : (char *)"";
        char *kd = val[PK_KIND] ? trim_in_place(val[PK_KIND]) : (char *)"";
        int ok = 0;
        for (k = 0; kinds[k]; k++) if (!s_cmp(kd, kinds[k])) ok = 1;
        if (!pkg_name_ok(nmv)) rc = fail(d, "packages: a bad or missing name in ", rel);
        else if (!ok) rc = fail(d, "packages: a bad or missing kind in ", rel);
        else if (!s_cmp(kd, "app") && (!val[PK_APP] || !*trim_in_place(val[PK_APP])))
            rc = fail(d, "packages: an app package names no app: ", rel);
        else if (!s_cmp(kd, "module") && (!val[PK_MODULE] || !*trim_in_place(val[PK_MODULE])))
            rc = fail(d, "packages: a module package names no module: ", rel);
        if (rc == DV_OK) {
            s_copy(name, nmv, 48);
            s_copy(kind, kd, 16);
        }
    }
    abi = var_find(d, "KABI_HASH", 9);
    if (rc == DV_OK) rc = pkg_foreign(d, rel, val[PK_ABI], abi && abi->value ? abi->value : "", val[PK_SUMS]);
    if (rc == DV_OK) {
        sb_add(d, b, "{\n \"pkg_format\": 1,\n \"name\": ");
        json_str(d, b, name);
        sb_add(d, b, ",\n \"version\": null,\n \"kind\": ");
        json_str(d, b, kind);
        sb_add(d, b, ",\n \"summary\": ");
        json_str(d, b, val[PK_SUMMARY] ? trim_in_place(val[PK_SUMMARY]) : "");
        sb_add(d, b, ",\n \"section\": ");
        json_str(d, b, val[PK_SECTION] ? trim_in_place(val[PK_SECTION]) : "");
        sb_add(d, b, ",\n \"required\": ");
        sb_add(d, b, val[PK_REQUIRED] && pkg_truth(trim_in_place(val[PK_REQUIRED])) ? "true" : "false");
        sb_add(d, b, ",\n \"default\": ");
        sb_add(d, b, val[PK_DEFAULT] && pkg_truth(trim_in_place(val[PK_DEFAULT])) ? "true" : "false");
        sb_add(d, b, ",\n \"depends\": ");
        pkg_list_json(d, b, val[PK_DEPENDS] ? val[PK_DEPENDS] : (char *)"");
        sb_add(d, b, ",\n \"conflicts\": ");
        pkg_list_json(d, b, val[PK_CONFLICTS] ? val[PK_CONFLICTS] : (char *)"");
        sb_add(d, b, ",\n \"module\": ");
        if (!s_cmp(kind, "module")) {
            sb_add(d, b, "{\"name\": ");
            json_str(d, b, trim_in_place(val[PK_MODULE]));
            sb_add(d, b, ", \"abi\": ");
            json_str(d, b, abi && abi->value ? abi->value : "");
            sb_addc(d, b, '}');
        } else sb_add(d, b, "null");
        sb_add(d, b, ",\n \"app\": ");
        if (!s_cmp(kind, "app")) {
            char *id = trim_in_place(val[PK_APP]);
            sb_add(d, b, "{\"id\": ");
            json_str(d, b, id);
            sb_add(d, b, ", \"desktop\": \"/usr/share/applications/");
            sb_add(d, b, id);
            sb_add(d, b, ".desktop\", \"exec\": ");
            if (val[PK_EXEC] && *trim_in_place(val[PK_EXEC])) json_str(d, b, trim_in_place(val[PK_EXEC]));
            else { sb_add(d, b, "\"builtin:"); sb_add(d, b, id); sb_addc(d, b, '"'); }
            sb_addc(d, b, '}');
        } else sb_add(d, b, "null");
        sb_add(d, b, ",\n \"core\": ");
        if (!s_cmp(kind, "core")) {
            sb_add(d, b, "{\"abi\": ");
            json_str(d, b, abi && abi->value ? abi->value : "");
            sb_add(d, b, ", \"image\": \"/boot/kernel.bin\", \"patchable_from\": null}");
        } else sb_add(d, b, "null");
        sb_add(d, b, ",\n \"patch\": null,\n \"files\": [");
        w = split_words(d, val[PK_FILES] ? val[PK_FILES] : "", &nw);
        for (i = 0; w && i < nw && rc == DV_OK; i++) {
            char *eq = w[i], *disk = w[i], *repo;
            unsigned long dl;
            while (*eq && *eq != '=') eq++;
            if (!*eq || eq == w[i] || !eq[1]) { rc = fail(d, "packages: a files entry is not DISK=REPO: ", w[i]); break; }
            *eq = 0;
            repo = eq + 1;
            dl = s_len(disk);
            if (disk[dl - 1] == '/') {
                unsigned long rl = s_len(repo);
                if (repo[rl - 1] == '/') repo[rl - 1] = 0;
                rc = pkg_tree_json(d, b, &first, disk, repo, seen, name, nfiles, 0);
            } else rc = pkg_file_json(d, b, &first, disk, repo, seen, name, nfiles);
        }
        d_free(d, w);
        if (rc == DV_OK && first && s_cmp(kind, "meta")) {
            /* optional = 1: e.g. a port whose upstream tarball this build did not have */
            if (val[PK_OPTIONAL] && pkg_truth(trim_in_place(val[PK_OPTIONAL]))) *skip = 1;
            else rc = fail(d, "packages: a package with no files: ", rel);
        }
        sb_add(d, b, first ? "],\n \"notes\": []\n}\n" : "\n ],\n \"notes\": []\n}\n");
    }
    for (k = 0; k < PKG_KEYS; k++) d_free(d, val[k]);
    free_file(d, f);
    return rc;
}

static int pkg_names_load(struct dvm *d, const char *dir, char **data, char ***w, int *nw);

static int builtin_packages(struct dvm *d, int argc, char **argv)
{
    char dir[PATH_CAP], out[PATH_CAP], p[PATH_CAP], *names = 0, **list, *s, name[48], kind[16];
    char *ntxt = 0, **nw = 0, *hit = 0;
    struct sb listing, msg;
    struct pkg_seen seen;
    int n, i, j, rc = DV_OK, count = 0, nn = -1, skip;
    unsigned long nfiles = 0;
    if (argc != 3) return fail(d, "packages wants PKGDIR OUTDIR LIST", 0);
    abs_path(d, d->cwd, argv[0], dir, sizeof dir);
    abs_path(d, d->cwd, argv[1], out, sizeof out);
    n = d->h->list_dir(d->h->ctx, dir, &names);
    if (n < 0) return fail(d, "packages: no such directory: ", dir);
    if (d->h->mkdir_p(d->h->ctx, out) < 0) { d_free(d, names); return fail(d, "cannot make ", out); }
    /* the manifests of the last run go (a package may be gone) */
    {
        char *old = 0, *o;
        int on = d->h->list_dir(d->h->ctx, out, &old), j;
        o = old;
        for (j = 0; j < on; j++) {
            unsigned long l = s_len(o);
            if (l > 5 && !s_cmp(o + l - 5, ".json")) {
                struct sb rm;
                rm.p = 0; rm.n = rm.cap = 0;
                sb_add(d, &rm, out); sb_addc(d, &rm, '/'); sb_add(d, &rm, o);
                if (rm.p) d->h->remove(d->h->ctx, rm.p);
                sb_free(d, &rm);
            }
            o += l + 1;
        }
        d_free(d, old);
    }
    rc = pkg_names_load(d, dir, &ntxt, &nw, &nn);
    if (rc == DV_OK && nn > 0) {
        hit = (char *)d_alloc(d, (unsigned long)nn);
        if (!hit) rc = fail(d, "out of memory", 0);
        for (j = 0; hit && j < nn; j++) hit[j] = 0;
    }
    if (rc != DV_OK) { d_free(d, ntxt); d_free(d, nw); d_free(d, names); return rc; }
    list = (char **)d_alloc(d, (unsigned long)(n + 1) * sizeof(char *));
    if (!list) { d_free(d, ntxt); d_free(d, nw); d_free(d, hit); d_free(d, names); return fail(d, "out of memory", 0); }
    s = names;
    for (i = 0; i < n; i++) { list[i] = s; s += s_len(s) + 1; }
    sort_strs(list, n);
    listing.p = 0; listing.n = listing.cap = 0;
    seen.path = 0; seen.owner = 0; seen.n = seen.cap = 0;
    for (i = 0; i < n && rc == DV_OK; i++) {
        unsigned long l = s_len(list[i]);
        struct sb b, rel;
        if (l < 5 || s_cmp(list[i] + l - 4, ".pkg") || list[i][0] == '.') continue;
        b.p = 0; b.n = b.cap = 0;
        rel.p = 0; rel.n = rel.cap = 0;
        /* the file relative to the root (read_build_file wants that) */
        sb_add(d, &rel, argv[0]);
        sb_addc(d, &rel, '/');
        sb_add(d, &rel, list[i]);
        skip = 0;
        rc = pkg_one(d, rel.p ? rel.p : "", &b, name, kind, &seen, &nfiles, &skip);
        sb_free(d, &rel);
        if (rc == DV_OK) {
            /* the file must be named after the package */
            if (l - 4 != s_len(name) || s_ncmp(list[i], name, l - 4))
                rc = fail(d, "packages: the file is not named after its package: ", list[i]);
        }
        if (rc == DV_OK && nn >= 0) {       /* every package is in names.txt, with its kind */
            for (j = 0; j < nn; j++) if (!s_cmp(nw[2 * j], name)) break;
            if (j == nn) rc = fail(d, "packages: not listed in names.txt: ", name);
            else if (s_cmp(nw[2 * j + 1], kind)) rc = fail(d, "packages: names.txt gives another kind for ", name);
            else hit[j] = 1;
        }
        if (rc == DV_OK && skip) {
            struct sb m;
            m.p = 0; m.n = m.cap = 0;
            sb_add(d, &m, "dvmake: packages: ");
            sb_add(d, &m, name);
            sb_add(d, &m, " has no files (optional): left out");
            logs(d, m.p ? m.p : "");
            sb_free(d, &m);
        } else if (rc == DV_OK) {
            struct sb mp;
            mp.p = 0; mp.n = mp.cap = 0;
            sb_add(d, &mp, out); sb_addc(d, &mp, '/'); sb_add(d, &mp, name); sb_add(d, &mp, ".json");
            if (d->h->write_file(d->h->ctx, mp.p, b.p ? b.p : "", b.n, 0) < 0) rc = fail(d, "cannot write ", mp.p);
            sb_free(d, &mp);
            sb_add(d, &listing, name);
            sb_addc(d, &listing, ' ');
            sb_add(d, &listing, kind);
            sb_addc(d, &listing, ' ');
            sb_add(d, &listing, argv[1]);
            sb_addc(d, &listing, '/');
            sb_add(d, &listing, name);
            sb_add(d, &listing, ".json\n");
            count++;
        }
        sb_free(d, &b);
    }
    for (j = 0; rc == DV_OK && j < nn; j++)
        if (!hit[j]) rc = fail(d, "packages: names.txt lists a package with no .pkg: ", nw[2 * j]);
    if (rc == DV_OK) {
        abs_path(d, d->cwd, argv[2], p, sizeof p);
        if (d->h->write_file(d->h->ctx, p, listing.p ? listing.p : "", listing.n, 0) < 0) rc = fail(d, "cannot write ", p);
    }
    if (rc == DV_OK) {
        msg.p = 0; msg.n = msg.cap = 0;
        sb_add(d, &msg, "dvmake: packages: ");
        sb_addnum(d, &msg, count);
        sb_add(d, &msg, " packages, ");
        sb_addnum(d, &msg, (long)nfiles);
        sb_add(d, &msg, " files");
        logs(d, msg.p ? msg.p : "dvmake: packages");
        sb_free(d, &msg);
    }
    for (i = 0; i < seen.n; i++) { d_free(d, seen.path[i]); d_free(d, seen.owner[i]); }
    d_free(d, seen.path);
    d_free(d, seen.owner);
    sb_free(d, &listing);
    d_free(d, list);
    d_free(d, names);
    d_free(d, ntxt);
    d_free(d, nw);
    d_free(d, hit);
    return rc;
}

/* PKGDIR/names.txt: every package name ("<name> <kind>" lines; "renamed OLD
 * NEW" lines and # comments are skipped here).  The words of the file go to
 * *w (each NUL-terminated, in place); *nw: how many names (pairs at w[2i],
 * w[2i+1]).  No file: *nw = -1. */
static int pkg_names_load(struct dvm *d, const char *dir, char **data, char ***w, int *nw)
{
    struct sb p;
    unsigned long len = 0, i;
    int n = 0, cap = 0, words, skip;
    char *s, *tok[3];
    *data = 0; *w = 0; *nw = -1;
    p.p = 0; p.n = p.cap = 0;
    sb_add(d, &p, dir);
    sb_add(d, &p, "/names.txt");
    if (!p.p || d->h->read_file(d->h->ctx, p.p, data, &len) < 0 || !*data) { sb_free(d, &p); *data = 0; return DV_OK; }
    sb_free(d, &p);
    for (i = 0; i < len; i++) if ((*data)[i] == '\n') cap++;
    cap = cap * 2 + 4;
    *w = (char **)d_alloc(d, (unsigned long)cap * sizeof(char *));
    if (!*w) return fail(d, "out of memory", 0);
    s = *data;
    while (s < *data + len) {
        char *e = s;
        while (e < *data + len && *e != '\n') e++;
        *e = 0;
        words = 0;
        skip = 0;
        while (*s) {
            while (*s == ' ' || *s == '\t' || *s == '\r') *s++ = 0;
            if (!*s) break;
            if (*s == '#') { *s = 0; break; }
            if (words < 3) tok[words] = s;
            words++;
            while (*s && *s != ' ' && *s != '\t' && *s != '\r') s++;
        }
        if (words && !s_cmp(tok[0], "renamed")) skip = 1;
        if (words && !skip) {
            if (words != 2 || !pkg_name_ok(tok[0])) return fail(d, "packages: names.txt: not \"<name> <kind>\": ", tok[0]);
            (*w)[2 * n] = tok[0];
            (*w)[2 * n + 1] = tok[1];
            n++;
        }
        s = e + 1;
    }
    *nw = n;
    return DV_OK;
}

/* ---- kmax KERNEL STAGE2 */
static int builtin_kmax(struct dvm *d, int argc, char **argv)
{
    char *k = 0, *s = 0;
    unsigned long kl = 0, sl = 0, max;
    int rc = DV_OK;
    struct sb t;
    if (argc != 2) return fail(d, "kmax wants KERNEL STAGE2", 0);
    if (read_rel(d, argv[0], &k, &kl) || read_rel(d, argv[1], &s, &sl)) { d_free(d, k); d_free(d, s); return DV_FAIL; }
    t.p = 0; t.n = t.cap = 0;
    if (sl < 8 || m_cmp(s + sl - 8, "KMAX", 4)) rc = fail(d, argv[1], " does not end in the KMAX load limit");
    else {
        max = rd32((const unsigned char *)s + sl - 4);
        if (kl > max) {
            sb_add(d, &t, "kernel.bin is ");
            sb_addnum(d, &t, (long)kl);
            sb_add(d, &t, " bytes; the boot loader loads at most ");
            sb_addnum(d, &t, (long)max);
            rc = fail(d, t.p ? t.p : "kernel too big", 0);
        } else if (kl > 1039872 && (kl < 16 || m_cmp(k + 4, "DVKL", 4))) {
            rc = fail(d, "the kernel is over 1 MB but has no layout-2 header (DVKL)", 0);
        } else {
            sb_add(d, &t, "kernel.bin is ");
            sb_addnum(d, &t, (long)kl);
            sb_add(d, &t, " bytes; the boot loader loads at most ");
            sb_addnum(d, &t, (long)max);
            logs(d, t.p ? t.p : "kmax ok");
        }
    }
    sb_free(d, &t);
    d_free(d, k);
    d_free(d, s);
    return rc;
}

/* ---- kabi SRC OUT [VAR] (tools/kabi.py)
 * The module ABI hash, version 2: kabi_canon.c, the same C
 * file tools/kabi.py runs on the PC -- the interface modules can use
 * (kexports.c's exports, what their declarations reach, module.h's
 * contract), so new functions, declarations and files leave it unchanged.
 * OUT gets "#define KABI_HASH "<16 hex digits>"" (rewritten only when it
 * changes); VAR, if given, the 16 digits (for `output ... /lib/modules/$(VAR)/...`). */
#include "../../kernel/kabi_canon.c"      /* the kernel's module ABI canonicaliser */

struct kabi_ctx { struct dvm *d; char dir[PATH_CAP]; };

static void *kabi_alloc(void *ctx, unsigned long n) { return d_alloc(((struct kabi_ctx *)ctx)->d, n ? n : 1); }
static void kabi_free(void *ctx, void *p) { d_free(((struct kabi_ctx *)ctx)->d, p); }
static int kabi_read(void *ctx, const char *name, char **data, unsigned long *len)
{
    struct kabi_ctx *k = (struct kabi_ctx *)ctx;
    char path[PATH_CAP];
    unsigned long dl = s_len(k->dir), nl = s_len(name);
    if (dl + nl + 1 > sizeof path) return -1;
    m_copy(path, k->dir, dl);
    m_copy(path + dl, name, nl);
    path[dl + nl] = 0;
    return read_rel(k->d, path, data, len) ? -1 : 0;
}

static int builtin_kabi(struct dvm *d, int argc, char **argv)
{
    char *old = 0;
    unsigned long ol = 0, h = 0, canon = 0, i, dl;
    const char *base, *obase, *p;
    char path[PATH_CAP], hex[17], why[96];
    int rc = DV_OK;
    struct sb t;
    struct kabi_ctx *kc;
    struct kabi_io io;
    if (argc != 2 && argc != 3) return fail(d, "kabi wants SRC OUT [VAR]", 0);
    base = argv[0];
    obase = argv[1];
    for (p = argv[0]; *p; p++) if (*p == '/') base = p + 1;
    for (p = argv[1]; *p; p++) if (*p == '/') obase = p + 1;
    dl = (unsigned long)(base - argv[0]);
    kc = (struct kabi_ctx *)d_alloc(d, sizeof *kc);
    if (!kc || dl + 1 > sizeof kc->dir) { d_free(d, kc); return fail(d, "kabi: out of memory", 0); }
    kc->d = d;
    m_copy(kc->dir, argv[0], dl);
    kc->dir[dl] = 0;
    io.ctx = kc;
    io.alloc = kabi_alloc;
    io.free = kabi_free;
    io.read = kabi_read;
    if (kabi_compute(&io, base, obase, &h, &canon, why, sizeof why)) {
        d_free(d, kc);
        return fail(d, "kabi: ", why);
    }
    d_free(d, kc);
    for (i = 0; i < 16; i++) hex[i] = "0123456789abcdef"[(h >> (60 - 4 * i)) & 15];
    hex[16] = 0;
    if (argc == 3) var_set(d, argv[2], hex, 0);
    t.p = 0; t.n = t.cap = 0;
    sb_add(d, &t, "/* kabi.h -- GENERATED by tools/kabi.py (dvmake: kabi) from kexports.c and its headers; do not edit. */\n");
    sb_add(d, &t, "#define KABI_HASH \"");
    sb_add(d, &t, hex);
    sb_add(d, &t, "\"\n");
    if (!d->o->dry_run && t.p) {
        abs_path(d, d->cwd, argv[1], path, sizeof path);
        if (d->h->read_file(d->h->ctx, path, &old, &ol) < 0) old = 0;
        if (!old || ol != t.n || m_cmp(old, t.p, t.n)) {
            if (d->h->write_file(d->h->ctx, path, t.p, t.n, 0) < 0) rc = fail(d, "cannot write ", path);
        }
        d_free(d, old);
    }
    if (rc == DV_OK) {
        sb_free(d, &t);
        sb_add(d, &t, "kabi: KABI_HASH ");
        sb_add(d, &t, hex);
        if (canon != h) sb_add(d, &t, " (pinned)");
        logs(d, t.p ? t.p : "kabi");
    }
    sb_free(d, &t);
    return rc;
}

/* ---- ksyms (tools/mksyms.py): the symbol table v2 "KSY2", every function
 * and data object of the kernel; the format and the rules are at the top of
 * kernel/ksyms.c.  The same bytes as mksyms.py's table(). */
#define KS_MAGIC  0x3259534Bul
#define KS_BASE   0x100000ul
#define KS_HDR    64ul
#define KS_LIMIT  (1024ul * 1024)
#define KS_MAXKEY 255ul
#define KS_FUNC   1
#define KS_OBJ    2
#define KS_LOCAL  4
#define KS_AMBIG  8

struct ksym {
    unsigned long addr, esize, size, shndx, idx;
    const char *key;            /* "<file>:<name>" for a local; at most KS_MAXKEY bytes */
    const char *plain;          /* the bare name (in key) */
    int kind, score;
};

/* what ks_table found */
struct kstab {
    struct ksym *s;             /* symtab order */
    int n;
    char *keys;
    unsigned long *secend;      /* per section: its address + size */
    unsigned long t0, t1;       /* .text */
    int *bykey;                 /* the entries in key order */
    int *pos;                   /* entry -> its place in key order */
    int *byaddr;                /* the address index (entries): functions, then objects */
    int naddr, nfunc, nfuncs, nobj, nlocal, nambig, nambigkeys;
};

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

struct elf {
    const unsigned char *b;
    unsigned long len, shoff, shnum, shentsize, shstr;
};

static const unsigned char *elf_sh(struct elf *e, unsigned long i) { return e->b + e->shoff + i * e->shentsize; }
static const char *elf_secname(struct elf *e, unsigned long i)
{
    const unsigned char *s = elf_sh(e, e->shstr), *h = elf_sh(e, i);
    return (const char *)e->b + rd64(s + 24) + rd32(h);
}

static int elf_open(struct elf *e, const char *b, unsigned long len)
{
    e->b = (const unsigned char *)b;
    e->len = len;
    if (len < 64 || m_cmp(b, "\177ELF", 4) || e->b[4] != 2 || e->b[5] != 1) return -1;
    e->shoff = rd64(e->b + 40);
    e->shentsize = rd16(e->b + 58);
    e->shnum = rd16(e->b + 60);
    e->shstr = rd16(e->b + 62);
    if (e->shentsize < 64 || e->shoff + e->shnum * e->shentsize > len || e->shstr >= e->shnum) return -1;
    return 0;
}

/* the first symbol table section, or 0 */
static unsigned long elf_symtab(struct elf *e)
{
    unsigned long i;
    for (i = 1; i < e->shnum; i++) if (rd32(elf_sh(e, i) + 4) == 2) return i;
    return 0;
}

/* key order: key, address, symtab index; address order: address, bare
 * name, symtab index */
static int ks_cmp(const struct ksym *s, int a, int b, int bykey)
{
    const struct ksym *x = s + a, *y = s + b;
    int c;
    if (bykey) {
        c = s_cmp(x->key, y->key);
        if (c) return c;
        if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    } else {
        if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
        c = s_cmp(x->plain, y->plain);
        if (c) return c;
    }
    if (x->idx != y->idx) return x->idx < y->idx ? -1 : 1;
    return 0;
}

/* sort the n entries o[] (bottom-up merge sort; tmp has room for n) */
static void ks_sort(const struct ksym *s, int *o, int *tmp, int n, int bykey)
{
    int w, i;
    for (w = 1; w < n; w *= 2) {
        for (i = 0; i < n; i += 2 * w) {
            int mid = i + w < n ? i + w : n, hi = i + 2 * w < n ? i + 2 * w : n;
            int a = i, b = mid, k = i;
            while (a < mid && b < hi) {
                if (ks_cmp(s, o[a], o[b], bykey) <= 0) tmp[k++] = o[a++];
                else tmp[k++] = o[b++];
            }
            while (a < mid) tmp[k++] = o[a++];
            while (b < hi) tmp[k++] = o[b++];
        }
        for (i = 0; i < n; i++) o[i] = tmp[i];
    }
}

/* the best name of each address in o[0..n) (sorted by address): the global,
 * dot-free, sized one, the first of equals; into out[], returns the count */
static int ks_best(const struct ksym *s, const int *o, int n, int *out)
{
    int i, m = 0;
    for (i = 0; i < n; i++) {
        if (m && s[out[m - 1]].addr == s[o[i]].addr) {
            if (s[o[i]].score > s[out[m - 1]].score) out[m - 1] = o[i];
        } else {
            out[m++] = o[i];
        }
    }
    return m;
}

static void ks_free(struct dvm *d, struct kstab *t)
{
    d_free(d, t->s); d_free(d, t->keys); d_free(d, t->secend);
    d_free(d, t->bykey); d_free(d, t->pos); d_free(d, t->byaddr);
    t->s = 0; t->keys = 0; t->secend = 0; t->bykey = 0; t->pos = 0; t->byaddr = 0;
}

/* every named symbol of an allocated section (mksyms.py symbols()); 0, or
 * -1 (no .text or symbols), -2 (out of memory) */
static int ks_collect(struct dvm *d, struct elf *e, struct kstab *t)
{
    unsigned long i, k, symidx, nsym, textidx = 0, keybytes = 0, kp = 0;
    const unsigned char *sh, *strs, *syms;
    const char *cur;
    int pass;
    for (i = 1; i < e->shnum; i++) if (!textidx && !s_cmp(elf_secname(e, i), ".text")) textidx = i;
    symidx = elf_symtab(e);
    if (!textidx || !symidx) return -1;
    t->t0 = rd64(elf_sh(e, textidx) + 16);
    t->t1 = t->t0 + rd64(elf_sh(e, textidx) + 32);
    t->secend = (unsigned long *)d_alloc(d, e->shnum * sizeof(unsigned long));
    if (!t->secend) return -2;
    for (i = 0; i < e->shnum; i++) t->secend[i] = rd64(elf_sh(e, i) + 16) + rd64(elf_sh(e, i) + 32);
    sh = elf_sh(e, symidx);
    nsym = rd64(sh + 32) / 24;
    syms = e->b + rd64(sh + 24);
    strs = e->b + rd64(elf_sh(e, rd32(sh + 40)) + 24);
    /* pass 0 measures the keys, pass 1 makes the entries */
    for (pass = 0; pass < 2; pass++) {
        if (pass) {
            t->s = (struct ksym *)d_alloc(d, (nsym + 1) * sizeof(struct ksym));
            t->keys = (char *)d_alloc(d, keybytes + 1);
            if (!t->s || !t->keys) return -2;
        }
        cur = "";
        for (k = 1; k < nsym; k++) {
            const unsigned char *s = syms + k * 24;
            unsigned long type = s[4] & 15, bind = s[4] >> 4, shndx = rd16(s + 6), fl = 0, nl, j;
            const char *name = (const char *)strs + rd32(s);
            char *key;
            struct ksym *x;
            if (type == 4) {                                    /* STT_FILE: its basename */
                const char *p;
                cur = name;
                for (p = name; *p; p++) if (*p == '/') cur = p + 1;
                continue;
            }
            if (type > 2 || !name[0] || shndx == 0 || shndx >= 0xFF00 || shndx >= e->shnum) continue;
            if (!(rd64(elf_sh(e, shndx) + 8) & 2)) continue;  /* SHF_ALLOC */
            nl = s_len(name);
            if (bind == 0 && cur[0]) fl = s_len(cur) + 1;
            if (fl + nl > KS_MAXKEY) {
                if (fl > KS_MAXKEY) fl = KS_MAXKEY;
                nl = KS_MAXKEY - fl;
            }
            if (!pass) { keybytes += fl + nl + 1; continue; }
            x = t->s + t->n++;
            key = t->keys + kp;
            if (fl) {
                unsigned long cl = s_len(cur);
                for (j = 0; j < fl; j++) key[j] = j < cl ? cur[j] : ':';
            }
            m_copy(key + fl, name, nl);
            key[fl + nl] = 0;
            kp += fl + nl + 1;
            x->key = key;
            x->plain = key;
            x->idx = k;
            x->addr = rd64(s + 8);
            x->esize = rd64(s + 16);
            x->shndx = shndx;
            x->kind = shndx == textidx ? KS_FUNC : KS_OBJ;
            if (bind == 0) {
                x->kind |= KS_LOCAL;
                for (j = 0; key[j]; j++) if (key[j] == ':') { x->plain = key + j + 1; break; }
            }
            {
                const char *p;
                int dot = 0;
                for (p = x->plain; *p; p++) if (*p == '.') dot = 1;
                x->score = (bind ? 4 : 0) + (dot ? 0 : 2) + (x->esize ? 1 : 0);
            }
        }
    }
    return 0;
}

/* sizes, the key order and the address index (mksyms.py layout()) */
static int ks_layout(struct dvm *d, struct kstab *t)
{
    struct ksym *s = t->s;
    int n = t->n, i, j, nf = 0, no = 0, nfb, nob;
    int *o = (int *)d_alloc(d, (unsigned long)(n + 1) * sizeof(int));
    int *tmp = (int *)d_alloc(d, (unsigned long)(n + 1) * sizeof(int));
    int *best = (int *)d_alloc(d, (unsigned long)(n + 1) * sizeof(int));
    d_free(d, t->bykey); d_free(d, t->pos); d_free(d, t->byaddr);
    t->bykey = (int *)d_alloc(d, (unsigned long)(n + 1) * sizeof(int));
    t->pos = (int *)d_alloc(d, (unsigned long)(n + 1) * sizeof(int));
    t->byaddr = (int *)d_alloc(d, (unsigned long)(n + 1) * sizeof(int));
    if (!o || !tmp || !best || !t->bykey || !t->pos || !t->byaddr) {
        d_free(d, o); d_free(d, tmp); d_free(d, best);
        return -2;
    }
    /* functions: one per address in .text, sized as before (none, or past
     * the next function + 64: up to it; at least 1); aliases alike */
    for (i = 0; i < n; i++) {
        s[i].size = 0;
        if ((s[i].kind & KS_FUNC) && s[i].addr >= t->t0 && s[i].addr < t->t1) o[nf++] = i;
    }
    ks_sort(s, o, tmp, nf, 0);
    nfb = ks_best(s, o, nf, best);
    for (i = 0, j = 0; i < nfb; i++) {
        unsigned long a = s[best[i]].addr, nxt = i + 1 < nfb ? s[best[i + 1]].addr : t->t1;
        unsigned long size = s[best[i]].esize;
        if (size == 0 || a + size > nxt + 64) size = nxt - a;
        if (size < 1) size = 1;
        while (j < nf && s[o[j]].addr == a) s[o[j++]].size = size;
        t->byaddr[i] = best[i];
    }
    t->nfunc = nfb;
    /* objects: the ELF size; none: up to the next object of the section
     * (or its end; 0 at or past it) */
    for (i = 0; i < n; i++) if (s[i].kind & KS_OBJ) o[no++] = i;
    ks_sort(s, o, tmp, no, 0);
    for (i = 0; i < no; i++) {
        struct ksym *x = s + o[i];
        unsigned long nxt;
        if (x->esize) { x->size = x->esize; continue; }
        nxt = t->secend[x->shndx];
        for (j = i + 1; j < no; j++)
            if (s[o[j]].shndx == x->shndx && s[o[j]].addr > x->addr) { nxt = s[o[j]].addr; break; }
        x->size = nxt > x->addr ? nxt - x->addr : 0;
    }
    nob = ks_best(s, o, no, best);
    for (i = 0; i < nob; i++) t->byaddr[nfb + i] = best[i];
    t->naddr = nfb + nob;
    /* key order; a key that occurs more than once is ambiguous */
    for (i = 0; i < n; i++) t->bykey[i] = i;
    ks_sort(s, t->bykey, tmp, n, 1);
    t->nfuncs = t->nobj = t->nlocal = t->nambig = t->nambigkeys = 0;
    for (i = 0; i < n; i++) {
        struct ksym *x = s + t->bykey[i];
        int dup_prev = i > 0 && !s_cmp(s[t->bykey[i - 1]].key, x->key);
        int dup_next = i + 1 < n && !s_cmp(s[t->bykey[i + 1]].key, x->key);
        if (dup_prev || dup_next) x->kind |= KS_AMBIG;
        if (dup_next && !dup_prev) t->nambigkeys++;
        t->pos[t->bykey[i]] = i;
        if (x->kind & KS_FUNC) t->nfuncs++;
        if (x->kind & KS_OBJ) t->nobj++;
        if (x->kind & KS_LOCAL) t->nlocal++;
        if (x->kind & KS_AMBIG) t->nambig++;
    }
    d_free(d, o); d_free(d, tmp); d_free(d, best);
    return 0;
}

/* the table's bytes (mksyms.py encode()); *len; from alloc */
static unsigned char *ks_encode(struct dvm *d, struct kstab *t, unsigned long *len)
{
    struct ksym *s = t->s;
    unsigned long n = (unsigned long)t->n, nrst = (n + 15) / 16, names_len = 0, i, p;
    unsigned long offs_off, sizes_off, addr_off, rst_off, kinds_off, names_off, total;
    const char *prev = "";
    unsigned char *b;
    for (i = 0; i < n; i++) {
        const char *k = s[t->bykey[i]].key;
        unsigned long shared = 0;
        if (i % 16) while (prev[shared] && prev[shared] == k[shared]) shared++;
        names_len += 2 + s_len(k) - shared;
        prev = k;
    }
    offs_off = KS_HDR;
    sizes_off = offs_off + 4 * n;
    addr_off = sizes_off + 4 * n;
    rst_off = addr_off + 4 * (unsigned long)t->naddr;
    kinds_off = rst_off + 4 * nrst;
    names_off = kinds_off + n;
    total = names_off + names_len;
    total += (16 - total % 16) % 16;
    b = (unsigned char *)d_alloc(d, total);
    if (!b) return 0;
    put32(b, KS_MAGIC); put32(b + 4, KS_HDR); put32(b + 8, total); put32(b + 12, KS_BASE);
    put32(b + 16, n); put32(b + 20, (unsigned long)t->naddr); put32(b + 24, (unsigned long)t->nfunc);
    put32(b + 28, offs_off); put32(b + 32, sizes_off); put32(b + 36, kinds_off); put32(b + 40, addr_off);
    put32(b + 44, rst_off); put32(b + 48, names_off);
    put32(b + 52, (unsigned long)t->nobj); put32(b + 56, (unsigned long)t->nlocal); put32(b + 60, (unsigned long)t->nambig);
    for (i = 0; i < n; i++) {
        struct ksym *x = s + t->bykey[i];
        put32(b + offs_off + 4 * i, x->addr - KS_BASE);
        put32(b + sizes_off + 4 * i, x->size < 0xFFFFFFFFul ? x->size : 0xFFFFFFFFul);
        b[kinds_off + i] = (unsigned char)x->kind;
    }
    for (i = 0; i < (unsigned long)t->naddr; i++) put32(b + addr_off + 4 * i, (unsigned long)t->pos[t->byaddr[i]]);
    p = names_off;
    prev = "";
    for (i = 0; i < n; i++) {
        const char *k = s[t->bykey[i]].key;
        unsigned long kl = s_len(k), shared = 0;
        if (i % 16 == 0) put32(b + rst_off + 4 * (i / 16), p - names_off);
        else while (prev[shared] && prev[shared] == k[shared]) shared++;
        b[p++] = (unsigned char)shared;
        b[p++] = (unsigned char)(kl - shared);
        m_copy(b + p, k + shared, kl - shared);
        p += kl - shared;
        prev = k;
    }
    *len = total;
    return b;
}

/* the table for the ELF (mksyms.py table()).  0 and *data/*len, or -1/-2 */
static int ks_table(struct dvm *d, struct elf *e, struct kstab *t, unsigned char **data, unsigned long *len)
{
    int rc;
    t->s = 0; t->keys = 0; t->secend = 0; t->bykey = 0; t->pos = 0; t->byaddr = 0; t->n = 0;
    *data = 0;
    rc = ks_collect(d, e, t);
    if (!rc) rc = ks_layout(d, t);
    if (!rc && !(*data = ks_encode(d, t, len))) rc = -2;
    return rc;
}

static unsigned char *ks_placeholder(struct dvm *d, unsigned long *len)
{
    unsigned char *b = (unsigned char *)d_alloc(d, KS_HDR);
    unsigned long i;
    if (!b) return 0;
    put32(b, KS_MAGIC); put32(b + 4, KS_HDR); put32(b + 8, KS_HDR); put32(b + 12, KS_BASE);
    for (i = 28; i <= 48; i += 4) put32(b + i, KS_HDR);
    *len = KS_HDR;
    return b;
}

/* ksyms --placeholder FILE: an empty table; ksyms ELF FILE: ELF's table into
 * FILE.  It is data in the archive behind the core (kernel/bootmods.asm), so
 * linking it in moves nothing it describes: `repeat { ksyms; as; ld }` settles
 * in its second pass, when FILE already holds ELF's table. */
static int builtin_ksyms(struct dvm *d, int argc, char **argv)
{
    char *elfdata = 0, *have = 0;
    unsigned long elflen = 0, wl = 0, hl = 0;
    struct elf e;
    struct kstab k;
    int rc, i;
    unsigned char *want = 0;
    struct sb t;
    if (argc == 2 && !s_cmp(argv[0], "--placeholder")) {
        unsigned long l;
        unsigned char *b = ks_placeholder(d, &l);
        if (!b) return fail(d, "out of memory", 0);
        rc = write_rel(d, argv[1], (const char *)b, l);
        d_free(d, b);
        return rc;
    }
    if (argc != 2) return fail(d, "ksyms wants ELF FILE (or --placeholder FILE)", 0);
    if (read_rel(d, argv[0], &elfdata, &elflen)) return DV_FAIL;
    if (elf_open(&e, elfdata, elflen)) { d_free(d, elfdata); return fail(d, "ksyms: not an ELF64 file: ", argv[0]); }
    rc = ks_table(d, &e, &k, &want, &wl);
    if (rc) {
        ks_free(d, &k);
        d_free(d, want);
        d_free(d, elfdata);
        return rc == -1 ? fail(d, "ksyms: no .text or symbols in ", argv[0]) : fail(d, "out of memory", 0);
    }
    {
        char p[PATH_CAP];
        abs_path(d, d->cwd, argv[1], p, sizeof p);
        if (d->h->read_file(d->h->ctx, p, &have, &hl) < 0) have = 0;
    }
    t.p = 0; t.n = t.cap = 0;
    if (wl > KS_LIMIT) rc = fail(d, "ksyms: the symbol table passes 1 MiB", 0);
    else if (have && hl == wl && !m_cmp(have, want, wl)) {
        if (k.nambigkeys) {
            sb_add(d, &t, "ksyms: warning: ");
            sb_addnum(d, &t, k.nambigkeys);
            sb_add(d, &t, k.nambigkeys == 1 ? " ambiguous key" : " ambiguous keys");
            sb_add(d, &t, ", left out of name lookup:");
            for (i = 0; i < k.n; i++) {
                struct ksym *x = k.s + k.bykey[i];
                if ((x->kind & KS_AMBIG) && (i == 0 || s_cmp(k.s[k.bykey[i - 1]].key, x->key))) {
                    sb_addc(d, &t, ' ');
                    sb_add(d, &t, x->key);
                }
            }
            logs(d, t.p ? t.p : "ksyms: warning: ambiguous keys");
            sb_free(d, &t);
        }
        sb_add(d, &t, "ksyms: ");
        sb_addnum(d, &t, k.n);
        sb_add(d, &t, " keys: ");
        sb_addnum(d, &t, k.nfuncs);
        sb_add(d, &t, " functions (");
        sb_addnum(d, &t, k.nfunc);
        sb_add(d, &t, " addresses), ");
        sb_addnum(d, &t, k.nobj);
        sb_add(d, &t, " objects, ");
        sb_addnum(d, &t, k.nlocal);
        sb_add(d, &t, " local, ");
        sb_addnum(d, &t, k.nambigkeys);
        sb_add(d, &t, " ambiguous; table ");
        sb_addnum(d, &t, (long)wl);
        sb_add(d, &t, " bytes, settled");
        logs(d, t.p ? t.p : "ksyms: settled");
        rc = DV_SETTLED;
    } else {
        rc = write_rel(d, argv[1], (const char *)want, wl);
    }
    sb_free(d, &t);
    d_free(d, have);
    ks_free(d, &k);
    d_free(d, want);
    d_free(d, elfdata);
    return rc;
}

/* ---- elf2bin ELF BIN: the flat image, as `objcopy -O binary` makes it:
 * every allocated section with contents at its address minus the lowest
 * one, the gaps zero, up to the end of the highest */
static int builtin_elf2bin(struct dvm *d, int argc, char **argv)
{
    char *b = 0;
    unsigned long len = 0, i, lo = ~0ul, hi = 0;
    struct elf e;
    unsigned char *out;
    int rc;
    if (argc != 2) return fail(d, "elf2bin wants ELF BIN", 0);
    if (read_rel(d, argv[0], &b, &len)) return DV_FAIL;
    if (elf_open(&e, b, len)) { d_free(d, b); return fail(d, "elf2bin: not an ELF64 file: ", argv[0]); }
    for (i = 1; i < e.shnum; i++) {
        const unsigned char *h = elf_sh(&e, i);
        unsigned long type = rd32(h + 4), flags = rd64(h + 8), addr = rd64(h + 16), size = rd64(h + 32);
        if (!(flags & 2) || type == 8 || !size) continue;       /* SHF_ALLOC, not NOBITS */
        if (addr < lo) lo = addr;
        if (addr + size > hi) hi = addr + size;
    }
    if (lo >= hi || hi - lo > (64ul << 20)) { d_free(d, b); return fail(d, "elf2bin: no image in ", argv[0]); }
    out = (unsigned char *)d_alloc(d, hi - lo);
    if (!out) { d_free(d, b); return fail(d, "out of memory", 0); }
    for (i = 1; i < e.shnum; i++) {
        const unsigned char *h = elf_sh(&e, i);
        unsigned long type = rd32(h + 4), flags = rd64(h + 8), addr = rd64(h + 16), off = rd64(h + 24),
                      size = rd64(h + 32);
        if (!(flags & 2) || type == 8 || !size) continue;
        if (off + size > len) { d_free(d, out); d_free(d, b); return fail(d, "elf2bin: a section runs past ", argv[0]); }
        m_copy(out + (addr - lo), b + off, size);
    }
    rc = write_rel(d, argv[1], (const char *)out, hi - lo);
    d_free(d, out);
    d_free(d, b);
    return rc;
}

/* ---- panicart PNG C (tools/art/mkpanicart.py) */
#define PA_LIMIT (25ul * 1024)

static int builtin_panicart(struct dvm *d, int argc, char **argv)
{
    char *png = 0;
    unsigned long len = 0, pos = 8, w = 0, h = 0, chans = 0, idl = 0, rawl = 0, stride, y, x, i;
    unsigned char *idat = 0, *raw = 0, *prev = 0, *rle = 0, depth = 0, ctype = 0, inter = 0;
    void *rawv = 0;
    unsigned long nrle = 0, nruns = 0, run = 0;
    int cur = 0, rc = DV_OK;
    struct sb t;
    if (argc != 2) return fail(d, "panicart wants PNG C-FILE", 0);
    if (read_rel(d, argv[0], &png, &len)) return DV_FAIL;
    if (len < 8 || m_cmp(png, "\211PNG\r\n\032\n", 8)) { d_free(d, png); return fail(d, "panicart: not a PNG: ", argv[0]); }
    idat = (unsigned char *)d_alloc(d, len);
    if (!idat) { d_free(d, png); return fail(d, "out of memory", 0); }
    while (pos + 12 <= len) {
        const unsigned char *c = (const unsigned char *)png + pos;
        unsigned long n = be32(c);
        if (pos + 12 + n > len) break;
        if (!m_cmp(c + 4, "IHDR", 4) && n >= 13) {
            w = be32(c + 8); h = be32(c + 12); depth = c[16]; ctype = c[17]; inter = c[20];
        } else if (!m_cmp(c + 4, "IDAT", 4)) {
            m_copy(idat + idl, c + 8, n);
            idl += n;
        } else if (!m_cmp(c + 4, "IEND", 4)) break;
        pos += 12 + n;
    }
    chans = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 4 ? 2 : ctype == 6 ? 4 : 0;
    if (depth != 8 || !chans || inter || !w || !h || w > 8192 || h > 8192) {
        rc = fail(d, "panicart: need an 8-bit grey/RGB(A) non-interlaced PNG", 0);
        goto out;
    }
    stride = w * chans;
    if (d->h->inflate(d->h->ctx, idat, idl, &rawv, &rawl, (stride + 1) * h + 1) < 0 || rawl < (stride + 1) * h) {
        rc = fail(d, "panicart: the image data does not inflate", 0);
        goto out;
    }
    raw = (unsigned char *)rawv;
    prev = (unsigned char *)d_alloc(d, stride);
    rle = (unsigned char *)d_alloc(d, PA_LIMIT + 16);
    if (!prev || !rle) { rc = fail(d, "out of memory", 0); goto out; }
    for (y = 0; y < h && rc == DV_OK; y++) {
        unsigned char *line = raw + y * (stride + 1) + 1, f = line[-1];
        for (i = 0; i < stride; i++) {
            unsigned long a = i >= chans ? line[i - chans] : 0, b = prev[i], c = i >= chans ? prev[i - chans] : 0;
            if (f == 1) line[i] = (unsigned char)(line[i] + a);
            else if (f == 2) line[i] = (unsigned char)(line[i] + b);
            else if (f == 3) line[i] = (unsigned char)(line[i] + ((a + b) >> 1));
            else if (f == 4) {
                long pa = (long)b - (long)c, pb = (long)a - (long)c, pc = (long)a + (long)b - 2 * (long)c;
                unsigned long pr;
                if (pa < 0) pa = -pa;
                if (pb < 0) pb = -pb;
                if (pc < 0) pc = -pc;
                pr = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                line[i] = (unsigned char)(line[i] + pr);
            }
        }
        for (x = 0; x < w; x++) {
            const unsigned char *px = line + x * chans;
            unsigned long lum = chans >= 3 ? ((unsigned long)px[0] * 299 + (unsigned long)px[1] * 587 +
                                              (unsigned long)px[2] * 114) / 1000 : px[0];
            unsigned long alpha = chans == 2 || chans == 4 ? px[chans - 1] : 255;
            int bit;
            lum = (lum * alpha + 255 * (255 - alpha)) / 255;
            bit = lum < 128;
            if (bit == cur) { run++; continue; }
            /* a run ends: LEB128 */
            {
                unsigned long v = run;
                do {
                    unsigned char byte = (unsigned char)(v & 0x7F);
                    v >>= 7;
                    if (nrle >= PA_LIMIT + 8) break;
                    rle[nrle++] = (unsigned char)(v ? byte | 0x80 : byte);
                } while (v);
            }
            nruns++;
            cur = bit;
            run = 1;
        }
        m_copy(prev, line, stride);
    }
    {
        unsigned long v = run;
        do {
            unsigned char byte = (unsigned char)(v & 0x7F);
            v >>= 7;
            if (nrle >= PA_LIMIT + 8) break;
            rle[nrle++] = (unsigned char)(v ? byte | 0x80 : byte);
        } while (v);
        nruns++;
    }
    if (nrle > PA_LIMIT) { rc = fail(d, "panicart: the picture passes 25 KB", 0); goto out; }
    t.p = 0; t.n = t.cap = 0;
    sb_add(d, &t, "/* panic_art.c -- GENERATED by tools/art/mkpanicart.py from ");
    sb_add(d, &t, argv[0]);
    sb_add(d, &t, "; do not edit.\n * The owner's drawing for the panic screen, 1 bit per pixel as runs\n * (see the tool).  ");
    sb_addnum(d, &t, (long)w); sb_addc(d, &t, 'x'); sb_addnum(d, &t, (long)h);
    sb_add(d, &t, ", "); sb_addnum(d, &t, (long)nruns); sb_add(d, &t, " runs, ");
    sb_addnum(d, &t, (long)nrle); sb_add(d, &t, " bytes. */\n#include <stdint.h>\nconst uint16_t panic_art_w = ");
    sb_addnum(d, &t, (long)w); sb_add(d, &t, ", panic_art_h = "); sb_addnum(d, &t, (long)h);
    sb_add(d, &t, ";\nconst uint32_t panic_art_runs = "); sb_addnum(d, &t, (long)nruns);
    sb_add(d, &t, ", panic_art_bytes = "); sb_addnum(d, &t, (long)nrle);
    sb_add(d, &t, ";\nconst uint8_t panic_art_rle["); sb_addnum(d, &t, (long)nrle); sb_add(d, &t, "] = {\n");
    for (i = 0; i < nrle; i += 24) {
        unsigned long j;
        sb_add(d, &t, "    ");
        for (j = i; j < nrle && j < i + 24; j++) {
            if (j > i) sb_addc(d, &t, ',');
            sb_addnum(d, &t, rle[j]);
        }
        sb_add(d, &t, ",\n");
    }
    sb_add(d, &t, "};\n");
    rc = write_new(d, argv[1], t.p ? t.p : "", t.n);
    if (rc == DV_OK) {
        struct sb m;
        m.p = 0; m.n = m.cap = 0;
        sb_add(d, &m, "panic art: "); sb_addnum(d, &m, (long)w); sb_addc(d, &m, 'x'); sb_addnum(d, &m, (long)h);
        sb_add(d, &m, ", "); sb_addnum(d, &m, (long)nrle); sb_add(d, &m, " bytes");
        logs(d, m.p ? m.p : "panic art");
        sb_free(d, &m);
    }
    sb_free(d, &t);
out:
    d_free(d, prev);
    d_free(d, rle);
    d_free(d, rawv);
    d_free(d, idat);
    d_free(d, png);
    return rc;
}

/* ---- tar OUT MEMBER...: a ustar archive of the members, in
 * the order given.  A MEMBER is NAME=PATH (the file PATH stored as NAME) or a
 * plain PATH (stored under that name).  Every member gets mode 0644, owner 0
 * and time 0, and there are no directory entries: the same files always give
 * the same bytes.  The self-build's kobj.tar is made with it. */
static void put_oct(unsigned char *p, int width, unsigned long v)
{
    int i;
    p[width - 1] = 0;
    for (i = width - 2; i >= 0; i--) { p[i] = (unsigned char)('0' + (v & 7)); v >>= 3; }
}

static int tar_member(struct dvm *d, struct sb *t, const char *name, const char *data, unsigned long len)
{
    unsigned char h[512];
    unsigned long nl = s_len(name), i, sum = 0;
    for (i = 0; i < 512; i++) h[i] = 0;
    if (nl <= 100) m_copy(h, name, nl);
    else {
        /* ustar: prefix (<= 155) '/' name (<= 100) */
        unsigned long cut = nl - 101;
        while (cut < nl && name[cut] != '/') cut++;
        if (cut >= nl || cut > 155) return fail(d, "tar: the name is too long: ", name);
        m_copy(h + 345, name, cut);
        m_copy(h, name + cut + 1, nl - cut - 1);
    }
    put_oct(h + 100, 8, 0644);
    put_oct(h + 108, 8, 0);
    put_oct(h + 116, 8, 0);
    put_oct(h + 124, 12, len);
    put_oct(h + 136, 12, 0);
    h[156] = '0';
    m_copy(h + 257, "ustar", 6);
    h[263] = '0';
    h[264] = '0';
    for (i = 148; i < 156; i++) h[i] = ' ';
    for (i = 0; i < 512; i++) sum += h[i];
    put_oct(h + 148, 7, sum);
    h[155] = ' ';
    sb_addn(d, t, (const char *)h, 512);
    sb_addn(d, t, data, len);
    for (i = 0; i < 512; i++) h[i] = 0;
    sb_addn(d, t, (const char *)h, (512 - len % 512) % 512);
    return d->oom ? fail(d, "out of memory", 0) : DV_OK;
}

static int builtin_tar(struct dvm *d, int argc, char **argv)
{
    struct sb t;
    char name[256];
    unsigned char z[512];
    int i, rc = DV_OK;
    if (argc < 2) return fail(d, "tar wants OUT MEMBER...", 0);
    t.p = 0; t.n = t.cap = 0;
    for (i = 1; i < argc && rc == DV_OK; i++) {
        const char *path = argv[i], *nm = argv[i];
        char *data = 0;
        unsigned long len = 0, k;
        for (k = 0; argv[i][k] && argv[i][k] != '='; k++) ;
        if (argv[i][k] == '=') {
            if (k == 0 || k >= sizeof name || !argv[i][k + 1]) { rc = fail(d, "tar: a bad member: ", argv[i]); break; }
            m_copy(name, argv[i], k);
            name[k] = 0;
            nm = name;
            path = argv[i] + k + 1;
        }
        if (read_rel(d, path, &data, &len)) { rc = DV_FAIL; break; }
        rc = tar_member(d, &t, nm, data, len);
        d_free(d, data);
    }
    if (rc == DV_OK) {
        for (i = 0; i < 512; i++) z[i] = 0;
        sb_addn(d, &t, (const char *)z, 512);
        sb_addn(d, &t, (const char *)z, 512);
        rc = d->oom ? fail(d, "out of memory", 0) : write_rel(d, argv[0], t.p, t.n);
    }
    if (rc == DV_OK) {
        struct sb m;
        m.p = 0; m.n = m.cap = 0;
        sb_add(d, &m, "dvmake: tar ");
        sb_add(d, &m, argv[0]);
        sb_add(d, &m, ": ");
        sb_addnum(d, &m, argc - 1);
        sb_add(d, &m, " files, ");
        sb_addnum(d, &m, (long)t.n);
        sb_add(d, &m, " bytes");
        logs(d, m.p ? m.p : "dvmake: tar");
        sb_free(d, &m);
    }
    sb_free(d, &t);
    return rc;
}

/* ---- dvpatch [--kabi HASH] [--no-layout] PREV NEW OUT RESULT OBJ...: this release's core patch,
 * made by user/build/dvpatch.c over this host's files.
 *   PREV    the previous release's kobj.tar, unpacked (the self-build unpacks
 *           the release tool's PREV disk there), or "-" when there is none. Its
 *           member `release` names that release (the `from` of the patch);
 *           `kabi`, when there is one, its core ABI hash.
 *   NEW     the directory of this build's core objects (kernel)
 *   OUT     the patch (OUT.dvlp, from PREV's release to "this"); written, and
 *           declared an output (disk path "-"), only when the core can be
 *           patched live
 *   RESULT  always written.  Its first line is the self-build's marker text,
 *           "core-patch <from> -> this: <n> functions" or "core-patch none
 *           (<reason>)"; a patch adds the lines "from <rel>", "to this",
 *           "funcs <n>", "file <OUT>" and "to_offset <byte offset of the
 *           patch's 12-byte to_rel field>" (the release tool writes the release's
 *           real name there when it publishes it), and "start <functions>" when
 *           some of the changed ones only run at the start.
 *   OBJ...  the core's objects, in link order (names in NEW and in PREV)
 *   --kabi  this core's ABI hash (KABI_HASH): it must equal PREV's `kabi`
 *           (rule 1); without it PREV must have none either
 *   --no-layout  objects without .note.dvlayout (gcc's): skip that check
 * A core that cannot be patched live (or a PREV that is not usable) is not a
 * failure: the release then ships its core package alone.  Only an
 * unwritable RESULT fails the step.
 *
 * dvpatch --mods [--kabi HASH] [--no-layout] PREV NEW OUT RESULT NAME...: the add-ons.
 * PREV/mod/NAME.ko is the one that runs now (the release tool puts it there; PREV/mod/release: its
 * release), NEW/NAME.ko this
 * build's.  For each that changed OUT/NAME.dvlp is made and declared an output,
 * and RESULT (always written) gets a line after its first one, "mod-patch
 * <made> made, <n> not":
 *   NAME ok <functions> <to_offset> <file>
 *   NAME start <functions> <to_offset> <file> <what>   the same, but <what>
 *                 only runs when the add-on starts: a reload does more
 *   NAME none <why>                                    a reload, or a restart;
 *                 always for an add-on that is swapped while it runs (modlive.h) */
static void *dp_alloc(void *ctx, unsigned long n)
{
    struct dvm *d = (struct dvm *)ctx;
    return d->h->alloc(d->h->ctx, n ? n : 1);     /* not d_alloc: running short is dvpatch's own failure */
}
static void dp_release(void *ctx, void *p)
{
    struct dvm *d = (struct dvm *)ctx;
    if (p) d->h->release(d->h->ctx, p);
}
static int dp_read(void *ctx, const char *path, char **data, unsigned long *len)
{
    struct dvm *d = (struct dvm *)ctx;
    *data = 0;
    return d->h->read_file(d->h->ctx, path, data, len);
}
static int dp_write(void *ctx, const char *path, const char *data, unsigned long len)
{
    struct dvm *d = (struct dvm *)ctx;
    return d->h->write_file(d->h->ctx, path, data, len, 0);
}
static void dp_log(void *ctx, const char *line) { logs((struct dvm *)ctx, line); }

/* the first word of a small file into out ("" when it has none); 0, or -1 when it cannot be read */
static int file_word(struct dvm *d, const char *dir, const char *name, char *out, unsigned long cap)
{
    char p[PATH_CAP], *data = 0;
    unsigned long len = 0, i = 0, k = 0;
    out[0] = 0;
    abs_path(d, dir, name, p, sizeof p);
    if (d->h->read_file(d->h->ctx, p, &data, &len) < 0 || !data) return -1;
    while (i < len && is_space(data[i])) i++;
    while (i < len && data[i] && !is_space(data[i]) && k + 1 < cap) out[k++] = data[i++];
    out[k] = 0;
    d_free(d, data);
    return 0;
}

/* the written patch: its function count and the file offset of to_rel; 0 or -1 */
static int dvlp_facts(struct dvm *d, const char *path, long *nfuncs, long *to_off)
{
    char *b = 0;
    unsigned long len = 0, i;
    struct elf e;
    int rc = -1;
    if (d->h->read_file(d->h->ctx, path, &b, &len) < 0 || !b) return -1;
    if (elf_open(&e, b, len) == 0) {
        for (i = 1; i < e.shnum; i++) {
            const unsigned char *h = elf_sh(&e, i);
            unsigned long off = rd64(h + 24), size = rd64(h + 32);
            if (s_cmp(elf_secname(&e, i), ".dvlp") || size < 88 || off + size > len) continue;
            if (rd32(e.b + off) != 0x504C5644ul) break;         /* DVLP_MAGIC */
            *nfuncs = (long)rd32(e.b + off + 56);
            *to_off = (long)off + 20;
            rc = 0;
            break;
        }
    }
    d_free(d, b);
    return rc;
}

/* does a new version of this add-on take over while it runs (mod_info.flags: MOD_F_LIVE, kernel/modlive.h)? */
static int ko_live(const char *b, unsigned long len)
{
    struct elf e;
    unsigned long i;
    if (elf_open(&e, b, len)) return 0;
    for (i = 1; i < e.shnum; i++) {
        const unsigned char *h = elf_sh(&e, i);
        unsigned long off = rd64(h + 24), size = rd64(h + 32);
        if (s_cmp(elf_secname(&e, i), ".modinfo") || size < 8 || off + size > len) continue;
        return rd32(e.b + off) == 0x494D5644ul && (e.b[off + 6] & 4) != 0;      /* MOD_MAGIC */
    }
    return 0;
}

/* dvp_build's host */
static void dp_host(struct dvm *d, struct dvp_host *ph)
{
    ph->ctx = d;
    ph->alloc = dp_alloc;
    ph->release = dp_release;
    ph->read_file = dp_read;
    ph->write_file = dp_write;
    ph->log = dp_log;
}

/* a path as the outputs list has it: from the tree's top */
static const char *dp_rel(struct dvm *d, const char *full, const char *given)
{
    unsigned long rl = s_len(d->o->root);
    return !s_ncmp(full, d->o->root, rl) && full[rl] == '/' ? full + rl + 1 : given;
}

/* dvpatch --mods (above) */
static int dvpatch_mods(struct dvm *d, int no_layout, const char *kabi, int argc, char **argv)
{
    struct dvp_host ph;
    struct dvp_opts po;
    struct sb res, line;
    char why[256], from[64], pkabi[64], fname[80], *paths, *prev, *nw, *out, *old, *neu, *pf;
    const char *none = 0;
    int i, rc = DV_OK, made = 0, not = 0;
    if (argc < 4) return fail(d, "dvpatch --mods wants [--kabi HASH] [--no-layout] PREV NEW OUT RESULT NAME...", 0);
    paths = (char *)d_alloc(d, 6 * PATH_CAP);
    if (!paths) return fail(d, "out of memory", 0);
    prev = paths; nw = paths + PATH_CAP; out = paths + 2 * PATH_CAP;
    old = paths + 3 * PATH_CAP; neu = paths + 4 * PATH_CAP; pf = paths + 5 * PATH_CAP;
    abs_path(d, d->cwd, argv[0], prev, PATH_CAP);
    abs_path(d, d->cwd, argv[1], nw, PATH_CAP);
    abs_path(d, d->cwd, argv[2], out, PATH_CAP);
    dp_host(d, &ph);
    if (!s_cmp(argv[0], "-")) none = "no previous release";
    else if ((file_word(d, prev, "mod/release", from, sizeof from) < 0 || !from[0]) &&
             (file_word(d, prev, "release", from, sizeof from) < 0 || !from[0] || !s_cmp(from, "this")))
        none = "the previous release is not known";
    else if (s_len(from) > 11) none = "the previous release's name is longer than 11 characters";
    else if (file_word(d, prev, "kabi", pkabi, sizeof pkabi) < 0 || s_cmp(pkabi, kabi)) none = "the core ABI changed";
    line.p = 0; line.n = line.cap = 0;
    for (i = 4; i < argc && rc == DV_OK; i++) {
        char *a = 0, *b = 0;
        unsigned long al = 0, bl = 0, k = 0, j;
        long nf = 0, off = 0;
        int have, r, live;
        const char *src = argv[i];
        while (src[k] && k + 6 < sizeof fname) { fname[k] = src[k]; k++; }
        for (j = 0; j < 4; j++) fname[k + j] = ".ko"[j];
        abs_path(d, prev, "mod", old, PATH_CAP);
        abs_path(d, old, fname, old, PATH_CAP);
        abs_path(d, nw, fname, neu, PATH_CAP);
        for (j = 0; j < 6; j++) fname[k + j] = ".dvlp"[j];
        abs_path(d, out, fname, pf, PATH_CAP);
        d->h->remove(d->h->ctx, pf);                /* never a stale patch */
        if (none) continue;
        have = d->h->read_file(d->h->ctx, old, &a, &al) >= 0 && a && d->h->read_file(d->h->ctx, neu, &b, &bl) >= 0 && b;
        r = have && al == bl && !m_cmp(a, b, al);
        live = have && ko_live(a, al);
        d_free(d, a);
        d_free(d, b);
        if (!have || r) continue;                   /* nothing of it runs now, or the same */
        if (live) {                                 /* the patcher takes none for the one that runs */
            sb_add(d, &line, argv[i]);
            sb_add(d, &line, " none it is swapped while it runs\n");
            not++;
            continue;
        }
        po.old_dir = po.new_dir = "";
        po.nobjs = 0;
        po.objs = 0;
        po.old_elf = old;
        po.new_elf = neu;
        po.mod = argv[i];
        po.from_rel = from;
        po.to_rel = "this";
        po.kabi = 0;
        po.out = pf;
        po.no_layout = no_layout;
        po.verbose = 1;
        why[0] = 0;
        r = dvp_build(&ph, &po, why, sizeof why);
        if (r == DVP_OK && dvlp_facts(d, pf, &nf, &off)) { r = DVP_ERROR; s_copy(why, "the patch dvpatch wrote cannot be read back", sizeof why); }
        sb_add(d, &line, argv[i]);
        if (r == DVP_OK) {
            const char *rel = dp_rel(d, pf, pf);
            sb_add(d, &line, why[0] ? " start " : " ok ");
            sb_addnum(d, &line, nf);
            sb_addc(d, &line, ' ');
            sb_addnum(d, &line, off);
            sb_addc(d, &line, ' ');
            sb_add(d, &line, rel);
            if (why[0]) { sb_addc(d, &line, ' '); sb_add(d, &line, why); }
            rc = add_output(d, rel, "-");
            made++;
        } else {
            d->h->remove(d->h->ctx, pf);
            sb_add(d, &line, " none ");
            sb_add(d, &line, why[0] ? why : "dvpatch failed");
            not++;
        }
        sb_addc(d, &line, '\n');
    }
    res.p = 0; res.n = res.cap = 0;
    sb_add(d, &res, "dvmake: mod-patch ");
    if (none) {
        sb_add(d, &res, "none (");
        sb_add(d, &res, none);
        sb_add(d, &res, ")");
    } else {
        sb_addnum(d, &res, made);
        sb_add(d, &res, " made, ");
        sb_addnum(d, &res, not);
        sb_add(d, &res, " not");
    }
    if (rc == DV_OK && res.p) logs(d, res.p);
    sb_addc(d, &res, '\n');
    if (line.n) sb_addn(d, &res, line.p, line.n);
    if (rc == DV_OK) rc = d->oom ? fail(d, "out of memory", 0) : write_rel(d, argv[3], res.p + 8, res.n - 8);
    sb_free(d, &line);
    sb_free(d, &res);
    d_free(d, paths);
    return rc;
}

static int builtin_dvpatch(struct dvm *d, int argc, char **argv)
{
    struct dvp_host ph;
    struct dvp_opts po;
    struct sb res, m;
    char why[256], start[256], from[64], pkabi[64], *paths;
    char *prev, *nw, *out, *elf;
    const char *kabi = "", *outrel;
    char *nelf;
    int a = 0, rc = DV_OK, no_layout = 0, mods = 0, have;
    long nfuncs = 0, to_off = 0;
    while (a < argc && argv[a][0] == '-' && argv[a][1] == '-') {
        if (!s_cmp(argv[a], "--kabi") && a + 1 < argc) { kabi = argv[a + 1]; a += 2; }
        else if (!s_cmp(argv[a], "--no-layout")) { no_layout = 1; a++; }
        else if (!s_cmp(argv[a], "--mods")) { mods = 1; a++; }
        else return fail(d, "dvpatch: unknown option ", argv[a]);
    }
    if (mods) return dvpatch_mods(d, no_layout, kabi, argc - a, argv + a);
    if (argc - a < 5) return fail(d, "dvpatch wants [--kabi HASH] [--no-layout] PREV NEW OUT RESULT OBJ...", 0);
    paths = (char *)d_alloc(d, 5 * PATH_CAP);
    if (!paths) return fail(d, "out of memory", 0);
    prev = paths;
    nw = paths + PATH_CAP;
    out = paths + 2 * PATH_CAP;
    elf = paths + 3 * PATH_CAP;
    nelf = paths + 4 * PATH_CAP;
    if (s_cmp(argv[a], "-")) abs_path(d, d->cwd, argv[a], prev, PATH_CAP);
    abs_path(d, d->cwd, argv[a + 1], nw, PATH_CAP);
    abs_path(d, d->cwd, argv[a + 2], out, PATH_CAP);
    outrel = dp_rel(d, out, argv[a + 2]);
    d->h->remove(d->h->ctx, out);               /* never a stale patch */
    why[0] = start[0] = 0;
    if (!prev[0]) {
        s_copy(why, "no previous release", sizeof why);
    } else if (file_word(d, prev, "release", from, sizeof from) < 0 || !from[0]) {
        s_copy(why, "the previous release's kobj.tar names no release", sizeof why);
    } else if (!s_cmp(from, "this")) {
        s_copy(why, "the previous release's kobj.tar was not given its release name", sizeof why);
    } else if (s_len(from) > 11) {
        s_copy(why, "the previous release's name is longer than 11 characters", sizeof why);
    } else {
        have = file_word(d, prev, "kabi", pkabi, sizeof pkabi) == 0 && pkabi[0];
        if (have != (kabi[0] != 0) || (have && s_cmp(pkabi, kabi))) {
            s_copy(why, "the core ABI changed", sizeof why);
        } else {
            abs_path(d, prev, "kernel.elf", elf, PATH_CAP);
            abs_path(d, nw, "kernel.elf", nelf, PATH_CAP);
            dp_host(d, &ph);
            po.new_elf = nelf;
            po.mod = 0;
            po.old_dir = prev;
            po.new_dir = nw;
            po.nobjs = argc - a - 4;
            po.objs = argv + a + 4;
            po.old_elf = elf;
            po.from_rel = from;
            po.to_rel = "this";
            po.kabi = kabi[0] ? kabi : 0;
            po.out = out;
            po.no_layout = no_layout;
            po.verbose = 1;
            if (dvp_build(&ph, &po, why, sizeof why) == DVP_OK) {
                s_copy(start, why, sizeof start);           /* changed functions that only run at the start */
                why[0] = 0;
                if (dvlp_facts(d, out, &nfuncs, &to_off)) {
                    d->h->remove(d->h->ctx, out);
                    s_copy(why, "the patch dvpatch wrote cannot be read back", sizeof why);
                }
            } else {
                d->h->remove(d->h->ctx, out);
                if (!why[0]) s_copy(why, "dvpatch failed", sizeof why);
            }
        }
    }
    res.p = 0; res.n = res.cap = 0;
    if (!why[0]) {
        sb_add(d, &res, "core-patch ");
        sb_add(d, &res, from);
        sb_add(d, &res, " -> this: ");
        sb_addnum(d, &res, nfuncs);
        sb_add(d, &res, " functions\nfrom ");
        sb_add(d, &res, from);
        sb_add(d, &res, "\nto this\nfuncs ");
        sb_addnum(d, &res, nfuncs);
        sb_add(d, &res, "\nfile ");
        sb_add(d, &res, outrel);
        sb_add(d, &res, "\nto_offset ");
        sb_addnum(d, &res, to_off);
        if (start[0]) { sb_add(d, &res, "\nstart "); sb_add(d, &res, start); }
        sb_addc(d, &res, '\n');
        rc = add_output(d, outrel, "-");
    } else {
        sb_add(d, &res, "core-patch none (");
        sb_add(d, &res, why);
        sb_add(d, &res, ")\n");
    }
    if (rc == DV_OK) rc = d->oom ? fail(d, "out of memory", 0) : write_rel(d, argv[a + 3], res.p, res.n);
    if (rc == DV_OK) {
        unsigned long k = 0;
        m.p = 0; m.n = m.cap = 0;
        sb_add(d, &m, "dvmake: ");
        while (k < res.n && res.p[k] != '\n') k++;
        sb_addn(d, &m, res.p, k);
        logs(d, m.p ? m.p : "dvmake: core-patch");
        sb_free(d, &m);
    }
    sb_free(d, &res);
    d_free(d, paths);
    return rc;
}

/* build trigger */
