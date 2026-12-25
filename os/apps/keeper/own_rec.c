/* own_rec.c -- the record of the owner's own builds (own.h): read, checked, written whole or not at all.  dv-keeper, dv-recovery and dv-software
 * have it; it needs sha256() (kernel/crypto_sha256.c), which each of them has already. */
#include "own.h"
#include "dvsys.h"
#include "klib.h"
#include "vfs.h"
#include "tls.h"

const char *own_record = OWN_RECORD;                         /* the tests use another */

static const char *const words[OWN_NSTATE] = OWN_STATE_WORDS;

static void hex(const uint8_t h[32], char out[65])
{
    for (int i = 0; i < 32; i++) ksnprintf(out + 2 * i, 3, "%02x", h[i]);
}

struct own_set *own_set_of(struct own *o, int id)
{
    for (int i = 0; id > 0 && i < o->nset; i++) if (o->set[i].id == id) return &o->set[i];
    return 0;
}
struct own_change *own_change_of(struct own *o, int id)
{
    for (int i = 0; id > 0 && i < o->nchange; i++) if (o->change[i].id == id) return &o->change[i];
    return 0;
}

int own_state_go(struct own_change *c, int to)
{
#define B(x) (1u << (x))
    static const uint32_t may[OWN_NSTATE] = {
        [OWN_NONE] = B(OWN_MADE),
        [OWN_MADE] = B(OWN_TRIED),
        [OWN_TRIED] = B(OWN_ASKING) | B(OWN_GIVEN_UP) | B(OWN_KEPT),
        [OWN_ASKING] = B(OWN_KEPT) | B(OWN_GIVEN_UP),
        [OWN_KEPT] = B(OWN_TRIED) | B(OWN_TAKEN_BACK) | B(OWN_BEHIND) | B(OWN_GIVEN_UP),
        [OWN_GIVEN_UP] = B(OWN_TRIED) | B(OWN_MADE),
        [OWN_TAKEN_BACK] = B(OWN_TRIED) | B(OWN_MADE),
        [OWN_BEHIND] = B(OWN_TRIED) | B(OWN_MADE) | B(OWN_TAKEN_BACK),
    };
    if (to < 0 || to >= OWN_NSTATE || c->state < 0 || c->state >= OWN_NSTATE || !(may[c->state] & B(to))) return -EINVAL;
    c->state = to;
    return 0;
}

/* ------------------------------------------------------------ names */
int own_name_is(const char *const *list, int n, const char *path)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    const char *dot = strrchr(b, '.');
    size_t l = dot && dot > b ? (size_t)(dot - b) : strlen(b);
    for (int i = 0; i < n; i++) {
        size_t k = strlen(list[i]);
        if (k && list[i][k - 1] == '*' ? l >= k - 1 && !strncmp(b, list[i], k - 1) : l == k && !strncmp(b, list[i], k)) return 1;
    }
    return 0;
}
int own_protected_source(const char *path)
{
    static const char *const l[] = { OWN_PROTECT_SOURCES };
    return own_name_is(l, (int)KARRAY_SIZE(l), path);
}
int own_disk_source(const char *path)
{
    static const char *const l[] = { OWN_DISK_SOURCES };
    return own_name_is(l, (int)KARRAY_SIZE(l), path);
}
int own_protected_part(const char *path)
{
    static const char *const l[] = { OWN_PROTECT_PARTS };
    for (size_t i = 0; i < KARRAY_SIZE(l); i++) if (!strcmp(l[i], path)) return 1;
    return 0;
}

