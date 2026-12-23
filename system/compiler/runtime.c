/* runtime.c -- the OS runtime for a ring-3 program on DeviOS.
 *
 * Two programs link this file:
 *
 *     compiler as an OS program), and the other toolchain programs (as, ld,
 *     ...), which are written against rt.h.  This is the ONLY file that knows
 *     which system-call ABI is underneath.  Two variants:
 *
 *     RT_ABI_LINUX (the default since the round-4 merge: the Makefile's and
 *     syscall instruction; the program is a static ELF64 linked at 0x400000
 *     (ld -static -e _start), a real process.  _start is a 16-byte stub plus
 *     a pointer to _start_c (argc/argv from the initial stack).
 *
 *     without it (PROG_FORMAT=flat, kept for reference): the round-3 int 0x80
 *     ABI, a flat image at 0x01000000 (compiler/linker.ld) entered in
 *     compatibility mode (CS 0x1B); its first 32 bytes are i386 code that
 *     far-returns into the 64-bit user code segment 0x2B and calls _start64.
 *     on a merged kernel (it double-faults): build with the default.
 *
 *   i386 (Stage 0, unchanged): compiler/cc.bin, the F1 compiler, and the flat
 *     images it builds.  Built with gcc -m32 exactly as before, so cc.bin
 *     stays byte-identical.
 *
 * Both are selected by the compiler's own target macro (__x86_64__), which
 * gcc and the OS compiler both define for 64-bit code. */
#include "cc.h"

#ifdef __x86_64__
#include "rt.h"

/* ------------------------------------------------------------------ */
#ifdef RT_ABI_LINUX
/* -errno in rax for failures. A program is a static ELF64 (linked at 0x400000, entry _start below), a real
 * process with its own address space, so several of them run at once on any CPU. */
#define SYS_READ        0
#define SYS_WRITE       1
#define SYS_OPEN        2
#define SYS_CLOSE       3
#define SYS_STAT        4
#define SYS_BRK        12
#define SYS_UNLINK     87
#define SYS_GETDENTS64 217
#define SYS_EXIT_GROUP 231

static char **rt_envp;          /* (round 5) the environment (set by _start_c), for rt_run's children */

static long rt_sys(long nr, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "0"(nr), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r11", "memory", "cc");
    return ret;
}

/* Linux returns -errno directly in rax */
static long rt_res(long r) { return r; }
#else
/* the system calls (proc.h numbers).  Arguments go in ebx, ecx, edx; the
 * kernel returns a 32-bit value in eax: -errno for failures, an address
 * below 4 GiB for alloc. */
#define SYS_PRINT       0
#define SYS_ALLOC       3
#define SYS_EXIT        5
#define SYS_READ       16
#define SYS_WRITE      17
#define SYS_OPEN       18
#define SYS_CLOSE      19
#define SYS_STAT       22
#define SYS_UNLINK     26
#define SYS_READDIR    29

static long rt_sys(long nr, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"(nr), "b"(a), "c"(b), "d"(c)
                      : "memory", "cc");
    return ret;
}

/* the kernel's 32-bit result as a signed value (-errno) */
static long rt_res(long r)
{
    unsigned long u = (unsigned long)r & 0xFFFFFFFFul;
    if (u & 0x80000000ul) return (long)u - 0x100000000l;
    return (long)u;
}
#endif

/* open flags: the same octal values in proc.h and in Linux */
#define K_O_RDONLY   0
#define K_O_WRONLY   1
#define K_O_CREAT    0100
#define K_O_TRUNC    01000
#define K_O_APPEND   02000
#define K_O_DIRECTORY 0200000
#define K_O_EXCL     0200

/* ------------------------------------------------------------------ */
/* memory: a bump heap over the kernel's alloc (kalloc).  The kernel takes
 * every page back when the program exits, so nothing is ever freed. */
#define RT_CHUNK (4ul << 20)

static unsigned long rt_hp, rt_he;

#ifdef RT_ABI_LINUX
/* Linux: memory past the program's end through brk (demand-paged by the
 * kernel, so a big reservation costs nothing until it is touched) */
static unsigned long rt_brk;

