// SPDX-License-Identifier: GPL-2.0
/* The hash functions: from Linux's fs/ext4/hash.c, Copyright (C) 2002 by Theodore Ts'o; Daniel Phillips. */
/* The rest: Copyright (c) 2026 DevianceLe. */
/* ext4_dir.c -- directories, linear and indexed (htree: dir_index).  On-disk form and rules as in Linux's
 * fs/ext4/dir.c and namei.c; the hash functions (legacy, half MD4, TEA) are Linux's fs/ext4/hash.c (GPL-2.0, Daniel
 * Phillips, Theodore Ts'o), because the index is only right with exactly these.
 *
 * An index: block 0 holds "." and "..", then the root of a tree of (hash, block); the leaves are ordinary directory
 * blocks, each with the entries whose hash lies between its index entry and the next.  Bit 0 of an index entry's hash
 * says that names with the same hash go on from the leaf before. */
#include "ext4_int.h"

/* --------------------------------------------------------------- hash */
#define ROL(x, k) (((x) << (k)) | ((x) >> (32 - (k))))
#define F4(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define G4(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define H4(x, y, z) ((x) ^ (y) ^ (z))
#define RND(f, a, b, c, d, x, s) (a += f(b, c, d) + (x), a = ROL(a, s))
static void half_md4(uint32_t buf[4], const uint32_t in[8])
{
    uint32_t a = buf[0], b = buf[1], c = buf[2], d = buf[3];
    const uint32_t k2 = 0x5A827999u, k3 = 0x6ED9EBA1u;
    RND(F4, a, b, c, d, in[0], 3); RND(F4, d, a, b, c, in[1], 7); RND(F4, c, d, a, b, in[2], 11); RND(F4, b, c, d, a, in[3], 19);
    RND(F4, a, b, c, d, in[4], 3); RND(F4, d, a, b, c, in[5], 7); RND(F4, c, d, a, b, in[6], 11); RND(F4, b, c, d, a, in[7], 19);
    RND(G4, a, b, c, d, in[1] + k2, 3); RND(G4, d, a, b, c, in[3] + k2, 5); RND(G4, c, d, a, b, in[5] + k2, 9); RND(G4, b, c, d, a, in[7] + k2, 13);
    RND(G4, a, b, c, d, in[0] + k2, 3); RND(G4, d, a, b, c, in[2] + k2, 5); RND(G4, c, d, a, b, in[4] + k2, 9); RND(G4, b, c, d, a, in[6] + k2, 13);
    RND(H4, a, b, c, d, in[3] + k3, 3); RND(H4, d, a, b, c, in[7] + k3, 9); RND(H4, c, d, a, b, in[2] + k3, 11); RND(H4, b, c, d, a, in[6] + k3, 15);
    RND(H4, a, b, c, d, in[1] + k3, 3); RND(H4, d, a, b, c, in[5] + k3, 9); RND(H4, c, d, a, b, in[0] + k3, 11); RND(H4, b, c, d, a, in[4] + k3, 15);
    buf[0] += a; buf[1] += b; buf[2] += c; buf[3] += d;
}
static void tea(uint32_t buf[4], const uint32_t in[4])
{
    uint32_t sum = 0, b0 = buf[0], b1 = buf[1];
    for (int n = 0; n < 16; n++) {
        sum += 0x9E3779B9u;
        b0 += ((b1 << 4) + in[0]) ^ (b1 + sum) ^ ((b1 >> 5) + in[1]);
        b1 += ((b0 << 4) + in[2]) ^ (b0 + sum) ^ ((b0 >> 5) + in[3]);
    }
    buf[0] += b0; buf[1] += b1;
}
static int chr(const char *s, int i, int uns) { return uns ? (int)((const uint8_t *)s)[i] : (int)((const signed char *)s)[i]; }
static void str2buf(const char *msg, int len, uint32_t *buf, int num, int uns)
{
    uint32_t pad = (uint32_t)len | (uint32_t)len << 8, val;
    pad |= pad << 16;
    val = pad;
    if (len > num * 4) len = num * 4;
    for (int i = 0; i < len; i++) {
        val = (uint32_t)chr(msg, i, uns) + (val << 8);
        if (i % 4 == 3) { *buf++ = val; val = pad; num--; }
    }
    if (--num >= 0) *buf++ = val;
    while (--num >= 0) *buf++ = pad;
}
static uint32_t dhash(struct e4_fs *fs, int ver, const char *name, int len)
{
    uint32_t buf[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u }, in[8], h;
    if (ver <= 2 && (fs->flags & 2)) ver += 3;        /* the super block: characters are unsigned */
    int uns = ver >= 3;
    if (fs->hseed[0] | fs->hseed[1] | fs->hseed[2] | fs->hseed[3]) for (int i = 0; i < 4; i++) buf[i] = fs->hseed[i];
    switch (uns ? ver - 3 : ver) {
    case 0: {
        uint32_t h0 = 0x12a3fe2du, h1 = 0x37abe8f9u;
        for (int i = 0; i < len; i++) {
            h = h1 + (h0 ^ ((uint32_t)chr(name, i, uns) * 7152373u));
            if (h & 0x80000000u) h -= 0x7fffffffu;
            h1 = h0; h0 = h;
        }
        h = h0 << 1;
        break;
    }
    case 1:
        for (const char *p = name; len > 0; len -= 32, p += 32) { str2buf(p, len, in, 8, uns); half_md4(buf, in); }
        h = buf[1];
        break;
    default:
        for (const char *p = name; len > 0; len -= 16, p += 16) { str2buf(p, len, in, 4, uns); tea(buf, in); }
        h = buf[0];
        break;
    }
    h &= ~1u;
    if (h == 0xfffffffeu) h = 0xfffffffcu;
    return h;
}

