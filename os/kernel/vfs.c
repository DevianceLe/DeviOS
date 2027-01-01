/* vfs.c -- the one file tree (vfs.h): mounts, path walking, handles, and the
 * synthetic nodes laid over the root (/dev, /bin, /proc ...).
 *
 * A path is walked component by component on two trees at once: the real
 * one (the mount table plus each file system's lookup) and the synthetic
 * one (vfs_synth_node's tree, rooted at "/").  A synthetic leaf hides a real
 * node of the same path; a synthetic directory is merged with a real
 * directory of the same path (readdir lists both).  Mounts are found by
 * their target path.  ".." is resolved lexically before the walk, and a
 * symlink restarts the walk on the substituted path (at most 8 times).
 */
#include "vfs.h"
#include "blk.h"
#include "klib.h"
#include "debug.h"
#include "disk_int.h"
#include "module.h"
#include "clock.h"
#include "names.h"
#include "drvmod.h"         /* file systems as modules (vfat) */
#include "bootmods.h"       /* mod_holds */
#include "livepatch.h"      /* p1-exec-vfs: DV_INUSE_OK */
#include "trywd.h"          /* trywd_failed */
#include "bootarea.h"       /* area_info: a drive shared with other systems */
#include "modlive.h"        /* a live module's nodes outlast its versions */
struct vfs_mnt;
static void mnt_release(struct vfs_mnt *m);

#define MNT_MAX 16
static struct vfs_mnt mnts[MNT_MAX];
static const char *log_path(const char *t, char *buf, size_t cap);      /* storage: what the log says of a mount point */
static int mnt_ids = 1;
static int root_kind;
void devfs_init(void);

/* ------------------------------------------------------------ synthetic */
struct synth {
    struct synth *parent, *child, *next;
    char *name;
    uint32_t mode, rdev;
    const struct vfs_node_ops *ops;
    void *ctx;
    /* a module's node (vfs_synth_node_mod) runs its ops through the module's guard;
     * when the module goes, its nodes answer -ENODEV.  A removed node stays allocated while files have
     * it open (opens), and is freed by the last close. */
    struct module *mod;
    struct synth *mnext;            /* the list of module nodes */
    int opens, unlinked;
    int busy;                       /* module calls running (any CPU) */
    uint64_t away_ms, int_ms;       /* mod == SYN_AWAY: since when; a crash was told as -EINTR last */
};
static struct synth synth_root = { 0, 0, 0, "", S_IFDIR | 0755, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static struct synth *synth_mods;

/* the ops of a node whose module went away */
static int sg_open(void *c, int f) { (void)c; (void)f; return -ENODEV; }
static ssize_t sg_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)c; (void)b; (void)n; (void)o; (void)f; return -ENODEV; }
static ssize_t sg_write(void *c, const void *b, size_t n, uint64_t o, int f) { (void)c; (void)b; (void)n; (void)o; (void)f; return -ENODEV; }
static int sg_ioctl(void *c, uint32_t r, void *a) { (void)c; (void)r; (void)a; return -ENODEV; }
static int sg_poll(void *c) { (void)c; return VFS_POLLIN | VFS_POLLOUT | VFS_POLLHUP; }
static const struct vfs_node_ops synth_gone_ops = { sg_open, sg_read, sg_write, sg_ioctl, sg_poll, 0, 0, 0 };

/* calling a node's op; a module's through its guard (mod_call: at most 4 arguments, so read
 * and write go through syn_rw) */
struct syn_rw { const struct vfs_node_ops *ops; void *ctx; void *buf; size_t n; uint64_t off; int flags, wr; };
static long syn_rw_call(struct syn_rw *a)
{
    return a->wr ? (long)a->ops->write(a->ctx, a->buf, a->n, a->off, a->flags)
                 : (long)a->ops->read(a->ctx, a->buf, a->n, a->off, a->flags);
}
/* a live module's node (modlive.h) between two instances of its module is AWAY: a call waits for
 * the next one, up to 3 s (a crash: a second), then it fails until the module is loaded again.  fn may be the
 * old instance's: its code stays in memory and the data is shared. */
#define SYN_AWAY ((struct module *)(uintptr_t)1)
static int syn_here(const struct synth *s) { return s->mod != SYN_AWAY && mod_live_state(s->mod) != 2; }
static int syn_soon(const struct synth *s) { return s->mod != SYN_AWAY || clock_ms() - s->away_ms < 3000; }
static __attribute__((noinline)) int syn_wait(const struct synth *s)
{
    for (int i = 0; i < 400 && !syn_here(s); i++) {
        if (task_in_main() || !syn_soon(s)) return 0;
        task_sleep_ms(10);
    }
    return syn_here(s);
}
static long syn_go(struct synth *s, const void *fn, long a, long b, long c, long d)
{
    if (!syn_here(s) && !syn_wait(s)) return -ENODEV;
    __atomic_add_fetch(&s->busy, 1, __ATOMIC_SEQ_CST);
    long r = mod_call(s->mod, fn, a, b, c, d);
    __atomic_sub_fetch(&s->busy, 1, __ATOMIC_SEQ_CST);
    /* the live module crashed in this call: "interrupted", so the program asks its next instance again
     * (dv-compositor does, and the windows stay).  Once a minute: a request that always crashes fails. */
    uint64_t now = r == -EFAULT && !syn_here(s) ? clock_ms() : 0;
    if (!now || (s->int_ms && now - s->int_ms < 60000)) return r;
    s->int_ms = now;
    return -EINTR;
}
static ssize_t syn_read(struct synth *s, void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    if (!s->ops->read) return 0;
    if (!s->mod) return s->ops->read(ctx, buf, n, off, flags);
    struct syn_rw a = { s->ops, ctx, buf, n, off, flags, 0 };
    return (ssize_t)syn_go(s, (const void *)(uintptr_t)syn_rw_call, (long)(uintptr_t)&a, 0, 0, 0);
}
static ssize_t syn_write(struct synth *s, void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    if (!s->ops->write) return -EINVAL;
    if (!s->mod) return s->ops->write(ctx, buf, n, off, flags);
    struct syn_rw a = { s->ops, ctx, (void *)(uintptr_t)buf, n, off, flags, 1 };
    return (ssize_t)syn_go(s, (const void *)(uintptr_t)syn_rw_call, (long)(uintptr_t)&a, 0, 0, 0);
}
static int syn_open(struct synth *s, int flags)
{
    if (!s->ops->open) return 0;
    if (!s->mod) return s->ops->open(s->ctx, flags);
    return (int)syn_go(s, (const void *)(uintptr_t)s->ops->open, (long)(uintptr_t)s->ctx, flags, 0, 0);
}
static void *syn_open_priv(struct synth *s, int flags, int *rc)
{
    if (!s->mod) return s->ops->open_priv(s->ctx, flags, rc);
    long r = syn_go(s, (const void *)(uintptr_t)s->ops->open_priv, (long)(uintptr_t)s->ctx, flags, (long)(uintptr_t)rc, 0);
    if (r == -EFAULT || r == -ENODEV) { *rc = (int)r; return 0; }
    return (void *)(uintptr_t)r;
}
static void syn_close(struct synth *s, void *ctx)
{
    if (!s->ops->close) return;
    if (!s->mod) s->ops->close(ctx);
    else syn_go(s, (const void *)(uintptr_t)s->ops->close, (long)(uintptr_t)ctx, 0, 0, 0);
}
static int syn_ioctl(struct synth *s, void *ctx, uint32_t req, void *arg)
{
    if (!s->mod) return s->ops->ioctl(ctx, req, arg);
    return (int)syn_go(s, (const void *)(uintptr_t)s->ops->ioctl, (long)(uintptr_t)ctx, req, (long)(uintptr_t)arg, 0);
}
static int syn_poll(struct synth *s, void *ctx)
{
    if (!s->mod) return s->ops->poll(ctx);
    if (!syn_here(s) && syn_soon(s)) return 0;       /* nothing yet; a poll never waits here */
    int r = (int)syn_go(s, (const void *)(uintptr_t)s->ops->poll, (long)(uintptr_t)ctx, 0, 0, 0);
    return r < 0 ? sg_poll(0) : r;
}
static uint64_t syn_size(struct synth *s)
{
    if (!s->mod) return s->ops->size(s->ctx);
    long r = syn_go(s, (const void *)(uintptr_t)s->ops->size, (long)(uintptr_t)s->ctx, 0, 0, 0);
    return r < 0 && r >= -4095 ? 0 : (uint64_t)r;
}
static void synth_free(struct synth *s)
{
    if (s->mod)
        for (struct synth **pp = &synth_mods; *pp; pp = &(*pp)->mnext)
            if (*pp == s) { *pp = s->mnext; break; }
    kmfree(s->name);
    kmfree(s);
}
/* a module went away (unload, reload, crash): its nodes leave the tree; open files get -ENODEV */
static void synth_mod_gone(struct module *m, int handover)
{
    int n = 0;
    if (mod_live_state(m) && (handover || mod_live_state(m) == 2)) {     /* its next instance takes them over */
        for (struct synth *s = synth_mods; s; s = s->mnext)
            if (s->mod == m) { s->mod = SYN_AWAY; s->away_ms = clock_ms(); }
        return;
    }
    for (struct synth *s = synth_mods; s; s = s->mnext) {
        if (s->mod != m) continue;
        s->ops = &synth_gone_ops;
        s->ctx = 0;
        n++;
    }
    uint64_t t0 = clock_ms();                    /* calls still running on other CPUs */
    for (struct synth *s = synth_mods; s; s = s->mnext)
        while (s->mod == m && __atomic_load_n(&s->busy, __ATOMIC_SEQ_CST) && clock_ms() - t0 < 2000) {
            if (task_in_main()) __asm__ volatile ("pause");
            else task_yield();
        }
    for (struct synth **pp = &synth_mods; *pp;) {
        struct synth *s = *pp;
        if (s->mod != m) { pp = &s->mnext; continue; }
        if (!s->unlinked) {
            struct synth **q = &s->parent->child;
            while (*q && *q != s) q = &(*q)->next;
            if (*q) *q = s->next;
            s->unlinked = 1;
        }
        s->mod = 0;
        *pp = s->mnext;
        if (!s->opens) { kmfree(s->name); kmfree(s); }
    }
    if (n) klog(KLOG_INFO, "vfs: %s's %d device and status files are gone", mod_name(m), n);
}

