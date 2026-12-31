/* appkit.c -- /usr/bin/appkit, the commands and the projects (appkit.h; docs/appkit.md) */
#include "appkit.h"
#include "src.h"

static const char usage[] =
    "usage: appkit COMMAND PROJECT...   (PROJECT: a name in " PROJECTS ", or a folder in /home or /tmp)\n"
    "  new PROJECT [--name NAME] [--example NAME] [--python]   a new project folder (examples: /usr/lib/appkit/examples)\n"
    "  build PROJECT                      compile and link; a build that works is kept\n"
    "  run PROJECT [--build N] [--ms N] [--net]   start it, pass on what it prints, say how it ended\n"
    "  look PROJECT [--step STEP]...      start it out of sight, do the steps, say and show what is in its window\n"
    "       STEP: wait MS, click LABEL, click X Y, doubleclick ..., drag X Y X2 Y2, type TEXT, key NAME [MS], shot, size W H,\n"
    "       restart (close it and start it again), file NAME [TEXT] (a file of the app's own)\n"
    "  open my-NAME                       what the Start menu does: start an app that was added\n"
    "  builds PROJECT                     the kept builds\n"
    "  back PROJECT [N]                   the sources and the program of the build before (or of build N)\n"
    "  add PROJECT                        into the Start menu\n"
    "  remove NAME [--data]               out of the Start menu (--data: its saved files too)\n"
    "  made                               the apps added here\n"
    "  icon PROJECT                       its icon (icon.png, icon.txt or the letters) as .builds/icon.png, 128 pixels\n"
    "  icon --from DIR --out FILE [--size N]   the same for any folder of an app's sources (for a build)\n"
    "  icon --text FILE.txt --out FILE [--size N]   a picture written as text (icon.txt's words) as a PNG: the build's apps/icons/*.txt\n"
    "  test PROJECT [N]                   the tests in its tests.txt (or test N alone) against the newest build; a build runs them too\n"
    "  projects                           the projects\n"
    "  devios WORD...                     DeviOS's own source as a project: appkit devios help\n"
    "  guide                              the text for the model: guide and examples\n"
    "  lookup WORD                        what the kit has with that word in its name\n";

int id_ok(const char *id)
{
    size_t n = strlen(id);
    if (!n || n > 24 || !k_islower(id[0]) || !strcmp(id, "src")) return 0;     /* .builds/N/src holds the sources */
    for (const char *s = id; *s; s++) if (!k_islower(*s) && !k_isdigit(*s) && *s != '-') return 0;
    return 1;
}

static int under(const char *path, const char *dir) { size_t n = strlen(dir); return !strncmp(path, dir, n) && path[n] == '/' && path[n + 1]; }

static int allowed(const char *path) { return !strcmp(path, "/home") || !strcmp(path, "/tmp") || under(path, "/home") || under(path, "/tmp"); }

static int resolve(const char *arg, char *out, int must)
{
    char a[P_MAX], *s;
    if (strlen(arg) > 300) return fail("the project's path is too long");
    if (arg[0] == '/') strlcpy(a, arg, sizeof a);
    else if (strchr(arg, '/')) return fail("%s: give a project's name or its whole path", arg);
    else ksnprintf(a, sizeof a, "%s/%s", env_or("APPKIT_PROJECTS", PROJECTS), arg);
    size_t n = strlen(a);
    while (n > 1 && a[n - 1] == '/') a[--n] = 0;
    s = strrchr(a, '/');
    if (!s || !id_ok(s + 1)) return fail("\"%s\" is not a project name: small letters, digits and -, a letter first, 24 at most, not \"src\"", s ? s + 1 : a);
    if (must) {
        if (real_dir(a, out, P_MAX) || !is_dir(out)) return fail("there is no project folder %s", a);
    } else {                                             /* the folder above it must be real */
        char up[P_MAX], *q;
        *s = 0;
        if (!a[0] || strstr(a, "/..")) return fail("%s: projects lie in /home or /tmp", arg);
        strlcpy(out, a, P_MAX);                          /* nothing is made outside: the part that is there says where it lies */
        while (real_dir(out, up, sizeof up) && (q = strrchr(out, '/')) && q > out) *q = 0;
        if (real_dir(out, up, sizeof up) || !allowed(up)) return fail("%s: projects lie in /home or /tmp", arg);
        vfs_mkdir_p(a, 0755);
        if (real_dir(a, up, sizeof up)) return fail("there is no folder %s", a);
        ksnprintf(out, P_MAX, "%s/%s", up, s + 1);
    }
    s = strrchr(out, '/');
    if (!id_ok(s + 1) || (!under(out, "/home") && !under(out, "/tmp"))) return fail("%s: projects lie in /home or /tmp", out);
    return 0;
}

