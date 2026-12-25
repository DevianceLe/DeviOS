/* src_plan.c -- the whole build as a list (src.h).  build.dv is read by dvmake's own code with nothing run, and every
 * statement is written down: what makes which file from what.  From that comes everything else: which part of DeviOS a source
 * ends up in, what is built anew when it changes.  No list by hand: a refactor may move every file. */
#include "src.h"
#include "dvmake.h"
#include "keeper.h"
#include "image.h"

struct plan now, was;
int abi_new, build_changed;
static struct plan *cur;
static int orig;                                             /* the plan of the original is made */

static int strip(const char *cwd, const char *p, char *o)    /* "mod/x.ko" in /…/devios/kernel -> kernel/mod/x.ko; 0: outside */
{
    char t[2 * P_MAX];
    size_t l = strlen(SRC), n = 0;
    if (p[0] == '/') strlcpy(t, p, sizeof t);
    else ksnprintf(t, sizeof t, "%s/%s", cwd, p);
    if (strncmp(t, SRC, l) || t[l] != '/') return 0;
    for (char *s = t + l + 1, *e; s && *s; s = e) {          /* a/../b */
        if ((e = strchr(s, '/'))) *e++ = 0;
        if (!*s || !strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) { while (n && o[n - 1] != '/') n--; if (n) n--; continue; }
        size_t k = strlen(s);
        if (n + k + 2 > SRC_NAME) return 0;
        if (n) o[n++] = '/';
        memcpy(o + n, s, k);
        n += k;
    }
    o[n] = 0;
    return n > 0;
}

int plan_strip(const char *path, const char *rt, char *o)    /* a path in the tree or in .orig: the name */
{
    size_t l = strlen(rt);
    char t[2 * P_MAX];
    if (strncmp(path, rt, l) || path[l] != '/') return 0;
    ksnprintf(t, sizeof t, "%s%s", SRC, path + l);
    return strip(SRC, t, o);
}

static int is_src(int e) { return e >= 0 && (orig ? ents[e].was : ents[e].src); }

/* ------------------------------------------------------------ what a source includes */
static void inc_text(struct ent *x, const char *t, size_t n)
{
    size_t c = 0, cap = 256;
    char *o = kmalloc(cap);
    const char *e = t + n;
    int as = strstr(x->name, ".asm") != 0;
    x->ninc = 0;
    for (const char *p = t; o && p < e; ) {
        const char *z = memchr(p, '\n', (size_t)(e - p)), *q = p, *f = 0;
        char end = 0;
        if (!z) z = e;
        while (q < z && (*q == ' ' || *q == '\t')) q++;
        if (as) { if (*q != ';' && (f = memchr(q, '"', (size_t)(z - q)))) f++, end = '"'; }
        else if (*q == '#') {
            for (q++; q < z && (*q == ' ' || *q == '\t'); ) q++;
            if (z - q > 9 && !strncmp(q, "include", 7)) {
                for (q += 7; q < z && *q == ' '; ) q++;
                if (*q == '"') f = q + 1, end = '"';
                if (*q == '<') f = q + 1, end = '>';
            }
        }
        const char *g = f ? memchr(f, end, (size_t)(z - f)) : 0;
        if (g && g > f && g - f < 120) {
            size_t l = (size_t)(g - f);
            if (c + l + 3 > cap) { char *m = krealloc(o, cap = cap * 2 + l); if (!m) break; o = m; }
            o[c++] = end;
            memcpy(o + c, f, l);
            c += l;
            o[c++] = 0;
            x->ninc++;
        }
        p = z + 1;
    }
    x->inc = o;
    x->inc_read = 1;
}

static int use_was;
void closure_was(int on)                                     /* the changed files' #include lines as they were in the original */
{
    use_was = on;
    for (int i = 0; i < nents; i++) if (ents[i].changed) { kmfree(ents[i].inc); ents[i].inc = 0; ents[i].ninc = ents[i].inc_read = 0; }
}
static void inc_of(int e)
{
    size_t n = 0;
    if (ents[e].inc_read) return;
    ents[e].inc_read = 1;
    size_t l = strlen(ents[e].name);
    if (l < 3 || !(ents[e].src || ents[e].was)) return;
    const char *x = strrchr(ents[e].name, '.');
    if (!x || (strcmp(x, ".c") && strcmp(x, ".h") && strcmp(x, ".asm") && strcmp(x, ".inc") && strcmp(x, ".cpp"))) return;
    if (ents[e].src && !(use_was && ents[e].changed)) { char *t = src_text(e, &n); if (t) inc_text(&ents[e], t, n); kmfree(t); }
    else { const char *t = src_was(e, &n); if (t) inc_text(&ents[e], t, n); }
}

