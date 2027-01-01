/* net_sock.c -- UDP and TCP sockets (net.h).
 *
 * As many sockets as memory holds: they come in blocks of 64, a new block when
 * every socket is taken (socks-grow; the block machinery is below struct sock).
 * A slot's buffers (512 KiB receive ring, 32 KiB send ring) come from kmalloc
 * the first time the slot is used and stay with the slot, so opening and
 * closing sockets never churns the heap.
 *
 * TCP (RFC 793/9293): active and passive open, MSS option (1460 out), window
 * scaling (RFC 7323: we offer shift 4 and take the peer's), a receive window
 * of up to 512 KiB (the free part of the ring; 65535 bytes when the peer does
 * not scale), out-of-order segments kept in the ring (up to 8 holes),
 * RFC 6298 retransmission timer (min 200 ms, max 60 s, Karn), slow start and
 * congestion avoidance, fast retransmit/recovery on 3 duplicate ACKs,
 * zero-window probes, FIN/RST handling.  Listening sockets (net_listen,
 * net_accept: the contract's stretch goal) are written but compiled only
 * with -DNETP_LISTEN, for size; without it they return -EOPNOTSUPP.  A connection that reaches TIME_WAIT
 * after net_close gives its slot back at once and lives on for 2 s as a
 * 4-tuple in a separate table (it re-ACKs a retransmitted FIN).
 * ACKs for received data go out once per poll (all segments of a burst are
 * acknowledged by one ACK) and after every 16 full segments within a burst,
 * immediately for out-of-order data and FINs; a reader that frees a quarter
 * of the ring sends the window update at once instead of at the next poll.
 *
 * Why the big window: the network runs from the
 * main loop's poll, once per pass, so the round trip the sender sees is a
 * whole pass (a redraw, a disk write).  Throughput is at most window / pass:
 * 64 KiB per 20-60 ms pass is 1-3 MB/s; 512 KiB is past 100 Mb/s line rate.
 * The NIC drivers keep 512 receive buffers so a window's worth fits.
 *
 * UDP: datagrams up to 1472 bytes, queued as records in the receive ring. */
#include <stdint.h>
#include "klib.h"
#include "task.h"
#include "clock.h"
#include "tls.h"
#include "net_priv.h"

#define NSOCK 64                  /* a block of sockets; socks[] below is block 0 */
#define RXCAP (512u << 10)        /* a power of two (the ring masks) */
#define WSHIFT 4                  /* our window scale: 65535 << 4 > RXCAP */
#define TXCAP 32768u
#define NTW   64
enum { CLOSED, LISTEN, SYN_SENT, SYN_RCVD, ESTAB, FIN_WAIT1, FIN_WAIT2, CLOSE_WAIT, CLOSING, LAST_ACK, TIME_WAIT };
#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10
#define LT(a, b) ((int32_t)((a) - (b)) < 0)
#define LE(a, b) ((int32_t)((a) - (b)) <= 0)

struct sock {
    uint8_t used, type, state, orphan, fin_rcvd, fin_queued, ack_now, rtt_on, recovery, dupacks, retries, accepted;
    int err, parent, backlog;
    uint32_t laddr, raddr;
    uint16_t lport, rport, mss;
    uint8_t *rx, *tx;
    uint32_t rx_head, rx_len, tx_head, tx_len;
    uint32_t iss, snd_una, snd_nxt, snd_max, snd_wnd, snd_wl1, snd_wl2, rcv_nxt, rcv_adv;
    uint32_t cwnd, ssthresh, recover, fin_seq, srtt, rttvar, rto, rtt_seq, retransmits;
    uint8_t fin_ooo, nooo, snd_ws, rcv_ws, ws_peer;   /* window scale shifts; the peer's SYN offered one */
    uint32_t ack_seq;                                 /* rcv_nxt the last ACK carried */
    uint64_t rtt_t0, rto_at, close_at;
    struct { uint32_t a, b; } ooo[8];
};
static struct sock socks[NSOCK];
/* net_switch.c, beside struct sock so its shape stays: the check after its address moved, since when
 * nobody has that address, autosrc: net_connect picked it (not a bind), told: a UDP socket got its error */
struct sock_sw { uint64_t check_end, check_next, gone; uint8_t checks, autosrc, told; };
static struct sock_sw ssw[NSOCK];
/* the last DNS questions: asked again when the interface they left on is lost right after */
static struct { const struct netp_if *via; uint64_t t; uint32_t to; int sock, len; uint16_t lport; uint8_t d[512]; } dnsq[4];
static unsigned dnsq_n;
static struct { uint32_t laddr, raddr, snd, rcv; uint16_t lport, rport; uint64_t until; } tw[NTW];
static struct sock *nf_hit;                                  /* smp-net: the socket the last segment was for (net_fast.c) */

/* 32 KB on the way are 700 Mbit/s when the answer takes 0.38 ms, and it does at 10 Gbit/s: both cards wait for
 * more frames before they interrupt.  A connection over an interface of 2500 Mbit/s or more gets 512 KB once a program
 * fills its 32, and its window opens by what was answered, not by the number of answers (Linux answers up to 64 KB at
 * once); every other one stays as it was.  Beside struct sock like ssw. */
/* windscribe: SO_MARK (linux.ko through netvpn.h): ip rules with fwmark see it, the kill switch lets it out.  Beside
 * struct sock like ssw */
static uint32_t sock_mark[NSOCK];

#define TX_FAST 6                                            /* net-10g: 2 MB (it was 4, 512 KB); tx_grow falls back to TX_FAST0 */
#define TX_FAST0 4
/* a card that had no room for a segment (cdc-ncm's send blocks full: -ENOBUFS) */
static uint8_t tx_stalled[NSOCK];
static int tx_busy(int rc) { return rc == -ENOBUFS || rc == -EBUSY || rc == -EAGAIN; }
static uint8_t tx_shift[NSOCK];                              /* the send ring has TXCAP << this */
static uint64_t tx_from;                                     /* not before this: netp_sock_tick */

/* socks-grow ("No limited sockets"): past the 64 above, sockets come in blocks of 64, made when
 * every socket is taken and kept, with their sockets' buffers, for the next ones; memory is the only limit.  socks[] and
 * its companions ssw, sock_mark, tx_stalled and tx_shift stay as they are, as block 0: a live swap adopts variables by
 * name and refuses one whose size changed (module.c).  Block k (k >= 1) is sock_dir[k - 1]; a handle stays an index,
 * socket i is place i % 64 of block i / 64.  A block starts at a multiple of SOCK_ALIGN, so a socket's block (and with
 * it its index and its companions) is its address rounded down.  Blocks are never given back. */
