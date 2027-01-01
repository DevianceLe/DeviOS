/* ext4_write.c -- everything that changes an ext4 file system, and the operations the VFS calls.  See
 * ext4_int.h for the model.  An operation checks and reads first and changes then; what it changed is one piece in the
 * next commit, so a power cut shows all of it or nothing.
 *
 * Extents.  A file's extents are one sorted list in memory.  e4_prepare writes the changed end of it into the tree's
 * blocks, always as full leaves; the blocks the tree will need are taken by the operation (tree_reserve), so a commit
 * never runs out of space. */
#include "ext4_int.h"
#include "clock.h"

int     er_lookup(struct e4_fs *fs, uint64_t dir, const char *name, size_t l, uint64_t *ino);
int     er_getattr(struct e4_fs *fs, uint64_t ino, struct vfs_stat *st);
ssize_t er_read(struct e4_fs *fs, uint64_t ino, void *buf, size_t n, uint64_t off);
int     er_readdir(struct e4_fs *fs, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out);
ssize_t er_readlink(struct e4_fs *fs, uint64_t ino, char *buf, size_t cap);
int     er_statfs(struct e4_fs *fs, struct vfs_statfs *o);
int     er_bmap(struct e4_fs *fs, uint64_t ino, uint64_t off, uint64_t *lba, uint64_t *bytes);
int     e4_unmount(struct vfs_mnt *m);

/* ------------------------------------------------------------- inodes */
void e4_idirty(struct e4_fs *fs, struct e4_ino *ip, int what)
{
    if (!ip->dirty) { ip->dnext = fs->dil; fs->dil = ip; fs->ndi++; }
    if ((what & 2) && !(ip->dirty & 2)) fs->ntree += ip->ntb + ip->ntn;
    ip->dirty |= (uint8_t)(what | 1);
}
static void put_time(struct e4_fs *fs, uint8_t *r, int off, int xoff, int64_t t)
{
    put_le32(r + off, (uint32_t)t);
    if (fs->isize > 128 && get_le16(r + I_EXTRA) + 128 >= xoff + 4) put_le32(r + xoff, (uint32_t)((t - (int32_t)t) >> 32) & 3);
}
static void touch(struct e4_fs *fs, struct e4_ino *ip, int mtime)
{
    int64_t now = clock_time();
    if (mtime) put_time(fs, ip->raw, I_MTIME, I_MTIMEX, now);
    put_time(fs, ip->raw, I_CTIME, I_CTIMEX, now);
    e4_idirty(fs, ip, 1);
}
static void set_size(struct e4_ino *ip, uint64_t n) { put_le32(ip->raw + I_SIZE, (uint32_t)n); put_le32(ip->raw + I_SIZEHI, (uint32_t)(n >> 32)); }
static void blocks_add(struct e4_fs *fs, struct e4_ino *ip, int64_t n)          /* n blocks of the file system more */
{
    int64_t b = (int64_t)(get_le32(ip->raw + I_BLOCKS) | (uint64_t)get_le16(ip->raw + I_BLKHI) << 32);
    b += e4_iflags(ip) & EF_HUGE ? n : n * (int64_t)fs->spb;
    if (b < 0) b = 0;
    put_le32(ip->raw + I_BLOCKS, (uint32_t)b);
    put_le16(ip->raw + I_BLKHI, (uint16_t)((uint64_t)b >> 32));
}
static uint32_t links(const struct e4_ino *ip) { return get_le16(ip->raw + I_LINKS); }
static void dlinks(struct e4_fs *fs, struct e4_ino *dp, int d)                  /* a subdirectory more or less */
{
    uint32_t l = links(dp);
    if (d > 0 && l != 1) l = l + 1 > 65000 ? 1 : l + 1;       /* 1: too many to count (dir_nlink) */
    if (d < 0 && l > 2) l--;
    put_le16(dp->raw + I_LINKS, (uint16_t)l);
    e4_idirty(fs, dp, 1);
}
static uint8_t mode_ft(uint32_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFDIR: return 2;
    case S_IFCHR: return 3;
    case S_IFBLK: return 4;
    case S_IFIFO: return 5;
    case S_IFSOCK: return 6;
    case S_IFLNK: return 7;
    default: return 1;
    }
}

