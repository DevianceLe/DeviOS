// SPDX-License-Identifier: GPL-2.0
/* Follows Linux's arch/x86/kvm/lapic.c: Copyright (C) 2006 Qumranet, Inc., 2007 Novell, 2007 Intel, 2009 Red Hat, Inc.; based on Xen 3.1 code, (c) 2004 Intel Corporation. */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* kvm_lapic.c -- every virtual processor's interrupt controller (local APIC and its timer) inside kvm.ko, and how
 * interrupts get there: MSIs, GSI routes, eventfds.  Included by kvm_mod.c.
 *
 * QEMU 11 does not run a machine with KVM without it ("KVM does not support userspace APIC").  This is Linux's "split"
 * form: QEMU keeps the IOAPIC, the 8259s and the 8254 (kernel-irqchip=split) and hands their interrupts over as MSIs.
 * What a program sees follows Linux's Documentation/virt/kvm/api.rst; the register rules are Intel's manual (volume 3,
 * chapter 12) as arch/x86/kvm/lapic.c (GPL-2.0) applies them.  No code is copied.
 *
 * WHO WRITES WHAT.  The registers belong to the virtual processor's own thread (in a session, or an ioctl that claimed
 * it), except IRR and TMR: anybody sets bits there (lapic_accept, atomic), then sees to it that the owner looks:
 *   - it is in the guest: an IPI ends that (in_guest is set before IRR is looked at for the last time);
 *   - it sleeps in HLT: linux.ko's list of parked threads gives it back to the processors (ux_unpark_halt);
 *   - it is in the program: it looks when it comes back.
 * INIT, start-up and NMI requests come the same way, as bits in l->req.
 *
 * THE TIMER is a time (clock_ns) that is compared before every entry.  While the guest runs, the kernel's own processor
 * timer is set to it if its next tick is later (lapic_arm); while it sleeps, the parked thread has it as its deadline. */

#define LA_ID    0x20
#define LA_VER   0x30
#define LA_TPR   0x80
#define LA_PPR   0xA0
#define LA_EOI   0xB0
#define LA_LDR   0xD0
#define LA_DFR   0xE0
#define LA_SVR   0xF0
#define LA_ISR   0x100
#define LA_TMR   0x180
#define LA_IRR   0x200
#define LA_ESR   0x280
#define LA_ICR   0x300
#define LA_ICR2  0x310
#define LA_LVTT  0x320
#define LA_LVTTH 0x330
#define LA_LVTPC 0x340
#define LA_LVT0  0x350
#define LA_LVT1  0x360
#define LA_LVTE  0x370
#define LA_TMICT 0x380
#define LA_TMCCT 0x390
#define LA_TDCR  0x3E0

#define LR_NMI   1u
#define LR_INIT  2u
#define LR_SIPI  4u

struct lapic {
    uint32_t reg[256];                       /* as KVM_GET_LAPIC gives them: register at byte N is reg[N / 4] */
    volatile uint32_t req;                   /* LR_* */
    volatile uint32_t sipi;                  /* the start-up address / 4096 */
    volatile int in_guest;
    uint64_t timer, period;                  /* clock_ns when it is due (0: not running), and again every so many */
    uint64_t tscdl;
    int armed;                               /* the kernel's processor timer was set for it */
    int eoi_exit;                            /* the vector + 1 that the program's IOAPIC waits to hear of */
};
#define LA(l, off) ((l)->reg[(off) / 4])
#define lapic_of(v) ((struct lapic *)(v)->lapic)

struct gsi_route { uint32_t gsi; uint32_t lo, hi, data; };
#define KVM_NROUTE 1024
#define KVM_NIRQFD 128
struct irqfd { struct pfile *f; void *obj; uint32_t gsi; };
struct kvm_irqs {                            /* vm->irqs */
    kspinlock lock;
    int n;
    struct gsi_route r[KVM_NROUTE];
    struct irqfd fd[KVM_NIRQFD];
};

static uint8_t host_apic_known[SMP_MAX_CPUS];
static uint8_t host_apic[SMP_MAX_CPUS];      /* the APIC id of each of our processors (it says so itself) */
static int  (*ux_park_halt)(struct uthread *t, uint64_t deadline_ns, int (*ready)(void *), void *arg);
static void (*ux_unpark_halt)(struct uthread *t);

volatile uint32_t *smp_lapic_base(void);
static volatile uint32_t *host_lapic(void) { return smp_lapic_base(); }

static void lapic_kick(struct kvm_vcpu *v)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int c = __atomic_load_n(&lapic_of(v)->in_guest, __ATOMIC_SEQ_CST);
    if (c) {
        volatile uint32_t *L = host_lapic();
        if (c - 1 == smp_cpu_index() || !L) return;
        for (int i = 0; i < 100000 && (L[0x300 / 4] & 0x1000); i++) __asm__ volatile ("pause");
        L[0x310 / 4] = (uint32_t)host_apic[c - 1] << 24;
        L[0x300 / 4] = 0x4000 | UV_IPI;
    } else if (v->halted && v->t && ux_unpark_halt) ux_unpark_halt(v->t);
}

