/* dvpatch.c -- the live-patch maker.  See dvpatch.h
 * for what it makes, and modular contract 5.4 for the rules.
 *
 * HOW A CHANGE IS FOUND.  Every function and every variable of the core has
 * its own section (-ffunction-sections -fdata-sections).  dvpatch matches the
 * new build's symbols with the `from` build's by key (the name; a static as
 * "file.c:name", like ksyms v2) and compares them:
 *   - the bytes outside relocated fields must be equal;
 *   - each relocation must point at the same thing: the same key and offset;
 *     a string literal or a merged constant by its bytes; a read-only object
 *     (const tables, __func__) by its contents; an anonymous section (a
 *     switch table) by its contents, relocation by relocation.
 * A function inlined into others changes them, so they are replaced too.
 *
 * WHEN IT REFUSES (the release then waits for a restart; the first reason
 * is reported): an object's .note.dvlayout lines differ for a type both
 * have (a struct, union or enum changed); a writable variable changed its
 * size, or its initial bytes without DV_NEWVAL or DV_ATPATCH in the source,
 * or a function-local static changed its size or its function; an
 * assembly file changed, or code outside its own section; a changed function
 * is marked DV_NOPATCH, is shorter than 5 bytes, or the patch would replace
 * more than DVP_MAX_FUNCS; a symbol the patch needs is not (or not uniquely)
 * in the `from` core.  An add-on: also when its name, its interface, what it
 * needs, its device list or its exports changed (it is reloaded then).
 *
 * WHAT ONLY RUNS AT THE START (kern_main and what only it calls; an add-on's
 * init, probe and load_state and what only they call): such a change has its
 * effect at the next start.  It is patched all the same and said so; an
 * add-on's patch carries the flag DVLP_F_START, since a reload does more.
 *
 * WHAT THE PATCH CARRIES.  Each changed function's section, and from there
 * whatever it needs that the running core lacks: new functions, new
 * variables (fresh storage), changed read-only objects (a copy), string and
 * constant pools, switch tables.  Everything else is a reference by key to
 * the running core: functions that exist there (changed ones included, so
 * function pointers keep their identity and reach the new body through the
 * entry jump) and every existing variable (the live state).
 *
 * Plain C of the round-start compiler's subset (user/build/dvmake.h). */
#include "dvpatch.h"

typedef unsigned long ul;
typedef unsigned int u32;
typedef unsigned char u8;

/* ------------------------------------------------------------------ basics */
struct chunk { struct chunk *next; ul cap, used; };
struct sb { char *p; ul n, cap; };

#define SHT_PROGBITS 1
#define SHT_SYMTAB   2
#define SHT_STRTAB   3
#define SHT_RELA     4
#define SHT_NOBITS   8
#define SHF_WRITE    0x1
#define SHF_ALLOC    0x2
#define SHF_EXEC     0x4
#define SHF_MERGE    0x10
#define SHF_STRINGS  0x20
#define SHF_INFO_LINK 0x40
#define STT_NOTYPE   0
#define STT_OBJECT   1
#define STT_FUNC     2
#define STT_SECTION  3
#define STT_FILE     4
#define STB_LOCAL    0
#define STB_GLOBAL   1
#define SHN_UNDEF    0
#define SHN_LORESERVE 0xFF00
#define SHN_ABS      0xFFF1
#define SHN_COMMON   0xFFF2

#define R_64    1
#define R_PC32  2
#define R_PLT32 4
#define R_32    10
#define R_32S   11

#define ST_NONE    0
#define ST_SAME    1
#define ST_CHANGED 2
#define ST_NEW     3

#define T_KEY  1        /* a symbol of the core, by key */
#define T_STR  2        /* a string literal, by its bytes */
#define T_CST  3        /* a merged constant, by its entsize bytes */
#define T_RO   4        /* a read-only object, by its contents */
#define T_ANON 5        /* an anonymous section (switch table), by its contents */
#define T_ABS  6

#define KEY_MAX 255     /* = KS_MAXKEY in dvmake.c */

struct rel { ul off; u32 type; u32 sym; long addend; };

struct sec {
    const char *name;
    u32 type, link, info;
    ul flags, off, size, align, entsize, addr;
    const u8 *data;
    struct rel *rel;
    long nrel;
    long *syms;                 /* named FUNC / OBJECT / NOTYPE symbols here, by value */
    long nsyms;
    long out;                   /* the patch's section, -1 */
};

struct sym {
    const char *name;
    ul value, size;
    int type, bind;
    u32 shndx;
    const char *key;            /* name, or "file.c:name" for a local */
    int state;                  /* ST_* */
    long oo, os;                /* the matching `from` symbol: object, symbol (-1) */
    long fidx;                  /* changed functions: index in the patch's table, -1 */
    long outsym;                /* exported or local symbol in the patch, -1 */
    int early, late;            /* a function that runs at the start; one that may run after it */
    int fresh;                  /* a function-local static that is new, though the from object has one of that name */
    const char *newkey;         /* one that another number stood behind: its name now (key: the one it had) */
};

struct obj {
    const char *name;           /* "task.o" */
    const char *src;            /* "task.c" (STT_FILE), "" */
    int is_c;
    const u8 *b;
    ul len;
    struct sec *sec;
    long nsec;
    struct sym *sym;
    long nsym;
    long old;                   /* new objects: the `from` object of the same name, -1 */
    const char *layout;         /* .note.dvlayout, 0 */
    ul layout_len;
    const char *nopatch;        /* .note.dvnopatch, 0 */
    ul nopatch_len;
    const char *newval;         /* .note.dvnewval, 0 */
    ul newval_len;
    const char *inuse;          /* .note.dvinuse, 0 */
    ul inuse_len;
};

/* a name -> (a, b) map */
struct hm { ul size; long *head, *next, *a, *b; const char **key; long n, cap; };

/* the patch being written */
struct osec { long f, si; const char *name; u32 type; ul flags, align, size; const u8 *data; u8 *own;
              struct orel *rel; long nrel, cap; ul off; };
struct orel { ul off; u32 type; int hk; long hi; long addend; };   /* hk: H_SEC, H_LOC, H_GLOB */
struct osym { const char *name; int bind, type; long sec; ul value, size; };
#define H_SEC  1
#define H_LOC  2
#define H_GLOB 3

struct lb {
    const struct dvp_host *h;
    const struct dvp_opts *o;
    char *why;
    ul wcap;
    struct chunk *chunks;
    int failed;                 /* 1 refused, 2 error */
    struct obj *oldo, *newo;
    long nold, nnew;
    struct obj *kel;            /* the `from` kernel.elf (symbols only) */
    struct hm oldkeys;          /* key -> (old object, symbol) */
    struct hm newglob;          /* global name -> (new object, symbol) */
    struct hm kkeys;            /* kernel.elf key -> (symbol, count) */
    struct hm ext;              /* undefined symbols of the patch -> glob index */
    /* the patch */
    struct osec *os;
    long nos, oscap;
    struct osym *loc, *glob;
    long nloc, locap, nglob, globcap;
    long *work;
    long nwork, workcap;
    long *funcs;                /* changed functions: (object << 32 | symbol) */
    long nfuncs;
    long cnew, cnewdata, crocopy, ninuse;
    int warned_layout;
    int v2;                     /* the `from` core takes version 2 */
    long *vals;                 /* new contents: (object << 32 | symbol) */
    long nvals, valcap;
    long *runs;                 /* DV_ATPATCH: (object << 32 | section) */
    long nruns;
    long nconst;                /* of vals: constants (the rest: DV_NEWVAL) */
    long nname;                 /* function-local statics whose name means another one in the running code */
    long cimp;                  /* an add-on: exports of the core it did not use before */
    long nstart;                /* changed functions that only run at the start */
};

/* ------------------------------------------------------------------ helpers (as lpbuild) */
static ul s_len(const char *s) { ul n = 0; while (s[n]) n++; return n; }
static int s_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void m_cpy(u8 *d, const u8 *s, ul n) { ul i; for (i = 0; i < n; i++) d[i] = s[i]; }
static const char *base_name(const char *p)
{
    const char *b = p;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return b;
}
static ul rd16(const u8 *p) { return (ul)p[0] | (ul)p[1] << 8; }
static ul rd32(const u8 *p) { return (ul)p[0] | (ul)p[1] << 8 | (ul)p[2] << 16 | (ul)p[3] << 24; }
static ul rd64(const u8 *p) { return rd32(p) | rd32(p + 4) << 32; }
static void wr16(u8 *p, ul v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, ul v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static void wr64(u8 *p, ul v) { wr32(p, v); wr32(p + 4, v >> 32); }

static void *lb_alloc(struct lb *b, ul n)
{
    struct chunk *c = b->chunks;
    ul want;
    u8 *p;
    n = (n + 15) & ~15ul;
    if (!c || c->cap - c->used < n) {
        want = n > (1ul << 20) - 64 ? n + 64 : (1ul << 20);
        c = (struct chunk *)b->h->alloc(b->h->ctx, want);
        if (!c) return 0;
        c->cap = want;
        c->used = (sizeof *c + 15) & ~15ul;
        c->next = b->chunks;
        b->chunks = c;
    }
    p = (u8 *)c + c->used;
    c->used += n;
    {
        ul i;
        for (i = 0; i < n; i++) p[i] = 0;
    }
    return p;
}

static void lb_free_all(struct lb *b)
{
    while (b->chunks) {
        struct chunk *n = b->chunks->next;
        b->h->release(b->h->ctx, b->chunks);
        b->chunks = n;
    }
}

static void sb_add(struct lb *b, struct sb *s, const char *t)
{
    ul n = s_len(t);
    if (s->n + n + 1 > s->cap) {
        ul nc = (s->cap ? s->cap * 2 : 256);
        char *np;
        while (nc < s->n + n + 1) nc *= 2;
        np = (char *)lb_alloc(b, nc);
        if (!np) return;
        if (s->p) m_cpy((u8 *)np, (const u8 *)s->p, s->n);
        s->p = np;
        s->cap = nc;
    }
    m_cpy((u8 *)s->p + s->n, (const u8 *)t, n);
    s->n += n;
    s->p[s->n] = 0;
}
static void sb_num(struct lb *b, struct sb *s, long v)
{
    char t[24];
    int i = 23, neg = v < 0;
    ul u = neg ? (ul)(-v) : (ul)v;
    t[i] = 0;
    do { t[--i] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) t[--i] = '-';
    sb_add(b, s, t + i);
}
static void say(struct lb *b, const char *line) { b->h->log(b->h->ctx, line); }

/* the first failure wins; refused = 1 (a restart is needed), 2 = an error */
static void fail3(struct lb *b, int how, const char *a, const char *c, const char *d)
{
    ul n = 0;
    const char *parts[3];
    int k;
    if (b->failed) return;
    b->failed = how;
    parts[0] = a; parts[1] = c; parts[2] = d;
    for (k = 0; k < 3; k++) {
        const char *p = parts[k];
        if (!p) continue;
        while (*p && n + 1 < b->wcap) b->why[n++] = *p++;
    }
    if (b->wcap) b->why[n] = 0;
}


struct sha { u32 h[8]; ul len; u8 buf[64]; u32 n; };
static const u32 sha_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};
static u32 ror(u32 x, int n) { return (x >> n) | (x << (32 - n)); }
static void sha_block(struct sha *c, const u8 *p)
{
    u32 w[64], a, bb, cc, d, e, f, g, hh, t1, t2;
    int i;
    for (i = 0; i < 16; i++) w[i] = (u32)p[4 * i] << 24 | (u32)p[4 * i + 1] << 16 | (u32)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        u32 s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; bb = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; hh = c->h[7];
    for (i = 0; i < 64; i++) {
        t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
        t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & bb) ^ (a & cc) ^ (bb & cc));
        hh = g; g = f; f = e; e = d + t1; d = cc; cc = bb; bb = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
}
static void sha_init(struct sha *c)
{
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->len = 0;
    c->n = 0;
}
static void sha_add(struct sha *c, const u8 *p, ul n)
{
    c->len += n;
    while (n) {
        ul k = 64 - c->n;
        if (k > n) k = n;
        m_cpy(c->buf + c->n, p, k);
        c->n += (u32)k;
        p += k;
        n -= k;
        if (c->n == 64) { sha_block(c, c->buf); c->n = 0; }
    }
}
static void sha_end(struct sha *c, u8 *out)
{
    ul bits = c->len * 8;
    u8 pad = 0x80, z = 0, l[8];
    int i;
    sha_add(c, &pad, 1);
    while (c->n != 56) sha_add(c, &z, 1);
    for (i = 0; i < 8; i++) l[i] = (u8)(bits >> (56 - 8 * i));
    sha_add(c, l, 8);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (u8)(c->h[i] >> 24); out[4 * i + 1] = (u8)(c->h[i] >> 16);
        out[4 * i + 2] = (u8)(c->h[i] >> 8); out[4 * i + 3] = (u8)c->h[i];
    }
}

