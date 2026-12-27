/* beside.c -- the partition table of a drive that DeviOS shares (beside.h).  tools/beside/beside.py does the same from
 * Linux, with the same rules: sector 0 decides whether the MBR or the GPT counts; of the table only two free entries
 * change; both copies of a GPT must be whole and alike before anything is written, and the one at the end is written
 * first, so that one of the two is whole at any moment.
 *
 * What makes a cut harmless: before the table is touched, our boot partition (free space so far) gets an identity that
 * says "unfinished" and behind it, from sector AREA_KEEP on, the old and the new table.  A later run that finds a table
 * in which every sector is the old one or the new one, and both occur, puts the old one back (bs_cut_off).  One that
 * finds our two partitions with an unfinished identity goes on in them. */
#include "beside.h"
#include "klib.h"

#define AREA_KEEP  70000u                       /* behind everything that bootarea.h has in there */
#define KEEP_MAGIC "DVTABLE1"
static const uint8_t t_area[16] = AREA_TYPE_GUID;
static const uint8_t t_linux[16] = { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 };
static const uint8_t t_esp[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t zero16[16];

static uint32_t crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}

void bs_free(struct bs_table *t)
{
    kmfree(t->old);
    kmfree(t->new);
    t->old = t->new = 0;
}

/* what lies on a partition, and how big its file system says it is */
static void look(struct bs_table *t, struct bs_part *p)
{
    uint8_t *b = kmalloc(69632);
    uint32_t n = p->n < 136 ? (uint32_t)p->n : 136;
    const char *w = "something unknown";
    p->fs = ~0ull;
    if (!b) { strlcpy(p->what, w, sizeof p->what); return; }
    memset(b, 0, 69632);
    if (t->rw(p->lba, n, b, 0)) w = "unreadable";
    else if (!memcmp(b + 3, "NTFS    ", 8)) { w = "NTFS"; p->fs = get_le64(b + 40) * (get_le16(b + 11) / 512); }
    else if (!memcmp(b + 3, "-FVE-FS-", 8)) w = "BitLocker";
    else if (b[1080] == 0x53 && b[1081] == 0xEF) {
        w = "ext4";
        p->fs = (get_le32(b + 1028) | (get_le32(b + 1024 + 96) & 0x80 ? (uint64_t)get_le32(b + 1024 + 336) << 32 : 0)) * (2ull << get_le32(b + 1048));
    } else if (!memcmp(b, "XFSB", 4)) {
        uint64_t k = 0;
        uint32_t bs = 0;
        for (int i = 4; i < 8; i++) bs = bs << 8 | b[i];
        for (int i = 8; i < 16; i++) k = k << 8 | b[i];
        w = "XFS"; p->fs = k * (bs / 512);
    } else if (b[510] == 0x55 && b[511] == 0xAA && (!memcmp(b + 54, "FAT", 3) || !memcmp(b + 82, "FAT", 3))) {
        w = "FAT"; p->fs = (uint64_t)(get_le16(b + 19) ? get_le16(b + 19) : get_le32(b + 32)) * (get_le16(b + 11) / 512);
    } else if (!memcmp(b + 3, "EXFAT   ", 8)) { w = "exFAT"; p->fs = (get_le64(b + 72) << b[108]) >> 9; }
    else if (!memcmp(b + 65536 + 64, "_BHRfS_M", 8)) { w = "btrfs"; p->fs = get_le64(b + 65536 + 0xC9 + 8) / 512; }
    else if (!memcmp(b + 4086, "SWAPSPACE2", 10)) { w = "swap"; p->fs = ((uint64_t)get_le32(b + 1028) + 1) * 8; }
    else if (!memcmp(b, AREA_ID_MAGIC, 8)) { w = "DeviOS (boot)"; p->fs = AREA_SECTORS; }
    else {
        uint32_t i = 0;
        while (i < 69632 && !b[i]) i++;
        if (i == 69632) { w = "nothing"; p->fs = 0; }
    }
    strlcpy(p->what, w, sizeof p->what);
    kmfree(b);
}