/* ------------------------------------------------------------ vectors */
static int vec_top(const uint32_t *w)        /* the highest bit of 256, -1 */
{
    for (int i = 7; i >= 0; i--) {
        uint32_t x = __atomic_load_n(&w[i * 4], __ATOMIC_ACQUIRE);
        if (x) return i * 32 + 31 - __builtin_clz(x);
    }
    return -1;
}
static void vec_set(uint32_t *w, int n) { __atomic_or_fetch(&w[(n >> 5) * 4], 1u << (n & 31), __ATOMIC_SEQ_CST); }
static void vec_clear(uint32_t *w, int n) { __atomic_and_fetch(&w[(n >> 5) * 4], ~(1u << (n & 31)), __ATOMIC_SEQ_CST); }
static int vec_test(const uint32_t *w, int n) { return (w[(n >> 5) * 4] >> (n & 31)) & 1; }

static int lapic_x2(struct kvm_vcpu *v) { return (v->apic_base & 0xC00) == 0xC00; }
static int lapic_hw_on(struct kvm_vcpu *v) { return (v->apic_base & 0x800) != 0; }
static int lapic_on(struct kvm_vcpu *v) { return lapic_hw_on(v) && (LA(lapic_of(v), LA_SVR) & 0x100); }

static int lapic_ppr(struct kvm_vcpu *v)
{
    struct lapic *l = lapic_of(v);
    int tpr = (int)LA(l, LA_TPR) & 0xFF, isr = vec_top(&LA(l, LA_ISR));
    int p = isr >= 0 && (isr & 0xF0) > (tpr & 0xF0) ? isr & 0xF0 : tpr;
    LA(l, LA_PPR) = (uint32_t)p;
    return p;
}
/* the vector that the processor would take now, -1 */
static int lapic_next(struct kvm_vcpu *v)
{
    if (!lapic_on(v)) return -1;
    int n = vec_top(&LA(lapic_of(v), LA_IRR));
    return n >= 0 && (n & 0xF0) > (lapic_ppr(v) & 0xF0) ? n : -1;
}
static void lapic_take(struct kvm_vcpu *v, int n)
{
    vec_clear(&LA(lapic_of(v), LA_IRR), n);
    vec_set(&LA(lapic_of(v), LA_ISR), n);
}

static void lapic_eoi(struct kvm_vcpu *v)
{
    struct lapic *l = lapic_of(v);
    int n = vec_top(&LA(l, LA_ISR));
    if (n < 0) return;
    vec_clear(&LA(l, LA_ISR), n);
    if (vec_test(&LA(l, LA_TMR), n)) l->eoi_exit = n + 1;
}

/* the 8259's interrupt line comes through as it is */
static int lapic_extint(struct kvm_vcpu *v)
{
    uint32_t t = LA(lapic_of(v), LA_LVT0);
    return !lapic_hw_on(v) || (!(t & 0x10000) && (t & 0x700) == 0x700);
}

/* ------------------------------------------------------------ messages */
/* any processor, any task */
static void lapic_accept(struct kvm_vcpu *v, int mode, int vec, int level)
{
    struct lapic *l = lapic_of(v);
    switch (mode) {
    case 0: case 1:                          /* fixed, lowest priority */
        if (!lapic_on(v) || vec < 16) return;
        if (level) vec_set(&LA(l, LA_TMR), vec);
        else if (vec_test(&LA(l, LA_TMR), vec)) vec_clear(&LA(l, LA_TMR), vec);
        vec_set(&LA(l, LA_IRR), vec);
        break;
    case 4: __atomic_or_fetch(&l->req, LR_NMI, __ATOMIC_SEQ_CST); break;
    case 5: __atomic_or_fetch(&l->req, LR_INIT, __ATOMIC_SEQ_CST); break;
    case 6:
        l->sipi = (uint32_t)vec;
        __atomic_or_fetch(&l->req, LR_SIPI, __ATOMIC_SEQ_CST);
        break;
    default: return;                         /* SMI, ExtINT */
    }
    lapic_kick(v);
}

static uint32_t lapic_id(struct kvm_vcpu *v) { return lapic_x2(v) ? (uint32_t)v->id : LA(lapic_of(v), LA_ID) >> 24; }

static int lapic_match(struct kvm_vcpu *v, uint32_t dest, int logical)
{
    struct lapic *l = lapic_of(v);
    if (!lapic_hw_on(v)) return 0;
    int x2 = lapic_x2(v);
    if (dest == (x2 ? 0xFFFFFFFFu : 0xFFu) || (x2 && dest == 0xFF && !logical)) return 1;
    if (!logical) return lapic_id(v) == dest;
    uint32_t ldr = LA(l, LA_LDR);
    if (x2) return (ldr >> 16) == (dest >> 16) && (ldr & dest & 0xFFFF);
    ldr >>= 24;
    if ((LA(l, LA_DFR) >> 28) == 0xF) return (ldr & dest) != 0;
    return (ldr >> 4) == (dest >> 4) && (ldr & dest & 15);
}

