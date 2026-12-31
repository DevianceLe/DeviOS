/* dvnet.c -- the network commands as one ring-3 program,
 * /usr/bin/dvnet: ip, ifconfig, ping, host, nslookup, ntpdate, ss, netstat.
 * They were kernel built-ins (kernel/net_cmd.c) with the same output; now
 * they use what any Linux program has (dvnet.h lists it): the interface
 * ioctls, /proc/net, ICMP sockets, UDP sockets for DNS and NTP,
 * clock_settime, plus the device-private ioctls for DHCP, link speed and the
 * driver.  /usr/bin/<command> is a two-line "#!/usr/bin/dvnet" script
 * (user/net/cmd-stub), so dvnet runs the command its script is named after
 * (or the one argv[0] names, or `dvnet COMMAND ...`).
 *
 * windscribe: `vpn` (net.ko's /proc/vpn: VPN interfaces, rules, routes, the kill switch; also openvpn's --up script) and `resolvconf` (what VPN
 * programs and their scripts call to set name servers: a VPN interface's go to /proc/vpn, the rest is nothing to do).
 * `ip` hands over to iproute2's /sbin/ip when it is installed (apk add iproute2): that one speaks netlink, which knows
 * routes, rules and VPN interfaces; `ip addr dhcp` stays ours.
 *
 * Built like the other ring-3 programs: kernel/klib.c and kernel/clock.c's
 * ring-3 half with user/libdvsys (mk/bootcheck.mk, build.dv step net). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "clock.h"
#include "dvsys.h"
#include "dvnet.h"
#include "debug.h"
#include "vfs.h"

uint64_t dvsys_real_ms(void);    /* libdvsys: the wall clock in ms */

#define NR_ioctl 16
#define NR_sendto 44
#define NR_recvfrom 45
#define NR_rt_sigaction 13
#define NR_clock_settime 227
#define AF_INET 2
#define SOCK_DGRAM 2
#define SOCK_RAW 3
#define O_RDONLY 0
#define SIOCGIFNAME 0x8910
#define SIOCGIFFLAGS 0x8913
#define SIOCSIFFLAGS 0x8914

/* ------------------------------------------------------------ output */
static char obuf[4096];
static int olen;
static void oflush(void)
{
    if (olen) dv_write(1, obuf, (size_t)olen);
    olen = 0;
}
static void out(const char *fmt, ...)
{
    char b[512];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (olen + n > (int)sizeof obuf) oflush();
    memcpy(obuf + olen, b, (size_t)n);
    olen += n;
    if (memchr(b, '\n', (size_t)n) && olen > 2048) oflush();
}

/* ------------------------------------------------------------ helpers */
static const char *ipstr(uint32_t ip, char *b)
{
    ksnprintf(b, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return b;
}
static int parse_ip(const char *s, uint32_t *ip)
{
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        if (!k_isdigit(*s)) return -1;
        long x = 0;
        while (k_isdigit(*s)) { x = x * 10 + (*s++ - '0'); if (x > 255) return -1; }
        v = v << 8 | (uint32_t)x;
        if (k < 3 && *s++ != '.') return -1;
    }
    if (*s) return -1;
    *ip = v;
    return 0;
}
static int prefix(uint32_t m) { int p = 0; while (m & 0x80000000u) { p++; m <<= 1; } return p; }
static const char *macstr(const uint8_t *m, char *b)
{
    ksnprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}
static void sin_put(uint8_t *a, uint32_t ip, uint16_t port)       /* struct sockaddr_in */
{
    memset(a, 0, 16);
    a[0] = AF_INET;
    put_be16(a + 2, port);
    put_be32(a + 4, ip);
}
static long sys_sendto(int fd, const void *b, size_t n, uint32_t ip, uint16_t port)
{
    uint8_t a[16];
    sin_put(a, ip, port);
    return dv_syscall(NR_sendto, fd, (long)b, (long)n, 0, (long)a, 16);
}
static long sys_recvfrom(int fd, void *b, size_t n, uint32_t *from)
{
    uint8_t a[16];
    uint32_t al = 16;
    memset(a, 0, sizeof a);
    long r = dv_syscall(NR_recvfrom, fd, (long)b, (long)n, 0, (long)a, (long)&al);
    if (r >= 0 && from) *from = get_be32(a + 4);
    return r;
}
static int wait_in(int fd, int ms)
{
    struct dv_pollfd p;
    p.fd = fd; p.events = 1; p.revents = 0;
    return dv_poll(&p, 1, ms);
}
static uint64_t now_us(void) { return dv_mono_ns() / 1000; }

/* Ctrl-C: ping prints its statistics before it ends */
__asm__(".globl dvnet_restorer\ndvnet_restorer:\n\tmovl $15, %eax\n\tsyscall\n");
void dvnet_restorer(void);
static volatile int got_int;
static void on_int(int sig) { (void)sig; got_int = 1; }
static void catch_int(void)
{
    uint64_t sa[4];
    sa[0] = (uint64_t)(uintptr_t)on_int;
    sa[1] = 0x04000000u;                            /* SA_RESTORER, no SA_RESTART: poll ends with EINTR */
    sa[2] = (uint64_t)(uintptr_t)dvnet_restorer;
    sa[3] = 0;
    dv_syscall(NR_rt_sigaction, 2, (long)sa, 0, 8, 0, 0);
}

