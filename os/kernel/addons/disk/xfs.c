/* xfs.c -- XFS v5: mount, the log-clean check, inodes, block mapping, and
 * the read side of files, symlinks and directories (all directory forms).
 * See xfs_int.h for the model; xfs_alloc.c and xfs_write.c do the writes.
 */
#include "xfs_int.h"
#include "clock.h"
#include "task.h"   /* the fsflush task */

/* ------------------------------------------------------------------ CRC */
static uint32_t crc_tab[256];
static uint32_t xfs_crc32c(uint32_t crc, const void *buf, size_t n)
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
uint32_t xfs_crc(const void *buf, size_t n, size_t off)
{
    static const uint8_t z[4];
    uint32_t c = xfs_crc32c(0xffffffffu, buf, off);
    c = xfs_crc32c(c, z, 4);
    c = xfs_crc32c(c, (const uint8_t *)buf + off + 4, n - off - 4);
    return ~c;
}
void xfs_set_crc(void *buf, size_t n, size_t off) { put_le32((uint8_t *)buf + off, xfs_crc(buf, n, off)); }
static int crc_ok(const void *buf, size_t n, size_t off) { return get_le32((const uint8_t *)buf + off) == xfs_crc(buf, n, off); }
/* raw CRC-32C used by the installer's file-integrity checks */
uint32_t disk_crc32c(uint32_t crc, const void *buf, size_t n) { return xfs_crc32c(crc, buf, n); }

/* ------------------------------------------------------------ addresses */
uint64_t xfs_agb_to_daddr(struct xfs_fs *fs, uint32_t agno, uint32_t agbno)
{
    return ((uint64_t)agno * fs->agblocks + agbno) * fs->spb;
}
uint32_t xfs_fsb_agno(struct xfs_fs *fs, uint64_t fsb) { return (uint32_t)(fsb >> fs->agblklog); }
uint32_t xfs_fsb_agbno(struct xfs_fs *fs, uint64_t fsb) { return (uint32_t)(fsb & ((1ull << fs->agblklog) - 1)); }
uint64_t xfs_agb_to_fsb(struct xfs_fs *fs, uint32_t agno, uint32_t agbno) { return ((uint64_t)agno << fs->agblklog) | agbno; }
uint64_t xfs_fsb_to_daddr(struct xfs_fs *fs, uint64_t fsb) { return xfs_agb_to_daddr(fs, xfs_fsb_agno(fs, fsb), xfs_fsb_agbno(fs, fsb)); }

int xfs_rd(struct xfs_fs *fs, uint64_t daddr, uint32_t n, void *buf)
{
    return fs->xc ? xc_rd(fs, daddr, n, buf) : blk_read(fs->dev, daddr, n, buf);
}
/* metadata (journaled by the cache) */
int xfs_wr(struct xfs_fs *fs, uint64_t daddr, uint32_t n, const void *buf)
{
    if (fs->rdonly) return -EROFS;
    return fs->xc ? xc_wr(fs, daddr, n, buf, 0, 0, 0) : blk_write(fs->dev, daddr, n, buf);
}
int xfs_wr_data(struct xfs_fs *fs, uint64_t daddr, uint32_t n, const void *buf, uint64_t ino, int ordered)
{
    if (fs->rdonly) return -EROFS;
    return fs->xc ? xc_wr(fs, daddr, n, buf, 1, ino, ordered) : blk_write(fs->dev, daddr, n, buf);
}

/* ------------------------------------------------- metadata block cache */
/* the slot that holds (da, len) (*hit = 1), else the one to fill: an empty
 * one, else the oldest (every slot is looked at: drops leave holes) */
static uint32_t bc_slot(struct xfs_fs *fs, uint64_t da, uint32_t len, int *hit)
{
    uint32_t vi = 0, empty = ~0u;
    *hit = 0;
    for (uint32_t i = 0; i < KARRAY_SIZE(fs->bc); i++) {
        if (!fs->bc[i].buf) { if (empty == ~0u) empty = i; continue; }
        if (fs->bc[i].daddr == da && fs->bc[i].len == len) { *hit = 1; return i; }
        if (fs->bc[i].age < fs->bc[vi].age || !fs->bc[vi].buf) vi = i;
    }
    if (empty != ~0u) return empty;
    return vi;
}

static uint8_t *bc_fill(struct xfs_fs *fs, uint32_t vi, uint64_t da, uint32_t len)
{
    if (fs->bc[vi].buf && fs->bc[vi].len != len) { kmfree(fs->bc[vi].buf); fs->bc[vi].buf = 0; }
    if (!fs->bc[vi].buf && !(fs->bc[vi].buf = kmalloc(len))) return 0;
    fs->bc[vi].daddr = da;
    fs->bc[vi].len = len;
    fs->bc[vi].age = ++fs->bc_age;
    return fs->bc[vi].buf;
}

int xfs_rd_meta(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk, void **out)
{
    uint64_t da = xfs_fsb_to_daddr(fs, fsb);
    uint32_t len = nblk * fs->bs;
    int hit;
    uint32_t vi = bc_slot(fs, da, len, &hit);
    if (hit) {
        fs->bc[vi].age = ++fs->bc_age;
        *out = fs->bc[vi].buf;
        return 0;
    }
    uint8_t *buf = bc_fill(fs, vi, da, len);
    if (!buf) return -ENOMEM;
    int rc = xfs_rd(fs, da, len / 512, buf);
    if (rc) { kmfree(fs->bc[vi].buf); fs->bc[vi].buf = 0; return rc; }
    *out = buf;
    return 0;
}
void xfs_cache_drop(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk)
{
    uint64_t a = xfs_fsb_to_daddr(fs, fsb), b = a + (uint64_t)nblk * fs->spb;
    for (uint32_t i = 0; i < KARRAY_SIZE(fs->bc); i++)
        if (fs->bc[i].buf && fs->bc[i].daddr < b && fs->bc[i].daddr + fs->bc[i].len / 512 > a) {
            kmfree(fs->bc[i].buf);
            fs->bc[i].buf = 0;
        }
}
int xfs_wr_meta(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk, const void *buf)
{
    xfs_cache_drop(fs, fsb, nblk);
    return xfs_wr(fs, xfs_fsb_to_daddr(fs, fsb), nblk * fs->spb, buf);
}

/* a directory block, written only when its bytes changed
 * (the cache has what the disk has: every read fills it, every write of a
 * directory block goes through here or xfs_wr_meta, freed blocks are
 * dropped); kept in the cache after the write, so a big directory's next
 * change reads nothing */
int xfs_wr_meta_if(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk, const void *buf)
{
    uint64_t da = xfs_fsb_to_daddr(fs, fsb);
    uint32_t len = nblk * fs->bs;
    int hit;
    uint32_t vi = bc_slot(fs, da, len, &hit);
    if (hit && !memcmp(fs->bc[vi].buf, buf, len)) return 0;
    int rc = xfs_wr_meta(fs, fsb, nblk, buf);
    if (rc) return rc;
    vi = bc_slot(fs, da, len, &hit);
    uint8_t *c = bc_fill(fs, vi, da, len);
    if (c) memcpy(c, buf, len);
    return 0;
}

