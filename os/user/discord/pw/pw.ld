/* pw.ld -- screen-share: libpipewire-0.3.so.0 for Discord (pw.h) as one flat file from address 0 (ld --oformat binary).
 * pw_elf.asm's headers come first; its program headers take their sizes from the symbols here.  The writable part starts on a
 * page of its own; bss is not in the file (its PT_LOAD's memory size covers it, and the loader gives zeroes). */
SECTIONS
{
    . = 0;
    .pwhead : { *(.pwhead) }
    .text : { *(.text) *(.text.*) }
    .rodata : { *(.rodata) *(.rodata.*) }
    __pw_rx_end = .;
    . = ALIGN(4096);
    __pw_rw = .;
    .pwdyn : { *(.pwdyn) }
    .data : { *(.data) *(.data.*) }
    __pw_data_end = .;
    .bss : { *(.bss) *(.bss.*) *(COMMON) }
    __pw_end = .;
    __pw_rw_file = __pw_data_end - __pw_rw;
    __pw_rw_mem = __pw_end - __pw_rw;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