/* ------------------------------------------------------------ reading.  A line is cut into words in place; the last word takes the rest */
static int num(const char *s, uint64_t most, uint64_t *v)
{
    uint64_t x = 0;
    if (!*s || (*s == '0' && s[1])) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || x > most / 10) return 0;
        x = x * 10 + (uint64_t)(*s - '0');
    }
    *v = x;
    return x <= most;
}
static int id_of(const char *s, int zero, int *v)
{
    uint64_t x;
    if (!num(s, 999999999, &x) || (!x && !zero)) return 0;
    *v = (int)x;
    return 1;
}
static int is_sha(const char *s)
{
    int n = 0;
    for (; (s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'f'); n++);
    return n == 64 && !s[n];
}
static int is_name(const char *s, size_t cap)                /* one line, nothing that steers a terminal */
{
    size_t n = strlen(s);
    if (!n || n >= cap || s[0] == ' ' || s[n - 1] == ' ') return 0;
    for (; *s; s++) if ((uint8_t)*s < 32 || *s == 127) return 0;
    return 1;
}
static int is_path(const char *s, int kind)
{
    size_t n = strlen(s);
    if (kind == OWN_CORE) return !strcmp(s, OWN_CORE_PATH);
    if (s[0] != '/' || n < 2 || n >= sizeof ((struct own_file *)0)->path || s[n - 1] == '/' || strstr(s, "//")) return 0;
    for (const char *p = s; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("/._+-", *p))) return 0;
        if (*p == '/' && p[1] == '.' && (!p[2] || p[2] == '/' || (p[2] == '.' && (!p[3] || p[3] == '/')))) return 0;
    }
    return 1;
}
static int cut(char *l, char **w, int most)
{
    int n = 0;
    while (n < most) {
        w[n++] = l;
        if (n == most || !(l = strchr(l, ' '))) break;
        *l++ = 0;
    }
    return n;
}

static int bad(char *why, size_t cap, int line, const char *what)
{
    ksnprintf(why, cap, "the record of your own changes is damaged (line %d: %s)", line, what);
    return -EPROTO;
}

static int one_line(struct own *o, struct own_set **s, char *l, const char **what)
{
    char *w[7];
    uint64_t v;
    if (!strncmp(l, "now ", 4)) return *what = "now", id_of(l + 4, 1, &o->now);
    if (!strncmp(l, "before ", 7)) return *what = "before", id_of(l + 7, 1, &o->before);
    if (!strncmp(l, "trial ", 6)) return *what = "trial", id_of(l + 6, 1, &o->trial);
    if (!strncmp(l, "change ", 7)) {
        struct own_change *c = &o->change[o->nchange];
        *what = "change";
        if (o->nchange == OWN_MAXCHANGE || cut(l, w, 6) != 6 || !id_of(w[1], 0, &c->id) || own_change_of(o, c->id)) return 0;
        for (c->state = OWN_NSTATE - 1; c->state > 0 && strcmp(w[2], words[c->state]); c->state--);
        if (!c->state || !id_of(w[3], 1, &c->build) || !num(w[4], 99999999999ull, &c->when) || !is_name(w[5], sizeof c->name)) return 0;
        strlcpy(c->name, w[5], sizeof c->name);
        o->nchange++;
        return 1;
    }
    if (!strncmp(l, "set ", 4)) {
        *what = "set";
        if (o->nset == OWN_MAXSET || cut(l, w, 3) != 3) return 0;
        struct own_set *n = &o->set[o->nset];
        if (!id_of(w[1], 0, &n->id) || own_set_of(o, n->id) || !is_name(w[2], sizeof n->base) || strchr(w[2], ' ')) return 0;
        strlcpy(n->base, w[2], sizeof n->base);
        o->nset++;
        *s = n;
        return 1;
    }
    if (!strncmp(l, "with ", 5)) {
        *what = "with";
        if (!*s || (*s)->nwith == OWN_MAXCHANGE || !id_of(l + 5, 0, &(*s)->with[(*s)->nwith]) || !own_change_of(o, (*s)->with[(*s)->nwith])) return 0;
        for (int i = 0; i < (*s)->nwith; i++) if ((*s)->with[i] == (*s)->with[(*s)->nwith]) return 0;
        (*s)->nwith++;
        return 1;
    }
    if (!strncmp(l, "file ", 5)) {
        *what = "file";
        if (!*s || (*s)->nfile == OWN_MAXFILE || cut(l, w, 6) != 6) return 0;
        struct own_file *f = &(*s)->file[(*s)->nfile];
        if (!num(w[1], OWN_CORE, &v) || !v) return 0;        /* OWN_BOOT is never put in */
        f->kind = (int)v;
        if (!num(w[2], 0xFFFF, &v)) return 0;
        f->flags = (int)v;
        if (!is_sha(w[3]) || (strcmp(w[4], "-") && !is_sha(w[4])) || !is_path(w[5], f->kind)) return 0;
        for (int i = 0; i < (*s)->nfile; i++) if (!strcmp((*s)->file[i].path, w[5])) return 0;
        strlcpy(f->sha, w[3], sizeof f->sha);
        strlcpy(f->orig, w[4][0] == '-' ? "" : w[4], sizeof f->orig);
        strlcpy(f->path, w[5], sizeof f->path);
        (*s)->nfile++;
        return 1;
    }
    (void)v;
    return 1;                                                /* a word of a later DeviOS */
}