/* ------------------------------------------------------------ interfaces */
static int ctl_fd = -1;
static int ctl(void)
{
    if (ctl_fd < 0) ctl_fd = dv_socket(AF_INET, SOCK_DGRAM, 0);
    return ctl_fd;
}
static int ifreq_call(uint32_t req, uint8_t *r) { return (int)dv_syscall(NR_ioctl, ctl(), req, (long)r, 0, 0, 0); }
/* the idx-th interface (0 based): 0 and its info, or < 0 past the last */
static int if_get(int idx, struct dvnet_ifinfo *f)
{
    uint8_t r[40];
    memset(r, 0, sizeof r);
    put_le32(r + 16, (uint32_t)(idx + 1));
    if (ifreq_call(SIOCGIFNAME, r) < 0) return -ENODEV;
    char name[17];
    memcpy(name, r, 16);
    name[16] = 0;
    memset(r, 0, sizeof r);
    strlcpy((char *)r, name, 16);
    memset(f, 0, sizeof *f);
    put_le64(r + 16, (uint64_t)(uintptr_t)f);
    int e = ifreq_call(DVNET_SIOC_INFO, r);
    if (e < 0) { memset(f, 0, sizeof *f); strlcpy(f->name, name, sizeof f->name); }
    return 0;
}
static int if_find(const char *name, struct dvnet_ifinfo *f)
{
    for (int i = 0; if_get(i, f) == 0; i++) if (!strcmp(f->name, name)) return i;
    out("Device \"%s\" does not exist.\n", name);
    return -1;
}
static int if_up(const char *name, int up)
{
    uint8_t r[40];
    memset(r, 0, sizeof r);
    strlcpy((char *)r, name, 16);
    if (ifreq_call(SIOCGIFFLAGS, r) < 0) return -1;
    if (up) r[16] |= 1; else r[16] &= (uint8_t)~1;
    return ifreq_call(SIOCSIFFLAGS, r) < 0 ? -1 : 0;
}
static int if_dhcp(const char *name)
{
    uint8_t r[40];
    memset(r, 0, sizeof r);
    strlcpy((char *)r, name, 16);
    return ifreq_call(DVNET_SIOC_DHCP, r) < 0 ? -1 : 0;
}
static int if_static(const char *name, uint32_t ip, uint32_t mask)
{
    uint8_t r[40];
    memset(r, 0, sizeof r);
    strlcpy((char *)r, name, 16);
    put_le32(r + 16, ip); put_le32(r + 20, mask);
    return ifreq_call(DVNET_SIOC_STATIC, r) < 0 ? -1 : 0;
}

/* ------------------------------------------------------------------ ip */
static void show_link(int i, struct dvnet_ifinfo *f)
{
    char m[18];
    int up = f->admin_up;
    out("%d: %s: <BROADCAST,MULTICAST%s%s> mtu 1500 state %s qlen 1000\n", i + 1, f->name, up ? ",UP" : "",
        up && f->link_up ? ",LOWER_UP" : "", !up ? "DOWN" : f->link_up ? "UP" : "DOWN");
    out("    link/ether %s brd ff:ff:ff:ff:ff:ff\n", macstr(f->mac, m));
}
#define NR_execve 59
#define VPN_FILE "/proc/vpn"
static int vpn_write(const char *line)
{
    int fd = dv_open(VPN_FILE, 1, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, line, strlen(line));
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}
/* vpn [kill on [lan] [ADDR[/BITS] ...] | kill off | dns IFNAME ADDR [ADDR] | dns IFNAME -] */
/* openvpn's --up script (script_type=up): the name servers it was given (foreign_option_N "dhcp-option DNS A") for its interface */
static int vpn_openvpn_up(void)
{
    const char *dev = dv_getenv("dev");
    char line[96], ns[2][16];
    int got = 0;
    for (int i = 1; i <= 32 && got < 2 && dev; i++) {
        char k[24];
        ksnprintf(k, sizeof k, "foreign_option_%d", i);
        const char *v = dv_getenv(k);
        if (!v) break;
        if (strncmp(v, "dhcp-option DNS ", 16)) continue;
        uint32_t a;
        if (strlen(v + 16) < 16 && parse_ip(v + 16, &a) == 0) strlcpy(ns[got++], v + 16, sizeof ns[0]);
    }
    if (!got || strlen(dev) > 15) return 0;
    ksnprintf(line, sizeof line, "dns %s %s%s%s\n", dev, ns[0], got > 1 ? " " : "", got > 1 ? ns[1] : "");
    vpn_write(line);
    return 0;                                            /* never stop openvpn over this */
}
static int vpn_main(int argc, char **argv)
{
    const char *st = dv_getenv("script_type");
    if (st && !strcmp(st, "up")) return vpn_openvpn_up();
    if (argc < 2) {
        int fd = dv_open(VPN_FILE, 0, 0);
        if (fd < 0) { out("vpn: this DeviOS has no VPN interfaces yet (net.ko is older)\n"); return 1; }
        char b[2048];
        long n;
        oflush();
        while ((n = dv_read(fd, b, sizeof b)) > 0) dv_write(1, b, (size_t)n);
        dv_close(fd);
        return 0;
    }
    char line[512];
    int l = 0;
    for (int i = 1; i < argc && l < (int)sizeof line - 2; i++) l += ksnprintf(line + l, sizeof line - (size_t)l, "%s%s", i > 1 ? " " : "", argv[i]);
    line[l++] = '\n';
    line[l] = 0;
    int r = vpn_write(line);
    if (r) { out("vpn: %s\n", r == -ENODEV ? "no VPN interface of that name" : "not taken (see vpn --help)"); return 1; }
    return 0;
}
/* resolvconf -a IFACE[.PROTO] [-m N] [-x] < "nameserver A" lines;  resolvconf -d IFACE [-f];  -u, -l, the rest: 0 */
static int resolvconf_main(int argc, char **argv)
{
    const char *ifn = 0;
    int add = 0, del = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-a") && i + 1 < argc) { add = 1; ifn = argv[++i]; }
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) { del = 1; ifn = argv[++i]; }
        else if (!strcmp(argv[i], "-l")) {
            int fd = dv_open("/etc/resolv.conf", 0, 0);
            char b[1024];
            long n;
            oflush();
            while (fd >= 0 && (n = dv_read(fd, b, sizeof b)) > 0) dv_write(1, b, (size_t)n);
            if (fd >= 0) dv_close(fd);
            return 0;
        }
    }
    if (!ifn) return 0;
    char name[16];
    int k = 0;
    if (!strncmp(ifn, "tun.", 4)) ifn += 4;              /* wg-quick's "tun.wg0"; openvpn's "tun0.openvpn" */
    while (ifn[k] && ifn[k] != '.' && k < 15) { name[k] = ifn[k]; k++; }
    name[k] = 0;
    char line[96];
    if (del) {
        ksnprintf(line, sizeof line, "dns %s -\n", name);
        vpn_write(line);
        return 0;
    }
    if (!add) return 0;
    char in[4096], ns[2][16];
    int n = 0, got = 0;
    long r;
    while (n < (int)sizeof in - 1 && (r = dv_read(0, in + n, sizeof in - 1 - (size_t)n)) > 0) n += (int)r;
    in[n] = 0;
    for (char *p = in; p && *p && got < 2; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "nameserver", 10) || (p[10] != ' ' && p[10] != '\t')) continue;
        p += 10;
        while (*p == ' ' || *p == '\t') p++;
        int j = 0;
        while (j < 15 && ((p[j] >= '0' && p[j] <= '9') || p[j] == '.')) { ns[got][j] = p[j]; j++; }
        ns[got][j] = 0;
        if (j && (p[j] == 0 || p[j] == '\n' || p[j] == ' ' || p[j] == '\t' || p[j] == '\r')) got++;    /* IPv6 servers: left out */
    }
    if (!got) return 0;
    ksnprintf(line, sizeof line, "dns %s %s%s%s\n", name, ns[0], got > 1 ? " " : "", got > 1 ? ns[1] : "");
    vpn_write(line);                                     /* not a VPN interface: nothing to do, as on a system without resolvconf */
    return 0;
}

