/* net_dns.c -- the stub resolver (net.h): UDP queries to the DHCP-given
 * servers, retries (1, 2, 4 s, alternating servers), CNAME chains, a
 * 16-entry cache that honours TTLs (5 s .. 1 h; NXDOMAIN kept 10 s), dotted
 * quads and "localhost" answered without a query.  Blocking (task context).
 * moved out of the kernel; it runs in dv-netd (ring 3) on Linux
 * UDP sockets, one thread per question (the cache is under netd_lock). */
#include <stdint.h>
#include "klib.h"
#include "clock.h"
#include "tls.h"
#include "net_priv.h"

static struct { char name[64]; uint32_t a[4]; int n; uint64_t until; } cache[16];

int net_parse_ip(const char *s, uint32_t *ip)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (!k_isdigit(*s)) return -EINVAL;
        uint32_t x = 0;
        for (int d = 0; k_isdigit(*s); d++, s++) { x = x * 10 + (uint32_t)(*s - '0'); if (d > 2 || x > 255) return -EINVAL; }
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

void netp_dns_flush(void) { netd_lock(); memset(cache, 0, sizeof cache); netd_unlock(); }

/* a (possibly compressed) name at off -> dotted text; the offset after it, or -1 */
static int name_at(const uint8_t *m, int len, int off, char *out, int cap)
{
    int n = 0, end = -1, hops = 0;
    for (;;) {
        if (off >= len) return -1;
        int l = m[off];
        if ((l & 0xC0) == 0xC0) {
            if (off + 1 >= len || ++hops > 16) return -1;
            if (end < 0) end = off + 2;
            off = (l & 0x3F) << 8 | m[off + 1];
            continue;
        }
        if (l & 0xC0) return -1;
        off++;
        if (!l) break;
        if (off + l > len) return -1;
        if (n) { if (n < cap - 1) out[n] = '.'; n++; }
        for (int i = 0; i < l; i++, n++) if (n < cap - 1) out[n] = (char)m[off + i];
        off += l;
    }
    out[n < cap ? n : cap - 1] = 0;
    return end >= 0 ? end : off;
}

/* interfaces with a link first (a wired one whose cable is out keeps its old servers); of those, the ones whose
 * gateway answers */
static int fit(const struct netp_if *n) { return !n->i.link_up ? 0 : n->deaf ? 1 : 2; }
static int servers(uint32_t *sv)
{
    int n = 0;
    for (int i = 0; i < netp_nifs; i++)                 /* windscribe: a VPN's own name servers alone, while it has some */
        for (int j = 0; j < 2; j++)
            if (netp_ifs[i].vpn && netp_ifs[i].admin_up && netp_ifs[i].i.dns[j] && n < 4) sv[n++] = netp_ifs[i].i.dns[j];
    if (n) return n;
    for (int up = 2; up >= 0; up--)
        for (int i = 0; i < netp_nifs; i++)
            for (int j = 0; j < 2; j++)
                if (netp_ifs[i].i.configured && fit(&netp_ifs[i]) == up && netp_ifs[i].i.dns[j] && n < 4)
                    sv[n++] = netp_ifs[i].i.dns[j];
    return n;
}

