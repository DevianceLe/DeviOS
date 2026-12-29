/* net_switch.c -- (part of the module net.ko) when an interface is lost, what was open on it carries on.
 *
 * Lost: its link went down, it was turned off, or its gateway does not answer (net_if.c: deaf).  netp_route already
 * sends new connections over the best interface left; an open one keeps the address it started with, and nobody
 * answered for that address any more (the cable came out and a download stood still for good).
 *
 *  - Nothing open on its address: nothing moves.  It keeps the address and asks its gateway in its own name.
 *  - THE SAME NETWORK on another interface (same subnet and gateway): that one takes the lost address over (sw[].to).
 *    It answers ARP for it, takes and sends its packets, and announces it a few times.  The lost interface keeps the
 *    address in the table and its DHCP lease (renewed on itself only), but stays silent about it: it asks its gateway
 *    from 0.0.0.0, or, when that gets no answer, the gateway alone in the address's name (netp_sw_ask).  Once it works
 *    again (a returned link has to answer for 16 s: gw_link_back) the address goes home, so a short drop moves
 *    connections once each way and breaks none.
 *  - The gateway must answer the taker about the address within SW_PROVE ms (an access point can refuse a second
 *    address from one machine), and each connection is asked for a sign of life after a move: one that gives none for
 *    SW_CHECK ms ends.
 *  - ANOTHER NETWORK, or no takeover: after SW_GRACE ms without the interface its connections end with ECONNRESET,
 *    which programs retry; ones still connecting start again from the new address at once.  UDP: a connected socket
 *    gets the new address with its next datagram, one bound to the lost address gets ENETUNREACH once.
 *  - With no other working interface nothing happens: a lone card keeps its connections, as always. */
#define SW_GRACE 5000
#define SW_PROVE 5000
#define SW_CHECK 12000
#define SW_SAY   5                       /* announcements: at 0, 250, 750, 1750, 3750 ms */
#define SW_BACK  100                     /* netp_sw_ask: the holder speaks again this long after a question without an answer */
#define SW_SKIP  8                       /* ... and the next such question waits for so many rounds (gw_watch: 2 s each) */

static struct { uint32_t addr; struct netp_if *to; uint64_t since, next; uint8_t said, proven, refused, was_up; } sw[NET_IF_MAX];
static struct { uint64_t back; uint8_t named, skip; } swa[NET_IF_MAX];       /* netp_sw_ask (of its own: a live update keeps sw as it is) */
static uint64_t sw_ok[NET_IF_MAX];       /* when the interface last worked */
static uint64_t sw_heard[NET_IF_MAX];    /* when its gateway last answered */

static int sw_up(const struct netp_if *n) { return n->admin_up && n->i.configured && n->i.link_up && n->link_was; }
static int sw_good(const struct netp_if *n) { return sw_up(n) && !gwh[n - netp_ifs].deaf; }
static int sw_same_net(const struct netp_if *a, const struct netp_if *b)
{
    return a->i.configured && b->i.configured && a->i.gateway && a->i.gateway == b->i.gateway &&
           a->i.netmask == b->i.netmask && !((a->i.addr ^ b->i.addr) & a->i.netmask);
}

/* the interface that sends from and answers for addr, or 0 */
struct netp_if *netp_holder(uint32_t addr)
{
    if (!addr) return 0;
    for (int k = 0; k < netp_nifs; k++) if (sw[k].to && sw[k].addr == addr) return sw[k].to;
    for (int k = 0; k < netp_nifs; k++) if (netp_ifs[k].i.configured && netp_ifs[k].i.addr == addr) return &netp_ifs[k];
    return 0;
}
/* n's own address is with another interface now: n must not speak for it */
int netp_lent(const struct netp_if *n, uint32_t addr)
{
    int k = (int)(n - netp_ifs);
    return addr && sw[k].to && sw[k].addr == addr;
}
/* n holds addr for another interface: that one (its DHCP answers come in here), else n */
struct netp_if *netp_home(struct netp_if *n, uint32_t addr)
{
    for (int k = 0; k < netp_nifs; k++) if (sw[k].to == n && sw[k].addr == addr) return &netp_ifs[k];
    return n;
}
static void sw_back(int k)                               /* the gateway sends to the holder of k's address again */
{
    swa[k].back = 0;
    if (sw[k].to) arp_send(sw[k].to, 1, 0, sw[k].to->i.gateway, sw[k].addr);
}
/* The owner's router does not answer a question from 0.0.0.0 (4000 over Wi-Fi, all acknowledged by the
 * access point, no answer), so an interface that lent its address would never count as working again.  After a question
 * without an answer (silent) its gateway, and nobody else, is asked in the address's name.  The gateway then takes n for
 * the address, so the holder asks it as well as soon as the answer is here, or after SW_BACK; what comes in here for the
 * address in between is taken (ip_input). */
