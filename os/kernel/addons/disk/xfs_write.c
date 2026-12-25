/* xfs_write.c -- XFS writes: file data, truncate, create / unlink / rename,
 * and directories.  A directory change rewrites the whole directory in the
 * smallest form that holds it (short form in the inode, one block, data
 * blocks plus a leaf block, or -- past ~500 names -- node form: data
 * blocks, a da node over hash-ordered leaf blocks and free index blocks, as
 * Linux XFS writes them), reusing its blocks.  A block whose
 * bytes did not change is not written again (xfs_wr_meta_if).
 * Order of writes: space is taken in the AG btrees first, then data, then
 * the inode; freed space is given back last. */
#include "xfs_int.h"
#include "clock.h"
#include "task.h"

int     xr_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, uint64_t *ino);
int     xr_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st);
ssize_t xr_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off);
int     xr_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out);
ssize_t xr_readlink(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap);
int     xr_statfs(struct vfs_mnt *m, struct vfs_statfs *o);
int     xr_sync(struct vfs_mnt *m);
int     xr_unmount(struct vfs_mnt *m);

#define MAXEXT 0x1fffffu

static uint32_t ino_agno(struct xfs_fs *fs, uint64_t ino) { return (uint32_t)(ino >> (fs->agblklog + fs->inopblog)); }

/* ------------------------------------------------------- freed ranges */
struct freelist { uint64_t *fsb; uint32_t *len; uint32_t n, cap; };
static int fl_add(struct freelist *f, uint64_t fsb, uint32_t len)
{
    if (f->n == f->cap) {
        uint32_t c = f->cap ? f->cap * 2 : 16;
        uint64_t *a = krealloc(f->fsb, c * sizeof *a);
        if (!a) return -ENOMEM;
        f->fsb = a;
        uint32_t *b = krealloc(f->len, c * sizeof *b);
        if (!b) return -ENOMEM;
        f->len = b;
        f->cap = c;
    }
    f->fsb[f->n] = fsb;
    f->len[f->n++] = len;
    return 0;
}
static int fl_release(struct xfs_fs *fs, struct freelist *f)
{
    for (uint32_t i = 0; i < f->n; i++) {
        xfs_cache_drop(fs, f->fsb[i], f->len[i]);
        xfs_free_mem(fs, f->fsb[i], f->len[i]);
    }
    kmfree(f->fsb);
    kmfree(f->len);
    f->fsb = 0; f->len = 0; f->n = f->cap = 0;
    return xfs_commit_all(fs, 0, 0);
}

/* ------------------------------------------------------- extent lists */
static int ex_reserve(struct xfs_ino *ip, uint32_t extra)
{
    if (ip->nex + extra <= ip->capex) return 0;
    uint32_t c = ip->capex ? ip->capex : 8;
    while (c < ip->nex + extra) c *= 2;
    struct xfs_ext *n = krealloc(ip->ex, c * sizeof *n);
    if (!n) return -ENOMEM;
    ip->ex = n;
    ip->capex = c;
    return 0;
}

/* map [off, off+len) (a hole) to blk.. */
static int ex_insert(struct xfs_ino *ip, uint64_t off, uint64_t blk, uint32_t len)
{
    uint32_t i = 0;
    while (i < ip->nex && ip->ex[i].off < off) i++;
    if (i > 0) {
        struct xfs_ext *p = &ip->ex[i - 1];
        if (p->off + p->len == off && p->blk + p->len == blk && !p->unwritten && p->len + len <= MAXEXT) {
            p->len += len;
            if (i < ip->nex) {
                struct xfs_ext *q = &ip->ex[i];
                if (p->off + p->len == q->off && p->blk + p->len == q->blk && !q->unwritten && p->len + q->len <= MAXEXT) {
                    p->len += q->len;
                    memmove(q, q + 1, (ip->nex - i - 1) * sizeof *q);
                    ip->nex--;
                }
            }
            return 0;
        }
    }
    if (i < ip->nex) {
        struct xfs_ext *q = &ip->ex[i];
        if (off + len == q->off && blk + len == q->blk && !q->unwritten && q->len + len <= MAXEXT) {
            q->off = off; q->blk = blk; q->len += len;
            return 0;
        }
    }
    int rc = ex_reserve(ip, 1);
    if (rc) return rc;
    memmove(&ip->ex[i + 1], &ip->ex[i], (ip->nex - i) * sizeof ip->ex[0]);
    ip->ex[i].off = off; ip->ex[i].blk = blk; ip->ex[i].len = len; ip->ex[i].unwritten = 0;
    ip->nex++;
    return 0;
}

/* [off, off+len) of unwritten extents becomes written (the
 * extent holding it splits into up to three); the caller writes the bytes */
static int ex_mark_written(struct xfs_ino *ip, uint64_t off, uint64_t len)
{
    for (uint32_t i = 0; i < ip->nex && len;) {
        struct xfs_ext *e = &ip->ex[i];
        uint64_t es = e->off, ee = e->off + e->len;
        if (!e->unwritten || ee <= off || es >= off + len) { i++; continue; }
        uint64_t cs = es > off ? es : off, ce = ee < off + len ? ee : off + len;
        int rc = ex_reserve(ip, 2);
        if (rc) return rc;
        e = &ip->ex[i];
        uint32_t n = 0;
        struct xfs_ext part[3];
        if (cs > es) { part[n].off = es; part[n].blk = e->blk; part[n].len = (uint32_t)(cs - es); part[n++].unwritten = 1; }
        part[n].off = cs; part[n].blk = e->blk + (cs - es); part[n].len = (uint32_t)(ce - cs); part[n++].unwritten = 0;
        if (ee > ce) { part[n].off = ce; part[n].blk = e->blk + (ce - es); part[n].len = (uint32_t)(ee - ce); part[n++].unwritten = 1; }
        memmove(e + n, e + 1, (ip->nex - i - 1) * sizeof *e);
        memcpy(e, part, n * sizeof *e);
        ip->nex += n - 1;
        i += n;
    }
    return 0;
}

/* unmap [from, to) logical blocks; freed physical ranges go to fl */
static int ex_punch(struct xfs_ino *ip, uint64_t from, uint64_t to, struct freelist *fl)
{
    for (uint32_t i = 0; i < ip->nex;) {
        struct xfs_ext *e = &ip->ex[i];
        uint64_t es = e->off, ee = e->off + e->len;
        if (ee <= from || es >= to) { i++; continue; }
        uint64_t cs = es > from ? es : from, ce = ee < to ? ee : to;
        int rc = fl_add(fl, e->blk + (cs - es), (uint32_t)(ce - cs));
        if (rc) return rc;
        if (cs == es && ce == ee) {
            memmove(e, e + 1, (ip->nex - i - 1) * sizeof *e);
            ip->nex--;
            continue;
        }
        if (cs == es) { e->blk += ce - es; e->off = ce; e->len = (uint32_t)(ee - ce); }
        else if (ce == ee) e->len = (uint32_t)(cs - es);
        else {
            if ((rc = ex_reserve(ip, 1))) return rc;
            e = &ip->ex[i];
            memmove(e + 2, e + 1, (ip->nex - i - 1) * sizeof *e);
            ip->nex++;
            e[1] = e[0];
            e[1].off = ce; e[1].blk = e->blk + (ce - es); e[1].len = (uint32_t)(ee - ce);
            e->len = (uint32_t)(cs - es);
        }
        i++;
    }
    return 0;
}