#define SOCK_ALIGN 32768u
struct sock_block {
    struct sock s[NSOCK];
    struct sock_sw sw[NSOCK];
    uint32_t mark[NSOCK];
    uint8_t stalled[NSOCK], shift[NSOCK];
    int base;                                                /* the index of s[0] */
};
_Static_assert(sizeof(struct sock_block) <= SOCK_ALIGN, "a block fits in its alignment");
static struct sock_block **sock_dir;                         /* the blocks after block 0; the directory grows too */
static int sock_nblk, sock_dir_cap;                          /* blocks in sock_dir, and its room */
static uint64_t sock_grow_said;                              /* when "sockets in use" was last logged */
#define NSOCKS (NSOCK * (1 + sock_nblk))                     /* every socket there is: 0 .. NSOCKS - 1 */
#define TW_H 0x40000000                                      /* net_sock_list's handles for tw[]: past any socket's */
static inline struct sock *SK(int i) { return i < NSOCK ? &socks[i] : &sock_dir[i / NSOCK - 1]->s[i % NSOCK]; }
static inline int in0(const struct sock *s) { return (uintptr_t)s - (uintptr_t)socks < sizeof socks; }
static inline struct sock_block *BLK(const struct sock *s) { return (struct sock_block *)((uintptr_t)s & ~(uintptr_t)(SOCK_ALIGN - 1)); }
static inline int SIX(const struct sock *s) { return in0(s) ? (int)(s - socks) : BLK(s)->base + (int)(s - BLK(s)->s); }
static inline struct sock_sw *SW(const struct sock *s) { return in0(s) ? &ssw[s - socks] : &BLK(s)->sw[s - BLK(s)->s]; }
static inline uint32_t *MARK(const struct sock *s) { return in0(s) ? &sock_mark[s - socks] : &BLK(s)->mark[s - BLK(s)->s]; }
static inline uint8_t *STALL(const struct sock *s) { return in0(s) ? &tx_stalled[s - socks] : &BLK(s)->stalled[s - BLK(s)->s]; }
static inline uint8_t *SHIFT(const struct sock *s) { return in0(s) ? &tx_shift[s - socks] : &BLK(s)->shift[s - BLK(s)->s]; }
#define TXC(s) (TXCAP << *SHIFT(s))
static struct sock *S(net_sock s) { return s >= 0 && s < NSOCKS && SK(s)->used ? SK(s) : 0; }
static void vpn_sock_mark(int ns, uint32_t mark) { struct sock *s = S(ns); if (s) *MARK(s) = mark; }
static void ring_w(uint8_t *r, uint32_t cap, uint32_t pos, const uint8_t *d, uint32_t n)
{
    pos &= cap - 1;
    uint32_t k = n < cap - pos ? n : cap - pos;
    memcpy(r + pos, d, k);
    memcpy(r, d + k, n - k);
}
static void ring_r(const uint8_t *r, uint32_t cap, uint32_t pos, uint8_t *d, uint32_t n)
{
    pos &= cap - 1;
    uint32_t k = n < cap - pos ? n : cap - pos;
    memcpy(d, r + pos, k);
    memcpy(d + k, r, n - k);
}

/* one more block when every socket is taken */
static int sock_grow(void)
{
    if (NSOCKS + NSOCK > TW_H) return -ENOBUFS;
    if (sock_nblk == sock_dir_cap) {
        int cap = sock_dir_cap ? 2 * sock_dir_cap : 16;
        struct sock_block **d = kmalloc((size_t)cap * sizeof *d), **was = sock_dir;
        if (!d) return -ENOBUFS;
        for (int k = 0; k < sock_nblk; k++) d[k] = sock_dir[k];
        sock_dir = d; sock_dir_cap = cap;
        kmfree(was);
    }
    uint8_t *m = kzalloc(sizeof(struct sock_block) + SOCK_ALIGN);
    if (!m) return -ENOBUFS;
    struct sock_block *b = (struct sock_block *)(((uintptr_t)m + SOCK_ALIGN - 1) & ~(uintptr_t)(SOCK_ALIGN - 1));
    b->base = NSOCKS;
    sock_dir[sock_nblk++] = b;
    return 0;
}
static int sock_new(int type)
{
    int grew = 0;
    for (int i = 0;; i++) {
        if (i == NSOCKS) { if (sock_grow()) return -ENOBUFS; grew = 1; }
        struct sock *s = SK(i);
        if (s->used) continue;
        if (!s->rx) s->rx = kmalloc(RXCAP);
        if (*SHIFT(s)) { kmfree(s->tx); s->tx = 0; *SHIFT(s) = 0; }
        *STALL(s) = 0;
        if (!s->tx) s->tx = kmalloc(TXCAP);
        if (!s->rx || !s->tx) return -ENOBUFS;
        uint8_t *rx = s->rx, *tx = s->tx;
        memset(s, 0, sizeof *s);
        s->rx = rx; s->tx = tx;
        memset(SW(s), 0, sizeof(struct sock_sw));
        *MARK(s) = 0;
        s->used = 1; s->type = (uint8_t)type; s->parent = -1; s->rto = 1000; s->mss = 536;
        if (grew && NSOCKS > 256 && (!sock_grow_said || clock_ms() - sock_grow_said >= 60000)) {    /* growth shows, once a minute */
            sock_grow_said = clock_ms() ? clock_ms() : 1;
            klog(KLOG_INFO, "net: %d sockets in use", netp_sock_count());
        }
        return i;
    }
}
int netp_sock_count(void)
{
    int n = 0;
    for (int i = 0; i < NSOCKS; i++) n += SK(i)->used;
    return n;
}
/* linux.ko's fence looks this up (ux_fence.c): the network's sockets are no fixed 64 that it has to keep free for others */
int netp_sock_grows(void) { return 1; }
/* heap held by socket buffers (they stay with their slot): leak checks */
uint64_t netp_sock_heap(void)
{
    uint64_t n = (uint64_t)sock_nblk * (sizeof(struct sock_block) + SOCK_ALIGN) + (uint64_t)sock_dir_cap * sizeof *sock_dir;   /* the blocks too */
    for (int i = 0; i < NSOCKS; i++) { struct sock *s = SK(i); n += (s->rx ? RXCAP : 0) + (s->tx ? TXC(s) : 0); }
    return n;
}

static int port_used(int type, uint16_t p)
{
    for (int i = 0; i < NSOCKS; i++) { struct sock *s = SK(i); if (s->used && s->type == type && s->lport == p) return 1; }
    if (type == NET_TCP) for (int i = 0; i < NTW; i++) if (tw[i].until && tw[i].lport == p) return 1;
    return 0;
}
/* a port a program names: a TCP one is taken only by a socket that listens or is about to.  What is left of the connections of a server that has just ended
 * (TIME_WAIT, a client that is still there) does not keep it from starting again, as with Linux's SO_REUSEADDR */
static int port_bound(int type, uint16_t p)
{
    for (int i = 0; i < NSOCKS; i++) { struct sock *s = SK(i); if (s->used && s->type == type && s->lport == p && (type != NET_TCP || !s->rport)) return 1; }
    return 0;
}
static uint16_t ephemeral(int type)
{
    for (int t = 0; t < 1000; t++) {
        uint16_t p = (uint16_t)(49152 + rng_u32() % 16384);
        if (!port_used(type, p)) return p;
    }
    return 0;
}