int netp_sw_ask(struct netp_if *n, int silent, uint64_t now)
{
    int k = (int)(n - netp_ifs);
    uint8_t gw[6];
    if (!sw[k].to) return 0;
    if (silent) swa[k].named = !swa[k].named && !swa[k].skip;
    if (swa[k].skip) swa[k].skip--;
    if (!swa[k].named || !netp_arp_lookup(sw[k].to, n->i.gateway, gw)) return 0;
    if (silent) swa[k].skip = SW_SKIP;
    arp_frame(n, gw, 1, 0, n->i.gateway, sw[k].addr);
    swa[k].back = now + SW_BACK;
    return 1;
}
void netp_sw_gw(struct netp_if *n, uint32_t tpa)        /* n's gateway answered, to tpa */
{
    sw_heard[n - netp_ifs] = clock_ms();
    if (swa[n - netp_ifs].back && tpa == sw[n - netp_ifs].addr) sw_back((int)(n - netp_ifs));
    for (int k = 0; k < netp_nifs; k++) if (sw[k].to == n && sw[k].addr == tpa) sw[k].proven = 1;
}

/* ------------------------------------------------------------ connections */
static int sw_live(const struct sock *s)
{
    return s->used && s->type == NET_TCP && s->state != CLOSED && s->state != LISTEN && s->state != TIME_WAIT;
}
static void sw_end(struct sock *s, int err)
{
    struct netp_if *h = netp_holder(s->laddr);
    if (h && sw_up(h)) tcp_raw(s->laddr, s->raddr, s->lport, s->rport, s->snd_nxt, 0, F_RST, 0, 0, 0, 0);
    tcp_done(s, err);
    if (s->used && s->parent >= 0 && !s->accepted) sock_free(s);     /* no program has it yet */
}
/* addr changed hands: its connections send again now and ask for a sign of life */
static int sw_moved(uint32_t addr, uint64_t now)
{
    int c = 0;
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (!sw_live(s) || s->laddr != addr) continue;
        c++;
        if (s->rto_at) { s->rto_at = now; if (s->rto > 1000) s->rto = 1000; }
        if (s->state < ESTAB) continue;
        for (int j = 0; j < 4; j++) tcp_seg(s, s->snd_nxt, F_ACK, 0, 0);   /* the peer sends what got lost at once: three
                                                                             * repeats, the first can carry a new window */
        struct sock_sw *w = SW(s);
        w->check_end = now + SW_CHECK; w->check_next = now; w->checks = 0;
    }
    return c;
}
static void sw_check(struct sock *s, uint64_t now)
{
    struct sock_sw *w = SW(s);
    struct netp_if *h = netp_holder(s->laddr);
    if (!h || !sw_good(h)) { w->check_end = now + SW_CHECK; w->check_next = now; return; }
    if (now >= w->check_end) {
        w->check_end = 0;
        klog(KLOG_INFO, "net: a connection got no answer through %s: ended", h->i.name);
        sw_end(s, -ECONNRESET);
    } else if (now >= w->check_next) {
        tcp_seg(s, s->snd_una - 1, F_ACK, 0, 0);                /* an old byte: the peer must answer */
        w->check_next = now + (250u << (w->checks < 3 ? w->checks : 3));
        if (w->checks < 3) w->checks++;
    }
}

/* a socket whose address has no working interface */
static int sw_stranded(struct sock *s, uint64_t now)
{
    struct sock_sw *w = SW(s);
    int other = 0;
    struct netp_if *h = s->laddr ? netp_holder(s->laddr) : 0;
    if (!s->laddr || (h && sw_good(h))) { w->gone = 0; w->told = 0; return 0; }
    if (!h && !w->gone) w->gone = now ? now : 1;
    if (h) w->gone = 0;
    for (int k = 0; k < netp_nifs; k++) other |= &netp_ifs[k] != h && sw_good(&netp_ifs[k]);
    if (!other) return 0;
    int over = (int64_t)(now - (h ? sw_ok[h - netp_ifs] : w->gone)) >= SW_GRACE;   /* its gateway may have answered after `now` */
    if (s->type == NET_TCP && s->state == SYN_SENT && w->autosrc) {
        struct netp_if *n;
        uint32_t hop, src;
        if (netp_route(s->raddr, &n, &hop, &src) || src == s->laddr || !sw_good(n)) return 0;
        s->laddr = src;                                         /* nothing is open yet: from the new address, now */
        s->rto = 1000; s->rto_at = now;
        return 0;
    }
    if (!over) return 0;
    if (s->type == NET_TCP) { sw_end(s, s->state == SYN_SENT ? -EHOSTUNREACH : -ECONNRESET); return 1; }
    if (w->autosrc) { s->laddr = 0; w->autosrc = 0; }
    else if (!w->told) { w->told = 1; s->err = -ENETUNREACH; }
    return 0;
}

