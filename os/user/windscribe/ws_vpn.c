/* ws_vpn.c -- windscribe: dv-windscribe's connection (ws.h).
 *
 * WireGuard: wireguard-go makes the interface (IFF_TUN, linux.ko) and gets the keys, the server and the allowed addresses through its socket (the
 * "UAPI" of wireguard-go, as `wg` speaks it); the address, MTU, routes and rules go by netlink the way wg-quick sets them: for all traffic a table
 * 51820 with the default route through the tunnel, the rule "not fwmark 51820 table 51820" and "table main suppress_prefixlength 0", and the program's
 * own packets carry the mark 51820.  OpenVPN: openvpn does it all itself; its management socket brings the user name and password (never a file) and
 * says when it is up; the name servers it is given come back through `vpn` (dvnet) as its up script.
 * Name servers and the kill switch: /proc/vpn (net.ko).  When the VPN program ends, net.ko takes back what it had set up. */
#include "ws.h"

#define NR_ioctl  16
#define NR_dup2   33
#define NR_socket 41
#define NR_sendto 44
#define NR_recvfrom 45
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_kill   62
#define NR_setsid 112
#define AF_NETLINK 16
#define SOCK_RAW  3
#define NL_ROUTE  0

struct ws_state ws;
static char wg_sock[] = "/var/run/wireguard/" WS_IF ".sock";
static char ov_sock[] = WS_RUN "/openvpn.sock";
static char st_file[] = WS_RUN "/state";

static int exists(const char *p) { struct vfs_stat st; return vfs_stat(p, &st) == 0; }
static void set_why(const char *s) { ui_lock(); strlcpy(ws.why, s, sizeof ws.why); ui_unlock(); }
static void set_state(int s) { ui_lock(); ws.state = s; ui_unlock(); ui_post(ws_changed, 0); }

/* ------------------------------------------------------------ other programs */
static int launch(char *const *av, int own)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return (int)pid;
    int nul = dv_open("/dev/null", 2, 0);
    if (own) dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    if (nul >= 0) for (int i = 0; i < 3; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
    dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
    dv_exit_group(127);
}
static int run_wait(char *const *av)
{
    int st = 0;
    long r, pid = launch(av, 0);
    if (pid < 0) return (int)pid;
    while ((r = dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0)) == -EINTR) { }
    return r < 0 ? (int)r : (st & 127) ? 128 : (st >> 8 & 255);
}
static int alive(int pid)
{
    int st;
    if (pid <= 0) return 0;
    if (dv_syscall(NR_wait4, pid, (long)&st, 1, 0, 0, 0) == pid) return 0;      /* WNOHANG: our child, and it ended */
    return dv_syscall(NR_kill, pid, 0, 0, 0, 0, 0) == 0;
}
int ws_have_programs(void) { return exists(WS_WG_PROG) && exists(WS_OV_PROG); }
void ws_get_programs(void)
{
    static char *const up[] = { "/usr/bin/apk", "update", 0 };
    static char *const add[] = { "/usr/bin/apk", "add", "wireguard-go", "wireguard-tools", "openvpn", "iproute2-minimal", 0 };   /* as the package's apk depends */
    run_wait(up);
    int r = run_wait(add);
    klog(KLOG_INFO, "windscribe: the VPN programs from the catalog: %s", ws_have_programs() ? "there" : "failed");
    set_why(ws_have_programs() ? "" : r ? "The programs could not be fetched. Is the network on?" : "The programs are not complete.");
    ui_post(ws_changed, 0);
}

/* ------------------------------------------------------------ /proc/vpn */
static int vpn_say(const char *line)
{
    int fd = dv_open("/proc/vpn", 1, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, line, strlen(line));
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}
static void ipstr(uint32_t a, char *b) { ksnprintf(b, 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255); }
void ws_kill_set(int on, int lan)
{
    char l[64], a[16];
    ipstr(ws.server, a);
    if (on) ksnprintf(l, sizeof l, "kill on %s%s\n", lan ? "lan " : "", ws.server ? a : "");
    else strlcpy(l, "kill off\n", sizeof l);
    vpn_say(l);
}

