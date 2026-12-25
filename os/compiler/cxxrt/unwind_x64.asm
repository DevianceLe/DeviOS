; unwind_x64.asm -- the way into the unwinder and out of it (see unwind.c)
;
; Each way in writes down the registers as its caller will see them when the call returns
; (rbx, rbp, rsp, r12-r15 and the return address; the rest is lost in a call anyway) and
; hands them to the C function.  The order is the DWARF one: rax rdx rcx rbx rsi rdi rbp rsp
; r8..r15 rip.

bits 64
default rel
section .text

extern __dv_unwind_raise
extern __dv_unwind_forced
extern __dv_unwind_resume
extern __dv_unwind_again
extern __dv_unwind_trace

%macro WAY_IN 3                     ; name, C function, the argument register that gets the registers' address
global %1
%1:
    sub rsp, 136
    mov [rsp + 3*8], rbx
    mov [rsp + 6*8], rbp
    lea rax, [rsp + 144]
    mov [rsp + 7*8], rax
    mov [rsp + 12*8], r12
    mov [rsp + 13*8], r13
    mov [rsp + 14*8], r14
    mov [rsp + 15*8], r15
    mov rax, [rsp + 136]
    mov [rsp + 16*8], rax
    mov %3, rsp
    call %2
    add rsp, 136
    ret
%endmacro

WAY_IN _Unwind_RaiseException, __dv_unwind_raise, rsi
WAY_IN _Unwind_ForcedUnwind, __dv_unwind_forced, rcx
WAY_IN _Unwind_Resume, __dv_unwind_resume, rsi
WAY_IN _Unwind_Resume_or_Rethrow, __dv_unwind_again, rsi
WAY_IN _Unwind_Backtrace, __dv_unwind_trace, rdx

; void __dv_unwind_go(const unsigned long regs[17]): all registers become these; does not return
global __dv_unwind_go
__dv_unwind_go:
    mov rbx, [rdi + 3*8]
    mov rbp, [rdi + 6*8]
    mov r12, [rdi + 12*8]
    mov r13, [rdi + 13*8]
    mov r14, [rdi + 14*8]
    mov r15, [rdi + 15*8]
    mov rax, [rdi + 0*8]
    mov rdx, [rdi + 1*8]
    mov rcx, [rdi + 16*8]
    mov rsp, [rdi + 7*8]            ; the registers' copy lies below: nothing may be read from it after this
    jmp rcx

section .note.GNU-stack noalloc noexec nowrite progbits
