/* ramfs.c -- the RAM file system: tmpfs (/tmp, /media) and the writable
 * overlay of the media root.
 *
 * Nodes live in kmalloc memory; a directory keeps its children sorted by
 * name (so readdir order is alphabetical).  A file may be "backed": its bytes
 * are still on a block device (the manifest's data on the boot medium) and
 * are read from there until the first write or truncate copies them into RAM.
 * That is how the media root shows the read-only manifest with every path
 * writable on top (mediafs.c fills the tree).
 */
#include "vfs.h"
#include "blk.h"
#include "klib.h"
#include "clock.h"
#include "disk_int.h"

struct rnode {
    struct rnode *parent, *child, *next;
    char *name;
    uint32_t mode, nlink;
    uint64_t size;
    int64_t mtime, ctime;
    uint8_t *data;
    size_t cap;
    blk_dev *bdev;              /* backed: bytes at bdev LBA blba.. */
    uint64_t blba;
    char *link;
};
struct ramfs { struct rnode root; uint64_t bytes, nodes; };

#define N(ino) ((struct rnode *)(uintptr_t)(ino))
#define I(n) ((uint64_t)(uintptr_t)(n))

static struct rnode *find(struct rnode *d, const char *name, size_t l)
{
    for (struct rnode *c = d->child; c; c = c->next)
        if (strlen(c->name) == l && !memcmp(c->name, name, l)) return c;
    return 0;
}

static void link_in(struct rnode *d, struct rnode *n)
{
    struct rnode **pp = &d->child;
    while (*pp && strcmp((*pp)->name, n->name) < 0) pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
    n->parent = d;
}

static void unlink_out(struct rnode *n)
{
    struct rnode **pp = &n->parent->child;
    while (*pp && *pp != n) pp = &(*pp)->next;
    if (*pp) *pp = n->next;
}

static struct rnode *mk(struct ramfs *fs, struct rnode *d, const char *name, size_t l, uint32_t mode)
{
    struct rnode *n = kzalloc(sizeof *n);
    if (!n) return 0;
    n->name = kstrndup(name, l);
    if (!n->name) { kmfree(n); return 0; }
    n->mode = mode;
    n->nlink = S_ISDIR(mode) ? 2 : 1;
    n->mtime = n->ctime = clock_time();
    link_in(d, n);
    if (S_ISDIR(mode)) d->nlink++;
    fs->nodes++;
    return n;
}

static int r_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, uint64_t *ino)
{
    (void)m;
    struct rnode *c = find(N(dir), name, l);
    if (!c) return -ENOENT;
    *ino = I(c);
    return 0;
}

static int r_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{
    (void)m;
    struct rnode *n = N(ino);
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->mode = n->mode;
    st->nlink = n->nlink;
    st->size = n->link ? strlen(n->link) : n->size;
    st->atime = st->mtime = n->mtime;
    st->ctime = n->ctime;
    st->blksize = 4096;
    st->blocks = (n->bdev ? n->size : n->cap) / 512;
    return 0;
}

/* bring a backed file's bytes into RAM */
static int copy_up(struct ramfs *fs, struct rnode *n, uint64_t want)
{
    if (!n->bdev) return 0;
    size_t cap = (size_t)(want > n->size ? want : n->size);
    uint8_t *d = kmalloc(cap ? cap : 16);
    if (!d) return -ENOMEM;
    int rc = n->size ? blk_pread(n->bdev, n->blba * 512, d, (size_t)n->size) : 0;
    if (rc) { kmfree(d); return rc; }
    n->data = d;
    n->cap = cap;
    n->bdev = 0;
    fs->bytes += cap;
    return 0;
}

static int grow(struct ramfs *fs, struct rnode *n, uint64_t len)
{
    if (len <= n->cap) return 0;
    size_t cap = n->cap ? n->cap : 64;
    while (cap < len) cap *= 2;
    uint8_t *d = krealloc(n->data, cap);
    if (!d) return -ENOSPC;
    fs->bytes += cap - n->cap;
    n->data = d;
    n->cap = cap;
    return 0;
}

static ssize_t r_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t len, uint64_t off)
{
    (void)m;
    struct rnode *n = N(ino);
    if (S_ISDIR(n->mode)) return -EISDIR;
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (size_t)(n->size - off);
    if (n->bdev) {
        int rc = blk_pread(n->bdev, n->blba * 512 + off, buf, len);
        return rc ? rc : (ssize_t)len;
    }
    memcpy(buf, n->data + off, len);
    return (ssize_t)len;
}

static ssize_t r_write(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t len, uint64_t off)
{
    struct ramfs *fs = m->fs;
    struct rnode *n = N(ino);
    if (S_ISDIR(n->mode)) return -EISDIR;
    if (off + len < off) return -EFBIG;
    int rc = copy_up(fs, n, off + len);
    if (!rc) rc = grow(fs, n, off + len);
    if (rc) return rc;
    if (off > n->size) memset(n->data + n->size, 0, (size_t)(off - n->size));
    memcpy(n->data + off, buf, len);
    if (off + len > n->size) n->size = off + len;
    n->mtime = clock_time();
    return (ssize_t)len;
}

