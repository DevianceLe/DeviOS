/* kvm_int.h -- kvm.ko's own interface: what the common part (kvm_main.c, kvm_emul.c) and the two machines
 * (kvm_vmx.c Intel, kvm_svm.c AMD) give each other.  kvm_uapi.h has what programs see (/dev/kvm).
 *
 * HOW A GUEST RUNS HERE (read this first)
 *  - ioctl(vcpu, KVM_RUN) of a QEMU thread normally never leaves the CPU it came in on: linux.ko's fast system call path
 *    on an AP (ux_fast_syscall) calls kvm_fast_run().  No kernel lock is held, interrupts are off (IF=0) all the time,
 *    nothing may block or sleep, klog is allowed.  What cannot be done that way (a page of the program that must be read
 *    from swap, an eventfd to signal) is noted in v->need, and the same KVM_RUN is taken again by the thread's kernel
 *    task (kvm_run_slow), which does it, may block, and sends the thread back to an AP.
 *  - One SESSION = ops->begin, any number of ops->enter, ops->end, all on one CPU without a break.  Virtualization is
 *    switched ON IN begin AND OFF IN end (VMXON/VMXOFF, EFER.SVME): between sessions no CPU has it on, so a restart, a
 *    new core, a live patch's stop and a panic find the CPU as it always was.  A session is short: any interrupt of the
 *    host ends it (KX_INTR).
 *  - A HOST INTERRUPT is not handled in here.  The guest exits, the interrupt STAYS PENDING in the local APIC (VMX: no
 *    "acknowledge interrupt on exit"; SVM: STGI with IF=0), the session ends, the system call is wound back by its two
 *    bytes and the CPU returns to the program, where the interrupt arrives at once like in any program: the scheduler,
 *    a signal, a job for the CPU, all as usual.  Then the program runs into KVM_RUN again.  The halt in place
 *    (lapic_halt) is the one place that takes host interrupts (`sti; hlt`, where the kernel's stubs only EOI): it must
 *    give each one back to the CPU (a self-IPI, kvm_lapic.c: "THE HOST'S INTERRUPTS IN THE HALT"), or a smp_run job waits
 *    for this CPU for ever.
 *  - An NMI (the live patcher's stop, a panic that halts the other CPUs, the watchdog): the machine's enter leaves the
 *    guest, ends with virtualization OFF, gives the NMI to the kernel's handler (VMX: `int $2`; SVM: STGI does it), and
 *    returns KX_NMI: the common part ends the session.  ops->end must then be harmless (v->hw_on is 0).
 *  - What the host loses in a guest is put back in end: FS/GS bases (run_user writes them anyway), STAR/LSTAR/CSTAR/
 *    SFMASK/KERNEL_GS_BASE, TR and its limit, GDTR/IDTR limits, DR0-3/6/7, SYSENTER_*, XCR0 (common part), CR4.VMXE or
 *    EFER.SVME.  FPU/SSE/AVX: the common part (the thread's own state is saved before begin, the guest's is in v->fpu
 *    outside sessions).
 *  - The guest's TLB entries: v->tlb_flush asks for "forget what this vCPU cached" at the next enter; vm->gen counts
 *    changes that took a page of the guest away.  The machine compares them per CPU.
 *
 * MEMORY.  One set of second-level tables per VM (EPT, or nested page tables), 4 levels, 4 KiB leaves (2 MiB later),
 *  built by the common part on KX_FAULT.  Bit 0 (present/read) and bit 1 (write) mean the same in both formats; the rest
 *  of an entry is ops->pt_table / ops->pt_leaf / ops->pt_ro.  A mapped page is held (pm_get), so swap leaves it alone.
 *  Pages leave the tables only while no vCPU is in a session (kvm_vm_stop).
 *
 * Provider:  kvm_svm.c. */
#ifndef KVM_INT_H
#define KVM_INT_H
#include "klib.h"
#include "io.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "smp.h"
#include "mem.h"
#include "uproc.h"
#include "kvm_uapi.h"

