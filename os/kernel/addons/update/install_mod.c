/* install_mod.c -- THE MODULE install (install.ko, package mod-install): the core keeps the boot
 * area's writer). The core loads
 * this module only when the boot medium carries /etc/devios/autoinstall
 * (install.c, installer mode).  The owner: "with the network installer I
 * don't want it showing the desktop".
 *
 *   - starting dv-install (stdout/stderr on /dev/install, whose lines go to
 *     the kernel log as they are); a poller draws the install screen (the
 *     boot intro's status view) and notices an installer that ends without
 *     "install: done" or "install: failed" ("install: failed the installer
 *     ended (status N)");
 *   - /dev/install's ioctls (instdev.h): the install target, its write gate,
 *     mounts under /mnt/install-*, the partition rescan, the write-back
 *     cache, the swap file, the boot code (install_write_boot, install.c);
 *   - the write-back cache (below);
 *   - entering the drive with no restart (go_live_now: the root switch,
 *     "install: entered the drive with no restart").
 * It cannot be unloaded or replaced while it installs; after that it can.
 * Log: "install: started dv-install pid N", "install: screen up WxH" (kdisp.c). */
#include "disk_int.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "net.h"
#include "proc.h"
#include "r3apps.h"        /* proc_exit_status, proc_reap */
#include "uproc.h"         /* ucopy_in/out */
#include "mem.h"           /* mem_arena_free (the write cache) */
#include "bootslot.h"      /* a kernel written to LBA 17 makes slot A the confirmed slot */
#include "instdev.h"
#include "module.h"
#include "installmod.h"

int  proc_spawn_io(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt,
                   const char *const io[3]);
int  intro_status_detail(const char *head, const char *line, int permille, const char *const *det, int ndet);

#define SRC INST_SRC
#define DST INST_DST
#define INSTALLER "/usr/bin/dv-install"

static struct module *inst_self;
static int inst_pid;            /* dv-install, while it runs */
static int saw_done, saw_fail;  /* its "install: done build" / "install: failed" lines went by */
static blk_dev *target;         /* INSTIO_TARGET's disk */

static void wb_begin(blk_dev *d, int ro);
static void wb_end(void);

/* ---------------------------------------------------------- the screen
 * The boot intro's status view (intro.c): what dv-install last sent, drawn by
 * the poller in the desktop task (the intro gives the screen up only after
 * its fade, so a status that came early is drawn again until it shows). */
static struct inst_status scr;
static int scr_dirty;
static uint64_t scr_drawn;

static void scr_draw(void)
{
    const char *d[INST_DET];
    uint32_t n = scr.ndet > INST_DET ? INST_DET : scr.ndet;
    for (uint32_t i = 0; i < n; i++) d[i] = scr.det[i][0] ? scr.det[i] : 0;
    if (intro_status_detail(scr.head, scr.line, scr.permille, d, (int)n) == 0) scr_dirty = 0;
    scr_drawn = clock_ms();
}

/* the kernel's own failure (no installer, or it ended early) */
static void kfail(const char *why)
{
    klog(KLOG_ERR, "install: failed %s", why);
    saw_fail = 1;
    wb_end();
    memset(&scr, 0, sizeof scr);
    ksnprintf(scr.head, sizeof scr.head, "Installation failed: %s", why);
    strlcpy(scr.line, "Restart the computer to try again.", sizeof scr.line);
    scr.permille = -1;
    scr_dirty = 1;
}

/* ------------------------------------------------------ /dev/install */
static char lb[320];
static size_t lbn;

static void line_out(void)
{
    lb[lbn] = 0;
    lbn = 0;
    if (!lb[0]) return;
    if (strstr(lb, "install: done build ")) saw_done = 1;
    if (strstr(lb, "install: failed")) saw_fail = 1;
    klog(strstr(lb, "install: failed") ? KLOG_ERR : KLOG_NOTICE, "%s", lb);
}