/* ------------------------------------------------------------ netlink (linux.ko's ux_netlink.c) */
static uint32_t nl_seq = 1;
static int nl_attr(uint8_t *m, int at, int type, const void *d, int n)
{
    put_le16(m + at, (uint16_t)(4 + n)); put_le16(m + at + 2, (uint16_t)type);
    memcpy(m + at + 4, d, (size_t)n);
    return at + ((4 + n + 3) & ~3);
}
static int nl_u32(uint8_t *m, int at, int type, uint32_t v) { return nl_attr(m, at, type, &v, 4); }
static int nl_ip(uint8_t *m, int at, int type, uint32_t ip) { uint8_t b[4]; put_be32(b, ip); return nl_attr(m, at, type, b, 4); }
/* one request, its answer: 0, -errno; *ifindex from a link's answer */
static int nl_talk(uint8_t *m, int len, int type, int flags, int *ifindex)
{
    int fd = (int)dv_syscall(NR_socket, AF_NETLINK, SOCK_RAW | DV_SOCK_CLOEXEC, NL_ROUTE, 0, 0, 0);
    if (fd < 0) return fd;
    put_le32(m, (uint32_t)len); put_le16(m + 4, (uint16_t)type); put_le16(m + 6, (uint16_t)flags); put_le32(m + 8, nl_seq++); put_le32(m + 12, 0);
    long r = dv_syscall(NR_sendto, fd, (long)m, len, 0, 0, 0);
    uint8_t b[2048];
    int rc = r < 0 ? (int)r : -EIO;
    while (r >= 0) {
        r = dv_syscall(NR_recvfrom, fd, (long)b, sizeof b, 0, 0, 0);
        if (r < 16) { rc = r < 0 ? (int)r : -EIO; break; }
        int t = get_le16(b + 4);
        if (t == 2) { rc = (int)get_le32(b + 16); if (rc || !ifindex) break; continue; }
        if (t == 16 && ifindex && r >= 24) { *ifindex = (int)get_le32(b + 20); rc = 0; break; }
        if (t == 3) break;
    }
    dv_close(fd);
    return rc;
}
static int nl_ifindex(const char *name)
{
    uint8_t m[64];
    memset(m, 0, sizeof m);
    int at = nl_attr(m, 32, 3, name, (int)strlen(name) + 1), idx = 0;           /* IFLA_IFNAME */
    return nl_talk(m, at, 18, 1, &idx) ? -ENODEV : idx;                           /* RTM_GETLINK */
}
static int nl_addr(int idx, uint32_t a, int plen)
{
    uint8_t m[64];
    memset(m, 0, sizeof m);
    m[16] = 2; m[17] = (uint8_t)plen; put_le32(m + 20, (uint32_t)idx);
    int at = nl_ip(m, 24, 2, a);                                                    /* IFA_LOCAL */
    at = nl_ip(m, at, 1, a);                                                        /* IFA_ADDRESS */
    return nl_talk(m, at, 20, 0x605, 0);                                            /* RTM_NEWADDR, CREATE|EXCL|ACK */
}
static int nl_mtu(int idx, int mtu)
{
    uint8_t m[64];
    memset(m, 0, sizeof m);
    put_le32(m + 20, (uint32_t)idx);
    return nl_talk(m, nl_u32(m, 32, 4, (uint32_t)mtu), 16, 5, 0);                   /* RTM_NEWLINK IFLA_MTU */
}
static int nl_route(int idx, uint32_t dst, int plen, uint32_t gw, uint32_t table)
{
    uint8_t m[96];
    memset(m, 0, sizeof m);
    m[16] = 2; m[17] = (uint8_t)plen; m[20] = (uint8_t)(table < 256 ? table : 252); m[21] = 3; m[22] = gw ? 0 : 253; m[23] = 1;
    int at = 28;
    if (plen) at = nl_ip(m, at, 1, dst);                                            /* RTA_DST */
    if (gw) at = nl_ip(m, at, 5, gw);                                               /* RTA_GATEWAY */
    if (idx > 0) at = nl_u32(m, at, 4, (uint32_t)idx);                              /* RTA_OIF */
    at = nl_u32(m, at, 15, table);                                                  /* RTA_TABLE */
    return nl_talk(m, at, 24, 0x605, 0);                                            /* RTM_NEWROUTE */
}
static int nl_rule(uint32_t table, int has_mark, uint32_t mark, int invert, int suppress)
{
    uint8_t m[96];
    memset(m, 0, sizeof m);
    m[16] = 2; m[20] = (uint8_t)(table < 256 ? table : 0); m[23] = 1; m[24] = invert ? 2 : 0;   /* FR_ACT_TO_TBL, FIB_RULE_INVERT */
    int at = nl_u32(m, 28, 15, table);                                              /* FRA_TABLE */
    if (has_mark) at = nl_u32(m, at, 10, mark);                                     /* FRA_FWMARK */
    if (suppress >= 0) at = nl_u32(m, at, 14, (uint32_t)suppress);                  /* FRA_SUPPRESS_PREFIXLEN */
    return nl_talk(m, at, 32, 0x605, 0);                                            /* RTM_NEWRULE */
}

