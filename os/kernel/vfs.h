/* vfs.h -- contract: files.  One tree, Linux paths, on every medium.
 *
 * Provider: kernel/vfs.c, the XFS driver, the media file system
 *           over manifest, ramfs/tmpfs, devfs.
 * Users:    everyone who touches files.  shell, coreutils, editor,
 *           /bin as a synthetic directory of native programs, ttys and
 *           /dev/null, CA store, /dev/random, WAVs,
 *           wallpapers, fonts, ui.conf, pages, cache.
 *
 * THE TREE (FHS):
 *   /bin, /usr/bin      programs: /bin is a synthetic directory
 *                       of native programs (vfs_synth_*); /usr/bin holds
 *                       compiled programs (real files)
 *   /etc                configuration (/etc/devios/NAME.conf, /etc/passwd,
 *                       /etc/hostname, /etc/devios-release, /etc/ssl/certs)
 *   /home/user          the user's home (the user is "user", uid 1000)
 *   /usr/share          shipped data: fonts, sounds, wallpapers, www
 *   /var, /tmp          writable scratch (/tmp is RAM on every boot)
 *   /dev                devfs: sda sda1 hda ram0 null zero tty* random ...
 *   /proc               optional synthetic files: uptime meminfo
 *                       mounts cpuinfo version
 *   plus paths, unchanged: /README.txt, /notes/..., /pictures/
 *   wallpaper.bmp, /compiler/stdint.h, /hello.c, and /usr/bin/devios-bootcheck
 *   (the ring-3 program the boot runs for the release tool's check).
 *
 * TWO KINDS OF ROOT (vfs_root_kind):
 *   media -- the netboot RAM disk or the website's disk: manifest (read-only, the files shipped
 *   from data/ and the
 *             extras of the image script) with a RAM overlay on top, so every path is
 *             writable but nothing survives a reboot.  The 128-entry,
 *             63-byte-path manifest limits stay (stage 2 parses the manifest
 *             too); the overlay has no such limits.
 *   xfs    -- the installed system: /dev/sda1 (XFS v5) mounted read-write
 *             on /.  Logs "xfs: mounted /dev/sda1 on /".
 *
 * PATHS given to vfs_* are absolute ("/etc/hostname"); relative paths are
 * resolved by proc.h against the process's working directory.  "." and
 * ".." and repeated slashes are handled; symlinks are followed (at most 8)
 * where the file system has them (XFS).  Names up to 255 bytes, paths up to
 * 1023.  Permissions are stored and shown but not enforced this round
 * (everything runs as root underneath; `user` is a name).
 *
 * Calls may block on disk I/O: task context or boot.  File handles are not
 * shared between tasks without the caller's own care (proc.h dups them). */
#ifndef VFS_H
#define VFS_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"

#define VFS_PATH_MAX 1024
#define VFS_NAME_MAX 255

/* open flags: Linux's values */
#define O_RDONLY    00
#define O_WRONLY    01
#define O_RDWR      02
#define O_ACCMODE   03
#define O_CREAT     0100
#define O_EXCL      0200
#define O_TRUNC     01000
#define O_APPEND    02000
#define O_NONBLOCK  04000
#define O_DIRECTORY 0200000
#define O_NOFOLLOW  0400000

/* mode bits: Linux's values */
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFLNK  0120000
#define S_IFREG  0100000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* directory entry types (Linux DT_*) */
#define VFS_DT_UNKNOWN 0
#define VFS_DT_FIFO    1
#define VFS_DT_CHR     2
#define VFS_DT_DIR     4
#define VFS_DT_BLK     6
#define VFS_DT_REG     8
#define VFS_DT_LNK    10

struct vfs_stat {
    uint64_t ino;
    uint32_t mode;          /* S_IF* | permission bits */
    uint32_t nlink;
    uint32_t uid, gid;
    uint64_t size;
    int64_t  atime, mtime, ctime;   /* UNIX seconds */
    uint32_t blksize;
    uint64_t blocks;        /* 512-byte units allocated */
    uint32_t dev;           /* the mount's id */
    uint32_t rdev;          /* device nodes: (major << 8) | minor */
};

struct vfs_dirent {
    uint64_t ino;
    uint8_t  type;          /* VFS_DT_* */
    char     name[VFS_NAME_MAX + 1];
};

typedef struct vfs_file vfs_file;

/* ------------------------------------------------------------- handles */
/* Open: a handle, or 0 with *err = -ENOENT/-EEXIST/-EISDIR/-ENOTDIR/
 * -EROFS/-ENOSPC/-ENAMETOOLONG ... (err may be 0 if not wanted). */
