/* xfs_alloc.c -- XFS free space and inode chunks, per allocation group.
 *
 * At mount (writable) each AG's bnobt and inobt are read into sorted
 * arrays, and the blocks of all four AG btrees (bno, cnt, ino, fino) are
 * remembered.  Allocations and frees change the arrays; xfs_ag_commit then
 * rewrites the btrees from them: the same blocks are reused, missing ones
 * come from the AGFL, spare ones go back to it, and the AGFL is kept at the
 * kernel's minimum (xfs_alloc_min_freelist) plus a little, refilled from
 * free space.  The records are spread evenly over the leaves, so every
 * non-root block holds at least half its maximum.
 */
#include "xfs_int.h"

uint64_t xfs_touched_free, xfs_touched_ino;

#define T_BNO 0
#define T_CNT 1
#define T_INO 2
#define T_FINO 3

static uint64_t secoff(struct xfs_fs *fs, uint32_t n) { return (uint64_t)n * (fs->sectsize / 512); }

static int push32(uint32_t **v, uint32_t *n, uint32_t *cap, uint32_t x)
{
    if (*n == *cap) {
        uint32_t c = *cap ? *cap * 2 : 16;
        uint32_t *nv = krealloc(*v, c * sizeof *nv);
        if (!nv) return -ENOMEM;
        *v = nv;
        *cap = c;
    }
    (*v)[(*n)++] = x;
    return 0;
}

/* ------------------------------------------------------------- loading */
struct walkctx { struct xfs_fs *fs; struct xfs_ag *ag; int tree; uint32_t recsz, keysz; uint32_t magic; };

static int fr_push(struct xfs_ag *ag, uint32_t s, uint32_t l)
{
    if (ag->nfr == ag->capfr) {
        uint32_t c = ag->capfr ? ag->capfr * 2 : 64;
        struct xfs_fext *n = krealloc(ag->fr, c * sizeof *n);
        if (!n) return -ENOMEM;
        ag->fr = n;
        ag->capfr = c;
    }
    ag->fr[ag->nfr].start = s;
    ag->fr[ag->nfr++].len = l;
    return 0;
}
static int ir_push(struct xfs_ag *ag, const struct xfs_irec *r)
{
    if (ag->nir == ag->capir) {
        uint32_t c = ag->capir ? ag->capir * 2 : 16;
        struct xfs_irec *n = krealloc(ag->ir, c * sizeof *n);
        if (!n) return -ENOMEM;
        ag->ir = n;
        ag->capir = c;
    }
    ag->ir[ag->nir++] = *r;
    return 0;
}

static int walk(struct walkctx *w, uint32_t agbno, int depth, uint8_t *b)
{
    struct xfs_fs *fs = w->fs;
    struct xfs_ag *ag = w->ag;
    if (depth > 10 || agbno >= ag->length) return -EIO;
    int rc = xfs_rd(fs, xfs_agb_to_daddr(fs, ag->agno, agbno), fs->spb, b + depth * fs->bs);
    uint8_t *p = b + depth * fs->bs;
    if (rc) return rc;
    if (get_be32(p) != w->magic || get_le32(p + 52) != xfs_crc(p, fs->bs, 52)) {
        klog(KLOG_WARN, "xfs: AG %u: bad btree block %u (magic %x)", ag->agno, agbno, get_be32(p));
        return -EIO;
    }
    if ((rc = push32(&ag->tb[w->tree], &ag->ntb[w->tree], &ag->captb[w->tree], agbno))) return rc;
    uint16_t level = get_be16(p + 4), n = get_be16(p + 6);
    if (level == 0) {
        for (uint16_t i = 0; i < n && !rc; i++) {
            const uint8_t *r = p + 56 + i * w->recsz;
            if (w->tree == T_BNO) rc = fr_push(ag, get_be32(r), get_be32(r + 4));
            else if (w->tree == T_INO) {
                struct xfs_irec ir;
                ir.startino = get_be32(r);
                if (fs->spinodes) { ir.holemask = get_be16(r + 4); ir.count = r[6]; ir.freecount = r[7]; }
                else { ir.holemask = 0; ir.count = 64; ir.freecount = (uint8_t)get_be32(r + 4); }
                ir.free = get_be64(r + 8);
                rc = ir_push(ag, &ir);
            }
        }
        return rc;
    }
    uint32_t mx = (fs->bs - 56) / (w->keysz + 4);
    for (uint16_t i = 0; i < n && !rc; i++) {
        rc = walk(w, get_be32(p + 56 + mx * w->keysz + i * 4), depth + 1, b);
        p = b + depth * fs->bs;                 /* (the child used the next slot) */
    }
    return rc;
}

