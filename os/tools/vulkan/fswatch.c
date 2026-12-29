/* fswatch.so: an LD_PRELOAD library for glibc programs that logs the files a program opens, looks at or
 * fails to open, and every ioctl that fails, to the file named by FSWATCH_LOG (else fd 2).
 * FSWATCH_IOCTL=1: every ioctl, not only the failing ones.  How docs/vulkan.md's part 1 was found (NVIDIA's driver dlopens glvnd's libEGL).
 * No libc headers.  Build (lib-debian's glibc):
 *   clang -target x86_64-linux-gnu -fuse-ld=lld -O2 -fPIC -shared -nostdlib -fno-stack-protector -o fswatch.so tools/vulkan/fswatch.c \
 *         -L/usr/lib/x86_64-linux-gnu -l:libc.so.6 -l:libdl.so.2 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef struct FILE FILE;
#define RTLD_NEXT ((void *)-1l)
extern void *dlsym(void *, const char *);
extern int *__errno_location(void);
extern char *getenv(const char *);

static long sys3(long n, long a, long b, long c)
{
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}
static long sys4(long n, long a, long b, long c, long d)
{
    long r;
    register long r10 __asm__("r10") = d;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return r;
}
static int logfd = -1;
static size_t slen(const char *s) { size_t n = 0; while (s && s[n]) n++; return n; }
static void put(char *b, int *l, const char *s) { while (s && *s && *l < 900) b[(*l)++] = *s++; }
static void putn(char *b, int *l, long v, int hex)
{
    char t[24]; int n = 0; unsigned long u = v < 0 && !hex ? -v : (unsigned long)v;
    if (v < 0 && !hex) b[(*l)++] = '-';
    do { t[n++] = "0123456789abcdef"[u % (hex ? 16 : 10)]; u /= hex ? 16 : 10; } while (u);
    while (n && *l < 900) b[(*l)++] = t[--n];
}
static void emit(const char *what, const char *path, long ret, int err)
{
    if (logfd < 0) {
        const char *f = getenv("FSWATCH_LOG");
        logfd = f ? (int)sys4(257, -100, (long)f, 01 | 0100 | 02000 | 02000000, 0644) : 2;
        if (logfd < 0) logfd = 2;
    }
    char b[1000]; int l = 0;
    put(b, &l, "[fs] "); putn(b, &l, sys3(39, 0, 0, 0), 0); put(b, &l, " "); put(b, &l, what); put(b, &l, " ");
    put(b, &l, path ? path : "(null)"); put(b, &l, " = "); putn(b, &l, ret, 0);
    if (ret < 0 && err) { put(b, &l, " errno "); putn(b, &l, err, 0); }
    b[l++] = '\n';
    sys3(1, logfd, (long)b, l);
}
#define NEXT(T, name) static __typeof__((T)0) real; if (!real) real = (T)dlsym(RTLD_NEXT, name)

int open(const char *p, int fl, int mode) { NEXT(int (*)(const char *, int, int), "open"); int r = real(p, fl, mode); emit("open", p, r, r < 0 ? *__errno_location() : 0); return r; }
int open64(const char *p, int fl, int mode) { NEXT(int (*)(const char *, int, int), "open64"); int r = real(p, fl, mode); emit("open64", p, r, r < 0 ? *__errno_location() : 0); return r; }
int __open_2(const char *p, int fl) { NEXT(int (*)(const char *, int), "__open_2"); int r = real(p, fl); emit("open", p, r, r < 0 ? *__errno_location() : 0); return r; }
int __open64_2(const char *p, int fl) { NEXT(int (*)(const char *, int), "__open64_2"); int r = real(p, fl); emit("open64", p, r, r < 0 ? *__errno_location() : 0); return r; }
int openat(int d, const char *p, int fl, int mode) { NEXT(int (*)(int, const char *, int, int), "openat"); int r = real(d, p, fl, mode); emit("openat", p, r, r < 0 ? *__errno_location() : 0); return r; }
int openat64(int d, const char *p, int fl, int mode) { NEXT(int (*)(int, const char *, int, int), "openat64"); int r = real(d, p, fl, mode); emit("openat64", p, r, r < 0 ? *__errno_location() : 0); return r; }
FILE *fopen(const char *p, const char *m) { NEXT(FILE *(*)(const char *, const char *), "fopen"); FILE *r = real(p, m); emit("fopen", p, r ? 0 : -1, r ? 0 : *__errno_location()); return r; }
FILE *fopen64(const char *p, const char *m) { NEXT(FILE *(*)(const char *, const char *), "fopen64"); FILE *r = real(p, m); emit("fopen64", p, r ? 0 : -1, r ? 0 : *__errno_location()); return r; }
int access(const char *p, int m) { NEXT(int (*)(const char *, int), "access"); int r = real(p, m); emit("access", p, r, r < 0 ? *__errno_location() : 0); return r; }
int __xstat(int v, const char *p, void *st) { NEXT(int (*)(int, const char *, void *), "__xstat"); int r = real(v, p, st); emit("stat", p, r, r < 0 ? *__errno_location() : 0); return r; }
int __xstat64(int v, const char *p, void *st) { NEXT(int (*)(int, const char *, void *), "__xstat64"); int r = real(v, p, st); emit("stat64", p, r, r < 0 ? *__errno_location() : 0); return r; }
int __lxstat(int v, const char *p, void *st) { NEXT(int (*)(int, const char *, void *), "__lxstat"); int r = real(v, p, st); emit("lstat", p, r, r < 0 ? *__errno_location() : 0); return r; }
int __lxstat64(int v, const char *p, void *st) { NEXT(int (*)(int, const char *, void *), "__lxstat64"); int r = real(v, p, st); emit("lstat64", p, r, r < 0 ? *__errno_location() : 0); return r; }
ssize_t readlink(const char *p, char *b, size_t n) { NEXT(ssize_t (*)(const char *, char *, size_t), "readlink"); ssize_t r = real(p, b, n); emit("readlink", p, r, r < 0 ? *__errno_location() : 0); return r; }
void *opendir(const char *p) { NEXT(void *(*)(const char *), "opendir"); void *r = real(p); emit("opendir", p, r ? 0 : -1, r ? 0 : *__errno_location()); return r; }
void *dlopen(const char *p, int f) { NEXT(void *(*)(const char *, int), "dlopen"); void *r = real(p, f); emit("dlopen", p, r ? 0 : -1, 0); return r; }
int ioctl(int fd, unsigned long req, void *arg)
{
    NEXT(int (*)(int, unsigned long, void *), "ioctl");
    int r = real(fd, req, arg);
    static int all = -1;
    if (all < 0) all = getenv("FSWATCH_IOCTL") != 0;
    if (r < 0 || all) {
        int e = r < 0 ? *__errno_location() : 0;
        char b[64]; int l = 0;
        put(b, &l, "fd "); putn(b, &l, fd, 0); put(b, &l, " req 0x"); putn(b, &l, (long)req, 1);
        b[l] = 0;
        emit("ioctl", b, r, e);
        if (r < 0) *__errno_location() = e;
    }
    return r;
}
