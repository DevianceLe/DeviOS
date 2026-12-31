/* src_build.c -- builds what hangs on the owner's changes, and only that (src.h).
 *
 * An object whose source and headers are all DeviOS's is DeviOS's object.  One that something changed goes into is compiled twice, as it is now
 * and in .orig as DeviOS has it: are both the same, nothing hangs on it any more, and what is linked from nothing but such objects is
 * DeviOS's own file and is not made at all.  So a header that 40 programs read costs seconds, not 40 programs that are "changed".
 * The tools are /usr/bin/cc, as, ld and ar, each behind the fence with nothing but the project's folder. */
#include "src.h"
#include "dvmake.h"
#include "dvpatch.h"
#include "image.h"
#include "keeper.h"

#define JOBS 16
struct work { struct child c; int unit, orig, used, n; char *out; };
static struct work wk[JOBS];
static int njobs, nerr, total, done_, bad_tools;
static uint64_t t0, said, in_start;
static int nstart;                                           /* how long starting programs took, for tests */
static int quiet;                                            /* a look: its lines go to the model */
static struct dvf_policy pol;
struct udep { int *ch, nch, *dep, ndep; };                   /* the changed files in it, the units before it */
static struct udep *ud;

int build_errors(void) { return nerr; }

enum { S_NONE, S_WANT, S_RUN, S_DONE, S_BAD };

/* ------------------------------------------------------------ programs */
static const char *tool_path(const char *a0)
{
    const char *b = strrchr(a0, '/');
    b = b ? b + 1 : a0;
    if (!strcmp(b, "cc") || !strcmp(b, "cc64.bin")) return env_or("APPKIT_CC", "/usr/bin/cc");
    if (!strcmp(b, "as") || !strcmp(b, "as.bin")) return env_or("APPKIT_AS", "/usr/bin/as");
    if (!strcmp(b, "ld") || !strcmp(b, "ld.bin")) return env_or("APPKIT_LD", "/usr/bin/ld");
    if (!strcmp(b, "ar") || !strcmp(b, "ar.bin")) return env_or("APPKIT_AR", "/usr/bin/ar");
    return 0;
}

static int tools_ready(void)
{
    const char *const t[] = { tool_path("cc"), tool_path("as"), tool_path("ld"), tool_path("ar") };
    fence_init(&pol, 0, SRC, 0);
    for (int i = 0; i < 4; i++) {
        struct vfs_stat st;
        if (vfs_stat(t[i], &st)) return fail("the compiler is not on this computer: install the package \"devtools\" in Software");
        fence_program(&pol, t[i]);
    }
    uint8_t cpus[128];
    long r = dv_syscall(204, 0, sizeof cpus, (long)cpus, 0, 0, 0);
    for (long i = 0; i < r; i++) for (int k = 0; k < 8; k++) njobs += cpus[i] >> k & 1;
    njobs = KCLAMP(njobs, 1, JOBS);
    char *mi = rd("/proc/meminfo", 0), *av = mi ? strstr(mi, "MemAvailable:") : 0;      /* a large C++ or font file takes some 200 MB */
    if (av) njobs = KCLAMP((int)(kstrtol(av + 13, 0, 10) / (256 * 1024)), 1, njobs);
    kmfree(mi);
    if (env_or("APPKIT_JOBS", 0)) njobs = KCLAMP((int)kstrtol(env_or("APPKIT_JOBS", "1"), 0, 10), 1, JOBS);
    t0 = clock_ms();
    return 0;
}

/* starts a tool in ROOT/cwd: long lines go through a file, as in dvbuild.c */
static int start(struct child *c, const char *rt, const char *cwd, int ac, char *const *av, const char *a0)
{
    char dir[P_MAX], rsp[P_MAX], at[P_MAX + 2], *v[64];
    size_t len = 0;
    if (*cwd) path_in(dir, rt, cwd); else strlcpy(dir, rt, sizeof dir);
    vfs_mkdir_p(dir, 0755);
    for (int i = 0; i < ac; i++) len += strlen(av[i]) + 1;
    v[0] = (char *)a0;
    if (ac > 60 || len > 12000) {
        static int no;
        char *b = kmalloc(len + 1);
        size_t n = 0;
        for (int i = 1; i < ac; i++) n += (size_t)ksnprintf(b + n, len + 1 - n, "%s\n", av[i]);
        ksnprintf(rsp, sizeof rsp, "%s/.kit/rsp%d", SRC, no++ % 64);
        int e = vfs_write_all(rsp, b, n);
        kmfree(b);
        if (e) return fail("%s cannot be written: %s", rsp, kstrerror(e));
        ksnprintf(at, sizeof at, "@%s", rsp);
        v[1] = at;
        v[2] = 0;
    } else { for (int i = 1; i < ac; i++) v[i] = av[i]; v[ac] = 0; }
    uint64_t t = clock_ms();
    int r = child_start(c, v, 0, dir, &pol, -1);
    in_start += clock_ms() - t;
    nstart++;
    return r;
}

static void out_dir(const char *rt, const char *rel) { char f[P_MAX], *s; path_in(f, rt, rel); s = strrchr(f, '/'); *s = 0; vfs_mkdir_p(f, 0755); }

/* ------------------------------------------------------------ the original tree, as far as it is needed */
static void orig_file(int e)
{
    char f[P_MAX];
    size_t n;
    const char *t;
    path_in(f, ORIG, ents[e].name);
    if (!ents[e].was || is_file(f) || !(t = src_was(e, &n))) return;
    src_put(ORIG, ents[e].name, t, n);
}
/* the files of the unit's closure, and what the original of a changed one includes */
static void orig_files(int ui)
{
    int *v = kmalloc(8192 * sizeof *v), n = 0;
    if (!v) return;
    closure(ui, v, &n, 8192);
    for (int i = 0; i < n; i++) orig_file(v[i]);
    int ch = 0;
    for (int i = 0; i < n; i++) ch |= ents[v[i]].changed && ents[v[i]].was;
    if (ch) {                                                /* once more with the originals' own #include lines */
        closure_was(1);
        closure(ui, v, &n, 8192);
        for (int i = 0; i < n; i++) orig_file(v[i]);
        closure_was(0);
    }
    kmfree(v);
}

/* kernel/kabi.h, kernel/panic_art.c, kernel/ksyms.bin: made by dvmake's own code */
static int gen(const char *rt, int o)
{
    char f[P_MAX], *t;
    const char *h = o && abi_new ? was.kabi : now.kabi;
    static int did[2];
    path_in(f, rt, "kernel/kabi.h");
    t = is_file(f) ? rd(f, 0) : 0;
    int ok = t && strstr(t, h);
    kmfree(t);
    path_in(f, rt, "kernel/panic_art.c");
    ok = ok && is_file(f);
    path_in(f, rt, "kernel/ksyms.bin");
    ok = ok && is_file(f);
    if (ok || did[o]) return 0;
    did[o] = 1;
    return plan_run("kernel-gen", rt, o, 0);
}

/* ------------------------------------------------------------ what is wanted */
static void want(int ui, int all)                            /* all: everything it is made of; else only what is affected */
{
    struct unit *u = &now.u[ui];
    if (u->st == S_DONE || u->st == S_WANT || u->st == S_RUN) { if (!all || u->st != S_DONE) return; }
    if (!all && !unit_affected(ui)) return;
    if (u->st == S_NONE) {
        int *v = kmalloc(8192 * sizeof *v), n = 0, nc = 0, nd = 0;
        closure(ui, v, &n, 8192);
        for (int i = 0; i < n; i++) { nc += ents[v[i]].changed; nd += ents[v[i]].unit >= 0 && ents[v[i]].unit != ui && !ents[v[i]].src; }
        ud[ui].ch = kmalloc((size_t)(nc + 1) * sizeof(int));
        ud[ui].dep = kmalloc((size_t)(nd + 1) * sizeof(int));
        for (int i = 0; i < n; i++) {
            if (ents[v[i]].changed) ud[ui].ch[ud[ui].nch++] = v[i];
            if (ents[v[i]].unit >= 0 && ents[v[i]].unit != ui && !ents[v[i]].src) ud[ui].dep[ud[ui].ndep++] = ents[v[i]].unit;
        }
        kmfree(v);
    }
    if (u->st == S_NONE) { u->st = S_WANT; total++; }
    for (int i = 0; i < ud[ui].ndep; i++) want(ud[ui].dep[i], all);
}

