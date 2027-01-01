/* task.c -- cooperative kernel tasks on CPU 0, wait queues, the kloop
 * poller registry, one-shot timers and task_offload (task.h).
 *
 * Provider.
 *
 * Model: the main loop (desktop_run, kern_main's context) is task 0.  Every
 * other task has its own kmalloc'd stack.  kloop_step(), on task 0, runs the
 * pollers, the due timers, then switches to each ready task once; a task
 * runs until it yields or blocks, which switches straight back to task 0.
 * So a task switch only ever goes main -> task -> main, and it saves only
 * what the System V ABI says a callee keeps (rbx, rbp, r12-r15, rsp) plus
 * RFLAGS.  Interrupts stay off in tasks; only kloop_idle on task 0 opens
 * them for an instant.
 *
 * Each stack carries a canary at its low end, checked whenever its task is
 * switched to or away from: a smashed canary panics "stack overflow in task
 * <name>".  Stacks are filled with a pattern at spawn so task_list can tell
 * the peak use. */
#include "task.h"
#include "ux_int.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "debug_int.h"
#include "livepatch.h"     /* livepatch_step, task_stack_ranges */
#include "smp.h"
#include "modlive.h"       /* mod_addr_format */
#include "kdbhook.h"       /* kgdb: task_dbg */


/* always on some task's stack, so a live patch cannot replace them */
DV_NOPATCH(kloop_step);
DV_NOPATCH(kloop_idle);
DV_NOPATCH(switch_to);
DV_NOPATCH(back_to_main);
DV_NOPATCH(block);
DV_NOPATCH(task_yield);
DV_NOPATCH(task_sleep_ms);
DV_NOPATCH(task_entry_c);
DV_NOPATCH(task_ap_run);
DV_NOPATCH(task_run_here);
DV_NOPATCH(task_go_cpu0);

#define CANARY      0x5AFE57AC4B0BA5EDull
#define STACK_FILL  0xA5
#define MAX_POLLERS 64
#define MAX_TIMERS  128
#define MAX_ZOMBIES 32

struct task {
    int tid;
    char name[TASK_NAME_MAX];
    volatile char state;            /* 'R' ready, 'S' blocked, 'Z' ended */
    uint64_t rsp;
    uint8_t *stack;
    uint32_t stack_bytes;
    task_fn fn;
    void *arg;
    int exit_code;
    volatile int stop_req;
    void *user;
    uint32_t born;                  /* kloop pass it was spawned in */
    /* blocking */
    struct waitq *wq;
    struct task *wq_next;
    uint64_t wake_at_us;            /* 0 = no deadline */
    int (*cond)(void *);
    void *cond_arg;
    int interruptible;
    int wake_reason;                /* 1 woken, 2 timed out, 3 stop requested */
    /* bookkeeping */
    uint64_t cpu_us, run_start_us;
    uint64_t cpu_mark;              /* cpu_us at the last kloop_top_text */
    int movable;                    /* may run on an AP (smp.tasks=1) */
    volatile int run_on;            /* CPU + 1 running it now, 0 = none */
    int pin_once;                   /* task_go_cpu0: its next run is on CPU 0 */
    uint64_t offered_us;            /* left for an AP since then (0 = not) */
    int io_depth;                   /* brackets held in the disk layer (task_io_enter) */
    int io_wait;                    /* asleep in task_io_wait (an AP may wake it) */
    int driven;                     /* run by the main loop's task_io_drive */
    struct waitq joiners;
    int join_refs;                  /* joiners blocked on it right now */
    struct task *next;
};

static struct task t0 = { .tid = 0, .name = "main", .state = 'R' };
static struct task *tasks;          /* every task but task 0, oldest first */
/* the SMP kernel, step 1; docs/smp-kernel.md.  The big
 * kernel lock (BKL) is what CPU 0 alone used to be: whoever runs the main
 * loop, a poller, a timer or a task holds it, so kernel code still needs no
 * other lock, and tasks still switch only where they block or yield.  CPU 0
 * holds it except while it halts (kloop_idle) or lets a waiting AP in
 * (bkl_yield, once a pass).  With smp.tasks=1 an AP may take it to run a
 * movable task: one CPU 0 offered (left for an idle AP, task_ap_run) or a
 * program thread's K task right where the thread trapped (task_run_here),
 * instead of the IPI to CPU 0 and the wait for its next pass.  Each CPU has
 * its own current task and main context; smp_cpu_index works on any stack
 * (TSC_AUX).  Pinned to CPU 0: the main loop, pollers, timers, and every
 * task not marked movable (task_set_movable) or that asked for CPU 0
 * (task_go_cpu0, before its program runs in ring 3 on CPU 0). */
extern int smp_tscaux_ok;
extern volatile int smp_task_mig;
extern volatile int smp_ap_in_task[];
void smp_ap_poll_job(int idx);
int sched_idle_ap(void);                     /* uentry.c: an AP halted with nothing to do, -1 */
int sched_ap_wanted(int cpu);                /* uentry.c: a program thread was queued for this idle AP (p1-cpu0) */
void smp_ipi(int cpu, int vec);
static struct task *curv[SMP_MAX_CPUS] = { &t0 };
static struct task apmain[SMP_MAX_CPUS];     /* an AP's own context (ap_main's stack): tid 0 */
static uint64_t main_rsp[SMP_MAX_CPUS];      /* [0] unused: CPU 0's is t0.rsp */
static inline int tcpu(void) { return smp_task_mig ? smp_cpu_index() : 0; }
#define cur (curv[tcpu()])
static volatile int bkl_owner = 0;           /* CPU index holding it, -1 none (CPU 0 from boot) */
static volatile int bkl_want;                /* APs waiting for it */
static volatile int bkl_cpu0_wants;          /* CPU 0 waits for it: APs hand it back soon */
static volatile int offered_n;               /* tasks left for APs right now (a hint) */
static volatile int offer_lost;              /* the AP woken for one found the lock busy and halted again */
/* what the lock costs (/proc/cpustat): CPU 0's and the APs' waits, the
 * APs' give-ups (the thread went to CPU 0 instead), runs on APs */
static uint64_t bkl_wait0_us, bkl_waitap_us, bkl_giveups, bkl_ap_runs, bkl_ipi0;
static uint64_t bkl_handoffs, bkl_idle_offers;   /* p1-cpu0: CPU 0's yields that let an AP in; tasks left to APs so CPU 0 could halt */
/* the main loop waits on the disk (task_io_drive) with the
 * lock let go: an AP may run the K task of a program thread that trapped
 * there (task_run_here) but no other kernel task (ap_run_ready), since the
 * main loop is in the middle of something */
