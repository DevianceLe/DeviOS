/* vfat.c -- FAT12, FAT16 and FAT32 with long names, read-only (USB sticks,
 * automounted at /media/<name> by vfs_automount).
 *
 * A node is named by the byte offset of its 32-byte short directory entry
 * in the volume (a multiple of 32); the root directory is node 1.  Every
 * getattr/read re-reads that entry, so nothing about a file is cached but
 * the FAT window and the last cluster reached in each open walk.
 * Names: the long name when the entry has one (UTF-16 to UTF-8), else the
 * 8.3 name with the NT lower-case bits applied, like Linux's
 * shortname=mixed.  Lookups ignore ASCII case.  Writes give -EROFS.
 *
 * the module `vfat` (kernel/mod/vfat.ko,
 * package mod-vfat).  It registers the file system with vfs.c (drvmod.h);
 * vfs.c loads it the first time a removable disk or `mount -t vfat` needs
 * it.  Each mount holds the module (no unload under it).  `modreload vfat`
 * unmounts its volumes and mounts them again in the new version (state:
 * their sources, targets and flags); it is refused while a file on one of
 * them is open (the busy hook). */
#include "disk_int.h"
#include "debug.h"
#include "task.h"

#define ROOT_INO 1
#define FAT12 12
#define FAT16 16
#define FAT32 32

struct vfat {
    blk_dev *dev;
    int type;
    uint32_t spc, bpc;                 /* sectors and bytes per cluster */
    uint32_t fat_lba, fat_secs, nfats;
    uint32_t root_lba, root_ents;      /* FAT12/16 fixed root */
    uint32_t root_clus;                /* FAT32 */
    uint32_t data_lba, nclus;
    uint32_t free_hint;
    /* the FAT window: 8 sectors */
    uint32_t win_lba;
    uint8_t  win[4096];
    /* the last cluster walk: (first cluster, index) -> cluster */
    uint32_t walk_first, walk_idx, walk_clus;
    uint8_t  sec[512];
    /* the last directory sector read (entries are read one at a time) */
    uint64_t dsec_lba;
    uint8_t  dsec[512];
};
#define VF(m) ((struct vfat *)(m)->fs)

static int fat_get(struct vfat *v, uint32_t cl, uint32_t *next)
{
    uint64_t off = v->type == FAT12 ? cl + cl / 2 : v->type == FAT16 ? (uint64_t)cl * 2 : (uint64_t)cl * 4;
    uint32_t lba = v->fat_lba + (uint32_t)(off / 512), in = (uint32_t)(off % 512);
    if (!v->win_lba || lba < v->win_lba || lba + 1 >= v->win_lba + 8) {
        uint32_t n = v->fat_lba + v->fat_secs - lba;
        if (n > 8) n = 8;
        if (n < 2) { lba = v->fat_lba + v->fat_secs - 2; in = (uint32_t)(off - (uint64_t)(lba - v->fat_lba) * 512); n = 2; }
        memset(v->win, 0, sizeof v->win);
        int rc = blk_read(v->dev, lba, n, v->win);
        if (rc) { v->win_lba = 0; return rc; }
        v->win_lba = lba;
    }
    const uint8_t *p = v->win + (lba - v->win_lba) * 512 + in;
    uint32_t x;
    if (v->type == FAT12) { x = get_le16(p); x = (cl & 1) ? x >> 4 : x & 0xFFF; if (x >= 0xFF8) x = 0x0FFFFFFF; else if (x == 0xFF7) x = 0x0FFFFFF7; }
    else if (v->type == FAT16) { x = get_le16(p); if (x >= 0xFFF8) x = 0x0FFFFFFF; else if (x == 0xFFF7) x = 0x0FFFFFF7; }
    else x = get_le32(p) & 0x0FFFFFFF;
    *next = x;
    return 0;
}

/* the 32-byte entry at byte offset at, through the one-sector cache */
static int ent_read(struct vfat *v, uint64_t at, uint8_t *e)
{
    uint64_t lba = at / 512;
    if (lba != v->dsec_lba) {
        int rc = blk_read(v->dev, lba, 1, v->dsec);
        if (rc) { v->dsec_lba = ~0ull; return rc; }
        v->dsec_lba = lba;
    }
    memcpy(e, v->dsec + at % 512, 32);
    return 0;
}

