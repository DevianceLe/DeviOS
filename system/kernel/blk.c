/* blk.c -- block devices (blk.h): the registry, Linux-like names, bounds- checked I/O, the write gate, /dev
 * nodes, and lsblk/blkid. Names are handed out at blk_register: sd<x> for AHCI and USB disks, hd<x> for
 * ata.c's IDE disks, ram0 for the stage-2 RAM disk, <disk>N for the partitions part.c finds. Every disk
 * starts read-only here; */
#include "blk.h"
#include "vfs.h"
#include "klib.h"
#include "debug.h"
#include "proc.h"
#include "bootinfo.h"
#include "disk_int.h"
#include "names.h"
#include "uproc.h"       /* ucopy_in (the block ioctls) */
#include "mkfs_xfs.h"

#define BLK_MAX 48
static blk_dev *devs[BLK_MAX];
static int ndev;
static int next_sd, next_hd;
static int vfs_up;
static int boot_from_disk = -1;      /* bootinfo: BI_DISKBOOT */
static uint32_t boot_sig;

int blk_count(void) { return ndev; }
blk_dev *blk_get(int i) { return i >= 0 && i < ndev ? devs[i] : 0; }

blk_dev *blk_find(const char *name)
{
    if (!name) return 0;
    if (!strncmp(name, "/dev/", 5)) name += 5;
    for (int i = 0; i < ndev; i++)
        if (!strcmp(devs[i]->name, name)) return devs[i];
    return 0;
}

static blk_dev *whole(blk_dev *d) { return d->parent ? d->parent : d; }

static void boot_info(void)
{
    if (boot_from_disk >= 0) return;
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    boot_from_disk = bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_DISKBOOT);
    boot_sig = boot_from_disk ? bi->disk_sig : 0;
}

int blk_booted_from_disk(void) { boot_info(); return boot_from_disk; }

static const char *bus_name(int bus)
{
    return bus == BLK_BUS_AHCI ? "ahci" : bus == BLK_BUS_USB ? "usb" :
           bus == BLK_BUS_ATA ? "ata" : "ram";
}

/* /dev nodes: byte-addressed reads and writes through the sector API */
static ssize_t node_rw(blk_dev *d, uint8_t *buf, size_t n, uint64_t off, int wr)
{
    uint64_t size = d->sectors * 512;
    if (off >= size) return 0;
    if (n > size - off) n = (size_t)(size - off);
    uint8_t *bb = kmalloc(65536);
    if (!bb) return -ENOMEM;
    size_t done = 0;
    int rc = 0;
    while (done < n) {
        uint64_t pos = off + done, lba = pos / 512;
        uint32_t skip = (uint32_t)(pos % 512);
        size_t chunk = n - done;
        if (chunk > 65536 - skip) chunk = 65536 - skip;
        uint32_t ns = (uint32_t)((skip + chunk + 511) / 512);
        if (wr && (skip || chunk % 512) && (rc = blk_read(d, lba, ns, bb)) < 0) break;
        if (!wr && (rc = blk_read(d, lba, ns, bb)) < 0) break;
        if (wr) {
            memcpy(bb + skip, buf + done, chunk);
            if ((rc = blk_write(d, lba, ns, bb)) < 0) break;
        } else memcpy(buf + done, bb + skip, chunk);
        done += chunk;
    }
    kmfree(bb);
    return done ? (ssize_t)done : rc;
}
static ssize_t node_read(void *ctx, void *buf, size_t n, uint64_t off, int fl)
{
    (void)fl;
    return node_rw(ctx, buf, n, off, 0);
}
static int selfbuild_fwcfg(void);
static ssize_t node_write(void *ctx, const void *buf, size_t n, uint64_t off, int fl)
{
    (void)fl;
    blk_dev *d = ctx;
    /* stage 9: the self-build is a ring-3 program; its OUT disk opens to it through
     * rule 5 of the write gate (blk.h), only when QEMU's fw_cfg says selfbuild=1 */
    if (!(whole(d)->flags & BLK_WRITABLE) && selfbuild_fwcfg()) blk_allow_write(d, "selfbuild");
    return node_rw(ctx, (uint8_t *)buf, n, off, 1);
}
static uint64_t node_size(void *ctx) { return ((blk_dev *)ctx)->sectors * 512; }
/* three Linux block ioctls for the ring-3 formatter (mkfs_xfs.h):
 * BLKROSET 0 opens the write gate as "dev" (rules 3 and 4 only: removable and QEMU
 * scratch disks; never while mounted), BLKRRPART rescans, BLKFLSBUF flushes */
