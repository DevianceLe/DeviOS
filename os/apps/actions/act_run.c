/* act_run.c -- running an approved card (actions.h): always in a process of its own, with its own session, nothing
 * to read, and its output in a file.  A file, not a pipe: when DeviBuilder itself is updated in the middle of an
 * update, the program must not die of a closed pipe.  Called only from act_yes(), act_tick() and act_stop(). */
#include "act_int.h"
#include "act_click.h"
#include "fence.h"

#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_chdir  80
#define NR_fsync  74
#define NR_chmod  90
#define NR_setsid 112
#define SIGKILL 9
#define SIGTERM 15
#define OUT_KEEP 65536                                      /* of the output, for the window: the start and the end */
#define OUT_MAX  (64ll << 20)

/* ------------------------------------------------------------ a running process: is it still the same? */
int proc_was(int pid, char *name, int cap, uint64_t *start, int *user)
{
    char *t = 0, p[64];
    size_t n = 0;
    if (!vfs_read_all("/proc/procs", (void **)&t, &n, 1 << 20)) {       /* DeviOS: "pid ppid pgid state ring3 start_ms cpu_ms rss_kb tty name\t..." */
        for (char *l = t, *e; l && *l; l = e ? e + 1 : 0) {
            if ((e = strchr(l, '\n'))) *e = 0;
            char *f[9], *q = l;
            int k = 0;
            while (k < 9 && q) { f[k++] = q; if ((q = strchr(q, ' '))) *q++ = 0; }
            if (k < 9 || !q || kstrtol(f[0], 0, 10) != pid) continue;
            char *tab = strchr(q, '\t');
            if (tab) *tab = 0;
            strlcpy(name, q, (size_t)cap);
            *user = f[4][0] == '1';
            *start = (uint64_t)kstrtoll(f[5], 0, 10);
            kmfree(t);
            return 0;
        }
        kmfree(t);
        return -ESRCH;
    }
    ksnprintf(p, sizeof p, "/proc/%d/stat", pid);                       /* Linux, for the tests on the PC */
    if (vfs_read_all(p, (void **)&t, &n, 65536)) return -ESRCH;
    char *a = strchr(t, '('), *b = strrchr(t, ')');
    if (!a || !b || b < a) { kmfree(t); return -ESRCH; }
    *b = 0;
    strlcpy(name, a + 1, (size_t)cap);
    *user = 1;
    int k = 2;
    for (b++; *b && k < 21; b++) if (*b == ' ') k++;
    *start = (uint64_t)kstrtoll(b, 0, 10);
    kmfree(t);
    return 0;
}

/* ------------------------------------------------------------ right before the run */
int run_recheck(struct card *c, struct sb *why)
{
    struct plan *p = &c->p;
    char real[ACT_PATH], name[64];
    uint8_t sha[32];
    if (p->kind == K_WRITE || p->kind == K_DELETE || p->kind == K_BACK) {
        struct was w;
        if (act_resolve(p->path, real, sizeof real) || strcmp(real, p->path) || never_write(p->path, 0) || file_was(p->path, &w) || memcmp(&w, &p->was, sizeof w)) {
            sb_fmt(why, "%.300s was changed after the card was made. Nothing was done.", p->path);
            return -EBUSY;
        }
    }
    for (int i = 0; i < p->nscript; i++)
        if (act_resolve(p->script[i].path, real, sizeof real) || strcmp(real, p->script[i].path) || file_sha(real, 64u << 20, sha) || memcmp(sha, p->script[i].sha, 32)) {
            sb_fmt(why, "%.300s was changed after the card was made. Nothing was done.", p->script[i].path);
            return -EBUSY;
        }
    if (p->pid) {
        uint64_t start;
        int user;
        if (proc_was(p->pid, name, sizeof name, &start, &user) || start != p->pid_start) { sb_put(why, "The program has ended by itself already.", -1); return -ESRCH; }
    }
    return 0;
}

/* ------------------------------------------------------------ in the new process: nothing here takes memory */
static void say(const char *fmt, ...)
{
    static char b[2600];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    dv_write(1, b, (size_t)KMIN(n, (int)sizeof b - 1));
}

static int put_all(int fd, const char *p, long n)
{
    while (n > 0) {
        long w = dv_write(fd, p, (size_t)n);
        if (w <= 0) return w ? (int)w : -EIO;
        p += w;
        n -= w;
    }
    return 0;
}