/* ------------------------------------------------------------------ maps */
static ul hash_s(const char *s)
{
    ul h = 5381;
    while (*s) h = h * 33 + (u8)*s++;
    return h;
}

static int hm_init(struct lb *b, struct hm *m, long cap)
{
    ul i;
    m->size = 64;
    while (m->size < (ul)cap * 2) m->size *= 2;
    m->cap = cap < 16 ? 16 : cap;
    m->n = 0;
    m->head = (long *)lb_alloc(b, m->size * sizeof(long));
    m->next = (long *)lb_alloc(b, (ul)m->cap * sizeof(long));
    m->a = (long *)lb_alloc(b, (ul)m->cap * sizeof(long));
    m->b = (long *)lb_alloc(b, (ul)m->cap * sizeof(long));
    m->key = (const char **)lb_alloc(b, (ul)m->cap * sizeof(char *));
    if (!m->head || !m->next || !m->a || !m->b || !m->key) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    for (i = 0; i < m->size; i++) m->head[i] = -1;
    return 0;
}

static long hm_find(const struct hm *m, const char *k)
{
    long i;
    if (!m->head) return -1;
    for (i = m->head[hash_s(k) & (m->size - 1)]; i >= 0; i = m->next[i])
        if (s_eq(m->key[i], k)) return i;
    return -1;
}

static long hm_add(struct lb *b, struct hm *m, const char *k, long a, long bb)
{
    ul h;
    if (m->n == m->cap) {
        long nc = m->cap * 2, i;
        long *nx = (long *)lb_alloc(b, (ul)nc * sizeof(long));
        long *na = (long *)lb_alloc(b, (ul)nc * sizeof(long));
        long *nb = (long *)lb_alloc(b, (ul)nc * sizeof(long));
        const char **nk = (const char **)lb_alloc(b, (ul)nc * sizeof(char *));
        if (!nx || !na || !nb || !nk) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < m->n; i++) { nx[i] = m->next[i]; na[i] = m->a[i]; nb[i] = m->b[i]; nk[i] = m->key[i]; }
        m->next = nx; m->a = na; m->b = nb; m->key = nk; m->cap = nc;
    }
    h = hash_s(k) & (m->size - 1);
    m->key[m->n] = k;
    m->a[m->n] = a;
    m->b[m->n] = bb;
    m->next[m->n] = m->head[h];
    m->head[h] = m->n;
    return m->n++;
}

/* ------------------------------------------------------------------ ELF input */
static void sort_rels(struct rel *r, long n)
{
    long gap, i, j;
    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            struct rel v = r[i];
            for (j = i; j >= gap && r[j - gap].off > v.off; j -= gap) r[j] = r[j - gap];
            r[j] = v;
        }
}

static void sort_by_value(long *a, long n, const struct sym *syms)
{
    long gap, i, j;
    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            long v = a[i];
            for (j = i; j >= gap && syms[a[j - gap]].value > syms[v].value; j -= gap) a[j] = a[j - gap];
            a[j] = v;
        }
}

static int is_label(const struct sym *y)          /* .LC0, .L5: local labels the compiler keeps */
{
    return y->type == STT_NOTYPE && y->bind == STB_LOCAL && y->name[0] == '.' && y->name[1] == 'L';
}

/* ksyms v2's key (dvmake.c ks_collect): "file:name" for a local of a file */
static const char *make_key(struct lb *b, const char *file, const char *name, int local)
{
    ul fl = 0, nl = s_len(name), cl = s_len(file), j;
    char *k;
    if (local && file[0]) fl = cl + 1;
    if (fl + nl > KEY_MAX) {
        if (fl > KEY_MAX) fl = KEY_MAX;
        nl = KEY_MAX - fl;
    }
    if (!fl && nl == s_len(name)) return name;
    k = (char *)lb_alloc(b, fl + nl + 1);
    if (!k) return name;
    for (j = 0; j < fl; j++) k[j] = j < cl ? file[j] : ':';
    m_cpy((u8 *)k + fl, (const u8 *)name, nl);
    k[fl + nl] = 0;
    return k;
}

static int ends_with(const char *s, const char *t)
{
    ul a = s_len(s), c = s_len(t);
    return a >= c && s_eq(s + a - c, t);
}

static const char *join_path(struct lb *b, const char *dir, const char *name)
{
    struct sb s;
    s.p = 0; s.n = 0; s.cap = 0;
    if (dir && dir[0]) { sb_add(b, &s, dir); sb_add(b, &s, "/"); }
    sb_add(b, &s, name);
    return s.p ? s.p : name;
}

/* an object (exec = 0) or the linked kernel.elf (exec = 1, symbols only);
 * 0, 1 when the file is missing (optional), -1 on an error */
static int obj_load(struct lb *b, struct obj *f, const char *path, const char *name, int exec, int optional)
{
    char *data = 0;
    ul len = 0, shoff, shent, shnum, shstr, i;
    const u8 *e;
    long symsec = -1;
    const char *file = "";
    f->name = name;
    f->old = -1;
    f->src = "";
    if (b->h->read_file(b->h->ctx, path, &data, &len) < 0 || !data) {
        if (optional) return 1;
        fail3(b, 2, "cannot read ", path, 0);
        return -1;
    }
    e = (const u8 *)data;
    if (len < 64 || e[0] != 0x7F || e[1] != 'E' || e[2] != 'L' || e[3] != 'F' || e[4] != 2 || e[5] != 1 ||
        rd16(e + 18) != 62) {
        fail3(b, 2, "not an x86-64 ELF file: ", path, 0);
        return -1;
    }
    if (exec ? rd16(e + 16) != 2 : rd16(e + 16) != 1) {
        fail3(b, 2, exec ? "not a linked kernel (ET_EXEC): " : "not an object file (ET_REL): ", path, 0);
        return -1;
    }
    shoff = rd64(e + 40);
    shent = rd16(e + 58);
    shnum = rd16(e + 60);
    shstr = rd16(e + 62);
    if (shent < 64 || shoff + shnum * shent > len || shstr >= shnum) {
        fail3(b, 2, "bad section table in ", path, 0);
        return -1;
    }
    f->b = e;
    f->len = len;
    f->nsec = (long)shnum;
    f->sec = (struct sec *)lb_alloc(b, shnum * sizeof(struct sec) + 16);
    if (!f->sec) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    {
        const u8 *sh = e + shoff + shstr * shent;
        ul stroff = rd64(sh + 24), strsz = rd64(sh + 32);
        if (stroff + strsz > len) { fail3(b, 2, "bad section names in ", path, 0); return -1; }
        for (i = 0; i < shnum; i++) {
            struct sec *s = &f->sec[i];
            const u8 *hh = e + shoff + i * shent;
            ul nm = rd32(hh);
            s->name = nm < strsz ? (const char *)e + stroff + nm : "";
            s->type = (u32)rd32(hh + 4);
            s->flags = rd64(hh + 8);
            s->addr = rd64(hh + 16);
            s->off = rd64(hh + 24);
            s->size = rd64(hh + 32);
            s->link = (u32)rd32(hh + 40);
            s->info = (u32)rd32(hh + 44);
            s->align = rd64(hh + 48);
            s->entsize = rd64(hh + 56);
            s->out = -1;
            if (s->type != SHT_NOBITS && s->type != 0) {
                if (s->off + s->size > len) { fail3(b, 2, "a section runs past the end of ", path, 0); return -1; }
                s->data = e + s->off;
            }
            if (s->type == SHT_SYMTAB) symsec = (long)i;
            if (!exec && s->data && s_eq(s->name, ".note.dvlayout")) { f->layout = (const char *)s->data; f->layout_len = s->size; }
            if (!exec && s->data && s_eq(s->name, ".note.dvnopatch")) { f->nopatch = (const char *)s->data; f->nopatch_len = s->size; }
            if (!exec && s->data && s_eq(s->name, ".note.dvnewval")) { f->newval = (const char *)s->data; f->newval_len = s->size; }
            if (!exec && s->data && s_eq(s->name, ".note.dvinuse")) { f->inuse = (const char *)s->data; f->inuse_len = s->size; }
        }
    }
    if (symsec < 0) { fail3(b, 2, "no symbol table in ", path, 0); return -1; }
    {
        struct sec *ss = &f->sec[symsec];
        struct sec *st = ss->link < shnum ? &f->sec[ss->link] : 0;
        ul n = ss->size / 24;
        if (!st || !st->data) { fail3(b, 2, "no symbol names in ", path, 0); return -1; }
        f->nsym = (long)n;
        f->sym = (struct sym *)lb_alloc(b, n * sizeof(struct sym) + 16);
        if (!f->sym) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < n; i++) {
            const u8 *p = ss->data + i * 24;
            struct sym *y = &f->sym[i];
            ul nm = rd32(p);
            y->name = nm < st->size ? (const char *)st->data + nm : "";
            y->type = p[4] & 15;
            y->bind = p[4] >> 4;
            y->shndx = (u32)rd16(p + 6);
            y->value = rd64(p + 8);
            y->size = rd64(p + 16);
            y->oo = -1;
            y->os = -1;
            y->fidx = -1;
            y->outsym = -1;
            if (y->type == STT_FILE) {
                file = base_name(y->name);
                if (!f->src[0]) f->src = file;
                continue;
            }
            y->key = y->name;
            if (y->name[0] && y->type <= STT_FUNC && !is_label(y))
                y->key = make_key(b, file, y->name, y->bind == STB_LOCAL);
        }
    }
    f->is_c = ends_with(f->src, ".c");
    if (exec) return 0;
    /* relocations, per section, by offset */
    for (i = 0; i < shnum; i++) {
        struct sec *r = &f->sec[i];
        ul k, n;
        struct sec *t;
        if (r->type != SHT_RELA || r->info >= shnum || !r->data) continue;
        t = &f->sec[r->info];
        n = r->size / 24;
        t->rel = (struct rel *)lb_alloc(b, n * sizeof(struct rel) + 16);
        if (!t->rel) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (k = 0; k < n; k++) {
            const u8 *p = r->data + k * 24;
            ul info = rd64(p + 8);
            t->rel[k].off = rd64(p);
            t->rel[k].type = (u32)(info & 0xFFFFFFFFul);
            t->rel[k].sym = (u32)(info >> 32);
            t->rel[k].addend = (long)rd64(p + 16);
            if (t->rel[k].sym >= (ul)f->nsym) { fail3(b, 2, "bad relocation in ", path, 0); return -1; }
        }
        t->nrel = (long)n;
        sort_rels(t->rel, t->nrel);
    }
    /* the named symbols of each section, by value */
    for (i = 0; i < (ul)f->nsym; i++) {
        struct sym *y = &f->sym[i];
        if (y->shndx && y->shndx < shnum && y->name[0] && y->type <= STT_FUNC && !is_label(y))
            f->sec[y->shndx].nsyms++;
    }
    for (i = 0; i < shnum; i++) {
        struct sec *s = &f->sec[i];
        if (s->nsyms) {
            s->syms = (long *)lb_alloc(b, (ul)s->nsyms * sizeof(long));
            if (!s->syms) { fail3(b, 2, "out of memory", 0, 0); return -1; }
            s->nsyms = 0;
        }
    }
    for (i = 0; i < (ul)f->nsym; i++) {
        struct sym *y = &f->sym[i];
        if (y->shndx && y->shndx < shnum && y->name[0] && y->type <= STT_FUNC && !is_label(y)) {
            struct sec *s = &f->sec[y->shndx];
            s->syms[s->nsyms++] = (long)i;
        }
    }
    for (i = 0; i < shnum; i++)
        if (f->sec[i].nsyms > 1) sort_by_value(f->sec[i].syms, f->sec[i].nsyms, f->sym);
    return 0;
}

#define ATPATCH ".dvatpatch."

static int starts(const char *s, const char *pre)
{
    while (*pre) if (*s++ != *pre++) return 0;
    return 1;
}