/* self: the sender (shorthands), or 0.  How many got it */
static int lapic_send(struct kvm_vm *vm, struct kvm_vcpu *self, uint32_t dest, int logical, int shorthand, int mode, int vec, int level)
{
    int n = 0;
    struct kvm_vcpu *low = 0;
    for (int i = 0; i < vm->nvcpus; i++) {
        struct kvm_vcpu *v = vm->vcpu[i];
        if (!v || !v->lapic) continue;
        int hit = shorthand == 1 ? v == self : shorthand == 2 ? 1 : shorthand == 3 ? v != self : lapic_match(v, dest, logical);
        if (!hit) continue;
        n++;
        if (mode == 1) {                     /* one of them: who sleeps, else whose turn it is */
            if (lapic_on(v) && (!low || (v->halted && !low->halted) || (v->halted == low->halted && ((i ^ vec) & 3) == 0))) low = v;
        } else lapic_accept(v, mode, vec, level);
    }
    if (low) lapic_accept(low, 0, vec, level);
    return n;
}

static int kvm_msi(struct kvm_vm *vm, uint32_t lo, uint32_t hi, uint32_t data)
{
    /* (QEMU's KVM_SIGNAL_MSI has the offset from 0xFEE00000 only, a route the whole address: Linux looks at neither) */
    uint32_t dest = ((lo >> 12) & 0xFF) | (hi & 0xFFFFFF00u);
    int logical = (lo >> 2) & 1, mode = (int)(data >> 8) & 7;
    if (dest == 0xFF && !logical) return lapic_send(vm, 0, 0, 0, 2, mode, (int)data & 0xFF, (data >> 15) & 1);
    return lapic_send(vm, 0, dest, logical, 0, mode, (int)data & 0xFF, (data >> 15) & 1);
}

static int kvm_gsi(struct kvm_vm *vm, uint32_t gsi, int level)
{
    struct kvm_irqs *q = vm->irqs;
    struct gsi_route r = { 0, 0, 0, 0 };
    int have = 0;
    if (!q || !level) return 0;
    kspin_lock(&q->lock);
    for (int i = 0; i < q->n; i++) if (q->r[i].gsi == gsi) { r = q->r[i]; have = 1; break; }
    kspin_unlock(&q->lock);
    return have && (r.lo | r.data) ? kvm_msi(vm, r.lo, r.hi, r.data) : 0;
}

/* ------------------------------------------------------------ the timer */
static uint32_t lapic_div(struct lapic *l)
{
    uint32_t d = LA(l, LA_TDCR);
    d = ((d & 3) | ((d >> 1) & 4)) + 1;
    return 1u << (d & 7);
}
static void lapic_timer_start(struct kvm_vcpu *v)      /* TMICT counts nanoseconds, divided */
{
    struct lapic *l = lapic_of(v);
    uint64_t ns = (uint64_t)LA(l, LA_TMICT) * lapic_div(l);
    int periodic = (LA(l, LA_LVTT) & 0x60000) == 0x20000;
    if ((LA(l, LA_LVTT) & 0x60000) == 0x40000) return;
    if (periodic && ns && ns < 100000) ns = 100000;    /* no guest gets the processor for itself with it */
    l->timer = ns ? clock_ns() + ns : 0;
    l->period = periodic ? ns : 0;
}
static void lapic_tscdl(struct kvm_vcpu *v, uint64_t t)
{
    struct lapic *l = lapic_of(v);
    if ((LA(l, LA_LVTT) & 0x60000) != 0x40000) return;
    l->tscdl = t;
    l->period = 0;
    l->timer = 0;
    if (!t) return;
    uint64_t now = clock_tsc() + v->tsc_off, khz = clock_tsc_hz() / 1000;
    uint64_t d = t > now ? t - now : 0;
    if (d > khz * 3600000ull) d = khz * 3600000ull;    /* an hour: it asks again */
    l->timer = clock_ns() + d * 1000000ull / khz;
}
static uint32_t lapic_tmcct(struct lapic *l)
{
    uint64_t now = clock_ns();
    if (!l->timer || !LA(l, LA_TMICT) || (LA(l, LA_LVTT) & 0x60000) == 0x40000) return 0;
    return l->timer > now ? (uint32_t)((l->timer - now) / lapic_div(l)) : 0;
}
static void lapic_timer_due(struct kvm_vcpu *v, uint64_t now)
{
    struct lapic *l = lapic_of(v);
    if (!l->timer || now < l->timer) return;
    if (l->period) {
        l->timer += l->period;
        if (l->timer <= now) l->timer = now + l->period;
    } else {
        l->timer = 0;
        l->tscdl = 0;
    }
    uint32_t t = LA(l, LA_LVTT);
    if (!(t & 0x10000) && lapic_on(v) && (t & 0xFF) >= 16) vec_set(&LA(l, LA_IRR), (int)(t & 0xFF));
}

