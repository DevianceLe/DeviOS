/* kvm_vmx.c -- Intel VT-x for kvm.ko: VMX with extended page tables, unrestricted guest and VPIDs (every Core i since
 * 2010 has them).  kvm_int.h has the rules; the numbers below are those of Intel's manual, volume 3, appendices B and C.
 *
 * begin: CR4.VMXE, VMXON, VMPTRLD, the guest's own MSRs.  end: what the guest changed is read, VMCLEAR, VMXOFF, the
 * host's MSRs, descriptor table limits, debug registers.  A VMCS is therefore never current anywhere outside a session,
 * and every session starts with VMLAUNCH. */

/* the VMCS fields */
#define V_VPID          0x0000
#define V_G_SEL(i)      (0x0800 + 2 * (i))
#define V_H_ES          0x0C00
#define V_H_CS          0x0C02
#define V_H_SS          0x0C04
#define V_H_DS          0x0C06
#define V_H_FS          0x0C08
#define V_H_GS          0x0C0A
#define V_H_TR          0x0C0C
#define V_MSR_BITMAP    0x2004
#define V_TSC_OFF       0x2010
#define V_EPTP          0x201A
#define V_GPA           0x2400
#define V_LINK          0x2800
#define V_G_DEBUGCTL    0x2802
#define V_G_PAT         0x2804
#define V_G_EFER        0x2806
#define V_G_PDPTR(i)    (0x280A + 2 * (i))
#define V_H_PAT         0x2C00
#define V_H_EFER        0x2C02
#define V_PIN           0x4000
#define V_PROC          0x4002
#define V_EXC           0x4004
#define V_CR3_CNT       0x400A
#define V_EXIT          0x400C
#define V_EXIT_ST_CNT   0x400E
#define V_EXIT_LD_CNT   0x4010
#define V_ENTRY         0x4012
#define V_ENTRY_LD_CNT  0x4014
#define V_INTR          0x4016
#define V_INTR_ERR      0x4018
#define V_INTR_LEN      0x401A
#define V_PROC2         0x401E
#define V_ERR           0x4400
#define V_REASON        0x4402
#define V_X_INTR        0x4404
#define V_X_INTR_ERR    0x4406
#define V_IDT_VEC       0x4408
#define V_IDT_ERR       0x440A
#define V_X_LEN         0x440C
#define V_G_LIM(i)      (0x4800 + 2 * (i))
#define V_G_GDT_LIM     0x4810
#define V_G_IDT_LIM     0x4812
#define V_G_AR(i)       (0x4814 + 2 * (i))
#define V_G_INTB        0x4824
#define V_G_ACT         0x4826
#define V_G_SYSCS       0x482A
#define V_H_SYSCS       0x4C00
#define V_CR0_MASK      0x6000
#define V_CR4_MASK      0x6002
#define V_CR0_SHADOW    0x6004
#define V_CR4_SHADOW    0x6006
#define V_QUAL          0x6400
#define V_GLA           0x640A
#define V_G_CR0         0x6800
#define V_G_CR3         0x6802
#define V_G_CR4         0x6804
#define V_G_BASE(i)     (0x6806 + 2 * (i))
#define V_G_GDT         0x6816
#define V_G_IDT         0x6818
#define V_G_DR7         0x681A
#define V_G_RSP         0x681C
#define V_G_RIP         0x681E
#define V_G_FLAGS       0x6820
#define V_G_PDBG        0x6822
#define V_G_SYSESP      0x6824
#define V_G_SYSEIP      0x6826
#define V_H_CR0         0x6C00
#define V_H_CR3         0x6C02
#define V_H_CR4         0x6C04
#define V_H_FSB         0x6C06
#define V_H_GSB         0x6C08
#define V_H_TRB         0x6C0A
#define V_H_GDT         0x6C0C
#define V_H_IDT         0x6C0E
#define V_H_SYSESP      0x6C10
#define V_H_SYSEIP      0x6C12
#define V_H_RSP         0x6C14
#define V_H_RIP         0x6C16

#define PROC_WINDOW     0x4u
#define PROC_NMIWIN     0x400000u
/* the CR0 bits the guest changes without us, and the CR4 ones */
#define VX_CR0_OWN      (X_CR0_TS | X_CR0_MP | X_CR0_EM | X_CR0_WP | X_CR0_AM)
#define VX_CR4_OWN      0x1078Eull              /* PVI TSD DE, PGE PCE OSFXSR OSXMMEXCPT, FSGSBASE */

static struct {
    uint32_t rev, pin, proc, proc2, exit, entry;
    uint64_t eptcap;
    void *mem;                                  /* a VMXON region per CPU, then the MSR bitmap */
    uint8_t *bitmap;
    uint64_t vpids[64];                         /* VPIDs in use */
    kspinlock lock;
} vx;
struct vx_host {                                /* a CPU's own values, read once: they never change */
    int known;
    uint64_t star, lstar, cstar, sfmask, kgs, aux, pat, efer, trb;
    uint16_t tr;
    uint64_t vm;                                /* the machine that ran here last (its number) */
} vx_host[SMP_MAX_CPUS];

/* What a guest could read out of the processor that is not its own (Intel's advisories SA-00115, SA-00161, SA-00233): vx_forget */
static int vx_ibpb;                             /* branch history can be cleared (PRED_CMD) */
static int vx_l1d;                              /* the first-level cache has to be, before a guest runs (FLUSH_CMD) */
static int vx_verw;                             /* or only the small buffers (VERW) */
static uint64_t vx_vms;