/* ------------------------------------------------------------- TCP out */
static uint32_t rcv_wnd(struct sock *s)
{
    uint32_t w = RXCAP - s->rx_len, cap = 65535u << s->rcv_ws;
    w = w > cap ? cap : w;
    return w >> s->rcv_ws << s->rcv_ws;           /* what the scaled field can say */
}

static int tcp_raw(uint32_t src, uint32_t dst, uint16_t sp, uint16_t dp, uint32_t seq, uint32_t ack, int flags,
                   uint32_t wnd, struct sock *s, uint32_t off, int len)
{
    static uint8_t own[NETP_FRAME];
    uint8_t *f = netp_buf(own, NETP_IPH + 28 + len), *t = f + NETP_IPH;
    /* a SYN offers window scaling; a SYN-ACK only when the peer's SYN did */
    int ws = (flags & F_SYN) && (!(flags & F_ACK) || (s && s->ws_peer));
    int hl = flags & F_SYN ? (ws ? 28 : 24) : 20;
    put_be16(t, sp); put_be16(t + 2, dp); put_be32(t + 4, seq); put_be32(t + 8, flags & F_ACK ? ack : 0);
    t[12] = (uint8_t)(hl / 4 << 4); t[13] = (uint8_t)flags; put_be16(t + 14, (uint16_t)(wnd > 65535 ? 65535 : wnd));
    put_be32(t + 16, 0);
    if (flags & F_SYN) { t[20] = 2; t[21] = 4; put_be16(t + 22, (uint16_t)netp_mss(src, dst)); }
    if (ws) { t[24] = 1; t[25] = 3; t[26] = 3; t[27] = WSHIFT; }
    if (len) ring_r(s->tx, TXC(s), s->tx_head + off, t + hl, (uint32_t)len);
    put_be16(t + 16, netp_csum(t, hl + len, netp_pseudo(src, dst, 6, hl + len)));
    uint32_t om = vpn_mark_now;
    if (s) vpn_mark_now = *MARK(s);
    int rc = netp_ip_out(0, src, dst, 0, 6, f, hl + len);
    vpn_mark_now = om;
    return rc;
}
static int tcp_seg(struct sock *s, uint32_t seq, int flags, uint32_t off, int len)
{
    uint32_t w = rcv_wnd(s);
    if (flags & F_SYN) w = w > 65535 ? 65535 : w;    /* a SYN's window is never scaled */
    int rc = tcp_raw(s->laddr, s->raddr, s->lport, s->rport, seq, s->rcv_nxt, flags, flags & F_SYN ? w : w >> s->rcv_ws, s, off, len);
    if (tx_busy(rc)) { if (flags & F_ACK) s->ack_now = 1; return rc; }    /* not sent: the ACK goes with the next round */
    s->rcv_adv = s->rcv_nxt + w;
    if (flags & F_ACK) { s->ack_now = 0; s->ack_seq = s->rcv_nxt; }
    return rc;
}

void netp_more(struct netp_if *n, int on);                   /* net_if.c */
static void tcp_burst(struct sock *s);
static void tcp_output(struct sock *s)
{
    struct netp_if *via = *SHIFT(s) ? netp_holder(s->laddr) : 0;
    if (via) netp_more(via, 1);
    tcp_burst(s);
    if (via) netp_more(via, 0);
}
static void tcp_burst(struct sock *s)
{
    if (s->state < ESTAB || s->state == TIME_WAIT || s->state == FIN_WAIT2) return;
    uint32_t wnd = s->snd_wnd < s->cwnd ? s->snd_wnd : s->cwnd;
    for (int burst = 0; burst < 48; burst++) {
        uint32_t off = s->snd_nxt - s->snd_una;
        if (off > s->tx_len) return;                       /* the FIN is out */
        uint32_t avail = s->tx_len - off, room = wnd > off ? wnd - off : 0;
        uint32_t len = avail < room ? avail : room;
        if (len > s->mss) len = s->mss;
        else if (len < avail && off && *SHIFT(s)) return;                       /* the window's odd end: with the next answer, in a full segment */
        int fin = s->fin_queued && off + len == s->tx_len;
        if (!len && !fin) {
            if (avail && !s->rto_at) s->rto_at = clock_ms() + s->rto;     /* zero window: probe later */
            return;
        }
        if (tx_busy(tcp_seg(s, s->snd_nxt, F_ACK | (fin ? F_FIN : 0) | (len && off + len == s->tx_len ? F_PSH : 0), off, (int)len))) {
            *STALL(s) = 1;                                 /* the card had no room: again from the next round */
            if (!s->rto_at) s->rto_at = clock_ms() + s->rto;
            return;
        }
        if (!s->rtt_on && len && !LT(s->snd_nxt, s->snd_max)) { s->rtt_on = 1; s->rtt_seq = s->snd_nxt; s->rtt_t0 = clock_us(); }
        s->snd_nxt += len + (uint32_t)fin;
        if (LT(s->snd_max, s->snd_nxt)) s->snd_max = s->snd_nxt;
        if (!s->rto_at) s->rto_at = clock_ms() + s->rto;
        if (fin) return;
    }
}

static void sock_free(struct sock *s) { s->used = 0; s->state = CLOSED; }
static void tw_add(struct sock *s)
{
    int k = 0;
    for (int i = 0; i < NTW; i++) {
        if (!tw[i].until) { k = i; break; }
        if (tw[i].until < tw[k].until) k = i;
    }
    tw[k].laddr = s->laddr; tw[k].raddr = s->raddr; tw[k].lport = s->lport; tw[k].rport = s->rport;
    tw[k].snd = s->snd_nxt; tw[k].rcv = s->rcv_nxt; tw[k].until = clock_ms() + 2000;
}
/* the connection is over: errors wake the owner; orphans give the slot back */
static void tcp_done(struct sock *s, int err)
{
    if (err && !s->err) s->err = err;
    if (s->state == TIME_WAIT) tw_add(s);
    s->state = CLOSED;
    s->rto_at = 0;
    if (s->orphan) sock_free(s);
}
static void enter_tw(struct sock *s)
{
    tcp_seg(s, s->snd_nxt, F_ACK, 0, 0);                  /* the last ACK (TIME_WAIT sends no more) */
    s->state = TIME_WAIT;
    s->rto_at = 0;
    if (s->orphan) { tw_add(s); sock_free(s); }
    else s->close_at = clock_ms() + 2000;
}

/* ------------------------------------------------------------- TCP in */
static void rtt_sample(struct sock *s)
{
    uint32_t r = (uint32_t)((clock_us() - s->rtt_t0) / 1000);
    if (!s->srtt) { s->srtt = r ? r : 1; s->rttvar = r / 2; }
    else {
        uint32_t d = s->srtt > r ? s->srtt - r : r - s->srtt;
        s->rttvar = (3 * s->rttvar + d) / 4;
        s->srtt = (7 * s->srtt + r) / 8;
        if (!s->srtt) s->srtt = 1;
    }
    uint32_t rto = s->srtt + (4 * s->rttvar > 1 ? 4 * s->rttvar : 1);
    s->rto = rto < 200 ? 200 : rto > 60000 ? 60000 : rto;
    s->rtt_on = 0;
}

