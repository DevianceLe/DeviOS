/* ak_build.c -- a project's sources to a program, with the OS's own cc and ld (appkit.h).  They run
 * behind the fence: an #include of a file that is not the project's fails, so its text gets into no error message.
 * The compiler stops at its first error.  To tell the model more at a time, the function an error is in is
 * emptied in a copy (the lines stay) and the file is compiled again, up to MAX_ERR errors. */
#include "appkit.h"

#define MAX_ERR 8

static char tmpd[P_MAX];                                 /* DIR/.builds/tmp */
static struct dvf_policy fence;                          /* the project, and nothing else, for the tools */
static int idc_(int c) { return k_isalnum(c) || c == 0x5F; }

/* empty the body of the function around line; 0 when there is none (the style of the guide: the body's braces
 * stand at the start of a line, or the '{' ends the function's first line) */
static int empty_function(char *t, int line)
{
    char *at = t, *open = 0, *close = 0;
    int ln = 1, top = 1;
    for (char *s = t; *s; ln++) {                        /* the last line up to `line` that starts at the margin */
        char *e = strchr(s, '\n');
        if (!e) e = s + strlen(s);
        if (ln > line) break;
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '#' && *s != '}' && *s != '/' && *s != '{') { at = s; top = ln; }
        s = *e ? e + 1 : e;
        if (!*e) break;
    }
    int depth = 0;
    for (char *p = at; *p; p++) {
        if (*p == '"' || *p == '\'') { char q = *p; for (p++; *p && *p != q && *p != '\n'; p++) if (*p == '\\' && p[1]) p++; if (!*p) break; continue; }
        if (*p == '/' && p[1] == '/') { while (*p && *p != '\n') p++; if (!*p) break; continue; }
        if (*p == '/' && p[1] == '*') { char *e = strstr(p + 2, "*/"); if (!e) break; p = e + 1; continue; }
        if (!open && (*p == ';' || *p == '=')) return 0;  /* not a function */
        if (*p == '{') { if (!depth++) open = p; }
        if (*p == '}' && !--depth) { close = p; break; }
        if (*p == '\n' && p[1] == '}' && open) { close = p + 1; break; }      /* braces that do not match end at the margin */
    }
    if (!open || !close || !strchr(at, '(') || strchr(at, '(') > open) return 0;
    ln = top;
    for (char *p = at; p < open; p++) ln += *p == '\n';
    if (ln == line && open[1] == '\n' && top == line) return 0;               /* the error is in the function's head */
    for (char *p = open + 1; p < close; p++) if (*p != '\n') *p = ' ';
    return 1;
}

/* a plain statement of one line ("a = b;", "f(x);") becomes ";": the rest of the function is still looked at.  Not
 * a declaration: what uses its names would then be wrong too */
static int empty_statement(char *t, int line)
{
    char *s = t, *prev = 0, *e;
    for (int ln = 1; ln < line; ln++) { prev = s; if (!(s = strchr(s, '\n'))) return 0; s++; }
    if (!prev || !(e = strchr(s, '\n'))) return 0;
    char *a = s, *z = e, *y = s - 1;
    while (*a == ' ' || *a == '\t') a++;
    while (z > a && k_isspace(z[-1])) z--;
    while (y > prev && k_isspace(y[-1])) y--;
    if (*a == '#') { memset(a, ' ', (size_t)(z - a)); return 1; }
    if (a == s || z == a || z[-1] != ';' || memchr(a, '{', (size_t)(z - a)) || memchr(a, '}', (size_t)(z - a))) return 0;
    if (y > prev && !strchr(";{}:/", y[-1])) return 0;
    char *q = a;
    while (idc_(*q) || *q == '.' || *q == '[' || *q == ']' || (*q == '-' && q[1] == '>') || (*q == '>' && q[-1] == '-')) q++;
    while (*q == ' ') q++;
    if (q == a || !strchr("(=+-*/|&", *q) || (*q == '*' && q[1] != '=')) return 0;
    if (!strncmp(a, "if", 2) || !strncmp(a, "for", 3) || !strncmp(a, "while", 5)) return 0;
    memset(a, ' ', (size_t)(z - a - 1));
    return 1;
}

