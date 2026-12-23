; image (bootmods.h has the format and why).  Assembled in kernel/ after the
; modules (kernel/mk/modboot.mk, build.dv's modules step); linker.ld puts the
; section at the end of kernel.bin, page-aligned.
;
; NO LABELS: every place is an `equ` of `$-$$` (an absolute constant), so
; nothing here reaches the core's symbol table (ksyms keeps every label of an
; allocated section), and a new module version moves nothing in the core.
;
; Adding a boot module: an incbin block like xfs's, an entry, and count + 1
bits 64
section .bootmods progbits alloc noexec nowrite align=4096

xfs_off equ $-$$
incbin "mod/xfs.ko"
xfs_len equ $-$$-xfs_off
times (16 - (($-$$) % 16)) % 16 db 0

; the entries: name (24 bytes), offset, length
db 'xfs'
times 24 - 3 db 0
dd xfs_off, xfs_len

; the trailer: magic, count, total bytes
db 'DVBMODS1'
dd 1
dd $-$$+4
