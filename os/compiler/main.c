/* main.c -- the compiler's driver on DeviOS.
 *
 * x86-64: /usr/bin/cc, the OS's C compiler as a 64-bit
 *   OS program, with the command line of docs/kernel-conventions.md 4:
 *
 *     cc [-O0|-O1|-O2] [-D NAME[=VAL]]... [-U NAME]... [-I DIR]...
 *        [-include FILE] -c SRC -o OUT.o
 *
 *   The gcc flags the Makefile passes (-m64 -ffreestanding -nostdlib
 *   -nostdinc -fno-* -mcmodel=small -mno-red-zone -mgeneral-regs-only -W*
 *   -std=*) are accepted and ignored, except -ffunction-sections,
 *   -fdata-sections, their -fno- forms and -f[no-]dvlayout, which take
 *   effect as in hostcc (cc.h section 7).  (cc-dwarf) -g writes DWARF debug information
 *   as hostcc's does (dwarf.c); the code stays the same. Errors go to stderr as
 *   "cc: error: file:line: message"; the exit status is 0 or 1.  The output is
 *   an ELF64 relocatable object (compiler/elf64.c), byte for byte what hostcc
 *   makes on the PC from the same source. -D, -U, -include, -I, -isystem and -idirafter go to the
 *   preprocessor exactly as hostcc passes them (repeatable, in order).  <...>
 *   includes: each -I dir, then each -isystem dir, then /usr/include (the C library, musl; not
 *   with -nostdinc or -ffreestanding, so the kernel and the toolchain never see
 *   it), then the compiler's own /usr/lib/cc/include, then each -idirafter dir.
 *   -E writes the preprocessed text (to -o, else stdout). C++: SRC ends in .cpp .cc .cxx .C .c++, or -x c++, or this
 *   program is called by a name with "++" in it (/usr/bin/c++, g++): then every source is C++ and a link gets
 *   the C++ library, /usr/lib/cc/libcxx.a, in front of -lc (so does a link with a C++ source among
 *   its files, or with -lstdc++).  <...> then looks into /usr/lib/cc/include/c++ before /usr/include.
 *   -std=c++11/14/17/20 (gnu++NN), default 20; -fno-exceptions, -fno-rtti.
 *   (cc-hosted) ordinary C with no flags: a compile against the C library (neither -nostdinc nor -ffreestanding) has
 *   long double as 8 bytes, as DeviOS's musl (-mlong-double-80 turns it off), and __STDC_HOSTED__ 1; -M, -MM, -MD,
 *   -MMD, -MF, -MT, -MQ, -MP write make's dependencies; -dumpmachine, -dumpversion, -print-prog-name=, -print-file-name=
 *   answer build scripts; -pie is taken and changes nothing; ld's strip options (-s, -S, -Wl,--strip-all ...) leave
 *   the debug information out of the program, which keeps its symbols (cc-dwarf).  docs/devtools.md, "Compiling".
 *   Built with runtime.c and rt.h (the system calls) and linked by
 *   compiler/linker.ld into a flat program at 0x01000000. */
#include "cc.h"
#include "rt.h"
#include "cc64.h"

#define CC_DEFAULT_INC "/usr/lib/cc/include"
#define CXX_LIB "/usr/lib/cc/libcxx.a"          /* C++'s library and runtime */
#ifdef CC_HAVE_OPT
extern int cc_opt_level;        /* 0, 1 or 2; the Makefile defines
                                   CC_HAVE_OPT when compiler/opt_lower.c is in the tree */
#endif
#define CC_MAX_OPTS 256

static void say(const char *a, const char *b, const char *c)
{
    rt_puts(2, "cc: ");
    if (a) rt_puts(2, a);
    if (b) rt_puts(2, b);
    if (c) rt_puts(2, c);
    rt_puts(2, "\n");
}


static char *dup_n(const char *s, unsigned long n)
{
    char *d = (char *)rt_alloc(n + 1);
    if (!d) return 0;
    rt_memcpy(d, s, n);
    d[n] = 0;
    return d;
}

static int usage(void)
{
    rt_puts(2, "usage: cc [-O0|-O1|-O2] [-D NAME[=VAL]]... [-U NAME]... [-I DIR]... [-isystem DIR]...\n"
               "          [-idirafter DIR]... [-include FILE] [-nostdinc] [-x c|c++|assembler|assembler-with-cpp]\n"
               "          [-std=c++11|14|17|20] [-fno-exceptions] [-fno-rtti]\n"
               "          -c SRC -o OUT.o          (or -E SRC [-o OUT]: the preprocessed text)\n"
               "       cc [options] FILE... [-l LIB]... [-L DIR]... [-Wl,OPT,...] [-o OUT]\n"
               "          compile each .c/.cpp/.cc/.cxx/.s/.S and link with musl (/usr/lib/crt1.o ... -lc) by ld\n"
               "       cc -M|-MM SRC...  or  -MD|-MMD [-MF FILE] [-MT TARGET] [-MP]: make's dependencies\n"
               "       c++ ...: the same, .c files are C++, too\n");
    return 1;
}