static void ext_encode(uint8_t *r, const struct xfs_ext *e)
{
    put_be64(r, (uint64_t)e->unwritten << 63 | (e->off & ((1ull << 54) - 1)) << 9 | (e->blk >> 43));
    put_be64(r + 8, (e->blk << 21) | e->len);
}

/* the data fork from ip->ex (extents, or a one-level bmbt) and the inode;
 * freed bmbt blocks go to fl */
static int set_extents(struct xfs_fs *fs, struct xfs_ino *ip, struct freelist *fl)
{
    uint32_t fsz = xfs_forksize(fs, ip), n = ip->nex;
    uint8_t *f = ip->raw + DI_CORE;
    uint64_t data = 0;
    int rc = 0;
    for (uint32_t i = 0; i < n; i++) data += ip->ex[i].len;
    uint32_t need = 0, mleaf = (fs->bs - 72) / 16, mroot = (fsz - 4) / 16;
    if (n * 16 > fsz) {
        need = (n + mleaf - 1) / mleaf;
        if (need > mroot) return -EFBIG;
    }
    /* bmbt blocks: reuse, then take more near the inode */
    while (ip->nbmbt > need) { if ((rc = fl_add(fl, ip->bmbt[--ip->nbmbt], 1))) return rc; }
    if (ip->nbmbt < need) {
        uint64_t *nb = krealloc(ip->bmbt, need * sizeof *nb);
        if (!nb) return -ENOMEM;
        ip->bmbt = nb;
        while (ip->nbmbt < need) {
            uint64_t fsb;
            uint32_t got;
            if ((rc = xfs_alloc(fs, ino_agno(fs, ip->ino), NULLFSBLOCK, 1, 1, 1, &fsb, &got))) return rc;
            ip->bmbt[ip->nbmbt++] = fsb;
        }
        if ((rc = xfs_commit_all(fs, 0, 0))) return rc;
    }
    memset(f, 0, fsz);
    if (!need) {
        ip->raw[5] = DI_FMT_EXTENTS;
        for (uint32_t i = 0; i < n; i++) ext_encode(f + i * 16, &ip->ex[i]);
    } else {
        uint8_t *b = kmalloc(fs->bs);
        if (!b) return -ENOMEM;
        uint32_t idx = 0;
        put_be16(f, 1);
        put_be16(f + 2, (uint16_t)need);
        for (uint32_t L = 0; L < need && !rc; L++) {
            uint32_t k = n / need + (L < n % need);
            memset(b, 0, fs->bs);
            put_be32(b, XFS_BMAP_MAGIC);
            put_be16(b + 6, (uint16_t)k);
            put_be64(b + 8, L ? ip->bmbt[L - 1] : NULLFSBLOCK);
            put_be64(b + 16, L + 1 < need ? ip->bmbt[L + 1] : NULLFSBLOCK);
            put_be64(b + 24, xfs_fsb_to_daddr(fs, ip->bmbt[L]));
            memcpy(b + 40, fs->uuid, 16);
            put_be64(b + 56, ip->ino);
            for (uint32_t j = 0; j < k; j++) ext_encode(b + 72 + j * 16, &ip->ex[idx + j]);
            put_be64(f + 4 + L * 8, ip->ex[idx].off);
            put_be64(f + 4 + mroot * 8 + L * 8, ip->bmbt[L]);
            idx += k;
            xfs_set_crc(b, fs->bs, 64);
            rc = xfs_wr(fs, xfs_fsb_to_daddr(fs, ip->bmbt[L]), fs->spb, b);
        }
        kmfree(b);
        if (rc) return rc;
        ip->raw[5] = DI_FMT_BTREE;
    }
    put_be32(ip->raw + 76, n);
    put_be64(ip->raw + 64, data + ip->nbmbt);
    return xfs_iwrite(fs, ip);
}

int xfs_set_extents(struct xfs_fs *fs, struct xfs_ino *ip)
{
    struct freelist fl = { 0, 0, 0, 0 };
    int rc = set_extents(fs, ip, &fl);
    int r2 = fl_release(fs, &fl);
    return rc ? rc : r2;
}

static void touch(struct xfs_fs *fs, struct xfs_ino *ip, int mtime)
{
    int64_t now = clock_time();
    if (mtime) xfs_put_time(fs, ip->raw, 40, now);
    xfs_put_time(fs, ip->raw, 48, now);
}

/* --------------------------------------------------------------- data */
static int is_new(const uint64_t *nr, uint32_t nn, uint64_t lb)
{
    for (uint32_t i = 0; i < nn; i++) if (lb >= nr[2 * i] && lb < nr[2 * i] + nr[2 * i + 1]) return 1;
    return 0;
}
/* [lb, lb+cnt) meets a block this write allocated or turned written ("ordered" data) */
static int any_new(const uint64_t *nr, uint32_t nn, uint64_t lb, uint64_t cnt)
{
    if (nn > 32) return 1;
    for (uint32_t i = 0; i < nn; i++) if (lb < nr[2 * i] + nr[2 * i + 1] && nr[2 * i] < lb + cnt) return 1;
    return 0;
}

