/* mkfs_xfs.c -- quick XFS format (metadata only) with the host mkfs.xfs's
 * geometry for the feature set
 *   -m crc=1,finobt=1,rmapbt=0,reflink=0,inobtcount=1,bigtime=1
 *   -i sparse=0,nrext64=0,exchange=0 -n ftype=1,parent=0
 * 4 KiB blocks, 512-byte inodes; AG size/count as calc_default_ag_geometry
 * (single disk), the log as calculate_log_size (2048:1, at least 64 MiB, in
 * AG agcount/2 at block 5), AGFL blocks 5-8 (after the log in its AG),
 * root inode chunk in AG 0 at block 12 (inodes 96 root, 97 rbm, 98 rsum).
 * The log is zeroed by read-compare-write (zero chunks are skipped, so a
 * sparse image stays sparse); the primary superblock is written last.
 *
 * the formatter is not in the core.
 * One source, two builds:
 *   - ring 3 (-DMKFS_RING3): dv-install (user/install, the installer formats
 *     /dev/sdX1 with pwrite after INSTIO_ALLOW) and the mkfs.xfs / xfs_info
 *     programs (user/install/xfs_tools.c): mkfs_xfs_file() on an open block
 *     node (blk.c's nodes write through the write gate);
 * the
 *     kernel's mkfs_xfs(blk_dev *) for the "mkfs" self-test.
 * Nothing before ring 3 formats a disk (the auto-install is dv-install). */
