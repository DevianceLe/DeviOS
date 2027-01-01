/* net_fast.c -- (part of net.ko: net_mod.c includes it after the stack) smp-net, frames in and out without the
 * kernel's lock.  docs/smp-net.md has the design and the numbers; net_lock.c the lock; netfast.h what linux.ko calls.
 *
 * 1. EVERY ENTRY takes the network's lock: the table for the core (net_ops), the virtual machines' bridge and the VPN's tables
 *    for linux.ko, the pollers, the device files.  The wrappers are here and in the files of those tables (NL_NODE).
 * 2. THE NETWORK'S OWN CPU (nf_cpu).  An application processor, taken out of the pool for good while the fast way is on and a
 *    card of the fast list (nf_card_ok) is there, looks at the cards' receive rings all the time.  A frame for a connected
 *    TCP socket, or an echo request to one of our addresses, it takes in at once under the network's lock: TCP's state, the
 *    answer on the wire (an echo's reply, an ACK at the end of each round), and the kick to linux.ko, which lets a thread that
 *    waits in recv run (ux_lane.c).  Everything else (ARP, UDP, DHCP, a new connection, frames of a card
 *    with virtual machines on it ...) waits in nf_dq for the main loop, which takes it in the old way before its own frames.
 * 3. THE CALLS OF netfast.h: linux.ko's lanes send and receive on a connected TCP socket from the thread's own CPU. Its lane
 * answers "nothing yet" to a
 *    recv that would not wait without any lock (nf_empty); its data, sends and polls take the old way, at once (nf_slow).
 * Off: `net.fast=0` on the command line, or `echo 0 > /proc/netfast` (the CPU goes back to the pool, every call of netfast.h
 * answers NF_BUSY, the main loop does all as before).  /proc/netfast says how it stands and counts. */
#include "netfast.h"

#define NF_DQ     256                    /* frames that wait for the main loop */
#define NF_BATCH  16                     /* frames per hold of the lock (net-10g: 64 before; a program's recv or send waits for
                                          * at most one round, see nf_yield) */
#define NF_SPIN_US 150                   /* how long a call tries before it gives up for the old way, which costs far more (the
                                          * main loop holds the lock for one pass of net_poll, tens of microseconds) */
#define NF_TOUCH  16                     /* sockets that got frames in one round: their ACKs at its end */

static volatile int nf_on = -1;          /* -1: not decided yet (the command line), 0 off, 1 on */
static volatile int nf_cpu = -1, nf_cpu_up, nf_stop;     /* the network's CPU: its index, it runs, it is to end */
/* every task that waits in net.ko's code waits in a version with the network's lock: 0 after a live swap from one without
 * it (this variable was not there, so it starts at 0), whose tasks would go on without the lock after their wait; a cold start
 * or a restart after a crash sets it, and so does `echo 1 > /proc/netfast` */
static volatile int nf_lockful;
static volatile uint64_t nf_beat;        /* the main loop's last pass of nf_tick: the CPU stops when this version is not polled */
static void (*volatile nf_kick_fn)(int ns);
static struct { struct netp_if *n; uint8_t *f; int len; } nf_dq[NF_DQ];
static uint32_t nf_dq_r, nf_dq_w;
static struct sock *nf_touch[NF_TOUCH];
static uint64_t nf_spawn_at;             /* when the CPU was last asked for */
/* /proc/netfast: frames taken in by the CPU, of them for TCP, echo requests, left to the main loop, dropped (queue full),
 * rounds, ACKs sent at the end of a round, recv, send, calls that took the old way (busy), tries that found the lock taken */
static uint64_t nf_n[12];
enum { NF_RX, NF_RXTCP, NF_RXICMP, NF_DEFER, NF_DROP, NF_ROUNDS, NF_ACKS, NF_RECV, NF_SEND, NF_BUSYS, NF_LOCKED, NF_KICKS };
/* connections of the first block whose route leaves through a card off the fast list: when a look under the lock last found
 * it so (0: it did not).  For NF_SLOW_MS the calls of netfast.h on it take the old way without taking the lock; then a look
 * again (a route can change).  nf_n2: such calls, and connections handed an id for nf_empty alone.  (New variables beside
 * nf_n: a live swap adopts by name and size) */
#define NF_SLOW_MS 1000
static uint64_t nf_slow_at[NSOCK], nf_slow_id[NSOCK];
static uint64_t nf_n2[2];
enum { NF2_SLOW, NF2_EMPTYONLY };
/* net-10g (docs/smp-net.md part 7).  The network's CPU alone takes the frames of the fast cards while it runs: the
 * main loop took a third of a 10 Gbit/s stream's frames itself (under the kernel's lock, holding the network's lock for up to
 * 512 frames a pass), so programs' fast calls found the lock taken and went the old way.  nf_live: when the CPU last went
 * round (it writes it every 64 rounds; the main loop reads the cards again when it is older than NF_LIVE_MS).  nf_want: fast
 * callers spinning for the lock now; after a round with frames the CPU waits for them (nf_yield), as its own try otherwise
 * wins the lock again nanoseconds after letting go.  nf_n3: main-loop passes that left a fast card to the CPU, rounds after
 * which the CPU let a waiting call in, calls that got the lock only by waiting.  (New variables: a live swap adopts by name) */
