/* pkg.c -- packages on an installed DeviOS.
 *
 * A release on the feed (latest.json, "pkg_format": 1) lists every package:
 * {name, version, kind, manifest sha256}.  Each package manifest names its
 * files; the files are the release's own `files` entries (same path, size
 * and SHA-256), so the one signature on latest.json covers it all.
 *
 *   the database   /var/lib/dvpkg/installed/<name>.json (the manifest as
 *                  installed), state.json (the release, the core, packages
 *                  the owner removed, versions that failed, hidden apps),
 *                  feed.json(.sig) (the last applied latest.json), the
 *                  release's manifests in manifests/<sha256>.json
 *   the want set   installed + required + default (unless the owner removed
 *                  it), and their dependencies
 *   apply order    data, lib -> program -> module -> app -> core-patch ->
 *                  core -> /etc/devios-release; a package that fails is
 *                  put back (and its version marked bad), and packages that
 *                  depend on it are left as they were
 *   per kind       data/lib/program: replaced (temp file + rename); module:
 *                  reloaded by path (the mod_update_hook); app:
 *                  restarted (the session_app_restart); core-patch:
 *                  patched live (the livepatch_apply_path); core:
 *                  the boot area is written and the restart is the owner's
 *                  ("restart pending", never forced).  Hooks that are not
 *                  linked in yet log what they would do ("(stub: ...)").
 *   rollback       /var/lib/dvpkg/previous/<name>/: the version before the
 *                  last change of each package (one level): `pkg rollback
 *                  NAME` puts one back, `pkg rollback` / `devios-update
 *                  --rollback` the whole last update.
 *   migration      a system that r4's updater brought to the first
 *                  package-aware build has no database: the first check
 *                  adopts every package whose files are in r4's list.
 *
 * Markers: "pkg: install <name> <version> kind <kind>", "pkg: update <name>
 * <old> -> <new> kind <kind>", "pkg: remove <name> <version>", "pkg: FAILED
 * <name>: <reason>", "pkg: adopted <n> packages of release r<N>", "pkg:
 * rollback <name> <from> -> <to>", "core: running r<N> (base r<B> patches
 * <k>)"; update.c logs "update: applied <id> changed <n> removed <k> restart
 * <no|pending|yes>". */
#include "pkg.h"
#include "update_int.h"
#include "apk.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"
#include "proc.h"
#include "tls.h"
#include "ui.h"
#include "blk.h"
#include "bootslot.h"
#include "bootmods.h"         /* an update of the core's boot modules only */
#include "update_progress.h"   /* the update notification's progress */
#include "buildnum.h"          /* point releases: Build 289.1 */
#ifdef UPD_RING3
#include "sw_ring3.h"          /* dv-software, the updater in ring 3 */
#include "sw_eng.h"            /* going back, the journal (sw_back.c) */
/* what runs on linux.ko, remembered before it is swapped and brought back if gone (user/software/sw_lxkeep.c; not in Recovery) */
void sw_lx_before(void) __attribute__((weak));
void sw_lx_after(int rc) __attribute__((weak));
#endif

#define PKG_VERSION "r5p-1"
#define D_ROOT    "/var/lib/dvpkg"
#define D_FEED    D_ROOT "/feed.json"
#define D_FEEDSIG D_ROOT "/feed.json.sig"
#define D_INST    D_ROOT "/installed"
#define D_STATE   D_ROOT "/state.json"
#define D_PREV    D_ROOT "/previous"
#define D_MAN     D_ROOT "/manifests"
#define D_REL     D_PREV "/_release"
#define D_NEXT    D_ROOT "/next"         /* what a rollback takes out, until it becomes previous/ */
#define D_NREL    D_NEXT "/_release"
#define D_UNDO    D_REL "/undo"          /* previous/ holds a newer version a rollback left (it goes forward again) */
#define D_AFTER   D_ROOT "/after-core"   /* the old core's files kept until the new core confirms */
#define D_QUEUE   D_ROOT "/queue"        /* what Software asked for, one file per package */
#define D_NOW     D_ROOT "/now.txt"      /* what runs, in words, when it is not an update to a newer build */
#define D_OPERR   D_ROOT "/op-error.txt" /* why the last install or removal failed, for the window */
#define D_FIRST   D_ROOT "/first.json"   /* the release whose updater package went first (signed) */
#define PM_MAX    (1u << 20)          /* a package manifest */

/* the hooks of other builders (weak: 0 until their code is linked in) */
int  mod_update_hook(const char *path) __attribute__((weak));
int  mod_unload(const char *name, char *msg, int cap) __attribute__((weak));
int  session_app_restart(const char *app_id, const char *from, const char *to) __attribute__((weak));
int  session_app_close(const char *app_id, char *why, int cap) __attribute__((weak));
void session_apps_changed(void) __attribute__((weak));
int  livepatch_apply_path(const char *path, int trusted, char *why, size_t cap) __attribute__((weak));
const char *livepatch_effective(void) __attribute__((weak));                     /* it logs core: running */
void livepatch_set_base(const char *rel) __attribute__((weak));                  /* the core this boot runs */

/* ======================================================= a small JSON DOM */
#define JT_NULL 0
#define JT_BOOL 1
#define JT_NUM  2
#define JT_STR  3
#define JT_ARR  4
#define JT_OBJ  5

struct jd {
    int t, n;
    int64_t num;
    char *s;
    char **k;                   /* JT_OBJ: n keys */
    struct jd *v;               /* JT_ARR, JT_OBJ: n values */
};
struct jdp { const char *p, *e; int depth; };

static void jd_free(struct jd *j)
{
    if (j->t == JT_STR) kmfree(j->s);
    if (j->t == JT_ARR || j->t == JT_OBJ) {
        for (int i = 0; i < j->n; i++) {
            jd_free(&j->v[i]);
            if (j->k) kmfree(j->k[i]);
        }
        kmfree(j->v);
        kmfree(j->k);
    }
    memset(j, 0, sizeof *j);
}

static void jd_ws(struct jdp *p) { while (p->p < p->e && k_isspace(*p->p)) p->p++; }

static int hexd(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int jd_hex4(const char *s, uint32_t *v)
{
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) {
        int d = hexd(s[i]);
        if (d < 0) return -1;
        x = x << 4 | (uint32_t)d;
    }
    *v = x;
    return 0;
}

static int jd_string(struct jdp *p, char **out)
{
    if (p->p >= p->e || *p->p != '"') return -1;
    const char *s = ++p->p, *q = s;
    while (q < p->e && *q != '"') {
        if (*q == '\\') q++;
        q++;
    }
    if (q >= p->e) return -1;
    char *b = kmalloc((size_t)(q - s) + 4), *o = b;
    if (!b) return -1;
    while (p->p < q) {
        unsigned char ch = (unsigned char)*p->p++;
        if (ch < 0x20) goto bad;
        if (ch != '\\') { *o++ = (char)ch; continue; }
        ch = (unsigned char)*p->p++;
        if (ch == 'u') {
            uint32_t cp, lo;
            if (q - p->p < 4 || jd_hex4(p->p, &cp)) goto bad;
            p->p += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && q - p->p >= 6 && p->p[0] == '\\' && p->p[1] == 'u' &&
                !jd_hex4(p->p + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                p->p += 6;
            }
            o += utf8_encode(cp ? cp : '?', o);
            continue;
        }
        *o++ = (char)(ch == 'n' ? '\n' : ch == 't' ? '\t' : ch == 'r' ? '\r' : ch == 'b' ? '\b' : ch == 'f' ? '\f' : ch);
    }
    *o = 0;
    p->p = q + 1;
    *out = b;
    return 0;
bad:
    kmfree(b);
    return -1;
}

static int jd_val(struct jdp *p, struct jd *o)
{
    memset(o, 0, sizeof *o);
    jd_ws(p);
    if (p->p >= p->e || p->depth > 24) return -1;
    char ch = *p->p;
    if (ch == '"') {
        o->t = JT_STR;
        if (jd_string(p, &o->s)) { o->t = JT_NULL; return -1; }
        return 0;
    }
    if (ch == '{' || ch == '[') {
        int obj = ch == '{', cap = 0;
        char close = obj ? '}' : ']';
        o->t = obj ? JT_OBJ : JT_ARR;
        p->p++;
        p->depth++;
        jd_ws(p);
        if (p->p < p->e && *p->p == close) { p->p++; p->depth--; return 0; }
        for (;;) {
            if (o->n == cap) {
                int nc = cap ? cap * 2 : 8;
                struct jd *nv = krealloc(o->v, sizeof *nv * (size_t)nc);
                if (!nv) return -1;
                o->v = nv;
                if (obj) {
                    char **nk = krealloc(o->k, sizeof *nk * (size_t)nc);
                    if (!nk) return -1;
                    o->k = nk;
                }
                cap = nc;
            }
            memset(&o->v[o->n], 0, sizeof o->v[0]);
            if (obj) {
                o->k[o->n] = 0;
                jd_ws(p);
                char *key;
                if (jd_string(p, &key)) return -1;
                o->k[o->n] = key;
                jd_ws(p);
                if (p->p >= p->e || *p->p != ':') { o->n++; return -1; }
                p->p++;
            }
            o->n++;
            if (jd_val(p, &o->v[o->n - 1])) return -1;
            jd_ws(p);
            if (p->p < p->e && *p->p == ',') { p->p++; continue; }
            if (p->p < p->e && *p->p == close) { p->p++; p->depth--; return 0; }
            return -1;
        }
    }
    if (p->e - p->p >= 4 && !memcmp(p->p, "null", 4)) { p->p += 4; return 0; }
    if (p->e - p->p >= 4 && !memcmp(p->p, "true", 4)) { p->p += 4; o->t = JT_BOOL; o->num = 1; return 0; }
    if (p->e - p->p >= 5 && !memcmp(p->p, "false", 5)) { p->p += 5; o->t = JT_BOOL; return 0; }
    int neg = 0;
    if (*p->p == '-') { neg = 1; p->p++; }
    if (p->p >= p->e || !k_isdigit(*p->p)) return -1;
    int64_t x = 0;
    while (p->p < p->e && k_isdigit(*p->p)) x = x * 10 + (*p->p++ - '0');
    if (p->p < p->e && (*p->p == '.' || *p->p == 'e' || *p->p == 'E')) return -1;   /* no fractions here */
    o->t = JT_NUM;
    o->num = neg ? -x : x;
    return 0;
}

static int jd_parse(const char *s, size_t n, struct jd *out)
{
    struct jdp p;
    p.p = s;
    p.e = s + n;
    p.depth = 0;
    if (jd_val(&p, out)) { jd_free(out); return -1; }
    jd_ws(&p);
    if (p.p != p.e) { jd_free(out); return -1; }
    return 0;
}

static struct jd *jd_get(struct jd *o, const char *key)
{
    if (!o || o->t != JT_OBJ) return 0;
    for (int i = 0; i < o->n; i++) if (!strcmp(o->k[i], key)) return &o->v[i];
    return 0;
}
static const char *jd_s(struct jd *o, const char *key)
{
    struct jd *v = jd_get(o, key);
    return v && v->t == JT_STR ? v->s : 0;
}
static int64_t jd_n(struct jd *o, const char *key, int64_t dflt)
{
    struct jd *v = jd_get(o, key);
    return v && (v->t == JT_NUM || v->t == JT_BOOL) ? v->num : dflt;
}

/* a growing text buffer (JSON out) */
struct wb { char *p; size_t n, cap; int oom; };
static void wb_add(struct wb *b, const char *s, size_t l)
{
    if (b->n + l + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 1024;
        while (nc < b->n + l + 1) nc *= 2;
        char *np = krealloc(b->p, nc);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->n, s, l);
    b->n += l;
    b->p[b->n] = 0;
}
static void wb_s(struct wb *b, const char *s) { wb_add(b, s, strlen(s)); }
static void wb_q(struct wb *b, const char *s)       /* a JSON string */
{
    char e[8];
    wb_s(b, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { e[0] = '\\'; e[1] = (char)ch; wb_add(b, e, 2); }
        else if (ch < 0x20) { ksnprintf(e, sizeof e, "\\u%04x", ch); wb_s(b, e); }
        else wb_add(b, s, 1);
    }
    wb_s(b, "\"");
}
static void wb_u(struct wb *b, uint64_t v)
{
    char t[24];
    ksnprintf(t, sizeof t, "%llu", (unsigned long long)v);
    wb_s(b, t);
}

/* ============================================================ manifests */
#define KC_DATA    0
#define KC_LIB     1
#define KC_PROGRAM 2
#define KC_MODULE  3
#define KC_APP     4
#define KC_PATCH   5
#define KC_CORE    6
#define KC_META    7
static const char *const kc_names[] = { "data", "lib", "program", "module", "app", "core-patch", "core", "meta" };
static const int kc_stage[] = { 0, 0, 1, 2, 3, 4, 5, 0 };      /* apply order (4.4) */

#define PK_DEPS 16

struct pfile { char *path; uint64_t size; char sha[65]; };

struct pman {
    char name[48], version[16], kind[12], summary[96], section[16];
    int kc, required, dflt;
    char app_id[32], mod_name[32], core_abi[24];
    char deps[PK_DEPS][64];
    int ndep;
    struct pfile *f;
    int nf;
    char sha[65];               /* SHA-256 of raw */
    char *raw;
    size_t rawn;
};

static void pman_free(struct pman *m)
{
    if (!m) return;
    for (int i = 0; i < m->nf; i++) kmfree(m->f[i].path);
    kmfree(m->f);
    kmfree(m->raw);
    kmfree(m);
}

static int name_ok(const char *s)
{
    size_t l = strlen(s);
    if (!l || l > 47) return 0;
    for (size_t i = 0; i < l; i++)
        if (!k_isalnum(s[i]) && s[i] != '-' && s[i] != '_' && s[i] != '.' && s[i] != '+') return 0;
    return 1;
}

static uint64_t rel_num(const char *v)          /* "r142" -> 142, else 0 */
{
    return v && v[0] == 'r' && k_isdigit(v[1]) ? kstrtoull(v + 1, 0, 10) : 0;
}

/* a manifest's bytes -> struct pman (it keeps raw); 0 with why on failure */
static struct pman *pman_parse(char *raw, size_t n, char *why, size_t wcap)
{
    struct jd d;
    struct pman *m = kzalloc(sizeof *m);
    uint8_t h[32];
    if (!m) { ksnprintf(why, wcap, "out of memory"); kmfree(raw); return 0; }
    m->raw = raw;
    m->rawn = n;
    sha256(raw, n, h);
    upd_hex32(h, m->sha);
    if (jd_parse(raw, n, &d)) { ksnprintf(why, wcap, "a package manifest is not valid JSON"); pman_free(m); return 0; }
    const char *s;
    struct jd *v;
    int ok = jd_n(&d, "pkg_format", 0) == 1 && (s = jd_s(&d, "name")) && name_ok(s);
    if (ok) {
        strlcpy(m->name, s, sizeof m->name);
        if ((s = jd_s(&d, "version"))) strlcpy(m->version, s, sizeof m->version);
        s = jd_s(&d, "kind");
        m->kc = -1;
        for (int i = 0; s && i < 8; i++) if (!strcmp(s, kc_names[i])) m->kc = i;
        ok = m->kc >= 0;
        if (ok) strlcpy(m->kind, kc_names[m->kc], sizeof m->kind);
    }
    if (ok) {
        if ((s = jd_s(&d, "summary"))) strlcpy(m->summary, s, sizeof m->summary);
        if ((s = jd_s(&d, "section"))) strlcpy(m->section, s, sizeof m->section);
        m->required = jd_n(&d, "required", 0) != 0;
        m->dflt = jd_n(&d, "default", 0) != 0;
        if ((v = jd_get(&d, "app")) && v->t == JT_OBJ && (s = jd_s(v, "id"))) strlcpy(m->app_id, s, sizeof m->app_id);
        if ((v = jd_get(&d, "module")) && v->t == JT_OBJ && (s = jd_s(v, "name"))) strlcpy(m->mod_name, s, sizeof m->mod_name);
        if ((v = jd_get(&d, "core")) && v->t == JT_OBJ && (s = jd_s(v, "abi"))) strlcpy(m->core_abi, s, sizeof m->core_abi);
        if ((v = jd_get(&d, "depends")) && v->t == JT_ARR)
            for (int i = 0; i < v->n && m->ndep < PK_DEPS; i++)
                if (v->v[i].t == JT_STR) strlcpy(m->deps[m->ndep++], v->v[i].s, sizeof m->deps[0]);
        v = jd_get(&d, "files");
        if (v && v->t == JT_ARR && v->n) {
            m->f = kcalloc((size_t)v->n, sizeof *m->f);
            if (!m->f) ok = 0;
            for (int i = 0; ok && i < v->n; i++) {
                struct jd *e = &v->v[i];
                const char *p = jd_s(e, "path"), *h = jd_s(e, "sha256");
                struct jd *sz = jd_get(e, "size");
                if (!p || !h || !upd_is_hex64(h) || !sz || sz->t != JT_NUM || sz->num < 0 || !upd_path_ok(p)) {
                    ksnprintf(why, wcap, "package %s has a bad file entry (%.80s)", m->name, p ? p : "?");
                    ok = -1;
                    break;
                }
                m->f[i].path = kstrdup(p);
                if (!m->f[i].path) { ok = 0; break; }
                m->f[i].size = (uint64_t)sz->num;
                memcpy(m->f[i].sha, h, 65);
                m->nf++;
            }
        } else if (v && v->t != JT_ARR) ok = 0;
    }
    jd_free(&d);
    if (ok != 1) {
        if (ok == 0) ksnprintf(why, wcap, "a package manifest has no valid name, kind or format");
        pman_free(m);
        return 0;
    }
    return m;
}

static struct pman *pman_read(const char *path, char *why, size_t wcap)
{
    void *d;
    size_t n;
    if (vfs_read_all(path, &d, &n, PM_MAX)) { ksnprintf(why, wcap, "cannot read %s", path); return 0; }
    return pman_parse(d, n, why, wcap);
}

static struct pfile *pman_file(struct pman *m, const char *path)
{
    for (int i = 0; m && i < m->nf; i++) if (!strcmp(m->f[i].path, path)) return &m->f[i];
    return 0;
}

/* ================================================================ state */
#define ST_MAXRM  64
#define ST_MAXBAD 32
#define ST_MAXHID 32
struct pstate {
    uint64_t release;
    char core[16];              /* the core version the last apply wrote (the running one after a boot) */
    char pending[16];           /* a core installed this boot, waiting for the restart */
    char removed[ST_MAXRM][48];
    int nremoved;
    char bad[ST_MAXBAD][64];    /* "name rN": a version that failed */
    int nbad;
    char hidden[ST_MAXHID][32]; /* app ids of removed app packages */
    int nhidden;
};

static int strs_has(char (*v)[48], int n, const char *s)
{
    for (int i = 0; i < n; i++) if (!strcmp(v[i], s)) return 1;
    return 0;
}

static int state_load_from(struct pstate *s, const char *path)
{
    void *d;
    size_t n;
    struct jd j;
    memset(s, 0, sizeof *s);
    if (vfs_read_all(path, &d, &n, 1u << 20)) return -ENOENT;
    if (!jd_parse(d, n, &j)) {
        s->release = (uint64_t)jd_n(&j, "release", 0);
        struct jd *c = jd_get(&j, "core"), *a;
        const char *t;
        if (c && (t = jd_s(c, "base"))) strlcpy(s->core, t, sizeof s->core);
        if (c && (t = jd_s(c, "pending"))) strlcpy(s->pending, t, sizeof s->pending);
        if ((a = jd_get(&j, "removed")) && a->t == JT_ARR)
            for (int i = 0; i < a->n && s->nremoved < ST_MAXRM; i++)
                if (a->v[i].t == JT_STR && name_ok(a->v[i].s)) strlcpy(s->removed[s->nremoved++], a->v[i].s, 48);
        if ((a = jd_get(&j, "bad")) && a->t == JT_ARR)
            for (int i = 0; i < a->n && s->nbad < ST_MAXBAD; i++)
                if (a->v[i].t == JT_STR) strlcpy(s->bad[s->nbad++], a->v[i].s, 64);
        if ((a = jd_get(&j, "hidden_apps")) && a->t == JT_ARR)
            for (int i = 0; i < a->n && s->nhidden < ST_MAXHID; i++)
                if (a->v[i].t == JT_STR) strlcpy(s->hidden[s->nhidden++], a->v[i].s, 32);
        jd_free(&j);
    }
    kmfree(d);
    return 0;
}
static void state_load(struct pstate *s) { state_load_from(s, D_STATE); }

/* core.patches: the live patches applied since this boot, oldest first, as
 * livepatch.c passes them to pkg_state_core (a restart clears them) */
static char st_patches[64 * 64] = "[]";

static int state_save(const struct pstate *s)
{
    struct wb b;
    memset(&b, 0, sizeof b);
    wb_s(&b, "{\n \"state_format\": 1,\n \"release\": ");
    wb_u(&b, s->release);
    wb_s(&b, ",\n \"core\": {\"base\": ");
    if (s->core[0]) wb_q(&b, s->core); else wb_s(&b, "null");
    wb_s(&b, ", \"pending\": ");
    if (s->pending[0]) wb_q(&b, s->pending); else wb_s(&b, "null");
    wb_s(&b, ", \"patches\": ");
    wb_s(&b, st_patches);
    wb_s(&b, "},\n \"removed\": [");
    for (int i = 0; i < s->nremoved; i++) { if (i) wb_s(&b, ", "); wb_q(&b, s->removed[i]); }
    wb_s(&b, "],\n \"bad\": [");
    for (int i = 0; i < s->nbad; i++) { if (i) wb_s(&b, ", "); wb_q(&b, s->bad[i]); }
    wb_s(&b, "],\n \"hidden_apps\": [");
    for (int i = 0; i < s->nhidden; i++) { if (i) wb_s(&b, ", "); wb_q(&b, s->hidden[i]); }
    wb_s(&b, "]\n}\n");
    if (b.oom) { kmfree(b.p); return -ENOMEM; }
    vfs_mkdir_p(D_ROOT, 0755);
    int rc = vfs_write_all(D_STATE, b.p, b.n);
    kmfree(b.p);
    return rc;
}

static void st_removed(struct pstate *s, const char *name, int on)
{
    for (int i = 0; i < s->nremoved; i++)
        if (!strcmp(s->removed[i], name)) {
            if (!on) { s->removed[i][0] = 0; memmove(s->removed[i], s->removed[i + 1], (size_t)(s->nremoved - i - 1) * 48); s->nremoved--; }
            return;
        }
    if (on && s->nremoved < ST_MAXRM) strlcpy(s->removed[s->nremoved++], name, 48);
}

static int st_is_bad(const struct pstate *s, const char *name, const char *ver)
{
    char t[64];
    ksnprintf(t, sizeof t, "%s %s", name, ver);
    for (int i = 0; i < s->nbad; i++) if (!strcmp(s->bad[i], t)) return 1;
    return 0;
}

static void st_bad(struct pstate *s, const char *name, const char *ver, int on)
{
    char t[64];
    size_t l = strlen(name);
    ksnprintf(t, sizeof t, "%s %s", name, ver);
    for (int i = 0; i < s->nbad; ) {
        if (!strncmp(s->bad[i], name, l) && s->bad[i][l] == ' ' && (!on || !strcmp(s->bad[i], t))) {
            memmove(s->bad[i], s->bad[i + 1], (size_t)(s->nbad - i - 1) * 64);
            s->nbad--;
            continue;
        }
        i++;
    }
    if (on) {
        if (s->nbad == ST_MAXBAD) { memmove(s->bad[0], s->bad[1], (size_t)(ST_MAXBAD - 1) * 64); s->nbad--; }
        strlcpy(s->bad[s->nbad++], t, 64);
    }
}

/* a package that failed because the disk did (an I/O error,
 * no room, a download that changed on the disk) is tried again at the next
 * checks, three times in all ("name rN ~k" in the list, which st_is_bad does
 * not match); after that, or when it failed for itself, it is skipped until
 * a new version comes.  1: tried again later. */
#define PKG_TRIES 3
static int disk_fault(int r)
{
    return r == -EIO || r == -ENOSPC || r == -EROFS || r == -ENOMEM || r == -EBUSY || r == -ETIMEDOUT || r == -EAGAIN;
}
static int st_try(struct pstate *s, const char *name, const char *ver, int *k)
{
    char t[64];
    ksnprintf(t, sizeof t, "%s %s ~", name, ver);
    size_t l = strlen(t);
    int at = -1;
    *k = 0;
    for (int i = 0; i < s->nbad; i++)
        if (!strncmp(s->bad[i], t, l) && s->bad[i][l] >= '1' && s->bad[i][l] <= '9') { at = i; *k = s->bad[i][l] - '0'; }
    ++*k;
    if (at >= 0) { memmove(s->bad[at], s->bad[at + 1], (size_t)(s->nbad - at - 1) * 64); s->nbad--; }
    if (*k >= PKG_TRIES || l + 2 > 64) return 0;
    if (s->nbad == ST_MAXBAD) { memmove(s->bad[0], s->bad[1], (size_t)(ST_MAXBAD - 1) * 64); s->nbad--; }
    ksnprintf(s->bad[s->nbad++], 64, "%s%c", t, '0' + *k);
    return 1;
}

static void st_hidden(struct pstate *s, const char *id, int on)
{
    if (!id[0]) return;
    for (int i = 0; i < s->nhidden; i++)
        if (!strcmp(s->hidden[i], id)) {
            if (!on) { memmove(s->hidden[i], s->hidden[i + 1], (size_t)(s->nhidden - i - 1) * 32); s->nhidden--; }
            return;
        }
    if (on && s->nhidden < ST_MAXHID) strlcpy(s->hidden[s->nhidden++], id, 32);
}

/* ============================================================= database */
struct db {
    struct pman **p;
    int n;
    struct pstate s;
};

static void db_free(struct db *d)
{
    for (int i = 0; i < d->n; i++) pman_free(d->p[i]);
    kmfree(d->p);
    d->p = 0;
    d->n = 0;
}

static int db_load(struct db *d)
{
    char *names = 0, path[160], why[160];
    memset(d, 0, sizeof *d);
    state_load(&d->s);
    int cnt = upd_dir_names(D_INST, &names);
    if (cnt <= 0) return 0;
    d->p = kcalloc((size_t)cnt, sizeof *d->p);
    if (!d->p) { kmfree(names); return -ENOMEM; }
    char *s = names;
    for (int i = 0; i < cnt; i++, s += strlen(s) + 1) {
        size_t l = strlen(s);
        if (l < 6 || strcmp(s + l - 5, ".json")) continue;
        ksnprintf(path, sizeof path, D_INST "/%s", s);
        struct pman *m = pman_read(path, why, sizeof why);
        if (!m) { klog(KLOG_WARN, "pkg: %s: %s", path, why); continue; }
        d->p[d->n++] = m;
    }
    kmfree(names);
    return 0;
}

static int db_find(struct db *d, const char *name)
{
    for (int i = 0; i < d->n; i++) if (!strcmp(d->p[i]->name, name)) return i;
    return -1;
}

/* what other parts of the core ask (kept current after every change) */
#define IC_MAX 128
static struct { char name[48], ver[16]; } ic[IC_MAX];
static int nic;
static struct pstate ist;               /* the state as last saved */
static uint32_t gen;
static char last_err[200];
/* what the Software window shows: plain English, never a code */
static void set_err(int rc, const char *why)
{
#ifdef UPD_RING3
    sw_plain(rc, why, last_err, sizeof last_err);
#else
    (void)rc;
    strlcpy(last_err, why, sizeof last_err);
#endif
}
static int op_busy;

/* the full list for the Software app (its event handlers must not read the disk) */
static struct pkg_info *snap;
static int nsnap;

static void snap_refresh(void)
{
    struct pkg_info *v = 0, *old = snap;
    int n = pkg_list_all(&v);
    snap = n > 0 ? v : 0;
    nsnap = n > 0 ? n : 0;
    if (n <= 0) kmfree(v);
    kmfree(old);
}

int pkg_list_snapshot(struct pkg_info **out)
{
    long fr;
    if (UPD_FWD("pkg_list_snapshot", out, 0, 0, 0, &fr)) return (int)fr;
    *out = 0;
    if (!nsnap) return 0;
    struct pkg_info *v = kmalloc(sizeof *v * (size_t)nsnap);
    if (!v) return -ENOMEM;
    memcpy(v, snap, sizeof *v * (size_t)nsnap);
    *out = v;
    return nsnap;
}

static void cache_refresh(struct db *d)
{
    nic = 0;
    for (int i = 0; i < d->n && nic < IC_MAX; i++) {
        strlcpy(ic[nic].name, d->p[i]->name, sizeof ic[0].name);
        strlcpy(ic[nic].ver, d->p[i]->version, sizeof ic[0].ver);
        nic++;
    }
    ist = d->s;
    snap_refresh();
    gen++;
}

int pkg_installed(const char *name, char *ver, size_t cap)
{
    for (int i = 0; i < nic; i++)
        if (!strcmp(ic[i].name, name)) {
            if (ver) strlcpy(ver, ic[i].ver, cap);
            return 1;
        }
    return 0;
}

int pkg_app_hidden(const char *id)
{
    for (int i = 0; i < ist.nhidden; i++) if (!strcmp(ist.hidden[i], id)) return 1;
    return 0;
}

int pkg_core_pending(char *rel, size_t cap)
{
    struct upd_status *st = upd_sp();
    if (rel) strlcpy(rel, ist.pending, cap);
    return st->core_pending;
}

/* the updater package's, when it runs */
uint32_t pkg_gen(void) { long r; return UPD_FWD("pkg_gen", 0, 0, 0, 0, &r) ? (uint32_t)r + 0x40000000u : gen; }
int pkg_busy(void) { long r; return UPD_FWD("pkg_busy", 0, 0, 0, 0, &r) ? (int)r : op_busy; }
const char *pkg_last_error(void) { long r; return UPD_FWD("pkg_last_error", 0, 0, 0, 0, &r) ? (const char *)r : last_err; }

