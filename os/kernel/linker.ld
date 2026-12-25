/* linker.ld -- linker script for the x86-64 long-mode kernel.
 *
 * Final physical memory map (everything is identity-mapped: virtual = physical;
 * addresses from `nm -n kernel/kernel.elf` and the boot log's mem: lines):
 *
 *   0x00000000-0x000004FF  real-mode IVT + BIOS data area
 *   0x00000510             VBE flag byte from stage 2
 *   0x00001000-0x00006FFF  stage 2's boot page tables (dead after mem_init)
 *   0x00007000-0x00007FFF  SMP trampoline (smp.c copies it there; was the boot stack)
 *   0x00008000-0x00009FFF  stage 2 (anim.asm)
 *   0x0000A000-0x0000AC07  E820 block from stage 2 (mem.c copies it at boot)
 *   0x00010000-0x0001FDFF  stage 2's kernel bounce buffer (free after boot)
 *   0x0009FC00-0x000FFFFF  EBDA, VGA hole, BIOS ROM (ACPI RSDP lives here)
 *   0x00100000-__image_end kernel image: .text (_start first), .rodata, .data
 *   (4 KiB up)-__load_end the boot image's modules (.bootmods,
 *                          the drivers a start needs before the drive can be read,
 *                          and the symbol table; bootmods.h).  It stays there
 *                          (stage 2 loads 512 KiB here: up to 0x0017FFFF)
 *   0x00180000-0x00FFFFFF  unused
 *   0x01000000-0x01FFFFFF  unused: was kept for the fixed-address i386 programs
 *                          (cc.bin at 0x01000000), gone.
 *                          Nothing of the kernel's lives here.
 *   0x02000000-__bss_end   .bss: wallpaper + back buffer + file buffers, the
 *                          IDT, the page tables (pt_start-pt_end), the syscall
 *                          stack and the AP stacks (pm.asm), every C static
 *   __bss_end-__stack_top  the boot CPU's kernel stack (256 KiB)
 *   __free_ram_start-      low arena (kalloc): up to the end of the E820
 *     <end of that region> usable region holding __free_ram_start, below 4 GiB
 *                          (0x1FFE0000 at -m 512M, 0xBFFE0000 at -m 16G)
 *   ...-0xFFFFFFFF         PCI hole: LFB (BAR0, ~0xFD000000, write-combining),
 *                          IOAPIC 0xFEC00000 and LAPIC 0xFEE00000 (uncached)
 *   0x100000000-top        high arena (kalloc_big), when RAM goes above 4 GiB
 *                          (0x100000000-0x440000000 at -m 16G)
 *
 * The small code model needs every symbol below 2 GiB; the whole kernel,
 * .bss and stacks included, ends a few tens of MB above 0x02000000. */
ENTRY(_start)

SECTIONS
{
    . = 0x100000;               /* = KERNEL_ADDR in anim.asm */
    __kernel_start = .;

    .text : {
        *(.text.entry)          /* _start (pm.asm): stage 2 jumps to the first byte */
        *(.text)
        *(.text.*)
    }

    .rodata : {
        *(.rodata)
        *(.rodata.*)
    }
    __core_ro_end = .;          /* the code and constants (install.c compares them) */

    /* page-aligned so no 4 KB page holds both code and written data: QEMU's
     * TCG re-checks every write to a page it has translated code from */
    . = ALIGN(4096);
    .data : {
        *(.data)
        *(.data.*)
    }
    __image_end = .;            /* the core proper ends here (panic.c, install.c, buildhook.c) */

    /* the boot image's modules (bootmods.asm, bootmods.h) and the symbol table,
     * page-aligned after the core; stage 2 loads them with it (pm.asm's
     * header says __load_end).  Both symbols are ABSOLUTE and the section
     * has no labels, so the core's symbol table does not see the archive:
     * a new boot module changes nothing before it. */
    . = ALIGN(4096);
    __bootmods = ABSOLUTE(.);
    .bootmods : {
        *(.bootmods)
    }
    __load_end = ABSOLUTE(.);   /* kernel.bin is __load_end - __kernel_start bytes */

    /* .bss lives above the 16-32 MB window once kept free for i386 programs
     * (cc.bin at 0x01000000, gone).  It is NOBITS: not in kernel.bin, zeroed by
     * _start.  pm.asm's page tables and stacks are page-aligned inside it. */
    . = 0x02000000;
    __bss_start = .;
    .bss (NOLOAD) : {
        *(.bss)
        *(.bss.*)
        *(COMMON)
    }
    . = ALIGN(4096);
    __bss_end = .;

    /* the boot CPU's kernel stack (pm.asm sets rsp to __stack_top).  Page-
     * aligned so no page holds both stack and program code (see .data). */
    __stack_bottom = .;
    . += 0x40000;
    __stack_top = .;

    /* free RAM: the low arena starts here; its end comes from E820 (mem.c) */
    __free_ram_start = .;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.dvatpatch.*)         /* DV_ATPATCH's code is only in the live patch (livepatch.h) */
        *(.eh_frame)
        *(.eh_frame_hdr)
    }
}
