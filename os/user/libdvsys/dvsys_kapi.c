/* dvsys_kapi.c -- the kernel API names apps use, in ring 3.
 *
 * debug.h: klog, kvlog, kcmdline_*, debug_selftest_register (a no-op)
 * clock.h: clock_ns/us/ms (monotonic), clock_time, clock_time_ms
 * vfs.h:   vfs_open/read/write/pread/pwrite/seek/close/fstat/readdir/ftruncate,
 *          vfs_stat/lstat/mkdir/mkdir_p/rmdir/unlink/rename/truncate/realpath,
 *          vfs_read_all/write_all
 * task.h:  task_self (0 = the UI thread), task_in_main (0: the UI thread may
 *          run nested loops in ring 3), task_yield, task_sleep_ms, task_spawn
 *          (a thread), task_exit
 * sound.h: sound_ready, sound_play_event (through /dev/snd/dvsnd to dv-sound)
 * smp.h:   smp_cpus
 * The prototypes are the kernel headers' own; the semantics are documented
 * there, with the ring-3 differences above. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "task.h"
#include "sound.h"
#include "smp.h"
#include "mem.h"
#include "names.h"
#include "dvsys.h"
#include "dvsys.h"

uint64_t dvsys_real_ms(void);

/* ------------------------------------------------------------ log */
static int log_fd = -1;

void dvsys_init(void)
{
    const char *p = dv_getenv("DVUI_LOG");
    if (p && *p) log_fd = dv_open(p, 01 | 0100 | 02000 | DV_O_CLOEXEC, 0644);   /* O_WRONLY|O_CREAT|O_APPEND */
}

void kvlog(int level, const char *fmt, __builtin_va_list ap)
{
    char b[1024];
    (void)level;
    int n = kvsnprintf(b, sizeof b - 1, fmt, ap);
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    if (n < 0) n = 0;
    if (!n || b[n - 1] != '\n') b[n++] = '\n';
    dv_write(2, b, (size_t)n);
    if (log_fd >= 0) dv_write(log_fd, b, (size_t)n);
}

void klog(int level, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvlog(level, fmt, ap);
    __builtin_va_end(ap);
}

void debug_selftest_register(const char *name, selftest_fn fn) { (void)name; (void)fn; }

/* ------------------------------------------------------------ command line */
static char cmdline_buf[1024];
static int cmdline_read;

const char *kcmdline(void)
{
    if (cmdline_read) return cmdline_buf;
    cmdline_read = 1;
    size_t n = 0;
    int fd = dv_open("/proc/cmdline", 0, 0);
    if (fd >= 0) {
        long r = dv_read(fd, cmdline_buf, sizeof cmdline_buf - 2);
        if (r > 0) n = (size_t)r;
        dv_close(fd);
    }
    while (n && (cmdline_buf[n - 1] == '\n' || cmdline_buf[n - 1] == 0)) n--;
    const char *e = dv_getenv("DV_CMDLINE");
    if (e && *e) {
        if (n && n < sizeof cmdline_buf - 2) cmdline_buf[n++] = ' ';
        while (*e && n < sizeof cmdline_buf - 1) cmdline_buf[n++] = *e++;
    }
    cmdline_buf[n] = 0;
    return cmdline_buf;
}

/* the value of key (after its last occurrence), "" for a bare key, 0 if absent */
static const char *cmd_find(const char *key, size_t *vlen)
{
    const char *s = kcmdline(), *hit = 0;
    size_t kl = strlen(key);
    while (*s) {
        while (*s == ' ') s++;
        const char *w = s;
        while (*s && *s != ' ') s++;
        if ((size_t)(s - w) >= kl && !strncmp(w, key, kl) && (w[kl] == '=' || w + kl == s)) {
            hit = w[kl] == '=' ? w + kl + 1 : w + kl;
            *vlen = (size_t)(s - hit);
        }
    }
    return hit;
}