static int clus_ok(const struct vfat *v, uint32_t c) { return c >= 2 && c < v->nclus + 2; }
static uint64_t clus_lba(const struct vfat *v, uint32_t c) { return v->data_lba + (uint64_t)(c - 2) * v->spc; }

/* the idx-th cluster of the chain starting at first: 0, -ENOENT past the end */
static int clus_at(struct vfat *v, uint32_t first, uint32_t idx, uint32_t *out)
{
    uint32_t c = first, i = 0;
    if (v->walk_first == first && v->walk_idx <= idx && v->walk_clus) { c = v->walk_clus; i = v->walk_idx; }
    while (i < idx) {
        if (!clus_ok(v, c)) return -EIO;
        uint32_t n;
        int rc = fat_get(v, c, &n);
        if (rc) return rc;
        if (n >= 0x0FFFFFF8) return -ENOENT;
        if (!clus_ok(v, n) || i > v->nclus) return -EIO;
        c = n;
        i++;
    }
    if (!clus_ok(v, c)) return -EIO;
    v->walk_first = first; v->walk_idx = i; v->walk_clus = c;
    *out = c;
    return 0;
}

/* --------------------------------------------------------- directories */
struct dent {
    uint64_t at;                       /* byte offset of the short entry */
    uint8_t  raw[32];
    char     name[VFS_NAME_MAX + 1];
};

static uint32_t ent_first(const struct vfat *v, const uint8_t *e)
{
    uint32_t c = get_le16(e + 26);
    if (v->type == FAT32) c |= (uint32_t)get_le16(e + 20) << 16;
    return c;
}

/* a directory's first cluster (0 for the FAT12/16 fixed root) */
static int dir_first(struct vfat *v, uint64_t dir, uint32_t *first)
{
    if (dir == ROOT_INO) { *first = v->type == FAT32 ? v->root_clus : 0; return 0; }
    uint8_t e[32];
    int rc = ent_read(v, dir, e);
    if (rc) return rc;
    *first = ent_first(v, e);
    if (!*first) *first = v->type == FAT32 ? v->root_clus : 0;   /* ".." of a top directory */
    return 0;
}

/* the byte offset of entry i of the directory starting at first */
static int dir_slot(struct vfat *v, uint32_t first, uint32_t i, uint64_t *at)
{
    uint32_t per = v->bpc / 32;
    if (!first) {
        if (i >= v->root_ents) return -ENOENT;
        *at = (uint64_t)v->root_lba * 512 + (uint64_t)i * 32;
        return 0;
    }
    uint32_t c;
    int rc = clus_at(v, first, i / per, &c);
    if (rc) return rc;
    *at = clus_lba(v, c) * 512 + (uint64_t)(i % per) * 32;
    return 0;
}

static uint8_t sfn_sum(const uint8_t *n)
{
    uint8_t s = 0;
    for (int i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + n[i]);
    return s;
}

static size_t put_utf8(char *o, size_t k, size_t cap, uint32_t c)
{
    if (c >= 0xD800 && c < 0xE000) c = '?';
    if (c < 0x80) { if (k + 1 < cap) o[k++] = (char)c; }
    else if (c < 0x800) { if (k + 2 < cap) { o[k++] = (char)(0xC0 | c >> 6); o[k++] = (char)(0x80 | (c & 0x3F)); } }
    else if (k + 3 < cap) { o[k++] = (char)(0xE0 | c >> 12); o[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); o[k++] = (char)(0x80 | (c & 0x3F)); }
    return k;
}

static void short_name(const uint8_t *e, char *o)
{
    size_t k = 0;
    int lb = e[12] & 0x08, le = e[12] & 0x10;
    for (int i = 0; i < 8 && e[i] != ' '; i++) {
        char c = (char)(i == 0 && e[0] == 0x05 ? 0xE5 : e[i]);
        o[k++] = lb && c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
    }
    if (e[8] != ' ') {
        o[k++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; i++) o[k++] = le && e[i] >= 'A' && e[i] <= 'Z' ? (char)(e[i] + 32) : (char)e[i];
    }
    o[k] = 0;
}

/* the next live entry at or after *cookie (an entry index): 1, 0 at the
 * end, or -errno.  Skips deleted entries, volume labels, "." and "..". */
