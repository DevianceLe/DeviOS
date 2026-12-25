// SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note
/* From Linux's uapi headers linux/kvm.h and asm/kvm.h: Copyright (C) 2006 Qumranet, Inc., Red Hat, Inc. and others. */
/* kvm_uapi.h -- what programs see of /dev/kvm: the numbers and structs of Linux's KVM interface (API 12).
 * Taken from Linux's include/uapi/linux/kvm.h and arch/x86/include/uapi/asm/kvm.h (GPL-2.0 WITH Linux-syscall-note),
 * the parts kvm.ko uses. */
#ifndef KVM_UAPI_H
#define KVM_UAPI_H
#include <stdint.h>
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int32_t __s32;
typedef int64_t __s64;
#define KVM_IOC(dir, nr, size) (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | (0xAEu << 8) | (nr))
#define KVM_NR_INTERRUPTS 256
#define SYNC_REGS_SIZE_BYTES 2048
struct kvm_regs {
	__u64 rax, rbx, rcx, rdx;
	__u64 rsi, rdi, rsp, rbp;
	__u64 r8,  r9,  r10, r11;
	__u64 r12, r13, r14, r15;
	__u64 rip, rflags;
};
struct kvm_segment {
	__u64 base;
	__u32 limit;
	__u16 selector;
	__u8  type;
	__u8  present, dpl, db, s, l, g, avl;
	__u8  unusable;
	__u8  padding;
};
struct kvm_dtable {
	__u64 base;
	__u16 limit;
	__u16 padding[3];
};
struct kvm_sregs {
	struct kvm_segment cs, ds, es, fs, gs, ss;
	struct kvm_segment tr, ldt;
	struct kvm_dtable gdt, idt;
	__u64 cr0, cr2, cr3, cr4, cr8;
	__u64 efer;
	__u64 apic_base;
	__u64 interrupt_bitmap[(KVM_NR_INTERRUPTS + 63) / 64];
};
struct kvm_sregs2 {
	struct kvm_segment cs, ds, es, fs, gs, ss;
	struct kvm_segment tr, ldt;
	struct kvm_dtable gdt, idt;
	__u64 cr0, cr2, cr3, cr4, cr8;
	__u64 efer;
	__u64 apic_base;
	__u64 flags;
	__u64 pdptrs[4];
};
struct kvm_fpu {
	__u8  fpr[8][16];
	__u16 fcw;
	__u16 fsw;
	__u8  ftwx;
	__u8  pad1;
	__u16 last_opcode;
	__u64 last_ip;
	__u64 last_dp;
	__u8  xmm[16][16];
	__u32 mxcsr;
	__u32 pad2;
};
struct kvm_msr_entry {
	__u32 index;
	__u32 reserved;
	__u64 data;
};
struct kvm_msrs {
	__u32 nmsrs;
	__u32 pad;
	struct kvm_msr_entry entries[];
};
struct kvm_msr_list {
	__u32 nmsrs;
	__u32 indices[];
};
struct kvm_cpuid_entry {
	__u32 function;
	__u32 eax;
	__u32 ebx;
	__u32 ecx;
	__u32 edx;
	__u32 padding;
};
struct kvm_cpuid {
	__u32 nent;
	__u32 padding;
	struct kvm_cpuid_entry entries[];
};
struct kvm_cpuid_entry2 {
	__u32 function;
	__u32 index;
	__u32 flags;
	__u32 eax;
	__u32 ebx;
	__u32 ecx;
	__u32 edx;
	__u32 padding[3];
};
struct kvm_cpuid2 {
	__u32 nent;
	__u32 padding;
	struct kvm_cpuid_entry2 entries[];
};
struct kvm_debug_exit_arch {
	__u32 exception;
	__u32 pad;
	__u64 pc;
	__u64 dr6;
	__u64 dr7;
};
struct kvm_guest_debug_arch {
	__u64 debugreg[8];
};
struct kvm_vcpu_events {
	struct {
		__u8 injected;
		__u8 nr;
		__u8 has_error_code;
		__u8 pending;
		__u32 error_code;
	} exception;
	struct {
		__u8 injected;
		__u8 nr;
		__u8 soft;
		__u8 shadow;
	} interrupt;
	struct {
		__u8 injected;
		__u8 pending;
		__u8 masked;
		__u8 pad;
	} nmi;
	__u32 sipi_vector;
	__u32 flags;
	struct {
		__u8 smm;
		__u8 pending;
		__u8 smm_inside_nmi;
		__u8 latched_init;
	} smi;
	struct {
		__u8 pending;
	} triple_fault;
	__u8 reserved[26];
	__u8 exception_has_payload;
	__u64 exception_payload;
};
struct kvm_debugregs {
	__u64 db[4];
	__u64 dr6;
	__u64 dr7;
	__u64 flags;
	__u64 reserved[9];
};
struct kvm_xcr {
	__u32 xcr;
	__u32 reserved;
	__u64 value;
};
#define KVM_MAX_XCRS 16
struct kvm_xcrs {
	__u32 nr_xcrs;
	__u32 flags;
	struct kvm_xcr xcrs[KVM_MAX_XCRS];
	__u64 padding[16];
};
struct kvm_sync_regs {
	struct kvm_regs regs;
	struct kvm_sregs sregs;
	struct kvm_vcpu_events events;
};
struct kvm_hyperv_exit { __u32 type, pad1; __u64 u[4]; };
struct kvm_xen_exit { __u32 type, pad; __u64 u[8]; };
struct kvm_run {
	__u8 request_interrupt_window;
	__u8 immediate_exit;
	__u8 padding1[6];
	__u32 exit_reason;
	__u8 ready_for_interrupt_injection;
	__u8 if_flag;
	__u16 flags;
	__u64 cr8;
	__u64 apic_base;
	union {
		struct {
			__u64 hardware_exit_reason;
		} hw;
		struct {
			__u64 hardware_entry_failure_reason;
			__u32 cpu;
		} fail_entry;
		struct {
			__u32 exception;
			__u32 error_code;
		} ex;
		struct {
#define KVM_EXIT_IO_IN  0
#define KVM_EXIT_IO_OUT 1
			__u8 direction;
			__u8 size;
			__u16 port;
			__u32 count;
			__u64 data_offset;
		} io;
		struct {
			struct kvm_debug_exit_arch arch;
		} debug;
		struct {
			__u64 phys_addr;
			__u8  data[8];
			__u32 len;
			__u8  is_write;
		} mmio;
		struct {
			__u64 nr;
			__u64 args[6];
			__u64 ret;
			union {
				__u32 longmode;
				__u64 flags;
			};
		} hypercall;
		struct {
			__u64 rip;
			__u32 is_write;
			__u32 pad;
		} tpr_access;
		struct {
			__u32 suberror;
			__u32 ndata;
			__u64 data[16];
		} internal;
		struct {
			__u32 suberror;
			__u32 ndata;
			__u64 flags;
			union {
				struct {
					__u8  insn_size;
					__u8  insn_bytes[15];
				};
			};
		} emulation_failure;
		struct {
#define KVM_SYSTEM_EVENT_SHUTDOWN       1
#define KVM_SYSTEM_EVENT_RESET          2
#define KVM_SYSTEM_EVENT_CRASH          3
#define KVM_SYSTEM_EVENT_WAKEUP         4
#define KVM_SYSTEM_EVENT_SUSPEND        5
#define KVM_SYSTEM_EVENT_SEV_TERM       6
#define KVM_SYSTEM_EVENT_TDX_FATAL      7
			__u32 type;
			__u32 ndata;
			union {
				__u64 flags;
				__u64 data[16];
			};
		} system_event;
		struct {
			__u8 error;
			__u8 pad[7];
#define KVM_MSR_EXIT_REASON_INVAL	(1 << 0)
#define KVM_MSR_EXIT_REASON_UNKNOWN	(1 << 1)
#define KVM_MSR_EXIT_REASON_FILTER	(1 << 2)
#define KVM_MSR_EXIT_REASON_VALID_MASK	(KVM_MSR_EXIT_REASON_INVAL   |	\
					 KVM_MSR_EXIT_REASON_UNKNOWN |	\
					 KVM_MSR_EXIT_REASON_FILTER)
			__u32 reason;
			__u32 index;
			__u64 data;
		} msr;
		char padding[256];
	};
	__u64 kvm_valid_regs;
	__u64 kvm_dirty_regs;
	union {
		struct kvm_sync_regs regs;
		char padding[SYNC_REGS_SIZE_BYTES];
	} s;
};
struct kvm_userspace_memory_region {
	__u32 slot;
	__u32 flags;
	__u64 guest_phys_addr;
	__u64 memory_size;
	__u64 userspace_addr;
};
struct kvm_userspace_memory_region2 {
	__u32 slot;
	__u32 flags;
	__u64 guest_phys_addr;
	__u64 memory_size;
	__u64 userspace_addr;
	__u64 guest_memfd_offset;
	__u32 guest_memfd;
	__u32 pad1;
	__u64 pad2[14];
};
struct kvm_translation {
	__u64 linear_address;
	__u64 physical_address;
	__u8  valid;
	__u8  writeable;
	__u8  usermode;
	__u8  pad[5];
};
struct kvm_interrupt {
	__u32 irq;
};
struct kvm_dirty_log {
	__u32 slot;
	__u32 padding1;
	union {
		void *dirty_bitmap;
		__u64 padding2;
	};
};
struct kvm_clear_dirty_log {
	__u32 slot;
	__u32 num_pages;
	__u64 first_page;
	union {
		void *dirty_bitmap;
		__u64 padding2;
	};
};
struct kvm_signal_mask {
	__u32 len;
	__u8 sigset[];
};
struct kvm_tpr_access_ctl {
	__u32 enabled;
	__u32 flags;
	__u32 reserved[8];
};
struct kvm_mp_state {
	__u32 mp_state;
};
struct kvm_guest_debug {
	__u32 control;
	__u32 pad;
	struct kvm_guest_debug_arch arch;
};
struct kvm_ioeventfd {
	__u64 datamatch;
	__u64 addr;
	__u32 len;
	__s32 fd;
	__u32 flags;
	__u8  pad[36];
};
struct kvm_enable_cap {
	__u32 cap;
	__u32 flags;
	__u64 args[4];
	__u8  pad[64];
};
struct kvm_clock_data {
	__u64 clock;
	__u32 flags;
	__u32 pad0;
	__u64 realtime;
	__u64 host_tsc;
	__u32 pad[4];
};
struct kvm_irqfd {
	__u32 fd;
	__u32 gsi;
	__u32 flags;
	__u32 resamplefd;
	__u8  pad[16];
};
struct kvm_msi {
	__u32 address_lo;
	__u32 address_hi;
	__u32 data;
	__u32 flags;
	__u32 devid;
	__u8  pad[12];
};
#define KVM_API_VERSION 12
#define KVM_IRQ_LINE KVM_IOC(1, 0x61, 8)
#define KVM_IRQ_LINE_STATUS KVM_IOC(3, 0x67, 8)
#define KVM_SET_GSI_ROUTING KVM_IOC(1, 0x6a, 8)
#define KVM_GET_LAPIC KVM_IOC(2, 0x8e, 1024)
#define KVM_SET_LAPIC KVM_IOC(1, 0x8f, 1024)
#define KVM_MEM_LOG_DIRTY_PAGES (1UL << 0)
#define KVM_MEM_READONLY (1UL << 1)
#define KVM_MEM_GUEST_MEMFD (1UL << 2)
#define KVM_EXIT_UNKNOWN 0
#define KVM_EXIT_EXCEPTION 1
#define KVM_EXIT_IO 2
#define KVM_EXIT_HYPERCALL 3
#define KVM_EXIT_DEBUG 4
#define KVM_EXIT_HLT 5
#define KVM_EXIT_MMIO 6
#define KVM_EXIT_IRQ_WINDOW_OPEN 7
#define KVM_EXIT_SHUTDOWN 8
#define KVM_EXIT_FAIL_ENTRY 9
#define KVM_EXIT_INTR 10
#define KVM_EXIT_SET_TPR 11
#define KVM_EXIT_TPR_ACCESS 12
#define KVM_EXIT_DCR 15
#define KVM_EXIT_NMI 16
#define KVM_EXIT_INTERNAL_ERROR 17
#define KVM_EXIT_OSI 18
#define KVM_EXIT_PAPR_HCALL 19
#define KVM_EXIT_WATCHDOG 21
#define KVM_EXIT_EPR 23
#define KVM_EXIT_SYSTEM_EVENT 24
#define KVM_EXIT_IOAPIC_EOI 26
#define KVM_EXIT_HYPERV 27
#define KVM_EXIT_X86_RDMSR 29
#define KVM_EXIT_X86_WRMSR 30
#define KVM_EXIT_DIRTY_RING_FULL 31
#define KVM_EXIT_AP_RESET_HOLD 32
#define KVM_EXIT_X86_BUS_LOCK 33
#define KVM_EXIT_NOTIFY 37
#define KVM_EXIT_MEMORY_FAULT 39
#define KVM_EXIT_SNP_REQ_CERTS 43
#define KVM_INTERNAL_ERROR_EMULATION 1
#define KVM_INTERNAL_ERROR_SIMUL_EX 2
#define KVM_INTERNAL_ERROR_DELIVERY_EV 3
#define KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON 4
#define KVM_INTERNAL_ERROR_EMULATION_FLAG_INSTRUCTION_BYTES (1ULL << 0)
#define KVM_EXIT_IO_IN 0
#define KVM_EXIT_IO_OUT 1
#define KVM_SYSTEM_EVENT_SHUTDOWN 1
#define KVM_SYSTEM_EVENT_RESET 2
#define KVM_SYSTEM_EVENT_CRASH 3
#define KVM_SYSTEM_EVENT_WAKEUP 4
#define KVM_SYSTEM_EVENT_SUSPEND 5
#define KVM_MP_STATE_RUNNABLE 0
#define KVM_MP_STATE_UNINITIALIZED 1
#define KVM_MP_STATE_INIT_RECEIVED 2
#define KVM_MP_STATE_HALTED 3
#define KVM_MP_STATE_SIPI_RECEIVED 4
#define KVM_MP_STATE_STOPPED 5
#define KVM_MP_STATE_CHECK_STOP 6
#define KVM_MP_STATE_OPERATING 7
#define KVM_MP_STATE_LOAD 8
#define KVM_MP_STATE_AP_RESET_HOLD 9
#define KVM_MP_STATE_SUSPENDED 10
#define KVM_GUESTDBG_ENABLE 0x00000001
#define KVM_GUESTDBG_SINGLESTEP 0x00000002
#define KVM_IOEVENTFD_FLAG_DATAMATCH 1
#define KVM_IOEVENTFD_FLAG_PIO 2
#define KVM_IOEVENTFD_FLAG_DEASSIGN 4
#define KVM_IOEVENTFD_FLAG_VIRTIO_CCW_NOTIFY 8
#define KVM_IOEVENTFD_VALID_FLAG_MASK ((1 << kvm_ioeventfd_flag_nr_max) - 1)
#define KVM_GET_API_VERSION KVM_IOC(0, 0x00, 0)
#define KVM_CREATE_VM KVM_IOC(0, 0x01, 0)
#define KVM_GET_MSR_INDEX_LIST KVM_IOC(3, 0x02, sizeof(struct kvm_msr_list))
#define KVM_CHECK_EXTENSION KVM_IOC(0, 0x03, 0)
#define KVM_GET_VCPU_MMAP_SIZE KVM_IOC(0, 0x04, 0)
#define KVM_GET_SUPPORTED_CPUID KVM_IOC(3, 0x05, sizeof(struct kvm_cpuid2))
#define KVM_GET_EMULATED_CPUID KVM_IOC(3, 0x09, sizeof(struct kvm_cpuid2))
#define KVM_GET_MSR_FEATURE_INDEX_LIST KVM_IOC(3, 0x0a, sizeof(struct kvm_msr_list))
#define KVM_CAP_IRQCHIP 0
#define KVM_CAP_HLT 1
#define KVM_CAP_MMU_SHADOW_CACHE_CONTROL 2
#define KVM_CAP_USER_MEMORY 3
#define KVM_CAP_SET_TSS_ADDR 4
#define KVM_CAP_VAPIC 6
#define KVM_CAP_EXT_CPUID 7
#define KVM_CAP_CLOCKSOURCE 8
#define KVM_CAP_NR_VCPUS 9
#define KVM_CAP_NR_MEMSLOTS 10
#define KVM_CAP_PIT 11
#define KVM_CAP_NOP_IO_DELAY 12
#define KVM_CAP_PV_MMU 13
#define KVM_CAP_MP_STATE 14
#define KVM_CAP_COALESCED_MMIO 15
#define KVM_CAP_SYNC_MMU 16
#define KVM_CAP_IOMMU 18
#define KVM_CAP_DESTROY_MEMORY_REGION_WORKS 21
#define KVM_CAP_USER_NMI 22
#define KVM_CAP_SET_GUEST_DEBUG 23
#define KVM_CAP_REINJECT_CONTROL 24
#define KVM_CAP_IRQ_ROUTING 25
#define KVM_CAP_IRQ_INJECT_STATUS 26
#define KVM_CAP_ASSIGN_DEV_IRQ 29
#define KVM_CAP_JOIN_MEMORY_REGIONS_WORKS 30
#define KVM_CAP_MCE 31
#define KVM_CAP_IRQFD 32
#define KVM_CAP_PIT2 33
#define KVM_CAP_SET_BOOT_CPU_ID 34
#define KVM_CAP_PIT_STATE2 35
#define KVM_CAP_IOEVENTFD 36
#define KVM_CAP_SET_IDENTITY_MAP_ADDR 37
#define KVM_CAP_ADJUST_CLOCK 39
#define KVM_CAP_INTERNAL_ERROR_DATA 40
#define KVM_CAP_VCPU_EVENTS 41
#define KVM_CAP_HYPERV 44
#define KVM_CAP_PCI_SEGMENT 47
#define KVM_CAP_INTR_SHADOW 49
#define KVM_CAP_DEBUGREGS 50
#define KVM_CAP_X86_ROBUST_SINGLESTEP 51
#define KVM_CAP_ENABLE_CAP 54
#define KVM_CAP_XSAVE 55
#define KVM_CAP_XCRS 56
#define KVM_CAP_ASYNC_PF 59
#define KVM_CAP_TSC_CONTROL 60
#define KVM_CAP_GET_TSC_KHZ 61
#define KVM_CAP_MAX_VCPUS 66
#define KVM_CAP_SW_TLB 69
#define KVM_CAP_ONE_REG 70
#define KVM_CAP_TSC_DEADLINE_TIMER 72
#define KVM_CAP_SYNC_REGS 74
#define KVM_CAP_PCI_2_3 75
#define KVM_CAP_KVMCLOCK_CTRL 76
#define KVM_CAP_SIGNAL_MSI 77
#define KVM_CAP_READONLY_MEM 81
#define KVM_CAP_IRQFD_RESAMPLE 82
#define KVM_CAP_DEVICE_CTRL 89
#define KVM_CAP_IRQ_MPIC 90
#define KVM_CAP_IRQ_XICS 92
#define KVM_CAP_EXT_EMUL_CPUID 95
#define KVM_CAP_IOAPIC_POLARITY_IGNORED 97
#define KVM_CAP_ENABLE_CAP_VM 98
#define KVM_CAP_IOEVENTFD_NO_LENGTH 100
#define KVM_CAP_VM_ATTRIBUTES 101
#define KVM_CAP_CHECK_EXTENSION_VM 105
#define KVM_CAP_DISABLE_QUIRKS 116
#define KVM_CAP_X86_SMM 117
#define KVM_CAP_MULTI_ADDRESS_SPACE 118
#define KVM_CAP_GUEST_DEBUG_HW_BPS 119
#define KVM_CAP_GUEST_DEBUG_HW_WPS 120
#define KVM_CAP_SPLIT_IRQCHIP 121
#define KVM_CAP_IOEVENTFD_ANY_LENGTH 122
#define KVM_CAP_VCPU_ATTRIBUTES 127
#define KVM_CAP_MAX_VCPU_ID 128
#define KVM_CAP_X2APIC_API 129
#define KVM_CAP_MSI_DEVID 131
#define KVM_CAP_IMMEDIATE_EXIT 136
#define KVM_CAP_X86_DISABLE_EXITS 143
#define KVM_CAP_GET_MSR_FEATURES 153
#define KVM_CAP_NESTED_STATE 157
#define KVM_CAP_MSR_PLATFORM_INFO 159
#define KVM_CAP_COALESCED_PIO 162
#define KVM_CAP_EXCEPTION_PAYLOAD 164
#define KVM_CAP_MANUAL_DIRTY_LOG_PROTECT 166
#define KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2 168
#define KVM_CAP_PMU_EVENT_FILTER 173
#define KVM_CAP_HALT_POLL 182
#define KVM_CAP_ASYNC_PF_INT 183
#define KVM_CAP_LAST_CPU 184
#define KVM_CAP_SMALLER_MAXPHYADDR 185
#define KVM_CAP_STEAL_TIME 187
#define KVM_CAP_X86_USER_SPACE_MSR 188
#define KVM_CAP_X86_MSR_FILTER 189
#define KVM_CAP_ENFORCE_PV_FEATURE_CPUID 190
#define KVM_CAP_DIRTY_LOG_RING 192
#define KVM_CAP_X86_BUS_LOCK_EXIT 193
#define KVM_CAP_SET_GUEST_DEBUG2 195
#define KVM_CAP_SGX_ATTRIBUTE 196
#define KVM_CAP_VM_COPY_ENC_CONTEXT_FROM 197
#define KVM_CAP_PTP_KVM 198
#define KVM_CAP_SREGS2 200
#define KVM_CAP_EXIT_HYPERCALL 201
#define KVM_CAP_BINARY_STATS_FD 203
#define KVM_CAP_EXIT_ON_EMULATION_FAILURE 204
#define KVM_CAP_VM_MOVE_ENC_CONTEXT_FROM 206
#define KVM_CAP_VM_GPA_BITS 207
#define KVM_CAP_XSAVE2 208
#define KVM_CAP_SYS_ATTRIBUTES 209
#define KVM_CAP_PMU_CAPABILITY 212
#define KVM_CAP_DISABLE_QUIRKS2 213
#define KVM_CAP_VM_TSC_CONTROL 214
#define KVM_CAP_SYSTEM_EVENT_DATA 215
#define KVM_CAP_X86_TRIPLE_FAULT_EVENT 218
#define KVM_CAP_X86_NOTIFY_VMEXIT 219
#define KVM_CAP_VM_DISABLE_NX_HUGE_PAGES 220
#define KVM_CAP_DIRTY_LOG_RING_ACQ_REL 223
#define KVM_CAP_DIRTY_LOG_RING_WITH_BITMAP 225
#define KVM_CAP_PMU_EVENT_MASKED_EVENTS 226
#define KVM_CAP_COUNTER_OFFSET 227
#define KVM_CAP_USER_MEMORY2 231
#define KVM_CAP_MEMORY_FAULT_INFO 232
#define KVM_CAP_MEMORY_ATTRIBUTES 233
#define KVM_CAP_GUEST_MEMFD 234
#define KVM_CAP_VM_TYPES 235
#define KVM_CAP_PRE_FAULT_MEMORY 236
#define KVM_CAP_X86_APIC_BUS_CYCLES_NS 237
#define KVM_CAP_X86_GUEST_MODE 238
#define KVM_CAP_GUEST_MEMFD_FLAGS 244
#define KVM_IRQFD_FLAG_DEASSIGN (1 << 0)
#define KVM_IRQFD_FLAG_RESAMPLE (1 << 1)
#define KVM_CLOCK_TSC_STABLE 2
#define KVM_CLOCK_REALTIME (1 << 2)
#define KVM_CLOCK_HOST_TSC (1 << 3)
#define KVM_CREATE_DEVICE_TEST 1
#define KVM_CREATE_VCPU KVM_IOC(0, 0x41, 0)
#define KVM_GET_DIRTY_LOG KVM_IOC(1, 0x42, sizeof(struct kvm_dirty_log))
#define KVM_SET_NR_MMU_PAGES KVM_IOC(0, 0x44, 0)
#define KVM_GET_NR_MMU_PAGES KVM_IOC(0, 0x45, 0)
#define KVM_SET_USER_MEMORY_REGION KVM_IOC(1, 0x46, sizeof(struct kvm_userspace_memory_region))
#define KVM_SET_TSS_ADDR KVM_IOC(0, 0x47, 0)
#define KVM_SET_IDENTITY_MAP_ADDR KVM_IOC(1, 0x48, sizeof(__u64))
#define KVM_SET_USER_MEMORY_REGION2 KVM_IOC(1, 0x49, sizeof(struct kvm_userspace_memory_region2))
#define KVM_CREATE_IRQCHIP KVM_IOC(0, 0x60, 0)
#define KVM_CREATE_PIT KVM_IOC(0, 0x64, 0)
#define KVM_IRQFD KVM_IOC(1, 0x76, sizeof(struct kvm_irqfd))
#define KVM_SET_BOOT_CPU_ID KVM_IOC(0, 0x78, 0)
#define KVM_IOEVENTFD KVM_IOC(1, 0x79, sizeof(struct kvm_ioeventfd))
#define KVM_SET_CLOCK KVM_IOC(1, 0x7b, sizeof(struct kvm_clock_data))
#define KVM_GET_CLOCK KVM_IOC(2, 0x7c, sizeof(struct kvm_clock_data))
#define KVM_SET_TSC_KHZ KVM_IOC(0, 0xa2, 0)
#define KVM_GET_TSC_KHZ KVM_IOC(0, 0xa3, 0)
#define KVM_SIGNAL_MSI KVM_IOC(1, 0xa5, sizeof(struct kvm_msi))
#define KVM_RUN KVM_IOC(0, 0x80, 0)
#define KVM_GET_REGS KVM_IOC(2, 0x81, sizeof(struct kvm_regs))
#define KVM_SET_REGS KVM_IOC(1, 0x82, sizeof(struct kvm_regs))
#define KVM_GET_SREGS KVM_IOC(2, 0x83, sizeof(struct kvm_sregs))
#define KVM_SET_SREGS KVM_IOC(1, 0x84, sizeof(struct kvm_sregs))
#define KVM_TRANSLATE KVM_IOC(3, 0x85, sizeof(struct kvm_translation))
#define KVM_INTERRUPT KVM_IOC(1, 0x86, sizeof(struct kvm_interrupt))
#define KVM_GET_MSRS KVM_IOC(3, 0x88, sizeof(struct kvm_msrs))
#define KVM_SET_MSRS KVM_IOC(1, 0x89, sizeof(struct kvm_msrs))
#define KVM_SET_CPUID KVM_IOC(1, 0x8a, sizeof(struct kvm_cpuid))
#define KVM_SET_SIGNAL_MASK KVM_IOC(1, 0x8b, sizeof(struct kvm_signal_mask))
#define KVM_GET_FPU KVM_IOC(2, 0x8c, sizeof(struct kvm_fpu))
#define KVM_SET_FPU KVM_IOC(1, 0x8d, sizeof(struct kvm_fpu))
#define KVM_SET_CPUID2 KVM_IOC(1, 0x90, sizeof(struct kvm_cpuid2))
#define KVM_GET_CPUID2 KVM_IOC(3, 0x91, sizeof(struct kvm_cpuid2))
#define KVM_TPR_ACCESS_REPORTING KVM_IOC(3, 0x92, sizeof(struct kvm_tpr_access_ctl))
#define KVM_GET_MP_STATE KVM_IOC(2, 0x98, sizeof(struct kvm_mp_state))
#define KVM_SET_MP_STATE KVM_IOC(1, 0x99, sizeof(struct kvm_mp_state))
#define KVM_NMI KVM_IOC(0, 0x9a, 0)
#define KVM_SET_GUEST_DEBUG KVM_IOC(1, 0x9b, sizeof(struct kvm_guest_debug))
#define KVM_X86_SETUP_MCE KVM_IOC(1, 0x9c, sizeof(__u64))
#define KVM_X86_GET_MCE_CAP_SUPPORTED KVM_IOC(2, 0x9d, sizeof(__u64))
#define KVM_GET_VCPU_EVENTS KVM_IOC(2, 0x9f, sizeof(struct kvm_vcpu_events))
#define KVM_SET_VCPU_EVENTS KVM_IOC(1, 0xa0, sizeof(struct kvm_vcpu_events))
#define KVM_GET_DEBUGREGS KVM_IOC(2, 0xa1, sizeof(struct kvm_debugregs))
#define KVM_SET_DEBUGREGS KVM_IOC(1, 0xa2, sizeof(struct kvm_debugregs))
#define KVM_ENABLE_CAP KVM_IOC(1, 0xa3, sizeof(struct kvm_enable_cap))
#define KVM_GET_XCRS KVM_IOC(2, 0xa6, sizeof(struct kvm_xcrs))
#define KVM_SET_XCRS KVM_IOC(1, 0xa7, sizeof(struct kvm_xcrs))
#define KVM_KVMCLOCK_CTRL KVM_IOC(0, 0xad, 0)
#define KVM_SMI KVM_IOC(0, 0xb7, 0)
#define KVM_CLEAR_DIRTY_LOG KVM_IOC(3, 0xc0, sizeof(struct kvm_clear_dirty_log))
#define KVM_GET_SREGS2 KVM_IOC(2, 0xcc, sizeof(struct kvm_sregs2))
#define KVM_SET_SREGS2 KVM_IOC(1, 0xcd, sizeof(struct kvm_sregs2))
#define KVM_DIRTY_LOG_MANUAL_PROTECT_ENABLE (1 << 0)
#define KVM_DIRTY_LOG_INITIALLY_SET (1 << 1)
#define KVM_DIRTY_GFN_F_DIRTY _BITUL(0)
#define KVM_DIRTY_GFN_F_RESET _BITUL(1)
#define KVM_DIRTY_GFN_F_MASK 0x3
#define KVM_GET_STATS_FD KVM_IOC(0, 0xce, 0)
#define KVM_DIRTY_LOG_PAGE_OFFSET 64
#define KVM_RUN_X86_SMM (1 << 0)
#define KVM_RUN_X86_BUS_LOCK (1 << 1)
#define KVM_RUN_X86_GUEST_MODE (1 << 2)
#define KVM_APIC_REG_SIZE 0x400
#define KVM_CPUID_FLAG_SIGNIFCANT_INDEX (1 << 0)
#define KVM_CPUID_FLAG_STATEFUL_FUNC (1 << 1)
#define KVM_CPUID_FLAG_STATE_READ_NEXT (1 << 2)
#define KVM_GUESTDBG_USE_SW_BP 0x00010000
#define KVM_GUESTDBG_USE_HW_BP 0x00020000
#define KVM_GUESTDBG_INJECT_DB 0x00040000
#define KVM_GUESTDBG_INJECT_BP 0x00080000
#define KVM_GUESTDBG_BLOCKIRQ 0x00100000
#define KVM_VCPUEVENT_VALID_NMI_PENDING 0x00000001
#define KVM_VCPUEVENT_VALID_SIPI_VECTOR 0x00000002
#define KVM_VCPUEVENT_VALID_SHADOW 0x00000004
#define KVM_VCPUEVENT_VALID_SMM 0x00000008
#define KVM_VCPUEVENT_VALID_PAYLOAD 0x00000010
#define KVM_VCPUEVENT_VALID_TRIPLE_FAULT 0x00000020
#define KVM_X86_SHADOW_INT_MOV_SS 0x01
#define KVM_X86_SHADOW_INT_STI 0x02
#define KVM_EXIT_HYPERCALL_LONG_MODE _BITULL(0)
#define KVM_SET_VAPIC_ADDR KVM_IOC(1, 0x93, 8)
#define KVM_CREATE_PIT2 KVM_IOC(1, 0x77, 64)
/* struct kvm_xsave is the 4096 bytes of an XSAVE area */
#define KVM_GET_XSAVE KVM_IOC(2, 0xa4, 4096)
#define KVM_SET_XSAVE KVM_IOC(1, 0xa5, 4096)
#define KVM_GET_XSAVE2 KVM_IOC(2, 0xcf, 4096)
#endif