static const char *add_raw(struct bs_table *t, uint64_t lba, uint32_t n)
{
    t->raw[t->nraw].lba = lba;
    t->raw[t->nraw].n = n;
    t->raw[t->nraw].at = t->total;
    if (t->rw(lba, n, t->old + (size_t)t->total * 512, 0)) return "the partition table cannot be read";
    t->total += n;
    t->nraw++;
    return 0;
}

/* one header of the GPT, at lba me, whose copy is at *other (0: this one says where): 0, or it is damaged */
static int gpt_bad(struct bs_table *t, uint8_t *h, uint64_t me, uint64_t *other, uint64_t *at, uint8_t *ent)
{
    uint8_t s[512];
    memcpy(s, h, 512);
    uint32_t hl = get_le32(s + 12), n = get_le32(s + 80);
    if (memcmp(s, "EFI PART", 8) || hl < 92 || hl > 512) return 1;
    put_le32(s + 16, 0);
    if (crc32(s, hl) != get_le32(h + 16) || get_le64(s + 24) != me || get_le32(s + 84) != 128 || n < 1 || n > 128) return 1;
    if (*other && get_le64(s + 32) != *other) return 1;
    *other = get_le64(s + 32);
    *at = get_le64(s + 72);
    if (*at < 2 || *at + 32 > t->sectors || t->rw(*at, (n * 128 + 511) / 512, ent, 0)) return 1;
    return crc32(ent, n * 128) != get_le32(h + 88);
}

const char *bs_read(struct bs_table *t, bs_rw rw, uint64_t sectors)
{
    memset(t, 0, sizeof *t);
    t->rw = rw;
    t->sectors = sectors;
    t->old = kzalloc(80 * 512);
    t->new = kzalloc(80 * 512);
    if (!t->old || !t->new) return "out of memory";
    uint8_t s[512];
    if (rw(0, 1, s, 0)) return "the drive cannot be read";
    if (s[510] != 0x55 || s[511] != 0xAA) return "it has no partition table";
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = s + 446 + 16 * i;
        if (e[0] != 0 && e[0] != 0x80) return "it has no partition table";
        if (e[4] == 0xEE) t->gpt = 1;
    }
    const char *why;
    if (!t->gpt) {
        if ((why = add_raw(t, 0, 1))) return why;
        memcpy(t->id, s + 440, 4);
        t->lo = 2048;
        t->hi = sectors < 0xFFFFFFFFull ? sectors : 0xFFFFFFFFull;
        t->nent = 4;
        for (int i = 0; i < 4; i++) {
            const uint8_t *e = s + 446 + 16 * i;
            if (!e[4]) continue;
            struct bs_part *p = &t->p[t->np++];
            p->no = i + 1;
            p->lba = get_le32(e + 8);
            p->n = get_le32(e + 12);
            p->type[0] = e[4];
        }
    } else {
        uint8_t *e1 = kmalloc(16384), *e2 = kmalloc(16384), g[512];
        uint64_t other = 0, one = 1, at = 0, at2 = 0;
        why = !e1 || !e2 ? "out of memory" : 0;
        if (!why && (rw(1, 1, s, 0) || gpt_bad(t, s, 1, &other, &at, e1) || other < 34 || other >= sectors || rw(other, 1, g, 0) || gpt_bad(t, g, other, &one, &at2, e2)))
            why = "one of the two copies of its GPT is damaged";
        t->nent = get_le32(s + 80);
        uint32_t es = (t->nent * 128 + 511) / 512;
        if (!why && (memcmp(e1, e2, t->nent * 128) || memcmp(s + 40, g + 40, 32) || get_le32(g + 80) != t->nent)) why = "the two copies of its GPT differ";
        if (!why) {
            memcpy(t->id, s + 56, 16);
            t->lo = get_le64(s + 40) > 2048 ? get_le64(s + 40) : 2048;
            t->hi = get_le64(s + 48) + 1;
            if (!(why = add_raw(t, at2, es)) && !(why = add_raw(t, other, 1)) && !(why = add_raw(t, at, es))) why = add_raw(t, 1, 1);
        }
        for (uint32_t i = 0; !why && i < t->nent; i++) {
            const uint8_t *e = e1 + 128 * i;
            if (!memcmp(e, zero16, 16)) continue;
            struct bs_part *p = &t->p[t->np++];
            p->no = (int)i + 1;
            p->lba = get_le64(e + 32);
            p->n = get_le64(e + 40) - p->lba + 1;
            memcpy(p->type, e, 16);
            memcpy(p->uuid, e + 16, 16);
            if (get_le64(e + 40) < p->lba) why = "an entry of its GPT is damaged";
        }
        kmfree(e1);
        kmfree(e2);
        if (why) return why;
    }
    for (int i = 1; i < t->np; i++) {                   /* by place */
        struct bs_part x = t->p[i];
        int k = i;
        for (; k && t->p[k - 1].lba > x.lba; k--) t->p[k] = t->p[k - 1];
        t->p[k] = x;
    }
    for (int i = 0; i < t->np; i++) {
        if (!t->p[i].n || t->p[i].lba + t->p[i].n > sectors) return "a partition ends behind the drive's end";
        if (i && t->p[i - 1].lba + t->p[i - 1].n > t->p[i].lba) return "two of its partitions overlap";
        look(t, &t->p[i]);
    }
    return 0;
}