struct vx_vm { uint64_t nr, seen[SMP_MAX_CPUS]; };  /* its number (no two have the same); vm->gen at the CPU's last INVEPT; ~0 = never */
struct vx_vcpu {
    uint64_t *vmcs;
    uint32_t vpid, proc;
    int launched, cpu;
    uint8_t gdt[10], idt[10];                   /* the host's, as sgdt/sidt gave them */
    uint16_t ds, es, fs, gs;
    int first;
};

static const uint8_t vx_seg[S_N] = { 0, 1, 2, 3, 4, 5, 7, 6 };         /* S_* -> VMX's order: ES CS SS DS FS GS LDTR TR */

/* long vmx_go(uint64_t r[16], long launched): into the guest and back.  0 = the guest ran, 1 = the entry was refused */
long vmx_go(uint64_t *r, long launched);
__asm__(
    ".text\n"
    ".type vmx_go, @function\n"
    "vmx_go:\n"
    "    push %rbp\n    push %rbx\n    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
    "    push %rdi\n"
    "    mov $0x6C14, %eax\n"
    "    vmwrite %rsp, %rax\n"
    "    lea vmx_back(%rip), %rcx\n"
    "    mov $0x6C16, %eax\n"
    "    vmwrite %rcx, %rax\n"
    "    test %rsi, %rsi\n"
    "    mov 0(%rdi), %rax\n    mov 8(%rdi), %rcx\n    mov 16(%rdi), %rdx\n    mov 24(%rdi), %rbx\n"
    "    mov 40(%rdi), %rbp\n    mov 48(%rdi), %rsi\n"
    "    mov 64(%rdi), %r8\n    mov 72(%rdi), %r9\n    mov 80(%rdi), %r10\n    mov 88(%rdi), %r11\n"
    "    mov 96(%rdi), %r12\n    mov 104(%rdi), %r13\n    mov 112(%rdi), %r14\n    mov 120(%rdi), %r15\n"
    "    mov 56(%rdi), %rdi\n"
    "    jnz 1f\n"
    "    vmlaunch\n"
    "    jmp 2f\n"
    "1:  vmresume\n"
    "2:  pop %rdi\n"
    "    mov $1, %eax\n"
    "    jmp 3f\n"
    "vmx_back:\n"
    "    push %rdi\n"
    "    mov 8(%rsp), %rdi\n"
    "    mov %rax, 0(%rdi)\n    mov %rcx, 8(%rdi)\n    mov %rdx, 16(%rdi)\n    mov %rbx, 24(%rdi)\n"
    "    mov %rbp, 40(%rdi)\n    mov %rsi, 48(%rdi)\n"
    "    mov %r8, 64(%rdi)\n    mov %r9, 72(%rdi)\n    mov %r10, 80(%rdi)\n    mov %r11, 88(%rdi)\n"
    "    mov %r12, 96(%rdi)\n    mov %r13, 104(%rdi)\n    mov %r14, 112(%rdi)\n    mov %r15, 120(%rdi)\n"
    "    pop %rax\n"
    "    mov %rax, 56(%rdi)\n"
    "    pop %rdi\n"
    "    xor %eax, %eax\n"
    "    xor %ecx, %ecx\n    xor %edx, %edx\n    xor %esi, %esi\n"
    "3:  pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n    pop %rbx\n    pop %rbp\n"
    "    ret\n"
    ".size vmx_go, .-vmx_go\n");

static inline uint64_t vmr(uint64_t f)
{
    uint64_t v = 0;
    __asm__ volatile ("vmread %1, %0" : "=r"(v) : "r"(f) : "cc");
    return v;
}
static inline void vmw(uint64_t f, uint64_t v)
{
    __asm__ volatile ("vmwrite %1, %0" : : "r"(f), "r"(v) : "cc");
}
static inline int vm_op_ok(void)                /* after VMXON, VMPTRLD: CF or ZF = failed */
{
    uint64_t f;
    __asm__ volatile ("pushfq\n\tpop %0" : "=r"(f));
    return !(f & 0x41);
}

/* ------------------------------------------------------------ setup */
static uint32_t vx_ctl(uint32_t want, uint32_t opt, uint32_t msr, int *bad)
{
    uint64_t c = kvm_rdmsr(msr);
    uint32_t must = (uint32_t)c, may = (uint32_t)(c >> 32), v = ((want | opt) & may) | must;
    if ((v & want) != want) *bad = 1;
    return v;
}

static void vx_bit(int high, int wr, uint32_t idx)
{
    uint8_t *b = vx.bitmap + (high ? 1024 : 0) + (wr ? 2048 : 0);
    b[idx >> 3] &= (uint8_t)~(1u << (idx & 7));
}