static int inc_one(const char *dir, const char *name)        /* a file by this name in this folder */
{
    char t[2 * P_MAX], o[SRC_NAME], cwd[P_MAX];
    ksnprintf(cwd, sizeof cwd, "%s", SRC);
    ksnprintf(t, sizeof t, "%s%s%s", dir, *dir ? "/" : "", name);
    if (!strip(cwd, t, o)) return -1;
    int e = ent_find(o);
    return e >= 0 && !ents[e].dir && (ents[e].src || ents[e].was || ents[e].unit >= 0) ? e : -1;
}

/* the folders a unit looks in */
struct dirs { char d[24][SRC_NAME]; int n; };
static void dirs_of(const struct unit *u, struct dirs *d)
{
    char cwd[P_MAX];
    d->n = 0;
    ksnprintf(cwd, sizeof cwd, "%s%s%s", SRC, *u->cwd ? "/" : "", u->cwd);
    for (int i = 1; i < u->ac && d->n < 23; i++) {
        const char *a = 0;
        if (!strncmp(u->av[i], "-I", 2) && u->av[i][2]) a = u->av[i] + 2;
        else if (!strcmp(u->av[i], "-isystem") && i + 1 < u->ac) a = u->av[++i];
        if (a && strip(cwd, a, d->d[d->n])) d->n++;
    }
    strlcpy(d->d[d->n++], "compiler/include", SRC_NAME);     /* what /usr/lib/cc/include is */
}

static uint8_t mark_no;
static void walk(int e, const struct dirs *d, const char *cwd, int *v, int *n, int max)
{
    if (e < 0 || ents[e].seen == mark_no || *n >= max) return;
    ents[e].seen = mark_no;
    v[(*n)++] = e;
    inc_of(e);
    char dir[SRC_NAME];
    strlcpy(dir, ents[e].name, sizeof dir);
    char *s = strrchr(dir, '/');
    if (s) *s = 0; else dir[0] = 0;
    const char *p = ents[e].inc;
    for (int i = 0; i < ents[e].ninc; i++, p += strlen(p) + 1) {
        int f = p[0] == '"' ? inc_one(dir, p + 1) : -1;
        if (f < 0 && p[0] == '"' && strcmp(dir, cwd)) f = inc_one(cwd, p + 1);
        for (int k = 0; k < d->n && f < 0; k++) f = inc_one(d->d[k], p + 1);
        walk(f, d, cwd, v, n, max);
    }
}

/* everything a compiled or assembled file is made of, itself first */
void closure(int ui, int *v, int *n, int max)
{
    const struct unit *u = &now.u[ui];
    static struct dirs d;
    *n = 0;
    if (!++mark_no) { for (int i = 0; i < nents; i++) ents[i].seen = 0; mark_no = 1; }
    if (u->tool == T_CC || u->tool == T_AS) { dirs_of(u, &d); walk(u->src, &d, u->cwd, v, n, max); }
    for (int i = 0; i < u->nin; i++) if (ents[u->in[i]].seen != mark_no && *n < max) { ents[u->in[i]].seen = mark_no; v[(*n)++] = u->in[i]; }
}

/* ------------------------------------------------------------ the list */
static int in_add(struct unit *u, const char *cwd, const char *p)
{
    char o[SRC_NAME];
    if (!strip(cwd, p, o)) return -1;
    int e = ent_add(o), *v = krealloc(u->in, (size_t)(u->nin + 1) * sizeof *v);
    if (!v || e < 0) return -1;
    u->in = v;
    u->in[u->nin++] = e;
    return e;
}