static struct synth *synth_child(struct synth *s, const char *n, size_t l)
{
    for (struct synth *c = s ? s->child : 0; c; c = c->next)
        if (strlen(c->name) == l && !memcmp(c->name, n, l)) return c;
    return 0;
}

/* ---------------------------------------------------------------- mounts */
static struct vfs_mnt *mnt_at(const char *path)
{
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && !mnts[i].dead && !strcmp(mnts[i].target, path)) return &mnts[i];
    return 0;
}
static struct vfs_mnt *root_mnt(void) { return mnt_at("/"); }
int vfs_root_kind(void) { return root_kind; }

/* -------------------------------------------------------------- walking */
struct vres {
    struct vfs_mnt *m;          /* real node: m && exists */
    uint64_t ino;
    int exists;                 /* the final node exists (real or synthetic) */
    struct synth *s;            /* the synthetic node at this path, or 0 */
    struct vfs_mnt *pm;         /* parent (want_parent) */
    uint64_t pino;
    struct synth *ps;
    const char *name;           /* last component, inside path[] */
    size_t nlen;
    char path[VFS_PATH_MAX];    /* normalised absolute path */
};

/* lexical normalisation of an absolute path into out: -EINVAL, -ENAMETOOLONG */
static int normalise(const char *in, char *out)
{
    if (!in || in[0] != '/') return -EINVAL;
    size_t o = 0;
    out[o++] = '/';
    while (*in) {
        while (*in == '/') in++;
        if (!*in) break;
        const char *c = in;
        while (*in && *in != '/') in++;
        size_t l = (size_t)(in - c);
        if (l > VFS_NAME_MAX) return -ENAMETOOLONG;
        if (l == 1 && c[0] == '.') continue;
        if (l == 2 && c[0] == '.' && c[1] == '.') {
            while (o > 1 && out[o - 1] != '/') o--;     /* drop the last name */
            if (o > 1) o--;                             /* and the slash before it */
            continue;
        }
        if (o + l + 2 >= VFS_PATH_MAX) return -ENAMETOOLONG;
        if (o > 1) out[o++] = '/';
        memcpy(out + o, c, l);
        o += l;
    }
    out[o] = 0;
    return 0;
}

static int is_dir_real(struct vfs_mnt *m, uint64_t ino)
{
    struct vfs_stat st;
    return m && m->ops && m->ops->getattr(m, ino, &st) == 0 && S_ISDIR(st.mode);
}

#define W_PARENT 1     /* fill the parent fields; the final node may be missing */
#define W_NOFOLLOW 2   /* do not follow a final symlink */
/* p1-exec-vfs: a step of the walk asked the file system three times for the attributes (is the node a
 * directory: twice; is the next one a symlink) and once for the name: four calls, each with the file system's lock,
 * ~3.7 us a step on the test PC's ext4.  The answer of the symlink check says whether the next node is a directory, and
 * the second question is the first again: now one getattr and one lookup a step.  dir_known: is_dir_real of (r->m,
 * r->ino), -1 not asked yet. */
DV_INUSE_OK(walk, "p1-exec-vfs: fewer getattr calls; no new state, old and new walks side by side are fine");
static int walk(const char *path, int fl, struct vres *r)
{
    char *buf = kmalloc(VFS_PATH_MAX * 2);
    if (!buf) return -ENOMEM;
    char *tmp = buf + VFS_PATH_MAX;
    int rc = normalise(path, buf), links = 0, dir_known;
    if (rc) goto out;
restart:
    dir_known = -1;
    memset(r, 0, offsetof(struct vres, path));
    r->path[0] = '/'; r->path[1] = 0;
    r->m = root_mnt();
    r->ino = r->m ? r->m->root : 0;
    if (r->m && !r->m->ops) r->m = 0;
    r->s = &synth_root;
    r->exists = 1;
    const char *p = buf;
    size_t plen = 1;
    while (*p == '/') p++;
    if (!*p && (fl & W_PARENT)) { rc = -EBUSY; goto out; }        /* "/" has no parent */
    while (*p) {
        const char *c = p;
        while (*p && *p != '/') p++;
        size_t l = (size_t)(p - c);
        while (*p == '/') p++;
        int last = !*p;
        if (r->s && r->s->ops) { rc = -ENOTDIR; goto out; }         /* a synthetic leaf */
        if (r->m && !r->s && dir_known < 0) dir_known = is_dir_real(r->m, r->ino);
        if (r->m && !r->s && !dir_known) { rc = -ENOTDIR; goto out; }   /* r->s first (no disk) */
        if (last && (fl & W_PARENT)) {
            r->pm = r->m; r->pino = r->ino; r->ps = r->s;
        }
        struct synth *sc = synth_child(r->s, c, l);
        struct vfs_mnt *cm = 0;
        uint64_t cino = 0;
        if (plen + l + 2 >= VFS_PATH_MAX) { rc = -ENAMETOOLONG; goto out; }
        if (plen > 1) r->path[plen++] = '/';
        memcpy(r->path + plen, c, l);
        plen += l;
        r->path[plen] = 0;
        struct vfs_mnt *mm = mnt_at(r->path);
        r->name = r->path + plen - l;
        r->nlen = l;
        /* the file system is not asked for a name that a mount or a synthetic
         * leaf hides, nor for /proc and /sys (the kernel's own): a /proc or /dev path read
         * by the main loop no longer waits for the root's disk lock */
        int kern_only = sc && r->s == &synth_root && S_ISDIR(sc->mode) &&
                        (!strcmp(sc->name, "proc") || !strcmp(sc->name, "sys"));
        if (r->m && !mm && !(sc && sc->ops) && !kern_only && dir_known < 0) dir_known = is_dir_real(r->m, r->ino);
        if (r->m && !mm && !(sc && sc->ops) && !kern_only && dir_known) {
            if (r->m->dead) { rc = -EIO; goto out; }
            if (r->m->ops->lookup(r->m, r->ino, c, l, &cino) == 0) cm = r->m;
        }
        if (mm) {
            if (mm->ops) { cm = mm; cino = mm->root; }
            else cm = 0;                                             /* devfs/proc: synthetic only */
        }
        if (sc && sc->ops) cm = 0;                                   /* a synthetic leaf hides it */
        if (!sc && !cm && !(mm && !mm->ops)) {
            if (last && (fl & W_PARENT)) { r->m = 0; r->s = 0; r->exists = 0; rc = 0; goto out; }
            rc = -ENOENT;
            goto out;
        }
        int next_known = -1;                                         /* p1-exec-vfs: is_dir_real of (cm, cino) */
        if ((cm || (sc && S_ISLNK(sc->mode))) && (!last || !(fl & W_NOFOLLOW))) {
            struct vfs_stat st;
            ssize_t n = -EINVAL;
            int islnk = 0;
            if (sc && S_ISLNK(sc->mode)) {                           /* a synthetic link */
                islnk = 1;
                if (sc->ops && sc->ops->read) n = sc->ops->read(sc->ctx, tmp, VFS_PATH_MAX - 1, 0, 0);
            } else if (cm->ops->getattr(cm, cino, &st) == 0) {
                if (S_ISLNK(st.mode)) {
                    islnk = 1;
                    n = cm->ops->readlink(cm, cino, tmp, VFS_PATH_MAX - 1);
                } else next_known = S_ISDIR(st.mode);
            } else next_known = 0;                                   /* as is_dir_real says when getattr fails */
            if (islnk) {
                if (++links > 8) { rc = -ELOOP; goto out; }
                if (n < 0) { rc = (int)n; goto out; }
                if (n == 0) { rc = -ENOENT; goto out; }
                tmp[n] = 0;
                /* new path = (target absolute ? target : dir/target) + "/" + rest */
                char *np = kmalloc(VFS_PATH_MAX);
                if (!np) { rc = -ENOMEM; goto out; }
                size_t dl = plen - l;
                if (tmp[0] == '/') ksnprintf(np, VFS_PATH_MAX, "%s/%s", tmp, p);
                else ksnprintf(np, VFS_PATH_MAX, "%.*s/%s/%s", (int)dl, r->path, tmp, p);
                rc = normalise(np, buf);
                kmfree(np);
                if (rc) goto out;
                goto restart;
            }
        }
        r->m = cm;
        r->ino = cino;
        r->s = sc;
        dir_known = cm && cm->ops ? next_known : -1;
    }
    rc = 0;
out:
    kmfree(buf);
    return rc;
}

