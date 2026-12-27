/* imgmap.h -- DeviOS's root in an image file on another system's NTFS drive (image-root).
 *
 * The computer belongs to Windows: one NVMe drive with its EFI partition, C: (NTFS) and its recovery.  DeviOS lives in ONE
 * FILE on C:, for example C:\devios\devios.img, fully written (no holes, no compression), and THE MAP says which sectors of the drive
 * hold that file, in order.  The map is made from Linux on the same computer (tools/imgroot/imgmap.c, which reads the same
 * NTFS records as the code below and compares them with the file system's own FIEMAP answer) and lies beside devios.efi on
 * the EFI partition: EFI/DeviOS/devios.map.
 *
 * Seen through the map the file is a drive of its own: a GPT with DeviOS's boot partition and its ext4 root, as the
 * installer makes it on a whole NVMe drive (docs/nvme-root.md).  devios.efi starts it, nvme.ko shows it as /dev/nvme0img1;
 * every read and write of that device goes to the map's sectors and NOWHERE else, and the drive itself becomes read-only
 * for the rest of DeviOS (nvme_img.c).
 *
 * THE MAP IS CHECKED AGAINST THE DRIVE AT EVERY START, by devios.efi before it writes anything and by nvme.ko before the
 * device exists (imgmap_check): the GPT (its checksums, the disk GUID, the NTFS partition's own GUID, place and type), the
 * NTFS boot sector (serial number, cluster size), the file's MFT record (in use, the sequence number, its name, not
 * compressed, encrypted or sparse, written to its end) and every one of its runs against the map's, and Windows' log
 * ($LogFile: emptied, or clean).  Anything else: DeviOS does not start from the file and says why.  A file that Windows
 * moved (defragmenting) is found this way: a new map from Linux, nothing else is lost.
 *
 * Kept to what devios.efi (gcc, no libc), the kernel's add-ons (the OS's own compiler) and PC programs all take: no
 * library calls, no tables of pointers (devios.efi may hold no addresses), plain loops. */
#ifndef IMGMAP_H
#define IMGMAP_H
#include <stdint.h>
#include <stddef.h>

#define IMGMAP_MAGIC     "DVIMGMAP"
#define IMGMAP_VERSION   1u
#define IMGMAP_MAX_RUNS  8192u                  /* 128 KiB of runs */
#define IMGMAP_MAX_BYTES (512u + 16u * IMGMAP_MAX_RUNS)
#ifndef IMGMAP_MIN_SECTORS
#define IMGMAP_MIN_SECTORS (4u << 21)           /* 4 GiB (tests make it smaller) */
#endif
#define IMGMAP_MODEL     "DeviOS image"         /* the device's model (blk.h); its serial: "img-" and 16 hex digits of the map's UUID */
#define IMGMAP_BUF       20480u                 /* the scratch memory imgmap_check wants */
#define KNOWS_IMG        "is the image file DeviOS started from"     /* nvme_img.c says it; bootslot.c refuses an nvme.ko without it */

struct imgmap_head {
    char     magic[8];                          /* +0 IMGMAP_MAGIC */
    uint32_t version, nruns;                    /* +8 */
    uint32_t crc, cluster_bytes;                /* +16 CRC-32 of the whole map (head and runs) with this field 0; NTFS's cluster */
    uint64_t sectors;                           /* +24 the file's size in 512-byte sectors */
    uint8_t  uuid[16];                          /* +32 the map's own, random */
    uint8_t  disk_guid[16];                     /* +48 the GPT's disk GUID */
    uint8_t  part_guid[16];                     /* +64 the NTFS partition's own GUID (the entry's second one) */
    uint64_t part_lba, part_sectors;            /* +80 where it lies */
    uint64_t ntfs_serial;                       /* +96 the volume's serial number (boot sector +0x48) */
    uint64_t mft_record;                        /* +104 the file's MFT record */
    uint16_t mft_seq, name_len;                 /* +112 its sequence number; its name's length in UTF-16 units */
    uint32_t zero0;                             /* +116 */
    uint16_t name[64];                          /* +120 the name as in its $FILE_NAME: "devios.img" */
    uint64_t made;                              /* +248 when the map was made, UNIX seconds (only said) */
    uint8_t  zero[256];                         /* +256 */
} __attribute__((packed));
struct imgmap_run { uint64_t lba, sectors; };   /* behind the head, in the file's order: drive sectors */
_Static_assert(sizeof(struct imgmap_head) == 512, "the map's head is one sector");