/* only the compiled ones that are affected; whether the rest is needed is seen from them */
static void want_objects(int ui, uint8_t *seen)
{
    if (seen[ui] || !unit_affected(ui)) return;
    seen[ui] = 1;
    struct unit *u = &now.u[ui];
    int *v = kmalloc(8192 * sizeof *v), n = 0;
    closure(ui, v, &n, 8192);
    int gen_in = 0;
    for (int i = 0; i < n; i++) if (ents[v[i]].unit >= 0 && ents[v[i]].unit != ui && !ents[v[i]].src) {
        want_objects(ents[v[i]].unit, seen);
        gen_in |= unit_affected(ents[v[i]].unit) && now.u[ents[v[i]].unit].tool != T_GEN;
    }
    kmfree(v);
    if ((u->tool == T_CC || u->tool == T_AS) && !gen_in && strcmp(u->step, "tools2")) want(ui, 1);
}

static uint64_t key_of(int ui)
{
    struct unit *u = &now.u[ui];
    if (!unit_affected(ui)) return 1;
    uint64_t k = fnv(0, "k1", 2);
    if (u->tool == T_GEN) k = fnv(k, now.kabi, strlen(now.kabi));
    for (int i = 1; i < u->ac; i++) k = fnv(k, u->av[i], strlen(u->av[i]) + 1);
    for (int i = 0; i < ud[ui].nch; i++) {
        struct ent *x = &ents[ud[ui].ch[i]];
        k = fnv(k, x->name, strlen(x->name) + 1);
        k = fnv(k, &x->hash, 8);
    }
    for (int i = 0; i < ud[ui].ndep; i++) {
        struct unit *d = &now.u[ud[ui].dep[i]];
        k = fnv(k, &d->res, 8);
    }
    return k ? k : 2;
}

static int all_same(int ui)                                  /* made of nothing that is another one than DeviOS's */
{
    struct unit *u = &now.u[ui];
    if (u->orig < 0 || u->other || (abi_new && !strcmp(ents[u->out].name, "kernel/kabi.h"))) return 0;
    if (ud[ui].nch) return 0;
    for (int i = 0; i < ud[ui].ndep; i++) if (now.u[ud[ui].dep[i]].res != 1) return 0;
    return 1;
}

/* ------------------------------------------------------------ errors of the compiler */
static int last_file = -1, last_line;
static void errors(const char *rt, struct unit *u, const char *out, int code)
{
    int k = 0;
    for (const char *s = out; s && *s && k < 3; ) {
        const char *e = strchr(s, '\n');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        char b[700], *m, *c, name[SRC_NAME] = "";
        strlcpy(b, s, KMIN(l + 1, sizeof b));
        s = e ? e + 1 : 0;
        if (!(m = strstr(b, ": error: "))) { if (strstr(b, "undefined reference") || strstr(b, "multiple definition") || !strncmp(b, "error: ", 7)) { say("error %s: %s", ents[u->out].name, b); nerr++; k++; } continue; }
        *m = 0;
        for (c = m; c > b && k_isdigit(c[-1]); c--) { }
        int line = (int)kstrtol(c, 0, 10);
        if (c > b) c[-1] = 0;
        char p[2 * P_MAX];
        if (b[0] == '/') strlcpy(p, b, sizeof p); else ksnprintf(p, sizeof p, "%s/%s%s%s", rt, u->cwd, *u->cwd ? "/" : "", b);
        plan_strip(p, rt, name);
        int f = ent_find(name);
        k++;
        nerr++;
        if (f >= 0 && f == last_file && line == last_line) continue;     /* a header's mistake, once for all who read it */
        last_file = f;
        last_line = line;
        say("error %s:%d: %s", name[0] ? name : b, line, m + 9);
        size_t n = 0;
        char *t = f >= 0 ? src_text(f, &n) : 0;
        const char *at = t ? c_goto(t, n, KMAX(line - 1, 1)) : 0;
        for (int i = KMAX(line - 1, 1); at && *at && i <= line + 1; i++) {
            const char *z = strchr(at, '\n');
            say("source %s%d: %.*s", i == line ? ">" : " ", i, (int)KMIN(z ? (size_t)(z - at) : strlen(at), 200u), at);
            at = z ? z + 1 : 0;
        }
        kmfree(t);
    }
    if (!k) { nerr++; say("error %s: %s ended with %d: %.300s", ents[u->src >= 0 ? u->src : u->out].name, tool_path(u->av[0]) ? tool_path(u->av[0]) : u->av[0], code, out ? out : ""); }
}

/* ------------------------------------------------------------ doing */
static int run_one(const char *rt, struct unit *u, struct work *w)   /* 0 it runs, 1 it did not start */
{
    char **av = kzalloc((size_t)(u->ac + 1) * sizeof *av), o[P_MAX], gen1[P_MAX];
    const char *a0 = tool_path(u->av[0]);
    int e;
    if (!strcmp(u->step, "tools2") && u->nin && unit_affected(ents[u->in[u->nin - 1]].unit >= 0 ? ents[u->in[u->nin - 1]].unit : 0)) {      /* a changed compiler compiles itself */
        path_in(gen1, SRC, ents[u->in[u->nin - 1]].name);
        a0 = gen1;
    }
    for (int i = 0; i < u->ac; i++) av[i] = u->av[i];
    out_dir(rt, ents[u->out].name);
    for (int i = 1; i + 1 < u->ac; i++) if (!strcmp(av[i], "-o")) { ksnprintf(o, sizeof o, "%s.new", av[i + 1]); av[i + 1] = o; }
    if (u->tool == T_AR) { ksnprintf(o, sizeof o, "%s.new", av[2]); av[2] = o; path_in(gen1, rt, ents[u->out].name); strlcat(gen1, ".new", sizeof gen1); dv_unlink(gen1); }
    memset(w, 0, sizeof *w);
    e = start(&w->c, rt, u->cwd, u->ac, av, a0);
    kmfree(av);
    if (e) { bad_tools = 1; return 1; }
    w->used = 1;
    w->n = 0;
    w->out = kzalloc(16385);
    return 0;
}

static int settle(const char *rt, struct unit *u, int ok)    /* X.new becomes X */
{
    char a[P_MAX], b[P_MAX];
    path_in(b, rt, ents[u->out].name);
    ksnprintf(a, sizeof a, "%s.new", b);
    if (!ok) { dv_unlink(a); return 0; }
    if (u->tool == T_LD) dv_syscall(90, (long)a, 0755, 0, 0, 0, 0);
    return dv_rename(a, b);
}

static int same_files(const char *a, const char *b)
{
    size_t n = 0, m = 0;
    char *x = is_file(a) ? rd(a, &n) : 0, *y = is_file(b) ? rd(b, &m) : 0;
    int r = x && y && n == m && !memcmp(x, y, n);
    kmfree(x);
    kmfree(y);
    return r;
}
/* an object: the same code and data as DeviOS's, though the compiler's note of the structs it saw may differ (src_obj.c) */
static int same_objects(const char *a, const char *b)
{
    size_t n = 0, m = 0;
    char *x = is_file(a) ? rd(a, &n) : 0, *y = is_file(b) ? rd(b, &m) : 0;
    int r = x && y && obj_same(x, n, y, m);
    kmfree(x);
    kmfree(y);
    return r;
}

static void unit_done(int ui)
{
    struct unit *u = &now.u[ui];
    char a[P_MAX], b[P_MAX];
    path_in(a, SRC, ents[u->out].name);
    path_in(b, ORIG, ents[u->out].name);
    if (u->key == 1) u->res = 1;
    else if ((u->tool == T_CC || u->tool == T_AS) && u->orig >= 0) u->res = same_objects(a, b) ? 1 : u->key;
    else u->res = all_same(ui) ? 1 : u->key;
    ents[u->out].key = u->key;
    ents[u->out].res = u->res;
    u->st = S_DONE;
    done_++;
}

static int core_link(const char *rt, int o);
static int fresh(int ui)
{
    char f[P_MAX];
    struct unit *u = &now.u[ui];
    path_in(f, SRC, ents[u->out].name);
    return ents[u->out].key == u->key && is_file(f);
}

static int ready(int ui)
{
    int r = 1;
    for (int i = 0; i < ud[ui].ndep; i++) {
        int s = now.u[ud[ui].dep[i]].st;
        if (s == S_BAD) return -1;
        if (s != S_DONE) r = 0;
    }
    return r;
}