int xfs_ag_load(struct xfs_fs *fs, uint32_t agno)
{
    struct xfs_ag *ag = &fs->ag[agno];
    if (ag->loaded) return 0;
    uint64_t base = xfs_agb_to_daddr(fs, agno, 0);
    ag->agf_raw = kmalloc(fs->sectsize);
    ag->agi_raw = kmalloc(fs->sectsize);
    uint8_t *fl = kmalloc(fs->sectsize), *b = kmalloc(fs->bs * 11);
    int rc = (!ag->agf_raw || !ag->agi_raw || !fl || !b) ? -ENOMEM : 0;
    if (!rc) rc = xfs_rd(fs, base + secoff(fs, 1), fs->sectsize / 512, ag->agf_raw);
    if (!rc) rc = xfs_rd(fs, base + secoff(fs, 2), fs->sectsize / 512, ag->agi_raw);
    if (!rc) rc = xfs_rd(fs, base + secoff(fs, 3), fs->sectsize / 512, fl);
    const uint8_t *f = ag->agf_raw, *i = ag->agi_raw;
    if (!rc && (get_be32(f) != XFS_AGF_MAGIC || get_le32(f + 216) != xfs_crc(f, fs->sectsize, 216) ||
                get_be32(i) != XFS_AGI_MAGIC || get_le32(i + 312) != xfs_crc(i, fs->sectsize, 312) ||
                get_be32(fl) != XFS_AGFL_MAGIC || get_le32(fl + 32) != xfs_crc(fl, fs->sectsize, 32) ||
                get_be32(f + 8) != agno || get_be32(f + 12) != ag->length))
        rc = -EIO;
    if (!rc) {
        ag->bno_root = get_be32(f + 16); ag->cnt_root = get_be32(f + 20);
        ag->bno_level = get_be32(f + 28); ag->cnt_level = get_be32(f + 32);
        uint32_t first = get_be32(f + 40);
        ag->flcount = get_be32(f + 48);
        ag->freeblks = get_be32(f + 52); ag->longest = get_be32(f + 56); ag->btreeblks = get_be32(f + 60);
        ag->agfl_size = (fs->sectsize - 36) / 4;
        ag->agfl = kmalloc(ag->agfl_size * 4);
        if (!ag->agfl || ag->flcount > ag->agfl_size || first >= ag->agfl_size) rc = rc ? rc : -EIO;
        for (uint32_t k = 0; !rc && k < ag->flcount; k++) ag->agfl[k] = get_be32(fl + 36 + ((first + k) % ag->agfl_size) * 4);
        ag->icount = get_be32(i + 16); ag->ino_root = get_be32(i + 20); ag->ino_level = get_be32(i + 24);
        ag->ifree = get_be32(i + 28); ag->newino = get_be32(i + 32); ag->dirino = get_be32(i + 36);
        ag->fino_root = get_be32(i + 328); ag->fino_level = get_be32(i + 332);
        ag->iblocks = get_be32(i + 336); ag->fblocks = get_be32(i + 340);
        for (int k = 0; k < 64; k++)
            if (get_be32(i + 40 + k * 4) != NULLAGINO) {
                klog(KLOG_WARN, "xfs: AG %u has unlinked inodes; mounted read-only", agno);
                rc = -EIO;
            }
    }
    struct walkctx w = { fs, ag, T_BNO, 8, 8, XFS_ABTB_MAGIC };
    if (!rc) rc = walk(&w, ag->bno_root, 0, b);
    w.tree = T_CNT; w.magic = XFS_ABTC_MAGIC;
    if (!rc) rc = walk(&w, ag->cnt_root, 0, b);
    w.tree = T_INO; w.magic = XFS_IBT_MAGIC; w.recsz = 16; w.keysz = 4;
    if (!rc) rc = walk(&w, ag->ino_root, 0, b);
    w.tree = T_FINO; w.magic = XFS_FIBT_MAGIC;
    if (!rc && fs->finobt) rc = walk(&w, ag->fino_root, 0, b);
    kmfree(fl);
    kmfree(b);
    if (!rc) ag->loaded = 1;
    return rc;
}

