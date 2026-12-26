/* bootarea.c -- the boot area of an installed drive: the MBR's boot code, stage 2 and the kernel at LBA 17
 * (out of install.c).  Part of the add-on update.ko (update_mod.c
 * includes it): the installer (install.ko: INSTIO_BOOT) and the updater (/dev/dvupdate: DVU_BOOT_*) write through
 * it.  update.h and installmod.h have the declarations, bootslot.c the two kernel slots. */
#include "disk_int.h"
#include "debug.h"
#include "bootslot.h"      /* a kernel written to LBA 17 makes slot A the confirmed slot */
#include "update.h"
#include "installmod.h"

static int write_check(blk_dev *d, uint64_t lba, uint32_t n, const void *buf)
{
    int rc = blk_write(d, lba, n, buf);
    if (rc) return rc;
    uint8_t *v = kmalloc((size_t)n * 512);
    if (!v) return -ENOMEM;
    rc = blk_read(d, lba, n, v);
    if (!rc && memcmp(v, buf, (size_t)n * 512)) rc = -EIO;
    kmfree(v);
    return rc;
}

/* the boot code on d: the kernel behind the MBR (from LBA 17), stage 2
 * (LBA 1-16), then the MBR's boot code (its first 440 bytes).  A null part
 * stays as it is on the disk (the install_update_boot); the kernel
 * must fit the load limit of the stage 2 in effect and the drive's boot
 * area, LBA 17 up to partition 1 (2048 on layout 1 drives, 65536 on layout
 * 2. */
int install_write_boot(blk_dev *d, const uint8_t *mbr, size_t lm, const uint8_t *st2, size_t ls,
                      const uint8_t *ker, size_t lk, char *why, size_t wcap)
{
    uint8_t *cur = 0;
    int rc = 0;
    if (mbr && lm < 440) { ksnprintf(why, wcap, "no /boot/mbr.bin"); return -EINVAL; }
    if (st2 && (ls != 8192 || memcmp(st2 + 8184, "KMAX", 4))) {
        ksnprintf(why, wcap, "no valid /boot/stage2-disk.bin");
        return -EINVAL;
    }
    if (!st2) {                                         /* the limit of the stage 2 on the disk */
        if (!(cur = kmalloc(512))) return -ENOMEM;
        if ((rc = blk_read(d, 16, 1, cur)) || memcmp(cur + 504, "KMAX", 4)) {
            kmfree(cur);
            ksnprintf(why, wcap, "the disk has no valid stage 2");
            return rc ? rc : -EINVAL;
        }
    }
    uint32_t limit = st2 ? get_le32(st2 + 8188) : get_le32(cur + 508);
    kmfree(cur);
    if (ker && (!lk || lk > limit)) {
        ksnprintf(why, wcap, "no /boot/kernel.bin that stage 2 can load");
        return -EFBIG;
    }
    uint8_t sec[512];
    uint32_t ks = (uint32_t)((lk + 511) / 512), p1 = 2048;
    if ((rc = blk_read(d, 0, 1, sec))) { ksnprintf(why, wcap, "reading the MBR: %s", kstrerror(rc)); return rc; }
    if (d->parent) {                                    /* our boot partition (bootarea.h): its first sector is the identity */
        p1 = BOOTSLOT_LBA_B;
        mbr = 0;
    } else if (get_le32(sec + 446 + 8) > p1) p1 = get_le32(sec + 446 + 8);
    if (ker && 17 + ks > p1) {
        ksnprintf(why, wcap, "the kernel does not fit this drive's boot area (%u sectors, room for %u)", ks, p1 - 17);
        return -EFBIG;
    }
    /* the kernel, then zeros up to LBA 2047 at least (a used drive's old
     * bytes never follow the kernel into memory; a kernel without the
     * layout-2 header is loaded as 2031 sectors) */
    if (ker) {
        if (ks < 2048 - 17) ks = 2048 - 17;
        uint8_t *kb = kzalloc((size_t)ks * 512);
        if (!kb) return -ENOMEM;
        memcpy(kb, ker, lk);
        rc = write_check(d, 17, ks, kb);
        kmfree(kb);
        if (!rc) rc = bootslot_slot_a_written(d, (uint32_t)((lk + 511) / 512));   /* bootslot.h: A confirmed */
    }
    if (!rc && st2) rc = write_check(d, 1, 16, st2);
    if (!rc && mbr) rc = blk_read(d, 0, 1, sec);
    if (!rc && mbr) {
        memcpy(sec, mbr, 440);
        rc = write_check(d, 0, 1, sec);
    }
    if (rc) ksnprintf(why, wcap, "writing the boot code: %s", kstrerror(rc));
    return rc;
}

/* new boot code for the disk this installed system booted from
 * (update.h; boot_disk: bootslot.c).  Its write gate is open: vfs_init mounted
 * the root read-write ("root").  Logs "install: boot code updated on /dev/<disk>". */
