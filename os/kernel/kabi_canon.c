/* kabi_canon.c -- the module ABI hash, version 2.
 *
 * One C file for both sides: dvmake.c includes it (the OS's `kabi` step and
 * the PC's hostmake), tools/kabi_host.c includes it (tools/kabi.py, the
 * Makefile).  Freestanding: no libc, no static data.
 *
 * KABI_HASH names what a module may depend on.  Version 1 hashed the whole
 * text of kexports.c and its headers, so ANY edit there (a new prototype for
 * a core-only function, a comment) changed it, and every such core change
 * became a restart (new modules, no live patch).  Version 2 hashes only the
 * interface modules can use:
 *
 *   roots     the names in kexports.c's table (KX(name)), KABI_EPOCH (a
 *             #define in kexports.c: raise it to force a new hash by hand),
 *             and every declaration in module.h that is not a function
 *             (its macros, structs, enums, typedefs: the module contract);
 *   closure   each root's declarations in kexports.c and the headers it
 *             includes (recursively, kabi.h excluded), then, again and again,
 *             the declarations of every identifier those mention: struct /
 *             union / enum definitions, typedefs, macros, inline functions;
 *   hash      FNV-1a 64 over "kabi2", the sorted root names, then the closure's
 *             declarations sorted by name, each as tokens joined by one space
 *             (comments and layout do not count).
 *
 * So new functions, declarations, macros, globals and files leave the hash as
 * it is; changing the signature of an exported function, or the layout of a
 * type (or a macro) reachable from one, changes it.  New exports belong in
 * kexports_add.c (outside the hash; module.c refuses a module that needs one
 * the core lacks).  Not seen: a constant's VALUE that modules pass to an
 * export but no exported declaration mentions (a flag bit): put it in
 * module.h, or raise KABI_EPOCH when you change one.
 *
 * Pins: kexports.c may hold lines   #define KABI_PIN_<n> "CANON LEGACY"
 * (16 hex digits each): when the version-2 hash is CANON, KABI_HASH is LEGACY.
 * The switch from version 1 pinned the running release's interface to its
 * version-1 name, so the switch itself did not force a restart. */

struct kabi_io {
    void *ctx;
    void *(*alloc)(void *ctx, unsigned long n);              /* zeroed not needed */
    void (*free)(void *ctx, void *p);
    /* NAME: a file in SRC's folder ("klib.h"); 0, or <0 when it cannot be read */
    int (*read)(void *ctx, const char *name, char **data, unsigned long *len);
};

#define KC_MAXF   96            /* files */
#define KC_NAME   64

struct kc_tok { const char *p; unsigned int n; unsigned char kind; };   /* kind: 1 ident, 2 number, 3 string, 4 punct */
struct kc_item { int t0, t1, file, is_fn, inc, pp; };
struct kc_key { int item, tok; unsigned char tag; };                    /* tag: 0 plain, 1 struct, 2 union, 3 enum */

struct kc {
    struct kabi_io *io;
    char names[KC_MAXF][KC_NAME];
    char *data[KC_MAXF];
    unsigned long len[KC_MAXF];
    int nf;
    struct kc_tok *t; int nt, ct;
    struct kc_item *it; int ni, ci;
    struct kc_key *k; int nk, ck;
    int *ht; unsigned long hcap;          /* key hash table: index into k, -1 empty */
    int bad;
};

static int kc_eq(const char *a, unsigned int an, const char *b)
{
    unsigned int i;
    for (i = 0; i < an; i++) if (!b[i] || a[i] != b[i]) return 0;
    return b[an] == 0;
}