/* "file:12: error: text" lines -> the first one; other lines are said as they are */
static int first_error(const char *out, char *file, size_t fcap, int *line, char *msg, size_t mcap)
{
    for (const char *s = out; *s; ) {
        const char *e = strchr(s, '\n');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        char b[600];
        strlcpy(b, s, l + 1 < sizeof b ? l + 1 : sizeof b);
        char *k = strstr(b, ": error: "), *c = b;
        if (k) {
            *k = 0;
            strlcpy(msg, k + 9, mcap);
            for (c = k; c > b && k_isdigit(c[-1]); c--);
            *line = (int)kstrtol(c, 0, 10);
            if (c > b) c[-1] = 0;
            char *sl = strrchr(b, '/');
            strlcpy(file, sl ? sl + 1 : b, fcap);
            return 1;
        }
        if (!strncmp(b, "error: ", 7)) { strlcpy(msg, b + 7, mcap); file[0] = 0; *line = 0; return 1; }
        s += l + (e != 0);
    }
    return 0;
}

static int compile(const char *cc, const char *src, const char *obj, const char *proj, char **out)
{
    char inc[P_MAX], pinc[P_MAX];
    ksnprintf(inc, sizeof inc, "-I%s", kit("include"));
    ksnprintf(pinc, sizeof pinc, "-I%s", proj);
    /* -Os: a crash names the function it was in (-O1 and -O2 put small functions into their callers) */
    char *argv[] = { (char *)cc, "-Os", "-nostdinc", "-Dmain=app_main", "-include", (char *)kit("include/app_id.h"), pinc, inc, "-I/usr/lib/cc/include", "-c", (char *)src, "-o", (char *)obj, 0 };
    return run_collect(argv, tmpd, &fence, out);
}