static int ip_main(int argc, char **argv)
{
    static const char *const full[] = { "/sbin/ip", "/usr/sbin/ip", "/usr/alpine/bin/ip" };   /* wg-laptop: DeviOS's apk puts it beside ours */
    /* iproute2 is Alpine's (musl): it never needs another program's libraries.  Windscribe's helper runs with
     * LD_LIBRARY_PATH=/opt/windscribe/lib, where Debian's libzstd.so.1 is: musl's loader took that one, could not relocate it
     * (__fprintf_chk), and every `ip` of the helper ended with 127 (no address, routes or gateway for its tunnels). */
    static char *env[64];
    int ne = 0;
    for (char **e = dv_environ; e && *e && ne < 63; e++)
        if (strncmp(*e, "LD_LIBRARY_PATH=", 16) && strncmp(*e, "LD_PRELOAD=", 11)) env[ne++] = *e;
    env[ne] = 0;
    if (!(argc > 2 && !strcmp(argv[2], "dhcp")))       /* windscribe: iproute2, when installed, does all the rest */
        for (unsigned i = 0; i < sizeof full / sizeof full[0]; i++) {
            int fd = dv_open(full[i], 0, 0);
            if (fd < 0) continue;
            char m[4] = { 0 };
            long r = dv_read(fd, m, 4);
            dv_close(fd);
            if (r != 4 || memcmp(m, "\177ELF", 4)) continue;     /* a program, not a script that comes back here */
            oflush();
            argv[0] = (char *)full[i];
            dv_syscall(NR_execve, (long)full[i], (long)argv, (long)env, 0, 0, 0);
        }
    int fam = 0, one = 0;                                /* iproute2's options before the object: -4, -6, -o; the rest taken and ignored */
    while (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
        const char *o = argv[1];
        if (!strcmp(o, "-4")) fam = 4;
        else if (!strcmp(o, "-6")) fam = 6;
        else if (!strcmp(o, "-o") || !strcmp(o, "-oneline")) one = 1;
        for (int k = 1; k < argc - 1; k++) argv[k] = argv[k + 1];
        argc--;
    }
    const char *obj = argc > 1 ? argv[1] : "addr";
    const char *verb = argc > 2 ? argv[2] : "show";
    struct dvnet_ifinfo f;
    char a[16], b[16];
    int addr = !strncmp(obj, "a", 1), link = !strncmp(obj, "l", 1), route = !strncmp(obj, "r", 1);
    if (!addr && !link && !route) { out("Usage: ip addr|link|route [show]\n"); return 1; }
    if (link && !strcmp(verb, "set")) {
        if (argc < 5 || if_find(argv[3], &f) < 0) return 1;
        return if_up(argv[3], !strcmp(argv[4], "up")) ? 1 : 0;
    }
    if (addr && (!strcmp(verb, "add") || !strcmp(verb, "dhcp"))) {
        const char *dev = argc > 3 ? argv[argc - 1] : "eth0";
        if (if_find(dev, &f) < 0) return 1;
        if (!strcmp(verb, "dhcp")) return if_dhcp(dev) ? 1 : 0;
        char tmp[24];
        strlcpy(tmp, argc > 3 ? argv[3] : "", sizeof tmp);
        char *sl = strchr(tmp, '/');
        long pfx = 24;
        if (sl) { *sl = 0; pfx = kstrtol(sl + 1, 0, 10); }
        uint32_t ip;
        if (parse_ip(tmp, &ip) || pfx < 1 || pfx > 30) {
            out("Error: an inet address is expected rather than \"%s\".\n", argc > 3 ? argv[3] : "");
            return 1;
        }
        return if_static(dev, ip, 0xFFFFFFFFu << (32 - pfx)) ? 1 : 0;
    }
    if (strcmp(verb, "show") && strcmp(verb, "list") && strcmp(verb, "ls")) {
        out("Command \"%s\" is unknown, try \"ip help\".\n", verb);
        return 1;
    }
    for (int i = 0; if_get(i, &f) == 0; i++) {
        if (route) {
            if (!f.configured || !f.admin_up) continue;
            const char *pr = f.dhcp_state == DVNET_DHCP_BOUND ? "proto dhcp " : "";
            if (f.gateway) out("default via %s dev %s %ssrc %s metric %d\n", ipstr(f.gateway, a), f.name, pr, ipstr(f.addr, b), 100 + i);
            out("%s/%d dev %s proto kernel scope link src %s\n", ipstr(f.addr & f.netmask, a), prefix(f.netmask), f.name, ipstr(f.addr, b));
            continue;
        }
        if (fam == 6 && addr) continue;                 /* no IPv6 addresses */
        if (addr && one) {                               /* "N: dev    inet A/P brd B scope global dev\       valid_lft ..." */
            if (!f.configured) continue;
            out("%d: %s    inet %s/%d brd %s scope global %s%s\\       valid_lft forever preferred_lft forever\n", i + 1, f.name,
                ipstr(f.addr, a), prefix(f.netmask), ipstr(f.addr | ~f.netmask, b), f.dhcp_state == DVNET_DHCP_BOUND ? "dynamic " : "", f.name);
            continue;
        }
        if (fam == 4 && addr && !f.configured) continue;
        show_link(i, &f);
        if (!addr || !f.configured) continue;
        out("    inet %s/%d brd %s scope global %s%s\n", ipstr(f.addr, a), prefix(f.netmask), ipstr(f.addr | ~f.netmask, b),
            f.dhcp_state == DVNET_DHCP_BOUND ? "dynamic " : "", f.name);
        if (f.dhcp_state == DVNET_DHCP_BOUND) out("       valid_lft %usec preferred_lft %usec\n", f.lease_left_s, f.lease_left_s);
        else out("       valid_lft forever preferred_lft forever\n");
    }
    return 0;
}

