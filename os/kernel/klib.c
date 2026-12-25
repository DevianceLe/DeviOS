/* klib.c -- the kernel's small C library (klib.h): mem* and str*, number
 * parsing, UTF-8, a printf subset, a stable sort and errno strings.
 *
 * Provider:  Freestanding: no libc, no floating point, no libgcc.
 * Built with -fno-tree-loop-distribute-patterns (R3_CFLAGS), so gcc never
 * turns the loops below into calls to themselves. */
#include "klib.h"

/* ------------------------------------------------------------- memory */
void *memcpy(void *dst, const void *src, size_t n)
{
    void *d = dst;
    __asm__ volatile ("rep movsb" : "+D"(d), "+S"(src), "+c"(n) :: "memory");
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d == s || n == 0)
        return dst;
    if (d < s || d >= s + n) {
        __asm__ volatile ("rep movsb" : "+D"(d), "+S"(s), "+c"(n) :: "memory");
    } else {
        /* overlapping, destination above: copy backwards */
        d += n - 1;
        s += n - 1;
        __asm__ volatile ("std\n\trep movsb\n\tcld" : "+D"(d), "+S"(s), "+c"(n) :: "memory");
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    void *d = dst;
    __asm__ volatile ("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    return 0;
}

void *memchr(const void *s, int c, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n; i++)
        if (p[i] == (unsigned char)c)
            return (void *)(p + i);
    return 0;
}

/* ------------------------------------------------------------ strings */
size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

size_t strnlen(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
        if (!*a) return 0;
    }
    return 0;
}

int strcasecmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = k_tolower((unsigned char)*a), y = k_tolower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        int x = k_tolower((unsigned char)*a), y = k_tolower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
    return 0;
}

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return 0;
    }
}

char *strrchr(const char *s, int c)
{
    const char *r = 0;
    for (;; s++) {
        if (*s == (char)c) r = s;
        if (!*s) return (char *)r;
    }
}

char *strstr(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n) return (char *)hay;
    for (; *hay; hay++)
        if (*hay == *needle && !strncmp(hay, needle, n))
            return (char *)hay;
    return 0;
}

size_t strlcpy(char *dst, const char *src, size_t cap)
{
    size_t n = strlen(src);
    if (cap) {
        size_t c = n < cap - 1 ? n : cap - 1;
        memcpy(dst, src, c);
        dst[c] = 0;
    }
    return n;
}

size_t strlcat(char *dst, const char *src, size_t cap)
{
    size_t d = strnlen(dst, cap);
    if (d == cap) return cap + strlen(src);
    return d + strlcpy(dst + d, src, cap - d);
}

char *kstrdup(const char *s)
{
    size_t n = strlen(s);
    char *p = (char *)kmalloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

char *kstrndup(const char *s, size_t n)
{
    n = strnlen(s, n);
    char *p = (char *)kmalloc(n + 1);
    if (p) { memcpy(p, s, n); p[n] = 0; }
    return p;
}

/* ------------------------------------------------------- number parsing
 * One engine: magnitude as unsigned long long with an overflow flag, the
 * callers clamp the way C's strto* do. */
static unsigned long long parse_ull(const char *s, char **end, int base, int *neg, int *ovf)
{
    const char *p = s;
    unsigned long long v = 0;
    int any = 0;
    *neg = 0;
    *ovf = 0;
    while (k_isspace((unsigned char)*p)) p++;
    if (*p == '+' || *p == '-') { *neg = *p == '-'; p++; }
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && k_isxdigit((unsigned char)p[2])) {
        p += 2;
        base = 16;
    } else if (base == 0) {
        base = p[0] == '0' ? 8 : 10;
    }
    if (base < 2 || base > 36) {
        if (end) *end = (char *)s;
        return 0;
    }
    for (;; p++) {
        int c = (unsigned char)*p, d;
        if (k_isdigit(c)) d = c - '0';
        else if (k_isalpha(c)) d = k_tolower(c) - 'a' + 10;
        else break;
        if (d >= base) break;
        any = 1;
        if (v > (~0ULL - (unsigned)d) / (unsigned)base) *ovf = 1;
        else v = v * (unsigned)base + (unsigned)d;
    }
    if (end) *end = (char *)(any ? p : s);
    return v;
}

