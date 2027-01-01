/* devbuild.c -- dv-build: build what is in a folder, or one source file, with the tools that work on this computer, and run it if asked
 * (docs/compile-on-devios.md).
 *
 *   dv-build [PATH] [--run] [--release|--debug] [--install-tools] [-v] [-- ARGS FOR THE PROGRAM]
 *
 * PATH (default .) is one file (.c .cpp .cc .cxx .py .js .go .rs) or a folder.  In a folder the first of these that is there decides:
 * Makefile, CMakeLists.txt, meson.build, configure / configure.ac, Cargo.toml, go.mod, package.json, pyproject.toml / setup.py; a folder
 * with none of them but .c or .cpp files gets them compiled together.  Each thing it does is said in one plain line ("dv-build: ...").
 * C and C++: gcc / g++ when they can link a program here (tried each time: a quarter of a second), else DeviOS's own cc / c++.
 * A tool that is missing: the one command that installs it; --install-tools runs that command and goes on.
 * A failed build: its first errors, short.  The whole output is in build/dv-build.log (one file: build/NAME.log).
 * Exit status: 0 built (with --run: the program's own); the build tool's status when it failed; 2 wrong use or nothing to build;
 * 127 a tool is missing.  Nothing here needs a right: it runs the tools as whoever started it, in the folder it was given. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

#define NR_ioctl   16
#define NR_dup2    33
#define NR_fork    57
#define NR_execve  59
#define NR_wait4   61
#define NR_getcwd  79
#define NR_getuid 102
#define TCGETS 0x5401

#define PM 1024                                     /* a path */
#define NFIRST 10                                   /* error lines shown */
#define NTAIL 12                                    /* last lines shown when no line says "error" */
#define LINE 240                                    /* a shown line is cut there */

static int opt_run, opt_mode, opt_install, opt_verbose;            /* opt_mode: 0 as the project says, 1 --release, 2 --debug */
static char **run_args;                             /* what comes after -- */
static int run_nargs, live, missing, hush;          /* live: stdout is a terminal, the tools' output shows as it comes; hush: not now (a test) */
static char cwd[PM];
static int64_t since;                               /* the build's start, UNIX seconds: programs newer than this were made by it */
static int jobs;

/* ------------------------------------------------------------ saying things */
static void out(const char *s, size_t n) { while (n) { long w = dv_write(1, s, n); if (w <= 0) return; s += w; n -= (size_t)w; } }
static void outs(const char *s) { out(s, strlen(s)); }
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    char b[2048];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    outs("dv-build: ");
    outs(b);
    outs("\n");
}

static const char *rel(const char *p)               /* a path as the person sees it: below the working folder without it */
{
    size_t n = strlen(cwd);
    if (!strcmp(p, cwd)) return ".";
    if (n > 1 && !strncmp(p, cwd, n) && p[n] == '/') return p + n + 1;
    return p;
}

static const char *base(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

/* ------------------------------------------------------------ files */
static int is_dir(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st) && S_ISDIR(st.mode); }
static int is_file(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st) && S_ISREG(st.mode); }
static int is_exec(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st) && S_ISREG(st.mode) && (st.mode & 0111); }
static int has(const char *dir, const char *name) { char p[PM]; ksnprintf(p, sizeof p, "%s/%s", dir, name); return is_file(p); }
static char *slurp(const char *dir, const char *name)               /* a small text file, kmalloc'd, or 0 */
{
    char p[PM], *t = 0;
    size_t n = 0;
    ksnprintf(p, sizeof p, "%s/%s", dir, name);
    if (vfs_read_all(p, (void **)&t, &n, 1 << 20)) return 0;
    char *z = krealloc(t, n + 1);
    if (!z) { kmfree(t); return 0; }
    z[n] = 0;
    return z;
}

static int is_elf(const char *p)
{
    char m[4];
    int e;
    vfs_file *f = vfs_open(p, O_RDONLY, 0, &e);
    if (!f) return 0;
    ssize_t n = vfs_read(f, m, 4);
    vfs_close(f);
    return n == 4 && !memcmp(m, "\177ELF", 4);
}

