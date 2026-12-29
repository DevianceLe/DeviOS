/* net_bridge.c -- (part of the module net.ko) virtual machines on the home network with addresses of their own.
 *
 * A small bridge between the network card and up to BR_TAPS taps (netbr.h; programs reach them as /dev/net/tun,
 * addons/linux/net_tun.c).  It is on while a tap is open, on the wired card that is in use then.
 *
 *   from the card    for DeviOS's address: DeviOS, as always; for a guest's: that guest; for everybody or a group: both.
 *                    Anything else came in only because the card takes every frame now: dropped.
 *   from a guest     for DeviOS: DeviOS (netp_rx_frame, as if it had come in by the card); for another guest: that one;
 *                    for everybody or a group: all of them and the wire; else the wire.
 *   from DeviOS      netp_tx asks br_tx: for a guest: that guest and not the wire; for everybody or a group: both.
 *
 * DeviOS keeps its interface, its MAC and its address: there is no "br0", nothing is set up again, and with no tap open
 * the way of a frame is the old one plus one comparison.
 *
 * THE CARD has to take frames for a guest's MAC: each driver has a function <driver>_promisc(n, on) (i219.c, aqc113.c, e1000.c,
 * net_rtl.c), looked up by name, so struct netp_drv, which old drivers fill in, stays as it is.  It is asked again twice
 * a second (br_tick): a driver that was loaded again or a card that started again is set again.
 * WI-FI cannot do it: an access point takes frames from the one MAC that signed in.  br_card says so in a sentence.
 *
 * WHAT A GUEST CANNOT DO
 *  - use a MAC of DeviOS's, of another guest's or of the router's, or a group address as its own; it has one MAC at a
 *    time, the one it sent with last;
 *  - send as DeviOS's IP address, in ARP or IPv4 (the router would send DeviOS's frames to the guest);
 *  - talk to the switch itself (01:80:c2:00:00:0x: spanning tree, flow control, sign-in);
 *  - fill the memory: its queue has BR_Q places, taken once when the tap opens; what does not fit is lost, as on a cable.
 *    What it sends is in the card's ring when its call returns;
 *  - hold up the computer: a driver waits, with everything else, while its ring is full.  At 1 Gbit that is no time.  On a
 *    slower link br_room counts what must still be in the ring and lets the guest wait instead; without a link (the ring
 *    would never get empty) its frames for the wire are dropped.
 * A frame of a wrong length does nothing.  The tap goes when the program's file goes, also when the program dies.
 *
 * /proc/vmnet: "card eth0", or "no SENTENCE"; then for each tap
 *   "tap NAME CARD MAC IP received SENT-TO-GUEST sent FROM-GUEST lost QUEUE-FULL refused REFUSED"
 * (IP: what the guest calls itself in ARP, 0.0.0.0 while unknown), so a window can show where the machine is. */
#include "netbr.h"

#define BR_TAPS 4
#define BR_Q    512
#define BR_RING 60                       /* of the 64 places that every driver's ring for sending has */

struct netbr_tap {
    char name[16];
    uint8_t mac[6], has_mac, told;       /* told: log lines about it so far */
    uint32_t ip, r, w;
    uint64_t n_in, n_out, lost, refused;
    void (*kick)(void *arg);
    void *arg;
    uint16_t len[BR_Q];
    uint8_t (*q)[NETBR_FRAME + 2];
};
static struct netbr_tap *br_taps[BR_TAPS];   /* and br_if (net_if.c): the card the bridge is on, 0: it is off */
static uint64_t br_out_us;               /* a slow link: when all that guests sent will be on the wire */
static struct netp_if *br_undo;          /* its driver was away when the bridge went off: tell it when it is back */

