/* asld_util.c -- memory, strings, files, buffers and a hash map for the
 * assembler and the linker.  Freestanding: only the aio_* calls of asld.h. */
#include "asld.h"

/* ------------------------------------------------------------------ */
/* the arena: big blocks from aio_alloc, handed out 16-byte aligned */
static u8 *arena_p;
static u64 arena_left;

#define ARENA_BLOCK (8ULL << 20)

void *xalloc(u64 n)
{
    u8 *p;
    n = (n + 15) & ~15ULL;
    if (n == 0) n = 16;
    if (n > arena_left) {
        if (n >= ARENA_BLOCK / 4) {
            p = (u8 *)aio_alloc((unsigned long)n);
            if (!p) die("out of memory", "", "");
            return p;
        }
        arena_p = (u8 *)aio_alloc((unsigned long)ARENA_BLOCK);
        if (!arena_p) die("out of memory", "", "");
        arena_left = ARENA_BLOCK;
    }
    p = arena_p;
    arena_p += n;
    arena_left -= n;
    return p;
}

void *xgrow(void *p, u64 oldsize, u64 newsize)
{
    void *q = xalloc(newsize);
    if (p && oldsize) xmemcpy(q, p, oldsize < newsize ? oldsize : newsize);
    return q;
}

char *xstrndup(const char *s, u64 n)
{
    char *d = (char *)xalloc(n + 1);
    xmemcpy(d, s, n);
    d[n] = 0;
    return d;
}

char *xstrdup(const char *s)
{
    return xstrndup(s, xstrlen(s));
}

/* ------------------------------------------------------------------ */
u64 xstrlen(const char *s)
{
    u64 n = 0;
    while (s[n]) n++;
    return n;
}

int xstrcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(u8)*a - (int)(u8)*b;
}

int xstrncmp(const char *a, const char *b, u64 n)
{
    u64 i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)(u8)a[i] - (int)(u8)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}

int xtolower(int c)
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    return c;
}


int xstrncasecmp(const char *a, const char *b, u64 n)
{
    u64 i;
    for (i = 0; i < n; i++) {
        int ca = xtolower((u8)a[i]), cb = xtolower((u8)b[i]);
        if (ca != cb) return ca - cb;
        if (!ca) return 0;
    }
    return 0;
}

int xmemcmp(const void *a, const void *b, u64 n)
{
    const u8 *x = (const u8 *)a, *y = (const u8 *)b;
    u64 i;
    for (i = 0; i < n; i++)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

void xmemcpy(void *d, const void *s, u64 n)
{
    u8 *x = (u8 *)d;
    const u8 *y = (const u8 *)s;
    u64 i;
    if (((u64)x & 7) == 0 && ((u64)y & 7) == 0) {
        while (n >= 8) {
            *(u64 *)x = *(const u64 *)y;
            x += 8; y += 8; n -= 8;
        }
    }
    for (i = 0; i < n; i++) x[i] = y[i];
}


void xmemset(void *d, int c, u64 n)
{
    u8 *x = (u8 *)d;
    u64 i;
    for (i = 0; i < n; i++) x[i] = (u8)c;
}

char *xstrcat3(const char *a, const char *b, const char *c)
{
    u64 la = xstrlen(a), lb = xstrlen(b), lc = xstrlen(c);
    char *d = (char *)xalloc(la + lb + lc + 1);
    xmemcpy(d, a, la);
    xmemcpy(d + la, b, lb);
    xmemcpy(d + la + lb, c, lc);
    d[la + lb + lc] = 0;
    return d;
}

char *fmt_u64(char *out, u64 v)
{
    char tmp[24];
    int n = 0, i;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
    return out;
}

char *fmt_i64(char *out, i64 v)
{
    if (v < 0) {
        out[0] = '-';
        fmt_u64(out + 1, (u64)0 - (u64)v);
        return out;
    }
    return fmt_u64(out, (u64)v);
}

char *fmt_hex(char *out, u64 v, int digits)
{
    char tmp[24];
    int n = 0, i;
    const char *hx = "0123456789abcdef";
    do { tmp[n++] = hx[v & 15]; v >>= 4; } while (v);
    while (n < digits) tmp[n++] = '0';
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
    return out;
}

int parse_u64(const char *s, u64 *out)
{
    u64 v = 0;
    int base = 10, any = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    else if (s[0] == '0' && s[1]) { base = 8; s++; }
    while (*s) {
        int c = (u8)*s, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        if (d >= base) return 0;
        v = v * (u64)base + (u64)d;
        any = 1;
        s++;
    }
    if (!any && base != 8) return 0;
    *out = v;
    return 1;
}

/* ------------------------------------------------------------------ */
char *read_file(const char *path, u64 *len)
{
    long fd = aio_open(path, 0);
    u64 cap = 1 << 16, n = 0;
    char *p;
    if (fd < 0) return 0;
    p = (char *)xalloc(cap + 1);
    for (;;) {
        long r;
        if (n == cap) {
            p = (char *)xgrow(p, cap, cap * 2 + 1);
            cap *= 2;
        }
        r = aio_read(fd, p + n, (long)(cap - n));
        if (r < 0) { aio_close(fd); return 0; }
        if (r == 0) break;
        n += (u64)r;
    }
    aio_close(fd);
    p[n] = 0;
    if (len) *len = n;
    return p;
}

static int write_file_how(const char *path, const void *buf, u64 len, int how)
{
    long fd = aio_open(path, how);
    const u8 *p = (const u8 *)buf;
    if (fd < 0) return -1;
    while (len) {
        long chunk = len > (1 << 20) ? (1 << 20) : (long)len;
        long w = aio_write(fd, p, chunk);
        if (w <= 0) { aio_close(fd); return -1; }
        p += w;
        len -= (u64)w;
    }
    if (aio_close(fd) < 0) return -1;
    return 0;
}

int write_file(const char *path, const void *buf, u64 len)
{
    return write_file_how(path, buf, len, 1);
}

/* the linker's output: an executable file where the system has modes */
int write_file_exec(const char *path, const void *buf, u64 len)
{
    return write_file_how(path, buf, len, 2);
}

void out_str(long fd, const char *s)
{
    aio_write(fd, s, (long)xstrlen(s));
}

void die(const char *a, const char *b, const char *c)
{
    out_str(2, a);
    if (b && *b) { out_str(2, " "); out_str(2, b); }
    if (c && *c) { out_str(2, " "); out_str(2, c); }
    out_str(2, "\n");
    aio_exit(1);
}

/* ------------------------------------------------------------------ */
void buf_reserve(Buf *b, u64 extra)
{
    if (b->len + extra > b->cap) {
        u64 nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + extra) nc *= 2;
        b->p = (u8 *)xgrow(b->p, b->len, nc);
        b->cap = nc;
    }
}