/* the kernel's timer on this processor ticks every 10 ms (uentry.c): sooner when the guest's is due before */
static void lapic_arm(struct kvm_vcpu *v, struct percpu *pc)
{
    struct lapic *l = lapic_of(v);
    volatile uint32_t *L = host_lapic();
    if (!l->timer || !pc->tick_init || !L) return;
    uint64_t now = clock_ns(), d = l->timer > now ? l->timer - now : 1;
    if (d >= 10000000ull) return;
    uint32_t c = (uint32_t)(d * pc->tick_init / 10000000ull) + 1;
    if (c >= L[0x390 / 4]) return;
    L[0x380 / 4] = c;
    l->armed = 1;
}
static void lapic_disarm(struct kvm_vcpu *v, struct percpu *pc)
{
    struct lapic *l = lapic_of(v);
    volatile uint32_t *L = host_lapic();
    if (!l->armed) return;
    l->armed = 0;
    L[0x380 / 4] = (uint32_t)pc->tick_init;
}

/* ------------------------------------------------------------ registers */
static uint32_t lapic_read(struct kvm_vcpu *v, uint32_t off)
{
    struct lapic *l = lapic_of(v);
    off &= 0xFF0;
    if (off == LA_TMCCT) return lapic_tmcct(l);
    if (off == LA_PPR) return (uint32_t)lapic_ppr(v);
    if (off == LA_ID && lapic_x2(v)) return (uint32_t)v->id;
    if (off > LA_TDCR || off == LA_EOI) return 0;
    return LA(l, off);
}

static void lapic_icr(struct kvm_vcpu *v, uint32_t lo, uint32_t dest)
{
    int mode = (int)(lo >> 8) & 7;
    if (mode == 5 && (lo & 0xC000) == 0x8000) return;  /* INIT level de-assert */
    if (mode == 3 || mode == 7 || mode == 2) return;
    lapic_send(v->vm, v, dest, (lo >> 11) & 1, (int)(lo >> 18) & 3, mode, (int)lo & 0xFF, (lo & 0x8000) != 0 && mode < 2);
}

/* 0, or 1: there is no such register (#GP in x2APIC mode) */
static int lapic_write(struct kvm_vcpu *v, uint32_t off, uint32_t val)
{
    struct lapic *l = lapic_of(v);
    off &= 0xFF0;
    switch (off) {
    case LA_ID: if (lapic_x2(v)) return 1; LA(l, off) = val & 0xFF000000u; break;
    case LA_TPR: LA(l, off) = val & 0xFF; v->cr8 = (val >> 4) & 15; break;
    case LA_EOI: lapic_eoi(v); break;
    case LA_LDR: if (lapic_x2(v)) return 1; LA(l, off) = val & 0xFF000000u; break;
    case LA_DFR: if (lapic_x2(v)) return 1; LA(l, off) = val | 0x0FFFFFFFu; break;
    case LA_SVR:
        LA(l, off) = val & 0x3FF;
        if (!(val & 0x100)) for (uint32_t o = LA_LVTT; o <= LA_LVTE; o += 0x10) LA(l, o) |= 0x10000;
        break;
    case LA_ESR: LA(l, off) = 0; break;
    case LA_ICR: LA(l, off) = val & ~0x1000u; lapic_icr(v, val, lapic_x2(v) ? LA(l, LA_ICR2) : LA(l, LA_ICR2) >> 24); break;
    case LA_ICR2: LA(l, off) = lapic_x2(v) ? val : val & 0xFF000000u; break;
    case LA_LVTT: {
        uint32_t was = LA(l, off);
        if (!(LA(l, LA_SVR) & 0x100)) val |= 0x10000;
        LA(l, off) = val & 0x700FF;
        if ((was ^ val) & 0x60000) { l->timer = l->period = l->tscdl = 0; LA(l, LA_TMICT) = 0; }
        break; }
    case LA_LVTTH: case LA_LVTPC: case LA_LVT0: case LA_LVT1: case LA_LVTE:
        if (!(LA(l, LA_SVR) & 0x100)) val |= 0x10000;
        LA(l, off) = val & 0x1F7FF;
        break;
    case LA_TMICT:
        if ((LA(l, LA_LVTT) & 0x60000) == 0x40000) break;
        LA(l, off) = val;
        lapic_timer_start(v);
        break;
    case LA_TDCR: LA(l, off) = val & 0xB; break;
    default: return 1;
    }
    return 0;
}

/* kvm_emul.c: a device access of the guest.  1: it was for the APIC */
int kvm_lapic_mmio(struct kvm_vcpu *v, uint64_t gpa, int len, int write, uint64_t *val)
{
    if (!v->lapic || lapic_x2(v) || !lapic_hw_on(v) || (gpa ^ v->apic_base) >> 12) return 0;
    uint32_t off = (uint32_t)gpa & 0xFFF;
    if (write) { if (len == 4 && !(off & 15)) lapic_write(v, off, (uint32_t)*val); }
    else {
        uint32_t x = lapic_read(v, off);
        *val = (x >> (8 * (off & 3))) & (len >= 4 ? 0xFFFFFFFFu : (1u << (8 * len)) - 1);
    }
    return 1;
}