/* cp, elf2bin and what dvmake makes by itself: done here and now; 1: it did not work */
static int do_here(int ui)
{
    struct unit *u = &now.u[ui];
    char a[P_MAX], b[P_MAX];
    path_in(b, SRC, ents[u->out].name);
    if (u->tool == T_CP) {
        size_t n;
        path_in(a, SRC, ents[u->in[0]].name);
        char *t = rd(a, &n);
        out_dir(SRC, ents[u->out].name);
        int e = t ? wr(b, t, n, 0755) : -ENOENT;
        kmfree(t);
        return e ? fail("%s cannot be made: %s", ents[u->out].name, kstrerror(e)) : 0;
    }
    if (!strcmp(u->step, "kernel-link")) return core_link(SRC, 0);
    return gen(SRC, 0);
}

static void progress(const char *what)
{
    uint64_t t = clock_ms();
    if (quiet || t - said < 400) return;
    said = t;
    say("progress %d %s", total ? KMIN(done_ * 100 / total, 99) : 0, what);
}

/* everything with st == S_WANT; 0, or 1: errors were said */
static int work(void)
{
    int running = 0, *list = kmalloc((size_t)(now.nu + 1) * sizeof *list), n = 0;
    for (int i = 0; i < now.nu; i++) if (now.u[i].st == S_WANT) list[n++] = i;
    /* a stamp that is about to be wrong goes first: a power cut leaves none that lies */
    int gone = 0;
    for (;;) {
        int left = 0, moved = 0;
        for (int k = 0; k < n && !stop_asked && !bad_tools; k++) {
            int ui = list[k];
            struct unit *u = &now.u[ui];
            if (u->st != S_WANT) continue;
            int r = ready(ui);
            if (r < 0) { u->st = S_BAD; moved = 1; continue; }
            left++;
            if (!r || nerr >= 6) continue;
            if (!u->key) {
                u->key = key_of(ui);
                if (fresh(ui)) { u->res = ents[u->out].res; u->st = S_DONE; done_++; moved = 1; continue; }
                if (ents[u->out].key) { ents[u->out].key = 0; gone = 1; }
            }
            if (u->tool == T_CP || u->tool == T_GEN || !strcmp(u->step, "kernel-link")) {
                if (gone) { keys_save(); gone = 0; }
                if (do_here(ui)) { u->st = S_BAD; nerr++; }
                else unit_done(ui);
                moved = 1;
                continue;
            }
            if (running >= njobs) break;
            if (gone) { keys_save(); gone = 0; }
            struct work *w = wk;
            while (w->used) w++;
            if (run_one(SRC, u, w)) break;
            w->unit = ui;
            running++;
            u->st = S_RUN;
            moved = 1;
            progress(ents[u->src >= 0 ? u->src : u->out].name);
        }
        if (!running) { if (!moved || stop_asked || bad_tools || !left) break; continue; }
        struct dv_pollfd pf[2 * JOBS];
        int np = 0, who[2 * JOBS];
        for (int i = 0; i < JOBS; i++) if (wk[i].used) { pf[np] = (struct dv_pollfd){ wk[i].c.fd, DV_POLLIN, 0 }; who[np++] = i; }
        if (dv_poll(pf, np, 200) <= 0 && !stop_asked) continue;
        for (int i = 0; i < np; i++) {
            struct work *w = &wk[who[i]];
            struct unit *u = &now.u[w->unit];
            char b[4096];
            struct lines rep = { { 0 }, 0 };
            int st = 0;
            if (stop_asked) dv_kill(-w->c.pid, 9);
            else {
                if (!pf[i].revents) continue;
                long k = dv_read(w->c.fd, b, sizeof b);
                if (k == -EINTR) continue;
                if (k > 0) { k = KMIN(k, 16384 - w->n); memcpy(w->out + w->n, b, (size_t)k); w->n += (int)k; continue; }
            }
            dv_close(w->c.fd);
            child_wait(w->c.pid, 0, &st);
            child_reports(&w->c, &rep);
            dv_close(w->c.rep);
            const char *rt = w->orig ? ORIG : SRC;
            int code = st & 127 ? 128 + (st & 127) : st >> 8 & 255, e = settle(rt, u, !code);
            running--;
            w->used = 0;
            w->out[w->n] = 0;
            if (stop_asked) { }
            else if (w->orig && code) { char f[P_MAX]; path_in(f, ORIG, ents[u->out].name); dv_unlink(f); unit_done(w->unit); }      /* no original to compare with: it counts as another one */
            else if (code) { u->st = S_BAD; errors(rt, u, w->out, code); }
            else if (e) { u->st = S_BAD; nerr++; say("error %s cannot be written: %s", ents[u->out].name, kstrerror(e)); }
            else if (!w->orig && u->key != 1 && u->orig >= 0 && (u->tool == T_CC || u->tool == T_AS) && !(ents[u->out].name[0] == 'k' && u->src >= 0 && strstr(ents[u->src].name, "bootmods."))) {
                char f[P_MAX];                               /* now DeviOS's own object of it */
                path_in(f, ORIG, ents[u->out].name);
                if (is_file(f)) unit_done(w->unit);
                else {
                    gen(ORIG, 1);
                    orig_files(w->unit);
                    struct unit *v = build_changed ? &was.u[u->orig] : u;
                    struct work x;
                    int un = w->unit;
                    if (run_one(ORIG, v, &x)) { kmfree(w->out); w->out = 0; continue; }
                    kmfree(w->out);
                    *w = x;
                    w->unit = un;
                    w->orig = 1;
                    running++;
                    continue;
                }
            } else unit_done(w->unit);
            kmfree(w->out);
            w->out = 0;
        }
        if (stop_asked && !running) break;
    }
    kmfree(list);
    if (env_or("APPKIT_TIMES", 0)) {
        char *a = rd("/proc/self/statm", 0), *m = rd("/proc/self/maps", 0);
        int l = 0;
        for (char *q = m; q && *q; q++) l += *q == '\n';
        say("note memory (pages) %s in %d areas", a ? a : "", l);
        kmfree(a);
        kmfree(m);
    }
    if (env_or("APPKIT_TIMES", 0)) say("note %d ms, %d programs, %d ms to start them, %d at once", (int)(clock_ms() - t0), nstart, (int)in_start, njobs);
    keys_save();
    if (stop_asked) return fail("stopped");
    if (bad_tools) return 1;                                 /* child_start said why */
    return nerr != 0;
}

/* ------------------------------------------------------------ the core: dvmake's own step kernel-link, with its symbol table and its checks */
static const char *lk_root;
static int link_run(const char *cwd, int ac, char **av)
{
    struct child c;
    char rel[SRC_NAME] = "", *out = kzalloc(16385);
    size_t n = 0;
    int st = 0;
    if (strlen(cwd) > strlen(SRC)) strlcpy(rel, cwd + strlen(SRC) + 1, sizeof rel);
    if (start(&c, lk_root, rel, ac, av, tool_path(av[0]))) { bad_tools = 1; return -1; }
    for (long k; (k = dv_read(c.fd, out + n, 16384 - n)) > 0 || k == -EINTR; ) if (k > 0 && (n += (size_t)k) >= 16384) n = 8192;
    dv_close(c.fd);
    child_wait(c.pid, 0, &st);
    dv_close(c.rep);
    out[n] = 0;
    if (st) for (char *s = out, *e; s && *s; s = e) { if ((e = strchr(s, '\n'))) *e++ = 0; if (strstr(s, "undefined") || strstr(s, "multiple") || strstr(s, "error")) { say("error kernel: %s", s); if (++nerr > 5) break; } }
    kmfree(out);
    return st & 127 ? 128 : st >> 8 & 255;
}
static int core_link(const char *rt, int o)
{
    static int did[2];
    if (did[o]) return 0;
    lk_root = rt;
    if (!o) say("progress 95 the core is put together");
    if (plan_run("kernel-link", rt, o, link_run)) return 1;
    did[o] = 1;
    return 0;
}

/* ------------------------------------------------------------ the commands */
static int last_build(void) { char f[P_MAX]; path_in(f, SRC, ".kit/build"); char *t = is_file(f) ? rd(f, 0) : 0; int n = t ? (int)kstrtol(t, 0, 10) : 0; kmfree(t); return n; }
static uint64_t state_hash(void)
{
    uint64_t k = fnv(0, "s1", 2);
    for (int i = 0; i < nents; i++) if (ents[i].changed) { k = fnv(k, ents[i].name, strlen(ents[i].name) + 1); k = fnv(k, &ents[i].hash, 8); }
    return k;
}