static int vx_setup(char *why, int cap)
{
    uint64_t fc = kvm_rdmsr(0x3A), basic = kvm_rdmsr(0x480);
    if ((fc & 1) && !(fc & 4)) {
        ksnprintf(why, (size_t)cap, "virtualization is switched off in this computer's setup (BIOS)");
        return -ENODEV;
    }
    int bad = 0, t = (basic >> 55) & 1;
    vx.rev = (uint32_t)basic & 0x7FFFFFFF;
    vx.pin = vx_ctl(0x1 | 0x8 | 0x20, 0, t ? 0x48D : 0x481, &bad);
    vx.proc = vx_ctl(0x8 | 0x80 | 0x400 | 0x800 | 0x80000 | 0x100000 | 0x1000000 | 0x10000000 | 0x20000000 | 0x80000000u, 0,
                     t ? 0x48E : 0x482, &bad);
    if (vx.proc & (0x8000 | 0x10000)) bad = 1;  /* CR3 accesses must not exit (every processor with EPT can do that) */
    vx.proc2 = bad ? 0 : vx_ctl(0x2 | 0x20 | 0x80, 0x8 | 0x40 | 0x1000, 0x48B, &bad);
    vx.exit = vx_ctl(0x4 | 0x200 | 0x40000 | 0x80000 | 0x100000 | 0x200000, 0, t ? 0x48F : 0x483, &bad);
    vx.entry = vx_ctl(0x4 | 0x4000 | 0x8000, 0, t ? 0x490 : 0x484, &bad) & ~0x200u;
    vx.eptcap = bad ? 0 : kvm_rdmsr(0x48C);
    /* 4-level walk, write-back tables, INVEPT, INVVPID */
    if (bad || (vx.eptcap & 0x100104040ull) != 0x100104040ull || !(vx.eptcap & 0x6000000)) {
        ksnprintf(why, (size_t)cap, "this processor's VT-x is too old (no unrestricted guest)");
        return -ENODEV;
    }
    int n = smp_cpus();
    vx.mem = kalloc_aligned_pages(n + 1);
    if (!vx.mem) { ksnprintf(why, (size_t)cap, "out of memory"); return -ENODEV; }
    for (int i = 0; i < n; i++) *(uint32_t *)((uint8_t *)vx.mem + 4096 * i) = vx.rev;
    vx.bitmap = (uint8_t *)vx.mem + 4096 * n;
    memset(vx.bitmap, 0xFF, 4096);
    vx_bit(0, 0, 0x10);
    for (uint32_t m = 0x174; m <= 0x176; m++) { vx_bit(0, 0, m); vx_bit(0, 1, m); }
    for (uint32_t m = 0x100; m <= 0x102; m++) { vx_bit(1, 0, m); vx_bit(1, 1, m); }
    vx.vpids[0] = 1;
    memset(vx_host, 0, sizeof vx_host);
    uint32_t a, b, c, d;
    kvm_hcpuid(7, 0, &a, &b, &c, &d);
    uint64_t safe = d & (1u << 29) ? kvm_rdmsr(0x10A) : 0;      /* ARCH_CAPABILITIES: what this one does not suffer from */
    vx_ibpb = (d >> 26) & 1;
    vx_l1d = ((d >> 28) & 1) && !(safe & 1) && !(safe & 8);
    vx_verw = ((d >> 10) & 1) && !(safe & 0x20);
    KLOG_KVM(KLOG_INFO, "before a guest runs: %s cleared; between two machines: %s", vx_l1d ? "the first-level cache is" : vx_verw ? "the small buffers are" : "nothing is",
             vx_ibpb ? "the branch history too" : "nothing");
    return 0;
}

/* at the start of a session: the program and the kernel were on this processor before, or another machine */
static void vx_forget(struct vx_host *h, struct kvm_vm *vm)
{
    uint64_t nr = ((struct vx_vm *)vm->arch)->nr;
    if (h->vm != nr) {
        if (h->vm && vx_ibpb) kvm_wrmsr(0x49, 1);
        h->vm = nr;
    }
    if (vx_l1d) kvm_wrmsr(0x10B, 1);
    else if (vx_verw) {
        uint16_t ds = 0;
        __asm__ volatile ("verw %0" : : "m"(ds) : "cc");
    }
}
static void vx_unsetup(void)
{
    kfree_aligned_pages(vx.mem);
    vx.mem = 0;
}

static int vx_vm_init(struct kvm_vm *vm)
{
    struct vx_vm *a = kmalloc(sizeof *a);
    if (!a) return -ENOMEM;
    memset(a, 0xFF, sizeof *a);                 /* the tables' address may have been another machine's: flush first */
    a->nr = ++vx_vms;
    vm->arch = a;
    return 0;
}
static void vx_vm_free(struct kvm_vm *vm) { kmfree(vm->arch); vm->arch = 0; }

static int vx_vcpu_init(struct kvm_vcpu *v)
{
    struct vx_vcpu *a = kzalloc(sizeof *a);
    if (!a) return -ENOMEM;
    a->vmcs = kalloc_aligned_pages(1);
    kspin_lock(&vx.lock);
    for (uint32_t i = 1; i < 4096 && !a->vpid; i++)
        if (!(vx.vpids[i >> 6] & (1ull << (i & 63)))) { vx.vpids[i >> 6] |= 1ull << (i & 63); a->vpid = i; }
    kspin_unlock(&vx.lock);
    if (!a->vmcs || !a->vpid) { kfree_aligned_pages(a->vmcs); kmfree(a); return -ENOMEM; }
    *(uint32_t *)a->vmcs = vx.rev;
    a->first = 1;
    a->cpu = -1;
    v->arch = a;
    return 0;
}
static void vx_vcpu_free(struct kvm_vcpu *v)
{
    struct vx_vcpu *a = v->arch;
    if (!a) return;
    kspin_lock(&vx.lock);
    vx.vpids[a->vpid >> 6] &= ~(1ull << (a->vpid & 63));
    kspin_unlock(&vx.lock);
    kfree_aligned_pages(a->vmcs);
    kmfree(a);
    v->arch = 0;
}