static ssize_t dev_write(void *ctx, const void *buf, size_t n, uint64_t off, int fl)
{
    (void)ctx; (void)off; (void)fl;
    const char *s = buf;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n' || lbn >= sizeof lb - 1) { line_out(); if (s[i] == '\n') continue; }
        if (s[i] != '\r') lb[lbn++] = s[i];
    }
    return (ssize_t)n;
}

static blk_dev *blk_named(const char *name)
{
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *b = blk_get(i);
        if (b && !strcmp(b->name, name)) return b;
    }
    return 0;
}

/* a partition of the target, by its name ("sda1") or path ("/dev/sda1") */
static blk_dev *target_part(const char *name)
{
    if (!strncmp(name, "/dev/", 5)) name += 5;
    blk_dev *p = blk_named(name);
    return p && target && p->parent == target ? p : 0;
}

static int under_mnt(const char *p)
{
    return !strncmp(p, "/mnt/install-", 13) && !strstr(p, "..");
}

static int same_core(blk_dev *d, char *why, size_t cap);
static blk_dev *live_disk;      /* the drive install_go_live enters */
static char live_part[24];      /* its partition 1, the new root */
static const char *live_fs = "ext4";    /* what it holds: an XFS install that was updated stays XFS */
static volatile int go_live;    /* 1 the install finished and the drive holds this core, 2 entering */

/* the installer: a swap file of `bytes` (at most a quarter of the free
 * space; none below 256 MiB).  preallocated (unwritten extents:
 * disk space, nothing written, reads as zeros), which takes well under a
 * second; only where the file system can't, written with zeros for up to
 * 40 s and the rest left sparse (blocks found on first swap-out). */
static int swap_create_file(const char *path, uint64_t bytes)
{
    struct vfs_statfs fs;
    char dir[VFS_PATH_MAX];
    strlcpy(dir, path, sizeof dir);
    char *sl = strrchr(dir, '/');
    if (sl) sl[sl == dir ? 1 : 0] = 0;
    if (!vfs_statfs(dir, &fs) && bytes > fs.bavail * fs.bsize / 4) bytes = fs.bavail * fs.bsize / 4;
    bytes &= ~((1ull << 20) - 1);
    if (bytes < (256ull << 20)) { klog(KLOG_WARN, "swap: no room for %s", path); return -ENOSPC; }
    int e;
    vfs_file *f = vfs_open(path, O_RDWR | O_CREAT | O_TRUNC, 0600, &e);
    if (!f) return e;
    uint64_t t0 = clock_ms(), done = 0;
    int r = vfs_prealloc(f, bytes);
    if (!r) {
        r = vfs_fsync(f);
        vfs_close(f);
        if (r) { vfs_unlink(path); klog(KLOG_ERR, "swap: could not create %s: %d", path, r); return r; }
        klog(KLOG_INFO, "swap: created %s, %llu MiB (preallocated, nothing written) in %llu ms", path,
             (unsigned long long)(bytes >> 20), (unsigned long long)(clock_ms() - t0));
        return 0;
    }
    if (r != -EOPNOTSUPP) {     /* e.g. no room in one go: give back what it took */
        vfs_ftruncate(f, 0);
        klog(KLOG_WARN, "swap: preallocating %s: %d; writing zeros", path, r);
    }
    r = 0;
    uint8_t *z = kzalloc(1 << 20);
    if (!z) { vfs_close(f); return -ENOMEM; }
    while (done < bytes && clock_ms() - t0 < 40000) {
        ssize_t w = vfs_write(f, z, 1u << 20);
        if (w != (ssize_t)(1u << 20)) { r = w < 0 ? (int)w : -ENOSPC; break; }
        done += 1u << 20;
        task_yield();
    }
    kmfree(z);
    if (!r && done < bytes) r = vfs_ftruncate(f, bytes);
    if (!r) r = vfs_fsync(f);
    vfs_close(f);
    if (r) { vfs_unlink(path); klog(KLOG_ERR, "swap: could not create %s: %d", path, r); return r; }
    klog(KLOG_INFO, "swap: created %s, %llu MiB (%llu MiB written) in %llu ms", path,
         (unsigned long long)(bytes >> 20), (unsigned long long)(done >> 20), (unsigned long long)(clock_ms() - t0));
    return 0;
}