/* ------------------------------------------------------------ timestamps */
int64_t xfs_get_time(struct xfs_fs *fs, const uint8_t *raw, int off)
{
    (void)fs;
    if (get_be64(raw + 120) & DI_FLAG2_BIGTIME) return (int64_t)(get_be64(raw + off) / 1000000000ull) - 2147483648ll;
    return (int32_t)get_be32(raw + off);
}
void xfs_put_time(struct xfs_fs *fs, uint8_t *raw, int off, int64_t t)
{
    if (fs->bigtime && (get_be64(raw + 120) & DI_FLAG2_BIGTIME))
        put_be64(raw + off, (uint64_t)(t + 2147483648ll) * 1000000000ull);
    else { put_be32(raw + off, (uint32_t)t); put_be32(raw + off + 4, 0); }
}

/* ----------------------------------------------------------------- inodes */
uint16_t xfs_imode(struct xfs_ino *ip) { return get_be16(ip->raw + 2); }
uint64_t xfs_isize(struct xfs_ino *ip) { return get_be64(ip->raw + 56); }
uint32_t xfs_forksize(struct xfs_fs *fs, struct xfs_ino *ip)
{
    uint8_t fo = ip->raw[82];
    return fo ? fo * 8u : fs->inodesize - DI_CORE;
}

static int ino_valid(struct xfs_fs *fs, uint64_t ino)
{
    uint64_t agno = ino >> (fs->agblklog + fs->inopblog);
    uint64_t agbno = (ino >> fs->inopblog) & ((1ull << fs->agblklog) - 1);
    return agno < fs->agcount && agbno < fs->ag[agno].length && agbno > 0;
}
static uint64_t ino_daddr(struct xfs_fs *fs, uint64_t ino)
{
    uint32_t agno = (uint32_t)(ino >> (fs->agblklog + fs->inopblog));
    uint32_t agbno = (uint32_t)((ino >> fs->inopblog) & ((1ull << fs->agblklog) - 1));
    uint32_t idx = (uint32_t)(ino & ((1u << fs->inopblog) - 1));
    return xfs_agb_to_daddr(fs, agno, agbno) + (idx * fs->inodesize) / 512;
}

static void lru_unlink(struct xfs_fs *fs, struct xfs_ino *ip)
{
    if (ip->lprev) ip->lprev->lnext = ip->lnext; else fs->lru_head = ip->lnext;
    if (ip->lnext) ip->lnext->lprev = ip->lprev; else fs->lru_tail = ip->lprev;
    ip->lnext = ip->lprev = 0;
}
static void lru_front(struct xfs_fs *fs, struct xfs_ino *ip)
{
    ip->lnext = fs->lru_head;
    ip->lprev = 0;
    if (fs->lru_head) fs->lru_head->lprev = ip;
    fs->lru_head = ip;
    if (!fs->lru_tail) fs->lru_tail = ip;
}
static void ifree_mem(struct xfs_ino *ip)
{
    kmfree(ip->raw);
    kmfree(ip->ex);
    kmfree(ip->bmbt);
    kmfree(ip);
}
void xfs_idrop(struct xfs_fs *fs, uint64_t ino)
{
    struct xfs_ino **pp = &fs->ih[ino % KARRAY_SIZE(fs->ih)];
    while (*pp && (*pp)->ino != ino) pp = &(*pp)->hnext;
    if (!*pp) return;
    struct xfs_ino *ip = *pp;
    *pp = ip->hnext;
    lru_unlink(fs, ip);
    fs->ninodes--;
    ifree_mem(ip);
}

int xfs_iget(struct xfs_fs *fs, uint64_t ino, struct xfs_ino **out)
{
    struct xfs_ino *ip = fs->ih[ino % KARRAY_SIZE(fs->ih)];
    while (ip && ip->ino != ino) ip = ip->hnext;
    if (ip) {
        lru_unlink(fs, ip);
        lru_front(fs, ip);
        *out = ip;
        return 0;
    }
    if (!ino_valid(fs, ino)) return -EIO;
    while (fs->ninodes >= 4096 && fs->lru_tail) xfs_idrop(fs, fs->lru_tail->ino);
    ip = kzalloc(sizeof *ip);
    if (ip) ip->raw = kmalloc(fs->inodesize);
    if (!ip || !ip->raw) { if (ip) kmfree(ip); return -ENOMEM; }
    uint8_t *sec = kmalloc(fs->inodesize < 512 ? 512 : fs->inodesize);
    int rc = sec ? xfs_rd(fs, ino_daddr(fs, ino), (fs->inodesize + 511) / 512, sec) : -ENOMEM;
    if (!rc) {
        uint32_t o = fs->inodesize < 512 ? (uint32_t)((ino & ((1u << fs->inopblog) - 1)) * fs->inodesize) % 512 : 0;
        memcpy(ip->raw, sec + o, fs->inodesize);
    }
    kmfree(sec);
    if (!rc && (get_be16(ip->raw) != XFS_DINODE_MAGIC || ip->raw[4] != 3)) rc = -EIO;
    if (!rc && !crc_ok(ip->raw, fs->inodesize, 100)) {
        klog(KLOG_WARN, "xfs: inode %llu: bad CRC", (unsigned long long)ino);
        rc = -EIO;
    }
    if (rc) { ifree_mem(ip); return rc; }
    ip->ino = ino;
    ip->hnext = fs->ih[ino % KARRAY_SIZE(fs->ih)];
    fs->ih[ino % KARRAY_SIZE(fs->ih)] = ip;
    lru_front(fs, ip);
    fs->ninodes++;
    *out = ip;
    return 0;
}

int xfs_iwrite(struct xfs_fs *fs, struct xfs_ino *ip)
{
    if (fs->rdonly) return -EROFS;
    xfs_set_crc(ip->raw, fs->inodesize, 100);
    if (fs->inodesize >= 512) return xfs_wr(fs, ino_daddr(fs, ip->ino), fs->inodesize / 512, ip->raw);
    uint8_t sec[512];
    uint64_t da = ino_daddr(fs, ip->ino);
    int rc = xfs_rd(fs, da, 1, sec);
    if (rc) return rc;
    memcpy(sec + ((ip->ino & ((1u << fs->inopblog) - 1)) * fs->inodesize) % 512, ip->raw, fs->inodesize);
    return xfs_wr(fs, da, 1, sec);
}

/* ---------------------------------------------------------- extent maps */
static void ext_decode(const uint8_t *r, struct xfs_ext *e)
{
    uint64_t hi = get_be64(r), lo = get_be64(r + 8);
    e->unwritten = (uint8_t)(hi >> 63);
    e->off = (hi >> 9) & ((1ull << 54) - 1);
    e->blk = ((hi & 0x1ff) << 43) | (lo >> 21);
    e->len = (uint32_t)(lo & 0x1fffff);
}