unsigned long long kstrtoull(const char *s, char **end, int base)
{
    int neg, ovf;
    unsigned long long v = parse_ull(s, end, base, &neg, &ovf);
    if (ovf) return ~0ULL;
    return neg ? (unsigned long long)(-(long long)v) : v;
}

long long kstrtoll(const char *s, char **end, int base)
{
    int neg, ovf;
    unsigned long long v = parse_ull(s, end, base, &neg, &ovf);
    const unsigned long long lim = (unsigned long long)0x7FFFFFFFFFFFFFFFLL;
    if (neg) {
        if (ovf || v > lim + 1) return (long long)(-0x7FFFFFFFFFFFFFFFLL - 1);
        return v == lim + 1 ? (long long)(-0x7FFFFFFFFFFFFFFFLL - 1) : -(long long)v;
    }
    if (ovf || v > lim) return 0x7FFFFFFFFFFFFFFFLL;
    return (long long)v;
}

long kstrtol(const char *s, char **end, int base) { return (long)kstrtoll(s, end, base); }
unsigned long kstrtoul(const char *s, char **end, int base) { return (unsigned long)kstrtoull(s, end, base); }

/* --------------------------------------------------------------- UTF-8 */
int utf8_decode(const char *s, size_t n, uint32_t *cp)
{
    const unsigned char *u = (const unsigned char *)s;
    if (!n) { *cp = 0xFFFD; return 1; }
    uint32_t c = u[0];
    int len;
    uint32_t min;
    if (c < 0x80) { *cp = c; return 1; }
    else if ((c & 0xE0) == 0xC0) { len = 2; c &= 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { len = 3; c &= 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { len = 4; c &= 0x07; min = 0x10000; }
    else { *cp = 0xFFFD; return 1; }
    if ((size_t)len > n) { *cp = 0xFFFD; return 1; }
    for (int i = 1; i < len; i++) {
        if ((u[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        c = c << 6 | (u[i] & 0x3F);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) { *cp = 0xFFFD; return 1; }
    *cp = c;
    return len;
}

int utf8_encode(uint32_t cp, char out[4])
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | cp >> 6); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | cp >> 12); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | cp >> 18); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ---------------------------------------------------------- formatting */
struct fmt_out {
    char  *buf;
    size_t cap;
    size_t len;          /* what the full output would be */
};

static void out_c(struct fmt_out *o, char c)
{
    if (o->len + 1 < o->cap) o->buf[o->len] = c;
    o->len++;
}

static void out_pad(struct fmt_out *o, char c, int n)
{
    while (n-- > 0) out_c(o, c);
}

#define F_LEFT  1
#define F_ZERO  2
#define F_PLUS  4
#define F_SPACE 8
#define F_ALT   16

static void out_num(struct fmt_out *o, unsigned long long v, int neg, int base, int upper,
                    int flags, int width, int prec)
{
    char tmp[24];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (prec == 0 && v == 0) {
        /* "%.0d" of 0 prints no digits (C99) */
    } else {
        do { tmp[n++] = digits[v % (unsigned)base]; v /= (unsigned)base; } while (v);
    }
    int zeros = prec > n ? prec - n : 0;
    if (base == 8 && (flags & F_ALT) && zeros == 0 && (n == 0 || tmp[n - 1] != '0')) zeros = 1;
    const char *pre = "";
    if (neg) pre = "-";
    else if (flags & F_PLUS) pre = "+";
    else if (flags & F_SPACE) pre = " ";
    if (base == 16 && (flags & F_ALT) && n && !(n == 1 && tmp[0] == '0')) pre = upper ? "0X" : "0x";
    int plen = (int)strlen(pre);
    int total = plen + zeros + n;
    if ((flags & F_ZERO) && !(flags & F_LEFT) && prec < 0 && width > total) {
        zeros += width - total;
        total = width;
    }
    if (!(flags & F_LEFT)) out_pad(o, ' ', width - total);
    for (int i = 0; i < plen; i++) out_c(o, pre[i]);
    out_pad(o, '0', zeros);
    while (n) out_c(o, tmp[--n]);
    if (flags & F_LEFT) out_pad(o, ' ', width - total);
}

int kvsnprintf(char *buf, size_t cap, const char *fmt, __builtin_va_list ap)
{
    struct fmt_out o = { buf, cap, 0 };
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { out_c(&o, *p); continue; }
        const char *start = p++;
        int flags = 0, width = -1, prec = -1, lng = 0;
        for (;; p++) {
            if (*p == '-') flags |= F_LEFT;
            else if (*p == '0') flags |= F_ZERO;
            else if (*p == '+') flags |= F_PLUS;
            else if (*p == ' ') flags |= F_SPACE;
            else if (*p == '#') flags |= F_ALT;
            else break;
        }
        if (*p == '*') {
            width = __builtin_va_arg(ap, int);
            if (width < 0) { flags |= F_LEFT; width = -width; }
            p++;
        } else {
            while (k_isdigit((unsigned char)*p)) { width = (width < 0 ? 0 : width) * 10 + (*p - '0'); p++; }
        }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') { prec = __builtin_va_arg(ap, int); if (prec < 0) prec = -1; p++; }
            else while (k_isdigit((unsigned char)*p)) { prec = prec * 10 + (*p - '0'); p++; }
        }
        /* length: hh=-2 h=-1 l=1 ll=2 z/j/t=3 */
        if (*p == 'h') { lng = -1; p++; if (*p == 'h') { lng = -2; p++; } }
        else if (*p == 'l') { lng = 1; p++; if (*p == 'l') { lng = 2; p++; } }
        else if (*p == 'z' || *p == 'j' || *p == 't') { lng = 3; p++; }
        if (width < 0) width = 0;
        switch (*p) {
        case 'd': case 'i': {
            long long v;
            if (lng >= 2 || lng == 3) v = __builtin_va_arg(ap, long long);
            else if (lng == 1) v = __builtin_va_arg(ap, long);
            else v = __builtin_va_arg(ap, int);
            if (lng == -1) v = (short)v;
            else if (lng == -2) v = (signed char)v;
            unsigned long long m = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
            out_num(&o, m, v < 0, 10, 0, flags, width, prec);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v;
            if (lng >= 2) v = __builtin_va_arg(ap, unsigned long long);
            else if (lng == 1) v = __builtin_va_arg(ap, unsigned long);
            else v = __builtin_va_arg(ap, unsigned int);
            if (lng == -1) v = (unsigned short)v;
            else if (lng == -2) v = (unsigned char)v;
            int base = *p == 'u' ? 10 : *p == 'o' ? 8 : 16;
            out_num(&o, v, 0, base, *p == 'X', flags & ~(F_PLUS | F_SPACE), width, prec);
            break;
        }
        case 'p': {
            void *v = __builtin_va_arg(ap, void *);
            if (!v) {
                const char *s = "(nil)";
                if (!(flags & F_LEFT)) out_pad(&o, ' ', width - 5);
                while (*s) out_c(&o, *s++);
                if (flags & F_LEFT) out_pad(&o, ' ', width - 5);
            } else {
                out_num(&o, (unsigned long long)(uintptr_t)v, 0, 16, 0, flags | F_ALT, width, prec);
            }
            break;
        }
        case 'c': {
            char c = (char)__builtin_va_arg(ap, int);
            if (!(flags & F_LEFT)) out_pad(&o, ' ', width - 1);
            out_c(&o, c);
            if (flags & F_LEFT) out_pad(&o, ' ', width - 1);
            break;
        }
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            int n = prec >= 0 ? (int)strnlen(s, (size_t)prec) : (int)strlen(s);
            if (!(flags & F_LEFT)) out_pad(&o, ' ', width - n);
            for (int i = 0; i < n; i++) out_c(&o, s[i]);
            if (flags & F_LEFT) out_pad(&o, ' ', width - n);
            break;
        }
        case '%':
            out_c(&o, '%');
            break;
        default:
            /* unknown conversion: print it as written */
            for (const char *q = start; q <= p && *q; q++) out_c(&o, *q);
            if (!*p) p--;
            break;
        }
    }
    if (cap) buf[o.len < cap ? o.len : cap - 1] = 0;
    return (int)o.len;
}

