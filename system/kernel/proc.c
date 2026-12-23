/* proc.c -- processes for the Unix terminal (proc.h). A process is a cooperative task (task.h) plus what
 * Unix gives a program: a pid, a parent, a process group and session, argv and environ, up to 32 file
 * descriptors (files, pipes, terminals), a working directory, signals and a Linux wait status. Native
 * programs are kernel functions registered with proc_register (they appear as /bin/NAME); ring-3 programs
 * are Linux ELF64 programs (linux.c; Signals are cooperative: sending one marks it pending and wakes the
 * target if it is blocked in a proc.c wait. The target acts on it at its next check point (p_read, p_write,
 * p_signal_pending, p_sleep_ms ...): stop signals stop it there; a fatal signal first makes the call return
 * -EINTR (so the program can clean up and return 128+sig), and kills it at the next check point if it
 * carries on. Its wait status says "killed by signal N" either way. */
#include "proc.h"
#include "shells.h"
#include "r3apps.h"
#include "vfs.h"
#include "task.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "mem.h"
#include "uproc.h"           /* Linux programs (linux.c) */
#include "module.h"
#include "kobj.h"            /* sockets, epoll, eventfd, memfd behind fds */
#include "uxmod.h"           /* uxc_file_gone, uxc_kick_obj (the objects are linux.ko's) */
#include <stdarg.h>

#define PIPE_SZ 65536
#define PF_VFS  1
#define PF_PIPE 2
#define PF_OBJ  3                    /* a kernel object (kobj.h) */

struct pipe {
    char *buf;
    uint32_t r, w;                   /* monotonic byte counts */
    int readers, writers;
    struct waitq rq, wq;
};
struct pfile {
    int refs;
    int kind;
    int flags;
    int wend;                        /* pipes: 1 = the write end */
    vfs_file *vf;
    struct pipe *pipe;
    struct tty *tty;
    char *path;                      /* the absolute path it was opened by (openat, fchdir) */
    const struct kobj_ops *ops;      /* PF_OBJ */
    void *obj;
};
struct proc {
    int pid, ppid, pgid, sid;
    int tid;
    char state;                      /* R S T Z */
    int status;                      /* wait status once Z */
    int stopsig, stop_reported, continued;
    int detached;                    /* spawned outside any process: proc_reap frees it */
    int fatal, fatal_notified;
    struct pfile *fd[PROC_FD_MAX];
    char cwd[VFS_PATH_MAX];
    char **env;
    int nenv, capenv;
    uint32_t sigpend, sigign, sigcatch;
    uint32_t sigdfl_child;        /* ignored here, but default in children (the interactive shell's) */
    uint32_t cloexec[PROC_FD_MAX / 32];   /* fds not inherited by children (bit per fd) */
    uint32_t umask;
    struct tty *ctty;
    char name[32], cmdline[128];
    uint64_t start_ms, slice_ms;
    struct waitq childq, contq, sleepq;
    struct waitq *blocked_on;
    const struct proc_prog *prog;
    int (*fn)(void *);
    void *fnarg;
    void (*fnfree)(void *);
    char *exe;                       /* ring 3: the binary's path */
    int argc;
    char **argv;
    struct uproc *ux;                /* a Linux program (linux.c) */
    int elf;                         /* exe is an ELF to start */
    int ux_fork;                     /* a forked Linux process: ux has its image */
    struct proc *next;
};
#define CLOEX(p, fd)     (((p)->cloexec[(fd) >> 5] >> ((fd) & 31)) & 1)
#define CLOEX_SET(p, fd) ((p)->cloexec[(fd) >> 5] |= 1u << ((fd) & 31))
#define CLOEX_CLR(p, fd) ((p)->cloexec[(fd) >> 5] &= ~(1u << ((fd) & 31)))
static struct proc *plist;
static int next_pid = 2;
static int proc_ready;

static struct proc *cur(void)
{
    return (struct proc *)task_user(task_self());
}
static struct proc *pfind(int pid)
{
    for (struct proc *p = plist; p; p = p->next) if (p->pid == pid) return p;
    return 0;
}
int proc_self(void) { struct proc *p = cur(); return p ? p->pid : 0; }
int p_getpid(void) { return proc_self(); }
int p_getppid(void) { struct proc *p = cur(); return p ? p->ppid : 0; }
int p_getpgrp(void) { struct proc *p = cur(); return p ? p->pgid : 0; }
int proc_alive(int pid) { struct proc *p = pfind(pid); return p && p->state != 'Z'; }
int proc_count(void) { int n = 0; for (struct proc *p = plist; p; p = p->next) n++; return n; }

/* ------------------------------------------------------------- registry */
#define PROG_MAX 192
static const struct proc_prog *progs[PROG_MAX];
static struct module *prog_mod[PROG_MAX];   /* the module a program belongs to (0 = the core's) */
static int nprogs;
const struct proc_prog *const *proc_progs = progs;
int proc_prog_count(void) { return nprogs; }
const struct proc_prog *proc_prog_at(int i) { return i >= 0 && i < nprogs ? progs[i] : 0; }

static ssize_t bin_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    const struct proc_prog *p = ctx;
    char t[96];
    int l = ksnprintf(t, sizeof t, "#!native %s\n", p->name);
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - off) n = (size_t)l - (size_t)off;
    memcpy(buf, t + off, n);
    return (ssize_t)n;
}
static uint64_t bin_size(void *ctx) { return strlen(((const struct proc_prog *)ctx)->name) + 10; }
static const struct vfs_node_ops bin_ops = { .read = bin_read, .size = bin_size };

static void proc_mod_gone(struct module *m, int handover);
int proc_register(const struct proc_prog *p) { return proc_register_mod(p, 0); }
int proc_register_mod(const struct proc_prog *p, struct module *owner)
{
    static int hooked;
    if (proc_find_prog(p->name)) return -EEXIST;
    if (nprogs >= PROG_MAX) return -ENOSPC;
    if (owner && !hooked) hooked = mod_on_gone(proc_mod_gone) == 0;
    prog_mod[nprogs] = owner;
    progs[nprogs++] = p;
    if (proc_ready) {
        char path[64];
        ksnprintf(path, sizeof path, "/bin/%s", p->name);
        vfs_synth_node(path, S_IFREG | 0755, 0, &bin_ops, (void *)p);
    }
    return 0;
}
int proc_unregister(const struct proc_prog *p)
{
    for (int i = 0; i < nprogs; i++) {
        if (progs[i] != p) continue;
        for (int k = i + 1; k < nprogs; k++) { progs[k - 1] = progs[k]; prog_mod[k - 1] = prog_mod[k]; }
        nprogs--;
        if (proc_ready) {
            char path[64];
            ksnprintf(path, sizeof path, "/bin/%s", p->name);
            vfs_synth_remove(path);
        }
        return 0;
    }
    return -ENOENT;
}
/* a module's commands go with it (unload, reload, crash) */
static void proc_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = nprogs - 1; i >= 0; i--)
        if (prog_mod[i] == m) proc_unregister(progs[i]);
}
/* a program's main; a module's runs through the module's guard (a crash in it ends the program, 139) */
static int prog_main(const struct proc_prog *pg, int argc, char **argv)
{
    struct module *m = 0;
    for (int i = 0; i < nprogs; i++) if (progs[i] == pg) m = prog_mod[i];
    if (!m) return pg->main(argc, argv);
    int rc = (int)mod_call(m, (const void *)(uintptr_t)pg->main, argc, (long)(uintptr_t)argv, 0, 0);
    return rc == -EFAULT ? 139 : rc == -ENODEV ? 127 : rc;
}
const struct proc_prog *proc_find_prog(const char *name)
{
    for (int i = 0; i < nprogs; i++) if (!strcmp(progs[i]->name, name)) return progs[i];
    return 0;
}

/* -------------------------------------------------------------- signals */
static const char *const sig_names[32] = {
    0, "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL", "USR1", "SEGV", "USR2", "PIPE",
    "ALRM", "TERM", "STKFLT", "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU", "URG", "XCPU", "XFSZ",
    "VTALRM", "PROF", "WINCH", "POLL", "PWR", "SYS" };
static const char *const sig_desc[32] = {
    0, "Hangup", "Interrupt", "Quit", "Illegal instruction", "Trace/breakpoint trap", "Aborted",
    "Bus error", "Floating point exception", "Killed", "User defined signal 1", "Segmentation fault",
    "User defined signal 2", "Broken pipe", "Alarm clock", "Terminated", "Stack fault", "Child exited",
    "Continued", "Stopped (signal)", "Stopped", "Stopped (tty input)", "Stopped (tty output)",
    "Urgent I/O condition", "CPU time limit exceeded", "File size limit exceeded",
    "Virtual timer expired", "Profiling timer expired", "Window changed", "I/O possible",
    "Power failure", "Bad system call" };
const char *proc_signame(int s) { return s > 0 && s < 32 ? sig_names[s] : "?"; }
const char *proc_sigdesc(int s) { return s > 0 && s < 32 ? sig_desc[s] : "Unknown signal"; }
int proc_signum(const char *n)
{
    if (k_isdigit((uint8_t)*n)) {
        char *e;
        long v = kstrtol(n, &e, 10);
        return *e || v < 0 || v > 31 ? -EINVAL : (int)v;
    }
    if (!strncasecmp(n, "SIG", 3)) n += 3;
    for (int i = 1; i < 32; i++) if (!strcasecmp(n, sig_names[i])) return i;
    return -EINVAL;
}
#define SIGBIT(s) (1u << (s))
#define STOPSIGS (SIGBIT(SIGSTOP) | SIGBIT(SIGTSTP) | SIGBIT(21) | SIGBIT(22))
#define DFL_IGNORE (SIGBIT(SIGCHLD) | SIGBIT(SIGCONT) | SIGBIT(23) | SIGBIT(28))

