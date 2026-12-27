/* ux_memfd.c -- memfd_create and /dev/shm.  Part of
 * linux.ko (linux_mod.c).
 *
 * A memfd is a file that lives only in memory: an array of page frames
 * (vm.c's program frames, so they can be mapped into programs with a
 * reference each).  It is an fd object (kobj.h) and a mappable file
 * (uproc.h struct vfile): mmap(MAP_SHARED) maps the very same frames into
 * every process (and the Wayland compositor reads them through the identity
 * map); MAP_PRIVATE maps them copy-on-write.
 *
 * Pages are allocated when first touched (write, a mapping's fault), except
 * that a file sized from empty to at most 64 MiB gets one physically
 * contiguous run at once (the modular contract's performance rule: a
 * client's wl_shm buffer is then one plain pointer for the compositor).
 *
 * Seals (fcntl F_ADD_SEALS / F_GET_SEALS) as Linux: SEAL, SHRINK, GROW,
 * WRITE, FUTURE_WRITE.  /dev/shm/NAME (shm_open) is a named memfd: open with
 * O_CREAT makes it, unlink forgets the name.
 *
 * Locking: m->lock covers pages[] and size (page() runs on any CPU with an
 * mm->lock held); the reference count is atomic (VMAs come and go on APs). */
#include "uproc.h"
#include "kobj.h"
#include "proc.h"
#include "ux_int.h"
#include "debug.h"
#include "r3apps.h"

#define F_SEAL_SEAL         0x01
#define F_SEAL_SHRINK       0x02
#define F_SEAL_GROW         0x04
#define F_SEAL_WRITE        0x08
#define F_SEAL_FUTURE_WRITE 0x10
#define MFD_CLOEXEC       1u
#define MFD_ALLOW_SEALING 2u
#define MFD_HUGETLB       4u
#define MFD_NOEXEC_SEAL   8u
#define MFD_EXEC          0x10u
#define CONTIG_MAX_PAGES  (512u * 32)
#define MEMFD_MAX_BYTES   (64ull << 30)

struct memfd {
    struct vfile vf;                      /* first: vm.c sees a struct vfile */
    int refs;                             /* atomic: open files + VMAs + kernel users */
    kspinlock lock;
    char name[64];
    uint64_t size;
    uint64_t cap;                         /* entries in pages[] */
    uint64_t *pages;                      /* frame of each page, 0 = never touched (reads as zero) */
    uint64_t contig;                      /* pages [0, contig_n) are one run from here */
    uint64_t contig_n;
    uint32_t seals;
    int64_t pos;                          /* the file offset (one per memfd: open file descriptions share it) */
    int shm;                              /* named in /dev/shm */
    uint32_t mode;
    struct memfd *next_shm;
};

static struct memfd *shm_list;

static void mf_get(struct vfile *v) { __atomic_add_fetch(&((struct memfd *)v)->refs, 1, __ATOMIC_SEQ_CST); }
static void mf_free(struct memfd *m)
{
    fence_memfd_gone(m);
    for (uint64_t i = 0; i < m->cap; i++) if (m->pages[i]) pm_free(m->pages[i]);
    kmfree(m->pages);
    kmfree(m);
}
static void mf_put(struct vfile *v)
{
    struct memfd *m = (struct memfd *)v;
    if (__atomic_sub_fetch(&m->refs, 1, __ATOMIC_SEQ_CST) == 0) mf_free(m);
}

static uint64_t mf_page(struct vfile *v, uint64_t idx, uint64_t *spare, int *nspare)
{
    struct memfd *m = (struct memfd *)v;
    kspin_lock(&m->lock);
    if (idx >= (m->size + PAGE_SIZE - 1) / PAGE_SIZE || idx >= m->cap) {
        kspin_unlock(&m->lock);
        return VFILE_EOF;
    }
    uint64_t pa = m->pages[idx];
    if (!pa) {
        if (spare && *nspare > 0) {
            pa = spare[--*nspare];
            struct frame *f = pm_frame(pa);
            if (f) { f->flags = FR_USED; f->mmid = 0; }
        } else {
            pa = pm_alloc(0, 0);
        }
        if (!pa) { kspin_unlock(&m->lock); return 0; }
        m->pages[idx] = pa;
    }
    pm_get(pa);
    kspin_unlock(&m->lock);
    return pa;
}

static const struct vfile_ops mf_vops = { mf_page, mf_get, mf_put };