#define KVM_MAX_VCPUS   32
#define KVM_MAX_SLOTS   512
#define KVM_MAX_GPA_BITS 46                     /* 4 levels reach 48; what CPUID tells the guest is less or equal */
#define KVM_NMSR        32

/* v->r[]: the numbers of the instruction encoding */
enum { R_AX, R_CX, R_DX, R_BX, R_SP, R_BP, R_SI, R_DI, R_8, R_9, R_10, R_11, R_12, R_13, R_14, R_15 };
/* v->s.seg[] */
enum { S_ES, S_CS, S_SS, S_DS, S_FS, S_GS, S_TR, S_LDT, S_N };

/* control register, EFER and RFLAGS bits */
#define X_CR0_PE  0x1ull
#define X_CR0_MP  0x2ull
#define X_CR0_EM  0x4ull
#define X_CR0_TS  0x8ull
#define X_CR0_ET  0x10ull
#define X_CR0_NE  0x20ull
#define X_CR0_WP  0x10000ull
#define X_CR0_AM  0x40000ull
#define X_CR0_NW  0x20000000ull
#define X_CR0_CD  0x40000000ull
#define X_CR0_PG  0x80000000ull
#define X_CR4_PAE 0x20ull
#define X_CR4_PGE 0x80ull
#define X_CR4_LA57 0x1000ull
#define X_CR4_VMXE 0x2000ull
#define X_CR4_PCIDE 0x20000ull
#define X_CR4_OSXSAVE 0x40000ull
#define X_CR4_SMEP 0x100000ull
#define X_CR4_SMAP 0x200000ull
#define X_EFER_SCE 0x1ull
#define X_EFER_LME 0x100ull
#define X_EFER_LMA 0x400ull
#define X_EFER_NXE 0x800ull
#define X_EFER_SVME 0x1000ull
#define X_FL_IF   0x200ull
#define X_FL_VM   0x20000ull

/* The guest's system registers.  Always the guest's own view (what it would read). */
struct kvm_seg {
    uint64_t base;
    uint32_t limit;                             /* in bytes, the granularity applied */
    uint16_t sel;
    uint16_t ar;                                /* the descriptor's bits 40-47 and 52-55: type 0-3, S 4, DPL 5-6, P 7,
                                                 * AVL 12, L 13, DB 14, G 15 (VMX's layout; SVM packs them) */
    uint8_t  unus;                              /* unusable (a null selector) */
};
struct kvm_sys {
    struct kvm_seg seg[S_N];
    uint64_t gdt_base, idt_base;
    uint32_t gdt_limit, idt_limit;
    uint64_t cr0, cr2, cr3, cr4, efer;
    uint64_t pdptr[4];                          /* 32-bit PAE paging; the machine reloads them when it must */
    uint64_t dr[4], dr6, dr7;
    uint64_t sysenter_cs, sysenter_esp, sysenter_eip;
    uint64_t star, lstar, cstar, sfmask, kernel_gs_base;
    uint64_t pat;
    uint64_t debugctl;
};

/* What waits to go into the guest.  The common part fills it, the machine's enter injects what fits (an exception, else
 * an NMI, else the interrupt, each only when the guest can take it), asks for an exit when the guest can take the rest
 * (KX_WINDOW for an interrupt), clears what it injected, and puts back what an exit interrupted. */
struct kvm_ev {
    uint8_t exc, exc_has_err, exc_nr;           /* an exception */
    uint32_t exc_err;
    uint8_t irq, irq_nr, irq_soft;              /* an external interrupt (KVM_INTERRUPT), or a software one put back */
    uint8_t soft_len;                           /* put back with irq_soft or a software exception: its instruction's length */
    uint8_t nmi;                                /* one waits */
    uint8_t nmi_masked;                         /* in the guest's handler, no IRET yet (machine keeps it current) */
    uint8_t shadow;                             /* STI (1) or MOV SS (2) shadow; the machine reads it at every exit */
    uint8_t want_window;                        /* the program asked for KVM_EXIT_IRQ_WINDOW_OPEN */
};

