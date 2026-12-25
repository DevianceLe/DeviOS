/* ext4_alloc.c -- free blocks and inodes.
 *
 * The bitmaps are blocks in the cache; a group's counters are in memory (e4_grp) and go into its description with the
 * bitmaps' checksums when a commit begins (e4_groups_out).  A group's `busy` bitmap marks free blocks that nobody may
 * take now: freed by an operation whose transaction is not on the disk yet (written now, a power cut would show the new
 * bytes in the old file), or kept for a file that is growing (its window), so that files written side by side do not
 * mix.  Windows are only in memory. */
#include "ext4_int.h"
#include "clock.h"

static uint32_t gblocks(struct e4_fs *fs, uint32_t g)
{
    return g + 1 < fs->ngroups ? fs->bpg : (uint32_t)(fs->blocks - e4_gfirst(fs, g));
}
static void setbits(uint8_t *b, uint32_t s, uint32_t n)
{
    for (; n && (s & 7); s++, n--) b[s >> 3] |= (uint8_t)(1u << (s & 7));
    if (n >> 3) memset(b + (s >> 3), 0xff, n >> 3);
    for (s += n & ~7u, n &= 7; n; s++, n--) b[s >> 3] |= (uint8_t)(1u << (s & 7));
}
static void clrbits(uint8_t *b, uint32_t s, uint32_t n)
{
    for (; n && (s & 7); s++, n--) b[s >> 3] &= (uint8_t)~(1u << (s & 7));
    if (n >> 3) memset(b + (s >> 3), 0, n >> 3);
    for (s += n & ~7u, n &= 7; n; s++, n--) b[s >> 3] &= (uint8_t)~(1u << (s & 7));
}
static int allset(const uint8_t *b, uint32_t s, uint32_t n)
{
    for (; n; s++, n--) {
        if (!(s & 7) && n >= 8) { if (b[s >> 3] != 0xff) return 0; s += 7; n -= 7; continue; }
        if (!(b[s >> 3] >> (s & 7) & 1)) return 0;
    }
    return 1;
}
void e4_gdirty(struct e4_fs *fs, uint32_t g, int what)
{
    if (!fs->g[g].dirty) fs->dg[fs->ndg++] = g;
    fs->g[g].dirty |= (uint8_t)(what | 1);
    fs->sbdirty = 1;
}

/* a group's block (ib 0) or inode (1) bitmap; one that was never written is made up from the rules */
static int bitmap(struct e4_fs *fs, uint32_t g, int ib, struct e4_page **pg)
{
    struct e4_grp *q = &fs->g[g];
    struct e4_page *p;
    int rc;
    if (q->flags & (ib ? EG_INODE_UNINIT : EG_BLOCK_UNINIT)) {
        if ((rc = bc_new(fs, ib ? q->ib : q->bb, &p))) return rc;
        if (ib) setbits(p->d, fs->ipg, fs->bs * 8 - fs->ipg);
        else {
            uint64_t f = e4_gfirst(fs, g), n = gblocks(fs, g);
            uint32_t used = 0, itb = fs->ipg / fs->ipb;
            if (e4_hassuper(fs, g)) used = 1;
            if (g / fs->dpb < fs->firstmeta) { if (used) used += (fs->incompat & EI_META_BG ? fs->firstmeta : fs->gdtblocks) + fs->resgdt; }
            else { uint32_t i = g % fs->dpb; if (i == 0 || i == 1 || i == fs->dpb - 1) used++; }
            setbits(p->d, 0, used);
            if (q->bb >= f && q->bb < f + n) setbits(p->d, (uint32_t)(q->bb - f), 1);
            if (q->ib >= f && q->ib < f + n) setbits(p->d, (uint32_t)(q->ib - f), 1);
            for (uint64_t b = q->it; b < q->it + itb; b++) if (b >= f && b < f + n) setbits(p->d, (uint32_t)(b - f), 1);
            if (n < fs->bs * 8) setbits(p->d, (uint32_t)n, (uint32_t)(fs->bs * 8 - n));
        }
        *pg = p;
        return 0;
    }
    if ((rc = bc_get(fs, ib ? q->ib : q->bb, &p))) return rc;
    if (fs->csum && !(p->flags & EP_OK)) {
        struct e4_page *dp;
        const uint8_t *d = e4_gd(fs, g, &dp, &rc);
        if (rc) return rc;
        uint32_t c = e4_crc(fs->seed, p->d, (ib ? fs->ipg : fs->bpg) / 8), w = get_le16(d + (ib ? 0x1A : 0x18));
        if (fs->descsize >= 64) w |= (uint32_t)get_le16(d + (ib ? 0x3A : 0x38)) << 16; else c &= 0xffff;
        if (c != w) {
            klog(KLOG_ERR, "ext4: %s: the %s bitmap of group %u is damaged", fs->dev->name, ib ? "inode" : "block", g);
            return -EUCLEAN;
        }
    }
    p->flags |= EP_OK;
    *pg = p;
    return 0;
}

