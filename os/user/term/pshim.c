/* pshim.c -- proc.h's and r3apps.h's process calls (p_*, proc_*)
 * for the ring-3 dvsh, over Linux system calls (the Linux layer).
 *
 * The shell and the commands (sh_*.c, cmd_*.c) were written against the
 * kernel's process layer when they ran in the kernel; here the same names
 * are fork, execve, wait4, pipe2, dup2, rt_sigaction ... so their code moved
 * unchanged.  The differences from the kernel's versions:
 *  - proc_spawn forks.  A command found in $PATH that is one of dvsh's own
 *    (a "#!/usr/bin/dvsh -A" stub, or not in $PATH at all) runs in the child
 *    without an exec.
 *  - Signals: PROC_SIG_CATCH is a handler that only records the signal (the
 *    program polls p_signal_pending / proc_sig_take, as before); a signal
 *    left at its default ends the program the Linux way.
 *  - What only the kernel knows comes from /proc: /proc/procs (ps),
 *    /proc/kmsg (dmesg), /proc/meminfo (free), /proc/mounts; what only the
 *    kernel can do goes to /proc/devctl (date -s, mount, umount, sync,
 *    dmesg -C/-n, edit/open: kernel/addons/linux/devctl.c).
 *  - The registry (proc_register ...) is dvsh's own table of commands. */
#include "r3apps.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "uproc.h"
#include "dvsys.h"
#include "dvsh.h"

#define NR_read 0
#define NR_write 1
#define NR_open 2
#define NR_close 3
#define NR_stat 4
#define NR_fstat 5
#define NR_lstat 6
#define NR_lseek 8
#define NR_rt_sigaction 13
#define NR_ioctl 16
#define NR_dup 32
#define NR_dup2 33
#define NR_getpid 39
#define NR_fork 57
#define NR_execve 59
#define NR_exit 60
#define NR_wait4 61
#define NR_kill 62
#define NR_fcntl 72
#define NR_getcwd 79
#define NR_chdir 80
#define NR_chmod 90
#define NR_umask 95
#define NR_getppid 110
#define NR_getpgrp 111
#define NR_setpgid 109
#define NR_setsid 112
#define NR_statfs 137
#define NR_readlink 89
#define NR_symlink 88
#define NR_utimensat 280
#define NR_pipe2 293

static long sc(long nr, long a, long b, long c) { return dv_syscall(nr, a, b, c, 0, 0, 0); }

/* ------------------------------------------------------------ the stack
 * A program's stack is one mapping of RLIMIT_STACK (8 MiB): past its end the
 * program dies by SIGSEGV.  dvsh's recursive parts (sh_exec, the parser, the
 * expansions, the regex matcher) ask p_stack_left before they go deeper and
 * fail with a message instead.  Where the stack ends comes from
 * /proc/self/maps the first time it is asked (a command that never recurses
 * never reads it); a fork's child has the same stack, so it inherits the
 * answer.  Without /proc: 8 MiB below main's frame, less half a MiB for the
 * arguments and the environment above it. */
static unsigned long stk_floor, stk_main;
void p_stack_init(int argc, char **argv)
{
    (void)argc; (void)argv;
    char here;
    stk_main = (unsigned long)&here;
}
static void stack_find(void)
{
    unsigned long lim[2] = { 0, 0 }, size = 8ul << 20;
    if (sc(97, 3, (long)lim, 0) == 0 && lim[0] >= (256ul << 10) && lim[0] < size) size = lim[0];   /* getrlimit(RLIMIT_STACK) */
    char *t = 0;
    size_t n = 0;
    if (!vfs_read_all("/proc/self/maps", (void **)&t, &n, 1 << 20)) {
        for (char *l = t; l && *l; ) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            if (strstr(l, "[stack]")) {
                char *q;
                unsigned long lo = (unsigned long)kstrtoull(l, &q, 16);
                unsigned long hi = *q == '-' ? (unsigned long)kstrtoull(q + 1, 0, 16) : 0;
                if (hi > lo && hi > size) stk_floor = hi - size < lo ? hi - size : lo;   /* a stack that grows (Linux) may reach hi - size */
                break;
            }
            l = e ? e + 1 : 0;
        }
        kmfree(t);
    }
    if (!stk_floor) stk_floor = (stk_main ? stk_main : (unsigned long)&lim) - size + (512ul << 10);
}
long p_stack_left(void)
{
    char here;
    if (!stk_floor) stack_find();
    return (long)((unsigned long)&here - stk_floor);
}