/* Why enter came back.  The machine fills v->x. */
enum {
    KX_AGAIN,                                   /* dealt with inside the machine's part: enter again */
    KX_INTR,                                    /* an interrupt of the host waits */
    KX_NMI,                                     /* an NMI came and was handled; virtualization is off */
    KX_FAULT,                                   /* second-level fault: x.gpa, x.write, x.fetch, x.gva_ok, x.gva */
    KX_IO,                                      /* IN/OUT: x.port, x.size, x.in; string forms: x.str (emulate) */
    KX_CPUID, KX_RDMSR, KX_WRMSR,               /* registers as the instruction left them */
    KX_XSETBV, KX_WBINVD, KX_INVD, KX_RDPMC,
    KX_HLT, KX_PAUSE, KX_MWAIT, KX_MONITOR,
    KX_VMCALL,                                  /* VMCALL or VMMCALL */
    KX_WINDOW,                                  /* the guest takes an interrupt now */
    KX_UD,                                      /* an instruction we do not give the guest (VMX/SVM ones ...): #UD */
    KX_DB, KX_BP,                               /* only with KVM_SET_GUEST_DEBUG */
    KX_EMUL,                                    /* run the instruction in kvm_emul.c (CR access with an odd form ...) */
    KX_SHUTDOWN,                                /* triple fault */
    KX_TPR,                                     /* the guest lowered CR8 (v->cr8 is the new one, the instruction is done) */
    KX_NEED,                                    /* kvm_set_cr* answered 2: end the session, the instruction runs again */
    KX_FAIL                                     /* the machine refused: x.hw = its reason */
};
struct kvm_x {
    int      insn_len;                          /* 0 = not known: the emulator decodes it */
    uint64_t gpa, gva;
    uint8_t  write, fetch, gva_ok;
    uint8_t  in, size, str, rep;                /* KX_IO */
    uint16_t port;
    uint64_t hw;                                /* the raw reason, for messages */
    uint64_t hw2;
};

struct kvm_slot {
    uint32_t id, flags;                         /* KVM_MEM_* */
    uint64_t gfn, npages, uaddr;
    uint64_t *dirty;                            /* KVM_MEM_LOG_DIRTY_PAGES: a bit per page */
};

struct kvm_vm {
    kspinlock lock;                             /* the tables, nslots' contents are fixed while a session runs */
    struct mm *mm;                              /* the program; the vCPUs' threads must have the same one */
    int refs;                                   /* the VM's fd and its vCPUs' */
    volatile int stop;                          /* no new session (kvm_vm_stop) */
    uint64_t *root;                             /* the second-level tables' top */
    uint64_t pages, tables;                     /* held frames, table frames */
    volatile uint64_t gen;                      /* +1 when an entry was taken away or made read-only */
    struct kvm_slot slot[KVM_MAX_SLOTS];
    int nslots;
    struct kvm_vcpu *vcpu[KVM_MAX_VCPUS];
    int nvcpus;
    void *arch;                                 /* the machine's */
    /* the common part's own */
    void *ioev;
    void *irqs;                                 /* the interrupt controllers are ours (kvm_lapic.c): its routes and eventfds */
    uint64_t clock_tsc, clock_ns;               /* kvm_clock.c: the machine's time was clock_ns at the host's TSC clock_tsc */
    uint64_t tsc_off;                           /* what its processors' TSCs were set to last */
    int tsc_known;
    struct kvm_vm *next;                        /* all of them (kvm_forked) */
    int forking;
};

#define KVD_REGS   1                            /* v->dirty: the common part changed v->r (RSP), rip, rflags */
#define KVD_SYS    2                            /* v->s */
#define KVD_ALL    0xFF

enum { NEED_NONE, NEED_PAGE, NEED_IOEV, NEED_REMAP };