/* ----------------------------------------------------------- attributes */
static void synth_stat(struct synth *s, struct vfs_stat *st)
{
    memset(st, 0, sizeof *st);
    st->ino = (uintptr_t)s;
    st->mode = s->mode;
    st->nlink = S_ISDIR(s->mode) ? 2 : 1;
    st->rdev = s->rdev;
    st->blksize = 4096;
    if (s->ops && s->ops->size) st->size = syn_size(s);
}

static int res_stat(struct vres *r, struct vfs_stat *st)
{
    if (r->s && (r->s->ops || !r->m)) { synth_stat(r->s, st); return 0; }
    if (!r->m) return -ENOENT;
    int rc = r->m->ops->getattr(r->m, r->ino, st);
    if (!rc) st->dev = (uint32_t)r->m->id;
    return rc;
}

int vfs_stat(const char *path, struct vfs_stat *st)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, 0, r);
    if (!rc) rc = res_stat(r, st);
    kmfree(r);
    return rc;
}
int vfs_lstat(const char *path, struct vfs_stat *st)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, W_NOFOLLOW, r);
    if (!rc) rc = res_stat(r, st);
    kmfree(r);
    return rc;
}

/* --------------------------------------------------------------- handles */
struct vfs_file {
    struct vfs_mnt *m;
    uint64_t ino;
    struct synth *s;           /* synthetic leaf (ops) or synthetic directory */
    int flags, isdir;
    uint64_t pos;
    /* readdir */
    int phase;
    uint64_t cookie;
    struct synth *snext;
    void *priv;                /* the node's per-open context (open_priv), else 0 */
};
#define FCTX(f) ((f)->priv ? (f)->priv : (f)->s->ctx)

static int writable(struct vfs_mnt *m)
{
    if (!m) return -EROFS;
    if (m->dead) return -EIO;
    return (m->flags & VFS_MNT_RDONLY) ? -EROFS : 0;
}

/* a file system that keeps a deleted file until its last close (ext4: the hooks "opened" and "closed") hears of both */
static void mnt_tell(struct vfs_mnt *m, uint64_t ino, const char *what)
{
    const void *h = m->owner && !m->dead ? mod_hook(m->owner, what) : 0;
    if (h) mod_call(m->owner, h, (long)(uintptr_t)m, (long)ino, 0, 0);
}

vfs_file *vfs_open(const char *path, int flags, uint32_t mode, int *err)
{
    struct vres *r = kmalloc(sizeof *r);
    vfs_file *f = 0;
    int rc;
    if (!r) { rc = -ENOMEM; goto out; }
    int acc = flags & O_ACCMODE;
    rc = walk(path, W_PARENT | ((flags & O_NOFOLLOW) ? W_NOFOLLOW : 0), r);
    if (rc == -EBUSY) rc = walk(path, 0, r);                  /* "/" itself */
    if (rc) goto out;
    if (r->exists && (flags & O_CREAT) && (flags & O_EXCL)) { rc = -EEXIST; goto out; }
    if (!r->exists) {
        if (!(flags & O_CREAT)) { rc = -ENOENT; goto out; }
        if (!r->pm) { rc = r->ps ? -EROFS : -ENOENT; goto out; }
        if ((rc = writable(r->pm))) goto out;
        uint64_t ino;
        rc = r->pm->ops->create(r->pm, r->pino, r->name, r->nlen, S_IFREG | (mode & 07777), 0, &ino);
        if (rc) goto out;
        r->m = r->pm; r->ino = ino; r->s = 0;
    }
    f = kzalloc(sizeof *f);
    if (!f) { rc = -ENOMEM; goto out; }
    f->flags = flags;
    if (r->s && (r->s->ops || !r->m)) {
        if (S_ISLNK(r->s->mode)) { rc = -ELOOP; goto bad; }        /* O_NOFOLLOW on a synthetic link */
        f->s = r->s;
        f->isdir = !r->s->ops;
        if (f->s->ops && f->s->ops->open_priv) {
            rc = -ENOMEM;
            if (!(f->priv = syn_open_priv(f->s, flags, &rc))) goto bad;
        } else if (f->s->ops && (rc = syn_open(f->s, flags))) goto bad;
    } else {
        struct vfs_stat st;
        f->m = r->m; f->ino = r->ino; f->s = r->s;
        if ((rc = r->m->ops->getattr(r->m, r->ino, &st))) goto bad;
        f->isdir = S_ISDIR(st.mode);
        if (S_ISLNK(st.mode)) { rc = -ELOOP; goto bad; }
        if (f->isdir && acc != O_RDONLY) { rc = -EISDIR; goto bad; }
        if ((flags & O_DIRECTORY) && !f->isdir) { rc = -ENOTDIR; goto bad; }
        if (acc != O_RDONLY && (rc = writable(f->m))) goto bad;
        if ((flags & O_TRUNC) && acc != O_RDONLY && st.size && (rc = f->m->ops->truncate(f->m, f->ino, 0)))
            goto bad;
        f->m->nopen++;
        ramfs_file_open(f->m, f->ino);          /* ramfs keeps an open node past unlink */
        mnt_tell(f->m, f->ino, "opened");
    }
    if ((flags & O_DIRECTORY) && !f->isdir) { rc = -ENOTDIR; goto bad; }
    if (f->s) f->s->opens++;
    goto out;
bad:
    if (f->priv) syn_close(f->s, f->priv);
    kmfree(f);
    f = 0;
out:
    kmfree(r);
    if (err) *err = f ? 0 : rc;
    return f;
}

int vfs_close(vfs_file *f)
{
    if (!f) return -EBADF;
    if (f->m) {
        ramfs_file_close(f->m, f->ino);         /* a node unlinked while open goes now */
        mnt_tell(f->m, f->ino, "closed");
        f->m->nopen--;
        if (f->m->dead && f->m->nopen <= 0 && f->m->used) mnt_release(f->m);   /* its last file */
    } else if (f->s && f->s->ops) syn_close(f->s, FCTX(f));
    if (f->s && --f->s->opens <= 0 && f->s->unlinked) synth_free(f->s);    /* removed while open */
    kmfree(f);
    return 0;
}

