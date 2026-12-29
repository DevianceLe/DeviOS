/* ext4_mod.c -- THE ADD-ON ext4 (ext4.ko, in kernel.bin: BOOT_MODULES): ext4 whole, ext3 and ext2 read-only.
 *
 * One module built from the driver's files, which it includes (ext4_int.h says what is in which).  It is made like
 * xfs_mod.c and has the same entry points:
 *   the file system type "ext4" (drvmod.h: vfs_fstype_register), which takes ext3 and ext2 too
 *   hooks (module.h: mod_hook)
 *     fsync(m, ino)                 vfs_fsync on a file of it
 *     check_disk(checked, why, cap) the updater's check after disk trouble
 *     busy(self, reload, msg, cap)  no unload or reload while one is mounted
 *     opened(m, ino), closed(m, ino)  vfs.c, when it knows them: a file that is deleted while it is open stays until
 *                                   its last close (without them it goes at once, as on XFS)
 *     frozen(m, on)                 vfs_freeze_all and vfs_thaw_all: the drive is left as an unmount leaves it
 *   exports ext4_file_advise, ext4_cache_trim: as xfs_file_advise, xfs_cache_trim (linux.ko)
 * On the command line: ext4.fsync=1 fsync waits for its commit (0: as xfs.fsync, it comes within 1 s);
 * ext4.cache_mb=N the cache's size. */
#define EXT4_MODULE 1
#include "module.h"
#include "drvmod.h"
#include "proc.h"

static struct module *e4_self;

#include "ext4.c"
#include "ext4_cache.c"
#include "ext4_alloc.c"
#include "ext4_dir.c"
#include "ext4_write.c"

static int ec_ratask(void) { return mod_task_spawn(e4_self, "ext4ra", e4ra, 0, 0); }
int e4_hidden(const struct e4_fs *fs)
{
    int (*f)(const uint8_t *uuid) = (int (*)(const uint8_t *))(uintptr_t)mod_symbol("nvme_img_host");
    return f && f(fs->sb + 0x68);
}
MOD_EXPORT(e4_hidden)                                   /* 1: the ext4 that holds DeviOS's image file (nvme.ko's nvme_img_host, when there is one) */
static int ec_task(void) { return mod_task_spawn(e4_self, "ext4d", e4d, 0, 65536); }

static int e_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    int k = 0;
    for (int i = 0; i < 8; i++) if (e4_live[i]) k++;
    if (!k) return 0;
    ksnprintf(msg, (size_t)cap, "%d ext4 file system%s mounted: a new ext4 driver takes over when none is", k, k == 1 ? " is" : "s are");
    return -EBUSY;
}

/* as xfs_fsync: at once, with the commit (whole operations or none) within 1 s; ext4.fsync=1 waits for it */
static int fsync_mode = -1;
static int e_fsync(struct vfs_mnt *m, uint64_t ino)
{
    struct e4_fs *fs = E4(m);
    if (fsync_mode < 0) fsync_mode = (int)kcmdline_int("ext4.fsync", kcmdline_int("xfs.fsync", 0));
    return fs->rdonly ? 0 : ec_fsync(fs, (uint32_t)ino, fsync_mode > 0);
}
static void e_opened(struct vfs_mnt *m, uint64_t ino) { e4_opened(E4(m), ino); }
static void e_closed(struct vfs_mnt *m, uint64_t ino) { e4_closed(E4(m), ino); }

static int e_frozen(struct vfs_mnt *m, uint64_t on) { return ec_frozen(E4(m), on != 0); }

static struct e4_fs *e_fs(uint32_t dev)
{
    for (int i = 0; i < 8; i++) if (e4_live[i] && (uint32_t)e4_live[i]->m->id == dev) return e4_live[i];
    return 0;
}
/* posix_fadvise on file ino of mount dev (vfs_stat's): 0, or -ENODEV when that is not an ext4 */
long ext4_file_advise(uint32_t dev, uint64_t ino, int advice)
{
    struct e4_fs *fs = e_fs(dev);
    return !fs ? -ENODEV : advice <= E4_ADV_SEQ ? e4_advise(fs, ino, advice) : 0;
}
/* memory is short: up to want program frames out of the caches; returns how many went, *held: how many they still hold.
 * Never waits: a cache in use (the caller may be what uses it) gives nothing */
long ext4_cache_trim(uint64_t want, uint64_t *held)
{
    uint64_t went = 0, have = 0;
    for (int i = 0; i < 8; i++) {
        struct e4_cache *xc = e4_live[i] ? e4_live[i]->xc : 0;
        if (!xc) continue;
        if (went < want && !e4_live[i]->oplk.locked) {
            e4_oplock(e4_live[i]);
            went += frames_back(xc, want - went);
            e4_opunlock(e4_live[i]);
        }
        have += xc->n - xc->nbase + xc->npmfree;
    }
    *held = have;
    return (long)went;
}
MOD_EXPORT(ext4_file_advise)
MOD_EXPORT(ext4_cache_trim)

static const struct vfs_fstype ext4_type = { "ext4", e4_probe, e4_mount, 0 };

static int e_init(struct module *self)
{
    e4_self = self;
    return vfs_fstype_register(&ext4_type, self);
}
static void e_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    vfs_fstype_unregister(&ext4_type);
}

static const struct mod_hook e_hooks[] = {
    { "busy", (const void *)e_busy },
    { "fsync", (const void *)e_fsync },
    { "check_disk", (const void *)e4_check_disk },
    { "opened", (const void *)e_opened },
    { "closed", (const void *)e_closed },
    { "frozen", (const void *)e_frozen },
    { 0, 0 },
};

MOD_INFO_BEGIN("ext4", "1.0", "ext4 file system with its journal; ext3, ext2 read-only")
    .init = e_init,
    .exit = e_exit,
    .hooks = e_hooks,
MOD_INFO_END
