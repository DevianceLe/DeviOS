/* rt_host.c -- compiler/rt.h over the PC's C library, for dvtar-host (the
 * PC build of dvtar: `make ports/tools/dvtar-host`).  In the OS the same
 * calls are compiler/runtime.c.  Errors are -errno, as there.  The C library
 * calls main(); "@file" arguments are not expanded here (the PC has no
 * 64-argument limit). */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "rt.h"

int rt_open_mode(const char *path, int how, long mode)
{
    int fl = O_RDONLY, fd;
    if (how == RT_O_WRITE) fl = O_WRONLY | O_CREAT | O_TRUNC;
    else if (how == RT_O_APPEND) fl = O_WRONLY | O_CREAT | O_APPEND;
    else if (how == RT_O_NEW) fl = O_WRONLY | O_CREAT | O_EXCL;
    fd = open(path, fl, (mode_t)mode);
    return fd < 0 ? -errno : fd;
}

int rt_open(const char *path, int how) { return rt_open_mode(path, how, 0644); }

long rt_read(int fd, void *buf, unsigned long n)
{
    long done = 0;
    while (n > 0) {
        ssize_t r = read(fd, (char *)buf + done, n);
        if (r < 0) { if (errno == EINTR) continue; return done ? done : -errno; }
        if (r == 0) break;
        done += r;
        n -= (unsigned long)r;
    }
    return done;
}

long rt_write(int fd, const void *buf, unsigned long n)
{
    long done = 0;
    while (n > 0) {
        ssize_t r = write(fd, (const char *)buf + done, n);
        if (r < 0) { if (errno == EINTR) continue; return done ? done : -errno; }
        if (r == 0) break;
        done += r;
        n -= (unsigned long)r;
    }
    return done;
}

int rt_close(int fd) { return close(fd) < 0 ? -errno : 0; }

long rt_file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) < 0) return -errno;
    return (long)st.st_size;
}

int rt_unlink(const char *path) { return unlink(path) < 0 ? -errno : 0; }

void *rt_alloc(unsigned long n)
{
    void *p;
    if (n == 0) n = 16;
    if (posix_memalign(&p, 16, n)) return 0;
    memset(p, 0, n);
    return p;
}

void rt_free(void *p) { free(p); }
void rt_exit(int code) { exit(code); }

void rt_puts(int fd, const char *s) { rt_write(fd, s, strlen(s)); }

void rt_putnum(int fd, long v)
{
    char b[24];
    int i = 23;
    unsigned long u = v < 0 ? (unsigned long)0 - (unsigned long)v : (unsigned long)v;
    b[i] = 0;
    do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u && i > 1);
    if (v < 0) b[--i] = '-';
    rt_puts(fd, b + i);
}

unsigned long rt_strlen(const char *s) { return strlen(s); }
void *rt_memcpy(void *d, const void *s, unsigned long n) { return memcpy(d, s, n); }
void *rt_memset(void *d, int c, unsigned long n) { return memset(d, c, n); }
int rt_memcmp(const void *a, const void *b, unsigned long n) { return memcmp(a, b, n); }
int rt_strcmp(const char *a, const char *b) { return strcmp(a, b); }

int rt_read_all(const char *path, char **data, unsigned long *len)
{
    int fd = rt_open(path, RT_O_RDONLY);
    unsigned long cap = 65536, n = 0;
    char *buf;
    if (fd < 0) return fd;
    buf = malloc(cap + 1);
    if (!buf) { close(fd); return -ENOMEM; }
    for (;;) {
        long r;
        if (n == cap) {
            char *nb = realloc(buf, cap * 2 + 1);
            if (!nb) { free(buf); close(fd); return -ENOMEM; }
            buf = nb;
            cap *= 2;
        }
        r = rt_read(fd, buf + n, cap - n);
        if (r < 0) { free(buf); close(fd); return (int)r; }
        if (r == 0) break;
        n += (unsigned long)r;
    }
    close(fd);
    buf[n] = 0;
    *data = buf;
    *len = n;
    return 0;
}

int rt_write_all(const char *path, const void *buf, unsigned long len)
{
    int fd = rt_open(path, RT_O_WRITE);
    long w;
    int c;
    if (fd < 0) return fd;
    w = rt_write(fd, buf, len);
    c = rt_close(fd);
    if (w < 0) return (int)w;
    if ((unsigned long)w != len) return -ENOSPC;
    return c;
}

int rt_mkdir(const char *path, int mode) { return mkdir(path, (mode_t)mode) < 0 ? -errno : 0; }
int rt_chmod(const char *path, int mode) { return chmod(path, (mode_t)mode) < 0 ? -errno : 0; }
/* DVTAR_NO_LINKS=1: refuse links with EPERM, as DeviOS's kernel does today (tests) */
static int no_links(void) { const char *e = getenv("DVTAR_NO_LINKS"); return e && e[0] == '1'; }
int rt_symlink(const char *target, const char *path) { if (no_links()) return -EPERM; return symlink(target, path) < 0 ? -errno : 0; }
int rt_link(const char *target, const char *path) { if (no_links()) return -EPERM; return link(target, path) < 0 ? -errno : 0; }

int rt_lstat(const char *path, struct rt_stat *st)
{
    struct stat s;
    if (lstat(path, &s) < 0) return -errno;
    st->mode = (unsigned int)s.st_mode;
    st->size = (long)s.st_size;
    st->mtime = (long)s.st_mtime;
    return 0;
}

int rt_set_mtime(const char *path, long secs)
{
    struct timeval tv[2];
    tv[0].tv_sec = secs; tv[0].tv_usec = 0;
    tv[1].tv_sec = secs; tv[1].tv_usec = 0;
    return utimes(path, tv) < 0 ? -errno : 0;
}

long rt_readlink(const char *path, char *buf, unsigned long cap)
{
    ssize_t r = readlink(path, buf, cap);
    if (r < 0) return -errno;
    if ((unsigned long)r < cap) buf[r] = 0;
    return (long)r;
}

long rt_dir_names(const char *path, char *buf, unsigned long cap)
{
    DIR *d = opendir(path);
    struct dirent *e;
    unsigned long used = 0;
    if (!d) return -errno;
    while ((e = readdir(d)) != 0) {
        unsigned long n;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        n = strlen(e->d_name) + 1;
        if (used + n > cap) { closedir(d); return -ERANGE; }
        memcpy(buf + used, e->d_name, n);
        used += n;
    }
    closedir(d);
    return (long)used;
}