/* ------------------------------------------------- blocks and entries */
/* an entry: inode (4), its length (2), name length (1), type (1), the name */
static uint32_t rlen(uint32_t nl) { return (8 + nl + 3) & ~3u; }
static uint32_t dend(struct e4_fs *fs) { return fs->bs - (fs->csum ? 12 : 0); }      /* where a leaf's entries end */
static uint32_t dsize(struct e4_fs *fs, struct e4_ino *dp) { return (uint32_t)(e4_size(dp) >> fs->blog); }
static int indexed(struct e4_fs *fs, struct e4_ino *dp) { return (fs->compat & EC_DIR_INDEX) && (e4_iflags(dp) & EF_INDEX); }

static uint32_t leaf_csum(struct e4_fs *fs, struct e4_ino *dp, const uint8_t *b) { return e4_crc(dp->iseed, b, fs->bs - 12); }
static void leaf_seal(struct e4_fs *fs, struct e4_ino *dp, struct e4_page *p)      /* the leaf changed */
{
    if (fs->csum) {
        uint8_t *t = p->d + fs->bs - 12;
        put_le32(t, 0); put_le16(t + 4, 12); t[6] = 0; t[7] = 0xDE;
        put_le32(t + 8, leaf_csum(fs, dp, p->d));
    }
    bc_dirty(fs, p);
}
/* an index block's (hash, block) list: where it begins; 0: this is not one */
static uint32_t dx_at(struct e4_fs *fs, const uint8_t *b, uint32_t lb)
{
    if (lb) return get_le16(b + 4) == fs->bs && !get_le32(b) ? 8 : 0;
    if (get_le16(b + 4) != 12 || get_le16(b + 16) != fs->bs - 12 || get_le32(b + 24) || b[29] != 8) return 0;
    return 24 + b[29];
}
static uint32_t dx_csum(struct e4_fs *fs, struct e4_ino *dp, const uint8_t *b, uint32_t at)
{
    static const uint8_t z[4];
    (void)fs;
    uint32_t lim = get_le16(b + at), cnt = get_le16(b + at + 2);
    uint32_t c = e4_crc(dp->iseed, b, at + cnt * 8);
    c = e4_crc(c, b + at + lim * 8, 4);
    return e4_crc(c, z, 4);
}
static void dx_seal(struct e4_fs *fs, struct e4_ino *dp, struct e4_page *p, uint32_t at)
{
    if (fs->csum) put_le32(p->d + at + get_le16(p->d + at) * 8 + 4, dx_csum(fs, dp, p->d, at));
    bc_dirty(fs, p);
}
static int bad_dir(struct e4_fs *fs, struct e4_ino *dp, uint32_t lb, const char *what)
{
    klog(KLOG_ERR, "ext4: %s: directory %u, block %u: %s", fs->dev->name, dp->ino, lb, what);
    return -EUCLEAN;
}
/* block lb of a directory, its form checked once.  dx: an index block is wanted (*at: its list) */
static int dblock(struct e4_fs *fs, struct e4_ino *dp, uint32_t lb, int dx, struct e4_page **out, uint32_t *at)
{
    int rc = e4_iload(fs, dp), unw;
    if (rc) return rc;
    uint64_t run, pb = e4_bmap(dp, lb, &run, &unw);
    if (pb == E4_NOBLK || unw) return -ENOENT;
    struct e4_page *p;
    if ((rc = bc_get(fs, pb, &p))) return rc;
    /* without checksums an index block and an empty leaf look the same; read as a leaf both are empty */
    uint32_t a = dx || (indexed(fs, dp) && (fs->csum || !lb)) ? dx_at(fs, p->d, lb) : 0;
    if (dx && !a) return bad_dir(fs, dp, lb, "its index is damaged");
    if (a) {
        uint32_t lim = get_le16(p->d + a), cnt = get_le16(p->d + a + 2);
        if (lim != (fs->bs - a - (fs->csum ? 8 : 0)) / 8 || cnt > lim || !cnt) return bad_dir(fs, dp, lb, "its index makes no sense");
    }
    if (!(p->flags & EP_OK)) {
        if (a) {
            uint32_t lim = get_le16(p->d + a);
            if (fs->csum && get_le32(p->d + a + lim * 8 + 4) != dx_csum(fs, dp, p->d, a)) return bad_dir(fs, dp, lb, "wrong checksum (index)");
        } else {
            if (fs->csum && (p->d[fs->bs - 5] != 0xDE || get_le32(p->d + fs->bs - 4) != leaf_csum(fs, dp, p->d))) return bad_dir(fs, dp, lb, "wrong checksum");
            for (uint32_t o = 0, l; o < fs->bs; o += l) {
                l = get_le16(p->d + o + 4);
                if (l < 8 || (l & 3) || o + l > fs->bs || (get_le32(p->d + o) && 8u + p->d[o + 6] > l)) return bad_dir(fs, dp, lb, "an entry makes no sense");
            }
        }
        p->flags |= EP_OK;
    }
    *out = p;
    if (at) *at = a;
    return 0;
}
/* the entry called name in a leaf: its offset, or -1; *prev the one before it */
static int leaf_find(struct e4_fs *fs, const uint8_t *b, const char *name, size_t nl, int *prev)
{
    int pv = -1;
    for (uint32_t o = 0, l; o + 8 <= fs->bs; pv = (int)o, o += l) {
        l = get_le16(b + o + 4);
        if (l < 8) return -1;
        if (get_le32(b + o) && b[o + 6] == nl && o + 8 + nl <= fs->bs && !memcmp(b + o + 8, name, nl)) { if (prev) *prev = pv; return (int)o; }
    }
    return -1;
}