static struct unit *unit_new(int tool, const char *step, const char *cwd, int ac, char **av, const char *out)
{
    char o[SRC_NAME];
    if (!strip(cwd, out, o)) return 0;
    int e = ent_add(o);
    if (e < 0) return 0;
    int *mk = orig ? &ents[e].ounit : &ents[e].unit;
    if (*mk >= 0) return 0;                                  /* `uptodate` leaves it as the first one made it */
    if (cur->nu == cur->cu) {
        struct unit *m = krealloc(cur->u, (size_t)(cur->cu = cur->cu * 2 + 512) * sizeof *m);
        if (!m) return 0;
        cur->u = m;
    }
    *mk = cur->nu;
    struct unit *u = &cur->u[cur->nu++];
    memset(u, 0, sizeof *u);
    u->tool = tool;
    u->out = e;
    u->src = u->orig = u->affected = -1;
    u->step = kstrdup(step);
    u->cwd = strlen(cwd) > strlen(SRC) ? kstrdup(cwd + strlen(SRC) + 1) : kstrdup("");
    u->av = kzalloc((size_t)(ac + 1) * sizeof *u->av);
    for (int i = 0; i < ac && u->av; i++) u->av[i] = kstrdup(av[i]);
    u->ac = ac;
    return u;
}

static int is_o(const char *s) { size_t l = strlen(s); return l > 2 && (!strcmp(s + l - 2, ".o") || !strcmp(s + l - 2, ".a")); }

static void part_new(const char *cwd, const char *repo, const char *disk)
{
    char o[SRC_NAME];
    int kind = OWN_PROGRAM;
    if (!strip(cwd, repo, o)) return;
    if (!strcmp(disk, "-")) {
        const char *b = strrchr(o, '/');
        b = b ? b + 1 : o;
        if (!strcmp(b, "kernel.bin")) { kind = OWN_CORE; disk = OWN_CORE_PATH; }
        else if (!strcmp(b, "boot.bin") || !strcmp(b, "anim-disk.bin")) { kind = OWN_BOOT; disk = b; }
        else return;
    } else if (!strncmp(disk, "/lib/modules/", 13)) kind = OWN_ADDON;
    for (int i = 0; i < cur->np; i++) if (!strcmp(cur->p[i].path, disk)) return;
    if (cur->np == cur->cp) {
        struct spart *m = krealloc(cur->p, (size_t)(cur->cp = cur->cp * 2 + 256) * sizeof *m);
        if (!m) return;
        cur->p = m;
    }
    struct spart *p = &cur->p[cur->np++];
    memset(p, 0, sizeof *p);
    strlcpy(p->path, disk, sizeof p->path);
    p->kind = kind;
    p->ent = ent_add(o);
}

static void on_line(void *ctx, const char *step, const char *cwd, const char *word, unsigned long wl, int ac, char **av)
{
    char w[16];
    struct unit *u = 0;
    (void)ctx;
    if (wl >= sizeof w) return;
    memcpy(w, word, wl);
    w[wl] = 0;
    if (!strcmp(w, "output") && ac == 2) { if (strcmp(step, "cxxrt")) part_new(SRC, av[0], av[1]); return; }
    if (!strcmp(w, "cp") && ac == 2) { if ((u = unit_new(T_CP, step, cwd, ac, av, av[1]))) in_add(u, cwd, av[0]); return; }
    if (!strcmp(w, "elf2bin") && ac == 2) { if ((u = unit_new(T_GEN, step, cwd, ac, av, av[1]))) in_add(u, cwd, av[0]); return; }
    if (!strcmp(w, "panicart") && ac == 2) { if ((u = unit_new(T_GEN, step, cwd, ac, av, av[1]))) in_add(u, cwd, av[0]); return; }
    if (!strcmp(w, "kabi") && ac >= 2) { unit_new(T_GEN, step, cwd, ac, av, av[1]); return; }      /* whether it changes: abi_new */
    if (!strcmp(w, "ksyms") && ac == 2) { unit_new(T_GEN, step, cwd, ac, av, av[1]); return; }
    if (!strcmp(w, "dvpatch") && ac > 5 && strcmp(av[0], "--mods")) {
        cur->patch = kzalloc((size_t)(ac + 1) * sizeof(char *));
        for (int i = 0; i < ac && cur->patch; i++) cur->patch[i] = kstrdup(av[i]);
        cur->npatch = ac;
        return;
    }
    if (strcmp(w, "run") || ac < 3) return;
    const char *b = strrchr(av[0], '/'), *out = 0, *src = 0;
    b = b ? b + 1 : av[0];
    int cc = !strcmp(b, "cc") || !strcmp(b, "cc64.bin"), as = !strcmp(b, "as") || !strcmp(b, "as.bin"), ld = !strcmp(b, "ld") || !strcmp(b, "ld.bin"),
        ar = !strcmp(b, "ar") || !strcmp(b, "ar.bin");
    for (int i = 1; i + 1 < ac; i++) if (!strcmp(av[i], "-o")) out = av[i + 1];
    if (ar) {
        if (!(u = unit_new(T_AR, step, cwd, ac, av, av[2]))) return;
        for (int i = 3; i < ac; i++) in_add(u, cwd, av[i]);
        return;
    }
    if (!out || (!cc && !as && !ld)) return;
    if (!(u = unit_new(cc ? T_CC : as ? T_AS : T_LD, step, cwd, ac, av, out))) return;
    if (ld) {
        for (int i = 1; i < ac; i++) {
            if (!strcmp(av[i], "-T") && i + 1 < ac) in_add(u, cwd, av[++i]);
            else if (av[i][0] != '-' && is_o(av[i]) && strcmp(av[i - 1], "-o")) in_add(u, cwd, av[i]);
        }
    } else {
        for (int i = 1; i < ac; i++) {
            if (!strcmp(av[i], "-o") || !strcmp(av[i], "-f") || !strcmp(av[i], "-I") || !strcmp(av[i], "-isystem")) { i++; continue; }
            if (!strcmp(av[i], "-include") && i + 1 < ac) { in_add(u, cwd, av[++i]); continue; }
            if (av[i][0] != '-') src = av[i];
        }
        char o[SRC_NAME];
        if (src && strip(cwd, src, o)) { int k = (int)(u - cur->u), e = ent_add(o); u = &cur->u[k]; u->src = e; }
    }
    if (!strcmp(step, "tools2")) in_add(u, cwd, av[0]);      /* the second generation is made by the first */
}