#define NF_LIVE_MS 50
#define NF_YIELD_US 30
static volatile uint64_t nf_live;
static volatile int nf_want;
static uint64_t nf_n3[3];
enum { NF3_LEFT, NF3_YIELD, NF3_WAITED };

/* ---------------------------------------------------------- the lock, from a CPU without the kernel's lock */
static int nf_lock_n(int spins, uint64_t us)           /* spins tries, or us microseconds (0: spins only) */
{
    int c = smp_cpu_index();
#ifdef DEBUG
    if (nl_bkl && nl_bkl_mine()) klog(KLOG_ERR, "net: LOCK ORDER: a fast call on CPU %d with the kernel's lock (it must use nl_enter)", c);
#endif
    if (nl_try()) { __atomic_store_n(&nl_owner, c, __ATOMIC_RELEASE); return 1; }
    __atomic_add_fetch(&nf_want, 1, __ATOMIC_SEQ_CST);          /* net-10g: the network's CPU lets us in after its round */
    uint64_t t0 = us ? clock_us() : 0;
    int got = 0;
    for (int i = 0;; i++) {
        __asm__ volatile ("pause");
        if (nl_try()) { got = 1; break; }
        if (us ? (i & 63) == 63 && clock_us() - t0 > us : i >= spins) break;
    }
    __atomic_sub_fetch(&nf_want, 1, __ATOMIC_SEQ_CST);
    if (got) { __atomic_store_n(&nl_owner, c, __ATOMIC_RELEASE); nf_n3[NF3_WAITED]++; return 1; }
    nf_n[NF_LOCKED]++;
    return 0;
}
static int nf_lock(void) { return nf_lock_n(0, NF_SPIN_US); }

static void nf_unlock(void) { nl_cpu_give(smp_cpu_index()); }      /* (taken back from a holder too slow: nothing) */
/* netfast.h's calls come from both worlds (ln_note runs in a thread's kernel task): 1 the kernel-task world's way, 2 the fast
 * one, 0 not got */
static int nf_hold(void)
{
    if (nl_bkl_mine()) { nl_enter(); return 1; }
    return nf_lock() ? 2 : 0;
}
static void nf_release(int h) { if (h == 1) nl_leave(); else if (h == 2) nf_unlock(); }

/* ---------------------------------------------------------- which cards and sockets */
/* a card whose driver is called by net.ko alone (no poller, no task, no interrupt work of its own beyond its cause register) */
static int nf_card_ok(const struct netp_if *n)
{
    return n->drv && n->admin_up && n->i.link_up && n != br_if && !vpn_is_if(n) && !strcmp(n->drv->name, "aqc113");
}
/* nothing on this computer sends through a VPN or a bridge: those wake linux.ko's readers, which is the kernel-task world's */
static int nf_plain(void) { return nf_on == 1 && nf_lockful && !nl_broken && nl_bkl && !br_if && !vpn_open_count() && !vpn_kill; }
/* net-10g: the main loop leaves card n to the network's CPU, which is going round (nf_live) and takes its frames (nf_round) */
static int nf_owns(const struct netp_if *n)
{
    if (nf_on != 1 || !__atomic_load_n(&nf_cpu_up, __ATOMIC_ACQUIRE) || !nf_card_ok(n) || !nf_plain()) return 0;
    if (nf_dq_w - nf_dq_r > NF_DQ / 2) return 0;      /* many frames for the main loop (a UDP stream ...): it reads the card too */
    uint64_t at = __atomic_load_n(&nf_live, __ATOMIC_ACQUIRE);
    if (!at || (int64_t)(clock_ms() - at) > NF_LIVE_MS) return 0;              /* (signed: the CPU's clock wrote it) */
    nf_n3[NF3_LEFT]++;
    return 1;
}
/* what goes to address to leaves through a card of the fast list (an ACK, an echo's reply: no other driver is called) */
static int nf_out_ok(uint32_t to)
{
    struct netp_if *o = 0;
    uint32_t hop, from;
    return !netp_route(to, &o, &hop, &from) && o && nf_card_ok(o);
}