static void clean(char *s)                               /* what goes into a .desktop file: one line, no quotes */
{
    char *o = s;
    for (; *s; s++) if ((unsigned char)*s >= 32 && *s != '"' && *s != '\\' && *s != '#' && *s != '%') *o++ = *s;
    while (o > s && o[-1] == ' ') o--;
    *o = 0;
}

static int proj_load(struct project *p)
{
    char f[P_MAX];
    ksnprintf(f, sizeof f, "%s/app.conf", p->dir);
    strlcpy(p->id, strrchr(p->dir, '/') + 1, sizeof p->id);
    char *t = is_file(f) ? rd(f, 0) : 0;
    for (char *s = t; s && *s; ) {
        char *q = strchr(s, '\n'), *v;
        if (q) *q = 0;
        if (*s != '#' && (v = strchr(s, '='))) {
            char *k = s, *e = v++;
            while (e > k && k_isspace(e[-1])) e--;
            *e = 0;
            while (k_isspace(*v)) v++;
            size_t l = strlen(v);
            while (l && k_isspace(v[l - 1])) v[--l] = 0;
            if (!strcmp(k, "name")) strlcpy(p->name, v, sizeof p->name);
            else if (!strcmp(k, "comment")) strlcpy(p->comment, v, sizeof p->comment);
            else if (!strcmp(k, "icon")) strlcpy(p->icon, v, sizeof p->icon);
            else if (!strcmp(k, "color")) strlcpy(p->color, v, sizeof p->color);
            else if (!strcmp(k, "category")) strlcpy(p->category, v, sizeof p->category);
        }
        s = q ? q + 1 : 0;
    }
    kmfree(t);
    clean(p->name); clean(p->comment); clean(p->category);
    if (!p->name[0]) { strlcpy(p->name, p->id, sizeof p->name); p->name[0] = (char)k_toupper(p->name[0]); }
    static const char *const cats[] = { "Accessories", "System", "Internet", "Development", "Settings", "Multimedia", 0 };
    int c = 0;
    while (cats[c] && strcmp(cats[c], p->category)) c++;
    if (!cats[c]) strlcpy(p->category, cats[0], sizeof p->category);
    ksnprintf(f, sizeof f, "%s/main.py", p->dir);
    p->python = is_file(f);
    ksnprintf(f, sizeof f, "%s/.builds/last", p->dir);
    t = is_file(f) ? rd(f, 0) : 0;
    p->last = t ? (int)kstrtol(t, 0, 10) : 0;
    kmfree(t);
    return 0;
}

void proj_conf(struct project *p, const char *dir)
{
    memset(p, 0, sizeof *p);
    strlcpy(p->dir, dir, sizeof p->dir);
    proj_load(p);
}

int proj_open(struct project *p, const char *dir)
{
    char f[P_MAX];
    struct vfs_stat st;
    memset(p, 0, sizeof *p);
    if (resolve(dir, p->dir, 1)) return 1;
    ksnprintf(f, sizeof f, "%s/.builds", p->dir);       /* a link would lead the builds out of the project */
    if (!vfs_lstat(f, &st) && !S_ISDIR(st.mode)) return fail("%s is not a folder: delete it", f);
    return proj_load(p);
}

/* the project's own files: sources, app.conf, icons, texts; not folders, links, dot files or very large ones */
int proj_files(const struct project *p, char (*names)[64])
{
    char f[P_MAX];
    int n = list_dir(p->dir, names, SRC_MAX), k = 0;
    if (n == SRC_MAX) return fail("the project has more than %d files", SRC_MAX - 1), -1;
    for (int i = 0; i < n; i++) {
        struct vfs_stat st;
        ksnprintf(f, sizeof f, "%s/%s", p->dir, names[i]);
        if (vfs_lstat(f, &st) || (st.mode & S_IFMT) != S_IFREG || st.size > FILE_MAX) continue;
        if (k != i) strlcpy(names[k], names[i], 64);
        k++;
    }
    return k;
}