/* ------------------------------------------------------------ dvmake's host: it reads the tree, and nothing is done */
static void *h_alloc(void *c, unsigned long n) { (void)c; return kzalloc(n ? n : 1); }
static void h_free(void *c, void *p) { (void)c; kmfree(p); }
static int h_ent(const char *path) { char o[SRC_NAME]; return strip(SRC, path, o) ? ent_find(o) : -1; }
static int h_read(void *c, const char *path, char **data, unsigned long *len)
{
    int e = h_ent(path);
    size_t n = 0;
    (void)c;
    *data = 0;
    if (!is_src(e) || !strncmp(ents[e].name, "ports/", 6)) return -ENOENT;       /* the ports are not built here */
    char *t;
    if (orig) { const char *w = src_was(e, &n); if ((t = kmalloc(n + 1))) { memcpy(t, w, n); t[n] = 0; } }
    else t = src_text(e, &n);
    if (!t) return -ENOENT;
    *data = t;
    *len = n;
    return 0;
}
static int h_write(void *c, const char *p, const char *d, unsigned long n, int x) { (void)c; (void)p; (void)d; (void)n; (void)x; return 0; }
static int h_stat(void *c, const char *path, long *mt, unsigned long *size)
{
    int e = h_ent(path);
    (void)c;
    if (mt) *mt = 0;
    if (size) *size = e >= 0 ? ents[e].size : 0;
    return e < 0 ? 0 : ents[e].dir ? 2 : is_src(e);
}
static int h_list(void *c, const char *dir, char **names)
{
    char o[SRC_NAME] = "";
    size_t l, cap = 65536, n = 0;
    int k = 0;
    (void)c;
    *names = 0;
    if (strcmp(dir, SRC) && !strip(SRC, dir, o)) return -ENOENT;
    char *b = kzalloc(cap);
    l = strlen(o);
    for (int i = 0; i < nents && b; i++) {
        const char *s = ents[i].name;
        if ((!ents[i].dir && !is_src(i)) || (l && (strncmp(s, o, l) || s[l] != '/'))) continue;
        s += l ? l + 1 : 0;
        if (!*s || strchr(s, '/')) continue;
        size_t m = strlen(s) + 1;
        if (n + m + 1 > cap) { char *g = krealloc(b, cap * 2); if (!g) break; b = g; cap *= 2; }
        memcpy(b + n, s, m);
        n += m;
        b[n] = 0;
        k++;
    }
    *names = b;
    return k;
}
static int h_path(void *c, const char *p) { (void)c; (void)p; return 0; }
static int h_prog(void *c, const char *n, char *o, unsigned long cap) { (void)c; strlcpy(o, n, cap); return 0; }
static int h_run(void *c, const char *cwd, int ac, char **av) { (void)c; (void)cwd; (void)ac; (void)av; return 0; }
static void h_log(void *c, const char *l) { (void)c; if (cur && !strncmp(l, "kabi: KABI_HASH ", 16)) strlcpy(cur->kabi, l + 16, 17); }
static long h_ms(void *c) { (void)c; return (long)clock_ms(); }
static int h_inf(void *c, const void *in, unsigned long n, void **o, unsigned long *ol, unsigned long max) { (void)c; (void)in; (void)n; (void)o; (void)ol; (void)max; return -1; }
static int h_no(void *c) { (void)c; return stop_asked; }
static void h_end(void *c, const char *n, int how, long ms, const char *why) { (void)c; (void)n; (void)how; (void)ms; (void)why; }