struct kvm_vcpu {
    struct kvm_vm *vm;
    int id;                                     /* the APIC id QEMU gave it */
    int idx;                                    /* its place in vm->vcpu[] */
    /* registers.  r[] except RSP is always current after enter; RSP, rip and rflags too (the machine reads them at every
     * exit); s only after ops->sync(v).  The common part sets dirty when it changed something. */
    uint64_t r[16], rip, rflags;
    struct kvm_sys s;
    uint32_t dirty;                             /* KVD_*: the machine loads it at the next enter and clears it */
    uint8_t  s_stale;                           /* the machine has newer values of s than v->s (sync clears it) */
    uint8_t  hw_on;                             /* virtualization is on on this CPU for v (begin 1, end 0) */
    uint8_t  tlb_flush;
    uint64_t tsc_off;                           /* guest TSC = host TSC + tsc_off */
    uint64_t tsc_aux;
    struct kvm_ev ev;
    struct kvm_x x;
    /* session */
    struct uthread *t;                          /* the thread that runs it (its last KVM_RUN) */
    int t_tid, fd;
    volatile int running;                       /* 1 + cpu while in a session */
    int last_cpu;                               /* where it ran last, -1 */
    int need;                                   /* NEED_*: for the slow path */
    uint64_t need_addr, need_val;
    int need_write;
    /* the run page and the page behind it (port data) */
    struct kvm_run *run;
    uint64_t run_pa;
    int pending_io;                             /* the program must finish an exit: PEND_* (kvm_main.c) */
    int slot_hint;
    /* the FPU: XSAVE layout, xcr0 */
    uint8_t *fpu;
    void *fpu_mem;
    uint64_t xcr0;
    uint32_t mp_state;
    uint64_t apic_base, cr8;
    uint64_t misc_enable, mtrr_def, mtrr_fix[11], mtrr_var[16];
    uint64_t smi_count, tsc_deadline;
    uint32_t guest_debug;
    struct kvm_cpuid_entry2 *cpuid;
    int ncpuid;
    uint64_t pv_time, pv_wall, pv_wall_msr;     /* kvm_clock.c: where the guest wants the time */
    uint32_t poll_ns;                           /* a halt looks this long for work before the thread is parked */
    uint64_t halt_at;                           /* when it was parked */
    int pv_stale;                               /* ... and has to get it before the next entry */
    void *lapic;                                /* kvm_lapic.c's, 0 without vm->irqs */
    volatile int halted;                        /* it sleeps in HLT, its thread is parked (kvm_fast) */
    void *emul;                                 /* kvm_emul.c's state across an exit to the program */
    void *arch;                                 /* the machine's */
    uint64_t n_enter, n_exit[32], n_user;
};

/* ---------------------------------------------------------------- a machine (Intel, AMD) */
struct kvm_ops {
    const char *name;                           /* "Intel VT-x", "AMD-V": in the log */
    uint64_t pt_table;                          /* the bits of an entry that points at a table */
    uint64_t pt_leaf;                           /* ... of a writable, runnable, write-back page (bits 0 and 1 set) */
    uint64_t pt_leaf_uc;                        /* the same, uncached (not used yet) */
    /* Does this CPU have what we need, and did the firmware leave it on?  Allocates the per-CPU areas.  0, or -ENODEV with
     * a plain sentence in why. */
    int  (*setup)(char *why, int cap);
    void (*unsetup)(void);
    int  (*vm_init)(struct kvm_vm *vm);         /* after vm->root exists; 0 or -errno */
    void (*vm_free)(struct kvm_vm *vm);
    int  (*vcpu_init)(struct kvm_vcpu *v);
    void (*vcpu_free)(struct kvm_vcpu *v);
    /* a session, interrupts off all the time (see the top).  begin: 0, or -EIO: this CPU does not take it. */
    int  (*begin)(struct kvm_vcpu *v);
    int  (*enter)(struct kvm_vcpu *v);          /* KX_* */
    void (*end)(struct kvm_vcpu *v);
    /* v->s, v->ev.nmi_masked made current (s_stale = 0).  Inside a session, or outside one on any CPU with
     * interrupts off (it switches virtualization on and off by itself then, if it needs it). */
    void (*sync)(struct kvm_vcpu *v);
    /* CPUID bits this machine can or cannot give a guest: called for every entry of KVM_GET_SUPPORTED_CPUID */
    void (*cpuid)(struct kvm_cpuid_entry2 *e);
    /* MSRs only this machine knows (feature MSRs): 0 done, 1 not known (the common part answers #GP) */
    int  (*rdmsr)(struct kvm_vcpu *v, uint32_t msr, uint64_t *val);
    int  (*wrmsr)(struct kvm_vcpu *v, uint32_t msr, uint64_t val, int host);
};
const struct kvm_ops *kvm_vmx_ops(void);        /* 0 on other makers' CPUs (kvm_vmx.c) */
const struct kvm_ops *kvm_svm_ops(void);        /* (kvm_svm.c) */
extern const struct kvm_ops *kops;