static volatile int bkl_main_drive;
volatile int task_disk_locks;
static void bkl_lock_cpu0(void)
{
    int exp = -1;
    if (__atomic_compare_exchange_n(&bkl_owner, &exp, 0, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    bkl_cpu0_wants = 1;
    uint64_t t0_ = clock_us();
    for (;;) {
        exp = -1;
        if (__atomic_compare_exchange_n(&bkl_owner, &exp, 0, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        __asm__ volatile ("pause");
    }
    bkl_wait0_us += clock_us() - t0_;
    bkl_cpu0_wants = 0;
}
static void bkl_unlock(void) { __atomic_store_n(&bkl_owner, -1, __ATOMIC_RELEASE); }
int sched_tocpu0_pending(void);              /* uentry.c */
void sched_drain_tocpu0(void);
/* an AP lets go: a thread handed to the kernel meanwhile (sched_to_cpu0 saw
 * an AP holding the lock and sent no IPI) must not wait for CPU 0's tick */
static void bkl_unlock_ap(void)
{
    bkl_unlock();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (sched_tocpu0_pending()) smp_ipi(0, 0x40);
}
/* p1-cpu0: how long an AP waits for the lock before it gives its work to CPU 0.  Before, task_run_here
 * (a program thread's system call, spin 0) gave up at once and task_ap_run (a task CPU 0 offered, spin 50) after 50 us,
 * while CPU 0 kept the lock through its whole pass and the desktop's: bash's one-byte reads cost 186 us each on the
 * test PC.  Now an AP waits for CPU 0's next yield point (bkl_yield: between pollers and tasks, after the pass), which
 * lets the waiting APs in first. */
#define HANDOFF_RUN_US   40
#define HANDOFF_OFFER_US 250
/* an AP: 1 with the lock; 0 if it gave up (its time passed, or the work is no longer there for it) */
DV_INUSE_OK(bkl_lock_ap, "p1-cpu0: how long an AP waits for the lock; an old wait and a new one side by side are harmless");
static int bkl_lock_ap(int cpu, uint64_t spin_us)
{
    int exp = -1;
    if (__atomic_compare_exchange_n(&bkl_owner, &exp, cpu, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    int run_here = spin_us == 0;                 /* task_run_here's 0, task_ap_run's 50 */
    spin_us = run_here ? HANDOFF_RUN_US : HANDOFF_OFFER_US;
    __atomic_add_fetch(&bkl_want, 1, __ATOMIC_SEQ_CST);
    uint64_t t0 = clock_us();
    int got = 0;
    for (;;) {
        int o = __atomic_load_n(&bkl_owner, __ATOMIC_RELAXED);
        exp = -1;
        if (o == -1 && !bkl_cpu0_wants &&
            __atomic_compare_exchange_n(&bkl_owner, &exp, cpu, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { got = 1; break; }
        smp_ap_poll_job(cpu);                    /* the holder may wait for our share of a smp_run */
        if (clock_us() - t0 > spin_us) break;
        if (run_here ? o > 0 : offered_n <= 0 || sched_ap_wanted(cpu)) break;   /* another AP runs it (it drains CPU 0's
                                                                                  * queue); the offer is gone, or a thread waits */
        __asm__ volatile ("pause");
    }
    __atomic_sub_fetch(&bkl_want, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&bkl_waitap_us, clock_us() - t0, __ATOMIC_RELAXED);
    if (!got) __atomic_add_fetch(&bkl_giveups, 1, __ATOMIC_RELAXED);
    return got;
}
int task_bkl_text(char *b, size_t cap)
{
    if (!smp_task_mig) return 0;
    int l = ksnprintf(b, cap, "kernel lock: CPU 0 waited %llu ms, APs waited %llu ms, %llu give-ups, %llu runs on APs, "
                      "%llu wake-ups of CPU 0, %llu hand-overs by CPU 0, %llu tasks left to APs at a halt\n",
                      (unsigned long long)(bkl_wait0_us / 1000),
                      (unsigned long long)(bkl_waitap_us / 1000), (unsigned long long)bkl_giveups,
                      (unsigned long long)bkl_ap_runs, (unsigned long long)bkl_ipi0, (unsigned long long)bkl_handoffs,
                      (unsigned long long)bkl_idle_offers);
    bkl_wait0_us = bkl_waitap_us = bkl_giveups = bkl_ap_runs = bkl_ipi0 = bkl_handoffs = bkl_idle_offers = 0;
    return l;
}
/* CPU 0, between pieces of work: the waiting APs go first.  p1-cpu0: for up to BKL_SHARE_US together, one after the
 * other, each for what it came for (a thread's call, the tasks offered to it, and what those woke), before CPU 0 wants
 * the lock back (then the AP that has it leaves after the task it runs).  Before, CPU 0 asked for it back as soon as an
 * AP had it, so an AP ran one task of those offered to it and left the rest to CPU 0 (offer_lost). */
#define BKL_SHARE_US 80
static void bkl_yield(void)
{
    if (!bkl_want || bkl_owner != 0) return;
    bkl_handoffs++;
    bkl_unlock();
    uint64_t t0 = clock_us();
    while (clock_us() - t0 < BKL_SHARE_US) {
        if (__atomic_load_n(&bkl_owner, __ATOMIC_RELAXED) == -1 && !__atomic_load_n(&bkl_want, __ATOMIC_RELAXED)) break;
        __asm__ volatile ("pause");
    }
    bkl_lock_cpu0();
}
int task_bkl_owner(void) { return bkl_owner; }
static int next_tid = 1;
static int ready;
static uint32_t pass;               /* kloop_step passes */
uint32_t task_passes(void);
uint32_t task_passes(void) { return __atomic_load_n(&pass, __ATOMIC_RELAXED); }        /* debug.c: does the main loop still come round? */
static int nzombies;

static struct { const char *name; kloop_fn fn; void *arg; uint64_t us; } pollers[MAX_POLLERS];   /* us */
static int npollers;
static int pollers_busy;

/* the longest run of one task without yielding (it stalls the desktop) */
static uint64_t long_us;
static char long_name[TASK_NAME_MAX];

/* what kept the main loop from halting: p poller, t timer, r ready task,
 * c task waiting on a condition (re-checked every pass), w task due */
#define BUSY_N 12
static struct { char kind; char name[TASK_NAME_MAX]; uint32_t n; } busy_tab[BUSY_N];
static void busy_note(char kind, const char *name)
{
    int fr = -1;
    for (int i = 0; i < BUSY_N; i++) {
        if (busy_tab[i].n && busy_tab[i].kind == kind && !strcmp(busy_tab[i].name, name)) { busy_tab[i].n++; return; }
        if (!busy_tab[i].n && fr < 0) fr = i;
    }
    if (fr < 0) return;
    busy_tab[fr].kind = kind;
    strlcpy(busy_tab[fr].name, name, TASK_NAME_MAX);
    busy_tab[fr].n = 1;
}

static struct { int id; uint64_t due_us; void (*fn)(void *); void *arg; } timers[MAX_TIMERS];
static int timer_ids = 1;

void task_ctx_switch(uint64_t *save, uint64_t to);
void task_ctx_start(void);

/* save callee-saved registers + RFLAGS on this stack, switch stacks, restore */
__asm__(
    ".text\n"
    ".globl task_ctx_switch\n"
    ".type task_ctx_switch, @function\n"
    "task_ctx_switch:\n"
    "    pushfq\n"
    "    push %rbp\n"
    "    push %rbx\n"
    "    push %r12\n"
    "    push %r13\n"
    "    push %r14\n"
    "    push %r15\n"
    "    mov %rsp, (%rdi)\n"
    "    mov %rsi, %rsp\n"
    "    pop %r15\n"
    "    pop %r14\n"
    "    pop %r13\n"
    "    pop %r12\n"
    "    pop %rbx\n"
    "    pop %rbp\n"
    "    popfq\n"
    "    ret\n"
    ".size task_ctx_switch, .-task_ctx_switch\n"
    ".globl task_ctx_start\n"
    ".type task_ctx_start, @function\n"
    "task_ctx_start:\n"             /* a new task's first 'return': rbx = its struct */
    "    mov %rbx, %rdi\n"
    "    xor %ebp, %ebp\n"          /* ends the frame-pointer chain for backtraces */
    "    call task_entry_c\n"
    "    ud2\n"
    ".size task_ctx_start, .-task_ctx_start\n");

static uint64_t now_us(void) { return clock_us(); }

static void check_canary(struct task *t)
{
    if (t->stack && (((uint64_t *)t->stack)[0] != CANARY || ((uint64_t *)t->stack)[1] != CANARY))
        panic("stack overflow in task %s", t->name);
}

/* task 0 -> t, until t yields, blocks or ends */
/* this CPU's main context -> t, until t yields, blocks or ends (BKL held) */
static void switch_to(struct task *t)
{
    int cpu = tcpu();
    check_canary(t);
    curv[cpu] = t;
    t->run_on = cpu + 1;
    if (t->offered_us) { t->offered_us = 0; offered_n--; }
    if (!cpu) t->pin_once = 0;
    t->run_start_us = now_us();
    task_ctx_switch(cpu ? &main_rsp[cpu] : &t0.rsp, t->rsp);
    t->run_on = 0;
    curv[cpu] = cpu ? &apmain[cpu] : &t0;
}

/* " a+0x12/0x80 e1000:b+0x40 ...": the callers of the function that calls this, by frame pointers,
 * at most max of them (one copy of it, add-ons by name) */
static __attribute__((noinline)) void callers(char *b, int cap, int max)
{
    uint64_t *fp = *(uint64_t **)__builtin_frame_address(0);
    for (int i = 0, l = 0; i < max && fp && ((uint64_t)(uintptr_t)fp & 7) == 0 && l < cap - 40; i++) {
        char at[96];
        mod_addr_format(fp[1], at, sizeof at);
        l += ksnprintf(b + l, (size_t)(cap - l), " %s", at);
        uint64_t *up = (uint64_t *)(uintptr_t)fp[0];
        if (up <= fp || (uint64_t)(up - fp) > 65536) break;
        fp = up;
    }
}

/* a task that kept CPU 0 for over half a second: where it gave it back
 * (the call chain of its yield, by frame pointers), to find the loop that ran on */
static void long_run_where(const char *name, uint64_t ran)
{
    char b[300];
    int l = ksnprintf(b, sizeof b, "task: %s ran %llu ms without yielding; it yielded in", name,
                      (unsigned long long)(ran / 1000));
    callers(b + l, (int)sizeof b - l, 7);
    klog(KLOG_WARN, "%s", b);
}

/* the running task -> task 0 */
static void back_to_main(void)
{
    struct task *me = cur;
    check_canary(me);
    uint64_t ran = now_us() - me->run_start_us;
    me->cpu_us += ran;
    if (ran > long_us) { long_us = ran; strlcpy(long_name, me->name, sizeof long_name); }
    if (ran > 500000) long_run_where(me->name, ran);
    int cpu = me->run_on - 1;
    task_ctx_switch(&me->rsp, cpu > 0 ? main_rsp[cpu] : t0.rsp);
}

__attribute__((noreturn, used)) void task_entry_c(struct task *t);
void task_entry_c(struct task *t)
{
    t->fn(t->arg);
    task_exit(0);
}

void task_init(void)
{
    curv[0] = &t0;
    for (int i = 1; i < SMP_MAX_CPUS; i++) {
        apmain[i].state = 'R';
        strlcpy(apmain[i].name, "ap", sizeof apmain[i].name);
        curv[i] = &apmain[i];
    }
    bkl_owner = 0;
    ready = 1;
}

/* may this task run on an AP (smp.tasks=1)? Only tasks whose code
 * needs nothing of CPU 0's own (its TSS for i386 programs, its FPU for a
 * thread it runs in ring 3, module guards) */
static struct task *find(int tid);
void task_set_movable(int tid, int on)
{
    struct task *t = find(tid);
    if (t && t != &t0) t->movable = on;
}

/* carry on on CPU 0 (a task about to need CPU 0's own state) */
void task_go_cpu0(void)
{
    if (task_in_main() || tcpu() == 0) return;
    cur->pin_once = 1;
    back_to_main();
}


static int on_ap(void)
{
    uint64_t sp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(sp));
    return (sp >= (uint64_t)(uintptr_t)ap_stacks && sp < (uint64_t)(uintptr_t)ap_stacks_end) ||
           debug_ist_cpu(sp) > 0;
}

int task_self(void) { return on_ap() ? 0 : cur->tid; }
/* the calling task's CPU time so far, in us (0 on an AP or in the main loop) */
uint64_t task_cpu_self_us(void) { return on_ap() || cur == &t0 ? 0 : cur->cpu_us + (now_us() - cur->run_start_us); }
/* during a panic nothing may block or switch tasks (the panic
 * path's network flush calls drivers that sleep "unless in main": the Wi-Fi
 * driver's send waited with task_sleep_ms, a task switch with interrupts off) */
int task_in_main(void) { return cur == &t0 || on_ap() || debug_panic_cpu >= 0; }
const char *task_current_name(void) { return on_ap() ? "(AP job)" : cur->name; }

int task_spawn(const char *name, task_fn fn, void *arg, size_t stack_bytes)
{
    if (!stack_bytes) stack_bytes = TASK_STACK_DEFAULT;
    if (stack_bytes < 8192) stack_bytes = 8192;
    stack_bytes = (stack_bytes + 15) & ~(size_t)15;
    struct task *t = (struct task *)kzalloc(sizeof *t);
    uint8_t *stk = (uint8_t *)kmalloc(stack_bytes);
    if (!t || !stk) { kmfree(t); kmfree(stk); return -ENOMEM; }
    memset(stk, STACK_FILL, stack_bytes);
    ((uint64_t *)stk)[0] = CANARY;
    ((uint64_t *)stk)[1] = CANARY;
    strlcpy(t->name, name ? name : "task", sizeof t->name);
    t->stack = stk;
    t->stack_bytes = (uint32_t)stack_bytes;
    t->fn = fn;
    t->arg = arg;
    t->state = 'R';
    t->born = pass;
    /* the first frame task_ctx_switch pops (see task_ctx_start) */
    uint64_t *top = (uint64_t *)(stk + stack_bytes);
    top[-1] = (uint64_t)(uintptr_t)task_ctx_start;
    top[-2] = 0x2;                          /* RFLAGS: IF=0 */
    top[-3] = 0;                            /* rbp */
    top[-4] = (uint64_t)(uintptr_t)t;       /* rbx */
    top[-5] = top[-6] = top[-7] = top[-8] = 0;
    t->rsp = (uint64_t)(uintptr_t)&top[-8];
    t->tid = next_tid++;
    struct task **pp = &tasks;
    while (*pp) pp = &(*pp)->next;
    *pp = t;
    return t->tid;
}

/* p1-cpu0: find walked the whole list (one task per program thread: hundreds with Firefox, Discord and wine) for every
 * system call an AP runs where its thread trapped (task_run_here), with the kernel's lock held.  A hint per tid's low
 * bits first.  Only the lock's holder keeps a hint, only of a task that has not ended, and task_exit (with the lock)
 * drops its own: so a hint never points at a task task_join or reap frees (they free only ended ones, with the lock). */
#define FIND_HINTS 256
static struct task *find_hint[FIND_HINTS];
static int bkl_mine(void)
{
    int c = smp_task_mig ? smp_cpu_index() : on_ap() ? -2 : 0;
    return __atomic_load_n(&bkl_owner, __ATOMIC_RELAXED) == c;
}
static struct task *find(int tid)
{
    if (tid == 0) return &t0;
    struct task *h = find_hint[tid & (FIND_HINTS - 1)];
    if (h && h->tid == tid) return h;
    for (struct task *t = tasks; t; t = t->next)
        if (t->tid == tid) {
            if (t->state != 'Z' && bkl_mine()) find_hint[tid & (FIND_HINTS - 1)] = t;
            return t;
        }
    return 0;
}

/* ------------------------------------------------------------- blocking */
static void wq_remove(struct task *t)
{
    if (!t->wq) return;
    struct task **pp = (struct task **)&t->wq->first;
    while (*pp && *pp != t) pp = &(*pp)->wq_next;
    if (*pp) *pp = t->wq_next;
    t->wq = 0;
    t->wq_next = 0;
}

static int block(struct waitq *q, uint64_t deadline_us, int (*cond)(void *), void *arg, int interruptible)
{
    struct task *me = cur;
    if (interruptible && me->stop_req) return -EINTR;
    if (q) {
        struct task **pp = (struct task **)&q->first;
        while (*pp) pp = &(*pp)->wq_next;
        *pp = me;
        me->wq_next = 0;
        me->wq = q;
    }
    me->wake_at_us = deadline_us;
    me->cond = cond;
    me->cond_arg = arg;
    me->interruptible = interruptible;
    me->wake_reason = 0;
    me->state = 'S';
    back_to_main();
    me->cond = 0;
    me->wake_at_us = 0;
    wq_remove(me);
    return me->wake_reason == 2 ? -ETIMEDOUT : me->wake_reason == 3 ? -EINTR : 0;
}

static void wake(struct task *t, int reason)
{
    if (t->state != 'S') return;
    wq_remove(t);
    t->wake_reason = reason;
    t->state = 'R';
}

void task_yield(void)
{
    if (task_in_main()) return;
    back_to_main();
}

void task_sleep_ms(uint32_t ms)
{
    if (task_in_main()) return;
    block(0, now_us() + (uint64_t)ms * 1000, 0, 0, 1);
}

void task_exit(int code)
{
    struct task *me = cur;
    if (me == &t0 || on_ap())
        panic("task_exit called outside a task");
    me->exit_code = code;
    if (find_hint[me->tid & (FIND_HINTS - 1)] == me) find_hint[me->tid & (FIND_HINTS - 1)] = 0;   /* p1-cpu0 */
    me->state = 'Z';
    for (struct task *j; (j = (struct task *)me->joiners.first); ) wake(j, 1);
    back_to_main();
    for (;;) __asm__ volatile ("ud2");     /* never resumed */
}

static int is_zombie(void *arg) { return ((struct task *)arg)->state == 'Z'; }

int task_join(int tid, int *code)
{
    struct task *t = find(tid);
    if (!t || t == &t0 || t == cur) return -ESRCH;
    while (t->state != 'Z') {
        if (task_in_main()) return -EAGAIN;
        t->join_refs++;
        int r = block(&t->joiners, 0, is_zombie, t, 1);
        t->join_refs--;
        if (r == -EINTR) return r;
    }
    if (code) *code = t->exit_code;
    /* collected: forget it once no other joiner still looks at it */
    if (!t->join_refs) {
        struct task **pp = &tasks;
        while (*pp && *pp != t) pp = &(*pp)->next;
        if (*pp) {
            *pp = t->next;
            if (t->stack) kmfree(t->stack);
            else nzombies--;
            kmfree(t);
        }
    }
    return 0;
}

int task_alive(int tid)
{
    struct task *t = find(tid);
    return t && t->state != 'Z';
}

int task_waits_on(int tid, const struct waitq *q)       /* ux_int.h */
{
    struct task *t = find(tid);
    return t && t->state == 'S' && t->wq == q;
}

void task_request_stop(int tid)
{
    struct task *t = find(tid);
    if (!t || t == &t0) return;
    t->stop_req = 1;
    if (t->state == 'S' && t->interruptible) wake(t, 3);
}

int task_stop_requested(void) { return task_in_main() ? 0 : cur->stop_req; }

void task_set_user(int tid, void *p)
{
    struct task *t = find(tid);
    if (t) t->user = p;
}

/* sweep3: its one caller asks for the running task's (proc.c's cur(), behind every system call's look at the
 * process), and find walked the whole task list for it: a few hundred tasks with each program thread one, so ~1 us a
 * look, many looks a call; close_range went over 8,192 numbers with two looks each (17 ms a call on the test PC) */
void *task_user(int tid)
{
    if (!on_ap() && cur->tid == tid) return cur->user;
    struct task *t = find(tid);
    return t ? t->user : 0;
}

static uint32_t stack_peak(const struct task *t)
{
    if (!t->stack) return 0;
    uint32_t i = 16;
    while (i < t->stack_bytes && t->stack[i] == STACK_FILL) i++;
    return t->stack_bytes - i;
}

/* the stacks of every task but the running one */
int task_stack_ranges(uint64_t *lo, uint64_t *hi, int max)
{
    int n = 0;
    for (struct task *t = &t0; t; t = t == &t0 ? tasks : t->next) {
        if (t == cur || t->state == 'Z') continue;
        if (n == max) return -1;
        if (t == &t0) {
            lo[n] = t0.rsp;
            hi[n] = (uint64_t)(uintptr_t)__stack_top;
        } else {
            if (!t->stack) continue;
            lo[n] = t->run_on > 1 ? (uint64_t)(uintptr_t)t->stack : t->rsp;   /* running on an AP */
            hi[n] = (uint64_t)(uintptr_t)t->stack + t->stack_bytes;
        }
        n++;
    }
    return n;
}

int task_list(struct task_info *out, int max)
{
    int n = 0;
    for (struct task *t = &t0; t && n < max; t = t == &t0 ? tasks : t->next) {
        out[n].tid = t->tid;
        strlcpy(out[n].name, t->name, sizeof out[n].name);
        out[n].state = t->state;
        out[n].cpu_us = t->cpu_us;
        out[n].stack_bytes = t->stack_bytes;
        out[n].stack_peak = stack_peak(t);
        n++;
    }
    return n;
}

int task_stack_range(uint64_t addr, uint64_t *lo, uint64_t *hi)
{
    int guard = 0;
    for (struct task *t = tasks; t && guard < 4096; t = t->next, guard++) {
        uint64_t b = (uint64_t)(uintptr_t)t->stack;
        if (b && addr >= b && addr < b + t->stack_bytes) {
            *lo = b;
            *hi = b + t->stack_bytes;
            return 1;
        }
    }
    return 0;
}

/* kgdb (kdbhook.h): what the kernel debugger may know of a task.  Its saved registers only while no CPU runs it
 * (the main loop's while CPU 0 runs a task: then t0.rsp is where it switched away). */
int task_dbg(int tid, struct task_dbg *d)
{
    struct task *t = find(tid);
    if (!t) return -ESRCH;
    memset(d, 0, sizeof *d);
    d->tid = t->tid;
    d->state = t->state;
    d->self = !on_ap() && t == cur;
    d->movable = (char)t->movable;
    d->io_depth = t->io_depth;
    if (t == &t0) {
        d->running = curv[0] == &t0;
        d->rsp = d->running ? 0 : t0.rsp;
        d->stack_lo = d->rsp;
        d->stack_hi = (uint64_t)(uintptr_t)__stack_top;
    } else {
        d->running = t->run_on != 0 || d->self;
        d->rsp = d->running || t->state == 'Z' ? 0 : t->rsp;
        d->stack_lo = (uint64_t)(uintptr_t)t->stack;
        d->stack_hi = t->stack ? d->stack_lo + t->stack_bytes : 0;
    }
    return 0;
}

/* ------------------------------------------------------------ wait queues */
void waitq_wait(struct waitq *q)
{
    if (task_in_main()) return;
    block(q, 0, 0, 0, 1);
}

int waitq_wait_ms(struct waitq *q, uint32_t ms)
{
    if (task_in_main()) return -EAGAIN;
    return block(q, ms ? now_us() + (uint64_t)ms * 1000 : 0, 0, 0, 1);
}


void waitq_wake_all(struct waitq *q)
{
    for (struct task *t; (t = (struct task *)q->first); ) wake(t, 1);
}

int task_wait_until(int (*cond)(void *arg), void *arg, uint32_t timeout_ms)
{
    if (task_in_main()) return -EAGAIN;
    if (cond(arg)) return 0;
    return block(0, timeout_ms ? now_us() + (uint64_t)timeout_ms * 1000 : 0, cond, arg, 1);
}

/* ------------------------------------------------------------- main loop */
int kloop_add(const char *name, kloop_fn fn, void *arg)
{
    if (npollers >= MAX_POLLERS) {
        klog(KLOG_ERR, "kloop: too many pollers, %s not added", name);
        return -ENOMEM;
    }
    pollers[npollers].name = name;
    pollers[npollers].arg = arg;
    pollers[npollers].fn = fn;
    npollers++;
    return 0;
}

int ktimer_start(uint32_t ms, void (*fn)(void *arg), void *arg)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timers[i].fn) continue;
        timers[i].id = timer_ids++;
        if (timer_ids <= 0) timer_ids = 1;
        timers[i].due_us = now_us() + (uint64_t)ms * 1000;
        timers[i].arg = arg;
        timers[i].fn = fn;
        return timers[i].id;
    }
    klog(KLOG_ERR, "ktimer: no free timer");
    return -ENOMEM;
}

void ktimer_cancel(int id)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i].fn && timers[i].id == id) timers[i].fn = 0;
}

static void check_wake(struct task *t, uint64_t now)
{
    if (t->cond && t->cond(t->cond_arg)) wake(t, 1);
    else if (t->wake_at_us && now >= t->wake_at_us) wake(t, 2);
    else if (t->interruptible && t->stop_req) wake(t, 3);
}

static void reap(void)
{
    /* free the stacks of ended tasks; forget the oldest ended tasks nobody
     * joined once there are too many */
    for (struct task *t = tasks; t; t = t->next)
        if (t->state == 'Z' && t->stack) {
            kmfree(t->stack);
            t->stack = 0;
            nzombies++;
        }
    while (nzombies > MAX_ZOMBIES) {
        struct task **pp = &tasks;
        while (*pp && ((*pp)->state != 'Z' || (*pp)->join_refs || (*pp)->stack)) pp = &(*pp)->next;
        if (!*pp) break;
        struct task *z = *pp;
        *pp = z->next;
        kmfree(z);
        nzombies--;
    }
}

static int offer(struct task *t, uint64_t now, int lost)
{
    if (!smp_task_mig || !t->movable || t->pin_once) return 0;
    if (t->offered_us) return !lost && now - t->offered_us < 2000;   /* no AP took it (in 2 ms): CPU 0 runs it */
    int ap = sched_idle_ap();
    if (ap <= 0) return 0;
    t->offered_us = now ? now : 1;
    offered_n++;
    smp_ipi(ap, 0x40);                          /* UV_IPI: out of its halt */
    return 1;
}

/* ------------------------------------------------------ disk waits
 * Before: a task that read or wrote the disk spun on the command (the XFS
 * operation lock's holder could not yield), holding the big kernel lock, so
 * one program's file I/O stopped every other task and program; on the
 * test laptop's hard disk a FLUSH CACHE alone is ~150 ms.  Now the task sleeps
 * in block() on a condition (the command is done), and CPU 0's pass, an AP
 * that holds the lock, or kloop_busy (before CPU 0 halts; the disk's MSI
 * wakes that halt) sees it done.  No lost wake-up: every wait is on a
 * condition that is re-checked, never only on an event. */
static uint64_t io_sleep_us, io_sleeps, mx_wait_us, mx_waits, mx_main_us, mx_mains;
int task_io_wait(int (*cond)(void *), void *arg, uint64_t deadline_us)
{
    if (task_in_main()) return -EAGAIN;
    if (cond(arg)) return 0;
    struct task *me = cur;
    uint64_t t0 = now_us();
    me->io_wait = 1;
    block(0, deadline_us, cond, arg, 0);
    me->io_wait = 0;
    __atomic_add_fetch(&io_sleep_us, now_us() - t0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&io_sleeps, 1, __ATOMIC_RELAXED);
    return 0;
}

void task_io_enter(void)
{
    if (task_in_main()) return;
    cur->io_depth++;
}

void task_io_leave(void)
{
    if (task_in_main()) return;
    struct task *me = cur;
    if (--me->io_depth == 0 && me->driven) {
        me->driven = 0;
        back_to_main();          /* the main loop ran it for this: the rest waits for a normal pass */
    }
}

static int main_cpu0(void) { return cur == &t0 && !on_ap() && tcpu() == 0 && debug_panic_cpu < 0; }

extern uint64_t wm_idle_us;          /* desktop.c: CPU 0's halted time */
void task_io_drive(void)
{
    debug_heartbeat();
    if (!main_cpu0()) { __asm__ volatile ("pause"); return; }
    /* the tasks run here only do disk-layer work before they come back
     * (task_io_leave), so the main loop's caller sees no other kernel task
     * run in the middle of what it does */
    uint64_t now = now_us();
    int ran = 0;
    for (struct task *t = tasks; t; t = t->next) {
        if (!t->io_depth || t->run_on || t->state == 'Z') continue;
        if (t->state == 'S') check_wake(t, now);
        if (t->state != 'R') continue;
        t->driven = 1;
        switch_to(t);
        t->driven = 0;
        ran = 1;
    }
    if (!ran) task_main_disk_halt();
}

/* the main loop waits on the disk: halt until an interrupt (the disk's MSI,
 * the 1 kHz tick) with the lock let go, so programs' system calls go on
 * meanwhile on the APs (bkl_main_drive: nothing else).  Elsewhere, and
 * before the main loop runs: a pause. */
uint64_t task_main_disk_halt(void)
{
    if (!main_cpu0() || !pass || bkl_owner != 0) { __asm__ volatile ("pause"); return 0; }
    bkl_main_drive = 1;
    bkl_unlock();
    uint64_t h = now_us();
    __asm__ volatile ("sti\n\thlt\n\tcli" ::: "memory");
    h = now_us() - h;
    wm_idle_us += h;
    bkl_lock_cpu0();
    bkl_main_drive = 0;
    return h;
}

/* the main loop waited long on the disk (a disk lock or a
 * command): say where, at most once every 10 s */
void task_main_waited(const char *what, uint64_t us)
{
    static uint64_t last_ms;
    if (us < 50000 || (last_ms && clock_ms() - last_ms < 10000)) return;
    last_ms = clock_ms();
    char b[600];                                  /* sweep3: 16 frames: at 9 the chain ended in the file system, not at its caller */
    /* sweep3: also a task that could not sleep (ahci's bounce buffer): it was called the main loop, and the test PC's
     * NTFS reads by Jellyfin were looked for on the main loop */
    int l = cur == &t0 ? ksnprintf(b, sizeof b, "disk: the main loop waited %llu ms for %s in", (unsigned long long)(us / 1000), what)
                       : ksnprintf(b, sizeof b, "disk: %s waited %llu ms for %s on CPU 0 without sleeping, in", task_current_name(),
                                   (unsigned long long)(us / 1000), what);
    callers(b + l, (int)sizeof b - l, 16);
    klog(KLOG_WARN, "%s", b);
}

static int mx_free(void *m) { return !((struct kmutex *)m)->locked; }
int kmutex_trylock(struct kmutex *m)
{
    int e = 0;
    if (!__atomic_compare_exchange_n(&m->locked, &e, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    m->owner = task_in_main() ? -1 : cur->tid;
    task_io_enter();
    return 1;
}

void kmutex_lock(struct kmutex *m)
{
    if (kmutex_trylock(m)) return;
    uint64_t t0 = now_us();
    if (!task_in_main()) {
        while (!kmutex_trylock(m)) block(&m->q, 0, mx_free, m, 0);
        __atomic_add_fetch(&mx_wait_us, now_us() - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&mx_waits, 1, __ATOMIC_RELAXED);
        return;
    }
    while (!kmutex_trylock(m)) task_io_drive();
    if (main_cpu0()) task_main_waited("a disk lock", now_us() - t0);
    __atomic_add_fetch(&mx_main_us, now_us() - t0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&mx_mains, 1, __ATOMIC_RELAXED);
}

void kmutex_unlock(struct kmutex *m)
{
    m->owner = 0;
    __atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE);
    if (m->q.first) wake((struct task *)m->q.first, 1);   /* it tries again; the others' condition holds them */
    task_io_leave();
}

int task_io_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, "disk sleeps: %llu, %llu ms; lock waits: tasks %llu, %llu ms; main loop %llu, %llu ms\n",
                      (unsigned long long)io_sleeps, (unsigned long long)(io_sleep_us / 1000),
                      (unsigned long long)mx_waits, (unsigned long long)(mx_wait_us / 1000),
                      (unsigned long long)mx_mains, (unsigned long long)(mx_main_us / 1000));
    io_sleeps = io_sleep_us = mx_waits = mx_wait_us = mx_mains = mx_main_us = 0;
    return l;
}