/* ------------------------------------------------------------ extents */
static uint32_t xcap(struct e4_fs *fs) { return (fs->bs - 12) / 12; }
static void root_init(uint8_t *h, uint32_t n, uint32_t max, uint32_t depth)
{
    put_le16(h, E4_EXT_MAGIC); put_le16(h + 2, (uint16_t)n); put_le16(h + 4, (uint16_t)max); put_le16(h + 6, (uint16_t)depth);
    put_le32(h + 8, 0);
}
static void tree_need(struct e4_fs *fs, uint32_t nex, uint32_t *leaves, uint32_t *nodes)
{
    uint32_t c = xcap(fs), l = nex <= 4 ? 0 : (nex + c - 1) / c, n = 0;
    *leaves = l;
    while (l > 4) { l = (l + c - 1) / c; n += l; }
    *nodes = n;
}
static int more64(uint64_t **v, uint32_t *cap, uint32_t want)
{
    if (want <= *cap) return 0;
    uint32_t c = want + want / 2 + 4;
    uint64_t *a = krealloc(*v, c * sizeof *a);
    if (!a) return -ENOMEM;
    *v = a; *cap = c;
    return 0;
}
/* the list is about to change: the inode uses extents, and its tree will be written our way */
static void ex_change(struct e4_fs *fs, struct e4_ino *ip)
{
    if (!ip->compact) { ip->compact = 1; ip->exlo = 0; }
    if (!(e4_iflags(ip) & EF_EXTENTS)) {
        put_le32(ip->raw + I_FLAGS, e4_iflags(ip) | EF_EXTENTS);
        memset(ip->raw + I_BLOCK, 0, 60);
        root_init(ip->raw + I_BLOCK, 0, 4, 0);
    }
    e4_idirty(fs, ip, 2);
}
static uint64_t home(struct e4_fs *fs, struct e4_ino *ip) { return e4_gfirst(fs, (ip->ino - 1) / fs->ipg); }
/* tree blocks for up to nex extents, before the list grows */
static int tree_reserve(struct e4_fs *fs, struct e4_ino *ip, uint32_t nex)
{
    uint32_t l, n;
    int rc;
    tree_need(fs, nex, &l, &n);
    if (ip->ntb >= l && ip->ntn >= n) return 0;
    if ((rc = more64(&ip->tb, &ip->captb, l)) || (rc = more64(&ip->tn, &ip->captn, n))) return rc;
    ex_change(fs, ip);                                 /* so that tree_trim looks after what is taken here */
    while (ip->ntb < l || ip->ntn < n) {
        uint64_t b;
        if (!e4_balloc(fs, ip->ntb ? ip->tb[ip->ntb - 1] + 1 : home(fs, ip), 1, EA_META, &b, &rc)) return rc;
        if (ip->ntb < l) ip->tb[ip->ntb++] = b; else ip->tn[ip->ntn++] = b;
        blocks_add(fs, ip, 1);
        e4_idirty(fs, ip, 1);
    }
    return 0;
}
/* and those it does not need any more go */
static int tree_trim(struct e4_fs *fs, struct e4_ino *ip)
{
    uint32_t l, n;
    int rc = 0;
    if (!ip->compact) return 0;
    tree_need(fs, ip->nex, &l, &n);
    while (ip->ntb > l || ip->ntn > n) {
        int r = e4_bfree(fs, ip->ntb > l ? ip->tb[--ip->ntb] : ip->tn[--ip->ntn], 1);
        if (r && !rc) rc = r;
        blocks_add(fs, ip, -1);
        e4_idirty(fs, ip, 1);
    }
    return rc;
}
static int ex_room(struct e4_ino *ip, uint32_t extra)
{
    if (ip->nex + extra <= ip->capex) return 0;
    uint32_t c = (ip->nex + extra) * 2;
    struct e4_ext *a = krealloc(ip->ex, c * sizeof *a);
    if (!a) return -ENOMEM;
    ip->ex = a; ip->capex = c;
    return 0;
}
static void lower(struct e4_ino *ip, uint32_t i) { if (i < ip->exlo) ip->exlo = i; }
/* extents i and i+1 become one, if they can: 1 */
static int ex_join(struct e4_ino *ip, uint32_t i)
{
    if (i + 1 >= ip->nex) return 0;
    struct e4_ext *a = &ip->ex[i], *b = a + 1;
    if (a->unw != b->unw || a->lb + a->len != b->lb || a->pb + a->len != b->pb || a->len + b->len > E4_MAXLEN - a->unw) return 0;
    a->len += b->len;
    memmove(b, b + 1, (ip->nex - i - 2) * sizeof *b);
    ip->nex--;
    lower(ip, i);
    return 1;
}
static void ex_insert(struct e4_fs *fs, struct e4_ino *ip, uint32_t lb, uint64_t pb, uint32_t len, int unw)   /* into a hole; ex_room(1) before */
{
    uint32_t i = e4_exfind(ip, lb);
    ex_change(fs, ip);
    memmove(&ip->ex[i + 1], &ip->ex[i], (ip->nex - i) * sizeof *ip->ex);
    struct e4_ext *e = &ip->ex[i];
    e->lb = lb; e->pb = pb; e->len = len; e->unw = (uint8_t)unw;
    ip->nex++;
    lower(ip, i);
    ex_join(ip, i);
    if (i) ex_join(ip, i - 1);
}
/* [lb, lb+n), inside one unwritten extent, is written now; ex_room(2) before */
static void ex_written(struct e4_fs *fs, struct e4_ino *ip, uint32_t lb, uint32_t n)
{
    uint32_t i = e4_exfind(ip, lb), k = 0;
    struct e4_ext o = ip->ex[i], v[3];
    ex_change(fs, ip);
    if (lb > o.lb) { v[k] = o; v[k++].len = lb - o.lb; }
    uint32_t mid = k;
    v[k].lb = lb; v[k].pb = o.pb + (lb - o.lb); v[k].len = n; v[k++].unw = 0;
    if (lb + n < o.lb + o.len) { v[k].lb = lb + n; v[k].pb = o.pb + (lb + n - o.lb); v[k].len = o.lb + o.len - lb - n; v[k++].unw = 1; }
    memmove(&ip->ex[i + k], &ip->ex[i + 1], (ip->nex - i - 1) * sizeof *ip->ex);
    memcpy(&ip->ex[i], v, k * sizeof *v);
    ip->nex += k - 1;
    lower(ip, i);
    mid += i;
    ex_join(ip, mid);
    if (mid) ex_join(ip, mid - 1);
}
/* blocks [from, to) leave the file */
static int ex_cut(struct e4_fs *fs, struct e4_ino *ip, uint64_t from, uint64_t to)
{
    int rc = ex_room(ip, 1), first = 1;
    if (rc) return rc;
    uint32_t i = e4_exfind(ip, from), j = i;
    for (; j < ip->nex && ip->ex[j].lb < to;) {
        struct e4_ext *e = &ip->ex[j];
        if (first) { ex_change(fs, ip); first = 0; }
        uint64_t a = e->lb > from ? e->lb : from, z = (uint64_t)e->lb + e->len < to ? (uint64_t)e->lb + e->len : to;
        int r = e4_bfree(fs, e->pb + (a - e->lb), z - a);
        if (r && !rc) rc = r;
        blocks_add(fs, ip, -(int64_t)(z - a));
        lower(ip, j);
        if (a == e->lb && z == (uint64_t)e->lb + e->len) { j++; continue; }        /* whole ones are dropped below */
        if (a > e->lb && z < (uint64_t)e->lb + e->len) {                           /* out of the middle */
            memmove(e + 1, e, (ip->nex - j) * sizeof *e);
            ip->nex++;
            e[0].len = (uint32_t)(a - e->lb);
            uint32_t d = (uint32_t)(z - e[1].lb);
            e[1].lb += d; e[1].pb += d; e[1].len -= d;
            return rc;
        }
        if (a > e->lb) { e->len = (uint32_t)(a - e->lb); i = ++j; continue; }
        uint32_t d = (uint32_t)(z - e->lb);
        e->lb += d; e->pb += d; e->len -= d;
        break;
    }
    if (j > i) { memmove(&ip->ex[i], &ip->ex[j], (ip->nex - j) * sizeof *ip->ex); ip->nex -= j - i; }
    return rc;
}

