/* mkfs_ext4.h -- the ext4 formatter in ring 3 (mkfs_ext4.c, always
 * built with -DMKFS_RING3: dv-install, mkfs.ext4).  Its target, its options and
 * the three block ioctls are mkfs_xfs.h's. */
#ifndef MKFS_EXT4_H
#define MKFS_EXT4_H
#include "mkfs_xfs.h"
int mkfs_ext4_file(struct mkfs_target *t, const struct mkfs_opts *o);
/* what a partition's first 4096 bytes hold: "ext4", "xfs" or 0 */
const char *drive_fs_name(const uint8_t *first4k);
#endif
