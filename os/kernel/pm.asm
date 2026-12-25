; pm.asm -- the x86-64 kernel's assembly half.
;
; Stage 2 (anim.asm) enters _start in 64-bit long mode at 0x100000, with its
; boot page tables (first 4 GiB, 2 MiB pages) and its own GDT loaded.  This
; file holds everything the kernel C cannot express in the cc-compatible
; subset:
;   - _start: segments, stack, zero .bss, the kernel GDT + 64-bit TSS, IDT;
;   - the IDT storage and idt_load (C fills the gates in kern.c idt_init);
;   - fault stubs for vectors 0-31: all registers saved (struct dbg_regs,
;     debug.h) for fault_report in kern.c; a ring-3 fault exits the program
;     (`*** CPU FAULT vec=N`), a ring-0 fault is a panic (debug.c/panic.c);
;   - the PIC IRQ stubs (0x20-0x2F), the SMP wake-up IPI (0x40) and the
;     spurious vector (0xFF);
;   - the int 0x80 gate (DPL 3): a 64-bit program's int 0x80 gets -ENOSYS
;     (the old i386 program path is gone);
;   - the SMP trampoline (real -> protected -> long mode) and AP entry;
;   - page-aligned storage for the page tables (mem.c), the syscall stack
;     and the AP stacks;
;   - the entry area (section .text.uentry, see THE ENTRY
;     AREA below): the syscall instruction's entry (LSTAR), the trap paths of
;     64-bit programs with their own page tables (CR3 switch, like KPTI),
;     the LAPIC tick (0x42) and the FPU/AVX state save and restore.
;
; Calling convention: System V AMD64 (rdi, rsi, rdx, rcx, r8, r9, stack),
; rsp 16-byte aligned at every call into C, no red zone.
;
; GDT (selectors):
;   0x08 64-bit kernel code        0x10 kernel data
;   0x1B 32-bit ring-3 code (unused; it keeps the STAR layout)   0x23 ring-3 data
;   0x2B 64-bit ring-3 code (Linux programs)   0x30 64-bit TSS (16 bytes)

bits 64
default abs

extern kern_main
extern idt_init
extern fault_report
extern ap_main
extern ap_next
extern ap_stack_lo                   ; debug.c, the AP stacks smp_init reserved
extern ap_stack_hi
extern __stack_top
extern __bss_start
extern __bss_end
extern __load_end                   ; linker.ld:
                                    ; the boot image's modules included, __image_end is the core's end)
extern dvci_block                   ; coreswap.c, the core info block

KCODE           equ 0x08
KDATA           equ 0x10
UDATA           equ 0x23
UCODE64         equ 0x2B
TSS_SEL         equ 0x30

AP_TRAMP        equ 0x7000          ; = AP_TRAMP in smp.c (STARTUP vector 0x07)
AP_STACK_SHIFT  equ 14              ; 16 KiB per AP stack
MAX_CPUS        equ 32              ; = SMP_MAX_CPUS in smp.h
PT_MAX_PD       equ 64              ; = PT_MAX_PD in mem.c: 2 MiB pages reach 64 GiB
SYSCALL_STACK   equ 0x8000          ; 32 KiB

; ===========================================================================
; _start -- the first kernel instruction (linker.ld puts .text.entry first)
; ===========================================================================
section .text.entry progbits alloc exec nowrite align=16
global _start
_start:
    ; a 16-byte header
    ; that stage 2 reads to learn how many sectors to load.  The jump keeps
    ; the entry point at the first byte.
    jmp short .entry                ; EB 0E
    db 0, 0
    db 'DVKL'                       ; +4 magic
    dd __load_end                   ; +8 the image's end (size = this - 0x100000), boot modules included
    dd dvci_block - 0x100000        ; +12 the core info block's offset in the image