/* ------------------------------------------------------------ the owner's files */
int ws_kind_of(const char *path)
{
    void *d;
    size_t n;
    if (vfs_read_all(path, &d, &n, 256 * 1024) < 0) return 0;
    const char *t = d;
    int k = strstr(t, "[Interface]") && strstr(t, "PrivateKey") ? 'w' : (strstr(t, "\nremote ") || !strncmp(t, "remote ", 7)) && strstr(t, "client") ? 'o' : 0;
    kmfree(d);
    return k;
}
int ws_needs_login(const char *path)
{
    void *d;
    size_t n;
    if (vfs_read_all(path, &d, &n, 256 * 1024) < 0) return 0;
    int need = 0;
    for (char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, "auth-user-pass", 14)) continue;
        char *p = l + 14;
        while (*p == ' ' || *p == '\t') p++;
        need = *p == '\n' || *p == '\r' || *p == 0 || *p == '#';                    /* no file named: it asks */
    }
    kmfree(d);
    return need;
}

/* WireGuard's file: the first [Peer] */
struct wgconf {
    uint8_t priv[32], pub[32], psk[32];
    int has_psk, plen, ndns, nallow, full, mtu, keep, port;
    uint32_t addr, dns[2], allow[16], amask[16];
    char host[128];
};
static int b64(const char *s, uint8_t out[32])
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t v = 0;
    int bits = 0, n = 0;
    for (; *s && *s != '='; s++) {
        const char *p = strchr(a, *s);
        if (!p || !*s) return -EINVAL;
        v = v << 6 | (uint32_t)(p - a);
        bits += 6;
        if (bits >= 8) { bits -= 8; if (n >= 32) return -EINVAL; out[n++] = (uint8_t)(v >> bits); }
    }
    return n == 32 ? 0 : -EINVAL;
}
static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
    return s;
}
static int cidr(char *s, uint32_t *a, int *plen)
{
    char *sl = strchr(s, '/');
    if (sl) *sl = 0;
    if (strchr(s, ':') || net_parse_ip(trim(s), a)) return -1;                     /* IPv6: DeviOS has none, it is left out */
    *plen = sl ? (int)kstrtol(sl + 1, 0, 10) : 32;
    return *plen < 0 || *plen > 32 ? -1 : 0;
}
static int wg_read(const char *path, struct wgconf *c, char *why, size_t wcap)
{
    void *d;
    size_t n;
    memset(c, 0, sizeof *c);
    c->mtu = 1420;
    if (vfs_read_all(path, &d, &n, 64 * 1024) < 0) { strlcpy(why, "The file cannot be read.", wcap); return -1; }
    int sec = 0, peers = 0, ok = 1;
    for (char *l = d, *nx; l && *l && ok; l = nx) {
        nx = strchr(l, '\n');
        if (nx) *nx++ = 0;
        char *h = strchr(l, '#');
        if (h) *h = 0;
        l = trim(l);
        if (!strcmp(l, "[Interface]")) { sec = 1; continue; }
        if (!strcmp(l, "[Peer]")) { sec = ++peers == 1 ? 2 : 3; continue; }
        char *eq = strchr(l, '=');
        if (!eq || sec == 0 || sec == 3) continue;
        *eq = 0;
        char *k = trim(l), *v = trim(eq + 1);
        if (sec == 1 && !strcasecmp(k, "PrivateKey")) ok = !b64(v, c->priv);
        else if (sec == 1 && !strcasecmp(k, "MTU")) c->mtu = (int)kstrtol(v, 0, 10);
        else if (sec == 1 && (!strcasecmp(k, "Address") || !strcasecmp(k, "DNS"))) {
            for (char *p = v, *q; p && *p; p = q) {
                q = strchr(p, ',');
                if (q) *q++ = 0;
                uint32_t a;
                int pl;
                if (cidr(p, &a, &pl)) continue;
                if (*k == 'A' || *k == 'a') { if (!c->addr) { c->addr = a; c->plen = pl; } }
                else if (c->ndns < 2) c->dns[c->ndns++] = a;
            }
        } else if (sec == 2 && !strcasecmp(k, "PublicKey")) ok = !b64(v, c->pub);
        else if (sec == 2 && !strcasecmp(k, "PresharedKey")) ok = c->has_psk = !b64(v, c->psk);
        else if (sec == 2 && !strcasecmp(k, "PersistentKeepalive")) c->keep = (int)kstrtol(v, 0, 10);
        else if (sec == 2 && !strcasecmp(k, "Endpoint")) {
            char *col = strrchr(v, ':');
            if (!col || v[0] == '[') { ok = 0; continue; }
            *col = 0;
            strlcpy(c->host, v, sizeof c->host);
            c->port = (int)kstrtol(col + 1, 0, 10);
        } else if (sec == 2 && !strcasecmp(k, "AllowedIPs")) {
            for (char *p = v, *q; p && *p; p = q) {
                q = strchr(p, ',');
                if (q) *q++ = 0;
                uint32_t a;
                int pl;
                if (cidr(p, &a, &pl) || c->nallow >= 16) continue;
                c->allow[c->nallow] = a;
                c->amask[c->nallow++] = (uint32_t)pl;
                if (!pl) c->full = 1;
            }
        }
    }
    kmfree(d);
    if (!ok) strlcpy(why, "A key in the file is not one WireGuard takes.", wcap);
    else if (!c->addr) strlcpy(why, "The file has no IPv4 address for this computer (Address).", wcap);
    else if (!c->host[0] || c->port <= 0 || c->port > 65535) strlcpy(why, "The file names no server (Endpoint), or one with an IPv6 address.", wcap);
    else if (!c->nallow) strlcpy(why, "The file sends nothing through the tunnel (AllowedIPs).", wcap);
    else return 0;
    return -1;
}