/* the list into the tree's blocks and the root in the inode (e4_prepare) */
static int tree_write(struct e4_fs *fs, struct e4_ino *ip)
{
    uint8_t *r = ip->raw + I_BLOCK;
    uint32_t c = xcap(fs), l, n;
    if (ip->nex <= 4) {
        memset(r, 0, 60);
        root_init(r, ip->nex, 4, 0);
        for (uint32_t i = 0; i < ip->nex; i++) {
            struct e4_ext *e = &ip->ex[i];
            uint8_t *x = r + 12 + i * 12;
            put_le32(x, e->lb); put_le16(x + 4, (uint16_t)(e->unw ? e->len + E4_MAXLEN : e->len));
            put_le16(x + 6, (uint16_t)(e->pb >> 32)); put_le32(x + 8, (uint32_t)e->pb);
        }
        ip->exlo = ~0u;
        return 0;
    }
    tree_need(fs, ip->nex, &l, &n);
    if (l > ip->ntb || n > ip->ntn) { klog(KLOG_ERR, "ext4: %s: inode %u: %u extents, %u and %u tree blocks", fs->dev->name, ip->ino, ip->nex, ip->ntb, ip->ntn); return -EIO; }
    for (uint32_t i = ip->exlo / c; i < l; i++) {
        struct e4_page *p;
        uint32_t k = ip->nex - i * c < c ? ip->nex - i * c : c;
        int rc = bc_new(fs, ip->tb[i], &p);
        if (rc) return rc;
        root_init(p->d, k, c, 0);
        for (uint32_t j = 0; j < k; j++) {
            struct e4_ext *e = &ip->ex[i * c + j];
            uint8_t *x = p->d + 12 + j * 12;
            put_le32(x, e->lb); put_le16(x + 4, (uint16_t)(e->unw ? e->len + E4_MAXLEN : e->len));
            put_le16(x + 6, (uint16_t)(e->pb >> 32)); put_le32(x + 8, (uint32_t)e->pb);
        }
        if (fs->csum) put_le32(p->d + 12 + c * 12, e4_crc(ip->iseed, p->d, 12 + c * 12));
        bc_dirty(fs, p);
    }
    /* the index levels: child i of the level below begins at extent i * span */
    const uint64_t *below = ip->tb;
    uint32_t nb = l, at = 0, depth = 1;
    uint64_t span = c;
    while (nb > 4) {
        uint32_t m = (nb + c - 1) / c;
        for (uint32_t i = 0; i < m; i++) {
            struct e4_page *p;
            uint32_t k = nb - i * c < c ? nb - i * c : c;
            int rc = bc_new(fs, ip->tn[at + i], &p);
            if (rc) return rc;
            root_init(p->d, k, c, depth);
            for (uint32_t j = 0; j < k; j++) {
                uint8_t *x = p->d + 12 + j * 12;
                uint64_t b = below[i * c + j];
                put_le32(x, ip->ex[(i * (uint64_t)c + j) * span].lb); put_le32(x + 4, (uint32_t)b); put_le16(x + 8, (uint16_t)(b >> 32));
            }
            if (fs->csum) put_le32(p->d + 12 + c * 12, e4_crc(ip->iseed, p->d, 12 + c * 12));
            bc_dirty(fs, p);
        }
        below = &ip->tn[at];
        at += m; nb = m; depth++; span *= c;
    }
    memset(r, 0, 60);
    root_init(r, nb, 4, depth);
    for (uint32_t j = 0; j < nb; j++) {
        uint8_t *x = r + 12 + j * 12;
        put_le32(x, ip->ex[j * span].lb); put_le32(x + 4, (uint32_t)below[j]); put_le16(x + 8, (uint16_t)(below[j] >> 32));
    }
    ip->exlo = ~0u;
    return 0;
}

int e4_prepare(struct e4_fs *fs)
{
    int rc;
    while (fs->dil) {
        struct e4_ino *ip = fs->dil;
        uint64_t blk;
        uint32_t off;
        struct e4_page *p;
        if ((ip->dirty & 2) && (rc = tree_write(fs, ip))) return rc;
        if ((rc = e4_iplace(fs, ip->ino, &blk, &off)) || (rc = bc_get(fs, blk, &p))) return rc;
        e4_icsum(fs, ip, ip->raw);
        memcpy(p->d + off, ip->raw, fs->isize);
        bc_dirty(fs, p);
        fs->dil = ip->dnext;
        ip->dirty = 0;
        fs->ndi--;
    }
    fs->ntree = 0;
    if ((rc = e4_groups_out(fs))) return rc;
    if (fs->sbdirty) {
        struct e4_page *p;
        if ((rc = bc_get(fs, 1024 >> fs->blog, &p))) return rc;
        uint8_t *s = p->d + (fs->bs > 1024 ? 1024 : 0);
        put_le32(s + SB_FREE_LO, (uint32_t)fs->free);
        if (fs->incompat & EI_64BIT) put_le32(s + SB_FREE_HI, (uint32_t)(fs->free >> 32));
        put_le32(s + SB_FREE_INODES, fs->ifree);
        put_le32(s + SB_LAST_ORPHAN, fs->norph ? fs->orph[0] : 0);
        put_le32(s + SB_ROCOMPAT, fs->rocompat);
        put_le32(s + 0x30, (uint32_t)clock_time());
        e4_sbcsum(fs, s);
        bc_dirty(fs, p);
        fs->sbdirty = 0;
    }
    return 0;
}

/* --------------------------------------------------------------- data */
static int regular(struct e4_ino *ip)              /* its blocks may be changed */
{
    if (e4_iflags(ip) & (EF_INLINE | EF_ENCRYPT)) return -EOPNOTSUPP;
    if (!links(ip) && !ip->orphan) return -ENOENT;  /* it was deleted */
    return 0;
}
/* chattr +i and +a as Linux keeps them.  DeviOS's image file on another system's ext4 is +i: nothing in DeviOS may change,
 * rename or delete it (devios.efi starts the image from its blocks).  -EPERM:
 * the file (or folder) is fixed; append: +a counts too (a folder: names may come, never go) */
static int fixed(const struct e4_ino *ip, int append) { return e4_iflags(ip) & (EF_IMMUTABLE | (append ? EF_APPEND : 0)) ? -EPERM : 0; }
/* what lies behind byte `size` in its last block becomes zeros (before the file grows over it) */
static int zero_tail(struct e4_fs *fs, struct e4_ino *ip, uint64_t size)
{
    uint32_t bo = (uint32_t)(size & (fs->bs - 1));
    int unw;
    if (!bo) return 0;
    uint64_t pb = e4_bmap(ip, size >> fs->blog, 0, &unw);
    return pb == E4_NOBLK || unw ? 0 : bc_part(fs, pb, bo, fs->bs - bo, 0, 0, ip->ino, 1);
}
/* bytes [pos, pos+k) of blocks that lie in one run at pb.  fresh: they hold nothing yet; ord: on the disk before the commit
 * that shows them (new blocks, and what is new behind the old end of the file) */
