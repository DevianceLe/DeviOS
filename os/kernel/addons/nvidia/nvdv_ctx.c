// SPDX-License-Identifier: MIT
/* nvdv_ctx.c -- calls into NVIDIA's core (nvdv_core.h has the rules): guard, limit, waiting, our tasks, the timers and
 * the interrupt. */
#include "nvdv_core.h"
#include "irq.h"

/* ------------------------------------------------------------ jumping out
 * rbx rbp r12-r15 rsp rip; the way back lands inside the same mod_call as the way in, so module.c's guard stays right */
typedef uint64_t jbuf[8];
int  nv_setjmp(jbuf b) __attribute__((returns_twice));
void nv_longjmp(jbuf b, int v) __attribute__((noreturn));
__asm__ (".text\n"
    ".type nv_setjmp, @function\nnv_setjmp:\n"
    "  mov %rbx, 0(%rdi)\n  mov %rbp, 8(%rdi)\n  mov %r12, 16(%rdi)\n  mov %r13, 24(%rdi)\n  mov %r14, 32(%rdi)\n  mov %r15, 40(%rdi)\n"
    "  lea 8(%rsp), %rdx\n  mov %rdx, 48(%rdi)\n  mov (%rsp), %rdx\n  mov %rdx, 56(%rdi)\n  xor %eax, %eax\n  ret\n"
    ".size nv_setjmp, .-nv_setjmp\n"
    ".type nv_longjmp, @function\nnv_longjmp:\n"
    "  mov 0(%rdi), %rbx\n  mov 8(%rdi), %rbp\n  mov 16(%rdi), %r12\n  mov 24(%rdi), %r13\n  mov 32(%rdi), %r14\n  mov 40(%rdi), %r15\n"
    "  mov %esi, %eax\n  mov 48(%rdi), %rsp\n  jmp *56(%rdi)\n"
    ".size nv_longjmp, .-nv_longjmp\n");

struct nctx {
    int used, tid, depth, kind, spin;
    uint64_t since;                     /* us: this task has had the CPU since then */
    uint64_t until;                     /* us: the limit */
    const char *what;
    struct mm *mm;
    uint32_t pid;                       /* the program this is done for, when it is not the one that asks (nv_for) */
    jbuf out;
    nvidia_stack_t stack;               /* the core only hands its address around (its own stacks are not used on x86-64) */
};
#define NCTX 48
static struct nctx ctx[NCTX];
static struct { uint64_t in, yields, windows, sleeps, waits_ms, longest_us, spun, back_max_us, back_10ms, back_us; char longest[24]; } cs;
#define BREATH_US 2000
#define SPIN_MAX_US 5000000ull          /* with a spinlock: well below the watchdog's 10 s */

static struct nctx *ctx_here(void)
{
    int tid = task_self();
    if (!tid) return 0;
    for (int i = 0; i < NCTX; i++) if (ctx[i].used && ctx[i].tid == tid) return &ctx[i];
    return 0;
}

int nv_ctx_leaks(void)
{
    int n = 0;
    for (int i = 0; i < NCTX; i++) n += ctx[i].used;
    return n;
}

int nv_ctx_of(int tid)
{
    for (int i = 0; i < NCTX; i++) if (ctx[i].used && ctx[i].tid == tid) return 1;
    return 0;
}
int nv_inside(void) { struct nctx *c = ctx_here(); return c && c->depth; }
struct mm *nv_mm(void) { struct nctx *c = ctx_here(); return c ? c->mm : 0; }
void nv_set_mm(struct mm *mm) { struct nctx *c = ctx_here(); if (c) c->mm = mm; }
nvidia_stack_t *nv_stack(void) { struct nctx *c = ctx_here(); return c ? &c->stack : 0; }
int nv_in_isr(void) { struct nctx *c = ctx_here(); return c && c->kind == CX_ISR; }
int nv_may_sleep(void) { struct nctx *c = ctx_here(); return c && !c->spin && c->kind != CX_ISR; }

void nv_driver_down(const char *why)
{
    if (nx.down) return;
    nx.down = 1;
    if (nx.touched) { nx.spoiled = 1; nv_hold(); }              /* what is given back now stays out of use */
    if (nx.d && !nx.id_vendor && (pci_read16(nx.d, 4) & 4)) pci_write16(nx.d, 4, pci_read16(nx.d, 4) & (uint16_t)~4u);   /* no more DMA */
    NVLOG(KLOG_ERR, "the driver is down: %s%s", why, nx.spoiled ? "; the card may need a restart of the computer" : "");
}