ssize_t vfs_pread(vfs_file *f, void *buf, size_t n, uint64_t off)
{
    if (!f) return -EBADF;
    if ((f->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    if (f->isdir) return -EISDIR;
    if (!f->m) return syn_read(f->s, FCTX(f), buf, n, off, f->flags);
    if (f->m->dead) return -EIO;
    return f->m->ops->read(f->m, f->ino, buf, n, off);
}
ssize_t vfs_pwrite(vfs_file *f, const void *buf, size_t n, uint64_t off)
{
    if (!f) return -EBADF;
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (f->isdir) return -EISDIR;
    if (!f->m) return syn_write(f->s, FCTX(f), buf, n, off, f->flags);
    int rc = writable(f->m);
    if (rc) return rc;
    return f->m->ops->write(f->m, f->ino, buf, n, off);
}
ssize_t vfs_read(vfs_file *f, void *buf, size_t n)
{
    ssize_t r = vfs_pread(f, buf, n, f ? f->pos : 0);
    if (r > 0) f->pos += (uint64_t)r;
    return r;
}
ssize_t vfs_write(vfs_file *f, const void *buf, size_t n)
{
    if (f && (f->flags & O_APPEND) && f->m) {
        struct vfs_stat st;
        if (f->m->ops->getattr(f->m, f->ino, &st) == 0) f->pos = st.size;
    }
    ssize_t r = vfs_pwrite(f, buf, n, f ? f->pos : 0);
    if (r > 0) f->pos += (uint64_t)r;
    return r;
}
int64_t vfs_seek(vfs_file *f, int64_t off, int whence)
{
    if (!f) return -EBADF;
    if (!f->m && f->s && f->s->ops && !f->s->ops->size) return -ESPIPE;
    int64_t base = 0;
    if (whence == SEEK_CUR) base = (int64_t)f->pos;
    else if (whence == SEEK_END) {
        struct vfs_stat st;
        int rc = vfs_fstat(f, &st);
        if (rc) return rc;
        base = (int64_t)st.size;
    } else if (whence != SEEK_SET) return -EINVAL;
    if (base + off < 0) return -EINVAL;
    f->pos = (uint64_t)(base + off);
    if (f->isdir && !off && whence == SEEK_SET) { f->phase = 0; f->cookie = 0; f->snext = 0; }
    return (int64_t)f->pos;
}
int vfs_fstat(vfs_file *f, struct vfs_stat *st)
{
    if (!f) return -EBADF;
    if (!f->m) { synth_stat(f->s, st); return 0; }
    int rc = f->m->ops->getattr(f->m, f->ino, st);
    if (!rc) st->dev = (uint32_t)f->m->id;
    return rc;
}
int vfs_ftruncate(vfs_file *f, uint64_t len)
{
    if (!f || !f->m || (f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (f->isdir) return -EISDIR;
    int rc = writable(f->m);
    return rc ? rc : f->m->ops->truncate(f->m, f->ino, len);
}
/* the swap file (disk_int.h's prealloc and bmap) */
int vfs_prealloc(vfs_file *f, uint64_t len)
{
    if (!f || !f->m || (f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (f->isdir) return -EISDIR;
    int rc = writable(f->m);
    if (rc) return rc;
    return f->m->ops->prealloc ? f->m->ops->prealloc(f->m, f->ino, len) : -EOPNOTSUPP;
}
int vfs_bmap(vfs_file *f, uint64_t off, blk_dev **dev, uint64_t *lba, uint64_t *bytes)
{
    if (!f || !f->m) return -EBADF;
    if (f->isdir) return -EISDIR;
    if (!f->m->ops->bmap || !f->m->dev) return -EOPNOTSUPP;
    *dev = f->m->dev;
    return f->m->ops->bmap(f->m, f->ino, off, lba, bytes);
}
/* fsync on XFS is xfs_fsync (one file's commit, not a whole sync);
 * XFS is a module, so a file system module may name a hook
 * "fsync" (m, ino) for that */
int vfs_fsync(vfs_file *f)
{
    if (!f) return -EBADF;
    if (f->m && f->m->ops->sync && !(f->m->flags & VFS_MNT_RDONLY)) {
        const void *h = f->m->owner ? mod_hook(f->m->owner, "fsync") : 0;
        if (h) return (int)mod_call(f->m->owner, h, (long)(uintptr_t)f->m, (long)f->ino, 0, 0);
        return f->m->ops->sync(f->m);
    }
    return 0;
}
int vfs_ioctl(vfs_file *f, uint32_t req, void *arg)
{
    if (!f) return -EBADF;
    if (!f->m && f->s && f->s->ops && f->s->ops->ioctl) return syn_ioctl(f->s, FCTX(f), req, arg);
    return -ENOTTY;
}
int vfs_poll(vfs_file *f)
{
    if (f && !f->m && f->s && f->s->ops && f->s->ops->poll) return syn_poll(f->s, FCTX(f));
    return VFS_POLLIN | VFS_POLLOUT;
}

int vfs_readdir(vfs_file *f, struct vfs_dirent *out)
{
    if (!f) return -EBADF;
    if (!f->isdir) return -ENOTDIR;
    for (;;) {
        switch (f->phase) {
        case 0: case 1:
            out->ino = f->m ? f->ino : (uintptr_t)f->s;
            out->type = VFS_DT_DIR;
            strlcpy(out->name, f->phase ? ".." : ".", sizeof out->name);
            f->phase++;
            return 1;
        case 2:
            if (f->m) {
                int rc = f->m->ops->readdir(f->m, f->ino, &f->cookie, out);
                if (rc < 0) return rc;
                if (rc > 0) {
                    if (f->s && synth_child(f->s, out->name, strlen(out->name))) continue;   /* hidden */
                    return 1;
                }
            }
            f->phase = 3;
            f->snext = f->s ? f->s->child : 0;
            continue;
        case 3:
            if (!f->snext) return 0;
            out->ino = (uintptr_t)f->snext;
            out->type = S_ISDIR(f->snext->mode) ? VFS_DT_DIR : S_ISCHR(f->snext->mode) ? VFS_DT_CHR :
                        S_ISBLK(f->snext->mode) ? VFS_DT_BLK : S_ISLNK(f->snext->mode) ? VFS_DT_LNK : VFS_DT_REG;
            strlcpy(out->name, f->snext->name, sizeof out->name);
            f->snext = f->snext->next;
            return 1;
        default:
            return 0;
        }
    }
}

/* ---------------------------------------------------------- path calls */
/* walk to the parent of path: -EEXIST etc. are the caller's to decide */
static struct vres *walk_parent(const char *path, int *rc, int fl)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) { *rc = -ENOMEM; return 0; }
    *rc = walk(path, W_PARENT | fl, r);
    if (*rc) { kmfree(r); return 0; }
    return r;
}

static int do_create(const char *path, uint32_t mode, const char *target)
{
    int rc;
    struct vres *r = walk_parent(path, &rc, W_NOFOLLOW);
    if (!r) return rc;
    if (r->exists) rc = -EEXIST;
    else if (!r->pm) rc = r->ps ? -EROFS : -ENOENT;
    else if (!(rc = writable(r->pm))) {
        uint64_t ino;
        rc = r->pm->ops->create(r->pm, r->pino, r->name, r->nlen, mode, target, &ino);
    }
    kmfree(r);
    return rc;
}

int vfs_mkdir(const char *path, uint32_t mode) { return do_create(path, S_IFDIR | (mode & 07777), 0); }

int vfs_mkdir_p(const char *path, uint32_t mode)
{
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    int rc = normalise(path, b);
    for (char *p = b + 1; !rc; p++) {
        if (*p == '/' || !*p) {
            char c = *p;
            *p = 0;
            struct vfs_stat st;
            rc = vfs_stat(b, &st);
            if (rc == -ENOENT) rc = vfs_mkdir(b, mode);
            else if (!rc && !S_ISDIR(st.mode)) rc = -ENOTDIR;
            *p = c;
            if (!c) break;
        }
    }
    kmfree(b);
    return rc;
}

int vfs_symlink(const char *target, const char *linkpath) { return do_create(linkpath, S_IFLNK | 0777, target); }

static int do_remove(const char *path, int is_rmdir)
{
    int rc;
    struct vres *r = walk_parent(path, &rc, W_NOFOLLOW);
    if (!r) return rc;
    if (!r->exists) rc = -ENOENT;
    else if (r->s && !r->m) rc = -EPERM;                            /* synthetic */
    else if (mnt_at(r->path)) rc = -EBUSY;                          /* a mount point */
    else if (!r->pm || r->pm != r->m) rc = -EBUSY;
    else if (!(rc = writable(r->pm)))
        rc = r->pm->ops->unlink(r->pm, r->pino, r->name, r->nlen, is_rmdir);
    kmfree(r);
    return rc;
}
int vfs_unlink(const char *path) { return do_remove(path, 0); }
int vfs_rmdir(const char *path) { return do_remove(path, 1); }

int vfs_rename(const char *from, const char *to)
{
    int rc;
    struct vres *a = walk_parent(from, &rc, W_NOFOLLOW), *b = 0;
    if (!a) return rc;
    b = walk_parent(to, &rc, W_NOFOLLOW);
    if (!b) goto out;
    size_t la = strlen(a->path);
    if (!a->exists) rc = -ENOENT;
    else if ((a->s && !a->m) || (b->s && !b->m && b->exists)) rc = -EPERM;
    else if (mnt_at(a->path) || mnt_at(b->path)) rc = -EBUSY;
    else if (!b->pm) rc = b->ps ? -EROFS : -ENOENT;
    else if (a->pm != b->pm) rc = -EXDEV;
    else if (!strcmp(a->path, b->path)) rc = 0;
    else if (!strncmp(b->path, a->path, la) && b->path[la] == '/') rc = -EINVAL;
    else if (!(rc = writable(a->pm)))
        rc = a->pm->ops->rename(a->pm, a->pino, a->name, a->nlen, b->pino, b->name, b->nlen);
out:
    kmfree(a);
    kmfree(b);
    return rc;
}

static int set_attr(const char *path, int what, uint32_t mode, int64_t mtime)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, 0, r);
    if (!rc && !r->m) rc = -EPERM;
    if (!rc && !(rc = writable(r->m))) rc = r->m->ops->setattr(r->m, r->ino, what, mode, mtime);
    kmfree(r);
    return rc;
}
int vfs_chmod(const char *path, uint32_t mode) { return set_attr(path, VFS_SET_MODE, mode, 0); }
int vfs_utime(const char *path, int64_t mtime) { return set_attr(path, VFS_SET_MTIME, 0, mtime); }
/* ext4-chown: a file's owner, for linux.ko's chown calls (found by name, kexports_add.c).  setattr takes it as
 * VFS_SET_OWNER with the uid in `mode` and the gid in `mtime`; (uint32_t)-1 leaves that one.  ext4 keeps it; the file
 * systems that know only VFS_SET_MODE and VFS_SET_MTIME change nothing */
#ifndef VFS_SET_OWNER
#define VFS_SET_OWNER 4
#endif
int vfs_chown(const char *path, uint32_t uid, uint32_t gid);
int vfs_chown(const char *path, uint32_t uid, uint32_t gid) { return set_attr(path, VFS_SET_OWNER, uid, (int64_t)gid); }

int vfs_truncate(const char *path, uint64_t len)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, 0, r);
    struct vfs_stat st;
    if (!rc && !r->m) rc = -EINVAL;
    if (!rc) rc = r->m->ops->getattr(r->m, r->ino, &st);
    if (!rc && S_ISDIR(st.mode)) rc = -EISDIR;
    if (!rc && !(rc = writable(r->m))) rc = r->m->ops->truncate(r->m, r->ino, len);
    kmfree(r);
    return rc;
}

