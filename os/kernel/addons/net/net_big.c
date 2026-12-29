/* net_big.c -- large frames (an MTU over 1500) on cards that can: part of net.ko (net_mod.c includes it).
 *
 * net.mtu=9000 on the command line turns them on, for the interfaces whose driver has a function <driver>_mtu(n, mtu) (looked
 * up by name, as <driver>_promisc: struct netp_drv, which old drivers fill in, stays as it is).  All others keep 1500.
 *
 * On a running system /proc/netmtu turns them on for a trial that ends by itself (big_cmd below):
 *   echo 9000 > /proc/netmtu        for 120 s ("9000 600": for 600), then 1500 again
 *   echo keep > /proc/netmtu        the trial went well: until the driver is exchanged or crashes, net.ko crashes, or a restart
 *   echo 1500 > /proc/netmtu        off now
 *   cat /proc/netmtu                how it stands
 * Off means: no new connection is offered large segments and none sends them any more.  The card goes on taking large
 * frames until its driver starts again, for the connections that were promised so.
 *
 * NOTHING IS LOST BY IT.  A large frame that some switch or computer on the way does not take vanishes without a word, so
 * nobody is sent one, or told that we take them, before one has gone there and come back: the first TCP connection to a
 * computer of our own network has the usual 1460 bytes, and beside it goes an echo request of the full size (4 times at most,
 * a second apart).  When it is answered, later connections use the full size, and with each of them it is asked again.  What
 * lies behind a router always gets 1460.
 * A connection whose large segments are not acknowledged any more goes on with small ones (net_sock.c, tcp_timer), and that
 * computer counts as not able to for 10 minutes; a link that was gone makes us ask everybody again.
 * UDP keeps its 1472 bytes: programs that send more get EMSGSIZE, as before. */
#include "ptext.h"
#include "module.h"
#define NETP_BIG   9014
#define BIG_ID     0xB16F
#define BIG_AGAIN  600000                                    /* who could not is asked again after 10 minutes */
#define BIG_SURE   10000                                     /* who could, with the next connection after 10 s */
enum { BP_FREE, BP_ASK, BP_YES, BP_NO };
static struct big_peer { struct netp_if *n; uint32_t ip; uint8_t state, tries; uint64_t t, asked; } big_peers[32];
static uint16_t big_mtu[NET_IF_MAX];                         /* 0: 1500 */
static const void *more_fn[NET_IF_MAX];                      /* <driver>_more (netp_more in net_if.c), of the driver that is there now */
static uint8_t big_tx[NETP_BIG], big_rx[NETP_BIG + 202];

static int big_hand;                                         /* 0: as the command line says; else 1500 or more, by /proc/netmtu */
static uint64_t big_until;                                   /* a trial: when it ends */
static int big_want(void)
{
    int m = big_hand ? big_hand : (int)kcmdline_int("net.mtu", 1500);
    return m < 1500 ? 1500 : m > NETP_BIG - 14 ? NETP_BIG - 14 : m;
}

static int netp_mtu(const struct netp_if *n)
{
    int v = vpn_if_mtu(n);                                       /* windscribe: a VPN interface's own */
    if (v) return v;
    int m = big_mtu[n - netp_ifs];
    return m ? m : 1500;
}
/* a buffer to build a frame in: the caller's own, as always, or the large one */
static uint8_t *netp_buf(uint8_t *own, int len) { return len > NETP_FRAME ? big_tx : own; }

static struct big_peer *big_find(const struct netp_if *n, uint32_t ip)
{
    for (unsigned i = 0; i < KARRAY_SIZE(big_peers); i++)
        if (big_peers[i].state && big_peers[i].n == n && big_peers[i].ip == ip) return &big_peers[i];
    return 0;
}

static void big_ask(struct big_peer *p, uint64_t now)
{
    int len = netp_mtu(p->n) - 20;
    uint8_t *e = big_tx + NETP_IPH;
    p->asked = now;
    if (!netp_arp_lookup(p->n, p->ip, 0)) { netp_arp_request(p->n, p->ip, p->n->i.addr); return; }
    p->tries++;
    memset(e, 0, (size_t)len);
    e[0] = 8; put_be16(e + 4, BIG_ID); put_be16(e + 6, p->tries);
    put_be16(e + 2, netp_csum(e, len, 0));
    netp_ip_out(p->n, 0, p->ip, p->ip, 1, big_tx, len);
}