static int copy(const char *from, const char *to, uint32_t mode, uint8_t sha[32])
{
    static char b[65536];
    struct sha256_ctx h;
    long n = 0;
    int r = 0, i = dv_open(from, O_NOFOLLOW | DV_O_CLOEXEC, 0), o;
    if (i < 0) return i;
    if ((o = dv_open(to, DV_O_WRONLY | DV_O_CREAT | O_EXCL | O_NOFOLLOW | DV_O_CLOEXEC, 0600)) < 0) { dv_close(i); return o; }
    sha256_init(&h);
    while (!r && (n = dv_read(i, b, sizeof b)) > 0) { sha256_update(&h, b, (size_t)n); r = put_all(o, b, n); }
    if (!r && n < 0) r = (int)n;
    if (!r) r = (int)dv_syscall(NR_fsync, o, 0, 0, 0, 0, 0);
    sha256_final(&h, sha);
    dv_close(i);
    dv_close(o);
    dv_syscall(NR_chmod, (long)to, (long)(mode & 07777), 0, 0, 0, 0);
    if (r) dv_unlink(to);
    return r;
}

static int keep(const struct plan *p)                       /* the old content, before anything else is done */
{
    static char l[2 * ACT_PATH];
    uint8_t sha[32];
    if (!p->copy[0]) return 0;
    int r = copy(p->path, p->copy, 0600, sha);
    if (r) { say("The copy could not be made (%s), so nothing was changed.\n", kstrerror(-r)); return r; }
    ksnprintf(l, sizeof l, "%s/copies.txt", act_dir);
    int fd = dv_open(l, DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | O_NOFOLLOW | DV_O_CLOEXEC, 0600);
    ksnprintf(l, sizeof l, "%s\t%s\n", strrchr(p->copy, '/') + 1, p->path);
    r = fd < 0 ? fd : put_all(fd, l, (long)strlen(l));
    if (r) { say("The copy could not be listed (%s), so nothing was changed.\n", kstrerror(-r)); return r; }
    dv_close(fd);
    return 0;
}

static int still(const struct plan *p) { struct was w; return !file_was(p->path, &w) && !memcmp(&w, &p->was, sizeof w); }

static int do_file(const struct plan *p)
{
    static char tmp[ACT_PATH + 32];
    uint8_t sha[32];
    int r = keep(p);
    if (r) return 1;
    if (p->kind == K_DELETE) {
        r = still(p) ? dv_unlink(p->path) : -EBUSY;
        if (r) { say("%s was not deleted: %s.\n", p->path, kstrerror(-r)); return 1; }
        say("Deleted %s.", p->path);
    } else {
        ksnprintf(tmp, sizeof tmp, "%s", p->path);
        ksnprintf(strrchr(tmp, '/') + 1, 32, ".devibuilder-%d", dv_getpid());
        uint32_t mode = p->was.there ? p->was.mode : 0644;
        if (p->kind == K_BACK) {
            r = copy(p->from, tmp, mode, sha);
            if (!r && memcmp(sha, p->from_sha, 32)) r = -EBUSY;
        } else {
            int o = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | O_EXCL | O_NOFOLLOW | DV_O_CLOEXEC, 0600);
            r = o < 0 ? o : put_all(o, p->data.p ? p->data.p : "", p->data.n);
            if (!r) r = (int)dv_syscall(NR_fsync, o, 0, 0, 0, 0, 0);
            if (o >= 0) dv_close(o);
            if (!r) dv_syscall(NR_chmod, (long)tmp, (long)(mode & 07777), 0, 0, 0, 0);
        }
        if (!r) r = still(p) ? dv_rename(tmp, p->path) : -EBUSY;
        if (r) { dv_unlink(tmp); say("%s was not written: %s.\n", p->path, kstrerror(-r)); return 1; }
        say(p->kind == K_BACK ? "Put back %s." : "Wrote %s.", p->path);
    }
    if (p->copy[0]) say(" The old one is kept; restore_file puts it back, copy: %s", strrchr(p->copy, '/') + 1);
    say("\n");
    return 0;
}

static int do_clean(const struct plan *p)
{
    int done = 0, left = 0;
    char real[ACT_PATH];
    for (const char *l = p->list.p, *e = l + p->list.n; l < e; l += strlen(l) + 1) {
        char *q;
        uint64_t ino = (uint64_t)kstrtoull(l, &q, 10), size = (uint64_t)kstrtoull(q + 1, &q, 10);
        int64_t mt = (int64_t)kstrtoll(q + 1, &q, 10);
        struct was w;
        q++;
        if (file_was(q, &w) || !w.there || !S_ISREG(w.mode) || w.ino != ino || w.size != size || w.mtime != mt || act_resolve(q, real, sizeof real) || strcmp(real, q) || dv_unlink(q)) left++;
        else done++;
    }
    say("%d %s deleted", done, done == 1 ? "file" : "files");
    if (left) say(", %d left alone: they changed or could not be deleted", left);
    say(".\n");
    return 0;
}

