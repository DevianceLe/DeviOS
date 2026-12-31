/* uentry.c -- the entry area, per-CPU state, running program code
 * (run_user/utrap), the FPU, and the scheduler's run queue.  See uproc.h.
 *
 * THE ENTRY AREA.  A program's page tables hold no kernel mappings except
 * PML4 slot 511, shared with the kernel's tables: the top 2 GiB, where the
 * pages the CPU needs to enter the kernel are mapped a second time at
 * alias = identity - 0x80000000 (al_pdpt below):
 *   - pm.asm's .text.uentry (every interrupt/exception/syscall stub),
 *   - the IDT, the GDT, every CPU's TSS and its IST stacks,
 *   - uentry_cpu[]: one 8 KiB block per CPU, whose first qword is the
 *     syscall stub's scratch slot and whose top is the CPU's entry stack
 *     (TSS.RSP0 while a program runs).
 * uentry_init rewrites the IDT gates, IDTR, GDTR and TR to the aliases, so
 * they work in any address space.
 *
 * RUNNING A PROGRAM.  run_user(pc, t) loads t's FPU state, FS/GS bases and
 * RSP0, saves the kernel context (uctx_enter) and iretq's into the program
 * on its page tables.  Every entry from the program lands in utrap (on the
 * entry stack, already on the kernel's page tables), which copies the
 * registers into t, acknowledges an interrupt, and resumes the saved kernel
 * context: run_user returns the vector (0x100 = syscall).
 *
 * THE RUN QUEUE.  Two FIFOs for the APs, under rq_lock: rq[0],
 * threads that come back from waiting and use little CPU, goes first; rq[1],
 * threads that used up a slice or more than an eighth of a CPU lately.  With
 * no AP idle, a thread for rq[0] takes one from a thread out of rq[1] (an
 * IPI); a thread that waited RQ_AGE_US in rq[1] goes before rq[0], so nothing
 * starves (and it keeps the AP for its slice).  sched.queues=1 (command line): one FIFO, rq[1], as before.  An AP
 * that finds both empty marks itself idle (under the lock)
 * and halts; sched_enqueue wakes one idle AP with an IPI.  Threads an AP hands back to CPU 0 go on the
 * to-CPU-0 list; a kloop poller on CPU 0 wakes their K tasks.
 *
 * THE FPU.  Each thread has an XSAVE (or FXSAVE) area.  A CPU keeps the
 * state of the last thread it ran in its registers (fpu_owner); a thread
 * that leaves a CPU for another one is saved first (fpu_save_here).  On CPU 0
 * the K task saves it as soon as run_user returns: the K task may
 * block in the trap's handling and resume on an AP, so while a K task runs,
 * its thread's state is always in t->fpu (fpu_cpu -1). */
#include "uproc.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "mem.h"
#include "livepatch.h"     /* DV_NOPATCH */

static int rq_one;                          /* sched.queues=1: one run queue, as before */

extern char uentry_text_start[], uentry_text_end[];
extern uint64_t pt_pml4[];
extern uint64_t idt_table[];
extern uint64_t gdt[];
extern uint8_t gdt_desc[];
extern uint8_t idt_desc[];
extern uint8_t tss[];
extern uint64_t sysent_addrs[];
extern volatile uint32_t lapic_eoi_reg;
void sched_tick_stub(void);
int uctx_enter(struct kctx *save, const struct uregs *regs, uint64_t cr3, struct uregs *frame);
void uctx_resume(struct kctx *save, int v) __attribute__((noreturn));
void fpu_xsave(void *area, uint64_t mask);
void fpu_xrstor(void *area, uint64_t mask);
void fpu_fxsave(void *area);
void fpu_fxrstor(void *area);
void cpu_xsetbv(uint32_t reg, uint64_t value);
volatile uint32_t *smp_lapic_base(void);

uint8_t uentry_cpu[SMP_MAX_CPUS][UE_SIZE] __attribute__((aligned(4096)));
struct percpu percpu[SMP_MAX_CPUS];

struct tss64p {
    uint32_t r0;
    uint64_t rsp0, rsp1, rsp2, r1;
    uint64_t ist[7];
    uint64_t r2;
    uint16_t r3, iomap;
} __attribute__((packed));

#define MSR_EFER    0xC0000080u
#define MSR_STAR    0xC0000081u
#define MSR_LSTAR   0xC0000082u
#define MSR_SFMASK  0xC0000084u
#define MSR_FSBASE  0xC0000100u
#define MSR_GSBASE  0xC0000101u