static char *rec;
static size_t nrec, crec;
static void rec_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rec_add(const char *fmt, ...)
{
    va_list ap;
    if (nrec + 1024 > crec) rec = krealloc(rec, crec = crec * 2 + 16384);
    va_start(ap, fmt);
    int k = kvsnprintf(rec + nrec, 1000, fmt, ap);
    va_end(ap);
    nrec += (size_t)KMIN(k, 999);
    rec[nrec++] = '\n';
    rec[nrec] = 0;
}

static int in_part(int e, int obj, uint8_t *seen)            /* is this object among what the file is made of */
{
    if (e == obj) return 1;
    if (e < 0 || seen[e] || ents[e].unit < 0) return 0;
    seen[e] = 1;
    struct unit *u = &now.u[ents[e].unit];
    struct udep *d = &ud[ents[e].unit];
    if (u->st == S_NONE) { for (int i = 0; i < u->nin; i++) if (in_part(u->in[i], obj, seen)) return 1; }
    for (int i = 0; i < d->ndep; i++) if (in_part(now.u[d->dep[i]].out, obj, seen)) return 1;
    return 0;
}

struct names { char *t; size_t n; const char *tab; size_t tn; const char *str; size_t sn; };
static int elf_syms(struct names *e, const char *f)          /* the symbol table of a .ko */
{
    memset(e, 0, sizeof *e);
    if (!is_file(f) || !(e->t = rd(f, &e->n)) || e->n < 64 || memcmp(e->t, "\177ELF\2\1", 6)) return 0;
    uint64_t sh = get_le64(e->t + 40);
    int n = (uint8_t)e->t[60] | (uint8_t)e->t[61] << 8;
    for (int i = 0; i < n && sh + (uint64_t)(i + 1) * 64 <= e->n; i++) {
        const char *s = e->t + sh + i * 64;
        if (get_le32(s + 4) != 2) continue;
        const char *st = e->t + sh + (uint64_t)get_le32(s + 40) * 64;
        if (st + 64 > e->t + e->n || get_le64(s + 24) + get_le64(s + 32) > e->n || get_le64(st + 24) + get_le64(st + 32) > e->n) return 0;
        e->tab = e->t + get_le64(s + 24);
        e->tn = get_le64(s + 32) / 24;
        e->str = e->t + get_le64(st + 24);
        e->sn = get_le64(st + 32);
        return 1;
    }
    return 0;
}
static void *p_alloc(void *c, unsigned long n) { (void)c; return kzalloc(n ? n : 1); }
static void p_free(void *c, void *p) { (void)c; kmfree(p); }
static int p_read(void *c, const char *f, char **d, unsigned long *n) { size_t l = 0; (void)c; *d = is_file(f) ? rd(f, &l) : 0; *n = l; return *d ? 0 : -1; }
static int p_write(void *c, const char *f, const char *d, unsigned long n) { (void)c; return wr(f, d, n, 0644); }
static void p_log(void *c, const char *l) { (void)c; (void)l; }

/* An add-on is one object: linux_mod.c includes linux.c and the fence.  Whether the fence in it is still DeviOS's is seen function by function, as the
 * maker of live patches compares two add-ons: a macro or a type that was changed elsewhere shows there too.  When it cannot say, the answer is no. */
static char (*chg)[80];
static int nchg;
static void chg_log(void *c, const char *l)
{
    (void)c;
    if (strncmp(l, "dvpatch: changed ", 17) || nchg >= 512) return;
    const char *n = strrchr(l, ':') > l + 17 ? strrchr(l, ':') + 1 : l + 17;
    strlcpy(chg[nchg++], n, sizeof chg[0]);
}
struct pfa { struct names *a, *b; int bad; };
static int has_name(const struct names *e, const char *n, int l)
{
    for (size_t i = 0; i < e->tn; i++) {
        uint32_t nm = get_le32(e->tab + i * 24);
        if (nm && nm < e->sn && !strncmp(e->str + nm, n, (size_t)l) && !e->str[nm + (uint32_t)l]) return 1;
    }
    return 0;
}
static int on_pfn(void *arg, const struct cdef *d)
{
    struct pfa *p = arg;
    if (d->kind != 'f') return 0;
    for (int i = 0; i < nchg; i++) if (strlen(chg[i]) == (size_t)d->nlen && !strncmp(chg[i], d->name, (size_t)d->nlen)) return p->bad = 1;
    return p->bad = has_name(p->a, d->name, d->nlen) && !has_name(p->b, d->name, d->nlen);
}
struct inc { int unit, file, bad; };
static struct inc *incs;
static int nincs;
static void inc_add(int unit, int file, int bad)
{
    struct inc *m = krealloc(incs, (size_t)(nincs + 1) * sizeof *m);
    if (m) { incs = m; incs[nincs++] = (struct inc){ unit, file, bad }; }
}
/* the build's own files are other ones: is a protecting object left out of what it was linked into? */
static void left_out(void)
{
    for (int i = 0; build_changed && i < was.nu; i++) {
        struct unit *w = &was.u[i];
        int k = ents[w->out].unit;
        if ((w->tool != T_LD && w->tool != T_AR) || k < 0) continue;
        for (int j = 0; j < w->nin; j++) {
            int o = ents[w->in[j]].ounit, there = 0;
            if (o < 0 || was.u[o].src < 0 || !own_protected_source(ents[was.u[o].src].name)) continue;
            for (int q = 0; q < now.u[k].nin && !there; q++) there = now.u[k].in[q] == w->in[j];
            if (!there) inc_add(k, was.u[o].src, 1);
        }
    }
}
static void included(int ui)
{
    struct unit *u = &now.u[ui];
    int *v = kmalloc(16384 * sizeof *v), n = 0, was_n = 0, known = -1;
    struct names a, b;
    if (!v) return;
    closure(ui, v, &n, 8192);
    closure_was(1);                                          /* one that it included before, and does not any more */
    closure(ui, v + n, &was_n, 8192);
    closure_was(0);
    for (int i = n; i < n + was_n; i++) {
        const char *x = strrchr(ents[v[i]].name, '.');
        int there = 0;
        if (!x || strcmp(x, ".c") || !own_protected_source(ents[v[i]].name)) continue;
        for (int k = 0; k < n && !there; k++) there = v[k] == v[i];
        if (!there) inc_add(ui, v[i], 1);
    }
    for (int i = 0; i < n; i++) {
        const char *x = strrchr(ents[v[i]].name, '.');
        size_t l;
        if (v[i] == u->src || !x || strcmp(x, ".c") || !own_protected_source(ents[v[i]].name)) continue;
        if (known < 0) {
            struct dvp_host h = { 0, p_alloc, p_free, p_read, p_write, chg_log };
            struct dvp_opts o;
            char f[P_MAX], g[P_MAX], t[P_MAX], why[200] = "";
            path_in(f, ORIG, ents[u->out].name);
            path_in(g, SRC, ents[u->out].name);
            path_in(t, SRC, ".kit/compare.dvlp");
            memset(&o, 0, sizeof o);
            o.old_dir = o.new_dir = "";
            o.old_elf = f;
            o.new_elf = g;
            o.mod = "x";
            o.from_rel = "a";
            o.to_rel = "b";
            o.out = t;
            o.verbose = 1;
            nchg = 0;
            if (!chg) chg = kmalloc(512 * sizeof *chg);
            int r = chg ? dvp_build(&h, &o, why, sizeof why) : DVP_ERROR;
            dv_unlink(t);
            known = (r == DVP_SAME || nchg) && nchg < 512 && elf_syms(&a, f) && elf_syms(&b, g);
            if (env_or("APPKIT_TIMES", 0)) say("note %s: %d functions are other ones, %d %s", ents[u->out].name, nchg, r, why);
        }
        const char *t = src_was(v[i], &l);
        struct pfa p = { &a, &b, !known || !t || ents[v[i]].changed };
        if (!p.bad) c_defs(ents[v[i]].name, t, l, on_pfn, &p);
        inc_add(ui, v[i], p.bad);
    }
    kmfree(v);
}