/* --------------------------------------------------------- free extents */
static void fr_remove(struct xfs_ag *ag, uint32_t idx, uint32_t s, uint32_t l)
{
    struct xfs_fext *e = &ag->fr[idx];
    uint32_t es = e->start, ee = e->start + e->len;
    if (s == es && s + l == ee) {
        memmove(e, e + 1, (ag->nfr - idx - 1) * sizeof *e);
        ag->nfr--;
    } else if (s == es) { e->start += l; e->len -= l; }
    else if (s + l == ee) e->len -= l;
    else {
        /* split: [es, s) and [s+l, ee) */
        e->len = s - es;
        if (fr_push(ag, 0, 0)) return;                  /* (out of memory: leaks the tail) */
        memmove(&ag->fr[idx + 2], &ag->fr[idx + 1], (ag->nfr - idx - 2) * sizeof *e);
        ag->fr[idx + 1].start = s + l;
        ag->fr[idx + 1].len = ee - (s + l);
    }
    ag->freeblks -= l;
}

static void fr_insert(struct xfs_ag *ag, uint32_t s, uint32_t l)
{
    uint32_t lo = 0, hi = ag->nfr;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (ag->fr[m].start < s) lo = m + 1; else hi = m; }
    ag->freeblks += l;
    int mprev = lo > 0 && ag->fr[lo - 1].start + ag->fr[lo - 1].len == s;
    int mnext = lo < ag->nfr && s + l == ag->fr[lo].start;
    if (mprev && mnext) {
        ag->fr[lo - 1].len += l + ag->fr[lo].len;
        memmove(&ag->fr[lo], &ag->fr[lo + 1], (ag->nfr - lo - 1) * sizeof ag->fr[0]);
        ag->nfr--;
    } else if (mprev) ag->fr[lo - 1].len += l;
    else if (mnext) { ag->fr[lo].start = s; ag->fr[lo].len += l; }
    else {
        if (fr_push(ag, 0, 0)) { ag->freeblks -= l; return; }
        memmove(&ag->fr[lo + 1], &ag->fr[lo], (ag->nfr - lo - 1) * sizeof ag->fr[0]);
        ag->fr[lo].start = s;
        ag->fr[lo].len = l;
    }
}

static uint32_t min_freelist(struct xfs_fs *fs, uint32_t bl, uint32_t cl)
{
    uint32_t a = bl + 1 < fs->alloc_maxlevels ? bl + 1 : fs->alloc_maxlevels;
    uint32_t c = cl + 1 < fs->alloc_maxlevels ? cl + 1 : fs->alloc_maxlevels;
    return a * 2 - 2 + c * 2 - 2;
}

/* take len blocks (aligned) from this AG's free space; 0 or -ENOSPC */
static int ag_take(struct xfs_fs *fs, struct xfs_ag *ag, uint32_t near, uint32_t want, uint32_t align, int exact,
                   uint32_t reserve, uint32_t *start, uint32_t *got)
{
    (void)fs;
    if (ag->freeblks <= reserve) return -ENOSPC;
    uint32_t avail = ag->freeblks - reserve;
    if (want > avail) { if (exact) return -ENOSPC; want = avail; }
    if (!align) align = 1;
    /* 1. right at near (extending a file in place) */
    if (near != NULLAGBLOCK && align == 1)
        for (uint32_t i = 0; i < ag->nfr; i++) {
            struct xfs_fext *e = &ag->fr[i];
            if (e->start > near) break;
            if (near < e->start + e->len) {
                uint32_t k = e->start + e->len - near;
                if (k >= want || !exact) {
                    k = k < want ? k : want;
                    fr_remove(ag, i, near, k);
                    *start = near; *got = k;
                    return 0;
                }
                break;
            }
        }
    /* 2. the first extent that holds all of it */
    for (uint32_t i = 0; i < ag->nfr; i++) {
        struct xfs_fext *e = &ag->fr[i];
        uint32_t s = (e->start + align - 1) / align * align;
        if (s >= e->start + e->len || e->start + e->len - s < want) continue;
        fr_remove(ag, i, s, want);
        *start = s; *got = want;
        return 0;
    }
    if (exact) return -ENOSPC;
    /* 3. the biggest piece there is */
    uint32_t bi = 0, bl = 0;
    for (uint32_t i = 0; i < ag->nfr; i++) if (ag->fr[i].len > bl) { bl = ag->fr[i].len; bi = i; }
    if (!bl) return -ENOSPC;
    uint32_t k = bl < want ? bl : want;
    *start = ag->fr[bi].start;
    *got = k;
    fr_remove(ag, bi, *start, k);
    return 0;
}