/* One pass's work: the pollers, the timers, the tasks.  A function of its own (lead): kloop_step is on the
 * main loop's stack whenever a live patch goes in, so nothing in kloop_step can ever be patched; this can. */
static __attribute__((noinline)) void kloop_work(void)
{
    int busy = 0;
    klog_com1_drain();                                      /* sweep3: COM1 no longer waits for the UART */
    for (int i = 0; i < npollers; i++) {
        uint64_t p0 = now_us();
        if (pollers[i].fn(pollers[i].arg)) { busy = 1; busy_note('p', pollers[i].name); }
        pollers[i].us += now_us() - p0;
        bkl_yield();                                        /* p1-cpu0: a waiting AP goes first between pollers too */
    }
    pollers_busy = busy;
    uint64_t now = now_us();
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timers[i].fn && now >= timers[i].due_us) {
            void (*fn)(void *) = timers[i].fn;
            timers[i].fn = 0;
            fn(timers[i].arg);
        }
    }
    uint32_t this_pass = pass++;
    now = now_us();
    int lost = __atomic_exchange_n(&offer_lost, 0, __ATOMIC_SEQ_CST);
    for (struct task *t = tasks; t; t = t->next) {
        if ((int32_t)(t->born - this_pass) > 0) continue;   /* spawned during this pass */
        if (t->run_on) continue;                            /* an AP runs it */
        if (t->state == 'S') check_wake(t, now);
        if (t->state == 'R' && !offer(t, now, lost)) {
            switch_to(t);
            /* t may have ended, and an AP let in now may join it (a parent's wait4 on the AP, task_join), which frees it
             * unless a join_ref holds it: the loop reads t->next after this.  Held, reap frees it later. */
            t->join_refs++;
            bkl_yield();
            t->join_refs--;
        }
    }
    reap();
    bkl_yield();
}

