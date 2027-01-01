/* linux_fs.c -- the Linux file system calls (open, read, write,
 * stat, directories, pipes, dup, fcntl, ioctl on terminals, poll/select)
 * on top of proc.h's descriptors.  Runs on CPU 0 in a thread's K task;
 * program memory is reached through bounce buffers (vm.c's ucopy). */
#include "uproc.h"
#include "linux_int.h"
#include "proc.h"
#include "r3apps.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "kobj.h"
#include "ux_int.h"
extern const struct kobj_ops inotify_ops;   /* ux_event.c (ino-read0) */
#include "net.h"           /* the DNS servers for /etc/resolv.conf */

#define NEED NEED_CPU0
#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EMPTY_PATH       0x1000
#define L_O_CLOEXEC         02000000
#define L_O_PATH            010000000
#define IOBUF               65536
#define FD_CLOEXEC          1

int proc_fd_path(int fd, char *buf, size_t cap);

static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static struct mm *MM(struct uthread *t) { return t->up->mm; }

static int self_through(struct uthread *t, char *out);
/* p1-exec-vfs: where the path calls' time goes, for /proc/cpustat (since the last read): the program's name made
 * absolute (at_path), the walks of stat, open, readlink and readdir in the VFS; calls and wall us (a disk wait counts) */
enum { PTH_NAME, PTH_STAT, PTH_OPEN, PTH_LINK, PTH_DIR, PTH_N };
static uint64_t pth_n[PTH_N], pth_ns[PTH_N];
static const char *const pth_nm[PTH_N] = { "name", "stat", "open", "readlink", "readdir entries" };
static void pth_add(int k, uint64_t t0)
{
    pth_n[k]++;
    pth_ns[k] += clock_ns() - t0;
}
static int pth_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, "paths since the last read (calls, wall ms):");
    for (int k = 0; k < PTH_N; k++)
        l += ksnprintf(b + l, cap - (size_t)l, "%s %s %llu %llu.%llu", k ? "," : "", pth_nm[k], (unsigned long long)pth_n[k],
                       (unsigned long long)(pth_ns[k] / 1000000), (unsigned long long)(pth_ns[k] / 100000 % 10));
    l += ksnprintf(b + l, cap - (size_t)l, "\n");
    memset(pth_n, 0, sizeof pth_n);
    memset(pth_ns, 0, sizeof pth_ns);
    return l;
}
static int at_path_1(struct uthread *t, long dirfd, uint64_t u, char *out, int empty_ok);
/* a path from the program, made absolute against dirfd; 1 = empty (allowed) */
static int at_path(struct uthread *t, long dirfd, uint64_t u, char *out, int empty_ok)
{
    uint64_t t0 = clock_ns();
    int r = at_path_1(t, dirfd, u, out, empty_ok);
    pth_add(PTH_NAME, t0);
    return r;
}
static int at_path_1(struct uthread *t, long dirfd, uint64_t u, char *out, int empty_ok)
{
    char *rel = kmalloc(VFS_PATH_MAX);
    if (!rel) return -ENOMEM;
    int n = ustr_in(MM(t), rel, u, VFS_PATH_MAX, 1);
    int r = 0;
    if (n < 0) r = n;
    else if (n == 0) r = empty_ok ? 1 : -ENOENT;
    else if (rel[0] == '/' || (int)dirfd == AT_FDCWD) r = p_abspath(rel, out, VFS_PATH_MAX);
    else {
        char *base = kmalloc(VFS_PATH_MAX * 2);
        if (!base) r = -ENOMEM;
        else {
            const char *pd = ux_proc_dirpath((int)dirfd);   /* from an open /proc/PID */
            r = pd ? (int)(strlcpy(base, pd, VFS_PATH_MAX), 0) : proc_fd_path((int)dirfd, base, VFS_PATH_MAX);
            if (!r) {
                size_t l = strlen(base);
                ksnprintf(base + l, VFS_PATH_MAX * 2 - l, "/%s", rel);
                r = p_abspath(base, out, VFS_PATH_MAX);
            }
            kmfree(base);
        }
    }
    kmfree(rel);
    if (!r && (out[1] == 'p' || out[1] == 'd') && !CAGED(t)) r = self_through(t, out);
    if (!r && FENCED(t)) return fence_path(t, out);
    return !r && CAGED(t) ? cage_path(out, VFS_PATH_MAX) : r;
}

static long do_chroot(struct uthread *t, uint64_t upath)         /* ux_cage.c */
{
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    long r = at_path(t, AT_FDCWD, upath, abs, 0);
    if (!r) r = cage_chroot(t, abs);
    kmfree(abs);
    return r;
}

/* wine-files: st_nlink of an open file whose names are all gone (unlinked while open): 0, as on Linux.  A plain 0 from a
 * file system means "not counted" for most (mediafs, vfat, ntfs, devices, pipes): those say 1 */
#define NL_ZERO 0xFFFFFFFFu
static uint32_t nl_out(const struct vfs_stat *s) { return s->nlink == NL_ZERO ? 0 : s->nlink ? s->nlink : 1; }
/* Which open files are unlinked: ramfs (/tmp), XFS and ext4 count a file's names, so 0 there means none is left; mediafs,
 * vfat and ntfs say 0 for every file.  So a 0 is believed only when the name the file was opened by is gone or names
 * another file now; the mounts where a file that still had its name said 0 are remembered, and their files are not
 * looked at again (file level: linux.ko adopts them by name) */
#define NL_VAGUE 8
static uint32_t nl_vague[NL_VAGUE];
static uint32_t nl_nvague;
static int fd_unlinked(int fd, const struct vfs_stat *st)
{
    if (st->nlink) return 0;
    if (proc_fd_ops(fd, 0) == &memfd_ops) return 1;    /* an unlinked /dev/shm object (as before) */
    if (!S_ISREG(st->mode)) return 0;
    uint32_t nv = nl_nvague < NL_VAGUE ? nl_nvague : NL_VAGUE;
    for (uint32_t i = 0; i < nv; i++) if (nl_vague[i] == st->dev) return 0;
    char *p = kmalloc(VFS_PATH_MAX);
    if (!p) return 0;
    struct vfs_stat now;
    int named = !proc_fd_path(fd, p, VFS_PATH_MAX);
    int gone = named && (vfs_stat(p, &now) || now.dev != st->dev || now.ino != st->ino);
    kmfree(p);
    if (named && !gone) nl_vague[nl_nvague++ % NL_VAGUE] = st->dev;
    return gone;
}
/* fstat of fd for the program: p_fstat, with st_nlink 0 for an unlinked file */
static int fd_fstat(int fd, struct vfs_stat *st)
{
    int r = p_fstat(fd, st);
    if (!r && fd_unlinked(fd, st)) st->nlink = NL_ZERO;
    return r;
}

static void stat_out(uint8_t *o, const struct vfs_stat *s)
{
    memset(o, 0, 144);
    put64(o + 0, s->dev);
    put64(o + 8, s->ino);
    put64(o + 16, nl_out(s));
    put32(o + 24, s->mode);
    put32(o + 28, s->uid);
    put32(o + 32, s->gid);
    put64(o + 40, s->rdev);
    put64(o + 48, s->size);
    put64(o + 56, s->blksize ? s->blksize : 4096);
    put64(o + 64, s->blocks);
    put64(o + 72, (uint64_t)s->atime);
    put64(o + 88, (uint64_t)s->mtime);
    put64(o + 104, (uint64_t)s->ctime);
}

static long stat_to_user(struct uthread *t, uint64_t u, const struct vfs_stat *st)
{
    uint8_t o[144];
    stat_out(o, st);
    return ucopy_out(MM(t), u, o, sizeof o, 1) ? -EFAULT : 0;
}

/* -------------------------------------------------------------- read, write */
/* a file call may sleep on the disk, and another thread may
 * close the fd meanwhile: the open file stays until the call is done */
/* reads that must not wait.  tty.c's terminals wait in read whatever the file's flags say (its read takes
 * no flags), and preadv2 took RWF_NOWAIT for a hint. That last read waited for ever, so its
 * event loop never ran again (the welcome and then nothing drawn, no key taken).  Now as on Linux:
 *  - a terminal opened or set O_NONBLOCK with nothing to read: EAGAIN (raw with VMIN 0 and VTIME 0: 0, as before);
 *  - RWF_NOWAIT on a terminal: EOPNOTSUPP (Linux's terminals do not take it; Bun then asks poll and reads);
 *  - RWF_NOWAIT on a pipe, a socket or another object with nothing to read: EAGAIN; files and devices read as before. */
#define L_RWF_NOWAIT 0x8
static int nothing_to_read(int fd)
{
    int m = proc_fd_poll(fd);
    return m >= 0 && !(m & (VFS_POLLIN | VFS_POLLHUP | KP_ERR));
}
static int tty_would_wait(int fd)
{
    int fl = proc_fd_getflags(fd);
    if (fl < 0 || !(fl & O_NONBLOCK) || proc_fd_kind(fd) != 3 || !nothing_to_read(fd)) return 0;
    struct p_termios pt;
    vfs_file *vf = p_file(fd);
    if (vf && !vfs_ioctl(vf, TTY_TCGETS, &pt) && !(pt.flags & P_ICANON) && !pt.vmin && !pt.vtime) return 0;
    return 1;
}
static long nowait_read(int fd)
{
    int k = proc_fd_kind(fd);
    if (!k) return -EBADF;
    if (k == 3) return -EOPNOTSUPP;
    if (k == 1) return 0;
    return nothing_to_read(fd) ? -EAGAIN : 0;
}

static long do_read1(struct uthread *t, int fd, uint64_t buf, uint64_t n, int64_t off);
static long do_read(struct uthread *t, int fd, uint64_t buf, uint64_t n, int64_t off)
{
    if (off < 0 && n && tty_would_wait(fd)) return -EAGAIN;
    struct pfile *pin = proc_fd_get(fd);
    if (sm_list) sm_sync_file(p_file(fd));              /* what a shared mapping of it changed */
    long r = do_read1(t, fd, buf, n, off);
    if (pin) proc_pfile_put(pin);
    return r;
}
/* the bounce buffer, smaller when the kernel's heap is short. Kmalloc(64 KiB) failed with
 * gigabytes free in pieces, read() said ENOMEM, dv-compositor ended and the desktop with it.  A quarter each time, down to
 * 4 KiB; *cap: the size had (a read or write then moves less at a time, as it may). Only where moving less
 * at a time is allowed (split): a smaller buffer would split a datagram's write in several, cut its read, or make
 * /dev/wm's read of an 8 KiB message fail with EINVAL; those get the usual size or ENOMEM, which their reader tries again */
