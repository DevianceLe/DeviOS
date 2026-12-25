; boot.asm -- stage 1 (MBR): the "DeviOS" boot screen.
;
;   nasm -f bin boot.asm -o boot.bin
;
; Shows the DeviOS title, loads stage 2 (anim.asm: 16 sectors from LBA 1
; to 0x0000:8000) and jumps to it with the BIOS boot drive in DL.  Stage 2
; does everything else: the VESA mode, the E820 map, loading the kernel,
; and the switch to 64-bit long mode.

org 0x7C00
bits 16

VIDEO_SEG equ 0xB800

start:
    cli
    xor ax, ax
    mov ds, ax
    mov ss, ax
    mov sp, 0x7C00
    mov [boot_drive], dl      ; the BIOS boots us with its drive number in DL
    mov ax, VIDEO_SEG
    mov es, ax
    sti

    call clear_screen

    ; ---- "DeviOS" title: the only stage-1 screen there is ----
    mov si, s_title
    mov di, ((12*80)+(80-(s_title_end-s_title))/2)*2   ; centred on row 12
    mov bl, 0x0B              ; bright cyan
    call video_print
    mov si, s_title
    call serial_print

    ; ---- load stage 2 (anim.asm, LBA 1-16, 8 KiB) to 0x0000:8000 ----
    ; Stage 2 loads the kernel itself (it needs unreal mode to put it above
    ; 1 MiB), so this is the only disk read stage 1 does.
    mov si, dap1
    mov ah, 0x42              ; extended read, DAP in DS:SI
    mov dl, [boot_drive]
    int 0x13
    jc .load_failed
    mov si, s_d1
    call serial_print

    ; jump to stage 2 with the boot drive in DL
    mov dl, [boot_drive]
    jmp 0x0000:0x8000
.load_failed:
    mov si, s_err
    call serial_print
.halt:
    jmp .halt

; ---------------------------------------------------------------------------
; clear_screen: fill the whole text screen with spaces (black on black)
clear_screen:
    push es
    push di
    xor di, di
    mov ax, 0x0020
    mov cx, 2000
.cs_loop:
    stosw
    loop .cs_loop
    pop di
    pop es
    ret

; ---------------------------------------------------------------------------
; video_print: print NUL-terminated string at DS:SI to ES:DI; attribute in BL
video_print:
    push ax
.vp_loop:
    lodsb
    or al, al
    jz .vp_done
    mov ah, bl
    stosw
    jmp .vp_loop
.vp_done:
    pop ax
    ret

; ---------------------------------------------------------------------------
; serial_print: print NUL-terminated string at DS:SI to COM1 (0x3F8)
serial_print:
    push ax
    push dx
.sp_loop:
    lodsb
    or al, al
    jz .sp_done
    push ax
.sp_wait:
    mov dx, 0x3FD              ; COM1 line status
    in al, dx
    test al, 0x20              ; transmitter empty?
    jz .sp_wait
    pop ax
    mov dx, 0x3F8
    out dx, al
    jmp .sp_loop
.sp_done:
    pop dx
    pop ax
    ret

; ---------------------------------------------------------------------------
s_title:    db 'DeviOS'
s_title_end: db 0
s_d1:       db 'D1', 13, 10, 0
s_err:      db 'LOAD ERR', 13, 10, 0
boot_drive: db 0x80

; disk access packet: stage 2 is 8 KiB = 16 sectors at LBA 1 (the old packet
; asked for 8, so only the first half of stage 2 was ever loaded)
dap1:       db 0x10, 0
            dw 16              ; sectors to transfer
            dw 0x8000          ; buffer offset
            dw 0x0000          ; buffer segment
            dq 1               ; starting LBA

; ---- MBR partition table: one FAT32 partition from LBA 2048 ----
; boot.asm itself is the MBR boot code (bytes 0-445); the table below
; occupies bytes 446-509, and the 0xAA55 signature completes the sector.
times 446-($-$$) db 0

; partition entry 1: active FAT32 (LBA) partition filling the 150 GiB disk
;   bytes: boot flag, start CHS (3), type, end CHS (3), start LBA, size
;   start CHS: LBA 2048 -> head 32, sector 33, cyl 0
;   end   CHS: past CHS reach (8 GB), so the conventional 1023/254/63 marker
;   start LBA = 2048, size = 150 GiB (314572800 sectors) - 2048 = 314570752
;   (The bytes used to be out of order, which made the type byte 0xA2.)
part1:
    db 0x80, 0x20, 0x21, 0x00
    db 0x0C, 0xFE, 0xFF, 0xFF
    dd 2048
    dd 314570752

times 510-($-$$) db 0
dw 0xAA55