/* ------------------------------------------------------------- the card */
static const void *br_filter_fn(const struct netp_if *n)
{
    char s[48];
    ksnprintf(s, sizeof s, "%s_promisc", n->i.driver);
    return mod_symbol(s);
}
static int br_filter(struct netp_if *n, int on)
{
    const void *fn = n->drv ? br_filter_fn(n) : 0;
    return fn ? (int)mod_call(n->owner, fn, (long)(uintptr_t)n, on, 0, 0) : -EOPNOTSUPP;
}

/* the card for a bridge, or 0 and why not, for the user */
static struct netp_if *br_card(const char **why)
{
    struct netp_if *best = 0;
    int wire = 0, wifi = 0;
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (!n->drv || !n->admin_up) continue;
        if (n->i.name[0] == 'w') { wifi |= n->i.link_up && n->i.configured; continue; }
        wire = 1;
        if (br_filter_fn(n) && (!best || netp_if_rank(n) > netp_if_rank(best))) best = n;
    }
    *why = 0;
    if (wifi && (!best || !best->i.link_up)) {
        *why = "This computer is on Wi-Fi. A virtual machine can only have its own address on your network when the computer is connected by cable.";
        return 0;
    }
    if (!best) *why = wire ? "The network card of this computer cannot give a virtual machine its own address."
                           : "This computer has no network card with a cable.";
    return best;
}

static void br_tick(void)
{
    if (br_undo && br_undo->drv) { if (br_undo != br_if) br_filter(br_undo, 0); br_undo = 0; }
    if (br_if && br_if->drv) br_filter(br_if, 1);
}

/* ------------------------------------------------------------ the frames */
static int br_group(const uint8_t *m) { return m[0] & 1; }
static int br_reserved(const uint8_t *m) { return m[0] == 1 && m[1] == 0x80 && m[2] == 0xC2 && !m[3] && !m[4] && m[5] < 16; }
static int br_is(const struct netbr_tap *t, const uint8_t *m) { return t && t->has_mac && !memcmp(t->mac, m, 6); }

static void br_put(struct netbr_tap *t, const uint8_t *f, int len)
{
    if (len > NETBR_FRAME || t->w - t->r >= BR_Q) { t->lost++; return; }
    memcpy(t->q[t->w % BR_Q], f, (size_t)len);
    t->len[t->w % BR_Q] = (uint16_t)len;
    t->n_in++;
    if (t->w++ == t->r) t->kick(t->arg);
}

/* for the guests, except one: 1 when it was for one of them alone */
static int br_guests(const struct netbr_tap *from, const uint8_t *f, int len)
{
    for (int i = 0; i < BR_TAPS; i++) {
        struct netbr_tap *t = br_taps[i];
        if (!t || t == from) continue;
        if (br_group(f)) br_put(t, f, len);
        else if (br_is(t, f)) { br_put(t, f, len); return 1; }
    }
    return 0;
}

/* a frame came in by the bridge's card: 1 when it is for DeviOS too */
static int br_rx(const uint8_t *f, int len)
{
    if (len < 14 || !memcmp(f, br_if->i.mac, 6)) return 1;
    if (br_reserved(f)) return 1;
    for (int i = 0; i < BR_TAPS; i++) if (br_is(br_taps[i], f + 6)) return 0;    /* a guest's own frame, sent back to us */
    br_guests(0, f, len);
    return br_group(f);
}

/* DeviOS sends by the bridge's card: 1 when the wire need not see it */
static int br_tx(const uint8_t *f, int len) { return len >= 14 && br_guests(0, f, len); }

