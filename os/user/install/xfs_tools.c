/* xfs_tools.c -- mkfs.xfs and xfs_info as ring-3 programs
 * (they were kernel commands in kernel/mkfs_xfs.c).  One source, two
 * programs (build/apps/mkfs.xfs, build/apps/xfs_info; the name picks the
 * command).  The format itself is kernel/mkfs_xfs.c built with -DMKFS_RING3,
 * the same code dv-install formats with.
 *
 *   mkfs.xfs [-f] [-L label] /dev/sdXN   quick format: metadata only; only
 *       removable disks (or a QEMU scratch disk named by blk.scratch=) can be
 *       written from here: the block node's BLKROSET 0 asks the write gate
 *   xfs_info /dev/NAME | mountpoint      the superblock's geometry */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "xfs_int.h"
#include "mkfs_ext4.h"
#include "dvsys.h"

static void out(int fd, const char *fmt, ...)
{
    char b[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) dv_write(fd, b, (size_t)n);
}

static const char *dev_name(const char *p) { return !strncmp(p, "/dev/", 5) ? p + 5 : p; }

static int show_geo(const char *path)
{
    int rc;
    uint8_t sb[512];
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &rc);
    if (!f) { out(2, "xfs_info: %s: %s\n", path, kstrerror(rc)); return 1; }
    ssize_t r = vfs_pread(f, sb, 512, 0);
    vfs_close(f);
    if (r != 512 || get_be32(sb) != XFS_SB_MAGIC) { out(1, "xfs_info: %s: not XFS\n", path); return 1; }
    uint32_t bs = get_be32(sb + 4);
    out(1, "meta-data=/dev/%-12s isize=%-6u agcount=%u, agsize=%u blks\n", dev_name(path), get_be16(sb + 104),
        get_be32(sb + 88), get_be32(sb + 84));
    out(1, "         =                       sectsz=%-5u attr=2, projid32bit=1\n", get_be16(sb + 102));
    out(1, "         =                       crc=1        finobt=%u, sparse=%u, rmapbt=%u\n",
        !!(get_be32(sb + 212) & RO_FINOBT), !!(get_be32(sb + 216) & IN_SPINODES), !!(get_be32(sb + 212) & RO_RMAPBT));
    out(1, "         =                       reflink=%u   bigtime=%u inobtcount=%u\n",
        !!(get_be32(sb + 212) & RO_REFLINK), !!(get_be32(sb + 216) & IN_BIGTIME), !!(get_be32(sb + 212) & RO_INOBTCNT));
    out(1, "data     =                       bsize=%-6u blocks=%llu, imaxpct=%u\n", bs,
        (unsigned long long)get_be64(sb + 8), sb[127]);
    out(1, "naming   =version 2              bsize=%-6u ascii-ci=0, ftype=%u\n", bs << sb[192], !!(get_be32(sb + 216) & IN_FTYPE));
    out(1, "log      =internal log           bsize=%-6u blocks=%u, version=2\n", bs, get_be32(sb + 96));
    out(1, "realtime =none                   extsz=%-6u blocks=0, rtextents=0\n", bs * get_be32(sb + 80));
    return 0;
}