static inline uint64_t rdmsr64(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}
static inline void wrmsr64(uint32_t msr, uint64_t v)
{
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static void cpuid2(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    uint32_t ra, rb, rc, rd;
    __asm__ volatile ("cpuid" : "=a"(ra), "=b"(rb), "=c"(rc), "=d"(rd) : "a"(leaf), "c"(sub));
    *a = ra;
    *b = rb;
    *c = rc;
    *d = rd;
}

/* ------------------------------------------------------------ the alias */
static uint64_t al_pdpt[512] __attribute__((aligned(4096)));
static uint64_t al_pd[512] __attribute__((aligned(4096)));
#define AL_NPT 32
static uint64_t al_pt[AL_NPT][512] __attribute__((aligned(4096)));
static int al_npt;
static kspinlock al_lock = KSPINLOCK_INIT;

/* map [a, a+len) (identity, below 1 GiB) at its alias, read-write */
static void alias_range(uint64_t a, uint64_t len)
{
    uint64_t end = (a + len + 0xFFF) & ~0xFFFull;
    kspin_lock(&al_lock);
    for (a &= ~0xFFFull; a < end; a += 4096) {
        if (a >= 0x40000000ull) {
            kspin_unlock(&al_lock);
            panic("uentry: %llx is above 1 GiB", (unsigned long long)a);
        }
        uint32_t di = (uint32_t)(a >> 21) & 511;
        if (!(al_pd[di] & PTE_P)) {
            if (al_npt >= AL_NPT) {
                kspin_unlock(&al_lock);
                panic("uentry: alias page tables exhausted");
            }
            al_pd[di] = (uint64_t)(uintptr_t)al_pt[al_npt++] | PTE_P | PTE_RW;
        }
        uint64_t *pt = (uint64_t *)(uintptr_t)(al_pd[di] & PTE_ADDR);
        pt[(a >> 12) & 511] = a | PTE_P | PTE_RW;
    }
    kspin_unlock(&al_lock);
}

/* ------------------------------------------------------------ FPU */
static int use_xsave;
static uint64_t xs_mask;
static uint32_t xs_size = 512;

uint32_t fpu_area_size(void) { return xs_size; }

static void cpu_fpu_init(int cpu)
{
    uint64_t cr0, cr4;
    uint32_t a, b, c, d;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(uint64_t)0xC;              /* EM, TS off */
    cr0 |= 0x22;                        /* MP, NE */
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= 0x600;                       /* OSFXSR, OSXMMEXCPT */
    cpuid2(1, 0, &a, &b, &c, &d);
    int xs = (c >> 26) & 1;
    if (xs) cr4 |= 0x40000;             /* OSXSAVE */
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4));
    if (xs) {
        cpuid2(0xD, 0, &a, &b, &c, &d);
        uint64_t m = a & 7;             /* x87, SSE, AVX */
        if ((a & 0xE0) == 0xE0) m |= 0xE0;   /* AVX-512 */
        cpu_xsetbv(0, m);
        cpuid2(0xD, 0, &a, &b, &c, &d);
        if (cpu == 0) {
            use_xsave = 1;
            xs_mask = m;
            xs_size = b < 576 ? 576 : b;
        }
    }
}

static void fpu_save(struct uthread *t)
{
    if (use_xsave) fpu_xsave(t->fpu, xs_mask);
    else fpu_fxsave(t->fpu);
}
static void fpu_restore(struct uthread *t)
{
    if (use_xsave) fpu_xrstor(t->fpu, xs_mask);
    else fpu_fxrstor(t->fpu);
}