static char *io_buf(size_t *cap, int split)
{
    for (;;) {
        char *kb = kmalloc(*cap);
        if (kb || !split || *cap <= 4096) return kb;
        *cap = *cap / 4 < 4096 ? 4096 : *cap / 4;
    }
}
/* files, pipes, terminals and stream sockets may move less at a time; devices and sockets of messages not */
static int may_split(int fd, vfs_file *vf)
{
    struct vfs_stat st;
    if (vf) return proc_fd_kind(fd) == 3 || vfs_fstat(vf, &st) || !S_ISCHR(st.mode);
    return !ux_sock_whole(fd);
}
static long do_read1(struct uthread *t, int fd, uint64_t buf, uint64_t n, int64_t off)
{
    /* ino-read0: an inotify's read of 0 bytes waits for an event like any other read of it (EAGAIN when O_NONBLOCK), as on Linux.
     * wireguard-go's UAPI listener (AmneziaWG, Windscribe) lstats its socket and reads 0 bytes from an inotify in a loop */
    if (!n && off < 0 && proc_fd_ops(fd, 0) == &inotify_ops) { char z; return p_read(fd, &z, 0); }
    if (!n) return proc_fd_kind(fd) ? 0 : -EBADF;
    size_t cap = n > IOBUF ? IOBUF : (size_t)n;
    vfs_file *vf = p_file(fd);
    if (off >= 0 && !vf && proc_fd_ops(fd, 0) != &memfd_ops && proc_fd_ops(fd, 0) != &pmem_ops) return proc_fd_kind(fd) ? -ESPIPE : -EBADF;
    int look = vf && FENCED(t);                         /* is what was read its file's, or a newer one's in its place? */
    char *who = look ? fence_who(fd) : 0, *kb = io_buf(&cap, may_split(fd, vf));
    if (!kb) { kmfree(who); return -ENOMEM; }
    int reg = 0;                                        /* a file: read all of n, as Linux does */
    struct vfs_stat st;
    if (vf && n > cap && !vfs_fstat(vf, &st)) {
        reg = S_ISREG(st.mode);
        /* a device that hands out whole messages (a camera frame per read) gets them in one
         * piece, up to 4 MiB */
        if (S_ISCHR(st.mode)) {
            size_t big = n > (4u << 20) ? (4u << 20) : (size_t)n;
            char *kb2 = kmalloc(big);
            if (kb2) { kmfree(kb); kb = kb2; cap = big; }
        }
    }
    uint64_t done = 0;
    long res = 0;
    for (;;) {
        size_t c = n - done > cap ? cap : (size_t)(n - done);
        if (look && p_file(fd) != vf) { res = -EBADF; break; }     /* another thread gave the number a new meaning */
        ssize_t r = off < 0 ? p_read(fd, kb, c) : vf ? vfs_pread(vf, kb, c, (uint64_t)off + done)
                                                     : ptr_pio(fd, (uint64_t)off + done, kb, c, 0);
        if (look && r >= 0 && !fence_still(UFENCE(t->up), vf, who)) r = -ESTALE;
        if (r > 0 && ucopy_out(MM(t), buf + done, kb, (size_t)r, 1)) r = -EFAULT;
        if (r < 0) { res = r; break; }
        done += (uint64_t)r;
        if ((size_t)r < c || !reg || done >= n) break;
    }
    if (!vf && n > cap && done == cap) ux_sock_cut(fd);
    kmfree(kb);
    kmfree(who);
    return done ? (long)done : res;
}

static long do_write1(struct uthread *t, int fd, uint64_t buf, uint64_t n, int64_t off, struct smap *sm);
/* writes to files by path (calls, bytes, time), for /proc/cpustat: what a program's writes cost */
static struct { char path[56]; uint32_t n; uint64_t bytes, us; } wstat[16];
static void wstat_add(int fd, uint64_t bytes, uint64_t us)
{
    char p[VFS_PATH_MAX];
    if (proc_fd_path(fd, p, sizeof p) < 0) return;
    const char *q = strlen(p) > 55 ? p + strlen(p) - 55 : p;
    int free_i = -1, min_i = 0;
    for (int i = 0; i < 16; i++) {
        if (wstat[i].n && !strcmp(wstat[i].path, q)) { wstat[i].n++; wstat[i].bytes += bytes; wstat[i].us += us; return; }
        if (!wstat[i].n && free_i < 0) free_i = i;
        if (wstat[i].us < wstat[min_i].us) min_i = i;
    }
    int i = free_i >= 0 ? free_i : min_i;
    strlcpy(wstat[i].path, q, sizeof wstat[i].path);
    wstat[i].n = 1; wstat[i].bytes = bytes; wstat[i].us = us;
}
int ux_wstat_text(char *b, size_t cap)
{
    int l = 0;
    for (int k = 0; k < 8 && (size_t)l + 100 < cap; k++) {
        int best = -1;
        for (int i = 0; i < 16; i++) if (wstat[i].n && (best < 0 || wstat[i].us > wstat[best].us)) best = i;
        if (best < 0) break;
        l += ksnprintf(b + l, cap - (size_t)l, "writes: %s %u calls %llu KiB %llu ms\n", wstat[best].path, wstat[best].n,
                       (unsigned long long)(wstat[best].bytes >> 10), (unsigned long long)(wstat[best].us / 1000));
        wstat[best].n = 0;
    }
    memset(wstat, 0, sizeof wstat);
    return l;
}

static long do_write(struct uthread *t, int fd, uint64_t buf, uint64_t n, int64_t off)
{
    if (proc_fd_kind(fd) == 1) {                        /* a file: count it */
        struct pfile *pin = proc_fd_get(fd);            /* see do_read */
        uint64_t t0 = clock_us();
        struct smap *sm = sm_for_fd(fd, p_file(fd));    /* wine-files: the file's shared pages get the bytes too */
        long r = do_write1(t, fd, buf, n, off, sm);
        if (sm) sm_put(&sm->vf);
        if (r > 0) wstat_add(fd, (uint64_t)r, clock_us() - t0);
        if (pin) proc_pfile_put(pin);
        return r;
    }
    struct pfile *pin = proc_fd_get(fd);                /* recv-spin: a socket, pipe or eventfd too: a write that waits keeps */
    long r = do_write1(t, fd, buf, n, off, 0);          /* what it waits on when another thread closes the fd (see ux_sys_sock) */
    if (pin) proc_pfile_put(pin);
    return r;
}

static long do_write1(struct uthread *t, int fd, uint64_t buf, uint64_t n, int64_t off, struct smap *sm)
{
    if (!n) return proc_fd_kind(fd) ? 0 : -EBADF;
    if (FENCED(t) && n > FENCE_ONCE) n = FENCE_ONCE;
    size_t cap = n > IOBUF ? IOBUF : (size_t)n;
    char *kb = io_buf(&cap, may_split(fd, p_file(fd)));
    if (!kb) return -ENOMEM;
    vfs_file *vf = off >= 0 ? p_file(fd) : 0;
    int mfd = off >= 0 && !vf && (proc_fd_ops(fd, 0) == &memfd_ops || proc_fd_ops(fd, 0) == &pmem_ops);   /* and /proc/PID/mem (ux_ptrace.c) */
    if (off >= 0 && !vf && !mfd) { kmfree(kb); return proc_fd_kind(fd) ? -ESPIPE : -EBADF; }
    vfs_file *smf = sm ? p_file(fd) : 0;                /* wine-files (linux.c, sm_absorb) */
    uint64_t done = 0;
    long res = 0;
    while (done < n) {
        size_t c = n - done > cap ? cap : (size_t)(n - done);
        if (ucopy_in(MM(t), kb, buf + done, c, 1)) { res = -EFAULT; break; }
        uint64_t at = 0;
        if (smf) {                                      /* into the shared pages first: see sm_absorb */
            at = off >= 0 ? (uint64_t)off + done : sm_place(fd, smf);
            sm_absorb(sm, at, (const uint8_t *)kb, c);
        }
        ssize_t w = FENCED(t) ? fence_write(t, fd, vf, kb, c, off < 0 ? -1 : off + (int64_t)done) : NEED;
        if (w == NEED) w = off < 0 ? p_write(fd, kb, c) : vf ? vfs_pwrite(vf, kb, c, (uint64_t)off + done)
                                                      : ptr_pio(fd, (uint64_t)off + done, kb, c, 1);
        if (smf && w < (ssize_t)c) {
            size_t ok = w > 0 ? (size_t)w : 0;
            sm_unabsorb(sm, smf, at + ok, c - ok);
        }
        if (w < 0) { res = w; break; }
        ux_tee(fd, kb, (size_t)w);
        done += (uint64_t)w;
        if ((size_t)w < c) break;
    }
    kmfree(kb);
    return done ? (long)done : res;
}

static long do_iov(struct uthread *t, int fd, uint64_t uiov, long cnt, int wr, int64_t off)
{
    if (cnt < 0 || cnt > 1024) return -EINVAL;
    long total = 0;
    for (long i = 0; i < cnt; i++) {
        uint64_t iov[2];
        if (ucopy_in(MM(t), iov, uiov + 16 * (uint64_t)i, 16, 1)) return total ? total : -EFAULT;
        if (!iov[1]) continue;
        long r = wr ? do_write(t, fd, iov[0], iov[1], off >= 0 ? off + total : -1)
                    : do_read(t, fd, iov[0], iov[1], off >= 0 ? off + total : -1);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < iov[1] || (FENCED(t) && total >= FENCE_ONCE)) break;
    }
    return total;
}

/* -------------------------------------------------------------- open, stat */
/* what /dev/stdin, /dev/stdout, /dev/stderr and /dev/fd/N name: the caller's own descriptor N; -2: the
 * directory /dev/fd; -1: another path (the nodes of these names are only there for `ls /dev`: ux_fs_init) */