/* the first run of at least want free blocks from bit `from` on, else the longest: its length, *s its start */
static uint32_t find_run(const uint64_t *b, const uint64_t *busy, uint32_t n, uint32_t from, uint32_t want, uint32_t *s)
{
    uint32_t best = 0, i = from;
    while (i < n) {
        uint64_t w = b[i >> 6] | (busy ? busy[i >> 6] : 0);
        w = ~w >> (i & 63);
        if (!w) { i = (i | 63) + 1; continue; }
        i += (uint32_t)__builtin_ctzll(w);
        if (i >= n) break;
        uint32_t a = i;
        while (i < n) {
            w = (b[i >> 6] | (busy ? busy[i >> 6] : 0)) >> (i & 63);
            if (!w) { i = (i | 63) + 1; if (i - a >= want) break; continue; }
            i += (uint32_t)__builtin_ctzll(w);
            break;
        }
        if (i > n) i = n;
        if (i - a > best) { best = i - a; *s = a; if (best >= want) return best; }
    }
    return best;
}
static uint32_t run_at(const uint64_t *b, const uint64_t *busy, uint32_t n, uint32_t at, uint32_t max)   /* free blocks from at on */
{
    uint32_t i = at;
    while (i < n && i - at < max) {
        uint64_t w = (b[i >> 6] | (busy ? busy[i >> 6] : 0)) >> (i & 63);
        if (!w) { i = (i | 63) + 1; continue; }
        i += (uint32_t)__builtin_ctzll(w);
        break;
    }
    if (i > n) i = n;
    return i - at < max ? i - at : max;
}

void e4_mkbusy(struct e4_fs *fs, uint64_t blk, uint32_t n)
{
    while (n) {
        uint32_t g = (uint32_t)((blk - fs->first) / fs->bpg), s = (uint32_t)((blk - fs->first) % fs->bpg), k = fs->bpg - s < n ? fs->bpg - s : n;
        struct e4_grp *q = &fs->g[g];
        if (q->busy) setbits((uint8_t *)q->busy, s, k);
        blk += k; n -= k;
    }
}
void e4_unbusy(struct e4_fs *fs, uint64_t blk, uint32_t n)
{
    while (n) {
        uint32_t g = (uint32_t)((blk - fs->first) / fs->bpg), s = (uint32_t)((blk - fs->first) % fs->bpg), k = fs->bpg - s < n ? fs->bpg - s : n;
        struct e4_grp *q = &fs->g[g];
        if (q->busy) clrbits((uint8_t *)q->busy, s, k);
        q->big = q->free;
        if (s < q->hint) q->hint = s;
        blk += k; n -= k;
    }
}

static void take(struct e4_fs *fs, uint32_t g, struct e4_page *p, uint32_t s, uint32_t n)
{
    struct e4_grp *q = &fs->g[g];
    setbits(p->d, s, n);
    bc_dirty(fs, p);
    q->flags &= (uint16_t)~EG_BLOCK_UNINIT;
    q->free -= n < q->free ? n : q->free;
    fs->free -= n;
    e4_gdirty(fs, g, 2);
}

