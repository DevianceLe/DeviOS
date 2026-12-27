/* part.c -- partition tables: MBR (primary and the extended chain) and GPT,
 * read-only.  Called by blk_register / blk_rescan for every whole disk; it
 * registers each partition through blk_add_partition and logs one line:
 *   "blk: sda partitions: sda1 83 2048 78141440"
 * A disk whose sector 0 is not a partition table (a "superfloppy" USB stick
 * formatted whole) simply has no partitions.
 */
#include "blk.h"
#include "klib.h"
#include "debug.h"
#include "disk_int.h"

struct plog { char buf[256]; size_t n; };

static void note(struct plog *l, blk_dev *d, int no, unsigned type, uint64_t start, uint64_t cnt)
{
    if (l->n < sizeof l->buf - 64)
        l->n += (size_t)ksnprintf(l->buf + l->n, sizeof l->buf - l->n, " %s%s%d %02x %llu %llu", d->name, blk_part_sep(d), no,
                                  type, (unsigned long long)start, (unsigned long long)cnt);
}

static int add(blk_dev *d, struct plog *l, int no, unsigned type, uint64_t start, uint64_t cnt, const uint8_t *guid)
{
    if (!cnt || start >= d->sectors) return 0;
    if (cnt > d->sectors - start) cnt = d->sectors - start;
    note(l, d, no, type, start, cnt);
    return blk_add_partition(d, no, start, cnt, (uint8_t)type, guid);
}

static int gpt_scan(blk_dev *d, uint8_t *s, struct plog *l)
{
    /* a drive with 4096-byte sectors has its table in those: the header is at byte 4096, and every number in it counts
     * eight of our sectors (nvme.c) */
    uint32_t u = 1;
    if (blk_read(d, 1, 1, s)) return -EINVAL;
    if (memcmp(s, "EFI PART", 8) && (blk_read(d, u = 8, 1, s) || memcmp(s, "EFI PART", 8))) return -EINVAL;
    uint64_t elba = get_le64(s + 72);
    if (elba > d->sectors / u) return -EINVAL;
    elba *= u;
    uint32_t n = get_le32(s + 80), esz = get_le32(s + 84);
    if (esz < 128 || esz > 512 || (esz & 7) || n > 256) return -EINVAL;
    int no = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t byte = (uint64_t)i * esz;
        if (byte % 512 == 0 && blk_read(d, elba + byte / 512, 1, s)) return -EIO;
        const uint8_t *e = s + byte % 512;
        static const uint8_t zero[16];
        no++;
        if (!memcmp(e, zero, 16)) continue;
        uint64_t first = get_le64(e + 32), last = get_le64(e + 40);
        if (last > d->sectors) last = d->sectors;             /* add cuts it to the disk */
        if (last >= first) add(d, l, no, 0, first * u, (last - first + 1) * u, e);
    }
    return 0;
}

/* a FAT boot sector (jump + BPB) has 0x55AA too: not a partition table */
static int looks_like_fat(const uint8_t *s)
{
    return (s[0] == 0xEB || s[0] == 0xE9) && get_le16(s + 11) == 512 &&
           (!memcmp(s + 54, "FAT", 3) || !memcmp(s + 82, "FAT", 3));
}

int part_scan(blk_dev *d)
{
    uint8_t *s = kmalloc(512);
    struct plog l;
    l.n = 0;
    l.buf[0] = 0;
    if (!s) return -ENOMEM;
    const char *none = 0;
    int rc = blk_read(d, 0, 1, s);
    if (rc) none = "sector 0 unreadable";
    else if (!memcmp(s, "XFSB", 4)) none = "whole-disk XFS";
    else if (get_le16(s + 510) != 0xAA55) none = "no boot signature in sector 0";
    if (none) goto out;
    const uint8_t *pt = s + 446;
    int bad = 0, any = 0;
    for (int i = 0; i < 4; i++) {
        if (pt[i * 16] != 0 && pt[i * 16] != 0x80) bad = 1;
        if (pt[i * 16 + 4]) any = 1;
    }
    if (looks_like_fat(s)) none = "whole-disk FAT";
    else if (bad || !any) none = "no partition table";
    if (none) goto out;
    for (int i = 0; i < 4; i++)
        if (pt[i * 16 + 4] == 0xEE) {
            gpt_scan(d, s, &l);
            goto out;
        }
    uint8_t mbr[64];
    memcpy(mbr, pt, 64);
    uint64_t ext_base = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = mbr + i * 16;
        unsigned type = e[4];
        uint64_t start = get_le32(e + 8), cnt = get_le32(e + 12);
        if (!type) continue;
        if (type == 0x05 || type == 0x0F || type == 0x85) { if (!ext_base) ext_base = start; continue; }
        add(d, &l, i + 1, type, start, cnt, 0);
    }
    /* logical partitions: the EBR chain inside the extended partition */
    uint64_t ebr = ext_base;
    for (int no = 5; ebr && no < 64; no++) {
        if (blk_read(d, ebr, 1, s) || get_le16(s + 510) != 0xAA55) break;
        const uint8_t *e = s + 446;
        if (e[4]) add(d, &l, no, e[4], ebr + get_le32(e + 8), get_le32(e + 12), 0);
        uint64_t next = get_le32(e + 16 + 8);
        ebr = e[16 + 4] ? ext_base + next : 0;
    }
out:
    if (l.n) klog(KLOG_INFO, "blk: %s partitions:%s", d->name, l.buf);
    else if (!d->parent && d->bus != BLK_BUS_RAM) {
        /* say what is there instead (the first bytes, for the record) */
        uint32_t nz = 0;
        for (int i = 0; !rc && i < 512; i++) nz += s[i] != 0;
        klog(KLOG_INFO, "blk: %s partitions: none (%s; sector 0: %u non-zero bytes, starts %02x %02x %02x %02x, "
             "signature %04x)", d->name, none ? none : "empty table", nz, s[0], s[1], s[2], s[3],
             rc ? 0 : get_le16(s + 510));
    }
    kmfree(s);
    return 0;
}