int src_build(char **only, int n)
{
    int parts = 0, news = 0, prot = protect_on(), left = 0;
    char f[P_MAX];
    for (int i = 0; i < nents; i++) if (ents[i].changed && tree_marks(i)) { say("error %s: two texts clash in it: mend the places between <<<<<<< and >>>>>>> first", ents[i].name); nerr++; }
    if (nerr) return fail("errors=%d", nerr);
    int any = 0;
    for (int i = 0; i < nents; i++) any |= ents[i].changed;
    if (!any && !last_build()) return fail("nothing is different from DeviOS's source");
    if (!any) say("note nothing is different from DeviOS's source any more: this build is DeviOS as it came");        /* the last change was taken back: that is offered like any other build */
    if (tools_ready() || plan_make()) return 1;
    ud = kzalloc((size_t)(now.nu + 1) * sizeof *ud);
    uint8_t *seen = kzalloc((size_t)now.nu + 1), *es = kmalloc((size_t)nents + 1);
    plan_affected();
    for (int i = 0; i < now.np; i++) {
        struct spart *p = &now.p[i];
        int asked = !n;
        for (int k = 0; k < n; k++) asked |= part_find(only[k]) == i;
        if (!asked) p->affected = 0;
        if (p->affected && p->kind == OWN_PROGRAM && ents[p->ent].unit < 0 && !ents[p->ent].src) p->affected = 0;
        if (!p->affected) continue;
        parts++;
        if (own_protected_part(p->path) && !prot) { p->state = -1; left++; continue; }
        if (ents[p->ent].unit >= 0) want_objects(ents[p->ent].unit, seen);
    }
    if (work()) return bad_tools || stop_asked ? 1 : fail("errors=%d ms=%d", nerr, (int)(clock_ms() - t0));
    /* which parts are other ones now */
    for (int i = 0; i < now.np; i++) {
        struct spart *p = &now.p[i];
        if (!p->affected || p->state < 0) continue;
        int u = ents[p->ent].unit;
        p->state = KB_NEW;
        if (u >= 0) { memset(seen, 0, (size_t)now.nu + 1); if (!src_differs(u, seen)) p->state = KB_SAME; else want(u, 1); }
        if (p->kind == OWN_ADDON && abi_new) { p->state = KB_NEW; if (u >= 0) want(u, 1); }
        if (p->kind == OWN_CORE && p->state == KB_NEW) { int a = ent_find("anim.bin"); if (a >= 0 && ents[a].unit >= 0) want(ents[a].unit, 1); }
    }
    /* A header that both the core and an add-on read, and both are other ones now: they fit each other and not the core that runs.  The ABI's
     * hash does not see every type (kabi_canon.c), so its number has to say it, or an add-on would go live into a core with other structs */
    if (!abi_new) {
        int core = -1;
        for (int i = 0; i < now.np; i++) if (now.p[i].kind == OWN_CORE && now.p[i].affected && now.p[i].state == KB_NEW) core = i;
        for (int h = 0; h < nents && core >= 0; h++) {
            const char *x = strrchr(ents[h].name, '.');
            int c = 0, a = 0;
            if (!ents[h].changed || !x || strcmp(x, ".h")) continue;
            for (int k = 0; k < now.nu; k++) {
                struct unit *u = &now.u[k];
                int in = 0;
                if (u->tool != T_CC || u->st != S_DONE || u->res == 1) continue;
                for (int j = 0; j < ud[k].nch; j++) in |= ud[k].ch[j] == h;
                if (!in) continue;
                int part = 0;
                for (int i = 0; i < now.np && !part; i++) part = now.p[i].kind == OWN_ADDON && now.p[i].ent == u->out;
                if (part) a = 1;
                else { memset(es, 0, (size_t)nents + 1); c |= in_part(now.p[core].ent, u->out, es); }
            }
            if (!c || !a) continue;
            say("error %s: the kernel's core and its add-ons both use what changed in this header, so they only fit each other. Make the change without it if you can "
                "(a new field at the end of a struct the core does not use is fine; a struct only programs use belongs in their own header). "
                "Raising KABI_EPOCH in kernel/kexports.c by one would put the core and every add-on in together with a restart, but add-ons that are not built "
                "from this source (the NVIDIA card's driver) would not start with that core: such a change is refused on a computer that has them", ents[h].name);
            nerr++;
        }
        if (nerr) return fail("errors=%d", nerr);
    }
    if (work()) return bad_tools || stop_asked ? 1 : fail("errors=%d ms=%d", nerr, (int)(clock_ms() - t0));
    /* the record: apps/keeper/kit_os.h, `built` */
    int no = last_build() + 1;
    char dir[P_MAX], *t;
    path_in(f, SRC, ".kit/base");
    t = is_file(f) ? rd(f, 0) : 0;
    if (t && strchr(t, '\n')) *strchr(t, '\n') = 0;
    rec_add("base %s %s", t && *t ? t : "-", now.kabi);
    kmfree(t);
    path_in(f, SRC, ".changes/order");
    t = is_file(f) ? rd(f, 0) : 0;
    for (char *s = t, *z; s && *s; s = z) { if ((z = strchr(s, '\n'))) *z++ = 0; rec_add("with %s", s); }
    kmfree(t);
    for (int i = 0; i < nents; i++) if (ents[i].changed) rec_add("source %s", ents[i].name);
    /* the protecting sources in what is new, and what writes the drive */
    ksnprintf(dir, sizeof dir, "%s/.builds/%d", SRC, no);
    rm_tree(dir);
    vfs_mkdir_p(dir, 0755);
    int fno = 0, refused = 0;
    char *pr = kzalloc((size_t)now.nu + 1);
    for (int k = 0; k < now.nu; k++) if (now.u[k].tool == T_CC && now.u[k].st == S_DONE && now.u[k].res != 1 && now.u[k].orig >= 0) included(k);
    left_out();
    for (int i = 0; i < now.np; i++) {
        struct spart *p = &now.p[i];
        if (!p->affected) continue;
        if (p->state == -1) { say("part %s same it is one of the parts that protect this computer and stays as DeviOS made it", p->path); continue; }
        if (p->state == KB_SAME) { say("part %s same", p->path); continue; }
        p->flags &= OWN_F_WINDOW;
        if (abi_new && (p->kind == OWN_ADDON || p->kind == OWN_CORE)) p->flags |= OWN_F_ABI | OWN_F_RESTART;
        if (own_protected_part(p->path)) p->flags |= OWN_F_PROTECTS;
        if (p->kind == OWN_CORE || p->kind == OWN_BOOT) p->flags |= OWN_F_RESTART;
        for (int k = 0; k < now.nu; k++) {
            struct unit *u = &now.u[k];
            if (u->src < 0 || u->st != S_DONE) continue;
            int a = own_protected_source(ents[u->src].name), b = own_disk_source(ents[u->src].name) && (p->kind == OWN_CORE || p->kind == OWN_ADDON);
            if (!a && !b) continue;
            memset(es, 0, (size_t)nents + 1);
            if (!in_part(p->ent, u->out, es)) continue;
            if (a) pr[k] = 1;
            if (a && u->res != 1) {
                p->flags |= OWN_F_PROTECTS;
                if (!prot) { say("error %s: %s belongs to the parts that protect this computer, and with this change it becomes another one. That needs the owner's switch in Settings", p->path, ents[u->src].name); refused++; }
            }
            if (b && u->res != 1) p->flags |= OWN_F_DISK;
        }
        for (int k = 0; k < nincs; k++) {
            memset(es, 0, (size_t)nents + 1);
            if (!incs[k].bad || !in_part(p->ent, now.u[incs[k].unit].out, es)) continue;
            p->flags |= OWN_F_PROTECTS;
            if (!prot) { say("error %s: %s belongs to the parts that protect this computer, and with this change it becomes another one. That needs the owner's switch in Settings", p->path, ents[incs[k].file].name); refused++; }
        }
        size_t len;
        char a[P_MAX];
        path_in(a, SRC, ents[p->ent].name);
        const char *b = strrchr(p->path, '/');
        ksnprintf(f, sizeof f, "%s/%d-%s", dir, ++fno, b ? b + 1 : p->path);
        char *d = is_file(a) ? rd(a, &len) : 0;
        int e = d ? wr(f, d, len, 0755) : -ENOENT;
        kmfree(d);
        if (e) return fail("the build could not be kept: %s", kstrerror(e));
        rec_add("file %d %d %s %s", p->kind, p->flags, p->path, f);
        rec_add("words %s %s", p->path, p->words);
        say("part %s new flags=%d %s", p->path, p->flags, p->words);
        news++;
    }
    for (int k = 0; k < nincs; k++) rec_add("object %s %s", ents[incs[k].file].name, incs[k].bad ? "new" : "same");
    for (int k = 0; k < now.nu; k++) if (pr[k]) rec_add("object %s %s", ents[now.u[k].src].name, now.u[k].res == 1 ? "same" : "new");
    if (refused) { rm_tree(dir); return fail("errors=%d protected", refused); }
    ksnprintf(f, sizeof f, ".builds/%d/record", no);
    char h[60];
    ksnprintf(h, sizeof h, "%d %llx\n", no, (unsigned long long)state_hash());
    if (src_put(SRC, f, rec, nrec) || src_put(SRC, ".kit/build", h, strlen(h))) return fail("the build could not be kept");
    ksnprintf(f, sizeof f, "%s/.builds/%d", SRC, no - 3);
    if (no > 3) rm_tree(f);
    if (left == parts && parts) say("note only parts that protect this computer hang on it: nothing was built");
    if (!parts && any) say("note nothing of DeviOS is built from what was changed");
    say("result ok build=%d parts=%d new=%d ms=%d", no, parts, news, (int)(clock_ms() - t0));
    return 0;
}