/* may the guest use this MAC?  Its first one, or another than before */
static int br_new_mac(struct netbr_tap *t, const uint8_t *m)
{
    uint8_t gw[6], none[6] = { 0, 0, 0, 0, 0, 0 };
    const char *whose = 0;
    if (br_group(m) || !memcmp(m, none, 6)) return -EINVAL;
    for (int i = 0; i < netp_nifs; i++) if (!memcmp(netp_ifs[i].i.mac, m, 6)) whose = "this computer's";
    for (int i = 0; i < BR_TAPS; i++) if (br_taps[i] != t && br_is(br_taps[i], m)) whose = "another virtual machine's";
    if (br_if->i.gateway && netp_arp_lookup(br_if, br_if->i.gateway, gw) && !memcmp(gw, m, 6)) whose = "the router's";
    char s[18];
    fmt_mac(m, s);
    if (whose) {
        if (t->told < 8) { t->told++; klog(KLOG_WARN, "net: %s: the virtual machine sends with %s address (%s): refused", t->name, whose, s); }
        return -EINVAL;
    }
    memcpy(t->mac, m, 6);
    t->has_mac = 1;
    if (t->told < 8) { t->told++; klog(KLOG_INFO, "net: %s: the virtual machine is %s on %s", t->name, s, br_if->i.name); }
    return 0;
}

/* does it say that it is DeviOS? */
static int br_poses(struct netbr_tap *t, const uint8_t *f, int len)
{
    int type = get_be16(f + 12), l3 = 14;
    if (type == 0x8100 && len >= 18) { type = get_be16(f + 16); l3 = 18; }
    uint32_t ip = 0;
    if (type == 0x0806 && len >= l3 + 28) {
        ip = get_be32(f + l3 + 14);
        if (ip && !netp_holder(ip)) t->ip = ip;
    } else if (type == 0x0800 && len >= l3 + 20) ip = get_be32(f + l3 + 12);
    return ip && netp_holder(ip);
}

/* on the wire, or not at all without one */
static void br_wire(const uint8_t *f, int len)
{
    if (!br_if->i.link_up) return;
    if (br_if->i.mbps && br_if->i.mbps < 1000) {
        uint64_t now = clock_us();
        br_out_us = (br_out_us > now ? br_out_us : now) + (uint64_t)(len + 24) * 8 / br_if->i.mbps;
    }
    netp_tx_card(br_if, f, len);
}
static int br_room(const struct netbr_tap *t, int frames)
{
    (void)t;
    int mbps = br_if ? br_if->i.mbps : 0;
    if (!mbps || mbps >= 1000 || !br_if->i.link_up) return 1;
    uint64_t now = clock_us(), left = br_out_us > now ? br_out_us - now : 0, one = 1538 * 8 / (uint64_t)mbps;
    return !left || left + (uint64_t)frames * one <= BR_RING * one;
}

static int br_send(struct netbr_tap *t, const uint8_t *f, int len)
{
    const char *why = 0;
    if (!br_if || len < 14 || len > (get_be16(f + 12) == 0x8100 ? NETBR_FRAME : NETBR_FRAME - 4)) why = "its length";
    else if (!br_is(t, f + 6) && br_new_mac(t, f + 6)) why = "";              /* br_new_mac said it */
    else if (br_poses(t, f, len)) why = "it has this computer's IP address";
    else if (br_reserved(f)) why = "it is for the network switch alone";
    if (why) {
        t->refused++;
        if (*why && t->told < 8) {
            t->told++;
            klog(KLOG_INFO, "net: %s: a frame of the virtual machine is refused: %s (%d bytes, type %04x)", t->name, why, len, len < 14 ? 0 : get_be16(f + 12));
        }
        return -EINVAL;
    }
    t->n_out++;
    int ours = !memcmp(f, br_if->i.mac, 6);
    if (!ours && !br_guests(t, f, len)) br_wire(f, len);
    if (ours || br_group(f)) netp_rx_frame(br_if, f, len);
    return 0;
}

static int br_recv(struct netbr_tap *t, uint8_t *f, int cap)
{
    if (t->r == t->w) return 0;
    int k = (int)(t->r % BR_Q), len = t->len[k];
    if (len > cap) len = cap;
    memcpy(f, t->q[k], (size_t)len);
    t->r++;
    return len;
}
static int br_waiting(const struct netbr_tap *t) { return (int)(t->w - t->r); }