static void *rt_kalloc(unsigned long n)
{
    if (n == 0 || n > (1ul << 40)) return 0;
    if (!rt_brk) rt_brk = (unsigned long)rt_sys(SYS_BRK, 0, 0, 0);
    unsigned long p = (rt_brk + 4095ul) & ~4095ul;
    unsigned long e = p + ((n + 4095ul) & ~4095ul);
    unsigned long r = (unsigned long)rt_sys(SYS_BRK, (long)e, 0, 0);
    if (r < e) return 0;
    rt_brk = e;
    return (void *)p;
}
#else
static void *rt_kalloc(unsigned long n)
{
    if (n == 0 || n > 0xFFFFF000ul) return 0;
    unsigned long r = (unsigned long)rt_sys(SYS_ALLOC, (long)n, 0, 0) & 0xFFFFFFFFul;
    return (void *)r;
}
#endif

void *rt_alloc(unsigned long n)
{
    n = (n + 15ul) & ~15ul;
    if (n == 0) n = 16;
    void *p;
    if (n > RT_CHUNK / 4) {
        p = rt_kalloc(n);                    /* big: a block of its own */
    } else {
        if (rt_he - rt_hp < n) {
            unsigned long c = (unsigned long)rt_kalloc(RT_CHUNK);
            if (!c) return 0;
            rt_hp = c;
            rt_he = c + RT_CHUNK;
        }
        p = (void *)rt_hp;
        rt_hp += n;
    }
    if (p) rt_memset(p, 0, n);
    return p;
}

void rt_free(void *p) { (void)p; }

/* the compiler's interface (cc.h) */
void  heap_init(void) { }
void *heap_alloc(uint32_t size) { return rt_alloc(size); }
void  heap_free(void *p) { (void)p; }
void *syscall_alloc(uint32_t size) { return rt_alloc(size); }
void  syscall_free(void *p) { (void)p; }

/* ------------------------------------------------------------------ */
/* strings and memory (compilers may call the plain names too) */
unsigned long rt_strlen(const char *s)
{
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}

void *rt_memcpy(void *d, const void *s, unsigned long n)
{
    unsigned char *a = (unsigned char *)d;
    const unsigned char *b = (const unsigned char *)s;
    unsigned long i;
    for (i = 0; i < n; i++) a[i] = b[i];
    return d;
}

void *rt_memset(void *d, int c, unsigned long n)
{
    unsigned char *a = (unsigned char *)d;
    unsigned long i;
    for (i = 0; i < n; i++) a[i] = (unsigned char)c;
    return d;
}