/* ------------------------------------------------------------ on and off */
static int vx_on(int cpu, struct vx_vcpu *a)
{
    uint64_t cr4, pa = (uint64_t)(uintptr_t)vx.mem + 4096ull * (uint64_t)cpu, fc = kvm_rdmsr(0x3A);
    if (!(fc & 1)) kvm_wrmsr(0x3A, fc | 5);     /* the firmware left the choice to us */
    else if (!(fc & 4)) return -EIO;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 | X_CR4_VMXE));
    uint8_t bad;
    __asm__ volatile ("vmxon %1\n\tsetbe %0" : "=q"(bad) : "m"(pa) : "cc", "memory");
    if (!bad) {
        uint64_t vp = (uint64_t)(uintptr_t)a->vmcs;
        __asm__ volatile ("vmptrld %1\n\tsetbe %0" : "=q"(bad) : "m"(vp) : "cc", "memory");
        if (!bad) return 0;
        __asm__ volatile ("vmxoff" : : : "cc");
    }
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 & ~X_CR4_VMXE));
    return -EIO;
}
static void vx_off(struct vx_vcpu *a)
{
    uint64_t vp = (uint64_t)(uintptr_t)a->vmcs, cr4;
    __asm__ volatile ("vmclear %0" : : "m"(vp) : "cc", "memory");
    __asm__ volatile ("vmxoff" : : : "cc", "memory");
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 & ~X_CR4_VMXE));
}

static void vx_host_know(int cpu)
{
    struct vx_host *h = &vx_host[cpu];
    uint8_t g[10];
    h->star = kvm_rdmsr(0xC0000081);
    h->lstar = kvm_rdmsr(0xC0000082);
    h->cstar = kvm_rdmsr(0xC0000083);
    h->sfmask = kvm_rdmsr(0xC0000084);
    h->kgs = kvm_rdmsr(0xC0000102);
    h->aux = (vx.proc2 & 8) ? kvm_rdmsr(0xC0000103) : 0;
    h->pat = kvm_rdmsr(0x277);
    h->efer = kvm_rdmsr(0xC0000080);
    __asm__ volatile ("str %0" : "=r"(h->tr));
    __asm__ volatile ("sgdt %0" : "=m"(g));
    uint64_t gb;
    memcpy(&gb, g + 2, 8);
    const uint64_t *d = (const uint64_t *)(uintptr_t)(gb + (h->tr & ~7u));
    h->trb = ((d[0] >> 16) & 0xFFFFFF) | ((d[0] >> 56) & 0xFF) << 24 | (d[1] & 0xFFFFFFFFull) << 32;
    h->known = 1;
}

/* ------------------------------------------------------------ the guest's registers, in and out */
static void vx_load_regs(struct kvm_vcpu *v)
{
    vmw(V_G_RIP, v->rip);
    vmw(V_G_RSP, v->r[R_SP]);
    vmw(V_G_FLAGS, (v->rflags & 0x3F7FD5ull) | 2);
    vmw(V_G_INTB, (uint64_t)(v->ev.shadow & 3) | (v->ev.nmi_masked ? 8 : 0));
    /* a single step's trap waits behind an STI or MOV SS shadow (the entry checks that they agree) */
    vmw(V_G_PDBG, (v->ev.shadow & 3) && (v->rflags & 0x100) ? 0x4000 : 0);
}

/* what the VMCS does not have: these MSRs and the debug registers, at a session's start and when v->s changed */
static void vx_load_msrs(struct kvm_vcpu *v)
{
    struct kvm_sys *s = &v->s;
    kvm_wrmsr(0xC0000081, s->star);
    kvm_wrmsr(0xC0000082, s->lstar);
    kvm_wrmsr(0xC0000083, s->cstar);
    kvm_wrmsr(0xC0000084, s->sfmask);
    kvm_wrmsr(0xC0000102, s->kernel_gs_base);
    if (vx.proc2 & 8) kvm_wrmsr(0xC0000103, v->tsc_aux);
    __asm__ volatile ("mov %0, %%db0" : : "r"(s->dr[0]));
    __asm__ volatile ("mov %0, %%db1" : : "r"(s->dr[1]));
    __asm__ volatile ("mov %0, %%db2" : : "r"(s->dr[2]));
    __asm__ volatile ("mov %0, %%db3" : : "r"(s->dr[3]));
    __asm__ volatile ("mov %0, %%db6" : : "r"(s->dr6));
}

static void vx_read_msrs(struct kvm_vcpu *v)
{
    struct kvm_sys *s = &v->s;
    __asm__ volatile ("mov %%db0, %0" : "=r"(s->dr[0]));
    __asm__ volatile ("mov %%db1, %0" : "=r"(s->dr[1]));
    __asm__ volatile ("mov %%db2, %0" : "=r"(s->dr[2]));
    __asm__ volatile ("mov %%db3, %0" : "=r"(s->dr[3]));
    __asm__ volatile ("mov %%db6, %0" : "=r"(s->dr6));
    s->kernel_gs_base = kvm_rdmsr(0xC0000102);
}