void kloop_step(void)
{
    static int depth;
    if (cur != &t0 || on_ap() || depth) return;    /* only the main loop steps */
    depth = 1;
    static uint64_t smp_checked_ms;                 /* /etc/devios/cmdline comes at desktop up */
    if (!smp_task_mig && smp_checked_ms < 120000 && clock_ms() - smp_checked_ms >= 1000) {
        smp_checked_ms = clock_ms();
        if (smp_tscaux_ok && smp_cpus() > 1 && kcmdline_int("smp.tasks", 1) > 0) {
            smp_task_mig = 1;
            klog(KLOG_INFO, "task: kernel tasks may run on the APs (smp.tasks=0 turns it off)");
        }
    }
    livepatch_step();                               /* a live patch's stop, between passes */
    debug_heartbeat();
    kloop_work();
    depth = 0;
}

void sched_cpu_add_sys(int cpu, uint64_t us);   /* uentry.c: /proc/cpustat */

/* an AP holding the lock: run ready movable tasks (offered ones, and
 * those that yielded or were woken meanwhile) until none is left, ~2 ms
 * passed or CPU 0 wants the lock; then, if a ready task is left that this AP
 * did not run (pinned, or no time), get CPU 0 out of its halt for it.
 * Returns how many runs it did.  t0_: when the AP took the lock. */