/* ------------------------------------------------------------ the tools */
static int which(const char *name, char *o, size_t cap)
{
    if (strchr(name, '/')) { strlcpy(o, name, cap); return is_exec(o); }
    const char *path = dv_getenv("PATH");
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin";
    for (const char *p = path; ; ) {
        const char *e = strchr(p, ':');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && n + strlen(name) + 2 < cap) {
            memcpy(o, p, n);
            o[n] = 0;
            strlcat(o, "/", cap);
            strlcat(o, name, cap);
            if (is_exec(o)) return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    o[0] = 0;
    return 0;
}

/* what installs a tool: DeviOS's own package first where there is one, else Alpine's (docs/compile-on-devios.md has the same list) */
static const struct { const char *tool, *how; } installs[] = {
    { "cc", "pkg install devtools" },       { "c++", "pkg install devtools" },     { "musl-dev", "pkg install musl-dev" },
    { "gcc", "pkg install dev-gnu" },       { "g++", "pkg install dev-gnu" },      { "make", "pkg install dev-gnu" },
    { "cmake", "pkg install dev-gnu" },     { "ninja", "pkg install dev-gnu" },    { "meson", "pkg install dev-gnu" },
    { "autoreconf", "pkg install dev-gnu" },                                       { "bash", "pkg install base-shell" },
    { "cargo", "apk add cargo" },           { "rustc", "apk add rust" },           { "go", "apk add go" },
    { "node", "apk add nodejs" },           { "npm", "apk add npm" },              { "pip3", "apk add py3-pip" },
    { "python3", "pkg install python3" },
};

static const char *how_to(const char *tool)
{
    for (size_t i = 0; i < KARRAY_SIZE(installs); i++) if (!strcmp(installs[i].tool, tool)) return installs[i].how;
    return 0;
}

/* a tool by its name; "musl-dev" is the C library cc links with, "ninja" is ninja or samurai's samu, "bash" is bash where configure needs it */
static int present(const char *tool, char *o, size_t cap)
{
    if (!strcmp(tool, "musl-dev")) { strlcpy(o, "/usr/lib/crt1.o", cap); return is_file(o); }
    if (!strcmp(tool, "ninja")) return which("ninja", o, cap) || which("samu", o, cap);
    return which(tool, o, cap);
}

static int spawn(char *const *argv, const char *dir, const char *const *extra, int capture, int quiet_in);
static int wait_for(int pid, int *sig);

static int install(const char *how)                 /* "pkg install NAME" / "apk add A B": run as it stands, its output shown */
{
    char words[200], *av[12];
    int n = 0, sig;
    strlcpy(words, how, sizeof words);
    for (char *p = words; *p && n < 11; ) {
        av[n++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
        while (*p == ' ') p++;
    }
    av[n] = 0;
    int pid = spawn(av, 0, 0, -1, 0);
    if (pid < 0) { say("\"%s\" could not be started: %s.", how, kstrerror(-pid)); return pid; }
    int code = wait_for(pid, &sig);
    if (code) say("\"%s\" ended with status %d.", how, code);
    return code;
}

/* the tool is there (its path in o), or what installs it is said; with --install-tools that is run and it is looked for again */
static int need(const char *tool, const char *for_what, char *o, size_t cap)
{
    if (present(tool, o, cap)) return 1;
    const char *how = how_to(tool);
    say("%s needs %s, which is not installed.", for_what, tool);
    if (how && opt_install) {
        say("Installing it: %s", how);
        if (!install(how) && present(tool, o, cap)) return 1;
        say("%s is still not there.", tool);
    } else if (how) say("To install it: %s   (or run dv-build again with --install-tools)", how);
    missing = 1;
    return 0;
}

/* ------------------------------------------------------------ running a tool */
static char **env_with(const char *const *extra)    /* this process's environment, with extra's NAME=VALUE in front of the same names */
{
    static char *env[512];
    int n = 0;
    for (int i = 0; extra && extra[i] && n < 500; i++) env[n++] = (char *)extra[i];
    for (char **e = dv_environ; e && *e && n < 510; e++) {
        int dup = 0;
        for (int i = 0; extra && extra[i]; i++) {
            const char *q = strchr(extra[i], '=');
            size_t l = q ? (size_t)(q - extra[i]) + 1 : 0;
            if (l && !strncmp(*e, extra[i], l)) dup = 1;
        }
        if (!dup) env[n++] = *e;
    }
    env[n] = 0;
    return env;
}

/* a child: argv[0] looked up in PATH, in dir, with extra in its environment; capture >= 0: its stdout and stderr go there;
 * quiet_in: stdin is /dev/null (a build never waits for a key).  The pid or -errno. */
static int spawn(char *const *argv, const char *dir, const char *const *extra, int capture, int quiet_in)
{
    char path[PM];
    if (!which(argv[0], path, sizeof path)) return -ENOENT;
    char **env = env_with(extra);
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return (int)pid;
    if (dir && dv_syscall(80, (long)dir, 0, 0, 0, 0, 0) < 0) dv_exit_group(126);      /* chdir */
    if (quiet_in) {
        int z = dv_open("/dev/null", 0, 0);
        if (z >= 0) { dv_syscall(NR_dup2, z, 0, 0, 0, 0, 0); if (z > 0) dv_close(z); }
    }
    if (capture >= 0) {
        dv_syscall(NR_dup2, capture, 1, 0, 0, 0, 0);
        dv_syscall(NR_dup2, capture, 2, 0, 0, 0, 0);
    }
    long r = dv_syscall(NR_execve, (long)path, (long)argv, (long)env, 0, 0, 0);
    outs("dv-build: ");
    outs(path);
    outs(" could not be started: ");
    outs(kstrerror((int)-r));
    outs("\n");
    dv_exit_group(127);
}

static int wait_for(int pid, int *sig)              /* its exit status; 128 + N and *sig = N when a signal ended it */
{
    int st = 0;
    long r;
    while ((r = dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0)) == -EINTR) { }
    *sig = 0;
    if (r < 0) return 1;
    if (st & 127) { *sig = st & 127; return 128 + (st & 127); }
    return st >> 8 & 255;
}

/* what one build command said, for the short report */
struct said {
    char first[NFIRST][LINE + 1];
    int nfirst, nwarn;
    char tail[NTAIL][LINE + 1];
    int ntail, t0;
    int code, sig;
    int long_double;                                /* DeviOS's cc asked for -mlong-double-64 (musl's math.h) */
};

static int err_line(const char *l)
{
    static const char *const words[] = { "error:", "error[", "Error:", "ERROR:", "CMake Error", "undefined reference", "cannot find", "fatal:",
        "npm ERR!", "npm error", "SyntaxError", "File \"", "No such file or directory", ": not found", "command not found", "Traceback", 0 };
    if (!strncmp(l, "make", 4) && strstr(l, "***")) return 0;      /* make's own "*** [all] Error 1": the real error came before */
    for (int i = 0; words[i]; i++) if (strstr(l, words[i])) return 1;
    return 0;
}

static void take(struct said *s, char *l)
{
    char c[LINE + 1];
    int n = 0;
    for (const char *p = l; *p && n < LINE; p++) {                 /* colours and control characters out */
        if (*p == 27) { if (p[1] == '[') { p += 2; while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++; if (!*p) break; } continue; }
        if ((uint8_t)*p < 32 && *p != '\t') continue;
        c[n++] = *p;
    }
    c[n] = 0;
    if (!n) return;
    if (strstr(c, "-mlong-double-64")) s->long_double = 1;
    if (strstr(c, "warning:")) s->nwarn++;
    if (err_line(c) && s->nfirst < NFIRST) {
        int dup = 0;
        for (int i = 0; i < s->nfirst; i++) if (!strcmp(s->first[i], c)) dup = 1;
        if (!dup) strlcpy(s->first[s->nfirst++], c, LINE + 1);
    }
    strlcpy(s->tail[(s->t0 + s->ntail) % NTAIL], c, LINE + 1);
    if (s->ntail < NTAIL) s->ntail++; else s->t0 = (s->t0 + 1) % NTAIL;
}

static void log_cmd(int logfd, char *const *argv, const char *dir)
{
    char b[4096];
    size_t n = 0;
    if (logfd < 0) return;
    n += (size_t)ksnprintf(b + n, sizeof b - n, "\n$ (in %s)", dir ? dir : cwd);
    for (int i = 0; argv[i] && n < sizeof b - 2; i++) n += (size_t)ksnprintf(b + n, sizeof b - n, " %s", argv[i]);
    if (n > sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    dv_write(logfd, b, n);
}

/* one build command, its output into the log (and onto the screen when that is a terminal or -v); its exit status */
static int step(char *const *argv, const char *dir, const char *const *extra, int logfd, struct said *s)
{
    int fds[2];
    char b[4096], l[1024];
    int ln = 0;
    memset(s, 0, sizeof *s);
    log_cmd(logfd, argv, dir);
    if (dv_pipe2(fds, DV_O_CLOEXEC) < 0) return s->code = 1;
    int pid = spawn(argv, dir, extra, fds[1], 1);
    dv_close(fds[1]);
    if (pid < 0) { dv_close(fds[0]); say("%s could not be started: %s.", argv[0], kstrerror(-pid)); return s->code = 127; }
    for (;;) {
        long n = dv_read(fds[0], b, sizeof b);
        if (n == -EINTR) continue;
        if (n <= 0) break;
        if (logfd >= 0) dv_write(logfd, b, (size_t)n);
        if ((live || opt_verbose) && !hush) out(b, (size_t)n);
        for (long i = 0; i < n; i++) {
            if (b[i] == '\n' || b[i] == '\r') { l[ln] = 0; take(s, l); ln = 0; }
            else if (ln < (int)sizeof l - 1) l[ln++] = b[i];
        }
    }
    if (ln) { l[ln] = 0; take(s, l); }
    dv_close(fds[0]);
    s->code = wait_for(pid, &s->sig);
    return s->code;
}

static void tell_failure(const struct said *s, const char *what, const char *log)
{
    if (s->sig) say("%s was ended by signal %d.", what, s->sig);
    else say("%s failed (status %d).", what, s->code);
    if (s->nfirst) {
        say("The first errors:");
        for (int i = 0; i < s->nfirst; i++) { outs("  "); outs(s->first[i]); outs("\n"); }
    } else if (s->ntail) {
        say("What it said last:");
        for (int i = 0; i < s->ntail; i++) { outs("  "); outs(s->tail[(s->t0 + i) % NTAIL]); outs("\n"); }
    }
    if (log && log[0]) say("The whole output: %s", rel(log));
}

static void tell_built(const char *what, const struct said *s, uint64_t t0, const char *log)
{
    uint64_t ms = clock_ms() - t0;
    char w[80] = "";
    if (s && s->nwarn) ksnprintf(w, sizeof w, ", %d warning%s (see %s)", s->nwarn, s->nwarn == 1 ? "" : "s", log ? rel(log) : "the log");
    if (ms < 1000) say("Built %s in %d ms%s.", what, (int)ms, w);
    else say("Built %s in %d.%d s%s.", what, (int)(ms / 1000), (int)(ms % 1000 / 100), w);
}

/* ------------------------------------------------------------ the log */
static int open_log(const char *dir, const char *name, char *log, size_t cap)
{
    char b[PM];
    ksnprintf(b, sizeof b, "%s/build", dir);
    if (!is_dir(b) && vfs_mkdir_p(b, 0755)) ksnprintf(log, cap, "%s/%s", dir, name);      /* "build" is a file here: the log beside it */
    else ksnprintf(log, cap, "%s/%s", b, name);
    int fd = dv_open(log, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd < 0) log[0] = 0;
    return fd;
}

/* ------------------------------------------------------------ running what was built */
static int run_program(char **argv, const char *dir, const char *shown)
{
    int sig, pid;
    say("Running %s%s:", shown, run_nargs ? " with its arguments" : "");
    pid = spawn(argv, dir, 0, -1, 0);
    if (pid < 0) { say("%s could not be started: %s.", shown, kstrerror(-pid)); return 127; }
    int code = wait_for(pid, &sig);
    if (sig) say("%s was ended by signal %d%s.", shown, sig, sig == 11 ? ": it crashed (a bad memory access)" : sig == 6 ? ": it aborted" :
                 sig == 4 ? ": an instruction this computer does not take" : sig == 9 ? ": it was killed" : "");
    else say("%s ended with status %d.", shown, code);
    return code;
}

static int run_file(const char *path)
{
    static char *av[80];
    int n = 0;
    av[n++] = (char *)path;
    for (int i = 0; i < run_nargs && n < 79; i++) av[n++] = run_args[i];
    av[n] = 0;
    return run_program(av, cwd, rel(path));                 /* a program runs where the person is */
}

/* python3 FILE, npm start, cargo run ... in the project's folder (dir); dashes: "--" before ARGS */
static int run_with(const char *dir, const char *tool, const char *a1, const char *a2, int dashes, const char *shown)
{
    static char *av[84];
    int n = 0;
    av[n++] = (char *)tool;
    if (a1) av[n++] = (char *)a1;
    if (a2) av[n++] = (char *)a2;
    if (dashes && run_nargs) av[n++] = "--";
    for (int i = 0; i < run_nargs && n < 83; i++) av[n++] = run_args[i];
    av[n] = 0;
    return run_program(av, dir, shown);
}

/* the programs a build made: ELF files that may run, newer than its start (or any age: new = 0), below dir */
#define NPROG 8
static int nprog;
static char progs[NPROG][PM];
static void find_programs(const char *dir, int depth, int new_only)
{
    int e;
    struct vfs_dirent *d = kmalloc(sizeof *d);
    vfs_file *f = d ? vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &e) : 0;
    static const char *const skip[] = { ".", "..", ".git", "node_modules", "CMakeFiles", "meson-private", "meson-logs", ".cache", "dv-build-probe", 0 };
    while (f && vfs_readdir(f, d) == 1) {
        char p[PM];
        struct vfs_stat st;
        int no = 0;
        for (int i = 0; skip[i]; i++) if (!strcmp(d->name, skip[i])) no = 1;
        if (no || (size_t)ksnprintf(p, sizeof p, "%s/%s", dir, d->name) >= sizeof p || vfs_lstat(p, &st)) continue;
        if (S_ISDIR(st.mode)) { if (depth > 0) find_programs(p, depth - 1, new_only); continue; }
        if (!S_ISREG(st.mode) || !(st.mode & 0111) || (new_only && st.mtime < since) || strstr(d->name, ".so") || !is_elf(p)) continue;
        if (nprog < NPROG) strlcpy(progs[nprog++], p, PM);
    }
    if (f) vfs_close(f);
    kmfree(d);
}

/* --run after a project's build: the one program it made, or the one named like the folder */
static int run_made(const char *dir, const char *where)
{
    char w[PM];
    ksnprintf(w, sizeof w, "%s/%s", dir, where);
    if (!strcmp(where, ".") || !is_dir(w)) strlcpy(w, dir, sizeof w);
    nprog = 0;
    find_programs(w, 3, 1);
    if (!nprog) { find_programs(w, 3, 0); if (nprog == 1) say("Nothing new was made; the program that is there is the one."); }
    if (nprog > 1) {
        for (int i = 0; i < nprog; i++) if (!strcmp(base(progs[i]), base(dir))) return run_file(progs[i]);
        say("It made %d programs; dv-build does not guess which one to run:", nprog);
        for (int i = 0; i < nprog; i++) { outs("  "); outs(rel(progs[i])); outs("\n"); }
        return 2;
    }
    if (!nprog) { say("No program was made here (a library, or nothing to do), so nothing runs."); return 0; }
    return run_file(progs[0]);
}

/* ------------------------------------------------------------ C and C++ compilers */
struct cc { char path[PM]; char name[48]; int devios; };

/* gcc / g++ can make a program that runs: tried with a small one in a folder of our own; why not in why */
static int probe(const char *path, int cxx, char *why, size_t cap)
{
    char dir[PM], src[PM], bin[PM];
    struct said s;
    const char *tmp = dv_getenv("TMPDIR");
    ksnprintf(dir, sizeof dir, "%s/dv-build-probe-%d", tmp && *tmp ? tmp : "/tmp", (int)dv_syscall(NR_getuid, 0, 0, 0, 0, 0, 0));
    vfs_mkdir_p(dir, 0700);
    ksnprintf(src, sizeof src, "%s/probe.%s", dir, cxx ? "cpp" : "c");
    ksnprintf(bin, sizeof bin, "%s/probe-%s", dir, cxx ? "cxx" : "c");
    const char *text = cxx ? "#include <string>\nint main() { std::string s(\"ok\"); return s.size() == 2 ? 0 : 1; }\n"
                           : "#include <stdio.h>\nint main(void) { return puts(\"\") < 0; }\n";
    if (vfs_write_all(src, text, strlen(text))) { strlcpy(why, "no folder for a test", cap); return 0; }
    vfs_unlink(bin);
    char *av[] = { (char *)path, (char *)"-o", bin, src, 0 };
    hush = 1;
    int bad = step(av, dir, 0, -1, &s);
    hush = 0;
    if (bad) { strlcpy(why, s.nfirst ? s.first[0] : s.ntail ? s.tail[s.t0] : "it said nothing", cap); return 0; }
    char *rv[] = { bin, 0 };
    int z = dv_open("/dev/null", DV_O_WRONLY | DV_O_CLOEXEC, 0);       /* what the test prints is not ours to show */
    int sig, pid = spawn(rv, dir, 0, z, 1);
    int code = pid < 0 ? 127 : wait_for(pid, &sig);
    if (z >= 0) dv_close(z);
    if (code) { ksnprintf(why, cap, "the test program it made does not run (status %d)", code); return 0; }
    return 1;
}

/* the C (cxx: C++) compiler that works here; quiet: nothing is said about a missing one (CC and CXX for a project) */
static int pick_cc(int cxx, struct cc *c, int quiet)
{
    const char *gnu = cxx ? "g++" : "gcc", *own = cxx ? "c++" : "cc", *env = dv_getenv(cxx ? "CXX" : "CC");
    char why[240], crt[PM];
    memset(c, 0, sizeof *c);
    if (env && *env && which(env, c->path, sizeof c->path)) { ksnprintf(c->name, sizeof c->name, "%.40s (from $%s)", env, cxx ? "CXX" : "CC"); return 1; }
    if (which(gnu, c->path, sizeof c->path)) {
        if (probe(c->path, cxx, why, sizeof why)) { ksnprintf(c->name, sizeof c->name, "%s", gnu); return 1; }
        const char *w = strstr(why, "ld: ") ? strstr(why, "ld: ") + 4 : why;     /* "/usr/lib/gcc/.../bin/ld: cannot find Scrt1.o: ..." */
        say("%s is installed but cannot link a program here yet (%.160s): DeviOS's %s is used.", gnu, w, own);
    } else if (opt_verbose) say("%s is not installed (%s); DeviOS's %s is used.", gnu, how_to(gnu), own);
    if (quiet ? !which(own, c->path, sizeof c->path) : !need(own, cxx ? "C++" : "C", c->path, sizeof c->path)) return 0;
    if (!quiet && !need("musl-dev", "Linking a program with DeviOS's cc", crt, sizeof crt)) return 0;
    ksnprintf(c->name, sizeof c->name, "DeviOS's %s", own);
    c->devios = 1;
    return 1;
}

static int mentions(const char *const *files, int n, const char *word)      /* one of the sources has this word: math.h, pthread.h */
{
    for (int i = 0; i < n; i++) {
        char *t = 0;
        size_t len = 0;
        if (vfs_read_all(files[i], (void **)&t, &len, 4 << 20)) continue;
        char *z = krealloc(t, len + 1);
        if (!z) { kmfree(t); continue; }
        z[len] = 0;
        int y = strstr(z, word) != 0;
        kmfree(z);
        if (y) return 1;
    }
    return 0;
}

/* compile files (full paths) into dir/build/name, then run it with --run */
static int build_c(const char *dir, const char *const *files, int n, int cxx, const char *name, const char *what)
{
    struct cc c;
    struct said s;
    char outp[PM], log[PM], lname[200];
    static char *av[300];
    if (!pick_cc(cxx, &c, 0)) return missing ? 127 : 1;
    ksnprintf(lname, sizeof lname, "%s.log", name);
    int logfd = open_log(dir, lname, log, sizeof log);
    ksnprintf(outp, sizeof outp, "%s/build", dir);
    if (is_dir(outp)) ksnprintf(outp, sizeof outp, "%s/build/%s", dir, name);
    else ksnprintf(outp, sizeof outp, "%s/%s.out", dir, name);                  /* "build" is a file here */
    int k = 0;
    av[k++] = c.path;
    if (opt_mode == 2) { av[k++] = "-O0"; av[k++] = "-g"; }             /* DeviOS's cc too */
    else av[k++] = "-O2";
    if (!c.devios) av[k++] = "-Wall";
    size_t dl = strlen(dir);                                /* it runs in dir: the names below it, so errors say "main.c:3:" */
    av[k++] = "-o";
    av[k++] = !strncmp(outp, dir, dl) && outp[dl] == '/' ? outp + dl + 1 : outp;
    for (int i = 0; i < n && k < 280; i++) av[k++] = (char *)(!strncmp(files[i], dir, dl) && files[i][dl] == '/' ? files[i] + dl + 1 : files[i]);
    if (!cxx && mentions(files, n, "math.h")) av[k++] = "-lm";
    if (mentions(files, n, "pthread.h")) av[k++] = "-lpthread";
    av[k] = 0;
    say("%s: compiling %s with %s into %s.", what, n == 1 ? "it" : "them together", c.name, rel(outp));
    uint64_t t0 = clock_ms();
    since = clock_time() - 1;
    if (step(av, dir, 0, logfd, &s) && c.devios && s.long_double) {
        say("DeviOS's cc wants -mlong-double-64 for these headers: compiling again with it.");
        for (int i = k; i > 1; i--) av[i] = av[i - 1];
        av[1] = "-mlong-double-64";
        step(av, dir, 0, logfd, &s);
    }
    if (logfd >= 0) dv_close(logfd);
    if (s.code) { tell_failure(&s, "The compiler", log); return s.code; }
    struct vfs_stat st;
    char sz[40] = "";
    if (!vfs_stat(outp, &st)) ksnprintf(sz, sizeof sz, " (%d KB)", (int)((st.size + 1023) / 1024));
    char what2[PM + 60];
    ksnprintf(what2, sizeof what2, "%s%s", rel(outp), sz);
    tell_built(what2, &s, t0, log);
    return opt_run ? run_file(outp) : 0;
}

/* the environment of make, CMake, Meson and configure: CC and CXX when the person has not set them (gcc and g++ when they work, else
 * DeviOS's); MAKEFLAGS=--jobserver-style=pipe for GNU make 4.4 and newer, whose -j takes a named pipe (mkfifo) that DeviOS does not have */
static const char *cc_env[5];
static char cc_env_b[3][PM + 8];
static int new_make(void)
{
    char mk[PM];
    struct said s;
    if (!which("make", mk, sizeof mk)) return 0;
    char *av[] = { mk, "--version", 0 };
    hush = 1;
    int bad = step(av, 0, 0, -1, &s);
    hush = 0;
    const char *v = !bad && s.ntail ? strstr(s.tail[s.t0], "GNU Make ") : 0;
    if (!v) return 0;
    long major = kstrtol(v + 9, 0, 10), minor = strchr(v + 9, '.') ? kstrtol(strchr(v + 9, '.') + 1, 0, 10) : 0;
    return major > 4 || (major == 4 && minor >= 4);
}

static void set_cc_env(void)
{
    struct cc c;
    int n = 0;
    for (int cxx = 0; cxx < 2; cxx++) {
        if (dv_getenv(cxx ? "CXX" : "CC")) continue;
        if (!pick_cc(cxx, &c, 1)) continue;                  /* the build itself will say what is missing */
        ksnprintf(cc_env_b[n], sizeof cc_env_b[n], "%s=%s", cxx ? "CXX" : "CC", c.path);
        cc_env[n] = cc_env_b[n];
        n++;
        if (opt_verbose) say("%s for this build: %s", cxx ? "C++" : "C", c.name);
    }
    if (new_make()) {
        const char *was = dv_getenv("MAKEFLAGS");
        ksnprintf(cc_env_b[2], sizeof cc_env_b[2], "MAKEFLAGS=--jobserver-style=pipe%s%.900s", was && *was ? " " : "", was ? was : "");
        cc_env[n++] = cc_env_b[2];
    }
    cc_env[n] = 0;
}

/* ------------------------------------------------------------ projects */
static char logp[PM];
static int logfd = -1;
static uint64_t t_build;

static void begin(const char *dir)
{
    logfd = open_log(dir, "dv-build.log", logp, sizeof logp);
    t_build = clock_ms();
    since = clock_time() - 1;
}

static int finish(int code, const char *what, struct said *s)
{
    if (code) tell_failure(s, what, logp);
    return code;
}

static const char *dname(const char *dir) { const char *r = rel(dir); return strcmp(r, ".") ? r : base(dir); }     /* "." as its name */

static int p_make(const char *dir)
{
    char mk[PM], j[16];
    struct said s;
    if (!need("make", "A Makefile", mk, sizeof mk)) return 127;
    set_cc_env();
    ksnprintf(j, sizeof j, "-j%d", jobs);
    char *av[] = { mk, j, 0 };
    say("%s has a Makefile: running make with %d jobs.", dname(dir), jobs);
    begin(dir);
    if (finish(step(av, dir, cc_env, logfd, &s), "make", &s)) return s.code;
    tell_built(dname(dir), &s, t_build, logp);
    return opt_run ? run_made(dir, ".") : 0;
}

static int p_configure(const char *dir)
{
    char sh[PM], mk[PM], ar[PM];
    struct said s;
    int fresh = !has(dir, "configure");
    if (fresh && !need("autoreconf", "configure.ac without a configure script", ar, sizeof ar)) return 127;
    if (!need("bash", "A configure script", sh, sizeof sh) || !need("make", "A configure script's Makefile", mk, sizeof mk)) return 127;
    set_cc_env();
    begin(dir);
    if (fresh) {
        char *av[] = { ar, "-fi", 0 };
        say("%s has configure.ac but no configure script: making it with autoreconf.", dname(dir));
        if (finish(step(av, dir, cc_env, logfd, &s), "autoreconf", &s)) return s.code;
    }
    const char *flags = opt_mode == 2 ? "CFLAGS=-O0 -g" : opt_mode == 1 ? "CFLAGS=-O2" : 0;
    const char *env[6];
    int ne = 0;
    while (cc_env[ne]) { env[ne] = cc_env[ne]; ne++; }
    env[ne] = flags;
    env[ne + 1] = 0;
    char *av[] = { sh, "./configure", 0 };
    say("%s has a configure script: running it, then make with %d jobs.", dname(dir), jobs);
    if (finish(step(av, dir, env, logfd, &s), "configure", &s)) return s.code;
    char j[16];
    ksnprintf(j, sizeof j, "-j%d", jobs);
    char *mv[] = { mk, j, 0 };
    if (finish(step(mv, dir, env, logfd, &s), "make", &s)) return s.code;
    tell_built(dname(dir), &s, t_build, logp);
    return opt_run ? run_made(dir, ".") : 0;
}

static int p_cmake(const char *dir)
{
    char cm[PM], nj[PM], mk[PM], b[PM], cache[PM], j[16], type[48];
    struct said s;
    if (!need("cmake", "CMakeLists.txt", cm, sizeof cm)) return 127;
    int ninja = present("ninja", nj, sizeof nj);
    if (!ninja && !need("make", "CMake without ninja", mk, sizeof mk)) return 127;
    set_cc_env();
    ksnprintf(b, sizeof b, "%s/build", dir);
    ksnprintf(cache, sizeof cache, "%s/CMakeCache.txt", b);
    ksnprintf(type, sizeof type, "-DCMAKE_BUILD_TYPE=%s", opt_mode == 2 ? "Debug" : "Release");
    begin(dir);
    char *av[10];
    int k = 0;
    av[k++] = cm; av[k++] = "-S"; av[k++] = (char *)dir; av[k++] = "-B"; av[k++] = b; av[k++] = type;
    char gen[PM + 32];
    if (!is_file(cache) && ninja) { av[k++] = "-G"; av[k++] = "Ninja"; ksnprintf(gen, sizeof gen, "-DCMAKE_MAKE_PROGRAM=%s", nj); av[k++] = gen; }
    av[k] = 0;
    say("%s has CMakeLists.txt: setting it up in %s (%s, %s), then building.", dname(dir), rel(b), opt_mode == 2 ? "Debug" : "Release", is_file(cache) ? "as set up before" : ninja ? "with ninja" : "with make");
    if (finish(step(av, dir, cc_env, logfd, &s), "CMake's set-up", &s)) return s.code;
    ksnprintf(j, sizeof j, "-j%d", jobs);
    char *bv[] = { cm, "--build", b, j, 0 };
    if (finish(step(bv, dir, cc_env, logfd, &s), "The build", &s)) return s.code;
    tell_built(dname(dir), &s, t_build, logp);
    return opt_run ? run_made(dir, "build") : 0;
}

static int p_meson(const char *dir)
{
    char me[PM], nj[PM], b[PM], priv[PM], type[48];
    struct said s;
    if (!need("meson", "meson.build", me, sizeof me) || !need("ninja", "Meson", nj, sizeof nj)) return 127;
    set_cc_env();
    ksnprintf(b, sizeof b, "%s/build", dir);
    ksnprintf(priv, sizeof priv, "%s/meson-private", b);
    ksnprintf(type, sizeof type, "--buildtype=%s", opt_mode == 2 ? "debug" : "release");
    begin(dir);
    int set = is_dir(priv);
    if (!set || opt_mode) {
        char *sv[] = { me, set ? "configure" : "setup", b, type, 0 };
        say("%s has meson.build: %s %s (%s).", dname(dir), set ? "changing the set-up of" : "setting it up in", rel(b), opt_mode == 2 ? "debug" : "release");
        if (finish(step(sv, dir, cc_env, logfd, &s), "Meson's set-up", &s)) return s.code;
    }
    char *bv[] = { me, "compile", "-C", b, 0 };
    say("Building with meson compile.");
    if (finish(step(bv, dir, cc_env, logfd, &s), "The build", &s)) return s.code;
    tell_built(dname(dir), &s, t_build, logp);
    return opt_run ? run_made(dir, "build") : 0;
}

static int p_cargo(const char *dir)
{
    char ca[PM];
    struct said s;
    if (!need("cargo", "Cargo.toml", ca, sizeof ca)) return 127;
    char *av[] = { ca, "build", opt_mode == 2 ? 0 : "--release", 0 };
    say("%s is a Rust project: cargo build%s.", dname(dir), opt_mode == 2 ? "" : " --release");
    begin(dir);
    if (finish(step(av, dir, 0, logfd, &s), "cargo build", &s)) return s.code;
    tell_built(dname(dir), &s, t_build, logp);
    return opt_run ? run_with(dir, ca, "run", opt_mode == 2 ? "-q" : "--release", 1, "cargo run") : 0;
}

static int p_go(const char *dir)
{
    char go[PM], o[PM];
    struct said s;
    if (!need("go", "go.mod", go, sizeof go)) return 127;
    begin(dir);
    ksnprintf(o, sizeof o, "%s/build/%s", dir, base(dir));
    char *av[] = { go, "build", "-o", o, ".", 0 };
    say("%s is a Go module: go build into %s.", dname(dir), rel(o));
    if (finish(step(av, dir, 0, logfd, &s), "go build", &s)) return s.code;
    tell_built(rel(o), &s, t_build, logp);
    return opt_run ? run_file(o) : 0;
}

/* "NAME": inside package.json's "scripts" { ... } (a plain look, not a JSON reader) */
static int npm_script(const char *json, const char *name)
{
    const char *p = json ? strstr(json, "\"scripts\"") : 0;
    char k[64];
    if (!p || !(p = strchr(p, '{'))) return 0;
    const char *e = strchr(p, '}');
    ksnprintf(k, sizeof k, "\"%s\"", name);
    const char *f = strstr(p, k);
    return f && (!e || f < e);
}

static int p_npm(const char *dir)
{
    char no[PM], np[PM], nm[PM];
    struct said s;
    if (!need("node", "package.json", no, sizeof no) || !need("npm", "package.json", np, sizeof np)) return 127;
    char *js = slurp(dir, "package.json");
    int deps = js && (strstr(js, "\"dependencies\"") || strstr(js, "\"devDependencies\""));
    int bld = npm_script(js, "build"), start = npm_script(js, "start");
    ksnprintf(nm, sizeof nm, "%s/node_modules", dir);
    begin(dir);
    say("%s is a Node.js project.", dname(dir));
    if (deps && !is_dir(nm)) {
        char *iv[] = { np, "install", 0 };
        say("npm install brings what it needs.");
        if (finish(step(iv, dir, 0, logfd, &s), "npm install", &s)) { kmfree(js); return s.code; }
    }
    if (bld) {
        char *bv[] = { np, "run", "build", 0 };
        say("Running its build script: npm run build.");
        if (finish(step(bv, dir, 0, logfd, &s), "npm run build", &s)) { kmfree(js); return s.code; }
        tell_built(dname(dir), &s, t_build, logp);
    } else say("package.json has no build script: there is nothing to compile.");
    int code = 0;
    if (opt_run) {
        if (start) code = run_with(dir, np, "start", 0, 1, "npm start");
        else if (has(dir, "index.js")) { char f[PM]; ksnprintf(f, sizeof f, "%s/index.js", dir); code = run_with(dir, no, f, 0, 0, "node index.js"); }
        else { say("It has no start script and no index.js: say what to run, like dv-build FILE.js --run."); code = 2; }
    }
    kmfree(js);
    return code;
}

static int p_python(const char *dir)
{
    char py[PM];
    struct said s;
    if (!need("python3", "A Python project", py, sizeof py)) return 127;
    char *av[] = { py, "-m", "compileall", "-q", ".", 0 };
    say("%s is a Python project: checking that every .py file compiles (python3 -m compileall).", dname(dir));
    if (has(dir, "requirements.txt") || has(dir, "pyproject.toml") || has(dir, "setup.py"))
        say("What it needs from PyPI is not installed by dv-build: pip3 does that (pip3 comes with: %s).", how_to("pip3"));
    begin(dir);
    if (finish(step(av, dir, 0, logfd, &s), "Python", &s)) return s.code;
    tell_built(dname(dir), &s, t_build, logp);
    if (!opt_run) return 0;
    static const char *const mains[] = { "main.py", "app.py", "__main__.py", 0 };
    for (int i = 0; mains[i]; i++) if (has(dir, mains[i])) { char f[PM]; ksnprintf(f, sizeof f, "%s/%s", dir, mains[i]); return run_with(dir, py, f, 0, 0, mains[i]); }
    say("It has no main.py, app.py or __main__.py: say what to run, like dv-build FILE.py --run.");
    return 2;
}

static int is_src(const char *n, int *cxx)
{
    const char *e = strrchr(n, '.');
    if (!e || e == n) return 0;
    if (!strcmp(e, ".c")) return 1;
    if (!strcmp(e, ".cpp") || !strcmp(e, ".cc") || !strcmp(e, ".cxx") || !strcmp(e, ".C")) { *cxx = 1; return 1; }
    return 0;
}

static int p_loose(const char *dir)                 /* no build file: the folder's .c / .cpp files together */
{
    static char names[256][PM];
    static const char *files[256];
    int n = 0, cxx = 0, e;
    struct vfs_dirent *d = kmalloc(sizeof *d);
    vfs_file *f = d ? vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &e) : 0;
    while (f && n < 256 && vfs_readdir(f, d) == 1) {
        if (d->name[0] == '.' || !is_src(d->name, &cxx)) continue;
        ksnprintf(names[n], PM, "%s/%s", dir, d->name);
        if (is_file(names[n])) { files[n] = names[n]; n++; }
    }
    if (f) vfs_close(f);
    kmfree(d);
    if (!n) {
        say("Nothing to build in %s: no Makefile, CMakeLists.txt, meson.build, configure, Cargo.toml, go.mod, package.json, pyproject.toml or setup.py, and no .c or .cpp file.", rel(dir));
        return 2;
    }
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && strcmp(files[j - 1], files[j]) > 0; j--) { const char *t = files[j]; files[j] = files[j - 1]; files[j - 1] = t; }
    char name[200], what[PM + 80];
    if (n == 1) { strlcpy(name, base(files[0]), sizeof name); if (strrchr(name, '.')) *strrchr(name, '.') = 0; }
    else strlcpy(name, strcmp(dir, "/") ? base(dir) : "program", sizeof name);
    ksnprintf(what, sizeof what, "%s has no build file but %d %s file%s", dname(dir), n, cxx ? "C/C++" : "C", n == 1 ? "" : "s");
    return build_c(dir, files, n, cxx, name, what);
}