static void notify_parent(struct proc *p)
{
    struct proc *pp = pfind(p->ppid);
    if (pp) {
        waitq_wake_all(&pp->childq);
        if (!(pp->sigign & SIGBIT(SIGCHLD)) && (pp->sigcatch & SIGBIT(SIGCHLD))) {
            pp->sigpend |= SIGBIT(SIGCHLD);
            if (pp->ux) ux_signal_notify(pp, SIGCHLD, p->pid);
        }
    }
}
static void sig_send(struct proc *p, int sig)
{
    if (p->state == 'Z' || sig <= 0 || sig >= 32) return;
    if (sig == SIGKILL || sig == SIGCONT) {
        p->sigpend &= ~STOPSIGS;
        if (p->state == 'T') {
            p->state = 'R';
            p->continued = 1;
            waitq_wake_all(&p->contq);
            notify_parent(p);
        }
        if (sig == SIGCONT && !(p->sigcatch & SIGBIT(SIGCONT))) return;
    }
    if (SIGBIT(sig) & STOPSIGS) p->sigpend &= ~SIGBIT(SIGCONT);
    if (sig != SIGKILL && sig != SIGSTOP && (p->sigign & SIGBIT(sig))) return;
    if (!(p->sigcatch & SIGBIT(sig)) && (SIGBIT(sig) & DFL_IGNORE)) return;
    p->sigpend |= SIGBIT(sig);
    if (p->blocked_on) waitq_wake_all(p->blocked_on);
    if (p->state == 'T' && sig == SIGKILL) waitq_wake_all(&p->contq);
    if (p->ux) ux_signal_notify(p, sig, cur() ? cur()->pid : 0);   /* wake its threads */
}
int proc_kill(int pid, int sig)
{
    if (sig < 0 || sig >= 32) return -EINVAL;
    int found = 0;
    if (pid < -1 || pid == 0) {
        int g = pid ? -pid : p_getpgrp();
        for (struct proc *p = plist; p; p = p->next)
            if (p->pgid == g && p->state != 'Z') { found = 1; if (sig) sig_send(p, sig); }
    } else if (pid == -1) {
        for (struct proc *p = plist; p; p = p->next)
            if (p->state != 'Z' && p != cur()) { found = 1; if (sig) sig_send(p, sig); }
    } else {
        struct proc *p = pfind(pid);
        if (p && p->state != 'Z') { found = 1; if (sig) sig_send(p, sig); }
    }
    return found ? 0 : -ESRCH;
}
int proc_signal(int sig, int how)
{
    struct proc *p = cur();
    if (!p || sig <= 0 || sig >= 32 || sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
    int old = p->sigign & SIGBIT(sig) ? PROC_SIG_IGN : p->sigcatch & SIGBIT(sig) ? PROC_SIG_CATCH : PROC_SIG_DFL;
    p->sigign &= ~SIGBIT(sig);
    p->sigcatch &= ~SIGBIT(sig);
    if (how == PROC_SIG_IGN) { p->sigign |= SIGBIT(sig); p->sigpend &= ~SIGBIT(sig); }
    if (how == PROC_SIG_CATCH) p->sigcatch |= SIGBIT(sig);
    return old;
}
void proc_sig_children_default(uint32_t mask)
{
    struct proc *p = cur();
    if (p) p->sigdfl_child = mask;
}
int proc_sig_take(void)
{
    struct proc *p = cur();
    if (!p) return 0;
    uint32_t m = p->sigpend & p->sigcatch;
    for (int s = 1; s < 32; s++)
        if (m & SIGBIT(s)) { p->sigpend &= ~SIGBIT(s); return s; }
    return 0;
}

static void proc_finish(struct proc *p, int wstatus) __attribute__((noreturn));
static void do_stop(struct proc *p, int sig)
{
    p->state = 'T';
    p->stopsig = sig;
    p->stop_reported = 0;
    notify_parent(p);
    while (p->state == 'T' && !(p->sigpend & SIGBIT(SIGKILL)))
        waitq_wait(&p->contq);
    if (p->state == 'T') p->state = 'R';
}
/* the check point: 0, or a signal that interrupts the current call */
static int sig_poll(struct proc *p, int force)
{
    if (!p) return 0;
    for (;;) {
        uint32_t pend = p->sigpend;
        if (p->ux) pend &= ~ux_blocked_sigs();      /* the thread's signal mask */
        if (!pend) return 0;
        int s;
        for (s = 1; s < 32 && !(pend & SIGBIT(s)); s++) { }
        uint32_t b = SIGBIT(s);
        if ((b & STOPSIGS) && !(p->sigcatch & b)) {
            p->sigpend &= ~b;
            if (s == SIGSTOP || !(p->sigign & b)) do_stop(p, s);
            continue;
        }
        if (p->sigcatch & b) return s;
        if ((b & DFL_IGNORE) || (p->sigign & b)) { p->sigpend &= ~b; continue; }
        p->fatal = s;
        if (p->ux) return s;             /* linux.c unwinds the program */
        if (force || p->fatal_notified) proc_finish(p, s);
        p->fatal_notified = 1;
        return s;
    }
}
int p_signal_pending(void)
{
    struct proc *p = cur();
    return p ? sig_poll(p, 0) : 0;
}
/* block on q (proc-aware): 0 woken, -ETIMEDOUT, -EINTR (a signal) */
int proc_block(struct waitq *q, uint32_t ms);
#define pwait proc_block
int proc_block(struct waitq *q, uint32_t ms)
{
    struct proc *p = cur();
    if (task_in_main()) return -EAGAIN;
    if (p && sig_poll(p, 0)) return -EINTR;
    struct uthread *ut = p && p->ux ? ux_cur() : 0;   /* per-thread wake-ups */
    if (ut && ux_should_stop()) return -EINTR;
    if (p) p->blocked_on = q;
    if (ut) ut->blocked_on = q;
    int r = waitq_wait_ms(q, ms);
    if (p) p->blocked_on = 0;
    if (ut) ut->blocked_on = 0;
    if (p && sig_poll(p, 0)) return -EINTR;
    if (ut && ux_should_stop()) return -EINTR;
    return r == -EINTR ? -EINTR : r;
}
/* yield when this process has run ~10 ms without blocking */
static void slice(struct proc *p)
{
    uint64_t now = clock_ms();
    if (p && now - p->slice_ms >= 10) {
        task_yield();
        p->slice_ms = clock_ms();
    }
}
int p_sleep_ms(uint32_t ms)
{
    struct proc *p = cur();
    uint64_t end = clock_ms() + ms;
    if (!p) { task_sleep_ms(ms); return 0; }
    for (;;) {
        uint64_t now = clock_ms();
        if (now >= end) return 0;
        int r = pwait(&p->sleepq, (uint32_t)(end - now));
        if (r == -EINTR) return -EINTR;
        if (r == -EAGAIN) return 0;
    }
}

/* ---------------------------------------------------------------- files */
static struct pfile *pf_new(int kind)
{
    struct pfile *f = kzalloc(sizeof *f);
    if (f) { f->refs = 1; f->kind = kind; }
    return f;
}
static void pf_put(struct pfile *f)
{
    if (!f || --f->refs > 0) return;
    kmfree(f->path);
    uxc_file_gone(f);
    if (f->kind == PF_VFS) vfs_close(f->vf);
    else if (f->kind == PF_OBJ) { if (f->ops->release) f->ops->release(f->obj); }
    else {
        struct pipe *pp = f->pipe;
        if (f->wend) { pp->writers--; waitq_wake_all(&pp->rq); }
        else { pp->readers--; waitq_wake_all(&pp->wq); }
        uxc_kick_obj(pp);
        if (!pp->readers && !pp->writers) { kmfree(pp->buf); kmfree(pp); }
    }
    kmfree(f);
}
static struct tty *vf_tty(vfs_file *vf)
{
    struct tty *t = 0;
    if (vfs_ioctl(vf, TTY_IOC_GET, &t) == 0) return t;
    return 0;
}
static struct pfile *getf(struct proc *p, int fd)
{
    if (!p || fd < 0 || fd >= PROC_FD_MAX) return 0;
    return p->fd[fd];
}
static int fd_alloc(struct proc *p, int from)
{
    for (int i = from; i < PROC_FD_MAX; i++) if (!p->fd[i]) return i;
    return -EMFILE;
}
int p_abspath(const char *path, char *out, size_t cap)
{
    struct proc *p = cur();
    char tmp[VFS_PATH_MAX * 2];
    if (!path || !*path) return -ENOENT;
    if (path[0] == '/') strlcpy(tmp, path, sizeof tmp);
    else ksnprintf(tmp, sizeof tmp, "%s/%s", p ? p->cwd : "/", path);
    /* normalise . and .. lexically (symlinks are the VFS's business) */
    char *comp[256];
    int n = 0;
    for (char *s = tmp; *s; ) {
        while (*s == '/') s++;
        if (!*s) break;
        char *e = s;
        while (*e && *e != '/') e++;
        char c = *e;
        *e = 0;
        if (!strcmp(s, ".")) { }
        else if (!strcmp(s, "..")) { if (n) n--; }
        else if (n < 256) comp[n++] = s;
        s = c ? e + 1 : e;
    }
    size_t o = 0;
    if (!n) { if (cap < 2) return -ENAMETOOLONG; strlcpy(out, "/", cap); return 0; }
    for (int i = 0; i < n; i++) {
        size_t l = strlen(comp[i]);
        if (o + l + 2 > cap) return -ENAMETOOLONG;
        out[o++] = '/';
        memcpy(out + o, comp[i], l);
        o += l;
    }
    out[o] = 0;
    return 0;
}
/* /dev/fd/N, /dev/stdin, /dev/stdout, /dev/stderr: N, else -1 */
static int dev_fd_num(const char *abs)
{
    if (!strcmp(abs, "/dev/stdin")) return 0;
    if (!strcmp(abs, "/dev/stdout")) return 1;
    if (!strcmp(abs, "/dev/stderr")) return 2;
    if (strncmp(abs, "/dev/fd/", 8) || !abs[8]) return -1;
    int n = 0;
    for (const char *s = abs + 8; *s; s++) {
        if (*s < '0' || *s > '9' || n >= PROC_FD_MAX) return -1;
        n = n * 10 + (*s - '0');
    }
    return n;
}
int p_open(const char *path, int flags, uint32_t mode)
{
    struct proc *p = cur();
    char abs[VFS_PATH_MAX];
    int e = p_abspath(path, abs, sizeof abs);
    if (e) return e;
    if (!p) return -ENOSYS;
    /* opening /dev/fd/N gives a new descriptor for the file fd N has open, at open time, as
     * Linux does.  The nodes' read/write forward to fd N, which loops forever once fd N is that very node:
     * bash's `exec 3< <(cmd)` opens /dev/fd/3 and moves the result to fd 3 (a kernel stack overflow
     * that corrupted the heap: the panics in ux_cur) */
    int dn = dev_fd_num(abs);
    if (dn >= 0) {
        if (dn >= PROC_FD_MAX || !getf(p, dn)) return -ENOENT;
        return p_dup(dn);
    }
    /* the fd number is taken only once the file is open. a number taken before it was free in the table
 * meanwhile, so another thread's open or socket got the same one and one file overwrote the other (Firefox:
 * EBADF reading fonts.conf, connecting to Wayland) */
    vfs_file *vf = vfs_open(abs, flags, mode & ~p->umask, &e);
    if (!vf) return e;
    struct pfile *f = pf_new(PF_VFS);
    if (!f) { vfs_close(vf); return -ENOMEM; }
    f->vf = vf;
    f->flags = flags;
    f->tty = vf_tty(vf);
    f->path = kstrdup(abs);
    int fd = fd_alloc(p, 0);
    if (fd < 0) { pf_put(f); return fd; }
    p->fd[fd] = f;
    return fd;
}
int p_close(int fd)
{
    struct proc *p = cur();
    struct pfile *f = getf(p, fd);
    if (!f) return -EBADF;
    p->fd[fd] = 0;
    CLOEX_CLR(p, fd);
    pf_put(f);
    return 0;
}
int proc_fd_cloexec(int fd, int on)
{
    struct proc *p = cur();
    if (!getf(p, fd)) return -EBADF;
    if (on) CLOEX_SET(p, fd);
    else CLOEX_CLR(p, fd);
    return 0;
}
int p_dup(int fd)
{
    struct proc *p = cur();
    struct pfile *f = getf(p, fd);
    if (!f) return -EBADF;
    int n = fd_alloc(p, 0);
    if (n < 0) return n;
    f->refs++;
    p->fd[n] = f;
    return n;
}
/* the fd store (session.h).  An open file held by the session
 * manager across an app's restart: a reference on the process's open file
 * description, installed later into the next instance. */
void *proc_fd_ref(int fd)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return 0;
    f->refs++;
    return f;
}
int proc_fd_install(void *ref)
{
    struct proc *p = cur();
    struct pfile *f = ref;
    if (!p || !f) return -EBADF;
    int n = fd_alloc(p, 3);
    if (n < 0) return n;
    p->fd[n] = f;
    return n;
}
void proc_fd_unref(void *ref) { pf_put(ref); }
int p_dup2(int fd, int fd2)
{
    struct proc *p = cur();
    struct pfile *f = getf(p, fd);
    if (!f || fd2 < 0 || fd2 >= PROC_FD_MAX) return -EBADF;
    if (fd == fd2) return fd2;
    f->refs++;
    pf_put(p->fd[fd2]);
    p->fd[fd2] = f;
    CLOEX_CLR(p, fd2);
    return fd2;
}
int proc_fd_dupfrom(int fd, int minfd)          /* F_DUPFD */
{
    struct proc *p = cur();
    struct pfile *f = getf(p, fd);
    if (!f) return -EBADF;
    int n = fd_alloc(p, minfd);
    if (n < 0) return n;
    f->refs++;
    p->fd[n] = f;
    return n;
}
int p_pipe(int fds[2])
{
    struct proc *p = cur();
    if (!p) return -ENOSYS;
    int a = fd_alloc(p, 0);
    if (a < 0) return a;
    p->fd[a] = (struct pfile *)1;
    int b = fd_alloc(p, 0);
    p->fd[a] = 0;
    if (b < 0) return b;
    struct pipe *pp = kzalloc(sizeof *pp);
    struct pfile *r = pf_new(PF_PIPE), *w = pf_new(PF_PIPE);
    char *buf = kmalloc(PIPE_SZ);
    if (!pp || !r || !w || !buf) { kmfree(pp); kmfree(r); kmfree(w); kmfree(buf); return -ENOMEM; }
    pp->buf = buf;
    pp->readers = pp->writers = 1;
    r->pipe = w->pipe = pp;
    w->wend = 1;
    w->flags = O_WRONLY;
    p->fd[a] = r;
    p->fd[b] = w;
    fds[0] = a;
    fds[1] = b;
    return 0;
}
static ssize_t pipe_read(struct pfile *f, char *buf, size_t n)
{
    struct pipe *pp = f->pipe;
    if (f->wend) return -EBADF;
    while (pp->w == pp->r) {
        if (!pp->writers) return 0;
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        int r = pwait(&pp->rq, 0);
        if (r == -EINTR || r == -EAGAIN) return r;
    }
    uint32_t avail = pp->w - pp->r;
    if (n > avail) n = avail;
    size_t done = 0;
    while (done < n) {
        uint32_t off = pp->r % PIPE_SZ, run = PIPE_SZ - off;
        if (run > n - done) run = (uint32_t)(n - done);
        memcpy(buf + done, pp->buf + off, run);
        pp->r += run;
        done += run;
    }
    waitq_wake_all(&pp->wq);
    uxc_kick_obj(pp);
    return (ssize_t)done;
}
static ssize_t pipe_write(struct proc *p, struct pfile *f, const char *buf, size_t n)
{
    struct pipe *pp = f->pipe;
    size_t done = 0;
    if (!f->wend) return -EBADF;
    while (done < n) {
        if (!pp->readers) {
            if (p) sig_send(p, SIGPIPE);
            if (p) sig_poll(p, 0);
            return done ? (ssize_t)done : -EPIPE;
        }
        uint32_t space = PIPE_SZ - (pp->w - pp->r);
        if (!space) {
            if (f->flags & O_NONBLOCK) return done ? (ssize_t)done : -EAGAIN;
            waitq_wake_all(&pp->rq);
            int r = pwait(&pp->wq, 0);
            if (r == -EINTR || r == -EAGAIN) return done ? (ssize_t)done : r;
            continue;
        }
        uint32_t off = pp->w % PIPE_SZ, run = PIPE_SZ - off;
        if (run > space) run = space;
        if (run > n - done) run = (uint32_t)(n - done);
        memcpy(pp->buf + off, buf + done, run);
        pp->w += run;
        done += run;
    }
    waitq_wake_all(&pp->rq);
    uxc_kick_obj(pp);
    return (ssize_t)done;
}
ssize_t p_read(int fd, void *buf, size_t n)
{
    struct proc *p = cur();
    if (!p) return 0;
    if (sig_poll(p, 0)) return -EINTR;
    slice(p);
    struct pfile *f = getf(p, fd);
    if (!f) return -EBADF;
    f->refs++;                               /* a sleep on the disk may see another thread close fd */
    ssize_t r;
    if (f->kind == PF_PIPE) r = pipe_read(f, buf, n);
    else if (f->kind == PF_OBJ) r = f->ops->read ? f->ops->read(f->obj, buf, n, f->flags) : -EINVAL;
    else r = vfs_read(f->vf, buf, n);
    pf_put(f);
    if (r == -EINTR) sig_poll(p, 0);
    return r;
}
ssize_t p_write(int fd, const void *buf, size_t n)
{
    struct proc *p = cur();
    if (!p) {                                /* not a process: the log */
        if (fd == 1 || fd == 2) for (size_t i = 0; i < n; i++) dbg_putc(((const char *)buf)[i]);
        return (ssize_t)n;
    }
    if (sig_poll(p, 0)) return -EINTR;
    slice(p);
    struct pfile *f = getf(p, fd);
    if (!f) return -EBADF;
    if (f->kind == PF_PIPE) return pipe_write(p, f, buf, n);
    if (f->kind == PF_OBJ) {
        ssize_t r = f->ops->write ? f->ops->write(f->obj, buf, n, f->flags) : -EINVAL;
        if (r == -EPIPE) { sig_send(p, SIGPIPE); sig_poll(p, 0); }
        else if (r == -EINTR) sig_poll(p, 0);
        return r;
    }
    size_t done = 0;
    f->refs++;                               /* a sleep on the disk may see another thread close fd */
    while (done < n) {
        ssize_t r = vfs_write(f->vf, (const char *)buf + done, n - done);
        if (r < 0) {
            if (r == -EINTR) sig_poll(p, 0);
            pf_put(f);
            return done ? (ssize_t)done : r;
        }
        if (!r) break;
        done += (size_t)r;
    }
    pf_put(f);
    return (ssize_t)done;
}
int64_t p_lseek(int fd, int64_t off, int whence)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    if (f->kind == PF_PIPE) return -ESPIPE;
    if (f->kind == PF_OBJ) return f->ops->seek ? f->ops->seek(f->obj, off, whence) : -ESPIPE;
    return vfs_seek(f->vf, off, whence);
}
int p_fstat(int fd, struct vfs_stat *st)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    if (f->kind == PF_PIPE) {
        memset(st, 0, sizeof *st);
        st->mode = S_IFIFO | 0600;
        st->ino = (uint64_t)(uintptr_t)f->pipe & 0xFFFFFF;
        st->size = f->pipe->w - f->pipe->r;
        st->blksize = 4096;
        st->nlink = 1;
        return 0;
    }
    if (f->kind == PF_OBJ) {
        memset(st, 0, sizeof *st);
        st->mode = 0600;
        st->ino = (uint64_t)(uintptr_t)f->obj & 0xFFFFFFF;
        st->blksize = 4096;
        st->nlink = 1;
        return f->ops->stat ? f->ops->stat(f->obj, st) : 0;
    }
    return vfs_fstat(f->vf, st);
}
int p_stat(const char *path, struct vfs_stat *st)
{
    char abs[VFS_PATH_MAX];
    int e = p_abspath(path, abs, sizeof abs);
    return e ? e : vfs_stat(abs, st);
}
int p_lstat(const char *path, struct vfs_stat *st)
{
    char abs[VFS_PATH_MAX];
    int e = p_abspath(path, abs, sizeof abs);
    return e ? e : vfs_lstat(abs, st);
}
int p_isatty(int fd)
{
    struct pfile *f = getf(cur(), fd);
    return f && f->kind == PF_VFS && f->tty;
}
int proc_fd_kind(int fd)
{
    struct pfile *f = getf(cur(), fd);
    return !f ? 0 : f->kind == PF_PIPE ? 2 : f->kind == PF_OBJ ? 4 : f->tty ? 3 : 1;
}
vfs_file *p_file(int fd)
{
    struct pfile *f = getf(cur(), fd);
    return f && f->kind == PF_VFS ? f->vf : 0;
}
int p_chdir(const char *path)
{
    struct proc *p = cur();
    char abs[VFS_PATH_MAX];
    struct vfs_stat st;
    int e = p_abspath(path, abs, sizeof abs);
    if (e) return e;
    if ((e = vfs_stat(abs, &st))) return e;
    if (!S_ISDIR(st.mode)) return -ENOTDIR;
    if (p) strlcpy(p->cwd, abs, sizeof p->cwd);
    return 0;
}