static int dir_next(struct vfat *v, uint64_t dir, uint64_t *cookie, struct dent *d)
{
    uint16_t lfn[260];
    int lfn_n = -1, lfn_seq = 0;
    uint8_t lfn_sum = 0;
    uint32_t first;
    int rc0 = dir_first(v, dir, &first);
    if (rc0) return rc0;
    for (uint32_t i = (uint32_t)*cookie; i < 0x200000; i++) {
        uint64_t at;
        int rc = dir_slot(v, first, i, &at);
        if (rc == -ENOENT) { *cookie = i; return 0; }
        if (rc) return rc;
        uint8_t e[32];
        if ((rc = ent_read(v, at, e))) return rc;
        if (e[0] == 0) { *cookie = i; return 0; }
        if (e[0] == 0xE5) { lfn_n = -1; continue; }
        if ((e[11] & 0x3F) == 0x0F) {
            int seq = e[0] & 0x1F;
            if (e[0] & 0x40) { lfn_n = seq; lfn_seq = seq; lfn_sum = e[13]; memset(lfn, 0xFF, sizeof lfn); }
            else if (lfn_n < 0 || seq != lfn_seq - 1 || e[13] != lfn_sum) { lfn_n = -1; continue; }
            lfn_seq = seq;
            if (seq < 1 || seq > 20) { lfn_n = -1; continue; }
            static const uint8_t off[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
            for (int k = 0; k < 13; k++) lfn[(seq - 1) * 13 + k] = get_le16(e + off[k]);
            continue;
        }
        if (e[11] & 0x08) { lfn_n = -1; continue; }                       /* volume label */
        if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) { lfn_n = -1; continue; }
        d->at = at;
        memcpy(d->raw, e, 32);
        if (lfn_n > 0 && lfn_seq == 1 && sfn_sum(e) == lfn_sum) {
            size_t k = 0;
            for (int j = 0; j < lfn_n * 13; j++) {
                uint32_t c = lfn[j];
                if (c == 0 || c == 0xFFFF) break;
                if (c >= 0xD800 && c < 0xDC00 && j + 1 < lfn_n * 13 && lfn[j + 1] >= 0xDC00 && lfn[j + 1] < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lfn[j + 1] - 0xDC00);
                    j++;
                    if (k + 4 < sizeof d->name) {
                        d->name[k++] = (char)(0xF0 | c >> 18); d->name[k++] = (char)(0x80 | ((c >> 12) & 0x3F));
                        d->name[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); d->name[k++] = (char)(0x80 | (c & 0x3F));
                    }
                    continue;
                }
                k = put_utf8(d->name, k, sizeof d->name, c);
            }
            d->name[k] = 0;
        } else short_name(e, d->name);
        *cookie = i + 1;
        return 1;
    }
    return 0;
}

