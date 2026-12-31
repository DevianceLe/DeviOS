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

/* An add-on that a package put somewhere else
 * (the NVIDIA card's driver in /usr/share/devios/nvidia/) or one in the running core's folder that the build does not make is not
 * among them: the new core refuses it ("built for core ABI ..."), and whatever needs it stops.  Such a set never goes in. */
const char *own_root = "";                                   /* "/" of the files below; the tests use a folder */

#define LOST_MAX 48
struct lost { char path[160], words[72]; };

static int pread_all(vfs_file *f, void *b, size_t n, uint64_t off)
{
    return vfs_pread(f, b, n, off) == (ssize_t)n ? 0 : -EIO;
}
static uint64_t le(const uint8_t *p, int n) { uint64_t v = 0; while (n--) v = v << 8 | p[n]; return v; }

/* the add-on's .modinfo: the ABI it is built for and its words.  0, or -1: no add-on of ours */
static int mod_abi(const char *path, char abi[25], char desc[65])
{
    int err = 0, rc = -1;
    uint8_t h[64], sh[64], mi[136], name[16];
    vfs_file *f = vfs_open(path, 0, 0, &err);
    if (!f) return -1;
    if (pread_all(f, h, 64, 0) || memcmp(h, "\177ELF\2\1", 6) || le(h + 0x3A, 2) != 64) goto out;
    uint64_t shoff = le(h + 0x28, 8), shnum = le(h + 0x3C, 2), shstr = le(h + 0x3E, 2);
    if (!shnum || shnum > 4096 || shstr >= shnum || pread_all(f, sh, 64, shoff + shstr * 64)) goto out;
    uint64_t stroff = le(sh + 24, 8), strsz = le(sh + 32, 8);
    for (uint64_t i = 0; i < shnum; i++) {
        if (pread_all(f, sh, 64, shoff + i * 64)) goto out;
        uint64_t k = le(sh, 4);
        if (k + sizeof name > strsz || pread_all(f, name, sizeof name, stroff + k) || memcmp(name, ".modinfo", 9)) continue;
        if (le(sh + 32, 8) < sizeof mi || pread_all(f, mi, sizeof mi, le(sh + 24, 8))) goto out;
        if (le(mi, 4) != 0x494D5644u) goto out;              /* MOD_MAGIC: then abi[24] at 8, name[24] at 32, version[16] at 56, desc[64] at 72 */
        memcpy(abi, mi + 8, 24); abi[24] = 0;
        memcpy(desc, mi + 72, 64); desc[64] = 0;
        rc = 0;
        break;
    }
out:
    vfs_close(f);
    return rc;
}

static int hex16(const char *s) { int k = 0; while (k < 16 && ((s[k] >= '0' && s[k] <= '9') || (s[k] >= 'a' && s[k] <= 'f'))) k++; return k == 16; }
static int set_abi(const struct own_set *s, char abi[17])    /* 1: the set brings its add-ons for another ABI ("": it names none, so none fits) */
{
    int is = 0;
    abi[0] = 0;
    for (int i = 0; i < s->nfile; i++) is |= (s->file[i].flags & OWN_F_ABI) != 0;
    for (int i = 0; is && i < s->nfile; i++) {
        const char *p = s->file[i].path;
        if (s->file[i].kind == OWN_ADDON && !strncmp(p, "/lib/modules/", 13) && hex16(p + 13) && p[29] == '/') { memcpy(abi, p + 13, 16); abi[16] = 0; break; }
    }
    return is;
}
static void abi_running(char abi[25])                        /* /proc/modset: "abi 9317d9ef79bcf008"; "" not known */
{
    char p[200], *d = 0;
    size_t n = 0;
    abi[0] = 0;
    ksnprintf(p, sizeof p, "%s/proc/modset", own_root);
    if (vfs_read_all(p, (void **)&d, &n, 4096) || !d) { kmfree(d); return; }
    for (char *l = d, *e; l && l < d + n; l = e ? e + 1 : 0) {
        e = memchr(l, '\n', (size_t)(d + n - l));
        size_t ll = e ? (size_t)(e - l) : (size_t)(d + n - l);
        if (ll == 20 && !memcmp(l, "abi ", 4)) { memcpy(abi, l + 4, 16); abi[16] = 0; }
    }
    kmfree(d);
}

static int set_brings(const struct own_set *s, const char *abi, const char *base)
{
    char p[160];
    ksnprintf(p, sizeof p, "/lib/modules/%s/%s", abi, base);
    for (int i = 0; i < s->nfile; i++) if (s->file[i].kind == OWN_ADDON && !strcmp(s->file[i].path, p)) return 1;
    return 0;
}

