/* uxcore.c -- the core's side of the Linux program layer,
 * which is the module linux.ko (uxmod.h has the design).
 *
 * Here: the gate every call into the module goes through (it counts who is
 * inside, parks new entries during a swap, recovers a thread from a crash in
 * the module on any CPU), each thread's K loop, the calls the rest of the
 * core makes (ux_fast_syscall, ux_unpark_kick, ux_exec_main, ux_first ...)
 * and the quiesce / resume module.c runs around a reload (modlive.h).
 *
 * THE GATE.  Three ways in:
 *  - K: a thread's K task (CPU 0, or an AP with smp.tasks=1) calls check,
 *    trap or put_ts from ux_thread_loop, or a new process calls exec_main.
 *    It may block inside (a system call).  Recorded by task id (gk[]) with a
 *    guard frame (module.c's mod_gcall) for crashes; parked while a swap is
 *    on, unless the thread is dying or a vfork child (they must get out).
 *  - AP: the fast system calls on an AP's own stack (futex, mmap, clocks).
 *    Recorded per CPU; during a swap it hands the call to CPU 0 instead.
 *  - light: short non-blocking calls from anywhere (unpark_kick, real_ns):
 *    only counted; during a swap they do without the module. */
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "smp.h"
#include "uproc.h"
#include "proc.h"
#include "r3apps.h"
#include "module.h"
#include "modlive.h"
#include "uxmod.h"
#include "kobj.h"
#include "ux_int.h"
#include "vfs.h"
#include "bootmods.h"      /* mod_root_below */
#include "livepatch.h"     /* DV_INUSE_OK */

#ifndef SIGKILL
#define SIGKILL 9
#endif

long mod_gcall(void *g, const void *fn, long a, long b, long c, long d);    /* module.c */

/* the running version */
static const struct uxmod_ops *volatile uxo;
static struct module *uxmod;
static struct uproc **ux_allp;               /* its process list's head (adopted: the same across versions) */
static volatile int ux_pending;              /* a swap or a crash: K and AP entries wait */
static volatile int ux_hold;                 /* quiesced (or crashed): the dying wait too */
static volatile uint32_t ux_gen;             /* +1 at each quiesce */
static int reg_since;                        /* a version registered since the last quiesce */
static struct waitq parkq;
static volatile int dk_any;                  /* a kick for a parked thread waited for the swap */
static uint32_t n_parked, n_restarts, n_swaps, n_crashes;
static int noload_logged;

/* who is inside */
struct uxg {
    uint64_t rbx, rbp, r12, r13, r14, r15, rsp, rip, rflags;   /* mod_gcall's frame (module.c's mod_guard) */
    int tid, cpu, nr, faulted;
    int pid, utid;                           /* for messages (t may be gone: an exec of a native program) */
    struct uthread *t;
};
#define UXG_SLOTS 1024
/* K tasks inside, by task id.  A task that ends inside (exit_group, the exec
 * of a native program, both end in the core's p_exit) leaves its record
 * behind; gk_prune drops those (task ids are never reused). */
static struct uxg *volatile gk[UXG_SLOTS];
static volatile int gk_tid[UXG_SLOTS];
static kspinlock gk_lock = KSPINLOCK_INIT;
static volatile int k_inside;
static struct uxg *volatile gap[SMP_MAX_CPUS];   /* the AP fast path, by CPU */
static volatile int light_inside;

static void gk_prune(void);

static int gk_put(struct uxg *g)
{
    int h = (int)((unsigned)g->tid % UXG_SLOTS), at = -1, again = 0;
retry:
    kspin_lock(&gk_lock);
    for (int i = 0; i < UXG_SLOTS; i++) {
        int k = (h + i) % UXG_SLOTS;
        if (gk[k] && gk_tid[k] == g->tid) {                   /* a stale one (cannot happen): replace it */
            gk[k] = g;
            __atomic_sub_fetch(&k_inside, 1, __ATOMIC_SEQ_CST);
            at = k;
            break;
        }
        if (!gk[k] && at < 0) at = k;
    }
    if (at >= 0) {
        gk_tid[at] = g->tid;
        gk[at] = g;
    }
    kspin_unlock(&gk_lock);
    /* full.  Every program that ended has left a record, and only a swap dropped them: after 1024 programs nobody had one any more, and what
     * then ended inside (or went from exec_main into the K loop) was counted for ever: "busy: 446 inside the Linux layer:" and no names */
    if (at < 0 && !again++) { gk_prune(); goto retry; }
    return at;
}