/* a SYN's options: MSS, and window scale (s->ws_peer, s->snd_ws) */
static void parse_mss(struct sock *s, const uint8_t *t, int hl)
{
    s->ws_peer = 0; s->snd_ws = 0;
    for (int i = 20; i + 1 < hl;) {
        if (t[i] == 0) break;
        if (t[i] == 1) { i++; continue; }
        if (t[i] == 2 && t[i + 1] == 4 && i + 4 <= hl) {
            int m = get_be16(t + i + 2), most = netp_mss(s->laddr, s->raddr);
            s->mss = (uint16_t)(m < 64 ? 64 : m > most ? most : m);
        }
        if (t[i] == 3 && t[i + 1] == 3 && i + 3 <= hl) { s->ws_peer = 1; s->snd_ws = t[i + 2] > 14 ? 14 : t[i + 2]; }
        if (t[i + 1] < 2) break;
        i += t[i + 1];
    }
}

static void got_fin(struct sock *s)
{
    s->rcv_nxt++;
    s->fin_rcvd = 1;
    s->fin_ooo = 0;
    s->ack_now = 2;
    if (s->state == ESTAB || s->state == SYN_RCVD) s->state = CLOSE_WAIT;
    else if (s->state == FIN_WAIT1) s->state = CLOSING;
    else if (s->state == FIN_WAIT2) enter_tw(s);
}

static void data_in(struct sock *s, uint32_t seq, const uint8_t *d, uint32_t len)
{
    if (LT(seq, s->rcv_nxt)) {
        uint32_t skip = s->rcv_nxt - seq;
        if (skip >= len) { s->ack_now = 2; return; }
        d += skip; len -= skip; seq = s->rcv_nxt;
    }
    uint32_t wnd = RXCAP - s->rx_len, off = seq - s->rcv_nxt;
    if (off >= wnd) { s->ack_now = 2; return; }
    if (len > wnd - off) len = wnd - off;
    ring_w(s->rx, RXCAP, s->rx_head + s->rx_len + off, d, len);
    if (off) {                                            /* out of order: remember the range */
        uint32_t a = seq, b = seq + len;
        int k = 0;
        for (int i = 0; i < s->nooo; i++) {
            if (LT(b, s->ooo[i].a) || LT(s->ooo[i].b, a)) { s->ooo[k++] = s->ooo[i]; continue; }
            if (LT(s->ooo[i].a, a)) a = s->ooo[i].a;
            if (LT(b, s->ooo[i].b)) b = s->ooo[i].b;
        }
        s->nooo = (uint8_t)k;
        if (k < 8) { s->ooo[k].a = a; s->ooo[k].b = b; s->nooo++; }
        s->ack_now = 2;
        return;
    }
    s->rx_len += len;
    s->rcv_nxt += len;
    for (int again = 1; again;) {
        again = 0;
        for (int i = 0; i < s->nooo; i++) {
            if (LT(s->rcv_nxt, s->ooo[i].a)) continue;
            if (LT(s->rcv_nxt, s->ooo[i].b)) { s->rx_len += s->ooo[i].b - s->rcv_nxt; s->rcv_nxt = s->ooo[i].b; }
            s->ooo[i] = s->ooo[--s->nooo];
            again = 1;
            break;
        }
    }
    if (s->orphan) { s->rx_head += s->rx_len; s->rx_len = 0; }
    if (!s->ack_now) s->ack_now = 1;
    if (s->rcv_nxt - s->ack_seq >= 16u * s->mss) tcp_seg(s, s->snd_nxt, F_ACK, 0, 0);   /* a long burst: keep the sender going */
}

/* net-10g: the connection find() found last, tried first (a stream's frames come one after another, and each is looked up
 * twice: net_fast.c's nf_frame_ok and netp_tcp_input).  A slot's memory is never given back, so the pointer stays safe; a slot
 * that is another connection now does not match.  find_hits: answered so, and all lookups for a connection (/proc/netfast) */
static struct sock *find_last;
static uint64_t find_hits[2];
static int find_is(const struct sock *s, uint32_t src, uint32_t dst, uint16_t sp, uint16_t dp)
{
    return s->used && s->type == NET_TCP && s->state != LISTEN && s->state != CLOSED && s->lport == dp && s->rport == sp &&
           s->raddr == src && s->laddr == dst;
}
static struct sock *find(uint32_t src, uint32_t dst, uint16_t sp, uint16_t dp, int listen)
{
    struct sock *h = find_last;
    if (!listen) {
        find_hits[1]++;
        if (h && find_is(h, src, dst, sp, dp)) { find_hits[0]++; return h; }
    }
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (!s->used || s->type != NET_TCP) continue;
        if (!listen && find_is(s, src, dst, sp, dp)) { find_last = s; return s; }
        if (listen && s->state == LISTEN && s->lport == dp && (!s->laddr || s->laddr == dst)) return s;
    }
    return 0;
}