int rt_memcmp(const void *x, const void *y, unsigned long n)
{
    const unsigned char *a = (const unsigned char *)x;
    const unsigned char *b = (const unsigned char *)y;
    unsigned long i;
    for (i = 0; i < n; i++)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

int rt_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

void *memcpy(void *d, const void *s, unsigned long n) { return rt_memcpy(d, s, n); }
void *memset(void *d, int c, unsigned long n) { return rt_memset(d, c, n); }
int   memcmp(const void *a, const void *b, unsigned long n) { return rt_memcmp(a, b, n); }

void *memmove(void *d, const void *s, unsigned long n)
{
    unsigned char *a = (unsigned char *)d;
    const unsigned char *b = (const unsigned char *)s;
    if (a < b) {
        unsigned long i;
        for (i = 0; i < n; i++) a[i] = b[i];
    } else {
        while (n > 0) { n--; a[n] = b[n]; }
    }
    return d;
}

/* ------------------------------------------------------------------ */
/* files */
int rt_open_mode(const char *path, int how, long mode)
{
    long fl = K_O_RDONLY;
    if (how == RT_O_WRITE) fl = K_O_WRONLY | K_O_CREAT | K_O_TRUNC;
    else if (how == RT_O_APPEND) fl = K_O_WRONLY | K_O_CREAT | K_O_APPEND;
    else if (how == RT_O_NEW) fl = K_O_WRONLY | K_O_CREAT | K_O_EXCL;
    return (int)rt_res(rt_sys(SYS_OPEN, (long)path, fl, mode));
}

int rt_open(const char *path, int how) { return rt_open_mode(path, how, 0644); }

long rt_read(int fd, void *buf, unsigned long n)
{
    long done = 0;
    unsigned char *p = (unsigned char *)buf;
    while (n > 0) {
        unsigned long k = n > 0x40000000ul ? 0x40000000ul : n;
        long r = rt_res(rt_sys(SYS_READ, fd, (long)(p + done), (long)k));
        if (r < 0) return done ? done : r;
        if (r == 0) break;
        done += r;
        n -= (unsigned long)r;
    }
    return done;
}

long rt_write(int fd, const void *buf, unsigned long n)
{
    long done = 0;
    const unsigned char *p = (const unsigned char *)buf;
    while (n > 0) {
        unsigned long k = n > 0x40000000ul ? 0x40000000ul : n;
        long r = rt_res(rt_sys(SYS_WRITE, fd, (long)(p + done), (long)k));
        if (r < 0) return done ? done : r;
        if (r == 0) break;
        done += r;
        n -= (unsigned long)r;
    }
    return done;
}

int rt_close(int fd) { return (int)rt_res(rt_sys(SYS_CLOSE, fd, 0, 0)); }

#ifdef RT_ABI_LINUX
/* Linux x86-64 struct stat: 144 bytes, st_size at byte 48 */
long rt_file_size(const char *path)
{
    unsigned long st[18];
    long r = rt_res(rt_sys(SYS_STAT, (long)path, (long)st, 0));
    if (r < 0) return r;
    return (long)st[6];
}
#else
/* proc.h struct proc_stat32 */
struct rt_stat32 { uint32_t mode, size, mtime, ino, nlink, uid, gid, blocks; };

long rt_file_size(const char *path)
{
    struct rt_stat32 st;
    long r = rt_res(rt_sys(SYS_STAT, (long)path, (long)&st, 0));
    if (r < 0) return r;
    return (long)st.size;
}
#endif

int rt_unlink(const char *path) { return (int)rt_res(rt_sys(SYS_UNLINK, (long)path, 0, 0)); }

/* The classic Linux calls (at most three arguments, so rt_sys does them all); */
#ifdef RT_ABI_LINUX
#define SYS_LSTAT        6
#define SYS_MKDIR       83
#define SYS_LINK        86
#define SYS_SYMLINK     88
#define SYS_READLINK    89
#define SYS_CHMOD       90
#define SYS_UTIMES     235

int rt_mkdir(const char *path, int mode) { return (int)rt_sys(SYS_MKDIR, (long)path, mode, 0); }
int rt_chmod(const char *path, int mode) { return (int)rt_sys(SYS_CHMOD, (long)path, mode, 0); }
int rt_symlink(const char *target, const char *path) { return (int)rt_sys(SYS_SYMLINK, (long)target, (long)path, 0); }
int rt_link(const char *target, const char *path) { return (int)rt_sys(SYS_LINK, (long)target, (long)path, 0); }

/* Linux x86-64 struct stat: st_mode (32 bits) at byte 24, st_size at 48, st_mtime at 88 */
int rt_lstat(const char *path, struct rt_stat *st)
{
    unsigned long b[18];
    long r = rt_sys(SYS_LSTAT, (long)path, (long)b, 0);
    if (r < 0) return (int)r;
    st->mode = (unsigned int)(b[3] & 0xFFFFFFFFul);
    st->size = (long)b[6];
    st->mtime = (long)b[11];
    return 0;
}

/* utimes: struct timeval[2] (access, modification) */
int rt_set_mtime(const char *path, long secs)
{
    long tv[4];
    tv[0] = secs; tv[1] = 0; tv[2] = secs; tv[3] = 0;
    return (int)rt_sys(SYS_UTIMES, (long)path, (long)tv, 0);
}

long rt_readlink(const char *path, char *buf, unsigned long cap)
{
    long r = rt_sys(SYS_READLINK, (long)path, (long)buf, (long)cap);
    if (r >= 0 && (unsigned long)r < cap) buf[r] = 0;
    return r;
}

static unsigned char *rt_dents;               /* getdents64's buffer, kept */

long rt_dir_names(const char *path, char *buf, unsigned long cap)
{
    int fd = (int)rt_sys(SYS_OPEN, (long)path, K_O_RDONLY | K_O_DIRECTORY, 0);
    unsigned char *d;
    unsigned long used = 0;
    if (fd < 0) return fd;
    if (!rt_dents) rt_dents = (unsigned char *)rt_alloc(16384);
    d = rt_dents;
    if (!d) { rt_close(fd); return -12; }
    for (;;) {
        long r = rt_sys(SYS_GETDENTS64, fd, (long)d, 16384), k = 0;
        if (r < 0) { rt_close(fd); return r; }
        if (r == 0) break;
        while (k < r) {
            unsigned int reclen = (unsigned int)d[k + 16] | ((unsigned int)d[k + 17] << 8);
            const char *nm = (const char *)(d + k + 19);
            unsigned long n;
            if (reclen == 0) break;
            k += reclen;
            if (!rt_strcmp(nm, ".") || !rt_strcmp(nm, "..")) continue;
            n = rt_strlen(nm) + 1;
            if (used + n > cap) { rt_close(fd); return -34; }
            rt_memcpy(buf + used, nm, n);
            used += n;
        }
    }
    rt_close(fd);
    return (long)used;
}
#else
int rt_mkdir(const char *path, int mode) { (void)path; (void)mode; return -1; }
int rt_chmod(const char *path, int mode) { (void)path; (void)mode; return -1; }
int rt_symlink(const char *target, const char *path) { (void)target; (void)path; return -1; }
int rt_link(const char *target, const char *path) { (void)target; (void)path; return -1; }
int rt_lstat(const char *path, struct rt_stat *st) { (void)path; (void)st; return -1; }
int rt_set_mtime(const char *path, long secs) { (void)path; (void)secs; return -1; }
long rt_readlink(const char *path, char *buf, unsigned long cap) { (void)path; (void)buf; (void)cap; return -1; }
long rt_dir_names(const char *path, char *buf, unsigned long cap) { (void)path; (void)buf; (void)cap; return -1; }
#endif

void rt_exit(int code)
{
#ifdef RT_ABI_LINUX
    rt_sys(SYS_EXIT_GROUP, code, 0, 0);
#else
    rt_sys(SYS_EXIT, code, 0, 0);
#endif
    for (;;) { }
}

/* ------------------------------------------------------------------ */
/* conveniences */
void rt_puts(int fd, const char *s) { rt_write(fd, s, rt_strlen(s)); }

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

int rt_read_all(const char *path, char **data, unsigned long *len)
{
    int fd = rt_open(path, RT_O_RDONLY);
    if (fd < 0) return fd;
    long sz = rt_file_size(path);
    unsigned long cap = sz > 0 ? (unsigned long)sz + 1 : 65536;
    unsigned long n = 0;
    char *buf = (char *)rt_alloc(cap + 1);
    if (!buf) { rt_close(fd); return -12; }
    for (;;) {
        if (n == cap) {                      /* it grew: double */
            char *nb = (char *)rt_alloc(cap * 2 + 1);
            if (!nb) { rt_close(fd); return -12; }
            rt_memcpy(nb, buf, n);
            buf = nb;
            cap = cap * 2;
        }
        long r = rt_read(fd, buf + n, cap - n);
        if (r < 0) { rt_close(fd); return (int)r; }
        if (r == 0) break;
        n += (unsigned long)r;
    }
    rt_close(fd);
    buf[n] = 0;
    *data = buf;
    *len = n;
    return 0;
}

int rt_write_all(const char *path, const void *buf, unsigned long len)
{
    int fd = rt_open(path, RT_O_WRITE);
    if (fd < 0) return fd;
    long w = rt_write(fd, buf, len);
    int c = rt_close(fd);
    if (w < 0) return (int)w;
    if ((unsigned long)w != len) return -28;            /* ENOSPC */
    return c < 0 ? c : 0;
}

/* ------------------------------------------------------------------ */
/* compiler/asld_host.c is the PC's). -1 for every failure. */
long aio_open(const char *path, int write)
{
    /* write == 2: an executable (ld's output) */
    int fd = rt_open_mode(path, write ? RT_O_WRITE : RT_O_RDONLY, write == 2 ? 0755 : 0644);
    return fd < 0 ? -1 : fd;
}
long aio_read(long fd, void *buf, long n)
{
    if (n <= 0) return 0;
    long r = rt_read((int)fd, buf, (unsigned long)n);
    return r < 0 ? -1 : r;
}
long aio_write(long fd, const void *buf, long n)
{
    if (n <= 0) return 0;
    long r = rt_write((int)fd, buf, (unsigned long)n);
    return r < 0 ? -1 : r;
}
long aio_close(long fd) { return rt_close((int)fd) < 0 ? -1 : 0; }
void aio_exit(int code) { rt_exit(code); }
void *aio_alloc(unsigned long n) { return rt_alloc(n); }

/* ------------------------------------------------------------------ */
/* the compiler's interface (cc.h): diagnostics and progress go to stderr */
uint32_t syscall_print(const char *s)
{
    rt_puts(2, s);
    return 0;
}

uint32_t syscall_read_file(const char *path, char *buf, uint32_t *len)
{
    int fd = rt_open(path, RT_O_RDONLY);
    if (fd < 0) return 1;
    long r = rt_read(fd, buf, *len);
    rt_close(fd);
    if (r < 0) return 1;
    *len = (uint32_t)r;
    return 0;
}

#ifdef RT_ABI_LINUX
/* getdents64: struct linux_dirent64 { u64 ino; s64 off; u16 reclen; u8 type; char name[]; } */
int syscall_list_dir(const char *dir, char names[][64], int max)
{
    int fd = (int)rt_res(rt_sys(SYS_OPEN, (long)dir, K_O_RDONLY | K_O_DIRECTORY, 0));
    if (fd < 0) return -1;
    unsigned char *buf = (unsigned char *)rt_alloc(8192);
    int n = 0;
    while (buf && n < max) {
        long r = rt_res(rt_sys(SYS_GETDENTS64, fd, (long)buf, 8192));
        if (r <= 0) break;
        long k = 0;
        while (k < r && n < max) {
            unsigned int reclen = (unsigned int)buf[k + 16] | ((unsigned int)buf[k + 17] << 8);
            const char *nm = (const char *)(buf + k + 19);
            if (reclen == 0) break;
            k += reclen;
            if (!rt_strcmp(nm, ".") || !rt_strcmp(nm, "..")) continue;
            int i;
            for (i = 0; i < 63 && nm[i]; i++) names[n][i] = nm[i];
            names[n][i] = 0;
            n++;
        }
    }
    rt_close(fd);
    return n;
}
#else
/* proc.h struct proc_dirent32 */
struct rt_dirent32 { uint32_t ino, type; char name[256]; };

int syscall_list_dir(const char *dir, char names[][64], int max)
{
    int fd = (int)rt_res(rt_sys(SYS_OPEN, (long)dir, K_O_RDONLY | K_O_DIRECTORY, 0));
    if (fd < 0) return -1;
    struct rt_dirent32 *e = (struct rt_dirent32 *)rt_alloc(sizeof(struct rt_dirent32));
    int n = 0;
    while (e && n < max) {
        long r = rt_res(rt_sys(SYS_READDIR, fd, (long)e, 0));
        if (r != 1) break;
        if (!rt_strcmp(e->name, ".") || !rt_strcmp(e->name, "..")) continue;
        int i;
        for (i = 0; i < 63 && e->name[i]; i++) names[n][i] = e->name[i];
        names[n][i] = 0;
        n++;
    }
    rt_close(fd);
    return n;
}

#endif

void syscall_exit(int code) { rt_exit(code); }

/* ------------------------------------------------------------------ */
/* fork, execve, wait4 (rusage, the fourth argument, is r10: zeroed in the asm). */
#ifdef RT_ABI_LINUX
#define SYS_GETPID   39
#define SYS_FORK     57
#define SYS_EXECVE   59
#define SYS_WAIT4    61

static long rt_sys_r10z(long nr, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("xorl %%r10d, %%r10d\n\tsyscall"
                      : "=a"(ret)
                      : "0"(nr), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r10", "r11", "memory", "cc");
    return ret;
}

int rt_getpid(void) { return (int)rt_sys(SYS_GETPID, 0, 0, 0); }

int rt_run(char *const *argv)
{
    long pid = rt_sys(SYS_FORK, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (pid == 0) {
        rt_sys(SYS_EXECVE, (long)argv[0], (long)argv, (long)rt_envp);
        rt_puts(2, "cannot run ");
        rt_puts(2, argv[0]);
        rt_puts(2, "\n");
        rt_sys(SYS_EXIT_GROUP, 127, 0, 0);
    }
    int st = 0;
    long r;
    do r = rt_sys_r10z(SYS_WAIT4, pid, (long)&st, 0); while (r == -4);
    if (r < 0) return (int)r;
    if ((st & 0x7f) == 0) return (st >> 8) & 0xff;
    return 128 + (st & 0x7f);
}
#else
int rt_getpid(void) { return 1; }
int rt_run(char *const *argv) { (void)argv; return -38; }
#endif

/* ------------------------------------------------------------------ */
/* the start.  loader.c's entry block (proc.h), 32-bit words at the entry
 * stack: "ARGS", the joined arguments, "ARGV", argc, argv, envp. */
#define ARGS_MAGIC 0x53475241u
#define ARGV_MAGIC 0x56475241u

/* "@file" arguments: the file's whitespace-separated words instead */
static int rt_is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

static char **rt_expand(int *pargc, char **argv)
{
    int argc = *pargc, i, n = 0, cap = argc + 1;
    char **out = (char **)rt_alloc((unsigned long)cap * sizeof(char *));
    if (!out) return argv;
    for (i = 0; i < argc; i++) {
        char *data = 0;
        unsigned long len = 0;
        if (i > 0 && argv[i][0] == '@' && argv[i][1] && rt_read_all(argv[i] + 1, &data, &len) == 0) {
            unsigned long k = 0;
            while (k < len) {
                while (k < len && rt_is_space(data[k])) k++;
                if (k >= len) break;
                char *w = data + k;
                while (k < len && !rt_is_space(data[k])) k++;
                data[k] = 0;
                k++;
                if (n + 1 >= cap) {
                    char **nb = (char **)rt_alloc((unsigned long)cap * 2 * sizeof(char *));
                    if (!nb) break;
                    rt_memcpy(nb, out, (unsigned long)n * sizeof(char *));
                    out = nb;
                    cap = cap * 2;
                }
                out[n++] = w;
            }
            continue;
        }
        if (n + 1 >= cap) {
            char **nb = (char **)rt_alloc((unsigned long)cap * 2 * sizeof(char *));
            if (!nb) break;
            rt_memcpy(nb, out, (unsigned long)n * sizeof(char *));
            out = nb;
            cap = cap * 2;
        }
        out[n++] = argv[i];
    }
    out[n] = 0;
    *pargc = n;
    return out;
}

#ifdef RT_ABI_LINUX
/* The Linux process start (System V AMD64): at _start, rsp points at argc,
 * then argv[], NULL, envp[], NULL, auxv.  _start is a few bytes of code
 * (written out, so no assembler and no inline asm outside a function is
 * needed; the same trick as the flat stub below):
 *   31 ED                 xor ebp, ebp          the outermost frame
 *   48 89 E7              mov rdi, rsp          _start_c's argument: &argc
 *   48 83 E4 F0           and rsp, -16          the ABI's alignment at a call
 *   FF 15 01 00 00 00     call [rip + 1]        _start_c, through .entry
 *   F4                    hlt (never reached)
 * The kernel's loader zero-fills .bss. */
void _start_c(long *sp);
struct rt_stub { unsigned char code[16]; void (*entry)(long *); };
__attribute__((section(".text._start"), used))
const struct rt_stub _start = {
    { 0x31, 0xED, 0x48, 0x89, 0xE7, 0x48, 0x83, 0xE4,
      0xF0, 0xFF, 0x15, 0x01, 0x00, 0x00, 0x00, 0xF4 },
    _start_c
};

__attribute__((used))
void _start_c(long *sp)
{
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc >= 0) rt_envp = argv + argc + 1;
    if (argc < 1 || !argv[0]) {
        argv = (char **)rt_alloc(2 * sizeof(char *));
        if (argv) { argv[0] = "a.out"; argv[1] = 0; argc = 1; }
    }
    argv = rt_expand(&argc, argv);
    rt_exit(main(argc, argv));
}
#else
extern char __bss_start[], __bss_end[];

/* The i386 entry stub, at the program's first byte (0x01000000):
 *   6A 2B                 push 0x2B             the 64-bit ring-3 code segment
 *   68 08 00 00 01        push 0x01000008       the 64-bit code just below
 *   CB                    retf                  -> 64-bit mode
 *   89 E4                 mov esp, esp          RSP's upper half: zero
 *   FF 14 25 18 00 00 01  call [0x01000018]     _start64, through .entry
 *   F4 ...                hlt (never reached)
 * and at 0x01000018 the address of _start64 (a relocation, so _start64 may
 * sit anywhere).  The name _start makes it the ELF entry symbol as well. */
void _start64(void);
struct rt_stub { unsigned char code[24]; void (*entry)(void); };
__attribute__((section(".text._start"), used))
const struct rt_stub _start = {
    { 0x6A, 0x2B, 0x68, 0x08, 0x00, 0x00, 0x01, 0xCB,
      0x89, 0xE4, 0xFF, 0x14, 0x25, 0x18, 0x00, 0x00,
      0x01, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4 },
    _start64
};

/* Entered by the stub's call: [rbp + 8] is that return address and the
 * entry block starts at [rbp + 16]. */
__attribute__((used))
void _start64(void)
{
    const uint32_t *entry = (const uint32_t *)__builtin_frame_address(0) + 4;
    char *p;
    for (p = __bss_start; p < __bss_end; p++) *p = 0;
    int argc = 0;
    char **argv = 0;
    if (entry[0] == ARGS_MAGIC && entry[2] == ARGV_MAGIC) {
        const uint32_t *a32 = (const uint32_t *)(unsigned long)entry[4];
        argc = (int)entry[3];
        argv = (char **)rt_alloc((unsigned long)(argc + 1) * sizeof(char *));
        if (argv) {
            int i;
            for (i = 0; i < argc; i++) argv[i] = (char *)(unsigned long)a32[i];
            argv[argc] = 0;
        } else {
            argc = 0;
        }
    }
    if (!argv) {
        argv = (char **)rt_alloc(2 * sizeof(char *));
        if (argv) { argv[0] = "a.out"; argv[1] = 0; argc = 1; }
    }
    argv = rt_expand(&argc, argv);
    rt_exit(main(argc, argv));
}

#endif /* RT_ABI_LINUX */

#else /* ------------------------------------------------ i386 (Stage 0) */

/* ------------------------------------------------------------------ */
/* syscall wrappers.  "=a"(ret) reads the return value; "0"(nr) ties the call
 * number into the same eax register; "b"/"c"/"d" load the argument registers.
 * The kernel's stub preserves every register across int 0x80 except eax, so
 * only memory + flags need to be declared clobbered. */

uint32_t syscall_print(const char *s)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)0), "b"((uint32_t)(uintptr_t)s)
                      : "memory", "cc");
    return ret;
}

