/* src_tree.c -- the files of DeviOS's source and the owner's changes to them (src.h) */
#include "src.h"
#include "dvmake.h"

char SRC[P_MAX], ORIG[P_MAX];
struct ent *ents;
int nents;
static int cents, *tab, ntab;



uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *s = p; if (!h) h = 14695981039346656037ull; while (n--) h = (h ^ *s++) * 1099511628211ull; return h; }

/* ------------------------------------------------------------ names */
int ent_find(const char *name)
{
    if (!ntab) return -1;
    uint32_t h = (uint32_t)fnv(0, name, strlen(name));
    for (uint32_t i = h & (uint32_t)(ntab - 1); tab[i]; i = (i + 1) & (uint32_t)(ntab - 1)) if (!strcmp(ents[tab[i] - 1].name, name)) return tab[i] - 1;
    return -1;
}
int ent_add(const char *name)
{
    int e = ent_find(name);
    if (e >= 0) return e;
    if (nents == cents) {
        struct ent *m = krealloc(ents, (size_t)(cents = cents * 2 + 4096) * sizeof *m);
        if (!m) return -1;
        ents = m;
    }
    if ((nents + 1) * 2 > ntab) {
        int nn = ntab ? ntab * 2 : 16384;
        int *t = kzalloc((size_t)nn * sizeof *t);
        if (!t) return -1;
        kmfree(tab);
        tab = t;
        ntab = nn;
        for (int k = 0; k < nents; k++) {
            uint32_t i = (uint32_t)fnv(0, ents[k].name, strlen(ents[k].name)) & (uint32_t)(ntab - 1);
            while (tab[i]) i = (i + 1) & (uint32_t)(ntab - 1);
            tab[i] = k + 1;
        }
    }
    memset(&ents[nents], 0, sizeof *ents);
    ents[nents].name = kstrdup(name);
    ents[nents].unit = ents[nents].ounit = -1;
    uint32_t i = (uint32_t)fnv(0, name, strlen(name)) & (uint32_t)(ntab - 1);
    while (tab[i]) i = (i + 1) & (uint32_t)(ntab - 1);
    tab[i] = nents + 1;
    return nents++;
}
static void dirs_add(const char *name)
{
    char d[SRC_NAME], *s;
    strlcpy(d, name, sizeof d);
    while ((s = strrchr(d, '/'))) { *s = 0; int e = ent_find(d); if (e >= 0) return; if ((e = ent_add(d)) >= 0) ents[e].dir = 1; }
}

void path_in(char *o, const char *root, const char *name) { ksnprintf(o, P_MAX, "%s/%s", root, name); }

/* what may be written: a plain name in the tree, text, nothing that a build makes and nothing of ours */
int src_name_ok(const char *name)
{
    static const char *const end[] = { ".c", ".h", ".cpp", ".asm", ".inc", ".mk", ".pkg", ".dv", ".ld", ".md", ".txt", ".conf", ".py", ".sh", ".desktop", ".json", 0 };
    size_t n = strlen(name);
    if (!n || n > SRC_NAME - 20 || name[0] == '/' || name[n - 1] == '/' || strstr(name, "//")) return 0;
    for (const char *s = name; *s; s++) {
        if (!k_isalnum((uint8_t)*s) && !strchr("._-+/", *s)) return 0;
        if (*s == '.' && (s == name || s[-1] == '/')) return 0;
    }
    int e = ent_find(name);
    if (e >= 0 && ents[e].dir) return 0;
    if (e >= 0 && (ents[e].src || ents[e].was)) return 1;
    if (!strncmp(name, "build/", 6) || !strncmp(name, "selfbuild/", 10) || !strncmp(name, "ports/", 6)) return 0;
    for (int i = 0; end[i]; i++) { size_t l = strlen(end[i]); if (n > l && !strcmp(name + n - l, end[i])) return 1; }
    return 0;
}

static int mkparent(const char *path)
{
    char d[P_MAX];
    strlcpy(d, path, sizeof d);
    char *s = strrchr(d, '/');
    if (!s) return -EINVAL;
    *s = 0;
    int e = vfs_mkdir_p(d, 0755);
    return e ? e : no_link(d) ? 0 : -ELOOP;
}
int src_put(const char *root, const char *name, const void *d, size_t n)
{
    char f[P_MAX];
    path_in(f, root, name);
    int e = mkparent(f);
    return e ? e : wr(f, d, n, 0644);
}

/* ------------------------------------------------------------ the texts */
char *src_text(int e, size_t *n)
{
    char f[P_MAX];
    size_t k = 0;
    if (e < 0 || !ents[e].src) return 0;
    path_in(f, SRC, ents[e].name);
    char *t = is_file(f) ? rd(f, &k) : 0;
    if (n) *n = k;
    return t;
}
char *src_all(size_t *n) { char f[P_MAX]; void *d; path_in(f, SRC, ".kit/all"); return vfs_read_all(f, &d, n, 256u << 20) ? 0 : d; }
const char *src_was(int e, size_t *n)
{
    static int fd = -1;
    char f[P_MAX];
    if (e < 0 || !ents[e].was) return 0;
    if (!ents[e].wt) {
        size_t o = 0;
        if (fd < 0) { path_in(f, SRC, ".kit/all"); fd = dv_open(f, O_RDONLY | DV_O_CLOEXEC, 0); }
        char *t = kmalloc(ents[e].size + 1u);
        while (t && fd >= 0 && o < ents[e].size) {
            long r = dv_syscall(17, fd, (long)(t + o), (long)(ents[e].size - o), (long)(ents[e].off + o), 0, 0);
            if (r <= 0) break;
            o += (size_t)r;
        }
        if (!t || o < ents[e].size) { kmfree(t); return 0; }
        t[o] = 0;
        ents[e].wt = t;
    }
    if (n) *n = ents[e].size;
    return ents[e].wt;
}

static int text_marks(const char *t) { return t && (!strncmp(t, "<<<<<<< ", 8) || strstr(t, "\n<<<<<<< ") || strstr(t, "\n>>>>>>> ")); }
int tree_marks(int e)
{
    size_t n;
    char *t = src_text(e, &n);
    int r = text_marks(t);
    kmfree(t);
    return r;
}

static int switch_on(const char *path)
{
    size_t n = 0;
    const char *f = root(path);
    char *t = is_file(f) ? rd(f, &n) : 0;
    int r = t && n == 2 && !strcmp(t, "1\n");
    kmfree(t);
    return r;
}
int protect_on(void) { return switch_on(OWN_PROTECT) || switch_on(OWN_FULL); }          /* Full mode has it in it */