/* an echo reply of the full size (net_ip.c) */
static void big_answer(const struct netp_if *n, uint32_t src, const uint8_t *e, int len)
{
    struct big_peer *p = big_find(n, src);
    if (!p || get_be16(e + 4) != BIG_ID || len != netp_mtu(n) - 20) return;
    if (p->state != BP_YES) klog(KLOG_INFO, "net: %s: frames of %d bytes go to a computer on this network and come back: used from now on", n->i.name, netp_mtu(n));
    p->state = BP_YES;
    p->tries = 0;
    p->t = clock_ms();
}

/* the largest TCP segment for a connection between src and dst */
static int netp_mss(uint32_t src, uint32_t dst)
{
    struct netp_if *n;
    uint32_t hop, rs;
    if (!src || route_from(src, dst, &n, &hop)) if (netp_route(dst, &n, &hop, &rs)) return NETP_MSS;
    if (vpn_if_mtu(n)) return vpn_if_mtu(n) - 40;            /* windscribe: through a VPN, what fits its MTU */
    if (netp_mtu(n) <= 1500 || big_want() <= 1500 || hop != dst) return NETP_MSS;
    uint64_t now = clock_ms();
    struct big_peer *p = big_find(n, dst);
    if (!p) {
        p = &big_peers[0];
        for (unsigned i = 0; i < KARRAY_SIZE(big_peers); i++) {
            if (!big_peers[i].state) { p = &big_peers[i]; break; }
            if (big_peers[i].t < p->t) p = &big_peers[i];
        }
        p->n = n; p->ip = dst; p->state = BP_ASK; p->tries = 0; p->t = now; p->asked = 0;
    } else if (p->state != BP_ASK && !p->tries && now - p->t > (p->state == BP_YES ? BIG_SURE : BIG_AGAIN)) {
        if (p->state == BP_NO) p->state = BP_ASK;
        p->t = now; p->asked = 0;
        big_ask(p, now);
    }
    if (p->state == BP_ASK && !p->asked) big_ask(p, now);
    return p->state == BP_YES ? netp_mtu(n) - 40 : NETP_MSS;
}

static void big_no(struct big_peer *p, const char *why)
{
    if (p->state != BP_NO) klog(p->state == BP_YES ? KLOG_WARN : KLOG_INFO, "net: %s: %s: 1500 for that computer", p->n->i.name, why);
    p->state = BP_NO;
    p->tries = 0;
    p->t = clock_ms();
}

/* a connection's large segments stay without an answer (tcp_timer) */
static void netp_big_lost(uint32_t src, uint32_t dst)
{
    for (unsigned i = 0; i < KARRAY_SIZE(big_peers); i++)
        if (big_peers[i].state && big_peers[i].ip == dst) big_no(&big_peers[i], "large segments are not acknowledged");
    (void)src;
}

static void netp_small_again(void);                          /* net_sock.c: who sends large segments goes on with small ones */
static void big_off(const char *why)
{
    int was = big_want();
    big_hand = 1500;
    big_until = 0;
    if (was <= 1500) return;
    netp_small_again();
    for (unsigned k = 0; k < KARRAY_SIZE(big_peers); k++) big_peers[k].state = BP_FREE;
    klog(KLOG_INFO, "net: large frames are off (%s): new connections have 1500 again", why);
}
/* a driver has come to an interface that was there: a new version, or the same after a crash */
static void big_attach(const struct netp_if *n)
{
    if (!big_mtu[n - netp_ifs]) return;
    if (big_hand > 1500) big_off("the driver was started again");
    if (big_want() <= 1500) big_mtu[n - netp_ifs] = 0;       /* it takes 1500 until it is asked */
}