static int dev_fd(const char *abs)
{
    if (strncmp(abs, "/dev/", 5)) return -1;
    const char *q = abs + 5;
    if (*q == 's') return !strcmp(q, "stdin") ? 0 : !strcmp(q, "stdout") ? 1 : !strcmp(q, "stderr") ? 2 : -1;
    if (strncmp(q, "fd", 2) || (q[2] && q[2] != '/')) return -1;
    if (!q[2]) return -2;
    int n = 0;
    for (q += 3; *q >= '0' && *q <= '9' && n < 100000; q++) n = n * 10 + (*q - '0');
    return *q ? -1 : n;
}
static int tun_n;                                       /* net_tun.c: /dev/net/tun */
static long tun_open(int kf, int cloexec);
long tun_ioctl(struct uthread *t, int fd, uint32_t req, uint64_t arg);
long tun_rw(struct uthread *t, int nr, int fd, uint64_t a1, uint64_t a2);
static long do_open(struct uthread *t, long dirfd, uint64_t upath, int flags, uint32_t mode)
{
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    int r = at_path(t, dirfd, upath, abs, 0);
    if (r) { kmfree(abs); return r; }
    int kf = flags & (O_RDONLY | O_WRONLY | O_RDWR | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_NONBLOCK |
                      O_DIRECTORY | O_NOFOLLOW);
    if (flags & L_O_PATH) kf = (kf & ~3) | O_RDONLY;
    if (!strncmp(abs, "/proc/self/fd/", 14) && abs[14] >= '0' && abs[14] <= '9') {
        int n = 0;
        const char *q = abs + 14;
        while (*q >= '0' && *q <= '9' && n < 100000) n = n * 10 + (*q++ - '0');
        kmfree(abs);
        return *q ? -ENOENT : ux_fd_reopen(n, kf, (flags & L_O_CLOEXEC) != 0);
    }
    if (FENCED(t) && !strcmp(abs, "/dev")) { kmfree(abs); return ux_dev_dir(kf, (flags & L_O_CLOEXEC) != 0); }
    int dn = dev_fd(abs);
    if (dn != -1) {
        kmfree(abs);
        if (dn == -2) return ux_fd_dir(kf, (flags & L_O_CLOEXEC) != 0);
        /* a new descriptor for the file that N has open now, as on Linux (bash's process substitution) */
        int nfd = proc_fd_kind(dn) ? p_dup(dn) : -ENOENT;
        if (nfd >= 0 && (flags & L_O_CLOEXEC)) proc_fd_cloexec(nfd, 1);
        return nfd;
    }
    if (!strncmp(abs, "/proc/", 6) || !strcmp(abs, "/proc")) {     /* /proc/<tid>/stat and friends */
        long pfd = ux_proc_open(abs, kf, (flags & L_O_CLOEXEC) != 0);
        if (pfd != -ENOSYS) { kmfree(abs); return pfd; }
    }
    if (ux_shm_is(abs)) {                               /* /dev/shm/NAME is a named memfd */
        long sfd = ux_shm_open(abs, kf, mode, (flags & L_O_CLOEXEC) != 0);
        kmfree(abs);
        return sfd;
    }
    if (!strcmp(abs, "/dev/net/tun")) { kmfree(abs); return tun_open(kf, (flags & L_O_CLOEXEC) != 0); }
    if (((kf & O_ACCMODE) != O_RDONLY || (kf & (O_CREAT | O_TRUNC))) && own_guard(abs, 1, 0)) { kmfree(abs); return -EPERM; }
    uint64_t t0 = clock_ns();
    int fd = p_open(abs, kf, mode);
    pth_add(PTH_OPEN, t0);
    if (fd == -ENOENT && !strcmp(abs, "/etc/mtab")) { kmfree(abs); return ux_proc_open("/proc/mounts", kf, (flags & L_O_CLOEXEC) != 0); }   /* a link to it on Linux; Java's free-space query */
    {   /* cmdline linux.trace_open=N logs the first N opens of Linux programs */
        static long left = -1;
        if (left < 0) left = kcmdline_int("linux.trace_open", 0);
        if (left > 0) { left--; klog(KLOG_INFO, "linux: open %s flags %x -> %d", abs, flags, fd); }
    }
    kmfree(abs);
    if (fd >= 0 && (flags & L_O_CLOEXEC)) proc_fd_cloexec(fd, 1);
    return fd;
}

/* /dev/shm (a directory, whatever the disk has) and the
 * named memfds in it; -ENOSYS for every other path */
static int shm_path_stat(const char *abs, struct vfs_stat *st)
{
    if (!strcmp(abs, "/dev/shm")) {
        if (!vfs_stat(abs, st)) return 0;
        memset(st, 0, sizeof *st);
        st->mode = S_IFDIR | 01777;
        st->nlink = 2;
        st->ino = 0x5348;
        return 0;
    }
    if (!strncmp(abs, "/proc/", 6)) {                   /* /proc/<tid>/... */
        long r = ux_proc_stat(abs, st);
        if (r != -ENOSYS) return (int)r;
    }
    return (int)ux_shm_stat(abs, st);
}

/* /proc/self/fd/N: N if that fd is open (Chromium stats each entry of the listing), else -1 */
static int self_fd(const char *abs)
{
    int n = 0;
    const char *q = abs + 14;
    if (strncmp(abs, "/proc/self/fd/", 14) || !*q) return -1;
    while (*q >= '0' && *q <= '9' && n < 100000) n = n * 10 + (*q++ - '0');
    return !*q && proc_fd_kind(n) ? n : -1;
}

static int path_stat(const char *abs, int nofollow, struct vfs_stat *st)
{
    int sf = self_fd(abs);
    if (sf >= 0 && !nofollow) return fd_fstat(sf, st);
    if (sf >= 0) {                                      /* the link itself */
        memset(st, 0, sizeof *st);
        st->mode = S_IFLNK | 0700;
        st->nlink = 1;
        st->ino = 0x71000000ull + (uint64_t)sf;
        st->dev = 0x4;
        return 0;
    }
    if (nofollow && ux_proc_exe(abs)) {                 /* the link itself */
        memset(st, 0, sizeof *st);
        st->mode = S_IFLNK | 0777;
        st->nlink = 1;
        st->ino = 0x6FFFFFFFull;
        st->dev = 0x4;
        return 0;
    }
    int r = dev_fd(abs);
    if (r >= 0) {
        long e = proc_fd_kind(r) ? 0 : -ENOENT;
        if (!e && fence_hides()) e = fence_look(UFENCE(ux_cur()->up), r);       /* as fstat */
        return e ? (int)e : fd_fstat(r, st);
    }
    r = shm_path_stat(abs, st);
    if (r != -ENOSYS) return r;
    uint64_t t0 = clock_ns();
    r = nofollow ? vfs_lstat(abs, st) : vfs_stat(abs, st);
    pth_add(PTH_STAT, t0);
    /* wg-laptop: a bound socket's name; wine-files: or a file bind() made (UX_SOCK_MARK), also once its socket closed */
    if (!r && S_ISREG(st->mode) && !st->size && ((st->mode & UX_SOCK_MARK) || ux_sock_named(abs)))
        st->mode = S_IFSOCK | (st->mode & 0777);
    return r;
}

static long do_statat(struct uthread *t, long dirfd, uint64_t upath, uint64_t ust, int flags)
{
    struct vfs_stat st;
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    int r = at_path(t, dirfd, upath, abs, (flags & AT_EMPTY_PATH) != 0);
    if (r == 1) r = (int)dirfd == AT_FDCWD ? p_stat(".", &st) : fd_fstat((int)dirfd, &st);
    else if (!r) r = path_stat(abs, flags & AT_SYMLINK_NOFOLLOW, &st);
    kmfree(abs);
    return r ? r : stat_to_user(t, ust, &st);
}

/* statx (332) from the same stat; GLib calls it with no fallback */
static long do_statx(struct uthread *t, long dirfd, uint64_t upath, int flags, uint64_t ubuf)
{
    struct vfs_stat st;
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    int r = at_path(t, dirfd, upath, abs, (flags & AT_EMPTY_PATH) != 0);
    if (r == 1) r = (int)dirfd == AT_FDCWD ? p_stat(".", &st) : fd_fstat((int)dirfd, &st);
    else if (!r) r = path_stat(abs, flags & AT_SYMLINK_NOFOLLOW, &st);
    kmfree(abs);
    if (r) return r;
    uint8_t o[256];
    memset(o, 0, sizeof o);
    put32(o + 0, 0x7FF);                                /* STATX_BASIC_STATS */
    put32(o + 4, st.blksize ? st.blksize : 4096);
    put32(o + 16, nl_out(&st));
    put32(o + 20, st.uid);
    put32(o + 24, st.gid);
    o[28] = (uint8_t)st.mode;
    o[29] = (uint8_t)(st.mode >> 8);
    put64(o + 32, st.ino);
    put64(o + 40, st.size);
    put64(o + 48, st.blocks);
    put64(o + 64, (uint64_t)st.atime);
    put64(o + 96, (uint64_t)st.ctime);
    put64(o + 112, (uint64_t)st.mtime);
    put32(o + 128, st.rdev >> 8);
    put32(o + 132, st.rdev & 0xFF);
    put32(o + 140, st.dev);
    return ucopy_out(MM(t), ubuf, o, sizeof o, 1) ? -EFAULT : 0;
}

static long do_access(struct uthread *t, long dirfd, uint64_t upath, int mode)
{
    struct vfs_stat st;
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    int r = at_path(t, dirfd, upath, abs, 0);
    if (!r) r = path_stat(abs, 0, &st);
    kmfree(abs);
    if (r) return r;
    if ((mode & 1) && !(st.mode & 0111) && !S_ISDIR(st.mode)) return -EACCES;
    return 0;
}

/* one-path calls: mkdir, rmdir, unlink, chdir, truncate, chmod */
/* chmod of the bare /proc/self/fd/N (also /dev/fd/N, /proc/PID/fd/N, cwd, root): the file that link names, followed as on Linux.
 * musl's fchmodat(AT_SYMLINK_NOFOLLOW) and its fchmod of an O_PATH descriptor chmod "/proc/self/fd/N": every Alpine program that
 * keeps a mode that way failed with ENOENT (GNU tar: "Cannot change mode to rwxr-xr-x: No such file or directory" for each folder,
 * exit status 2, folders left 0700).  self_through takes the form with a slash after N;  open, readlink and lstat of the bare
 * path keep their own handling. */
static int self_bare(struct uthread *t, char *out)
{
    size_t l = strlen(out);
    if (l < 9 || l + 2 >= VFS_PATH_MAX || out[l - 1] == '/' || (out[1] != 'p' && out[1] != 'd') || CAGED(t) || FENCED(t)) return 0;   /* the fence looked at the link, not at its file */
    char *c = kmalloc(VFS_PATH_MAX);
    if (!c) return -ENOMEM;
    memcpy(c, out, l);
    c[l] = '/';
    c[l + 1] = 0;
    int r = self_through(t, c);
    if (!r && !(!strncmp(c, out, l) && c[l] == '/' && !c[l + 1])) strlcpy(out, c, VFS_PATH_MAX);
    kmfree(c);
    return r;
}

