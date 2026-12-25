/* efi.ld -- devios.efi: linked at 0, pages of 4 KiB, made a flat file by objcopy.  The firmware puts it anywhere, so
 * no byte of it may hold an address: the Makefile refuses a main.o that has such a relocation. */
ENTRY(efi_main)
SECTIONS
{
    . = 0;
    .head : { *(.head) }
    . = 0x1000;
    .text : { *(.text .text.*) *(.rodata .rodata.*) . = ALIGN(4096); }
    __text_end = .;
    .reloc : { *(.reloc) . = ALIGN(4096); }
    __data_start = .;
    .data : { *(.data .data.*) QUAD(0) . = ALIGN(4096); }
    __data_file_end = .;
    .bss : { *(.bss .bss.*) *(COMMON) . = ALIGN(4096); }
    __image_size = ABSOLUTE(.);
    __text_size = ABSOLUTE(__text_end - 0x1000);
    __data_size = ABSOLUTE(__data_file_end - __data_start);
    __data_vsize = ABSOLUTE(__image_size - __data_start);
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}