/* up to want blocks in one run, near goal (0: none): their number (0: none; *rc says why) */
uint32_t e4_balloc(struct e4_fs *fs, uint64_t goal, uint32_t want, int how, uint64_t *blk, int *rc)
{
    *rc = -ENOSPC;
    if (!want) return 0;
    uint64_t left = fs->free > fs->npend ? fs->free - fs->npend : 0, keep = how & EA_META ? 0 : fs->rsv;
    if (left <= keep) return 0;
    if (want > left - keep) want = (uint32_t)(left - keep);
    if (want > fs->bpg) want = fs->bpg;
    if (want > E4_MAXLEN - 1) want = E4_MAXLEN - 1;
    if (goal < fs->first || goal >= fs->blocks) goal = fs->first;
    uint32_t g0 = (uint32_t)((goal - fs->first) / fs->bpg), s0 = (uint32_t)((goal - fs->first) % fs->bpg);
    for (int round = 0; round < 2; round++) {
        uint32_t bg = 0, bs = 0, bl = 0, looked = 0;
        for (uint32_t i = 0; i < fs->ngroups; i++) {
            uint32_t g = (g0 + i) % fs->ngroups, n = gblocks(fs, g), s = 0, l;
            struct e4_grp *q = &fs->g[g];
            if (!q->free || q->big <= bl) continue;
            if (q->big < want && bl >= 64) continue;
            struct e4_page *p;
            int r = bitmap(fs, g, 0, &p);
            if (r == -EUCLEAN) { q->free = 0; continue; }              /* never allocate from a damaged group */
            if (r) { *rc = r; return 0; }
            looked++;
            const uint64_t *b = (const uint64_t *)p->d;
            if (!i && s0) {
                l = run_at(b, q->busy, n, s0, want);                    /* right at the goal */
                if (l == want || l >= 64) { *blk = goal; take(fs, g, p, s0, l); *rc = 0; return l; }
            }
            uint32_t from = !i && s0 > q->hint ? s0 : q->hint;
            l = find_run(b, q->busy, n, from, want, &s);
            if (l < want && from) { uint32_t s2 = 0, l2 = find_run(b, q->busy, n, 0, want, &s2); if (l2 > l) { l = l2; s = s2; } }
            if (l < want) q->big = l;
            if (l > bl) { bl = l; bg = g; bs = s; }
            if (bl >= want || (looked >= 128 && bl >= 16)) break;
        }
        if (bl) {
            struct e4_page *p;
            int r = bitmap(fs, bg, 0, &p);
            if (r) { *rc = r; return 0; }
            if (bl > want) bl = want;
            *blk = e4_gfirst(fs, bg) + bs;
            take(fs, bg, p, bs, bl);
            if (bl <= 16 || bs == fs->g[bg].hint) fs->g[bg].hint = bs + bl;
            *rc = 0;
            return bl;
        }
        /* only what is kept for growing files is left: give that up */
        int any = 0;
        for (uint32_t k = 0; k < E4_NWIN; k++) if (fs->win[k]) { e4_windrop(fs, fs->win[k]); any = 1; }
        if (!any) break;
    }
    return 0;
}

int e4_bfree(struct e4_fs *fs, uint64_t blk, uint64_t n)
{
    int rc = 0;
    if (!n) return 0;
    if (blk <= fs->first || blk + n > fs->blocks) return -EUCLEAN;
    bc_forget(fs, blk, n);
    while (n) {
        uint32_t g = (uint32_t)((blk - fs->first) / fs->bpg), s = (uint32_t)((blk - fs->first) % fs->bpg), k = fs->bpg - s < n ? fs->bpg - s : (uint32_t)n;
        struct e4_grp *q = &fs->g[g];
        struct e4_page *p;
        int r = bitmap(fs, g, 0, &p);
        if (!r && !allset(p->d, s, k)) {
            klog(KLOG_ERR, "ext4: %s: freed blocks %llu-%llu were free already", fs->dev->name, (unsigned long long)blk, (unsigned long long)(blk + k - 1));
            r = -EUCLEAN;
        }
        if (!r && !q->busy && !(q->busy = kzalloc(fs->bs))) r = -ENOMEM;
        if (!r) {
            setbits((uint8_t *)q->busy, s, k);
            clrbits(p->d, s, k);
            bc_dirty(fs, p);
            q->free += k;
            fs->free += k;
            e4_gdirty(fs, g, 2);
            ec_busy(fs, blk, k);
        } else rc = r;                                                 /* they stay taken: lost, not wrong */
        blk += k; n -= k;
    }
    return rc;
}