/* ---------------------------------------------------------------- the common part, for the machines */
/* an exception for the guest at the next enter (a second one on top makes #DF, then a shutdown) */
void kvm_inject(struct kvm_vcpu *v, int nr, int has_err, uint32_t err);
static inline void kvm_gp(struct kvm_vcpu *v) { kvm_inject(v, 13, 1, 0); }
void kvm_skip(struct kvm_vcpu *v, int len);     /* past the instruction; ends an STI/MOV SS shadow */
/* The guest wrote a control register (MOV CR, LMSW, CLTS, or KVM_SET_SREGS did): checks, keeps EFER.LMA in step, asks
 * for a TLB flush.  v->s must be current.  0; 1 = #GP; 2 = a page must come in first (KX_NEED): nothing changed. */
int  kvm_set_cr0(struct kvm_vcpu *v, uint64_t val);
int  kvm_set_cr3(struct kvm_vcpu *v, uint64_t val);
int  kvm_set_cr4(struct kvm_vcpu *v, uint64_t val);
int  kvm_set_efer(struct kvm_vcpu *v, uint64_t val);
/* Guest physical memory from inside a session.  KVM_MEM_OK: *p is the kernel's address of gpa's byte (good to the end of
 * its 4 KiB page, until the session ends); KVM_MEM_MMIO: no memory there (or read-only and write); KVM_MEM_NEED: the
 * slow path must bring the page in (v->need is set): end the session. */
#define KVM_MEM_OK 0
#define KVM_MEM_MMIO 1
#define KVM_MEM_NEED 2
int  kvm_gpa_ptr(struct kvm_vcpu *v, uint64_t gpa, int write, void **p);
struct kvm_cpuid_entry2 *kvm_cpuid_find(struct kvm_vcpu *v, uint32_t fn, uint32_t idx);

/* ---------------------------------------------------------------- the emulator (kvm_emul.c) */
/* Runs the one instruction at rip.  kvm_emulate starts it; when it needs a device it fills v->run (KVM_EXIT_MMIO or
 * KVM_EXIT_IO) and answers EM_USER, and the next KVM_RUN calls kvm_emulate_more with the program's answer in v->run. */
enum { EM_DONE, EM_USER, EM_NEED, EM_FAIL };
int  kvm_emulate(struct kvm_vcpu *v);
int  kvm_emulate_more(struct kvm_vcpu *v);

/* ---------------------------------------------------------------- the interrupt controller (kvm_lapic.c) */
int  kvm_lapic_mmio(struct kvm_vcpu *v, uint64_t gpa, int len, int write, uint64_t *val);   /* 1: it was for the APIC */

/* ---------------------------------------------------------------- small things */
#define KVM_IRQOFF_ASSERT() do { } while (0)
static inline uint64_t kvm_rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}
static inline void kvm_wrmsr(uint32_t msr, uint64_t val)
{
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)val), "d"((uint32_t)(val >> 32)));
}
static inline void kvm_hcpuid(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    uint32_t ra, rb, rc, rd;
    __asm__ volatile ("cpuid" : "=a"(ra), "=b"(rb), "=c"(rc), "=d"(rd) : "a"(leaf), "c"(sub));
    *a = ra; *b = rb; *c = rc; *d = rd;
}
#define KLOG_KVM(lvl, ...) klog(lvl, "kvm: " __VA_ARGS__)
#endif