/* MSRs: 0 done, 1 #GP, -1 not ours */
static int lapic_msr(struct kvm_vcpu *v, uint32_t m, uint64_t *val, int write, int host)
{
    if (!v->lapic) return -1;
    struct lapic *l = lapic_of(v);
    if (m == 0x6E0) {
        if (write) lapic_tscdl(v, *val);
        else *val = l->tscdl;
        return 0;
    }
    if (m == 0x1B && write) {
        uint64_t n = *val, was = v->apic_base;
        if ((n & 0xC00) == 0x400) return 1;
        if (!host && (was & 0xC00) == 0xC00 && (n & 0xC00) == 0x800) return 1;     /* (the program may: it puts a saved machine back) */
        v->apic_base = n;
        if ((n & 0xC00) == 0xC00 && (was & 0xC00) != 0xC00)
            LA(l, LA_LDR) = (uint32_t)(v->id >> 4) << 16 | 1u << (v->id & 15);
        return 0;
    }
    if (m < 0x800 || m > 0x8FF) return -1;
    if (!lapic_x2(v)) return 1;
    uint32_t off = (m - 0x800) << 4;
    if (write) {
        if (off == LA_ICR) {
            LA(l, LA_ICR2) = (uint32_t)(*val >> 32);
            LA(l, LA_ICR) = (uint32_t)*val;
            lapic_icr(v, (uint32_t)*val, (uint32_t)(*val >> 32));
            return 0;
        }
        if (off == 0x3F0) { lapic_accept(v, 0, (int)*val & 0xFF, 0); return 0; }     /* to itself */
        if (*val >> 32 || off == LA_ICR2) return 1;
        return lapic_write(v, off, (uint32_t)*val);
    }
    if (off == LA_DFR || off == LA_ICR2 || off == LA_EOI) return 1;
    *val = off == LA_ICR ? (uint64_t)LA(l, LA_ICR2) << 32 | LA(l, LA_ICR) : lapic_read(v, off);
    return 0;
}

/* ------------------------------------------------------------ in the session (kvm_main.c) */
static void vcpu_reset(struct kvm_vcpu *v);
static void lapic_reset_regs(struct kvm_vcpu *v);

static int lapic_waiting(struct kvm_vcpu *v)           /* is there a reason to run? */
{
    struct lapic *l = lapic_of(v);
    if (l->req & (v->mp_state == KVM_MP_STATE_UNINITIALIZED ? LR_INIT | LR_SIPI : LR_NMI | LR_INIT)) return 1;
    if (v->mp_state == KVM_MP_STATE_UNINITIALIZED || v->mp_state == KVM_MP_STATE_INIT_RECEIVED) return (l->req & LR_SIPI) != 0;
    if (v->ev.nmi || v->ev.irq) return 1;
    if (l->timer && clock_ns() >= l->timer) return 1;
    return lapic_next(v) >= 0;
}
static int lapic_ready(void *v) { return lapic_waiting(v); }

/* does another CPU have nothing to do?  Otherwise threads may be waiting for this one */
static int lapic_spare(struct percpu *pc)
{
    for (int c = 1, n = smp_cpus(); c < n; c++)
        if (c != pc->idx && percpu[c].sched && !percpu[c].away && percpu[c].idle) return 1;
    return 0;
}

/* The guest halts: what it waits for often comes within microseconds (another of its processors answers), much sooner than a
 * thread is parked and woken.  So look for it a moment first, as Linux's halt polling does: longer when the last sleeps were
 * short, not at all when they were long.  An interrupt for this CPU ends it.  1: there is something to run */
#define KVM_POLL_MAX 200000u
static int lapic_poll(struct kvm_vcpu *v, struct percpu *pc, struct uthread *t)
{
    volatile uint32_t *L = host_lapic();
    if (!v->poll_ns || !L || !lapic_spare(pc)) return 0;
    __atomic_store_n(&lapic_of(v)->in_guest, 0, __ATOMIC_SEQ_CST);       /* nobody needs to send an IPI */
    uint64_t end = clock_ns() + v->poll_ns;
    do {
        for (int i = 0; i < 20; i++) {
            if (lapic_waiting(v)) return 1;
            __asm__ volatile ("pause");
        }
    } while (clock_ns() < end && !t->kick && !v->vm->stop && !L[0x220 / 4]);      /* (vectors 0x40 to 0x5F: ours) */
    return 0;
}
static void lapic_slept(struct kvm_vcpu *v)            /* it runs again: how long was it parked? */
{
    if (!v->halt_at) return;
    uint64_t ns = clock_ns() - v->halt_at;
    v->halt_at = 0;
    if (ns > 5 * KVM_POLL_MAX) v->poll_ns = 0;
    else if (ns < 2 * KVM_POLL_MAX) v->poll_ns = v->poll_ns ? KMIN(v->poll_ns * 2, KVM_POLL_MAX) : 20000;
}