/* ------------------------------------------------------------ ifconfig */
static void human(uint64_t v, char *b)
{
    static const char *u[] = { "B", "KB", "MB", "GB" };
    int k = 0;
    uint64_t x = v * 10;
    while (x >= 10000 && k < 3) { x /= 1000; k++; }
    ksnprintf(b, 16, "%lu.%lu %s", (unsigned long)(x / 10), (unsigned long)(x % 10), u[k]);
}
static int ifconfig_main(int argc, char **argv)
{
    struct dvnet_ifinfo f;
    char a[16], b[16], c[16], m[18];
    if (argc > 2) {
        if (if_find(argv[1], &f) < 0) return 1;
        if (!strcmp(argv[2], "up") || !strcmp(argv[2], "down")) return if_up(argv[1], argv[2][0] == 'u') ? 1 : 0;
        uint32_t ip, mask = 0xFFFFFF00u;
        if (parse_ip(argv[2], &ip)) { out("ifconfig: %s: host name lookup failure\n", argv[2]); return 1; }
        if (argc > 4 && !strcmp(argv[3], "netmask") && parse_ip(argv[4], &mask)) { out("ifconfig: bad netmask\n"); return 1; }
        return if_static(argv[1], ip, mask) ? 1 : 0;
    }
    char why[1024];
    int wf = dv_open("/proc/netwhy", O_RDONLY, 0);          /* what an interface that does not work waits for */
    long wn = wf >= 0 ? dv_read(wf, why, sizeof why - 1) : 0;
    if (wf >= 0) dv_close(wf);
    why[wn > 0 ? wn : 0] = 0;
    for (int i = 0; if_get(i, &f) == 0; i++) {
        if (argc == 2 && strcmp(argv[1], f.name) && strcmp(argv[1], "-a")) continue;
        int up = f.admin_up, run = up && f.link_up;
        out("%s: flags=%d<%sBROADCAST%s,MULTICAST>  mtu 1500\n", f.name, 4098 + up + (run ? 64 : 0), up ? "UP," : "", run ? ",RUNNING" : "");
        if (f.configured)
            out("        inet %s  netmask %s  broadcast %s\n", ipstr(f.addr, a), ipstr(f.netmask, b), ipstr(f.addr | ~f.netmask, c));
        out("        ether %s  txqueuelen 1000  (Ethernet)\n", macstr(f.mac, m));
        human(f.rx_bytes, a);
        out("        RX packets %lu  bytes %lu (%s)\n", (unsigned long)f.rx_packets, (unsigned long)f.rx_bytes, a);
        out("        RX errors 0  dropped %lu  overruns 0  frame 0\n", (unsigned long)f.rx_dropped);
        human(f.tx_bytes, a);
        out("        TX packets %lu  bytes %lu (%s)\n", (unsigned long)f.tx_packets, (unsigned long)f.tx_bytes, a);
        out("        TX errors %lu  dropped 0 overruns 0  carrier 0  collisions 0\n", (unsigned long)f.tx_errors);
        if (f.link_up) out("        link %d Mb/s %s duplex, driver %s (%04x:%04x)\n", f.mbps, f.full_duplex ? "full" : "half",
                           f.driver, f.pci_vendor, f.pci_device);
        size_t nl = strlen(f.name);
        for (char *l = why; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
            char *e = strchr(l, '\n');
            if (!strncmp(l, f.name, nl) && l[nl] == ':' && strncmp(l + nl, ": works", 7)) out("        NOT WORKING%.*s\n", (int)((e ? e : l + strlen(l)) - l - (long)nl), l + nl);
        }
        out("\n");
    }
    return 0;
}

/* ------------------------------------------------------------ DNS (UDP) */
struct rr { char name[128]; int type; uint32_t a; char cname[128]; };
static struct rr rrs[12];

