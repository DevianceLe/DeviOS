/* tty.c -- terminals: the line discipline (proc.h's termios subset),
 * pseudo-terminals /dev/pts/N for Terminal windows, /dev/tty, and the test
 * serial terminal /dev/ttyS1 (COM2, 0x2F8, polled, 115200 8N1, started only
 * with the command line com2shell=1).
 *
 * Input arrives from the device side (tty_input: the Terminal window's key
 * handler on task 0, or the COM2 poller) and goes through ICRNL, ISIG
 * (^C SIGINT, ^\ SIGQUIT, ^Z SIGTSTP to the foreground group), ICANON line
 * editing (Backspace, ^U, ^W, ^D) and ECHO.  Readers block (signal-aware)
 * until a line, or VMIN bytes / VTIME, is there.  Output from programs gets
 * ONLCR and goes to the device: a 64 KiB ring the window drains, or the
 * UART. */
#include "r3apps.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "uproc.h"           /* ucopy_out for /dev/ptmx */

#define TTY_IN   4096
#define TTY_OUT  65536
#define TTY_LINE 1024
#define TTY_MAX  16

struct tty {
    int used, index, kind;           /* kind 1 = pts, 2 = serial */
    char name[16];
    struct p_termios t;
    struct tty_winsize ws;
    int fg_pgid, sid;
    /* cooked input ready for readers */
    char ib[TTY_IN];
    uint32_t ih, it;                 /* monotonic */
    uint32_t eofs[16];               /* positions of ^D markers */
    int neof, nl;
    char line[TTY_LINE];
    int llen;
    struct waitq rq, wq;
    /* pts: output for the window */
    char *ob;
    uint32_t oh, ot;
    int hup, master_open, opens;
    uint16_t port;                   /* serial */
    int rwait;                       /* readers blocked in tty_read now */
    uint32_t rblocks;                /* ... and how many times one blocked */
};
static struct tty ttys[TTY_MAX];
/* a poll/select found no input on ttys[i] (readline waits in pselect, not in read)
 * ... and when it last looked.  Beside struct tty, so that a live patch keeps its layout. */
static uint8_t tty_polling[TTY_MAX];
static uint64_t tty_poll_ms[TTY_MAX];

const char *tty_name(struct tty *t) { return t->name; }
int tty_path(struct tty *t, char *buf, size_t cap) { return ksnprintf(buf, cap, "/dev/%s", t->name); }

/* ------------------------------------------------------------- output */
static void dev_out(struct tty *t, const char *s, int n)
{
    if (t->kind == 2) {
        for (int i = 0; i < n; i++) {
            for (int k = 0; k < 100000 && !(inb((uint16_t)(t->port + 5)) & 0x20); k++) { }
            outb(t->port, (uint8_t)s[i]);
        }
        return;
    }
    if (!t->ob) return;
    for (int i = 0; i < n; i++) {
        if (t->ot - t->oh >= TTY_OUT) break;           /* echo on task 0 never blocks */
        t->ob[t->ot++ % TTY_OUT] = s[i];
    }
}
static void out_cooked(struct tty *t, const char *s, int n)
{
    if (!(t->t.flags & P_ONLCR)) { dev_out(t, s, n); return; }
    int start = 0;
    for (int i = 0; i < n; i++)
        if (s[i] == '\n') {
            dev_out(t, s + start, i - start);
            dev_out(t, "\r\n", 2);
            start = i + 1;
        }
    dev_out(t, s + start, n - start);
}
static void echo(struct tty *t, const char *s, int n) { if (t->t.flags & P_ECHO) out_cooked(t, s, n); }