static int ext_push(struct xfs_ino *ip, const struct xfs_ext *e)
{
    if (ip->nex == ip->capex) {
        uint32_t c = ip->capex ? ip->capex * 2 : 8;
        struct xfs_ext *n = krealloc(ip->ex, c * sizeof *n);
        if (!n) return -ENOMEM;
        ip->ex = n;
        ip->capex = c;
    }
    ip->ex[ip->nex++] = *e;
    return 0;
}

/* walk a long-form (bmbt) btree block and its children, collecting leaf records */
static int bmbt_walk(struct xfs_fs *fs, struct xfs_ino *ip, uint64_t fsb, int depth)
{
    if (depth > 8) return -EIO;
    uint8_t *b = kmalloc(fs->bs);
    if (!b) return -ENOMEM;
    int rc = xfs_rd(fs, xfs_fsb_to_daddr(fs, fsb), fs->spb, b);
    if (!rc && (get_be32(b) != XFS_BMAP_MAGIC || !crc_ok(b, fs->bs, 64))) rc = -EIO;
    if (!rc) {
        uint64_t *nb = krealloc(ip->bmbt, (ip->nbmbt + 1) * sizeof *nb);
        if (!nb) rc = -ENOMEM;
        else { ip->bmbt = nb; ip->bmbt[ip->nbmbt++] = fsb; }
    }
    uint16_t level = get_be16(b + 4), n = get_be16(b + 6);
    if (!rc && level == 0) {
        for (uint16_t i = 0; i < n && !rc; i++) {
            struct xfs_ext e;
            ext_decode(b + 72 + i * 16, &e);
            rc = ext_push(ip, &e);
        }
    } else if (!rc) {
        uint32_t mx = (fs->bs - 72) / 16;
        for (uint16_t i = 0; i < n && !rc; i++) rc = bmbt_walk(fs, ip, get_be64(b + 72 + mx * 8 + i * 8), depth + 1);
    }
    kmfree(b);
    return rc;
}

int xfs_iload_ext(struct xfs_fs *fs, struct xfs_ino *ip)
{
    if (ip->ex_loaded) return 0;
    ip->nex = 0;
    ip->nbmbt = 0;
    const uint8_t *f = ip->raw + DI_CORE;
    int rc = 0;
    if (ip->raw[5] == DI_FMT_EXTENTS) {
        uint32_t n = get_be32(ip->raw + 76);
        if (n * 16 > xfs_forksize(fs, ip)) return -EIO;
        for (uint32_t i = 0; i < n && !rc; i++) {
            struct xfs_ext e;
            ext_decode(f + i * 16, &e);
            rc = ext_push(ip, &e);
        }
    } else if (ip->raw[5] == DI_FMT_BTREE) {
        uint16_t n = get_be16(f + 2);
        uint32_t mx = (xfs_forksize(fs, ip) - 4) / 16;
        for (uint16_t i = 0; i < n && !rc; i++) rc = bmbt_walk(fs, ip, get_be64(f + 4 + mx * 8 + i * 8), 0);
    }
    if (!rc) ip->ex_loaded = 1;
    return rc;
}

uint64_t xfs_bmap(struct xfs_ino *ip, uint64_t lblk, uint64_t *run, int *unwritten)
{
    uint32_t lo = 0, hi = ip->nex;
    while (lo < hi) {                       /* first extent ending after lblk */
        uint32_t mid = (lo + hi) / 2;
        if (ip->ex[mid].off + ip->ex[mid].len <= lblk) lo = mid + 1; else hi = mid;
    }
    if (lo < ip->nex && ip->ex[lo].off <= lblk) {
        struct xfs_ext *e = &ip->ex[lo];
        if (run) *run = e->off + e->len - lblk;
        if (unwritten) *unwritten = e->unwritten;
        return e->blk + (lblk - e->off);
    }
    if (run) *run = lo < ip->nex ? ip->ex[lo].off - lblk : ~0ull >> 1;
    if (unwritten) *unwritten = 0;
    return NULLFSBLOCK;
}

/* ------------------------------------------------------------ file read */
/* want blocks from lb of the file (at pb, run blocks there) are
 * read next: how far to read ahead.  In order (the block before it is cached, or it
 * is the first one): twice xc_near() (256 KiB at first), then twice as much
 * each time, up to 1 MiB; else that much once.  The end of a file may bring
 * along what follows on the disk, up to xc_near(): files written together are
 * mostly read together. */
#define RA_MAX  256
static void ra_hint(struct xfs_fs *fs, struct xfs_ino *ip, uint64_t lb, uint64_t pb, uint64_t run, uint32_t want)
{
    uint64_t da = xfs_fsb_to_daddr(fs, pb), prev;
    if (!fs->xc || xc_has(fs, da)) return;
    int seq = !lb || ((prev = xfs_bmap(ip, lb - 1, 0, 0)) != NULLFSBLOCK && xc_has(fs, xfs_fsb_to_daddr(fs, prev)));
    uint32_t near = xc_near(fs);
    if (ip->advice == XFS_ADV_RANDOM) ip->ra_win = 4;
    else if (!seq || !ip->ra_win || !lb) ip->ra_win = ip->advice == XFS_ADV_SEQ ? RA_MAX / 2 : near + (want > near ? want : near);
    else if (ip->ra_win < RA_MAX) ip->ra_win *= 2;
    uint64_t left = ((xfs_isize(ip) + fs->bs - 1) >> fs->blocklog) - lb;
    if (run > left) run = left;
    if (run < near && ip->advice != XFS_ADV_RANDOM) run = near;
    xc_ra(fs, ip->ra_win, da + run * fs->spb);
}
/* posix_fadvise's SEQUENTIAL, RANDOM, NORMAL (linux.ko; ours holds for the file, not for one open of it) */
int xfs_advise(struct vfs_mnt *m, uint64_t ino, int advice)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    if (advice < XFS_ADV_NORMAL || advice > XFS_ADV_SEQ) return -EINVAL;
    xfs_oplock(fs);
    int rc = xfs_iget(fs, ino, &ip);
    if (!rc) { ip->advice = (uint8_t)advice; ip->ra_win = 0; }
    xfs_opunlock(fs);
    return rc;
}