/* ------------------------------------------------------------ size */
static int mf_resize(struct memfd *m, uint64_t size)
{
    if (size > MEMFD_MAX_BYTES) return -EFBIG;
    int no = fence_memfd(m, size);
    if (no) return no;
    uint64_t np = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np > m->cap) {
        uint64_t ncap = m->cap ? m->cap : 16;
        while (ncap < np) ncap *= 2;
        uint64_t *n = kzalloc(ncap * sizeof *n);
        if (!n) return -ENOMEM;
        uint64_t contig = 0;
        if (m->size == 0 && np <= CONTIG_MAX_PAGES && np >= 4) contig = pm_alloc_contig(np);
        kspin_lock(&m->lock);
        if (m->pages) memcpy(n, m->pages, m->cap * sizeof *n);
        uint64_t *old = m->pages;
        m->pages = n;
        m->cap = ncap;
        if (contig) {
            for (uint64_t i = 0; i < np; i++) {
                if (n[i]) pm_free(contig + i * PAGE_SIZE);
                else n[i] = contig + i * PAGE_SIZE;
            }
            m->contig = contig;
            m->contig_n = np;
        }
        m->size = size;
        kspin_unlock(&m->lock);
        kmfree(old);
        return 0;
    }
    kspin_lock(&m->lock);
    uint64_t oldnp = (m->size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t drop[64];
    int nd = 0;
    for (uint64_t i = np; i < oldnp && i < m->cap; i++) {
        if (!m->pages[i]) continue;
        if (nd == 64) {                    /* free outside the lock in batches */
            kspin_unlock(&m->lock);
            while (nd) pm_free(drop[--nd]);
            kspin_lock(&m->lock);
        }
        drop[nd++] = m->pages[i];
        m->pages[i] = 0;
    }
    if (np < m->contig_n) m->contig_n = np;
    /* a shrink inside the last page: zero its tail (Linux reads zeros there after a regrow) */
    if (size & (PAGE_SIZE - 1) && np && np - 1 < m->cap && m->pages[np - 1])
        memset((void *)(uintptr_t)(m->pages[np - 1] + (size & (PAGE_SIZE - 1))), 0,
               (size_t)(PAGE_SIZE - (size & (PAGE_SIZE - 1))));
    int shrank = np < oldnp;
    m->size = size;
    kspin_unlock(&m->lock);
    while (nd) pm_free(drop[--nd]);
    if (shrank) vm_file_truncated(&m->vf, np);
    return 0;
}

/* ------------------------------------------------------------ I/O */
/* copy between the file and a kernel buffer; write allocates pages (CPU 0 task) */
static long mf_io(struct memfd *m, uint64_t off, void *buf, size_t n, int write)
{
    if (write && off + n > m->size) {
        int r = mf_resize(m, off + n);
        if (r) return r;
    }
    if (!write) {
        if (off >= m->size) return 0;
        if (n > m->size - off) n = (size_t)(m->size - off);
    }
    size_t done = 0;
    while (done < n) {
        uint64_t o = off + done, idx = o / PAGE_SIZE, po = o & (PAGE_SIZE - 1);
        size_t c = (size_t)(PAGE_SIZE - po);
        if (c > n - done) c = n - done;
        uint64_t pa = idx < m->cap ? m->pages[idx] : 0;
        if (!pa && write) {
            uint64_t fresh = pm_alloc(0, 1);
            if (!fresh) return done ? (long)done : -ENOMEM;
            kspin_lock(&m->lock);
            if (!m->pages[idx]) { m->pages[idx] = fresh; fresh = 0; }
            pa = m->pages[idx];
            kspin_unlock(&m->lock);
            if (fresh) pm_free(fresh);
        }
        if (write) memcpy((void *)(uintptr_t)(pa + po), (const char *)buf + done, c);
        else if (pa) memcpy((char *)buf + done, (const void *)(uintptr_t)(pa + po), c);
        else memset((char *)buf + done, 0, c);
        done += c;
    }
    return (long)done;
}