ssize_t vfs_readlink(const char *path, char *buf, size_t cap)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, W_NOFOLLOW, r);
    struct vfs_stat st;
    ssize_t n = rc;
    if (!rc && r->s && S_ISLNK(r->s->mode))                          /* a synthetic link */
        n = r->s->ops && r->s->ops->read ? r->s->ops->read(r->s->ctx, buf, cap, 0, 0) : -EINVAL;
    else if (!rc && !r->m) n = -EINVAL;
    else if (!rc && (rc = r->m->ops->getattr(r->m, r->ino, &st))) n = rc;
    else if (!rc && !S_ISLNK(st.mode)) n = -EINVAL;
    else if (!rc) n = r->m->ops->readlink(r->m, r->ino, buf, cap);
    kmfree(r);
    return n;
}


int vfs_read_all(const char *path, void **data, size_t *len, size_t max)
{
    int rc;
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &rc);
    if (!f) return rc;
    struct vfs_stat st;
    if ((rc = vfs_fstat(f, &st))) goto out;
    if (f->isdir) { rc = -EISDIR; goto out; }
    size_t cap = st.size ? (size_t)st.size + 1 : 4096, n = 0;
    if (st.size > max) { rc = -EFBIG; goto out; }
    uint8_t *b = kmalloc(cap + 1);
    if (!b) { rc = -ENOMEM; goto out; }
    for (;;) {
        if (n == cap) {
            if (cap > max) { kmfree(b); rc = -EFBIG; goto out; }
            cap = cap * 2 > max + 1 ? max + 1 : cap * 2;
            uint8_t *nb = krealloc(b, cap + 1);
            if (!nb) { kmfree(b); rc = -ENOMEM; goto out; }
            b = nb;
        }
        ssize_t r = vfs_read(f, b + n, cap - n);
        if (r < 0) { kmfree(b); rc = (int)r; goto out; }
        if (!r) break;
        n += (size_t)r;
    }
    b[n] = 0;
    *data = b;
    *len = n;
    rc = 0;
out:
    vfs_close(f);
    return rc;
}

static int write_file(const char *path, const void *data, size_t len)
{
    int rc;
    vfs_file *f = vfs_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc);
    if (!f) return rc;
    size_t done = 0;
    while (done < len) {
        ssize_t w = vfs_write(f, (const uint8_t *)data + done, len - done);
        if (w <= 0) { rc = w ? (int)w : -EIO; break; }
        done += (size_t)w;
    }
    vfs_close(f);
    return done == len ? 0 : rc;
}

int vfs_write_all(const char *path, const void *data, size_t len)
{
    char *tmp = kmalloc(VFS_PATH_MAX);
    if (!tmp) return -ENOMEM;
    const char *slash = strrchr(path, '/');
    int rc;
    if (!slash) { kmfree(tmp); return -EINVAL; }
    ksnprintf(tmp, VFS_PATH_MAX, "%.*s/.%s.tmp", (int)(slash - path), path, slash + 1);
    rc = write_file(tmp, data, len);
    if (!rc) rc = vfs_rename(tmp, path);
    if (rc) { vfs_unlink(tmp); rc = write_file(path, data, len); }
    kmfree(tmp);
    return rc;
}

/* ------------------------------------------------------------- mounting */
static int synth_dir(const char *path)
{
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    int rc = normalise(path, b);
    struct synth *s = &synth_root;
    const char *p = b + 1;
    while (!rc && *p) {
        const char *c = p;
        while (*p && *p != '/') p++;
        size_t l = (size_t)(p - c);
        if (*p) p++;
        struct synth *x = synth_child(s, c, l);
        if (!x) {
            x = kzalloc(sizeof *x);
            if (x) x->name = kstrndup(c, l);
            if (!x || !x->name) { kmfree(x); rc = -ENOMEM; break; }
            x->mode = S_IFDIR | 0755;
            x->parent = s;
            struct synth **pp = &s->child;
            while (*pp && strcmp((*pp)->name, x->name) < 0) pp = &(*pp)->next;
            x->next = *pp;
            *pp = x;
        } else if (x->ops) rc = -ENOTDIR;
        s = x;
    }
    kmfree(b);
    return rc;
}

/* ------------------------------------------- file systems from modules (drvmod.h) */
#define FSTYPE_MAX 8
static struct { const struct vfs_fstype *t; struct module *owner; } fstypes[FSTYPE_MAX];
static const char *const fs_modules[] = { "xfs", "ext4", "vfat" };   /* tried when a removable disk shows up
                                                             * (XFS is a module too) */
/* the two an installed DeviOS runs from (new installs are ext4) */
static int fs_is_drive(const char *t) { return !strcmp(t, "xfs") || !strcmp(t, "ext4"); }

static void fstype_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = 0; i < FSTYPE_MAX; i++)
        if (fstypes[i].t && fstypes[i].owner == m) fstypes[i].t = 0, fstypes[i].owner = 0;
    for (int i = 0; i < MNT_MAX; i++)                  /* its exit left mounts behind (a crash): dead */
        if (mnts[i].used && mnts[i].owner == m) {
            mnts[i].owner = 0;
            mnts[i].dead = 1;
            char lp[48];
            klog(KLOG_WARN, "vfs: %s (%s) lost its file system driver: its files give errors", log_path(mnts[i].target, lp, sizeof lp),
                 mnts[i].fstype);
            if (!mnts[i].nopen) mnts[i].used = 0;
        }
}