static int node_ioctl(void *ctx, uint32_t req, void *arg)
{
    blk_dev *d = ctx;
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case MKFS_BLKROSET: {
        int ro;
        if (ucopy_in(li->mm, &ro, li->arg, 4, 1)) return -EFAULT;
        if (ro) return 0;
        if (vfs_dev_busy(d)) return -EBUSY;
        for (int i = 0; i < ndev; i++) if (devs[i]->parent == d && vfs_dev_busy(devs[i])) return -EBUSY;
        return blk_allow_write(d, "dev");
    }
    case MKFS_BLKRRPART: return blk_rescan(whole(d));
    case MKFS_BLKFLSBUF: return blk_flush(d);
    }
    return -ENOTTY;
}
static const struct vfs_node_ops node_ops = { 0, node_read, node_write, node_ioctl, 0, 0, node_size };

static uint32_t dev_rdev(blk_dev *d)
{
    blk_dev *w = whole(d);
    int idx = w->name[2] - 'a';
    if (w->bus == BLK_BUS_RAM) return 1 << 8;
    if (w->bus == BLK_BUS_ATA) return (uint32_t)(3 << 8 | (idx * 64 + d->part_no));
    return (uint32_t)(8 << 8 | ((idx * 16 + d->part_no) & 0xFF));
}

static void make_node(blk_dev *d)
{
    char p[32];
    ksnprintf(p, sizeof p, "/dev/%s", d->name);
    vfs_synth_node(p, S_IFBLK | 0660, dev_rdev(d), &node_ops, d);
}

/* called by vfs_init once /dev exists */
void blk_vfs_ready(void)
{
    vfs_up = 1;
    for (int i = 0; i < ndev; i++) make_node(devs[i]);
}

static int add(blk_dev *d)
{
    if (ndev >= BLK_MAX) return -ENOSPC;
    devs[ndev++] = d;
    if (vfs_up) make_node(d);
    return 0;
}

/* part.c calls this for each partition it finds */
int blk_add_partition(blk_dev *disk, int no, uint64_t start, uint64_t count, uint8_t mbr_type,
                      const uint8_t *gpt_type)
{
    blk_dev *p = kzalloc(sizeof *p);
    if (!p) return -ENOMEM;
    ksnprintf(p->name, sizeof p->name, "%s%d", disk->name, no);
    p->bus = disk->bus;
    p->flags = BLK_PARTITION | (disk->flags & (BLK_REMOVABLE | BLK_READONLY | BLK_BOOT | BLK_WRITABLE));
    p->sector_size = 512;
    p->sectors = count;
    memcpy(p->model, disk->model, sizeof p->model);
    p->parent = disk;
    p->part_no = no;
    p->start_lba = start;
    p->mbr_type = mbr_type;
    if (gpt_type) memcpy(p->gpt_type, gpt_type, 16);
    p->ops = disk->ops;
    p->drv = disk->drv;
    return add(p);
}

static void drop_partitions(blk_dev *disk)
{
    for (int i = 0; i < ndev;) {
        if (devs[i]->parent == disk) {
            char path[32];
            ksnprintf(path, sizeof path, "/dev/%s", devs[i]->name);
            if (vfs_up) vfs_synth_remove(path);
            kmfree(devs[i]);
            for (int j = i; j < ndev - 1; j++) devs[j] = devs[j + 1];
            ndev--;
        } else i++;
    }
}