uint64_t bs_gap(const struct bs_table *t, uint64_t *n)
{
    uint64_t at = t->lo, best = 0;
    *n = 0;
    for (int i = 0; i <= t->np; i++) {
        uint64_t end = i < t->np ? t->p[i].lba : t->hi, a = (at + 2047) / 2048 * 2048;
        if (end > a && end - a > *n) { best = a; *n = end - a; }
        if (i < t->np && t->p[i].lba + t->p[i].n > at) at = t->p[i].lba + t->p[i].n;
    }
    return best;
}

int bs_esp(const struct bs_table *t)
{
    for (int i = 0; i < t->np; i++)
        if (t->gpt ? !memcmp(t->p[i].type, t_esp, 16) : t->p[i].type[0] == 0xEF) return i;
    return -1;
}

static int is_area(const struct bs_table *t, const struct bs_part *p)
{
    return t->gpt ? !memcmp(p->type, t_area, 16) : p->type[0] == AREA_TYPE_MBR;
}

/* the partition with that UUID, exactly one, is given up.  Nothing is written here: the table on the drive changes once, from the old one with it to
 * the new one with ours in its place (bs_make, bs_write), so there is no moment without a table that counts */
const char *bs_give_up(struct bs_table *t, const uint8_t uuid[16])
{
    int at = -1, n = 0;
    if (!t->gpt) return "only a partition of a GPT can be given up";
    if (!memcmp(uuid, zero16, 16)) return "that is no partition's UUID";
    for (int i = 0; i < t->np; i++) if (!memcmp(t->p[i].uuid, uuid, 16)) { at = i; n++; }
    if (!n) return "no partition of that drive has that UUID";
    if (n > 1) return "more than one partition has that UUID";
    if (!memcmp(t->p[at].type, t_esp, 16)) return "that is the EFI partition: the computer starts from it";
    if (is_area(t, &t->p[at])) return "that is a DeviOS's boot partition";
    t->gone = t->p[at].no;
    for (t->np--; at < t->np; at++) t->p[at] = t->p[at + 1];
    return 0;
}