static int ci_eq(const char *a, size_t al, const char *b)
{
    size_t bl = strlen(b);
    if (al != bl) return 0;
    for (size_t i = 0; i < al; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------ fsops */
static int is_dir(struct vfat *v, uint64_t ino)
{
    if (ino == ROOT_INO) return 1;
    uint8_t e[32];
    return ent_read(v, ino, e) == 0 && (e[11] & 0x10);
}

static int vf_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint64_t *ino)
{
    struct vfat *v = VF(m);
    if (!is_dir(v, dir)) return -ENOTDIR;
    struct dent *d = kmalloc(sizeof *d);
    if (!d) return -ENOMEM;
    uint64_t c = 0;
    int rc;
    while ((rc = dir_next(v, dir, &c, d)) > 0) {
        char sn[16];
        short_name(d->raw, sn);
        if (ci_eq(name, nl, d->name) || ci_eq(name, nl, sn)) { *ino = d->at; break; }
    }
    kmfree(d);
    return rc > 0 ? 0 : rc ? rc : -ENOENT;
}

static int64_t fat_time(uint16_t date, uint16_t time)
{
    if (!date) return 0;
    int64_t y = 1980 + (date >> 9), mo = (date >> 5) & 15, d = date & 31;
    if (mo < 1 || mo > 12 || d < 1) return 0;
    /* days from 1970-01-01 (the civil-from-days inverse) */
    y -= mo <= 2;
    int64_t era = y / 400, yoe = y - era * 400;
    int64_t doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + (time >> 11) * 3600 + ((time >> 5) & 63) * 60 + (time & 31) * 2;
}

static int vf_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{
    struct vfat *v = VF(m);
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->blksize = v->bpc;
    if (ino == ROOT_INO) { st->mode = S_IFDIR | 0755; st->nlink = 2; return 0; }
    uint8_t e[32];
    int rc = ent_read(v, ino, e);
    if (rc) return rc;
    int dir = (e[11] & 0x10) != 0;
    st->mode = dir ? S_IFDIR | 0755 : S_IFREG | ((e[11] & 1) ? 0444 : 0644);
    st->nlink = dir ? 2 : 1;
    st->size = dir ? 0 : get_le32(e + 28);
    st->mtime = fat_time(get_le16(e + 24), get_le16(e + 22));
    st->ctime = fat_time(get_le16(e + 16), get_le16(e + 14));
    st->atime = fat_time(get_le16(e + 18), 0);
    if (!st->ctime) st->ctime = st->mtime;
    st->blocks = (st->size + v->bpc - 1) / v->bpc * (v->bpc / 512);
    return 0;
}

static ssize_t vf_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    struct vfat *v = VF(m);
    if (ino == ROOT_INO) return -EISDIR;
    uint8_t e[32];
    int rc = ent_read(v, ino, e);
    if (rc) return rc;
    if (e[11] & 0x10) return -EISDIR;
    uint64_t size = get_le32(e + 28);
    if (off >= size) return 0;
    if (n > size - off) n = (size_t)(size - off);
    uint32_t first = ent_first(v, e);
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done;
        uint32_t c;
        if ((rc = clus_at(v, first, (uint32_t)(pos / v->bpc), &c))) return done ? (ssize_t)done : rc;
        /* extend over clusters that follow each other on the disk */
        uint32_t in = (uint32_t)(pos % v->bpc);
        uint64_t run = v->bpc - in;
        uint32_t last = c, idx = (uint32_t)(pos / v->bpc);
        while (run < n - done && run < (1u << 20)) {
            uint32_t nx;
            if (fat_get(v, last, &nx) || nx != last + 1 || !clus_ok(v, nx)) break;
            last = nx; idx++;
            v->walk_first = first; v->walk_idx = idx; v->walk_clus = nx;
            run += v->bpc;
        }
        size_t take = run < n - done ? (size_t)run : n - done;
        if ((rc = blk_pread(v->dev, clus_lba(v, c) * 512 + in, (uint8_t *)buf + done, take)))
            return done ? (ssize_t)done : rc;
        done += take;
        if ((done & ((1u << 20) - 1)) < take) task_yield();
    }
    return (ssize_t)done;
}

static int vf_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{
    struct vfat *v = VF(m);
    if (!is_dir(v, dir)) return -ENOTDIR;
    struct dent *d = kmalloc(sizeof *d);
    if (!d) return -ENOMEM;
    int rc = dir_next(v, dir, cookie, d);
    if (rc > 0) {
        out->ino = d->at;
        out->type = (d->raw[11] & 0x10) ? VFS_DT_DIR : VFS_DT_REG;
        strlcpy(out->name, d->name, sizeof out->name);
    }
    kmfree(d);
    return rc;
}

static int vf_rofs_create(struct vfs_mnt *m, uint64_t d, const char *n, size_t l, uint32_t mo, const char *t, uint64_t *i)
{ (void)m; (void)d; (void)n; (void)l; (void)mo; (void)t; (void)i; return -EROFS; }
static ssize_t vf_rofs_write(struct vfs_mnt *m, uint64_t i, const void *b, size_t n, uint64_t o)
{ (void)m; (void)i; (void)b; (void)n; (void)o; return -EROFS; }
static int vf_rofs_trunc(struct vfs_mnt *m, uint64_t i, uint64_t l) { (void)m; (void)i; (void)l; return -EROFS; }
static int vf_rofs_unlink(struct vfs_mnt *m, uint64_t d, const char *n, size_t l, int r)
{ (void)m; (void)d; (void)n; (void)l; (void)r; return -EROFS; }
static int vf_rofs_rename(struct vfs_mnt *m, uint64_t a, const char *b, size_t c, uint64_t d, const char *e, size_t f)
{ (void)m; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return -EROFS; }
static ssize_t vf_readlink(struct vfs_mnt *m, uint64_t i, char *b, size_t c) { (void)m; (void)i; (void)b; (void)c; return -EINVAL; }
static int vf_rofs_setattr(struct vfs_mnt *m, uint64_t i, int w, uint32_t mo, int64_t t)
{ (void)m; (void)i; (void)w; (void)mo; (void)t; return -EROFS; }