/* ================================================== the release catalogue */
/* the manifest with this SHA-256: D_MAN/<sha>.json, else from the feed */
static struct pman *man_get(struct uctx *c, const char *sha, char *why, size_t wcap)
{
    char path[128], rel[96];
    void *d;
    size_t n;
    uint8_t h[32];
    char hx[65];
    ksnprintf(path, sizeof path, D_MAN "/%s.json", sha);
    if (!vfs_read_all(path, &d, &n, PM_MAX)) {
        sha256(d, n, h);
        upd_hex32(h, hx);
        if (!strcmp(hx, sha)) return pman_parse(d, n, why, wcap);
        kmfree(d);
        vfs_unlink(path);
    }
    if (!c->url[0] && upd_feed_url(c)) { strlcpy(why, c->why, wcap); return 0; }
    uint8_t *body = 0;
    size_t len = 0;
    ksnprintf(rel, sizeof rel, "files/%s", sha);
    if (upd_get(c, rel, PM_MAX, &body, &len)) { strlcpy(why, c->why, wcap); return 0; }
    sha256(body, len, h);
    upd_hex32(h, hx);
    if (strcmp(hx, sha)) {
        ksnprintf(why, wcap, "a package manifest from the feed does not match the signed release");
        kmfree(body);
        return 0;
    }
    vfs_mkdir_p(D_MAN, 0755);
    vfs_write_all(path, body, len);
    char *raw = kmalloc(len + 1);
    if (!raw) { kmfree(body); ksnprintf(why, wcap, "out of memory"); return 0; }
    memcpy(raw, body, len);
    raw[len] = 0;
    kmfree(body);
    return pman_parse(raw, len, why, wcap);
}

/* ================================================================= plan */
#define PM_RELEASE 0              /* an update to a release (update.c) */
#define PM_INSTALL 1              /* pkg install: the applied release, more packages */
#define PM_REMOVE  2              /* pkg remove */

#define A_NONE    0
#define A_INSTALL 1
#define A_UPDATE  2
#define A_SKIP    3               /* a bad version or a broken dependency: keep what is installed */

#define F_CHG  1                  /* ufile.chg: to write */
#define F_DONE 2                  /* written (or kept: the owner's configuration) */
#define G_GONE 1                  /* ufile.gone (the old list): to remove */
#define G_DONE 2                  /* removed (moved into previous/) */

struct pkg_plan {
    int mode;
    struct db db;
    int np;
    struct pman **man;            /* [np] the release's manifests */
    uint8_t *want, *act, *fail, *present, *touched;
    int16_t *dbi;                 /* [np] index in db.p, -1 */
    uint8_t *rm;                  /* [db.n] an installed package to remove */
    int *order;                   /* [np] dependencies first */
    int adopt;
    int part;                     /* db_save takes only what is complete (before the rest is fetched) */
    int nghost;                   /* database entries the install left out (rm[d] == 3) */
    uint8_t *ghost;               /* [np] those packages */
    int nfchg, nrmf, npchg, nprm;
    int kernel_chg, boot_chg;
    int live;                   /* a core-patch applied (or deferred) live: the core is not pending */
    uint64_t bytes;
    char ops[8][48];              /* the owner's names (install, remove) */
    int nops;
    char begun[96][48];           /* packages whose rollback copy this run started */
    int nbegun;
    int boot_written;
    int bootmods;                 /* kernel.bin changed only in its boot modules (bootmods_only) */
    char bootmods_names[128];     /* which ones ("xfs") */
    int nchanged, nremoved, nfailed;
    int first_only, first_j;      /* only the updater package (release index first_j) this run */
    /* going back, and a run that a power cut stopped: "sw_back.c", at pkg_apply */
    int runs;                     /* kernel_chg, and the core that goes in is the one that runs now */
    int quiet;                    /* going back over a core: what runs stays as it is until the restart */
    int patched;                  /* runs, but with a newer build's changes in it (live patches): a restart takes them out */
    int slotted;                  /* the new core waits in its slot since before this run was stopped */
    int disarmed;                 /* the core that waited for its first start was taken back */
    int ffail;                    /* files of no package that could not be written */
    struct ufile *late;           /* going back: the updater itself, the very last file */
};
#ifdef UPD_RING3
#define BACK(c)   ((c)->back)
#define RESUME(c) ((c)->resume == 2)      /* files were written already by the run that was stopped */
#else
#define BACK(c)   0
#define RESUME(c) 0
#endif

void pkg_plan_free(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    if (!p) return;
    for (int i = 0; i < p->np; i++) pman_free(p->man ? p->man[i] : 0);
    kmfree(p->man); kmfree(p->want); kmfree(p->act); kmfree(p->fail); kmfree(p->present); kmfree(p->touched);
    kmfree(p->dbi); kmfree(p->rm); kmfree(p->order); kmfree(p->ghost);
    db_free(&p->db);
    kmfree(p);
    c->plan = 0;
}

#ifdef UPD_RING3
/* what the update on offer changes (/var/lib/dvpkg/offer.txt,
 * sw_hist.c): its parts with their summaries and download sizes, whether it
 * needs a restart.  Made from the whole release's plan, before the updater
 * goes first; the run after the hand-over adds what it does not plan again. */
static char *offer_buf;
static int core_live(struct uctx *c, char *why, size_t cap);            /* below */
static void offer_make(struct uctx *c, struct pkg_plan *p)
{
    int np = p->np;
    uint64_t *pb = kcalloc((size_t)np + 1, sizeof *pb);
    size_t cap = 256 + (size_t)(np + p->db.n) * 240, o = 0;
    char *b = kmalloc(cap);
    if (!pb || !b) { kmfree(pb); kmfree(b); return; }
    char lwhy[96] = "";
    int live = p->kernel_chg && core_live(c, lwhy, sizeof lwhy);      /* it changes while the computer runs */
    int restart = (p->kernel_chg || p->boot_chg) && !live ? 1 : 0;
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (!f->chg || f->pkg < 0 || f->pkg >= np) continue;
        if (p->act[f->pkg] != A_INSTALL && p->act[f->pkg] != A_UPDATE) continue;
        pb[f->pkg] += upd_xfer_here(c, f);
        if (!restart && !strcmp(f->path, "/usr/bin/dv-compositor")) restart = 2;
    }
    o += (size_t)ksnprintf(b, cap, "build=%s\nrestart=%d\nbytes=%llu\nlive=%d\nwhy=%s\n", c->m.build, restart,
                           (unsigned long long)p->bytes, live, lwhy);
    for (int j = 0; j < np && o < cap; j++)
        if (p->act[j] == A_INSTALL || p->act[j] == A_UPDATE)
            o += (size_t)ksnprintf(b + o, cap - o, "part=%c\t%s\t%llu\t%s\n", p->act[j] == A_INSTALL ? '+' : '~',
                                   p->man[j]->name, (unsigned long long)pb[j], p->man[j]->summary);
    for (int d = 0; d < p->db.n && o < cap; d++)
        if (p->rm[d] == 1)
            o += (size_t)ksnprintf(b + o, cap - o, "part=-\t%s\t0\t%s\n", p->db.p[d]->name, p->db.p[d]->summary);
    kmfree(pb);
    kmfree(offer_buf);
    offer_buf = b;
}

/* the check: offer.txt for this build (merged with what an earlier run of the
 * same build planned: after the updater went first, its own part is done) */
static int rel_index(struct uctx *c, const char *name);
/* a part the first look (the old updater's) counted in, and that this one leaves alone */
static int offer_stale(struct uctx *c, const struct sw_offer *old, int i)
{
    int j = old->p[i].act == '-' ? -1 : rel_index(c, old->p[i].name);
    return j >= 0 && !c->plan->want[j];
}

static void offer_save(struct uctx *c)
{
    if (!offer_buf) return;
    struct sw_offer *old = kzalloc(sizeof *old);
    if (!old || sw_offer_load(old) || strcmp(old->build, c->m.build)) {
        sw_offer_write(offer_buf);
        kmfree(old);
        return;
    }
    size_t l = strlen(offer_buf), cap = l + (size_t)old->n * 240 + 128, o = 0;
    char *b = kmalloc(cap);
    const char *rs = strstr(offer_buf, "\nrestart="), *bs = strstr(offer_buf, "\nbytes="), *parts = strstr(offer_buf, "\npart=");
    if (!b) { sw_offer_write(offer_buf); kmfree(old); return; }
    int restart = rs ? (int)kstrtol(rs + 9, 0, 10) : 0;
    uint64_t bytes = bs ? (uint64_t)kstrtoull(bs + 7, 0, 10) : 0;
    /* what the earlier look said about the restart may be over: it was made while the core before this one waited for its own */
    int live = strstr(offer_buf, "\nlive=1") != 0;
    const char *ws = strstr(offer_buf, "\nwhy="), *we = ws ? strchr(ws + 5, '\n') : 0;
    char why[96] = "";
    if (we && we > ws + 5) strlcpy(why, ws + 5, (size_t)(we - ws - 5) + 1 < sizeof why ? (size_t)(we - ws - 5) + 1 : sizeof why);
    if ((old->restart == 1 && !live) || (old->restart == 2 && !restart)) restart = old->restart;
    if (!why[0] && restart == 1) strlcpy(why, old->why, sizeof why);
    int stale = 0;
    for (int i = 0; i < old->n; i++) stale |= offer_stale(c, old, i);
    if (old->bytes > bytes && !stale) bytes = old->bytes;          /* the first check saw the whole release */
    o += (size_t)ksnprintf(b, cap, "build=%s\nrestart=%d\nbytes=%llu\nlive=%d\nwhy=%s\n", c->m.build, restart,
                           (unsigned long long)bytes, live || (old->live && restart != 1), why);
    if (parts) o += (size_t)ksnprintf(b + o, cap - o, "%s", parts + 1);
    for (int i = 0; i < old->n && o < cap; i++) {
        char key[64];
        ksnprintf(key, sizeof key, "\t%s\t", old->p[i].name);
        if (strstr(offer_buf, key) || offer_stale(c, old, i)) continue;
        o += (size_t)ksnprintf(b + o, cap - o, "part=%c\t%s\t%llu\t%s\n", old->p[i].act, old->p[i].name,
                               (unsigned long long)old->p[i].bytes, old->p[i].summary);
    }
    sw_offer_write(b);
    kmfree(b);
    kmfree(old);
}

/* what waits after an update (waiting.txt): the compositor under open
 * programs, a driver the loader did not swap */
static struct sw_wait wq[16];
static int nwq;
static void wait_add(char kind, const char *id, const char *from, const char *to, const char *pkg, const char *what)
{
    if (nwq >= 16) return;
    struct sw_wait *w = &wq[nwq++];
    memset(w, 0, sizeof *w);
    w->kind = kind;
    strlcpy(w->id, id ? id : "", sizeof w->id);
    strlcpy(w->from, from ? from : "", sizeof w->from);
    strlcpy(w->to, to ? to : "", sizeof w->to);
    strlcpy(w->pkg, pkg ? pkg : "", sizeof w->pkg);
    strlcpy(w->what, what ? what : "", sizeof w->what);
}

/* a new run: what waited before and is no matter of a restart stays on the list: the desktop program */
static void wait_begin(void)
{
    char b[40];
    int n = upd_sp()->restart == 2 ? sw_wait_load(b, sizeof b, wq, 16) : 0;
    nwq = 0;
    for (int i = 0; i < n; i++) if (wq[i].kind == 'a') wq[nwq++] = wq[i];
}
/* its older entry goes; waits 0: the new one runs, so nothing waits any more */
static void wait_app(const char *id, int waits)
{
    int k = 0;
    for (int i = 0; i < nwq; i++)
        if (wq[i].kind != 'a' || strcmp(wq[i].id, id)) wq[k++] = wq[i];
    nwq = k;
    if (!waits && !k && upd_sp()->restart == 2) upd_sp()->restart = 0;
}

/* does the new core go in while the computer runs? The release says for which core its patch was made
 * (core-patch's "patch"; "wait" there: start-up drivers that have none, so a restart is needed all the same).  why: if not, what the core's own note says
 * about it */
static int core_live(struct uctx *c, char *why, size_t cap)
{
    static const char need[] = "Needs a restart to finish: ", drv[] = "Its new start-up drivers";
    struct pkg_plan *p = c->plan;
    char from[16] = "";
    why[0] = 0;
    for (int j = 0; j < p->np; j++) {
        struct pman *m = p->man[j];
        struct jd d, *v;
        const char *s;
        if ((m->kc != KC_PATCH && m->kc != KC_CORE) || !p->want[j] || jd_parse(m->raw, m->rawn, &d)) continue;
        if (m->kc == KC_PATCH && (v = jd_get(&d, "patch")) && v->t == JT_OBJ && !jd_get(v, "wait") && (s = jd_s(v, "from"))) strlcpy(from, s, sizeof from);
        if (m->kc == KC_CORE && (v = jd_get(&d, "notes")) && v->t == JT_ARR)
            for (int i = 0; i < v->n; i++) {
                if (v->v[i].t != JT_STR) continue;
                if (!strncmp(v->v[i].s, need, sizeof need - 1)) strlcpy(why, v->v[i].s + sizeof need - 1, cap);
                else if (!strncmp(v->v[i].s, drv, sizeof drv - 1)) strlcpy(why, "only drivers that start with it are new", cap);
            }
        jd_free(&d);
    }
    const char *run = livepatch_effective ? livepatch_effective() : 0;
    if (from[0] && run && !strcmp(from, run)) return 1;
    if (from[0]) strlcpy(why, "its change for a running computer is made for the build before it", cap);
    return 0;
}

/* the history's "what changed": the human names of the parts, '\x1f' between */
int pkg_offer_parts(const char *build, char *out, size_t cap)
{
    struct sw_offer *o = kzalloc(sizeof *o);
    size_t k = 0;
    if (cap) out[0] = 0;
    if (!o) return 0;
    if (!sw_offer_load(o) && !strcmp(o->build, build))
        for (int i = 0; i < o->n && k + 2 < cap; i++) {
            char t[80];
            ksnprintf(t, sizeof t, "%s%s%s", k ? "\x1f" : "", o->p[i].act == '-' ? "Removed: " : "", o->p[i].human);
            strlcpy(out + k, t, cap - k);
            k = strlen(out);
        }
    int n = o->n;
    kmfree(o);
    return n;
}
#endif

static int rel_index(struct uctx *c, const char *name)
{
    for (int i = 0; i < c->m.npk; i++) if (!strcmp(c->m.pk[i].name, name)) return i;
    return -1;
}

/* the release's core package: found by its kind (no package name in the
 * code: they all live in pkg/names.txt) */
static int rel_core(struct uctx *c)
{
    for (int i = 0; i < c->m.npk; i++) if (c->m.pk[i].kind && !strcmp(c->m.pk[i].kind, "core")) return i;
    return -1;
}

static int is_op(struct pkg_plan *p, const char *name)
{
    for (int i = 0; i < p->nops; i++) if (!strcmp(p->ops[i], name)) return 1;
    return 0;
}

/* "name", "name >= rN", "name = rN", "core abi=HEX": the package it names (-1
 * none); *ok 0 when the release's version (or ABI) does not satisfy it */
static int dep_resolve(struct uctx *c, struct pkg_plan *p, const char *dep, int *ok)
{
    char nm[48];
    size_t l = 0;
    while (dep[l] && dep[l] != ' ' && l + 1 < sizeof nm) { nm[l] = dep[l]; l++; }
    nm[l] = 0;
    const char *rest = dep + l;
    while (*rest == ' ') rest++;
    if (!strncmp(nm, "apk:", 4)) { *ok = 1; return -1; }    /* an Alpine package: apk_want once this is in */
    int k = rel_index(c, nm);
    *ok = k >= 0;
    if (k < 0) return -1;
    uint64_t have = rel_num(c->m.pk[k].version);
    if (!strncmp(rest, ">=", 2)) *ok = have >= rel_num(rest + 2 + (rest[2] == ' '));
    else if (rest[0] == '=') *ok = have == rel_num(rest + 1 + (rest[1] == ' '));
    else if (!strncmp(rest, "abi=", 4)) *ok = !p->man[k]->core_abi[0] || !rest[4] || !strcmp(p->man[k]->core_abi, rest + 4);
    return k;
}

#ifdef UPD_RING3
/* the apk_want.c has the real one: how many of the owner's programs need this part, who: the first names */
__attribute__((weak)) int apk_needs_part(const char *part, char *who, size_t cap) { (void)part; (void)who; (void)cap; return 0; }
#endif
static int plan_fail(struct uctx *c, int rc, const char *why)
{
    strlcpy(c->why, why, sizeof c->why);
    return rc;
}

/* packages an update left out by mistake.  Build 239's
 * updater took installed packages for ones the install left out (their
 * database entries were the new release's, written when the updater went
 * first, and the new entries' modules were in a new KABI folder that was not
 * on the disk yet): it dropped their entries and marked the default ones
 * removed.  A release update never removes a package that is still in the
 * release, so a package not installed now is back when the last release
 * update started with it installed: every file of its manifest in the release
 * before (previous/_release/installed.json) is in that update's starting list
 * (update-files.txt), or it was new in that update, default, and that update
 * marked it removed; the owner had not removed it before (state.json), no pkg
 * remove since kept a rollback copy of it, and what it needs is installed,
 * wanted or back too.  [np] flags, or 0 */
static void pdir_of(const char *name, char *out, size_t cap);
static uint8_t *ghost_back(struct uctx *c, struct pkg_plan *p)
{
    int np = p->np, nb = 0, bad;
    char why[160], path[160];
    void *d = 0;
    size_t n = 0;
    struct uman *rel = kzalloc(sizeof *rel), *lst = kzalloc(sizeof *lst);
    struct pstate *os = kzalloc(sizeof *os);
    uint8_t *back = kzalloc((size_t)np + 1);
    struct vfs_stat ub;
    if (!vfs_stat(D_UNDO, &ub)) goto out;          /* not the release before this one */
    if (!rel || !lst || !os || !back || state_load_from(os, D_REL "/state.json")) goto out;
    /* no installed.json before the last update: the drive was installed with no
     * staged release, so nothing was left out by the install, and every removed
     * mark that update added is the mistake (the default packages; an optional
     * one has no mark to go by) */
    bad = 1;
    if (!vfs_read_all(D_REL "/installed.json", &d, &n, MAN_MAX)) {
        bad = upd_man_parse(rel, d, n, why, sizeof why);
        kmfree(d);
    }
    if (!bad && upd_list_load_from(lst, D_REL "/update-files.txt")) goto out;
    for (int j = 0; j < np; j++) {
        struct pman *m = p->man[j];
        struct vfs_stat sb;
        if (p->dbi[j] >= 0 || p->present[j] || m->required || strs_has(os->removed, os->nremoved, m->name)) continue;
        pdir_of(m->name, path, sizeof path);
        if (!vfs_stat(path, &sb)) continue;            /* a pkg remove since the update kept it there */
        int k = -1;
        for (int i = 0; !bad && i < rel->npk && k < 0; i++) if (!strcmp(rel->pk[i].name, m->name)) k = i;
        if (k < 0) {
            /* new in the last update (or no release before it): a default one
             * that update marked removed (only the left-out judgement does
             * that in an update) */
            back[j] = (uint8_t)(m->dflt && strs_has(p->db.s.removed, p->db.s.nremoved, m->name));
            continue;
        }
        struct pman *om = man_get(c, rel->pk[k].sha, why, sizeof why);
        if (!om) continue;
        int all = om->nf > 0;
        for (int i = 0; i < om->nf && all; i++) all = upd_ufind(lst->f, lst->n, om->f[i].path) != 0;
        pman_free(om);
        back[j] = (uint8_t)all;
    }
    for (int more = 1, pass = 0; more && pass < 64; pass++) {   /* what it needs must be there too */
        more = 0;
        for (int j = 0; j < np; j++) {
            if (!back[j]) continue;
            for (int dd = 0; dd < p->man[j]->ndep && back[j]; dd++) {
                int ok, k = dep_resolve(c, p, p->man[j]->deps[dd], &ok);
                struct pman *km = k >= 0 ? p->man[k] : 0;
                if (km && k != j && !p->present[k] && !back[k] && !km->required &&
                    !(km->dflt && !strs_has(p->db.s.removed, p->db.s.nremoved, km->name)))
                    back[j] = 0, more = 1;
            }
        }
    }
    for (int j = 0; j < np; j++) {
        if (!back[j]) continue;
        nb++;
        st_removed(&p->db.s, p->man[j]->name, 0);
        klog(KLOG_NOTICE, "pkg: %s was installed before the last update, which left it out by mistake: it comes back",
             p->man[j]->name);
    }
out:
    if (rel) upd_man_free(rel);
    if (lst) upd_man_free(lst);
    kmfree(rel); kmfree(lst); kmfree(os);
    if (!nb) { kmfree(back); back = 0; }
    return back;
}

/* the plan for the release in c->m (latest.json, or feed.json for install
 * and remove): 0, or -errno with c->why */
static int adopt_only;            /* pkg_adopt: a look at what is there, nothing will be fetched */

static int plan_build(struct uctx *c, int mode, const char *const *names, int nnames)
{
    char why[200];
    struct pkg_plan *p = kzalloc(sizeof *p);
    if (!p) return plan_fail(c, -ENOMEM, "out of memory");
    c->plan = p;
    p->mode = mode;
    for (int i = 0; i < nnames && p->nops < 8; i++) strlcpy(p->ops[p->nops++], names[i], 48);
    db_load(&p->db);
    int np = p->np = c->m.npk;
    p->man = kcalloc((size_t)np + 1, sizeof *p->man);
    p->want = kzalloc((size_t)np + 1); p->act = kzalloc((size_t)np + 1); p->fail = kzalloc((size_t)np + 1);
    p->present = kzalloc((size_t)np + 1); p->touched = kzalloc((size_t)np + 1);
    p->dbi = kcalloc((size_t)np + 1, sizeof *p->dbi);
    p->rm = kzalloc((size_t)p->db.n + 1);
    p->order = kcalloc((size_t)np + 1, sizeof *p->order);
    if (!p->man || !p->want || !p->act || !p->fail || !p->present || !p->touched || !p->dbi || !p->rm || !p->order)
        return plan_fail(c, -ENOMEM, "out of memory");
    /* 1. every package's manifest, checked against the signed release */
    for (int j = 0; j < np; j++) {
        struct upkref *r = &c->m.pk[j];
        for (int k = 0; k < j; k++)
            if (!strcmp(c->m.pk[k].name, r->name)) {
                ksnprintf(why, sizeof why, "the release lists package %s twice", r->name);
                return plan_fail(c, -EPROTO, why);
            }
        struct pman *m = p->man[j] = man_get(c, r->sha, why, sizeof why);
        if (!m) return plan_fail(c, -EPROTO, why);
        if (strcmp(m->name, r->name) || strcmp(m->kind, r->kind) || strcmp(m->version, r->version)) {
            ksnprintf(why, sizeof why, "the manifest of %s does not match the release's entry", r->name);
            return plan_fail(c, -EPROTO, why);
        }
        for (int i = 0; i < m->nf; i++) {
            struct ufile *f = upd_ufind(c->m.f, c->m.n, m->f[i].path);
            if (!f || f->size != m->f[i].size || strcmp(f->sha, m->f[i].sha)) {
                ksnprintf(why, sizeof why, "package %s names %.80s, which the release does not have", r->name, m->f[i].path);
                return plan_fail(c, -EPROTO, why);
            }
            if (f->pkg >= 0 && f->pkg != j) {
                ksnprintf(why, sizeof why, "%.80s is in two packages (%s, %s)", f->path, c->m.pk[f->pkg].name, r->name);
                return plan_fail(c, -EPROTO, why);
            }
            if (f->kind == K_RELEASE) {
                ksnprintf(why, sizeof why, "package %s names the release file", r->name);
                return plan_fail(c, -EPROTO, why);
            }
            f->pkg = (int16_t)j;
        }
        p->dbi[j] = (int16_t)db_find(&p->db, r->name);
    }
    /* 2. what is there: the database, else (migration) the r4 list */
    /* a stopped run goes on from the list it began with: P_LIST may be the new one already */
    c->have_list = (RESUME(c) ? upd_list_load_from(&c->old, D_REL "/update-files.txt") : upd_list_load(&c->old)) == 0;
    struct vfs_stat fb;
    p->adopt = p->db.n == 0 || vfs_stat(D_FEED, &fb);    /* or only the updater is in it (it went first) */
    for (int j = 0; j < np; j++) {
        if (p->dbi[j] >= 0) { p->present[j] = 1; continue; }
        if (!p->adopt) continue;
        int all = 1;
        for (int i = 0; i < p->man[j]->nf && all; i++) {
            struct vfs_stat sb;
            /* an update-mode reinstall lists only the files
             * of its (slim) medium; what it kept is still on the disk */
            all = (c->have_list && upd_ufind(c->old.f, c->old.n, p->man[j]->f[i].path) != 0)
                  || !vfs_lstat(p->man[j]->f[i].path, &sb);
        }
        p->present[j] = (uint8_t)all;
    }
    /* an optional package is not installed when one it needs is
     * not.  Every medium carries the launchers, and Discord's package is only
     * that, one file: taken for installed, it made the first check of a fresh
     * system fetch Firefox and Alpine's libraries (843 MB) that nobody had
     * asked for, with every list empty until they were in */
    for (int more = p->adopt; more; ) {
        more = 0;
        for (int j = 0; j < np; j++) {
            struct pman *m = p->man[j];
            for (int d = 0; p->present[j] && p->dbi[j] < 0 && !m->required && !m->dflt && d < m->ndep; d++) {
                int ok, k = dep_resolve(c, p, m->deps[d], &ok);
                if (k >= 0 && k != j && !p->present[k] && !p->man[k]->required && !p->man[k]->dflt) p->present[j] = 0, more = 1;
            }
        }
    }
    /* packages the database names but the install left out.  The release tool staged the whole
     * release's database on the medium, and the medium leaves optional and feed-only packages out
     * (some of their small files, a launcher, may still be on it).  Such a package is not
     * installed: a default one none of whose files is in the installed list
     * or on the disk, an optional (default 0) one that misses any file, and
     * an optional one that needs a package left out.  They stay out: a
     * default one counts as removed by the owner (pkg install or Software
     * brings it back), so the first check after a fresh install fetches
     * nothing.  Their database entries go (rm 3) with no remove. */
    uint8_t *ghost = p->ghost = kzalloc((size_t)np + 1);
    if (!ghost) return plan_fail(c, -ENOMEM, "out of memory");
    /* only an entry the install staged can be left out: its
     * manifest is the installed release's (installed.json, which the release tool's
     * media carry with the database and feed.json).  An entry from any other
     * release was written by an update for a package it installed (or, before
     * this fix, by an updater that went first), so its package is installed.
     * With neither file the database was not staged (an install that adopted
     * its files): nothing was left out. */
    struct uman *ir = kzalloc(sizeof *ir);
    int ir_ok = 0;
    for (int t = 0; t < 2 && ir && !ir_ok; t++) {
        void *d = 0;
        size_t n = 0;
        if (!vfs_read_all(t ? D_FEED : P_INST, &d, &n, MAN_MAX)) {
            upd_man_free(ir);
            ir_ok = !upd_man_parse(ir, d, n, why, sizeof why);
            kmfree(d);
        }
    }
    for (int j = 0; j < np; j++) {
        if (p->dbi[j] < 0 || p->man[j]->required) continue;
        struct pman *im = p->db.p[p->dbi[j]];
        int staged = 0;
        for (int k = 0; ir_ok && k < ir->npk && !staged; k++)
            staged = !strcmp(ir->pk[k].name, im->name) && !strcmp(ir->pk[k].sha, im->sha);
        if (!staged) continue;
        int have = 0;
        for (int i = 0; i < im->nf; i++) {
            struct vfs_stat sb;
            have += (c->have_list && upd_ufind(c->old.f, c->old.n, im->f[i].path) != 0) || !vfs_lstat(im->f[i].path, &sb);
            if (have && p->man[j]->dflt) break;
        }
        ghost[j] = im->nf && (p->man[j]->dflt ? !have : have < im->nf);
    }
    if (ir) { upd_man_free(ir); kmfree(ir); }
    for (int more = 1, pass = 0; more && pass < 64; pass++) {
        more = 0;
        for (int j = 0; j < np; j++) {
            if (ghost[j] || p->dbi[j] < 0 || p->man[j]->required || p->man[j]->dflt) continue;
            for (int d = 0; d < p->man[j]->ndep && !ghost[j]; d++) {
                int ok, k = dep_resolve(c, p, p->man[j]->deps[d], &ok);
                if (k >= 0 && k != j && ghost[k]) ghost[j] = 1, more = 1;
            }
        }
    }
    for (int j = 0; j < np; j++) {
        if (!ghost[j]) continue;
        p->present[j] = 0;
        p->rm[p->dbi[j]] = 3;
        p->dbi[j] = -1;
        p->nghost++;
        if (p->man[j]->dflt) st_removed(&p->db.s, p->man[j]->name, 1);
    }
    uint8_t *back = mode == PM_RELEASE ? ghost_back(c, p) : 0;
    /* 3. the want set */
    for (int j = 0; j < np; j++) {
        struct pman *m = p->man[j];
        p->want[j] = p->present[j] || m->required || (m->dflt && !strs_has(p->db.s.removed, p->db.s.nremoved, m->name))
                     || (back && back[j]);
#ifdef UPD_RING3
        if (mode == PM_RELEASE && !adopt_only && !p->want[j] && sw_again_has(m->name)) p->want[j] = 1;
#endif
    }
    kmfree(back);
    for (int i = 0; i < p->nops; i++) {
        int j = rel_index(c, p->ops[i]);
        if (j < 0) {
            ksnprintf(why, sizeof why, "there is no package %s in this build", p->ops[i]);
            return plan_fail(c, -ENOENT, why);
        }
        if (mode == PM_INSTALL) {
            p->want[j] = 1;
            st_removed(&p->db.s, p->ops[i], 0);
            st_bad(&p->db.s, p->ops[i], "", 0);
        } else if (mode == PM_REMOVE) {
            if (p->man[j]->required) {
                ksnprintf(why, sizeof why, "%s is part of the base system and cannot be removed", p->ops[i]);
                return plan_fail(c, -EPERM, why);
            }
            if (!p->present[j]) {
                ksnprintf(why, sizeof why, "%s is not installed", p->ops[i]);
                return plan_fail(c, -ENOENT, why);
            }
#ifdef UPD_RING3
            char who[96] = "";                 /* programs of the owner's from the Catalog use its libraries */
            if (apk_needs_part(p->ops[i], who, sizeof who) > 0) {
                ksnprintf(why, sizeof why, "%s is needed by %s", p->ops[i], who[0] ? who : "programs from the catalog");
                return plan_fail(c, -ENOTEMPTY, why);
            }
#endif
            p->want[j] = 0;
            st_removed(&p->db.s, p->ops[i], 1);
        }
    }
    /* 4. dependencies (closure), and who needs what the owner removes */
    for (int pass = 0, more = 1; more && pass < 64; pass++) {
        more = 0;
        for (int j = 0; j < np; j++) {
            if (!p->want[j]) continue;
            for (int d = 0; d < p->man[j]->ndep; d++) {
                int ok, k = dep_resolve(c, p, p->man[j]->deps[d], &ok);
                if (k < 0 || !ok) continue;
                if (!p->want[k]) {
                    if (mode == PM_REMOVE && is_op(p, c->m.pk[k].name)) {
                        ksnprintf(why, sizeof why, "%s is needed by %s (remove that too)", c->m.pk[k].name, p->man[j]->name);
                        return plan_fail(c, -ENOTEMPTY, why);
                    }
                    p->want[k] = 1;
                    more = 1;
                }
            }
        }
    }
    /* 5. actions */
    for (int j = 0; j < np; j++) {
        struct pman *m = p->man[j];
        if (!p->want[j]) continue;
        int skip = st_is_bad(&p->db.s, m->name, m->version) && !(mode == PM_INSTALL && is_op(p, m->name));
        for (int d = 0; d < m->ndep && !skip; d++) {
            int ok;
            dep_resolve(c, p, m->deps[d], &ok);
            if (!ok) {
                if (!c->automatic) klog(KLOG_WARN, "pkg: FAILED %s: it needs %s, which build %s does not satisfy",
                                           m->name, m->deps[d], c->m.build);
                skip = 1;
            }
        }
        if (skip) p->act[j] = A_SKIP;
    }
    /* 6. files: what to write */
    /* the updater's package (its files can be newer than the old release's
     * list after it went first): every one of its files is checked on the
     * disk, not only the updater binary (app-software's .desktop
     * changed alone and the updater went first on every run) */
    uint8_t *upk = kzalloc((size_t)np + 1);
    if (!upk) return plan_fail(c, -ENOMEM, "out of memory");
    for (int i = 0; i < c->m.n; i++)
        if (c->m.f[i].pkg >= 0 && c->m.f[i].pkg < np && upd_is_updater_file(c->m.f[i].path)) upk[c->m.f[i].pkg] = 1;
    for (int j = 0; j < np; j++) if (c->m.pk[j].first) upk[j] = 1;
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i], *o;
        f->chg = 0;
        if (upd_is_home(f->path)) continue;
        if (f->pkg >= 0 && (!p->want[f->pkg] || p->act[f->pkg] == A_SKIP)) continue;
        if (f->kind == K_RELEASE && mode != PM_RELEASE) continue;
        o = c->have_list ? upd_ufind(c->old.f, c->old.n, f->path) : 0;
        /* the updater package may have gone first (its files
         * are new while the list is still the old release's): the disk says */
        /* a file the list does not name is checked on the disk too
         * (a fresh install's list names its medium's files only) */
        if (c->have_list && !(f->pkg >= 0 && f->pkg < np && upk[f->pkg]) && !upd_is_updater_file(f->path) && o)
            f->chg = !o || o->size != f->size || strcmp(o->sha, f->sha);
        else {
            char h[65];
            uint64_t sz;
            f->chg = upd_hash_file(f->path, h, &sz) || sz != f->size || strcmp(h, f->sha);
        }
        if (!f->chg) continue;
        p->nfchg++;
        p->bytes += upd_xfer_here(c, f);           /* what it should take to fetch */
        if (f->pkg >= 0) p->touched[f->pkg] = 1;
        if (f->kind == K_KERNEL) p->kernel_chg = 1;
        if (f->kind == K_KERNEL || f->kind == K_BOOT) p->boot_chg = 1;
    }
    kmfree(upk);
    for (int j = 0; j < np; j++) {
        if (!p->want[j] || p->act[j] == A_SKIP) continue;
        if (!p->present[j]) p->act[j] = A_INSTALL;
        else if (p->touched[j] || (p->dbi[j] >= 0 && strcmp(p->db.p[p->dbi[j]]->sha, p->man[j]->sha))) p->act[j] = A_UPDATE;
        if (p->act[j] == A_INSTALL || p->act[j] == A_UPDATE) p->npchg++;
    }
    /* 7. installed packages that go: not wanted, or no longer in the release */
    for (int d = 0; d < p->db.n; d++) {
        int j = rel_index(c, p->db.p[d]->name);
        if (p->rm[d] == 3) {      /* left out by the install: wanted again (pkg install, a dependency) is an install */
            if (j >= 0 && p->want[j]) p->rm[d] = 0;
            continue;
        }
        if (j < 0 ? mode == PM_RELEASE : !p->want[j]) { p->rm[d] = 1; p->nprm++; }
    }
    if (p->nghost) {
        char names[160];
        size_t o = 0;
        names[0] = 0;
        for (int j = 0; j < np; j++)
            if (ghost[j] && o + 50 < sizeof names) o += (size_t)ksnprintf(names + o, sizeof names - o, "%s%s", o ? " " : "", c->m.pk[j].name);
        klog(KLOG_NOTICE, "pkg: %d packages the install left out stay out: %s%s", p->nghost, names,
             o + 50 >= sizeof names ? " ..." : "");
    }

    /* 8. files: what to remove (the old list's files the wanted set lacks) */
    for (int k = 0; c->have_list && k < c->old.n; k++) {
        struct ufile *o = &c->old.f[k];
        o->gone = 0;
        if (upd_is_home(o->path) || !strcmp(o->path, P_CONF) || !upd_path_ok(o->path)) continue;
        /* never the updater's own state (an install listed the
         * package database its medium carried) */
        if (!strncmp(o->path, D_ROOT "/", sizeof D_ROOT) || !strncmp(o->path, P_VAR "/", sizeof P_VAR)) continue;
        struct ufile *f = upd_ufind(c->m.f, c->m.n, o->path);
        int gone;
        if (!f) gone = mode == PM_RELEASE;
        /* only an installed package's files go; one the install left
         * out may have a file on the disk (its launcher), which stays */
        else gone = f->pkg >= 0 && !p->want[f->pkg] && p->dbi[f->pkg] >= 0;
        if (gone) {               /* a skipped package keeps its installed files */
            for (int d = 0; d < p->db.n; d++) {
                int j = rel_index(c, p->db.p[d]->name);
                if (j >= 0 && p->act[j] == A_SKIP && p->want[j] && pman_file(p->db.p[d], o->path)) gone = 0;
            }
        }
        if (gone) { o->gone = G_GONE; p->nrmf++; }
    }