void proj_prog(const struct project *p, int build, char *out, size_t cap)
{
    ksnprintf(out, cap, "%s/.builds/%d/%s", p->dir, build, p->python ? "src/main.py" : p->id);
}

static int cmd_new(const char *arg, const char *name, const char *ex, int python)
{
    static const char py[] = "# A Python program without a window: what it prints is shown in the Terminal window it starts in.\n\n\n"
                             "def main():\n    print(\"Hello from Python\")\n\n\nif __name__ == \"__main__\":\n    main()\n";
    char dir[P_MAX], f[P_MAX], t[400], v[2][64], from[P_MAX], ic[8];
    if (resolve(arg, dir, 0)) return 1;
    ksnprintf(from, sizeof from, "%s/%s/main.c", kit("examples"), ex);
    if (!python && (!id_ok(ex) || !is_file(from))) return fail("there is no example \"%s\"", ex);
    if (is_dir(dir) && list_dir(dir, v, 2)) return fail("%s is there already", dir);
    if (vfs_mkdir_p(dir, 0755)) return fail("%s cannot be made", dir);
    const char *id = strrchr(dir, '/') + 1;
    char nm[64];
    strlcpy(nm, name ? name : id, sizeof nm);
    clean(nm);
    nm[0] = (char)k_toupper(nm[0]);
    size_t il = 1;                                       /* the first letter, all its bytes */
    while (nm[0] && ((unsigned char)nm[il] & 0xC0) == 0x80 && il < 4) il++;
    strlcpy(ic, nm[0] ? nm : "A", il + 1);
    int n = ksnprintf(t, sizeof t, "name=%s\ncomment=\nicon=%s\ncolor=#149C98\n", nm, ic);
    ksnprintf(f, sizeof f, "%s/app.conf", dir);
    int e = wr(f, t, (size_t)n, 0644);
    if (!e && python) { ksnprintf(f, sizeof f, "%s/main.py", dir); e = wr(f, py, sizeof py - 1, 0644); }
    else if (!e) {
        ksnprintf(f, sizeof f, "%s/main.c", dir);
        e = copy_file(from, f, 0644);
    }
    if (e) return fail("the project could not be written: %s", kstrerror(e));
    say("result ok project=%s", dir);
    return 0;
}

static int build_num(const char *s) { char *e; long v = kstrtol(s, &e, 10); return *s && !*e && v > 0 ? (int)v : 0; }

static int cmd_builds(struct project *p)
{
    char (*v)[64] = kmalloc(256 * 64), f[P_MAX];
    ksnprintf(f, sizeof f, "%s/.builds", p->dir);
    int n = v ? list_dir(f, v, 256) : 0;
    for (int no = 1, left = n; left && no < 100000; no++)
        for (int i = 0; i < n; i++) {
            struct vfs_stat st;
            struct clock_tm tm;
            char when[40];
            if (build_num(v[i]) != no) continue;
            left--;
            proj_prog(p, no, f, sizeof f);
            if (vfs_stat(f, &st)) continue;
            clock_localtime(st.mtime, &tm);
            clock_strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
            say("build %d %s%s", no, when, no == p->last ? " current" : "");
        }
    kmfree(v);
    say("result ok");
    return 0;
}

static int copy_all(const char *from, const char *to, char (*names)[64], int n)
{
    char a[P_MAX], b[P_MAX];
    int e = 0;
    for (int i = 0; i < n && !e; i++) {
        ksnprintf(a, sizeof a, "%s/%s", from, names[i]);
        ksnprintf(b, sizeof b, "%s/%s", to, names[i]);
        e = copy_file(a, b, 0644);
    }
    return e;
}