void netp_tcp_input(struct netp_if *n, uint32_t src, uint32_t dst, const uint8_t *t, int len)
{
    (void)n;
    if (len < 20 || netp_csum(t, len, netp_pseudo(src, dst, 6, len))) return;
    int hl = (t[12] >> 4) * 4, fl = t[13];
    if (hl < 20 || hl > len) return;
    uint16_t sp = get_be16(t), dp = get_be16(t + 2);
    uint32_t seq = get_be32(t + 4), ack = get_be32(t + 8), win = get_be16(t + 14);
    const uint8_t *d = t + hl;
    uint32_t dl = (uint32_t)(len - hl);
    struct sock *s = find(src, dst, sp, dp, 0);
    nf_hit = s;                                           /* smp-net: net_fast.c kicks its waiting threads */
    if (s) SW(s)->check_end = 0;                          /* it lives */
    if (s && !(fl & F_SYN)) win <<= s->snd_ws;            /* a SYN's window is never scaled */
#ifdef NETP_LISTEN
    if (!s && (fl & (F_SYN | F_ACK | F_RST)) == F_SYN) {    /* a new connection for a listener */
        struct sock *l = find(src, dst, sp, dp, 1);
        int q = 0, li = l ? SIX(l) : -1;
        if (l) for (int i = 0; i < NSOCKS; i++) { struct sock *c = SK(i); q += c->used && c->parent == li && !c->accepted; }
        int c = l && q < l->backlog ? sock_new(NET_TCP) : -1;
        if (c >= 0) {
            s = SK(c);
            s->parent = li; s->laddr = dst; s->raddr = src; s->lport = dp; s->rport = sp;
            s->state = SYN_RCVD; s->rcv_nxt = seq + 1; s->snd_wnd = win; s->snd_wl1 = seq;
            parse_mss(s, t, hl);
            s->rcv_ws = s->ws_peer ? WSHIFT : 0;
            s->iss = rng_u32(); s->snd_una = s->iss; s->snd_nxt = s->snd_max = s->iss + 1;
            s->cwnd = 10u * s->mss; s->ssthresh = 65535;
            tcp_seg(s, s->iss, F_SYN | F_ACK, 0, 0);
            s->rto_at = clock_ms() + s->rto;
            return;
        }
    }
#endif
    if (!s) {
        for (int i = 0; i < NTW; i++)
            if (tw[i].until && tw[i].lport == dp && tw[i].rport == sp && tw[i].raddr == src && tw[i].laddr == dst) {
                if (fl & F_FIN) {
                    tcp_raw(dst, src, dp, sp, tw[i].snd, tw[i].rcv, F_ACK, 65535, 0, 0, 0);
                    tw[i].until = clock_ms() + 2000;
                }
                return;
            }
        if (fl & F_RST) return;
        if (fl & F_ACK) tcp_raw(dst, src, dp, sp, ack, 0, F_RST, 0, 0, 0, 0);
        else tcp_raw(dst, src, dp, sp, 0, seq + dl + !!(fl & F_SYN) + !!(fl & F_FIN), F_RST | F_ACK, 0, 0, 0, 0);
        return;
    }
    if (s->state == SYN_SENT) {
        if ((fl & F_ACK) && (LE(ack, s->iss) || LT(s->snd_max, ack))) {
            if (!(fl & F_RST)) tcp_raw(dst, src, dp, sp, ack, 0, F_RST, 0, 0, 0, 0);
            return;
        }
        if (fl & F_RST) { if (fl & F_ACK) tcp_done(s, -ECONNREFUSED); return; }
        if (!(fl & F_SYN) || !(fl & F_ACK)) return;
        s->rcv_nxt = seq + 1;
        s->snd_una = ack;
        s->snd_wnd = win; s->snd_wl1 = seq; s->snd_wl2 = ack;
        parse_mss(s, t, hl);
        s->rcv_ws = s->ws_peer ? WSHIFT : 0;            /* scaling on only when both offered it */
        s->cwnd = 10u * s->mss;
        if (s->rtt_on) rtt_sample(s);
        s->state = ESTAB;
        s->retries = 0; s->rto_at = 0;
        tcp_seg(s, s->snd_nxt, F_ACK, 0, 0);
        tcp_output(s);
        return;
    }
    /* acceptability (RFC 9293 3.10.7.4) */
    uint32_t wnd = RXCAP - s->rx_len;
    int ok = dl == 0 ? (seq == s->rcv_nxt || (!LT(seq, s->rcv_nxt) && LT(seq, s->rcv_nxt + wnd)))
                     : ((!LT(seq, s->rcv_nxt) && LT(seq, s->rcv_nxt + wnd)) ||
                        (!LT(seq + dl - 1, s->rcv_nxt) && LT(seq + dl - 1, s->rcv_nxt + wnd)));
    if (!ok) { if (!(fl & F_RST)) s->ack_now = 2; return; }
    if (fl & F_RST) { tcp_done(s, s->state == SYN_RCVD ? -ECONNREFUSED : -ECONNRESET); return; }
    if (fl & F_SYN) { tcp_raw(dst, src, dp, sp, s->snd_nxt, 0, F_RST, 0, 0, 0, 0); tcp_done(s, -ECONNRESET); return; }
    if (!(fl & F_ACK)) return;
    if (s->state == SYN_RCVD) {
        if (LE(ack, s->snd_una) || LT(s->snd_max, ack)) { tcp_raw(dst, src, dp, sp, ack, 0, F_RST, 0, 0, 0, 0); return; }
        s->state = ESTAB;
        s->snd_wnd = win; s->snd_wl1 = seq; s->snd_wl2 = ack;
    }
    /* ACK */
    uint64_t now = clock_ms();
    if (LT(s->snd_una, ack) && LE(ack, s->snd_max)) {
        uint32_t acked = ack - s->snd_una, data = acked < s->tx_len ? acked : s->tx_len;
        int fin_acked = s->fin_queued && acked > s->tx_len;
        s->tx_head += data;
        s->tx_len -= data;
        s->snd_una = ack;
        if (LT(s->snd_nxt, s->snd_una)) s->snd_nxt = s->snd_una;
        if (s->rtt_on && LT(s->rtt_seq, ack)) rtt_sample(s);
        s->retries = 0;
        if (s->recovery) {
            if (LT(ack, s->recover)) tcp_seg(s, s->snd_una, F_ACK, 0, (int)(s->tx_len < s->mss ? s->tx_len : s->mss));
            else { s->recovery = 0; s->cwnd = s->ssthresh; }
        } else if (*SHIFT(s)) s->cwnd += s->cwnd < s->ssthresh ? acked : (uint32_t)((uint64_t)s->mss * acked / s->cwnd) + 1;
        else if (s->cwnd < s->ssthresh) s->cwnd += acked < s->mss ? acked : s->mss;
        else s->cwnd += (uint32_t)s->mss * s->mss / s->cwnd + 1;
        if (s->cwnd > 1u << 20) s->cwnd = 1u << 20;
        s->dupacks = 0;
        s->rto_at = s->snd_una == s->snd_max ? 0 : now + s->rto;
        if (fin_acked) {
            if (s->state == FIN_WAIT1) { s->state = FIN_WAIT2; if (s->orphan) s->close_at = now + 10000; }
            else if (s->state == CLOSING) enter_tw(s);
            else if (s->state == LAST_ACK) { tcp_done(s, 0); return; }
        }
    } else if (ack == s->snd_una && !dl && !(fl & F_FIN) && win == s->snd_wnd && s->snd_una != s->snd_max) {
        if (++s->dupacks == 3 && !s->recovery) {          /* fast retransmit */
            uint32_t fl8 = s->snd_max - s->snd_una;
            s->ssthresh = fl8 / 2 > 2u * s->mss ? fl8 / 2 : 2u * s->mss;
            s->recovery = 1; s->recover = s->snd_max;
            s->retransmits++;
            s->rtt_on = 0;
            if (tx_busy(tcp_seg(s, s->snd_una, F_ACK, 0, (int)(s->tx_len < s->mss ? s->tx_len : s->mss)))) {
                s->snd_nxt = s->snd_una; *STALL(s) = 1;                      /* the card had no room: resend from the next round */
            }
            s->cwnd = s->ssthresh + 3u * s->mss;
        } else if (s->dupacks > 3 && s->recovery) s->cwnd += s->mss;
    } else if (LT(s->snd_max, ack)) { s->ack_now = 2; return; }
    if (LT(s->snd_wl1, seq) || (s->snd_wl1 == seq && LE(s->snd_wl2, ack))) {
        s->snd_wnd = win; s->snd_wl1 = seq; s->snd_wl2 = ack;
    }
    if (!s->used || s->state == CLOSED) return;
    /* data and FIN */
    if (dl && (s->state == ESTAB || s->state == FIN_WAIT1 || s->state == FIN_WAIT2)) data_in(s, seq, d, dl);
    if ((fl & F_FIN) && s->state != CLOSE_WAIT && s->state != CLOSING && s->state != LAST_ACK && s->state != TIME_WAIT) {
        uint32_t fs = seq + dl;
        if (fs == s->rcv_nxt) got_fin(s);
        else if (LT(s->rcv_nxt, fs)) { s->fin_ooo = 1; s->fin_seq = fs; s->ack_now = 2; }
    }
    if (s->fin_ooo && s->rcv_nxt == s->fin_seq && !s->fin_rcvd) got_fin(s);
    if (s->used && s->state != CLOSED && s->state != TIME_WAIT) tcp_output(s);
}