int proc_cwd_of(int pid, char *buf, size_t cap)
{
    struct proc *p = pfind(pid);
    if (!p) return -ESRCH;
    if (strlen(p->cwd) + 1 > cap) return -ERANGE;
    strlcpy(buf, p->cwd, cap);
    return 0;
}
int p_getcwd(char *buf, size_t cap)
{
    struct proc *p = cur();
    const char *c = p ? p->cwd : "/";
    if (strlen(c) + 1 > cap) return -ERANGE;
    strlcpy(buf, c, cap);
    return 0;
}
uint32_t p_umask(uint32_t m)
{
    struct proc *p = cur();
    if (!p) return 022;
    uint32_t o = p->umask;
    p->umask = m & 0777;
    return o;
}

/* ---------------------------------------------------------- environment */
static int env_find(struct proc *p, const char *name, size_t nl)
{
    for (int i = 0; i < p->nenv; i++)
        if (!strncmp(p->env[i], name, nl) && p->env[i][nl] == '=') return i;
    return -1;
}
const char *p_getenv(const char *name)
{
    struct proc *p = cur();
    if (!p) return 0;
    int i = env_find(p, name, strlen(name));
    return i < 0 ? 0 : p->env[i] + strlen(name) + 1;
}
static int env_put(struct proc *p, char *kv)
{
    size_t nl = (size_t)(strchr(kv, '=') - kv);
    int i = env_find(p, kv, nl);
    if (i >= 0) { kmfree(p->env[i]); p->env[i] = kv; return 0; }
    if (p->nenv + 2 > p->capenv) {
        int nc = p->capenv ? p->capenv * 2 : 32;
        char **ne = krealloc(p->env, sizeof(char *) * (size_t)nc);
        if (!ne) { kmfree(kv); return -ENOMEM; }
        p->env = ne;
        p->capenv = nc;
    }
    p->env[p->nenv++] = kv;
    p->env[p->nenv] = 0;
    return 0;
}
int p_setenv(const char *name, const char *value, int overwrite)
{
    struct proc *p = cur();
    if (!p || !*name || strchr(name, '=')) return -EINVAL;
    if (!overwrite && env_find(p, name, strlen(name)) >= 0) return 0;
    size_t a = strlen(name), b = strlen(value);
    char *kv = kmalloc(a + b + 2);
    if (!kv) return -ENOMEM;
    memcpy(kv, name, a);
    kv[a] = '=';
    memcpy(kv + a + 1, value, b + 1);
    return env_put(p, kv);
}
int p_unsetenv(const char *name)
{
    struct proc *p = cur();
    if (!p) return -EINVAL;
    int i = env_find(p, name, strlen(name));
    if (i >= 0) {
        kmfree(p->env[i]);
        p->env[i] = p->env[--p->nenv];
        p->env[p->nenv] = 0;
    }
    return 0;
}
char **p_environ(void)
{
    static char *empty[1];
    struct proc *p = cur();
    return p && p->env ? p->env : empty;
}