int src_built(void)
{
    char f[P_MAX], *t, *e, l[60];
    path_in(f, SRC, ".kit/build");
    t = is_file(f) ? rd(f, 0) : 0;
    if (!t) return fail("nothing was built yet");
    int no = (int)kstrtol(t, &e, 10);
    ksnprintf(l, sizeof l, " %llx\n", (unsigned long long)state_hash());
    int same = !strcmp(e, l);
    kmfree(t);
    if (!same) return fail("the source was changed after the last build: build it first");
    ksnprintf(f, sizeof f, "%s/.builds/%d/record", SRC, no);
    size_t n = 0;
    if (!(t = is_file(f) ? rd(f, &n) : 0)) return fail("build %d is not there any more: build it again", no);
    for (char *s = t, *z; s && *s; s = z) { if ((z = strchr(s, '\n'))) *z++ = 0; say("%s", s); }
    say("result ok build=%d", no);
    return 0;
}

/* from the source as DeviOS has it: the same bytes as what is installed? */
int src_verify(char **only, int n)
{
    int bad = 0, k = 0;
    if (tools_ready()) return 1;
    for (int i = 0; i < nents; i++) { ents[i].changed = 0; if (!ents[i].src && ents[i].was) return fail("a file of DeviOS's is missing: %s", ents[i].name); }
    if (plan_make()) return 1;
    ud = kzalloc((size_t)(now.nu + 1) * sizeof *ud);
    int *v = kzalloc((size_t)(now.np + 1) * sizeof *v);
    for (int i = 0; i < now.np; i++) {
        int asked = !n;
        for (int j = 0; j < n; j++) asked |= part_find(only[j]) == i;
        if (!asked || ents[now.p[i].ent].unit < 0) continue;
        v[k++] = i;
        want(ents[now.p[i].ent].unit, 1);
        if (now.p[i].kind == OWN_CORE) want(ents[ent_find("anim.bin")].unit, 1);
    }
    if (!k) return fail("there is no such part");
    if (work()) return bad_tools || stop_asked ? 1 : fail("errors=%d", nerr);
    for (int i = 0; i < k; i++) {
        struct spart *p = &now.p[v[i]];
        char a[P_MAX];
        path_in(a, SRC, ents[p->ent].name);
        const char *in = p->kind == OWN_CORE ? "/boot/kernel.bin" : p->kind == OWN_BOOT ? !strcmp(p->path, "boot.bin") ? "/boot/mbr.bin" : "/boot/stage2-disk.bin" : p->path;
        struct vfs_stat st;
        if (vfs_stat(root(in), &st)) { say("part %s built, it is not installed here", p->path); continue; }
        int s = same_files(a, root(in));
        bad += !s;
        say("part %s %s", p->path, s ? "same" : "NOT the same bytes");
    }
    if (bad) return fail("%d of %d are not the same bytes", bad, k);
    say("result ok same=%d ms=%d", k, (int)(clock_ms() - t0));
    return 0;
}

/* ------------------------------------------------------------ trying what has no window */
static const char *undef(const struct names *e, size_t i)
{
    const char *s = e->tab + i * 24;
    uint32_t nm = get_le32(s);
    return (s[6] | s[7]) || !nm || nm >= e->sn ? 0 : e->str + nm;
}

static int try_addon(struct spart *p)
{
    struct names a, b;
    char f[P_MAX], o[P_MAX];
    int bad = 0;
    path_in(f, SRC, ents[p->ent].name);
    if (!elf_syms(&a, f)) { say("try %s no it cannot be read as an add-on", p->path); return 1; }
    ksnprintf(o, sizeof o, "%s", root(p->path));
    if (abi_new || !elf_syms(&b, o)) memset(&b, 0, sizeof b);
    char *ex[8];
    int nx = 0;
    for (int i = 0; i < nents && nx < 8; i++) if (ents[i].src && strstr(ents[i].name, "kexports") && strstr(ents[i].name, ".c")) ex[nx++] = src_text(i, 0);
    for (size_t i = 0; i < a.tn && bad < 5; i++) {
        const char *s = undef(&a, i);
        int ok = !s;
        for (size_t k = 0; k < b.tn && !ok; k++) { const char *q = undef(&b, k); ok = q && !strcmp(q, s); }
        size_t l = s ? strlen(s) : 0;
        for (int k = 0; k < nx && !ok; k++) for (const char *q = ex[k]; q && !ok && (q = strstr(q, s)); q++) ok = c_word(q, ex[k], s, l);
        if (!ok) {                                           /* another add-on may give it: EXPORT(name) at its margin */
            char m[200];
            ksnprintf(m, sizeof m, "(%s)", s);
            for (int k = 0; k < nents && !ok; k++) {
                if (!ents[k].src || strncmp(ents[k].name, "kernel/", 7) || !strstr(ents[k].name, ".c")) continue;
                char *t = src_text(k, 0), *q = t ? strstr(t, m) : 0;
                ok = q && q - t > 6 && !strncmp(q - 6, "EXPORT", 6);
                kmfree(t);
            }
        }
        if (!ok) { say("try %s no it uses %s, which the core gives to no add-on: use something else, or add it to kernel/kexports.c", p->path, s); bad++; }
    }
    if (!bad) say("try %s ok its names and its ABI fit the core%s", p->path, abi_new ? " that is built with it" : "");
    return bad != 0;
}

static int patch_make(const char *from, const char *to, const char *out, char *why, size_t cap)
{
    struct dvp_host h = { 0, p_alloc, p_free, p_read, p_write, p_log };
    struct dvp_opts o;
    char a[P_MAX], b[P_MAX], ae[P_MAX], be[P_MAX];
    int k = 0;
    while (k < now.npatch && !strncmp(now.patch[k], "--", 2)) k += strcmp(now.patch[k], "--kabi") ? 1 : 2;
    if (now.npatch - k < 5) { strlcpy(why, "the build file has no live patch of the core", cap); return DVP_ERROR; }
    memset(&o, 0, sizeof o);
    path_in(a, from, "kernel");
    path_in(b, to, "kernel");
    path_in(ae, from, "kernel/kernel.elf");
    path_in(be, to, "kernel/kernel.elf");
    o.old_dir = a;
    o.new_dir = b;
    o.old_elf = ae;
    o.new_elf = be;
    o.objs = now.patch + k + 4;
    o.nobjs = now.npatch - k - 4;
    o.from_rel = from == ORIG ? "devios" : "own";
    o.to_rel = from == ORIG ? "own" : "devios";
    o.kabi = now.kabi;
    o.out = out;
    dv_unlink(out);
    why[0] = 0;
    return dvp_build(&h, &o, why, cap);
}

/* Does DeviOS's core as compiled here (ORIG) run on this computer?  A live patch names the functions and the bytes of the core that RUNS: not
 * /boot/kernel.bin, where a new core may wait for its restart. `verify core` same as
 * r412's kernel.bin, and the patch the kit made named core 44f48f20b21a3c2a, the id /proc/modset gave).  The running core: /proc/modset's
 * "core ID" (as it was loaded), /proc/livepatch's "core: running EFF (base B patches N)" and a line "  FROM -> TO: ..." for each patch.
 * 1: it runs; 0: why not, in why */
