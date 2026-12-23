/* libc.c -- the few C library calls Doom makes, on libdvsys.
 * Strings and formatted text are klib.c's; files are buffered here.
 * stdout is quiet unless DOOM_VERBOSE=1: the start-up chatter would fill the system log. */
#include "klib.h"
#include "dvsys.h"
#include "stdio.h"
#include "stdlib.h"

#define NR_LSEEK 8
int errno;

/* ---- memory: big blocks (the game's own heap) straight from the system */
void *malloc(size_t n) { return kmalloc(n ? n : 1); }
void *calloc(size_t n, size_t size) { return kcalloc(n, size); }
void *realloc(void *p, size_t n) { return krealloc(p, n); }
void free(void *p) { kmfree(p); }

/* ---- files */
struct dv_file {
    int fd, writing, err;
    int len, at;                        /* reading: bytes in the buffer, the next one; writing: at = bytes waiting */
    long pos;                           /* where the buffer's start is in the file */
    unsigned char buf[4096];
};
static struct dv_file f_out = { .fd = 1, .writing = 1 }, f_err = { .fd = 2, .writing = 1 };
FILE *const dv_stdout = &f_out;
FILE *const dv_stderr = &f_err;

FILE *fopen(const char *path, const char *mode)
{
    int w = mode[0] == 'w', fd = dv_open(path, w ? DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC : DV_O_CLOEXEC, 0644);
    FILE *f;
    if (fd < 0) { errno = -fd; return 0; }
    f = kzalloc(sizeof *f);
    if (!f) { dv_close(fd); return 0; }
    f->fd = fd;
    f->writing = w;
    return f;
}

int fflush(FILE *f)
{
    int done = 0;
    if (!f->writing) return 0;
    while (done < f->at) {
        long r = dv_write(f->fd, f->buf + done, (size_t)(f->at - done));
        if (r <= 0) { f->err = 1; break; }
        done += (int)r;
    }
    f->pos += f->at;
    f->at = 0;
    return f->err ? EOF : 0;
}

int fclose(FILE *f)
{
    int e = fflush(f);
    if (dv_close(f->fd) < 0) e = EOF;
    kmfree(f);
    return e;
}

size_t fread(void *p, size_t size, size_t n, FILE *f)
{
    size_t want = size * n, got = 0;
    while (got < want) {
        int k = f->len - f->at;
        if (k <= 0) {
            long r;
            f->pos += f->len;
            f->len = f->at = 0;
            if (want - got >= sizeof f->buf) {          /* a big piece goes straight to its place */
                r = dv_read(f->fd, (char *)p + got, want - got);
                if (r <= 0) break;
                f->pos += r; got += (size_t)r;
                continue;
            }
            r = dv_read(f->fd, f->buf, sizeof f->buf);
            if (r <= 0) break;
            f->len = (int)r;
            continue;
        }
        if ((size_t)k > want - got) k = (int)(want - got);
        memcpy((char *)p + got, f->buf + f->at, (size_t)k);
        f->at += k;
        got += (size_t)k;
    }
    return size ? got / size : 0;
}

size_t fwrite(const void *p, size_t size, size_t n, FILE *f)
{
    size_t want = size * n, done = 0;
    while (done < want) {
        size_t k = sizeof f->buf - (size_t)f->at;
        if (k > want - done) k = want - done;
        memcpy(f->buf + f->at, (const char *)p + done, k);
        f->at += (int)k;
        done += k;
        if (f->at == (int)sizeof f->buf && fflush(f)) return 0;
    }
    return f->err ? 0 : n;
}

int fseek(FILE *f, long off, int whence)
{
    long r;
    if (whence == SEEK_CUR) { off += ftell(f); whence = SEEK_SET; }
    fflush(f);
    r = dv_syscall(NR_LSEEK, f->fd, off, whence, 0, 0, 0);
    if (r < 0) return -1;
    f->pos = r;
    f->len = f->at = 0;
    return 0;
}

long ftell(FILE *f) { return f->pos + f->at; }

char *fgets(char *s, int n, FILE *f)
{
    int k = 0;
    while (k + 1 < n && fread(s + k, 1, 1, f) == 1) if (s[k++] == '\n') break;
    s[k] = 0;
    return k ? s : 0;
}

/* ---- text */
static int verbose(void)
{
    static int v = -1;
    if (v < 0) { const char *e = dv_getenv("DOOM_VERBOSE"); v = e && *e == '1'; }
    return v;
}

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
    char b[1024];
    int n;
    if (f == &f_out && !verbose()) return 0;
    n = kvsnprintf(b, sizeof b, fmt, ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    fwrite(b, 1, (size_t)n, f);
    if (f == &f_out || f == &f_err) fflush(f);
    return n;
}
int printf(const char *fmt, ...)
{
    va_list ap; int n;
    va_start(ap, fmt); n = vfprintf(&f_out, fmt, ap); va_end(ap);
    return n;
}
int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap; int n;
    va_start(ap, fmt); n = vfprintf(f, fmt, ap); va_end(ap);
    return n;
}
int vsnprintf(char *b, size_t n, const char *fmt, va_list ap) { return kvsnprintf(b, n, fmt, ap); }
int snprintf(char *b, size_t n, const char *fmt, ...)
{
    va_list ap; int r;
    va_start(ap, fmt); r = kvsnprintf(b, n, fmt, ap); va_end(ap);
    return r;
}
int puts(const char *s) { return printf("%s\n", s); }
int putchar(int c) { return printf("%c", c); }

/* ---- the rest */
int remove(const char *path) { return dv_unlink(path) < 0 ? -1 : 0; }
int rename(const char *from, const char *to) { return dv_rename(from, to) < 0 ? -1 : 0; }
int mkdir(const char *path, unsigned mode) { return dv_mkdir(path, (int)mode) < 0 ? -1 : 0; }
char *getenv(const char *name) { return (char *)dv_getenv(name); }
void exit(int code) { dv_exit_group(code); }
int abs(int v) { return v < 0 ? -v : v; }
int atoi(const char *s) { return (int)kstrtol(s, 0, 10); }
long strtol(const char *s, char **end, int base) { return kstrtol(s, end, base); }
unsigned long strtoul(const char *s, char **end, int base) { return kstrtoul(s, end, base); }
char *strdup(const char *s) { return kstrdup(s); }
char *strncpy(char *d, const char *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}