/* a symbol of the image: DV_ATPATCH's functions and the notes are not in it */
static int defined(const struct obj *f, const struct sym *y)
{
    return y->shndx != SHN_UNDEF && y->shndx < (u32)f->nsec && y->name[0] && y->type <= STT_FUNC && !is_label(y) &&
           (f->sec[y->shndx].flags & SHF_ALLOC) && !starts(f->sec[y->shndx].name, ATPATCH) &&
           !starts(f->sec[y->shndx].name, ".note");
}

/* the symbol of section si that holds offset t (the last one at or before
 * it; the first one when t is before every symbol); -1 when it has none */
static long cover(const struct obj *f, const struct sec *s, long t)
{
    long i, best = -1;
    for (i = 0; i < s->nsyms; i++) {
        if ((long)f->sym[s->syms[i]].value <= t) best = s->syms[i];
        else break;
    }
    if (best < 0 && s->nsyms) best = s->syms[0];
    return best;
}

/* does symbol y have its section to itself (so the patch can carry it)? */
static int own_section(const struct obj *f, const struct sym *y)
{
    const struct sec *s = &f->sec[y->shndx];
    return y->value == 0 && s->nsyms == 1;
}

/* ------------------------------------------------------------------ comparing */
struct tgt { int kind; const char *key; long delta; const u8 *p; ul n; struct obj *f; long si; long sym; };

static int pcrel(u32 t) { return t == R_PC32 || t == R_PLT32; }
static int fieldsz(u32 t)
{
    if (t == R_64) return 8;
    if (t == R_PC32 || t == R_PLT32 || t == R_32 || t == R_32S) return 4;
    return 0;
}

/* what relocation r of object f points at (struct tgt); 0, or -1 */
static int tgt_of(struct lb *b, struct obj *f, const struct rel *r, struct tgt *t)
{
    const struct sym *y = &f->sym[r->sym];
    const struct sec *s;
    long base, ti;
    int anchorless;
    t->kind = 0; t->key = 0; t->delta = 0; t->p = 0; t->n = 0; t->f = f; t->si = -1; t->sym = -1;
    if (y->shndx == SHN_UNDEF) { t->kind = T_KEY; t->key = y->name; t->delta = r->addend; return 0; }
    if (y->shndx == SHN_ABS) { t->kind = T_ABS; t->delta = (long)y->value + r->addend; return 0; }
    if (y->shndx == SHN_COMMON) { t->kind = T_KEY; t->key = y->key; t->delta = r->addend; t->sym = (long)r->sym; return 0; }
    if (y->shndx >= (u32)f->nsec) { fail3(b, 2, "a relocation into a reserved section in ", f->name, 0); return -1; }
    s = &f->sec[y->shndx];
    t->si = (long)y->shndx;
    anchorless = y->type == STT_SECTION || is_label(y);
    base = anchorless ? (long)y->value + r->addend + (pcrel(r->type) ? 4 : 0) : (long)y->value;
    if (s->flags & SHF_MERGE) {
        ul k;
        if (base < 0 || (ul)base >= s->size || !s->data) {
            fail3(b, 2, "a relocation points outside a constant pool in ", f->name, 0);
            return -1;
        }
        t->delta = anchorless ? (pcrel(r->type) ? -4 : 0) : r->addend;
        t->p = s->data + base;
        if (s->flags & SHF_STRINGS) {
            t->kind = T_STR;
            for (k = (ul)base; k < s->size && s->data[k]; k++) { }
            t->n = k - (ul)base + (k < s->size ? 1 : 0);
        } else {
            t->kind = T_CST;
            t->n = s->entsize ? s->entsize : 1;
            if ((ul)base + t->n > s->size) t->n = s->size - (ul)base;
        }
        return 0;
    }
    if (!anchorless) ti = (long)r->sym;
    else {
        ti = cover(f, s, base);
        if (ti < 0) { t->kind = T_ANON; t->delta = (long)y->value + r->addend; return 0; }
    }
    t->sym = ti;
    t->key = f->sym[ti].key;
    t->delta = (long)y->value + r->addend - (long)f->sym[ti].value;
    t->kind = (f->sym[ti].type == STT_OBJECT && !(s->flags & SHF_WRITE) && s->type != SHT_NOBITS) ? T_RO : T_KEY;
    return 0;
}

static int m_eq(const u8 *a, const u8 *c, ul n)
{
    ul i;
    for (i = 0; i < n; i++) if (a[i] != c[i]) return 0;
    return 1;
}