static long do_path1(struct uthread *t, long dirfd, uint64_t upath, int what, uint64_t arg)
{
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    int r = at_path(t, dirfd, upath, abs, 0);
    if (!r && what == 5) r = self_bare(t, abs);                             /* tar-modes */
    if (!r && what != 3 && own_guard(abs, what != 2, 0)) r = -EPERM;
    if (!r) {
        switch (what) {
        case 0: {
            uint32_t m = p_umask(0); p_umask(m); r = vfs_mkdir(abs, (uint32_t)arg & 07777 & ~m);
            struct vfs_stat st;                     /* an existing path is EEXIST, "/" and mount */
            if (r < 0 && r != -EEXIST && !vfs_lstat(abs, &st)) r = -EEXIST;   /* points too (busybox mkdir -p) */
            break;
        }
        case 1: r = vfs_rmdir(abs); break;
        case 2:
            if (!(arg & AT_REMOVEDIR) && ux_shm_is(abs)) r = (int)ux_shm_unlink(abs);
            else r = (arg & AT_REMOVEDIR) ? vfs_rmdir(abs) : vfs_unlink(abs);
            break;
        case 3: r = p_chdir(abs); break;
        case 4: r = vfs_truncate(abs, arg); break;
        case 5: {
            uint32_t m = (uint32_t)arg & 07777;
            struct vfs_stat ss;                         /* wine-files: a socket's file stays one (UX_SOCK_MARK) */
            if (!vfs_stat(abs, &ss) && S_ISREG(ss.mode) && !ss.size && (ss.mode & UX_SOCK_MARK)) m = (m & 0777) | UX_SOCK_MARK;
            r = vfs_chmod(abs, m);
            break; }
        }
    }
    kmfree(abs);
    return r;
}

static long do_rename(struct uthread *t, long d1, uint64_t u1, long d2, uint64_t u2)
{
    char *a = kmalloc(2 * VFS_PATH_MAX);
    if (!a) return -ENOMEM;
    int r = at_path(t, d1, u1, a, 0);
    if (!r) r = at_path(t, d2, u2, a + VFS_PATH_MAX, 0);
    if (!r && (own_guard(a, 0, 1) || own_guard(a + VFS_PATH_MAX, 0, 1))) r = -EPERM;
    if (!r) r = vfs_rename(a, a + VFS_PATH_MAX);
    kmfree(a);
    return r;
}

/* path (the open file N's or the working directory's, out) with its links followed, as Linux has it there; a
 * path that cannot be followed stays as it was named */
static int fence_real(char *p, int last, size_t known);                 /* ux_fence.c */
static long real_link(char *out, size_t cap, int n, int cwd)
{
    if (cap >= VFS_PATH_MAX && fence_real(out, 1, 0)) {
        int r = cwd ? p_getcwd(out, cap) : proc_fd_path(n, out, cap);
        if (r) return r;
    }
    return (long)strlen(out);
}
/* what readlink gives for the caller's open file N, as on Linux: its path; a pipe, socket or other object by its
 * kind ("pipe:[ino]", "socket:[ino]", "anon_inode:[eventfd]"); -ENOENT: N is not open */
static long fd_link(int n, char *out, size_t cap)
{
    int k = proc_fd_kind(n);
    if (!k) return -ENOENT;
    if (!proc_fd_path(n, out, cap)) return real_link(out, cap, n, 0);
    struct vfs_stat st;
    memset(&st, 0, sizeof st);
    p_fstat(n, &st);
    const struct kobj_ops *o = k == 4 ? proc_fd_ops(n, 0) : 0;
    const char *nm = o && o->name && *o->name ? o->name : 0;
    if (k == 2) return ksnprintf(out, cap, "pipe:[%llu]", (unsigned long long)st.ino);
    if (nm && !strncmp(nm, "anon_inode:", 11)) return ksnprintf(out, cap, "%s", nm);
    if (nm && !strcmp(nm, "socket")) return ksnprintf(out, cap, "socket:[%llu]", (unsigned long long)st.ino);
    if (nm && !strcmp(nm, "memfd")) return ksnprintf(out, cap, "/memfd: (deleted)");
    if (k == 3) return ksnprintf(out, cap, "/dev/tty");
    return ksnprintf(out, cap, "anon_inode:[%s]", nm ? nm : "unknown");
}
static int own_id(struct uthread *t, int id)
{
    if (id == proc_pid(t->p)) return 1;
    for (struct uthread *x = t->up->threads; x; x = x->next) if (x->tid == id) return 1;
    return 0;
}
static int dec_at(const char **q)                       /* a decimal number at *q (moved past it), -1: none */
{
    int v = 0;
    if (**q < '0' || **q > '9') return -1;
    while (**q >= '0' && **q <= '9' && v < 10000000) v = v * 10 + (*(*q)++ - '0');
    return v;
}
/* readlink of the caller's own /proc/self/fd/N, /proc/self/cwd and /proc/self/root (also by its own pid or one of
 * its thread ids, thread-self, task/TID), /dev/fd/N and /dev/std{in,out,err}, as on Linux. Open(path, O_PATH),
 * readlink("/proc/self/fd/N"), so every folder "does not exist".  The target goes to out (length); -ENOSYS: another path */
static long self_link(struct uthread *t, const char *abs, char *out, size_t cap)
{
    int n = dev_fd(abs);
    if (n == -2) return ksnprintf(out, cap, "/proc/self/fd");
    if (n >= 0 && abs[5] == 's') return ksnprintf(out, cap, "/proc/self/fd/%d", n);       /* /dev/stdin ... */
    if (n < 0) {
        if (strncmp(abs, "/proc/", 6)) return -ENOSYS;
        const char *q = abs + 6;
        if (!strncmp(q, "self/", 5)) q += 4;
        else if (!strncmp(q, "thread-self/", 12)) q += 11;
        else if (!own_id(t, dec_at(&q)) || *q != '/') return -ENOSYS;
        if (!strncmp(q, "/task/", 6)) {
            q += 6;
            if (!own_id(t, dec_at(&q)) || *q != '/') return -ENOSYS;
        }
        if (!strcmp(q, "/cwd")) { int r = p_getcwd(out, cap); return r ? r : real_link(out, cap, 0, 1); }
        if (!strcmp(q, "/root")) return ksnprintf(out, cap, "/");
        if (strncmp(q, "/fd/", 4)) return -ENOSYS;
        q += 4;
        n = dec_at(&q);
        if (n < 0 || *q) return -ENOSYS;
    }
    return fd_link(n, out, cap);
}

/* a path that goes on through the caller's own /proc/self/fd/N/ (also /proc/PID/fd/N, thread-self, task/TID,
 * /dev/fd/N) or /proc/self/cwd/ and /proc/self/root/ goes on from where that link points, as Linux's links there do: the open
 * folder's own path with its links followed (self_link). DeviOS said
 * ENOENT to every such path, so each Bash command stopped at "task output swap refused (tasks dir moved or linked)".
 * out is rewritten in place; 0 also when out is no such path; N not open: ENOENT; N a pipe or socket: ENOTDIR. */
static int self_through(struct uthread *t, char *out)
{
    const char *q;
    if (!strncmp(out, "/dev/fd/", 8)) {
        q = out + 8;
        if (dec_at(&q) < 0 || *q != '/') return 0;
    } else if (!strncmp(out, "/proc/", 6)) {
        q = out + 6;
        if (!strncmp(q, "self/", 5)) q += 4;
        else if (!strncmp(q, "thread-self/", 12)) q += 11;
        else if (!own_id(t, dec_at(&q)) || *q != '/') return 0;
        if (!strncmp(q, "/task/", 6)) {
            q += 6;
            if (!own_id(t, dec_at(&q)) || *q != '/') return 0;
        }
        if (!strncmp(q, "/cwd/", 5)) q += 4;
        else if (!strncmp(q, "/root/", 6)) q += 5;
        else if (!strncmp(q, "/fd/", 4)) {
            q += 4;
            if (dec_at(&q) < 0 || *q != '/') return 0;
        } else return 0;
    } else return 0;
    char *b = kmalloc(2 * VFS_PATH_MAX), *to = b + VFS_PATH_MAX;
    if (!b) return -ENOMEM;
    size_t pre = (size_t)(q - out);
    memcpy(b, out, pre);
    b[pre] = 0;
    long l = self_link(t, b, to, VFS_PATH_MAX);
    int r;
    if (l < 0) r = l == -ENOSYS ? 0 : (int)l;
    else if (l >= VFS_PATH_MAX) r = -ENAMETOOLONG;
    else if (to[0] != '/') r = -ENOTDIR;                /* pipe:[ino], socket:[ino] ... */
    else if (strlen(to) + strlen(q) >= VFS_PATH_MAX) r = -ENAMETOOLONG;
    else {
        strlcat(to, q, VFS_PATH_MAX);
        r = p_abspath(to, out, VFS_PATH_MAX);
    }
    kmfree(b);
    return r;
}

static long do_readlink(struct uthread *t, long dirfd, uint64_t upath, uint64_t ubuf, uint64_t n)
{
    char *a = kmalloc(2 * VFS_PATH_MAX);
    if (!a) return -ENOMEM;
    int r = at_path(t, dirfd, upath, a, 0);
    ssize_t l = r;
    if (!r) {
        const char *exe = strcmp(a, "/proc/self/exe") ? ux_proc_exe(a) : 0;
        if (exe) {                                      /* another process's */
            struct vfs_stat st;
            strlcpy(a, exe, VFS_PATH_MAX);
            l = (ssize_t)ksnprintf(a + VFS_PATH_MAX, VFS_PATH_MAX, "%s%s", a, vfs_stat(a, &st) ? " (deleted)" : "");
            if (l >= VFS_PATH_MAX) l = VFS_PATH_MAX - 1;
        } else if (!strcmp(a, "/proc/self/exe")) {
            struct uthread *me = t;
            (void)me;
            l = proc_fd_path(-1, a + VFS_PATH_MAX, VFS_PATH_MAX);
            if (!l) l = (ssize_t)strlen(a + VFS_PATH_MAX);
        } else {
            l = self_link(t, a, a + VFS_PATH_MAX, VFS_PATH_MAX);
            if (l >= VFS_PATH_MAX) l = VFS_PATH_MAX - 1;
            if (l == -ENOSYS) {
                uint64_t t0 = clock_ns();
                l = vfs_readlink(a, a + VFS_PATH_MAX, VFS_PATH_MAX);
                pth_add(PTH_LINK, t0);
            }
        }
    }
    if (l > 0) {
        if ((uint64_t)l > n) l = (ssize_t)n;
        if (ucopy_out(MM(t), ubuf, a + VFS_PATH_MAX, (size_t)l, 1)) l = -EFAULT;
    }
    kmfree(a);
    return l;
}