static int build_c(struct project *p, char (*names)[64], int n, const char *prog)
{
    const char *cc = env_or("APPKIT_CC", "/usr/bin/cc"), *ld = env_or("APPKIT_LD", "/usr/bin/ld");
    char src[P_MAX], obj[P_MAX], msg[400], file[80], *out;
    char *objs[SRC_MAX + 12];
    int nerr = 0, nc = 0, no = 0, line, last, rc;
    if (!is_file(cc) || !is_file(ld)) { say("error the compiler is not on this computer: install the package \"devtools\" in Software"); return 1; }
    fence_init(&fence, 0, p->dir, 0);
    fence_program(&fence, cc);
    fence_program(&fence, "/usr/bin/as");
    fence_program(&fence, ld);
    objs[no++] = (char *)ld;
    objs[no++] = "-static";
    objs[no++] = "-e";
    objs[no++] = "_start";
    for (int i = 0; i < n && nerr < MAX_ERR; i++) {
        size_t l = strlen(names[i]);
        if (l < 3 || strcmp(names[i] + l - 2, ".c")) continue;
        nc++;
        say("step compile %s", names[i]);
        ksnprintf(src, sizeof src, "%s/%s", p->dir, names[i]);
        char *text = rd(src, 0);
        if (!text) { say("error %s: cannot be read", names[i]); nerr++; continue; }
        ksnprintf(obj, sizeof obj, "%s/%.*s.o", tmpd, (int)l - 2, names[i]);
        objs[no++] = kstrdup(obj);
        char *work = 0;
        int before = nerr;
        last = 0;
        for (;;) {
            rc = compile(cc, src, obj, p->dir, &out);
            if (stop_asked || not_started) return 1;
            if (!rc) { kmfree(out); break; }
            if (!first_error(out ? out : "", file, sizeof file, &line, msg, sizeof msg)) {
                say("error %s: the compiler ended with %d: %.300s", names[i], rc, out ? out : "");
                nerr++;
                kmfree(out);
                break;
            }
            kmfree(out);
            int here = !strcmp(file, names[i]);
            if (here && line == last) break;             /* emptied and wrong again: nothing new to say */
            last = here ? line : 0;
            char other[P_MAX];
            ksnprintf(other, sizeof other, "%s/%s", p->dir, file);
            char *ot = here || !file[0] || !is_file(other) ? 0 : rd(other, 0);
            show_error(file[0] ? file : names[i], here ? text : ot, line, msg);
            kmfree(ot);
            nerr++;
            if (!here || nerr >= MAX_ERR) break;
            if (!work) work = kstrdup(text);
            if (!work || (!empty_statement(work, line) && !empty_function(work, line))) break;
            ksnprintf(src, sizeof src, "%s/%s", tmpd, names[i]);
            if (vfs_write_all(src, work, strlen(work))) break;
        }
        if (nerr == before) nerr += check_source(names[i], text);
        kmfree(work);
        kmfree(text);
    }
    if (!nc) { say("error the project has no .c file and no main.py"); return 1; }
    if (nerr) return nerr;
    /* the app's names, and the mark where its own code ends */
    char meta[900];
    int k = ksnprintf(meta, sizeof meta, "extern const char app_kit_id[], app_kit_name[];\nconst char app_kit_id[] = \"my-%s\";\nconst char app_kit_name[] = \"", p->id);
    for (const char *s = p->name; *s && k < 700; s++) { if (*s == '"' || *s == '\\') meta[k++] = '\\'; meta[k++] = *s; }
    ksnprintf(meta + k, sizeof meta - (size_t)k, "\";\nvoid app_kit_end(void) { }\nint main(int, char **);\nint (*const app_kit_main)(int, char **) = main;\n");
    ksnprintf(src, sizeof src, "%s/app_meta.c", tmpd);
    ksnprintf(obj, sizeof obj, "%s/app_meta.o", tmpd);
    char *av[] = { (char *)cc, "-O2", "-c", src, "-o", obj, 0 };
    if (vfs_write_all(src, meta, strlen(meta)) || run_collect(av, tmpd, &fence, &out)) { if (!not_started) say("error the app's name does not compile: %.200s", out ? out : ""); return 1; }
    kmfree(out);
    objs[no++] = kstrdup(obj);
    objs[no++] = (char *)kit("libapp.a");
    objs[no++] = "-o";
    objs[no++] = (char *)prog;
    objs[no] = 0;
    say("step link");
    rc = run_collect(objs, tmpd, &fence, &out);
    if (!rc) { kmfree(out); return 0; }
    if (not_started) return 1;
    /* "main.o: undefined reference to `foo'" and "multiple definition of `foo'" */
    char seen[MAX_ERR][64];
    int ns = 0;
    for (char *s = out; s && *s && ns < MAX_ERR; ) {
        char *e = strchr(s, '\n'), *q;
        if (e) *e = 0;
        int undef = strstr(s, "undefined reference") != 0;
        if ((undef || strstr(s, "multiple definition")) && ((q = strchr(s, '`')) || (q = strchr(s, '\'')))) {
            char id[64];
            size_t l = 0;
            for (q++; idc_(q[l]) && l < 63; l++) id[l] = q[l];
            id[l] = 0;
            int dup = 0;
            for (int i = 0; i < ns; i++) dup |= !strcmp(seen[i], id);
            if (!dup) {
                strlcpy(seen[ns++], id, 64);
                if (!strcmp(id, "app_main")) say("error the app has no main function: it needs int main(void)");
                else if (undef) {
                    /* where it is used */
                    int found = 0;
                    for (int i = 0; i < n && !found; i++) {
                        size_t fl = strlen(names[i]);
                        if (fl < 3 || strcmp(names[i] + fl - 2, ".c")) continue;
                        ksnprintf(src, sizeof src, "%s/%s", p->dir, names[i]);
                        char *text = rd(src, 0);
                        int ln = 1;
                        for (char *c = text; c && *c && !found; c++) {
                            if (*c == '\n') ln++;
                            if (!strncmp(c, id, l) && !idc_(c[l]) && (c == text || !idc_(c[-1]))) {
                                char *nl = strchr(c, '\n'), *sc = strchr(c, ';'), *ls = c;
                                while (ls > text && ls[-1] != '\n') ls--;
                                if (!k_isspace(*ls) && sc && (!nl || sc < nl)) { c += l; continue; }   /* its declaration */
                                ksnprintf(msg, sizeof msg, "the function '%s' does not exist: it is declared but nobody wrote it", id);
                                show_error(names[i], text, ln, msg);
                                found = 1;
                            }
                        }
                        kmfree(text);
                    }
                    if (!found) say("error the function '%s' does not exist", id);
                } else say("error two things are named '%s' (yours, or yours and the kit's): make it static or give it another name", id);
            }
        }
        s = e ? e + 1 : 0;
    }
    if (!ns) { say("error the linker ended with %d: %.400s", rc, out ? out : ""); ns = 1; }
    kmfree(out);
    return ns;
}

