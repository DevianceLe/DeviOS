/* install.c -- the core's side of the installer .
 *
 * The installer is the ring-3 program /usr/bin/dv-install (package
 * pkg-install) on /dev/install, whose kernel half is the module install.ko
 * (install_mod.c, package mod-install).  Only a boot medium that carries
 * /etc/devios/autoinstall loads it; that boot is in installer mode
 * (install_active()): desktop_run calls install_screen instead of starting
 * the desktop.  Without install.ko the screen says so ("install: failed
 * ..."), and the desktop never comes up over a medium that installs.
 *
 * What stays in the core:
 *   - installer mode, and the calls desktop_run makes into install.ko;
 *   - the boot area: install_write_boot, which the installer (INSTIO_BOOT)
 *     an installed system writes its boot code with no add-on. */
#include "disk_int.h"
#include "debug.h"
#include "names.h"         /* the names before DeviOS: an older tool's media */
#include "bootslot.h"      /* a kernel written to LBA 17 makes slot A the confirmed slot */
#include "module.h"
#include "installmod.h"

#define FLAG "/etc/devios/autoinstall"
#define OLD_FLAG OLD_ETC_DIR "/autoinstall"

__attribute__((used)) static const char has_installer[] = "install: done build ";

static int active;              /* installer mode: the boot medium carries the flag */
static const struct install_ops *ops;           /* install.ko */
static char why_not[160] = "The installer is running.";        /* under the install screen */

/* installer mode: kdisp.c and rescue.c show the install screen instead of the desktop */
int install_active(void) { return active; }
void install_ops_set(const struct install_ops *o) { ops = o; }
const char *install_note(void) { return why_not; }
void install_screen(void) { if (ops) ops->screen(); }
int install_go_live_pending(void) { return ops && ops->go_live_pending(); }

int install_go_live(void)
{
    int rc = ops ? ops->go_live() : -ENODEV;
    if (!rc) active = 0;
    return rc;
}

void install_init(void)
{
    struct vfs_stat st;
    if (vfs_root_kind() != VFS_ROOT_MEDIA || (vfs_stat(FLAG, &st) && (!NAMES_MOVED || vfs_stat(OLD_FLAG, &st)))) return;
    active = 1;                 /* installer mode, even with a bad flag (dv-install says why): never the desktop */
    klog(KLOG_NOTICE, "install: installer mode (the screen replaces the desktop)");
    char msg[120];
    if (mod_load("install", 0, msg, sizeof msg)) {
        klog(KLOG_ERR, "install: failed the add-on install.ko: %s", msg);
        ksnprintf(why_not, sizeof why_not, "Installation failed: %s. Restart the computer to try again.", msg);
    }
}

/* ---------------------------------------------------------- the boot area */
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

/* the boot code on d: the kernel behind the MBR (from LBA 17), stage 2 (LBA 1-16), then the MBR's boot code
 * (its first 440 bytes). */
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
    if (get_le32(sec + 446 + 8) > p1) p1 = get_le32(sec + 446 + 8);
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
 * (update.h).  Its write gate is open: vfs_init mounted the root read-write
 * ("root").  Logs "install: boot code updated on /dev/<disk>". */
static blk_dev *boot_disk(void)
{
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *b = blk_get(i);
        if ((b->flags & BLK_BOOT) && !b->parent) return b;
    }
    return 0;
}

/* the bytes the booted drive's boot area holds for a kernel
 * (LBA 17 up to partition 1), or -errno */
long install_boot_room(void)
{
    blk_dev *d = boot_disk();
    uint8_t sec[512];
    int rc = d ? blk_read(d, 0, 1, sec) : -ENODEV;
    if (rc) return rc;
    uint32_t p1 = get_le32(sec + 446 + 8);
    return (long)((p1 > 2048 ? p1 : 2048) - 17) * 512;
}

int install_update_boot(const void *mbr, size_t lm, const void *st2, size_t ls,
                        const void *ker, size_t lk, char *why, size_t wcap)
{
    blk_dev *d = boot_disk();
    if (!blk_booted_from_disk() || !d) { ksnprintf(why, wcap, "this system was not started from an installed disk"); return -ENODEV; }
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
    blk_dev *d = boot_disk();
    if (!blk_booted_from_disk() || !d) { ksnprintf(why, wcap, "this system was not started from an installed disk"); return -ENODEV; }
    uint8_t *cur = kmalloc(17 * 512);
    if (!cur) return -ENOMEM;
    int rc = blk_read(d, 0, 17, cur);
    if (rc) { ksnprintf(why, wcap, "reading the boot code: %s", kstrerror(rc)); kmfree(cur); return rc; }
    int mchg = mbr && lm >= 440 && memcmp(cur, mbr, 440);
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
    blk_dev *d = boot_disk();
    if (!blk_booted_from_disk() || !d) { ksnprintf(why, wcap, "this system was not started from an installed disk"); return -ENODEV; }
    uint32_t ks = (uint32_t)((lk + 511) / 512), n;
    uint8_t *v = kmalloc(256 * 512), *t = kmalloc(256 * 512);
    int rc = v && t ? blk_read(d, 0, 17, v) : -ENOMEM;
    if (!rc && mbr && lm >= 440 && memcmp(v, mbr, 440)) { ksnprintf(why, wcap, "the MBR's boot code differs"); rc = -EIO; }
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
