/* mem.c -- swapon, swapoff, memstat, memfg over the module swap's /proc/swaps and /proc/memstat
 * (kernel/addons/disk/swap.c has the format). */
#include "sys.h"

#define SWAPS "/proc/swaps"
#define MEMSTAT "/proc/memstat"
#define LL(x) (unsigned long long)(x)
#define N(s) kstrtoul(s, 0, 10)

int swapon_main(int argc, char **argv)
{
    int e;
    if (argc < 2 || !strcmp(argv[1], "-s") || !strcmp(argv[1], "--show")) {
        char *t = sys_text(SWAPS, &e);
        if (!t) return sys_missing(argc, argv, SWAPS, e);
        out_str(1, t);
        return 0;
    }
    char abs[VFS_PATH_MAX], line[VFS_PATH_MAX + 8], *a;
    if (!strncmp(argv[1], "/dev/", 5)) strlcpy(abs, argv[1], sizeof abs);
    else if (p_abspath(argv[1], abs, sizeof abs)) { cmd_err("swapon", argv[1], -EINVAL); return 1; }
    ksnprintf(line, sizeof line, "on %s", abs);
    e = sys_command(SWAPS, line, &a);
    if (e && !a) return sys_missing(argc, argv, SWAPS, e);
    if (e) { cmd_err("swapon", argv[1], e); return 1; }
    p_printf("swapon: %s: %llu MiB of swap\n", abs, LL(N(a)));
    return 0;
}

int swapoff_main(int argc, char **argv)
{
    if (argc < 2) return cmd_usage_err("swapoff", "usage: swapoff PATH | -a");
    char line[VFS_PATH_MAX + 8], *a;
    ksnprintf(line, sizeof line, "off %s", !strcmp(argv[1], "-a") ? "" : argv[1]);
    int e = sys_command(SWAPS, line, &a);
    if (e && !a) return sys_missing(argc, argv, SWAPS, e);
    if (e) { cmd_err("swapoff", argv[1], e); return 1; }
    return 0;
}

/* /proc/memstat as it was at one moment */
struct prog { int pid, ppid, root, fg, prot, nproc; uint64_t rss, priv, file, swapped, pss, app; const char *name; };
struct stat {
    struct prog *p;
    int n;
    uint64_t ram[10], cache, swap[5];          /* ram: total kernel anon cache shm ptables free avail swaptotal swapfree */
    int fg, low;
};

static void numbers(const char *l, uint64_t *v, int n)
{
    char *f[12], b[320];
    strlcpy(b, l, sizeof b);
    sys_split(b, ' ', f, 12);
    for (int i = 0; i < n; i++) v[i] = N(f[i + 1]);
}

static int get(struct stat *s, int *err)
{
    char *t = sys_text(MEMSTAT, err), *l;
    memset(s, 0, sizeof *s);
    if (!t) return -1;
    int cap = 1;
    for (char *c = t; *c; c++) cap += *c == '\n';
    s->p = kzalloc((size_t)cap * sizeof *s->p);
    if (!s->p) { *err = -ENOMEM; return -1; }
    for (char *p = t; (l = sys_line(&p)); ) {
        uint64_t v[2] = { 0, 0 };
        if (!strncmp(l, "ram ", 4)) numbers(l, s->ram, 10);
        else if (!strncmp(l, "cache ", 6)) numbers(l, &s->cache, 1);
        else if (!strncmp(l, "swap ", 5)) numbers(l, s->swap, 5);
        else if (!strncmp(l, "fg ", 3)) { numbers(l, v, 2); s->fg = (int)v[0]; s->low = (int)v[1]; }
        else if (!strncmp(l, "p ", 2)) {
            char *f[12];
            struct prog *q = &s->p[s->n++];
            sys_split(l, ' ', f, 12);
            q->pid = (int)N(f[1]); q->ppid = (int)N(f[2]); q->root = (int)N(f[3]); q->fg = (int)N(f[4]); q->prot = (int)N(f[5]);
            q->rss = N(f[6]); q->priv = N(f[7]); q->file = N(f[8]); q->swapped = N(f[9]); q->pss = N(f[10]);
            q->name = f[11];
        }
    }
    for (int i = 0; i < s->n; i++)              /* an app: a program with the programs it started */
        for (int j = 0; j < s->n; j++)
            if (s->p[j].pid == s->p[i].root) { s->p[j].app += s->p[i].priv + s->p[i].swapped; s->p[j].nproc++; }
    return 0;
}
static const char *name_of(const struct stat *s, int pid)
{
    for (int i = 0; i < s->n; i++) if (s->p[i].pid == pid) return s->p[i].name;
    return "?";
}