/* ------------------------------------------------------------- lookup */
struct dxframe { struct e4_page *p; uint32_t lb, at, i; };     /* index block, its list, the entry taken */
#define DX_MAX 4
/* the way through the index to the leaf for hash h: frames f[0..*n-1], *leaf.  0, or -EUCLEAN */
static int dx_probe(struct e4_fs *fs, struct e4_ino *dp, uint32_t h, struct dxframe *f, int *n, uint32_t *leaf)
{
    uint32_t lb = 0;
    int rc, lev = 0, k = 0;
    do {
        struct dxframe *q = &f[k];
        q->lb = lb;
        if ((rc = dblock(fs, dp, lb, 1, &q->p, &q->at))) return rc == -ENOENT ? -EUCLEAN : rc;
        const uint8_t *b = q->p->d;
        if (!k) {
            lev = b[30];
            if (lev >= DX_MAX || b[28] > 5) return bad_dir(fs, dp, 0, "its index is of an unknown kind");
        }
        uint32_t lo = 1, hi = get_le16(b + q->at + 2);       /* the last entry whose hash is <= h */
        while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (get_le32(b + q->at + mid * 8) > h) hi = mid; else lo = mid + 1; }
        q->i = lo - 1;
        lb = get_le32(b + q->at + q->i * 8 + 4) & 0x0fffffff;
        k++;
    } while (k <= lev);
    *n = k;
    *leaf = lb;
    return 0;
}
/* the next leaf, when names with the same hash may go on there: 1 */
static int dx_more(struct e4_fs *fs, struct e4_ino *dp, uint32_t h, struct dxframe *f, int n, uint32_t *leaf)
{
    int k = n - 1;
    while (f[k].i + 1 >= get_le16(f[k].p->d + f[k].at + 2)) if (--k < 0) return 0;
    f[k].i++;
    uint32_t nh = get_le32(f[k].p->d + f[k].at + f[k].i * 8);
    if ((nh & ~1u) != h || !(nh & 1)) return 0;
    uint32_t lb = get_le32(f[k].p->d + f[k].at + f[k].i * 8 + 4) & 0x0fffffff;
    for (k++; k < n; k++) {
        int rc = dblock(fs, dp, lb, 1, &f[k].p, &f[k].at);
        if (rc) return rc;
        f[k].lb = lb; f[k].i = 0;
        lb = get_le32(f[k].p->d + f[k].at + 4) & 0x0fffffff;
    }
    *leaf = lb;
    return 1;
}
struct dpos { struct e4_page *p; uint32_t lb; int o, prev; };
/* where the entry is; -ENOENT */
static int dfind(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, struct dpos *d)
{
    int rc;
    int dots = nl <= 2 && name[0] == '.' && (nl == 1 || name[1] == '.');
    if (indexed(fs, dp) && !dots && !(e4_iflags(dp) & 0x40000000u) && !dp->dxbad) {
        struct dxframe f[DX_MAX + 1];
        uint32_t leaf, h;
        int n, k = 0;
        struct e4_page *r;
        if ((rc = dblock(fs, dp, 0, 1, &r, 0))) goto slow;
        h = dhash(fs, r->d[28], name, (int)nl);
        if ((rc = dx_probe(fs, dp, h, f, &n, &leaf))) goto slow;
        do {
            if ((rc = dblock(fs, dp, leaf, 0, &d->p, 0))) goto slow;
            if ((d->o = leaf_find(fs, d->p->d, name, nl, &d->prev)) >= 0) { d->lb = leaf; return 0; }
        } while ((k = dx_more(fs, dp, h, f, n, &leaf)) > 0);
        rc = k;
        if (!rc) return -ENOENT;
slow:
        if (rc == -EAGAIN || rc == -EIO || rc == -ENOMEM) return rc;
        dp->dxbad = 1;                                 /* a damaged index: from now on every block is looked at */
    }
    uint32_t nb = dsize(fs, dp);
    for (uint32_t lb = 0; lb < nb; lb++) {
        rc = dblock(fs, dp, lb, 0, &d->p, 0);
        if (rc == -ENOENT) continue;
        if (rc) return rc;
        if ((d->o = leaf_find(fs, d->p->d, name, nl, &d->prev)) >= 0) { d->lb = lb; return 0; }
        if (dots) break;
    }
    return -ENOENT;
}