int blk_register(blk_dev *d)
{
    boot_info();
    if (d->sector_size != 512) {
        klog(KLOG_WARN, "blk: %s-disk \"%s\" has %u-byte sectors: not supported",
             bus_name(d->bus), d->model, d->sector_size);
        return -EINVAL;
    }
    if (d->bus == BLK_BUS_RAM) strlcpy(d->name, "ram0", sizeof d->name);
    else if (d->bus == BLK_BUS_ATA) ksnprintf(d->name, sizeof d->name, "hd%c", 'a' + next_hd++);
    else {      /* the lowest free letter (a stick back after modreload usb-storage is sda again) */
        char nm[8];
        int k = 0;
        for (; k < 26; k++) {
            ksnprintf(nm, sizeof nm, "sd%c", 'a' + k);
            if (!blk_find(nm)) break;
        }
        strlcpy(d->name, nm, sizeof d->name);
        next_sd++;
    }
    d->flags &= ~(uint32_t)(BLK_WRITABLE | BLK_PARTITION);
    d->parent = 0;
    d->part_no = 0;
    d->start_lba = 0;
    /* the boot medium: a disk booted through the DISKBOOT stage 2 is found by
     * its MBR disk signature; otherwise the drivers flag it (hda, ram0) */
    if (boot_from_disk && d->bus != BLK_BUS_RAM) {
        uint8_t *s = kmalloc(512);
        if (s && d->ops->read(d, 0, 1, s) == 0 && get_le16(s + 510) == 0xAA55 &&
            get_le32(s + 440) == boot_sig && boot_sig)
            d->flags |= BLK_BOOT;
        kmfree(s);
    }
    int rc = add(d);
    if (rc) return rc;
    uint64_t bytes = d->sectors * 512;
    klog(KLOG_INFO, "blk: %s %llu bytes %s \"%s\"%s%s", d->name, (unsigned long long)bytes,
         bus_name(d->bus), d->model, d->flags & BLK_REMOVABLE ? " removable" : "",
         d->flags & BLK_BOOT ? " boot" : "");
    part_scan(d);
    if ((d->flags & BLK_REMOVABLE) && vfs_up) vfs_automount(d);
    return 0;
}

void blk_unregister(blk_dev *d)
{
    vfs_dev_gone(d);
    drop_partitions(d);
    for (int i = 0; i < ndev; i++)
        if (devs[i] == d) {
            char path[32];
            ksnprintf(path, sizeof path, "/dev/%s", d->name);
            if (vfs_up) vfs_synth_remove(path);
            for (int j = i; j < ndev - 1; j++) devs[j] = devs[j + 1];
            ndev--;
            break;
        }
    klog(KLOG_INFO, "blk: %s removed", d->name);
}

int blk_rescan(blk_dev *disk)
{
    disk = whole(disk);
    for (int i = 0; i < ndev; i++)
        if (devs[i]->parent == disk && vfs_dev_busy(devs[i])) return -EBUSY;
    drop_partitions(disk);
    part_scan(disk);
    return 0;
}

/* ---- disk trouble, and the update check's test faults */
static volatile uint32_t trouble;

uint32_t blk_trouble(void) { return trouble; }

void blk_note_trouble(blk_dev *d, const char *what)
{
    trouble++;
    klog(KLOG_WARN, "blk: %s: %s (disk trouble %u since this start)", d ? whole(d)->name : "?", what, trouble);
}

/* an I/O call's result: a device error counts as trouble (not a refusal) */
static int io_rc(blk_dev *d, int rc, const char *what)
{
    if (rc == -EIO || rc == -ETIMEDOUT) blk_note_trouble(d, what);
    return rc;
}

static struct { blk_dev *d; int mode; uint32_t n, min; } flt;   /* mode: 0 off, 1 reset, 2 lose, 3 the reset after a loss */

int blk_fault_take(blk_dev *d, uint64_t lba, uint32_t count)
{
    if (!flt.mode || whole(d) != flt.d) return 0;
    if (flt.mode == 3) {
        flt.mode = 0;
        klog(KLOG_WARN, "blk: test fault: the write at LBA %llu fails once (after the lost one)", (unsigned long long)lba);
        return 1;
    }
    if (count < flt.min || --flt.n) return 0;
    if (flt.mode == 1) {
        flt.mode = 0;
        klog(KLOG_WARN, "blk: test fault: the write at LBA %llu (%u sectors) fails once", (unsigned long long)lba, count);
        return 1;
    }
    flt.mode = 3;
    klog(KLOG_WARN, "blk: test fault: the write at LBA %llu (%u sectors) is lost", (unsigned long long)lba, count);
    return 2;
}

