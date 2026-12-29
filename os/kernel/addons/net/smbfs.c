/* smbfs.c -- smbfs.ko (package mod-smbfs): another computer's SMB share as a folder, read only (docs/netmount.md).  The command netmount
 * (user/netmount) reads /etc/devios/netmounts and tells this add-on through /proc/smbfs:
 *   write "mount IPV4 SHARE TARGET"   a mount at TARGET (a folder); it is there at once, the server need not be: it is asked at the first use
 *                                     (and again after it went away: a restart of the server, the network), so a boot never waits for it
 *   write "umount TARGET"             -EBUSY while a file is open there
 *   read                              one line per mount: "N TARGET up|idle|unreachable OPEN_FILES READS_MB"; no host, no share names
 * The connection goes after an hour without use, and comes again at the next use, as the automount with idle-timeout did under Linux.
 *
 * The protocol is smb2.c (included here: one translation unit).  The VFS wants a block device for a module's file system (vfs_mount in
 * the core); a share has none, so the mount borrows the name of the first one for the call and lets go of it in sm_mount (m->dev = 0):
 * the core stays as it is.  The log has counts and errors, never a host, a share or a file name. */
#ifdef MODULE
#include "klib.h"
#include "vfs.h"
#include "disk_int.h"
#include "blk.h"
#include "net.h"
#include "task.h"
#include "clock.h"
#include "debug.h"
#include "tls.h"
#include "module.h"
#include "drvmod.h"
#include "smb2.c"

#define SM_MAX    8
#define SM_FIDS   16                                /* open files on the server, per mount */
#define SM_FRESH  5000                              /* attributes and listings older than this are asked again */
#define SM_IDLE   (3600 * 1000)                     /* no use for an hour: the connection goes */
#define SM_RETRY  5000                              /* an unreachable server is asked again after this */
#define SM_CTL    "/proc/smbfs"

struct sm_node {
    uint32_t parent, gone;                          /* gone: the server said there is none (negative entry) */
    char *name, *path;                              /* path from the share's root, '/' between the parts */
    struct smb2_attr a;
    uint64_t at;                                    /* when a was asked */
    struct smb2_fid fid;
    uint32_t fid_gen;                               /* the session the fid belongs to; 0: none open */
    uint64_t used;
    uint32_t *list, nlist;                          /* the children, from the last listing */
    uint64_t list_at;
};
struct sm_mount {
    int used, no;
    struct vfs_mnt *m;
    struct smb2_conn c;
    struct kmutex lock;
    net_sock s;
    struct sm_node *n;
    uint32_t nn, cap, fids;
    uint64_t last, fail_at, rbytes;
    int fail_said;
};
static struct sm_mount sm_mounts[SM_MAX];
static struct sm_mount *sm_pending;
static struct kmutex sm_glock;
static struct module *sm_self;
static int sm_task = -1;
static volatile int sm_stop, sm_ended;

/* ------------------------------------------------------------ the connection: net.h's sockets */
static int t_open(void *ctx, uint32_t ip, uint16_t port, uint32_t ms)
{
    struct sm_mount *sm = ctx;
    sm->s = net_socket(NET_TCP);
    if (sm->s < 0) return sm->s;
    int r = net_connect(sm->s, ip, port, ms);
    if (r) { net_close(sm->s); sm->s = -1; }
    return r;
}
static long t_send(void *ctx, const void *b, size_t n) { struct sm_mount *sm = ctx; return net_send(sm->s, b, n, 0); }
static long t_recv(void *ctx, void *b, size_t n, uint32_t ms) { struct sm_mount *sm = ctx; return net_recv(sm->s, b, n, 0, ms); }
static void t_shut(void *ctx) { struct sm_mount *sm = ctx; if (sm->s >= 0) net_close(sm->s); sm->s = -1; }