/* ------------------------------------------------------------- printing */
int p_dprintf(int fd, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof buf) {
        char *big = kmalloc((size_t)n + 1);
        if (!big) return -ENOMEM;
        va_start(ap, fmt);
        kvsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        p_write(fd, big, (size_t)n);
        kmfree(big);
        return n;
    }
    p_write(fd, buf, (size_t)n);
    return n;
}
int p_printf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof buf) {
        char *big = kmalloc((size_t)n + 1);
        if (!big) return -ENOMEM;
        va_start(ap, fmt);
        kvsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        p_write(1, big, (size_t)n);
        kmfree(big);
        return n;
    }
    p_write(1, buf, (size_t)n);
    return n;
}
int out_str(int fd, const char *s) { return (int)p_write(fd, s, strlen(s)); }
void cmd_err(const char *prog, const char *what, int err)
{
    if (what) p_dprintf(2, "%s: %s: %s\n", prog, what, kstrerror(err));
    else p_dprintf(2, "%s: %s\n", prog, kstrerror(err));
}
int cmd_usage_err(const char *prog, const char *msg)
{
    p_dprintf(2, "%s: %s\nTry '%s --help' for more information.\n", prog, msg, prog);
    return 2;
}
void lr_init(struct lr *r, int fd) { memset(r, 0, sizeof *r); r->fd = fd; }
long lr_get(struct lr *r, int *had_nl)
{
    size_t l = 0;
    if (had_nl) *had_nl = 0;
    for (;;) {
        if (r->pos >= r->len) {
            if (r->eof) break;
            if (!r->buf) { r->cap = 16384; r->buf = kmalloc(r->cap); if (!r->buf) return -1; }
            ssize_t n = p_read(r->fd, r->buf, r->cap);
            if (n <= 0) { r->eof = 1; break; }
            r->len = (size_t)n;
            r->pos = 0;
        }
        char *s = r->buf + r->pos, *e = memchr(s, '\n', r->len - r->pos);
        size_t take = e ? (size_t)(e - s) : r->len - r->pos;
        if (l + take + 1 > r->lcap) {
            size_t nc = r->lcap ? r->lcap : 256;
            while (nc < l + take + 1) nc *= 2;
            char *nl = krealloc(r->line, nc);
            if (!nl) return -1;
            r->line = nl;
            r->lcap = nc;
        }
        memcpy(r->line + l, s, take);
        l += take;
        r->pos += take;
        if (e) { r->pos++; if (had_nl) *had_nl = 1; r->line[l] = 0; return (long)l; }
    }
    if (!l) return -1;
    r->line[l] = 0;
    return (long)l;
}
void lr_free(struct lr *r) { kmfree(r->buf); kmfree(r->line); r->buf = r->line = 0; }
int bw_flush(struct bw *w)
{
    if (w->n && !w->err) {
        ssize_t r = p_write(w->fd, w->buf, (size_t)w->n);
        if (r < 0) w->err = (int)r;
    }
    w->n = 0;
    return w->err;
}
void bw_put(struct bw *w, const void *s, size_t n)
{
    const char *c = s;
    while (n) {
        if (w->n == (int)sizeof w->buf) bw_flush(w);
        size_t k = sizeof w->buf - (size_t)w->n;
        if (k > n) k = n;
        memcpy(w->buf + w->n, c, k);
        w->n += (int)k;
        c += k;
        n -= k;
    }
}
void bw_str(struct bw *w, const char *s) { bw_put(w, s, strlen(s)); }
void bw_ch(struct bw *w, char c) { if (w->n == (int)sizeof w->buf) bw_flush(w); w->buf[w->n++] = c; }
void bw_printf(struct bw *w, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    bw_put(w, buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
}

/* -------------------------------------------------------------- termios */
int p_tcgetattr(int fd, struct p_termios *t)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    if (!f->tty) return -ENOTTY;
    return vfs_ioctl(f->vf, TTY_TCGETS, t);
}
int p_tcsetattr(int fd, const struct p_termios *t)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    if (!f->tty) return -ENOTTY;
    return vfs_ioctl(f->vf, TTY_TCSETS, (void *)t);
}
int p_winsize(int fd, int *rows, int *cols)
{
    struct pfile *f = getf(cur(), fd);
    struct tty_winsize ws;
    if (!f) return -EBADF;
    if (!f->tty) return -ENOTTY;
    int e = vfs_ioctl(f->vf, TTY_TIOCGWINSZ, &ws);
    if (e) return e;
    if (rows) *rows = ws.rows;
    if (cols) *cols = ws.cols;
    return 0;
}
int p_tcsetpgrp(int fd, int pgid)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    if (!f->tty) return -ENOTTY;
    return vfs_ioctl(f->vf, TTY_TIOCSPGRP, &pgid);
}
int p_setpgid(int pid, int pgid)
{
    struct proc *p = pid ? pfind(pid) : cur();
    if (!p) return -ESRCH;
    p->pgid = pgid ? pgid : p->pid;
    return 0;
}
/* a group leader may not (EPERM, as Linux). git detaches its background maintenance this way. Sessions are
 * not tracked apart from groups: getsid answers the group. */
int p_setsid(void)
{
    struct proc *p = cur();
    if (!p) return -ESRCH;
    if (p->pgid == p->pid) return -EPERM;
    p->pgid = p->pid;
    p->ctty = 0;
    return p->pid;
}
int p_tty_name(int fd, char *buf, size_t cap)
{
    struct pfile *f = getf(cur(), fd);
    if (!f || !f->tty) return -ENOTTY;
    return tty_path(f->tty, buf, cap) < 0 ? -ENOTTY : 0;
}
int p_open_tty(void)
{
    struct proc *p = cur();
    char path[32];
    if (!p || !p->ctty) return -ENXIO;
    tty_path(p->ctty, path, sizeof path);
    return p_open(path, O_RDWR, 0);
}