#ifdef MKFS_RING3
#include "klib.h"
#include "clock.h"
#include "vfs.h"
#include "xfs_int.h"
#include "mkfs_xfs.h"
typedef struct mkfs_target mk_dev;
/* pread/pwrite may move less than asked (the Linux layer's own chunking): loop */
static int mk_rw(mk_dev *d, uint64_t lba, uint32_t n, void *b, int wr)
{
    size_t want = (size_t)n * 512, done = 0;
    while (done < want) {
        ssize_t r = wr ? vfs_pwrite(d->f, (const uint8_t *)b + done, want - done, lba * 512 + done)
                       : vfs_pread(d->f, (uint8_t *)b + done, want - done, lba * 512 + done);
        if (r < 0) return (int)r;
        if (r == 0) return -EIO;
        done += (size_t)r;
    }
    return 0;
}
static int mk_read(mk_dev *d, uint64_t lba, uint32_t n, void *b) { return mk_rw(d, lba, n, b, 0); }
static int mk_write(mk_dev *d, uint64_t lba, uint32_t n, const void *b) { return mk_rw(d, lba, n, (void *)b, 1); }
static int mk_flush(mk_dev *d) { int r = vfs_ioctl(d->f, MKFS_BLKFLSBUF, 0); return r == -ENOTTY ? 0 : r; }
static uint32_t mk_crc_tab[256];
static uint32_t mk_crc32c(uint32_t crc, const void *buf, size_t n)
{
    if (!mk_crc_tab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            mk_crc_tab[i] = c;
        }
    const uint8_t *p = buf;
    while (n--) crc = mk_crc_tab[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return crc;
}
static void mk_set_crc(void *buf, size_t n, size_t off)
{
    static const uint8_t z[4];
    uint32_t c = mk_crc32c(0xffffffffu, buf, off);
    c = mk_crc32c(c, z, 4);
    c = mk_crc32c(c, (const uint8_t *)buf + off + 4, n - off - 4);
    put_le32((uint8_t *)buf + off, ~c);
}
static void mk_rand(void *b, size_t n)
{
    int e;
    vfs_file *f = vfs_open("/dev/urandom", O_RDONLY, 0, &e);
    if (f) { vfs_read(f, b, n); vfs_close(f); }
    uint64_t t = clock_ns();                    /* stirred in: a uuid even without /dev/urandom */
    for (size_t i = 0; i < n; i++) { t = t * 6364136223846793005ull + 1442695040888963407ull; ((uint8_t *)b)[i] ^= (uint8_t)(t >> 56); }
}
static uint32_t mk_rand32(void) { uint32_t v; mk_rand(&v, 4); return v; }
/* an existing file system or boot sector on it (the -f check) */
static int mk_in_use(mk_dev *d)
{
    uint8_t b[1536];
    if (mk_read(d, 0, 3, b)) return 0;
    return get_be32(b) == XFS_SB_MAGIC || (b[510] == 0x55 && b[511] == 0xAA) || (b[1080] == 0x53 && b[1081] == 0xEF);
}
#define mk_yield() ((void)0)
#else
#include "xfs_int.h"
#include "clock.h"
typedef blk_dev mk_dev;
#define mk_read blk_read
#define mk_write blk_write
#define mk_flush blk_flush
#define mk_set_crc xfs_set_crc
#define mk_rand rng_bytes
#define mk_rand32 rng_u32
#define mk_yield task_yield
static int mk_in_use(mk_dev *d)
{
    char tmp[128];
    return xfs_probe(d, tmp, sizeof tmp) == 0 || vfs_probe_describe(d, tmp, sizeof tmp) == 0;
}
#endif

#define BS 4096u
#define SPB 8u
#define TB(n) ((uint64_t)(n) << (40 - 12))
#define GB(n) ((uint64_t)(n) << (30 - 12))
#define MB(n) ((uint64_t)(n) << (20 - 12))
#define AG_MAX_BLOCKS (1u << 28)
#define AG_MIN_BLOCKS 4096u
#define LOG_MIN_REAL 16384u                 /* 64 MiB */
#define LOG_MAX ((uint32_t)(((2ull << 30) - (10ull << 20)) / BS))

struct geo {
    uint64_t dblocks, logstart;
    uint32_t agsize, agcount, agblklog, logblocks, logagno, imax_pct;
};

static uint32_t log2_up(uint64_t v) { uint32_t l = 0; while ((1ull << l) < v) l++; return l; }

static int geometry(uint64_t sectors, struct geo *g)
{
    uint64_t db = sectors / SPB;
    if (db < MB(300)) return -ENOSPC;
    uint64_t blocks;
    if (db >= TB(4)) blocks = AG_MAX_BLOCKS;
    else if (db >= MB(128)) {
        blocks = db >> 2;
        if ((db & 3) && blocks < AG_MAX_BLOCKS) blocks++;
    } else return -ENOSPC;
    uint64_t agcount = db / blocks + (db % blocks != 0);
    if (db % blocks && db % blocks < AG_MIN_BLOCKS) { db = (agcount - 1) * blocks; agcount--; }
    g->dblocks = db;
    g->agsize = (uint32_t)blocks;
    g->agcount = (uint32_t)agcount;
    g->agblklog = log2_up(blocks);
    uint64_t lb = (db << 12) / 2048 >> 12;
    if (lb < LOG_MIN_REAL) lb = LOG_MIN_REAL;
    if (lb > LOG_MAX) lb = LOG_MAX;
    if (lb > g->agsize - 64) lb = g->agsize - 64;
    g->logblocks = (uint32_t)lb;
    g->logagno = g->agcount / 2;
    g->logstart = ((uint64_t)g->logagno << g->agblklog) | 5;
    g->imax_pct = db < TB(1) ? 25 : db < TB(50) ? 5 : 1;
    return 0;
}

static uint64_t agdaddr(const struct geo *g, uint32_t a, uint32_t agbno) { return ((uint64_t)a * g->agsize + agbno) * SPB; }
static uint32_t aglen(const struct geo *g, uint32_t a)
{
    return a == g->agcount - 1 ? (uint32_t)(g->dblocks - (uint64_t)a * g->agsize) : g->agsize;
}

static void sbt_hdr(const struct geo *g, const uint8_t *uuid, uint8_t *b, uint32_t magic, uint16_t n, uint32_t a, uint32_t agbno)
{
    memset(b, 0, BS);
    put_be32(b, magic);
    put_be16(b + 6, n);
    put_be32(b + 8, NULLAGBLOCK);
    put_be32(b + 12, NULLAGBLOCK);
    put_be64(b + 16, agdaddr(g, a, agbno));
    memcpy(b + 32, uuid, 16);
    put_be32(b + 48, a);
}

static void put_btime(uint8_t *r, int off, int64_t t) { put_be64(r + off, (uint64_t)(t + 2147483648ll) * 1000000000ull); }

static void inode_init(uint8_t *d, uint64_t ino, const uint8_t *uuid, uint16_t mode, int64_t now)
{
    memset(d, 0, 512);
    put_be16(d, XFS_DINODE_MAGIC);
    put_be16(d + 2, mode);
    d[4] = 3;
    put_be32(d + 92, mode ? 0 : mk_rand32());
    put_be32(d + 96, NULLAGINO);
    put_be64(d + 152, ino);
    memcpy(d + 160, uuid, 16);
    if (mode) {
        d[83] = DI_FMT_EXTENTS;
        put_be32(d + 16, 1);
        put_be64(d + 104, 2);
        put_be64(d + 120, DI_FLAG2_BIGTIME);
        put_btime(d, 32, now); put_btime(d, 40, now); put_btime(d, 48, now); put_btime(d, 144, now);
    }
}

static int mkfs_run(mk_dev *d, uint64_t sectors, const struct mkfs_opts *o)
{
    struct geo g;
    int rc = geometry(sectors, &g);
    if (rc) return rc;
    if (!o->force && mk_in_use(d)) return -EEXIST;
    uint8_t uuid[16];
    mk_rand(uuid, 16);
    uuid[6] = (uint8_t)((uuid[6] & 0x0f) | 0x40);
    uuid[8] = (uint8_t)((uuid[8] & 0x3f) | 0x80);
    uint8_t *b = kmalloc(1u << 20), *z = kzalloc(1u << 20);
    if (!b || !z) { kmfree(b); kmfree(z); return -ENOMEM; }
    int64_t now = clock_time();
    uint32_t total = g.logblocks / 256 + g.agcount + 2, done = 0;
    /* 1. the log: zero, 1 MiB at a time, writing only chunks that are not */
    uint64_t lda = agdaddr(&g, g.logagno, 5), lsec = (uint64_t)g.logblocks * SPB;
    for (uint64_t s = 0; s < lsec && !rc; s += 2048) {
        uint32_t n = lsec - s > 2048 ? 2048 : (uint32_t)(lsec - s);
        rc = mk_read(d, lda + s, n, b);
        if (!rc) {
            uint32_t k = 0;
            const uint64_t *w = (const uint64_t *)b;
            while (k < n * 64 && !w[k]) k++;
            if (k < n * 64) rc = mk_write(d, lda + s, n, z);
        }
        if ((s & ((1u << 20) - 1)) == 0) { done = (uint32_t)(s / 2048); if (o->progress) o->progress(done, total); mk_yield(); }
    }
    done = g.logblocks / 256;
    /* 2. the superblock (every AG gets a copy; the primary is written last) */
    uint8_t *sb = kzalloc(512);
    if (!sb) rc = -ENOMEM;
    uint64_t fdblocks = 0;
    uint32_t root_agbno = 12;
    if (!rc) {
        put_be32(sb, XFS_SB_MAGIC);
        put_be32(sb + 4, BS);
        put_be64(sb + 8, g.dblocks);
        memcpy(sb + 32, uuid, 16);
        put_be64(sb + 48, g.logstart);
        put_be64(sb + 56, (uint64_t)root_agbno << 3);
        put_be64(sb + 64, ((uint64_t)root_agbno << 3) + 1);
        put_be64(sb + 72, ((uint64_t)root_agbno << 3) + 2);
        put_be32(sb + 80, 1);
        put_be32(sb + 84, g.agsize);
        put_be32(sb + 88, g.agcount);
        put_be32(sb + 96, g.logblocks);
        put_be16(sb + 100, 0xb4a5);
        put_be16(sb + 102, 512);
        put_be16(sb + 104, 512);
        put_be16(sb + 106, 8);
        if (o->label) memcpy(sb + 108, o->label, strnlen(o->label, 12));
        sb[120] = 12; sb[121] = 9; sb[122] = 9; sb[123] = 3;
        sb[124] = (uint8_t)g.agblklog;
        sb[127] = (uint8_t)g.imax_pct;
        put_be64(sb + 128, 64);
        put_be64(sb + 136, 61);
        put_be32(sb + 180, 4);
        put_be32(sb + 196, 1);
        put_be32(sb + 200, 0x18a);
        put_be32(sb + 204, 0x18a);
        put_be32(sb + 212, RO_FINOBT | RO_INOBTCNT);
        put_be32(sb + 216, IN_FTYPE | IN_BIGTIME);
    }
    /* 3. each AG: headers, four empty btree roots (AG 0: the root chunk's records) */
    for (uint32_t a = 0; a < g.agcount && !rc; a++) {
        uint32_t L = aglen(&g, a), next = 5, fl0, nfr = 0, fs_[2][2];
        if (a == g.logagno) next += g.logblocks;
        fl0 = next;
        next += 4;
        if (a == 0) {
            uint32_t chunk = (next + 3) & ~3u;
            if (chunk > next) { fs_[nfr][0] = next; fs_[nfr][1] = chunk - next; nfr++; }
            root_agbno = chunk;
            next = chunk + 8;
        }
        fs_[nfr][0] = next; fs_[nfr][1] = L - next; nfr++;
        uint32_t freeblks = 0, longest = 0;
        for (uint32_t i = 0; i < nfr; i++) { freeblks += fs_[i][1]; if (fs_[i][1] > longest) longest = fs_[i][1]; }
        fdblocks += freeblks + 4;
        memset(b, 0, 5 * BS);
        /* sector 0: superblock (fixed up below), 1: AGF, 2: AGI, 3: AGFL */
        uint8_t *f = b + 512, *ag = b + 1024, *fl = b + 1536;
        put_be32(f, XFS_AGF_MAGIC); put_be32(f + 4, 1); put_be32(f + 8, a); put_be32(f + 12, L);
        put_be32(f + 16, 1); put_be32(f + 20, 2); put_be32(f + 28, 1); put_be32(f + 32, 1);
        put_be32(f + 40, 1); put_be32(f + 44, 4); put_be32(f + 48, 4);
        put_be32(f + 52, freeblks); put_be32(f + 56, longest);
        memcpy(f + 64, uuid, 16);
        mk_set_crc(f, 512, 216);
        put_be32(ag, XFS_AGI_MAGIC); put_be32(ag + 4, 1); put_be32(ag + 8, a); put_be32(ag + 12, L);
        put_be32(ag + 16, a ? 0 : 64); put_be32(ag + 20, 3); put_be32(ag + 24, 1);
        put_be32(ag + 28, a ? 0 : 61); put_be32(ag + 32, a ? NULLAGINO : root_agbno << 3); put_be32(ag + 36, NULLAGINO);
        for (int k = 0; k < 64; k++) put_be32(ag + 40 + k * 4, NULLAGINO);
        memcpy(ag + 296, uuid, 16);
        put_be32(ag + 328, 4); put_be32(ag + 332, 1); put_be32(ag + 336, 1); put_be32(ag + 340, 1);
        mk_set_crc(ag, 512, 312);
        put_be32(fl, XFS_AGFL_MAGIC); put_be32(fl + 4, a); memcpy(fl + 8, uuid, 16);
        for (uint32_t k = 0; k < (512 - 36) / 4; k++) put_be32(fl + 36 + k * 4, k >= 1 && k <= 4 ? fl0 + k - 1 : NULLAGBLOCK);
        mk_set_crc(fl, 512, 32);
        /* blocks 1-4 */
        uint8_t *bb = b + BS;
        sbt_hdr(&g, uuid, bb, XFS_ABTB_MAGIC, (uint16_t)nfr, a, 1);
        for (uint32_t i = 0; i < nfr; i++) { put_be32(bb + 56 + i * 8, fs_[i][0]); put_be32(bb + 60 + i * 8, fs_[i][1]); }
        mk_set_crc(bb, BS, 52);
        bb += BS;
        sbt_hdr(&g, uuid, bb, XFS_ABTC_MAGIC, (uint16_t)nfr, a, 2);
        uint32_t ord[2] = { 0, 1 };
        if (nfr == 2 && fs_[1][1] < fs_[0][1]) { ord[0] = 1; ord[1] = 0; }
        for (uint32_t i = 0; i < nfr; i++) { put_be32(bb + 56 + i * 8, fs_[ord[i]][0]); put_be32(bb + 60 + i * 8, fs_[ord[i]][1]); }
        mk_set_crc(bb, BS, 52);
        for (int t = 0; t < 2; t++) {
            bb += BS;
            sbt_hdr(&g, uuid, bb, t ? XFS_FIBT_MAGIC : XFS_IBT_MAGIC, a ? 0 : 1, a, 3 + (uint32_t)t);
            if (!a) { put_be32(bb + 56, root_agbno << 3); put_be32(bb + 60, 61); put_be64(bb + 64, 0xfffffffffffffff8ull); }
            mk_set_crc(bb, BS, 52);
        }
        /* the superblock copy (AG 0's waits until the end) */
        memcpy(b, sb, 512);
        put_be64(b + 144, 0);
        mk_set_crc(b, 512, 224);
        if (a == 0) memset(b, 0, 512);
        rc = mk_write(d, agdaddr(&g, a, 0), 5 * SPB, b);
        if (o->progress) o->progress(++done, total);
        mk_yield();
    }
    /* 4. the root inode chunk */
    if (!rc) {
        memset(b, 0, 8 * BS);
        for (uint32_t i = 0; i < 64; i++) {
            uint64_t ino = ((uint64_t)root_agbno << 3) + i;
            uint8_t *dn = b + i * 512;
            inode_init(dn, ino, uuid, i == 0 ? 040755 : i < 3 ? 0100000 : 0, now);
            if (i == 0) {
                dn[5] = DI_FMT_LOCAL;
                put_be32(dn + 16, 2);
                put_be64(dn + 56, 6);
                put_be32(dn + DI_CORE + 2, (uint32_t)ino);
            } else if (i < 3) {
                dn[5] = DI_FMT_EXTENTS;
                put_be32(dn + 92, mk_rand32());
                if (i == 1) put_be16(dn + 90, 0x0004);          /* NEWRTBM */
            }
            mk_set_crc(dn, 512, 100);
        }
        rc = mk_write(d, agdaddr(&g, 0, root_agbno), 8 * SPB, b);
    }
    /* 5. the log: one unmount record at block 0, as mkfs.xfs writes it */
    if (!rc) {
        memset(b, 0, 1024);
        put_be32(b, 0xFEEDBABEu); put_be32(b + 4, 1); put_be32(b + 8, 2); put_be32(b + 12, 512);
        put_be64(b + 16, 1ull << 32); put_be64(b + 24, 1ull << 32);
        put_be32(b + 36, 0xffffffffu); put_be32(b + 40, 1); put_be32(b + 44, 0xb0c0d0d0u);
        put_be32(b + 300, 1); memcpy(b + 304, uuid, 16); put_be32(b + 320, 0x8000);
        put_be32(b + 512, 1); put_be32(b + 516, 8); b[520] = 0xaa; b[521] = 0x20;
        b[524] = 0x6e; b[525] = 0x55;
        rc = mk_write(d, lda, 2, b);
    }
    /* 6. the primary superblock, with the counters */
    if (!rc) {
        put_be64(sb + 144, fdblocks);
        mk_set_crc(sb, 512, 224);
        rc = mk_write(d, 0, 1, sb);
    }
    if (!rc) rc = mk_flush(d);
    if (o->progress) o->progress(total, total);
    kmfree(sb);
    kmfree(b);
    kmfree(z);
    return rc;
}

#ifdef MKFS_RING3
int mkfs_xfs_file(struct mkfs_target *t, const struct mkfs_opts *o)
{
    return mkfs_run(t, t->sectors, o);
}
#else
int mkfs_xfs(blk_dev *d, const struct mkfs_opts *o)
{
    return mkfs_run(d, d->sectors, o);
}
#endif