/* a directory in the inode itself (inline data): [parent (4)] entries of 56 bytes, then those of the attribute */
static int inline_next(struct e4_fs *fs, struct e4_ino *dp, uint64_t *cookie, struct e4_dent *e, char *name)
{
    uint8_t *b;
    uint32_t len;
    int rc = e4_inline(fs, dp, &b, &len);
    if (rc) return rc;
    rc = 0;
    for (uint32_t o = *cookie < 4 ? 4 : (uint32_t)*cookie; o + 8 <= len;) {
        uint32_t l = get_le16(b + o + 4), nl = b[o + 6], end = o < 60 ? 60 : len;
        if (l < 8 || o + l > end) { if (o < 60 && !l) { o = 60; continue; } break; }
        if (get_le32(b + o) && nl && 8 + nl <= l) {
            e->ino = get_le32(b + o); e->nl = (uint8_t)nl; e->ft = b[o + 7];
            memcpy(name, b + o + 8, nl);
            name[nl] = 0;
            *cookie = o + l;
            rc = 1;
            break;
        }
        o += l;
    }
    kmfree(b);
    return rc;
}

int e4_dlookup(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t *ino, uint8_t *ft)
{
    if (e4_iflags(dp) & EF_ENCRYPT) return -EACCES;
    if (e4_iflags(dp) & EF_INLINE) {
        if (nl == 2 && name[0] == '.' && name[1] == '.') { *ino = get_le32(dp->raw + I_BLOCK); return 0; }
        uint64_t c = 0;
        struct e4_dent e;
        char *nm = kmalloc(256);
        int rc;
        if (!nm) return -ENOMEM;
        while ((rc = inline_next(fs, dp, &c, &e, nm)) > 0)
            if (e.nl == nl && !memcmp(nm, name, nl)) { *ino = e.ino; if (ft) *ft = e.ft; break; }
        kmfree(nm);
        return rc > 0 ? 0 : rc ? rc : -ENOENT;
    }
    struct dpos d;
    int rc = dfind(fs, dp, name, nl, &d);
    if (rc) return rc;
    *ino = get_le32(d.p->d + d.o);
    if (ft) *ft = fs->incompat & EI_FILETYPE ? d.p->d[d.o + 7] & 7 : 0;
    return *ino && *ino <= fs->inodes ? 0 : bad_dir(fs, dp, d.lb, "an entry names no inode");
}