#ifdef UPD_RING3
    if (mode == PM_RELEASE) offer_make(c, p);       /* the whole release, for Software's Updates page */
#endif
    /* the updater first.  When the updater package changes
     * along with anything else, this run installs only it; the core's
     * dispatcher (updmod.c) then starts the new updater, which does the rest
     * (one run, one update for the owner).  So an old updater never has to
     * take a release it was not made for. */
    /* not when going back: the older updater would do the rest, and it knows less than this one.  Its
     * program goes last then (p->late).  Nor does a stopped run begin anew */
    if (mode == PM_RELEASE && BACK(c))
        for (int i = 0; i < c->m.n; i++)
            if (c->m.f[i].chg && !strcmp(c->m.f[i].path, "/usr/bin/dv-software")) p->late = &c->m.f[i];
    if (mode == PM_RELEASE && !adopt_only && !BACK(c) && !RESUME(c)) {
        int j0 = -1, other = p->nprm || p->nrmf;
        for (int j = 0; j < np; j++)
            if (p->act[j] == A_INSTALL || p->act[j] == A_UPDATE) {
                int up = c->m.pk[j].first;
                for (int i = 0; i < c->m.n && !up; i++) up = c->m.f[i].pkg == j && upd_is_updater_file(c->m.f[i].path);
                if (up) j0 = j;
                else other = 1;
            }
        for (int i = 0; i < c->m.n && j0 >= 0 && !other; i++)
            if (c->m.f[i].chg && c->m.f[i].pkg != j0 && c->m.f[i].kind != K_RELEASE) other = 1;
        if (j0 >= 0 && other) {
            for (int j = 0; j < np; j++) if (j != j0 && (p->act[j] == A_INSTALL || p->act[j] == A_UPDATE)) p->act[j] = A_NONE;
            for (int d = 0; d < p->db.n; d++) if (p->rm[d] != 3) p->rm[d] = 0;
            for (int k = 0; k < c->old.n; k++) c->old.f[k].gone = 0;
            p->nfchg = 0;
            p->bytes = 0;
            p->kernel_chg = p->boot_chg = 0;
            for (int i = 0; i < c->m.n; i++) {
                struct ufile *f = &c->m.f[i];
                if (!f->chg) continue;
                if (f->pkg != j0) {
                    c->rest_wire += upd_xfer_here(c, f);     /* the bar and the amounts are the whole update's */
                    c->rest_size += f->size;
                    f->chg = 0;
                    continue;
                }
                p->nfchg++;
                p->bytes += upd_xfer_here(c, f);
            }
            p->npchg = 1;
            p->nprm = p->nrmf = 0;
            p->first_only = 1;
            p->first_j = j0;
            c->first_only = 1;
            klog(KLOG_NOTICE, "pkg: the updater first: %s %s alone, then the new updater does the rest of build %s",
                 c->m.pk[j0].name, c->m.pk[j0].version, c->m.build);
        }
    }
    /* 9. the order: dependencies first */
    int no = 0;
    uint8_t *placed = kzalloc((size_t)np + 1);
    if (!placed) return plan_fail(c, -ENOMEM, "out of memory");
    for (int pass = 0; no < np && pass <= np; pass++)
        for (int j = 0; j < np; j++) {
            if (placed[j]) continue;
            int ready = 1;
            for (int d = 0; d < p->man[j]->ndep && ready && pass < np; d++) {
                int ok, k = dep_resolve(c, p, p->man[j]->deps[d], &ok);
                if (k >= 0 && k != j && !placed[k]) ready = 0;
            }
            if (ready) { placed[j] = 1; p->order[no++] = j; }
        }
    kmfree(placed);
    return 0;
}

/* ================================================================ check */
static void plan_lines(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    char line[200];
    for (int k = 0; k < p->np; k++) {
        int j = p->order[k];
        struct pman *m = p->man[j];
        /* no versions here: they are release numbers (r<N>), and the owner reads Build N */
        if (p->act[j] == A_INSTALL)
            ksnprintf(line, sizeof line, "  + %s (%s): new", m->name, m->kind);
        else if (p->act[j] == A_UPDATE)
            ksnprintf(line, sizeof line, "  ~ %s (%s): changed", m->name, m->kind);
        else if (p->act[j] == A_SKIP && p->touched[j])
            ksnprintf(line, sizeof line, "  ! %s: skipped (it failed before, or a dependency is missing)", m->name);
        else continue;
        upd_say(c, line);
    }
    for (int d = 0; d < p->db.n; d++)
        if (p->rm[d] == 1) {
            ksnprintf(line, sizeof line, "  - %s: removed", p->db.p[d]->name);
            upd_say(c, line);
        }
}

static int adopt_write(struct uctx *c);

int pkg_check(struct uctx *c)
{
    struct upd_status *st = upd_sp();
    char line[256], b[24], bl[48];
    st->pkg_mode = 1;
    st->release = c->m.release;
    int rc = plan_build(c, PM_RELEASE, 0, 0);
    if (rc) return upd_fail(c, rc);
    struct pkg_plan *p = c->plan;
    st->npkg_changed = p->npchg + p->nprm;
    if (!p->nfchg && !p->nrmf && !p->nprm) {
        if (p->adopt || p->npchg || p->nghost) adopt_write(c);   /* the database (migration from r4, or manifests only) */
        st->nfiles = 0;
        st->bytes = 0;
        ksnprintf(line, sizeof line, "DeviOS %s is up to date.", upd_blabel(bl, sizeof bl, c->inst, st->number, UPD_POINT(st)));
        upd_say(c, line);
        upd_stage(st->restart || st->core_pending ? UPD_RESTART : UPD_UPTODATE, 100, "Up to date");
#ifdef UPD_RING3
        sw_offer_drop();
#endif
        return 0;
    }
#ifdef UPD_RING3
    if (p->adopt && !p->first_only && !strcmp(c->m.build, c->inst)) {      /* the lists are there while the rest comes */
        p->part = 1;
        adopt_write(c);
        p->part = 0;
    }
    if (!c->back) offer_save(c);
#endif
    st->nfiles = p->nfchg;
    st->bytes = p->bytes;
    klog(KLOG_NOTICE, "update: available %s files %d fetch %llu", c->m.build, p->nfchg, (unsigned long long)p->bytes);
    upd_mb(p->bytes, b, sizeof b);
    ksnprintf(line, sizeof line, "DeviOS %s (built %s) is available: %d package%s change, %d files, %s to download.",
              upd_blabel(bl, sizeof bl, c->m.build, c->m.number, c->m.point), c->m.built[0] ? c->m.built : "?", p->npchg + p->nprm,
              p->npchg + p->nprm == 1 ? "" : "s", p->nfchg, b);
    upd_say(c, line);
    plan_lines(c);
#ifdef UPD_RING3
    char lw[96];
    if (p->kernel_chg && core_live(c, lw, sizeof lw)) upd_say(c, "  The core changes while the computer runs: no restart.");
    else
#endif
    if (p->kernel_chg) upd_say(c, "  The core changes: it starts when you restart (Restart to finish).");
    for (char *s = c->m.notes; s && *s; ) {
        char *e = strchr(s, '\n');
        ksnprintf(line, sizeof line, "  * %.*s", e ? (int)(e - s) : (int)strlen(s), s);
        upd_say(c, line);
        s = e ? e + 1 : 0;
    }
#ifdef UPD_RING3
    /* a restart is still due: that is what the owner has to know, not that the build they left is on offer (after going back
     * "Update now" stood where "Restart now" had been) */
    if (st->core_pending || (st->restart == 1 && (!strcmp(st->skip, c->m.build) || sw_stay_leaves(&c->m)))) upd_stage(UPD_RESTART, 100, "Restart to finish");
    else
#endif
    upd_stage(UPD_AVAILABLE, 0, "An update is available");
    return 1;
}

/* ================================================================ apply */
static void pdir_of(const char *name, char *out, size_t cap) { ksnprintf(out, cap, D_PREV "/%s", name); }

/* the owner of an installed path (an installed package's name), "_files" if none */
static const char *owner_of(struct pkg_plan *p, const char *path)
{
    for (int d = 0; d < p->db.n; d++) if (pman_file(p->db.p[d], path)) return p->db.p[d]->name;
    return "_files";
}

/* start the rollback copy of a package (once per run): it replaces the
 * copy an earlier change left */
static int boot_new(struct uctx *c);
#ifdef UPD_RING3
static int upd_resuming;           /* pkg_apply goes on where a power cut stopped it */
static int core_run;               /* the release of the core that runs, 0: not known (sw_core_version) */
#define CORE_COMP 186              /* from this core on a new dv-compositor may take over while it runs */
#endif
static int prev_begin(struct pkg_plan *p, const char *name, struct pman *old)
{
    char d[160], f[200];
#ifdef UPD_RING3
    char line[120];
#endif
    for (int i = 0; i < p->nbegun; i++) if (!strcmp(p->begun[i], name)) return 0;
    if (p->nbegun < 96) strlcpy(p->begun[p->nbegun++], name, 48);
    pdir_of(name, d, sizeof d);
#ifdef UPD_RING3
    if (upd_resuming) {            /* the stopped run began it: what it moved there is the only old copy */
        struct vfs_stat sb;
        ksnprintf(f, sizeof f, "%s/new", d);
        if (!vfs_stat(f, &sb)) return 0;
        ksnprintf(f, sizeof f, "%s/manifest.json", d);
        struct pman *was = pman_read(f, line, sizeof line);
        if (was) { pman_free(was); return 0; }
    } else
#endif
    upd_rm_tree(d);
    ksnprintf(f, sizeof f, "%s/files", d);
    int rc = vfs_mkdir_p(f, 0755);
    if (rc) return rc;
    ksnprintf(f, sizeof f, "%s/manifest.json", d);
    if (old) rc = vfs_write_all(f, old->raw, old->rawn);
    else if (strcmp(name, "_files")) {
        ksnprintf(f, sizeof f, "%s/new", d);
        rc = vfs_write_all(f, "", 0);
    }
    return rc;
}

/* move path into previous/<name>/files<path>: 0 moved, 1 nothing there */
static int prev_save(const char *name, const char *path)
{
    struct vfs_stat sb;
    char *d;
    if (vfs_lstat(path, &sb)) return 1;
    d = kmalloc(VFS_PATH_MAX);
    if (!d) return -ENOMEM;
    ksnprintf(d, VFS_PATH_MAX, D_PREV "/%s/files%s", name, path);
#ifdef UPD_RING3
    if (upd_resuming && !vfs_lstat(d, &sb)) { kmfree(d); return 0; }      /* the old one is there; this is a half new one */
#endif
    int rc = upd_mkparent(d);
    if (!rc) rc = vfs_rename(path, d);
    kmfree(d);
    return rc;
}

static void added_line(const char *root, const char *name, const char *path)
{
    char f[160];
    void *d = 0;
    size_t n = 0;
    ksnprintf(f, sizeof f, "%s/%s/added", root, name);
    vfs_read_all(f, &d, &n, 4u << 20);
    char *b = kmalloc(n + strlen(path) + 2);
    if (b) {
        if (n) memcpy(b, d, n);
        memcpy(b + n, path, strlen(path));
        b[n + strlen(path)] = '\n';
        vfs_write_all(f, b, n + strlen(path) + 1);
        kmfree(b);
    }
    kmfree(d);
}


static void prev_added(const char *name, const char *path) { added_line(D_PREV, name, path); }

/* rb_swap -- going back to the previous release keeps the one it leaves, in the
 * same form, under next/, which becomes previous/ at the end: the rollback can be undone.  A
 * file that is taken out moves there; one that the left release did not have is listed as added.
 * Each step is a rename, so a run that was interrupted goes on where it stopped. */
static int rb_swap;
static int next_take(const char *name, const char *path, int comes_back)
{
    struct vfs_stat sb;
    char *d = kmalloc(VFS_PATH_MAX);
    if (!d) return -ENOMEM;
    ksnprintf(d, VFS_PATH_MAX, D_NEXT "/%s/files%s", name, path);
    int rc = 0;
    if (vfs_lstat(path, &sb)) {
        if (comes_back && vfs_lstat(d, &sb)) added_line(D_NEXT, name, path);
    } else if (!S_ISDIR(sb.mode)) {
        rc = upd_mkparent(d);
        if (!rc) rc = vfs_rename(path, d);
    }
    kmfree(d);
    return rc;
}

/* is the file at path a program? A script ("#!") or an ELF
 * executable: ET_EXEC, or ET_DYN with a PT_INTERP (a PIE; shared libraries
 * have none).  Package files outside /bin, /sbin and /usr/bin (Alpine's
 * /usr/lib/firefox/firefox, ld-musl's programs) need their x bits. */
static int pkg_is_program(const char *path)
{
    uint8_t h[1024];
    int err = 0, prog = 0;
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &err);
    if (!f) return 0;
    ssize_t n = vfs_pread(f, h, sizeof h, 0);
    vfs_close(f);
    if (n >= 2 && h[0] == '#' && h[1] == '!') return 1;
    if (n < 64 || h[0] != 0x7f || h[1] != 'E' || h[2] != 'L' || h[3] != 'F' || h[4] != 2) return 0;
    uint16_t type = (uint16_t)(h[16] | h[17] << 8), phent = (uint16_t)(h[54] | h[55] << 8), phnum = (uint16_t)(h[56] | h[57] << 8);
    uint64_t phoff = 0;
    for (int i = 7; i >= 0; i--) phoff = phoff << 8 | h[32 + i];
    if (type == 2) return 1;
    if (type != 3 || phent < 56) return 0;
    for (uint32_t i = 0; i < phnum; i++) {
        uint64_t o = phoff + (uint64_t)i * phent;
        if (o + 4 > (uint64_t)n) break;
        if ((h[o] | h[o + 1] << 8 | h[o + 2] << 16 | (uint32_t)h[o + 3] << 24) == 3) { prog = 1; break; }
    }
    return prog;
}

/* one release file from the download cache onto the disk */
static int put_one(struct uctx *c, const char *pkgname, struct ufile *f, int *kept)
{
    char cp[128], h[65], *tmp;
    uint64_t sz;
    if (upd_is_conf(f->path) && !upd_hash_file(f->path, h, &sz)) {
        struct ufile *o = c->have_list ? upd_ufind(c->old.f, c->old.n, f->path) : 0;
        if (!o || strcmp(o->sha, h)) {
            klog(KLOG_INFO, "update: kept your %s", f->path);
            if (kept) (*kept)++;
            return 1;
        }
    }
    /* copied from the cache in 1 MiB steps and hashed on the
     * way (no whole file in memory); what does not match is not put */
    upd_cache_path(cp, sizeof cp, f->sha, 0);
    tmp = kmalloc(VFS_PATH_MAX);
    const char *sl = strrchr(f->path, '/');
    if (!tmp) return -ENOMEM;
    ksnprintf(tmp, VFS_PATH_MAX, "%.*s/.%s.upd", (int)(sl - f->path), f->path, sl + 1);
    int rc = upd_mkparent(f->path);
    if (!rc && (rc = upd_copy_hashed(cp, tmp, h, &sz)) == -ENOENT) {
        ksnprintf(c->why, sizeof c->why, "the download of %.80s is gone (%s)", f->path, kstrerror(rc));
        kmfree(tmp);
        return rc;
    }
    if (!rc && (sz != f->size || strcmp(h, f->sha))) {
        vfs_unlink(tmp);
        kmfree(tmp);
        ksnprintf(c->why, sizeof c->why, "the download of %.80s changed on the disk", f->path);
        return -EIO;
    }
    if (!rc) {
        const char *x = f->path;
        uint32_t mode = !strncmp(x, "/bin/", 5) || !strncmp(x, "/sbin/", 6) || !strncmp(x, "/usr/bin/", 9) ? 0755 : 0644;
        if (mode != 0755 && pkg_is_program(tmp)) mode = 0755;   /* Alpine's /usr/lib/firefox/firefox */
        struct vfs_stat was;
        if (mode != 0755 && !vfs_lstat(x, &was) && S_ISREG(was.mode) && (was.mode & 0777) && !(was.mode & 077)) mode = 0600;    /* a private file stays private */
        vfs_chmod(tmp, mode);
        int r = prev_save(pkgname, f->path);
        if (r < 0) rc = r;
        else if (!(rc = vfs_rename(tmp, f->path)) && r == 1) prev_added(pkgname, f->path);
    }
    if (rc) {
        vfs_unlink(tmp);
        ksnprintf(c->why, sizeof c->why, "cannot write %.100s (%s)", f->path, kstrerror(rc));
    }
    kmfree(tmp);
    return rc;
}

/* put a package's previous files back (a failure, or pkg rollback) */
static int prev_restore_files(const char *name)
{
    char *src = kmalloc(VFS_PATH_MAX), *names = 0;
    void *d;
    size_t n;
    int rc = src ? 0 : -ENOMEM;
    if (rc) return rc;
    ksnprintf(src, VFS_PATH_MAX, D_PREV "/%s/added", name);
    if (!vfs_read_all(src, &d, &n, 4u << 20)) {
        for (char *s = d; s && *s; ) {
            char *e = strchr(s, '\n');
            if (e) *e = 0;
            if (*s == '/' && (!rb_swap || next_take(name, s, 0))) vfs_unlink(s);
            s = e ? e + 1 : 0;
        }
        kmfree(d);
        vfs_unlink(src);
    }
    /* files/<path> back to <path>: walk the tree */
    struct { char rel[256]; } *stk = kmalloc(sizeof *stk * 33);
    int sp = 0;
    if (!stk) { kmfree(src); return -ENOMEM; }
    stk[sp++].rel[0] = 0;
    while (sp && !rc) {
        char rel[256];
        strlcpy(rel, stk[--sp].rel, sizeof rel);
        ksnprintf(src, VFS_PATH_MAX, D_PREV "/%s/files%s", name, rel);
        int cnt = upd_dir_names(src, &names);
        if (cnt < 0) continue;
        char *s = names;
        for (int i = 0; i < cnt && !rc; i++, s += strlen(s) + 1) {
            char sub[256], from[VFS_PATH_MAX];
            struct vfs_stat sb;
            ksnprintf(sub, sizeof sub, "%s/%s", rel, s);
            ksnprintf(from, sizeof from, D_PREV "/%s/files%s", name, sub);
            if (vfs_lstat(from, &sb)) continue;
            if (S_ISDIR(sb.mode)) {
                if (sp < 32) strlcpy(stk[sp++].rel, sub, sizeof stk[0].rel);
                continue;
            }
            if (!(rc = upd_mkparent(sub))) {
                struct vfs_stat db;
                if (!vfs_lstat(sub, &db) && S_ISDIR(db.mode)) upd_rm_tree(sub);
                if (rb_swap) rc = next_take(name, sub, 1);
                if (!rc) rc = vfs_rename(from, sub);
            }
        }
        kmfree(names);
        names = 0;
    }
    kmfree(stk);
    kmfree(src);
    return rc;
}

/* ---- the kinds */
/* Changed modules reload only once the run is over: the loader checks each
 * .ko against the signed manifest of the installed build (installed.json),
 * which the run writes at its end.  kind_module queues, mods_reload runs. */
#define MODQ_MAX 40                  /* every add-on of a release that changed them all (29 packages of them) */
static struct { char path[160], name[48], from[16], to[16]; } modq[MODQ_MAX + 1];     /* the last one: room to swap */
static char live_why[96];         /* why the core's patch did not go in, for Software */
static int nmodq;

static void kind_module(struct pkg_plan *p, struct pman *m, const char *oldver)
{
    for (int i = 0; i < m->nf; i++) {
        const char *x = m->f[i].path;
        size_t l = strlen(x);
        if (strncmp(x, "/lib/modules/", 13) || l < 4 || strcmp(x + l - 3, ".ko")) continue;
        if (upd_is_updater_file(x)) continue;   /* updmod.c starts the new updater itself */
        if (nmodq >= MODQ_MAX) { klog(KLOG_WARN, "pkg: %s: too many modules changed at once; %s loads at the next boot", m->name, x); continue; }
        strlcpy(modq[nmodq].path, x, sizeof modq[0].path);
        strlcpy(modq[nmodq].name, m->name, sizeof modq[0].name);
        strlcpy(modq[nmodq].from, oldver[0] ? oldver : "none", sizeof modq[0].from);
        strlcpy(modq[nmodq].to, m->version, sizeof modq[0].to);
        nmodq++;
    }
    (void)p;
}

static int mods_wait;             /* they are a new core's, which waits for a restart: no live patches */
static int mods_back;             /* a rollback puts older ones back */
static void mods_reload(void)
{
    /* the loader's trust cache still holds the installed.json read at boot (or at the last
     * update); pkg_apply wrote the new one itself, so it must be read again: without this the
     * new .ko is refused ("its SHA-256 is not the one in the signed manifest"). Always: a
     * changed module that is not loaded now (Wi-Fi before it is switched on) is loaded later
     * and must be checked against the new manifest too */
    upd_trust_reset();
#ifdef UPD_RING3
    /* the live patcher first: a new version of it patches the others */
    for (int i = 1; i < nmodq; i++)
        if (!strcmp(strrchr(modq[i].path, '/'), "/livepatch.ko")) { modq[MODQ_MAX] = modq[0]; modq[0] = modq[i]; modq[i] = modq[MODQ_MAX]; }
    for (int i = 0; i < nmodq && !mods_wait; i++) {
        const char *x = modq[i].path;
        char what[96];
        ksnprintf(what, sizeof what, "%s %s -> %s", modq[i].name, modq[i].from, modq[i].to);
        int lx = !strcmp(strrchr(x, '/'), "/linux.ko") && sw_lx_before && sw_lx_after;
        if (lx) sw_lx_before();
        int r = sw_live_module(x, what, mods_back);
        if (lx) sw_lx_after(r);
        if (r) wait_add('m', strrchr(x, '/') + 1, modq[i].from, modq[i].to, modq[i].name, r == -EBUSY ? "in use" : "");
    }
    if (!mods_wait) nmodq = 0;
#endif
    for (int i = 0; i < nmodq; i++) {
        const char *x = modq[i].path;
        if (mod_update_hook) {
            klog(KLOG_NOTICE, "pkg: module %s %s -> %s: %s %s", modq[i].name, modq[i].from, modq[i].to,
                 mods_wait ? "for the next start, with its core:" : "reloading", x);
            int r = mod_update_hook(x);
            if (r) klog(KLOG_WARN, "pkg: %s: the module loader said %d for %s", modq[i].name, r, x);
#ifdef UPD_RING3
            if (r) wait_add('m', strrchr(x, '/') + 1, modq[i].from, modq[i].to, modq[i].name, r == -EBUSY ? "in use" : "");
#endif
        } else {
            const char *b = strrchr(x, '/') + 1;
            klog(KLOG_NOTICE, "module: reload %.*s %s -> %s state cold pause 0 ms (stub: no module loader in this core)",
                 (int)(strlen(b) - 3), b, modq[i].from, modq[i].to);
        }
    }
    nmodq = 0;
}