static struct uxg *gk_find(int tid, int *slot)
{
    for (int i = 0; i < UXG_SLOTS; i++) {
        struct uxg *g = gk[i];
        if (g && gk_tid[i] == tid) {
            if (slot) *slot = i;
            return g;
        }
    }
    return 0;
}

/* drop the records of tasks that ended inside */
static void gk_prune(void)
{
    for (int i = 0; i < UXG_SLOTS; i++) {
        if (!gk[i] || task_alive(gk_tid[i])) continue;
        kspin_lock(&gk_lock);
        int drop = gk[i] && !task_alive(gk_tid[i]);
        if (drop) gk[i] = 0;
        kspin_unlock(&gk_lock);
        if (drop) __atomic_sub_fetch(&k_inside, 1, __ATOMIC_SEQ_CST);
    }
}

/* the calling K task leaves the module without returning through its gate
 * (task_exit inside the module, or a new process's exec_main entering the K
 * loop): its frames below are never returned to */
static void gk_abandon(void)
{
    int tid = task_self(), slot;
    if (!tid || !gk_find(tid, &slot)) return;
    kspin_lock(&gk_lock);
    gk[slot] = 0;
    kspin_unlock(&gk_lock);
    __atomic_sub_fetch(&k_inside, 1, __ATOMIC_SEQ_CST);
}

/* system calls a swap may interrupt and run again (as SA_RESTART would):
 * the ones that wait */
static int swap_restartable(int nr)
{
    static const short nrs[] = { 0, 1, 2, 7, 16, 17, 18, 19, 20, 23, 34, 35, 43, 44, 45, 46, 47, 61, 128, 130, 202,
                                 230, 232, 247, 257, 270, 271, 281, 288, 295, 296, 299, 307, 441 };
    for (unsigned i = 0; i < sizeof nrs / sizeof nrs[0]; i++)
        if (nrs[i] == nr) return 1;
    return 0;
}

static int sig_pending(struct uthread *t)
{
    return ((t->sigpend | (uint64_t)(*proc_sigpend_ptr(t->p) >> 1)) & ~t->sigmask) != 0;
}

/* ------------------------------------------------- what stays in the core */
struct uthread *ux_cur(void)
{
    int tid = task_self();
    if (!tid) return 0;
    struct proc *p = proc_cur();
    struct uproc *up = p ? proc_ux(p) : 0;
    if (!up) return 0;
    for (struct uthread *t = up->threads; t; t = t->next)
        if (t->ktid == tid) return t;
    return 0;
}

/* proc_block and the waits: the current thread must unwind.  During a swap,
 * also a thread waiting in a restartable system call (it runs again after). */
int ux_should_stop(void)
{
    struct uthread *t = ux_cur();
    if (!t) return 0;
    if (t->up->exiting || t->dead) return 1;
    if (ux_pending) {
        struct uxg *g = gk_find(task_self(), 0);
        int nr = g ? g->nr : (int)t->regs.rax;      /* no record (more than UXG_SLOTS inside): only system calls ask here, and rax is theirs until they end */
        if (nr >= 0 && swap_restartable(nr)) return 1;
    }
    return 0;
}

uint32_t ux_blocked_sigs(void)
{
    struct uthread *t = ux_cur();
    if (!t) return 0;
    return (uint32_t)(t->sigmask << 1) & ~((1u << SIGKILL) | (1u << 19));   /* SIGKILL, SIGSTOP */
}

uint32_t ux_rss_kb(struct proc *p)
{
    struct uproc *up = proc_ux(p);
    return up && up->mm ? (uint32_t)(up->mm->rss * 4) : 0;
}

/* a signal for the process: get its threads out of user mode and waits */
void ux_signal_notify(struct proc *p, int sig, int from)
{
    struct uproc *up = proc_ux(p);
    if (!up) return;
    if (sig > 0 && sig < 32) up->si_from[sig] = from;
    for (struct uthread *t = up->threads; t; t = t->next) {
        if (t->blocked_on && t->blocked_on != &t->kwq) waitq_wake_all(t->blocked_on);
        if (t->where != T_CPU0) sched_kick(t);
    }
}