/* one file: is it an add-on that runs with this core and would not with the set's? */
static void look_at(struct lost *l, int *n, const char *path, const char *now, const char *abi)
{
    char real[300], a[25], d[65];
    for (int i = 0; i < *n; i++) if (!strcmp(l[i].path, path)) return;
    if (*n == LOST_MAX || strlen(path) >= sizeof l->path) return;
    ksnprintf(real, sizeof real, "%s%s", own_root, path);
    if (mod_abi(real, a, d) || !strcmp(a, abi) || (now[0] && strcmp(a, now))) return;      /* not ours, fits the new core, or not this one's either */
    struct lost *x = &l[(*n)++];
    strlcpy(x->path, path, sizeof x->path);
    int plain = d[0] != 0;
    for (const char *c = d; *c; c++) plain &= *c >= ' ' && *c < 127;
    if (strstr(path, "/nvidia")) strlcpy(x->words, "the NVIDIA card's driver", sizeof x->words);
    else if (plain) strlcpy(x->words, d, sizeof x->words);
    else strlcpy(x->words, "an add-on of the kernel", sizeof x->words);
}
static void look_in(struct lost *l, int *n, const char *dir, const char *now, const char *abi, const struct own_set *s, int depth)
{
    char real[300], p[300];
    struct vfs_dirent de;
    int err = 0;
    ksnprintf(real, sizeof real, "%s%s", own_root, dir);
    vfs_file *d = vfs_open(real, 0200000, 0, &err);
    while (d && vfs_readdir(d, &de) > 0) {
        size_t k = strlen(de.name);
        if (de.name[0] == '.') continue;
        ksnprintf(p, sizeof p, "%s/%s", dir, de.name);
        if (k > 3 && !strcmp(de.name + k - 3, ".ko")) { if (!s || !set_brings(s, abi, de.name)) look_at(l, n, p, now, abi); }
        else if (depth) look_in(l, n, p, now, abi, s, depth - 1);
    }
    if (d) vfs_close(d);
}

int own_abi_lost(const struct own_set *s, char *why, size_t cap)
{
    char abi[17], now[25], p[200], *d = 0;
    size_t n = 0;
    int k = 0;
    if (why && cap) why[0] = 0;
    if (!set_abi(s, abi)) return 0;
    abi_running(now);
    if (!strcmp(now, abi)) return 0;
    struct lost *l = kzalloc(LOST_MAX * sizeof *l);
    if (!l) return 0;
    look_in(l, &k, "/usr/share/devios", now, abi, 0, 1);    /* a package's own: the NVIDIA card's driver */
    ksnprintf(p, sizeof p, "%s/var/lib/devios/installed.json", own_root);      /* and any other place the installed build names */
    if (!vfs_read_all(p, (void **)&d, &n, 64u << 20) && d) {
        for (char *q = d; (q = strstr(q, "\"path\": \"")); ) {
            q += 9;
            char *z = strchr(q, '"');
            if (!z) break;
            size_t m = (size_t)(z - q);
            if (m > 3 && m < 160 && !memcmp(z - 3, ".ko", 3) && strncmp(q, "/lib/modules/", 13)) { char f[160]; memcpy(f, q, m); f[m] = 0; look_at(l, &k, f, now, abi); }
            q = z + 1;
        }
    }
    kmfree(d);
    if (now[0]) { ksnprintf(p, sizeof p, "/lib/modules/%s", now); look_in(l, &k, p, now, abi, s, 0); }      /* there, but not made by the build */
    if (k && why && cap) {
        size_t at = 0;
        int groups = 0;
        for (int i = 0; i < k; i++) {
            int first = 1;
            for (int j = 0; j < i; j++) first &= strcmp(l[j].words, l[i].words) != 0;
            if (!first) continue;
            at += (size_t)ksnprintf(why + at, at < cap ? cap - at : 0, "%s%s (", groups++ ? ", and " : "", l[i].words);
            for (int j = i, c = 0; j < k && at < cap; j++) if (!strcmp(l[j].words, l[i].words)) {
                const char *b = strrchr(l[j].path, '/');
                at += (size_t)ksnprintf(why + at, at < cap ? cap - at : 0, "%s%s", c++ ? ", " : "", b ? b + 1 : l[j].path);
            }
            at += (size_t)ksnprintf(why + at, at < cap ? cap - at : 0, ")");
        }
        if (at < cap) ksnprintf(why + at, cap - at, " would not start with this change. It gives the kernel's add-ons a new interface (KABI_EPOCH in kernel/kexports.c, "
                                "or what the core and the add-ons share changed: %s becomes %s), and %s not built from DeviOS's source, so %s cannot come along. Nothing was put in. "
                                "Make the change without a new interface, then it can go in.", now[0] ? now : "the running one", abi[0] ? abi : "another one", k == 1 ? "that add-on is" : "those add-ons are", k == 1 ? "it" : "they");
        if (why[0] >= 'a' && why[0] <= 'z') why[0] -= 32;
        if (at >= cap && cap > 4) strlcpy(why + cap - 4, "...", 4);
    }
    kmfree(l);
    return k;
}

int own_trial_is(struct own *o, int g)
{
    struct own_set *s = own_set_of(o, g);
    int asks = 0, given = 0, open = 0;
    for (int i = 0; s && i < s->nwith; i++) {
        struct own_change *c = own_change_of(o, s->with[i]);
        asks |= c && c->state == OWN_ASKING;
        given |= c && c->state == OWN_GIVEN_UP;
        open |= c && (c->state == OWN_TRIED || c->state == OWN_ASKING);
    }
    return given && !open ? OWN_GIVEN_UP : asks && !given ? OWN_ASKING : OWN_TRIED;
}
int own_keep_gap(int fails)
{
    return fails <= 0 ? 0 : fails >= OWN_KEEP_TRIES ? -1 : OWN_KEEP_GAP_MS << (fails - 1);
}