static int copy_in(struct e4_fs *fs, struct e4_ino *ip, uint64_t pb, uint64_t pos, uint64_t k, const uint8_t *src, int fresh, int ord)
{
    uint32_t bo = (uint32_t)(pos & (fs->bs - 1));
    int rc = 0;
    if (bo) {
        uint32_t c = fs->bs - bo < k ? fs->bs - bo : (uint32_t)k;
        rc = bc_part(fs, pb, bo, c, src, fresh, ip->ino, ord);
        pb++; src += c; k -= c;
    }
    if (!rc && k >> fs->blog) {
        uint32_t nb = (uint32_t)(k >> fs->blog);
        rc = bc_data(fs, pb, nb, src, ip->ino, ord);
        pb += nb; src += (size_t)nb << fs->blog; k &= fs->bs - 1;
    }
    if (!rc && k) rc = bc_part(fs, pb, 0, (uint32_t)k, src, fresh, ip->ino, ord);
    return rc;
}
static uint64_t goal_of(struct e4_fs *fs, struct e4_ino *ip, uint64_t lb)
{
    uint32_t i = e4_exfind(ip, lb);
    if (i) { struct e4_ext *e = &ip->ex[i - 1]; return e->pb + e->len; }
    if (i < ip->nex && ip->ex[i].pb > lb && ip->ex[i].lb > lb && ip->ex[i].pb > ip->ex[i].lb - lb) return ip->ex[i].pb - (ip->ex[i].lb - lb);
    return home(fs, ip);
}

static ssize_t w_write(struct e4_fs *fs, struct e4_ino *ip, const uint8_t *src, size_t n, uint64_t off)
{
    int rc = regular(ip);
    if (!rc) rc = fixed(ip, off < e4_size(ip));     /* +a: at its end only */
    if (rc || (rc = e4_iload(fs, ip))) return rc;
    if (!n) return 0;
    uint64_t size = e4_size(ip), pos = off, end = off + n, last = 0;
    if (end < off || (end + fs->bs - 1) >> fs->blog >= 0xffffffffull) return -EFBIG;
    if (off > size && (rc = zero_tail(fs, ip, size))) return rc;
    while (pos < end && !rc) {
        uint32_t lb = (uint32_t)(pos >> fs->blog), bo = (uint32_t)(pos & (fs->bs - 1));
        uint64_t run, want = ((end - 1) >> fs->blog) - lb + 1;
        int unw, fresh = 0;
        uint64_t pb = e4_bmap(ip, lb, &run, &unw);
        if (run > want) run = want;
        if (pb == E4_NOBLK || unw) {
            if ((rc = ex_room(ip, 2)) || (rc = tree_reserve(fs, ip, ip->nex + 2))) break;
            fresh = 1;
        }
        if (pb == E4_NOBLK) {
            uint64_t goal = goal_of(fs, ip, lb);
            uint32_t got = e4_wintake(fs, ip, goal, (uint32_t)run, &pb);
            if (!got && !(got = e4_balloc(fs, goal, (uint32_t)run, 0, &pb, &rc))) break;
            run = got;
        }
        uint64_t k = (run << fs->blog) - bo;
        if (k > end - pos) k = end - pos;
        if ((rc = copy_in(fs, ip, pb, pos, k, src, fresh, fresh || pos + k > size))) {
            if (fresh && !unw) e4_bfree(fs, pb, run);          /* not in the file yet */
            break;
        }
        if (unw) ex_written(fs, ip, lb, (uint32_t)run);
        else if (fresh) { ex_insert(fs, ip, lb, pb, (uint32_t)run, 0); blocks_add(fs, ip, (int64_t)run); last = pb + run; }
        pos += k; src += k;
    }
    if (pos > off && pos > size) set_size(ip, pos);
    int r2 = tree_trim(fs, ip);
    if (pos > off) touch(fs, ip, 1);
    /* a file that goes on growing gets its next blocks beside these */
    if (last && pos == end && end >= size && (size || n >= 65536) && ip->we <= ip->wb) {
        uint64_t w = e4_size(ip) >> fs->blog;
        e4_winset(fs, ip, last, w < 16 ? 16 : w > 2048 ? 2048 : (uint32_t)w);
    }
    if (pos > off) return (ssize_t)(pos - off);
    return rc ? rc : r2;
}

static int w_truncate(struct e4_fs *fs, struct e4_ino *ip, uint64_t len)
{
    int rc = regular(ip), r2 = 0;
    if (!rc) rc = fixed(ip, 1);
    if (rc || (rc = e4_iload(fs, ip))) return rc;
    uint64_t size = e4_size(ip);
    if ((len + fs->bs - 1) >> fs->blog >= 0xffffffffull) return -EFBIG;
    if (len < size) {
        e4_windrop(fs, ip);
        rc = ex_cut(fs, ip, (len + fs->bs - 1) >> fs->blog, ~0ull);
        r2 = zero_tail(fs, ip, len);
    } else if (len > size) rc = zero_tail(fs, ip, size);
    if (rc == -ENOMEM) return rc;
    set_size(ip, len);
    touch(fs, ip, 1);
    if (!rc) rc = r2;
    r2 = tree_trim(fs, ip);
    return rc ? rc : r2;
}
/* space for [0, len) that reads as zeros */
static int w_prealloc(struct e4_fs *fs, struct e4_ino *ip, uint64_t len)
{
    int rc = regular(ip);
    if (!rc) rc = fixed(ip, 1);
    if (!S_ISREG(e4_mode(ip))) return -EINVAL;
    if (rc || (rc = e4_iload(fs, ip))) return rc;
    if (!len) return 0;
    if ((len + fs->bs - 1) >> fs->blog >= 0xffffffffull) return -EFBIG;
    uint64_t size = e4_size(ip), nb = (len + fs->bs - 1) >> fs->blog;
    if (len > size && (rc = zero_tail(fs, ip, size))) return rc;
    e4_windrop(fs, ip);
    for (uint64_t lb = 0; lb < nb && !rc;) {
        uint64_t run, pb = e4_bmap(ip, lb, &run, 0);
        if (run > nb - lb) run = nb - lb;
        if (pb != E4_NOBLK) { lb += run; continue; }
        if (run > E4_MAXLEN - 1) run = E4_MAXLEN - 1;
        if ((rc = ex_room(ip, 1)) || (rc = tree_reserve(fs, ip, ip->nex + 1))) break;
        uint32_t got = e4_balloc(fs, goal_of(fs, ip, lb), (uint32_t)run, 0, &pb, &rc);
        if (!got) break;
        ex_insert(fs, ip, (uint32_t)lb, pb, got, 1);
        blocks_add(fs, ip, got);
        lb += got;
    }
    if (!rc && len > size) set_size(ip, len);
    touch(fs, ip, 1);
    int r2 = tree_trim(fs, ip);
    return rc ? rc : r2;
}

