/* klib.h -- contract: the kernel's small C library.
 *
 * Provider: kernel/klib.c, kernel/heap.c.
 * Users:    every package.
 *
 * Rules that come with it
 *  - These are the ONLY definitions of memcpy/memmove/memset/memcmp and the
 *    str* functions in the kernel.  gcc emits calls to the four mem*
 *    functions by itself (struct copies, -O2 loops), so code built with
 *    optimisation needs them.  Before integration a package that needs any of
 *    them defines them in its own kernel/stub_<id>.c with
 *    __attribute__((weak)); the integrator deletes the stub files.
 *  - No floating point anywhere in the kernel (KCFLAGS has
 *    -mgeneral-regs-only): use fixed point.  libgcc is not linked: no
 *    __int128 division, no float helpers.
 *  - Errors: kernel APIs return 0 (or a byte/item count) on success and a
 *    NEGATIVE errno on failure (-ENOENT, -ENOMEM ...).  The numbers are
 *    Linux's, so `kstrerror` and the shell's messages match Linux wording.
 *  - Memory: kalloc() in mem.h is the ring-3 program arena that loader_run
 *    resets after every program; kernel code must NOT keep kalloc memory.
 *    Use kmalloc (any CPU, freed with kmfree) or dma_alloc (below 4 GiB).
 *    mem.h's kfree() stays the low-arena no-op behind syscall 4: never pass
 *    it kmalloc memory (the heap's free is kmfree, on purpose a different
 *    name). */
#ifndef KLIB_H
#define KLIB_H
#include <stdint.h>
#include <stddef.h>

#ifndef KLIB_SSIZE_T
#define KLIB_SSIZE_T
typedef long ssize_t;
#endif

/* ---------------------------------------------------------------- errno */
#define EPERM            1
#define ENOENT           2
#define ESRCH            3
#define EINTR            4
#define EIO              5
#define ENXIO            6
#define E2BIG            7
#define ENOEXEC          8
#define EBADF            9
#define ECHILD          10
#define EAGAIN          11
#define EWOULDBLOCK     EAGAIN
#define ENOMEM          12
#define EACCES          13
#define EFAULT          14
#define EBUSY           16
#define EEXIST          17
#define EXDEV           18
#define ENODEV          19
#define ENOTDIR         20
#define EISDIR          21
#define EINVAL          22
#define ENFILE          23
#define EMFILE          24
#define ENOTTY          25
#define EFBIG           27
#define ENOSPC          28
#define ESPIPE          29
#define EROFS           30
#define EMLINK          31
#define EPIPE           32
#define ERANGE          34
#define ENAMETOOLONG    36
#define ENOSYS          38
#define ENOTEMPTY       39
#define ELOOP           40
#define ENODATA         61
#define ETIME           62
#define EPROTO          71
#define EBADMSG         74
#define EOVERFLOW       75
#define EILSEQ          84
#define ENOTSOCK        88
#define EMSGSIZE        90
#define EPROTONOSUPPORT 93
#define EOPNOTSUPP      95
#define EAFNOSUPPORT    97
#define EADDRINUSE      98
#define EADDRNOTAVAIL   99
#define ENETDOWN       100
#define ENETUNREACH    101
#define ECONNABORTED   103
#define ECONNRESET     104
#define ENOBUFS        105
#define EISCONN        106
#define ENOTCONN       107
#define ETIMEDOUT      110
#define ECONNREFUSED   111
#define EHOSTUNREACH   113
#define EALREADY       114
#define EINPROGRESS    115
#define ECANCELED      125

/* "No such file or directory" for ENOENT or -ENOENT; "Unknown error N"
 * for numbers it does not know.  Never 0. */
const char *kstrerror(int err);

