/* to_ext4.c -- /usr/bin/drive-to-ext4: an XFS drive becomes an ext4 one where it is.  The files' bytes stay in
 * their places; only what says where they are is made anew.
 *
 *   drive-to-ext4 look  DEV        can it be done?  Writes nothing.
 *   drive-to-ext4 build DEV        everything of the new file system is written, into blocks that XFS has free.  The drive is XFS as
 *                                  before (stopped here, or by a power cut, nothing has happened)
 *   drive-to-ext4 turn  DEV        `build`, reads all of it back, and then one write of one 4 KiB block makes it ext4
 *   drive-to-ext4 back  DEV        that block as it was: XFS again.  Only as long as nothing wrote to the ext4
 * DEV: the partition, or a file on a PC (the tests).  Nobody may write to the drive meanwhile: Recovery holds that back
 * (rec_move.c: "dv-recovery next ext4"), and after `turn` it lets e2fsck look, compares every file, and goes `back` when anything
 * is not right.  `turn` and `build` do not start on a drive that is mounted for writing.
 * `look` and `turn` also say where NOTE lies, "note FIRST BLOCK COUNT": Recovery writes there how it went, whichever file system the drive ends with.
 *
 * THE ORDER, and why no step can lose a file:
 *   1. read: the free space (each group's by-block tree), then every folder and file from the root.  What it does not know
 *      (attributes, shared blocks, a journal that is not empty ...) ends it here
 *   2. the new file system is planned in memory: group descriptors, bitmaps, inode tables, folders, extent trees, journal.  All
 *      go into blocks XFS has free.  ext4 wants its superblock in block 0, its first descriptors in block 1 (meta_bg: the others
 *      at the start of every 64th group, copied into the next and the last of the 64).  Is one of those XFS's:
 *        a file's data          the file has to move first: `look` names it (copy it, rename the copy over it)
 *        never-written space, /swapfile   what lies there means nothing: that one block of the file goes elsewhere
 *        an inode, a tree, the log        it cannot be done on this drive
 *   3. they are written, flushed, read back and compared
 *   4. block 1 is a piece of the tree of group 0's free space.  It moves into a block of the group's reserve (AGFL), through the
 *      journal DeviOS keeps in the log (make_room): still a sound XFS, one block belongs to nobody.  Now block 1 is written
 *   5. block 0: the ext4 superblock at 1024, behind it (2048) what XFS had there.  One write.  `back` is one write too */
#include "klib.h"
#include "clock.h"
#include "vfs.h"
#include "mkfs_ext4.h"
#ifndef TO_EXT4_HOST
#include "debug.h"
#include "dvsys.h"
#endif

#define BS   4096u
#define BPG  32768u
#define DPB  64u                    /* descriptors in a block: a meta group's groups */
#define NONE 0xffffffffffffffffull
#define SWAPFILE "/swapfile"

struct ext { uint32_t lblk, len; uint64_t at; int unw; };       /* unw: never written, reads as zeros */
struct ent { uint32_t node, next; uint8_t nlen; char name[]; };  /* a name in a folder; next: offset in ents, 0 none */
struct node {
    uint64_t xino, size;
    int64_t t[3];                   /* accessed, changed, inode changed: ns */
    uint32_t uid, gid, links, dev, parent, ino, told;
    uint32_t x0, nx;                /* extents: x[x0 .. x0+nx) */
    uint32_t first, last;           /* a folder's names */
    uint32_t nsub, ntree;           /* folders in it; blocks of its extent tree */
    uint16_t mode;
    char *link;                     /* a symbolic link's target */
};
static vfs_file *F;
static uint64_t B;                  /* blocks */
static uint32_t agsize, agcount, agblklog, xincompat;
static uint64_t rootino, logstart, logblocks;
static uint8_t xuuid[16], xsb[BS];
static uint8_t *xfree, *used;       /* a bit a block: free in XFS; taken in the ext4 */
static struct node *nd;
static uint32_t nn, ncap;
static struct ext *X;
static uint32_t xn, xcap;
static char *ents;
static uint32_t el, ecap;
static uint32_t *hash, hmask;
static char why[300];
static int moves;                   /* files that have to move first */

static void say(const char *f, ...);
#ifdef TO_EXT4_HOST
#include <stdarg.h>
static void say(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); fflush(stdout); }
#else
static void say(const char *f, ...)
{
    char t[700];
    __builtin_va_list a;
    __builtin_va_start(a, f);
    kvsnprintf(t, sizeof t, f, a);
    __builtin_va_end(a);
    dv_write(1, t, strlen(t));
}
#endif
#define FAILS(...) do { ksnprintf(why, sizeof why, __VA_ARGS__); return -1; } while (0)

