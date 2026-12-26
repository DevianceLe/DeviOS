/* bootdev.h -- the device that holds the boot area, for the add-ons that read and write it (update.ko, panic.ko): the
 * whole drive (LBA 0-65535, bootslot.h), or on a drive shared with others our boot partition (bootarea.h), whose
 * sectors have the same numbers from its own start.  A write past a partition's end cannot leave it (blk_write). */
#ifndef BOOTDEV_H
#define BOOTDEV_H
#include "blk.h"
#include "klib.h"
#include "bootarea.h"

/* the shared drive's boot partition, looked at anew at every call: one partition only, on the drive this start came
 * from, of our type, with a whole identity made for this place, and the root beside it.  0 and why otherwise. */
static inline blk_dev *boot_part(char *why, size_t cap)
{
    static const uint8_t type[16] = AREA_TYPE_GUID;
    const struct area_info *a = area_info();
    const char *bad = 0;
    blk_dev *p = 0;
    int n = 0, root = 0;
    uint8_t drive[16];
    memset(drive, 0, sizeof drive);
    for (int i = 0; a && i < blk_count(); i++) {
        blk_dev *b = blk_get(i);
        if (!b->parent || !(b->parent->flags & BLK_BOOT)) continue;
        if (b->start_lba == a->area_lba) { p = b; n++; }
        if (b->start_lba == a->root_lba) root++;
    }
    if (n != 1 || root != 1) {
        ksnprintf(why, cap, "DeviOS's own partitions are not certain on this drive (%d boot, %d root): nothing is written", n, root);
        return 0;
    }
    uint8_t *s = kmalloc(512);
    if (!s) { ksnprintf(why, cap, "out of memory"); return 0; }
    int gpt = p->mbr_type == 0;                         /* blk.h: 0 on a GPT */
    if (gpt ? memcmp(p->gpt_type, type, 16) : p->mbr_type != AREA_TYPE_MBR) bad = "its type is not DeviOS's";
    else if (blk_read(p->parent, gpt ? 1 : 0, 1, s)) bad = "the partition table cannot be read";
    else {
        if (gpt) memcpy(drive, s + 56, 16);
        else memcpy(drive, s + 440, 4);
        if (blk_read(p, 0, 1, s)) bad = "it cannot be read";
        else if (!(bad = area_id_bad(s, gpt ? AREA_DRIVE_GPT : AREA_DRIVE_MBR, drive, p->start_lba, p->sectors)) &&
                 memcmp(((const struct area_id *)s)->uuid, a->uuid, 16)) bad = "it is not the one this start came from";
    }
    kmfree(s);
    if (!bad) return p;
    ksnprintf(why, cap, "the boot partition /dev/%s is not certain (%s): nothing is written", p->name, bad);
    return 0;
}
#endif
