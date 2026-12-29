/* nvme_esp.c -- part of nvme.c: a new devios.efi onto the EFI partition that this start's devios.efi came from.  The command: nvmeinfo
 * efi [install | back].
 *
 * devios.efi lies on an EFI partition that DeviOS does not own:  For everything else in DeviOS that drive is read only
 * (nvme_img.c), or that partition is (blk.c's foreign() on a drive of our own).  This file is the one exception, and it is narrow:
 *
 * WHICH PARTITION.  Only on the NVMe drive this start came from: the drive DeviOS's image file lies on (BI_IMAGE, a start from the file),
 * or DeviOS's own drive (BI_AREA on NVMe, the one nvme_own.c gave BLK_BOOT).  On it only partitions of the EFI system type that are not
 * mounted, and of those EXACTLY ONE may pass: \EFI\DeviOS\devios.efi is there; on image-root its \EFI\DeviOS\devios.map is byte for
 * byte the map that devios.efi handed over;  None or two: no
 * byte is written.
 *
 * WHAT.  Only the file /boot/devios.efi, a UEFI program (PE32+, x86-64), when the installed release's signed manifest lists it with
 * that SHA-256 (upd_module_trusted, as for an add-on).  On the partition every write goes through esp_put, which knows four kinds and
 * refuses any other sector:
 *   - data sectors of clusters this run took (free in the FAT, and no entry of the partition's whole tree points into them);
 *   - sectors of the FATs whose only changed entries are those clusters or the chain of a devios.efi.new / devios.efi.old that goes
 *     (fat_write compares every entry with the drive's);
 *   - sectors of the folder \EFI\DeviOS\ itself (its own clusters): devios.efi's short entry, and the entries of devios.efi.new/.old;
 *   - FAT32's information sector (the count of free clusters).
 * Nothing outside \EFI\DeviOS\, no other file in it (devios.map, devios.img, start.log are only read), no boot entry, no EFI variable.
 *
 * IN AN ORDER IN WHICH A CUT DOES NO HARM: devios.efi is a whole program at every moment.
 *   1. A devios.efi.new (a run that was cut off) or devios.efi.old (the one before last) goes: its entries, then its clusters.
 *   2. The new program into free clusters, read back; the FAT chain, in both copies; its entry devios.efi.new beside devios.efi's own
 *      short entry, in THE SAME SECTOR of the folder; read back through the folder and its SHA-256 compared.
 *   3. THE SWAP: that one sector, written once, gives devios.efi the new program's clusters and size, and the other entry the old one's
 *      under the name devios.efi.old.  An NVMe drive writes a logical block whole or not at all, so a cut leaves the old devios.efi or
 *      the new one, never neither.
 *   4. Both read back through the folder and compared; then the count of free clusters.
 * A cut in 1 or 2 leaves clusters that nobody uses (fsck calls them lost) or a devios.efi.new, which the next run takes away.
 * "nvmeinfo efi back" is the same one-sector swap the other way round: devios.efi.old is devios.efi again, and the other way.
 *
 * REFUSED: anything but FAT16 or FAT32 with 512-byte sectors, FAT copies that differ, FAT's own "not closed" or "hard error" marks, a
 * chain that leaves the partition, runs into a free cluster, loops or is shared by two entries, no room in devios.efi's sector, a
 * partition that is mounted, a drive with 4096-byte sectors.  The log has one line for each install or way back, and why when there was
 * none. */
#include "klogmirror.h"
#include "update.h"

void sha256(const void *data, size_t n, uint8_t out[32]);              /* tls.h's, kexports_add.c */
void upd_trust_reset_core(void);                                         /* modtrust.c: the installed manifest is read again */

