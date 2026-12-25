/* bootmods.h -- the modules the core carries in its boot image.
 *
 * Some add-ons are needed before the root file system can be read, or when it
 * cannot be: the panic screen (panic), the disks (ata, ahci), the keyboard for
 * F8 at the start (ps2), a network boot's root (mediafs), an installed
 * system's (xfs) and the rescue screen (rescue).  They are modules like the
 * others (kernel/mod/<name>.ko), but kernel/bootmods.asm puts their bytes at the
 * end of kernel.bin, after the core proper, so stage 2 loads them with the kernel
 * (kernel layout 2: the DVKL header's end address at +8 covers them).  They are
 * part of the core's image, so they are trusted as the core is.  Which modules:
 * BOOT_MODULES in kernel/mk/lead-modules.mk (and bootmods.asm's list).
 *
 * WHEN: a driver that has its own moment in the start is loaded
 * there, by name (mod_boot_load: panic, ata, ps2, ahci); mod_boot_init, before
 * vfs_init, loads the rest.  A driver that is missing or damaged is logged and
 * the start goes on without it.  modules.blacklist= leaves one out.
 *
 * DATA: the entry "ksyms" is not a module but the core's symbol table (ksyms.c
 * reads it where it lies).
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
#define BOOTMODS_NAME    24
#define BOOTMODS_MAX     32               /* entries */
#define BOOTMODS_KSYMS   "ksyms"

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

/* mod_info.flags of these modules (0x0008 CASCADE: drvmod.h has the numbers below).
 * STAYS: its file is only in the core's image, so it is not unloaded or reloaded in a running
 * system: a new version takes over at the next start. */
#define MOD_F_STAYS 0x0010

/* bundle.c (no heap, no locks: any time, any CPU): how many entries, -ENOENT without
 * an archive, -EIO when it is damaged; entry i's name, bytes and length (0: it lies outside the
 * archive); an entry's index, or -1 */
int bundle_count(void);
const void *bundle_entry(uint32_t i, char name[BOOTMODS_NAME], uint32_t *len);
int bundle_find(const char *name);

/* module.c.  One of the image's modules now: 0, or why not (logged; a second call for the same
 * one does nothing).  After debug_init. */
int mod_boot_load(const char *name);
/* all that are not loaded yet (kern.c, before vfs_init); the number loaded in all */
int mod_boot_init(void);
/* A fault whose way out to `top` (the guard of a call into a module) leads through code the root
 * lies on (vfs_root_on: its file system or its disk): 1 = do not unwind it.  The disk would stay
 * locked, or go away under the open files; a kernel panic saves a report and restarts. */
struct dbg_regs;
int mod_root_below(const struct dbg_regs *r, uint64_t top);
struct module;
int vfs_root_on(const struct module *m);
/* p lies in m's image */
int mod_holds(const struct module *m, const void *p);

#endif /* BOOTMODS_H */