static uint64_t nf_id_of(const struct sock *s) { return (uint64_t)s->iss << 16 | s->lport | 1ull << 63; }
static int nf_connected(const struct sock *s)
{
    return s->state == ESTAB || s->state == CLOSE_WAIT || s->state == FIN_WAIT1 || s->state == FIN_WAIT2;
}
/* ns as the connection id, with the lock held: 0 when it is not that connection any more, or not one for the fast way */
static struct sock *nf_sock(int ns, uint64_t id)
{
    struct sock *s = S(ns);
    if (!s || s->type != NET_TCP || (id && nf_id_of(s) != id)) return 0;
    if (!nf_connected(s)) return 0;
    if (*MARK(s) || !nf_out_ok(s->raddr)) return 0;
    return s;
}
/* nf_sock (under nf_plain), its answer noted for nf_slow: a connection that is still this one but not for the fast way */
static struct sock *nf_sock_note(int ns, uint64_t id)
{
    struct sock *s = nf_plain() ? nf_sock(ns, id) : 0;
    if (ns >= 0 && ns < NSOCK) {
        const struct sock *o = &socks[ns];
        if (s) __atomic_store_n(&nf_slow_at[ns], 0, __ATOMIC_RELAXED);
        else if (o->used && o->type == NET_TCP && (!id || nf_id_of(o) == id)) {
            __atomic_store_n(&nf_slow_id[ns], nf_id_of(o), __ATOMIC_RELAXED);
            __atomic_store_n(&nf_slow_at[ns], clock_ms() | 1, __ATOMIC_RELEASE);
        }
    }
    return s;
}
/* without the lock: a connection a look found not for the fast way, a short while ago.  The call takes the old way */
static int nf_slow(int ns, uint64_t id)
{
    if (ns < 0 || ns >= NSOCK) return 0;
    uint64_t at = __atomic_load_n(&nf_slow_at[ns], __ATOMIC_ACQUIRE);
    if (!at || clock_ms() - at >= NF_SLOW_MS || __atomic_load_n(&nf_slow_id[ns], __ATOMIC_RELAXED) != id) return 0;
    nf_n2[NF2_SLOW]++;
    return 1;
}

/* a socket's data, room or state changed: linux.ko's threads that wait for it (the lock is held) */
static void nf_kick(struct sock *s)
{
    void (*k)(int) = nf_kick_fn;
    if (!k || !s) return;
    nf_n[NF_KICKS]++;
    k(SIX(s));
}
/* netp_tcp_input (net_sock.c, renamed to netp_tcp_input_raw by net_mod.c): the same, then the kick */
void netp_tcp_input(struct netp_if *n, uint32_t src, uint32_t dst, const uint8_t *t, int len)
{
    nf_hit = 0;
    netp_tcp_input_raw(n, src, dst, t, len);
    struct sock *s = nf_hit;
    nf_hit = 0;
    if (!s || !s->used) return;
    nf_kick(s);
    if (nf_ntouch < NF_TOUCH) {
        for (int i = 0; i < nf_ntouch; i++) if (nf_touch[i] == s) return;
        nf_touch[nf_ntouch++] = s;
    }
}
/* the end of a round of frames: the ACKs that cannot wait for the main loop's next pass: out of order, a FIN, or two full
 * segments not acknowledged yet (a stream).  A small request's ACK rides on its answer, as before */
static void nf_acks(void)
{
    for (int i = 0; i < nf_ntouch; i++) {
        struct sock *s = nf_touch[i];
        if (!s->used || !s->ack_now || s->state < ESTAB || s->state == TIME_WAIT) continue;
        if (s->ack_now == 2 || s->rcv_nxt - s->ack_seq >= 2u * s->mss) { tcp_seg(s, s->snd_nxt, F_ACK, 0, 0); nf_n[NF_ACKS]++; }
    }
    nf_ntouch = 0;
}