/* the next real entry ("." and ".." left out) from byte *cookie on: 1, 0 at the end.  name: 256 bytes */
int e4_dnext(struct e4_fs *fs, struct e4_ino *dp, uint64_t *cookie, struct e4_dent *e, char *name)
{
    if (e4_iflags(dp) & EF_ENCRYPT) return -EACCES;
    if (e4_iflags(dp) & EF_INLINE) return inline_next(fs, dp, cookie, e, name);
    uint32_t nb = dsize(fs, dp);
    for (uint64_t c = *cookie; (c >> fs->blog) < nb;) {
        uint32_t lb = (uint32_t)(c >> fs->blog), from = (uint32_t)(c & (fs->bs - 1));
        struct e4_page *p;
        int rc = dblock(fs, dp, lb, 0, &p, 0);
        if (rc && rc != -ENOENT) return rc;
        for (uint32_t o = 0, l; !rc && o + 8 <= fs->bs; o += l) {
            const uint8_t *q = p->d + o;
            l = get_le16(q + 4);
            if (l < 8) break;
            if (o < from || !get_le32(q)) continue;          /* from: the entry there may have been merged away meanwhile */
            uint32_t nl = q[6];
            if (!nl || o + 8 + nl > fs->bs || (q[8] == '.' && (nl == 1 || (nl == 2 && q[9] == '.')))) continue;
            if (get_le32(q) > fs->inodes) continue;
            e->ino = get_le32(q); e->nl = (uint8_t)nl;
            e->ft = fs->incompat & EI_FILETYPE ? q[7] & 7 : 0;
            memcpy(name, q + 8, nl);
            name[nl] = 0;
            *cookie = ((uint64_t)lb << fs->blog) + o + l;
            return 1;
        }
        c = ((uint64_t)lb + 1) << fs->blog;
    }
    return 0;
}
int e4_dempty(struct e4_fs *fs, struct e4_ino *dp)
{
    uint64_t c = 0;
    struct e4_dent e;
    char *nm = kmalloc(256);
    if (!nm) return -ENOMEM;
    int rc = e4_dnext(fs, dp, &c, &e, nm);
    kmfree(nm);
    return rc > 0 ? -ENOTEMPTY : rc;
}

/* ------------------------------------------------------------ changes */
static void put_ent(uint8_t *q, uint32_t ino, uint32_t l, const char *name, size_t nl, uint8_t ft)
{
    put_le32(q, ino);
    put_le16(q + 4, (uint16_t)l);
    q[6] = (uint8_t)nl; q[7] = ft;
    memcpy(q + 8, name, nl);
    memset(q + 8 + nl, 0, rlen((uint32_t)nl) - 8 - nl);
}
/* the entry into a leaf that has room: 0, or -ENOSPC */
static int leaf_put(struct e4_fs *fs, struct e4_ino *dp, struct e4_page *p, const char *name, size_t nl, uint32_t ino, uint8_t ft)
{
    uint32_t need = rlen((uint32_t)nl), end = dend(fs);
    for (uint32_t o = 0, l; o < end; o += l) {
        uint8_t *q = p->d + o;
        l = get_le16(q + 4);
        if (l < 8 || o + l > end) break;
        uint32_t used = get_le32(q) ? rlen(q[6]) : 0;
        if (l < used + need) continue;
        if (used) { put_le16(q + 4, (uint16_t)used); q += used; l -= used; }
        put_ent(q, ino, l, name, nl, ft);
        leaf_seal(fs, dp, p);
        return 0;
    }
    return -ENOSPC;
}

/* one more block at the end: an empty leaf */
static int dgrow(struct e4_fs *fs, struct e4_ino *dp, uint32_t *lb, struct e4_page **pg)
{
    int rc = e4_grow(fs, dp, lb, pg);
    if (rc) return rc;
    put_le16((*pg)->d + 4, (uint16_t)dend(fs));
    leaf_seal(fs, dp, *pg);
    return 0;
}

