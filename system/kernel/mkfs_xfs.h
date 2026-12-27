/* mkfs_xfs.h -- the XFS formatter in ring 3 (mkfs_xfs.c
 * built with -DMKFS_RING3: dv-install, mkfs.xfs, xfs_info).  The kernel's
 * build of the same file (the module selftest-disk) keeps disk_int.h's
 * mkfs_xfs(blk_dev *).
 *
 * The block nodes (blk.c) answer three Linux block ioctls for it:
 *   BLKROSET  (int *ro) 0: open the write gate for this disk (blk_allow_write
 *             "dev": removable disks and QEMU scratch disks, the same
 *             rules the kernel's mkfs.xfs had, and storage drives: rule 7);
 *             -EBUSY while it is mounted
 *   BLKRRPART read the disk's partition table again (blk_rescan)
 *   BLKFLSBUF the disk's write cache out (blk_flush) */
#ifndef MKFS_XFS_H
#define MKFS_XFS_H
#include <stdint.h>

#define MKFS_BLKROSET   0x125Du
#define MKFS_BLKRRPART  0x125Fu
#define MKFS_BLKFLSBUF  0x1261u

struct mkfs_opts { const char *label; int force; void (*progress)(uint32_t done, uint32_t total); };

#ifdef MKFS_RING3
struct vfs_file;
struct mkfs_target {
    struct vfs_file *f;            /* the block node, open O_RDWR */
    uint64_t sectors;              /* its size in 512-byte sectors */
};
int mkfs_xfs_file(struct mkfs_target *t, const struct mkfs_opts *o);
#endif
#endif