/* -------------------------------------------------------------- input */
static void push_in(struct tty *t, const char *s, int n)
{
    for (int i = 0; i < n && t->it - t->ih < TTY_IN; i++) {
        t->ib[t->it++ % TTY_IN] = s[i];
        if (s[i] == '\n') t->nl++;
    }
    tty_polling[t->index] = 0;
    waitq_wake_all(&t->rq);
}
static void push_eof(struct tty *t)
{
    if (t->neof < 16) t->eofs[t->neof++] = t->it;
    waitq_wake_all(&t->rq);
}
static int utf8_cont(char c) { return ((uint8_t)c & 0xC0) == 0x80; }
static void erase_char(struct tty *t)
{
    if (!t->llen) return;
    do t->llen--; while (t->llen && utf8_cont(t->line[t->llen]));
    echo(t, "\b \b", 3);
}
void tty_input(struct tty *t, const char *buf, int n)
{
    if (!t || !t->used) return;
    for (int i = 0; i < n; i++) {
        char c = buf[i];
        uint32_t f = t->t.flags;
        if ((f & P_ICRNL) && c == '\r') c = '\n';
        if (f & P_ISIG) {
            int sig = c == 3 ? SIGINT : c == 0x1C ? SIGQUIT : c == 0x1A ? SIGTSTP : 0;
            if (sig) {
                char e[3] = { '^', (char)(c + 64), 0 };
                echo(t, e, 2);
                t->llen = 0;
                if (sig != SIGTSTP) { t->ih = t->it; t->nl = 0; t->neof = 0; }
                if (t->fg_pgid) proc_kill(-t->fg_pgid, sig);
                continue;
            }
        }
        if (f & P_ICANON) {
            if (c == 0x7F || c == 0x08) { erase_char(t); continue; }
            if (c == 0x15) { while (t->llen) erase_char(t); continue; }
            if (c == 0x17) {
                while (t->llen && t->line[t->llen - 1] == ' ') erase_char(t);
                while (t->llen && t->line[t->llen - 1] != ' ') erase_char(t);
                continue;
            }
            if (c == 0x04) {
                push_in(t, t->line, t->llen);
                t->llen = 0;
                push_eof(t);
                continue;
            }
            if (c == '\n') {
                echo(t, "\n", 1);
                if (t->llen < TTY_LINE) t->line[t->llen++] = '\n';
                push_in(t, t->line, t->llen);
                t->llen = 0;
                continue;
            }
            if (t->llen < TTY_LINE - 1) {
                t->line[t->llen++] = c;
                if ((uint8_t)c >= 0x20 || c == '\t') echo(t, &c, 1);
                else { char e[2] = { '^', (char)(c + 64) }; echo(t, e, 2); }
            }
            continue;
        }
        push_in(t, &c, 1);
        echo(t, &c, 1);
    }
}

static int has_line(struct tty *t) { return t->nl > 0 || t->neof > 0; }

static ssize_t tty_read(struct tty *t, char *buf, size_t n)
{
    if (t->t.flags & P_ICANON) {
        while (!has_line(t)) {
            if (t->hup) return 0;
            t->rwait++; t->rblocks++;
            int r = proc_block(&t->rq, 0);
            t->rwait--;
            if (r == -EINTR || r == -EAGAIN) return r;
        }
        size_t k = 0;
        while (k < n) {
            if (t->neof && t->eofs[0] == t->ih) {
                if (k == 0) {                /* consume the ^D: EOF (or end of a partial line) */
                    memmove(t->eofs, t->eofs + 1, sizeof t->eofs[0] * (size_t)(--t->neof));
                }
                break;
            }
            if (t->ih == t->it) break;
            char c = t->ib[t->ih++ % TTY_IN];
            buf[k++] = c;
            if (c == '\n') { t->nl--; break; }
        }
        waitq_wake_all(&t->wq);
        return (ssize_t)k;
    }
    uint32_t vmin = t->t.vmin, vtime = t->t.vtime;
    uint64_t end = vtime ? clock_ms() + vtime * 100u : 0;
    for (;;) {
        uint32_t avail = t->it - t->ih;
        if (avail && (avail >= vmin || avail >= n || (vtime && clock_ms() >= end))) break;
        if (!vmin && !vtime) return 0;
        if (t->hup) { if (!avail) return 0; break; }
        uint32_t wait = 0;
        if (vtime) {
            uint64_t now = clock_ms();
            if (now >= end) { if (!avail) return 0; break; }
            wait = (uint32_t)(end - now);
        }
        t->rwait++; t->rblocks++;
        int r = proc_block(&t->rq, wait);
        t->rwait--;
        if (r == -EINTR || r == -EAGAIN) return r;
    }
    size_t k = 0;
    while (k < n && t->ih != t->it) {
        char c = t->ib[t->ih++ % TTY_IN];
        if (c == '\n') t->nl--;
        buf[k++] = c;
    }
    t->neof = 0;
    return (ssize_t)k;
}
static ssize_t tty_write(struct tty *t, const char *buf, size_t n)
{
    if (t->hup) return -EIO;
    if (t->kind == 1) {
        /* block while the window has not drained the ring */
        size_t need = n + n / 8 + 2;
        if (need > TTY_OUT / 2) need = TTY_OUT / 2;
        while (TTY_OUT - (t->ot - t->oh) < need) {
            if (t->hup) return -EIO;
            if (task_in_main()) break;
            int r = proc_block(&t->wq, 50);
            if (r == -EINTR) return -EINTR;
        }
        if (n > TTY_OUT / 3) n = TTY_OUT / 3;
    }
    out_cooked(t, buf, (int)n);
    return (ssize_t)n;
}

