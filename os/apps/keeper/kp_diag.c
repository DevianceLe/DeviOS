/* kp_diag.c -- diagnose and watch_log, two looks for finding a cause (kp_int.h).  Both only read.
 *
 * diagnose NAME [PID]: one of a FIXED list of DeviOS's own diagnostic files (diags[] below), the newest lines of the system log, one process's
 * /proc/PID/status or stat, or /proc/calltrace for one process: "on PID", 1.5 s, "off", the summary (ux_trace.c).  Nothing else under /proc,
 * /sys or /run is read (read_text_file still refuses them), no file name a program opened, no command line.  Everything goes through redact()
 * with keys on, as the log does: no network names, no hardware addresses, no "password = ...".
 * watch_log PATTERN MINUTES: waits up to 30 minutes for a word or a small regular expression (kp_match.h) in NEW lines of the system log and
 * gives the matching lines with a few around them.
 *
 * The keeper runs each in a copy of itself (req_fork), so its loop never waits; `dv-builder --diag NAME [PID]` and `--watch MINUTES PATTERN`
 * print the same to stdout. */
#include "kp_int.h"
#include "kp_match.h"

static const struct diag { const char *name, *file, *about; int pid; } diags[] = {
    { "cpustat",   "/proc/cpustat",   "each CPU's time in programs, the kernel and idle; the main loop's gaps and who kept it awake", 0 },
    { "livepatch", "/proc/livepatch", "the running core and its live patches", 0 },
    { "modules",   "/proc/modules",   "the loaded add-ons (.ko): size, users, state", 0 },
    { "modset",    "/proc/modset",    "the core's id, its ABI and the add-ons' folder", 0 },
    { "recovery",  "/proc/recovery",  "whether Recovery is wanted and why, the core's starts", 0 },
    { "bootslot",  "/proc/bootslot",  "the two core slots: which runs, confirmed or on trial", 0 },
    { "coreswap",  "/proc/coreswap",  "a core swap without restart: which core, how often", 0 },
    { "lanes",     "/proc/lanes",     "the Linux layer's fast ways: wake-ups, parked waits, pipes, sockets", 0 },
    { "dvlinux",   "/proc/dvlinux",   "the Linux layer: state, crashes, restarted calls", 0 },
    { "gfxaccel",  "/proc/gfxaccel",  "the engine that draws: which, fills, copies, refused, failures", 0 },
    { "hda",       "/proc/hda",       "the sound card: controller, codec, pins", 0 },
    { "irqs",      "/proc/irqs",      "interrupts of each device", 0 },
    { "cpupstate", "/proc/cpupstate", "the CPUs' clocks and boost", 0 },
    { "powerplan", "/proc/powerplan", "the power plan, clock, load, heat, fans", 0 },
    { "sensors",   "/proc/sensors",   "temperatures and fans", 0 },
    { "meminfo",   "/proc/meminfo",   "memory and swap", 0 },
    { "memstat",   "/proc/memstat",   "memory of each process (pid, parent, pages, name)", 0 },
    { "netwhy",    "/proc/netwhy",    "why the network works or not", 0 },
    { "log",       0,                 "the newest 200 lines of the system log, with seconds since the start", 0 },
    { "status",    "/proc/%d/status", "one process: name, state, memory, threads", 1 },
    { "stat",      "/proc/%d/stat",   "one process in Linux's stat format: CPU ticks (fields 14, 15), threads (20)", 1 },
    { "calltrace", 0,                 "where one process's system calls spend their time, recorded for 1.5 s", 1 },
};
#define DIAG_MAX (24 * 1024)                                 /* the model gets so much of one */

static const struct diag *diag_of(const char *name)
{
    for (int i = 0; i < (int)KARRAY_SIZE(diags); i++) if (!strcmp(diags[i].name, name)) return &diags[i];
    return 0;
}

void diag_list(struct sb *o)
{
    sb_put(o, "diagnose takes one of these (what):\n", -1);
    for (int i = 0; i < (int)KARRAY_SIZE(diags); i++) sb_fmt(o, "  %-10s %s%s\n", diags[i].name, diags[i].about, diags[i].pid ? " (needs pid)" : "");
}

/* 0: it may be asked for; else why not, in o */
int diag_check(struct sb *o, const char *name, int pid)
{
    const struct diag *d = diag_of(name);
    char p[40];
    struct vfs_stat st;
    if (!d) { sb_fmt(o, "diagnose does not know \"%.40s\". ", name); diag_list(o); return -EINVAL; }
    if (!d->pid && pid > 0) { sb_fmt(o, "%s takes no pid.\n", name); return -EINVAL; }
    if (!d->pid) return 0;
    if (pid <= 0 || pid > 4194304) { sb_fmt(o, "%s needs pid: the number of a running process (running_programs or diagnose memstat names them).\n", name); return -EINVAL; }
    ksnprintf(p, sizeof p, "/proc/%d/status", pid);
    if (vfs_stat(p, &st)) { sb_fmt(o, "No process %d runs.\n", pid); return -ESRCH; }
    return 0;
}