int xfs_alloc(struct xfs_fs *fs, uint32_t agno_hint, uint64_t near_fsb, uint32_t want, uint32_t align,
              int exact, uint64_t *fsb, uint32_t *got)
{
    if (fs->rdonly) return -EROFS;
    for (uint32_t k = 0; k < fs->agcount; k++) {
        uint32_t a = (agno_hint + k) % fs->agcount;
        struct xfs_ag *ag = &fs->ag[a];
        uint32_t near = near_fsb != NULLFSBLOCK && xfs_fsb_agno(fs, near_fsb) == a ? xfs_fsb_agbno(fs, near_fsb) : NULLAGBLOCK;
        uint32_t s, g;
        uint32_t reserve = min_freelist(fs, 5, 5) + 16;    /* AGFL refills and btree growth */
        if (ag_take(fs, ag, near, want, align, exact, reserve, &s, &g) == 0) {
            *fsb = xfs_agb_to_fsb(fs, a, s);
            *got = g;
            xfs_touched_free |= 1ull << a;
            return 0;
        }
    }
    return -ENOSPC;
}

void xfs_free_mem(struct xfs_fs *fs, uint64_t fsb, uint32_t len)
{
    uint32_t a = xfs_fsb_agno(fs, fsb);
    if (a >= fs->agcount || !len) return;
    if (xc_free(fs, a, xfs_fsb_agbno(fs, fsb), len)) return;     /* busy until its commit is on the disk */
    fr_insert(&fs->ag[a], xfs_fsb_agbno(fs, fsb), len);
    xfs_touched_free |= 1ull << a;
}

/* busy extents in and out of the free space */
void xfs_fr_insert(struct xfs_fs *fs, uint32_t agno, uint32_t agbno, uint32_t len)
{
    if (agno >= fs->agcount || !len) return;
    fr_insert(&fs->ag[agno], agbno, len);
    xfs_touched_free |= 1ull << agno;
}
/* the parts of [agbno, agbno+len) that are free, taken out (got(each)); no btree rewrite */
uint32_t xfs_fr_take(struct xfs_fs *fs, uint32_t agno, uint32_t agbno, uint32_t len,
                     void (*got)(void *arg, uint32_t s, uint32_t l), void *arg)
{
    if (agno >= fs->agcount) return 0;
    struct xfs_ag *ag = &fs->ag[agno];
    uint32_t total = 0, end = agbno + len;
    for (uint32_t i = 0; i < ag->nfr;) {
        struct xfs_fext *e = &ag->fr[i];
        uint32_t es = e->start, ee = e->start + e->len;
        if (ee <= agbno) { i++; continue; }
        if (es >= end) break;
        uint32_t s = es > agbno ? es : agbno, t = ee < end ? ee : end;
        fr_remove(ag, i, s, t - s);
        got(arg, s, t - s);
        total += t - s;
        /* fr[i] now starts at or after t (or was split / removed): look at i again */
        if (i < ag->nfr && ag->fr[i].start < t) i++;
    }
    return total;
}

/* ------------------------------------------------------- btree writing */
void xfs_btree_hdr(struct xfs_fs *fs, uint8_t *b, uint32_t magic, uint16_t level, uint16_t numrecs,
                   uint32_t agno, uint32_t agbno, uint32_t left, uint32_t right)
{
    memset(b, 0, 56);
    put_be32(b, magic);
    put_be16(b + 4, level);
    put_be16(b + 6, numrecs);
    put_be32(b + 8, left);
    put_be32(b + 12, right);
    put_be64(b + 16, xfs_agb_to_daddr(fs, agno, agbno));
    memcpy(b + 32, fs->uuid, 16);
    put_be32(b + 48, agno);
}

/* blocks (and height) a btree of n records needs */
static uint32_t bt_blocks(uint32_t n, uint32_t mleaf, uint32_t mnode, uint32_t *height)
{
    uint32_t tot = 0, h = 0, cnt = n ? (n + mleaf - 1) / mleaf : 1;
    for (;;) {
        tot += cnt;
        h++;
        if (cnt == 1) break;
        cnt = (cnt + mnode - 1) / mnode;
    }
    if (height) *height = h;
    return tot;
}

/* write a btree over blks[] (exactly bt_blocks() of them): records are
 * recsz bytes, a record's key is its first keysz bytes (bno/cnt: the whole
 * record; inobt: startino) */
