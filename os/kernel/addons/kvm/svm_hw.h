// SPDX-License-Identifier: GPL-2.0
/* Names and numbers follow Linux's asm/svm.h and uapi/asm/svm.h: Copyright (C) 2006 Qumranet, Inc., Red Hat, Inc. and others. */
/* svm_hw.h -- AMD's SVM as the hardware has it: the control block (VMCB), its bits, the exit codes.
 *
 * From AMD's manual, volume 2, chapter 15 and appendix B and C.  Numbers and names follow Linux's asm/svm.h and
 * uapi/asm/svm.h (GPL-2.0).  Used by kvm_svm.c only. */
#ifndef SVM_HW_H
#define SVM_HW_H
#include <stdint.h>

/* MSRs */
#define SVM_MSR_EFER      0xC0000080u
#define SVM_EFER_LME      0x100ull
#define SVM_EFER_LMA      0x400ull
#define SVM_EFER_SVME     0x1000ull
#define SVM_MSR_TSC_AUX   0xC0000103u
#define SVM_MSR_VM_CR     0xC0010114u        /* bit 4: SVM is switched off by the firmware */
#define SVM_MSR_HSAVE_PA  0xC0010117u

/* CPUID 0x8000000A, edx */
#define SVMF_NPT          0x0001u
#define SVMF_NRIPS        0x0008u
#define SVMF_CLEAN        0x0020u
#define SVMF_FLUSHASID    0x0040u
#define SVMF_DECODE       0x0080u
#define SVMF_PAUSE        0x0400u
#define SVMF_PTHRESH      0x1000u

/* intercept words: vmcb.icpt[0] CR reads (low half) and writes, [1] DR the same, [2] exceptions, [3] and [4] below, [5] */
#define I3_INTR           (1u << 0)
#define I3_NMI            (1u << 1)
#define I3_SMI            (1u << 2)
#define I3_INIT           (1u << 3)
#define I3_VINTR          (1u << 4)
#define I3_CR0_SEL        (1u << 5)
#define I3_RDPMC          (1u << 15)
#define I3_CPUID          (1u << 18)
#define I3_RSM            (1u << 19)
#define I3_IRET           (1u << 20)
#define I3_INVD           (1u << 22)
#define I3_PAUSE          (1u << 23)
#define I3_HLT            (1u << 24)
#define I3_INVLPGA        (1u << 26)
#define I3_IOIO           (1u << 27)
#define I3_MSR            (1u << 28)
#define I3_FERR           (1u << 30)
#define I3_SHUTDOWN       (1u << 31)
#define I4_VMRUN          (1u << 0)
#define I4_VMMCALL        (1u << 1)
#define I4_VMLOAD         (1u << 2)
#define I4_VMSAVE         (1u << 3)
#define I4_STGI           (1u << 4)
#define I4_CLGI           (1u << 5)
#define I4_SKINIT         (1u << 6)
#define I4_RDTSCP         (1u << 7)
#define I4_WBINVD         (1u << 9)
#define I4_MONITOR        (1u << 10)
#define I4_MWAIT          (1u << 11)
#define I4_XSETBV         (1u << 13)
#define I4_RDPRU          (1u << 14)
#define I5_INVLPGB        (1u << 0)
#define I5_INVLPGB_ILL    (1u << 1)
#define I5_INVPCID        (1u << 2)
#define I5_MCOMMIT        (1u << 3)
#define I5_TLBSYNC        (1u << 4)

/* vmcb.tlb_ctl */
#define TLB_NOTHING       0
#define TLB_ALL_ASID      1
#define TLB_THIS_ASID     3
/* vmcb.int_ctl */
#define IC_TPR_MASK       0x0Fu
#define IC_VIRQ           (1u << 8)
#define IC_PRIO_SHIFT     16
#define IC_IGN_TPR        (1u << 20)
#define IC_INTR_MASKING   (1u << 24)
/* vmcb.int_state */
#define IS_SHADOW         1u
/* vmcb.event_inj, exit_int_info */
#define EV_VEC            0xFFu
#define EV_TYPE           (7u << 8)
#define EV_INTR           (0u << 8)
#define EV_NMI            (2u << 8)
#define EV_EXCEPT         (3u << 8)
#define EV_SOFT           (4u << 8)
#define EV_ERR            (1u << 11)
#define EV_VALID          (1u << 31)
/* vmcb.clean: what the CPU may keep from the last run on it */
#define CL_ICPT           (1u << 0)         /* the intercepts, the TSC offset, the pause filter */
#define CL_PERM           (1u << 1)
#define CL_ASID           (1u << 2)
#define CL_INTR           (1u << 3)
#define CL_NPT            (1u << 4)
#define CL_CR             (1u << 5)
#define CL_DR             (1u << 6)
#define CL_DT             (1u << 7)
#define CL_SEG            (1u << 8)
#define CL_CR2            (1u << 9)
#define CL_ALL            0x3FFu