static int plan_one(struct plan *p, int o)
{
    struct dvm_host h = { 0, h_alloc, h_free, h_read, h_write, h_stat, h_list, h_path, h_path, h_path, h_prog, h_run, h_log, h_ms, h_inf, h_no, h_end };
    struct dvm_watch w = { 0, on_line };
    struct dvm_result *r = kzalloc(sizeof *r);
    struct dvm_opts op;
    memset(&op, 0, sizeof op);
    op.root = SRC;
    op.file = "build.dv";
    op.dry_run = 1;
    orig = o;
    cur = p;
    memset(p, 0, sizeof *p);
    dvm_set_watch(&w);
    int e = r ? dvm_build(&h, &op, r) : -1;
    dvm_set_watch(0);
    orig = 0;
    if (e) return fail("the build file cannot be read: %s: %s", r ? r->failed_step : "", r ? r->reason : "no memory");
    kmfree(r);
    return 0;
}

/* what the packages' files say about a part */
static void part_words(void)
{
    for (int i = 0; i < nents; i++) {
        const char *b = strrchr(ents[i].name, '/');
        size_t l = strlen(ents[i].name), n;
        if (!ents[i].src || strncmp(ents[i].name, "pkg/", 4) || l < 9 || strcmp(ents[i].name + l - 4, ".pkg")) continue;
        char *t = src_text(i, &n), *s = t ? strstr(t, "\nsummary") : 0, *z;
        if (s && (s = strchr(s, '='))) {
            for (s++; *s == ' '; ) s++;
            char keep[200];
            z = strchr(s, '\n');
            strlcpy(keep, s, z ? KMIN((size_t)(z - s) + 1, sizeof keep) : sizeof keep);
            for (int k = 0; k < now.np; k++) {
                struct spart *p = &now.p[k];
                char m[SRC_NAME + 2];
                const char *pb = strrchr(p->path, '/');
                pb = pb ? pb + 1 : p->path;
                if (p->words[0]) continue;
                ksnprintf(m, sizeof m, "%s=", p->path);
                size_t bl = strlen(pb);
                int mod = p->kind == OWN_ADDON && !strncmp(b + 1, "mod-", 4) && bl > 3 && !strncmp(b + 5, pb, bl - 3) && !strcmp(b + 5 + bl - 3, ".pkg");
                if (mod || strstr(t, m)) strlcpy(p->words, keep, sizeof p->words);
            }
        }
        kmfree(t);
    }
    for (int k = 0; k < now.np; k++) {
        struct spart *p = &now.p[k];
        if (p->kind == OWN_CORE) strlcpy(p->words, "the core of DeviOS, the kernel", sizeof p->words);
        else if (p->kind == OWN_BOOT) strlcpy(p->words, "what starts the computer before DeviOS", sizeof p->words);
        else if (!p->words[0]) strlcpy(p->words, p->kind == OWN_ADDON ? "an add-on of the kernel" : "a file of DeviOS", sizeof p->words);
    }
}

