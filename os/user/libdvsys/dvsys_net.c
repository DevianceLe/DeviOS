/* dvsys_net.c -- the kernel's socket API (net.h) for ring-3 programs, on the
 * Linux system calls (stage 6).
 *
 * So code written against net.h (http.c, tls.c: the browser's fetch and the
 * TLS client) runs in ring 3 unchanged:
 *   net_socket/connect/send/recv/close/shutdown/sock_poll: AF_INET sockets;
 *     timeouts by poll, waits in 200 ms slices that end early when the
 *     thread was asked to stop (task_request_stop: -EINTR)
 *   net_resolve: a stub resolver, UDP to the nameservers in /etc/resolv.conf
 *     (the kernel writes them from DHCP), A records, CNAMEs followed by the
 *     server; dotted quads and "localhost" without a query
 *   net_if_count/info, net_wait_configured: one interface that is up (the
 *     connect says otherwise when it is not)
 *   net_parse_ip/format_ip
 * Addresses are host order, as in net.h. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "net.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

#define NR_sendto 44
#define NR_recvfrom 45
#define NR_shutdown 48
#define NR_getsockopt 55
#define SOL_SOCKET_ 1
#define SO_ERROR_ 4
#define AF_INET_ 2
#define SOCK_STREAM_ 1
#define SOCK_DGRAM_ 2
#define SOCK_NONBLOCK_ 04000
#define SOCK_CLOEXEC_ 02000000
#define MSG_DONTWAIT_ 0x40
#define MSG_PEEK_ 0x02
#define MSG_NOSIGNAL_ 0x4000

struct sin { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; };

static uint16_t bswap16(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static uint32_t bswap32(uint32_t v) { return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24; }

static void mk_sin(struct sin *a, uint32_t addr, uint16_t port)
{
    memset(a, 0, sizeof *a);
    a->family = AF_INET_;
    a->port = bswap16(port);
    a->addr = bswap32(addr);
}

/* wait for ev on fd: 1 ready, -ETIMEDOUT, -EINTR (asked to stop) */
static int wait_fd(int fd, short ev, uint32_t timeout_ms)
{
    uint64_t end = timeout_ms ? clock_ms() + timeout_ms : 0;
    for (;;) {
        if (task_stop_requested()) return -EINTR;
        int slice = 200;
        if (end) {
            uint64_t now = clock_ms();
            if (now >= end) return -ETIMEDOUT;
            if (end - now < (uint64_t)slice) slice = (int)(end - now);
        }
        struct dv_pollfd p;
        p.fd = fd; p.events = ev; p.revents = 0;
        int r = dv_poll(&p, 1, slice);
        if (r > 0) return 1;
        if (r < 0 && r != -EINTR) return r;
    }
}

net_sock net_socket(int type)
{
    int fd = dv_socket(AF_INET_, (type == NET_UDP ? SOCK_DGRAM_ : SOCK_STREAM_) | SOCK_NONBLOCK_ | SOCK_CLOEXEC_, 0);
    return fd;
}

int net_bind(net_sock s, uint32_t addr, uint16_t port)
{
    struct sin a;
    mk_sin(&a, addr, port);
    return (int)dv_syscall(49, s, (long)&a, sizeof a, 0, 0, 0);
}

int net_connect(net_sock s, uint32_t addr, uint16_t port, uint32_t timeout_ms)
{
    struct sin a;
    mk_sin(&a, addr, port);
    int r = dv_connect(s, &a, sizeof a);
    if (r == 0) return 0;
    if (r != -EINPROGRESS && r != -EAGAIN) return r;
    r = wait_fd(s, DV_POLLOUT, timeout_ms);
    if (r < 0) return r;
    int err = 0;
    uint32_t len = sizeof err;
    if (dv_syscall(NR_getsockopt, s, SOL_SOCKET_, SO_ERROR_, (long)&err, (long)&len, 0) < 0) return 0;
    return err ? -err : 0;
}

ssize_t net_send(net_sock s, const void *buf, size_t n, int flags)
{
    size_t done = 0;
    while (done < n) {
        long r = dv_syscall(NR_sendto, s, (long)((const char *)buf + done), (long)(n - done), MSG_NOSIGNAL_, 0, 0);
        if (r > 0) { done += (size_t)r; continue; }
        if (r == -EAGAIN) {
            if (flags & NET_NONBLOCK) return done ? (ssize_t)done : -EAGAIN;
            int w = wait_fd(s, DV_POLLOUT, 0);
            if (w < 0) return done ? (ssize_t)done : w;
            continue;
        }
        return done ? (ssize_t)done : (ssize_t)r;
    }
    return (ssize_t)done;
}