/* the server, connected: 0 or -errno (quickly while it was unreachable a moment ago, so that a listing of /mnt does not hang) */
static int sm_up(struct sm_mount *sm)
{
    uint64_t now = clock_ms();
    sm->last = now;
    if (sm->c.up) return 0;
    if (sm->fail_at && now - sm->fail_at < SM_RETRY) return -EHOSTUNREACH;
    int r = smb2_connect(&sm->c, 3000);
    if (r) {
        sm->fail_at = clock_ms() ? clock_ms() : 1;
        if (!sm->fail_said++) klog(KLOG_WARN, "smbfs: mount %d: the server does not answer (%s); asked again at the next use", sm->no, kstrerror(r));
        return r;
    }
    if (sm->fail_said || sm->c.gen > 1) klog(KLOG_INFO, "smbfs: mount %d: connected again (dialect %x)", sm->no, sm->c.dialect);
    else klog(KLOG_INFO, "smbfs: mount %d: connected (dialect %x, %s)", sm->no, sm->c.dialect, sm->c.guest ? "guest" : "anonymous");
    sm->fail_at = 0;
    sm->fail_said = 0;
    sm->fids = 0;
    return 0;
}
static void sm_gone(struct sm_mount *sm, int e)                     /* a request found the connection gone */
{
    if (!SMB2_GONE(e) && e != -EPROTO) return;
    smb2_drop(&sm->c);
    klog(KLOG_INFO, "smbfs: mount %d: the connection went (%s)", sm->no, kstrerror(e));
}

/* ------------------------------------------------------------ nodes: ino = index + 1, kept until the unmount */
static struct sm_node *N(struct sm_mount *sm, uint64_t ino) { return ino && ino <= sm->nn ? &sm->n[ino - 1] : 0; }
static uint32_t sm_node(struct sm_mount *sm, uint32_t parent, const char *name, size_t nl)   /* the child, made when new; 0: no memory */
{
    for (uint32_t i = 0; i < sm->nn; i++)
        if (sm->n[i].parent == parent && sm->n[i].name && strlen(sm->n[i].name) == nl && !memcmp(sm->n[i].name, name, nl)) return i + 1;
    if (sm->nn == sm->cap) {
        uint32_t cap = sm->cap ? sm->cap * 2 : 64;
        struct sm_node *n = krealloc(sm->n, cap * sizeof *n);
        if (!n) return 0;
        memset(n + sm->cap, 0, (cap - sm->cap) * sizeof *n);
        sm->n = n;
        sm->cap = cap;
    }
    struct sm_node *p = N(sm, parent), *x = &sm->n[sm->nn];
    size_t pl = p && p->path[0] ? strlen(p->path) + 1 : 0;
    x->name = kmalloc(nl + 1);
    x->path = kmalloc(pl + nl + 1);
    if (x->name) { memcpy(x->name, name, nl); x->name[nl] = 0; }
    if (!x->name || !x->path) { kmfree(x->name); kmfree(x->path); x->name = x->path = 0; return 0; }
    if (pl) { memcpy(x->path, p->path, pl - 1); x->path[pl - 1] = '/'; }
    memcpy(x->path + pl, name, nl);
    x->path[pl + nl] = 0;
    x->parent = parent;
    return ++sm->nn;
}
static int sm_attr(struct sm_mount *sm, uint32_t ino)              /* fresh attributes: 0 or -errno */
{
    struct sm_node *x = N(sm, ino);
    struct smb2_fid f;
    if (!x) return -ENOENT;
    if (x->at && clock_ms() - x->at < SM_FRESH) return x->gone ? -ENOENT : 0;
    int r = sm_up(sm);
    for (int k = 0; !r && k < 2; k++) {
        r = smb2_open(&sm->c, x->path, 0, &f, &x->a);
        if (!r) { smb2_close(&sm->c, &f); break; }
        if (k || !SMB2_GONE(r)) break;
        sm_gone(sm, r);
        r = sm_up(sm);
    }
    if (r && r != -ENOENT && r != -ENOTDIR) return r;
    x->gone = r != 0;
    x->at = clock_ms();
    return r;
}
static void sm_close_fid(struct sm_mount *sm, struct sm_node *x)
{
    if (x->fid_gen && x->fid_gen == sm->c.gen && sm->c.up) smb2_close(&sm->c, &x->fid);
    if (x->fid_gen) sm->fids--;
    x->fid_gen = 0;
}
static int sm_fid(struct sm_mount *sm, struct sm_node *x)          /* the file open on the server */
{
    if (x->fid_gen == sm->c.gen && sm->c.up) { x->used = clock_ms(); return 0; }
    if (x->fid_gen) { x->fid_gen = 0; sm->fids--; }                 /* of an earlier session: gone with it */
    if (sm->fids >= SM_FIDS) {                                      /* the one not used for the longest time goes */
        struct sm_node *old = 0;
        for (uint32_t i = 0; i < sm->nn; i++) if (sm->n[i].fid_gen && (!old || sm->n[i].used < old->used)) old = &sm->n[i];
        if (old) sm_close_fid(sm, old);
    }
    int r = smb2_open(&sm->c, x->path, 2, &x->fid, &x->a);
    if (r) return r;
    x->at = clock_ms();
    x->gone = 0;
    x->fid_gen = sm->c.gen;
    x->used = clock_ms();
    sm->fids++;
    return 0;
}