static int word_after(const char *t, const char *key, char *o, size_t cap)
{
    const char *s = t ? strstr(t, key) : 0;
    size_t k = 0;
    if (!s) return 0;
    for (s += strlen(key); *s > ' ' && *s != ')' && k + 1 < cap; s++) o[k++] = *s;
    o[k] = 0;
    return k > 0;
}
static int core_runs(const char *elf, const char *bin, char *why, size_t cap)
{
    struct dvp_host h = { 0, p_alloc, p_free, p_read, p_write, p_log };
    char mine[40] = "", run[40] = "", eff[40] = "", rel[40] = "", n[12] = "";
    char *m = rd(root("/proc/modset"), 0), *l = rd(root("/proc/livepatch"), 0), *r = rd(root("/etc/devios-release"), 0);
    int npatch = -1, nown = 0, ok = 0, waits = same_files(bin, root("/boot/kernel.bin"));
    if (m && !strncmp(m, "core ", 5)) word_after(m, "core ", run, sizeof run);
    if (word_after(l, "core: running ", eff, sizeof eff) && word_after(l, " patches ", n, sizeof n)) npatch = (int)kstrtol(n, 0, 10);
    for (const char *s = l; s && (s = strstr(s, "\n  ")); s += 3) {               /* a core's patch: "  FROM -> TO:"; an add-on's has its name first */
        const char *a = strstr(s + 3, " -> "), *e = strchr(s + 3, '\n');
        if (a && (!e || a < e) && !memchr(s + 3, ' ', (size_t)(a - s - 3)) && !strncmp(a + 4, "own", 3)) nown++;
    }
    word_after(r, "\ncore=", rel, sizeof rel);
    if (dvp_core_id(&h, elf, mine, why, cap)) ok = -1;
    else if (!run[0] || npatch < 0) {                        /* an older kernel that says neither: what is installed is what runs, as before */
        ok = waits;
        if (!ok) strlcpy(why, "the core that runs here is not the one DeviOS's source makes (it was compiled with other tools, or another release runs)", cap);
    } else if (nown) ksnprintf(why, cap, "the core runs with a live patch of an own change (%s): another one goes in with the next start", eff);
    else if (!npatch) {
        ok = !strcmp(mine, run);
        if (!ok && waits) ksnprintf(why, cap, "a new core of DeviOS waits here for its restart (the one that runs is core %s): the change goes in with that restart", run);
        else if (!ok) ksnprintf(why, cap, "the core that runs (core %s, %s) is not the one DeviOS's source makes here (core %s): another release, or compiled with other tools", run, eff, mine);
    } else {                                                  /* patched by updates: the patches brought it to the release whose core is installed */
        ok = rel[0] && !strcmp(eff, rel) && waits;
        if (!ok) ksnprintf(why, cap, "the core runs patched to %s, and DeviOS's source here makes the core of %s: the change goes in with the next start", eff, rel[0] ? rel : "another release");
    }
    kmfree(m);
    kmfree(l);
    kmfree(r);
    return ok == 1;
}

static int try_core(struct spart *p)
{
    char a[P_MAX], b[P_MAX], why[300], f[P_MAX], *t;
    int no = last_build();
    size_t n;
    if (abi_new) { say("try core restart the ABI is another one, so all add-ons go in with it"); return 0; }
    /* DeviOS's own core, as far as it is not there */
    if (gen(ORIG, 1)) return 1;
    for (int i = 0; i < now.nu; i++) {
        struct unit *u = &now.u[i];
        if (strncmp(ents[u->out].name, "kernel/", 7) && strcmp(ents[u->out].name, "anim.bin")) continue;
        if (u->res != 1 || !strcmp(u->step, "kernel-link") || u->tool == T_GEN) continue;
        path_in(a, SRC, ents[u->out].name);
        path_in(b, ORIG, ents[u->out].name);
        if (is_file(b) || !is_file(a) || !(t = rd(a, &n))) continue;
        src_put(ORIG, ents[u->out].name, t, n);
        kmfree(t);
    }
    for (int i = 0; i < nents; i++) if (!strncmp(ents[i].name, "kernel/", 7) && (strstr(ents[i].name, ".ld") || strstr(ents[i].name, ".asm"))) orig_file(i);
    int e = ent_find("kernel/bootmods.o");
    if (e >= 0 && ents[e].unit >= 0) {
        struct work w;
        path_in(b, ORIG, "kernel/bootmods.o");
        if (!is_file(b)) {
            struct unit *u = &now.u[ents[e].unit];
            int st = 0;
            if (run_one(ORIG, u, &w)) return 1;
            for (char x[512]; dv_read(w.c.fd, x, sizeof x) > 0; ) { }
            dv_close(w.c.fd);
            dv_close(w.c.rep);
            child_wait(w.c.pid, 0, &st);
            settle(ORIG, u, !st);
        }
    }
    if (core_link(ORIG, 1)) return 1;
    path_in(a, ORIG, "kernel/kernel.bin");
    path_in(b, ORIG, "kernel/kernel.elf");
    if (!core_runs(b, a, why, sizeof why)) {                 /* a live patch names functions and bytes of the core that runs */
        say("try %s restart %s", p->path, why);
        return 0;
    }
    ksnprintf(f, sizeof f, "%s/.builds/%d/to.dvlp", SRC, no);
    int r = patch_make(ORIG, SRC, f, why, sizeof why);
    if (r == DVP_SAME) { say("try %s ok it is DeviOS's core", p->path); return 0; }
    if (r != DVP_OK) { say("try %s restart %s", p->path, why); return 0; }
    char start[300];
    strlcpy(start, why, sizeof start);
    ksnprintf(b, sizeof b, "%s/.builds/%d/back.dvlp", SRC, no);
    if (patch_make(SRC, ORIG, b, why, sizeof why) != DVP_OK) { dv_unlink(f); say("try %s restart there is no way back without one: %s", p->path, why); return 0; }
    ksnprintf(a, sizeof a, ".builds/%d/record", no);
    path_in(b, SRC, a);
    if ((t = is_file(b) ? rd(b, &n) : 0) && !strstr(t, "\npatch to ")) {
        size_t l = n + 2 * P_MAX;
        char *m = kmalloc(l);
        if (m) { memcpy(m, t, n); n += (size_t)ksnprintf(m + n, l - n, "patch to %s\npatch back %s/.builds/%d/back.dvlp\n", f, SRC, no); src_put(SRC, a, m, n); }
    }
    say("try %s live%s%s", p->path, start[0] ? " it goes in without a restart, but this only runs at the start, so it shows after the next one: " : " it goes in without a restart", start);
    return 0;
}

int src_try(const char *path)
{
    if (tools_ready() || plan_make()) return 1;
    int i = part_find(path);
    if (i < 0) return fail("there is no part %s", path);
    struct spart *p = &now.p[i];
    char h[60], f[P_MAX];
    ud = kzalloc((size_t)(now.nu + 1) * sizeof *ud);
    path_in(f, SRC, ".kit/build");
    char *t = is_file(f) ? rd(f, 0) : 0, *e = t;
    ksnprintf(h, sizeof h, " %llx\n", (unsigned long long)state_hash());
    if (t) kstrtol(t, &e, 10);
    if (!t || strcmp(e, h)) return fail("the source was changed after the last build: build it first");
    if (ents[p->ent].unit < 0) return fail("%s is not built", path);
    want(ents[p->ent].unit, 1);
    if (p->kind == OWN_CORE) { int a = ent_find("anim.bin"); if (a >= 0 && ents[a].unit >= 0) want(ents[a].unit, 1); }
    if (work()) return bad_tools || stop_asked ? 1 : fail("errors=%d", nerr);
    int r = 0;
    if (p->kind == OWN_CORE) r = try_core(p);
    else if (p->kind == OWN_ADDON) r = try_addon(p);
    else say("try %s ok it is a program: look at it", p->path);
    if (r) return stop_asked || bad_tools ? 1 : fail("it does not fit");
    say("result ok ms=%d", (int)(clock_ms() - t0));
    return 0;
}

/* ------------------------------------------------------------ a program with a window, off screen: the same objects, with the kit's window that plays
 * the steps (kit/app_ui.c) in place of the toolkit's.  Behind the fence, in an empty home, with no compositor: nothing real happens */
/* What the taskbar's clock says is made in the add-on desktop (tray_now): the end of that function, from its struct clock_tm on, goes into the look too, so
 * that a change of it is seen.  1: it is in .kit/look/clock.h */
