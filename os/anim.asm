; anim.asm -- stage 2: VESA mode, E820 map, kernel load, switch to long mode.
;
; Loaded by boot.asm (stage 1) from LBA 1-16 to 0x0000:8000, entered in real
; mode with the BIOS boot drive in DL.  In order, it:
;   1. checks that the CPU has long mode (CPUID 0x80000001 EDX bit 29);
;   2. sets VBE mode 0x143 (800x600x32 linear framebuffer) and prints "VBE";
;      the kernel's vga_init then moves the display to 1920x1080 itself;
;   3. collects the BIOS E820 memory map (int 0x15, eax=0xE820) into the
;      E820 block at 0xA000 (layout below);
;   4. enables A20 (8042 output port, then port 0x92);
;   5. loads the kernel from LBA 17, 127 sectors at a time, through a bounce
;      buffer at 0x10000, copied up to KERNEL_ADDR (1 MiB) in unreal mode
;      (DS/ES with 4 GiB limits); prints "D2" when done. Kernel layout 2: the image's first 16
;      bytes are a header (kernel/ pm.asm: "DVKL" at +4, the image's end address at +8), so after
;      the first chunk this loads exactly the image's sectors, up to
;      KERNEL_MAX_SECTORS (15 MiB: the image must end below 0x01000000, the
;      ring-3 program window).  An image without the header (an older kernel)
;      gets KERNEL_SECTORS_OLD sectors (LBA 17-2047), as before;
;   6. builds the boot page tables: the first 4 GiB identity-mapped with
;      2 MiB pages (the kernel replaces them with its own in mem.c);
;   7. protected mode -> CR4.PAE + CR3 -> EFER.LME -> CR0.PG (long mode,
;      compatibility submode) -> far jump into a 64-bit code segment ->
;      jumps to the kernel's _start at KERNEL_ADDR.
;
; Real-hardware build (nasm -DREALHW: the network-boot image, see
; tools/mknetimg.sh).  Plain QEMU disk boots keep the steps above; with
; REALHW, step 2 becomes a VBE mode-list search (real cards have no mode
; 0x143 and no DISPI registers), the files the kernel reads off the ATA disk
; are copied into RAM through int 13h (an iPXE sanboot has no ATA disk), and
; progress is printed on screen as well as COM1 (real PCs often have no COM1):
;   2r. find the best 32-bit direct-color LFB mode up to 1920x1080 (1920x1080
;       itself if listed); it is set last, after the disk reads, so the text
;       screen shows how far the boot got if anything hangs;
;   5r. after the kernel: read the manifest (MANIFEST_LBA), size the data
;       behind it, cut that much RAM off the top of a usable E820 region
;       (the highest spot below 4 GiB that fits, above RD_MIN_ADDR) and copy
;       LBAs MANIFEST_LBA .. end of data there;
;   6r. set the VBE mode and fill the boot-info block (kernel/bootinfo.h).
; Every build zeroes the boot-info magic, so the kernel only trusts a block
; this boot wrote, and bounds its 8042 waits (a legacy-free PC has no 8042:
; port 0x64 reads 0xFF, "input buffer full", forever).
;
; Each mode-switch step writes one byte to COM1, so a triple fault is easy
; to place: "G" tables built, "P" protected mode, "C" PAE + CR3, "L" LME,
; "g" paging on (long mode active), "T" 64-bit code running.
;
; Physical memory below 1 MiB while booting (and what the kernel finds there):
;   0x00510          byte: 1 = the VBE true-color mode is set
;   0x00520-0x0053F  boot-info block (kernel/bootinfo.h; REALHW fills it)
;   0x01000-0x06FFF  boot page tables: PML4 0x1000, PDPT 0x2000, PDs
;                    0x3000-0x6FFF (dead once the kernel loads its own CR3)
;   0x07000-0x07BFF  boot stack (SP = 0x7C00); later the SMP trampoline (0x7000)
;   0x07C00-0x07DFF  stage 1
;   0x08000-0x09FFF  stage 2 (this file, exactly 8 KiB)
;   0x0A000-0x0AC07  E820 block (kernel/mem.h E820_BLOCK):
;                      +0 dd count of entries kept (at most E820_MAX)
;                      +4 dd E820_MAGIC ('E820'): the walk ran
;                      +8 count x 24-byte entries as the BIOS returns them:
;                         dq base, dq length, dd type, dd ACPI 3.0 attributes
;   0x0B000-0x0B2FF  REALHW: VBE controller info (512) + mode info (256)
;   0x10000-0x1FDFF  bounce buffer for the kernel load (127 sectors)
;   0x9FC00-         EBDA and BIOS: not touched
; Above 1 MiB:
;   0x100000-          the kernel image (at most KERNEL_MAX_SECTORS * 512 =
;                      15 MiB, so below 0x01000000)
;
; The last 8 bytes of this stage are "KMAX" and the load limit in bytes
; (KERNEL_MAX_SECTORS * 512).  The Makefile reads them from anim.bin to refuse
; a kernel.bin bigger than what this code loads.
;
; Network boot once (DISKBOOT only).  Before step 1,
; stage 2 of an installed system looks at the drive's boot-control sector,
; LBA 65535: the last sector of layout 2's 32 MiB boot area, read only when
; every partition of the drive starts at LBA 65536 or later (an older drive is
; left alone).  The sector is the drive's boot-control record.  Its first 32 bytes
; are network boot once's block; when they hold a valid request ("DVBOOTCT",
; version 1, "NET1", this drive's MBR disk signature, the 8 dwords summing to
; 0), stage 2 zeroes those 32 bytes (the rest of the sector, the core swap's
; slots block, stays), reads them back,
; and only then hands this one boot to the network: the Bootstrap Entry
; Vector of the first network option ROM in C0000-EFFFF (a PnP "$PnP" header,
; base type 02), or int 18h (the BIOS's next boot device).  The hand-off runs
; from a trampoline at 0x0600, because the network boot program is loaded at
; 0x7C00 and up, over this stage; if the ROM gives the start back (it returns,
; or calls int 18h, which the trampoline catches) or int 18h returns, the
; trampoline reads stage 2 again and enters it at 0x8002, which boots the
; drive as usual and tells the kernel why (BI_NETONCE).  A request that cannot
; be cleared is never acted on, so a boot can never loop through the network.
;   0x00600-0x006FF  DISKBOOT: the network hand-off trampoline (netonce)
; The 8 bytes before "KMAX" are "NETONCE1" in the DISKBOOT build: the kernel
; refuses to set a request on a drive whose stage 2 lacks them.
;
; Kernel slots (DISKBOOT only; modular contract 5.7, docs/
; core-slots.md, kernel/bootslot.h).  The layout-2 boot area holds
; two kernels: slot A at LBA 17 (where the kernel always was) and slot B at
; LBA 30737 (17 + 30720), each up to KERNEL_MAX_SECTORS.  After netonce, on a
; layout-2 drive, stage 2 reads the slots block of the boot-control sector
; (+32..+127: "DVSLOTS1", this drive's disk signature, active, try, state,
; the slots' sizes and build ids, generation, the 24 dwords summing to 0) and
; loads:
;   - state 1 (armed): the try slot, once: state 2 (trying) is written and
;     read back BEFORE the slot is loaded (a failed write: the active slot);
;   - state 2 (trying) at this start: the try reset before the kernel
;     confirmed it: state 3 (failed) is written and the active slot loads;
;   - otherwise the active (confirmed) slot.
; A try whose image cannot be loaded (bad header, read error) is marked
; failed and the active slot is loaded instead.  No valid block (or a slot of
; 0 sectors): slot A at LBA 17, exactly as before.  The kernel hears which
; slot and why in the boot-info block (BI_SLOT, +40, +44).  The 8 bytes before
; "NETONCE1" are "DVSLOTS1": kernel/addons/update/bootslot.c writes slots only on a drive
; whose stage 2 has them.

org 0x8000
bits 16

KERNEL_LBA      equ 17              ; the kernel follows stage 2 on disk
KERNEL_SECTORS_OLD equ 2031         ; an image without the layout-2 header: LBA 17-2047
KERNEL_MAX_SECTORS equ 30720        ; 15 MiB: the load limit (the image ends below 0x01000000)
KERNEL_MAGIC    equ 0x4C4B5644      ; 'DVKL' at KERNEL_ADDR + 4 (kernel/pm.asm)
KERNEL_ADDR     equ 0x100000        ; = the link address in kernel/linker.ld
BOUNCE_SEG      equ 0x1000          ; bounce buffer 0x1000:0000 = linear 0x10000
BOUNCE          equ 0x10000
CHUNK           equ 127             ; sectors per BIOS read (the safe maximum)
E820_BLOCK      equ 0xA000          ; = E820_BLOCK in kernel/mem.h
E820_MAGIC      equ 0x30323845      ; 'E820' as a little-endian dword
E820_MAX        equ 128
PT_BASE         equ 0x1000          ; PML4; PDPT at +0x1000; 4 PDs at +0x2000
BOOTINFO        equ 0x0520          ; = BOOTINFO_ADDR in kernel/bootinfo.h
BOOTINFO_MAGIC  equ 0x49425644      ; 'DVBI'
BI_VBE          equ 1
BI_RDISK        equ 2
VBEINFO         equ 0xB000
MODEINFO        equ 0xB200
MANIFEST_LBA    equ 4000000         ; = MANIFEST_LBA in kernel/addons/disk/mediafs.c
DATA_LBA        equ 4001000         ; = DATA_LBA in kernel/addons/disk/mediafs.c
MANIFEST_SECTORS equ 32             ; = MANIFEST_SECTORS in kernel/addons/disk/mediafs.c
RD_MIN_ADDR     equ 0x10000000      ; the RAM disk must sit above 256 MiB
; Where the boot disk holds the manifest + data that the kernel knows as LBA
; MANIFEST_LBA.. : the same place on the full 150 GB image, but a compact
; image for MEMDISK (tools/mkmemdiskimg.sh: nasm -DRD_SRC_LBA=2048) packs
; them right behind the kernel.  The kernel is told MANIFEST_LBA either way.
; RD_SRC_LBA is a minimum: the files start at the first 1 MiB boundary
; (2048 sectors) after the kernel if that is further (a kernel over 1 MB),
; max(RD_SRC_LBA, roundup(KERNEL_LBA + kernel sectors, 2048)), the same rule
; tools/mkmemdiskimg.sh lays the image out by.
%ifndef RD_SRC_LBA
%define RD_SRC_LBA MANIFEST_LBA
%endif
%ifdef DISKBOOT
; ---- DISKBOOT: stage 2 of a system installed on a hard disk
; (nasm -DDISKBOOT -> anim-disk.bin, written to LBA 1-16 by the installer).
; It is the REALHW build (VBE mode search, progress on screen) with step 5r
; replaced: no RAM disk; instead the MBR disk signature (bytes 440-443 of
; LBA 0 of the boot drive) goes to the boot-info block at +32 (0x540) with
; BI_DISKBOOT, so the kernel can find the disk it booted from among its AHCI
; disks and mount partition 1 as the root.
%define REALHW
BI_DISKBOOT     equ 4
; network boot once (= kernel/addons/net/netonce.h, bootinfo.h)
BC_LBA          equ 65535           ; the boot-control sector: the last LBA before partition 1
BC_PART_MIN     equ 65536           ; ... used only when every partition starts here or later
BC_VERSION      equ 1
BC_NET1         equ 0x3154454E      ; 'NET1': network boot once
BC_VIA_ROM      equ 1               ; +20: 0 auto (the ROM, else int 18h), 1 the ROM only, 2 int 18h only
BC_VIA_INT18    equ 2
BI_NETONCE      equ 8               ; bootinfo: a request was seen and this boot is the drive's anyway
NO_ST_ROM_RET   equ 1               ; bootinfo +36: the network card's ROM gave the start back (returned or int 18h)
NO_ST_I18_RET   equ 2               ;   int 18h returned
NO_ST_NOROM     equ 3               ;   the ROM only was asked for and there is none
NO_ST_NOCLEAR   equ 4               ;   the request could not be cleared, so it was not acted on
TRAMP           equ 0x0600          ; the hand-off trampoline (below the boot program at 0x7C00)
; kernel slots (docs/core-slots.md; = kernel/bootslot.h, bootinfo.h)
SLOT_A_LBA      equ KERNEL_LBA                          ; 17
SLOT_B_LBA      equ KERNEL_LBA + KERNEL_MAX_SECTORS     ; 30737
SL_ARMED        equ 1               ; +52 state: start the try slot once
SL_TRYING       equ 2               ;   stage 2 started it; the kernel has not confirmed it yet
SL_FAILED       equ 3               ;   the try reset (or could not load) before it was confirmed
BI_SLOT         equ 0x10            ; bootinfo: +40 the slot loaded (0 A, 1 B), +44 SLB_*
SLB_PLAIN       equ 0               ; +44: no valid slots block: slot A at LBA 17, as before
SLB_ACTIVE      equ 1               ;   the active (confirmed) slot
SLB_TRY         equ 2               ;   the armed slot, once (state written: trying)
SLB_FAILED      equ 3               ;   the active slot: the try in progress failed (state written: failed)
SLB_NOWRITE     equ 4               ;   the active slot: a try was armed, but the sector could not be written
SLB_LOADERR     equ 5               ;   the active slot: the try slot could not be loaded (state written: failed)
%endif

%if KERNEL_LBA + KERNEL_SECTORS_OLD > 2048
%error "an old-style kernel would run past LBA 2047"
%endif
%if KERNEL_ADDR + KERNEL_MAX_SECTORS * 512 > 0x01000000
%error "the kernel image would reach the ring-3 program window at 0x01000000"
%endif
%ifdef DISKBOOT
%if KERNEL_LBA + KERNEL_MAX_SECTORS > BC_LBA
%error "a kernel at the load limit would overwrite the boot-control sector (LBA 65535)"
%endif
%if SLOT_A_LBA + KERNEL_MAX_SECTORS > SLOT_B_LBA
%error "slot A at the load limit would reach slot B"
%endif
%if SLOT_B_LBA + KERNEL_MAX_SECTORS > BC_LBA
%error "slot B at the load limit would overwrite the boot-control sector (LBA 65535)"
%endif
%endif

; one byte to COM1, waiting for the transmitter; assembles in 16/32/64-bit code
%macro COM1_PUTC 1
    mov dx, 0x3FD
%%wait:
    in al, dx
    test al, 0x20
    jz %%wait
    mov dx, 0x3F8
    mov al, %1
    out dx, al
%endmacro

start2:
%ifdef DISKBOOT
    jmp short .from_mbr         ; 0x8000: entered by the MBR
    jmp short .from_net         ; 0x8002: by the netonce trampoline, BL = NO_ST_*
.from_mbr:
    mov bl, 0
.from_net:
%endif
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    cld
    sti
    mov [boot_drive], dl
    mov dword [BOOTINFO], 0     ; no boot-info block until this boot writes one
    mov dword [BOOTINFO + 4], 0
    mov si, s_enter
    call serial_print
%ifdef DISKBOOT
    ; ---- 0d. a "network boot once" request (returns when this boot is the drive's) ----
    mov [no_status], bl
    call netonce
    ; ---- 0s. which kernel slot this start loads ----
    call slots
%endif

    ; ---- 1. the CPU must support long mode ----
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000001
    jb no_long_mode
    mov eax, 0x80000001
    cpuid
    test edx, 1 << 29
    jz no_long_mode

%ifdef REALHW
    ; ---- 2r. find (not yet set) the best VBE mode ----
    call vbe_find
%else
    ; ---- 2. VBE mode 0x143 = 800x600 direct color, bit 14 = linear FB ----
    call vbe_143
%endif

    ; ---- 3. E820 map ----
    call e820

    ; ---- 4. A20 (needed before anything is copied above 1 MiB) ----
    call a20_on

    ; ---- 5. the kernel ----
    call load_kernel

%ifdef REALHW
%ifndef DISKBOOT
    ; ---- 5r. the kernel's files, into a RAM disk ----
    call load_ramdisk
%else
    ; ---- 5d. the boot disk's signature (DISKBOOT) ----
    call disk_sig
%endif
    ; ---- 6r. the display mode: the last BIOS call ----
    call vbe_set
%endif

    ; ---- 6. boot page tables ----
    call build_page_tables
    COM1_PUTC 'G'

    ; ---- 7. protected mode, then long mode ----
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or eax, 1                   ; PE
    mov cr0, eax
    jmp dword 0x18:pm32         ; 32-bit code segment

; vbe_143: VBE mode 0x143 = 800x600 direct color, bit 14 = linear FB (QEMU's
; SeaVGABIOS; the kernel then moves to 1920x1080 through DISPI)
vbe_143:
    mov ax, 0x4F02
    mov bx, 0x4143
    int 0x10
    cmp ax, 0x004F
    jne .vbe_fail
    mov byte [0x0510], 1    ; tell the kernel the true-color LFB is up
    mov si, s_vbe
    call serial_print
    ret
.vbe_fail:
    mov si, s_vbeerr
    call serial_print
    ret

no_long_mode:
    mov si, s_nolm
    call serial_print
halt16:
    cli
    hlt
    jmp halt16

; ---------------------------------------------------------------------------
; e820: walk the BIOS memory map into the E820 block.  Zero-length entries and
; entries whose ACPI 3.0 "valid" bit is clear are dropped.  If the BIOS has no
; E820 at all the count stays 0 and the kernel falls back to the CMOS sizes.
e820:
    mov dword [E820_BLOCK], 0
    mov dword [E820_BLOCK + 4], E820_MAGIC
    xor ebx, ebx                ; continuation value: 0 = start
    mov di, E820_BLOCK + 8
.next:
    mov dword [di + 20], 1      ; preset "valid" for BIOSes that return 20 bytes
    mov eax, 0xE820
    mov edx, 0x534D4150         ; 'SMAP'
    mov ecx, 24
    int 0x15
    jc .done                    ; carry: past the end (or no E820 support)
    cmp eax, 0x534D4150
    jne .done
    mov eax, [di + 8]
    or eax, [di + 12]
    jz .skip                    ; zero length
    test byte [di + 20], 1
    jz .skip                    ; ACPI 3.0: attribute bit 0 clear = ignore
    add di, 24
    inc word [E820_BLOCK]
    cmp word [E820_BLOCK], E820_MAX
    jae .done
.skip:
    test ebx, ebx               ; 0: that was the last entry
    jnz .next
.done:
    mov si, s_e820
    call serial_print
    mov ax, [E820_BLOCK]
    call serial_dec
    mov si, s_crlf
    call serial_print
    ret

; ---------------------------------------------------------------------------
; a20_on: enable A20 through the 8042's output port (bit 1 = A20 gate):
; 0xD0 = read the output port, 0xD1 = write it.  Bit 0 is the CPU reset line
; and must stay 1, which it does because the value read back is only OR-ed
; with 2.  Then the "fast A20" bit in system control port 0x92 as well
; (bit 0 there is a fast reset, so keep it clear).
a20_on:
    cli
    call wait_8042
    mov al, 0xD0                ; read the output port...
    out 0x64, al
    call wait_8042_data         ; ...its value arrives in the output buffer
    in al, 0x60
    or al, 2                    ; A20 on
    push ax
    call wait_8042
    mov al, 0xD1                ; write the output port...
    out 0x64, al
    call wait_8042
    pop ax
    out 0x60, al                ; ...with the new value
    call wait_8042
    in al, 0x92
    or al, 2
    and al, 0xFE
    out 0x92, al
    sti
    ret

; wait_8042: wait for the 8042 controller to be ready (input buffer empty),
; bounded: with no 8042 at all port 0x64 reads 0xFF ("full") forever
wait_8042:
    push cx
    mov cx, 0xFFFF
.w:
    in al, 0x64
    test al, 2
    jz .w_done
    loop .w
.w_done:
    pop cx
    ret

; wait until the 8042 has a byte for us (output buffer full), bounded so a
; missing controller cannot hang the boot
wait_8042_data:
    push cx
    mov cx, 0xFFFF
.wd:
    in al, 0x64
    test al, 1
    jnz .wd_done
    loop .wd
.wd_done:
    pop cx
    ret

; ---------------------------------------------------------------------------
; load_kernel: KERNEL_SECTORS sectors from KERNEL_LBA to KERNEL_ADDR.  The
; BIOS can only read below 1 MiB, so each chunk lands in the bounce buffer
; and is copied up with a 32-bit `rep movsd` in unreal mode.  The BIOS may
; reload DS/ES (dropping the 4 GiB limits), so unreal mode is re-entered
; before every copy, and the copy runs with interrupts off.
load_kernel:
    mov si, s_k
    call serial_print
%ifdef DISKBOOT
    mov eax, [k_lba]                ; the slot `slots` chose (LBA 17 unless the slots block says B)
    mov [ld_lba], eax
%else
    mov dword [ld_lba], KERNEL_LBA
%endif
    mov dword [ld_dst], KERNEL_ADDR
    mov word [ld_left], CHUNK       ; the first chunk holds the header
    call read_high
    jc .err
    ; kernel layout 2: "DVKL" at +4 and the image's end address at +8
    mov word [k_sectors], KERNEL_SECTORS_OLD
    call unreal                     ; DS with a 4 GiB limit; interrupts off
    mov eax, [dword KERNEL_ADDR + 4]
    mov edx, [dword KERNEL_ADDR + 8]
    sti
    cmp eax, KERNEL_MAGIC
    jne .rest                       ; an older kernel: the old fixed size
    sub edx, KERNEL_ADDR
    jbe .bad
    cmp edx, KERNEL_MAX_SECTORS * 512
    ja .bad
    add edx, 511
    shr edx, 9
    mov [k_sectors], dx
.rest:
    mov ax, [k_sectors]
    call serial_dec
    sub ax, CHUNK
    jbe .done                       ; all of it was in the first chunk
    mov [ld_left], ax
    call read_high
    jc .err
.done:
    mov si, s_d2
    call serial_print
    ret
.bad:
    mov si, s_khdr
    call serial_print
%ifdef DISKBOOT
    jmp sl_loaderr                  ; a try: back to the active slot; else halt16
%else
    jmp halt16
%endif
.err:
    mov si, s_kerr
    call serial_print
%ifdef DISKBOOT
    jmp sl_loaderr
%else
    jmp halt16
%endif

; read_high: [ld_left] sectors from LBA [ld_lba] to linear [ld_dst] (may be
; above 1 MiB), 127 at a time through the bounce buffer.  CF set on a disk
; error.
read_high:
.chunk:
    mov ax, [ld_left]
    test ax, ax
    jz .done
    cmp ax, CHUNK
    jbe .count_ok
    mov ax, CHUNK
.count_ok:
    mov [ld_n], ax
    mov [dap_k + 2], ax         ; sectors
    mov word [dap_k + 4], 0     ; buffer offset
    mov word [dap_k + 6], BOUNCE_SEG
    mov eax, [ld_lba]
    mov [dap_k + 8], eax        ; LBA, low dword
    mov dword [dap_k + 12], 0   ; LBA, high dword
    mov si, dap_k
    mov ah, 0x42                ; extended read
    mov dl, [boot_drive]
    int 0x13
    jc .rerr
    call unreal                 ; returns with interrupts off
    movzx ecx, word [ld_n]
    shl ecx, 7                  ; 512-byte sectors -> dwords
    mov esi, BOUNCE
    mov edi, [ld_dst]
    a32 rep movsd               ; DS:ESI -> ES:EDI, both 0-based with 4 GiB limits
    sti
    movzx eax, word [ld_n]
    add [ld_lba], eax
    sub [ld_left], ax
    shl eax, 9
    add [ld_dst], eax
    mov al, '.'
    call out_char
    jmp .chunk
.done:
    clc
    ret
.rerr:
    stc
    ret

; unreal: give DS and ES 4 GiB limits (base 0) and come back to real mode.
; CS is never reloaded, so the code keeps running as 16-bit real-mode code
; while PE is briefly set.  Returns with interrupts disabled.
unreal:
    cli
    push ds
    push es
    lgdt [gdt_desc]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp $+2
    mov bx, 0x10                ; flat 4 GiB data descriptor
    mov ds, bx
    mov es, bx
    and al, 0xFE
    mov cr0, eax
    jmp $+2
    pop es                      ; real-mode loads set the base (0) but keep
    pop ds                      ; the 4 GiB limit in the hidden descriptor
    ret

; ---------------------------------------------------------------------------
; build_page_tables: PML4[0] -> PDPT; PDPT[0..3] -> PD0..PD3; the 2048 PD
; entries map 0-4 GiB with 2 MiB pages (present, writable, PS).  Enough for
; the kernel image, its .bss, the E820 block and the framebuffer until
; mem.c builds the final tables.
build_page_tables:
    xor eax, eax
    mov di, PT_BASE
    mov cx, 0x6000 / 4
    rep stosd                   ; zero 0x1000-0x6FFF
    mov dword [PT_BASE], PT_BASE + 0x1000 + 3
    mov di, PT_BASE + 0x1000
    mov eax, PT_BASE + 0x2000 + 3
    mov cx, 4
.pdpt:
    mov [di], eax
    add eax, 0x1000
    add di, 8
    loop .pdpt
    mov di, PT_BASE + 0x2000
    mov eax, 0x83               ; present | writable | 2 MiB page
    mov cx, 2048
.pd:
    mov [di], eax
    add eax, 0x200000
    add di, 8
    loop .pd
    ret

; ---------------------------------------------------------------------------
; out_char: AL to COM1 (0x3F8) -- and, in the REALHW build while the text
; screen is still up, to the screen through the BIOS teletype.  Preserves all
; registers.
out_char:
    push ax
    push dx
    push ax
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20               ; no UART at all reads 0xFF: never waits
    jz .wait
    pop ax
    mov dx, 0x3F8
    out dx, al
%ifdef REALHW
    cmp byte [text_ok], 0
    je .done
    push bx
    mov ah, 0x0E
    mov bx, 0x0007
    int 0x10
    pop bx
.done:
%endif
    pop dx
    pop ax
    ret

; serial_print: print NUL-terminated string at DS:SI (out_char: COM1, and the
; screen in the REALHW build)
serial_print:
    push ax
.sp_loop:
    lodsb
    or al, al
    jz .sp_done
    call out_char
    jmp .sp_loop
.sp_done:
    pop ax
    ret

; serial_dec: print AX in decimal to COM1
serial_dec:
    push ax
    push bx
    push cx
    push dx
    mov bx, 10
    xor cx, cx
.div:
    xor dx, dx
    div bx
    push dx
    inc cx
    test ax, ax
    jnz .div
.out:
    pop ax                      ; next digit, most significant first
    add al, '0'
    call out_char
    loop .out
    pop dx
    pop cx
    pop bx
    pop ax
    ret

%ifdef REALHW
; ---------------------------------------------------------------------------
; out_hex: EAX as 8 hex digits (out_char)
out_hex:
    push eax
    push cx
    mov cx, 8
.h:
    rol eax, 4
    push eax
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .d
    add al, 'A' - '9' - 1
.d:
    call out_char
    pop eax
    loop .h
    pop cx
    pop eax
    ret

; ---------------------------------------------------------------------------
; vbe_find: walk the VBE mode list for the biggest mode that is supported,
; graphics, linear-framebuffer, 32 bits per pixel, direct color laid out as
; 0x00RRGGBB (what the kernel draws), and at most 1920x1080 (the kernel's
; buffers): 1920x1080 itself wins when listed.  The mode goes to [vbe_mode]
; (0: none) and its framebuffer/size/pitch into the boot-info block, not yet
; flagged valid (vbe_set does that once the mode is really set).
vbe_find:
    mov word [vbe_mode], 0
    mov dword [vbe_best], 0
    mov dword [VBEINFO], 'VBE2'     ; ask for the VBE 2.0+ block
    mov ax, 0x4F00
    mov di, VBEINFO                 ; ES = 0
    int 0x10
    cmp ax, 0x004F
    jne .none
    cmp dword [VBEINFO], 'VESA'
    jne .none
    mov ax, [VBEINFO + 4]           ; VBE version (BCD)
    mov [vbe_ver], ax
    mov eax, [VBEINFO + 14]         ; far pointer to the mode list
    mov [vbe_list], eax
    mov word [vbe_left], 256        ; never walk more than this many
.next:
    dec word [vbe_left]
    jz .walked
    les si, [vbe_list]              ; ES:SI = next mode number
    mov ax, [es:si]
    xor bx, bx
    mov es, bx
    cmp ax, 0xFFFF
    je .walked
    add word [vbe_list], 2
    mov [vbe_try], ax
    mov cx, ax
    mov ax, 0x4F01                  ; mode info -> ES:DI
    mov di, MODEINFO
    int 0x10
    cmp ax, 0x004F
    jne .next
    mov ax, [MODEINFO]              ; attributes: supported | graphics | LFB
    and ax, 0x0091
    cmp ax, 0x0091
    jne .next
    cmp byte [MODEINFO + 25], 32    ; bits per pixel
    jne .next
    cmp byte [MODEINFO + 27], 6     ; memory model: direct color
    jne .next
    cmp byte [MODEINFO + 32], 16    ; red at bit 16, green 8, blue 0
    jne .next
    cmp byte [MODEINFO + 34], 8
    jne .next
    cmp byte [MODEINFO + 36], 0
    jne .next
    cmp dword [MODEINFO + 40], 0    ; PhysBasePtr
    je .next
    movzx eax, word [MODEINFO + 18] ; width
    cmp ax, 1920
    ja .next
    movzx edx, word [MODEINFO + 20] ; height
    cmp dx, 1080
    ja .next
    imul eax, edx
    cmp eax, [vbe_best]
    jbe .next                       ; not bigger than the best so far
    mov [vbe_best], eax
    mov ax, [vbe_try]
    mov [vbe_mode], ax
    mov [BOOTINFO + 18], ax
    mov eax, [MODEINFO + 40]
    mov [BOOTINFO + 8], eax
    mov ax, [MODEINFO + 18]
    mov [BOOTINFO + 12], ax
    mov ax, [MODEINFO + 20]
    mov [BOOTINFO + 14], ax
    mov ax, [MODEINFO + 16]         ; BytesPerScanLine (banked modes)...
    cmp word [vbe_ver], 0x0300
    jb .pitch
    cmp word [MODEINFO + 50], 0     ; ...LinBytesPerScanLine on VBE 3.0
    je .pitch
    mov ax, [MODEINFO + 50]
.pitch:
    mov [BOOTINFO + 16], ax
    jmp .next
.walked:
    xor ax, ax
    mov es, ax
    cmp word [vbe_mode], 0
    je .none
    mov si, s_vbefound
    call serial_print
    mov ax, [BOOTINFO + 12]
    call serial_dec
    mov al, 'x'
    call out_char
    mov ax, [BOOTINFO + 14]
    call serial_dec
    mov si, s_mode
    call serial_print
    movzx eax, word [vbe_mode]
    call out_hex
    mov si, s_lfb
    call serial_print
    mov eax, [BOOTINFO + 8]
    call out_hex
    mov si, s_pitch
    call serial_print
    mov ax, [BOOTINFO + 16]
    call serial_dec
    mov si, s_crlf
    call serial_print
    ret
.none:
    xor ax, ax
    mov es, ax
    mov si, s_vbenone
    call serial_print
    ret

; vbe_set: set the mode vbe_find picked (linear framebuffer) and flag it in the
; boot-info block; without one, fall back to mode 0x143 (QEMU's numbering).
; Called last: nothing can be printed on the text screen after it.
vbe_set:
    mov si, s_vbeset
    call serial_print
    mov bx, [vbe_mode]
    test bx, bx
    jz .fallback
    or bx, 0x4000                   ; linear framebuffer
    mov ax, 0x4F02
    int 0x10
    cmp ax, 0x004F
    jne .fallback
    mov byte [text_ok], 0           ; graphics now: COM1 only from here on
    mov byte [0x0510], 1
    or dword [BOOTINFO + 4], BI_VBE
    mov dword [BOOTINFO], BOOTINFO_MAGIC
    mov si, s_vbe
    call serial_print
    ret
.fallback:
    mov si, s_vbeerr
    call serial_print
    mov byte [text_ok], 0
    call vbe_143
    ret

; ---------------------------------------------------------------------------
; load_ramdisk: the kernel's files, for a boot with no ATA disk behind it.
; The manifest at MANIFEST_LBA says how far the file data at DATA_LBA runs;
; LBAs MANIFEST_LBA .. end of data are copied to the top of a usable E820
; region: the highest 1 MiB-aligned spot that fits below 4 GiB - 1 MiB and
; above RD_MIN_ADDR.  Not just the region holding 1 MiB: on real machines that
; one can end well below RD_MIN_ADDR (a Dell laptop's ends at 156 MiB, with
; GBs usable further up).  That region is
; shortened so the kernel never hands the RAM out.  Any failure just leaves
; the RAM disk out: the kernel then looks for an ATA disk as before.
load_ramdisk:
    mov si, s_rd
    call serial_print
    ; -- where the files are: max(RD_SRC_LBA, roundup(17 + kernel sectors, 2048))
    movzx eax, word [k_sectors]
    add eax, KERNEL_LBA + 2047
    and eax, ~2047
    cmp eax, RD_SRC_LBA
    jae .src_ok
    mov eax, RD_SRC_LBA
.src_ok:
    mov [rd_src], eax
    ; -- the manifest, into the bounce buffer
    mov eax, [rd_src]
    mov [dap_k + 8], eax
    mov dword [dap_k + 12], 0
    mov word [dap_k + 2], MANIFEST_SECTORS
    mov word [dap_k + 4], 0
    mov word [dap_k + 6], BOUNCE_SEG
    mov si, dap_k
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc .fail
    mov ax, BOUNCE_SEG
    mov fs, ax
    cmp dword [fs:0], 'OSDE'        ; "OSDESKMT"
    jne .fail
    cmp dword [fs:4], 'SKMT'
    jne .fail
    mov cx, [fs:12]                 ; entry count
    cmp cx, 128
    ja .fail
    mov si, 16
    xor ebx, ebx                    ; end of the data, in sectors past DATA_LBA
.ent:
    jcxz .walked
    movzx eax, word [fs:si]         ; path length
    cmp ax, 4096
    ja .fail
    add si, 2
    add si, ax
    cmp si, MANIFEST_SECTORS * 512 - 12
    ja .fail
    mov eax, [fs:si + 4]            ; data offset (sectors)
    mov edx, [fs:si + 8]            ; length on disk (bytes)
    add edx, 511
    shr edx, 9
    add eax, edx
    cmp eax, ebx
    jbe .notmax
    mov ebx, eax
.notmax:
    add si, 12
    dec cx
    jmp .ent
.walked:
    add ebx, DATA_LBA - MANIFEST_LBA
    cmp ebx, 0x1FFFFF               ; bypass: up to 1 GiB of file data
    ja .fail
    mov [rd_sectors], ebx
    ; -- where: the highest 1 MiB-aligned spot, at the top of a usable E820
    ;    region below 4 GiB, that fits and sits above RD_MIN_ADDR
    mov dword [rd_addr], 0
    mov cx, [E820_BLOCK]
    mov di, E820_BLOCK + 8
.e:
    test cx, cx
    jz .picked
    cmp dword [di + 16], 1          ; usable
    jne .enext
    cmp dword [di + 4], 0           ; base below 4 GiB
    jne .enext
    mov eax, [di]                   ; base
    mov esi, 0xFFF00000             ; end = base + length, capped at 4 GiB - 1 MiB
    cmp dword [di + 12], 0
    jne .endok
    mov edx, [di + 8]
    add edx, eax
    jc .endok
    cmp edx, esi
    jae .endok
    mov esi, edx
.endok:
    mov edx, ebx
    shl edx, 9                      ; bytes
    neg edx
    add edx, esi                    ; end - bytes
    jnc .enext                      ; (carry clear: bigger than the space below end)
    and edx, 0xFFF00000
    cmp edx, RD_MIN_ADDR
    jb .enext
    cmp edx, eax                    ; must start inside this region
    jb .enext
    cmp edx, [rd_addr]
    jbe .enext
    mov [rd_addr], edx              ; the best spot so far
    mov [rd_ent], di
.enext:
    add di, 24
    dec cx
    jmp .e
.picked:
    mov edx, [rd_addr]
    test edx, edx
    jz .fail
    mov di, [rd_ent]
    sub edx, [di]                   ; that region now ends where the RAM disk starts
    mov [di + 8], edx
    mov dword [di + 12], 0
.read:
    mov ax, bx
    call serial_dec
    mov si, s_rdat
    call serial_print
    mov eax, [rd_addr]
    call out_hex
    mov si, s_crlf
    call serial_print
    mov eax, [rd_src]
    mov [ld_lba], eax
    mov eax, [rd_addr]
    mov [ld_dst], eax
    mov eax, [rd_sectors]
    mov [rd_rem], eax
.rdloop:                            ; [ld_left] is a word: feed read_high at most
    mov eax, [rd_rem]               ; 0xFF00 sectors a call; it advances ld_lba and
    cmp eax, 0xFF00                 ; ld_dst itself
    jbe .rdtake
    mov eax, 0xFF00
.rdtake:
    mov [ld_left], ax
    sub [rd_rem], eax
    call read_high
    jc .fail
    cmp dword [rd_rem], 0
    jne .rdloop
    mov eax, [rd_addr]
    mov [BOOTINFO + 20], eax
    mov dword [BOOTINFO + 24], MANIFEST_LBA
    mov eax, [rd_sectors]
    mov [BOOTINFO + 28], eax
    or dword [BOOTINFO + 4], BI_RDISK
    mov dword [BOOTINFO], BOOTINFO_MAGIC
    mov si, s_rdok
    call serial_print
    ret
.fail:
    mov si, s_rdfail
    call serial_print
    ret
%endif
%ifdef DISKBOOT

; ---------------------------------------------------------------------------
; disk_sig (DISKBOOT): LBA 0 of the boot drive into the bounce buffer; its
; disk signature (bytes 440-443) to BOOTINFO + 32, BI_DISKBOOT set.  A read
; error leaves the flag out (the kernel then boots like a disk without
; files and says so).
disk_sig:
    mov dword [dap_k + 8], 0
    mov dword [dap_k + 12], 0
    mov word [dap_k + 2], 1
    mov word [dap_k + 4], 0
    mov word [dap_k + 6], BOUNCE_SEG
    mov si, dap_k
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc .fail
    mov ax, BOUNCE_SEG
    mov fs, ax
    mov eax, [fs:440]
    mov [BOOTINFO + 32], eax
    or dword [BOOTINFO + 4], BI_DISKBOOT
    mov dword [BOOTINFO], BOOTINFO_MAGIC
    mov si, s_dsig
    call serial_print
    call out_hex
    mov si, s_crlf
    call serial_print
    ret
.fail:
    mov si, s_dsigerr
    call serial_print
    ret
s_dsig:     db 'disk boot: signature 0x', 0
s_dsigerr:  db 'disk boot: cannot read LBA 0', 13, 10, 0

; ---------------------------------------------------------------------------
; netonce (DISKBOOT): act on a "network boot once" request in the boot-control
; sector (see the top of this file).  Returns when this boot is the drive's:
; no request (the usual case, silent), or the network boot did not happen,
; which is shown on screen and passed to the kernel in the boot-info block
; (BI_NETONCE, the NO_ST_* reason at +36).
netonce:
    cmp byte [no_status], 0
    jne .back                       ; re-entered by the trampoline: the hand-off returned
    ; -- the partition table: entry 1 used, every used entry at BC_PART_MIN or later
    xor eax, eax
    mov cl, 0x42
    call bc_io
    jc .none
    cmp word [fs:510], 0xAA55
    jne .none
    cmp byte [fs:446 + 4], 0
    je .none
    mov si, 446
.part:
    cmp byte [fs:si + 4], 0         ; type 0: an unused entry
    je .pnext
    cmp dword [fs:si + 8], BC_PART_MIN
    jb .none                        ; something starts inside the boot area: an older layout
.pnext:
    add si, 16
    cmp si, 446 + 64
    jb .part
    mov eax, [fs:440]
    mov [bc_sig], eax
    ; -- the boot-control sector
    mov eax, BC_LBA
    mov cl, 0x42
    call bc_io
    jc .none
    cmp dword [fs:0], 'DVBO'
    jne .none
    cmp dword [fs:4], 'OTCT'
    jne .none
    cmp dword [fs:8], BC_VERSION
    jne .none
    cmp dword [fs:12], BC_NET1
    jne .none
    mov eax, [bc_sig]
    cmp [fs:16], eax
    jne .none                       ; written for another drive (or another install)
    call bc_sum
    jnz .none
    mov al, [fs:20]
    mov [bc_via], al
    mov si, s_no_req
    call serial_print
    ; -- clear it: zeros over the netonce block (+0..+31) only, so the rest of
    ; the sector (the core swap's slots block) stays; then read back over a
    ; non-zero buffer to be sure
    push es
    push fs
    pop es
    xor di, di
    xor eax, eax
    mov cx, 8
    rep stosd
    pop es
    mov eax, BC_LBA
    mov cl, 0x43                    ; extended write
    call bc_io
    jc .noclear
    mov dword [fs:0], 'DVBO'
    mov dword [fs:12], BC_NET1
    mov eax, BC_LBA
    mov cl, 0x42
    call bc_io
    jc .noclear
    xor eax, eax
    xor si, si
.zero:
    or eax, [fs:si]
    add si, 4
    cmp si, 32
    jb .zero
    test eax, eax
    jnz .noclear
    ; -- cleared: this one boot goes to the network
    call net_handoff                ; returns only when there is nothing to hand it to
    mov byte [no_status], NO_ST_NOROM
    mov si, s_no_norom
    jmp short .say
.noclear:
    mov byte [no_status], NO_ST_NOCLEAR
    mov si, s_no_noclr
    jmp short .say
.back:
    mov si, s_no_back
.say:
    call serial_print
    or dword [BOOTINFO + 4], BI_NETONCE
    movzx eax, byte [no_status]
    mov [BOOTINFO + 36], eax
.none:
    ret

; bc_sum: EAX = the sum of the 8 dwords of the netonce block (FS:0..31) in
; the bounce buffer; ZF set when it is 0, as a valid block's is.
bc_sum:
    xor eax, eax
    xor si, si
.l:
    add eax, [fs:si]
    add si, 4
    cmp si, 32
    jb .l
    test eax, eax
    ret

; bc_io: one sector at LBA EAX between the boot drive and the bounce buffer;
; CL = 0x42 (read) or 0x43 (write).  CF set on a disk error.  FS = the bounce
; buffer's segment on return.
bc_io:
    mov [dap_k + 8], eax
    mov dword [dap_k + 12], 0
    mov word [dap_k + 2], 1
    mov dword [dap_k + 4], BOUNCE_SEG << 16     ; offset 0, segment BOUNCE_SEG
    mov ah, cl
    mov al, 0                       ; (write: no verify)
    mov si, dap_k
    mov dl, [boot_drive]
    int 0x13
    push word BOUNCE_SEG
    pop fs
    ret

; net_handoff: hand this boot to the network card's boot ROM (its BEV) or to
; int 18h, as [bc_via] says, through the trampoline at TRAMP.  Never returns
; once it has handed over; returns when "ROM only" was asked for and no ROM is
; there.
net_handoff:
    mov byte [t_how], 0             ; int 18h
    cmp byte [bc_via], BC_VIA_INT18
    je .int18
    call find_bev
    jnc .rom
    cmp byte [bc_via], BC_VIA_ROM
    jne .int18
    ret
.rom:
    mov byte [t_how], 1
    mov si, s_no_rom
    call serial_print
    mov ax, [t_bev + 2]
    shl eax, 16
    mov ax, [t_bev]
    call out_hex                    ; segment, then offset
    mov si, s_crlf
    call serial_print
    jmp short .go
.int18:
    mov si, s_no_i18
    call serial_print
.go:
    mov al, [boot_drive]
    mov [t_drive], al
    mov si, tramp
    mov di, TRAMP
    mov cx, tramp_end - tramp
    rep movsb                       ; DS = ES = 0
    jmp 0x0000:TRAMP

; find_bev: the first option ROM in C0000-EFFFF (2 KiB steps) with a PnP
; expansion header ("$PnP", followed through its chain) for a network device
; (base type 02) with a Bootstrap Entry Vector.  CF clear and [t_bev] =
; offset, segment when found.
find_bev:
    mov dx, 0xC000
.rom:
    mov fs, dx
    cmp word [fs:0], 0xAA55
    jne .next
    movzx eax, byte [fs:2]          ; the ROM's size in 512-byte blocks
    test ax, ax
    jz .next
    shl eax, 9
    cmp eax, 0x10000
    jbe .sized
    mov eax, 0x10000
.sized:
    sub ax, 0x20                    ; the last offset a header may start at
    mov bp, ax
    mov bx, [fs:0x1A]               ; the first PnP header
    mov cx, 8                       ; at most 8 headers in a chain
.hdr:
    test bx, bx
    jz .next
    cmp bx, bp
    ja .next
    cmp dword [fs:bx], '$PnP'
    jne .next
    cmp byte [fs:bx + 0x12], 2      ; device base type: network controller
    jne .chain
    mov ax, [fs:bx + 0x1A]          ; Bootstrap Entry Vector
    test ax, ax
    jz .chain
    mov [t_bev], ax
    mov [t_bev + 2], dx
    clc
    ret
.chain:
    mov bx, [fs:bx + 6]             ; the next header
    loop .hdr
.next:
    add dx, 0x80                    ; 2 KiB
    cmp dx, 0xF000
    jb .rom
    stc
    ret

; The trampoline, copied to TRAMP and run there (so position-independent:
; data through TRAMP + (label - tramp)).  Far-calls the BEV, or int 18h; if
; that comes back, reads stage 2 again and enters it at 0x8002 with BL = why.
; A PXE ROM that gives up (no DHCP answer, no boot file; or PXELINUX's
; LOCALBOOT 0) usually calls int 18h instead of returning, and the BIOS would
; then try its next boot devices (the network again, then "no boot device").
; So for the BEV call the trampoline takes int 18h itself, and puts the BIOS's
; vector back when it comes back either way.
tramp:
    sti
    cmp byte [TRAMP + t_how - tramp], 1
    jne .i18
    cli
    mov eax, [0x18 * 4]
    mov [TRAMP + t_old18 - tramp], eax
    mov word [0x18 * 4], TRAMP + .back18 - tramp
    mov word [0x18 * 4 + 2], 0
    sti
    call far [TRAMP + t_bev - tramp]
.back18:                            ; the BEV returned, or gave up through int 18h
    cli
    xor ax, ax
    mov ds, ax
    mov eax, [TRAMP + t_old18 - tramp]
    mov [0x18 * 4], eax
    mov bl, NO_ST_ROM_RET
    jmp short .ret
.i18:
    int 0x18
    mov bl, NO_ST_I18_RET
.ret:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    cld
    push bx
    mov si, TRAMP + t_dap - tramp
    mov dl, [TRAMP + t_drive - tramp]
    mov ah, 0x42
    int 0x13
    pop bx
    jc .reset
    mov dl, [TRAMP + t_drive - tramp]
    jmp 0x0000:0x8002
.reset:
    mov al, 0xFE                    ; stage 2 is gone and cannot be read: restart
    out 0x64, al                    ; (the request is cleared, so that is a drive boot)
    mov dx, 0xCF9
    mov al, 0x06
    out dx, al
.halt:
    hlt
    jmp short .halt
t_bev:      dw 0, 0                 ; the BEV: offset, segment
t_old18:    dd 0                    ; the BIOS's int 18h vector while the BEV runs
t_how:      db 0                    ; 1 = the BEV, 0 = int 18h
t_drive:    db 0x80
align 4, db 0
t_dap:      db 0x10, 0              ; stage 2 again: 16 sectors from LBA 1 to 0x8000
            dw 16
            dw 0x8000, 0
            dq 1
tramp_end:
%if tramp_end - tramp > 256
%error "the netonce trampoline outgrew 0x0600-0x06FF"
%endif

no_status:  db 0                    ; NO_ST_*: why this boot is the drive's despite a request
bc_via:     db 0
bc_sig:     dd 0
s_no_req:   db 'Network boot once: requested; clearing the request', 13, 10, 0
s_no_rom:   db 'Network boot once: starting the network card ROM at ', 0
s_no_i18:   db 'Network boot once: asking the BIOS for the next boot device (int 18h)', 13, 10, 0
s_no_norom: db 'Network boot once: no network boot ROM found; booting from the drive', 13, 10, 0
s_no_noclr: db 'Network boot once: cannot clear the request; booting from the drive', 13, 10, 0
s_no_back:  db 'Network boot once: the network gave this start back; booting from the drive', 13, 10, 0
%endif
%ifdef DISKBOOT

; ---------------------------------------------------------------------------
; slots (DISKBOOT): choose the kernel slot (see the top of this file) and set
; [k_lba]; on a layout-2 drive, tell the kernel (BI_SLOT, +40, +44).  Runs
; after netonce, from both entry points.  No valid slots block: [k_lba] stays
; LBA 17 and nothing is printed.
slots:
    ; -- layout 2: entry 1 used, every used entry at BC_PART_MIN or later
    xor eax, eax
    mov cl, 0x42
    call bc_io
    jc .ret
    cmp word [fs:510], 0xAA55
    jne .ret
    cmp byte [fs:446 + 4], 0
    je .ret
    mov si, 446
.part:
    cmp byte [fs:si + 4], 0
    je .pnext
    cmp dword [fs:si + 8], BC_PART_MIN
    jb .ret
.pnext:
    add si, 16
    cmp si, 446 + 64
    jb .part
    mov eax, [fs:440]
    mov [sl_sig], eax
    or dword [BOOTINFO + 4], BI_SLOT
    xor eax, eax                    ; slot A, SLB_PLAIN until the block says otherwise
    mov [BOOTINFO + 40], eax
    mov [BOOTINFO + 44], eax
    ; -- the slots block of the boot-control sector
    mov eax, BC_LBA
    mov cl, 0x42
    call bc_io
    jc .ret
    cmp dword [fs:32], 'DVSL'
    jne .ret
    cmp dword [fs:36], 'OTS1'
    jne .ret
    mov eax, [sl_sig]
    cmp [fs:40], eax
    jne .ret                        ; written for another drive (or another install)
    call sl_sum
    jnz .ret
    mov ebx, [fs:44]                ; active
    cmp ebx, 1
    ja .ret
    cmp dword [fs:ebx * 4 + 56], 0
    jne .act
    xor ebx, ebx                    ; an empty active slot: A at LBA 17
.act:
    mov [sl_cfm], bl
    mov [sl_act], bl
    mov byte [sl_how], SLB_ACTIVE
    mov eax, [fs:52]                ; state
    cmp eax, SL_TRYING
    je .failed
    cmp eax, SL_ARMED
    jne .boot
    mov ebx, [fs:48]                ; try
    cmp ebx, 1
    ja .boot
    cmp dword [fs:ebx * 4 + 56], 0
    je .boot                        ; nothing in it
    mov [sl_try], bl
    mov dword [fs:52], SL_TRYING    ; written and read back before the slot loads
    mov byte [sl_how], SLB_NOWRITE
    call sl_put
    jc .boot
    mov al, [sl_try]
    mov [sl_act], al
    mov byte [sl_how], SLB_TRY
    jmp short .boot
.failed:
    mov byte [sl_how], SLB_FAILED
    mov dword [fs:52], SL_FAILED    ; (if it cannot be written, the next start finds trying again)
    call sl_put
.boot:
    call sl_set
.ret:
    ret

; sl_set: load slot [sl_act] ([k_lba]), tell the kernel (+40, +44 = [sl_how]),
; and print it (unless SLB_PLAIN)
sl_set:
    movzx eax, byte [sl_act]
    mov [BOOTINFO + 40], eax
    mov dword [k_lba], SLOT_A_LBA
    test al, al
    jz .a
    mov dword [k_lba], SLOT_B_LBA
.a:
    movzx ebx, byte [sl_how]
    mov [BOOTINFO + 44], ebx
    test bx, bx
    jz .r
    mov si, s_sl
    call serial_print
    add al, 'A'
    call out_char
    shl bx, 1
    mov si, [sl_msgs + bx]
    call serial_print
.r:
    ret

; sl_loaderr: load_kernel could not load the kernel (bad header, read error).
; A try: mark it failed and load the active slot instead; else halt16.
sl_loaderr:
    cmp byte [sl_how], SLB_TRY
    jne halt16
    mov eax, BC_LBA
    mov cl, 0x42
    call bc_io
    jc .go
    cmp dword [fs:32], 'DVSL'       ; (validated a moment ago, in this start)
    jne .go
    mov dword [fs:52], SL_FAILED
    call sl_put
.go:
    mov byte [sl_how], SLB_LOADERR
    mov al, [sl_cfm]
    mov [sl_act], al
    call sl_set
    jmp load_kernel                 ; (same stack depth: load_kernel returns to start2)

; sl_sum: EAX = the sum of the 24 dwords of the slots block (FS:32..127);
; ZF set when it is 0, as a valid block's is
sl_sum:
    xor eax, eax
    mov si, 32
.l:
    add eax, [fs:si]
    add si, 4
    cmp si, 128
    jb .l
    test eax, eax
    ret

; sl_put: the boot-control sector in the bounce buffer with a new state at
; +52: generation + 1, the check fixed, written, read back; CF set unless
; the read-back holds that state and a valid check.  Only +52, +96 and +124
; change; +0..+31 (netonce) and the rest are written back as read.
sl_put:
    inc dword [fs:96]
    mov dword [fs:124], 0
    call sl_sum
    neg eax
    mov [fs:124], eax
    mov eax, [fs:52]
    mov [sl_want], eax
    mov eax, BC_LBA
    mov cl, 0x43                    ; extended write
    call bc_io
    jc .r
    mov dword [fs:52], 0xFFFFFFFF   ; a read that changes nothing is noticed
    mov eax, BC_LBA
    mov cl, 0x42
    call bc_io
    jc .r
    mov eax, [sl_want]
    cmp [fs:52], eax
    jne .bad
    call sl_sum                     ; ZF and CF clear when valid
    jz .r
.bad:
    stc
.r:
    ret

align 4, db 0
k_lba:      dd KERNEL_LBA           ; load_kernel's first LBA: slot A, or B (30737)
sl_sig:     dd 0
sl_want:    dd 0
sl_how:     db 0                    ; SLB_*
sl_act:     db 0                    ; the slot to load
sl_cfm:     db 0                    ; the active (confirmed) slot
sl_try:     db 0
sl_msgs:    dw 0, s_sl_act, s_sl_try, s_sl_fail, s_sl_nowr, s_sl_lderr
s_sl:       db 'Kernel slot ', 0
s_sl_act:   db ' (confirmed)', 13, 10, 0
s_sl_try:   db ': trying it once', 13, 10, 0
s_sl_fail:  db ' (confirmed): the last try failed (it restarted before it was confirmed)', 13, 10, 0
s_sl_nowr:  db ' (confirmed): a try is armed but the boot-control sector cannot be written', 13, 10, 0
s_sl_lderr: db ' (confirmed): the try cannot be loaded', 13, 10, 0
%endif

; ---------------------------------------------------------------------------
; 32-bit protected mode: turn on PAE and long mode, then paging.
bits 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00
    COM1_PUTC 'P'
    mov eax, cr4
    or eax, 1 << 5              ; PAE
    mov cr4, eax
    mov eax, PT_BASE
    mov cr3, eax
    COM1_PUTC 'C'
    mov ecx, 0xC0000080         ; IA32_EFER
    rdmsr
    or eax, 1 << 8              ; LME
    wrmsr
    COM1_PUTC 'L'
    mov eax, cr0
    or eax, 1 << 31             ; PG: IA-32e mode is now active (compatibility mode)
    mov cr0, eax
    COM1_PUTC 'g'
    jmp 0x08:lm64               ; 64-bit code segment

; ---------------------------------------------------------------------------
; 64-bit mode: hand over to the kernel's _start (kernel/pm.asm).
bits 64
lm64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, 0x7C00
    COM1_PUTC 'T'
    mov rax, KERNEL_ADDR
    jmp rax

bits 16
; ---------------------------------------------------------------------------
; GDT for unreal mode and the mode switch.  The kernel loads its own GDT
; (pm.asm) with the same 0x08 / 0x10 selectors.
align 8
gdt:
    dq 0x0000000000000000   ; null
    dq 0x00AF9A000000FFFF   ; 0x08: 64-bit code (L=1)
    dq 0x00CF92000000FFFF   ; 0x10: data, base 0, limit 4 GiB
    dq 0x00CF9A000000FFFF   ; 0x18: 32-bit code, base 0, limit 4 GiB
gdt_desc:
    dw $ - gdt - 1
    dd gdt

; disk access packet for the kernel chunks (filled in by load_kernel)
align 4
dap_k:      db 0x10, 0
            dw 0                ; sectors
            dw 0, 0             ; buffer offset, segment
            dq 0                ; LBA
ld_lba:     dd 0
ld_dst:     dd 0
ld_left:    dw 0
ld_n:       dw 0
k_sectors:  dw 0                ; the kernel's size in sectors (load_kernel)
boot_drive: db 0x80
%ifdef REALHW
text_ok:    db 1                ; the text screen is still up (out_char)
vbe_mode:   dw 0
vbe_try:    dw 0
vbe_ver:    dw 0
vbe_left:   dw 0
vbe_list:   dd 0
vbe_best:   dd 0
rd_addr:    dd 0
rd_sectors: dd 0
rd_rem:    dd 0
rd_ent:     dw 0                    ; the E820 entry the RAM disk was cut from
rd_src:     dd 0                    ; the LBA the files start at (load_ramdisk)
s_vbefound: db 'VBE mode ', 0
s_mode:     db ' mode 0x', 0
s_lfb:      db ' lfb 0x', 0
s_pitch:    db ' pitch ', 0
s_vbenone:  db 'VBE: no 32-bit LFB mode up to 1920x1080 listed', 13, 10, 0
s_vbeset:   db 'Switching to graphics...', 13, 10, 0
s_rd:       db 'RAM disk: ', 0
s_rdat:     db ' sectors -> 0x', 0
s_rdok:     db 13, 10, 'RAM disk OK', 13, 10, 0
s_rdfail:   db 13, 10, 'RAM disk SKIPPED (no manifest / no room / read error)', 13, 10, 0
%endif

%ifdef DISKBOOT
s_enter:  db 'A DeviOS stage 2 (installed system)', 13, 10, 0
%elifdef REALHW
s_enter:  db 'A DeviOS stage 2 (real-hardware build)', 13, 10, 0
%else
s_enter:  db 'A', 13, 10, 0
%endif
s_vbe:    db 'VBE', 13, 10, 0
s_vbeerr: db 'VBE ERR', 13, 10, 0
s_e820:   db 'E820 ', 0
s_crlf:   db 13, 10, 0
s_k:      db 'K', 0
s_d2:     db 13, 10, 'D2', 13, 10, 0
s_kerr:   db 13, 10, 'KERNEL LOAD ERR', 13, 10, 0
s_khdr:   db 13, 10, 'KERNEL HEADER BAD', 13, 10, 0
s_nolm:   db 'NO LONG MODE', 13, 10, 0

%ifdef DISKBOOT
times 8192 - 24 - ($ - $$) db 0
db 'DVSLOTS1'                   ; this stage 2 boots the kernel slots (kernel/addons/update/bootslot.c)
%endif
%ifdef DISKBOOT
times 8192 - 16 - ($ - $$) db 0
db 'NETONCE1'                   ; this stage 2 acts on the boot-control sector (kernel/addons/net/netonce.c)
%endif
times 8192 - 8 - ($ - $$) db 0
db 'KMAX'                       ; read by the Makefile's kernel size guard
dd KERNEL_MAX_SECTORS * 512