const char *kcmdline_get(const char *key)
{
    static char val[8][128];
    static int slot;
    size_t l = 0;
    const char *v = cmd_find(key, &l);
    if (!v) return 0;
    char *o = val[slot++ & 7];
    if (l > 127) l = 127;
    memcpy(o, v, l);
    o[l] = 0;
    return o;
}

int kcmdline_has(const char *key)
{
    size_t l;
    return cmd_find(key, &l) != 0;
}

long kcmdline_int(const char *key, long dflt)
{
    const char *v = kcmdline_get(key);
    if (!v || !*v) return dflt;
    return kstrtol(v, 0, 0);
}

/* ------------------------------------------------------------ clock */
uint64_t clock_ns(void)
{
    uint64_t n = dv_mono_ns();          /* since boot, as in the kernel (About's "Up for" shows it) */
    return n ? n : 1;
}
uint64_t clock_us(void) { return clock_ns() / 1000; }
uint64_t clock_ms(void) { return clock_ns() / 1000000; }
int64_t clock_time(void) { return (int64_t)(dvsys_real_ms() / 1000); }
uint64_t clock_time_ms(void) { return dvsys_real_ms(); }

/* ------------------------------------------------------------ files */
#define NR_lseek 8
#define NR_stat 4
#define NR_fstat 5
#define NR_fchmod 91
#define NR_lstat 6
#define NR_pread 17
#define NR_pwrite 18
#define NR_getcwd 79
#define NR_rmdir 84
#define NR_truncate 76
#define NR_getdents64 217

struct vfs_file { int fd; char *dbuf; int dpos, dlen; };

struct lstat_ {                     /* Linux x86-64 struct stat, 144 bytes */
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t size, blksize, blocks;
    int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    int64_t reserved[3];
};

static void fill_stat(struct vfs_stat *st, const struct lstat_ *l)
{
    memset(st, 0, sizeof *st);
    st->ino = l->ino;
    st->mode = l->mode;
    st->nlink = (uint32_t)l->nlink;
    st->uid = l->uid;
    st->gid = l->gid;
    st->size = (uint64_t)l->size;
    st->atime = l->atime; st->mtime = l->mtime; st->ctime = l->ctime;
    st->blksize = (uint32_t)l->blksize;
    st->blocks = (uint64_t)l->blocks;
    st->dev = (uint32_t)l->dev;
    st->rdev = (uint32_t)l->rdev;
}

vfs_file *vfs_open(const char *path, int flags, uint32_t mode, int *err)
{
    int fd = dv_open(path, flags | DV_O_CLOEXEC, (int)mode);
    if (fd < 0) { if (err) *err = fd; return 0; }
    struct vfs_file *f = kzalloc(sizeof *f);
    if (!f) { dv_close(fd); if (err) *err = -ENOMEM; return 0; }
    f->fd = fd;
    if (err) *err = 0;
    return f;
}

ssize_t vfs_read(vfs_file *f, void *buf, size_t n) { return f ? dv_read(f->fd, buf, n) : -EBADF; }
ssize_t vfs_write(vfs_file *f, const void *buf, size_t n) { return f ? dv_write(f->fd, buf, n) : -EBADF; }
ssize_t vfs_pread(vfs_file *f, void *buf, size_t n, uint64_t off)
{
    return f ? dv_syscall(NR_pread, f->fd, (long)buf, (long)n, (long)off, 0, 0) : -EBADF;
}
ssize_t vfs_pwrite(vfs_file *f, const void *buf, size_t n, uint64_t off)
{
    return f ? dv_syscall(NR_pwrite, f->fd, (long)buf, (long)n, (long)off, 0, 0) : -EBADF;
}
int64_t vfs_seek(vfs_file *f, int64_t off, int whence)
{
    return f ? dv_syscall(NR_lseek, f->fd, off, whence, 0, 0, 0) : -EBADF;
}

int vfs_close(vfs_file *f)
{
    if (!f) return -EBADF;
    int r = dv_close(f->fd);
    kmfree(f->dbuf);
    kmfree(f);
    return r;
}