void buf_put(Buf *b, const void *d, u64 n)
{
    buf_reserve(b, n);
    xmemcpy(b->p + b->len, d, n);
    b->len += n;
}

void buf_byte(Buf *b, int c)
{
    buf_reserve(b, 1);
    b->p[b->len++] = (u8)c;
}

void buf_fill(Buf *b, int c, u64 n)
{
    buf_reserve(b, n);
    xmemset(b->p + b->len, c, n);
    b->len += n;
}

void buf_zero(Buf *b, u64 n)
{
    buf_fill(b, 0, n);
}

void put_le(u8 *p, u64 v, int n)
{
    int i;
    for (i = 0; i < n; i++) { p[i] = (u8)v; v >>= 8; }
}

u64 get_le(const u8 *p, int n)
{
    u64 v = 0;
    int i;
    for (i = n - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

void buf_le(Buf *b, u64 v, int n)
{
    buf_reserve(b, (u64)n);
    put_le(b->p + b->len, v, n);
    b->len += (u64)n;
}

void buf_str(Buf *b, const char *s)
{
    buf_put(b, s, xstrlen(s));
}

/* ------------------------------------------------------------------ */
u32 map_hash(const char *k, u64 kl)
{
    u32 h = 2166136261u;
    u64 i;
    for (i = 0; i < kl; i++) { h ^= (u8)k[i]; h *= 16777619u; }
    return h;
}

static void map_resize(Map *m, u32 ncap)
{
    char **ok = m->keys;
    u32 *oh = m->hashes;
    void **ov = m->vals;
    u32 oc = m->cap, i;
    m->keys = (char **)xalloc(sizeof(char *) * (u64)ncap);
    m->hashes = (u32 *)xalloc(sizeof(u32) * (u64)ncap);
    m->vals = (void **)xalloc(sizeof(void *) * (u64)ncap);
    m->cap = ncap;
    for (i = 0; i < oc; i++) {
        if (ok[i]) {
            u32 j = oh[i] & (ncap - 1);
            while (m->keys[j]) j = (j + 1) & (ncap - 1);
            m->keys[j] = ok[i];
            m->hashes[j] = oh[i];
            m->vals[j] = ov[i];
        }
    }
}

void *map_get(Map *m, const char *k, u64 kl)
{
    u32 h, j;
    if (!m->cap) return 0;
    h = map_hash(k, kl);
    j = h & (m->cap - 1);
    while (m->keys[j]) {
        if (m->hashes[j] == h && !xstrncmp(m->keys[j], k, kl) && m->keys[j][kl] == 0)
            return m->vals[j];
        j = (j + 1) & (m->cap - 1);
    }
    return 0;
}

void map_put(Map *m, const char *k, u64 kl, void *v)
{
    u32 h, j;
    if (m->n * 2 + 2 > m->cap) map_resize(m, m->cap ? m->cap * 2 : 64);
    h = map_hash(k, kl);
    j = h & (m->cap - 1);
    while (m->keys[j]) {
        if (m->hashes[j] == h && !xstrncmp(m->keys[j], k, kl) && m->keys[j][kl] == 0) {
            m->vals[j] = v;
            return;
        }
        j = (j + 1) & (m->cap - 1);
    }
    m->keys[j] = xstrndup(k, kl);
    m->hashes[j] = h;
    m->vals[j] = v;
    m->n++;
}