static ssize_t xw_write(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t n, uint64_t off)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (S_ISDIR(xfs_imode(ip))) return -EISDIR;
    if (ip->raw[5] != DI_FMT_EXTENTS && ip->raw[5] != DI_FMT_BTREE) return -EINVAL;
    if (!n) return 0;
    if (off + n < off || off + n > (1ull << 43)) return -EFBIG;
    if ((rc = xfs_iload_ext(fs, ip))) return rc;
    uint64_t first = off >> fs->blocklog, last = (off + n - 1) >> fs->blocklog;
    uint64_t newr[64];
    uint32_t nnew = 0;
    int zfirst = 0, zlast = 0;      /* a partial first/last block was unwritten (reads as zeros) */
    /* 1. space for the holes; the written part of an unwritten extent
     * becomes written (only that part: the old code wrote zeros
     * over the run but marked the whole extent written, and an untouched
     * rest of a preallocated extent then read the disk's old bytes) */
    for (uint64_t lb = first; lb <= last;) {
        uint64_t run;
        int unw;
        uint64_t pb = xfs_bmap(ip, lb, &run, &unw);
        if (run > last - lb + 1) run = last - lb + 1;
        if (pb != NULLFSBLOCK && unw) {
            if (lb == first) zfirst = 1;
            if (lb + run - 1 == last) zlast = 1;
            if ((rc = ex_mark_written(ip, lb, run))) return rc;
            if (nnew < 32) { newr[2 * nnew] = lb; newr[2 * nnew + 1] = run; nnew++; }
            else nnew = 33;
            lb += run;
            continue;
        }
        if (pb != NULLFSBLOCK) { lb += run; continue; }
        uint64_t near = NULLFSBLOCK;
        if (lb) { uint64_t p = xfs_bmap(ip, lb - 1, 0, 0); if (p != NULLFSBLOCK) near = p + 1; }
        uint64_t fsb;
        uint32_t got;
        uint32_t want = run > MAXEXT ? MAXEXT : (uint32_t)run;
        if ((rc = xfs_alloc(fs, ino_agno(fs, ino), near, want, 1, 0, &fsb, &got))) break;
        if ((rc = ex_insert(ip, lb, fsb, got))) { xfs_free_mem(fs, fsb, got); break; }
        if (nnew < 32) { newr[2 * nnew] = lb; newr[2 * nnew + 1] = got; nnew++; }
        else { nnew = 33; }
        lb += got;
    }
    int r2 = xfs_commit_all(fs, 0, 0);
    if (rc || r2) {
        xfs_set_extents(fs, ip);             /* what was taken stays mapped (past EOF) */
        return rc ? rc : r2;
    }
    /* 2. the bytes */
    uint64_t size = xfs_isize(ip);
    const uint8_t *src = buf;
    uint8_t *tmp = 0;
    uint64_t pos = off, end = off + n;
    while (pos < end && !rc) {
        uint64_t lb = pos >> fs->blocklog, run;
        uint32_t bo = (uint32_t)(pos & (fs->bs - 1));
        uint64_t pb = xfs_bmap(ip, lb, &run, 0);
        if (pb == NULLFSBLOCK) { rc = -EIO; break; }
        if (bo || end - pos < fs->bs) {
            /* a partial block: merge with what is there (zeros if new or past EOF) */
            if (!tmp && !(tmp = kmalloc(fs->bs))) { rc = -ENOMEM; break; }
            uint32_t k = (uint32_t)(fs->bs - bo < end - pos ? fs->bs - bo : end - pos);
            if ((nnew <= 32 && is_new(newr, nnew, lb)) || (lb << fs->blocklog) >= size ||
                (lb == first && zfirst) || (lb == last && zlast)) memset(tmp, 0, fs->bs);
            else if ((rc = xfs_rd(fs, xfs_fsb_to_daddr(fs, pb), fs->spb, tmp))) break;
            memcpy(tmp + bo, src, k);
            rc = xfs_wr_data(fs, xfs_fsb_to_daddr(fs, pb), fs->spb, tmp, ino, any_new(newr, nnew, lb, 1));
            src += k; pos += k;
            continue;
        }
        uint64_t whole = (end - pos) >> fs->blocklog;
        if (whole > run) whole = run;
        if (whole > (1u << 20) >> fs->blocklog) whole = (1u << 20) >> fs->blocklog;
        rc = xfs_wr_data(fs, xfs_fsb_to_daddr(fs, pb), (uint32_t)(whole * fs->spb), src, ino, any_new(newr, nnew, lb, whole));
        src += whole << fs->blocklog;
        pos += whole << fs->blocklog;
        /* no task_yield here: an operation holds fs->oplk */
    }
    kmfree(tmp);
    if (rc) return rc;
    /* 3. the inode */
    if (end > size) put_be64(ip->raw + 56, end);
    touch(fs, ip, 1);
    rc = xfs_set_extents(fs, ip);
    return rc ? rc : (ssize_t)n;
}

/* [0, len) of a regular file gets disk space without writing
 * it: the holes become unwritten extents (they read as zeros, so no old
 * bytes of the disk show), and the size grows to len.  For the swap file,
 * whose pages go straight to those blocks (xw_bmap); 8 GiB takes a few
 * metadata writes instead of 70 s of zeros. */
static int xw_prealloc(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (!S_ISREG(xfs_imode(ip))) return -EINVAL;
    if (ip->raw[5] != DI_FMT_EXTENTS && ip->raw[5] != DI_FMT_BTREE) return -EINVAL;
    if (!len) return 0;
    if (len > (1ull << 43)) return -EFBIG;
    if ((rc = xfs_iload_ext(fs, ip))) return rc;
    uint64_t last = (len - 1) >> fs->blocklog;
    for (uint64_t lb = 0; lb <= last && !rc;) {
        uint64_t run;
        uint64_t pb = xfs_bmap(ip, lb, &run, 0);
        if (run > last - lb + 1) run = last - lb + 1;
        if (pb != NULLFSBLOCK) { lb += run; continue; }
        uint64_t near = NULLFSBLOCK;
        if (lb) { uint64_t p = xfs_bmap(ip, lb - 1, 0, 0); if (p != NULLFSBLOCK) near = p + 1; }
        uint64_t fsb;
        uint32_t got;
        uint32_t want = run > MAXEXT ? MAXEXT : (uint32_t)run;
        if ((rc = xfs_alloc(fs, ino_agno(fs, ino), near, want, 1, 0, &fsb, &got))) break;
        uint32_t i = 0;
        while (i < ip->nex && ip->ex[i].off < lb) i++;
        if ((rc = ex_reserve(ip, 1))) { xfs_free_mem(fs, fsb, got); break; }
        memmove(&ip->ex[i + 1], &ip->ex[i], (ip->nex - i) * sizeof ip->ex[0]);
        ip->ex[i].off = lb; ip->ex[i].blk = fsb; ip->ex[i].len = got; ip->ex[i].unwritten = 1;
        ip->nex++;
        lb += got;
    }
    int r2 = xfs_commit_all(fs, 0, 0);
    if (!rc && !r2 && len > xfs_isize(ip)) put_be64(ip->raw + 56, len);
    touch(fs, ip, 1);
    int r3 = xfs_set_extents(fs, ip);
    return rc ? rc : r2 ? r2 : r3;
}

/* where byte off of a file is on the device (m->dev, 512-byte
 * sectors) and how many bytes from there are contiguous; -ENXIO in a hole.
 * Unwritten extents count as mapped (swap writes them directly). */
static int xr_bmap(struct vfs_mnt *m, uint64_t ino, uint64_t off, uint64_t *lba, uint64_t *bytes)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (ip->raw[5] != DI_FMT_EXTENTS && ip->raw[5] != DI_FMT_BTREE) return -EINVAL;
    if ((rc = xfs_iload_ext(fs, ip))) return rc;
    uint64_t run;
    uint64_t pb = xfs_bmap(ip, off >> fs->blocklog, &run, 0);
    if (pb == NULLFSBLOCK) return -ENXIO;
    uint64_t bo = off & (fs->bs - 1);
    *lba = xfs_fsb_to_daddr(fs, pb) + (bo >> 9);
    *bytes = (run << fs->blocklog) - bo;
    return 0;
}