static int build_py(struct project *p, char (*names)[64], int n)
{
    static const char prog[] = "import sys\nfor f in sys.argv[1:]:\n try: compile(open(f,encoding='utf-8').read(),f,'exec')\n"
                               " except SyntaxError as e: print('%s:%d: error: %s'%(f,e.lineno or 1,e.msg))\n"
                               " except ValueError as e: print('%s:1: error: %s'%(f,e))\n";
    const char *py = env_or("APPKIT_PYTHON", "/usr/bin/python3");
    char *av[SRC_MAX + 6], *out, msg[400], file[80];
    int k = 0, nerr = 0, line;
    if (vfs_stat(py, &(struct vfs_stat){ 0 })) { say("error Python is not on this computer: install the package \"python3\" in Software"); return 1; }
    av[k++] = (char *)py;
    av[k++] = "-I";
    av[k++] = "-c";
    av[k++] = (char *)prog;
    for (int i = 0; i < n; i++) { size_t l = strlen(names[i]); if (l > 3 && !strcmp(names[i] + l - 3, ".py")) av[k++] = names[i]; }
    av[k] = 0;
    say("step check %d Python file%s", k - 4, k == 5 ? "" : "s");
    fence_init(&fence, DVFP_RO_PROJECT, p->dir, 0);
    fence_program(&fence, py);
    int rc = run_collect(av, p->dir, &fence, &out);
    if (not_started) return 1;
    for (char *s = out; s && *s; ) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        if (first_error(s, file, sizeof file, &line, msg, sizeof msg)) {
            char path[P_MAX];
            ksnprintf(path, sizeof path, "%s/%s", p->dir, file);
            char *text = is_file(path) ? rd(path, 0) : 0;
            show_error(file, text, line, msg);
            kmfree(text);
            nerr++;
        }
        s = e ? e + 1 : 0;
    }
    if (!nerr && rc) { say("error Python ended with %d: %.300s", rc, out ? out : ""); nerr = 1; }
    kmfree(out);
    for (int i = 0; i < n && !nerr; i++) {               /* right at its trial in a small root, and useless behind the fence */
        char path[P_MAX];
        ksnprintf(path, sizeof path, "%s/%s", p->dir, names[i]);
        char *text = strstr(names[i], ".py") ? rd(path, 0) : 0, *f = text ? strstr(text, "__file__") : 0;
        if (f) {
            line = 1;
            for (char *s = text; s < f; s++) line += *s == '\n';
            say("note %s:%d: the folder of __file__ holds only the program and can only be read. The files it works on or keeps lie in the folder where it starts: os.getcwd(), or plain file names", names[i], line);
        }
        kmfree(text);
    }
    return nerr;
}