int vfs_fstype_register(const struct vfs_fstype *t, struct module *owner)
{
    static int hooked;
    if (!hooked) hooked = mod_on_gone(fstype_mod_gone) == 0;
    int k = -1;
    for (int i = 0; i < FSTYPE_MAX; i++) {
        if (fstypes[i].t && !strcmp(fstypes[i].t->name, t->name)) return -EEXIST;
        if (!fstypes[i].t && k < 0) k = i;
    }
    if (k < 0) return -ENOSPC;
    fstypes[k].t = t;
    fstypes[k].owner = owner;
    klog(KLOG_INFO, "vfs: file system %s registered", t->name);
    return 0;
}

void vfs_fstype_unregister(const struct vfs_fstype *t)
{
    for (int i = 0; i < FSTYPE_MAX; i++)
        if (fstypes[i].t == t) fstypes[i].t = 0, fstypes[i].owner = 0;
}

static int fstype_find(const char *name)
{
    for (int i = 0; i < FSTYPE_MAX; i++)
        if (fstypes[i].t && !strcmp(fstypes[i].t->name, name)) return i;
    return -1;
}

/* the module of that name, when the type is not registered yet (once per boot and name) */
static int fstype_load(const char *name)
{
    static char tried[4][16];
    int k = fstype_find(name);
    if (k >= 0) return k;
    for (int i = 0; i < 4; i++) {
        if (!strcmp(tried[i], name)) return -1;
        if (!tried[i][0]) { strlcpy(tried[i], name, sizeof tried[i]); break; }
    }
    char msg[160];
    if (mod_load(name, 0, msg, sizeof msg)) {
        klog(KLOG_INFO, "vfs: no %s file system: %s", name, msg);
        return -1;
    }
    return fstype_find(name);
}

/* XFS is the module xfs (xfs_mod.c; the core's boot image
 * carries it).  What the core still calls in it goes through its hooks:
 * devupd.c's check after disk trouble (the format is ring 3's: mkfs_xfs.h). */
int xfs_check_disk(uint32_t *checked, char *why, size_t cap)
{
    struct vfs_mnt *r = root_mnt();                     /* the driver the root has, XFS or ext4 */
    struct module *m = r && fs_is_drive(r->fstype) ? r->owner : mod_find("xfs");
    const void *h = m ? mod_hook(m, "check_disk") : 0;
    *checked = 0;
    if (!h) return 0;                                   /* no XFS driver: no XFS mounted to check */
    return (int)mod_call(m, h, (long)(uintptr_t)checked, (long)(uintptr_t)why, (long)cap, 0);
}

int vfs_fstype_probe(const char *name, blk_dev *d, char *buf, size_t cap)
{
    int k = fstype_load(name);
    if (k < 0 || !fstypes[k].t->probe) return -ENODEV;
    return fstypes[k].t->probe(d, buf, cap);
}

int vfs_fstype_open_files(const char *name)
{
    int n = 0;
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && !strcmp(mnts[i].fstype, name)) n += mnts[i].nopen;
    return n;
}

/* storage: the log names no volume.  A folder below /media or /mnt is named after a volume's label or by the
 * owner (/media/<label>, netmount's /mnt/NAME), so the log gets "/media/(a volume)" for it; a device's own name (the
 * automount's /media/sdb1) and the installer's /mnt/install-* stay as they are */
static const char *log_path(const char *t, char *buf, size_t cap)
{
    const char *rest = !strncmp(t, "/media/", 7) ? t + 7 : !strncmp(t, "/mnt/", 5) ? t + 5 : 0;
    if (!rest || !*rest || blk_find(rest) || !strncmp(rest, "install-", 8)) return t;
    ksnprintf(buf, cap, "%.*s(a volume)", (int)(rest - t), t);
    return buf;
}

/* a mount slot is free again: its file system module is not held any more */
static void mnt_release(struct vfs_mnt *m)
{
    m->used = 0;
    if (m->owner) mod_put(m->owner);
    m->owner = 0;
}

int vfs_mount(const char *source, const char *target, const char *fstype, uint32_t flags)
{
    struct vfs_mnt *m = 0;
    char *t = kmalloc(VFS_PATH_MAX);
    int rc;
    if (!t) return -ENOMEM;
    if ((rc = normalise(target, t))) goto out;
    if (strlen(t) >= sizeof m->target) { rc = -ENAMETOOLONG; goto out; }
    if (mnt_at(t)) { rc = -EBUSY; goto out; }
    if (strcmp(t, "/")) {
        struct vfs_stat st;
        if ((rc = vfs_stat(t, &st))) goto out;
        if (!S_ISDIR(st.mode)) { rc = -ENOTDIR; goto out; }
    }
    for (int i = 0; i < MNT_MAX && !m; i++) if (!mnts[i].used) m = &mnts[i];
    if (!m) { rc = -ENOSPC; goto out; }
    memset(m, 0, sizeof *m);
    strlcpy(m->target, t, sizeof m->target);
    strlcpy(m->source, source ? source : "none", sizeof m->source);
    strlcpy(m->fstype, fstype, sizeof m->fstype);
    m->flags = flags;
    blk_dev *dev = source && strcmp(source, "none") ? blk_find(source) : 0;
    m->dev = dev;
    if (!strcmp(fstype, "ramfs") || !strcmp(fstype, "tmpfs")) rc = ramfs_mount(m);
    else if (!strcmp(fstype, "devfs") || !strcmp(fstype, "proc") || !strcmp(fstype, "synth")) rc = synth_dir(t);
    else if (!dev) rc = -ENODEV;
    else {                                             /* a module's (vfat) */
        int k = fstype_load(fstype);
        if (k < 0) rc = -ENODEV;
        else {
            m->flags |= fstypes[k].t->flags;
            rc = (int)mod_call(fstypes[k].owner, (const void *)(uintptr_t)fstypes[k].t->mount,    /* a crash in it: */
                               (long)(uintptr_t)m, (long)(uintptr_t)dev, 0, 0);                   /* not mounted, no panic */
            if (!rc && (m->owner = fstypes[k].owner)) mod_get(m->owner);
        }
    }
    if (rc) goto out;
    m->id = mnt_ids++;
    m->used = 1;
    char lp[48];
    klog(KLOG_INFO, "vfs: mounted %s on %s type %s (%s)", m->source, log_path(m->target, lp, sizeof lp), m->fstype,
         m->flags & VFS_MNT_RDONLY ? "ro" : "rw");
    if (fs_is_drive(fstype)) klog(KLOG_INFO, "%s: mounted %s on %s", m->fstype, m->source, log_path(m->target, lp, sizeof lp));
out:
    kmfree(t);
    return rc;
}

int vfs_umount(const char *target)
{
    char *t = kmalloc(VFS_PATH_MAX);
    if (!t) return -ENOMEM;
    int rc = normalise(target, t);
    struct vfs_mnt *m = rc ? 0 : mnt_at(t);
    kmfree(t);
    if (rc) return rc;
    if (!m) return -EINVAL;
    if (m->nopen > 0) return -EBUSY;
    size_t l = strlen(m->target);
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && &mnts[i] != m && !strncmp(mnts[i].target, m->target, l) &&
            (mnts[i].target[l] == '/' || l == 1))
            return -EBUSY;
    if (m->ops && m->ops->unmount && (rc = m->ops->unmount(m))) return rc;
    char lp[48];
    klog(KLOG_INFO, "vfs: unmounted %s", log_path(m->target, lp, sizeof lp));
    mnt_release(m);
    return 0;
}

/* the installer enters the drive it installed with no restart
 * (install.c): the xfs or ext4 mount at newroot becomes "/".  /dev, /tmp, /media and
 * the other mounts keep their paths, so they move with it; the old root (the
 * boot medium) is unmounted, or, with files still open on it, kept out of
 * sight at /media/.install-medium.  0 or -errno. */
