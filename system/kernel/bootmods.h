/* bootmods.h -- the modules the core carries in its boot image.
 *
 * Some drivers are needed before the root file system can be read: XFS, an
 * installed system's root.  They are modules like the others (kernel/mod/
 * <name>.ko), but kernel/bootmods.asm puts their bytes at the end of
 * kernel.bin, after the core proper, so stage 2 loads them with the kernel
 * (kernel layout 2: the DVKL header's end address at +8 covers them) and the
 * core loads them before vfs_init (module.c: mod_boot_init).  They are part of
 * the core's image, so they are trusted as the core is.  Which modules:
 *
 * IN MEMORY (linker.ld): [__image_end rounded up to 4 KiB, __load_end).  The
 * symbols are absolute, and bootmods.asm has no labels, so nothing about the
 * archive is in the core's symbol table: a build that changes only a boot
 * module changes kernel.bin from the archive on, plus the header's end
 * address (bytes 8..11) -- the core before it is byte for byte the same
 * (bootmods_core_len gives where that part ends).
 *
 * THE FORMAT (little-endian), read from its end:
 *   module bytes ...           each 16-byte aligned, at its offset
 *   entries[count]             32 bytes each: name (24, NUL-padded), u32 offset
 *                              from the archive's start, u32 length
 *   trailer (16 bytes)         "DVBMODS1", u32 count, u32 total bytes (all of it) */
#ifndef BOOTMODS_H
#define BOOTMODS_H
#include <stdint.h>
#include <stddef.h>

#define BOOTMODS_MAGIC   "DVBMODS1"
#define BOOTMODS_TRAILER 16
#define BOOTMODS_ENT     32

struct bootmods_ent { char name[24]; uint32_t off, len; };

/* Where kernel.bin's core part ends: the archive's start (its offset in the
 * image), or len when the image carries no archive.  Pure: works on any
 * kernel.bin in memory (dv-software may use it to see that two images differ
 * only in their boot modules; bytes 8..11 of the header differ too then). */
static inline size_t bootmods_core_len(const void *image, size_t len)
{
    const uint8_t *p = (const uint8_t *)image, *t = p + len - BOOTMODS_TRAILER;
    if (len < 4096 + BOOTMODS_TRAILER) return len;
    for (int i = 0; i < 8; i++) if (t[i] != (uint8_t)BOOTMODS_MAGIC[i]) return len;
    uint32_t total = (uint32_t)t[12] | (uint32_t)t[13] << 8 | (uint32_t)t[14] << 16 | (uint32_t)t[15] << 24;
    if (total > len || ((len - total) & 4095)) return len;
    return len - total;
}

/* module.c: load the boot image's modules (kern.c, before vfs_init); the
 * number loaded */
int mod_boot_init(void);

#endif /* BOOTMODS_H */
