/* nftstub.c -- libnftables.so.1 for Windscribe's own Linux app on DeviOS (package app-windscribe-gui, docs/vpn.md "Windscribe's own Linux app").
 *
 * Windscribe's helper (/opt/windscribe/helper, root) builds its firewall as nftables text and hands it to libnftables'
 * nft_run_cmd_from_buffer().  DeviOS has no nftables; it has net.ko's kill switch (/proc/vpn: "kill on [lan] ADDR[/BITS] ...", "kill off").
 * This stand-in reads the text the helper gives it, keeps the two chains that matter (output, and st_out that output jumps to), and when a
 * transaction is done turns them into one line for /proc/vpn:
 *
 *   chain output with "hook output ... policy drop"     the kill switch is on (no output chain, or one that accepts everything: off)
 *   ip daddr A/32 meta skgid|skuid|mark ... accept      the server it connects to: first in the list
 *   ip daddr A[/BITS] accept (output or st_out)         the other addresses let through (the API, its DNS, split tunnel's exceptions)
 *   ip daddr 10.0.0.0/8 (or 172.16/12, 192.168/16,      "lan": the local networks
 *     169.254/16, 224/4) accept
 *   oifname "utun420" ... accept                        the tunnel itself: net.ko's kill switch holds the cards only, so nothing to do
 *   anything else (lo, DHCP, IPv6, cgroups, ports,      nothing: DeviOS lets loopback and DHCP out anyway, drops IPv6 on a VPN, and has no
 *     the input chain, wg_* and dnsleaks chains)          cgroups; a rule it does not know only lets less through, never more
 *
 * net.ko takes 16 addresses (VPN_ALLOW).  While a tunnel is up the helper's list is short (the server, 127.0.0.1); while it connects it holds every
 * server's ping address too, often hundreds.  Then: if the kill switch is on already (a reconnect), it stays on with the server first and as many
 * as fit; if it is off, it waits for the tunnel's list rather than shut out the API the connection needs (one line in the kernel log says so).
 * "kill off" is written only if this library turned it on, so another VPN program's kill switch is never touched.  linux.ko answers the helper's
 * own question ("is chain output there", NETLINK_NETFILTER) from net.ko's switch.
 *
 * Built on the PC with gcc (the Makefile's user/wsgui/libnftables.so.1, like devios.efi): DeviOS's linker makes no shared libraries.  No libc:
 * only system calls, so it loads under any glibc; it exports the eleven functions Windscribe's helper uses, unversioned as the helper asks for them.
 * The log names counts only, never an address. */
#include <stdint.h>
#include <stddef.h>

#ifndef VPN_FILE
#define VPN_FILE "/proc/vpn"
#endif
#ifndef KMSG
#define KMSG     "/dev/kmsg"
#endif
#define TABLE    "windscribe"
#define MAXR     512                                    /* rules kept for a chain; the helper's longest list is two rules an address */
#define MAXA     16                                     /* net.ko's VPN_ALLOW */
#define ERRCAP   512

#ifdef NFT_HOSTTEST                                     /* the same code in a normal program, with libc's memcpy and a file for /proc/vpn */
#define EXPORT
#else
#define EXPORT __attribute__((visibility("default")))
#endif