/* a directory's next block, zeroed */
int e4_grow(struct e4_fs *fs, struct e4_ino *dp, uint32_t *lb, struct e4_page **pg)
{
    int rc = e4_iload(fs, dp);
    uint64_t pb;
    uint32_t n = (uint32_t)(e4_size(dp) >> fs->blog);
    if (rc || (rc = ex_room(dp, 1)) || (rc = tree_reserve(fs, dp, dp->nex + 1))) return rc;
    if (!e4_balloc(fs, goal_of(fs, dp, n), 1, EA_META, &pb, &rc)) return rc;
    if ((rc = bc_new(fs, pb, pg))) { e4_bfree(fs, pb, 1); return rc; }
    bc_dirty(fs, *pg);
    ex_insert(fs, dp, n, pb, 1, 0);
    blocks_add(fs, dp, 1);
    set_size(dp, ((uint64_t)n + 1) << fs->blog);
    touch(fs, dp, 1);
    *lb = n;
    return tree_trim(fs, dp);
}

/* ------------------------------------------------- deleting, orphans */
static int xattr_drop(struct e4_fs *fs, struct e4_ino *ip)       /* its block of extended attributes, which others may share */
{
    uint64_t b = get_le32(ip->raw + I_ACL) | (uint64_t)get_le16(ip->raw + I_ACLHI) << 32;
    struct e4_page *p;
    if (!b) return 0;
    int rc = bc_get(fs, b, &p);
    if (rc) return rc;
    uint32_t refs = get_le32(p->d + 4);
    put_le32(ip->raw + I_ACL, 0);
    put_le16(ip->raw + I_ACLHI, 0);
    blocks_add(fs, ip, -1);
    if (get_le32(p->d) != 0xEA020000u) return -EUCLEAN;
    if (refs <= 1) return e4_bfree(fs, b, 1);
    put_le32(p->d + 4, refs - 1);
    if (fs->csum) {
        uint8_t nb[8];
        put_le64(nb, b);
        put_le32(p->d + 16, 0);
        put_le32(p->d + 16, e4_crc(e4_crc(fs->seed, nb, 8), p->d, fs->bs));
    }
    bc_dirty(fs, p);
    return 0;
}
/* the inode, its blocks and its number are free */
static int destroy(struct e4_fs *fs, struct e4_ino *ip)
{
    int isdir = S_ISDIR(e4_mode(ip)), rc = e4_iload(fs, ip);
    if (rc) return rc;
    e4_windrop(fs, ip);
    rc = ex_cut(fs, ip, 0, ~0ull);
    while (ip->ntb || ip->ntn) {
        int r = e4_bfree(fs, ip->ntb ? ip->tb[--ip->ntb] : ip->tn[--ip->ntn], 1);
        if (r && !rc) rc = r;
    }
    int r2 = xattr_drop(fs, ip);
    put_le32(ip->raw + I_BLOCKS, 0);
    put_le16(ip->raw + I_BLKHI, 0);
    if (e4_iflags(ip) & EF_EXTENTS) { ip->compact = 1; ip->exlo = 0; }
    set_size(ip, 0);
    put_le16(ip->raw + I_LINKS, 0);
    put_le32(ip->raw + I_DTIME, (uint32_t)clock_time());
    e4_idirty(fs, ip, e4_iflags(ip) & EF_EXTENTS ? 3 : 1);
    int r3 = e4_ifree(fs, ip->ino, isdir);
    return rc ? rc : r2 ? r2 : r3;
}
/* the orphan list: s_last_orphan, then each one's i_dtime names the next */
static int orph_add(struct e4_fs *fs, struct e4_ino *ip)
{
    if (fs->norph == fs->caporph) {
        uint32_t c = fs->caporph ? fs->caporph * 2 : 16;
        uint32_t *a = krealloc(fs->orph, c * sizeof *a);
        if (!a) return -ENOMEM;
        fs->orph = a; fs->caporph = c;
    }
    put_le32(ip->raw + I_DTIME, fs->norph ? fs->orph[0] : 0);
    memmove(fs->orph + 1, fs->orph, fs->norph * sizeof *fs->orph);
    fs->orph[0] = ip->ino;
    fs->norph++;
    fs->sbdirty = 1;
    ip->orphan = 1;
    e4_idirty(fs, ip, 1);
    return 0;
}
static int orph_del(struct e4_fs *fs, struct e4_ino *ip)
{
    uint32_t i = 0;
    while (i < fs->norph && fs->orph[i] != ip->ino) i++;
    if (i == fs->norph) return 0;
    if (i) {
        struct e4_ino *pv;
        int rc = e4_iget(fs, fs->orph[i - 1], &pv);
        if (rc) return rc;
        put_le32(pv->raw + I_DTIME, i + 1 < fs->norph ? fs->orph[i + 1] : 0);
        e4_idirty(fs, pv, 1);
    }
    memmove(fs->orph + i, fs->orph + i + 1, (fs->norph - i - 1) * sizeof *fs->orph);
    fs->norph--;
    fs->sbdirty = 1;
    ip->orphan = 0;
    put_le32(ip->raw + I_DTIME, 0);
    e4_idirty(fs, ip, 1);
    return 0;
}
/* drop one name of ip (isdir: the whole, empty directory) */
static int drop_link(struct e4_fs *fs, struct e4_ino *ip, int isdir)
{
    uint32_t l = links(ip);
    touch(fs, ip, 0);
    if (!isdir && l > 1) { put_le16(ip->raw + I_LINKS, (uint16_t)(l - 1)); return 0; }
    if (ip->opens) {
        /* open: it goes with its last close, or at the next mount */
        put_le16(ip->raw + I_LINKS, 0);
        if (!orph_add(fs, ip)) return 0;
    }
    return destroy(fs, ip);
}
/* ext4_mod.c's hooks: the VFS opened / closed ino */
void e4_opened(struct e4_fs *fs, uint64_t ino)
{
    struct e4_ino *ip;
    if (fs->rdonly) return;
    e4_oplock(fs);
    ec_try(fs, -1);
    if (!e4_iget(fs, ino, &ip)) ip->opens++;
    e4_opunlock(fs);
}
void e4_closed(struct e4_fs *fs, uint64_t ino)
{
    struct e4_ino *ip;
    if (fs->rdonly) return;
    e4_oplock(fs);
    ec_try(fs, -1);
    int gone = 0;
    if (!e4_iget(fs, ino, &ip) && ip->opens) {
        if (!--ip->opens) { if (ip->orphan) gone = 1; else if (ip->we > ip->wb) e4_windrop(fs, ip); }
    }
    e4_opunlock(fs);
    if (!gone || ec_wbegin(fs, 0)) return;
    if (!e4_iget(fs, ino, &ip) && ip->orphan && !ip->opens && !orph_del(fs, ip)) destroy(fs, ip);
    ec_op_end(fs);
    e4_opunlock(fs);
}