#define ESP_PROG_MAX (4u << 20)            /* devios.efi at most */
#define ESP_FAT_MAX  (8u << 20)            /* the FAT that is read into memory, at most */
#define ESP_TREE_MAX 65536u                /* entries of the whole tree looked at, at most */
#define ESP_DEPTH    32                    /* folders in folders */
#define ESP_DCLUS    64                    /* clusters of \EFI\DeviOS\ */
#define ESP_PROG     "/boot/devios.efi"
static const uint8_t esp_guid[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const char ESP_NEW[] = "devios.efi.new", ESP_OLD[] = "devios.efi.old";

enum { EK_DATA = 1, EK_FAT, EK_DIR, EK_FSI };

struct esp_file {                          /* a file of the folder */
    int found;
    uint32_t first, size;
    uint32_t pos, nlfn;                    /* the slot of its short entry, counted in the folder; its long name's slots before it */
    uint8_t raw[32];
};

struct esp {
    struct nvns *ns;
    blk_dev *part;
    uint64_t base, sectors;
    uint32_t spc, bpc, res, nfats, fat_n, root_lba, root_secs, data_lba, nclus, root_clus, fsi, eoc, tree;
    int fat32, dirty;
    uint8_t *fat, *was, *was2;             /* the FAT in memory: as it is to be; copy 1 and copy 2 as the drive has them */
    uint8_t *used, *chg, *odd;             /* a bit a cluster: an entry's chain takes it; this run changes its FAT entry; the copies differ */
    uint32_t split;                        /* entries in which the copies differ (a write that was cut off: free in one, no file's) */
    uint32_t *mine, nmine, cap_mine;       /* clusters this run took */
    uint32_t dir, dclus[ESP_DCLUS], ndclus;    /* \EFI\DeviOS\ and its clusters */
    uint32_t took, freed, nfree;
    int named;                             /* devios.efi.new's entry was written */
    uint8_t sec[512];
    char why[160];
};

static int esp_no(struct esp *e, const char *why)
{
    if (!e->why[0]) strlcpy(e->why, why, sizeof e->why);
    return -1;
}

static void esp_free(struct esp *e)
{
    kmfree(e->fat); kmfree(e->was); kmfree(e->was2); kmfree(e->used); kmfree(e->chg); kmfree(e->odd); kmfree(e->mine);
    memset(e, 0, sizeof *e);
}

static int esp_get(struct esp *e, uint64_t rel, uint32_t n, void *buf)
{
    if (rel >= e->sectors || n > e->sectors - rel) return esp_no(e, "a read past the partition's end");
    return rw_ns(e->ns, e->base + rel, n, buf, 0) ? esp_no(e, "the EFI partition cannot be read") : 0;
}

static int bit(const uint8_t *m, uint32_t c) { return m[c >> 3] >> (c & 7) & 1; }
static void bit_set(uint8_t *m, uint32_t c) { m[c >> 3] |= (uint8_t)(1u << (c & 7)); }
static uint64_t clus_lba(const struct esp *e, uint32_t c) { return e->data_lba + (uint64_t)(c - 2) * e->spc; }
static int clus_ok(const struct esp *e, uint32_t c) { return c >= 2 && c < e->nclus + 2; }

static int mine(const struct esp *e, uint32_t c)
{
    for (uint32_t i = 0; i < e->nmine; i++) if (e->mine[i] == c) return 1;
    return 0;
}
static int in_dir(const struct esp *e, uint64_t rel)
{
    for (uint32_t i = 0; i < e->ndclus; i++) if (rel >= clus_lba(e, e->dclus[i]) && rel < clus_lba(e, e->dclus[i]) + e->spc) return 1;
    return 0;
}

/* THE ONE WAY ONTO THE PARTITION: n sectors at rel, of a kind that has to fit; then read back */
static uint32_t esp_wrote;                 /* writes of this start (the tests count them too) */
static int esp_put(struct esp *e, int kind, uint64_t rel, uint32_t n, const void *buf)
{
    int ok = n >= 1 && rel < e->sectors && n <= e->sectors - rel;
    if (ok && kind == EK_DATA) {
        uint32_t c = rel >= e->data_lba ? (uint32_t)((rel - e->data_lba) / e->spc) + 2 : 0;
        ok = clus_ok(e, c) && mine(e, c) && rel + n <= clus_lba(e, c) + e->spc;
    } else if (ok && kind == EK_FAT) ok = n == 1 && rel >= e->res && rel < e->res + (uint64_t)e->nfats * e->fat_n;
    else if (ok && kind == EK_DIR) ok = n == 1 && in_dir(e, rel);
    else if (ok && kind == EK_FSI) ok = n == 1 && e->fat32 && e->fsi && rel == e->fsi && e->fsi < e->res;
    else ok = 0;
    if (!ok) {
        klog(KLOG_ERR, "nvme: a write to sector %llu of %s refused: not one this file may write (kind %d)", (unsigned long long)rel, e->part->name, kind);
        return esp_no(e, "a write that is not allowed was refused (a fault in nvme_esp.c)");
    }
    uint8_t *v = kmalloc((size_t)n * 512);
    if (!v) return esp_no(e, "out of memory");
    esp_wrote++;
    int rc = rw_ns(e->ns, e->base + rel, n, (uint8_t *)(uintptr_t)buf, 1);
    if (!rc) rc = rw_ns(e->ns, e->base + rel, n, v, 0);
    if (!rc && memcmp(v, buf, (size_t)n * 512)) rc = -EIO;
    kmfree(v);
    return rc ? esp_no(e, "a write to the EFI partition did not take") : 0;
}
static int esp_sync(struct esp *e) { return ns_flush(e->ns) ? esp_no(e, "the drive did not empty its cache") : 0; }

/* ------------------------------------------------------------ the FAT */
static uint32_t fat_at(const struct esp *e, const uint8_t *f, uint32_t c)
{
    return e->fat32 ? get_le32(f + 4 * (size_t)c) & 0x0FFFFFFF : get_le16(f + 2 * (size_t)c);
}
static uint32_t fat_get(const struct esp *e, uint32_t c) { return fat_at(e, e->fat, c); }
static void fat_set(struct esp *e, uint32_t c, uint32_t v)
{
    bit_set(e->chg, c);
    if (e->fat32) put_le32(e->fat + 4 * (size_t)c, (get_le32(e->fat + 4 * (size_t)c) & 0xF0000000) | (v & 0x0FFFFFFF));
    else put_le16(e->fat + 2 * (size_t)c, (uint16_t)v);
}
static int fat_end(const struct esp *e, uint32_t v) { return e->fat32 ? v >= 0x0FFFFFF8 : v >= 0xFFF8; }

/* every sector of the FAT that changed in memory, into each copy.  Against copy 1 only the entries of clusters this run took or freed
 * may differ; against copy 2 also those in which the copies differed (they become copy 1's).  Each copy has to be what was read. */
static int fat_write(struct esp *e)
{
    uint32_t per = e->fat32 ? 128 : 256;
    for (uint32_t s = 0; s < e->fat_n; s++) {
        const uint8_t *now = e->fat + (size_t)s * 512;
        uint8_t *w1 = e->was + (size_t)s * 512, *w2 = e->was2 + (size_t)s * 512;
        if (!memcmp(now, w1, 512) && (e->nfats < 2 || !memcmp(now, w2, 512))) continue;
        for (uint32_t i = 0; i < per; i++) {
            uint32_t c = s * per + i, n = e->fat32 ? get_le32(now + 4 * i) : get_le16(now + 2 * i);
            uint32_t a = e->fat32 ? get_le32(w1 + 4 * i) : get_le16(w1 + 2 * i), b = e->fat32 ? get_le32(w2 + 4 * i) : get_le16(w2 + 2 * i);
            int ours = c >= 2 && clus_ok(e, c) && bit(e->chg, c);
            if ((n != a && !ours) || (e->nfats == 2 && n != b && !ours && !(c >= 2 && clus_ok(e, c) && bit(e->odd, c))) ||
                (e->fat32 && ((n ^ a) & 0xF0000000)))
                return esp_no(e, "an entry of the FAT that is not this run's would change (a fault in nvme_esp.c)");
        }
        for (uint32_t k = 0; k < e->nfats; k++) {
            uint8_t *w = k ? w2 : w1;
            if (!memcmp(now, w, 512)) continue;
            if (esp_get(e, e->res + (uint64_t)k * e->fat_n + s, 1, e->sec)) return -1;
            if (memcmp(e->sec, w, 512)) return esp_no(e, "the FAT changed on the drive while this ran");
            if (esp_put(e, EK_FAT, e->res + (uint64_t)k * e->fat_n + s, 1, now)) return -1;
            memcpy(w, now, 512);
        }
    }
    return esp_sync(e);
}

/* a chain from c: in the partition, allocated to its end, no cluster twice in the whole tree (used).  How many clusters, or -1 */
static long chain_mark(struct esp *e, uint32_t c, int mark)
{
    long n = 0;
    while (1) {
        if (!clus_ok(e, c)) return esp_no(e, "a chain leaves the partition (check it with fsck from another system)");
        if (mark && bit(e->used, c)) return esp_no(e, "two files share clusters, or a chain loops (check it with fsck from another system)");
        if (mark) bit_set(e->used, c);
        if (++n > (long)e->nclus) return esp_no(e, "a chain loops");
        uint32_t v = fat_get(e, c);
        if (!v) return esp_no(e, "a chain runs into a free cluster (check it with fsck from another system)");
        if (fat_end(e, v)) return n;
        if (v == (e->fat32 ? 0x0FFFFFF7u : 0xFFF7u)) return esp_no(e, "a chain runs into a bad cluster");
        c = v;
    }
}

/* the sector of a folder's slot p (first 0: FAT16's root), 0 past its end */
static uint64_t dir_sec(struct esp *e, uint32_t first, uint32_t p)
{
    if (!first) return p / 16 < e->root_secs ? e->root_lba + p / 16 : 0;
    uint32_t c = first, k = p / 16 / e->spc;
    for (uint32_t i = 0; i < k; i++) {
        c = fat_get(e, c);
        if (fat_end(e, c) || !clus_ok(e, c)) return 0;
    }
    return clus_lba(e, c) + p / 16 % e->spc;
}

static uint8_t lfn_sum(const uint8_t *n) { uint8_t s = 0; for (int i = 0; i < 11; i++) s = (uint8_t)((s >> 1 | s << 7) + n[i]); return s; }
static const uint8_t lfn_at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
static int esp_up(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static int esp_same(const char *a, const char *b) { while (*a && esp_up(*a) == esp_up(*b)) { a++; b++; } return !*a && !*b; }
static uint32_t ent_first(const struct esp *e, const uint8_t *r) { return get_le16(r + 26) | (e->fat32 ? (uint32_t)get_le16(r + 20) << 16 : 0); }

/* the folder's entries one by one (*pos counts slots); the name its long name or its short one; 0 at the end, -1 on an error */
static int dir_next(struct esp *e, uint32_t first, uint32_t *pos, struct esp_file *f, char *name, size_t cap)
{
    char lfn[264];
    int have = 0;
    uint8_t sum = 0;
    uint32_t start = 0;
    uint64_t at = ~0ull;
    while (1) {
        uint64_t l = dir_sec(e, first, *pos);
        if (!l || *pos >= 65536) return 0;
        if (l != at) { if (esp_get(e, l, 1, e->sec)) return -1; at = l; }
        const uint8_t *r = e->sec + *pos % 16 * 32;
        if (!r[0]) return 0;
        (*pos)++;
        if (r[0] == 0xE5) { have = 0; continue; }
        if ((r[11] & 0x3F) == 0x0F) {
            int n = r[0] & 0x1F;
            if (r[0] & 0x40) { memset(lfn, 0, sizeof lfn); have = n; sum = r[13]; start = *pos - 1; }
            else if (!have || n != have - 1 || r[13] != sum) { have = 0; continue; }
            else have = n;
            if (n < 1 || n > 20) { have = 0; continue; }
            for (int i = 0; i < 13; i++) {
                uint32_t c = get_le16(r + lfn_at[i]);
                lfn[(n - 1) * 13 + i] = c == 0xFFFF ? 0 : c < 128 ? (char)c : '?';
            }
            continue;
        }
        if (r[11] & 8) { have = 0; continue; }              /* the volume's name */
        memset(f, 0, sizeof *f);
        memcpy(f->raw, r, 32);
        f->found = 1;
        f->pos = *pos - 1;
        f->first = ent_first(e, r);
        f->size = get_le32(r + 28);
        if (have == 1 && lfn_sum(r) == sum) { strlcpy(name, lfn, cap); f->nlfn = f->pos - start; }
        else {
            size_t o = 0;
            for (int i = 0; i < 8 && r[i] != ' ' && o + 1 < cap; i++) name[o++] = (char)(i == 0 && r[0] == 0x05 ? 0xE5 : r[i]);
            if (r[8] != ' ' && o + 1 < cap) name[o++] = '.';
            for (int i = 8; i < 11 && r[i] != ' ' && o + 1 < cap; i++) name[o++] = (char)r[i];
            name[o] = 0;
        }
        return 1;
    }
}

static int dir_find(struct esp *e, uint32_t first, const char *want, struct esp_file *f)
{
    char name[264];
    uint32_t p = 0;
    int r;
    while ((r = dir_next(e, first, &p, f, name, sizeof name)) > 0) if (esp_same(name, want)) return 1;
    memset(f, 0, sizeof *f);
    return r;
}

/* the whole tree once: every chain marked (used), and checked.  The folders still to read wait in a list (at most ESP_DIRS) */
#define ESP_DIRS 4096u
static int esp_walk(struct esp *e)
{
    uint32_t *todo = kmalloc(8 * ESP_DIRS), sp = 0;
    struct esp_file f;
    char name[264];
    int rc = 0;
    if (!todo) return esp_no(e, "out of memory");
    if (e->fat32 && chain_mark(e, e->root_clus, 1) < 0) { kmfree(todo); return -1; }
    todo[0] = e->fat32 ? e->root_clus : 0; todo[1] = 0; sp = 1;
    while (sp && !rc) {
        sp--;
        uint32_t d = todo[2 * sp], dd = todo[2 * sp + 1], p = 0;
        int r;
        while (!rc && (r = dir_next(e, d, &p, &f, name, sizeof name)) > 0) {
            if (++e->tree > ESP_TREE_MAX) { rc = esp_no(e, "too many files on the EFI partition"); break; }
            if (f.raw[0] == '.' && (f.raw[1] == ' ' || (f.raw[1] == '.' && f.raw[2] == ' '))) continue;
            int isdir = (f.raw[11] & 0x10) != 0;
            if (!f.first) { if (isdir) rc = esp_no(e, "a folder without clusters"); continue; }
            long n = chain_mark(e, f.first, 1);
            if (n < 0) rc = -1;
            else if (!isdir && (uint64_t)n * e->bpc < f.size) rc = esp_no(e, "a file is longer than its chain");
            else if (isdir) {
                if (dd + 1 >= ESP_DEPTH) rc = esp_no(e, "its folders nest too deep");
                else if (sp == ESP_DIRS) rc = esp_no(e, "too many folders on the EFI partition");
                else { todo[2 * sp] = f.first; todo[2 * sp + 1] = dd + 1; sp++; }
            }
        }
        if (!rc && r < 0) rc = -1;
    }
    kmfree(todo);
    return rc;
}

/* the partition read: its boot sector, both FATs, the whole tree, \EFI\DeviOS\.  0 or -1 (e->why) */
static int esp_open(struct esp *e, struct nvns *ns, blk_dev *part)
{
    uint8_t *b = e->sec;
    memset(e, 0, sizeof *e);
    e->ns = ns; e->part = part; e->base = part->start_lba; e->sectors = part->sectors;
    if (ns->shift) return esp_no(e, "the drive has sectors of 4096 bytes");
    if (!e->sectors || e->base + e->sectors > ns->dev.sectors) return esp_no(e, "the partition does not fit the drive");
    if (esp_get(e, 0, 1, b)) return -1;
    uint32_t rootents = get_le16(b + 17), tot = get_le16(b + 19) ? get_le16(b + 19) : get_le32(b + 32);
    e->fat_n = get_le16(b + 22) ? get_le16(b + 22) : get_le32(b + 36);
    e->spc = b[13]; e->res = get_le16(b + 14); e->nfats = b[16];
    if (get_le16(b + 510) != 0xAA55 || get_le16(b + 11) != 512 || !e->spc || (e->spc & (e->spc - 1)) || !e->res || e->nfats < 1 || e->nfats > 2 ||
        !e->fat_n || !tot || tot > e->sectors)
        return esp_no(e, "it is not a FAT that can be read");
    e->bpc = e->spc * 512;
    e->root_lba = e->res + e->nfats * e->fat_n;
    e->root_secs = (rootents * 32 + 511) / 512;
    e->data_lba = e->root_lba + e->root_secs;
    if (e->data_lba >= tot) return esp_no(e, "it is not a FAT that can be read");
    e->nclus = (tot - e->data_lba) / e->spc;
    e->fat32 = e->nclus >= 65525;
    if (e->nclus < 4085) return esp_no(e, "it is FAT12");
    if (e->fat32 ? rootents || (get_le16(b + 40) & 0x80) || (e->nclus + 2) * 4ull > e->fat_n * 512ull : !rootents || (e->nclus + 2) * 2ull > e->fat_n * 512ull)
        return esp_no(e, "it is not a FAT that can be read (or its FAT copies are not kept the same)");
    if ((uint64_t)e->fat_n * 512 > ESP_FAT_MAX) return esp_no(e, "its FAT is too big");
    e->root_clus = e->fat32 ? get_le32(b + 44) : 0;
    e->fsi = e->fat32 ? get_le16(b + 48) : 0;
    e->eoc = e->fat32 ? 0x0FFFFFFF : 0xFFFF;
    e->dirty = b[e->fat32 ? 65 : 37] & 1;
    size_t fb = (size_t)e->fat_n * 512;
    e->fat = kmalloc(fb); e->was = kmalloc(fb); e->was2 = kmalloc(fb);
    e->used = kzalloc(e->nclus / 8 + 2); e->chg = kzalloc(e->nclus / 8 + 2); e->odd = kzalloc(e->nclus / 8 + 2);
    if (!e->fat || !e->was || !e->was2 || !e->used || !e->chg || !e->odd) return esp_no(e, "out of memory");
    if (esp_get(e, e->res, e->fat_n, e->fat)) return -1;
    memcpy(e->was, e->fat, fb);
    if (e->nfats == 2 && esp_get(e, e->res + e->fat_n, e->fat_n, e->was2)) return -1;
    if (e->nfats == 1) memcpy(e->was2, e->fat, fb);
    /* copies that differ: only where a write was cut off (here, or a system's that wrote copy 1 first): one of them says free, and
     * (after the walk) no file's chain takes the cluster.  Copy 1 counts, as for fsck and the firmware */
    for (uint32_t c = 0; c < e->nclus + 2; c++) {
        uint32_t a = fat_at(e, e->fat, c), b = fat_at(e, e->was2, c);
        if (a == b) continue;
        if (c < 2 || (a && b)) return esp_no(e, "the copies of its FAT differ (check it with fsck from another system)");
        bit_set(e->odd, c);
        e->split++;
    }
    uint32_t c1 = e->fat32 ? get_le32(e->fat + 4) : get_le16(e->fat + 2);
    if (e->fat32 ? (c1 & 0x0C000000) != 0x0C000000 : (c1 & 0xC000) != 0xC000)
        return esp_no(e, "its FAT says it was not closed properly, or had a disk error: start the other system once and shut it down");
    if (e->fat32 && !clus_ok(e, e->root_clus)) return esp_no(e, "its root folder is not in the partition");
    for (uint32_t c = 2; c < e->nclus + 2; c++) e->nfree += !fat_get(e, c) && !bit(e->odd, c);
    if (esp_walk(e)) return -1;
    for (uint32_t c = 2; e->split && c < e->nclus + 2; c++)
        if (bit(e->odd, c) && bit(e->used, c)) return esp_no(e, "the copies of its FAT differ where a file lies (check it with fsck from another system)");
    struct esp_file f;
    int r = dir_find(e, e->root_clus, "EFI", &f);
    if (r > 0 && (f.raw[11] & 0x10) && f.first) r = dir_find(e, f.first, "DeviOS", &f);
    else if (r >= 0) return esp_no(e, "it has no folder \\EFI\\DeviOS");
    if (r < 0) return -1;
    if (!r || !(f.raw[11] & 0x10) || !f.first) return esp_no(e, "it has no folder \\EFI\\DeviOS");
    e->dir = f.first;
    for (uint32_t c = e->dir; ; c = fat_get(e, c)) {
        if (e->ndclus == ESP_DCLUS) return esp_no(e, "\\EFI\\DeviOS is too big a folder");
        e->dclus[e->ndclus++] = c;
        if (fat_end(e, fat_get(e, c))) break;
    }
    return 0;
}

/* a file of the folder, whole, into a new buffer: its length or -1 */
static long file_read(struct esp *e, const struct esp_file *f, uint8_t **out, uint32_t max)
{
    *out = 0;
    if (f->size > max) return esp_no(e, "a file is too big");
    uint8_t *b = kmalloc(f->size + e->bpc);
    if (!b) return esp_no(e, "out of memory");
    uint32_t c = f->first;
    for (uint32_t o = 0; o < f->size; o += e->bpc) {
        if (!clus_ok(e, c) || esp_get(e, clus_lba(e, c), e->spc, b + o)) { kmfree(b); return esp_no(e, "a file cannot be read"); }
        c = fat_get(e, c);
    }
    *out = b;
    return f->size;
}
static int file_sha(struct esp *e, const struct esp_file *f, uint8_t h[32])
{
    uint8_t *b;
    long n = file_read(e, f, &b, ESP_PROG_MAX);
    if (n < 0) return -1;
    sha256(b, (size_t)n, h);
    kmfree(b);
    return 0;
}
static int ours(struct esp *e, const char *name, struct esp_file *f)        /* a file of \EFI\DeviOS: 1, 0, -1 */
{
    int r = dir_find(e, e->dir, name, f);
    if (r > 0 && (f->raw[11] & 0x18)) return esp_no(e, "a name of DeviOS's is a folder there");
    return r;
}

/* ------------------------------------------------------------ the folder's entries */
static uint64_t slot_sec(struct esp *e, uint32_t p) { return p / 16 / e->spc < e->ndclus ? clus_lba(e, e->dclus[p / 16 / e->spc]) + p / 16 % e->spc : 0; }

/* the entries of a file go: its short entry's sector first, so a cut leaves at most a long name without its file */
static int ent_mark(struct esp *e, const struct esp_file *f, uint64_t s)
{
    int ch = 0;
    if (esp_get(e, s, 1, e->sec)) return -1;
    for (uint32_t q = f->pos - f->nlfn; q <= f->pos; q++)
        if (slot_sec(e, q) == s && e->sec[q % 16 * 32] != 0xE5) { e->sec[q % 16 * 32] = 0xE5; ch = 1; }
    return ch ? esp_put(e, EK_DIR, s, 1, e->sec) : 0;
}
static int ent_drop(struct esp *e, const struct esp_file *f)
{
    uint64_t s = slot_sec(e, f->pos);
    if (!s || f->nlfn > f->pos || ent_mark(e, f, s)) return esp_no(e, "an entry of DeviOS's folder cannot be taken away");
    for (uint32_t p = f->pos - f->nlfn; p < f->pos; p++) {
        uint64_t t = slot_sec(e, p);
        if (!t || (t != s && ent_mark(e, f, t))) return esp_no(e, "an entry of DeviOS's folder cannot be taken away");
    }
    return esp_sync(e);
}

/* a devios.efi.new or devios.efi.old goes, entries then clusters */
static int file_drop(struct esp *e, const char *name)
{
    struct esp_file f;
    int r = ours(e, name, &f);
    if (r <= 0) return r;
    if (ent_drop(e, &f)) return -1;
    for (uint32_t c = f.first, n = 0; f.first && clus_ok(e, c) && n <= e->nclus; n++) {
        uint32_t v = fat_get(e, c);
        fat_set(e, c, 0);
        e->freed++;
        if (fat_end(e, v)) break;
        c = v;
    }
    return fat_write(e);
}

/* a short name of 11 bytes for base~N.EXT that no other entry of the folder has (skip: a slot to leave out) */
static int short_name(struct esp *e, const char *ext, uint32_t skip, uint8_t s[11])
{
    for (int t = 1; t <= 9; t++) {
        struct esp_file f;
        char name[264];
        uint32_t p = 0;
        int hit = 0, r;
        memcpy(s, "DEVIOS~", 7);
        s[7] = (uint8_t)('0' + t);
        memcpy(s + 8, ext, 3);
        while ((r = dir_next(e, e->dir, &p, &f, name, sizeof name)) > 0) hit |= f.pos != skip && !memcmp(f.raw, s, 11);
        if (r < 0) return -1;
        if (!hit) return 0;
    }
    return esp_no(e, "too many names like DeviOS's in its folder");
}

/* name's long-name slots and its short entry, into 32-byte slots at b (n long slots: (strlen + 12) / 13) */
static void ent_make(uint8_t *b, const char *name, const uint8_t s[11], uint32_t nlfn)
{
    int len = (int)strlen(name);
    for (uint32_t i = 0; i < nlfn; i++) {
        uint8_t *r = b + 32 * i;
        int n = (int)(nlfn - i);
        memset(r, 0, 32);
        r[0] = (uint8_t)(n | (i ? 0 : 0x40));
        r[11] = 0x0F;
        r[13] = lfn_sum(s);
        for (int k = 0; k < 13; k++) {
            int at = (n - 1) * 13 + k;
            put_le16(r + lfn_at[k], at < len ? (uint16_t)(uint8_t)name[at] : at == len ? 0 : 0xFFFF);
        }
    }
    uint8_t *r = b + 32 * nlfn;
    memcpy(r, s, 11);
    r[11] = 0x20;
    r[12] = 0;
}
/* what a short entry says of its file: clusters, size, times (all but name, attributes and case bits) */
static void ent_take(uint8_t *to, const uint8_t *from) { memcpy(to + 13, from + 13, 19); }
static void ent_now(const struct esp *e, uint8_t *r, uint32_t first, uint32_t size)
{
    struct clock_tm t;
    int64_t now = clock_time();
    uint16_t tm = 0, dt = 0x5D9B;
    memset(&t, 0, sizeof t);
    if (now > 315532800) {
        clock_localtime(now, &t);
        if (t.year >= 1980 && t.year < 2108) { tm = (uint16_t)(t.hour << 11 | t.min << 5 | t.sec / 2); dt = (uint16_t)((t.year - 1980) << 9 | t.mon << 5 | t.mday); }
    }
    r[13] = 0;
    put_le16(r + 14, tm); put_le16(r + 16, dt); put_le16(r + 18, dt); put_le16(r + 22, tm); put_le16(r + 24, dt);
    put_le16(r + 20, e->fat32 ? (uint16_t)(first >> 16) : 0);
    put_le16(r + 26, (uint16_t)first);
    put_le32(r + 28, size);
}

/* ------------------------------------------------------------ install, way back */
/* need free places side by side in the folder's sector that e->sec holds, none of them behind the folder's end: where, or -1 */
static int esp_room(const struct esp *e, uint32_t need)
{
    uint32_t endq = 16;
    for (uint32_t k = 0; k < 16 && endq == 16; k++) if (!e->sec[k * 32]) endq = k;
    for (uint32_t q = 0; q + need <= 16 && q <= endq; q++) {
        int ok = 1;
        for (uint32_t k = q; k < q + need && ok; k++) ok = e->sec[k * 32] == 0xE5 || k >= endq;
        if (ok) return (int)q;
    }
    return -1;
}

/* a cut-off install's clusters go again (best effort: when its entry was not written yet) */
static void esp_untake(struct esp *e)
{
    if (!e->took || e->named) return;
    for (uint32_t i = 0; i < e->nmine; i++) fat_set(e, e->mine[i], 0);
    char keep[sizeof e->why];
    memcpy(keep, e->why, sizeof keep);
    if (!fat_write(e)) e->took = 0;
    memcpy(e->why, keep, sizeof keep);
}

/* the new program (data, n bytes, hash h) as devios.efi; the one there as devios.efi.old.  1: it is there already, 0 done, -1 */
static int esp_install(struct esp *e, const uint8_t *data, uint32_t n, const uint8_t h[32], uint8_t oldh[32])
{
    struct esp_file cur, nf;
    uint8_t got[32], s[11];
    int r = ours(e, "devios.efi", &cur);
    if (r <= 0) return r < 0 ? -1 : esp_no(e, "it has no \\EFI\\DeviOS\\devios.efi");
    if (file_sha(e, &cur, oldh)) return -1;
    if (!memcmp(oldh, h, 32) && cur.size == n) return 1;
    /* 1: what an earlier run left: FAT copies that a cut left apart become copy 1 again; devios.efi.new; and the one before last */
    if (e->split && fat_write(e)) return -1;
    if (file_drop(e, ESP_NEW) || file_drop(e, ESP_OLD)) return -1;
    if ((r = ours(e, "devios.efi", &cur)) <= 0) return r < 0 ? -1 : esp_no(e, "devios.efi went away");
    uint64_t sa = slot_sec(e, cur.pos);
    uint32_t nl = (uint32_t)(strlen(ESP_NEW) + 12) / 13;
    int q;
    if (!sa || esp_get(e, sa, 1, e->sec)) return esp_no(e, "devios.efi's entry cannot be read");
    if (esp_room(e, nl + 1) < 0) return esp_no(e, "its folder has no room beside devios.efi's entry (3 places in the same sector)");
    /* 2: the clusters, the data, the chain */
    uint32_t want = (n + e->bpc - 1) / e->bpc;
    e->cap_mine = want;
    if (!(e->mine = kmalloc(4 * (size_t)want))) return esp_no(e, "out of memory");
    for (uint32_t c = 2; c < e->nclus + 2 && e->nmine < want; c++)
        if (!fat_get(e, c) && !bit(e->used, c) && !bit(e->chg, c) && !bit(e->odd, c)) { e->mine[e->nmine++] = c; bit_set(e->chg, c); }
    if (e->nmine < want) return esp_no(e, "the EFI partition has no room for it");
    uint8_t *cb = kmalloc(e->bpc);
    if (!cb) return esp_no(e, "out of memory");
    for (uint32_t i = 0; i < want; i++) {
        uint32_t o = i * e->bpc, k = n - o < e->bpc ? n - o : e->bpc;
        memset(cb, 0, e->bpc);
        memcpy(cb, data + o, k);
        if (esp_put(e, EK_DATA, clus_lba(e, e->mine[i]), e->spc, cb)) { kmfree(cb); return -1; }
    }
    kmfree(cb);
    if (esp_sync(e)) return -1;
    for (uint32_t i = 0; i < want; i++) fat_set(e, e->mine[i], i + 1 < want ? e->mine[i + 1] : e->eoc);
    e->took = want;
    if (fat_write(e)) return -1;
    /* its entry, beside devios.efi's in the same sector; when it takes the folder's end, the slot after it becomes the end */
    if (short_name(e, "NEW", ~0u, s)) return -1;
    if (esp_get(e, sa, 1, e->sec)) return -1;
    if ((q = esp_room(e, nl + 1)) < 0) return esp_no(e, "its folder has no room beside devios.efi's entry");
    int end = 0;
    for (uint32_t k = (uint32_t)q; k <= q + nl; k++) end |= !e->sec[k * 32];
    if (end && q + nl + 1 == 16) {                         /* the end moves into the next sector */
        uint64_t nx = slot_sec(e, (cur.pos / 16 + 1) * 16);
        if (nx) {
            uint8_t keep[512];
            memcpy(keep, e->sec, 512);
            if (esp_get(e, nx, 1, e->sec)) return -1;
            if (e->sec[0]) { e->sec[0] = 0; if (esp_put(e, EK_DIR, nx, 1, e->sec)) return -1; }
            memcpy(e->sec, keep, 512);
        }
    } else if (end && e->sec[(q + nl + 1) * 32]) e->sec[(q + nl + 1) * 32] = 0;
    ent_make(e->sec + q * 32, ESP_NEW, s, nl);
    ent_now(e, e->sec + (q + nl) * 32, e->mine[0], n);
    e->named = 1;
    if (esp_put(e, EK_DIR, sa, 1, e->sec) || esp_sync(e)) return -1;
    if ((r = ours(e, ESP_NEW, &nf)) <= 0 || nf.pos != (cur.pos / 16) * 16 + (uint32_t)q + nl || nf.nlfn != nl)
        return esp_no(e, "devios.efi.new is not where it was written");
    if (file_sha(e, &nf, got) || memcmp(got, h, 32) || nf.size != n) return esp_no(e, "devios.efi.new does not read back the same");
    /* 3: THE SWAP, one sector */
    if (short_name(e, "OLD", nf.pos, s)) return -1;
    if (esp_get(e, sa, 1, e->sec)) return -1;
    uint8_t *ra = e->sec + cur.pos % 16 * 32, *rn = e->sec + nf.pos % 16 * 32, keep[32];
    if (memcmp(ra, cur.raw, 32) || memcmp(rn, nf.raw, 32)) return esp_no(e, "the folder changed while this ran");
    memcpy(keep, ra, 32);
    ent_take(ra, rn);
    ent_make(rn - 32 * nl, ESP_OLD, s, nl);
    ent_take(rn, keep);
    if (esp_put(e, EK_DIR, sa, 1, e->sec) || esp_sync(e)) return -1;
    /* 4: both read back */
    struct esp_file a, o;
    if (ours(e, "devios.efi", &a) <= 0 || file_sha(e, &a, got) || memcmp(got, h, 32)) return esp_no(e, "devios.efi does not read back as the new one");
    if (ours(e, ESP_OLD, &o) <= 0 || file_sha(e, &o, got) || memcmp(got, oldh, 32)) return esp_no(e, "devios.efi.old does not read back as the one before");
    return 0;
}

/* the count of free clusters (FAT32's information sector), when it keeps one */
static void esp_count(struct esp *e)
{
    if (!e->fat32 || !e->fsi || e->fsi >= e->res || (!e->took && !e->freed) || esp_get(e, e->fsi, 1, e->sec)) return;
    uint32_t n = get_le32(e->sec + 488);
    if (get_le32(e->sec) != 0x41615252 || get_le32(e->sec + 484) != 0x61417272 || n == 0xFFFFFFFF || n > e->nclus) return;
    n = n + e->freed >= e->took ? n + e->freed - e->took : 0;
    put_le32(e->sec + 488, n > e->nclus ? e->nclus : n);
    if (!esp_put(e, EK_FSI, e->fsi, 1, e->sec)) esp_sync(e);
}

/* devios.efi and devios.efi.old change places: one sector */
static int esp_back(struct esp *e, uint8_t was[32], uint8_t now[32])
{
    struct esp_file a, o;
    uint8_t keep[32];
    if (ours(e, "devios.efi", &a) <= 0 || ours(e, ESP_OLD, &o) <= 0) return esp_no(e, "there is no devios.efi and devios.efi.old to swap");
    if (slot_sec(e, a.pos) != slot_sec(e, o.pos)) return esp_no(e, "devios.efi and devios.efi.old are not in one sector of the folder");
    if (file_sha(e, &a, was) || file_sha(e, &o, now)) return -1;
    uint64_t sa = slot_sec(e, a.pos);
    if (esp_get(e, sa, 1, e->sec)) return -1;
    uint8_t *ra = e->sec + a.pos % 16 * 32, *ro = e->sec + o.pos % 16 * 32;
    if (memcmp(ra, a.raw, 32) || memcmp(ro, o.raw, 32)) return esp_no(e, "the folder changed while this ran");
    memcpy(keep, ra, 32);
    ent_take(ra, ro);
    ent_take(ro, keep);
    if (esp_put(e, EK_DIR, sa, 1, e->sec) || esp_sync(e)) return -1;
    uint8_t got[32];
    if (ours(e, "devios.efi", &a) <= 0 || file_sha(e, &a, got) || memcmp(got, now, 32)) return esp_no(e, "devios.efi does not read back as the one before");
    return 0;
}

/* ------------------------------------------------------------ which partition */
/* devios.efi's mark of this start (klogmirror.h): 0, none */
static uint64_t esp_mark(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    uint64_t at = *(const volatile uint64_t *)(uintptr_t)KLOG_MIRROR_AT;
    if (bi->magic != BOOTINFO_MAGIC || !(bi->flags & BI_KLOG) || !at || (at & 4095) || at + KLM_BYTES > 0x100000000ull) return 0;
    const struct klog_mirror *m = klm_valid((void *)(uintptr_t)at);
    return m ? m->boot : 0;
}

/* the NVMe drive this start came from: the one the image file lies on, or DeviOS's own (BLK_BOOT); 0 */
static struct nvns *esp_drive(int *image)
{
    *image = 0;
    if (img_start() && img) { *image = 1; return img->ns; }
    if (!from_nvme()) return 0;
    for (int i = 0; i < MAXC; i++)
        for (int k = 0; ctrl[i] && k < MAXNS; k++)
            if (ctrl[i]->ns[k].reg && (ctrl[i]->ns[k].dev.flags & BLK_BOOT)) return &ctrl[i]->ns[k];
    return 0;
}

static int has(const uint8_t *b, long n, const char *s)
{
    long l = (long)strlen(s);
    for (long i = 0; i + l <= n; i++) if (!memcmp(b + i, s, (size_t)l)) return 1;
    return 0;
}

/* is this the partition?  0 yes, else why not (in e->why) */
static int esp_is_it(struct esp *e, struct nvns *ns, blk_dev *p, int image, uint64_t mark)
{
    struct esp_file f;
    uint8_t *b = 0;
    long n;
    memset(e, 0, sizeof *e);
    if (mounted(p)) { e->part = p; return esp_no(e, "it is mounted"); }
    if (esp_open(e, ns, p)) return -1;
    if (ours(e, "devios.efi", &f) <= 0) return esp_no(e, "it has no \\EFI\\DeviOS\\devios.efi");
    if (image) {
        const struct imgmap_head *h = (const struct imgmap_head *)img_map;
        uint32_t len = h && h->nruns <= IMGMAP_MAX_RUNS ? 512 + 16 * h->nruns : 0;
        if (!len || ours(e, "devios.map", &f) <= 0 || f.size != len || (n = file_read(e, &f, &b, IMGMAP_MAX_BYTES)) < 0 || memcmp(b, img_map, len)) {
            kmfree(b);
            return esp_no(e, "its \\EFI\\DeviOS\\devios.map is not the map this start was given");
        }
        kmfree(b);
        b = 0;
    }
    if (mark) {
        char want[48];
        ksnprintf(want, sizeof want, "starts %u-%u-%u %u:%u:%u,", (unsigned)(mark >> 40 & 0xFFFF), (unsigned)(mark >> 32 & 0xFF), (unsigned)(mark >> 24 & 0xFF),
                  (unsigned)(mark >> 16 & 0xFF), (unsigned)(mark >> 8 & 0xFF), (unsigned)(mark & 0xFF));
        int ok = ours(e, "start.log", &f) > 0 && (n = file_read(e, &f, &b, 1u << 20)) >= 0 && has(b, n, want);
        kmfree(b);
        if (!ok) return esp_no(e, "its \\EFI\\DeviOS\\start.log does not have this start");
    }
    return 0;
}

/* the EFI partition on ANOTHER NVMe drive that this start's devios.efi came from, only looked at (MAIN: DeviOS's image file on nvme1n1,
 * devios.efi on Windows' drive nvme0n1, which DeviOS never writes): its name, 0 none or several */
static const char *esp_elsewhere(struct nvns *own, int image, uint64_t mark, int say)
{
    static char name[24];
    int found = 0;
    for (int i = 0; i < MAXC; i++)
        for (int k = 0; ctrl[i] && k < MAXNS; k++) {
            struct nvns *ns = &ctrl[i]->ns[k];
            if (!ns->reg || ns == own) continue;
            for (int j = 0; j < blk_count(); j++) {
                blk_dev *p = blk_get(j);
                if (!p || p->parent != &ns->dev || memcmp(p->gpt_type, esp_guid, 16)) continue;
                struct esp t;
                int r = esp_is_it(&t, ns, p, image, mark);
                if (say) p_printf("%s: an EFI partition on another drive, %llu MB: %s\n", p->name, (unsigned long long)(p->sectors / 2048),
                                  r ? t.why : "devios.efi started this start from it (DeviOS does not write it)");
                esp_free(&t);
                if (!r && found++ == 0) strlcpy(name, p->name, sizeof name);
            }
        }
    return found == 1 ? name : 0;
}

/* THE partition, open in e: 0, -1 with why, -3 when this start did not come from devios.efi on the EFI partition of the NVMe drive it
 * started from (no such drive, or that drive has no EFI partition at all: devios.efi lies on another drive, which is not written) */
static int esp_find(struct esp *e, int say)
{
    int image, found = 0, cands = 0;
    struct nvns *ns = esp_drive(&image);
    uint64_t mark = esp_mark();
    blk_dev *it = 0;
    memset(e, 0, sizeof *e);
    if (!ns) { strlcpy(e->why, "this start did not come from devios.efi on an NVMe drive", sizeof e->why); return -3; }
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *p = blk_get(i);
        if (!p || p->parent != &ns->dev || memcmp(p->gpt_type, esp_guid, 16)) continue;
        struct esp t;
        cands++;
        int r = esp_is_it(&t, ns, p, image, mark);
        if (say) p_printf("%s: an EFI partition, %llu MB: %s\n", p->name, (unsigned long long)(p->sectors / 2048), r ? t.why : "devios.efi started this start from it");
        esp_free(&t);
        if (!r) { found++; it = p; }
    }
    if (!cands) {               /* nothing to write on this drive: where devios.efi lies is only said */
        const char *where = esp_elsewhere(ns, image, mark, say);
        if (where) ksnprintf(e->why, sizeof e->why, "devios.efi starts from %s, on another drive than %s, which DeviOS does not write", where, ns->dev.name);
        else ksnprintf(e->why, sizeof e->why, "%s, the drive DeviOS started from, has no EFI partition: devios.efi starts from another drive", ns->dev.name);
        return -3;
    }
    if (found != 1) {
        if (found) ksnprintf(e->why, sizeof e->why, "%d EFI partitions on %s look like the one devios.efi started from", found, ns->dev.name);
        else ksnprintf(e->why, sizeof e->why, "no EFI partition on %s is the one devios.efi started from", ns->dev.name);
        return -1;
    }
    return esp_is_it(e, ns, it, image, mark);
}

static void hex12(const uint8_t h[32], char out[13])
{
    static const char x[] = "0123456789abcdef";
    for (int i = 0; i < 6; i++) { out[2 * i] = x[h[i] >> 4]; out[2 * i + 1] = x[h[i] & 15]; }
    out[12] = 0;
}

/* the release's devios.efi: its bytes, or why not */
static const char *esp_prog(uint8_t **data, uint32_t *n, uint8_t h[32])
{
    static char why[200];
    void *d = 0;
    size_t len = 0;
    *data = 0;
    if (vfs_read_all(ESP_PROG, &d, &len, ESP_PROG_MAX) || !d) { kmfree(d); return "there is no " ESP_PROG " (package boot-efi)"; }
    const uint8_t *b = d;
    uint32_t pe = len >= 64 ? get_le32(b + 60) : 0;
    if (len < 512 || b[0] != 'M' || b[1] != 'Z' || pe < 64 || pe + 0x5E > len || memcmp(b + pe, "PE\0\0", 4) || get_le16(b + pe + 4) != 0x8664 ||
        get_le16(b + pe + 24) != 0x20B || get_le16(b + pe + 24 + 68) != 10) {
        kmfree(d);
        return ESP_PROG " is not a UEFI program for x86-64";
    }
    char tw[160] = "";
    upd_trust_reset_core();                                 /* a run of the updater may have written a new installed manifest just now */
    if (upd_module_trusted(ESP_PROG, d, len, tw, sizeof tw) != 1) {
        ksnprintf(why, sizeof why, ESP_PROG " is not the release's: %s", tw);
        kmfree(d);
        return why;
    }
    sha256(d, len, h);
    *data = d;
    *n = (uint32_t)len;
    return 0;
}

static int esp_busy;
static int nvmeinfo_efi(int argc, char **argv)
{
    struct esp e;
    uint8_t h[32], oh[32], *data = 0;
    uint32_t n = 0;
    char a[13], b[13];
    int what = argc < 3 ? 0 : !strcmp(argv[2], "install") ? 1 : !strcmp(argv[2], "back") ? 2 : -1;
    if (what < 0 || argc > 3) { p_printf("usage: nvmeinfo efi [install | back]\n"); return 2; }
    if (__atomic_exchange_n(&esp_busy, 1, __ATOMIC_ACQUIRE)) { p_printf("nvmeinfo: another nvmeinfo efi runs\n"); return 1; }
    int rc = esp_find(&e, what == 0);
    if (rc == -3) {
        if (what) klog(KLOG_INFO, "nvme: devios.efi stays as it is: %s", e.why);
        p_printf("nvmeinfo: %s: there is no devios.efi to replace here\n", e.why);
        __atomic_store_n(&esp_busy, 0, __ATOMIC_RELEASE);
        return 3;
    }
    const char *pw = 0;
    if (!rc && what != 2) pw = esp_prog(&data, &n, h);
    if (what == 0) {                                        /* only looks */
        struct esp_file f;
        if (rc) p_printf("the EFI partition: %s\n", e.why);
        else {
            p_printf("the EFI partition: %s, %llu MB, FAT%d, %u KB free%s\n", e.part->name, (unsigned long long)(e.sectors / 2048), e.fat32 ? 32 : 16,
                     (uint32_t)((uint64_t)e.nfree * e.bpc / 1024), e.dirty ? "; its boot sector carries a dirty mark" : "");
            if (ours(&e, "devios.efi", &f) > 0 && !file_sha(&e, &f, oh)) { hex12(oh, a); p_printf("devios.efi: %s, %u bytes\n", a, f.size); }
            if (ours(&e, ESP_OLD, &f) > 0 && !file_sha(&e, &f, h + 0)) { hex12(h, b); p_printf("devios.efi.old: %s, %u bytes\n", b, f.size); }
            if (ours(&e, ESP_NEW, &f) > 0) p_printf("devios.efi.new: there (a run that was cut off; the next install takes it away)\n");
            if (pw) p_printf(ESP_PROG ": %s\n", pw);
            else {
                uint8_t ph[32];
                sha256(data, n, ph);
                hex12(ph, b);
                p_printf(ESP_PROG ": %s, %u bytes: %s\n", b, n, ours(&e, "devios.efi", &f) > 0 && !file_sha(&e, &f, oh) && !memcmp(oh, ph, 32) ?
                         "the same as devios.efi" : "another than devios.efi: nvmeinfo efi install puts it there");
            }
        }
        kmfree(data);
        esp_free(&e);
        __atomic_store_n(&esp_busy, 0, __ATOMIC_RELEASE);
        return rc ? 1 : 0;
    }
    if (!rc && pw) rc = esp_no(&e, pw);
    if (!rc) {
        rc = what == 1 ? esp_install(&e, data, n, h, oh) : esp_back(&e, oh, h);
        if (rc < 0) esp_untake(&e);
        esp_count(&e);
    }
    if (rc == 1) {
        hex12(h, a);
        klog(KLOG_NOTICE, "nvme: devios.efi on %s is the release's already (%s)", e.part->name, a);
        p_printf("devios.efi on %s is the release's already (%s)\n", e.part->name, a);
        rc = 0;
    } else if (!rc) {
        hex12(oh, a); hex12(h, b);
        const char *dm = e.dirty ? "; its boot sector's dirty mark was there before and stays" : "";
        if (what == 1) klog(KLOG_NOTICE, "nvme: devios.efi on %s (the EFI partition this start came from) replaced: %s -> %s, %u bytes; the one before is devios.efi.old%s%s",
                            e.part->name, a, b, n, dm, e.split ? "; FAT copy 2 had entries a cut-off write left (no file's): copy 1's now" : "");
        else klog(KLOG_NOTICE, "nvme: devios.efi on %s (the EFI partition this start came from) back to the one before: %s -> %s; the other is devios.efi.old%s",
                  e.part->name, a, b, dm);
        p_printf("devios.efi on %s: %s -> %s; it starts at the next start (the other one is devios.efi.old)\n", e.part->name, a, b);
    } else {
        klog(KLOG_ERR, "nvme: devios.efi on the EFI partition%s%s not %s: %s", e.part ? " " : "", e.part ? e.part->name : "", what == 1 ? "replaced" : "put back",
             e.why[0] ? e.why : "?");
        p_printf("nvmeinfo: devios.efi not %s: %s\n", what == 1 ? "replaced" : "put back", e.why[0] ? e.why : "?");
        rc = 1;
    }
    kmfree(data);
    esp_free(&e);
    __atomic_store_n(&esp_busy, 0, __ATOMIC_RELEASE);
    return rc;
}