/* how deep the stacks get: the kernel fills a new task's stack with one byte and puts two known words at its lower end
 * (task.c: STACK_FILL, CANARY), so what was touched stays visible.  Looked at after each call; all of it only when a place
 * below the deepest one so far was touched. */
#define ST_END  0x5AFE57AC4B0BA5EDull
#define ST_FILL 0xA5A5A5A5A5A5A5A5ull
static struct { uint32_t used, left; char what[24]; } deep = { .left = ~0u };
static struct { int tid; const uint64_t *lo; } ends[NCTX];
static const uint64_t *stack_end(void)
{
    const uint64_t *sp = __builtin_frame_address(0);
    int tid = task_self(), i = tid % NCTX;
    const uint64_t *lo = ends[i].lo;
    if (ends[i].tid == tid && lo < sp && sp - lo < (1 << 16) && lo[0] == ST_END && lo[1] == ST_END) return lo;
    for (lo = sp; sp - lo < (1 << 16); lo--) if (lo[0] == ST_END && lo[1] == ST_END) { ends[i].tid = tid; ends[i].lo = lo; return lo; }
    return 0;
}
static void measure(const char *what, const uint64_t *entry)
{
    const uint64_t *lo = stack_end(), *p, *top;
    if (!lo) return;
    p = entry - deep.used / 8 - 130;
    if (p < lo + 2) p = lo + 2;
    for (top = p + 128; p < top && *p == ST_FILL; p++) ;
    int near_end = 0;
    for (int i = 0; i < 128 && !near_end; i++) near_end = deep.left / 8 > 130 && lo + deep.left / 8 - 130 + i < entry && lo[deep.left / 8 - 130 + i] != ST_FILL;
    if (p == top && !near_end && deep.left != ~0u) return;
    for (p = lo + 2; p < entry && *p == ST_FILL; p++) ;
    uint32_t used = (uint32_t)((entry - p) * 8), left = (uint32_t)((p - lo) * 8);
    if (used > deep.used) { deep.used = used; strlcpy(deep.what, what, sizeof deep.what); }
    if (left < deep.left) {
        deep.left = left;
        if (left < 8192) NVLOG(KLOG_WARN, "%s: only %u bytes of the stack were left", what, left);
    }
}
void nv_stack_text(struct ptext *t)
{
    ptext_printf(t, "stack deepest %u below the call (%s) least_left %u\n", deep.used, deep.what[0] ? deep.what : "-", deep.left == ~0u ? 0 : deep.left);
}

struct call { nv_fn fn; void *a, *b; struct nctx *c; int back; };
static long call_in(long k, long u1, long u2, long u3)
{
    struct call *x = (struct call *)k;
    (void)u1; (void)u2; (void)u3;
    long r = -ETIMEDOUT;
    if (!nv_setjmp(x->c->out)) r = x->fn(x->a, x->b);
    x->back = 1;
    return r;
}

long nv_enter(const char *what, int kind, uint32_t limit_s, nv_fn fn, void *a, void *b) { return nv_enter_for(nx.self, what, kind, limit_s, fn, a, b); }
long nv_enter_for(struct module *m, const char *what, int kind, uint32_t limit_s, nv_fn fn, void *a, void *b)
{
    struct nctx *c = ctx_here();
    if (nx.down) return -ENODEV;
    if (c) {                                                    /* already inside: the same limit goes on */
        c->depth++;
        long r = fn(a, b);
        c->depth--;
        return r;
    }
    if (!task_self()) return -EAGAIN;                           /* never on the main loop */
    for (int i = 0; i < NCTX && !c; i++) if (!ctx[i].used) c = &ctx[i];
    if (!c) return -EAGAIN;
    memset(c, 0, sizeof *c);
    c->used = c->depth = 1;
    c->tid = task_self();
    c->kind = kind;
    c->what = what;
    c->since = clock_us();
    c->until = c->since + (uint64_t)(limit_s ? limit_s : nx.limit_s) * 1000000u;
    cs.in++;
    struct call x = { fn, a, b, c, 0 };
    long r = mod_call(m, (const void *)call_in, (long)&x, 0, 0, 0);
    if (r == -EFAULT && !*(volatile int *)&x.back) nv_driver_down(m == nx.self ? "a fault inside NVIDIA's core" : "a fault inside UVM");
    if (c->spin) {              /* -EFAULT that came back is an answer: a wrong pointer of a program */
        if (!nx.down) NVLOG(KLOG_ERR, "%s came back with %d spinlocks", what, c->spin);
        c->spin = 0;
    }
    c->used = 0;
    measure(what, __builtin_frame_address(0));
    return r;
}