/* one inode that a crash left on a list: deleted while open, or half truncated */
static int orphan1(struct e4_fs *fs, uint32_t ino, int listed, uint32_t *next)
{
    struct e4_ino *ip;
    int rc = ec_wbegin(fs, 0);
    if (rc) return rc;
    if (ino < fs->firstino || ino > fs->inodes) rc = -EUCLEAN;
    if (!rc) rc = e4_iget(fs, ino, &ip);
    if (!rc) {
        if (next) *next = get_le32(ip->raw + I_DTIME);
        if (listed) rc = orph_del(fs, ip);
        ip->orphan = 1;                            /* regular() */
        if (!rc) rc = links(ip) ? e4_iload(fs, ip) : destroy(fs, ip);
        if (!rc && links(ip)) { ex_cut(fs, ip, (e4_size(ip) + fs->bs - 1) >> fs->blog, ~0ull); zero_tail(fs, ip, e4_size(ip)); rc = tree_trim(fs, ip); }
        ip->orphan = 0;
    }
    e4_opunlock(fs);
    return rc;
}
int e4_orphans(struct e4_fs *fs)
{
    uint32_t ino = get_le32(fs->sb + SB_LAST_ORPHAN), n = 0;
    int rc = 0;
    /* the list first, whole, so that a crash in here leaves a right one */
    for (uint32_t i = ino; i && n < fs->inodes;) {
        struct e4_ino *ip;
        e4_oplock(fs);
        ec_try(fs, -1);
        rc = i < fs->firstino ? -EUCLEAN : e4_iget(fs, i, &ip);
        uint32_t nx = rc ? 0 : get_le32(ip->raw + I_DTIME);
        e4_opunlock(fs);
        if (rc) break;
        if (fs->norph == fs->caporph) {
            uint32_t c = fs->caporph ? fs->caporph * 2 : 16;
            uint32_t *a = krealloc(fs->orph, c * sizeof *a);
            if (!a) return -ENOMEM;
            fs->orph = a; fs->caporph = c;
        }
        fs->orph[fs->norph++] = i;
        n++;
        i = nx;
    }
    if (rc) fs->norph = 0;                         /* a broken list: leave it to e2fsck */
    while (fs->norph && !rc) rc = orphan1(fs, fs->orph[0], 1, 0);
    if (!rc && (fs->rocompat & ER_ORPHAN_PRESENT)) {
        struct e4_ino *op;
        uint32_t oi = get_le32(fs->sb + SB_ORPHAN_INO), per = (fs->bs - 8) / 4;
        if (!(rc = ec_wbegin(fs, 0))) { if (!(rc = e4_iget(fs, oi, &op))) rc = e4_iload(fs, op); e4_opunlock(fs); }
        uint32_t nb = rc ? 0 : (uint32_t)(e4_size(op) >> fs->blog);
        for (uint32_t lb = 0; lb < nb && !rc; lb++)
            for (uint32_t k = 0; k < per && !rc; k++) {
                struct e4_page *p;
                e4_oplock(fs);
                ec_try(fs, -1);
                uint64_t pb = 0;
                if (!(rc = e4_iget(fs, oi, &op)) && !(rc = e4_iload(fs, op))) pb = e4_bmap(op, lb, 0, 0);
                if (!rc) rc = pb ? bc_get(fs, pb, &p) : -EUCLEAN;
                uint32_t v = rc ? 0 : get_le32(p->d + k * 4);
                e4_opunlock(fs);
                if (!v || rc) continue;
                rc = orphan1(fs, v, 0, 0);
                n++;
                if (!rc && !(rc = ec_wbegin(fs, 0))) {
                    if (!(rc = bc_get(fs, pb, &p))) {
                        uint8_t bn[8];
                        put_le32(p->d + k * 4, 0);
                        put_le64(bn, pb);
                        if (fs->csum && !(rc = e4_iget(fs, oi, &op))) put_le32(p->d + fs->bs - 4, e4_crc(e4_crc(op->iseed, bn, 8), p->d, per * 4));
                        bc_dirty(fs, p);
                    }
                    e4_opunlock(fs);
                }
            }
        if (!rc && !(rc = ec_wbegin(fs, 0))) { fs->rocompat &= ~ER_ORPHAN_PRESENT; fs->sbdirty = 1; e4_opunlock(fs); }
    }
    if (n && !rc) klog(KLOG_NOTICE, "ext4: %s: %u file%s deleted while open cleaned up", fs->dev->name, n, n == 1 ? "" : "s");
    if (!rc && (n || fs->sbdirty)) rc = ec_sync(fs);
    return rc;
}