int plan_make(void)
{
    for (int i = 0; i < nents; i++) ents[i].unit = ents[i].ounit = -1;
    if (plan_one(&now, 0)) return 1;
    build_changed = 0;
    int core = 0;
    for (int i = 0; i < nents; i++) {
        const char *s = strrchr(ents[i].name, '.');
        if (!ents[i].changed) continue;
        core |= strncmp(ents[i].name, "apps/", 5) && strncmp(ents[i].name, "user/", 5) && strncmp(ents[i].name, "lib/", 4);
        if (!strcmp(ents[i].name, "Makefile") || !strcmp(ents[i].name, "build.dv") || (s && !strcmp(s, ".mk")) || ents[i].src != ents[i].was) build_changed = 1;
    }
    abi_new = 0;
    if (build_changed || core) {                             /* none of the ABI's headers lies in apps/, user/ or lib/ */
        if (plan_one(&was, 1)) return 1;
        abi_new = strcmp(now.kabi, was.kabi) != 0;
    }
    for (int i = 0; i < now.nu; i++) {
        struct unit *u = &now.u[i];
        int o = build_changed ? ents[u->out].ounit : i;
        if (build_changed && o >= 0) {
            struct unit *v = &was.u[o];
            int same = u->ac == v->ac && !strcmp(u->cwd, v->cwd);
            for (int k = 0; same && k < u->ac; k++) same = !strcmp(u->av[k], v->av[k]);
            if (!same) u->affected = u->other = 1;
        } else if (o < 0) u->affected = u->other = 1;
        u->orig = o;
    }
    part_words();
    return 0;
}

int part_find(const char *path)
{
    for (int i = 0; i < now.np; i++) if (!strcmp(now.p[i].path, path)) return i;
    for (int i = 0; i < now.np; i++) {                       /* "dv-shell", "sound.ko", "sound" */
        const char *b = strrchr(now.p[i].path, '/');
        size_t l = strlen(path);
        if (b && !strncmp(b + 1, path, l) && (!b[1 + l] || !strcmp(b + 1 + l, ".ko"))) return i;
    }
    if (!strcmp(path, "kernel")) return part_find(OWN_CORE_PATH);
    return -1;
}

/* ------------------------------------------------------------ what hangs on the changes */
int src_differs(int ui, uint8_t *seen)                       /* after the objects were built: is anything in it another one than DeviOS's? */
{
    struct unit *u = &now.u[ui];
    if (seen[ui] || !unit_affected(ui)) return 0;
    seen[ui] = 1;
    if (u->st == 3 && (u->tool == T_CC || u->tool == T_AS)) return u->res != 1;
    if (u->other || (abi_new && !strcmp(ents[u->out].name, "kernel/kabi.h"))) return 1;
    int *v = kmalloc(8192 * sizeof *v), n = 0, r = 0;
    if (!v) return 1;
    closure(ui, v, &n, 8192);
    for (int i = 0; i < n && !r; i++) r = ents[v[i]].changed || (ents[v[i]].unit >= 0 && ents[v[i]].unit != ui && src_differs(ents[v[i]].unit, seen));
    kmfree(v);
    return r;
}

/* ------------------------------------------------------------ one step for real, by dvmake's own code */
static const char *r_root;
static int r_orig;
static int (*r_run)(const char *cwd, int ac, char **av);
static int r_read(void *c, const char *path, char **data, unsigned long *len)
{
    char o[SRC_NAME], f[P_MAX];
    size_t n = 0;
    (void)c;
    *data = 0;
    if (!strip(SRC, path, o) || !strncmp(o, "ports/", 6)) return -ENOENT;
    int e = ent_find(o);
    char *t = 0;
    if (r_orig && e >= 0 && ents[e].was) { const char *w = src_was(e, &n); if (w && (t = kmalloc(n + 1))) { memcpy(t, w, n); t[n] = 0; } }
    else { path_in(f, r_root, o); if (is_file(f)) t = rd(f, &n); }
    if (!t) return -ENOENT;
    *data = t;
    *len = n;
    return 0;
}
static int r_write(void *c, const char *path, const char *d, unsigned long n, int x)
{
    char o[SRC_NAME];
    (void)c; (void)x;
    return strip(SRC, path, o) ? src_put(r_root, o, d, n) : -EINVAL;
}
static int r_go(void *c, const char *cwd, int ac, char **av) { (void)c; return r_run ? r_run(cwd, ac, av) : 0; }
static int r_inf(void *c, const void *in, unsigned long n, void **o, unsigned long *ol, unsigned long max)
{
    size_t l = 0;
    (void)c;
    int r = inflate_zlib(in, n, o, &l, max);
    *ol = l;
    return r;
}
int plan_run(const char *step, const char *rt, int o, int (*run)(const char *cwd, int ac, char **av))
{
    struct dvm_host h = { 0, h_alloc, h_free, r_read, r_write, h_stat, h_list, h_path, h_path, h_path, h_prog, r_go, h_log, h_ms, r_inf, h_no, h_end };
    struct dvm_result *r = kzalloc(sizeof *r);
    struct dvm_opts op;
    memset(&op, 0, sizeof op);
    op.root = SRC;
    op.file = "build.dv";
    op.only = step;
    cur = 0;
    orig = r_orig = o;
    r_root = rt;
    r_run = run;
    int e = r ? dvm_build(&h, &op, r) : -1;
    orig = 0;
    if (e) return build_errors() ? 1 : fail("%s: %s", step, r ? r->reason : "no memory");      /* the linker's own words were said already */
    kmfree(r);
    return 0;
}