int ux_is_elf(const char *head, int n)
{
    return n >= 4 && head[0] == 0x7f && head[1] == 'E' && head[2] == 'L' && head[3] == 'F';
}

struct uproc *ux_first(void) { return ux_allp ? *ux_allp : 0; }

/* ------------------------------------------------------------------ K gate */
enum { OP_CHECK, OP_TRAP, OP_PUT_TS, OP_EXEC };

static const void *op_fn(const struct uxmod_ops *o, int op)
{
    switch (op) {
    case OP_CHECK: return (const void *)(uintptr_t)o->check;
    case OP_TRAP: return (const void *)(uintptr_t)o->trap;
    case OP_PUT_TS: return (const void *)(uintptr_t)o->put_ts;
    case OP_EXEC: return (const void *)(uintptr_t)o->exec_main;
    }
    return 0;
}

static void park(void)
{
    __atomic_add_fetch(&n_parked, 1, __ATOMIC_RELAXED);
    waitq_wait_ms(&parkq, 50);
}

/* call op in the module from a K task; *faulted: it crashed and was unwound */
static long kgate(struct uthread *t, int op, int nr, long a, long b, long c, long d, int *faulted)
{
    struct uxg g;
    *faulted = 0;
    for (;;) {
        /* while the quiesce waits, the dying and vfork children still get through
         * (a vfork parent inside waits for its child); once quiesced, nobody */
        int pass = !ux_hold && t && (t->dead || t->up->exiting || t->up->vfork_parent);
        if (uxo && (!ux_pending || pass)) {
            __atomic_add_fetch(&k_inside, 1, __ATOMIC_SEQ_CST);
            if (uxo && (!ux_pending || pass)) break;
            __atomic_sub_fetch(&k_inside, 1, __ATOMIC_SEQ_CST);
        }
        if (!uxo && !ux_pending && op == OP_EXEC) return -ENOSYS;      /* no Linux layer at all */
        park();
    }
    const struct uxmod_ops *o = uxo;
    const void *fn = op_fn(o, op);
    memset(&g, 0, sizeof g);
    g.tid = task_self();
    g.cpu = -1;
    g.nr = nr;
    g.t = t;
    g.utid = t ? t->tid : 0;
    g.pid = t && t->p ? proc_pid(t->p) : 0;
    int slot = gk_put(&g);
    long r = fn ? mod_gcall(&g, fn, a, b, c, d) : -ENOSYS;
    if (slot >= 0) {
        kspin_lock(&gk_lock);
        if (gk[slot] == &g) gk[slot] = 0;
        kspin_unlock(&gk_lock);
    }
    __atomic_sub_fetch(&k_inside, 1, __ATOMIC_SEQ_CST);
    *faulted = g.faulted;
    return r;
}

/* programs wait in here for hours; a call that is in finishes in the old code, with the same records and the same count */
DV_INUSE_OK(kgate, "gk_put cleans a full table");

/* ------------------------------------------------------------------ K loop */
void ux_thread_task(void *arg)
{
    struct uthread *t = arg;
    t->ktid = task_self();
    ux_thread_loop(t);
}

int ux_fork_main(struct proc *p)
{
    struct uproc *up = proc_ux(p);
    struct uthread *t = up->main;
    t->ktid = task_self();
    ux_thread_loop(t);
    return 0;
}

/* a system call or fault CPU 0 finishes, through the gate; a swap that
 * interrupted a waiting system call, or a crash, makes it run again */