ssize_t net_recv(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms)
{
    int f = (flags & NET_PEEK) ? MSG_PEEK_ : 0;
    for (;;) {
        long r = dv_syscall(NR_recvfrom, s, (long)buf, (long)n, f | MSG_DONTWAIT_, 0, 0);
        if (r != -EAGAIN) return r;
        if (flags & NET_NONBLOCK) return -EAGAIN;
        int w = wait_fd(s, DV_POLLIN, timeout_ms);
        if (w < 0) return w;
    }
}

ssize_t net_sendto(net_sock s, const void *buf, size_t n, uint32_t addr, uint16_t port)
{
    struct sin a;
    mk_sin(&a, addr, port);
    return dv_syscall(NR_sendto, s, (long)buf, (long)n, MSG_NOSIGNAL_, (long)&a, sizeof a);
}

ssize_t net_recvfrom(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms, uint32_t *addr, uint16_t *port)
{
    for (;;) {
        struct sin a;
        uint32_t len = sizeof a;
        memset(&a, 0, sizeof a);
        long r = dv_syscall(NR_recvfrom, s, (long)buf, (long)n, MSG_DONTWAIT_, (long)&a, (long)&len);
        if (r >= 0) {
            if (addr) *addr = bswap32(a.addr);
            if (port) *port = bswap16(a.port);
            return r;
        }
        if (r != -EAGAIN) return r;
        if (flags & NET_NONBLOCK) return -EAGAIN;
        int w = wait_fd(s, DV_POLLIN, timeout_ms);
        if (w < 0) return w;
    }
}

int net_shutdown(net_sock s, int how) { return (int)dv_syscall(NR_shutdown, s, how, 0, 0, 0, 0); }
int net_close(net_sock s) { return dv_close(s); }

int net_sock_poll(net_sock s)
{
    struct dv_pollfd p;
    p.fd = s; p.events = DV_POLLIN | DV_POLLOUT; p.revents = 0;
    if (dv_poll(&p, 1, 0) <= 0) return 0;
    int r = 0;
    if (p.revents & DV_POLLIN) r |= NET_POLLIN;
    if (p.revents & DV_POLLOUT) r |= NET_POLLOUT;
    if (p.revents & 8) r |= NET_POLLERR;
    if (p.revents & 16) r |= NET_POLLHUP;
    return r;
}

/* ------------------------------------------------------------ interfaces */
int net_if_count(void) { return 1; }

int net_if_info(int idx, struct net_ifinfo *out)
{
    if (idx != 0) return -ENODEV;
    memset(out, 0, sizeof *out);
    strlcpy(out->name, "eth0", sizeof out->name);
    out->link_up = 1;
    out->configured = 1;
    out->dhcp_state = NET_DHCP_BOUND;
    return 0;
}

int net_wait_configured(uint32_t timeout_ms) { (void)timeout_ms; return 0; }

int net_parse_ip(const char *s, uint32_t *ip)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return -EINVAL;
        uint32_t x = 0;
        for (int d = 0; *s >= '0' && *s <= '9'; d++, s++) { x = x * 10 + (uint32_t)(*s - '0'); if (d > 2 || x > 255) return -EINVAL; }
        v = v << 8 | x;
        if (i < 3 && *s++ != '.') return -EINVAL;
    }
    if (*s) return -EINVAL;
    *ip = v;
    return 0;
}