/* -------------------------------------------------------------- directories */
/* an entry is read only when the longest there can be still fits, so none is ever left over.  It used to be kept for the
 * next call under the file's address: a folder closed before its end and opened again (rm -r) mostly has the same address and began
 * with that old name, which could be gone by then ("No such file or directory"); ext4's order of names showed it, XFS had it too */
#define DENT_MAX ((19 + VFS_NAME_MAX + 1 + 7) & ~7)

static long do_getdents64_1(struct uthread *t, int fd, uint64_t ubuf, uint64_t n);
static long do_getdents64(struct uthread *t, int fd, uint64_t ubuf, uint64_t n)
{
    struct pfile *pin = proc_fd_get(fd);                /* see do_read */
    long r = do_getdents64_1(t, fd, ubuf, n);
    if (pin) proc_pfile_put(pin);
    return r;
}
static long do_getdents64_1(struct uthread *t, int fd, uint64_t ubuf, uint64_t n)
{
    vfs_file *vf = p_file(fd);
    if (!vf) return proc_fd_kind(fd) ? ux_proc_getdents(t, fd, ubuf, n) : -EBADF;   /* /proc/PID, task */
    size_t cap = n > 32768 ? 32768 : (size_t)n;
    char *who = FENCED(t) ? fence_who(fd) : 0;
    uint8_t *kb = kmalloc(cap);
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!kb || !de) { kmfree(kb); kmfree(de); kmfree(who); return -ENOMEM; }
    size_t pos = 0;
    long res = 0;
    for (;;) {
        if (pos && pos + DENT_MAX > cap) break;
        uint64_t t0 = clock_ns();
        int r = vfs_readdir(vf, de);
        pth_add(PTH_DIR, t0);
        if (r < 0) { res = r; break; }
        if (r == 0) break;
        size_t nl = strlen(de->name);
        size_t rl = (19 + nl + 1 + 7) & ~(size_t)7;
        if (pos + rl > cap) { res = -EINVAL; break; }       /* only with a buffer smaller than DENT_MAX */
        uint8_t *e = kb + pos;
        memset(e, 0, rl);
        put64(e, de->ino ? de->ino : 1);
        put64(e + 8, pos + rl);
        e[16] = (uint8_t)rl;
        e[17] = (uint8_t)(rl >> 8);
        e[18] = de->type;
        memcpy(e + 19, de->name, nl);
        pos += rl;
    }
    if (FENCED(t) && !fence_still(UFENCE(t->up), vf, who)) { pos = 0; res = -ESTALE; }    /* another folder has its place by now */
    if (pos) res = ucopy_out(MM(t), ubuf, kb, pos, 1) ? -EFAULT : (long)pos;
    kmfree(kb);
    kmfree(de);
    kmfree(who);
    return res;
}

/* -------------------------------------------------------------- pipes, fds */
static long do_pipe(struct uthread *t, uint64_t ufds, int flags)
{
    int fds[2];
    int r = p_pipe(fds);
    if (r) return r;
    if (flags & L_O_CLOEXEC) { proc_fd_cloexec(fds[0], 1); proc_fd_cloexec(fds[1], 1); }
    if (flags & O_NONBLOCK) {
        proc_fd_setflags(fds[0], proc_fd_getflags(fds[0]) | O_NONBLOCK);
        proc_fd_setflags(fds[1], proc_fd_getflags(fds[1]) | O_NONBLOCK);
    }
    if (ucopy_out(MM(t), ufds, fds, 8, 1)) { p_close(fds[0]); p_close(fds[1]); return -EFAULT; }
    return 0;
}

static long flk_fcntl(struct uthread *t, int fd, int cmd, uint64_t arg);      /* ux_lock.c */
static long flk_flock(struct uthread *t, int fd, int op);                     /* ux_lock.c */
static void plk_closing(struct uthread *t, int fd);
static long do_fcntl(struct uthread *t, int fd, int cmd, uint64_t arg)
{
    (void)t;
    switch (cmd) {
    case 0: return proc_fd_dupfrom(fd, (int)arg);
    case 1030: { int n = proc_fd_dupfrom(fd, (int)arg); if (n >= 0) proc_fd_cloexec(n, 1); return n; }
    case 1: { int c = proc_fd_getcloexec(fd); return c < 0 ? c : c ? FD_CLOEXEC : 0; }
    case 2: return proc_fd_cloexec(fd, (int)(arg & FD_CLOEXEC));
    case 3: return proc_fd_getflags(fd);
    case 4: return proc_fd_setflags(fd, (int)arg);
    /* F_GETLK, F_SETLK, F_SETLKW are real (ux_lock.c).  Until then every lock was granted and F_GETLK said F_UNLCK
     * (one that said "locked" made SQLite's WAL in Firefox try again for ever); now F_GETLK says F_UNLCK when only
     * the caller's own locks are there, as on Linux */
    case 5: case 6: case 7: return flk_fcntl(t, fd, cmd, arg);
    case 36: case 37: case 38: return flk_fcntl(t, fd, cmd, arg);    /* F_OFD_GETLK, SETLK, SETLKW (ux_lock.c) */
    case 1033: case 1034: return ux_memfd_fcntl(fd, cmd, arg);   /* F_ADD_SEALS, F_GET_SEALS */
    case 1031: case 1032:                               /* F_SETPIPE_SZ, F_GETPIPE_SZ */
        if (proc_fd_kind(fd) != 2) return proc_fd_kind(fd) ? -EBADF : -EBADF;
        return 65536;
    case 1024: case 1025: case 1026: return 0;          /* F_SETLEASE, F_GETLEASE, F_NOTIFY */
    }
    return -EINVAL;
}

/* -------------------------------------------------------------- terminals */
static long do_ioctl(struct uthread *t, int fd, uint32_t req, uint64_t arg)
{
    vfs_file *vf = p_file(fd);
    struct mm *mm = MM(t);
    if (!vf) {
        int kind = proc_fd_kind(fd);
        if (!kind) return -EBADF;
        long sr = ux_sock_ioctl(fd, req, arg, t);
        if (sr != -ENOSYS && sr != -ENOTTY) return sr;
        if ((sr = tun_ioctl(t, fd, req, arg)) != -ENOSYS) return sr;
        switch (req) {
        case 0x5421: {                                  /* FIONBIO */
            int on;
            if (ucopy_in(mm, &on, arg, 4, 1)) return -EFAULT;
            int f = proc_fd_getflags(fd);
            return proc_fd_setflags(fd, on ? f | O_NONBLOCK : f & ~O_NONBLOCK); }
        case 0x5451: return proc_fd_cloexec(fd, 1);     /* FIOCLEX */
        case 0x5450: return proc_fd_cloexec(fd, 0);
        case 0x541B: if (kind == 2) {                   /* FIONREAD on a pipe */
            int v = proc_fd_pipe_avail(fd);
            return ucopy_out(mm, arg, &v, 4, 1) ? -EFAULT : 0; }
            break;
        }
        return -ENOTTY;
    }
    size_t tsz = 36;                                    /* struct termios; termios2 (TCGETS2...) is 44 */
    if (req == 0x802C542A || (req >= 0x402C542B && req <= 0x402C542D)) {
        tsz = 44;
        req = req == 0x802C542A ? 0x5401 : req - 0x402C542B + 0x5402;
    }
    switch (req) {
    case 0x5401: {                                      /* TCGETS */
        struct p_termios pt;
        int r = vfs_ioctl(vf, TTY_TCGETS, &pt);
        if (r) return r;
        uint8_t k[44];
        memset(k, 0, sizeof k);
        uint32_t ifl = (pt.flags & P_ICRNL) ? 0x100 : 0;
        uint32_t ofl = (pt.flags & P_ONLCR) ? 0x5 : 0;
        uint32_t lfl = ((pt.flags & P_ISIG) ? 0x1 : 0) | ((pt.flags & P_ICANON) ? 0x2 : 0) |
                       ((pt.flags & P_ECHO) ? 0x8 | 0x10 | 0x20 | 0x200 | 0x800 : 0) | 0x8000;
        put32(k, ifl);
        put32(k + 4, ofl);
        put32(k + 8, 0xBF);
        put32(k + 12, lfl);
        uint8_t *cc = k + 17;
        cc[0] = 3; cc[1] = 28; cc[2] = 127; cc[3] = 21; cc[4] = 4;
        cc[5] = pt.vtime; cc[6] = pt.vmin; cc[8] = 17; cc[9] = 19; cc[10] = 26;
        put32(k + 36, 38400);
        put32(k + 40, 38400);
        return ucopy_out(mm, arg, k, tsz, 1) ? -EFAULT : 0; }
    case 0x5402: case 0x5403: case 0x5404: {           /* TCSETS, TCSETSW, TCSETSF */
        uint8_t k[36];
        if (ucopy_in(mm, k, arg, 36, 1)) return -EFAULT;
        uint32_t ifl, ofl, lfl;
        memcpy(&ifl, k, 4);
        memcpy(&ofl, k + 4, 4);
        memcpy(&lfl, k + 12, 4);
        struct p_termios pt;
        pt.flags = ((lfl & 0x2) ? P_ICANON : 0) | ((lfl & 0x8) ? P_ECHO : 0) | ((lfl & 0x1) ? P_ISIG : 0) |
                   ((ifl & 0x100) ? P_ICRNL : 0) | (((ofl & 0x5) == 0x5) ? P_ONLCR : 0);
        pt.vtime = k[17 + 5];
        pt.vmin = k[17 + 6];
        return vfs_ioctl(vf, req == 0x5404 ? TTY_TCSETSF : req == 0x5403 ? TTY_TCSETSW : TTY_TCSETS, &pt); }
    case 0x5413: {                                      /* TIOCGWINSZ */
        struct tty_winsize ws;
        int r = vfs_ioctl(vf, TTY_TIOCGWINSZ, &ws);
        if (r) return r;
        return ucopy_out(mm, arg, &ws, sizeof ws, 1) ? -EFAULT : 0; }
    case 0x5414: {
        struct tty_winsize ws;
        if (ucopy_in(mm, &ws, arg, sizeof ws, 1)) return -EFAULT;
        return vfs_ioctl(vf, TTY_TIOCSWINSZ, &ws); }
    case 0x540F: {                                      /* TIOCGPGRP */
        int pg;
        int r = vfs_ioctl(vf, TTY_TIOCGPGRP, &pg);
        if (r) return r;
        return ucopy_out(mm, arg, &pg, 4, 1) ? -EFAULT : 0; }
    case 0x5410: {
        int pg;
        if (ucopy_in(mm, &pg, arg, 4, 1)) return -EFAULT;
        return vfs_ioctl(vf, TTY_TIOCSPGRP, &pg); }
    case 0x5421: {                                      /* FIONBIO */
        int on;
        if (ucopy_in(mm, &on, arg, 4, 1)) return -EFAULT;
        int f = proc_fd_getflags(fd);
        return proc_fd_setflags(fd, on ? f | O_NONBLOCK : f & ~O_NONBLOCK); }
    case 0x5451: return proc_fd_cloexec(fd, 1);         /* FIOCLEX */
    case 0x5450: return proc_fd_cloexec(fd, 0);
    }
    /* V4L2 (type 'V', uvc_v4l2.c): the argument is copied in and out by the size and
     * direction the request number encodes (_IOC: dir << 30 | size << 16 | type << 8 | nr) */
    uint32_t dir = req >> 30, sz = (req >> 16) & 0x3FFF;
    if (((req >> 8) & 0xFF) == 'V' && dir && sz && sz <= 1024) {
        uint8_t kb[1024];
        if (ucopy_in(mm, kb, arg, sz, 1)) return -EFAULT;
        int r = vfs_ioctl(vf, req, kb);
        if (!r && (dir & 2) && ucopy_out(mm, arg, kb, sz, 1)) return -EFAULT;
        return r;
    }
    long pr = pcm_ioctl(vf, req, arg, mm);
    if (pr != -ENOTTY) return pr;
    /* a device that reads the program's argument itself (DRM: its structs point at more) */
    struct vfs_linux_ioctl li = { req, arg, mm };
    int lr = vfs_ioctl(vf, VFS_IOC_LINUX, &li);
    if (lr != -ENOTTY) return lr;
    return vfs_ioctl(vf, req, 0) == -ENOTTY ? -ENOTTY : -EINVAL;
}