int vfs_fstat(vfs_file *f, struct vfs_stat *st)
{
    struct lstat_ l;
    if (!f) return -EBADF;
    long r = dv_syscall(NR_fstat, f->fd, (long)&l, 0, 0, 0, 0);
    if (r < 0) return (int)r;
    fill_stat(st, &l);
    return 0;
}

int vfs_ftruncate(vfs_file *f, uint64_t len) { return f ? dv_ftruncate(f->fd, (long)len) : -EBADF; }
int vfs_fsync(vfs_file *f) { (void)f; return 0; }

int vfs_readdir(vfs_file *d, struct vfs_dirent *out)
{
    if (!d) return -EBADF;
    if (!d->dbuf) { d->dbuf = kmalloc(4096); if (!d->dbuf) return -ENOMEM; }
    for (;;) {
        if (d->dpos >= d->dlen) {
            long r = dv_syscall(NR_getdents64, d->fd, (long)d->dbuf, 4096, 0, 0, 0);
            if (r <= 0) return (int)r;
            d->dlen = (int)r;
            d->dpos = 0;
        }
        char *e = d->dbuf + d->dpos;
        uint16_t reclen;
        memcpy(&reclen, e + 16, 2);
        d->dpos += reclen;
        const char *name = e + 19;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        memcpy(&out->ino, e, 8);
        out->type = (uint8_t)e[18];
        strlcpy(out->name, name, sizeof out->name);
        return 1;
    }
}

int vfs_ioctl(vfs_file *f, uint32_t req, void *arg)
{
    return f ? (int)dv_syscall(16, f->fd, req, (long)arg, 0, 0, 0) : -EBADF;
}

int vfs_stat(const char *path, struct vfs_stat *st)
{
    struct lstat_ l;
    long r = dv_syscall(NR_stat, (long)path, (long)&l, 0, 0, 0, 0);
    if (r < 0) return (int)r;
    fill_stat(st, &l);
    return 0;
}

int vfs_lstat(const char *path, struct vfs_stat *st)
{
    struct lstat_ l;
    long r = dv_syscall(NR_lstat, (long)path, (long)&l, 0, 0, 0, 0);
    if (r < 0) return (int)r;
    fill_stat(st, &l);
    return 0;
}

int vfs_mkdir(const char *path, uint32_t mode) { return dv_mkdir(path, (int)mode); }
int vfs_rmdir(const char *path) { return (int)dv_syscall(NR_rmdir, (long)path, 0, 0, 0, 0, 0); }
int vfs_unlink(const char *path) { return dv_unlink(path); }
int vfs_rename(const char *from, const char *to) { return dv_rename(from, to); }
int vfs_truncate(const char *path, uint64_t len) { return (int)dv_syscall(NR_truncate, (long)path, (long)len, 0, 0, 0, 0); }

int vfs_mkdir_p(const char *path, uint32_t mode)
{
    char p[VFS_PATH_MAX];
    strlcpy(p, path, sizeof p);
    size_t n = strlen(p);
    for (size_t i = 1; i <= n; i++) {
        if (p[i] != '/' && p[i] != 0) continue;
        char c = p[i];
        p[i] = 0;
        int e = dv_mkdir(p, (int)mode);
        if (e < 0 && e != -EEXIST) {
            struct vfs_stat st;
            if (vfs_stat(p, &st) || !S_ISDIR(st.mode)) return e;
        }
        p[i] = c;
    }
    return 0;
}