/* ------------------------------------------------------------ what is changed */
static char *names_read(const char *rel) { char f[P_MAX]; path_in(f, SRC, rel); return is_file(f) ? rd(f, 0) : 0; }
static int line_next(char **p, char *o, size_t cap)
{
    if (!*p || !**p) return 0;
    char *z = strchr(*p, '\n');
    size_t n = z ? (size_t)(z - *p) : strlen(*p);
    strlcpy(o, *p, KMIN(n + 1, cap));
    *p = z ? z + 1 : *p + n;
    return 1;
}
static void changed_note(const char *name)
{
    char *t = names_read(".kit/changed"), *p = t, l[SRC_NAME], f[P_MAX];
    int had = 0;
    while (line_next(&p, l, sizeof l)) had |= !strcmp(l, name);
    if (!had) {
        size_t n = t ? strlen(t) : 0, k = strlen(name);
        char *o = kmalloc(n + k + 2);
        if (o) { if (n) memcpy(o, t, n); memcpy(o + n, name, k); o[n + k] = '\n'; path_in(f, SRC, ".kit/changed"); wr(f, o, n + k + 1, 0644); kmfree(o); }
    }
    kmfree(t);
}
static void changed_one(int e)
{
    char f[P_MAX];
    size_t n = 0, wn = 0;
    path_in(f, SRC, ents[e].name);
    ents[e].src = is_file(f) != 0;
    char *t = src_text(e, &n);
    const char *w = src_was(e, &wn);
    ents[e].src = t != 0;
    ents[e].changed = (t != 0) != (w != 0) || (t && (n != wn || memcmp(t, w, n)));
    ents[e].hash = t ? fnv(0, t, n) : 1;
    ents[e].inc_read = 0;
    kmfree(t);
    if (ents[e].src) dirs_add(ents[e].name);
}
void changed_scan(void)
{
    char *t = names_read(".kit/changed"), *p = t, l[SRC_NAME];
    while (line_next(&p, l, sizeof l)) { int e = ent_add(l); if (e >= 0) changed_one(e); }
    kmfree(t);
}
static int set_file(const char *name, const char *d, size_t n)      /* d 0: away with it */
{
    char f[P_MAX];
    int e = ent_add(name), r = 0;
    if (e < 0) return -ENOMEM;
    changed_note(name);
    path_in(f, SRC, name);
    if (d) r = src_put(SRC, name, d, n);
    else if (is_file(f)) r = dv_unlink(f);
    changed_one(e);
    return r;
}

/* ------------------------------------------------------------ the archive */
static uint64_t octal(const uint8_t *p, int n) { uint64_t v = 0; for (int i = 0; i < n; i++) if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (uint64_t)(p[i] - '0'); else if (v) break; return v; }
struct tar { uint8_t *b; size_t n, at; char name[SRC_NAME]; const uint8_t *d; size_t size; };
static int tar_next(struct tar *t)                           /* 1 a file, 0 the end, -1 broken */
{
    for (;;) {
        if (t->at + 512 > t->n || !t->b[t->at]) return 0;
        const uint8_t *h = t->b + t->at;
        char pre[156], nm[101];
        memcpy(pre, h + 345, 155); pre[155] = 0;
        memcpy(nm, h, 100); nm[100] = 0;
        t->size = octal(h + 124, 12);
        t->d = h + 512;
        t->at += 512 + (t->size + 511) / 512 * 512;
        if (t->at > t->n + 511) return -1;
        if (ksnprintf(t->name, sizeof t->name, "%s%s%s", pre, pre[0] ? "/" : "", nm) >= (int)sizeof t->name) continue;
        if (h[156] != '0' && h[156]) continue;
        if (t->name[0] == '/' || strstr(t->name, "..") || t->name[0] == '.' || !t->name[0]) return -1;
        if (t->size > SRC_BIG && !strncmp(t->name, "ports/", 6)) continue;       /* archives of other people's programs */
        return 1;
    }
}
static const char *tar_path(void) { return env_or("APPKIT_SRC_TAR", root(SRC_TAR)); }

/* "SHA SIZE MTIME" */
static int tar_stamp(char *o, size_t cap) { struct vfs_stat st; if (vfs_stat(tar_path(), &st)) return 0; ksnprintf(o, cap, " %llu %lld", (unsigned long long)st.size, (long long)st.mtime); return 1; }
static int is_behind(void)
{
    char s[80], *t = names_read(".kit/tar");
    if (!t || !tar_stamp(s, sizeof s)) { kmfree(t); return 0; }
    char *z = strchr(t, '\n'), *b = strchr(t, ' ');
    if (z) *z = 0;
    int same = b && !strcmp(b, s);
    if (!same && b) {                                        /* another time or size: is it another one? */
        void *d;
        size_t n;
        uint8_t h[32];
        if (!vfs_read_all(tar_path(), &d, &n, 256u << 20)) {
            dvm_sha256(d, n, h);
            kmfree(d);
            same = 1;
            for (int i = 0; i < 32; i++) { char x[3]; ksnprintf(x, sizeof x, "%02x", h[i]); same &= t[2 * i] == x[0] && t[2 * i + 1] == x[1]; }
            if (same) { char f[P_MAX], o[160]; *b = 0; int k = ksnprintf(o, sizeof o, "%s%s\n", t, s); path_in(f, SRC, ".kit/tar"); wr(f, o, (size_t)k, 0644); }
        } else same = 1;
    }
    kmfree(t);
    return !same;
}

static void base_write(const char *kn)                      /* which DeviOS the source belongs to */
{
    char b[40] = "-\n", *t = is_file(root("/etc/devios-release")) ? rd(root("/etc/devios-release"), 0) : 0, *s = t;
    if (s && strncmp(s, "build=", 6)) s = strstr(s, "\nbuild=");
    if (s) { s = strchr(s, '=') + 1; size_t n = 0; while (k_isalnum((uint8_t)s[n]) && n < 32) n++; if (n) ksnprintf(b, sizeof b, "%.*s\n", (int)n, s); }
    src_put(kn, "base", b, strlen(b));
    kmfree(t);
}

struct item { char *name; const uint8_t *d; size_t n; uint32_t off; };
static int by_item(const void *a, const void *b) { return strcmp(((const struct item *)a)->name, ((const struct item *)b)->name); }

/* the originals of devios.tar into `kit` (all, files; tar is written last by the caller): the items, sorted; 0: said why not */
static struct item *tar_take(struct tar *t, const char *kit_, int *count, char stamp[160])
{
    void *d;
    int n = 0, cap = 0, r;
    struct item *v = 0;
    uint8_t h[32];
    memset(t, 0, sizeof *t);
    if (vfs_read_all(tar_path(), &d, &t->n, 256u << 20)) return fail("DeviOS's source is not on this computer (%s): install the package \"src\" in Software", SRC_TAR), (struct item *)0;
    t->b = d;
    say("unpack 5");
    dvm_sha256(d, t->n, h);
    for (int i = 0; i < 32; i++) ksnprintf(stamp + 2 * i, 3, "%02x", h[i]);
    tar_stamp(stamp + 64, 90);
    strlcat(stamp, "\n", 160);
    size_t all = 0, o = 0, lo = 0;
    while ((r = tar_next(t)) > 0) {
        if (n == cap) { struct item *m = krealloc(v, (size_t)(cap = cap * 2 + 1024) * sizeof *m); if (!m) break; v = m; }
        v[n].name = kstrdup(t->name);
        v[n].d = t->d;
        v[n++].n = t->size;
        all += t->size;
    }
    char *a = kmalloc(all + 1), *l = kmalloc((size_t)n * (SRC_NAME + 30) + 1);
    if (r || !n || !a || !l) return fail("%s cannot be read", SRC_TAR), (struct item *)0;
    kqsort(v, (size_t)n, sizeof *v, by_item);
    for (int i = 0; i < n; i++) {
        memcpy(a + o, v[i].d, v[i].n);
        v[i].off = (uint32_t)o;
        lo += (size_t)ksnprintf(l + lo, SRC_NAME + 30, "%lu %lu %s\n", (unsigned long)o, (unsigned long)v[i].n, v[i].name);
        o += v[i].n;
    }
    r = src_put(kit_, "all", a, o);
    if (!r) r = src_put(kit_, "files", l, lo);
    kmfree(a);
    kmfree(l);
    if (r) return fail("the source cannot be written: %s", kstrerror(r)), (struct item *)0;
    *count = n;
    return v;
}