/* Everywhere else in a session interrupts stay off and a host interrupt waits in
 * the local APIC until the program takes it (kvm_int.h).  The halt below is the one place that takes them: `sti; hlt`,
 * in kernel mode, where the stubs only EOI.  What such an interrupt was for -- this CPU's part of a smp_run job (powerplan
 * and the temperatures ask every second, the live patcher's stop too), a thread that goes first, a TLB shootdown, the
 * 10 ms slice -- the CPU's own loop (ap_run_thread's job()) never heard of then, and nothing told it again: the halt had
 * taken it for its own timer when it came within 50 us of it, or for the guest's when the guest had something too, and
 * even an interrupt that ended the halt was lost when the thread was not parked after all (kvm_fast: ready again).  The
 * slice could not help either: the halt sets this CPU's timer for itself, and lapic_disarm starts the 10 ms again, so a
 * vCPU that halts more often than that never sees it, and one that never leaves its session (an idle Linux with a short
 * timer) kept the CPU's part of the job until the watchdog.
 * So the halt gives every host interrupt back (host_again: the same IPI to itself; with IF=0 it waits, the next entry
 * exits at once (KX_INTR) or the program takes it, and job() looks):
 *  - one that is waiting already is not taken: no halt (host_pending);
 *  - a wake that is neither its own timer (the timer's count says whether it went off) nor the guest's: at once;
 *  - a wake that is, may have brought a host interrupt in the same moment: the halt owes the CPU's loop a look from then on
 *    (halt_owes) and pays within a slice, as the tick it stands in for would have done.  A trip out of the session pays it
 *    too (KX_INTR, the thread parked or sent the slow way: kvm_main.c). */
#define KVM_SLICE_NS 10000000ull             /* uentry.c's slice: what the tick would have given the CPU's loop */
#ifndef KVM_HLT
#define KVM_HLT() __asm__ volatile ("sti\n\thlt\n\tcli" : : : "memory")
#endif
static uint64_t halt_owes[SMP_MAX_CPUS];     /* clock_ns of the first wake since this CPU's loop last looked, 0 none */
static int host_pending(volatile uint32_t *L)  /* an interrupt waits for this CPU in its local APIC (IRR, vectors 32-255) */
{
    for (int k = 1; k < 8; k++)
        if (L[(0x200 + 16 * k) / 4]) return 1;
    return 0;
}
static void host_again(volatile uint32_t *L, int cpu)
{
    for (int i = 0; i < 100000 && (L[0x300 / 4] & 0x1000); i++) __asm__ volatile ("pause");
    L[0x300 / 4] = 0x44000 | UV_IPI;         /* fixed, to itself (shorthand 01) */
    halt_owes[cpu] = 0;
}
static void halt_paid(int cpu)               /* this CPU's loop looks: a host interrupt waits for it, or the thread leaves */
{
    if (cpu > 0 && cpu < SMP_MAX_CPUS) halt_owes[cpu] = 0;
}
static void halt_check_owed(struct percpu *pc)   /* before an entry: a look owed for a slice is given now */
{
    volatile uint32_t *L;
    int c = pc->idx;
    if (c > 0 && c < SMP_MAX_CPUS && halt_owes[c] && clock_ns() - halt_owes[c] >= KVM_SLICE_NS && (L = host_lapic()))
        host_again(L, c);
}

/* Then the thread keeps this CPU and halts it, as long as another CPU has nothing to do either: the guest's timer wakes it to
 * the microsecond (a parked thread waits for CPU 0's next look at the clock, half a millisecond on average) and another
 * virtual processor's IPI with no scheduler in between.  Threads that wake go to the idle CPUs; it looks every millisecond
 * whether there still is one, so none waits longer than that for this CPU.  An interrupt that is neither the guest's nor its
 * own timer (a job for this CPU, a thread that goes first, a shootdown) ends it and is given back (above).
 * 1: there is something to run; 0: park the thread */
#define KVM_HALT_NS 3000000ull               /* this long, or up to 10 ms when the guest's timer comes by then */
static int lapic_halt(struct kvm_vcpu *v, struct percpu *pc, struct uthread *t)
{
    struct lapic *l = lapic_of(v);
    volatile uint32_t *L = host_lapic();
    if (!pc->idx || pc->idx >= SMP_MAX_CPUS || !pc->tick_init || !L) return 0;
    int c = pc->idx;
    uint64_t t0 = clock_ns(), now = t0, end = l->timer && l->timer - t0 < 10000000ull ? l->timer : t0 + KVM_HALT_NS;
    int r = 0;
    v->halt_at = t0;
    __atomic_store_n(&l->in_guest, pc->idx + 1, __ATOMIC_SEQ_CST);       /* an interrupt for the guest comes with an IPI */
    while (!(r = lapic_waiting(v)) && now < end && !t->kick && !v->vm->stop) {
        if (!lapic_spare(pc) || host_pending(L)) break;                  /* (what waits for the host is not taken here) */
        uint64_t d = KMIN(end - now, 1000000ull);
        uint32_t cnt = (uint32_t)(d * pc->tick_init / 10000000ull) + 1;
        L[0x380 / 4] = cnt;
        l->armed = 1;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (lapic_waiting(v) || t->kick || v->vm->stop) continue;
        KVM_HLT();
        uint32_t left = L[0x390 / 4];                                    /* periodic: it starts at cnt again when it went off */
        uint64_t at = now + d, was = now;
        now = clock_ns();
        int mine = (now - was) * 2 >= d && left > cnt / 2;
        if (!mine && !lapic_waiting(v)) { host_again(L, c); break; }    /* the host's: for the CPU's own loop */
        if (!halt_owes[c]) halt_owes[c] = now;
        else if (now - halt_owes[c] >= KVM_SLICE_NS) { host_again(L, c); break; }
        while (now < at && !lapic_waiting(v) && !t->kick && !v->vm->stop) {   /* (it may go off a little early) */
            __asm__ volatile ("pause");
            now = clock_ns();
        }
    }
    __atomic_store_n(&l->in_guest, 0, __ATOMIC_SEQ_CST);
    lapic_disarm(v, pc);
    uint64_t us = (clock_ns() - t0) / 1000;
    pc->idle_us += us;
    pc->sys_us -= KMIN(us, pc->sys_us);      /* (the whole call is counted there) */
    if (r || (r = lapic_waiting(v))) lapic_slept(v);
    return r;
}