/* lexical: absolute (from the working folder), "." and ".." resolved; no symlinks */
int vfs_realpath(const char *path, char *out, size_t cap)
{
    char buf[VFS_PATH_MAX];
    if (!path || !*path) return -ENOENT;
    if (path[0] == '/') strlcpy(buf, path, sizeof buf);
    else {
        long r = dv_syscall(NR_getcwd, (long)buf, sizeof buf, 0, 0, 0, 0);
        if (r < 0) strlcpy(buf, "/", sizeof buf);
        strlcat(buf, "/", sizeof buf);
        strlcat(buf, path, sizeof buf);
    }
    char res[VFS_PATH_MAX];
    size_t n = 0;
    const char *s = buf;
    res[0] = 0;
    while (*s) {
        while (*s == '/') s++;
        const char *e = s;
        while (*e && *e != '/') e++;
        size_t l = (size_t)(e - s);
        if (l == 0 || (l == 1 && s[0] == '.')) { s = e; continue; }
        if (l == 2 && s[0] == '.' && s[1] == '.') {
            while (n > 0 && res[n - 1] != '/') n--;
            if (n > 0) n--;
            res[n] = 0;
            s = e;
            continue;
        }
        if (n + 1 + l + 1 > sizeof res) return -ENAMETOOLONG;
        res[n++] = '/';
        memcpy(res + n, s, l);
        n += l;
        res[n] = 0;
        s = e;
    }
    if (!n) { res[0] = '/'; res[1] = 0; }
    if (strlen(res) + 1 > cap) return -ENAMETOOLONG;
    strlcpy(out, res, cap);
    return 0;
}

int vfs_read_all(const char *path, void **data, size_t *len, size_t max)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    struct lstat_ l;
    size_t cap = 65536;
    if (dv_syscall(NR_fstat, fd, (long)&l, 0, 0, 0, 0) == 0 && l.size > 0) cap = (size_t)l.size + 1;
    if (max && cap > max + 1) cap = max + 1;
    char *b = kmalloc(cap + 1);
    if (!b) { dv_close(fd); return -ENOMEM; }
    size_t n = 0;
    for (;;) {
        if (n == cap) {
            if (max && n > max) { kmfree(b); dv_close(fd); return -EFBIG; }
            char *nb = krealloc(b, cap * 2 + 1);
            if (!nb) { kmfree(b); dv_close(fd); return -ENOMEM; }
            b = nb;
            cap *= 2;
        }
        long r = dv_read(fd, b + n, cap - n);
        if (r < 0) { kmfree(b); dv_close(fd); return (int)r; }
        if (r == 0) break;
        n += (size_t)r;
    }
    dv_close(fd);
    if (max && n > max) { kmfree(b); return -EFBIG; }
    b[n] = 0;
    *data = b;
    *len = n;
    return 0;
}

static int write_fd(int fd, const char *p, size_t len)
{
    while (len) {
        long r = dv_write(fd, p, len);
        if (r < 0) { dv_close(fd); return (int)r; }
        if (r == 0) { dv_close(fd); return -ENOSPC; }
        p += r;
        len -= (size_t)r;
    }
    return dv_close(fd);
}

/* beside it first, then in its place, as the kernel's vfs_write_all: a full disk leaves the old file whole (it was
 * emptied first, and DeviOS forgot which build it is).  Only plain files, with the mode they had; where nothing can be made
 * beside it (a device, /proc, a folder that is not ours) it is written in place as before */
int vfs_write_all(const char *path, const void *data, size_t len)
{
    struct lstat_ l;
    const char *slash = strrchr(path, '/');
    char tmp[300];
    int fd, rc, old = dv_syscall(NR_lstat, (long)path, (long)&l, 0, 0, 0, 0) == 0;
    if (slash && strncmp(path, "/proc/", 6) && strncmp(path, "/dev/", 5) && strncmp(path, "/sys/", 5) &&
        (!old || (l.mode & 0170000) == 0100000) && strlen(path) + 24 < sizeof tmp) {
        ksnprintf(tmp, sizeof tmp, "%.*s/.%s.%d.tmp", (int)(slash - path), path, slash + 1, dv_gettid());
        fd = dv_open(tmp, 01 | 0100 | 01000 | DV_O_CLOEXEC, 0644);
        if (fd >= 0) {
            if (old && (l.mode & 07777) != 0644) dv_syscall(NR_fchmod, fd, (long)(l.mode & 07777), 0, 0, 0, 0);
            rc = write_fd(fd, data, len);
            if (!rc && !(rc = vfs_rename(tmp, path))) return 0;
            vfs_unlink(tmp);
            if (rc == -ENOSPC || rc == -EIO || rc == -EROFS) return rc;
        } else if (fd == -ENOSPC || fd == -EIO) return fd;
    }
    fd = dv_open(path, 01 | 0100 | 01000 | DV_O_CLOEXEC, 0644);   /* O_WRONLY|O_CREAT|O_TRUNC */
    return fd < 0 ? fd : write_fd(fd, data, len);
}