static int bit(const uint8_t *b, uint64_t i) { return b[i >> 3] >> (i & 7) & 1; }
static void set(uint8_t *b, uint64_t i) { b[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static void sets(uint8_t *b, uint64_t i, uint64_t n)
{
    for (; n && (i & 7); n--, i++) set(b, i);
    memset(b + (i >> 3), 0xff, (size_t)(n >> 3));
    i += n & ~7ull;
    for (n &= 7; n; n--, i++) set(b, i);
}

static uint32_t crct[256];
static uint32_t crc(uint32_t c, const void *buf, size_t n)
{
    if (!crct[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i;
            for (int j = 0; j < 8; j++) k = k & 1 ? (k >> 1) ^ 0x82F63B78u : k >> 1;
            crct[i] = k;
        }
    const uint8_t *p = buf;
    while (n--) c = crct[(c ^ *p++) & 0xff] ^ (c >> 8);
    return c;
}
/* XFS's: the field itself counts as zeros, little-endian, inverted */
static uint32_t xcrc(const uint8_t *b, size_t n, size_t off)
{
    uint8_t z[4];
    memset(z, 0, 4);
    return ~crc(crc(crc(0xffffffffu, b, off), z, 4), b + off + 4, n - off - 4);
}

static int rw(uint64_t blk, uint32_t n, void *b, int wr)
{
    size_t want = (size_t)n * BS, done = 0;
    while (done < want) {
        ssize_t r = wr ? vfs_pwrite(F, (const uint8_t *)b + done, want - done, blk * BS + done) : vfs_pread(F, (uint8_t *)b + done, want - done, blk * BS + done);
        if (r <= 0) FAILS("the drive could not be %s at block %llu: %s", wr ? "written" : "read", (unsigned long long)blk, r ? kstrerror((int)r) : "its end");
        done += (size_t)r;
    }
    return 0;
}
static int flush(void)
{
    int r = vfs_ioctl(F, MKFS_BLKFLSBUF, 0);
    if (r && r != -ENOTTY) FAILS("the drive did not write what it was given: %s", kstrerror(r));
    return 0;
}
static void *more(void *p, uint32_t *cap, uint32_t want, size_t each)
{
    if (want <= *cap) return p;
    uint32_t c = *cap ? *cap : 4096;
    while (c < want) c *= 2;
    void *q = krealloc(p, (size_t)c * each);
    if (q) *cap = c;
    return q;
}

/* ================================================================ 1. XFS */
static uint64_t lin(uint64_t fsb) { return (fsb >> agblklog) * agsize + (fsb & ((1ull << agblklog) - 1)); }

/* free space: the leaves of each group's by-block tree */
static int xfs_free(void)
{
    uint8_t *b = kmalloc(BS);
    if (!b) FAILS("not enough memory");
    for (uint32_t a = 0; a < agcount; a++) {
        uint64_t base = (uint64_t)a * agsize, len = a == agcount - 1 ? B - base : agsize;
        if (rw(base, 1, b, 0)) return -1;
        if (get_be32(b + 512) != 0x58414746u || xcrc(b + 512, 512, 216) != get_le32(b + 512 + 216)) FAILS("group %u of the XFS is damaged", a);
        uint32_t at = get_be32(b + 512 + 16), lev = get_be32(b + 512 + 28), all = get_be32(b + 512 + 52), sum = 0;
        for (int first = 1; ; ) {
            if (at >= len || lev > 8 || rw(base + at, 1, b, 0)) { if (!why[0]) ksnprintf(why, sizeof why, "group %u's free space is damaged", a); return -1; }
            uint32_t n = get_be16(b + 6);
            if (get_be32(b) != 0x41423342u || xcrc(b, BS, 52) != get_le32(b + 52) || n > 505) FAILS("group %u's free space is damaged", a);
            if (first && lev > 1) { at = get_be32(b + 56 + 336 * 8); lev--; continue; }       /* the leftmost way down: 336 keys, then the pointers */
            first = 0;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t s = get_be32(b + 56 + i * 8), l = get_be32(b + 60 + i * 8);
                if ((uint64_t)s + l > len) FAILS("group %u's free space is damaged", a);
                sets(xfree, base + s, l);
                sum += l;
            }
            at = get_be32(b + 12);
            if (at == 0xffffffffu) break;
        }
        if (sum != all) FAILS("group %u's free space does not add up (%u, %u)", a, sum, all);
    }
    kmfree(b);
    return 0;
}

static int add_ext(struct node *n, uint64_t l, uint64_t fsb, uint64_t len, int unw)
{
    if (!len) return 0;
    uint64_t at = lin(fsb);
    if (l + len > 0xfffffff0ull || at + len > B || at < 9) FAILS("a file's map is damaged (inode %llu)", (unsigned long long)n->xino);
    struct ext *q = more(X, &xcap, xn + 1, sizeof *X);
    if (!q) FAILS("not enough memory");
    X = q;
    if (!n->nx) n->x0 = xn;
    else if (X[xn - 1].lblk + (uint64_t)X[xn - 1].len > l) FAILS("a file's map is damaged (inode %llu)", (unsigned long long)n->xino);
    X[xn].lblk = (uint32_t)l; X[xn].len = (uint32_t)len; X[xn].at = at; X[xn].unw = unw;
    xn++;
    n->nx++;
    return 0;
}
static int add_rec(struct node *n, const uint8_t *r)
{
    uint64_t a = get_be64(r), c = get_be64(r + 8);
    return add_ext(n, (a & 0x7fffffffffffffffull) >> 9, (a & 0x1ff) << 43 | c >> 21, c & 0x1fffff, (int)(a >> 63));
}

static uint32_t find(uint64_t xino)
{
    uint32_t h = (uint32_t)((xino * 0x9E3779B97F4A7C15ull) >> 40) & hmask;
    while (hash[h] && nd[hash[h] - 1].xino != xino) h = (h + 1) & hmask;
    return h;
}
/* the node of an inode number, made on its first name */
static int64_t node_of(uint64_t xino, uint32_t parent)
{
    uint32_t h = find(xino);
    if (hash[h]) return hash[h] - 1;
    if ((nn + 1) * 2 > hmask) {
        uint32_t m = hmask * 2 + 1;
        uint32_t *q = kzalloc((size_t)(m + 1) * 4);
        if (!q) FAILS("not enough memory");
        kmfree(hash);
        hash = q; hmask = m;
        for (uint32_t i = 0; i < nn; i++) hash[find(nd[i].xino)] = i + 1;
        h = find(xino);
    }
    struct node *q = more(nd, &ncap, nn + 1, sizeof *nd);
    if (!q) FAILS("not enough memory");
    nd = q;
    memset(&nd[nn], 0, sizeof *nd);
    nd[nn].xino = xino;
    nd[nn].parent = parent;
    hash[h] = ++nn;
    return nn - 1;
}

static int add_name(uint32_t dir, const uint8_t *name, uint32_t l, uint64_t xino)
{
    if (!l || memchr(name, 0, l) || memchr(name, '/', l)) FAILS("a folder is damaged (inode %llu)", (unsigned long long)nd[dir].xino);
    if (l <= 2 && name[0] == '.' && (l == 1 || name[1] == '.')) return 0;
    int64_t k = node_of(xino, dir);
    if (k < 0) return -1;
    uint32_t sz = (uint32_t)(sizeof(struct ent) + l + 4) & ~3u;
    char *q = more(ents, &ecap, el + sz, 1);
    if (!q) FAILS("not enough memory");
    ents = q;
    struct ent *e = (struct ent *)(ents + el);
    e->node = (uint32_t)k; e->next = 0; e->nlen = (uint8_t)l;
    memcpy(e->name, name, l);
    e->name[l] = 0;
    if (nd[dir].last) ((struct ent *)(ents + nd[dir].last))->next = el;
    else nd[dir].first = el;
    nd[dir].last = el;
    el += sz;
    return 0;
}

static int64_t xtime(const uint8_t *p, int big)
{
    if (big) { uint64_t v = get_be64(p); return (int64_t)(v / 1000000000ull - 2147483648ull) * 1000000000ll + (int64_t)(v % 1000000000ull); }
    return (int64_t)(int32_t)get_be32(p) * 1000000000ll + (int64_t)get_be32(p + 4);
}

/* a path for the messages */
static const char *path_of(uint32_t k)
{
    static char p[600];
    char t[600];
    p[0] = 0;
    for (int d = 0; k && d < 60; d++, k = nd[k].parent) {
        const char *nm = "?";
        for (uint32_t e = nd[nd[k].parent].first; e; e = ((struct ent *)(ents + e))->next)
            if (((struct ent *)(ents + e))->node == k) { nm = ((struct ent *)(ents + e))->name; break; }
        ksnprintf(t, sizeof t, "/%s%s", nm, p);
        strlcpy(p, t, sizeof p);
    }
    return p[0] ? p : "/";
}

static int read_node(uint32_t k, uint8_t *b, uint8_t *b2)
{
    uint64_t xi = nd[k].xino, blk = lin(xi >> 3);
    if (blk >= B || rw(blk, 1, b2, 0)) FAILS("an inode is missing (%llu)", (unsigned long long)xi);
    uint8_t i[512];
    memcpy(i, b2 + (xi & 7) * 512, 512);
    if (get_be16(i) != 0x494e || i[4] != 3 || get_be64(i + 152) != xi || xcrc(i, 512, 100) != get_le32(i + 100)) FAILS("the inode of %s is damaged", path_of(k));
    struct node *n = &nd[k];
    uint64_t f2 = get_be64(i + 120);
    uint32_t mode = get_be16(i + 2), fmt = i[5], nx = get_be32(i + 76), fork = i[82] ? i[82] * 8u : 336u;
    if (!mode || fork > 336) FAILS("the inode of %s is damaged", path_of(k));
    n->mode = (uint16_t)mode;
    n->uid = get_be32(i + 8); n->gid = get_be32(i + 12); n->links = get_be32(i + 16);
    n->size = get_be64(i + 56);
    n->t[0] = xtime(i + 32, (f2 & 8) != 0); n->t[1] = xtime(i + 40, (f2 & 8) != 0); n->t[2] = xtime(i + 48, (f2 & 8) != 0);
    if (i[82] && (get_be16(i + 80) || (i[83] == 1 && i[176 + fork + 2]))) FAILS("%s has attributes that would be lost", path_of(k));
    if (get_be16(i + 90) & 1) FAILS("%s lies in a real-time part", path_of(k));
    const uint8_t *d = i + 176;
    if (fmt == 0) { n->dev = get_be32(d); return 0; }
    if (fmt == 1) {
        if (S_ISLNK(mode)) {
            if (n->size > fork || !(n->link = kzalloc((size_t)n->size + 1))) FAILS("the link %s is damaged", path_of(k));
            memcpy(n->link, d, (size_t)n->size);
            return 0;
        }
        if (!S_ISDIR(mode)) FAILS("%s is of a kind that is not known", path_of(k));
        uint32_t cnt = d[0], w = d[1] ? 8 : 4, o = 2 + w;
        if (d[1]) cnt = d[1] > cnt ? d[1] : cnt;
        for (uint32_t c = 0; c < cnt; c++) {
            if (o + 3 > fork) FAILS("the folder %s is damaged", path_of(k));
            uint32_t l = d[o], q = o + 3 + l + 1;                        /* length, offset, name, kind, inode */
            if (q + w > fork) FAILS("the folder %s is damaged", path_of(k));
            if (add_name(k, d + o + 3, l, w == 8 ? get_be64(d + q) : get_be32(d + q))) return -1;
            o = q + w;
        }
        return 0;
    }
    if (fmt == 2) {
        if (nx * 16 > fork) FAILS("the map of %s is damaged", path_of(k));
        for (uint32_t c = 0; c < nx; c++) if (add_rec(n, d + c * 16)) return -1;
    } else if (fmt == 3) {
        uint32_t lev = get_be16(d), mx = (fork - 4) / 16, got = 0;
        uint64_t at = get_be64(d + 4 + mx * 8);
        if (!lev || lev > 8) FAILS("the map of %s is damaged", path_of(k));
        for (;;) {
            if (lin(at) >= B || rw(lin(at), 1, b, 0)) FAILS("the map of %s is damaged", path_of(k));
            uint32_t c = get_be16(b + 6);
            if (get_be32(b) != 0x424d4133u || xcrc(b, BS, 64) != get_le32(b + 64) || get_be64(b + 56) != xi || c > 251) FAILS("the map of %s is damaged", path_of(k));
            if (get_be16(b + 4)) { at = get_be64(b + 72 + 251 * 8); continue; }                /* down the left side */
            for (uint32_t r = 0; r < c; r++, got++) if (add_rec(n, b + 72 + r * 16)) return -1;
            at = get_be64(b + 16);
            if (at == NONE) break;
        }
        if (got != nx) FAILS("the map of %s does not add up", path_of(k));
    } else FAILS("%s is of a kind that is not known", path_of(k));
    if (S_ISLNK(mode)) {
        if (n->size > 4095 || !(n->link = kzalloc((size_t)n->size + 1))) FAILS("the link %s is damaged", path_of(k));
        uint32_t got = 0;
        for (uint32_t c = 0; c < n->nx; c++)
            for (uint32_t s = 0; s < X[n->x0 + c].len && got < n->size; s++) {
                if (rw(X[n->x0 + c].at + s, 1, b, 0)) return -1;
                uint32_t l = get_be32(b + 8);
                if (get_be32(b) != 0x58534c4du || xcrc(b, BS, 12) != get_le32(b + 12) || l > BS - 56 || got + l > n->size) FAILS("the link %s is damaged", path_of(k));
                memcpy(n->link + got, b + 56, l);
                got += l;
            }
        if (got != n->size) FAILS("the link %s is damaged", path_of(k));
        xn = n->x0;                                                     /* its blocks are not needed: written anew */
        n->nx = 0;
        return 0;
    }
    if (S_ISDIR(mode)) {
        uint32_t x0 = n->x0, cnt = n->nx;
        for (uint32_t c = 0; c < cnt; c++)
            for (uint32_t s = 0; s < X[x0 + c].len; s++) {
                if ((uint64_t)X[x0 + c].lblk + s >= (32ull << 30) / BS) break;      /* the index behind the names */
                if (rw(X[x0 + c].at + s, 1, b, 0)) return -1;
                uint32_t mg = get_be32(b), end = BS, o = 64;
                if ((mg != 0x58444233u && mg != 0x58444433u) || xcrc(b, BS, 4) != get_le32(b + 4) || get_be64(b + 40) != xi) FAILS("the folder %s is damaged", path_of(k));
                if (mg == 0x58444233u) { uint32_t lc = get_be32(b + BS - 8); if (lc > 500) FAILS("the folder %s is damaged", path_of(k)); end = BS - 8 - lc * 8; }
                while (o < end) {
                    if (get_be16(b + o) == 0xffff) { uint32_t l = get_be16(b + o + 2); if (l < 8 || (l & 7)) FAILS("the folder %s is damaged", path_of(k)); o += l; continue; }
                    uint32_t l = b[o + 8], sz = (12 + l + 7) & ~7u;
                    if (o + sz > end) FAILS("the folder %s is damaged", path_of(k));
                    if (add_name(k, b + o + 9, l, get_be64(b + o))) return -1;
                    o += sz;
                }
            }
        xn = x0;                                                        /* folders are written anew */
        nd[k].nx = 0;
        return 0;
    }
    if (!S_ISREG(mode)) FAILS("%s is of a kind that is not known", path_of(k));
    /* space behind the end of a file: not taken along */
    uint64_t eb = (n->size + BS - 1) / BS;
    while (n->nx && X[xn - 1].lblk >= eb) { n->nx--; xn--; }
    if (n->nx && X[xn - 1].lblk + (uint64_t)X[xn - 1].len > eb) X[xn - 1].len = (uint32_t)(eb - X[xn - 1].lblk);
    return 0;
}

static int xfs_read(void)
{
    struct vfs_stat st;
    if (vfs_fstat(F, &st) || rw(0, 1, xsb, 0)) FAILS("the drive could not be read");
    const uint8_t *s = xsb;
    if (memcmp(s, "XFSB", 4)) FAILS("there is no XFS on it");
    if (xcrc(s, 512, 224) != get_le32(s + 224) || (get_be16(s + 100) & 15) != 5 || get_be32(s + 4) != BS || get_be16(s + 104) != 512 || get_be16(s + 102) != 512 || s[192])
        FAILS("this XFS was made in a way that is not known here");
    xincompat = get_be32(s + 216);
    if ((xincompat & ~(1u | 2u | 8u)) || !(xincompat & 1) || (get_be32(s + 212) & ~(1u | 8u)) || get_be32(s + 220)) FAILS("this XFS has features that are not known here");
    B = get_be64(s + 8);
    memcpy(xuuid, s + 32, 16);
    logstart = get_be64(s + 48); logblocks = get_be32(s + 96);
    rootino = get_be64(s + 56);
    agsize = get_be32(s + 84); agcount = get_be32(s + 88); agblklog = s[124];
    if (!logstart || !agsize || !agcount || B > 0xffffffffull || B * BS > st.size || (uint64_t)agcount * agsize < B || (uint64_t)(agcount - 1) * agsize >= B)
        FAILS("this XFS does not fit its drive");
    uint8_t *b = kmalloc(BS), *b2 = kmalloc(BS);
    xfree = kzalloc((size_t)(B / 8 + 1));
    used = kzalloc((size_t)(B / 8 + 8));
    hmask = 65535;
    hash = kzalloc((size_t)(hmask + 1) * 4);
    ents = more(0, &ecap, 65536, 1);
    el = 4;                                                             /* 0: no name */
    if (!b || !b2 || !xfree || !used || !hash || !ents) FAILS("not enough memory");
    /* the log: Linux's must begin with the record of a clean end, DeviOS's journal behind it (xfs_cache.c) must be empty */
    uint64_t lb = lin(logstart);
    if (rw(lb, 1, b, 0)) return -1;
    if (get_be32(b) != 0xFEEDBABEu || get_be32(b + 4) != 1 || get_be32(b + 40) != 1) FAILS("another Linux wrote this XFS last");
    if (rw(lb + 8, 1, b, 0) || rw(lb + 9, 1, b2, 0)) return -1;
    if (get_be32(b + 4) == 0x44564a53u && (get_be32(b2 + 4) == 0x44564a44u || get_be32(b2 + 4) == 0x44564a43u) &&
        get_be64(b2 + 8) >= get_be64(b + 32)) FAILS("changes wait in the drive's journal: start it once more first");
    if (xfs_free()) return -1;
    if (node_of(rootino, 0) < 0) return -1;
    for (uint32_t k = 0; k < nn; k++) if (read_node(k, b, b2)) return -1;       /* grows while it goes: breadth first */
    kmfree(b);
    kmfree(b2);
    /* no block belongs to two files, or to a file and the free space */
    for (uint32_t k = 0; k < nn; k++)
        for (uint32_t c = 0; c < nd[k].nx; c++)
            for (uint32_t j = 0; j < X[nd[k].x0 + c].len; j++) {
                uint64_t a = X[nd[k].x0 + c].at + j;
                if (bit(xfree, a) || bit(used, a)) FAILS("%s shares space with something else: the XFS is damaged", path_of(k));
                set(used, a);
            }
    uint32_t *cnt = kzalloc((size_t)nn * 4);
    if (!cnt) FAILS("not enough memory");
    for (uint32_t k = 0; k < nn; k++)
        for (uint32_t e = nd[k].first; e; e = ((struct ent *)(ents + e))->next) {
            uint32_t j = ((struct ent *)(ents + e))->node;
            cnt[j]++;
            if (S_ISDIR(nd[j].mode)) nd[k].nsub++;
        }
    for (uint32_t k = 1; k < nn; k++) if (S_ISDIR(nd[k].mode) ? cnt[k] != 1 : cnt[k] != nd[k].links) FAILS("%s has %u names and should have %u", path_of(k), cnt[k], nd[k].links);
    kmfree(cnt);
    return 0;
}

static void say_note(void)
{
    static const char *const way[] = { "var", "lib", "devios", "recovery", "move-note" };
    uint32_t k = 0;
    for (int i = 0; i < 5; i++) {
        uint32_t e = nd[k].first;
        while (e && strcmp(((struct ent *)(ents + e))->name, way[i])) e = ((struct ent *)(ents + e))->next;
        if (!e) return;
        k = ((struct ent *)(ents + e))->node;
    }
    if (!S_ISREG(nd[k].mode) || nd[k].links != 1) return;
    for (uint32_t c = 0; c < nd[k].nx; c++) {
        const struct ext *x = &X[nd[k].x0 + c];
        if (!x->unw) say("note %u %llu %u\n", x->lblk, (unsigned long long)x->at, x->len);
    }
}

/* =============================================================== 2. ext4 */
struct piece { uint64_t at; uint8_t *d; uint32_t n, sum; };              /* what is written: n blocks at `at` */
static struct piece *P;
static uint32_t np, pcap, groups, ipg, itb, ngd, seed;
static uint64_t cur, *gdat, bbm0, ibm0, itab0, jat[4];
static uint32_t jl[4], nj, jlen, bak;
static uint8_t *gd, uuid[16], hseed[16], *bbm, *ibm, *itab, sb0[BS];
static uint32_t *gfree, *gdirs, now;

static uint8_t *piece(uint64_t at, uint32_t n)
{
    struct piece *q = more(P, &pcap, np + 1, sizeof *P);
    uint8_t *d = q ? kzalloc((size_t)n * BS) : 0;
    if (q) P = q;
    if (!d) { ksnprintf(why, sizeof why, "not enough memory"); return 0; }
    P[np].at = at; P[np].d = d; P[np].n = n;
    np++;
    return d;
}
/* n blocks in a row that neither has; found from where the last one was */
static uint64_t take(uint64_t n)
{
    for (int turn = 0; turn < 2; turn++, cur = 0)
        for (uint64_t i = cur, run = 0; i < B; i++) {
            if (!(i & 63) && !run && i + 64 <= B && (!get_le64(xfree + i / 8) || get_le64(used + i / 8) == NONE)) { i += 63; continue; }
            run = bit(xfree, i) && !bit(used, i) ? run + 1 : 0;
            if (run == n) { uint64_t a = i + 1 - n; sets(used, a, n); if (n < 4096) cur = i + 1; return a; }
        }
    ksnprintf(why, sizeof why, "there is no room for %llu MiB in one piece", (unsigned long long)(n / 256 + 1));
    return NONE;
}

/* a place ext4 wants for itself and XFS has in use: 0 it can have it, or the file that must move first is named */
static int claim(uint64_t at)
{
    if (!bit(used, at)) FAILS("block %llu is needed and has something of XFS in it that cannot move", (unsigned long long)at);
    for (uint32_t k = 0; k < nn; k++)
        for (uint32_t c = 0; c < nd[k].nx; c++) {
            struct ext *x = &X[nd[k].x0 + c];
            if (at < x->at || at >= x->at + x->len) continue;
            if (!x->unw && !(nd[k].parent == 0 && !strcmp(path_of(k), SWAPFILE))) { if (!nd[k].told) { say("move %s\n", path_of(k)); moves++; } nd[k].told = 1; return 0; }
            /* that one block of it goes elsewhere: the extent in up to three */
            uint64_t a = take(1);
            uint32_t o = (uint32_t)(at - x->at), x1 = xn;
            if (a == NONE) return -1;
            struct ext *q = more(X, &xcap, xn + nd[k].nx + 2, sizeof *X);
            if (!q) FAILS("not enough memory");
            X = q;
            for (uint32_t j = 0; j < nd[k].nx; j++) {
                struct ext y = X[nd[k].x0 + j];
                if (j != c) { X[xn++] = y; continue; }
                if (o) { X[xn] = y; X[xn++].len = o; }
                X[xn].lblk = y.lblk + o; X[xn].len = 1; X[xn].at = a; X[xn++].unw = 1;
                if (o + 1 < y.len) { X[xn].lblk = y.lblk + o + 1; X[xn].len = y.len - o - 1; X[xn].at = y.at + o + 1; X[xn++].unw = y.unw; }
            }
            nd[k].x0 = x1;
            nd[k].nx = xn - x1;
            return 0;
        }
    FAILS("block %llu is nobody's", (unsigned long long)at);
}

static uint32_t icrc(uint32_t ino)
{
    uint8_t n4[8];
    memset(n4, 0, 8);
    put_le32(n4, ino);
    return crc(seed, n4, 8);                    /* the number, then the generation, which is 0 */
}

static void etime(uint8_t *p, int lo, int hi, int64_t t)
{
    int64_t s = t >= 0 ? t / 1000000000 : -((-t + 999999999) / 1000000000);
    uint32_t ns = (uint32_t)(t - s * 1000000000);
    put_le32(p + lo, (uint32_t)s);
    put_le32(p + hi, ns << 2 | ((uint32_t)((s - (int32_t)(uint32_t)s) >> 32) & 3));
}

static void ehead(uint8_t *h, uint32_t n, uint32_t max, uint32_t depth)
{
    put_le16(h, 0xF30A); put_le16(h + 2, (uint16_t)n); put_le16(h + 4, (uint16_t)max); put_le16(h + 6, (uint16_t)depth);
}

/* an inode with its map; the map's blocks are pieces of their own */
static int inode(uint32_t k, uint32_t ino, uint16_t mode, uint32_t links, uint64_t size, const struct ext *x, uint32_t nx, int isfast)
{
    uint8_t *p = itab + (size_t)(ino - 1) * 256;
    uint64_t blocks = 0;
    const struct node *n = &nd[k];
    memset(p, 0, 256);
    put_le16(p, mode);
    put_le16(p + 2, (uint16_t)n->uid); put_le16(p + 120, (uint16_t)(n->uid >> 16));
    put_le16(p + 24, (uint16_t)n->gid); put_le16(p + 122, (uint16_t)(n->gid >> 16));
    put_le32(p + 4, (uint32_t)size); put_le32(p + 108, (uint32_t)(size >> 32));
    put_le16(p + 26, (uint16_t)(links > 65000 ? 1 : links));
    put_le16(p + 128, 32);
    etime(p, 8, 140, n->t[0]); etime(p, 16, 136, n->t[1]); etime(p, 12, 132, n->t[2]); etime(p, 144, 148, n->t[2] < n->t[1] ? n->t[2] : n->t[1]);
    if (isfast) memcpy(p + 40, n->link, (size_t)size);
    else if (S_ISCHR(mode) || S_ISBLK(mode)) {
        uint32_t mj = n->dev >> 18 & 0x3fff, mn = n->dev & 0x3ffff;     /* XFS: 14 bits and 18 */
        if (mj < 256 && mn < 256) put_le32(p + 40, mj << 8 | mn);
        else put_le32(p + 44, (mn & 0xff) | mj << 8 | (mn & ~0xffu) << 12);
    } else if (S_ISREG(mode) || S_ISDIR(mode) || S_ISLNK(mode)) {
        put_le32(p + 32, 0x80000);
        /* runs of at most 32768 blocks (never written: 32767) */
        uint32_t ne = 0;
        for (uint32_t i = 0; i < nx; i++) { uint32_t m = x[i].unw ? 32767 : 32768; ne += (x[i].len + m - 1) / m; blocks += x[i].len; }
        uint8_t *e = kzalloc((size_t)ne * 12 + 12);
        if (!e) FAILS("not enough memory");
        uint32_t j = 0;
        for (uint32_t i = 0; i < nx; i++)
            for (uint32_t o = 0, m = x[i].unw ? 32767 : 32768; o < x[i].len; o += m, j++) {
                uint32_t l = x[i].len - o < m ? x[i].len - o : m;
                uint64_t a = x[i].at + o;
                put_le32(e + j * 12, x[i].lblk + o);
                put_le16(e + j * 12 + 4, (uint16_t)(x[i].unw ? l + 32768 : l));
                put_le16(e + j * 12 + 6, (uint16_t)(a >> 32));
                put_le32(e + j * 12 + 8, (uint32_t)a);
            }
        uint32_t depth = 0;
        while (ne > 4) {                                                /* a level of the tree: 340 to a block */
            uint32_t nb = (ne + 339) / 340;
            for (uint32_t i = 0; i < nb; i++) {
                uint64_t at = take(1);
                uint8_t *b = at == NONE ? 0 : piece(at, 1);
                if (!b) return -1;
                uint32_t c = ne - i * 340 < 340 ? ne - i * 340 : 340;
                ehead(b, c, 340, depth);
                memcpy(b + 12, e + (size_t)i * 340 * 12, c * 12);
                put_le32(b + 12 + 340 * 12, crc(icrc(ino), b, 12 + 340 * 12));
                uint32_t first = get_le32(b + 12);
                put_le32(e + i * 12, first);                            /* the index entry: first block, where, unused */
                put_le32(e + i * 12 + 4, (uint32_t)at);
                put_le16(e + i * 12 + 8, (uint16_t)(at >> 32));
                put_le16(e + i * 12 + 10, 0);
                blocks++;
            }
            ne = nb;
            depth++;
        }
        ehead(p + 40, ne, 4, depth);
        memcpy(p + 52, e, ne * 12);
        kmfree(e);
    }
    put_le32(p + 28, (uint32_t)(blocks * 8)); put_le16(p + 116, (uint16_t)(blocks * 8 >> 32));
    uint32_t c = crc(icrc(ino), p, 256);
    put_le16(p + 124, (uint16_t)c); put_le16(p + 130, (uint16_t)(c >> 16));
    set(ibm + (size_t)((ino - 1) / ipg) * BS, (ino - 1) % ipg);
    if (S_ISDIR(mode)) gdirs[(ino - 1) / ipg]++;
    return 0;
}

static uint8_t kind(uint32_t m) { return S_ISREG(m) ? 1 : S_ISDIR(m) ? 2 : S_ISCHR(m) ? 3 : S_ISBLK(m) ? 4 : S_ISFIFO(m) ? 5 : (m & S_IFMT) == S_IFSOCK ? 6 : S_ISLNK(m) ? 7 : 0; }

static void dent(uint8_t *b, uint32_t o, uint32_t ino, uint32_t rec, const char *name, uint32_t l, uint8_t k)
{
    put_le32(b + o, ino); put_le16(b + o + 4, (uint16_t)rec); b[o + 6] = (uint8_t)l; b[o + 7] = k;
    memcpy(b + o + 8, name, l);
}

/* a folder: its names in blocks one behind the other, then its inode.  extra: lost+found, in the root */
static int folder(uint32_t k, uint32_t ino, uint32_t extra)
{
    uint32_t nb = 1, o = 24, last = 12;
    const char *lost = "lost+found";
    for (uint32_t e = extra ? nd[k].first : 0; e; e = ((struct ent *)(ents + e))->next) if (!strcmp(((struct ent *)(ents + e))->name, lost)) lost = "lost+found.ext4";
    for (int pass = 0; pass < 2; pass++) {
        uint64_t at = pass ? take(nb) : 0;
        uint8_t *b = pass ? (at == NONE ? 0 : piece(at, nb)) : 0;
        if (pass && !b) return -1;
        nb = 1; o = 24; last = 12;
        if (b) { dent(b, 0, ino, 12, ".", 1, 2); dent(b, 12, nd[nd[k].parent].ino, 12, "..", 2, 2); }
        uint32_t e = nd[k].first, x = extra;
        while (e || x) {
            struct ent *q = x ? 0 : (struct ent *)(ents + e);
            const char *nm = q ? q->name : lost;
            uint32_t l = (uint32_t)strlen(nm), rec = (8 + l + 3) & ~3u;
            if (o + rec > BS - 12) {
                if (b) put_le16(b + (size_t)(nb - 1) * BS + last + 4, (uint16_t)(BS - 12 - last));
                nb++; o = 0;
            }
            if (b) dent(b + (size_t)(nb - 1) * BS, o, q ? nd[q->node].ino : x, rec, nm, l, q ? kind(nd[q->node].mode) : 2);
            last = o;
            o += rec;
            if (x) x = 0; else e = q->next;
        }
        if (!b) continue;
        put_le16(b + (size_t)(nb - 1) * BS + last + 4, (uint16_t)(BS - 12 - last));
        for (uint32_t i = 0; i < nb; i++) {
            uint8_t *t = b + (size_t)i * BS + BS - 12;
            put_le16(t + 4, 12); t[7] = 0xDE;
            put_le32(t + 8, crc(icrc(ino), b + (size_t)i * BS, BS - 12));
        }
        struct ext y;
        y.lblk = 0; y.len = nb; y.at = at; y.unw = 0;
        return inode(k, ino, nd[k].mode, 2 + nd[k].nsub + (extra != 0), (uint64_t)nb * BS, &y, 1, 0);
    }
    return 0;
}

static uint32_t glen(uint32_t g) { return g == groups - 1 ? (uint32_t)(B - (uint64_t)g * BPG) : BPG; }

static int plan(void)
{
    int e;
    vfs_file *r = vfs_open("/dev/urandom", O_RDONLY, 0, &e);
    if (!r || vfs_read(r, uuid, 16) != 16 || vfs_read(r, hseed, 16) != 16) FAILS("no random numbers");
    vfs_close(r);
    uuid[6] = (uint8_t)((uuid[6] & 15) | 64); uuid[8] = (uint8_t)((uuid[8] & 63) | 128);
    seed = crc(0xffffffffu, uuid, 16);
    now = (uint32_t)clock_time();
    groups = (uint32_t)((B + BPG - 1) / BPG);
    ngd = (groups + DPB - 1) / DPB;
    /* an inode for each 64 KiB, and twice what there is at least */
    ipg = 2048;
    while (ipg < 32768 && (uint64_t)ipg * groups < (uint64_t)nn * 2 + 4096) ipg *= 2;
    itb = ipg / 16;
    if ((uint64_t)ipg * groups < (uint64_t)nn + 100) FAILS("too many files for so small a drive");
    gd = kzalloc((size_t)ngd * BS); gdat = kzalloc((size_t)ngd * 3 * 8);
    gfree = kzalloc((size_t)groups * 4); gdirs = kzalloc((size_t)groups * 4);
    if (!gd || !gdat || !gfree || !gdirs) FAILS("not enough memory");
    /* the places that are fixed.  0 and 1 are not XFS's to give: steps 4 and 5 */
    if (bit(used, 1) && claim(1)) return -1;
    set(used, 0); set(used, 1);
    for (uint32_t m = 1; m < ngd; m++)
        for (uint32_t c = 0; c < 3; c++) {
            uint32_t g = m * DPB + (c == 2 ? DPB - 1 : c);
            gdat[m * 3 + c] = g < groups ? (uint64_t)g * BPG : NONE;
            if (g < groups && bit(xfree, (uint64_t)g * BPG)) set(used, (uint64_t)g * BPG);
        }
    for (uint32_t m = 3; m < ngd * 3; m++) if (gdat[m] != NONE && !bit(xfree, gdat[m]) && claim(gdat[m])) return -1;
    /* a second superblock and the first descriptors, where the start of a group is free */
    for (uint32_t g = 1; g < groups && !bak; g++) {
        uint64_t a = (uint64_t)g * BPG;
        if (g % DPB > 1 && g % DPB != DPB - 1 && glen(g) > 8 && bit(xfree, a) && !bit(used, a) && bit(xfree, a + 1) && !bit(used, a + 1)) { bak = g; sets(used, a, 2); }
    }
    if (moves) return 0;
    /* bitmaps and inode tables: each kind in one row */
    if ((bbm0 = take(groups)) == NONE || (ibm0 = take(groups)) == NONE || (itab0 = take((uint64_t)groups * itb)) == NONE) return -1;
    if (!(bbm = piece(bbm0, groups)) || !(ibm = piece(ibm0, groups))) return -1;
    uint32_t ni = 11 + (nn - 1);                                        /* used inodes: 1 to 10, lost+found, the rest without the root */
    if (!(itab = piece(itab0, (ni + 15) / 16))) return -1;
    /* the journal */
    jlen = B < 262144 ? 4096 : B < 524288 ? 8192 : B < 4194304 ? 16384 : B < 8388608 ? 32768 : 65536;
    for (uint32_t left = jlen; left; nj++) {
        if (nj == 4) FAILS("there is no room for the journal");
        jl[nj] = left < 32768 ? left : 32768;
        if ((jat[nj] = take(jl[nj])) == NONE) return -1;
        left -= jl[nj];
    }
    /* the numbers, then the inodes */
    nd[0].ino = 2;
    for (uint32_t k = 1; k < nn; k++) nd[k].ino = 11 + k;
    for (uint32_t g = 0; g < groups; g++) memset(ibm + (size_t)g * BS + ipg / 8, 0xff, BS - ipg / 8);
    for (uint32_t i = 0; i < 10; i++) set(ibm, i);
    for (uint32_t i = 1; i <= 10; i++) { uint8_t *p = itab + (size_t)(i - 1) * 256; put_le16(p + 124, (uint16_t)crc(icrc(i), p, 256)); }
    for (uint32_t k = 0; k < nn; k++) {
        struct node *n = &nd[k];
        if (S_ISDIR(n->mode)) { if (folder(k, n->ino, k ? 0 : 11)) return -1; continue; }
        if (S_ISLNK(n->mode) && n->size >= 60) {
            struct ext y;
            y.lblk = 0; y.len = 1; y.unw = 0; y.at = take(1);
            uint8_t *b = y.at == NONE ? 0 : piece(y.at, 1);
            if (!b) return -1;
            memcpy(b, n->link, (size_t)n->size);
            if (inode(k, n->ino, n->mode, n->links, n->size, &y, 1, 0)) return -1;
            continue;
        }
        if (inode(k, n->ino, n->mode, n->links, n->size, X + n->x0, n->nx, S_ISLNK(n->mode))) return -1;
    }
    {   /* lost+found and the journal, owned by root like the root folder */
        struct node keep = nd[0];
        nd[0].uid = nd[0].gid = 0;
        struct ext y[4];
        y[0].lblk = 0; y[0].len = 4; y[0].unw = 0; y[0].at = take(4);
        uint8_t *b = y[0].at == NONE ? 0 : piece(y[0].at, 4);
        if (!b) return -1;
        dent(b, 0, 11, 12, ".", 1, 2);
        dent(b, 12, 2, BS - 24, "..", 2, 2);
        for (uint32_t i = 0; i < 4; i++) {
            uint8_t *q = b + (size_t)i * BS;
            if (i) put_le16(q + 4, BS - 12);
            put_le16(q + BS - 8, 12); q[BS - 5] = 0xDE;
            put_le32(q + BS - 4, crc(icrc(11), q, BS - 12));
        }
        if (inode(0, 11, 040700, 2, 4 * BS, y, 1, 0)) return -1;
        for (uint32_t i = 0, l = 0; i < nj; l += jl[i++]) { y[i].lblk = l; y[i].len = jl[i]; y[i].at = jat[i]; y[i].unw = 0; }
        if (inode(0, 8, 0100600, 1, (uint64_t)jlen * BS, y, nj, 0)) return -1;
        nd[0] = keep;
    }
    uint8_t *j = piece(jat[0], 1);
    if (!j) return -1;
    put_be32(j, 0xC03B3998u); put_be32(j + 4, 4); put_be32(j + 12, BS); put_be32(j + 16, jlen); put_be32(j + 20, 1); put_be32(j + 24, 1);
    memcpy(j + 48, uuid, 16);
    put_be32(j + 64, 1);
    /* now all is placed: the block bitmaps, the descriptors */
    uint64_t freeb = 0;
    for (uint32_t g = 0; g < groups; g++) {
        uint8_t *m = bbm + (size_t)g * BS, *d = gd + (size_t)g * 64;
        uint32_t len = glen(g), fr = 0, fi = 0;
        memcpy(m, used + (size_t)g * BS, (len + 7) / 8);
        for (uint32_t i = len; i < BPG; i++) set(m, i);
        for (uint32_t i = 0; i < len; i++) fr += !bit(m, i);
        for (uint32_t i = 0; i < ipg; i++) fi += !bit(ibm + (size_t)g * BS, i);
        freeb += fr;
        uint64_t v[3];
        v[0] = bbm0 + g; v[1] = ibm0 + g; v[2] = itab0 + (uint64_t)g * itb;
        for (int i = 0; i < 3; i++) { put_le32(d + i * 4, (uint32_t)v[i]); put_le32(d + 32 + i * 4, (uint32_t)(v[i] >> 32)); }
        put_le16(d + 12, (uint16_t)fr); put_le16(d + 14, (uint16_t)fi); put_le16(d + 16, (uint16_t)gdirs[g]);
        put_le16(d + 28, (uint16_t)fi);                                 /* the inodes are used from the front: the rest of the table never was */
        uint32_t bc = crc(seed, m, BPG / 8), ic = crc(seed, ibm + (size_t)g * BS, ipg / 8);
        put_le16(d + 24, (uint16_t)bc); put_le16(d + 56, (uint16_t)(bc >> 16));
        put_le16(d + 26, (uint16_t)ic); put_le16(d + 58, (uint16_t)(ic >> 16));
        uint8_t n4[4];
        put_le32(n4, g);
        put_le16(d + 30, (uint16_t)crc(crc(seed, n4, 4), d, 64));
    }
    for (uint32_t m = 1; m < ngd; m++)
        for (uint32_t c = 0; c < 3; c++)
            if (gdat[m * 3 + c] != NONE) { uint8_t *q = piece(gdat[m * 3 + c], 1); if (!q) return -1; memcpy(q, gd + (size_t)m * BS, BS); }
    /* the superblock (mkfs_ext4.c has the names), and its copy */
    uint8_t *s = sb0 + 1024, *jn = itab + 7 * 256;
    uint32_t left = 0;
    for (uint32_t g = 0; g < groups; g++) left += get_le16(gd + (size_t)g * 64 + 14);
    put_le32(s, groups * ipg); put_le32(s + 4, (uint32_t)B); put_le32(s + 8, (uint32_t)(B / 100 > 262144 ? 262144 : B / 100));
    put_le32(s + 12, (uint32_t)freeb); put_le32(s + 16, left); put_le32(s + 24, 2); put_le32(s + 28, 2);
    put_le32(s + 32, BPG); put_le32(s + 36, BPG); put_le32(s + 40, ipg); put_le32(s + 48, now);
    put_le16(s + 54, 0xffff); put_le16(s + 56, 0xEF53); put_le16(s + 58, 1); put_le16(s + 60, 1); put_le32(s + 64, now);
    put_le32(s + 76, 1); put_le32(s + 84, 11); put_le16(s + 88, 256);
    put_le32(s + 92, 0x22C);                                            /* has_journal ext_attr dir_index sparse_super2 */
    put_le32(s + 96, 0x2D2);                                            /* filetype meta_bg extent 64bit flex_bg */
    put_le32(s + 100, 0x46A);                                           /* large_file huge_file dir_nlink extra_isize metadata_csum */
    memcpy(s + 104, uuid, 16); memcpy(s + 120, "devios", 6);
    put_le32(s + 224, 8); memcpy(s + 236, hseed, 16); s[252] = 1; s[253] = 1; put_le16(s + 254, 64); put_le32(s + 256, 0x0C);
    put_le32(s + 260, 1);                                               /* first_meta_bg */
    put_le32(s + 264, now); memcpy(s + 268, jn + 40, 60); put_le32(s + 332, get_le32(jn + 4));
    put_le16(s + 348, 32); put_le16(s + 350, 32); put_le32(s + 352, 1); s[372] = 4; s[373] = 1;
    put_le32(s + 588, bak);                                             /* the two groups with copies */
    put_le32(s + 1020, crc(0xffffffffu, s, 1020));
    if (bak) {
        uint8_t *q = piece((uint64_t)bak * BPG, 2);
        if (!q) return -1;
        memcpy(q, s, 1024);
        put_le16(q + 90, (uint16_t)bak);
        put_le32(q + 1020, crc(0xffffffffu, q, 1020));
        memcpy(q + BS, gd, BS);
    }
    return 0;
}

/* ============================================================ 3. to 5. */
static int build(void)
{
    uint8_t *b = kmalloc(1u << 20), *z = kzalloc(1u << 20);
    if (!b || !z) FAILS("not enough memory");
    /* the last look before the first write: only free blocks, or those whose bytes mean nothing (claim) */
    for (uint32_t i = 0; i < np; i++)
        for (uint32_t j = 0; j < P[i].n; j++)
            if (P[i].at + j < 2 || P[i].at + j >= B || !bit(used, P[i].at + j)) FAILS("a mistake in the plan (block %llu)", (unsigned long long)(P[i].at + j));
    for (uint32_t i = 0; i < nj; i++)                                   /* the journal: zeros */
        for (uint32_t o = 0; o < jl[i]; o += 256) {
            uint32_t n = jl[i] - o < 256 ? jl[i] - o : 256, k = 0;
            if (rw(jat[i] + o, n, b, 0)) return -1;
            while (k < n * 512 && !((uint64_t *)b)[k]) k++;
            if (k < n * 512 && rw(jat[i] + o, n, z, 1)) return -1;
        }
    for (uint32_t i = 0; i < np; i++) {
        P[i].sum = crc(0, P[i].d, (size_t)P[i].n * BS);
        for (uint32_t o = 0; o < P[i].n; o += 256) if (rw(P[i].at + o, P[i].n - o < 256 ? P[i].n - o : 256, P[i].d + (size_t)o * BS, 1)) return -1;
    }
    if (flush()) return -1;
    for (uint32_t i = 0; i < np; i++) {
        uint32_t c = 0;
        for (uint32_t o = 0; o < P[i].n; o += 256) {
            uint32_t n = P[i].n - o < 256 ? P[i].n - o : 256;
            if (rw(P[i].at + o, n, b, 0)) return -1;
            c = crc(c, b, (size_t)n * BS);
        }
        if (c != P[i].sum) FAILS("block %llu came back from the drive with other bytes: the drive is not in order", (unsigned long long)P[i].at);
    }
    kmfree(b);
    kmfree(z);
    return 0;
}

/* Block 1 was the root of group 0's by-block free tree when the XFS was made; by now it can be anything of the trees of free space, or lie
 * in the group's reserve.  What is in it goes into a block of the reserve, and all that name it are changed, as one transaction in
 * DeviOS's own journal (xfs_cache.c: jwrite): a power cut leaves the state before or after it. */
static struct { uint64_t at; uint8_t d[BS]; } T[6];
static int nt;
static uint8_t *change(uint64_t at)
{
    for (int i = 0; i < nt; i++) if (T[i].at == at) return T[i].d;
    if (rw(at, 1, T[nt].d, 0)) return 0;
    T[nt].at = at;
    return T[nt++].d;
}
/* does the free tree with its root at agf + ro have block 1?  0 no, 1 it is the root, 2 with *par, *idx its place in the block above */
static int in_tree(uint32_t root, uint32_t lev, uint32_t *par, uint32_t *idx)
{
    static uint8_t b[8][BS];
    static uint32_t at[8], i[8];
    if (root == 1) return 1;
    if (!lev || lev > 8) return 0;
    int d = 0;
    at[0] = root; i[0] = 0;
    if (lev < 2 || rw(root, 1, b[0], 0)) return 0;
    while (d >= 0) {
        if (i[d] >= get_be16(b[d] + 6) || get_be16(b[d] + 6) > 336) { d--; continue; }
        uint32_t c = get_be32(b[d] + 56 + 336 * 8 + i[d]++ * 4);
        if (c == 1) { *par = at[d]; *idx = i[d] - 1; return 2; }
        if (c >= agsize || get_be16(b[d] + 4) < 2) continue;            /* its children are leaves: only their numbers matter */
        d++;
        at[d] = c; i[d] = 0;
        if (rw(c, 1, b[d], 0)) return 0;
    }
    return 0;
}
static int make_room(const uint8_t *b0)
{
    const uint8_t *f0 = b0 + 512, *l0 = b0 + 1536;
    uint32_t ff = get_be32(f0 + 40), fc = get_be32(f0 + 48), par = 0, idx = 0, inlist = 0, z = NONE & 0xffffffffu;
    uint32_t fl[119];
    uint8_t t[BS];
    if (ff >= 119 || fc > 119 || get_be32(l0) != 0x5841464cu || rw(1, 1, t, 0)) FAILS("group 0's reserve is damaged");
    for (uint32_t i = 0; i < fc; i++) { fl[i] = get_be32(l0 + 36 + (ff + i) % 119 * 4); if (fl[i] == 1) inlist = 1; }
    int bt = in_tree(get_be32(f0 + 16), get_be32(f0 + 28), &par, &idx), ct = bt ? 0 : in_tree(get_be32(f0 + 20), get_be32(f0 + 32), &par, &idx);
    if (!bt && !ct && !inlist) {
        /* nobody's: an earlier try stopped after the change (then it is a stale piece of the tree, or ours); anything else is XFS's */
        uint32_t m = get_be32(t);
        if (m == 0x41423342u || m == 0x41423343u || (get_le32(t) >= B - 1 ? 0 : get_le16(t + 30) != 0 && m != 0x49414233u && m != 0x46494233u && m != 0x424d4133u && m != 0x58444233u &&
            m != 0x58444433u && m >> 16 != 0x494e)) return 0;
        FAILS("block 1 has something of XFS in it that cannot move");
    }
    nt = 0;
    uint8_t *h = change(0);
    if (!h) return -1;
    uint8_t *f = h + 512, *l = h + 1536;
    if (inlist) {                                                       /* the reserve without it */
        uint32_t n = 0;
        for (uint32_t i = 0; i < 119; i++) put_be32(l + 36 + i * 4, z);
        for (uint32_t i = 0; i < fc; i++) if (fl[i] != 1) put_be32(l + 36 + n++ * 4, fl[i]);
        if (!n) FAILS("group 0 of the XFS has too little in reserve");
        put_be32(f + 40, 0); put_be32(f + 44, n - 1); put_be32(f + 48, n);
        put_le32(l + 32, xcrc(l, 512, 32));
    } else {
        uint32_t nb = fc ? fl[0] : 0;
        if (fc < 2 || nb < 2 || nb >= agsize || bit(xfree, nb) || bit(used, nb)) FAILS("group 0 of the XFS has too little in reserve");
        uint32_t ls = get_be32(t + 8), rs = get_be32(t + 12);
        uint8_t *q = change(nb);
        if (!q) return -1;
        memcpy(q, t, BS);
        put_be64(q + 16, (uint64_t)nb * 8);
        put_le32(q + 52, xcrc(q, BS, 52));
        for (int k = 0; k < 2; k++) {                                   /* its neighbours on the same level */
            uint32_t a = k ? rs : ls;
            if (a == z) continue;
            if (a >= agsize || !(q = change(a)) || get_be32(q + (k ? 8 : 12)) != 1) FAILS("group 0's free space is damaged");
            put_be32(q + (k ? 8 : 12), nb);
            put_le32(q + 52, xcrc(q, BS, 52));
        }
        if (bt == 1) put_be32(f + 16, nb);
        else if (ct == 1) put_be32(f + 20, nb);
        else {
            if (!(q = change(par))) return -1;
            put_be32(q + 56 + 336 * 8 + idx * 4, nb);
            put_le32(q + 52, xcrc(q, BS, 52));
        }
        put_be32(f + 40, (ff + 1) % 119);
        put_be32(f + 48, fc - 1);
    }
    put_le32(f + 216, xcrc(f, 512, 216));
    put_be64(h + 144, get_be64(h + 144) - 1);                           /* sb_fdblocks counts the reserve */
    put_le32(h + 224, xcrc(h, 512, 224));
    /* the journal: its header (made here when only Linux had this XFS so far), one descriptor, the blocks, the end */
    uint64_t lb = lin(logstart), seq = 1;
    uint8_t d[BS], x[BS];
    if (rw(lb + 8, 1, d, 0)) return -1;
    if (get_be32(d + 4) == 0x44564a53u && !memcmp(d + 16, xuuid, 16)) seq = get_be64(d + 32);
    else {
        memset(d, 0, BS);
        put_be32(d + 4, 0x44564a53u); put_be32(d + 8, 1); memcpy(d + 16, xuuid, 16); put_be64(d + 32, seq); put_le32(d + 40, 0);
        put_be32(d + 40, crc(0, d, 40));
        if (rw(lb + 8, 1, d, 1) || flush()) return -1;
    }
    memset(x, 0, BS);
    put_be32(x + 4, 0x44564a44u); put_be64(x + 8, seq); put_be32(x + 20, (uint32_t)nt);
    for (int e = 0; e < nt; e++) {
        uint8_t *q = x + 512 * (1 + e / 10) + 8 + (e % 10) * 48;
        put_be64(q, T[e].at); q[8] = 0xff; q[9] = 1;
        for (int k = 0; k < 8; k++) memcpy(q + 16 + k * 4, T[e].d + k * 512, 4);
    }
    uint32_t c = crc(0, x, BS);
    if (rw(lb + 9, 1, x, 1)) return -1;
    for (int e = 0; e < nt; e++) {
        memcpy(x, T[e].d, BS);
        for (int k = 0; k < 8; k++) memset(x + k * 512, 0, 4);
        c = crc(c, x, BS);
        if (rw(lb + 10 + (uint64_t)e, 1, x, 1)) return -1;
    }
    memset(x, 0, BS);
    put_be32(x + 4, 0x44564a43u); put_be64(x + 8, seq); put_be32(x + 16, (uint32_t)nt + 1); put_be32(x + 20, c); put_be32(x + 24, 1);
    if (rw(lb + 10 + (uint64_t)nt, 1, x, 1) || flush()) return -1;
#ifdef TO_EXT4_HOST
    if (getenv("CUT") && atoi(getenv("CUT")) == 1) FAILS("the test's power cut 1");
#endif
    for (int e = 0; e < nt; e++) if (rw(T[e].at, 1, T[e].d, 1)) return -1;
    put_be64(d + 32, seq + 1);
    put_be32(d + 40, crc(0, d, 40));
    if (flush() || rw(lb + 8, 1, d, 1) || flush()) return -1;
#ifdef TO_EXT4_HOST
    if (getenv("CUT") && atoi(getenv("CUT")) == 2) FAILS("the test's power cut 2");
#endif
    return 0;
}

static int turn(void)
{
    static uint8_t b[BS], t[BS];
    if (rw(0, 1, b, 0)) return -1;
    if (memcmp(b, xsb, BS)) FAILS("somebody wrote to the drive meanwhile");
    if (!bit(xfree, 1) && (make_room(b) || rw(0, 1, b, 0))) return -1;
    if (rw(1, 1, gd, 1) || flush() || rw(1, 1, t, 0)) return -1;
    if (memcmp(t, gd, BS)) FAILS("block 1 came back from the drive with other bytes: the drive is not in order");
#ifdef TO_EXT4_HOST
    if (getenv("CUT") && atoi(getenv("CUT")) == 3) FAILS("the test's power cut 3");
#endif
    memcpy(sb0 + 2048, b + 1024, 1024);                                 /* what XFS had where the superblock goes, then its first two sectors */
    memcpy(sb0 + 3072, b, 1024);
    if (rw(0, 1, sb0, 1) || flush() || rw(0, 1, t, 0)) return -1;
    if (memcmp(t, sb0, BS)) FAILS("block 0 came back from the drive with other bytes: the drive is not in order");
    return 0;
}

static int back(void)
{
    uint8_t b[BS], o[BS];
    if (rw(0, 1, b, 0)) return -1;
    if (b[1080] != 0x53 || b[1081] != 0xEF || memcmp(b + 3072, "XFSB", 4) || xcrc(b + 3072, 512, 224) != get_le32(b + 3072 + 224)) FAILS("this drive was not XFS before");
    if (get_le32(b + 1024 + 44) || get_le16(b + 1024 + 52) || (get_le32(b + 1024 + 96) & 4)) FAILS("the ext4 was in use already: it cannot go back any more");
    memset(o, 0, BS);
    memcpy(o, b + 3072, 1024);
    memcpy(o + 1024, b + 2048, 1024);
    return rw(0, 1, o, 1) || flush();
}

#ifndef TO_EXT4_HOST
/* a drive that is mounted for writing: its driver would write over the new file system */
static int written_to(const char *dev)
{
    void *d = 0;
    size_t n = 0, k = strlen(dev);
    int is = 0;
    if (vfs_read_all("/proc/mounts", &d, &n, 65536) || !d) return 1;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n'), *o;
        if (e) *e = 0;
        if (!strncmp(l, dev, k) && l[k] == ' ' && (o = strrchr(l, ' ')) && o > l + k) {     /* DEV PLACE TYPE OPTIONS 0 0 */
            for (int i = 0; i < 2 && o > l; i++) { *o = 0; o = strrchr(l, ' '); }
            if (!o || strncmp(o + 1, "ro", 2)) is = 1;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return is;
}
#endif

int main(int argc, char **argv)
{
    const char *c = argc == 3 ? argv[1] : "";
    int w = !strcmp(c, "build") ? 1 : !strcmp(c, "turn") ? 2 : !strcmp(c, "back") ? 3 : strcmp(c, "look") ? -1 : 0, e = 0;
    if (w < 0) { say("usage: drive-to-ext4 look|build|turn|back DEVICE\n"); return 2; }
#ifndef TO_EXT4_HOST
    if (w && written_to(argv[2])) { say("no: %s is in use and may be written: only Recovery does this\n", argv[2]); return 1; }
#endif
    if (!(F = vfs_open(argv[2], w ? O_RDWR : O_RDONLY, 0, &e))) { say("%s: %s\n", argv[2], kstrerror(e)); return 1; }
    int rc = w == 3 ? back() : xfs_read() || plan();
    if (!rc && w < 3 && !moves) say("%u files and folders, %u pieces, %u groups, inode table of %llu MiB, journal %u MiB, copy of the superblock in group %u\n", nn, np, groups,
                                    (unsigned long long)groups * itb / 256, jlen / 256, bak);
    if (!rc && w < 3 && !moves) say_note();
    if (!rc && moves) { say("%d have to move first\n", moves); vfs_close(F); return 3; }
    if (!rc && (w == 1 || w == 2)) rc = build();
    if (!rc && w == 2) rc = turn();
    vfs_close(F);
    if (rc) { say("no: %s\n", why); return 1; }
    say(w == 0 ? "it can be done\n" : w == 1 ? "all of it is on the drive\n" : w == 2 ? "it is an ext4 drive now\n" : "it is an XFS drive again\n");
    return 0;
}