/* ---------------------------------------------------------- frames in */
/* may the frame be taken in by a CPU without the kernel's lock?  TCP for a socket that has a connection, an echo request */
static int nf_frame_ok(struct netp_if *n, const uint8_t *f, int len)
{
    if (len < 54 || get_be16(f + 12) != 0x0800 || memcmp(f, n->i.mac, 6)) return 0;
    const uint8_t *ip = f + 14;
    int ihl = (ip[0] & 15) * 4, tot = get_be16(ip + 2);
    if ((ip[0] >> 4) != 4 || ihl < 20 || tot < ihl + 8 || tot > len - 14 || (get_be16(ip + 6) & 0x3FFF)) return 0;
    uint32_t src = get_be32(ip + 12), dst = get_be32(ip + 16);
    if (!netp_ours(n, dst)) return 0;
    const uint8_t *p = ip + ihl;
    if (ip[9] == 1) { if (p[0] != 8 || !nf_out_ok(src)) return 0; nf_n[NF_RXICMP]++; return 1; }
    if (ip[9] != 6 || tot < ihl + 20) return 0;
    struct sock *s = find(src, dst, get_be16(p), get_be16(p + 2), 0);
    if (!s || s->state < ESTAB || s->state == TIME_WAIT || (p[13] & (F_SYN | F_RST)) || *MARK(s) || !nf_out_ok(src)) return 0;
    nf_n[NF_RXTCP]++;
    return 1;
}
static void nf_defer(struct netp_if *n, const uint8_t *f, int len)
{
    if (nf_dq_w - nf_dq_r >= NF_DQ) { nf_n[NF_DROP]++; n->i.rx_dropped++; return; }
    uint8_t *c = kmalloc((size_t)len);
    if (!c) { nf_n[NF_DROP]++; n->i.rx_dropped++; return; }
    memcpy(c, f, (size_t)len);
    uint32_t k = nf_dq_w % NF_DQ;
    nf_dq[k].n = n; nf_dq[k].f = c; nf_dq[k].len = len;
    nf_dq_w++;
    nf_n[NF_DEFER]++;
}
/* the main loop (kernel-task world, the lock held): what the CPU left to it, before the cards' own */
static void nf_drain(void)
{
    while (nf_dq_r != nf_dq_w) {
        uint32_t k = nf_dq_r % NF_DQ;
        struct netp_if *n = nf_dq[k].n;
        uint8_t *f = nf_dq[k].f;
        int len = nf_dq[k].len;
        nf_dq[k].f = 0;
        nf_dq_r++;
        if (!(n == br_if && !br_rx(f, len))) netp_rx_frame(n, f, len);
        kmfree(f);
    }
}
static int nf_dq_waiting(void) { return nf_dq_r != nf_dq_w; }

/* the CPU's round (the lock held): up to NF_BATCH frames from the cards of the fast list */
static int nf_round(void)
{
    int got = 0;
    if (!nf_plain()) return 0;
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (!nf_card_ok(n)) continue;
        for (int b = 0; b < NF_BATCH; b++) {
            uint8_t *f = big_mtu[i] ? big_rx : rxf;
            int len = d_rx(n, f, big_mtu[i] ? (int)sizeof big_rx : (int)sizeof rxf);
            if (len <= 0) break;
            got++;
            nf_n[NF_RX]++;
            if (nf_frame_ok(n, f, len)) netp_rx_frame(n, f, len);
            else nf_defer(n, f, len);
        }
    }
    if (nf_ntouch) nf_acks();
    if (got) nf_n[NF_ROUNDS]++;
    return got;
}
/* is there anything in a ring of the fast list?  The driver reads its next descriptor; with the lock held, as a driver that
 * goes away (a reload) lets go of its interface under it */
static int nf_ready(void)
{
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (nf_card_ok(n) && d_rx_ready(n)) return 1;
    }
    return 0;
}

/* net-10g: a fast call spins for the lock (nf_want): let it in before the next round, up to NF_YIELD_US, until it (or the main
 * loop's ticket) has taken the lock */
static void nf_yield(void)
{
    nf_n3[NF3_YIELD]++;
    uint64_t t0 = clock_us();
    for (int i = 0; __atomic_load_n(&nf_want, __ATOMIC_ACQUIRE); i++) {
        uint32_t v = __atomic_load_n(&nl_word, __ATOMIC_ACQUIRE);
        if ((v & 0xFFFFu) != v >> 16) return;                 /* taken */
        __asm__ volatile ("pause");
        if ((i & 15) == 15 && clock_us() - t0 > NF_YIELD_US) return;
    }
}
/* the network's CPU: never returns while the fast way is on */
static void nf_cpu_main(void *arg)
{
    (void)arg;
    nf_cpu_up = 1;
    int c = smp_cpu_index();
    for (uint32_t k = 0; !__atomic_load_n(&nf_stop, __ATOMIC_ACQUIRE) && nf_on == 1; k++) {
        int got = 0;
        /* the main loop no longer polls this version (it crashed, or went back to one that knows nothing of this CPU) */
        if (!(k & 4095) && (int64_t)(clock_ms() - __atomic_load_n(&nf_beat, __ATOMIC_ACQUIRE)) > 2000) break;     /* (CPU 0's clock wrote it) */
        if (!(k & 63)) __atomic_store_n(&nf_live, clock_ms() | 1, __ATOMIC_RELEASE);    /* net-10g: it goes round (nf_owns) */
        if (nl_try()) {                                      /* about once a microsecond when nothing comes */
            __atomic_store_n(&nl_owner, c, __ATOMIC_RELEASE);
            if (nf_ready()) got = nf_round();
            nf_unlock();
            if (got && __atomic_load_n(&nf_want, __ATOMIC_ACQUIRE)) nf_yield();
        }
        if (!got) for (int i = 0; i < 16; i++) __asm__ volatile ("pause");
    }
    __atomic_store_n(&nf_live, 0, __ATOMIC_RELEASE);        /* the main loop reads the cards again at once */
    __atomic_store_n(&nf_cpu_up, 0, __ATOMIC_RELEASE);
}
/* the main loop, twice a second: the CPU when it should run and does not */
static void nf_tick(uint64_t now)
{
    __atomic_store_n(&nf_beat, now, __ATOMIC_RELEASE);
    if (nf_on < 0) nf_on = kcmdline_int("net.fast", 1) != 0;
    if (nf_on != 1 || nf_cpu_up || now - nf_spawn_at < 5000) return;
    int card = 0;
    for (int i = 0; i < netp_nifs; i++) card |= nf_card_ok(&netp_ifs[i]);
    if (!card || !nf_plain()) return;
    nf_spawn_at = now;
    uint64_t a = 0, b = 0;
    int (*spawn)(void (*)(void *), void *) = 0;
    int (*cpus)(void) = 0;
    if (!ksym_find("smp_spawn_ap", &a, 0, 0) && a) spawn = (int (*)(void (*)(void *), void *))(uintptr_t)a;
    if (!ksym_find("smp_cpus", &b, 0, 0) && b) cpus = (int (*)(void))(uintptr_t)b;
    if (!spawn || !cpus || cpus() < 4) return;          /* two CPUs left at least for the programs */
    nf_stop = 0;
    nf_cpu_up = 1;                       /* until it runs: not asked for twice */
    int c = spawn(nf_cpu_main, 0);
    if (c < 0) { nf_cpu_up = 0; return; }
    nf_cpu = c;
    klog(KLOG_INFO, "net: CPU %d takes the frames of the fast cards in (docs/smp-net.md; net.fast=0 turns it off)", c);
}
/* stop the CPU (off, or this version goes): it ends within its round */
static void nf_cpu_end(void)
{
    __atomic_store_n(&nf_stop, 1, __ATOMIC_RELEASE);
    for (uint64_t t0 = clock_ms(); __atomic_load_n(&nf_cpu_up, __ATOMIC_ACQUIRE) && clock_ms() - t0 < 200;) __asm__ volatile ("pause");
    nf_cpu = -1;
}

