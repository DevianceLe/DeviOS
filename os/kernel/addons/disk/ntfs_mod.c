/* ntfs_mod.c -- THE ADD-ON ntfs (ntfs.ko, package mod-ntfs): Windows' NTFS volumes, read, and written where the
 * owner allows it.
 *
 * One module built from the driver's files, which it includes (ntfs.c reads, ntfs_write.c writes; ntfs_int.h).
 * Own code for DeviOS, not a port.  It is made like vfat.c and ext4_mod.c:
 *   the file system type "ntfs" (drvmod.h: vfs_fstype_register); `mount -t ntfs /dev/sdb2 DIR` works too
 *   the volumes appear by themselves: every 3 s a short task reads /proc/disks and mounts each NTFS volume it has
 *     not seen at /media/<device> (/media/sdb2), read only unless the owner allowed changes (below).  Files shows
 *     /media; the volume's label is in /proc/ntfs. ntfs.auto=0 on the command line turns this off. Since storage only on
 *     removable drives: an internal drive's volumes are mounted by `storage mount` (user/sys/ storage.c, a boot job) at
 *     /media/<label>, through "mount DEVICE TARGET" and "label DEVICE" below.
 *   /proc/ntfs (ptext.h): one line a volume, fields split by tabs:
 *       device  mount-point  ro|rw  never|off|on  serial  label  reason
 *     "never": it may never be written (the reason says why); "off"/"on": the owner's switch.  The reason, in plain
 *     words, says why a volume is read only (empty when it is written).  Commands: "remount DEVICE" (mount again,
 *     as the switch now says), "scan", "mount DEVICE TARGET" (under /media or /mnt, as the switch says), "label DEVICE"
 *     (its serial number and label, to the reader only), and for a file or folder that cannot be read: "why PATH" or "why DEVICE
 *     RECORD" (its record, every attribute and attribute list entry by number, type and size, and the check that
 *     fails: into the log and /proc/ntfs-debug, never a name), "dump PATH" or "dump DEVICE RECORD" (the record's
 *     bytes in hex, to /proc/ntfs-debug only: they hold its names).  Every read error logs one line with its reason.
 *   busy hook: no reload while a file on one is open; a reload unmounts them (cleanly) and the new version mounts them
 *     again (save_state/load_state, as vfat).
 *
 * WRITING, the rules:
 *   - off for every volume until the owner switches it on in Settings ("Allow changes to ..."), which writes the
 *     volume's serial number to /etc/devios/ntfs-write ("allow <16 hex digits>" a line) and asks for a remount;
 *   - never, whatever is switched on: an EFI system partition (GPT type or MBR type 0xEF), and a volume whose root
 *     holds a folder "cachyos" (any case);
 *   - read only, with the reason, when the volume is marked dirty, when Windows is hibernated or stopped with fast
 *     startup (hiberfil.sys begins "hibr"), or when its $LogFile is not empty.  Nothing is "fixed" (no ntfsfix -d);
 *   - the write gate (blk.c, blk_allow_write, its rule 6) must open this one partition: never a whole disk (an NTFS
 *     volume without a partition table stays read only), never an EFI system partition, never on the drive DeviOS
 *     starts from; it checks the owner's switch again itself.  It is closed again ("ntfs-off") at the unmount.
 *   A read-only mount never calls blk_allow_write and never writes: no dirty mark, no access times, no log replay.
 *   While mounted for writing the volume carries the dirty mark; a clean unmount takes it off.  The driver offers no
 *   format, mkfs, resize or repartition: files and folders only.
 * The log gets device names, counts and errors; never a file name or the volume's label. */
#define NTFS_MODULE 1
#include "module.h"
#include "drvmod.h"
#include "ptext.h"
#include "disk_int.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"

#include "ntfs.c"
#include "ntfs_write.c"

#define NT_LIVE 8
#define NT_CONF "/etc/devios/ntfs-write"

struct ntm {
    struct nt_fs fs;
    struct kmutex lk;
    struct vfs_mnt *m;
    blk_dev *dev;
    int never;                         /* 1: may never be written */
    int allowed;                       /* the owner's switch, as read at the mount */
    char why[96];                      /* plain words: why it is read only */
};