static int io_mount(struct vfs_linux_ioctl *li)
{
    struct inst_mount m;
    if (ucopy_in(li->mm, &m, li->arg, sizeof m, 1)) return -EFAULT;
    m.src[sizeof m.src - 1] = m.dst[sizeof m.dst - 1] = m.fstype[sizeof m.fstype - 1] = 0;
    if (!under_mnt(m.dst)) return -EPERM;
    if (!strcmp(m.fstype, "media") && !m.src[0]) {     /* the boot medium, bare (no RAM overlay) */
        struct vfs_mountinfo mi[16];
        int nm = vfs_mounts(mi, 16);
        for (int i = 0; i < nm && i < 16; i++)
            if (!strcmp(mi[i].target, "/") && !strcmp(mi[i].fstype, "media")) strlcpy(m.src, mi[i].source, sizeof m.src);
        if (!m.src[0]) return -ENOENT;
    } else if ((strcmp(m.fstype, "xfs") && strcmp(m.fstype, "ext4")) || !target_part(m.src)) return -EPERM;
    vfs_mkdir_p(m.dst, 0755);
    return vfs_mount(m.src, m.dst, m.fstype, m.ro ? VFS_MNT_RDONLY : 0);
}

static int io_boot(struct vfs_linux_ioctl *li)
{
    struct inst_boot b;
    if (ucopy_in(li->mm, &b, li->arg, sizeof b, 1)) return -EFAULT;
    if (b.lm > 4096 || b.ls > 8192 || b.lk > 15728640) return -EFBIG;   /* kernel layout 2's limit */
    uint8_t *m = kmalloc(b.lm + 1), *s = kmalloc(b.ls + 1), *k = kmalloc(b.lk + 1);
    int rc = m && s && k ? 0 : -ENOMEM;
    if (!rc && (ucopy_in(li->mm, m, b.mbr, b.lm, 1) || ucopy_in(li->mm, s, b.st2, b.ls, 1) ||
                ucopy_in(li->mm, k, b.ker, b.lk, 1)))
        rc = -EFAULT;
    char why[160] = "";
    if (!rc) rc = install_write_boot(target, m, b.lm, s, b.ls, k, b.lk, why, sizeof why);
    kmfree(m); kmfree(s); kmfree(k);
    if (rc && why[0]) ucopy_out(li->mm, li->arg + offsetof(struct inst_boot, why), why, sizeof why, 1);
    return rc;
}

static int io_live(struct vfs_linux_ioctl *li)
{
    struct inst_live l;
    if (ucopy_in(li->mm, &l, li->arg, sizeof l, 1)) return -EFAULT;
    l.part[sizeof l.part - 1] = 0;
    blk_dev *p = target_part(l.part);
    if (!p) return -ENODEV;
    char why[160] = "";
    if (!same_core(target, why, sizeof why)) {
        ucopy_out(li->mm, li->arg + offsetof(struct inst_live, why), why, sizeof why, 1);
        return 1;
    }
    live_disk = target;
    ksnprintf(live_part, sizeof live_part, "/dev/%s", p->name);
    uint8_t sec[512];
    live_fs = blk_read(p, 0, 1, sec) || memcmp(sec, "XFSB", 4) ? "ext4" : "xfs";
    return 0;
}

