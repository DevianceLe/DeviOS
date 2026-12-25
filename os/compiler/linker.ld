/* linker.ld -- linker script for the Stage-0 C compiler image (cc.bin), and for every 64-bit OS
 * program while programs are flat images loaded at 0x01000000 (ld -m elf_x86_64 -T
 * compiler/linker.ld): their runtime.c puts a 32-byte i386 entry stub in .text._start (it calls the
 * 64-bit entry through an address stored in its last 8 bytes).
 *
 * cc.bin is built -fno-pic, so it must load at its link address.  We pick
 * 0x01000000 (16 MB): above the kernel's bump-allocator reach (kalloc starts
 * at __free_ram_start ~0x526BC0 and only climbs a few MB), below
 * __free_ram_end (0x04000000) and the VGA LFB (0xFD000000), so nothing else
 * in the system touches it.  build_trigger reads cc.bin straight into here
 * with fat32_readfile and jumps to it via loader_run.
 *
 * _start (in runtime.c) lives in its own .text._start section so it lands at
 * the very front of the image -- the flat binary's first byte is the entry
 * point.  __bss_start / __bss_end bracket the zero-initialized data; the
 * flat binary carries no .bss bytes, so _start zeroes that range at entry. */
ENTRY(_start)

SECTIONS
{
    . = 0x01000000;

    .text : {
        *(.text._start)          /* _start first: it is the entry point */
        *(.text)
        *(.text.*)
    }

    .rodata : {
        *(.rodata)
        *(.rodata.*)
    }

    .data : {
        *(.data)
        *(.data.*)
    }

    .bss : {
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    /* .eh_frame is exception/unwind frame info; nothing here unwinds, so drop
     * it.  It must be discarded, not left as an orphan: an unplaced section is
     * laid out by the linker at a format-dependent spot, which shifted .data
     * (and therefore .bss and the __bss_start/__bss_end immediates _start uses)
     * by 0x60 between the ELF and --oformat binary links. */
    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame)
        *(.eh_frame_hdr)
        *(.gcc_exc_table)
    }
}