/* ------------------------------------------------- blocks for a growing file */
void e4_windrop(struct e4_fs *fs, struct e4_ino *ip)
{
    if (ip->we > ip->wb) e4_unbusy(fs, ip->wb, (uint32_t)(ip->we - ip->wb));
    ip->wb = ip->we = 0;
    for (uint32_t k = 0; k < E4_NWIN; k++) if (fs->win[k] == ip) fs->win[k] = 0;
}
/* up to want blocks at goal out of the file's window */
uint32_t e4_wintake(struct e4_fs *fs, struct e4_ino *ip, uint64_t goal, uint32_t want, uint64_t *blk)
{
    if (ip->we <= ip->wb) return 0;
    if (goal != ip->wb || fs->free <= fs->npend + fs->rsv) { e4_windrop(fs, ip); return 0; }
    uint32_t n = ip->we - ip->wb < want ? (uint32_t)(ip->we - ip->wb) : want, g = (uint32_t)((ip->wb - fs->first) / fs->bpg);
    struct e4_page *p;
    if (bitmap(fs, g, 0, &p)) return 0;
    uint32_t s = (uint32_t)((ip->wb - fs->first) % fs->bpg);
    if (fs->g[g].busy) clrbits((uint8_t *)fs->g[g].busy, s, n);
    take(fs, g, p, s, n);
    *blk = ip->wb;
    ip->wb += n;
    if (ip->wb == ip->we) e4_windrop(fs, ip);
    return n;
}
/* keep up to n free blocks from blk on for the file's next writes */
void e4_winset(struct e4_fs *fs, struct e4_ino *ip, uint64_t blk, uint32_t n)
{
    if (ip->we > ip->wb) e4_windrop(fs, ip);
    if (blk >= fs->blocks || fs->free < fs->npend + fs->rsv + 4ull * n) return;
    uint32_t g = (uint32_t)((blk - fs->first) / fs->bpg), s = (uint32_t)((blk - fs->first) % fs->bpg);
    struct e4_grp *q = &fs->g[g];
    struct e4_page *p;
    if ((!q->busy && !(q->busy = kzalloc(fs->bs))) || bitmap(fs, g, 0, &p)) return;
    n = run_at((const uint64_t *)p->d, q->busy, gblocks(fs, g), s, n);
    if (!n) return;
    setbits((uint8_t *)q->busy, s, n);
    ip->wb = blk; ip->we = blk + n;
    uint32_t k = fs->winat++ % E4_NWIN;
    if (fs->win[k]) e4_windrop(fs, fs->win[k]);
    fs->win[k] = ip;
}