static ssize_t iread(struct xfs_fs *fs, struct xfs_ino *ip, void *buf, size_t n, uint64_t off)
{
    uint64_t size = xfs_isize(ip);
    if (off >= size) return 0;
    if (n > size - off) n = (size_t)(size - off);
    if (ip->raw[5] == DI_FMT_LOCAL) {
        memcpy(buf, ip->raw + DI_CORE + off, n);
        return (ssize_t)n;
    }
    int rc = xfs_iload_ext(fs, ip);
    if (rc) return rc;
    uint8_t *o = buf, *tmp = 0;
    size_t left = n;
    while (left) {
        uint64_t lb = off >> fs->blocklog, run;
        uint32_t boff = (uint32_t)(off & (fs->bs - 1));
        int unw;
        uint64_t pb = xfs_bmap(ip, lb, &run, &unw);
        uint64_t bytes = run << fs->blocklog;
        if (bytes - boff < bytes && bytes - boff > left) bytes = left + boff;
        size_t k = (size_t)(bytes - boff < left ? bytes - boff : left);
        /* an unaligned read went block by block (each piece after the
         * first was not a whole number of blocks): whole blocks go straight in,
         * only a partial first or last block goes through tmp */
        if (pb != NULLFSBLOCK && !unw && !boff && k > fs->bs) k &= ~(size_t)(fs->bs - 1);
        if (pb == NULLFSBLOCK || unw) memset(o, 0, k);
        else if (!boff && !(k & (fs->bs - 1))) {
            /* whole blocks straight into the caller's buffer, 1 MiB at a time */
            size_t done = 0;
            while (done < k && !rc) {
                size_t c = k - done > (1u << 20) ? (1u << 20) : k - done;
                ra_hint(fs, ip, lb + (done >> fs->blocklog), pb + (done >> fs->blocklog), run - (done >> fs->blocklog),
                        (uint32_t)(c >> fs->blocklog));
                rc = xfs_rd(fs, xfs_fsb_to_daddr(fs, pb + (done >> fs->blocklog)), (uint32_t)(c / 512), o + done);
                done += c;
            }
        } else {
            if (!tmp && !(tmp = kmalloc(fs->bs))) return -ENOMEM;
            k = fs->bs - boff < k ? fs->bs - boff : k;
            ra_hint(fs, ip, lb, pb, run, 1);
            rc = xfs_rd(fs, xfs_fsb_to_daddr(fs, pb), fs->spb, tmp);
            if (!rc) memcpy(o, tmp + boff, k);
        }
        if (rc) { kmfree(tmp); return rc; }
        o += k; off += k; left -= k;
    }
    kmfree(tmp);
    return (ssize_t)n;
}

/* ------------------------------------------------------------ directories */
uint32_t xfs_dahash(const char *name, size_t len)
{
    const uint8_t *n = (const uint8_t *)name;
    uint32_t h = 0;
#define ROL(x, k) (((x) << (k)) | ((x) >> (32 - (k))))
    for (; len >= 4; len -= 4, n += 4) h = (uint32_t)n[0] << 21 ^ (uint32_t)n[1] << 14 ^ (uint32_t)n[2] << 7 ^ n[3] ^ ROL(h, 28);
    switch (len) {
    case 3: return (uint32_t)n[0] << 14 ^ (uint32_t)n[1] << 7 ^ n[2] ^ ROL(h, 21);
    case 2: return (uint32_t)n[0] << 7 ^ n[1] ^ ROL(h, 14);
    case 1: return n[0] ^ ROL(h, 7);
    default: return h;
    }
#undef ROL
}

/* 0 short form, 1 block, 2 leaf, 3 node */
int xfs_dir_form(struct xfs_fs *fs, struct xfs_ino *dp)
{
    if (dp->raw[5] == DI_FMT_LOCAL) return 0;
    if (xfs_iload_ext(fs, dp)) return -1;
    uint64_t leafblk = DIR_LEAF_OFFSET >> fs->blocklog;
    if (xfs_isize(dp) == fs->dirbs && xfs_bmap(dp, leafblk, 0, 0) == NULLFSBLOCK) return 1;
    uint64_t pb = xfs_bmap(dp, leafblk, 0, 0);
    if (pb == NULLFSBLOCK) return 1;
    void *b;
    if (xfs_rd_meta(fs, pb, 1u << fs->dirblklog, &b)) return -1;
    return get_be16((uint8_t *)b + 8) == XFS_DIR3_LEAF1 ? 2 : 3;
}

/* one directory block (dirbs bytes) at directory block number db: in *out
 * (the cache's buffer; valid until the next cache call) */
static int dblock(struct xfs_fs *fs, struct xfs_ino *dp, uint64_t db, uint8_t **out)
{
    uint64_t lb = db << fs->dirblklog, run;
    uint64_t pb = xfs_bmap(dp, lb, &run, 0);
    if (pb == NULLFSBLOCK) return -ENOENT;
    if (run < (1u << fs->dirblklog)) return -EIO;          /* split directory block: not handled */
    void *b;
    int rc = xfs_rd_meta(fs, pb, 1u << fs->dirblklog, &b);
    if (rc) return rc;
    uint32_t m = get_be32(b);
    if (m != XFS_DIR3_BLOCK && m != XFS_DIR3_DATA) return -EIO;
    *out = b;
    return 0;
}

/* walk entries of a data/block block from byte off; calls fn for each real
 * entry; stops when fn returns nonzero (returned) */
static uint32_t dblock_end(struct xfs_fs *fs, const uint8_t *b)
{
    if (get_be32(b) == XFS_DIR3_BLOCK) {
        uint32_t count = get_be32(b + fs->dirbs - 8);
        return fs->dirbs - 8 - count * 8;
    }
    return fs->dirbs;
}
static uint32_t dent_size(struct xfs_fs *fs, uint32_t nl) { return (8 + 1 + nl + (fs->ftype ? 1 : 0) + 2 + 7) & ~7u; }

/* next real entry at or after *pos in block b; 0 at the end */
static int dblock_next(struct xfs_fs *fs, const uint8_t *b, uint32_t *pos, struct xfs_dent *e)
{
    uint32_t end = dblock_end(fs, b), p = *pos < DIR3_HDR ? DIR3_HDR : *pos;
    while (p + 8 <= end) {
        if (get_be16(b + p) == 0xffff) {
            uint16_t l = get_be16(b + p + 2);
            if (l < 8 || (l & 7)) return -EIO;
            p += l;
            continue;
        }
        e->ino = get_be64(b + p);
        e->nlen = b[p + 8];
        if (!e->nlen) return -EIO;
        memcpy(e->name, b + p + 9, e->nlen);
        e->name[e->nlen] = 0;
        e->ftype = fs->ftype ? b[p + 9 + e->nlen] : 0;
        p += dent_size(fs, e->nlen);
        *pos = p;
        return 1;
    }
    *pos = p;
    return 0;
}

/* short form: entry i (0..count-1); 0 past the end */
static int sf_entry(struct xfs_fs *fs, struct xfs_ino *dp, uint32_t idx, struct xfs_dent *e, uint64_t *parent)
{
    const uint8_t *f = dp->raw + DI_CORE;
    uint32_t count = f[0], i8 = f[1], isz = i8 ? 8 : 4, p = 2 + isz;
    uint32_t lim = (uint32_t)xfs_isize(dp);
    if (lim > xfs_forksize(fs, dp)) return -EIO;
    if (parent) *parent = i8 ? get_be64(f + 2) : get_be32(f + 2);
    for (uint32_t i = 0; i < count; i++) {
        if (p + 3 > lim) return -EIO;
        uint32_t nl = f[p];
        const uint8_t *q = f + p + 3;
        uint32_t esz = 3 + nl + (fs->ftype ? 1 : 0) + isz;
        if (p + esz > lim) return -EIO;
        if (i == idx) {
            e->nlen = (uint8_t)nl;
            memcpy(e->name, q, nl);
            e->name[nl] = 0;
            e->ftype = fs->ftype ? q[nl] : 0;
            q += nl + (fs->ftype ? 1 : 0);
            e->ino = i8 ? get_be64(q) : get_be32(q);
            return 1;
        }
        p += esz;
    }
    return 0;
}