static void vx_load_sys(struct kvm_vcpu *v)
{
    struct kvm_sys *s = &v->s;
    for (int i = 0; i < S_N; i++) {
        struct kvm_seg *g = &s->seg[i];
        int k = vx_seg[i];
        uint32_t ar = g->ar;
        if (i < S_TR) { if (!g->unus) ar |= 1; }            /* accessed */
        if (i == S_TR) ar = (ar & ~0xFu) | ((ar & 0xF) == 3 && !(s->efer & X_EFER_LMA) ? 3 : 11) | 0x80;    /* busy */
        if (g->unus && i != S_TR && i != S_CS) ar |= 0x10000;
        vmw(V_G_SEL(k), g->sel);
        vmw(V_G_BASE(k), g->base);
        vmw(V_G_LIM(k), g->limit);
        vmw(V_G_AR(k), ar);
    }
    vmw(V_G_GDT, s->gdt_base); vmw(V_G_GDT_LIM, s->gdt_limit);
    vmw(V_G_IDT, s->idt_base); vmw(V_G_IDT_LIM, s->idt_limit);
    vmw(V_G_CR0, (s->cr0 & ~(X_CR0_CD | X_CR0_NW)) | X_CR0_NE);         /* CD would make all its memory uncached */
    vmw(V_CR0_SHADOW, s->cr0);
    vmw(V_G_CR3, s->cr3);
    vmw(V_G_CR4, s->cr4 | X_CR4_VMXE);
    vmw(V_CR4_SHADOW, s->cr4);
    for (int i = 0; i < 4; i++) vmw(V_G_PDPTR(i), s->pdptr[i]);
    vmw(V_G_EFER, s->efer);
    vmw(V_ENTRY, vx.entry | ((s->efer & X_EFER_LMA) ? 0x200u : 0));
    vmw(V_G_PAT, s->pat);
    vmw(V_G_DR7, s->dr7);
    vmw(V_G_DEBUGCTL, 0);
    vmw(V_G_SYSCS, s->sysenter_cs);
    vmw(V_G_SYSESP, s->sysenter_esp);
    vmw(V_G_SYSEIP, s->sysenter_eip);
    vmw(V_TSC_OFF, v->tsc_off);
    vx_load_msrs(v);
}

/* the VMCS is current on this CPU: what the guest may have changed by itself */
static void vx_read_sys(struct kvm_vcpu *v)
{
    struct kvm_sys *s = &v->s;
    for (int i = 0; i < S_N; i++) {
        struct kvm_seg *g = &s->seg[i];
        int k = vx_seg[i];
        uint32_t ar = (uint32_t)vmr(V_G_AR(k));
        g->sel = (uint16_t)vmr(V_G_SEL(k));
        g->base = vmr(V_G_BASE(k));
        g->limit = (uint32_t)vmr(V_G_LIM(k));
        g->ar = (uint16_t)(ar & 0xF0FF);
        g->unus = (ar >> 16) & 1;
    }
    s->gdt_base = vmr(V_G_GDT); s->gdt_limit = (uint32_t)vmr(V_G_GDT_LIM);
    s->idt_base = vmr(V_G_IDT); s->idt_limit = (uint32_t)vmr(V_G_IDT_LIM);
    s->cr0 = (vmr(V_CR0_SHADOW) & ~VX_CR0_OWN) | (vmr(V_G_CR0) & VX_CR0_OWN);
    s->cr3 = vmr(V_G_CR3);
    s->cr4 = (vmr(V_CR4_SHADOW) & ~VX_CR4_OWN) | (vmr(V_G_CR4) & VX_CR4_OWN);
    s->efer = vmr(V_G_EFER);
    for (int i = 0; i < 4; i++) s->pdptr[i] = vmr(V_G_PDPTR(i));
    s->dr7 = vmr(V_G_DR7);
    s->sysenter_cs = vmr(V_G_SYSCS);
    s->sysenter_esp = vmr(V_G_SYSESP);
    s->sysenter_eip = vmr(V_G_SYSEIP);
    v->s_stale = 0;
}

static void vx_sync(struct kvm_vcpu *v)
{
    if (!v->s_stale) return;
    if (v->hw_on) {
        vx_read_msrs(v);
        vx_read_sys(v);
        return;
    }
    if (vx_on(smp_cpu_index(), v->arch)) { KLOG_KVM(KLOG_ERR, "a virtual CPU's registers could not be read"); return; }
    vx_read_sys(v);
    vx_off(v->arch);
}

/* ------------------------------------------------------------ a session */
static void vx_constant(struct kvm_vcpu *v)     /* what never changes in this vCPU's VMCS */
{
    struct vx_vcpu *a = v->arch;
    uint64_t c;
    vmw(V_VPID, a->vpid);
    vmw(V_LINK, ~0ull);
    vmw(V_PIN, vx.pin);
    a->proc = vx.proc;
    vmw(V_PROC, a->proc);
    vmw(V_PROC2, vx.proc2);
    vmw(V_EXIT, vx.exit);
    vmw(V_EXC, 1u << 1 | 1u << 17 | 1u << 18);  /* #DB and #AC (a guest can make them endless), #MC (the computer's) */
    vmw(0x4006, 0); vmw(0x4008, 0);
    vmw(V_CR3_CNT, 0);
    vmw(V_EXIT_ST_CNT, 0); vmw(V_EXIT_LD_CNT, 0); vmw(V_ENTRY_LD_CNT, 0);
    vmw(V_MSR_BITMAP, (uint64_t)(uintptr_t)vx.bitmap);
    vmw(V_EPTP, (uint64_t)(uintptr_t)v->vm->root | 6 | 3 << 3);
    vmw(V_CR0_MASK, ~VX_CR0_OWN);
    vmw(V_CR4_MASK, ~VX_CR4_OWN);
    vmw(V_G_ACT, 0);
    vmw(V_INTR, 0);
    vmw(V_H_CS, 0x08); vmw(V_H_SS, 0x10);
    vmw(V_H_DS, 0); vmw(V_H_ES, 0); vmw(V_H_FS, 0); vmw(V_H_GS, 0);
    vmw(V_H_FSB, 0); vmw(V_H_GSB, 0);
    vmw(V_H_SYSCS, 0); vmw(V_H_SYSESP, 0); vmw(V_H_SYSEIP, 0);
    __asm__ volatile ("mov %%cr0, %0" : "=r"(c));
    vmw(V_H_CR0, c);
    __asm__ volatile ("mov %%cr3, %0" : "=r"(c));
    vmw(V_H_CR3, c);
}

