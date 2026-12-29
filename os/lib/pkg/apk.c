/* apk.c -- Alpine's packages as DeviOS's catalog of programs (docs/packages-alpine.md; formats in apk_fmt.c).
 *
 *   keys         /etc/apk/keys/*.rsa.pub (package data-apk-keys: Alpine's x86_64 keys)
 *   repositories /etc/apk/repositories: one URL per line, ".../<repo>"; default: the update feed's host,
 *                /alpine/<the release that DeviOS's own Alpine libraries are from>/main and community (the PC passes the
 *                files through), and latest-stable when that is not there
 *   the catalog  A_ROOT/<repo>.tar.gz: each APKINDEX as fetched, checked against the keys when fetched and when loaded
 *                (never replaced by an older one); in memory, the records and a table of names and provides
 *   installed    A_INST/<name>: apk's own installed-database record (P V ... D p i r, then F: folders, R: files with
 *                Z: Q1 SHA-1), plus X: for each path DeviOS owns, which the package skipped.  "<name>@<version>": old
 *                libraries that stayed for a program that still needs them (apk_put.c)
 *   world        /etc/apk/world: what the owner asked for; the rest are dependencies and go when nothing needs them
 *   provided     /etc/apk/devios-provides (or the list below): names that DeviOS's own packages provide; never fetched
 *
 * One operation (apk_op, and the command): which versions fit together (below, "which packages"), then apk_put.c
 * fetches and checks all of it and puts it in place as a whole, or not at all.
 *
 * Markers: "apk: index <repo> <version> <n> packages key <key>", "apk: add <name> <version>", "apk: upgrade <name>
 * <old> -> <new>", "apk: del <name> <version>", "apk: kept DeviOS's <path> (<name> <version> skips it)",
 * "apk: script <name> <script> not run", "apk: FAILED <reason>". */
#include "apk_int.h"
#include "r3apps.h"
#include "update_int.h"
#include "pkg.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "proc.h"
#include "browser.h"
#include "net.h"
#include "dvsys.h"
#include "sw_ring3.h"          /* dv-software, the updater in ring 3 */
#include "sw.h"
#include "sw_progs.h"
#include "sw_upd.h"

#define A_KEYS     "/etc/apk/keys"
#define A_REPOFILE "/etc/apk/repositories"
#define A_PROV     "/etc/apk/devios-provides"
#define A_LOOKED   A_ROOT "/looked"               /* when the catalog here was last the server's newest */
#define A_BASE     A_ROOT "/base"                 /* DeviOS's own files as the programs here go with them (apk_rebase) */
#define A_RUN      "/tmp/.dv-programs"
#define A_IDX_MAX  (16u << 20)                    /* an APKINDEX.tar.gz */
#define A_TXT_MAX  (64u << 20)                    /* its text */
#define A_KEYS_MAX 16
#define NR_readlink 89

/* DeviOS's own packages provide these (lead, bash and git too; python3 is not here: Alpine's 3.14 installs
 * beside DeviOS's; libc-dev: musl-dev for cc, dev-gnu's copy in gcc's own folder for gcc) */
static const char *const builtin_prov[] = {
    "busybox", "busybox-binsh", "busybox-openrc", "busybox-mdev-openrc", "busybox-suid", "/bin/sh", "cmd:sh",
    "alpine-baselayout", "alpine-baselayout-data", "alpine-release", "alpine-keys", "apk-tools",
    "ca-certificates", "ca-certificates-bundle", "openrc", "ifupdown-ng", "musl-dev", "libc-dev",
    "bash", "cmd:bash", "/bin/bash", "git", "cmd:git",
};

/* ================================================================ state */
struct pent {                                     /* a name or a provide, -> the record */
    const char *tok;
    uint32_t tlen;
    int32_t pkg, next;
};
struct names { struct pent *e; int n, cap, bits; int32_t *head; };
static struct {
    int loaded;
    int nrepo;
    char rname[A_NREPO][16];                      /* "main" */
    char rurl[A_NREPO][200];                      /* from A_REPOFILE, "" the default */
    char rdesc[A_NREPO][48];                      /* "v3.25.0-137-gb7617e4f993" */
    char rkey[A_NREPO][96];
    uint8_t *btar[A_NREPO];                       /* the inflated index (records point into it) */
    struct apk_pkg *pk;
    int n;
    int32_t *best;                                /* for each record: the newest of the same name */
    struct names nm;
    uint32_t stamp;                               /* disk_stamp() when it was loaded */
} cat;
static struct apk_key *keys;
static int nkeys;
static struct apk_key *tkeys;                     /* the boot test's keys: this boot only, never written */
static int ntkeys;
static char *prov_text;                           /* /etc/apk/devios-provides, NUL-separated */
static size_t prov_len;
static volatile int a_lock;
static int a_out = -1;                            /* the command's fd, -1 none */
static int a_klog;                                /* the boot test: every line to the log too */
static char a_line[200], a_words[240], a_err[200];     /* the last line; the window's sentence; the last "apk: ..." line */
static uint64_t a_unasked;                        /* apk_rebase: not more than this is fetched, only what is needed, and nothing goes */
static int a_holes;                               /* rs.holes of the last operation */
static int a_registered;

void (*apk_on_progress)(int phase, uint64_t done, uint64_t total, const char *name);
int  (*apk_on_cancel)(void);

static void lock(void) { while (__atomic_exchange_n(&a_lock, 1, __ATOMIC_ACQUIRE)) task_sleep_ms(10); }
static void unlock(void) { __atomic_store_n(&a_lock, 0, __ATOMIC_RELEASE); }

void apk_say(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(a_line, sizeof a_line, fmt, ap);
    __builtin_va_end(ap);
    if (!strncmp(a_line, "apk: ", 5)) strlcpy(a_err, a_line + 5, sizeof a_err);
    if (a_out >= 0) p_dprintf(a_out, "%s\n", a_line);
    if (a_klog) klog(KLOG_INFO, "apk-test| %s", a_line);
}

void apk_words(const char *fmt, ...)
{
    __builtin_va_list ap;
    if (a_words[0]) return;                       /* the first one knows best what went wrong */
    __builtin_va_start(ap, fmt);
    kvsnprintf(a_words, sizeof a_words, fmt, ap);
    __builtin_va_end(ap);
}

int  apk_cancelled(void) { return apk_on_cancel && apk_on_cancel(); }
void apk_progress(int phase, uint64_t done, uint64_t total, const char *name)
{
    static const char *const ph[] = { "looks", "fetches", "unpacks", "puts in place" };
    static int was = -1;
    if (phase != was) { was = phase; if (phase > APK_PH_LOOK) klog(KLOG_INFO, "apk: %s", ph[phase]); }
    if (apk_on_progress) apk_on_progress(phase, done, total, name);
}

static int slen_eq(const char *a, size_t an, const char *b) { return strlen(b) == an && !memcmp(a, b, an); }