DV_INUSE_OK(ap_run_ready, "p1-cpu0: one walk of the task list instead of two; a round that runs now ends in the old code");
static int ap_run_ready(int cpu, uint64_t t0_)
{
    int ran = 0;
    for (;;) {
        if (clock_us() - t0_ > 2000 || bkl_cpu0_wants || bkl_main_drive) break;
        sched_drain_tocpu0();                   /* threads other APs handed over meanwhile: their K tasks */
        struct task *pick = 0;                  /* p1-cpu0: one walk (it was two, each over every task, each round) */
        for (struct task *t = tasks; t; t = t->next) {
            if (t->run_on) continue;
            if (t->state == 'S' && t->io_wait && t->cond && t->cond(t->cond_arg)) wake(t, 1);   /* a disk wait that ended */
            if (!pick && t->state == 'R' && t->movable && !t->pin_once) pick = t;
        }
        if (!pick) break;
        switch_to(pick);
        ran++;
    }
    bkl_ap_runs += (uint64_t)ran;
    for (struct task *t = tasks; t; t = t->next)
        if (t->state == 'R' && !t->run_on) {
            if (t->offered_us) offer_lost = 1;             /* offered to an AP, and this one leaves without it */
            if (!bkl_cpu0_wants) { smp_ipi(0, 0x40); bkl_ipi0++; }
            break;
        }
    sched_cpu_add_sys(cpu, clock_us() - t0_);
    return ran;
}