/* wireguard-go's socket: one request, its answer into out */
static int uapi(const char *req, char *out, size_t cap)
{
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    uint8_t sa[110];
    memset(sa, 0, sizeof sa);
    sa[0] = DV_AF_UNIX;
    strlcpy((char *)sa + 2, wg_sock, sizeof sa - 2);
    int r = dv_connect(fd, sa, (uint32_t)(2 + strlen(wg_sock) + 1));
    if (r < 0) { dv_close(fd); return r; }
    dv_write(fd, req, strlen(req));
    size_t n = 0;
    long k;
    while (n < cap - 1 && (k = dv_read(fd, out + n, cap - 1 - n)) > 0) {
        n += (size_t)k;
        out[n] = 0;
        if (n >= 2 && out[n - 1] == '\n' && out[n - 2] == '\n') break;              /* the answer ends with an empty line */
    }
    out[n] = 0;
    dv_close(fd);
    const char *e = strstr(out, "errno=");
    return e ? -(int)kstrtol(e + 6, 0, 10) : 0;
}
static void hex(char *o, const uint8_t *k) { static const char h[] = "0123456789abcdef"; for (int i = 0; i < 32; i++) { o[2 * i] = h[k[i] >> 4]; o[2 * i + 1] = h[k[i] & 15]; } o[64] = 0; }

