/* bootarea.h -- DeviOS beside other systems on one drive (docs/shared-drive.md).
 *
 * A drive of DeviOS's own has its boot area in front of partition 1: LBA 0-65535, counted from the drive's start
 * (bootslot.h).  On a drive it shares, the boot area is a partition of ours, 64 MiB, with the same sectors at the same
 * numbers COUNTED FROM THE PARTITION'S START, and the root (ext4) is another partition of the same drive:
 *
 *   +0            the identity, struct area_id (on a drive of its own the MBR is here)
 *   +1 .. 16      stage 2: nothing starts it, but its marks and its limit are what the rest looks at
 *   +17, +30737   the kernel slots A and B
 *   +65280        the crash report (crashrec.h)
 *   +65500        devios.efi's line of text
 *   +65535        the boot-control sector: the slots block
 *
 * HOW IT IS KNOWN, never by a fixed sector: by the partition's type (GPT: AREA_TYPE_GUID, MBR: AREA_TYPE_MBR) AND the
 * identity inside.  The identity names the drive (its MBR signature or its GPT's GUID) and the sector it was made for,
 * so a copy somewhere else is not taken for it.  Every check has to hold and exactly one partition may pass; else
 * nothing is written, and the message says which check failed.
 *
 * WHO TELLS THE KERNEL: devios.efi (boot/efi/main.c), with BI_AREA in the boot-info block and a block of its own at
 * AREA_INFO_ADDR.  struct bootinfo keeps its form.  Without BI_AREA (a drive of DeviOS's own, a network start) area_info() is 0
 * and everything is as it was before there were shared drives.
 *
 * THE RULE (blk.c, foreign()): on a shared drive the kernel writes to these two partitions and nowhere else. */
#ifndef BOOTAREA_H
#define BOOTAREA_H
#include <stdint.h>
#include <stddef.h>
#include "bootinfo.h"

#define AREA_SECTORS    131072u                 /* 64 MiB */
#define AREA_TYPE_MBR   0xDAu                   /* "Non-FS data" */
/* 44564F53-4152-4541-B007-0DE710500001, as it lies in a table */
#define AREA_TYPE_GUID  { 0x53, 0x4F, 0x56, 0x44, 0x52, 0x41, 0x41, 0x45, 0xB0, 0x07, 0x0D, 0xE7, 0x10, 0x50, 0x00, 0x01 }

/* what devios.efi leaves at AREA_INFO_ADDR (behind the boot-info block, below the network hand-off's page) */
#define AREA_INFO_ADDR  0x0580
#define AREA_INFO_MAGIC 0x52415644u             /* "DVAR" */
struct area_info {
    uint32_t magic, bytes;                      /* AREA_INFO_MAGIC, sizeof (struct area_info): a newer devios.efi may say more than this kernel reads */
    uint64_t area_lba, root_lba;                /* where the two partitions begin, on the drive */
    uint8_t  uuid[16];                          /* area_id.uuid */
    uint32_t bus, zero;                         /* AREA_BUS_*: what the firmware calls the drive's connection */
};
#define AREA_BUS_NVME 1u                        /* nvme.ko finds the drive (kernel/addons/disk/nvme_own.c); 0: ahci.ko's and the others' */

/* sector 0 of the boot partition.  Its last bytes are where an MBR has its signature and its mark: the kernel finds
 * the drive it came from by them, as on a drive of its own (blk_register). */
#define AREA_ID_MAGIC   "DVAREA01"
#define AREA_ST_WORK    1u                      /* an install that has not finished: nothing starts from it */
#define AREA_ST_READY   2u
#define AREA_DRIVE_MBR  1u                      /* drive[0..3] is the MBR signature, the rest 0 */
#define AREA_DRIVE_GPT  2u                      /* drive[] is the disk GUID of the GPT's header */
struct area_id {
    char     magic[8];                          /* +0 */
    uint32_t state, kind;                       /* +8 AREA_ST_*, +12 AREA_DRIVE_* */
    uint8_t  uuid[16];                          /* +16 this boot area's own, random */
    uint8_t  root_uuid[16];                     /* +32 the root's ext4 UUID */
    uint8_t  drive[16];                         /* +48 the drive it was made for */
    uint64_t area_lba, area_sectors;            /* +64 where it was made */
    uint8_t  zero[352];                         /* +80 */
    uint32_t check;                             /* +432 the sector's 128 words add up to 0 */
    uint32_t zero2;                             /* +436 */
    uint32_t sig;                               /* +440 stands for the disk signature: bootinfo's disk_sig, the slots block's, "disk=" in the menu */
    uint8_t  zero3[66];                         /* +444 */
    uint8_t  mark[2];                           /* +510 0x55 0xAA */
} __attribute__((packed));
_Static_assert(sizeof(struct area_id) == 512 && offsetof(struct area_id, sig) == 440, "the identity is one sector");

/* what is wrong with the identity in s, or 0: it was made for this very place on this very drive and is finished */
static inline const char *area_id_bad(const void *s, uint32_t kind, const uint8_t *drive, uint64_t lba, uint64_t sectors)
{
    const struct area_id *a = (const struct area_id *)s;
    const uint8_t *b = (const uint8_t *)s;
    uint32_t sum = 0;
    int same = 1;
    for (int i = 0; i < 8; i++) if (a->magic[i] != AREA_ID_MAGIC[i]) return "it has no identity of DeviOS's";
    for (int i = 0; i < 512; i += 4) sum += (uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24;
    if (sum || a->mark[0] != 0x55 || a->mark[1] != 0xAA || !a->sig) return "its identity is damaged";
    for (int i = 0; i < 16; i++) if (a->drive[i] != drive[i]) same = 0;
    if (a->kind != kind || !same) return "it was made for another drive";
    if (a->area_lba != lba) return "it was made for another place on the drive";
    if (a->area_sectors != AREA_SECTORS || sectors < AREA_SECTORS) return "it has the wrong size";
    if (a->state != AREA_ST_READY) return "its install did not finish";
    return 0;
}

/* where devios.efi found the two partitions, or 0: this start did not come from a shared drive */
static inline const struct area_info *area_info(void)
{
    const volatile struct bootinfo *b = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    const volatile struct area_info *a = (const volatile struct area_info *)(uintptr_t)AREA_INFO_ADDR;
    if (b->magic != BOOTINFO_MAGIC || (b->flags & (BI_AREA | BI_DISKBOOT)) != (BI_AREA | BI_DISKBOOT)) return 0;
    return a->magic == AREA_INFO_MAGIC && a->bytes >= sizeof *a && a->area_lba && a->root_lba ? (const struct area_info *)(uintptr_t)AREA_INFO_ADDR : 0;
}
#endif