/* ---- a download in big pieces ----
 * Each frame that QEMU reads costs a system call, an interrupt for the guest and the guest's way through its network, all the same for 1 and for
 * 40 frames.  So while one is on its way the frames that arrive wait in the queue, and the next read takes all of them that follow each other in one TCP
 * connection as one piece, as Linux does for its own (GRO).  Nothing waits for a second frame: a single one goes as it came.
 * A frame is taken in only if it is exactly what the sender's network card would have cut from the piece: same addresses, ports, window, acknowledgement
 * and options, the next bytes, no other flags, and right checksums (the guest does not look at them again). */
struct br_seg { int v6, l4, hl, data; uint32_t seq; };              /* data: how many bytes; the frame may be padded */

static uint64_t br_sum(const uint8_t *p, int len, uint64_t s)       /* as the processor reads words; br_fold makes 16 bits of it */
{
    uint64_t v;
    uint32_t w;
    uint16_t h;
    for (; len >= 8; p += 8, len -= 8) { memcpy(&v, p, 8); s += v; s += s < v; }
    if (len >= 4) { memcpy(&w, p, 4); s += w; s += s < w; p += 4; len -= 4; }
    if (len >= 2) { memcpy(&h, p, 2); s += h; s += s < h; p += 2; len -= 2; }
    if (len) { s += p[0]; s += s < p[0]; }
    return s;
}
static uint16_t br_fold(uint64_t s)
{
    s = (s & 0xFFFFFFFFu) + (s >> 32);
    s = (s & 0xFFFFFFFFu) + (s >> 32);
    s = (s & 0xFFFF) + (s >> 16);
    s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)((s & 0xFFFF) + (s >> 16));
}
/* the pseudo header of len bytes of TCP */
static uint64_t br_pseudo(const uint8_t *ip, int v6, int len)
{
    uint8_t e[4] = { 0, 6, (uint8_t)(len >> 8), (uint8_t)len };
    return br_sum(e, 4, br_sum(ip + (v6 ? 8 : 12), v6 ? 32 : 8, 0));
}
/* TCP data that a piece may be made of? */
static int br_seg(const uint8_t *f, int len, int kinds, struct br_seg *s)
{
    int type = get_be16(f + 12), l;
    const uint8_t *ip = f + 14;
    if (type == 0x0800 && (kinds & 1) && len >= 54) {
        l = get_be16(ip + 2);
        if (ip[0] != 0x45 || ip[9] != 6 || (get_be16(ip + 6) & 0x3FFF) || (ip[1] & 3) == 3 || l > len - 14 || l < 40 || br_fold(br_sum(ip, 20, 0)) != 0xFFFF) return 0;
        s->v6 = 0;
        s->l4 = 34;
        l -= 20;
    } else if (type == 0x86DD && (kinds & 2) && len >= 74) {
        l = get_be16(ip + 4);
        if ((ip[0] >> 4) != 6 || ip[6] != 6 || (ip[1] & 0x30) == 0x30 || l > len - 54 || l < 20) return 0;
        s->v6 = 1;
        s->l4 = 54;
    } else return 0;
    const uint8_t *tcp = f + s->l4;
    int thl = (tcp[12] >> 4) * 4;
    if (thl < 20 || l <= thl || (tcp[13] & ~0x08) != 0x10) return 0;                 /* ACK, and perhaps PSH; there is data */
    if (br_fold(br_sum(tcp, l, br_pseudo(ip, s->v6, l))) != 0xFFFF) return 0;
    s->hl = s->l4 + thl;
    s->data = l - thl;
    s->seq = get_be32(tcp + 4);
    return 1;
}
/* do the headers differ only in what each frame has of its own: length, number, sums, the place in the stream, PSH? */
static int br_same(const uint8_t *a, const uint8_t *b, const struct br_seg *s, int k)
{
    const uint8_t *x = a + s->l4, *y = b + s->l4;
    if (memcmp(a, b, 16)) return 0;
    if (s->v6 ? memcmp(a + 14, b + 14, 4) || memcmp(a + 20, b + 20, 34) : memcmp(a + 20, b + 20, 4) || memcmp(a + 26, b + 26, 8)) return 0;
    if (!s->v6 && !(a[20] & 0x40) && (uint16_t)(get_be16(a + 18) + k) != get_be16(b + 18)) return 0;     /* may be cut on the way: numbered in a row */
    return !memcmp(x, y, 4) && !memcmp(x + 8, y + 8, 5) && !memcmp(x + 14, y + 14, 2) && !memcmp(x + 18, y + 18, (size_t)(s->hl - s->l4 - 18));
}
static int br_recv_big(struct netbr_tap *t, uint8_t *f, int cap, int kinds, struct netbr_gso *g)
{
    struct br_seg s, n;
    int len = br_recv(t, f, cap), at, mss, psh = 0;
    g->frames = 1;
    if (t->r == t->w || !kinds || cap < NETBR_FRAME || !br_seg(f, len, kinds, &s)) return len;
    mss = s.data;
    at = s.hl + mss;
    if (cap > s.l4 - (s.v6 ? 0 : 20) + 65535) cap = s.l4 - (s.v6 ? 0 : 20) + 65535;           /* the IP header's length has 16 bits */
    while (t->r != t->w && at - s.hl == mss * g->frames) {                   /* after a shorter one the piece ends */
        const uint8_t *b = t->q[t->r % BR_Q];
        if (!br_seg(b, t->len[t->r % BR_Q], kinds, &n) || n.v6 != s.v6 || n.hl != s.hl || n.data > mss || at + n.data > cap ||
            n.seq != s.seq + (uint32_t)(at - s.hl) || (f[s.l4 + 13] & 8) || !br_same(f, b, &s, g->frames)) break;
        memcpy(f + at, b + n.hl, (size_t)n.data);
        at += n.data;
        if (b[n.l4 + 13] & 8) psh = 1;
        t->r++;
        g->frames++;
        if (psh) break;
    }
    if (g->frames == 1) return len;
    uint8_t *ip = f + 14, *tcp = f + s.l4;
    if (s.v6) put_be16(ip + 4, (uint16_t)(at - s.l4));
    else {
        put_be16(ip + 2, (uint16_t)(at - 14));
        put_be16(ip + 10, 0);
        uint16_t c = (uint16_t)~br_fold(br_sum(ip, 20, 0));
        memcpy(ip + 10, &c, 2);
    }
    if (psh) tcp[13] |= 8;
    uint16_t c = br_fold(br_pseudo(ip, s.v6, at - s.l4));
    memcpy(tcp + 16, &c, 2);
    g->v6 = s.v6;
    g->hdr_len = s.hl;
    g->size = mss;
    g->csum_start = s.l4;
    g->csum_off = 16;
    return at;
}