int own_parse(struct own *o, const char *text, size_t n, char *why, size_t cap)
{
    char h[65], want[80], *t, *e;
    uint8_t d[32];
    int line = 1, rc = 0;
    size_t at = n;
    struct own_set *s = 0;
    memset(o, 0, sizeof *o);
    if (n < 80 || n > OWN_MAXREC || text[n - 1] != '\n' || memchr(text, 0, n)) return bad(why, cap, 0, "not whole");
    for (at = n - 1; at && text[at - 1] != '\n'; at--);
    sha256(text, at, d);
    hex(d, h);
    ksnprintf(want, sizeof want, "end %s\n", h);
    if (n - at != strlen(want) || memcmp(text + at, want, n - at)) return bad(why, cap, 0, "its sum is wrong");
    if (!(t = kmalloc(at + 1))) return -ENOMEM;
    memcpy(t, text, at);
    t[at] = 0;
    for (char *l = t; !rc && *l; l = e + 1, line++) {
        const char *what = "";
        e = strchr(l, '\n');
        *e = 0;
        if (line == 1 ? strcmp(l, "devios-own 1") : !one_line(o, &s, l, &what)) rc = bad(why, cap, line, line == 1 ? "another format" : what);
    }
    kmfree(t);
    if (!rc && ((o->now && !own_set_of(o, o->now)) || (o->before && !own_set_of(o, o->before)) || (o->trial && (!own_set_of(o, o->trial) || o->trial == o->now))))
        rc = bad(why, cap, line, "a set is missing");
    if (rc) memset(o, 0, sizeof *o);
    return rc;
}