static int do_truncate(struct xfs_fs *fs, struct xfs_ino *ip, uint64_t len)
{
    int rc = xfs_iload_ext(fs, ip);
    if (rc) return rc;
    uint64_t size = xfs_isize(ip);
    struct freelist fl = { 0, 0, 0, 0 };
    if (len < size) {
        uint64_t keep = (len + fs->bs - 1) >> fs->blocklog;
        if ((rc = ex_punch(ip, keep, ~0ull >> 12, &fl))) { kmfree(fl.fsb); kmfree(fl.len); return rc; }
        if (len & (fs->bs - 1)) {
            int unw;
            uint64_t pb = xfs_bmap(ip, len >> fs->blocklog, 0, &unw);
            uint8_t *b = pb != NULLFSBLOCK && !unw ? kmalloc(fs->bs) : 0;
            if (b && !xfs_rd(fs, xfs_fsb_to_daddr(fs, pb), fs->spb, b)) {
                uint32_t o = (uint32_t)(len & (fs->bs - 1));
                memset(b + o, 0, fs->bs - o);
                rc = xfs_wr_data(fs, xfs_fsb_to_daddr(fs, pb), fs->spb, b, ip->ino, 0);
            }
            kmfree(b);
        }
    }
    put_be64(ip->raw + 56, len);
    touch(fs, ip, 1);
    if (!rc) rc = set_extents(fs, ip, &fl);
    int r2 = fl_release(fs, &fl);
    return rc ? rc : r2;
}

static int xw_truncate(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (S_ISDIR(xfs_imode(ip))) return -EISDIR;
    if (ip->raw[5] != DI_FMT_EXTENTS && ip->raw[5] != DI_FMT_BTREE) return -EINVAL;
    return do_truncate(fs, ip, len);
}

/* ---------------------------------------------------------- directories */
static uint32_t dsz(struct xfs_fs *fs, uint32_t nl) { return (8 + 1 + nl + (fs->ftype ? 1 : 0) + 2 + 7) & ~7u; }

static uint32_t put_dent(struct xfs_fs *fs, uint8_t *b, uint32_t p, uint64_t ino, const char *name, uint32_t nl, uint8_t ft)
{
    uint32_t s = dsz(fs, nl);
    memset(b + p, 0, s);
    put_be64(b + p, ino);
    b[p + 8] = (uint8_t)nl;
    memcpy(b + p + 9, name, nl);
    if (fs->ftype) b[p + 9 + nl] = ft;
    put_be16(b + p + s - 2, (uint16_t)p);
    return s;
}
static void put_unused(uint8_t *b, uint32_t p, uint32_t len)
{
    put_be16(b + p, 0xffff);
    put_be16(b + p + 2, (uint16_t)len);
    put_be16(b + p + len - 2, (uint16_t)p);
}
static void data_hdr(struct xfs_fs *fs, uint8_t *b, uint32_t magic, uint64_t fsb, uint64_t owner)
{
    put_be32(b, magic);
    put_be64(b + 8, xfs_fsb_to_daddr(fs, fsb));
    memcpy(b + 24, fs->uuid, 16);
    put_be64(b + 40, owner);
}

struct lent { uint32_t hash, addr; };
static void lent_sort(struct lent *v, uint32_t n)
{
    for (uint32_t s = n / 2; s-- > 0;)
        for (uint32_t r = s;;) {
            uint32_t c = 2 * r + 1;
            if (c >= n) break;
            if (c + 1 < n && v[c].hash < v[c + 1].hash) c++;
            if (v[r].hash >= v[c].hash) break;
            struct lent t = v[r]; v[r] = v[c]; v[c] = t; r = c;
        }
    for (uint32_t e = n; e-- > 1;) {
        struct lent t = v[0]; v[0] = v[e]; v[e] = t;
        for (uint32_t r = 0;;) {
            uint32_t c = 2 * r + 1;
            if (c >= e) break;
            if (c + 1 < e && v[c].hash < v[c + 1].hash) c++;
            if (v[r].hash >= v[c].hash) break;
            struct lent t2 = v[r]; v[r] = v[c]; v[c] = t2; r = c;
        }
    }
}

/* fs blocks [lb, lb+cnt) of the directory as one physical run: reuse the
 * mapping, else allocate (in memory; the caller commits) */
static int dir_blk(struct xfs_fs *fs, struct xfs_ino *dp, uint64_t lb, uint32_t cnt, uint64_t *fsb)
{
    uint64_t run;
    uint64_t pb = xfs_bmap(dp, lb, &run, 0);
    if (pb != NULLFSBLOCK && run >= cnt) { *fsb = pb; return 0; }
    if (pb != NULLFSBLOCK) return -EIO;
    uint32_t got;
    int rc = xfs_alloc(fs, ino_agno(fs, dp->ino), NULLFSBLOCK, cnt, 1, 1, fsb, &got);
    if (!rc) rc = ex_insert(dp, lb, *fsb, cnt);
    return rc;
}

/* node form's leaf and free space, as Linux XFS has it:
 * the hash-ordered leaf entries spread evenly over nleaf LEAFN blocks
 * (sibling-linked); with more than one, a level-1 da node at the leaf
 * offset holds (last hash, block) of each; one free index block per 2016
 * data blocks at the free offset holds each data block's largest free
 * region.  Blocks: lp[0..nlb-1] (the node first), fp[0..nfree-1]. */
static int node_write(struct xfs_fs *fs, struct xfs_ino *dp, uint8_t *b, struct lent *le, uint32_t nle, uint32_t nleaf,
                      const uint64_t *lp, uint32_t nlb, const uint64_t *fp, uint32_t nfree, const uint16_t *bests, uint32_t ndata)
{
    uint32_t bpd = 1u << fs->dirblklog, fmax = (fs->dirbs - DIR3_HDR) / 2, at = 0;
    uint64_t leaf_lb = DIR_LEAF_OFFSET >> fs->blocklog, free_lb = DIR_FREE_OFFSET >> fs->blocklog;
    uint32_t first = nleaf > 1 ? 1 : 0;              /* lp index of leaf 0 */
    int rc = 0;
    lent_sort(le, nle);
    for (uint32_t L = 0; L < nleaf && !rc; L++) {
        uint32_t k = nle / nleaf + (L < nle % nleaf);
        memset(b, 0, fs->dirbs);
        if (L > 0) put_be32(b + 4, (uint32_t)(leaf_lb + (uint64_t)(first + L - 1) * bpd));
        if (L + 1 < nleaf) put_be32(b, (uint32_t)(leaf_lb + (uint64_t)(first + L + 1) * bpd));
        put_be16(b + 8, XFS_DIR3_LEAFN);
        put_be64(b + 16, xfs_fsb_to_daddr(fs, lp[first + L]));
        memcpy(b + 32, fs->uuid, 16);
        put_be64(b + 48, dp->ino);
        put_be16(b + 56, (uint16_t)k);
        for (uint32_t j = 0; j < k; j++) {
            put_be32(b + 64 + j * 8, le[at + j].hash);
            put_be32(b + 64 + j * 8 + 4, le[at + j].addr);
        }
        at += k;
        xfs_set_crc(b, fs->dirbs, 12);
        rc = xfs_wr_meta_if(fs, lp[first + L], bpd, b);
    }
    if (!rc && nleaf > 1) {
        memset(b, 0, fs->dirbs);
        put_be16(b + 8, XFS_DA3_NODE);
        put_be64(b + 16, xfs_fsb_to_daddr(fs, lp[0]));
        memcpy(b + 32, fs->uuid, 16);
        put_be64(b + 48, dp->ino);
        put_be16(b + 56, (uint16_t)nleaf);
        put_be16(b + 58, 1);
        at = 0;
        for (uint32_t L = 0; L < nleaf; L++) {
            at += nle / nleaf + (L < nle % nleaf);
            put_be32(b + 64 + L * 8, le[at - 1].hash);
            put_be32(b + 64 + L * 8 + 4, (uint32_t)(leaf_lb + (uint64_t)(1 + L) * bpd));
        }
        xfs_set_crc(b, fs->dirbs, 12);
        rc = xfs_wr_meta_if(fs, lp[0], bpd, b);
    }
    (void)nlb;
    for (uint32_t F = 0; F < nfree && !rc; F++) {
        uint32_t f0 = F * fmax, nv = ndata - f0 < fmax ? ndata - f0 : fmax;
        memset(b, 0, fs->dirbs);
        put_be32(b, XFS_DIR3_FREE);
        put_be64(b + 8, xfs_fsb_to_daddr(fs, fp[F]));
        memcpy(b + 24, fs->uuid, 16);
        put_be64(b + 40, dp->ino);
        put_be32(b + 48, f0);
        put_be32(b + 52, nv);
        put_be32(b + 56, nv);
        for (uint32_t i = 0; i < nv; i++) put_be16(b + 64 + i * 2, bests[f0 + i]);
        xfs_set_crc(b, fs->dirbs, 4);
        rc = xfs_wr_meta_if(fs, fp[F], bpd, b);
    }
    (void)free_lb;
    return rc;
}