/* ------------------------------------------------------------ the VFS's calls */
#define SM(m) ((struct sm_mount *)(m)->fs)
static int sm_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint64_t *ino)
{
    struct sm_mount *sm = SM(m);
    kmutex_lock(&sm->lock);
    uint32_t i = N(sm, dir) ? sm_node(sm, (uint32_t)dir, name, nl) : 0;
    int r = i ? sm_attr(sm, i) : -ENOMEM;
    kmutex_unlock(&sm->lock);
    if (!r) *ino = i;
    return r;
}
static void sm_fill(struct vfs_mnt *m, const struct sm_node *x, uint64_t ino, struct vfs_stat *st)
{
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->mode = x->a.dir ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->nlink = 1;
    st->size = x->a.dir ? 0 : x->a.size;
    st->atime = x->a.atime; st->mtime = x->a.mtime; st->ctime = x->a.ctime;
    st->blksize = 1024 * 1024;
    st->blocks = (x->a.alloc + 511) / 512;
    st->dev = (uint32_t)m->id;
}
static int sm_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{
    struct sm_mount *sm = SM(m);
    kmutex_lock(&sm->lock);
    int r = sm_attr(sm, (uint32_t)ino);
    if (r && ino == 1) {                                            /* the share's root while the server is away: an empty folder, not an error */
        memset(&sm->n[0].a, 0, sizeof sm->n[0].a);
        sm->n[0].a.dir = 1;
        r = 0;
    }
    if (!r) sm_fill(m, N(sm, ino), ino, st);
    kmutex_unlock(&sm->lock);
    return r;
}
static ssize_t sm_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    struct sm_mount *sm = SM(m);
    struct sm_node *x;
    size_t got = 0;
    int r = 0, again = 0;
    kmutex_lock(&sm->lock);
    while (got < n) {
        if (!(x = N(sm, ino))) { r = -ENOENT; break; }
        if ((r = sm_up(sm)) || (r = sm_fid(sm, x))) { if (!again++ && SMB2_GONE(r)) { sm_gone(sm, r); continue; } break; }
        size_t want = n - got;
        long k = smb2_read(&sm->c, &x->fid, off + got, (uint8_t *)buf + got, want > SMB2_CHUNK ? SMB2_CHUNK : (uint32_t)want);
        if (k < 0) {
            if (!again++ && (SMB2_GONE(k) || k == -EPROTO)) { sm_gone(sm, (int)k); continue; }   /* once more on a new connection */
            r = (int)k;
            break;
        }
        if (!k) break;
        got += (size_t)k;
        again = 0;
    }
    sm->rbytes += got;
    kmutex_unlock(&sm->lock);
    return got ? (ssize_t)got : r;
}
struct sm_lister { struct sm_mount *sm; uint32_t dir, n, cap, *list; int err; };
static int sm_each(void *arg, const char *name, const struct smb2_attr *a)
{
    struct sm_lister *l = arg;
    uint32_t i = sm_node(l->sm, l->dir, name, strlen(name));
    if (!i) { l->err = -ENOMEM; return 1; }
    struct sm_node *x = N(l->sm, i);
    x->a = *a;
    x->at = clock_ms();
    x->gone = 0;
    if (l->n == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2 : 64, *p = krealloc(l->list, cap * sizeof *p);
        if (!p) { l->err = -ENOMEM; return 1; }
        l->list = p;
        l->cap = cap;
    }
    l->list[l->n++] = i;
    return 0;
}
static int sm_list(struct sm_mount *sm, uint32_t dir)             /* the folder's children anew: 0 or -errno */
{
    struct sm_lister l = { sm, dir, 0, 0, 0, 0 };
    struct smb2_fid f;
    int r = 0;
    for (int k = 0; k < 2; k++) {
        if ((r = sm_up(sm))) break;
        struct sm_node *x = N(sm, dir);
        if ((r = smb2_open(&sm->c, x->path, 1, &f, 0))) { if (!k && SMB2_GONE(r)) { sm_gone(sm, r); continue; } break; }
        for (int first = 1; (r = smb2_list(&sm->c, &f, first, sm_each, &l)) == 1 && !l.err; first = 0) { }
        smb2_close(&sm->c, &f);
        if (l.err) r = l.err;
        if (r >= 0 || k || !SMB2_GONE(r)) break;
        sm_gone(sm, r);
        l.n = 0;
    }
    if (r < 0) { kmfree(l.list); return r; }
    struct sm_node *x = N(sm, dir);
    kmfree(x->list);
    x->list = l.list;
    x->nlist = l.n;
    x->list_at = clock_ms();
    return 0;
}
static int sm_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{
    struct sm_mount *sm = SM(m);
    int r = 0;
    kmutex_lock(&sm->lock);
    struct sm_node *x = N(sm, dir);
    if (!x) r = -ENOENT;
    else if (!*cookie && (!x->list_at || clock_ms() - x->list_at >= SM_FRESH || !x->list)) {
        r = sm_list(sm, (uint32_t)dir);
        if (r && dir == 1) { x->nlist = 0; r = 0; }                 /* the server away: the mount shows empty */
        x = N(sm, dir);
    }
    if (!r && *cookie < x->nlist) {
        struct sm_node *c = N(sm, x->list[*cookie]);
        out->ino = x->list[*cookie];
        out->type = c->a.dir ? VFS_DT_DIR : VFS_DT_REG;
        strlcpy(out->name, c->name, sizeof out->name);
        (*cookie)++;
        r = 1;
    }
    kmutex_unlock(&sm->lock);
    return r;
}
static int sm_statfs(struct vfs_mnt *m, struct vfs_statfs *out)
{
    struct sm_mount *sm = SM(m);
    struct smb2_fid f;
    uint64_t bs = 4096, bl = 0, av = 0;
    kmutex_lock(&sm->lock);
    if (!sm_up(sm) && !smb2_open(&sm->c, "", 1, &f, 0)) { if (smb2_fsinfo(&sm->c, &f, &bs, &bl, &av) || !bs) bs = 4096; smb2_close(&sm->c, &f); }
    kmutex_unlock(&sm->lock);
    out->bsize = bs;
    out->blocks = bl;
    out->bfree = out->bavail = av;
    strlcpy(out->fstype, "smb", sizeof out->fstype);
    return 0;
}
static void sm_release(struct sm_mount *sm)
{
    for (uint32_t i = 0; i < sm->nn; i++) { sm_close_fid(sm, &sm->n[i]); kmfree(sm->n[i].name); kmfree(sm->n[i].path); kmfree(sm->n[i].list); }
    kmfree(sm->n);
    smb2_free(&sm->c);
    memset(sm, 0, sizeof *sm);
}
static int sm_unmount(struct vfs_mnt *m)
{
    struct sm_mount *sm = SM(m);
    kmutex_lock(&sm_glock);
    kmutex_lock(&sm->lock);
    klog(KLOG_INFO, "smbfs: mount %d: unmounted (%llu MB read)", sm->no, (unsigned long long)(sm->rbytes >> 20));
    sm_release(sm);
    kmutex_unlock(&sm_glock);
    return 0;
}
static ssize_t sm_write(struct vfs_mnt *m, uint64_t i, const void *b, size_t n, uint64_t o) { (void)m; (void)i; (void)b; (void)n; (void)o; return -EROFS; }
static int sm_trunc(struct vfs_mnt *m, uint64_t i, uint64_t l) { (void)m; (void)i; (void)l; return -EROFS; }
static int sm_create(struct vfs_mnt *m, uint64_t d, const char *nm, size_t l, uint32_t mo, const char *t, uint64_t *i)
{ (void)m; (void)d; (void)nm; (void)l; (void)mo; (void)t; (void)i; return -EROFS; }
static int sm_unlink(struct vfs_mnt *m, uint64_t d, const char *nm, size_t l, int r) { (void)m; (void)d; (void)nm; (void)l; (void)r; return -EROFS; }
static int sm_rename(struct vfs_mnt *m, uint64_t a, const char *b, size_t c, uint64_t d, const char *e, size_t f)
{ (void)m; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return -EROFS; }
static ssize_t sm_readlink(struct vfs_mnt *m, uint64_t i, char *b, size_t c) { (void)m; (void)i; (void)b; (void)c; return -EINVAL; }
static int sm_setattr(struct vfs_mnt *m, uint64_t i, int w, uint32_t mo, int64_t t) { (void)m; (void)i; (void)w; (void)mo; (void)t; return -EROFS; }
static int sm_sync(struct vfs_mnt *m) { (void)m; return 0; }
static const struct vfs_fsops sm_ops = {
    sm_lookup, sm_getattr, sm_read, sm_write, sm_trunc, sm_readdir, sm_create, sm_unlink, sm_rename, sm_readlink, sm_setattr, sm_sync,
    sm_statfs, sm_unmount, 0, 0
};
static int sm_probe(blk_dev *d, char *buf, size_t cap) { (void)d; (void)buf; (void)cap; return -ENODEV; }   /* never a disk's */
static int sm_mount(struct vfs_mnt *m, blk_dev *d)
{
    (void)d;
    struct sm_mount *sm = sm_pending;
    if (!sm) return -EINVAL;                                        /* only through /proc/smbfs */
    sm_pending = 0;
    m->ops = &sm_ops;
    m->fs = sm;
    m->root = 1;
    m->dev = 0;                                                     /* the borrowed name was for the call only */
    m->flags |= VFS_MNT_RDONLY;
    ksnprintf(m->source, sizeof m->source, "smb%d", sm->no);
    sm->m = m;
    return 0;
}
static const struct vfs_fstype sm_type = { "smb", sm_probe, sm_mount, VFS_MNT_RDONLY };

