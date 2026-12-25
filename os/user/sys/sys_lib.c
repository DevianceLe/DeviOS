/* sys_lib.c -- what the commands of user/sys share (sys.h).  Provider. */
#include "sys.h"

/* ------------------------------------------------------------ output */
static char obuf[4096];
static size_t on;

ssize_t p_write(int fd, const void *buf, size_t n)
{
    size_t done = 0;
    if (buf != obuf) sys_flush();
    while (done < n) {
        long r = dv_write(fd, (const char *)buf + done, n - done);
        if (r == -EINTR) continue;
        if (r <= 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
    }
    return (ssize_t)done;
}
void sys_flush(void)
{
    size_t n = on;
    on = 0;
    if (n) p_write(1, obuf, n);
}
static int vout(int fd, const char *fmt, __builtin_va_list ap)
{
    __builtin_va_list aq;
    char *s = 0;
    __builtin_va_copy(aq, ap);
    int l = kvsnprintf(0, 0, fmt, aq);
    __builtin_va_end(aq);
    if (l <= 0 || !(s = kmalloc((size_t)l + 1))) return -1;
    kvsnprintf(s, (size_t)l + 1, fmt, ap);
    if (fd != 1 || (size_t)l > sizeof obuf) p_write(fd, s, (size_t)l);
    else {
        if (on + (size_t)l > sizeof obuf) sys_flush();
        memcpy(obuf + on, s, (size_t)l);
        on += (size_t)l;
    }
    kmfree(s);
    return l;
}
int p_printf(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int l = vout(1, fmt, ap);
    __builtin_va_end(ap);
    return l;
}
int p_dprintf(int fd, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int l = vout(fd, fmt, ap);
    __builtin_va_end(ap);
    return l;
}
int out_str(int fd, const char *s) { return fd == 1 ? p_printf("%s", s) : (int)p_write(fd, s, strlen(s)); }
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

/* ------------------------------------------------------------ files, the process */
ssize_t p_read(int fd, void *buf, size_t n) { return dv_read(fd, buf, n); }
int p_open(const char *path, int flags, uint32_t mode) { return dv_open(path, flags, (int)mode); }
int p_close(int fd) { return dv_close(fd); }
int p_abspath(const char *path, char *out, size_t cap) { return vfs_realpath(path, out, cap); }
int p_sleep_ms(uint32_t ms) { sys_flush(); return dv_sleep_ms(ms); }
int p_signal_pending(void) { return 0; }                       /* a signal ends the program by itself */

/* ------------------------------------------------------------ the core's text and command files */
/* all of it, with a NUL behind it; *err: how it ended (0, or a command's error, ptext.h).  A command that runs in a
 * task of its own says -EAGAIN until it is done. */
static char *read_all(int fd, int *err)
{
    size_t n = 0, cap = 4096;
    char *b = kmalloc(cap);
    for (uint32_t ms = 0; ; ) {
        if (b && n + 2048 > cap) {
            char *nb = krealloc(b, cap *= 2);
            if (!nb) kmfree(b);
            b = nb;
        }
        if (!b) { *err = -ENOMEM; return 0; }
        long r = dv_read(fd, b + n, cap - n - 1);
        if (r == -EINTR) continue;
        if (r == -EAGAIN) { dv_sleep_ms(ms = ms < 20 ? ms + 1 : 20); continue; }
        if (r <= 0) { *err = (int)r; break; }
        n += (size_t)r;
    }
    b[n] = 0;
    return b;
}
char *sys_text(const char *path, int *err)
{
    int e, fd = dv_open(path, DV_O_CLOEXEC, 0);
    char *t = 0;
    if (fd < 0) e = fd;
    else {
        t = read_all(fd, &e);
        dv_close(fd);
        if (e) { kmfree(t); t = 0; }
    }
    if (err) *err = e;
    return t;
}
char *sys_line(char **p)
{
    char *l = *p, *e;
    if (!*l) return 0;
    e = strchr(l, '\n');
    if (e) *e++ = 0;
    else e = l + strlen(l);
    *p = e;
    return l;
}
int sys_split(char *line, int sep, char **field, int max)
{
    int n = 0;
    while (n < max && *line) {
        field[n++] = line;
        if (n == max) break;
        char *e = strchr(line, sep);
        if (!e) { line += strlen(line); break; }
        *e = 0;
        line = e + 1;
    }
    for (int i = n; i < max; i++) field[i] = line + strlen(line);
    return n;
}
int sys_command(const char *path, const char *line, char **answer)
{
    int e = 0, fd = dv_open(path, 2 | DV_O_CLOEXEC, 0);        /* O_RDWR */
    if (answer) *answer = 0;
    if (fd < 0) return fd;
    sys_flush();
    long r = dv_write(fd, line, strlen(line));
    char *t = read_all(fd, &e);
    dv_close(fd);
    if (answer) *answer = t;
    else kmfree(t);
    return r < 0 ? (int)r : e;
}
int sys_missing(int argc, char **argv, const char *path, int err)
{
    (void)argc;
    cmd_err(argv[0], path, err);
    return 1;
}