static int dev_ioctl(void *ctx, uint32_t req, void *arg)
{
    (void)ctx;
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (!install_active() || !inst_pid || proc_self() != inst_pid) return -EPERM;
    if (li->req != INSTIO_TARGET && li->req != INSTIO_STATUS && li->req != INSTIO_RESTART && !target) return -ENODEV;
    char path[64];
    switch (li->req) {
    case INSTIO_TARGET: {
        blk_dev *d;
        int rc = blk_install_target(&d);
        if (rc) return rc;
        struct inst_target t;
        memset(&t, 0, sizeof t);
        strlcpy(t.name, d->name, sizeof t.name);
        strlcpy(t.model, d->model, sizeof t.model);
        t.sectors = d->sectors;
        target = d;
        return ucopy_out(li->mm, li->arg, &t, sizeof t, 1) ? -EFAULT : 0;
    }
    case INSTIO_ALLOW:
        return blk_allow_write(target, "install");
    case INSTIO_MOUNT:
        return io_mount(li);
    case INSTIO_UMOUNT:
        if (ucopy_in(li->mm, path, li->arg, sizeof path, 1)) return -EFAULT;
        path[sizeof path - 1] = 0;
        return under_mnt(path) ? vfs_umount(path) : -EPERM;
    case INSTIO_RESCAN:
        return blk_rescan(target);
    case INSTIO_MKFS:           /* dv-install formats the partition itself (mkfs_xfs.h) */
        return -ENOSYS;
    case INSTIO_CACHE:
        if (li->arg) wb_begin(target, li->arg == 2);
        else wb_end();
        return 0;
    case INSTIO_FLUSH:
        if (li->arg) vfs_sync();
        return blk_flush(target);
    case INSTIO_SWAPFILE:
        if (ucopy_in(li->mm, path, li->arg, sizeof path, 1)) return -EFAULT;
        path[sizeof path - 1] = 0;
        if (strncmp(path, DST "/", sizeof DST) || strstr(path, "..")) return -EPERM;
        return swap_create_file(path, 8ull << 30);      /* an 8 GiB /swapfile */
    case INSTIO_BOOT:
        return io_boot(li);
    case INSTIO_STATUS: {
        struct inst_status s;
        if (ucopy_in(li->mm, &s, li->arg, sizeof s, 1)) return -EFAULT;
        s.head[sizeof s.head - 1] = s.line[sizeof s.line - 1] = 0;
        for (int i = 0; i < INST_DET; i++) s.det[i][sizeof s.det[i] - 1] = 0;
        scr = s;
        scr_dirty = 1;
        return 0;
    }
    case INSTIO_LIVE:
        return io_live(li);
    case INSTIO_GO:
        if (!live_disk) return -EINVAL;
        go_live = 1;                    /* deskhook.c (desk_work): install_go_live */
        return 0;
    case INSTIO_RESTART:
        wb_end();
        power_request(1);               /* the shutdown sound, then the restart, like every other restart */
        return 0;
    }
    return -ENOTTY;
}

static const struct vfs_node_ops dev_ops = { .write = dev_write, .ioctl = dev_ioctl };

/* the desktop task: the screen, and an installer that ended early */
static int inst_poll(void *arg)
{
    (void)arg;
    if (scr_dirty && clock_ms() - scr_drawn >= 100) scr_draw();
    if (inst_pid) {
        int st = 0, r = proc_exit_status(inst_pid, &st);
        if (r != 0) {
            if (r == 1) proc_reap(inst_pid);
            if (lbn) line_out();
            int sig = PROC_WIFSIGNALED(st) ? PROC_WTERMSIG(st) : 0, code = sig ? 128 + sig : PROC_WEXITSTATUS(st);
            klog(KLOG_INFO, "install: dv-install pid %d ended (status %d)", inst_pid, r == 1 ? code : -1);
            inst_pid = 0;
            if (!saw_done && !saw_fail) {
                char why[64];
                ksnprintf(why, sizeof why, "the installer ended (status %d)", r == 1 ? code : -1);
                kfail(why);
            }
        }
    }
    return 0;
}

/* installer mode: desktop_run calls this right after wm_init, instead of the
 * wallpaper, the taskbar and the rest of the desktop; dv-install draws the
 * screen through INSTIO_STATUS once the intro has faded */
