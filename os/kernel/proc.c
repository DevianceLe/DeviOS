/* proc.c -- processes for the Unix terminal (proc.h).
 *
 * A process is a cooperative task (task.h) plus what Unix gives a program:
 * a pid, a parent, a process group and session, argv and environ, up to 32
 * file descriptors (files, pipes, terminals), a working directory, signals
 * and a Linux wait status.  Every program is a Linux ELF64 program in ring 3
 * (linux.c); the commands that were kernel functions are in user/sys and
 * user/term, /bin is a link to /usr/bin.
 *
 * Signals are cooperative: sending one marks it pending and wakes the
 * target if it is blocked in a proc.c wait.  The target acts on it at its
 * next check point (p_read, p_write, p_signal_pending, p_sleep_ms ...):
 * stop signals stop it there; a fatal signal first makes the call return
 * -EINTR (so the program can clean up and return 128+sig), and kills it at
 * the next check point if it carries on.  Its wait status says "killed by
 * signal N" either way. */
#include "proc.h"
#include "r3apps.h"
#include "vfs.h"
#include "task.h"
#include "ux_int.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "mem.h"
#include "uproc.h"           /* Linux programs (linux.c) */
#include "module.h"
#include "kobj.h"            /* sockets, epoll, eventfd, memfd behind fds */
#include "uxmod.h"           /* uxc_file_gone, uxc_kick_obj (the objects are linux.ko's) */
#include "kexports_add.h"    /* p1-ipc: proc_pipe_lane, proc_pipe_wake */
#include "livepatch.h"       /* p1-ipc: DV_ATPATCH, DV_INUSE_OK */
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
    uint32_t cloexec[PROC_FD_MAX / 32];   /* fds not inherited by children (bit per fd) */
    uint32_t umask;
    struct tty *ctty;
    char name[32], cmdline[128];
    uint64_t start_ms, slice_ms;
    struct waitq childq, contq, sleepq;
    struct waitq *blocked_on;
    char *exe;                       /* ring 3: the binary's path */
    int argc;
    char **argv;
    struct uproc *ux;                /* a Linux program (linux.c) */
    int ux_fork;                     /* a forked Linux process: ux has its image */
    struct proc *next;
};
#define CLOEX(p, fd)     (((p)->cloexec[(fd) >> 5] >> ((fd) & 31)) & 1)
#define CLOEX_SET(p, fd) ((p)->cloexec[(fd) >> 5] |= 1u << ((fd) & 31))
#define CLOEX_CLR(p, fd) ((p)->cloexec[(fd) >> 5] &= ~(1u << ((fd) & 31)))
static struct proc *plist;
static int next_pid = 2;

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
int p_getpgrp(void) { struct proc *p = cur(); return p ? p->pgid : 0; }
int proc_alive(int pid) { struct proc *p = pfind(pid); return p && p->state != 'Z'; }
int proc_count(void) { int n = 0; for (struct proc *p = plist; p; p = p->next) n++; return n; }

/* -------------------------------------------------------------- signals */
static const char *const sig_names[32] = {
    0, "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL", "USR1", "SEGV", "USR2", "PIPE",
    "ALRM", "TERM", "STKFLT", "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU", "URG", "XCPU", "XFSZ",
    "VTALRM", "PROF", "WINCH", "POLL", "PWR", "SYS" };
const char *proc_signame(int s) { return s > 0 && s < 32 ? sig_names[s] : "?"; }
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
    uxc_file_gone(f);                                   /* epoll forgets it (linux.ko's) */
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
/* jellyfin: a program may have PROC_FD_LIMIT open files (.NET keeps every assembly it loaded open: Jellyfin has more
 * than 350).  struct proc keeps its form (a live patch): fds below PROC_FD_MAX stay in p->fd and p->cloexec, the ones
 * above are in pieces of FDX_PIECE that a process gets when it first needs them (struct fdx, found by its process).  A
 * piece never moves and stays while the process lives, so a CPU that reads an fd without the lock (getf) sees no piece
 * (no such fd) or the piece.  A node is never freed, only used again: a reader that walks the list may stand on it. */