/* ------------------------------------------------------------ processes */
static void free_strv(char **v)
{
    if (!v) return;
    for (char **s = v; *s; s++) kmfree(*s);
    kmfree(v);
}
static char **copy_strv(char *const *v, int *count)
{
    int n = 0;
    if (v) while (v[n]) n++;
    char **o = kmalloc(sizeof(char *) * (size_t)(n + 1));
    if (!o) return 0;
    for (int i = 0; i < n; i++) {
        o[i] = kstrdup(v[i]);
        if (!o[i]) { o[i] = 0; free_strv(o); return 0; }
    }
    o[n] = 0;
    if (count) *count = n;
    return o;
}
static void proc_free(struct proc *p)
{
    struct proc **pp = &plist;
    while (*pp && *pp != p) pp = &(*pp)->next;
    if (*pp) *pp = p->next;
    int tid = p->tid < 0 ? -p->tid : p->tid;
    if (tid > 0) task_join(tid, 0);
    kmfree(p);
}
/* frees orphans that ended (their parent is gone) */
static int proc_poll(void *arg)
{
    (void)arg;
    shells_ready();                 /* once; after a live patch, on the first pass */
    for (struct proc *p = plist, *n; p; p = n) {
        n = p->next;
        if (p->tid < 0 && p->state == 'Z' && !task_alive(-p->tid)) proc_free(p);
    }
    return 0;
}
static void proc_finish(struct proc *p, int wstatus)
{
    if (p->fatal && PROC_WIFEXITED(wstatus)) wstatus = p->fatal;
    for (int i = 0; i < PROC_FD_MAX; i++) { pf_put(p->fd[i]); p->fd[i] = 0; }
    free_strv(p->env);
    p->env = 0;
    free_strv(p->argv);
    p->argv = 0;
    kmfree(p->exe);
    p->exe = 0;
    if (p->fnfree) p->fnfree(p->fnarg);
    p->fnfree = 0;
    for (struct proc *c = plist, *n; c; c = n) {
        n = c->next;
        if (c->ppid == p->pid) {
            c->ppid = 1;
            if (c->state == 'Z' && !c->detached) proc_free(c);
        }
    }
    p->status = wstatus;
    p->state = 'Z';
    struct proc *pp = pfind(p->ppid);
    if (pp) notify_parent(p);
    task_set_user(p->tid, 0);
    if (!pp && !p->detached) p->tid = -p->tid;   /* an orphan: proc_poll frees it */
    task_exit(0);
}
void p_exit(int status)
{
    struct proc *p = cur();
    if (!p) task_exit(status);
    proc_finish(p, (status & 0xFF) << 8);
}

int power_stopping(void);                       /* power.c (net.h) */
static struct proc *proc_new(struct proc *parent, const char *name)
{
    if (power_stopping()) {                     /* no new programs once a shutdown started */
        klog(KLOG_NOTICE, "proc: %s not started: the computer is shutting down", name);
        return 0;
    }
    struct proc *p = kzalloc(sizeof *p);
    if (!p) return 0;
    p->pid = next_pid++;
    p->ppid = parent ? parent->pid : 1;
    p->pgid = parent ? parent->pgid : p->pid;
    p->sid = parent ? parent->sid : p->pid;
    p->state = 'R';
    p->detached = !parent;
    p->umask = parent ? parent->umask : 022;
    p->ctty = parent ? parent->ctty : 0;
    p->sigign = parent ? parent->sigign & ~parent->sigdfl_child : 0;
    strlcpy(p->cwd, parent ? parent->cwd : "/", sizeof p->cwd);
    strlcpy(p->name, name, sizeof p->name);
    p->start_ms = clock_ms();
    struct proc **pp = &plist;
    while (*pp) pp = &(*pp)->next;
    *pp = p;
    return p;
}
static void proc_set_cmdline(struct proc *p, char *const argv[])
{
    size_t o = 0;
    for (int i = 0; argv && argv[i] && o + 1 < sizeof p->cmdline; i++) {
        if (i) p->cmdline[o++] = ' ';
        o += strlcpy(p->cmdline + o, argv[i], sizeof p->cmdline - o);
        if (o >= sizeof p->cmdline) o = sizeof p->cmdline - 1;
    }
    p->cmdline[o] = 0;
}
static int setup_fds(struct proc *p, struct proc *parent, const struct proc_spawn_opts *opt)
{
    if (parent)
        for (int i = 0; i < PROC_FD_MAX; i++) {
            int src = i;
            if (opt && i == 0 && opt->fd_in >= 0) src = opt->fd_in;
            if (opt && i == 1 && opt->fd_out >= 0) src = opt->fd_out;
            if (opt && i == 2 && opt->fd_err >= 0) src = opt->fd_err;
            if (src == i && CLOEX(parent, i)) continue;
            struct pfile *f = getf(parent, src);
            if (f) { f->refs++; p->fd[i] = f; }
        }
    if (opt && opt->cwd) {
        char abs[VFS_PATH_MAX];
        if (p_abspath(opt->cwd, abs, sizeof abs) == 0) strlcpy(p->cwd, abs, sizeof p->cwd);
    }
    if (opt && opt->pgid == -1) p->pgid = p->pid;
    else if (opt && opt->pgid > 0) p->pgid = opt->pgid;
    if (opt && (opt->flags & PROC_SPAWN_NO_TTY)) p->ctty = 0;
    return 0;
}
static void proc_task_main(void *arg)
{
    struct proc *p = arg;
    int rc;
    p->slice_ms = clock_ms();
    if (p->prog) {
        if (p->argc > 1 && !strcmp(p->argv[1], "--help") && p->prog->usage) {
            out_str(1, p->prog->usage);
            rc = 0;
        } else {
            rc = prog_main(p->prog, p->argc, p->argv);
        }
    } else if (p->fn) {
        rc = p->fn(p->fnarg);
    } else if (p->ux_fork) {
        rc = ux_fork_main(p);                       /* a forked Linux process */
    } else if (p->elf) {
        rc = ux_exec_main(p, p->exe, p->argv, p->env);   /* an ELF program */
    } else {
        rc = 126;                                   /* no flat i386 programs any more */
    }
    p_exit(rc);
}
/* built-in commands and Linux programs may run on an AP
 * (smp.tasks=1); i386 programs (CPU 0's TSS), p->fn jobs and the commands
 * that load modules, patch or restart the kernel or drive its CPUs stay on CPU 0 */
static int proc_movable(const struct proc *p)
{
    static const char *const pinned[] = { "modload", "modunload", "modreload", "livepatch", "coreswap", "bootslot",
                                          "powerplan", "reboot", "poweroff", "lptest", "blkfault", "netboot-once", 0 };
    if (p->ux_fork || p->elf) return 1;
    if (!p->prog || p->fn || !kcmdline_int("smp.progs", 1)) return 0;
    for (int i = 0; pinned[i]; i++)
        if (!strcmp(p->name, pinned[i])) return 0;
    return 1;
}
static int proc_start(struct proc *p, size_t stack)
{
    int tid = task_spawn(p->name, proc_task_main, p, stack);
    if (tid < 0) return tid;
    p->tid = tid;
    task_set_user(tid, p);
    task_set_movable(tid, proc_movable(p));
    return 0;
}

/* Find what to run.  0 and *prog (native) or *path filled (a file);
 * -ENOENT, -EACCES. */
static int resolve(const char *name, const char *pathvar, char *path, size_t cap, const struct proc_prog **prog)
{
    struct vfs_stat st;
    const struct vfs_node_ops *ops;
    void *ctx;
    *prog = 0;
    if (strchr(name, '/')) {
        int e = p_abspath(name, path, cap);
        if (e) return e;
        if (vfs_synth_lookup(path, &ops, &ctx) == 0 && ops == &bin_ops) { *prog = ctx; return 0; }
        if ((e = vfs_stat(path, &st))) return e;
        if (S_ISDIR(st.mode) || !(st.mode & 0111)) return -EACCES;
        return 0;
    }
    if (!pathvar) pathvar = "/bin:/usr/bin";
    int denied = 0;
    for (const char *s = pathvar; ; ) {
        const char *e = strchr(s, ':');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        char dir[VFS_PATH_MAX];
        if (!l) strlcpy(dir, ".", sizeof dir);
        else { if (l >= sizeof dir) l = sizeof dir - 1; memcpy(dir, s, l); dir[l] = 0; }
        char cand[VFS_PATH_MAX * 2];
        ksnprintf(cand, sizeof cand, "%s/%s", dir, name);
        if (p_abspath(cand, path, cap) == 0) {
            if (vfs_synth_lookup(path, &ops, &ctx) == 0 && ops == &bin_ops) { *prog = ctx; return 0; }
            if (vfs_stat(path, &st) == 0 && S_ISREG(st.mode)) {
                if (st.mode & 0111) return 0;
                denied = 1;
            }
        }
        if (!e) break;
        s = e + 1;
    }
    return denied ? -EACCES : -ENOENT;
}
/* "#!" interpreter, a ring-3 binary, or -ENOEXEC for text */
static int classify(const char *path, char *interp, size_t icap, char *iarg, size_t acap)
{
    int e;
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &e);
    if (!f) return e;
    char head[256];
    ssize_t n = vfs_read(f, head, sizeof head - 1);
    vfs_close(f);
    if (n < 0) return (int)n;
    head[n] = 0;
    if (n >= 2 && head[0] == '#' && head[1] == '!') {
        char *s = head + 2;
        while (*s == ' ' || *s == '\t') s++;
        char *a = s;
        while (*a && *a != ' ' && *a != '\t' && *a != '\n') a++;
        size_t il = (size_t)(a - s);
        if (!il || il >= icap) return -ENOEXEC;
        memcpy(interp, s, il);
        interp[il] = 0;
        while (*a == ' ' || *a == '\t') a++;
        char *ae = a;
        while (*ae && *ae != '\n') ae++;
        while (ae > a && (ae[-1] == ' ' || ae[-1] == '\t' || ae[-1] == '\r')) ae--;
        size_t al = (size_t)(ae - a);
        if (al >= acap) al = acap - 1;
        memcpy(iarg, a, al);
        iarg[al] = 0;
        return 1;
    }
    if (ux_is_elf(head, (int)n)) return 3;          /* an ELF executable */
    return -ENOEXEC;                                /* flat i386 binaries (kind 2) are gone */
}