static void netp_small_again(void)
{
    for (int i = 0; i < NSOCKS; i++) { struct sock *s = SK(i); if (s->used && s->type == NET_TCP && s->mss > NETP_MSS) s->mss = NETP_MSS; }
}

/* ------------------------------------------------------------ timers */
static void tcp_timer(struct sock *s, uint64_t now)
{
    if (s->close_at && now >= s->close_at && (s->state == TIME_WAIT || s->state == FIN_WAIT2)) {
        if (s->state == TIME_WAIT) { s->state = CLOSED; if (s->orphan) sock_free(s); }
        else tcp_done(s, -ETIMEDOUT);
        return;
    }
    if (!s->rto_at || now < s->rto_at) return;
    if (s->state == SYN_SENT || s->state == SYN_RCVD) {
        if (++s->retries > 5) { tcp_done(s, -ETIMEDOUT); return; }
        s->rtt_on = 0;
        tcp_seg(s, s->iss, s->state == SYN_SENT ? F_SYN : F_SYN | F_ACK, 0, 0);
    } else if (s->snd_una == s->snd_max && s->tx_len && !s->snd_wnd) {
        tcp_seg(s, s->snd_una, F_ACK, 0, 1);              /* zero-window probe */
        if (LT(s->snd_max, s->snd_una + 1)) s->snd_max = s->snd_una + 1;
    } else if (s->snd_una != s->snd_max) {
        if (++s->retries > 12) {
            tcp_raw(s->laddr, s->raddr, s->lport, s->rport, s->snd_nxt, 0, F_RST, 0, 0, 0, 0);
            tcp_done(s, -ETIMEDOUT);
            return;
        }
        if (s->mss > NETP_MSS && s->tx_len > NETP_MSS && s->retries >= 2) { s->mss = NETP_MSS; netp_big_lost(s->laddr, s->raddr); }     /* net_big.c */
        uint32_t fl8 = s->snd_max - s->snd_una;
        s->ssthresh = fl8 / 2 > 2u * s->mss ? fl8 / 2 : 2u * s->mss;
        s->cwnd = s->mss;
        s->recovery = 0; s->dupacks = 0; s->rtt_on = 0;
        s->snd_nxt = s->snd_una;
        s->retransmits++;
        s->rto_at = 0;
        tcp_output(s);
    } else { s->rto_at = 0; return; }
    s->rto = s->rto * 2 > 60000 ? 60000 : s->rto * 2;
    s->rto_at = now + s->rto;
}

void netp_sock_tick(uint64_t now)
{
    /* a net.ko that crashes in its first minute is followed by the one before it, with this data, and that one may know
     * nothing of longer send rings: none in that time, unless the computer has just started */
    if (!tx_from) tx_from = now < 30000 ? 1 : now + 90000;
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (!s->used || s->type != NET_TCP) continue;
        if (*STALL(s)) { *STALL(s) = 0; tcp_output(s); }
        tcp_timer(s, now);
        if (s->used && s->ack_now && s->state >= SYN_RCVD && s->state != TIME_WAIT)
            tcp_seg(s, s->snd_nxt, F_ACK, 0, 0);
    }
    for (int i = 0; i < NTW; i++) if (tw[i].until && now >= tw[i].until) tw[i].until = 0;
}
/* the link came back (net_if.c): every connection sends again now */
void netp_sock_link_back(uint64_t now)
{
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (!s->used || s->type != NET_TCP || !s->rto_at) continue;
        s->rto_at = now;
        if (s->rto > 1000) s->rto = 1000;
    }
}

int netp_sock_busy(void)
{
    for (int i = 0; i < NSOCKS; i++) if (SK(i)->used && SK(i)->ack_now) return 1;
    return 0;
}

/* ---------------------------------------------------------------- UDP */
void netp_udp_input(struct netp_if *n, uint32_t src, uint32_t dst, const uint8_t *u, int len)
{
    if (len < 8) return;
    int ul = get_be16(u + 4);
    if (ul < 8 || ul > len) return;
    if (get_be16(u + 6) && netp_csum(u, ul, netp_pseudo(src, dst, 17, ul))) return;
    uint16_t sp = get_be16(u), dp = get_be16(u + 2);
    const uint8_t *p = u + 8;
    int pl = ul - 8;
    if (dp == 68 && sp == 67) { netd_dhcp_in(netp_home(n, dst), p, pl); return; }   /* to dv-netd */
    if (!netp_ours(n, dst) && dst != 0xFFFFFFFFu && !netp_bcast_of(n, dst)) return;
    for (int i = 0; i < NSOCKS; i++) {
        struct sock *s = SK(i);
        if (!s->used || s->type != NET_UDP || s->lport != dp || (s->laddr && s->laddr != dst)) continue;
        if (s->rport && (s->raddr != src || s->rport != sp)) continue;
        if (RXCAP - s->rx_len < (uint32_t)pl + 8) { n->i.rx_dropped++; return; }
        uint8_t h[8];
        put_le16(h, (uint16_t)pl); put_le16(h + 2, sp); put_le32(h + 4, src);
        ring_w(s->rx, RXCAP, s->rx_head + s->rx_len, h, 8);
        ring_w(s->rx, RXCAP, s->rx_head + s->rx_len + 8, p, (uint32_t)pl);
        s->rx_len += 8 + (uint32_t)pl;
        return;
    }
}

/* ------------------------------------------------------------ the API */
net_sock net_socket(int type)
{
    if (type != NET_TCP && type != NET_UDP) return -EPROTONOSUPPORT;
    return sock_new(type);
}

int net_bind(net_sock h, uint32_t addr, uint16_t port)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (s->lport) return -EINVAL;
    if (!port && !(port = ephemeral(s->type))) return -EADDRINUSE;
    else if (port_bound(s->type, port)) return -EADDRINUSE;
    s->laddr = addr; s->lport = port;
    return 0;
}

static int connected(void *a) { struct sock *s = a; return s->state != SYN_SENT || s->err; }