/* /proc/mounts: the device mounted on target (an XFS one), 0 if none */
static int mount_source(const char *target, char *out_dev, size_t cap)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/mounts", (void **)&t, &n, 65536)) return 0;
    int found = 0;
    for (char *l = t; l && *l && !found; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *w[3] = { l, 0, 0 };
        for (int i = 1; i < 3; i++) { w[i] = w[i - 1] ? strchr(w[i - 1], ' ') : 0; if (w[i]) *w[i]++ = 0; }
        if (w[2] && !strcmp(w[1], target) && !strncmp(w[2], "xfs", 3) && (w[2][3] == ' ' || !w[2][3])) {
            strlcpy(out_dev, w[0], cap);
            found = 1;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(t);
    return found;
}

static int xfs_info_main(int argc, char **argv)
{
    if (argc < 2) { out(2, "usage: xfs_info /dev/NAME | mountpoint\n"); return 1; }
    char dev[96];
    struct vfs_stat st;
    if (!vfs_stat(argv[1], &st) && S_ISBLK(st.mode)) return show_geo(argv[1]);
    if (strncmp(argv[1], "/dev/", 5)) {
        char p[96];
        ksnprintf(p, sizeof p, "/dev/%s", argv[1]);
        if (!vfs_stat(p, &st) && S_ISBLK(st.mode)) return show_geo(p);
    }
    if (mount_source(argv[1], dev, sizeof dev)) return show_geo(dev);
    out(2, "xfs_info: %s: not an XFS device or mount point\n", argv[1]);
    return 1;
}

/* mkfs.ext4 is this program too (me: the name it was started by) */
static int mkfs_main(const char *me, int argc, char **argv)
{
    int e4 = !strcmp(me, "mkfs.ext4"), lmax = e4 ? 16 : 12;
    struct mkfs_opts o = { 0, 0, 0 };
    const char *dev = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f")) o.force = 1;
        else if (!strcmp(argv[i], "-L") && i + 1 < argc) o.label = argv[++i];
        else if (argv[i][0] == '-') { out(2, "%s: unknown option %s\n", me, argv[i]); return 1; }
        else dev = argv[i];
    }
    if (!dev) { out(2, "usage: %s [-f] [-L label] /dev/sdXN\n", me); return 1; }
    if (o.label && strlen(o.label) > (size_t)lmax) { out(2, "%s: label is longer than %d characters\n", me, lmax); return 1; }
    char path[96];
    if (strncmp(dev, "/dev/", 5)) ksnprintf(path, sizeof path, "/dev/%s", dev);
    else strlcpy(path, dev, sizeof path);
    struct vfs_stat st;
    if (vfs_stat(path, &st) || !S_ISBLK(st.mode)) { out(2, "%s: %s: no such device\n", me, dev); return 1; }
    int rc;
    vfs_file *f = vfs_open(path, O_RDWR, 0, &rc);
    if (!f) { out(2, "%s: %s: %s\n", me, path, kstrerror(rc)); return 1; }
    int ro = 0;
    rc = vfs_ioctl(f, MKFS_BLKROSET, &ro);
    if (rc == -EBUSY) { out(2, "%s: %s is mounted\n", me, path); vfs_close(f); return 1; }
    if (rc) { out(2, "%s: %s: %s (only removable or scratch disks)\n", me, path, kstrerror(rc)); vfs_close(f); return 1; }
    struct mkfs_target t = { f, st.size / 512 };
    uint64_t t0 = clock_ms();
    rc = e4 ? mkfs_ext4_file(&t, &o) : mkfs_xfs_file(&t, &o);
    vfs_close(f);
    if (rc == -EEXIST) {
        out(2, "%s: %s appears to contain an existing filesystem; use -f to overwrite it\n", me, path);
        return 1;
    }
    if (rc) { out(2, "%s: %s: %s\n", me, path, kstrerror(rc)); return 1; }
    klog(KLOG_INFO, "%s: %s formatted in %llu ms", me, path, (unsigned long long)(clock_ms() - t0));
    if (!e4) show_geo(path);
    /* the new file system shows in blkid and the automount (BLKRRPART on the whole disk) */
    char whole[96];
    strlcpy(whole, path, sizeof whole);
    size_t k = strlen(whole);
    while (k > 5 && whole[k - 1] >= '0' && whole[k - 1] <= '9') whole[--k] = 0;
    vfs_file *w = vfs_open(whole, O_RDONLY, 0, &rc);
    if (w) { vfs_ioctl(w, MKFS_BLKRRPART, 0); vfs_close(w); }
    return 0;
}

int main(int argc, char **argv)
{
    const char *me = argc > 0 && argv[0] ? argv[0] : "mkfs.xfs";
    const char *b = strrchr(me, '/');
    b = b ? b + 1 : me;
    if (!strcmp(b, "xfs_info")) return xfs_info_main(argc, argv);
    return mkfs_main(!strcmp(b, "mkfs.ext4") ? b : "mkfs.xfs", argc, argv);
}