static int dir_write(struct xfs_fs *fs, struct xfs_ino *dp, struct xfs_dent *v, uint32_t n, uint64_t parent)
{
    int rc = xfs_iload_ext(fs, dp);
    if (rc) return rc;
    uint32_t fsz = xfs_forksize(fs, dp), i8 = parent > 0xffffffffull, bpd = 1u << fs->dirblklog;
    for (uint32_t i = 0; i < n; i++) if (v[i].ino > 0xffffffffull) i8++;
    uint32_t isz = i8 ? 8 : 4, sfsize = 2 + isz;
    for (uint32_t i = 0; i < n; i++) sfsize += 3 + v[i].nlen + (fs->ftype ? 1 : 0) + isz;
    struct freelist fl = { 0, 0, 0, 0 };
    uint64_t leaf_lb = DIR_LEAF_OFFSET >> fs->blocklog;
    if (sfsize <= fsz) {
        /* short form, in the inode; every block goes */
        if ((rc = ex_punch(dp, 0, ~0ull >> 12, &fl))) goto out;
        uint8_t *f = dp->raw + DI_CORE;
        memset(f, 0, fsz);
        if (n > 255) { rc = -ENOSPC; goto out; }
        f[0] = (uint8_t)n;
        f[1] = (uint8_t)(i8 < 255 ? i8 : 255);
        if (i8) put_be64(f + 2, parent); else put_be32(f + 2, (uint32_t)parent);
        uint32_t p = 2 + isz, doff = DIR3_HDR + dsz(fs, 1) + dsz(fs, 2);
        for (uint32_t i = 0; i < n; i++) {
            f[p] = v[i].nlen;
            put_be16(f + p + 1, (uint16_t)doff);
            memcpy(f + p + 3, v[i].name, v[i].nlen);
            uint32_t q = p + 3 + v[i].nlen;
            if (fs->ftype) f[q++] = v[i].ftype;
            if (i8) put_be64(f + q, v[i].ino); else put_be32(f + q, (uint32_t)v[i].ino);
            p = q + isz;
            doff += dsz(fs, v[i].nlen);
        }
        dp->raw[5] = DI_FMT_LOCAL;
        put_be64(dp->raw + 56, sfsize);
        put_be32(dp->raw + 76, 0);
        dp->nex = 0;
        while (dp->nbmbt) fl_add(&fl, dp->bmbt[--dp->nbmbt], 1);
        put_be64(dp->raw + 64, 0);
        touch(fs, dp, 1);
        rc = xfs_iwrite(fs, dp);
        goto out;
    }
    if (dp->raw[5] == DI_FMT_LOCAL) {
        /* leaving short form: the fork becomes an (empty) extent list */
        memset(dp->raw + DI_CORE, 0, fsz);
        dp->raw[5] = DI_FMT_EXTENTS;
        dp->nex = 0;
        dp->ex_loaded = 1;
    }
    uint32_t total = DIR3_HDR + dsz(fs, 1) + dsz(fs, 2);
    for (uint32_t i = 0; i < n; i++) total += dsz(fs, v[i].nlen);
    struct lent *le = kmalloc((n + 2) * sizeof *le);
    uint8_t *b = kmalloc(fs->dirbs);
    if (!le || !b) { kmfree(le); kmfree(b); rc = -ENOMEM; goto out; }
    uint32_t ndata;
    int block_form = total + (n + 2) * 8 + 8 <= fs->dirbs;
    /* node form: nleaf LEAFN blocks under a da node (one
     * LEAFN as the root when nleaf is 1), nfree free index blocks */
    uint32_t nleaf = 0, nfree = 0, lmax = (fs->dirbs - DA3_HDR) / 8, fmax = (fs->dirbs - DIR3_HDR) / 2;
    /* how many data blocks the leaf form needs */
    if (block_form) ndata = 1;
    else {
        ndata = 1;
        uint32_t p = DIR3_HDR + dsz(fs, 1) + dsz(fs, 2);
        for (uint32_t i = 0; i < n; i++) {
            if (p + dsz(fs, v[i].nlen) > fs->dirbs) { ndata++; p = DIR3_HDR; }
            p += dsz(fs, v[i].nlen);
        }
        if (DA3_HDR + (n + 2) * 8 + ndata * 2 + 4 > fs->dirbs) {
            nleaf = (n + 2 + lmax - 1) / lmax;
            if (nleaf > lmax) { rc = -ENOSPC; goto out2; }   /* one node level: ~250,000 names */
            nfree = (ndata + fmax - 1) / fmax;
        }
    }
    uint32_t nlb = nleaf > 1 ? nleaf + 1 : block_form ? 0 : 1;      /* blocks in the leaf space */
    uint64_t free_lb = DIR_FREE_OFFSET >> fs->blocklog, end_all = ~0ull >> 12;
    /* blocks: data 0..ndata-1, the leaf space, the free space; extra ones freed */
    uint64_t *pbs = kmalloc((ndata + nlb + nfree + 1) * sizeof *pbs);
    if (!pbs) { rc = -ENOMEM; goto out2; }
    for (uint32_t d = 0; d < ndata && !rc; d++) rc = dir_blk(fs, dp, (uint64_t)d * bpd, bpd, &pbs[d]);
    for (uint32_t j = 0; j < nlb && !rc; j++) rc = dir_blk(fs, dp, leaf_lb + (uint64_t)j * bpd, bpd, &pbs[ndata + j]);
    for (uint32_t j = 0; j < nfree && !rc; j++) rc = dir_blk(fs, dp, free_lb + (uint64_t)j * bpd, bpd, &pbs[ndata + nlb + j]);
    if (!rc) rc = ex_punch(dp, (uint64_t)ndata * bpd, nlb ? leaf_lb : end_all, &fl);
    if (!rc && nlb) rc = ex_punch(dp, leaf_lb + (uint64_t)nlb * bpd, nfree ? free_lb : end_all, &fl);
    if (!rc && nfree) rc = ex_punch(dp, free_lb + (uint64_t)nfree * bpd, end_all, &fl);
    if (!rc) rc = xfs_commit_all(fs, 0, 0);
    uint16_t *bests = kmalloc(ndata * sizeof *bests + 2);
    if (!bests && !rc) rc = -ENOMEM;
    /* data blocks */
    uint32_t ei = 0, nle = 0;
    for (uint32_t d = 0; d < ndata && !rc; d++) {
        memset(b, 0, fs->dirbs);
        data_hdr(fs, b, block_form ? XFS_DIR3_BLOCK : XFS_DIR3_DATA, pbs[d], dp->ino);
        uint32_t p = DIR3_HDR, base = (uint32_t)(((uint64_t)d << (fs->dirblklog + fs->blocklog)) >> 3);
        if (d == 0) {
            le[nle].hash = xfs_dahash(".", 1); le[nle++].addr = base + (p >> 3);
            p += put_dent(fs, b, p, dp->ino, ".", 1, 2);
            le[nle].hash = xfs_dahash("..", 2); le[nle++].addr = base + (p >> 3);
            p += put_dent(fs, b, p, parent, "..", 2, 2);
        }
        uint32_t lim = block_form ? fs->dirbs - 8 - (n + 2) * 8 : fs->dirbs;
        while (ei < n && p + dsz(fs, v[ei].nlen) <= lim) {
            le[nle].hash = xfs_dahash(v[ei].name, v[ei].nlen); le[nle++].addr = base + (p >> 3);
            p += put_dent(fs, b, p, v[ei].ino, v[ei].name, v[ei].nlen, v[ei].ftype);
            ei++;
        }
        uint32_t gap = lim - p;
        if (gap) {
            put_unused(b, p, gap);
            put_be16(b + 48, (uint16_t)p);
            put_be16(b + 50, (uint16_t)gap);
        }
        bests[d] = (uint16_t)gap;
        if (block_form) {
            lent_sort(le, nle);
            uint32_t lp = fs->dirbs - 8 - nle * 8;
            for (uint32_t k = 0; k < nle; k++) { put_be32(b + lp + k * 8, le[k].hash); put_be32(b + lp + k * 8 + 4, le[k].addr); }
            put_be32(b + fs->dirbs - 8, nle);
            put_be32(b + fs->dirbs - 4, 0);
        }
        xfs_set_crc(b, fs->dirbs, 4);
        rc = xfs_wr_meta_if(fs, pbs[d], bpd, b);
    }
    if (!rc && ei != n) rc = -EIO;
    if (!rc && nleaf) rc = node_write(fs, dp, b, le, nle, nleaf, pbs + ndata, nlb, pbs + ndata + nlb, nfree, bests, ndata);
    else if (!rc && !block_form) {
        memset(b, 0, fs->dirbs);
        put_be16(b + 8, XFS_DIR3_LEAF1);
        put_be64(b + 16, xfs_fsb_to_daddr(fs, pbs[ndata]));
        memcpy(b + 32, fs->uuid, 16);
        put_be64(b + 48, dp->ino);
        put_be16(b + 56, (uint16_t)nle);
        lent_sort(le, nle);
        for (uint32_t k = 0; k < nle; k++) { put_be32(b + 64 + k * 8, le[k].hash); put_be32(b + 64 + k * 8 + 4, le[k].addr); }
        put_be32(b + fs->dirbs - 4, ndata);
        for (uint32_t d = 0; d < ndata; d++) put_be16(b + fs->dirbs - 4 - (ndata - d) * 2, bests[d]);
        xfs_set_crc(b, fs->dirbs, 12);
        rc = xfs_wr_meta_if(fs, pbs[ndata], bpd, b);
    }
    kmfree(bests);
    kmfree(pbs);
    if (!rc) {
        put_be64(dp->raw + 56, (uint64_t)ndata * fs->dirbs);
        touch(fs, dp, 1);
        rc = set_extents(fs, dp, &fl);
    }
out2:
    kmfree(le);
    kmfree(b);
out:;
    int r2 = fl_release(fs, &fl);
    return rc ? rc : r2;
}