/* --------------------------------------------------------------- the taps */
static int br_named(const char *s)
{
    for (int i = 0; i < BR_TAPS; i++) if (br_taps[i] && !strcmp(br_taps[i]->name, s)) return 1;
    for (int i = 0; i < netp_nifs; i++) if (!strcmp(netp_ifs[i].i.name, s)) return 1;
    return 0;
}

static struct netbr_tap *br_open(const char *want, char *name, void (*kick)(void *arg), void *arg, int *err)
{
    int slot = -1, any = !*want || !strcmp(want, "tap%d");
    const char *why;
    *err = -EINVAL;
    if (strlen(want) > 15) return 0;
    for (const char *p = want; !any && *p; p++)
        if (!k_isalnum(*p) && *p != '-' && *p != '_' && *p != '.') return 0;
    for (int i = 0; i < BR_TAPS && slot < 0; i++) if (!br_taps[i]) slot = i;
    *err = -EBUSY;
    if (slot < 0) return 0;
    if (!any) strlcpy(name, want, 16);
    else for (int i = 0; i <= BR_TAPS; i++) { ksnprintf(name, 16, "tap%d", i); if (!br_named(name)) break; }
    if (br_named(name)) return 0;
    struct netp_if *n = br_if ? br_if : br_card(&why);
    if (!n) {
        klog(KLOG_WARN, "net: %s: %s", name, why);
        *err = -EOPNOTSUPP;
        return 0;
    }
    struct netbr_tap *t = kzalloc(sizeof *t);
    if (t) t->q = kmalloc(BR_Q * sizeof *t->q);
    if (!t || !t->q) { kmfree(t); *err = -ENOMEM; return 0; }
    strlcpy(t->name, name, sizeof t->name);
    t->kick = kick;
    t->arg = arg;
    br_taps[slot] = t;
    if (!br_if) {
        br_if = n;
        int rc = br_filter(n, 1);
        klog(rc ? KLOG_WARN : KLOG_INFO, "net: a bridge for virtual machines on %s: on%s", n->i.name, rc ? ", but the card does not answer yet" : "");
    }
    klog(KLOG_INFO, "net: %s: a virtual machine's cable, on %s", t->name, n->i.name);
    *err = 0;
    return t;
}