/* the sources as they are now go to .builds/undo, those of build `no` come back */
static int cmd_back(struct project *p, int no)
{
    char (*now)[64] = kmalloc(SRC_MAX * 64), (*old)[64] = kmalloc(SRC_MAX * 64), src[P_MAX], undo[P_MAX], f[P_MAX], num[16];
    int n = now ? proj_files(p, now) : -1;
    if (n < 0 || !old) return 1;
    for (int k = no ? no : p->last - 1; k > 0; k--) {
        ksnprintf(src, sizeof src, "%s/.builds/%d/src", p->dir, k);
        if (is_dir(src) && no_link(src)) { no = k; break; }
        if (no) break;
    }
    if (!no || !is_dir(src) || !no_link(src)) return fail("there is no build to go back to");
    int m = list_dir(src, old, SRC_MAX);
    ksnprintf(undo, sizeof undo, "%s/.builds/undo", p->dir);
    rm_tree(undo);
    int e = vfs_mkdir_p(undo, 0755);
    if (!e) e = copy_all(p->dir, undo, now, n);
    if (e) return fail("the sources of now could not be kept, nothing was changed: %s", kstrerror(e));
    e = copy_all(src, p->dir, old, m);
    for (int i = 0; i < n && !e; i++) {                  /* files that build did not have are only in undo now */
        int had = 0;
        for (int k = 0; k < m; k++) had |= !strcmp(now[i], old[k]);
        if (!had) { ksnprintf(f, sizeof f, "%s/%s", p->dir, now[i]); dv_unlink(f); }
    }
    ksnprintf(f, sizeof f, "%s/.builds/last", p->dir);
    ksnprintf(num, sizeof num, "%d\n", no);
    if (!e) e = wr(f, num, strlen(num), 0644);
    if (e) return fail("the sources of build %d could not all be put back (those of before are in %s): %s", no, undo, kstrerror(e));
    say("result ok build=%d", no);
    return 0;
}

static int cmd_projects(void)
{
    const char *base = env_or("APPKIT_PROJECTS", PROJECTS);
    char (*v)[64] = kmalloc(200 * 64), f[P_MAX];
    int n = v ? list_dir(base, v, 200) : 0;
    for (int i = 0; i < n; i++) {
        struct project p;
        struct vfs_stat st = { 0 };
        memset(&p, 0, sizeof p);
        ksnprintf(p.dir, sizeof p.dir, "%s/%s", base, v[i]);
        if (!id_ok(v[i]) || vfs_lstat(p.dir, &st) || !S_ISDIR(st.mode)) continue;       /* a link is no project: DeviBuilder writes in none */
        proj_load(&p);
        if (!strcmp(p.id, SRC_ID)) {                         /* DeviOS's source: apps/appkit/src_tree.c */
            ksnprintf(f, sizeof f, "%s/.kit/tar", p.dir);
            if (is_file(f)) {
                ksnprintf(f, sizeof f, "%s/.kit/build", p.dir);
                char *t = is_file(f) ? rd(f, 0) : 0;
                say("project %s \"DeviOS\" c build=%d start=0 changed=0", p.id, t ? (int)kstrtol(t, 0, 10) : 0);
                kmfree(t);
                continue;
            }
        }
        ksnprintf(f, sizeof f, "%s/%s", p.dir, p.python ? "main.py" : "main.c");
        vfs_stat(f, &st);
        ksnprintf(f, sizeof f, "/var/lib/appkit/made/%s.conf", p.id);
        say("project %s \"%s\" %s build=%d start=%d changed=%lld", p.id, p.name, p.python ? "python" : "c", p.last, is_file(root(f)), (long long)st.mtime);
    }
    kmfree(v);
    say("result ok");
    return 0;
}

static void put(const char *s, size_t n)
{
    while (n) { long r = dv_write(1, s, n); if (r <= 0) return; s += r; n -= (size_t)r; }
}

/* the guide with the examples behind it: what the model gets */
/* a whole app to read; 0: there is none of that name */
static int example(const char *name)
{
    char f[P_MAX], h[120];
    size_t n;
    if (!strncmp(name, "example ", 8)) name += 8;
    if (!id_ok(name)) return 0;
    ksnprintf(f, sizeof f, "%s/%s/main.c", kit("examples"), name);
    char *t = is_file(f) ? rd(f, &n) : 0;
    if (!t) return 0;
    put(h, (size_t)ksnprintf(h, sizeof h, "\n## Example: %s (main.c)\n```c\n", name));
    put(t, n);
    put("```\n", 4);
    kmfree(t);
    return 1;
}

static int cmd_guide(void)
{
    size_t n;
    char *t = rd(kit("guide.md"), &n);
    if (!t) return fail("%s is missing: install the package \"appkit\" again", kit("guide.md"));
    put(t, n);
    example("timer");
    return 0;
}