.entry:
    cli
    cld
    ; a core swap enters with RDI = the handover record and
    ; RSI = "DVHO"; keep both before .bss is zeroed with RDI.
    ; .data is part of the image, so a BIOS start finds zeros here.
    mov [rel ho_entry_rdi], rdi
    mov [rel ho_entry_rsi], rsi
    mov ax, KDATA
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, __stack_top

    ; zero .bss.  QEMU zeroes RAM on a cold boot, but a warm reset (triple
    ; fault, reboot) does not, and the kernel keeps static state that must
    ; start clean.  (__bss_start and __bss_end are page-aligned.)
    mov rdi, __bss_start
    mov rcx, __bss_end
    sub rcx, rdi
    shr rcx, 3
    xor eax, eax
    rep stosq

    ; The TSS descriptor's base is patched here: nasm cannot split the
    ; relocatable `tss` address into the descriptor's four base fields.
    mov rax, tss
    mov [tss_desc + 2], ax          ; base 15:0
    shr rax, 16
    mov [tss_desc + 4], al          ; base 23:16
    shr rax, 8
    mov [tss_desc + 7], al          ; base 31:24
    shr rax, 8
    mov [tss_desc + 8], eax         ; base 63:32
    lgdt [gdt_desc]
    call reload_segments
    mov ax, TSS_SEL
    ltr ax

    ; the IDT: without one any CPU exception triple-faults silently
    call idt_init
    call kern_main
.halt:
    cli
    hlt
    jmp .halt

; ===========================================================================
section .text
; ===========================================================================

; reload_segments -- after an lgdt: CS through a far return, then the data
; segments.  Clobbers rax only.
reload_segments:
    mov ax, KDATA
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor eax, eax
    mov fs, ax
    mov gs, ax
    pop rax                         ; our return address
    push KCODE
    push rax
    retfq

; idt_load -- load the shared IDT on this CPU (boot CPU: idt_init; APs: ap_main)
global idt_load
idt_load:
    lidt [idt_desc]
    ret

; trywd_stub -- the NMI gate from trywd_start to trywd_log_ready,
; on the interrupted stack and page tables (fault_common would load the
; kernel's CR3, which mem_init is still filling).
extern trywd_early_nmi
global trywd_stub
trywd_stub:
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push rbx
    cld
    lea rdi, [rsp + 80]             ; rip, cs, rflags
    mov rbx, rsp
    and rsp, -16
    call trywd_early_nmi
    mov rsp, rbx
    pop rbx
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    iretq

; trywd_go -- rdi = the top of a stack: NMIs open again, then trywd_fire_panic on it.
extern trywd_fire_panic
global trywd_go
trywd_go:
    mov rsp, rdi
    xor ebp, ebp
    call nmi_unblock
    call trywd_fire_panic           ; does not return

; nmi_unblock -- an iretq to the next instruction, which ends the
; CPU's NMI blocking (for an NMI handler that does not leave through its
; own iretq).  Interrupts stay as they are.
global nmi_unblock
nmi_unblock:
    mov rax, rsp
    push KDATA                      ; SS
    push rax                        ; RSP as it was
    pushfq
    push KCODE
    mov rax, .back
    push rax
    iretq
.back:
    ret

; ===========================================================================
; THE ENTRY AREA.  Everything the CPU runs when an interrupt,
; exception or system call arrives lives in this one page-aligned section.
; uentry.c maps its pages a second time at the top of the address space
; (alias = address - 0x80000000, i.e. 0xFFFFFFFF80000000 + physical), in the
; kernel's page tables AND in every program's, together with the IDT, the
; GDT, the TSSes, the per-CPU entry stacks and the IST stacks; the IDT gates
; and LSTAR point at the aliases.  A program's page tables map nothing else
; of the kernel, so every entry from a 64-bit program (CS 0x2B) first
; switches CR3 to the kernel's tables (utrap_user), like Linux's KPTI.
;
; Rules for code in this section: jumps inside it are relative (they stay in
; the alias); C is called through a register with its absolute (identity)
; address, and only once CR3 is the kernel's; memory used before the CR3
; switch is addressed through its alias (symbol - 0x80000000).
;
; The register frame every user entry builds (struct uregs, uproc.h), from
; the lowest address: r15 r14 r13 r12 r11 r10 r9 r8 rbp rdi rsi rdx rcx rbx
; rax, vector, error code, rip cs rflags rsp ss (22 qwords, 176 bytes).
; Vector 0x100 = the syscall instruction.
; ===========================================================================
UE_SIZE         equ 8192            ; = UE_SIZE in uproc.h: per-CPU entry block
ALIAS_DELTA     equ 0x80000000      ; identity - alias
extern uentry_cpu                   ; uentry.c: uint8_t [SMP_MAX_CPUS][UE_SIZE]
extern utrap                        ; uentry.c: void utrap(struct uregs *), never returns
extern pt_pml4

