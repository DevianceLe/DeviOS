/* bootinfo.h -- what stage 2 (anim.asm) found on real hardware, for the kernel.
 *
 * Stage 2 leaves this block at BOOTINFO_ADDR in low memory (it zeroes the
 * magic first, so a warm reboot cannot leave a stale one).  Without the magic
 * the kernel behaves exactly as before: Bochs DISPI for the display, the ATA
 * disk for files.  It is only filled in by the network/real-hardware build of
 * stage 2 (nasm -DREALHW anim.asm), so ordinary QEMU disk boots are unchanged.
 *
 *   BI_VBE   stage 2 searched the VBE mode list and set a 32-bit direct-color
 *            linear-framebuffer mode: lfb/width/height/pitch describe it.
 *            Real video cards have no DISPI registers, and their framebuffer
 *            is not necessarily PCI BAR0 of a bus-0 device.
 *   BI_RDISK stage 2 copied the manifest + file data (disk LBAs rd_lba ..
 *            rd_lba + rd_sectors - 1) into RAM at rd_addr through int 13h.
 *            A network boot (iPXE sanboot) has no ATA disk behind it; the
 *            BIOS (iPXE) can read the image, the kernel cannot.  Stage 2 has
 *            already cut that RAM out of the E820 map.
 *
 * Kept to the kernel's cc-compatible subset: object-like #defines and a
 * plain struct read through a pointer. */
#ifndef BOOTINFO_H
#define BOOTINFO_H
#include <stdint.h>

#define BOOTINFO_ADDR   0x0520          /* = BOOTINFO in anim.asm */
#define BOOTINFO_MAGIC  0x49425644u     /* "DVBI" */
#define BI_VBE          0x1u
#define BI_RDISK        0x2u
#define BI_DISKBOOT     0x4u            /* stage 2 booted from the installed disk
                                           (anim.asm -DDISKBOOT); disk_sig is its MBR signature */
#define BI_NETONCE      0x8u            /* netonce.h: the drive held a "network boot once" request
                                           and this boot is the drive's anyway; netonce says why */
#define BI_SLOT         0x10u           /* bootslot.h: stage 2 chose the kernel slot on a layout-2
                                           drive; slot and slot_boot say which and why */
#define BI_AREA         0x20u           /* bootarea.h: devios.efi started a DeviOS that shares its drive; a block of its
                                           own says where its partitions are, disk_sig is the boot partition's */

struct bootinfo {
    uint32_t magic;         /* +0  BOOTINFO_MAGIC when valid */
    uint32_t flags;         /* +4  BI_* */
    uint32_t lfb;           /* +8  VBE PhysBasePtr */
    uint16_t width;         /* +12 */
    uint16_t height;        /* +14 */
    uint16_t pitch;         /* +16 bytes per scan line */
    uint16_t mode;          /* +18 the VBE mode number */
    uint32_t rd_addr;       /* +20 RAM disk physical address */
    uint32_t rd_lba;        /* +24 first disk LBA it holds */
    uint32_t rd_sectors;    /* +28 how many 512-byte sectors */
    uint32_t disk_sig;      /* +32 BI_DISKBOOT: the boot disk's MBR disk signature (bytes 440-443) */
    uint32_t netonce;       /* +36 BI_NETONCE: NETONCE_ST_* (netonce.h) */
    uint32_t slot;          /* +40 BI_SLOT: the kernel slot loaded, 0 = A (LBA 17), 1 = B (LBA 30737) */
    uint32_t slot_boot;     /* +44 BI_SLOT: BOOTSLOT_BOOT_* (bootslot.h): why that slot */
};

#endif