static void cut_to(struct sb *o, int at, int max)            /* what came from `at` on: at most max bytes, cut at a line */
{
    if (o->n - at <= max) return;
    int k = at + max;
    while (k > at && o->p[k - 1] != '\n') k--;
    int more = (o->n - k + 1023) / 1024;
    o->n = k;
    o->p[k] = 0;
    sb_fmt(o, "(cut here: %d KB more)\n", more);
}

static int read_redacted(struct sb *o, const char *path)
{
    char *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, (void **)&d, &n, 1 << 20) || !d) return -ENOENT;
    if (!n) sb_put(o, "(empty)\n", -1);
    else redact(o, d, (int)n, 1);
    if (n && d[n - 1] != '\n') sb_put(o, "\n", 1);
    kmfree(d);
    return 0;
}

/* ------------------------------------------------------------ calltrace */
static const struct { int nr; const char *name; } calls[] = {
    { 0, "read" }, { 1, "write" }, { 2, "open" }, { 3, "close" }, { 4, "stat" }, { 5, "fstat" }, { 6, "lstat" }, { 7, "poll" }, { 8, "lseek" },
    { 9, "mmap" }, { 10, "mprotect" }, { 11, "munmap" }, { 12, "brk" }, { 13, "rt_sigaction" }, { 14, "rt_sigprocmask" }, { 15, "rt_sigreturn" },
    { 16, "ioctl" }, { 17, "pread64" }, { 18, "pwrite64" }, { 19, "readv" }, { 20, "writev" }, { 21, "access" }, { 22, "pipe" }, { 23, "select" },
    { 24, "sched_yield" }, { 25, "mremap" }, { 28, "madvise" }, { 32, "dup" }, { 33, "dup2" }, { 35, "nanosleep" }, { 39, "getpid" },
    { 41, "socket" }, { 42, "connect" }, { 43, "accept" }, { 44, "sendto" }, { 45, "recvfrom" }, { 46, "sendmsg" }, { 47, "recvmsg" },
    { 49, "bind" }, { 50, "listen" }, { 54, "setsockopt" }, { 55, "getsockopt" }, { 56, "clone" }, { 57, "fork" }, { 59, "execve" },
    { 60, "exit" }, { 61, "wait4" }, { 62, "kill" }, { 72, "fcntl" }, { 78, "getdents" }, { 79, "getcwd" }, { 89, "readlink" },
    { 96, "gettimeofday" }, { 186, "gettid" }, { 202, "futex" }, { 217, "getdents64" }, { 228, "clock_gettime" }, { 230, "clock_nanosleep" },
    { 231, "exit_group" }, { 232, "epoll_wait" }, { 233, "epoll_ctl" }, { 257, "openat" }, { 262, "newfstatat" }, { 270, "pselect6" },
    { 271, "ppoll" }, { 281, "epoll_pwait" }, { 288, "accept4" }, { 290, "eventfd2" }, { 291, "epoll_create1" }, { 292, "dup3" }, { 293, "pipe2" },
    { 302, "prlimit64" }, { 318, "getrandom" }, { 319, "memfd_create" }, { 332, "statx" }, { 435, "clone3" }, { 441, "epoll_pwait2" },
    { 449, "futex_waitv" }, { -14, "a page fault" },
};

static int put_word(const char *w)
{
    int fd = dv_open("/proc/calltrace", DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, w, strlen(w));
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}