/* Before an entry: requests, the timer, the next interrupt.  1: go in; 0: there is nothing to run (HLT, or not started) */
static int lapic_before(struct kvm_vcpu *v)
{
    struct lapic *l = lapic_of(v);
    uint32_t q = l->req ? __atomic_exchange_n(&l->req, 0, __ATOMIC_SEQ_CST) : 0;
    if (q & LR_INIT) {
        uint64_t base = v->apic_base, xcr0 = v->xcr0;
        kops->sync(v);
        memset(&v->s, 0, sizeof v->s);
        memset(&v->ev, 0, sizeof v->ev);
        memset(v->r, 0, sizeof v->r);
        vcpu_reset(v);                       /* (the FPU is in the processor now: it stays) */
        v->apic_base = base;
        v->xcr0 = xcr0;
        lapic_reset_regs(v);
        v->mp_state = base & 0x100 ? KVM_MP_STATE_RUNNABLE : KVM_MP_STATE_INIT_RECEIVED;
    }
    if (q & LR_SIPI && v->mp_state == KVM_MP_STATE_INIT_RECEIVED) {
        kops->sync(v);
        v->s.seg[S_CS].sel = (uint16_t)(l->sipi << 8);
        v->s.seg[S_CS].base = (uint64_t)l->sipi << 12;
        v->rip = 0;
        v->dirty |= KVD_ALL;
        v->mp_state = KVM_MP_STATE_RUNNABLE;
    }
    if (q & LR_NMI) v->ev.nmi = 1;
    if (v->mp_state == KVM_MP_STATE_UNINITIALIZED || v->mp_state == KVM_MP_STATE_INIT_RECEIVED) return 0;
    lapic_timer_due(v, clock_ns());
    int n = lapic_next(v);
    if (v->mp_state == KVM_MP_STATE_HALTED) {
        if (n < 0 && !v->ev.nmi && !v->ev.irq) return 0;
        v->mp_state = KVM_MP_STATE_RUNNABLE;
    }
    if (n >= 0) {
        if ((v->rflags & X_FL_IF) && !v->ev.shadow && !v->ev.irq && !v->ev.exc) {
            lapic_take(v, n);
            v->ev.irq = 1;
            v->ev.irq_nr = (uint8_t)n;
            v->ev.irq_soft = 0;
        } else v->ev.want_window = 1;        /* the guest ends as soon as it can take one */
    }
    return 1;
}

/* ------------------------------------------------------------ what programs ask for */
static void lapic_reset_regs(struct kvm_vcpu *v)
{
    struct lapic *l = lapic_of(v);
    memset(l->reg, 0, sizeof l->reg);
    LA(l, LA_ID) = (uint32_t)v->id << 24;
    LA(l, LA_VER) = 0x50014;
    LA(l, LA_DFR) = 0xFFFFFFFFu;
    LA(l, LA_SVR) = 0xFF;
    for (uint32_t o = LA_LVTT; o <= LA_LVTE; o += 0x10) LA(l, o) = 0x10000;
    if (v->apic_base & 0x100) LA(l, LA_LVT0) = 0x700;
    if (lapic_x2(v)) LA(l, LA_LDR) = (uint32_t)(v->id >> 4) << 16 | 1u << (v->id & 15);
    l->timer = l->period = l->tscdl = 0;
    l->eoi_exit = 0;
}

static int lapic_create(struct kvm_vcpu *v)
{
    v->lapic = kzalloc(sizeof(struct lapic));
    if (!v->lapic) return -ENOMEM;
    lapic_reset_regs(v);
    return 0;
}