struct dxe { uint32_t hash; uint16_t o, l; };
static int dxe_cmp(const void *a, const void *b)
{
    const struct dxe *x = a, *y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}
/* entries m[0..n-1] of the block old, packed into b */
static void leaf_pack(struct e4_fs *fs, uint8_t *b, const uint8_t *old, const struct dxe *m, uint32_t n)
{
    uint32_t end = dend(fs), o = 0;
    memset(b, 0, fs->bs);
    if (!n) { put_le16(b + 4, (uint16_t)end); return; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t l = m[i].l;
        memcpy(b + o, old + m[i].o, l);
        put_le16(b + o + 4, (uint16_t)(i + 1 == n ? end - o : l));
        o += l;
    }
}
static uint32_t leaf_map(struct e4_fs *fs, const uint8_t *b, uint32_t from, int ver, struct dxe *m)
{
    uint32_t n = 0, end = dend(fs);
    for (uint32_t o = from, l; o + 8 <= end; o += l) {
        l = get_le16(b + o + 4);
        if (l < 8) break;
        if (!get_le32(b + o)) continue;
        m[n].hash = ver < 0 ? 0 : dhash(fs, ver, (const char *)b + o + 8, b[o + 6]);
        m[n].o = (uint16_t)o; m[n].l = (uint16_t)rlen(b[o + 6]);
        n++;
    }
    return n;
}

static void dx_empty(struct e4_fs *fs, uint8_t *b, uint32_t at)
{
    put_le16(b + at, (uint16_t)((fs->bs - at - (fs->csum ? 8 : 0)) / 8));
    put_le16(b + at + 2, 0);
}
/* a linear directory of one block becomes an indexed one: its entries into block 1, the index root into block 0 */
static int make_index(struct e4_fs *fs, struct e4_ino *dp)
{
    struct e4_page *p, *q;
    uint32_t lb;
    int rc = dblock(fs, dp, 0, 0, &p, 0);
    if (rc) return rc;
    if (get_le16(p->d + 4) != 12 || p->d[6] != 1 || p->d[8] != '.' || p->d[18] != 2 || p->d[20] != '.' || p->d[21] != '.')
        return bad_dir(fs, dp, 0, "it does not begin with . and ..");
    uint8_t *old = kmalloc(fs->bs);
    struct dxe *m = kmalloc((fs->bs / 8) * sizeof *m);
    if (!old || !m) rc = -ENOMEM;
    if (!rc) rc = dgrow(fs, dp, &lb, &q);
    if (!rc && !(rc = dblock(fs, dp, 0, 0, &p, 0))) {
        memcpy(old, p->d, fs->bs);
        uint32_t n = leaf_map(fs, old, 12 + get_le16(old + 16), -1, m);
        leaf_pack(fs, q->d, old, m, n);
        leaf_seal(fs, dp, q);
        memset(p->d + 24, 0, fs->bs - 24);
        put_le16(p->d + 16, (uint16_t)(fs->bs - 12));
        p->d[28] = fs->hver <= 2 ? fs->hver : 1;
        p->d[29] = 8;
        dx_empty(fs, p->d, 32);
        put_le16(p->d + 34, 1);
        put_le32(p->d + 36, lb);
        put_le32(dp->raw + I_FLAGS, e4_iflags(dp) | EF_INDEX);
        e4_idirty(fs, dp, 1);
        dx_seal(fs, dp, p, 32);
    }
    kmfree(old); kmfree(m);
    return rc;
}
/* (hash, block) behind entry i of an index block that has room */
static void dx_insert(struct e4_fs *fs, struct e4_ino *dp, struct e4_page *p, uint32_t at, uint32_t i, uint32_t hash, uint32_t lb)
{
    uint8_t *b = p->d + at;
    uint32_t cnt = get_le16(b + 2);
    memmove(b + (i + 2) * 8, b + (i + 1) * 8, (cnt - i - 1) * 8);
    put_le32(b + (i + 1) * 8, hash);
    put_le32(b + (i + 1) * 8 + 4, lb);
    put_le16(b + 2, (uint16_t)(cnt + 1));
    dx_seal(fs, dp, p, at);
}
static int dx_full(const struct dxframe *f) { return get_le16(f->p->d + f->at + 2) >= get_le16(f->p->d + f->at); }