static int vf_statfs(struct vfs_mnt *m, struct vfs_statfs *out)
{
    struct vfat *v = VF(m);
    memset(out, 0, sizeof *out);
    out->bsize = v->bpc;
    out->blocks = v->nclus;
    if (v->free_hint != 0xFFFFFFFF && v->free_hint <= v->nclus) out->bfree = v->free_hint;
    else {
        uint32_t f = 0;
        for (uint32_t c = 2; c < v->nclus + 2; c++) {
            uint32_t x;
            if (fat_get(v, c, &x)) break;
            f += x == 0;
            if ((c & 0xFFFF) == 0) task_yield();
        }
        v->free_hint = f;
        out->bfree = f;
    }
    out->bavail = out->bfree;
    strlcpy(out->fstype, "vfat", sizeof out->fstype);
    return 0;
}

static int vf_unmount(struct vfs_mnt *m) { kmfree(m->fs); return 0; }

static const struct vfs_fsops vfat_ops = {
    vf_lookup, vf_getattr, vf_read, vf_rofs_write, vf_rofs_trunc, vf_readdir, vf_rofs_create, vf_rofs_unlink,
    vf_rofs_rename, vf_readlink, vf_rofs_setattr, 0, vf_statfs, vf_unmount,
};

/* --------------------------------------------------------------- mount */
static int bpb(const uint8_t *s, struct vfat *v, uint64_t dev_sectors)
{
    if (get_le16(s + 510) != 0xAA55 || (s[0] != 0xEB && s[0] != 0xE9)) return -EINVAL;
    uint32_t bps = get_le16(s + 11), spc = s[13], res = get_le16(s + 14), nf = s[16];
    uint32_t rootents = get_le16(s + 17), tot = get_le16(s + 19), fsz = get_le16(s + 22);
    if (!tot) tot = get_le32(s + 32);
    if (!fsz) fsz = get_le32(s + 36);
    if (bps != 512 || !spc || (spc & (spc - 1)) || spc > 128 || !res || !nf || nf > 4 || !fsz || !tot ||
        tot > dev_sectors)
        return -EINVAL;
    uint32_t rootsecs = (rootents * 32 + 511) / 512;
    uint32_t data = res + nf * fsz + rootsecs;
    if (data >= tot) return -EINVAL;
    uint32_t nclus = (tot - data) / spc;
    v->type = nclus < 4085 ? FAT12 : nclus < 65525 ? FAT16 : FAT32;
    if (v->type == FAT32 && (rootents || get_le16(s + 22))) return -EINVAL;
    if (v->type != FAT32 && !rootents) return -EINVAL;
    v->spc = spc;
    v->bpc = spc * 512;
    v->fat_lba = res;
    v->fat_secs = fsz;
    v->nfats = nf;
    v->root_lba = res + nf * fsz;
    v->root_ents = rootents;
    v->root_clus = v->type == FAT32 ? get_le32(s + 44) : 0;
    v->data_lba = data;
    v->nclus = nclus;
    v->free_hint = 0xFFFFFFFF;
    if (v->type == FAT32 && !clus_ok(v, v->root_clus)) return -EINVAL;
    return 0;
}

int vfat_probe(blk_dev *d, char *buf, size_t cap)
{
    uint8_t *s = kmalloc(512);
    struct vfat *v = kzalloc(sizeof *v);
    int rc = !s || !v ? -ENOMEM : blk_read(d, 0, 1, s);
    if (!rc) rc = bpb(s, v, d->sectors) ? -ENOENT : 0;
    if (!rc) {
        const uint8_t *x = v->type == FAT32 ? s + 64 : s + 36;    /* drive no., sig 0x29, id, label */
        char label[12];
        int k = 0;
        if (x[2] == 0x29) {
            memcpy(label, x + 7, 11);
            k = 11;
            while (k && label[k - 1] == ' ') k--;
        }
        label[k] = 0;
        if (k && !strcmp(label, "NO NAME")) label[0] = 0;
        uint32_t id = x[2] == 0x29 ? get_le32(x + 3) : 0;
        ksnprintf(buf, cap, "%s%s%sUUID=\"%04X-%04X\" BLOCK_SIZE=\"512\" TYPE=\"vfat\" SEC_TYPE=\"FAT%d\"",
                  label[0] ? "LABEL=\"" : "", label, label[0] ? "\" " : "", id >> 16, id & 0xFFFF, v->type);
    }
    kmfree(s);
    kmfree(v);
    return rc;
}