static uint32_t dns_server(void)
{
    int fd = dv_open("/etc/resolv.conf", O_RDONLY, 0);
    char b[1024];
    long n = fd >= 0 ? dv_read(fd, b, sizeof b - 1) : -1;
    if (fd >= 0) dv_close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    for (char *p = b; p && *p; ) {
        if (!strncmp(p, "nameserver", 10)) {
            char *q = p + 10, ip[20];
            while (*q == ' ' || *q == '\t') q++;
            int k = 0;
            while (k < 19 && (k_isdigit(q[k]) || q[k] == '.')) { ip[k] = q[k]; k++; }
            ip[k] = 0;
            uint32_t v;
            if (!parse_ip(ip, &v)) return v;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    return 0;
}
/* a (possibly compressed) name at off into out; returns the offset after it, or -1 */
static int dns_name(const uint8_t *m, int len, int off, char *o, int cap)
{
    int end = -1, hops = 0, n = 0;
    o[0] = 0;
    while (off < len) {
        int l = m[off];
        if (!l) { if (end < 0) end = off + 1; break; }
        if ((l & 0xC0) == 0xC0) {
            if (off + 1 >= len || ++hops > 16) return -1;
            if (end < 0) end = off + 2;
            off = (l & 0x3F) << 8 | m[off + 1];
            continue;
        }
        if (off + 1 + l > len) return -1;
        if (n && n < cap - 1) o[n++] = '.';
        for (int i = 0; i < l && n < cap - 1; i++) o[n++] = (char)m[off + 1 + i];
        o[n] = 0;
        off += 1 + l;
    }
    return end;
}
/* A records (and the CNAMEs on the way) of name; the count, -ENOENT, -ETIMEDOUT */
static int dns_query(const char *name, uint32_t server, int max)
{
    if (!server) return -ETIMEDOUT;
    uint8_t q[300], r[1500];
    uint16_t id = (uint16_t)(now_us() ^ (uint64_t)dv_getpid() << 7);
    memset(q, 0, 12);
    put_be16(q, id); q[2] = 1; q[5] = 1;               /* RD, QDCOUNT 1 */
    int n = 12;
    for (const char *p = name; *p && n < 280; ) {
        const char *e = strchr(p, '.');
        int l = e ? (int)(e - p) : (int)strlen(p);
        if (l < 1 || l > 63) return -ENOENT;
        q[n++] = (uint8_t)l;
        memcpy(q + n, p, (size_t)l);
        n += l;
        p += l + (e ? 1 : 0);
    }
    q[n++] = 0;
    put_be16(q + n, 1); put_be16(q + n + 2, 1); n += 4;  /* A, IN */
    int fd = dv_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return fd;
    int rc = -ETIMEDOUT;
    for (int tries = 0; tries < 3 && rc == -ETIMEDOUT; tries++) {
        if (sys_sendto(fd, q, (size_t)n, server, 53) < 0) break;
        uint64_t t0 = now_us();
        while (now_us() - t0 < 2500000) {
            int w = wait_in(fd, 2500 - (int)((now_us() - t0) / 1000));
            if (w <= 0) break;
            long l = sys_recvfrom(fd, r, sizeof r, 0);
            if (l < 12 || get_be16(r) != id || !(r[2] & 0x80)) continue;
            if ((r[3] & 15) == 3) { rc = -ENOENT; break; }
            if ((r[3] & 15) != 0) { rc = -EIO; break; }
            int qd = get_be16(r + 4), an = get_be16(r + 6), off = 12, k = 0;
            char tmp[128];
            for (int i = 0; i < qd && off > 0; i++) { off = dns_name(r, (int)l, off, tmp, sizeof tmp); if (off > 0) off += 4; }
            for (int i = 0; i < an && off > 0 && off + 10 <= l && k < max; i++) {
                off = dns_name(r, (int)l, off, rrs[k].name, sizeof rrs[k].name);
                if (off < 0 || off + 10 > l) break;
                int type = get_be16(r + off), dl = get_be16(r + off + 8);
                off += 10;
                if (off + dl > l) break;
                rrs[k].type = type;
                if (type == 1 && dl == 4) { rrs[k].a = get_be32(r + off); k++; }
                else if (type == 5 && dns_name(r, (int)l, off, rrs[k].cname, sizeof rrs[k].cname) > 0) k++;
                off += dl;
            }
            rc = k ? k : -ENOENT;
            break;
        }
    }
    dv_close(fd);
    return rc;
}
/* a host name or dotted address to an IPv4 address; prints the error */
static int resolve(const char *prog, const char *host, uint32_t *a)
{
    if (!parse_ip(host, a)) return 0;
    int n = dns_query(host, dns_server(), 12);
    for (int i = 0; i < n; i++) if (rrs[i].type == 1) { *a = rrs[i].a; return 0; }
    out("%s: %s: %s\n", prog, host, n == -ENOENT || n >= 0 ? "Name or service not known" : "Temporary failure in name resolution");
    return -1;
}

/* ---------------------------------------------------------- host, nslookup */
static int dns_cmd(int argc, char **argv, int ns)
{
    const char *name = 0;
    for (int i = 1; i < argc; i++) if (argv[i][0] != '-') { name = argv[i]; break; }
    if (!name) { out(ns ? "Usage: nslookup name\n" : "Usage: host name\n"); return 1; }
    char a[16];
    uint32_t ip, server = dns_server();
    if (ns) out("Server:\t\t%s\nAddress:\t%s#53\n\n", ipstr(server, a), a);
    if (!parse_ip(name, &ip)) {
        out(ns ? "** reverse lookups are not supported\n" : "Host %s not found: reverse lookups are not supported\n", name);
        return 1;
    }
    int n = dns_query(name, server, 12);
    if (n < 0) {
        if (ns) out(n == -ENOENT ? "** server can't find %s: NXDOMAIN\n" : ";; connection timed out; no servers could be reached\n", name);
        else if (n == -ENOENT) out("Host %s not found: 3(NXDOMAIN)\n", name);
        else out(";; connection timed out; no servers could be reached\n");
        return 1;
    }
    if (ns) out("Non-authoritative answer:\n");
    for (int i = 0; i < n; i++) {
        if (rrs[i].type == 5) out(ns ? "%s\tcanonical name = %s.\n" : "%s is an alias for %s.\n", rrs[i].name, rrs[i].cname);
        else if (ns) out("Name:\t%s\nAddress: %s\n", rrs[i].name, ipstr(rrs[i].a, a));
        else out("%s has address %s\n", rrs[i].name, ipstr(rrs[i].a, a));
    }
    if (ns) out("\n");
    return 0;
}

/* ---------------------------------------------------------------- ping */
static uint32_t isqrt(uint64_t v) { uint64_t r = 0; while ((r + 1) * (r + 1) <= v) r++; return (uint32_t)r; }
static void ms3(uint32_t us, char *b) { ksnprintf(b, 16, "%u.%03u", us / 1000, us % 1000); }
static uint16_t csum(const uint8_t *p, int len)
{
    uint32_t s = 0;
    for (int i = 0; i + 1 < len; i += 2) s += (uint32_t)p[i] << 8 | p[i + 1];
    if (len & 1) s += (uint32_t)p[len - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}
static int ping_main(int argc, char **argv)
{
    long count = -1, interval = 1000, wait = 2000;
    const char *host = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) count = kstrtol(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) {      /* seconds, "0.2" allowed */
            const char *s = argv[++i];
            interval = kstrtol(s, 0, 10) * 1000;
            const char *d = strchr(s, '.');
            if (d) for (int k = 100; k && k_isdigit(*++d); k /= 10) interval += (*d - '0') * k;
            if (interval < 200) interval = 200;
        } else if (!strcmp(argv[i], "-W") && i + 1 < argc) wait = kstrtol(argv[++i], 0, 10) * 1000;
        else if (argv[i][0] != '-') host = argv[i];
    }
    if (!host) { out("Usage: ping [-c count] [-i interval] [-W timeout] destination\n"); return 2; }
    uint32_t dst;
    char a[16], t1[16], t2[16], t3[16], t4[16];
    if (resolve("ping", host, &dst)) return 2;
    int fd = dv_socket(AF_INET, SOCK_RAW, 1);
    if (fd < 0) { out("ping: socket: %s\n", kstrerror(fd)); return 2; }
    catch_int();
    out("PING %s (%s) 56(84) bytes of data.\n", host, ipstr(dst, a));
    oflush();
    uint16_t id = (uint16_t)(now_us() >> 4 ^ (uint64_t)dv_getpid());
    uint32_t sent = 0, got = 0, mn = ~0u, mx = 0;
    uint64_t sum = 0, sum2 = 0, t0 = now_us();
    for (uint16_t seq = 1; !got_int && (count < 0 || sent < (uint32_t)count); seq++) {
        uint8_t p[64], r[1500];
        memset(p, 0, sizeof p);
        p[0] = 8; put_be16(p + 4, id); put_be16(p + 6, seq);
        uint64_t ts = now_us();
        put_be64(p + 8, ts);
        for (int i = 16; i < 64; i++) p[i] = (uint8_t)i;
        put_be16(p + 2, csum(p, 64));
        sent++;
        long e = sys_sendto(fd, p, 64, dst, 0);
        int done = 0;
        if (e < 0 && e != -EINTR) { out("From %s icmp_seq=%u Destination Host Unreachable\n", a, seq); done = 1; }
        while (!done && !got_int) {
            int left = (int)(wait - (long)((now_us() - ts) / 1000));
            if (left <= 0 || wait_in(fd, left) <= 0) break;
            uint32_t from = 0;
            long l = sys_recvfrom(fd, r, sizeof r, &from);
            if (l < 28) continue;
            int ihl = (r[0] & 15) * 4;
            const uint8_t *m = r + ihl, *q = m;
            if (l < ihl + 8) continue;
            int unreach = m[0] == 3 || m[0] == 11;
            if (unreach) {
                if (l < ihl + 8 + 28) continue;
                q = m + 8 + (m[8] & 15) * 4;
                if (q + 8 > r + l || q[0] != 8) continue;
            } else if (m[0] != 0) continue;
            if (get_be16(q + 4) != id || get_be16(q + 6) != seq) continue;
            if (unreach) { out("From %s icmp_seq=%u Destination Host Unreachable\n", ipstr(from, t1), seq); break; }
            uint32_t rtt = (uint32_t)(now_us() - ts);
            got++; sum += rtt; sum2 += (uint64_t)rtt * rtt;
            if (rtt < mn) mn = rtt;
            if (rtt > mx) mx = rtt;
            ms3(rtt, t1);
            out("64 bytes from %s: icmp_seq=%u ttl=%u time=%s ms\n", ipstr(from, t2), seq, r[8], t1);
            break;
        }
        oflush();
        if (got_int || (count >= 0 && sent >= (uint32_t)count)) break;
        uint64_t next = ts + (uint64_t)interval * 1000;
        while (!got_int && now_us() < next) dv_sleep_ms((uint32_t)((next - now_us()) / 1000 > 50 ? 50 : (next - now_us()) / 1000 + 1));
    }
    out("\n--- %s ping statistics ---\n", host);
    out("%u packets transmitted, %u received, %u%% packet loss, time %lums\n", sent, got,
        sent ? (sent - got) * 100 / sent : 0, (unsigned long)((now_us() - t0) / 1000));
    if (got) {
        uint64_t avg = sum / got, var = sum2 / got - avg * avg;
        ms3(mn, t1); ms3((uint32_t)avg, t2); ms3(mx, t3); ms3(isqrt(var), t4);
        out("rtt min/avg/max/mdev = %s/%s/%s/%s ms\n", t1, t2, t3, t4);
    }
    dv_close(fd);
    return got ? 0 : 1;
}

/* ------------------------------------------------------------- ntpdate */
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
static int ntpdate_main(int argc, char **argv)
{
    char server[64];
    ntp_default(server, sizeof server);
    for (int i = 1; i < argc; i++) if (argv[i][0] != '-') strlcpy(server, argv[i], sizeof server);
    struct clock_tm tm;
    char when[32];
    uint32_t ip = 0;
    int rc = -ETIMEDOUT;
    int64_t off = 0;
    if (parse_ip(server, &ip)) {
        int n = dns_query(server, dns_server(), 12);
        ip = 0;
        for (int i = 0; i < n && !ip; i++) if (rrs[i].type == 1) ip = rrs[i].a;
    }
    int fd = ip ? dv_socket(AF_INET, SOCK_DGRAM, 0) : -1;
    for (int tries = 0; fd >= 0 && tries < 3 && rc; tries++) {
        uint8_t q[48], r[256];
        memset(q, 0, sizeof q);
        q[0] = 0x23;                                    /* LI 0, version 4, client */
        int64_t t1 = (int64_t)dvsys_real_ms();
        uint64_t m1 = now_us();
        if (sys_sendto(fd, q, 48, ip, 123) < 0) break;
        if (wait_in(fd, 2500) <= 0) continue;
        long l = sys_recvfrom(fd, r, sizeof r, 0);
        if (l < 48 || (r[0] & 7) != 4 || !r[1]) continue;
        int64_t rtt = (int64_t)((now_us() - m1) / 1000);
        int64_t t3 = ((int64_t)get_be32(r + 40) - 2208988800ll) * 1000 + (int64_t)(((uint64_t)get_be32(r + 44) * 1000) >> 32);
        off = t3 + rtt / 2 - (t1 + rtt);                /* the server's time when the answer came, minus ours */
        int64_t ts[2];
        int64_t nowms = (int64_t)dvsys_real_ms() + off;
        ts[0] = nowms / 1000; ts[1] = nowms % 1000 * 1000000;
        long e = dv_syscall(NR_clock_settime, 0, (long)ts, 0, 0, 0, 0);
        rc = e < 0 ? (int)e : 0;
    }
    if (fd >= 0) dv_close(fd);
    clock_localtime(clock_time(), &tm);
    clock_strftime(when, sizeof when, "%e %b %H:%M:%S", &tm);
    if (rc) { out("%s ntpdate: no server suitable for synchronization found (%s)\n", when, kstrerror(rc)); return 1; }
    uint64_t ao = (uint64_t)(off < 0 ? -off : off);
    out("%s ntpdate: step time server %s offset %s%lu.%03lu sec\n", when, server, off < 0 ? "-" : "+",
        (unsigned long)(ao / 1000), (unsigned long)(ao % 1000));
    return 0;
}

/* ----------------------------------------------------------- ss, netstat */
static const char *const ss_st[] = { "UNCONN", "ESTAB", "SYN-SENT", "SYN-RECV", "FIN-WAIT-1", "FIN-WAIT-2", "TIME-WAIT",
                                     "UNCONN", "CLOSE-WAIT", "LAST-ACK", "LISTEN", "CLOSING" };
static const char *const ns_st[] = { "CLOSE", "ESTABLISHED", "SYN_SENT", "SYN_RECV", "FIN_WAIT1", "FIN_WAIT2", "TIME_WAIT",
                                     "CLOSE", "CLOSE_WAIT", "LAST_ACK", "LISTEN", "CLOSING" };
static uint32_t hexv(const char **p, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n && k_isxdigit(**p); i++, (*p)++) {
        char c = **p;
        v = v << 4 | (uint32_t)(k_isdigit(c) ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    return v;
}
static uint32_t le_ip(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); }
static void sockets_file(const char *path, int tcp, int all, int netstat)
{
    static char b[32768];
    int fd = dv_open(path, O_RDONLY, 0);
    long n = 0;
    if (fd >= 0) {
        long r;
        while (n < (long)sizeof b - 1 && (r = dv_read(fd, b + n, sizeof b - 1 - (size_t)n)) > 0) n += r;
        dv_close(fd);
    }
    b[n] = 0;
    char *p = strchr(b, '\n');
    while (p && *++p) {
        const char *q = p;
        while (*q == ' ') q++;
        while (*q && *q != ':') q++;
        if (!*q) break;
        q += 2;
        uint32_t la = le_ip(hexv(&q, 8)); q++;
        uint32_t lp = hexv(&q, 4); q++;
        uint32_t ra = le_ip(hexv(&q, 8)); q++;
        uint32_t rp = hexv(&q, 4); q++;
        uint32_t st = hexv(&q, 2); q++;
        uint32_t txq = hexv(&q, 8); q++;
        uint32_t rxq = hexv(&q, 8);
        p = strchr(p, '\n');
        if (st > 11) st = 7;
        int listening = tcp ? st == 0x0A : !rp;
        if (!all && listening) continue;
        char l[24], r[24], a[16];
        ksnprintf(l, sizeof l, "%s:%u", ipstr(la, a), lp);
        if (rp) ksnprintf(r, sizeof r, "%s:%u", ipstr(ra, a), rp);
        else strlcpy(r, "0.0.0.0:*", sizeof r);
        if (netstat) out("%-5s %6u %6u %-23s %-23s %s\n", tcp ? "tcp" : "udp", rxq, txq, l, r, tcp ? ns_st[st] : "");
        else out("%-5s %-10s %-6u %-6u %21s %22s\n", tcp ? "tcp" : "udp", tcp ? ss_st[st] : "UNCONN", rxq, txq, l, r);
    }
}
static int sockets_cmd(int argc, char **argv, int netstat)
{
    int tcp = 0, udp = 0, all = 0;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-')
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 't') tcp = 1;
                else if (*p == 'u') udp = 1;
                else if (*p == 'a') all = 1;
            }
    if (!tcp && !udp) tcp = udp = 1;
    if (netstat) out("Active Internet connections (%s)\nProto Recv-Q Send-Q Local Address           Foreign Address         State\n",
                     all ? "servers and established" : "w/o servers");
    else out("Netid State      Recv-Q Send-Q   Local Address:Port      Peer Address:Port\n");
    if (tcp) sockets_file("/proc/net/tcp", 1, all, netstat);
    if (udp) sockets_file("/proc/net/udp", 0, all, netstat);
    return 0;
}