static void k_trap(struct uthread *t, int v)
{
    int faulted, nr = v == UV_SYSCALL ? (int)t->regs.rax : -1;
    struct uregs saved = t->regs;
    uint32_t gen = ux_gen;
    kgate(t, OP_TRAP, nr, (long)(uintptr_t)t, v, 0, 0, &faulted);
    if (faulted) {
        if (v == UV_SYSCALL) {                          /* run it again on the version that comes back */
            t->regs = saved;
            t->regs.rax = (uint64_t)(int64_t)-EINTR;
            t->restart_nr = nr;
            __atomic_add_fetch(&n_restarts, 1, __ATOMIC_RELAXED);
        }
        return;                                         /* a fault: the instruction runs again */
    }
    if (v == UV_SYSCALL && gen != ux_gen && (int64_t)t->regs.rax == -EINTR && swap_restartable(nr) && !t->dead &&
        !t->up->exiting && !sig_pending(t)) {
        t->restart_nr = nr;                             /* ux_check rewinds it, as for SA_RESTART */
        __atomic_add_fetch(&n_restarts, 1, __ATOMIC_RELAXED);
    }
}

/* with APs taking programs, CPU 0 only finishes what a thread
 * brought back (a system call, a fault) and checks its signals; the program's
 * own code then goes straight back to an AP.  A thread an AP handed back with
 * nothing to finish (a signal to deliver, a kick) runs here once, so it
 * cannot bounce.  (Moved from linux.c: the loop is the core's, the calls
 * into the Linux layer go through the gate.) */
/* one round of ux_thread_loop, up to the end of one system call.  A function of its own, so that a change of
 * it goes in live (DV_INUSE_OK: programs wait in here for hours); the loop itself is the old one for a thread's life */
static __attribute__((noinline)) int thread_round(struct uthread *t, int bounced)
{
    struct percpu *pc = &percpu[0];
    int faulted;
    if (t->where != T_CPU0) {
        t->blocked_on = &t->kwq;
        while (t->where != T_CPU0) waitq_wait(&t->kwq);
        t->blocked_on = 0;
        t->slice_us = clock_us();
        bounced = 1;
    }
    int v = t->pending;
    t->pending = -1;
    if (t->pk_rem_uaddr) {                      /* a parked sleep a signal ended: the time left */
        kgate(t, OP_PUT_TS, -1, (long)(uintptr_t)t, (long)t->pk_rem_uaddr, (long)t->pk_rem_ns, 0, &faulted);
        t->pk_rem_uaddr = 0;
    }
    if (v < 0) {
        kgate(t, OP_CHECK, -1, (long)(uintptr_t)t, 0, 0, 0, &faulted);
        if (faulted) return bounced;
        if (!bounced && sched_ap_count() > 0) {
            fpu_save_here(t);
            sched_enqueue(t);
            return bounced;
        }
        task_go_cpu0();                         /* run_user below is CPU 0's (pc) */
        v = run_user(pc, t);
        /* save its FPU state on CPU 0 right away (see the
         * history in linux.c's notes): no K task ever holds its thread's
         * state in a CPU's registers */
        fpu_save_here(t);
    }
    k_trap(t, v);
    return 0;
}

void ux_thread_loop(struct uthread *t)
{
    gk_abandon();                               /* exec_main's gate: we never return to it */
    int bounced = 0;
    t->slice_us = clock_us();
    for (;;) bounced = thread_round(t, bounced);
}

int ux_exec_main(struct proc *p, const char *path, char **argv, char **envp)
{
    int faulted;
    long r = kgate(0, OP_EXEC, -1, (long)(uintptr_t)p, (long)(uintptr_t)path, (long)(uintptr_t)argv,
                   (long)(uintptr_t)envp, &faulted);
    if (r == -ENOSYS && !uxo) {
        if (!noload_logged++)
            klog(KLOG_ERR, "linux: cannot run %s: the Linux program layer (linux.ko) is not loaded", path);
        p_dprintf(2, "%s: the Linux program layer is not loaded\n", argv && argv[0] ? argv[0] : path);
        return 126;
    }
    if (faulted) {
        p_dprintf(2, "%s: the Linux program layer crashed while starting it\n", argv && argv[0] ? argv[0] : path);
        return 126;
    }
    return (int)r;
}

void uxc_task_exit(int code)
{
    gk_abandon();
    task_exit(code);
    for (;;) { }
}