const char *bs_place(struct bs_table *t, struct bs_plan *p, uint64_t least, uint64_t most)
{
    static char why[160];
    uint8_t s[512];
    memset(p, 0, sizeof *p);
    if (!t->rw(16, 1, s, 0) && !memcmp(s + 504, "KMAX", 4)) {     /* stage 2 behind sector 0: the old layout, unless other sectors lie there */
        for (int i = 0; i < t->np; i++) if (!t->gpt && t->p[i].no == 1 && t->p[i].lba >= 2048 && t->p[i].type[0] == 0x83) return "this is a DeviOS's own drive";
    }
    for (int i = 0; i < t->np; i++) {                   /* a DeviOS that is there: only one that was cut off can go on */
        struct bs_part *a = &t->p[i];
        if (t->rw(a->lba, 1, s, 0)) return "a partition cannot be read";
        if (memcmp(s, AREA_ID_MAGIC, 8)) {
            if (!is_area(t, a)) continue;
            ksnprintf(why, sizeof why, "partition %d has DeviOS's type, and it is not a boot partition", a->no);
            return why;
        }
        const char *bad = is_area(t, a) ? area_id_bad(s, t->gpt ? AREA_DRIVE_GPT : AREA_DRIVE_MBR, t->id, a->lba, a->n) : "its type is not DeviOS's";
        if (!bad && !p->again && i + 1 < t->np && t->p[i + 1].lba == a->lba + AREA_SECTORS) {      /* it is whole: at most the menu is missing */
            p->again = 2;
            p->area = a->lba;
            p->area_no = a->no;
            p->root = t->p[i + 1].lba;
            p->root_n = t->p[i + 1].n;
            p->root_no = t->p[i + 1].no;
            p->sig = ((struct area_id *)s)->sig;
            continue;
        }
        if (!bad) bad = "there is another one, or its root does not lie behind it";
        if (((struct area_id *)s)->state != AREA_ST_WORK || p->again || i + 1 >= t->np || t->p[i + 1].lba != a->lba + AREA_SECTORS || strcmp(bad, "its install did not finish")) {
            ksnprintf(why, sizeof why, "partition %d looks like a DeviOS's boot partition, but %s", a->no, bad);
            return why;
        }
        p->again = 1;
        p->area = a->lba;
        p->area_no = a->no;
        p->root = t->p[i + 1].lba;
        p->root_n = t->p[i + 1].n;
        p->root_no = t->p[i + 1].no;
        memcpy(p->uuid, ((struct area_id *)s)->uuid, 16);
        p->sig = ((struct area_id *)s)->sig;
    }
    if (p->again) return 0;
    for (int i = 0; i < t->np; i++) {
        struct bs_part *a = &t->p[i];
        if (a->fs != ~0ull && a->fs > a->n) {
            ksnprintf(why, sizeof why, "partition %d is smaller than the %s in it: its files may lie in the free space", a->no, a->what);
            return why;
        }
    }
    int no[2], k = 0;
    for (int i = 1; i <= (int)t->nent && k < 2; i++) {
        int used = 0;
        for (int j = 0; j < t->np; j++) used |= t->p[j].no == i;
        if (!used) no[k++] = i;
    }
    if (k < 2) return "its partition table has no two free entries";
    uint64_t n, a = bs_gap(t, &n);
    if (n < AREA_SECTORS + least) {
        ksnprintf(why, sizeof why, "DeviOS needs %u GB of free space in one piece, the biggest is %u GB", (uint32_t)((AREA_SECTORS + least) / 1953125 + 1), (uint32_t)(n / 1953125));
        return why;
    }
    for (int i = 0; i < t->np; i++)
        if (t->p[i].fs == ~0ull && t->p[i].lba < a && (i + 1 == t->np || t->p[i + 1].lba > a)) {
            ksnprintf(why, sizeof why, "partition %d (%s) is right before the free space and does not say where it ends", t->p[i].no, t->p[i].what);
            return why;
        }
    p->area = a;
    p->area_no = no[0];
    p->root = a + AREA_SECTORS;
    p->root_n = (n - AREA_SECTORS > most ? most : n - AREA_SECTORS) / 2048 * 2048;
    p->root_no = no[1];
    p->left = n - AREA_SECTORS - p->root_n;
    return 0;
}

static void gpt_entry(uint8_t *e, const uint8_t *type, const uint8_t *uuid, uint64_t lba, uint64_t n, const char *name)
{
    memset(e, 0, 128);
    memcpy(e, type, 16);
    memcpy(e + 16, uuid, 16);
    put_le64(e + 32, lba);
    put_le64(e + 40, lba + n - 1);
    for (int i = 0; name[i]; i++) e[56 + 2 * i] = (uint8_t)name[i];
}