int ksnprintf(char *buf, size_t cap, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(buf, cap, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

/* --------------------------------------------------------------- sorting */
static void merge_pass(char *a, char *t, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
    for (size_t w = 1; w < n; w *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * w) {
            size_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (cmp(a + j * size, a + i * size) < 0) { memcpy(t + k * size, a + j * size, size); j++; }
                else { memcpy(t + k * size, a + i * size, size); i++; }
                k++;
            }
            if (i < mid) memcpy(t + k * size, a + i * size, (mid - i) * size), k += mid - i;
            if (j < hi) memcpy(t + k * size, a + j * size, (hi - j) * size);
        }
        memcpy(a, t, n * size);
    }
}

void kqsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
    if (n < 2 || !size) return;
    char *a = (char *)base;
    char *t = n * size / n == size ? (char *)kmalloc(n * size) : 0;
    if (t) {
        merge_pass(a, t, n, size, cmp);
        kmfree(t);
        return;
    }
    /* no memory: a stable insertion sort, swapping byte by byte */
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(a + (j - 1) * size, a + j * size) > 0; j--)
            for (size_t b = 0; b < size; b++) {
                char c = a[(j - 1) * size + b];
                a[(j - 1) * size + b] = a[j * size + b];
                a[j * size + b] = c;
            }
}