/* -------------------------------------------------------------- poll, select */
/* pipes and kernel objects kick (kobj.h); files and
 * terminals cannot, so a wait that watches one re-checks every few ms */
static int fd_slow(int fd) { return proc_fd_slow(fd); }

static long do_poll(struct uthread *t, uint64_t ufds, uint64_t nfds, int64_t timeout_ns)
{
    if (nfds > 4096) return -EINVAL;
    uint8_t *k = kmalloc(nfds * 8 + 8);
    if (!k) return -ENOMEM;
    if (nfds && ucopy_in(MM(t), k, ufds, nfds * 8, 1)) { kmfree(k); return -EFAULT; }
    uint64_t deadline = until(timeout_ns), ln_dl;
    if (ln_again(t, 7, &ln_dl) && ln_dl) deadline = ln_dl;     /* it began without the kernel's lock */
    for (uint64_t i = 0; i < nfds && nfds <= LN_POLLMAX && (!FENCED(t) || fence_lane(t)); i++) {      /* smp-linux: was LN_FDS; fence_lane */
        int fd;
        memcpy(&fd, k + 8 * i, 4);
        if (fd >= 0) ln_note(t, fd);
    }
    long res;
    for (;;) {
        int n = 0, slow = 0;
        struct kpset ks = { 0 };                        /* what may wake this wait */
        struct ksnap sn;
        ksnap_take(&sn);
        for (uint64_t i = 0; i < nfds; i++) {
            int fd;
            int16_t ev, rev = 0;
            memcpy(&fd, k + 8 * i, 4);
            memcpy(&ev, k + 8 * i + 4, 2);
            if (fd >= 0) {
                int m = pcm_poll(p_file(fd), proc_fd_poll(fd));
                if (m < 0) rev = 0x20;                  /* POLLNVAL */
                else rev = (int16_t)(m & ((uint16_t)ev | 0x18));
                if (m >= 0 && fd_slow(fd)) slow = 1;
                if (m >= 0) kpset_add(&ks, ux_fd_kobj(fd));
            }
            memcpy(k + 8 * i + 6, &rev, 2);
            if (rev) n++;
        }
        if (n || timeout_ns == 0 || (deadline && clock_ns() >= deadline)) { res = n; break; }
        if (ksnap_sleep(t, &sn, deadline, slow, &ks)) { res = -EINTR; break; }
    }
    if (res >= 0 && nfds && ucopy_out(MM(t), ufds, k, nfds * 8, 1)) res = -EFAULT;
    kmfree(k);
    return res;
}

static long do_select(struct uthread *t, int nfds, uint64_t ur, uint64_t uw, uint64_t ue, int64_t timeout_ns)
{
    if (nfds < 0 || nfds > 1024) return -EINVAL;
    size_t bytes = (size_t)((nfds + 63) / 64) * 8;
    uint64_t in[3][16], out[3][16];
    uint64_t u[3] = { ur, uw, ue };
    memset(in, 0, sizeof in);
    for (int s = 0; s < 3; s++)
        if (u[s] && bytes && ucopy_in(MM(t), in[s], u[s], bytes, 1)) return -EFAULT;
    uint64_t deadline = until(timeout_ns);
    long res;
    for (;;) {
        int n = 0, slow = 0;
        struct kpset ks = { 0 };
        struct ksnap sn;
        ksnap_take(&sn);
        memset(out, 0, sizeof out);
        for (int fd = 0; fd < nfds; fd++) {
            uint64_t b = 1ull << (fd & 63);
            int w = fd >> 6;
            if (!((in[0][w] | in[1][w] | in[2][w]) & b)) continue;
            int m = proc_fd_poll(fd);
            if (m < 0) return -EBADF;
            if (fd_slow(fd)) slow = 1;
            kpset_add(&ks, ux_fd_kobj(fd));
            if ((in[0][w] & b) && (m & (VFS_POLLIN | VFS_POLLHUP | KP_ERR))) { out[0][w] |= b; n++; }
            if ((in[1][w] & b) && (m & (VFS_POLLOUT | KP_ERR))) { out[1][w] |= b; n++; }
            if ((in[2][w] & b) && (m & KP_PRI)) { out[2][w] |= b; n++; }
        }
        if (n || timeout_ns == 0 || (deadline && clock_ns() >= deadline)) { res = n; break; }
        if (ksnap_sleep(t, &sn, deadline, slow, &ks)) { res = -EINTR; break; }
    }
    if (res >= 0)
        for (int s = 0; s < 3; s++)
            if (u[s] && bytes && ucopy_out(MM(t), u[s], out[s], bytes, 1)) return -EFAULT;
    return res;
}

static int64_t ts_limit(struct uthread *t, uint64_t u, int usec)
{
    if (!u) return -1;
    int64_t v[2];
    if (ucopy_in(MM(t), v, u, 16, 1)) return -1;
    return ts_ns(v[0], usec ? (int64_t)((uint64_t)v[1] * 1000) : v[1]);
}

static long do_statfs(struct uthread *t, const char *path, uint64_t u)
{
    struct vfs_statfs s;
    int r = vfs_statfs(path, &s);
    if (r) return r;
    if (!strcmp(s.fstype, "tmpfs") || !strcmp(s.fstype, "ramfs")) {
        /* tmp-room:  Now as Linux's tmpfs: at most half the memory, what is free of it is left */
        uint64_t tot, fr, used;
        pm_stats(&tot, &fr, &used);
        uint64_t bs = s.bsize ? s.bsize : 4096, inuse = s.blocks > s.bfree ? s.blocks - s.bfree : 0;
        uint64_t cap = tot * 4096 / 2 / bs, room = s.bfree + fr * 4096 / bs;
        uint64_t left = cap > inuse ? cap - inuse : 0;
        if (room > left) room = left;
        s.bfree = s.bavail = room;
        s.blocks = inuse + room;
    }
    uint8_t o[120];
    memset(o, 0, sizeof o);
    uint64_t type = !strcmp(s.fstype, "xfs") ? 0x58465342 : !strcmp(s.fstype, "ext4") ? 0xEF53 : !strcmp(s.fstype, "proc") ? 0x9fa0 : 0x01021994;
    put64(o, type);
    put64(o + 8, s.bsize);
    put64(o + 16, s.blocks);
    put64(o + 24, s.bfree);
    put64(o + 32, s.bavail);
    put64(o + 40, s.files);
    put64(o + 48, s.ffree);
    put64(o + 64, 255);
    put64(o + 72, s.bsize);
    return ucopy_out(MM(t), u, o, sizeof o, 1) ? -EFAULT : 0;
}

/* -------------------------------------------------------------- dispatcher */
/* futimens and fchmod.  The VFS sets a file's times and mode by path: the path the file was opened with,
 * if it still names the same file; else nothing changes (0, as before) */
static long fd_attr(int fd, int mode, uint64_t val)
{
    struct pfile *pin = proc_fd_get(fd);
    if (!pin) return -EBADF;
    vfs_file *vf = p_file(fd);
    struct vfs_stat a, b;
    long r = 0;
    char *path = vf ? kmalloc(VFS_PATH_MAX) : 0;
    if (path && !proc_fd_path(fd, path, VFS_PATH_MAX) && !vfs_fstat(vf, &a) && !vfs_stat(path, &b) &&
        a.dev == b.dev && a.ino == b.ino && (S_ISREG(a.mode) || S_ISDIR(a.mode)))
        r = (r = fence_fdattr(path)) ? r : mode ? vfs_chmod(path, (uint32_t)val & 07777) : vfs_utime(path, (int64_t)val);
    kmfree(path);
    proc_pfile_put(pin);
    return r;
}
/* ext4-chown: chown, fchown, lchown, fchownat.  They answered 0 and changed nothing:  Every program is root here (getuid
 * 0), so the owner changes; the core's vfs_chown (found by name: a core without it answers 0 as before) passes it to the
 * file system.  Only ext4 keeps an owner: everywhere else (devfs and /dev/pts for sshd's pty_setowner, /proc, smbfs under
 * `tar xpf` or `cp -a`, tmpfs, a read-only mount) the answer stays 0 as before; an error of ext4's own (EIO, ENOSPC) comes
 * back.  (uint32_t)-1 leaves that id as it is.  A symbolic link itself (lchown, AT_SYMLINK_NOFOLLOW) keeps its owner */