/* ------------------------------------------------------------------ main */
static int host_main(int argc, char **argv) { return dns_cmd(argc, argv, 0); }
static int nslookup_main(int argc, char **argv) { return dns_cmd(argc, argv, 1); }
static int ss_main(int argc, char **argv) { return sockets_cmd(argc, argv, 0); }
static int netstat_main(int argc, char **argv) { return sockets_cmd(argc, argv, 1); }

/* wg-laptop: iptables-restore and ip6tables-restore, for wg-quick only.  DeviOS has no netfilter.  For a tunnel that takes all
 * traffic, wg-quick (without nft) feeds two kinds of rules, each with its comment "wg-quick(8) rule for IFACE": in *raw a drop of
 * packets for the VPN interface's address that come by another interface, in *mangle the CONNMARK pair that lets Linux's
 * reverse-path filter see the mark on the answers.  net.ko does the first by itself (an interface takes only packets for its own
 * address: netp_ours), and it has no reverse-path filter, so the second has nothing to do.  Those are taken (exit 0, nothing
 * changes); any other rule refuses the whole input, as there is nobody to keep it. */
static int iptrestore_main(int argc, char **argv)
{
    (void)argc;
    char in[16384];
    int n = 0, rules = 0, other = 0;
    long r;
    while (n < (int)sizeof in - 1 && (r = dv_read(0, in + n, sizeof in - 1 - (size_t)n)) > 0) n += (int)r;
    in[n] = 0;
    if (n == (int)sizeof in - 1) other++;
    for (char *l = in, *nx; l && *l; l = nx) {
        nx = strchr(l, '\n');
        if (nx) *nx++ = 0;
        while (*l == ' ' || *l == '\t') l++;
        size_t k = strlen(l);
        while (k && (l[k - 1] == '\r' || l[k - 1] == ' ')) l[--k] = 0;
        if (!*l || *l == '#' || *l == '*' || !strcmp(l, "COMMIT")) continue;
        if (*l == '-' && strstr(l, "wg-quick(8) rule for ")) rules++;
        else other++;
    }
    if (other || !rules) {
        out("%s: DeviOS has no iptables; only wg-quick's own rules are taken (net.ko does what they do)\n", argv[0]);
        return 1;
    }
    return 0;
}

