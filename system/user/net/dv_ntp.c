/* dv_ntp.c -- Internet Time, a package of its own (pkg/net-time.pkg): the clock
 * set from a time server (SNTP, RFC 4330).  Nothing else in the system asks one.
 *
 *   dv-ntp -q [SERVER [MS]]   what dv-netd runs when the network is up and then
 *                             hourly, if this program is installed: one line,
 *                             "OFFSET_US DELAY_US IP STRATUM SERVER"
 *   ntpdate [SERVER]          asks and sets the clock (/usr/bin/ntpdate is a
 *                             "#!/usr/bin/dv-ntp" script)
 *
 * The server is clock.conf's ntp= line, or pool.ntp.org. */
#define DVNET_NO_MAIN
#pragma GCC diagnostic ignored "-Wunused-function"
#include "dvnet.c"

#define NR_clock_gettime 228
#define NR_clock_settime 227

static int64_t real_us(void)
{
    int64_t ts[2] = { 0, 0 };
    dv_syscall(NR_clock_gettime, 0, (long)ts, 0, 0, 0, 0);
    return ts[0] * 1000000 + ts[1] / 1000;
}
static int64_t stamp_us(const uint8_t *p)      /* an NTP time in UNIX microseconds */
{
    return ((int64_t)get_be32(p) - 2208988800ll) * 1000000 + (int64_t)(((uint64_t)get_be32(p + 4) * 1000000) >> 32);
}
static void ntp_default(char *srv, int cap)
{
    strlcpy(srv, "pool.ntp.org", (size_t)cap);
    int fd = dv_open("/etc/devios/clock.conf", O_RDONLY, 0);
    char b[1024];
    long n = fd >= 0 ? dv_read(fd, b, sizeof b - 1) : -1;
    if (fd >= 0) dv_close(fd);
    if (n <= 0) return;
    b[n] = 0;
    for (char *p = b; p && *p; ) {
        if (!strncmp(p, "ntp=", 4) && p[4] && p[4] != '\n') {
            int k = 0;
            while (k < cap - 1 && p[4 + k] && p[4 + k] != '\n') { srv[k] = p[4 + k]; k++; }
            srv[k] = 0;
            return;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
}

struct answer { int64_t off, delay; uint32_t ip; int stratum; };
static int ask(const char *server, int ms, struct answer *a)
{
    uint32_t ip = 0;
    uint64_t end = now_us() + (uint64_t)ms * 1000;
    int rc = -ETIMEDOUT;
    if (parse_ip(server, &ip)) {
        int n = dns_query(server, dns_server(), 12);
        ip = 0;
        for (int i = 0; i < n && !ip; i++) if (rrs[i].type == 1) ip = rrs[i].a;
        if (!ip) return -EHOSTUNREACH;
    }
    int fd = dv_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return fd;
    for (int tries = 0; tries < 4 && rc && now_us() < end; tries++) {
        uint8_t q[48], r[256];
        memset(q, 0, sizeof q);
        q[0] = 0x23;                                    /* LI 0, version 4, client */
        int64_t t1 = real_us();
        put_be32(q + 40, (uint32_t)(t1 / 1000000 + 2208988800u));
        put_be32(q + 44, (uint32_t)(((uint64_t)(t1 % 1000000) << 32) / 1000000));
        if (sys_sendto(fd, q, 48, ip, 123) < 0) { rc = -ENETUNREACH; break; }
        if (wait_in(fd, 2000) <= 0) continue;
        long l = sys_recvfrom(fd, r, sizeof r, 0);
        int64_t t4 = real_us();
        if (l < 48 || (r[0] & 7) != 4 || (r[0] >> 6) == 3 || !r[1] || r[1] > 15 || memcmp(r + 24, q + 40, 8)) continue;
        int64_t t2 = stamp_us(r + 32), t3 = stamp_us(r + 40);
        a->off = ((t2 - t1) + (t3 - t4)) / 2;
        a->delay = (t4 - t1) - (t3 - t2);
        a->ip = ip; a->stratum = r[1];
        rc = 0;
    }
    dv_close(fd);
    return rc;
}

int main(int argc, char **argv)
{
    char server[64], when[32], ip[16];
    struct clock_tm tm;
    struct answer a;
    int rc, i = 1;
    ntp_default(server, sizeof server);
    if (argc > 1 && !strcmp(argv[1], "-q")) {
        if (argc > 2 && *argv[2]) strlcpy(server, argv[2], sizeof server);
        rc = ask(server, argc > 3 ? (int)kstrtol(argv[3], 0, 10) : 8000, &a);
        if (rc) return -rc;
        out("%ld %ld %u %d %s\n", (long)a.off, (long)a.delay, a.ip, a.stratum, server);
        oflush();
        return 0;
    }
    if (argc > 1 && strchr(argv[1], '/')) i = 2;        /* the script's path */
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--help")) { out("ntpdate [server]\n"); oflush(); return 0; }
        if (argv[i][0] != '-') strlcpy(server, argv[i], sizeof server);
    }
    rc = ask(server, 8000, &a);
    if (!rc) {
        int64_t t = real_us() + a.off, ts[2] = { t / 1000000, t % 1000000 * 1000 };
        long e = dv_syscall(NR_clock_settime, 0, (long)ts, 0, 0, 0, 0);
        rc = e < 0 ? (int)e : 0;
    }
    clock_localtime(clock_time(), &tm);
    clock_strftime(when, sizeof when, "%e %b %H:%M:%S", &tm);
    if (rc) out("%s ntpdate: no server suitable for synchronization found (%s)\n", when, kstrerror(rc));
    else {
        uint64_t ao = (uint64_t)(a.off < 0 ? -a.off : a.off) / 1000;
        out("%s ntpdate: step time server %s (%s) offset %s%lu.%03lu sec\n", when, server, ipstr(a.ip, ip), a.off < 0 ? "-" : "+",
            (unsigned long)(ao / 1000), (unsigned long)(ao % 1000));
    }
    oflush();
    return rc != 0;
}