static uint64_t ndata_blocks(struct xfs_fs *fs, struct xfs_ino *dp)
{
    return (xfs_isize(dp) + fs->dirbs - 1) >> (fs->blocklog + fs->dirblklog);
}

/* readdir step: cookie = entry index (short form) or byte position in the
 * data space; "." and ".." are skipped */
static int dir_next(struct xfs_fs *fs, struct xfs_ino *dp, uint64_t *cookie, struct xfs_dent *e)
{
    if (dp->raw[5] == DI_FMT_LOCAL) {
        int r = sf_entry(fs, dp, (uint32_t)*cookie, e, 0);
        if (r > 0) (*cookie)++;
        return r;
    }
    int rc = xfs_iload_ext(fs, dp);
    if (rc) return rc;
    uint64_t nb = ndata_blocks(fs, dp);
    for (;;) {
        uint64_t db = *cookie / fs->dirbs;
        uint32_t pos = (uint32_t)(*cookie % fs->dirbs);
        if (db >= nb) return 0;
        uint8_t *b;
        rc = dblock(fs, dp, db, &b);
        if (rc == -ENOENT) { *cookie = (db + 1) * fs->dirbs; continue; }
        if (rc) return rc;
        rc = dblock_next(fs, b, &pos, e);
        if (rc < 0) return rc;
        if (!rc) { *cookie = (db + 1) * fs->dirbs; continue; }
        *cookie = db * fs->dirbs + pos;
        if ((e->nlen == 1 && e->name[0] == '.') || (e->nlen == 2 && e->name[0] == '.' && e->name[1] == '.'))
            continue;
        return 1;
    }
}

int xfs_dir_lookup(struct xfs_fs *fs, struct xfs_ino *dp, const char *name, size_t nlen, uint64_t *ino, uint8_t *ftype)
{
    struct xfs_dent *e = kmalloc(sizeof *e);
    if (!e) return -ENOMEM;
    uint64_t cookie = 0, parent = 0;
    int rc;
    if (nlen == 2 && name[0] == '.' && name[1] == '.') {
        if (dp->raw[5] == DI_FMT_LOCAL) { sf_entry(fs, dp, ~0u, e, &parent); *ino = parent; kmfree(e); return 0; }
    }
    if (dp->raw[5] != DI_FMT_LOCAL && nlen <= 2 && name[0] == '.' && (nlen == 1 || name[1] == '.')) {
        /* "." and ".." are real entries in the first block */
        uint8_t *b;
        uint32_t pos = 0;
        if ((rc = xfs_iload_ext(fs, dp)) || (rc = dblock(fs, dp, 0, &b))) { kmfree(e); return rc; }
        while ((rc = dblock_next(fs, b, &pos, e)) > 0)
            if (e->nlen == nlen && !memcmp(e->name, name, nlen)) { *ino = e->ino; kmfree(e); return 0; }
        kmfree(e);
        return -ENOENT;
    }
    while ((rc = dir_next(fs, dp, &cookie, e)) > 0)
        if (e->nlen == nlen && !memcmp(e->name, name, nlen)) {
            *ino = e->ino;
            if (ftype) *ftype = e->ftype;
            kmfree(e);
            return 0;
        }
    kmfree(e);
    return rc < 0 ? rc : -ENOENT;
}

int xfs_dir_list(struct xfs_fs *fs, struct xfs_ino *dp, struct xfs_dent **out, uint32_t *n, uint64_t *parent)
{
    struct xfs_dent *v = 0, e;
    uint32_t cnt = 0, cap = 0;
    uint64_t cookie = 0;
    int rc;
    if (dp->raw[5] == DI_FMT_LOCAL) sf_entry(fs, dp, ~0u, &e, parent);
    else if ((rc = xfs_dir_lookup(fs, dp, "..", 2, parent, 0))) return rc;
    while ((rc = dir_next(fs, dp, &cookie, &e)) > 0) {
        if (cnt == cap) {
            cap = cap ? cap * 2 : 16;
            struct xfs_dent *nv = krealloc(v, cap * sizeof *nv);
            if (!nv) { kmfree(v); return -ENOMEM; }
            v = nv;
        }
        v[cnt++] = e;
    }
    if (rc < 0) { kmfree(v); return rc; }
    *out = v;
    *n = cnt;
    return 0;
}

/* --------------------------------------------------------- VFS read ops */
static int ftype_dt(uint16_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFDIR: return VFS_DT_DIR;
    case S_IFLNK: return VFS_DT_LNK;
    case S_IFCHR: return VFS_DT_CHR;
    case S_IFBLK: return VFS_DT_BLK;
    case S_IFIFO: return VFS_DT_FIFO;
    default: return VFS_DT_REG;
    }
}

int xr_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, uint64_t *ino)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *dp;
    int rc = xfs_iget(fs, dir, &dp);
    if (rc) return rc;
    if (!S_ISDIR(xfs_imode(dp))) return -ENOTDIR;
    if (l == 1 && name[0] == '.') { *ino = dir; return 0; }
    return xfs_dir_lookup(fs, dp, name, l, ino, 0);
}

int xr_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    const uint8_t *r = ip->raw;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->mode = get_be16(r + 2);
    st->nlink = get_be32(r + 16);
    st->uid = get_be32(r + 8);
    st->gid = get_be32(r + 12);
    st->size = get_be64(r + 56);
    st->atime = xfs_get_time(fs, r, 32);
    st->mtime = xfs_get_time(fs, r, 40);
    st->ctime = xfs_get_time(fs, r, 48);
    st->blksize = fs->bs;
    st->blocks = get_be64(r + 64) * fs->spb;
    if (r[5] == DI_FMT_DEV) {
        uint32_t d = get_be32(r + DI_CORE);
        st->rdev = ((d >> 18) & 0x3fff) << 8 | (d & 0x3ffff);
    }
    return 0;
}

ssize_t xr_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (S_ISDIR(xfs_imode(ip))) return -EISDIR;
    return iread(fs, ip, buf, n, off);
}

int xr_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *dp;
    int rc = xfs_iget(fs, dir, &dp);
    if (rc) return rc;
    if (!S_ISDIR(xfs_imode(dp))) return -ENOTDIR;
    struct xfs_dent *e = kmalloc(sizeof *e);
    if (!e) return -ENOMEM;
    rc = dir_next(fs, dp, cookie, e);
    if (rc > 0) {
        out->ino = e->ino;
        static const uint8_t dt[8] = { 0, VFS_DT_REG, VFS_DT_DIR, VFS_DT_CHR, VFS_DT_BLK, VFS_DT_FIFO, 12, VFS_DT_LNK };
        out->type = e->ftype < 8 ? dt[e->ftype] : 0;
        if (!out->type) {
            struct xfs_ino *ip;
            out->type = xfs_iget(fs, e->ino, &ip) ? VFS_DT_UNKNOWN : (uint8_t)ftype_dt(xfs_imode(ip));
        }
        strlcpy(out->name, e->name, sizeof out->name);
    }
    kmfree(e);
    return rc;
}