static int do_dir(const char *dir)
{
    if (has(dir, "Makefile") || has(dir, "makefile") || has(dir, "GNUmakefile")) return p_make(dir);
    if (has(dir, "CMakeLists.txt")) return p_cmake(dir);
    if (has(dir, "meson.build")) return p_meson(dir);
    if (has(dir, "configure") || has(dir, "configure.ac") || has(dir, "configure.in")) return p_configure(dir);
    if (has(dir, "Cargo.toml")) return p_cargo(dir);
    if (has(dir, "go.mod")) return p_go(dir);
    if (has(dir, "package.json")) return p_npm(dir);
    if (has(dir, "pyproject.toml") || has(dir, "setup.py") || has(dir, "main.py") || has(dir, "app.py") || has(dir, "__main__.py")) return p_python(dir);
    return p_loose(dir);
}

/* ------------------------------------------------------------ one file */
static int do_file(const char *path)
{
    static const char *const build_files[] = { "Makefile", "makefile", "GNUmakefile", "CMakeLists.txt", "meson.build", "configure", "configure.ac",
        "configure.in", "Cargo.toml", "go.mod", "package.json", "pyproject.toml", "setup.py", 0 };
    char dir[PM], name[200], t[PM], o[PM];
    struct said s;
    const char *b = base(path), *e = strrchr(b, '.');
    int cxx = 0;
    strlcpy(dir, path, sizeof dir);
    if (strrchr(dir, '/')) *(strrchr(dir, '/') + (strrchr(dir, '/') == dir)) = 0;
    for (int i = 0; build_files[i]; i++) if (!strcmp(b, build_files[i])) return do_dir(dir);
    strlcpy(name, b, sizeof name);
    if (strrchr(name, '.') && strrchr(name, '.') != name) *strrchr(name, '.') = 0;
    if (is_src(b, &cxx)) {
        const char *files[1] = { path };
        char what[PM + 40];
        ksnprintf(what, sizeof what, "%s is one %s file", rel(path), cxx ? "C++" : "C");
        return build_c(dir, files, 1, cxx, name, what);
    }
    if (e && !strcmp(e, ".py")) {
        if (!need("python3", "A .py file", t, sizeof t)) return 127;
        if (opt_run) { say("%s is Python: nothing to compile.", rel(path)); return run_with(cwd, t, path, 0, 0, rel(path)); }
        char *av[] = { t, "-m", "py_compile", (char *)path, 0 };
        say("%s is Python: checking that it compiles (python3 -m py_compile).", rel(path));
        if (step(av, dir, 0, -1, &s)) { tell_failure(&s, "Python", 0); return s.code; }
        say("It compiles. Run it with: python3 %s", rel(path));
        return 0;
    }
    if (e && (!strcmp(e, ".js") || !strcmp(e, ".mjs"))) {
        if (!need("node", "A .js file", t, sizeof t)) return 127;
        if (opt_run) { say("%s is JavaScript: nothing to compile.", rel(path)); return run_with(cwd, t, path, 0, 0, rel(path)); }
        char *av[] = { t, "--check", (char *)path, 0 };
        say("%s is JavaScript: checking it (node --check).", rel(path));
        if (step(av, dir, 0, -1, &s)) { tell_failure(&s, "node --check", 0); return s.code; }
        say("It is well-formed. Run it with: node %s", rel(path));
        return 0;
    }
    if (e && (!strcmp(e, ".go") || !strcmp(e, ".rs"))) {
        int go = !strcmp(e, ".go");
        char log[PM];
        if (!need(go ? "go" : "rustc", go ? "A .go file" : "A .rs file", t, sizeof t)) return 127;
        int fd = open_log(dir, "dv-build.log", log, sizeof log);
        ksnprintf(o, sizeof o, "%s/build/%s", dir, name);
        char *gv[] = { t, "build", "-o", o, (char *)path, 0 };
        char *rv[] = { t, opt_mode == 2 ? "-g" : "-O", "-o", o, (char *)path, 0 };
        say("%s is one %s file: compiling it into %s.", rel(path), go ? "Go" : "Rust", rel(o));
        uint64_t t0 = clock_ms();
        int code = step(go ? gv : rv, dir, 0, fd, &s);
        if (fd >= 0) dv_close(fd);
        if (code) { tell_failure(&s, go ? "go build" : "rustc", log); return code; }
        tell_built(rel(o), &s, t0, log);
        return opt_run ? run_file(o) : 0;
    }
    say("dv-build does not know how to build %s. It takes .c, .cpp, .cc, .cxx, .py, .js, .go and .rs files, and folders.", rel(path));
    return 2;
}