/* with the link states, twice a second */
static void big_tick(uint64_t now)
{
    if (big_until && now >= big_until) big_off("the trial is over");
    int on = big_want();
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        char s[48];
        if (n->drv && n->i.mbps >= 2500 && !more_fn[i]) { ksnprintf(s, sizeof s, "%s_more", n->i.driver); more_fn[i] = mod_symbol(s); }
        int want = on > 1500 ? on : big_mtu[i];              /* off: what it has, it keeps */
        if (want > 1500 && n->drv) {
            ksnprintf(s, sizeof s, "%s_mtu", n->i.driver);
            const void *fn = mod_symbol(s);
            int m = fn ? (int)mod_call(n->owner, fn, (long)(uintptr_t)n, want, 0, 0) : 1500;
            if (m < 1500 || m > want) m = 1500;
            if (m != netp_mtu(n)) {
                klog(KLOG_INFO, "net: %s: frames of up to %d bytes%s", n->i.name, m, m > 1500 ? ", for computers that can take them" : "");
                for (unsigned k = 0; k < KARRAY_SIZE(big_peers); k++) if (big_peers[k].n == n) big_peers[k].state = BP_FREE;
            }
            big_mtu[i] = (uint16_t)(m > 1500 ? m : 0);
        }
        if (!n->i.link_up) for (unsigned k = 0; k < KARRAY_SIZE(big_peers); k++) if (big_peers[k].n == n) big_peers[k].state = BP_FREE;
    }
    for (unsigned k = 0; k < KARRAY_SIZE(big_peers); k++) {
        struct big_peer *p = &big_peers[k];
        if (!p->state || (p->state != BP_ASK && !p->tries) || now - p->asked < 1000) continue;
        if (p->tries >= 4 || now - p->t > 20000) big_no(p, "a large frame does not come back");
        else big_ask(p, now);
    }
}

/* ------------------------------------------------------------ /proc/netmtu */
static void big_text(struct ptext *t)
{
    int yes = 0, no = 0, ask = 0;
    for (unsigned k = 0; k < KARRAY_SIZE(big_peers); k++) { yes += big_peers[k].state == BP_YES; no += big_peers[k].state == BP_NO; ask += big_peers[k].state == BP_ASK; }
    ptext_printf(t, "large frames: %s (%d)", big_want() > 1500 ? "on" : "off", big_want());
    uint64_t now = clock_ms();
    if (big_until) ptext_printf(t, ", a trial that ends in %d s unless \"keep\" is written here", big_until > now ? (int)((big_until - now) / 1000) : 0);
    ptext_printf(t, "\n");
    for (int i = 0; i < netp_nifs; i++) ptext_printf(t, "%s: the card takes frames of up to %d\n", netp_ifs[i].i.name, netp_mtu(&netp_ifs[i]));
    ptext_printf(t, "computers that take them: %d, that do not: %d, being asked: %d\n", yes, no, ask);
}
static int big_cmd(struct ptext *t, char *line)
{
    char *w[3];
    ptext_words(line, w, 3);
    if (!strcmp(w[0], "keep")) {
        if (!big_until) return -EINVAL;                      /* no trial, or it is over */
        big_until = 0;
        klog(KLOG_INFO, "net: large frames stay on");
        return 0;
    }
    int m = (int)kstrtol(w[0], 0, 10), s = w[1][0] ? (int)kstrtol(w[1], 0, 10) : 120;
    if (m < 1500 || m > NETP_BIG - 14 || s < 10 || s > 3600) return -EINVAL;
    if (m == 1500) { big_off("by hand"); return 0; }
    int can = 0;
    for (int i = 0; i < netp_nifs; i++) {
        char d[48];
        ksnprintf(d, sizeof d, "%s_mtu", netp_ifs[i].i.driver);
        can += netp_ifs[i].drv && mod_symbol(d);
    }
    if (!can) return -EOPNOTSUPP;                            /* no card here can */
    big_until = clock_ms() + (uint64_t)s * 1000;
    big_hand = m;
    klog(KLOG_INFO, "net: large frames (%d) for %d s, then 1500 again by itself", m, s);
    (void)t;
    return 0;
}
static struct ptext_file big_file;
/* net_mod.c, at every start; how: mod_live_reason.  The file's functions are this version's, its data may be adopted. */
NL_PT_TEXT(big_text, big_text_nl) NL_PT_CMD(big_cmd, big_cmd_nl)     /* smp-net: with the network's lock (net_lock.c) */
static void big_start(struct module *self, int how)
{
    if (how == 2 && big_hand > 1500) big_off("net.ko crashed");
    big_file.path = "/proc/netmtu";
    big_file.text = big_text_nl;
    big_file.cmd = big_cmd_nl;
    ptext_add(&big_file, self);
}
