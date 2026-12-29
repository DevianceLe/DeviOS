/* blk.c -- block devices (blk.h): the registry, Linux-like names, bounds-
 * checked I/O, the write gate, /dev nodes, and /proc/disks (lsblk, blkid
 * and blkfault are user/sys/disks.c).
 *
 * Names are handed out at blk_register: sd<x> for AHCI and USB disks, hd<x>
 * for ata.c's IDE disks, ram0 for the stage-2 RAM disk, <disk>N for the
 * partitions part.c finds.  Every disk starts read-only here; see blk.h for
 * the four ways blk_allow_write opens the gate (and nothing else does).
 */
#include "blk.h"
#include "vfs.h"
#include "klib.h"
#include "debug.h"
#include "bootinfo.h"
#include "bootarea.h"
#include "livepatch.h"   /* DV_INUSE_OK */
#include "disk_int.h"
#include "names.h"
#include "uproc.h"       /* ucopy_in (the block ioctls) */
#include "mkfs_xfs.h"
#include "ptext.h"
#include "module.h"      /* mod_on_gone */
#include "bootmods.h"    /* mod_boot_load, mod_holds */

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
static void ntfs_rw_forget(const blk_dev *d);         /* rule 6 of the write gate (blk_allow_write) */
static const char *storage_never(blk_dev *w);         /* rule 7 */
static int storage_listed(const blk_dev *w);

/* the drive we started from is shared with others (bootarea.h), and d is not one of our two partitions on it: never
 * written, whatever the gate says.  The one place that decides this; the drive as a whole is foreign too. */
static int foreign(blk_dev *d)
{
    const struct area_info *a = area_info();
    return a && (whole(d)->flags & BLK_BOOT) && d->start_lba != a->area_lba && d->start_lba != a->root_lba;
}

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
           bus == BLK_BUS_ATA ? "ata" : bus == BLK_BUS_NVME ? "nvme" : "ram";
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
        if (ro) return 0;                                  /* the gate never closes again */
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
    if (w->bus == BLK_BUS_NVME)                       /* nvme<c>n<n>: 32 numbers for each of its first two namespaces */
        return (uint32_t)(259 << 8 | (((w->name[4] - '0') * 64 + (w->name[6] - '1') * 32 + d->part_no) & 0xFF));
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
    ksnprintf(p->name, sizeof p->name, "%s%s%d", disk->name, blk_part_sep(disk), no);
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
            ntfs_rw_forget(devs[i]);
            kmfree(devs[i]);
            for (int j = i; j < ndev - 1; j++) devs[j] = devs[j + 1];
            ndev--;
        } else i++;
    }
}

/* the root is open for writing on the drive we started from: one that turns up now is another one, whatever is written on it
 * (a copy of ours that is plugged in).  Asked for shared drives only */
static int ours_is_open(void)
{
    for (int i = 0; i < ndev; i++)
        if (!devs[i]->parent && (devs[i]->flags & (BLK_BOOT | BLK_WRITABLE)) == (BLK_BOOT | BLK_WRITABLE)) return 1;
    return 0;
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
    else if (d->bus == BLK_BUS_NVME) { if (!d->name[0] || blk_find(d->name)) return -EINVAL; }   /* the driver's: nvme0n1 */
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
    if (boot_from_disk && d->bus != BLK_BUS_RAM && d->bus != BLK_BUS_NVME) {      /* a copy of our drive on an NVMe one is not it */
        const struct area_info *a = area_info();      /* a shared drive: our boot partition's first sector stands for the MBR */
        uint8_t *s = a && (a->bus || ours_is_open()) ? 0 : kmalloc(512);     /* a->bus: nvme.ko says which one it is */
        if (s && (!a || a->area_lba < d->sectors) && d->ops->read(d, a ? a->area_lba : 0, 1, s) == 0 && get_le16(s + 510) == 0xAA55 &&
            get_le32(s + 440) == boot_sig && boot_sig && (!a || !memcmp(s + offsetof(struct area_id, uuid), a->uuid, 16)))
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

/* a driver's module that goes without taking its disks along (a crash, a start that failed
 * half way): they go with it, and what is mounted from them gives errors */
static void blk_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = 0; i < ndev;)
        if (!devs[i]->parent && mod_holds(m, devs[i]->ops)) { blk_unregister(devs[i]); i = 0; }
        else i++;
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

/* the disk driver's commands (ahci.ko adds to them) and the time
 * spent waiting on them, for linux.ko's cpu0 log.  ahci_spin_us
 * is every microsecond a CPU spun on the disk (a command's wait, a busy port),
 * ahci_sleep_us the time tasks slept on it (the CPU was free meanwhile) */
uint64_t ahci_cmds, ahci_wait_us, ahci_spin_us, ahci_sleep_us;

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

/* /proc/disks (ptext.h): one line a device for lsblk, blkid and blkfault (user/sys/disks.c), then "trouble N MODE" */
static void disks_text(struct ptext *t)
{
    for (int i = 0; i < ndev; i++) {
        blk_dev *d = devs[i];
        uint32_t rd = dev_rdev(d);
        char mp[128];
        vfs_dev_mountpoint(d, mp, sizeof mp);
        ptext_printf(t, "%s %s %u %u %d %llu %d %s\n", d->name, d->parent ? "part" : "disk", rd >> 8, rd & 0xFF,
                     !!(d->flags & BLK_REMOVABLE), (unsigned long long)d->sectors, !(whole(d)->flags & BLK_WRITABLE) || foreign(d), mp);
    }
    ptext_printf(t, "trouble %u %d\n", trouble, flt.mode);
}

/* "probe NAME": what is on it;  "fault NAME reset|lose|off N MIN": the update check's test fault;
 * "info NAME" (storage, user/sys/storage.c), one line split by tabs, to the reader only (the serial number never goes to the log):
 *   disk  BUS MODEL SERIAL SECTORS yes|can|<why never>     yes: a storage drive, open to the write gate's rule 7; can: it may become one
 *   part  DISK NUMBER START SECTORS GPT-TYPE|- MBR-TYPE    GPT-TYPE: the 16 bytes as they lie on the drive, in hex */
static int disks_cmd(struct ptext *t, char *line)
{
    char *w[5], info[160];
    int rc = -EINVAL;
    ptext_words(line, w, 5);
    blk_dev *d = blk_find(w[1]);
    if (!d) return -ENODEV;
    if (!strcmp(w[0], "probe")) {
        rc = vfs_probe_describe(d, info, sizeof info);
        if (!rc) ptext_printf(t, "%s\n", info);
    } else if (!strcmp(w[0], "info")) {
        if (d->parent) {
            char g[40] = "-";
            static const uint8_t none[16];
            if (memcmp(d->gpt_type, none, 16))
                for (int i = 0; i < 16; i++) ksnprintf(g + 2 * i, 3, "%02x", d->gpt_type[i]);
            ptext_printf(t, "part\t%s\t%d\t%llu\t%llu\t%s\t%02x\n", d->parent->name, d->part_no, (unsigned long long)d->start_lba,
                         (unsigned long long)d->sectors, g, d->mbr_type);
        } else {
            const char *no = storage_never(d);
            ptext_printf(t, "disk\t%s\t%s\t%s\t%llu\t%s\n", bus_name(d->bus), d->model, d->serial, (unsigned long long)d->sectors,
                         no ? no : storage_listed(d) ? "yes" : "can");
        }
        rc = 0;
    } else if (!strcmp(w[0], "fault")) {
        if (!faults_allowed(d)) return -EPERM;
        flt.d = whole(d);
        flt.n = (uint32_t)kstrtoul(w[3], 0, 10);
        flt.min = (uint32_t)kstrtoul(w[4], 0, 10);
        flt.mode = w[2][0] == 'r' ? 1 : w[2][0] == 'l' ? 2 : 0;
        klog(KLOG_NOTICE, "blk: test fault armed on %s: %s at write command %u from now (of %u sectors or more)",
             flt.d->name, w[2], flt.n, flt.min);
        rc = 0;
    }
    return rc;
}
static struct ptext_file disks_file = { .path = "/proc/disks", .text = disks_text, .cmd = disks_cmd, .own_task = 1 };

int blk_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    if (!d || !d->ops || !d->ops->read) return -ENODEV;
    if (lba > d->sectors || count > d->sectors - lba) return -EINVAL;
    if (!count) return 0;
    blk_dev *w = whole(d);
    return io_rc(d, d->ops->read(w, lba + d->start_lba, count, buf), "a read failed");
}