/* name lookups sent into interface k just before it was lost go out again */
static void sw_dns_again(const struct netp_if *k, uint64_t now)
{
    static uint8_t f[NETP_FRAME];
    for (unsigned i = 0; i < KARRAY_SIZE(dnsq); i++) {
        if (dnsq[i].sock < 0 || dnsq[i].sock >= NSOCKS) continue;      /* a socket of a version before (socks-grow) */
        struct sock *s = SK(dnsq[i].sock);
        if (!dnsq[i].len || dnsq[i].via != k || (int64_t)(now - dnsq[i].t) > 1000 || !s->used || s->type != NET_UDP ||
            s->lport != dnsq[i].lport) continue;
        memcpy(f + NETP_UDPH, dnsq[i].d, (size_t)dnsq[i].len);
        netp_udp_out(0, s->laddr, s->lport, dnsq[i].to, 53, 0, f, dnsq[i].len);
        dnsq[i].len = 0;
    }
}

/* -------------------------------------------------------------- the tick */
static int sw_used(uint32_t addr)                        /* something is open on addr: worth taking along */
{
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (s->used && s->laddr == addr && (s->type != NET_TCP || sw_live(s))) return 1;
    }
    return 0;
}
static struct netp_if *sw_want(int k)                    /* who should hold k's address (0: k itself) */
{
    struct netp_if *n = &netp_ifs[k], *cur = sw[k].to, *best = 0;
    if (sw_good(n) || !sw_used(n->i.addr)) return 0;
    if (cur && sw_good(cur) && sw_same_net(n, cur)) return cur;
    for (int j = 0; j < netp_nifs; j++) {
        struct netp_if *b = &netp_ifs[j];
        if (j == k || !sw_good(b) || !sw_same_net(n, b) || (sw[k].refused >> j & 1)) continue;
        if (!best || netp_if_rank(b) > netp_if_rank(best)) best = b;
    }
    if (best) return best;
    return cur && !sw_up(n) && sw_same_net(n, cur) ? cur : 0;
}

static void sw_say(int k, uint64_t now)                  /* everyone, and the gateway: k's address is here now */
{
    struct netp_if *h = sw[k].to ? sw[k].to : &netp_ifs[k];
    arp_send(h, 1, 0, sw[k].addr, sw[k].addr);
    if (h->i.gateway) arp_send(h, 1, 0, h->i.gateway, sw[k].addr);
    sw[k].next = now + (250u << sw[k].said++);
}

void netp_sw_tick(uint64_t now)
{
    char ip[16];
    for (int k = 0; k < netp_nifs; k++) {
        struct netp_if *n = &netp_ifs[k];
        if (sw_good(n)) { sw_ok[k] = now; sw[k].refused = 0; }
        else if (sw_up(n) && sw_heard[k] > sw_ok[k]) sw_ok[k] = sw_heard[k];
        if (sw[k].addr && (!n->i.configured || n->i.addr != sw[k].addr)) {   /* another address, or none: the old one is over */
            sw[k].addr = 0; sw[k].to = 0;
        }
        struct netp_if *w = n->i.configured ? sw_want(k) : 0;
        if (w != sw[k].to) {
            sw[k].to = w; sw[k].addr = n->i.addr;
            sw[k].since = sw[k].next = now; sw[k].said = 0; sw[k].proven = 0;
            memset(&swa[k], 0, sizeof swa[k]);
            sw_say(k, now);                                      /* first: the answers must find the way here */
            int c = sw_moved(n->i.addr, now);
            net_format_ip(n->i.addr, ip, sizeof ip);
            if (w) klog(KLOG_INFO, "net: %s is lost: %s takes over %s (%d open connections)", n->i.name, w->i.name, ip, c);
            else klog(KLOG_INFO, "net: %s is back on %s (%d open connections)", ip, n->i.name, c);
        }
        if (sw[k].addr && sw[k].said < SW_SAY && now >= sw[k].next) sw_say(k, now);
        if (swa[k].back && now >= swa[k].back) sw_back(k);
        if (sw[k].to && !sw[k].proven && now - sw[k].since > SW_PROVE && sw_good(sw[k].to)) {
            sw[k].refused |= (uint8_t)(1u << (sw[k].to - netp_ifs));
            net_format_ip(sw[k].addr, ip, sizeof ip);
            klog(KLOG_WARN, "net: %s cannot take over %s (no answer)", sw[k].to->i.name, ip);
            sw[k].to = 0; sw[k].addr = 0;
        }
        int up = sw_up(n);
        if (sw[k].was_up && !up) sw_dns_again(n, now);
        sw[k].was_up = (uint8_t)up;
    }
    int ended = 0;
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (!s->used || (s->type == NET_TCP && !sw_live(s))) { SW(s)->check_end = 0; continue; }
        ended += sw_stranded(s, now);
        if (SW(s)->check_end && sw_live(s) && s->state >= ESTAB) sw_check(s, now);
    }
    if (ended) klog(KLOG_INFO, "net: %d connections ended: their network is gone", ended);
}