static int bt_write(struct xfs_fs *fs, uint32_t agno, uint32_t magic, const uint8_t *recs, uint32_t n,
                    uint32_t recsz, uint32_t keysz, const uint32_t *blks, uint32_t *root, uint32_t *height)
{
    uint32_t mleaf = (fs->bs - 56) / recsz, mnode = (fs->bs - 56) / (keysz + 4);
    uint32_t cnt = n ? (n + mleaf - 1) / mleaf : 1, used = 0, level = 0;
    uint8_t *b = kmalloc(fs->bs);
    uint8_t *keys = kmalloc((size_t)cnt * keysz + 8);
    int rc = (!b || !keys) ? -ENOMEM : 0;
    /* leaves */
    uint32_t idx = 0;
    for (uint32_t i = 0; i < cnt && !rc; i++) {
        uint32_t k = n / cnt + (i < n % cnt);
        memset(b, 0, fs->bs);
        xfs_btree_hdr(fs, b, magic, 0, (uint16_t)k, agno, blks[used + i],
                      i ? blks[used + i - 1] : NULLAGBLOCK, i + 1 < cnt ? blks[used + i + 1] : NULLAGBLOCK);
        memcpy(b + 56, recs + (size_t)idx * recsz, (size_t)k * recsz);
        if (k) memcpy(keys + (size_t)i * keysz, recs + (size_t)idx * recsz, keysz);
        else memset(keys + (size_t)i * keysz, 0, keysz);
        idx += k;
        xfs_set_crc(b, fs->bs, 52);
        rc = xfs_wr(fs, xfs_agb_to_daddr(fs, agno, blks[used + i]), fs->spb, b);
    }
    uint32_t prev_first = used;
    used += cnt;
    /* node levels */
    while (cnt > 1 && !rc) {
        level++;
        uint32_t ncnt = (cnt + mnode - 1) / mnode, ci = 0;
        for (uint32_t i = 0; i < ncnt && !rc; i++) {
            uint32_t k = cnt / ncnt + (i < cnt % ncnt);
            memset(b, 0, fs->bs);
            xfs_btree_hdr(fs, b, magic, (uint16_t)level, (uint16_t)k, agno, blks[used + i],
                          i ? blks[used + i - 1] : NULLAGBLOCK, i + 1 < ncnt ? blks[used + i + 1] : NULLAGBLOCK);
            for (uint32_t j = 0; j < k; j++) {
                memcpy(b + 56 + j * keysz, keys + (size_t)(ci + j) * keysz, keysz);
                put_be32(b + 56 + mnode * keysz + j * 4, blks[prev_first + ci + j]);
            }
            memmove(keys + (size_t)i * keysz, keys + (size_t)ci * keysz, keysz);
            ci += k;
            xfs_set_crc(b, fs->bs, 52);
            rc = xfs_wr(fs, xfs_agb_to_daddr(fs, agno, blks[used + i]), fs->spb, b);
        }
        prev_first = used;
        used += ncnt;
        cnt = ncnt;
    }
    *root = blks[used - 1];
    *height = level + 1;
    kmfree(b);
    kmfree(keys);
    return rc;
}

static int cnt_cmp(const void *a, const void *b)
{
    const struct xfs_fext *x = a, *y = b;
    if (x->len != y->len) return x->len < y->len ? -1 : 1;
    return x->start < y->start ? -1 : x->start > y->start;
}

static void ext_sort_cnt(struct xfs_fext *v, uint32_t n)
{
    /* heap sort (n may be thousands; kqsort is insertion-only) */
    for (uint32_t s = n / 2; s-- > 0;) {
        for (uint32_t r = s;;) {
            uint32_t c = 2 * r + 1;
            if (c >= n) break;
            if (c + 1 < n && cnt_cmp(&v[c], &v[c + 1]) < 0) c++;
            if (cnt_cmp(&v[r], &v[c]) >= 0) break;
            struct xfs_fext t = v[r]; v[r] = v[c]; v[c] = t;
            r = c;
        }
    }
    for (uint32_t end = n; end-- > 1;) {
        struct xfs_fext t = v[0]; v[0] = v[end]; v[end] = t;
        for (uint32_t r = 0;;) {
            uint32_t c = 2 * r + 1;
            if (c >= end) break;
            if (c + 1 < end && cnt_cmp(&v[c], &v[c + 1]) < 0) c++;
            if (cnt_cmp(&v[r], &v[c]) >= 0) break;
            struct xfs_fext t2 = v[r]; v[r] = v[c]; v[c] = t2;
            r = c;
        }
    }
}

static uint32_t nfino(struct xfs_ag *ag)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < ag->nir; i++) n += ag->ir[i].freecount > 0;
    return n;
}