/* ------------------------------------------------------------ /proc/smbfs */
static uint32_t ip4(const char *s, int *ok)
{
    uint32_t v = 0;
    *ok = 1;
    for (int i = 0; i < 4; i++) {
        char *e;
        long b = kstrtol(s, &e, 10);
        if (e == s || b < 0 || b > 255 || (i < 3 ? *e != '.' : *e)) *ok = 0;
        v = v << 8 | (uint32_t)(b & 255);
        s = *e ? e + 1 : e;
    }
    return v;
}
static int ctl_mount(char *a)                                       /* "IPV4 SHARE TARGET" */
{
    char *share = strchr(a, ' '), *target = share ? strchr(share + 1, ' ') : 0;
    int ok, r;
    if (!target) return -EINVAL;
    *share++ = 0;
    *target++ = 0;
    uint32_t ip = ip4(a, &ok);
    if (!ok || !*share || strlen(share) >= sizeof sm_mounts[0].c.share || strchr(share, '/') || strchr(share, '\\') || *target != '/') return -EINVAL;
    if (!blk_count()) return -ENODEV;
    kmutex_lock(&sm_glock);
    struct sm_mount *sm = 0;
    for (int i = 0; i < SM_MAX && !sm; i++) if (!sm_mounts[i].used) { sm = &sm_mounts[i]; sm->no = i + 1; }
    if (!sm) { kmutex_unlock(&sm_glock); return -ENOSPC; }
    sm->used = 1;
    sm->s = -1;
    sm->c.io = (struct smb2_io){ sm, t_open, t_send, t_recv, t_shut, rng_bytes };
    sm->c.ip = ip;
    ksnprintf(sm->c.host, sizeof sm->c.host, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
    strlcpy(sm->c.share, share, sizeof sm->c.share);
    r = smb2_init(&sm->c);
    if (!r && !sm_node(sm, 0, "", 0)) r = -ENOMEM;                 /* node 1: the share's root */
    if (!r) {
        sm->n[0].a.dir = 1;
        sm_pending = sm;
        r = vfs_mount(blk_get(0)->name, target, "smb", VFS_MNT_RDONLY);
        sm_pending = 0;
    }
    if (r) { klog(KLOG_WARN, "smbfs: a mount failed: %s", kstrerror(r)); sm_release(sm); }
    kmutex_unlock(&sm_glock);
    if (!r) { kmutex_lock(&sm->lock); sm_up(sm); kmutex_unlock(&sm->lock); }     /* tried at once; a server that is away is only noted */
    return r;
}
static ssize_t ctl_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    char b[400];
    if (n >= sizeof b) return -EINVAL;
    memcpy(b, buf, n);
    b[n] = 0;
    while (n && (b[n - 1] == '\n' || b[n - 1] == ' ')) b[--n] = 0;
    int r = !strncmp(b, "mount ", 6) ? ctl_mount(b + 6) : !strncmp(b, "umount ", 7) ? vfs_umount(b + 7) : -EINVAL;
    return r ? r : (ssize_t)n;
}
static ssize_t ctl_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char *t = kmalloc(4096);
    if (!t) return -ENOMEM;
    size_t l = 0;
    t[0] = 0;
    for (int i = 0; i < SM_MAX; i++) {
        struct sm_mount *sm = &sm_mounts[i];
        if (!sm->used || !sm->m) continue;
        ksnprintf(t + l, 4096 - l, "%d %s %s %u %llu\n", sm->no, sm->m->target, sm->c.up ? "up" : sm->fail_at ? "unreachable" : "idle", sm->m->nopen,
                  (unsigned long long)(sm->rbytes >> 20));
        l = strlen(t);
    }
    ssize_t r = 0;
    if (off < l) { r = (ssize_t)(l - off < n ? l - off : n); memcpy(buf, t + off, (size_t)r); }
    kmfree(t);
    return r;
}
static const struct vfs_node_ops ctl_ops = { 0, ctl_read, ctl_write, 0, 0, 0, 0, 0 };