static void ran(struct nctx *c, uint64_t now)
{
    if (now - c->since > cs.longest_us) { cs.longest_us = now - c->since; strlcpy(cs.longest, c->what, sizeof cs.longest); }
}

static void give_up(struct nctx *c, const char *why)
{
    char b[140];
    ksnprintf(b, sizeof b, "%s: %s", c->what, why);
    nv_driver_down(b);
    nv_longjmp(c->out, 1);
}

int nv_is_down(void) { return nx.down; }
void nv_end_call(const char *why)
{
    struct nctx *c = ctx_here();
    if (c) give_up(c, why);
    nv_driver_down(why);
    for (;;) task_yield();                                      /* outside of a call: nobody to go back to */
}

static void check(struct nctx *c, uint64_t now)
{
    if (nx.down) nv_longjmp(c->out, 1);
    if (now > c->until) give_up(c, "past its limit");
}

/* The kernel takes interrupts only where its main loop halts (kern.c), and it does not halt while any task is ready to run.
 * A wait loop of the core that gives the CPU away and comes back at once is always ready: its own card's interrupt then
 * waited for the loop's end (the second test PC, 4 s, "the interrupt does not fire").  So such a loop lets them in for a
 * moment, on CPU 0, where they are all sent, and never with a spinlock.  In the kernel the stubs only note who called and
 * acknowledge it (pm.asm); the main loop does the rest in the pass that the yield after this gives it. */
static void let_interrupts_in(void)
{
    if (smp_cpu_index()) return;
    cs.windows++;
    __asm__ volatile ("sti\n\tnop\n\tnop\n\tcli" ::: "memory", "cc");
}

void nv_breathe(void)
{
    struct nctx *c = ctx_here();
    if (!c) return;
    uint64_t now = clock_us();
    if (now - c->since < BREATH_US) return;
    if (c->spin) {                                              /* no way to yield; but the watchdog must not end the computer */
        if (now - c->since > SPIN_MAX_US) { cs.spun++; give_up(c, "5 s with a spinlock held"); }
        return;
    }
    check(c, now);
    ran(c, now);
    cs.yields++;
    let_interrupts_in();
    task_yield();
    c->since = clock_us();
    /* telefix: how long the CPU was away.  A GSP reply waits for this when the core polls for it (_kgspRpcRecvPoll) */
    uint64_t away = c->since - now;
    cs.back_us += away;
    if (away > cs.back_max_us) cs.back_max_us = away;
    if (away > 10000) cs.back_10ms++;
}

/* the core's own wait loops (tools/nvidia/breathe.patch): 1 a round of a loop, 0 a register was read */
void os_dv_breathe(int why)
{
    static uint32_t n;
    if (!why && (++n & 31)) return;
    nv_breathe();
}

int nv_wait(int (*cond)(void *), void *arg, uint64_t until)
{
    struct nctx *c = ctx_here();
    if (!c) return -EAGAIN;
    uint64_t t0 = clock_us();
    ran(c, t0);
    cs.sleeps++;
    if (!c->spin) let_interrupts_in();                          /* other tasks may keep the main loop from halting */
    while (!cond(arg)) {
        uint64_t now = clock_us();
        if (until && now >= until) { c->since = now; return -ETIMEDOUT; }
        check(c, now);
        uint64_t to = now + 500000;                             /* a look at the limit twice a second */
        if (until && until < to) to = until;
        if (task_io_wait(cond, arg, to) == -EAGAIN) task_yield();
    }
    c->since = clock_us();
    cs.waits_ms += (c->since - t0) / 1000;
    return 0;
}
static int no_isr(void *a)
{
    (void)a;
    for (int i = 0; i < NCTX; i++) if (ctx[i].used && ctx[i].kind == CX_ISR && ctx[i].tid != task_self()) return 0;
    return 1;
}
void nv_isr_wait(void) { nv_wait(no_isr, 0, 0); }
static int never(void *a) { (void)a; return nx.down; }

NV_STATUS os_delay_us(NvU32 us)
{
    if (us < 300 || !nv_may_sleep()) {
        while (us > 100) { delay_us(100); us -= 100; nv_breathe(); }
        delay_us(us);
        nv_breathe();
        return NV_OK;
    }
    nv_wait(never, 0, clock_us() + us);
    return NV_OK;
}
NV_STATUS os_delay(NvU32 ms)
{
    if (nv_may_sleep()) nv_wait(never, 0, clock_us() + (uint64_t)ms * 1000);
    else while (ms--) os_delay_us(1000);
    return NV_OK;
}
NV_STATUS os_schedule(void)
{
    if (!nv_may_sleep()) return NV_ERR_ILLEGAL_ACTION;
    nv_wait(never, 0, clock_us() + 1000);
    return NV_OK;
}