/* what devios.efi hands over: BI_IMAGE in the boot-info block's flags (bootinfo.h's list goes on here, so the core's
 * header stays as it is), and this block, behind struct area_info.  The map itself lies in memory that the E820 block
 * calls reserved, below 4 GiB */
#define BI_IMAGE        0x40u
#define IMG_INFO_ADDR   0x05C0
#define IMG_INFO_MAGIC  0x4D495644u             /* "DVIM" */
#define IMG_F_START     1u                      /* this start came from the image (else: from memory, the map was only checked: the installer's) */
struct img_info {
    uint32_t magic, bytes;                      /* IMG_INFO_MAGIC, sizeof (struct img_info) */
    uint64_t map_addr;                          /* physical */
    uint32_t map_len, flags;                    /* IMG_F_* */
};

/* ------------------------------------------------------------------ small things */
static inline uint16_t im_u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t im_u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t im_u64(const uint8_t *p) { return im_u32(p) | (uint64_t)im_u32(p + 4) << 32; }
static inline int im_same(const void *a, const void *b, uint32_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (uint32_t i = 0; i < n; i++) if (x[i] != y[i]) return 0;
    return 1;
}
/* the CRC-32 of the GPT and of zip (bootx_crc's), without a table */
static inline uint32_t imgmap_crc(uint32_t c, const void *buf, uint64_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    c = ~c;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
static inline uint32_t imgmap_sum(const void *map, uint64_t len)       /* the map's CRC, its own field taken as 0 */
{
    static const uint8_t zero4[4] = { 0, 0, 0, 0 };
    uint32_t c = imgmap_crc(0, map, 16);
    c = imgmap_crc(c, zero4, 4);
    return imgmap_crc(c, (const uint8_t *)map + 20, len - 20);
}
static inline const struct imgmap_run *imgmap_runs(const void *map) { return (const struct imgmap_run *)((const uint8_t *)map + 512); }

/* what is wrong with the map itself, or 0 */
static inline const char *imgmap_bad(const void *map, uint64_t len)
{
    const struct imgmap_head *m = (const struct imgmap_head *)map;
    const struct imgmap_run *r = imgmap_runs(map);
    uint64_t sum = 0, spc;
    if (len < 512 + 16 || !im_same(m->magic, IMGMAP_MAGIC, 8)) return "it is not a map of DeviOS's";
    if (m->version != IMGMAP_VERSION) return "it is a map of another version";
    if (!m->nruns || m->nruns > IMGMAP_MAX_RUNS || len != 512 + 16ull * m->nruns) return "its length does not fit its pieces";
    if (imgmap_sum(map, len) != m->crc) return "it is damaged (its checksum)";
    if (m->cluster_bytes < 512 || m->cluster_bytes > 65536 || (m->cluster_bytes & (m->cluster_bytes - 1))) return "its cluster size cannot be right";
    spc = m->cluster_bytes / 512;
    if (m->sectors < IMGMAP_MIN_SECTORS || m->sectors % spc) return "its size cannot be right";
    if (!m->name_len || m->name_len > 64 || !m->part_lba || m->part_sectors < m->sectors) return "it is damaged (its head)";
    for (uint32_t i = 0; i < m->nruns; i++) {
        uint64_t at = r[i].lba - m->part_lba;
        if (!r[i].sectors || r[i].lba < m->part_lba || at >= m->part_sectors || r[i].sectors > m->part_sectors - at) return "a piece of it lies outside the NTFS partition";
        if (at % spc || r[i].sectors % spc) return "a piece of it does not begin or end at a cluster";
        sum += r[i].sectors;
        if (sum > m->sectors) return "its pieces are more than its size";
    }
    if (sum != m->sectors) return "its pieces do not add up to its size";
    for (uint32_t i = 1; i < m->nruns; i++)
        for (uint32_t k = 0; k < i; k++)
            if (r[i].lba < r[k].lba + r[k].sectors && r[k].lba < r[i].lba + r[i].sectors) return "two of its pieces overlap";
    return 0;
}

/* the drive's sector for sector v of the file: 0, *lba and *left (sectors of the same piece from there on); -1 past its end */
static inline int imgmap_at(const void *map, uint64_t v, uint64_t *lba, uint64_t *left)
{
    const struct imgmap_head *m = (const struct imgmap_head *)map;
    const struct imgmap_run *r = imgmap_runs(map);
    for (uint32_t i = 0; i < m->nruns; i++) {
        if (v < r[i].sectors) { *lba = r[i].lba + v; *left = r[i].sectors - v; return 0; }
        v -= r[i].sectors;
    }
    return -1;
}

/* ------------------------------------------------------------------ the drive and its NTFS
 * rd: n 512-byte sectors of the WHOLE drive from lba into buf; 0, or not.  Only reads: nothing here writes. */
typedef int (*imgmap_rd)(void *ctx, uint64_t lba, uint32_t n, void *buf);

struct imgmap_seen {                            /* what the check found besides its answer */
    uint32_t pieces;                            /* the file's runs in NTFS */
    uint32_t dirty;                             /* the volume carries the dirty mark (Linux's ntfs3 leaves it while mounted): only said */
    uint32_t log;                               /* $LogFile: 0 emptied or clean, 1 not clean, 2 not judged (not asked) */
    uint32_t list;                              /* the file's runs are spread over several MFT records (an attribute list) */
};

#define IM_MFT_RUNS 64
struct im_job {                                 /* lies in the caller's scratch memory, behind the records */
    imgmap_rd rd;
    void *ctx;
    uint8_t *rec_a, *rec_b, *page;              /* 4 KiB each */
    uint64_t part, spc, cluster, rec, total;    /* the volume: its first sector, sectors in a cluster, bytes in a cluster and a record, its sectors */
    uint32_t nmft;
    uint64_t mft_vcn[IM_MFT_RUNS], mft_lcn[IM_MFT_RUNS], mft_len[IM_MFT_RUNS];
    /* the file's runs: compared with a map, or (make) written into one */
    struct imgmap_run *out;
    uint32_t n, i, cap, make, pieces;
    uint64_t off, done, want, vcn;
};
_Static_assert(sizeof(struct im_job) <= IMGMAP_BUF - 16384, "the scratch memory holds the job behind the GPT's entries");

/* "FILE" or "RSTR" with its update sequence put back: 0, or -1 */
static inline int im_fixup(uint8_t *p, uint32_t size, const char *magic)
{
    uint32_t uo = im_u16(p + 4), uc = im_u16(p + 6);
    if (!im_same(p, magic, 4) || uc != size / 512 + 1 || (uo & 1) || uo + 2 * uc > 512) return -1;
    for (uint32_t i = 1; i < uc; i++) {
        uint8_t *e = p + i * 512 - 2;
        if (e[0] != p[uo] || e[1] != p[uo + 1]) return -1;     /* a torn write */
        e[0] = p[uo + 2 * i];
        e[1] = p[uo + 2 * i + 1];
    }
    return 0;
}
/* byte at of the MFT: the drive's sector, 0 when the MFT's runs do not reach it */
static inline uint64_t im_mft_lba(struct im_job *j, uint64_t at)
{
    uint64_t vcn = at / j->cluster, in = at % j->cluster;
    for (uint32_t i = 0; i < j->nmft; i++)
        if (vcn >= j->mft_vcn[i] && vcn - j->mft_vcn[i] < j->mft_len[i]) return j->part + (j->mft_lcn[i] + vcn - j->mft_vcn[i]) * j->spc + in / 512;
    return 0;
}
/* MFT record no into p, fixed up: 0 or why not */
static inline const char *im_record(struct im_job *j, uint64_t no, uint8_t *p)
{
    for (uint32_t s = 0; s < j->rec / 512; s++) {
        uint64_t lba = im_mft_lba(j, no * j->rec + s * 512);
        if (!lba) return "the MFT does not reach the file's record";
        if (j->rd(j->ctx, lba, 1, p + s * 512)) return "the drive cannot be read";
    }
    return im_fixup(p, (uint32_t)j->rec, "FILE") ? "an MFT record of it is damaged" : 0;
}
/* the next attribute of record p from *at (0: the first): its offset, or 0 at the end; -1 damaged */
static inline int64_t im_attr(struct im_job *j, const uint8_t *p, uint32_t *at)
{
    uint32_t used = im_u32(p + 0x18), a = *at ? *at : im_u16(p + 0x14);
    if (*at) a += im_u32(p + *at + 4);
    if (used > j->rec || a + 8 > used) return -1;
    if (im_u32(p + a) == 0xFFFFFFFFu) return 0;
    uint32_t len = im_u32(p + a + 4);
    if (len < 24 || len > used - a || (len & 7)) return -1;
    *at = a;
    return a;
}
/* runs of the non-resident attribute at a of record p: each to take(); 0 or why not */
static inline const char *im_take(struct im_job *j, uint64_t lcn, uint64_t len);
static inline const char *im_runs(struct im_job *j, const uint8_t *p, uint32_t a, int file)
{
    uint32_t len = im_u32(p + a + 4), at = a + im_u16(p + a + 0x20);
    uint64_t vcn = im_u64(p + a + 0x10), last = im_u64(p + a + 0x18);
    int64_t lcn = 0;
    if (p[a + 8] != 1 || at >= a + len) return "a list of runs is damaged";
    while (at < a + len && p[at]) {
        uint32_t ls = p[at] & 15u, os = p[at] >> 4;
        uint64_t rl = 0;
        int64_t d = 0;
        at++;
        if (!ls || ls > 8 || os > 8 || at + ls + os > a + len) return "a list of runs is damaged";
        for (uint32_t i = 0; i < ls; i++) rl |= (uint64_t)p[at + i] << (8 * i);
        at += ls;
        if (!os) return "the file has holes (it is sparse)";
        for (uint32_t i = 0; i < os; i++) d |= (int64_t)((uint64_t)p[at + i] << (8 * i));
        if (os < 8 && (p[at + os - 1] & 0x80)) d -= (int64_t)1 << (8 * os);
        at += os;
        lcn += d;
        if (!rl || lcn < 0) return "a list of runs is damaged";
        if (!file) {
            if (j->nmft == IM_MFT_RUNS) return "the MFT is in too many pieces";
            j->mft_vcn[j->nmft] = vcn; j->mft_lcn[j->nmft] = (uint64_t)lcn; j->mft_len[j->nmft] = rl; j->nmft++;
        } else {
            const char *w = im_take(j, (uint64_t)lcn, rl);
            if (w) return w;
        }
        vcn += rl;
    }
    if (vcn != last + 1) return "a list of runs does not add up";
    if (file) j->vcn = vcn;
    return 0;
}
/* one run of the file: compared with the map's pieces, or added to the map that is being made */
static inline const char *im_take(struct im_job *j, uint64_t lcn, uint64_t len)
{
    uint64_t lba, n;
    if (lcn >= j->total / j->spc || len > j->total / j->spc - lcn) return "a piece of the file lies outside its NTFS volume";
    lba = j->part + lcn * j->spc;
    n = len * j->spc;
    j->pieces++;
    if (j->make) {
        if (n > j->want - j->done) n = j->want - j->done;
        if (!n) return 0;
        if (j->n && j->out[j->n - 1].lba + j->out[j->n - 1].sectors == lba) j->out[j->n - 1].sectors += n;
        else if (j->n == j->cap) return "the file is in more pieces than a map holds";
        else { j->out[j->n].lba = lba; j->out[j->n].sectors = n; j->n++; }
        j->done += n;
        return 0;
    }
    while (n && j->done < j->want) {
        if (j->i >= j->n) return "the file has more pieces than its map";
        const struct imgmap_run *r = &j->out[j->i];
        uint64_t k = r->sectors - j->off;
        if (k > n) k = n;
        if (k > j->want - j->done) k = j->want - j->done;
        if (lba != r->lba + j->off) return "the file is not where its map says (Windows moved it? make a new map)";
        lba += k; n -= k; j->off += k; j->done += k;
        if (j->off == r->sectors) { j->i++; j->off = 0; }
    }
    return 0;
}
/* the unnamed $DATA of record p whose runs begin at vcn: its offset, or 0 */
static inline uint32_t im_data(struct im_job *j, const uint8_t *p, uint64_t vcn)
{
    uint32_t at = 0;
    int64_t a;
    while ((a = im_attr(j, p, &at)) > 0)
        if (im_u32(p + a) == 0x80 && !p[a + 9] && p[a + 8] == 1 && im_u64(p + a + 0x10) == vcn) return (uint32_t)a;
    return 0;
}
/* the file's sizes and flags, from its first $DATA: 0 or why not */
static inline const char *im_sizes(struct im_job *j, const uint8_t *p, uint32_t a)
{
    uint64_t alloc = im_u64(p + a + 0x28), size = im_u64(p + a + 0x30), init = im_u64(p + a + 0x38);
    uint16_t fl = im_u16(p + a + 0x0C);
    if (fl & 0x00FF) return "the file is compressed";
    if (fl & 0x4000) return "the file is encrypted";
    if (fl & 0x8000) return "the file is sparse";
    if (im_u16(p + a + 0x22)) return "the file is compressed";
    if (size % j->cluster || alloc < size) return "the file's size is not a whole number of clusters";
    if (init != size) return "the file was not written to its end (prepare.sh writes it whole)";
    if (j->make) j->want = size / 512;
    else if (size / 512 != j->want) return "the file has another size than its map";
    return 0;
}

/* $LogFile (record 2): 0 emptied or clean, 1 not clean (as ntfs.ko's nt_check_state) */
static inline int im_log(struct im_job *j)
{
    uint8_t *p = j->page;
    uint64_t best = 0;
    int seen = 0, clean = 1;
    uint32_t a;
    if (im_record(j, 2, j->rec_b) || !(a = im_data(j, j->rec_b, 0))) return 1;
    /* the log's first 8 KiB: its two restart pages, through its own runs (kept where the MFT's were not needed any more) */
    uint32_t len = im_u32(j->rec_b + a + 4), at = a + im_u16(j->rec_b + a + 0x20);
    uint64_t lcn0 = 0, run0 = 0;
    {
        const uint8_t *q = j->rec_b;
        uint32_t ls = q[at] & 15u, os = q[at] >> 4;
        if (!q[at] || !ls || ls > 8 || !os || os > 8 || at + 1 + ls + os > a + len) return 1;
        for (uint32_t i = 0; i < ls; i++) run0 |= (uint64_t)q[at + 1 + i] << (8 * i);
        for (uint32_t i = 0; i < os; i++) lcn0 |= (uint64_t)q[at + 1 + ls + i] << (8 * i);
        if (q[at + ls + os] & 0x80) return 1;
    }
    if (run0 * j->cluster < 8192 || lcn0 >= j->total / j->spc) return 1;       /* the first run holds both pages (it always does) */
    for (uint32_t pg = 0; pg < 2; pg++) {
        uint64_t lba = j->part + lcn0 * j->spc + pg * 8;
        if (j->rd(j->ctx, lba, 8, p)) return 1;
        uint32_t k = 0;
        while (k < 512 && p[k] == 0xFF) k++;
        if (k == 512) continue;                                             /* emptied (ntfs-3g, ntfs3, ntfs.ko) */
        if (!im_same(p, "RSTR", 4) || im_u32(p + 16) != 4096 || im_fixup(p, 4096, "RSTR")) return 1;   /* "CHKD" and the like, other page sizes: not ours to judge */
        uint32_t ro = im_u16(p + 24);
        if (ro + 16 > 4096) return 1;
        uint64_t lsn = im_u64(p + ro);
        int c = im_u16(p + ro + 12) == 0xFFFF || (im_u16(p + ro + 14) & 2);
        if (!seen || lsn >= best) { best = lsn; clean = c; }
        seen++;
    }
    return !clean;
}

/* The file's records: the base one and, with an attribute list, the others, in the order of their runs; every run to im_take.
 * The base record is in j->rec_a.  0 or why not */
static inline const char *im_file(struct im_job *j, uint64_t no, struct imgmap_seen *seen)
{
    const uint8_t *p = j->rec_a;
    uint32_t at = 0, list = 0;
    int64_t a;
    const char *w;
    while ((a = im_attr(j, p, &at)) > 0) if (im_u32(p + a) == 0x20) list = (uint32_t)a;
    if (a < 0) return "the file's MFT record is damaged";
    if (!list) {
        uint32_t d = im_data(j, p, 0);
        at = 0;
        int n = 0;
        while ((a = im_attr(j, p, &at)) > 0) n += im_u32(p + a) == 0x80 && !p[a + 9];
        if (n != 1) return n ? "the file's data is in pieces this does not know" : "the file has no data";
        if (!d) return "the file's data lies in its MFT record (it is tiny)";
        if ((w = im_sizes(j, p, d)) || (w = im_runs(j, p, d, 1))) return w;
        return 0;
    }
    seen->list = 1;
    if (p[list + 8]) return "the file is in too many pieces (its list of parts does not fit its MFT record)";
    uint32_t vl = im_u32(p + list + 0x10), vo = im_u16(p + list + 0x14), first = 1;
    if (vo + vl > im_u32(p + list + 4)) return "the file's MFT record is damaged";
    const uint8_t *v = p + list + vo;
    j->vcn = 0;
    for (uint32_t q = 0; q + 0x1A <= vl; ) {
        uint32_t el = im_u16(v + q + 4);
        if (el < 0x1A || q + el > vl) return "the file's list of parts is damaged";
        if (im_u32(v + q) == 0x80 && !v[q + 6]) {
            uint64_t svcn = im_u64(v + q + 8), ref = im_u64(v + q + 0x10), r = ref & 0xFFFFFFFFFFFFull;
            const uint8_t *x = p;
            if (svcn != j->vcn) return "the file's list of parts is not in order";
            if (r != no) {
                if ((w = im_record(j, r, j->rec_b))) return w;
                x = j->rec_b;
                if (!(im_u16(x + 0x16) & 1) || im_u16(x + 0x10) != (uint16_t)(ref >> 48) || (im_u64(x + 0x20) & 0xFFFFFFFFFFFFull) != no)
                    return "a part of the file's record is not the file's";
            }
            uint32_t d = im_data(j, x, svcn);
            if (!d) return "a part of the file's data is missing";
            if (first && (w = im_sizes(j, x, d))) return w;
            first = 0;
            if ((w = im_runs(j, x, d, 1))) return w;
        } else if (im_u32(v + q) > 0x80) break;
        q += el;
    }
    return first ? "the file has no data" : 0;
}

/* The volume and the file's base record: shared by the check and by imgmap.c's making of a map.  no: the file's record.
 * Leaves j->rec_a with the record; *seq its sequence number; name/name_len (may be 0) its long name.  0 or why not */
static inline const char *im_volume(struct im_job *j, const struct imgmap_head *m, uint64_t part_lba, uint64_t part_sectors, uint64_t *serial,
                                    uint64_t no, uint16_t *seq, uint16_t *name, uint16_t *name_len, int start, struct imgmap_seen *seen)
{
    uint8_t *p = j->rec_a;
    const char *w;
    if (j->rd(j->ctx, part_lba, 1, p)) return "the drive cannot be read";
    if (!im_same(p + 3, "NTFS    ", 8) || p[510] != 0x55 || p[511] != 0xAA) return "its partition holds no NTFS any more (BitLocker?)";
    if (im_u16(p + 11) != 512) return "its NTFS has sectors that are not 512 bytes";
    uint32_t v = p[13], c = p[0x40];
    j->spc = v <= 0x80 ? v : (v < 0xF8 ? 0 : 1u << (256 - v));
    if (!j->spc || j->spc > 128) return "its NTFS has a cluster size this does not know";
    j->cluster = j->spc * 512;
    j->part = part_lba;
    j->total = im_u64(p + 0x28);
    j->rec = c < 0x80 ? c * j->cluster : (c >= 0xF4 ? 1u << (256 - c) : 0);
    if (j->rec != 1024 && j->rec != 2048 && j->rec != 4096) return "its NTFS has MFT records of a size this does not know";
    if (!j->total || j->total > part_sectors) return "its NTFS is bigger than its partition";
    *serial = im_u64(p + 0x48);
    if (m && (*serial != m->ntfs_serial || j->cluster != m->cluster_bytes)) return "its NTFS is another one (another serial number)";
    uint64_t mft = im_u64(p + 0x30);
    if (mft >= j->total / j->spc) return "its NTFS is damaged (the MFT's place)";
    /* $MFT's own runs, from record 0 at its place */
    j->nmft = 1; j->mft_vcn[0] = 0; j->mft_lcn[0] = mft; j->mft_len[0] = (j->rec + j->cluster - 1) / j->cluster;
    if ((w = im_record(j, 0, p))) return w;
    uint32_t d = im_data(j, p, 0);
    if (!d) return "its NTFS is damaged (the MFT's data)";
    j->nmft = 0;
    if ((w = im_runs(j, p, d, 0))) return w;
    if (start) {
        seen->log = (uint32_t)im_log(j);
        if (!im_record(j, 3, j->rec_b)) {                                    /* $Volume: $VOLUME_INFORMATION's flags */
            uint32_t at = 0;
            int64_t a;
            while ((a = im_attr(j, j->rec_b, &at)) > 0)
                if (im_u32(j->rec_b + a) == 0x70 && !j->rec_b[a + 8] && im_u16(j->rec_b + a + 0x14) + 12u <= im_u32(j->rec_b + a + 4))
                    seen->dirty = im_u16(j->rec_b + a + im_u16(j->rec_b + a + 0x14) + 0x0A) & 1;
        }
        if (seen->log == 1) return "Windows did not shut down cleanly (its log on C: is not empty): start Windows and shut it down";
    }
    if ((w = im_record(j, no, p))) return w;
    uint16_t fl = im_u16(p + 0x16);
    if (!(fl & 1)) return "the file's MFT record is not in use any more (the file was deleted?)";
    if (fl & 2) return "the file's MFT record is a folder's";
    if (im_u64(p + 0x20)) return "the file's MFT record is not a base record";
    *seq = im_u16(p + 0x10);
    if (m && *seq != m->mft_seq) return "the file's MFT record belongs to another file now";
    /* its names: the map's has to be one of them */
    uint32_t at = 0, best = 4, found = 0;
    int64_t a;
    while ((a = im_attr(j, p, &at)) > 0) {
        if (im_u32(p + a) != 0x30 || p[a + 8]) continue;
        uint32_t vo = im_u16(p + a + 0x14), vl = im_u32(p + a + 0x10);
        const uint8_t *fn = p + a + vo;
        if (vo + vl > im_u32(p + a + 4) || vl < 0x42 || 0x42u + 2u * fn[0x40] > vl) return "the file's MFT record is damaged";
        uint32_t nl = fn[0x40], ns = fn[0x41];
        if (m && nl == m->name_len) {
            uint32_t k = 0;
            while (k < nl && im_u16(fn + 0x42 + 2 * k) == m->name[k]) k++;
            found |= k == nl;
        }
        uint32_t rank = ns == 1 || ns == 3 ? 0 : ns == 0 ? 1 : 2;                /* Win32, then POSIX, then DOS */
        if (name && rank < best && nl <= 64) {
            best = rank;
            *name_len = (uint16_t)nl;
            for (uint32_t k = 0; k < nl; k++) name[k] = im_u16(fn + 0x42 + 2 * k);
        }
    }
    if (a < 0) return "the file's MFT record is damaged";
    if (m && !found) return "the file's MFT record has another name now";
    return 0;
}

/* the GPT: the disk GUID into disk_guid (or compared with want), the NTFS partition found by its own GUID (want) or by its first
 * sector (part_lba, making a map): 0 or why not */
static inline const char *im_gpt(struct im_job *j, uint8_t *buf, const uint8_t *want_disk, const uint8_t *want_part, uint64_t *part_lba,
                                 uint64_t *part_sectors, uint8_t *disk_guid, uint8_t *part_guid)
{
    static const uint8_t basic[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
    static const uint8_t none[16] = { 0 };
    if (j->rd(j->ctx, 1, 1, buf)) return "the drive cannot be read";
    if (!im_same(buf, "EFI PART", 8)) return "the drive has no GPT";
    uint32_t hl = im_u32(buf + 12), hc = im_u32(buf + 16), n = im_u32(buf + 80), es = im_u32(buf + 84), ec = im_u32(buf + 88);
    uint64_t at = im_u64(buf + 72);
    buf[16] = buf[17] = buf[18] = buf[19] = 0;
    if (hl < 92 || hl > 512 || imgmap_crc(0, buf, hl) != hc || im_u64(buf + 24) != 1) return "the drive's GPT is damaged";
    if (want_disk && !im_same(buf + 56, want_disk, 16)) return "it was made for another drive";
    for (int i = 0; i < 16; i++) disk_guid[i] = buf[56 + i];
    if (es != 128 || !n || n > 128 || at < 2) return "the drive's GPT has a form this does not read";
    if (j->rd(j->ctx, at, (n * 128 + 511) / 512, buf) || imgmap_crc(0, buf, n * 128) != ec) return "the drive's GPT is damaged";
    uint32_t found = 0, it = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = buf + 128 * i;
        if (im_same(e, none, 16)) continue;
        if (want_part ? im_same(e + 16, want_part, 16) : im_u64(e + 32) == *part_lba) { found++; it = i; }
    }
    if (found != 1) return found ? "two partitions of the drive have the NTFS partition's GUID" : "the NTFS partition is not on the drive any more";
    const uint8_t *e = buf + 128 * it;
    uint64_t first = im_u64(e + 32), last = im_u64(e + 40);
    if (!im_same(e, basic, 16)) return "the partition is not of Windows' type (basic data)";
    if (last < first) return "the drive's GPT is damaged";
    if (want_part && (first != *part_lba || last - first + 1 != *part_sectors)) return "the NTFS partition moved or changed its size";
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *f = buf + 128 * i;
        if (i == it || im_same(f, none, 16)) continue;
        if (im_u64(f + 32) <= last && first <= im_u64(f + 40)) return "another partition overlaps the NTFS partition";
    }
    *part_lba = first;
    *part_sectors = last - first + 1;
    for (int i = 0; i < 16; i++) part_guid[i] = e[16 + i];
    return 0;
}