const char *bs_make(struct bs_table *t, struct bs_plan *p, const uint8_t rnd[52])
{
    if (p->again) return 0;
    memcpy(p->uuid, rnd, 16);
    p->sig = get_le32(rnd + 16) | 1;
    memcpy(t->new, t->old, (size_t)t->total * 512);
    if (!t->gpt) {
        for (int i = 0; i < 2; i++) {
            uint8_t *e = t->new + 446 + 16 * ((i ? p->root_no : p->area_no) - 1);
            memset(e, 0, 16);
            e[1] = e[5] = 0xFE; e[2] = e[3] = e[6] = e[7] = 0xFF;
            e[4] = i ? 0x83 : AREA_TYPE_MBR;
            put_le32(e + 8, (uint32_t)(i ? p->root : p->area));
            put_le32(e + 12, (uint32_t)(i ? p->root_n : AREA_SECTORS));
        }
        return 0;
    }
    for (int c = 0; c < 4; c += 2) {                    /* raw: the entries, the header, of the copy at the end and then of the one in front */
        uint8_t *e = t->new + (size_t)t->raw[c].at * 512, *h = t->new + (size_t)t->raw[c + 1].at * 512;
        if (t->gone) memset(e + 128 * (t->gone - 1), 0, 128);
        gpt_entry(e + 128 * (p->area_no - 1), t_area, rnd + 20, p->area, AREA_SECTORS, "DeviOS boot");
        gpt_entry(e + 128 * (p->root_no - 1), t_linux, rnd + 36, p->root, p->root_n, "DeviOS");
        put_le32(h + 88, crc32(e, t->nent * 128));
        put_le32(h + 16, 0);
        put_le32(h + 16, crc32(h, get_le32(h + 12)));
    }
    return 0;
}

static int put(struct bs_table *t, uint64_t lba, uint32_t n, const uint8_t *b)
{
    uint8_t *v = kmalloc((size_t)n * 512);
    if (!v) return -ENOMEM;
    int rc = t->rw(lba, n, (void *)b, 1);
    if (!rc) rc = t->rw(lba, n, v, 0);
    if (!rc && memcmp(v, b, (size_t)n * 512)) rc = -EIO;
    kmfree(v);
    return rc;
}

/* the new GPT of an erased drive, entries e (128 of 128 bytes) and disk GUID rnd[0..16): the copy at the end first, then the
 * one in front, then the protective MBR.  The drive's first sectors must be emptied before: until the last write there
 * is no table that counts */
static const char *gpt_whole(struct bs_table *t, uint64_t sectors, const uint8_t *e, const uint8_t rnd[16])
{
    static const uint8_t none[512];
    uint8_t h[512];
    for (int c = 0; c < 2; c++) {
        uint64_t me = c ? 1 : sectors - 1, at = c ? 2 : sectors - 33;
        memset(h, 0, 512);
        memcpy(h, "EFI PART", 8);
        put_le32(h + 8, 0x10000);
        put_le32(h + 12, 92);
        put_le64(h + 24, me);
        put_le64(h + 32, c ? sectors - 1 : 1);
        put_le64(h + 40, 34);
        put_le64(h + 48, sectors - 34);
        memcpy(h + 56, rnd, 16);
        put_le64(h + 72, at);
        put_le32(h + 80, 128);
        put_le32(h + 84, 128);
        put_le32(h + 88, crc32(e, 16384));
        put_le32(h + 16, crc32(h, 92));
        if (put(t, at, 32, e) || put(t, me, 1, h)) return "writing the partition table failed";
    }
    memcpy(h, none, 512);                               /* the protective MBR */
    h[446 + 2] = 2; h[446 + 4] = 0xEE; h[446 + 5] = h[446 + 6] = h[446 + 7] = 0xFF;
    put_le32(h + 454, 1);
    put_le32(h + 458, sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(sectors - 1));
    h[510] = 0x55; h[511] = 0xAA;
    return put(t, 0, 1, h) ? "writing the partition table failed" : 0;
}

/* a drive that is erased whole.  The GPT in front comes last of the two: before it the drive has no table that counts (its first
 * sectors are emptied first), so a cut leaves a drive with nothing on it, and never one with half of the system that was there */
const char *bs_fresh(bs_rw rw, uint64_t sectors, const uint8_t rnd[36])
{
    struct bs_table t;
    uint8_t *e = kzalloc(32 * 512), *z = kzalloc(2048 * 512);
    const char *why = e && z ? 0 : "out of memory";
    memset(&t, 0, sizeof t);
    t.rw = rw;
    if (sectors < 2048 + ESP_SECTORS + AREA_SECTORS + 4096) why = "the drive is too small";
    if (!why && (rw(0, 2048, z, 1) || rw(sectors - 33, 33, z, 1))) why = "the drive cannot be written";
    if (!why && fa_format(rw, 2048, ESP_SECTORS, get_le32(rnd + 32))) why = "formatting the EFI partition failed";
    if (!why) gpt_entry(e, t_esp, rnd + 16, 2048, ESP_SECTORS, "EFI system partition");
    if (!why) why = gpt_whole(&t, sectors, e, rnd);
    kmfree(e);
    kmfree(z);
    return why;
}

