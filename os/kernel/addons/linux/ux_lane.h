/* ux_lane.h -- system calls on sockets between two programs of this computer and on eventfds without the kernel's lock
 * (part of linux.c; the calls themselves are in ux_lane.c, after ux_sock.c).
 *
 * Before: each send, recv, poll, eventfd read or write went through the thread's kernel task with the kernel's lock: 4 to 5
 * us, and up to 50 when the main loop held the lock.  Now the CPU that runs the thread does the call itself with ln_lock,
 * a small lock of its own, when the call cannot wait or can wait parked (as futex does), and leaves everything else (NEED)
 * to the old way.
 *
 * WHAT ln_lock PROTECTS: the receive queue of a stream socket (rq, rq_bytes, rq_n, seq_in), an eventfd's count, kpw_head,
 * the lists below.  What else such a call looks at (peer, state, shut_*, peer_gone ...) only changes with the kernel's
 * lock; whoever changes it takes ln_lock afterwards (ln_wake, ln_drop_obj) before it frees anything, so a call that is in
 * the middle is over by then.
 * It is fair (tickets: the low half is the number served now, the high half the next one to give out), because a task that
 * holds the kernel's lock waits for it too, and stood behind the lanes' CPUs for milliseconds with a plain lock.
 * LOCK ORDER: the kernel's lock, ln_lock, fw_lock, mm->lock.  Nobody waits, frees files or queues a thread inside.
 *
 * LANES.  A table that says which object a program's fd is.  Only the old way writes it, after a call on that fd; a lane
 * goes when its object is freed (ln_drop_obj), when the program closes or replaces an fd or ends (ln_drop_up), and all go
 * when somebody changes whether a file waits (ln_drop_all).
 *
 * WHO WAITS.  A kernel task that waits for an object says so (lnw, or poll's kpw) before it looks at it; as long as one
 * does, calls that would have to wake it go the old way.  A thread parked here stands in ln_slots and in linux.c's park
 * list with pk_sleep 2: whoever takes it off lets it run its call again (rip stands at it).  It wakes at the latest after
 * LN_LOOK_NS and looks again, so a lost wake-up costs a tenth of a second and not a hang. */