vfs_file *vfs_open(const char *path, int flags, uint32_t mode, int *err);
ssize_t   vfs_read(vfs_file *f, void *buf, size_t n);     /* bytes, 0 at EOF, -errno */
ssize_t   vfs_write(vfs_file *f, const void *buf, size_t n);
ssize_t   vfs_pread(vfs_file *f, void *buf, size_t n, uint64_t off);
ssize_t   vfs_pwrite(vfs_file *f, const void *buf, size_t n, uint64_t off);
int64_t   vfs_seek(vfs_file *f, int64_t off, int whence);  /* new offset or -errno (-ESPIPE on pipes/ttys) */
int       vfs_close(vfs_file *f);
int       vfs_fstat(vfs_file *f, struct vfs_stat *st);
int       vfs_ftruncate(vfs_file *f, uint64_t len);
int       vfs_fsync(vfs_file *f);
/* space for [0, len) without writing it, reading as zeros
 * (-EOPNOTSUPP where the file system can't); where byte off of the file is
 * on a block device and how many bytes from there are contiguous (-ENXIO:
 * a hole).  For the swap file. */
int       vfs_prealloc(vfs_file *f, uint64_t len);
struct blk_dev;
int       vfs_bmap(vfs_file *f, uint64_t off, struct blk_dev **dev, uint64_t *lba, uint64_t *bytes);
/* Directories (opened with O_DIRECTORY or any open of a directory):
 * 1 = one entry in *out ("." and ".." included), 0 = end, -errno. */
int       vfs_readdir(vfs_file *dir, struct vfs_dirent *out);
/* Devices: tty and block ioctls; -ENOTTY otherwise. */
int       vfs_ioctl(vfs_file *f, uint32_t req, void *arg);
/* Readiness for devices/pipes (VFS_POLLIN/OUT/HUP); regular files are
 * always ready. */
#define VFS_POLLIN  0x1
#define VFS_POLLOUT 0x4
#define VFS_POLLHUP 0x10
int       vfs_poll(vfs_file *f);

/* ------------------------------------------------------------- by path */
int vfs_stat(const char *path, struct vfs_stat *st);      /* follows a final symlink */
int vfs_lstat(const char *path, struct vfs_stat *st);
int vfs_mkdir(const char *path, uint32_t mode);           /* -EEXIST if there */
int vfs_mkdir_p(const char *path, uint32_t mode);         /* parents too; 0 if it exists */
int vfs_rmdir(const char *path);                          /* -ENOTEMPTY */
int vfs_unlink(const char *path);                         /* -EISDIR for directories */
int vfs_rename(const char *from, const char *to);         /* replaces a file at `to`; -EXDEV across mounts */
int vfs_truncate(const char *path, uint64_t len);
int vfs_chmod(const char *path, uint32_t mode);
int vfs_utime(const char *path, int64_t mtime);           /* touch */
int vfs_symlink(const char *target, const char *linkpath); /* -EPERM where unsupported */
ssize_t vfs_readlink(const char *path, char *buf, size_t cap);
/* Normalise (".", "..", "//", symlinks) into an absolute path. */
int vfs_realpath(const char *path, char *out, size_t cap);

/* Whole files.  vfs_read_all: kmalloc'd buffer with one extra NUL byte
 * after the data (*len excludes it); -EFBIG when larger than max.  Caller
 * kmfree's it.  vfs_write_all: create or replace (via a temporary name and
 * rename where the file system allows it). */
int vfs_read_all(const char *path, void **data, size_t *len, size_t max);
int vfs_write_all(const char *path, const void *data, size_t len);

/* --------------------------------------------------------------- mounts */
#define VFS_MNT_RDONLY 0x1
/* source "/dev/sda1" for disk file systems, "none" otherwise; fstype
 * "xfs", "media", "ramfs", "tmpfs", "devfs", "proc", "synth".  Logs
 * "vfs: mounted <source> on <target> type <fstype> (rw|ro)". */