static int kc_isid(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

static void *kc_grow(struct kc *c, void *old, int n, int *cap, unsigned long size)
{
    int nc = *cap ? *cap * 2 : 1024;
    char *p = (char *)c->io->alloc(c->io->ctx, (unsigned long)nc * size);
    unsigned long i;
    if (!p) { c->bad = 1; return old; }
    for (i = 0; i < (unsigned long)n * size; i++) p[i] = ((char *)old)[i];
    if (old) c->io->free(c->io->ctx, old);
    *cap = nc;
    return p;
}

static int kc_add_tok(struct kc *c, const char *p, unsigned int n, unsigned char kind)
{
    if (c->nt == c->ct) c->t = (struct kc_tok *)kc_grow(c, c->t, c->nt, &c->ct, sizeof(struct kc_tok));
    if (c->bad) return -1;
    c->t[c->nt].p = p; c->t[c->nt].n = n; c->t[c->nt].kind = kind;
    return c->nt++;
}

static int kc_add_item(struct kc *c, int t0, int t1, int file, int pp)
{
    if (c->ni == c->ci) c->it = (struct kc_item *)kc_grow(c, c->it, c->ni, &c->ci, sizeof(struct kc_item));
    if (c->bad) return -1;
    c->it[c->ni].t0 = t0; c->it[c->ni].t1 = t1; c->it[c->ni].file = file;
    c->it[c->ni].is_fn = 0; c->it[c->ni].inc = 0; c->it[c->ni].pp = pp;
    return c->ni++;
}

static void kc_add_key(struct kc *c, int item, int tok, unsigned char tag)
{
    if (c->nk == c->ck) c->k = (struct kc_key *)kc_grow(c, c->k, c->nk, &c->ck, sizeof(struct kc_key));
    if (c->bad) return;
    c->k[c->nk].item = item; c->k[c->nk].tok = tok; c->k[c->nk].tag = tag;
    c->nk++;
}

static int kc_tok_is(struct kc *c, int i, const char *s) { return i >= 0 && i < c->nt && kc_eq(c->t[i].p, c->t[i].n, s); }
static int kc_punct(struct kc *c, int i, char ch) { return i >= 0 && i < c->nt && c->t[i].kind == 4 && c->t[i].p[0] == ch; }

static unsigned char kc_tagof(struct kc *c, int i)
{
    if (kc_tok_is(c, i, "struct")) return 1;
    if (kc_tok_is(c, i, "union")) return 2;
    if (kc_tok_is(c, i, "enum")) return 3;
    return 0;
}

static int kc_kw(struct kc *c, int i)
{
    return kc_tok_is(c, i, "static") || kc_tok_is(c, i, "inline") || kc_tok_is(c, i, "extern") ||
           kc_tok_is(c, i, "const") || kc_tok_is(c, i, "volatile") || kc_tok_is(c, i, "unsigned") ||
           kc_tok_is(c, i, "signed") || kc_tok_is(c, i, "int") || kc_tok_is(c, i, "char") ||
           kc_tok_is(c, i, "long") || kc_tok_is(c, i, "short") || kc_tok_is(c, i, "void") ||
           kc_tok_is(c, i, "typedef") || kc_tok_is(c, i, "struct") || kc_tok_is(c, i, "union") ||
           kc_tok_is(c, i, "enum") || kc_tok_is(c, i, "__attribute__") || kc_tok_is(c, i, "__attribute") ||
           kc_tok_is(c, i, "restrict") || kc_tok_is(c, i, "__restrict") || kc_tok_is(c, i, "_Noreturn");
}

/* ------------------------------------------------------------ the lexer */
/* one file into tokens and items: preprocessor lines (#define NAME ...: an
 * item; other directives skipped) and top-level declarations */
static void kc_lex(struct kc *c, int f)
{
    const char *s = c->data[f];
    unsigned long n = c->len[f], i = 0;
    int bol = 1, depth = 0, start = c->nt, fnbody = 0;
    while (i < n && !c->bad) {
        char ch = s[i];
        if (ch == '\n') { bol = 1; i++; continue; }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\f' || ch == '\v') { i++; continue; }
        if (ch == '/' && i + 1 < n && s[i + 1] == '/') { while (i < n && s[i] != '\n') i++; continue; }
        if (ch == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i += 2;
            continue;
        }
        if (ch == '#' && bol) {
            /* a directive: to the end of the line (backslash-newline continues it) */
            int t0 = c->nt, isdef = 0;
            i++;
            while (i < n && s[i] != '\n') {
                char d = s[i];
                if (d == '\\' && i + 1 < n && (s[i + 1] == '\n' || (s[i + 1] == '\r' && i + 2 < n && s[i + 2] == '\n'))) {
                    i += s[i + 1] == '\n' ? 2 : 3;
                    continue;
                }
                if (d == ' ' || d == '\t' || d == '\r') { i++; continue; }
                if (d == '/' && i + 1 < n && s[i + 1] == '/') { while (i < n && s[i] != '\n') i++; break; }
                if (d == '/' && i + 1 < n && s[i + 1] == '*') {
                    i += 2;
                    while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
                    i += 2;
                    continue;
                }
                if (d == '"' || d == '\'') {
                    unsigned long b = i++;
                    while (i < n && s[i] != d && s[i] != '\n') { if (s[i] == '\\') i++; i++; }
                    i++;
                    kc_add_tok(c, s + b, (unsigned int)(i - b), 3);
                    continue;
                }
                if (kc_isid(d)) {
                    unsigned long b = i;
                    while (i < n && (kc_isid(s[i]) || (s[b] >= '0' && s[b] <= '9' && s[i] == '.'))) i++;
                    kc_add_tok(c, s + b, (unsigned int)(i - b), (s[b] >= '0' && s[b] <= '9') ? 2 : 1);
                    continue;
                }
                kc_add_tok(c, s + i, 1, 4);
                i++;
            }
            if (c->nt - t0 >= 2 && kc_tok_is(c, t0, "define") && c->t[t0 + 1].kind == 1) isdef = 1;
            if (isdef) {
                int it = kc_add_item(c, t0, c->nt, f, 1);
                if (it >= 0) kc_add_key(c, it, t0 + 1, 0);
            } else {
                c->nt = t0;                          /* #include, #if ...: not part of the interface */
            }
            start = c->nt;
            continue;
        }
        bol = 0;
        if (ch == '"' || ch == '\'') {
            unsigned long b = i++;
            while (i < n && s[i] != ch && s[i] != '\n') { if (s[i] == '\\') i++; i++; }
            i++;
            kc_add_tok(c, s + b, (unsigned int)(i - b), 3);
            continue;
        }
        if (kc_isid(ch)) {
            unsigned long b = i;
            while (i < n && (kc_isid(s[i]) || (s[b] >= '0' && s[b] <= '9' && s[i] == '.'))) i++;
            kc_add_tok(c, s + b, (unsigned int)(i - b), (ch >= '0' && ch <= '9') ? 2 : 1);
            continue;
        }
        /* punctuation, one character a token */
        {
            int ti = kc_add_tok(c, s + i, 1, 4);
            i++;
            if (ti < 0) break;
            if (ch == '{' || ch == '(' || ch == '[') {
                if (ch == '{' && depth == 0) fnbody = kc_punct(c, ti - 1, ')');
                depth++;
            } else if (ch == '}' || ch == ')' || ch == ']') {
                if (depth > 0) depth--;
                if (ch == '}' && depth == 0 && fnbody) {           /* the end of an inline function */
                    int it = kc_add_item(c, start, c->nt, f, 0);
                    if (it >= 0) c->it[it].is_fn = 2;
                    start = c->nt;
                    fnbody = 0;
                }
            } else if (ch == ';' && depth == 0) {
                kc_add_item(c, start, c->nt, f, 0);
                start = c->nt;
                fnbody = 0;
            }
        }
    }
}

/* the names an item declares */
static void kc_keys(struct kc *c, int it)
{
    struct kc_item *m = &c->it[it];
    int i, d = 0, firstp = -1, last = -1, is_td = kc_tok_is(c, m->t0, "typedef");
    if (m->pp) return;                                   /* its key went in with it */
    for (i = m->t0; i < m->t1; i++) {
        struct kc_tok *t = &c->t[i];
        if (t->kind == 4 && (t->p[0] == '{' || t->p[0] == '(' || t->p[0] == '[')) {
            /* struct X { ...: X's definition; enum { A, B }: A and B too */
            if (t->p[0] == '{' && d == 0 && i - 2 >= m->t0 && c->t[i - 1].kind == 1 && kc_tagof(c, i - 2))
                kc_add_key(c, it, i - 1, kc_tagof(c, i - 2));
            if (t->p[0] == '{' && d == 0 && (kc_tagof(c, i - 1) == 3 || (i - 2 >= m->t0 && kc_tagof(c, i - 2) == 3))) {
                int j, e = 0;
                for (j = i + 1; j < m->t1; j++) {
                    char p0 = c->t[j].kind == 4 ? c->t[j].p[0] : 0;
                    if (p0 == '{' || p0 == '(' || p0 == '[') e++;
                    else if (p0 == '}' || p0 == ')' || p0 == ']') { if (!e) break; e--; }
                    else if (!e && c->t[j].kind == 1 && (kc_punct(c, j - 1, '{') || kc_punct(c, j - 1, ',')))
                        kc_add_key(c, it, j, 0);
                }
            }
            if (t->p[0] == '(' && d == 0 && firstp < 0) {
                if (i > m->t0 && (kc_tok_is(c, i - 1, "__attribute__") || kc_tok_is(c, i - 1, "__attribute"))) {
                    /* skip the attribute's parentheses */
                } else firstp = i;
            }
            d++;
            continue;
        }
        if (t->kind == 4 && (t->p[0] == '}' || t->p[0] == ')' || t->p[0] == ']')) { if (d) d--; continue; }
        if (d == 0 && t->kind == 1 && !kc_kw(c, i) && !kc_tagof(c, i - 1)) {
            if (kc_punct(c, i + 1, '=') || kc_punct(c, i + 1, ',') || kc_punct(c, i + 1, ';') || kc_punct(c, i + 1, '['))
                last = i;
        }
    }
    if (firstp >= 0) {
        /* ( * NAME ): a function pointer (typedef or variable) */
        if (kc_punct(c, firstp + 1, '*') && firstp + 2 < m->t1 && c->t[firstp + 2].kind == 1 && kc_punct(c, firstp + 3, ')')) {
            kc_add_key(c, it, firstp + 2, 0);
            return;
        }
        if (firstp > m->t0 && c->t[firstp - 1].kind == 1 && !kc_kw(c, firstp - 1)) {
            kc_add_key(c, it, firstp - 1, 0);
            if (!is_td && !m->is_fn) m->is_fn = 1;
            return;
        }
    }
    if (last >= 0) kc_add_key(c, it, last, 0);
    else if (m->t1 - m->t0 == 3 && kc_tagof(c, m->t0) && c->t[m->t0 + 1].kind == 1)
        kc_add_key(c, it, m->t0 + 1, kc_tagof(c, m->t0));          /* struct X; */
}

/* ------------------------------------------------------------ key lookup */
static unsigned long kc_hstr(unsigned char tag, const char *p, unsigned int n)
{
    unsigned long h = 0xcbf29ce484222325ul ^ tag;
    unsigned int i;
    for (i = 0; i < n; i++) { h ^= (unsigned char)p[i]; h *= 0x100000001b3ul; }
    return h;
}

static void kc_index(struct kc *c)
{
    unsigned long i;
    int k;
    c->hcap = 1024;
    while (c->hcap < (unsigned long)c->nk * 2 + 1) c->hcap *= 2;
    c->ht = (int *)c->io->alloc(c->io->ctx, c->hcap * sizeof(int));
    if (!c->ht) { c->bad = 1; return; }
    for (i = 0; i < c->hcap; i++) c->ht[i] = -1;
    for (k = 0; k < c->nk; k++) {
        struct kc_tok *t = &c->t[c->k[k].tok];
        unsigned long h = kc_hstr(c->k[k].tag, t->p, t->n) & (c->hcap - 1);
        while (c->ht[h] >= 0) h = (h + 1) & (c->hcap - 1);
        c->ht[h] = k;
    }
}

static int kc_same(struct kc *c, int ka, unsigned char tag, const char *p, unsigned int n)
{
    struct kc_tok *t = &c->t[c->k[ka].tok];
    unsigned int i;
    if (c->k[ka].tag != tag || t->n != n) return 0;
    for (i = 0; i < n; i++) if (t->p[i] != p[i]) return 0;
    return 1;
}

/* every item declaring (tag, name) onto the work list */
static void kc_want(struct kc *c, unsigned char tag, const char *p, unsigned int n, int *work, int *nw)
{
    unsigned long h = kc_hstr(tag, p, n) & (c->hcap - 1);
    while (c->ht[h] >= 0) {
        int k = c->ht[h];
        if (kc_same(c, k, tag, p, n) && !c->it[c->k[k].item].inc) {
            c->it[c->k[k].item].inc = 1;
            work[(*nw)++] = c->k[k].item;
        }
        h = (h + 1) & (c->hcap - 1);
    }
}

/* ------------------------------------------------------------ order */
static int kc_tcmp(struct kc *c, int ta, int tb)
{
    const struct kc_tok *a = &c->t[ta], *b = &c->t[tb];
    unsigned int i;
    for (i = 0; i < a->n && i < b->n; i++)
        if (a->p[i] != b->p[i]) return (unsigned char)a->p[i] < (unsigned char)b->p[i] ? -1 : 1;
    return a->n < b->n ? -1 : a->n > b->n ? 1 : 0;
}

/* the item's sort name: its first key; then its tokens */
static int kc_firstkey(struct kc *c, int it)
{
    int k;
    for (k = 0; k < c->nk; k++) if (c->k[k].item == it) return k;
    return -1;
}

static int kc_icmp(struct kc *c, int a, int b, const int *fk)
{
    int r, i, j;
    if (fk[a] >= 0 && fk[b] >= 0) {
        if (c->k[fk[a]].tag != c->k[fk[b]].tag) return c->k[fk[a]].tag < c->k[fk[b]].tag ? -1 : 1;
        r = kc_tcmp(c, c->k[fk[a]].tok, c->k[fk[b]].tok);
        if (r) return r;
    } else if (fk[a] != fk[b]) return fk[a] < fk[b] ? -1 : 1;
    for (i = c->it[a].t0, j = c->it[b].t0; i < c->it[a].t1 && j < c->it[b].t1; i++, j++)
        if ((r = kc_tcmp(c, i, j))) return r;
    return (c->it[a].t1 - c->it[a].t0) - (c->it[b].t1 - c->it[b].t0);
}

/* ------------------------------------------------------------ files */
static int kc_load(struct kc *c, const char *name, unsigned int n)
{
    int f, i;
    for (f = 0; f < c->nf; f++) if (kc_eq(name, n, c->names[f])) return f;
    if (c->nf >= KC_MAXF || n + 1 > KC_NAME) return -1;
    f = c->nf;
    for (i = 0; i < (int)n; i++) c->names[f][i] = name[i];
    c->names[f][n] = 0;
    if (c->io->read(c->io->ctx, c->names[f], &c->data[f], &c->len[f]) < 0) return -2;
    c->nf++;
    return f;
}

/* the #include "NAME" lines of file f, in order */
static int kc_includes(struct kc *c, int f, const char *out)
{
    const char *s = c->data[f];
    unsigned long n = c->len[f], i = 0, j, a, e;
    while (i < n) {
        j = i;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        if (j < n && s[j] == '#') {
            j++;
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            if (j + 7 <= n && s[j] == 'i' && s[j + 1] == 'n' && s[j + 2] == 'c' &&
                s[j + 3] == 'l' && s[j + 4] == 'u' && s[j + 5] == 'd' && s[j + 6] == 'e') {
                j += 7;
                while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
                if (j < n && s[j] == '"') {
                    a = j + 1;
                    e = a;
                    while (e < n && s[e] != '"' && s[e] != '\n') e++;
                    if (e < n && s[e] == '"' && e > a && !kc_eq(s + a, (unsigned int)(e - a), out) &&
                        !kc_eq(s + a, (unsigned int)(e - a), "kabi.h")) {          /* the output, whatever OUT is */
                        int g = kc_load(c, s + a, (unsigned int)(e - a));
                        if (g == -2) return -1;
                    }
                }
            }
        }
        while (i < n && s[i] != '\n') i++;
        i++;
    }
    return 0;
}

static unsigned long kc_fnv(unsigned long h, const char *p, unsigned long n)
{
    unsigned long i;
    for (i = 0; i < n; i++) { h ^= (unsigned char)p[i]; h *= 0x100000001b3ul; }
    return h;
}

static int kc_hexval(const char *p, unsigned long *v)
{
    int i;
    *v = 0;
    for (i = 0; i < 16; i++) {
        char ch = p[i];
        int x = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (x < 0) return -1;
        *v = *v << 4 | (unsigned long)x;
    }
    return 0;
}

/* KABI_HASH for kexports.c (SRC, a name in its folder; OUT, the generated
 * header, is not read): 0, with *hash (pins applied) and *canon; -1 with why */
static int kabi_compute(struct kabi_io *io, const char *src, const char *out, unsigned long *hash,
                        unsigned long *canon, char *why, int whycap)
{
    struct kc *c = (struct kc *)io->alloc(io->ctx, sizeof(struct kc));
    int f, i, nw = 0, *work = 0, *fk = 0, *ord = 0, *roots = 0, no = 0, nr = 0, rc = -1, srcf, modf = -1;
    unsigned long h, sl = 0;
    const char *msg = "out of memory";
    if (!c) goto done0;
    {
        char *z = (char *)c;
        unsigned long q;
        for (q = 0; q < sizeof(struct kc); q++) z[q] = 0;
    }
    c->io = io;
    while (src[sl]) sl++;
    srcf = kc_load(c, src, (unsigned int)sl);
    if (srcf < 0) { msg = "cannot read the export table"; goto done; }
    for (f = 0; f < c->nf; f++)                  /* (c->nf grows as includes are found) */
        if (kc_includes(c, f, out)) { msg = "cannot read a header kexports.c includes"; goto done; }
    for (f = 0; f < c->nf && !c->bad; f++) kc_lex(c, f);
    for (i = 0; i < c->ni && !c->bad; i++) kc_keys(c, i);
    if (c->bad) goto done;
    kc_index(c);
    work = (int *)io->alloc(io->ctx, (unsigned long)(c->ni + 1) * sizeof(int));
    fk = (int *)io->alloc(io->ctx, (unsigned long)(c->ni + 1) * sizeof(int));
    ord = (int *)io->alloc(io->ctx, (unsigned long)(c->ni + 1) * sizeof(int));
    roots = (int *)io->alloc(io->ctx, (unsigned long)(c->nt + 1) * sizeof(int));
    if (c->bad || !work || !fk || !ord || !roots) goto done;
    for (f = 0; f < c->nf; f++) if (kc_eq("module.h", 8, c->names[f])) modf = f;
    h = kc_fnv(0xcbf29ce484222325ul, "kabi2", 6);
    /* roots: KX(name) in kexports.c (not the "#define KX(s)" line), their
     * names hashed sorted, without duplicates */
    for (i = 1; i + 3 < c->nt; i++) {
        if (c->t[i].p < c->data[srcf] || c->t[i].p >= c->data[srcf] + c->len[srcf]) continue;
        if (kc_tok_is(c, i, "KX") && !kc_tok_is(c, i - 1, "define") && kc_punct(c, i + 1, '(') &&
            c->t[i + 2].kind == 1 && kc_punct(c, i + 3, ')')) {
            int v = i + 2, j = nr - 1, r = 1;
            while (j >= 0 && (r = kc_tcmp(c, roots[j], v)) > 0) { roots[j + 1] = roots[j]; j--; }
            if (j >= 0 && r == 0) {                       /* listed twice: undo the shift */
                while (++j < nr) roots[j] = roots[j + 1];
                continue;
            }
            roots[j + 1] = v;
            nr++;
            kc_want(c, 0, c->t[v].p, c->t[v].n, work, &nw);
        }
    }
    for (i = 0; i < nr; i++) {
        h = kc_fnv(h, c->t[roots[i]].p, c->t[roots[i]].n);
        h = kc_fnv(h, "\0", 1);
    }
    kc_want(c, 0, "KABI_EPOCH", 10, work, &nw);
    if (modf >= 0)
        for (i = 0; i < c->ni; i++)
            if (c->it[i].file == modf && !c->it[i].is_fn && !c->it[i].inc) { c->it[i].inc = 1; work[nw++] = i; }
    /* the closure */
    while (nw > 0) {
        int it = work[--nw];
        ord[no++] = it;
        for (i = c->it[it].t0; i < c->it[it].t1; i++) {
            if (c->t[i].kind != 1) continue;
            kc_want(c, kc_tagof(c, i - 1 >= c->it[it].t0 ? i - 1 : -1), c->t[i].p, c->t[i].n, work, &nw);
            if (kc_tagof(c, i - 1 >= c->it[it].t0 ? i - 1 : -1)) kc_want(c, 0, c->t[i].p, c->t[i].n, work, &nw);
        }
    }
    /* sorted by name, then text (insertion sort: a few hundred items) */
    for (i = 0; i < c->ni; i++) fk[i] = -1;
    for (i = 0; i < no; i++) fk[ord[i]] = kc_firstkey(c, ord[i]);
    for (i = 1; i < no; i++) {
        int v = ord[i], j = i - 1;
        while (j >= 0 && kc_icmp(c, ord[j], v, fk) > 0) { ord[j + 1] = ord[j]; j--; }
        ord[j + 1] = v;
    }
    for (i = 0; i < no; i++) {
        int it = ord[i], j;
        if (fk[it] >= 0) {
            struct kc_tok *t = &c->t[c->k[fk[it]].tok];
            h = kc_fnv(h, "\0", 1);
            h = kc_fnv(h, (const char *)&c->k[fk[it]].tag, 1);
            h = kc_fnv(h, t->p, t->n);
        }
        h = kc_fnv(h, "\0", 1);
        for (j = c->it[it].t0; j < c->it[it].t1; j++) {
            if (j > c->it[it].t0) h = kc_fnv(h, " ", 1);
            h = kc_fnv(h, c->t[j].p, c->t[j].n);
        }
    }
    *canon = h;
    *hash = h;
    /* pins: #define KABI_PIN_<n> "CANON LEGACY" in kexports.c */
    {
        const char *s = c->data[srcf];
        unsigned long n = c->len[srcf], p;
        for (p = 0; p + 9 + 36 <= n; p++) {
            unsigned long a, b, q;
            if (!(s[p] == 'K' && s[p + 1] == 'A' && s[p + 2] == 'B' && s[p + 3] == 'I' && s[p + 4] == '_' &&
                  s[p + 5] == 'P' && s[p + 6] == 'I' && s[p + 7] == 'N' && s[p + 8] == '_')) continue;
            q = p + 9;
            while (q < n && kc_isid(s[q])) q++;
            while (q < n && (s[q] == ' ' || s[q] == '\t')) q++;
            if (q + 35 > n || s[q] != '"' || s[q + 17] != ' ' || s[q + 34] != '"') continue;
            if (kc_hexval(s + q + 1, &a) || kc_hexval(s + q + 18, &b)) continue;
            if (a == h) *hash = b;
        }
    }
    rc = 0;
done:
    if (rc && c && c->bad) msg = "out of memory";
    if (c) {
        for (f = 0; f < c->nf; f++) if (c->data[f]) io->free(io->ctx, c->data[f]);
        if (c->t) io->free(io->ctx, c->t);
        if (c->it) io->free(io->ctx, c->it);
        if (c->k) io->free(io->ctx, c->k);
        if (c->ht) io->free(io->ctx, c->ht);
        io->free(io->ctx, c);
    }
    if (work) io->free(io->ctx, work);
    if (fk) io->free(io->ctx, fk);
    if (ord) io->free(io->ctx, ord);
    if (roots) io->free(io->ctx, roots);
done0:
    if (rc && why && whycap > 0) {
        int q = 0;
        while (msg[q] && q < whycap - 1) { why[q] = msg[q]; q++; }
        why[q] = 0;
    }
    return rc;
}