/* the directory's entries with one change: add (name -> ino), remove name,
 * or replace name's inode */
#define D_ADD 1
#define D_DEL 2
#define D_SET 3
#define D_PARENT 4
static int dir_change(struct xfs_fs *fs, struct xfs_ino *dp, int op, const char *name, size_t nl, uint64_t ino, uint8_t ft)
{
    if (xfs_dir_form(fs, dp) < 0) return -EIO;
    struct xfs_dent *v;
    uint32_t n;
    uint64_t parent;
    int rc = xfs_dir_list(fs, dp, &v, &n, &parent);
    if (rc) return rc;
    uint32_t i = 0;
    if (op != D_PARENT) while (i < n && !(v[i].nlen == nl && !memcmp(v[i].name, name, nl))) i++;
    if (op == D_PARENT) parent = ino;
    else if (op == D_ADD) {
        if (i < n) { kmfree(v); return -EEXIST; }
        struct xfs_dent *nv = krealloc(v, (n + 1) * sizeof *nv);
        if (!nv) { kmfree(v); return -ENOMEM; }
        v = nv;
        v[n].ino = ino; v[n].ftype = ft; v[n].nlen = (uint8_t)nl;
        memcpy(v[n].name, name, nl);
        v[n].name[nl] = 0;
        n++;
    } else {
        if (i == n) { kmfree(v); return -ENOENT; }
        if (op == D_DEL) { memmove(&v[i], &v[i + 1], (n - i - 1) * sizeof *v); n--; }
        else { v[i].ino = ino; v[i].ftype = ft; }
    }
    rc = dir_write(fs, dp, v, n, parent);
    kmfree(v);
    return rc;
}

/* --------------------------------------------------------------- inodes */
static uint8_t mode_ftype(uint32_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFDIR: return 2;
    case S_IFLNK: return 7;
    case S_IFCHR: return 3;
    case S_IFBLK: return 4;
    case S_IFIFO: return 5;
    default: return 1;
    }
}

/* the inode is gone: its blocks and its inode chunk slot */
static int destroy(struct xfs_fs *fs, struct xfs_ino *ip)
{
    struct freelist fl = { 0, 0, 0, 0 };
    int rc = 0;
    if (ip->raw[5] == DI_FMT_EXTENTS || ip->raw[5] == DI_FMT_BTREE) {
        if ((rc = xfs_iload_ext(fs, ip))) return rc;
        rc = ex_punch(ip, 0, ~0ull >> 12, &fl);
        while (!rc && ip->nbmbt) rc = fl_add(&fl, ip->bmbt[--ip->nbmbt], 1);
    }
    uint32_t gen = get_be32(ip->raw + 92) + 1;
    uint64_t ino = ip->ino;
    uint8_t *r = ip->raw;
    memset(r + 2, 0, fs->inodesize - 2);
    r[4] = 3;
    r[5] = DI_FMT_EXTENTS;
    r[83] = DI_FMT_EXTENTS;
    put_be32(r + 92, gen);
    put_be32(r + 96, NULLAGINO);
    if (fs->bigtime) put_be64(r + 120, DI_FLAG2_BIGTIME);
    put_be64(r + 152, ino);
    memcpy(r + 160, fs->uuid, 16);
    if (!rc) rc = xfs_iwrite(fs, ip);
    xfs_idrop(fs, ino);
    if (!rc) rc = xfs_ifree(fs, ino);
    int r2 = fl_release(fs, &fl);
    return rc ? rc : r2;
}