static void br_close(struct netbr_tap *t)
{
    int left = 0;
    for (int i = 0; i < BR_TAPS; i++) {
        if (br_taps[i] == t) br_taps[i] = 0;
        left += br_taps[i] != 0;
    }
    klog(KLOG_INFO, "net: %s is gone (%llu frames to the virtual machine, %llu from it, %llu lost, %llu refused)", t->name,
         (unsigned long long)t->n_in, (unsigned long long)t->n_out, (unsigned long long)t->lost, (unsigned long long)t->refused);
    kmfree(t->q);
    kmfree(t);
    if (left || !br_if) return;
    struct netp_if *n = br_if;
    br_if = 0;
    if (br_filter(n, 0)) br_undo = n;
    klog(KLOG_INFO, "net: the bridge on %s is off", n->i.name);
}

const struct netbr_ops netp_bridge_ops = {
    .version = NETBR_VERSION, .size = sizeof(struct netbr_ops),
    .open = br_open, .close = br_close, .room = br_room, .send = br_send, .recv = br_recv, .waiting = br_waiting,
    .recv_big = br_recv_big,
};

/* ------------------------------------------------------------ /proc/vmnet */
static ssize_t br_text(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char b[1024], mac[18], ip[16];
    const char *why = 0;
    struct netp_if *c = br_if ? br_if : br_card(&why);
    int o = c ? ksnprintf(b, sizeof b, "card %s\n", c->i.name) : ksnprintf(b, sizeof b, "no %s\n", why);
    for (int i = 0; i < BR_TAPS; i++) {
        const struct netbr_tap *t = br_taps[i];
        if (!t || (size_t)o > sizeof b - 200) continue;
        fmt_mac(t->mac, mac);
        net_format_ip(t->ip, ip, sizeof ip);
        o += ksnprintf(b + o, sizeof b - (size_t)o, "tap %s %s %s %s received %llu sent %llu lost %llu refused %llu\n", t->name, br_if->i.name, mac, ip,
                       (unsigned long long)t->n_in, (unsigned long long)t->n_out, (unsigned long long)t->lost, (unsigned long long)t->refused);
    }
    if (off >= (uint64_t)o) return 0;
    if (n > (size_t)o - (size_t)off) n = (size_t)o - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
NL_OP_READ(br_text, br_text_nl)                         /* smp-net: with the network's lock (net_lock.c) */
static const struct vfs_node_ops br_status_ops = { .read = br_text_nl };

static void br_init(struct module *self) { vfs_synth_node_mod(NETBR_STATUS, S_IFREG | 0444, 0, &br_status_ops, 0, self); }