static int spawn_common(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt,
                        const char *const io[3]);
int proc_spawn(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt)
{
    return spawn_common(path, argv, envp, opt, 0);
}
/* a process with fds 0-2 opened on the given paths (0 = none),
 * from any context: the session manager starts apps from the main loop with
 * stdin on /dev/null and stdout/stderr on /dev/applog. */
int proc_spawn_io(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt,
                  const char *const io[3])
{
    return spawn_common(path, argv, envp, opt, io);
}
static int spawn_common(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt,
                        const char *const io[3])
{
    struct proc *parent = cur();
    char full[VFS_PATH_MAX];
    const struct proc_prog *prog = 0;
    const char *pathvar = 0;
    if (envp) for (int i = 0; envp[i]; i++) if (!strncmp(envp[i], "PATH=", 5)) pathvar = envp[i] + 5;
    if (!envp && parent) pathvar = p_getenv("PATH");
    int e = resolve(path, pathvar, full, sizeof full, &prog);
    if (e) return e;
    char interp[128], iarg[128];
    char **av = 0;
    int kind = 0, argc = 0;
    while (argv && argv[argc]) argc++;
    if (!prog) {
        kind = classify(full, interp, sizeof interp, iarg, sizeof iarg);
        if (kind < 0) return kind;
        if (kind == 1) {
            char ipath[VFS_PATH_MAX];
            e = resolve(interp, 0, ipath, sizeof ipath, &prog);
            if (e) return e == -ENOENT ? -ENOENT : e;
            if (!prog) {                          /* an ELF interpreter */
                char x1[8], x2[8];
                if (classify(ipath, x1, sizeof x1, x2, sizeof x2) != 3) return -ENOEXEC;   /* no chains */
                strlcpy(interp, ipath, sizeof interp);
                kind = 4;
            }
            av = kmalloc(sizeof(char *) * (size_t)(argc + 4));
            if (!av) return -ENOMEM;
            int k = 0;
            av[k++] = interp;
            if (iarg[0]) av[k++] = iarg;
            av[k++] = full;
            for (int i = 1; i < argc; i++) av[k++] = argv[i];
            av[k] = 0;
        }
    }
    const char *base = strrchr(full, '/');
    base = base ? base + 1 : full;
    struct proc *p = proc_new(parent, prog && kind != 1 ? prog->name : base);
    if (!p) { kmfree(av); return -ENOMEM; }
    p->prog = prog;
    if (kind == 3 || kind == 4) p->elf = 1;
    p->argv = copy_strv(av ? av : argv, &p->argc);
    proc_set_cmdline(p, av ? av : argv);
    kmfree(av);
    char *const *ev = envp ? envp : (parent ? parent->env : 0);
    p->env = copy_strv(ev, &p->nenv);
    p->capenv = p->nenv + 1;
    if (!p->argv || !p->env) { proc_free(p); return -ENOMEM; }
    if (!prog) p->exe = kstrdup(kind == 4 ? interp : full);
    setup_fds(p, parent, opt);
    for (int i = 0; io && i < 3; i++) {                /* proc_spawn_io */
        if (!io[i] || p->fd[i]) continue;
        int oe;
        vfs_file *vf = vfs_open(io[i], i ? O_WRONLY : O_RDONLY, 0, &oe);
        struct pfile *f = vf ? pf_new(PF_VFS) : 0;
        if (!f) { if (vf) vfs_close(vf); continue; }
        f->vf = vf;
        f->flags = i ? O_WRONLY : O_RDONLY;
        f->path = kstrdup(io[i]);
        p->fd[i] = f;
    }
    if ((e = proc_start(p, prog ? 96 * 1024 : p->elf ? 160 * 1024 : 32 * 1024))) {
        for (int i = 0; i < PROC_FD_MAX; i++) pf_put(p->fd[i]);
        free_strv(p->argv); free_strv(p->env);
        proc_free(p);
        return e;
    }
    return p->pid;
}
int proc_spawn_fn(const char *name, int (*fn)(void *), void *arg, void (*freefn)(void *),
                  const struct proc_spawn_opts *opt)
{
    struct proc *parent = cur();
    struct proc *p = proc_new(parent, name);
    if (!p) { if (freefn) freefn(arg); return -ENOMEM; }
    p->fn = fn;
    p->fnarg = arg;
    p->fnfree = freefn;
    char *av[2] = { (char *)name, 0 };
    p->argv = copy_strv(av, &p->argc);
    if (parent) {
        strlcpy(p->cmdline, parent->cmdline, sizeof p->cmdline);
        p->sigcatch = 0;
    } else {
        strlcpy(p->cmdline, name, sizeof p->cmdline);
    }
    p->env = copy_strv(parent ? parent->env : 0, &p->nenv);
    p->capenv = p->nenv + 1;
    setup_fds(p, parent, opt);
    int e = proc_start(p, 256 * 1024);
    if (e) {
        for (int i = 0; i < PROC_FD_MAX; i++) pf_put(p->fd[i]);
        free_strv(p->argv); free_strv(p->env);
        if (freefn) freefn(arg);
        proc_free(p);
        return e;
    }
    return p->pid;
}
int proc_spawn_on_tty(const char *path, char *const argv[], char *const envp[], const char *ttypath,
                      const char *cwd)
{
    const struct proc_prog *prog;
    char full[VFS_PATH_MAX];
    int e = resolve(path, 0, full, sizeof full, &prog);
    if (e) return e;
    if (!prog) {                                    /* a ring-3 ELF too (bash) */
        char x1[8], x2[8];
        e = classify(full, x1, sizeof x1, x2, sizeof x2);
        if (e != 3) return e < 0 ? e : -ENOEXEC;
    }
    vfs_file *vf = vfs_open(ttypath, O_RDWR, 0, &e);
    if (!vf) return e;
    const char *base = strrchr(full, '/');
    struct proc *p = proc_new(0, prog ? prog->name : base ? base + 1 : full);
    if (!p) { vfs_close(vf); return -ENOMEM; }
    if (!prog) { p->elf = 1; p->exe = kstrdup(full); }
    struct pfile *f = pf_new(PF_VFS);
    f->vf = vf;
    f->flags = O_RDWR;
    f->tty = vf_tty(vf);
    f->refs = 3;
    p->fd[0] = p->fd[1] = p->fd[2] = f;
    p->sid = p->pgid = p->pid;
    p->ctty = f->tty;
    p->prog = prog;
    p->argv = copy_strv(argv, &p->argc);
    proc_set_cmdline(p, argv);
    p->env = copy_strv(envp, &p->nenv);
    p->capenv = p->nenv + 1;
    if (cwd) strlcpy(p->cwd, cwd, sizeof p->cwd);
    int pg = p->pgid;
    vfs_ioctl(vf, TTY_TIOCSCTTY, &pg);
    vfs_ioctl(vf, TTY_TIOCSPGRP, &pg);
    if ((e = proc_start(p, prog ? 256 * 1024 : 160 * 1024))) {
        pf_put(f); pf_put(f); pf_put(f);
        free_strv(p->argv); free_strv(p->env);
        proc_free(p);
        return e;
    }
    return p->pid;
}

int proc_wait(int pid, int *status, int options)
{
    struct proc *me = cur();
    int mypid = me ? me->pid : 1, intr = 0;
    for (;;) {
        int found = 0;
        for (struct proc *c = plist; c; c = c->next) {
            if (c->ppid != mypid || c->tid < 0) continue;
            if (pid > 0 && c->pid != pid) continue;
            if (pid < -1 && c->pgid != -pid) continue;
            if (pid == 0 && me && c->pgid != me->pgid) continue;
            found = 1;
            if (c->state == 'Z') {
                int id = c->pid;
                if (status) *status = c->status;
                if (!(options & PROC_WNOWAIT)) proc_free(c);
                return id;
            }
            if ((options & PROC_WUNTRACED) && c->state == 'T' && !c->stop_reported) {
                c->stop_reported = 1;
                if (status) *status = (c->stopsig << 8) | 0x7F;
                return c->pid;
            }
            if ((options & PROC_WCONTINUED) && c->continued) {
                c->continued = 0;
                if (status) *status = 0xFFFF;
                return c->pid;
            }
        }
        if (!found) return -ECHILD;
        if (intr) return -EINTR;                    /* a child that ended wins over the signal (Linux) */
        if (options & PROC_WNOHANG) return 0;
        if (!me) return -EAGAIN;
        int r = pwait(&me->childq, 0);
        if (r == -EAGAIN) return r;
        if (r == -EINTR) intr = 1;
    }
}
int proc_exit_status(int pid, int *status)
{
    struct proc *p = pfind(pid);
    if (!p) return -ESRCH;
    if (p->state != 'Z') return 0;
    if (status) *status = p->status;
    return 1;
}
void proc_reap(int pid)
{
    struct proc *p = pfind(pid);
    if (p && p->state == 'Z') proc_free(p);
}
int proc_list(struct proc_info *out, int max)
{
    int n = 0;
    if (n < max) {
        memset(&out[n], 0, sizeof out[n]);
        out[n].pid = 1;
        strlcpy(out[n].name, "init", sizeof out[n].name);
        strlcpy(out[n].cmdline, "init", sizeof out[n].cmdline);
        out[n].state = 'S';
        strlcpy(out[n].tty, "?", sizeof out[n].tty);
        n++;
    }
    struct task_info ti[64];
    int nt = task_list(ti, 64);
    for (struct proc *p = plist; p && n < max; p = p->next) {
        if (p->tid < 0) continue;
        struct proc_info *o = &out[n++];
        memset(o, 0, sizeof *o);
        o->pid = p->pid; o->ppid = p->ppid; o->pgid = p->pgid;
        strlcpy(o->name, p->name, sizeof o->name);
        strlcpy(o->cmdline, p->cmdline[0] ? p->cmdline : p->name, sizeof o->cmdline);
        o->state = p->state;
        if (p->state == 'R' && p->blocked_on) o->state = 'S';
        o->ring3 = p->ux != 0;
        o->start_ms = p->start_ms;
        for (int i = 0; i < nt; i++) if (ti[i].tid == p->tid) {
            o->cpu_ms = ti[i].cpu_us / 1000;
            if (p->state == 'R') o->state = ti[i].state == 'S' ? 'S' : 'R';
        }
        o->rss_kb = p->ux ? 64 + ux_rss_kb(p) : 64;
        if (p->ctty) strlcpy(o->tty, tty_name(p->ctty), sizeof o->tty);
        else strlcpy(o->tty, "?", sizeof o->tty);
    }
    return n;
}