ssize_t xr_readlink(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (!S_ISLNK(xfs_imode(ip))) return -EINVAL;
    uint64_t size = xfs_isize(ip);
    if (size > 1024) return -EIO;
    if (size > cap) size = cap;
    if (ip->raw[5] == DI_FMT_LOCAL) { memcpy(buf, ip->raw + DI_CORE, size); return (ssize_t)size; }
    if ((rc = xfs_iload_ext(fs, ip))) return rc;
    /* remote: each block starts with a 56-byte XSLM header */
    uint8_t *b = kmalloc(fs->bs);
    if (!b) return -ENOMEM;
    size_t got = 0;
    for (uint64_t lb = 0; got < size && lb < 4; lb++) {
        uint64_t pb = xfs_bmap(ip, lb, 0, 0);
        if (pb == NULLFSBLOCK || (rc = xfs_rd(fs, xfs_fsb_to_daddr(fs, pb), fs->spb, b))) { rc = rc ? rc : -EIO; break; }
        if (get_be32(b) != XFS_SYMLINK_MAGIC) { rc = -EIO; break; }
        uint32_t bytes = get_be32(b + 8);
        if (bytes > fs->bs - 56) { rc = -EIO; break; }
        if (bytes > size - got) bytes = (uint32_t)(size - got);
        memcpy(buf + got, b + 56, bytes);
        got += bytes;
    }
    kmfree(b);
    return rc ? rc : (ssize_t)got;
}

int xr_statfs(struct vfs_mnt *m, struct vfs_statfs *o)
{
    struct xfs_fs *fs = XFS(m);
    xfs_sb_counters(fs);
    o->bsize = fs->bs;
    o->blocks = fs->dblocks - (fs->logstart ? fs->logblocks : 0);
    o->bfree = o->bavail = fs->fdblocks;
    o->files = fs->icount + fs->fdblocks * fs->inopblock;
    o->ffree = fs->ifree + fs->fdblocks * fs->inopblock;
    strlcpy(o->fstype, "xfs", sizeof o->fstype);
    return 0;
}

/* ------------------------------------------------------------- the log */
static uint32_t log_cycle(struct xfs_fs *fs, uint64_t sec, uint8_t *b)
{
    if (xfs_rd(fs, xfs_fsb_to_daddr(fs, fs->logstart) + sec, 1, b)) return 0xffffffffu;
    return get_be32(b) == 0xFEEDBABEu ? get_be32(b + 4) : get_be32(b);
}

/* 1 when the last record before the head is an unmount record ending at it;
 * *headp: the head (sectors into the log) */
static int log_clean(struct xfs_fs *fs, uint64_t *headp)
{
    if (!fs->logstart) return 0;                  /* external log: not handled */
    uint8_t *b = kmalloc(512);
    if (!b) return 0;
    uint64_t n = (uint64_t)fs->logblocks * fs->spb, head;
    uint32_t c0 = log_cycle(fs, 0, b), cl = log_cycle(fs, n - 1, b);
    int clean = 0;
    if (c0 == 0xffffffffu || cl == 0xffffffffu || c0 == 0) goto out;
    if (cl == c0) head = 0;
    else {
        uint64_t lo = 0, hi = n - 1;             /* cycle(lo) == c0, cycle(hi) != c0 */
        while (hi - lo > 1) {
            uint64_t mid = (lo + hi) / 2;
            uint32_t c = log_cycle(fs, mid, b);
            if (c == 0xffffffffu) goto out;
            if (c == c0) lo = mid; else hi = mid;
        }
        head = hi;
    }
    *headp = head;
    /* the record header before the head */
    for (uint64_t back = 1; back <= 2048 && back <= n; back++) {
        uint64_t s = (head + n - back) % n;
        if (log_cycle(fs, s, b) == 0xffffffffu) break;
        if (get_be32(b) != 0xFEEDBABEu) continue;
        uint32_t hlen = get_be32(b + 12), nops = get_be32(b + 40);
        uint32_t hsize = get_be32(b + 320), ver = get_be32(b + 8);
        uint32_t hblks = (ver & 2) && hsize > 32768 ? (hsize + 32767) / 32768 : 1;
        uint64_t after = (s + hblks + (hlen + 511) / 512) % n;
        if (after != head % n || nops != 1) break;
        if (log_cycle(fs, (s + hblks) % n, b) == 0xffffffffu) break;
        clean = (b[9] & 0x20) != 0;               /* XLOG_UNMOUNT_TRANS */
        break;
    }
out:
    kmfree(b);
    return clean;
}

/* ----------------------------------------------------------------- mount */
static int sb_parse(struct xfs_fs *fs, const uint8_t *sb, char *why, size_t wcap)
{
    if (get_be32(sb) != XFS_SB_MAGIC) { ksnprintf(why, wcap, "no XFS superblock"); return -EINVAL; }
    if ((get_be16(sb + 100) & XFS_SB_VERSION_NUMBITS) != 5) {
        ksnprintf(why, wcap, "unsupported version %u (only v5)", get_be16(sb + 100) & 15);
        return -EINVAL;
    }
    fs->bs = get_be32(sb + 4);
    fs->dblocks = get_be64(sb + 8);
    memcpy(fs->uuid, sb + 32, 16);
    fs->logstart = get_be64(sb + 48);
    fs->rootino = get_be64(sb + 56);
    fs->agblocks = get_be32(sb + 84);
    fs->agcount = get_be32(sb + 88);
    fs->logblocks = get_be32(sb + 96);
    fs->sectsize = get_be16(sb + 102);
    fs->inodesize = get_be16(sb + 104);
    fs->inopblock = get_be16(sb + 106);
    fs->blocklog = sb[120];
    fs->inopblog = sb[123];
    fs->agblklog = sb[124];
    fs->icount = get_be64(sb + 128);
    fs->ifree = get_be64(sb + 136);
    fs->fdblocks = get_be64(sb + 144);
    fs->inoalignmt = get_be32(sb + 180);
    fs->dirblklog = sb[192];
    fs->ro_compat = get_be32(sb + 212);
    fs->incompat = get_be32(sb + 216);
    if (fs->incompat & IN_META_UUID) memcpy(fs->uuid, sb + 248, 16);
    if (fs->bs < 512 || fs->bs > 65536 || (fs->bs & (fs->bs - 1)) || (1u << fs->blocklog) != fs->bs ||
        fs->sectsize < 512 || fs->inodesize < 512 || fs->inodesize > 2048 || !fs->agcount ||
        fs->agcount > 64 || fs->agblocks < 64 || (1u << fs->inopblog) != fs->inopblock ||
        fs->inopblock * fs->inodesize != fs->bs || fs->agblklog > 31 || fs->dirblklog > 4) {
        ksnprintf(why, wcap, "superblock geometry not supported");
        return -EINVAL;
    }
    if (!crc_ok(sb, fs->sectsize > 512 ? 512 : fs->sectsize, 224) && fs->sectsize <= 512) {
        ksnprintf(why, wcap, "superblock CRC mismatch");
        return -EINVAL;
    }
    fs->spb = fs->bs / 512;
    fs->dirbs = fs->bs << fs->dirblklog;
    fs->finobt = !!(fs->ro_compat & RO_FINOBT);
    fs->inobtcnt = !!(fs->ro_compat & RO_INOBTCNT);
    fs->spinodes = !!(fs->incompat & IN_SPINODES);
    fs->bigtime = !!(fs->incompat & IN_BIGTIME);
    fs->ftype = !!(fs->incompat & IN_FTYPE);
    return 0;
}