static int xw_create(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint32_t mode,
                     const char *target, uint64_t *out)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *dp, *ip;
    uint64_t ino;
    int rc = xfs_iget(fs, dir, &dp);
    if (rc) return rc;
    if (!S_ISDIR(xfs_imode(dp))) return -ENOTDIR;
    if (!nl || nl > 255) return -ENAMETOOLONG;
    if (xfs_dir_lookup(fs, dp, name, nl, &ino, 0) == 0) return -EEXIST;
    if (xfs_dir_form(fs, dp) < 0) return -EIO;
    size_t tl = target ? strlen(target) : 0;
    if (S_ISLNK(mode) && (tl == 0 || tl > fs->inodesize - DI_CORE)) return -ENAMETOOLONG;
    uint32_t hint = S_ISDIR(mode) ? fs->rotor++ % fs->agcount : ino_agno(fs, dir);
    if ((rc = xfs_ialloc(fs, hint, &ino))) return rc;
    if ((rc = xfs_iget(fs, ino, &ip))) return rc;
    uint8_t *r = ip->raw;
    if (get_be16(r + 2)) {
        klog(KLOG_ERR, "xfs: inode %llu from the free list is in use", (unsigned long long)ino);
        return -EIO;
    }
    uint32_t gen = get_be32(r + 92);
    memset(r, 0, fs->inodesize);
    put_be16(r, XFS_DINODE_MAGIC);
    put_be16(r + 2, (uint16_t)mode);
    r[4] = 3;
    put_be32(r + 16, S_ISDIR(mode) ? 2 : 1);
    put_be32(r + 92, gen);
    put_be32(r + 96, NULLAGINO);
    r[83] = DI_FMT_EXTENTS;
    if (fs->bigtime) put_be64(r + 120, DI_FLAG2_BIGTIME);
    put_be64(r + 152, ino);
    memcpy(r + 160, fs->uuid, 16);
    int64_t now = clock_time();
    xfs_put_time(fs, r, 32, now);
    xfs_put_time(fs, r, 40, now);
    xfs_put_time(fs, r, 48, now);
    xfs_put_time(fs, r, 144, now);
    uint8_t *f = r + DI_CORE;
    ip->nex = 0;
    ip->nbmbt = 0;
    ip->ex_loaded = 1;
    if (S_ISDIR(mode)) {
        r[5] = DI_FMT_LOCAL;
        if (dir > 0xffffffffull) { f[1] = 1; put_be64(f + 2, dir); put_be64(r + 56, 10); }
        else { put_be32(f + 2, (uint32_t)dir); put_be64(r + 56, 6); }
    } else if (S_ISLNK(mode)) {
        r[5] = DI_FMT_LOCAL;
        memcpy(f, target, tl);
        put_be64(r + 56, tl);
    } else r[5] = DI_FMT_EXTENTS;
    if ((rc = xfs_iwrite(fs, ip))) goto undo;
    if ((rc = dir_change(fs, dp, D_ADD, name, nl, ino, mode_ftype(mode)))) goto undo;
    if (S_ISDIR(mode)) {
        put_be32(dp->raw + 16, get_be32(dp->raw + 16) + 1);
        rc = xfs_iwrite(fs, dp);
    }
    *out = ino;
    return rc;
undo:
    xfs_iget(fs, ino, &ip);
    destroy(fs, ip);
    return rc;
}

static int dir_empty(struct xfs_fs *fs, struct xfs_ino *ip)
{
    struct xfs_dent *v;
    uint32_t n;
    uint64_t parent;
    int rc = xfs_dir_list(fs, ip, &v, &n, &parent);
    if (rc) return rc;
    kmfree(v);
    return n ? -ENOTEMPTY : 0;
}

/* drop one link of ino (isdir: the whole directory) */
static int drop_link(struct xfs_fs *fs, uint64_t ino, int isdir)
{
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    uint32_t nlink = get_be32(ip->raw + 16);
    if (isdir || nlink <= 1) return destroy(fs, ip);
    put_be32(ip->raw + 16, nlink - 1);
    touch(fs, ip, 0);
    return xfs_iwrite(fs, ip);
}

static int xw_unlink(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *dp, *ip;
    uint64_t ino;
    int rc = xfs_iget(fs, dir, &dp);
    if (rc) return rc;
    if ((rc = xfs_dir_lookup(fs, dp, name, nl, &ino, 0))) return rc;
    if ((rc = xfs_iget(fs, ino, &ip))) return rc;
    int isdir = S_ISDIR(xfs_imode(ip));
    if (isdir && !is_rmdir) return -EISDIR;
    if (!isdir && is_rmdir) return -ENOTDIR;
    if (isdir && (rc = dir_empty(fs, ip))) return rc;
    if ((rc = dir_change(fs, dp, D_DEL, name, nl, 0, 0))) return rc;
    if (isdir) {
        put_be32(dp->raw + 16, get_be32(dp->raw + 16) - 1);
        if ((rc = xfs_iwrite(fs, dp))) return rc;
    }
    return drop_link(fs, ino, isdir);
}

static int xw_rename(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *sp, *dp, *ip;
    uint64_t ino, old = 0;
    int rc = xfs_iget(fs, sdir, &sp);
    if (!rc) rc = xfs_iget(fs, ddir, &dp);
    if (!rc) rc = xfs_dir_lookup(fs, sp, sn, sl, &ino, 0);
    if (!rc) rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (!dl || dl > 255) return -ENAMETOOLONG;
    int isdir = S_ISDIR(xfs_imode(ip));
    uint8_t ft = mode_ftype(xfs_imode(ip));
    int exists = xfs_dir_lookup(fs, dp, dn, dl, &old, 0) == 0;
    if (exists) {
        if (old == ino) return 0;
        struct xfs_ino *op;
        if ((rc = xfs_iget(fs, old, &op))) return rc;
        int odir = S_ISDIR(xfs_imode(op));
        if (isdir && !odir) return -ENOTDIR;
        if (!isdir && odir) return -EISDIR;
        if (odir && (rc = dir_empty(fs, op))) return rc;
    }
    if (sdir == ddir) {
        /* one rewrite: drop the target name, rename the entry */
        struct xfs_dent *v;
        uint32_t n;
        uint64_t parent;
        if (xfs_dir_form(fs, sp) < 0) return -EIO;
        if ((rc = xfs_dir_list(fs, sp, &v, &n, &parent))) return rc;
        for (uint32_t i = 0; i < n; i++)
            if (exists && v[i].nlen == dl && !memcmp(v[i].name, dn, dl)) { memmove(&v[i], &v[i + 1], (n - i - 1) * sizeof *v); n--; break; }
        for (uint32_t i = 0; i < n; i++)
            if (v[i].nlen == sl && !memcmp(v[i].name, sn, sl)) {
                v[i].nlen = (uint8_t)dl;
                memcpy(v[i].name, dn, dl);
                v[i].name[dl] = 0;
                break;
            }
        rc = dir_write(fs, sp, v, n, parent);
        kmfree(v);
    } else {
        rc = exists ? dir_change(fs, dp, D_SET, dn, dl, ino, ft) : dir_change(fs, dp, D_ADD, dn, dl, ino, ft);
        if (!rc) rc = dir_change(fs, sp, D_DEL, sn, sl, 0, 0);
        if (!rc && isdir) {
            rc = dir_change(fs, ip, D_PARENT, 0, 0, ddir, 0);
            put_be32(sp->raw + 16, get_be32(sp->raw + 16) - 1);
            if (!exists) put_be32(dp->raw + 16, get_be32(dp->raw + 16) + 1);
            if (!rc) rc = xfs_iwrite(fs, sp);
            if (!rc) rc = xfs_iwrite(fs, dp);
        }
    }
    if (!rc && exists) {
        if (isdir && sdir == ddir) {
            put_be32(dp->raw + 16, get_be32(dp->raw + 16) - 1);
            rc = xfs_iwrite(fs, dp);
        }
        if (!rc) rc = drop_link(fs, old, isdir);
    }
    if (!rc) { touch(fs, ip, 0); rc = xfs_iwrite(fs, ip); }
    return rc;
}