/* --------------------------------------------------------- operations */
static int w_create(struct e4_fs *fs, uint64_t dir, const char *name, size_t nl, uint32_t mode, const char *target, uint64_t *out)
{
    struct e4_ino *dp, *ip;
    uint32_t ino;
    int rc = e4_iget(fs, dir, &dp);
    if (rc) return rc;
    if (!S_ISDIR(e4_mode(dp))) return -ENOTDIR;
    if (!nl || nl > 255) return -ENAMETOOLONG;
    if (!links(dp)) return -ENOENT;
    if ((rc = fixed(dp, 0))) return rc;
    rc = e4_dlookup(fs, dp, name, nl, &ino, 0);
    if (!rc) return -EEXIST;
    if (rc != -ENOENT) return rc;
    size_t tl = target ? strlen(target) : 0;
    if (S_ISLNK(mode) && (!tl || tl >= fs->bs)) return -ENAMETOOLONG;
    if ((rc = e4_ialloc(fs, dp->ino, S_ISDIR(mode), &ino))) return rc;
    if (!(ip = e4_inew(fs, ino))) { e4_ifree(fs, ino, S_ISDIR(mode)); return -ENOMEM; }
    uint8_t *r = ip->raw;
    int64_t now = clock_time();
    memset(r, 0, fs->isize);
    put_le16(r + I_MODE, (uint16_t)mode);
    put_le16(r + I_LINKS, S_ISDIR(mode) ? 2 : 1);
    put_le32(r + I_GEN, fs->gen += 0x9E3779B9u);
    if (fs->isize > 128) put_le16(r + I_EXTRA, (uint16_t)fs->wantextra);
    put_time(fs, r, I_ATIME, I_ATIMEX, now);
    put_time(fs, r, I_MTIME, I_MTIMEX, now);
    put_time(fs, r, I_CTIME, I_CTIMEX, now);
    if (fs->isize > 128 && fs->wantextra >= I_CRTIMEX + 4 - 128) put_time(fs, r, I_CRTIME, I_CRTIMEX, now);
    e4_iseed(fs, ip);
    ip->loaded = ip->compact = 1;
    ip->exlo = ~0u;
    ip->orphan = 0; ip->dxbad = 0;
    if (S_ISLNK(mode) && tl < 60) {
        memcpy(r + I_BLOCK, target, tl);
        set_size(ip, tl);
    } else {
        put_le32(r + I_FLAGS, EF_EXTENTS);
        root_init(r + I_BLOCK, 0, 4, 0);
    }
    e4_idirty(fs, ip, 1);
    if (S_ISDIR(mode)) rc = e4_dinit(fs, ip, dp->ino);
    else if (S_ISLNK(mode) && tl >= 60) { ssize_t w = w_write(fs, ip, (const uint8_t *)target, tl, 0); rc = w < 0 ? (int)w : (size_t)w == tl ? 0 : -ENOSPC; }
    if (!rc) rc = e4_dadd(fs, dp, name, nl, ino, mode_ft(mode));
    if (rc) { destroy(fs, ip); return rc; }
    touch(fs, dp, 1);
    if (S_ISDIR(mode)) dlinks(fs, dp, 1);
    *out = ino;
    return 0;
}

static int w_unlink(struct e4_fs *fs, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{
    struct e4_ino *dp, *ip;
    uint32_t ino;
    int rc = e4_iget(fs, dir, &dp);
    if (rc || (rc = e4_dlookup(fs, dp, name, nl, &ino, 0)) || (rc = e4_iget(fs, ino, &ip))) return rc;
    if ((rc = fixed(dp, 1)) || (rc = fixed(ip, 1))) return rc;
    int isdir = S_ISDIR(e4_mode(ip));
    if (isdir && !is_rmdir) return -EISDIR;
    if (!isdir && is_rmdir) return -ENOTDIR;
    if (isdir && (rc = e4_dempty(fs, ip))) return rc;
    if ((rc = e4_iload(fs, ip)) || (rc = e4_ddel(fs, dp, name, nl))) return rc;
    touch(fs, dp, 1);
    if (isdir) dlinks(fs, dp, -1);
    return drop_link(fs, ip, isdir);
}

static int w_rename(struct e4_fs *fs, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{
    struct e4_ino *sp, *dp, *ip, *op = 0;
    uint32_t ino, old = 0;
    int rc = e4_iget(fs, sdir, &sp);
    if (!rc) rc = e4_iget(fs, ddir, &dp);
    if (!rc) rc = e4_dlookup(fs, sp, sn, sl, &ino, 0);
    if (!rc) rc = e4_iget(fs, ino, &ip);
    if (rc) return rc;
    if (!dl || dl > 255) return -ENAMETOOLONG;
    if (!S_ISDIR(e4_mode(dp))) return -ENOTDIR;
    if ((rc = fixed(sp, 1)) || (rc = fixed(ip, 1)) || (rc = fixed(dp, 0))) return rc;
    int isdir = S_ISDIR(e4_mode(ip));
    uint8_t ft = mode_ft(e4_mode(ip));
    if (isdir && sdir != ddir)                      /* not into itself */
        for (uint32_t up = dp->ino, k = 0; up != 2 && k < 1000; k++) {
            struct e4_ino *u;
            if (up == ino) return -EINVAL;
            if ((rc = e4_iget(fs, up, &u)) || (rc = e4_dlookup(fs, u, "..", 2, &up, 0))) return rc;
        }
    rc = e4_dlookup(fs, dp, dn, dl, &old, 0);
    if (rc && rc != -ENOENT) return rc;
    int exists = !rc;
    if (exists) {
        if (old == ino) return 0;
        if ((rc = e4_iget(fs, old, &op)) || (rc = fixed(dp, 1)) || (rc = fixed(op, 1)) || (rc = e4_iload(fs, op))) return rc;
        int odir = S_ISDIR(e4_mode(op));
        if (isdir && !odir) return -ENOTDIR;
        if (!isdir && odir) return -EISDIR;
        if (odir && (rc = e4_dempty(fs, op))) return rc;
    }
    if (isdir && sdir != ddir) { uint32_t x; if ((rc = e4_dlookup(fs, ip, "..", 2, &x, 0))) return rc; }
    rc = exists ? e4_dset(fs, dp, dn, dl, ino, ft) : e4_dadd(fs, dp, dn, dl, ino, ft);
    if (rc) return rc;
    if ((rc = e4_ddel(fs, sp, sn, sl))) return rc;
    if (isdir && sdir != ddir) {
        rc = e4_dparent(fs, ip, dp->ino);
        dlinks(fs, sp, -1);
        if (!exists) dlinks(fs, dp, 1);
    } else if (isdir && exists) dlinks(fs, dp, -1);
    touch(fs, sp, 1);
    touch(fs, dp, 1);
    touch(fs, ip, 0);
    if (exists) { int r2 = drop_link(fs, op, isdir); if (!rc) rc = r2; }
    return rc;
}

/* ext4-chown: vfs.c's vfs_chown: the owner, uid in `mode`, gid in `mtime`, (uint32_t)-1 leaves one as it is */
#ifndef VFS_SET_OWNER
#define VFS_SET_OWNER 4
#endif
static int w_setattr(struct e4_fs *fs, struct e4_ino *ip, int what, uint32_t mode, int64_t mtime)
{
    if (!links(ip) && !ip->orphan) return -ENOENT;
    if (fixed(ip, 1)) return -EPERM;
    if (what & VFS_SET_OWNER) {
        uint32_t uid = mode, gid = (uint32_t)mtime, m = e4_mode(ip);
        if (uid != 0xFFFFFFFFu) { put_le16(ip->raw + I_UID, (uint16_t)uid); put_le16(ip->raw + I_UIDHI, (uint16_t)(uid >> 16)); }
        if (gid != 0xFFFFFFFFu) { put_le16(ip->raw + I_GID, (uint16_t)gid); put_le16(ip->raw + I_GIDHI, (uint16_t)(gid >> 16)); }
        /* as Linux: a new owner of a file that is not a folder drops set-user-ID, and set-group-ID when the group may run it */
        if (!S_ISDIR(m) && (m & 06000))
            put_le16(ip->raw + I_MODE, (uint16_t)(m & ~(04000u | ((m & 0010) ? 02000u : 0))));
        touch(fs, ip, 0);
        return 0;                                     /* touch: the inode is dirty, so it goes to the disk in the next commit */
    }
    if (what & VFS_SET_MODE) put_le16(ip->raw + I_MODE, (uint16_t)((e4_mode(ip) & S_IFMT) | (mode & 07777)));
    if (what & VFS_SET_MTIME) put_time(fs, ip->raw, I_MTIME, I_MTIMEX, mtime);
    touch(fs, ip, 0);
    return 0;
}

/* a read-only operation: when the cache lacks something it is read with oplk released and the operation runs again
 * (ext4_cache.c), so `run` leaves nothing behind but caches when it fails */
#define RD_OP(m, run) do { struct e4_fs *fs = E4(m); int k_ = 0; fs->nrd++; e4_oplock(fs); \
    do { ec_try(fs, k_); run; } while (ec_again(fs, &k_)); \
    ec_op_end(fs); e4_opunlock(fs); fs->nrd--; } while (0)
/* one that changes something, which may need so many blocks */
#define WR_OP(m, blocks, r, run) do { struct e4_fs *fs = E4(m); r = ec_wbegin(fs, blocks); \
    if (!r) { run; ec_op_end(fs); e4_opunlock(fs); } } while (0)