int xfs_ag_commit(struct xfs_fs *fs, struct xfs_ag *ag, int which)
{
    (void)which;
    if (fs->rdonly) return -EROFS;
    uint32_t need[4], h[4] = { 1, 1, 1, 1 };
    uint32_t mb_leaf = (fs->bs - 56) / 8, mb_node = (fs->bs - 56) / 12;
    uint32_t mi_leaf = (fs->bs - 56) / 16, mi_node = (fs->bs - 56) / 8;
    int rc = 0;
    /* fix point: tree sizes <-> AGFL <-> free space */
    for (int iter = 0; iter < 32; iter++) {
        need[T_BNO] = bt_blocks(ag->nfr, mb_leaf, mb_node, &h[T_BNO]);
        need[T_CNT] = bt_blocks(ag->nfr, mb_leaf, mb_node, &h[T_CNT]);
        need[T_INO] = bt_blocks(ag->nir, mi_leaf, mi_node, &h[T_INO]);
        need[T_FINO] = fs->finobt ? bt_blocks(nfino(ag), mi_leaf, mi_node, &h[T_FINO]) : 0;
        int changed = 0;
        for (int t = 0; t < 4; t++) {
            while (ag->ntb[t] > need[t] && ag->flcount < ag->agfl_size) {
                ag->agfl[ag->flcount++] = ag->tb[t][--ag->ntb[t]];
                changed = 1;
            }
            while (ag->ntb[t] < need[t]) {
                uint32_t blk;
                if (ag->flcount) blk = ag->agfl[--ag->flcount];
                else {
                    uint32_t s, g;
                    if (ag_take(fs, ag, NULLAGBLOCK, 1, 1, 1, 0, &s, &g)) return -ENOSPC;
                    blk = s;
                }
                if ((rc = push32(&ag->tb[t], &ag->ntb[t], &ag->captb[t], blk))) return rc;
                changed = 1;
            }
        }
        uint32_t minfl = min_freelist(fs, h[T_BNO], h[T_CNT]);
        if (ag->flcount < minfl) {
            while (ag->flcount < minfl + 2 && ag->flcount < ag->agfl_size) {
                uint32_t s, g;
                if (ag_take(fs, ag, NULLAGBLOCK, 1, 1, 1, 0, &s, &g)) break;
                ag->agfl[ag->flcount++] = s;
            }
            changed = 1;
        } else if (ag->flcount > minfl + 16) {
            while (ag->flcount > minfl + 2) {
                uint32_t b = ag->agfl[--ag->flcount];
                if (!xc_free(fs, ag->agno, b, 1)) fr_insert(ag, b, 1);      /* busy */
            }
            changed = 1;
        }
        if (!changed) break;
    }
    /* records */
    size_t nb = (size_t)ag->nfr * 8;
    uint8_t *recs = kmalloc((nb > (size_t)ag->nir * 16 ? nb : (size_t)ag->nir * 16) + 16);
    struct xfs_fext *sorted = kmalloc(ag->nfr * sizeof *sorted + 8);
    if (!recs || !sorted) { kmfree(recs); kmfree(sorted); return -ENOMEM; }
    uint32_t root, lev, longest = 0;
    for (uint32_t i = 0; i < ag->nfr; i++) {
        put_be32(recs + i * 8, ag->fr[i].start);
        put_be32(recs + i * 8 + 4, ag->fr[i].len);
        if (ag->fr[i].len > longest) longest = ag->fr[i].len;
    }
    rc = bt_write(fs, ag->agno, XFS_ABTB_MAGIC, recs, ag->nfr, 8, 8, ag->tb[T_BNO], &root, &lev);
    ag->bno_root = root; ag->bno_level = lev;
    memcpy(sorted, ag->fr, ag->nfr * sizeof *sorted);
    ext_sort_cnt(sorted, ag->nfr);
    for (uint32_t i = 0; i < ag->nfr; i++) {
        put_be32(recs + i * 8, sorted[i].start);
        put_be32(recs + i * 8 + 4, sorted[i].len);
    }
    if (!rc) rc = bt_write(fs, ag->agno, XFS_ABTC_MAGIC, recs, ag->nfr, 8, 8, ag->tb[T_CNT], &root, &lev);
    ag->cnt_root = root; ag->cnt_level = lev;
    kmfree(sorted);
    /* inode btrees */
    for (int t = T_INO; t <= T_FINO && !rc; t++) {
        if (t == T_FINO && !fs->finobt) break;
        uint32_t n = 0;
        for (uint32_t i = 0; i < ag->nir; i++) {
            const struct xfs_irec *r = &ag->ir[i];
            if (t == T_FINO && !r->freecount) continue;
            uint8_t *p = recs + n * 16;
            put_be32(p, r->startino);
            if (fs->spinodes) { put_be16(p + 4, r->holemask); p[6] = r->count; p[7] = r->freecount; }
            else put_be32(p + 4, r->freecount);
            put_be64(p + 8, r->free);
            n++;
        }
        rc = bt_write(fs, ag->agno, t == T_INO ? XFS_IBT_MAGIC : XFS_FIBT_MAGIC, recs, n, 16, 4, ag->tb[t], &root, &lev);
        if (t == T_INO) { ag->ino_root = root; ag->ino_level = lev; }
        else { ag->fino_root = root; ag->fino_level = lev; }
    }
    kmfree(recs);
    if (rc) return rc;
    ag->longest = longest;
    ag->btreeblks = ag->ntb[T_BNO] - 1 + ag->ntb[T_CNT] - 1;
    ag->iblocks = ag->ntb[T_INO];
    ag->fblocks = ag->ntb[T_FINO];
    /* AGFL, AGF, AGI */
    uint64_t base = xfs_agb_to_daddr(fs, ag->agno, 0);
    uint8_t *s = kzalloc(fs->sectsize);
    if (!s) return -ENOMEM;
    put_be32(s, XFS_AGFL_MAGIC);
    put_be32(s + 4, ag->agno);
    memcpy(s + 8, fs->uuid, 16);
    for (uint32_t i = 0; i < ag->agfl_size; i++) put_be32(s + 36 + i * 4, i < ag->flcount ? ag->agfl[i] : NULLAGBLOCK);
    xfs_set_crc(s, fs->sectsize, 32);
    rc = xfs_wr(fs, base + secoff(fs, 3), fs->sectsize / 512, s);
    kmfree(s);
    uint8_t *f = ag->agf_raw;
    put_be32(f + 16, ag->bno_root); put_be32(f + 20, ag->cnt_root);
    put_be32(f + 28, ag->bno_level); put_be32(f + 32, ag->cnt_level);
    put_be32(f + 40, 0);
    put_be32(f + 44, ag->flcount ? ag->flcount - 1 : ag->agfl_size - 1);
    put_be32(f + 48, ag->flcount);
    put_be32(f + 52, ag->freeblks); put_be32(f + 56, ag->longest); put_be32(f + 60, ag->btreeblks);
    xfs_set_crc(f, fs->sectsize, 216);
    if (!rc) rc = xfs_wr(fs, base + secoff(fs, 1), fs->sectsize / 512, f);
    uint8_t *i = ag->agi_raw;
    put_be32(i + 16, ag->icount); put_be32(i + 20, ag->ino_root); put_be32(i + 24, ag->ino_level);
    put_be32(i + 28, ag->ifree); put_be32(i + 32, ag->newino);
    if (fs->finobt) { put_be32(i + 328, ag->fino_root); put_be32(i + 332, ag->fino_level); }
    if (fs->inobtcnt) { put_be32(i + 336, ag->iblocks); put_be32(i + 340, ag->fblocks); }
    xfs_set_crc(i, fs->sectsize, 312);
    if (!rc) rc = xfs_wr(fs, base + secoff(fs, 2), fs->sectsize / 512, i);
    fs->dirty = 1;
    return rc;
}

