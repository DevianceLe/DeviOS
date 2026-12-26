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
struct lane { struct uproc *up; void *o; int fd; uint8_t kind, nonblock; };                         /* kind: 1 socket, 2 eventfd */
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

static struct lane *ln_at(struct uproc *up, int fd)
{
    uint64_t x = ((uint64_t)(uintptr_t)up >> 4) * 0x9E3779B97F4A7C15ull;
    return &lanes[((x >> 40) + (unsigned)fd) & (LN_N - 1)];
}
static void ln_drop_obj(const void *o)
{
    ln_get();
    for (int i = 0; i < LN_N; i++) if (lanes[i].o == o) memset(&lanes[i], 0, sizeof lanes[i]);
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
    struct ln_slot *s = &ln_slots[(t->pk_uaddr >> 16) & (LN_SLOTS - 1)];
    if (s->t == t) { s->t = 0; ln_parked--; }
}
/* ln_lock is held: the threads parked for o (0: all) off the list; the caller lets them run with ln_run, without ln_lock */
static struct uthread *ln_collect(const void *o)
{
    struct uthread *l = 0;
    if (!ln_parked) return 0;
    kspin_lock(&fw_lock);
    for (int i = 0; i < LN_SLOTS; i++) {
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
    while (i < LN_SLOTS && ln_slots[i].t) i++;
    if (i == LN_SLOTS) { kspin_unlock(&fw_lock); return 0; }
    struct ln_slot *s = &ln_slots[i];
    for (int k = 0; k < n; k++) s->o[k] = o[k];
    s->n = n;
    s->t = t;
    ln_parked++;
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
        if (nr != 7) t->pk_uaddr = 0;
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
}