/* ------------------------------------------------------------------ */
/* the driver: `cc -c a.c` (a.o), `cc -c a.c b.c`, and linking,
 * `cc [-o prog] a.c b.o -lz` = cc -c for each source (a temporary .o in /tmp), then
 *   ld -static /usr/lib/crt1.o /usr/lib/crti.o FILES-AND-LIBS... -L/usr/lib -lc /usr/lib/crtn.o -o prog
 * (-nostartfiles: no crt files; -nodefaultlibs: no -lc; -nostdlib: neither).  -Wl,a,b and
 * -Xlinker a go to ld, as do -z X, -e SYM; -s is taken and does nothing.  cc runs itself (argv[0], or /usr/bin/cc)
 * and the ld next to it (/usr/bin/ld when it is not called cc).  Returns -1 for the one-file
 * compile, which main does in this process (with OUT defaulted to SRC's name in .o). */
#define CC_DRV_MAX 4096

static int has_suffix(const char *s, const char *suf)
{
    unsigned long a = rt_strlen(s), b = rt_strlen(suf);
    return a > b && !rt_memcmp(s + a - b, suf, b);
}

static int as_cxx;                      /* called by a C++ compiler's name */
static int cxx_ending(const char *s)
{
    static const char *const e[] = { ".cpp", ".cc", ".cxx", ".C", ".c++", ".cp", ".CPP", 0 };
    int i;
    for (i = 0; e[i]; i++) if (has_suffix(s, e[i])) return 1;
    return 0;
}
static int cxx_name(const char *s)
{
    int r = 0;
    for (; *s; s++) { if (*s == '/') r = 0; else if (s[0] == '+' && s[1] == '+') r = 1; }
    return r;
}
/* -std=c++NN, gnu++NN: the standard's year as the parser knows it; 0 = not C++, -1 = unknown */
static int cxx_std(const char *s)
{
    if (p_prefix(s, "gnu++")) s += 5; else if (p_prefix(s, "c++")) s += 3; else return 0;
    if (!rt_strcmp(s, "98") || !rt_strcmp(s, "03") || !rt_strcmp(s, "11") || !rt_strcmp(s, "0x")) return 11;
    if (!rt_strcmp(s, "14") || !rt_strcmp(s, "1y")) return 14;
    if (!rt_strcmp(s, "17") || !rt_strcmp(s, "1z")) return 17;
    if (!rt_strcmp(s, "20") || !rt_strcmp(s, "2a") || !rt_strcmp(s, "23") || !rt_strcmp(s, "2b") || !rt_strcmp(s, "26") || !rt_strcmp(s, "2c")) return 20;
    return -1;
}

/* names of C++ libraries that build files give: all of it is in CXX_LIB.  2: that asks for it */
static int cxx_libname(const char *s)
{
    if (!rt_strcmp(s, "stdc++") || !rt_strcmp(s, "c++")) return 2;
    return !rt_strcmp(s, "supc++") || !rt_strcmp(s, "stdc++fs") || !rt_strcmp(s, "c++abi") || !rt_strcmp(s, "gcc") ||
           !rt_strcmp(s, "gcc_s") || !rt_strcmp(s, "gcc_eh");
}
static int there(const char *path)
{
    int fd = rt_open(path, 0);
    if (fd < 0) return 0;
    rt_close(fd);
    return 1;
}

static int is_source(const char *s)
{
    return cxx_ending(s) || has_suffix(s, ".c") || has_suffix(s, ".s") || has_suffix(s, ".S") || has_suffix(s, ".i");
}

static int value_opt(const char *a)      /* options whose value is the next argument */
{
    static const char *const v[] = { "-o", "-I", "-isystem", "-idirafter", "-D", "-U", "-include", "-x",
                                     "-L", "-l", "-z", "-e", "-Xlinker", "-MF", "-MT", "-MQ", "-iquote", "--param", 0 };
    int i;
    for (i = 0; v[i]; i++) if (!rt_strcmp(a, v[i])) return 1;
    return 0;
}

/* (cc-hosted) the "strip" options: ld takes them as --strip-debug (cc-dwarf), the program keeps its symbols */
static int strip_opt(const char *a)
{
    return !rt_strcmp(a, "-s") || !rt_strcmp(a, "-S") || !rt_strcmp(a, "--strip-all") || !rt_strcmp(a, "--strip-debug");
}

static char *cat3(const char *a, const char *b, const char *c)
{
    unsigned long la = rt_strlen(a), lb = rt_strlen(b), lc = rt_strlen(c);
    char *d = (char *)rt_alloc(la + lb + lc + 1);
    if (!d) return 0;
    rt_memcpy(d, a, la);
    rt_memcpy(d + la, b, lb);
    rt_memcpy(d + la + lb, c, lc);
    d[la + lb + lc] = 0;
    return d;
}

static char *num_str(unsigned int n)
{
    char b[16];
    int i = 15;
    b[i] = 0;
    do { b[--i] = (char)('0' + n % 10u); n /= 10u; } while (n && i > 0);
    return dup_n(b + i, (unsigned long)(15 - i));
}

static const char *base_o(const char *src)   /* dir/x.c -> x.o */
{
    unsigned long l = rt_strlen(src), s = l, e;
    while (s > 0 && src[s - 1] != '/') s--;
    e = l;
    while (e > s && src[e - 1] != '.') e--;
    if (e > s) e--; else e = l;
    char *b = dup_n(src + s, e - s);
    return b ? cat3(b, ".o", "") : 0;
}

/* (cc-hosted) the program to run for each source: argv[0] when it has a '/', else this very program (/proc/self/exe: a
 * shell found it on PATH, perhaps not in /usr/bin), else /usr/bin/cc or c++ */
