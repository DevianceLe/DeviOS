/* proc.h -- round-3 contract: processes for the Unix terminal.  argv,
 * environ, file descriptors 0/1/2, pipes, exit status, signals, the native
 * program registry (/bin), and the ring-3 program ABI.
 *
 *           kernel/cmd_*.c; additive hooks in loader.c and kern.c).
 *
 * TWO KINDS OF PROGRAM
 *  - NATIVE programs: kernel functions `int main(int argc, char **argv)`
 *    registered with proc_register.  Each run is a process in its own
 *    cooperative task (task.h); it talks to the world ONLY through the p_*
 *    calls below (never klog for user-visible output), so pipes and
 *    redirection work.  It appears as /bin/<name> (a synthetic file,
 *    vfs.h), so $PATH lookup, `which` and `ls /bin` see it.
 *  - RING-3 programs: static Linux ELF64 programs (uproc.h,
 *    cc.bin, the int 0x80 ABI).
 *
 * CONVENTIONS for native programs (coreutils behaviour):
 *  - exit status 0 success, 1 failure, 2 usage error; 126 found but not
 *    executable; 127 not found; 128+N killed by signal N (Ctrl-C = 130);
 *  - errors to fd 2 as "<prog>: <what>: <kstrerror(err)>";
 *  - `--help` prints the usage to fd 1 and exits 0 (proc.c does this for
 *    every registered program with a usage text, before calling main);
 *  - check p_signal_pending() in loops (and between output lines) and
 *    return 128+sig; call task_yield() at least every ~20 ms of CPU work.
 *  - main must not keep static state across runs (several may run at once).
 *
 * STUBS before integration: p_write(1|2, ...) to the log, p_read(0) = 0
 * (EOF), proc_register stores the table so your own self-test can call
 * your main() with an argv. */
#ifndef PROC_H
#define PROC_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "vfs.h"

#define PROC_FD_MAX     256      /* was 32 (Chromium, Python, Wayland clients) */
#define PROC_ARG_MAX    (128 * 1024)    /* bytes of argv + environ */

/* ------------------------------------------------------------- registry */
typedef int (*proc_main_fn)(int argc, char **argv);
struct proc_prog {
    const char  *name;          /* "ls" -> /bin/ls */
    proc_main_fn main;
    const char  *summary;       /* one line for `help` and `man -k` */
    const char  *usage;         /* the text for `--help` and `man <name>`; may be 0 */
};
/* Register (any time; at init normally).  p must stay valid.  0, -EEXIST. */
int proc_register(const struct proc_prog *p);
/* a module's command, before the module goes away (its
 * /bin node too).  0, -ENOENT. */
int proc_unregister(const struct proc_prog *p);
/* a module's command: main runs through the module's
 * guard, and the command goes when the module goes (unload, reload, crash). */
struct module;
int proc_register_mod(const struct proc_prog *p, struct module *owner);
const struct proc_prog *proc_find_prog(const char *name);

/* -------------------------------------------------------------- signals */
#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGILL   4
#define SIGTRAP  5
#define SIGABRT  6
#define SIGFPE   8
#define SIGKILL  9
#define SIGSEGV 11
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20

/* wait status, Linux encoding */
#define PROC_WIFEXITED(s)   (((s) & 0x7F) == 0)
#define PROC_WEXITSTATUS(s) (((s) >> 8) & 0xFF)
#define PROC_WIFSIGNALED(s) (((s) & 0x7F) != 0 && ((s) & 0x7F) != 0x7F)
#define PROC_WTERMSIG(s)    ((s) & 0x7F)
#define PROC_WIFSTOPPED(s)  (((s) & 0xFF) == 0x7F)
/* A ring-3 program the kernel ends after a CPU fault exits as killed by:
 * SIGSEGV (#PF, #GP, #SS, #NP), SIGILL (#UD), SIGFPE (#DE, #MF, #XM),
 * SIGTRAP (#DB, #BP), SIGKILL (the watchdog) -- the shell shows 128+N. */
#define PROC_FAULT_SIGNAL(vec) \
    ((vec) == 0 || (vec) == 16 || (vec) == 19 ? SIGFPE : (vec) == 6 ? SIGILL : \
     (vec) == 1 || (vec) == 3 ? SIGTRAP : (vec) == 2 ? SIGKILL : SIGSEGV)