/* --------------------------------------------- /dev/null, /dev/zero, /proc */
static ssize_t null_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)c; (void)b; (void)n; (void)o; (void)f; return 0; }
static ssize_t null_write(void *c, const void *b, size_t n, uint64_t o, int f) { (void)c; (void)b; (void)o; (void)f; return (ssize_t)n; }
static ssize_t zero_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)c; (void)o; (void)f; memset(b, 0, n); return (ssize_t)n; }
static const struct vfs_node_ops null_ops = { .read = null_read, .write = null_write };
static const struct vfs_node_ops zero_ops = { .read = zero_read, .write = null_write };
static ssize_t std_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)o; (void)f; return p_read((int)(uintptr_t)c, b, n); }
static ssize_t std_write(void *c, const void *b, size_t n, uint64_t o, int f) { (void)o; (void)f; return p_write((int)(uintptr_t)c, b, n); }
static const struct vfs_node_ops std_ops = { .read = std_read, .write = std_write };

static int procf_text(int which, char *buf, size_t cap)
{
    uint64_t ms = clock_ms();
    struct heap_stats h;
    switch (which) {
    case 0: return ksnprintf(buf, cap, "%llu.%02llu %llu.%02llu\n", (unsigned long long)(ms / 1000),
                             (unsigned long long)(ms % 1000 / 10), (unsigned long long)(ms / 1000),
                             (unsigned long long)(ms % 1000 / 10));
    case 1: return vm_meminfo_text(buf, cap);
    case 2: {
        struct vfs_mountinfo m[8];
        int n = vfs_mounts(m, 8), o = 0;
        for (int i = 0; i < n; i++)
            o += ksnprintf(buf + o, cap - (size_t)o, "%s %s %s %s 0 0\n", m[i].source, m[i].target, m[i].fstype,
                           m[i].flags & VFS_MNT_RDONLY ? "ro" : "rw");
        return o; }
    case 3: {
        uint32_t a, b, c, d;
        char brand[49];
        for (uint32_t i = 0; i < 3; i++) {
            __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000002u + i), "c"(0));
            memcpy(brand + i * 16, &a, 4); memcpy(brand + i * 16 + 4, &b, 4);
            memcpy(brand + i * 16 + 8, &c, 4); memcpy(brand + i * 16 + 12, &d, 4);
        }
        brand[48] = 0;
        char *bp = brand;
        while (*bp == ' ') bp++;
        return ksnprintf(buf, cap, "processor\t: 0\nmodel name\t: %s\ncpu MHz\t\t: %llu\n", bp,
                         (unsigned long long)(clock_tsc_hz() / 1000000)); }
    case 4: return ksnprintf(buf, cap, "DeviOS version r3 (%s) (gcc) #1 SMP\n", debug_build_id());
    case 5: {   /* /proc/stat as on Linux (1/100 s): user nice system idle, the
                 * total line then one per CPU.  CPU 0: system = all but the main loop's halts
                 * (kdisp.c wm_idle_us); an AP: its programs' user and system time, idle the rest */
        extern uint64_t wm_idle_us;
        uint64_t u[SMP_MAX_CPUS], sy[SMP_MAX_CPUS], id[SMP_MAX_CPUS], tu = 0, ts = 0, ti = 0, now = clock_us();
        int nc = smp_cpus();
        if (nc > SMP_MAX_CPUS) nc = SMP_MAX_CPUS;
        for (int c = 0; c < nc; c++) {
            u[c] = sy[c] = id[c] = 0;
            if (c == 0) { id[0] = wm_idle_us; sy[0] = now > wm_idle_us ? now - wm_idle_us : 0; }
            else sched_cpu_stats(c, &u[c], &sy[c], &id[c]);
            u[c] /= 10000; sy[c] /= 10000; id[c] /= 10000;
            tu += u[c]; ts += sy[c]; ti += id[c];
        }
        int o = ksnprintf(buf, cap, "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n", (unsigned long long)tu, (unsigned long long)ts,
                          (unsigned long long)ti);
        for (int c = 0; c < nc && (size_t)o < cap; c++)
            o += ksnprintf(buf + o, cap - (size_t)o, "cpu%d %llu 0 %llu %llu 0 0 0 0 0 0\n", c, (unsigned long long)u[c],
                           (unsigned long long)sy[c], (unsigned long long)id[c]);
        return o; }
    }
    return 0;
}
static ssize_t procf_read(void *ctx, void *b, size_t n, uint64_t off, int f)
{
    (void)f;
    char t[2048];
    int l = procf_text((int)(uintptr_t)ctx, t, sizeof t);
    if (l > (int)sizeof t - 1) l = sizeof t - 1;
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - off) n = (size_t)l - (size_t)off;
    memcpy(b, t + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops procf_ops = { .read = procf_read };

void proc_init(void)
{
    vfs_synth_node("/dev/null", S_IFCHR | 0666, 1 << 8 | 3, &null_ops, 0);
    vfs_synth_node("/dev/zero", S_IFCHR | 0666, 1 << 8 | 5, &zero_ops, 0);
    vfs_synth_node("/dev/stdin", S_IFCHR | 0666, 0, &std_ops, (void *)0);
    vfs_synth_node("/dev/stdout", S_IFCHR | 0666, 0, &std_ops, (void *)1);
    vfs_synth_node("/dev/stderr", S_IFCHR | 0666, 0, &std_ops, (void *)2);
    static const char *const pf[] = { "uptime", "meminfo", "mounts", "cpuinfo", "version", "stat" };
    for (int i = 0; i < 6; i++) {
        char path[32];
        ksnprintf(path, sizeof path, "/proc/%s", pf[i]);
        vfs_synth_node(path, S_IFREG | 0444, 0, &procf_ops, (void *)(uintptr_t)i);
    }
    /* the shell and the commands (sh_*.c, cmd_*.c) are the ring-3 dvsh now (user/term) */
    proc_ready = 1;
    for (int i = 0; i < nprogs; i++) {
        char path[64];
        ksnprintf(path, sizeof path, "/bin/%s", progs[i]->name);
        vfs_synth_node(path, S_IFREG | 0755, 0, &bin_ops, (void *)progs[i]);
    }
    shells_ready();                                 /* /bin/dvsh, /bin/sh, /bin/bash, /dev/fd */
    kloop_add("proc", proc_poll, 0);
    tty_init();
    klog(KLOG_INFO, "proc: %d programs in /bin", nprogs);
}

/* ============================================ hooks for linux.c
 * (uproc.h).  Linux programs are processes like any other here; linux.c
 * keeps their threads and memory in p->ux. */
int proc_alloc_pid(void) { return next_pid++; }
void proc_set_ux(struct proc *p, struct uproc *up) { p->ux = up; if (!up) p->ux_fork = 0; }
struct uproc *proc_ux(struct proc *p) { return p ? p->ux : 0; }
struct proc *proc_cur(void) { return cur(); }
struct tty *proc_ctty(void) { struct proc *p = cur(); return p ? p->ctty : 0; }      /* the caller's terminal, or 0 */
void proc_set_ctty(struct tty *t) { struct proc *p = cur(); if (p) p->ctty = t; }
int proc_pid(struct proc *p) { return p->pid; }
int proc_ppid(struct proc *p) { return p->ppid; }
const char *proc_name(struct proc *p) { return p->name; }
uint32_t *proc_sigpend_ptr(struct proc *p) { return &p->sigpend; }
void proc_finish_status(struct proc *p, int wstatus) { proc_finish(p, wstatus); }

int proc_ux_signal(struct proc *p, uint32_t blocked)
{
    blocked &= ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
    for (;;) {
        uint32_t pend = p->sigpend & ~blocked;
        if (!pend) return 0;
        int s;
        for (s = 1; s < 32 && !(pend & SIGBIT(s)); s++) { }
        uint32_t b = SIGBIT(s);
        if ((b & STOPSIGS) && !(p->sigcatch & b)) {
            p->sigpend &= ~b;
            if (s == SIGSTOP || !(p->sigign & b)) do_stop(p, s);
            continue;
        }
        if (p->sigcatch & b) { p->sigpend &= ~b; return s; }
        if ((b & DFL_IGNORE) || (p->sigign & b)) { p->sigpend &= ~b; continue; }
        p->fatal = s;
        return -s;
    }
}

struct proc *proc_fork_new(struct proc *parent)
{
    struct proc *p = proc_new(parent, parent->name);
    if (!p) return 0;
    p->sigign = parent->sigign;
    p->sigcatch = parent->sigcatch;
    p->sigdfl_child = parent->sigdfl_child;
    strlcpy(p->cmdline, parent->cmdline, sizeof p->cmdline);
    p->argv = copy_strv(parent->argv, &p->argc);
    p->env = copy_strv(parent->env, &p->nenv);
    p->capenv = p->nenv + 1;
    p->exe = parent->exe ? kstrdup(parent->exe) : 0;
    for (int i = 0; i < PROC_FD_MAX; i++) {
        struct pfile *f = parent->fd[i];
        if (f) { f->refs++; p->fd[i] = f; }
    }
    memcpy(p->cloexec, parent->cloexec, sizeof p->cloexec);
    p->ux_fork = 1;
    if (!p->argv || !p->env) { proc_discard(p); return 0; }
    return p;
}

void proc_discard(struct proc *p)
{
    for (int i = 0; i < PROC_FD_MAX; i++) { pf_put(p->fd[i]); p->fd[i] = 0; }
    free_strv(p->argv);
    free_strv(p->env);
    kmfree(p->exe);
    p->argv = p->env = 0;
    p->exe = 0;
    proc_free(p);
}

int proc_start_task(struct proc *p, size_t stack)
{
    int e = proc_start(p, stack);
    if (e) { proc_discard(p); return e; }
    return p->tid;
}

int proc_exec_kind(const char *path, char *full, size_t cap, char *interp, size_t icap, char *iarg, size_t acap)
{
    const struct proc_prog *prog;
    char *rel = 0;
    if (!strchr(path, '/')) {                       /* execve: no $PATH search */
        rel = kmalloc(strlen(path) + 3);
        if (!rel) return -ENOMEM;
        rel[0] = '.'; rel[1] = '/';
        strlcpy(rel + 2, path, strlen(path) + 1);
        path = rel;
    }
    int e = resolve(path, 0, full, cap, &prog);
    kmfree(rel);
    if (e) return e;
    if (prog) return 0;
    return classify(full, interp, icap, iarg, acap);
}

void proc_exec_reset(struct proc *p, const char *path, char *const argv[], char *const envp[])
{
    int argc = 0, nenv = 0;
    char **nav = copy_strv(argv, &argc), **nev = copy_strv(envp, &nenv);
    if (nav) { free_strv(p->argv); p->argv = nav; p->argc = argc; }
    if (nev) { free_strv(p->env); p->env = nev; p->nenv = nenv; p->capenv = nenv + 1; }
    const char *b = strrchr(path, '/');
    strlcpy(p->name, b ? b + 1 : path, sizeof p->name);
    proc_set_cmdline(p, argv);
    kmfree(p->exe);
    p->exe = kstrdup(path);
    for (int i = 0; i < PROC_FD_MAX; i++)
        if (CLOEX(p, i)) { pf_put(p->fd[i]); p->fd[i] = 0; }
    memset(p->cloexec, 0, sizeof p->cloexec);
    p->sigcatch = 0;
    p->prog = 0;
    p->fn = 0;
}

void proc_run_image(struct proc *p, int kind, const char *full)
{
    int rc;
    p->ux = 0;
    p->elf = 0;
    p->ux_fork = 0;
    if (kind == 0) {
        const struct proc_prog *prog = 0;
        char *tmp = kmalloc(VFS_PATH_MAX);
        if (tmp) resolve(full, 0, tmp, VFS_PATH_MAX, &prog);
        kmfree(tmp);
        p->prog = prog;
        if (!prog) p_exit(127);
        if (p->argc > 1 && !strcmp(p->argv[1], "--help") && prog->usage) { out_str(1, prog->usage); rc = 0; }
        else rc = prog_main(prog, p->argc, p->argv);
    } else {
        rc = 126;                                   /* no flat i386 programs any more */
    }
    p_exit(rc);
}

int proc_fd_poll(int fd)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    if (f->kind == PF_PIPE) {
        struct pipe *pp = f->pipe;
        if (f->wend) return (!pp->readers ? 0x8 : 0) | (pp->w - pp->r < PIPE_SZ ? VFS_POLLOUT : 0);
        return (pp->w != pp->r ? VFS_POLLIN : 0) | (!pp->writers ? VFS_POLLHUP : 0);
    }
    if (f->kind == PF_OBJ) return f->ops->poll ? f->ops->poll(f->obj) : VFS_POLLIN | VFS_POLLOUT;
    return vfs_poll(f->vf);
}