static uint32_t fnv(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    while (n--) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

/* a small file of ours, always whole: a new one, then its name */
static int write_file(const char *path, const char *d, size_t n)
{
    char t[VFS_PATH_MAX];
    ksnprintf(t, sizeof t, "%s.%d.tmp", path, dv_getpid());
    int rc = vfs_write_all(t, d, n);
    if (!rc) rc = vfs_rename(t, path);
    if (rc) vfs_unlink(t);
    return rc;
}

/* ================================================================ provided */
static void prov_load(void)
{
    void *d;
    size_t n;
    kmfree(prov_text);
    prov_text = 0;
    prov_len = 0;
    if (vfs_read_all(A_PROV, &d, &n, 65536)) return;
    char *s = d;
    for (size_t i = 0; i < n; i++)                /* "# comments", one name per word */
        if (s[i] == '#') { while (i < n && s[i] != '\n') s[i++] = 0; if (i < n) s[i] = 0; }
        else if (s[i] == '\n' || s[i] == ' ' || s[i] == '\t' || s[i] == '\r') s[i] = 0;
    prov_text = s;
    prov_len = n;
}

static int prov_has(const char *name, size_t nlen)
{
    if (prov_text) {
        for (size_t i = 0; i < prov_len; ) {
            size_t l = strnlen(prov_text + i, prov_len - i);
            if (l == nlen && !memcmp(prov_text + i, name, nlen)) return 1;
            i += l + 1;
        }
        return 0;
    }
    for (size_t i = 0; i < KARRAY_SIZE(builtin_prov); i++) if (slen_eq(name, nlen, builtin_prov[i])) return 1;
    return 0;
}

/* ================================================================ keys */
static int keys_load(void)
{
    char *nms = 0;
    int cnt = upd_dir_names(A_KEYS, &nms), off = 0;
    nkeys = 0;
    if (!keys) keys = kmalloc(A_KEYS_MAX * sizeof *keys);
    if (!keys) { kmfree(nms); return -ENOMEM; }
    for (int i = 0; i < cnt && nkeys < A_KEYS_MAX; i++) {
        char p[256];
        const char *nm = nms + off;
        void *d;
        size_t n, l = strlen(nm);
        off += (int)l + 1;
        if (l < 5 || strcmp(nm + l - 4, ".pub")) continue;
        ksnprintf(p, sizeof p, "%s/%s", A_KEYS, nm);
        if (vfs_read_all(p, &d, &n, 8192)) continue;
        if (!apk_key_parse(&keys[nkeys], nm, d, n)) nkeys++;
        else klog(KLOG_WARN, "apk: %s is not an RSA public key", p);
        kmfree(d);
    }
    kmfree(nms);
    for (int i = 0; i < ntkeys && nkeys < A_KEYS_MAX; i++) keys[nkeys++] = tkeys[i];
    if (nkeys <= 0) {
        say("apk: no keys in " A_KEYS " (package data-apk-keys)");
        words("The keys that the catalog is checked with are missing, so nothing from it can be trusted. Check DeviOS's files under Updates.");
    }
    return nkeys;
}

/* ================================================================ repositories */
/* the feed's host: "http://192.168.1.10:8010/updates/" -> "http://192.168.1.10:8010" */
static int feed_host(char *out, size_t cap)
{
    struct uctx *c = upd_ctx_new(-1);
    int rc;
    if (!c) return -ENOMEM;
    rc = upd_feed_url(c);
    if (!rc) {
        const char *s = strstr(c->url, "://");
        const char *e = s ? strchr(s + 3, '/') : 0;
        size_t l = e ? (size_t)(e - c->url) : strlen(c->url);
        if (l >= cap) l = cap - 1;
        memcpy(out, c->url, l);
        out[l] = 0;
    } else strlcpy(out, c->why, cap);
    upd_ctx_free(c);
    return rc;
}

/* "v3.25": the Alpine release that DeviOS's own Alpine libraries are from (alpine-base says it).  A program of another
 * release would be built for other libraries than the ones here; "" when DeviOS has none */
static const char *release(void)
{
    static char rel[12];
    struct pkg_info *v = 0;
    int n = rel[0] ? 0 : pkg_list_snapshot(&v);
    for (int i = 0; i < n; i++) {
        const char *s = !strcmp(v[i].name, "alpine-base") ? strstr(v[i].summary, " v") : 0;
        size_t l = 0;
        while (s && ((s[2 + l] >= '0' && s[2 + l] <= '9') || s[2 + l] == '.')) l++;
        if (l < 3 || l + 2 > sizeof rel) continue;
        memcpy(rel, s + 1, l + 1);
        rel[l + 1] = 0;
    }
    kmfree(v);
    return rel;
}

static void repos_load(void)
{
    void *d;
    size_t n;
    cat.nrepo = 0;
    if (!vfs_read_all(A_REPOFILE, &d, &n, 8192)) {
        char *s = d, *end = s + n;
        while (s < end && cat.nrepo < A_NREPO) {
            char *nl = s;
            while (nl < end && *nl != '\n') nl++;
            *nl = 0;
            while (*s == ' ' || *s == '\t') s++;
            size_t l = strlen(s);
            while (l && (s[l - 1] == ' ' || s[l - 1] == '\r' || s[l - 1] == '/')) s[--l] = 0;
            if (l && *s != '#' && l < sizeof cat.rurl[0]) {
                const char *b = strrchr(s, '/');
                strlcpy(cat.rurl[cat.nrepo], s, sizeof cat.rurl[0]);
                strlcpy(cat.rname[cat.nrepo], b ? b + 1 : s, sizeof cat.rname[0]);
                cat.nrepo++;
            }
            s = nl + 1;
        }
        kmfree(d);
        if (cat.nrepo) return;
    }
    strlcpy(cat.rname[0], "main", sizeof cat.rname[0]);
    strlcpy(cat.rname[1], "community", sizeof cat.rname[1]);
    cat.rurl[0][0] = cat.rurl[1][0] = 0;          /* from the feed's host when fetching */
    cat.nrepo = 2;
}

const char *apk_repo_name(int r) { return r >= 0 && r < cat.nrepo ? cat.rname[r] : "not in the catalog any more"; }

int apk_repo_url(int r, int k, char *out, size_t cap)
{
    if (r < 0 || r >= cat.nrepo) return -ENOENT;
    if (cat.rurl[r][0]) { if (k) return -ENOENT; strlcpy(out, cat.rurl[r], cap); return 0; }
    const char *rel = release();
    if (k > (rel[0] ? 1 : 0)) return -ENOENT;
    char host[200];
    int rc = feed_host(host, sizeof host);
    if (rc) { say("apk: %s", host); return rc; }
    ksnprintf(out, cap, "%s/alpine/%s/%s", host, rel[0] && !k ? rel : "latest-stable", cat.rname[r]);
    return 0;
}

int apk_fetch(const char *url, size_t max, uint8_t **body, size_t *len)
{
    struct br_fetch_opts o;
    struct br_resp *r = kzalloc(sizeof *r);
    int e;
    if (!r) return -ENOMEM;
    memset(&o, 0, sizeof o);
    o.flags = BR_FETCH_RAWBODY | BR_FETCH_NOREDIR;
    o.max_body = max;
    e = br_fetch(url, &o, r);
    if (e) { say("apk: can't fetch %s (%s)", url, r->reason[0] ? r->reason : br_strerror(e)); e = -EHOSTUNREACH; }
    else if (r->status != 200) {
        say("apk: the server answered %d for %s", r->status, url);
        e = r->status == 404 ? -ENOENT : -EPROTO;
    } else {
        *body = r->body;
        *len = r->len;
        r->body = 0;
        if (!*body) e = -ENOMEM;
    }
    br_resp_free(r);
    kmfree(r);
    return e;
}

/* ================================================================ names and provides */
static void nm_free(struct names *t)
{
    kmfree(t->e);
    kmfree(t->head);
    memset(t, 0, sizeof *t);
}

static int nm_init(struct names *t, int bits)
{
    memset(t, 0, sizeof *t);
    t->bits = bits;
    t->head = kmalloc(sizeof(int32_t) << bits);
    if (!t->head) return -ENOMEM;
    memset(t->head, 0xff, sizeof(int32_t) << bits);
    return 0;
}

static int nm_add(struct names *t, const char *tok, size_t tlen, int pkg)
{
    if (t->n == t->cap) {
        int nc = t->cap ? t->cap * 2 : 4096;
        struct pent *nv = krealloc(t->e, (size_t)nc * sizeof *nv);
        if (!nv) return -ENOMEM;
        t->e = nv;
        t->cap = nc;
    }
    uint32_t h = fnv(tok, tlen) & ((1u << t->bits) - 1);
    t->e[t->n] = (struct pent){ tok, (uint32_t)tlen, pkg, t->head[h] };
    t->head[h] = t->n++;
    return 0;
}

static int nm_add_pkg(struct names *t, const struct apk_pkg *p, int pkg)
{
    const char *s = p->prov, *end = s + strlen(s);
    struct apk_dep d;
    if (nm_add(t, p->name, strlen(p->name), pkg)) return -ENOMEM;
    while (apk_dep_next(&s, end, &d) == 1) if (nm_add(t, d.name, d.nlen, pkg)) return -ENOMEM;
    return 0;
}

/* the first entry of that name (i < 0), or the next one after i; -1: no more */
static int nm_next(const struct names *t, int i, const char *tok, size_t l)
{
    if (!t->head) return -1;
    i = i < 0 ? t->head[fnv(tok, l) & ((1u << t->bits) - 1)] : t->e[i].next;
    while (i >= 0 && (t->e[i].tlen != l || memcmp(t->e[i].tok, tok, l))) i = t->e[i].next;
    return i;
}

/* 1: a is newer than b, 0: the same version, -1: older, or no version that can be compared (then nothing moves) */
static int newer(const struct apk_pkg *a, const struct apk_pkg *b)
{
    if (!strcmp(a->ver, b->ver)) return 0;
    int c = apk_vercmp(a->ver, strlen(a->ver), b->ver, strlen(b->ver));
    return c == 1 ? 1 : c == 0 ? 0 : -1;
}

/* the newest catalog record named exactly name, or -1 */
static int cat_find(const char *name, size_t nlen)
{
    for (int i = nm_next(&cat.nm, -1, name, nlen); i >= 0; i = nm_next(&cat.nm, i, name, nlen))
        if (slen_eq(name, nlen, cat.pk[cat.nm.e[i].pkg].name)) return cat.best ? cat.best[cat.nm.e[i].pkg] : cat.nm.e[i].pkg;
    return -1;
}

/* ================================================================ the catalog */
static void cat_free(void)
{
    for (int r = 0; r < A_NREPO; r++) { kmfree(cat.btar[r]); cat.btar[r] = 0; cat.rdesc[r][0] = cat.rkey[r][0] = 0; }
    kmfree(cat.pk);
    kmfree(cat.best);
    nm_free(&cat.nm);
    cat.pk = 0;
    cat.best = 0;
    cat.n = 0;
    cat.loaded = 0;
}

/* an APKINDEX.tar.gz that one of the keys signed.  s: apk_signed_free it when 0 comes back */
struct index { struct apk_signed s; char desc[48], *text; size_t tlen; int64_t made; const char *key; };
static int index_open(const char *repo, const uint8_t *f, size_t n, struct index *x)
{
    struct apk_tar t;
    struct apk_tent *e = kmalloc(sizeof *e);
    char why[160];
    int si, rc;
    memset(x, 0, sizeof *x);
    if (!e) return -ENOMEM;
    if ((rc = apk_split(f, n, A_TXT_MAX, &x->s, why, sizeof why))) { say("apk: index %s: %s", repo, why); kmfree(e); return rc; }
    if ((si = apk_signed_check(&x->s, keys, nkeys, why, sizeof why)) < 0) {
        say("apk: index %s refused: %s", repo, why);
        words("The catalog that the server sent is not signed by the ones who make it, so it was not used.");
        apk_signed_free(&x->s);
        kmfree(e);
        return -EBADMSG;
    }
    x->key = x->s.sigs[si].key;
    t.p = x->s.btar; t.n = x->s.btar_len; t.off = 0; t.hdr_only = 0;
    while (apk_tar_next(&t, e) == 1) {
        if (!strcmp(e->name, "DESCRIPTION")) {
            size_t l = e->size < sizeof x->desc - 1 ? (size_t)e->size : sizeof x->desc - 1;
            memcpy(x->desc, e->data, l);
            x->desc[l] = 0;
            char *nl = strchr(x->desc, '\n');
            if (nl) *nl = 0;
        } else if (!strcmp(e->name, "APKINDEX")) {
            x->text = (char *)(uintptr_t)e->data;
            x->tlen = (size_t)e->size;
            x->made = (int64_t)e->mtime;
        }
    }
    kmfree(e);
    if (x->text) return 0;
    say("apk: index %s: no APKINDEX inside", repo);
    apk_signed_free(&x->s);
    return -EINVAL;
}

/* "v3.25.1-109-gabcdef" as a number that grows; 0: it is not named like that */
static uint64_t desc_key(const char *s)
{
    uint64_t v[4] = { 0, 0, 0, 0 };
    int i = 0;
    if (*s++ != 'v') return 0;
    while (i < 4 && *s >= '0' && *s <= '9') {
        while (*s >= '0' && *s <= '9') v[i] = v[i] * 10 + (uint64_t)(*s++ - '0');
        i++;
        if (*s != '.' && *s != '-') break;
        s++;
    }
    return i < 2 ? 0 : (v[0] & 0xfff) << 48 | (v[1] & 0xfff) << 36 | (v[2] & 0xfff) << 24 | (v[3] & 0xffffff);
}

/* a server may lag behind another one, or be made to: an older catalog of the same release never replaces a newer one.
 * After "Go back" DeviOS may be of an older release again: that release's catalog is the right one */
static int is_older(const struct index *n, const struct index *o)
{
    uint64_t a = desc_key(n->desc), b = desc_key(o->desc), r = desc_key(release());
    if (a && b && a >> 36 != b >> 36 && a >> 36 == r >> 36) return 0;
    if (a && b && a != b) return a < b;
    return n->made > 0 && o->made > 0 && n->made < o->made;
}

static void repo_path(int r, char *out, size_t cap) { ksnprintf(out, cap, A_ROOT "/%s.tar.gz", cat.rname[r]); }

/* changes when another process changed the catalog, what is installed, or the world */
static uint32_t disk_stamp(int only_catalog)
{
    static const char *const f[] = { A_ROOT "/main.tar.gz", A_ROOT "/community.tar.gz", A_LOOKED, A_INST, A_WORLD };
    uint32_t h = 2166136261u;
    struct vfs_stat st;
    for (int i = 0; i < (only_catalog ? 3 : 5); i++) {
        uint64_t k[3] = { 0, 0, 0 };
        if (!vfs_stat(f[i], &st)) { k[0] = (uint64_t)st.mtime; k[1] = st.size; k[2] = st.ino; }
        h = (h ^ fnv((const char *)k, sizeof k)) * 16777619u;
    }
    return h;
}
uint32_t apk_cat_gen(void) { return disk_stamp(0); }

/* the saved indexes into memory, again when another process fetched newer ones; 0, or -ENOENT: there are none */
static int cat_load(void)
{
    uint32_t now = disk_stamp(1);
    int got = 0, rc = 0;
    if (cat.loaded && cat.stamp == now) return 0;
    prov_load();
    repos_load();
    if (keys_load() <= 0) return -EACCES;
    cat_free();
    for (int r = 0; r < cat.nrepo; r++) {
        char p[128];
        void *d;
        size_t n;
        struct index x;
        struct apk_pkg *v = 0, *nv;
        repo_path(r, p, sizeof p);
        if (vfs_read_all(p, &d, &n, A_IDX_MAX)) continue;
        rc = index_open(cat.rname[r], d, n, &x);
        kmfree(d);
        if (rc) continue;
        int cnt = apk_index_parse(x.text, x.tlen, r, &v);
        nv = cnt >= 0 ? krealloc(cat.pk, (size_t)(cat.n + cnt + 1) * sizeof *nv) : 0;
        if (nv) {
            cat.pk = nv;
            memcpy(cat.pk + cat.n, v, (size_t)cnt * sizeof *v);
            cat.n += cnt;
            cat.btar[r] = x.s.btar;                           /* the records point into it */
            x.s.btar = 0;
            strlcpy(cat.rdesc[r], x.desc, sizeof cat.rdesc[0]);
            strlcpy(cat.rkey[r], x.key, sizeof cat.rkey[0]);
            klog(KLOG_NOTICE, "apk: index %s %s %d packages key %s", cat.rname[r], x.desc, cnt, cat.rkey[r]);
            got++;
        } else say("apk: index %s: can't be read", cat.rname[r]);
        kmfree(v);
        apk_signed_free(&x.s);
    }
    if (!got) return -ENOENT;
    if (nm_init(&cat.nm, 16) || !(cat.best = kmalloc((size_t)cat.n * sizeof *cat.best + 4))) { cat_free(); return -ENOMEM; }
    for (int i = 0; i < cat.n; i++) if (nm_add_pkg(&cat.nm, &cat.pk[i], i)) { cat_free(); return -ENOMEM; }
    for (int i = 0; i < cat.n; i++) {
        const char *nm = cat.pk[i].name;
        size_t l = strlen(nm);
        cat.best[i] = i;
        for (int k = nm_next(&cat.nm, -1, nm, l); k >= 0; k = nm_next(&cat.nm, k, nm, l)) {
            int j = cat.nm.e[k].pkg;
            if (j != i && !strcmp(cat.pk[j].name, nm) && (newer(&cat.pk[j], &cat.pk[cat.best[i]]) > 0 ||
                (cat.best[i] == i && j < i && !newer(&cat.pk[j], &cat.pk[i])))) cat.best[i] = j;
        }
    }
    cat.loaded = 1;
    cat.stamp = now;
    return 0;
}

int64_t apk_cat_when(void)
{
    void *d = 0;
    size_t n = 0;
    struct vfs_stat st;
    int64_t t = 0;
    if (!vfs_read_all(A_LOOKED, &d, &n, 64)) t = kstrtoll(d, 0, 10);
    kmfree(d);
    if (t > 0) return t;
    return vfs_stat(A_ROOT "/main.tar.gz", &st) && vfs_stat(A_ROOT "/community.tar.gz", &st) ? 0 : (int64_t)st.mtime;    /* from before that file */
}

/* `apk update`: every index from the server.  One that does not come, is not signed, or is older than the one here
 * changes nothing: the one here stays */
static int cat_update(void)
{
    int ok = 0, rc = 0, bad = 0;
    prov_load();
    repos_load();
    if (keys_load() <= 0) return -EACCES;
    vfs_mkdir_p(A_ROOT, 0755);
    apk_progress(APK_PH_LOOK, 0, 0, 0);
    for (int r = 0; r < cat.nrepo; r++) {
        char url[320], p[128];
        uint8_t *b = 0;
        void *d = 0;
        size_t n = 0, dn = 0;
        struct index x, o;
        int r1 = -ENOENT, u = 0;
        for (int k = 0; r1 == -ENOENT; k++) {
            if ((u = apk_repo_url(r, k, url, sizeof url))) break;
            strlcat(url, "/x86_64/APKINDEX.tar.gz", sizeof url);
            say("Fetching %s", url);
            r1 = apk_fetch(url, A_IDX_MAX, &b, &n);
        }
        if (u && u != -ENOENT) { rc = u; bad++; break; }      /* no server is known at all */
        if (r1) { rc = r1; bad++; if (apk_cancelled()) break; continue; }
        if ((r1 = index_open(cat.rname[r], b, n, &x))) { kmfree(b); rc = r1; bad++; continue; }
        repo_path(r, p, sizeof p);
        if (!vfs_read_all(p, &d, &dn, A_IDX_MAX) && !index_open(cat.rname[r], d, dn, &o)) {
            if (is_older(&x, &o)) {
                klog(KLOG_NOTICE, "apk: the server's %s (%s) is older than the one here (%s): this one stays", cat.rname[r], x.desc, o.desc);
                say("  %s: the server has an older one (%s); %s stays", cat.rname[r], x.desc, o.desc);
                r1 = 1;
            }
            apk_signed_free(&o.s);
        }
        if (!r1) {
            if (dn != n || memcmp(d, b, n)) r1 = write_file(p, (const char *)b, n);
            if (r1) { say("apk: can't write %s (%s)", p, kstrerror(r1)); rc = r1; bad++; }
            else say("  %s: %s, signed by %s", cat.rname[r], x.desc, x.key);
        }
        if (r1 >= 0) ok++;
        kmfree(d);
        kmfree(b);
        apk_signed_free(&x.s);
    }
    if (!bad) {
        char t[32];
        ksnprintf(t, sizeof t, "%lld\n", (long long)clock_time());
        write_file(A_LOOKED, t, strlen(t));
    }
    int lr = cat_load();
    if (!ok) {                                                /* keep using the saved copies */
        if (!lr) say("apk: using the indexes fetched before");
        return rc ? rc : -EIO;
    }
    if (lr) return lr;
    say("Catalog: %d packages.", cat.n);
    if (bad) klog(KLOG_WARN, "apk: a part of the catalog could not be fetched; its older copy stays");
    return 0;
}

static int cat_need(void)
{
    int rc = cat_load();
    if (!rc) return 0;
    if (nkeys <= 0) return -EACCES;
    say("No catalog yet: fetching it (apk update).");
    return cat_update();
}

/* ================================================================ installed */
static int inst_cmp(const void *a, const void *b)
{
    return strcmp(((const struct apk_inst *)a)->h.name, ((const struct apk_inst *)b)->h.name);
}

static void inst_free(struct apk_inst *v, int n)
{
    for (int i = 0; i < n; i++) kmfree(v[i].text);
    kmfree(v);
}

static int inst_parse(struct apk_inst *x, char *text, size_t len)
{
    struct apk_pkg *v = 0;
    x->text = text;
    x->len = len;
    if (apk_index_parse(text, len, -1, &v) < 1) { kmfree(v); return -EINVAL; }
    x->h = v[0];
    kmfree(v);
    for (const char *s = text, *end = text + len; s < end; s += strnlen(s, (size_t)(end - s)) + 1) x->nr += s[0] == 'R' && s[1] == ':';
    return 0;
}

static int inst_load(struct apk_inst **out)
{
    char *nms = 0;
    int cnt = upd_dir_names(A_INST, &nms), n = 0, off = 0;
    struct apk_inst *v;
    *out = 0;
    if (cnt <= 0) { kmfree(nms); return 0; }
    v = kzalloc((size_t)cnt * sizeof *v);
    if (!v) { kmfree(nms); return -ENOMEM; }
    for (int i = 0; i < cnt; i++) {
        char p[200];
        void *d;
        size_t len;
        const char *nm = nms + off;
        off += (int)strlen(nm) + 1;
        if (nm[0] == '.' || strstr(nm, ".tmp")) continue;
        ksnprintf(p, sizeof p, A_INST "/%s", nm);
        if (vfs_read_all(p, &d, &len, 16u << 20)) continue;
        if (inst_parse(&v[n], d, len)) { kmfree(d); memset(&v[n], 0, sizeof v[n]); continue; }
        n++;
    }
    kmfree(nms);
    kqsort(v, (size_t)n, sizeof *v, inst_cmp);
    *out = v;
    return n;
}

static int inst_find(const struct apk_inst *v, int n, const char *name, size_t nlen)
{
    for (int i = 0; i < n; i++) if (slen_eq(name, nlen, v[i].h.name)) return i;
    return -1;
}

int apk_inst_files(const struct apk_inst *x, apk_file_fn fn, void *arg)
{
    char *dir = kmalloc(VFS_PATH_MAX), *path = kmalloc(VFS_PATH_MAX);
    const char *s = x->text, *end = x->text + x->len;
    int rc = 0;
    if (!dir || !path) { kmfree(dir); kmfree(path); return -ENOMEM; }
    dir[0] = 0;
    while (s < end && !rc) {
        size_t l = strnlen(s, (size_t)(end - s));
        const char *next = s + l + 1;
        if (l > 2 && s[1] == ':') {
            if (s[0] == 'F') {
                ksnprintf(dir, VFS_PATH_MAX, "/%s", s + 2);
                rc = fn(arg, 'F', dir, "");
            } else if (s[0] == 'R') {
                const char *sum = "", *q = next;
                while (q < end) {                             /* its a: and Z: lines */
                    size_t ql = strnlen(q, (size_t)(end - q));
                    if (ql > 2 && q[1] == ':' && (q[0] == 'R' || q[0] == 'F' || q[0] == 'X')) break;
                    if (ql > 2 && q[0] == 'Z' && q[1] == ':') sum = q + 2;
                    q += ql + 1;
                }
                ksnprintf(path, VFS_PATH_MAX, "%s/%s", dir, s + 2);
                rc = fn(arg, 'R', path, sum);
            } else if (s[0] == 'X') {
                ksnprintf(path, VFS_PATH_MAX, "/%s", s + 2);
                rc = fn(arg, 'X', path, "");
            }
        }
        s = next;
    }
    kmfree(dir);
    kmfree(path);
    return rc;
}

/* pkg verify --strays (pkg.c): which of these files an installed Alpine package has (hit[i] = 1): Alpine's own copy is no stray
 * of a DeviOS package that names the same path */
struct owns_q { const char *const *paths; int n; uint8_t *hit; };
static int owns_cb(void *arg, int kind, const char *path, const char *sum)
{
    struct owns_q *q = arg;
    (void)sum;
    if (kind == 'R') for (int i = 0; i < q->n; i++) if (!q->hit[i] && !strcmp(path, q->paths[i])) q->hit[i] = 1;
    return 0;
}

int apk_inst_owns(const char *const *paths, int n, uint8_t *hit)
{
    struct apk_inst *iv = 0;
    struct owns_q q = { paths, n, hit };
    int in = inst_load(&iv);
    if (in < 0) return in;
    for (int i = 0; i < in; i++) apk_inst_files(&iv[i], owns_cb, &q);
    inst_free(iv, in);
    return 0;
}

/* a file that DeviOS had and this package therefore left out, and that DeviOS has no more: the package must come again */
static int again_cb(void *arg, int kind, const char *path, const char *sum)
{
    (void)arg;
    (void)sum;
    return kind == 'X' && !apk_owned(path);
}

/* ================================================================ world */
static char *world_text;                          /* NUL-separated entries */
static size_t world_len;

static void world_load(void)
{
    void *d;
    size_t n;
    kmfree(world_text);
    world_text = 0;
    world_len = 0;
    if (vfs_read_all(A_WORLD, &d, &n, 1u << 20)) return;
    char *s = d;
    for (size_t i = 0; i < n; i++) if (s[i] == '\n' || s[i] == ' ' || s[i] == '\r' || s[i] == '\t') s[i] = 0;
    world_text = s;
    world_len = n;
}

static const char *world_at(size_t *i)            /* the next entry, 0: no more */
{
    while (*i < world_len) {
        const char *w = world_text + *i;
        size_t l = strnlen(w, world_len - *i);
        *i += l + 1;
        if (l) return w;
    }
    return 0;
}

static int world_has(const char *name)
{
    const char *w;
    for (size_t i = 0; (w = world_at(&i)); ) if (!strcmp(w, name)) return 1;
    return 0;
}

/* the world with names added, or without them, as the file is written; *out is kmalloc'd */
static int world_make(const char *const *names, int n, int add, char **out, size_t *len)
{
    size_t cap = world_len + 2, o = 0;
    const char *w;
    for (int k = 0; k < n; k++) cap += strlen(names[k]) + 1;
    char *b = kmalloc(cap);
    if (!b) return -ENOMEM;
    for (size_t i = 0; (w = world_at(&i)); ) {
        int drop = 0;
        for (int k = 0; k < n; k++) drop |= !strcmp(w, names[k]);
        if (!drop) o += (size_t)ksnprintf(b + o, cap - o, "%s\n", w);
    }
    for (int k = 0; add && k < n; k++) o += (size_t)ksnprintf(b + o, cap - o, "%s\n", names[k]);
    *out = b;
    *len = o;
    return 0;
}

static int world_write(const char *b, size_t n)
{
    vfs_mkdir_p("/etc/apk", 0755);
    int rc = write_file(A_WORLD, b, n);
    if (rc) say("apk: can't write %s (%s)", A_WORLD, kstrerror(rc));
    return rc;
}

/* ================================================================ which packages
 * One version for each name: the installed one, or the catalog's when that is newer and the name moves.  Moving are:
 * everything (`apk upgrade`), or what the owner named and all that it needs, because a program is built for the
 * libraries that the catalog has at the same time.  Never does anything go to a lower version.
 *
 * It starts from what the owner asked for (the world, and this request) and follows the dependencies.  When two needs
 * don't fit together, one more name moves, or stays, and it starts over; what an installed program lacks already is
 * nobody's fault now and is left as it is.  A shared library that a program needs in its old version stays beside the
 * new one (FL_OLDLIBS).  Libraries that DeviOS brings are used as they are. */
enum { FL_MOVE = 1, FL_HOLD = 2, FL_OLDLIBS = 4, FL_NAMED = 8 };
enum { BY_WORLD = -1, BY_YOU = -2, BY_ITSELF = -3 };
#define AGAIN 1                                   /* something moves now: from the start */

struct sel { const struct apk_pkg *p; int cat, old, same, by; };    /* cat, old: that name in the catalog and installed, -1 */
struct rs {
    struct sel *v;                                /* the chosen ones */
    int *ord;                                     /* in the order to install: what is needed first */
    int n, no, cap;
    struct apk_inst *iv;
    int in;
    struct names nm;                              /* the installed ones' names and provides */
    int *cs, *is;                                 /* where a name is in v, + 1: by its catalog record, by iv */
    int *c2i, *i2c;                               /* the same name on the other side, -1 */
    uint8_t *fl, *skip;                           /* FL_* by iv; catalog packages that can't come along by themselves */
    int op, all, fetch, quiet;
    int lacks;                                    /* what the world asks for and nobody has */
    int holes;                                    /* what an installed one needs and nobody has any more */
    char why[200];                                /* for the command and the log; the sentence is in `plain` */
    char plain[200];
};

static void rs_free(struct rs *r)
{
    kmfree(r->v); kmfree(r->ord); kmfree(r->cs); kmfree(r->is); kmfree(r->c2i); kmfree(r->i2c); kmfree(r->fl); kmfree(r->skip);
    nm_free(&r->nm);
    memset(r, 0, sizeof *r);
}

static int rs_init(struct rs *r, int op, struct apk_inst *iv, int in)
{
    size_t cn = (size_t)cat.n + 1, n = (size_t)in + 1;
    memset(r, 0, sizeof *r);
    r->op = op;
    r->fetch = op != APK_DEL;
    r->iv = iv;
    r->in = in;
    r->cs = kmalloc(cn * sizeof(int));
    r->c2i = kmalloc(cn * sizeof(int));
    r->is = kmalloc(n * sizeof(int));
    r->i2c = kmalloc(n * sizeof(int));
    r->fl = kzalloc(n);
    r->skip = kzalloc(cn);
    if (!r->cs || !r->c2i || !r->is || !r->i2c || !r->fl || !r->skip || nm_init(&r->nm, 12)) return -ENOMEM;
    memset(r->c2i, 0xff, cn * sizeof(int));
    for (int i = 0; i < in; i++) {
        r->i2c[i] = cat_find(iv[i].h.name, strlen(iv[i].h.name));
        if (r->i2c[i] >= 0) r->c2i[r->i2c[i]] = i;
        if (nm_add_pkg(&r->nm, &iv[i].h, i)) return -ENOMEM;
        iv[i].keep = 0;
        iv[i].again = r->fetch && r->i2c[i] >= 0 && apk_inst_files(&iv[i], again_cb, 0) == 1;
    }
    return 0;
}

static int satisfies(const struct apk_pkg *p, const struct apk_dep *d)
{
    const char *s = p->prov, *end = s + strlen(s);
    struct apk_dep pv;
    if (slen_eq(d->name, d->nlen, p->name)) return apk_ver_ok(p->ver, strlen(p->ver), d->op, d->ver, d->vlen);
    while (apk_dep_next(&s, end, &pv) == 1)
        if (pv.nlen == d->nlen && !memcmp(pv.name, d->name, d->nlen)) {
            if (d->op == APK_OP_ANY) return 1;
            return pv.ver ? apk_ver_ok(pv.ver, pv.vlen, d->op, d->ver, d->vlen) : 0;
        }
    return 0;
}

static int is_so(const struct apk_dep *d) { return d->nlen > 3 && !memcmp(d->name, "so:", 3); }

/* a chosen package that satisfies d, other than `but`: where it is in v, or -1 */
static int in_set(const struct rs *r, const struct apk_dep *d, int but)
{
    for (int i = nm_next(&cat.nm, -1, d->name, d->nlen); i >= 0; i = nm_next(&cat.nm, i, d->name, d->nlen)) {
        int k = r->cs[cat.best[cat.nm.e[i].pkg]] - 1;
        if (k >= 0 && k != but && satisfies(r->v[k].p, d)) return k;
    }
    for (int i = nm_next(&r->nm, -1, d->name, d->nlen); i >= 0; i = nm_next(&r->nm, i, d->name, d->nlen)) {
        int k = r->is[r->nm.e[i].pkg] - 1;
        if (k >= 0 && k != but && satisfies(r->v[k].p, d)) return k;
    }
    return -1;
}

/* DeviOS itself has it: a name from the list, or a shared library of its own, unless an installed package has brought
 * that one (then the programs here use that package's) */
static int devios_has(const struct rs *r, const struct apk_dep *d)
{
    if (prov_has(d->name, d->nlen)) return 1;
    if (!is_so(d) || d->op != APK_OP_ANY || !apk_has_lib(d->name + 3, d->nlen - 3)) return 0;
    for (int i = nm_next(&r->nm, -1, d->name, d->nlen); i >= 0; i = nm_next(&r->nm, i, d->name, d->nlen))
        if (r->iv[r->nm.e[i].pkg].nr) return 0;
    return 1;
}

static int can_move(const struct rs *r, int ii, int ci)
{
    return ii >= 0 && ci >= 0 && r->fetch && !(r->fl[ii] & FL_HOLD) && newer(&cat.pk[ci], &r->iv[ii].h) > 0;
}

static struct sel pick(const struct rs *r, int ii, int ci)
{
    struct sel s = { 0, ci, ii, 0, 0 };
    if (ii < 0) { s.p = &cat.pk[ci]; return s; }
    if ((can_move(r, ii, ci) && (r->all || r->iv[ii].again || (r->fl[ii] & FL_MOVE))) ||
        (r->iv[ii].again && !newer(&cat.pk[ci], &r->iv[ii].h))) { s.p = &cat.pk[ci]; return s; }
    s.p = &r->iv[ii].h;
    s.same = 1;
    return s;
}

/* a before b, for what d asks for?  What is here already, what can stay as it is, the package of that name, the
 * provider that Alpine prefers, then the alphabet */
static int better(const struct sel *a, int amove, const struct sel *b, int bmove, const struct apk_dep *d)
{
    int x, y;
    if (!b->p) return 1;
    if ((x = a->old >= 0) != (y = b->old >= 0)) return x;
    if (amove != bmove) return bmove;
    x = slen_eq(d->name, d->nlen, a->p->name);
    y = slen_eq(d->name, d->nlen, b->p->name);
    if (x != y) return x;
    if (a->p->prio != b->p->prio) return a->p->prio > b->p->prio;
    if ((x = strcmp(a->p->name, b->p->name))) return x < 0;
    return newer(a->p, b->p) > 0;
}

/* who brought k in, up to one that moved and could stay as it is; -1: nobody did */
static int blame(const struct rs *r, int k)
{
    for (int i = 0; k >= 0 && i < r->n; i++, k = r->v[k].by)
        if (r->v[k].old >= 0 && !r->v[k].same && !(r->fl[r->v[k].old] & (FL_NAMED | FL_HOLD)) && !r->iv[r->v[k].old].again) return r->v[k].old;
    return -1;
}

static const char *by_name(const struct rs *r, int by)
{
    return by >= 0 ? r->v[by].p->name : by == BY_YOU ? "your request" : by == BY_WORLD ? "the world" : "DeviOS";
}

static int want_pkg(struct rs *r, struct sel s, int by);

static int want_dep(struct rs *r, const struct apk_dep *d, int by)
{
    struct sel best = { 0, -1, -1, 0, 0 };
    int bmove = 0, up = -1, down = -1;
    if (d->conflict || devios_has(r, d) || in_set(r, d, -1) >= 0) return 0;
    for (int t = 0; t < 2; t++) {
        const struct names *nm = t ? &r->nm : &cat.nm;
        for (int i = nm_next(nm, -1, d->name, d->nlen); i >= 0; i = nm_next(nm, i, d->name, d->nlen)) {
            int ii = t ? nm->e[i].pkg : r->c2i[cat.best[nm->e[i].pkg]], ci = t ? r->i2c[ii] : cat.best[nm->e[i].pkg], move = 0;
            int at = (ii >= 0 ? r->is[ii] : r->cs[ci]) - 1;
            if (ii < 0 && (!r->fetch || (r->skip[ci] && by == BY_ITSELF))) continue;
            struct sel s = at >= 0 ? r->v[at] : pick(r, ii, ci);
            if (at >= 0 || !satisfies(s.p, d)) {              /* that name is there, or comes, in a version that doesn't do */
                if (s.same && can_move(r, ii, ci) && satisfies(&cat.pk[ci], d)) {
                    if (at >= 0) { up = ii; continue; }
                    s.p = &cat.pk[ci];
                    s.same = 0;
                    move = 1;
                } else {
                    if (!s.same && ii >= 0 && satisfies(&r->iv[ii].h, d)) down = ii;
                    continue;
                }
            }
            if (better(&s, move, &best, bmove, d)) { best = s; bmove = move; }
        }
    }
    if (best.p) {
        if (bmove) r->fl[best.old] |= FL_MOVE;
        return want_pkg(r, best, by);
    }
    if (up >= 0) { r->fl[up] |= FL_MOVE; return AGAIN; }
    if (down >= 0) {
        if (is_so(d)) { r->fl[down] |= FL_OLDLIBS; return 0; }
        /* an exact older version is asked for: the one who asks moves too, or nobody does */
        int o = by >= 0 && r->v[by].same ? r->v[by].old : -1;
        if (o >= 0 && can_move(r, o, r->i2c[o])) { r->fl[o] |= FL_MOVE; return AGAIN; }
        if (!(r->fl[down] & (FL_NAMED | FL_HOLD))) { r->fl[down] |= FL_HOLD; return AGAIN; }
    }
    if (by == BY_WORLD || by == BY_ITSELF || (by >= 0 && r->v[by].same)) {     /* it was so before this change */
        if (!r->quiet) klog(KLOG_INFO, "apk: nothing provides %.*s (needed by %s); left as it is", (int)d->nlen, d->name, by_name(r, by));
        r->lacks += by == BY_WORLD;
        r->holes += by >= 0;
        return 0;
    }
    if (by >= 0) {
        int o = blame(r, by);
        if (o >= 0) { r->fl[o] |= FL_HOLD; return AGAIN; }
    }
    ksnprintf(r->why, sizeof r->why, "nothing provides %.*s%s%.*s (needed by %s)", (int)d->nlen, d->name, d->op ? " " : "",
              (int)d->vlen, d->ver ? d->ver : "", by_name(r, by));
    if (by == BY_YOU) ksnprintf(r->plain, sizeof r->plain, "The catalog has no %.*s.", (int)d->nlen, d->name);
    else ksnprintf(r->plain, sizeof r->plain, "It needs something that the catalog does not have at the moment (for %s).", by_name(r, by));
    return -ENOENT;
}

static int want_pkg(struct rs *r, struct sel s, int by)
{
    const char *q = s.p->deps, *end = q + strlen(q);
    struct apk_dep d;
    int rc, at;
    if (r->n == r->cap) {
        int nc = r->cap ? r->cap * 2 : 128;
        struct sel *nv = krealloc(r->v, (size_t)nc * sizeof *nv);
        if (!nv) return -ENOMEM;
        r->v = nv;
        int *no = krealloc(r->ord, (size_t)nc * sizeof *no);
        if (!no) return -ENOMEM;
        r->ord = no;
        r->cap = nc;
    }
    at = r->n++;                                              /* in the set now (circles end here) */
    s.by = by;
    r->v[at] = s;
    if (s.cat >= 0) r->cs[s.cat] = at + 1;
    if (s.old >= 0) r->is[s.old] = at + 1;
    while ((rc = apk_dep_next(&q, end, &d)) == 1)
        if ((rc = want_dep(r, &d, at))) return rc;
    if (rc < 0 && !s.same) {
        ksnprintf(r->why, sizeof r->why, "%s has a broken dependency list", s.p->name);
        ksnprintf(r->plain, sizeof r->plain, "The catalog's entry for %s is damaged.", s.p->name);
        return rc;
    }
    r->ord[r->no++] = at;
    return 0;
}

/* install_if: a package whose conditions all hold comes along by itself.  What DeviOS provides does not count: its git
 * is not Alpine's git, so git-init-template (install_if git=...) does not follow it */
static int want_iif(struct rs *r)
{
    for (int added = 1; added; ) {
        added = 0;
        for (int i = 0; i < r->in + cat.n; i++) {
            int ii = i < r->in ? i : -1, ci = ii >= 0 ? r->i2c[ii] : i - r->in, all, any, rc;
            if (ii >= 0 ? r->is[ii] != 0 : !r->fetch || a_unasked || !cat.pk[ci].iif[0] || cat.best[ci] != ci || r->cs[ci] || r->c2i[ci] >= 0 || r->skip[ci]) continue;
            struct sel s = pick(r, ii, ci);
            for (;;) {
                const char *q = s.p->iif, *end = q + strlen(q);
                struct apk_dep d;
                all = 1;
                any = 0;
                while (all && apk_dep_next(&q, end, &d) == 1) { all = (in_set(r, &d, -1) >= 0) != d.conflict; any = 1; }
                if ((all && any) || !s.same || !can_move(r, ii, ci)) break;
                s.p = &cat.pk[ci];                            /* its partner moved: the one that goes with that */
                s.same = 0;
            }
            if (!all || !any) continue;
            if (ii >= 0 && !s.same) r->fl[ii] |= FL_MOVE;
            if ((rc = want_pkg(r, s, BY_ITSELF)) < 0 && rc != -ENOMEM && ii < 0) { r->skip[ci] = 1; return AGAIN; }     /* then without it */
            if (rc) return rc;
            added = 1;
        }
    }
    return 0;
}

/* /etc/apk/devios-with: "WHEN ALSO" lines (# comments): when WHEN is in the set, ALSO comes too.  "fontconfig
 * adwaita-fonts": DeviOS's own font is not one fontconfig reads, so Alpine's GUI apps get a default font (without one,
 * Firefox draws every letter as a hex box).  That rule is built in when the file is missing. */
#define A_WITH "/etc/apk/devios-with"
static int want_with(struct rs *r)
{
    void *d = 0;
    size_t n = 0;
    int rc = 0;
    if (vfs_read_all(A_WITH, &d, &n, 16384)) { d = kstrdup("fontconfig adwaita-fonts\n"); n = d ? strlen(d) : 0; }
    if (!d) return 0;
    for (char *l = d, *end = l + n; l && l < end && !rc; ) {
        char *e = memchr(l, '\n', (size_t)(end - l)), *h, *w[2] = { 0, 0 };
        int nw = 0;
        if (e) *e = 0;
        if ((h = strchr(l, '#'))) *h = 0;
        for (char *p = l; *p && nw < 2; ) {
            while (*p == ' ' || *p == '\t' || *p == '\r') *p++ = 0;
            if (!*p) break;
            w[nw++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r') p++;
            if (nw == 2) *p = 0;
        }
        l = e ? e + 1 : 0;
        if (nw < 2) continue;
        int ci = cat_find(w[0], strlen(w[0])), ii = inst_find(r->iv, r->in, w[0], strlen(w[0]));
        const char *q = w[1];
        struct apk_dep dd;
        if ((ci >= 0 && r->cs[ci]) || (ii >= 0 && r->is[ii]))
            if (apk_dep_next(&q, q + strlen(q), &dd) == 1) rc = want_dep(r, &dd, BY_ITSELF);
    }
    kmfree(d);
    return rc;
}

static int check_conflicts(struct rs *r)
{
    for (int i = 0; i < r->n; i++) {
        const char *s = r->v[i].p->deps, *end = s + strlen(s);
        struct apk_dep d;
        while (apk_dep_next(&s, end, &d) == 1) {
            if (!d.conflict) continue;
            int k = in_set(r, &d, i);
            if (k < 0 || (r->v[i].same && r->v[k].same)) continue;      /* they live together already */
            int o = blame(r, i);
            if (o < 0) o = blame(r, k);
            if (o >= 0) { r->fl[o] |= FL_HOLD; return AGAIN; }
            ksnprintf(r->why, sizeof r->why, "%s conflicts with %s", r->v[i].p->name, r->v[k].p->name);
            ksnprintf(r->plain, sizeof r->plain, "%s and %s can't be on the same computer.", r->v[i].p->name, r->v[k].p->name);
            return -EINVAL;
        }
    }
    return 0;
}

/* once through: the request, then (world) all the rest.  0, AGAIN, or -errno with why and plain filled */
static int rs_pass(struct rs *r, const char *const *names, int n, int world)
{
    int rc = 0;
    struct apk_dep d;
    const char *w;
    memset(r->cs, 0, (size_t)(cat.n + 1) * sizeof(int));
    memset(r->is, 0, (size_t)(r->in + 1) * sizeof(int));
    for (int i = 0; i < r->in; i++) r->fl[i] &= (uint8_t)~FL_OLDLIBS;
    r->n = r->no = r->lacks = r->holes = 0;
    r->why[0] = r->plain[0] = 0;
    for (int k = 0; k < n && !rc; k++) {
        const char *q = names[k];
        if (apk_dep_next(&q, q + strlen(q), &d) != 1) {
            ksnprintf(r->why, sizeof r->why, "%s is not a package name", names[k]);
            strlcpy(r->plain, r->why, sizeof r->plain);
            return -EINVAL;
        }
        if (!prov_has(d.name, d.nlen)) rc = want_dep(r, &d, BY_YOU);
    }
    if (!world || rc) return rc;
    for (size_t i = 0; !rc && (w = world_at(&i)); )
        if (apk_dep_next(&w, w + strlen(w), &d) == 1) rc = want_dep(r, &d, BY_WORLD);
    if (!rc) rc = want_iif(r);
    if (!rc) rc = want_with(r);
    if (!rc) rc = want_iif(r);
    if (!rc) rc = check_conflicts(r);
    return rc;
}

static int rs_settle(struct rs *r, const char *const *names, int n, int world)
{
    for (int i = 0; i < 4 * r->in + 200; i++) {
        int rc = rs_pass(r, names, n, world);
        if (rc != AGAIN) return rc;
        if (!(i & 15)) task_yield();
    }
    strlcpy(r->why, "the packages don't settle", sizeof r->why);
    strlcpy(r->plain, "The catalog's packages don't fit together at the moment.", sizeof r->plain);
    return -EINVAL;
}

/* the set for an operation: the world (already without what goes) and the names that come or move */
static int resolve(struct rs *r, const char *const *names, int n)
{
    if (r->op == APK_UP && !n) r->all = 1;
    if (r->op == APK_DEL) n = 0;
    for (int k = 0; k < n; k++) {                             /* a program is built for the libraries of its own day */
        const char *q = names[k];
        struct apk_dep d;
        int ii = apk_dep_next(&q, q + strlen(q), &d) == 1 ? inst_find(r->iv, r->in, d.name, d.nlen) : -1;
        if (r->op == APK_UP && ii < 0) {
            ksnprintf(r->why, sizeof r->why, "%s is not installed", names[k]);
            strlcpy(r->plain, "It is not installed, so there is nothing to update.", sizeof r->plain);
            return -ENOENT;
        }
        if (r->op != APK_UP && ii >= 0) continue;             /* here already: as it is */
        if (ii >= 0) r->fl[ii] |= FL_NAMED | FL_MOVE;
        r->all = 1;
        if (!rs_settle(r, &names[k], 1, 0) && (r->op == APK_UP || (r->n && r->v[0].old < 0)))
            for (int i = 0; i < r->n; i++) if (r->v[i].old >= 0 && !r->v[i].same) r->fl[r->v[i].old] |= FL_MOVE;
        r->all = 0;
        for (int i = 0; i < r->in; i++) r->fl[i] &= (uint8_t)~FL_HOLD;
    }
    return rs_settle(r, names, n, 1);
}

/* ================================================================ one operation */
struct chgs { struct apk_chg *v; int n, nadd, nup, ndel; uint64_t fetch; int64_t disk; };

static int changes(struct rs *r, struct chgs *c)
{
    memset(c, 0, sizeof *c);
    c->v = kzalloc((size_t)(r->no + r->in + 1) * sizeof *c->v);
    if (!c->v) return -ENOMEM;
    for (int k = 0; k < r->no; k++) {
        const struct sel *s = &r->v[r->ord[k]];
        if (s->old >= 0) r->iv[s->old].keep = 1;
        if (s->same) continue;
        struct apk_chg *x = &c->v[c->n++];
        x->p = s->p;
        x->old = s->old >= 0 ? &r->iv[s->old] : 0;
        x->oldlibs = s->old >= 0 && (r->fl[s->old] & FL_OLDLIBS) != 0;
        if (x->old) c->nup++; else c->nadd++;
        uint64_t part;
        if (!apk_cached(s->p, &part)) c->fetch += s->p->size - part;
        c->disk += (int64_t)s->p->isize - (x->old && !x->oldlibs ? (int64_t)x->old->h.isize : 0);
    }
    for (int i = 0; i < r->in; i++)
        if (!r->iv[i].keep && !a_unasked) { c->v[c->n++].old = &r->iv[i]; c->ndel++; c->disk -= (int64_t)r->iv[i].h.isize; }
    return 0;
}

static void list_changes(const struct chgs *c)
{
    char mb[24];
    for (int k = 0; k < c->n; k++) {
        const struct apk_chg *x = &c->v[k];
        if (!x->p) say("  - %s %s", x->old->h.name, x->old->h.ver);
        else if (!x->old) say("  + %s %s", x->p->name, x->p->ver);
        else if (strcmp(x->old->h.ver, x->p->ver)) say("  ~ %s %s -> %s", x->p->name, x->old->h.ver, x->p->ver);
        else say("  ~ %s %s again (DeviOS no longer brings a part of it)", x->p->name, x->p->ver);
    }
    upd_mb(c->fetch, mb, sizeof mb);
    say("%d to add, %d to upgrade, %d to remove; %s to fetch.", c->nadd, c->nup, c->ndel, mb);
}

/* what went wrong, in one plain sentence, when nothing better was said */
static void words_rc(int rc)
{
    switch (rc) {
    case -ECANCELED: words("Cancelled. Nothing was changed."); break;
    case -ENOSPC: words("The disk is full, so nothing was changed. Delete something you no longer need, then try again."); break;
    case -EIO: case -EROFS: case -EACCES: case -EPERM: words("The disk could not be written, so nothing was changed."); break;
    case -ENOMEM: words("There is not enough memory for this right now. Close a program, then try again."); break;
    case -EFBIG: words("That is a lot to download, so DeviOS does not do it unasked."); break;
    case -EBUSY: words("DeviOS itself is being updated. Try again when that is done."); break;
    case -ENOENT: words("The server does not have it any more. Look at the catalog again, then try once more."); break;
    case -EPROTO: case -EINVAL: words("The server's answer could not be understood. Nothing was changed; try again later."); break;
    case -EBADMSG: words("What the server sent is not what its makers signed, so nothing was installed."); break;
    default: words("The server can't be reached. What was fetched so far is kept; try again later."); break;
    }
}

/* the updater's lock, for putting things in place: an update of DeviOS may take a few minutes */
static int take_lock(void)
{
    for (int i = 0;; i++) {
        if (!upd_enter()) return 0;
        if (apk_cancelled()) return -ECANCELED;
        if (i >= 1800) return -EBUSY;
        if (!i) say("Waiting: DeviOS itself is being updated.");
        task_sleep_ms(500);
    }
}

int apk_unfinished(void)
{
    struct vfs_stat st;
    return apk_put_pending() || !vfs_lstat(A_STAGE, &st) || apk_after_pending();
}

int apk_recover(void)
{
    if (!apk_unfinished()) return 0;
    int rc = take_lock();
    if (rc) return rc;
    rc = apk_put_recover();
    if (!rc) apk_after_run();
    upd_leave();
    return rc;
}

/* DeviOS's own files, as a number that is another one after every change of them; 0: no installed system */
static uint32_t base_now(void)
{
    struct vfs_stat st;
    if (vfs_stat(P_LIST, &st)) return 0;
    uint64_t k[3] = { (uint64_t)st.mtime, st.size, st.ino };
    return fnv((const char *)k, sizeof k) | 1;
}
static int base_fits(uint32_t now)                /* the programs here go with these files of DeviOS */
{
    char t[24];
    ksnprintf(t, sizeof t, "%u\n", now);
    return write_file(A_BASE, t, strlen(t));
}

/* what the plan was made from: DeviOS's own files and the world */
static uint32_t ground(void)
{
    void *d = 0;
    size_t n = 0;
    uint32_t h = base_now();
    if (!vfs_read_all(A_WORLD, &d, &n, 1u << 20)) h = h * 16777619u ^ fnv(d, n);
    kmfree(d);
    return h;
}

/* the whole operation.  dry: only say what would change */
static int twin_of(const char *name, char *human, size_t cap);
static int apply(int op, const char *const *names, int n, int dry)
{
    const char *want[32];
    char twin[64];
    int k = 0;
    struct rs r;
    struct chgs c;
    struct apk_inst *iv = 0;
    char *world = 0;
    size_t wlen = 0;
    int in = 0, rc, fresh = 0, locked = 0, told = 0;
    memset(&r, 0, sizeof r);
    memset(&c, 0, sizeof c);
    a_words[0] = a_err[0] = 0;
    if (!dry && (rc = apk_recover())) { words_rc(rc); return rc; }
    if (op == APK_DEL) cat_load();                            /* what stays is decided without it, too */
    else if ((rc = cat_need())) { words_rc(rc); return rc; }
again:
    a_words[0] = 0;
    apk_progress(APK_PH_LOOK, 0, 0, 0);
    uint32_t from = ground();
    if ((rc = apk_owns_load()) || (in = inst_load(&iv)) < 0) { rc = rc ? rc : in; in = 0; goto out; }
    world_load();
    k = 0;
    if (op == APK_ADD || op == APK_DEL) {
        for (int i = 0; i < n && k < 32; i++) {
            if (op == APK_DEL && !world_has(names[i]))
                say("%s: not something you asked for (only a dependency, or not installed)", names[i]);
            if (op == APK_ADD && prov_has(names[i], strlen(names[i]))) { say("%s: DeviOS's own package provides it.", names[i]); continue; }
            if (op == APK_ADD && twin_of(names[i], twin, sizeof twin) == APK_TWIN_HERE && inst_find(iv, in, names[i], strlen(names[i])) < 0) {
                say("%s: DeviOS brings %s itself, with the same files, and updates it.", names[i], twin);
                continue;
            }
            want[k++] = names[i];
        }
        if ((rc = world_make(want, k, op == APK_ADD, &world, &wlen))) goto out;
        if (op == APK_DEL) {                                  /* what stays is what the rest of the world needs */
            kmfree(world_text);
            world_text = kmalloc(wlen + 1);
            world_len = world_text ? wlen : 0;
            if (!world_text) { rc = -ENOMEM; goto out; }
            for (size_t i = 0; i < wlen; i++) world_text[i] = world[i] == '\n' ? 0 : world[i];
        }
    } else if ((rc = world_make(0, 0, 0, &world, &wlen))) goto out;
    if ((rc = rs_init(&r, op, iv, in))) goto out;
    rc = op == APK_ADD ? resolve(&r, want, k) : resolve(&r, names, n);
    if (!rc) rc = changes(&r, &c);
    if (rc) {
        if (r.why[0]) { say("apk: FAILED %s", r.why); klog(KLOG_NOTICE, "apk: FAILED %s", r.why); words("%s", r.plain); told = 1; }
        goto out;
    }
    if (c.n) list_changes(&c);
    a_holes = r.holes;
    if (dry) { if (!c.n) say("Nothing to do."); goto out; }
    if (a_unasked && c.fetch > a_unasked) { rc = -EFBIG; goto out; }
    if (!c.n) {
        if (op == APK_ADD || op == APK_DEL) rc = world_write(world, wlen);
        if (!rc) say("Nothing to do.");
        goto out;
    }
    rc = apk_get(c.v, c.n);
    if (rc == -ENOENT && !fresh) {                            /* the server has a newer one already, and this one no more */
        say("The catalog here is out of date: fetching it again.");
        fresh = 1;
        if (!(rc = cat_update())) goto redo;
    }
    if (rc) goto out;
    if ((rc = take_lock())) goto out;
    locked = 1;
    if (ground() != from) goto redo;                          /* DeviOS was updated meanwhile: what is fetched is kept */
    rc = apk_put(c.v, c.n, iv, in, world, wlen);
    if (!rc && !in) base_fits(base_now());                    /* the first program */
    if (!rc) apk_after_run();
    if (!rc) say("Done.");
out:
    if (!rc && op == APK_FIX && r.lacks) { rc = -ENOENT; told = 1; say("apk: FAILED the catalog does not have all of it"); }
    if (rc) words_rc(rc);
    if (rc && !told) {
        say(apk_put_pending() ? "Stopped: it is finished at the next start." : "Stopped: nothing was changed (%s).", kstrerror(rc));
        klog(KLOG_NOTICE, "apk: FAILED %s%s%s: %s%s%s", op == APK_ADD ? "add" : op == APK_DEL ? "del" : op == APK_UP ? "upgrade" : "fix",
             n ? " " : "", n ? names[0] : "", kstrerror(rc), a_err[0] ? "; " : "", a_err);
    }
    if (locked) upd_leave();
    apk_owns_free();
    apk_chg_free(c.v, c.n);
    rs_free(&r);
    inst_free(iv, in);
    kmfree(world);
    if (!rc && !dry && op == APK_FIX) vfs_unlink(A_PENDING);
    if (!rc && !dry) session_apps_changed();
    return rc;
redo:
    if (locked) { upd_leave(); locked = 0; }
    apk_chg_free(c.v, c.n);
    memset(&c, 0, sizeof c);
    rs_free(&r);
    inst_free(iv, in);
    iv = 0;
    in = 0;
    kmfree(world);
    world = 0;
    goto again;
}

int apk_op(int op, const char *name)
{
    const char *nm[1] = { name };
    lock();
    int rc = apply(op, nm, name ? 1 : 0, 0);
    unlock();
    return rc;
}

void apk_op_words(char *out, size_t cap) { strlcpy(out, a_words, cap); }

int apk_base_new(void)
{
    static uint32_t fits;
    struct vfs_stat st;
    uint32_t now = base_now();
    void *d = 0;
    size_t n = 0;
    if (!now || now == fits || vfs_stat(A_INST, &st)) return 0;      /* nobody ever added a program */
    if (!vfs_read_all(A_BASE, &d, &n, 64)) fits = (uint32_t)kstrtoul(d, 0, 10);
    kmfree(d);
    return now != fits;
}

int apk_rebase(int *miss)
{
    uint32_t now = base_now();
    int rc = apk_after_base();                                /* first what could stop a program that is here */
    *miss = 0;
    if (!rc) rc = apk_recover();
    if (rc) return rc;
    int mb = (int)kcmdline_int("software.fix_mb", 64);
    a_unasked = mb > 0 ? (uint64_t)mb << 20 : 1;              /* 0: nothing at all is fetched unasked */
    a_holes = 0;
    rc = apk_op(APK_FIX, 0);
    a_unasked = 0;
    *miss = a_holes;
    if (rc && rc != -EFBIG && rc != -ENOENT && rc != -EINVAL && rc != -EBADMSG && rc != -EEXIST) return rc;      /* another time */
    int wr = base_fits(now);
    return wr ? wr : rc == -EFBIG ? rc : 0;
}

int apk_cat_fetch(void)
{
    lock();
    a_words[0] = a_err[0] = 0;
    int rc = cat_update();
    if (rc) { words_rc(rc); klog(KLOG_NOTICE, "apk: FAILED catalog: %s%s%s", kstrerror(rc), a_err[0] ? "; " : "", a_err); }
    unlock();
    return rc;
}

/* ================================================================ one process at a time */
#define A_ONE A_RUN "/lock"
static int a_held;

static int runs_us(int pid)                       /* that process is a dv-software (its number may be somebody else's by now) */
{
    char p[40], e[VFS_PATH_MAX];
    ksnprintf(p, sizeof p, "/proc/%d/exe", pid);
    long n = dv_syscall(NR_readlink, (long)p, (long)e, sizeof e - 1, 0, 0, 0);
    if (n <= 0) return 0;
    e[n] = 0;
    return strstr(e, "dv-software") != 0;
}

int apk_enter(void)
{
    char t[24];
    int rc = 0;
    if (a_held) return -EBUSY;
    vfs_mkdir_p(A_RUN, 0755);
    for (int i = 0; i < 3; i++) {
        vfs_file *f = vfs_open(A_ONE, O_WRONLY | O_CREAT | O_EXCL, 0644, &rc);
        if (f) {
            ksnprintf(t, sizeof t, "%d\n", dv_getpid());
            ssize_t w = vfs_write(f, t, strlen(t));
            vfs_close(f);
            if (w != (ssize_t)strlen(t)) { vfs_unlink(A_ONE); return -EIO; }
            a_held = 1;
            return 0;
        }
        if (rc != -EEXIST) return rc ? rc : -EIO;
        void *d = 0;
        size_t n = 0;
        int pid = 0;
        for (int k = 0; k < 10 && !pid; k++) {               /* it is being written this moment */
            if (k) task_sleep_ms(20);
            if (!vfs_read_all(A_ONE, &d, &n, 64)) pid = (int)kstrtol(d, 0, 10);
            kmfree(d);
            d = 0;
        }
        if (pid && pid != dv_getpid() && runs_us(pid)) return -EBUSY;
        vfs_unlink(A_ONE);                                    /* it died */
    }
    return -EBUSY;
}

void apk_leave(void)
{
    if (!a_held) return;
    a_held = 0;
    vfs_unlink(A_ONE);
}

/* ================================================================ looking, without changing anything */
/* what is installed, the world and DeviOS's own files, read again only when one of them changed (under the lock) */
static struct { uint32_t stamp; int have; struct apk_inst *iv; int in; } seen;

static int see(int need_catalog)
{
    int rc = cat_load(), in;
    uint32_t now = disk_stamp(0) ^ ground();
    if (rc && need_catalog) return rc;
    if (seen.have && seen.stamp == now) return 0;
    seen.have = 0;
    inst_free(seen.iv, seen.in);
    seen.iv = 0;
    seen.in = 0;
    if ((rc = apk_owns_load())) return rc;
    if ((in = inst_load(&seen.iv)) < 0) return in;
    seen.in = in;
    world_load();
    seen.stamp = now;
    seen.have = 1;
    return 0;
}

int apk_each(int (*fn)(void *, const struct apk_pkg *, const char *, int), void *arg)
{
    lock();
    int rc = see(0);
    int *ii = rc ? 0 : kmalloc((size_t)(cat.n + 1) * sizeof *ii);
    if (!rc && !ii) rc = -ENOMEM;
    if (!rc) {
        memset(ii, 0xff, (size_t)(cat.n + 1) * sizeof *ii);
        for (int i = 0; i < seen.in && !rc; i++) {
            const struct apk_pkg *h = &seen.iv[i].h;
            int ci = cat_find(h->name, strlen(h->name));
            if (ci >= 0) ii[ci] = i;
            else if (!strchr(h->name, '@')) rc = fn(arg, h, h->ver, world_has(h->name));
        }
        for (int i = 0; i < cat.n && !rc; i++)
            if (cat.best[i] == i) rc = fn(arg, &cat.pk[i], ii[i] >= 0 ? seen.iv[ii[i]].h.ver : "", ii[i] >= 0 && world_has(cat.pk[i].name));
    }
    kmfree(ii);
    unlock();
    return rc;
}

/* op on name, as apply() would do it.  r and c stay for the caller to look at (and to free) */
static int plan(int op, const char *name, struct rs *r, struct chgs *c)
{
    int rc;
    memset(r, 0, sizeof *r);
    memset(c, 0, sizeof *c);
    if ((rc = see(op != APK_DEL))) return rc;
    if (op == APK_DEL) {                                      /* the world without it, until the end of this */
        const char *w;
        for (size_t i = 0; (w = world_at(&i)); )
            if (!strcmp(w, name)) memset((char *)(uintptr_t)w, 0, strlen(w));
    }
    if (!(rc = rs_init(r, op, seen.iv, seen.in))) {
        r->quiet = 1;
        rc = resolve(r, &name, name && op != APK_DEL ? 1 : 0);
    }
    if (!rc) rc = changes(r, c);
    if (op == APK_DEL) world_load();
    return rc;
}

int apk_plan(int op, const char *name, struct apk_plan *p)
{
    struct rs r;
    struct chgs c;
    memset(p, 0, sizeof *p);
    lock();
    a_words[0] = 0;
    p->rc = plan(op, name, &r, &c);
    if (p->rc) {
        if (r.plain[0]) words("%s", r.plain);
        words_rc(p->rc);
        strlcpy(p->why, a_words, sizeof p->why);
    } else {
        p->nadd = c.nadd;
        p->nup = c.nup;
        p->ndel = c.ndel;
        p->fetch = c.fetch;
        if (c.disk >= 0) p->disk = (uint64_t)c.disk; else p->freed = (uint64_t)-c.disk;
        for (int k = c.n - 1; k >= 0; k--) {                  /* what it asked for itself comes first */
            const char *nm = c.v[k].p ? c.v[k].p->name : c.v[k].old->h.name;
            if ((op == APK_DEL) != !c.v[k].p || (name && !strcmp(nm, name)) || strchr(nm, '@')) continue;
            size_t l = strlen(p->with);
            if (l + strlen(nm) + 3 < sizeof p->with) ksnprintf(p->with + l, sizeof p->with - l, "%s%s", l ? ", " : "", nm);
            p->nwith++;
        }
        int ii = op == APK_DEL ? inst_find(seen.iv, seen.in, name, strlen(name)) : -1, k = ii >= 0 ? r.is[ii] - 1 : -1;
        if (k >= 0) {                                         /* it stays: which program of the owner's needs it? */
            for (int i = 0; i < r.n && r.v[k].by >= 0; i++) k = r.v[k].by;
            strlcpy(p->stays, r.v[k].p->name, sizeof p->stays);
        }
    }
    kmfree(c.v);
    rs_free(&r);
    unlock();
    return p->rc;
}

int apk_sizes(const char *const *names, int n, uint64_t *fetch, uint64_t *disk)
{
    struct rs r;
    int rc;
    memset(&r, 0, sizeof r);
    memset(fetch, 0, (size_t)n * sizeof *fetch);
    memset(disk, 0, (size_t)n * sizeof *disk);
    lock();
    if (!(rc = see(1)) && !(rc = rs_init(&r, APK_ADD, seen.iv, seen.in))) {
        r.quiet = 1;
        for (int k = 0; k < n; k++) {
            int bad, t = 0;
            while (!(bad = rs_settle(&r, &names[k], 1, 0)) && (bad = want_iif(&r)) == AGAIN && t < 16) t++;     /* what can't come along is left out */
            if (bad) continue;
            for (int i = 0; i < r.n; i++) if (!r.v[i].same) { fetch[k] += r.v[i].p->size; disk[k] += r.v[i].p->isize; }
        }
    }
    rs_free(&r);
    unlock();
    return rc;
}

/* "3.0.4-r2" as people read it, without the -r2 */
static void short_ver(const char *v, char *out, size_t cap)
{
    const char *r = strrchr(v, '-');
    strlcpy(out, v, cap);
    if (r && r[1] == 'r' && r[2] >= '0' && r[2] <= '9' && (size_t)(r - v) < cap) out[r - v] = 0;
}

int apk_news(struct apk_new *v, int max, uint64_t *all, int *libs)
{
    struct rs r;
    struct chgs c;
    int n = 0, more = 0, rc;
    uint64_t sum = 0;
    if (all) *all = 0;
    if (libs) *libs = 0;
    lock();
    a_words[0] = 0;
    if ((rc = see(1))) { unlock(); return rc; }
    for (int i = 0; i < seen.in; i++) {
        const struct apk_pkg *h = &seen.iv[i].h;
        int ci = cat_find(h->name, strlen(h->name));
        if (ci < 0 || newer(&cat.pk[ci], h) <= 0 || !world_has(h->name)) continue;
        char nm[64];
        strlcpy(nm, h->name, sizeof nm);
        rc = plan(APK_UP, nm, &r, &c);
        int moves = 0;
        for (int k = 0; !rc && k < c.n; k++) moves |= c.v[k].p && !strcmp(c.v[k].p->name, nm);
        if (moves) {
            if (n < max) {
                struct apk_new *w = &v[n];
                memset(w, 0, sizeof *w);
                strlcpy(w->name, nm, sizeof w->name);
                short_ver(h->ver, w->from, sizeof w->from);
                short_ver(cat.pk[ci].ver, w->to, sizeof w->to);
                if (!strcmp(w->from, w->to)) { strlcpy(w->from, h->ver, sizeof w->from); strlcpy(w->to, cat.pk[ci].ver, sizeof w->to); }
                w->bytes = c.fetch;
            }
            sum += c.fetch;
            n++;
        } else klog(KLOG_INFO, "apk: %s %s can't go to %s yet (%s)", nm, h->ver, cat.pk[ci].ver, r.why[0] ? r.why : "another package keeps it");
        kmfree(c.v);
        rs_free(&r);
    }
    rc = plan(APK_UP, 0, &r, &c);
    if (!rc) {
        for (int k = 0; k < c.n; k++) more += c.v[k].p && !(c.v[k].old && world_has(c.v[k].p->name));
        sum = c.fetch;
    }
    kmfree(c.v);
    rs_free(&r);
    unlock();
    if (all) *all = sum;
    if (libs) *libs = more;
    return n;
}

struct file_arg { const char *dir, *suffix; char *out; size_t cap; };
static int file_cb(void *arg, int kind, const char *path, const char *sum)
{
    struct file_arg *a = arg;
    size_t l = strlen(path), sl = strlen(a->suffix);
    (void)sum;
    if (kind == 'F' || strncmp(path, a->dir, strlen(a->dir)) || l < sl || strcmp(path + l - sl, a->suffix)) return 0;
    strlcpy(a->out, path, a->cap);
    return 1;
}
int apk_file_of(const char *name, const char *dir, const char *suffix, char *out, size_t cap)
{
    struct file_arg a = { dir, suffix, out, cap };
    out[0] = 0;
    lock();
    int ii = see(0) ? -1 : inst_find(seen.iv, seen.in, name, strlen(name));
    int hit = ii >= 0 && apk_inst_files(&seen.iv[ii], file_cb, &a) == 1;
    unlock();
    return hit;
}

struct run_arg { char *v; int n; };               /* the files that run now, 256 bytes each */
static int run_cb(void *arg, int kind, const char *path, const char *sum)
{
    struct run_arg *a = arg;
    (void)sum;
    if (kind != 'R') return 0;
    for (int i = 0; i < a->n; i++) if (!strcmp(a->v + i * 256, path)) return 1;
    return 0;
}
int apk_runs(const char *name)
{
    char *nms = 0, p[64];
    int cnt = upd_dir_names("/proc", &nms), max = 400;
    const char *s = nms;
    struct run_arg a = { kmalloc((size_t)max * 256), 0 };
    for (int i = 0; a.v && i < cnt && a.n < max - 2; i++, s += strlen(s) + 1) {
        if (s[0] < '0' || s[0] > '9') continue;
        char *o = a.v + a.n * 256;
        ksnprintf(p, sizeof p, "/proc/%s/exe", s);
        long n = dv_syscall(NR_readlink, (long)p, (long)o, 255, 0, 0, 0);
        if (n > 0) { o[n] = 0; a.n++; }
        void *d = 0;                                          /* a script: its interpreter runs, the file is its first argument */
        size_t dn = 0;
        ksnprintf(p, sizeof p, "/proc/%s/cmdline", s);
        if (!vfs_read_all(p, &d, &dn, 65536) && dn) {
            const char *a1 = (char *)d + strnlen(d, dn) + 1;
            if (a1 < (char *)d + dn && a1[0] == '/' && strlen(a1) < 256) strlcpy(a.v + a.n++ * 256, a1, 256);
        }
        kmfree(d);
    }
    kmfree(nms);
    lock();
    int ii = see(0) ? -1 : inst_find(seen.iv, seen.in, name, strlen(name));
    int hit = ii >= 0 && a.v && apk_inst_files(&seen.iv[ii], run_cb, &a) == 1;
    unlock();
    kmfree(a.v);
    return hit;
}

/* what DeviOS brings itself, under its name in Alpine's catalog: the very same files, in the same places (a file of DeviOS is
 * never replaced, so adding the catalog's would fetch it all and put nothing down); copy: another one, in its own place */
static const struct { const char *name, *human, *part; int copy; } twins[] = {
    { "firefox", "Firefox", "app-firefox", 0 }, { "firefox-esr", "Firefox", "app-firefox", 1 },
    { "telegram-desktop", "Telegram", "app-telegram", 0 }, { "prismlauncher", "Prism Launcher", "app-prismlauncher", 0 },
    { "openjdk21-jre", "Java 21", "java-21", 0 }, { "openjdk21-jre-headless", "Java 21", "java-21", 0 },
    { "openjdk25-jre", "Java 25", "java-25", 0 }, { "openjdk25-jre-headless", "Java 25", "java-25", 0 },
};
static int twin_of(const char *name, char *human, size_t cap)
{
    char p[128];
    struct vfs_stat st;
    for (size_t i = 0; i < KARRAY_SIZE(twins); i++) {
        if (strcmp(name, twins[i].name)) continue;
        strlcpy(human, twins[i].human, cap);
        ksnprintf(p, sizeof p, "/var/lib/dvpkg/installed/%s.json", twins[i].part);
        int here = !vfs_stat(p, &st);
        return twins[i].copy ? (here ? APK_TWIN_COPY : 0) : here ? APK_TWIN_HERE : APK_TWIN_OFFER;
    }
    return 0;
}
const char *apk_twin_part(const char *name)
{
    for (size_t i = 0; i < KARRAY_SIZE(twins); i++) if (!strcmp(name, twins[i].name)) return twins[i].part;
    return 0;
}
const char *apk_twin_name(const char *part, int k)
{
    for (size_t i = 0; i < KARRAY_SIZE(twins); i++) if (!twins[i].copy && !strcmp(part, twins[i].part) && !k--) return twins[i].name;
    return 0;
}
int apk_twin(const struct apk_pkg *p, char *human, size_t cap)
{
    const char *s = p->prov, *e = s + strlen(s);
    struct apk_dep d;
    int rc = twin_of(p->name, human, cap);
    if (rc) return rc;
    while (apk_dep_next(&s, e, &d) == 1) {                    /* a command that DeviOS has: that one stays */
        char f[128];
        if (d.nlen < 5 || memcmp(d.name, "cmd:", 4) || d.nlen > 90) continue;
        ksnprintf(f, sizeof f, "/usr/bin/%.*s", (int)d.nlen - 4, d.name + 4);
        if (!apk_owned(f)) continue;
        ksnprintf(human, cap, "%.*s", (int)d.nlen - 4, d.name + 4);
        return APK_TWIN_CMD;
    }
    human[0] = 0;
    return 0;
}

int apk_needs_part(const char *part, char *who, size_t cap)
{
    struct rs r;
    char path[200], q[200];
    void *d = 0;
    size_t dn = 0;
    int n = 0;
    memset(&r, 0, sizeof r);
    if (cap) who[0] = 0;
    ksnprintf(path, sizeof path, "/var/lib/dvpkg/installed/%s.json", part);
    if (vfs_read_all(path, &d, &dn, 16u << 20)) return 0;
    lock();
    if (!see(0) && !rs_init(&r, APK_DEL, seen.iv, seen.in)) {
        r.quiet = 1;
        const char *w;
        for (size_t i = 0; (w = world_at(&i)); ) {
            int uses = 0;
            if (rs_settle(&r, &w, 1, 0)) continue;
            for (int k = 0; k < r.n && !uses; k++) {
                const char *s = r.v[k].p->deps, *e = s + strlen(s);
                struct apk_dep dd;
                while (!uses && apk_dep_next(&s, e, &dd) == 1) {
                    if (!is_so(&dd) || dd.conflict || in_set(&r, &dd, -1) >= 0) continue;
                    ksnprintf(q, sizeof q, "/lib/%.*s\"", (int)(dd.nlen - 3), dd.name + 3);
                    uses = strstr(d, q) != 0;                 /* "/usr/lib/x.so" in the part's list of files */
                }
            }
            if (!uses) continue;
            if (n < 3 && cap) { size_t l = strlen(who); ksnprintf(who + l, cap - l, "%s%s", l ? ", " : "", w); }
            n++;
        }
    }
    rs_free(&r);
    unlock();
    kmfree(d);
    return n;
}

/* ================================================================ the command */
static void show_pkg(const struct apk_pkg *p, const char *instver)
{
    char mb1[24], mb2[24];
    upd_mb(p->size, mb1, sizeof mb1);
    upd_mb(p->isize, mb2, sizeof mb2);
    say("%s %s", p->name, p->ver);
    say("  %s", p->desc);
    say("  %s; %s download, %s installed; %s; %s", p->lic, mb1, mb2, apk_repo_name(p->repo), p->url);
    if (instver) say("  installed: %s%s", instver, apk_vercmp(p->ver, strlen(p->ver), instver, strlen(instver)) == 1 ? " (an update is available)" : "");
}

static int ci_contains(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (; *hay; hay++) if (!strncasecmp(hay, needle, nl)) return 1;
    return 0;
}

static int cmd_search(int argc, char **argv)
{
    int shown = 0;
    if (cat_need()) return 1;
    for (int i = 0; i < cat.n; i++) {
        const struct apk_pkg *p = &cat.pk[i];
        int ok = cat.best[i] == i;
        for (int k = 2; k < argc && ok; k++) ok = ci_contains(p->name, argv[k]) || ci_contains(p->desc, argv[k]);
        if (!ok) continue;
        if (shown < 200) say("%-32s %-20s %s", p->name, p->ver, p->desc);
        shown++;
    }
    if (shown > 200) say("... %d more (a longer search narrows it)", shown - 200);
    say("%d packages", shown);
    return 0;
}

static int cmd_info(const char *name)
{
    char twin[64];
    int rc = see(0), ii = rc ? -1 : inst_find(seen.iv, seen.in, name, strlen(name)), ci = cat_find(name, strlen(name));
    if (ci < 0 && ii < 0) { say("%s: not in the catalog", name); return 1; }
    const struct apk_pkg *p = ci >= 0 ? &cat.pk[ci] : &seen.iv[ii].h;
    show_pkg(p, ii >= 0 ? seen.iv[ii].h.ver : 0);
    if (p->deps[0]) say("  needs: %s", p->deps);
    if (ii >= 0) say("  %s", world_has(name) ? "you asked for it" : "installed as a dependency");
    if ((rc = apk_twin(p, twin, sizeof twin))) say(rc == APK_TWIN_CMD ? "  DeviOS has its own %s; that one stays" : "  DeviOS has its own %s and updates it", twin);
    return 0;
}

static int cmd_list(void)
{
    see(0);
    for (int i = 0; i < seen.in; i++) {
        const struct apk_pkg *h = &seen.iv[i].h;
        int ci = cat_find(h->name, strlen(h->name));
        say("%-32s %-20s %s%s", h->name, h->ver, world_has(h->name) ? "asked for" : "dependency",
            ci >= 0 && newer(&cat.pk[ci], h) > 0 ? ", update available" : "");
    }
    say("%d Alpine packages installed", seen.in);
    return 0;
}

static int names_ok(char **v, int n)
{
    if (n > 32) { say("apk: at most 32 names at once"); return 0; }
    for (int i = 0; i < n; i++) {
        size_t l = strlen(v[i]);
        int bad = !l || l > 120 || v[i][0] == '-';
        for (size_t k = 0; k < l; k++) bad |= v[i][k] == '/' || v[i][k] <= ' ';
        if (bad) { say("apk: %s is not a package name", v[i]); return 0; }
    }
    return 1;
}

/* what the last daily look found (sw_progs.c) */
static int cmd_news(void)
{
    struct sw_prog_new *v = kmalloc(64 * sizeof *v);
    uint64_t all = 0;
    char mb[24];
    int libs = 0, n = v ? sw_progs_new(v, 64, &all, &libs) : 0;
    for (int i = 0; i < n && i < 64; i++) { upd_mb(v[i].bytes, mb, sizeof mb); say("%-24s %s -> %s (%s)", v[i].name, v[i].from, v[i].to, mb); }
    upd_mb(all, mb, sizeof mb);
    if (!sw_progs_checked()) say("Nobody has looked yet (apk update).");
    else say("%d programs have a newer version, with %d packages besides; %s to fetch", n, libs, mb);
    kmfree(v);
    return 0;
}

/* `apk --ask add|del|up NAME`, `--cancel NAME`, `--runs`: the queue as the window uses it, for tests and scripts;
 * `apk --needs alpine-base`: which programs use that part of DeviOS */
static int cmd_queue(int argc, char **argv)
{
    if (!strcmp(argv[1], "--ask") && argc == 4) {
        const char *w = argv[2];
        int rc = !strcmp(w, "up") && !strcmp(argv[3], "all") ? sw_progs_update(0) :
                 !strcmp(w, "catalog") ? sw_progs_catalog() :
                 sw_progs_ask(!strcmp(w, "add") ? APK_ADD : !strcmp(w, "del") ? APK_DEL : !strcmp(w, "up") ? APK_UP : 0, argv[3]);
        if (rc) say("apk: %s", kstrerror(rc));
        return rc ? 1 : 0;
    }
    if (!strcmp(argv[1], "--cancel") && argc == 3) { sw_progs_cancel(argv[2]); return 0; }
    if (!strcmp(argv[1], "--needs") && argc == 3) {
        char who[200];
        int n = apk_needs_part(argv[2], who, sizeof who);
        say("%d programs need %s: %s", n, argv[2], who);
        return n > 0;
    }
    static struct sw_prog_run v[64];
    static const char *const st[] = { "?", "waits", "looks", "fetches", "unpacks", "installs", "done", "failed" };
    int n = sw_progs_runs(v, 64);
    for (int i = 0; i < n; i++)
        say("%s %s %s %llu %llu %s", v[i].name[0] ? v[i].name : "@catalog", v[i].op == APK_ADD ? "add" : v[i].op == APK_DEL ? "del" : v[i].op == APK_UP ? "up" : "look",
            st[v[i].state & 7], (unsigned long long)v[i].done, (unsigned long long)v[i].total, v[i].text);
    return 0;
}

/* add, del, upgrade, fix: 0, 1 it failed, 2 the words are wrong */
static int cmd_change(int op, int argc, char **argv)
{
    int dry = argc > 2 && !strcmp(argv[2], "--simulate"), n = argc - 2 - dry, rc = -EBUSY;
    if (!names_ok(argv + 2 + dry, n)) return 2;
    if (dry) return apply(op, (const char *const *)argv + 2 + dry, n, 1) ? 1 : 0;
    for (int i = 0; i < 20 && (rc = apk_enter()) == -EBUSY; i++) task_sleep_ms(500);     /* the daily look takes a moment */
    if (!rc && (rc = upd_enter())) apk_leave();
    else if (!rc) upd_leave();
    if (rc) { say("apk: an update is running; try again when it is done"); return 1; }
    rc = apply(op, (const char *const *)argv + 2, n, 0);
    if (!rc) { unlock(); sw_progs_news(); lock(); }
    apk_leave();
    return rc ? 1 : 0;
}

static int apk_cmd(int argc, char **argv)
{
    int rc = 2;
    const char *a = argc > 1 ? argv[1] : "";
    if (argc < 2 || !strcmp(a, "--help") || !strcmp(a, "-h")) {
        say("Usage: apk update | search TEXT... | info NAME | add NAME... | del NAME... | upgrade [NAME...] | news | fix | list");
        return argc < 2 ? 2 : 0;
    }
    if (!strcmp(a, "--worker")) return sw_progs_worker();     /* the daemon's: user/software/sw_progs.c */
    if (!strcmp(a, "--ask") || !strcmp(a, "--cancel") || !strcmp(a, "--runs") || !strcmp(a, "--needs")) return cmd_queue(argc, argv);
    lock();
    a_words[0] = 0;
    if (!strcmp(a, "update")) rc = cat_update() ? 1 : 0;
    else if (!strcmp(a, "search")) rc = cmd_search(argc, argv);
    else if (!strcmp(a, "info") && argc == 3) rc = cmd_info(argv[2]);
    else if (!strcmp(a, "list")) rc = cmd_list();
    else if (!strcmp(a, "news")) rc = cmd_news();
    else if (!strcmp(a, "add") && argc >= 3) rc = cmd_change(APK_ADD, argc, argv);
    else if (!strcmp(a, "del") && argc >= 3) rc = cmd_change(APK_DEL, argc, argv);
    else if (!strcmp(a, "upgrade")) rc = cmd_change(APK_UP, argc, argv);
    else if (!strcmp(a, "fix")) rc = cmd_change(APK_FIX, argc > 2 && !strcmp(argv[2], "--simulate") ? 3 : 2, argv);
    else say("apk: unknown command %s (apk --help)", a);
    unlock();
    return rc;
}

static int apk_main(int argc, char **argv)
{
    int rc;
    a_out = argc > 1 && !strcmp(argv[1], "--worker") ? -1 : 1;
    rc = apk_cmd(argc, argv);
    a_out = -1;
    return rc;
}

static const struct proc_prog apk_prog = {
    "apk", apk_main, "Alpine's packages: DeviOS's app catalog",
    "Usage: apk update             fetch the catalog (Alpine's signed indexes)\n"
    "       apk search TEXT...     packages whose name or description has every TEXT\n"
    "       apk info NAME          a package: version, sizes, what it needs\n"
    "       apk add NAME...        install, with what they need (live: no restart)\n"
    "       apk del NAME...        remove, with what nothing else needs\n"
    "       apk upgrade            every installed package to the catalog's version\n"
    "       apk upgrade NAME...    only these, with what they need\n"
    "       apk news               what the daily look found: programs with a newer version\n"
    "       apk fix                finish a change that was cut off, add what is wanted and missing\n"
    "       apk add|del|upgrade|fix --simulate ...   only say what would change\n"
    "       apk list               the installed ones\n",
};

/* there is no fw_cfg on real hardware).  Lines:
 *   key NAME            the PEM public key on the next lines: trusted for this
 *                       boot only (memory), as if it were /etc/apk/keys/NAME
 *   apk ARGS...         an apk command that must succeed; "apk! ARGS" must fail
 *   exists PATH | absent PATH | has PATH TEXT
 *   run PATH ARGS...    spawn it, wait: exit status 0 wanted
 *   start CMD...        an app started as the desktop starts one (not waited for)
 * Every line logs "apk-test: <line>: ok" or "...: FAILED ...". */
static int t_run(char **av)
{
    struct proc_spawn_opts o;
    int st = 0, pid;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    o.flags = PROC_SPAWN_NO_TTY;
    pid = proc_spawn(av[0], av, 0, &o);
    if (pid < 0) return pid;
    int w;
    for (int ms = 0;; ms += 5) {  /* a kernel task, not a process: proc_wait can't block here (as gpu.c) */
        w = proc_wait(pid, &st, PROC_WNOHANG);
        if (w != 0 && w != -EAGAIN && w != -EINTR) break;
        if (ms >= 30000) return -ETIMEDOUT;
        task_sleep_ms(5);
    }
    if (w < 0) return w;
    return PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : 128 + PROC_WTERMSIG(st);
}

static int apk_selftest(void)
{
    char *sc = kmalloc(65536), *s, *end;
    long n;
    int rc = 0, line = 0;
    if (!sc) return -ENOMEM;
    n = kfwcfg_read("opt/devios/apk-test", sc, 65535);
    if (n <= 0) { klog(KLOG_INFO, "apk-test: no script (fw_cfg opt/devios/apk-test)"); kmfree(sc); return -ENOENT; }
    sc[n] = 0;
    net_wait_configured(30000);
    a_klog = 1;
    for (s = sc, end = sc + n; s < end && !rc; ) {
        char *nl = strchr(s, '\n'), *av[16];
        int ac = 0;
        if (nl) *nl = 0;
        char *next = nl ? nl + 1 : end;
        line++;
        if (!strncmp(s, "key ", 4)) {
            char *b = next, *e = strstr(next, "-----END PUBLIC KEY-----");
            if (!e) { rc = -EINVAL; break; }
            e += 24;
            if (!tkeys) tkeys = kmalloc(4 * sizeof *tkeys);
            if (!tkeys || ntkeys >= 4 || apk_key_parse(&tkeys[ntkeys], s + 4, b, (size_t)(e - b))) {
                klog(KLOG_INFO, "apk-test: %s: FAILED (not a key)", s);
                rc = -EINVAL;
                break;
            }
            ntkeys++;
            cat.loaded = 0;
            klog(KLOG_INFO, "apk-test: %s: ok", s);
            s = e;
            while (s < end && (*s == '\n' || *s == '\r')) s++;
            continue;
        }
        char copy[200];
        strlcpy(copy, s, sizeof copy);
        for (char *t = s; *t && ac < 15; ) {
            while (*t == ' ') *t++ = 0;
            if (!*t) break;
            av[ac++] = t;
            while (*t && *t != ' ') t++;
        }
        av[ac] = 0;
        s = next;
        if (!ac || av[0][0] == '#') continue;
        struct vfs_stat st;
        int r = 0;
        if (!strcmp(av[0], "apk") || !strcmp(av[0], "apk!")) {
            int want_fail = av[0][3] == '!';
            r = apk_cmd(ac, av);
            r = want_fail ? (r ? 0 : -EPROTO) : (r ? -EIO : 0);
        } else if (!strcmp(av[0], "exists") && ac == 2) r = vfs_lstat(av[1], &st) ? -ENOENT : 0;
        else if (!strcmp(av[0], "absent") && ac == 2) r = vfs_lstat(av[1], &st) ? 0 : -EEXIST;
        else if (!strcmp(av[0], "has") && ac >= 3) {
            void *d;
            size_t l, nl2;
            const char *needle = copy + 4 + strlen(av[1]);
            while (*needle == ' ') needle++;
            nl2 = strlen(needle);
            r = vfs_read_all(av[1], &d, &l, 1u << 20);
            if (!r) {
                r = -ENOENT;
                for (size_t i = 0; nl2 && i + nl2 <= l; i++)
                    if (!memcmp((const char *)d + i, needle, nl2)) { r = 0; break; }
                kmfree(d);
            }
        } else if (!strcmp(av[0], "run") && ac >= 2) {
            r = t_run(av + 1);
            if (r > 0) klog(KLOG_INFO, "apk-test: %s: exit status %d", copy, r);
        } else if (!strcmp(av[0], "start") && ac >= 2) {
            /* an app as the desktop starts one (wl_server.c's autostart): through the
             * shell, the Wayland environment, output to /dev/wlapplog; not waited for */
            static char *envp[] = { "XDG_RUNTIME_DIR=/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "HOME=/home/user",
                                    "PATH=/usr/bin:/bin", "USER=user",
                                    "QT_WAYLAND_DISABLE_WINDOWDECORATION=1", 0 };
            char cmd[300];
            char *shv[] = { "sh", "-c", cmd, 0 };
            ksnprintf(cmd, sizeof cmd, "exec %s", copy + 6);
            r = proc_spawn_on_tty("/bin/sh", shv, envp, "/dev/wlapplog", "/");
            if (r > 0) { klog(KLOG_INFO, "apk-test: started pid %d", r); r = 0; }
        } else r = -EINVAL;
        klog(KLOG_INFO, "apk-test: %s: %s%s", copy, r ? "FAILED " : "ok", r ? kstrerror(r < 0 ? r : -EIO) : "");
        if (r) rc = r < 0 ? r : -EIO;
    }
    a_klog = 0;
    kmfree(sc);
    return rc;
}

/* `selftest=apk` in ring 3: the kernel's self-test "apk"
 * (devupd.c) runs `dv-software --selftest apk`, which runs this */
int apk_selftest_main(void) { return apk_selftest(); }

void apk_init(void)
{
    if (__atomic_exchange_n(&a_registered, 1, __ATOMIC_ACQ_REL)) return;
    proc_register(&apk_prog);
    debug_selftest_register("apk", apk_selftest);             /* a no-op here; dv-software --selftest apk runs it */
    if (sw_mode == SW_DAEMON) sw_progs_start();
}