/* Til we work out the kinks."
 * A computer without network cannot be restarted from outside, so it watches itself: a boot job of net-tools
 * (boot-jobs.d/netguard) starts `dvnet netguard` at every start; without /etc/devios/netguard.conf it ends at once.  Every
 * 10 s one ping to each default gateway (then to the conf's check= addresses); when nothing has answered for after=
 * seconds (180 by default, 60 at least) the computer restarts.  A restart from here doubles the next wait (30 minutes at
 * most), so a router that is down does not restart it every 3 minutes; 30 minutes of network sets the wait back.
 *   /etc/devios/netguard.conf:  after=180      check=192.168.1.1 (up to 4 addresses, optional) */
#define NW_CONF  "/etc/devios/netguard.conf"
#define NW_STATE "/var/lib/devios/netguard.state"
static int nw_ping(int fd, uint32_t dst, uint16_t id, uint16_t seq)
{
    uint8_t p[64], r[1500];
    memset(p, 0, sizeof p);
    p[0] = 8; put_be16(p + 4, id); put_be16(p + 6, seq);
    put_be16(p + 2, csum(p, 64));
    if (sys_sendto(fd, p, 64, dst, 0) < 0) return 0;
    uint64_t t0 = now_us();
    for (;;) {
        int left = 2000 - (int)((now_us() - t0) / 1000);
        if (left <= 0 || wait_in(fd, left) <= 0) return 0;
        uint32_t from = 0;
        long l = sys_recvfrom(fd, r, sizeof r, &from);
        if (l < 28) continue;
        int ihl = (r[0] & 15) * 4;
        if (l < ihl + 8) continue;
        const uint8_t *m = r + ihl;
        if (m[0] == 0 && from == dst && get_be16(m + 4) == id && get_be16(m + 6) == seq) return 1;
    }
}
/* the value after "key=" at the start of a line of t, copied into v ("" without it) */
static const char *nw_val(const char *t, const char *key, char *v, size_t cap)
{
    size_t k = strlen(key);
    v[0] = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, key, k) || l[k] != '=') continue;
        size_t n = 0;
        for (const char *q = l + k + 1; *q && *q != '\n' && n + 1 < cap; q++) v[n++] = *q;
        v[n] = 0;
    }
    return v;
}
static void nw_state(long n)
{
    char b[24];
    int k = ksnprintf(b, sizeof b, "%ld\n", n);
    vfs_write_all(NW_STATE, b, (size_t)k);
}
static int netguard_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(NW_CONF, &d, &len, 4096)) { out("netguard: off (no %s)\n", NW_CONF); return 0; }
    char conf[1024], v[128];
    if (len >= sizeof conf) len = sizeof conf - 1;
    memcpy(conf, d, len);
    conf[len] = 0;
    kmfree(d);
    long after = nw_val(conf, "after", v, sizeof v)[0] ? kstrtol(v, 0, 10) : 180;
    if (after < 60) after = 60;
    uint32_t extra[4];
    int nx = 0;
    nw_val(conf, "check", v, sizeof v);
    for (char *w = v; *w && nx < 4;) {
        while (*w == ' ' || *w == ',') w++;
        char *e = w;
        while (*e && *e != ' ' && *e != ',') e++;
        char c = *e;
        *e = 0;
        if (*w && !parse_ip(w, &extra[nx])) nx++;
        *e = c;
        w = e;
    }
    long n = 0;
    if (!vfs_read_all(NW_STATE, &d, &len, 64)) {
        char b[24];
        size_t m = len < sizeof b - 1 ? len : sizeof b - 1;
        memcpy(b, d, m);
        b[m] = 0;
        kmfree(d);
        n = kstrtol(b, 0, 10);
        if (n < 0 || n > 16) n = 0;
    }
    long limit = after << (n > 5 ? 5 : n);
    if (limit > 1800) limit = after > 1800 ? after : 1800;
    int fd = dv_socket(AF_INET, SOCK_RAW, 1);
    if (fd < 0) { klog(KLOG_WARN, "netguard: no ICMP socket (%s): not watching", kstrerror(fd)); return 1; }
    klog(KLOG_INFO, "netguard: on: the computer restarts after %ld s without an answer from its gateway%s", limit,
         nx ? " or the other addresses it checks" : "");
    uint16_t id = (uint16_t)(now_us() >> 4 ^ (uint64_t)dv_getpid()), seq = 0;
    uint64_t last_ok = now_us(), good_since = 0;
    int down_said = 0;
    for (;;) {
        int ok = 0, gw = 0;
        struct dvnet_ifinfo f;
        for (int i = 0; !ok && if_get(i, &f) == 0; i++)
            if (f.configured && f.admin_up && f.gateway) { gw = 1; ok = nw_ping(fd, f.gateway, id, ++seq); }
        for (int i = 0; !ok && i < nx; i++) ok = nw_ping(fd, extra[i], id, ++seq);
        uint64_t now = now_us();
        long s = (long)((now - last_ok) / 1000000);
        if (ok) {
            if (down_said) klog(KLOG_INFO, "netguard: the network answers again after %ld s", s);
            down_said = 0;
            last_ok = now;
            if (!good_since) good_since = now;
            if (n && now - good_since >= 1800ull * 1000000) { n = 0; nw_state(0); limit = after; }
        } else {
            good_since = 0;
            if (!down_said && s >= 30) {
                down_said = 1;
                klog(KLOG_WARN, "netguard: no answer for %ld s%s; the computer restarts after %ld s", s,
                     gw ? "" : " (no gateway)", limit);
            }
            if (s >= limit) {
                klog(KLOG_WARN, "netguard: no network for %ld s: the computer restarts", s);
                nw_state(n + 1);
                dv_sleep_ms(1500);
                dv_syscall(169, (long)0xfee1deadu, 672274793L, 0x01234567L, 0, 0, 0);   /* reboot(2): the kernel's safe restart */
                return 1;
            }
        }
        dv_sleep_ms(10000);
    }
}

