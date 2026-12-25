/* netd_sys.c -- the kernel API names the moved network code uses
 * (klog, clock_ms, rng_*, net.h's UDP sockets, vfs_read_all ...) for the
 * ring-3 daemons dv-netd and dv-wifi, on Linux system calls (libdvsys's
 * dvsys_linux.c and dvsys_heap.c).  klog lines go to the kernel log through
 * the daemon's device (NCC_LOG on /dev/netctl, WQ_LOG on /dev/wifi: the same
 * record layout), so markers like "dhcp: bound ..." read as before. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "net.h"
#include "tls.h"
#include "dvsys.h"
#include "netsys.h"

/* ------------------------------------------------------------------ log */
static int log_fd = -1;
static uint32_t log_op;
static struct dv_mutex log_mx;
void netsys_log_to(int fd, uint32_t op) { log_fd = fd; log_op = op; }

void dvsys_init(void) { }

void kvlog(int level, const char *fmt, __builtin_va_list ap)
{
    uint8_t b[8 + 4 + 600];
    int n = kvsnprintf((char *)b + 12, 590, fmt, ap);
    if (n > 589) n = 589;
    if (n < 0) n = 0;
    dv_mutex_lock(&log_mx);
    if (log_fd >= 0) {
        uint32_t len = 4 + (uint32_t)n;
        memcpy(b, &log_op, 4);
        memcpy(b + 4, &len, 4);
        memcpy(b + 8, &level, 4);
        if (dv_write(log_fd, b, 8 + len) > 0) { dv_mutex_unlock(&log_mx); return; }
    }
    b[12 + n] = '\n';
    dv_write(2, b + 12, (size_t)n + 1);
    dv_mutex_unlock(&log_mx);
}
void klog(int level, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvlog(level, fmt, ap);
    __builtin_va_end(ap);
}

/* ---------------------------------------------------------------- clocks */
uint64_t clock_ns(void) { return dv_mono_ns(); }    /* the kernel's clock_ns (CLOCK_MONOTONIC) */
uint64_t clock_us(void) { return clock_ns() / 1000; }
uint64_t clock_ms(void) { return clock_ns() / 1000000; }
int64_t netsys_real_us(void)
{
    int64_t ts[2] = { 0, 0 };
    dv_syscall(228, 0 /* CLOCK_REALTIME */, (long)ts, 0, 0, 0, 0);
    return ts[0] * 1000000 + ts[1] / 1000;
}
int64_t clock_time(void) { return netsys_real_us() / 1000000; }
uint64_t clock_time_ms(void) { return (uint64_t)(netsys_real_us() / 1000); }

/* ------------------------------------------------------------ randomness */
void rng_bytes(void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        long r = dv_syscall(318 /* getrandom */, (long)p, (long)n, 0, 0, 0, 0);
        if (r <= 0) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(dv_mono_ns() >> (i & 7)); return; }
        p += r;
        n -= (size_t)r;
    }
}
uint32_t rng_u32(void) { uint32_t v; rng_bytes(&v, 4); return v; }
__attribute__((weak)) void crypto_wipe(void *p, size_t n) { volatile uint8_t *v = p; while (n--) *v++ = 0; }   /* dv-wifi links crypto_hash.c's */