typedef int (*vfs_chown_fn)(const char *path, uint32_t uid, uint32_t gid);
static long path_owner(const char *abs, uint32_t uid, uint32_t gid, int nofollow)
{
    vfs_chown_fn ch = (vfs_chown_fn)(uintptr_t)mod_symbol("vfs_chown");
    struct vfs_stat st;
    int r = path_stat(abs, nofollow, &st);
    if (r) return r;
    if (!ch || (nofollow && S_ISLNK(st.mode))) return 0;
    if (own_guard(abs, 1, 0)) return -EPERM;                 /* as chmod */
    struct vfs_statfs sf;
    if (vfs_statfs(abs, &sf) || strcmp(sf.fstype, "ext4")) return 0;   /* review: a file system that keeps no owner */
    r = ch(abs, uid, gid);
    return r == -EROFS ? 0 : r;                              /* a read-only ext4: as before too */
}
static long fd_owner(int fd, uint32_t uid, uint32_t gid)
{
    struct pfile *pin = proc_fd_get(fd);
    if (!pin) return -EBADF;
    vfs_file *vf = p_file(fd);
    struct vfs_stat a, b;
    long r = 0;
    char *path = vf ? kmalloc(VFS_PATH_MAX) : 0;
    if (path && !proc_fd_path(fd, path, VFS_PATH_MAX) && !vfs_fstat(vf, &a) && !vfs_stat(path, &b) &&
        a.dev == b.dev && a.ino == b.ino && (S_ISREG(a.mode) || S_ISDIR(a.mode)))
        r = (r = fence_fdattr(path)) ? r : path_owner(path, uid, gid, 0);     /* the fence as fchmod's */
    kmfree(path);
    proc_pfile_put(pin);
    return r;
}
static long do_chown(struct uthread *t, long dirfd, uint64_t upath, uint32_t uid, uint32_t gid, int flags)
{
    char *abs = kmalloc(VFS_PATH_MAX);
    if (!abs) return -ENOMEM;
    long r = at_path(t, dirfd, upath, abs, (flags & AT_EMPTY_PATH) != 0);
    if (r == 1 && (int)dirfd != AT_FDCWD) { kmfree(abs); return fd_owner((int)dirfd, uid, gid); }
    if (r == 1) {                                     /* review: "" and AT_FDCWD: the working folder, judged as at_path judges */
        r = p_abspath(".", abs, VFS_PATH_MAX);        /* every path (the fence's area, a cage), not passed by them */
        if (!r && (abs[1] == 'p' || abs[1] == 'd') && !CAGED(t)) r = self_through(t, abs);
        if (!r && FENCED(t)) r = fence_path(t, abs);
        else if (!r && CAGED(t)) r = cage_path(abs, VFS_PATH_MAX);
    }
    if (!r) r = path_owner(abs, uid, gid, (flags & AT_SYMLINK_NOFOLLOW) != 0);
    kmfree(abs);
    return r;
}

/* fallocate on a file of the disk.  musl's posix_fallocate passes the call's answer on (glibc writes the
 * zeros itself), and SQLite counts any answer but EINVAL as a failed write.  Firefox grows its cookie file in steps of 512 KB: every step
 * failed, Firefox took the file for damaged and rebuilt it, and the cookies not yet on the disk were gone after its next end.  Mode 0
 * makes the file at least off+len long (the new part reads zeros; no space is set aside first), KEEP_SIZE does nothing; any other mode
 * is EOPNOTSUPP, as on a Linux file system without it.  Memfds: ux_memfd_fallocate, as before. */
long ux_fallocate(int fd, int mode, uint64_t off, uint64_t len)
{
    long r = ux_memfd_fallocate(fd, mode, off, len);
    if (r != -EOPNOTSUPP || (mode & ~1)) return r;
    if ((int64_t)off < 0 || (int64_t)len <= 0 || (int64_t)(off + len) < 0) return -EINVAL;
    struct pfile *pin = proc_fd_get(fd);
    vfs_file *vf = p_file(fd);
    struct vfs_stat st;
    if (!vf) r = -ENODEV;                                /* a pipe, a socket, a device */
    else if ((proc_fd_getflags(fd) & O_ACCMODE) == O_RDONLY) r = -EBADF;
    else if (vfs_fstat(vf, &st)) r = -EIO;
    else if (S_ISDIR(st.mode)) r = -EISDIR;
    else if (!S_ISREG(st.mode)) r = -ENODEV;
    else r = mode || off + len <= st.size ? 0 : vfs_ftruncate(vf, off + len);
    if (pin) proc_pfile_put(pin);
    return r;
}