/* ------------------------------------------------------------ an hour without use: the connection goes */
static void sm_idle(void *arg)
{
    (void)arg;
    while (!sm_stop) {
        for (int k = 0; k < 30 && !sm_stop; k++) task_sleep_ms(1000);
        for (int i = 0; i < SM_MAX; i++) {
            struct sm_mount *sm = &sm_mounts[i];
            if (sm_stop || !sm->used || !sm->c.up) continue;
            kmutex_lock(&sm->lock);
            if (sm->c.up && clock_ms() - sm->last > SM_IDLE) {
                for (uint32_t k = 0; k < sm->nn; k++) sm_close_fid(sm, &sm->n[k]);
                smb2_drop(&sm->c);
                klog(KLOG_INFO, "smbfs: mount %d: an hour without use: the connection goes until the next use", sm->no);
            }
            kmutex_unlock(&sm->lock);
        }
    }
    sm_ended = 1;
}

static int sm_init(struct module *self)
{
    sm_self = self;
    int r = vfs_fstype_register(&sm_type, self);
    if (r) return r;
    r = vfs_synth_node_mod(SM_CTL, S_IFREG | 0600, 0, &ctl_ops, 0, self);
    if (r) { vfs_fstype_unregister(&sm_type); return r; }
    sm_task = mod_task_spawn(self, "smbfs-idle", sm_idle, 0, 16384);
    return 0;
}
static void sm_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    sm_stop = 1;
    for (int k = 0; sm_task >= 0 && !sm_ended && k < 300; k++) task_sleep_ms(10);
    vfs_synth_remove(SM_CTL);
    vfs_fstype_unregister(&sm_type);
}
static int sm_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    for (int i = 0; i < SM_MAX; i++)
        if (sm_mounts[i].used) { ksnprintf(msg, (size_t)cap, "shares are mounted; netmount umount them first"); return -EBUSY; }
    return 0;
}
static const struct mod_hook sm_hooks[] = { { "busy", (const void *)sm_busy }, { 0, 0 } };

MOD_INFO_BEGIN("smbfs", "1.0", "SMB2/3 shares of other computers, read only (netmount)")
    .init = sm_init,
    .exit = sm_exit,
    .hooks = sm_hooks,
MOD_INFO_END
#endif