static void lapic_state_out(struct kvm_vcpu *v, uint32_t *r)
{
    struct lapic *l = lapic_of(v);
    lapic_ppr(v);
    memcpy(r, l->reg, sizeof l->reg);
    r[LA_TMCCT / 4] = lapic_tmcct(l);
    if (lapic_x2(v)) r[LA_ID / 4] = (uint32_t)v->id << 24;
}
static void lapic_state_in(struct kvm_vcpu *v, const uint32_t *r)
{
    struct lapic *l = lapic_of(v);
    memcpy(l->reg, r, sizeof l->reg);
    LA(l, LA_VER) = 0x50014;
    if (lapic_x2(v)) LA(l, LA_LDR) = (uint32_t)(v->id >> 4) << 16 | 1u << (v->id & 15);
    v->cr8 = (LA(l, LA_TPR) >> 4) & 15;
    l->timer = l->period = 0;
    if ((LA(l, LA_LVTT) & 0x60000) == 0x40000) lapic_tscdl(v, l->tscdl);
    else if (LA(l, LA_TMICT)) lapic_timer_start(v);
}

/* linux.ko: an eventfd was written.  1: it was one of ours and is used up */
static struct kvm_vm *irq_vms[16];
int kvm_efd_signal(void *obj)
{
    int hit = 0;
    for (int m = 0; m < 16; m++) {
        struct kvm_vm *vm = irq_vms[m];
        struct kvm_irqs *q = vm ? vm->irqs : 0;
        if (!q) continue;
        for (int i = 0; i < KVM_NIRQFD; i++)
            if (q->fd[i].obj == obj) { kvm_gsi(vm, q->fd[i].gsi, 1); hit = 1; }
    }
    return hit;
}

static int kvm_irqs_create(struct kvm_vm *vm)
{
    if (vm->irqs) return -EEXIST;
    if (vm->nvcpus) return -EINVAL;
    for (int m = 0; m < 16; m++)
        if (!irq_vms[m]) {
            vm->irqs = kzalloc(sizeof(struct kvm_irqs));
            if (!vm->irqs) return -ENOMEM;
            irq_vms[m] = vm;
            return 0;
        }
    return -ENOMEM;
}
static void kvm_irqs_free(struct kvm_vm *vm)
{
    struct kvm_irqs *q = vm->irqs;
    if (!q) return;
    for (int m = 0; m < 16; m++) if (irq_vms[m] == vm) irq_vms[m] = 0;
    for (int i = 0; i < KVM_NIRQFD; i++) if (q->fd[i].f) proc_pfile_put(q->fd[i].f);
    kmfree(q);
    vm->irqs = 0;
}

struct kvm_route_entry { uint32_t gsi, type, flags, pad; uint32_t u[8]; };
static long kvm_set_routes(struct kvm_vm *vm, uint64_t arg, struct mm *mm)
{
    struct kvm_irqs *q = vm->irqs;
    uint32_t h[2];
    int k = 0;
    if (!q) return -ENXIO;
    if (ucopy_in(mm, h, arg, 8, 1)) return -EFAULT;
    if (h[0] > 4096 || h[1]) return -EINVAL;
    struct gsi_route *t = kmalloc(sizeof q->r);
    if (!t) return -ENOMEM;
    for (uint32_t i = 0; i < h[0]; i++) {
        struct kvm_route_entry e;
        if (ucopy_in(mm, &e, arg + 8 + (uint64_t)i * sizeof e, sizeof e, 1)) { kmfree(t); return -EFAULT; }
        if (e.type != 2) continue;           /* the pins of chips that QEMU has itself */
        if (k >= KVM_NROUTE) { kmfree(t); return -EINVAL; }
        t[k].gsi = e.gsi;
        t[k].lo = e.u[0];
        t[k].hi = e.u[1];
        t[k++].data = e.u[2];
    }
    kspin_lock(&q->lock);
    memcpy(q->r, t, (size_t)k * sizeof *t);
    q->n = k;
    kspin_unlock(&q->lock);
    kmfree(t);
    return 0;
}

static long kvm_set_irqfd(struct kvm_vm *vm, const struct kvm_irqfd *a)
{
    struct kvm_irqs *q = vm->irqs;
    if (!q) return -ENXIO;
    if (a->flags & ~1u) return -EINVAL;      /* no resampling */
    struct pfile *f = proc_fd_get((int)a->fd);
    void *o = 0;
    const struct kobj_ops *ops = f ? proc_pfile_ops(f, &o) : 0;
    if (!ops || ops->kind != KO_EVENTFD) { if (f) proc_pfile_put(f); return -EBADF; }
    for (int i = 0; i < KVM_NIRQFD; i++) {
        struct irqfd *x = &q->fd[i];
        if (a->flags & 1) {
            if (x->obj != o || x->gsi != a->gsi) continue;
            struct pfile *old = x->f;
            x->obj = 0;
            x->f = 0;
            proc_pfile_put(old);
        } else if (!x->f) {
            x->f = f;                        /* keeps the eventfd while it is ours */
            x->gsi = a->gsi;
            x->obj = o;
            uint64_t was = 0;                /* written before we knew it */
            if (ops->poll(o) & KP_IN && ops->read(o, &was, 8, O_NONBLOCK) == 8) kvm_gsi(vm, a->gsi, 1);
            return 0;
        }
    }
    proc_pfile_put(f);
    return a->flags & 1 ? 0 : -ENOMEM;
}