static int do_put(const struct plan *p)
{
    int fd = dv_open(p->path, DV_O_WRONLY | DV_O_CLOEXEC, 0);
    long r = fd < 0 ? fd : dv_write(fd, p->data.p, (size_t)p->data.n);
    if (r < 0) { say("That did not work: %s.\n", kstrerror((int)-r)); return 1; }
    return 0;
}

/* ------------------------------------------------------------ try_program (K_TRY): two steps behind the fence, each a process that walks in
 * (fence.h): DeviOS's cc in the try's folder, then the program it made.  The fence takes 0, 1 and 2 only from /dev/null or a pipe, so each step
 * writes into a pipe and this process copies that into the output file; it also ends a step whose time is up (the fence ends all it started) */
#define NR_poll 7
#define NR_setsid_ 112
static void rm_tree(const char *path, int depth)
{
    struct vfs_stat st;
    if (depth > 8 || vfs_lstat(path, &st)) return;
    if (!S_ISDIR(st.mode)) { dv_unlink(path); return; }
    for (int round = 0; round < 4; round++) {               /* a folder read while its names go: once more */
        int e, n = 0;
        vfs_file *d = vfs_open(path, O_RDONLY | O_DIRECTORY, 0, &e);
        struct vfs_dirent de;
        char q[ACT_PATH];
        while (d && vfs_readdir(d, &de) == 1) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            if (ksnprintf(q, sizeof q, "%s/%s", path, de.name) < (int)sizeof q) { rm_tree(q, depth + 1); n++; }
        }
        if (d) vfs_close(d);
        if (!n) break;
    }
    vfs_rmdir(path);
}
static char *try_env[] = { "PATH=/usr/bin:/bin", "HOME=/tmp", "TMPDIR=/tmp", "LANG=C.UTF-8", "TERM=dumb", 0 };
static int fenced_step(const struct plan *p, const char *tmp, char *const *av, int secs, int *code)
{
    static char b[16384];
    int pp[2], over = 0;
    long total = 0;
    if (dv_pipe2(pp, 0) < 0) { say("No pipe could be made.\n"); return -1; }
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        struct dvf_policy f;
        char cc[ACT_PATH];
        dv_syscall(NR_dup2, pp[1], 1, 0, 0, 0, 0);
        dv_syscall(NR_dup2, pp[1], 2, 0, 0, 0, 0);
        dv_syscall(NR_dup2, pp[1], 3, 0, 0, 0, 0);
        for (int i = 4; i < 256; i++) dv_close(i);
        dv_syscall(NR_chdir, (long)p->dir, 0, 0, 0, 0, 0);
        memset(&f, 0, sizeof f);
        f.size = sizeof f;
        f.report_fd = 3;                                    /* what the fence refused comes with the output: "refused open /etc/passwd" (3 or above, fence.h) */
        strlcpy(f.project, p->dir, sizeof f.project);
        strlcpy(f.tmp, tmp, sizeof f.tmp);
        strlcpy(f.exec[0], DV_CC, sizeof f.exec[0]);
        strlcpy(f.exec[1], "/usr/bin/as", sizeof f.exec[1]);
        strlcpy(f.exec[2], "/usr/bin/ld", sizeof f.exec[2]);
        if (!act_resolve(DV_CC, cc, sizeof cc) && strcmp(cc, DV_CC)) strlcpy(f.exec[3], cc, sizeof f.exec[3]);
        long e = dv_fence(DVF_ENTER, &f);
        if (e) { say("The fence could not be put up (%s): nothing ran behind it.\n", kstrerror((int)-e)); dv_exit_group(125); }
        long r = dv_syscall(NR_execve, (long)av[0], (long)av, (long)try_env, 0, 0, 0);
        say("%s could not be started: %s.\n", av[0], kstrerror((int)-r));
        dv_exit_group(127);
    }
    dv_close(pp[1]);
    if (pid < 0) { dv_close(pp[0]); say("No process could be made: %s.\n", kstrerror((int)-pid)); return -1; }
    uint64_t end = clock_ms() + (uint64_t)secs * 1000;
    for (;;) {
        struct { int fd; short ev, rev; } q = { pp[0], 1, 0 };
        uint64_t now = clock_ms();
        if (now >= end) {
            if (over) break;                                /* gone three seconds after SIGKILL, or something kept the pipe: enough */
            over = 1;
            dv_kill((int)pid, SIGKILL);
            end = now + 3000;
            continue;
        }
        long r = dv_syscall(NR_poll, (long)&q, 1, (long)(end - now), 0, 0, 0);
        if (r == -EINTR || r == 0) continue;
        if (r < 0) break;
        long n = dv_read(pp[0], b, sizeof b);
        if (n == -EINTR) continue;
        if (n <= 0) break;
        if (total < (1l << 20)) put_all(1, b, KMIN(n, (1l << 20) - total));
        total += n;
    }
    dv_close(pp[0]);
    int st = 0;
    if (over) dv_kill((int)pid, SIGKILL);
    while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    *code = st & 127 ? 128 + (st & 127) : st >> 8 & 255;
    if (total > (1l << 20)) say("\n[... %ld more bytes of output left out]\n", total - (1l << 20));
    return over;
}
static int do_try(const struct plan *p)
{
    static char *av[16];
    char top[ACT_PATH], tmp[ACT_PATH], src[ACT_PATH], bin[ACT_PATH];
    int code = 0, n = 0, secs = KMAX(p->limit_s - 70, 1);              /* m_try: the run's seconds + 70 */
    ksnprintf(top, sizeof top, "%s/try", act_dir);
    rm_tree(top, 0);                                        /* what a try that was ended from outside left */
    ksnprintf(tmp, sizeof tmp, "%s/tmp", p->dir);
    ksnprintf(src, sizeof src, "%s/test.c", p->dir);
    ksnprintf(bin, sizeof bin, "%s/test", p->dir);
    if (vfs_mkdir_p(tmp, 0700) || vfs_write_all(src, p->data.p, (size_t)p->data.n)) { say("Its folder %s could not be made.\n", p->dir); return 125; }
    char *cav[] = { DV_CC, "-O1", "-pthread", "test.c", "-o", "test", 0 };
    say("== compiling test.c with DeviOS's cc, behind the fence\n");
    int over = fenced_step(p, tmp, cav, 60, &code);
    if (over || code) {
        say("== %s: the test did not run.\n", over < 0 ? "it could not be started" : over ? "the compiler took more than a minute" : "the compiler found errors (above)");
        rm_tree(top, 0);
        return over || !code ? 125 : code;
    }
    av[n++] = bin;
    for (const char *a = p->argv.p + strlen(p->argv.p) + 1; p->argv.n && a < p->argv.p + p->argv.n && n < 15; a += strlen(a) + 1) av[n++] = (char *)a;   /* after "test" */
    av[n] = 0;
    say("== running ./test behind the fence, %d seconds at most\n", secs);
    over = fenced_step(p, tmp, av, secs, &code);
    if (over > 0) { say("\n== the time was up after %d seconds: it was ended\n", secs); code = 124; }
    else if (!over) say("\n== the test ended with status %d%s\n", code, code == 139 ? " (a bad memory access)" : code == 132 ? " (an instruction DeviOS does not take)" :
                        code == 137 ? " (killed)" : "");
    else code = 125;
    rm_tree(top, 0);
    return code;
}