/* ------------------------------------------------------------ tasks = threads */
int task_self(void)
{
    int t = dv_gettid();
    return t == dv_main_tid() ? 0 : t;
}

int  task_in_main(void) { return 0; }
void task_yield(void) { dv_syscall(24, 0, 0, 0, 0, 0, 0); }
void task_sleep_ms(uint32_t ms) { dv_sleep_ms(ms); }

void task_stop_clear(void);
struct spawn_rec { task_fn fn; void *arg; };
static void spawn_tramp(void *p)
{
    struct spawn_rec r = *(struct spawn_rec *)p;
    kmfree(p);
    r.fn(r.arg);
    task_stop_clear();
}

int task_spawn(const char *name, task_fn fn, void *arg, size_t stack_bytes)
{
    (void)name;
    struct spawn_rec *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    r->fn = fn;
    r->arg = arg;
    int t = dv_thread_spawn(spawn_tramp, r, stack_bytes < 262144 ? 262144 : stack_bytes);
    if (t < 0) kmfree(r);
    return t;
}

void task_exit(int code) { dv_exit_thread(code); }

/* the cooperative cancel (a small table of thread ids asked to
 * stop; the thread polls task_stop_requested, dvsys_net.c's waits do), and
 * task_offload (runs fn on the calling thread: it is a thread already) */
#define STOP_MAX 32
static volatile int stop_tids[STOP_MAX];
void task_request_stop(int tid)
{
    if (tid <= 0) return;
    for (int i = 0; i < STOP_MAX; i++) if (stop_tids[i] == tid) return;
    for (int i = 0; i < STOP_MAX; i++)
        if (!stop_tids[i] && __sync_bool_compare_and_swap(&stop_tids[i], 0, tid)) return;
}
/* what this thread waits for on the network ends at end_ms (clock_ms), or when fn says so; 0, 0: no such limit */
#define LIM_MAX 8
static struct { volatile int tid; volatile uint64_t end; int (*fn)(void); } lims[LIM_MAX];
void task_limit(uint64_t end_ms, int (*fn)(void))
{
    int me = dv_gettid(), i = 0;
    while (i < LIM_MAX && lims[i].tid != me) i++;
    for (int k = 0; i == LIM_MAX && end_ms && k < LIM_MAX; k++)
        if (!lims[k].tid && __sync_bool_compare_and_swap(&lims[k].tid, 0, me)) i = k;
    if (i == LIM_MAX) return;
    lims[i].fn = fn;
    lims[i].end = end_ms;
    if (!end_ms) lims[i].tid = 0;
}
int task_stop_requested(void)
{
    int me = dv_gettid();
    for (int i = 0; i < STOP_MAX; i++) if (stop_tids[i] == me) return 1;
    for (int i = 0; i < LIM_MAX; i++)
        if (lims[i].tid == me && lims[i].end) return clock_ms() > lims[i].end || (lims[i].fn && lims[i].fn());
    return 0;
}
/* a thread that ends forgets its stop request (the id may come back) */
void task_stop_clear(void)
{
    int me = dv_gettid();
    for (int i = 0; i < STOP_MAX; i++) if (stop_tids[i] == me) stop_tids[i] = 0;
}
int task_offload(void (*fn)(void *arg), void *arg) { fn(arg); return 0; }