/* the fw_cfg command line holds "blk.faults=1" (QEMU only) */
static int faults_allowed(blk_dev *d)
{
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);
    if (n <= 0 || strncmp(whole(d)->model, "QEMU", 4)) return 0;
    cl[n] = 0;
    for (char *p = cl; (p = strstr(p, "blk.faults=1")); p++)
        if ((p == cl || p[-1] == ' ') && (p[12] == 0 || p[12] == ' ' || p[12] == '\n')) return 1;
    return 0;
}

static int blkfault_main(int argc, char **argv)
{
    blk_dev *d = argc >= 3 ? blk_find(argv[1]) : 0;
    long n = argc >= 4 ? kstrtol(argv[3], 0, 10) : 0, min = argc >= 5 ? kstrtol(argv[4], 0, 10) : 1;
    if (argc == 2 && !strcmp(argv[1], "status")) {
        p_dprintf(1, "disk trouble since this start: %u; test fault: %s\n", trouble,
                  !flt.mode ? "none" : flt.mode == 1 ? "reset" : flt.mode == 2 ? "lose" : "reset (after a loss)");
        return 0;
    }
    if (!d || (strcmp(argv[2], "off") && (argc < 4 || argc > 5 || n < 1 || min < 1 ||
                                          (strcmp(argv[2], "reset") && strcmp(argv[2], "lose"))))) {
        p_dprintf(2, "Usage: blkfault status | DISK reset N [MIN] | DISK lose N [MIN] | DISK off\n");
        return 2;
    }
    if (!faults_allowed(d)) {
        p_dprintf(2, "blkfault: only on a QEMU disk with blk.faults=1 on the fw_cfg command line\n");
        return 1;
    }
    flt.d = whole(d);
    flt.n = (uint32_t)n;
    flt.min = (uint32_t)min;
    flt.mode = !strcmp(argv[2], "off") ? 0 : !strcmp(argv[2], "reset") ? 1 : 2;
    klog(KLOG_NOTICE, "blk: test fault armed on %s: %s at write command %ld from now (of %ld sectors or more)",
         flt.d->name, argv[2], n, min);
    return 0;
}

static const struct proc_prog prog_blkfault = {
    "blkfault", blkfault_main, "test faults for the update check (QEMU only)",
    "Usage: blkfault status | DISK reset N [MIN] | DISK lose N [MIN] | DISK off\n"
    "reset N: the Nth write command from now fails once; the driver resets the port.\n"
    "lose N:  the Nth write command is acknowledged but never written, then the next\n"
    "         one fails once (a drive that lost its write cache in a reset).\n"
    "MIN:     count only write commands of at least MIN sectors (file data).\n"
    "Only with blk.faults=1 on QEMU's fw_cfg command line, on a QEMU disk.\n",
};

int blk_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    if (!d || !d->ops || !d->ops->read) return -ENODEV;
    if (lba > d->sectors || count > d->sectors - lba) return -EINVAL;
    if (!count) return 0;
    blk_dev *w = whole(d);
    return io_rc(d, d->ops->read(w, lba + d->start_lba, count, buf), "a read failed");
}

static int refusals;
int blk_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    if (!d || !d->ops) return -ENODEV;
    blk_dev *w = whole(d);
    if (!(w->flags & BLK_WRITABLE) || !d->ops->write || (w->flags & BLK_READONLY)) {
        if (refusals++ < 32)
            klog(KLOG_WARN, "blk: write refused on %s (not write-enabled)", d->name);
        return -EROFS;
    }
    if (lba > d->sectors || count > d->sectors - lba) return -EINVAL;
    if (!count) return 0;
    return io_rc(d, d->ops->write(w, lba + d->start_lba, count, buf), "a write failed");
}

int blk_flush(blk_dev *d)
{
    if (!d) return -ENODEV;
    blk_dev *w = whole(d);
    if (!(w->flags & BLK_WRITABLE) || !w->ops->flush) return 0;
    return io_rc(d, w->ops->flush(w), "a cache flush failed");
}

/* the fw_cfg command line's "blk.scratch=sda,sdb" (QEMU only: never the
 * file /etc/devios/cmdline, which a disk could carry) */
