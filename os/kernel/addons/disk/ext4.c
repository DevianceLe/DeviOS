/* ext4.c -- super block, block groups, inodes, block maps (extents, and ext2/ext3's indirect blocks), reading
 * files, mount.  See ext4_int.h. */
#include "ext4_int.h"
#include "clock.h"

int  ec_start(struct e4_fs *fs);
void ec_live(struct e4_fs *fs);

/* ---------------------------------------------------------- checksums */
static uint32_t crc_tab[8][256];
static int crc_hw = -1;
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
        crc_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
        for (int t = 1; t < 8; t++) crc_tab[t][i] = (crc_tab[t - 1][i] >> 8) ^ crc_tab[0][crc_tab[t - 1][i] & 0xff];
    uint32_t a = 1, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
#ifdef __DEVIOS_CC__
    c = 0;
#endif
    crc_hw = (c >> 20) & 1;                           /* SSE4.2: the crc32 instruction (general registers) */
}
uint32_t e4_crc(uint32_t crc, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    if (crc_hw < 0) crc_init();
    if (crc_hw) {
        uint64_t c = crc;
#ifndef __DEVIOS_CC__                                 /* compiler/hostcc does not know the instruction: the tables then */
        for (; n >= 8; n -= 8, p += 8) __asm__ ("crc32q %1, %0" : "+r"(c) : "r"(*(const uint64_t *)p));
#endif
        crc = (uint32_t)c;
    } else
        for (; n >= 8; n -= 8, p += 8) {
            uint32_t a = crc ^ get_le32(p), b = get_le32(p + 4);
            crc = crc_tab[7][a & 0xff] ^ crc_tab[6][(a >> 8) & 0xff] ^ crc_tab[5][(a >> 16) & 0xff] ^ crc_tab[4][a >> 24] ^
                  crc_tab[3][b & 0xff] ^ crc_tab[2][(b >> 8) & 0xff] ^ crc_tab[1][(b >> 16) & 0xff] ^ crc_tab[0][b >> 24];
        }
    while (n--) crc = crc_tab[0][(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return crc;
}
static uint16_t crc16(uint16_t crc, const void *buf, size_t n)      /* the older group checksum (uninit_bg) */
{
    const uint8_t *p = buf;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = crc & 1 ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

/* -------------------------------------------------------- super block */
void e4_sbcsum(struct e4_fs *fs, uint8_t *sb) { if (fs->csum) put_le32(sb + SB_CSUM, e4_crc(~0u, sb, SB_CSUM)); }

static const char *kind_of(const uint8_t *sb)
{
    uint32_t c = get_le32(sb + SB_COMPAT), i = get_le32(sb + SB_INCOMPAT), r = get_le32(sb + SB_ROCOMPAT);
    if ((i & ~(EI_FILETYPE | EI_RECOVER | EI_META_BG)) || (r & ~(ER_SPARSE | ER_LARGE_FILE | 4u))) return "ext4";
    return c & EC_HAS_JOURNAL ? "ext3" : "ext2";
}
static const char *feature(uint32_t bit)
{
    switch (bit) {
    case 0x0001: return "compression";
    case EI_JOURNAL_DEV: return "a journal device, not a file system";
    case 0x1000: return "dirdata";
    default: return "a feature this driver does not know";
    }
}

static int sb_parse(struct e4_fs *fs, char *why, size_t cap)
{
    const uint8_t *s = fs->sb;
    if (get_le16(s + 0x38) != E4_MAGIC) { ksnprintf(why, cap, "no ext4 super block"); return -EINVAL; }
    uint32_t lb = get_le32(s + 0x18);
    int rev = get_le32(s + 0x4C) >= 1;
    fs->compat = rev ? get_le32(s + SB_COMPAT) : 0;
    fs->incompat = rev ? get_le32(s + SB_INCOMPAT) : 0;
    fs->rocompat = rev ? get_le32(s + SB_ROCOMPAT) : 0;
    fs->csum = (fs->rocompat & ER_METADATA_CSUM) != 0;
    fs->gdcsum = fs->csum || (fs->rocompat & ER_GDT_CSUM);
    /* wrong checksum: a power cut between its two sectors, perhaps.  The journal has a whole one, or a copy agrees (sb_torn) */
    fs->sbbad = fs->csum && (s[0x175] != 1 || get_le32(s + SB_CSUM) != e4_crc(~0u, s, SB_CSUM));
    uint32_t unk = fs->incompat & ~EI_READ;
    if (unk) { ksnprintf(why, cap, "it uses %s (incompatible feature %x)", feature(unk & -unk), unk); return -EINVAL; }
    if (lb > 2) { ksnprintf(why, cap, "blocks of more than 4096 bytes are not supported"); return -EINVAL; }
    fs->blog = 10 + lb;
    fs->bs = 1u << fs->blog;
    fs->spb = fs->bs / 512;
    fs->blocks = get_le32(s + 4);
    if (fs->incompat & EI_64BIT) fs->blocks |= (uint64_t)get_le32(s + 0x150) << 32;
    fs->inodes = get_le32(s);
    fs->first = get_le32(s + 0x14);
    fs->bpg = get_le32(s + 0x20);
    fs->ipg = get_le32(s + 0x28);
    fs->isize = rev ? get_le16(s + 0x58) : 128;
    fs->firstino = rev ? get_le32(s + 0x54) : 11;
    fs->descsize = fs->incompat & EI_64BIT ? get_le16(s + 0xFE) : 32;
    fs->clog = fs->rocompat & ER_BIGALLOC ? get_le32(s + 0x1C) - lb : 0;
    fs->flags = get_le32(s + 0x160);
    fs->resgdt = get_le16(s + 0xCE);
    fs->firstmeta = fs->incompat & EI_META_BG ? get_le32(s + 0x104) : ~0u;
    fs->wantextra = get_le16(s + 0x15E);
    if (fs->isize < 128 || fs->isize > fs->bs || (fs->isize & (fs->isize - 1)) || !fs->bpg || !fs->ipg || fs->clog > 16 ||
        fs->bpg > (fs->bs * 8u) << fs->clog || fs->ipg > fs->bs * 8u || fs->descsize < 32 || fs->descsize > 1024 ||
        (fs->descsize & (fs->descsize - 1)) || ((fs->incompat & EI_64BIT) && fs->descsize < 64) || fs->blocks <= fs->first ||
        fs->first != (fs->bs == 1024 ? 1u : 0u) || fs->ipg % (fs->bs / fs->isize)) {
        ksnprintf(why, cap, "its super block makes no sense");
        return -EINVAL;
    }
    uint64_t ng = (fs->blocks - fs->first + fs->bpg - 1) / fs->bpg;
    if (ng > (1u << 24) || (uint64_t)fs->inodes != ng * fs->ipg) { ksnprintf(why, cap, "its super block makes no sense (%u inodes)", fs->inodes); return -EINVAL; }
    fs->ngroups = (uint32_t)ng;
    fs->ipb = fs->bs / fs->isize;
    fs->dpb = fs->bs / fs->descsize;
    fs->gdtblocks = (fs->ngroups + fs->dpb - 1) / fs->dpb;
    if (fs->wantextra < 32) fs->wantextra = 32;
    if (fs->isize > 128 && fs->wantextra > fs->isize - 128) fs->wantextra = fs->isize - 128;
    fs->wantextra &= ~3u;
    fs->seed = fs->incompat & EI_CSUM_SEED ? get_le32(s + 0x270) : e4_crc(~0u, s + 0x68, 16);
    for (int i = 0; i < 4; i++) fs->hseed[i] = get_le32(s + 0xEC + i * 4);
    fs->hver = s[0xFC];
    fs->free = get_le32(s + SB_FREE_LO) | (fs->incompat & EI_64BIT ? (uint64_t)get_le32(s + SB_FREE_HI) << 32 : 0);
    fs->ifree = get_le32(s + SB_FREE_INODES);
    return 0;
}

/* The checksum of the super block is wrong and the journal brought no better one: it was cut in the write at a mount or an
 * unmount, which changes nothing but times, the mount count and one flag, or it is damaged.  Good (0) when all that describes
 * the file system is the same in the first copy, whose own checksum must be right. */
static int sb_torn(struct e4_fs *fs)
{
    static const struct { uint16_t off, len; } same[] = { { 0, 8 }, { 0x14, 0x18 }, { 0x38, 2 }, { 0x4C, 4 }, { 0x54, 6 }, { 0x68, 16 },
        { 0xE0, 8 }, { 0xEC, 20 }, { 0x104, 4 }, { 0x150, 4 }, { 0x15E, 2 }, { 0x175, 1 }, { 0x270, 4 }, { 0x280, 4 } };
    uint32_t g = fs->compat & EC_SPARSE2 ? get_le32(fs->sb + 0x24C) : 1;
    if (!g || g >= fs->ngroups) return -EINVAL;
    uint8_t *c = kmalloc(1024);
    if (!c) return -ENOMEM;
    int rc = blk_read(fs->dev, e4_gfirst(fs, g) * fs->spb, 2, c);
    if (!rc && (get_le16(c + 0x38) != E4_MAGIC || get_le32(c + SB_CSUM) != e4_crc(~0u, c, SB_CSUM))) rc = -EINVAL;
    for (size_t i = 0; i < sizeof same / sizeof *same && !rc; i++)
        if (memcmp(c + same[i].off, fs->sb + same[i].off, same[i].len)) rc = -EINVAL;
    if (!rc && (((get_le32(c + SB_INCOMPAT) ^ fs->incompat) & ~EI_RECOVER) || ((get_le32(c + SB_ROCOMPAT) ^ fs->rocompat) & ~ER_ORPHAN_PRESENT))) rc = -EINVAL;
    kmfree(c);
    return rc;
}

int e4_probe(blk_dev *d, char *buf, size_t cap)
{
    uint8_t *sb = kmalloc(1024);
    if (!sb) return -ENOMEM;
    int rc = d->sectors < 8 ? -ENOENT : blk_read(d, 2, 2, sb);
    if (!rc && (get_le16(sb + 0x38) != E4_MAGIC || get_le32(sb + 0x18) > 6 || (get_le32(sb + SB_INCOMPAT) & EI_JOURNAL_DEV))) rc = -ENOENT;
    if (!rc) {
        char label[17], uu[40];
        memcpy(label, sb + 0x78, 16);
        label[16] = 0;
        const uint8_t *u = sb + 0x68;
        ksnprintf(uu, sizeof uu, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        ksnprintf(buf, cap, "%s%s%s%sUUID=\"%s\" BLOCK_SIZE=\"%u\" TYPE=\"%s\"", label[0] ? "LABEL=\"" : "", label,
                  label[0] ? "\"" : "", label[0] ? " " : "", uu, 1024u << get_le32(sb + 0x18), kind_of(sb));
    }
    kmfree(sb);
    return rc;
}

/* ------------------------------------------------------- block groups */
static int is_pow(uint32_t g, uint32_t b) { while (g > 1 && g % b == 0) g /= b; return g == 1; }
int e4_hassuper(struct e4_fs *fs, uint32_t g)
{
    if (!g) return 1;
    if (fs->compat & EC_SPARSE2) return g == get_le32(fs->sb + 0x24C) || g == get_le32(fs->sb + 0x250);
    if (g == 1 || !(fs->rocompat & ER_SPARSE)) return 1;
    return is_pow(g, 3) || is_pow(g, 5) || is_pow(g, 7);
}
/* the block that holds descriptor block i */
static uint64_t gdt_block(struct e4_fs *fs, uint32_t i)
{
    if (i < fs->firstmeta) return fs->first + 1 + i;
    uint32_t g = i * fs->dpb;
    return e4_gfirst(fs, g) + (e4_hassuper(fs, g) ? 1 : 0);
}
uint16_t e4_gdcsum(struct e4_fs *fs, uint32_t g, const uint8_t *d)
{
    uint8_t lg[4], z[2] = { 0, 0 };
    put_le32(lg, g);
    if (fs->csum) {
        uint32_t c = e4_crc(e4_crc(fs->seed, lg, 4), d, 0x1E);
        c = e4_crc(c, z, 2);
        if (fs->descsize > 32) c = e4_crc(c, d + 32, fs->descsize - 32);
        return (uint16_t)c;
    }
    uint16_t c = crc16(crc16(crc16(0xffff, fs->sb + 0x68, 16), lg, 4), d, 0x1E);
    if ((fs->incompat & EI_64BIT) && fs->descsize > 32) c = crc16(c, d + 32, fs->descsize - 32);
    return c;
}
uint8_t *e4_gd(struct e4_fs *fs, uint32_t g, struct e4_page **pg, int *rc)
{
    *rc = bc_get(fs, gdt_block(fs, g / fs->dpb), pg);
    return *rc ? 0 : (*pg)->d + (g % fs->dpb) * fs->descsize;
}
static int groups_load(struct e4_fs *fs)
{
    if (!fs->g && !(fs->g = kzalloc(fs->ngroups * sizeof *fs->g))) return -ENOMEM;
    uint32_t bad = 0;
    uint64_t itb = fs->ipg / fs->ipb, sum = 0;
    for (uint32_t g = 0; g < fs->ngroups; g++) {
        struct e4_page *p;
        int rc;
        if (g % fs->dpb == 0) ec_ra(fs, 256, gdt_block(fs, g / fs->dpb) + (g / fs->dpb < fs->firstmeta ? fs->gdtblocks - g / fs->dpb : 1));
        const uint8_t *d = e4_gd(fs, g, &p, &rc);
        if (rc) return rc;
        struct e4_grp *q = &fs->g[g];
        int hi = fs->descsize >= 64;
        q->bb = get_le32(d) | (hi ? (uint64_t)get_le32(d + 0x20) << 32 : 0);
        q->ib = get_le32(d + 4) | (hi ? (uint64_t)get_le32(d + 0x24) << 32 : 0);
        q->it = get_le32(d + 8) | (hi ? (uint64_t)get_le32(d + 0x28) << 32 : 0);
        q->free = get_le16(d + 0x0C) | (hi ? (uint32_t)get_le16(d + 0x2C) << 16 : 0);
        q->ifree = get_le16(d + 0x0E) | (hi ? (uint32_t)get_le16(d + 0x2E) << 16 : 0);
        q->dirs = get_le16(d + 0x10) | (hi ? (uint32_t)get_le16(d + 0x30) << 16 : 0);
        q->unused = fs->gdcsum ? get_le16(d + 0x1C) | (hi ? (uint32_t)get_le16(d + 0x32) << 16 : 0) : 0;
        q->flags = fs->gdcsum ? get_le16(d + 0x12) : 0;
        q->big = q->free;
        sum += q->free;
        if (q->bb >= fs->blocks || q->ib >= fs->blocks || q->it >= fs->blocks || q->it + itb > fs->blocks || !q->it || q->unused > fs->ipg ||
            q->ifree > fs->ipg || q->free > fs->bpg || (fs->gdcsum && get_le16(d + 0x1E) != e4_gdcsum(fs, g, d))) {
            if (!bad++) klog(KLOG_WARN, "ext4: %s: the description of block group %u is damaged", fs->dev->name, g);
        }
    }
    if (bad) {
        if (bad > 1) klog(KLOG_WARN, "ext4: %s: %u damaged group descriptions in all", fs->dev->name, bad);
        return -EUCLEAN;
    }
    fs->free = sum;                                   /* the groups are right, the super block's sum may be old */
    uint32_t isum = 0;
    for (uint32_t g = 0; g < fs->ngroups; g++) isum += fs->g[g].ifree;
    fs->ifree = isum;
    return 0;
}

/* ------------------------------------------------------------- inodes */
int e4_iplace(struct e4_fs *fs, uint32_t ino, uint64_t *blk, uint32_t *off)
{
    if (!ino || ino > fs->inodes) return -EIO;
    uint32_t g = (ino - 1) / fs->ipg, i = (ino - 1) % fs->ipg;
    *blk = fs->g[g].it + i / fs->ipb;
    *off = i % fs->ipb * fs->isize;
    return 0;
}
void e4_iseed(struct e4_fs *fs, struct e4_ino *ip)
{
    uint8_t b[4];
    put_le32(b, ip->ino);
    ip->iseed = e4_crc(e4_crc(fs->seed, b, 4), ip->raw + I_GEN, 4);
}
static uint32_t icsum(struct e4_fs *fs, struct e4_ino *ip, const uint8_t *r)
{
    static const uint8_t z[2];
    uint32_t c = e4_crc(ip->iseed, r, I_CSUMLO);
    c = e4_crc(c, z, 2);
    c = e4_crc(c, r + I_CSUMLO + 2, 128 - I_CSUMLO - 2);
    if (fs->isize > 128) {
        c = e4_crc(c, r + 128, 2);
        if (get_le16(r + I_EXTRA) >= 4) { c = e4_crc(c, z, 2); c = e4_crc(c, r + 132, fs->isize - 132); }
        else c = e4_crc(c, r + 130, fs->isize - 130);
    }
    return c;
}
void e4_icsum(struct e4_fs *fs, struct e4_ino *ip, uint8_t *r)
{
    if (!fs->csum) return;
    uint32_t c = icsum(fs, ip, r);
    put_le16(r + I_CSUMLO, (uint16_t)c);
    if (fs->isize > 128 && get_le16(r + I_EXTRA) >= 4) put_le16(r + I_CSUMHI, (uint16_t)(c >> 16));
}
static int icsum_ok(struct e4_fs *fs, struct e4_ino *ip)
{
    uint32_t c = icsum(fs, ip, ip->raw);
    if (get_le16(ip->raw + I_CSUMLO) != (uint16_t)c) return 0;
    return !(fs->isize > 128 && get_le16(ip->raw + I_EXTRA) >= 4) || get_le16(ip->raw + I_CSUMHI) == (uint16_t)(c >> 16);
}

static void lru_del(struct e4_fs *fs, struct e4_ino *ip)
{
    if (ip->lprev) ip->lprev->lnext = ip->lnext; else fs->lru_head = ip->lnext;
    if (ip->lnext) ip->lnext->lprev = ip->lprev; else fs->lru_tail = ip->lprev;
}
static void lru_add(struct e4_fs *fs, struct e4_ino *ip)
{
    ip->lprev = 0; ip->lnext = fs->lru_head;
    if (fs->lru_head) fs->lru_head->lprev = ip; else fs->lru_tail = ip;
    fs->lru_head = ip;
}
void e4_idrop(struct e4_fs *fs, struct e4_ino *ip)
{
    struct e4_ino **pp = &fs->ih[ip->ino % KARRAY_SIZE(fs->ih)];
    while (*pp != ip) pp = &(*pp)->hnext;
    *pp = ip->hnext;
    lru_del(fs, ip);
    fs->ninodes--;
    if (ip->we > ip->wb) e4_windrop(fs, ip);
    kmfree(ip->raw); kmfree(ip->ex); kmfree(ip->tb); kmfree(ip->tn);
    kmfree(ip);
}
static struct e4_ino *ifind(struct e4_fs *fs, uint32_t ino)
{
    struct e4_ino *ip = fs->ih[ino % KARRAY_SIZE(fs->ih)];
    while (ip && ip->ino != ino) ip = ip->hnext;
    if (ip && ip != fs->lru_head) { lru_del(fs, ip); lru_add(fs, ip); }
    return ip;
}
/* room for one more: the oldest that nobody holds (the last 64 used stay: the running operation has pointers to some) */
static struct e4_ino *inew(struct e4_fs *fs, uint32_t ino)
{
    if (fs->ninodes >= 8192) {
        uint32_t k = 0;
        for (struct e4_ino *ip = fs->lru_tail, *pv; ip && k < 256 && fs->ninodes > 64; ip = pv, k++) {
            pv = ip->lprev;
            if (!ip->dirty && !ip->opens && !ip->orphan) e4_idrop(fs, ip);
        }
    }
    struct e4_ino *ip = kzalloc(sizeof *ip);
    if (!ip || !(ip->raw = kzalloc(fs->isize))) { kmfree(ip); return 0; }
    ip->ino = ino;
    ip->exlo = ~0u;
    ip->hnext = fs->ih[ino % KARRAY_SIZE(fs->ih)];
    fs->ih[ino % KARRAY_SIZE(fs->ih)] = ip;
    lru_add(fs, ip);
    fs->ninodes++;
    return ip;
}
struct e4_ino *e4_inew(struct e4_fs *fs, uint32_t ino)
{
    struct e4_ino *ip = ifind(fs, ino);
    if (!ip) return inew(fs, ino);
    if (ip->we > ip->wb) e4_windrop(fs, ip);
    ip->nex = ip->ntb = ip->ntn = 0;
    ip->loaded = ip->compact = 0;
    ip->dirty &= 1;                                   /* still on fs->dil, but it has no extents to write any more */
    ip->ra_win = 0; ip->advice = 0;
    return ip;
}
int e4_iget(struct e4_fs *fs, uint64_t ino64, struct e4_ino **out)
{
    if (!ino64 || ino64 > fs->inodes) return -EIO;
    uint32_t ino = (uint32_t)ino64;
    struct e4_ino *ip = ifind(fs, ino);
    if (ip) { *out = ip; return 0; }
    uint64_t blk;
    uint32_t off;
    struct e4_page *p;
    int rc = e4_iplace(fs, ino, &blk, &off);
    if (!rc) rc = bc_get(fs, blk, &p);
    if (rc) return rc;
    const uint8_t *src = p->d + off;
    if (!(ip = inew(fs, ino))) return -ENOMEM;
    memcpy(ip->raw, src, fs->isize);
    e4_iseed(fs, ip);
    if (fs->csum && !icsum_ok(fs, ip)) {
        klog(KLOG_ERR, "ext4: %s: inode %u is damaged (wrong checksum)", fs->dev->name, ino);
        e4_idrop(fs, ip);
        return -EUCLEAN;
    }
    if (fs->isize > 128 && get_le16(ip->raw + I_EXTRA) > fs->isize - 128) { e4_idrop(fs, ip); return -EUCLEAN; }
    *out = ip;
    return 0;
}

/* --------------------------------------------------------- block maps */
static int ex_push(struct e4_ino *ip, uint32_t lb, uint64_t pb, uint32_t len, int unw)
{
    if (ip->nex) {
        struct e4_ext *e = &ip->ex[ip->nex - 1];
        if (e->lb + e->len > lb) return -EUCLEAN;
        if (!unw && !e->unw && e->lb + e->len == lb && e->pb + e->len == pb && e->len + len <= E4_MAXLEN) { e->len += len; return 0; }
    }
    if (ip->nex == ip->capex) {
        uint32_t c = ip->capex ? ip->capex * 2 : 4;
        struct e4_ext *a = krealloc(ip->ex, c * sizeof *a);
        if (!a) return -ENOMEM;
        ip->ex = a; ip->capex = c;
    }
    struct e4_ext *e = &ip->ex[ip->nex++];
    e->lb = lb; e->pb = pb; e->len = len; e->unw = (uint8_t)unw;
    return 0;
}
static int push64(uint64_t **v, uint32_t *n, uint32_t *cap, uint64_t x)
{
    if (*n == *cap) {
        uint32_t c = *cap ? *cap * 2 : 4;
        uint64_t *a = krealloc(*v, c * sizeof *a);
        if (!a) return -ENOMEM;
        *v = a; *cap = c;
    }
    (*v)[(*n)++] = x;
    return 0;
}
static int tree_walk(struct e4_fs *fs, struct e4_ino *ip, const uint8_t *h, uint32_t room, int depth)
{
    uint32_t n = get_le16(h + 2);
    int rc = 0;
    if (get_le16(h) != E4_EXT_MAGIC || n > get_le16(h + 4) || 12 + n * 12 > room || get_le16(h + 6) != depth) return -EUCLEAN;
    if (!depth) {
        for (uint32_t i = 0; i < n && !rc; i++) {
            const uint8_t *e = h + 12 + i * 12;
            uint32_t len = get_le16(e + 4), unw = len > E4_MAXLEN;
            uint64_t pb = get_le32(e + 8) | (uint64_t)get_le16(e + 6) << 32;
            if (unw) len -= E4_MAXLEN;
            if (!len || !pb || pb + len > fs->blocks || (uint64_t)get_le32(e) + len > 0xffffffffull) return -EUCLEAN;
            rc = ex_push(ip, get_le32(e), pb, len, (int)unw);
        }
        return rc;
    }
    for (uint32_t i = 0; i < n && !rc; i++) {
        const uint8_t *e = h + 12 + i * 12;
        uint64_t pb = get_le32(e + 4) | (uint64_t)get_le16(e + 8) << 32;
        if (!pb || pb >= fs->blocks) return -EUCLEAN;
        struct e4_page *p;
        if ((rc = bc_get(fs, pb, &p))) return rc;
        if (fs->csum && !(p->flags & EP_OK)) {
            uint32_t t = 12 + get_le16(p->d + 4) * 12u;
            if (t + 4 > fs->bs || get_le32(p->d + t) != e4_crc(ip->iseed, p->d, t)) return -EUCLEAN;
            p->flags |= EP_OK;
        }
        rc = push64(depth == 1 ? &ip->tb : &ip->tn, depth == 1 ? &ip->ntb : &ip->ntn, depth == 1 ? &ip->captb : &ip->captn, pb);
        if (!rc) rc = tree_walk(fs, ip, p->d, fs->bs, depth - 1);
    }
    return rc;
}
/* ext2/ext3: block pb holds the numbers of 2^shift blocks each from lb on (level 0: the block itself is data) */
static int ind_walk(struct e4_fs *fs, struct e4_ino *ip, uint32_t pb, uint64_t *lb, int level, uint64_t end)
{
    uint32_t per = fs->bs / 4;
    uint64_t span = 1;
    for (int i = 0; i < level; i++) span *= per;
    if (!pb || *lb >= end) { *lb += span; return 0; }
    if (pb >= fs->blocks) return -EUCLEAN;
    if (!level) { int rc = ex_push(ip, (uint32_t)*lb, pb, 1, 0); (*lb)++; return rc; }
    struct e4_page *p;
    int rc = bc_get(fs, pb, &p);
    if (!rc) rc = push64(&ip->tb, &ip->ntb, &ip->captb, pb);
    for (uint32_t i = 0; i < per && !rc && *lb < end; i++) rc = ind_walk(fs, ip, get_le32(p->d + i * 4), lb, level - 1, end);
    return rc;
}
/* blocks hang off this inode? (not: inline data, a short symlink, a device) */
static int has_map(struct e4_ino *ip)
{
    uint32_t m = e4_mode(ip) & S_IFMT, f = e4_iflags(ip);
    if (f & EF_INLINE) return 0;
    if (f & EF_EXTENTS) return 1;
    if (m == S_IFLNK) return e4_size(ip) >= 60;
    return m == S_IFREG || m == S_IFDIR || (!m && ip->ino < 11);
}
int e4_iload(struct e4_fs *fs, struct e4_ino *ip)
{
    if (ip->loaded) return 0;
    ip->nex = ip->ntb = ip->ntn = 0;
    ip->compact = 0;
    int rc = 0;
    if (has_map(ip)) {
        const uint8_t *b = ip->raw + I_BLOCK;
        if (e4_iflags(ip) & EF_EXTENTS) {
            uint32_t d = get_le16(b + 6);
            rc = d > 5 ? -EUCLEAN : tree_walk(fs, ip, b, 60, (int)d);
        } else {
            uint64_t lb = 0, end = (e4_size(ip) + fs->bs - 1) >> fs->blog;
            for (int i = 0; i < 12 && !rc; i++) rc = ind_walk(fs, ip, get_le32(b + i * 4), &lb, 0, end);
            for (int i = 0; i < 3 && !rc; i++) rc = ind_walk(fs, ip, get_le32(b + 48 + i * 4), &lb, i + 1, end);
        }
    }
    if (rc) {
        if (rc == -EUCLEAN) klog(KLOG_ERR, "ext4: %s: the block map of inode %u is damaged", fs->dev->name, ip->ino);
        ip->nex = 0;
        return rc;
    }
    ip->loaded = 1;
    return 0;
}
uint32_t e4_exfind(struct e4_ino *ip, uint64_t lb)
{
    uint32_t lo = 0, hi = ip->nex;
    while (lo < hi) {                       /* the first extent that ends after lb */
        uint32_t mid = (lo + hi) / 2;
        if ((uint64_t)ip->ex[mid].lb + ip->ex[mid].len <= lb) lo = mid + 1; else hi = mid;
    }
    return lo;
}
uint64_t e4_bmap(struct e4_ino *ip, uint64_t lb, uint64_t *run, int *unw)
{
    uint32_t i = e4_exfind(ip, lb);
    if (unw) *unw = 0;
    if (i < ip->nex && ip->ex[i].lb <= lb) {
        struct e4_ext *e = &ip->ex[i];
        if (run) *run = e->lb + (uint64_t)e->len - lb;
        if (unw) *unw = e->unw;
        return e->pb + (lb - e->lb);
    }
    if (run) *run = i < ip->nex ? ip->ex[i].lb - lb : ~0ull >> 16;
    return E4_NOBLK;
}

/* -------------------------------------------------------- inline data */
/* value of the attribute system.data in the inode's own space (kernel: fs/ext4/inline.c): 60 bytes in i_block, the rest there */
int e4_inline(struct e4_fs *fs, struct e4_ino *ip, uint8_t **buf, uint32_t *len)
{
    const uint8_t *r = ip->raw, *v = 0;
    uint32_t vl = 0;
    if (fs->isize > 128) {
        uint32_t h = 128 + get_le16(r + I_EXTRA);
        if (h + 8 <= fs->isize && get_le32(r + h) == 0xEA020000u)
            for (uint32_t p = h + 4; p + 16 <= fs->isize && get_le32(r + p);) {
                uint32_t nl = r[p], off = get_le16(r + p + 2), sz = get_le32(r + p + 8);
                if (p + 16 + nl > fs->isize) break;
                if (r[p + 1] == 7 && nl == 4 && !memcmp(r + p + 16, "data", 4)) {
                    if (h + 4 + off > fs->isize || sz > fs->isize - (h + 4 + off)) return -EUCLEAN;
                    v = r + h + 4 + off; vl = sz;
                    break;
                }
                p += (16 + nl + 3) & ~3u;
            }
    }
    uint8_t *b = kmalloc(60 + vl);
    if (!b) return -ENOMEM;
    memcpy(b, r + I_BLOCK, 60);
    if (vl) memcpy(b + 60, v, vl);
    *buf = b;
    *len = 60 + vl;
    return 0;
}

/* --------------------------------------------------------- file read */
#define RA_MAX 256
/* want blocks from lb of the file (at pb, run blocks there) are read next: how far to read ahead (xfs.c: ra_hint) */
static void ra_hint(struct e4_fs *fs, struct e4_ino *ip, uint64_t lb, uint64_t pb, uint64_t run, uint32_t want)
{
    uint64_t prev, eof = ((e4_size(ip) + fs->bs - 1) >> fs->blog) - lb;
    if (run > eof) run = eof;
    while (want && run && bc_has(fs, pb)) { want--; lb++; pb++; run--; }       /* what counts is the first one missing */
    if (!want || !run) {
        if (run && ip->ra_win >= RA_MAX && ip->advice != E4_ADV_RANDOM) ec_next(fs, pb, pb + run);
        return;
    }
    int seq = !lb || ((prev = e4_bmap(ip, lb - 1, 0, 0)) != E4_NOBLK && bc_has(fs, prev));
    uint32_t near = ec_near(fs);
    if (ip->advice == E4_ADV_RANDOM) ip->ra_win = 4;
    else if (!seq || !ip->ra_win || !lb) ip->ra_win = ip->advice == E4_ADV_SEQ ? RA_MAX / 2 : near + (want > near ? want : near);
    else if (ip->ra_win < RA_MAX) ip->ra_win *= 2;
    if (run < near && ip->advice != E4_ADV_RANDOM) run = near;
    ec_ra(fs, ip->ra_win, pb + run);
}
int e4_advise(struct e4_fs *fs, uint64_t ino, int advice)
{
    struct e4_ino *ip;
    if (advice < E4_ADV_NORMAL || advice > E4_ADV_SEQ) return -EINVAL;
    e4_oplock(fs);
    ec_try(fs, -1);
    int rc = e4_iget(fs, ino, &ip);
    if (!rc) { ip->advice = (uint8_t)advice; ip->ra_win = 0; }
    e4_opunlock(fs);
    return rc;
}

static ssize_t iread(struct e4_fs *fs, struct e4_ino *ip, uint8_t *o, size_t n, uint64_t off)
{
    uint64_t size = e4_size(ip);
    if (off >= size) return 0;
    if (n > size - off) n = (size_t)(size - off);
    if (e4_iflags(ip) & EF_ENCRYPT) return -EACCES;
    if (e4_iflags(ip) & EF_INLINE) {
        uint8_t *b;
        uint32_t l;
        int rc = e4_inline(fs, ip, &b, &l);
        if (rc) return rc;
        memset(o, 0, n);
        if (off < l) memcpy(o, b + off, n < l - off ? n : (size_t)(l - off));
        kmfree(b);
        return (ssize_t)n;
    }
    int rc = e4_iload(fs, ip);
    if (rc) return rc;
    size_t left = n;
    while (left) {
        uint64_t lb = off >> fs->blog, run;
        uint32_t bo = (uint32_t)(off & (fs->bs - 1));
        int unw;
        uint64_t pb = e4_bmap(ip, lb, &run, &unw), bytes = (run << fs->blog) - bo;
        size_t k = bytes < left ? (size_t)bytes : left;
        if (pb == E4_NOBLK || unw) memset(o, 0, k);
        else if (!bo && k >= fs->bs) {
            k &= ~(size_t)(fs->bs - 1);
            if (k > (1u << 20)) k = 1u << 20;
            uint32_t nb = (uint32_t)(k >> fs->blog);
            ra_hint(fs, ip, lb, pb, run, nb);
            if ((rc = bc_rd(fs, pb, nb, o))) return rc;
        } else {
            struct e4_page *p;
            if (k > fs->bs - bo) k = fs->bs - bo;
            ra_hint(fs, ip, lb, pb, run, 1);
            if ((rc = bc_get(fs, pb, &p))) return rc;
            memcpy(o, p->d + bo, k);
        }
        o += k; off += k; left -= k;
    }
    return (ssize_t)n;
}

/* ------------------------------------------------------- the VFS reads */
static int64_t itime(struct e4_fs *fs, const uint8_t *r, int off, int xoff)
{
    int64_t t = (int32_t)get_le32(r + off);
    if (fs->isize > 128 && get_le16(r + I_EXTRA) + 128 >= xoff + 4) t += (int64_t)(get_le32(r + xoff) & 3) << 32;
    return t;
}
static int mode_dt(uint32_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFDIR: return VFS_DT_DIR;
    case S_IFLNK: return VFS_DT_LNK;
    case S_IFCHR: return VFS_DT_CHR;
    case S_IFBLK: return VFS_DT_BLK;
    case S_IFIFO: return VFS_DT_FIFO;
    case S_IFSOCK: return 12;
    default: return VFS_DT_REG;
    }
}

int er_lookup(struct e4_fs *fs, uint64_t dir, const char *name, size_t l, uint64_t *ino)
{
    struct e4_ino *dp;
    uint32_t i;
    int rc = e4_iget(fs, dir, &dp);
    if (rc) return rc;
    if (!S_ISDIR(e4_mode(dp))) return -ENOTDIR;
    if (l == 1 && name[0] == '.') { *ino = dir; return 0; }
    if (l > 255) return -ENAMETOOLONG;
    if ((rc = e4_dlookup(fs, dp, name, l, &i, 0))) return rc;
    *ino = i;
    return 0;
}
int er_getattr(struct e4_fs *fs, uint64_t ino, struct vfs_stat *st)
{
    struct e4_ino *ip;
    int rc = e4_iget(fs, ino, &ip);
    if (rc) return rc;
    const uint8_t *r = ip->raw;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->mode = e4_mode(ip);
    st->nlink = get_le16(r + I_LINKS);
    st->uid = get_le16(r + I_UID) | (uint32_t)get_le16(r + I_UIDHI) << 16;
    st->gid = get_le16(r + I_GID) | (uint32_t)get_le16(r + I_GIDHI) << 16;
    st->size = e4_size(ip);
    st->atime = itime(fs, r, I_ATIME, I_ATIMEX);
    st->mtime = itime(fs, r, I_MTIME, I_MTIMEX);
    st->ctime = itime(fs, r, I_CTIME, I_CTIMEX);
    st->blksize = fs->bs;
    st->blocks = get_le32(r + I_BLOCKS) | (uint64_t)get_le16(r + I_BLKHI) << 32;
    if (e4_iflags(ip) & EF_HUGE) st->blocks *= fs->spb;
    if (S_ISCHR(st->mode) || S_ISBLK(st->mode)) {
        uint32_t a = get_le32(r + I_BLOCK), b = get_le32(r + I_BLOCK + 4);
        st->rdev = a ? a & 0xffff : ((b >> 8) & 0xfff) << 8 | (b & 0xff) | ((b >> 12) & 0xfff00);
    }
    return 0;
}
ssize_t er_read(struct e4_fs *fs, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    struct e4_ino *ip;
    int rc = e4_iget(fs, ino, &ip);
    if (rc) return rc;
    if (S_ISDIR(e4_mode(ip))) return -EISDIR;
    return iread(fs, ip, buf, n, off);
}
int er_readdir(struct e4_fs *fs, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{
    struct e4_ino *dp;
    int rc = e4_iget(fs, dir, &dp);
    if (rc) return rc;
    if (!S_ISDIR(e4_mode(dp))) return -ENOTDIR;
    struct e4_dent e;
    rc = e4_dnext(fs, dp, cookie, &e, out->name);
    if (rc > 0) {
        static const uint8_t dt[8] = { 0, VFS_DT_REG, VFS_DT_DIR, VFS_DT_CHR, VFS_DT_BLK, VFS_DT_FIFO, 12, VFS_DT_LNK };
        out->ino = e.ino;
        out->type = e.ft < 8 ? dt[e.ft] : 0;
        if (!out->type) {
            struct e4_ino *ip;
            int r2 = e4_iget(fs, e.ino, &ip);
            if (r2 == -EAGAIN) return r2;
            out->type = r2 ? VFS_DT_UNKNOWN : (uint8_t)mode_dt(e4_mode(ip));
        }
    }
    return rc;
}
ssize_t er_readlink(struct e4_fs *fs, uint64_t ino, char *buf, size_t cap)
{
    struct e4_ino *ip;
    int rc = e4_iget(fs, ino, &ip);
    if (rc) return rc;
    if (!S_ISLNK(e4_mode(ip))) return -EINVAL;
    uint64_t size = e4_size(ip);
    if (size > 4096) return -EIO;
    if (size > cap) size = cap;
    if (!has_map(ip) && !(e4_iflags(ip) & EF_INLINE)) {
        if (size > 60) return -EIO;
        memcpy(buf, ip->raw + I_BLOCK, size);
        return (ssize_t)size;
    }
    return iread(fs, ip, (uint8_t *)buf, size, 0);
}
int er_statfs(struct e4_fs *fs, struct vfs_statfs *o)
{
    memset(o, 0, sizeof *o);
    o->bsize = fs->bs;
    o->blocks = fs->blocks - fs->overhead;
    o->bfree = fs->free << fs->clog;
    o->bavail = o->bfree > fs->rsv ? o->bfree - fs->rsv : 0;
    o->files = fs->inodes;
    o->ffree = fs->ifree;
    strlcpy(o->fstype, "ext4", sizeof o->fstype);
    return 0;
}
int er_bmap(struct e4_fs *fs, uint64_t ino, uint64_t off, uint64_t *lba, uint64_t *bytes)
{
    struct e4_ino *ip;
    int rc = e4_iget(fs, ino, &ip);
    if (rc) return rc;
    if (!has_map(ip)) return -EINVAL;
    if ((rc = e4_iload(fs, ip))) return rc;
    uint64_t run, pb = e4_bmap(ip, off >> fs->blog, &run, 0), bo = off & (fs->bs - 1);
    if (pb == E4_NOBLK) return -ENXIO;
    *lba = pb * fs->spb + (bo >> 9);
    *bytes = (run << fs->blog) - bo;
    return 0;
}

/* -------------------------------------------------------------- mount */
struct e4_fs *e4_live[8];
static void live_set(struct e4_fs *fs, int on)
{
    for (int i = 0; i < 8; i++)
        if (on ? !e4_live[i] : e4_live[i] == fs) { e4_live[i] = on ? fs : 0; return; }
}
static void inodes_free(struct e4_fs *fs)
{
    fs->dil = 0;
    fs->ndi = fs->ntree = 0;
    for (struct e4_ino *ip = fs->lru_head; ip; ip = ip->lnext) ip->wb = ip->we = 0;
    while (fs->lru_head) e4_idrop(fs, fs->lru_head);
}
static void fs_free(struct e4_fs *fs)
{
    live_set(fs, 0);
    ec_free(fs);
    inodes_free(fs);
    for (uint32_t g = 0; fs->g && g < fs->ngroups; g++) kmfree(fs->g[g].busy);
    kmfree(fs->g); kmfree(fs->dg); kmfree(fs->orph);
    kmfree(fs);
}
int e4_unmount(struct vfs_mnt *m)
{
    struct e4_fs *fs = E4(m);
    if (ec_quiet(fs)) return -EBUSY;
    ec_close(fs);
    fs_free(fs);
    return 0;
}

static int writable_dev(blk_dev *d) { return !(d->flags & BLK_READONLY) && ((d->flags & BLK_WRITABLE) || (d->parent && (d->parent->flags & BLK_WRITABLE))); }

int e4_mount(struct vfs_mnt *m, blk_dev *dev)
{
    struct e4_fs *fs = kzalloc(sizeof *fs);
    char why[128];
    if (!fs) return -ENOMEM;
    fs->dev = dev;
    fs->m = m;
    int rc = dev->sectors < 8 ? -EINVAL : blk_read(dev, 2, 2, fs->sb);
    if (!rc && (rc = sb_parse(fs, why, sizeof why)) && get_le16(fs->sb + 0x38) == E4_MAGIC)
        klog(KLOG_WARN, "ext4: %s: not mounted: %s", dev->name, why);
    if (!rc && dev->sectors / fs->spb < fs->blocks) {
        klog(KLOG_WARN, "ext4: %s: not mounted: the file system (%llu blocks) is bigger than the drive", dev->name, (unsigned long long)fs->blocks);
        rc = -EINVAL;
    }
    if (rc) { kmfree(fs); return rc; }
    fs->rdonly = (m->flags & VFS_MNT_RDONLY) != 0;
    uint32_t ui = fs->incompat & ~EI_WRITE, ur = fs->rocompat & ~ER_WRITE;
    if (!fs->rdonly && (ui || ur || !(fs->incompat & EI_EXTENTS))) {
        klog(KLOG_NOTICE, "ext4: %s: %s: mounted read-only", dev->name, ui || ur ? "it uses features this driver only reads" : "ext2 and ext3 are only read");
        if (ui || ur) klog(KLOG_INFO, "ext4: %s: features %x %x", dev->name, ui, ur);
        fs->rdonly = 1;
    }
    if (!fs->rdonly && !writable_dev(dev)) {
        klog(KLOG_NOTICE, "ext4: %s: this drive may not be written: mounted read-only", dev->name);
        fs->rdonly = 1;
    }
    if (!(rc = ec_open(fs))) rc = groups_load(fs);
    if (rc == -EUCLEAN && ((fs->incompat & EI_RECOVER) || e4_hidden(fs))) rc = 0;       /* the journal may have the right ones */
    /* asked to read only (the root of a damaged drive: vfs_init), it goes on without what is broken: Recovery and its e2fsck are on that drive */
    int ro = (m->flags & VFS_MNT_RDONLY) != 0;
    if (rc == -EUCLEAN && ro) rc = 0;
    if (!rc && (rc = ec_journal(fs)) && rc != -ENOMEM && ro) {
        klog(KLOG_WARN, "ext4: %s: it is read without its journal: the last seconds before it was cut off may be missing", dev->name);
        rc = 0;
    }
    if (!rc) {                                        /* again, with what the journal brought */
        struct e4_page *p;
        inodes_free(fs);
        if (!(rc = bc_get(fs, 1024 >> fs->blog, &p))) {
            memcpy(fs->sb, p->d + (fs->bs > 1024 ? 1024 : 0), 1024);
            if ((rc = sb_parse(fs, why, sizeof why))) klog(KLOG_WARN, "ext4: %s: not mounted: %s", dev->name, why);
            else if (fs->sbbad && (rc = sb_torn(fs)))
                klog(KLOG_WARN, "ext4: %s: not mounted: its super block is damaged (wrong checksum); e2fsck can repair it from a copy", dev->name);
            else if (fs->sbbad) klog(KLOG_NOTICE, "ext4: %s: its super block was half written when the power went; its copy agrees with it", dev->name);
        }
        if (!rc && (rc = groups_load(fs)) == -EUCLEAN && ro) rc = 0;
    }
    struct e4_ino *rip;
    if (!rc && !(rc = e4_iget(fs, 2, &rip)) && !S_ISDIR(e4_mode(rip))) rc = -EUCLEAN;
    if (rc) {
        klog(KLOG_WARN, "ext4: %s: not mounted: %s", dev->name, kstrerror(rc));
        fs_free(fs);
        return rc;
    }
    /* what the file system itself takes (statfs), as Linux counts it */
    fs->overhead = get_le32(fs->sb + 0x248);
    if (!fs->overhead)
        for (uint32_t g = 0; g < fs->ngroups; g++) {
            fs->overhead += 2 + fs->ipg / fs->ipb;
            if (e4_hassuper(fs, g)) fs->overhead += 1 + fs->gdtblocks + fs->resgdt;
        }
    else fs->overhead <<= fs->clog;
    if (fs->overhead >= fs->blocks) fs->overhead = 0;
    fs->rsv = fs->blocks / 64 < 1024 ? fs->blocks / 64 : 1024;
    fs->gen = (uint32_t)clock_us() * 2654435761u;
    if (!fs->rdonly && (get_le16(fs->sb + SB_STATE) & 2))
        klog(KLOG_WARN, "ext4: %s: it is marked as having errors; e2fsck should look at it", dev->name);
    m->ops = &e4_fsops;
    m->fs = fs;
    m->root = 2;
    if (!fs->rdonly && !(fs->dg = kmalloc(fs->ngroups * sizeof *fs->dg))) rc = -ENOMEM;
    if (!rc && !fs->rdonly) rc = ec_start(fs);
    if (rc) { klog(KLOG_WARN, "ext4: %s: not mounted: %s", dev->name, kstrerror(rc)); fs_free(fs); return rc; }
    if (fs->rdonly) m->flags |= VFS_MNT_RDONLY;
    live_set(fs, 1);
    ec_live(fs);
    if (!fs->rdonly && (rc = e4_orphans(fs)))
        klog(KLOG_WARN, "ext4: %s: files deleted while open could not be cleaned up: %s", dev->name, kstrerror(rc));
    klog(KLOG_INFO, "ext4: mounted /dev/%s: %s, %llu MiB, %llu MiB free (%s)", dev->name, kind_of(fs->sb),
         (unsigned long long)(fs->blocks << fs->blog >> 20), (unsigned long long)(fs->free << fs->clog << fs->blog >> 20), fs->rdonly ? "read-only" : "writable");
    return 0;
}