static int unpack(void)
{
    struct tar t;
    char f[P_MAX], stamp[160], last[P_MAX] = "";
    int n, r = 0;
    if (is_dir(SRC)) {
        char (*v)[64] = kmalloc(4 * 64);
        path_in(f, SRC, ".kit");
        if (v && !is_dir(f) && list_dir(SRC, v, 2)) return fail("there is a project of yours named \"" SRC_ID "\" already: give its folder another name");
        kmfree(v);
    }
    path_in(f, SRC, ".kit");
    vfs_mkdir_p(f, 0755);
    if (!no_link(f)) return fail("%s cannot be made", f);
    struct item *v = tar_take(&t, f, &n, stamp);
    if (!v) return 1;
    for (int i = 0; i < n && !r && !stop_asked; i++) {
        char d[P_MAX];
        path_in(f, SRC, v[i].name);
        strlcpy(d, f, sizeof d);
        *strrchr(d, '/') = 0;
        if (strcmp(d, last)) { r = mkparent(f); strlcpy(last, d, sizeof last); }
        if (!r) r = vfs_write_all(f, v[i].d, v[i].n);
        if (i % 60 == 59) say("unpack %d", 5 + 90 * i / n);
    }
    if (stop_asked) return fail("stopped");
    if (r) return fail("the source cannot be written: %s", kstrerror(r));
    path_in(f, SRC, ".kit");
    base_write(f);
    if ((r = src_put(SRC, ".kit/tar", stamp, strlen(stamp)))) return fail("the source cannot be written: %s", kstrerror(r));
    kmfree(t.b);
    say("unpack 100");
    return 0;
}

/* ------------------------------------------------------------ the changes */
struct order { int v[OWN_MAXCHANGE], n; };
static void order_read(struct order *o)
{
    char *t = names_read(".changes/order"), *p = t, l[32];
    o->n = 0;
    while (o->n < OWN_MAXCHANGE && line_next(&p, l, sizeof l)) { int k = (int)kstrtol(l, 0, 10); if (k > 0) o->v[o->n++] = k; }
    kmfree(t);
}
static int order_write(const struct order *o)
{
    char *b = kmalloc(OWN_MAXCHANGE * 12 + 1);
    int k = 0;
    b[0] = 0;
    for (int i = 0; i < o->n; i++) k += ksnprintf(b + k, 12, "%d\n", o->v[i]);
    int e = src_put(SRC, ".changes/order", b, (size_t)k);
    kmfree(b);
    return e;
}
static int order_at(const struct order *o, int n) { for (int i = 0; i < o->n; i++) if (o->v[i] == n) return i; return -1; }

static int open_no(void) { char *t = names_read(".changes/open"); int n = t ? (int)kstrtol(t, 0, 10) : 0; kmfree(t); return n; }
static int open_set(int n) { char b[16]; int k = ksnprintf(b, sizeof b, "%d\n", n); return src_put(SRC, ".changes/open", b, (size_t)k); }
static char *ch(int n, const char *what, const char *file) { static char b[4][P_MAX]; static int k; char *o = b[k++ & 3]; ksnprintf(o, P_MAX, ".changes/%d/%s%s%s", n, what, *file ? "/" : "", file); return o; }
static char *ch_read(int n, const char *what, const char *file, size_t *len)
{
    char f[P_MAX];
    path_in(f, SRC, ch(n, what, file));
    *len = 0;
    return is_file(f) ? rd(f, len) : 0;
}
static int ch_name(int n, char *o, size_t cap) { char *t = names_read(ch(n, "name", "")); strlcpy(o, t ? t : "", cap); char *z = strchr(o, '\n'); if (z) *z = 0; int r = t != 0; kmfree(t); return r; }
static int ch_has(int n, const char *file)
{
    char *t = names_read(ch(n, "files", "")), *p = t, l[SRC_NAME];
    int r = 0;
    while (!r && line_next(&p, l, sizeof l)) r = !strcmp(l, file);
    kmfree(t);
    return r;
}

/* the changes after number `at` of the order get the same step old -> new in a file, so that each stays only what it is */
static void later(const struct order *o, int at, const char *file, const char *a, size_t an, const char *b, size_t bn)
{
    int last = -1;
    for (int i = at + 1; i < o->n; i++) if (ch_has(o->v[i], file)) last = i;
    for (int i = at + 1; i <= last; i++) {
        if (!ch_has(o->v[i], file)) continue;
        for (int k = 0; k < 2; k++) {
            size_t n, m;
            int cl = 0;
            char *t = ch_read(o->v[i], k ? "after" : "before", file, &n);
            char *r = !t ? 0 : i == last && k ? 0 : merge3(a, an, t, n, b, bn, &m, &cl, "", "");
            if (t && i == last && k) src_put(SRC, ch(o->v[i], "after", file), b, bn);
            else if (r) src_put(SRC, ch(o->v[i], k ? "after" : "before", file), cl ? b : r, cl ? bn : m);      /* they cannot be told apart: it belongs to the earlier one */
            kmfree(r);
            kmfree(t);
        }
    }
}

static int change_new(const char *name);
static int cmd_change(const char *arg, const char *name)
{
    struct order o;
    char nm[80], l[100], *e;
    order_read(&o);
    int n = (int)kstrtol(arg, &e, 10);
    if (strcmp(arg, "new")) {
        if (*e || n < 1 || !ch_name(n, nm, sizeof nm)) return fail("there is no change number %s", arg);
        if (order_at(&o, n) < 0) return fail("change %d is taken back: `again %d` puts it in", n, n);
        if (open_set(n)) return fail("it could not be written down");
        say("result ok change=%d", n);
        return 0;
    }
    if (!(n = change_new(name))) return 1;
    say("result ok change=%d", n);
    return 0;
}
static int change_new(const char *name)                      /* its number, 0: it was said why not */
{
    struct order o;
    char nm[80], l[100];
    int n;
    order_read(&o);
    size_t k = 0;
    for (const char *s = name ? name : ""; *s && k < sizeof nm - 1; s++) if ((uint8_t)*s >= 32) nm[k++] = *s;
    while (k && nm[k - 1] == ' ') k--;
    while (k && ((uint8_t)nm[k] & 0xC0) == 0x80 && k == sizeof nm - 1) k--;
    nm[k] = 0;
    if (!k) return fail("a change needs a name"), 0;
    int op = open_no();
    size_t fl = 0;
    if (op) { char *t = names_read(ch(op, "files", "")); fl = t ? strlen(t) : 0; kmfree(t); }
    if (op && !fl && order_at(&o, op) >= 0) n = op;          /* the open one is empty still: it gets this name */
    else {
        char *t = names_read(".changes/last");
        n = (t ? (int)kstrtol(t, 0, 10) : 0) + 1;            /* a number is never used again */
        kmfree(t);
        if (o.n >= OWN_MAXCHANGE) return fail("there are %d changes already: take some back first", o.n), 0;
        ksnprintf(l, sizeof l, "%d\n", n);
        if (src_put(SRC, ".changes/last", l, strlen(l))) return fail("it could not be written down"), 0;
        o.v[o.n++] = n;
    }
    ksnprintf(l, sizeof l, "%s\n", nm);
    if (src_put(SRC, ch(n, "name", ""), l, strlen(l)) || order_write(&o) || open_set(n)) return fail("it could not be written down"), 0;
    return n;
}