/* ---------------------------------------------------------- the calls of netfast.h (no kernel's lock) */
static uint64_t nf_ident(int ns)
{
    int h;
    if (nf_on != 1 || !(h = nf_hold())) return 0;
    struct sock *s = nf_sock_note(ns, 0);
    if (!s && ns >= 0 && ns < NSOCK && socks[ns].used && socks[ns].type == NET_TCP && nf_connected(&socks[ns])) {
        s = &socks[ns];                                  /* through another card: an id for nf_empty, the rest the old way */
        nf_n2[NF2_EMPTYONLY]++;
    }
    uint64_t id = s ? nf_id_of(s) : 0;
    nf_release(h);
    return id;
}
static long nf_recv(int ns, uint64_t id, void *buf, size_t n, int all)
{
    int h;
    if (nf_on != 1 || nf_slow(ns, id) || !(h = nf_hold())) { nf_n[NF_BUSYS]++; return NF_BUSY; }
    long r = NF_BUSY;
    struct sock *s = nf_sock_note(ns, id);
    if (s && !s->err) {
        if (all && s->rx_len < n && !s->fin_rcvd) r = -EAGAIN;          /* MSG_WAITALL: the rest still to come */
        else if (s->rx_len) {
            r = net_recvfrom(ns, buf, n, NET_NONBLOCK, 0, 0, 0);
            if (r <= 0) r = NF_BUSY;
        } else if (!s->fin_rcvd) r = -EAGAIN;
    }
    nf_release(h);
    if (r > 0) nf_n[NF_RECV]++; else if (r == NF_BUSY) nf_n[NF_BUSYS]++;
    return r;
}
static long nf_send(int ns, uint64_t id, const void *buf, size_t n, int all)
{
    int h;
    if (nf_on != 1 || nf_slow(ns, id) || !(h = nf_hold())) { nf_n[NF_BUSYS]++; return NF_BUSY; }
    long r = NF_BUSY;
    struct sock *s = nf_sock_note(ns, id);
    if (s && !s->err && !s->fin_queued && (s->state == ESTAB || s->state == CLOSE_WAIT)) {
        uint32_t room = TXC(s) - s->tx_len;
        if (all && room < n) r = -EAGAIN;
        else r = net_send(ns, buf, n, NET_NONBLOCK);
        if (r == 0) r = -EAGAIN;
        else if (r < 0 && r != -EAGAIN) r = NF_BUSY;
    }
    nf_release(h);
    if (r > 0) nf_n[NF_SEND]++; else if (r == NF_BUSY) nf_n[NF_BUSYS]++;
    return r;
}
static int nf_poll(int ns, uint64_t id)
{
    int h;
    if (nf_on != 1 || nf_slow(ns, id) || !(h = nf_hold())) return NF_BUSY;
    struct sock *s = nf_sock_note(ns, id);
    int m = s ? net_sock_poll(ns) : NF_BUSY;
    nf_release(h);
    return m;
}
static void nf_kick_set(void (*fn)(int ns))         /* linux.ko, in the kernel-task world: after it no kick runs the old one */
{
    nl_enter();
    nf_kick_fn = fn;
    nl_leave();
}
static int nf_rx_now(void)
{
    if (nf_on != 1 || nl_bkl_mine() || !nf_lock_n(64, 0)) return 0;
    int got = nf_ready() ? nf_round() : 0;
    nf_unlock();
    return got > 0;
}
/* a look without the lock at a socket of the first block (its memory is never given back, the directory of the others is).
 * No driver is called: for a connection through any card (nf_ident hands every connected one of the first block an id) */