/* room for one more entry in the lowest index block on the way to h.  1: something was split, look again */
static int dx_room(struct e4_fs *fs, struct e4_ino *dp, struct dxframe *f, int n)
{
    if (!dx_full(&f[n - 1])) return 0;
    struct e4_page *q;
    uint32_t lb;
    int k = n - 1, rc;
    while (k > 0 && dx_full(&f[k - 1])) k--;           /* the highest full one below one with room */
    uint8_t *old = kmalloc(fs->bs);
    if (!old) return -ENOMEM;
    if (!k) {
        /* the root is full: its list goes into a new block below it */
        if (f[0].p->d[30] >= (fs->incompat & EI_LARGEDIR ? 2 : 1)) { kmfree(old); return -ENOSPC; }
        uint32_t at = f[0].at;
        if ((rc = dgrow(fs, dp, &lb, &q))) { kmfree(old); return rc; }
        struct e4_page *r;
        if ((rc = dblock(fs, dp, 0, 1, &r, &at))) { kmfree(old); return rc; }
        uint32_t cnt = get_le16(r->d + at + 2);
        memset(q->d, 0, fs->bs);
        put_le16(q->d + 4, (uint16_t)fs->bs);
        dx_empty(fs, q->d, 8);
        memcpy(q->d + 8 + 4, r->d + at + 4, cnt * 8 - 4);
        put_le16(q->d + 10, (uint16_t)cnt);
        dx_seal(fs, dp, q, 8);
        memset(r->d + at + 4, 0, fs->bs - at - 4);
        put_le16(r->d + at + 2, 1);
        put_le32(r->d + at + 4, lb);
        r->d[30]++;
        dx_seal(fs, dp, r, at);
        kmfree(old);
        return 1;
    }
    /* the upper half of a full block into a new one beside it */
    uint32_t mylb = f[k].lb, plb = f[k - 1].lb, pi = f[k - 1].i, at, pat;
    struct e4_page *p, *pp;
    if (!(rc = dgrow(fs, dp, &lb, &q)) && !(rc = dblock(fs, dp, mylb, 1, &p, &at)) && !(rc = dblock(fs, dp, plb, 1, &pp, &pat))) {
        uint32_t cnt = get_le16(p->d + at + 2), lo = cnt / 2, hi = cnt - lo, h = get_le32(p->d + at + lo * 8);
        memset(q->d, 0, fs->bs);
        put_le16(q->d + 4, (uint16_t)fs->bs);
        dx_empty(fs, q->d, 8);
        memcpy(q->d + 12, p->d + at + lo * 8 + 4, hi * 8 - 4);
        put_le16(q->d + 10, (uint16_t)hi);
        dx_seal(fs, dp, q, 8);
        put_le16(p->d + at + 2, (uint16_t)lo);
        dx_seal(fs, dp, p, at);
        dx_insert(fs, dp, pp, pat, pi, h, lb);
        rc = 1;
    }
    kmfree(old);
    return rc;
}

