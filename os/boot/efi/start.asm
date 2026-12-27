; start.asm -- the parts of DeviOS's EFI loader that C cannot say: the PE header of devios.efi, and the last step
; into the kernel (efi_go).  main.c has the story.
bits 64
default rel

extern efi_main
extern __text_end, __text_size, __data_start, __data_size, __data_vsize, __image_size

; ---------------------------------------------------------------------------
; The PE32+ header.  devios.efi is a flat picture of the linked program (objcopy -O binary): a place in the file is
; the place in memory.  The program is position independent, so the relocation table is an empty one.
section .head progbits alloc noexec nowrite align=16
head:
    db 'MZ'
    times 0x3C - ($ - head) db 0
    dd pe - head
pe: db 'PE', 0, 0
    dw 0x8664                       ; x86-64
    dw 3                            ; sections
    dd 0, 0, 0
    dw opt_end - opt
    dw 0x022E                       ; executable, line numbers and symbols stripped, large addresses, no debug data
opt:
    dw 0x020B                       ; PE32+
    db 1, 0
    dd __text_size                  ; code
    dd __data_size                  ; data
    dd 0
    dd efi_main                     ; the entry point
    dd 0x1000
    dq 0                            ; the wanted address: any
    dd 0x1000, 0x1000               ; section and file alignment
    dw 0, 0, 0, 0, 2, 0
    dd 0
    dd __image_size
    dd 0x1000                       ; the headers
    dd 0
    dw 10                           ; an EFI application
    dw 0x0140                       ; may be run where data cannot be executed (NX), may be put anywhere (its relocations: none needed)
    dq 0x10000, 0x10000, 0, 0
    dd 0
    dd 6                            ; data directories
    dq 0, 0, 0, 0, 0
    dd reloc, 12
opt_end:
    db '.text', 0, 0, 0
    dd __text_size, 0x1000, __text_size, 0x1000
    dd 0, 0, 0
    dd 0x60000020                   ; code, read, execute
    db '.reloc', 0, 0
    dd 0x1000, reloc, 0x1000, reloc
    dd 0, 0, 0
    dd 0x42000040                   ; read, can be thrown away
    db '.data', 0, 0, 0
    dd __data_vsize, __data_start, __data_size, __data_start
    dd 0, 0, 0
    dd 0xC0000040                   ; read, write

section .reloc progbits alloc noexec nowrite align=16
reloc:                              ; one block for this section's own page, with two entries that change nothing: a table that is
    dd reloc, 12, 0                 ; there and valid for loaders that want one, pointing into the image, not at its headers

; ---------------------------------------------------------------------------
section .text

; void efi_drain(void): takes the interrupts the local APIC still holds from the firmware's timer (C has put an
; interrupt table in place whose every gate is efi_eoi)
global efi_drain
efi_drain:
    mov ecx, 1000
.l: sti
    nop
    nop
    cli
    dec ecx
    jnz .l
    ret

global efi_eoi
efi_eoi:
    push rax
    mov eax, 0xFEE000B0
    mov dword [rax], 0
    pop rax
    iretq

; void efi_go(struct go *g): never returns.  C calls it where it lies (main.c, go_where: the page tables map it there too), after
; ExitBootServices; only when the firmware put this program below 16 MiB it runs from a copy in the hand-over block:
;   +0 page tables   +8 stack top   +16 GDT descriptor (10 bytes)   +32 a register to clear bit 2 of, or 0
;   +40 the HPET, or 0   +48 the copies: { to, from, bytes }..., ended by to = -1
; The kernel gets what stage 2 (anim.asm) gives it: long mode, the first 4 GiB mapped as they are (and more here),
; selectors 0x08 and 0x10, interrupts off, CR4 = PAE, nothing else switched on.
global efi_go, efi_go_end
efi_go:
    cli
    cld
    mov rbx, rdi
    mov rax, cr4
    and eax, 0x20                   ; only PAE stays
    mov cr4, rax
    mov rax, [rbx]
    mov cr3, rax
    mov rsp, [rbx + 8]
    lgdt [rbx + 16]
    push 0x08
    lea rax, [.cs]
    push rax
    retfq
.cs:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    xor eax, eax
    lldt ax
    mov ecx, 0xC0000080             ; EFER: long mode, nothing else (no NX, no syscall)
    rdmsr
    and eax, 0x500
    wrmsr
    mov eax, 0x80000011             ; CR0: paging, protected mode
    mov cr0, rax
    mov rax, [rbx + 32]             ; Intel's 300 series: let the 8254 timer have its clock
    test rax, rax
    jz .copy0
    mov ecx, [rax]
    and ecx, ~4
    mov [rax], ecx
    mov ecx, [rax]
.copy0:
    mov rax, [rbx + 40]             ; the HPET: its timers quiet, and not in the 8254's place (a firmware that keeps
    test rax, rax                   ; its time with it leaves "legacy replacement" on, and IRQ 0 never comes)
    jz .copy1
    mov ecx, [rax + 0x10]
    and ecx, ~2
    mov [rax + 0x10], ecx
    mov ecx, [rax]
    shr ecx, 8
    and ecx, 31                     ; the last timer's number
    lea rdx, [rax + 0x100]
.hpet:
    and dword [rdx], ~0x4004        ; no interrupts, no messages
    add rdx, 0x20
    dec ecx
    jns .hpet
.copy1:
    lea rdx, [rbx + 48]
.copy:
    mov rdi, [rdx]
    cmp rdi, -1
    je .run
    mov rsi, [rdx + 8]
    mov rcx, [rdx + 16]
    rep movsb
    add rdx, 24
    jmp .copy
.run:
    xor edi, edi                    ; (RSI = "DVHO" would mean a core swap: pm.asm)
    xor esi, esi
    xor ebp, ebp
    mov eax, 0x100000
    jmp rax
efi_go_end:

section .note.GNU-stack noalloc noexec nowrite progbits