static void save_state(void)
{
    char b[64];
    int n = ksnprintf(b, sizeof b, "%c %d %u\n", ws.kind, ws.pid, ws.server);
    vfs_write_all(st_file, b, (size_t)n);
}
static void fail(const char *why)
{
    if (ws.pid > 0) { dv_kill(ws.pid, 15); for (int i = 0; i < 30 && alive(ws.pid); i++) dv_sleep_ms(100); }
    vfs_unlink(st_file);
    ui_lock();
    ws.pid = 0;
    strlcpy(ws.why, why, sizeof ws.why);
    ui_unlock();
    klog(KLOG_WARN, "windscribe: no connection (%s)", ws.kind == 'w' ? "WireGuard" : "OpenVPN");
    set_state(WS_OFF);
}

static void wg_connect(const char *path, int kill, int lan)
{
    struct wgconf c;
    char why[200], req[1600], ans[1024], k[65];
    if (wg_read(path, &c, why, sizeof why)) { fail(why); return; }
    uint32_t srv[4];
    if (net_resolve(c.host, srv, 4, 8000) <= 0) { memset(&c, 0, sizeof c); fail("The server's name could not be looked up. Is the network on?"); return; }
    ws.server = srv[0];
    static char *const av[] = { WS_WG_PROG, "-f", WS_IF, 0 };
    ws.pid = launch(av, 1);
    for (int i = 0; i < 60 && !exists(wg_sock) && alive(ws.pid); i++) dv_sleep_ms(100);
    if (!exists(wg_sock)) { memset(&c, 0, sizeof c); fail("WireGuard did not start. Is another VPN on?"); return; }
    save_state();
    set_state(WS_CONNECTING);
    int n = 0;
    hex(k, c.priv);
    n += ksnprintf(req + n, sizeof req - (size_t)n, "set=1\nprivate_key=%s\nfwmark=%d\nreplace_peers=true\n", k, WS_MARK_WG);
    hex(k, c.pub);
    char a[16];
    ipstr(ws.server, a);
    n += ksnprintf(req + n, sizeof req - (size_t)n, "public_key=%s\nendpoint=%s:%d\nreplace_allowed_ips=true\n", k, a, c.port);
    if (c.has_psk) { hex(k, c.psk); n += ksnprintf(req + n, sizeof req - (size_t)n, "preshared_key=%s\n", k); }
    if (c.keep > 0) n += ksnprintf(req + n, sizeof req - (size_t)n, "persistent_keepalive_interval=%d\n", c.keep);
    for (int i = 0; i < c.nallow; i++) { ipstr(c.allow[i], a); n += ksnprintf(req + n, sizeof req - (size_t)n, "allowed_ip=%s/%u\n", a, c.amask[i]); }
    ksnprintf(req + n, sizeof req - (size_t)n, "\n");
    int r = uapi(req, ans, sizeof ans);
    memset(req, 0, sizeof req);
    memset(k, 0, sizeof k);
    memset(&c.priv, 0, sizeof c.priv + sizeof c.pub + sizeof c.psk);
    if (r) { fail("WireGuard did not take the file's keys."); return; }
    int idx = nl_ifindex(WS_IF);
    if (idx <= 0 || nl_addr(idx, c.addr, c.plen) || (c.mtu >= 576 && c.mtu <= 1500 && nl_mtu(idx, c.mtu))) { fail("The VPN interface could not be set up. Is net.ko older than this app?"); return; }
    int bad = 0;
    if (c.full) {                                       /* all traffic: wg-quick's way */
        bad |= nl_route(idx, 0, 0, 0, WS_TABLE);
        bad |= nl_rule(WS_TABLE, 1, WS_MARK_WG, 1, -1);
        bad |= nl_rule(254, 0, 0, 0, 0);
    }
    for (int i = 0; i < c.nallow; i++) if (c.amask[i]) bad |= nl_route(idx, c.allow[i] & (c.amask[i] ? ~0u << (32 - c.amask[i]) : 0), (int)c.amask[i], 0, 254);
    if (bad) { fail("The routes through the VPN could not be set."); return; }
    if (c.ndns) {
        char l[64], d0[16], d1[16];
        ipstr(c.dns[0], d0);
        ipstr(c.dns[1], d1);
        ksnprintf(l, sizeof l, "dns %s %s%s%s\n", WS_IF, d0, c.ndns > 1 ? " " : "", c.ndns > 1 ? d1 : "");
        vpn_say(l);
    }
    if (kill) ws_kill_set(1, lan);
    klog(KLOG_INFO, "windscribe: WireGuard is set up%s", kill ? ", with the kill switch" : "");
}