/* ------------------------------------------------------------ the start */
static void usage(void)
{
    outs("usage: dv-build [PATH] [--run] [--release|--debug] [--install-tools] [-v] [-- ARGS]\n"
         "  PATH             a folder (default .) or one .c .cpp .cc .cxx .py .js .go .rs file\n"
         "                   folders: Makefile, CMakeLists.txt, meson.build, configure(.ac), Cargo.toml, go.mod,\n"
         "                   package.json, pyproject.toml/setup.py; else the folder's .c/.cpp files together\n"
         "  --run            run what was built (ARGS after -- go to it)\n"
         "  --release        optimised (the default for one file: -O2)\n"
         "  --debug          no optimisation, with debug information\n"
         "  --install-tools  install a missing tool (pkg install / apk add) instead of only naming it\n"
         "  -v               show the tools' output as it comes (a terminal shows it anyway)\n"
         "Output goes to ./build (one file: build/NAME); the whole log to build/dv-build.log or build/NAME.log.\n"
         "C/C++: gcc/g++ when they can link here, else DeviOS's cc/c++. See docs/compile-on-devios.md.\n");
}

int main(int argc, char **argv)
{
    const char *target = 0;
    char abs[PM], tio[64];
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) { run_args = argv + i + 1; run_nargs = argc - i - 1; break; }
        if (!strcmp(a, "--run")) opt_run = 1;
        else if (!strcmp(a, "--release")) opt_mode = 1;
        else if (!strcmp(a, "--debug")) opt_mode = 2;
        else if (!strcmp(a, "--install-tools")) opt_install = 1;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) opt_verbose = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else if (a[0] == '-' || target) { usage(); return 2; }
        else target = a;
    }
    if (!target) target = ".";
    live = dv_syscall(NR_ioctl, 1, TCGETS, (long)tio, 0, 0, 0) == 0;
    if (dv_syscall(NR_getcwd, (long)cwd, sizeof cwd, 0, 0, 0, 0) < 0) strlcpy(cwd, "/", sizeof cwd);
    jobs = dv_ncpus();
    if (jobs > 16) jobs = 16;
    if (vfs_realpath(target, abs, sizeof abs)) { say("%s is not a path that can be read.", target); return 2; }
    if (is_dir(abs)) return do_dir(abs);
    if (is_file(abs)) return do_file(abs);
    say("There is no file or folder %s.", target);
    return 2;
}
