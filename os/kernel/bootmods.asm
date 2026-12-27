; bootmods.asm -- the modules the core carries in its boot
; image (bootmods.h has the format and why).  Assembled in kernel/ after the
; modules (kernel/mk/lead-modules.mk, build.dv's modules step); linker.ld puts the
; section at the end of kernel.bin, page-aligned.
;
; NO LABELS: every place is an `equ` of `$-$$` (an absolute constant), so
; nothing here reaches the core's symbol table (ksyms keeps every label of an
; allocated section), and a new module version moves nothing in the core.
;
; Adding a boot module (one line in each list below): a `body` and
; an `entry` with the same name, and the name in BOOT_MODULES
; (kernel/mk/lead-modules.mk).  The order here is the order mod_boot_init loads
; in what was not loaded by name before.
bits 64
section .bootmods progbits alloc noexec nowrite align=4096

%macro body 2                   ; a name for the assembler, the file
%1_off equ $-$$
incbin %2
%1_len equ $-$$-%1_off
times (16 - (($-$$) % 16)) % 16 db 0
%endmacro

%assign count 0
%macro entry 2                  ; its body's name, the entry's name: name (24 bytes), offset, length
%1_ent equ $-$$
db %2
times 24 - ($-$$-%1_ent) db 0
dd %1_off, %1_len
%assign count count+1
%endmacro

; ---- the bytes
body panic,   "mod/panic.ko"
body ata,     "mod/ata.ko"
body ahci,    "mod/ahci.ko"
body ps2,     "mod/ps2.ko"
body mediafs, "mod/mediafs.ko"
body xfs,     "mod/xfs.ko"
body ext4,    "mod/ext4.ko"
body rescue,  "mod/rescue.ko"
body intro,   "mod/intro.ko"
body ksyms,   "ksyms.bin"       ; not a module: the core's symbol table (tools/mksyms.py, ksyms.c)

; ---- the entries
entry panic,   'panic'
entry ata,     'ata'
entry ahci,    'ahci'
entry ps2,     'ps2'
entry mediafs, 'mediafs'
entry xfs,     'xfs'
entry ext4,    'ext4'
entry rescue,  'rescue'
entry intro,   'intro'
entry ksyms,   'ksyms'

; the trailer: magic, count, total bytes
db 'DVBMODS1'
dd count
dd $-$$+4