/* ------------------------------------------------------- memory, strings */
void  *memcpy(void *dst, const void *src, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
void  *memset(void *dst, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
void  *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t max);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
int    strcasecmp(const char *a, const char *b);            /* ASCII only */
int    strncasecmp(const char *a, const char *b, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *hay, const char *needle);
size_t strlcpy(char *dst, const char *src, size_t cap);     /* BSD: always NUL-terminates when cap > 0; returns strlen(src) */
size_t strlcat(char *dst, const char *src, size_t cap);
char  *kstrdup(const char *s);                              /* kmalloc'd copy, 0 on ENOMEM */
char  *kstrndup(const char *s, size_t n);
long               kstrtol(const char *s, char **end, int base);   /* base 0 = auto (0x, 0) */
unsigned long      kstrtoul(const char *s, char **end, int base);
long long          kstrtoll(const char *s, char **end, int base);
unsigned long long kstrtoull(const char *s, char **end, int base);

/* ASCII classification (header-only: no link symbols) */
static inline int k_isdigit(int c)  { return c >= '0' && c <= '9'; }
static inline int k_isxdigit(int c) { return k_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline int k_isupper(int c)  { return c >= 'A' && c <= 'Z'; }
static inline int k_islower(int c)  { return c >= 'a' && c <= 'z'; }
static inline int k_isalpha(int c)  { return k_isupper(c) || k_islower(c); }
static inline int k_isalnum(int c)  { return k_isalpha(c) || k_isdigit(c); }
static inline int k_isspace(int c)  { return c == ' ' || (c >= '\t' && c <= '\r'); }
static inline int k_isprint(int c)  { return c >= 0x20 && c < 0x7F; }
static inline int k_toupper(int c)  { return k_islower(c) ? c - 32 : c; }
static inline int k_tolower(int c)  { return k_isupper(c) ? c + 32 : c; }

/* UTF-8 (everything that crosses a package boundary is UTF-8).
 * utf8_decode: decodes one code point from s (at most n bytes) into *cp and
 * returns the bytes used (1-4); a malformed sequence gives *cp = 0xFFFD and
 * returns 1.  utf8_encode: writes 1-4 bytes, returns the count. */
int utf8_decode(const char *s, size_t n, uint32_t *cp);
int utf8_encode(uint32_t cp, char out[4]);

/* ------------------------------------------------------------ formatting
 * printf subset: %d %i %u %x %X %o %c %s %p %%, flags - 0 + space #, width
 * and precision (also as *), length hh h l ll z.  No floating point.
 * Returns the length the full output would have (like C99 snprintf); the
 * buffer always ends in NUL when cap > 0. */
int ksnprintf(char *buf, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int kvsnprintf(char *buf, size_t cap, const char *fmt, __builtin_va_list ap);

/* Sorting (stable merge sort; allocates n * size bytes with kmalloc, falls
 * back to an insertion sort when that fails). */
void kqsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));

/* ------------------------------------------------------------------ heap
 * kmalloc: 16-byte aligned, from RAM that kalloc_release never touches
 * (kalloc_big chunks), safe on any CPU (one spinlock).  0 on failure.
 * Not visible to ring 3 unless the address happens to be below 4 GiB:
 * never hand kmalloc memory to a ring-3 program.  In DEBUG builds the heap
 * poisons freed blocks and checks guard words; heap_check() walks it. */
void  *kmalloc(size_t n);
void  *kzalloc(size_t n);
void  *kcalloc(size_t n, size_t size);
void  *krealloc(void *p, size_t n);     /* krealloc(0, n) = kmalloc(n) */
void   kmfree(void *p);                 /* kmfree(0) is a no-op */

struct heap_stats {
    uint64_t total_bytes;               /* reserved from the arenas */
    uint64_t used_bytes;                /* handed out, headers included */
    uint64_t peak_bytes;
    uint32_t allocs, frees;             /* counts since boot */
};
void heap_stats(struct heap_stats *out);
int  heap_check(void);                  /* 0, or -EFAULT after logging the first corrupt block */

/* DMA memory: physically contiguous (identity-mapped: virtual == physical),
 * below 4 GiB, zeroed, write-back cached (x86 DMA is cache-coherent).  From
 * a pool reserved at boot before any ring-3 program ran.  align is a power
 * of two up to 4096.  0 when the pool is exhausted. */
void *dma_alloc(size_t size, size_t align);
/* the DMA pools' bytes in use and in all (leak checks: modlist -m) */
void dma_stats(uint64_t *used, uint64_t *total);
void  dma_free(void *p, size_t size);

/* ------------------------------------------------- spinlocks (header-only)
 * For state that an application processor touches too.  Everything that
 * only CPU 0 touches (the main loop and its cooperative tasks) needs no lock. */
typedef struct { volatile uint32_t locked; } kspinlock;
#define KSPINLOCK_INIT { 0 }
static inline void kspin_lock(kspinlock *l)
{
    while (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE))
        while (l->locked)
            __asm__ volatile ("pause");
}
static inline int kspin_trylock(kspinlock *l)
{
    return !__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE);
}
static inline void kspin_unlock(kspinlock *l)
{
    __atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
}
/* interrupts off / back as they were */
static inline uint64_t kirq_save(void)
{
    uint64_t f;
    __asm__ volatile ("pushfq\n\tpopq %0\n\tcli" : "=r"(f) :: "memory");
    return f;
}
static inline void kirq_restore(uint64_t f)
{
    if (f & 0x200)
        __asm__ volatile ("sti" ::: "memory");
}