static void screen(void)
{
    static char a0[] = INSTALLER, a1[] = "--auto";
    static char e0[] = "PATH=/usr/bin:/bin", e1[] = "HOME=/";
    char *const argv[] = { a0, a1, 0 }, *const envp[] = { e0, e1, 0 };
    static const char *const io[3] = { "/dev/null", "/dev/install", "/dev/install" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    memset(&scr, 0, sizeof scr);
    strlcpy(scr.head, "Preparing", sizeof scr.head);
    scr.permille = 0;
    scr_dirty = 1;
    mod_poller_add(inst_self, inst_poll, 0);
    int pid = proc_spawn_io(INSTALLER, argv, envp, &o, io);
    if (pid < 0) {
        char why[96];
        ksnprintf(why, sizeof why, "the installer " INSTALLER " would not start (%s)", kstrerror(pid));
        kfail(why);
        return;
    }
    inst_pid = pid;
    klog(KLOG_NOTICE, "install: started dv-install pid %d", pid);
}

/* ------------------------------------------ the write-back cache
 * Every read and write of the target disk and its partitions goes through
 * wb_ops while the cache is on: writes land in 4 KiB pages (a mask of the
 * 512-byte sectors held), reads come from the disk with the held sectors
 * laid over them.  When it is full, at a flush (blk_flush: the file
 * system's sync and unmount) and at wb_end, the pages go out in LBA order,
 * runs of adjacent sectors as single writes of up to 1 MiB.  A block the
 * file system rewrote a thousand times (the AG headers, the free-space
 * btrees, a directory, an inode) is written once per flush.
 * For the read-back (verify_all) it is a read cache instead (wb.ro): a read
 * under 64 KiB brings the whole aligned 64 KiB from the disk (16 inodes'
 * neighbours, the next small files), and nothing in it was ever written
 * from RAM, so what the check reads still comes from the disk. */
#define WB_HASH 65536u
struct wbent { uint64_t pg; uint32_t next; uint8_t mask; };
static struct {
    blk_dev *disk;
    const struct blk_ops *orig;
    struct wbent *e;
    uint32_t n, max, *hash;     /* hash: entry index + 1, 0 none */
    uint8_t **slab, *stage;     /* 1 MiB slabs of 256 pages; one 1 MiB staging buffer */
    uint32_t nslab;
    int ro;                     /* the read cache of verify_all: clean pages only */
    uint64_t flushes, writes, bytes;
} wb;
static uint8_t *wb_page(uint32_t i) { return wb.slab[i >> 8] + (size_t)(i & 255) * 4096; }
static uint32_t wb_h(uint64_t pg) { return (uint32_t)((pg * 0x9E3779B97F4A7C15ull) >> 48); }

static int wb_find(uint64_t pg, int make)
{
    for (uint32_t i = wb.hash[wb_h(pg)]; i; i = wb.e[i - 1].next)
        if (wb.e[i - 1].pg == pg) return (int)(i - 1);
    if (!make || wb.n == wb.max) return -1;
    uint32_t i = wb.n;
    if ((i >> 8) >= wb.nslab) {
        uint8_t *sl = kmalloc(1u << 20);
        if (!sl) { wb.max = wb.n; return -1; }       /* no more RAM: this many pages, then out */
        wb.slab[wb.nslab++] = sl;
    }
    wb.n++;
    wb.e[i].pg = pg;
    wb.e[i].mask = 0;
    wb.e[i].next = wb.hash[wb_h(pg)];
    wb.hash[wb_h(pg)] = i + 1;
    return (int)i;
}

static int wb_cmp(const void *a, const void *b)
{
    uint64_t x = wb.e[*(const uint32_t *)a].pg, y = wb.e[*(const uint32_t *)b].pg;
    return x < y ? -1 : x > y;
}

static int wb_out(uint64_t lba, uint32_t n)
{
    wb.writes++;
    wb.bytes += (uint64_t)n * 512;
    return wb.orig->write(wb.disk, lba, n, wb.stage);
}

/* everything held to the disk, in LBA order; the cache is empty after */
static void wb_drop(void)
{
    wb.n = 0;
    memset(wb.hash, 0, WB_HASH * sizeof *wb.hash);
}

static int wb_flush(void)
{
    if (wb.ro) { wb_drop(); return 0; }
    if (!wb.n) return 0;
    uint32_t *ix = kmalloc(wb.n * sizeof *ix);
    if (!ix) return -ENOMEM;
    for (uint32_t i = 0; i < wb.n; i++) ix[i] = i;
    kqsort(ix, wb.n, sizeof *ix, wb_cmp);
    uint64_t start = 0;
    uint32_t ns = 0;
    int rc = 0;
    for (uint32_t k = 0; k < wb.n && !rc; k++) {
        const struct wbent *e = &wb.e[ix[k]];
        for (uint32_t s = 0; s < 8 && !rc; s++) {
            if (!(e->mask & (1u << s))) continue;
            uint64_t lba = e->pg * 8 + s;
            if (ns && (lba != start + ns || ns == 2048)) { rc = wb_out(start, ns); ns = 0; }
            if (!ns) start = lba;
            memcpy(wb.stage + (size_t)ns * 512, wb_page(ix[k]) + s * 512, 512);
            ns++;
        }
        if ((k & 1023) == 1023) task_yield();
    }
    if (!rc && ns) rc = wb_out(start, ns);
    kmfree(ix);
    wb_drop();
    wb.flushes++;
    return rc;
}

static int wb_write(blk_dev *w, uint64_t lba, uint32_t count, const void *buf)
{
    if (w != wb.disk) return wb.orig->write(w, lba, count, buf);
    if (wb.ro) { wb_drop(); return wb.orig->write(w, lba, count, buf); }
    const uint8_t *b = buf;
    while (count) {
        uint32_t s = (uint32_t)(lba & 7), k = 8 - s;
        if (k > count) k = count;
        int i = wb_find(lba >> 3, 1);
        if (i < 0) {
            int rc = wb_flush();
            if (rc) return rc;
            continue;
        }
        memcpy(wb_page((uint32_t)i) + s * 512, b, (size_t)k * 512);
        wb.e[i].mask |= (uint8_t)(((1u << k) - 1) << s);
        lba += k; count -= k; b += (size_t)k * 512;
    }
    return 0;
}

static int wb_read(blk_dev *w, uint64_t lba, uint32_t count, void *buf)
{
    if (w != wb.disk || (!wb.n && !wb.ro)) return wb.orig->read(w, lba, count, buf);
    uint64_t ra = lba & ~127ull;
    if (wb.ro && (count >= 128 || lba + count > ra + 128 || ra + 128 > w->sectors))
        return wb.orig->read(w, lba, count, buf);
    int all = 1;
    for (uint64_t l = lba; l < lba + count && all;) {
        uint32_t s = (uint32_t)(l & 7), k = 8 - s;
        if (k > lba + count - l) k = (uint32_t)(lba + count - l);
        int i = wb_find(l >> 3, 0);
        uint8_t want = (uint8_t)(((1u << k) - 1) << s);
        if (i < 0 || (wb.e[i].mask & want) != want) all = 0;
        l += k;
    }
    if (!all && wb.ro) {        /* the aligned 64 KiB into the cache */
        int rc = wb.orig->read(w, ra, 128, wb.stage);
        if (rc) return rc;
        if (wb.n + 16 > wb.max) wb_drop();
        for (uint32_t k = 0; k < 16; k++) {
            int i = wb_find((ra >> 3) + k, 1);
            if (i < 0) return wb.orig->read(w, lba, count, buf);
            memcpy(wb_page((uint32_t)i), wb.stage + (size_t)k * 4096, 4096);
            wb.e[i].mask = 0xff;
        }
    } else if (!all) {
        int rc = wb.orig->read(w, lba, count, buf);
        if (rc) return rc;
    }
    uint8_t *b = buf;
    for (uint64_t l = lba; l < lba + count;) {
        uint32_t s = (uint32_t)(l & 7), k = 8 - s;
        if (k > lba + count - l) k = (uint32_t)(lba + count - l);
        int i = wb_find(l >> 3, 0);
        if (i >= 0)
            for (uint32_t j = 0; j < k; j++)
                if (wb.e[i].mask & (1u << (s + j))) memcpy(b + (size_t)j * 512, wb_page((uint32_t)i) + (s + j) * 512, 512);
        l += k; b += (size_t)k * 512;
    }
    return 0;
}

static int wb_sync(blk_dev *w)
{
    int rc = wb_flush();
    if (!rc && wb.orig->flush) rc = wb.orig->flush(w);
    return rc;
}

static const struct blk_ops wb_ops = { wb_read, wb_write, wb_sync };

/* the cache on for disk d and its partitions; without RAM for it, off (the
 * install runs as before, only slower) */
static void wb_begin(blk_dev *d, int ro)
{
    uint64_t fr = mem_arena_free() / 4096;
    uint64_t max = fr / 4 < (192u << 8) ? fr / 4 : (192u << 8);      /* pages: 192 MiB, at most a quarter of the free RAM */
    if (max < 1024 || wb.disk) return;
    memset(&wb, 0, sizeof wb);
    wb.max = (uint32_t)max;
    wb.e = kmalloc(max * sizeof *wb.e);
    wb.hash = kzalloc(WB_HASH * sizeof *wb.hash);
    wb.slab = kzalloc(((max + 255) >> 8) * sizeof *wb.slab);
    wb.stage = kmalloc(1u << 20);
    if (!wb.e || !wb.hash || !wb.slab || !wb.stage) {
        kmfree(wb.e); kmfree(wb.hash); kmfree(wb.slab); kmfree(wb.stage);
        memset(&wb, 0, sizeof wb);
        klog(KLOG_WARN, "install: no RAM for the write cache; writing through");
        return;
    }
    wb.disk = d;
    wb.ro = ro;
    wb.orig = d->ops;
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *x = blk_get(i);
        if (x && (x == d || x->parent == d) && x->ops == wb.orig) x->ops = &wb_ops;
    }
    if (!ro) klog(KLOG_INFO, "install: write cache on /dev/%s, up to %llu MiB", d->name, (unsigned long long)(max >> 8));
}