/* ------------------------------------------------------------ writing */
struct txt { char *p; size_t n; int bad; };
static void put(struct txt *t, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void put(struct txt *t, const char *f, ...)
{
    char b[600];
    __builtin_va_list a;
    __builtin_va_start(a, f);
    int k = kvsnprintf(b, sizeof b, f, a);
    __builtin_va_end(a);
    if (k < 0 || k >= (int)sizeof b || t->n + (size_t)k >= OWN_MAXREC) { t->bad = 1; return; }
    memcpy(t->p + t->n, b, (size_t)k + 1);
    t->n += (size_t)k;
}

char *own_text(const struct own *o, size_t *n, char *why, size_t cap)
{
    struct txt t = { kmalloc(OWN_MAXREC + 1), 0, 0 };
    struct own *back = kzalloc(sizeof *back);
    uint8_t d[32];
    char h[65];
    strlcpy(why, "the record of your own changes could not be made", cap);
    if (!t.p || !back || o->nchange < 0 || o->nchange > OWN_MAXCHANGE || o->nset < 0 || o->nset > OWN_MAXSET) goto no;
    put(&t, "devios-own %d\nnow %d\nbefore %d\ntrial %d\n", OWN_FORMAT, o->now, o->before, o->trial);
    for (int i = 0; i < o->nchange; i++) {
        const struct own_change *c = &o->change[i];
        if (c->state <= 0 || c->state >= OWN_NSTATE) goto no;
        put(&t, "change %d %s %d %llu %s\n", c->id, words[c->state], c->build, (unsigned long long)c->when, c->name);
    }
    for (int i = 0; i < o->nset; i++) {
        const struct own_set *s = &o->set[i];
        if (s->nwith < 0 || s->nwith > OWN_MAXCHANGE || s->nfile < 0 || s->nfile > OWN_MAXFILE) goto no;
        put(&t, "set %d %s\n", s->id, s->base);
        for (int j = 0; j < s->nwith; j++) put(&t, "with %d\n", s->with[j]);
        for (int j = 0; j < s->nfile; j++) {
            const struct own_file *f = &s->file[j];
            put(&t, "file %d %d %s %s %s\n", f->kind, f->flags, f->sha, f->orig[0] ? f->orig : "-", f->path);
        }
    }
    if (t.bad) goto no;
    sha256(t.p, t.n, d);
    hex(d, h);
    put(&t, "end %s\n", h);
    if (t.bad || own_parse(back, t.p, t.n, why, cap)) goto no;       /* what we could not read again is never written */
    if (back->nchange != o->nchange || back->nset != o->nset) goto no;       /* a name with a line in it */
    for (int i = 0; i < o->nset; i++) if (back->set[i].nfile != o->set[i].nfile || back->set[i].nwith != o->set[i].nwith) goto no;
    kmfree(back);
    why[0] = 0;
    *n = t.n;
    return t.p;
no:
    kmfree(t.p);
    kmfree(back);
    return 0;
}

int own_read(struct own *o, char *why, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    why[0] = 0;
    memset(o, 0, sizeof *o);
    int rc = vfs_read_all(own_record, &d, &n, OWN_MAXREC);
    if (rc == -ENOENT) return 0;
    if (rc) { ksnprintf(why, cap, "the record of your own changes cannot be read (%s)", kstrerror(rc)); return rc == -EFBIG ? -EPROTO : rc; }
    rc = own_parse(o, d, n, why, cap);
    kmfree(d);
    return rc;
}

static long sync_close(int fd)
{
    long rc = dv_syscall(74 /* fsync */, fd, 0, 0, 0, 0, 0);
    dv_close(fd);
    return rc;
}

int own_write(const struct own *o, char *why, size_t cap)
{
    char tmp[200], dir[200];
    size_t n = 0;
    char *t = own_text(o, &n, why, cap);
    if (!t) return -EINVAL;
    strlcpy(dir, own_record, sizeof dir);
    *strrchr(dir, '/') = 0;
    vfs_mkdir_p(dir, 0700);
    ksnprintf(tmp, sizeof tmp, "%s.new", own_record);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    long rc = fd < 0 ? fd : 0;
    for (size_t at = 0; !rc && at < n; ) {
        long k = dv_write(fd, t + at, n - at);
        if (k == -EINTR) continue;
        if (k <= 0) rc = k ? k : -EIO;
        else at += (size_t)k;
    }
    if (fd >= 0) { long e = sync_close(fd); if (!rc) rc = e; }
    if (!rc) rc = dv_rename(tmp, own_record);
    if (!rc && (fd = dv_open(dir, DV_O_CLOEXEC, 0)) >= 0) sync_close(fd);
    if (!rc) dv_syscall(162 /* sync */, 0, 0, 0, 0, 0, 0);   /* fsync of a folder does not bring a rename to the disk in DeviOS: a power cut had the old record */
    if (rc) ksnprintf(why, cap, "the record of your own changes could not be written (%s)", kstrerror((int)rc));
    kmfree(t);
    return (int)rc;
}
