/* net_lock.c -- (part of net.ko: net_mod.c includes it before the stack) smp-net, THE NETWORK'S LOCK.
 *
 * Before, net.ko's state (interfaces, ARP, sockets, TCP, the cards' rings) was the kernel's lock's: only the kernel-task world
 * touched it, one CPU at a time.  Now one lock of its own guards all of it, so that a CPU that does not hold the kernel's lock
 * (a program's thread in send or recv on its own CPU, the network's own CPU: net_fast.c, netfast.h) may take frames in and
 * send them out.
 *
 * TWO KINDS OF HOLDER.
 *  - The kernel-task world (the main loop, a task, the old way of a system call; it holds the kernel's lock): every entry into
 *    net.ko takes the lock with nl_enter and lets go with nl_leave (the tables net_mod.c hands out, the pollers, the device
 *    files).  For it the lock is one token that all its tasks share: they interleave as before at their waits, and an entry
 *    from inside net.ko (net.ko calling a name of the core that leads back into it) only counts one more.  Each task's share
 *    is counted by its task id, so a task that waits gives back exactly its own share (nl_wait_until, nl_sleep_ms: the
 *    task_wait_until and task_sleep_ms of every file of net.ko are these), and the lock is free while nobody in the kernel-task
 *    world is inside net.ko outside a wait.
 *  - A CPU without the kernel's lock (nf_lock in net_fast.c): it tries for a short while and gives up (the caller takes the
 *    old way), never waits for anything while holding it, never takes the kernel's lock inside.
 * LOCK ORDER: the kernel's lock, the network's lock, then ln_lock and fw_lock (linux.ko), the heap's.  Inside: no wait, no
 * kernel-task wake-up from a CPU without the kernel's lock.
 * The lock is fair between the two (tickets: the low half is the ticket served now, the high half the next one given out);
 * a try takes a ticket only when it is served at once. */
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"

#define NL_FREE  (-1)
#define NL_BKL   1000                    /* nl_owner: the kernel-task world */
#define NL_TASKS 32
static volatile uint32_t nl_word;
static volatile int nl_owner = NL_FREE;
static int nl_total;                     /* the kernel-task world's shares, all its tasks together */
static struct { int tid, depth; } nl_share[NL_TASKS];
static int nl_cdepth;                    /* nl_enter's plain lock (a caller without the kernel's lock): how deep */
static const volatile int *nl_bkl;       /* task.c's bkl_owner (ksym_find "task.c:bkl_owner"): which CPU holds the kernel's lock */
static volatile int nl_broken;           /* a holder without the kernel's lock never let go (it crashed): the fast way stays off */
static uint64_t nl_spins, nl_takes;      /* /proc/netfast: kernel-task world entries that had to wait, and all */

/* the kernel's lock's word.  Not found (another core): every caller counts as the kernel-task world and net_fast.c stays
 * off, which is the network as it was before */