/* the job in the scratch memory buf (IMGMAP_BUF bytes), behind its first 16 KiB: the GPT's entries, later three records */
static inline struct im_job *im_job_in(uint8_t *buf, imgmap_rd rd, void *ctx)
{
    struct im_job *j = (struct im_job *)(buf + 16384);
    uint8_t *z = (uint8_t *)j;
    for (uint32_t i = 0; i < sizeof *j; i++) z[i] = 0;
    j->rd = rd; j->ctx = ctx;
    j->rec_a = buf; j->rec_b = buf + 4096; j->page = buf + 8192;
    return j;
}

/* IS THE MAP STILL TRUE?  map: one that imgmap_bad found whole.  start: this is a start from it (Windows' log has to be clean).
 * 0: every one of its pieces is the file's, in order, and the file is all of them; else why not.  Reads only. */
static inline const char *imgmap_check(const void *map, imgmap_rd rd, void *ctx, uint8_t *buf, int start, struct imgmap_seen *seen)
{
    const struct imgmap_head *m = (const struct imgmap_head *)map;
    struct im_job *j = im_job_in(buf, rd, ctx);
    uint64_t lba = m->part_lba, n = m->part_sectors, serial;
    uint8_t g1[16], g2[16];
    uint16_t seq;
    const char *w;
    seen->pieces = seen->dirty = seen->list = 0;
    seen->log = 2;
    if ((w = im_gpt(j, buf, m->disk_guid, m->part_guid, &lba, &n, g1, g2))) return w;
    if ((w = im_volume(j, m, lba, n, &serial, m->mft_record, &seq, 0, 0, start, seen))) return w;
    j->out = (struct imgmap_run *)(uintptr_t)imgmap_runs(map);
    j->n = m->nruns;
    j->want = m->sectors;
    if ((w = im_file(j, m->mft_record, seen))) return w;
    seen->pieces = j->pieces;
    if (j->done != j->want || j->i != j->n) return "the file is shorter than its map";
    return 0;
}