static void read_release(void);
int vfs_switch_root(const char *newroot)
{
    char *t = kmalloc(VFS_PATH_MAX);
    if (!t) return -ENOMEM;
    int rc = normalise(newroot, t);
    struct vfs_mnt *nm = rc ? 0 : mnt_at(t), *om = root_mnt();
    if (!rc && (!nm || !nm->ops || nm == om || !fs_is_drive(nm->fstype))) rc = -EINVAL;
    size_t l = rc ? 0 : strlen(t);
    for (int i = 0; !rc && i < MNT_MAX; i++)        /* nothing mounted inside the new root */
        if (mnts[i].used && &mnts[i] != nm && !strncmp(mnts[i].target, t, l) && mnts[i].target[l] == '/')
            rc = -EBUSY;
    if (!rc) {
        static const char *const dirs[] = { "/dev", "/tmp", "/media", "/proc", "/run", "/etc/devios",
                                            "/home/user", "/var/tmp" };
        char *d = kmalloc(VFS_PATH_MAX);
        if (!d) rc = -ENOMEM;
        for (size_t i = 0; d && i < KARRAY_SIZE(dirs); i++) {
            struct vfs_stat st;
            ksnprintf(d, VFS_PATH_MAX, "%s%s", t, dirs[i]);
            if (vfs_stat(d, &st)) vfs_mkdir_p(d, 0755);
        }
        kmfree(d);
    }
    if (rc) {
        kmfree(t);
        return rc;
    }
    char was[64];
    strlcpy(was, om ? om->source : "none", sizeof was);
    if (om) {
        if (om->nopen > 0 || (om->ops && om->ops->unmount && om->ops->unmount(om)))
            strlcpy(om->target, "/media/.install-medium", sizeof om->target);
        else mnt_release(om);
    }
    strlcpy(nm->target, "/", sizeof nm->target);
    root_kind = VFS_ROOT_XFS;
    klog(KLOG_NOTICE, "vfs: root is now %s %s (was %s %s)", nm->fstype, nm->source, was,
         om && om->used ? "kept at /media/.install-medium" : "unmounted");
    read_release();
    kmfree(t);
    return 0;
}

int vfs_mounts(struct vfs_mountinfo *out, int max)
{
    int n = 0;
    for (int i = 0; i < MNT_MAX; i++) {
        if (!mnts[i].used) continue;
        if (n < max) {
            strlcpy(out[n].source, mnts[i].source, sizeof out[n].source);
            strlcpy(out[n].target, mnts[i].target, sizeof out[n].target);
            strlcpy(out[n].fstype, mnts[i].fstype, sizeof out[n].fstype);
            out[n].flags = mnts[i].flags;
        }
        n++;
    }
    return n;
}

int vfs_statfs(const char *path, struct vfs_statfs *out)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, 0, r);
    memset(out, 0, sizeof *out);
    if (!rc) {
        /* the mount holding the path: the longest target that prefixes it */
        struct vfs_mnt *best = 0;
        for (int i = 0; i < MNT_MAX; i++) {
            size_t l = strlen(mnts[i].target);
            if (mnts[i].used && !strncmp(mnts[i].target, r->path, l) &&
                (r->path[l] == '/' || !r->path[l] || l == 1) && (!best || l > strlen(best->target)))
                best = &mnts[i];
        }
        if (r->s && !r->m) { out->bsize = 4096; strlcpy(out->fstype, "devfs", sizeof out->fstype); }
        else if (best && best->ops && best->ops->statfs) rc = best->ops->statfs(best, out);
        if (!rc && best && !out->fstype[0]) strlcpy(out->fstype, best->fstype, sizeof out->fstype);
    }
    kmfree(r);
    return rc;
}

int vfs_sync(void)
{
    int rc = 0;
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && mnts[i].ops && mnts[i].ops->sync && !(mnts[i].flags & VFS_MNT_RDONLY)) {
            int r = mnts[i].ops->sync(&mnts[i]);
            if (r) rc = r;
        }
    return rc;
}

/* the safe shutdown's step e (power.c).  Every mount on a
 * disk that is written: its sync (XFS: the superblock's counters, then the
 * disk's write cache), then read-only, so nothing is written after it.  The
 * XFS log stays clean (DeviOS never writes it); FAT is only mounted
 * read-only.  force: read-only even when the sync failed.  The first error,
 * or 0.  vfs_thaw_all undoes it (the power-off did not happen). */
#define MNT_FROZEN 0x80000000u
int vfs_freeze_all(int force)
{
    int rc = 0;
    for (int i = 0; i < MNT_MAX; i++) {
        struct vfs_mnt *m = &mnts[i];
        if (!m->used || !m->dev || (m->flags & VFS_MNT_RDONLY)) continue;
        int r = m->ops && m->ops->sync ? m->ops->sync(m) : 0;
        if (r) {
            char lp[48];
            klog(KLOG_ERR, "vfs: %s: sync before read-only failed: %s", log_path(m->target, lp, sizeof lp), kstrerror(r));
            if (!rc) rc = r;
            if (!force) continue;
        }
        m->flags |= VFS_MNT_RDONLY | MNT_FROZEN;
        mnt_tell(m, 1, "frozen");                       /* ext4 empties its journal: clean, as after an unmount */
        char lq[48];
        klog(KLOG_INFO, "vfs: %s (%s on %s) is read-only for the shutdown", log_path(m->target, lq, sizeof lq), m->fstype, m->source);
    }
    return rc;
}

void vfs_thaw_all(void)
{
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && (mnts[i].flags & MNT_FROZEN)) {
            mnts[i].flags &= ~(VFS_MNT_RDONLY | MNT_FROZEN);
            mnt_tell(&mnts[i], 0, "frozen");
            char lp[48];
            klog(KLOG_INFO, "vfs: %s is writable again", log_path(mnts[i].target, lp, sizeof lp));
        }
}

/* ------------------------------------------------------------ synthetic */
int vfs_synth_node(const char *path, uint32_t mode, uint32_t rdev, const struct vfs_node_ops *ops, void *ctx)
{
    return vfs_synth_node_mod(path, mode, rdev, ops, ctx, 0);
}

int vfs_synth_node_mod(const char *path, uint32_t mode, uint32_t rdev, const struct vfs_node_ops *ops, void *ctx,
                       struct module *owner)
{
    static int hooked;
    if (owner && !hooked) hooked = mod_on_gone(synth_mod_gone) == 0;
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    int rc = normalise(path, b);
    char *slash = strrchr(b, '/');
    if (!rc && (!slash || !slash[1])) rc = -EINVAL;
    if (!rc) {
        *slash = 0;
        rc = synth_dir(*b ? b : "/");
        *slash = '/';
    }
    struct synth *s = &synth_root;
    for (const char *p = b + 1; !rc && *p;) {
        const char *c = p;
        while (*p && *p != '/') p++;
        size_t l = (size_t)(p - c);
        if (*p) { p++; s = synth_child(s, c, l); continue; }
        struct synth *was = synth_child(s, c, l);
        if (was && owner && was->mod == SYN_AWAY) {          /* the next instance of its live module */
            was->mode = mode; was->rdev = rdev; was->ops = ops; was->ctx = ctx; was->mod = owner;
            break;
        }
        if (was) { rc = -EEXIST; break; }
        struct synth *x = kzalloc(sizeof *x);
        if (x) x->name = kstrndup(c, l);
        if (!x || !x->name) { kmfree(x); rc = -ENOMEM; break; }
        x->mode = mode; x->rdev = rdev; x->ops = ops; x->ctx = ctx; x->parent = s;
        static const struct vfs_node_ops none = { 0, 0, 0, 0, 0, 0, 0, 0 };
        if (!x->ops && !S_ISDIR(mode)) x->ops = &none;
        if (owner && x->ops != &none) { x->mod = owner; x->mnext = synth_mods; synth_mods = x; }
        struct synth **pp = &s->child;
        while (*pp && strcmp((*pp)->name, x->name) < 0) pp = &(*pp)->next;
        x->next = *pp;
        *pp = x;
    }
    kmfree(b);
    return rc;
}

int vfs_synth_remove(const char *path)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, W_NOFOLLOW, r);
    struct synth *s = rc ? 0 : r->s;
    kmfree(r);
    if (rc) return rc;
    if (!s || s == &synth_root || s->child) return s ? -ENOTEMPTY : -ENOENT;
    struct synth **pp = &s->parent->child;
    while (*pp && *pp != s) pp = &(*pp)->next;
    if (*pp) *pp = s->next;
    s->unlinked = 1;
    if (!s->opens) synth_free(s);               /* else the last close frees it */
    return 0;
}