int net_connect(net_sock h, uint32_t addr, uint16_t port, uint32_t timeout_ms)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    struct netp_if *n;
    uint32_t hop, src, om = vpn_mark_now;
    vpn_mark_now = *MARK(s);
    int nr = netp_route(addr, &n, &hop, &src);
    vpn_mark_now = om;
    if (nr) return -EHOSTUNREACH;
    if (!s->lport && !(s->lport = ephemeral(s->type))) return -EADDRINUSE;
    if (!s->laddr) SW(s)->autosrc = 1;
    if (SW(s)->autosrc && s->state == CLOSED) s->laddr = src;
    if (s->type == NET_UDP) { s->raddr = addr; s->rport = port; return 0; }
    if (s->state != CLOSED) return s->state == SYN_SENT ? -EALREADY : -EISCONN;
    s->raddr = addr; s->rport = port; s->err = 0;
    s->snd_ws = s->rcv_ws = s->ws_peer = 0;
    s->iss = rng_u32();
    s->snd_una = s->iss; s->snd_nxt = s->snd_max = s->iss + 1;
    s->ssthresh = 65535; s->cwnd = 10u * 536;
    s->state = SYN_SENT;
    s->rtt_on = 1; s->rtt_seq = s->iss; s->rtt_t0 = clock_us();
    tcp_seg(s, s->iss, F_SYN, 0, 0);
    s->rto_at = clock_ms() + s->rto;
    int rc = task_wait_until(connected, s, timeout_ms);
    if (s->state == ESTAB || s->state == CLOSE_WAIT) return 0;
    if (!rc) rc = s->err ? s->err : -ECONNREFUSED;
    if (s->state == SYN_SENT) { s->state = CLOSED; s->rto_at = 0; }
    return rc;
}

ssize_t net_sendto(net_sock h, const void *buf, size_t n, uint32_t addr, uint16_t port)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (s->type != NET_UDP) return addr ? -EISCONN : net_send(h, buf, n, 0);
    if (n > 1472) return -EMSGSIZE;
    if (!s->lport && !(s->lport = ephemeral(NET_UDP))) return -EADDRINUSE;
    if (SW(s)->told) { s->err = 0; return -ENETUNREACH; }      /* bound to an address that is gone */
    uint32_t om = vpn_mark_now;
    vpn_mark_now = *MARK(s);                                    /* windscribe: its rules and the kill switch see the mark */
    if (port == 53 && n <= sizeof dnsq[0].d) {
        struct netp_if *via;
        uint32_t hop, src;
        if (!netp_route(addr, &via, &hop, &src)) {
            unsigned q = dnsq_n++ % KARRAY_SIZE(dnsq);
            dnsq[q].via = s->laddr ? netp_holder(s->laddr) : via; dnsq[q].t = clock_ms(); dnsq[q].to = addr;
            dnsq[q].sock = h; dnsq[q].lport = s->lport; dnsq[q].len = (int)n;
            memcpy(dnsq[q].d, buf, n);
        }
    }
    static uint8_t f[NETP_FRAME];
    memcpy(f + NETP_UDPH, buf, n);
    int rc = netp_udp_out(0, s->laddr, s->lport, addr, port, 0, f, (int)n);
    vpn_mark_now = om;
    return rc < 0 ? (rc == -ENETUNREACH ? -ENETUNREACH : rc) : (ssize_t)n;
}

static int tx_grow(struct sock *s)
{
    struct netp_if *n;
    uint32_t hop, src;
    if (*SHIFT(s) || s->state != ESTAB || clock_ms() < tx_from || netp_route(s->raddr, &n, &hop, &src) || n->i.mbps < 2500) return 0;
    uint8_t sh = TX_FAST;
    uint8_t *t = kmalloc(TXCAP << sh);
    if (!t) t = kmalloc(TXCAP << (sh = TX_FAST0));
    if (!t) return 0;
    uint32_t a = s->tx_head & (TXCAP - 1), k = TXCAP - a;    /* it is full: all of it, from its head on */
    ring_w(t, TXCAP << sh, s->tx_head, s->tx + a, k);
    ring_w(t, TXCAP << sh, s->tx_head + k, s->tx, a);
    kmfree(s->tx);
    s->tx = t;
    *SHIFT(s) = sh;
    if (!s->retransmits) s->ssthresh = TXCAP << sh;          /* nothing was lost yet: it may open quickly */
    return 1;
}
/* room for a program that waits: a long ring wakes it for a quarter, not for each answer */
static int tx_space(struct sock *s) { return *SHIFT(s) ? TXC(s) - s->tx_len >= TXC(s) / 4 : s->tx_len < TXC(s); }
static int tx_room(void *a) { struct sock *s = a; return s->err || tx_space(s) || s->state == CLOSED; }

ssize_t net_send(net_sock h, const void *buf, size_t n, int flags)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (s->type == NET_UDP) return s->rport ? net_sendto(h, buf, n, s->raddr, s->rport) : -ENOTCONN;
    size_t done = 0;
    while (done < n) {
        if (s->err) return done ? (ssize_t)done : s->err;
        if ((s->state != ESTAB && s->state != CLOSE_WAIT) || s->fin_queued) return done ? (ssize_t)done : -EPIPE;
        uint32_t k = TXC(s) - s->tx_len;
        if (!k && tx_grow(s)) continue;
        if (k) {
            if (k > n - done) k = (uint32_t)(n - done);
            ring_w(s->tx, TXC(s), s->tx_head + s->tx_len, (const uint8_t *)buf + done, k);
            s->tx_len += k;
            done += k;
            tcp_output(s);
            continue;
        }
        if (flags & NET_NONBLOCK) return done ? (ssize_t)done : -EAGAIN;
        int rc = task_wait_until(tx_room, s, 0);
        if (rc) return done ? (ssize_t)done : rc;
    }
    return (ssize_t)n;
}

static int readable(void *a) { struct sock *s = a; return s->rx_len || s->fin_rcvd || s->err || (s->type == NET_TCP && s->state == CLOSED); }

ssize_t net_recvfrom(net_sock h, void *buf, size_t n, int flags, uint32_t timeout_ms, uint32_t *addr, uint16_t *port)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (!readable(s)) {
        if (flags & NET_NONBLOCK) return -EAGAIN;
        if (s->type == NET_TCP && s->state < ESTAB && s->state != SYN_RCVD) return -ENOTCONN;
        int rc = task_wait_until(readable, s, timeout_ms);
        if (rc) return rc;
    }
    if (s->type == NET_UDP) {
        if (!s->rx_len) { int e = s->err; s->err = 0; return e ? e : -EAGAIN; }
        uint8_t hd[8];
        ring_r(s->rx, RXCAP, s->rx_head, hd, 8);
        uint32_t len = get_le16(hd), k = len < n ? len : (uint32_t)n;
        ring_r(s->rx, RXCAP, s->rx_head + 8, buf, k);
        if (addr) *addr = get_le32(hd + 4);
        if (port) *port = get_le16(hd + 2);
        if (!(flags & NET_PEEK)) { s->rx_head += 8 + len; s->rx_len -= 8 + len; }
        return (ssize_t)k;
    }
    if (!s->rx_len) return s->err && !s->fin_rcvd ? s->err : 0;
    uint32_t k = s->rx_len < n ? s->rx_len : (uint32_t)n;
    ring_r(s->rx, RXCAP, s->rx_head, buf, k);
    if (addr) *addr = s->raddr;
    if (port) *port = s->rport;
    if (!(flags & NET_PEEK)) {
        uint32_t before = LT(s->rcv_adv, s->rcv_nxt) ? 0 : s->rcv_adv - s->rcv_nxt;
        s->rx_head += k;
        s->rx_len -= k;
        uint32_t now_w = rcv_wnd(s);
        if (now_w > before && (now_w - before >= 2u * s->mss || (before < s->mss && now_w >= s->mss))) {   /* window update */
            /* a big one now, not at the next poll; net-10g: also 16 segments' worth when the sender saw under a quarter (a
             * reader that keeps up in 32 KB pieces behind a full ring: its sender waited for the main loop's next pass) */
            if ((now_w - before >= RXCAP / 4 || (before < RXCAP / 4 && now_w - before >= 16u * s->mss)) &&
                (s->state == ESTAB || s->state == FIN_WAIT1 || s->state == FIN_WAIT2))
                tcp_seg(s, s->snd_nxt, F_ACK, 0, 0);                /* a big one: now, not at the next poll */
            else s->ack_now = 1;
        }
    }
    return (ssize_t)k;
}
ssize_t net_recv(net_sock h, void *buf, size_t n, int flags, uint32_t timeout_ms)
{
    return net_recvfrom(h, buf, n, flags, timeout_ms, 0, 0);
}