/* the file's new text goes into the source and into change `no`; old: what stood there, 0 nothing.  1: it was said why not */
static int write_in(int no, const char *file, const char *old, size_t on, const char *t, size_t n)
{
    struct order o;
    char f[P_MAX];
    size_t l;
    order_read(&o);
    int at = order_at(&o, no), r = 0;
    if (at < 0) return fail("change %d is not in", no);
    if (!ch_has(no, file)) {
        char *fl = names_read(ch(no, "files", ""));
        l = fl ? strlen(fl) : 0;
        char *m = kmalloc(l + strlen(file) + 2);
        if (l) memcpy(m, fl, l);
        ksnprintf(m + l, strlen(file) + 2, "%s\n", file);
        if (old) r = src_put(SRC, ch(no, "before", file), old, on);
        else { path_in(f, SRC, ch(no, "before", file)); dv_unlink(f); }
        if (!r) r = src_put(SRC, ch(no, "files", ""), m, strlen(m));
        kmfree(fl);
        kmfree(m);
    }
    int more = 0;
    for (int i = at + 1; i < o.n; i++) more |= ch_has(o.v[i], file);
    char *mine = 0, *mt = 0;
    size_t mn = 0, xn = 0;
    int cl = 0;
    if (more && old && (mine = ch_read(no, "after", file, &mn))) mt = merge3(old, on, mine, mn, t, n, &xn, &cl, "", "");
    if (!r) r = src_put(SRC, ch(no, "after", file), mt && !cl ? mt : t, mt && !cl ? xn : n);
    if (!r && more && old) later(&o, at, file, old, on, t, n);
    if (!r) r = set_file(file, t, n);
    if (r) return fail("the file could not be written: %s", kstrerror(r));
    return 0;
}

/* the text t (n bytes) into file, in the open change (or the change whose clash it mends); 0, 2: the file has this text already, 1: it was said why not */
static int text_write(const char *file, const char *t, size_t n, int *nop)
{
    size_t on = 0;
    int no = open_no(), e;
    if (!src_name_ok(file)) return fail("\"%s\" is not a file of the source: names have their folders, like user/shell/sh_taskbar.c", file);
    if (!no) return fail("no change is open: begin one with a name first");
    if (own_protected_source(file) && !protect_on())
        return fail("protected: %s belongs to the parts that protect this computer. DeviBuilder may change them only after the owner has allowed it in Settings", file);
    if (!t || !n) return fail("there is nothing to write");
    if (n > 1024 * 1024 || strlen(t) != n) return fail("that is not a text of at most 1 MB");
    if ((e = ent_find(file)) >= 0 && ents[e].unit >= 0 && !ents[e].src) return fail("%s is made by the build", file);
    char *old = e >= 0 ? src_text(e, &on) : 0;
    if (text_marks(old)) {                                   /* what mends a clash belongs to the change that clashed */
        struct order o;
        order_read(&o);
        for (int i = 0; i < o.n; i++) {
            size_t an;
            char *a = ch_has(o.v[i], file) ? ch_read(o.v[i], "after", file, &an) : 0;
            int here = text_marks(a);
            kmfree(a);
            if (here) { no = o.v[i]; break; }
        }
    }
    if (old && on == n && !memcmp(old, t, n)) return 2;
    if (nop) *nop = no;
    return write_in(no, file, old, on, t, n);
}
static int cmd_write(const char *file, const char *from)
{
    size_t n = 0;
    int no = 0;
    char *t = is_file(from) ? rd(from, &n) : 0;
    int r = text_write(file, t, n, &no);
    if (r == 2) return fail("same: the file has exactly this text already");
    if (r) return 1;
    int ln = 0;
    for (size_t i = 0; i < n; i++) ln += t[i] == '\n';
    say("result ok change=%d lines=%d", no, ln + (t[n - 1] != '\n'));
    return 0;
}

/* The owner may open a file of the source in the Editor.  That belongs to the open change as well (keeper.h), and it must not go unseen: an object
 * counts as DeviOS's because nobody changed its source.  Every file that was touched since the stamp is compared with what the changes say. */
static void stamp_now(void) { src_put(SRC, ".kit/stamp", "\n", 1); }

/* Files that came into the tree another way than `write`: DeviBuilder's write_file or a command, a copy, the Editor.  A new file changes the
 * time of its folder: only folders newer than the stamp are read, every folder the first time (.kit/walked missing).  New folders are kept in
 * .kit/dirs, so that a file put into one later is seen too.  What the build writes beside the source stays out: its objects have a key, and the
 * few texts it makes are named here. */