int xfs_commit_all(struct xfs_fs *fs, uint32_t unused1, uint32_t unused2)
{
    (void)unused1; (void)unused2;
    int rc = 0;
    uint64_t m = xfs_touched_free | xfs_touched_ino;
    xfs_touched_free = xfs_touched_ino = 0;
    for (uint32_t a = 0; a < fs->agcount; a++)
        if (m & (1ull << a)) {
            int r = xfs_ag_commit(fs, &fs->ag[a], 3);
            if (r) rc = r;
        }
    return rc;
}

/* ---------------------------------------------------------- inode chunks */
static int ir_insert(struct xfs_ag *ag, const struct xfs_irec *r)
{
    int rc = ir_push(ag, r);
    if (rc) return rc;
    uint32_t i = ag->nir - 1;
    while (i > 0 && ag->ir[i - 1].startino > r->startino) { ag->ir[i] = ag->ir[i - 1]; i--; }
    ag->ir[i] = *r;
    return 0;
}

static int new_chunk(struct xfs_fs *fs, uint32_t agno, uint32_t *agno_out)
{
    uint32_t nblk = 64 / fs->inopblock ? 64 / fs->inopblock : 1;
    uint64_t fsb;
    uint32_t got;
    int rc = xfs_alloc(fs, agno, NULLFSBLOCK, nblk, fs->inoalignmt ? fs->inoalignmt : 1, 1, &fsb, &got);
    if (rc) return rc;
    uint32_t a = xfs_fsb_agno(fs, fsb), agbno = xfs_fsb_agbno(fs, fsb);
    uint32_t agino = agbno << fs->inopblog;
    /* the chunk's inodes, all free, written before anything points at them */
    uint8_t *b = kzalloc(fs->bs);
    if (!b) return -ENOMEM;
    for (uint32_t k = 0; k < nblk && !rc; k++) {
        memset(b, 0, fs->bs);
        for (uint32_t j = 0; j < fs->inopblock; j++) {
            uint8_t *d = b + j * fs->inodesize;
            uint64_t ino = ((uint64_t)a << (fs->agblklog + fs->inopblog)) | (agino + k * fs->inopblock + j);
            put_be16(d, XFS_DINODE_MAGIC);
            d[4] = 3;
            put_be32(d + 92, rng_u32());
            put_be32(d + 96, NULLAGINO);
            put_be64(d + 152, ino);
            memcpy(d + 160, fs->uuid, 16);
            xfs_set_crc(d, fs->inodesize, 100);
        }
        rc = xfs_wr(fs, xfs_agb_to_daddr(fs, a, agbno + k), fs->spb, b);
    }
    kmfree(b);
    if (rc) { xfs_free_mem(fs, fsb, got); return rc; }
    struct xfs_ag *ag = &fs->ag[a];
    struct xfs_irec r = { agino, 0, 64, 64, ~0ull };
    if ((rc = ir_insert(ag, &r))) return rc;
    ag->icount += 64;
    ag->ifree += 64;
    ag->newino = agino;
    xfs_touched_ino |= 1ull << a;
    *agno_out = a;
    return 0;
}