int vfs_synth_lookup(const char *path, const struct vfs_node_ops **ops, void **ctx)
{
    struct vres *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    int rc = walk(path, 0, r);
    if (!rc && (!r->s || !r->s->ops)) rc = -ENOENT;
    if (!rc) { if (ops) *ops = r->s->ops; if (ctx) *ctx = r->s->ctx; }
    kmfree(r);
    return rc;
}

/* ------------------------------------------------------ devices and mounts */
int vfs_dev_busy(blk_dev *d)
{
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && mnts[i].dev && (mnts[i].dev == d || mnts[i].dev->parent == d)) return 1;
    return 0;
}

/* files open on d's mounts (its partitions' too) */
int vfs_dev_open_files(blk_dev *d)
{
    int n = 0;
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && mnts[i].dev && (mnts[i].dev == d || mnts[i].dev->parent == d)) n += mnts[i].nopen;
    return n;
}

void vfs_dev_mountpoint(blk_dev *d, char *buf, size_t cap)
{
    buf[0] = 0;
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && mnts[i].dev == d) { strlcpy(buf, mnts[i].target, cap); return; }
}

int vfs_root_on(const struct module *m)        /* also from a fault (module.c): no locks */
{
    const struct vfs_mnt *r = root_mnt();
    blk_dev *d = r ? r->dev : 0;
    if (d && d->parent) d = d->parent;
    return r && (r->owner == m || (d && mod_holds(m, d->ops)));
}

void vfs_dev_gone(blk_dev *d)
{
    for (int i = 0; i < MNT_MAX; i++)
        if (mnts[i].used && mnts[i].dev && (mnts[i].dev == d || mnts[i].dev->parent == d)) {
            mnts[i].dead = 1;
            char lp[48];
            klog(KLOG_WARN, "vfs: %s went away; %s is gone", mnts[i].source, log_path(mnts[i].target, lp, sizeof lp));
            if (!mnts[i].nopen) mnt_release(&mnts[i]);
        }
}

int vfs_probe_describe(blk_dev *d, char *buf, size_t cap)
{
    for (size_t i = 0; i < KARRAY_SIZE(fs_modules); i++)
        if (vfs_fstype_probe(fs_modules[i], d, buf, cap) == 0) return 0;
    return -ENOENT;
}

/* removable disks: every partition (or the whole disk) with a file system
 * we read is mounted at /media/<name> */
void vfs_automount(blk_dev *d)
{
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *p = blk_get(i);
        if (p != d && p->parent != d) continue;
        if (p == d) {
            int parts = 0;
            for (int j = 0; j < blk_count(); j++) if (blk_get(j)->parent == d) parts++;
            if (parts) continue;
        }
        char info[96], src[32], dst[48];
        const char *type = 0;
        for (size_t k = 0; !type && k < KARRAY_SIZE(fs_modules); k++)   /* vfat is a module (XFS too) */
            if (vfs_fstype_probe(fs_modules[k], p, info, sizeof info) == 0) type = fs_modules[k];
        if (!type) continue;
        ksnprintf(src, sizeof src, "/dev/%s", p->name);
        ksnprintf(dst, sizeof dst, "/media/%s", p->name);
        vfs_mkdir_p(dst, 0755);
        int rc = vfs_mount(src, dst, type, VFS_MNT_RDONLY);
        if (rc) klog(KLOG_WARN, "vfs: automount of %s failed: %s", src, kstrerror(rc));
    }
}

/* ------------------------------------------------------------------ init */
/* the release file: "build=<id>" and, from DeviOS Build 101 on, "number=<n>"
 * (names.h: netboot media an older tool made carry the old name) */
static void read_release(void)
{
    void *d;
    size_t n;
    if (vfs_read_all(NOW_RELEASE, &d, &n, 4096) && (!NAMES_MOVED || vfs_read_all(OLD_RELEASE, &d, &n, 4096))) return;
    char *s = strstr(d, "number=");
    if (s && (s == (char *)d || s[-1] == '\n')) debug_set_build_number((int)kstrtol(s + 7, 0, 10));
    s = strstr(d, "build=");
    if (s) {
        s += 6;
        char *e = s;
        while (*e && *e != '\n' && *e != '\r' && *e != ' ') e++;
        *e = 0;
        if (*s) debug_set_build_id(s);
    }
    kmfree(d);
}

/* the installed system's root: partition 1 of the disk we booted from; on a drive shared with others (bootarea.h) the
 * partition that devios.efi found, and none when two drives have it (a copy of the whole drive is in the computer) */
static blk_dev *root_part(blk_dev *boot)
{
    const struct area_info *a = area_info();
    blk_dev *r = 0;
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *d = blk_get(i);
        if (!a) {
            if (boot && d->parent == boot && d->part_no == 1) r = d;
        } else if (d->parent && (d->parent->flags & BLK_BOOT) && d->start_lba == a->root_lba) {
            if (r) {
                klog(KLOG_ERR, "vfs: %s and %s both hold this DeviOS: neither is used", r->name, d->name);
                return 0;
            }
            r = d;
        }
    }
    return r;
}

int vfs_init(void)
{
    int rc = -ENODEV;
    blk_dev *boot = 0;
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *d = blk_get(i);
        if ((d->flags & BLK_BOOT) && !d->parent) { boot = d; break; }
    }
    if (blk_booted_from_disk()) {
        blk_dev *root = root_part(boot);
        if (!root) klog(KLOG_ERR, "vfs: booted from disk, but no boot disk with our signature was found");
        else {
            char src[32];
            ksnprintf(src, sizeof src, "/dev/%s", root->name);
            int w = blk_allow_write(root, "root");
            /* what the partition holds; XFS when neither driver knows it (its message says why) */
            char info[96];
            const char *type = !vfs_fstype_probe("ext4", root, info, sizeof info) ? "ext4" : "xfs";
            rc = vfs_mount(src, "/", type, w ? VFS_MNT_RDONLY : 0);
            if (rc && !w && !strcmp(type, "ext4")) {    /* damaged: read-only it can still start Recovery (recovery.c), which has e2fsck */
                klog(KLOG_ERR, "vfs: %s cannot be mounted for writing: %s", src, kstrerror(rc));
                trywd_failed("its driver could not mount the root");
                rc = vfs_mount(src, "/", type, VFS_MNT_RDONLY);
            }
            if (!rc) {
                root_kind = VFS_ROOT_XFS;       /* 2: "the root is a drive", whichever of the two it holds */
                klog(KLOG_INFO, "vfs: root is %s %s", type, src);
            } else klog(KLOG_ERR, "vfs: cannot mount %s as the root: %s", src, kstrerror(rc));
        }
    } else if (boot) {
        char src[32];
        ksnprintf(src, sizeof src, "/dev/%s", boot->name);
        rc = vfs_mount(src, "/", "media", 0);
        if (!rc) {
            root_kind = VFS_ROOT_MEDIA;
            klog(KLOG_INFO, "vfs: root is media");
        }
    }
    if (rc) {
        /* nothing to mount: an empty RAM root, so the desktop still comes up */
        klog(KLOG_ERR, "vfs: no root file system (%s); using an empty RAM root", kstrerror(rc));
        trywd_failed("it found no root file system");      /* a new core's first start: back to the old one */
        if (vfs_mount("none", "/", "ramfs", 0)) return -ENODEV;
        root_kind = VFS_ROOT_MEDIA;
    }
    static const char *const dirs[] = { "/dev", "/tmp", "/media", "/etc/devios", "/home/user", "/var/tmp" };
    for (size_t i = 0; i < KARRAY_SIZE(dirs); i++) {
        struct vfs_stat st;
        if (vfs_stat(dirs[i], &st)) vfs_mkdir_p(dirs[i], 0755);
    }
    vfs_mount("none", "/dev", "devfs", 0);
    vfs_mount("none", "/tmp", "tmpfs", 0);
    vfs_mount("none", "/media", "tmpfs", 0);
    devfs_init();
    blk_vfs_ready();
    read_release();
    if (VFS_ROOT_DISK(root_kind))
        klog(KLOG_NOTICE, "boot: from disk build %s", debug_build_id());
    klog(KLOG_NOTICE, "boot: %s (build %s)", debug_build_label(), debug_build_id());
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *d = blk_get(i);
        if (!d->parent && (d->flags & BLK_REMOVABLE)) vfs_automount(d);
    }
    return 0;
}