static ssize_t mf_read(void *o, void *buf, size_t n, int ff)
{
    struct memfd *m = o;
    if ((ff & O_ACCMODE) == O_WRONLY) return -EBADF;
    long r = mf_io(m, (uint64_t)m->pos, buf, n, 0);
    if (r > 0) m->pos += r;
    return r;
}
static ssize_t mf_write(void *o, const void *buf, size_t n, int ff)
{
    struct memfd *m = o;
    if ((ff & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) return -EPERM;
    uint64_t at = (ff & O_APPEND) ? m->size : (uint64_t)m->pos;
    if ((m->seals & F_SEAL_GROW) && at + n > m->size) {
        if (at >= m->size) return -EPERM;
        n = (size_t)(m->size - at);
    }
    long r = mf_io(m, at, (void *)(uintptr_t)buf, n, 1);
    if (r > 0) m->pos = (int64_t)(at + (uint64_t)r);
    return r;
}
static int64_t mf_seek(void *o, int64_t off, int whence)
{
    struct memfd *m = o;
    int64_t base = whence == 0 ? 0 : whence == 1 ? m->pos : whence == 2 ? (int64_t)m->size : -1;
    if (base < 0 && whence != 1) return -EINVAL;
    if (whence == 3 || whence == 4) {                      /* SEEK_DATA / SEEK_HOLE: all data */
        if (off < 0 || (uint64_t)off >= m->size) return -ENXIO;
        return whence == 3 ? off : (int64_t)m->size;
    }
    if (base + off < 0) return -EINVAL;
    m->pos = base + off;
    return m->pos;
}
static int mf_poll(void *o) { (void)o; return KP_IN | KP_OUT | KP_RDNORM | KP_WRNORM; }
static int mf_stat(void *o, struct vfs_stat *st)
{
    struct memfd *m = o;
    st->mode = S_IFREG | (m->shm ? m->mode : 0777);
    st->nlink = m->shm == 2 ? 0 : 1;                  /* an unlinked /dev/shm object: 0 */
    st->size = m->size;
    st->ino = (uint64_t)(uintptr_t)m & 0xFFFFFFF;
    st->blocks = (m->size + 511) / 512;
    st->dev = 0x2d;
    return 0;
}
static void mf_release(void *o) { mf_put(&((struct memfd *)o)->vf); }
static struct vfile *mf_mapfile(void *o, int shared_write, int *err)
{
    struct memfd *m = o;
    if (shared_write && (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) { *err = -EPERM; return 0; }
    return &m->vf;
}

const struct kobj_ops memfd_ops = {
    .name = "memfd", .kind = KO_MEMFD,
    .read = mf_read, .write = mf_write, .poll = mf_poll, .stat = mf_stat, .seek = mf_seek,
    .release = mf_release, .mapfile = mf_mapfile,
};

static struct memfd *mf_new(const char *name)
{
    struct memfd *m = kzalloc(sizeof *m);
    if (!m) return 0;
    m->vf.ops = &mf_vops;
    m->refs = 1;
    strlcpy(m->name, name, sizeof m->name);
    m->mode = 0600;
    return m;
}

/* ------------------------------------------------------------ the system calls */
long ux_memfd_create(struct uthread *t, uint64_t uname, uint32_t flags)
{
    char name[256];
    int n = ustr_in(t->up->mm, name, uname, 250, 1);
    if (n < 0) return n == -ENAMETOOLONG ? -EINVAL : n;
    if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_HUGETLB | MFD_NOEXEC_SEAL | MFD_EXEC | 0xFC000000u))
        return -EINVAL;
    if ((flags & MFD_NOEXEC_SEAL) && (flags & MFD_EXEC)) return -EINVAL;
    char full[80];
    ksnprintf(full, sizeof full, "memfd:%s", name);
    struct memfd *m = mf_new(full);
    if (!m) return -ENOMEM;
    if (!(flags & MFD_ALLOW_SEALING) && !(flags & MFD_NOEXEC_SEAL)) m->seals = F_SEAL_SEAL;
    int fd = proc_fd_new_obj(&memfd_ops, m, O_RDWR, (flags & MFD_CLOEXEC) != 0);
    if (fd < 0) mf_free(m);
    return fd;
}

/* fcntl F_ADD_SEALS (1033) / F_GET_SEALS (1034); -ENOSYS = not ours */
long ux_memfd_fcntl(int fd, int cmd, uint64_t arg)
{
    void *o = 0;
    const struct kobj_ops *ops = proc_fd_ops(fd, &o);
    if (cmd != 1033 && cmd != 1034) return -ENOSYS;
    if (!proc_fd_kind(fd)) return -EBADF;
    /* Linux's order: F_ADD_SEALS checks the fd is writable before anything */
    if (cmd == 1033 && (proc_fd_getflags(fd) & O_ACCMODE) == O_RDONLY) return -EPERM;
    if (cmd == 1033 && (arg & ~(uint64_t)0x1F)) return -EINVAL;
    if (ops != &memfd_ops) return -EINVAL;
    struct memfd *m = o;
    if (cmd == 1034) return m->shm ? F_SEAL_SEAL : (long)m->seals;     /* /dev/shm is a tmpfs on Linux: its files answer that no seal can be added */
    if (m->shm) return -EINVAL;
    if (m->seals & F_SEAL_SEAL) return -EPERM;
    if ((arg & F_SEAL_WRITE) && !(m->seals & F_SEAL_WRITE) && __atomic_load_n(&m->vf.wmaps, __ATOMIC_SEQ_CST))
        return -EBUSY;                         /* a writable shared mapping exists */
    m->seals |= (uint32_t)arg;
    return 0;
}