/* the bytes the booted drive's boot area holds for a kernel
 * (LBA 17 up to partition 1), or -errno */
long install_boot_room(void)
{
    char why[160];
    blk_dev *d = boot_dev(why, sizeof why);
    uint8_t sec[512];
    int rc = d ? blk_read(d, 0, 1, sec) : -ENODEV;
    if (rc) return rc;
    if (d->parent) return (long)BOOTSLOT_MAX_SECTORS * 512;
    uint32_t p1 = get_le32(sec + 446 + 8);
    return (long)((p1 > 2048 ? p1 : 2048) - 17) * 512;
}

int install_update_boot(const void *mbr, size_t lm, const void *st2, size_t ls,
                        const void *ker, size_t lk, char *why, size_t wcap)
{
    blk_dev *d = boot_dev(why, wcap);
    if (!d) return -ENODEV;
    if (!blk_booted_from_disk()) { ksnprintf(why, wcap, "this system was not started from an installed disk"); return -ENODEV; }
    int rc = blk_allow_write(d, "root");
    if (rc) { ksnprintf(why, wcap, "the disk is not writable"); return rc; }
    rc = install_write_boot(d, mbr, lm, st2, ls, ker, lk, why, wcap);
    if (!rc) rc = blk_flush(d);
    if (!rc) klog(KLOG_NOTICE, "install: boot code updated on /dev/%s", d->name);
    return rc;
}

/* the boot code only, each part only when it differs from
 * the drive's (the updater with kernel slots: the kernel goes to a slot) */
int install_update_bootcode(const void *mbr, size_t lm, const void *st2, size_t ls, char *why, size_t wcap)
{
    blk_dev *d = boot_dev(why, wcap);
    if (!d) return -ENODEV;
    if (!blk_booted_from_disk()) { ksnprintf(why, wcap, "this system was not started from an installed disk"); return -ENODEV; }
    uint8_t *cur = kmalloc(17 * 512);
    if (!cur) return -ENOMEM;
    int rc = blk_read(d, 0, 17, cur);
    if (rc) { ksnprintf(why, wcap, "reading the boot code: %s", kstrerror(rc)); kmfree(cur); return rc; }
    int mchg = mbr && lm >= 440 && !d->parent && memcmp(cur, mbr, 440);
    int schg = st2 && ls == 8192 && memcmp(cur + 512, st2, 8192);
    kmfree(cur);
    if (!mchg && !schg) {
        klog(KLOG_INFO, "install: boot code unchanged on /dev/%s", d->name);
        return 0;
    }
    if ((rc = blk_allow_write(d, "root"))) { ksnprintf(why, wcap, "the disk is not writable"); return rc; }
    rc = install_write_boot(d, mchg ? mbr : 0, lm, schg ? st2 : 0, ls, 0, 0, why, wcap);
    if (!rc) rc = blk_flush(d);
    if (!rc) klog(KLOG_NOTICE, "install: boot code updated on /dev/%s (%s%s%s)", d->name, mchg ? "MBR" : "",
                  mchg && schg ? ", " : "", schg ? "stage 2" : "");
    return rc;
}

int install_boot_compare(const void *mbr, size_t lm, const void *st2, size_t ls, const void *ker, size_t lk,
                         char *why, size_t wcap)
{
    blk_dev *d = boot_dev(why, wcap);
    if (!d) return -ENODEV;
    if (!blk_booted_from_disk()) { ksnprintf(why, wcap, "this system was not started from an installed disk"); return -ENODEV; }
    uint32_t ks = (uint32_t)((lk + 511) / 512), n;
    uint8_t *v = kmalloc(256 * 512), *t = kmalloc(256 * 512);
    int rc = v && t ? blk_read(d, 0, 17, v) : -ENOMEM;
    if (!rc && mbr && lm >= 440 && !d->parent && memcmp(v, mbr, 440)) { ksnprintf(why, wcap, "the MBR's boot code differs"); rc = -EIO; }
    if (!rc && st2 && ls == 8192 && memcmp(v + 512, st2, 8192)) { ksnprintf(why, wcap, "stage 2 differs"); rc = -EIO; }
    for (uint32_t o = 0; !rc && ker && o < ks; o += n) {
        n = ks - o < 256 ? ks - o : 256;
        size_t off = (size_t)o * 512, bytes = (size_t)n * 512;
        memset(t, 0, bytes);
        memcpy(t, (const uint8_t *)ker + off, off + bytes > lk ? lk - off : bytes);
        if ((rc = blk_read(d, 17 + o, n, v))) break;
        if (memcmp(t, v, bytes)) { ksnprintf(why, wcap, "the kernel at LBA 17 differs at sector %u", o); rc = -EIO; }
    }
    if (rc && rc != -EIO && rc != -ENOMEM) ksnprintf(why, wcap, "reading the boot area: %s", kstrerror(rc));
    kmfree(v);
    kmfree(t);
    return rc;
}