#define FDX_PIECE  256
#define FDX_PIECES ((PROC_FD_LIMIT - PROC_FD_MAX) / FDX_PIECE)
struct fdx_piece { struct pfile *fd[FDX_PIECE]; uint32_t cloexec[FDX_PIECE / 32]; };
struct fdx { struct proc *p; struct fdx *next; struct fdx_piece *piece[FDX_PIECES]; };
static struct fdx *fdx_list;

static struct fdx *fdx_of(struct proc *p, int make)
{
    struct fdx *x, *spare = 0;
    for (x = __atomic_load_n(&fdx_list, __ATOMIC_ACQUIRE); x; x = x->next) {
        struct proc *o = __atomic_load_n(&x->p, __ATOMIC_ACQUIRE);
        if (o == p) return x;
        if (!o && !spare) spare = x;
    }
    if (!make) return 0;
    if (!spare) {
        if (!(spare = kzalloc(sizeof *spare))) return 0;
        spare->next = fdx_list;
        __atomic_store_n(&spare->p, p, __ATOMIC_RELEASE);
        __atomic_store_n(&fdx_list, spare, __ATOMIC_RELEASE);
    } else __atomic_store_n(&spare->p, p, __ATOMIC_RELEASE);
    return spare;
}
/* the piece of fd (PROC_FD_MAX <= fd < PROC_FD_LIMIT), made when make; 0 when there is none */
static struct fdx_piece *fdx_piece(struct proc *p, int fd, int make)
{
    struct fdx *x = fdx_of(p, make);
    if (!x) return 0;
    int k = (fd - PROC_FD_MAX) / FDX_PIECE;
    struct fdx_piece *c = __atomic_load_n(&x->piece[k], __ATOMIC_ACQUIRE);
    if (!c && make && (c = kzalloc(sizeof *c))) __atomic_store_n(&x->piece[k], c, __ATOMIC_RELEASE);
    return c;
}
/* a process's pieces go when the process does (proc_free): its fds are closed by then */
static void fdx_drop(struct proc *p)
{
    struct fdx *x = fdx_of(p, 0);
    if (!x) return;
    for (int k = 0; k < FDX_PIECES; k++) {
        struct fdx_piece *c = x->piece[k];
        x->piece[k] = 0;
        kmfree(c);
    }
    __atomic_store_n(&x->p, (struct proc *)0, __ATOMIC_RELEASE);
}
/* one more than the highest fd that may be open in p: the loops over all of them stop there */
static int fd_top(struct proc *p)
{
    struct fdx *x = fdx_of(p, 0);
    int top = PROC_FD_MAX;
    for (int k = 0; x && k < FDX_PIECES; k++) if (x->piece[k]) top = PROC_FD_MAX + (k + 1) * FDX_PIECE;
    return top;
}
static struct pfile *getf(struct proc *p, int fd)
{
    if (!p || fd < 0 || fd >= PROC_FD_LIMIT) return 0;
    if (fd < PROC_FD_MAX) return p->fd[fd];
    struct fdx_piece *c = fdx_piece(p, fd, 0);
    return c ? c->fd[(fd - PROC_FD_MAX) % FDX_PIECE] : 0;
}
/* puts f at fd (0 <= fd < PROC_FD_LIMIT; a number fd_alloc gave, or one dup2 names): 0, or -ENOMEM for a new piece */
static int setf(struct proc *p, int fd, struct pfile *f)
{
    if (fd < PROC_FD_MAX) { p->fd[fd] = f; return 0; }
    struct fdx_piece *c = fdx_piece(p, fd, f != 0);
    if (!c) return f ? -ENOMEM : 0;
    c->fd[(fd - PROC_FD_MAX) % FDX_PIECE] = f;
    return 0;
}
static int cloex_get(struct proc *p, int fd)
{
    if (fd < PROC_FD_MAX) return CLOEX(p, fd);
    struct fdx_piece *c = fdx_piece(p, fd, 0);
    int i = (fd - PROC_FD_MAX) % FDX_PIECE;
    return c ? (int)((c->cloexec[i >> 5] >> (i & 31)) & 1) : 0;
}
static void cloex_put(struct proc *p, int fd, int on)
{
    if (fd < PROC_FD_MAX) { if (on) CLOEX_SET(p, fd); else CLOEX_CLR(p, fd); return; }
    struct fdx_piece *c = fdx_piece(p, fd, 0);
    int i = (fd - PROC_FD_MAX) % FDX_PIECE;
    if (!c) return;
    if (on) c->cloexec[i >> 5] |= 1u << (i & 31);
    else c->cloexec[i >> 5] &= ~(1u << (i & 31));
}
/* closes every fd of p (with keep: only the close-on-exec ones) */
static void fd_close_all(struct proc *p, int cloexec_only)
{
    int top = fd_top(p);
    for (int i = 0; i < top; i++) {
        struct pfile *f = getf(p, i);
        if (!f || (cloexec_only && !cloex_get(p, i))) continue;
        setf(p, i, 0);
        cloex_put(p, i, 0);
        pf_put(f);
    }
}
static int fd_alloc(struct proc *p, int from)
{
    if (from < 0) from = 0;
    for (int i = from; i < PROC_FD_MAX; i++) if (!p->fd[i]) return i;
    for (int i = from > PROC_FD_MAX ? from : PROC_FD_MAX; i < PROC_FD_LIMIT; ) {
        struct fdx_piece *c = fdx_piece(p, i, 1);
        if (!c) return -ENOMEM;
        for (int j = (i - PROC_FD_MAX) % FDX_PIECE; j < FDX_PIECE; j++, i++) if (!c->fd[j]) return i;
    }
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
int p_open(const char *path, int flags, uint32_t mode)
{
    struct proc *p = cur();
    char abs[VFS_PATH_MAX];
    int e = p_abspath(path, abs, sizeof abs);
    if (e) return e;
    if (!p) return -ENOSYS;
    /* the fd number is taken only once the file is open.  vfs_open
     * may sleep on the disk with the big lock let go;
     * a number taken before it was free in the table meanwhile, so another
     * thread's open or socket got the same one and one file overwrote the other
     * (Firefox: EBADF reading fonts.conf, connecting to Wayland) */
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
    setf(p, fd, f);
    return fd;
}
int p_close(int fd)
{
    struct proc *p = cur();
    struct pfile *f = getf(p, fd);
    if (!f) return -EBADF;
    setf(p, fd, 0);
    cloex_put(p, fd, 0);
    pf_put(f);
    return 0;
}
int proc_fd_cloexec(int fd, int on)
{
    struct proc *p = cur();
    if (!getf(p, fd)) return -EBADF;
    cloex_put(p, fd, on);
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
    setf(p, n, f);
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
    setf(p, n, f);
    return n;
}
void proc_fd_unref(void *ref) { pf_put(ref); }
int p_dup2(int fd, int fd2)
{
    struct proc *p = cur();
    struct pfile *f = getf(p, fd);
    if (!f || fd2 < 0 || fd2 >= PROC_FD_LIMIT) return -EBADF;
    if (fd == fd2) return fd2;
    struct pfile *old = getf(p, fd2);
    if (setf(p, fd2, f)) return -ENOMEM;
    f->refs++;
    pf_put(old);
    cloex_put(p, fd2, 0);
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
    setf(p, n, f);
    return n;
}
int p_pipe(int fds[2])
{
    struct proc *p = cur();
    if (!p) return -ENOSYS;
    int a = fd_alloc(p, 0);
    if (a < 0) return a;
    setf(p, a, (struct pfile *)1);
    int b = fd_alloc(p, 0);
    setf(p, a, 0);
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
    setf(p, a, r);
    setf(p, b, w);
    fds[0] = a;
    fds[1] = b;
    return 0;
}
/* p1-ipc: pipes without the kernel's lock.  linux.ko's lane (ux_lane.c, ln_pipe) moves the bytes of a read or
 * a write on the thread's own CPU, in proc_pipe_lane below, with pipe_lk held; the old way takes pipe_lk around the ring's
 * indices and bytes too (struct pipe keeps its form: the lock is one for all pipes).  A kernel task that is about to wait
 * for a pipe says so first (pipe_kw, with pipe_lk, before it lets go of it), so the lane knows that only the old way can
 * wake it: the lane does the call all the same and hands the wake-up to the next holder of the kernel's lock
 * (proc_pipe_wake, from linux.ko's main-loop poller), or leaves the call to the old way.
 * pipe_lane_ok: 1 in a core that started with this code.  A core that got it by a live patch may still have kernel tasks
 * asleep in the pipe_read and pipe_write of before, which know nothing of pipe_lk: there the lane says "the old way" to
 * every call until the restart (DV_ATPATCH sets it to 0 at the patch's stop).
 * LOCK ORDER: the kernel's lock, linux.ko's ln_lock, pipe_lk.  Nothing waits, faults or frees with pipe_lk held (the old
 * way copies to and from kernel buffers; the lane copies only what is there without a fault). */
struct pipe_kw { struct pipe_kw *next; const struct pipe *pp; };
static kspinlock pipe_lk = KSPINLOCK_INIT;
static struct pipe_kw *pipe_kw_head;                    /* pipe_lk */
static volatile int pipe_lane_ok = 1;
DV_ATPATCH(pipe_lane_ok) { pipe_lane_ok = 0; }
DV_INUSE_OK(pipe_read, "p1-ipc: pipe_lk around the ring; the lane stays off in a patched core, so old and new may run side by side");
DV_INUSE_OK(pipe_write, "p1-ipc: pipe_lk around the ring; the lane stays off in a patched core, so old and new may run side by side");
DV_INUSE_OK(p_read, "p1-ipc: only pipe_read inside it changed (pipe_lk); old and new may run side by side");
DV_INUSE_OK(p_write, "p1-ipc: only pipe_write inside it changed (pipe_lk); old and new may run side by side");

/* pipe_lk is held: k waits for pp from now on; pipe_kw_out takes it off again (with pipe_lk) */
static void pipe_kw_in(struct pipe_kw *k, const struct pipe *pp) { k->pp = pp; k->next = pipe_kw_head; pipe_kw_head = k; }
static void pipe_kw_out(struct pipe_kw *k)
{
    kspin_lock(&pipe_lk);
    for (struct pipe_kw **q = &pipe_kw_head; *q; q = &(*q)->next)
        if (*q == k) { *q = k->next; break; }
    kspin_unlock(&pipe_lk);
}
static int pipe_kw_any(const struct pipe *pp)           /* pipe_lk is held */
{
    for (struct pipe_kw *k = pipe_kw_head; k; k = k->next) if (k->pp == pp) return 1;
    return 0;
}
static ssize_t pipe_read(struct pfile *f, char *buf, size_t n)
{
    struct pipe *pp = f->pipe;
    if (f->wend) return -EBADF;
    kspin_lock(&pipe_lk);
    while (pp->w == pp->r) {
        if (!pp->writers) { kspin_unlock(&pipe_lk); return 0; }
        if (f->flags & O_NONBLOCK) { kspin_unlock(&pipe_lk); return -EAGAIN; }
        struct pipe_kw k;
        pipe_kw_in(&k, pp);                     /* before the look is over: a lane's write now hands the wake-up on */
        kspin_unlock(&pipe_lk);
        int r = pwait(&pp->rq, 0);
        pipe_kw_out(&k);
        if (r == -EINTR || r == -EAGAIN) return r;
        kspin_lock(&pipe_lk);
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
    kspin_unlock(&pipe_lk);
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
        kspin_lock(&pipe_lk);
        uint32_t space = PIPE_SZ - (pp->w - pp->r);
        if (!space) {
            if (f->flags & O_NONBLOCK) { kspin_unlock(&pipe_lk); return done ? (ssize_t)done : -EAGAIN; }
            struct pipe_kw k;
            pipe_kw_in(&k, pp);                 /* a lane's read now hands the wake-up on */
            kspin_unlock(&pipe_lk);
            waitq_wake_all(&pp->rq);
            if (done) uxc_kick_obj(pp);         /* what is in already: pollers and parked lanes hear of it */
            int r = pwait(&pp->wq, 0);
            pipe_kw_out(&k);
            if (r == -EINTR || r == -EAGAIN) return done ? (ssize_t)done : r;
            continue;
        }
        uint32_t off = pp->w % PIPE_SZ, run = PIPE_SZ - off;
        if (run > space) run = space;
        if (run > n - done) run = (uint32_t)(n - done);
        memcpy(pp->buf + off, buf + done, run);
        pp->w += run;
        done += run;
        kspin_unlock(&pipe_lk);
    }
    waitq_wake_all(&pp->rq);
    uxc_kick_obj(pp);
    return (ssize_t)done;
}
/* the lane's half (linux.ko, ux_lane.c: without the kernel's lock, with its own ln_lock held, which keeps f and its pipe:
 * the last close of f drops f's lanes with ln_lock before it frees anything).  wr: a write of n bytes (all: all of them or
 * none, else what fits), else a read of up to n.  copy(ctx, p, c, off) moves c bytes between the ring at p and the call's
 * buffer at off without waiting: 0, or -1 when it cannot (nothing moved).  kw_ok: the caller can hand a wake-up on, and
 * *kw says whether it must (a kernel task waits for this pipe: proc_pipe_wake with the kernel's lock).
 * Returns the bytes moved; 0 the end (a read, no writer left); -EAGAIN it would have to wait; -ENOSYS the old way must do
 * it (no reader left: SIGPIPE; a kernel task waits and kw_ok is 0; nothing could be copied; a patched core) */
long proc_pipe_lane(struct pfile *f, int wr, size_t n, int all, int (*copy)(void *ctx, char *p, size_t c, size_t off), void *ctx,
                    int kw_ok, int *kw)
{
    *kw = 0;
    if (!pipe_lane_ok || !f || f->kind != PF_PIPE || !n || !f->wend != !wr) return -ENOSYS;
    struct pipe *pp = f->pipe;
    long res = 0;
    kspin_lock(&pipe_lk);
    int k = pipe_kw_any(pp);
    uint32_t used = pp->w - pp->r;
    if (k && !kw_ok) res = -ENOSYS;
    else if (wr) {
        uint32_t space = PIPE_SZ - used;
        if (!pp->readers) res = -ENOSYS;
        else if (!space) res = -EAGAIN;
        else if (all && n > space) res = -ENOSYS;      /* a part now and the rest later: the old way */
        else {
            if (n > space) n = space;
            size_t done = 0;
            while (done < n) {
                uint32_t off = (pp->w + (uint32_t)done) % PIPE_SZ, run = PIPE_SZ - off;
                if (run > n - done) run = (uint32_t)(n - done);
                if (copy(ctx, pp->buf + off, run, done)) break;
                done += run;
            }
            if (done < n) res = -ENOSYS;                    /* a page to fault in: nothing is in yet (the index did not move);
                                                             * a part would break a small write's atomicity, the old way does all */
            else { pp->w += (uint32_t)done; res = (long)done; }
        }
    } else if (!used) res = pp->writers ? -EAGAIN : 0;
    else {
        if (n > used) n = used;
        size_t done = 0;
        while (done < n) {
            uint32_t off = (pp->r + (uint32_t)done) % PIPE_SZ, run = PIPE_SZ - off;
            if (run > n - done) run = (uint32_t)(n - done);
            if (copy(ctx, pp->buf + off, run, done)) break;
            done += run;
        }
        if (!done) res = -ENOSYS;
        else { pp->r += (uint32_t)done; res = (long)done; }
    }
    if (res > 0) *kw = k;
    kspin_unlock(&pipe_lk);
    return res;
}
/* the kernel's lock is held: what the old way does after it moved bytes (a lane handed it on; f is still open) */
void proc_pipe_wake(struct pfile *f)
{
    if (!f || f->kind != PF_PIPE) return;
    waitq_wake_all(&f->pipe->rq);
    waitq_wake_all(&f->pipe->wq);
    uxc_kick_obj(f->pipe);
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

/* -------------------------------------------------------------- termios */
int p_setpgid(int pid, int pgid)
{
    struct proc *p = pid ? pfind(pid) : cur();
    if (!p) return -ESRCH;
    p->pgid = pgid ? pgid : p->pid;
    return 0;
}
/* setsid: a new session and process group led by the caller,
 * without a controlling terminal; a group leader may not (EPERM, as Linux).  git
 * detaches its background maintenance this way.  Sessions are not tracked apart from
 * groups: getsid answers the group. */
int p_setsid(void)
{
    struct proc *p = cur();
    if (!p) return -ESRCH;
    if (p->pgid == p->pid) return -EPERM;
    p->pgid = p->pid;
    p->ctty = 0;
    return p->pid;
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
    fdx_drop(p);
    kmfree(p);
}
/* frees orphans that ended (their parent is gone) */
static int proc_poll(void *arg)
{
    (void)arg;
    for (struct proc *p = plist, *n; p; p = n) {
        n = p->next;
        if (p->tid < 0 && p->state == 'Z' && !task_alive(-p->tid)) proc_free(p);
    }
    return 0;
}
static void proc_finish(struct proc *p, int wstatus)
{
    if (p->fatal && PROC_WIFEXITED(wstatus)) wstatus = p->fatal;
    fd_close_all(p, 0);
    free_strv(p->env);
    p->env = 0;
    free_strv(p->argv);
    p->argv = 0;
    kmfree(p->exe);
    p->exe = 0;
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
    p->sigign = parent ? parent->sigign : 0;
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
        for (int i = 0, top = fd_top(parent); i < top; i++) {
            int src = i;
            if (opt && i == 0 && opt->fd_in >= 0) src = opt->fd_in;
            if (opt && i == 1 && opt->fd_out >= 0) src = opt->fd_out;
            if (opt && i == 2 && opt->fd_err >= 0) src = opt->fd_err;
            if (src == i && cloex_get(parent, i)) continue;
            struct pfile *f = getf(parent, src);
            if (f && !setf(p, i, f)) f->refs++;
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
    p->slice_ms = clock_ms();
    p_exit(p->ux_fork ? ux_fork_main(p) : ux_exec_main(p, p->exe, p->argv, p->env));     /* linux.ko */
}
static int proc_start(struct proc *p, size_t stack)
{
    int tid = task_spawn(p->name, proc_task_main, p, stack);
    if (tid < 0) return tid;
    p->tid = tid;
    task_set_user(tid, p);
    task_set_movable(tid, 1);        /* programs may run on any CPU (smp.tasks=1) */
    return 0;
}

/* Find what to run: *path, a file.  0, -ENOENT, -EACCES. */
static int resolve(const char *name, const char *pathvar, char *path, size_t cap)
{
    struct vfs_stat st;
    if (strchr(name, '/')) {
        int e = p_abspath(name, path, cap);
        if (e) return e;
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
    const char *pathvar = 0;
    if (envp) for (int i = 0; envp[i]; i++) if (!strncmp(envp[i], "PATH=", 5)) pathvar = envp[i] + 5;
    if (!envp && parent) pathvar = p_getenv("PATH");
    int e = resolve(path, pathvar, full, sizeof full);
    if (e) return e;
    char interp[128], iarg[128];
    char **av = 0;
    int argc = 0;
    while (argv && argv[argc]) argc++;
    int kind = classify(full, interp, sizeof interp, iarg, sizeof iarg);
    if (kind < 0) return kind;
    if (kind == 1) {
        char ipath[VFS_PATH_MAX], x1[8], x2[8];
        if ((e = resolve(interp, 0, ipath, sizeof ipath))) return e;
        if (classify(ipath, x1, sizeof x1, x2, sizeof x2) != 3) return -ENOEXEC;   /* no chains */
        strlcpy(interp, ipath, sizeof interp);
        av = kmalloc(sizeof(char *) * (size_t)(argc + 4));
        if (!av) return -ENOMEM;
        int k = 0;
        av[k++] = interp;
        if (iarg[0]) av[k++] = iarg;
        av[k++] = full;
        for (int i = 1; i < argc; i++) av[k++] = argv[i];
        av[k] = 0;
    }
    const char *base = strrchr(full, '/');
    base = base ? base + 1 : full;
    struct proc *p = proc_new(parent, base);
    if (!p) { kmfree(av); return -ENOMEM; }
    p->argv = copy_strv(av ? av : argv, &p->argc);
    proc_set_cmdline(p, av ? av : argv);
    kmfree(av);
    char *const *ev = envp ? envp : (parent ? parent->env : 0);
    p->env = copy_strv(ev, &p->nenv);
    p->capenv = p->nenv + 1;
    if (!p->argv || !p->env) { proc_free(p); return -ENOMEM; }
    p->exe = kstrdup(kind == 1 ? interp : full);
    setup_fds(p, parent, opt);
    for (int i = 0; io && i < 3; i++) {                /* proc_spawn_io */
        if (!io[i] || getf(p, i)) continue;
        int oe;
        vfs_file *vf = vfs_open(io[i], i ? O_WRONLY : O_RDONLY, 0, &oe);
        struct pfile *f = vf ? pf_new(PF_VFS) : 0;
        if (!f) { if (vf) vfs_close(vf); continue; }
        f->vf = vf;
        f->flags = i ? O_WRONLY : O_RDONLY;
        f->path = kstrdup(io[i]);
        setf(p, i, f);
    }
    if ((e = proc_start(p, 160 * 1024))) {
        fd_close_all(p, 0);
        free_strv(p->argv); free_strv(p->env);
        proc_free(p);
        return e;
    }
    return p->pid;
}
int proc_spawn_on_tty(const char *path, char *const argv[], char *const envp[], const char *ttypath,
                      const char *cwd)
{
    char full[VFS_PATH_MAX], x1[8], x2[8];
    int e = resolve(path, 0, full, sizeof full);
    if (e) return e;
    e = classify(full, x1, sizeof x1, x2, sizeof x2);
    if (e != 3) return e < 0 ? e : -ENOEXEC;
    vfs_file *vf = vfs_open(ttypath, O_RDWR, 0, &e);
    if (!vf) return e;
    const char *base = strrchr(full, '/');
    struct proc *p = proc_new(0, base ? base + 1 : full);
    if (!p) { vfs_close(vf); return -ENOMEM; }
    p->exe = kstrdup(full);
    struct pfile *f = pf_new(PF_VFS);
    f->vf = vf;
    f->flags = O_RDWR;
    f->tty = vf_tty(vf);
    f->refs = 3;
    p->fd[0] = p->fd[1] = p->fd[2] = f;
    p->sid = p->pgid = p->pid;
    p->ctty = f->tty;
    p->argv = copy_strv(argv, &p->argc);
    proc_set_cmdline(p, argv);
    p->env = copy_strv(envp, &p->nenv);
    p->capenv = p->nenv + 1;
    if (cwd) strlcpy(p->cwd, cwd, sizeof p->cwd);
    int pg = p->pgid;
    vfs_ioctl(vf, TTY_TIOCSCTTY, &pg);
    vfs_ioctl(vf, TTY_TIOCSPGRP, &pg);
    if ((e = proc_start(p, 160 * 1024))) {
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
/* /bin is /usr/bin */
static ssize_t bin_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)c; (void)o; (void)f; if (n > 8) n = 8; memcpy(b, "/usr/bin", n); return (ssize_t)n; }
static uint64_t bin_size(void *c) { (void)c; return 8; }
static const struct vfs_node_ops bin_ops = { .read = bin_read, .size = bin_size };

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
    static const char *const pf[] = { "uptime", "meminfo", "mounts", "cpuinfo", "version", "stat" };
    for (int i = 0; i < 6; i++) {
        char path[32];
        ksnprintf(path, sizeof path, "/proc/%s", pf[i]);
        vfs_synth_node(path, S_IFREG | 0444, 0, &procf_ops, (void *)(uintptr_t)i);
    }
    /* every command is a program in /usr/bin (dvsh's: user/term, the system's: user/sys, bash, ...) */
    vfs_synth_node("/bin", S_IFLNK | 0777, 0, &bin_ops, 0);
    kloop_add("proc", proc_poll, 0);
    tty_init();
}

/* ============================================ hooks for linux.c
 * (uproc.h).  Linux programs are processes like any other here; linux.c
 * keeps their threads and memory in p->ux. */
int proc_alloc_pid(void) { return next_pid++; }
int proc_count_plain(int (*is)(int tid))        /* ux_int.h */
{
    int n = 0;
    for (struct proc *p = plist; p; p = p->next) if (!p->ux && p->state != 'Z' && p->tid > 0 && is(p->tid)) n++;
    return n;
}
void proc_set_ux(struct proc *p, struct uproc *up) { p->ux = up; if (!up) p->ux_fork = 0; }
struct uproc *proc_ux(struct proc *p) { return p ? p->ux : 0; }
struct proc *proc_cur(void) { return cur(); }
struct tty *proc_ctty(void) { struct proc *p = cur(); return p ? p->ctty : 0; }      /* the caller's terminal, or 0 */
void proc_set_ctty(struct tty *t) { struct proc *p = cur(); if (p) p->ctty = t; }
void proc_drop_ctty(struct tty *t) { for (struct proc *p = plist; p; p = p->next) if (p->ctty == t) p->ctty = 0; }   /* t's place is free for another */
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
    strlcpy(p->cmdline, parent->cmdline, sizeof p->cmdline);
    p->argv = copy_strv(parent->argv, &p->argc);
    p->env = copy_strv(parent->env, &p->nenv);
    p->capenv = p->nenv + 1;
    p->exe = parent->exe ? kstrdup(parent->exe) : 0;
    for (int i = 0, top = fd_top(parent); i < top; i++) {
        struct pfile *f = getf(parent, i);
        if (f && !setf(p, i, f)) { f->refs++; if (i >= PROC_FD_MAX) cloex_put(p, i, cloex_get(parent, i)); }
    }
    memcpy(p->cloexec, parent->cloexec, sizeof p->cloexec);
    p->ux_fork = 1;
    if (!p->argv || !p->env) { proc_discard(p); return 0; }
    return p;
}

void proc_discard(struct proc *p)
{
    fd_close_all(p, 0);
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
    char *rel = 0;
    if (!strchr(path, '/')) {                       /* execve: no $PATH search */
        rel = kmalloc(strlen(path) + 3);
        if (!rel) return -ENOMEM;
        rel[0] = '.'; rel[1] = '/';
        strlcpy(rel + 2, path, strlen(path) + 1);
        path = rel;
    }
    int e = resolve(path, 0, full, cap);
    kmfree(rel);
    if (e) return e;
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
    fd_close_all(p, 1);
    memset(p->cloexec, 0, sizeof p->cloexec);
    p->sigcatch = 0;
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
    setf(p, fd, f);
    cloex_put(p, fd, cloexec);
    return fd;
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
    setf(p, fd, f);
    cloex_put(p, fd, cloexec);
    return fd;
}
void proc_pfile_put(struct pfile *f) { pf_put(f); }
void proc_pfile_get(struct pfile *f) { if (f) f->refs++; }         /* ux_fence.c */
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
    return cloex_get(p, fd);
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