static uint64_t now_ns(void) { return nv_is_fake(nx.d) ? nv_fake_ns() : clock_ns(); }
NvU64 os_get_monotonic_time_ns(void) { nv_breathe(); return now_ns(); }
NvU64 os_get_monotonic_time_ns_hr(void) { nv_breathe(); return now_ns(); }
NvU64 os_get_monotonic_tick_resolution_ns(void) { return 1000000; }

/* ------------------------------------------------------------ who runs
 * The core keeps lists for each CPU of what interrupted what.  Our interrupt's half is a task, so it has a CPU number of
 * its own: it may sleep in the middle of another task's work and nothing of theirs meets. */
NvBool os_is_isr(void) { return nv_in_isr(); }
NvBool os_semaphore_may_sleep(void) { return nv_may_sleep(); }
NvU32 os_get_cpu_number(void) { return os_is_isr() ? 1 : 0; }
NvU32 os_get_cpu_count(void) { return 4; }
NV_STATUS os_get_current_thread(NvU64 *t) { *t = os_is_isr() ? 0 : (NvU64)task_self(); return NV_OK; }
/* A file may be closed after its program has ended, or by a task of ours.  The core frees the program's things then and asks
 * who wants that: the one who opened the file, as under Linux.  Its memory is not touched for this (nv_mm stays 0). */
void nv_for(uint32_t pid) { struct nctx *c = ctx_here(); if (c) c->pid = pid; }
int nv_for_program(void) { struct nctx *c = ctx_here(); return c && (c->mm || c->pid); }
NvU32 os_get_current_process(void)
{
    struct nctx *c = ctx_here();
    if (c && c->pid) return c->pid;
    struct proc *p = nv_mm() ? proc_cur() : 0;
    return p ? (NvU32)proc_pid(p) : 0x7FFFFFF0u;
}
void os_get_current_process_name(char *b, NvU32 n)
{
    struct proc *p = nv_mm() ? proc_cur() : 0;
    strlcpy(b, p ? proc_name(p) : "nvidia", n);
}

/* ------------------------------------------------------------ spinlocks
 * One kernel lock and no yield while a spinlock is held: nobody ever finds one taken, except through a mistake. */