static const char *const made_here[] = { "kernel/kabi.h", "kernel/panic_art.c", "kernel/ksyms_data.c", 0 };
static int below(const char *name, const char *top) { size_t l = strlen(top); return !strncmp(name, top, l) && (!name[l] || name[l] == '/'); }
static int not_ours(const char *name) { return below(name, "build") || below(name, "selfbuild") || below(name, "ports") || below(name, "kernel/mod"); }
static int new_name_ok(const char *name)
{
    int e = ent_find(name);
    if (e >= 0 && (ents[e].src || ents[e].was || ents[e].dir || ents[e].key)) return 0;      /* known, or made by the build */
    for (int i = 0; made_here[i]; i++) if (!strcmp(name, made_here[i])) return 0;
    return !not_ours(name) && src_name_ok(name);
}
struct nlist { char **v; int n, cap; };
static void nl_add(struct nlist *s, const char *name)
{
    if (s->n == s->cap) { char **m = krealloc(s->v, (size_t)(s->cap = s->cap * 2 + 16) * sizeof *m); if (!m) return; s->v = m; }
    if ((s->v[s->n] = kstrdup(name))) s->n++;
}
static void nl_free(struct nlist *s) { for (int i = 0; i < s->n; i++) kmfree(s->v[i]); kmfree(s->v); memset(s, 0, sizeof *s); }
static void new_in(const char *rel, int64_t since, int fresh, int depth, struct nlist *files, struct nlist *dirs)
{
    char p[P_MAX], name[SRC_NAME];
    struct vfs_stat st;
    struct vfs_dirent de;
    int err;
    if (*rel) path_in(p, SRC, rel); else strlcpy(p, SRC, sizeof p);
    if (vfs_lstat(p, &st) || !S_ISDIR(st.mode) || (!fresh && st.mtime < since && st.ctime < since)) return;
    vfs_file *d = vfs_open(p, O_RDONLY, 0, &err);
    if (!d) return;
    while (vfs_readdir(d, &de) > 0 && files->n < 4000) {
        if (de.name[0] == '.' || ksnprintf(name, sizeof name, "%s%s%s", rel, *rel ? "/" : "", de.name) >= (int)sizeof name - 20) continue;
        int t = de.type, e = ent_find(name);
        if (t == VFS_DT_UNKNOWN) { path_in(p, SRC, name); t = vfs_lstat(p, &st) ? -1 : S_ISDIR(st.mode) ? VFS_DT_DIR : S_ISREG(st.mode) ? VFS_DT_REG : -1; }
        if (t == VFS_DT_DIR) {
            if ((e >= 0 && ents[e].dir) || not_ours(name) || depth >= 8) continue;      /* a known folder has a turn of its own */
            nl_add(dirs, name);
            new_in(name, since, 1, depth + 1, files, dirs);
        } else if (t == VFS_DT_REG && new_name_ok(name)) nl_add(files, name);
    }
    vfs_close(d);
}
static void new_files(struct nlist *files, int keep)         /* keep: write down the new folders, and that all were read once */
{
    char f[P_MAX];
    struct vfs_stat st;
    struct nlist dirs = { 0 };
    int64_t since = 0;
    path_in(f, SRC, ".kit/walked");
    int all = !is_file(f), n = nents;
    path_in(f, SRC, ".kit/stamp");
    if (!vfs_lstat(f, &st)) since = st.ctime;
    new_in("", since, all, 0, files, &dirs);
    for (int e = 0; e < n; e++) if (ents[e].dir && !not_ours(ents[e].name)) new_in(ents[e].name, since, all, 0, files, &dirs);
    if (keep && dirs.n) {                                    /* the known ones (src_open read them) are not among them again */
        char *t = names_read(".kit/dirs");
        size_t n0 = t ? strlen(t) : 0, k = n0;
        char *o = kmalloc(n0 + (size_t)dirs.n * (SRC_NAME + 1) + 1);
        if (o) {
            if (n0) memcpy(o, t, n0);
            for (int i = 0; i < dirs.n; i++) k += (size_t)ksnprintf(o + k, SRC_NAME + 1, "%s\n", dirs.v[i]);
            src_put(SRC, ".kit/dirs", o, k);
            kmfree(o);
        }
        kmfree(t);
    }
    for (int i = 0; i < dirs.n; i++) { int e = ent_add(dirs.v[i]); if (e >= 0 && !ents[e].src && !ents[e].was) ents[e].dir = 1; }
    nl_free(&dirs);
    if (keep && all) src_put(SRC, ".kit/walked", "\n", 1);
}
static void new_seen(void)                                   /* find and outline: they see the new files, nothing is written */
{
    struct nlist nf = { 0 };
    new_files(&nf, 0);
    for (int i = 0; i < nf.n; i++) { int e = ent_add(nf.v[i]); if (e >= 0) { changed_one(e); ents[e].size = 0; } }
    nl_free(&nf);
}

static int hand_scan(void)
{
    char f[P_MAX];
    struct vfs_stat st;
    struct order o;
    int64_t since = 0, newest = 0;
    int n = nents, by_hand = 0;
    path_in(f, SRC, ".kit/stamp");
    if (!vfs_lstat(f, &st)) since = st.ctime;
    order_read(&o);
    for (int e = 0; e < n; e++) {
        if (ents[e].dir || (!ents[e].src && !ents[e].was)) continue;
        path_in(f, SRC, ents[e].name);
        int there = !vfs_lstat(f, &st) && S_ISREG(st.mode), in = -1;
        if (there && st.ctime < since) continue;
        if (there && st.ctime > newest) newest = st.ctime;
        size_t rn = 0, tn = 0;
        char *rec = 0, *t = there ? rd(f, &tn) : 0;
        for (int i = 0; i < o.n; i++) if (ch_has(o.v[i], ents[e].name)) in = o.v[i];
        if (in > 0) rec = ch_read(in, "after", ents[e].name, &rn);
        else if (ents[e].was) { const char *w = src_was(e, &rn); if (w && (rec = kmalloc(rn + 1))) { memcpy(rec, w, rn); rec[rn] = 0; } }
        if (!t && rec) {
            say("note %s was missing: it is there again", ents[e].name);
            if (src_put(SRC, ents[e].name, rec, rn)) return fail("%s is missing", ents[e].name);
            changed_one(e);
        } else if (t && tn && (!rec || rn != tn || memcmp(t, rec, tn))) {
            char *name = kstrdup(ents[e].name);
            int no = open_no();
            if (!no || order_at(&o, no) < 0) { no = change_new("Edited by hand"); order_read(&o); }
            if (!no || write_in(no, name, rec, rn, t, tn)) return 1;
            say("note %s was edited by hand: that belongs to change %d", name, no);
            by_hand++;
            kmfree(name);
        }
        kmfree(rec);
        kmfree(t);
    }
    struct nlist nf = { 0 };
    new_files(&nf, 1);
    for (int i = 0; i < nf.n; i++) {                         /* a new file is a change by hand too, with nothing before it */
        size_t tn = 0;
        path_in(f, SRC, nf.v[i]);
        char *t = is_file(f) ? rd(f, &tn) : 0;
        if (t && tn && tn <= 1024 * 1024 && strlen(t) == tn) {
            int no = open_no();
            if (!no || order_at(&o, no) < 0) { no = change_new("Edited by hand"); order_read(&o); }
            if (!no || write_in(no, nf.v[i], 0, 0, t, tn)) { kmfree(t); nl_free(&nf); return 1; }
            say("note %s is new: that belongs to change %d", nf.v[i], no);
            by_hand++;
        }
        kmfree(t);
    }
    nl_free(&nf);
    if (!by_hand && newest && clock_time() > newest + 1) stamp_now();        /* all of them are what they should be */
    return 0;
}

static int cmd_changes(void)
{
    char *t = names_read(".changes/last"), nm[80];
    int last = t ? (int)kstrtol(t, 0, 10) : 0, op = open_no();
    struct order o;
    kmfree(t);
    order_read(&o);
    for (int i = 1; i <= last; i++) {
        if (!ch_name(i, nm, sizeof nm)) continue;
        int in = order_at(&o, i) >= 0, files = 0, clash = 0;
        char *fl = names_read(ch(i, "files", "")), *p = fl, l[SRC_NAME];
        while (line_next(&p, l, sizeof l)) { int e = ent_find(l); files++; clash |= in && e >= 0 && tree_marks(e); }
        say("change %d %s \"%s\" files=%d%s", i, clash ? "clash" : in ? "in" : "out", nm, files, i == op ? " open" : "");
        for (p = fl; line_next(&p, l, sizeof l); ) say("  %s", l);
        kmfree(fl);
    }
    say("result ok open=%d", op);
    return 0;
}