/* everything out, the cache off */
static void wb_end(void)
{
    if (!wb.disk) return;
    int rc = wb_flush();
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *x = blk_get(i);
        if (x && x->ops == &wb_ops) x->ops = wb.orig;
    }
    for (uint32_t i = 0; i < wb.nslab; i++) kmfree(wb.slab[i]);
    kmfree(wb.e); kmfree(wb.hash); kmfree(wb.slab); kmfree(wb.stage);
    if (!wb.ro) klog(rc ? KLOG_ERR : KLOG_INFO, "install: write cache off: %llu writes, %llu MiB in %llu flushes%s",
         (unsigned long long)wb.writes, (unsigned long long)(wb.bytes >> 20), (unsigned long long)wb.flushes,
         rc ? " (a write failed)" : "");
    memset(&wb, 0, sizeof wb);
}

/* ------------------------------------------- into the drive, no restart
 * ("when installer is done I want it to go into the environment
 * immediately without needing to restart").  The running core came from the
 * boot medium; the drive's slot A now holds that medium's /boot/kernel.bin.  When the
 * drive's kernel is this very core (the same size, the same code and
 * constants: everything below .data), the root moves to the drive and the
 * desktop starts on it; otherwise the restart, as before.  dv-install asks
 * (INSTIO_LIVE) while the medium is still mounted on /mnt/install-src. */