/* ------------------------------------------------------- the VFS node */
static struct tty *ctty_of_caller(void);
struct tty *proc_ctty(void);                    /* proc.c */
void proc_set_ctty(struct tty *t);
void proc_drop_ctty(struct tty *t);
static struct tty *node_tty(void *ctx) { return ctx ? (struct tty *)ctx : ctty_of_caller(); }
static int n_open(void *ctx, int flags)
{
    (void)flags;
    struct tty *t = node_tty(ctx);
    if (!t) return -ENXIO;
    t->opens++;
    return 0;
}
/* a pts whose window and every file on it are gone gives its slot back
 * (there are TTY_MAX; before, the 17th Terminal of a boot could not open) */
static void tty_release(struct tty *t)
{
    if (t->kind != 1 || !t->hup || t->master_open || t->opens > 0) return;
    kmfree(t->ob);
    t->ob = 0;
    t->used = 0;
    proc_drop_ctty(t);                          /* a program that outlived its window must not get the next one's */
}
static void n_close(void *ctx)
{
    struct tty *t = node_tty(ctx);
    if (t && t->opens) t->opens--;
    if (t) tty_release(t);
}
static struct tty *com2;
static int com2_pid, com2_said;
static ssize_t n_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct tty *t = node_tty(ctx);
    /* the test console is ready when its shell first reads (a ring-3
     * dvsh takes a moment to start; input sent before would be echoed twice) */
    if (t && t == com2 && !com2_said) {
        com2_said = 1;
        klog(KLOG_INFO, "tty: COM2 shell on /dev/ttyS1 pid %d", com2_pid);
    }
    return t ? tty_read(t, buf, n) : -ENXIO;
}
static ssize_t n_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct tty *t = node_tty(ctx);
    return t ? tty_write(t, buf, n) : -ENXIO;
}
static int n_ioctl(void *ctx, uint32_t req, void *arg)
{
    if (!ctx && req == TTY_IOC_GET) {           /* a /dev/tty asked which terminal it is: ctty_of_caller asks this very question */
        struct tty *own = proc_ctty();
        if (!own || !own->used) return -ENOTTY;
        *(struct tty **)arg = own;
        return 0;
    }
    struct tty *t = node_tty(ctx);
    if (!t) return -ENXIO;
    switch (req) {
    case TTY_TCGETS: *(struct p_termios *)arg = t->t; return 0;
    case TTY_TCSETSF: t->ih = t->it; t->nl = 0; t->neof = 0; /* fall through */
    case TTY_TCSETS: case TTY_TCSETSW: {
        uint32_t old = t->t.flags;
        t->t = *(const struct p_termios *)arg;
        if ((old & P_ICANON) && !(t->t.flags & P_ICANON) && t->llen) {   /* hand the partial line over */
            push_in(t, t->line, t->llen);
            t->llen = 0;
        }
        return 0; }
    case TTY_TIOCGPGRP: *(int *)arg = t->fg_pgid; return 0;
    case TTY_TIOCSPGRP: t->fg_pgid = *(int *)arg; return 0;
    case TTY_TIOCSCTTY:
        t->sid = arg ? *(int *)arg : p_getpid();
        if (!arg) proc_set_ctty(t);
        return 0;   /* 0 = from a Linux program */
    case TTY_TIOCGWINSZ: *(struct tty_winsize *)arg = t->ws; return 0;
    case TTY_TIOCSWINSZ: tty_set_winsize(t, ((struct tty_winsize *)arg)->rows, ((struct tty_winsize *)arg)->cols); return 0;
    case TTY_IOC_GET: *(struct tty **)arg = t; return 0;
    }
    return -ENOTTY;
}
static int n_poll(void *ctx)
{
    struct tty *t = node_tty(ctx);
    if (!t) return VFS_POLLHUP;
    int r = VFS_POLLOUT;
    if (t->it != t->ih || t->neof) r |= VFS_POLLIN;
    else {                                   /* a poller waiting for input counts as a reader */
        if (!tty_polling[t->index]) { tty_polling[t->index] = 1; t->rblocks++; }
        tty_poll_ms[t->index] = clock_ms();
    }
    if (t->hup) r |= VFS_POLLHUP;
    return r;
}
static const struct vfs_node_ops tty_ops = {
    .open = n_open, .read = n_read, .write = n_write, .ioctl = n_ioctl, .poll = n_poll, .close = n_close };