/* ------------------------------------------------------------- inodes */
int e4_ialloc(struct e4_fs *fs, uint32_t parent, int isdir, uint32_t *ino)
{
    if (!fs->ifree) return -ENOSPC;
    uint32_t pg = (parent - 1) / fs->ipg, g0 = pg;
    if (isdir && parent == 2) {
        /* the directories under the root spread over the drive: the emptiest of 16 groups, further each time */
        uint32_t best = 0;
        for (uint32_t i = 0; i < 16 && i < fs->ngroups; i++) {
            uint32_t g = (fs->rotor + i) % fs->ngroups;
            if (fs->g[g].ifree && fs->g[g].free > best) { best = fs->g[g].free; g0 = g; }
        }
        fs->rotor = (g0 + 1) % fs->ngroups;
    }
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < fs->ngroups; i++) {
            uint32_t g = (g0 + i) % fs->ngroups;
            struct e4_grp *q = &fs->g[g];
            if (!q->ifree || (!pass && q->free < fs->bpg / 32)) continue;      /* first one with room for the data too */
            struct e4_page *p;
            int rc = bitmap(fs, g, 1, &p);
            if (rc == -EUCLEAN) continue;
            if (rc) return rc;
            uint32_t lo = g ? 0 : fs->firstino - 1, n = q->ihint > lo ? q->ihint : lo;
            for (int t = 0; t < 2; t++, n = lo) {
                while (n < fs->ipg && (p->d[n >> 3] >> (n & 7) & 1)) n = !(n & 7) && p->d[n >> 3] == 0xff ? n + 8 : n + 1;
                if (n < fs->ipg) break;
            }
            if (n >= fs->ipg) { klog(KLOG_WARN, "ext4: %s: group %u says it has free inodes, but has none", fs->dev->name, g); continue; }
            /* the part of the inode table that was never used becomes zeros before it counts */
            if (fs->gdcsum) {
                uint32_t used = fs->ipg - q->unused, b0 = (used + fs->ipb - 1) / fs->ipb, b1 = n / fs->ipb;
                for (uint32_t b = b0; b <= b1; b++) {
                    struct e4_page *t;
                    if ((rc = bc_new(fs, q->it + b, &t))) return rc;
                    bc_dirty(fs, t);
                }
                if ((rc = bitmap(fs, g, 1, &p))) return rc;
                if (n + 1 > used) q->unused = fs->ipg - n - 1;
            }
            setbits(p->d, n, 1);
            bc_dirty(fs, p);
            q->flags &= (uint16_t)~EG_INODE_UNINIT;
            q->ihint = n + 1;
            q->ifree--; fs->ifree--;
            if (isdir) q->dirs++;
            e4_gdirty(fs, g, 4);
            *ino = g * fs->ipg + n + 1;
            return 0;
        }
    return -ENOSPC;
}
int e4_ifree(struct e4_fs *fs, uint32_t ino, int isdir)
{
    uint32_t g = (ino - 1) / fs->ipg, n = (ino - 1) % fs->ipg;
    struct e4_page *p;
    int rc = bitmap(fs, g, 1, &p);
    if (rc) return rc;
    if (!(p->d[n >> 3] >> (n & 7) & 1)) return -EUCLEAN;
    clrbits(p->d, n, 1);
    bc_dirty(fs, p);
    struct e4_grp *q = &fs->g[g];
    q->ifree++; fs->ifree++;
    if (isdir && q->dirs) q->dirs--;
    if (n < q->ihint) q->ihint = n;
    e4_gdirty(fs, g, 4);
    return 0;
}

/* --------------------------------------------------- before a commit */
int e4_groups_out(struct e4_fs *fs)
{
    while (fs->ndg) {
        uint32_t g = fs->dg[fs->ndg - 1];
        struct e4_grp *q = &fs->g[g];
        struct e4_page *p, *dp;
        uint32_t bc = 0, ic = 0;
        int rc = 0;
        if (fs->csum && (q->dirty & 2) && !(rc = bitmap(fs, g, 0, &p))) bc = e4_crc(fs->seed, p->d, fs->bpg / 8);
        if (!rc && fs->csum && (q->dirty & 4) && !(rc = bitmap(fs, g, 1, &p))) ic = e4_crc(fs->seed, p->d, fs->ipg / 8);
        uint8_t *d = rc ? 0 : e4_gd(fs, g, &dp, &rc);
        if (rc) return rc;
        int hi = fs->descsize >= 64;
        put_le16(d + 0x0C, (uint16_t)q->free);
        put_le16(d + 0x0E, (uint16_t)q->ifree);
        put_le16(d + 0x10, (uint16_t)q->dirs);
        if (hi) { put_le16(d + 0x2C, (uint16_t)(q->free >> 16)); put_le16(d + 0x2E, (uint16_t)(q->ifree >> 16)); put_le16(d + 0x30, (uint16_t)(q->dirs >> 16)); }
        if (fs->gdcsum) {
            put_le16(d + 0x12, q->flags);
            put_le16(d + 0x1C, (uint16_t)q->unused);
            if (hi) put_le16(d + 0x32, (uint16_t)(q->unused >> 16));
            if (fs->csum && (q->dirty & 2)) { put_le16(d + 0x18, (uint16_t)bc); if (hi) put_le16(d + 0x38, (uint16_t)(bc >> 16)); }
            if (fs->csum && (q->dirty & 4)) { put_le16(d + 0x1A, (uint16_t)ic); if (hi) put_le16(d + 0x3A, (uint16_t)(ic >> 16)); }
            put_le16(d + 0x1E, e4_gdcsum(fs, g, d));
        }
        bc_dirty(fs, dp);
        q->dirty = 0;
        fs->ndg--;
    }
    return 0;
}