static const char *self_path(const char *a0)
{
    static char exe[1024];
    int n;
    for (n = 0; a0[n]; n++) if (a0[n] == '/') return a0;
    long l = rt_readlink("/proc/self/exe", exe, sizeof exe);
    if (l > 0 && l < (long)sizeof exe) {
        exe[l] = 0;
        if (exe[0] == '/' && (!as_cxx || cxx_name(exe))) return exe;
    }
    return as_cxx ? "/usr/bin/c++" : "/usr/bin/cc";
}

static int driver(int *pargc, char ***pargv)
{
    int argc = *pargc, i, n;
    char **argv = *pargv;
    int compile = 0, ponly = 0, nsrc = 0, nother = 0, nostart = 0, nolibs = 0, xlang = 0, md = 0, has_mf = 0;
    const char *out = 0, *src1 = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!rt_strcmp(a, "-c")) compile = 1;
        else if (!rt_strcmp(a, "-E") || !rt_strcmp(a, "-M") || !rt_strcmp(a, "-MM")) ponly = 1;
        else if (!rt_strcmp(a, "-MF")) { has_mf = 1; i++; }
        else if (!rt_strcmp(a, "-MD") || !rt_strcmp(a, "-MMD")) md = 1;
        else if (!rt_strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!rt_strcmp(a, "-x") && i + 1 < argc) { xlang = rt_strcmp(argv[i + 1], "none") != 0; i++; }
        else if (p_prefix(a, "-x") && a[2]) xlang = rt_strcmp(a + 2, "none") != 0;
        else if (value_opt(a)) i++;
        else if (a[0] == '-' && a[1]) { }
        else if (xlang || is_source(a)) { if (!src1) src1 = a; nsrc++; }
        else nother++;
    }
    if (nsrc + nother == 0) return -1;
    if (ponly && nsrc > 1) {                        /* (cc-hosted) cc -MM a.c b.c > .depend: each in turn, to stdout */
        char **pv = (char **)rt_alloc((unsigned long)(argc + 2) * sizeof(char *));
        const char *me = self_path(argv[0]);
        int np, k, r = 0;
        if (!pv) { say("out of memory", 0, 0); return 1; }
        if (out) { say("error: -o with -E, -M or -MM and more than one source", 0, 0); return 1; }
        for (k = 1; k < argc && !r; k++) {
            if (value_opt(argv[k])) { k++; continue; }
            if (argv[k][0] == '-' || !is_source(argv[k])) continue;
            np = 0;
            pv[np++] = (char *)me;
            for (i = 1; i < argc; i++) {
                if (value_opt(argv[i]) && i + 1 < argc) { pv[np++] = argv[i]; pv[np++] = argv[++i]; continue; }
                if (argv[i][0] == '-' || i == k || !is_source(argv[i])) pv[np++] = argv[i];
            }
            pv[np] = 0;
            r = rt_run(pv) != 0;
        }
        return r;
    }
    if (ponly) return -1;                           /* -E: one file, main's path */
    if (compile && nother) { say("error: -c with a file that is not a source: nothing to do for it", 0, 0); return 1; }
    if (compile && nsrc == 1) {
        if (out) return -1;
        /* cc -c dir/x.c: x.o */
        char **nv = (char **)rt_alloc((unsigned long)(argc + 3) * sizeof(char *));
        const char *o = base_o(src1);
        if (!nv || !o) { say("out of memory", 0, 0); return 1; }
        for (i = 0; i < argc; i++) nv[i] = argv[i];
        nv[argc] = "-o"; nv[argc + 1] = (char *)o; nv[argc + 2] = 0;
        *pargc = argc + 2;
        *pargv = nv;
        return -1;
    }
    if (compile && out) { say("error: -o with -c and more than one source", 0, 0); return 1; }

    /* more than one compile, or a link: run cc -c per source, then ld */
    const char *self = self_path(argv[0]);
    const char *ld = "/usr/bin/ld";
    if (has_suffix(self, "/cc")) ld = cat3(dup_n(self, rt_strlen(self) - 2), "ld", "");
    else if (has_suffix(self, "/c++") || has_suffix(self, "/g++")) ld = cat3(dup_n(self, rt_strlen(self) - 3), "ld", "");
    int cxxlink = as_cxx;
    int cap = 2 * argc + 32;                         /* ld's arguments: -Wl,a,b,c gives one per piece */
    for (i = 1; i < argc; i++) if (p_prefix(argv[i], "-Wl,")) for (n = 0; argv[i][n]; n++) cap += argv[i][n] == ',';
    char **fwd = (char **)rt_alloc((unsigned long)(argc + 12) * sizeof(char *));
    char **lda = (char **)rt_alloc((unsigned long)cap * sizeof(char *));
    char **tmps = (char **)rt_alloc((unsigned long)(argc + 1) * sizeof(char *));
    if (!fwd || !lda || !tmps || !ld) { say("out of memory", 0, 0); return 1; }
    int nf = 0, nl = 0, nt = 0, rc = 0;
    fwd[nf++] = (char *)self;
    for (i = 1; i < argc; i++) {                     /* the options every compile gets */
        const char *a = argv[i];
        if (!rt_strcmp(a, "-c") || !rt_strcmp(a, "-static") || !rt_strcmp(a, "-s") || !rt_strcmp(a, "-pthread") ||
            !rt_strcmp(a, "-pie") || !rt_strcmp(a, "-static-pie") ||     /* (cc-hosted) a static program all the same */
            !rt_strcmp(a, "-nostartfiles") || !rt_strcmp(a, "-nodefaultlibs") || !rt_strcmp(a, "-rdynamic") ||
            p_prefix(a, "-Wl,") || p_prefix(a, "-l") || p_prefix(a, "-L") || (p_prefix(a, "-z") && a[2]) ||
            (p_prefix(a, "-e") && a[2])) continue;
        if (!rt_strcmp(a, "-o") || !rt_strcmp(a, "-L") || !rt_strcmp(a, "-l") || !rt_strcmp(a, "-z") ||
            !rt_strcmp(a, "-e") || !rt_strcmp(a, "-Xlinker") || !rt_strcmp(a, "-x")) { i++; continue; }
        if (p_prefix(a, "-x")) continue;                /* -x goes with each source below */
        if (value_opt(a)) { fwd[nf++] = argv[i]; if (i + 1 < argc) fwd[nf++] = argv[++i]; continue; }
        if (a[0] == '-' && a[1]) {
            if (!rt_strcmp(a, "-shared") || !rt_strcmp(a, "-pie") || !rt_strcmp(a, "-r")) {
                say("error: ", a, ": only static programs (no shared libraries yet)");
                return 1;
            }
            fwd[nf++] = argv[i];
        }
    }
    int base = nf;
    if (!compile) {
        lda[nl++] = (char *)ld;
        lda[nl++] = "-static";
    }
    for (i = 1; i < argc; i++) {                     /* nostdlib & co. first: they decide the crt files */
        if (!rt_strcmp(argv[i], "-nostdlib")) nostart = nolibs = 1;
        else if (!rt_strcmp(argv[i], "-nostartfiles")) nostart = 1;
        else if (!rt_strcmp(argv[i], "-nodefaultlibs")) nolibs = 1;
        else if (value_opt(argv[i])) i++;
    }
    if (!compile && !nostart) {
        if (!there("/usr/lib/crt1.o")) {
            say("error: the C library is not on this computer; get it with: pkg install musl-dev", 0, 0);
            return 1;
        }
        lda[nl++] = "/usr/lib/crt1.o"; lda[nl++] = "/usr/lib/crti.o";
    }
    unsigned int pid = (unsigned int)rt_getpid();
    const char *xval = 0;                            /* the -x in force (0: by the suffix) */
    for (i = 1; i < argc && !rc; i++) {             /* the files and libraries, in order */
        const char *a = argv[i];
        if (!rt_strcmp(a, "-x") && i + 1 < argc) { xval = argv[++i]; if (!rt_strcmp(xval, "none")) xval = 0; continue; }
        if (p_prefix(a, "-x") && a[2]) { xval = a + 2; if (!rt_strcmp(xval, "none")) xval = 0; continue; }
        if (p_prefix(a, "-l")) {                       /* -lstdc++ and its like */
            int k = cxx_libname(a[2] ? a + 2 : i + 1 < argc ? argv[i + 1] : "");
            if (k) { if (k == 2) cxxlink = 1; if (!a[2]) i++; continue; }
        }
        if (!rt_strcmp(a, "-l") || !rt_strcmp(a, "-L")) { if (i + 1 < argc) { lda[nl++] = argv[i]; lda[nl++] = argv[++i]; } continue; }
        if (!rt_strcmp(a, "-z") || !rt_strcmp(a, "-e")) { if (i + 1 < argc) { lda[nl++] = argv[i]; lda[nl++] = argv[++i]; } continue; }
        if (!rt_strcmp(a, "-Xlinker")) { if (i + 1 < argc) lda[nl++] = strip_opt(argv[i + 1]) ? "--strip-debug" : argv[i + 1]; i++; continue; }
        if (strip_opt(a)) { lda[nl++] = "--strip-debug"; continue; }
        if (p_prefix(a, "-l") || p_prefix(a, "-L") || (p_prefix(a, "-z") && a[2]) || (p_prefix(a, "-e") && a[2])) { lda[nl++] = argv[i]; continue; }
        if (p_prefix(a, "-Wl,")) {                     /* -Wl,a,b: each comma-separated piece */
            char *w = dup_n(a + 4, rt_strlen(a + 4));
            char *p = w;
            if (!w) { rc = 1; break; }
            for (;;) {
                char *q = p;
                while (*q && *q != ',') q++;
                int last = !*q;
                *q = 0;
                if (*p) lda[nl++] = strip_opt(p) ? "--strip-debug" : p;
                if (last || nl >= cap - 8) break;
                p = q + 1;
            }
            continue;
        }
        if (value_opt(a)) { i++; continue; }
        if (a[0] == '-' && a[1]) continue;
        if (!(xval || is_source(a))) { lda[nl++] = argv[i]; continue; }
        /* a source: cc OPTIONS -c SRC -o OBJ */
        const char *obj = compile ? base_o(a) : cat3("/tmp/cc-", num_str(pid), cat3("-", num_str((unsigned int)nt), ".o"));
        if (!obj) { rc = 1; break; }
        nf = base;
        if (xval) { fwd[nf++] = "-x"; fwd[nf++] = (char *)xval; }
        if (xval ? !rt_strcmp(xval, "c++") : cxx_ending(a)) cxxlink = 1;
        fwd[nf++] = "-c";
        fwd[nf++] = (char *)a;
        fwd[nf++] = "-o";
        fwd[nf++] = (char *)obj;
        if (md && !has_mf && !compile) {             /* (cc-hosted) cc -MMD -o prog a.c: a.d, for a.o */
            const char *o = base_o(a);
            fwd[nf++] = "-MF"; fwd[nf++] = o ? cat3(dup_n(o, rt_strlen(o) - 2), ".d", "") : "a.d";
            fwd[nf++] = "-MT"; fwd[nf++] = (char *)(o ? o : "a.o");
        }
        fwd[nf] = 0;
        int r = rt_run(fwd);
        if (r != 0) { if (r < 0) say("error: cannot run ", self, 0); rc = 1; }
        if (!compile) { tmps[nt++] = (char *)obj; lda[nl++] = (char *)obj; }
        if (nl >= cap - 8) { say("too many arguments", 0, 0); rc = 1; }
    }
    if (!rc && !compile) {
        if (!nolibs) { lda[nl++] = "-L/usr/lib"; if (cxxlink) { lda[nl++] = CXX_LIB; lda[nl++] = "--eh-frame-hdr"; } lda[nl++] = "-lc"; }
        if (!nostart) lda[nl++] = "/usr/lib/crtn.o";
        lda[nl++] = "-o";
        lda[nl++] = (char *)(out ? out : "a.out");
        lda[nl] = 0;
        int r = rt_run(lda);
        if (r != 0) { if (r < 0) say("error: cannot run ", ld, 0); rc = 1; }
    }
    for (i = 0; i < nt; i++) rt_unlink(tmps[i]);
    return rc;
}