int net_shutdown(net_sock h, int how)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (s->type != NET_TCP) return 0;
    if (how != NET_SHUT_RD && !s->fin_queued) {
        if (s->state == ESTAB) s->state = FIN_WAIT1;
        else if (s->state == CLOSE_WAIT) s->state = LAST_ACK;
        else return s->state == SYN_SENT ? 0 : -ENOTCONN;
        s->fin_queued = 1;
        tcp_output(s);
    }
    return 0;
}

int net_close(net_sock h)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (s->type == NET_TCP) {
#ifdef NETP_LISTEN
        for (int i = 0; i < NSOCKS; i++) {                /* a listener's unaccepted children: reset */
            struct sock *c = SK(i);
            if (!c->used || c->parent != h || c->accepted) continue;
            tcp_raw(c->laddr, c->raddr, c->lport, c->rport, c->snd_nxt, 0, F_RST, 0, 0, 0, 0);
            sock_free(c);
        }
#endif
        if (s->state == ESTAB || s->state == CLOSE_WAIT || s->state == SYN_RCVD) {
            if (s->state == SYN_RCVD) s->state = ESTAB;
            s->orphan = 1;
            net_shutdown(h, NET_SHUT_WR);
            return 0;
        }
        if (s->state == FIN_WAIT1 || s->state == FIN_WAIT2 || s->state == CLOSING || s->state == LAST_ACK) {
            s->orphan = 1;
            if (s->state == FIN_WAIT2) s->close_at = clock_ms() + 10000;
            return 0;
        }
        if (s->state == TIME_WAIT) tw_add(s);
    }
    sock_free(s);
    return 0;
}

int net_sock_poll(net_sock h)
{
    struct sock *s = S(h);
    if (!s) return NET_POLLERR;
#ifdef NETP_LISTEN
    if (s->type == NET_TCP && s->state == LISTEN) {        /* a connection to accept */
        for (int i = 0; i < NSOCKS; i++) {
            struct sock *c = SK(i);
            if (c->used && c->parent == h && !c->accepted && c->state >= ESTAB) return NET_POLLIN;
        }
        return 0;
    }
#endif
    int m = readable(s) ? NET_POLLIN : 0;
    if (s->type == NET_UDP || ((s->state == ESTAB || s->state == CLOSE_WAIT) && tx_space(s) && !s->fin_queued)) m |= NET_POLLOUT;
    if (s->err) m |= NET_POLLERR;
    if (s->type == NET_TCP && (s->state == CLOSED || s->state == TIME_WAIT || (s->fin_rcvd && s->fin_queued))) m |= NET_POLLHUP;
    return m;
}

#ifdef NETP_LISTEN
int net_listen(net_sock h, int backlog)
{
    struct sock *s = S(h);
    if (!s) return -EBADF;
    if (s->type != NET_TCP || !s->lport || s->state != CLOSED) return s->type != NET_TCP ? -EOPNOTSUPP : -EINVAL;
    s->state = LISTEN;
    s->backlog = backlog < 1 ? 1 : backlog > 16 ? 16 : backlog;
    return 0;
}
struct acc { struct sock *l; int c; };
static int acceptable(void *a)
{
    struct acc *x = a;
    for (int i = 0, li = SIX(x->l); i < NSOCKS; i++) {
        struct sock *c = SK(i);
        if (c->used && c->parent == li && !c->accepted && c->state >= ESTAB) { x->c = i; return 1; }
    }
    return x->l->state != LISTEN;
}
net_sock net_accept(net_sock h, uint32_t *addr, uint16_t *port, uint32_t timeout_ms)
{
    struct sock *s = S(h);
    if (!s || s->state != LISTEN) return s ? -EINVAL : -EBADF;
    struct acc x = { s, -1 };
    int rc = task_wait_until(acceptable, &x, timeout_ms);
    if (rc) return rc;
    if (x.c < 0) return -EINVAL;
    struct sock *c = SK(x.c);
    c->accepted = 1;
    if (addr) *addr = c->raddr;
    if (port) *port = c->rport;
    return x.c;
}

#else
int net_listen(net_sock h, int backlog) { (void)h; (void)backlog; return -EOPNOTSUPP; }
net_sock net_accept(net_sock h, uint32_t *addr, uint16_t *port, uint32_t timeout_ms)
{
    (void)h; (void)addr; (void)port; (void)timeout_ms;
    return -EOPNOTSUPP;
}
#endif

int net_sock_info(net_sock h, struct net_sockinfo *o)
{
    memset(o, 0, sizeof *o);
    if (h >= TW_H && h < TW_H + NTW && tw[h - TW_H].until) {
        int i = h - TW_H;
        o->type = NET_TCP; o->state = TIME_WAIT;
        o->laddr = tw[i].laddr; o->raddr = tw[i].raddr; o->lport = tw[i].lport; o->rport = tw[i].rport;
        return 0;
    }
    struct sock *s = S(h);
    if (!s) return -EBADF;
    o->type = s->type; o->state = s->state;
    o->laddr = s->laddr; o->raddr = s->raddr; o->lport = s->lport; o->rport = s->rport;
    o->rx_queued = s->rx_len; o->tx_queued = s->tx_len;
    o->srtt_ms = s->srtt; o->retransmits = s->retransmits;
    return 0;
}
int net_sock_list(net_sock *out, int max)
{
    int n = 0;
    for (int i = 0; i < NSOCKS && n < max; i++) if (SK(i)->used) out[n++] = i;
    for (int i = 0; i < NTW && n < max; i++) if (tw[i].until) out[n++] = TW_H + i;
    return n;
}

/* for netfuzz: where the receive and send sequence numbers are */
void netp_sock_seqs(net_sock h, uint32_t *rcv_nxt, uint32_t *snd_nxt)
{
    struct sock *s = S(h);
    if (s) { *rcv_nxt = s->rcv_nxt; *snd_nxt = s->snd_nxt; }
}