/* ------------------------------------------------------------ restart_service (K_JOB): a boot job ended and started again as dv-session starts it */
/* the running ring-3 processes whose name is the job's program (its line's first word, without the folder) */
int job_pids(const char *line, int *pid, uint64_t *start, int most)
{
    char prog[64], *t = 0;
    size_t n = 0;
    int k = 0, l = 0;
    const char *b = line, *e = line;
    while (*e && *e != ' ') { if (*e == '/') b = e + 1; e++; }
    while (b < e && l < (int)sizeof prog - 1) prog[l++] = *b++;
    prog[l] = 0;
    if (!l || vfs_read_all("/proc/procs", (void **)&t, &n, 1 << 20)) return 0;
    for (char *s = t, *x; s && *s && k < most; s = x ? x + 1 : 0) {
        if ((x = strchr(s, '\n'))) *x = 0;
        char name[64];
        uint64_t st;
        int user, p = (int)kstrtol(s, 0, 10);
        if (p < 2 || p == dv_getpid() || proc_was(p, name, sizeof name, &st, &user) || !user || strcmp(name, prog)) continue;
        pid[k] = p;
        start[k++] = st;
    }
    kmfree(t);
    return k;
}
static int do_job(const struct plan *p)
{
    static char line[1100], *av[32];
    static char *env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };     /* dv-session's for a boot job */
    int pid[16], k, ac = 0;
    uint64_t st[16];
    char name[64];
    strlcpy(line, p->data.p ? p->data.p : "", sizeof line);
    k = job_pids(line, pid, st, 16);
    for (int i = 0; i < k; i++) { dv_kill(pid[i], SIGTERM); say("Ended number %d.\n", pid[i]); }
    for (int w = 0; w < 60; w++) {                         /* 6 s for them to go, then SIGKILL */
        int left = 0;
        uint64_t s;
        int u;
        for (int i = 0; i < k; i++) if (!proc_was(pid[i], name, sizeof name, &s, &u) && s == st[i]) { left++; if (w == 50) dv_kill(pid[i], SIGKILL); }
        if (!left) break;
        dv_sleep_ms(100);
    }
    for (char *s = line; *s && ac < 31; ) {                 /* words; "..." and '...' hold spaces */
        while (*s == ' ') s++;
        if (!*s) break;
        char q = *s == '"' || *s == '\'' ? *s++ : 0, *o = s;
        av[ac++] = o;
        while (*s && (q ? *s != q : *s != ' ')) *o++ = *s++;
        if (*s) s++;
        *o = 0;
    }
    av[ac] = 0;
    if (!ac) { say("The boot job's line is empty.\n"); return 2; }
    long a = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!a) {                                               /* in a session of its own, so that the end of this action does not end it */
        dv_syscall(NR_setsid_, 0, 0, 0, 0, 0, 0);
        if (dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0)) dv_exit_group(0);
        int nul = dv_open("/dev/null", 2, 0);
        for (int i = 0; i < 3 && nul >= 0; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
        for (int i = 3; i < 256; i++) dv_close(i);
        dv_syscall(NR_chdir, (long)"/", 0, 0, 0, 0, 0);
        long r = dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(r ? 127 : 0);
    }
    if (a < 0) { say("It could not be started: %s.\n", kstrerror((int)-a)); return 1; }
    int ws = 0;
    while (dv_syscall(NR_wait4, a, (long)&ws, 0, 0, 0, 0) == -EINTR) { }
    dv_sleep_ms(1500);
    k = job_pids(p->data.p, pid, st, 16);
    if (!k) { say("Started again, but after 1.5 seconds it does not run: look into the system's log.\n"); return 1; }
    say("It runs again (number %d).\n", pid[0]);
    return 0;
}