long ux_sys_file(struct uthread *t, long nr)
{
    uint64_t a0 = UARG0(t), a1 = UARG1(t), a2 = UARG2(t), a3 = UARG3(t);
    int fd = (int)a0;
    if (tun_n && (nr < 2 || nr == 19 || nr == 20)) {    /* a virtual machine's network cable: a call is a frame */
        long r = tun_rw(t, (int)nr, fd, a1, a2);
        if (r != -ENOSYS) return r;
    }
    switch (nr) {
    case 0: return do_read(t, fd, a1, a2, -1);
    case 1: return do_write(t, fd, a1, a2, -1);
    case 17: return (int64_t)a3 < 0 ? -EINVAL : do_read(t, fd, a1, a2, (int64_t)a3);
    case 18: return (int64_t)a3 < 0 ? -EINVAL : do_write(t, fd, a1, a2, (int64_t)a3);
    case 19: return do_iov(t, fd, a1, (long)a2, 0, -1);
    case 20: return do_iov(t, fd, a1, (long)a2, 1, -1);
    case 295: return do_iov(t, fd, a1, (long)a2, 0, (int64_t)a3);
    case 296: return do_iov(t, fd, a1, (long)a2, 1, (int64_t)a3);
    case 327: case 328:                                 /* preadv2, pwritev2: offset -1 = the file's; flags (hints) ignored */
        if ((int64_t)a3 < -1) return -EINVAL;
        if (nr == 327 && (UARG4(t) & L_RWF_NOWAIT)) {    /* but RWF_NOWAIT, see nowait_read */
            long w = nowait_read(fd);
            if (w) return w;
        }
        return do_iov(t, fd, a1, (long)a2, nr == 328, (int64_t)a3);
    case 2: return do_open(t, AT_FDCWD, a0, (int)a1, (uint32_t)a2);
    case 85: return do_open(t, AT_FDCWD, a0, O_CREAT | O_WRONLY | O_TRUNC, (uint32_t)a1);
    case 257: return do_open(t, (long)(int)a0, a1, (int)a2, (uint32_t)a3);
    case 3: plk_closing(t, fd); return p_close(fd);     /* the process's locks on that file go */
    case 4: return do_statat(t, AT_FDCWD, a0, a1, 0);
    case 6: return do_statat(t, AT_FDCWD, a0, a1, AT_SYMLINK_NOFOLLOW);
    case 5: {
        struct vfs_stat st;
        int r = fd_fstat(fd, &st);                          /* an unlinked file or /dev/shm object has 0 links */
        return r ? r : stat_to_user(t, a1, &st); }
    case 262: return do_statat(t, (long)(int)a0, a1, a2, (int)a3);
    case 332: return do_statx(t, (long)(int)a0, a1, (int)a2, UARG4(t));
    case 436: {                                         /* close_range */
        if ((uint32_t)a1 < (uint32_t)a0 || (a2 & ~6ull)) return -EINVAL;
        uint32_t hi = (uint32_t)a1 < PROC_FD_LIMIT - 1 ? (uint32_t)a1 : PROC_FD_LIMIT - 1;
        for (uint32_t i = (uint32_t)a0; i <= hi && i < PROC_FD_LIMIT; i++) {
            if (!p_file((int)i) && proc_fd_getflags((int)i) < 0) continue;
            if (a2 & 4) proc_fd_cloexec((int)i, 1); else { plk_closing(t, (int)i); p_close((int)i); }
        }
        return 0; }
    case 8: return p_lseek(fd, (int64_t)a1, (int)a2);
    case 16: return do_ioctl(t, fd, (uint32_t)a1, a2);
    case 21: return do_access(t, AT_FDCWD, a0, (int)a1);
    case 269: case 439: return do_access(t, (long)(int)a0, a1, (int)a2);
    case 22: return do_pipe(t, a0, 0);
    case 293: return do_pipe(t, a0, (int)a1);
    case 32: return p_dup(fd);
    case 33:
        if (fd != (int)a1 && proc_fd_kind(fd)) plk_closing(t, (int)a1);    /* a1 is closed */
        return p_dup2(fd, (int)a1);
    case 292: {
        if (fd == (int)a1) return -EINVAL;
        if (proc_fd_kind(fd)) plk_closing(t, (int)a1);
        int r = p_dup2(fd, (int)a1);
        if (r >= 0 && (a2 & L_O_CLOEXEC)) proc_fd_cloexec(r, 1);
        return r; }
    case 72: return do_fcntl(t, fd, (int)a1, a2);
    case 7: return do_poll(t, a0, a1, ms_ns((int)a2));
    case 271: {
        int r = ux_temp_sigmask(t, a3, UARG4(t));
        return r ? r : do_poll(t, a0, a1, ln_left(t, 271, ts_limit(t, a2, 0))); }      /* smp-linux: begun without the lock */
    case 23: return do_select(t, (int)a0, a1, a2, a3, ts_limit(t, UARG4(t), 1));
    case 270: {
        uint64_t ss[2] = { 0, 0 };                      /* { sigset_t *, size } */
        if (UARG5(t) && ucopy_in(MM(t), ss, UARG5(t), 16, 1)) return -EFAULT;
        int r = ux_temp_sigmask(t, ss[0], ss[1]);
        return r ? r : do_select(t, (int)a0, a1, a2, a3, ts_limit(t, UARG4(t), 0)); }
    case 217: return do_getdents64(t, fd, a1, a2);
    case 79: {
        char *b = kmalloc(VFS_PATH_MAX);
        if (!b) return -ENOMEM;
        int r = p_getcwd(b, VFS_PATH_MAX);
        long l = r ? r : (long)strlen(b) + 1;
        if (!r && (uint64_t)l > a1) l = -ERANGE;
        if (l > 0 && ucopy_out(MM(t), a0, b, (size_t)l, 1)) l = -EFAULT;
        kmfree(b);
        return l; }
    case 80: return do_path1(t, AT_FDCWD, a0, 3, 0);
    case 161: return do_chroot(t, a0);
    case 81: {
        char *b = kmalloc(VFS_PATH_MAX);
        if (!b) return -ENOMEM;
        int r = proc_fd_path(fd, b, VFS_PATH_MAX);
        if (!r) r = p_chdir(b);
        kmfree(b);
        return r; }
    case 83: return do_path1(t, AT_FDCWD, a0, 0, a1);
    case 258: return do_path1(t, (long)(int)a0, a1, 0, a2);
    case 84: return do_path1(t, AT_FDCWD, a0, 1, 0);
    case 87: return do_path1(t, AT_FDCWD, a0, 2, 0);
    case 263: return do_path1(t, (long)(int)a0, a1, 2, a2);
    case 76: return do_path1(t, AT_FDCWD, a0, 4, a1);
    case 90: return do_path1(t, AT_FDCWD, a0, 5, a1);
    case 268: return do_path1(t, (long)(int)a0, a1, 5, a2);
    case 82: return do_rename(t, AT_FDCWD, a0, AT_FDCWD, a1);
    case 264: case 316: return do_rename(t, (long)(int)a0, a1, (long)(int)a2, a3);
    case 89: return do_readlink(t, AT_FDCWD, a0, a1, a2);
    case 267: return do_readlink(t, (long)(int)a0, a1, a2, a3);
    case 77: {
        long mr = ux_memfd_truncate(fd, a1);
        if (mr != -ENOSYS) return mr;
        struct pfile *pin = proc_fd_get(fd);            /* see do_read */
        vfs_file *vf = p_file(fd);
        struct vfs_stat st;
        struct smap *tm = vf ? sm_for_fd(fd, vf) : 0;   /* wine-files: see sm_truncated */
        uint64_t old = tm && !vfs_fstat(vf, &st) ? st.size : 0;
        if (tm) sm_put(&tm->vf);
        long r = vf ? vfs_ftruncate(vf, a1) : proc_fd_kind(fd) ? -EINVAL : -EBADF;
        if (!r && old > a1) sm_truncated(fd, vf, old, a1);
        if (pin) proc_pfile_put(pin);
        return r; }
    case 74: case 75: {
        struct pfile *pin = proc_fd_get(fd);
        vfs_file *vf = p_file(fd);
        long r = vf ? vfs_fsync(vf) : proc_fd_kind(fd) ? 0 : -EBADF;
        if (pin) proc_pfile_put(pin);
        return r; }
    case 91: return fd_attr(fd, 1, a1);
    case 92: return do_chown(t, AT_FDCWD, a0, (uint32_t)a1, (uint32_t)a2, 0);                     /* ext4-chown: chown */
    case 94: return do_chown(t, AT_FDCWD, a0, (uint32_t)a1, (uint32_t)a2, AT_SYMLINK_NOFOLLOW);   /* lchown */
    case 93: return fd_owner(fd, (uint32_t)a1, (uint32_t)a2);                                     /* fchown */
    case 260: return do_chown(t, (long)(int)a0, a1, (uint32_t)a2, (uint32_t)a3, (int)UARG4(t));  /* fchownat */
    case 73: return flk_flock(t, fd, (int)a1);          /* flock (ux_lock.c) */
    case 162: vfs_sync(); return 0;                     /* sync */
    case 306: return proc_fd_kind(fd) ? vfs_sync() : -EBADF;   /* syncfs */
    case 280: {                                         /* utimensat (touch from the ring-3 commands) */
        int64_t ts[4] = { 0, 0x3FFFFFFF, 0, 0x3FFFFFFF };   /* UTIME_NOW */
        if (a2 && ucopy_in(MM(t), ts, a2, sizeof ts, 1)) return -EFAULT;
        if (ts[3] == 0x3FFFFFFE) return 0;              /* UTIME_OMIT: the mtime stays */
        if (!a1) return fd_attr(fd, 0, ts[3] == 0x3FFFFFFF ? clock_time() : ts[2]);   /* futimens */
        char *b = kmalloc(VFS_PATH_MAX);
        if (!b) return -ENOMEM;
        int r = at_path(t, (long)(int)a0, a1, b, 0);
        if (!r) r = vfs_utime(b, ts[3] == 0x3FFFFFFF ? clock_time() : ts[2]);
        kmfree(b);
        return r; }
    case 132: case 235: return 0;                       /* utime, utimes */
    case 137: {
        char *b = kmalloc(VFS_PATH_MAX);
        if (!b) return -ENOMEM;
        int r = at_path(t, AT_FDCWD, a0, b, 0);
        long res = r ? r : do_statfs(t, b, a1);
        kmfree(b);
        return res; }
    case 138: {
        char *b = kmalloc(VFS_PATH_MAX);
        if (!b) return -ENOMEM;
        int r = proc_fd_path(fd, b, VFS_PATH_MAX);
        long res = r ? do_statfs(t, "/", a1) : do_statfs(t, b, a1);
        /* wine-files: a file unlinked while open (or renamed) has no name there any more: the file system its folder is on,
         * which is the file's (it was -ENOENT, while fstat worked) */
        for (char *sl; !r && (res == -ENOENT || res == -ENOTDIR) && (sl = strrchr(b, '/')); ) {
            if (sl == b) sl[1] = 0;
            else *sl = 0;
            res = do_statfs(t, b, a1);
            if (sl == b) break;
        }
        kmfree(b);
        return res; }
    case 88: case 266: {                                /* symlink, symlinkat (ln -s) */
        char *a = kmalloc(2 * VFS_PATH_MAX);
        if (!a) return -ENOMEM;
        int n = ustr_in(MM(t), a, a0, VFS_PATH_MAX, 1);
        int r = n < 0 ? n : n == 0 ? -ENOENT : at_path(t, nr == 266 ? (long)(int)a1 : AT_FDCWD, nr == 266 ? a2 : a1,
                                                       a + VFS_PATH_MAX, 0);
        if (!r && own_guard(a + VFS_PATH_MAX, 0, 0)) r = -EPERM;
        if (!r) r = vfs_symlink(a, a + VFS_PATH_MAX);
        kmfree(a);
        return r; }
    case 86: case 265: return -EPERM;                   /* hard links */
    case 40: {                                          /* sendfile(out, in, off*, n) */
        /* sendfile-off: with off* the input is read from *off, its file's place stays, and *off moves by what was sent (as Linux).
         * It read from the file's place instead:  What was read but not written
         * is not lost: the place goes back by it (without off*), or *off counts only what was written */
        int in = (int)a1;
        int64_t off = -1;
        vfs_file *vin = p_file(in);
        if (a2) {
            if (ucopy_in(MM(t), &off, a2, 8, 1)) return -EFAULT;
            if (off < 0) return -EINVAL;
            if (!vin && proc_fd_ops(in, 0) != &memfd_ops) return proc_fd_kind(in) ? -ESPIPE : -EBADF;
        }
        size_t cap = IOBUF;
        char *kb = io_buf(&cap, may_split(fd, p_file(fd)));     /* fd is where it goes */
        if (!kb) return -ENOMEM;
        long done = 0;
        uint64_t n = a3;
        while ((uint64_t)done < n) {
            size_t c = n - (uint64_t)done > cap ? cap : (size_t)(n - (uint64_t)done);
            ssize_t r = off < 0 ? p_read(in, kb, c) : vin ? vfs_pread(vin, kb, c, (uint64_t)off + (uint64_t)done)
                                                          : ux_memfd_pio(in, (uint64_t)off + (uint64_t)done, kb, c, 0);
            if (r <= 0) { if (!done && r < 0) done = r; break; }
            ssize_t w = p_write(fd, kb, (size_t)r);
            if (w < 0) { if (off < 0) p_lseek(in, -(int64_t)r, 1); if (!done) done = w; break; }
            done += w;
            if (w < r) { if (off < 0) p_lseek(in, -(int64_t)(r - w), 1); break; }
        }
        kmfree(kb);
        if (a2 && done > 0) {
            int64_t no = off + done;
            if (ucopy_out(MM(t), a2, &no, 8, 1)) return -EFAULT;
        }
        return done; }
    }
    return NEED;
}

/* /etc/resolv.conf for Linux programs, from the interfaces' DHCP (or
 * static) DNS servers.  Without one, musl asks 127.0.0.1 and Firefox found no
 * server at all; dv-netd's resolver (user/netd/net_dns.c) needs no file. */
/* windscribe-dns: the text is made in one place for read and size.  Without a size the file could not be
 * sought (vfs_seek: ESPIPE) and stat said 0, and c-ares (Windscribe's tunnel test: "No DNS servers were configured")
 * takes the file's length from fseek(SEEK_END)/ftell before it reads, so it saw no name servers and the VPN dropped */
static int resolv_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, "# DeviOS: the network's DNS servers\n");
    uint32_t seen[4];
    int ns = 0, vpn = 0;
    for (int i = 0; i < net_if_count(); i++) {          /* windscribe: a VPN interface with name servers: those alone */
        struct net_ifinfo in;
        vpn |= !net_if_info(i, &in) && net_if_admin(i) && !strcmp(in.driver, "tun") && in.dns[0];
    }
    for (int i = 0; i < net_if_count() && ns < 3; i++) {
        struct net_ifinfo in;
        if (net_if_info(i, &in) || (!in.configured && !vpn)) continue;
        if (vpn != (net_if_admin(i) && !strcmp(in.driver, "tun"))) continue;
        for (int j = 0; j < 2 && ns < 3; j++) {
            uint32_t d = in.dns[j];
            int dup = 0;
            for (int k = 0; k < ns; k++) dup |= seen[k] == d;
            if (!d || dup) continue;
            seen[ns++] = d;
            char ip[20];
            net_format_ip(d, ip, sizeof ip);
            l += ksnprintf(b + l, cap - (size_t)l, "nameserver %s\n", ip);
        }
    }
    return l;
}
static ssize_t resolv_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    (void)ctx; (void)f;
    char b[256];
    int l = resolv_text(b, sizeof b);
    if (off >= (uint64_t)l) return 0;
    size_t r = (size_t)l - (size_t)off < n ? (size_t)l - (size_t)off : n;
    memcpy(buf, b + off, r);
    return (ssize_t)r;
}
static uint64_t resolv_size(void *ctx)
{
    (void)ctx;
    char b[256];
    return (uint64_t)resolv_text(b, sizeof b);
}
static const struct vfs_node_ops resolv_ops = { .read = resolv_read, .size = resolv_size };

void ux_fs_init(void)
{
    ux_sock_init();                                     /* the IP sockets' readiness watcher */
    vfs_synth_node("/etc/resolv.conf", S_IFREG | 0444, 0, &resolv_ops, 0);
    vfs_synth_node("/dev/fd", S_IFDIR | 0555, 0, 0, 0);                     /* for listings, see dev_fd() */
    vfs_synth_node("/dev/stdin", S_IFCHR | 0666, 0, 0, 0);
    vfs_synth_node("/dev/stdout", S_IFCHR | 0666, 0, 0, 0);
    vfs_synth_node("/dev/stderr", S_IFCHR | 0666, 0, 0, 0);
}
