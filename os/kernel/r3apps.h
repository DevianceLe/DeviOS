/* r3apps.h -- the INTERNAL interfaces (not a contract): the tty layer,
 * process-layer extras the shell and the coreutils use, the shell's entry
 * points, the regex engine and the apps' hooks. */
#ifndef R3APPS_H
#define R3APPS_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "proc.h"
#include "task.h"

/* ------------------------------------------------------------------ tty */
struct tty;
/* ioctl requests (Linux numbers; the argument types are ours) */
#define TTY_TCGETS     0x5401u    /* struct p_termios * */
#define TTY_TCSETS     0x5402u
#define TTY_TCSETSW    0x5403u
#define TTY_TCSETSF    0x5404u    /* and flush pending input */
#define TTY_TIOCSCTTY  0x540Eu
#define TTY_TIOCGPGRP  0x540Fu    /* int * */
#define TTY_TIOCSPGRP  0x5410u    /* int * */
#define TTY_TIOCGWINSZ 0x5413u    /* struct tty_winsize * */
#define TTY_TIOCSWINSZ 0x5414u
#define TTY_IOC_GET    0x54F0u    /* struct tty ** (ours) */
struct tty_winsize { uint16_t rows, cols, xpix, ypix; };

/* A pseudo-terminal for a Terminal window: creates /dev/pts/N.  The app pushes typed bytes with
 * tty_input and drains the programs' output with tty_master_read.  0 on ENOMEM. */
struct tty *tty_pty_open(int *index);
void   tty_master_close(struct tty *t);       /* the window went away: SIGHUP, EOF */
int    tty_master_read(struct tty *t, char *buf, int n);   /* never blocks */
/* A reader (the shell at its prompt) is blocked on the terminal with no
 * input queued and the output drained; *gen counts every time a reader
 * blocked (so "idle again after I typed" is gen != the gen at typing). */
int    tty_reader_idle(struct tty *t, uint32_t *gen);
void   tty_input(struct tty *t, const char *buf, int n);   /* never blocks */
void   tty_set_winsize(struct tty *t, int rows, int cols);  /* SIGWINCH on change */
const char *tty_name(struct tty *t);          /* "pts/0" */
int    tty_path(struct tty *t, char *buf, size_t cap);      /* "/dev/pts/0" */
int    tty_fg_pgrp(struct tty *t);
void   tty_init(void);                        /* /dev/tty, /dev/console, COM2 (com2shell=1) */

/* -------------------------------------------------------- process extras */
#define PROC_WUNTRACED 0x2        /* proc_wait also reports stopped children */
#define PROC_WCONTINUED 0x8
/* Run fn(arg) as a new process (the shell's subshells, pipelines of
 * builtins).  argv only names it (ps).  freefn(arg) runs when it ends. */
int  proc_spawn_fn(const char *name, int (*fn)(void *), void *arg, void (*freefn)(void *),
                   const struct proc_spawn_opts *opt);
/* A session leader on a terminal device path (fds 0-2 open on it, its
 * controlling tty, a new group in the foreground).  From any context. */
int  proc_spawn_on_tty(const char *path, char *const argv[], char *const envp[], const char *ttypath,
                       const char *cwd);
int  proc_alive(int pid);
int  proc_exit_status(int pid, int *status);   /* 1 and the status once it ended (no reap) */
void proc_reap(int pid);                       /* forget an ended process nobody waits for */
/* signal dispositions of the current process */
#define PROC_SIG_DFL  0
#define PROC_SIG_IGN  1
#define PROC_SIG_CATCH 2           /* stays pending; the program polls it */
int  proc_signal(int sig, int how);            /* returns the old disposition */
int  proc_sig_take(void);                      /* lowest pending CAUGHT signal, cleared; 0 */
/* Signals the current process ignores but its children start with the
 * default action for (an interactive shell ignores Ctrl-C; its jobs must not). */
void proc_sig_children_default(uint32_t mask);
int  p_sleep_ms(uint32_t ms);
int  proc_block(struct waitq *q, uint32_t ms);  /* signal-aware wait: 0, -ETIMEDOUT, -EINTR, -EAGAIN */
int  proc_fd_dupfrom(int fd, int minfd);       /* F_DUPFD */
int  proc_fd_cloexec(int fd, int on);          /* FD_CLOEXEC: children do not inherit it (unless mapped to 0-2) */
int  p_getpgrp(void);
int  p_setpgid(int pid, int pgid);
int  p_setsid(void);         /* a new session/group, no controlling tty */
int  p_getppid(void);
uint32_t p_umask(uint32_t m);                  /* sets, returns the old one */
int  p_tty_name(int fd, char *buf, size_t cap);   /* "/dev/pts/0" */
int  p_open_tty(void);                         /* fd of the controlling terminal or -ENXIO */
int  proc_fd_kind(int fd);                     /* 0 none, 1 file, 2 pipe, 3 tty */
const char *proc_signame(int sig);             /* "INT" */
int  proc_signum(const char *name);            /* "INT", "SIGINT", "2" -> 2; -EINVAL */
const char *proc_sigdesc(int sig);             /* "Interrupt", "Segmentation fault" */
int  proc_count(void);
extern const struct proc_prog *const *proc_progs;   /* ring 3 (dvsh): its commands, for help/completion */
int  proc_prog_count(void);
const struct proc_prog *proc_prog_at(int i);

