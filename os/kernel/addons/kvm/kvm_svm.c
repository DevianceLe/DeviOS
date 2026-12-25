// SPDX-License-Identifier: GPL-2.0
/* Follows Linux's arch/x86/kvm/svm: Copyright (C) 2006 Qumranet, Inc.; Copyright 2010 Red Hat, Inc. and/or its affiliates. */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* kvm_svm.c -- AMD processors (SVM, nested paging) for kvm.ko.  Included by kvm_main.c; kvm_int.h
 * is what the common part expects of it, svm_hw.h the hardware's structures and numbers.
 *
 * Written after AMD's manual (volume 2, chapter 15) and after how Linux applies it: arch/x86/kvm/svm/svm.c, vmenter.S
 * and svm.h (GPL-2.0, Copyright (C) 2006 Qumranet, Inc., Red Hat, Inc. and others).  The order of the steps around
 * VMRUN, the intercepts a host needs for its own safety (#AC and #DB, INTR, NMI, SMI, SHUTDOWN), the handling of an
 * interrupted delivery and the state after power-on follow it.
 *
 * GOING IN.  CLGI holds back everything, NMIs too, while the processor has the guest's segment bases, task register,
 * system call registers and TSC_AUX (the kernel's processor number, smp.c); then STI (with V_INTR_MASKING it is the
 * host's flag at VMRUN that lets a physical interrupt end the guest), VMRUN, CLI, the host's registers back, STGI.  An
 * interrupt that ended the guest is still pending then; an NMI arrives at the STGI.
 *
 * The control block (VMCB) always holds the newest state after a VMRUN, so sync only copies.  What the guest changes
 * without an exit: its segments, CR2, CR3, CR0.TS and MP, the system call registers, rflags.  CR0 otherwise, CR4, CR8,
 * the debug registers, EFER, PAT and every other MSR come through here.
 *
 * Its translations are kept under a number (ASID) that no other virtual processor on this processor has; a new number
 * is as good as a flush, and when the numbers run out everything is flushed. */
#include "kvm_int.h"
#include "svm_hw.h"

void kvm_svm_enter(uint64_t *regs, uint64_t vmcb_pa, uint64_t host_pa);
__asm__(".text\n"
    ".globl kvm_svm_enter\n"
    ".type kvm_svm_enter,@function\n"
    "kvm_svm_enter:\n"
    "    pushq %rbp\n    pushq %rbx\n    pushq %r12\n    pushq %r13\n    pushq %r14\n    pushq %r15\n"
    "    pushq %rdi\n    pushq %rdx\n"
    "    movq %rsi, %rax\n"
    "    .byte 0x0f, 0x01, 0xda\n"           /* vmload: the guest's FS, GS, TR, LDTR, system call registers */
    "    sti\n"                              /* nothing arrives, GIF is off.  Not right before VMRUN: the guest would get the shadow */
    "    movq 8(%rdi), %rcx\n    movq 16(%rdi), %rdx\n    movq 24(%rdi), %rbx\n    movq 40(%rdi), %rbp\n"
    "    movq 48(%rdi), %rsi\n    movq 64(%rdi), %r8\n    movq 72(%rdi), %r9\n    movq 80(%rdi), %r10\n"
    "    movq 88(%rdi), %r11\n    movq 96(%rdi), %r12\n    movq 104(%rdi), %r13\n    movq 112(%rdi), %r14\n"
    "    movq 120(%rdi), %r15\n    movq 56(%rdi), %rdi\n"
    "    .byte 0x0f, 0x01, 0xd8\n"           /* vmrun */
    "    cli\n"
    "    .byte 0x0f, 0x01, 0xdb\n"           /* vmsave: the guest's (rax is its control block again) */
    "    popq %rax\n"
    "    .byte 0x0f, 0x01, 0xda\n"           /* vmload: the host's */
    "    popq %rax\n"
    "    movq %rcx, 8(%rax)\n    movq %rdx, 16(%rax)\n    movq %rbx, 24(%rax)\n    movq %rbp, 40(%rax)\n"
    "    movq %rsi, 48(%rax)\n    movq %rdi, 56(%rax)\n    movq %r8, 64(%rax)\n    movq %r9, 72(%rax)\n"
    "    movq %r10, 80(%rax)\n    movq %r11, 88(%rax)\n    movq %r12, 96(%rax)\n    movq %r13, 104(%rax)\n"
    "    movq %r14, 112(%rax)\n    movq %r15, 120(%rax)\n"
    "    xorl %ecx, %ecx\n    xorl %edx, %edx\n    xorl %esi, %esi\n    xorl %edi, %edi\n"   /* nothing of the guest's stays for the kernel */
    "    xorl %r8d, %r8d\n    xorl %r9d, %r9d\n    xorl %r10d, %r10d\n    xorl %r11d, %r11d\n"
    "    popq %r15\n    popq %r14\n    popq %r13\n    popq %r12\n    popq %rbx\n    popq %rbp\n"
    "    ret\n"
    ".size kvm_svm_enter, .-kvm_svm_enter\n");

static inline void svm_clgi(void) { __asm__ volatile (".byte 0x0f, 0x01, 0xdd" : : : "memory"); }
static inline void svm_stgi(void) { __asm__ volatile (".byte 0x0f, 0x01, 0xdc" : : : "memory"); }
static inline void svm_vmsave(uint64_t pa) { __asm__ volatile (".byte 0x0f, 0x01, 0xdb" : : "a"(pa) : "memory"); }

/* ------------------------------------------------------------ the processors */
struct svm_cpu {
    uint8_t *hsave, *host;                   /* the processor's own page for the host's state, and VMSAVE's */
    uint32_t next, gen;                      /* the next free ASID, and how often they ran out */
    uint32_t aux;                            /* the kernel's TSC_AUX */
    uint64_t vm;                             /* the machine that ran here last (its number) */
};
static struct svm_cpu svm_cpus[SMP_MAX_CPUS];
static uint32_t svm_feat, svm_asids;         /* CPUID 0x8000000A: edx, ebx */
static int svm_ibpb;                         /* it can forget what it learned about branches (MSR 0x49) */
static int svm_has_aux, svm_decode;          /* RDTSCP; exits say which register a MOV CR or DR has */
static uint8_t *svm_iopm, *svm_msrpm;        /* every port ends the guest, and every MSR that is not the guest's own */

/* n pages of the kernel's in a row, cleared; physical = virtual */
static uint8_t *svm_pages(int n)
{
    return (uint8_t *)(uintptr_t)(n == 1 ? pm_alloc(0, 1) : pm_alloc_contig((uint64_t)n));
}
static void svm_pages_free(uint8_t *p, int n)
{
    for (int i = 0; p && i < n; i++) pm_free((uint64_t)(uintptr_t)p + (uint64_t)i * PAGE_SIZE);
}

static void svm_msr_open(uint32_t msr)       /* the guest reads and writes it without us */
{
    uint32_t bit = msr < 0x2000 ? msr * 2 : 0x4000 + (msr - 0xC0000000u) * 2;
    svm_msrpm[bit / 8] &= (uint8_t)~(3u << (bit & 7));
}

static void svm_unsetup(void)
{
    svm_pages_free(svm_iopm, 3);
    svm_pages_free(svm_msrpm, 2);
    svm_iopm = svm_msrpm = 0;
    for (int c = 0; c < SMP_MAX_CPUS; c++) {
        svm_pages_free(svm_cpus[c].hsave, 1);
        svm_pages_free(svm_cpus[c].host, 1);
        svm_cpus[c].hsave = svm_cpus[c].host = 0;
    }
}

static int svm_setup(char *why, int cap)
{
    static const uint32_t own[] = { 0xC0000081u, 0xC0000082u, 0xC0000083u, 0xC0000084u,      /* STAR LSTAR CSTAR SFMASK */
                                    0xC0000100u, 0xC0000101u, 0xC0000102u,                   /* the bases of FS and GS, SWAPGS's */
                                    0x174, 0x175, 0x176 };                                   /* SYSENTER */
    uint32_t a, b, c, d, fam;
    const char *no = 0;
    kvm_hcpuid(0x80000000u, 0, &a, &b, &c, &d);
    if (a < 0x8000000Au) no = "this processor cannot run virtual machines";
    if (!no) {
        kvm_hcpuid(0x80000001u, 0, &a, &b, &c, &d);
        svm_has_aux = (d >> 27) & 1;
        if (!(c & 4)) no = "this processor cannot run virtual machines, or they are switched off in the computer's setup (SVM)";
    }
    if (!no && kvm_rdmsr(SVM_MSR_VM_CR) & 0x10) no = "virtual machines are switched off in the computer's setup (SVM)";
    if (!no) {
        kvm_hcpuid(1, 0, &fam, &b, &c, &d);
        fam = ((fam >> 8) & 15) + ((fam >> 20) & 255);
        kvm_hcpuid(0x8000000Au, 0, &a, &svm_asids, &c, &svm_feat);
        kvm_hcpuid(0x80000008u, 0, &a, &b, &c, &d);
        svm_ibpb = (b >> 12) & 1;
        svm_decode = (svm_feat & SVMF_DECODE) || fam >= 0x15;      /* a virtual machine's processor does not name it */
        if (!(svm_feat & SVMF_NPT) || !(svm_feat & SVMF_NRIPS) || svm_asids < 4) no = "this processor is too old for virtual machines";
    }
    if (no) { ksnprintf(why, (size_t)cap, "%s", no); return -ENODEV; }
    svm_iopm = svm_pages(3);
    svm_msrpm = svm_pages(2);
    int bad = !svm_iopm || !svm_msrpm;
    for (int i = 0; !bad && i < smp_cpus() && i < SMP_MAX_CPUS; i++) {
        svm_cpus[i].hsave = svm_pages(1);
        svm_cpus[i].host = svm_pages(1);
        svm_cpus[i].next = svm_asids;        /* the first guest on it flushes everything */
        svm_cpus[i].gen = 1;
        bad = !svm_cpus[i].hsave || !svm_cpus[i].host;
    }
    if (bad) {
        svm_unsetup();
        ksnprintf(why, (size_t)cap, "there is not enough free memory");
        return -ENODEV;
    }
    memset(svm_iopm, 0xFF, 3 * PAGE_SIZE);
    memset(svm_msrpm, 0xFF, 2 * PAGE_SIZE);
    for (unsigned i = 0; i < sizeof own / sizeof own[0]; i++) svm_msr_open(own[i]);
    KLOG_KVM(KLOG_INFO, "AMD family %xh, SVM features %#x, %u address space numbers", fam, svm_feat, svm_asids);
    return 0;
}

/* ------------------------------------------------------------ a virtual processor */
struct svm {
    struct vmcb *b;
    struct svm_cpu *c;                       /* in a session */
    int cpu;                                 /* it ran there last, -1 */
    uint32_t asid_gen;
    uint64_t vm_gen;                         /* vm->gen that its translations know */
    uint64_t vm;                             /* the number of its machine: no two have the same */
    uint64_t iret_at;                        /* the IRET at this address ends an NMI's handler, and has not run yet */
};

static uint64_t svm_vms;
static int svm_vm_init(struct kvm_vm *vm) { vm->arch = (void *)(uintptr_t)++svm_vms; return 0; }     /* its number */
static void svm_vm_free(struct kvm_vm *vm) { (void)vm; }

/* the parts of the control block that stay as they are */
static void svm_fresh(struct vmcb *b)
{
    memset(b, 0, sizeof *b);
    b->icpt[0] = 1u << 20 | 1u << 24;        /* writes of CR4 and CR8; CR0: svm_load */
    b->icpt[1] = 0x00FF00FFu;                /* the debug registers */
    b->icpt[2] = 1u << 1 | 1u << 17 | 1u << 18;      /* #DB and #AC (endless ones would hang the processor), machine checks */
    b->icpt[3] = I3_INTR | I3_NMI | I3_SMI | I3_CR0_SEL | I3_RDPMC | I3_CPUID | I3_RSM | I3_INVD | I3_HLT | I3_INVLPGA |
                 I3_IOIO | I3_MSR | I3_SHUTDOWN;
    b->icpt[4] = I4_VMRUN | I4_VMMCALL | I4_VMLOAD | I4_VMSAVE | I4_STGI | I4_CLGI | I4_SKINIT | I4_WBINVD | I4_MONITOR |
                 I4_MWAIT | I4_XSETBV | I4_RDPRU;
    b->icpt[5] = I5_INVLPGB | I5_INVLPGB_ILL | I5_MCOMMIT | I5_TLBSYNC;
    if ((svm_feat & SVMF_PAUSE) && (svm_feat & SVMF_PTHRESH)) {      /* waiting for a lock whose owner does not run */
        b->icpt[3] |= I3_PAUSE;
        b->pause_count = 3000;
        b->pause_thresh = 128;
    }
    b->iopm_pa = (uint64_t)(uintptr_t)svm_iopm;
    b->msrpm_pa = (uint64_t)(uintptr_t)svm_msrpm;
    b->int_ctl = IC_INTR_MASKING;
    b->nested_ctl = 1;
}

static int svm_vcpu_init(struct kvm_vcpu *v)
{
    struct svm *s = kzalloc(sizeof *s);
    if (!s) return -ENOMEM;
    s->b = (struct vmcb *)(void *)svm_pages(1);
    if (!s->b) { kmfree(s); return -ENOMEM; }
    svm_fresh(s->b);
    s->cpu = -1;
    s->vm = (uint64_t)(uintptr_t)v->vm->arch;
    v->arch = s;
    v->dirty = KVD_ALL;
    return 0;
}
static void svm_vcpu_free(struct kvm_vcpu *v)
{
    struct svm *s = v->arch;
    if (!s) return;
    svm_pages_free((uint8_t *)s->b, 1);
    kmfree(s);
    v->arch = 0;
}

/* a segment register: kvm_int.h has the attribute bits as Intel does, with a gap at 8-11 */
static struct vmcb_seg svm_seg_put(const struct kvm_seg *g)
{
    struct vmcb_seg h;
    h.sel = g->sel;
    h.attr = (uint16_t)((g->ar & 0xFF) | ((g->ar >> 4) & 0xF00));
    if (g->unus) h.attr &= (uint16_t)~0x80;
    h.limit = g->limit;
    h.base = g->base;
    return h;
}
static void svm_seg_get(struct kvm_seg *g, struct vmcb_seg h, int which)
{
    g->sel = h.sel;
    g->ar = (uint16_t)((h.attr & 0xFF) | (h.attr & 0xF00) << 4);
    g->unus = !(h.attr & 0x80);
    g->limit = h.limit;
    g->base = h.base;
    if (which == S_TR) g->ar |= 2;                   /* busy: the processor does not always say so */
    else if (which != S_LDT && !g->unus) g->ar |= 1; /* used */
}

static uint64_t svm_host_mce(void)
{
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    return cr4 & 0x40;                       /* a machine check is the computer's, whoever runs */
}

/* v->s -> the control block */
static void svm_load(struct kvm_vcpu *v, struct vmcb *b)
{
    const struct kvm_sys *s = &v->s;
    b->es = svm_seg_put(&s->seg[S_ES]);
    b->cs = svm_seg_put(&s->seg[S_CS]);
    b->ss = svm_seg_put(&s->seg[S_SS]);
    b->ds = svm_seg_put(&s->seg[S_DS]);
    b->fs = svm_seg_put(&s->seg[S_FS]);
    b->gs = svm_seg_put(&s->seg[S_GS]);
    b->tr = svm_seg_put(&s->seg[S_TR]);
    b->ldtr = svm_seg_put(&s->seg[S_LDT]);
    b->cpl = (s->seg[S_SS].ar >> 5) & 3;
    b->gdtr.base = s->gdt_base;
    b->gdtr.limit = s->gdt_limit & 0xFFFF;
    b->idtr.base = s->idt_base;
    b->idtr.limit = s->idt_limit & 0xFFFF;
    b->cr0 = (s->cr0 | X_CR0_ET) & ~(X_CR0_CD | X_CR0_NW);   /* a guest that switched its cache off would crawl */
    if (b->cr0 == s->cr0) b->icpt[0] &= ~0x00010001u;
    else b->icpt[0] |= 0x00010001u;          /* what it reads is not what is there: every read and write comes to us */
    b->cr2 = s->cr2;
    b->cr3 = s->cr3;
    b->cr4 = s->cr4 | svm_host_mce();
    b->efer = s->efer | SVM_EFER_SVME;
    b->dr6 = s->dr6;
    b->dr7 = s->dr7;
    b->sysenter_cs = s->sysenter_cs;
    b->sysenter_esp = s->sysenter_esp;
    b->sysenter_eip = s->sysenter_eip;
    b->star = s->star;
    b->lstar = s->lstar;
    b->cstar = s->cstar;
    b->sfmask = s->sfmask;
    b->kernel_gs_base = s->kernel_gs_base;
    b->g_pat = s->pat;
    if (v->guest_debug & KVM_GUESTDBG_USE_SW_BP) b->icpt[2] |= 1u << 3;
    else b->icpt[2] &= ~(1u << 3);
    b->clean = 0;
}

static void svm_sync(struct kvm_vcpu *v)
{
    struct svm *sv = v->arch;
    struct vmcb *b = sv->b;
    struct kvm_sys *s = &v->s;
    if (!v->s_stale) return;
    v->s_stale = 0;
    svm_seg_get(&s->seg[S_ES], b->es, S_ES);
    svm_seg_get(&s->seg[S_CS], b->cs, S_CS);
    svm_seg_get(&s->seg[S_SS], b->ss, S_SS);
    svm_seg_get(&s->seg[S_DS], b->ds, S_DS);
    svm_seg_get(&s->seg[S_FS], b->fs, S_FS);
    svm_seg_get(&s->seg[S_GS], b->gs, S_GS);
    svm_seg_get(&s->seg[S_TR], b->tr, S_TR);
    svm_seg_get(&s->seg[S_LDT], b->ldtr, S_LDT);
    s->seg[S_SS].ar = (uint16_t)((s->seg[S_SS].ar & ~0x60) | (b->cpl & 3) << 5);
    s->gdt_base = b->gdtr.base;
    s->gdt_limit = b->gdtr.limit;
    s->idt_base = b->idtr.base;
    s->idt_limit = b->idtr.limit;
    s->cr0 = (s->cr0 & ~(X_CR0_TS | X_CR0_MP)) | (b->cr0 & (X_CR0_TS | X_CR0_MP));
    s->cr2 = b->cr2;
    s->cr3 = b->cr3;
    s->dr6 = b->dr6;
    s->dr7 = b->dr7;
    s->sysenter_cs = b->sysenter_cs;
    s->sysenter_esp = b->sysenter_esp;
    s->sysenter_eip = b->sysenter_eip;
    s->star = b->star;
    s->lstar = b->lstar;
    s->cstar = b->cstar;
    s->sfmask = b->sfmask;
    s->kernel_gs_base = b->kernel_gs_base;
}

/* ------------------------------------------------------------ a session */
static int svm_begin(struct kvm_vcpu *v)
{
    struct svm *s = v->arch;
    int cpu = smp_cpu_index();
    if (cpu < 0 || cpu >= SMP_MAX_CPUS || !svm_cpus[cpu].hsave) return -EIO;
    struct svm_cpu *c = s->c = &svm_cpus[cpu];
    kvm_wrmsr(SVM_MSR_EFER, kvm_rdmsr(SVM_MSR_EFER) | SVM_EFER_SVME);
    kvm_wrmsr(SVM_MSR_HSAVE_PA, (uint64_t)(uintptr_t)c->hsave);
    svm_vmsave((uint64_t)(uintptr_t)c->host);        /* FS, GS, TR, LDTR and the system call registers of the kernel */
    c->aux = svm_has_aux ? (uint32_t)kvm_rdmsr(SVM_MSR_TSC_AUX) : 0;
    if (c->vm != s->vm) {                    /* another machine: it does not get this processor's branch history */
        if (c->vm && svm_ibpb) kvm_wrmsr(0x49, 1);
        c->vm = s->vm;
    }
    if (s->cpu != cpu) {
        s->cpu = cpu;
        s->asid_gen = 0;
        s->b->clean = 0;
    }
    v->hw_on = 1;
    return 0;
}

static void svm_end(struct kvm_vcpu *v)
{
    if (!v->hw_on) return;
    kvm_wrmsr(SVM_MSR_EFER, kvm_rdmsr(SVM_MSR_EFER) & ~SVM_EFER_SVME);
    v->hw_on = 0;
}

/* what waits goes in, one thing at a time; for the rest: tell us when the guest can take it */
static void svm_events(struct kvm_vcpu *v, struct svm *s, struct vmcb *b)
{
    struct kvm_ev *e = &v->ev;
    int window = 0;
    b->event_inj = 0;
    b->int_state = e->shadow ? IS_SHADOW : 0;
    if (s->iret_at && v->rip != s->iret_at) { s->iret_at = 0; e->nmi_masked = 0; }
    if (e->exc) {
        b->event_inj = EV_VALID | EV_EXCEPT | e->exc_nr | (e->exc_has_err ? EV_ERR : 0);
        b->event_err = e->exc_has_err ? e->exc_err : 0;
        e->exc = 0;
    } else if (e->nmi && !e->nmi_masked && !e->shadow) {
        b->event_inj = EV_VALID | EV_NMI | 2;
        e->nmi = 0;
        e->nmi_masked = 1;
        b->icpt[3] |= I3_IRET;               /* its end */
        b->clean &= ~CL_ICPT;
    } else if (e->irq && (v->rflags & X_FL_IF) && !e->shadow) {
        b->event_inj = EV_VALID | EV_INTR | e->irq_nr;
        e->irq = 0;
    }
    if (e->irq || e->want_window || (e->nmi && (!e->nmi_masked || s->iret_at))) window = 1;
    uint32_t ic = IC_INTR_MASKING | (uint32_t)(v->cr8 & 15);
    if (window) ic |= IC_VIRQ | IC_IGN_TPR | 15u << IC_PRIO_SHIFT;   /* a made-up interrupt: the guest ends when it would take it */
    uint32_t w = window ? b->icpt[3] | I3_VINTR : b->icpt[3] & ~I3_VINTR;
    if (w != b->icpt[3]) { b->icpt[3] = w; b->clean &= ~CL_ICPT; }
    b->int_ctl = ic;
}

static void svm_asid(struct kvm_vcpu *v, struct svm *s, struct vmcb *b)
{
    struct svm_cpu *c = s->c;
    uint64_t gen = v->vm->gen;
    int flush = v->tlb_flush || gen != s->vm_gen;
    v->tlb_flush = 0;
    s->vm_gen = gen;
    b->tlb_ctl = TLB_NOTHING;
    if (s->asid_gen == c->gen && !flush) return;
    if (s->asid_gen == c->gen && (svm_feat & SVMF_FLUSHASID)) { b->tlb_ctl = TLB_THIS_ASID; return; }
    if (c->next >= svm_asids) {
        c->gen++;
        c->next = 1;
        b->tlb_ctl = TLB_ALL_ASID;
    }
    b->asid = c->next++;
    s->asid_gen = c->gen;
    b->clean &= ~CL_ASID;
}

static void svm_put_dr(const uint64_t *d)
{
    __asm__ volatile (".byte 0x0f, 0x23, 0xc0" : : "a"(d[0]));     /* mov %rax, %db0 ... %db3 */
    __asm__ volatile (".byte 0x0f, 0x23, 0xc8" : : "a"(d[1]));
    __asm__ volatile (".byte 0x0f, 0x23, 0xd0" : : "a"(d[2]));
    __asm__ volatile (".byte 0x0f, 0x23, 0xd8" : : "a"(d[3]));
}

/* an event that the guest was just being given when it came out: again next time.  INT n, INT3 and INTO are not: rip
 * still stands at them */
static void svm_put_back(struct kvm_vcpu *v, struct vmcb *b)
{
    uint32_t i = b->exit_int;
    if (!(i & EV_VALID)) return;
    if ((i & EV_TYPE) == EV_INTR) {
        v->ev.irq = 1;
        v->ev.irq_nr = (uint8_t)i;
        v->ev.irq_soft = 0;
    } else if ((i & EV_TYPE) == EV_NMI) {
        v->ev.nmi = 1;
        v->ev.nmi_masked = 0;
    } else if ((i & EV_TYPE) == EV_EXCEPT && (i & EV_VEC) != 3 && (i & EV_VEC) != 4) {
        v->ev.exc = 1;
        v->ev.exc_nr = (uint8_t)i;
        v->ev.exc_has_err = (i & EV_ERR) != 0;
        v->ev.exc_err = b->exit_int_err;
    }
}

/* MOV to a control register, or from CR0 */
static int svm_cr(struct kvm_vcpu *v, struct vmcb *b, uint32_t code)
{
    int gpr = (int)(b->info1 & 15), bad = 0;
    if (!svm_decode || !(b->info1 >> 63)) return KX_EMUL;     /* LMSW, SMSW, CLTS */
    svm_sync(v);
    uint64_t val = v->r[gpr];
    int wide = (v->s.efer & X_EFER_LMA) && (v->s.seg[S_CS].ar & 0x2000);
    if (!wide) val = (uint32_t)val;
    switch (code) {
    case SX_CR0_READ: v->r[gpr] = wide ? v->s.cr0 : (uint32_t)v->s.cr0; break;
    case SX_CR0_SEL:
    case SX_CR0_WRITE: bad = kvm_set_cr0(v, val); break;
    case SX_CR0_WRITE + 4: bad = kvm_set_cr4(v, val); break;
    case SX_CR0_WRITE + 8:
        bad = val > 15;
        if (bad) break;
        bad = val < v->cr8 && !v->lapic;     /* lowered: the program has the APIC and may have an interrupt for it now */
        v->cr8 = val;
        kvm_skip(v, v->x.insn_len);
        return bad ? KX_TPR : KX_AGAIN;
    default: return KX_EMUL;
    }
    if (bad) kvm_gp(v);
    else kvm_skip(v, v->x.insn_len);
    return KX_AGAIN;
}

static int svm_dr(struct kvm_vcpu *v, struct vmcb *b, uint32_t code)
{
    int gpr = (int)(b->info1 & 15), wr = code >= SX_DR0_WRITE, n = (int)(code & 15);
    if (!svm_decode) return KX_EMUL;
    svm_sync(v);
    int wide = (v->s.efer & X_EFER_LMA) && (v->s.seg[S_CS].ar & 0x2000);
    if (n == 4 || n == 5) {                  /* other names of DR6 and DR7, unless CR4.DE */
        if (v->s.cr4 & 8) return KX_UD;
        n += 2;
    }
    if (wr) {
        uint64_t val = wide ? v->r[gpr] : (uint32_t)v->r[gpr];
        if (n >= 6 && val >> 32) { kvm_gp(v); return KX_AGAIN; }
        if (n < 4) v->s.dr[n] = val;
        else if (n == 6) v->s.dr6 = (val & 0xE00Full) | 0xFFFF0FF0ull;
        else v->s.dr7 = (val & 0xFFFF2BFFull) | 0x400;
        v->dirty |= KVD_SYS;
    } else {
        uint64_t val = n < 4 ? v->s.dr[n] : n == 6 ? v->s.dr6 : v->s.dr7;
        v->r[gpr] = wide ? val : (uint32_t)val;
    }
    kvm_skip(v, v->x.insn_len);
    return KX_AGAIN;
}

static int svm_io(struct kvm_vcpu *v, struct vmcb *b)
{
    uint32_t i = (uint32_t)b->info1;
    v->x.in = i & 1;
    v->x.str = (i >> 2) & 1;
    v->x.rep = (i >> 3) & 1;
    v->x.size = (i >> 4) & 7;                /* 1, 2 or 4 */
    v->x.port = (uint16_t)(i >> 16);
    v->x.insn_len = (int)(b->info2 - b->rip) & 15;
    return KX_IO;
}

static int svm_enter(struct kvm_vcpu *v)
{
    struct svm *s = v->arch;
    struct vmcb *b = s->b;
    if (v->dirty & KVD_SYS) svm_load(v, b);
    v->dirty = 0;
    svm_events(v, s, b);
    svm_asid(v, s, b);
    if (b->ncr3 != (uint64_t)(uintptr_t)v->vm->root) { b->ncr3 = (uint64_t)(uintptr_t)v->vm->root; b->clean &= ~CL_NPT; }
    if (b->tsc_offset != v->tsc_off) { b->tsc_offset = v->tsc_off; b->clean &= ~CL_ICPT; }
    if (!(svm_feat & SVMF_CLEAN)) b->clean = 0;
    b->rax = v->r[R_AX];
    b->rsp = v->r[R_SP];
    b->rip = v->rip;
    b->rflags = v->rflags;
    int aux = svm_has_aux && (uint32_t)v->tsc_aux != s->c->aux;
    svm_clgi();
    if (b->dr7 & 0xFF) svm_put_dr(v->s.dr);
    if (aux) kvm_wrmsr(SVM_MSR_TSC_AUX, (uint32_t)v->tsc_aux);
    kvm_svm_enter(v->r, (uint64_t)(uintptr_t)b, (uint64_t)(uintptr_t)s->c->host);
    if (aux) kvm_wrmsr(SVM_MSR_TSC_AUX, s->c->aux);
    svm_stgi();                              /* an NMI that ended the guest arrives here */

    uint32_t code = b->exit_code;
    v->x.hw = code;
    v->x.hw2 = b->info1;
    if (code == SX_INVALID || b->exit_code_hi == 0xFFFFFFFFu) {
        b->clean = 0;
        KLOG_KVM(KLOG_ERR, "the processor refused the guest's state: cr0 %llx cr4 %llx efer %llx rflags %llx cs %x ss %x cpl %u inj %x asid %u",
                 (unsigned long long)b->cr0, (unsigned long long)b->cr4, (unsigned long long)b->efer, (unsigned long long)b->rflags,
                 b->cs.attr, b->ss.attr, b->cpl, b->event_inj, b->asid);
        return KX_FAIL;
    }
    b->clean = CL_ALL & ~CL_INTR;
    v->r[R_AX] = b->rax;
    v->r[R_SP] = b->rsp;
    v->rip = b->rip;
    v->rflags = b->rflags;
    v->ev.shadow = b->int_state & IS_SHADOW;
    v->s_stale = 1;
    v->x.insn_len = b->next_rip > b->rip && b->next_rip - b->rip <= 15 ? (int)(b->next_rip - b->rip) : 0;
    svm_put_back(v, b);

    switch (code) {
    case SX_INTR: return KX_INTR;
    case SX_SMI: return KX_AGAIN;            /* the firmware had it at the STGI */
    case SX_NMI:
        svm_end(v);
        return KX_NMI;
    case SX_NPF:
        v->x.gpa = b->info2;
        v->x.write = (b->info1 >> 1) & 1;
        v->x.fetch = (b->info1 >> 4) & 1;
        v->x.gva_ok = 0;
        return KX_FAULT;
    case SX_VINTR: return KX_WINDOW;
    case SX_IOIO: return svm_io(v, b);
    case SX_MSR: return b->info1 & 1 ? KX_WRMSR : KX_RDMSR;
    case SX_CPUID: return KX_CPUID;
    case SX_HLT: return KX_HLT;
    case SX_PAUSE: return KX_PAUSE;
    case SX_VMMCALL: return KX_VMCALL;
    case SX_XSETBV: return KX_XSETBV;
    case SX_WBINVD: return KX_WBINVD;
    case SX_INVD: return KX_INVD;
    case SX_RDPMC: return KX_RDPMC;
    case SX_MONITOR: return KX_MONITOR;
    case SX_MWAIT:
    case SX_MWAIT + 1: return KX_MWAIT;
    case SX_IRET:                            /* the end of an NMI's handler; the IRET itself comes now */
        b->icpt[3] &= ~I3_IRET;
        b->clean &= ~CL_ICPT;
        s->iret_at = v->rip;
        return KX_AGAIN;
    case SX_EXCP + 1:                        /* #DB: DR6 is in the control block */
        if (v->guest_debug & (KVM_GUESTDBG_SINGLESTEP | KVM_GUESTDBG_USE_HW_BP)) return KX_DB;
        kvm_inject(v, 1, 0, 0);
        return KX_AGAIN;
    case SX_EXCP + 3: return KX_BP;
    case SX_EXCP + 17:
        kvm_inject(v, 17, 1, 0);
        return KX_AGAIN;
    case SX_EXCP + 18:                       /* the computer has a fault, not the guest */
        svm_end(v);
        KLOG_KVM(KLOG_ERR, "a machine check while a virtual machine ran");
        __asm__ volatile ("int $18");
        return KX_FAIL;
    case SX_SHUTDOWN:                        /* the control block is worth nothing now */
        svm_fresh(b);
        v->s_stale = 0;
        v->dirty = KVD_ALL;
        return KX_SHUTDOWN;
    }
    if (code < SX_DR0_READ || code == SX_CR0_SEL) return svm_cr(v, b, code);
    if (code < SX_EXCP) return svm_dr(v, b, code);
    return KX_UD;                            /* VMRUN and its like, SKINIT, RDPRU, RSM, INVLPGB ... */
}

/* ------------------------------------------------------------ what this processor's guests are told */
static void svm_guest_cpuid(struct kvm_cpuid_entry2 *e)
{
    uint32_t a, b, c, d;
    switch (e->function) {
    case 0x80000001u:                        /* no virtual machines in a guest, no IBS, OSVW, SKINIT, watchdog, LWP, node id, counters */
        e->ecx &= ~(1u << 2 | 1u << 9 | 1u << 10 | 1u << 12 | 1u << 13 | 1u << 15 | 1u << 19 | 1u << 23 | 1u << 24 | 1u << 26 |
                    1u << 27 | 1u << 28 | 1u << 29 | 1u << 30);
        if (!svm_has_aux) e->edx &= ~(1u << 27);
        break;
    case 0x80000008u:
        kvm_hcpuid(0x80000008u, 0, &a, &b, &c, &d);
        e->ebx = b & (1u << 0 | 1u << 2 | 1u << 12);                     /* CLZERO, XSAVEERPTR, IBPB */
        break;
    case 0x8000000Au:
        e->eax = e->ebx = e->ecx = e->edx = 0;
        break;
    }
}

/* AMD's own MSRs, as much of them as systems ask for */
static int svm_guest_rdmsr(struct kvm_vcpu *v, uint32_t msr, uint64_t *val)
{
    (void)v;
    switch (msr) {
    case 0xC0011029u:                        /* DE_CFG: LFENCE waits for what is before it */
        *val = 2;
        return 0;
    case SVM_MSR_VM_CR:                      /* switched off for good */
        *val = 0x18;
        return 0;
    case 0xC0010010u: case 0xC0010015u: case 0xC001001Fu:                            /* SYSCFG, HWCR, NB_CFG */
    case 0xC0010055u: case 0xC0010058u: case 0xC0010112u: case 0xC0010113u:          /* INT_PENDING, MMIO_CONF, TSEG */
    case 0xC0010140u: case 0xC0010141u:                                              /* OSVW */
    case 0xC0011020u: case 0xC0011021u: case 0xC0011022u: case 0xC0011023u:          /* LS_CFG, IC_CFG, DC_CFG */
    case 0xC0011028u: case 0xC001102Au: case 0xC001102Cu:                            /* FP_CFG, BU_CFG2, EX_CFG */
        *val = 0;
        return 0;
    }
    if (msr >= 0xC0010000u && msr <= 0xC0010007u) { *val = 0; return 0; }            /* the old counters */
    if (msr >= 0xC0010200u && msr <= 0xC001020Bu) { *val = 0; return 0; }
    if (msr >= 0xC0010061u && msr <= 0xC001006Bu) { *val = 0; return 0; }            /* power states */
    return 1;
}
static int svm_guest_wrmsr(struct kvm_vcpu *v, uint32_t msr, uint64_t val, int host)
{
    uint64_t had;
    (void)val;
    (void)host;
    if (msr == 0xC0010020u) return 0;                /* a microcode update */
    if (msr == 0x49 && svm_ibpb) {                   /* PRED_CMD */
        if (val & ~1ull) return 1;
        if (val) kvm_wrmsr(0x49, 1);
        return 0;
    }
    return svm_guest_rdmsr(v, msr, &had);            /* taken, and without effect */
}

static const struct kvm_ops svm_ops = {
    .name = "AMD-V",
    .pt_table = PTE_P | PTE_RW | PTE_US | PTE_A,
    .pt_leaf = PTE_P | PTE_RW | PTE_US | PTE_A | PTE_D,
    .pt_leaf_uc = PTE_P | PTE_RW | PTE_US | PTE_A | PTE_D | 0x18,
    .setup = svm_setup, .unsetup = svm_unsetup,
    .vm_init = svm_vm_init, .vm_free = svm_vm_free,
    .vcpu_init = svm_vcpu_init, .vcpu_free = svm_vcpu_free,
    .begin = svm_begin, .enter = svm_enter, .end = svm_end, .sync = svm_sync,
    .cpuid = svm_guest_cpuid, .rdmsr = svm_guest_rdmsr, .wrmsr = svm_guest_wrmsr,
};

const struct kvm_ops *kvm_svm_ops(void)
{
    uint32_t a, b, c, d;
    kvm_hcpuid(0, 0, &a, &b, &c, &d);
    int amd = b == 0x68747541u && d == 0x69746E65u && c == 0x444D4163u;      /* AuthenticAMD */
    int hygon = b == 0x6F677948u && d == 0x6E65476Eu && c == 0x656E6975u;    /* HygonGenuine */
    return amd || hygon ? &svm_ops : 0;
}