#define LN_N       512
#define LN_SLOTS   128
#define LN_FDS     8
#define LN_LOOK_NS 100000000ull
#define LN_MARK    0x4C414E45u                          /* pk_uaddr >> 32: parked by ln_park (no user address, no frame) */
struct lane { struct uproc *up; void *o; int fd; uint8_t kind, nonblock; };                         /* kind: 1 socket, 2 eventfd, 3 pipe, 4 epoll, 5 TCP */
struct ln_slot { struct uthread *t; int n; const void *o[LN_FDS]; };
struct lnw { struct lnw *next; const void *o; };
static kspinlock ln_lock = KSPINLOCK_INIT;
static void ln_get(void)
{
    uint16_t me = (uint16_t)(__atomic_fetch_add(&ln_lock.locked, 0x10000u, __ATOMIC_ACQUIRE) >> 16);
    while ((uint16_t)__atomic_load_n(&ln_lock.locked, __ATOMIC_ACQUIRE) != me) __asm__ volatile ("pause");
}
static void ln_put(void)                                /* the low half alone: no carry into the tickets */
{
    uint32_t v = __atomic_load_n(&ln_lock.locked, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&ln_lock.locked, &v, (v & 0xFFFF0000u) | ((v + 1) & 0xFFFFu), 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { }
}
static struct lane lanes[LN_N];
static struct ln_slot ln_slots[LN_SLOTS];               /* fw_lock */
static volatile int ln_parked;                          /* fw_lock */
/* smp-linux: a wait for more than LN_FDS objects (poll of many fds, an epoll of many items) parks here; its mark's slot number is
 * LN_SLOTS + the place.  A version without this table takes such a thread for nobody's: it wakes at its LN_LOOK_NS and asks again */
#define LN_BIG_O   72
#define LN_BIGS    32
struct ln_big { struct uthread *t; int n; const void *o[LN_BIG_O]; };
static struct ln_big ln_bigs[LN_BIGS];                  /* fw_lock */
static volatile int ln_bparked;                         /* fw_lock */
static struct lnw *lnw_head;
static volatile int ln_on, ln_kvm, ln_kq;               /* ln_on: /proc/lanes, linux.lanes=1; ln_kq: the main loop wakes those that wait for any change */
static int ln_asked;                                    /* the command line was read */
static volatile uint64_t ln_seq, ln_last[256];          /* ln_lock: changes by lanes; an object's last one, by ln_hash */
static uint64_t ln_did[8];                              /* /proc/cpustat, not exact: sent, received, nothing there, eventfd, polls, parked, woken, to the old way */
static void ln_kq_wake(void);
struct ksnap { uint64_t kicks, lanes; };                /* ux_event.c: what a poll loop takes before it looks at its files */
struct kpset;
static void ksnap_take(struct ksnap *sn);
static int ksnap_sleep(struct uthread *t, const struct ksnap *sn, uint64_t deadline, int slow, const struct kpset *ks);
static unsigned ln_hash(const void *o) { return (unsigned)(((uint64_t)(uintptr_t)o >> 4) * 0x9E3779B97F4A7C15ull >> 56); }
static long ln_fast(struct uthread *t, long nr);
static int ln_timed(long nr);                          /* smp-linux: below */

/* smp-net (docs/smp-net.md): kind 5 (LN_TCP; smp-linux's 3 and 4 are pipes and epolls), a TCP connection to another computer, through net.ko's calls without
 * the kernel's lock (netfast.h).  The thread's CPU sends on the wire and takes what came from the socket itself; one that has to
 * wait parks for LN_NSKEY(its net.ko socket), and net.ko's kick (ln_nf_kick) lets it run when something comes.
 * ln_tcp[i] stands beside lanes[i] (struct lane keeps its form for a live linux.ko): the net.ko socket and the connection's
 * id, written with ln_lock when the lane is.  Nothing here calls net.ko with ln_lock or fw_lock held (netfast.h's order). */
#include "netfast.h"
#define LN_TCP   5                                      /* the lane kind; ln_lane_poll and ln_epoll turn it away (-1: the old way) */
#define LN_TBUF  32768u                                 /* the most one call (or one piece of a send) of kind 5 copies, in its CPU's own buffer */
#define LN_NSKEY(ns) ((const void *)(uintptr_t)(0x7FF0000000000000ull + (uint64_t)(uint32_t)(ns)))
static const struct netp_fast *volatile ln_nf;          /* net.ko's table, 0: none (ux_set_netfast) */
static volatile int ln_nf_in;                           /* calls into it now */
static struct { int ns; uint64_t id; } ln_tcp[LN_N];
static uint8_t ln_tbuf[SMP_MAX_CPUS][LN_TBUF];
static volatile uint32_t ln_tcp_eats;                   /* ln_lock: a lane cleared a socket's ns_last bit (net_watch looks) */
static uint64_t ln_tdid[6];                             /* /proc/lanes: TCP sent, received, empty, parked, kicks, to the old way */
/* engine-poll0 (ln_poll): a poll that does not wait and asks a TCP lane off the fast way only for reading (these bits)
 * gets net.ko's look without a lock (nf_empty).  /proc/lanes' eighth line: sockets found empty so, polls answered with them */
#define LN_PIN (KP_IN | KP_RDNORM | KP_RDHUP)
static uint64_t ln_p0[2];
/* when a thread last went to park for net.ko socket ns (by ns & 1023): a parked thread looks again within LN_LOOK_NS and
 * parks anew, so a kick for a socket nobody parked for lately needs no ln_lock (a stream kicks for every segment) */
static volatile uint64_t ln_tpark[1024];
static const struct netp_fast *ln_nf_get(void);
static void ln_nf_put(void);
void ux_set_netfast(const struct netp_fast *f);
static void ln_nf_gone(struct module *m, int handover);
static void ln_nf_end(void);
struct usock;
static struct usock *ln_tcp_lane(struct uthread *t, int fd, int mode, int *ns, uint64_t *id, int *nonblock);
static int ln_tbits(const struct usock *s, int n);

/* smp-net 2 (docs/smp-net.md "Sends over 32 KB"): a send on a TCP lane of more than LN_TBUF goes in pieces of
 * LN_TPIECE, each copied into the CPU's buffer and handed to net.ko as before (ln_tsend).  Where the lane stops before the
 * end (a blocking send whose next piece finds no room, the network's lock taken, a page not in, an error), the old way
 * ends the call from there: ln_tcs says how far the lane came, for the thread and the call (its number, fd and first two
 * arguments) and the socket.  Taken by ln_tc_run when CPU 0 does the call, by ln_tc_sig when a signal handler is to run
 * first (the call then ends with what went, as Linux's), by ln_tc_drop when the thread ends; while t has one, its lane
 * sends go the old way (bots-lost's call run again).  New variables only: struct lane and the rest keep their form. */
#define LN_TPIECE 32120u                                /* 22 segments of 1460 (the MSS at MTU 1500): a piece ends on a full one */
#define LN_TSMAX  (1ull << 30)                          /* a send of more goes the old way */
#define LN_TC     64
struct ln_tc { struct uthread *t; struct usock *s; uint64_t a1, a2, done; long nr; int tid, fd, ns; };
static struct ln_tc ln_tcs[LN_TC];                      /* ln_lock */
static volatile int ln_tcn;                             /* ln_lock: entries in use (read without it: any at all?) */
/* /proc/lanes: TCP sends over LN_TBUF: calls, pieces, bytes the lane sent in them, calls whose rest the old way did, non-blocking
 * ones that ended short (the ring full), and ones that ended short because ln_tcs had no room (never expected) */
static uint64_t ln_tsp[6];
/* net-10g (docs/smp-net.md part 7): a blocking send on a TCP lane whose next piece finds no room in the send ring
 * waits for it on the lane (ln_troom): it watches the socket's kicks (ln_tkick, counted by ln_nf_kick for every segment that
 * comes for the socket, an ACK too) without any lock and tries again when one came, or every LN_TLOOK_NS.  Only after
 * LN_TWAIT_NS with no piece sent does it hand the rest to the old way as before (or, nothing sent yet, let the old way do the
 * call).  Ln_tw: /proc/lanes' ninth line (waits, pieces sent after a wait,
 * waits that ran out).  New variables only */
#define LN_TWAIT_NS 5000000ull
#define LN_TLOOK_NS 50000ull
static volatile uint32_t ln_tkick[1024];
static uint64_t ln_tw[3];
/* net-10g: a recv, read or recvmsg on a TCP lane takes up to LN_TRMAX in one call, in pieces of LN_TBUF while full ones
 * come (each piece under the network's lock once, as one call took before; the window opens for the sender piece by piece).
 * The receiver's 512 KB ring stood full the whole time).  A MSG_WAITALL of more than LN_TBUF (up to LN_TRMAX) stays on the
 * lane when all of it is there already (else the old way, as before).  While a lane call reads the socket, ln_trd[ns & 1023]
 * holds the time it began: the socket's other lane readers wait for it (up to LN_TRD_NS, else the old way), so one call's
 * bytes stay in one run (the old way's readers do not look: two threads that read one stream both ways at once never had
 * that); a mark older than LN_TRD_OLD is nobody's.  ln_trn: /proc/lanes' tenth line (calls that took more than one piece,
 * the pieces after the first, WAITALL calls over LN_TBUF done on the lane, readers that waited for another).  New variables
 * only */
#define LN_TRMAX   262144u
#define LN_TRD_NS  200000ull
#define LN_TRD_OLD 10000000ull
static volatile uint64_t ln_trd[1024];
static uint64_t ln_trn[4];
static long ln_tc_run(struct uthread *t, long nr);
static void ln_tc_sig(struct uthread *t);
static void ln_tc_drop(struct uthread *t);
static int ln_tc_mine(struct uthread *t);
static int ln_tc_put(struct uthread *t, struct usock *s, int ns, long nr, int fd, uint64_t done);

/* smp-net 3: one send call at a time on a stream socket, as Linux's socket lock (the LLM engine moves tensors
 * over these sockets: two sends that met inside one call would be a garbled stream).  A mark says which thread's send call is
 * in the middle on a socket: the old way takes it for each send call on a stream socket for the whole call, waits while
 * another thread has it (ux_wait, so the kernel's lock is free meanwhile) and answers EAGAIN to one that may not wait; a TCP
 * lane takes it for its send (ln_tcp_lane) and keeps it when it hands the rest over (ln_tcs: the old way's call gives it
 * back); a local socket's lane send only looks (its message goes in whole under ln_lock).  It goes when the call ends
 * (ln_so_leave, ln_so_put_ap), when a signal ends a handed-over call (ln_tc_sig), when the thread ends, when the socket is
 * freed (ln_drop_obj), and at the thread's next call on CPU 0 when its call did not end (ln_so_enter).  A send turned away meanwhile marks it (refused):
 * whoever gives it back wakes the socket's waiters.  One old-way send that waits is the next (nt): the mark goes on to it, not back to the table, so a lane
 * that sends again and again cannot keep it from the waiter (whose looks are 1 ms apart); it says so when it stops waiting without it. */
#define LN_SO 256
struct ln_so { const void *s; struct uthread *t, *nt; int tid, ntid, refused; };
static struct ln_so ln_sos[LN_SO];                      /* ln_lock: ln_son entries, packed */
static volatile int ln_son;
/* /proc/lanes: old-way send calls that waited for another's, non-blocking ones turned away, lane sends sent the old way for
 * another's mark, marks not taken because the table was full (the call goes on without), and marks a call left behind
 * (linux.ko started again in the middle of it: ln_so_enter) */
static uint64_t ln_sod[5];
static int ln_so_at(const void *s) { for (int i = 0; i < ln_son; i++) if (ln_sos[i].s == s) return i; return -1; }
static int ln_so_mine(const struct ln_so *e, const struct uthread *t) { return e->t == t && e->tid == t->tid; }
static int ln_so_next(const struct ln_so *e, const struct uthread *t) { return e->nt == t && e->ntid == t->tid; }
/* ln_lock is held: may t send on s now (nobody's send call is in the middle, or it is t's own)? */
static int ln_so_free(const struct uthread *t, const void *s) { int i = ln_son ? ln_so_at(s) : -1; return i < 0 || ln_so_mine(&ln_sos[i], t); }
/* ln_lock is held: s is t's from now on (1; also when it was already), or 0: another's (it is told it turned one away; t is
 * the next when it will wait and there is none yet), no room */
static int ln_so_get(struct uthread *t, const void *s, int wait)
{
    int i = ln_son ? ln_so_at(s) : -1;
    if (i >= 0) {
        struct ln_so *e = &ln_sos[i];
        if (ln_so_mine(e, t)) return 1;
        e->refused = 1;
        if (wait && !e->nt) { e->nt = t; e->ntid = t->tid; }
        return 0;
    }
    if (ln_son >= LN_SO) return 0;
    struct ln_so *e = &ln_sos[ln_son++];
    memset(e, 0, sizeof *e);
    e->s = s;
    e->t = t;
    e->tid = t->tid;
    return 1;
}
static void ln_so_del(int i)                            /* ln_lock is held: entry i goes */
{
    ln_sos[i] = ln_sos[--ln_son];
    memset(&ln_sos[ln_son], 0, sizeof ln_sos[0]);
}
/* ln_lock is held: entry i's owner gives it back: to the next, or the entry goes.  1: the socket's waiters are to be woken
 * (the next, or one that was turned away) */
static int ln_so_rm(int i)
{
    struct ln_so *e = &ln_sos[i];
    if (e->nt) {
        e->t = e->nt;
        e->tid = e->ntid;
        e->nt = 0;
        e->ntid = 0;
        return 1;
    }
    int ref = e->refused;
    ln_so_del(i);
    return ref;
}
static long ln_so_enter(struct uthread *t, long nr, struct usock **so);
static void ln_so_leave(struct uthread *t, struct usock *s);
static void ln_so_put_ap(struct uthread *t, struct usock *s);

static struct lane *ln_at(struct uproc *up, int fd)
{
    uint64_t x = ((uint64_t)(uintptr_t)up >> 4) * 0x9E3779B97F4A7C15ull;
    return &lanes[((x >> 40) + (unsigned)fd) & (LN_N - 1)];
}
static void ln_dq_drop(const void *o);
static void ln_drop_obj(const void *o)
{
    ln_get();
    for (int i = 0; i < LN_N; i++) if (lanes[i].o == o) memset(&lanes[i], 0, sizeof lanes[i]);
    ln_dq_drop(o);                                      /* p1-ipc: a wake-up handed on for it goes too */
    int so = ln_son ? ln_so_at(o) : -1;                 /* smp-net 3: a send's mark on a socket that is freed */
    if (so >= 0) ln_so_del(so);
    ln_put();
}
static void ln_drop_up(const struct uproc *up)          /* 0: all */
{
    ln_get();
    for (int i = 0; i < LN_N; i++) if (lanes[i].o && (!up || lanes[i].up == up)) memset(&lanes[i], 0, sizeof lanes[i]);
    ln_put();
}

/* kernel tasks that wait for o (the kernel's lock is held) */
static void lnw_add(struct lnw *w, const void *o)
{
    w->o = o;
    ln_get();
    w->next = lnw_head;
    lnw_head = w;
    ln_put();
}
static void lnw_del(struct lnw *w)
{
    ln_get();
    for (struct lnw **p = &lnw_head; *p; p = &(*p)->next)
        if (*p == w) { *p = w->next; break; }
    ln_put();
}

/* fw_lock is held, t leaves the park list: its slot is free again */
static int ln_mine(const struct uthread *t) { return (uint32_t)(t->pk_uaddr >> 32) == LN_MARK; }
static void ln_unslot(struct uthread *t)
{
    if (!ln_mine(t)) return;
    unsigned i = (unsigned)(t->pk_uaddr >> 16) & 0xFFFF;
    if (i >= LN_SLOTS) {                                /* smp-linux */
        struct ln_big *b = &ln_bigs[(i - LN_SLOTS) & (LN_BIGS - 1)];
        if (b->t == t) { b->t = 0; ln_bparked--; }
        return;
    }
    struct ln_slot *s = &ln_slots[i & (LN_SLOTS - 1)];
    if (s->t == t) { s->t = 0; ln_parked--; }
}
/* ln_lock is held: the threads parked for o (0: all) off the list; the caller lets them run with ln_run, without ln_lock */
static struct uthread *ln_collect(const void *o)
{
    struct uthread *l = 0;
    if (!ln_parked && !ln_bparked) return 0;
    kspin_lock(&fw_lock);
    for (int i = 0; i < LN_SLOTS && ln_parked; i++) {
        struct ln_slot *s = &ln_slots[i];
        struct uthread *t = s->t;
        if (!t) continue;
        int m = !o;
        for (int k = 0; k < s->n && !m; k++) m = s->o[k] == o;
        if (!m) continue;
        s->t = 0;
        ln_parked--;
        pk_unlink_locked(t);
        t->pk_sleep = 0;
        t->pk_next = l;
        l = t;
    }
    for (int i = 0; i < LN_BIGS && ln_bparked; i++) {     /* smp-linux */
        struct ln_big *b = &ln_bigs[i];
        struct uthread *t = b->t;
        if (!t) continue;
        int m = !o;
        for (int k = 0; k < b->n && !m; k++) m = b->o[k] == o;
        if (!m) continue;
        b->t = 0;
        ln_bparked--;
        pk_unlink_locked(t);
        t->pk_sleep = 0;
        t->pk_next = l;
        l = t;
    }
    kspin_unlock(&fw_lock);
    return l;
}
static void ln_run(struct uthread *l)
{
    while (l) {
        struct uthread *n = l->pk_next;
        l->pk_next = 0;
        ln_did[6]++;
        sched_enqueue(l);
        l = n;
    }
}
static void ln_wake(const void *o)
{
    ln_get();
    struct uthread *l = ln_collect(o);
    ln_put();
    ln_run(l);
}

/* ln_lock is held: t waits for one of the n objects, until deadline (clock_ns, 0 = none), then runs call nr again.
 * 1: parked, the caller must not touch t any more; 0: a signal waits, or there is no room */
static int ln_park(struct uthread *t, const void *const *o, int n, uint64_t deadline, long nr)
{
    fpu_save_here(t);
    uint64_t look = clock_ns() + LN_LOOK_NS;
    kspin_lock(&fw_lock);
    int i = 0;
    if (n > LN_FDS) {                                   /* smp-linux: a big one */
        while (i < LN_BIGS && ln_bigs[i].t) i++;
        if (i == LN_BIGS || n > LN_BIG_O) { kspin_unlock(&fw_lock); return 0; }
        struct ln_big *b = &ln_bigs[i];
        for (int k = 0; k < n; k++) b->o[k] = o[k];
        b->n = n;
        b->t = t;
        ln_bparked++;
        i += LN_SLOTS;
    } else {
        while (i < LN_SLOTS && ln_slots[i].t) i++;
        if (i == LN_SLOTS) { kspin_unlock(&fw_lock); return 0; }
        struct ln_slot *s = &ln_slots[i];
        for (int k = 0; k < n; k++) s->o[k] = o[k];
        s->n = n;
        s->t = t;
        ln_parked++;
    }
    int pend = pk_hold(t);                              /* bots-lost (linux.c) */
    t->pk_mm = 0;
    t->pk_uaddr = (uint64_t)LN_MARK << 32 | (uint64_t)i << 16 | (uint64_t)(nr & 0xFFFF);
    t->pk_bits = 0;
    t->pk_deadline_ns = deadline && deadline < look ? deadline : look;
    t->pk_sleep = 2;
    t->pk_rem_uaddr = 0;
    t->pk_rem_ns = deadline;
    t->regs.rip -= 2;
    t->parked = 1;
    t->pk_next = pk_head;
    pk_head = t;
    if (t->pk_deadline_ns < pk_soonest) { pk_soonest = t->pk_deadline_ns; tm_need(pk_soonest); }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (t->kick || pk_should_stop(t)) {
        pk_unlink_locked(t);
        ln_unslot(t);
        t->pk_sleep = 0;
        t->regs.rip += 2;                       /* poll keeps the mark: its deadline, for the old way */
        if (!ln_timed(nr)) t->pk_uaddr = 0;
        t->pending = pend;
        kspin_unlock(&fw_lock);
        return 0;
    }
    ln_did[5]++;
    kspin_unlock(&fw_lock);
    return 1;
}
/* call nr runs again after ln_park: 1 and its deadline (once) */
static int ln_again(struct uthread *t, long nr, uint64_t *deadline)
{
    if (!ln_mine(t) || (long)(t->pk_uaddr & 0xFFFF) != nr) return 0;
    *deadline = t->pk_rem_ns;
    t->pk_uaddr = 0;
    return 1;
}
/* smp-linux: the call began without the kernel's lock and parked there (ln_park keeps its deadline): what is left of it */
static int64_t ln_left(struct uthread *t, long nr, int64_t timeout_ns)
{
    uint64_t dl;
    if (!ln_again(t, nr, &dl) || !dl) return timeout_ns;
    uint64_t now = clock_ns();
    return dl > now ? (int64_t)(dl - now) : 0;
}

/* a signal came while t stood at the call it was to run again (off the park list): the call ends with EINTR */
static int call_restarts(long nr);
static void ln_intr(struct uthread *t)
{
    if (!ln_mine(t)) return;
    long nr = (long)(t->pk_uaddr & 0xFFFF);
    t->pk_uaddr = 0;
    if ((long)t->regs.rax != nr) return;
    t->regs.rip += 2;
    t->regs.rax = (uint64_t)-EINTR;
    t->restart_nr = call_restarts(nr) ? nr : -1;            /* whoever sends the signal runs this; a socket with a limit never parks */
    if (t->restart_nr < 0 && ptr_n) ptr_cut(t, nr);          /* traced: a poll restarts unless a handler runs (ux_ptrace.c) */
}

/* smp-linux: poll and epoll without the kernel's lock (ux_lane_poll.c).  Two more kinds of lanes: 3 the read or write
 * end of a pipe (o is its open file; the core's pipe, so only its state is looked at, never read or written here: ln_lane_poll),
 * 4 an epoll (o is the struct epoll).  epoll_wait and epoll_pwait walk the epoll's items with ln_lock held; whoever changes the
 * list or an item's fields (ux_event.c: epoll_ctl, item_unlink, ep_release) does it with ln_lock held, and a scan of the old way,
 * which moves items and writes their edge state, runs with ln_ep_busy raised (taken and let go with ln_lock): an epoll_wait that
 * sees it goes the old way.  poll, ppoll, epoll_wait and epoll_pwait keep the mark of ln_park (its deadline) until the call is
 * over, the old way's too (ln_timed). */
#define LN_EPEV 64                                      /* an epoll_wait without the lock reports at most so many */
#define LN_EPITEMS 64                                   /* and looks at epolls of at most so many items */
#define LN_POLLMAX 64                                   /* a poll without the lock: at most so many fds (LN_BIG_O: one place more for an epoll) */
static volatile int ln_ep_busy;                         /* ln_lock: the old way scans an epoll */
static volatile int ln_big;                             /* /proc/lanes 2: the large fenced programs too (ux_fence.c, fence_lane) */
static uint64_t ln_did2[8];                             /* /proc/cpustat: epoll waits answered, parked; ppoll; epoll the old way: busy,
                                                         * not a lane kind, more than LN_FDS to wait for, more ready than fit or
                                                         * edge or one-shot ready */
static int ln_timed(long nr) { return nr == 7 || nr == 271 || nr == 232 || nr == 281; }
static long ln_epoll(struct uthread *t, long nr, int epfd, uint64_t uev, int max, int timeout_ms);
static long ln_ppoll(struct uthread *t);
static int ln_lane_poll(const struct lane *l, const void **ko);
static int ln_poll_text(char *b, size_t cap);
static uint64_t ln_kk[3][6];                            /* /proc/cpustat: read, write, ioctl the old way, by what the fd is (ln_kk_kind) */
static int ln_kk_kind(int fd);

/* p1-ipc: pipes' reads and writes (kind 3) without the kernel's lock, and wake-ups of kernel tasks handed on.
 * PIPES: the core moves the bytes (proc_pipe_lane, proc.c, with its pipe_lk; looked up with mod_symbol, so this linux.ko
 * still loads in a core without it, and pipes go the old way there); the lane looks up the pipe's end, checks who waits,
 * kicks and parks as for sockets.  The object a pipe's waits and kicks name is the core's struct pipe (proc_pfile_kobj).
 * HANDED ON: before, a call whose object a kernel task waited for (an old-way poll or epoll with a timerfd or a network
 * socket beside it: Chromium's, Firefox's, glib's loops; a blocking read the old way) went the old way, since only a holder
 * of the kernel's lock can wake a kernel task.  Now the lane does the call and puts the object into ln_dq; CPU 0's main
 * loop (pk_timeouts, with the kernel's lock) does the old way's wake-up for it: wake() for a socket, efd_changed() for an
 * eventfd, proc_pipe_wake() for a pipe's end.  The first entry sends CPU 0 an IPI (tm_need), so a halted CPU 0 comes at
 * once.  An entry goes when its object is freed (ln_drop_obj, which every free of a lane's object calls first); while
 * ln_dq is full, such calls go the old way as before.  A rollback to a linux.ko without ln_dq after a crash loses the
 * entries in it: their waiters wake at the next change of the object (or their own timeout). */
#define LN_DQ 64
struct ln_dqe { const void *o; uint8_t kind; };          /* kind: 1 socket, 2 eventfd, 3 a pipe's end (o: its open file) */
static struct ln_dqe ln_dq[LN_DQ];                      /* ln_lock */
static volatile int ln_dqn;                             /* ln_lock (read without it: anything to do?) */
typedef long (*ln_pipe_fn)(struct pfile *f, int wr, size_t n, int all, int (*copy)(void *ctx, char *p, size_t c, size_t off),
                           void *ctx, int kw_ok, int *kw);
static ln_pipe_fn volatile ln_pipe_lane;                /* the core's proc_pipe_lane, 0: none */
static void (*volatile ln_pipe_wake)(struct pfile *f);   /* the core's proc_pipe_wake */
static uint64_t ln_did3[8];                             /* /proc/lanes: pipe reads, writes, empty or full, parked, old way;
                                                         * wake-ups handed on, CPU 0 called for them, handed-on objects woken */
static void ln_dq_run(void);
static void ln_pipe_find(void);                          /* ln_init */