static int vx_begin(struct kvm_vcpu *v)
{
    struct vx_vcpu *a = v->arch;
    int cpu = smp_cpu_index();
    struct vx_host *h = &vx_host[cpu];
    if (!h->known) vx_host_know(cpu);
    __asm__ volatile ("sgdt %0" : "=m"(a->gdt));
    __asm__ volatile ("sidt %0" : "=m"(a->idt));
    __asm__ volatile ("mov %%ds, %0" : "=r"(a->ds));
    __asm__ volatile ("mov %%es, %0" : "=r"(a->es));
    __asm__ volatile ("mov %%fs, %0" : "=r"(a->fs));
    __asm__ volatile ("mov %%gs, %0" : "=r"(a->gs));
    if (a->first) {                             /* a VMCS needs one VMCLEAR before its first use */
        uint64_t vp = (uint64_t)(uintptr_t)a->vmcs, pa = (uint64_t)(uintptr_t)vx.mem + 4096ull * (uint64_t)cpu, cr4, fc = kvm_rdmsr(0x3A);
        uint8_t bad;
        if (!(fc & 1)) kvm_wrmsr(0x3A, fc | 5);
        else if (!(fc & 4)) { v->x.hw = fc; return -EIO; }
        __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
        __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 | X_CR4_VMXE));
        __asm__ volatile ("vmxon %1\n\tsetbe %0" : "=q"(bad) : "m"(pa) : "cc", "memory");
        if (!bad) {
            __asm__ volatile ("vmclear %0" : : "m"(vp) : "cc", "memory");
            __asm__ volatile ("vmxoff" : : : "cc");
        }
        __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4));
        if (bad) { v->x.hw = 1; return -EIO; }
    }
    if (vx_on(cpu, a)) { v->x.hw = 2; return -EIO; }
    v->hw_on = 1;
    a->launched = 0;
    if (a->first) {
        vx_constant(v);
        a->first = 0;
        v->dirty = KVD_ALL;
    }
    if (a->cpu != cpu) {                        /* this CPU's own things */
        uint64_t c;
        __asm__ volatile ("mov %%cr4, %0" : "=r"(c));
        vmw(V_H_CR4, c);
        vmw(V_H_TR, h->tr & ~7u);
        vmw(V_H_TRB, h->trb);
        uint64_t b;
        memcpy(&b, a->gdt + 2, 8);
        vmw(V_H_GDT, b);
        memcpy(&b, a->idt + 2, 8);
        vmw(V_H_IDT, b);
        vmw(V_H_PAT, h->pat);
        vmw(V_H_EFER, h->efer);
        a->cpu = cpu;
    }
    if (!(v->dirty & KVD_SYS)) vx_load_msrs(v);
    if (v->last_cpu != cpu) v->tlb_flush = 1;
    vx_forget(h, v->vm);
    return 0;
}

/* everything of the host back, virtualization off */
static void vx_end(struct kvm_vcpu *v)
{
    if (!v->hw_on) return;
    struct vx_vcpu *a = v->arch;
    struct vx_host *h = &vx_host[a->cpu];
    if (!(v->dirty & KVD_SYS)) vx_read_msrs(v); /* (dirty: v->s is newer, the CPU never got it) */
    vx_off(a);
    kvm_wrmsr(0xC0000081, h->star);
    kvm_wrmsr(0xC0000082, h->lstar);
    kvm_wrmsr(0xC0000083, h->cstar);
    kvm_wrmsr(0xC0000084, h->sfmask);
    kvm_wrmsr(0xC0000102, h->kgs);
    if (vx.proc2 & 8) kvm_wrmsr(0xC0000103, h->aux);
    __asm__ volatile ("lgdt %0" : : "m"(a->gdt));       /* a VM exit leaves both limits at 0xFFFF */
    __asm__ volatile ("lidt %0" : : "m"(a->idt));
    if (a->ds) __asm__ volatile ("mov %0, %%ds" : : "r"((uint32_t)a->ds));
    if (a->es) __asm__ volatile ("mov %0, %%es" : : "r"((uint32_t)a->es));
    if (a->fs) __asm__ volatile ("mov %0, %%fs" : : "r"((uint32_t)a->fs));
    if (a->gs) __asm__ volatile ("mov %0, %%gs" : : "r"((uint32_t)a->gs));
    v->hw_on = 0;
}

struct vx_inv { uint64_t a, b; };
static void vx_flush(struct kvm_vcpu *v, int cpu)
{
    struct vx_vm *m = v->vm->arch;
    struct vx_vcpu *a = v->arch;
    uint64_t gen = __atomic_load_n(&v->vm->gen, __ATOMIC_SEQ_CST);
    if (m->seen[cpu] != gen) {
        struct vx_inv d = { (uint64_t)(uintptr_t)v->vm->root | 6 | 3 << 3, 0 };
        uint64_t type = (vx.eptcap & 0x2000000) ? 1 : 2;
        __asm__ volatile ("invept %0, %1" : : "m"(d), "r"(type) : "cc", "memory");
        m->seen[cpu] = gen;
    }
    if (v->tlb_flush) {
        struct vx_inv d = { a->vpid, 0 };
        uint64_t type = (vx.eptcap & (1ull << 41)) ? 1 : 2;
        __asm__ volatile ("invvpid %0, %1" : : "m"(d), "r"(type) : "cc", "memory");
        v->tlb_flush = 0;
    }
}