static int scratch_named(const char *name)
{
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);
    if (n <= 0) return 0;
    cl[n] = 0;
    char *p = strstr(cl, "blk.scratch=");
    if (!p || (p != cl && p[-1] != ' ')) return 0;
    p += 12;
    size_t l = strlen(name);
    while (*p && *p != ' ') {
        char *e = p;
        while (*e && *e != ',' && *e != ' ') e++;
        if ((size_t)(e - p) == l && !strncmp(p, name, l)) return 1;
        p = *e == ',' ? e + 1 : e;
    }
    return 0;
}

static int selfbuild_fwcfg(void)
{
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);
    if (n <= 0) return 0;
    cl[n] = 0;
    for (char *p = cl; (p = strstr(p, "selfbuild=1")); p++)
        if ((p == cl || p[-1] == ' ') && (p[11] == 0 || p[11] == ' ' || p[11] == '\n')) return 1;
    return 0;
}

/* the installer's target: exactly one fixed AHCI disk that is not the boot
 * medium.  0 and the disk in *out, or -ENODEV (none) / -EEXIST (several). */
int blk_install_target(blk_dev **out)
{
    blk_dev *t = 0;
    int n = 0;
    for (int i = 0; i < ndev; i++) {
        blk_dev *d = devs[i];
        if (d->parent || d->bus != BLK_BUS_AHCI || (d->flags & (BLK_REMOVABLE | BLK_BOOT | BLK_READONLY)))
            continue;
        t = d;
        n++;
    }
    if (out) *out = n == 1 ? t : 0;
    return n == 1 ? 0 : n ? -EEXIST : -ENODEV;
}

/* the installer entered the drive it installed with no restart
 * (install.c): from now on this system counts as started from that drive,
 * as after a cold start from it (the root's write gate, the updater, the
 * kernel slots).  0 or -errno. */
int blk_adopt_boot_disk(blk_dev *disk)
{
    if (!disk || disk->parent) return -EINVAL;
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    int rc = disk->ops->read(disk, 0, 1, s);
    if (!rc && (get_le16(s + 510) != 0xAA55 || !get_le32(s + 440))) rc = -EINVAL;
    uint32_t sig = rc ? 0 : get_le32(s + 440);
    kmfree(s);
    if (rc) return rc;
    boot_info();
    for (int i = 0; i < ndev; i++) {
        if (whole(devs[i]) == disk) devs[i]->flags |= BLK_BOOT;
        else devs[i]->flags &= ~(uint32_t)BLK_BOOT;
    }
    boot_sig = sig;
    boot_from_disk = 1;
    klog(KLOG_NOTICE, "blk: %s is the boot disk now (signature %08x)", disk->name, sig);
    return 0;
}

int blk_allow_write(blk_dev *d, const char *who)
{
    if (!d) return -ENODEV;
    blk_dev *w = whole(d);
    const char *why = 0;
    struct vfs_stat st;
    boot_info();
    if (w->flags & BLK_WRITABLE) return 0;
    if ((w->flags & BLK_READONLY) || !w->ops->write) why = 0;
    else if (w->flags & BLK_BOOT) {
        /* 2: our own root, booted from this very disk */
        if (boot_from_disk && who && !strcmp(who, "root")) why = "root";
    } else if (who && !strcmp(who, "install")) {
        /* 1: the auto-install flag and the installer's one target */
        blk_dev *t;
        if ((vfs_stat("/etc/devios/autoinstall", &st) == 0 || vfs_stat(OLD_ETC_DIR "/autoinstall", &st) == 0) &&
            blk_install_target(&t) == 0 && t == w)
            why = "install";
    } else if (w->flags & BLK_REMOVABLE) why = who ? who : "removable";      /* 3 */
    else if (scratch_named(w->name) && !strncmp(w->model, "QEMU", 4)) why = "scratch";   /* 4 */
    else if (who && !strcmp(who, "selfbuild") && selfbuild_fwcfg() && !strncmp(w->model, "QEMU", 4) &&
             !w->parent)
        why = "selfbuild";      /* 5 : the self-build's OUT disk, QEMU's fw_cfg only */
    if (!why) {
        klog(KLOG_WARN, "blk: write refused on %s (%s)", d->name, who ? who : "?");
        return -EPERM;
    }
    w->flags |= BLK_WRITABLE;
    for (int i = 0; i < ndev; i++) if (devs[i]->parent == w) devs[i]->flags |= BLK_WRITABLE;
    klog(KLOG_NOTICE, "blk: writes enabled on %s by %s", w->name, why);
    return 0;
}