/* ------------------------------------------------- creating processes */
struct proc_spawn_opts {
    int  fd_in, fd_out, fd_err;  /* fds of the CALLER to become 0/1/2; -1 = inherit the caller's */
    const char *cwd;             /* 0 = the caller's */
    int  pgid;                   /* 0 = the caller's group; -1 = a new group led by the child */
    uint32_t flags;
};
#define PROC_SPAWN_NO_TTY 0x1    /* detach from the terminal (no Ctrl-C delivery) */
/* path: an absolute or relative path, or a bare name searched in $PATH
 * (envp's PATH, else the caller's).  "#!" scripts run their interpreter
 * with the script path as argv[1].  argv[0] is passed as given.  envp 0 =
 * the caller's environment.  Returns the pid (> 0) or -ENOENT (127),
 * -EACCES/-ENOEXEC (126), -ENOMEM. */
int proc_spawn(const char *path, char *const argv[], char *const envp[],
               const struct proc_spawn_opts *opt);
/* Wait for a child: returns its pid and the status, 0 with PROC_WNOHANG
 * while it runs, -ECHILD.  pid -1 = any child.  Blocks (task context). */
#define PROC_WNOHANG 0x1
#define PROC_WNOWAIT 0x01000000   /* report a dead child, leave it to be waited for again (waitid) */
int proc_wait(int pid, int *status, int options);
int proc_kill(int pid, int sig);            /* -pgid targets a group */
int proc_self(void);                        /* 0 when the caller is not a process */

struct proc_info {
    int      pid, ppid, pgid;
    char     name[32];
    char     state;              /* 'R' running/ready, 'S' sleeping, 'T' stopped, 'Z' zombie */
    int      ring3;              /* 1 for the ring-3 program */
    uint64_t start_ms;           /* clock_ms() at start */
    uint64_t cpu_ms;
    uint32_t rss_kb;
    char     tty[16];            /* "pts/0", "?" */
    char     cmdline[128];
};
int proc_list(struct proc_info *out, int max);

/* ------------------------------------- inside a program (current process)
 * Relative paths resolve against the process's cwd.  Return values follow
 * POSIX with -errno instead of errno. */
ssize_t p_read(int fd, void *buf, size_t n);
ssize_t p_write(int fd, const void *buf, size_t n);
int     p_open(const char *path, int flags, uint32_t mode);
int     p_close(int fd);
int     p_dup(int fd);
int     p_dup2(int fd, int fd2);
int     p_pipe(int fds[2]);                 /* 64 KiB buffer; read end fds[0] */
int64_t p_lseek(int fd, int64_t off, int whence);
int     p_fstat(int fd, struct vfs_stat *st);
int     p_stat(const char *path, struct vfs_stat *st);
int     p_lstat(const char *path, struct vfs_stat *st);
int     p_isatty(int fd);
vfs_file *p_file(int fd);                   /* the VFS handle behind an fd (readdir etc.) */
int     p_abspath(const char *path, char *out, size_t cap);   /* cwd-relative -> absolute */
int     p_chdir(const char *path);
int     p_getcwd(char *buf, size_t cap);
const char *p_getenv(const char *name);
int     p_setenv(const char *name, const char *value, int overwrite);
int     p_unsetenv(const char *name);
char  **p_environ(void);
int     p_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));       /* to fd 1 */
int     p_dprintf(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
__attribute__((noreturn)) void p_exit(int status);   /* returning from main = p_exit(ret) */
/* A signal is pending for this process (SIGINT from Ctrl-C, SIGTERM, SIGHUP
 * when its terminal closed): returns the lowest pending number, else 0. */
int     p_signal_pending(void);
int     p_getpid(void);

/* terminal control (a subset of termios) */
#define P_ICANON  0x01     /* line editing: Backspace, Ctrl-U, Ctrl-W; read returns whole lines */
#define P_ECHO    0x02
#define P_ISIG    0x04     /* Ctrl-C SIGINT, Ctrl-\ SIGQUIT, Ctrl-Z SIGTSTP */
#define P_ICRNL   0x08     /* CR -> NL on input */
#define P_ONLCR   0x10     /* NL -> CR NL on output */
struct p_termios {
    uint32_t flags;        /* P_* */
    uint8_t  vmin, vtime;  /* non-canonical reads: minimum bytes, timeout in 0.1 s */
};
int p_tcgetattr(int fd, struct p_termios *t);
int p_tcsetattr(int fd, const struct p_termios *t);
int p_winsize(int fd, int *rows, int *cols);     /* -ENOTTY for non-terminals */
int p_tcsetpgrp(int fd, int pgid);               /* the shell's job control */

/* Set up the registry, /bin, ttys, /dev/null /dev/zero.
 * Called from kern_main after vfs_init. */
void proc_init(void);
#endif /* PROC_H */