/* an idle AP (smp.c's ap_main, the watchdog): run the tasks CPU 0
 * offered, for up to ~2 ms; 1 if it ran any */
int task_ap_run(int cpu)
{
    if (!smp_task_mig || offered_n <= 0 || cpu <= 0 || cpu >= SMP_MAX_CPUS) return 0;
    smp_ap_in_task[cpu] = 1;
    int ran = 0;
    if (bkl_lock_ap(cpu, 50)) {
        ran = ap_run_ready(cpu, clock_us());
        bkl_unlock_ap();
    } else {
        /* nobody would come back for it: the task, a program in the middle of a system
         * call, stood still until CPU 0 took it back after 2 ms (one call in five of a busy
         * network program).  The holder runs it in its next pass instead of halting. */
        __atomic_store_n(&offer_lost, 1, __ATOMIC_SEQ_CST);
        if (bkl_owner < 0) smp_ipi(0, 0x40);
    }
    smp_ap_in_task[cpu] = 0;
    return ran > 0;
}

/* an AP whose program thread needs the kernel (a system call sys_fast
 * cannot do, a fault): run the thread's K task here.  prep(arg) runs with the
 * lock held, before K (it hands the thread to K).  0 if it could not (the
 * lock stayed busy, K is not movable or runs elsewhere): send it to CPU 0. */
