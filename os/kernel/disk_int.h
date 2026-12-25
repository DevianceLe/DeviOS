/* disk_int.h -- the private interfaces between its own files (blk.c,
 * part.c, ahci.c, ata.c, vfs.c, ramfs.c, mediafs.c, xfs*.c, vfat.c,
 * install*.c).  Not a contract. */
#ifndef DISK_INT_H
#define DISK_INT_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "blk.h"
#include "vfs.h"

/* ---------------------------------------------------------- block layer */
int  part_scan(blk_dev *d);
int  blk_add_partition(blk_dev *disk, int no, uint64_t start, uint64_t count, uint8_t mbr_type,
                       const uint8_t *gpt_type);
/* what stands between a disk's name and a partition's number: sda1, but nvme0n1p1 */
static inline const char *blk_part_sep(const blk_dev *d) { return d->bus == BLK_BUS_NVME ? "p" : ""; }
int  blk_booted_from_disk(void);
int  blk_install_target(blk_dev **out);
int  blk_adopt_boot_disk(blk_dev *disk);  /* the installer entered this drive with no restart */
void blk_vfs_ready(void);
/* byte-addressed read through a sector bounce (any alignment) */
int  blk_pread(blk_dev *d, uint64_t off, void *buf, size_t n);

/* ------------------------------------------------- file system interface
 * Every file system names its nodes by a 64-bit number (XFS: the inode
 * number; ramfs: the node's address).  readdir never returns "." or "..":
 * the VFS adds them.  All calls run in the caller's task. */
struct vfs_mnt;
#define VFS_SET_MODE  1
#define VFS_SET_MTIME 2
struct vfs_fsops {
    int     (*lookup)(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nlen, uint64_t *ino);
    int     (*getattr)(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st);
    ssize_t (*read)(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off);
    ssize_t (*write)(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t n, uint64_t off);
    int     (*truncate)(struct vfs_mnt *m, uint64_t ino, uint64_t len);
    int     (*readdir)(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out);
    /* mode's S_IFMT picks a file, a directory or a symlink (target) */
    int     (*create)(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nlen, uint32_t mode,
                      const char *target, uint64_t *ino);
    int     (*unlink)(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nlen, int is_rmdir);
    int     (*rename)(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl,
                      uint64_t ddir, const char *dn, size_t dl);
    ssize_t (*readlink)(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap);
    int     (*setattr)(struct vfs_mnt *m, uint64_t ino, int what, uint32_t mode, int64_t mtime);
    int     (*sync)(struct vfs_mnt *m);
    int     (*statfs)(struct vfs_mnt *m, struct vfs_statfs *out);
    int     (*unmount)(struct vfs_mnt *m);
    /* optional (0: -EOPNOTSUPP): space for [0, len) without
     * writing it (reads as zeros); where byte off is on m->dev */
    int     (*prealloc)(struct vfs_mnt *m, uint64_t ino, uint64_t len);
    int     (*bmap)(struct vfs_mnt *m, uint64_t ino, uint64_t off, uint64_t *lba, uint64_t *bytes);
};
struct vfs_mnt {
    int      used, id, nopen, dead;
    char     target[128], source[64], fstype[16];
    uint32_t flags;                    /* VFS_MNT_RDONLY */
    const struct vfs_fsops *ops;       /* 0: a synthetic directory (devfs, proc) */
    void    *fs;
    uint64_t root;
    blk_dev *dev;
    struct module *owner;              /* the file system's module (drvmod.h), held while mounted */
};

/* file system mounts: fill m->ops, m->fs, m->root (m->flags may gain RDONLY) */
int ramfs_mount(struct vfs_mnt *m);
int xfs_mount(struct vfs_mnt *m, blk_dev *dev);
int vfat_mount(struct vfs_mnt *m, blk_dev *dev);
/* ramfs nodes whose bytes stay on a block device until written (mediafs) */
int ramfs_add_backed_mode(struct vfs_mnt *m, const char *path, uint64_t size, blk_dev *dev, uint64_t lba,
                          uint32_t perm);    /* with permission bits */
/* vfs_open / vfs_close of a node on any mount (ramfs's only, the others return):
 * a ramfs node unlinked while open stays, nameless, until its last close (POSIX; bash's
 * here-documents in /tmp open, unlink and go on reading) */
void ramfs_file_open(struct vfs_mnt *m, uint64_t ino);
void ramfs_file_close(struct vfs_mnt *m, uint64_t ino);
/* probes for blkid and automount: 0 and a one-line description */
int xfs_probe(blk_dev *d, char *buf, size_t cap);
int vfat_probe(blk_dev *d, char *buf, size_t cap);

/* -------------------------------------------------------------- vfs glue */
void vfs_automount(blk_dev *d);
void vfs_dev_gone(blk_dev *d);
int  vfs_dev_busy(blk_dev *d);
void vfs_dev_mountpoint(blk_dev *d, char *buf, size_t cap);
int  vfs_probe_describe(blk_dev *d, char *buf, size_t cap);
uint32_t disk_crc32c(uint32_t crc, const void *buf, size_t n);   /* xfs.c: raw, no inversion */

/* ------------------------------------------------------------- installer */
void install_init(void);
/* XFS quick format of a whole device or partition (mkfs_xfs.c); 0 or -errno */
#include "mkfs_xfs.h"       /* struct mkfs_opts */
int  mkfs_xfs(blk_dev *d, const struct mkfs_opts *o);

#endif