/* OpenVPN's management socket */
static int ov_fd = -1;
static char ov_in[2048];
static size_t ov_n;
static int ov_open(void)
{
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    uint8_t sa[110];
    memset(sa, 0, sizeof sa);
    sa[0] = DV_AF_UNIX;
    strlcpy((char *)sa + 2, ov_sock, sizeof sa - 2);
    int r = dv_connect(fd, sa, (uint32_t)(2 + strlen(ov_sock) + 1));
    if (r < 0) { dv_close(fd); return r; }
    ov_n = 0;
    return fd;
}
static void ov_say(const char *s) { if (ov_fd >= 0) dv_write(ov_fd, s, strlen(s)); }
static void ov_quote(char *o, size_t cap, const char *s)            /* "..." with \ and " escaped, as the management interface wants */
{
    size_t n = 0;
    o[n++] = '"';
    for (; *s && n + 3 < cap; s++) { if (*s == '"' || *s == '\\') o[n++] = '\\'; o[n++] = *s; }
    o[n++] = '"';
    o[n] = 0;
}
/* one line from openvpn: 1 up, -1 it gave up, 0 nothing yet */
static int ov_line(char *l, const char *user, const char *pass)
{
    if (!strncmp(l, ">PASSWORD:Need 'Auth'", 21) && user) {
        char q[300], m[340];
        ov_quote(q, sizeof q, user);
        ksnprintf(m, sizeof m, "username \"Auth\" %s\n", q);
        ov_say(m);
        ov_quote(q, sizeof q, pass ? pass : "");
        ksnprintf(m, sizeof m, "password \"Auth\" %s\n", q);
        ov_say(m);
        memset(q, 0, sizeof q);
        memset(m, 0, sizeof m);
        return 0;
    }
    if (!strncmp(l, ">PASSWORD:Verification Failed", 29)) { set_why("Windscribe did not take the user name or the password (use the ones its config page shows)."); return -1; }
    if (!strncmp(l, ">HOLD:", 6)) { ov_say("state on\nbytecount 2\nhold release\n"); return 0; }
    if (!strncmp(l, ">BYTECOUNT:", 11)) {
        char *c = strchr(l + 11, ',');
        ui_lock();
        ws.rx = (uint64_t)kstrtoull(l + 11, 0, 10);
        if (c) ws.tx = (uint64_t)kstrtoull(c + 1, 0, 10);
        ui_unlock();
        return 0;
    }
    if (!strncmp(l, ">STATE:", 7)) {                    /* >STATE:time,NAME,detail,local,remote,... */
        char *f[6] = { 0 };
        int k = 0;
        for (char *p = l + 7; p && k < 6; ) { f[k++] = p; p = strchr(p, ','); if (p) *p++ = 0; }
        if (k >= 2 && !strcmp(f[1], "CONNECTED")) {
            uint32_t r = 0;
            if (k >= 5 && f[4]) net_parse_ip(f[4], &r);
            ui_lock(); ws.server = r; ui_unlock();
            return k >= 3 && !strcmp(f[2], "SUCCESS") ? 1 : -1;
        }
        if (k >= 2 && !strcmp(f[1], "RECONNECTING") && ws.state == WS_UP) set_state(WS_CONNECTING);
        if (k >= 2 && !strcmp(f[1], "EXITING")) return -1;
    }
    return 0;
}
static int ov_read(const char *user, const char *pass, int wait_ms)
{
    struct dv_pollfd p = { ov_fd, DV_POLLIN, 0 };
    if (ov_fd < 0 || dv_poll(&p, 1, wait_ms) <= 0) return 0;
    long k = dv_read(ov_fd, ov_in + ov_n, sizeof ov_in - 1 - ov_n);
    if (k <= 0) { dv_close(ov_fd); ov_fd = -1; return -1; }
    ov_n += (size_t)k;
    int res = 0;
    char *nl;
    while ((nl = memchr(ov_in, '\n', ov_n))) {
        *nl = 0;
        if (nl > ov_in && nl[-1] == '\r') nl[-1] = 0;
        int r = ov_line(ov_in, user, pass);
        if (r) res = r;
        size_t used = (size_t)(nl + 1 - ov_in);
        memmove(ov_in, nl + 1, ov_n - used);
        ov_n -= used;
    }
    if (ov_n == sizeof ov_in - 1) ov_n = 0;
    return res;
}
static void ov_connect(const char *path, int kill, int lan, const char *user, const char *pass)
{
    char *av[] = { WS_OV_PROG, "--config", (char *)path, "--dev", WS_IF, "--dev-type", "tun", "--management", ov_sock, "unix", "--management-hold",
                   "--management-query-passwords", "--auth-retry", "none", "--auth-nocache", "--mark", "51821", "--disable-dco", "--script-security", "2",
                   "--up", "/usr/bin/vpn", "--route-delay", "0", 0 };
    vfs_unlink(ov_sock);
    ws.pid = launch(av, 1);
    for (int i = 0; i < 60 && !exists(ov_sock) && alive(ws.pid); i++) dv_sleep_ms(100);
    if (!exists(ov_sock) || (ov_fd = ov_open()) < 0) { fail("OpenVPN did not start. Does it take this file?"); return; }
    save_state();
    set_state(WS_CONNECTING);
    for (int i = 0; i < 600; i++) {                      /* 60 s */
        int r = ov_read(user, pass, 100);
        if (r > 0) break;
        if (r < 0 || !alive(ws.pid)) { fail(ws.why[0] ? ws.why : "OpenVPN could not reach the server."); return; }
        if (i == 599) { fail("OpenVPN could not reach the server in a minute."); return; }
    }
    save_state();
    if (kill) ws_kill_set(1, lan);
    ui_lock(); ws.since_ms = clock_ms(); ui_unlock();
    klog(KLOG_INFO, "windscribe: OpenVPN is up%s", kill ? ", with the kill switch" : "");
    set_state(WS_UP);
}