static int cmd_lookup(const char *word)
{
    const char *h = !strcmp(word, "icon") || !strcmp(word, "icon.txt") ? icon_help : !strcmp(word, "tests") || !strcmp(word, "tests.txt") || !strcmp(word, "test") ? tests_help : 0;
    if (h) { put(h, strlen(h)); say("result ok found=1"); return 0; }
    int n = strcmp(word, "timer") ? example(word) : 0;       /* the guide ends with that one */
    if (!n && !(n = idx_internet(word)) && !(n = idx_find(word, 24))) idx_none(word);
    say("result ok found=%d", n);
    return !n;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "", *arg = 0, *name = 0, *ex = "counter", *num = 0, *from = 0, *out = 0, *text = 0;
    char *steps[STEPS_MAX];
    int python = 0, data = 0, ms = 0, build = 0, net = 0, term = 0, nsteps = 0;
    struct project p;
    catch_stop();
    if (!strcmp(cmd, "devios")) { fence_waits = 1; return cmd_devios(argc - 2, argv + 2); }
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(a, "--python")) python = 1;
        else if (!strcmp(a, "--data")) data = 1;
        else if (!strcmp(a, "--net")) net = 1;
        else if (!strcmp(a, "--terminal")) term = 1;
        else if (!strcmp(a, "--step") && v) { if (nsteps == STEPS_MAX) return fail("more than %d steps", STEPS_MAX), 2; steps[nsteps++] = (char *)v; i++; }
        else if (!strcmp(a, "--name") && v) { name = v; i++; }
        else if (!strcmp(a, "--example") && v) { ex = v; i++; }
        else if (!strcmp(a, "--ms") && v) { ms = build_num(v); i++; }
        else if (!strcmp(a, "--build") && v) { build = build_num(v); i++; }
        else if (!strcmp(a, "--from") && v) { from = v; i++; }
        else if (!strcmp(a, "--text") && v) { text = v; i++; }
        else if (!strcmp(a, "--out") && v) { out = v; i++; }
        else if (!strcmp(a, "--size") && v) { ms = build_num(v); i++; }
        else if (a[0] == '-') return fail("unknown option %s", a), 2;
        else if (!arg) arg = a;
        else if (!num) num = a;
        else return fail("too many words"), 2;
    }
    fence_waits = !strcmp(cmd, "build") || !strcmp(cmd, "look") || !strcmp(cmd, "test");
    if (!strcmp(cmd, "guide")) return cmd_guide();
    if (!strcmp(cmd, "made")) return cmd_made();
    if (!strcmp(cmd, "projects")) return cmd_projects();
    if (!strcmp(cmd, "icon") && text) return !out ? (fail("--text needs --out FILE"), 2) : icon_text_file(text, out, ms);
    if (!strcmp(cmd, "icon") && from) return !out ? (fail("--from needs --out FILE"), 2) : cmd_icon(&p, from, out, ms);
    if (arg) {
        if (!strcmp(cmd, "lookup")) return cmd_lookup(arg);
        if (!strcmp(cmd, "new")) return cmd_new(arg, name, ex, python);
        if (!strcmp(cmd, "remove")) return cmd_remove(arg, data);
        int (*const f[])(struct project *) = { cmd_build, cmd_add, cmd_builds };
        static const char *const fn[] = { "build", "add", "builds" };
        for (int i = 0; i < 3; i++) if (!strcmp(cmd, fn[i])) return proj_open(&p, arg) || f[i](&p);
        if (!strcmp(cmd, "icon")) return proj_open(&p, arg) || cmd_icon(&p, 0, 0, ms);
        if (!strcmp(cmd, "test")) {
            if (num && !build_num(num)) return fail("\"%s\" is not a test's number", num);
            return proj_open(&p, arg) || cmd_test(&p, num ? build_num(num) : 0);
        }
        if (!strcmp(cmd, "run")) return proj_open(&p, arg) || cmd_run(&p, ms, build, net);
        if (!strcmp(cmd, "look")) return proj_open(&p, arg) || cmd_look(&p, steps, nsteps, net);
        if (!strcmp(cmd, "open")) return cmd_open(arg, term);
        if (!strcmp(cmd, "back")) {
            if (num && !build_num(num)) return fail("\"%s\" is not a build's number", num);
            return proj_open(&p, arg) || cmd_back(&p, num ? build_num(num) : 0);
        }
    }
    put(usage, sizeof usage - 1);
    return 2;
}