/* what waits goes in, or an exit is asked for when it can */
static void vx_inject(struct kvm_vcpu *v)
{
    struct vx_vcpu *a = v->arch;
    struct kvm_ev *e = &v->ev;
    uint32_t info = 0, proc = vx.proc;
    if (e->exc) {
        int soft = e->exc_nr == 3 || e->exc_nr == 4;
        info = 0x80000000u | e->exc_nr | (soft ? 6u : 3u) << 8;
        if (e->exc_has_err && (v->s.cr0 & X_CR0_PE)) { info |= 0x800; vmw(V_INTR_ERR, e->exc_err); }
        if (soft) vmw(V_INTR_LEN, e->soft_len ? e->soft_len : 1);
        e->exc = 0;
        /* the guest's own frame gets RF set for a fault, as the processor does it */
        if (!soft && e->exc_nr != 1 && e->exc_nr != 8) vmw(V_G_FLAGS, vmr(V_G_FLAGS) | 0x10000);
    } else if (e->nmi && !e->nmi_masked && !e->shadow) {
        info = 0x80000000u | 2 | 2u << 8;
        e->nmi = 0;
    } else if (e->irq && (e->irq_soft || ((v->rflags & X_FL_IF) && !e->shadow))) {
        info = 0x80000000u | e->irq_nr | (e->irq_soft ? 4u : 0u) << 8;
        if (e->irq_soft) vmw(V_INTR_LEN, e->soft_len ? e->soft_len : 2);
        e->irq = 0;
        e->irq_soft = 0;
    }
    vmw(V_INTR, info);
    if (e->irq || e->want_window) proc |= PROC_WINDOW;
    if (e->nmi) proc |= PROC_NMIWIN;
    if (proc != a->proc) { a->proc = proc; vmw(V_PROC, proc); }
}

/* an exit in the middle of a delivery: it waits again */
static void vx_requeue(struct kvm_vcpu *v)
{
    uint32_t i = (uint32_t)vmr(V_IDT_VEC);
    struct kvm_ev *e = &v->ev;
    if (!(i & 0x80000000u)) return;
    switch ((i >> 8) & 7) {
    case 0: case 4:
        e->irq = 1; e->irq_nr = (uint8_t)i; e->irq_soft = ((i >> 8) & 7) == 4;
        if (e->irq_soft) e->soft_len = (uint8_t)vmr(V_X_LEN);
        break;
    case 2:
        e->nmi = 1;
        e->nmi_masked = 0;
        vmw(V_G_INTB, vmr(V_G_INTB) & ~8ull);
        break;
    case 3: case 5: case 6:
        e->exc = 1; e->exc_nr = (uint8_t)i; e->exc_has_err = (i >> 11) & 1;
        if (e->exc_has_err) e->exc_err = (uint32_t)vmr(V_IDT_ERR);
        e->soft_len = ((i >> 8) & 7) != 3 ? (uint8_t)vmr(V_X_LEN) : 0;
        break;
    }
}

static int vx_cr(struct kvm_vcpu *v, uint64_t q)
{
    int cr = q & 15, type = (q >> 4) & 3, reg = (q >> 8) & 15, r = 0;
    vx_sync(v);
    uint64_t val = v->r[reg];
    if (type == 0) {
        if (!(v->s.efer & X_EFER_LMA) || !(v->s.seg[S_CS].ar & 0x2000)) val &= 0xFFFFFFFFull;
        if (cr == 0) r = kvm_set_cr0(v, val);
        else if (cr == 3) r = kvm_set_cr3(v, val);
        else if (cr == 4) r = kvm_set_cr4(v, val);
        else if (cr == 8) {
            if (val >> 4) r = 1;
            else {
                int lower = val < v->cr8;
                v->cr8 = val;
                kvm_skip(v, v->x.insn_len);
                return lower ? KX_TPR : KX_AGAIN;
            }
        } else return KX_UD;
    } else if (type == 1) {
        v->r[reg] = cr == 3 ? v->s.cr3 : cr == 8 ? v->cr8 : cr == 0 ? v->s.cr0 : v->s.cr4;
        if (reg == R_SP) v->dirty |= KVD_REGS;
    } else if (type == 2) {
        v->s.cr0 &= ~X_CR0_TS;
        v->dirty |= KVD_SYS;
    } else r = kvm_set_cr0(v, (v->s.cr0 & ~0xEull) | ((q >> 16) & 0xF));       /* LMSW: PE is only ever set */
    if (r == 2) return KX_NEED;
    if (r) { kvm_gp(v); return KX_AGAIN; }
    kvm_skip(v, v->x.insn_len);
    return KX_AGAIN;
}