static int calltrace(struct sb *o, int pid)
{
    char *d = 0, w[32];
    size_t n = 0;
    int seen[96], ns = 0;
    if (vfs_read_all("/proc/calltrace", (void **)&d, &n, 1 << 20) || !d) { sb_put(o, "This computer has no call recording: the Linux layer (linux.ko) is not loaded.\n", -1); return -ENOENT; }
    int busy = !strncmp(d, "calltrace: on", 13);
    kmfree(d);
    if (busy) { sb_put(o, "A call recording runs already (someone else's): try again in a minute.\n", -1); return -EBUSY; }
    ksnprintf(w, sizeof w, "on %d", pid);
    if (put_word(w)) { sb_put(o, "The call recording could not be started.\n", -1); return -EIO; }
    dv_sleep_ms(1500);
    put_word("off");
    put_word("show 0 0");                                    /* the summary only: no single calls */
    d = 0;
    int r = vfs_read_all("/proc/calltrace", (void **)&d, &n, 1 << 20);
    put_word("show 0 200");                                  /* as it was */
    if (r || !d) { sb_put(o, "The recording could not be read.\n", -1); return -EIO; }
    sb_fmt(o, "Process %d's system calls for 1.5 s. A line per thread and call: call = its number (names below), lines = how often, "
              "alone = done without the kernel's lock (avg us), locked = with it (way-in us, call us, max), back = us until the thread's next call "
              "(its own work, or the wait of a parked call).\n", pid);
    int at = o->n;
    redact(o, d, (int)n, 1);
    /* the calls that stand in the summary, by name: the third column of the lines between its two heads */
    char *s = strstr(d, "  pid   tid  call"), *e = strstr(d, "line at_us");
    for (char *l = s ? strchr(s, '\n') : 0; l && *++l && (!e || l < e); l = strchr(l, '\n')) {
        char *q;
        kstrtol(l, &q, 10);
        kstrtol(q, &q, 10);
        int nr = (int)kstrtol(q, &q, 10), k = 0;
        while (k < ns && seen[k] != nr) k++;
        if (k == ns && ns < 96) seen[ns++] = nr;
    }
    kmfree(d);
    if (ns) {
        sb_put(o, "calls:", -1);
        for (int k = 0; k < ns; k++) {
            const char *nm = 0;
            for (int i = 0; i < (int)KARRAY_SIZE(calls); i++) if (calls[i].nr == seen[k]) nm = calls[i].name;
            sb_fmt(o, " %d=%s", seen[k], nm ? nm : seen[k] >= 1000 ? "DeviOS-own" : "?");
        }
        sb_put(o, "\n", 1);
    }
    cut_to(o, at, DIAG_MAX);
    return 0;
}

/* the text of one; 0 or -errno (o says why) */
int diag_text(struct sb *o, const char *name, int pid)
{
    const struct diag *d = diag_of(name);
    char p[64];
    int e = diag_check(o, name, pid);
    if (e) return e;
    if (!strcmp(name, "calltrace")) return calltrace(o, pid);
    if (!strcmp(name, "log")) { facts_log(o, 200, "", 0); cut_to(o, 0, DIAG_MAX); return 0; }
    ksnprintf(p, sizeof p, d->file, pid);
    int at = o->n;
    sb_fmt(o, "%s (%s):\n", p, d->about);
    if (read_redacted(o, p)) {
        o->n = at;
        sb_fmt(o, "This computer has no %s: the add-on that writes it is not loaded here%s.\n", p, d->pid ? ", or the process has ended" : "");
        return -ENOENT;
    }
    cut_to(o, at, DIAG_MAX);
    return 0;
}

/* ------------------------------------------------------------ watch_log */
struct wline { uint64_t key; int lv; const char *t; int n; };     /* key: ms * 1000 + its place among lines of the same ms */

static int lines_of(char *d, int n, struct wline *L, int max)  /* the ring's lines, oldest first; the newest max of them */
{
    int k = 0, first = 0;
    uint64_t ms_was = ~0ull;
    int same = 0;
    for (char *l = d, *e; l < d + n; l = e + 1) {
        e = memchr(l, '\n', (size_t)(d + n - l));
        if (!e) break;                                       /* a line that is being written */
        char *q, *t;
        int lv = (int)kstrtol(l, &q, 10);
        uint64_t ms = (uint64_t)kstrtol(q, &t, 10);
        if (t == q || t >= e) continue;
        if (*t == ' ') t++;
        same = ms == ms_was ? same + 1 : 0;
        ms_was = ms;
        struct wline *w = &L[k % max];
        w->key = ms * 1000 + (uint64_t)KMIN(same, 999);
        w->lv = lv;
        w->t = t;
        w->n = KMIN((int)(e - t), 400);
        k++;
    }
    if (k > max) {                                           /* oldest first again */
        first = k % max;
        struct wline *c = kmalloc(sizeof *c * (size_t)max);
        if (!c) return 0;
        for (int i = 0; i < max; i++) c[i] = L[(first + i) % max];
        memcpy(L, c, sizeof *c * (size_t)max);
        kmfree(c);
        k = max;
    }
    return k;
}

static int ours(const struct wline *w)                       /* DeviBuilder's own lines and the windows' marks (with titles in them) */
{
    const char *e = w->t + w->n;
    for (const char *p = w->t; p + 9 <= e; p++)
        if (!memcmp(p, "dv-chat: ", 9) || (p + 12 <= e && !memcmp(p, "dv-builder: ", 12)) || (p + 11 <= e && !memcmp(p, "dv-keeper: ", 11))) return 1;
    return window_mark(w->t, e);
}