static int xw_setattr(struct vfs_mnt *m, uint64_t ino, int what, uint32_t mode, int64_t mtime)
{
    struct xfs_fs *fs = XFS(m);
    struct xfs_ino *ip;
    int rc = xfs_iget(fs, ino, &ip);
    if (rc) return rc;
    if (what & VFS_SET_MODE) put_be16(ip->raw + 2, (uint16_t)((xfs_imode(ip) & S_IFMT) | (mode & 07777)));
    if (what & VFS_SET_MTIME) xfs_put_time(fs, ip->raw, 40, mtime);
    touch(fs, ip, 0);
    return xfs_iwrite(fs, ip);
}

/* The superblock's free-space and inode counters follow every operation
 * that changed them (one sector write, skipped when they did not change), so
 * the disk is consistent whenever no operation is running: a reset
 * without vfs_sync leaves nothing for xfs_repair. */
static ssize_t xs_write(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t n, uint64_t off)
{
    ssize_t r = xw_write(m, ino, buf, n, off);
    int rc = xfs_sb_write(XFS(m));
    return r >= 0 && rc ? rc : r;
}
static int xs_truncate(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{
    int r = xw_truncate(m, ino, len), rc = xfs_sb_write(XFS(m));
    return r ? r : rc;
}
static int xs_prealloc(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{
    int r = xw_prealloc(m, ino, len), rc = xfs_sb_write(XFS(m));
    return r ? r : rc;
}
static int xs_create(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint32_t mode,
                     const char *target, uint64_t *ino)
{
    int r = xw_create(m, dir, name, nl, mode, target, ino), rc = xfs_sb_write(XFS(m));
    return r ? r : rc;
}
static int xs_unlink(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{
    int r = xw_unlink(m, dir, name, nl, is_rmdir), rc = xfs_sb_write(XFS(m));
    return r ? r : rc;
}
static int xs_rename(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{
    int r = xw_rename(m, sdir, sn, sl, ddir, dn, dl), rc = xfs_sb_write(XFS(m));
    return r ? r : rc;
}

/* every operation under fs->oplk (the write-back cache commits
 * between operations, so what it journals is a whole file system); sync and
 * unmount take it themselves */
#define LK(m) struct xfs_fs *lfs = XFS(m); xfs_oplock(lfs)
#define UL() xc_op_end(lfs); xfs_opunlock(lfs)
/* a read-only operation: when the cache lacks something it is
 * read with oplk released and the operation runs again (xfs_cache.c), so `run`
 * must leave nothing behind but caches when it fails */
#define RD_OP(m, run) do { struct xfs_fs *rfs = XFS(m); int k_ = 0; rfs->nrd++; xfs_oplock(rfs); \
    do { xc_try(rfs, k_); run; } while (xc_again(rfs, &k_)); \
    xc_op_end(rfs); xfs_opunlock(rfs); rfs->nrd--; } while (0)
static int l_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, uint64_t *ino)
{ int r; RD_OP(m, r = xr_lookup(m, dir, name, l, ino)); return r; }
static int l_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{ int r; RD_OP(m, r = xr_getattr(m, ino, st)); return r; }
static ssize_t l_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    /* 1 MiB at a time: a try starts from the beginning of its piece */
    size_t done = 0;
    for (;;) {
        size_t c = n - done > (1u << 20) ? (1u << 20) : n - done;
        ssize_t r;
        RD_OP(m, r = xr_read(m, ino, (uint8_t *)buf + done, c, off + done));
        if (r < 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
        if ((size_t)r < c || done >= n) return (ssize_t)done;
    }
}
static ssize_t l_write(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t n, uint64_t off)
{ LK(m); ssize_t r = xs_write(m, ino, buf, n, off); UL(); return r; }
static int l_truncate(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{ LK(m); int r = xs_truncate(m, ino, len); UL(); return r; }
static int l_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{ int r; uint64_t c; RD_OP(m, (c = *cookie, r = xr_readdir(m, dir, &c, out))); *cookie = c; return r; }
static int l_create(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint32_t mode, const char *target, uint64_t *ino)
{ LK(m); int r = xs_create(m, dir, name, nl, mode, target, ino); UL(); return r; }
static int l_unlink(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{ LK(m); int r = xs_unlink(m, dir, name, nl, is_rmdir); UL(); return r; }
static int l_rename(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{ LK(m); int r = xs_rename(m, sdir, sn, sl, ddir, dn, dl); UL(); return r; }
static ssize_t l_readlink(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap)
{ ssize_t r; RD_OP(m, r = xr_readlink(m, ino, buf, cap)); return r; }
static int l_setattr(struct vfs_mnt *m, uint64_t ino, int what, uint32_t mode, int64_t mtime)
{ LK(m); int r = xw_setattr(m, ino, what, mode, mtime); UL(); return r; }
static int l_statfs(struct vfs_mnt *m, struct vfs_statfs *o)
{ LK(m); int r = xr_statfs(m, o); UL(); return r; }
static int l_prealloc(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{ LK(m); int r = xs_prealloc(m, ino, len); UL(); return r; }
static int l_bmap(struct vfs_mnt *m, uint64_t ino, uint64_t off, uint64_t *lba, uint64_t *bytes)
{ int r; RD_OP(m, r = xr_bmap(m, ino, off, lba, bytes)); return r; }

const struct vfs_fsops xfs_fsops = {
    l_lookup, l_getattr, l_read, l_write, l_truncate, l_readdir, l_create, l_unlink,
    l_rename, l_readlink, l_setattr, xr_sync, l_statfs, xr_unmount, l_prealloc, l_bmap,
};