/* storage (user/sys/storage.c): a drive that is erased whole for data: a new GPT with one Linux file system partition from
 * 1 MiB to the last whole MiB (its first MiB emptied too, so no old file system shows through).  *lba and *n: where it lies */
const char *bs_fresh_data(bs_rw rw, uint64_t sectors, const uint8_t rnd[32], const char *name, uint64_t *lba, uint64_t *n)
{
    struct bs_table t;
    uint8_t *e = kzalloc(32 * 512), *z = kzalloc(2048 * 512);
    const char *why = e && z ? 0 : "out of memory";
    uint64_t end = sectors > 2048 + 34 ? (sectors - 34) / 2048 * 2048 : 0;
    memset(&t, 0, sizeof t);
    t.rw = rw;
    if (end < 4096 + 2048 * 64) why = "the drive is too small";                 /* at least 64 MiB of room */
    if (!why && (rw(0, 2048, z, 1) || rw(2048, 2048, z, 1) || rw(sectors - 33, 33, z, 1))) why = "the drive cannot be written";
    if (!why) gpt_entry(e, t_linux, rnd + 16, 2048, end - 2048, name);
    if (!why) why = gpt_whole(&t, sectors, e, rnd);
    if (!why) { *lba = 2048; *n = end - 2048; }
    kmfree(e);
    kmfree(z);
    return why;
}

static int identity(struct bs_table *t, struct bs_plan *p, uint32_t state, const uint8_t *root_uuid)
{
    uint8_t s[512];
    struct area_id *a = (struct area_id *)s;
    uint32_t sum = 0;
    memset(s, 0, 512);
    memcpy(a->magic, AREA_ID_MAGIC, 8);
    put_le32(s + 8, state);
    put_le32(s + 12, t->gpt ? AREA_DRIVE_GPT : AREA_DRIVE_MBR);
    memcpy(a->uuid, p->uuid, 16);
    memcpy(a->root_uuid, root_uuid, 16);
    memcpy(a->drive, t->id, 16);
    put_le64(s + 64, p->area);
    put_le64(s + 72, AREA_SECTORS);
    put_le32(s + 440, p->sig);
    s[510] = 0x55; s[511] = 0xAA;
    for (int i = 0; i < 512; i += 4) sum += get_le32(s + i);
    put_le32(s + 432, 0u - sum);
    return put(t, p->area, 1, s);
}

const char *bs_keep(struct bs_table *t, struct bs_plan *p)
{
    uint8_t *z = kzalloc(1u << 20);
    int rc = z ? 0 : -ENOMEM;
    for (uint32_t o = 0; !rc && o < AREA_SECTORS; o += 2048) {      /* free space so far: whatever was in it */
        uint32_t id = p->again && !o;           /* an identity that says "unfinished" stays: without it a later run would not know the partition */
        rc = t->rw(p->area + o + id, 2048 - id, z, 1);
    }
    if (!rc && !p->again) {
        memcpy(z, KEEP_MAGIC, 8);
        put_le32(z + 8, (uint32_t)t->nraw);
        put_le32(z + 12, t->total);
        for (int i = 0; i < t->nraw; i++) {
            put_le64(z + 16 + 16 * i, t->raw[i].lba);
            put_le32(z + 24 + 16 * i, t->raw[i].n);
            put_le32(z + 28 + 16 * i, t->raw[i].at);
        }
        put_le32(z + 508, crc32(z, 508));
        rc = put(t, p->area + AREA_KEEP + 1, t->total, t->old);
        if (!rc) rc = put(t, p->area + AREA_KEEP + 1 + t->total, t->total, t->new);
        if (!rc) rc = put(t, p->area + AREA_KEEP, 1, z);
    }
    kmfree(z);
    if (!rc) rc = identity(t, p, AREA_ST_WORK, zero16);
    return rc ? "writing into the free space failed" : 0;
}