/* /dev/tty: the caller's controlling terminal, found through an fd it holds */
static struct tty *ctty_of_caller(void)
{
    struct tty *own = proc_ctty();
    if (own && own->used) return own;
    for (int fd = 0; fd < 3; fd++) {
        vfs_file *f = p_file(fd);
        struct tty *t = 0;
        if (f && vfs_ioctl(f, TTY_IOC_GET, &t) == 0 && t) return t;
    }
    return 0;
}

static struct tty *tty_alloc(int kind, const char *name)
{
    for (int i = 0; i < TTY_MAX; i++) {
        struct tty *t = &ttys[i];
        if (t->used) continue;
        memset(t, 0, sizeof *t);
        t->used = 1;
        t->index = i;
        tty_polling[i] = 0;
        t->kind = kind;
        strlcpy(t->name, name, sizeof t->name);
        t->t.flags = P_ICANON | P_ECHO | P_ISIG | P_ICRNL | P_ONLCR;
        t->t.vmin = 1;
        t->ws.rows = 24;
        t->ws.cols = 80;
        return t;
    }
    return 0;
}

/* ------------------------------------------------------- pseudo-terminals */
static int pts_next;
struct tty *tty_pty_open(int *index)
{
    char name[16];
    int n = pts_next++;
    ksnprintf(name, sizeof name, "pts/%d", n);
    struct tty *t = tty_alloc(1, name);
    if (!t) return 0;
    t->ob = kmalloc(TTY_OUT);
    if (!t->ob) { t->used = 0; return 0; }
    t->master_open = 1;
    char path[32];
    ksnprintf(path, sizeof path, "/dev/%s", name);
    if (vfs_synth_node(path, S_IFCHR | 0620, (136 << 8) | (uint32_t)n, &tty_ops, t)) {
        kmfree(t->ob);
        t->used = 0;
        return 0;
    }
    if (index) *index = n;
    return t;
}
int tty_master_read(struct tty *t, char *buf, int n)
{
    int k = 0;
    while (k < n && t->oh != t->ot) buf[k++] = t->ob[t->oh++ % TTY_OUT];
    if (k) waitq_wake_all(&t->wq);
    return k;
}
int tty_reader_idle(struct tty *t, uint32_t *gen)
{
    if (gen) *gen = t->rblocks;
    int waiting = t->rwait > 0 || (tty_polling[t->index] && clock_ms() - tty_poll_ms[t->index] < 200);
    return waiting && t->ih == t->it && t->llen == 0 && t->ot == t->oh;
}
void tty_master_close(struct tty *t)
{
    char path[32];
    t->hup = 1;
    t->master_open = 0;
    waitq_wake_all(&t->rq);
    waitq_wake_all(&t->wq);
    if (t->sid) proc_kill(-t->sid, SIGHUP);
    if (t->fg_pgid && t->fg_pgid != t->sid) proc_kill(-t->fg_pgid, SIGHUP);
    if (t->sid) proc_kill(-t->sid, SIGCONT);
    tty_path(t, path, sizeof path);
    vfs_synth_remove(path);
    /* the struct stays allocated while open files point at it */
    tty_release(t);
}
void tty_set_winsize(struct tty *t, int rows, int cols)
{
    if (rows < 1 || cols < 1) return;
    if (t->ws.rows == rows && t->ws.cols == cols) return;
    t->ws.rows = (uint16_t)rows;
    t->ws.cols = (uint16_t)cols;
    if (t->fg_pgid) proc_kill(-t->fg_pgid, 28);       /* SIGWINCH */
}

/* ------------------------------------------------- /dev/ptmx
 * The master side for ring-3 terminals (dv-term): every open makes a new
 * /dev/pts/N.  read = what the programs wrote (never blocks with O_NONBLOCK;
 * else it waits), write = typed bytes (tty_input), poll IN when output is
 * waiting.  ioctls: TIOCGPTN (the N), TIOCSPTLCK (accepted), TIOCSWINSZ /
 * TIOCGWINSZ, TIOCGPGRP (the foreground group), and PTMX_IDLE (ours,
 * _IOR('T', 0xE0, u64)): bit 0 = a reader waits at an empty terminal with the
 * output drained (tty_reader_idle), the rest = its block count (gen << 1). */