static void wput(struct sb *o, const struct wline *w, int hit)
{
    sb_fmt(o, "%s%llu.%03u %s", hit ? "> " : "  ", (unsigned long long)(w->key / 1000000), (unsigned)(w->key / 1000 % 1000),
           w->lv <= KLOG_ERR ? "ERROR " : w->lv == KLOG_WARN ? "WARNING " : "");
    sb_put(o, w->t, w->n);
    sb_put(o, "\n", 1);
}

#define WL_MAX 8192
/* waits; what it found in r, when the first came in *first (ms after the start).  The number of matching lines */
static int watch_wait(const char *pat, int minutes, struct sb *r, uint64_t *first_ms)
{
    struct wline *L = kmalloc(sizeof *L * WL_MAX);
    if (!L) return -ENOMEM;
    uint64_t t0 = clock_ms(), first = 0, since = 0, shown = 0;
    int hits = 0, after = 0, started = 0;
    for (;;) {
        char *d = 0;
        size_t n = 0;
        if (!vfs_read_all("/proc/kmsg", (void **)&d, &n, 2 << 20) && d) {
            int k = lines_of(d, (int)n, L, WL_MAX);
            if (!started) { since = k ? L[k - 1].key : 0; started = 1; }
            for (int i = 0; i < k; i++) {
                struct wline *w = &L[i];
                if (w->key <= since || ours(w)) continue;
                if (hits < 12 && km_match(pat, w->t, w->n)) {
                    for (int b = KMAX(i - 3, 0); b < i; b++) if (L[b].key > shown && L[b].key > since && !ours(&L[b])) { wput(r, &L[b], 0); shown = L[b].key; }
                    wput(r, w, 1);
                    shown = w->key;
                    if (!hits++) first = clock_ms();
                    after = 3;
                } else if (after > 0 && w->key > shown) { wput(r, w, 0); shown = w->key; after--; }
            }
            if (k) since = L[k - 1].key;
        }
        kmfree(d);
        uint64_t now = clock_ms();
        if (hits && (!after || now - first > 3000 || hits >= 12)) break;
        if (now - t0 >= (uint64_t)minutes * 60000) break;
        if (dv_syscall(110, 0, 0, 0, 0, 0, 0) == 1) break;                  /* getppid: whoever waited (the keeper) is gone */
        dv_sleep_ms(500);
    }
    kmfree(L);
    *first_ms = first ? first - t0 : 0;
    return hits;
}

/* the whole wait, in a process of its own: what it found on stdout.  0 found, 1 nothing in the time, 2 a wrong pattern */
int watch_run(const char *pat, int minutes)
{
    struct sb o = { 0 }, r = { 0 };
    const char *bad = km_ok(pat);
    uint64_t first = 0;
    int hits = 0;
    minutes = KCLAMP(minutes, 1, 30);
    if (bad) sb_fmt(&o, "%s\n", bad);
    else if ((hits = watch_wait(pat, minutes, &r, &first)) < 0) sb_put(&o, "Not enough memory.\n", -1);
    else if (hits) {
        sb_fmt(&o, "\"%s\" came %d time%s in the log, %llu s after the wait began (> marks it; seconds since the start):\n", pat, hits, hits > 1 ? "s" : "",
               (unsigned long long)(first / 1000));
        redact(&o, r.p, r.n, 1);
    } else sb_fmt(&o, "Nothing with \"%s\" came in the log in %d minute%s.\n", pat, minutes, minutes > 1 ? "s" : "");
    for (int i = 0; i < o.n; ) { long w = dv_write(1, o.p + i, (size_t)(o.n - i)); if (w <= 0) break; i += (int)w; }
    sb_free(&o);
    sb_free(&r);
    return bad ? 2 : hits > 0 ? 0 : 1;
}

/* ------------------------------------------------------------ dv-builder --diag NAME [PID], --watch MINUTES PATTERN */
int diag_main(int argc, char **argv)
{
    struct sb o = { 0 };
    int e;
    if (!strcmp(argv[0], "--watch")) {
        if (argc == 3) return watch_run(argv[2], (int)kstrtol(argv[1], 0, 10));
        sb_put(&o, "dv-builder --watch MINUTES PATTERN\n", -1);
        dv_write(1, o.p, (size_t)o.n);
        sb_free(&o);
        return 2;
    }
    if (argc < 2 || argc > 3) { diag_list(&o); e = -EINVAL; }
    else {
        long pid = 0;
        if (argc == 3) { char *q; pid = kstrtol(argv[2], &q, 10); if (*q || pid <= 0) pid = -1; }
        e = diag_text(&o, argv[1], (int)pid);
    }
    for (int i = 0; i < o.n; ) { long w = dv_write(1, o.p + i, (size_t)(o.n - i)); if (w <= 0) break; i += (int)w; }
    sb_free(&o);
    return e ? 2 : 0;
}
