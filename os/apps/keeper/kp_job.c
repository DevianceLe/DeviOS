/* kp_job.c -- programs that run for DeviBuilder's keeper (kp_int.h).  Each gets its arguments as they are, no shell, nothing
 * to read, and writes into a pipe that the window's loop watches: a program that hangs holds up nobody. */
#include "kp_int.h"

#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_close_range 436

static int nrun;                                             /* each has a place in the toolkit's list of 16 files */
#define RUN_MAX 5
int jobs_on(void) { return nrun; }

static int start(char *const *av, int (*fn)(void *), void *arg, int *rfd)
{
    int p[2], r = dv_pipe2(p, DV_O_CLOEXEC);
    if (r < 0) return r;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        int nul = dv_open("/dev/null", 0, 0);
        if (nul >= 0) dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
        dv_syscall(NR_dup2, p[1], 1, 0, 0, 0, 0);
        if (fn) {                                            /* a copy of us: of our files only 0, 1 and 2 stay, the windows and the pipes are the other one's */
            dv_syscall(NR_close_range, 3, 0xFFFFFFFFl, 0, 0, 0, 0);
            for (int i = 3; i < 256; i++) dv_close(i);
            dv_exit_group(fn(arg) & 255);
        }
        dv_syscall(NR_dup2, p[1], 2, 0, 0, 0, 0);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(p[1]);
    if (pid < 0) { dv_close(p[0]); return (int)pid; }
    *rfd = p[0];
    return (int)pid;
}

static int reap(int pid, int now)                            /* now: -1 when it has not ended yet */
{
    int st = 0;
    long r;
    do r = dv_syscall(NR_wait4, pid, (long)&st, now, 0, 0, 0); while (r == -EINTR);
    if (now && !r) return -1;
    return r < 0 ? 255 : st & 0x7f ? 128 + (st & 0x7f) : (st >> 8) & 0xff;
}

static void over(struct job *j, int rc)
{
    ui_unwatch_fd(j->fd);
    dv_close(j->fd);
    if (j->ln) { j->l[j->ln] = 0; j->ln = 0; if (j->line) j->line(j, j->l); }
    j->pid = 0;
    nrun--;
    view_dirty = 1;
    if (j->end) j->end(j, rc);                                  /* may start it again */
}

static void on_fd(int fd, int revents, void *arg)
{
    struct job *j = arg;
    char b[4096];
    (void)revents;
    long n = dv_read(fd, b, sizeof b);
    if (n == -EINTR || n == -EAGAIN) return;
    for (long i = 0; i < n; i++) {
        if (b[i] == '\n' || j->ln == (int)sizeof j->l - 1) { j->l[j->ln] = 0; j->ln = 0; if (j->line) j->line(j, j->l); if (b[i] == '\n') continue; }
        j->l[j->ln++] = b[i];
    }
    view_dirty = 1;
    if (n <= 0) over(j, reap(j->pid, 0));
}

static int go(struct job *j, char *const *av, int (*fn)(void *), void *arg)
{
    if (j->pid || nrun >= RUN_MAX) return -EBUSY;
    int r = start(av, fn, arg, &j->fd);
    if (r < 0) return r;
    j->pid = r;
    nrun++;
    j->ln = 0;
    j->t0 = clock_ms();
    j->killed = 0;
    watch_net();
    if (ui_watch_fd(j->fd, DV_POLLIN, on_fd, j)) klog(KLOG_ERR, TAG ": too many files to watch");
    return 0;
}
int job_start(struct job *j, char *const *av) { return go(j, av, 0, 0); }
int job_fork(struct job *j, int (*fn)(void *arg), void *arg) { return go(j, 0, fn, arg); }

void job_stop(struct job *j)
{
    if (!j->pid || j->killed) return;
    j->killed = clock_ms();
    dv_kill(j->pid, 15);
}

void job_tick(struct job *j)
{
    if (!j->pid) return;
    if (!j->killed && j->limit_ms && clock_ms() - j->t0 > (uint64_t)j->limit_ms) job_stop(j);
    if (!j->killed || clock_ms() - j->killed < 4000) return;
    dv_kill(j->pid, 9);
    j->killed = clock_ms();
    int rc = reap(j->pid, 1);                                /* gone, but a child of its holds the pipe: that is no reason to wait */
    if (rc >= 0) over(j, rc);
}

int job_quick(char *const *av, struct sb *out, int ms)
{
    int fd, pid = start(av, 0, 0, &fd), late = 0;
    if (pid < 0) return pid;
    for (uint64_t t0 = clock_ms(); ; ) {
        char b[4096];
        int left = ms - (int)(clock_ms() - t0);
        struct dv_pollfd p = { fd, DV_POLLIN, 0 };
        if (left <= 0) { late = 1; dv_kill(pid, 9); break; }
        if (dv_poll(&p, 1, left) <= 0) continue;
        long n = dv_read(fd, b, sizeof b);
        if (n == -EINTR) continue;
        if (n <= 0) break;
        if (out->n < (1 << 20)) sb_put(out, b, (int)n);
    }
    dv_close(fd);
    int rc = reap(pid, 0);
    return late ? -ETIMEDOUT : rc;
}

static const char *result(const struct sb *o)                /* after "result ", in its last line */
{
    const char *r = 0;
    for (const char *p = o->p; p; p = strstr(p + 1, "result ")) if (!strncmp(p, "result ", 7) && (p == o->p || p[-1] == '\n')) r = p + 7;
    return r;
}

int kit(struct sb *out, const char *a, const char *b, const char *c, const char *d)
{
    char *av[] = { (char *)"/usr/bin/appkit", (char *)a, (char *)b, (char *)c, (char *)d, 0 };
    int rc = job_quick(av, out, 10000);
    const char *r = result(out);
    if (!r) sb_fmt(out, "%sresult failed %s\n", out->n && out->p[out->n - 1] != '\n' ? "\n" : "",
                   rc == 127 ? "the program that builds apps (the package \"appkit\") is not on this computer" : rc == -ETIMEDOUT ? "it took too long" : "it did not say how it went");
    r = result(out);
    return r && !strncmp(r, "ok", 2);
}

const char *kit_why(const struct sb *out)
{
    static char t[300];
    const char *r = result(out);
    strlcpy(t, r && !strncmp(r, "failed ", 7) ? r + 7 : "", sizeof t);
    char *e = strchr(t, '\n');
    if (e) *e = 0;
    return t;
}

/* ------------------------------------------------------------ for own.c, which dv-recovery and dv-software link too */
#include "proc.h"
int proc_spawn(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt)
{
    (void)opt;                                               /* own.c wants one kind only: nobody's child, no files but the log */
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return (int)pid;
    int nul = dv_open("/dev/null", O_RDWR, 0);
    dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
    dv_syscall(NR_dup2, nul, 1, 0, 0, 0, 0);
    dv_syscall(NR_close_range, 3, 0xFFFFFFFFl, 0, 0, 0, 0);
    dv_syscall(112, 0, 0, 0, 0, 0, 0);                       /* setsid */
    dv_syscall(NR_execve, (long)path, (long)argv, (long)envp, 0, 0, 0);
    dv_exit_group(127);
    return -1;
}
int vfs_chmod(const char *path, uint32_t mode) { return (int)dv_syscall(90, (long)path, (long)mode, 0, 0, 0, 0); }