int task_run_here(int tid, void (*prep)(void *), void *arg)
{
    int cpu = smp_cpu_index();
    if (!smp_task_mig || cpu <= 0 || cpu >= SMP_MAX_CPUS) return 0;
    smp_ap_in_task[cpu] = 1;
    int ok = 0;
    if (bkl_lock_ap(cpu, 0)) {                  /* busy: no spinning; the holder runs it (sched_to_cpu0) */
        uint64_t t0_ = clock_us();
        struct task *k = find(tid);
        if (k && k != &t0 && k->movable && !k->pin_once && !k->run_on && k->state != 'Z') {
            prep(arg);
            if (k->state == 'S') wake(k, 1);
            if (k->state == 'R') { switch_to(k); bkl_ap_runs++; }
            ok = 1;
        }
        ap_run_ready(cpu, t0_);                 /* what K woke (a pipe's reader, a parent) runs here too */
        bkl_unlock_ap();
    }
    smp_ap_in_task[cpu] = 0;
    return ok;
}

/* p1-cpu0: a ready task that an idle AP may run is offered to it here (offer), so the main loop can halt: kloop_idle lets
 * the lock go, and the AP (woken by the offer) takes it and runs it.  Before, every task that became ready after the
 * pass's own look (woken by a later task, by the desktop's pass, by an AP) kept CPU 0 awake and was run by CPU 0 in the
 * next pass. */