/* what every program and app has in RAM and swap, and the totals.  RSS = pages mapped; PRIV = only this program's
 * (what ending it frees); SHARED = file and shared-memory pages and copy-on-write pages shared with other programs;
 * PSS = its share, a page shared by N counting 1/N.  "file cache" says how much the shared libraries and other
 * mapped files take once, against the sum of what the programs map. */
int memstat_main(int argc, char **argv)
{
    int apps_only = argc > 1 && !strcmp(argv[1], "-a"), e;
    struct stat s;
    if (get(&s, &e)) return sys_missing(argc, argv, MEMSTAT, e);
    uint64_t file = 0, rss = 0, pss = 0, priv = 0, sw = 0;
    if (!apps_only) p_printf("  PID  PPID NAME             RSS(K)  PRIV(K) SHARED(K)   PSS(K)  SWAP(K) APP\n");
    for (int i = 0; i < s.n; i++) {
        struct prog *q = &s.p[i];
        file += q->file; rss += q->rss; pss += q->pss; priv += q->priv; sw += q->swapped;
        if (!apps_only)
            p_printf("%5d %5d %-15.15s %8llu %8llu %9llu %8llu %8llu %s%s\n", q->pid, q->ppid, q->name, LL(q->rss * 4),
                     LL(q->priv * 4), LL((q->rss - q->priv) * 4), LL(q->pss >> 10), LL(q->swapped * 4), name_of(&s, q->root),
                     q->fg ? " [foreground]" : q->prot ? " [fg app]" : "");
    }
    p_printf("%sAPP              PROCS  PRIV+SWAP(K)\n", apps_only ? "" : "\n");
    for (int i = 0; i < s.n; i++)
        if (s.p[i].root == s.p[i].pid)
            p_printf("%-16.16s %5d %13llu%s\n", s.p[i].name, s.p[i].nproc, LL(s.p[i].app * 4), s.p[i].prot ? "  [foreground]" : "");
    p_printf("\nprograms: %d, RSS %llu MiB, PSS %llu MiB, private %llu MiB, swapped %llu MiB\n", s.n, LL(rss >> 8), LL(pss >> 20),
             LL(priv >> 8), LL(sw >> 8));
    p_printf("file cache: %llu MiB held once, mapped %llu MiB in all programs together (%llu.%llux shared)\n", LL(s.cache >> 8),
             LL(file >> 8), LL(s.cache ? file / s.cache : 0), LL(s.cache ? file * 10 / s.cache % 10 : 0));
    p_printf("RAM %llu MiB: kernel %llu, programs' anonymous %llu, file cache %llu, shared memory %llu, page tables %llu, free %llu, available %llu\n",
             LL(s.ram[0] >> 20), LL(s.ram[1] >> 20), LL(s.ram[2] >> 20), LL(s.ram[3] >> 20), LL(s.ram[4] >> 20), LL(s.ram[5] >> 20),
             LL(s.ram[6] >> 20), LL(s.ram[7] >> 20));
    p_printf("swap %llu MiB, %llu MiB used; paged out %llu, in %llu (%llu read ahead), file pages dropped %llu, OOM kills %llu; foreground pid %d%s\n",
             LL(s.ram[8] >> 20), LL((s.ram[8] - s.ram[9]) >> 20), LL(s.swap[0]), LL(s.swap[1]), LL(s.swap[2]), LL(s.swap[3]),
             LL(s.swap[4]), s.fg, s.low ? "; memory is LOW" : "");
    return 0;
}

/* the foreground process reclaim and the OOM killer spare (the compositor sets it on focus changes; for tests) */
int memfg_main(int argc, char **argv)
{
    struct stat s;
    int e;
    if (argc > 1) {
        int pid = (int)N(argv[1]);
        if (argv[1][0] < '0' || argv[1][0] > '9') {         /* a name: that app's topmost program */
            if (get(&s, &e)) return sys_missing(argc, argv, MEMSTAT, e);
            pid = -1;
            for (int i = 0; i < s.n && pid < 0; i++)
                if (s.p[i].root == s.p[i].pid && !strcmp(s.p[i].name, argv[1])) pid = s.p[i].pid;
            if (pid < 0) { p_dprintf(2, "memfg: no program %s\n", argv[1]); return 1; }
        }
        char line[24], *a;
        ksnprintf(line, sizeof line, "fg %d", pid);
        e = sys_command(MEMSTAT, line, &a);
        if (e && !a) return sys_missing(argc, argv, MEMSTAT, e);
        if (e) { cmd_err("memfg", argv[1], e); return 1; }
    }
    if (get(&s, &e)) return sys_missing(argc, argv, MEMSTAT, e);
    p_printf("%d\n", s.fg);
    return 0;
}
