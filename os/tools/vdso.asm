; vdso.asm -- DeviOS's vDSO for Linux programs.
; The whole ELF image, linked at 0; the kernel maps a data page (vvar) just
; below it and this page read+exec at vvar + 4096 (AT_SYSINFO_EHDR).
;   nasm -f bin -o vdso.bin tools/vdso.asm && python3 tools/mkvdso.py vdso.bin > kernel/addons/linux/vdso_img.h
; vvar (written by linux.c's vdso_publish under a sequence count):
;   +0 seq (odd while being written)  +4 ok (0: use the system call)
;   +8 tsc0  +16 mult  (ns = (tsc - tsc0) * mult >> 32, as clock.c)  +24 rt_off (realtime = ns + rt_off)
; Clocks done here: REALTIME 0, MONOTONIC 1, MONOTONIC_RAW 4, REALTIME_COARSE 5,
; MONOTONIC_COARSE 6, BOOTTIME 7 (mask 0xF3); any other clock makes the system call.
bits 64
default rel

%define VV_SEQ  ehdr - 4096
%define VV_OK   ehdr - 4096 + 4
%define VV_TSC0 ehdr - 4096 + 8
%define VV_MULT ehdr - 4096 + 16
%define VV_RT   ehdr - 4096 + 24
NSYM    equ 5

ehdr:
    db 0x7f, 'E', 'L', 'F', 2, 1, 1, 0
    times 8 db 0
    dw 3                        ; ET_DYN
    dw 62                       ; x86-64
    dd 1
    dq 0                        ; e_entry
    dq phdrs - ehdr             ; e_phoff
    dq 0                        ; e_shoff
    dd 0
    dw 64, 56, 2, 64, 0, 0      ; ehsize phentsize phnum shentsize shnum shstrndx

phdrs:
    dd 1, 5                     ; PT_LOAD R+X
    dq 0, 0, 0
    dq image_end - ehdr, image_end - ehdr
    dq 4096
    dd 2, 4                     ; PT_DYNAMIC R
    dq dynamic - ehdr, dynamic - ehdr, dynamic - ehdr
    dq dyn_end - dynamic, dyn_end - dynamic
    dq 8

dynamic:
    dq 4,  hash - ehdr          ; DT_HASH
    dq 5,  dynstr - ehdr        ; DT_STRTAB
    dq 6,  dynsym - ehdr        ; DT_SYMTAB
    dq 10, dynstr_end - dynstr  ; DT_STRSZ
    dq 11, 24                   ; DT_SYMENT
    dq 14, s_soname - dynstr    ; DT_SONAME
    dq 0x6ffffff0, versym - ehdr        ; DT_VERSYM
    dq 0x6ffffffc, verdef - ehdr        ; DT_VERDEF: Go's runtime reads the list without looking whether there is one
    dq 0x6ffffffd, 2                    ; DT_VERDEFNUM
    dq 0, 0
dyn_end:

hash:                           ; one bucket: every name chains from the last symbol down
    dd 1, NSYM
    dd NSYM - 1
    dd 0, 0, 1, 2, 3

%macro sym 2
    dd %1 - dynstr
    db 0x12, 0                  ; STB_GLOBAL, STT_FUNC
    dw 1                        ; any defined section index
    dq %2 - ehdr
    dq %2 %+ _end - %2
%endmacro
dynsym:
    times 24 db 0
    sym s_cgt, cgt
    sym s_gtod, gtod
    sym s_time, vtime
    sym s_cgr, cgr

; the versions, as Linux's own vDSO has them: 1 the file itself, 2 LINUX_2.6, which every symbol is of
versym:
    dw 0
    times NSYM - 1 dw 2
    align 4
verdef:
    dw 1, 1, 1, 1               ; vd_version, VER_FLG_BASE, vd_ndx, vd_cnt
    dd 0x0deebfa1, 20, 28       ; the name's hash, its entry, the next version
    dd s_soname - dynstr, 0
    dw 1, 0, 2, 1
    dd 0x03ae75f6, 20, 0
    dd s_ver - dynstr, 0

dynstr:
    db 0
s_soname: db 'linux-vdso.so.1', 0
s_cgt:    db '__vdso_clock_gettime', 0
s_gtod:   db '__vdso_gettimeofday', 0
s_time:   db '__vdso_time', 0
s_cgr:    db '__vdso_clock_getres', 0
s_ver:    db 'LINUX_2.6', 0
dynstr_end:

    align 16
; int __vdso_clock_gettime(clockid_t clk, struct timespec *ts)
cgt:
    cmp edi, 7
    ja .sys
    mov eax, 0xF3
    bt eax, edi
    jnc .sys
.retry:
    mov r8d, [VV_SEQ]
    test r8d, 1
    jnz .busy
    mov eax, [VV_OK]
    test eax, eax
    jz .sys
    lfence
    rdtsc
    shl rdx, 32
    or rax, rdx
    sub rax, [VV_TSC0]
    mul qword [VV_MULT]
    shrd rax, rdx, 32
    test edi, edi
    jz .real
    cmp edi, 5
    jne .mono
.real:
    add rax, [VV_RT]
.mono:
    cmp r8d, [VV_SEQ]
    jne .retry
    test rsi, rsi
    jz .ok
    xor edx, edx
    mov ecx, 1000000000
    div rcx
    mov [rsi], rax
    mov [rsi + 8], rdx
.ok:
    xor eax, eax
    ret
.busy:
    pause
    jmp .retry
.sys:
    mov eax, 228
    syscall
    ret
cgt_end:

    align 16
; int __vdso_gettimeofday(struct timeval *tv, struct timezone *tz): tz untouched, as the system call
gtod:
    push rdi
    sub rsp, 16
    xor edi, edi
    mov rsi, rsp
    call cgt
    test eax, eax
    jnz .out
    mov rdi, [rsp + 16]
    test rdi, rdi
    jz .out
    mov rax, [rsp]
    mov [rdi], rax
    mov rax, [rsp + 8]
    xor edx, edx
    mov ecx, 1000
    div rcx
    mov [rdi + 8], rax
    xor eax, eax
.out:
    add rsp, 24
    ret
gtod_end:

    align 16
; time_t __vdso_time(time_t *t)
vtime:
    push rdi
    sub rsp, 16
    xor edi, edi
    mov rsi, rsp
    call cgt
    mov rax, [rsp]
    mov rdi, [rsp + 16]
    test rdi, rdi
    jz .r
    mov [rdi], rax
.r:
    add rsp, 24
    ret
vtime_end:

    align 16
; int __vdso_clock_getres(clockid_t clk, struct timespec *res): 1 ns, as the system call
cgr:
    cmp edi, 7
    ja .sys
    mov eax, 0xF3
    bt eax, edi
    jnc .sys
    test rsi, rsi
    jz .ok
    mov qword [rsi], 0
    mov qword [rsi + 8], 1
.ok:
    xor eax, eax
    ret
.sys:
    mov eax, 229
    syscall
    ret
cgr_end:

image_end:
