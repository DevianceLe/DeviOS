/* blk.h -- contract: block devices, /dev/sdX naming, partitions and
 * the write gate.
 *
 * Provider: kernel/blk.c, kernel/addons/disk/ahci.c, kernel/addons/disk/ata.c, MBR/GPT
 *           parsing.
 *
 * NAMES (Linux-like, assigned at blk_register in discovery order):
 *   sda, sdb ...   AHCI disks (by controller, then port), then USB disks
 *   hda, hdb ...   legacy IDE/ATA disks driven by ata.c (QEMU's boot disk)
 *   ram0           the RAM disk stage 2 copied from the netboot image
 *   nvme0n1 ...    NVMe drives (nvme.ko): controller 0, namespace 1; its
 *                  partitions are nvme0n1p1 ...
 *   <disk>N        partitions (sda1 ...), from an MBR or a GPT
 * So on the test laptop the internal SATA disk is /dev/sda and its root
 * partition /dev/sda1.  In QEMU the boot disk is /dev/hda and an extra
 * AHCI scratch disk is /dev/sda.
 * the owner: "without that file,
 * the OS never writes the test laptop's drive").  Every disk starts READ-ONLY in
 * this layer: blk_write returns -EROFS until blk_allow_write(disk, who) has
 * opened the gate for that disk (or its parent).  blk_allow_write itself
 * refuses (-EPERM) unless one of these holds:
 *   1. the auto-install flag file /etc/devios/autoinstall exists, and the
 *      disk is the installer's target (who = "install");
 *   2. the OS booted from this disk (bootinfo BI_DISKBOOT and the MBR disk
 *      signature match): its own root, mounted read-write by vfs_init
 *      (who = "root");
 *   3. the disk is removable (USB flash drives: mount -o rw, mkfs.xfs);
 *   4. QEMU test scratch disks only: the fw_cfg command line names the disk
 *      ("blk.scratch=sda,sdb") AND its model string starts with "QEMU"
 *      (the test laptop has no fw_cfg, so this can never match its drive).
 *   5. the self-build's output disk: who = "selfbuild", the fw_cfg
 *      command line holds "selfbuild=1" AND the model starts with "QEMU"
 *      (the release tool's self-build boot; never on the test laptop, as for 4).
 *      Since stage 9 the self-build is a ring-3 program: the first write to
 *      a disk's /dev node under selfbuild=1 asks for this rule (blk.c).
 *   6. (ntfs) ONE NTFS partition, never its disk: who = "ntfs", the owner
 *      allowed that volume's serial in Settings (/etc/devios/ntfs-write),
 *      not an EFI system partition, not on a drive DeviOS starts from; open
 *      only until ntfs.ko unmounts it ("ntfs-off").  blk.c says the rest.
 *   7. (storage) a whole internal data drive the owner gave to DeviOS: its
 *      "drive MODEL|SERIAL" line in /etc/devios/storage.conf (Settings >
 *      Storage, `storage make|keep`); never the drive DeviOS starts from,
 *      the running root's, or one with an EFI system partition, Windows'
 *      recovery partition, an active MBR partition or a DeviOS install.
 *      blk.c says the rest.
 * An NVMe drive may be somebody else's (another system's): it is
 * never the disk we booted from (rule 2) and never the installer's target
 * (rule 1), whatever is written on it; only rule 4 (QEMU) opens it, rule 6
 * one NTFS partition on it that the owner allowed, and rule 7 when the owner
 * gave that very drive to DeviOS for storage.
 * The netboot RAM disk and the QEMU/website boot disk (hda) are never
 * written.  There is no manual installer and no other way in: a terminal
 * command that wants to write a fixed disk gets -EPERM.  Every enable logs
 * "blk: writes enabled on <name> by <who>"; every refusal logs
 * "blk: write refused on <name> (<who>)".
 *
 * Reads and writes may block (task context or boot); a driver polls its
 * hardware with timeouts (clock.h), never forever.  Buffers may be any
 * kernel memory; a driver that needs DMA below 4 GiB bounces through
 * dma_alloc memory.
 *
 * LOG MARKERS: "blk: <name> <bytes> bytes <bus> \"<model>\"",
 * "blk: <name> partitions: <name>N <type> <start> <sectors> ...". */
#ifndef BLK_H
#define BLK_H
#include <stdint.h>
#include <stddef.h>

#define BLK_BUS_AHCI  1
#define BLK_BUS_USB   2
#define BLK_BUS_ATA   3
#define BLK_BUS_RAM   4
#define BLK_BUS_NVME  5         /* nvme.ko: names its disks itself (nvme0n1), partitions nvme0n1p1 */

#define BLK_REMOVABLE 0x01
#define BLK_READONLY  0x02      /* the medium itself is read-only (RAM disk, write-protected stick) */
#define BLK_PARTITION 0x04
#define BLK_BOOT      0x08      /* the device the OS booted from (or a partition of it) */
#define BLK_WRITABLE  0x10      /* the write gate is open (set by blk_allow_write only) */

typedef struct blk_dev blk_dev;
struct blk_ops {
    /* count sectors of sector_size bytes; 0 or -EIO/-ETIMEDOUT */
    int (*read)(blk_dev *d, uint64_t lba, uint32_t count, void *buf);
    int (*write)(blk_dev *d, uint64_t lba, uint32_t count, const void *buf);
    int (*flush)(blk_dev *d);             /* may be 0 */
    /* may be 0: the crash report's write in a panic (crashrec.c): interrupts off, the
     * other CPUs halted: polled, no locks, no sleep, the drive's cache flushed after it */
    int (*panic_write)(blk_dev *d, uint64_t lba, uint32_t count, const void *buf);
};
struct blk_dev {
    char     name[16];                    /* set by blk_register: "sda" */
    int      bus;                         /* BLK_BUS_* */
    uint32_t flags;                       /* BLK_* */
    uint32_t sector_size;                 /* 512 (4096-byte logical sectors are refused this round) */
    uint64_t sectors;
    char     model[41];
    char     serial[21];
    /* partitions only */
    blk_dev *parent;
    int      part_no;                     /* 1.. */
    uint64_t start_lba;                   /* in the parent */
    uint8_t  mbr_type;                    /* 0x83 Linux, 0x0C FAT32 ...; 0 on GPT */
    uint8_t  gpt_type[16];                /* zero on MBR */
    /* driver */
    const struct blk_ops *ops;
    void    *drv;
};

/* Called from kern_main after net_init: starts AHCI (and registers ata.c's
 * IDE disks and the stage-2 RAM disk). */
void blk_init(void);

/* Drivers: register a whole disk (fills name, scans its partitions and
 * registers them too, creates /dev nodes when the VFS is up).  0 or -errno. */
int      blk_register(blk_dev *d);
void     blk_unregister(blk_dev *d);      /* USB unplug: partitions go too; open files get -EIO */
int      blk_count(void);
blk_dev *blk_get(int i);
blk_dev *blk_find(const char *name);      /* "sda1" or "/dev/sda1" */

/* Bounds-checked I/O (partitions are offset into their parent). */
int blk_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf);
int blk_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf);   /* -EROFS unless write-enabled */
int blk_flush(blk_dev *d);
/* Re-read the partition table of a whole disk (after the auto-installer wrote
 * one): old partition devices go, new ones appear.  0 or -EBUSY (mounted). */
int blk_rescan(blk_dev *disk);
/* The write gate (see above).  0, or -EPERM when none of the four cases
 * holds or the medium is read-only. */
int blk_allow_write(blk_dev *d, const char *who);

/* disk trouble since this start -- a port reset, a command
 * that failed or timed out -- counted by the drivers (ahci.c) and by the I/O
 * calls above.  The updater (pkg.c) re-reads and checks everything it wrote
 * when the count moved during an apply, before it offers a restart. */
uint32_t blk_trouble(void);
void     blk_note_trouble(blk_dev *d, const char *what);
/* The updater check's fault injection (QEMU only: the fw_cfg command line
 * holds "blk.faults=1" AND the disk's model starts with "QEMU", as for
 * scratch disks; the `blkfault` command arms it).  ahci.c asks before each
 * write command: 0 write it, 1 fail it once (the driver resets the port and
 * writes it again), 2 drop it (acknowledged, never written: a drive that
 * lost its write cache in a reset). */
int      blk_fault_take(blk_dev *d, uint64_t lba, uint32_t count);

#endif /* BLK_H */