extern char __kernel_start[], __image_end[], __core_ro_end[];
extern uint32_t irq_pending;    /* pm.asm: the one word in the core's code that interrupts write */

static int same_core(blk_dev *d, char *why, size_t cap)
{
    struct vfs_stat st;
    /* kernel.bin ends in the boot modules: its size is the
     * header's end address (+8), not __image_end */
    const uint8_t *hd = (const uint8_t *)__kernel_start;
    uint32_t end = (uint32_t)hd[8] | (uint32_t)hd[9] << 8 | (uint32_t)hd[10] << 16 | (uint32_t)hd[11] << 24;
    size_t img = end > (uint32_t)(uintptr_t)__kernel_start ? end - (size_t)(uintptr_t)__kernel_start
                                                           : (size_t)(__image_end - __kernel_start);
    size_t ro = (size_t)(__core_ro_end - __kernel_start);
    if (kcmdline_int("install.restart", 0)) { ksnprintf(why, cap, "install.restart=1"); return 0; }
    if (!d) { ksnprintf(why, cap, "no target disk"); return 0; }
    if (vfs_stat(SRC "/boot/kernel.bin", &st)) { ksnprintf(why, cap, "the medium has no /boot/kernel.bin"); return 0; }
    if (st.size != img) {
        ksnprintf(why, cap, "the drive's core is %llu bytes, the running one %llu", (unsigned long long)st.size,
                  (unsigned long long)img);
        return 0;
    }
    /* the drive's slot A (LBA 17), the kernel the next cold start loads */
    uint8_t *b = kmalloc(65536);
    size_t off = 0, j = 0;
    int ok = b != 0, rr = 0, again = 1;
    while (ok && off < ro) {
        size_t n = ro - off < 65536 ? ro - off : 65536;
        uint32_t ns = (uint32_t)((n + 511) / 512);
        rr = blk_read(d, 17 + off / 512, ns, b);
        size_t ip = (size_t)((char *)&irq_pending - __kernel_start);
        if (!rr && ip >= off && ip + 4 <= off + n) memcpy(b + (ip - off), &irq_pending, 4);
        if (rr || memcmp(b, __kernel_start + off, n)) {
            /* the boot area's write still on its way.  Flush, look once more, and say what differed. */
            if (again--) { blk_flush(d); task_sleep_ms(50); continue; }
            j = 0;
            if (!rr) while (j < n && b[j] == (uint8_t)__kernel_start[off + j]) j++;
            ok = 0;
        } else off += n;
    }
    kmfree(b);
    if (!ok) ksnprintf(why, cap, "the drive's core differs from the running one (near byte %llu%s%s)",
                       (unsigned long long)(off + j), rr ? ": the read failed: " : "", rr ? kstrerror(rr) : "");
    return ok;
}