uint32_t syscall_read_file(const char *path, char *buf, uint32_t *len)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)1),
                        "b"((uint32_t)(uintptr_t)path),
                        "c"((uint32_t)(uintptr_t)buf),
                        "d"((uint32_t)(uintptr_t)len)
                      : "memory", "cc");
    return ret;
}

int syscall_list_dir(const char *dir, char names[][64], int max)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)2),
                        "b"((uint32_t)(uintptr_t)dir),
                        "c"((uint32_t)(uintptr_t)names),
                        "d"((uint32_t)(uint32_t)max)
                      : "memory", "cc");
    return (int)ret;
}

void *syscall_alloc(uint32_t size)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)3), "b"(size)
                      : "memory", "cc");
    return (void *)(uintptr_t)ret;
}

void syscall_free(void *p)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)4), "b"((uint32_t)(uintptr_t)p)
                      : "memory", "cc");
    (void)ret;
}

void syscall_exit(int code)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)5), "b"((uint32_t)(uint32_t)code)
                      : "memory", "cc");
    (void)ret;
    for (;;) { }   /* exit never returns; spin so a bad unwind is obvious */
}

/* write_file(path, buf, len): create or replace a file (the kernel's
 * fat32_writefile, RAM-backed for now).  0 on success, -1 on failure -- also
 * on a kernel without syscall 6, which answers 0xFFFFFFFF. */