int net_dns_query(const char *name, int type, struct net_dns_rr *out, int max, uint32_t timeout_ms)
{
    uint32_t sv[4];
    int ns = servers(sv);
    if (!ns) return -ENETUNREACH;
    size_t nl = strlen(name);
    if (!nl || nl > 253) return -EINVAL;
    uint8_t q[300], r[512];
    uint16_t id = (uint16_t)rng_u32();
    memset(q, 0, 12);
    put_be16(q, id); put_be16(q + 2, 0x0100); put_be16(q + 4, 1);
    int ql = 12;
    for (const char *p = name; *p;) {
        const char *d = p;
        while (*d && *d != '.') d++;
        int l = (int)(d - p);
        if (l < 1 || l > 63) return -EINVAL;
        q[ql++] = (uint8_t)l;
        memcpy(q + ql, p, (size_t)l);
        ql += l;
        p = *d ? d + 1 : d;
    }
    q[ql++] = 0;
    put_be16(q + ql, (uint16_t)type); put_be16(q + ql + 2, 1);
    ql += 4;
    net_sock s = net_socket(NET_UDP);
    if (s < 0) return s;
    uint64_t end = clock_ms() + timeout_ms;
    int rc = -ETIMEDOUT;
    for (int t = 0; t < 6 && rc == -ETIMEDOUT && clock_ms() < end; t++) {
        uint32_t srv = sv[t % ns], from;
        uint16_t port;
        if (net_sendto(s, q, (size_t)ql, srv, 53) < 0) { rc = -ENETUNREACH; break; }
        uint64_t wait = (1000u << (t / ns > 2 ? 2 : t / ns)), left = end - clock_ms();
        uint64_t until = clock_ms() + (wait < left ? wait : left);
        for (;;) {
            uint64_t now = clock_ms();
            if (now >= until) break;
            ssize_t n = net_recvfrom(s, r, sizeof r, 0, (uint32_t)(until - now), &from, &port);
            if (n == -EINTR || n == -EAGAIN) { rc = (int)n; t = 99; break; }
            if (n < 12) continue;
            if (from != srv || port != 53 || get_be16(r) != id || !(r[2] & 0x80)) continue;
            int rcode = r[3] & 15;
            if (rcode == 3) { rc = -ENOENT; break; }
            if (rcode) break;                               /* SERVFAIL ...: the next server */
            int off = 12, cnt = 0;
            char tmp[256];
            for (int i = get_be16(r + 4); i > 0 && off > 0; i--) { off = name_at(r, (int)n, off, tmp, sizeof tmp); off += 4; }
            for (int i = get_be16(r + 6); i > 0 && off > 0 && off < n; i--) {
                struct net_dns_rr rr;
                memset(&rr, 0, sizeof rr);
                off = name_at(r, (int)n, off, rr.name, sizeof rr.name);
                if (off < 0 || off + 10 > n) break;
                rr.type = get_be16(r + off);
                rr.ttl = get_be32(r + off + 4);
                int rl = get_be16(r + off + 8);
                off += 10;
                if (off + rl > n) break;
                if (rr.type == NET_DNS_A && rl == 4) rr.a = get_be32(r + off);
                else if (rr.type == NET_DNS_CNAME && name_at(r, (int)n, off, rr.cname, sizeof rr.cname) < 0) rr.type = 0;
                off += rl;
                if ((rr.type == NET_DNS_A || rr.type == NET_DNS_CNAME) && cnt < max) out[cnt++] = rr;
            }
            rc = cnt;
            break;
        }
    }
    net_close(s);
    return rc;
}

int net_resolve(const char *host, uint32_t *addrs, int max, uint32_t timeout_ms)
{
    if (max < 1) return -EINVAL;
    if (!net_parse_ip(host, addrs)) return 1;
    if (!strcasecmp(host, "localhost")) { addrs[0] = 0x7F000001u; return 1; }
    uint64_t now = clock_ms();
    netd_lock();
    for (unsigned i = 0; i < KARRAY_SIZE(cache); i++)
        if (cache[i].until > now && !strcasecmp(cache[i].name, host)) {
            int k = cache[i].n < max ? cache[i].n : max;
            memcpy(addrs, cache[i].a, (size_t)k * 4);
            netd_unlock();
            return k ? k : -ENOENT;
        }
    netd_unlock();
    struct net_dns_rr rr[12];
    char name[256];
    strlcpy(name, host, sizeof name);
    int got = 0, rc = 0;
    uint32_t ttl = 3600;
    for (int hop = 0; hop < 5 && !got; hop++) {
        rc = net_dns_query(name, NET_DNS_A, rr, 12, timeout_ms);
        if (rc < 0) break;
        const char *cname = 0;
        for (int i = 0; i < rc; i++) {
            if (rr[i].ttl < ttl) ttl = rr[i].ttl;
            if (rr[i].type == NET_DNS_A && got < max && got < 4) addrs[got++] = rr[i].a;
            else if (rr[i].type == NET_DNS_CNAME) cname = rr[i].cname;
        }
        if (got || !cname) break;
        strlcpy(name, cname, sizeof name);
    }
    if (rc < 0 && rc != -ENOENT) return rc;
    if (strlen(host) < sizeof cache[0].name) {
        netd_lock();
        unsigned k = 0;
        for (unsigned i = 0; i < KARRAY_SIZE(cache); i++) if (cache[i].until < cache[k].until) k = i;
        strlcpy(cache[k].name, host, sizeof cache[k].name);
        cache[k].n = got;
        memcpy(cache[k].a, addrs, (size_t)got * 4);
        cache[k].until = clock_ms() + (got ? (ttl < 5 ? 5 : ttl > 3600 ? 3600 : ttl) : 10) * 1000ull;
        netd_unlock();
    }
    return got ? got : -ENOENT;
}