/* a program package with a launcher (pkg-shell's dvshell.desktop):
 * its app starts again if it runs, so a new dv-shell takes over at once
 * (the kernel hands the desktop to the new one; no restart of DeviOS) */
static void kind_program(struct pman *m, const char *oldver)
{
    static const char pre[] = "/usr/share/applications/";
    for (int i = 0; i < m->nf; i++) {
        const char *p = m->f[i].path;
        size_t l = strlen(p), k = sizeof pre - 1;
        char id[32];
        if (l <= k + 8 || strncmp(p, pre, k) || strcmp(p + l - 8, ".desktop") || l - k - 8 >= sizeof id) continue;
        memcpy(id, p + k, l - k - 8);
        id[l - k - 8] = 0;
#ifdef UPD_RING3
        /* a core before r186 ends on the Recovery screen when a new dv-compositor takes over (the running
         * core counts, not the one that is installed) */
        int old = !strcmp(id, "dvcomp") && core_run < CORE_COMP;
        if (old) klog(KLOG_NOTICE, "update: dv-compositor %s -> %s waits for the restart (the core that runs is %s%d)", oldver,
                      m->version, core_run ? "r" : "not known: ", core_run);
        int r = old ? -EBUSY : sw_apps_now() ? sw_apps_restart(id, oldver, m->version) : session_app_restart(id, oldver, m->version);
        if (r == 1) continue;                    /* auto-update: it has unsaved work: it restarts once that is saved (sw_apps_tick) */
#else
        int r = session_app_restart ? session_app_restart(id, oldver, m->version) : 0;
#endif
        if (r == -EBUSY) {
            /* dv-compositor (pkg-compositor) is not restarted under
             * running Wayland programs; the new one comes with the restart, which
             * is offered like a core's (never forced) */
            struct upd_status *st = upd_sp();
#ifdef UPD_RING3
            if (old) st->restart = 1;
            else if (st->restart != 1) st->restart = 2;   /* only the desktop program waits, for a moment with no window open */
            klog(KLOG_NOTICE, "pkg: %s %s: %s keeps running until no window is open", m->name, m->version, id);
            wait_app(id, 1);
            wait_add('a', id, oldver, m->version, m->name, m->summary);   /* Software says why, offers to finish */
#else
            st->restart = 1;
            klog(KLOG_NOTICE, "pkg: %s %s: %s keeps running until the restart (offered)", m->name, m->version, id);
#endif
        }
#ifdef UPD_RING3
        else if (!r) wait_app(id, 0);                /* an older new one may have waited: it runs now */
#endif
    }
}

static void kind_app(struct pman *m, const char *oldver)
{
    if (!m->app_id[0]) return;
#ifdef UPD_RING3
    if (sw_apps_now()) { sw_apps_restart(m->app_id, oldver, m->version); return; }   /* auto-update: not while it has unsaved work */
#endif
    if (session_app_restart) session_app_restart(m->app_id, oldver, m->version);
    else
        klog(KLOG_NOTICE, "app: restart %s %s -> %s windows 0 restored 0 in 0 ms (stub: no session manager yet; "
             "built-in apps take the new files when they next open them)", m->app_id, oldver[0] ? oldver : "none", m->version);
}

/* a release's install, file by file, for the update notification
 * (update_progress.h); installs from the Software pages are not reported */
static int upr_on;
static uint64_t upr_fdone, upr_ftotal;

/* 0 applied live, else the core waits for the restart */
/* the core
 * package of the release then waits for a restart */
static int kind_patch(struct uctx *c, struct pman *m)
{
    char why[160];
    int r = 0, any = 0;
    if (!c->plan->kernel_chg) {      /* a fresh install (or r4's updater) wrote this release's core whole */
        klog(KLOG_NOTICE, "pkg: %s %s: this release's core is the one on the drive; nothing to patch", m->name,
             m->version);
        return 0;
    }
    for (int i = 0; i < m->nf && r >= 0; i++) {
        const char *x = m->f[i].path;
        size_t l = strlen(x);
        if (l < 6 || strcmp(x + l - 5, ".dvlp") || !strncmp(x, "/boot/patch/", 12)) continue;      /* those: an add-on's each */
        any = 1;
        if (!livepatch_apply_path) {
            klog(KLOG_NOTICE, "livepatch: FAILED %s: no live patcher in this core (stub); the core waits for a restart",
                 m->version);
            return -ENOSYS;
        }
        why[0] = 0;
        if (upr_on) upr(UPR_CORE, 0, 0, "Applying the core patch");
        int k = livepatch_apply_path(x, 1 | 4, why, sizeof why);   /* trusted: checked against the signed release; 4: now or not at all */
        if (k < 0) {
            ksnprintf(c->why, sizeof c->why, "the live patch %s did not apply (%s)", x, why[0] ? why : kstrerror(k));
            klog(KLOG_WARN, "pkg: %s; the new core waits for a restart", c->why);       /* it was lost */
#ifdef UPD_RING3
            sw_live_plain(why, live_why, sizeof live_why);
#endif
            return k;
        }
        if (k > r) r = k;
    }
    return any ? r : -ENOENT;
}

static void apps_changed(void)
{
    if (session_apps_changed) session_apps_changed();
}

/* a program the package left unchanged keeps its old mode; drives
 * written by the installers have every file 0644, and since
 * dvsh is a ring-3 program it execs /usr/bin's files by their mode */
static void exec_fix(const char *x)
{
    struct vfs_stat st;
    if (strncmp(x, "/bin/", 5) && strncmp(x, "/sbin/", 6) && strncmp(x, "/usr/bin/", 9)) return;
    if (vfs_stat(x, &st) || !S_ISREG(st.mode) || (st.mode & 0111)) return;
    if (!vfs_chmod(x, 0755)) klog(KLOG_INFO, "pkg: %s made executable", x);
}

/* write one package (its changed files) and do what its kind needs */
static int apply_pkg(struct uctx *c, int j, int *kept)
{
    struct pkg_plan *p = c->plan;
    struct pman *m = p->man[j], *old = p->dbi[j] >= 0 ? p->db.p[p->dbi[j]] : 0;
    const char *oldver = old ? old->version : "";
    int rc = 0, wrote = 0;
    for (int i = 0; i < m->nf && !rc; i++) {
        struct ufile *f = upd_ufind(c->m.f, c->m.n, m->f[i].path);
        if (f && f->chg != F_CHG) exec_fix(f->path);
        if (!f || f->chg != F_CHG || f == p->late) continue;
        if (!wrote && (rc = prev_begin(p, m->name, old))) {
            ksnprintf(c->why, sizeof c->why, "cannot keep the previous version of %s (%s)", m->name, kstrerror(rc));
            break;
        }
        wrote++;
        int r = put_one(c, m->name, f, kept);
        if (r < 0) rc = r;
        else f->chg = F_DONE;
        if (upr_on && r >= 0) upr(UPR_INSTALL, ++upr_fdone, upr_ftotal, m->name);
    }
    if (!rc && (wrote || RESUME(c)) && m->kc == KC_CORE && p->boot_chg) {
        upd_stage(UPD_APPLYING, 90, BACK(c) ? "Writing the core and the boot code" : "Writing the new core and boot code");
        if (upr_on) upr(UPR_CORE, 0, 0, BACK(c) ? "Writing the core" : "Writing the new core");
        rc = boot_new(c);
    }
    if (rc) {                    /* this package goes back as it was */
        if (wrote || RESUME(c)) prev_restore_files(m->name);
        for (int i = 0; i < m->nf; i++) {
            struct ufile *f = upd_ufind(c->m.f, c->m.n, m->f[i].path);
            if (f && f->chg == F_DONE) f->chg = F_CHG;
        }
        return rc;
    }
    p->touched[j] = 2;
    if (wrote) {
        if (m->kc == KC_MODULE) kind_module(p, m, oldver);
        else if (p->quiet || (p->late && p->late->pkg == j)) ;       /* with the restart; with the updater itself (late_put) */
        else if (m->kc == KC_APP) kind_app(m, oldver);
        else if (m->kc == KC_PROGRAM) kind_program(m, oldver);
        else if (m->kc == KC_PATCH && !BACK(c) && kind_patch(c, m) >= 0) p->live = 1;
    }
    if (old) klog(KLOG_NOTICE, "pkg: update %s %s -> %s kind %s", m->name, oldver, m->version, m->kind);
    else klog(KLOG_NOTICE, "pkg: install %s %s kind %s", m->name, m->version, m->kind);
    for (int d = 0; d < m->ndep; d++)
        if (!strncmp(m->deps[d], "apk:", 4)) {
            char nm[48];
            size_t l = 0;
            while (m->deps[d][4 + l] && m->deps[d][4 + l] != ' ' && l + 1 < sizeof nm) { nm[l] = m->deps[d][4 + l]; l++; }
            nm[l] = 0;
            apk_want(nm);
        }
    return 0;
}

/* an installed package that goes: its app closes, its module unloads */
static int remove_hooks(struct uctx *c, struct pman *m)
{
    char why[160];
    why[0] = 0;
    if (c->plan->quiet) return 0;      /* nothing that runs is touched; it is gone after the restart */
    if (m->kc == KC_APP && m->app_id[0] && session_app_close && session_app_close(m->app_id, why, sizeof why)) {
        ksnprintf(c->why, sizeof c->why, "%s stays: %s", m->name, why[0] ? why : "its windows did not close");
        return -EBUSY;
    }
#ifdef UPD_RING3
    /* a package that goes because its add-on is a boot driver from this release on (mod-ext4): what runs stays, and
     * its file goes with the start of the new core.  An ext4 drive may be in use, now or at any later update */
    if (m->kc == KC_MODULE && m->mod_name[0] && sw_live_in_boot(m->mod_name)) {
        klog(KLOG_NOTICE, "pkg: %s: %s comes with the core now; the running one stays", m->name, m->mod_name);
        for (int i = 0; i < m->nf; i++)
            if (strstr(m->f[i].path, ".ko")) sw_live_stay(m->mod_name, m->f[i].path);
        return 0;
    }
#endif
    if (m->kc == KC_MODULE && m->mod_name[0] && mod_unload) {
        int r = mod_unload(m->mod_name, why, sizeof why);
        if (r && r != -ENOENT) {
            ksnprintf(c->why, sizeof c->why, "%s stays: %s", m->name, why[0] ? why : "the module is in use");
            return r;
        }
    }
    return 0;
}

/* the installed list after the run: the old one, what was written, less what went */
static int list_save(struct uctx *c)
{
    size_t cap = 64;
    int cnt = 0;
    for (int i = 0; i < c->m.n; i++) if (c->m.f[i].chg == F_DONE) { cap += strlen(c->m.f[i].path) + 96; cnt++; }
    for (int k = 0; k < c->old.n; k++) { cap += strlen(c->old.f[k].path) + 96; cnt++; }
    struct ufile **v = kcalloc((size_t)cnt + 1, sizeof *v);
    char *b = kmalloc(cap);
    if (!v || !b) { kmfree(v); kmfree(b); return -ENOMEM; }
    int n = 0;
    for (int i = 0; i < c->m.n; i++) if (c->m.f[i].chg == F_DONE) v[n++] = &c->m.f[i];
    for (int k = 0; k < c->old.n; k++) {
        struct ufile *o = &c->old.f[k], *f;
        if (o->gone == G_DONE) continue;
        f = upd_ufind(c->m.f, c->m.n, o->path);
        if (f && f->chg == F_DONE) continue;
        /* the updater went first, in the run before this one: the disk has the release's (plan_build looked) */
        if (f && !f->chg && c->plan && c->plan->mode == PM_RELEASE && !c->plan->first_only && upd_is_updater_file(o->path)) o = f;
        v[n++] = o;
    }
    /* sort by path (insertion into the two sorted runs is enough: plain sort) */
    for (int i = 1; i < n; i++) {
        struct ufile *x = v[i];
        int k = i - 1;
        while (k >= 0 && strcmp(v[k]->path, x->path) > 0) { v[k + 1] = v[k]; k--; }
        v[k + 1] = x;
    }
    size_t o = 0;
    for (int i = 0; i < n; i++)
        o += (size_t)ksnprintf(b + o, cap - o, "%s %llu %s\n", v[i]->path, (unsigned long long)v[i]->size, v[i]->sha);
    vfs_mkdir_p(P_VAR, 0755);
    int rc = vfs_write_all(P_LIST, b, o);
    kmfree(v);
    kmfree(b);
    return rc;
}

/* the database after the run */
static int db_save(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    char path[160];
    int rc = vfs_mkdir_p(D_INST, 0755);
    for (int j = 0; j < p->np && !rc; j++) {
        struct pman *m = p->man[j];
        int keep_old = p->fail[j] || p->act[j] == A_SKIP || (p->part && p->act[j] != A_NONE);
        if (!p->want[j] || keep_old) continue;
        /* when the updater went first, only its package is
         * installed; every other entry stays the installed release's (Build
         * 239: the new release's entries, with modules in a new KABI folder,
         * made the new updater call 8 installed packages left out) */
        if (p->first_only && j != p->first_j) continue;
        if (p->act[j] == A_NONE && !(p->adopt && p->present[j]) && p->dbi[j] >= 0 &&
            !strcmp(p->db.p[p->dbi[j]]->sha, m->sha)) continue;
        ksnprintf(path, sizeof path, D_INST "/%s.json", m->name);
        rc = vfs_write_all(path, m->raw, m->rawn);
    }
    for (int d = 0; d < p->db.n; d++)
        if (p->rm[d] == 2 || p->rm[d] == 3) {
            ksnprintf(path, sizeof path, D_INST "/%s.json", p->db.p[d]->name);
            vfs_unlink(path);
        }
    if (rc) return rc;
    /* hidden apps: app packages wanted or not */
    for (int j = 0; j < p->np; j++) {
        struct pman *m = p->man[j];
        if (m->kc != KC_APP || !m->app_id[0]) continue;
        int on = !p->want[j] || (p->act[j] == A_INSTALL && (p->fail[j] || p->part));
        st_hidden(&p->db.s, m->app_id, on);
        ui_app_set_hidden(m->app_id, on);
    }
    if (p->mode == PM_RELEASE && !p->first_only) {      /* the release is not installed yet */
        p->db.s.release = c->m.release;
        int ci = rel_core(c);
        if (ci >= 0 && !p->fail[ci]) {
            if (p->kernel_chg && !p->live) strlcpy(p->db.s.pending, c->m.pk[ci].version, sizeof p->db.s.pending);
            else if (!p->db.s.core[0]) strlcpy(p->db.s.core, c->m.pk[ci].version, sizeof p->db.s.core);
        }
    }
    rc = state_save(&p->db.s);
    struct db fresh;
    db_load(&fresh);
    cache_refresh(&fresh);
    db_free(&fresh);
    return rc;
}

/* the database of a release whose files are all there already */
static int adopt_write(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    int n = 0;
    for (int j = 0; j < p->np; j++) if (p->want[j] && (p->part ? p->act[j] == A_NONE : p->act[j] != A_SKIP)) n++;
    int rc = db_save(c);
    if (!rc && c->m.raw) {
        vfs_write_all(D_FEED, c->m.raw, c->m.rawn);
        vfs_write_all(D_FEEDSIG, c->m.sig, c->m.sign);
    }
    if (p->adopt)
        klog(KLOG_NOTICE, "pkg: adopted %d packages of release r%llu (build %s)", n, (unsigned long long)c->m.release,
             c->m.build);
    return rc;
}

#ifdef UPD_RING3
/* a fresh copy of DeviOS (a virtual machine, a drive just
 * installed) knows no packages: they are taken over from the signed list of
 * the build it has (update.c, adopt_installed), before a newer build is
 * fetched, so Software has its lists from the first check on */
int pkg_known(void)
{
    struct vfs_stat sb;
    return !vfs_stat(D_FEED, &sb);
}

int pkg_adopt(struct uctx *c)
{
    adopt_only = 1;
    int rc = plan_build(c, PM_RELEASE, 0, 0);
    adopt_only = 0;
    struct pkg_plan *p = c->plan;
    if (rc || !p->adopt) return rc ? rc : -EAGAIN;
    p->part = 1;
    return adopt_write(c);
}

/* what a run is about, for Software: "+Firefox and what it needs"
 * (it comes) or "-Firefox" (it goes), then the parts that come, each with its
 * size.  Not written for an update to a newer build: that one has a number */
void pkg_now_clear(void) { vfs_unlink(D_NOW); }
void pkg_now_write(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    char hn[64], b[1600];
    size_t o = 0;
    int m = p->nops ? rel_index(c, p->ops[0]) : -1, one = -1, n = 0;
    for (int j = 0; j < p->np; j++) {
        if (p->act[j] != A_INSTALL && p->act[j] != A_UPDATE) continue;
        n++;
        one = j;
        if (m < 0 && p->man[j]->kc == KC_APP) m = j;
    }
    if (m < 0 && n == 1) m = one;
    if (m >= 0) {
        sw_human(p->man[m]->summary, p->man[m]->name, hn, sizeof hn);
        o += (size_t)ksnprintf(b, sizeof b, "%c%s%s\n", p->mode == PM_REMOVE ? '-' : '+', hn, p->mode != PM_REMOVE && n > 1 ?
                               " and what it needs" : "");
    } else o += (size_t)ksnprintf(b, sizeof b, "+missing parts of DeviOS\n");
    for (int j = 0; j < p->np && p->mode != PM_REMOVE && o + 100 < sizeof b; j++) {
        uint64_t sz = 0;
        if (p->act[j] != A_INSTALL && p->act[j] != A_UPDATE) continue;
        for (int i = 0; i < c->m.n; i++) if (c->m.f[i].pkg == j && c->m.f[i].chg) sz += c->m.f[i].size;
        sw_human(p->man[j]->summary, p->man[j]->name, hn, sizeof hn);
        o += (size_t)ksnprintf(b + o, sizeof b - o, "%s\t%llu\n", hn, (unsigned long long)sz);
    }
    vfs_write_all(D_NOW, b, o);
}

/* Cancel on parts this build still lacked: the ones that come by
 * themselves stay away until someone installs them, and so does what needs
 * them (Discord's launcher needs Firefox: left in the list, it would ask for
 * Firefox again).  previous/<name>/new: the next check must not take them for
 * left out by mistake (ghost_back) */
void pkg_leave_out(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    char f[160];
    for (int j = 0; p && j < p->np; j++) {
        if (p->act[j] != A_INSTALL || p->man[j]->required || !p->man[j]->dflt) continue;
        st_removed(&p->db.s, p->man[j]->name, 1);
        ksnprintf(f, sizeof f, D_PREV "/%s", p->man[j]->name);
        if (!vfs_mkdir_p(f, 0755)) { strlcat(f, "/new", sizeof f); vfs_write_all(f, "", 0); }
        klog(KLOG_NOTICE, "pkg: %s stays out (cancelled); Software can install it", p->man[j]->name);
        p->want[j] = 0;
    }
    for (int more = p != 0; more; ) {
        more = 0;
        for (int j = 0; j < p->np; j++) {
            struct pman *m = p->man[j];
            for (int d = 0; p->want[j] && !m->required && !m->dflt && d < m->ndep; d++) {
                int ok, k = dep_resolve(c, p, m->deps[d], &ok);
                if (k < 0 || k == j || p->want[k]) continue;
                p->want[j] = 0;
                more = 1;
                ksnprintf(f, sizeof f, D_INST "/%s.json", m->name);
                vfs_unlink(f);
                if (m->kc == KC_APP && m->app_id[0]) { st_hidden(&p->db.s, m->app_id, 1); ui_app_set_hidden(m->app_id, 1); }
            }
        }
    }
    if (p) state_save(&p->db.s);
    gen++;
}
#endif

/* the release file's number= (DeviOS Build N), 0 when it has none; *point its point=, 0 without one */
static int rel_number_point(int *point)
{
    void *d;
    size_t n;
    int k = 0, p = 0;
    *point = 0;
    if (vfs_read_all(P_REL, &d, &n, 4096)) return 0;
    char *s = strstr(d, "number=");
    if (s && (s == (char *)d || s[-1] == '\n')) k = (int)kstrtol(s + 7, 0, 10);
    s = strstr(d, "\npoint=");
    if (s) p = (int)kstrtol(s + 7, 0, 10);
    kmfree(d);
    if (k > 0 && p > 0 && p < 1000000) *point = p;
    return k > 0 ? k : 0;
}

/* release + core lines on /etc/devios-release (the release tool's file has build=) */
static void release_lines(struct uctx *c)
{
    void *d;
    size_t n;
    char core[16] = "", b[256];
    int ci = rel_core(c);
    if (ci >= 0) strlcpy(core, c->m.pk[ci].version, sizeof core);
    if (vfs_read_all(P_REL, &d, &n, 4096)) return;
    int has = strstr(d, "release=") != 0;
    if (!has && n + 64 < sizeof b) {
        int k = ksnprintf(b, sizeof b, "%.*s%srelease=%llu\ncore=%s\n", (int)n, (char *)d, n && ((char *)d)[n - 1] != '\n' ? "\n" : "",
                          (unsigned long long)c->m.release, core);
        vfs_write_all(P_REL, b, (size_t)k);
    }
    kmfree(d);
}

static int save_release_meta(struct uctx *c)
{
    char line[160];
    if (RESUME(c)) return 0;       /* it is there since before the power went */
    int rc = vfs_mkdir_p(D_REL, 0755);
    upd_copy_file(P_LIST, D_REL "/update-files.txt");
    upd_copy_file(P_INST, D_REL "/installed.json");
    upd_copy_file(P_INSIG, D_REL "/installed.json.sig");
    upd_copy_file(D_FEED, D_REL "/feed.json");
    upd_copy_file(D_FEEDSIG, D_REL "/feed.json.sig");
    upd_copy_file(D_STATE, D_REL "/state.json");
    ksnprintf(line, sizeof line, "to=%s\nfrom=%s\nkernel=0\n", c->inst, c->m.build);
    if (!rc) rc = vfs_write_all(D_REL "/build", line, strlen(line));
    return rc;
}

/* ---- the check after disk trouble, and the slots' outcome */
static int rb_keep_core;          /* see pkg_rollback_all */
static int rb_drop;               /* an apply undone: what it wrote is not kept */
static void release_core_modules(void);    /* below */
static void keep_core_modules(void);
int xfs_check_disk(uint32_t *checked, char *why, size_t cap);     /* xfs.c (xfs_int.h) */
static void defer_removal(const char *path)
{
    void *d = 0;
    size_t n = 0;
    vfs_read_all(D_AFTER, &d, &n, 1u << 20);
    size_t l = strlen(path);
    char *b = kmalloc(n + l + 2);
    if (b) {
        if (n) memcpy(b, d, n);
        memcpy(b + n, path, l);
        b[n + l] = '\n';
        vfs_write_all(D_AFTER, b, n + l + 1);
        kmfree(b);
    }
    kmfree(d);
}

/* every file this run wrote, read back from the disk and hashed; XFS's
 * cached inodes and AG headers against the disk; the boot area read back.
 * 0 all as written, else how many are not (the first in c->why) */
static int verify_applied(struct uctx *c, uint32_t tr0)
{
    char h[65], line[200], first[200] = "";
    uint64_t sz;
    uint32_t xn = 0;
    int bad = 0, n = 0;
    upd_stage(UPD_APPLYING, 95, "Checking what was written (the disk had trouble)");
    klog(KLOG_WARN, "update: the disk had trouble during the apply (%u events): reading back every written file, "
         "the file system and the boot area before a restart is offered", blk_trouble() - tr0);
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        /* not checked: a kept configuration, and the release
         * file, which release_lines rewrites after it is put */
        if (f->chg != F_DONE || upd_is_conf(f->path) || !strcmp(f->path, P_REL) || f == c->plan->late) continue;
        n++;
        int r = upd_hash_file(f->path, h, &sz);
        if (!r && sz == f->size && !strcmp(h, f->sha)) continue;
        if (!bad++) ksnprintf(first, sizeof first, "%.120s %s", f->path, r ? "cannot be read back" : "is not what was written");
        klog(KLOG_ERR, "update: check: %s: %s", f->path, r ? kstrerror(r) : "not what was written");
    }
    int xb = xfs_check_disk(&xn, line, sizeof line);
    if (xb) {
        if (!bad) strlcpy(first, xb < 0 ? "the file system check ran out of memory" : line, sizeof first);
        bad += xb < 0 ? 1 : xb;
    }
    if (c->plan->boot_written) {
        int r = upd_boot_check(c);
        if (r) {
            klog(KLOG_ERR, "update: check: the boot area: %s", c->why);
            if (!bad) ksnprintf(first, sizeof first, "the boot area: %.150s", c->why);
            bad++;
        }
    }
    klog(bad ? KLOG_ERR : KLOG_NOTICE, "update: check after disk trouble: %d files, %u inodes and AG headers%s: %s", n, xn,
         c->plan->boot_written ? ", the boot area" : "", bad ? "NOT as written" : "all as written");
    if (bad) strlcpy(c->why, first, sizeof c->why);
    return bad;
}

/* what did not verify goes back: the armed try taken back first, so the next
 * start is the running core's whatever happens next */
static int undo_apply(struct uctx *c, int bad)
{
    char w2[160], first[200], line[300];
    int slotted = upd_boot_slotted() || c->plan->slotted;
    strlcpy(first, c->why, sizeof first);
    if (slotted && bootslot_disarm(w2, sizeof w2))
        klog(KLOG_ERR, "update: the new core's try cannot be taken back: %s", w2);
    rb_keep_core = slotted;
    rb_drop = 1;
    int r = pkg_rollback_all(c);
    rb_keep_core = rb_drop = 0;
    if (!r && !c->plan->disarmed) release_core_modules();
    vfs_unlink(D_AFTER);
    struct upd_status *st = upd_sp();
    if (!c->plan->disarmed) st->core_pending = 0;        /* the core that runs is the one on the drive again */
#ifdef UPD_RING3
    if (!r) {                                   /* everything is as it was before this run */
        vfs_unlink(D_FIRST);
        vfs_unlink(D_FIRST ".sig");
        sw_jr_end();
    }
#endif
    if (r) {
        ksnprintf(c->why, sizeof c->why, "the disk had trouble and %d written part%s did not verify (%.100s); the "
                  "rollback failed too (%.60s): do not restart, run Software Update again", bad, bad == 1 ? "" : "s",
                  first, c->why);
    } else {
        ksnprintf(c->why, sizeof c->why, "the disk had trouble and %d written part%s did not verify (%.100s): the "
                  "update was rolled back, nothing to restart", bad, bad == 1 ? "" : "s", first);
    }
    ksnprintf(line, sizeof line, "Not installed: %s.", c->why);
    upd_say(c, line);
    ui_notify("Software", r ? "The disk had trouble during the update and it could not be undone. Do not "
              "restart; look into Software." : "The disk had trouble during the update, so it was undone. Nothing "
              "to restart.", UI_ICON_WARNING);
    return upd_fail(c, -EIO);
}

/* the last update brought a new core: 1, and its build in from */
static int try_update(char from[17])
{
    void *d = 0;
    size_t n = 0;
    from[0] = 0;
    if (vfs_read_all(D_REL "/build", &d, &n, 4096) || !d) return 0;
    char *f = strstr(d, "from=");
    for (size_t k = 0; f && k < 16 && f[5 + k] > ' '; k++) { from[k] = f[5 + k]; from[k + 1] = 0; }
    int core = strstr(d, "\nkernel=1") || strstr(d, "\nkernel=2");
    kmfree(d);
    return core && from[0];
}

/* bootslot.c: the try of `build` reset before it confirmed, stage 2 started
 * the confirmed core (this one) again: the update that brought it goes back */
static char tf_build[17];
static void try_failed_task(void *arg)
{
    void *d;
    size_t n;
    char to[32] = "", from[32] = "", kf[8] = "0", line[240];
    (void)arg;
#ifndef UPD_RING3
    task_sleep_ms(2000);
#endif
    if (vfs_read_all(D_REL "/build", &d, &n, 4096)) {
        klog(KLOG_WARN, "update: the try of build %s failed; there is no update to roll back", tf_build);
        upd_fallback = 0;
        return;
    }
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "to=", 3)) strlcpy(to, l + 3, sizeof to);
        else if (!strncmp(l, "from=", 5)) strlcpy(from, l + 5, sizeof from);
        else if (!strncmp(l, "kernel=", 7)) strlcpy(kf, l + 7, sizeof kf);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    if (strcmp(from, tf_build) || (kf[0] != '1' && kf[0] != '2')) {     /* 2: boot modules only */
        klog(KLOG_WARN, "update: the try of build %s failed; the last update (%s) is another one, left as it is",
             tf_build, from);
        upd_fallback = 0;
        return;
    }
    klog(KLOG_WARN, "update: the new core (build %s) did not start on this computer; going back to build %s", from, to);
#ifdef UPD_RING3
    sw_jr_fallback(from, to);                   /* a power cut from here on: the next start goes on with it */
    task_sleep_ms(2000);                        /* after that: a cut in these 2 s lost the way back */
#endif
    int rc = -EBUSY;
    for (int i = 0; i < 120 && rc == -EBUSY; i++) {
        rb_keep_core = 1;
        rc = upd_run(UPD_OP_ROLLBACK, -1);      /* the core's own updater (updmod.c waits for upd_fallback) */
        rb_keep_core = 0;
        if (rc == -EBUSY) task_sleep_ms(1000);
    }
    upd_fallback = 0;
    if (rc == -ECANCELED) {
        klog(KLOG_NOTICE, "update: another update went in since the try of build %s failed; nothing goes back", from);
        return;
    }
    vfs_unlink(D_AFTER);
    vfs_sync();