struct cpa { const char *t, *tail; size_t tn; char *o; size_t n, cap; };
static int on_helper(void *arg, const struct cdef *d)        /* a small function of the same file that those lines call */
{
    struct cpa *c = arg;
    const char *z = d->sig;
    if (d->kind != 'f' || d->end - d->line > 12 || d->nlen < 2) return 0;
    for (int l = d->line; l <= d->end && z; l++) z = strchr(z, '\n') ? strchr(z, '\n') + 1 : 0;
    char name[80];
    ksnprintf(name, sizeof name, "%.*s", KMIN(d->nlen, 79), d->name);
    for (const char *p = c->tail; z && (p = strstr(p, name)); p++) {
        if (!c_word(p, c->tail, name, strlen(name)) || c->n + (size_t)(z - d->sig) + 1 > c->cap) continue;
        memcpy(c->o + c->n, d->sig, (size_t)(z - d->sig));
        c->n += (size_t)(z - d->sig);
        break;
    }
    return 0;
}
static int clock_part(void)
{
    int e = -1;
    size_t n = 0;
    for (int i = 0; i < nents; i++) if (ents[i].src && strlen(ents[i].name) > 11 && !strcmp(ents[i].name + strlen(ents[i].name) - 11, "/devshell.c")) e = i;
    char *t = e >= 0 ? src_text(e, &n) : 0, *f = t ? strstr(t, "\nstatic void tray_now(") : 0, *a = f ? strstr(f, "struct clock_tm tm;") : 0, *z = f ? strstr(f, "\n}") : 0;
    int r = 0;
    if (a && z && a < z) {
        size_t tl = (size_t)(z + 1 - a);
        char *tail = kmalloc(tl + 1);
        struct cpa c = { t, tail, tl, kmalloc(16384), 0, 16384 };
        if (tail && c.o) {
            memcpy(tail, a, tl);
            tail[tl] = 0;
            c_defs(ents[e].name, t, n, on_helper, &c);
            r = !src_put(SRC, ".kit/look/clock.h", tail, tl) && !src_put(SRC, ".kit/look/clock_fn.h", c.o, c.n);
        }
        kmfree(tail);
        kmfree(c.o);
    }
    kmfree(t);
    return r;
}

static int run_tool(int ac, char **av, const char *a0, int loud);
static int run_quiet(int ac, char **av, const char *a0) { return run_tool(ac, av, a0, 0); }
static int run_said(int ac, char **av, const char *a0) { return run_tool(ac, av, a0, 1); }
static int run_tool(int ac, char **av, const char *a0, int loud)     /* one tool, waited for; 1: it did not work, and loud: said why */
{
    struct child c;
    size_t m = 0;
    int st = 0;
    char *out = kzalloc(16385);
    if (!out || start(&c, SRC, "", ac, av, a0)) return 1;
    for (long r; (r = dv_read(c.fd, out + m, 16384 - m)) > 0 || r == -EINTR; ) if (r > 0 && (m += (size_t)r) >= 16384) m = 8192;
    dv_close(c.fd);
    child_wait(c.pid, 0, &st);
    if (st && m < 15000) { long r = dv_read(c.rep, out + m, 400); if (r > 0) m += (size_t)r; }        /* what the fence refused: the reason then */
    dv_close(c.rep);
    out[m] = 0;
    if (st && loud) fail("it could not be put together for a look: %.600s", out);
    kmfree(out);
    return st != 0;
}

int src_look(const char *path, char *const *steps, int n)
{
    quiet = 1;
    if (tools_ready() || plan_make()) return 1;
    int i = part_find(path), win = 0, k = 0;
    if (i < 0) return fail("there is no part %s", path);
    struct spart *p = &now.p[i];
    int ui = ents[p->ent].unit, li = ent_find("build/appkit/libapp.a");
    struct unit *u = ui >= 0 ? &now.u[ui] : 0;
    if (!u || u->tool != T_LD || p->kind != OWN_PROGRAM) return fail("%s is no program with a window: `try` it", path);
    for (int j = 0; j < u->nin; j++) win |= strstr(ents[u->in[j]].name, "/ui_backend_wl.o") != 0;
    int sh = -1;                                             /* the taskbar and the desktop: kit/app_shell.c answers it in place of the kernel */
    if (!win && !strcmp(strrchr(p->path, '/') ? strrchr(p->path, '/') + 1 : p->path, "dv-shell") && ent_find("apps/appkit/kit/app_shell.c") >= 0)
        for (int j = 0; j < u->nin; j++) if (strstr(ents[u->in[j]].name, "/dvsys_linux.o") && ents[u->in[j]].unit >= 0) sh = ents[u->in[j]].unit;
    if (!win && sh < 0) return fail("%s draws without the toolkit's window, so it cannot be looked at off screen: read what you changed once more, and build", path);
    ud = kzalloc((size_t)(now.nu + 1) * sizeof *ud);
    for (int j = 0; j < u->nin; j++) if (ents[u->in[j]].unit >= 0) want(ents[u->in[j]].unit, 1);
    int own = li >= 0 && ents[li].unit >= 0 && unit_affected(ents[li].unit);
    if (own) want(ents[li].unit, 1);
    if (work()) return bad_tools || stop_asked ? 1 : fail("errors=%d", nerr);
    char dir[P_MAX], prog[P_MAX], f[P_MAX], lib[P_MAX], **av = kzalloc((size_t)(u->ac + 5) * sizeof *av);
    ksnprintf(dir, sizeof dir, "%s/.kit/look/.builds/1", SRC);
    vfs_mkdir_p(dir, 0755);
    const char *base = strrchr(p->path, '/') ? strrchr(p->path, '/') + 1 : p->path;
    ksnprintf(prog, sizeof prog, "%s/%s", dir, base);        /* some go by the name they are started with */
    if (own) path_in(lib, SRC, ents[li].name); else strlcpy(lib, kit("libapp.a"), sizeof lib);
    if (!own) {                                              /* the fence lets it read /usr; the tests have the kit elsewhere */
        size_t m;
        char *t = rd(lib, &m);
        if (!t) return fail("%s is missing: install the package \"appkit\" again", lib);
        path_in(f, SRC, ".kit/look/libapp.a");
        int e = wr(f, t, m, 0644);
        kmfree(t);
        if (e) return fail("%s cannot be written", f);
        strlcpy(lib, f, sizeof lib);
    }
    char def[SRC_NAME + 40];
    int clk = 0;
    if (sh >= 0) {
        struct unit *d = &now.u[sh];
        char **cv = kzalloc((size_t)(d->ac + 5) * sizeof *cv);
        int m = 0, ck = clock_part();
        for (int j = 0; j < d->ac; j++) {
            if (!strcmp(d->av[j], "-c")) { cv[m++] = def; cv[m++] = "-I."; clk = m; cv[m++] = ck ? (char *)"-DCLOCK_PART" : (char *)"-DCLOCK_OWN"; }
            cv[m++] = !strcmp(d->av[j], ents[d->src].name) ? (char *)"apps/appkit/kit/app_shell.c" : j && !strcmp(d->av[j - 1], "-o") ? (char *)".kit/look/app_shell.o" : d->av[j];
        }
        ksnprintf(def, sizeof def, "-DDVSYS_LINUX=\"%s\"", ents[d->src].name);
        int r = run_quiet(m, cv, tool_path("cc"));
        if (r && ck) { cv[clk] = (char *)"-DCLOCK_OWN"; say("note the clock's text is not devshell.c's here"); r = run_quiet(m, cv, tool_path("cc")); }
        if (r && run_said(m, cv, tool_path("cc"))) return 1;
        kmfree(cv);
    }
    for (int j = 0; j < u->ac; j++) {
        if (strstr(u->av[j], "/ui_backend_wl.o") || strstr(u->av[j], "/ui_gfx.o") || (sh >= 0 && strstr(u->av[j], "/dvsys_linux.o"))) continue;
        if (!strcmp(u->av[j], "-o")) { j++; continue; }
        av[k++] = u->av[j];
    }
    if (sh >= 0) av[k++] = (char *)".kit/look/app_shell.o";
    av[k++] = lib;
    av[k++] = "-o";
    av[k++] = prog;
    if (run_said(k, av, tool_path("ld"))) return 1;
    dv_syscall(90, (long)prog, 0755, 0, 0, 0, 0);
    struct project *q = kzalloc(sizeof *q);
    ksnprintf(q->dir, sizeof q->dir, "%s/.kit/look", SRC);
    strlcpy(q->id, base, sizeof q->id);
    strlcpy(q->name, path, sizeof q->name);
    q->last = 1;
    look_as = !strncmp(q->id, "dv-", 3) ? q->id + 3 : q->id;      /* apps.c goes by it */
    return cmd_look(q, steps, n, 0);
}