/* ------------------------------------------------------------------ AP gate */
int ux_fast_syscall(struct percpu *pc, struct uthread *t)
{
    int cpu = smp_cpu_index();
    if (cpu < 0 || cpu >= SMP_MAX_CPUS || !uxo || ux_pending) return 0;    /* CPU 0's K loop takes it */
    struct uxg g;
    memset(&g, 0, sizeof g);
    g.cpu = cpu;
    g.nr = (int)t->regs.rax;
    g.t = t;
    g.utid = t->tid;
    __atomic_store_n(&gap[cpu], &g, __ATOMIC_SEQ_CST);
    const struct uxmod_ops *o = uxo;
    if (ux_pending || !o) {
        __atomic_store_n(&gap[cpu], (struct uxg *)0, __ATOMIC_SEQ_CST);
        return 0;
    }
    long r = mod_gcall(&g, (const void *)(uintptr_t)o->fast_syscall, (long)(uintptr_t)pc, (long)(uintptr_t)t, 0, 0);
    __atomic_store_n(&gap[cpu], (struct uxg *)0, __ATOMIC_SEQ_CST);
    if (g.faulted) return 0;                    /* CPU 0 runs it again once the module is back */
    return (int)r;
}

/* ---------------------------------------------------------------- light */
static int light_enter(void)
{
    if (!uxo || ux_pending) return 0;
    __atomic_add_fetch(&light_inside, 1, __ATOMIC_SEQ_CST);
    if (uxo && !ux_pending) return 1;
    __atomic_sub_fetch(&light_inside, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static void light_leave(void) { __atomic_sub_fetch(&light_inside, 1, __ATOMIC_SEQ_CST); }

int ux_unpark_kick(struct uthread *t)
{
    if (!light_enter()) {
        if (!__atomic_load_n(&t->parked, __ATOMIC_ACQUIRE)) return 0;
        dk_any = 1;                             /* after the swap: kicked threads still parked are unparked */
        return 1;
    }
    int r = uxo->unpark_kick(t);
    light_leave();
    return r;
}


/* ------------------------------------------------------------- crashes */
int uxc_fault(struct dbg_regs *r)
{
    if ((r->cs & 3) || r->vec == 2 || r->vec == 8 || r->vec == 18) return 0;
    int tid = task_self(), cpu = smp_cpu_index();
    struct uxg *g = 0;
    if (tid) g = gk_find(tid, 0);
    else if (cpu >= 0 && cpu < SMP_MAX_CPUS) g = gap[cpu];
    uint64_t ga = (uint64_t)(uintptr_t)g;
    if (!g || ga <= r->rsp || ga - r->rsp > (2ull << 20)) return 0;
    if (mod_root_below(r, ga)) return 0;        /* the root's drivers: a panic (bootmods.h) */
    char at[96], why[160];
    mod_addr_format(r->rip, at, sizeof at);
    if (r->vec == 14)
        ksnprintf(why, sizeof why, "%s at %s, address 0x%llx", debug_vector_name((int)r->vec), at,
                  (unsigned long long)r->cr2);
    else
        ksnprintf(why, sizeof why, "%s at %s", debug_vector_name((int)r->vec), at);
    klog(KLOG_ERR, "linux: the Linux layer crashed in pid %d tid %d (system call %d, CPU %d): %s", g->pid, g->utid,
         g->nr, cpu, why);
    uint64_t bp = r->rbp;
    for (int k = 0; k < 6 && bp > r->rsp && bp + 16 <= g->rsp && !(bp & 7); k++) {
        mod_addr_format(*(uint64_t *)(uintptr_t)(bp + 8), at, sizeof at);
        klog(KLOG_ERR, "linux:   called from %s", at);
        bp = *(uint64_t *)(uintptr_t)bp;
    }
    ux_pending = 1;                             /* everyone waits for the version that comes back */
    ux_hold = 1;
    n_crashes++;
    mod_live_crashed(uxmod, why);
    g->faulted = 1;
    r->rip = g->rip;
    r->rsp = g->rsp;
    r->rbx = g->rbx;
    r->rbp = g->rbp;
    r->r12 = g->r12;
    r->r13 = g->r13;
    r->r14 = g->r14;
    r->r15 = g->r15;
    r->rflags = g->rflags;
    r->rax = (uint64_t)(int64_t)-EFAULT;
    return 1;
}

/* ----------------------------------------------- quiesce / resume (modlive.h) */
static void kick_blocked(void)
{
    for (struct uproc *up = ux_first(); up; up = up->next_all)
        for (struct uthread *t = up->threads; t; t = t->next)
            if (t->blocked_on && t->blocked_on != &t->kwq) waitq_wake_all(t->blocked_on);
}

/* may the task tid be in the module without a record?  Not when it ended, or waits at the gate */
static int may_be_in(int tid)
{
    return tid && task_alive(tid) && !gk_find(tid, 0) && !task_waits_on(tid, &parkq);
}
/* k_inside counts too many when tasks without a record ended inside.  Who can be in at all is known: the threads that do not wait for their
 * turn in thread_round, and the programs that are just starting or ending.  The count is never more than those and the records together, so it comes
 * down to that; it is never made too low.  (The big kernel lock is held, and nobody waits between counting and recording.) */
static void k_settle(void)
{
    int over = __atomic_load_n(&k_inside, __ATOMIC_SEQ_CST);
    for (int i = 0; i < UXG_SLOTS; i++) if (gk[i]) over--;
    if (over <= 0) return;
    for (struct uproc *up = ux_first(); up; up = up->next_all)
        for (struct uthread *t = up->threads; t; t = t->next)
            if (t->blocked_on != &t->kwq && may_be_in(t->ktid)) over--;
    over -= proc_count_plain(may_be_in);
    if (over <= 0) return;
    __atomic_sub_fetch(&k_inside, over, __ATOMIC_SEQ_CST);
    klog(KLOG_INFO, "linux: %d calls were still counted that nobody is in any more", over);
}

static int inside_now(int self)
{
    gk_prune();
    k_settle();
    int n = __atomic_load_n(&k_inside, __ATOMIC_SEQ_CST) - self + __atomic_load_n(&light_inside, __ATOMIC_SEQ_CST);
    for (int c = 0; c < SMP_MAX_CPUS; c++)
        if (__atomic_load_n(&gap[c], __ATOMIC_SEQ_CST)) n++;
    return n;
}

static int uxc_quiesce(char *msg, int cap, int crash)
{
    int self = gk_find(task_self(), 0) ? 1 : 0;   /* a swap started from inside a system call */
    ux_pending = 1;
    __atomic_add_fetch(&ux_gen, 1, __ATOMIC_SEQ_CST);
    reg_since = 0;
    uint64_t t0 = clock_ms(), kicked = 0;
    int rounds = 0;
    for (;;) {
        if (inside_now(self) <= 0) {
            ux_hold = 1;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (inside_now(self) <= 0) break;
            ux_hold = 0;
        }
        if (clock_ms() - kicked >= 100) {
            kick_blocked();
            kicked = clock_ms();
            rounds++;
        }
        if (clock_ms() - t0 >= 3000) {
            int o = ksnprintf(msg, (size_t)cap, "busy: %d inside the Linux layer:", inside_now(self));
            for (int i = 0, n = 0; i < UXG_SLOTS && n < 3 && o < cap; i++) {
                struct uxg *g = gk[i];
                if (g && gk_tid[i] != task_self())
                    o += ksnprintf(msg + o, (size_t)(cap - o), " pid %d tid %d system call %d;", g->pid, g->utid, g->nr), n++;
            }
            if (crash) {
                klog(KLOG_WARN, "linux: after the crash: %s; going on (their code stays in memory)", msg);
                ux_hold = 1;
                break;
            }
            ux_hold = 0;
            ux_pending = 0;
            waitq_wake_all(&parkq);
            return -EBUSY;
        }
        task_sleep_ms(1);
    }
    klog(KLOG_INFO, "linux: quiesced in %llu ms (%d wake-up rounds)", (unsigned long long)(clock_ms() - t0), rounds);
    return 0;
}

static void replay_kicks(void)
{
    if (!dk_any) return;
    dk_any = 0;
    for (struct uproc *up = ux_first(); up; up = up->next_all)
        for (struct uthread *t = up->threads; t; t = t->next)
            if (t->kick && t->parked && uxo) uxo->unpark_kick(t);
}

static void uxc_resume(void)
{
    if (!reg_since) {
        klog(KLOG_ERR, "linux: no Linux layer came back: Linux programs wait (modload linux)");
        return;
    }
    ux_hold = 0;
    ux_pending = 0;
    waitq_wake_all(&parkq);
}

static int uxc_busy(char *msg, int cap)
{
    int n = 0;
    for (struct uproc *up = ux_first(); up; up = up->next_all)
        if (!up->exiting) n++;
    if (n) ksnprintf(msg, (size_t)cap, "in use by %d Linux program%s", n, n == 1 ? "" : "s");
    return n;
}

static const struct mod_live_ops live_ops = { uxc_quiesce, uxc_resume, uxc_busy };

/* ------------------------------------------------------- the module's calls */
int uxc_register(struct module *self, const struct uxmod_ops *o)
{
    if (!o || o->version != UXMOD_OPS_VERSION || o->size < sizeof *o || !o->check || !o->trap || !o->fast_syscall ||
        !o->unpark_kick || !o->exec_main || !o->put_ts || !o->real_ns || !o->all || !o->file_gone || !o->kick_obj) {
        klog(KLOG_ERR, "linux: the module's interface (version %u) does not fit this core (%u)", o ? o->version : 0,
             UXMOD_OPS_VERSION);
        return -EINVAL;
    }
    uxmod = self;
    ux_allp = o->all;                           /* adopted data: the same address from version to version */
    __atomic_store_n(&uxo, o, __ATOMIC_SEQ_CST);
    reg_since = 1;
    n_swaps++;
    const char *why[] = { "fresh", "its data adopted", "its data adopted after a crash" };
    int rsn = mod_live_reason(self);
    klog(KLOG_INFO, "linux: the Linux program layer %s is in (%s)", o->version_str ? o->version_str : "?",
         why[rsn >= 0 && rsn <= 2 ? rsn : 0]);
    ux_hold = 0;
    ux_pending = 0;
    waitq_wake_all(&parkq);
    replay_kicks();
    return 0;
}

/* proc.c: the kernel objects are the module's.  These go
 * past the gate: during a swap uxo is still the old instance, whose code
 * stays in memory and whose data the new one adopts, so the call is safe. */
void uxc_file_gone(struct pfile *f)
{
    const struct uxmod_ops *o = uxo;
    if (o) o->file_gone(f);
}

void uxc_kick_obj(const void *obj)
{
    const struct uxmod_ops *o = uxo;
    if (o) o->kick_obj(obj);
}

/* the module's exit with no handover (modunload: no Linux program runs) */
void uxc_unregister(struct module *self)
{
    if (self != uxmod) return;
    __atomic_store_n(&uxo, (const struct uxmod_ops *)0, __ATOMIC_SEQ_CST);
    uxmod = 0;
    klog(KLOG_INFO, "linux: the Linux program layer is out");
}

static ssize_t uxstat_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    (void)ctx;
    (void)f;
    char b[400];
    int l = ksnprintf(b, sizeof b,
                      "layer %s\nstate %s\nswaps %u\nparked_waits %u\nrestarted_calls %u\ncrashes %u\ninside %d\n",
                      uxo && uxo->version_str ? uxo->version_str : "-", !uxo ? "not loaded" : ux_pending ? "swapping" : "live",
                      n_swaps, n_parked, n_restarts, n_crashes, inside_now(0));
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - off) n = (size_t)l - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops uxstat_ops = { .read = uxstat_read };

/* the core's ux_init (kern.c): the Linux layer
 * from /lib/modules, before the first program */
void ux_init(void)
{
    mod_live_register("linux", &live_ops);
    vfs_synth_node("/proc/dvlinux", S_IFREG | 0444, 0, &uxstat_ops, 0);
    const char *bl = kcmdline_get("modules.blacklist");
    if (bl && strstr(bl, "linux")) {
        klog(KLOG_WARN, "linux: the Linux program layer is blacklisted (modules.blacklist): Linux programs cannot run");
        return;
    }
    char msg[160];
    uint64_t t0 = clock_ms();
    if (mod_load("linux", 0, msg, sizeof msg))
        klog(KLOG_ERR, "linux: the Linux program layer did not load: %s; Linux programs cannot run "
             "(the kernel shell takes over)", msg);
    else
        klog(KLOG_INFO, "linux: loaded in %llu ms", (unsigned long long)(clock_ms() - t0));
}