int syscall_write_file(const char *path, const void *buf, uint32_t len)
{
    uint32_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "0"((uint32_t)6),
                        "b"((uint32_t)(uintptr_t)path),
                        "c"((uint32_t)(uintptr_t)buf),
                        "d"(len)
                      : "memory", "cc");
    return (int)ret;
}

/* ------------------------------------------------------------------ */
/* Contract A: program arguments.  At ring-3 entry the kernel may leave two
 * words at [esp]: the magic ARGS_MAGIC ("ARGS") and a pointer to the
 * NUL-terminated command line (the arguments only, at most 255 bytes).  No
 * magic means an empty command line. */
#define ARGS_MAGIC 0x53475241u

const char *cc_cmdline = "";

/* the command line from the two entry-stack words at entry[0], entry[1] */
const char *cc_args_from_entry(const uint32_t *entry)
{
    if (entry[0] != ARGS_MAGIC || entry[1] == 0) return "";
    return (const char *)(uintptr_t)entry[1];
}

/* _start -- the flat-binary entry point.  The loader (kernel/loader.c) enters
 * here with esp already pointing at a fresh ring-3 stack, so there is nothing
 * to set up: zero .bss, read the command line, call main, then exit with its
 * return code.
 *
 * The flat binary carries no .bss bytes (ld emits only the PROGBITS sections),
 * and neither fat32_readfile nor loader_run zeroes the region, so the
 * zero-initialized globals (the codegen buffers, symbol tables, the heap
 * cursor) would hold whatever garbage was in that RAM.  __bss_start/__bss_end
 * come from compiler/linker.ld and bracket the section; we clear it here before
 * main runs.  The section attribute + used keep _start at the front of .text
 * (the entry point) even though nothing references it by name.
 *
 * Nothing calls _start, so after its prologue (push ebp; mov ebp, esp -- the
 * build keeps frame pointers) the entry [esp] sits at ebp+4 and [esp+4] at
 * ebp+8: frame word 1 and 2. */