/* ------------------------------------------------------------ files */
ssize_t p_read(int fd, void *buf, size_t n) { return dv_read(fd, buf, n); }
ssize_t p_write(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    size_t done = 0;
    while (done < n) {
        long r = dv_write(fd, p + done, n - done);
        if (r == -EINTR) { if (done) break; return r; }
        if (r <= 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
    }
    return (ssize_t)done;
}
int p_open(const char *path, int flags, uint32_t mode) { return dv_open(path, flags, (int)mode); }
int p_close(int fd) { return dv_close(fd); }
int p_dup(int fd) { return (int)sc(NR_dup, fd, 0, 0); }
int p_dup2(int fd, int fd2) { return (int)sc(NR_dup2, fd, fd2, 0); }
int p_pipe(int fds[2]) { return dv_pipe2(fds, 0); }
int64_t p_lseek(int fd, int64_t off, int whence) { return sc(NR_lseek, fd, off, whence); }

struct lstat_ {                     /* Linux x86-64 struct stat */
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t size, blksize, blocks;
    int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    int64_t reserved[3];
};
static void fill_stat(struct vfs_stat *st, const struct lstat_ *l)
{
    memset(st, 0, sizeof *st);
    st->ino = l->ino; st->mode = l->mode; st->nlink = (uint32_t)l->nlink;
    st->uid = l->uid; st->gid = l->gid; st->size = (uint64_t)l->size;
    st->atime = l->atime; st->mtime = l->mtime; st->ctime = l->ctime;
    st->blksize = (uint32_t)l->blksize; st->blocks = (uint64_t)l->blocks;
    st->dev = (uint32_t)l->dev; st->rdev = (uint32_t)l->rdev;
}
static int stat_nr(long nr, long a, struct vfs_stat *st)
{
    struct lstat_ l;
    long r = sc(nr, a, (long)&l, 0);
    if (r < 0) return (int)r;
    fill_stat(st, &l);
    return 0;
}
int p_fstat(int fd, struct vfs_stat *st) { return stat_nr(NR_fstat, fd, st); }
int p_stat(const char *path, struct vfs_stat *st) { return stat_nr(NR_stat, (long)path, st); }
int p_lstat(const char *path, struct vfs_stat *st) { return stat_nr(NR_lstat, (long)path, st); }

/* a vfs_file over an fd (stty's ioctl): libdvsys's struct, first member the fd */
struct vfs_file { int fd; char *dbuf; int dpos, dlen; };
vfs_file *p_file(int fd)
{
    static struct vfs_file f[4];
    static int k;
    struct vfs_file *v = &f[k++ & 3];
    memset(v, 0, sizeof *v);
    v->fd = fd;
    return v;
}
int p_abspath(const char *path, char *out, size_t cap) { return vfs_realpath(path, out, cap); }
int p_chdir(const char *path) { return (int)sc(NR_chdir, (long)path, 0, 0); }
int p_getcwd(char *buf, size_t cap)
{
    long r = sc(NR_getcwd, (long)buf, (long)cap, 0);
    return r < 0 ? (int)r : 0;
}
uint32_t p_umask(uint32_t m) { return (uint32_t)sc(NR_umask, m, 0, 0); }

/* -------------------------------------------------------- the environment */
static char **env;
static int nenv, capenv;
static void env_init(void)
{
    if (env) return;
    int n = 0;
    while (dv_environ && dv_environ[n]) n++;
    capenv = n + 16;
    env = kzalloc(sizeof(char *) * (size_t)capenv);
    for (int i = 0; i < n; i++) env[i] = kstrdup(dv_environ[i]);
    nenv = n;
}
static int env_find(const char *name)
{
    size_t l = strlen(name);
    for (int i = 0; i < nenv; i++) if (!strncmp(env[i], name, l) && env[i][l] == '=') return i;
    return -1;
}
char **p_environ(void) { env_init(); return env; }
const char *p_getenv(const char *name)
{
    env_init();
    int i = env_find(name);
    return i < 0 ? 0 : env[i] + strlen(name) + 1;
}
int p_setenv(const char *name, const char *value, int overwrite)
{
    env_init();
    if (!*name || strchr(name, '=')) return -EINVAL;
    int i = env_find(name);
    if (i >= 0 && !overwrite) return 0;
    size_t l = strlen(name) + strlen(value) + 2;
    char *e = kmalloc(l);
    if (!e) return -ENOMEM;
    ksnprintf(e, l, "%s=%s", name, value);
    if (i >= 0) { kmfree(env[i]); env[i] = e; return 0; }
    if (nenv + 2 > capenv) {
        char **ne = krealloc(env, sizeof(char *) * (size_t)(capenv * 2));
        if (!ne) { kmfree(e); return -ENOMEM; }
        env = ne;
        capenv *= 2;
    }
    env[nenv++] = e;
    env[nenv] = 0;
    return 0;
}
int p_unsetenv(const char *name)
{
    env_init();
    int i = env_find(name);
    if (i < 0) return 0;
    kmfree(env[i]);
    memmove(env + i, env + i + 1, sizeof(char *) * (size_t)(nenv - i));
    nenv--;
    return 0;
}

/* ------------------------------------------------------------ output */
static int vdprintf_(int fd, const char *fmt, __builtin_va_list ap)
{
    char b[1024];
    __builtin_va_list aq;
    __builtin_va_copy(aq, ap);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    if (n < (int)sizeof b) { __builtin_va_end(aq); return n > 0 ? (int)p_write(fd, b, (size_t)n) : n; }
    char *big = kmalloc((size_t)n + 1);
    if (!big) { __builtin_va_end(aq); return (int)p_write(fd, b, sizeof b - 1); }
    kvsnprintf(big, (size_t)n + 1, fmt, aq);
    __builtin_va_end(aq);
    int r = (int)p_write(fd, big, (size_t)n);
    kmfree(big);
    return r;
}
int p_printf(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int r = vdprintf_(1, fmt, ap);
    __builtin_va_end(ap);
    return r;
}
int p_dprintf(int fd, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int r = vdprintf_(fd, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

/* ------------------------------------------------------------ processes */
void p_exit(int status) { dv_exit_group(status & 0xFF); }
int p_getpid(void) { return dv_getpid(); }
int p_getppid(void) { return (int)sc(NR_getppid, 0, 0, 0); }
int p_getpgrp(void) { return (int)sc(NR_getpgrp, 0, 0, 0); }
int p_setpgid(int pid, int pgid) { return (int)sc(NR_setpgid, pid, pgid, 0); }
int p_setsid(void) { return (int)sc(NR_setsid, 0, 0, 0); }
int proc_self(void) { return dv_getpid(); }
int proc_kill(int pid, int sig) { return dv_kill(pid, sig); }
int p_sleep_ms(uint32_t ms)
{
    /* nanosleep: -EINTR when a caught signal arrives (the shell's traps, sleep's Ctrl-C) */
    struct { long s, ns; } ts = { (long)(ms / 1000), (long)(ms % 1000) * 1000000L };
    long r = sc(35, (long)&ts, 0, 0);
    return r == -EINTR ? -EINTR : 0;
}
int proc_wait(int pid, int *status, int options)
{
    int st = 0;
    long r = dv_syscall(NR_wait4, pid, (long)&st, options & (PROC_WNOHANG | PROC_WUNTRACED | PROC_WCONTINUED), 0, 0, 0);
    if (r > 0 && status) *status = st;
    return (int)r;
}
int proc_fd_dupfrom(int fd, int minfd) { return dv_fcntl(fd, 0 /* F_DUPFD */, minfd); }
int proc_fd_cloexec(int fd, int on) { return dv_fcntl(fd, DV_F_SETFD, on ? DV_FD_CLOEXEC : 0); }

/* ------------------------------------------------------------ terminals */
static long tcgets(int fd, uint8_t k[60]) { memset(k, 0, 60); return sc(NR_ioctl, fd, 0x5401, (long)k); }
int p_isatty(int fd) { uint8_t k[60]; return tcgets(fd, k) == 0; }
int proc_fd_kind(int fd)
{
    struct vfs_stat st;
    if (p_fstat(fd, &st)) return 0;
    if (S_ISFIFO(st.mode) || (st.mode & S_IFMT) == S_IFSOCK) return 2;
    if (S_ISCHR(st.mode) && p_isatty(fd)) return 3;
    return 1;
}
int p_tcgetattr(int fd, struct p_termios *t)
{
    uint8_t k[60];
    long r = tcgets(fd, k);
    if (r) return (int)r;
    uint32_t ifl, ofl, lfl;
    memcpy(&ifl, k, 4); memcpy(&ofl, k + 4, 4); memcpy(&lfl, k + 12, 4);
    t->flags = ((lfl & 0x2) ? P_ICANON : 0) | ((lfl & 0x8) ? P_ECHO : 0) | ((lfl & 0x1) ? P_ISIG : 0) |
               ((ifl & 0x100) ? P_ICRNL : 0) | (((ofl & 0x5) == 0x5) ? P_ONLCR : 0);
    t->vtime = k[17 + 5];
    t->vmin = k[17 + 6];
    return 0;
}
int p_tcsetattr(int fd, const struct p_termios *t)
{
    uint8_t k[60];
    long r = tcgets(fd, k);
    if (r) return (int)r;
    uint32_t ifl, ofl, lfl;
    memcpy(&ifl, k, 4); memcpy(&ofl, k + 4, 4); memcpy(&lfl, k + 12, 4);
    ifl = (ifl & ~0x100u) | ((t->flags & P_ICRNL) ? 0x100 : 0);
    ofl = (ofl & ~0x5u) | ((t->flags & P_ONLCR) ? 0x5 : 0);
    lfl = (lfl & ~(0x1u | 0x2u | 0x8u)) | ((t->flags & P_ISIG) ? 0x1 : 0) | ((t->flags & P_ICANON) ? 0x2 : 0) |
          ((t->flags & P_ECHO) ? 0x8 : 0);
    memcpy(k, &ifl, 4); memcpy(k + 4, &ofl, 4); memcpy(k + 12, &lfl, 4);
    k[17 + 5] = t->vtime;
    k[17 + 6] = t->vmin;
    return (int)sc(NR_ioctl, fd, 0x5402, (long)k);
}
int p_winsize(int fd, int *rows, int *cols)
{
    struct tty_winsize ws;
    long r = sc(NR_ioctl, fd, 0x5413, (long)&ws);
    if (r) return (int)r;
    if (rows) *rows = ws.rows;
    if (cols) *cols = ws.cols;
    return 0;
}
int p_tcsetpgrp(int fd, int pgid) { return (int)sc(NR_ioctl, fd, 0x5410, (long)&pgid); }
int p_tty_name(int fd, char *buf, size_t cap)
{
    char l[40];
    if (!p_isatty(fd)) return -ENOTTY;
    ksnprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    long n = sc(NR_readlink, (long)l, (long)buf, (long)cap - 1);
    if (n <= 0) return -ENOTTY;
    buf[n] = 0;
    return 0;
}
int p_open_tty(void) { return dv_open("/dev/tty", 02, 0); }

/* ------------------------------------------------------------ signals
 * PROC_SIG_CATCH: a handler that marks the signal; the program polls it */
static volatile uint32_t sig_pend, sig_catch, sig_ign, sig_dfl_child;
static void on_signal(int s) { sig_pend |= 1u << s; }
/* rt_sigreturn for SA_RESTORER: mov eax, 15; syscall */
struct sh_code { unsigned char b[8]; };
__attribute__((section(".text.dvsh_sigret"), used))
const struct sh_code dvsh_sigret = { { 0xB8, 0x0F, 0x00, 0x00, 0x00, 0x0F, 0x05, 0xCC } };
struct dvsh_sigaction { void (*h)(int); unsigned long flags; void (*restorer)(void); uint64_t mask; };
static int sigact(int sig, int how)
{
    struct dvsh_sigaction a;
    memset(&a, 0, sizeof a);
    a.h = how == PROC_SIG_CATCH ? on_signal : how == PROC_SIG_IGN ? (void (*)(int))1 : (void (*)(int))0;
    a.flags = 0x04000000;                               /* SA_RESTORER; no SA_RESTART: calls end with EINTR */
    a.restorer = (void (*)(void))(uintptr_t)&dvsh_sigret;
    return (int)dv_syscall(NR_rt_sigaction, sig, (long)&a, 0, 8, 0, 0);
}
int proc_signal(int sig, int how)
{
    if (sig <= 0 || sig >= 32 || sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
    uint32_t b = 1u << sig;
    int old = (sig_ign & b) ? PROC_SIG_IGN : (sig_catch & b) ? PROC_SIG_CATCH : PROC_SIG_DFL;
    sig_ign &= ~b;
    sig_catch &= ~b;
    if (how == PROC_SIG_IGN) { sig_ign |= b; sig_pend &= ~b; }
    if (how == PROC_SIG_CATCH) sig_catch |= b;
    sigact(sig, how);
    return old;
}
void proc_sig_children_default(uint32_t mask) { sig_dfl_child = mask; }
int proc_sig_take(void)
{
    uint32_t m = sig_pend & sig_catch;
    for (int s = 1; s < 32; s++)
        if (m & (1u << s)) { sig_pend &= ~(1u << s); return s; }
    return 0;
}
int p_signal_pending(void)
{
    uint32_t m = sig_pend & sig_catch;
    for (int s = 1; s < 32; s++) if (m & (1u << s)) return s;
    return 0;
}
/* a child (forked): caught signals back to the default, and the ones the
 * interactive shell ignores for itself only */
static void child_signals(void)
{
    for (int s = 1; s < 32; s++) {
        uint32_t b = 1u << s;
        if ((sig_catch & b) || ((sig_ign & b) && (sig_dfl_child & b))) sigact(s, PROC_SIG_DFL);
    }
    sig_ign &= ~sig_dfl_child;
    sig_catch = 0;
    sig_pend = 0;
}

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

/* ------------------------------------------------------------ spawning */
/* the child's fds 0-2 and group, as proc_spawn_opts says */
static void child_drop_cloexec(int keep);
static void child_setup(const struct proc_spawn_opts *o, int keep)
{
    child_signals();
    if (!o) { child_drop_cloexec(keep); return; }
    if (o->flags & PROC_SPAWN_NO_TTY) sc(NR_setsid, 0, 0, 0);
    else if (o->pgid == -1) sc(NR_setpgid, 0, 0, 0);
    else if (o->pgid > 0) sc(NR_setpgid, 0, o->pgid, 0);
    int src[3] = { o->fd_in, o->fd_out, o->fd_err }, tmp[3];
    for (int i = 0; i < 3; i++) tmp[i] = src[i] >= 0 ? dv_fcntl(src[i], 1030 /* F_DUPFD_CLOEXEC */, 64) : -1;
    for (int i = 0; i < 3; i++) if (tmp[i] >= 0) { sc(NR_dup2, tmp[i], i, 0); dv_close(tmp[i]); }
    if (o->cwd) sc(NR_chdir, (long)o->cwd, 0, 0);
    child_drop_cloexec(keep);
}
/* the kernel's meaning of close-on-exec, which the shell relies on: such an fd is
 * not the child's at all, exec or not (a command of dvsh's own runs with no exec;
 * holding a pipe's other end, `yes | head` would never end) */
static void child_drop_cloexec(int keep)
{
    for (int fd = 3; fd < 256; fd++) {
        if (fd == keep) continue;
        int f = dv_fcntl(fd, 1 /* F_GETFD */, 0);
        if (f >= 0 && (f & DV_FD_CLOEXEC)) dv_close(fd);
    }
}
static int is_exec_file(const char *p)
{
    struct vfs_stat st;
    return !p_stat(p, &st) && S_ISREG(st.mode) && (st.mode & 0111);
}
/* path or $PATH: 0 and *full, -ENOENT, -EACCES */
static int resolve(const char *name, const char *pathvar, char *full, size_t cap)
{
    struct vfs_stat st;
    if (strchr(name, '/')) {
        strlcpy(full, name, cap);
        if (p_stat(name, &st)) return -ENOENT;
        if (S_ISDIR(st.mode) || !(st.mode & 0111)) return -EACCES;
        return 0;
    }
    if (!pathvar) pathvar = "/bin:/usr/bin";
    int denied = 0;
    for (const char *s = pathvar; ; ) {
        const char *e = strchr(s, ':');
        int l = e ? (int)(e - s) : (int)strlen(s);
        ksnprintf(full, cap, "%.*s/%s", l ? l : 1, l ? s : ".", name);
        if (!p_stat(full, &st) && S_ISREG(st.mode)) {
            if (st.mode & 0111) return 0;
            denied = 1;
        }
        if (!e) break;
        s = e + 1;
    }
    return denied ? -EACCES : -ENOENT;
}
/* our own command stub ("#!/usr/bin/dvsh -A"): run it in the child, no exec */
static int is_stub(const char *full)
{
    char h[24];
    int fd = dv_open(full, DV_O_CLOEXEC, 0);
    if (fd < 0) return 0;
    long n = dv_read(fd, h, sizeof h - 1);
    dv_close(fd);
    return n >= 18 && !memcmp(h, DVSH_STUB, 18);
}

int proc_spawn(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt)
{
    char full[VFS_PATH_MAX];
    const char *pathvar = 0;
    char *const *ev = envp ? envp : p_environ();
    for (int i = 0; ev && ev[i]; i++) if (!strncmp(ev[i], "PATH=", 5)) pathvar = ev[i] + 5;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    int e = resolve(path, pathvar, full, sizeof full);
    const struct proc_prog *own = 0;
    if (!e && is_stub(full)) own = proc_find_prog(base);
    else if (e == -ENOENT && !strchr(path, '/')) { own = proc_find_prog(path); if (own) e = 0; }
    if (e) return e;
    if (!own && !is_exec_file(full)) return -EACCES;
    int pfd[2];
    if (dv_pipe2(pfd, DV_O_CLOEXEC)) pfd[0] = pfd[1] = -1;
    long pid = sc(NR_fork, 0, 0, 0);
    if (pid < 0) { if (pfd[0] >= 0) { dv_close(pfd[0]); dv_close(pfd[1]); } return (int)pid; }
    if (pid == 0) {
        if (pfd[0] >= 0) dv_close(pfd[0]);
        child_setup(opt, pfd[1]);
        if (envp && envp != env) {                     /* the child's p_getenv sees envp */
            env = 0; dv_environ = (char **)envp; env_init();
        }
        if (own) {
            if (pfd[1] >= 0) dv_close(pfd[1]);
            int argc = 0;
            while (argv[argc]) argc++;
            p_exit(dvsh_run(own, argc, (char **)argv));
        }
        long r = dv_syscall(NR_execve, (long)full, (long)argv, (long)(envp ? envp : env), 0, 0, 0);
        int err = (int)-r;
        if (pfd[1] >= 0) dv_write(pfd[1], &err, sizeof err);
        dv_exit_group(r == -ENOENT ? 127 : 126);
    }
    if (opt && opt->pgid == -1) sc(NR_setpgid, pid, pid, 0);       /* both sides: no race with tcsetpgrp */
    else if (opt && opt->pgid > 0) sc(NR_setpgid, pid, opt->pgid, 0);
    if (pfd[0] >= 0) {
        dv_close(pfd[1]);
        int err = 0;
        long n;
        do n = dv_read(pfd[0], &err, sizeof err); while (n == -EINTR);
        dv_close(pfd[0]);
        if (n == sizeof err && err > 0) {
            int st;
            while (proc_wait((int)pid, &st, 0) == -EINTR) { }
            return -err;
        }
    }
    return (int)pid;
}
int proc_spawn_fn(const char *name, int (*fn)(void *), void *arg, void (*freefn)(void *),
                  const struct proc_spawn_opts *opt)
{
    (void)name;
    long pid = sc(NR_fork, 0, 0, 0);
    if (pid < 0) { if (freefn) freefn(arg); return (int)pid; }
    if (pid == 0) {
        child_setup(opt, -1);
        p_exit(fn(arg));
    }
    if (opt && opt->pgid == -1) sc(NR_setpgid, pid, pid, 0);
    else if (opt && opt->pgid > 0) sc(NR_setpgid, pid, opt->pgid, 0);
    if (freefn) freefn(arg);                           /* the child has its own copy */
    return (int)pid;
}

/* /proc/procs (kernel/addons/linux/devctl.c): "pid ppid pgid state ring3 start_ms cpu_ms rss_kb tty name\tcmdline\tcwd" */
int proc_list(struct proc_info *out, int max)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/procs", (void **)&t, &n, 1 << 20)) return 0;
    int k = 0;
    for (char *l = t; l && *l && k < max; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        struct proc_info *p = &out[k];
        memset(p, 0, sizeof *p);
        char *f = l;
        long v[8];
        for (int i = 0; i < 8; i++) {
            if (i == 3) { p->state = *f; while (*f && *f != ' ') f++; while (*f == ' ') f++; v[i] = 0; continue; }
            v[i] = (long)kstrtoll(f, &f, 10);
            while (*f == ' ') f++;
        }
        p->pid = (int)v[0]; p->ppid = (int)v[1]; p->pgid = (int)v[2]; p->ring3 = (int)v[4];
        p->start_ms = (uint64_t)v[5]; p->cpu_ms = (uint64_t)v[6]; p->rss_kb = (uint32_t)v[7];
        char *sp = strchr(f, ' ');
        if (sp) { *sp = 0; strlcpy(p->tty, f, sizeof p->tty); f = sp + 1; }
        char *tab = strchr(f, '\t');
        if (tab) *tab = 0;
        strlcpy(p->name, f, sizeof p->name);
        if (tab) {
            char *t2 = strchr(tab + 1, '\t');
            if (t2) *t2 = 0;
            strlcpy(p->cmdline, tab + 1, sizeof p->cmdline);
        }
        if (p->pid > 0) k++;
        l = e ? e + 1 : 0;
    }
    kmfree(t);
    return k;
}

/* ------------------------------------------------- the kernel's side (devctl) */
int devctl(const char *fmt, ...)
{
    char b[VFS_PATH_MAX + 80];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || n >= (int)sizeof b) return -E2BIG;
    int fd = dv_open("/proc/devctl", 01 | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, b, (size_t)n);
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}
int clock_set_time(int64_t unix_sec, int source) { (void)source; return devctl("time %lld", (long long)unix_sec); }
void dmesg_clear(void) { devctl("dmesg-clear"); }
void klog_set_console_level(int level) { devctl("loglevel %d", level); }
int ui_app_launch(const char *id, const char *arg) { return devctl("launch %s%s%s", id, arg ? " " : "", arg ? arg : ""); }
int apps_open_path(const char *path) { return devctl("open %s", path); }
int ktimer_start(uint32_t ms, void (*fn)(void *arg), void *arg) { (void)ms; fn(arg); return 0; }
int vfs_mount(const char *source, const char *target, const char *fstype, uint32_t flags)
{
    return devctl("mount %s %s %s %s", source, target, fstype, (flags & VFS_MNT_RDONLY) ? "ro" : "rw");
}
int vfs_umount(const char *target) { return devctl("umount %s", target); }
int vfs_sync(void) { return devctl("sync"); }

/* /proc/kmsg: "LEVEL MS TEXT" lines; *cursor is the byte offset in it */
static char *kmsg;
static size_t kmsg_n;
int dmesg_read(uint32_t *cursor, struct klog_rec *rec, char *text, size_t cap)
{
    if (!kmsg && vfs_read_all("/proc/kmsg", (void **)&kmsg, &kmsg_n, 1 << 20)) return 0;
    if (*cursor >= kmsg_n) return 0;
    char *l = kmsg + *cursor, *e = memchr(l, '\n', kmsg_n - *cursor);
    size_t len = e ? (size_t)(e - l) : kmsg_n - *cursor;
    *cursor += (uint32_t)len + 1;
    char *f = l;
    memset(rec, 0, sizeof *rec);
    rec->level = (uint8_t)kstrtol(f, &f, 10);
    rec->ts_ms = (uint32_t)kstrtoul(f, &f, 10);
    if (*f == ' ') f++;
    size_t tl = len - (size_t)(f - l);
    if (tl >= cap) tl = cap - 1;
    memcpy(text, f, tl);
    text[tl] = 0;
    rec->len = (uint16_t)tl;
    return 1;
}

/* free: /proc/meminfo (kB) */
static uint64_t mi_field(const char *t, const char *key)
{
    const char *p = strstr(t, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ' ' || *p == ':') p++;
    return kstrtoull(p, 0, 10) * 1024ull;
}
void vm_mem_summary(struct vm_summary *s)
{
    char *t = 0;
    size_t n = 0;
    memset(s, 0, sizeof *s);
    if (vfs_read_all("/proc/meminfo", (void **)&t, &n, 65536)) return;
    s->total = mi_field(t, "MemTotal");
    s->free = mi_field(t, "MemFree");
    s->shm = mi_field(t, "Shmem");
    s->cache = mi_field(t, "\nCached");
    s->avail = mi_field(t, "MemAvailable");
    s->swap_total = mi_field(t, "SwapTotal");
    s->swap_free = mi_field(t, "SwapFree");
    s->used = s->total > s->free ? s->total - s->free : 0;
    kmfree(t);
}

/* ------------------------------------------------- the rest of vfs.h */
ssize_t vfs_readlink(const char *path, char *buf, size_t cap)
{
    long n = sc(NR_readlink, (long)path, (long)buf, (long)cap);
    if (n >= 0 && (size_t)n < cap) buf[n] = 0;
    return n;
}
int vfs_symlink(const char *target, const char *linkpath) { return (int)sc(NR_symlink, (long)target, (long)linkpath, 0); }
int vfs_chmod(const char *path, uint32_t mode) { return (int)sc(NR_chmod, (long)path, mode, 0); }
int vfs_utime(const char *path, int64_t mtime)
{
    struct { long s, ns; } ts[2] = { { 0, (1L << 30) - 2 }, { (long)mtime, 0 } };   /* atime: UTIME_OMIT */
    return (int)dv_syscall(NR_utimensat, -100 /* AT_FDCWD */, (long)path, (long)ts, 0, 0, 0);
}
int vfs_statfs(const char *path, struct vfs_statfs *out)
{
    struct { long type, bsize; uint64_t blocks, bfree, bavail, files, ffree; long fsid[2]; long namelen, frsize, flags, spare[4]; } k;
    memset(&k, 0, sizeof k);
    long r = sc(NR_statfs, (long)path, (long)&k, 0);
    if (r < 0) return (int)r;
    memset(out, 0, sizeof *out);
    out->bsize = (uint32_t)k.bsize;
    out->blocks = k.blocks;
    out->bfree = k.bfree;
    out->bavail = k.bavail;
    out->files = k.files;
    out->ffree = k.ffree;
    return 0;
}
/* /proc/mounts: "source target type ro|rw 0 0" */
int vfs_mounts(struct vfs_mountinfo *out, int max)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/mounts", (void **)&t, &n, 65536)) return 0;
    int k = 0;
    for (char *l = t; l && *l && k < max; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *w[4] = { l, 0, 0, 0 };
        for (int i = 1; i < 4; i++) { w[i] = w[i - 1] ? strchr(w[i - 1], ' ') : 0; if (w[i]) *w[i]++ = 0; }
        if (w[3]) {
            memset(&out[k], 0, sizeof out[k]);
            strlcpy(out[k].source, w[0], sizeof out[k].source);
            strlcpy(out[k].target, w[1], sizeof out[k].target);
            strlcpy(out[k].fstype, w[2], sizeof out[k].fstype);
            if (!strncmp(w[3], "ro", 2)) out[k].flags |= VFS_MNT_RDONLY;
            k++;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(t);
    return k;
}