/* ---- kernel objects behind fds (kobj.h) ---- */
int proc_fd_new_obj(const struct kobj_ops *ops, void *obj, int oflags, int cloexec)
{
    struct proc *p = cur();
    if (!p) return -ENOSYS;
    int fd = fd_alloc(p, 0);
    if (fd < 0) return fd;
    struct pfile *f = pf_new(PF_OBJ);
    if (!f) return -ENOMEM;
    f->ops = ops;
    f->obj = obj;
    f->flags = oflags;
    p->fd[fd] = f;
    if (cloexec) CLOEX_SET(p, fd);
    return fd;
}
/* an open file for obj outside any process (the Wayland server's keymap
 * memfd): the caller owns the reference */
struct pfile *proc_pfile_new_obj(const struct kobj_ops *ops, void *obj, int oflags)
{
    struct pfile *f = pf_new(PF_OBJ);
    if (!f) return 0;
    f->ops = ops;
    f->obj = obj;
    f->flags = oflags;
    return f;
}
const struct kobj_ops *proc_fd_ops(int fd, void **obj)
{
    struct pfile *f = getf(cur(), fd);
    if (!f || f->kind != PF_OBJ) return 0;
    if (obj) *obj = f->obj;
    return f->ops;
}
void *proc_fd_obj(int fd, const struct kobj_ops *ops)
{
    void *o = 0;
    return proc_fd_ops(fd, &o) == ops ? o : 0;
}
struct pfile *proc_fd_get(int fd)
{
    struct pfile *f = getf(cur(), fd);
    if (f) f->refs++;
    return f;
}
int proc_pfile_install(struct pfile *f, int cloexec)
{
    struct proc *p = cur();
    if (!p) return -ENOSYS;
    int fd = fd_alloc(p, 0);
    if (fd < 0) return fd;
    p->fd[fd] = f;
    if (cloexec) CLOEX_SET(p, fd);
    else CLOEX_CLR(p, fd);
    return fd;
}
void proc_pfile_get(struct pfile *f) { if (f) f->refs++; }
void proc_pfile_put(struct pfile *f) { pf_put(f); }
int proc_pfile_poll(struct pfile *f)
{
    if (!f) return 0x20;
    if (f->kind == PF_PIPE) {
        struct pipe *pp = f->pipe;
        if (f->wend) return (!pp->readers ? 0x8 : 0) | (pp->w - pp->r < PIPE_SZ ? VFS_POLLOUT : 0);
        return (pp->w != pp->r ? VFS_POLLIN : 0) | (!pp->writers ? VFS_POLLHUP : 0);
    }
    if (f->kind == PF_OBJ) return f->ops->poll ? f->ops->poll(f->obj) : VFS_POLLIN | VFS_POLLOUT;
    return vfs_poll(f->vf);
}
const struct kobj_ops *proc_pfile_ops(struct pfile *f, void **obj)
{
    if (!f || f->kind != PF_OBJ) return 0;
    if (obj) *obj = f->obj;
    return f->ops;
}
int proc_pfile_kind(struct pfile *f)
{
    return !f ? 0 : f->kind == PF_PIPE ? 2 : f->kind == PF_OBJ ? 4 : f->tty ? 3 : 1;
}
int proc_pfile_flags(struct pfile *f) { return f ? f->flags : 0; }
uint32_t proc_pfile_seq(struct pfile *f, int out)
{
    if (!f) return 0;
    if (f->kind == PF_PIPE) {
        struct pipe *pp = f->pipe;
        return out ? pp->r + (pp->readers ? 0 : 0x40000000u) : pp->w + (pp->writers ? 0 : 0x40000000u);
    }
    if (f->kind == PF_OBJ && f->ops->seq) return f->ops->seq(f->obj, out);
    return 0;
}
int proc_pfile_slow(struct pfile *f)
{
    if (!f || f->kind == PF_PIPE) return 0;
    if (f->kind == PF_OBJ) return f->ops->slow && f->ops->slow(f->obj);
    return 1;                                         /* files and terminals cannot kick */
}
int proc_fd_slow(int fd) { return proc_pfile_slow(getf(cur(), fd)); }
/* the kpoll bits f's kicks use (kobj.h); files and terminals never
 * kick (their waiters re-check every few ms), so they add nothing */
const void *proc_pfile_kobj(struct pfile *f)
{
    if (!f) return 0;
    if (f->kind == PF_PIPE) return f->pipe;
    if (f->kind == PF_OBJ) {
        int k = f->ops->kind;
        return k == KO_SOCKET || k == KO_EVENTFD || k == KO_TIMERFD || k == KO_MEMFD ? f->obj : KPOLL_ANY;
    }
    return 0;
}
const void *proc_fd_kobj(int fd) { return proc_pfile_kobj(getf(cur(), fd)); }
int proc_fd_pipe_avail(int fd)
{
    struct pfile *f = getf(cur(), fd);
    return f && f->kind == PF_PIPE && !f->wend ? (int)(f->pipe->w - f->pipe->r) : 0;
}
vfs_file *proc_pfile_vfs(struct pfile *f) { return f && f->kind == PF_VFS ? f->vf : 0; }
int proc_fd_of(struct proc *p, struct pfile *f)
{
    if (!p) p = cur();
    for (int i = 0; p && i < PROC_FD_MAX; i++) if (p->fd[i] == f) return i;
    return -1;
}
int proc_fd_getflags(int fd)
{
    struct pfile *f = getf(cur(), fd);
    return f ? f->flags : -EBADF;
}
int proc_fd_setflags(int fd, int flags)
{
    struct pfile *f = getf(cur(), fd);
    if (!f) return -EBADF;
    f->flags = (f->flags & ~(O_NONBLOCK | O_APPEND)) | (flags & (O_NONBLOCK | O_APPEND));
    return 0;
}
int proc_fd_getcloexec(int fd)
{
    struct proc *p = cur();
    if (!getf(p, fd)) return -EBADF;
    return CLOEX(p, fd);
}
int proc_fd_path(int fd, char *buf, size_t cap)
{
    struct proc *p = cur();
    if (!p) return -ESRCH;
    const char *s;
    if (fd == -1) s = p->exe;
    else {
        struct pfile *f = getf(p, fd);
        if (!f) return -EBADF;
        s = f->path;
    }
    if (!s) return -ENOENT;
    if (strlen(s) + 1 > cap) return -ENAMETOOLONG;
    strlcpy(buf, s, cap);
    return 0;
}