/* RULE 6 OF THE WRITE GATE (ntfs): ONE NTFS partition, never its whole disk, opened for ntfs.ko while it has
 * the volume mounted for changes.  blk_allow_write(part, "ntfs") opens it only when
 *   - it is a partition (an NTFS volume without a partition table stays read only), on a disk that is not the one
 *     DeviOS started from (rule 2's disks never get here) and not one shared with it (foreign());
 *   - it is not an EFI system partition (GPT type, or MBR type 0xEF);
 *   - it holds an NTFS volume whose serial number the owner allowed in Settings ("allow <16 hex digits>" in
 *     /etc/devios/ntfs-write): the switch is checked here too, not only in the add-on.
 * The add-on adds its own blocks before it asks (a volume with a top-level cachyos folder; dirty, hibernated, an
 * unclean log) and closes the partition again with blk_allow_write(part, "ntfs-off") when it unmounts.  Only that
 * partition is open: its disk and the disk's other partitions stay as they were (no BLK_WRITABLE is set). */
#define NTFS_RW_MAX 8
static blk_dev *ntfs_rw[NTFS_RW_MAX];

static int ntfs_rw_open(const blk_dev *d)
{
    for (int i = 0; i < NTFS_RW_MAX; i++) if (ntfs_rw[i] && ntfs_rw[i] == d) return 1;
    return 0;
}

static void ntfs_rw_forget(const blk_dev *d)
{
    for (int i = 0; i < NTFS_RW_MAX; i++) if (ntfs_rw[i] == d) ntfs_rw[i] = 0;
}

static const uint8_t esp_type[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };

/* rule 6's checks: 0, or -EPERM */
static int ntfs_rw_ok(blk_dev *d)
{
    if (!d->parent || !memcmp(d->gpt_type, esp_type, 16) || d->mbr_type == 0xEF) return -EPERM;
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    int rc = blk_read(d, 0, 1, s);
    if (!rc && (memcmp(s + 3, "NTFS    ", 8) || get_le16(s + 510) != 0xAA55)) rc = -EPERM;
    char want[20];
    ksnprintf(want, sizeof want, "%016llx", (unsigned long long)get_le64(s + 72));
    kmfree(s);
    if (rc) return rc;
    char *b = 0;
    size_t n = 0;
    if (vfs_read_all("/etc/devios/ntfs-write", (void **)&b, &n, 16384) < 0 || !b) return -EPERM;
    rc = -EPERM;
    for (char *l = b; l && *l && rc;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        while (*l == ' ' || *l == '\t') l++;
        if (!strncmp(l, "allow", 5)) {
            char *v = l + 5;
            while (*v == ' ' || *v == '\t') v++;
            int i = 0;
            for (; i < 16 && v[i]; i++) if ((v[i] >= 'A' && v[i] <= 'F' ? v[i] + 32 : v[i]) != want[i]) break;
            if (i == 16 && (!v[16] || v[16] == ' ' || v[16] == '\t' || v[16] == '\r')) rc = 0;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    return rc;
}

/* RULE 7 OF THE WRITE GATE (storage): a whole internal data drive that the owner gave to DeviOS for storage
 * (Settings > Storage "Use this drive for storage", or `storage make` / `storage keep` in a terminal), which writes the
 * line "drive MODEL|SERIAL" to /etc/devios/storage.conf.  blk_allow_write opens such a drive, as a whole, for any caller
 * but the installer and ntfs.ko (those have their own rules), only when
 *   - it is a SATA (AHCI) or NVMe drive, not removable, not read only, with a serial number, and its model and serial
 *     number stand on such a line (a drive put into the same place later is another one);
 *   - it is not the drive DeviOS started from (BLK_BOOT, shared or not) and the running root is not on it;
 *   - none of its partitions is an EFI system partition or Windows' recovery partition (GPT types; MBR 0xEF, 0x27),
 *     and no MBR partition on it is marked active: a drive that starts a computer, Windows' above all, never opens;
 *     nor one that DeviOS is installed on (a boot area, or the installer's partition 1 at 32 MiB), started from or not.
 * Windows' C: itself is found in ring 3 (user/sys/storage.c looks for its folders), and the add-on's NTFS switch
 * (rule 6) still decides about every NTFS volume's files.  The serial number never goes to the log. */
static const uint8_t area_type[16] = AREA_TYPE_GUID;
static const uint8_t winre_type[16] = { 0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D, 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC };

/* why the whole drive w can never be a storage drive; 0 when it can */
static const char *storage_never(blk_dev *w)
{
    if (w->parent) return "a partition, not a drive";
    if (w->bus != BLK_BUS_AHCI && w->bus != BLK_BUS_NVME) return "not an internal drive";
    if (w->flags & BLK_REMOVABLE) return "a removable drive";
    if ((w->flags & BLK_READONLY) || !w->ops || !w->ops->write) return "it cannot be written";
    if ((w->flags & BLK_BOOT) || foreign(w)) return "DeviOS starts from it";
    if (!w->serial[0]) return "it reports no serial number";
    const char *why = 0;
    struct vfs_mountinfo *m = kmalloc(sizeof *m * 16);
    int n = m ? vfs_mounts(m, 16) : 0;
    for (int i = 0; i < n && i < 16 && !why; i++) {
        blk_dev *r = strcmp(m[i].target, "/") ? 0 : blk_find(m[i].source);
        if (r && whole(r) == w) why = "the running system is on it";
    }
    kmfree(m);
    for (int i = 0; i < ndev && !why; i++) {
        blk_dev *p = devs[i];
        if (p->parent != w) continue;
        if (!memcmp(p->gpt_type, esp_type, 16) || p->mbr_type == 0xEF) why = "it has an EFI system partition (a computer starts from it)";
        else if (!memcmp(p->gpt_type, winre_type, 16) || p->mbr_type == 0x27) why = "it has Windows' recovery partition";
        else if (!memcmp(p->gpt_type, area_type, 16) || p->mbr_type == AREA_TYPE_MBR || (p->part_no == 1 && p->mbr_type == 0x83 && p->start_lba == 65536))
            why = "DeviOS is installed on it";      /* its boot area (bootarea.h), or an installer's drive of before (partition 1 at 32 MiB) */
    }
    uint8_t *s = why ? 0 : kmalloc(512);
    if (s && !blk_read(w, 0, 1, s) && get_le16(s + 510) == 0xAA55)
        for (int i = 0; i < 4 && !why; i++)
            if (s[446 + 16 * i] == 0x80 && s[446 + 16 * i + 4] != 0xEE) why = "a partition on it is marked to start a computer";
    kmfree(s);
    return why;
}

/* its "drive MODEL|SERIAL" line stands in /etc/devios/storage.conf */
static int storage_listed(const blk_dev *w)
{
    char *b = 0, want[72];
    size_t n = 0;
    if (!w->serial[0] || vfs_read_all("/etc/devios/storage.conf", (void **)&b, &n, 65536) < 0 || !b) return 0;
    ksnprintf(want, sizeof want, "%s|%s", w->model, w->serial);
    int yes = 0;
    for (char *l = b; l && *l && !yes;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        while (*l == ' ' || *l == '\t') l++;
        if (!strncmp(l, "drive", 5) && (l[5] == ' ' || l[5] == '\t')) {
            char *v = l + 6;
            while (*v == ' ' || *v == '\t') v++;
            size_t k = strlen(v);
            while (k && (v[k - 1] == ' ' || v[k - 1] == '\t' || v[k - 1] == '\r')) v[--k] = 0;
            yes = k && !strcmp(v, want);
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    return yes;
}

static int refusals;
DV_INUSE_OK(blk_write, "on a drive shared with others only our own partitions; elsewhere nothing changes");
int blk_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    if (!d || !d->ops) return -ENODEV;
    blk_dev *w = whole(d);
    if (!((w->flags & BLK_WRITABLE) || ntfs_rw_open(d)) || !d->ops->write || (w->flags & BLK_READONLY) || foreign(d)) {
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
    if (!((w->flags & BLK_WRITABLE) || ntfs_rw_open(d)) || !w->ops->flush) return 0;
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

/* the fw_cfg command line (never the file /etc/devios/cmdline)
 * holds "selfbuild=1": the release tool's self-build boot (QEMU only) */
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
    if (who && !strcmp(who, "ntfs-off")) { ntfs_rw_forget(d); return 0; }      /* 6: ntfs.ko unmounted it */
    if ((w->flags & BLK_WRITABLE) && !foreign(d)) return 0;
    if ((w->flags & BLK_READONLY) || !w->ops->write || foreign(d)) why = 0;
    else if (w->flags & BLK_BOOT) {
        /* 2: our own root, booted from this very disk */
        if (boot_from_disk && who && !strcmp(who, "root")) why = "root";
    } else if (who && !strcmp(who, "install")) {
        /* 1: the auto-install flag and the installer's one target */
        blk_dev *t;
        if ((vfs_stat("/etc/devios/autoinstall", &st) == 0 || vfs_stat(OLD_ETC_DIR "/autoinstall", &st) == 0) &&
            blk_install_target(&t) == 0 && t == w)
            why = "install";
    } else if (who && !strcmp(who, "ntfs")) {
        /* 6: one NTFS partition the owner allowed (above), not its disk */
        if (ntfs_rw_ok(d) == 0) {
            int slot = -1;
            for (int i = 0; i < NTFS_RW_MAX && slot < 0; i++) if (!ntfs_rw[i] || ntfs_rw[i] == d) slot = i;
            if (slot >= 0) {
                ntfs_rw[slot] = d;
                klog(KLOG_NOTICE, "blk: writes enabled on %s by ntfs (this partition only)", d->name);
                return 0;
            }
        }
    } else if (w->flags & BLK_REMOVABLE) why = who ? who : "removable";      /* 3 */
    else if (scratch_named(w->name) && !strncmp(w->model, "QEMU", 4)) why = "scratch";   /* 4 */
    else if (who && !strcmp(who, "selfbuild") && selfbuild_fwcfg() && !strncmp(w->model, "QEMU", 4) &&
             !w->parent)
        why = "selfbuild";      /* 5: the self-build's OUT disk, QEMU's fw_cfg only */
    else if (!storage_never(w) && storage_listed(w)) why = "storage";      /* 7: a data drive given to DeviOS (above) */
    if (!why) {
        klog(KLOG_WARN, "blk: write refused on %s (%s)", d->name, who ? who : "?");
        return -EPERM;
    }
    w->flags |= BLK_WRITABLE;
    for (int i = 0; i < ndev; i++) if (devs[i]->parent == w) devs[i]->flags |= BLK_WRITABLE;
    klog(KLOG_NOTICE, "blk: writes enabled on %s by %s", w->name, why);
    return 0;
}

void blk_init(void)
{
    boot_info();
    ptext_add(&disks_file, 0);
    mod_on_gone(blk_mod_gone);
    mod_boot_load("ata");       /* the disks' drivers are in the core's image (bootmods.h) */
    mod_boot_load("ahci");
    klog(KLOG_INFO, "blk: %d devices%s", ndev, boot_from_disk ? " (booted from disk)" : "");
}

/* sweep3: whole sectors for a place that is not on 4 bytes go through a buffer of ours.  After a first piece of an odd
 * length (a read from an odd place in a file: ntfs reads its runs straight into the caller's buffer) the rest went to an
 * odd address, which the AHCI driver can only serve through its bounce buffer, and that path never sleeps: the reading
 * task spun on CPU 0 with the kernel's lock for every 64 KiB.  the test PC, Jellyfin on the NTFS drives for 1.4 hours:
 * "the main loop waited 70 ms for a disk read in ... ntfs:n_read" every few seconds and "jellyfin ran 1438 ms without
 * yielding".  NVMe wants 4 bytes too. */
#define BP_COPY (128u << 10)
int blk_pread(blk_dev *d, uint64_t off, void *buf, size_t n)
{
    uint8_t *b = buf, *bb = 0, *ab = 0;
    int rc = 0;
    while (n && !rc) {
        uint64_t lba = off / 512;
        uint32_t skip = (uint32_t)(off % 512);
        if (!skip && n >= 512) {
            size_t whole_ = n / 512;
            if (whole_ > 4096) whole_ = 4096;
            if (((uintptr_t)b & 3) && (ab || (ab = kmalloc(BP_COPY)))) {
                if (whole_ > BP_COPY / 512) whole_ = BP_COPY / 512;
                rc = blk_read(d, lba, (uint32_t)whole_, ab);
                if (!rc) memcpy(b, ab, whole_ * 512);
            } else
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
    kmfree(ab);
    return rc;
}