static int *cv;
int unit_affected(int ui)
{
    struct unit *u = &now.u[ui];
    if (u->affected >= 0) return u->affected;
    u->affected = 0;                                         /* (nothing goes round in circles) */
    int n = 0, r = 0;
    if (!cv) cv = kmalloc((size_t)8192 * sizeof *cv);
    if (u->tool == T_GEN && abi_new && !strcmp(ents[u->out].name, "kernel/kabi.h")) r = 1;
    if (!cv) return 1;
    closure(ui, cv, &n, 8192);
    int *mine = kmalloc((size_t)(n + 1) * sizeof *mine);
    if (!mine) return 1;
    memcpy(mine, cv, (size_t)n * sizeof *mine);
    for (int i = 0; i < n && !r; i++) r = ents[mine[i]].changed || (ents[mine[i]].unit >= 0 && ents[mine[i]].unit != ui && unit_affected(ents[mine[i]].unit));
    kmfree(mine);
    return u->affected = r;
}

/* does a source of the list (own.h) go into it, and is it affected?  Also through an archive and into the core's add-ons */
static void flags_of(int e, int *f, uint8_t *seen)
{
    if (e < 0 || seen[e] || ents[e].unit < 0 || !unit_affected(ents[e].unit)) return;
    seen[e] = 1;
    struct unit *u = &now.u[ents[e].unit];
    if (u->res == 1) return;                                 /* built, and it is DeviOS's */
    if (u->tool == T_CC || u->tool == T_AS) {
        int *v = kmalloc(8192 * sizeof *v), n = 0;
        if (u->src >= 0 && own_protected_source(ents[u->src].name)) *f |= OWN_F_PROTECTS;
        if (u->src >= 0 && own_disk_source(ents[u->src].name) && strstr(ents[e].name, "kernel/")) *f |= OWN_F_DISK;
        if (v) closure(ents[e].unit, v, &n, 8192);
        for (int i = 0; i < n; i++) {
            if (ents[v[i]].changed && own_protected_source(ents[v[i]].name) && !strstr(ents[v[i]].name, ".h")) *f |= OWN_F_PROTECTS;
            flags_of(v[i], f, seen);
        }
        kmfree(v);
    } else for (int i = 0; i < u->nin; i++) flags_of(u->in[i], f, seen);
}

void plan_affected(void)
{
    uint8_t *seen = kmalloc((size_t)nents + 1);
    for (int i = 0; i < now.np && seen; i++) {
        struct spart *p = &now.p[i];
        struct ent *x = &ents[p->ent];
        p->flags = 0;
        p->affected = x->unit >= 0 ? unit_affected(x->unit) : x->changed;
        if (abi_new && p->kind == OWN_ADDON) p->affected = 1;
        if (!p->affected) continue;
        memset(seen, 0, (size_t)nents + 1);
        flags_of(p->ent, &p->flags, seen);
        if (own_protected_part(p->path)) p->flags |= OWN_F_PROTECTS;
        if (abi_new && (p->kind == OWN_ADDON || p->kind == OWN_CORE)) p->flags |= OWN_F_ABI | OWN_F_RESTART;
        if (!strcmp(p->path, KP_ORIGINAL)) p->flags |= OWN_F_WINDOW;
    }
    kmfree(seen);
}