/* exit codes */
#define SX_CR0_READ       0x000u
#define SX_CR0_WRITE      0x010u
#define SX_DR0_READ       0x020u
#define SX_DR0_WRITE      0x030u
#define SX_EXCP           0x040u
#define SX_INTR           0x060u
#define SX_NMI            0x061u
#define SX_SMI            0x062u
#define SX_INIT           0x063u
#define SX_VINTR          0x064u
#define SX_CR0_SEL        0x065u
#define SX_RDPMC          0x06Fu
#define SX_CPUID          0x072u
#define SX_RSM            0x073u
#define SX_IRET           0x074u
#define SX_INVD           0x076u
#define SX_PAUSE          0x077u
#define SX_HLT            0x078u
#define SX_INVLPGA        0x07Au
#define SX_IOIO           0x07Bu
#define SX_MSR            0x07Cu
#define SX_FERR           0x07Eu
#define SX_SHUTDOWN       0x07Fu
#define SX_VMRUN          0x080u
#define SX_VMMCALL        0x081u
#define SX_VMLOAD         0x082u
#define SX_VMSAVE         0x083u
#define SX_STGI           0x084u
#define SX_CLGI           0x085u
#define SX_SKINIT         0x086u
#define SX_RDTSCP         0x087u
#define SX_WBINVD         0x089u
#define SX_MONITOR        0x08Au
#define SX_MWAIT          0x08Bu
#define SX_XSETBV         0x08Du
#define SX_RDPRU          0x08Eu
#define SX_NPF            0x400u
#define SX_INVALID        0xFFFFFFFFu

struct vmcb_seg {
    uint16_t sel, attr;                      /* attr: type 0-3, S 4, DPL 5-6, P 7, AVL 8, L 9, DB 10, G 11 */
    uint32_t limit;
    uint64_t base;
} __attribute__((packed));

struct vmcb {
    /* the control area */
    uint32_t icpt[6];                        /* 000 */
    uint8_t  r0[0x3C - 0x18];
    uint16_t pause_thresh, pause_count;      /* 03C */
    uint64_t iopm_pa, msrpm_pa;              /* 040 */
    uint64_t tsc_offset;                     /* 050 */
    uint32_t asid;                           /* 058 */
    uint8_t  tlb_ctl, r1[3];                 /* 05C */
    uint32_t int_ctl, int_vector;            /* 060 */
    uint32_t int_state, r2;                  /* 068 */
    uint32_t exit_code, exit_code_hi;        /* 070 */
    uint64_t info1, info2;                   /* 078 */
    uint32_t exit_int, exit_int_err;         /* 088 */
    uint64_t nested_ctl;                     /* 090 */
    uint64_t avic_bar, ghcb;                 /* 098 */
    uint32_t event_inj, event_err;           /* 0A8 */
    uint64_t ncr3;                           /* 0B0 */
    uint64_t virt_ext;                       /* 0B8 */
    uint32_t clean, r3;                      /* 0C0 */
    uint64_t next_rip;                       /* 0C8 */
    uint8_t  insn_len, insn[15];             /* 0D0 */
    uint8_t  r4[0x400 - 0xE0];
    /* the state save area */
    struct vmcb_seg es, cs, ss, ds, fs, gs, gdtr, ldtr, idtr, tr;    /* 400 */
    uint8_t  r5[0x4CB - 0x4A0];
    uint8_t  cpl;                            /* 4CB */
    uint32_t r6;
    uint64_t efer;                           /* 4D0 */
    uint8_t  r7[0x548 - 0x4D8];
    uint64_t cr4, cr3, cr0, dr7, dr6;        /* 548 */
    uint64_t rflags, rip;                    /* 570 */
    uint8_t  r8[0x5D8 - 0x580];
    uint64_t rsp;                            /* 5D8 */
    uint64_t s_cet, ssp, isst;               /* 5E0 */
    uint64_t rax;                            /* 5F8 */
    uint64_t star, lstar, cstar, sfmask;     /* 600 */
    uint64_t kernel_gs_base;                 /* 620 */
    uint64_t sysenter_cs, sysenter_esp, sysenter_eip;                /* 628 */
    uint64_t cr2;                            /* 640 */
    uint8_t  r9[0x668 - 0x648];
    uint64_t g_pat;                          /* 668 */
    uint64_t dbgctl;                         /* 670 */
    uint8_t  r10[0x1000 - 0x678];
} __attribute__((packed));

_Static_assert(sizeof(struct vmcb) == 4096, "vmcb");
_Static_assert(__builtin_offsetof(struct vmcb, iopm_pa) == 0x40, "vmcb iopm");
_Static_assert(__builtin_offsetof(struct vmcb, int_ctl) == 0x60, "vmcb int_ctl");
_Static_assert(__builtin_offsetof(struct vmcb, exit_int) == 0x88, "vmcb exit_int");
_Static_assert(__builtin_offsetof(struct vmcb, event_inj) == 0xA8, "vmcb event_inj");
_Static_assert(__builtin_offsetof(struct vmcb, next_rip) == 0xC8, "vmcb next_rip");
_Static_assert(__builtin_offsetof(struct vmcb, es) == 0x400, "vmcb es");
_Static_assert(__builtin_offsetof(struct vmcb, tr) == 0x490, "vmcb tr");
_Static_assert(__builtin_offsetof(struct vmcb, cpl) == 0x4CB, "vmcb cpl");
_Static_assert(__builtin_offsetof(struct vmcb, efer) == 0x4D0, "vmcb efer");
_Static_assert(__builtin_offsetof(struct vmcb, rip) == 0x578, "vmcb rip");
_Static_assert(__builtin_offsetof(struct vmcb, rax) == 0x5F8, "vmcb rax");
_Static_assert(__builtin_offsetof(struct vmcb, cr2) == 0x640, "vmcb cr2");
_Static_assert(__builtin_offsetof(struct vmcb, g_pat) == 0x668, "vmcb g_pat");

#endif /* SVM_HW_H */