void nv_spin_lock(struct nspin *s)
{
    struct nctx *c = ctx_here();
    if (c && !c->spin) nv_breathe();
    if (s->held) {
        if (!c || s->tid == task_self()) NVLOG(KLOG_ERR, "a spinlock is taken twice by task %d (%s)", task_self(), c ? c->what : "outside");
        if (c) give_up(c, "a spinlock that never comes free");
    }
    s->held = 1;
    s->tid = task_self();
    if (c) c->spin++;
}
void nv_spin_unlock(struct nspin *s)
{
    struct nctx *c = ctx_here();
    s->held = 0;
    if (c && c->spin && !--c->spin) nv_breathe();
}
NV_STATUS os_alloc_spinlock(void **l) { return (*l = nv_kzalloc(sizeof(struct nspin), "spinlock")) ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_spinlock(void *l) { kmfree(l); }
NvU64 os_acquire_spinlock(void *l) { nv_spin_lock(l); return 0; }
void os_release_spinlock(void *l, NvU64 fl) { (void)fl; nv_spin_unlock(l); }

/* ------------------------------------------------------------ semaphores, mutexes, read-write locks: first come first served */
static int got_it(void *w) { return ((struct nwait *)w)->got || nx.down; }

static void enq(struct nwait **h, struct nwait **t, struct nwait *w)
{
    w->next = 0;
    if (*t) (*t)->next = w; else *h = w;
    *t = w;
}
static struct nwait *deq(struct nwait **h, struct nwait **t)
{
    struct nwait *w = *h;
    if (w && !(*h = w->next)) *t = 0;
    return w;
}
static void in_line(struct nwait **h, struct nwait **t, int wr)
{
    struct nwait w = { 0, 0, wr };
    struct nctx *c = ctx_here();
    if (!nv_may_sleep()) {
        NVLOG(KLOG_ERR, "a lock is taken and no way to wait for it (%s)", c ? c->what : "outside of a call");
        if (c) give_up(c, "a wait where nothing may wait");
        return;
    }
    enq(h, t, &w);
    nv_wait(got_it, &w, 0);
    if (!w.got) nv_longjmp(c->out, 1);                          /* down: w stays in the list, which nobody reads any more */
}

int nv_sem_try(struct nsem *s)
{
    if (s->count <= 0 || s->head) return 0;
    s->count--;
    return 1;
}
void nv_sem_down(struct nsem *s) { if (!nv_sem_try(s)) in_line(&s->head, &s->tail, 1); }
void nv_sem_up(struct nsem *s)
{
    if (nx.down) return;
    struct nwait *w = deq(&s->head, &s->tail);
    if (w) w->got = 1; else s->count++;
    nv_breathe();
}
void *os_alloc_semaphore(NvU32 n)
{
    struct nsem *s = nv_kzalloc(sizeof *s, "semaphore");
    if (s) s->count = (int)n;
    return s;
}
void os_free_semaphore(void *s) { kmfree(s); }
NV_STATUS os_acquire_semaphore(void *s)
{
    if (nv_sem_try(s)) return NV_OK;
    if (!nv_may_sleep()) return NV_ERR_INVALID_REQUEST;
    nv_sem_down(s);
    return NV_OK;
}
NV_STATUS os_cond_acquire_semaphore(void *s) { return nv_sem_try(s) ? NV_OK : NV_ERR_TIMEOUT_RETRY; }
NV_STATUS os_release_semaphore(void *s) { nv_sem_up(s); return NV_OK; }
NV_STATUS os_alloc_mutex(void **m) { return (*m = os_alloc_semaphore(1)) ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_mutex(void *m) { kmfree(m); }
NV_STATUS os_acquire_mutex(void *m) { return os_acquire_semaphore(m); }
NV_STATUS os_cond_acquire_mutex(void *m) { return os_cond_acquire_semaphore(m); }
void os_release_mutex(void *m) { os_release_semaphore(m); }

int nv_rw_try(struct nrw *l, int wr)
{
    if (l->head || l->writer || (wr && l->readers)) return 0;
    if (wr) l->writer = 1; else l->readers++;
    return 1;
}
void nv_rw_take(struct nrw *l, int wr) { if (!nv_rw_try(l, wr)) in_line(&l->head, &l->tail, wr); }
static void rw_next(struct nrw *l)
{
    while (l->head && !l->writer && !(l->head->wr && l->readers)) {
        struct nwait *w = deq(&l->head, &l->tail);
        if (w->wr) l->writer = 1; else l->readers++;
        w->got = 1;
    }
}
void nv_rw_give(struct nrw *l, int wr)
{
    if (nx.down) return;
    if (wr) l->writer = 0; else l->readers--;
    rw_next(l);
    nv_breathe();
}
void nv_rw_downgrade(struct nrw *l)
{
    if (nx.down) return;
    l->writer = 0;
    l->readers++;
    rw_next(l);
}
static NV_STATUS rw_take(struct nrw *l, int wr)
{
    if (nv_rw_try(l, wr)) return NV_OK;
    if (!nv_may_sleep()) return NV_ERR_INVALID_REQUEST;
    nv_rw_take(l, wr);
    return NV_OK;
}
void *os_alloc_rwlock(void) { return nv_kzalloc(sizeof(struct nrw), "rwlock"); }
void os_free_rwlock(void *l) { kmfree(l); }
NV_STATUS os_acquire_rwlock_read(void *l) { return rw_take(l, 0); }
NV_STATUS os_acquire_rwlock_write(void *l) { return rw_take(l, 1); }
NV_STATUS os_cond_acquire_rwlock_read(void *l) { return nv_rw_try(l, 0) ? NV_OK : NV_ERR_TIMEOUT_RETRY; }
NV_STATUS os_cond_acquire_rwlock_write(void *l) { return nv_rw_try(l, 1) ? NV_OK : NV_ERR_TIMEOUT_RETRY; }
void os_release_rwlock_read(void *l) { nv_rw_give(l, 0); }
void os_release_rwlock_write(void *l) { nv_rw_give(l, 1); }

struct os_wait_queue { int done; };
static int wq_done(void *w) { return ((os_wait_queue *)w)->done; }
NV_STATUS os_alloc_wait_queue(os_wait_queue **w) { return (*w = nv_kzalloc(sizeof **w, "wait queue")) ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_wait_queue(os_wait_queue *w) { kmfree(w); }
void os_wait_uninterruptible(os_wait_queue *w) { nv_wait(wq_done, w, 0); }
void os_wait_interruptible(os_wait_queue *w) { nv_wait(wq_done, w, 0); }
void os_wake_up(os_wait_queue *w) { w->done = 1; }

/* ------------------------------------------------------------ work queues */
struct witem { struct witem *next; void (*fn)(void *); void *arg; };
struct os_work_queue nv_q_all = { .name = "nv-work" }, nv_q_card = { .name = "nv-work0" };
#define IDLE_US 1500000ull
static int card_runs(void) { return nx.at >= ST_IRQ && !nx.down; }

static long work_run(void *a, void *b) { (void)b; struct witem *w = a; w->fn(w->arg); return 0; }
static int q_has(void *a) { struct os_work_queue *q = a; return q->head || q->stop || nx.down; }
static void q_task(void *a)
{
    struct os_work_queue *q = a;
    for (;;) {
        struct witem *w = q->head;
        if (!w || nx.down) {
            if (q->stop || nx.down) break;
            if (task_io_wait(q_has, q, clock_us() + IDLE_US) == -EAGAIN) task_yield();
            if (!q->head && !q->stop && !card_runs()) break;
            continue;
        }
        if (!(q->head = w->next)) q->tail = 0;
        q->busy = 1;
        nv_enter(q->name, CX_TASK, 0, work_run, w, 0);
        q->busy = 0;
        q->done++;
        kmfree(w);
        task_yield();
    }
    q->running = 0;
}
int nv_queue_fn(struct os_work_queue *q, void (*fn)(void *), void *arg)
{
    if (!q) q = &nv_q_all;
    if (q->stop || nx.down) return -ENODEV;
    struct witem *w = nv_kzalloc(sizeof *w, "work");
    if (!w) return -ENOMEM;
    if (!q->running) {                                          /* first the task: who hears "failed" frees what fn would use */
        q->running = 1;
        int r = nv_spawn(q->name, q_task, q, 192 * 1024);
        if (r < 0) { q->running = 0; kmfree(w); return r; }
    }
    *w = (struct witem){ 0, fn, arg };
    if (q->tail) ((struct witem *)q->tail)->next = w; else q->head = w;
    q->tail = w;
    return 0;
}
static void run_item(void *d) { rm_execute_work_item(nv_stack(), d); }
NV_STATUS os_queue_work_item(struct os_work_queue *q, void *d)
{
    int r = nv_queue_fn(q, run_item, d);
    return r == -ENOMEM ? NV_ERR_NO_MEMORY : r ? NV_ERR_NOT_READY : NV_OK;
}
static int q_empty(void *a) { struct os_work_queue *q = a; return (!q->head && !q->busy) || nx.down; }
NV_STATUS os_flush_work_queue(struct os_work_queue *q, NvBool unload)
{
    if (!q) q = &nv_q_all;
    if (!nv_may_sleep()) return NV_ERR_ILLEGAL_ACTION;
    q->flushing = unload;
    nv_wait(q_empty, q, 0);
    q->flushing = 0;
    return NV_OK;
}
NvBool os_is_queue_flush_ongoing(struct os_work_queue *q) { return (q ? q : &nv_q_all)->flushing; }

/* ------------------------------------------------------------ timers: one task for the core's short timers and its one-second check */
struct nv_nano_timer { struct nv_nano_timer *next; void *event; void (*fn)(void *); uint64_t at; int armed; };
static struct nv_nano_timer *timers;
static struct { int running, stop, kick; uint64_t fired, late_us; } tm;
static struct nv_nano_timer rc_timer;

static long timer_run(void *a, void *b)
{
    struct nv_nano_timer *t = a;
    (void)b;
    if (t->fn) t->fn(t->event);
    else rm_run_nano_timer_callback(nv_stack(), &nv_card, t->event);
    return 0;
}
static struct nv_nano_timer *next_timer(void)
{
    struct nv_nano_timer *b = 0;
    for (struct nv_nano_timer *t = timers; t; t = t->next) if (t->armed && (!b || t->at < b->at)) b = t;
    return b;
}
static int tm_wake(void *a)
{
    (void)a;
    struct nv_nano_timer *t = next_timer();
    return tm.stop || nx.down || tm.kick || (t && clock_us() >= t->at);
}
static void tm_task(void *a)
{
    (void)a;
    while (!tm.stop && !nx.down) {
        struct nv_nano_timer *t = next_timer();
        uint64_t now = clock_us();
        tm.kick = 0;
        if (t && now >= t->at) {
            t->armed = 0;
            tm.fired++;
            if (now - t->at > tm.late_us) tm.late_us = now - t->at;
            nv_enter("nv-timer", CX_TASK, 0, timer_run, t, 0);
            continue;
        }
        if (!t && !card_runs()) break;
        if (task_io_wait(tm_wake, 0, t ? t->at : now + IDLE_US) == -EAGAIN) task_yield();
    }
    tm.running = 0;
}
static int tm_start(void)               /* from step 9 on it stays, so that arming a timer cannot fail then */
{
    if (tm.running || tm.stop || nx.down) return 0;
    tm.running = 1;
    int r = nv_spawn("nv-timer", tm_task, 0, 128 * 1024);
    if (r < 0) tm.running = 0;
    return r < 0 ? r : 0;
}
static void arm(struct nv_nano_timer *t, uint64_t us)
{
    t->at = clock_us() + us;
    t->armed = 1;
    tm.kick = 1;
    if (tm_start()) NVLOG(KLOG_ERR, "a timer has no task: it comes with the next one");
}
static struct nv_nano_timer *new_timer(void *event, void (*fn)(void *))
{
    struct nv_nano_timer *t = nv_kzalloc(sizeof *t, "timer");
    if (!t) return 0;
    t->event = event;
    t->fn = fn;
    t->next = timers;
    timers = t;
    return t;
}
static void unlink_timer(struct nv_nano_timer *t)
{
    for (struct nv_nano_timer **p = &timers; *p; p = &(*p)->next) if (*p == t) { *p = t->next; break; }
}
struct nv_nano_timer *nv_test_timer(void *event, void (*fn)(void *)) { return new_timer(event, fn); }
void nv_create_nano_timer(nv_state_t *nv, void *event, nv_nano_timer_t **t) { (void)nv; *t = new_timer(event, 0); }
void nv_start_nano_timer(nv_state_t *nv, nv_nano_timer_t *t, NvU64 ns) { (void)nv; if (t) arm(t, (ns + 999) / 1000); }
void nv_cancel_nano_timer(nv_state_t *nv, nv_nano_timer_t *t) { (void)nv; if (t) t->armed = 0; }
void nv_destroy_nano_timer(nv_state_t *nv, nv_nano_timer_t *t)
{
    (void)nv;
    if (!t) return;
    unlink_timer(t);
    kmfree(t);
}

static void rc_run(void *a)
{
    (void)a;
    if (nv_card.rc_timer_enabled && rm_run_rc_callback(nv_stack(), &nv_card) == NV_OK) arm(&rc_timer, 1000000);
}
NvS32 nv_start_rc_timer(nv_state_t *nv)
{
    if (nv->rc_timer_enabled) return -1;
    nv->rc_timer_enabled = 1;
    rc_timer.fn = rc_run;
    unlink_timer(&rc_timer);
    rc_timer.next = timers;
    timers = &rc_timer;
    arm(&rc_timer, 1000000);
    return 0;
}
NvS32 nv_stop_rc_timer(nv_state_t *nv)
{
    if (!nv->rc_timer_enabled) return -1;
    nv->rc_timer_enabled = 0;
    rc_timer.armed = 0;
    return 0;
}

/* ------------------------------------------------------------ the interrupt
 * irq.h calls ack on the main loop, where nothing of NVIDIA's may run: it only wakes our task, which does both halves. */
static struct { int h, running, stop, pending; uint64_t n, handled, other; } iq = { .h = -1 };
static int irq_ack(void *a) { (void)a; iq.pending = 1; iq.n++; return 1; }
static int irq_wake(void *a) { (void)a; return iq.pending || iq.stop || nx.down; }

void (*nv_irq_test)(void);              /* nvdv_test.c: another device in the card's place */
static long irq_top(void *a, void *b)
{
    NvU32 faults = 0, bh = 0;
    (void)b;
    if (nv_irq_test) { nv_irq_test(); return 0; }
    rm_gpu_handle_mmu_faults(nv_stack(), &nv_card, &faults);
    int uvm = nv_uvm_isr();
    int ours = rm_isr(nv_stack(), &nv_card, &bh);
    if (ours || uvm || faults || bh) iq.handled++; else iq.other++;
    *(int *)a = bh ? 2 : faults ? 1 : 0;
    return 0;
}
static long irq_half(void *a, void *b) { (void)a; (void)b; rm_isr_bh(nv_stack(), &nv_card); return 0; }
static void irq_unlocked(void *a) { (void)a; rm_isr_bh_unlocked(nv_stack(), &nv_card); }
static void irq_task(void *a)
{
    (void)a;
    while (!iq.stop && !nx.down) {
        if (!iq.pending) {
            if (task_io_wait(irq_wake, 0, clock_us() + 1000000) == -EAGAIN) task_yield();
            continue;
        }
        iq.pending = 0;
        int more = 0;
        nv_enter("interrupt", CX_ISR, 10, irq_top, &more, 0);
        if (more == 2) nv_enter("interrupt, second half", CX_TASK, 30, irq_half, 0, 0);
        if (more) nv_queue_fn(&nv_q_card, irq_unlocked, 0);
        task_yield();
    }
    iq.running = 0;
}
int nv_irq_start(void)
{
    iq.stop = 0;
    iq.pending = 0;
    /* irq.c looks for CPU 0's interrupt controller at the first request of all, and has no MSI any more when that comes
     * from another CPU (a program's call may) */
    for (int i = 0; i < 200 && smp_cpu_index(); i++) { task_go_cpu0(); task_yield(); }
    if (smp_cpu_index()) return -EAGAIN;
    if (nv_fails("interrupt")) return -ENOMEM;
    if (!nv_is_fake(nx.d) && (iq.h = irq_request(nx.d, irq_ack, 0, "nvidia", nx.self, IRQ_F_NO_INTX)) < 0) return iq.h;
    iq.running = 1;
    int r = tm_start();
    if (!r) r = nv_spawn("nv-irq", irq_task, 0, 192 * 1024);
    if (r < 0) { iq.running = 0; if (iq.h >= 0) irq_free(iq.h); iq.h = -1; return r; }
    return 0;
}
static int irq_gone(void *a) { (void)a; return !iq.running; }
void nv_irq_stop(void)
{
    if (iq.h >= 0) irq_free(iq.h);
    iq.h = -1;
    iq.stop = 1;
    while (iq.running) if (task_io_wait(irq_gone, 0, clock_us() + 1000000) == -EAGAIN) break;
}

static int tasks_gone(void *a) { (void)a; return !tm.running && !nv_q_all.running && !nv_q_card.running; }
void nv_tasks_stop(void)
{
    nv_irq_stop();
    tm.stop = nv_q_all.stop = nv_q_card.stop = 1;
    for (int i = 0; i < 20 && !tasks_gone(0); i++) if (task_io_wait(tasks_gone, 0, clock_us() + 1000000) == -EAGAIN) break;
    if (!tasks_gone(0)) NVLOG(KLOG_ERR, "a task of the driver does not end");
    tm.stop = nv_q_all.stop = nv_q_card.stop = 0;
}

/* one line for the log after a step that takes long */
void nv_ctx_line(void)
{
    NVLOG(KLOG_INFO, "interrupts %llu, %llu the card's, %llu not; the CPU was given away %llu times, %llu sleeps, interrupts let in %llu times; the longest without: %llu us (%s)",
          (unsigned long long)iq.n, (unsigned long long)iq.handled, (unsigned long long)iq.other, (unsigned long long)cs.yields, (unsigned long long)cs.sleeps,
          (unsigned long long)cs.windows, (unsigned long long)cs.longest_us, cs.longest[0] ? cs.longest : "-");
}
void nv_ctx_text(struct ptext *t)
{
    ptext_printf(t, "calls %llu inside %d yields %llu sleeps %llu slept_ms %llu longest_us %llu %s\n", (unsigned long long)cs.in, nv_ctx_leaks(),
                 (unsigned long long)cs.yields, (unsigned long long)cs.sleeps, (unsigned long long)cs.waits_ms, (unsigned long long)cs.longest_us, cs.longest[0] ? cs.longest : "-");
    ptext_printf(t, "yield_back avg_us %llu max_us %llu over_10ms %llu\n", (unsigned long long)(cs.yields ? cs.back_us / cs.yields : 0),
                 (unsigned long long)cs.back_max_us, (unsigned long long)cs.back_10ms);
    ptext_printf(t, "interrupts %llu handled %llu other %llu timers %llu late_us %llu work %llu %llu\n", (unsigned long long)iq.n, (unsigned long long)iq.handled,
                 (unsigned long long)iq.other, (unsigned long long)tm.fired, (unsigned long long)tm.late_us, (unsigned long long)nv_q_all.done, (unsigned long long)nv_q_card.done);
    nv_stack_text(t);
    for (int i = 0; i < NCTX; i++) if (ctx[i].used) ptext_printf(t, "inside %d %s spin %d\n", ctx[i].tid, ctx[i].what, ctx[i].spin);
}