/* ftruncate on a memfd; -ENOSYS = not a memfd */
long ux_memfd_truncate(int fd, uint64_t len)
{
    void *o = 0;
    if (proc_fd_ops(fd, &o) != &memfd_ops) return -ENOSYS;
    struct memfd *m = o;
    if ((int64_t)len < 0) return -EINVAL;
    if ((proc_fd_getflags(fd) & O_ACCMODE) == O_RDONLY) return -EINVAL;
    if (len < m->size && (m->seals & F_SEAL_SHRINK)) return -EPERM;
    if (len > m->size && (m->seals & F_SEAL_GROW)) return -EPERM;
    return mf_resize(m, len);
}

/* fallocate on a memfd: grow it (pages still come on first touch) or punch a hole.  Java's ZGC gets and
 * returns its heap with it; without it, it wrote one byte into each page of the heap, a system call each.
 * -EOPNOTSUPP = another file, another mode: the C library or the program writes the zeros itself */
long ux_memfd_fallocate(int fd, int mode, uint64_t off, uint64_t len)
{
    void *o = 0;
    if (proc_fd_ops(fd, &o) != &memfd_ops) return proc_fd_kind(fd) ? -EOPNOTSUPP : -EBADF;
    struct memfd *m = o;
    if ((int64_t)off < 0 || (int64_t)len <= 0 || (int64_t)(off + len) < 0) return -EINVAL;
    if ((proc_fd_getflags(fd) & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (mode == 0 || mode == 1) {                          /* 1: FALLOC_FL_KEEP_SIZE */
        if (mode || off + len <= m->size) return 0;
        return (m->seals & F_SEAL_GROW) ? -EPERM : mf_resize(m, off + len);
    }
    if (mode != 3) return -EOPNOTSUPP;                     /* PUNCH_HOLE | KEEP_SIZE */
    if (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) return -EPERM;
    uint64_t end = off + len < m->size ? off + len : m->size;
    uint64_t a = (off + PAGE_SIZE - 1) / PAGE_SIZE, b = off + len >= m->size ? (end + PAGE_SIZE - 1) / PAGE_SIZE : end / PAGE_SIZE;
    static const char zero[256];
    for (uint64_t p = off; p < end; ) {                    /* the parts of pages at both ends */
        uint64_t idx = p / PAGE_SIZE, next = (idx + 1) * PAGE_SIZE;
        if (idx >= a && idx < b) { p = b * PAGE_SIZE; continue; }
        uint64_t n = (next < end ? next : end) - p;
        if (n > sizeof zero) n = sizeof zero;
        if (idx < m->cap && m->pages[idx]) mf_io(m, p, (void *)(uintptr_t)zero, (size_t)n, 1);
        p += n;
    }
    if (a >= b) return 0;
    uint64_t *drop = kmalloc(512 * sizeof *drop);
    if (!drop) return -ENOMEM;
    for (uint64_t i = a; i < b && i < m->cap; ) {
        int nd = 0;
        kspin_lock(&m->lock);
        if (a < m->contig_n) m->contig_n = a;
        for (; i < b && i < m->cap && nd < 512; i++)
            if (m->pages[i]) { drop[nd++] = m->pages[i]; m->pages[i] = 0; }
        kspin_unlock(&m->lock);
        while (nd) pm_free(drop[--nd]);                    /* a mapping still holds its own reference */
    }
    kmfree(drop);
    vm_file_truncated(&m->vf, a);                          /* mappings from a on fault again (those past b find the same pages) */
    return 0;
}

/* pread/pwrite on a memfd; -ENOSYS = not a memfd */
long ux_memfd_pio(int fd, uint64_t off, void *kbuf, size_t n, int write)
{
    void *o = 0;
    if (proc_fd_ops(fd, &o) != &memfd_ops) return -ENOSYS;
    struct memfd *m = o;
    int ff = proc_fd_getflags(fd);
    if (write) {
        if ((ff & O_ACCMODE) == O_RDONLY) return -EBADF;
        if (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) return -EPERM;
        if ((m->seals & F_SEAL_GROW) && off + n > m->size) {
            if (off >= m->size) return -EPERM;
            n = (size_t)(m->size - off);
        }
    } else if ((ff & O_ACCMODE) == O_WRONLY) return -EBADF;
    return mf_io(m, off, kbuf, n, write);
}

/* ------------------------------------------------------------ /dev/shm */
static int shm_name(const char *path, const char **name)
{
    if (strncmp(path, "/dev/shm/", 9)) return 0;
    *name = path + 9;
    return **name && !strchr(*name, '/');
}

int ux_shm_is(const char *abspath)
{
    const char *n;
    return shm_name(abspath, &n);
}

/* open of /dev/shm/NAME: an fd, or -errno */
/* open("/proc/self/fd/N"): a new open file on fd N's object
 * with its own access mode (Firefox reopens its shared memory read-only this
 * way).  A memfd gets a fresh description; anything else a dup. */
long ux_fd_reopen(int fd, int flags, int cloexec)
{
    void *o = 0;
    const struct kobj_ops *ops = proc_fd_ops(fd, &o);
    if (!proc_fd_kind(fd)) return -ENOENT;
    struct uthread *t = ux_cur();
    if (t && FENCED(t) && fence_reopen(fd, flags)) return -EACCES;
    if (ops == &memfd_ops) {
        struct memfd *m = o;
        if ((flags & O_ACCMODE) != O_RDONLY && (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) return -EPERM;
        mf_get(&m->vf);
        int nfd = proc_fd_new_obj(&memfd_ops, m, flags & (O_ACCMODE | O_NONBLOCK | O_APPEND), cloexec);
        if (nfd < 0) mf_put(&m->vf);
        return nfd;
    }
    int nfd = proc_fd_dupfrom(fd, 0);
    if (nfd >= 0) proc_fd_cloexec(nfd, cloexec);
    return nfd;
}

long ux_shm_open(const char *abspath, int flags, uint32_t mode, int cloexec)
{
    const char *name;
    if (!shm_name(abspath, &name)) return -ENOENT;
    if (strlen(name) >= 60) return -ENAMETOOLONG;
    struct memfd *m = shm_list;
    while (m && strcmp(m->name, name)) m = m->next_shm;
    if (m && (flags & O_CREAT) && (flags & O_EXCL)) return -EEXIST;
    if (!m) {
        if (!(flags & O_CREAT)) return -ENOENT;
        m = mf_new(name);
        if (!m) return -ENOMEM;
        m->shm = 1;
        uint32_t um = p_umask(0);
        p_umask(um);
        m->mode = mode & 0777 & ~um;
        m->next_shm = shm_list;
        shm_list = m;                     /* the list holds the creation reference */
    }
    if ((flags & O_ACCMODE) != O_RDONLY && !(m->mode & 0200)) return -EACCES;
    if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY) mf_resize(m, 0);
    mf_get(&m->vf);
    int fd = proc_fd_new_obj(&memfd_ops, m, flags & (O_ACCMODE | O_NONBLOCK | O_APPEND), cloexec);
    if (fd < 0) mf_put(&m->vf);
    return fd;
}

long ux_shm_unlink(const char *abspath)
{
    const char *name;
    if (!shm_name(abspath, &name)) return -ENOSYS;
    for (struct memfd **pp = &shm_list; *pp; pp = &(*pp)->next_shm) {
        if (strcmp((*pp)->name, name)) continue;
        struct memfd *m = *pp;
        *pp = m->next_shm;
        m->shm = 2;                                   /* unlinked */
        mf_put(&m->vf);
        return 0;
    }
    return -ENOENT;
}

/* the names of a fenced program that is over (ux_fence.c, fence_shm): "~PID~..." */
static void ux_shm_end(int pid)
{
    char w[16];
    size_t n = (size_t)ksnprintf(w, sizeof w, "~%d~", pid);
    for (struct memfd **pp = &shm_list, *m; (m = *pp) != 0; ) {
        if (strncmp(m->name, w, n)) { pp = &m->next_shm; continue; }
        *pp = m->next_shm;
        m->shm = 2;
        mf_put(&m->vf);
        pp = &shm_list;                                /* it may have given up the CPU */
    }
}

/* stat of /dev/shm/NAME: 0 and *st, -ENOENT, or -ENOSYS (not a shm path) */
long ux_shm_stat(const char *abspath, struct vfs_stat *st)
{
    const char *name;
    if (!shm_name(abspath, &name)) return -ENOSYS;
    for (struct memfd *m = shm_list; m; m = m->next_shm)
        if (!strcmp(m->name, name)) {
            memset(st, 0, sizeof *st);
            st->nlink = 1;
            st->blksize = 4096;
            return mf_stat(m, st);
        }
    return -ENOENT;
}