static int cmd_diff(const char *arg)                         /* 0: against DeviOS's original; else what change N is */
{
    int n = arg ? (int)kstrtol(arg, 0, 10) : 0, files = 0, lines = 0;
    if (n) {
        char *fl = names_read(ch(n, "files", "")), *p = fl, l[SRC_NAME];
        while (line_next(&p, l, sizeof l)) {
            size_t an, bn;
            char *a = ch_read(n, "before", l, &an), *b = ch_read(n, "after", l, &bn);
            int k = diff_say(l, a ? a : "", an, b ? b : "", bn, 200);
            files += k > 0;
            lines += k;
            kmfree(a);
            kmfree(b);
        }
        kmfree(fl);
    } else for (int i = 0; i < nents; i++) {
        size_t an = 0, bn = 0;
        if (!ents[i].changed) continue;
        const char *a = src_was(i, &an);
        char *b = src_text(i, &bn);
        lines += diff_say(ents[i].name, a ? a : "", an, b ? b : "", bn, 200);
        files++;
        kmfree(b);
    }
    say("result ok files=%d lines=%d", files, lines);
    return 0;
}

/* change N out of the source (again: into it once more).  All of its files or none; where others stand in the way nothing is done, or
 * with `marks` both texts are put into the file for whoever mends it */
static int cmd_turn(const char *arg, int again, int marks)
{
    int n = (int)kstrtol(arg, 0, 10), clashes = 0, r = 0, k = 0;
    struct order o;
    char nm[80], l[SRC_NAME];
    struct { char name[SRC_NAME]; char *was, *text; size_t wn, tn; } *v = kzalloc(64 * sizeof *v);
    order_read(&o);
    int at = order_at(&o, n);
    if (!v || n < 1 || !ch_name(n, nm, sizeof nm)) return fail("there is no change number %s", arg);
    if (again ? at >= 0 : at < 0) return fail(again ? "change %d is in already" : "change %d is taken back already", n);
    char *fl = names_read(ch(n, "files", "")), *p = fl;
    while (line_next(&p, l, sizeof l)) {
        if (k == 64) return fail("the change has too many files");
        size_t bn, an;
        int cl = 0, e = ent_find(l);
        char *b = ch_read(n, again ? "before" : "after", l, &bn), *a = ch_read(n, again ? "after" : "before", l, &an);      /* from b to a */
        strlcpy(v[k].name, l, SRC_NAME);
        v[k].was = e >= 0 ? src_text(e, &v[k].wn) : 0;
        const char *w = "merged";
        if (!v[k].was && !b) { v[k].text = a; v[k].tn = an; a = 0; }
        else if (v[k].was && b && v[k].wn == bn && !memcmp(v[k].was, b, bn)) { v[k].text = a; v[k].tn = an; a = 0; w = "same"; }
        else if (!v[k].was) cl = 1;                          /* somebody else took it away */
        else {
            char m[100];
            ksnprintf(m, sizeof m, "%s \"%.60s\"", again ? "with" : "without", nm);
            v[k].text = merge3(b ? b : "", bn, v[k].was, v[k].wn, a ? a : "", an, &v[k].tn, &cl, "as it is", m);
            if (!v[k].text) return fail("there is no memory");
        }
        if (cl) { w = "clash"; clashes += cl; }
        say("%s %s", l, w);
        kmfree(a);
        kmfree(b);
        k++;
    }
    if (clashes && !marks) return fail("clashes=%d: another change stands at the same place: take that one back first, or change it by hand", clashes);
    for (int i = 0; i < k && !r; i++) {
        if (again) {                                         /* it comes behind the others now */
            char f[P_MAX];
            if (v[i].was) r = src_put(SRC, ch(n, "before", v[i].name), v[i].was, v[i].wn);
            else { path_in(f, SRC, ch(n, "before", v[i].name)); dv_unlink(f); }
            if (!r && v[i].text) r = src_put(SRC, ch(n, "after", v[i].name), v[i].text, v[i].tn);
        } else if (v[i].was) later(&o, at, v[i].name, v[i].was, v[i].wn, v[i].text ? v[i].text : "", v[i].text ? v[i].tn : 0);
        if (!r) r = set_file(v[i].name, v[i].text, v[i].tn);
    }
    if (r) return fail("the source could not be written: %s", kstrerror(r));
    if (again) o.v[o.n++] = n;
    else { for (int i = at; i + 1 < o.n; i++) o.v[i] = o.v[i + 1]; o.n--; }
    if (order_write(&o)) return fail("it could not be written down");
    if (!again && open_no() == n) open_set(0);
    say("result ok change=%d files=%d clashes=%d", n, k, clashes);
    return 0;
}

/* A newer DeviOS: its originals come in, and every change is brought over, one after the other as they came.  Everything is worked out
 * and written beside the old first (.changes.new, .kit.new); a power cut before the last step leaves the old, after it the step is
 * done again. */
static int bring_end(void)
{
    char a[P_MAX], b[P_MAX];
    size_t n = 0;
    path_in(a, SRC, ".kit.new/tree");                        /* what stands in the tree now: "NAME" lines, its text in .kit.new/new */
    char *t = is_file(a) ? rd(a, 0) : 0, *p = t, l[SRC_NAME + 2];
    if (!t) return fail("the newer source is not whole");
    while (line_next(&p, l, sizeof l)) {
        path_in(a, SRC, l + 1);
        if (l[0] == '-') { dv_unlink(a); continue; }
        ksnprintf(b, sizeof b, "%s/.kit.new/new/%s", SRC, l + 1);
        char *d = is_file(b) ? rd(b, &n) : 0;
        int e = d ? src_put(SRC, l + 1, d, n) : 0;               /* it went to its place before the power cut */
        kmfree(d);
        if (e) return fail("the newer source cannot be written: %s", kstrerror(e));
    }
    kmfree(t);
    path_in(a, SRC, ".kit.new/new");
    rm_tree(a);
    path_in(a, SRC, ".changes.new");
    path_in(b, SRC, ".changes.old");
    if (is_dir(a)) {
        char c[P_MAX];
        path_in(c, SRC, ".changes");
        if (is_dir(c)) { rm_tree(b); if (dv_rename(c, b)) return fail("the changes cannot be put in place"); }
        if (dv_rename(a, c)) return fail("the changes cannot be put in place");
    }
    rm_tree(ORIG);
    path_in(a, SRC, ".kit.new");
    path_in(b, SRC, ".kit");
    rm_tree(b);
    if (dv_rename(a, b)) return fail("the newer source cannot be put in place");
    path_in(b, SRC, ".changes.old");
    rm_tree(b);
    return 0;
}