static struct module *nt_self;
static struct ntm *nt_live[NT_LIVE];
static uint64_t nt_next_scan;
static int nt_scanning, nt_auto = -1;

#define NM(m) ((struct ntm *)(m)->fs)
static void L(struct ntm *x) { kmutex_lock(&x->lk); }
static void U(struct ntm *x) { kmutex_unlock(&x->lk); }

/* ------------------------------------------------------------- the owner's switch and the hard blocks */
static int conf_allows(uint64_t serial)
{
    char *b = 0, want[24];
    size_t n = 0;
    if (vfs_read_all(NT_CONF, (void **)&b, &n, 16384) < 0 || !b) return 0;
    ksnprintf(want, sizeof want, "%016llx", (unsigned long long)serial);
    int yes = 0;
    for (char *l = b; l && *l && !yes;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        while (*l == ' ' || *l == '\t') l++;
        if (!strncmp(l, "allow", 5)) {
            char *v = l + 5;
            while (*v == ' ' || *v == '\t') v++;
            int i = 0;
            for (; i < 16 && v[i]; i++) {
                char c = v[i];
                if (c >= 'A' && c <= 'F') c = (char)(c + 32);
                if (c != want[i]) break;
            }
            if (i == 16 && (!v[16] || v[16] == ' ' || v[16] == '\r' || v[16] == '\t')) yes = 1;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    return yes;
}

static const uint8_t esp_guid[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };

/* never writable: 1 and the reason, or 0 */
static int never_write(struct ntm *x, char *why, size_t cap)
{
    blk_dev *d = x->dev;
    if (d->parent && (!memcmp(d->gpt_type, esp_guid, 16) || d->mbr_type == 0xEF)) {
        strlcpy(why, "never writable: it is an EFI system partition", cap);
        return 1;
    }
    if (nt_top_has(&x->fs, "cachyos")) {
        strlcpy(why, "never writable: it holds a cachyos folder", cap);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------- the VFS's calls */
static int n_lookup(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint64_t *ino)
{
    struct ntm *x = NM(m);
    L(x); int rc = nt_lookup(&x->fs, dir, name, nl, ino); U(x);
    return rc;
}
static int n_getattr(struct vfs_mnt *m, uint64_t ino, struct vfs_stat *st)
{
    struct ntm *x = NM(m);
    L(x); int rc = nt_getattr(&x->fs, ino, st); U(x);
    return rc;
}
static ssize_t n_read(struct vfs_mnt *m, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    struct ntm *x = NM(m);
    L(x); long rc = nt_read(&x->fs, ino, buf, n, off); U(x);
    return (ssize_t)rc;
}
static ssize_t n_write(struct vfs_mnt *m, uint64_t ino, const void *buf, size_t n, uint64_t off)
{
    struct ntm *x = NM(m);
    if (x->fs.rdonly) return -EROFS;
    L(x); long rc = nt_write(&x->fs, ino, buf, n, off); U(x);
    return (ssize_t)rc;
}
static int n_truncate(struct vfs_mnt *m, uint64_t ino, uint64_t len)
{
    struct ntm *x = NM(m);
    if (x->fs.rdonly) return -EROFS;
    L(x); int rc = nt_truncate(&x->fs, ino, len); U(x);
    return rc;
}
static int n_readdir(struct vfs_mnt *m, uint64_t dir, uint64_t *cookie, struct vfs_dirent *out)
{
    struct ntm *x = NM(m);
    int kind = 0;
    L(x); int rc = nt_readdir(&x->fs, dir, cookie, out->name, sizeof out->name, &out->ino, &kind); U(x);
    if (rc > 0) out->type = kind == NK_DIR ? VFS_DT_DIR : kind == NK_LNK ? VFS_DT_LNK : VFS_DT_REG;
    return rc;
}
static int n_create(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, uint32_t mode, const char *target, uint64_t *ino)
{
    struct ntm *x = NM(m);
    (void)target;
    if (x->fs.rdonly) return -EROFS;
    if (!S_ISREG(mode) && !S_ISDIR(mode)) return -EOPNOTSUPP;      /* no links, devices or pipes are made on NTFS */
    L(x); int rc = nt_create(&x->fs, dir, name, nl, S_ISDIR(mode), ino); U(x);
    return rc;
}
static int n_unlink(struct vfs_mnt *m, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{
    struct ntm *x = NM(m);
    if (x->fs.rdonly) return -EROFS;
    L(x); int rc = nt_unlink(&x->fs, dir, name, nl, is_rmdir); U(x);
    return rc;
}
static int n_rename(struct vfs_mnt *m, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{
    struct ntm *x = NM(m);
    if (x->fs.rdonly) return -EROFS;
    L(x); int rc = nt_rename(&x->fs, sdir, sn, sl, ddir, dn, dl); U(x);
    return rc;
}
static ssize_t n_readlink(struct vfs_mnt *m, uint64_t ino, char *buf, size_t cap)
{
    struct ntm *x = NM(m);
    L(x); int rc = nt_readlink(&x->fs, ino, buf, cap); U(x);
    return rc;
}
static int n_setattr(struct vfs_mnt *m, uint64_t ino, int what, uint32_t mode, int64_t mtime)
{
    struct ntm *x = NM(m);
    if (x->fs.rdonly) return -EROFS;
    int rc = 0;
    L(x);
    if (what & VFS_SET_MTIME) rc = nt_set_mtime(&x->fs, ino, mtime);
    if (!rc && (what & VFS_SET_MODE)) rc = nt_set_readonly(&x->fs, ino, !(mode & 0222));
    U(x);
    return rc;
}
static int n_sync(struct vfs_mnt *m)
{
    struct ntm *x = NM(m);
    if (x->fs.rdonly) return 0;
    L(x); int rc = nt_sync(&x->fs); U(x);
    return rc;
}
static int n_statfs(struct vfs_mnt *m, struct vfs_statfs *out)
{
    struct ntm *x = NM(m);
    uint64_t fr = 0;
    memset(out, 0, sizeof *out);
    L(x); int rc = nt_count_free(&x->fs, &fr); U(x);
    out->bsize = x->fs.clus;
    out->blocks = x->fs.nclus;
    out->bfree = out->bavail = rc ? 0 : fr;
    out->files = x->fs.mft_bytes / x->fs.rec;
    strlcpy(out->fstype, "ntfs", sizeof out->fstype);
    return 0;
}
static void live_del(struct ntm *x)
{
    for (int i = 0; i < NT_LIVE; i++) if (nt_live[i] == x) nt_live[i] = 0;
}
static int n_unmount(struct vfs_mnt *m)
{
    struct ntm *x = NM(m);
    int rc = 0;
    L(x);
    if (!x->fs.rdonly) {
        rc = nt_unmount_rw(&x->fs);
        if (rc) klog(KLOG_ERR, "ntfs: %s: the clean unmount failed (%s): it stays marked dirty", x->dev->name, kstrerror(rc));
        blk_flush(x->dev);
        blk_allow_write(x->dev, "ntfs-off");          /* the gate's rule 6 closes this partition again */
    }
    nt_close(&x->fs);
    U(x);
    live_del(x);
    kmfree(x);
    return 0;
}

static const struct vfs_fsops ntfs_ops = {
    n_lookup, n_getattr, n_read, n_write, n_truncate, n_readdir, n_create, n_unlink, n_rename, n_readlink, n_setattr,
    n_sync, n_statfs, n_unmount, 0, 0,
};

/* ------------------------------------------------------------- probe and mount */
static int ntfs_probe(blk_dev *d, char *buf, size_t cap)
{
    uint8_t *s = kmalloc(512);
    int rc = !s ? -ENOMEM : blk_read(d, 0, 1, s);
    if (!rc) rc = nt_probe_boot(s, d->sectors * 512) ? -ENOENT : 0;
    if (!rc) ksnprintf(buf, cap, "UUID=\"%016llX\" TYPE=\"ntfs\" BLOCK_SIZE=\"%u\"", (unsigned long long)get_le64(s + 72), get_le16(s + 11));
    kmfree(s);
    return rc;
}

static int ntfs_mount(struct vfs_mnt *m, blk_dev *dev)
{
    struct ntm *x = kzalloc(sizeof *x);
    if (!x) return -ENOMEM;
    int slot = -1;
    for (int i = 0; i < NT_LIVE; i++) if (!nt_live[i]) { slot = i; break; }
    if (slot < 0) { kmfree(x); return -ENOSPC; }
    x->dev = dev;
    x->m = m;
    x->fs.rdonly = 1;                                  /* until every rule below says otherwise */
    x->fs.lk = &x->lk;
    int rc = nt_open(&x->fs, dev, dev->sectors * 512);
    if (rc) {
        nt_close(&x->fs);
        kmfree(x);
        klog(KLOG_WARN, "ntfs: %s: not mounted: %s", dev->name, kstrerror(rc));
        return rc == -ENOENT ? -EINVAL : rc;
    }
    nt_check_state(&x->fs);
    x->never = never_write(x, x->why, sizeof x->why);
    x->allowed = conf_allows(x->fs.serial);
    int want_rw = !(m->flags & VFS_MNT_RDONLY);
    const char *why = 0;
    if (x->never) why = x->why;
    else if (!x->allowed) why = "changes are not allowed for it in Settings";
    else if (!want_rw) why = "mounted read only";
    else if (x->fs.ver_major != 3 || x->fs.ver_minor < 1) why = "its NTFS version is older than 3.1 (Windows XP)";
    else if (x->fs.hibernated) why = "Windows is hibernated or was shut down with fast startup: start Windows and shut it down fully";
    else if (x->fs.dirty) why = "the volume is marked dirty: let Windows check it (chkdsk) first";
    else if (x->fs.log_unclean) why = "Windows did not shut down cleanly (its log is not empty): start Windows and shut it down";
    else if (blk_allow_write(dev, "ntfs")) why = "DeviOS's write gate keeps it closed (a volume without a partition table, or on the drive DeviOS starts from)";
    else if ((rc = nt_mount_rw(&x->fs))) { why = "marking it for changes failed: read only"; blk_allow_write(dev, "ntfs-off"); }
    if (why) {
        if (why != x->why) strlcpy(x->why, why, sizeof x->why);
        x->fs.rdonly = 1;
        m->flags |= VFS_MNT_RDONLY;
    } else {
        x->fs.rdonly = 0;
        x->why[0] = 0;
    }
    m->ops = &ntfs_ops;
    m->fs = x;
    m->root = NT_ROOT;
    nt_live[slot] = x;
    klog(KLOG_INFO, "ntfs: %s: NTFS %u.%u, %llu clusters of %u bytes, records of %u%s%s%s%s", dev->name, x->fs.ver_major,
         x->fs.ver_minor, (unsigned long long)x->fs.nclus, x->fs.clus, x->fs.rec, x->fs.rdonly ? " (read only" : " (changes allowed)",
         x->fs.rdonly && x->why[0] ? ": " : "", x->fs.rdonly ? x->why : "", x->fs.rdonly ? ")" : "");
    return 0;
}

static const struct vfs_fstype ntfs_type = { "ntfs", ntfs_probe, ntfs_mount, 0 };

/* ------------------------------------------------------------- finding the volumes */
static struct { char name[16]; uint64_t sectors; } nt_seen[32];

static int seen(const char *name, uint64_t sectors)
{
    for (int i = 0; i < 32; i++) if (nt_seen[i].name[0] && !strcmp(nt_seen[i].name, name) && nt_seen[i].sectors == sectors) return 1;
    for (int i = 0; i < 32; i++)
        if (!nt_seen[i].name[0]) { strlcpy(nt_seen[i].name, name, sizeof nt_seen[i].name); nt_seen[i].sectors = sectors; return 0; }
    return 1;                                          /* full: no more */
}

/* storage (user/sys/storage.c): mount at a place it chose, under /media or /mnt; read only unless the owner's switch is on
 * (and then ntfs_mount's rules and the write gate's rule 6 still decide) */
static int mount_at(const char *name, const char *dst)
{
    char src[32];
    if (strncmp(dst, "/media/", 7) && strncmp(dst, "/mnt/", 5)) return -EINVAL;
    blk_dev *d = blk_find(name);
    if (!d) return -ENODEV;
    uint8_t *s = kmalloc(512);
    int rc = !s ? -ENOMEM : blk_read(d, 0, 1, s);
    if (!rc) rc = nt_probe_boot(s, d->sectors * 512) ? -ENOENT : 0;
    uint64_t serial = rc ? 0 : get_le64(s + 72);
    kmfree(s);
    if (rc) return rc;
    ksnprintf(src, sizeof src, "/dev/%s", d->name);
    vfs_mkdir_p(dst, 0755);
    rc = vfs_mount(src, dst, "ntfs", conf_allows(serial) ? 0 : VFS_MNT_RDONLY);
    if (rc) klog(KLOG_WARN, "ntfs: %s: not mounted: %s", d->name, kstrerror(rc));
    return rc;
}

/* storage: the volume's serial number and label, read only, without mounting it: "SERIAL<tab>LABEL" to the reader */
static int label_of(struct ptext *t, const char *name)
{
    blk_dev *d = blk_find(name);
    if (!d) return -ENODEV;
    struct ntm *x = kzalloc(sizeof *x);
    if (!x) return -ENOMEM;
    x->fs.rdonly = 1;
    x->fs.lk = &x->lk;
    int rc = nt_open(&x->fs, d, d->sectors * 512);
    if (!rc) ptext_printf(t, "%016llx\t%s\n", (unsigned long long)x->fs.serial, x->fs.label);
    nt_close(&x->fs);
    kmfree(x);
    return rc == -ENOENT ? -EINVAL : rc;
}

static int mount_one(const char *name, int force_ro)
{
    char src[32], dst[48];
    blk_dev *d = blk_find(name);
    if (!d) return -ENODEV;
    uint8_t *s = kmalloc(512);
    int rc = !s ? -ENOMEM : blk_read(d, 0, 1, s);
    if (!rc) rc = nt_probe_boot(s, d->sectors * 512) ? -ENOENT : 0;
    uint64_t serial = rc ? 0 : get_le64(s + 72);
    kmfree(s);
    if (rc) return rc;
    ksnprintf(src, sizeof src, "/dev/%s", name);
    ksnprintf(dst, sizeof dst, "/media/%s", name);
    vfs_mkdir_p(dst, 0755);
    int rw = !force_ro && conf_allows(serial);
    rc = vfs_mount(src, dst, "ntfs", rw ? 0 : VFS_MNT_RDONLY);
    if (rc) klog(KLOG_WARN, "ntfs: %s: not mounted: %s", name, kstrerror(rc));
    return rc;
}

/* /proc/disks: "name part|disk major minor removable sectors readonly [mountpoint]" a line */
static void scan_once(void)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/disks", (void **)&t, &n, 65536) < 0 || !t) return;
    char present[32][16];
    int np = 0;
    for (char *l = t; l && *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *w[8];
        int k = ptext_words(l, w, 8);
        if (k >= 6 && strcmp(w[0], "trouble")) {
            uint64_t secs = kstrtoull(w[5], 0, 10);
            if (np < 32) strlcpy(present[np++], w[0], 16);
            /* storage: the volumes of internal drives are the storage service's (`storage mount`, a boot job): at
             * /media/<label>, as Settings > Storage says; here only removable ones */
            if (!strcmp(w[4], "1") && !(k >= 8 && w[7][0]) && !seen(w[0], secs)) mount_one(w[0], 0);
        }
        l = e ? e + 1 : 0;
    }
    for (int i = 0; i < 32; i++) {                    /* gone (a stick pulled out): it may come back */
        if (!nt_seen[i].name[0]) continue;
        int there = 0;
        for (int j = 0; j < np && !there; j++) there = !strcmp(present[j], nt_seen[i].name);
        if (!there) nt_seen[i].name[0] = 0;
    }
    kmfree(t);
}

static void scan_task(void *arg) { (void)arg; scan_once(); nt_scanning = 0; }

static int scan_poll(void *arg)
{
    (void)arg;
    if (nt_auto < 0) nt_auto = (int)kcmdline_int("ntfs.auto", 1);
    if (!nt_auto || nt_scanning || clock_ms() < nt_next_scan) return 0;
    nt_next_scan = clock_ms() + 3000;
    nt_scanning = 1;
    if (mod_task_spawn(nt_self, "ntfsscan", scan_task, 0, 32768) < 0) nt_scanning = 0;
    return 0;
}

/* ------------------------------------------------------------- /proc/ntfs */
static void proc_text(struct ptext *t)
{
    for (int i = 0; i < NT_LIVE; i++) {
        struct ntm *x = nt_live[i];
        if (!x) continue;
        int on = conf_allows(x->fs.serial);
        ptext_printf(t, "%s\t%s\t%s\t%s\t%016llx\t%s\t%s\n", x->dev->name, x->m->target, x->fs.rdonly ? "ro" : "rw",
                     x->never ? "never" : on ? "on" : "off", (unsigned long long)x->fs.serial, x->fs.label, x->why);
    }
}

/* "why" and "dump": what they found, read back from /proc/ntfs-debug (the log gets "why"'s lines too: they hold no
 * names; a dump holds the record's bytes, names among them, so it goes to that file only) */
#define DBG_CAP 32768
static char *dbg_buf;
static uint32_t dbg_len;
static int dbg_log;

static void dbg_line(void *arg, const char *l)
{
    (void)arg;
    if (!dbg_buf && !(dbg_buf = kmalloc(DBG_CAP))) return;
    size_t n = strlen(l);
    if (dbg_len + n + 2 < DBG_CAP) { memcpy(dbg_buf + dbg_len, l, n); dbg_len += (uint32_t)n; dbg_buf[dbg_len++] = '\n'; dbg_buf[dbg_len] = 0; }
    if (dbg_log) klog(KLOG_INFO, "ntfs: why: %s", l);
}

static void dbg_text(struct ptext *t)
{
    for (uint32_t i = 0; dbg_buf && i < dbg_len;) {
        uint32_t e = i;
        while (e < dbg_len && dbg_buf[e] != '\n') e++;
        ptext_printf(t, "%.*s\n", (int)(e - i), dbg_buf + i);
        i = e + 1;
    }
}

static struct ptext_file dbg_file = { "/proc/ntfs-debug", dbg_text, 0, 0, 0 };

/* "why|dump PATH" (a path on a mounted NTFS volume) or "why|dump DEVICE RECORD": the volume and the record */
static struct ntm *dbg_target(char *a, char *b, uint64_t *no)
{
    char l[160];
    if (a[0] == '/') {
        for (int i = 0; i < NT_LIVE; i++) {
            struct ntm *x = nt_live[i];
            if (!x) continue;
            size_t tl = strlen(x->m->target);
            if (strncmp(a, x->m->target, tl) || (a[tl] && a[tl] != '/')) continue;
            /* the folders down to it, by their record numbers */
            uint64_t d = NT_ROOT;
            int parts = 0, k = 0;
            for (char *p = a + tl; *p; p++) if (*p != '/' && (p[-1] == '/')) parts++;
            char *p = a + tl;
            L(x);
            while (*p) {
                while (*p == '/') p++;
                if (!*p) break;
                char *e = p;
                while (*e && *e != '/') e++;
                uint64_t ino = 0;
                nt_last_why = 0;
                int rc = nt_lookup(&x->fs, d, p, (size_t)(e - p), &ino);
                k++;
                if (rc) {
                    ksnprintf(l, sizeof l, "lookup: part %d of %d not found in record %llu: error %d%s%s", k, parts,
                              (unsigned long long)d, rc, nt_last_why ? ": " : "", nt_last_why ? nt_last_why : "");
                    dbg_line(0, l);
                    U(x);
                    return 0;
                }
                ksnprintf(l, sizeof l, "lookup: part %d of %d: record %llu", k, parts, (unsigned long long)NT_MREF(ino));
                dbg_line(0, l);
                d = NT_MREF(ino);
                p = e;
            }
            U(x);
            *no = d;
            return x;
        }
        dbg_line(0, "not on a mounted NTFS volume");
        return 0;
    }
    const char *name = !strncmp(a, "/dev/", 5) ? a + 5 : a;
    for (int i = 0; i < NT_LIVE; i++) {
        struct ntm *x = nt_live[i];
        if (!x || strcmp(x->dev->name, name)) continue;
        char *end = 0;
        *no = kstrtoull(b, &end, 0);
        if (!b[0] || (end && *end)) { dbg_line(0, "the record number is missing"); return 0; }
        return x;
    }
    dbg_line(0, "no such NTFS volume");
    return 0;
}

static int dbg_cmd(struct ptext *t, char **w)
{
    char l[160];
    uint64_t no = 0;
    dbg_len = 0;
    if (dbg_buf) dbg_buf[0] = 0;
    dbg_log = w[0][0] == 'w';
    if (!w[1][0]) { dbg_line(0, "usage: why|dump PATH, or why|dump DEVICE RECORD"); return -EINVAL; }
    ksnprintf(l, sizeof l, "%s: asked", w[0]);
    dbg_line(0, l);
    struct ntm *x = dbg_target(w[1], w[2], &no);
    int rc = 0;
    if (!x) rc = -ENOENT;
    else if (dbg_log) {
        ksnprintf(l, sizeof l, "device %s, %u-byte records, %u-byte clusters, %u-byte index blocks, NTFS %u.%u",
                  x->dev->name, x->fs.rec, x->fs.clus, x->fs.idx, x->fs.ver_major, x->fs.ver_minor);
        dbg_line(0, l);
        L(x);
        nt_why(&x->fs, no, dbg_line, 0);
        U(x);
    } else {
        uint8_t *r = kmalloc(x->fs.rec);
        if (!r) return -ENOMEM;
        L(x);
        rc = (no + 1) * x->fs.rec > x->fs.mft_bytes ? -ENOENT : nt_runs_read(&x->fs, &x->fs.mft, no * x->fs.rec, r, x->fs.rec);
        U(x);
        ksnprintf(l, sizeof l, "dump: device %s record %llu, %u bytes as on the disk (hex, 32 a line; xxd -r -p)", x->dev->name,
                  (unsigned long long)no, x->fs.rec);
        dbg_line(0, l);
        for (uint32_t o = 0; !rc && o < x->fs.rec; o += 32) {
            static const char hx[] = "0123456789abcdef";
            for (int i = 0; i < 32; i++) { l[2 * i] = hx[r[o + i] >> 4]; l[2 * i + 1] = hx[r[o + i] & 15]; }
            l[64] = 0;
            dbg_line(0, l);
        }
        kmfree(r);
    }
    ptext_printf(t, "see /proc/ntfs-debug\n");
    return rc;
}

static int proc_cmd(struct ptext *t, char *line)
{
    char *w[3];
    char *sp = strchr(line, ' ');
    if (sp && (!strncmp(line, "why ", 4) || !strncmp(line, "dump ", 5))) {
        while (*sp == ' ') *sp++ = 0;
        if (*sp == '/') {                              /* a path keeps its blanks */
            char *e = sp + strlen(sp);
            while (e > sp + 1 && (e[-1] == ' ' || e[-1] == '/')) *--e = 0;
            char none[1] = "";
            w[0] = line; w[1] = sp; w[2] = none;
            return dbg_cmd(t, w);
        }
        sp[-1] = ' ';
    }
    ptext_words(line, w, 3);
    if (!strcmp(w[0], "scan")) { scan_once(); return 0; }
    if (!strcmp(w[0], "label") && w[1][0]) return label_of(t, !strncmp(w[1], "/dev/", 5) ? w[1] + 5 : w[1]);
    if (!strcmp(w[0], "mount") && w[1][0] && w[2][0]) return mount_at(!strncmp(w[1], "/dev/", 5) ? w[1] + 5 : w[1], w[2]);
    if (!strcmp(w[0], "why") || !strcmp(w[0], "dump")) return dbg_cmd(t, w);
    if (strcmp(w[0], "remount") || !w[1][0]) return -EINVAL;
    const char *name = !strncmp(w[1], "/dev/", 5) ? w[1] + 5 : w[1];
    for (int i = 0; i < NT_LIVE; i++) {
        struct ntm *x = nt_live[i];
        if (!x || strcmp(x->dev->name, name)) continue;
        char tgt[128];
        strlcpy(tgt, x->m->target, sizeof tgt);
        int rc = vfs_umount(tgt);
        if (rc) { ptext_printf(t, "busy: files on it are open\n"); return rc; }
        char src[32];
        ksnprintf(src, sizeof src, "/dev/%s", name);
        blk_dev *d = blk_find(name);
        uint8_t *s = kmalloc(512);
        uint64_t serial = 0;
        if (d && s && !blk_read(d, 0, 1, s)) serial = get_le64(s + 72);
        kmfree(s);
        rc = vfs_mount(src, tgt, "ntfs", conf_allows(serial) ? 0 : VFS_MNT_RDONLY);
        return rc;
    }
    return mount_one(name, 0);
}

static struct ptext_file proc_file = { "/proc/ntfs", proc_text, proc_cmd, 0, 0 };

/* ------------------------------------------------------------- the add-on */
static int nt_init(struct module *self)
{
    nt_self = self;
    int rc = vfs_fstype_register(&ntfs_type, self);
    if (rc) return rc;
    ptext_add(&proc_file, self);
    ptext_add(&dbg_file, self);
    mod_poller_add(self, scan_poll, 0);
    return 0;
}

static void nt_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    vfs_fstype_unregister(&ntfs_type);
    kmfree(dbg_buf);
    dbg_buf = 0;
}

/* unload: not while mounted (the mounts hold it); reload: not while a file is open (the mounts are handed over) */
static int nt_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    int open = vfs_fstype_open_files("ntfs");
    if (open) {
        ksnprintf(msg, (size_t)cap, "%d file%s open on NTFS volumes; close %s first", open, open == 1 ? "" : "s", open == 1 ? "it" : "them");
        return -EBUSY;
    }
    return 0;
}

struct nt_state { uint32_t n; struct { char source[64], target[128]; uint32_t ro; } m[NT_LIVE]; };

static long nt_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct nt_state *st = buf;
    if (cap < sizeof *st) return -1;
    memset(st, 0, sizeof *st);
    for (int i = 0; i < NT_LIVE && st->n < NT_LIVE; i++) {
        struct ntm *x = nt_live[i];
        if (!x) continue;
        strlcpy(st->m[st->n].source, x->m->source, sizeof st->m[0].source);
        strlcpy(st->m[st->n].target, x->m->target, sizeof st->m[0].target);
        st->m[st->n].ro = x->fs.rdonly && !x->allowed;
        st->n++;
    }
    for (uint32_t i = 0; i < st->n; i++) {
        int rc = vfs_umount(st->m[i].target);
        if (rc) klog(KLOG_WARN, "ntfs: reload: %s stays mounted: %s", st->m[i].source, kstrerror(rc));   /* storage: no folder names in the log */
    }
    return (long)sizeof *st;
}

static int nt_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct nt_state *st = buf;
    if (version != 1 || len < sizeof *st) return -EINVAL;
    for (uint32_t i = 0; i < st->n && i < NT_LIVE; i++) {
        int rc = vfs_mount(st->m[i].source, st->m[i].target, "ntfs", st->m[i].ro ? VFS_MNT_RDONLY : 0);
        klog(rc ? KLOG_WARN : KLOG_INFO, "ntfs: reload: %s %s%s", st->m[i].source, rc ? "not mounted again: " : "mounted again",
             rc ? kstrerror(rc) : "");
        const char *n = st->m[i].source + 5;
        for (int j = 0; j < 32; j++)
            if (!nt_seen[j].name[0]) { strlcpy(nt_seen[j].name, n, sizeof nt_seen[j].name); blk_dev *d = blk_find(n); nt_seen[j].sectors = d ? d->sectors : 0; break; }
    }
    return 0;
}

static const struct mod_hook nt_hooks[] = { { "busy", (const void *)nt_busy }, { 0, 0 } };

/* loaded at every start: the table names what every PC has (a host bridge, an ISA/LPC bridge, a disk or USB controller); with
 * no probe function nothing is bound, the add-on only stays loaded (module.c: wanted()) */
MOD_INFO_BEGIN("ntfs", "1.0", "Windows NTFS volumes: read; written only where the owner allows")
    .state_version = 1,
    .npci = 4,
    .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x06, 0x00 }, { MOD_ANY_ID, MOD_ANY_ID, 0x06, 0x01 }, { MOD_ANY_ID, MOD_ANY_ID, 0x01, MOD_ANY_CLASS },
             { MOD_ANY_ID, MOD_ANY_ID, 0x0C, 0x03 } },
    .init = nt_init,
    .exit = nt_exit,
    .save_state = nt_save,
    .load_state = nt_load,
    .hooks = nt_hooks,
MOD_INFO_END