static int write_out(const char *out, const void *img, unsigned long size)
{
    if (!out || (out[0] == '-' && !out[1])) return rt_write(1, img, size) == (long)size ? 0 : -1;
    return rt_write_all(out, img, size);
}

static int fail(void)
{
    if (cc_errmsg[0]) rt_puts(2, cc_errmsg);
    return 1;
}

/* (fleetbuild) -fdv-trace=FILE: one line for each file the compile reads ("+ PATH") or looks for and does not find
 * ("- PATH"), as the paths were opened;
 * An older cc takes the option as one more -f and writes nothing, which the helper takes as "not checked". */
extern void (*pp_trace)(const char *path, int found);     /* pp.c (lex.h) */
static int trace_fd = -1;

/* (cc-hosted) make's dependencies, as gcc writes them: -M / -MM (instead of the preprocessed text), -MD / -MMD (beside
 * the object: -MF FILE, else OUT with .d for .o), -MT / -MQ (the target, else OUT, else SRC's name in .o), -MP (an
 * empty rule for each header).  -MM and -MMD leave out the headers found in a system folder (-isystem, -idirafter,
 * /usr/include, the compiler's own).  The list is every file the preprocessor read, in the order it read them. */
#define DEP_MAX 4096
static const char *dep_files[DEP_MAX];
static int dep_n, dep_on, dep_user_only;
static const char *dep_sys[64];
static int dep_nsys;
static void dep_sys_add(const char *d) { if (dep_nsys < 64) dep_sys[dep_nsys++] = d; }
static int dep_is_sys(const char *p)
{
    int i;
    for (i = 0; i < dep_nsys; i++) {
        unsigned long n = rt_strlen(dep_sys[i]);
        while (n > 1 && dep_sys[i][n - 1] == '/') n--;
        if (!rt_memcmp(p, dep_sys[i], n) && p[n] == '/') return 1;
    }
    return 0;
}
static void dep_add(const char *path)
{
    int i;
    if (path[0] == '.' && path[1] == '/' && path[2]) path += 2;
    if (dep_user_only && dep_n > 0 && dep_is_sys(path)) return;
    for (i = 0; i < dep_n; i++) if (!rt_strcmp(dep_files[i], path)) return;
    if (dep_n < DEP_MAX) dep_files[dep_n++] = dup_n(path, rt_strlen(path));
}
static void trace_line(const char *path, int found)
{
    if (dep_on && found) dep_add(path);
    if (trace_fd < 0) return;
    rt_puts(trace_fd, found ? "+ " : "- ");
    rt_puts(trace_fd, path);
    rt_puts(trace_fd, "\n");
}
typedef struct { char *d; unsigned long n, cap; } DepBuf;
static void db_put(DepBuf *b, const char *s, unsigned long n)
{
    if (b->n + n + 1 > b->cap) {
        unsigned long c = b->cap ? b->cap * 2 : 4096;
        while (c < b->n + n + 1) c *= 2;
        char *d = (char *)rt_alloc(c);
        if (!d) return;
        if (b->n) rt_memcpy(d, b->d, b->n);
        b->d = d; b->cap = c;
    }
    rt_memcpy(b->d + b->n, s, n);
    b->n += n;
}
static void db_s(DepBuf *b, const char *s) { db_put(b, s, rt_strlen(s)); }
static void db_name(DepBuf *b, const char *s, int quote_dollar)     /* make's escapes for a file name */
{
    for (; *s; s++) {
        if (*s == ' ' || *s == '\t' || *s == '#') db_put(b, "\\", 1);
        if (*s == '$' && quote_dollar) db_put(b, "$", 1);
        db_put(b, s, 1);
    }
}
/* targets: "T1 T2" from -MT (as given) and -MQ (with $ doubled), in order; 0 = none given */
static int dep_write(const char *file, const char *const *tg, const int *tq, int ntg, const char *deftg, int phony)
{
    DepBuf b; b.d = 0; b.n = 0; b.cap = 0;
    int i;
    unsigned long col;
    if (ntg) for (i = 0; i < ntg; i++) { if (i) db_s(&b, " "); if (tq[i]) db_name(&b, tg[i], 1); else db_s(&b, tg[i]); }
    else db_name(&b, deftg, 1);
    db_s(&b, ":");
    col = b.n;
    for (i = 0; i < dep_n; i++) {
        unsigned long l = rt_strlen(dep_files[i]);
        if (col + l + 1 > 76 && i) { db_s(&b, " \\\n "); col = 1; }
        db_s(&b, " ");
        db_name(&b, dep_files[i], 1);
        col += l + 1;
    }
    db_s(&b, "\n");
    if (phony) for (i = 1; i < dep_n; i++) { db_s(&b, "\n"); db_name(&b, dep_files[i], 1); db_s(&b, ":\n"); }
    if (!b.d) return -1;
    return write_out(file, b.d, b.n);
}