#ifdef UPD_RING3
    if (rc >= 0) sw_jr_end();
#endif
    klog(rc < 0 ? KLOG_ERR : KLOG_NOTICE, "update: fallback: rollback to %s %s", to, rc < 0 ? "FAILED" : "done");
    if (rc >= 0) release_core_modules();        /* the installed modules are this core's again */
#ifdef UPD_RING3
    /* its desktop was there, and then the power went or somebody switched it off: that says nothing against the core */
    if (rc >= 0 && !vfs_read_all(P_SHOWN, &d, &n, 64) && n) {
        int shown = !strcmp(d, from);
        kmfree(d);
        vfs_unlink(P_SHOWN);
        if (shown) {
            klog(KLOG_NOTICE, "update: the desktop of build %s had been up: its first minute was cut off", from);
            ui_notify("Software", "The computer went off in the first minute of the new build, so DeviOS went back to the one before. Update now brings it again.", UI_ICON_WARNING);
            return;
        }
    }
#endif
    strlcpy(line, rc < 0 ? "The new core did not start on this computer, and the update could not be undone. Look into Software." :
            "The new core did not start on this computer, so DeviOS went back to the build it had. Updates skip the new one.", sizeof line);
    ui_notify("Software", line, UI_ICON_WARNING);
}

/* set from the failed try until its rollback is done: no
 * other update runs before it (Build 110's laptop: the automatic check
 * applied the same release again first, and the rollback never came) */
int upd_fallback;
/* run_here, with the updater's lock: the last update is still the one whose new core failed */
int upd_try_current(void)
{
    char state[16], from[17];
    upd_slot_state(state, sizeof state);
    return (!state[0] || !strcmp(state, "failed")) && try_update(from) && !strcmp(from, tf_build);
}
void upd_core_try_failed(const char *build)
{
    if (upd_fallback) return;                   /* upd_try_left asked for it already */
#ifdef UPD_RING3
    if (!sw_slot_failed(build)) {
        klog(KLOG_NOTICE, "update: a core failed its first start before this one; build %s's did not", build);
        return;
    }
#endif
    upd_fallback = 1;
    strlcpy(tf_build, build, sizeof tf_build);
    if (task_spawn("upd-fallback", try_failed_task, 0, 0) < 0)
        klog(KLOG_ERR, "update: no task to roll back after the failed try of %s", build);
}

/* The state of the kernel slots' try: "none", "armed", "trying", "failed", or "" without slots.  Out of the refusal of a
 * question that every core answers (nothing is as short as one byte): the updater of a new release
 * runs on the old core first. */
void upd_slot_state(char *out, size_t cap)
{
    char why[160] = "";
    out[0] = 0;
    if (!bootslot_check_armed("", 1, why, sizeof why)) return;
    char *s = strstr(why, "(state "), *e = s ? strchr(s, ')') : 0;
    if (!e) return;
    *e = 0;
    strlcpy(out, s + 7, cap);
}

/* the core that runs is new and in its first minute: it is not confirmed yet */
int upd_core_trial(void)
{
    char state[16];
    upd_slot_state(state, sizeof state);
    return !strcmp(state, "trying");
}

/* At each start of the updater: the core says "try-failed" only in the first start after the failure.  When the power
 * went again before the way back was done, the slots still say "failed" and the update that brought that core is still
 * in (no rollback of it is complete): the way back runs again, or goes on where it stopped. */
void upd_try_left(void)
{
    char state[16], from[17];
    struct vfs_stat sb;
    if (!upd_installed() || sw_jr_open() || upd_enter()) return;    /* the journal has its own way back (sw_back.c); busy: an update runs, and this daemon became the new one in the middle of it */
    upd_slot_state(state, sizeof state);
    int left = !strcmp(state, "failed") && vfs_stat(D_UNDO, &sb) && try_update(from);
    upd_leave();
    if (left) upd_core_try_failed(from);
}

/* bootslot.c: the new core confirmed itself: the old core's modules go */
void upd_core_confirmed(const char *build)
{
    char dir[120] = "";
    void *d = 0;
    size_t n = 0;
    int k = 0;
    vfs_unlink(P_SHOWN);
    if (vfs_read_all(D_AFTER, &d, &n, 1u << 20)) return;
    for (char *l = d; l && l < (char *)d + n && *l; ) {
        char *e = memchr(l, '\n', (size_t)((char *)d + n - l));
        if (e) *e = 0;
        if (*l == '/' && prev_save("_files", l) == 0) {
            k++;
            ksnprintf(dir, sizeof dir, "%.*s", (int)(strrchr(l, '/') - l), l);
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    if (dir[0]) {        /* the add-ons' folder of the old core's interface is empty but for its mark: it goes too */
        char *nm = 0, mark[140];
        int left = upd_dir_names(dir, &nm);
        ksnprintf(mark, sizeof mark, "%s/core.id", dir);
        if (left == 0 || (left == 1 && !strcmp(nm, "core.id"))) { vfs_unlink(mark); vfs_rmdir(dir); }
        kmfree(nm);
    }
    vfs_unlink(D_AFTER);
    vfs_sync();
    klog(KLOG_NOTICE, "pkg: the new core (%s) confirmed itself: %d files only the old core used are removed", build, k);
}

/* the end of a run that installed only the updater package:
 * the release stays the installed one (its file, list, manifest and
 * rollback copy), the database has the new updater, and the new release's
 * signed manifest is kept as D_FIRST so its updater.ko is trusted
 * (upd_module_trusted).  UPD_RERUN: updmod.c starts the new updater, which
 * does the rest of the release in this same run. */
static int first_done(struct uctx *c, struct pkg_plan *p)
{
    int j0 = p->first_j;
    int r2 = db_save(c);
    if (!r2) r2 = vfs_write_all(D_FIRST, c->m.raw, c->m.rawn);
    if (!r2) r2 = vfs_write_all(D_FIRST ".sig", c->m.sig, c->m.sign);
    vfs_sync();
    upd_rm_tree(P_CACHE);
    if (r2) {
        ksnprintf(c->why, sizeof c->why, "cannot write the package database (%s)", kstrerror(r2));
        return upd_fail(c, r2);
    }
    if (j0 < 0 || p->fail[j0]) return p->nfailed ? -EIO : 0;
    upd_trust_reset();
    klog(KLOG_NOTICE, "update: the updater first: %s %s is installed; the new updater goes on with build %s",
         c->m.pk[j0].name, c->m.pk[j0].version, c->m.build);
    upd_say(c, "The updater itself was updated first; the new updater goes on with the update.");
    upd_stage(UPD_APPLYING, 50, "Software updated itself; finishing the update\xE2\x80\xA6");   /* progress, not a failure */
    return UPD_RERUN;
}

/* the updater package that went first (D_FIRST is this release) left its old version
 * in previous/: it belongs to this update's rollback copy.  Out of the way (0), and back in (1). */
static void first_kept(struct uctx *c, int in)
{
    void *d = 0;
    size_t n = 0;
#ifdef UPD_RING3
    struct vfs_stat fp;            /* a run that was stopped has done it, or has taken it aside */
    if (RESUME(c) || (c->resume && !in && !vfs_stat(D_ROOT "/first-previous", &fp))) return;
#endif
    int same = !vfs_read_all(D_FIRST, &d, &n, 16u << 20) && n == c->m.rawn && !memcmp(d, c->m.raw, n);
    kmfree(d);
    if (!in) upd_rm_tree(D_ROOT "/first-previous");
    if (!same) return;
    for (int j = 0; j < c->m.npk; j++) {
        int up = c->m.pk[j].first;
        for (int i = 0; i < c->m.n && !up; i++) up = c->m.f[i].pkg == j && upd_is_updater_file(c->m.f[i].path);
        if (!up) continue;
        char a[200], b[200];
        struct vfs_stat sb;
        ksnprintf(a, sizeof a, D_PREV "/%s", c->m.pk[j].name);
        ksnprintf(b, sizeof b, D_ROOT "/first-previous/%s", c->m.pk[j].name);
        if (vfs_stat(in ? b : a, &sb) || (!in && vfs_mkdir_p(D_ROOT "/first-previous", 0755))) continue;
        int rc = vfs_rename(in ? b : a, in ? a : b);
        if (rc) klog(KLOG_WARN, "pkg: the old %s is not kept: %s", c->m.pk[j].name, kstrerror(rc));
    }
    if (in) upd_rm_tree(D_ROOT "/first-previous");
}

/* ---- each core's own module set (module.c has the design) */
#define MS_PROC "/proc/modset"
/* the running core's id, its ABI folder and where it loads modules from: 0, or -ENOENT for
 * an older core (no /proc/modset: it has no kept sets) */
static int modset_info(char *core, char *abi, char *dir)
{
    void *d = 0;
    size_t n = 0;
    core[0] = abi[0] = dir[0] = 0;
    if (vfs_read_all(MS_PROC, &d, &n, 512) || !d) return -ENOENT;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "core ", 5)) strlcpy(core, l + 5, 17);
        else if (!strncmp(l, "abi ", 4)) strlcpy(abi, l + 4, 17);
        else if (!strncmp(l, "dir ", 4)) strlcpy(dir, l + 4, 80);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return core[0] && abi[0] ? 0 : -ENOENT;
}

static void modset_mark(const char *abi, char *out)
{
    char path[96];
    void *d = 0;
    size_t n = 0, k = 0;
    out[0] = 0;
    ksnprintf(path, sizeof path, "/lib/modules/%s/core.id", abi);
    if (vfs_read_all(path, &d, &n, 64) || !d) return;
    while (k < n && k < 16 && ((char *)d)[k] > ' ') { out[k] = ((char *)d)[k]; k++; }
    out[k] = 0;
    kmfree(d);
}

/* Before an update with a new core writes any module: the running core's modules (and the
 * installed release's signed manifest, which trusts them) go to /lib/modules/core-<id>/, and
 * the installed set is marked as the next core's.  The running core loads from the copy until
 * the restart, and so does it if the new core's try fails and stage 2 starts it again. */
static void keep_core_modules(void)
{
    char core[17], abi[17], dir[80], mark[17], mainf[64], kd[64], from[200], to[200];
    char *names = 0;
    if (!upd_installed() || modset_info(core, abi, dir)) return;
    modset_mark(abi, mark);
    ksnprintf(mainf, sizeof mainf, "/lib/modules/%s", abi);
    ksnprintf(kd, sizeof kd, "/lib/modules/core-%s", core);
    if (!strcmp(mark, "live")) {              /* it runs the installed ones with a live patch; ours is kept */
        ksnprintf(to, sizeof to, "%s/core.id", mainf);
        if (!vfs_write_all(to, "next\n", 5)) klog(KLOG_INFO, "pkg: the installed modules are the next core's now; this one has its own in %s", kd);
        return;
    }
    if (mark[0] && strcmp(mark, core)) {      /* the installed set is already another core's: ours is kept */
        klog(KLOG_INFO, "pkg: the running core's modules are kept already (%s); the installed ones are core %s's", dir, mark);
        return;
    }
    upd_rm_tree(kd);
    int rc = vfs_mkdir_p(kd, 0755), nf = 0;
    uint64_t bytes = 0;
    int cnt = rc ? 0 : upd_dir_names(mainf, &names);
    char *nm = names;
    for (int i = 0; i < cnt && !rc; i++, nm += strlen(nm) + 1) {
        size_t l = strlen(nm);
        void *d = 0;
        size_t n = 0;
        if (l < 4 || strcmp(nm + l - 3, ".ko")) continue;
        ksnprintf(from, sizeof from, "%s/%s", mainf, nm);
        ksnprintf(to, sizeof to, "%s/%s", kd, nm);
        if ((rc = vfs_read_all(from, &d, &n, 32u << 20))) break;
        rc = vfs_write_all(to, d, n);
        kmfree(d);
        nf++;
        bytes += n;
    }
    kmfree(names);
    if (!rc) {
        ksnprintf(to, sizeof to, "%s/installed.json", kd);
        rc = upd_copy_file(P_INST, to);
        ksnprintf(to, sizeof to, "%s/installed.json.sig", kd);
        if (!rc) rc = upd_copy_file(P_INSIG, to);
        if (rc == -ENOENT) {                        /* a drive with no update yet: the installer's list trusts them until this one is in; */
            ksnprintf(to, sizeof to, "%s/installed.json", kd);     /* after a failed try the old core needs the signed list */
            rc = upd_copy_file(D_FEED, to);                        /* of its build, which the updater took over from the feed (adopt_write) */
            ksnprintf(to, sizeof to, "%s/installed.json.sig", kd);
            if (!rc) rc = upd_copy_file(D_FEEDSIG, to);
            if (rc == -ENOENT) {
                klog(KLOG_INFO, "pkg: the feed has no signed list of the installed build: nothing vouches for its modules yet (keep_signed)");
                rc = 0;
            }
        }
    }
    if (!rc) {
        ksnprintf(to, sizeof to, "%s/core.id", mainf);
        rc = vfs_write_all(to, "next\n", 5);
    }
    vfs_sync();
    if (rc) {
        upd_rm_tree(kd);
        klog(KLOG_WARN, "pkg: cannot keep the running core's modules in %s (%s): it may load the new core's until "
             "the restart", kd, kstrerror(rc));
        return;
    }
    klog(KLOG_NOTICE, "pkg: the running core's modules (%d, %llu KiB) are kept in %s: it loads them until the "
         "restart, and again if the new core's try fails", nf, (unsigned long long)(bytes >> 10), kd);
}

/* the new core's code went into the running one as a live patch: the installed modules are right for it
 * now.  "live <its id>" says so to the loader (module.c, set_live) for as long as the patch is in; after a start
 * without it (the new core's try failed) this core has its kept ones again. */
static void live_core_modules(void)
{
    char core[17], abi[17], dir[80], to[96], line[32];
    if (!upd_installed() || modset_info(core, abi, dir)) return;
    ksnprintf(to, sizeof to, "/lib/modules/%s/core.id", abi);
    ksnprintf(line, sizeof line, "live %s\n", core);
    vfs_write_all(to, line, strlen(line));
}

/* the kept set in kd is of the release that is installed now: both have the same signed list (a drive with no update yet:
 * the feed's, as keep_core_modules took it), or neither has one */
static int kept_is_installed(const char *kd)
{
    char p[96];
    void *a = 0, *b = 0;
    size_t an = 0, bn = 0;
    ksnprintf(p, sizeof p, "%s/installed.json", kd);
    vfs_read_all(p, &a, &an, 16u << 20);
    if (vfs_read_all(P_INST, &b, &bn, 16u << 20)) { b = 0; vfs_read_all(D_FEED, &b, &bn, 16u << 20); }
    int same = !a || (b && an == bn && !memcmp(a, b, an));
    kmfree(a);
    kmfree(b);
    return same;
}

/* After a rollback onto the running core (its new core's try failed, or the apply was undone):
 * the installed modules are its own again, and its kept copy goes.  Not when more than one update went in since this
 * core was the installed one: the rollback took back the last one only, and the modules it left are another core's. */
static void release_core_modules(void)
{
    char core[17], abi[17], dir[80], kd[64], to[96];
    if (!upd_installed() || modset_info(core, abi, dir)) return;
    ksnprintf(kd, sizeof kd, "/lib/modules/core-%s", core);
    struct vfs_stat st;
    if (vfs_stat(kd, &st)) return;
    if (!kept_is_installed(kd)) {
        klog(KLOG_NOTICE, "pkg: the installed modules are not the running core's (%s): it keeps its own in %s", core, kd);
        return;
    }
    ksnprintf(to, sizeof to, "/lib/modules/%s/core.id", abi);
    char line[24];
    ksnprintf(line, sizeof line, "%s\n", core);
    if (vfs_write_all(to, line, strlen(line))) return;
    upd_rm_tree(kd);
    vfs_sync();
    klog(KLOG_NOTICE, "pkg: the installed modules are the running core's (%s) again; its kept copy is gone", core);
}

/* entry k of an image's archive (bootmods.h), which starts at `at`; 0 past the last one */
static int boot_ent(const void *img, size_t n, size_t at, uint32_t k, struct bootmods_ent *e)
{
    uint32_t cnt;
    const uint8_t *t = (const uint8_t *)img + n - BOOTMODS_TRAILER;
    memcpy(&cnt, t + 8, 4);
    if (cnt > BOOTMODS_MAX || k >= cnt) return 0;
    memcpy(e, t - (size_t)(cnt - k) * BOOTMODS_ENT, sizeof *e);
    return e->off <= n - at && e->len <= n - at - e->off;
}

#ifdef UPD_RING3
/* this run brought an nvme.ko, and this system starts with one beside its kernel (/proc/bootslot, kernel/bootextra.h) */
static int nvme_beside(struct uctx *c)
{
    void *d = 0;
    size_t n = 0;
    int is = 0;
    for (int i = 0; i < c->m.n && !is; i++) {
        size_t l = strlen(c->m.f[i].path);
        is = c->m.f[i].chg == F_DONE && l > 21 && !strncmp(c->m.f[i].path, "/lib/modules/", 13) && !strcmp(c->m.f[i].path + l - 8, "/nvme.ko");
    }
    if (is) is = !vfs_read_all("/proc/bootslot", &d, &n, 4096) && d && strstr(d, "\nextra nvme");
    kmfree(d);
    return is;
}
#endif

/* An update whose kernel.bin differs from the installed one only in the boot modules at its
 * end (bootmods.h; the header's bytes 8..11, the image's end, move with them): the core is
 * the same, so nothing waits for a new core; the slot is written so the new boot drivers load
 * at the next start.  1 such an update (their names in out), 0 a new core. */
static int bootmods_only(struct uctx *c, char *out, size_t cap)
{
    int any = 0, same = 1;
    out[0] = 0;
    for (int i = 0; i < c->m.n && same; i++) {
        struct ufile *f = &c->m.f[i];
        char cp[128];
        void *nw = 0, *od = 0;
        size_t nn = 0, on = 0;
        if (f->kind != K_KERNEL || (f->chg != F_CHG && !(RESUME(c) && f->chg == F_DONE))) continue;
        any = 1;
        upd_cache_path(cp, sizeof cp, f->sha, 0);
        const char *op = f->path;
#ifdef UPD_RING3
        if (f->way == 255) strlcpy(cp, f->path, sizeof cp);          /* in place since before the power went */
        char pp[200];                    /* a stopped run may have moved the old one away already */
        struct vfs_stat pb;
        ksnprintf(pp, sizeof pp, D_PREV "/%s/files%s", f->pkg >= 0 ? c->m.pk[f->pkg].name : "_files", f->path);
        if (RESUME(c) && !vfs_stat(pp, &pb)) op = pp;
#endif
        if (vfs_read_all(cp, &nw, &nn, 16u << 20) || vfs_read_all(op, &od, &on, 16u << 20)) same = 0;
        size_t cn = same ? bootmods_core_len(nw, nn) : 0, co = same ? bootmods_core_len(od, on) : 0;
        if (!same || cn != co || cn == nn || co == on || cn < 16 || memcmp(nw, od, 8) ||
            memcmp((uint8_t *)nw + 12, (uint8_t *)od + 12, cn - 12))
            same = 0;
        /* the boot modules that differ, by name */
        struct bootmods_ent e, q;
        for (uint32_t k = 0; same && boot_ent(nw, nn, cn, k, &e); k++) {
            uint32_t j = 0;
            while (boot_ent(od, on, co, j, &q) && memcmp(q.name, e.name, sizeof e.name)) j++;
            if (boot_ent(od, on, co, j, &q) && q.len == e.len && !memcmp((uint8_t *)nw + cn + e.off, (uint8_t *)od + co + q.off, e.len)) continue;
            size_t o = strlen(out);
            if (o + strnlen(e.name, sizeof e.name) + 2 < cap) ksnprintf(out + o, cap - o, "%s%.24s", o ? " " : "", e.name);
        }
        kmfree(nw);
        kmfree(od);
    }
    return any && same;
}

#ifdef UPD_RING3
/* ------------------------------------------------ a run that was stopped, and going back
 *
 * Every install of a whole release keeps a journal (sw_back.c: D_ENG/apply, with the release's signed manifest) from
 * the moment all its files are here until everything is written.  When the power goes in between, the next start of
 * the updater runs pkg_apply again (c->resume): what is in place already counts as done, what previous/ has already
 * is the old copy and stays it, and the old release's lists are the ones in previous/_release.  Doing any step a
 * second time changes nothing.  When it cannot be finished, pkg_undo puts everything back from previous/.
 *
 * Going back (c->back) is an install like any other, with these differences:
 *   - the updater goes last, its program as the very last file: the older one never meets a half installed build;
 *   - over a change of the core nothing that runs is started again (p->quiet): an older program on the newer core
 *     gains nothing before the restart that comes anyway, and the desktop could end;
 *   - the core that goes in may be the one that runs (a newer one waited for its first start): then no restart. */
/* the release's core package's kernel.bin among its files */
static struct ufile *rel_kernel(struct uctx *c)
{
    for (int i = 0; i < c->m.n; i++) if (c->m.f[i].kind == K_KERNEL) return &c->m.f[i];
    return 0;
}

/* previous/_release/build: to= the build that is left, from= the new one; kernel= 1: with another core (then a core
 * whose first start fails brings everything back, try_failed_task) */
static int rel_build(struct uctx *c, int kernel)
{
    char line[160];
    ksnprintf(line, sizeof line, "to=%s\nfrom=%s\nkernel=%d\n", c->inst, c->m.build, kernel);
    return vfs_write_all(D_REL "/build", line, strlen(line));
}

/* The running core's kept modules have no signed list (a build that was never on the feed: installed by hand): the new release's list is the installed one
 * now and does not name them, so after a failed first start of the new core this one would come up without network, updater, programs and desktop, for
 * good.  The release's own modules are signed; when they are for the same ABI they take the kept ones' place, right before the new core is written */
static void keep_signed(struct uctx *c)
{
    char core[17], abi[17], dir[80], mainf[64], kd[64], to[200], h[65];
    struct vfs_stat sb;
    uint64_t sz;
    int n = 0, rc = 0;
    if (modset_info(core, abi, dir) || !c->m.raw || !c->m.sig) return;
    ksnprintf(mainf, sizeof mainf, "/lib/modules/%s/", abi);
    ksnprintf(kd, sizeof kd, "/lib/modules/core-%s", core);
    ksnprintf(to, sizeof to, "%s/installed.json", kd);
    if (vfs_stat(kd, &sb) || !vfs_stat(to, &sb)) return;
    for (int i = 0; i < c->m.n && !rc; i++) {
        struct ufile *f = &c->m.f[i];
        size_t l = strlen(f->path);
        if (strncmp(f->path, mainf, strlen(mainf)) || l < 4 || strcmp(f->path + l - 3, ".ko") || vfs_stat(f->path, &sb)) continue;
        ksnprintf(to, sizeof to, "%s/%s", kd, f->path + strlen(mainf));
        rc = upd_copy_hashed(f->path, to, h, &sz);
        if (!rc && strcmp(h, f->sha)) rc = -EBADMSG;
        n++;
    }
    if (n && !rc) {
        ksnprintf(to, sizeof to, "%s/installed.json.sig", kd);
        rc = vfs_write_all(to, c->m.sig, c->m.sign);
        ksnprintf(to, sizeof to, "%s/installed.json", kd);
        if (!rc) rc = vfs_write_all(to, c->m.raw, c->m.rawn);
    }
    if (n && !rc) klog(KLOG_NOTICE, "pkg: nothing vouches for the running core's modules: it gets this release's (%d, the same ABI) for the case that the new core's try fails", n);
    else klog(KLOG_WARN, "pkg: if the new core fails, this one starts without its modules (%s)", n ? kstrerror(rc) : "nothing vouches for them, and this release's are for another ABI");
}

/* the boot area: 0 done, or -errno.  A stopped run may have done it, and the core may be there already */
static int boot_new(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    char w[160];
    int in = p->runs || RESUME(c) ? sw_slot_of("/boot/kernel.bin") : 0;
    if (p->runs && (in & SLOT_CONFIRMED) && (in & SLOT_OTHER)) {
        int r = bootslot_disarm(w, sizeof w);
        if (r) { ksnprintf(c->why, sizeof c->why, "the core that waits cannot be taken back (%.100s)", w); return r; }
        p->disarmed = 1;
        klog(KLOG_NOTICE, "pkg: build %s has the core that runs: the one that waited for its first start is taken back",
             c->m.build);
        return 0;
    }
    if (in & (p->runs ? SLOT_TRYING | SLOT_CONFIRMED : SLOT_ARMED)) {
        klog(KLOG_NOTICE, "pkg: the core of build %s is in its slot already", c->m.build);
        p->slotted = !p->runs;
        p->boot_written = 1;
        return 0;
    }
    keep_signed(c);
    int r = upd_boot_write(c);
    if (!r) p->boot_written = 1;
    return r;
}

/* the core that waited is taken back: the installed modules are the running core's again.  It has its own kept copy
 * loaded: only what differs from that is loaded anew.  patched: the newer build went in live, add-ons and all: they stay
 * with the core's patches until the restart */
static void modules_back(int patched)
{
    char core[17], abi[17], dir[80], kp[200], a[65], b[65];
    uint64_t sz;
    int k = 0;
    if (modset_info(core, abi, dir)) return;
    if (patched) { nmodq = 0; release_core_modules(); return; }
    for (int i = 0; i < nmodq; i++) {
        ksnprintf(kp, sizeof kp, "/lib/modules/core-%s/%s", core, strrchr(modq[i].path, '/') + 1);
        if (!upd_hash_file(kp, a, &sz) && !upd_hash_file(modq[i].path, b, &sz) && !strcmp(a, b)) continue;
        modq[k++] = modq[i];
    }
    nmodq = k;
    release_core_modules();
    task_sleep_ms(1100);           /* the loader looks at the mark once a second */
}


/* the files of this release that were on the disk already and that the list did not name (the modules of a core that
 * waited are taken off it at once, defer_removal) are in the list again */
static void list_back(struct uctx *c)
{
    struct vfs_stat sb;
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (f->chg || upd_is_home(f->path) || (f->pkg >= 0 && (!c->plan->want[f->pkg] || c->plan->act[f->pkg] == A_SKIP))) continue;
        if (!upd_ufind(c->old.f, c->old.n, f->path) && !vfs_stat(f->path, &sb)) f->chg = F_DONE;
    }
}

/* a package this run installs takes over a file of its own that was on the disk already, byte for byte, and that the list
 * did not name (plan_build hashed it: not "to write").  The file goes on the list as if it had been written, so the package's next version
 * or `pkg remove` can take it away (step 8 looks at the list only). */
static void list_take(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    struct vfs_stat sb;
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        int j = f->pkg;
        if (f->chg || j < 0 || j >= p->np || p->act[j] != A_INSTALL || p->touched[j] != 2 || p->fail[j] || upd_is_home(f->path)) continue;
        if (!upd_ufind(c->old.f, c->old.n, f->path) && !vfs_stat(f->path, &sb) && S_ISREG(sb.mode)) f->chg = F_DONE;
    }
}

/* going back is all or nothing: when a part does not go in, everything is put back as it was */
static int back_failed(struct uctx *c)
{
    char first[200], to[32];
    strlcpy(first, c->why, sizeof first);
    klog(KLOG_ERR, "pkg: build %s does not go in whole (%s): everything goes back as it was", c->m.build, first);
    nmodq = 0;
    strlcpy(to, c->m.build, sizeof to);
    strlcpy(c->m.build, c->inst, sizeof c->m.build);       /* the slot's name, when its kernel is written again */
    int r = pkg_undo(c, !c->plan->runs);
    strlcpy(c->m.build, to, sizeof c->m.build);
    if (!r) sw_jr_end();
    ksnprintf(c->why, sizeof c->why, "%.140s; %s", first, r ? "it could not be put back either" : "everything is as it was");
    return upd_fail(c, -EIO);
}

/* going back: the updater's program, when all the rest is on the disk.  From here on the older one takes over */
static void late_put(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    int j = p->late->pkg, kept = 0;
    struct pman *old = j >= 0 && p->dbi[j] >= 0 ? p->db.p[p->dbi[j]] : 0;
    const char *nm = j >= 0 ? c->m.pk[j].name : "_files";
    int r = prev_begin(p, nm, old);
    if (!r) r = put_one(c, nm, p->late, &kept);
    vfs_sync();
    if (r < 0) {                   /* this updater stays; the list says so */
        klog(KLOG_ERR, "pkg: FAILED the updater of build %s: %s; this one stays", c->m.build, c->why);
        p->late->chg = 0;
        list_save(c);
        vfs_sync();
        return;
    }
    klog(KLOG_NOTICE, "pkg: the updater of build %s is in place", c->m.build);
    if (j >= 0 && !p->quiet) {
        if (p->man[j]->kc == KC_APP) kind_app(p->man[j], old ? old->version : "");
        else if (p->man[j]->kc == KC_PROGRAM) kind_program(p->man[j], old ? old->version : "");
    }
}

/* the journal begins, if there is a list to go on from (a fresh copy of DeviOS may have none before its first update).
 * An update goes on without one, as it always did; going back does not */
static int journal_on(struct uctx *c, int *on)
{
    *on = c->have_list && upd_installed();
    if (c->resume || !*on) return 0;
    if (BACK(c)) { vfs_unlink(D_FIRST); vfs_unlink(D_FIRST ".sig"); }        /* of an update that this leaves behind */
    int rc = sw_jr_begin(c);
    if (!rc) return 0;
    *on = 0;
    ksnprintf(c->why, sizeof c->why, "cannot write down what this run does (%s); nothing was changed", kstrerror(rc));
    klog(KLOG_WARN, "pkg: %s", c->why);
    return BACK(c) || rc == -ENOSPC ? rc : 0;        /* no room for the lists at its end: it does not begin */
}