static int r_truncate(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{
    struct ramfs *fs = m->fs;
    struct rnode *n = N(ino);
    if (S_ISDIR(n->mode)) return -EISDIR;
    if (n->bdev && !len) n->bdev = 0;
    int rc = copy_up(fs, n, len);
    if (!rc) rc = grow(fs, n, len);
    if (rc) return rc;
    if (len > n->size) memset(n->data + n->size, 0, (size_t)(len - n->size));
    n->size = len;
    n->mtime = clock_time();
    return 0;
}

static int r_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{
    (void)m;
    struct rnode *c = N(dir)->child;
    for (uint64_t i = 0; c && i < *cookie; i++) c = c->next;
    if (!c) return 0;
    (*cookie)++;
    out->ino = I(c);
    out->type = S_ISDIR(c->mode) ? VFS_DT_DIR : S_ISLNK(c->mode) ? VFS_DT_LNK : VFS_DT_REG;
    strlcpy(out->name, c->name, sizeof out->name);
    return 1;
}

/* how many vfs_files hold a node, in a table beside struct rnode so that a
 * live patch keeps its layout.  Only nodes open now have a row; gone = unlinked while
 * open, freed at the last close.  A file opened before the patch has no row: it is
 * freed at unlink, as before. */
struct r_open { struct rnode *n; uint32_t nopen; int gone; struct r_open *next; };
#define R_OPEN_HASH 64
static struct r_open *r_opens[R_OPEN_HASH];
static struct r_open **r_open_slot(struct rnode *n) { return &r_opens[((uintptr_t)n >> 4) % R_OPEN_HASH]; }
static struct r_open *r_open_find(struct rnode *n, int make)
{
    for (struct r_open *o = *r_open_slot(n); o; o = o->next) if (o->n == n) return o;
    if (!make) return 0;
    struct r_open *o = kzalloc(sizeof *o);
    if (!o) return 0;
    o->n = n;
    o->next = *r_open_slot(n);
    *r_open_slot(n) = o;
    return o;
}
static int r_open_gone(struct rnode *n)
{
    struct r_open *o = r_open_find(n, 0);
    return o && o->gone;
}
static int r_create(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, uint32_t mode,
                    const char *target, uint64_t *ino)
{
    struct rnode *d = N(dir);
    if (!S_ISDIR(d->mode)) return -ENOTDIR;
    if (r_open_gone(d)) return -ENOENT;
    if (find(d, name, l)) return -EEXIST;
    struct rnode *n = mk(m->fs, d, name, l, mode);
    if (!n) return -ENOMEM;
    if (S_ISLNK(mode)) {
        n->link = kstrdup(target ? target : "");
        if (!n->link) return -ENOMEM;
    }
    d->mtime = clock_time();
    *ino = I(n);
    return 0;
}

static void free_node(struct ramfs *fs, struct rnode *n)
{
    fs->bytes -= n->cap;
    fs->nodes--;
    kmfree(n->data);
    kmfree(n->link);
    kmfree(n->name);
    kmfree(n);
}

static void drop(struct ramfs *fs, struct rnode *n)
{
    unlink_out(n);
    if (S_ISDIR(n->mode)) n->parent->nlink--;
    struct r_open *o = r_open_find(n, 0);
    if (o && o->nopen) {        /* still open: nameless until the last close */
        o->gone = 1;
        n->parent = 0;
        n->nlink = 0;
        return;
    }
    free_node(fs, n);
}

static int r_unlink(struct vfs_mnt *m, uint64_t dir, const char *name, size_t l, int is_rmdir)
{
    struct rnode *n = find(N(dir), name, l);
    if (!n) return -ENOENT;
    if (S_ISDIR(n->mode)) {
        if (!is_rmdir) return -EISDIR;
        if (n->child) return -ENOTEMPTY;
    } else if (is_rmdir) return -ENOTDIR;
    N(dir)->mtime = clock_time();
    drop(m->fs, n);
    return 0;
}

static int r_rename(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl,
                    uint64_t ddir, const char *dn, size_t dl)
{
    struct rnode *s = find(N(sdir), sn, sl), *d = find(N(ddir), dn, dl);
    if (!s) return -ENOENT;
    if (d == s) return 0;
    if (d) {
        if (S_ISDIR(s->mode) && !S_ISDIR(d->mode)) return -ENOTDIR;
        if (!S_ISDIR(s->mode) && S_ISDIR(d->mode)) return -EISDIR;
        if (d->child) return -ENOTEMPTY;
    }
    char *nn = kstrndup(dn, dl);
    if (!nn) return -ENOMEM;
    if (d) drop(m->fs, d);
    unlink_out(s);
    if (S_ISDIR(s->mode)) { N(sdir)->nlink--; N(ddir)->nlink++; }
    kmfree(s->name);
    s->name = nn;
    link_in(N(ddir), s);
    s->ctime = N(sdir)->mtime = N(ddir)->mtime = clock_time();
    return 0;
}

static ssize_t r_readlink(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap)
{
    (void)m;
    struct rnode *n = N(ino);
    if (!n->link) return -EINVAL;
    size_t l = strlen(n->link);
    if (l > cap) l = cap;
    memcpy(buf, n->link, l);
    return (ssize_t)l;
}

static int r_setattr(struct vfs_mnt *m, uint64_t ino, int what, uint32_t mode, int64_t mtime)
{
    (void)m;
    struct rnode *n = N(ino);
    if (what & VFS_SET_MODE) n->mode = (n->mode & S_IFMT) | (mode & 07777);
    if (what & VFS_SET_MTIME) n->mtime = mtime;
    n->ctime = clock_time();
    return 0;
}

static int r_statfs(struct vfs_mnt *m, struct vfs_statfs *o)
{
    struct ramfs *fs = m->fs;
    struct heap_stats hs;
    heap_stats(&hs);
    o->bsize = 4096;
    o->bfree = o->bavail = hs.total_bytes > hs.used_bytes ? (hs.total_bytes - hs.used_bytes) / 4096 : 0;
    o->blocks = fs->bytes / 4096 + o->bfree;
    o->files = fs->nodes + 65536;
    o->ffree = 65536;
    return 0;
}

static void free_tree(struct ramfs *fs, struct rnode *d)
{
    while (d->child) {
        free_tree(fs, d->child);
        drop(fs, d->child);
    }
}
static int r_unmount(struct vfs_mnt *m)
{
    struct ramfs *fs = m->fs;
    free_tree(fs, &fs->root);
    kmfree(fs);
    return 0;
}

static const struct vfs_fsops ramfs_ops = {
    r_lookup, r_getattr, r_read, r_write, r_truncate, r_readdir, r_create, r_unlink,
    r_rename, r_readlink, r_setattr, 0, r_statfs, r_unmount,
};

int ramfs_mount(struct vfs_mnt *m)
{
    struct ramfs *fs = kzalloc(sizeof *fs);
    if (!fs) return -ENOMEM;
    fs->root.name = "";
    fs->root.mode = S_IFDIR | 01777;
    fs->root.nlink = 2;
    fs->root.mtime = fs->root.ctime = clock_time();
    fs->root.parent = &fs->root;
    m->ops = &ramfs_ops;
    m->fs = fs;
    m->root = I(&fs->root);
    return 0;
}

int ramfs_add_backed(struct vfs_mnt *m, const char *path, uint64_t size, blk_dev *dev, uint64_t lba)
{
    return ramfs_add_backed_mode(m, path, size, dev, lba, 0644);
}

/* the same with the file's permission bits (a packed tree's tar gives them) */
int ramfs_add_backed_mode(struct vfs_mnt *m, const char *path, uint64_t size, blk_dev *dev, uint64_t lba,
                          uint32_t perm)
{
    struct ramfs *fs = m->fs;
    struct rnode *d = &fs->root;
    if (d->mode == (S_IFDIR | 01777)) d->mode = S_IFDIR | 0755;      /* a media root, not /tmp */
    while (*path == '/') path++;
    for (;;) {
        const char *c = path;
        while (*path && *path != '/') path++;
        size_t l = (size_t)(path - c);
        if (!l) return -EINVAL;
        struct rnode *n = find(d, c, l);
        if (!*path) {
            if (n) return -EEXIST;
            n = mk(fs, d, c, l, S_IFREG | (perm & 07777));
            if (!n) return -ENOMEM;
            n->size = size;
            n->bdev = dev;
            n->blba = lba;
            return 0;
        }
        if (!n) n = mk(fs, d, c, l, S_IFDIR | 0755);
        if (!n) return -ENOMEM;
        if (!S_ISDIR(n->mode)) return -ENOTDIR;
        d = n;
        while (*path == '/') path++;
    }
}

void ramfs_file_open(struct vfs_mnt *m, uint64_t ino)
{
    if (!m || m->ops != &ramfs_ops) return;
    struct r_open *o = r_open_find(N(ino), 1);
    if (o) o->nopen++;
}
void ramfs_file_close(struct vfs_mnt *m, uint64_t ino)
{
    if (!m || m->ops != &ramfs_ops) return;
    struct rnode *n = N(ino);
    struct r_open *o = r_open_find(n, 0);
    if (!o) return;
    if (o->nopen) o->nopen--;
    if (o->nopen) return;
    struct r_open **pp = r_open_slot(n);
    while (*pp != o) pp = &(*pp)->next;
    *pp = o->next;
    int gone = o->gone;
    kmfree(o);
    if (gone) free_node(m->fs, n);
}