int cmd_build(struct project *p)
{
    char (*names)[64] = kmalloc(SRC_MAX * 64), a[P_MAX], b[P_MAX], prog[P_MAX];
    uint64_t t0 = clock_ms();
    int n = names ? proj_files(p, names) : -1;
    if (n < 0) return 1;
    say("project %s \"%s\" %s", p->id, p->name, p->python ? "python" : "c");
    ksnprintf(a, sizeof a, "%s/.builds", p->dir);
    vfs_mkdir_p(a, 0755);
    ksnprintf(tmpd, sizeof tmpd, "%s/.builds/tmp", p->dir);
    rm_tree(tmpd);
    if (vfs_mkdir_p(tmpd, 0755)) return fail("the folder %s cannot be written", a);
    ksnprintf(prog, sizeof prog, "%s/%s", tmpd, p->id);
    int nerr = p->python ? build_py(p, names, n) : build_c(p, names, n, prog);
    if (stop_asked) { rm_tree(tmpd); return fail("stopped"); }
    if (not_started) { rm_tree(tmpd); return 1; }
    if (nerr) {
        rm_tree(tmpd);
        return fail("errors=%d ms=%d", nerr, (int)(clock_ms() - t0));
    }
    /* what worked is kept: the sources and the program */
    int no = 1, nb;
    char (*bl)[64] = kmalloc(256 * 64);
    ksnprintf(a, sizeof a, "%s/.builds", p->dir);
    nb = bl ? list_dir(a, bl, 256) : 0;
    for (int i = 0; i < nb; i++) { int v = (int)kstrtol(bl[i], 0, 10); if (v >= no) no = v + 1; }
    char (*td)[64] = kmalloc(256 * 64);
    int nt = td ? list_dir(tmpd, td, 256) : 0;
    for (int i = 0; i < nt; i++) if (strcmp(td[i], p->id)) { ksnprintf(b, sizeof b, "%s/%s", tmpd, td[i]); dv_unlink(b); }
    ksnprintf(b, sizeof b, "%s/src", tmpd);
    int e = vfs_mkdir_p(b, 0755);
    for (int i = 0; i < n && !e; i++) {
        ksnprintf(a, sizeof a, "%s/%s", p->dir, names[i]);
        ksnprintf(b, sizeof b, "%s/src/%s", tmpd, names[i]);
        e = copy_file(a, b, 0644);
    }
    if (!e && !p->python) e = (int)dv_syscall(90, (long)prog, 0755, 0, 0, 0, 0);
    ksnprintf(b, sizeof b, "%s/.builds/%d", p->dir, no);
    if (!e) e = dv_rename(tmpd, b);
    ksnprintf(a, sizeof a, "%s/.builds/last", p->dir);
    char num[16];
    ksnprintf(num, sizeof num, "%d\n", no);
    if (!e) e = wr(a, num, strlen(num), 0644);
    if (e) { rm_tree(tmpd); return fail("the build could not be kept: %s", kstrerror(e)); }
    p->last = no;
    for (int i = 0; i < nb; i++) {                       /* the oldest go */
        int v = (int)kstrtol(bl[i], 0, 10);
        if (v > 0 && v <= no - KEEP_BUILDS) { ksnprintf(b, sizeof b, "%s/.builds/%d", p->dir, v); rm_tree(b); }
    }
    icon_check(p->dir);                                  /* a line of icon.txt that cannot be drawn: a warning, the build stands */
    tests_after_build(p);                                /* tests.txt: each test said, a failed one does not take the build back */
    struct vfs_stat st = { 0 };
    proj_prog(p, no, b, sizeof b);
    vfs_stat(b, &st);
    say("result ok build=%d ms=%d bytes=%llu program=%s", no, (int)(clock_ms() - t0), (unsigned long long)st.size, b);
    kmfree(names); kmfree(bl); kmfree(td);
    return 0;
}