int pkg_plan_release(struct uctx *c) { return plan_build(c, PM_RELEASE, 0, 0); }

void pkg_plan_sum(struct uctx *c, uint64_t *bytes, int *files, int *kernel, int *compositor)
{
    struct pkg_plan *p = c->plan;
    *bytes = p->bytes;
    *files = p->nfchg;
    *kernel = p->kernel_chg;
    struct ufile *f = upd_ufind(c->m.f, c->m.n, "/usr/bin/dv-compositor");
    *compositor = f && f->chg;
}

void pkg_in_place(struct uctx *c, int done)
{
    char h[65];
    uint64_t sz;
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (done) { if (f->way == 255) f->chg = F_DONE; }
        else if (f->chg == F_CHG && f != c->plan->late && !upd_hash_file(f->path, h, &sz) && sz == f->size && !strcmp(h, f->sha)) {
            f->chg = 0;
            f->way = 255;
        }
    }
}

int pkg_undo(struct uctx *c, int own_core)
{
    char w[160];
    if (bootslot_disarm(w, sizeof w)) klog(KLOG_WARN, "update: the new core's try cannot be taken back: %s", w);
    rb_keep_core = own_core;
    rb_drop = 1;
    int r = pkg_rollback_all(c);
    rb_keep_core = rb_drop = 0;
    if (!r && own_core) release_core_modules();
    vfs_unlink(D_AFTER);
    vfs_unlink(D_FIRST);
    vfs_unlink(D_FIRST ".sig");
    vfs_sync();
    return r;
}
#else
static int boot_new(struct uctx *c)
{
    int r = upd_boot_write(c);
    if (!r) c->plan->boot_written = 1;
    return r;
}
#endif

#ifdef UPD_RING3
#include "own.h"
/* an update, or going back a version, was here: the owner's own builds of DeviOS's parts (apps/keeper/own.h) stay, or
 * go as a whole and wait to be brought over */
void pkg_own_after(const char *build)
{
    char why[200] = "";
    struct upd_status *st = upd_sp();
    own_have_lock = 1;
    own_restart = 0;
    int n = own_updated(0, why, sizeof why);
    own_have_lock = 0;
    if (n < 0) klog(KLOG_ERR, "pkg: the owner's own changes: %s", why[0] ? why : kstrerror(n));
    if (own_restart) { st->restart = 1; strlcpy(st->restart_build, build, sizeof st->restart_build); }
}
#endif
/* tree packages (lib/pkg/trees.c; update_int.h): every installed list, after a run.  ops: the names `pkg install` was
 * given (their lists are read again file by file) or `pkg remove` was given (their folders go: drop).  0, or why the folders
 * are not complete yet (c->why) */
static int trees_sync(struct uctx *c, char (*ops)[48], int nops, int drop)
{
    struct db d;
    struct pkg_tree *t = 0;
    int n = 0, rc = 0;
    if (!pkg_trees_sync || db_load(&d)) return 0;
    for (int i = 0; i < d.n && !rc; i++)
        for (int k = 0; k < d.p[i]->nf; k++) {
            const char *f = d.p[i]->f[k].path;
            size_t l = strlen(f), b = sizeof PKG_TREES - 1;
            if (l <= b + 5 || strncmp(f, PKG_TREES, b) || strcmp(f + l - 5, ".tree") || strchr(f + b, '/') || l >= sizeof t->list)
                continue;
            struct pkg_tree *nt = krealloc(t, sizeof *t * (size_t)(n + 1));
            if (!nt) { rc = -ENOMEM; break; }
            t = nt;
            memset(&t[n], 0, sizeof t[n]);
            strlcpy(t[n].pkg, d.p[i]->name, sizeof t[n].pkg);
            strlcpy(t[n].list, f, sizeof t[n].list);
            memcpy(t[n].sha, d.p[i]->f[k].sha, sizeof t[n].sha);
            for (int o = 0; o < nops && !drop; o++) t[n].check |= !strcmp(ops[o], d.p[i]->name);
            n++;
        }
    if (!rc) rc = pkg_trees_sync(c, t, n, ops, drop ? nops : 0);
    kmfree(t);
    db_free(&d);
    return rc;
}

/* src-ship (lib/pkg/srcdir.c; update_int.h): the source archive's readable copy, after a run.  The archive's SHA-256 from the
 * installed manifest of the package that has it ("" when none has: the copy goes); unpacked again when `pkg install` named that
 * package.  Never an error of the run */
static void src_sync(struct uctx *c, char (*ops)[48], int nops)
{
    struct db d;
    char sha[65] = "";
    int force = 0;
    if (!pkg_src_sync || db_load(&d)) return;
    for (int i = 0; i < d.n && !sha[0]; i++)
        for (int k = 0; k < d.p[i]->nf; k++)
            if (!strcmp(d.p[i]->f[k].path, PKG_SRC_TAR)) {
                strlcpy(sha, d.p[i]->f[k].sha, sizeof sha);
                for (int o = 0; o < nops; o++) force |= !strcmp(ops[o], d.p[i]->name);
                break;
            }
    db_free(&d);
    pkg_src_sync(c, sha, force);
}

static int apply_all(struct uctx *c);
int pkg_apply(struct uctx *c)
{
    int r = apply_all(c);
#ifdef UPD_RING3
    if (!r && !(c->plan && c->plan->first_only)) pkg_own_after(c->m.build);
#endif
    if (!r && c->plan && !c->plan->first_only) {
        struct pkg_plan *p = c->plan;
        int t = trees_sync(c, p->ops, p->mode == PM_RELEASE ? 0 : p->nops, p->mode == PM_REMOVE);
        if (t && p->mode != PM_RELEASE) r = t;          /* an update is in whatever its folders do; `pkg install` says it */
        else if (t) upd_say(c, "Some files of the packages' folders are not here yet; the next update or `pkg install` goes on.");
        src_sync(c, p->ops, p->mode == PM_RELEASE ? 0 : p->nops);      /* src-ship: /usr/src/devios */
    }
#ifdef UPD_RING3
    if (c->plan && !c->plan->first_only && pkg_efi_after) pkg_efi_after();      /* efi-update: devios.efi onto the EFI partition */
#endif
    return r;
}
static int apply_all(struct uctx *c)
{
    struct pkg_plan *p = c->plan;
    struct upd_status *st = upd_sp();
    char line[200], bl[48];
    int kept = 0, rc = 0, done = 0, total = p->npchg + 1;
    uint32_t tr0 = blk_trouble();        /* disk trouble during this run -> check it all */
    nmodq = 0;
    live_why[0] = 0;
#ifdef UPD_RING3
    wait_begin();
    sw_apps_run_begin();
#endif
    ksnprintf(line, sizeof line, "Going back to build %s", c->m.build);
    upd_stage(UPD_APPLYING, 0, p->first_only ? "Updating Software itself first" : BACK(c) ? line :
              p->mode == PM_RELEASE ? "Installing the update" : "Installing");
    upr_on = p->mode == PM_RELEASE;
    upr_fdone = upr_ftotal = 0;
    for (int j = 0; j < p->np && upr_on; j++) {              /* the files this release writes */
        if (p->act[j] != A_INSTALL && p->act[j] != A_UPDATE) continue;
        for (int i = 0; i < p->man[j]->nf; i++) {
            struct ufile *f = upd_ufind(c->m.f, c->m.n, p->man[j]->f[i].path);
            if (f && f->chg == F_CHG) upr_ftotal++;
        }
    }
#ifdef UPD_RING3
    int journal = 0;
    core_run = sw_core_version();
    upd_resuming = RESUME(c);
    if (p->mode == PM_RELEASE && !p->first_only && (rc = journal_on(c, &journal))) return upd_fail(c, rc);
#endif
    if (p->mode == PM_RELEASE && !p->first_only) {
        first_kept(c, 0);
        if (!RESUME(c)) upd_rm_tree(D_PREV);
        if (!RESUME(c)) upd_rm_tree(D_NEXT);
        if ((rc = save_release_meta(c))) {
            ksnprintf(c->why, sizeof c->why, "cannot keep the previous versions for a rollback (%s)", kstrerror(rc));
            return upd_fail(c, rc);
        }
        first_kept(c, 1);
        /* a power cut from here to the end leaves new add-ons that installed.json does not list yet: this
         * release's signed manifest (D_FIRST) trusts them at the next start, whose updater finishes the update */
        if (!vfs_write_all(D_FIRST, c->m.raw, c->m.rawn)) vfs_write_all(D_FIRST ".sig", c->m.sig, c->m.sign);
        vfs_sync();
        /* only the boot modules in kernel.bin changed (the downloads are here now) */
        p->bootmods = 0;
        if (p->kernel_chg && bootmods_only(c, p->bootmods_names, sizeof p->bootmods_names)) {
            p->kernel_chg = 0;
            p->bootmods = 1;
            klog(KLOG_NOTICE, "pkg: the new kernel.bin has this core; only its boot modules (%s) are new: they load "
                 "at the next start, no new core", p->bootmods_names);
        }
#ifdef UPD_RING3
        if (p->kernel_chg) {
            struct ufile *kf = rel_kernel(c);
            char cp[128];
            if (kf) {
                upd_cache_path(cp, sizeof cp, kf->sha, 0);
                p->runs = sw_core_in(cp) == 1 || (kf->chg == F_DONE && sw_core_in(kf->path) == 1);
            }
            p->patched = p->runs && sw_core_patched();
            p->quiet = BACK(c) && (!p->runs || p->patched);
            rel_build(c, 1);                /* before the core goes in: its first start may come before the end of this */
        }
        if (BACK(c)) vfs_unlink(D_AFTER);   /* what the core that waited would have removed */
        if (p->kernel_chg && !p->runs)
#else
        if (p->kernel_chg)
#endif
        keep_core_modules();     /* before any module is written */
#ifdef UPD_RING3
        if (BACK(c)) vfs_write_all(D_UNDO, "", 0);        /* previous/ holds the newer build from now on */
        if (journal && (rc = sw_jr_step(1))) {
            ksnprintf(c->why, sizeof c->why, "cannot write down what this run does (%s)", kstrerror(rc));
            if (BACK(c)) { nmodq = 0; sw_jr_end(); return upd_fail(c, rc); }
            rc = 0;
        }
#endif
    }
    /* packages in the contract's order; unpackaged files with the data */
    for (int stage = 0; stage <= 5; stage++) {
        for (int k = 0; k < p->np; k++) {
            int j = p->order[k];
            struct pman *m = p->man[j];
            if (kc_stage[m->kc] != stage || (p->act[j] != A_INSTALL && p->act[j] != A_UPDATE)) continue;
            if (BACK(c) && (p->nfailed || p->ffail)) break;      /* all or nothing (back_failed) */
            int dep_failed = 0;
            for (int d = 0; d < m->ndep; d++) {
                int ok, x = dep_resolve(c, p, m->deps[d], &ok);
                if (x >= 0 && p->fail[x]) { dep_failed = x + 1; break; }
            }
            if (dep_failed) {
                p->fail[j] = 1;
                klog(KLOG_ERR, "pkg: FAILED %s: %s did not install", m->name, p->man[dep_failed - 1]->name);
                continue;
            }
#ifdef UPD_RING3
            {   /* "Installing Firefox (3 of 12)": the package's own words */
                char hn[64];
                sw_human(m->summary, m->name, hn, sizeof hn);
                ksnprintf(line, sizeof line, "Installing %s (%d of %d)", hn, ++done, total);
            }
#else
            ksnprintf(line, sizeof line, "Installing %s (%d of %d)", m->name, ++done, total);
#endif
            upd_stage(UPD_APPLYING, done * 85 / total, line);
            int r = apply_pkg(c, j, &kept);
            if (r) {
                p->fail[j] = 1;
                p->nfailed++;
                klog(KLOG_ERR, "pkg: FAILED %s: %s; back to %s", m->name, c->why,
                     p->dbi[j] >= 0 ? p->db.p[p->dbi[j]]->version : "not installed");
                set_err(r, c->why);
                int k;
                if (disk_fault(r) && st_try(&p->db.s, m->name, m->version, &k))
                    klog(KLOG_WARN, "pkg: %s %s is tried again at the next check (the disk failed; try %d of %d)",
                         m->name, m->version, k, PKG_TRIES);
                else st_bad(&p->db.s, m->name, m->version, 1);
                ksnprintf(line, sizeof line, "%s did not install: %s", m->name, c->why);
                upd_say(c, line);
            } else p->nchanged++;
        }
        if (stage == 0) {
            for (int i = 0; i < c->m.n; i++) {
                struct ufile *f = &c->m.f[i];
                if (f->pkg >= 0 || f->chg != F_CHG || f->kind == K_RELEASE) continue;
                if (prev_begin(p, "_files", 0) || put_one(c, "_files", f, &kept) < 0) {
                    klog(KLOG_ERR, "pkg: FAILED (files): %s", c->why);
                    p->ffail++;
                    continue;
                }
                f->chg = F_DONE;
            }
        }
    }
#ifdef UPD_RING3
    /* a new nvme.ko and the same core, on the drive it starts from: it goes beside the kernel in the other slot, for one try.
     * What runs was patched or waits for the restart like any add-on (sw_live.c) */
    if (!p->boot_written && !p->disarmed && nvme_beside(c) && upd_boot_write(c)) klog(KLOG_ERR, "pkg: FAILED nvme.ko beside the kernel: %s", c->why);
#endif
    /* boot code or a kernel that no core package carried (a feed without one) */
    if (!p->boot_written && !p->disarmed) {
        int any = 0;
        for (int i = 0; i < c->m.n; i++)
            if (c->m.f[i].chg == F_DONE && (c->m.f[i].kind == K_KERNEL || c->m.f[i].kind == K_BOOT)) any = 1;
        if (any && upd_boot_write(c)) klog(KLOG_ERR, "pkg: FAILED boot code: %s", c->why);
        else if (any) p->boot_written = 1;
    }
#ifdef UPD_RING3
    if (BACK(c) && (p->nfailed || p->ffail)) return back_failed(c);
#endif
    /* packages that go: their hooks, then every file the wanted set lacks */
    for (int d = 0; d < p->db.n; d++) {
        if (p->rm[d] != 1) continue;   /* 3: left out by the install, nothing to remove */
        if (remove_hooks(c, p->db.p[d])) {
            klog(KLOG_ERR, "pkg: FAILED %s: %s", p->db.p[d]->name, c->why);
            p->rm[d] = 0;
            int j = rel_index(c, p->db.p[d]->name);
            if (j >= 0) { p->want[j] = 1; st_removed(&p->db.s, p->db.p[d]->name, 0); }
            for (int k = 0; k < p->db.p[d]->nf; k++)
                for (int o = 0; o < c->old.n; o++)
                    if (c->old.f[o].gone == G_GONE && !strcmp(c->old.f[o].path, p->db.p[d]->f[k].path)) c->old.f[o].gone = 0;
            if (p->mode == PM_REMOVE) rc = -EBUSY;
        } else p->rm[d] = 2;
#ifdef UPD_RING3
        /* the owner had added it, and the older build does not have it: it comes back with one that does */
        if (p->rm[d] == 2 && BACK(c) && !p->db.p[d]->required && !p->db.p[d]->dflt && rel_index(c, p->db.p[d]->name) < 0)
            sw_again_set(p->db.p[d]->name, 1);
#endif
    }
    int removed = 0;
    for (int k = 0; k < c->old.n; k++) {
        struct ufile *o = &c->old.f[k];
        if (o->gone != G_GONE) continue;
        if ((upd_boot_slotted() || p->slotted) && !strncmp(o->path, "/lib/modules/", 13)) {
            /* the new core waits in a slot for its one try; if
             * it fails, the running core starts again and needs its modules:
             * they go once the new core confirms (upd_core_confirmed) */
            defer_removal(o->path);
            o->gone = G_DONE;
            continue;
        }
        const char *own = owner_of(p, o->path);
        int di = db_find(&p->db, own);
        prev_begin(p, own, di >= 0 ? p->db.p[di] : 0);
        int r = prev_save(own, o->path);
        if (r < 0) klog(KLOG_WARN, "pkg: cannot remove %s (%s)", o->path, kstrerror(r));
        else { o->gone = G_DONE; if (!r) removed++; }
    }
    for (int d = 0; d < p->db.n; d++)
        if (p->rm[d] == 2) klog(KLOG_NOTICE, "pkg: remove %s %s", p->db.p[d]->name, p->db.p[d]->version);
    /* the release file, the list, the database */
    int changed = 0;
    for (int i = 0; i < c->m.n; i++) if (c->m.f[i].chg == F_DONE) changed++;
    if (p->first_only)
        return first_done(c, p);
#ifdef UPD_RING3
    sw_jr_room(0);                           /* another program may have filled the disk meanwhile: this was kept for the lists */
#endif
    if (p->mode == PM_RELEASE) {
        struct ufile *f = upd_ufind(c->m.f, c->m.n, P_REL);
        if (f && f->chg == F_CHG) {
            prev_begin(p, "_files", 0);
            if (put_one(c, "_files", f, &kept) >= 0) { f->chg = F_DONE; changed++; }
        } else if (!f) {
            if (c->m.number > 0 && c->m.point > 0) ksnprintf(line, sizeof line, "build=%s\nnumber=%d\npoint=%d\n", c->m.build, c->m.number, c->m.point);
            else if (c->m.number > 0) ksnprintf(line, sizeof line, "build=%s\nnumber=%d\n", c->m.build, c->m.number);
            else ksnprintf(line, sizeof line, "build=%s\n", c->m.build);
            if (vfs_write_all(P_REL, line, strlen(line))) klog(KLOG_ERR, "pkg: the release file could not be written");
        }
        release_lines(c);
        upd_release_stamp(c->m.build, c->m.number, c->m.point);   /* every update is a new build, even a small one */
    }
#ifdef UPD_RING3
    if (journal) vfs_sync();                 /* first the files, then the lists that name them */
    if (p->late) p->late->chg = F_DONE;      /* the lists are the older build's; its updater follows (late_put) */
    if (BACK(c)) list_back(c);
#endif
    list_take(c);
    int r2 = list_save(c);
    if (!r2) r2 = db_save(c);
    if (p->mode == PM_RELEASE && !r2) {
        r2 = vfs_write_all(P_INST, c->m.raw, c->m.rawn);
        if (!r2) r2 = vfs_write_all(P_INSIG, c->m.sig, c->m.sign);
        vfs_write_all(D_FEED, c->m.raw, c->m.rawn);
        vfs_write_all(D_FEEDSIG, c->m.sig, c->m.sign);
        ksnprintf(line, sizeof line, "to=%s\nfrom=%s\nkernel=%d\n", c->inst, c->m.build,
                  p->kernel_chg ? 1 : p->bootmods && p->boot_written ? 2 : 0);    /* 2: boot modules */
        vfs_write_all(D_REL "/build", line, strlen(line));
        vfs_unlink(D_FIRST);                  /* installed.json covers it now */
        vfs_unlink(D_FIRST ".sig");
    }
    vfs_sync();
    /* a port reset or an I/O error during this run (the
     * test laptop's its drive did not boot after one): everything this
     * run wrote is read back before a restart is offered; what does not
     * verify is rolled back */
    if (!r2 && p->mode == PM_RELEASE && (blk_trouble() != tr0 || kcmdline_has("update.verify"))) {
        int bad = verify_applied(c, tr0);
        if (bad) {
            nmodq = 0;
            upd_rm_tree(P_CACHE);
            return undo_apply(c, bad);
        }
    }
#ifdef UPD_RING3
    if (journal && !r2) sw_jr_step(2);
    if (!p->late && !(r2 && journal))        /* a run that goes on needs what is there */
#endif
    upd_rm_tree(P_CACHE);
    if (r2) {
        nmodq = 0;
        ksnprintf(c->why, sizeof c->why, "cannot write the package database (%s)", kstrerror(r2));
        return upd_fail(c, r2);
    }
    if (p->kernel_chg && p->live) live_core_modules();
#ifdef UPD_RING3
    if (p->disarmed || p->patched) modules_back(p->patched);
#endif
    mods_wait = p->kernel_chg && !p->live && !p->runs;
    mods_back = BACK(c);
    mods_reload();                    /* installed.json now lists the new .ko files */
    mods_wait = 0;
#ifdef UPD_RING3
    sw_apps_run_end();                /* auto-update: "update: restarted N programs (M waited for unsaved work)" */
#endif
    int ci = rel_core(c);
    int pending = p->kernel_chg && ci >= 0 && !p->fail[ci] && !p->live && !p->runs;
#ifdef UPD_RING3
    if (p->runs) {                    /* the installed core is the one that runs: nothing of it waits */
        int w = 0;
        for (int i = 0; i < nwq; i++) w |= wq[i].kind != 'm';
        st->core_pending = 0;
        if (!w) { st->restart = 0; st->restart_build[0] = 0; }
        if (sw_core_patched()) {      /* but for what a newer build changed in it while it ran */
            st->restart = 1;
            strlcpy(st->restart_build, c->m.build, sizeof st->restart_build);
            wait_add('c', "core", "", c->m.build, "", "");
        }
    }
#endif
    if (pending) {
        st->core_pending = 1;
        strlcpy(st->restart_build, c->m.build, sizeof st->restart_build);
    }
    int bootmods = p->bootmods && p->boot_written && !pending;
#ifdef UPD_RING3
    if (ci >= 0 && p->boot_written && (bootmods || (p->kernel_chg && p->live))) {    /* live too, where the release has a patch */
        ksnprintf(line, sizeof line, D_PREV "/%s/files/boot/kernel.bin", c->m.pk[ci].name);
        int nb = sw_live_boot_changed(line, "/boot/kernel.bin", p->bootmods_names, sizeof p->bootmods_names);
        if (nb >= 0) bootmods = nb && sw_live_boot(p->bootmods_names, sizeof p->bootmods_names) > 0;
    }
#endif
    if (bootmods) {                   /* the slot holds them; a full restart (no core swap) loads them */
        st->restart = 1;
        strlcpy(st->restart_build, c->m.build, sizeof st->restart_build);      /* --status names it */
        klog(KLOG_NOTICE, "pkg: the new boot modules (%s) wait in the kernel slot: they load at the next start",
             p->bootmods_names);
    }
#ifdef UPD_RING3
    if (p->mode == PM_RELEASE) {      /* why it is not finished, for Software */
        if (bootmods) wait_add('x', p->bootmods_names, "", c->m.build, "core", "boot driver");
        if (pending || st->core_pending || (p->boot_written && !p->live && !p->bootmods && !p->runs)) {
            if (!live_why[0]) core_live(c, live_why, sizeof live_why);      /* the release has no patch: its reason */
            wait_add('c', "core", "", c->m.build, "", BACK(c) ? "" : live_why);
        }
        sw_wait_write(c->m.build, wq, nwq);
        nwq = 0;
    }
#endif
    st->nfiles = 0;
    st->bytes = 0;
    if (p->mode == PM_RELEASE) {
        vfs_unlink(P_SKIP);
        st->skip[0] = 0;
        strlcpy(st->build, c->m.build, sizeof st->build);
        strlcpy(st->built, c->m.built, sizeof st->built);
        st->number = c->m.number;                     /* DeviOS Build N (the feed's "number") */
        upd_pt_set(st, 1, c->m.point);                       /* Build N.point (the feed's "point"), 0: none */
        st->release = c->m.release;
        klog(KLOG_NOTICE, "update: applied %s changed %d removed %d restart %s", c->m.build, changed, removed,
             pending || st->restart == 1 ? "pending" : "no");
        if (st->restart == 2) klog(KLOG_NOTICE, "update: only the desktop program still runs in its old version; it is replaced when no window is open");
        ksnprintf(line, sizeof line, "DeviOS %s is installed: %d package%s changed, %d files, %d removed%s%s%s.",
                  upd_blabel(bl, sizeof bl, c->m.build, c->m.number, c->m.point), p->nchanged + p->nprm, p->nchanged + p->nprm == 1 ? "" : "s",
                  changed, removed, kept ? ", your own settings kept" : "", p->nfailed ? ", some packages failed (see pkg list)" : "",
                  pending ? "; restart to finish (a new core)" : bootmods ? "; its new boot drivers load at the next restart" : "");
        upd_say(c, line);
#ifdef UPD_RING3
        sw_back_done(c);              /* which builds the automatic mode leaves alone from now on */
        if (p->late) {
            late_put(c);
            upd_rm_tree(P_CACHE);
        }
#endif
        if (!pending && st->restart != 1) upd_build_now(c->m.build, c->m.number, c->m.point);   /* the desktop shows it at once */
    }
    upd_stage(st->restart || st->core_pending ? UPD_RESTART : UPD_UPTODATE, 100,
              st->restart == 1 || st->core_pending ? "Restart to finish" :
              st->restart ? "The new desktop program takes over when no window is open" : "Up to date");
    apps_changed();
    if (p->nfailed && !p->nchanged && p->mode != PM_RELEASE) return -EIO;
    return rc;
}

/* ============================================================== rollback */

/* back to the release before the last update (devios-update --rollback):
 * 1 = the last update was not a package one */
/* a rollback stopped between its last two renames */
static void next_settle(void)
{
    struct vfs_stat a, b;
    if (vfs_stat(D_REL "/build", &a) && !vfs_stat(D_NREL "/undone", &b)) {
        upd_rm_tree(D_PREV);
        vfs_rename(D_NEXT, D_PREV);
    }
}

/* the release that runs, kept under next/ before anything moves: its lists, its signed manifest,
 * the package database.  A run that was interrupted (next/ is from this same step) goes on. */
static int next_begin(const char *to, const char *from, const char *kf)
{
    static const char *const meta[][2] = {
        { P_LIST, D_NREL "/update-files.txt" }, { P_INST, D_NREL "/installed.json" },
        { P_INSIG, D_NREL "/installed.json.sig" }, { D_FEED, D_NREL "/feed.json" },
        { D_FEEDSIG, D_NREL "/feed.json.sig" }, { D_STATE, D_NREL "/state.json" } };
    char line[160];
    void *d = 0;
    size_t n = 0;
    struct vfs_stat sb;
    ksnprintf(line, sizeof line, "to=%s\nfrom=%s\nkernel=%s\n", from, to, kf);
    int same = !vfs_read_all(D_NREL "/build", &d, &n, 4096) && n == strlen(line) && !memcmp(d, line, n);
    kmfree(d);
    if (same) { klog(KLOG_NOTICE, "pkg: an interrupted rollback to %s goes on", to); return 0; }
    upd_rm_tree(D_NEXT);
    int rc = vfs_mkdir_p(D_NREL, 0755);
    for (size_t i = 0; i < KARRAY_SIZE(meta) && !rc; i++)
        if (!vfs_stat(meta[i][0], &sb)) rc = upd_copy_file(meta[i][0], meta[i][1]);
    if (!rc && vfs_stat(D_UNDO, &sb)) rc = vfs_write_all(D_NREL "/undo", "", 0);
    if (!rc) rc = vfs_write_all(D_NREL "/build", line, strlen(line));
    vfs_sync();
    return rc;
}

/* one package's database entry goes to next/ with its files */
static int next_manifest(const char *nm)
{
    char a[200], b[200];
    struct vfs_stat sb;
    ksnprintf(b, sizeof b, D_NEXT "/%s", nm);
    int rc = vfs_mkdir_p(b, 0755);
    ksnprintf(a, sizeof a, D_NEXT "/%s/kept", nm);
    if (rc || !vfs_stat(a, &sb)) return rc;
    ksnprintf(a, sizeof a, D_INST "/%s.json", nm);
    ksnprintf(b, sizeof b, D_NEXT "/%s/manifest.json", nm);
    if (!vfs_stat(a, &sb)) rc = upd_copy_file(a, b);
    ksnprintf(a, sizeof a, D_NEXT "/%s/kept", nm);
    return rc ? rc : vfs_write_all(a, "", 0);
}