/* What became of the program NAME that was just started, out of the system's log: without it the model said "it runs" of one that crashed at
 * once.  The exit status is 1 when it does not run */
#define SEE_MS 10000                                        /* so long at most; a large program from a slow drive takes its time */
static char klog_now[(512 << 10) + 1];                      /* its lines, a NUL after each */
static long klog_n;
#define EACH_LINE(l) for (const char *l = klog_now; l < klog_now + klog_n; l += strlen(l) + 1)
static long log_ms(const char *l)                           /* "[ 3468.272] ...": 3468272; -1: no such line */
{
    long s = 0, ms = 0;
    if (*l++ != '[') return -1;
    while (*l == ' ') l++;
    if (!k_isdigit((uint8_t)*l)) return -1;
    while (k_isdigit((uint8_t)*l)) s = s * 10 + *l++ - '0';
    if (*l++ != '.') return -1;
    for (int i = 0; i < 3; i++) { if (!k_isdigit((uint8_t)*l)) return -1; ms = ms * 10 + *l++ - '0'; }
    return s * 1000 + ms;
}
static long log_read(void)                                  /* the time of its last line */
{
    long r, last = -1, t;
    int fd = dv_open("/proc/kmsg", 0, 0);
    if (fd < 0) return -1;
    klog_n = 0;
    while (klog_n < (long)sizeof klog_now - 1 && (r = dv_read(fd, klog_now + klog_n, sizeof klog_now - 1 - (size_t)klog_n)) > 0) klog_n += r;
    dv_close(fd);
    klog_now[klog_n] = 0;
    for (long i = 0; i < klog_n; i++) if (klog_now[i] == '\n') klog_now[i] = 0;
    EACH_LINE(l) if ((t = log_ms(l)) >= 0) last = t;
    return last;
}
static int started(const char *name, long from)
{
    char launch[120], crash[120], left[120], says[120], own[60] = "";
    long at = 0, win = 0;
    int nl = ksnprintf(launch, sizeof launch, "app: launch %s pid ", name), nc = ksnprintf(crash, sizeof crash, "app: crash %s status ", name);
    int nx = ksnprintf(left, sizeof left, "app: exit %s pid ", name), ns = ksnprintf(says, sizeof says, "app %s: ", name);
    for (int waited = 0; ; waited += 250) {
        const char *end = 0;
        long now = log_read(), t, t_end = 0;
        int code = 0, pid = 0;
        EACH_LINE(l) {
            if ((t = log_ms(l)) <= from) continue;
            const char *b = strchr(l, ']') + 1, *a;
            while (*b == ' ') b++;
            if (!pid && !strncmp(b, launch, (size_t)nl)) { pid = (int)kstrtol(b + nl, 0, 10); at = t; }
            else if (!end && !strncmp(b, crash, (size_t)nc)) { end = "crashed"; t_end = t; code = (int)kstrtol(b + nc, 0, 10); }
            else if (!end && pid && !strncmp(b, left, (size_t)nx) && (int)kstrtol(b + nx, 0, 10) == pid) {
                end = "ended by itself";
                t_end = t;
                if ((a = strstr(b, " status "))) code = (int)kstrtol(a + 8, 0, 10);
            }
            else if (!win && (a = strstr(b, "wl: toplevel ")) && (a = strstr(a, "\" app ")) && strstr(a, " map ") && !strstr(a, "devibuilder")) win = t;
        }
        if (end && (code || *end == 'c')) {
            say("%s DOES NOT RUN: it %s %ld.%ld s after its start, %s%d.\nWhat the system's log says about it:\n", name, end, (t_end - at) / 1000, (t_end - at) % 1000 / 100,
                code > 128 ? "by signal " : "with the exit status ", code > 128 ? code - 128 : code);
            ksnprintf(own, sizeof own, "linux: pid %d", pid);
            int lines = 0;
            EACH_LINE(l) {
                if (lines >= 25 || (t = log_ms(l)) < at || t > t_end) continue;
                const char *b = strchr(l, ']') + 1;
                while (*b == ' ') b++;
                if (strncmp(b, own, strlen(own)) && (strncmp(b, says, (size_t)ns) || !strncmp(b + ns, "ui: ", 4))) continue;
                if (strstr(b, ": code ") || strstr(b, ": stack ")) continue;
                say("%.300s\n", b);
                lines++;
            }
            say("Tell the owner that it does not run, and why. Starting it again gives the same.\n");
            return 1;
        }
        if (end) { say("%s was started and ended by itself after %ld.%ld s, without an error.\n", name, (t_end - at) / 1000, (t_end - at) % 1000 / 100); return 0; }
        if (win && now - win > 1500) { say("%s runs: a window opened %ld.%ld s after the start.\n", name, (win - (at ? at : from)) / 1000, (win - (at ? at : from)) % 1000 / 100); return 0; }
        if (!pid && waited >= 2500) { say("%s was running already; its window comes to the front.\n", name); return 0; }
        if (waited >= SEE_MS) { say("%s runs, but no window of it opened in %d s. Look with running_programs and system_log before you say that it works.\n", name, SEE_MS / 1000); return 0; }
        dv_sleep_ms(250);
    }
}