static int cmd_bring(void)
{
    struct tar t;
    char kn[P_MAX], f[P_MAX], stamp[160], cn[P_MAX], c0[P_MAX];
    int n, total = 0, clash1 = 0;
    struct order o;
    if (!is_behind()) { say("result ok clashes=0 the source is the newest already"); return 0; }
    for (int i = 0; i < nents; i++) if (ents[i].changed && tree_marks(i)) return fail("%s has places that clash still: mend those first", ents[i].name);
    path_in(kn, SRC, ".kit.new");
    path_in(cn, SRC, ".changes.new");
    path_in(c0, SRC, ".changes");
    rm_tree(kn);
    rm_tree(cn);
    vfs_mkdir_p(kn, 0755);
    struct item *v = tar_take(&t, kn, &n, stamp);
    if (!v) return 1;
    size_t lc = 0, tc = 0, cap = (size_t)(n + nents + 8) * (SRC_NAME + 3);
    char *list = kmalloc(cap), *chg = kmalloc(cap);
    if (!list || !chg) return fail("there is no memory");
    list[0] = chg[0] = 0;
    order_read(&o);
    /* the changes, with their files' new texts */
    static const char *const plain[] = { "order", "open", "last" };
    for (int i = 0; i < 3; i++) { char r[40]; size_t m; ksnprintf(r, sizeof r, ".changes/%s", plain[i]); path_in(f, SRC, r); char *d = is_file(f) ? rd(f, &m) : 0; if (d) src_put(cn, plain[i], d, m); kmfree(d); }
    char *last = names_read(".changes/last");
    int nlast = last ? (int)kstrtol(last, 0, 10) : 0;
    for (int c = 1; c <= nlast; c++) {
        char nm[80], r[60];
        if (!ch_name(c, nm, sizeof nm)) continue;
        for (int k = 0; k < 2; k++) { size_t m; char *d = ch_read(c, k ? "files" : "name", "", &m); ksnprintf(r, sizeof r, "%d/%s", c, k ? "files" : "name"); if (d) src_put(cn, r, d, m); kmfree(d); }
        if (order_at(&o, c) >= 0) continue;
        char *fl = names_read(ch(c, "files", "")), *p = fl, l[SRC_NAME], q[SRC_NAME + 40];
        while (line_next(&p, l, sizeof l)) for (int k = 0; k < 2; k++) {      /* one that is out stays as it was */
            size_t m;
            char *d = ch_read(c, k ? "after" : "before", l, &m);
            ksnprintf(q, sizeof q, "%d/%s/%s", c, k ? "after" : "before", l);
            if (d) src_put(cn, q, d, m);
            kmfree(d);
        }
        kmfree(fl);
    }
    kmfree(last);
    int first = 0;
    for (int e = 0; e < nents; e++) {
        if (!ents[e].src && !ents[e].was) continue;
        const char *name = ents[e].name;
        struct item key = { (char *)name, 0, 0, 0 }, *it = 0;
        int lo = 0, hi = n - 1;
        while (lo <= hi) { int m = (lo + hi) / 2, c = strcmp(key.name, v[m].name); if (!c) { it = &v[m]; break; } if (c < 0) hi = m - 1; else lo = m + 1; }
        int touched = 0;
        for (int i = 0; i < o.n && !touched; i++) touched = ch_has(o.v[i], name);
        if (!touched) { if (!it) lc += (size_t)ksnprintf(list + lc, cap - lc, "-%s\n", name); continue; }
        char *cur = it ? kmalloc(it->n + 1) : 0;
        size_t cl = it ? it->n : 0;
        int bad = 0, moved = 0;
        if (cur) { memcpy(cur, it->d, cl); cur[cl] = 0; }
        for (int i = 0; i < o.n; i++) {
            size_t bn, an, rn = 0;
            char q[SRC_NAME + 40], nm[80], m[100];
            int cc = 0;
            if (!ch_has(o.v[i], name)) continue;
            char *b = ch_read(o.v[i], "before", name, &bn), *a = ch_read(o.v[i], "after", name, &an), *r;
            ch_name(o.v[i], nm, sizeof nm);
            ksnprintf(m, sizeof m, "your change \"%.60s\"", nm);
            moved |= !cur || !b || cl != bn || memcmp(cur, b, bn);
            if (!a) { r = 0; }
            else if (!cur && b) { r = kstrdup(a); rn = an; cc = 1; }      /* the newer DeviOS has no such file any more */
            else r = merge3(b ? b : "", b ? bn : 0, cur ? cur : "", cl, a, an, &rn, &cc, "the newer DeviOS", m);
            if (cc && !first) first = o.v[i];
            bad += cc;
            ksnprintf(q, sizeof q, "%d/before/%s", o.v[i], name);
            if (cur) src_put(cn, q, cur, cl);
            ksnprintf(q, sizeof q, "%d/after/%s", o.v[i], name);
            if (r) src_put(cn, q, r, rn);
            kmfree(cur); kmfree(a); kmfree(b);
            cur = r;
            cl = rn;
        }
        say("%s %s", name, bad ? "clash" : moved ? "merged" : "same");
        total += bad;
        clash1 += bad > 0;
        char q[SRC_NAME + 8];
        ksnprintf(q, sizeof q, "new/%s", name);
        if (cur) { if (src_put(kn, q, cur, cl)) return fail("the newer source cannot be written"); lc += (size_t)ksnprintf(list + lc, cap - lc, "+%s\n", name); }
        else lc += (size_t)ksnprintf(list + lc, cap - lc, "-%s\n", name);
        tc += (size_t)ksnprintf(chg + tc, cap - tc, "%s\n", name);
        kmfree(cur);
    }
    for (int i = 0; i < n; i++) {                            /* what is not changed by the owner and is another one now */
        int e = ent_find(v[i].name), touched = 0;
        size_t wn = 0;
        const char *w = e >= 0 ? src_was(e, &wn) : 0;
        for (int k = 0; k < o.n && !touched; k++) touched = ch_has(o.v[k], v[i].name);
        if (touched || (w && wn == v[i].n && !memcmp(w, v[i].d, wn))) continue;
        char q[SRC_NAME + 8];
        ksnprintf(q, sizeof q, "new/%s", v[i].name);
        if (src_put(kn, q, v[i].d, v[i].n)) return fail("the newer source cannot be written");
        lc += (size_t)ksnprintf(list + lc, cap - lc, "+%s\n", v[i].name);
    }
    if (first) { char b[16]; int k = ksnprintf(b, sizeof b, "%d\n", first); src_put(cn, "open", b, (size_t)k); }      /* what is mended belongs to it */
    base_write(kn);
    if (src_put(kn, "changed", chg, tc) || src_put(kn, "tree", list, lc) || src_put(kn, "tar", stamp, strlen(stamp))) return fail("the newer source cannot be written");
    if (bring_end()) return 1;
    say("result ok clashes=%d files=%d", total, clash1);
    return 0;
}

/* ------------------------------------------------------------ opening */
static void keys_load(void)
{
    char *t = names_read(".kit/keys"), *p = t, l[SRC_NAME + 60];
    while (line_next(&p, l, sizeof l)) {
        char *e;
        uint64_t k = kstrtoull(l, &e, 16), r = kstrtoull(e, &e, 16);
        if (*e != ' ') continue;
        int x = ent_add(e + 1);
        if (x >= 0) { ents[x].key = k; ents[x].res = r; }
    }
    kmfree(t);

}
void keys_save(void)
{
    size_t cap = 65536, n = 0;
    char *b = kmalloc(cap), f[P_MAX];
    for (int i = 0; i < nents && b; i++) {
        if (!ents[i].key) continue;
        if (n + SRC_NAME + 60 > cap) { char *m = krealloc(b, cap *= 2); if (!m) break; b = m; }
        n += (size_t)ksnprintf(b + n, SRC_NAME + 60, "%llx %llx %s\n", (unsigned long long)ents[i].key, (unsigned long long)ents[i].res, ents[i].name);
    }
    path_in(f, SRC, ".kit/keys");
    if (b) wr(f, b, n, 0644);
    kmfree(b);
}