static int back_all(struct uctx *c);
int pkg_rollback_all(struct uctx *c)
{
    int r = back_all(c);
#ifdef UPD_RING3
    if (!r) pkg_own_after(upd_sp()->build);
#endif
    return r;
}
static int back_all(struct uctx *c)
{
    struct upd_status *st = upd_sp();
    void *d;
    size_t n;
    char to[32] = "", from[32] = "", kf[8] = "0", line[200], *names = 0;
    next_settle();
    if (vfs_read_all(D_REL "/build", &d, &n, 4096)) return 1;
    char *s = d;
    struct vfs_stat ub;
    int fwd = !vfs_stat(D_UNDO, &ub);                  /* undoes a rollback: to the newer one */
    for (char *l = s; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "to=", 3)) strlcpy(to, l + 3, sizeof to);
        else if (!strncmp(l, "from=", 5)) strlcpy(from, l + 5, sizeof from);
        else if (!strncmp(l, "kernel=", 7)) strlcpy(kf, l + 7, sizeof kf);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    ksnprintf(line, sizeof line, fwd ? "Going forward again to build %s" : "Going back to build %s", to);
    upd_stage(UPD_APPLYING, 20, line);
    upd_say(c, line);
    if (!rb_drop) {
        int r = next_begin(to, from, kf);
        if (r) {
            ksnprintf(c->why, sizeof c->why, "cannot keep the version that is left (%s); nothing was changed", kstrerror(r));
            return upd_fail(c, r);
        }
        vfs_unlink(D_AFTER);                /* the old core's files stay */
    }
    int cnt = upd_dir_names(D_PREV, &names), rc = 0, core = 0;
    char *nm = names;
    {   /* going back to an older core: the running one keeps its own modules first */
        char kp[200];
        struct vfs_stat sb;
        int oc = 0;
        for (int i = 0; i < cnt && !oc; i++, nm += strlen(nm) + 1) {
            ksnprintf(kp, sizeof kp, D_PREV "/%s/files/boot/kernel.bin", nm);
            oc = !vfs_stat(kp, &sb);
            ksnprintf(kp, sizeof kp, D_NEXT "/%s/files/boot/kernel.bin", nm);
            if (!oc) oc = !vfs_stat(kp, &sb);          /* an interrupted run had put it back */
        }
        nm = names;
        if (oc && kf[0] == '1' && !rb_keep_core) keep_core_modules();
    }
    for (int i = 0; i < cnt; i++, nm += strlen(nm) + 1) {
        char path[200], mp[200];
        struct vfs_stat sb;
        if (!strcmp(nm, "_release")) continue;
        ksnprintf(path, sizeof path, D_PREV "/%s/files/boot/kernel.bin", nm);   /* the core's package */
        if (!vfs_stat(path, &sb)) core = 1;
        ksnprintf(path, sizeof path, D_NEXT "/%s/files/boot/kernel.bin", nm);
        if (!vfs_stat(path, &sb)) core = 1;
        ksnprintf(mp, sizeof mp, D_PREV "/%s/manifest.json", nm);
        if (!vfs_stat(mp, &sb)) {                       /* a driver that goes back reloads (below) */
            char why[120];
            struct pman *pm = pman_read(mp, why, sizeof why);
            if (pm && pm->kc == KC_MODULE) kind_module(0, pm, "");
            pman_free(pm);
        }
        rb_swap = !rb_drop;
        int r = rb_swap && strcmp(nm, "_files") ? next_manifest(nm) : 0;
        if (!r) r = prev_restore_files(nm);
        rb_swap = 0;
        if (r) { rc = r; ksnprintf(c->why, sizeof c->why, "cannot put %s back (%s)", nm, kstrerror(r)); }
        if (!strcmp(nm, "_files")) continue;
        ksnprintf(mp, sizeof mp, D_PREV "/%s/manifest.json", nm);
        ksnprintf(path, sizeof path, D_INST "/%s.json", nm);
        if (!vfs_stat(mp, &sb)) upd_copy_file(mp, path);
        else vfs_unlink(path);
        klog(KLOG_NOTICE, "pkg: rollback %s", nm);
    }
    kmfree(names);
    static const char *const meta[][2] = {
        { D_REL "/update-files.txt", P_LIST }, { D_REL "/installed.json", P_INST },
        { D_REL "/installed.json.sig", P_INSIG }, { D_REL "/feed.json", D_FEED },
        { D_REL "/feed.json.sig", D_FEEDSIG }, { D_REL "/state.json", D_STATE } };
    for (size_t i = 0; i < KARRAY_SIZE(meta); i++) {
        struct vfs_stat sb;
        if (!vfs_stat(meta[i][0], &sb)) upd_copy_file(meta[i][0], meta[i][1]);
        /* none of it then: a drive installed from media has no installed.json until its first
         * update, and a newer one left behind makes the older core refuse its own modules
         * (the check: no network); the loader then trusts update-files.txt */
        else if (i >= 1) vfs_unlink(meta[i][1]);
    }
    /* rb_keep_core -- the core that runs is the one going back
     * (a failed try, or an apply undone while its core waited in a slot):
     * nothing to write to the boot area and nothing to restart for */
    int kernel = core && (kf[0] == '1' || kf[0] == '2') && !rb_keep_core;
    if (!rc && kernel) rc = upd_boot_write(c);
    if (rc) { nmodq = 0; return upd_fail(c, rc); }
    upd_trust_reset();                                  /* the restored installed.json */
    mods_wait = kernel;
    mods_back = 1;
    mods_reload();
    mods_wait = mods_back = 0;
    vfs_sync();
    if (!rb_drop) {                                     /* what was left is the one to go back to now */
        vfs_write_all(D_NREL "/undone", "", 0);
        upd_rm_tree(D_ROOT "/old-previous");
        vfs_rename(D_PREV, D_ROOT "/old-previous");
        int r = vfs_rename(D_NEXT, D_PREV);
        if (r) klog(KLOG_WARN, "pkg: the left version is not kept: %s", kstrerror(r));
        upd_rm_tree(D_ROOT "/old-previous");
    } else {
        vfs_unlink(D_REL "/build");         /* without it nobody takes the rest for a version to go back to */
        vfs_sync();
        upd_rm_tree(D_PREV);
    }
    vfs_sync();
    if (fwd) vfs_unlink(P_SKIP);
    else vfs_write_all(P_SKIP, from, strlen(from));
    strlcpy(st->skip, fwd ? "" : from, sizeof st->skip);
    strlcpy(st->build, to, sizeof st->build);
    st->built[0] = 0;
    int pt;
    st->number = rel_number_point(&pt);                 /* the restored release file's number= and point= */
    upd_pt_set(st, 1, pt);
    struct db fresh;
    db_load(&fresh);
    for (int j = 0; j < fresh.s.nhidden; j++) ui_app_set_hidden(fresh.s.hidden[j], 1);
    for (int j = 0; j < fresh.n; j++) if (fresh.p[j]->kc == KC_APP) ui_app_set_hidden(fresh.p[j]->app_id, 0);
    cache_refresh(&fresh);
    db_free(&fresh);
    apps_changed();
    if (kernel) { st->core_pending = 1; strlcpy(st->restart_build, to, sizeof st->restart_build); }
    else st->core_pending = 0;
    if (!kernel) upd_build_now(to, st->number, UPD_POINT(st));        /* the desktop shows the earlier build again */
    klog(KLOG_NOTICE, "update: rolled back to %s from %s restart %s", to, from, kernel ? "pending" : "no");
#ifdef UPD_RING3
    {   /* nothing of the newer build waits any more */
        struct sw_wait cw;
        memset(&cw, 0, sizeof cw);
        cw.kind = 'c';
        strlcpy(cw.id, "core", sizeof cw.id);
        strlcpy(cw.to, to, sizeof cw.to);
        sw_wait_write(to, &cw, kernel ? 1 : 0);
        sw_offer_drop();
    }
#endif
    ksnprintf(line, sizeof line, "Build %s is back%s", to, kernel ? "; restart to finish." : ".");
    upd_say(c, line);
    upd_stage(kernel ? UPD_RESTART : UPD_UPTODATE, 100, line);
    return 0;
}

/* ============================================== install, remove, rollback */
/* the applied release (feed.json) into c->m, verified */
static int load_applied(struct uctx *c)
{
    void *d = 0, *s = 0;
    size_t n = 0, sn = 0;
    if (vfs_read_all(D_FEED, &d, &n, MAN_MAX) || vfs_read_all(D_FEEDSIG, &s, &sn, 1024)) {
        kmfree(d);
        ksnprintf(c->why, sizeof c->why, "there is no package database yet: `pkg update` (or Software Update) sets it up");
        return -ENOENT;
    }
    int rc = upd_load_key(c);
    if (!rc && !upd_sig_ok(c, d, n, s, sn)) {
        ksnprintf(c->why, sizeof c->why, "the saved release (%s) does not match its signature", D_FEED);
        rc = -EBADMSG;
    }
    if (!rc) rc = upd_man_parse(&c->m, d, n, c->why, sizeof c->why);
    if (!rc && (c->m.pkg_format != 1 || !c->m.npk)) {
        ksnprintf(c->why, sizeof c->why, "the saved release has no packages");
        rc = -EPROTO;
    }
    if (!rc) {
        c->m.raw = d;
        c->m.rawn = n;
        c->m.sig = s;
        c->m.sign = sn;
    } else {
        kmfree(d);
        kmfree(s);
    }
    upd_inst_read(c->inst, sizeof c->inst);
    return rc;
}

static int op_run(int mode, const char *const *names, int n, int out)
{
    char line[200];
    if (!upd_installed()) {
        if (out >= 0) p_dprintf(out, "This copy of DeviOS runs from netboot media: nothing is installed here.\n");
        op_busy = 0;
        return -ENODEV;
    }
#ifdef UPD_RING3
    if (!sw_there()) {              /* the add-on update.ko did not load (updmod.h) */
        strlcpy(last_err, "This start cannot install anything\nThe part that installs did not start. Restart the computer; "
                "if that does not help, press F8 at the start.", sizeof last_err);
        if (out >= 0) p_dprintf(2, "pkg: this start cannot install anything: the add-on update.ko is not loaded (dmesg says why)\n");
        op_busy = 0;
        gen++;
        return -ENODEV;
    }
#endif
    if (upd_enter()) {
        set_err(-EBUSY, "another update is running");
        if (out >= 0) p_dprintf(2, "pkg: another update is running (see Software)\n");
        op_busy = 0;
        gen++;
        return -EBUSY;
    }
#ifdef UPD_RING3
    if (sw_jr_open()) {             /* an update that the power stopped is finished first (the daemon does it) */
        set_err(-EBUSY, "an update that was interrupted is finished first");
        if (out >= 0) p_dprintf(2, "pkg: an update that was interrupted is finished first; try again in a minute\n");
        op_busy = 0;
        gen++;
        upd_leave();
        return -EBUSY;
    }
#endif
    op_busy = 1;
    gen++;
#ifdef UPD_RING3
    sw_cancel_clear();              /* a Cancel meant for an update is not for this */
#endif
    struct upd_status *ss = upd_sp();
    int was = ss->state, was_n = ss->nfiles;
    uint64_t was_b = ss->bytes;
#ifdef UPD_RING3
    vfs_unlink(D_OPERR);
    pkg_now_clear();
    upd_stage(mode == PM_INSTALL ? UPD_FETCHING : UPD_APPLYING, 0, "Getting ready");    /* seen at once */
#endif
    struct uctx *c = upd_ctx_new(out);
    int rc = c ? 0 : -ENOMEM;
    last_err[0] = 0;
    if (!rc) rc = load_applied(c);
    if (!rc) rc = plan_build(c, mode, names, n);
    struct pkg_plan *p = c ? c->plan : 0;
    if (!rc && !p->nfchg && !p->nrmf && !p->nprm && !p->npchg) {
        ksnprintf(line, sizeof line, mode == PM_INSTALL ? "%s: already installed." : "%s: nothing to remove.", names[0]);
        upd_say(c, line);
        db_save(c);
        if (mode == PM_INSTALL) rc = trees_sync(c, p->ops, p->nops, 0);  /* tree packages: their folders read again */
        if (mode == PM_INSTALL) src_sync(c, p->ops, p->nops);            /* src-ship: `pkg install src` unpacks it again */
    } else if (!rc) {
        plan_lines(c);
#ifdef UPD_RING3
        pkg_now_write(c);
#endif
        upd_sp()->nfiles = p->nfchg;
        if (p->nfchg) {
            c->url[0] = 0;
            rc = upd_feed_url(c);
            if (!rc) rc = upd_do_fetch(c);
            else upd_fail(c, rc);
            if (rc == -ENOENT) {
                ksnprintf(c->why, sizeof c->why, "the update server no longer has this build's files: install the "
                          "newest update first");
            }
        }
#ifdef UPD_RING3
        if (!rc && sw_cancel_asked()) { ksnprintf(c->why, sizeof c->why, "cancelled"); rc = upd_fail(c, -ECANCELED); }
#endif
        if (!rc) rc = pkg_apply(c);
    }
#ifdef UPD_RING3
    if (rc == -ECANCELED) ss->error[0] = 0;                /* no failure, and not the update's */
    else
#endif
    if (rc && c) {
        set_err(rc, c->why);
        for (int i = 0; i < n; i++) klog(KLOG_ERR, "pkg: FAILED %s: %s", names[i], c->why);
        if (out >= 0) p_dprintf(2, "pkg: %s\n", c->why);
#ifdef UPD_RING3
        vfs_write_all(D_OPERR, last_err, strlen(last_err));     /* the window is another process */
        ss->error[0] = 0;                                       /* its Updates page is about updates */
#endif
    }
    if (rc || ss->state == UPD_APPLYING || ss->state == UPD_FETCHING || ss->state == UPD_CHECKING)
        upd_stage(ss->restart || ss->core_pending ? UPD_RESTART : UPD_UPTODATE, 100,
                  ss->restart == 1 || ss->core_pending ? "Restart to finish" :
                  ss->restart ? "The new desktop program takes over when no window is open" : "Up to date");
    if (was == UPD_AVAILABLE && !ss->core_pending) {     /* the update on offer is still on offer */
        ss->nfiles = was_n;
        ss->bytes = was_b;
        upd_stage(UPD_AVAILABLE, 0, "An update is available");
    }
#ifdef UPD_RING3
    pkg_now_clear();
#endif
    upd_ctx_free(c);
    op_busy = 0;
    gen++;
    upd_leave();
    upd_bump();
    return rc;
}

int pkg_install(const char *const *names, int n, int out) { return op_run(PM_INSTALL, names, n, out); }
int pkg_remove(const char *const *names, int n, int out) { return op_run(PM_REMOVE, names, n, out); }

/* one package back to the version before its last change; from/to: its
 * versions ("none" when it was not installed before) */
static int rollback_one(const char *name, int out, char *from_ver, char *to_ver, size_t vcap)
{
    char d[160], f[200], why[160], line[200];
    struct vfs_stat sb;
    if (!upd_installed() || !name_ok(name) || upd_enter()) {
        op_busy = 0;
        gen++;
        return !upd_installed() ? -ENODEV : !name_ok(name) ? -EINVAL : -EBUSY;
    }
    op_busy = 1;
    gen++;
    struct uctx *c = upd_ctx_new(out);
    struct db db;
    int rc = c ? 0 : -ENOMEM;
    db_load(&db);
    pdir_of(name, d, sizeof d);
    ksnprintf(f, sizeof f, "%s/manifest.json", d);
    int had = !vfs_stat(f, &sb);
    ksnprintf(f, sizeof f, "%s/new", d);
    int was_new = !vfs_stat(f, &sb);
    int di = db_find(&db, name);
    if (!rc && !had && !was_new) {
        ksnprintf(c->why, sizeof c->why, "%s has no previous version to go back to", name);
        rc = -ENOENT;
    }
    struct pman *old = 0, *cur = di >= 0 ? db.p[di] : 0;
    if (!rc && cur && cur->kc == KC_MODULE) {
        /* the loader trusts only the .ko files of the installed build's signed manifest: an older
         * driver alone would not load at the next boot (no network on the test laptop) */
        ksnprintf(c->why, sizeof c->why, "%s is a driver: it goes back with the whole last update "
                  "(devios-update --rollback)", name);
        rc = -EPERM;
    }
    if (!rc && had) {
        ksnprintf(f, sizeof f, "%s/manifest.json", d);
        old = pman_read(f, why, sizeof why);
        if (!old) { strlcpy(c->why, why, sizeof c->why); rc = -EIO; }
    }
    if (!rc && cur && (cur->kc == KC_APP || cur->kc == KC_MODULE) && !old) rc = remove_hooks(c, cur);
    if (!rc) rc = prev_restore_files(name);
    if (!rc) {
        /* the list: the old manifest's files in, the current one's out */
        struct uman l;
        memset(&l, 0, sizeof l);
        if (!upd_list_load(&l)) {
            c->have_list = 1;
            c->old = l;
            for (int k = 0; k < c->old.n; k++) {
                struct ufile *o = &c->old.f[k];
                if (cur && pman_file(cur, o->path) && !(old && pman_file(old, o->path))) o->gone = G_DONE;
            }
            /* old files: rewrite their entries (a fake release of the old manifest's files) */
            if (old && old->nf) {
                c->m.f = kcalloc((size_t)old->nf, sizeof *c->m.f);
                for (int i = 0; c->m.f && i < old->nf; i++) {
                    c->m.f[i].path = old->f[i].path;
                    c->m.f[i].size = old->f[i].size;
                    memcpy(c->m.f[i].sha, old->f[i].sha, 65);
                    c->m.f[i].chg = F_DONE;
                    c->m.f[i].pkg = -1;
                }
                if (c->m.f) {
                    c->m.n = old->nf;
                    for (int i = 1; i < c->m.n; i++) {          /* sorted, for the lookups */
                        struct ufile x = c->m.f[i];
                        int k = i - 1;
                        while (k >= 0 && strcmp(c->m.f[k].path, x.path) > 0) { c->m.f[k + 1] = c->m.f[k]; k--; }
                        c->m.f[k + 1] = x;
                    }
                }
            }
            rc = list_save(c);
            kmfree(c->m.f);
            c->m.f = 0;
            c->m.n = 0;
        }
    }
    if (!rc) {
        ksnprintf(f, sizeof f, D_INST "/%s.json", name);
        if (old) rc = vfs_write_all(f, old->raw, old->rawn);
        else vfs_unlink(f);
        if (cur) st_bad(&db.s, name, cur->version, 1);
        if (!old) st_removed(&db.s, name, 1);
        struct pman *app = old ? old : cur;
        if (app && app->kc == KC_APP) { st_hidden(&db.s, app->app_id, !old); ui_app_set_hidden(app->app_id, !old); }
        state_save(&db.s);
        if (old && old->kc == KC_APP) kind_app(old, cur ? cur->version : "");
        if (old && old->kc == KC_CORE && pman_file(old, "/boot/kernel.bin")) {
            rc = upd_boot_write(c);
            if (!rc) { upd_sp()->core_pending = 1; strlcpy(upd_sp()->restart_build, old->version, sizeof upd_sp()->restart_build); }
        }
        upd_rm_tree(d);
        vfs_sync();
        klog(KLOG_NOTICE, "pkg: rollback %s %s -> %s", name, cur ? cur->version : "none", old ? old->version : "none");
        if (from_ver) strlcpy(from_ver, cur ? cur->version : "none", vcap);
        if (to_ver) strlcpy(to_ver, old ? old->version : "none", vcap);
        ksnprintf(line, sizeof line, "%s is back at %s%s.", name, old ? old->version : "not installed",
                  cur ? " (the newer version will be skipped by updates)" : "");
        upd_say(c, line);
    }
    if (rc && c) {
        set_err(rc, c->why);
        klog(KLOG_ERR, "pkg: FAILED %s: %s", name, c->why);
        if (out >= 0) p_dprintf(2, "pkg: %s\n", c->why);
    }
    pman_free(old);
    db_free(&db);
    struct db fresh;
    db_load(&fresh);
    cache_refresh(&fresh);
    db_free(&fresh);
    apps_changed();
    upd_ctx_free(c);
    op_busy = 0;
    gen++;
    upd_leave();
    upd_bump();
    return rc;
}

#ifdef UPD_RING3
/* 1: a file of the package is the owner's own build, and the set before it is back */
static int own_app_back(const char *name)
{
    struct own *o = kzalloc(sizeof *o);
    struct db db;
    char why[200];
    int hit = 0;
    if (o && !own_read(o, why, sizeof why) && (o->now || o->trial)) {
        db_load(&db);
        int di = db_find(&db, name);
        for (int s = 0; di >= 0 && s < o->nset; s++) {
            if (o->set[s].id != o->now && o->set[s].id != o->trial) continue;
            for (int i = 0; i < o->set[s].nfile; i++)
                for (int k = 0; k < db.p[di]->nf; k++) hit |= !strcmp(db.p[di]->f[k].path, o->set[s].file[i].path);
        }
        db_free(&db);
        if (hit) {
            int r = own_back(o, o->trial ? o->now : o->before, OWN_GIVEN_UP, 0, why, sizeof why);
            klog(r < 0 ? KLOG_ERR : KLOG_NOTICE, "pkg: %s is the owner's own build: %s", name, r < 0 ? why : "what was before it is back");
            hit = r >= 0;
        }
    }
    kmfree(o);
    return hit;
}
#endif
int pkg_rollback(const char *name, char *from_ver, char *to_ver, size_t cap)
{
    long fr;
#ifdef UPD_RING3
    if (own_app_back(name)) {                         /* its program is the owner's own: that goes back, not DeviOS's */
        if (cap) { strlcpy(from_ver, "own", cap); strlcpy(to_ver, "before", cap); }
        return 0;
    }
#endif
    if (UPD_FWD("pkg_rollback", name, from_ver, to_ver, cap, &fr)) return (int)fr;
    return rollback_one(name, -1, from_ver, to_ver, cap);
}

/* the core's own copy, whatever runs (updmod.c: an updater
 * package that does not check in goes back to its previous version) */
int pkg_rollback_updater(char *from_ver, char *to_ver, size_t cap)
{
    struct db db;
    char name[48] = "";
    db_load(&db);
    for (int i = 0; i < db.n && !name[0]; i++)
        for (int k = 0; k < db.p[i]->nf; k++)
            if (upd_is_updater_file(db.p[i]->f[k].path)) { strlcpy(name, db.p[i]->name, sizeof name); break; }
    db_free(&db);
    return name[0] ? rollback_one(name, -1, from_ver, to_ver, cap) : -ENOENT;
}

#ifdef UPD_RING3
/* Software's installs and removals wait in D_QUEUE until nothing
 * else runs, and the daemon does them: choosing an app while an update
 * downloads is no dead end, and closing the window ends nothing halfway */
int pkg_queued(const char *name)
{
    char path[160];
    void *d = 0;
    size_t n = 0;
    int op = 0;
    ksnprintf(path, sizeof path, D_QUEUE "/%s", name);
    if (!vfs_read_all(path, &d, &n, 16) && n) op = ((char *)d)[0] == 'r' ? PKG_OP_REMOVE : PKG_OP_INSTALL;
    kmfree(d);
    return op;
}

void pkg_unqueue(const char *name)
{
    char path[160];
    ksnprintf(path, sizeof path, D_QUEUE "/%s", name);
    vfs_unlink(path);
    gen++;
}

static int pkg_queue(int op, const char *name)
{
    char path[160];
    ksnprintf(path, sizeof path, D_QUEUE "/%s", name);
    vfs_mkdir_p(D_QUEUE, 0755);
    int rc = vfs_write_all(path, op == PKG_OP_REMOVE ? "r\n" : "i\n", 2);
    if (!rc && (rc = sw_daemon_request("queue"))) vfs_unlink(path);       /* no daemon: the window does it itself */
    gen++;
    return rc;
}

int pkg_needed_by(const char *name, char *who, size_t cap)
{
    struct db db;
    int n = 0;
    size_t l = strlen(name), k = 0;
    who[0] = 0;
    db_load(&db);
    for (int i = 0; i < db.n; i++) {
        struct pman *m = db.p[i];
        int needs = 0;
        for (int d = 0; d < m->ndep && !needs; d++)
            needs = !strncmp(m->deps[d], name, l) && (!m->deps[d][l] || strchr(" <>=~", m->deps[d][l]));
        if (!needs) continue;
        char h[64];
        sw_human(m->summary, m->name, h, sizeof h);
        if (n < 3) { ksnprintf(who + k, cap - k, "%s%s", n ? ", " : "", h); k = strlen(who); }
        n++;
    }
    db_free(&db);
    if (n > 3) ksnprintf(who + k, cap - k, " and %d more", n - 3);
    return n;
}

/* the daemon, when nothing runs: the one asked for first; 1 = there was one */
int pkg_queue_run(void)
{
    char *names = 0, path[160], nm[48] = "";
    int64_t t = 0;
    int n = upd_dir_names(D_QUEUE, &names);
    const char *s = names;
    for (int i = 0; i < n; i++, s += strlen(s) + 1) {
        struct vfs_stat sb;
        ksnprintf(path, sizeof path, D_QUEUE "/%s", s);
        if (!name_ok(s) || vfs_stat(path, &sb) || (nm[0] && sb.mtime >= t)) continue;
        strlcpy(nm, s, sizeof nm);
        t = sb.mtime;
    }
    kmfree(names);
    if (!nm[0] || upd_enter()) return 0;           /* the Catalog or a terminal is at work: a second later again */
    upd_leave();
    int op = pkg_queued(nm);
    const char *v[1] = { nm };
    pkg_unqueue(nm);
    klog(KLOG_NOTICE, "pkg: %s %s, as asked in Software", op == PKG_OP_REMOVE ? "removing" : "installing", nm);
    int rc = op == PKG_OP_REMOVE ? pkg_remove(v, 1, -1) : pkg_install(v, 1, -1);
    if (rc != -EBUSY) return 1;
    ksnprintf(path, sizeof path, D_QUEUE "/%s", nm);            /* something was quicker: it waits on */
    vfs_write_all(path, op == PKG_OP_REMOVE ? "r\n" : "i\n", 2);
    return 0;
}

/* the window: its copy of the lists again when another process changed them */
void pkg_reload(void)
{
    static int64_t t[3];
    static uint64_t z[3];
    static const char *const f[3] = { D_STATE, D_FEED, D_OPERR };
    int chg = 0;
    for (int i = 0; i < 3; i++) {
        struct vfs_stat sb;
        if (vfs_stat(f[i], &sb)) { sb.mtime = 0; sb.size = 0; }
        if (sb.mtime == t[i] && sb.size == z[i]) continue;
        t[i] = sb.mtime;
        z[i] = sb.size;
        chg = 1;
    }
    if (!chg || op_busy) return;
    void *d = 0;
    size_t n = 0;
    last_err[0] = 0;
    if (!vfs_read_all(D_OPERR, &d, &n, sizeof last_err - 1) && n) { memcpy(last_err, d, n); last_err[n] = 0; }
    kmfree(d);
    struct db db;
    db_load(&db);
    cache_refresh(&db);                            /* gen: the window's next look takes it */
    db_free(&db);
}

void pkg_error_seen(void)
{
    if (!last_err[0]) return;
    last_err[0] = 0;
    vfs_unlink(D_OPERR);
}
#endif

/* ----------------------------------------------------- the worker task */
static char spawn_name[48];
static void op_task(void *arg)
{
    int op = (int)(uintptr_t)arg;
    long fr;
    if (UPD_FWD("pkg_op", op, spawn_name, 0, 0, &fr)) { op_busy = 0; gen++; return; }
    const char *nm[1];
    nm[0] = spawn_name;
    if (op == PKG_OP_INSTALL) pkg_install(nm, 1, -1);
    else if (op == PKG_OP_REMOVE) pkg_remove(nm, 1, -1);
    else if (op == PKG_OP_ROLLBACK) rollback_one(spawn_name, -1, 0, 0, 0);
}

void pkg_spawn(int op, const char *name)
{
    if (op_busy || !name || !name_ok(name)) return;
#ifdef UPD_RING3
    if (sw_mode == SW_GUI && op != PKG_OP_ROLLBACK && !pkg_queue(op, name)) return;
#endif
    strlcpy(spawn_name, name, sizeof spawn_name);
    op_busy = 1;            /* until the task runs (it sets it itself) */
    gen++;
    task_spawn("pkg", op_task, (void *)(uintptr_t)op, 64 * 1024);
}

/* ================================================================ lists */
/* what comes when a package is installed: it and what it needs
 * that is not here, on the disk and to download */
static void need_sum(struct uman *m, struct pman **pm, struct pkg_info *v, int j, uint8_t *seen, struct pkg_info *x)
{
    if (seen[j] || !pm[j]) return;
    seen[j] = 1;
    x->nneed++;
    x->need_bytes += v[j].bytes;
    for (int i = 0; i < pm[j]->nf; i++) {
        struct ufile *f = upd_ufind(m->f, m->n, pm[j]->f[i].path);
        if (f) x->need_xfer += upd_xfer_size(m, f);
    }
    for (int d = 0; d < pm[j]->ndep; d++) {
        size_t l = 0;
        while (pm[j]->deps[d][l] && pm[j]->deps[d][l] != ' ') l++;
        for (int k = 0; k < m->npk; k++)
            if (!v[k].installed && strlen(m->pk[k].name) == l && !strncmp(m->pk[k].name, pm[j]->deps[d], l))
                need_sum(m, pm, v, k, seen, x);
    }
}

/* section "On request": a package for certain computers.  It is listed where it is installed, and where a line of /etc/devios/offers is its name */
#define P_OFFERS "/etc/devios/offers"
static int not_offered(const struct pkg_info *x, const char *offers)
{
    size_t l = strlen(x->name);
    if (x->installed || strcmp(x->section, "On request")) return 0;
    for (const char *p = offers; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : 0) if (!strncmp(p, x->name, l) && (!p[l] || p[l] == '\n' || p[l] == '\r')) return 0;
    return 1;
}
int pkg_list_all(struct pkg_info **out)
{
    struct uman m;
    struct db db;
    void *d;
    size_t n;
    char why[160], path[128];
    *out = 0;
    memset(&m, 0, sizeof m);
    db_load(&db);
    int have = !vfs_read_all(D_FEED, &d, &n, MAN_MAX);
    if (!have && !vfs_read_all(P_INST, &d, &n, MAN_MAX)) have = 1;
    if (have && upd_man_parse(&m, d, n, why, sizeof why)) { upd_man_free(&m); memset(&m, 0, sizeof m); }
    if (have) kmfree(d);
    struct pkg_info *v = kcalloc((size_t)(m.npk + db.n) + 1, sizeof *v);
    struct pman **pms = kcalloc((size_t)m.npk + 1, sizeof *pms);
    if (!v || !pms) { kmfree(v); kmfree(pms); upd_man_free(&m); db_free(&db); return -ENOMEM; }
    int cnt = 0;
    for (int j = 0; j < m.npk; j++) {
        struct pkg_info *x = &v[cnt++];
        strlcpy(x->name, m.pk[j].name, sizeof x->name);
        strlcpy(x->version, m.pk[j].version, sizeof x->version);
        strlcpy(x->kind, m.pk[j].kind, sizeof x->kind);
        x->number = m.pk[j].number;
        ksnprintf(path, sizeof path, D_MAN "/%s.json", m.pk[j].sha);
        struct pman *pm = pms[j] = pman_read(path, why, sizeof why);
        int di = db_find(&db, x->name);
        struct pman *src = di >= 0 ? db.p[di] : pm;
        if (src) {
            strlcpy(x->summary, src->summary, sizeof x->summary);
            strlcpy(x->section, src->section, sizeof x->section);
            strlcpy(x->app_id, src->app_id, sizeof x->app_id);
            x->required = src->required;
            x->dflt = src->dflt;
            x->nfiles = src->nf;
            for (int i = 0; i < src->nf; i++) x->bytes += src->f[i].size;
        }
        if (di >= 0) {
            x->installed = 1;
            strlcpy(x->inst_version, db.p[di]->version, sizeof x->inst_version);
            if (!strcmp(x->inst_version, x->version)) x->inst_number = x->number;
        }
        x->removed = strs_has(db.s.removed, db.s.nremoved, x->name);
        x->bad = st_is_bad(&db.s, x->name, x->version);
    }
    for (int j = 0; j < m.npk; j++) {
        uint8_t *seen = v[j].installed ? 0 : kzalloc((size_t)m.npk + 1);
        if (seen) need_sum(&m, pms, v, j, seen, &v[j]);
        kmfree(seen);
    }
    for (int j = 0; j < m.npk; j++) pman_free(pms[j]);
    kmfree(pms);
    for (int i = 0; i < db.n; i++) {
        int found = 0;
        for (int j = 0; j < cnt && !found; j++) found = !strcmp(v[j].name, db.p[i]->name);
        if (found) continue;
        struct pkg_info *x = &v[cnt++];
        struct pman *src = db.p[i];
        strlcpy(x->name, src->name, sizeof x->name);
        strlcpy(x->inst_version, src->version, sizeof x->inst_version);
        strlcpy(x->kind, src->kind, sizeof x->kind);
        strlcpy(x->summary, src->summary, sizeof x->summary);
        strlcpy(x->section, src->section, sizeof x->section);
        strlcpy(x->app_id, src->app_id, sizeof x->app_id);
        x->installed = 1;
        x->required = src->required;
        x->nfiles = src->nf;
        for (int k = 0; k < src->nf; k++) x->bytes += src->f[k].size;
    }
    upd_man_free(&m);
    db_free(&db);
    void *of = 0;
    size_t on;
    int k = 0;
    if (vfs_read_all(P_OFFERS, &of, &on, 4096)) of = 0;                 /* one extra NUL byte is behind it */
    for (int i = 0; i < cnt; i++) if (!not_offered(&v[i], of)) { if (k != i) v[k] = v[i]; k++; }
    kmfree(of);
    *out = v;
    return k;
}