static void child(const struct card *c, int out)
{
    static char *av[512];
    static char *env[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", "USER=user", "LOGNAME=user", "LANG=C.UTF-8", "TERM=dumb", "XDG_RUNTIME_DIR=/run/user/0", 0 };
    struct { uint64_t handler, flags, restorer, mask; } dfl = { 0, 0, 0, 0 };
    uint64_t none = 0;
    uint8_t now[32];
    const struct plan *p = &c->p;
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    int in = dv_open("/dev/null", 0, 0);
    if (in >= 0) dv_syscall(NR_dup2, in, 0, 0, 0, 0, 0); else dv_close(0);
    dv_syscall(NR_dup2, out, 1, 0, 0, 0, 0);
    dv_syscall(NR_dup2, out, 2, 0, 0, 0, 0);
    for (int i = 3; i < 256; i++) dv_close(i);
    for (int s = 1; s < 32; s++) if (s != SIGKILL && s != 19) dv_syscall(13, s, (long)&dfl, 0, 8, 0, 0);
    dv_syscall(14, 2, (long)&none, 0, 8, 0, 0);             /* sigprocmask: nothing held back */
    act_seal(c, now);
    if (memcmp(now, c->seal, 32)) { say("The card was changed.\n"); dv_exit_group(125); }
    if (p->kind == K_CLEAN) dv_exit_group(do_clean(p));
    if (p->kind == K_PUT) dv_exit_group(do_put(p));
    if (p->kind == K_TRY) dv_exit_group(do_try(p));
    if (p->kind == K_JOB) dv_exit_group(do_job(p));
    if (p->kind != K_PROG && p->kind != K_START) dv_exit_group(do_file(p));
    int n = 0;
    for (char *a = p->argv.p; a < p->argv.p + p->argv.n && n < 511; a += strlen(a) + 1) av[n++] = a;
    if (n != p->argc) dv_exit_group(125);
    long r = dv_syscall(NR_chdir, (long)p->dir, 0, 0, 0, 0, 0), from = 0, pid;
    if (r < 0) r = dv_syscall(NR_chdir, (long)"/", 0, 0, 0, 0, 0);
    if (r >= 0 && p->kind == K_START && (from = log_read()) >= 0 && (pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0))) {
        int st = 0;
        if (pid < 0) { say("It could not be started: %s.\n", kstrerror((int)-pid)); dv_exit_group(125); }
        while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
        dv_exit_group(st ? (st >> 8 & 255 ? st >> 8 & 255 : 1) : started(av[2], from));      /* app launch NAME */
    }
    if (r >= 0) r = dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
    say("%s could not be started: %s.\n", av[0], kstrerror((int)-r));
    dv_exit_group(127);
}