/* the keeper (/usr/bin/dv-builder) stays DeviOS's in a set with an add-on or a core */
int own_keeper_stays(const struct own_set *s)
{
    for (int i = 0; i < s->nfile; i++) if (s->file[i].kind == OWN_ADDON || s->file[i].kind == OWN_CORE) return 1;
    return 0;
}

/* ------------------------------------------------------------ "Run NAME outside the fence", one switch for each app (own.h).  Who reads it decides
 * whether an app gets a fence (appkit open, a trial run, the keeper's watch over that run), so everything about the file is checked: the reader's
 * own, not writable by others, no link, in folders that are no links either.  Written by the keeper after a click on its card only */
const char *own_apps_out = OWN_APPS_OUT;

static int app_id_ok(const char *id)                         /* as the kit's id_ok: a to z first, then a-z 0-9 -, at most 24 */
{
    size_t n = id ? strlen(id) : 0;
    if (!n || n > 24 || id[0] < 'a' || id[0] > 'z') return 0;
    for (size_t i = 0; i < n; i++) if (!((id[i] >= 'a' && id[i] <= 'z') || (id[i] >= '0' && id[i] <= '9') || id[i] == '-')) return 0;
    return 1;
}
static int mine(const struct vfs_stat *st, uint32_t kind)    /* of this kind, the reader's own, nobody else may write it */
{
    return (st->mode & S_IFMT) == kind && st->uid == (uint32_t)dv_syscall(107, 0, 0, 0, 0, 0, 0) && !(st->mode & 022);
}
static int out_dirs_ok(void)                                 /* the folder and the one above it (OWN_DIR) */
{
    char d[200];
    struct vfs_stat st;
    if (strlen(own_apps_out) >= sizeof d) return 0;
    strlcpy(d, own_apps_out, sizeof d);
    for (int i = 0; i < 2; i++) {
        char *s = strrchr(d, '/');
        if (vfs_lstat(d, &st) || !mine(&st, S_IFDIR) || !s || s == d) return 0;
        *s = 0;
    }
    return 1;
}
int own_app_out(const char *id)
{
    char p[260], b[4];
    struct vfs_stat st, sf;
    if (!app_id_ok(id) || !out_dirs_ok()) return 0;
    ksnprintf(p, sizeof p, "%s/%s", own_apps_out, id);
    if (vfs_lstat(p, &st) || !mine(&st, S_IFREG) || st.size != 2) return 0;
    int err = 0;
    vfs_file *f = vfs_open(p, O_RDONLY | O_NOFOLLOW, 0, &err);
    if (!f) return 0;
    long n = vfs_read(f, b, sizeof b);
    int same = !vfs_fstat(f, &sf) && sf.ino == st.ino && mine(&sf, S_IFREG);      /* the file that was looked at, not one put there meanwhile */
    vfs_close(f);
    return same && n == 2 && b[0] == '1' && b[1] == '\n';
}
int own_app_out_set(const char *id, int on)
{
    char p[260], t[270];
    if (!app_id_ok(id)) return -EINVAL;
    ksnprintf(p, sizeof p, "%s/%s", own_apps_out, id);
    if (!on) { int e = dv_unlink(p); return e == -ENOENT ? 0 : e; }
    strlcpy(t, own_apps_out, sizeof t);
    char *s = strrchr(t, '/');
    if (s) { *s = 0; vfs_mkdir_p(t, 0700); }
    vfs_mkdir_p(own_apps_out, 0700);
    dv_syscall(90, (long)own_apps_out, 0700, 0, 0, 0, 0);     /* chmod: made wider before, it would not count */
    ksnprintf(t, sizeof t, "%s.new", p);
    dv_unlink(t);
    int fd = dv_open(t, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    int e = fd < 0 ? fd : dv_write(fd, "1\n", 2) == 2 ? 0 : -EIO;
    if (fd >= 0) { dv_syscall(91, fd, 0600, 0, 0, 0, 0); dv_syscall(74, fd, 0, 0, 0, 0, 0); dv_close(fd); }
    if (!e) e = dv_rename(t, p);
    if (e) dv_unlink(t);
    return e ? e : own_app_out(id) ? 0 : -EPERM;             /* the folders are someone else's: it would not count */
}
int own_app_out_list(char (*ids)[40], int max)
{
    int err = 0, n = 0;
    struct vfs_dirent de;
    vfs_file *d = out_dirs_ok() ? vfs_open(own_apps_out, O_RDONLY, 0, &err) : 0;
    while (d && n < max && vfs_readdir(d, &de) > 0) if (strlen(de.name) < 40 && own_app_out(de.name)) strlcpy(ids[n++], de.name, 40);
    if (d) vfs_close(d);
    return n;
}