static void nl_find_bkl(void)
{
    uint64_t a = 0;
    uint32_t sz = 0;
    if (!nl_bkl && !ksym_find("task.c:bkl_owner", &a, &sz, 0) && a && sz == sizeof(int)) nl_bkl = (const volatile int *)(uintptr_t)a;
}
static int nl_bkl_mine(void)
{
    return !nl_bkl || *nl_bkl == smp_cpu_index();
}
#define NL_DEAD_US 200000ull             /* a holder without the kernel's lock holds for microseconds: past this it is dead */
/* a ticket, served in turn; who: what nl_owner becomes when the share of a dead holder is taken back */
static void nl_take(int who)
{
    uint16_t me = (uint16_t)(__atomic_fetch_add(&nl_word, 0x10000u, __ATOMIC_ACQUIRE) >> 16);
    if ((uint16_t)__atomic_load_n(&nl_word, __ATOMIC_ACQUIRE) == me) return;
    nl_spins++;
    uint64_t t0 = clock_us();
    int seen = NL_FREE;
    while ((uint16_t)__atomic_load_n(&nl_word, __ATOMIC_ACQUIRE) != me) {
        __asm__ volatile ("pause");
        int o = __atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE);
        if (o != seen) { seen = o; t0 = clock_us(); }               /* how long this one holder holds */
        if (o < 0 || o >= NL_BKL || clock_us() - t0 <= NL_DEAD_US) continue;
        /* a CPU's call crashed with it (its thread was recovered by linux.ko's gate): ours now, the fast way off.  Exactly
         * one of this exchange and the holder's own nl_cpu_give wins: a holder that was only slow finds the lock not its
         * own any more and gives nothing back.  Only the kernel-task world (one at a time) takes tickets that wait, so the
         * served half becomes ours and the tickets given out stay as they are */
        if (!__atomic_compare_exchange_n(&nl_owner, &o, who, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) continue;   /* it let go just now */
        nl_broken = 1;
        uint32_t v = __atomic_load_n(&nl_word, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&nl_word, &v, (v & 0xFFFF0000u) | me, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { }
        klog(KLOG_ERR, "net: CPU %d held the network's lock for over %llu ms: taken back, the fast way is off (docs/smp-net.md)",
             seen, (unsigned long long)(NL_DEAD_US / 1000));
        return;
    }
}
/* after a restart from a crash (mod_live_reason 2): nobody is inside, a lock the crashed call held is free */
static void nl_reset(void)
{
    nl_word = 0;
    nl_owner = NL_FREE;
    nl_total = 0;
    nl_cdepth = 0;
    memset(nl_share, 0, sizeof nl_share);
}
static int nl_try(void)
{
    uint32_t v = __atomic_load_n(&nl_word, __ATOMIC_RELAXED);
    if ((v & 0xFFFFu) != v >> 16) return 0;
    return __atomic_compare_exchange_n(&nl_word, &v, v + 0x10000u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void nl_give(void)                /* the low half alone: no carry into the tickets */
{
    uint32_t v = __atomic_load_n(&nl_word, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&nl_word, &v, (v & 0xFFFF0000u) | ((v + 1) & 0xFFFFu), 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { }
}
/* CPU c lets go of what it holds without the kernel's lock; nothing when the kernel-task world took it back (nl_take) */
static void nl_cpu_give(int c)
{
    if (__atomic_compare_exchange_n(&nl_owner, &c, NL_FREE, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) nl_give();
}
static int nl_slot(int tid)              /* this task's share; the last slot is shared by any beyond NL_TASKS */
{
    int free = -1;
    for (int i = 0; i < NL_TASKS - 1; i++) {
        if (nl_share[i].depth && nl_share[i].tid == tid) return i;
        if (!nl_share[i].depth && free < 0) free = i;
    }
    if (free < 0) return NL_TASKS - 1;
    nl_share[free].tid = tid;
    return free;
}

/* an entry into net.ko from the kernel-task world; from a CPU without the kernel's lock it waits as a plain lock (a module
 * call on an AP with no task: none known, but then it is still safe) */
static void nl_enter(void)
{
    if (!nl_bkl_mine()) {
        int c = smp_cpu_index();
        if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) == c && nl_cdepth > 0) { nl_cdepth++; return; }    /* (not expected) */
        nl_take(c);
        __atomic_store_n(&nl_owner, c, __ATOMIC_RELEASE);
        nl_cdepth = 1;
        return;
    }
    nl_takes++;
#ifdef DEBUG
    if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) == smp_cpu_index())      /* the lock order (docs/smp-net.md) */
        klog(KLOG_ERR, "net: LOCK ORDER: the kernel-task world enters net.ko on CPU %d, which holds the network's lock as a fast caller", smp_cpu_index());
#endif
    if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) != NL_BKL) {
        nl_take(NL_BKL);
        __atomic_store_n(&nl_owner, NL_BKL, __ATOMIC_RELEASE);
    }
    nl_share[nl_slot(task_self())].depth++;
    nl_total++;
}
/* by the caller's world, as nl_enter chose; a leave that holds nothing (the lock was reset or taken back since) gives nothing */
static void nl_leave(void)
{
    if (!nl_bkl_mine()) {                                                   /* the plain lock of nl_enter's first case */
        int c = smp_cpu_index();
        if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) != c || nl_cdepth <= 0) return;
        if (--nl_cdepth > 0) return;
        nl_cpu_give(c);
        return;
    }
    if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) != NL_BKL) return;
    int i = nl_slot(task_self());
    if (nl_share[i].depth <= 0) return;
    nl_share[i].depth--;
    if (--nl_total > 0) return;
    nl_total = 0;
    __atomic_store_n(&nl_owner, NL_FREE, __ATOMIC_RELEASE);
    nl_give();
}
/* the kernel-task world waits inside net.ko: this task's share goes back for the time of the wait */
static int nl_drop(void)
{
    if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) != NL_BKL || !nl_bkl_mine()) return 0;
    int i = nl_slot(task_self()), d = nl_share[i].depth;
    if (d <= 0) return 0;
    nl_share[i].depth = 0;
    nl_total -= d;
    if (nl_total <= 0) {
        nl_total = 0;
        __atomic_store_n(&nl_owner, NL_FREE, __ATOMIC_RELEASE);
        nl_give();
    }
    return d;
}
static void nl_back(int d)
{
    if (d <= 0) return;
    if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) != NL_BKL) {
        nl_take(NL_BKL);
        __atomic_store_n(&nl_owner, NL_BKL, __ATOMIC_RELEASE);
    }
    nl_share[nl_slot(task_self())].depth += d;
    nl_total += d;
}
static int nl_wait_until(int (*cond)(void *arg), void *arg, uint32_t timeout_ms)
{
    int d = nl_drop();
    int rc = task_wait_until(cond, arg, timeout_ms);
    nl_back(d);
    return rc;
}
static void nl_sleep_ms(uint32_t ms)
{
    int d = nl_drop();
    task_sleep_ms(ms);
    nl_back(d);
}
/* DEBUG=1 builds: the cards' calls must run with the lock held */
#ifdef DEBUG
#define NL_HELD() do { if (__atomic_load_n(&nl_owner, __ATOMIC_ACQUIRE) == NL_FREE) klog(KLOG_ERR, "net: a card's call without the network's lock (%s)", __func__); } while (0)
#else
#define NL_HELD() do { } while (0)
#endif
/* net_fast.c's, for net_if.c's main loop */
static int nf_ntouch;
static void nf_drain(void);
static void nf_tick(uint64_t now);
static int nf_dq_waiting(void);
struct netp_if;
static int nf_owns(const struct netp_if *n);   /* net-10g: the network's CPU takes this card's frames alone (the main loop leaves it) */
struct module;
static void nf_mod_gone(struct module *m, int handover);