int src_open(void)
{
    char f[P_MAX], *t, *p, l[SRC_NAME + 40];
    path_in(f, SRC, ".kit.new/tar");
    if (is_file(f) && bring_end()) return 1;                 /* a power cut in its last step */
    path_in(f, SRC, ".kit/tar");
    if (!is_file(f) && unpack()) return 1;
    if (!no_link(SRC)) return fail("%s is a link to another place", SRC);
    if (!(t = p = names_read(".kit/files"))) return fail("the list of the source's files is missing: delete the folder %s, then open the project again", SRC);
    while (line_next(&p, l, sizeof l)) {
        char *e;
        unsigned long off = kstrtoul(l, &e, 10), size = kstrtoul(e, &e, 10);
        if (*e != ' ') continue;
        int x = ent_add(e + 1);
        if (x < 0) return fail("there is no memory");
        ents[x].src = ents[x].was = 1;
        ents[x].off = (uint32_t)off;
        ents[x].size = (uint32_t)size;
        dirs_add(e + 1);
    }
    kmfree(t);
    changed_scan();
    keys_load();
    if ((t = p = names_read(".kit/dirs"))) {                 /* folders that came by hand (new_files) */
        char d[P_MAX];
        while (line_next(&p, l, sizeof l)) { path_in(d, SRC, l); int x = ent_find(l) < 0 && is_dir(d) ? ent_add(l) : -1; if (x >= 0) ents[x].dir = 1; }
        kmfree(t);
    }
    return 0;
}

static int cmd_open_src(void)
{
    int n = 0, c = 0;
    for (int i = 0; i < nents; i++) {
        n += ents[i].src;
        if (!ents[i].changed) continue;
        size_t k = 0;
        char *t = src_text(i, &k);
        say("file %s %lu%s", ents[i].name, (unsigned long)k, ents[i].src ? "" : " gone");
        kmfree(t);
        c++;
    }
    say("result ok files=%d changed=%d behind=%d", n, c, is_behind());
    return 0;
}

static int cmd_parts(const char *file)
{
    static const char *const kinds[] = { "", "program", "add-on", "core", "boot" };
    if (file) {                                              /* what would hang on this file */
        int e = ent_find(file);
        if (e < 0 || !ents[e].src) return fail("there is no file %s in the source", file);
        for (int i = 0; i < nents; i++) ents[i].changed = i == e;
    }
    if (plan_make()) return 1;
    plan_affected();
    int k = 0;
    for (int i = 0; i < now.np; i++) {
        struct spart *p = &now.p[i];
        if (!p->affected) continue;
        k++;
        say("part %s %s flags=%d %s", p->path, kinds[p->kind], p->flags, p->words);
    }
    if (abi_new) say("note the ABI is another one: the core and all add-ons belong together now");
    say("result ok parts=%d", k);
    return 0;
}

const char src_usage[] =
    "usage: appkit devios WORD...   DeviOS's own source as a project, in " PROJECTS "/" SRC_ID "\n"
    "  open                               unpacks it the first time; the changed files\n"
    "  find text|name|defined|used WORD [FOLDER] [MOST]    outline FILE    read FILE\n"
    "  change new NAME | change N         what is written from now on belongs to it\n"
    "  write FILE FROM                    FROM: a file with the whole new text\n"
    "  changes    diff [N]                the changes; what is different from DeviOS's original, or what change N is\n"
    "  back N [--marks]    again N        a change out of the source, or in again\n"
    "  bring                              a newer DeviOS's source comes in, the changes are brought over\n"
    "  parts [FILE]                       which parts of DeviOS hang on what is changed (or on FILE)\n"
    "  build [PART]...                    only those, with DeviOS's own tools\n"
    "  built                              the last good build for the one who puts it in (apps/keeper/kit_os.h)\n"
    "  verify PART...                     from the unchanged source: is it byte for byte what is installed?\n"
    "  try PART                           symbols, ABI and live patches of an add-on or the core\n"
    "  look PART [--step STEP]...         a program with a window, off screen\n";

int cmd_devios(int argc, char **argv)
{
    const char *cmd = argc > 0 ? argv[0] : "", *a = argc > 1 ? argv[1] : 0, *b = argc > 2 ? argv[2] : 0;
    ksnprintf(SRC, sizeof SRC, "%s/" SRC_ID, env_or("APPKIT_PROJECTS", PROJECTS));
    ksnprintf(ORIG, sizeof ORIG, "%s/.orig", SRC);
    if (!*cmd || !strcmp(cmd, "help")) { dv_write(1, src_usage, strlen(src_usage)); return 2; }
    if (src_open() || (strcmp(cmd, "find") && strcmp(cmd, "outline") && hand_scan())) return 1;
    if (!strcmp(cmd, "find") || !strcmp(cmd, "outline")) new_seen();
    if (!strcmp(cmd, "open")) return cmd_open_src();
    if (!strcmp(cmd, "changes")) return cmd_changes();
    if (!strcmp(cmd, "diff")) return cmd_diff(a);
    if (!strcmp(cmd, "bring")) return cmd_bring();
    if (!strcmp(cmd, "parts")) return cmd_parts(a);
    if (!strcmp(cmd, "build")) return src_build(argv + 1, argc - 1);
    if (!strcmp(cmd, "plan")) {                              /* for tests: all of it */
        if (plan_make()) return 1;
        for (int i = 0; i < now.nu; i++) say("unit %d %s %s <- %s (%d)", now.u[i].tool, now.u[i].step, ents[now.u[i].out].name, now.u[i].src >= 0 ? ents[now.u[i].src].name : "", now.u[i].nin);
        for (int i = 0; i < now.np; i++) say("part %d %s <- %s: %s", now.p[i].kind, now.p[i].path, ents[now.p[i].ent].name, now.p[i].words);
        say("result ok units=%d parts=%d abi=%s", now.nu, now.np, now.kabi);
        return 0;
    }
    if (!strcmp(cmd, "built")) return src_built();
    if (!strcmp(cmd, "verify")) return src_verify(argv + 1, argc - 1);
    if (a) {
        if (!strcmp(cmd, "read")) { size_t n; char *t = src_text(ent_find(a), &n); if (!t) return fail("there is no file %s in the source", a); for (size_t o = 0; o < n; ) { long w = dv_write(1, t + o, n - o); if (w <= 0) break; o += (size_t)w; } return 0; }
        if (!strcmp(cmd, "outline")) return src_outline(a);
        if (!strcmp(cmd, "change")) return cmd_change(a, b);
        if (!strcmp(cmd, "write") && b) return cmd_write(a, b);
        if (!strcmp(cmd, "back")) return cmd_turn(a, 0, b && !strcmp(b, "--marks"));
        if (!strcmp(cmd, "again")) return cmd_turn(a, 1, b && !strcmp(b, "--marks"));
        if (!strcmp(cmd, "find") && b) return src_find(a, b, argc > 3 ? argv[3] : "", argc > 4 ? (int)kstrtol(argv[4], 0, 10) : 40);
        if (!strcmp(cmd, "try")) return src_try(a);
        if (!strcmp(cmd, "look")) {
            char *steps[STEPS_MAX];
            int n = 0;
            for (int i = 2; i + 1 < argc && n < STEPS_MAX; i += 2) if (!strcmp(argv[i], "--step")) steps[n++] = argv[i + 1];
            return src_look(a, steps, n);
        }
    }
    dv_write(1, src_usage, strlen(src_usage));
    return 2;
}