static int vx_enter(struct kvm_vcpu *v)
{
    struct vx_vcpu *a = v->arch;
    struct kvm_x *x = &v->x;
    uint64_t cr2;
    if (v->dirty & KVD_SYS) { vx_load_sys(v); vx_load_regs(v); }
    else if (v->dirty) vx_load_regs(v);
    v->dirty = 0;
    vx_inject(v);
    vx_flush(v, a->cpu);
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
    if (cr2 != v->s.cr2) __asm__ volatile ("mov %0, %%cr2" : : "r"(v->s.cr2));
    long bad = vmx_go(v->r, a->launched);
    __asm__ volatile ("mov %%cr2, %0" : "=r"(v->s.cr2));
    if (bad) {
        x->hw = 0x100000000ull | vmr(V_ERR);
        x->hw2 = 0;
        return KX_FAIL;
    }
    uint32_t reason = (uint32_t)vmr(V_REASON);
    uint64_t q = vmr(V_QUAL);
    x->hw = reason;
    x->hw2 = q;
    if (reason & 0x80000000u) return KX_FAIL;
    a->launched = 1;
    v->s_stale = 1;
    v->rip = vmr(V_G_RIP);
    v->r[R_SP] = vmr(V_G_RSP);
    v->rflags = vmr(V_G_FLAGS);
    uint32_t ib = (uint32_t)vmr(V_G_INTB);
    v->ev.shadow = ib & 3;
    v->ev.nmi_masked = (ib >> 3) & 1;
    vx_requeue(v);
    x->insn_len = 0;
    switch (reason & 0xFFFF) {
    case 0: {
        uint32_t i = (uint32_t)vmr(V_X_INTR);
        int type = (i >> 8) & 7, nr = i & 0xFF;
        if (type == 2 || nr == 18) {            /* the computer's own NMI or machine check: to the kernel, all switched off */
            vx_sync(v);
            vx_end(v);
            if (nr == 18) __asm__ volatile ("int $18");
            else __asm__ volatile ("int $2");
            return KX_NMI;
        }
        if (nr == 1) {
            vx_sync(v);
            v->s.dr6 = (v->s.dr6 & ~0xFull) | (q & 0xE00F) | 0xFFFF0FF0u;
            if (v->s.dr7 & 0x2000) v->s.dr7 &= ~0x2000ull;
            v->dirty |= KVD_SYS;
            x->hw2 = v->s.dr6;
            if (v->guest_debug & 1) return KX_DB;
            kvm_inject(v, 1, 0, 0);
            return KX_AGAIN;
        }
        kvm_inject(v, nr, (i >> 11) & 1, (i & 0x800) ? (uint32_t)vmr(V_X_INTR_ERR) : 0);
        return KX_AGAIN; }
    case 1: return KX_INTR;
    case 2: return KX_SHUTDOWN;
    case 3: case 4: return KX_INTR;
    case 7: case 8: return KX_WINDOW;
    case 48:
        x->gpa = vmr(V_GPA);
        x->write = (q >> 1) & 1;
        x->fetch = (q >> 2) & 1;
        x->gva_ok = (q >> 7) & 1;
        x->gva = x->gva_ok ? vmr(V_GLA) : 0;
        if ((q & 0x1000) && !(vmr(V_IDT_VEC) & 0x80000000u)) {  /* it broke an IRET: NMIs stay masked */
            v->ev.nmi_masked = 1;
            vmw(V_G_INTB, ib | 8);
        }
        return KX_FAULT;
    }
    x->insn_len = (int)vmr(V_X_LEN);
    switch (reason & 0xFFFF) {
    case 10: return KX_CPUID;
    case 12: return KX_HLT;
    case 13: return KX_INVD;
    case 15: return KX_RDPMC;
    case 18: return KX_VMCALL;
    case 19: case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 27: case 50: case 53: case 58: case 59:
        return KX_UD;
    case 28: return vx_cr(v, q);
    case 30:
        x->size = (uint8_t)((q & 7) + 1);
        x->in = (q >> 3) & 1;
        x->str = (q >> 4) & 1;
        x->rep = (q >> 5) & 1;
        x->port = (uint16_t)(q >> 16);
        return KX_IO;
    case 31: return KX_RDMSR;
    case 32: return KX_WRMSR;
    case 36: return KX_MWAIT;
    case 39: return KX_MONITOR;
    case 40: return KX_PAUSE;
    case 54: return KX_WBINVD;
    case 55: return KX_XSETBV;
    }
    return KX_FAIL;
}

static void vx_cpuid(struct kvm_cpuid_entry2 *e)
{
    if (e->function == 7 && e->index == 0 && !(vx.proc2 & 0x1000)) e->ebx &= ~(1u << 10);      /* INVPCID */
    if (e->function == 7 && e->index == 0 && !(vx.proc2 & 8)) e->ecx &= ~(1u << 22);           /* RDPID */
    if (e->function == 0x80000001u && !(vx.proc2 & 8)) e->edx &= ~(1u << 27);                  /* RDTSCP */
    if (e->function == 0x80000008u) e->ebx = vx_ibpb ? 1u << 12 : 0;    /* IBPB alone is AMD's bit; Intel's own (leaf 7) promises SPEC_CTRL too */
}

/* 0 done, 1 there is none */
static int vx_wrmsr(struct kvm_vcpu *v, uint32_t msr, uint64_t val, int host)
{
    (void)v; (void)host;
    if (msr != 0x49 || !vx_ibpb || (val & ~1ull)) return 1;
    if (val) kvm_wrmsr(0x49, 1);
    return 0;
}

static const struct kvm_ops vx_ops = {
    .name = "Intel VT-x", .pt_table = 7, .pt_leaf = 7 | 6 << 3 | 1 << 6, .pt_leaf_uc = 7,
    .setup = vx_setup, .unsetup = vx_unsetup, .vm_init = vx_vm_init, .vm_free = vx_vm_free,
    .vcpu_init = vx_vcpu_init, .vcpu_free = vx_vcpu_free,
    .begin = vx_begin, .enter = vx_enter, .end = vx_end, .sync = vx_sync, .cpuid = vx_cpuid, .wrmsr = vx_wrmsr,
};

const struct kvm_ops *kvm_vmx_ops(void)
{
    uint32_t a, b, c, d;
    kvm_hcpuid(0, 0, &a, &b, &c, &d);
    if (b != 0x756E6547u) return 0;             /* GenuineIntel */
    kvm_hcpuid(1, 0, &a, &b, &c, &d);
    return (c >> 5) & 1 ? &vx_ops : 0;
}