int kloop_busy(void)
{
    if (pollers_busy) return 1;
    uint64_t now = now_us();
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i].fn && now >= timers[i].due_us) { busy_note('t', "timer"); return 1; }
    int lost = __atomic_load_n(&offer_lost, __ATOMIC_RELAXED);
    for (struct task *t = tasks; t; t = t->next) {
        if (t->run_on) continue;                    /* an AP runs it */
        if (t->state == 'R' && !lost) {
            int was = t->offered_us != 0;
            if (offer(t, now, 0)) { if (!was) bkl_idle_offers++; continue; }    /* an AP's (offered within 2 ms) */
        }
        if (t->state == 'R') { busy_note('r', t->name); return 1; }
        /* a task waiting on a condition no longer keeps the loop awake:
         * the condition is re-checked after the next interrupt (the 1 kHz PIT at
         * the latest), so a TCP connect or an NTP query no longer spins CPU 0 */
        if (t->state == 'S' && t->cond && t->cond(t->cond_arg)) { busy_note('c', t->name); return 1; }
        if (t->state == 'S' && ((t->wake_at_us && now >= t->wake_at_us) ||
                                (t->interruptible && t->stop_req))) { busy_note('w', t->name); return 1; }
    }
    return 0;
}

/* CPU 0's time since the last call: the top tasks and pollers, in ms */
int mod_poll_text(char *b, size_t cap);     /* module.c (discord-perf) */
int kloop_top_text(char *b, size_t cap)
{
    int l = 0, said = 0;
    l += ksnprintf(b + l, cap - (size_t)l, "tasks");
    for (int k = 0; k < 6; k++) {
        struct task *best = 0;
        for (struct task *t = tasks; t; t = t->next)
            if (t->cpu_us - t->cpu_mark >= 1000 && (!best || t->cpu_us - t->cpu_mark > best->cpu_us - best->cpu_mark)) best = t;
        if (!best || (size_t)l + 48 > cap) break;
        l += ksnprintf(b + l, cap - (size_t)l, " %s:%llu", best->name, (unsigned long long)((best->cpu_us - best->cpu_mark) / 1000));
        best->cpu_mark = best->cpu_us;
    }
    for (struct task *t = tasks; t; t = t->next) t->cpu_mark = t->cpu_us;
    l += ksnprintf(b + l, cap - (size_t)l, "; pollers");
    for (int k = 0; k < 4; k++) {
        int best = -1;
        for (int i = 0; i < npollers; i++)
            if (pollers[i].us >= 1000 && (best < 0 || pollers[i].us > pollers[best].us)) best = i;
        if (best < 0 || (size_t)l + 48 > cap) break;
        l += ksnprintf(b + l, cap - (size_t)l, " %s:%llu", pollers[best].name, (unsigned long long)(pollers[best].us / 1000));
        if (!strcmp(pollers[best].name, "modules")) {               /* discord-perf: whose pollers (module.c) */
            l += mod_poll_text(b + l, cap - (size_t)l);
            said = 1;
        }
        pollers[best].us = 0;
    }
    for (int i = 0; i < npollers; i++) pollers[i].us = 0;
    if (!said) { char x[160]; mod_poll_text(x, sizeof x); }       /* the same span next time */
    return l;
}

/* why the main loop could not halt (/proc/cpustat), since the last read */
int kloop_busy_text(char *b, size_t cap)
{
    int l = 0;
    for (int i = 0; i < BUSY_N && (size_t)l + 48 < cap; i++)
        if (busy_tab[i].n)
            l += ksnprintf(b + l, cap - (size_t)l, " %c:%s %u", busy_tab[i].kind, busy_tab[i].name, busy_tab[i].n);
    memset(busy_tab, 0, sizeof busy_tab);
    if (long_us && (size_t)l + 64 < cap)
        l += ksnprintf(b + l, cap - (size_t)l, "; longest task run %s %llu ms", long_name, (unsigned long long)(long_us / 1000));
    long_us = 0;
    return l;
}


void kloop_idle(void)
{
    if (kloop_busy()) return;
    int held = bkl_owner == 0 && !on_ap() && tcpu() == 0;   /* an AP may take it meanwhile */
    if (held) bkl_unlock();
    __asm__ volatile ("sti\n\thlt\n\tcli" ::: "memory");
    if (held) bkl_lock_cpu0();
}

/* ------------------------------------------------------------ offloading */
struct offload_job {
    void (*fn)(void *);
    void *arg;
    volatile int done;
};

static void offload_tramp(void *p)
{
    struct offload_job *j = (struct offload_job *)p;
    j->fn(j->arg);
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
}

static int job_done(void *p) { return __atomic_load_n(&((struct offload_job *)p)->done, __ATOMIC_ACQUIRE); }

int task_offload(void (*fn)(void *arg), void *arg)
{
    if (task_in_main()) { fn(arg); return 0; }
    struct offload_job j = { fn, arg, 0 };
    if (smp_spawn_ap(offload_tramp, &j) < 0) { fn(arg); return 0; }
    /* not interruptible: the job runs on this task's stack data */
    while (!job_done(&j))
        block(0, 0, job_done, &j, 0);
    return 0;
}