#define PTMX_TIOCGPTN  0x80045430u
#define PTMX_TIOCSPTLCK 0x40045431u
#define PTMX_IDLE      0x800854E0u
static void *m_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct tty *t = tty_pty_open(0);
    if (!t) { *err = -ENOSPC; return 0; }
    return t;
}
static void m_close(void *ctx) { tty_master_close((struct tty *)ctx); }
static ssize_t m_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct tty *t = ctx;
    for (;;) {
        int k = tty_master_read(t, buf, (int)(n > 65536 ? 65536 : n));
        if (k > 0 || !n) return k;
        if (flags & O_NONBLOCK) return -EAGAIN;
        if (p_sleep_ms(5) == -EINTR) return -EINTR;
    }
}
static ssize_t m_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct tty *t = ctx;
    if (t->hup) return -EIO;
    if (n > TTY_IN) n = TTY_IN;
    tty_input(t, buf, (int)n);
    return (ssize_t)n;
}
static int m_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct tty *t = ctx;
    switch (req) {
    case TTY_TIOCGWINSZ: *(struct tty_winsize *)arg = t->ws; return 0;
    case TTY_TIOCSWINSZ: tty_set_winsize(t, ((struct tty_winsize *)arg)->rows, ((struct tty_winsize *)arg)->cols); return 0;
    case TTY_TIOCGPGRP: *(int *)arg = t->fg_pgid; return 0;
    case VFS_IOC_LINUX: {
        struct vfs_linux_ioctl *li = arg;
        if (li->req == PTMX_TIOCSPTLCK) return 0;
        if (li->req == PTMX_TIOCGPTN) {
            int n = 0;
            const char *p = t->name + 4;                 /* "pts/N" */
            while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
            return ucopy_out(li->mm, li->arg, &n, 4, 1) ? -EFAULT : 0;
        }
        if (li->req == PTMX_IDLE) {
            uint32_t gen = 0;
            uint64_t v = (uint64_t)tty_reader_idle(t, &gen) | (uint64_t)gen << 1;
            return ucopy_out(li->mm, li->arg, &v, 8, 1) ? -EFAULT : 0;
        }
        return -ENOTTY; }
    }
    return -ENOTTY;
}
static int m_poll(void *ctx)
{
    struct tty *t = ctx;
    return VFS_POLLOUT | (t->ot != t->oh ? VFS_POLLIN : 0);
}
static const struct vfs_node_ops ptmx_ops = {
    .read = m_read, .write = m_write, .ioctl = m_ioctl, .poll = m_poll, .close = m_close, .open_priv = m_open };

/* ---------------------------------------------------------------- COM2 */
static int com2_poll(void *arg)
{
    (void)arg;
    char buf[64];
    int n = 0;
    while (n < (int)sizeof buf && (inb(0x2FD) & 0x01)) buf[n++] = (char)inb(0x2F8);
    if (n) tty_input(com2, buf, n);
    return n == (int)sizeof buf;
}
static void com2_start(void)
{
    outb(0x2FF, 0x5A);
    if (inb(0x2FF) != 0x5A) { klog(KLOG_INFO, "tty: no COM2"); return; }
    outb(0x2F9, 0x00);                   /* no interrupts */
    outb(0x2FB, 0x80);                   /* DLAB */
    outb(0x2F8, 0x01);                   /* 115200 */
    outb(0x2F9, 0x00);
    outb(0x2FB, 0x03);                   /* 8N1 */
    outb(0x2FA, 0xC7);                   /* FIFO on, cleared */
    outb(0x2FC, 0x03);                   /* DTR + RTS, OUT2 off: polled */
    com2 = tty_alloc(2, "ttyS1");
    if (!com2) return;
    com2->port = 0x2F8;
    vfs_synth_node("/dev/ttyS1", S_IFCHR | 0660, (4 << 8) | 65, &tty_ops, com2);
    kloop_add("com2", com2_poll, 0);
    /* the test console: the built-in shell (/bin/sh may be bash now) */
    char *argv[] = { "-dvsh", 0 };
    char *envp[] = { "HOME=/home/user", "PATH=/bin:/usr/bin", "TERM=vt100", "USER=user", "LOGNAME=user",
                     "SHELL=/bin/dvsh", "PS1=$ ", "XDG_RUNTIME_DIR=/run/user/1000", "WAYLAND_DISPLAY=wayland-0", 0 };
    com2_pid = proc_spawn_on_tty("/bin/dvsh", argv, envp, "/dev/ttyS1", "/home/user");
    klog(KLOG_INFO, "tty: COM2: started /bin/dvsh pid %d", com2_pid);
}

void tty_init(void)
{
    vfs_synth_node("/dev/tty", S_IFCHR | 0666, (5 << 8) | 0, &tty_ops, 0);
    vfs_synth_node("/dev/ptmx", S_IFCHR | 0666, (5 << 8) | 2, &ptmx_ops, 0);
    if (kcmdline_has("com2shell") && kcmdline_int("com2shell", 1)) com2_start();
}
