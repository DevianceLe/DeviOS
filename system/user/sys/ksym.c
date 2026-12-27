/* ksym.c -- ksym (/proc/ksyms: kernel/debug.c, the table is kernel/ksyms.c's); debug, for kernels made with DEBUG=1. */
#include "sys.h"
#include "debug.h"          /* KSYM_* */

#define KSYMS "/proc/ksyms"

static const char *kind_str(int kind)
{
    switch (kind & (KSYM_FUNC | KSYM_OBJECT | KSYM_LOCAL)) {
    case KSYM_FUNC: return "function, global";
    case KSYM_FUNC | KSYM_LOCAL: return "function, local";
    case KSYM_OBJECT: return "object, global";
    case KSYM_OBJECT | KSYM_LOCAL: return "object, local";
    }
    return "?";
}

/* "0x...": the function or data object there */
static int by_address(const char *w)
{
    char *end = 0, cmd[24], *t = 0, *f[4];
    unsigned long long a = kstrtoull(w, &end, 0);
    if (!end || *end) { p_dprintf(2, "ksym: %s: not an address\n", w); return 1; }
    ksnprintf(cmd, sizeof cmd, "%llx", a);
    int rc = sys_command(KSYMS, cmd, &t);
    char *p = t, *l = t ? sys_line(&p) : 0;
    if (rc || !l || sys_split(l, ' ', f, 4) < 4) {
        p_printf("0x%016llx: no function or object here\n", a);
        rc = 1;
    } else p_printf("0x%016llx = %s+0x%s/0x%s (%s)\n", a, f[3], f[0], f[1], kind_str((int)kstrtol(f[2], 0, 10)));
    kmfree(t);
    return rc;
}

/* a key; or, when it is none, the statics with that bare name */
static int by_name(const char *w, char *const *lines, int n)
{
    int hits = 0;
    for (int bare = 0; bare < 2 && !hits; bare++)
        for (int i = 0; i < n; i++) {
            char l[320], *f[4];
            const char *key = strrchr(lines[i], ' ');
            if (key && bare) key = strchr(key, ':');
            if (!key || strcmp(key + 1, w)) continue;
            strlcpy(l, lines[i], sizeof l);
            if (sys_split(l, ' ', f, 4) < 4) continue;
            int kind = (int)kstrtol(f[2], 0, 10);
            unsigned long long a = kstrtoull(f[0], 0, 16);
            if (!bare && !(kind & KSYM_AMBIG)) {
                p_printf("%s = 0x%016llx size 0x%s (%s)\n", w, a, f[1], kind_str(kind));
                return 0;
            }
            if (!hits++) p_printf(bare ? "ksym: %s: no such key; statics with that name:\n" : "ksym: %s: ambiguous (not in name lookup):\n", w);
            p_printf("  %s = 0x%016llx size 0x%s (%s%s)\n", f[3], a, f[1], kind_str(kind), kind & KSYM_AMBIG ? ", ambiguous" : "");
        }
    if (!hits) p_printf("ksym: %s: no such symbol\n", w);
    return 1;
}

int ksym_main(int argc, char **argv)
{
    int rc = 0, e, n = 0, cap = 0;
    char **lines = 0;
    if (argc < 2) {
        p_dprintf(2, "usage: ksym NAME|FILE.c:NAME|0xADDRESS...\n");
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        const char *w = argv[i];
        if (w[0] == '0' && (w[1] == 'x' || w[1] == 'X')) { rc |= by_address(w); continue; }
        if (!lines) {
            char *t = sys_text(KSYMS, &e), *l;
            if (!t) return sys_missing(argc, argv, KSYMS, e);
            while ((l = sys_line(&t))) {
                if (n == cap && !(lines = krealloc(lines, (size_t)(cap = cap * 2 + 4096) * sizeof *lines))) return 1;
                lines[n++] = l;
            }
        }
        rc |= by_name(w, lines, n);
    }
    return rc;
}

/* `dvsys debug`: no file of its own in /usr/bin, a normal kernel has nothing for it */
int debug_main(int argc, char **argv)
{
    static const char *const triggers[] = { "panic", "pagefault", "gpf", "divzero", "overflow", "hang", "assert" };
    for (size_t i = 0; argc >= 2 && i < KARRAY_SIZE(triggers); i++) {
        if (strcmp(argv[1], triggers[i])) continue;
        p_printf("debug: crashing the kernel on purpose (%s)\n", argv[1]);
        int rc = sys_command("/proc/debug", argv[1], 0);
        if (rc) cmd_err(argv[0], "/proc/debug", rc);
        return rc ? 1 : 0;
    }
    p_dprintf(2, "usage: debug panic|pagefault|gpf|divzero|overflow|hang|assert\n");
    return 2;
}