/* ============================================================== command */
static void human(uint64_t b, char *out, size_t cap)
{
    if (b < 10240) ksnprintf(out, cap, "%llu B", (unsigned long long)b);
    else upd_mb(b, out, cap);
}

static int cmd_list(int which)
{
    struct pkg_info *v;
    int n = pkg_list_all(&v);
    if (n < 0) { p_dprintf(2, "pkg: %s\n", kstrerror(n)); return 1; }
    if (!n) {
        p_printf("No packages known yet: `pkg update` (or Software) reads them from the update feed.\n");
        kmfree(v);
        return 0;
    }
    p_printf("%-18s %-10s %-10s %-10s %9s  %s\n", "NAME", "FROM", "KIND", "STATE", "SIZE", "SUMMARY");
    for (int i = 0; i < n; i++) {
        struct pkg_info *x = &v[i];
        if ((which == 1 && !x->installed) || (which == 2 && x->installed)) continue;
        char sz[24];
        const char *state = x->installed ? (x->version[0] && strcmp(x->version, x->inst_version) ? "outdated" : "installed")
                                         : x->removed ? "removed" : "available";
        human(x->bytes, sz, sizeof sz);
        char from[16];
        int nb = x->installed ? x->inst_number : x->number;      /* Build N, never the release number */
        if (nb > 0) ksnprintf(from, sizeof from, "Build %d", nb);
        else strlcpy(from, "-", sizeof from);
        p_printf("%-18s %-10s %-10s %-10s %9s  %s%s%s\n", x->name, from, x->kind, state, sz,
                 x->summary, x->required ? " [base]" : "", x->bad ? " [skipped: it failed]" : "");
    }
    kmfree(v);
    return 0;
}

/* the DeviOS Build the feed names for this version of a package, 0: none */
static int feed_number(const char *name, const char *version)
{
    void *d;
    size_t len;
    char why[160];
    struct uman r;
    int nb = 0;
    memset(&r, 0, sizeof r);
    if (vfs_read_all(D_FEED, &d, &len, MAN_MAX)) return 0;
    if (!upd_man_parse(&r, d, len, why, sizeof why))
        for (int j = 0; j < r.npk; j++)
            if (!strcmp(r.pk[j].name, name) && !strcmp(r.pk[j].version, version)) nb = r.pk[j].number;
    upd_man_free(&r);
    kmfree(d);
    return nb;
}

static int cmd_info(const char *name)
{
    char path[128], why[160];
    struct db db;
    db_load(&db);
    int di = db_find(&db, name);
    struct pman *m = 0;
    if (di < 0) {
        void *d;
        size_t len;
        struct uman r;
        memset(&r, 0, sizeof r);
        if (!vfs_read_all(D_FEED, &d, &len, MAN_MAX)) {
            if (!upd_man_parse(&r, d, len, why, sizeof why))
                for (int j = 0; j < r.npk && !m; j++)
                    if (!strcmp(r.pk[j].name, name)) {
                        ksnprintf(path, sizeof path, D_MAN "/%s.json", r.pk[j].sha);
                        m = pman_read(path, why, sizeof why);
                    }
            upd_man_free(&r);
            kmfree(d);
        }
    }
    struct pman *x = di >= 0 ? db.p[di] : m;
    if (!x) { p_dprintf(2, "pkg: no package %s\n", name); db_free(&db); return 1; }
    int nb = feed_number(x->name, x->version);
    char from[32];
    if (nb > 0) ksnprintf(from, sizeof from, "DeviOS Build %d", nb);
    else strlcpy(from, "an earlier build", sizeof from);
    p_printf("Name:      %s\nFrom:      %s\nKind:      %s\nSection:   %s\nSummary:   %s\nState:     %s%s\n",
             x->name, from, x->kind, x->section, x->summary, di >= 0 ? "installed" : "not installed",
             x->required ? " (base system: cannot be removed)" : "");
    if (x->app_id[0]) p_printf("App:       %s\n", x->app_id);
    if (x->mod_name[0]) p_printf("Module:    %s\n", x->mod_name);
    for (int d = 0; d < x->ndep; d++) p_printf("Depends:   %s\n", x->deps[d]);
    p_printf("Files:     %d\n", x->nf);
    for (int i = 0; i < x->nf; i++) {
        char sz[24];
        human(x->f[i].size, sz, sizeof sz);
        p_printf("  %-56s %9s\n", x->f[i].path, sz);
    }
    char d2[160], f[200];
    struct vfs_stat sb;
    pdir_of(name, d2, sizeof d2);
    ksnprintf(f, sizeof f, "%s/manifest.json", d2);
    if (!vfs_stat(f, &sb)) {
        struct pman *o = pman_read(f, why, sizeof why);
        if (o) p_printf("Previous:  an earlier version is kept (pkg rollback %s)\n", name);
        pman_free(o);
    }
    pman_free(m);
    db_free(&db);
    return 0;
}

/* pkg verify --strays [--all]: files on the disk that belong to a package of the release that is not installed, and
 * to no installed one.  An install that copied a running system (dv-install --hand from an image that carried every
 * program) left such files:  Only looks: under /usr/bin, /usr/lib, the boot jobs and the launchers (--all: every path).
 * Exit 0: none, 1: some, 2: no release known yet.  With --remove NAME... (strays_remove): 0 all of them removed, 1 some kept. */
static int stray_dir(const char *p)
{
    static const char *const dirs[] = { "/usr/bin/", "/usr/lib/", "/usr/share/devios/boot-jobs.d/", "/usr/share/applications/" };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) if (!strncmp(p, dirs[i], strlen(dirs[i]))) return 1;
    return 0;
}

int apk_inst_owns(const char *const *paths, int n, uint8_t *hit);     /* apk.c (apk_want.c: none, in Recovery) */

/* pkg verify --strays --remove NAME...: the files the list names for each NAME, a package of the release that is not
 * installed here, go.  Never a file under /home or /root, never one an installed package (or Alpine's) has, never a
 * folder, never one of the computer's own files (the installer's own-files list, when the drive has it).  A package
 * one of whose listed files runs now (a program, or a path on a running command line: the script an interpreter runs) keeps all of its files: the
 * command says which runs and goes on with the next NAME.  The removed paths leave the installed list too
 * (/var/lib/devios/update-files.txt), so that no check counts them as damage.  Says each file it removes. */
struct runp { int pid; char path[160]; };
#ifdef UPD_RING3
#ifndef NR_readlink
#define NR_readlink 89
#endif
#endif
/* the programs that run now: /proc/PID/exe, and for a script the file its interpreter runs: every path on the command lines of
 * /proc/procs ("pid ppid pgid state ring3 start_ms cpu_ms rss_kb tty name<TAB>cmdline"; DeviOS has no /proc/PID/cmdline).
 * -1: this build cannot tell */
static int runs_now(struct runp *v, int max)
{
#ifdef UPD_RING3
    char *nms = 0, p[64];
    int cnt = upd_dir_names("/proc", &nms), k = 0;
    const char *s = nms;
    if (cnt <= 0 || !nms) { kmfree(nms); return -1; }        /* no /proc to look at: it cannot tell */
    for (int i = 0; i < cnt && k < max; i++, s += strlen(s) + 1) {
        if (s[0] < '0' || s[0] > '9') continue;
        int pid = 0;
        for (const char *q = s; *q >= '0' && *q <= '9'; q++) pid = pid * 10 + (*q - '0');
        ksnprintf(p, sizeof p, "/proc/%s/exe", s);
        long n = dv_syscall(NR_readlink, (long)p, (long)v[k].path, (long)sizeof v[k].path - 1, 0, 0, 0);
        if (n > 0) { v[k].path[n] = 0; v[k++].pid = pid; }
    }
    kmfree(nms);
    if (!k) return -1;                                       /* not even this process: it cannot tell */
    void *d = 0;
    size_t dn = 0;
    if (!vfs_read_all("/proc/procs", &d, &dn, 1u << 20) && d) {
        const char *t = d, *end = t + dn;
        while (t < end && k < max) {
            const char *e = t, *tab = 0;
            while (e < end && *e != '\n') { if (*e == '\t' && !tab) tab = e; e++; }
            int pid = 0;
            for (const char *q = t; q < e && *q >= '0' && *q <= '9'; q++) pid = pid * 10 + (*q - '0');
            /* every path on its command line: a script is not always the first argument ("/usr/bin/dvsh -A /bin/sh /usr/bin/myscript");
             * a path that only stands there keeps a package's files too, which errs on the safe side */
            for (const char *a = tab ? tab + 1 : e; pid && a < e && k < max; ) {
                while (a < e && *a == ' ') a++;
                size_t l = 0;
                while (a + l < e && a[l] != ' ') l++;
                if (l && *a == '/' && l < sizeof v[k].path) {
                    memcpy(v[k].path, a, l);
                    v[k].path[l] = 0;
                    v[k++].pid = pid;
                }
                a += l;
            }
            t = e < end ? e + 1 : end;
        }
    }
    kmfree(d);
    return k;
#else
    (void)v; (void)max;
    return -1;
#endif
}

#define OWN_LIST "/usr/share/devios/installer/own-files"     /* dv_install.c: a computer's own files, one path a line */
static int line_has(const char *text, const char *path)
{
    size_t l = strlen(path);
    for (const char *p = text; p && *p; ) {
        if (!strncmp(p, path, l) && (p[l] == '\n' || !p[l])) return 1;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return 0;
}

/* the installed list without the removed paths (its lines: "path size sha256") */
static void list_drop(const char *const *gone, int ng)
{
    void *d = 0;
    size_t n = 0;
    if (!ng || vfs_read_all(P_LIST, &d, &n, MAN_MAX) || !d) return;
    char *in = d, *b = kmalloc(n + 1);
    size_t o = 0;
    for (size_t i = 0; b && i < n; ) {
        size_t e = i, sp = i;
        while (e < n && in[e] != '\n') e++;
        while (sp < e && in[sp] != ' ') sp++;
        int drop = 0;
        for (int g = 0; g < ng && !drop; g++) drop = strlen(gone[g]) == sp - i && !memcmp(gone[g], in + i, sp - i);
        size_t ln = (e < n ? e + 1 : e) - i;
        if (!drop) { memcpy(b + o, in + i, ln); o += ln; }
        i += ln;
    }
    if (b && o != n && vfs_write_all(P_LIST, b, o)) p_dprintf(2, "pkg: the installed list could not be written\n");
    kmfree(b);
    kmfree(d);
}

static int is_home(const char *f)
{
    return !strncmp(f, "/home/", 6) || !strcmp(f, "/home") || !strncmp(f, "/root/", 6) || !strcmp(f, "/root");
}

static int strays_remove(struct uman *m, struct db *db, char **paths, const char **owner, const uint8_t *alp, int cand, int more,
                         const char *const *rm, int nrm, int dry)
{
    int bad = 0, ok = 0;
    uint8_t *go = kzalloc((size_t)nrm + 1);
    if (!go) { p_dprintf(2, "pkg: out of memory\n"); return 2; }
    for (int r = 0; r < nrm; r++) {
        int j = -1, twice = 0;
        for (int k = 0; k < r && !twice; k++) twice = !strcmp(rm[k], rm[r]);
        if (twice) continue;
        for (int k = 0; k < m->npk && j < 0; k++) if (!strcmp(m->pk[k].name, rm[r])) j = k;
        if (j < 0) { p_dprintf(2, "pkg: there is no package %s in this release\n", rm[r]); bad = 1; continue; }
        if (db_find(db, rm[r]) >= 0) {
            p_dprintf(2, "pkg: %s is installed: its files are no strays (`pkg remove %s` removes the package)\n", rm[r], rm[r]);
            bad = 1;
            continue;
        }
        go[r] = 1;
        ok++;
    }
    if (!ok) { kmfree(go); return 1; }
    if (more) p_printf("(The list had more files than it holds: run this again afterwards for the rest.)\n");
    if (!upd_installed()) { p_dprintf(2, "pkg: this copy of DeviOS runs from netboot media: nothing is removed\n"); kmfree(go); return 2; }
    if (!dry && upd_enter()) { p_dprintf(2, "pkg: another update is running (see Software): nothing is removed\n"); kmfree(go); return 2; }
#ifdef UPD_RING3
    if (!dry && sw_jr_open()) {
        p_dprintf(2, "pkg: an update that was interrupted is finished first; try again in a minute\n");
        upd_leave();
        kmfree(go);
        return 2;
    }
#endif
    struct runp *run = kcalloc(4096, sizeof *run);
    int nrun = run ? runs_now(run, 4096) : -1;
    void *ownd = 0;
    size_t ownn = 0;
    char *own = 0;
    if (!vfs_read_all(OWN_LIST, &ownd, &ownn, 1u << 16) && ownd && (own = kzalloc(ownn + 1))) memcpy(own, ownd, ownn);
    kmfree(ownd);
    const char **gone = kcalloc((size_t)cand + 1, sizeof *gone);
    int ng = 0;
    if (nrun < 0) {
        p_dprintf(2, "pkg: this pkg cannot see which programs run: nothing is removed\n");
        bad = 1;
    }
    for (int r = 0; nrun >= 0 && gone && r < nrm; r++) {
        if (!go[r]) continue;
        int busy = 0, cnt = 0, kept = 0;
        for (int i = 0; i < cand; i++) {
            if (alp[i] || strcmp(owner[i], rm[r])) continue;
            for (int k = 0; k < nrun; k++)
                if (!strcmp(run[k].path, paths[i])) {
                    p_printf("  %s runs now (process %d)\n", paths[i], run[k].pid);
                    busy = 1;
                    break;
                }
        }
        if (busy) {
            p_printf("%s: nothing removed, a program of it runs now.  Stop it and run this again, or keep it as a package: pkg install %s\n",
                     rm[r], rm[r]);
            bad = 1;
            continue;
        }
        for (int i = 0; i < cand; i++) {
            if (alp[i] || strcmp(owner[i], rm[r])) continue;
            const char *f = paths[i];
            struct vfs_stat sb;
            if (is_home(f)) { p_printf("  kept %s: never under /home or /root\n", f); kept++; continue; }
            if (own && line_has(own, f)) { p_printf("  kept %s: this computer's own file (%s)\n", f, OWN_LIST); kept++; continue; }
            if (vfs_lstat(f, &sb)) continue;                  /* gone meanwhile */
            if (S_ISDIR(sb.mode)) { p_printf("  kept %s: a folder\n", f); kept++; continue; }
            if (dry) { p_printf("  would remove %s\n", f); cnt++; continue; }
            int e = vfs_unlink(f);
            if (e) { p_printf("  NOT removed %s: %s\n", f, kstrerror(e)); kept++; continue; }
            p_printf("  removed %s\n", f);
            gone[ng++] = f;
            cnt++;
            char dir[128];                                    /* its own folder, when that is empty now (/usr/lib/discord) */
            strlcpy(dir, f, sizeof dir);
            char *sl = strrchr(dir, '/');
            if (sl) *sl = 0;
            int top = !strcmp(dir, "/usr/bin") || !strcmp(dir, "/usr/lib") || !strcmp(dir, "/usr/share/devios/boot-jobs.d") ||
                      !strcmp(dir, "/usr/share/applications") || strncmp(dir, "/usr/", 5) || strchr(dir + 5, '/') == 0;
            if (!top) vfs_rmdir(dir);
        }
        if (kept) bad = 1;
        p_printf("%s: %d file%s %s%s.\n", rm[r], cnt, cnt == 1 ? "" : "s", dry ? "would go (--dry-run: nothing removed)" : "removed",
                 kept ? ", some kept (above)" : "");
        if (!dry) klog(KLOG_NOTICE, "pkg: strays of %s removed: %d files, %d kept", rm[r], cnt, kept);
    }
    if (!gone) { p_dprintf(2, "pkg: out of memory\n"); bad = 1; }
    if (!dry) {
        list_drop(gone, ng);
        upd_leave();
    }
    kmfree(gone);
    kmfree(own);
    kmfree(run);
    kmfree(go);
    return bad ? 1 : 0;
}

#define STRAY_MAX 512
static int cmd_strays(int all, const char *const *rm, int nrm, int dry)
{
    struct uman m;
    struct db db;
    void *d;
    size_t n;
    char why[160], path[128];
    memset(&m, 0, sizeof m);
    db_load(&db);
    int have = !vfs_read_all(D_FEED, &d, &n, MAN_MAX);
    if (!have && !vfs_read_all(P_INST, &d, &n, MAN_MAX)) have = 1;
    if (!have || upd_man_parse(&m, d, n, why, sizeof why)) {
        if (have) kmfree(d);
        upd_man_free(&m);
        db_free(&db);
        p_dprintf(2, "pkg: no release known yet: `pkg update` (or Software) reads it from the update feed\n");
        return 2;
    }
    kmfree(d);
    /* what is there of the packages that are not installed, and no installed package has */
    char **paths = kcalloc(STRAY_MAX, sizeof *paths);
    const char **owner = kcalloc(STRAY_MAX, sizeof *owner);
    uint8_t *same = kzalloc(STRAY_MAX), *alp = kzalloc(STRAY_MAX);
    struct pman **pms = kcalloc((size_t)m.npk + 1, sizeof *pms);
    int cand = 0, more = 0, noman = 0;
    for (int j = 0; paths && owner && same && alp && pms && j < m.npk; j++) {
        if (db_find(&db, m.pk[j].name) >= 0) continue;
        ksnprintf(path, sizeof path, D_MAN "/%s.json", m.pk[j].sha);
        struct pman *pm = pms[j] = pman_read(path, why, sizeof why);
        if (!pm) { noman++; continue; }
        for (int i = 0; i < pm->nf; i++) {
            const char *f = pm->f[i].path;
            struct vfs_stat sb;
            if ((!all && !stray_dir(f)) || vfs_lstat(f, &sb)) continue;
            int owned = 0;
            for (int k = 0; k < db.n && !owned; k++) owned = pman_file(db.p[k], f) != 0;
            if (owned) continue;
            if (cand == STRAY_MAX) { more++; continue; }
            paths[cand] = pm->f[i].path;
            owner[cand] = pm->name;
            same[cand++] = sb.size == pm->f[i].size;
        }
    }
    if (cand) apk_inst_owns((const char *const *)paths, cand, alp);     /* Alpine's own copy of such a path is no stray */
    int found = 0, pkgs = 0;
    const char *last = 0;
    for (int i = 0; i < cand; i++) {
        if (alp[i]) continue;
        if (!found) p_printf("Files of packages that are not installed (no installed package has them):\n");
        p_printf("  %-56s %-20s %s\n", paths[i], owner[i], same[i] ? "as the package has it" : "another size");
        found++;
        if (owner[i] != last) pkgs++, last = owner[i];
    }
    if (!paths || !owner || !same || !alp || !pms) p_dprintf(2, "pkg: out of memory\n");
    else if (!found && !more) p_printf("No stray files: every file %sof the release's packages on this disk belongs to an installed package.\n",
                                       all ? "" : "under /usr/bin, /usr/lib, the boot jobs and the launchers ");
    else p_printf("%d%s file%s of %d package%s that %s not installed.  `pkg install NAME` makes one a package; otherwise they can go.\n",
                  found + more, more ? " or more" : "", found + more == 1 ? "" : "s", pkgs, pkgs == 1 ? "" : "s", pkgs == 1 ? "is" : "are");
    if (noman) p_printf("(%d package%s of the release had no list here to compare with.)\n", noman, noman == 1 ? "" : "s");
    int oom = !paths || !owner || !same || !alp || !pms, rc = oom ? 2 : found + more ? 1 : 0;
    if (rm && !nrm && !oom) p_printf("Nothing removed: name the packages whose files go (pkg verify --strays --remove NAME...).\n");
    if (nrm && !oom) rc = strays_remove(&m, &db, paths, owner, alp, cand, more, rm, nrm, dry);
    for (int j = 0; pms && j < m.npk; j++) pman_free(pms[j]);
    kmfree(pms);
    kmfree(paths);
    kmfree(owner);
    kmfree(same);
    kmfree(alp);
    upd_man_free(&m);
    db_free(&db);
    return rc;
}

static int pkg_main(int argc, char **argv)
{
#if !defined(UPD_MODULE) && !defined(UPD_RING3)
    int fr;
    if (updmod_cmd("pkg_main", argc, argv, &fr)) return fr;
#endif
    if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
        p_printf("%s", "Usage: pkg list [--installed|--available] | info NAME | install NAME... | remove NAME...\n"
                 "           | update | rollback [NAME] | restart | verify --strays [--all] [--dry-run] [--remove NAME...]\n");
        return argc < 2 ? 2 : 0;
    }
    const char *a = argv[1];
    if (!strcmp(a, "list")) {
        int w = argc > 2 && !strcmp(argv[2], "--installed") ? 1 : argc > 2 && !strcmp(argv[2], "--available") ? 2 : 0;
        return cmd_list(w);
    }
    if (!strcmp(a, "info") && argc == 3) return cmd_info(argv[2]);
    if (!strcmp(a, "verify") && argc >= 3 && !strcmp(argv[2], "--strays")) {
        int i = 3, all = 0, dry = 0, rmi = -1;
        for (; i < argc && rmi < 0; i++) {
            if (!strcmp(argv[i], "--all")) all = 1;
            else if (!strcmp(argv[i], "--dry-run")) dry = 1;
            else if (!strcmp(argv[i], "--remove")) rmi = i + 1;
            else { p_dprintf(2, "pkg: verify --strays [--all] [--dry-run] [--remove NAME...]\n"); return 2; }
        }
        for (int k = rmi; rmi >= 0 && k < argc; k++) if (!name_ok(argv[k])) { p_dprintf(2, "pkg: %s is not a package name\n", argv[k]); return 2; }
        return cmd_strays(all, rmi >= 0 ? (const char *const *)argv + rmi : 0, rmi >= 0 ? argc - rmi : 0, dry);
    }
    if ((!strcmp(a, "install") || !strcmp(a, "remove")) && argc >= 3) {
        for (int i = 2; i < argc; i++) if (!name_ok(argv[i])) { p_dprintf(2, "pkg: %s is not a package name\n", argv[i]); return 2; }
        int rc = a[0] == 'i' ? pkg_install((const char *const *)argv + 2, argc - 2, 1)
                             : pkg_remove((const char *const *)argv + 2, argc - 2, 1);
        if (!rc) p_printf("Done.\n");
        return rc ? 1 : 0;
    }
    if (!strcmp(a, "update")) {
        int rc = upd_run(UPD_OP_APPLY, 1);
        if (rc >= 0 && upd_sp()->core_pending) p_printf("Restart to finish: pkg restart, or Restart now in Software.\n");
        return rc < 0 ? 1 : 0;
    }
    if (!strcmp(a, "rollback")) {
        if (argc == 2) return upd_run(UPD_OP_ROLLBACK, 1) < 0 ? 1 : 0;
        return rollback_one(argv[2], 1, 0, 0, 0) ? 1 : 0;
    }
    if (!strcmp(a, "restart") || !strcmp(a, "restart-core")) {
        struct upd_status *st = upd_sp();
        if (!st->core_pending && st->restart != 1) { p_printf("No new core is waiting for a restart.\n"); return 0; }
        upd_restart();
        return 0;
    }
    p_dprintf(2, "pkg: unknown command %s (pkg --help)\n", a);
    return 2;
}

static const struct proc_prog pkg_prog = {
    "pkg", pkg_main, "install, remove and update DeviOS's packages",
    "Usage: pkg list [--installed | --available]\n"
    "       pkg info NAME          a package: version, files, what it needs\n"
    "       pkg install NAME...    add packages (and what they need) from the update feed\n"
    "       pkg remove NAME...     remove packages (base packages cannot be removed)\n"
    "       pkg update             install the newest release (devios-update --apply)\n"
    "       pkg rollback [NAME]    NAME back to its previous version, or the whole last update\n"
    "       pkg restart            restart into a new core that waits for it\n"
    "       pkg verify --strays [--all]  files of packages that are not installed (in /usr/bin, /usr/lib,\n"
    "                              the boot jobs and the launchers; --all: anywhere)\n"
    "       pkg verify --strays [--all] [--dry-run] --remove NAME...\n"
    "                              removes those files of each package NAME (not installed here) and says\n"
    "                              each one; never under /home, never a file of an installed package; a\n"
    "                              package whose program runs now keeps its files.  Without NAME: lists only;\n"
    "                              --dry-run: says what would go and removes nothing\n",
};

/* ================================================================== init */
/* the livepatch.c, after every live patch applied or reverted:
 * state.json's core.patches, and Software's running core is the patched one */
int pkg_state_core(const char *base, const char *effective, const char *patches_json)
{
    static struct pstate s;
    (void)base;                               /* core.base stays the core this boot started */
    strlcpy(st_patches, patches_json && patches_json[0] ? patches_json : "[]", sizeof st_patches);
    if (effective && effective[0]) strlcpy(upd_sp()->core_running, effective, sizeof upd_sp()->core_running);
    if (task_in_main() || !upd_installed()) return 0;    /* the next save writes it */
    state_load(&s);
    if (!s.release && !s.core[0]) return 0;              /* no package state yet */
    return state_save(&s);
}

static void pkg_state(void);
void pkg_init(void)
{
    proc_register(&pkg_prog);
    apk_init();                               /* Alpine's packages (apk.c) */
    if (!upd_installed()) return;
    pkg_state();
}

/* the installer entered the drive with no restart (update_root_switched) */
void pkg_root_switched(void)
{
    if (upd_installed()) pkg_state();
}

/* the package state from the disk (pkg_init; the updater package's init) */
static void pkg_state(void)
{
    struct db db;
    struct upd_status *st = upd_sp();
    db_load(&db);
    for (int i = 0; i < db.s.nhidden; i++) ui_app_set_hidden(db.s.hidden[i], 1);
    /* the running core: the one the last applied release's core package wrote */
    char core[16] = "";
    void *d;
    size_t n;
    struct uman m;
    char why[120];
    memset(&m, 0, sizeof m);
    if (!vfs_read_all(P_INST, &d, &n, MAN_MAX)) {
        if (!upd_man_parse(&m, d, n, why, sizeof why))
            for (int j = 0; j < m.npk; j++)
                if (m.pk[j].kind && !strcmp(m.pk[j].kind, "core")) strlcpy(core, m.pk[j].version, sizeof core);
        upd_man_free(&m);
        kmfree(d);
    }
    /* a dv-software that starts is not a computer that starts: while the installed modules are the next
     * core's (keep_core_modules), the new core still waits, and the old one's name stays */
    char id[17], abi[17], dir[80], mark[17] = "";
    int waits = upd_installed() && !modset_info(id, abi, dir);
    if (waits) modset_mark(abi, mark);
    waits = waits && mark[0] && strcmp(mark, id) && strcmp(mark, "live");
    if (!waits && (db.s.pending[0] || (core[0] && strcmp(db.s.core, core)))) {
        if (core[0]) strlcpy(db.s.core, core, sizeof db.s.core);
        else if (db.s.pending[0]) strlcpy(db.s.core, db.s.pending, sizeof db.s.core);
        db.s.pending[0] = 0;
        if (db.n || db.s.release) state_save(&db.s);
    }
    strlcpy(st->core_running, db.s.core[0] ? db.s.core : "", sizeof st->core_running);
    st->release = db.s.release;
#ifndef UPD_MODULE
    if (livepatch_set_base && db.s.core[0] && !waits) livepatch_set_base(db.s.core);
    if (db.s.core[0] && !livepatch_effective)    /* the livepatch_init logs it, with the patches */
        klog(KLOG_NOTICE, "core: running %s (base %s patches 0)", db.s.core, db.s.core);
#endif
#ifdef UPD_RING3
    if (sw_mode == SW_DAEMON)                     /* once a boot, not for every pkg command */
#endif
    klog(KLOG_NOTICE, "pkg: ready release r%llu, %d packages installed (%s)", (unsigned long long)db.s.release, db.n,
         PKG_VERSION);
    cache_refresh(&db);
    db_free(&db);
}