/* deskhook.c (desk_work): 1 once dv-install finished and asked to enter
 * the drive (INSTIO_GO); then go_live_now there, in the desktop's own task */
static int go_live_pending(void) { return go_live == 1; }

/* the switch: 0, the install screen gone and the system on the drive; else
 * the restart */
static int go_live_now(void)
{
    void update_root_switched(void);
    int rc;
    go_live = 2;
    uint64_t t0 = clock_ms();
    if (((rc = vfs_mount(live_part, DST, live_fs, 0)) && rc != -EBUSY) || (rc = vfs_switch_root(DST)) || (rc = blk_adopt_boot_disk(live_disk))) {
        klog(KLOG_ERR, "install: cannot enter the drive (%s); restarting", kstrerror(rc));
        power_request(1);
        return rc;
    }
    bootslot_adopt();
    update_root_switched();
    scr_dirty = 0;
    klog(KLOG_NOTICE, "install: entered the drive with no restart (build %s, %llu ms)", debug_build_id(),
         (unsigned long long)(clock_ms() - t0));
    return 0;
}

/* ---------------------------------------------------------- the module */
static const struct install_ops inst_ops = { screen, go_live_pending, go_live_now };

static int inst_init(struct module *self)
{
    if (!install_active()) return -ENODEV;      /* only a medium that installs */
    inst_self = self;
    int rc = vfs_synth_node_mod("/dev/install", S_IFCHR | 0600, (10u << 8) | 240, &dev_ops, 0, self);
    if (!rc) install_ops_set(&inst_ops);
    return rc;
}

static void inst_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    install_ops_set(0);
    vfs_synth_remove("/dev/install");
}

static int inst_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    if (!install_active() && !inst_pid) return 0;
    strlcpy(msg, "the installer runs in it", (size_t)cap);
    return -EBUSY;
}
static const struct mod_hook inst_hooks[] = { { "busy", (const void *)inst_busy }, { 0, 0 } };

MOD_INFO_BEGIN("install", "1.0", "The installer's kernel half (/dev/install)")
    .depends = "update",                /* the boot area's writer (bootarea.c, bootslot.c) */
    .init = inst_init,
    .exit = inst_exit,
    .hooks = inst_hooks,
MOD_INFO_END
