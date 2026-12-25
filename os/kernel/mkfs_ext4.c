/* mkfs_ext4.c -- quick ext4 format (metadata only), ring 3 only
 * (dv-install, mkfs.ext4; mkfs_xfs.c is its sister).
 *
 * What it makes is what
 *   mke2fs -t ext4 -O ^resize_inode,^orphan_file,^metadata_csum_seed
 * makes (e2fsprogs 1.47): 4 KiB blocks, 256-byte inodes, one inode per 16 KiB,
 * 64bit, metadata_csum, flex_bg with 16 groups, extents, dir_index, a journal.
 * Different on purpose:
 *   - the journal is at most 256 MiB, and it is always zeroed (read first:
 *     chunks that are zero already are skipped, so a sparse image stays
 *     sparse): an old journal in its place can never be taken for ours
 *   - every block and inode bitmap is written (no *_UNINIT groups); the inode
 *     tables are not zeroed, bg_itable_unused says they were never used
 *   - 1% of the blocks are reserved for root, at most 1 GiB, not 5%
 *   - no GDT blocks are reserved (DeviOS's partition never grows)
 * Block 0 is zeroed first and the primary superblock is written last, so a
 * format that ended half-way is not a file system. */
#include "klib.h"
#include "clock.h"
#include "vfs.h"
#include "mkfs_ext4.h"

typedef struct mkfs_target mk_dev;

#define BS    4096u
#define BPG   32768u                /* blocks in a group */
#define IPG   8192u                 /* inodes in a group */
#define ISZ   256u
#define ITB   (IPG * ISZ / BS)      /* 512 blocks of inode table in a group */
#define DSZ   64u                   /* a group descriptor */
#define FLEX  16u
#define JMAX  65536u                /* 256 MiB */
#define DATA0 5u                    /* the root directory's block, lost+found's four */
#define JEXT  4u                    /* extents that fit into the journal's inode */

#define BLK(n) ((uint64_t)(n))

struct geo {
    uint64_t blocks;
    uint32_t groups, gdt;           /* gdt: blocks of group descriptors */
    uint32_t jlen, nj, jl[JEXT];
    uint64_t js[JEXT];
    uint32_t seed;                  /* crc32c(~0, uuid) */
};

/* pread/pwrite may move less than asked (the Linux layer's own chunking): loop */
static int mk_rw(mk_dev *d, uint64_t blk, uint32_t n, void *b, int wr)
{
    size_t want = (size_t)n * BS, done = 0;
    while (done < want) {
        ssize_t r = wr ? vfs_pwrite(d->f, (const uint8_t *)b + done, want - done, blk * BS + done)
                       : vfs_pread(d->f, (uint8_t *)b + done, want - done, blk * BS + done);
        if (r < 0) return (int)r;
        if (r == 0) return -EIO;
        done += (size_t)r;
    }
    return 0;
}
static int mk_flush(mk_dev *d) { int r = vfs_ioctl(d->f, MKFS_BLKFLSBUF, 0); return r == -ENOTTY ? 0 : r; }