/* ------------------------------------------------------------ in DeviBuilder */
static void running_file(char *f, size_t cap) { ksnprintf(f, cap, "%s/running", act_dir); }

int own_conf_snap(void) __attribute__((weak));               /* apps/keeper/own_conf.c, in the keeper: the settings before DeviBuilder's first change */
int own_conf_mark(int end) __attribute__((weak));            /* and what DeviBuilder itself writes into them (own.h) */
static int conf_marked;                                      /* own_conf_mark(0) was called for the action that runs (one runs at a time) */

int run_start(struct card *c)
{
    char f[300];
    /* what can write settings files: the settings as they are now are kept once, so that "Undo all DeviBuilder changes to DeviOS" can put them back;
     * and around each run what changes in them is DeviBuilder's, so that the undo takes back only that */
    conf_marked = 0;
    if (own_conf_snap && c->p.kind != K_START && c->p.kind != K_CLEAN && c->p.kind != K_TRY) {
        int e = own_conf_snap();
        if (e) klog(KLOG_WARN, "dv-builder: the settings could not be kept before an action (%d)", e);
        else if (own_conf_mark && !(e = own_conf_mark(0))) conf_marked = 1;
        else if (e) klog(KLOG_WARN, "dv-builder: the settings could not be looked at before an action (%d)", e);
    }
    ksnprintf(f, sizeof f, "%s/copies", act_dir);
    vfs_mkdir_p(f, 0700);
    ksnprintf(c->file, sizeof c->file, "%s/output-%d-%d", act_dir, dv_getpid(), c->id);
    dv_unlink(c->file);
    int fd = dv_open(c->file, 2 | DV_O_CREAT | O_EXCL | O_NOFOLLOW | DV_O_CLOEXEC | DV_O_APPEND, 0600);
    if (fd < 0) return fd;
    running_file(f, sizeof f);
    vfs_write_all(f, c->title.p, (size_t)c->title.n);
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) child(c, fd);
    dv_close(fd);
    if (pid < 0) { dv_unlink(c->file); dv_unlink(f); return (int)pid; }
    c->pid = (int)pid;
    c->t0 = clock_ms();
    klog(KLOG_INFO, "dv-builder: action %d started (pid %d)", c->id, c->pid);       /* not what it is: the talk stays out of the log */
    return 0;
}