int net_format_ip(uint32_t ip, char *buf, size_t cap)
{
    return ksnprintf(buf, cap, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
}

/* ------------------------------------------------------------------- DNS */
static int nameservers(uint32_t *ns, int max)
{
    char *data = 0;
    size_t len = 0;
    int n = 0;
    if (vfs_read_all("/etc/resolv.conf", (void **)&data, &len, 65536) == 0 && data) {
        size_t i = 0;
        while (i < len && n < max) {
            size_t e = i;
            while (e < len && data[e] != '\n') e++;
            if (e - i > 11 && !strncmp(data + i, "nameserver", 10)) {
                char ip[24];
                size_t a = i + 10, k = 0;
                while (a < e && (data[a] == ' ' || data[a] == '\t')) a++;
                while (a < e && k < sizeof ip - 1 && data[a] != ' ' && data[a] != '\r') ip[k++] = data[a++];
                ip[k] = 0;
                if (net_parse_ip(ip, &ns[n]) == 0) n++;
            }
            i = e + 1;
        }
        kmfree(data);
    }
    if (!n) ns[n++] = 0x0a000203;          /* QEMU's user network */
    return n;
}

static int skip_name(const uint8_t *p, int len, int o)
{
    while (o < len) {
        uint8_t l = p[o];
        if (l == 0) return o + 1;
        if ((l & 0xc0) == 0xc0) return o + 2;
        o += l + 1;
    }
    return -1;
}

int net_resolve(const char *host, uint32_t *addrs, int max, uint32_t timeout_ms)
{
    if (max <= 0) return -EINVAL;
    if (net_parse_ip(host, &addrs[0]) == 0) return 1;
    if (!strcasecmp(host, "localhost")) { addrs[0] = 0x7f000001; return 1; }
    uint8_t q[300], r[1500];
    size_t hl = strlen(host);
    if (!hl || hl > 253) return -EINVAL;
    uint16_t id = (uint16_t)(clock_ns() ^ (uint64_t)dv_gettid() << 7);
    memset(q, 0, 12);
    q[0] = (uint8_t)(id >> 8); q[1] = (uint8_t)id;
    q[2] = 1;                                   /* RD */
    q[5] = 1;                                   /* one question */
    int o = 12;
    const char *s = host;
    while (*s) {
        const char *d = s;
        while (*d && *d != '.') d++;
        size_t l = (size_t)(d - s);
        if (!l || l > 63) return -EINVAL;
        q[o++] = (uint8_t)l;
        memcpy(q + o, s, l);
        o += (int)l;
        s = *d ? d + 1 : d;
    }
    q[o++] = 0;
    q[o++] = 0; q[o++] = 1;                     /* A */
    q[o++] = 0; q[o++] = 1;                     /* IN */
    uint32_t ns[3];
    int nns = nameservers(ns, 3);
    if (!timeout_ms) timeout_ms = 5000;
    uint64_t end = clock_ms() + timeout_ms;
    int err = -ETIMEDOUT;
    for (int tryno = 0; tryno < 4 && clock_ms() < end; tryno++) {
        net_sock sk = net_socket(NET_UDP);
        if (sk < 0) return sk;
        uint32_t srv = ns[tryno % nns];
        if (net_sendto(sk, q, (size_t)o, srv, 53) < 0) { net_close(sk); err = -ENETUNREACH; continue; }
        uint64_t left = end - clock_ms();
        uint32_t wait = left > 2000 ? 2000 : (uint32_t)left;
        for (;;) {
            uint32_t from = 0;
            ssize_t n = net_recvfrom(sk, r, sizeof r, 0, wait, &from, 0);
            if (n == -EINTR) { net_close(sk); return -EINTR; }
            if (n < 12) break;
            if (r[0] != q[0] || r[1] != q[1]) continue;
            int rcode = r[3] & 15;
            if (rcode == 3) { net_close(sk); return -ENOENT; }
            if (rcode) { err = -EAGAIN; break; }
            int qd = r[4] << 8 | r[5], an = r[6] << 8 | r[7];
            int p = 12;
            for (int i = 0; i < qd && p > 0; i++) { p = skip_name(r, (int)n, p); if (p > 0) p += 4; }
            int cnt = 0;
            for (int i = 0; i < an && p > 0 && p < n; i++) {
                p = skip_name(r, (int)n, p);
                if (p < 0 || p + 10 > n) break;
                int type = r[p] << 8 | r[p + 1], rdl = r[p + 8] << 8 | r[p + 9];
                p += 10;
                if (p + rdl > n) break;
                if (type == 1 && rdl == 4 && cnt < max)
                    addrs[cnt++] = (uint32_t)r[p] << 24 | (uint32_t)r[p + 1] << 16 | (uint32_t)r[p + 2] << 8 | r[p + 3];
                p += rdl;
            }
            net_close(sk);
            return cnt ? cnt : -ENOENT;
        }
        net_close(sk);
    }
    return err;
}