/* every file of net.ko after this one waits through these */
#define task_wait_until nl_wait_until
#define task_sleep_ms   nl_sleep_ms

/* a device file's calls with the lock: NL_OP_<op>(raw, wrapped name), then a table of the wrapped names */
#define NL_OP_READ(fn, w) static ssize_t w(void *c, void *b, size_t n, uint64_t o, int f) { nl_enter(); ssize_t r = fn(c, b, n, o, f); nl_leave(); return r; }
#define NL_OP_WRITE(fn, w) static ssize_t w(void *c, const void *b, size_t n, uint64_t o, int f) { nl_enter(); ssize_t r = fn(c, b, n, o, f); nl_leave(); return r; }
#define NL_OP_IOCTL(fn, w) static int w(void *c, uint32_t q, void *a) { nl_enter(); int r = fn(c, q, a); nl_leave(); return r; }
#define NL_OP_POLL(fn, w) static int w(void *c) { nl_enter(); int r = fn(c); nl_leave(); return r; }
#define NL_OP_CLOSE(fn, w) static void w(void *c) { nl_enter(); fn(c); nl_leave(); }
#define NL_OP_OPENP(fn, w) static void *w(void *c, int f, int *e) { nl_enter(); void *r = fn(c, f, e); nl_leave(); return r; }
/* a /proc text file's (ptext.h) */
#define NL_PT_TEXT(fn, w) static void w(struct ptext *t) { nl_enter(); fn(t); nl_leave(); }
#define NL_PT_CMD(fn, w) static int w(struct ptext *t, char *l) { nl_enter(); int r = fn(t, l); nl_leave(); return r; }