void ws_connect(const char *path, int kill, int lan, const char *user, const char *pass)
{
    vfs_mkdir_p(WS_RUN, 0700);
    ui_lock();
    ws.kind = ws_kind_of(path);
    ws.why[0] = 0; ws.rx = ws.tx = 0; ws.server = 0; ws.handshake_s = -1; ws.since_ms = 0;
    ui_unlock();
    set_state(WS_STARTING);
    if (nl_ifindex(WS_IF) > 0) { fail("A VPN of this app is on already (" WS_IF ")."); return; }
    if (ws.kind == 'w') wg_connect(path, kill, lan);
    else if (ws.kind == 'o') ov_connect(path, kill, lan, user, pass);
    else fail("This is not a WireGuard or OpenVPN file.");
}

void ws_disconnect(void)
{
    set_state(WS_STOPPING);
    ws_kill_set(0, 0);                                   /* the owner turned it off: the card is free again at once */
    if (ov_fd >= 0) { ov_say("signal SIGTERM\n"); }
    if (ws.pid > 0) dv_kill(ws.pid, 15);
    for (int i = 0; i < 50 && alive(ws.pid); i++) dv_sleep_ms(100);
    if (alive(ws.pid)) dv_kill(ws.pid, 9);
    if (ov_fd >= 0) { dv_close(ov_fd); ov_fd = -1; }
    vfs_unlink(st_file);
    ui_lock(); ws.pid = 0; ws.server = 0; ui_unlock();
    klog(KLOG_INFO, "windscribe: the VPN is off");
    set_state(WS_OFF);
}