/* the first relocation of s at or after offset at */
static long rel_from(const struct sec *s, ul at)
{
    long lo = 0, hi = s->nrel;
    while (lo < hi) {
        long mid = (lo + hi) / 2;
        if (s->rel[mid].off < at) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* pairs being compared right now: assumed equal while in progress (a table
 * may point at itself) */
#define MAX_DEPTH 24
static const void *cmp_a[MAX_DEPTH], *cmp_c[MAX_DEPTH];
static ul cmp_oa[MAX_DEPTH], cmp_oc[MAX_DEPTH];

static int range_same(struct lb *b, struct obj *fa, long sia, ul oa, struct obj *fc, long sic, ul oc, ul n, int depth);
static ul numbered_stem(const char *k);

/* can the new contents of constant yc of object fc go over the running ones of ya?  Not for a numbered name ("text.3"):
 * the compiler counts those anew in every build, so the old one of that name may be another function's */
static int in_place(struct lb *b, const struct sym *ya, struct obj *fc, const struct sym *yc)
{
    long k;
    if (!b->v2 || !ya->size || ya->size != yc->size || !s_eq(ya->key, yc->key) || numbered_stem(yc->key) || !own_section(fc, yc))
        return 0;
    k = hm_find(&b->kkeys, yc->key);
    return k >= 0 && b->kkeys.b[k] == 1 && b->kel->sym[b->kkeys.a[k]].size == yc->size;
}

static int tgt_same(struct lb *b, const struct tgt *x, const struct tgt *z, int depth)
{
    if (x->kind != z->kind || x->delta != z->delta) return 0;
    switch (x->kind) {
    case T_KEY: return s_eq(x->key, z->key);
    case T_ABS: return 1;
    case T_STR:
    case T_CST: return x->n == z->n && m_eq(x->p, z->p, x->n);
    case T_RO: {
        /* x is the new build's here (compare_obj's order), z the from build's */
        const struct sym *ya = &x->f->sym[x->sym], *yc = &z->f->sym[z->sym];
        if (in_place(b, yc, x->f, ya)) return 1;
        return ya->size == yc->size && range_same(b, x->f, (long)ya->shndx, ya->value, z->f, (long)yc->shndx, yc->value,
                                                  ya->size, depth + 1); }
    case T_ANON: {
        const struct sec *sa = &x->f->sec[x->si], *sc = &z->f->sec[z->si];
        return sa->size == sc->size && range_same(b, x->f, x->si, 0, z->f, z->si, 0, sa->size, depth + 1); }
    }
    return 0;
}

/* are [oa, oa+n) of section sia of fa and [oc, oc+n) of sic of fc the same,
 * relocations compared by what they point at? */
static int range_same(struct lb *b, struct obj *fa, long sia, ul oa, struct obj *fc, long sic, ul oc, ul n, int depth)
{
    const struct sec *sa = &fa->sec[sia], *sc = &fc->sec[sic];
    long ia, ic, ja, jc, k, d;
    ul i;
    if (depth >= MAX_DEPTH) return 0;
    if ((sa->type == SHT_NOBITS) != (sc->type == SHT_NOBITS)) return 0;
    if (oa + n > sa->size || oc + n > sc->size) return 0;
    for (d = 0; d < depth; d++)
        if (cmp_a[d] == (const void *)sa && cmp_c[d] == (const void *)sc && cmp_oa[d] == oa && cmp_oc[d] == oc) return 1;
    ia = rel_from(sa, oa);
    ic = rel_from(sc, oc);
    for (ja = ia; ja < sa->nrel && sa->rel[ja].off < oa + n; ja++) { }
    for (jc = ic; jc < sc->nrel && sc->rel[jc].off < oc + n; jc++) { }
    if (ja - ia != jc - ic) return 0;
    cmp_a[depth] = sa; cmp_c[depth] = sc; cmp_oa[depth] = oa; cmp_oc[depth] = oc;
    for (k = 0; k < ja - ia; k++) {
        const struct rel *ra = &sa->rel[ia + k], *rc = &sc->rel[ic + k];
        struct tgt x, z;
        if (ra->off - oa != rc->off - oc || ra->type != rc->type) return 0;
        if (!fieldsz(ra->type)) { fail3(b, 2, "an unsupported relocation type in ", fa->name, 0); return 0; }
        if (tgt_of(b, fa, ra, &x) || tgt_of(b, fc, rc, &z)) return 0;
        if (!tgt_same(b, &x, &z, depth)) return 0;
    }
    if (sa->type == SHT_NOBITS) return 1;
    k = ia;
    for (i = 0; i < n; i++) {
        while (k < ja && sa->rel[k].off + (ul)fieldsz(sa->rel[k].type) <= oa + i) k++;
        if (k < ja && sa->rel[k].off <= oa + i) continue;            /* inside a relocated field */
        if (sa->data[oa + i] != sc->data[oc + i]) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ the checks */
/* the .note.dvlayout lines of a and c agree for every type both describe */
static const char *line_end(const char *p, const char *e) { while (p < e && *p != '\n') p++; return p; }

static ul tag_len(const char *p, const char *e)           /* "struct task " */
{
    const char *q = p;
    int sp = 0;
    while (q < e && *q != '\n') { if (*q == ' ' && ++sp == 2) return (ul)(q - p) + 1; q++; }
    return 0;
}

static int has_line(const char *b0, ul n, const char *l, ul ll)
{
    const char *p = b0, *e = b0 + n;
    while (p < e) {
        const char *q = line_end(p, e);
        if ((ul)(q - p) == ll && m_eq((const u8 *)p, (const u8 *)l, ll)) return 1;
        p = q + 1;
    }
    return 0;
}

static int has_tag(const char *b0, ul n, const char *t, ul tl)
{
    const char *p = b0, *e = b0 + n;
    while (p < e) {
        const char *q = line_end(p, e);
        if ((ul)(q - p) >= tl && m_eq((const u8 *)p, (const u8 *)t, tl)) return 1;
        p = q + 1;
    }
    return 0;
}

static int layout_check(struct lb *b, struct obj *nf, struct obj *of)
{
    int pass;
    if (!nf->layout || !of->layout) {
        if (b->o->no_layout) {
            if (!b->warned_layout) say(b, "dvpatch: warning: objects without .note.dvlayout: type layouts not compared");
            b->warned_layout = 1;
            return 0;
        }
        fail3(b, 1, "no .note.dvlayout in ", nf->layout ? of->name : nf->name, " (not built by the OS compiler)");
        return -1;
    }
    for (pass = 0; pass < 2; pass++) {
        const char *x = pass ? of->layout : nf->layout, *y = pass ? nf->layout : of->layout;
        ul xn = pass ? of->layout_len : nf->layout_len, yn = pass ? nf->layout_len : of->layout_len;
        const char *p = x, *e = x + xn;
        while (p < e) {
            const char *q = line_end(p, e);
            ul tl = tag_len(p, q);
            if (tl && has_tag(y, yn, p, tl) && !has_line(y, yn, p, (ul)(q - p))) {
                char what[96];
                ul k;
                for (k = 0; k + 1 < tl && k < sizeof what - 1; k++) what[k] = p[k];
                what[k] = 0;
                {
                    struct sb s;
                    s.p = 0; s.n = 0; s.cap = 0;
                    sb_add(b, &s, "layout changed: ");
                    sb_add(b, &s, what);
                    sb_add(b, &s, " (");
                    sb_add(b, &s, nf->src);
                    sb_add(b, &s, ")");
                    fail3(b, 1, s.p ? s.p : "layout changed", 0, 0);
                }
                return -1;
            }
            p = q + 1;
        }
    }
    return 0;
}

static int listed(const char *p, ul n, const char *name)
{
    const char *e = p + n;
    if (!p) return 0;
    while (p < e) {
        if (s_eq(p, name)) return 1;
        while (p < e && *p) p++;
        while (p < e && !*p) p++;
    }
    return 0;
}
static int nopatch(const struct obj *f, const char *name)
{
    return listed(f->nopatch, f->nopatch_len, name) || listed(f->nopatch, f->nopatch_len, "*");
}
/* DV_INUSE_OK(fn, words): "fn\twords".  It speaks of one change: a line the from object has too was for an earlier one */
static int inuse_ok(const struct obj *nf, const struct obj *of, const char *name)
{
    const char *p = nf->inuse, *e = p + nf->inuse_len;
    while (p && p < e) {
        ul i = 0;
        while (name[i] && p[i] == name[i]) i++;
        if (!name[i] && p[i] == '\t' && !listed(of->inuse, of->inuse_len, p)) return 1;
        while (p < e && *p) p++;
        while (p < e && !*p) p++;
    }
    return 0;
}
static long atpatch(const struct obj *f, const char *var)          /* DV_ATPATCH(var)'s section, -1 */
{
    long i;
    for (i = 1; i < f->nsec; i++)
        if (starts(f->sec[i].name, ATPATCH) && s_eq(f->sec[i].name + s_len(ATPATCH), var)) return i;
    return -1;
}

/* symbol yi of object fi: its new contents are written over the running ones at the stop */
static int add_val(struct lb *b, long fi, long yi)
{
    if (b->nvals == b->valcap) {
        long nc = b->valcap ? b->valcap * 2 : 32, i, *n = (long *)lb_alloc(b, (ul)nc * sizeof(long));
        if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < b->nvals; i++) n[i] = b->vals[i];
        b->vals = n; b->valcap = nc;
    }
    b->vals[b->nvals++] = fi << 32 | yi;
    if (!(b->newo[fi].sec[b->newo[fi].sym[yi].shndx].flags & SHF_WRITE)) b->nconst++;
    b->newo[fi].sym[yi].state = ST_SAME;
    return 0;
}
static int add_run(struct lb *b, long fi, long si)
{
    if (!b->runs) b->runs = (long *)lb_alloc(b, 256 * sizeof(long));
    if (!b->runs) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    if (b->nruns == 256) { fail3(b, 1, "more than 256 DV_ATPATCH", 0, 0); return -1; }
    b->runs[b->nruns++] = fi << 32 | si;
    return 0;
}

/* struct mod_info (kernel/module.h): the version and the description may differ, and the entry points and state's
 * number; the rest of it only counts when the add-on is loaded */
#define MI_VERSION  56
#define MI_DEPENDS  136
#define MI_STATE    200
#define MI_IDS      204         /* npci, nusb, the tables */
#define MI_INIT     400
#define MI_PROBE    416
#define MI_LOAD     440         /* load_state */
static int modinfo_ok(struct lb *b, const struct sec *n, const struct sec *o)
{
    const u8 *x = n->data, *y = o->data;
    ul ptrs = n->nrel ? n->rel[0].off : n->size;       /* the first pointer: init */
    if (!x || !y || n->size != o->size || n->size < MI_IDS || ptrs < MI_IDS) { fail3(b, 1, "its .modinfo has another form", 0, 0); return 0; }
    if (!m_eq(x, y, 4) || !m_eq(x + 4, y + 4, 2) || !m_eq(x + 8, y + 8, 24)) { fail3(b, 1, "it is for another add-on interface", 0, 0); return 0; }
    if (!m_eq(x + 32, y + 32, 24)) { fail3(b, 1, "it is another add-on", 0, 0); return 0; }
    if (!m_eq(x + MI_DEPENDS, y + MI_DEPENDS, MI_STATE - MI_DEPENDS)) { fail3(b, 1, "it needs other add-ons now", 0, 0); return 0; }
    if (!m_eq(x + MI_IDS, y + MI_IDS, ptrs - MI_IDS)) { fail3(b, 1, "its list of devices changed", 0, 0); return 0; }
    return 1;
}

/* function-local statics are named "name.N" by the compilers */
static ul numbered_stem(const char *k)
{
    ul n = s_len(k), i = n;
    while (i > 0 && k[i - 1] >= '0' && k[i - 1] <= '9') i--;
    if (i == n || i == 0 || k[i - 1] != '.') return 0;
    return i - 1;
}

static void refuse_key(struct lb *b, const char *why, const char *key) { fail3(b, 1, why, key, 0); }

/* FUNCTION-LOCAL STATICS.  gcc counts them through the file ("said.0", "said.1"): a new one moves the numbers of the
 * others, so the name does not say which variable it is; the function that uses it does.  pair_statics matches the
 * writable ones of a file by their name without the number, their size and a function that uses both.  A matched one
 * goes by its old name from here on (the running code's), and the patch says its new name for later patches
 * (make_info: a value without contents). */
struct use { long sym; const char *fn; ul len; };

/* the functions (without gcc's .part.0 and the like) and the data that use the writable numbered statics of f */
static struct use *static_uses(struct lb *b, struct obj *f, long *n)
{
    struct use *u = 0;
    long k, j, pass;
    for (pass = 0; pass < 2; pass++) {
        *n = 0;
        for (k = 1; k < f->nsec; k++) {
            const struct sec *s = &f->sec[k];
            if (!(s->flags & SHF_ALLOC) || starts(s->name, ATPATCH)) continue;
            for (j = 0; j < s->nrel; j++) {
                struct tgt t;
                const char *fn;
                ul l = 0;
                long c;
                if (tgt_of(b, f, &s->rel[j], &t)) return 0;
                if (t.kind != T_KEY || t.sym < 0 || !numbered_stem(f->sym[t.sym].key)) continue;
                if (pass) {
                    c = cover(f, s, (long)s->rel[j].off);
                    fn = c >= 0 ? f->sym[c].name : "";
                    while (fn[l] && fn[l] != '.') l++;
                    u[*n].sym = t.sym; u[*n].fn = fn; u[*n].len = l;
                }
                ++*n;
            }
        }
        if (!pass && !(u = (struct use *)lb_alloc(b, (ul)*n * sizeof(struct use) + 8))) { fail3(b, 2, "out of memory", 0, 0); return 0; }
    }
    return u;
}

static int is_static(const struct obj *f, const struct sym *y)
{
    return defined(f, y) && y->type == STT_OBJECT && y->bind == STB_LOCAL && (f->sec[y->shndx].flags & SHF_WRITE) && numbered_stem(y->key);
}

/* 1: old static o and new static n: one variable.  2: the same name in front, that is all */
static int same_static(const struct obj *of, long o, const struct use *uo, long no, const struct obj *nf, long n, const struct use *un, long nn)
{
    const struct sym *x = &of->sym[o], *y = &nf->sym[n];
    ul st = numbered_stem(y->key);
    long i, j, used = 0;
    if (numbered_stem(x->key) != st || !m_eq((const u8 *)x->key, (const u8 *)y->key, st)) return 0;
    if (x->size != y->size) return 2;
    for (i = 0; i < nn; i++) used += un[i].sym == n;
    for (i = 0; i < no; i++) used += uo[i].sym == o;
    if (!used) return s_eq(x->key, y->key) ? 1 : 2;
    for (i = 0; i < nn; i++)
        for (j = 0; un[i].sym == n && j < no; j++)
            if (uo[j].sym == o && uo[j].len == un[i].len && m_eq((const u8 *)uo[j].fn, (const u8 *)un[i].fn, un[i].len)) return 1;
    return 2;
}

static int pair_statics(struct lb *b, struct obj *nf, const struct obj *of)
{
    long no = 0, nn = 0, i, j, pass;
    const struct use *uo, *un;
    char *taken = (char *)lb_alloc(b, (ul)of->nsym + 8), *done = (char *)lb_alloc(b, (ul)nf->nsym + 8);
    if (!taken || !done) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    for (i = 0; i < nf->nsym; i++) nn += is_static(nf, &nf->sym[i]);
    if (!nn) return 0;
    uo = static_uses(b, (struct obj *)of, &no);
    un = static_uses(b, nf, &nn);
    if (!uo || !un) return -1;
    for (pass = 0; pass < 2; pass++)                    /* those that kept their number first */
        for (i = 0; i < nf->nsym; i++) {
            struct sym *y = &nf->sym[i];
            long hit = -1, many = 0;
            if (!is_static(nf, y) || done[i]) continue;
            for (j = 0; j < of->nsym; j++) {
                if (taken[j] || !is_static(of, &of->sym[j]) || (!pass && !s_eq(of->sym[j].key, y->key))) continue;
                if (same_static(of, j, uo, no, nf, i, un, nn) == 1) { hit = j; many++; }
            }
            if (many > 1) { refuse_key(b, "a function-local static was renumbered: ", y->key); return -1; }
            if (!many) continue;
            taken[hit] = 1;
            done[i] = 1;
            if (!s_eq(of->sym[hit].key, y->key)) {
                if (!b->v2) { refuse_key(b, "a function-local static was renumbered: ", y->key); return -1; }
                y->newkey = y->key;
                y->key = of->sym[hit].key;
                b->nname++;
            }
        }
    for (i = 0; i < nf->nsym; i++) {                    /* the rest is new: unless an old one of that name was not found again */
        struct sym *y = &nf->sym[i];
        if (!is_static(nf, y) || done[i]) continue;
        for (j = 0; j < of->nsym; j++)
            if (!taken[j] && is_static(of, &of->sym[j]) && same_static(of, j, uo, no, nf, i, un, nn)) {
                refuse_key(b, "a function-local static changed its size or its function: ", y->key);
                return -1;
            }
        y->fresh = hm_find(&b->oldkeys, y->key) >= 0;
        if (y->fresh && !b->v2) { refuse_key(b, "a function-local static was renumbered: ", y->key); return -1; }
        if (y->fresh) b->nname++;
    }
    return 0;
}

/* compare one new object with its `from` object: every function's state, and
 * the refusals */
static int compare_obj(struct lb *b, long ni)
{
    struct obj *nf = &b->newo[ni];
    struct obj *of = nf->old >= 0 ? &b->oldo[nf->old] : 0;
    long i;
    if (!nf->is_c) {
        /* assembly: every allocated section the same, or a restart */
        long k;
        if (!of) { fail3(b, 1, "a new assembly file: ", nf->name, 0); return -1; }
        for (i = 1; i < nf->nsec; i++) {
            const struct sec *s = &nf->sec[i];
            long hit = -1;
            if (!(s->flags & SHF_ALLOC)) continue;
            for (k = 1; k < of->nsec; k++) if (s_eq(of->sec[k].name, s->name)) { hit = k; break; }
            if (hit < 0 || of->sec[hit].size != s->size || !range_same(b, nf, i, 0, of, hit, 0, s->size, 0)) {
                fail3(b, 1, "assembly changed: ", nf->src[0] ? nf->src : nf->name, 0);
                return -1;
            }
        }
        for (i = 0; i < nf->nsym; i++) nf->sym[i].state = ST_SAME;
        return 0;
    }
    if (of && (layout_check(b, nf, of) || pair_statics(b, nf, of))) return -1;
    for (i = 0; i < nf->nsym; i++) {
        struct sym *y = &nf->sym[i];
        long m;
        struct obj *mo;
        struct sym *my;
        if (!defined(nf, y)) continue;
        m = y->fresh ? -1 : hm_find(&b->oldkeys, y->key);
        if (m < 0) {
            y->state = ST_NEW;
            if (y->type == STT_OBJECT && atpatch(nf, y->name) >= 0) {        /* a new variable the running state fills */
                if (!b->v2) { refuse_key(b, "the from core cannot run DV_ATPATCH for ", y->key); return -1; }
                if (add_run(b, ni, atpatch(nf, y->name))) return -1;
            }
            continue;
        }
        if (b->oldkeys.a[m] < 0) { refuse_key(b, "a symbol is not unique in the from core: ", y->key); return -1; }
        mo = &b->oldo[b->oldkeys.a[m]];
        my = &mo->sym[b->oldkeys.b[m]];
        y->oo = b->oldkeys.a[m];
        y->os = b->oldkeys.b[m];
        if (y->type == STT_FUNC || (y->type == STT_NOTYPE && (nf->sec[y->shndx].flags & SHF_EXEC))) {
            int same = y->size == my->size && my->type == y->type &&
                       range_same(b, nf, (long)y->shndx, y->value, mo, (long)my->shndx, my->value, y->size, 0);
            if (b->failed) return -1;
            y->state = same ? ST_SAME : ST_CHANGED;
            if (same) continue;
            if (y->type != STT_FUNC || !own_section(nf, y) || !own_section(mo, my)) {
                refuse_key(b, "code changed outside its own section (assembly?): ", y->key);
                return -1;
            }
            if ((nopatch(nf, y->name) || nopatch(mo, my->name)) && !inuse_ok(nf, mo, y->name)) { refuse_key(b, "a DV_NOPATCH function changed: ", y->key); return -1; }
            if (my->size < 5) { refuse_key(b, "a changed function is shorter than its entry jump: ", y->key); return -1; }
            continue;
        }
        if (nf->sec[y->shndx].flags & SHF_WRITE) {
            int same;
            if (s_eq(nf->sec[y->shndx].name, ".ksyms") || s_eq(y->key, "ksyms_blob")) { y->state = ST_SAME; continue; }
            same = y->size == my->size && (nf->sec[y->shndx].type == SHT_NOBITS) == (mo->sec[my->shndx].type == SHT_NOBITS) &&
                   range_same(b, nf, (long)y->shndx, y->value, mo, (long)my->shndx, my->value, y->size, 0);
            if (b->failed) return -1;
            y->state = ST_SAME;
            if (same) continue;
            if (y->size != my->size) { refuse_key(b, "a variable changed its size: ", y->key); return -1; }
            if (b->v2 && atpatch(nf, y->name) >= 0) {
                if (add_run(b, ni, atpatch(nf, y->name))) return -1;
            } else if (b->v2 && listed(nf->newval, nf->newval_len, y->name) && own_section(nf, y)) {
                if (add_val(b, ni, i)) return -1;
            } else {
                refuse_key(b, "a variable changed its initial value: ", y->key);
                return -1;
            }
            continue;
        }
        /* read-only: compared through the references to it */
        y->state = (y->size == my->size &&
                    range_same(b, nf, (long)y->shndx, y->value, mo, (long)my->shndx, my->value, y->size, 0)) ? ST_SAME : ST_CHANGED;
        if (b->failed) return -1;
        if (b->o->mod && s_eq(nf->sec[y->shndx].name, ".modexport")) {
            if (y->state == ST_CHANGED) { fail3(b, 1, "its exports changed", 0, 0); return -1; }
            continue;
        }
        if (b->o->mod && s_eq(nf->sec[y->shndx].name, ".modinfo") && !modinfo_ok(b, &nf->sec[y->shndx], &mo->sec[my->shndx])) return -1;
        if (y->state == ST_CHANGED && in_place(b, my, nf, y) && add_val(b, ni, i)) return -1;
    }
    if (b->o->mod && of) {               /* its exports are an array: as many as before */
        ul n[2];
        long k;
        n[0] = n[1] = 0;
        for (k = 1; k < nf->nsec; k++) if (s_eq(nf->sec[k].name, ".modexport")) n[0] += nf->sec[k].size;
        for (k = 1; k < of->nsec; k++) if (s_eq(of->sec[k].name, ".modexport")) n[1] += of->sec[k].size;
        if (n[0] != n[1]) { fail3(b, 1, "its exports changed", 0, 0); return -1; }
    }
    /* assembly inside a C file (file-scope asm in .text) */
    if (of) {
        long k;
        for (i = 1; i < nf->nsec; i++) {
            const struct sec *s = &nf->sec[i];
            long hit = -1;
            if (!(s->flags & SHF_EXEC) || !s_eq(s->name, ".text")) continue;
            for (k = 1; k < of->nsec; k++) if (s_eq(of->sec[k].name, s->name)) { hit = k; break; }
            if (hit < 0 ? s->size != 0 : (of->sec[hit].size != s->size || !range_same(b, nf, i, 0, of, hit, 0, s->size, 0))) {
                fail3(b, 1, "assembly changed in ", nf->src, 0);
                return -1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ the patch */
static int need_copy(const struct obj *f, const struct sym *y)
{
    if (y->state == ST_NEW) return 1;
    return y->state == ST_CHANGED && y->type == STT_OBJECT && !(f->sec[y->shndx].flags & SHF_WRITE);
}

static long add_glob(struct lb *b, const char *name, int type, long sec, ul value, ul size)
{
    struct osym *g;
    if (b->nglob == b->globcap) {
        long nc = b->globcap ? b->globcap * 2 : 64, i;
        struct osym *n = (struct osym *)lb_alloc(b, (ul)nc * sizeof(struct osym));
        if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < b->nglob; i++) n[i] = b->glob[i];
        b->glob = n; b->globcap = nc;
    }
    g = &b->glob[b->nglob];
    g->name = name; g->bind = STB_GLOBAL; g->type = type; g->sec = sec; g->value = value; g->size = size;
    return b->nglob++;
}

static long add_loc(struct lb *b, const char *name, int type, long sec, ul value, ul size)
{
    struct osym *g;
    if (b->nloc == b->locap) {
        long nc = b->locap ? b->locap * 2 : 64, i;
        struct osym *n = (struct osym *)lb_alloc(b, (ul)nc * sizeof(struct osym));
        if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < b->nloc; i++) n[i] = b->loc[i];
        b->loc = n; b->locap = nc;
    }
    g = &b->loc[b->nloc];
    g->name = name; g->bind = STB_LOCAL; g->type = type; g->sec = sec; g->value = value; g->size = size;
    return b->nloc++;
}

static long add_osec(struct lb *b, long fi, long si, const char *name, u32 type, ul flags, ul align, ul size,
                     const u8 *data)
{
    struct osec *s;
    if (b->nos == b->oscap) {
        long nc = b->oscap ? b->oscap * 2 : 64, i;
        struct osec *n = (struct osec *)lb_alloc(b, (ul)nc * sizeof(struct osec));
        if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < b->nos; i++) n[i] = b->os[i];
        b->os = n; b->oscap = nc;
    }
    s = &b->os[b->nos];
    s->f = fi; s->si = si; s->name = name; s->type = type; s->flags = flags; s->align = align ? align : 1;
    s->size = size; s->data = data; s->own = 0; s->rel = 0; s->nrel = 0; s->cap = 0; s->off = 0;
    return b->nos++;
}

static int add_orel(struct lb *b, long o, ul off, u32 type, int hk, long hi, long addend)
{
    struct osec *s = &b->os[o];
    if (s->nrel == s->cap) {
        long nc = s->cap ? s->cap * 2 : 16, i;
        struct orel *n = (struct orel *)lb_alloc(b, (ul)nc * sizeof(struct orel));
        if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (i = 0; i < s->nrel; i++) n[i] = s->rel[i];
        s->rel = n; s->cap = nc;
    }
    s->rel[s->nrel].off = off;
    s->rel[s->nrel].type = type;
    s->rel[s->nrel].hk = hk;
    s->rel[s->nrel].hi = hi;
    s->rel[s->nrel].addend = addend;
    s->nrel++;
    return 0;
}

/* carry section si of new object fi into the patch (once); its index */
static long carry(struct lb *b, long fi, long si)
{
    struct obj *f = &b->newo[fi];
    struct sec *s = &f->sec[si];
    long o, i;
    if (s->out >= 0) return s->out;
    o = add_osec(b, fi, si, s->name, s->type, s->flags & (SHF_WRITE | SHF_ALLOC | SHF_EXEC | SHF_MERGE | SHF_STRINGS),
                 s->align, s->size, s->data);
    if (o < 0) return -1;
    s->out = o;
    /* the symbols it defines: exported when new (or a changed constant), local otherwise */
    for (i = 0; i < s->nsyms; i++) {
        struct sym *y = &f->sym[s->syms[i]];
        if (y->outsym >= 0) continue;
        if (need_copy(f, y)) {
            y->outsym = add_glob(b, y->key, y->type, o, y->value, y->size);
            if (y->state == ST_NEW && y->type == STT_FUNC) b->cnew++;
            else if (y->state == ST_NEW) b->cnewdata++;
            else b->crocopy++;
        } else y->outsym = add_loc(b, y->key, y->type, o, y->value, y->size);
    }
    if (b->nwork == b->workcap) {
        long nc = b->workcap ? b->workcap * 2 : 64, k;
        long *n = (long *)lb_alloc(b, (ul)nc * sizeof(long));
        if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        for (k = 0; k < b->nwork; k++) n[k] = b->work[k];
        b->work = n; b->workcap = nc;
    }
    b->work[b->nwork++] = o;
    return o;
}

/* a reference to the running core's symbol key */
static int ext_ref(struct lb *b, const char *key, int *hk, long *hi)
{
    long m = hm_find(&b->ext, key), k;
    if (m >= 0) { *hk = H_GLOB; *hi = b->ext.a[m]; return 0; }
    k = hm_find(&b->kkeys, key);
    if (k < 0 && b->o->mod) {                   /* an import: the patcher looks it up among the exports */
        const struct obj *of = &b->oldo[0];
        for (m = 0; m < of->nsym; m++) if (of->sym[m].shndx == SHN_UNDEF && s_eq(of->sym[m].name, key)) break;
        if (m == of->nsym) b->cimp++;
    } else if (k < 0) { refuse_key(b, "the from core has no symbol ", key); return -1; }
    if (k >= 0 && b->kkeys.b[k] > 1) { refuse_key(b, "the from core has more than one ", key); return -1; }
    m = add_glob(b, key, STT_NOTYPE, -1, 0, 0);
    if (m < 0 || hm_add(b, &b->ext, key, m, 0) < 0) return -1;
    *hk = H_GLOB;
    *hi = m;
    return 0;
}

/* what relocation r of carried section (fi, s) becomes in the patch */
static int resolve(struct lb *b, long fi, const struct rel *r, int *hk, long *hi, long *add)
{
    struct obj *f = &b->newo[fi];
    struct sym *y = &f->sym[r->sym];
    struct sec *s;
    struct sym *ty;
    long ti, base;
    int anchorless;
    if (y->shndx == SHN_UNDEF) {
        long g = hm_find(&b->newglob, y->name);
        if (g >= 0) {
            struct obj *gf = &b->newo[b->newglob.a[g]];
            struct sym *gy = &gf->sym[b->newglob.b[g]];
            if (need_copy(gf, gy)) {
                long o;
                if (!own_section(gf, gy)) { refuse_key(b, "a new symbol shares its section: ", gy->key); return -1; }
                o = carry(b, b->newglob.a[g], (long)gy->shndx);
                if (o < 0) return -1;
                *hk = H_SEC; *hi = o; *add = r->addend + (long)gy->value;
                return 0;
            }
        }
        *add = r->addend;
        return ext_ref(b, y->name, hk, hi);
    }
    if (y->shndx >= (u32)f->nsec) { refuse_key(b, "a relocation against an absolute or common symbol: ", y->name); return -1; }
    s = &f->sec[y->shndx];
    anchorless = y->type == STT_SECTION || is_label(y);
    if ((s->flags & SHF_MERGE) || !s->nsyms) {
        long o = carry(b, fi, (long)y->shndx);
        if (o < 0) return -1;
        *hk = H_SEC; *hi = o; *add = r->addend + (long)y->value;
        return 0;
    }
    base = anchorless ? (long)y->value + r->addend + (pcrel(r->type) ? 4 : 0) : (long)y->value;
    ti = anchorless ? cover(f, s, base) : (long)r->sym;
    ty = &f->sym[ti];
    if (need_copy(f, ty)) {
        long o;
        if (!own_section(f, ty)) { refuse_key(b, "a new symbol shares its section: ", ty->key); return -1; }
        o = carry(b, fi, (long)y->shndx);
        if (o < 0) return -1;
        *hk = H_SEC; *hi = o; *add = r->addend + (long)y->value;
        return 0;
    }
    if (ty->state == ST_CHANGED && ty->type == STT_FUNC &&
        (long)y->value + r->addend + (pcrel(r->type) ? 4 : 0) != (long)ty->value) {
        /* into the middle of a changed function (a switch table): its copy;
         * its entry is reached through the old address, which keeps
         * function pointers equal */
        long o = carry(b, fi, (long)y->shndx);
        if (o < 0) return -1;
        *hk = H_SEC; *hi = o; *add = r->addend + (long)y->value;
        return 0;
    }
    *add = r->addend + (long)y->value - (long)ty->value;
    return ext_ref(b, ty->key, hk, hi);
}

/* ------------------------------------------------------------------ what only runs at the start */
/* the function that relocation r of object fi leads to; 0 none */
static struct sym *func_of(struct lb *b, long fi, const struct rel *r, long *of)
{
    struct obj *f = &b->newo[fi];
    struct sym *y = &f->sym[r->sym];
    *of = fi;
    if (y->shndx == SHN_UNDEF) {
        long g = hm_find(&b->newglob, y->name);
        if (g < 0) return 0;
        *of = b->newglob.a[g];
        y = &b->newo[*of].sym[b->newglob.b[g]];
    } else if (y->shndx >= (u32)f->nsec) return 0;
    else if (y->type == STT_SECTION || is_label(y)) {
        long t = cover(f, &f->sec[y->shndx], (long)y->value + r->addend + (pcrel(r->type) ? 4 : 0));
        if (t < 0) return 0;
        y = &f->sym[t];
    }
    return y->type == STT_FUNC || y->type == STT_NOTYPE ? y : 0;
}

/* a call or a jump (the function runs when this one does), not its address being taken */
static int is_call(const struct sec *s, const struct rel *r)
{
    if (!pcrel(r->type) || !s->data || r->off < 2) return 0;
    return s->data[r->off - 1] == 0xE8 || s->data[r->off - 1] == 0xE9 ||
           (s->data[r->off - 2] == 0x0F && (s->data[r->off - 1] & 0xF0) == 0x80);
}

/* mark what function (fi, y) calls, and what that calls, and so on: early (1) or late (2) */
static int spread(struct lb *b, long fi, struct sym *y, int how)
{
    b->nwork = 0;
    for (;;) {
        if (!(how == 1 ? y->early : y->late)) {
            if (how == 1) y->early = 1; else y->late = 1;
            if (b->nwork == b->workcap) {
                long nc = b->workcap ? b->workcap * 2 : 1024, k;
                long *n = (long *)lb_alloc(b, (ul)nc * sizeof(long));
                if (!n) { fail3(b, 2, "out of memory", 0, 0); return -1; }
                for (k = 0; k < b->nwork; k++) n[k] = b->work[k];
                b->work = n; b->workcap = nc;
            }
            b->work[b->nwork++] = fi << 32 | (long)(y - b->newo[fi].sym);
        }
        /* the next one: called by what is on the list, taken off when it has no more */
        for (y = 0; b->nwork && !y;) {
            long top = b->work[b->nwork - 1], k;
            struct obj *f = &b->newo[top >> 32];
            struct sym *c = &f->sym[top & 0xFFFFFFFFl];
            const struct sec *s = &f->sec[c->shndx];
            for (k = rel_from(s, c->value); k < s->nrel && (s->rel[k].off < c->value + c->size || !c->size); k++) {
                struct sym *t;
                long of;
                if (!is_call(s, &s->rel[k])) continue;
                t = func_of(b, top >> 32, &s->rel[k], &of);
                if (t && !(how == 1 ? t->early : t->late)) { y = t; fi = of; break; }
            }
            if (!y) b->nwork--;
        }
        if (!y) return 0;
    }
}

/* does a function that may run after the start use variable v of object vf? */
static int used_late(struct lb *b, const struct obj *vf, const struct sym *v)
{
    long i, k, j;
    for (i = 0; i < b->nnew; i++) {
        struct obj *f = &b->newo[i];
        for (k = 1; k < f->nsec; k++) {
            const struct sec *s = &f->sec[k];
            if (!(s->flags & SHF_EXEC) || starts(s->name, ATPATCH)) continue;
            for (j = 0; j < s->nrel; j++) {
                struct tgt t;
                long c;
                if (tgt_of(b, f, &s->rel[j], &t)) return 0;
                if (t.kind != T_KEY || (t.sym >= 0 ? &f->sym[t.sym] != v : v->bind == STB_LOCAL || f == vf || !s_eq(t.key, v->name))) continue;
                c = cover(f, s, (long)s->rel[j].off);
                if (c >= 0 && f->sym[c].late) return 1;
            }
        }
    }
    return 0;
}

/* Which functions only run at the start: those kern_main (an add-on: init, probe, load_state) calls, directly or not,
 * and nothing that may run later does.  Later runs what a pointer leads to (a table, a stored address), what assembly
 * calls, and the loops that never end (DV_NOPATCH).  *note: the changed ones among them, by name. */
static int start_only(struct lb *b, struct sb *note)
{
    long i, k, j, of;
    int mod = b->o->mod != 0;
    for (i = 0; i < b->nnew; i++) {
        struct obj *f = &b->newo[i];
        for (k = 1; k < f->nsec; k++) {
            const struct sec *s = &f->sec[k];
            int info = mod && s_eq(s->name, ".modinfo");
            if (!(s->flags & SHF_ALLOC) || starts(s->name, ATPATCH)) continue;
            for (j = 0; j < s->nrel; j++) {
                struct sym *t;
                int first;
                if (f->is_c && (s->flags & SHF_EXEC) && is_call(s, &s->rel[j])) continue;
                t = func_of(b, i, &s->rel[j], &of);
                if (!t) continue;
                first = info ? s->rel[j].off == MI_INIT || s->rel[j].off == MI_PROBE || s->rel[j].off == MI_LOAD
                             : !mod && s_eq(t->name, "kern_main");
                if (spread(b, of, t, first ? 1 : 2)) return -1;
            }
        }
        for (k = 0; k < f->nsym; k++) {
            struct sym *y = &f->sym[k];
            if (y->type == STT_FUNC && defined(f, y) && !s_eq(y->name, "kern_main") && listed(f->nopatch, f->nopatch_len, y->name) &&
                spread(b, i, y, 2))
                return -1;
        }
    }
    b->nwork = 0;
    for (i = 0; i < b->nnew; i++) {
        struct obj *f = &b->newo[i];
        for (k = 0; k < f->nsym; k++) {
            struct sym *y = &f->sym[k];
            const struct sec *s;
            if (!defined(f, y) || y->type != STT_FUNC || !y->early || y->late || (y->state != ST_CHANGED && y->state != ST_NEW)) continue;
            if (y->state == ST_CHANGED) {
                if (b->nstart < 6) { sb_add(b, note, b->nstart ? ", " : ""); sb_add(b, note, y->name); }
                b->nstart++;
            }
            /* a variable that is new, set up here, and used by what runs later: the running code would find it empty */
            s = &f->sec[y->shndx];
            for (j = rel_from(s, y->value); j < s->nrel && s->rel[j].off < y->value + y->size; j++) {
                struct tgt t;
                struct sym *v;
                struct obj *vf = f;
                if (tgt_of(b, f, &s->rel[j], &t)) return -1;
                if (t.kind != T_KEY) continue;
                if (t.sym >= 0) v = &f->sym[t.sym];
                else {
                    long g = hm_find(&b->newglob, t.key);
                    if (g < 0) continue;
                    vf = &b->newo[b->newglob.a[g]];
                    v = &vf->sym[b->newglob.b[g]];
                }
                if (v->state != ST_NEW || v->type != STT_OBJECT || !(vf->sec[v->shndx].flags & SHF_WRITE) || atpatch(vf, v->name) >= 0) continue;
                if (used_late(b, vf, v)) {
                    struct sb w;
                    w.p = 0; w.n = 0; w.cap = 0;
                    sb_add(b, &w, "the new variable ");
                    sb_add(b, &w, v->key);
                    sb_add(b, &w, " is only set up at the start, by ");
                    sb_add(b, &w, y->name);
                    fail3(b, 1, w.p ? w.p : "out of memory", 0, 0);
                    return -1;
                }
            }
        }
    }
    if (b->nstart > 6) sb_add(b, note, ", ...");
    return 0;
}

/* ------------------------------------------------------------------ .dvlp and the file */
#define DVLP_MAGIC     0x504C5644ul
#define INFO_SIZE      88       /* version 1 */
#define INFO2_SIZE     200
#define FUNC_SIZE      48
#define VAL_SIZE       32

static void put_str(u8 *p, const char *s, ul cap)
{
    ul i;
    for (i = 0; i + 1 < cap && s && s[i]; i++) p[i] = (u8)s[i];
}

/* the id of a linked core, as module.c's mod_core_id() makes it: FNV-1a 64 of [__kernel_start, __core_ro_end), bytes
 * 8..11 as zero; 16 hex digits.  0, or -1: it has no such symbols */
static int core_id(struct lb *b, const struct obj *f, char *id)
{
    ul lo = 0, hi = 0, i, h = 0xcbf29ce484222325ul;
    long k;
    u8 *m;
    for (k = 0; k < f->nsym; k++) {
        if (s_eq(f->sym[k].name, "__kernel_start")) lo = f->sym[k].value;
        if (s_eq(f->sym[k].name, "__core_ro_end")) hi = f->sym[k].value;
    }
    if (!lo || hi <= lo || hi - lo > (64ul << 20)) return -1;
    m = (u8 *)lb_alloc(b, hi - lo);
    if (!m) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    for (k = 1; k < f->nsec; k++) {
        const struct sec *s = &f->sec[k];
        ul a = s->addr, e = s->addr + s->size;
        if (!(s->flags & SHF_ALLOC) || !s->data || e <= lo || a >= hi) continue;
        for (i = a < lo ? lo : a; i < e && i < hi; i++) m[i - lo] = s->data[i - a];
    }
    for (i = 0; i < hi - lo; i++) {
        h ^= i >= 8 && i < 12 ? 0 : m[i];
        h *= 0x100000001b3ul;
    }
    for (i = 0; i < 16; i++) {
        ul x = h >> (60 - 4 * i) & 15;
        id[i] = (char)(x < 10 ? '0' + x : 'a' + x - 10);
    }
    id[16] = 0;
    return 0;
}

/* a static whose name the patch says for later patches: its number changed, or it is new, not carried, and the name is
 * another's in the running code */
static int says_name(const struct sym *y) { return y->newkey || (y->fresh && y->outsym < 0); }

/* the info section, the relocated-field masks and the old hashes */
static int make_info(struct lb *b)
{
    ul names = 0, i, at, mn = 8, isize = b->v2 ? INFO2_SIZE : INFO_SIZE, vat, rat;
    long fi, o, om, nname, k0;
    u8 *d, *m;
    for (fi = 0; fi < b->nfuncs; fi++) {
        struct obj *f = &b->newo[b->funcs[fi] >> 32];
        struct sym *y = &f->sym[b->funcs[fi] & 0xFFFFFFFFl];
        struct obj *mo = &b->oldo[y->oo];
        struct sym *my = &mo->sym[y->os];
        struct sec *ms = &mo->sec[my->shndx];
        long r;
        names += s_len(y->key) + 1;
        mn += 4;
        for (r = rel_from(ms, my->value); r < ms->nrel && ms->rel[r].off < my->value + my->size; r++) mn += 4;
    }
    for (fi = 0; fi < b->nvals; fi++) names += s_len(b->newo[b->vals[fi] >> 32].sym[b->vals[fi] & 0xFFFFFFFFl].key) + 1;
    nname = 0;
    for (fi = 0; fi < b->nnew; fi++)
        for (o = 0; o < b->newo[fi].nsym; o++) {
            const struct sym *y = &b->newo[fi].sym[o];
            if (!says_name(y)) continue;
            nname++;
            names += s_len(y->newkey ? y->newkey : y->key) + 1;
        }
    vat = isize + (ul)b->nfuncs * FUNC_SIZE;
    rat = vat + (ul)(b->nvals + nname) * VAL_SIZE;
    at = rat + (ul)b->nruns * 8;
    d = (u8 *)lb_alloc(b, at + names + 8);
    m = (u8 *)lb_alloc(b, mn + 8);
    if (!d || !m) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    o = add_osec(b, -1, -1, ".dvlp", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, 8, at + names, d);
    om = add_osec(b, -1, -1, ".dvlp.relmask", SHT_PROGBITS, 0, 4, mn, m);
    if (o < 0 || om < 0) return -1;
    b->os[o].own = d;
    b->os[om].own = m;
    wr32(d, DVLP_MAGIC);
    wr16(d + 4, b->v2 ? 2 : 1);
    if (b->o->mod && b->nstart) wr16(d + 6, 1);          /* DVLP_F_START */
    put_str(d + 8, b->o->from_rel, 12);
    put_str(d + 20, b->o->to_rel, 12);
    put_str(d + 32, b->o->kabi, 24);
    wr32(d + 56, (ul)b->nfuncs);
    if (b->nfuncs && add_orel(b, o, 64, R_64, H_SEC, o, (long)isize)) return -1;
    if (b->v2) {
        wr32(d + 88, (ul)(b->nvals + nname));
        wr32(d + 92, (ul)b->nruns);
        if (b->nvals + nname && add_orel(b, o, 96, R_64, H_SEC, o, (long)vat)) return -1;
        if (b->nruns && add_orel(b, o, 104, R_64, H_SEC, o, (long)rat)) return -1;
        if (b->o->mod) {
            struct sha c;
            int k;
            put_str(d + 112, b->o->mod, 24);
            for (k = 1; k < b->newo[0].nsec; k++)
                if (s_eq(b->newo[0].sec[k].name, ".modinfo")) m_cpy(d + 32, b->newo[0].sec[k].data + 8, 24);
            for (k = 0; k < 2; k++) {
                const struct obj *f = k ? &b->newo[0] : &b->oldo[0];
                sha_init(&c);
                sha_add(&c, f->b, f->len);
                sha_end(&c, d + 136 + 32 * k);
            }
        } else if (b->o->new_elf) {
            struct obj n;
            u8 *z = (u8 *)&n;
            char id[17];
            for (i = 0; i < sizeof n; i++) z[i] = 0;
            if (obj_load(b, &n, b->o->new_elf, "kernel.elf", 1, 0)) return -1;
            if (!core_id(b, b->kel, id)) {
                put_str(d + 136, id, 32);
                if (!core_id(b, &n, id)) put_str(d + 168, id, 32);
            }
            if (b->failed) return -1;
        }
    }
    m[0] = 'D'; m[1] = 'V'; m[2] = 'R'; m[3] = 'M';
    wr32(m + 4, (ul)b->nfuncs);
    mn = 8;
    for (fi = 0; fi < b->nfuncs; fi++) {
        struct obj *f = &b->newo[b->funcs[fi] >> 32];
        struct sym *y = &f->sym[b->funcs[fi] & 0xFFFFFFFFl];
        struct obj *mo = &b->oldo[y->oo];
        struct sym *my = &mo->sym[y->os];
        struct sec *ms = &mo->sec[my->shndx];
        u8 *e = d + isize + (ul)fi * FUNC_SIZE, *tmp, hash[32];
        long r, k, cnt = 0;
        struct sha c;
        k = hm_find(&b->kkeys, y->key);
        if (k < 0 || b->kkeys.b[k] != 1) { refuse_key(b, "the from core has no single ", y->key); return -1; }
        if (b->kel->sym[b->kkeys.a[k]].size != my->size) {
            refuse_key(b, "the from objects do not match the from kernel.elf at ", y->key);
            b->failed = 2;
            return -1;
        }
        if (!b->o->mod) wr64(e + 8, b->kel->sym[b->kkeys.a[k]].value);
        wr32(e + 16, my->size);
        /* old_hash: the from function with its relocated fields zeroed */
        tmp = (u8 *)lb_alloc(b, my->size + 8);
        if (!tmp) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        m_cpy(tmp, ms->data + my->value, my->size);
        k = (long)mn;
        mn += 4;
        for (r = rel_from(ms, my->value); r < ms->nrel && ms->rel[r].off < my->value + my->size; r++) {
            ul off = ms->rel[r].off - my->value, w = (ul)fieldsz(ms->rel[r].type), j;
            for (j = 0; j < w && off + j < my->size; j++) tmp[off + j] = 0;
            wr32(m + mn, off | w << 24);
            mn += 4;
            cnt++;
        }
        wr32(m + k, (ul)cnt);
        sha_init(&c);
        sha_add(&c, tmp, my->size);
        sha_end(&c, hash);
        for (i = 0; i < 16; i++) e[20 + i] = hash[i];
        if (inuse_ok(f, mo, y->name)) { wr32(e + 36, 1); b->ninuse++; }                  /* DVLP_FN_INUSE */
        /* name and new body */
        m_cpy(d + at, (const u8 *)y->key, s_len(y->key) + 1);
        if (add_orel(b, o, (ul)(e - d), R_64, H_SEC, o, (long)at)) return -1;
        if (add_orel(b, o, (ul)(e - d) + 40, R_64, H_SEC, f->sec[y->shndx].out, (long)y->value)) return -1;
        at += s_len(y->key) + 1;
    }
    for (fi = 0; fi < b->nvals; fi++) {                  /* struct dvlp_val: at, with, size, 0, name */
        struct obj *f = &b->newo[b->vals[fi] >> 32];
        struct sym *y = &f->sym[b->vals[fi] & 0xFFFFFFFFl];
        ul e = vat + (ul)fi * VAL_SIZE;
        int hk = 0;
        long hi = 0;
        if (ext_ref(b, y->key, &hk, &hi)) return -1;
        if (add_orel(b, o, e, R_64, hk, hi, 0) || add_orel(b, o, e + 8, R_64, H_SEC, f->sec[y->shndx].out, (long)y->value)) return -1;
        wr32(d + e + 16, y->size);
        m_cpy(d + at, (const u8 *)y->key, s_len(y->key) + 1);
        if (add_orel(b, o, e + 24, R_64, H_SEC, o, (long)at)) return -1;
        at += s_len(y->key) + 1;
    }
    /* only a name (no contents): where the running code has it; 0: nowhere */
    for (fi = 0, k0 = b->nvals; fi < b->nnew; fi++) {
        long k;
        for (k = 0; k < b->newo[fi].nsym; k++) {
            const struct sym *y = &b->newo[fi].sym[k];
            const char *nm = y->newkey ? y->newkey : y->key;
            ul e = vat + (ul)k0 * VAL_SIZE;
            int hk = 0;
            long hi = 0;
            if (!says_name(y)) continue;
            if (y->newkey && (ext_ref(b, y->key, &hk, &hi) || add_orel(b, o, e, R_64, hk, hi, 0))) return -1;
            m_cpy(d + at, (const u8 *)nm, s_len(nm) + 1);
            if (add_orel(b, o, e + 24, R_64, H_SEC, o, (long)at)) return -1;
            at += s_len(nm) + 1;
            k0++;
        }
    }
    for (fi = 0; fi < b->nruns; fi++)
        if (add_orel(b, o, rat + (ul)fi * 8, R_64, H_SEC, b->newo[b->runs[fi] >> 32].sec[b->runs[fi] & 0xFFFFFFFFl].out, 0)) return -1;
    return 0;
}

static ul align_up(ul v, ul a) { return a > 1 ? (v + a - 1) / a * a : v; }

static long strtab_add(struct lb *b, struct sb *t, const char *s)
{
    long at = (long)t->n;
    sb_add(b, t, s);
    sb_add(b, t, "");
    if (t->p) { t->n++; }                       /* the NUL */
    return at;
}

static long handle_index(struct lb *b, int hk, long hi)
{
    if (hk == H_SEC) return 1 + hi;
    if (hk == H_LOC) return 1 + b->nos + hi;
    return 1 + b->nos + b->nloc + hi;
}

static int write_patch(struct lb *b, ul *bytes)
{
    struct sb shs, strs;
    long i, nrela = 0, nsh, symidx, stridx, shsidx, nsym;
    ul off, fsize, *shname, *shoff, *relname, *reloff, symoff, stroff, shsoff, shtoff;
    u8 *f;
    shs.p = 0; shs.n = 0; shs.cap = 0;
    strs.p = 0; strs.n = 0; strs.cap = 0;
    sb_add(b, &shs, "x"); shs.n = 1; shs.p[0] = 0;
    sb_add(b, &strs, "x"); strs.n = 1; strs.p[0] = 0;
    shname = (ul *)lb_alloc(b, (ul)b->nos * sizeof(ul) + 8);
    shoff = (ul *)lb_alloc(b, (ul)b->nos * sizeof(ul) + 8);
    relname = (ul *)lb_alloc(b, (ul)b->nos * sizeof(ul) + 8);
    reloff = (ul *)lb_alloc(b, (ul)b->nos * sizeof(ul) + 8);
    if (!shname || !shoff || !relname || !reloff) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    for (i = 0; i < b->nos; i++) {
        struct sb t;
        shname[i] = (ul)strtab_add(b, &shs, b->os[i].name);
        if (b->os[i].nrel) {
            t.p = 0; t.n = 0; t.cap = 0;
            sb_add(b, &t, ".rela");
            sb_add(b, &t, b->os[i].name);
            relname[i] = (ul)strtab_add(b, &shs, t.p);
            nrela++;
        }
    }
    symidx = 1 + b->nos + nrela;
    stridx = symidx + 1;
    shsidx = stridx + 1;
    nsh = shsidx + 1;
    {
        ul a = (ul)strtab_add(b, &shs, ".symtab"), c = (ul)strtab_add(b, &shs, ".strtab"), e = (ul)strtab_add(b, &shs, ".shstrtab");
        nsym = 1 + b->nos + b->nloc + b->nglob;
        /* layout */
        off = 64;
        for (i = 0; i < b->nos; i++) {
            off = align_up(off, b->os[i].align);
            shoff[i] = off;
            if (b->os[i].type != SHT_NOBITS) off += b->os[i].size;
        }
        for (i = 0; i < b->nos; i++) {
            if (!b->os[i].nrel) continue;
            off = align_up(off, 8);
            reloff[i] = off;
            off += (ul)b->os[i].nrel * 24;
        }
        for (i = 0; i < b->nloc; i++) b->loc[i].value = (ul)strtab_add(b, &strs, b->loc[i].name) << 32 | (b->loc[i].value & 0xFFFFFFFFul);
        for (i = 0; i < b->nglob; i++) b->glob[i].value = (ul)strtab_add(b, &strs, b->glob[i].name) << 32 | (b->glob[i].value & 0xFFFFFFFFul);
        off = align_up(off, 8);
        symoff = off;
        off += (ul)nsym * 24;
        stroff = off;
        off += strs.n;
        shsoff = off;
        off += shs.n;
        off = align_up(off, 8);
        shtoff = off;
        fsize = off + (ul)nsh * 64;
        f = (u8 *)lb_alloc(b, fsize + 8);
        if (!f) { fail3(b, 2, "out of memory", 0, 0); return -1; }
        /* ELF header */
        f[0] = 0x7F; f[1] = 'E'; f[2] = 'L'; f[3] = 'F'; f[4] = 2; f[5] = 1; f[6] = 1;
        wr16(f + 16, 1); wr16(f + 18, 62); wr32(f + 20, 1);
        wr64(f + 40, shtoff);
        wr16(f + 52, 64); wr16(f + 58, 64); wr16(f + 60, (ul)nsh); wr16(f + 62, (ul)shsidx);
        /* contents */
        for (i = 0; i < b->nos; i++)
            if (b->os[i].type != SHT_NOBITS && b->os[i].size) m_cpy(f + shoff[i], b->os[i].data, b->os[i].size);
        for (i = 0; i < b->nos; i++) {
            long k;
            for (k = 0; k < b->os[i].nrel; k++) {
                const struct orel *r = &b->os[i].rel[k];
                u8 *p = f + reloff[i] + (ul)k * 24;
                wr64(p, r->off);
                wr64(p + 8, (ul)handle_index(b, r->hk, r->hi) << 32 | r->type);
                wr64(p + 16, (ul)r->addend);
            }
        }
        /* symbols: null, a section symbol per section, the locals, the globals */
        for (i = 0; i < b->nos; i++) {
            u8 *p = f + symoff + (ul)(1 + i) * 24;
            p[4] = STT_SECTION;
            wr16(p + 6, (ul)(1 + i));
        }
        for (i = 0; i < b->nloc + b->nglob; i++) {
            const struct osym *y = i < b->nloc ? &b->loc[i] : &b->glob[i - b->nloc];
            u8 *p = f + symoff + (ul)(1 + b->nos + i) * 24;
            wr32(p, y->value >> 32);
            p[4] = (u8)(y->bind << 4 | y->type);
            wr16(p + 6, y->sec >= 0 ? (ul)(1 + y->sec) : 0);
            wr64(p + 8, y->value & 0xFFFFFFFFul);
            wr64(p + 16, y->size);
        }
        m_cpy(f + stroff, (const u8 *)strs.p, strs.n);
        m_cpy(f + shsoff, (const u8 *)shs.p, shs.n);
        /* section headers */
        {
            long k = 1;
            u8 *h;
            for (i = 0; i < b->nos; i++, k++) {
                h = f + shtoff + (ul)k * 64;
                wr32(h, shname[i]); wr32(h + 4, b->os[i].type); wr64(h + 8, b->os[i].flags);
                wr64(h + 24, shoff[i]); wr64(h + 32, b->os[i].size); wr64(h + 48, b->os[i].align);
                if (b->os[i].flags & SHF_MERGE) wr64(h + 56, b->newo && b->os[i].f >= 0 ? b->newo[b->os[i].f].sec[b->os[i].si].entsize : 1);
            }
            for (i = 0; i < b->nos; i++) {
                if (!b->os[i].nrel) continue;
                h = f + shtoff + (ul)k * 64;
                wr32(h, relname[i]); wr32(h + 4, SHT_RELA); wr64(h + 8, SHF_INFO_LINK);
                wr64(h + 24, reloff[i]); wr64(h + 32, (ul)b->os[i].nrel * 24);
                wr32(h + 40, (ul)symidx); wr32(h + 44, (ul)(1 + i)); wr64(h + 48, 8); wr64(h + 56, 24);
                k++;
            }
            h = f + shtoff + (ul)symidx * 64;
            wr32(h, a); wr32(h + 4, SHT_SYMTAB); wr64(h + 24, symoff); wr64(h + 32, (ul)nsym * 24);
            wr32(h + 40, (ul)stridx); wr32(h + 44, (ul)(1 + b->nos + b->nloc)); wr64(h + 48, 8); wr64(h + 56, 24);
            h = f + shtoff + (ul)stridx * 64;
            wr32(h, c); wr32(h + 4, SHT_STRTAB); wr64(h + 24, stroff); wr64(h + 32, strs.n); wr64(h + 48, 1);
            h = f + shtoff + (ul)shsidx * 64;
            wr32(h, e); wr32(h + 4, SHT_STRTAB); wr64(h + 24, shsoff); wr64(h + 32, shs.n); wr64(h + 48, 1);
        }
    }
    if (b->h->write_file(b->h->ctx, b->o->out, (const char *)f, fsize) < 0) {
        fail3(b, 2, "cannot write ", b->o->out, 0);
        return -1;
    }
    *bytes = fsize;
    return 0;
}

/* ------------------------------------------------------------------ the whole run */
static int load_all(struct lb *b)
{
    const struct dvp_opts *o = b->o;
    long i, j, nk = 0, n = o->mod ? 1 : o->nobjs;
    b->oldo = (struct obj *)lb_alloc(b, (ul)n * sizeof(struct obj) + 8);
    b->newo = (struct obj *)lb_alloc(b, (ul)n * sizeof(struct obj) + 8);
    b->kel = (struct obj *)lb_alloc(b, sizeof(struct obj));
    if (!b->oldo || !b->newo || !b->kel) { fail3(b, 2, "out of memory", 0, 0); return -1; }
    b->nold = b->nnew = n;
    if (o->mod) {                                   /* an add-on: its two files; the running one is linked from the old */
        const char *nm = base_name(o->new_elf);
        if (obj_load(b, &b->newo[0], o->new_elf, nm, 0, 0) || obj_load(b, &b->oldo[0], o->old_elf, nm, 0, 0)) return -1;
        b->newo[0].old = 0;
        b->kel = &b->oldo[0];
        nk = b->newo[0].nsym + b->oldo[0].nsym;
    }
    for (i = 0; !o->mod && i < n; i++) {
        int rc;
        if (obj_load(b, &b->newo[i], join_path(b, o->new_dir, o->objs[i]), o->objs[i], 0, 0)) return -1;
        rc = obj_load(b, &b->oldo[i], join_path(b, o->old_dir, o->objs[i]), o->objs[i], 0, 1);
        if (rc < 0) return -1;
        b->newo[i].old = rc ? -1 : i;
        nk += b->newo[i].nsym + (rc ? 0 : b->oldo[i].nsym);
    }
    if (!o->mod && obj_load(b, b->kel, o->old_elf, "kernel.elf", 1, 0)) return -1;
    if (hm_init(b, &b->oldkeys, nk) || hm_init(b, &b->newglob, nk) || hm_init(b, &b->kkeys, b->kel->nsym) ||
        hm_init(b, &b->ext, 256))
        return -1;
    for (i = 0; i < n; i++) {
        struct obj *f = &b->oldo[i];
        if (!f->b) continue;
        for (j = 0; j < f->nsym; j++) {
            const struct sym *y = &f->sym[j];
            long m;
            if (!defined(f, y)) continue;
            m = hm_find(&b->oldkeys, y->key);
            if (m >= 0) b->oldkeys.a[m] = -2;            /* twice: ambiguous */
            else if (hm_add(b, &b->oldkeys, y->key, i, j) < 0) return -1;
        }
    }
    for (i = 0; i < n; i++) {
        struct obj *f = &b->newo[i];
        for (j = 0; j < f->nsym; j++) {
            const struct sym *y = &f->sym[j];
            if (!defined(f, y) || y->bind == STB_LOCAL) continue;
            if (hm_find(&b->newglob, y->name) < 0 && hm_add(b, &b->newglob, y->name, i, j) < 0) return -1;
        }
    }
    for (j = 0; j < b->kel->nsym; j++) {
        const struct sym *y = &b->kel->sym[j];
        long m;
        if (!y->name[0] || y->type > STT_FUNC || y->shndx == SHN_UNDEF || y->shndx >= SHN_LORESERVE || is_label(y) ||
            y->shndx >= (u32)b->kel->nsec || !(b->kel->sec[y->shndx].flags & SHF_ALLOC))
            continue;
        m = hm_find(&b->kkeys, y->key);
        if (m >= 0) b->kkeys.b[m]++;
        else if (hm_add(b, &b->kkeys, y->key, j, 1) < 0) return -1;
    }
    b->v2 = o->mod || hm_find(&b->kkeys, "livepatch_core") >= 0;       /* the patcher is an add-on there: it takes version 2 */
    return 0;
}

int dvp_build(const struct dvp_host *h, const struct dvp_opts *o, char *why, unsigned long cap)
{
    struct lb B, *b = &B;
    long i, j;
    ul bytes = 0;
    int rc;
    struct sb note;
    char *zb = (char *)&B;
    note.p = 0; note.n = 0; note.cap = 0;
    for (i = 0; i < (long)sizeof B; i++) zb[i] = 0;
    b->h = h;
    b->o = o;
    b->why = why;
    b->wcap = cap;
    if (cap) why[0] = 0;
    if (!o->old_elf || !o->out || !o->from_rel || !o->to_rel || (o->mod ? !o->new_elf : !o->nobjs || !o->objs)) {
        fail3(b, 2, "dvpatch: missing inputs", 0, 0);
        return DVP_ERROR;
    }
    if (load_all(b)) goto done;
    for (i = 0; i < b->nnew && !b->failed; i++) compare_obj(b, i);
    if (b->failed) goto done;
    /* the changed functions, in link order */
    b->funcs = (long *)lb_alloc(b, (DVP_MAX_FUNCS + 1) * sizeof(long));
    if (!b->funcs) { fail3(b, 2, "out of memory", 0, 0); goto done; }
    for (i = 0; i < b->nnew; i++) {
        struct obj *f = &b->newo[i];
        for (j = 0; j < f->nsym; j++) {
            struct sym *y = &f->sym[j];
            if (!defined(f, y) || y->type != STT_FUNC || y->state != ST_CHANGED) continue;
            if (b->nfuncs == DVP_MAX_FUNCS) { fail3(b, 1, "more than 512 functions changed", 0, 0); goto done; }
            y->fidx = b->nfuncs;
            b->funcs[b->nfuncs++] = i << 32 | j;
            if (o->verbose) {
                struct sb s;
                s.p = 0; s.n = 0; s.cap = 0;
                sb_add(b, &s, "dvpatch: changed ");
                sb_add(b, &s, y->key);
                if (s.p) say(b, s.p);
            }
        }
    }
    if (!b->nfuncs && !b->nvals && !b->nruns && !b->nname) {
        fail3(b, 1, o->mod ? "the add-on did not change" : "the core did not change", 0, 0);
        rc = DVP_SAME;
        goto out;
    }
    if (b->nvals > DVP_MAX_FUNCS) { fail3(b, 1, "more than 512 constants changed", 0, 0); goto done; }
    if (start_only(b, &note)) goto done;
    for (i = 0; i < b->nfuncs + b->nvals; i++) {
        long x = i < b->nfuncs ? b->funcs[i] : b->vals[i - b->nfuncs];
        if (carry(b, x >> 32, (long)b->newo[x >> 32].sym[x & 0xFFFFFFFFl].shndx) < 0) goto done;
    }
    for (i = 0; i < b->nruns; i++) if (carry(b, b->runs[i] >> 32, b->runs[i] & 0xFFFFFFFFl) < 0) goto done;
    while (b->nwork && !b->failed) {
        long ob = b->work[--b->nwork], k;
        struct obj *f = &b->newo[b->os[ob].f];
        struct sec *s = &f->sec[b->os[ob].si];
        for (k = 0; k < s->nrel && !b->failed; k++) {
            int hk = 0;
            long hi = 0, add = 0;
            if (!fieldsz(s->rel[k].type)) { fail3(b, 2, "an unsupported relocation type in ", f->name, 0); break; }
            if (resolve(b, b->os[ob].f, &s->rel[k], &hk, &hi, &add)) break;
            if (add_orel(b, ob, s->rel[k].off, s->rel[k].type, hk, hi, add)) break;
        }
    }
    if (b->failed || make_info(b) || write_patch(b, &bytes)) goto done;
    {
        struct sb s;
        s.p = 0; s.n = 0; s.cap = 0;
        sb_add(b, &s, "dvpatch: ");
        if (o->mod) { sb_add(b, &s, o->mod); sb_add(b, &s, " "); }
        sb_add(b, &s, o->from_rel);
        sb_add(b, &s, " -> ");
        sb_add(b, &s, o->to_rel);
        sb_add(b, &s, ": ");
        sb_num(b, &s, b->nfuncs);
        sb_add(b, &s, b->nfuncs == 1 ? " function changed" : " functions changed");
        for (i = 0; i < b->nfuncs && i < 8; i++) {
            struct obj *f = &b->newo[b->funcs[i] >> 32];
            sb_add(b, &s, i ? ", " : " (");
            sb_add(b, &s, f->sym[b->funcs[i] & 0xFFFFFFFFl].key);
        }
        sb_add(b, &s, b->nfuncs > 8 ? ", ...)" : b->nfuncs ? ")" : "");
        sb_add(b, &s, ", ");
        sb_num(b, &s, b->cnew);
        sb_add(b, &s, " new, ");
        sb_num(b, &s, b->cnewdata);
        sb_add(b, &s, " new variables, ");
        sb_num(b, &s, b->crocopy);
        sb_add(b, &s, " changed constants");
        for (i = 0; i < 5; i++) {
            long v = i == 0 ? b->nconst : i == 1 ? b->nvals - b->nconst : i == 2 ? b->nruns : i == 3 ? b->cimp : b->nname;
            if (!v) continue;
            sb_add(b, &s, ", ");
            sb_num(b, &s, v);
            sb_add(b, &s, i == 0 ? " constants written in place" : i == 1 ? " new initial values" : i == 2 ? " DV_ATPATCH" : i == 3 ? " more core functions used" :
                          " function-local statics with another number");
        }
        if (b->ninuse) { sb_add(b, &s, ", "); sb_num(b, &s, b->ninuse); sb_add(b, &s, " that may stay in use for a while"); }
        sb_add(b, &s, "; ");
        sb_num(b, &s, (long)bytes);
        sb_add(b, &s, " bytes");
        if (s.p) say(b, s.p);
        if (note.p) {
            s.p = 0; s.n = 0; s.cap = 0;
            sb_add(b, &s, "dvpatch: only runs at the start, so its change counts from the next one: ");
            sb_add(b, &s, note.p);
            if (s.p) say(b, s.p);
            for (i = 0; note.p[i] && (ul)i + 1 < cap; i++) why[i] = note.p[i];
            if (cap) why[i] = 0;
        }
    }
    rc = DVP_OK;
    goto out;
done:
    rc = b->failed == 1 ? DVP_NONE : DVP_ERROR;
out:
    lb_free_all(b);
    return rc;
}

int dvp_core_id(const struct dvp_host *h, const char *elf, char *id, char *why, unsigned long cap)
{
    struct lb B, *b = &B;
    struct obj f;
    ul i;
    int rc;
    char *zb = (char *)&B, *zf = (char *)&f;
    for (i = 0; i < sizeof B; i++) zb[i] = 0;
    for (i = 0; i < sizeof f; i++) zf[i] = 0;
    b->h = h;
    b->why = why;
    b->wcap = cap;
    if (cap) why[0] = 0;
    rc = obj_load(b, &f, elf, "kernel.elf", 1, 0) || core_id(b, &f, id) ? -1 : 0;
    if (rc) fail3(b, 2, "no core in ", elf, 0);
    lb_free_all(b);
    return rc;
}