/* the output file into c->out: text without control characters and colours; when it is long, its start and its end */
static void read_out(struct card *c)
{
    static char b[OUT_KEEP];
    struct was w;
    int fd = dv_open(c->file, O_NOFOLLOW | DV_O_CLOEXEC, 0);
    if (fd < 0 || file_was(c->file, &w)) { if (fd >= 0) dv_close(fd); return; }
    sb_free(&c->out);
    for (int part = 0; part < 2; part++) {
        int64_t from = 0, want = OUT_KEEP;
        if (part) {
            if (w.size <= OUT_KEEP) break;
            want = KMIN((int64_t)w.size - OUT_KEEP / 4, (int64_t)OUT_KEEP * 3 / 4);
            from = (int64_t)w.size - want;
            if (from > OUT_KEEP / 4) sb_put(&c->out, "\n[...]\n", -1);
        } else if (w.size > OUT_KEEP) want = OUT_KEEP / 4;
        long n = dv_syscall(17, fd, (long)b, (long)want, (long)from, 0, 0);     /* pread */
        for (long i = 0; i < n; i++) {
            uint8_t ch = (uint8_t)b[i];
            if (ch == 27) {                                 /* an escape sequence */
                if (i + 1 < n && b[i + 1] == '[') { i += 2; while (i < n && !((uint8_t)b[i] >= 0x40 && (uint8_t)b[i] < 0x7F)) i++; }
                else i++;
                continue;
            }
            if (ch == '\r') { if (i + 1 < n && b[i + 1] != '\n' && c->out.n && c->out.p[c->out.n - 1] != '\n') sb_put(&c->out, "\n", 1); continue; }
            if ((ch < 32 && ch != '\n' && ch != '\t') || ch == 127) continue;
            sb_put(&c->out, &b[i], 1);
        }
    }
    dv_close(fd);
}

void run_tick(struct card *c)
{
    int st = 0;
    struct was w;
    char f[300];
    uint64_t now = clock_ms();
    long r = dv_syscall(NR_wait4, c->pid, (long)&st, 1, 0, 0, 0);
    if (!file_was(c->file, &w) && (int64_t)w.size > OUT_MAX && !c->stop_ms) { c->lost = 1; act_stop(c->id); }
    if (!r || r == -EINTR) {
        if (!c->stop_ms && now - c->t0 > (uint64_t)c->p.limit_s * 1000) { c->lost = 1; act_stop(c->id); }
        else if (c->stop_ms && now - c->stop_ms > 5000) dv_kill(-c->pid, SIGKILL);
        read_out(c);
        return;
    }
    dv_kill(-c->pid, c->stop_ms ? SIGKILL : SIGTERM);       /* what it left running ends with it */
    read_out(c);
    dv_unlink(c->file);
    running_file(f, sizeof f);
    dv_unlink(f);
    c->t1 = clock_ms();
    c->code = r < 0 ? 0 : st & 127 ? 128 + (st & 127) : st >> 8 & 255;
    c->state = c->stop_ms && c->code ? ACT_STOPPED : c->code ? ACT_FAILED : ACT_DONE;
    if (c->state == ACT_DONE && r < 0) c->lost = 1;
    c->pid = 0;
    if (conf_marked && own_conf_mark) { conf_marked = 0; own_conf_mark(1); }
    klog(KLOG_INFO, "dv-builder: action %d ended (%d)", c->id, c->code);
    hist(c, c->state == ACT_DONE ? "done" : c->state == ACT_STOPPED ? "stopped" : "failed");
}

void act_stop(int id)
{
    struct card *c = card_of(id);
    if (!c) return;
    if (c->state == ACT_WAIT) { act_no(id); return; }
    if (c->state != ACT_RUN || c->stop_ms) return;
    c->stop_ms = clock_ms();
    dv_kill(-c->pid, SIGTERM);
}

/* ------------------------------------------------------------ cleaning up: the list the card shows and the run uses */
void run_clean_list(struct card *c, const char *dir, int days, int depth, int *files, uint64_t *bytes)
{
    int err;
    struct was top;
    if (depth > 6 || file_was(dir, &top) || !top.there || !S_ISDIR(top.mode)) return;       /* a link is not followed */
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &err);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    int64_t old = clock_time() - (int64_t)days * 86400;
    while (d && e && *files < 500 && vfs_readdir(d, e) == 1) {
        char p[ACT_PATH];
        struct was w;
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..") || (size_t)ksnprintf(p, sizeof p, "%s/%s", dir, e->name) >= 900) continue;
        if (!plain_text(e->name, (int)strlen(e->name), 0) || file_was(p, &w) || !w.there) continue;
        if (S_ISDIR(w.mode)) { run_clean_list(c, p, days, depth + 1, files, bytes); continue; }
        if (!S_ISREG(w.mode) || w.mtime > old || w.ctime > old || (depth == 0 && e->name[0] == '.')) continue;   /* /tmp/.X0-lock and the like stay */
        sb_fmt(&c->p.list, "%llu %llu %lld %s", (unsigned long long)w.ino, (unsigned long long)w.size, (long long)w.mtime, p);
        sb_put(&c->p.list, "", 1);
        sb_fmt(&c->exact, "%s%s", c->exact.n ? "\n" : "delete\n", p);
        ++*files;
        *bytes += w.size;
    }
    if (d) vfs_close(d);
    kmfree(e);
}