/* ------------------------------------------------------------ errno text */
static const struct { int e; const char *s; } err_text[] = {
    { EPERM, "Operation not permitted" }, { ENOENT, "No such file or directory" },
    { ESRCH, "No such process" }, { EINTR, "Interrupted system call" },
    { EIO, "Input/output error" }, { ENXIO, "No such device or address" },
    { E2BIG, "Argument list too long" }, { ENOEXEC, "Exec format error" },
    { EBADF, "Bad file descriptor" }, { ECHILD, "No child processes" },
    { EAGAIN, "Resource temporarily unavailable" }, { ENOMEM, "Cannot allocate memory" },
    { EACCES, "Permission denied" }, { EFAULT, "Bad address" },
    { EBUSY, "Device or resource busy" }, { EEXIST, "File exists" },
    { EXDEV, "Invalid cross-device link" }, { ENODEV, "No such device" },
    { ENOTDIR, "Not a directory" }, { EISDIR, "Is a directory" },
    { EINVAL, "Invalid argument" }, { ENFILE, "Too many open files in system" },
    { EMFILE, "Too many open files" }, { ENOTTY, "Inappropriate ioctl for device" },
    { EFBIG, "File too large" }, { ENOSPC, "No space left on device" },
    { ESPIPE, "Illegal seek" }, { EROFS, "Read-only file system" },
    { EMLINK, "Too many links" }, { EPIPE, "Broken pipe" },
    { ERANGE, "Numerical result out of range" }, { ENAMETOOLONG, "File name too long" },
    { ENOSYS, "Function not implemented" }, { ENOTEMPTY, "Directory not empty" },
    { ELOOP, "Too many levels of symbolic links" }, { ENODATA, "No data available" },
    { ETIME, "Timer expired" }, { EPROTO, "Protocol error" }, { EBADMSG, "Bad message" },
    { EOVERFLOW, "Value too large for defined data type" },
    { EILSEQ, "Invalid or incomplete multibyte or wide character" },
    { ENOTSOCK, "Socket operation on non-socket" }, { EMSGSIZE, "Message too long" },
    { EPROTONOSUPPORT, "Protocol not supported" }, { EOPNOTSUPP, "Operation not supported" },
    { EAFNOSUPPORT, "Address family not supported by protocol" },
    { EADDRINUSE, "Address already in use" }, { EADDRNOTAVAIL, "Cannot assign requested address" },
    { ENETDOWN, "Network is down" }, { ENETUNREACH, "Network is unreachable" },
    { ECONNABORTED, "Software caused connection abort" }, { ECONNRESET, "Connection reset by peer" },
    { ENOBUFS, "No buffer space available" }, { EISCONN, "Transport endpoint is already connected" },
    { ENOTCONN, "Transport endpoint is not connected" }, { ETIMEDOUT, "Connection timed out" },
    { ECONNREFUSED, "Connection refused" }, { EHOSTUNREACH, "No route to host" },
    { EALREADY, "Operation already in progress" }, { EINPROGRESS, "Operation now in progress" },
    { ECANCELED, "Operation canceled" },
};

const char *kstrerror(int err)
{
    static char unknown[4][32];
    static unsigned slot;
    if (err < 0) err = -err;
    for (size_t i = 0; i < KARRAY_SIZE(err_text); i++)
        if (err_text[i].e == err) return err_text[i].s;
    if (err == 0) return "Success";
    char *b = unknown[__atomic_fetch_add(&slot, 1, __ATOMIC_RELAXED) & 3];
    ksnprintf(b, 32, "Unknown error %d", err);
    return b;
}