/* --------------------------------------- byte order helpers (header-only) */
static inline uint16_t get_be16(const void *p) { const uint8_t *b = (const uint8_t *)p; return (uint16_t)(b[0] << 8 | b[1]); }
static inline uint32_t get_be32(const void *p) { const uint8_t *b = (const uint8_t *)p; return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }
static inline uint64_t get_be64(const void *p) { return (uint64_t)get_be32(p) << 32 | get_be32((const uint8_t *)p + 4); }
static inline uint16_t get_le16(const void *p) { const uint8_t *b = (const uint8_t *)p; return (uint16_t)(b[0] | b[1] << 8); }
static inline uint32_t get_le32(const void *p) { const uint8_t *b = (const uint8_t *)p; return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static inline uint64_t get_le64(const void *p) { return get_le32(p) | (uint64_t)get_le32((const uint8_t *)p + 4) << 32; }
static inline void put_be16(void *p, uint16_t v) { uint8_t *b = (uint8_t *)p; b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v; }
static inline void put_be32(void *p, uint32_t v) { uint8_t *b = (uint8_t *)p; b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v; }
static inline void put_be64(void *p, uint64_t v) { put_be32(p, (uint32_t)(v >> 32)); put_be32((uint8_t *)p + 4, (uint32_t)v); }
static inline void put_le16(void *p, uint16_t v) { uint8_t *b = (uint8_t *)p; b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static inline void put_le32(void *p, uint32_t v) { uint8_t *b = (uint8_t *)p; b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24); }
static inline void put_le64(void *p, uint64_t v) { put_le32(p, (uint32_t)v); put_le32((uint8_t *)p + 4, (uint32_t)(v >> 32)); }
static inline uint16_t k_htons(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t k_htonl(uint32_t v) { return __builtin_bswap32(v); }
static inline uint16_t k_ntohs(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t k_ntohl(uint32_t v) { return __builtin_bswap32(v); }

/* ------------------------------------------------------------ small macros */
#define KARRAY_SIZE(a)   (sizeof(a) / sizeof((a)[0]))
#define KMIN(a, b)       ((a) < (b) ? (a) : (b))
#define KMAX(a, b)       ((a) > (b) ? (a) : (b))
#define KCLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define KALIGN_UP(v, a)  (((v) + ((a) - 1)) & ~((__typeof__(v))(a) - 1))
#define KCONTAINER_OF(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))

#endif /* KLIB_H */