int main(int argc, char **argv)
{
    const char *src = 0, *out = 0;
    int compile = 0, ponly = 0, nostdinc = 0, freestanding = 0, i;
    int ldbl80 = 0;         /* (cc-hosted) -mlong-double-80/-128: no 8-byte long double by default */
    int deps = 0, depuser = 0, depphony = 0, ntg = 0;      /* (cc-hosted) -M/-MD (1 only, 2 beside), -MM/-MMD, -MP */
    const char *depfile = 0;
    const char *tg[16];
    int tq[16];
    int lang = -1;          /* -x: 0 C, 1 assembler, 2 assembler-with-cpp, 3 C++; else from SRC's suffix */
    int cxxstd = 0;
    as_cxx = argc > 0 && cxx_name(argv[0]);
    for (i = 1; i < argc; i++) if (p_prefix(argv[i], "--std=")) argv[i]++;
    i = driver(&argc, &argv);                        /* several files, or a link */
    if (i >= 0) return i;
    cc_pp_reset_options();
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!rt_strcmp(a, "-c")) compile = 1;
        else if (!rt_strcmp(a, "-E")) ponly = 1;
        else if (!rt_strcmp(a, "-o")) { if (++i >= argc) return usage(); out = argv[i]; }
        /* (cc-hosted) dependencies for make */
        else if (!rt_strcmp(a, "-M") || !rt_strcmp(a, "-MM")) { ponly = 1; deps = 1; depuser = a[2] == 'M'; }
        else if (!rt_strcmp(a, "-MD") || !rt_strcmp(a, "-MMD")) { if (deps != 1) deps = 2; depuser = a[2] == 'M'; }
        else if (p_prefix(a, "-Wp,-MD,") || p_prefix(a, "-Wp,-MMD,")) {
            if (deps != 1) deps = 2;
            depuser = a[5] == 'M';
            depfile = a + (depuser ? 9 : 8);
        }
        else if (!rt_strcmp(a, "-MF")) { if (++i >= argc) return usage(); depfile = argv[i]; }
        else if (!rt_strcmp(a, "-MT") || !rt_strcmp(a, "-MQ")) {
            if (++i >= argc) return usage();
            if (ntg < 16) { tq[ntg] = a[2] == 'Q'; tg[ntg++] = argv[i]; }
        }
        else if (!rt_strcmp(a, "-MP")) depphony = 1;
        else if (!rt_strcmp(a, "-MG")) { }
        /* (cc-hosted) what build scripts ask a compiler */
        else if (!rt_strcmp(a, "-dumpmachine")) { rt_puts(1, "x86_64-linux-musl\n"); return 0; }
        else if (!rt_strcmp(a, "-dumpversion") || !rt_strcmp(a, "-dumpfullversion")) { rt_puts(1, "1.0\n"); return 0; }
        else if (p_prefix(a, "-print-prog-name=")) {
            const char *p = cat3("/usr/bin/", a + 17, "");
            rt_puts(1, p && there(p) ? p : a + 17);
            rt_puts(1, "\n");
            return 0;
        }
        else if (p_prefix(a, "-print-file-name=")) {
            const char *p = cat3("/usr/lib/", a + 17, "");
            rt_puts(1, p && there(p) ? p : a + 17);
            rt_puts(1, "\n");
            return 0;
        }
        else if (!rt_strcmp(a, "-iquote")) { if (++i >= argc) return usage(); cc_pp_option('I', argv[i]); }
        else if (p_prefix(a, "-O")) {
#ifdef CC_HAVE_OPT
            cc_opt_level = (a[2] == '0') ? 0 : (a[2] == '2' || a[2] == '3') ? 2 : 1;
#endif
        }
        /* the preprocessor options go to pp.c as hostcc passes them:
         * every -I in order, then every -isystem, then (unless -nostdinc/-ffreestanding)
         * /usr/include, the C library's headers (musl), then the compiler's own, then
         * each -idirafter */
        else if (!rt_strcmp(a, "-I") || !rt_strcmp(a, "-isystem") || !rt_strcmp(a, "-idirafter") ||
                 !rt_strcmp(a, "-D") || !rt_strcmp(a, "-U") || !rt_strcmp(a, "-include")) {
            if (++i >= argc) return usage();
            cc_pp_option(a[1] == 'I' ? 'I' : a[2] == 's' ? 'S' : a[2] == 'd' ? 'A' : a[2] == 'n' ? 'i' : a[1],
                         argv[i]);
            if (a[1] == 'i' && (a[2] == 's' || a[2] == 'd')) dep_sys_add(argv[i]);
        }
        else if (p_prefix(a, "-I")) cc_pp_option('I', a + 2);
        else if (p_prefix(a, "-D")) cc_pp_option('D', a + 2);
        else if (p_prefix(a, "-U")) cc_pp_option('U', a + 2);
        else if (!rt_strcmp(a, "-nostdinc")) nostdinc = 1;
        else if (!rt_strcmp(a, "-ffreestanding")) freestanding = 1;
        else if (!rt_strcmp(a, "-x") || (p_prefix(a, "-x") && a[2])) {
            const char *l = a[2] ? a + 2 : (++i < argc ? argv[i] : "");
            if (!rt_strcmp(l, "c")) lang = 0;
            else if (!rt_strcmp(l, "c++")) lang = 3;
            else if (!rt_strcmp(l, "assembler")) lang = 1;
            else if (!rt_strcmp(l, "assembler-with-cpp")) lang = 2;
            else if (!rt_strcmp(l, "none")) lang = -1;
            else { say("unsupported language '", l, "'"); return usage(); }
        }
        else if (!rt_strcmp(a, "--version")) {
            rt_puts(1, "DeviOS cc (x86-64, ELF64 objects)\n");
            return 0;
        }
        else if (!rt_strcmp(a, "-v")) rt_puts(2, "DeviOS cc (x86-64, ELF64 objects)\n");   /* goes on, as gcc -v */
        /* floating point: long double as double; no SSE (the kernel's flags) */
        else if (!rt_strcmp(a, "-mlong-double-64")) { cc_ldbl64 = 1; ldbl80 = 0; }
        else if (!rt_strcmp(a, "-mlong-double-80") || !rt_strcmp(a, "-mlong-double-128")) { cc_ldbl64 = 0; ldbl80 = 1; }
        else if (!rt_strcmp(a, "-mgeneral-regs-only") || !rt_strcmp(a, "-mno-sse") || !rt_strcmp(a, "-mno-sse2")) cc_no_sse = 1;
        else if (!rt_strcmp(a, "-ffunction-sections")) cc_func_sections = 1;   /* cc.h section 7 */
        else if (!rt_strcmp(a, "-fno-function-sections")) cc_func_sections = 0;
        else if (!rt_strcmp(a, "-fdata-sections")) cc_data_sections = 1;
        else if (!rt_strcmp(a, "-fno-data-sections")) cc_data_sections = 0;
        else if (p_prefix(a, "-fdv-trace=")) {
            trace_fd = rt_open(a + 11, RT_O_WRITE);
            if (trace_fd >= 0) pp_trace = trace_line;
        }
        else if (!rt_strcmp(a, "-fdvlayout")) cc_dvlayout = 1;
        else if (!rt_strcmp(a, "-fno-dvlayout")) cc_dvlayout = -1;
        else if (!rt_strcmp(a, "-fno-exceptions")) cc_cxx_noexc = 1;
        else if (!rt_strcmp(a, "-fexceptions")) { cc_cxx_noexc = 0; cc_unwind = 1; }      /* C too: exceptions pass through */
        else if (!rt_strcmp(a, "-fno-rtti")) cc_cxx_nortti = 1;
        else if (!rt_strcmp(a, "-frtti")) cc_cxx_nortti = 0;
        else if (cc_g_option(a) >= 0) cc_debug = cc_g_option(a);     /* (cc-dwarf) -g: DWARF */
        else if (p_prefix(a, "-std=") && cxx_std(a + 5)) {
            cxxstd = cxx_std(a + 5);
            if (cxxstd < 0) { say("unknown language standard '", a + 5, "'"); return usage(); }
        }
        else if (!rt_strcmp(a, "--param")) { if (++i >= argc) return usage(); }
        else if (!rt_strcmp(a, "-ansi") || !rt_strcmp(a, "-P") || !rt_strcmp(a, "-C") || p_prefix(a, "--param=") ||
                 !rt_strcmp(a, "-trigraphs") || p_prefix(a, "-save-temps") || !rt_strcmp(a, "-shared-libgcc") ||
                 !rt_strcmp(a, "-pie") || !rt_strcmp(a, "-static-pie") ||
                 !rt_strcmp(a, "-pedantic-errors") || p_prefix(a, "-static-lib")) { }
        else if (p_prefix(a, "-m") || p_prefix(a, "-f") || p_prefix(a, "-W") || p_prefix(a, "-std=") ||
                 p_prefix(a, "-g") || !rt_strcmp(a, "-w") || !rt_strcmp(a, "-nostdlib") ||
                 !rt_strcmp(a, "-pipe") || !rt_strcmp(a, "-pedantic") || !rt_strcmp(a, "-static") ||
                 !rt_strcmp(a, "-pthread") ||
                 !rt_strcmp(a, "-no-pie")) { }
        else if (a[0] == '-' && a[1]) { say("unknown option '", a, "'"); return usage(); }
        else if (!src) src = a;
        else { say("more than one source file", 0, 0); return usage(); }
    }
    if (!src) {                                      /* (cc-hosted) cc -v alone: the version, as gcc */
        for (i = 1; i < argc; i++) if (!rt_strcmp(argv[i], "-v")) return 0;
        return usage();
    }
    if (!ponly && (!compile || !out)) return usage();
    /* x.s is assembly, x.S assembly to preprocess first */
    unsigned long srclen = rt_strlen(src);
    if (lang < 0) lang = (srclen > 2 && src[srclen - 2] == '.' && src[srclen - 1] == 's') ? 1 :
                         (srclen > 2 && src[srclen - 2] == '.' && src[srclen - 1] == 'S') ? 2 :
                         (cxx_ending(src) || (as_cxx && !has_suffix(src, ".i") && !has_suffix(src, ".h"))) ? 3 : 0;
    if (lang == 3) cc_pp_option('S', CC_DEFAULT_INC "/c++");             /* after the -isystem dirs */
    if (!nostdinc && !freestanding) cc_pp_option('S', "/usr/include");
    /* (cc-hosted) a program against the C library (not -nostdinc, not -ffreestanding: the OS's own programs and the
     * ports have one of them): long double is 8 bytes, as DeviOS's musl has it (ports/musl), and __STDC_HOSTED__ is 1,
     * so <math.h> and the rest compile with no flags.  -mlong-double-80 turns the first off. */
    if (!nostdinc && !freestanding) {
        cc_hosted = 1;
        if (!ldbl80) cc_ldbl64 = 1;
    }
    dep_sys_add("/usr/include");
    dep_sys_add(CC_DEFAULT_INC);
    if (lang == 3) {                                 /* a C++ source: 8-byte long double, as musl on DeviOS has it */
        cc_cxx = cxxstd ? cxxstd : 20;
        cc_ldbl64 = 1;
        lang = 0;
    }
    if (lang == 2) cc_pp_option('D', "__ASSEMBLER__=1");

    if (deps) { dep_on = 1; dep_user_only = depuser; pp_trace = trace_line; }
    const char *depout = 0, *deftg = 0;             /* (cc-hosted) where the dependencies go, and their target */
    if (deps == 1) { depout = depfile ? depfile : out; deftg = base_o(src); }
    else if (deps == 2) {
        unsigned long ol = rt_strlen(out ? out : "");
        depout = depfile ? depfile : !out ? "a.d" : has_suffix(out, ".o") ? cat3(dup_n(out, ol - 2), ".d", "") : cat3(out, ".d", "");
        deftg = out ? out : base_o(src);
    }

    char *text = 0;
    unsigned long len = 0;
    if (rt_read_all(src, &text, &len)) { if (pp_trace) pp_trace(src, 0); say("error: cannot open '", src, "'"); return 1; }
    if (pp_trace) pp_trace(src, 1);
    else if (deps) dep_add(src);

    /* "..." includes: SRC's directory */
    unsigned long sl = rt_strlen(src), cut = sl;
    while (cut > 0 && src[cut - 1] != '/') cut--;
    char *dir;
    if (cut == 0) dir = dup_n(".", 1);
    else if (cut == 1) dir = dup_n("/", 1);
    else dir = dup_n(src, cut - 1);
    if (!dir) { say("out of memory", 0, 0); return 1; }

    cc_builtin_inc = CC_DEFAULT_INC;
    cc_src_inc = dir;
    cc_src_name = src;
    if (cc_debug) {                                  /* (cc-dwarf) DW_AT_comp_dir: the working directory */
        static char cwd[4096];
        long l = rt_readlink("/proc/self/cwd", cwd, sizeof cwd);
        if (l > 0 && l < (long)sizeof cwd) { cwd[l] = 0; cc_comp_dir = cwd; }
    }

    if (lang) {
        /* assembly: the AT&T assembler (gas.c) */
        uint32_t n = (uint32_t)len;
        if (lang == 2) {
            cc_pp_asm = 1;
            text = cc_preprocess(text, &n);
            if (cc_nerrors) return fail();
        }
        if (deps == 1) return dep_write(depout, tg, tq, ntg, deftg, depphony) ? (say("error: cannot write '", depout ? depout : "-", "'"), 1) : 0;
        if (ponly) return write_out(out, text, n) ? (say("error: cannot write output", 0, 0), 1) : 0;
        obj_reset(src);
        gas_begin(0);
        uint32_t size = 0;
        uint8_t *img = 0;
        if (gas_unit(text, n, src, 1) == 0 && !cc_nerrors) img = obj_write(&size);
        if (!img || cc_nerrors) {
            if (!cc_errmsg[0]) say("error: ", src, ": assembly failed");
            return fail();
        }
        if (write_out(out, img, size)) { say("error: cannot write '", out, "'"); return 1; }
        if (deps == 2 && dep_write(depout, tg, tq, ntg, deftg, depphony)) { say("error: cannot write '", depout, "'"); return 1; }
        return 0;
    }

    if (ponly) {
        uint32_t n = 0;
        char *txt = cc_preprocess(text, &n);
        if (cc_nerrors) return fail();
        if (deps == 1) return dep_write(depout, tg, tq, ntg, deftg, depphony) ? (say("error: cannot write '", depout ? depout : "-", "'"), 1) : 0;
        if (write_out(out, txt, n)) { say("error: cannot write output", 0, 0); return 1; }
        return 0;
    }

    Token *toks = 0;
    int ntok = 0;
    if (lex(text, &toks, &ntok) != 0 || cc_nerrors) {
        if (!cc_errmsg[0]) say("error: ", src, ": preprocessing failed");
        return fail();
    }
    Node *prog = parse(toks, ntok);
    if (!prog || cc_nerrors) {
        if (!cc_errmsg[0]) say("error: ", src, ": parse failed");
        return fail();
    }
    uint32_t size = 0;
    uint8_t *img = codegen_obj(prog, &size);
    if (!img || cc_nerrors) {
        if (!cc_errmsg[0]) say("error: ", src, ": code generation failed");
        return fail();
    }
    if (write_out(out, img, size)) { say("error: cannot write '", out, "'"); return 1; }
    if (deps == 2 && dep_write(depout, tg, tq, ntg, deftg, depphony)) { say("error: cannot write '", depout, "'"); return 1; }
    return 0;
}