/* ------------------------------------------------- net.h's UDP sockets */
struct sin { uint16_t family, port; uint32_t addr; uint8_t zero[8]; };
static uint16_t bs(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static uint32_t bl(uint32_t v) { return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24; }

net_sock net_socket(int type)
{
    if (type != NET_UDP) return -EINVAL;
    long fd = dv_syscall(41, 2 /* AF_INET */, 2 /* SOCK_DGRAM */ | DV_SOCK_CLOEXEC, 0, 0, 0, 0);
    return (net_sock)fd;
}
ssize_t net_sendto(net_sock s, const void *buf, size_t n, uint32_t addr, uint16_t port)
{
    struct sin a = { 2, bs(port), bl(addr), { 0 } };
    return (ssize_t)dv_syscall(44, s, (long)buf, (long)n, 0, (long)&a, sizeof a);
}
ssize_t net_recvfrom(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms, uint32_t *from, uint16_t *port)
{
    if (!(flags & NET_NONBLOCK)) {
        struct dv_pollfd p = { s, DV_POLLIN, 0 };
        int r = dv_poll(&p, 1, timeout_ms ? (int)timeout_ms : -1);
        if (r == 0) return -ETIMEDOUT;
        if (r < 0) return r;
    }
    struct sin a;
    uint32_t al = sizeof a;
    memset(&a, 0, sizeof a);
    long r = dv_syscall(45, s, (long)buf, (long)n, 0x40 /* MSG_DONTWAIT */, (long)&a, (long)&al);
    if (r >= 0) {
        if (from) *from = bl(a.addr);
        if (port) *port = bs(a.port);
    }
    return (ssize_t)r;
}
int net_close(net_sock s) { return dv_close(s); }

/* ------------------------------------------------------------- files */
/* what dv-netd compares to see that a settings file is another one: its number, size and time (Linux' struct stat) */
int vfs_stat(const char *path, struct vfs_stat *st)
{
    uint64_t l[32];
    memset(l, 0, sizeof l);
    long r = dv_syscall(4, (long)path, (long)l, 0, 0, 0, 0);
    if (r < 0) return (int)r;
    memset(st, 0, sizeof *st);
    st->ino = l[1];
    st->size = l[6];
    st->mtime = (int64_t)l[11];
    return 0;
}
int vfs_read_all(const char *path, void **data, size_t *len, size_t max)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    size_t cap = 4096, n = 0;
    char *b = kmalloc(cap + 1);
    for (;;) {
        if (!b) { dv_close(fd); return -ENOMEM; }
        if (n == cap) {
            if (max && n > max) { kmfree(b); dv_close(fd); return -EFBIG; }
            char *nb = krealloc(b, cap * 2 + 1);
            if (!nb) { kmfree(b); dv_close(fd); return -ENOMEM; }
            b = nb;
            cap *= 2;
        }
        long r = dv_read(fd, b + n, cap - n);
        if (r < 0) { kmfree(b); dv_close(fd); return (int)r; }
        if (!r) break;
        n += (size_t)r;
    }
    dv_close(fd);
    b[n] = 0;
    *data = b;
    if (len) *len = n;
    return 0;
}
/* written to PATH.new, then renamed over PATH (mode 0644, or 0600 for secrets) */
int netsys_write_file(const char *path, const void *data, size_t len, int mode)
{
    char tmp[160];
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, mode);
    if (fd < 0) return fd;
    long w = dv_write(fd, data, len);
    dv_close(fd);
    if (w != (long)len) { dv_unlink(tmp); return w < 0 ? (int)w : -EIO; }
    dv_syscall(90 /* chmod */, (long)tmp, mode, 0, 0, 0, 0);
    return dv_rename(tmp, path);
}
int vfs_write_all(const char *path, const void *data, size_t len) { return netsys_write_file(path, data, len, 0644); }
int vfs_mkdir_p(const char *path, uint32_t mode)
{
    char b[160];
    strlcpy(b, path, sizeof b);
    for (char *p = b + 1; *p; p++)
        if (*p == '/') { *p = 0; dv_mkdir(b, (int)mode); *p = '/'; }
    int r = dv_mkdir(b, (int)mode);
    return r == -EEXIST ? 0 : r;
}

/* ------------------------------------------------------------ records */
int netsys_send(int fd, uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    uint8_t stack[1024], *p = stack;
    uint32_t len = alen + blen;
    if (8 + len > sizeof stack && !(p = kmalloc(8 + len))) return -ENOMEM;
    memcpy(p, &op, 4);
    memcpy(p + 4, &len, 4);
    if (alen) memcpy(p + 8, a, alen);
    if (blen) memcpy(p + 8 + alen, b, blen);
    long r = dv_write(fd, p, 8 + len);
    if (p != stack) kmfree(p);
    return r < 0 ? (int)r : 0;
}