/* MAKING A MAP (imgmap.c, on Linux): the file with MFT record no on the NTFS partition that begins at part_lba.  map: IMGMAP_MAX_BYTES,
 * the head's uuid and made filled in by the caller.  0 and *len, or why not */
static inline const char *imgmap_make(void *map, uint64_t *len, uint64_t part_lba, uint64_t no, imgmap_rd rd, void *ctx, uint8_t *buf)
{
    struct imgmap_head *m = (struct imgmap_head *)map;
    struct im_job *j = im_job_in(buf, rd, ctx);
    struct imgmap_seen seen;
    uint64_t n = 0;
    const char *w;
    if ((w = im_gpt(j, buf, 0, 0, &part_lba, &n, m->disk_guid, m->part_guid))) return w;
    m->part_lba = part_lba;
    m->part_sectors = n;
    seen.pieces = seen.dirty = seen.list = 0;
    seen.log = 2;
    uint64_t serial = 0;
    uint16_t seq = 0, name[64], nl = 0;
    if ((w = im_volume(j, 0, part_lba, n, &serial, no, &seq, name, &nl, 0, &seen))) return w;
    if (!nl) return "the file's MFT record has no name";
    m->ntfs_serial = serial;
    m->mft_seq = seq;
    m->name_len = nl;
    for (uint32_t i = 0; i < nl; i++) m->name[i] = name[i];
    m->cluster_bytes = (uint32_t)j->cluster;
    m->mft_record = no;
    j->make = 1;
    j->out = (struct imgmap_run *)((uint8_t *)map + 512);
    j->cap = IMGMAP_MAX_RUNS;
    if ((w = im_file(j, no, &seen))) return w;
    if (j->done != j->want) return "the file's runs are shorter than the file";
    for (int i = 0; i < 8; i++) m->magic[i] = IMGMAP_MAGIC[i];
    m->version = IMGMAP_VERSION;
    m->nruns = j->n;
    m->sectors = j->want;
    *len = 512 + 16ull * j->n;
    m->crc = imgmap_sum(map, *len);
    return imgmap_bad(map, *len);
}
#endif