int vfat_mount(struct vfs_mnt *m, blk_dev *dev)
{
    struct vfat *v = kzalloc(sizeof *v);
    if (!v) return -ENOMEM;
    v->dev = dev;
    v->dsec_lba = ~0ull;
    int rc = blk_read(dev, 0, 1, v->sec);
    if (!rc) rc = bpb(v->sec, v, dev->sectors);
    if (rc) { kmfree(v); return rc == -EINVAL ? -EINVAL : rc; }
    if (v->type == FAT32) {
        uint32_t fsi = get_le16(v->sec + 48);
        if (fsi && fsi < v->fat_lba && blk_read(dev, fsi, 1, v->sec) == 0 &&
            get_le32(v->sec) == 0x41615252 && get_le32(v->sec + 484) == 0x61417272)
            v->free_hint = get_le32(v->sec + 488);
    }
    m->flags |= VFS_MNT_RDONLY;
    m->ops = &vfat_ops;
    m->fs = v;
    m->root = ROOT_INO;
    klog(KLOG_INFO, "vfat: %s: FAT%d, %u clusters of %u bytes (read-only)", dev->name, v->type, v->nclus, v->bpc);
    return 0;
}

#ifdef MODULE
/* ------------------------------------------------------------ the module */
#include "module.h"
#include "drvmod.h"

static const struct vfs_fstype vfat_type = { "vfat", vfat_probe, vfat_mount, VFS_MNT_RDONLY };
static struct module *vf_self;

static int vf_init(struct module *self)
{
    vf_self = self;
    return vfs_fstype_register(&vfat_type, self);
}

static void vf_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    vfs_fstype_unregister(&vfat_type);
}

/* unload: not while mounted (the mounts hold it anyway); reload: not while a file is open */
static int vf_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    int open = vfs_fstype_open_files("vfat");
    if (open) {
        ksnprintf(msg, (size_t)cap, "%d file%s open on FAT volumes; close %s first", open, open == 1 ? "" : "s",
                  open == 1 ? "it" : "them");
        return -EBUSY;
    }
    (void)reload;
    return 0;
}

/* a reload: the mounts go (their state is ours), the new version mounts them again */
struct vf_state { uint32_t n; struct { char source[64], target[128]; uint32_t flags; } m[8]; };

static long vf_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct vf_state *st = buf;
    struct vfs_mountinfo mi[16];
    if (cap < sizeof *st) return -1;
    memset(st, 0, sizeof *st);
    int n = vfs_mounts(mi, 16);
    for (int i = 0; i < n && i < 16 && st->n < 8; i++) {
        if (strcmp(mi[i].fstype, "vfat")) continue;
        strlcpy(st->m[st->n].source, mi[i].source, sizeof st->m[0].source);
        strlcpy(st->m[st->n].target, mi[i].target, sizeof st->m[0].target);
        st->m[st->n].flags = mi[i].flags;
        st->n++;
    }
    for (uint32_t i = 0; i < st->n; i++) {
        int rc = vfs_umount(st->m[i].target);
        if (rc) klog(KLOG_WARN, "vfat: reload: %s stays mounted: %s", st->m[i].source, kstrerror(rc));     /* storage: no folder names in the log */
    }
    return (long)sizeof *st;
}

static int vf_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct vf_state *st = buf;
    if (version != 1 || len < sizeof *st) return -EINVAL;
    for (uint32_t i = 0; i < st->n && i < 8; i++) {
        int rc = vfs_mount(st->m[i].source, st->m[i].target, "vfat", st->m[i].flags);
        klog(rc ? KLOG_WARN : KLOG_INFO, "vfat: reload: %s %s%s", st->m[i].source,
             rc ? "not mounted again: " : "mounted again", rc ? kstrerror(rc) : "");
    }
    return 0;
}

static const struct mod_hook vf_hooks[] = { { "busy", (const void *)vf_busy }, { 0, 0 } };

MOD_INFO_BEGIN("vfat", "1.0", "FAT12/16/32 file system, read-only (USB sticks, SD cards)")
    .state_version = 1,
    .init = vf_init,
    .exit = vf_exit,
    .save_state = vf_save,
    .load_state = vf_load,
    .hooks = vf_hooks,
MOD_INFO_END
#endif
