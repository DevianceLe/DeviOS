/* hostcc.c -- the compiler's host driver (command line).
 *
 *   hostcc [-O0|-O1|-O2|-Os] [-D NAME[=VAL]]... [-U NAME]... [-I DIR]...
 *          [-include FILE] -c SRC -o OUT.o        x86-64 ELF64 relocatable
 *   hostcc -E [the same flags] SRC [-o OUT]       preprocessed text (stdout) C++: SRC ends in .cpp
 *   .cc .cxx .C .c++, or -x c++, or this program's name has "c++" in it; -std=c++11/14/17/20
 *   (gnu++NN), default 20; -fno-exceptions, -fno-rtti
 *
 * This is the `cc` command line of docs/kernel-conventions.md section 4:
 *   - -D/-U/-include in command-line order; -I dirs are searched in order
 *     (after the including file's own dir for "..."), then the compiler's
 *     include dir (compiler/include, found next to this binary, or
 *     $DEVIOS_CC_INCLUDE/include) and the dir itself.
 *   - the gcc flags the Makefile passes are accepted and ignored: -m64
 *     -ffreestanding -nostdlib -nostdinc -fno-* -mcmodel=* -mno-* -mgeneral-
 *     regs-only -W* -std=* -pipe and the like.
 *   - (cc-dwarf) -g (-g2, -g3, -ggdb, -gdwarf-4 ...) writes DWARF 4 debug information, -g1 only the
 *     lines and the functions, -g0 none (dwarf.c); the code is the same.
 *   - -ffunction-sections, -fdata-sections (and their -fno-
 *     forms) take effect, as gcc's do; -fdvlayout / -fno-dvlayout force the
 *     .note.dvlayout section on / off (default: on with -ffunction-sections).
 *     cc.h section 7, x64.c's header.
 *   - the output is always an x86-64 object: -c is required; -m64 may stand there too.
 * Errors go to stderr as "<file>:<line>: error: <message>" and the exit
 * status is 1.  __DATE__ / __TIME__ come from $SOURCE_DATE_EPOCH if set (as
 * gcc does), else from the clock.  Built natively with gcc against
 * host_runtime.c; this is the only compiler file that uses the C library. */
#include "cc.h"
#include "cc64.h"
/* the -O level; the opt_lower.c defines it (this weak one is for a build
 * without the optimizer).  Before the C library's headers: without __GNUC__
 * they define __attribute__ away. */
__attribute__((weak)) int cc_opt_level;
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>

static const char *usage_text =
    "usage: hostcc [-O0|-O1|-O2|-Os] [-g] [-D NAME[=VAL]] [-U NAME] [-I DIR] [-include FILE] -c SRC -o OUT.o\n"
    "       hostcc -E [flags] SRC [-o OUT]     preprocess only\n";

static void usage(void)
{
    fputs(usage_text, stderr);
    exit(2);
}

static void fail(void)
{
    if (cc_errmsg[0]) fputs(cc_errmsg, stderr);
    exit(1);
}

/* A compile needs a few hundred MiB at most.  Cap the address space and CPU
 * time so a compiler bug that loops or allocates without bound fails fast with
 * a crash instead of eating the host's memory (lowered only, never raised). */
static void limit_self(void)
{
    struct rlimit r;
    if (getrlimit(RLIMIT_AS, &r) == 0 && (r.rlim_cur == RLIM_INFINITY || r.rlim_cur > (4UL << 30))) {
        r.rlim_cur = 4UL << 30;
        setrlimit(RLIMIT_AS, &r);
    }
    if (getrlimit(RLIMIT_CPU, &r) == 0 && (r.rlim_cur == RLIM_INFINITY || r.rlim_cur > 300)) {
        r.rlim_cur = 300;
        setrlimit(RLIMIT_CPU, &r);
    }
}

static int readable(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

/* the compiler's own include dir: next to this binary (compiler/include for
 * compiler/hostcc), or $DEVIOS_CC_INCLUDE, else "compiler" (the tree root) */
static const char *builtin_dir(void)
{
    const char *env = getenv("DEVIOS_CC_INCLUDE");
    if (!env || !*env) env = getenv("DEVIANCE_CC_INCLUDE");   /* the name before DeviOS, for a release; keep */
    if (env && *env) return env;
    static char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 32);
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            char probe[4200];
            snprintf(probe, sizeof probe, "%s/include/stddef.h", exe);
            if (readable(probe)) return exe;
        }
    }
    return "compiler";
}