static int nf_empty(int ns, uint64_t id)
{
    if (nf_on != 1 || ns < 0 || ns >= NSOCK) return 0;
    const volatile struct sock *s = &socks[ns];
    if (!s->used || s->type != NET_TCP || ((uint64_t)s->iss << 16 | s->lport | 1ull << 63) != id) return 0;
    if (s->state != ESTAB && s->state != FIN_WAIT1 && s->state != FIN_WAIT2) return 0;
    return !s->rx_len && !s->fin_rcvd && !s->err;
}
/* a module went (net_mod_gone, the lock held): a linux.ko that crashed leaves its kick behind; its next start hands a new one */
static void nf_mod_gone(struct module *m, int handover)
{
    const char *nm = m ? mod_name(m) : 0;
    if (!handover && nf_kick_fn && nm && !strcmp(nm, "linux")) nf_kick_fn = 0;
}
static int nf_will(int ns, uint64_t id, size_t n)
{
    int h;
    if (nf_on != 1 || nf_slow(ns, id) || !(h = nf_hold())) return NF_BUSY;
    struct sock *s = nf_sock_note(ns, id);
    int r = !s ? NF_BUSY : s->err || s->fin_rcvd || s->rx_len >= n;
    nf_release(h);
    return r;
}
const struct netp_fast netp_fast_tab = {
    NETFAST_VERSION, sizeof(struct netp_fast), nf_ident, nf_recv, nf_send, nf_poll, nf_kick_set, nf_rx_now, nf_empty, nf_will,
};

/* ---------------------------------------------------------- /proc/netfast */
static void nf_text(struct ptext *t)
{
    const char *why = nl_broken ? "on, but a call without the kernel's lock crashed with the lock held: the old way until net.ko restarts, "
                                  "the computer starts again or 1 is written here"
                      : !nl_bkl ? "on, but this core's kernel lock is not to be found: the old way"
                      : !nf_lockful ? "on, but net.ko was swapped live from a version without the network's lock: the old way until "
                                      "the computer starts again or 1 is written here"
                      : "on, but a VPN or the virtual machines' bridge is in use: the old way";
    ptext_printf(t, "%s\n", nf_on == 1 ? (nf_plain() ? "on" : why) : "off");
    if (nf_cpu_up && nf_cpu >= 0) ptext_printf(t, "the network's CPU: %d\n", nf_cpu);
    else ptext_printf(t, "the network's CPU: none\n");
    ptext_printf(t, "frames taken in %llu (TCP %llu, echo %llu), left to the main loop %llu, dropped %llu, rounds %llu, ACKs %llu\n",
                 (unsigned long long)nf_n[NF_RX], (unsigned long long)nf_n[NF_RXTCP], (unsigned long long)nf_n[NF_RXICMP],
                 (unsigned long long)nf_n[NF_DEFER], (unsigned long long)nf_n[NF_DROP], (unsigned long long)nf_n[NF_ROUNDS],
                 (unsigned long long)nf_n[NF_ACKS]);
    ptext_printf(t, "calls: recv %llu send %llu, the old way %llu, lock taken %llu, kicks %llu; main loop entries %llu, of them waited %llu\n",
                 (unsigned long long)nf_n[NF_RECV], (unsigned long long)nf_n[NF_SEND], (unsigned long long)nf_n[NF_BUSYS],
                 (unsigned long long)nf_n[NF_LOCKED], (unsigned long long)nf_n[NF_KICKS], (unsigned long long)nl_takes,
                 (unsigned long long)nl_spins);
    ptext_printf(t, "connections through other cards: %llu with an id (\"nothing yet\" answered without a lock), calls sent the "
                 "old way without a look %llu\n", (unsigned long long)nf_n2[NF2_EMPTYONLY], (unsigned long long)nf_n2[NF2_SLOW]);
    ptext_printf(t, "net-10g: main-loop looks that left a fast card to the network's CPU %llu, rounds after which it let a waiting call in "
                 "%llu, calls that got the lock by waiting %llu; connections found from the last one %llu of %llu\n",
                 (unsigned long long)nf_n3[NF3_LEFT], (unsigned long long)nf_n3[NF3_YIELD], (unsigned long long)nf_n3[NF3_WAITED],
                 (unsigned long long)find_hits[0], (unsigned long long)find_hits[1]);
}
static int nf_cmd(struct ptext *t, char *s)
{
    (void)t;
    if ((s[0] != '0' && s[0] != '1') || (s[1] && s[1] != ' ' && s[1] != '\n')) return -EINVAL;
    int on = s[0] == '1';
    if (on && (!nf_lockful || nl_broken)) {             /* whoever writes it takes it on: tasks of the version before, a crash */
        nf_lockful = 1;
        nl_broken = 0;
        nf_spawn_at = 0;
        klog(KLOG_INFO, "net: the fast way is let on by hand (docs/smp-net.md)");
    }
    if (on == nf_on) return 0;
    if (!on) { nf_on = 0; nf_cpu_end(); }
    else { nf_on = 1; nf_spawn_at = 0; }
    klog(KLOG_INFO, "net: the fast way (frames and TCP without the kernel's lock): %s", on ? "on" : "off");
    return 0;
}