int xfs_probe(blk_dev *d, char *buf, size_t cap)
{
    uint8_t *sb = kmalloc(512);
    if (!sb) return -ENOMEM;
    int rc = blk_read(d, 0, 1, sb);
    if (!rc && get_be32(sb) != XFS_SB_MAGIC) rc = -ENOENT;
    if (!rc) {
        char label[13], uu[40];
        memcpy(label, sb + 108, 12);
        label[12] = 0;
        const uint8_t *u = sb + 32;
        ksnprintf(uu, sizeof uu, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        ksnprintf(buf, cap, "%s%s%s%sUUID=\"%s\" BLOCK_SIZE=\"%u\" TYPE=\"xfs\"", label[0] ? "LABEL=\"" : "",
                  label, label[0] ? "\"" : "", label[0] ? " " : "", uu, get_be32(sb + 4));
    }
    kmfree(sb);
    return rc;
}

/* ---- the updater's check after disk trouble (pkg.c via
 * xfs_check_disk).  What this file system keeps in memory as written --
 * every cached inode (written whole by xfs_iwrite) and every loaded AG's AGF
 * and AGI (rewritten whole) -- compared with what the disk returns now: a
 * write the drive acknowledged and then lost (a write cache dropped in a port
 * reset) shows up here.  File data and directories are checked by reading
 * the files back (pkg.c).  Nothing here frees or changes anything; a
 * difference must persist over three reads 50 ms apart, so a change another
 * task is making is not counted. */
static struct xfs_fs *live_fs[8];

static void live_set(struct xfs_fs *fs, int on)
{
    for (int i = 0; i < 8; i++)
        if (on ? !live_fs[i] : live_fs[i] == fs) { live_fs[i] = on ? fs : 0; return; }
}

/* the bytes at daddr+off (len) against mem: 1 the same, 0 not, <0 error.
 * ino != 0: mem is that cached inode's bytes, looked up under
 * the lock each time (taking the lock may sleep, and the inode may be dropped
 * meanwhile: then 1) */
static int disk_same(struct xfs_fs *fs, uint64_t daddr, uint32_t off, const uint8_t *mem, uint32_t len, uint64_t ino)
{
    uint32_t secs = (off + len + 511) / 512;
    uint8_t *cp = kmalloc(len), *dk = kmalloc((size_t)secs * 512);
    int rc = cp && dk ? 0 : -ENOMEM;
    for (int t = 0; t < 3 && !rc; t++) {
        if (t) task_sleep_ms(50);
        xfs_oplock(fs);
        if (ino) {
            struct xfs_ino *ip = fs->ih[ino % KARRAY_SIZE(fs->ih)];
            while (ip && ip->ino != ino) ip = ip->hnext;
            if (!ip) { xfs_opunlock(fs); rc = 1; break; }
            mem = ip->raw;
        }
        memcpy(cp, mem, len);
        rc = fs->xc ? xc_rd_disk(fs, daddr, secs, dk) : xfs_rd(fs, daddr, secs, dk);
        xfs_opunlock(fs);
        if (rc) break;
        if (!memcmp(dk + off, cp, len)) { rc = 1; break; }
    }
    kmfree(cp);
    kmfree(dk);
    return rc;
}

int xfs_check_disk(uint32_t *checked, char *why, size_t cap)
{
    int bad = 0;
    *checked = 0;
    for (int k = 0; k < 8; k++) {
        struct xfs_fs *fs = live_fs[k];
        if (!fs || fs->rdonly) continue;
        uint32_t n = 0, cnt = fs->ninodes;
        uint64_t *inos = kmalloc(((size_t)cnt + 1) * sizeof *inos);
        if (!inos) return -ENOMEM;
        for (struct xfs_ino *ip = fs->lru_head; ip && n < cnt; ip = ip->lnext) inos[n++] = ip->ino;
        for (uint32_t i = 0; i < n; i++) {
            struct xfs_ino *ip = fs->ih[inos[i] % KARRAY_SIZE(fs->ih)];
            while (ip && ip->ino != inos[i]) ip = ip->hnext;
            if (!ip) continue;                                  /* dropped meanwhile */
            uint32_t off = (uint32_t)(((inos[i] & ((1u << fs->inopblog) - 1)) * fs->inodesize) % 512);
            int r = disk_same(fs, ino_daddr(fs, inos[i]), fs->inodesize < 512 ? off : 0, ip->raw, fs->inodesize, inos[i]);
            (*checked)++;
            if (r == 1) continue;
            if (!bad++) ksnprintf(why, cap, "%s: inode %llu %s", fs->dev->name, (unsigned long long)inos[i],
                                  r < 0 ? "cannot be read" : "is not on the disk as written");
            klog(KLOG_ERR, "xfs: check: %s: inode %llu %s", fs->dev->name, (unsigned long long)inos[i],
                 r < 0 ? kstrerror(r) : "differs from what was written");
        }
        kmfree(inos);
        for (uint32_t a = 0; a < fs->agcount; a++) {
            struct xfs_ag *ag = &fs->ag[a];
            if (!ag->loaded || !ag->agf_raw || !ag->agi_raw) continue;
            uint64_t base = xfs_agb_to_daddr(fs, a, 0);
            for (int h = 1; h <= 2; h++) {
                int r = disk_same(fs, base + (uint64_t)h * (fs->sectsize / 512), 0, h == 1 ? ag->agf_raw : ag->agi_raw,
                                  fs->sectsize, 0);
                (*checked)++;
                if (r == 1) continue;
                if (!bad++) ksnprintf(why, cap, "%s: AG %u's %s is not on the disk as written", fs->dev->name, a,
                                      h == 1 ? "AGF" : "AGI");
                klog(KLOG_ERR, "xfs: check: %s: AG %u %s %s", fs->dev->name, a, h == 1 ? "AGF" : "AGI",
                     r < 0 ? kstrerror(r) : "differs from what was written");
            }
        }
    }
    return bad;
}

static void fs_free(struct xfs_fs *fs)
{
    live_set(fs, 0);
    for (uint32_t i = 0; fs->ag && i < fs->agcount; i++) {
        struct xfs_ag *a = &fs->ag[i];
        kmfree(a->fr); kmfree(a->ir); kmfree(a->agfl); kmfree(a->agf_raw); kmfree(a->agi_raw);
        for (int t = 0; t < 4; t++) kmfree(a->tb[t]);
    }
    kmfree(fs->ag);
    while (fs->lru_head) xfs_idrop(fs, fs->lru_head->ino);
    for (uint32_t i = 0; i < KARRAY_SIZE(fs->bc); i++) kmfree(fs->bc[i].buf);
    kmfree(fs->zero);
    kmfree(fs);
}

int xr_unmount(struct vfs_mnt *m)
{
    struct xfs_fs *fs = XFS(m);
    if (xc_quiet(fs)) return -EBUSY;
    xc_unmount(fs);                 /* commit, checkpoint: nothing left in the journal */
    if (!fs->rdonly) {
        xfs_sb_write(fs);
        blk_flush(fs->dev);
    }
    fs_free(fs);
    return 0;
}

int xr_sync(struct vfs_mnt *m)
{
    struct xfs_fs *fs = XFS(m);
    if (fs->rdonly) return 0;
    if (fs->xc) {
        xfs_oplock(fs);
        int r0 = xfs_sb_write(fs);
        xfs_opunlock(fs);
        int r1 = xc_sync(fs);
        return r0 ? r0 : r1;
    }
    int rc = xfs_sb_write(fs);
    int r2 = blk_flush(fs->dev);
    return rc ? rc : r2;
}

/* fsync / fdatasync.  With the journal (xfs_cache.c):
 * the file's dirty data and the operations so far go into a commit.  A FLUSH
 * CACHE is drive-wide and costs ~150 ms on the test laptop's disk whatever is
 * written, so by default (xfs.fsync=0) fsync returns at once and the commit
 * (crash-safe: whole operations or none) follows within 1 s, one for all the
 * fsyncs of that second.  xfs.fsync=1: fsync waits for its commit (fsyncs
 * that come in meanwhile share the next one).  Without the journal (a log
 * Linux wrote): the lazy flush (a sync at most every 2 s), or with
 * xfs.fsync=1 a full sync per call. */
static volatile int fsync_pending;
static int fsync_mode = -1;
static int flusher;
static void fsync_flusher(void *arg)
{
    (void)arg;
    for (;;) {
        task_sleep_ms(2000);
#ifdef XFS_MODULE
        /* the module's task ends with the last XFS mount */
        int any = 0;
        for (int i = 0; i < 8; i++) if (live_fs[i]) any = 1;
        if (!any && !fsync_pending) { flusher = 0; return; }
#endif
        if (!fsync_pending) continue;
        fsync_pending = 0;
        vfs_sync();
    }
}
int xfs_fsync(struct vfs_mnt *m, uint64_t ino)
{
    struct xfs_fs *fs = XFS(m);
    if (fs->rdonly) return 0;
    if (fsync_mode < 0) fsync_mode = (int)kcmdline_int("xfs.fsync", 0);
    if (xc_journaled(fs)) return xc_fsync(fs, ino, fsync_mode > 0);
    if (fsync_mode > 0) return xr_sync(m);
#ifdef XFS_MODULE
    if (!flusher) flusher = XFS_TASK("fsflush", fsync_flusher, 16384) < 0 ? -1 : 1;
#else
    if (!flusher) flusher = task_spawn("fsflush", fsync_flusher, 0, 16384) < 0 ? -1 : 1;
#endif
    if (flusher < 0) return xr_sync(m);
    fsync_pending = 1;
    return 0;
}

int xfs_mount(struct vfs_mnt *m, blk_dev *dev)
{
    struct xfs_fs *fs = kzalloc(sizeof *fs);
    char why[96];
    if (!fs) return -ENOMEM;
    fs->dev = dev;
    int rc = blk_read(dev, 0, 1, fs->sb);
    if (rc) { kmfree(fs); return rc; }
    if ((rc = sb_parse(fs, fs->sb, why, sizeof why))) {
        if (get_be32(fs->sb) == XFS_SB_MAGIC) klog(KLOG_WARN, "xfs: %s: %s", dev->name, why);
        kmfree(fs);
        return rc;
    }
    uint32_t unk_in = fs->incompat & ~XFS_IN_KNOWN, unk_ro = fs->ro_compat & ~XFS_RO_KNOWN;
    if (unk_in) {
        klog(KLOG_WARN, "xfs: unsupported feature %x", unk_in);
        kmfree(fs);
        return -EINVAL;
    }
    fs->rdonly = (m->flags & VFS_MNT_RDONLY) != 0;
    if (unk_ro && !fs->rdonly) {
        klog(KLOG_WARN, "xfs: %s: read-only feature %x not supported for writing; mounted read-only", dev->name, unk_ro);
        fs->rdonly = 1;
    }
    if (fs->sectsize != 512 && !fs->rdonly) {
        klog(KLOG_WARN, "xfs: %s: %u-byte sectors; mounted read-only", dev->name, fs->sectsize);
        fs->rdonly = 1;
    }
    if (get_be32(fs->sb + 220) && !fs->rdonly) {
        klog(KLOG_WARN, "xfs: %s: log feature %x; mounted read-only", dev->name, get_be32(fs->sb + 220));
        fs->rdonly = 1;
    }
    if (dev->sectors < fs->dblocks * fs->spb) {
        klog(KLOG_WARN, "xfs: %s: file system (%llu blocks) is bigger than the device", dev->name,
             (unsigned long long)fs->dblocks);
        kmfree(fs);
        return -EINVAL;
    }
    fs->ag = kzalloc(fs->agcount * sizeof *fs->ag);
    fs->zero = kzalloc(fs->bs);
    if (!fs->ag || !fs->zero) { fs_free(fs); return -ENOMEM; }
    for (uint32_t i = 0; i < fs->agcount; i++) {
        fs->ag[i].agno = i;
        fs->ag[i].length = i == fs->agcount - 1 ? (uint32_t)(fs->dblocks - (uint64_t)i * fs->agblocks) : fs->agblocks;
    }
    uint64_t log_head = ~0ull;
    if (!log_clean(fs, &log_head)) {
        if (!fs->rdonly) klog(KLOG_WARN, "xfs: log not clean, mounted read-only");
        fs->rdonly = 1;
    }
    /* the write-back cache; a journal left by a crash is replayed here */
    if (xc_mount(fs, m, log_head)) {
        klog(KLOG_ERR, "xfs: %s: mounted read-only (the journal could not be replayed)", dev->name);
        fs->rdonly = 1;
    }
    /* the root must be a directory */
    struct xfs_ino *rip;
    if ((rc = xfs_iget(fs, fs->rootino, &rip)) || !S_ISDIR(xfs_imode(rip))) {
        klog(KLOG_WARN, "xfs: %s: cannot read the root directory", dev->name);
        fs_free(fs);
        return rc ? rc : -EIO;
    }
    if (fs->rdonly) m->flags |= VFS_MNT_RDONLY;
    else {
        /* writing: the per-AG free space and inode chunks into memory */
        for (uint32_t i = 0; i < fs->agcount && !rc; i++) rc = xfs_ag_load(fs, i);
        if (rc) {
            klog(KLOG_WARN, "xfs: %s: AG headers unreadable (%s); mounted read-only", dev->name, kstrerror(rc));
            fs->rdonly = 1;
            m->flags |= VFS_MNT_RDONLY;
            rc = 0;
        } else xfs_sb_counters(fs);
    }
    fs->alloc_maxlevels = 5;
    m->ops = &xfs_fsops;
    m->fs = fs;
    m->root = fs->rootino;
    live_set(fs, 1);
    return 0;
}