/* ------------------------------------------------------------ system calls */
static long sc(long n, long a, long b, long c, long d, long e, long f)
{
    long r;
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
#define S_READ 0
#define S_WRITE 1
#define S_OPEN 2
#define S_CLOSE 3
#define S_MMAP 9
#define S_MUNMAP 11
#define O_RDONLY_ 0
#define O_WRONLY_ 1
#define O_CLOEXEC_ 02000000

#ifndef NFT_HOSTTEST
void *memcpy(void *d, const void *s, size_t n) __attribute__((visibility("hidden")));
void *memset(void *d, int c, size_t n) __attribute__((visibility("hidden")));
void *memcpy(void *d, const void *s, size_t n) { char *a = d; const char *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, size_t n) { char *a = d; while (n--) *a++ = (char)c; return d; }
#endif

static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int seq(const char *a, size_t n, const char *b) { size_t i = 0; for (; i < n; i++) if (!b[i] || a[i] != b[i]) return 0; return !b[n]; }
static void scat(char *d, size_t cap, const char *s) { size_t n = slen(d); while (*s && n + 1 < cap) d[n++] = *s++; d[n] = 0; }
static void sput_u(char *d, size_t cap, unsigned v) { char b[12]; int k = 0; do b[k++] = (char)('0' + v % 10); while ((v /= 10) && k < 11); char o[12]; for (int i = 0; i < k; i++) o[i] = b[k - 1 - i]; o[k] = 0; scat(d, cap, o); }
static void sput_ip(char *d, size_t cap, uint32_t a, int bits)
{
    for (int i = 3; i >= 0; i--) { sput_u(d, cap, (a >> (8 * i)) & 255); if (i) scat(d, cap, "."); }
    scat(d, cap, "/");
    sput_u(d, cap, (unsigned)bits);
}

/* ------------------------------------------------------------ the context (libnftables' struct nft_ctx is opaque to its callers) */
struct nft_ctx { int dry, buf_out, buf_err; char err[ERRCAP]; };

EXPORT struct nft_ctx *nft_ctx_new(uint32_t flags)
{
    (void)flags;
    long p = sc(S_MMAP, 0, 4096, 3, 0x22, -1, 0);        /* PROT_READ|WRITE, MAP_PRIVATE|ANONYMOUS */
    if (p < 0 && p > -4096) return 0;
    struct nft_ctx *c = (struct nft_ctx *)p;
    memset(c, 0, sizeof *c);
    return c;
}
EXPORT void nft_ctx_free(struct nft_ctx *c) { if (c) sc(S_MUNMAP, (long)c, 4096, 0, 0, 0, 0); }
EXPORT _Bool nft_ctx_get_dry_run(struct nft_ctx *c) { return c && c->dry; }
EXPORT void nft_ctx_set_dry_run(struct nft_ctx *c, _Bool dry) { if (c) c->dry = dry; }
EXPORT int nft_ctx_buffer_output(struct nft_ctx *c) { if (!c) return -1; c->buf_out = 1; return 0; }
EXPORT int nft_ctx_unbuffer_output(struct nft_ctx *c) { if (!c) return -1; c->buf_out = 0; return 0; }
EXPORT int nft_ctx_buffer_error(struct nft_ctx *c) { if (!c) return -1; c->buf_err = 1; c->err[0] = 0; return 0; }
EXPORT int nft_ctx_unbuffer_error(struct nft_ctx *c) { if (!c) return -1; c->buf_err = 0; return 0; }
EXPORT const char *nft_ctx_get_output_buffer(struct nft_ctx *c) { return c && c->buf_out ? "" : 0; }      /* nothing is ever listed */
EXPORT const char *nft_ctx_get_error_buffer(struct nft_ctx *c) { return c && c->buf_err ? c->err : 0; }

/* ------------------------------------------------------------ the table: chains output and st_out */
enum { R_ALLOW = 1, R_SERVER, R_LAN, R_ALL, R_TUNNEL, R_JUMP_ST };
struct rule { uint8_t kind, bits; uint32_t a; };
struct chain { int there, drop, n; struct rule r[MAXR]; };
static struct { struct chain out, st; } T, W;           /* T: as committed; W: the transaction being read */
static char last[640];                                  /* the line this library wrote last ("" none yet) */
static int waited;                                      /* said once that the list did not fit */

static struct chain *chain_of(const char *s, size_t n)
{
    if (seq(s, n, "output")) return &W.out;
    if (seq(s, n, "st_out")) return &W.st;
    return 0;
}

#define MAXTOK 48
struct tok { const char *s; size_t n; };

static int tokens(const char *l, size_t len, struct tok *t)
{
    int k = 0;
    for (size_t i = 0; i < len && k < MAXTOK; ) {
        while (i < len && (l[i] == ' ' || l[i] == '\t' || l[i] == '\r')) i++;
        if (i >= len) break;
        size_t j = i;
        if (l[i] == '"') { j++; while (j < len && l[j] != '"') j++; if (j < len) j++; }
        else while (j < len && l[j] != ' ' && l[j] != '\t' && l[j] != '\r') j++;
        t[k].s = l + i;
        t[k].n = j - i;
        k++;
        i = j;
    }
    return k;
}

static int parse_net(const char *s, size_t n, uint32_t *a, int *bits)
{
    uint32_t v = 0, part = 0;
    int dots = 0, digits = 0;
    size_t i = 0;
    for (; i < n && s[i] != '/'; i++) {
        if (s[i] == '.') { if (!digits || part > 255) return -1; v = v << 8 | part; part = 0; digits = 0; dots++; continue; }
        if (s[i] < '0' || s[i] > '9' || digits >= 3) return -1;
        part = part * 10 + (uint32_t)(s[i] - '0');
        digits++;
    }
    if (dots != 3 || !digits || part > 255) return -1;
    v = v << 8 | part;
    int b = 32;
    if (i < n) {
        b = 0;
        if (++i >= n) return -1;
        for (; i < n; i++) { if (s[i] < '0' || s[i] > '9') return -1; b = b * 10 + (s[i] - '0'); if (b > 32) return -1; }
    }
    *a = b ? v & (0xFFFFFFFFu << (32 - b)) : 0;
    *bits = b;
    return 0;
}

static int lan_net(uint32_t a, int bits)                /* one of the whole networks of "Allow LAN traffic", which "kill on lan" opens */
{
    static const struct { uint32_t a; int b; } p[] = { { 0x0A000000, 8 }, { 0xAC100000, 12 }, { 0xC0A80000, 16 }, { 0xA9FE0000, 16 }, { 0xE0000000, 4 } };
    for (unsigned i = 0; i < sizeof p / sizeof *p; i++) if (bits == p[i].b && a == p[i].a) return 1;
    return 0;
}

/* one "add rule inet windscribe CHAIN ..." of output or st_out, t[0] the first word after the chain's name */
static void rule_add(struct chain *c, const struct tok *t, int k, int front)
{
    struct rule r = { 0, 0, 0 };
    int daddr = 0, owner = 0, iface = 0, lo = 0, other = 0, accept = 0;
    for (int i = 0; i < k; i++) {
        if (seq(t[i].s, t[i].n, "accept") && i == k - 1) accept = 1;
        else if (seq(t[i].s, t[i].n, "jump") && i + 1 < k) {
            if (seq(t[i + 1].s, t[i + 1].n, "st_out")) r.kind = R_JUMP_ST;
            i++;
        } else if (seq(t[i].s, t[i].n, "oifname") && i + 1 < k) {
            if (seq(t[i + 1].s, t[i + 1].n, "\"lo\"")) lo = 1; else iface = 1;
            i++;
        } else if (seq(t[i].s, t[i].n, "ip") && i + 2 < k && seq(t[i + 1].s, t[i + 1].n, "daddr")) {
            int b;
            if (parse_net(t[i + 2].s, t[i + 2].n, &r.a, &b)) other = 1;
            else { r.bits = (uint8_t)b; daddr = 1; }
            i += 2;
        } else if (seq(t[i].s, t[i].n, "meta") && i + 2 < k && (seq(t[i + 1].s, t[i + 1].n, "skgid") || seq(t[i + 1].s, t[i + 1].n, "skuid") ||
                                                                seq(t[i + 1].s, t[i + 1].n, "mark"))) {
            owner = 1;                                  /* the helper's own programs (root, its proxies, marked WireGuard): the server's address */
            i += 2;
            if (i + 1 < k && seq(t[i].s, t[i].n, "!=")) i++;
        } else if (seq(t[i].s, t[i].n, "meta") && i + 2 < k && seq(t[i + 1].s, t[i + 1].n, "nfproto") && seq(t[i + 2].s, t[i + 2].n, "ipv4")) {
            i += 2;                                     /* IPv4 only: all DeviOS has */
        } else other = 1;                               /* ports, cgroups, IPv6, counters: a narrower rule than DeviOS can say */
    }
    if (r.kind != R_JUMP_ST) {
        if (!accept || lo) return;
        if (iface) { if (!other) r.kind = R_TUNNEL; else return; }
        else if (other) return;
        else if (!daddr) r.kind = owner ? 0 : R_ALL;
        else if ((r.a >> 24) == 127) return;
        else if (owner) r.kind = R_SERVER;
        else r.kind = lan_net(r.a, r.bits) ? R_LAN : R_ALLOW;
        if (!r.kind) return;
    }
    if (c->n >= MAXR) return;
    if (front) { for (int i = c->n; i > 0; i--) c->r[i] = c->r[i - 1]; c->r[0] = r; }
    else c->r[c->n] = r;
    c->n++;
}

/* one line of the buffer; 0, or -1 with the reason in err */
static int line(const char *l, size_t len, char *err)
{
    struct tok t[MAXTOK];
    int k = tokens(l, len, t);
    if (!k || t[0].s[0] == '#') return 0;
    if (k >= 4 && seq(t[2].s, t[2].n, "inet") && seq(t[1].s, t[1].n, "table") && seq(t[3].s, t[3].n, TABLE)) {
        if (seq(t[0].s, t[0].n, "delete") || seq(t[0].s, t[0].n, "destroy")) { W.out.there = W.st.there = W.out.drop = 0; W.out.n = W.st.n = 0; }
        else if (seq(t[0].s, t[0].n, "flush")) W.out.n = W.st.n = 0;
        return 0;
    }
    if (k < 5 || !seq(t[2].s, t[2].n, "inet") || !seq(t[3].s, t[3].n, TABLE)) return 0;    /* another table, or a word this does not use */
    struct chain *c = chain_of(t[4].s, t[4].n);
    if (!c) return 0;                                   /* input, dnsleaks, wg_*, ovpn_out, the split tunnel's routing chains */
    if (seq(t[1].s, t[1].n, "chain")) {
        if (seq(t[0].s, t[0].n, "add") || seq(t[0].s, t[0].n, "create")) {
            int hook = 0, drop = 0;
            for (int i = 5; i + 1 < k; i++) {
                if (seq(t[i].s, t[i].n, "hook") && (seq(t[i + 1].s, t[i + 1].n, "output") || seq(t[i + 1].s, t[i + 1].n, "output;"))) hook = 1;
                if (seq(t[i].s, t[i].n, "policy") && (seq(t[i + 1].s, t[i + 1].n, "drop;") || seq(t[i + 1].s, t[i + 1].n, "drop"))) drop = 1;
            }
            if (!c->there) { c->there = 1; c->n = 0; c->drop = 0; }
            if (k > 5 && t[5].s[0] == '{') c->drop = c == &W.out && hook && drop;
        } else if (seq(t[0].s, t[0].n, "flush")) c->n = 0;
        else if (seq(t[0].s, t[0].n, "delete") || seq(t[0].s, t[0].n, "destroy")) { c->there = c->drop = 0; c->n = 0; }
        return 0;
    }
    if (seq(t[1].s, t[1].n, "rule") && (seq(t[0].s, t[0].n, "add") || seq(t[0].s, t[0].n, "insert")) && c->there)
        rule_add(c, t + 5, k - 5, t[0].s[0] == 'i');
    (void)err;
    return 0;
}

/* ------------------------------------------------------------ /proc/vpn */
static void klog_line(const char *s)
{
    int fd = (int)sc(S_OPEN, (long)KMSG, O_WRONLY_ | O_CLOEXEC_, 0, 0, 0, 0);
    if (fd >= 0) { sc(S_WRITE, fd, (long)s, (long)slen(s), 0, 0, 0); sc(S_CLOSE, fd, 0, 0, 0, 0, 0); }
}

static int kernel_on(void)                              /* 1: net.ko's kill switch holds now */
{
    static char b[8192];
    int fd = (int)sc(S_OPEN, (long)VPN_FILE, O_RDONLY_ | O_CLOEXEC_, 0, 0, 0, 0);
    if (fd < 0) return 0;
    long n = sc(S_READ, fd, (long)b, sizeof b - 1, 0, 0, 0);
    sc(S_CLOSE, fd, 0, 0, 0, 0, 0);
    if (n <= 0) return 0;
    b[n] = 0;
    for (long i = 0; i + 7 <= n; i++) if ((!i || b[i - 1] == '\n') && seq(b + i, 7, "kill on")) return 1;
    return 0;
}

static int vpn_write(const char *s, char *err)
{
#ifdef NFT_HOSTTEST
    int fd = (int)sc(S_OPEN, (long)VPN_FILE, O_WRONLY_ | O_CLOEXEC_ | 01000 | 0100, 0644, 0, 0, 0);
#else
    int fd = (int)sc(S_OPEN, (long)VPN_FILE, O_WRONLY_ | O_CLOEXEC_, 0, 0, 0, 0);
#endif
    long r = fd < 0 ? fd : sc(S_WRITE, fd, (long)s, (long)slen(s), 0, 0, 0);
    if (fd >= 0) sc(S_CLOSE, fd, 0, 0, 0, 0, 0);
    if (r == (long)slen(s)) return 0;
    scat(err, ERRCAP, fd < 0 ? "Error: DeviOS's /proc/vpn is not there (net.ko without VPN interfaces)\n" : "Error: DeviOS's /proc/vpn refused the kill switch\n");
    return -1;
}

static int has(const struct chain *c, int kind) { for (int i = 0; i < c->n; i++) if (c->r[i].kind == kind) return 1; return 0; }

/* the addresses let through, the server's first; total counts them all, also those past MAXA */
static struct { uint32_t a[MAXA]; uint8_t b[MAXA]; int n, total, lan; } L;
static void take(const struct chain *c, int kind)
{
    for (int i = 0; i < c->n; i++) {
        const struct rule *r = &c->r[i];
        if (r->kind == R_LAN) L.lan = 1;
        if (r->kind != kind) continue;
        int j = 0;
        while (j < L.n && !(L.a[j] == r->a && L.b[j] == r->bits)) j++;
        if (j < L.n) continue;
        L.total++;
        if (L.n < MAXA) { L.a[L.n] = r->a; L.b[L.n] = r->bits; L.n++; }
    }
}

/* the line for /proc/vpn that the committed table asks for, and whether the kill switch is to be on; 1: nothing is to be written now */
static int want(char *out, size_t cap, int *on)
{
    int tunnel = has(&T.out, R_TUNNEL), st = T.st.there && has(&T.out, R_JUMP_ST);
    *on = T.out.there && T.out.drop && !has(&T.out, R_ALL) && !(st && has(&T.st, R_ALL));
    out[0] = 0;
    if (!*on) { scat(out, cap, "kill off\n"); return 0; }
    memset(&L, 0, sizeof L);
    take(&T.out, R_SERVER);
    take(&T.out, R_ALLOW);
    if (st) { take(&T.st, R_SERVER); take(&T.st, R_ALLOW); }
    if (L.total > MAXA && !tunnel && !kernel_on()) {    /* connecting with every ping address: wait for the tunnel's short list */
        *on = 0;
        if (!waited++) {
            char m[160] = "windscribe: its kill switch waits for the tunnel: ";
            sput_u(m, sizeof m, (unsigned)L.total);
            scat(m, sizeof m, " addresses, DeviOS's kill switch lets 16 through\n");
            klog_line(m);
        }
        return 1;
    }
    waited = 0;
    scat(out, cap, "kill on");
    if (L.lan) scat(out, cap, " lan");
    for (int i = 0; i < L.n; i++) { scat(out, cap, " "); sput_ip(out, cap, L.a[i], L.b[i]); }
    scat(out, cap, "\n");
    return 0;
}

static int apply(char *err)
{
    char l[sizeof last];
    int on;
    if (want(l, sizeof l, &on)) return 0;
    if (!on) {
        if (!seq(last, 7, "kill on")) return 0;         /* not this library's: left as it is */
        if (vpn_write(l, err)) return -1;
        last[0] = 0;
        return 0;
    }
    int same = 1;
    for (size_t i = 0; same && (l[i] || last[i]); i++) same = l[i] == last[i];
    if (same && kernel_on()) return 0;
    if (vpn_write(l, err)) return -1;
    memcpy(last, l, sizeof last);
    return 0;
}

/* the helper's whole command buffer is one transaction: read into W, then committed and applied, or nothing changes */
EXPORT int nft_run_cmd_from_buffer(struct nft_ctx *c, const char *buf)
{
    char tmp[ERRCAP];
    char *err = c && c->buf_err ? c->err : tmp;
    err[0] = 0;
    if (!c || !buf) return -1;
    memcpy(&W, &T, sizeof W);
    for (const char *l = buf; *l; ) {                   /* the helper writes one command a line */
        size_t n = 0;
        while (l[n] && l[n] != '\n') n++;
        if (line(l, n, err)) return 1;
        l += n;
        if (*l) l++;
    }
    if (c->dry) return 0;
    memcpy(&T, &W, sizeof T);
    return apply(err) ? 1 : 0;
}