/* ---------------------------------------------------------- the wrapped entries */
#define NLV(name, args, call) static void name##_nl args { nl_enter(); name call; nl_leave(); }
#define NLR(type, name, args, call) static type name##_nl args { nl_enter(); type r_ = name call; nl_leave(); return r_; }
NLR(struct netp_if *, netp_attach, (const struct netp_drv *v, const struct pci_dev *d, const uint8_t mac[6], struct module *m), (v, d, mac, m))
NLV(netp_detach, (struct netp_if *n), (n))
NLV(net_arm_wol, (void), ())
NLV(net_cmdline_reapply, (void), ())
NLV(netd_clock_note, (const char *what), (what))
NLR(int, netpanel_wifi_signal, (void), ())
NLR(int, net_if_count, (void), ())
NLR(int, net_if_info, (int i, struct net_ifinfo *o), (i, o))
NLR(int, net_if_admin, (int i), (i))
NLR(int, net_if_up, (int i, int up), (i, up))
NLR(int, net_if_set_static, (int i, uint32_t a, uint32_t m, uint32_t g, uint32_t d), (i, a, m, g, d))
NLR(int, net_if_dhcp, (int i), (i))
NLR(int, net_wait_configured, (uint32_t ms), (ms))
NLR(int, net_icmp_send, (uint32_t dst, const void *p, int n), (dst, p, n))
NLR(net_sock, net_socket, (int type), (type))
NLR(int, net_bind, (net_sock s, uint32_t a, uint16_t p), (s, a, p))
NLR(int, net_connect, (net_sock s, uint32_t a, uint16_t p, uint32_t ms), (s, a, p, ms))
NLR(ssize_t, net_send, (net_sock s, const void *b, size_t n, int f), (s, b, n, f))
NLR(ssize_t, net_recv, (net_sock s, void *b, size_t n, int f, uint32_t ms), (s, b, n, f, ms))
NLR(ssize_t, net_sendto, (net_sock s, const void *b, size_t n, uint32_t a, uint16_t p), (s, b, n, a, p))
NLR(ssize_t, net_recvfrom, (net_sock s, void *b, size_t n, int f, uint32_t ms, uint32_t *a, uint16_t *p), (s, b, n, f, ms, a, p))
NLR(int, net_shutdown, (net_sock s, int how), (s, how))
NLR(int, net_close, (net_sock s), (s))
NLR(int, net_sock_poll, (net_sock s), (s))
NLR(int, net_listen, (net_sock s, int n), (s, n))
NLR(net_sock, net_accept, (net_sock s, uint32_t *a, uint16_t *p, uint32_t ms), (s, a, p, ms))
NLR(int, net_sock_info, (net_sock s, struct net_sockinfo *o), (s, o))
NLR(int, net_sock_list, (net_sock *o, int max), (o, max))