int xfs_ialloc(struct xfs_fs *fs, uint32_t hint, uint64_t *ino)
{
    if (fs->rdonly) return -EROFS;
    int rc;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t k = 0; k < fs->agcount; k++) {
            struct xfs_ag *ag = &fs->ag[(hint + k) % fs->agcount];
            for (uint32_t i = 0; i < ag->nir; i++) {
                struct xfs_irec *r = &ag->ir[i];
                if (!r->freecount) continue;
                for (int bit = 0; bit < 64; bit++) {
                    if (!(r->free & (1ull << bit)) || (r->holemask & (1u << (bit / 4)))) continue;
                    r->free &= ~(1ull << bit);
                    r->freecount--;
                    ag->ifree--;
                    xfs_touched_ino |= 1ull << ag->agno;
                    *ino = ((uint64_t)ag->agno << (fs->agblklog + fs->inopblog)) | (r->startino + bit);
                    return xfs_commit_all(fs, 0, 0);
                }
            }
        }
        if (pass) break;
        uint32_t a;
        if ((rc = new_chunk(fs, hint % fs->agcount, &a))) { xfs_commit_all(fs, 0, 0); return rc; }
        hint = a;
    }
    return -ENOSPC;
}

int xfs_ifree(struct xfs_fs *fs, uint64_t ino)
{
    uint32_t a = (uint32_t)(ino >> (fs->agblklog + fs->inopblog));
    uint32_t agino = (uint32_t)(ino & ((1ull << (fs->agblklog + fs->inopblog)) - 1));
    if (a >= fs->agcount) return -EIO;
    struct xfs_ag *ag = &fs->ag[a];
    for (uint32_t i = 0; i < ag->nir; i++) {
        struct xfs_irec *r = &ag->ir[i];
        if (agino < r->startino || agino >= r->startino + 64) continue;
        int bit = (int)(agino - r->startino);
        if (r->free & (1ull << bit)) return -EIO;
        r->free |= 1ull << bit;
        r->freecount++;
        ag->ifree++;
        xfs_touched_ino |= 1ull << a;
        return xfs_commit_all(fs, 0, 0);
    }
    return -EIO;
}

/* ----------------------------------------------------- superblock counters */
void xfs_sb_counters(struct xfs_fs *fs)
{
    uint64_t ic = 0, ifr = 0, fd = 0;
    for (uint32_t a = 0; a < fs->agcount; a++) {
        struct xfs_ag *ag = &fs->ag[a];
        if (!ag->loaded) return;                 /* read-only: the superblock's own values */
        ic += ag->icount;
        ifr += ag->ifree;
        fd += (uint64_t)ag->freeblks + ag->flcount + ag->btreeblks;
    }
    fs->icount = ic;
    fs->ifree = ifr;
    fs->fdblocks = fd;
}

int xfs_sb_write(struct xfs_fs *fs)
{
    if (fs->rdonly || !fs->dirty) return 0;
    xfs_sb_counters(fs);
    fs->dirty = 0;
    if (get_be64(fs->sb + 128) == fs->icount && get_be64(fs->sb + 136) == fs->ifree &&
        get_be64(fs->sb + 144) == fs->fdblocks) return 0;
    put_be64(fs->sb + 128, fs->icount);
    put_be64(fs->sb + 136, fs->ifree);
    put_be64(fs->sb + 144, fs->fdblocks);
    xfs_set_crc(fs->sb, 512, 224);
    int rc = xfs_wr(fs, 0, 1, fs->sb);
    if (rc) fs->dirty = 1;
    return rc;
}