/* the shell (sh*.c) */
int  sh_main(int argc, char **argv);
void sh_register(void);
/* commands (cmd_*.c) */
void cmd_file_register(void);
void cmd_text_register(void);
void cmd_sys_register(void);
/* small output helpers for commands */
int  out_str(int fd, const char *s);
void cmd_err(const char *prog, const char *what, int err);   /* "prog: what: strerror" */
int  cmd_usage_err(const char *prog, const char *msg);       /* returns 2 */
/* line reader over an fd (buffered); returns length (w/o '\n' kept) or -1 at EOF */
struct lr { int fd; char *buf; size_t cap, len, pos; int eof; char *line; size_t lcap; };
void lr_init(struct lr *r, int fd);
long lr_get(struct lr *r, int *had_nl);        /* line in r->line (NUL-terminated) */
void lr_free(struct lr *r);
/* buffered writer */
struct bw { int fd; char buf[4096]; int n; int err; };
void bw_put(struct bw *w, const void *s, size_t n);
void bw_str(struct bw *w, const char *s);
void bw_ch(struct bw *w, char c);
void bw_printf(struct bw *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  bw_flush(struct bw *w);

/* small string buffer */
struct sbuf { char *s; int n, cap; };
void sb_add(struct sbuf *b, const char *s, int n);
void sb_ch(struct sbuf *b, char c);
void sb_str(struct sbuf *b, const char *s);
char *sb_take(struct sbuf *b);     /* NUL-terminated, ownership to the caller */

/* command helpers (cmd_text.c) */
struct cmd_opt { int ind, pos; const char *arg; int opt; };
/* getopt: spec like "nc:v" (':' = takes an argument).  Returns the option
 * letter, '?' after printing an error, or -1 at the first operand / "--". */
int  cmd_getopt(struct cmd_opt *o, int argc, char **argv, const char *spec);
int  cmd_open_in(const char *prog, const char *path);       /* "-" = 0; -1 after the error message */
int  cmd_slurp(int fd, char **buf, size_t *len);            /* read to EOF; 0 or -errno (EINTR) */
void cmd_human(uint64_t v, char *out);                      /* GNU -h: 999, 1.0K, 12K, 3.4M */
int  cmd_intr(void);                                        /* a signal is pending: 128+sig, else 0 */

/* ---------------------------------------------------------------- regex */
#define RX_EXTENDED 0x1
#define RX_ICASE    0x2
#define RX_NOSUB    0x4
#define RX_NEWLINE  0x8
struct regex;
struct rx_match { int so, eo; };
int  rx_compile(struct regex **out, const char *pat, int flags);   /* 0 or -EINVAL */
/* Leftmost(-longest) match in s[0..n) starting the search at `from`;
 * notbol: s is not at the start of a line.  1 and m[0..9] filled, 0. */
int  rx_exec(const struct regex *r, const char *s, int n, int from, int notbol, struct rx_match *m, int nm);
void rx_free(struct regex *r);
const char *rx_error(void);

/* glob-style pattern matching (sh, find -name) */
#define FNM_NOESCAPE 0x1
#define FNM_PATHNAME 0x2
#define FNM_PERIOD   0x4
#define FNM_CASEFOLD 0x10
int  sh_fnmatch(const char *pat, const char *s, int flags);   /* 0 = match */

/* --------------------------------------------------------------- the apps */
void apps_start(void);                         /* kui.c, once: registers Terminal; apps.autostart= */
void apps_tick(uint64_t now);                  /* kui.c: the desktop's loop */
int  term_launch_cmd(const char *cmdline);     /* new Terminal running a command */
void term_rescue_open(void);                   /* the kernel's Rescue Terminal (Ctrl+Alt+Shift+T) */
void editor_launch(const char *path);
int  apps_open_path(const char *path);              /* by type: text -> Editor */
void settings_launch(const char *page);
void devctl_init(int first);                    /* devctl.c, in linux.ko; first: not a new version of it */
extern int apps_autorun_done;

#endif