/* the virtual machines' bridge (netbr.h) and the VPN (netvpn.h): linux.ko calls these from the kernel-task world */
NLR(struct netbr_tap *, br_open, (const char *want, char *name, void (*kick)(void *arg), void *arg, int *err), (want, name, kick, arg, err))
NLV(br_close, (struct netbr_tap *t), (t))
NLR(int, br_room, (const struct netbr_tap *t, int frames), (t, frames))
NLR(int, br_send, (struct netbr_tap *t, const uint8_t *frame, int len), (t, frame, len))
NLR(int, br_recv, (struct netbr_tap *t, uint8_t *frame, int cap), (t, frame, cap))
NLR(int, br_waiting, (const struct netbr_tap *t), (t))
NLR(int, br_recv_big, (struct netbr_tap *t, uint8_t *frame, int cap, int kinds, struct netbr_gso *g), (t, frame, cap, kinds, g))
const struct netbr_ops netp_bridge_ops = {
    .version = NETBR_VERSION, .size = sizeof(struct netbr_ops),
    .open = br_open_nl, .close = br_close_nl, .room = br_room_nl, .send = br_send_nl, .recv = br_recv_nl, .waiting = br_waiting_nl,
    .recv_big = br_recv_big_nl,
};
NLR(struct netvpn_tun *, vpn_open, (const char *want, char *name, void (*kick)(void *arg), void *arg, int *err), (want, name, kick, arg, err))
NLV(vpn_close, (struct netvpn_tun *t), (t))
NLR(int, vpn_send, (struct netvpn_tun *t, const uint8_t *ip, int len), (t, ip, len))
NLR(int, vpn_recv, (struct netvpn_tun *t, uint8_t *ip, int cap), (t, ip, cap))
NLR(int, vpn_waiting, (const struct netvpn_tun *t), (t))
NLR(int, vpn_state, (const struct netvpn_tun *t), (t))
NLR(int, vpn_is_tun, (int i), (i))
NLR(int, vpn_mtu, (int i), (i))
NLR(int, vpn_set_mtu, (int i, int mtu), (i, mtu))
NLR(int, vpn_set_addr, (int i, uint32_t addr, int plen, uint32_t peer), (i, addr, plen, peer))
NLR(int, vpn_del_link, (int i), (i))
NLR(int, vpn_route_add, (const struct netvpn_route *r, int replace), (r, replace))
NLR(int, vpn_route_del, (const struct netvpn_route *r), (r))
NLR(int, vpn_route_get, (int i, struct netvpn_route *r), (i, r))
NLR(int, vpn_route_lookup, (uint32_t dst, uint32_t mark, struct netvpn_route *r), (dst, mark, r))
NLR(int, vpn_rule_add, (const struct netvpn_rule *r), (r))
NLR(int, vpn_rule_del, (const struct netvpn_rule *r, int has_prio, int has_table), (r, has_prio, has_table))
NLR(int, vpn_rule_get, (int i, struct netvpn_rule *r), (i, r))
NLV(vpn_sock_mark, (int ns, uint32_t mark), (ns, mark))
NLR(int, vpn_kill_on, (void), ())
NLR(int, vpn_arp_get, (int i, uint32_t *ip, uint8_t mac[6], int *ifindex, int *complete), (i, ip, mac, ifindex, complete))
const struct netvpn_ops netp_vpn_ops = {
    NETVPN_VERSION, sizeof(struct netvpn_ops),
    vpn_open_nl, vpn_close_nl, vpn_send_nl, vpn_recv_nl, vpn_waiting_nl, vpn_state_nl,
    vpn_is_tun_nl, vpn_mtu_nl, vpn_set_mtu_nl, vpn_set_addr_nl, vpn_del_link_nl,
    vpn_route_add_nl, vpn_route_del_nl, vpn_route_get_nl, vpn_route_lookup_nl, vpn_rule_add_nl, vpn_rule_del_nl, vpn_rule_get_nl,
    vpn_sock_mark_nl, vpn_kill_on_nl,
    vpn_arp_get_nl,
};

/* net_mod.c's init and exit */
static struct ptext_file nf_file;
static void nf_start(struct module *self, int how)
{
    nl_find_bkl();
    if (nf_on < 0) nf_on = kcmdline_int("net.fast", 1) != 0;
    if (how == 2) {                      /* a restart after a crash: no exit ran, the CPU still goes round in the old code */
        nf_cpu_end();
        for (uint64_t t0 = clock_us(); clock_us() - t0 < 10000;) {       /* a call of a thread's CPU ends within microseconds */
            int o = __atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE);
            if (o == NL_FREE || o == NL_BKL) break;
            __asm__ volatile ("pause");
        }
        nl_reset();
        nf_ntouch = 0;
    }
    if (how != 1) { nf_lockful = 1; nl_broken = 0; }       /* no task waits in a version without the lock (above) */
    /* nf_cpu_up: the CPU clears it itself when it ends (in the version before's exit, or just now); one that did not end in
     * time keeps it, so that no second CPU is asked for */
    nf_beat = clock_ms();
    nf_spawn_at = 0;
    nf_file.path = "/proc/netfast";
    nf_file.text = nf_text;
    nf_file.cmd = nf_cmd;
    ptext_add(&nf_file, self);
    void (*set)(const struct netp_fast *) = (void (*)(const struct netp_fast *))mod_symbol(NETFAST_SETTER);
    if (set) set(&netp_fast_tab);
}
static void nf_end(int handover)
{
    nf_cpu_end();
    if (handover) return;
    nf_kick_fn = 0;
    void (*set)(const struct netp_fast *) = (void (*)(const struct netp_fast *))mod_symbol(NETFAST_SETTER);
    if (set) set(0);
}