static int dx_add(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t ino, uint8_t ft)
{
    for (int tries = 0; tries < 12; tries++) {
        struct dxframe f[DX_MAX + 1];
        struct e4_page *r, *p, *q;
        uint32_t leaf, lb;
        int n, rc = dblock(fs, dp, 0, 1, &r, 0);
        if (rc) return rc == -ENOENT ? -EUCLEAN : rc;
        int ver = r->d[28];
        uint32_t h = dhash(fs, ver, name, (int)nl);
        if ((rc = dx_probe(fs, dp, h, f, &n, &leaf)) || (rc = dblock(fs, dp, leaf, 0, &p, 0))) return rc == -ENOENT ? -EUCLEAN : rc;
        if ((rc = leaf_put(fs, dp, p, name, nl, ino, ft)) != -ENOSPC) return rc;
        /* the leaf is full: split it; first a place for the new index entry */
        if ((rc = dx_room(fs, dp, f, n)) < 0) return rc;
        if (rc) continue;
        uint8_t *old = kmalloc(fs->bs);
        struct dxe *m = kmalloc((fs->bs / 8) * sizeof *m);
        uint32_t ilb = f[n - 1].lb, ii = f[n - 1].i, at;
        rc = old && m ? dgrow(fs, dp, &lb, &q) : -ENOMEM;
        struct e4_page *ip;
        if (!rc && !(rc = dblock(fs, dp, leaf, 0, &p, 0)) && !(rc = dblock(fs, dp, ilb, 1, &ip, &at))) {
            memcpy(old, p->d, fs->bs);
            uint32_t c = leaf_map(fs, old, 0, ver, m), tot = 0, sum = 0, s = 0;
            kqsort(m, c, sizeof *m, dxe_cmp);
            for (uint32_t i = 0; i < c; i++) tot += m[i].l;
            while (s < c && (sum + m[s].l) * 2 <= tot) sum += m[s++].l;
            if (!s) s = 1;
            if (c < 2 || s >= c) rc = c < 2 ? -EUCLEAN : 0;
            if (s >= c) s = c - 1;
            if (!rc) {
                uint32_t h2 = m[s].hash;
                leaf_pack(fs, q->d, old, m + s, c - s);
                leaf_seal(fs, dp, q);
                leaf_pack(fs, p->d, old, m, s);
                leaf_seal(fs, dp, p);
                dx_insert(fs, dp, ip, at, ii, h2 + (h2 == m[s - 1].hash), lb);
                rc = leaf_put(fs, dp, h >= h2 ? q : p, name, nl, ino, ft);
            }
        }
        kmfree(old); kmfree(m);
        if (rc != -ENOSPC) return rc;
        if (tries > 8) return rc;
    }
    return -ENOSPC;
}

int e4_dadd(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t ino, uint8_t ft)
{
    int rc = e4_iload(fs, dp);
    if (rc) return rc;
    if (!(fs->incompat & EI_FILETYPE)) ft = 0;
    if (indexed(fs, dp)) return dp->dxbad ? -EUCLEAN : dx_add(fs, dp, name, nl, ino, ft);
    uint32_t nb = dsize(fs, dp);
    struct e4_page *p;
    for (uint32_t lb = 0; lb < nb; lb++) {
        if ((rc = dblock(fs, dp, lb, 0, &p, 0)) == -ENOENT) continue;
        if (rc) return rc;
        if ((rc = leaf_put(fs, dp, p, name, nl, ino, ft)) != -ENOSPC) return rc;
    }
    if (nb == 1 && (fs->compat & EC_DIR_INDEX)) return (rc = make_index(fs, dp)) ? rc : dx_add(fs, dp, name, nl, ino, ft);
    uint32_t lb;
    if ((rc = dgrow(fs, dp, &lb, &p))) return rc;
    return leaf_put(fs, dp, p, name, nl, ino, ft);
}
int e4_ddel(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl)
{
    struct dpos d;
    int rc = dfind(fs, dp, name, nl, &d);
    if (rc) return rc;
    uint8_t *q = d.p->d + d.o;
    if (d.prev >= 0) {
        uint8_t *v = d.p->d + d.prev;
        uint32_t l = get_le16(q + 4);
        put_le16(v + 4, (uint16_t)(get_le16(v + 4) + l));
        memset(q, 0, 8);
    } else put_le32(q, 0);
    leaf_seal(fs, dp, d.p);
    return 0;
}
int e4_dset(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t ino, uint8_t ft)
{
    struct dpos d;
    int rc = dfind(fs, dp, name, nl, &d);
    if (rc) return rc;
    put_le32(d.p->d + d.o, ino);
    d.p->d[d.o + 7] = fs->incompat & EI_FILETYPE ? ft : 0;
    uint32_t at = d.lb || !indexed(fs, dp) ? 0 : dx_at(fs, d.p->d, 0);
    if (at) dx_seal(fs, dp, d.p, at); else leaf_seal(fs, dp, d.p);
    return 0;
}
/* a new directory's first block */
int e4_dinit(struct e4_fs *fs, struct e4_ino *dp, uint32_t parent)
{
    uint32_t lb;
    struct e4_page *p;
    int rc = dgrow(fs, dp, &lb, &p);
    if (rc) return rc;
    uint8_t ft = fs->incompat & EI_FILETYPE ? 2 : 0;
    put_ent(p->d, dp->ino, 12, ".", 1, ft);
    put_ent(p->d + 12, parent, dend(fs) - 12, "..", 2, ft);
    leaf_seal(fs, dp, p);
    return 0;
}
int e4_dparent(struct e4_fs *fs, struct e4_ino *dp, uint32_t parent) { return e4_dset(fs, dp, "..", 2, parent, 2); }