extern int main(void);
extern char __bss_start[], __bss_end[];

__attribute__((section(".text._start"), used))
void _start(void)
{
    const uint32_t *frame = (const uint32_t *)__builtin_frame_address(0);
    for (char *p = __bss_start; p < __bss_end; p++) *p = 0;
    cc_cmdline = cc_args_from_entry(frame + 1);
    int code = main();
    syscall_exit(code);
}

/* cc_run_image -- run a flat image the compiler just built, in place, on this
 * stack.  Its exit (int 0x80 nr 5) unwinds straight back to the ring-0 caller
 * that started the compiler, so this returns only if the image returns. */
int cc_run_image(uint8_t *img, uint32_t size)
{
    (void)size;
    ((void (*)(void))img)();
    return 0;
}

/* ------------------------------------------------------------------ */
/* heap over syscall_alloc (kalloc).  A bump allocator: hand out contiguous
 * chunks and never reclaim (kalloc's kfree is a no-op).  When the current
 * chunk is exhausted, grab another from the kernel.  A request bigger than a
 * chunk gets a dedicated allocation of its own (rounded) size, and the
 * current chunk stays in use for the requests after it.
 * (test/stage1_tool.sh unit-tests this section on the host: keep it last.) */
#define HEAP_CHUNK (256u * 1024u)

static uintptr_t heap_ptr;
static uintptr_t heap_end;

void heap_init(void)
{
    uintptr_t chunk = (uintptr_t)syscall_alloc(HEAP_CHUNK);
    heap_ptr = chunk;
    heap_end = chunk ? chunk + HEAP_CHUNK : 0;
}

void *heap_alloc(uint32_t size)
{
    if (!heap_end) heap_init();          /* lazy init on first use */
    if (size > 0xFFFFFF00u) return (void *)0;
    size = (size + 3u) & ~3u;            /* keep 4-byte alignment */
    if (size > HEAP_CHUNK)               /* oversized: a chunk of its own */
        return syscall_alloc(size);
    if (!heap_end || size > heap_end - heap_ptr) {
        uintptr_t chunk = (uintptr_t)syscall_alloc(HEAP_CHUNK);
        if (!chunk) return (void *)0;    /* out of memory */
        heap_ptr = chunk;
        heap_end = chunk + HEAP_CHUNK;
    }
    void *p = (void *)heap_ptr;
    heap_ptr += size;
    return p;
}

void heap_free(void *p)
{
    (void)p;   /* no-op: kalloc never reclaims */
}

#endif /* __x86_64__ */