int vfs_mount(const char *source, const char *target, const char *fstype, uint32_t flags);
int vfs_umount(const char *target);                        /* -EBUSY with open files */
int vfs_switch_root(const char *newroot);                  /* an xfs mount becomes "/" (install.c) */
struct vfs_mountinfo {
    char source[64];
    char target[128];
    char fstype[16];
    uint32_t flags;
};
int vfs_mounts(struct vfs_mountinfo *out, int max);
struct vfs_statfs {
    uint64_t bsize;                 /* bytes per block */
    uint64_t blocks, bfree, bavail; /* in bsize units */
    uint64_t files, ffree;          /* inodes */
    char     fstype[16];
};
int vfs_statfs(const char *path, struct vfs_statfs *out);
int vfs_sync(void);                 /* flush every writable mount (before reboot) */
int vfs_freeze_all(int force);      /* the shutdown: sync each disk mount, then read-only */
void vfs_thaw_all(void);            /* undo vfs_freeze_all (the power-off failed) */
#define VFS_ROOT_MEDIA 1
#define VFS_ROOT_XFS   2
#define VFS_ROOT_DISK(k) ((k) == VFS_ROOT_XFS)
int vfs_root_kind(void);

/* Mount the root and /dev, /tmp (and /proc when someone registered it);
 * logs "vfs: root is media" or "vfs: root is xfs /dev/sda1".  Called once
 * from kern_main after the block drivers. */
int vfs_init(void);

/* ------------------------------------------- synthetic files and devices
 * Nodes whose contents come from callbacks: device files (/dev/null,
 * /dev/tty1, /dev/random), /bin's native programs, /proc files.  Any
 * callback may be 0 (read 0 = EOF, write 0 = -EINVAL).  Callbacks run in
 * the caller's task.  The VFS creates the parent synthetic directories as
 * needed and lays a synthetic directory OVER the same path on the root
 * (that is how /bin and /dev appear on both kinds of root). */
struct vfs_node_ops {
    int     (*open)(void *ctx, int flags);
    ssize_t (*read)(void *ctx, void *buf, size_t n, uint64_t off, int flags);
    ssize_t (*write)(void *ctx, const void *buf, size_t n, uint64_t off, int flags);
    int     (*ioctl)(void *ctx, uint32_t req, void *arg);
    int     (*poll)(void *ctx);
    void    (*close)(void *ctx);
    uint64_t (*size)(void *ctx);    /* for stat; 0 if unknown */
    /* optional: a context per open file.  When set it runs
     * instead of open, and what it returns is the ctx every other op of that
     * file gets (close included); 0 and *err (-errno) to refuse the open. */
    void   *(*open_priv)(void *ctx, int flags, int *err);
};
/* Requests the Linux ABI sends to a synthetic device's ioctl op:
 *  VFS_IOC_LINUX  an ioctl the ABI does not handle itself: arg is a struct
 *                 vfs_linux_ioctl (the program's request and argument, and its
 *                 mm for ucopy_in/out).  -ENOTTY: not the device's.
 *  VFS_IOC_MMAP   mmap() of the device: arg is a struct vfs_mmap.  0 = the
 *                 device maps it: pages[] (kmalloc'd, one physical address per
 *                 page; the ABI frees it) or err; any other answer: the ABI's
 *                 usual private copy of the file's bytes. */
#define VFS_IOC_LINUX  0x564C4E58u      /* "VLNX" */
#define VFS_IOC_MMAP   0x564D4150u      /* "VMAP" */
struct mm;
struct vfs_linux_ioctl { uint32_t req; uint64_t arg; struct mm *mm; };
struct vfs_mmap { uint64_t off, len; uint32_t prot; uint64_t *pages; int wc, err; };
/* mode: S_IFCHR|0666 for a device, S_IFREG|0755 for a native program,
 * S_IFREG|0444 for a /proc file.  rdev for devices ((major << 8) | minor).
 * S_IFLNK|0777 for a symbolic link: read(ctx, buf, cap, 0, 0)
 * gives its target, which may change from call to call (/bin/sh); 0 bytes =
 * a dangling link.  The walk follows it like a real link.
 * 0, -EEXIST, -ENOMEM. */
int vfs_synth_node(const char *path, uint32_t mode, uint32_t rdev,
                   const struct vfs_node_ops *ops, void *ctx);
int vfs_synth_remove(const char *path);
/* a module's node: every op runs through the module's
 * guard (mod_call), and when the module goes away (unload, reload, crash)
 * the node leaves the tree and files still open on it get -ENODEV.  Its
 * ops/ctx must stay valid while the module lives.  vfs_synth_remove of a
 * node with open files unlinks it at once and frees it at the last close. */
struct module;
int vfs_synth_node_mod(const char *path, uint32_t mode, uint32_t rdev,
                       const struct vfs_node_ops *ops, void *ctx, struct module *owner);
/* If path is a synthetic node: 0 and its ops/ctx (proc.h uses this to run
 * /bin/ls without a file); -ENOENT otherwise. */
int vfs_synth_lookup(const char *path, const struct vfs_node_ops **ops, void **ctx);

#endif /* VFS_H */