/* ------------------------------------------------------------- commands */
/* lsblk's SIZE the way util-linux writes it: powers of 1024, one decimal
 * rounded to the nearest tenth and left out when it is 0 ("465.8G", "40G") */
static void human(uint64_t bytes, char *b, size_t cap)
{
    static const char u[] = "BKMGTPE";
    int i = 0;
    while (i < 6 && bytes >> (10 * (i + 1))) i++;
    uint64_t whole_ = bytes >> (10 * i), frac = i ? bytes & ((1ull << (10 * i)) - 1) : 0;
    if (frac) {
        frac = frac >= ~0ull / 1000 ? ((frac >> 10) * 1000) >> (10 * i - 10) : (frac * 1000) >> (10 * i);
        frac = (frac + 50) / 100;
        if (frac == 10) { whole_++; frac = 0; }
    }
    if (frac) ksnprintf(b, cap, "%llu.%llu%c", (unsigned long long)whole_, (unsigned long long)frac, u[i]);
    else ksnprintf(b, cap, "%llu%c", (unsigned long long)whole_, u[i]);
}

static int lsblk_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    p_printf("NAME    MAJ:MIN RM   SIZE RO TYPE MOUNTPOINTS\n");
    for (int i = 0; i < ndev; i++) {
        blk_dev *d = devs[i];
        char sz[16], mp[128];
        uint32_t rd = dev_rdev(d);
        human(d->sectors * 512, sz, sizeof sz);
        vfs_dev_mountpoint(d, mp, sizeof mp);
        int ro = !(whole(d)->flags & BLK_WRITABLE);
        p_printf("%s%-*s %3u:%-3u %2d %6s %2d %-4s %s\n", d->parent ? "`-" : "",
                 d->parent ? 5 : 7, d->name, rd >> 8, rd & 0xFF, !!(d->flags & BLK_REMOVABLE), sz, ro,
                 d->parent ? "part" : "disk", mp);
    }
    return 0;
}

static int blkid_main(int argc, char **argv)
{
    int found = 0;
    for (int i = 0; i < ndev; i++) {
        blk_dev *d = devs[i];
        if (argc > 1 && strcmp(argv[1], d->name) && strcmp(argv[1] + (strncmp(argv[1], "/dev/", 5) ? 0 : 5), d->name))
            continue;
        char info[160];
        if (vfs_probe_describe(d, info, sizeof info) == 0) {
            p_printf("/dev/%s: %s\n", d->name, info);
            found++;
        }
    }
    return found ? 0 : 2;
}

static const struct proc_prog prog_lsblk = { "lsblk", lsblk_main, "list block devices", "Usage: lsblk\n" };
static const struct proc_prog prog_blkid = { "blkid", blkid_main, "show file system types, labels and UUIDs",
                                             "Usage: blkid [/dev/NAME]\n" };

void blk_init(void)
{
    boot_info();
    proc_register(&prog_lsblk);
    proc_register(&prog_blkid);
    proc_register(&prog_blkfault);
    ata_blk_register();
    ahci_init();
    klog(KLOG_INFO, "blk: %d devices%s", ndev, boot_from_disk ? " (booted from disk)" : "");
}

int blk_pread(blk_dev *d, uint64_t off, void *buf, size_t n)
{
    uint8_t *b = buf, *bb = 0;
    int rc = 0;
    while (n && !rc) {
        uint64_t lba = off / 512;
        uint32_t skip = (uint32_t)(off % 512);
        if (!skip && n >= 512) {
            size_t whole_ = n / 512;
            if (whole_ > 4096) whole_ = 4096;
            rc = blk_read(d, lba, (uint32_t)whole_, b);
            b += whole_ * 512; off += whole_ * 512; n -= whole_ * 512;
            continue;
        }
        if (!bb && !(bb = kmalloc(512))) return -ENOMEM;
        size_t k = 512 - skip < n ? 512 - skip : n;
        rc = blk_read(d, lba, 1, bb);
        memcpy(b, bb + skip, k);
        b += k; off += k; n -= k;
    }
    kmfree(bb);
    return rc;
}