const char *bs_write(struct bs_table *t)
{
    uint8_t *v = kmalloc(32 * 512);
    const char *why = v ? 0 : "out of memory";
    for (int i = 0; i < t->nraw && !why; i++)
        if (t->rw(t->raw[i].lba, t->raw[i].n, v, 0) || memcmp(v, t->old + (size_t)t->raw[i].at * 512, (size_t)t->raw[i].n * 512))
            why = "the partition table changed while this ran; it is left as it is";
    kmfree(v);
    if (why) return why;
    for (int i = 0; i < t->nraw; i++)
        if (put(t, t->raw[i].lba, t->raw[i].n, t->new + (size_t)t->raw[i].at * 512)) {
            const char *b = bs_back(t);
            return b ? b : "writing the partition table failed; the old one is back";
        }
    return 0;
}

const char *bs_back(struct bs_table *t)
{
    int bad = 0;
    for (int i = t->nraw - 1; i >= 0; i--) bad |= put(t, t->raw[i].lba, t->raw[i].n, t->old + (size_t)t->raw[i].at * 512);
    return bad ? "THE OLD PARTITION TABLE COULD NOT BE PUT BACK" : 0;
}

const char *bs_done(struct bs_table *t, struct bs_plan *p, const uint8_t root_uuid[16])
{
    return identity(t, p, AREA_ST_READY, root_uuid) ? "writing the boot partition's identity failed" : 0;
}

/* the kept tables in a boot partition at lba, against what the drive has now: 1 when the table is half the new one; t->old goes back */
static int cut_at(struct bs_table *t, uint64_t lba)
{
    uint8_t h[512], now[512];
    if (!lba || lba + AREA_SECTORS > t->sectors || t->rw(lba + AREA_KEEP, 1, h, 0) || memcmp(h, KEEP_MAGIC, 8) || crc32(h, 508) != get_le32(h + 508)) return 0;
    t->nraw = (int)get_le32(h + 8);
    t->total = get_le32(h + 12);
    if (t->nraw < 1 || t->nraw > 5 || t->total > 80) return 0;
    if (t->rw(lba + AREA_KEEP + 1, t->total, t->old, 0) || t->rw(lba + AREA_KEEP + 1 + t->total, t->total, t->new, 0)) return 0;
    int olds = 0, news = 0;
    for (int i = 0; i < t->nraw; i++) {
        t->raw[i].lba = get_le64(h + 16 + 16 * i);
        t->raw[i].n = get_le32(h + 24 + 16 * i);
        t->raw[i].at = get_le32(h + 28 + 16 * i);
        if (t->raw[i].at + t->raw[i].n > t->total) return 0;
        for (uint32_t k = 0; k < t->raw[i].n; k++) {
            const uint8_t *a = t->old + (size_t)(t->raw[i].at + k) * 512, *b = t->new + (size_t)(t->raw[i].at + k) * 512;
            if (t->rw(t->raw[i].lba + k, 1, now, 0)) return 0;
            int o = !memcmp(a, now, 512), n = !memcmp(b, now, 512);
            if (!o && !n) return 0;                     /* somebody else's */
            olds += o && !n;
            news += n && !o;
        }
    }
    return olds && news;
}

int bs_cut_off(struct bs_table *t, bs_rw rw, uint64_t sectors)
{
    /* either copy of the GPT names the boot partition when its new entries got there (an MBR is one sector: old or new) */
    uint8_t s[512], *e = kmalloc(16384);
    int rc = 0;
    memset(t, 0, sizeof *t);
    t->rw = rw;
    t->sectors = sectors;
    t->old = kzalloc(80 * 512);
    t->new = kzalloc(80 * 512);
    for (int c = 0; e && t->old && t->new && c < 2 && !rc; c++) {
        uint64_t at;
        if (rw(c ? sectors - 1 : 1, 1, s, 0) || memcmp(s, "EFI PART", 8)) continue;
        at = get_le64(s + 72);
        if (at < 2 || at + 32 > sectors || rw(at, 32, e, 0)) continue;
        for (int i = 0; i < 128 && !rc; i++)
            if (!memcmp(e + 128 * i, t_area, 16)) rc = cut_at(t, get_le64(e + 128 * i + 32));
    }
    kmfree(e);
    if (!rc) bs_free(t);
    return rc;
}