section .text.uentry progbits alloc exec nowrite align=4096
global uentry_text_start
global uentry_text_end
uentry_text_start:

; ---------------------------------------------------------------------------
; Fault stubs.  Each one leaves the same frame:
;   [rsp] vector, [rsp+8] error code (0 if the CPU pushed none),
;   [rsp+16] RIP, CS, RFLAGS, RSP, SS (the CPU's 64-bit frame).
; A fault in a 64-bit program goes to utrap_user (the program gets a
; signal); NMI, #DF and #MC always take the kernel path (fault_common).
; ---------------------------------------------------------------------------
%macro FSTUB 1
fault_stub_%1:
%if %1 = 8 || %1 = 10 || %1 = 11 || %1 = 12 || %1 = 13 || %1 = 14 || %1 = 17 || %1 = 21 || %1 = 29 || %1 = 30
                                    ; the CPU pushed an error code
%else
    push 0                          ; no error code: push a 0 in its place
%endif
    push %1
%if %1 = 2 || %1 = 8 || %1 = 18
    jmp fault_common
%else
    cmp qword [rsp + 24], UCODE64   ; from a 64-bit program?
    je utrap_user
    jmp fault_common
%endif
%endmacro

%assign v 0
%rep 32
    FSTUB v
%assign v v + 1
%endrep

; every register is saved below the frame, then CR2, giving
; struct dbg_regs (debug.h) at rsp: cr2, r15..r8, rbp, rdi, rsi, rdx, rcx,
; rbx, rax, vector, error code, rip, cs, rflags, rsp, ss.  fault_report
; (kern.c) gets a pointer to it.  It does not return for a ring-0 fault
; (debug_fault_panic);
; it returns for an NMI that was not the watchdog's, and the registers are
; put back for the iretq.  #DF (IST1), NMI (IST2) and #MC (IST3) arrive on
; their own stacks (debug_init sets the gates' IST fields).
; "paranoid" -- an NMI can arrive while a program's page tables are
; loaded (in the program or in the last instructions before its iretq), on
; the alias of an IST stack: CR3 is switched to the kernel's and the stack
; to its identity address for the C code, and both are put back for the
; iretq.
fault_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rax, cr2
    push rax
    cld                             ; the C ABI wants DF=0 (ring 3 may have set it)
    mov rax, cr3
    mov rbx, pt_pml4
    xor r12d, r12d                  ; r12: the CR3 to put back (0 = unchanged)
    cmp rax, rbx
    je .kcr3
    mov r12, rax
    mov cr3, rbx
.kcr3:
    xor r13d, r13d                  ; r13: 1 when running on an alias stack
    mov rax, rsp
    shr rax, 31
    mov rcx, 0x1FFFFFFFF
    cmp rax, rcx                    ; rsp >= 0xFFFFFFFF80000000?
    jne .ident
    mov r13d, 1
    mov rax, ALIAS_DELTA
    add rsp, rax
.ident:
    mov rbx, rsp                    ; struct dbg_regs (rbx survives the call)
    mov rdi, rsp                    ; arg 1
    and rsp, -16                    ; ABI: aligned at the call
    mov rax, fault_report
    call rax
    mov rsp, rbx
    test r13d, r13d
    jz .noalias
    mov rax, ALIAS_DELTA
    sub rsp, rax
.noalias:
    test r12, r12
    jz .nocr3
    mov cr3, r12
.nocr3:
    add rsp, 8                      ; cr2
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                     ; vector, error code
    iretq

; ---------------------------------------------------------------------------
; IRQ stubs for the remapped PICs (vectors 0x20-0x2F, pic_init in kern.c).
; Interrupts only wake the CPU from `sti; hlt`; the PS/2 bytes are read by
; ps2.ko's poller, so a stub acknowledges the PIC(s) and returns.
; an IRQ that arrives while a 64-bit program runs on CPU 0 is a
; preemption point: utrap_user (utrap acknowledges the PIC).
; ---------------------------------------------------------------------------
global irq_master_stub
global irq_slave_stub
irq_master_stub:                    ; IRQ0-7
    test byte [rsp + 8], 3          ; CS: from ring 3?
    jnz .user
    push rax
    mov al, 0x20                    ; non-specific EOI
    out 0x20, al
    pop rax
    iretq
.user:
    push 0
    push 0x20
    jmp utrap_user
irq_slave_stub:                     ; IRQ8-15 arrive through the master's IRQ2
    test byte [rsp + 8], 3
    jnz .user
    push rax
    mov al, 0x20
    out 0xA0, al
    out 0x20, al
    pop rax
    iretq
.user:
    push 0
    push 0x28
    jmp utrap_user

; ---------------------------------------------------------------------------
; Local-APIC stubs.  ipi_stub (0x40) is the wake-up IPI smp_run sends: it
; only has to EOI so `hlt` returns.  spurious_stub (0xFF) must not EOI.
; lapic_eoi_reg is set by smp.c.  from a program, utrap_user
; (utrap EOIs): 0x40 also kicks a CPU out of a program (a job, a signal, a
; TLB shootdown), sched_tick_stub (0x42) is the scheduler's APIC timer.
; ---------------------------------------------------------------------------
global ipi_stub
global spurious_stub
global lapic_eoi_reg
global sched_tick_stub
ipi_stub:
    test byte [rsp + 8], 3
    jnz .user
    push rax
    mov eax, [lapic_eoi_reg]        ; zero-extended: the LAPIC is below 4 GiB
    mov dword [rax], 0
    pop rax
    iretq
.user:
    push 0
    push 0x40
    jmp utrap_user
sched_tick_stub:
    test byte [rsp + 8], 3
    jnz .user
    push rax
    mov eax, [lapic_eoi_reg]
    mov dword [rax], 0
    pop rax
    iretq
.user:
    push 0
    push 0x42
    jmp utrap_user
spurious_stub:
    iretq

; ---------------------------------------------------------------------------
; syscall_stub -- the int 0x80 gate (vector 0x80, DPL 3).  int 0x80
; from a 64-bit program goes to utrap_user (-ENOSYS).  the
; flat i386 programs that used it (loader.c, cc.bin) are gone, and no ring-3
; code runs in compatibility mode any more.
; ---------------------------------------------------------------------------
global syscall_stub
syscall_stub:
    push 0
    push 0x80
    jmp utrap_user

; ---------------------------------------------------------------------------
; The syscall instruction.  One entry per CPU (LSTAR of CPU N =
; alias of sysent_N), so the stub knows its CPU's entry stack without GS:
; it saves the program's rsp in the block's first qword, switches to the
; block's stack and builds the same frame as an interrupt (vector 0x100),
; rcx = the program's rip, r11 = its rflags.  SFMASK cleared IF, DF, TF, AC.
; ---------------------------------------------------------------------------
%macro SYSENT 1
sysent_%1:
    mov [uentry_cpu + %1 * UE_SIZE - ALIAS_DELTA], rsp
    mov rsp, uentry_cpu + (%1 + 1) * UE_SIZE - ALIAS_DELTA
    push UDATA                      ; ss
    push qword [uentry_cpu + %1 * UE_SIZE - ALIAS_DELTA]   ; rsp
    push r11                        ; rflags
    push UCODE64                    ; cs
    push rcx                        ; rip
    push 0                          ; error code
    push 0x100                      ; "vector": the syscall instruction
    jmp utrap_user
%endmacro
%assign v 0
%rep MAX_CPUS
    SYSENT v
%assign v v + 1
%endrep

; utrap_user -- every entry from a 64-bit program: save the registers
; (struct uregs), load the kernel's page tables, move to the identity view of
; the entry stack and call utrap (uentry.c), which copies the registers into
; the thread and returns to whoever ran it (uctx_resume): it never returns
; here.
utrap_user:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rax, pt_pml4
    mov cr3, rax
    mov rax, ALIAS_DELTA
    add rsp, rax
    cld
    mov rdi, rsp
    and rsp, -16
    mov rax, utrap
    call rax
    ud2

; uexit_tail -- the last steps into a program (from uctx_enter): rsp is the
; alias of a struct uregs on this CPU's entry stack, rdx the program's CR3.
uexit_tail:
    mov cr3, rdx
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                     ; vector, error code
    iretq

; ---------------------------------------------------------------------------
; device interrupts (irq.h has the model).  A stub only marks its
; source in irq_pending and EOIs; the "irq" main-loop poller (irq.c) does the
; rest.  irq_pending is addressed through its alias in both paths (mapped in
; the kernel's tables and in every program's).  From a program the stub goes
; to utrap_user as the wake-up IPI (0x40: utrap EOIs the local APIC) or as
; the 8259 IRQ (0x20 / 0x28: utrap EOIs the PICs), which hands CPU 0 back.
;   irq_msi_N  (vector 0x50 + N): bit N
;   irq_pic_L  (vector 0x20 + L, installed by irq.c for line L only): masks
;              line L in its 8259 first (level-triggered PCI INTx), bit 16 + L
; irq_stub_addrs (.rodata): the 16 MSI stubs' addresses, then the 16 PIC ones.
; ---------------------------------------------------------------------------
global irq_pending
%macro MSISTUB 1
irq_msi_%1:
    lock or dword [irq_pending - ALIAS_DELTA], 1 << %1
    test byte [rsp + 8], 3
    jnz .user
    push rax
    mov eax, [lapic_eoi_reg]
    mov dword [rax], 0
    pop rax
    iretq
.user:
    push 0
    push 0x40
    jmp utrap_user
    align 64, db 0xCC
%endmacro
%macro PICSTUB 1
irq_pic_%1:
    push rax
%if %1 < 8
    in al, 0x21
    or al, 1 << %1
    out 0x21, al
%else
    in al, 0xA1
    or al, 1 << (%1 - 8)
    out 0xA1, al
%endif
    lock or dword [irq_pending - ALIAS_DELTA], 1 << (16 + %1)
    test byte [rsp + 16], 3
    jnz .user
    mov al, 0x20
%if %1 >= 8
    out 0xA0, al
%endif
    out 0x20, al
    pop rax
    iretq
.user:
    pop rax
    push 0
%if %1 < 8
    push 0x20
%else
    push 0x28
%endif
    jmp utrap_user
    align 64, db 0xCC
%endmacro
    align 64, db 0xCC
%assign n 0
%rep 16
    MSISTUB n
%assign n n + 1
%endrep
%assign n 0
%rep 16
    PICSTUB n
%assign n n + 1
%endrep
    align 64, db 0
irq_pending:    dd 0                ; written through its alias only (lock or; irq.c: xchg)
    align 64, db 0

uentry_text_end:

; ===========================================================================
section .text
; ===========================================================================

; int uctx_enter(struct kctx *save, const struct uregs *regs, uint64_t cr3,
;                struct uregs *frame)
;   Saves the callee-saved registers, rsp and the return address in *save
;   (like setjmp), copies *regs to frame (the identity address of the CPU's
;   entry-stack frame) and enters the program through uexit_tail.  It
;   "returns" when uctx_resume(save, v) runs (utrap, on the next entry from
;   the program), with v.
; void uctx_resume(struct kctx *save, int v)  -- never returns
global uctx_enter
global uctx_resume
global uexit_tail_addr
uctx_enter:
    pop rax                         ; return address
    mov [rdi + 0], rbx
    mov [rdi + 8], rbp
    mov [rdi + 16], r12
    mov [rdi + 24], r13
    mov [rdi + 32], r14
    mov [rdi + 40], r15
    mov [rdi + 48], rsp
    mov [rdi + 56], rax
    mov r8, rcx
    mov rdi, rcx
    mov ecx, 22
    rep movsq
    mov rsp, r8
    mov rax, ALIAS_DELTA
    sub rsp, rax                    ; the alias view of the frame
    mov rax, uexit_tail - ALIAS_DELTA
    jmp rax
uctx_resume:
    mov rbx, [rdi + 0]
    mov rbp, [rdi + 8]
    mov r12, [rdi + 16]
    mov r13, [rdi + 24]
    mov r14, [rdi + 32]
    mov r15, [rdi + 40]
    mov rsp, [rdi + 48]
    mov eax, esi
    jmp [rdi + 56]

; FPU/SSE/AVX state: void fpu_xsave(void *area, uint64_t mask),
; fpu_xrstor (the same), fpu_fxsave(void *area), fpu_fxrstor, and
; cpu_xsetbv(uint32_t reg, uint64_t value).  area is 64-byte aligned.
global fpu_xsave
global fpu_xrstor
global fpu_fxsave
global fpu_fxrstor
global cpu_xsetbv
fpu_xsave:
    mov eax, esi
    mov rdx, rsi
    shr rdx, 32
    xsave64 [rdi]
    ret
fpu_xrstor:
    mov eax, esi
    mov rdx, rsi
    shr rdx, 32
    xrstor64 [rdi]
    ret
fpu_fxsave:
    fxsave64 [rdi]
    ret
fpu_fxrstor:
    fxrstor64 [rdi]
    ret
cpu_xsetbv:
    mov ecx, edi
    mov eax, esi
    mov rdx, rsi
    shr rdx, 32
    xsetbv
    ret
; ===========================================================================
; SMP: start-up trampoline for the application processors (APs).
;
; smp.c copies ap_tramp..ap_tramp_end to AP_TRAMP (0x7000), stores the
; kernel's CR3 in ap_cr3 and sends INIT + STARTUP (vector 0x07), so every AP
; starts here in 16-bit real mode.  Inside the copy only TR() addresses are
; used.  Real mode -> protected mode (trampoline GDT) -> PAE, CR3, EFER.LME,
; paging: long mode on the kernel's page tables -> a 64-bit code segment ->
; ap_entry64 at the kernel's own address, which takes a CPU index from
; ap_next, switches to that CPU's stack, loads the kernel GDT and calls
; ap_main(index) (smp.c).  ap_main checks EFER.LMA and counts the CPU.
; ===========================================================================
%define TR(x) ((x) - ap_tramp + AP_TRAMP)

global ap_tramp
global ap_tramp_end
global ap_cr3
bits 16
ap_tramp:
    cli
    cld
    xor ax, ax
    mov ds, ax
    o32 lgdt [TR(ap_gdt_desc)]
    mov eax, cr0
    or eax, 1                       ; PE
    mov cr0, eax
    jmp dword 0x18:TR(ap_pm32)
bits 32
ap_pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov eax, cr4
    or eax, 1 << 5                  ; PAE
    mov cr4, eax
    mov eax, [ap_cr3]               ; the kernel's PML4 (below 4 GiB)
    mov cr3, eax
    mov ecx, 0xC0000080             ; IA32_EFER
    rdmsr
    or eax, 1 << 8                  ; LME
    wrmsr
    mov eax, cr0
    or eax, 1 << 31                 ; PG: long mode active
    mov cr0, eax
    jmp 0x08:TR(ap_lm64)
bits 64
ap_lm64:
    mov rax, ap_entry64             ; leave the copy for the kernel's code
    jmp rax
align 8
ap_gdt:
    dq 0x0000000000000000
    dq 0x00AF9A000000FFFF           ; 0x08: 64-bit code
    dq 0x00CF92000000FFFF           ; 0x10: flat data
    dq 0x00CF9A000000FFFF           ; 0x18: 32-bit code (protected-mode step)
ap_gdt_desc:
    dw ap_gdt_desc - ap_gdt - 1
    dd TR(ap_gdt)
ap_tramp_end:

; runs at the kernel's address in 64-bit mode
ap_entry64:
    mov eax, 1
    lock xadd [ap_next], eax        ; eax = this CPU's index: 1, 2, 3, ...
    cmp eax, MAX_CPUS
    jae .too_many
    mov edi, eax                    ; ap_main's argument
    shl rax, AP_STACK_SHIFT
    add rax, [ap_stack_lo]          ; top of slot index-1 (16-byte aligned)
    cmp rax, [ap_stack_hi]          ; more CPUs woke than smp_init
    ja .too_many                    ; reserved stacks for (debug_ap_reserve)
    mov rsp, rax
    lgdt [gdt_desc]                 ; the kernel GDT
    call reload_segments            ; keeps edi
    call ap_main                    ; never returns
.too_many:                          ; more CPUs than slots: park this one
    cli
    hlt
    jmp .too_many

; ===========================================================================
section .rodata
; ===========================================================================
; the device-interrupt stubs (irq.c): 16 MSI (vectors 0x50-0x5F), 16 8259 lines
global irq_stub_addrs
align 8
irq_stub_addrs:
%assign n 0
%rep 16
    dq irq_msi_ %+ n
%assign n n + 1
%endrep
%assign n 0
%rep 16
    dq irq_pic_ %+ n
%assign n n + 1
%endrep

; fault-stub addresses, read by idt_init() in kern.c
global fault_stub_addrs
align 8
fault_stub_addrs:
%assign v 0
%rep 32
    dq fault_stub_ %+ v
%assign v v + 1
%endrep

; the per-CPU syscall entries (uentry.c points each CPU's LSTAR at
; the alias of its own)
global sysent_addrs
sysent_addrs:
%assign v 0
%rep MAX_CPUS
    dq sysent_ %+ v
%assign v v + 1
%endrep

; ===========================================================================
section .data
; ===========================================================================
align 16
global gdt                          ; debug_cpu_init adds the APs' TSS descriptors
gdt:
    dq 0x0000000000000000           ; 0x00 null
    dq 0x00AF9A000000FFFF           ; 0x08 64-bit kernel code (L=1)
    dq 0x00CF92000000FFFF           ; 0x10 kernel data
    dq 0x0000000000000000           ; 0x18: empty (was 32-bit ring-3 code; a far jump
                                    ; to 0x1B now faults). The slot keeps STAR's layout (sysret: 0x18+8/+16)
    dq 0x00CFF2000000FFFF           ; 0x20 -> 0x23: data, DPL 3
    dq 0x00AFFA000000FFFF           ; 0x28 -> 0x2B: 64-bit code, DPL 3 (reserved for later)
tss_desc:                           ; 0x30: 64-bit TSS, 16 bytes
    dw 103                          ; limit 15:0
    dw 0                            ; base 15:0   (patched in _start)
    db 0                            ; base 23:16  (patched)
    db 0x89                         ; present, DPL 0, type 9 = available 64-bit TSS
    db 0x00                         ; G=0, limit 19:16
    db 0                            ; base 31:24  (patched)
    dd 0                            ; base 63:32  (patched)
    dd 0                            ; reserved
    ; 0x40 + (i - 1) * 16: the TSS of AP i (debug_cpu_init),
    ; which holds its IST stacks for #DF, NMI and #MC
    times (MAX_CPUS - 1) * 2 dq 0
gdt_end:
global gdt_desc
gdt_desc:
    dw gdt_end - gdt - 1
    dq gdt

align 16
; The 64-bit TSS (104 bytes).  The CPU reads RSP0 on every ring 3 -> ring 0
; switch through an interrupt gate; it starts at the dedicated syscall stack
; (the entry code points it at a CPU's entry block).  The I/O map base
; is past the limit, so ring 3 gets no port access.
global tss                          ; debug_cpu_init sets IST1-3
tss:
    dd 0                            ; 0x00 reserved
    dq syscall_stack_top            ; 0x04 RSP0
    dq 0                            ; 0x0C RSP1
    dq 0                            ; 0x14 RSP2
    dq 0                            ; 0x1C reserved
    times 7 dq 0                    ; 0x24 IST1-IST7 (unused)
    dq 0                            ; 0x5C reserved
    dw 0                            ; 0x64 reserved
    dw 104                          ; 0x66 I/O map base

global idt_desc                     ; uentry.c points it at the IDT's alias
idt_desc:
    dw 256 * 16 - 1
    dq idt_table

align 4
lapic_eoi_reg:   dd 0xFEE000B0      ; where ipi_stub writes its EOI
ap_cr3:          dd 0               ; the kernel's CR3 for the APs (smp.c)

; ===========================================================================
; .bss storage
; ===========================================================================
section .bss nobits alloc noexec write align=16
; the IDT: 256 gates of 16 bytes, filled by idt_init (kern.c)
global idt_table
idt_table:  resb 256 * 16

; Page tables for mem.c: PML4, one PDPT (512 GiB) and PT_MAX_PD page
; directories (one per GiB mapped with 2 MiB pages).  Below 4 GiB, as the
; APs load CR3 from 32-bit code.
section .bss.pt nobits alloc noexec write align=4096
global pt_start
global pt_pml4
global pt_pdpt
global pt_pd
global pt_end
pt_start:
pt_pml4:    resb 4096
pt_pdpt:    resb 4096
pt_pd:      resb 4096 * PT_MAX_PD
pt_end:

section .bss.stacks nobits alloc noexec write align=4096
; the ring 3 -> ring 0 stack (TSS RSP0)
global syscall_stack
global syscall_stack_top
syscall_stack:
    resb SYSCALL_STACK
syscall_stack_top:
; one stack per AP: smp_init
; reserves them for the CPUs the MADT lists (debug.c debug_ap_reserve, with the
; APs' IST stacks): ap_stack_lo/ap_stack_hi; AP index i uses slot i-1

; what _start found in RDI and RSI (coreswap.c reads them)
section .data
align 8
global ho_entry_rdi
global ho_entry_rsi
ho_entry_rdi: dq 0
ho_entry_rsi: dq 0