static uint32_t crc_tab[256];
static uint32_t crc32c(uint32_t crc, const void *buf, size_t n)
{
    if (!crc_tab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            crc_tab[i] = c;
        }
    const uint8_t *p = buf;
    while (n--) crc = crc_tab[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return crc;
}

static void mk_uuid(uint8_t *u)
{
    int e;
    vfs_file *f = vfs_open("/dev/urandom", O_RDONLY, 0, &e);
    if (f) { vfs_read(f, u, 16); vfs_close(f); }
    uint64_t t = clock_ns();                    /* stirred in: a uuid even without /dev/urandom */
    for (int i = 0; i < 16; i++) { t = t * 6364136223846793005ull + 1442695040888963407ull; u[i] ^= (uint8_t)(t >> 56); }
    u[6] = (uint8_t)((u[6] & 0x0f) | 0x40);
    u[8] = (uint8_t)((u[8] & 0x3f) | 0x80);
}

const char *drive_fs_name(const uint8_t *b)
{
    if (!memcmp(b, "XFSB", 4)) return "xfs";
    return b[1080] == 0x53 && b[1081] == 0xEF && (get_le32(b + 1024 + 0x60) & 0x40) ? "ext4" : 0;    /* extents */
}

/* ------------------------------------------------------------- the layout
 * Everything used in a group lies at its start: the superblock's copy and the
 * descriptors (groups 0, 1 and the powers of 3, 5 and 7), then, in the first
 * group of 16, the block bitmaps, the inode bitmaps and the inode tables of
 * the 16; in group 0 the first directories' blocks after that. */
static int is_pow(uint32_t g, uint32_t p) { while (g > 1 && g % p == 0) g /= p; return g == 1; }
static int has_super(uint32_t g) { return g <= 1 || is_pow(g, 3) || is_pow(g, 5) || is_pow(g, 7); }
static uint32_t in_flex(const struct geo *g, uint32_t grp)      /* groups in grp's sixteen */
{
    uint32_t f = grp - grp % FLEX;
    return g->groups - f < FLEX ? g->groups - f : FLEX;
}
static uint32_t meta_start(const struct geo *g, uint32_t grp) { return has_super(grp) ? 1 + g->gdt : 0; }
static uint32_t used_at_start(const struct geo *g, uint32_t grp)
{
    uint32_t u = meta_start(g, grp);
    if (grp % FLEX == 0) u += in_flex(g, grp) * (2 + ITB);
    if (grp == 0) u += DATA0;
    return u;
}
static uint32_t group_len(const struct geo *g, uint32_t grp)
{
    return grp == g->groups - 1 ? (uint32_t)(g->blocks - BLK(grp) * BPG) : BPG;
}
static uint64_t bbm_at(const struct geo *g, uint32_t grp)
{
    uint32_t f = grp - grp % FLEX;
    return BLK(f) * BPG + meta_start(g, f) + (grp - f);
}
static uint64_t ibm_at(const struct geo *g, uint32_t grp) { return bbm_at(g, grp) + in_flex(g, grp); }
static uint64_t itb_at(const struct geo *g, uint32_t grp)
{
    uint32_t f = grp - grp % FLEX;
    return BLK(f) * BPG + meta_start(g, f) + 2 * in_flex(g, grp) + (uint64_t)(grp - f) * ITB;
}
static uint64_t data_at(const struct geo *g) { return used_at_start(g, 0) - DATA0; }

static int geometry(uint64_t sectors, struct geo *g)
{
    memset(g, 0, sizeof *g);
    g->blocks = sectors / 8;
    if (g->blocks < 32768) return -ENOSPC;                  /* 128 MiB */
    if (g->blocks > 0xffffffffull) g->blocks = 0xffffffffull;   /* 16 TiB: more needs an inode per 32 KiB */
    for (;;) {
        g->groups = (uint32_t)((g->blocks + BPG - 1) / BPG);
        g->gdt = (g->groups * DSZ + BS - 1) / BS;
        uint32_t last = g->groups - 1;
        if (group_len(g, last) >= used_at_start(g, last) + 64 || !last) break;
        g->blocks = BLK(last) * BPG;                        /* the last group has no room for what belongs in it */
    }
    /* mke2fs's sizes, up to 256 MiB */
    uint64_t b = g->blocks;
    g->jlen = b < 262144 ? 4096 : b < 524288 ? 8192 : b < 4194304 ? 16384 : b < 8388608 ? 32768 : JMAX;
    /* in the middle of the drive, over as many groups as it needs; earlier when the end is near */
    for (uint32_t at = g->groups / 2; ; at--) {
        uint32_t left = g->jlen;
        g->nj = 0;
        for (uint32_t k = at; left && k < g->groups && g->nj < JEXT; k++) {
            uint32_t u = used_at_start(g, k), room = group_len(g, k) - u;
            uint32_t n = room < left ? room : left;
            uint32_t p = g->nj;
            if (p && g->js[p - 1] + g->jl[p - 1] == BLK(k) * BPG + u && g->jl[p - 1] + n <= 32768) g->jl[p - 1] += n;
            else { g->js[p] = BLK(k) * BPG + u; g->jl[p] = n; g->nj++; }
            left -= n;
        }
        if (!left) return 0;
        if (!at) return -ENOSPC;
    }
}

/* the journal's blocks in group grp: [*from, *from + n) */
static uint32_t journal_in(const struct geo *g, uint32_t grp, uint32_t *from)
{
    uint64_t a = BLK(grp) * BPG, e = a + BPG;
    uint32_t n = 0;
    *from = 0;
    for (uint32_t i = 0; i < g->nj; i++) {
        uint64_t s = g->js[i], t = s + g->jl[i];
        if (t <= a || s >= e) continue;
        if (s < a) s = a;
        if (t > e) t = e;
        if (!n) *from = (uint32_t)(s - a);
        n += (uint32_t)(t - s);
    }
    return n;
}

/* ------------------------------------------------------------- the pieces */
static void bits_set(uint8_t *b, uint32_t from, uint32_t n)
{
    for (; n && (from & 7); n--, from++) b[from >> 3] |= (uint8_t)(1u << (from & 7));
    memset(b + (from >> 3), 0xff, n >> 3);
    from += n & ~7u;
    for (n &= 7; n; n--, from++) b[from >> 3] |= (uint8_t)(1u << (from & 7));
}

struct ext { uint32_t lblk, len; uint64_t at; };

static void inode_put(const struct geo *g, uint8_t *tab, uint32_t ino, uint16_t mode, uint16_t links, uint64_t size,
                      const struct ext *x, uint32_t nx, uint32_t now)
{
    uint8_t *p = tab + (size_t)(ino - 1) * ISZ;
    uint32_t blocks = 0;
    memset(p, 0, ISZ);
    put_le16(p, mode);
    put_le32(p + 4, (uint32_t)size);
    put_le32(p + 8, now);
    put_le32(p + 12, now);
    put_le32(p + 16, now);
    put_le16(p + 26, links);
    put_le32(p + 32, 0x80000);                  /* extents */
    uint8_t *e = p + 40;
    put_le16(e, 0xF30A);
    put_le16(e + 2, (uint16_t)nx);
    put_le16(e + 4, 4);
    for (uint32_t i = 0; i < nx; i++) {
        uint8_t *r = e + 12 + i * 12;
        put_le32(r, x[i].lblk);
        put_le16(r + 4, (uint16_t)x[i].len);
        put_le16(r + 6, (uint16_t)(x[i].at >> 32));
        put_le32(r + 8, (uint32_t)x[i].at);
        blocks += x[i].len;
    }
    put_le32(p + 28, blocks * 8);
    put_le32(p + 108, (uint32_t)(size >> 32));
    put_le16(p + 128, 32);
    put_le32(p + 144, now);
    uint8_t n4[4], z4[4];
    memset(z4, 0, 4);
    put_le32(n4, ino);
    uint32_t c = crc32c(crc32c(g->seed, n4, 4), z4, 4);
    c = crc32c(c, p, ISZ);                      /* its own two halves are still zero */
    put_le16(p + 124, (uint16_t)c);
    put_le16(p + 130, (uint16_t)(c >> 16));
}

static uint32_t dirent_put(uint8_t *b, uint32_t off, uint32_t ino, uint32_t rec, const char *name)
{
    uint32_t l = (uint32_t)strlen(name);
    put_le32(b + off, ino);
    put_le16(b + off + 4, (uint16_t)rec);
    b[off + 6] = (uint8_t)l;
    b[off + 7] = 2;                             /* a directory */
    memcpy(b + off + 8, name, l);
    return off + rec;
}
/* a directory block's checksum in its last 12 bytes */
static void dir_tail(const struct geo *g, uint8_t *b, uint32_t ino)
{
    uint8_t n4[4], z4[4];
    memset(z4, 0, 4);
    put_le32(n4, ino);
    put_le16(b + BS - 8, 12);
    b[BS - 5] = 0xDE;
    put_le32(b + BS - 4, crc32c(crc32c(crc32c(g->seed, n4, 4), z4, 4), b, BS - 12));
}

static void desc_put(const struct geo *g, uint8_t *d, uint32_t grp, uint32_t freeb, uint32_t freei, uint32_t dirs,
                     uint32_t unused, uint32_t bcrc, uint32_t icrc)
{
    uint64_t v[3];
    v[0] = bbm_at(g, grp); v[1] = ibm_at(g, grp); v[2] = itb_at(g, grp);
    memset(d, 0, DSZ);
    for (int i = 0; i < 3; i++) { put_le32(d + i * 4, (uint32_t)v[i]); put_le32(d + 32 + i * 4, (uint32_t)(v[i] >> 32)); }
    put_le16(d + 12, (uint16_t)freeb);
    put_le16(d + 14, (uint16_t)freei);
    put_le16(d + 16, (uint16_t)dirs);
    put_le16(d + 24, (uint16_t)bcrc);
    put_le16(d + 26, (uint16_t)icrc);
    put_le16(d + 28, (uint16_t)unused);
    put_le16(d + 56, (uint16_t)(bcrc >> 16));
    put_le16(d + 58, (uint16_t)(icrc >> 16));
    uint8_t n4[4];
    put_le32(n4, grp);
    put_le16(d + 30, (uint16_t)crc32c(crc32c(g->seed, n4, 4), d, DSZ));
}

static void super_put(const struct geo *g, uint8_t *s, const uint8_t *uuid, const uint8_t *hash, const char *label,
                      uint64_t freeb, uint32_t now, const uint8_t *jino, uint32_t grp)
{
    uint64_t resv = g->blocks / 100;
    if (resv > 262144) resv = 262144;
    memset(s, 0, 1024);
    put_le32(s, g->groups * IPG);
    put_le32(s + 4, (uint32_t)g->blocks);
    put_le32(s + 8, (uint32_t)resv);
    put_le32(s + 12, (uint32_t)freeb);
    put_le32(s + 16, g->groups * IPG - 11);
    put_le32(s + 24, 2);                        /* 1024 << 2 */
    put_le32(s + 28, 2);
    put_le32(s + 32, BPG);
    put_le32(s + 36, BPG);
    put_le32(s + 40, IPG);
    put_le32(s + 48, now);                      /* last written */
    put_le16(s + 54, 0xffff);                   /* never "checked too long ago" */
    put_le16(s + 56, 0xEF53);
    put_le16(s + 58, 1);                        /* clean */
    put_le16(s + 60, 1);                        /* an error: go on */
    put_le32(s + 64, now);                      /* last checked */
    put_le32(s + 76, 1);                        /* revision */
    put_le32(s + 84, 11);
    put_le16(s + 88, ISZ);
    put_le16(s + 90, (uint16_t)grp);
    put_le32(s + 92, 0x2C);                     /* has_journal ext_attr dir_index */
    put_le32(s + 96, 0x2C2);                    /* filetype extent 64bit flex_bg */
    put_le32(s + 100, 0x46B);                   /* sparse_super large_file huge_file dir_nlink extra_isize metadata_csum */
    memcpy(s + 104, uuid, 16);
    if (label) memcpy(s + 120, label, strnlen(label, 16));
    put_le32(s + 224, 8);                       /* the journal's inode */
    memcpy(s + 236, hash, 16);
    s[252] = 1;                                 /* half_md4 */
    s[253] = 1;                                 /* s_jnl_blocks holds the journal inode's map */
    put_le16(s + 254, DSZ);
    put_le32(s + 256, 0x0C);                    /* user_xattr acl */
    put_le32(s + 264, now);                     /* made */
    memcpy(s + 268, jino + 40, 60);
    put_le32(s + 332, get_le32(jino + 4));
    put_le16(s + 348, 32);
    put_le16(s + 350, 32);
    put_le32(s + 352, 1);                       /* names hashed as signed bytes */
    s[372] = 4;                                 /* 2^4 groups in a flex group */
    s[373] = 1;                                 /* crc32c */
    put_le32(s + 1020, crc32c(0xffffffffu, s, 1020));
}

/* ---------------------------------------------------------------- the format */
int mkfs_ext4_file(struct mkfs_target *t, const struct mkfs_opts *o)
{
    struct geo g;
    int rc = geometry(t->sectors, &g);
    if (rc) return rc;
    uint8_t *b = kmalloc(1u << 20), *z = kzalloc(1u << 20), *gd = kzalloc((size_t)g.gdt * BS), *it = kzalloc(BS);
    if (!b || !z || !gd || !it) { rc = -ENOMEM; goto out; }
    if (!o->force) {
        if ((rc = mk_rw(t, 0, 1, b, 0))) goto out;
        if (!memcmp(b, "XFSB", 4) || (b[510] == 0x55 && b[511] == 0xAA) || (b[1080] == 0x53 && b[1081] == 0xEF)) { rc = -EEXIST; goto out; }
    }
    uint8_t uuid[16], hash[16];
    memset(uuid, 0, 16);
    memset(hash, 0, 16);
    mk_uuid(uuid);
    mk_uuid(hash);
    g.seed = crc32c(0xffffffffu, uuid, 16);
    uint32_t now = (uint32_t)clock_time(), total = g.jlen / 256 + g.groups / FLEX + 2, done = 0;
    uint64_t freeb = 0;

    /* 1. not a file system from here to the end */
    if ((rc = mk_rw(t, 0, 1, z, 1))) goto out;

    /* 2. the journal: zeros, 1 MiB at a time, writing only what is not; then its superblock (big-endian) */
    for (uint32_t i = 0; i < g.nj; i++)
        for (uint32_t s = 0; s < g.jl[i]; s += 256) {
            uint32_t n = g.jl[i] - s < 256 ? g.jl[i] - s : 256, k = 0;
            if ((rc = mk_rw(t, g.js[i] + s, n, b, 0))) goto out;
            const uint64_t *w = (const uint64_t *)b;
            while (k < n * 512 && !w[k]) k++;
            if (k < n * 512 && (rc = mk_rw(t, g.js[i] + s, n, z, 1))) goto out;
            if (o->progress && (++done & 15) == 0) o->progress(done, total);
        }
    memset(b, 0, BS);
    put_be32(b, 0xC03B3998u);
    put_be32(b + 4, 4);                         /* a superblock of version 2 */
    put_be32(b + 12, BS);
    put_be32(b + 16, g.jlen);
    put_be32(b + 20, 1);                        /* the log's first block */
    put_be32(b + 24, 1);                        /* the first sequence number; s_start 0: empty */
    memcpy(b + 48, uuid, 16);
    put_be32(b + 64, 1);
    if ((rc = mk_rw(t, g.js[0], 1, b, 1))) goto out;

    /* 3. the bitmaps and the descriptors, a flex group at a time (block bitmaps, then inode bitmaps: one write) */
    for (uint32_t f = 0; f < g.groups; f += FLEX) {
        uint32_t nf = in_flex(&g, f);
        memset(b, 0, (size_t)nf * 2 * BS);
        for (uint32_t k = 0; k < nf; k++) {
            uint32_t grp = f + k, len = group_len(&g, grp), u = used_at_start(&g, grp), jf, jn = journal_in(&g, grp, &jf);
            uint8_t *bb = b + (size_t)k * BS, *ib = b + (size_t)(nf + k) * BS;
            uint32_t usedi = grp ? 0 : 11;
            bits_set(bb, 0, u);
            bits_set(bb, jf, jn);
            if (len < BPG) bits_set(bb, len, BPG - len);
            bits_set(ib, 0, usedi);
            bits_set(ib, IPG, BS * 8 - IPG);
            freeb += len - u - jn;
            desc_put(&g, gd + (size_t)grp * DSZ, grp, len - u - jn, IPG - usedi, grp ? 0 : 2, IPG - usedi,
                     crc32c(g.seed, bb, BPG / 8), crc32c(g.seed, ib, IPG / 8));
        }
        if ((rc = mk_rw(t, bbm_at(&g, f), nf * 2, b, 1))) goto out;
        if (o->progress) o->progress(++done, total);
    }

    /* 4. the first inodes (1 to 16 share a block), the root directory, lost+found */
    {
        struct ext x[JEXT];
        uint32_t l = 0;
        for (uint32_t i = 0; i < g.nj; i++) { x[i].lblk = l; x[i].len = g.jl[i]; x[i].at = g.js[i]; l += g.jl[i]; }
        inode_put(&g, it, 8, 0100600, 1, (uint64_t)g.jlen * BS, x, g.nj, now);
        x[0].lblk = 0; x[0].len = 1; x[0].at = data_at(&g);
        inode_put(&g, it, 2, 040755, 3, BS, x, 1, now);
        x[0].len = DATA0 - 1; x[0].at = data_at(&g) + 1;
        inode_put(&g, it, 11, 040700, 2, (DATA0 - 1) * BS, x, 1, now);
        /* the reserved ones that nothing uses are zeros with a checksum, as mke2fs leaves them */
        for (uint32_t i = 1; i <= 10; i++)
            if (i != 2 && i != 8) {
                uint8_t n4[4], z4[4];
                memset(z4, 0, 4);
                put_le32(n4, i);
                uint32_t c = crc32c(crc32c(crc32c(g.seed, n4, 4), z4, 4), it + (i - 1) * ISZ, ISZ);
                put_le16(it + (i - 1) * ISZ + 124, (uint16_t)c);
            }
        if ((rc = mk_rw(t, itb_at(&g, 0), 1, it, 1))) goto out;
        memset(b, 0, DATA0 * BS);
        uint32_t off = dirent_put(b, 0, 2, 12, ".");
        off = dirent_put(b, off, 2, 12, "..");
        dirent_put(b, off, 11, BS - 12 - off, "lost+found");
        dir_tail(&g, b, 2);
        off = dirent_put(b + BS, 0, 11, 12, ".");
        dirent_put(b + BS, off, 2, BS - 12 - off, "..");
        dir_tail(&g, b + BS, 11);
        for (uint32_t i = 2; i < DATA0; i++) {
            put_le16(b + i * BS + 4, BS - 12);
            dir_tail(&g, b + i * BS, 11);
        }
        if ((rc = mk_rw(t, data_at(&g), DATA0, b, 1))) goto out;
    }

    /* 5. the descriptors and the copies of both, then, when all of that is on the drive, the superblock itself */
    for (uint32_t grp = g.groups - 1; ; grp--) {
        if (!has_super(grp)) continue;
        if (!grp && (rc = mk_flush(t))) goto out;
        memset(b, 0, BS);
        super_put(&g, b + (grp ? 0 : 1024), uuid, hash, o->label, freeb, now, it + 7 * ISZ, grp);
        if ((rc = mk_rw(t, BLK(grp) * BPG + 1, g.gdt, gd, 1))) goto out;
        if (!grp && (rc = mk_flush(t))) goto out;
        if ((rc = mk_rw(t, BLK(grp) * BPG, 1, b, 1))) goto out;
        if (!grp) break;
    }
    rc = mk_flush(t);
    if (o->progress) o->progress(total, total);
out:
    kmfree(it);
    kmfree(gd);
    kmfree(z);
    kmfree(b);
    return rc;
}