struct cmd { const char *name; int (*main)(int, char **); const char *usage; };
static const struct cmd cmds[] = {
    { "ip", ip_main, "ip addr|link|route [show]\nip link set DEV up|down\nip addr add A.B.C.D/N dev DEV\nip addr dhcp dev DEV\n" },
    { "ifconfig", ifconfig_main, "ifconfig [-a | DEV [up|down | ADDR [netmask MASK]]]\n" },
    { "ping", ping_main, "ping [-c count] [-i seconds] [-W timeout] host\n" },
    { "netguard", netguard_main, "netguard   (a boot job: restarts the computer after a network outage; /etc/devios/netguard.conf turns it on)\n" },
    { "host", host_main, "host name\n" },
    { "nslookup", nslookup_main, "nslookup name\n" },
    { "ntpdate", ntpdate_main, "ntpdate [server]\n" },
    { "ss", ss_main, "ss [-tuna]\n" },
    { "netstat", netstat_main, "netstat [-tuna]\n" },
    { "vpn", vpn_main, "vpn                                    VPN interfaces, rules, routes, kill switch\n"
                       "vpn kill on [lan] [ADDR[/BITS] ...]    only the VPN (and these, and the local networks) out\n"
                       "vpn kill off\nvpn dns IFNAME ADDR [ADDR] | dns IFNAME -\n" },
    { "resolvconf", resolvconf_main, "resolvconf -a IFACE < \"nameserver ADDR\" lines | -d IFACE | -l\n" },
    { "iptables-restore", iptrestore_main, "iptables-restore < RULES   (wg-quick's own rules only: DeviOS has no iptables)\n" },
    { "ip6tables-restore", iptrestore_main, "ip6tables-restore < RULES   (wg-quick's own rules only: DeviOS has no iptables)\n" },
};

static const char *base(const char *p)
{
    const char *b = strrchr(p, '/');
    return b ? b + 1 : p;
}
int main(int argc, char **argv)
{
    /* "#!/usr/bin/dvnet" scripts: argv = dvnet /usr/bin/ping ARGS; argv[0] = ping; dvnet ping ARGS */
    int skip = 0;
    const char *me = argc > 0 ? base(argv[0]) : "dvnet";
    if (!strcmp(me, "dvnet")) {
        if (argc < 2) {
            out("usage: dvnet COMMAND [ARGS] (commands: ip ifconfig ping host nslookup ntpdate ss netstat vpn resolvconf iptables-restore ip6tables-restore)\n");
            oflush();
            return 2;
        }
        skip = 1;
        me = base(argv[1]);
    }
    for (unsigned i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        if (strcmp(me, cmds[i].name)) continue;
        char **av = argv + skip;
        int ac = argc - skip;
        av[0] = (char *)cmds[i].name;
        int rc;
        if (ac > 1 && !strcmp(av[1], "--help")) { out("%s", cmds[i].usage); rc = 0; }
        else rc = cmds[i].main(ac, av);
        oflush();
        return rc;
    }
    out("dvnet: %s: not one of its commands\n", me);
    oflush();
    return 127;
}