/* ------------------------------------------------------------ sound
 * Event sounds go to dv-sound through /dev/snd/dvsnd (devsnd.h); everything
 * else about sound is pkg-sound's (user/sound/snd.h).  dv-sound
 * serves that device, so a file from before a dv-sound restart is dead
 * (ENODEV): open it again once. */
static int snd_fd = -2;
static int snd_dev(void)
{
    if (snd_fd == -2) {
        snd_fd = dv_open("/dev/snd/dvsnd", 2 | DV_O_CLOEXEC, 0);
        if (snd_fd < 0) snd_fd = -1;
    }
    return snd_fd;
}
int  sound_ready(void)
{
    if (snd_fd == -1) snd_fd = -2;          /* dv-sound may be up by now */
    return snd_dev() >= 0;
}
void sound_play_event(int ev)
{
    for (int i = 0; i < 2; i++) {
        if (snd_dev() < 0) {
            snd_fd = -2;                     /* try again next time */
            return;
        }
        if (dv_syscall(16, snd_fd, 0x5309 /* SNDIO_EVENT */, ev, 0, 0, 0) != -ENODEV) return;
        dv_close(snd_fd);
        snd_fd = -2;
    }
}

/* ------------------------------------------------------------ CPUs */
int smp_cpus(void) { return dv_ncpus(); }

/* ------------------------------------------------------------------ the system's facts (About, Settings) */
/* the release file's "<key>=<value>" line (NOW_RELEASE: names.h); 0 when it has none */
static int release_value(const char *key, char *out, size_t cap)
{
    char *b = 0;
    size_t n = 0, kl = strlen(key);
    int found = 0;
    out[0] = 0;
    if (vfs_read_all(NOW_RELEASE, (void **)&b, &n, 4096)) return 0;
    for (char *p = b; b && p < b + n; ) {
        char *e = p;
        while (e < b + n && *e != '\n') e++;
        if ((size_t)(e - p) > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            size_t l = 0;
            p += kl + 1;
            while (p + l < e && p[l] != '\r' && l + 1 < cap) l++;
            memcpy(out, p, l);
            out[l] = 0;
            found = 1;
            break;
        }
        p = e + 1;
    }
    kmfree(b);
    return found;
}

/* debug_build_id: the installed build (the release file's "build=<id>"), else what uname's version
 * field names, else "unknown" */
const char *debug_build_id(void)
{
    static char id[64];
    if (id[0]) return id;
    release_value("build", id, sizeof id);
    if (!id[0]) {
        char u[390];
        memset(u, 0, sizeof u);
        if (!dv_syscall(63, (long)u, 0, 0, 0, 0, 0)) strlcpy(id, u + 3 * 65, sizeof id);   /* uname: version */
    }
    if (!id[0]) strlcpy(id, "unknown", sizeof id);
    return id;
}

/* debug_build_number: the release file's "number=<n>" (DeviOS Build N), 0 when there is none */
int debug_build_number(void)
{
    static int num = -1;
    if (num < 0) {
        char v[16];
        num = release_value("number", v, sizeof v) ? (int)kstrtol(v, 0, 10) : 0;
        if (num < 0) num = 0;
    }
    return num;
}

/* debug_build_point: the release file's "point=<n>" (Build 289.1: the same kernel as Build 289), 0 when there is none */
int debug_build_point(void)
{
    static int pt = -1;
    if (pt < 0) {
        char v[16];
        pt = debug_build_number() > 0 && release_value("point", v, sizeof v) ? (int)kstrtol(v, 0, 10) : 0;
        if (pt < 0 || pt >= 1000000) pt = 0;
    }
    return pt;
}

/* mem_total_mb: sysinfo's totalram */
uint32_t mem_total_mb(void)
{
    uint8_t b[112];
    memset(b, 0, sizeof b);
    if (dv_syscall(99, (long)b, 0, 0, 0, 0, 0)) return 0;
    uint64_t tot, unit = 0;
    memcpy(&tot, b + 32, 8);
    memcpy(&unit, b + 104, 4);
    return (uint32_t)((tot * (unit ? unit : 1)) >> 20);
}