/* once a second on the UI thread */
void ws_poll(void)
{
    if (ws.state != WS_CONNECTING && ws.state != WS_UP) return;
    if (!alive(ws.pid)) {
        vfs_unlink(st_file);
        ws.pid = 0;
        strlcpy(ws.why, "The VPN program ended.", sizeof ws.why);
        klog(KLOG_WARN, "windscribe: the VPN program ended");
        ws.state = WS_OFF;
        ws_changed(0);
        return;
    }
    if (ws.kind == 'o') {
        if (ws.state == WS_UP) ov_read(0, 0, 0);
        return;
    }
    char ans[2048];
    if (uapi("get=1\n\n", ans, sizeof ans)) return;
    int64_t hs = 0;
    for (char *l = ans; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (!strncmp(l, "last_handshake_time_sec=", 24)) hs = kstrtoll(l + 24, 0, 10);
        else if (!strncmp(l, "rx_bytes=", 9)) ws.rx = kstrtoull(l + 9, 0, 10);
        else if (!strncmp(l, "tx_bytes=", 9)) ws.tx = kstrtoull(l + 9, 0, 10);
    }
    int64_t now = (int64_t)(clock_time_ms() / 1000);
    ws.handshake_s = hs ? now - hs : -1;
    int up = hs && now - hs < 180;                      /* WireGuard shakes hands every two minutes while it is used */
    if (up && ws.state != WS_UP) { ws.state = WS_UP; ws.since_ms = clock_ms(); }
    else if (!up && ws.state == WS_UP && now - hs > 300) ws.state = WS_CONNECTING;
    ws_changed(0);
}

void ws_attach(void)
{
    void *d;
    size_t n;
    if (vfs_read_all(st_file, &d, &n, 256) < 0) return;
    char *t = d;
    int pid = (int)kstrtol(t + 2, 0, 10);
    char *sp = strchr(t + 2, ' ');
    if ((t[0] == 'w' || t[0] == 'o') && alive(pid)) {
        ws.kind = t[0];
        ws.pid = pid;
        ws.server = sp ? (uint32_t)kstrtoul(sp + 1, 0, 10) : 0;
        ws.state = WS_CONNECTING;
        ws.handshake_s = -1;
        if (ws.kind == 'o' && (ov_fd = ov_open()) >= 0) { ov_say("state\nbytecount 2\n"); ws.state = WS_UP; ws.since_ms = clock_ms(); }
    } else vfs_unlink(st_file);
    kmfree(d);
}