/* "Mmm dd yyyy" and "hh:mm:ss" for __DATE__ / __TIME__ */
static void set_date(void)
{
    static const char *mon[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    static char d[32], t[32];
    time_t now;
    const char *sde = getenv("SOURCE_DATE_EPOCH");
    struct tm tmv;
    if (sde && *sde) { now = (time_t)strtoll(sde, 0, 10); gmtime_r(&now, &tmv); }
    else { now = time(0); localtime_r(&now, &tmv); }
    snprintf(d, sizeof d, "%s %2d %04d", mon[tmv.tm_mon % 12], tmv.tm_mday, tmv.tm_year + 1900);
    snprintf(t, sizeof t, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    cc_date = d;
    cc_time = t;
}

/* -std=c++NN, gnu++NN: the standard's year; 0 = not C++ */
static int cxx_std(const char *s)
{
    static const struct { const char *n; int y; } std[] = {
        { "98", 11 }, { "03", 11 }, { "11", 11 }, { "0x", 11 }, { "14", 14 }, { "1y", 14 }, { "17", 17 }, { "1z", 17 },
        { "20", 20 }, { "2a", 20 }, { "23", 20 }, { "2b", 20 }, { "26", 20 }, { "2c", 20 } };
    if (!strncmp(s, "gnu++", 5) || !strncmp(s, "c++", 3)) {
        s = strchr(s, '+') + 2;
        for (size_t i = 0; i < sizeof std / sizeof std[0]; i++) if (!strcmp(s, std[i].n)) return std[i].y;
        return -1;
    }
    return 0;
}
static int cxx_ending(const char *p)
{
    static const char *const e[] = { ".cpp", ".cc", ".cxx", ".C", ".c++", ".cp", ".CPP" };
    const char *d = strrchr(p, '.');
    if (d) for (size_t i = 0; i < sizeof e / sizeof e[0]; i++) if (!strcmp(d, e[i])) return 1;
    return 0;
}

/* gcc flags that only matter to gcc */
static int ignored_flag(const char *a)
{
    if (!strncmp(a, "-f", 2) || !strncmp(a, "-W", 2) || !strncmp(a, "-std=", 5)) return 1;
    if (!strncmp(a, "-mcmodel=", 9) || !strncmp(a, "-mno-", 5) || !strcmp(a, "-mgeneral-regs-only")) return 1;
    if (!strncmp(a, "-march=", 7) || !strncmp(a, "-mtune=", 7)) return 1;
    if (!strcmp(a, "-nostdlib") || !strcmp(a, "-ffreestanding")) return 1;
    if (!strcmp(a, "-g") || !strncmp(a, "-g", 2) || !strcmp(a, "-pipe") || !strcmp(a, "-w")) return 1;
    if (!strcmp(a, "-pedantic") || !strcmp(a, "-static") || !strcmp(a, "-no-pie")) return 1;
    return 0;
}

int main(int argc, char **argv)
{
    limit_self();
    int objonly = 0, ponly = 0, nostdinc = 0;
    int lang = -1;          /* -x: 0 C, 1 assembler, 2 assembler-with-cpp, 3 C++ */
    int cxxstd = 0, iscxx = 0;
    {
        const char *me = strrchr(argv[0], '/');
        iscxx = strstr(me ? me + 1 : argv[0], "++") != 0;
    }
    const char *src_path = 0, *out_path = 0;
    cc_pp_reset_options();
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-m64")) { /* the only target */ }
        else if (!strcmp(a, "-c")) objonly = 1;
        else if (!strcmp(a, "-E")) ponly = 1;
        else if (!strcmp(a, "-o") && i + 1 < argc) out_path = argv[++i];
        else if (!strcmp(a, "-O0")) cc_opt_level = 0;
        else if (!strcmp(a, "-O2") || !strcmp(a, "-O3")) cc_opt_level = 2;
        else if (!strncmp(a, "-O", 2)) cc_opt_level = 1;          /* -O -O1 -Os -Oz -Og (the mapping) */
        else if (!strcmp(a, "-I") && i + 1 < argc) cc_pp_option('I', argv[++i]);
        else if (!strncmp(a, "-I", 2)) cc_pp_option('I', a + 2);
        else if (!strcmp(a, "-isystem") && i + 1 < argc) cc_pp_option('S', argv[++i]);   /* after every -I */
        else if (!strcmp(a, "-idirafter") && i + 1 < argc) cc_pp_option('A', argv[++i]);
        else if (!strcmp(a, "-nostdinc")) nostdinc = 1;
        else if (!strcmp(a, "-D") && i + 1 < argc) cc_pp_option('D', argv[++i]);
        else if (!strncmp(a, "-D", 2)) cc_pp_option('D', a + 2);
        else if (!strcmp(a, "-U") && i + 1 < argc) cc_pp_option('U', argv[++i]);
        else if (!strncmp(a, "-U", 2)) cc_pp_option('U', a + 2);
        else if (!strcmp(a, "-include") && i + 1 < argc) cc_pp_option('i', argv[++i]);
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { fputs(usage_text, stdout); return 0; }
        else if ((!strcmp(a, "-x") && i + 1 < argc) || (!strncmp(a, "-x", 2) && a[2])) {
            const char *l = a[2] ? a + 2 : argv[++i];
            if (!strcmp(l, "c")) lang = 0;
            else if (!strcmp(l, "assembler")) lang = 1;
            else if (!strcmp(l, "assembler-with-cpp")) lang = 2;
            else if (!strcmp(l, "c++")) lang = 3;
            else if (!strcmp(l, "none")) lang = -1;
            else { fprintf(stderr, "hostcc: unsupported language '%s'\n", l); usage(); }
        }
        /* floating point: long double as double; no SSE (the kernel's flags) */
        else if (!strcmp(a, "-mlong-double-64")) cc_ldbl64 = 1;
        else if (!strcmp(a, "-mgeneral-regs-only") || !strcmp(a, "-mno-sse") || !strcmp(a, "-mno-sse2")) cc_no_sse = 1;
        else if (!strcmp(a, "-ffunction-sections")) cc_func_sections = 1;      /* cc.h section 7 */
        else if (!strcmp(a, "-fno-function-sections")) cc_func_sections = 0;
        else if (!strcmp(a, "-fdata-sections")) cc_data_sections = 1;
        else if (!strcmp(a, "-fno-data-sections")) cc_data_sections = 0;
        else if (!strcmp(a, "-fdvlayout")) cc_dvlayout = 1;
        else if (!strcmp(a, "-fno-dvlayout")) cc_dvlayout = -1;
        else if (!strcmp(a, "-fno-exceptions")) cc_cxx_noexc = 1;
        else if (!strcmp(a, "-fexceptions")) { cc_cxx_noexc = 0; cc_unwind = 1; }      /* C too: exceptions pass through */
        else if (!strcmp(a, "-fno-rtti")) cc_cxx_nortti = 1;
        else if (!strcmp(a, "-frtti")) cc_cxx_nortti = 0;
        else if (cc_g_option(a) >= 0) cc_debug = cc_g_option(a);       /* (cc-dwarf) */
        else if (!strncmp(a, "-std=", 5) && cxx_std(a + 5)) {
            cxxstd = cxx_std(a + 5);
            if (cxxstd < 0) { fprintf(stderr, "hostcc: unknown language standard '%s'\n", a + 5); return 1; }
        }
        else if (ignored_flag(a)) { /* gcc only */ }
        else if (a[0] == '-' && a[1]) { fprintf(stderr, "hostcc: unknown option '%s'\n", a); usage(); }
        else if (!src_path) src_path = a;
        else { fprintf(stderr, "hostcc: more than one source file\n"); usage(); }
    }
    /* like gcc on the PC: the C library's headers after the compiler's own
     * (never reached by the kernel, whose includes all resolve earlier) */
    if (!nostdinc) cc_pp_option('A', "/usr/include");
    if (!src_path || (!out_path && !ponly)) usage();
    /* x.s is assembly, x.S assembly to preprocess first */
    if (lang < 0) {
        size_t sl = strlen(src_path);
        lang = (sl > 2 && src_path[sl - 2] == '.' && src_path[sl - 1] == 's') ? 1 :
               (sl > 2 && src_path[sl - 2] == '.' && src_path[sl - 1] == 'S') ? 2 :
               (cxx_ending(src_path) || (iscxx && strcmp(src_path + (sl > 2 ? sl - 2 : 0), ".h"))) ? 3 : 0;
    }
    if (lang == 3) {
        lang = 0;
        cc_cxx = cxxstd ? cxxstd : 20;
        cc_ldbl64 = 1;                  /* long double is double, in every C++ object */
    }
    if (!objonly && !ponly) {
        fprintf(stderr, "hostcc: error: x86-64 output is an object only (use -c)\n");
        return 1;
    }

    FILE *f = fopen(src_path, "rb");
    if (!f) { fprintf(stderr, "hostcc: error: cannot open '%s'\n", src_path); return 1; }
    size_t cap = 1 << 16, len = 0;
    char *src = (char *)malloc(cap + 1);
    for (;;) {
        if (len == cap) { cap *= 2; src = (char *)realloc(src, cap + 1); }
        size_t n = fread(src + len, 1, cap - len, f);
        if (n == 0) break;
        len += n;
    }
    fclose(f);
    src[len] = 0;

    /* "..." includes of the main file: SRC's directory */
    char *dir = strdup(src_path);
    char *slash = strrchr(dir, '/');
    if (slash) { if (slash == dir) slash[1] = 0; else *slash = 0; }
    else { free(dir); dir = strdup("."); }

    cc_builtin_inc = builtin_dir();
    cc_src_inc = dir;
    cc_src_name = src_path;
    set_date();
    if (cc_debug) {                                 /* (cc-dwarf) DW_AT_comp_dir */
        static char cwd[4096];
        if (getcwd(cwd, sizeof cwd)) cc_comp_dir = cwd;
    }

    if (lang) {
        /* assembly: the AT&T assembler (gas.c) */
        uint32_t n = (uint32_t)len;
        char *txt = src;
        if (lang == 2) {
            cc_pp_option('D', "__ASSEMBLER__=1");
            cc_pp_asm = 1;
            txt = cc_preprocess(src, &n);
            if (cc_nerrors) fail();
        }
        if (ponly) {
            FILE *o = out_path ? fopen(out_path, "wb") : stdout;
            if (!o || fwrite(txt, 1, n, o) != n) { fprintf(stderr, "hostcc: error: cannot write output\n"); return 1; }
            if (out_path && fclose(o) != 0) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
            return 0;
        }
        obj_reset(src_path);
        gas_begin(0);
        uint32_t size = 0;
        uint8_t *img = 0;
        if (gas_unit(txt, n, src_path, 1) == 0 && !cc_nerrors) img = obj_write(&size);
        if (!img || cc_nerrors) {
            if (!cc_errmsg[0]) fprintf(stderr, "%s:0: error: assembly failed\n", src_path);
            fail();
        }
        FILE *o = fopen(out_path, "wb");
        if (!o) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
        if (fwrite(img, 1, size, o) != size) { fprintf(stderr, "hostcc: error: short write to '%s'\n", out_path); fclose(o); return 1; }
        if (fclose(o) != 0) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
        return 0;
    }

    if (ponly) {
        uint32_t n = 0;
        char *txt = cc_preprocess(src, &n);
        if (cc_nerrors) fail();
        FILE *o = out_path ? fopen(out_path, "wb") : stdout;
        if (!o) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
        if (fwrite(txt, 1, n, o) != n) { fprintf(stderr, "hostcc: error: short write\n"); return 1; }
        if (out_path && fclose(o) != 0) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
        return 0;
    }

    Token *toks = 0;
    int ntok = 0;
    if (lex(src, &toks, &ntok) != 0) fail();
    Node *prog = parse(toks, ntok);
    if (!prog || cc_nerrors) {
        if (!cc_errmsg[0]) fprintf(stderr, "%s:0: error: parse failed\n", src_path);
        fail();
    }
    uint32_t size = 0;
    uint8_t *img = codegen_obj(prog, &size);
    if (!img || cc_nerrors) {
        if (!cc_errmsg[0]) fprintf(stderr, "%s:0: error: code generation failed\n", src_path);
        fail();
    }

    FILE *o = fopen(out_path, "wb");
    if (!o) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
    if (fwrite(img, 1, size, o) != size) { fprintf(stderr, "hostcc: error: short write to '%s'\n", out_path); fclose(o); return 1; }
    if (fclose(o) != 0) { fprintf(stderr, "hostcc: error: cannot write '%s'\n", out_path); return 1; }
    return 0;
}
