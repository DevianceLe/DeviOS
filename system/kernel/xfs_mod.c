/* xfs_mod.c -- THE MODULE xfs (xfs.ko), the XFS driver out of
 * the core.
 *
 * One module built from the driver's files, which it includes:
 *   xfs.c        mount, the log-clean check, inodes, block maps, reading
 *   xfs_cache.c  the write-back cache and its journal
 *   xfs_alloc.c  free space, inode chunks, the AG btrees
 *   xfs_write.c  file and directory writes (xfs_fsops)
 * (mkfs.xfs and xfs_info are ring-3 programs since user/install,
 * kernel/mkfs_xfs.c built with -DMKFS_RING3.)
 *
 * WHERE IT COMES FROM.  An installed system's root is XFS, so the driver must
 * be there before the root is mounted: the core carries this module in its
 * boot image (kernel/bootmods.asm puts mod/xfs.ko at the end of kernel.bin,
 * which stage 2 loads with the kernel) and module.c's mod_boot_init loads it
 * before vfs_init.  Netboot (root on the boot medium) loads it the same way,
 * so the installer finds XFS registered.
 *
 * THE CORE'S SIDE.  vfs.c knows "xfs" only through the file system registry
 * (drvmod.h: vfs_fstype_register); the core's few direct users go through
 * this module's hooks (module.h mod_hook):
 *   fsync(m, ino)                  vfs_fsync on an XFS file (xfs_fsync)
 *   check_disk(checked, why, cap)  the updater's check after disk trouble
 *                                  (devupd.c calls the core's xfs_check_disk)
 *   busy(self, reload, msg, cap)   refuses unload/reload while an XFS file
 *                                  system is mounted: the root of an installed
 *                                  system always is, so a new XFS takes over at
 *                                  the next start (it comes in a new core's
 *                                  boot image)
 *
 * The module's two tasks (xfsd: commits and checkpoints; fsflush: the lazy
 * fsync of a log Linux wrote) end once no XFS file system is mounted, so the
 * module can go (netboot, nothing mounted).
 */
#define XFS_MODULE 1
#include "module.h"
#include "drvmod.h"
#include "proc.h"

static struct module *xfs_self;
/* tasks: the module's own (mod_task_spawn), so a crash in them is caught */
#define XFS_TASK(name, fn, stack) mod_task_spawn(xfs_self, name, fn, 0, stack)

#include "xfs.c"
#include "xfs_cache.c"
#include "xfs_alloc.c"
#include "xfs_write.c"

static int x_mounted(void)
{
    struct vfs_mountinfo mi[16];
    int n = vfs_mounts(mi, 16), k = 0;
    for (int i = 0; i < n && i < 16; i++) if (!strcmp(mi[i].fstype, "xfs")) k++;
    return k;
}

static int x_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    int k = x_mounted();
    if (!k) return 0;
    ksnprintf(msg, (size_t)cap, "%d XFS file system%s mounted (an installed system's root is one): a new XFS "
              "takes over at the next start", k, k == 1 ? " is" : "s are");
    return -EBUSY;
}

static int x_fsync(struct vfs_mnt *m, uint64_t ino) { return xfs_fsync(m, ino); }

/* for linux.ko (it finds them with mod_symbol; without them, an
 * older XFS, it does as before) */
static struct xfs_fs *x_fs(uint32_t dev)
{
    for (int i = 0; i < 8; i++) if (live_fs[i] && live_fs[i]->xc && live_fs[i]->xc->m && (uint32_t)live_fs[i]->xc->m->id == dev) return live_fs[i];
    return 0;
}
/* posix_fadvise on file ino of mount dev (vfs_stat's): 0, or -ENODEV when that is not an XFS */
long xfs_file_advise(uint32_t dev, uint64_t ino, int advice)
{
    struct xfs_fs *fs = x_fs(dev);
    return !fs ? -ENODEV : advice <= XFS_ADV_SEQ ? xfs_advise(fs->xc->m, ino, advice) : 0;
}
/* memory is short: up to want program frames out of the caches; returns how
 * many went, *held: how many they still hold.  Never waits: a cache in use
 * (the caller may be what uses it) gives nothing */
long xfs_cache_trim(uint64_t want, uint64_t *held)
{
    uint64_t went = 0, have = 0;
    for (int i = 0; i < 8; i++) {
        struct xcache *xc = live_fs[i] ? live_fs[i]->xc : 0;
        if (!xc) continue;
        if (went < want && !live_fs[i]->oplk.locked) {
            xfs_oplock(live_fs[i]);
            went += frames_back(xc, want - went);
            xfs_opunlock(live_fs[i]);
        }
        have += xc->n - xc->nbase + xc->npmfree;
    }
    *held = have;
    return (long)went;
}
MOD_EXPORT(xfs_file_advise)
MOD_EXPORT(xfs_cache_trim)
/* for selftest-disk.ko (xfs-read, xfs-write, ...): it could not load since XFS left the core */
MOD_EXPORT(xfs_probe)
MOD_EXPORT(xfs_set_crc)

static const struct vfs_fstype xfs_type = { "xfs", xfs_probe, xfs_mount, 0 };

static int x_init(struct module *self)
{
    xfs_self = self;
    return vfs_fstype_register(&xfs_type, self);
}

static void x_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    vfs_fstype_unregister(&xfs_type);
}

static const struct mod_hook x_hooks[] = {
    { "busy", (const void *)x_busy },
    { "fsync", (const void *)x_fsync },
    { "check_disk", (const void *)xfs_check_disk },
    { 0, 0 },
};

MOD_INFO_BEGIN("xfs", "1.0", "XFS v5 file system: the installed root and its journal")
    .init = x_init,
    .exit = x_exit,
    .hooks = x_hooks,
MOD_INFO_END