void fpu_init_thread(struct uthread *t)
{
    if (t->fpu_cpu >= 0 && t->fpu_cpu < SMP_MAX_CPUS) {
        struct uthread *exp = t;
        __atomic_compare_exchange_n(&percpu[t->fpu_cpu].fpu_owner, &exp, (struct uthread *)0, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    memset(t->fpu, 0, xs_size);
    *(uint16_t *)(t->fpu + 0) = 0x37F;      /* FCW */
    *(uint32_t *)(t->fpu + 24) = 0x1F80;    /* MXCSR */
    t->fpu_cpu = -1;
}

/* t is about to leave the CPU this runs on: put its live state in t->fpu */
void fpu_save_here(struct uthread *t)
{
    int cpu = smp_cpu_index();
    if (t->fpu_cpu < 0) return;
    if (t->fpu_cpu != cpu)
        panic("fpu: thread %d state live on CPU %d, saved from %d", t->tid, t->fpu_cpu, cpu);
    if (percpu[cpu].fpu_owner == t) {
        fpu_save(t);
        percpu[cpu].fpu_owner = 0;
    }
    t->fpu_cpu = -1;
}

void fpu_sanitize(uint8_t *a)
{
    uint32_t mx;
    memcpy(&mx, a + 24, 4);
    mx &= 0xFFFF;
    memcpy(a + 24, &mx, 4);
    if (use_xsave) {
        uint64_t bv;
        memcpy(&bv, a + 512, 8);
        bv &= xs_mask;
        memcpy(a + 512, &bv, 8);
        memset(a + 520, 0, 56);             /* XCOMP_BV and the reserved header bytes */
    }
}


void fpu_copy(struct uthread *dst, struct uthread *src)
{
    fpu_save_here(src);
    memcpy(dst->fpu, src->fpu, xs_size);
    dst->fpu_cpu = -1;
}

static void fpu_load(struct percpu *pc, struct uthread *t)
{
    if (pc->fpu_owner == t) return;
    if (pc->fpu_owner) {
        fpu_save(pc->fpu_owner);
        pc->fpu_owner->fpu_cpu = -1;
    }
    fpu_restore(t);
    t->fpu_cpu = pc->idx;
    pc->fpu_owner = t;
}

/* ------------------------------------------------------------ per CPU */
static uint8_t *cpu_tss(int cpu)
{
    if (!cpu) return tss;
    int slot = (0x40 + (cpu - 1) * 16) / 8;
    uint64_t d0 = gdt[slot], d1 = gdt[slot + 1];
    uint64_t base = ((d0 >> 16) & 0xFFFFFF) | ((d0 >> 56) & 0xFF) << 24 | (d1 & 0xFFFFFFFFull) << 32;
    return (uint8_t *)(uintptr_t)base;
}

/* this CPU's TSS (and its IST stacks) at their aliases, TR reloaded */
static void cpu_tss_alias(int cpu)
{
    uint8_t *t = cpu_tss(cpu);
    struct tss64p *tp = (struct tss64p *)t;
    alias_range((uint64_t)(uintptr_t)t, sizeof *tp);
    for (int k = 0; k < 3; k++) {
        uint64_t top = tp->ist[k];
        if (top && top < 0x40000000ull) {
            alias_range(top - 16384, 16384);
            tp->ist[k] = UALIAS(top);
        }
    }
    int slot = cpu ? (0x40 + (cpu - 1) * 16) / 8 : 0x30 / 8;
    uint64_t base = UALIAS(t), lim = sizeof *tp - 1;
    gdt[slot] = (lim & 0xFFFF) | (base & 0xFFFFFF) << 16 | (uint64_t)0x89 << 40 |
                ((lim >> 16) & 0xF) << 48 | ((base >> 24) & 0xFF) << 56;
    gdt[slot + 1] = base >> 32;
    uint16_t sel = (uint16_t)(slot * 8);
    __asm__ volatile ("ltr %0" : : "r"(sel));
    percpu[cpu].tss = t;
}

static void cpu_load_tables(void)
{
    __asm__ volatile ("lidt (%0)" : : "r"(idt_desc) : "memory");
    __asm__ volatile ("lgdt (%0)" : : "r"(gdt_desc) : "memory");
}

static void cpu_syscall_init(int cpu)
{
    wrmsr64(MSR_EFER, rdmsr64(MSR_EFER) | 1);                    /* SCE */
    wrmsr64(MSR_STAR, (uint64_t)0x18 << 48 | (uint64_t)0x08 << 32);
    wrmsr64(MSR_LSTAR, UALIAS(sysent_addrs[cpu]));
    wrmsr64(MSR_SFMASK, 0x44700);                                 /* TF IF DF NT AC */
}

/* the LAPIC timer for scheduling slices (10 ms), calibrated on the TSC */
#define L_LVT_TIMER 0x320
#define L_TMR_INIT  0x380
#define L_TMR_CUR   0x390
#define L_TMR_DIV   0x3E0
static void tick_calibrate(struct percpu *pc)
{
    volatile uint32_t *L = smp_lapic_base();
    if (!L) return;
    L[L_TMR_DIV / 4] = 0x3;
    L[L_LVT_TIMER / 4] = UV_TICK | 0x10000;
    L[L_TMR_INIT / 4] = 0xFFFFFFFFu;
    uint64_t t0 = clock_us();
    while (clock_us() - t0 < 5000) __asm__ volatile ("pause");
    uint32_t used = 0xFFFFFFFFu - L[L_TMR_CUR / 4];
    L[L_TMR_INIT / 4] = 0;
    pc->tick_init = (uint64_t)used * 2;
}
static void tick_start(struct percpu *pc)
{
    volatile uint32_t *L = smp_lapic_base();
    if (!L || !pc->tick_init) return;
    L[L_TMR_DIV / 4] = 0x3;
    L[L_LVT_TIMER / 4] = UV_TICK | 0x20000;     /* periodic */
    L[L_TMR_INIT / 4] = (uint32_t)pc->tick_init;
}
static void tick_stop(void)
{
    volatile uint32_t *L = smp_lapic_base();
    if (!L) return;
    L[L_TMR_INIT / 4] = 0;
    L[L_LVT_TIMER / 4] = UV_TICK | 0x10000;
}

static int kpoll(void *arg);
void sched_drain_tocpu0(void);
static int uentry_ready;

void uentry_init(void)
{
    al_pdpt[510] = (uint64_t)(uintptr_t)al_pd | PTE_P | PTE_RW;
    alias_range((uint64_t)(uintptr_t)uentry_text_start,
                (uint64_t)(uintptr_t)uentry_text_end - (uint64_t)(uintptr_t)uentry_text_start);
    alias_range((uint64_t)(uintptr_t)idt_table, 4096);
    uint16_t glim;
    memcpy(&glim, gdt_desc, 2);
    alias_range((uint64_t)(uintptr_t)gdt, (uint64_t)glim + 1);
    alias_range((uint64_t)(uintptr_t)uentry_cpu, sizeof uentry_cpu);
    pt_pml4[511] = (uint64_t)(uintptr_t)al_pdpt | PTE_P | PTE_RW;
    __asm__ volatile ("mov %%cr3, %%rax\n\tmov %%rax, %%cr3" : : : "rax", "memory");

    /* every gate into the entry section now points at the alias */
    uint64_t lo = (uint64_t)(uintptr_t)uentry_text_start, hi = (uint64_t)(uintptr_t)uentry_text_end;
    for (int v = 0; v < 256; v++) {
        uint64_t g0 = idt_table[v * 2], g1 = idt_table[v * 2 + 1];
        if (!(g0 & ((uint64_t)1 << 47))) continue;              /* not present */
        uint64_t addr = (g0 & 0xFFFF) | ((g0 >> 48) & 0xFFFF) << 16 | (g1 & 0xFFFFFFFFull) << 32;
        if (addr < lo || addr >= hi) {
            if (v != 0x42) klog(KLOG_WARN, "uentry: gate %#x at %llx is outside the entry area", v,
                                (unsigned long long)addr);
            continue;
        }
        addr = UALIAS(addr);
        idt_table[v * 2] = (g0 & 0x0000FFFFFFFF0000ull) | (addr & 0xFFFF) | ((addr >> 16) & 0xFFFF) << 48;
        idt_table[v * 2 + 1] = addr >> 32;
    }
    {
        uint64_t addr = UALIAS(sched_tick_stub);
        idt_table[0x42 * 2] = (addr & 0xFFFF) | (uint64_t)0x08 << 16 | (uint64_t)0x8E << 40 |
                              ((addr >> 16) & 0xFFFF) << 48;
        idt_table[0x42 * 2 + 1] = addr >> 32;
    }
    uint64_t b = UALIAS(idt_table);
    memcpy(idt_desc + 2, &b, 8);
    b = UALIAS(gdt);
    memcpy(gdt_desc + 2, &b, 8);
    cpu_load_tables();
    percpu[0].idx = 0;
    cpu_tss_alias(0);
    cpu_syscall_init(0);
    cpu_fpu_init(0);
    kloop_add("uproc", kpoll, 0);
    rq_one = kcmdline_int("sched.queues", 2) == 1;
    if (rq_one) klog(KLOG_NOTICE, "sched: one run queue (sched.queues=1)");
    uentry_ready = 1;
    klog(KLOG_INFO, "uentry: entry area at %llx (%u KiB of stubs), syscall/sysret MSRs set, %s %u bytes",
         (unsigned long long)UALIAS(uentry_text_start), (unsigned)((hi - lo) >> 10),
         use_xsave ? "XSAVE" : "FXSAVE", xs_size);
}

void uentry_cpu_init(int cpu)
{
    if (!uentry_ready || cpu <= 0 || cpu >= SMP_MAX_CPUS) return;
    struct percpu *pc = &percpu[cpu];
    pc->idx = cpu;
    cpu_load_tables();
    cpu_tss_alias(cpu);
    cpu_syscall_init(cpu);
    cpu_fpu_init(cpu);
    tick_calibrate(pc);
}

/* ------------------------------------------------------------ running */
static void tss_rsp0(struct percpu *pc, uint64_t v)
{
    ((struct tss64p *)pc->tss)->rsp0 = v;
}

DV_NOPATCH(run_user);
int run_user(struct percpu *pc, struct uthread *t)
{
    if (t->regs.rip >= USER_TOP || t->regs.rsp >= USER_TOP) {
        t->regs.vec = 13;                   /* a non-canonical return would #GP in the kernel */
        t->regs.err = 0;
        return 13;
    }
    pc->cur = t;
    tss_rsp0(pc, UALIAS(&uentry_cpu[pc->idx][UE_SIZE]));
    fpu_load(pc, t);
    wrmsr64(MSR_FSBASE, t->fsbase);
    wrmsr64(MSR_GSBASE, t->gsbase);
    t->regs.cs = UCODE64_SEL;
    t->regs.ss = UDATA_SEL;
    t->regs.rflags = (t->regs.rflags & 0x250DD5) | 0x202;
    struct uregs *frame = (struct uregs *)(uintptr_t)&uentry_cpu[pc->idx][UE_SIZE - sizeof(struct uregs)];
    uint64_t t0 = clock_us();
    pc->user_mm = t->up->mm;
    int v = uctx_enter(&pc->kctx, &t->regs, (uint64_t)(uintptr_t)t->up->mm->pml4, frame);
    uint64_t dt = clock_us() - t0;
    pc->user_us += dt;
    t->user_us += dt;
    return v;
}

__attribute__((noreturn)) void utrap(struct uregs *r);
void utrap(struct uregs *r)
{
    uint64_t off = (uint64_t)(uintptr_t)r - (uint64_t)(uintptr_t)uentry_cpu;
    int cpu = (int)(off / UE_SIZE);
    struct percpu *pc = &percpu[cpu];
    struct uthread *t = pc->cur;
    pc->user_mm = 0;
    pc->entries++;
    memcpy(&t->regs, r, sizeof *r);
    uint64_t v = r->vec;
    if (v == 14) {
        uint64_t cr2;
        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
        t->cr2 = cr2;
    } else if (v == 0x20) {
        outb(0x20, 0x20);
    } else if (v == 0x28) {
        outb(0xA0, 0x20);
        outb(0x20, 0x20);
    } else if (v >= 0x40 && v <= 0x42) {
        *(volatile uint32_t *)(uintptr_t)lapic_eoi_reg = 0;
    }
    uctx_resume(&pc->kctx, (int)v);
}

/* ------------------------------------------------------------ run queue */
static kspinlock rq_lock = KSPINLOCK_INIT;
static struct uthread *rq_head[2], *rq_tail[2];
#define RQ_AGE_US   50000
#define RQ_DEBT_US  10000                   /* time on the APs over an eighth of the time gone by: more is rq[1]'s */
static struct { int tid; uint64_t at, debt; } rq_use[256];         /* by tid (rq_lock) */
static volatile int run_lo[SMP_MAX_CPUS], run_yield[SMP_MAX_CPUS]; /* an AP runs a thread of rq[1]; it is asked to leave it */
static kspinlock tc_lock = KSPINLOCK_INIT;
static struct uthread *tc_head;
static volatile int nsched;

int sched_ap_count(void) { return nsched; }

/* discord-perf: which idle AP gets the next piece of work.  The lowest number first put it on CPU 1, and on the test
 * laptop's Ryzen CPU 1 is the second thread of CPU 0's own core: CPU 0 (the main loop, with the kernel's lock) at 95% and
 * CPU 1 at 82% shared one core while CPUs 4-7 (two cores) slept, so the lock's holder ran slower for everybody.  Now: the
 * lowest AP whose core has nothing else to do and is not CPU 0's; then the lowest not on CPU 0's core; then the lowest.
 * So the cores fill one by one (on the test laptop 2, 4, 6, then 3, 5, 7, then 1), and a thread that comes back mostly
 * finds its CPU again. smp_cpu_core (smp.c) knows the cores from the APIC ids; without that each CPU counts as a core of
 * its own. */
int smp_cpu_core(int cpu);
static int ap_free(int c) { return percpu[c].sched && !percpu[c].away && percpu[c].idle; }
static int pick_idle_ap(void)
{
    int n = smp_cpus(), best = -1, best_cls = 3, c0 = smp_cpu_core(0);
    for (int c = 1; c < n && best_cls; c++) {
        if (!ap_free(c)) continue;
        int core = smp_cpu_core(c), cls = 0;
        if (core == c0) cls = 2;
        else for (int s = 1; s < n; s++) if (s != c && smp_cpu_core(s) == core && !ap_free(s)) { cls = 1; break; }
        if (cls < best_cls) { best = c; best_cls = cls; }
    }
    return best;
}

static int wake_idle_ap(void)
{
    int c = pick_idle_ap();
    if (c <= 0) return 0;
    percpu[c].idle = 0;
    smp_ipi(c, UV_IPI);
    return 1;
}

/* no AP is idle: one that runs a thread of rq[1] takes the thread now in rq[0] (rq_lock) */
static void rq_preempt(void)
{
    int n = smp_cpus();
    for (int c = 1; c < n; c++)
        if (percpu[c].sched && !percpu[c].away && run_lo[c]) {
            run_lo[c] = 0;
            run_yield[c] = 1;
            smp_ipi(c, UV_IPI);
            return;
        }
}

/* thread tid had an AP for us: has it had more than its eighth lately? (rq_lock) */
static int rq_busy(int tid, uint64_t us)
{
    int i = tid & 255;
    uint64_t now = clock_us(), free = (now - rq_use[i].at) / 8;
    if (rq_use[i].tid != tid) { rq_use[i].tid = tid; rq_use[i].debt = 0; }
    rq_use[i].debt = rq_use[i].debt <= free ? 0 : rq_use[i].debt - free;
    rq_use[i].debt = KMIN(rq_use[i].debt + us, 2ull * RQ_DEBT_US);
    rq_use[i].at = now;
    return rq_use[i].debt > RQ_DEBT_US;
}

void sched_to_cpu0(struct uthread *t);

/* kernel tasks' time on an AP (task.c), shown as its sys time */
void sched_cpu_add_sys(int cpu, uint64_t us)
{
    if (cpu > 0 && cpu < SMP_MAX_CPUS) percpu[cpu].sys_us += us;
}

/* an AP halted with no thread to run (task.c offers it a kernel task), -1 */
int sched_idle_ap(void)
{
    return pick_idle_ap();          /* discord-perf: see there */
}

/* p1-cpu0: an AP that waits for the kernel's lock for a task CPU 0 offered it: has a program thread been queued for it
 * meanwhile (wake_idle_ap took it for one)?  Then it goes back to its threads (task.c's bkl_lock_ap) */
int sched_ap_wanted(int cpu)
{
    return cpu > 0 && cpu < SMP_MAX_CPUS && percpu[cpu].sched && !percpu[cpu].idle;
}

static void rq_add(struct uthread *t, int lo)      /* lo: its slice is used up, or it was made to leave */
{
    t->where = T_AP;
    t->rq_next = 0;
    kspin_lock(&rq_lock);
    if (!nsched) {                          /* no AP takes programs (any more) */
        kspin_unlock(&rq_lock);
        sched_to_cpu0(t);
        return;
    }
    t->slice_us = clock_us();               /* since when it waits */
    lo |= rq_one || rq_busy(t->tid, 0);
    if (rq_tail[lo]) rq_tail[lo]->rq_next = t; else rq_head[lo] = t;
    rq_tail[lo] = t;
    if (!wake_idle_ap() && !lo) rq_preempt();
    kspin_unlock(&rq_lock);
}

void sched_enqueue(struct uthread *t) { rq_add(t, 0); }

/* smp.c: this AP starts (1) or ends (0) a smp_spawn_ap job that may run
 * for ever (the watchdog): it takes no program threads meanwhile; with no
 * AP left, the queued threads go back to CPU 0 */
void sched_ap_away(int cpu, int away)
{
    struct percpu *pc = &percpu[cpu];
    kspin_lock(&rq_lock);
    if (away && !pc->away) {
        pc->away = 1;
        if (pc->sched) nsched--;
    } else if (!away && pc->away) {
        pc->away = 0;
        if (pc->sched) nsched++;
    }
    struct uthread *l = 0;
    if (!nsched) {
        if (rq_tail[0]) rq_tail[0]->rq_next = rq_head[1];
        l = rq_head[0] ? rq_head[0] : rq_head[1];
        rq_head[0] = rq_head[1] = rq_tail[0] = rq_tail[1] = 0;
    }
    kspin_unlock(&rq_lock);
    while (l) {
        struct uthread *n = l->rq_next;
        sched_to_cpu0(l);
        l = n;
    }
}

static void rq_push_front(struct uthread *t)
{
    kspin_lock(&rq_lock);
    t->rq_next = rq_head[0];
    rq_head[0] = t;
    if (!rq_tail[0]) rq_tail[0] = t;
    kspin_unlock(&rq_lock);
}

static struct uthread *rq_pop(struct percpu *pc, int tid, uint64_t us)   /* tid: who had this AP before, for us */
{
    kspin_lock(&rq_lock);
    if (tid) (void)rq_busy(tid, us);
    int aged = rq_head[1] && clock_us() - rq_head[1]->slice_us >= RQ_AGE_US;
    int lo = rq_head[1] && (!rq_head[0] || aged);
    struct uthread *t = rq_head[lo];
    run_lo[pc->idx] = t && lo && !aged;
    run_yield[pc->idx] = 0;
    if (t) {
        rq_head[lo] = t->rq_next;
        if (!rq_head[lo]) rq_tail[lo] = 0;
        t->rq_next = 0;
        pc->idle = 0;
    } else {
        pc->idle = 1;
    }
    kspin_unlock(&rq_lock);
    return t;
}

static int rq_waiting(void) { return rq_head[0] || rq_head[1]; }

int task_bkl_owner(void);                   /* task.c */
void sched_to_cpu0(struct uthread *t)
{
    kspin_lock(&tc_lock);
    t->where = T_TOCPU0;
    t->rq_next = tc_head;
    tc_head = t;
    kspin_unlock(&tc_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (task_bkl_owner() <= 0) smp_ipi(0, UV_IPI);   /* an AP holding the kernel lock drains it */
}

/* CPU 0: threads the APs handed back -> wake their K tasks */
/* the main loop's passes (kloop_step calls every poller once a pass): the
 * longest gap shows how long the desktop could not draw (/proc/cpustat) */
static uint64_t lp_last, lp_n, lp_max, lp_slow, lp_vslow;
void sched_loop_stats(uint64_t *n, uint64_t *max_us, uint64_t *over33, uint64_t *over100)
{
    *n = lp_n; *max_us = lp_max; *over33 = lp_slow; *over100 = lp_vslow;
    lp_n = lp_max = lp_slow = lp_vslow = 0;
}

static int kpoll(void *arg)
{
    (void)arg;
    uint64_t now = clock_us();
    if (lp_last) {
        uint64_t g = now - lp_last;
        if (g > lp_max) lp_max = g;
        lp_slow += g > 33000;
        lp_vslow += g > 100000;
    }
    lp_last = now;
    lp_n++;
    sched_drain_tocpu0();
    return 0;
}

/* the threads the APs handed to the kernel -> wake their K tasks (whoever
 * holds the kernel lock: CPU 0's kpoll, or an AP before it lets go) */
int sched_tocpu0_pending(void) { return tc_head != 0; }
void sched_drain_tocpu0(void)
{
    if (!tc_head) return;
    kspin_lock(&tc_lock);
    struct uthread *l = tc_head;
    tc_head = 0;
    kspin_unlock(&tc_lock);
    while (l) {
        struct uthread *n = l->rq_next;
        l->rq_next = 0;
        l->where = T_CPU0;
        waitq_wake_all(&l->kwq);
        l = n;
    }
}

void sched_kick(struct uthread *t)
{
    t->kick = 1;
    if (ux_unpark_kick(t)) return;              /* parked in a futex wait: off to CPU 0 */
    int n = smp_cpus();
    for (int c = 1; c < n; c++)
        if (percpu[c].cur == t && percpu[c].user_mm) smp_ipi(c, UV_IPI);
}

void tlb_shootdown(struct mm *mm)
{
    int me = smp_cpu_index(), n = smp_cpus();
    uint32_t seen[SMP_MAX_CPUS];
    uint32_t want = 0;
    for (int c = 0; c < n; c++) {
        if (c == me || percpu[c].user_mm != mm) continue;
        seen[c] = percpu[c].entries;
        want |= 1u << c;
        smp_ipi(c, UV_IPI);
    }
    while (want) {
        for (int c = 0; c < n; c++)
            if ((want & (1u << c)) && (percpu[c].user_mm != mm || percpu[c].entries != seen[c]))
                want &= ~(1u << c);
        __asm__ volatile ("pause");
    }
}

int sched_cpu_stats(int cpu, uint64_t *user_us, uint64_t *sys_us, uint64_t *idle_us)
{
    if (cpu < 0 || cpu >= smp_cpus()) return -1;
    *user_us = percpu[cpu].user_us;
    *sys_us = percpu[cpu].sys_us;
    *idle_us = percpu[cpu].idle_us;
    return 0;
}

/* ------------------------------------------------------------ the APs */
static int needs_cpu0(struct uthread *t)
{
    if (t->kick || t->up->exiting || t->dead) return 1;
    uint64_t pend = t->sigpend | (uint64_t)*proc_sigpend_ptr(t->p) >> 1;   /* proc.c: bit s; Linux: bit s-1 */
    return (pend & ~t->sigmask) != 0;
}

int task_run_here(int tid, void (*prep)(void *), void *arg);   /* task.c */
static void k_take(void *a) { ((struct uthread *)a)->where = T_CPU0; }   /* K owns it now (kernel lock held) */

/* Run t on this AP until it has to leave (CPU 0's help, a fault, a slice
 * with others waiting, a job for this CPU).  job(): 1 when smp.c has work
 * for this CPU. */
static void ap_run_thread(struct percpu *pc, struct uthread *t, int (*job)(int cpu))
{
    tick_start(pc);
    t->pending = -1;                        /* -1: CPU 0 checks signals and runs it */
    for (;;) {
        if (needs_cpu0(t)) break;
        int v = run_user(pc, t);
        uint64_t k0 = clock_us();
        t->pending = v;                     /* what CPU 0 has to finish, if it leaves */
        if (v == UV_SYSCALL) {
            int ok = ux_fast_syscall(pc, t);
            pc->sys_us += clock_us() - k0;
            if (ok == 2) {                      /* parked (its FPU state is saved): a wake re-queues it */
                t->pending = -1;
                tick_stop();
                return;
            }
            if (ok) { t->pending = -1; continue; }
            break;
        }
        if (v == 14) {
            int r = vm_fault(t->up->mm, t->cr2, (uint32_t)t->regs.err, 0);
            pc->sys_us += clock_us() - k0;
            if (r == 0) { t->pending = -1; continue; }
            break;                          /* CPU 0 retries it, may wait or swap in */
        }
        t->pending = -1;
        if (v == UV_TICK) {
            if (job(pc->idx)) {                 /* the watchdog's CPU: its check is due */
                tick_stop();
                fpu_save_here(t);
                t->where = T_AP;
                rq_push_front(t);
                return;
            }
            if (rq_waiting()) {
                tick_stop();
                fpu_save_here(t);
                rq_add(t, 1);
                return;
            }
            run_lo[pc->idx] = 1;                /* a whole slice: it leaves for a thread that woke */
            continue;
        }
        if (v == UV_IPI || v == UV_WDTIMER || v == 0x20 || v == 0x28) {
            if (job(pc->idx)) {
                tick_stop();
                fpu_save_here(t);
                t->where = T_AP;
                rq_push_front(t);
                return;
            }
            if (run_yield[pc->idx]) {           /* a thread woke that goes first */
                run_yield[pc->idx] = 0;
                if (rq_head[0]) {
                    tick_stop();
                    fpu_save_here(t);
                    rq_add(t, 1);
                    return;
                }
                run_lo[pc->idx] = 1;
            }
            continue;
        }
        t->pending = v;
        break;                              /* a fault, int 0x80: CPU 0 decides */
    }
    tick_stop();
    run_lo[pc->idx] = 0;
    fpu_save_here(t);
    if (task_run_here(t->ktid, k_take, t)) return;   /* its K task, here (smp.tasks=1) */
    sched_to_cpu0(t);
}

/* ap_main's loop calls this when it has no job: run program threads until
 * the queue is empty (0: nothing to do, the caller halts; the CPU is marked
 * idle) or job() says there is work (1). */
DV_NOPATCH(sched_ap_run);
int sched_ap_run(int cpu, int (*job)(int cpu))
{
    struct percpu *pc = &percpu[cpu];
    uint64_t t0 = 0;
    if (!uentry_ready || !pc->tick_init) return 0;
    if (!pc->sched) {
        kspin_lock(&rq_lock);
        pc->sched = 1;
        if (!pc->away) nsched++;
        kspin_unlock(&rq_lock);
    }
    for (int tid = 0;;) {
        if (job(cpu)) return 1;
        struct uthread *t = rq_pop(pc, tid, clock_us() - t0);
        if (!t) return 0;
        tid = t->tid;                           /* t may be gone after its run */
        t0 = clock_us();
        ap_run_thread(pc, t, job);
    }
}

/* accounting of the halt in ap_main */
void sched_ap_idle_time(int cpu, uint64_t us)
{
    if (cpu > 0 && cpu < SMP_MAX_CPUS) percpu[cpu].idle_us += us;
}
