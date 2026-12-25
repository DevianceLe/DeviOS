/* mediafs.c -- THE MODULE mediafs (mediafs.ko): the media root, file system
 * "media" (drvmod.h): manifest (tools/mkmanifest.py) on the boot
 * medium, shown as a ramfs whose files stay on the medium until they are
 * written (ramfs.c "backed" nodes).  Every path is writable in RAM; nothing
 * survives a reboot.  Mounted with VFS_MNT_RDONLY it is the bare manifest:
 * writes give -EROFS.  In the core's own image (bootmods.h);
 * an installed system has no use for it.
 *
 * Where the manifest is: LBA 4,000,000 of the website's disk (data at
 * 4,001,000), or LBA 0 of ram0, the RAM disk stage 2 copied from the netboot
 * image (ram0 holds exactly the boot image's LBAs 4,000,000 ..). */
#include "vfs.h"
#include "blk.h"
#include "klib.h"
#include "debug.h"
#include "disk_int.h"
#include "module.h"
#include "drvmod.h"
#include "bootmods.h"      /* MOD_F_STAYS */

#define MANIFEST_LBA 4000000
#define DATA_OFF     1000          /* data LBA - manifest LBA */
#define MAN_BYTES    16384
#define TREE_WIN     65536         /* bytes of a packed tree read at a time */

/* an entry whose path ends in '/' is a packed tree.
 * tools/mkmanifest.py packs whole subtrees into one entry when the files
 * would not fit the 128-entry cap or a path the 63-byte cap: the entry's
 * data is a ustar (regular files only, every member's data 512-aligned),
 * and each member becomes a backed file under that directory, with the
 * permission bits the tar gives.  Kernels before this skip such an entry
 * ("mediafs: /usr/include/: Invalid argument"). */
static uint64_t tar_octal(const uint8_t *p, int n)
{
    uint64_t v = 0;
    while (n > 0 && *p == ' ') p++, n--;
    for (int i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (uint64_t)(p[i] - '0');
    return v;
}

static int tar_sum_ok(const uint8_t *h)
{
    uint64_t sum = 0;
    for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
    return sum == tar_octal(h + 148, 8);
}

static uint32_t add_tree(struct vfs_mnt *m, blk_dev *dev, uint64_t lba, uint64_t len, const char *dir)
{
    uint8_t *win = kmalloc(TREE_WIN);
    if (!win) return 0;
    char path[VFS_PATH_MAX];
    size_t dl = strlen(dir);
    uint64_t sec = 0, wsec = 0, wn = 0, nsec = (len + 511) / 512;
    uint32_t files = 0;
    while (sec < nsec) {
        if (sec < wsec || sec >= wsec + wn) {
            uint64_t n = TREE_WIN / 512;
            if (n > nsec - sec) n = nsec - sec;
            if (blk_read(dev, lba + sec, (uint32_t)n, win)) { klog(KLOG_WARN, "mediafs: %s: read error", dir); break; }
            wsec = sec;
            wn = n;
        }
        const uint8_t *h = win + (sec - wsec) * 512;
        if (!h[0]) break;                                   /* the end blocks */
        if (!tar_sum_ok(h)) { klog(KLOG_WARN, "mediafs: %s: bad tar header at %llu", dir, (unsigned long long)sec); break; }
        uint64_t size = tar_octal(h + 124, 12);
        uint32_t mode = (uint32_t)tar_octal(h + 100, 8);
        size_t pl = strnlen((const char *)h + 345, 155), nl = strnlen((const char *)h, 100);
        if ((h[156] == '0' || h[156] == 0) && dl + 1 + pl + 1 + nl < sizeof path) {
            size_t o = dl;
            memcpy(path, dir, dl);                          /* dir ends in '/' */
            if (pl) { memcpy(path + o, h + 345, pl); o += pl; path[o++] = '/'; }
            memcpy(path + o, h, nl);
            path[o + nl] = 0;
            int rc = ramfs_add_backed_mode(m, path, size, dev, lba + sec + 1, mode & 0777);
            if (rc) klog(KLOG_WARN, "mediafs: %s: %s", path, kstrerror(rc));
            else files++;
        }
        sec += 1 + (size + 511) / 512;
    }
    kmfree(win);
    return files;
}

static int mediafs_mount(struct vfs_mnt *m, blk_dev *dev)
{
    uint64_t base = dev->bus == BLK_BUS_RAM ? 0 : MANIFEST_LBA;
    uint8_t *man = kmalloc(MAN_BYTES);
    if (!man) return -ENOMEM;
    int rc = blk_read(dev, base, MAN_BYTES / 512, man);
    if (!rc && (memcmp(man, "OSDESKMT", 8) || get_le32(man + 8) != 1)) rc = -EINVAL;
    if (!rc) rc = ramfs_mount(m);
    if (rc) {
        klog(KLOG_ERR, "mediafs: no manifest on %s (%s)", dev->name, kstrerror(rc));
        kmfree(man);
        return rc;
    }
    uint32_t n = get_le32(man + 12), off = 16, i, nfiles = 0;
    char path[VFS_PATH_MAX];
    for (i = 0; i < n && off + 2 <= MAN_BYTES; i++) {
        uint32_t pl = get_le16(man + off);
        if (off + 2 + pl + 12 > MAN_BYTES || pl >= sizeof path) break;
        memcpy(path, man + off + 2, pl);
        path[pl] = 0;
        off += 2 + pl;
        uint32_t len = get_le32(man + off), doff = get_le32(man + off + 4);
        off += 12;
        if (pl && path[pl - 1] == '/') {
            uint32_t k = add_tree(m, dev, base + DATA_OFF + doff, len, path);
            klog(KLOG_INFO, "mediafs: packed tree %s: %u files", path, k);
            nfiles += k;
            continue;
        }
        /* the manifest has no modes: the programs run (was buildhook.c's, at every start) */
        rc = ramfs_add_backed_mode(m, path, len, dev, base + DATA_OFF + doff, strncmp(path, "/usr/bin/", 9) ? 0644 : 0755);
        if (rc) klog(KLOG_WARN, "mediafs: %s: %s", path, kstrerror(rc));
        else nfiles++;
    }
    klog(KLOG_INFO, "mediafs: %u files from the manifest on %s%s", nfiles, dev->name,
         m->flags & VFS_MNT_RDONLY ? " (read-only)" : ", RAM overlay on top");
    kmfree(man);
    return 0;
}

static const struct vfs_fstype media_type = { "media", 0, mediafs_mount, 0 };
static int media_init(struct module *self) { return vfs_fstype_register(&media_type, self); }

MOD_INFO_BEGIN("mediafs", "1.0", "the root of a start from the boot medium")
    .init = media_init,
    .flags = MOD_F_STAYS,
MOD_INFO_END