#define WITH(ino, r, run) do { struct e4_ino *ip; r = e4_iget(fs, ino, &ip); if (!r) { run; } } while (0)

static int l_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, uint64_t *ino)
{ int r; RD_OP(m, r = er_lookup(fs, dir, name, l, ino)); return r; }
static int l_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{ int r; RD_OP(m, r = er_getattr(fs, ino, st)); if (!r) st->dev = (uint32_t)m->id; return r; }
static ssize_t l_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    size_t done = 0;                                /* 1 MiB at a time: a try starts from the beginning of its piece */
    for (;;) {
        size_t c = n - done > (1u << 20) ? (1u << 20) : n - done;
        ssize_t r;
        RD_OP(m, r = er_read(fs, ino, (uint8_t *)buf + done, c, off + done));
        if (r < 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
        if ((size_t)r < c || done >= n) return (ssize_t)done;
    }
}
static ssize_t l_write(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t n, uint64_t off)
{
    size_t done = 0;
    do {
        size_t c = n - done > (1u << 20) ? (1u << 20) : n - done;
        ssize_t r;
        WR_OP(m, (c >> fs->blog) + 8, r, struct e4_ino *ip; r = e4_iget(fs, ino, &ip);
              if (!r) r = S_ISDIR(e4_mode(ip)) ? -EISDIR : w_write(fs, ip, (const uint8_t *)buf + done, c, off + done));
        if (r < 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
        if ((size_t)r < c) break;
    } while (done < n);
    return (ssize_t)done;
}
static int l_truncate(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{ int r; WR_OP(m, 0, r, WITH(ino, r, r = S_ISDIR(e4_mode(ip)) ? -EISDIR : w_truncate(fs, ip, len))); return r; }
static int l_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{ int r; uint64_t c; RD_OP(m, (c = *cookie, r = er_readdir(fs, dir, &c, out))); *cookie = c; return r; }
static int l_create(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint32_t mode, const char *target, uint64_t *ino)
{ int r; WR_OP(m, 8, r, r = w_create(fs, dir, name, nl, mode, target, ino)); return r; }
static int l_unlink(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{ int r; WR_OP(m, 0, r, r = w_unlink(fs, dir, name, nl, is_rmdir)); return r; }
static int l_rename(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{ int r; WR_OP(m, 8, r, r = w_rename(fs, sdir, sn, sl, ddir, dn, dl)); return r; }
static ssize_t l_readlink(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap)
{ ssize_t r; RD_OP(m, r = er_readlink(fs, ino, buf, cap)); return r; }
static int l_setattr(struct vfs_mnt *m, uint64_t ino, int what, uint32_t mode, int64_t mtime)
{ int r; WR_OP(m, 0, r, WITH(ino, r, r = w_setattr(fs, ip, what, mode, mtime))); return r; }
static int l_statfs(struct vfs_mnt *m, struct vfs_statfs *o)
{ int r; RD_OP(m, r = er_statfs(fs, o)); return r; }
static int l_prealloc(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{ int r; WR_OP(m, 0, r, WITH(ino, r, r = w_prealloc(fs, ip, len))); return r; }
static int l_bmap(struct vfs_mnt *m, uint64_t ino, uint64_t off, uint64_t *lba, uint64_t *bytes)
{ int r; RD_OP(m, r = er_bmap(fs, ino, off, lba, bytes)); return r; }
static int l_sync(struct vfs_mnt *m) { return E4(m)->rdonly ? 0 : ec_sync(E4(m)); }

const struct vfs_fsops e4_fsops = {
    l_lookup, l_getattr, l_read, l_write, l_truncate, l_readdir, l_create, l_unlink,
    l_rename, l_readlink, l_setattr, l_sync, l_statfs, e4_unmount, l_prealloc, l_bmap,
};
