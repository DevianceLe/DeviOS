/* storage.c -- storage: the computer's internal data drives.
 *
 *   storage [list]                        every drive as MODEL|SERIAL, its size, what each partition holds, where it is mounted
 *                                         (serial numbers go to the terminal only, never to the log)
 *   storage mount [--boot]                mount every data volume that is not mounted yet at /media/<label> (or /media/driveN-M);
 *                                         the boot job runs it with --boot (and looks twice more for drives that come late)
 *   storage make 'MODEL|SERIAL' LABEL     erase a whole drive for storage: a new GPT with one ext4 partition named LABEL, mounted
 *                                         at /media/LABEL now and at every start.  Asks for the model or ERASE on the terminal
 *                                         (--confirm TEXT: the answer given already, as Settings does)
 *   storage keep 'MODEL|SERIAL'           DeviOS may write this drive as it is (its ext4, XFS and FAT volumes); no NTFS on it
 *   storage forget 'MODEL|SERIAL'         no more (what is open stays open until the restart)
 *   storage at-start UUID on|off          "Mount at start" for one volume; mounts or unmounts it now too
 *   storage volumes                       the same as list for Settings and Files, split by tabs:
 *       drive NUM DEV MODEL SERIAL SECTORS STATE WINDOWS
 *       vol   NUM NO DEV SECTORS KIND FS UUID LABEL MOUNT ro|rw|- AT-START WINDOWS
 *
 * What is mounted: every partition (or a whole drive without a table) of an internal drive with ext4, XFS, NTFS or FAT on it, but
 * never one of the drive DeviOS starts from or the running root's, an EFI system, Microsoft reserved, Windows recovery or swap
 * partition, DeviOS's boot area, Windows' C: (a Windows\System32 folder) or a volume with Windows' boot files (bootmgr,
 * EFI\Microsoft\Boot, Boot\BCD), nor a volume that /etc/devios/netmounts names (netmount's).  ext4, XFS and FAT are read-write on
 * a storage drive (the write gate's rule 7, kernel/blk.c), read only elsewhere; NTFS through ntfs.ko's "mount", read only unless
 * the owner's switch for that volume is on (rule 6, unchanged).
 *
 * /etc/devios/storage.conf, one file:
 *   drive MODEL|SERIAL      a drive given to DeviOS for storage (made or kept here); the kernel reads these lines
 *   nomount UUID            this volume is not mounted at the start (ext4's or XFS's UUID, NTFS's serial number, FAT's)
 *
 * The log gets "storage: drive 2 partition 1, ext4, read-write": never a label, a file name, a model or a serial number. */
#include "sys.h"
#include "debug.h"
#include "clock.h"
#include "mkfs_ext4.h"
#include "beside.h"
#include "bootarea.h"

#define CONF    "/etc/devios/storage.conf"
#define NETCONF "/etc/devios/netmounts"
#define DISKS   "/proc/disks"
#define DEVCTL  "/proc/devctl"
#define NTFSCTL "/proc/ntfs"
#define LOOK    "/media/.storage-look"
#define MAXD 16
#define MAXV 24

struct vol {
    char dev[16];
    int no;                       /* partition number, 0: the whole drive */
    uint64_t n;
    char kind[40];                /* what the table says, when it is not a data partition: "EFI system partition" ... */
    char fs[8];                   /* ext4 xfs ntfs vfat, "" */
    char uuid[48], label[40], mnt[128];
    int rw, skip, win;            /* win: 2 Windows (C:), 1 Windows' boot files, 0 none, -1 not looked */
};
struct drv {
    char dev[16], bus[8], model[48], serial[24], state[96];
    int num, sys, nv, win;
    uint64_t n;
    struct vol v[MAXV];
};
static struct drv D[MAXD];
static int nd;

/* ------------------------------------------------------------ small things */
static void clean_text(char *s)
{
    for (; *s; s++) if ((unsigned char)*s < 32 || (unsigned char)*s > 126) *s = '?';
}
static void size_str(uint64_t bytes, char *b, size_t cap)
{
    static const char *const u[] = { "bytes", "KB", "MB", "GB", "TB", "PB" };
    int i = 0;
    uint64_t whole = bytes, frac = 0;
    while (whole >= 1000 && i < 5) { frac = whole % 1000; whole /= 1000; i++; }
    if (i && whole < 100) ksnprintf(b, cap, "%llu.%llu %s", (unsigned long long)whole, (unsigned long long)(frac / 100), u[i]);
    else ksnprintf(b, cap, "%llu %s", (unsigned long long)whole, u[i]);
}
static int same_uuid(const char *a, const char *b)                 /* case and dashes do not count */
{
    for (;;) {
        while (*a == '-') a++;
        while (*b == '-') b++;
        if (k_toupper((unsigned char)*a) != k_toupper((unsigned char)*b)) return 0;
        if (!*a) return 1;
        a++; b++;
    }
}
static int from_hex(const char *s, uint8_t *o, int n)
{
    for (int i = 0; i < n; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[2 * i + k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return -1;
            v = v * 16 + d;
        }
        o[i] = (uint8_t)v;
    }
    return 0;
}
static void hexs(char *o, const uint8_t *b, int n, int rev, int dashes)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (dashes && (i == 4 || i == 6 || i == 8 || i == 10)) o[k++] = '-';
        ksnprintf(o + k, 3, "%02X", b[rev ? n - 1 - i : i]);
        k += 2;
    }
    o[k] = 0;
}

/* what a volume's first 4 KB say: its type, UUID and label (label may be 0).  0, or -1 when it is none of these.
 * netmount.c finds volumes by UUID with it too. */
int vol_probe(const char *dev, char *type, char *uuid, char *label)
{
    static uint8_t b[4096];
    int fd = dv_open(dev, 0 | DV_O_CLOEXEC, 0);
    if (fd < 0) return -1;
    long n = dv_read(fd, b, sizeof b);
    dv_close(fd);
    if (n < 2048) return -1;
    char lb[20] = "";
    int rc = 0;
    if (!memcmp(b + 3, "NTFS    ", 8)) { strlcpy(type, "ntfs", 16); hexs(uuid, b + 0x48, 8, 1, 0); }
    else if (!memcmp(b, "XFSB", 4)) { strlcpy(type, "xfs", 16); hexs(uuid, b + 32, 16, 0, 1); memcpy(lb, b + 108, 12); lb[12] = 0; }
    else if (b[1024 + 0x38] == 0x53 && b[1024 + 0x39] == 0xEF) {
        strlcpy(type, "ext4", 16); hexs(uuid, b + 1024 + 0x68, 16, 0, 1); memcpy(lb, b + 1024 + 0x78, 16); lb[16] = 0;
    } else if (b[510] == 0x55 && b[511] == 0xAA && (!memcmp(b + 0x52, "FAT32   ", 8) || !memcmp(b + 0x36, "FAT", 3))) {
        int f32 = !memcmp(b + 0x52, "FAT32   ", 8);
        const uint8_t *s = f32 ? b + 0x43 : b + 0x27;
        strlcpy(type, "vfat", 16);
        ksnprintf(uuid, 16, "%02X%02X-%02X%02X", s[3], s[2], s[1], s[0]);
        memcpy(lb, f32 ? b + 0x47 : b + 0x2B, 11);
        lb[11] = 0;
        for (int i = 10; i >= 0 && lb[i] == ' '; i--) lb[i] = 0;
        if (!strcmp(lb, "NO NAME")) lb[0] = 0;
    } else rc = -1;
    if (label) { strlcpy(label, rc ? "" : lb, 40); clean_text(label); }
    return rc;
}

/* ------------------------------------------------------------ the config file */
static char *conf_text(void)
{
    int e;
    char *t = sys_text(CONF, &e);
    return t;
}
static int conf_has(const char *key, const char *val)
{
    char *t = conf_text(), *l;
    int yes = 0;
    size_t kl = strlen(key);
    for (char *p = t; t && (l = sys_line(&p)) && !yes; ) {
        while (*l == ' ' || *l == '\t') l++;
        if (strncmp(l, key, kl) || (l[kl] != ' ' && l[kl] != '\t')) continue;
        char *v = l + kl;
        while (*v == ' ' || *v == '\t') v++;
        size_t k = strlen(v);
        while (k && (v[k - 1] == ' ' || v[k - 1] == '\t' || v[k - 1] == '\r')) v[--k] = 0;
        yes = !strcmp(key, "nomount") ? same_uuid(v, val) : !strcmp(v, val);
    }
    kmfree(t);
    return yes;
}
/* the line "key val" in (on) or out; the other lines stay */
static int conf_put(const char *key, const char *val, int on)
{
    char *t = conf_text(), *l;
    size_t cap = (t ? strlen(t) : 0) + 512, k = 0, kl = strlen(key);
    char *o = kmalloc(cap);
    if (!o) { kmfree(t); return -ENOMEM; }
    if (!t) k += (size_t)ksnprintf(o, cap, "# DeviOS storage (Settings > Storage; the storage command).\n"
                                           "#   drive MODEL|SERIAL   a drive DeviOS may write\n#   nomount UUID         a volume not mounted at the start\n");
    for (char *p = t; t && (l = sys_line(&p)); ) {
        char *s = l;
        while (*s == ' ' || *s == '\t') s++;
        int match = 0;
        if (!strncmp(s, key, kl) && (s[kl] == ' ' || s[kl] == '\t')) {
            char *v = s + kl, tmp[128];
            while (*v == ' ' || *v == '\t') v++;
            strlcpy(tmp, v, sizeof tmp);
            size_t m = strlen(tmp);
            while (m && (tmp[m - 1] == ' ' || tmp[m - 1] == '\t' || tmp[m - 1] == '\r')) tmp[--m] = 0;
            match = !strcmp(key, "nomount") ? same_uuid(tmp, val) : !strcmp(tmp, val);
        }
        if (match) continue;
        size_t n = strlen(l);
        if (k + n + 2 >= cap) break;
        memcpy(o + k, l, n);
        k += n;
        o[k++] = '\n';
    }
    if (on && k + strlen(key) + strlen(val) + 3 < cap) k += (size_t)ksnprintf(o + k, cap - k, "%s %s\n", key, val);
    o[k] = 0;
    vfs_mkdir_p("/etc/devios", 0755);
    int rc = vfs_write_all(CONF ".new", o, k);
    if (!rc) rc = vfs_rename(CONF ".new", CONF);
    kmfree(o);
    kmfree(t);
    return rc;
}
/* a volume that /etc/devios/netmounts names by UUID= is netmount's */
static int netmount_has(const char *uuid)
{
    int e, yes = 0;
    char *t = sys_text(NETCONF, &e), *l;
    for (char *p = t; t && (l = sys_line(&p)) && !yes; ) {
        while (*l == ' ' || *l == '\t') l++;
        if (strncmp(l, "UUID=", 5)) continue;
        char *s = l + 5, id[64];
        size_t k = 0;
        while (*s && *s != ' ' && *s != '\t' && k < sizeof id - 1) id[k++] = *s++;
        id[k] = 0;
        yes = same_uuid(id, uuid);
    }
    kmfree(t);
    return yes;
}

/* ------------------------------------------------------------ what is there */
static const struct { const char *hex; int mbr; const char *what; } KINDS[] = {
    { "28732ac11ff8d211ba4b00a0c93ec93b", 0xEF, "EFI system partition" },
    { "16e3c9e35c0bb84d817df92df00215ae", -1, "Microsoft reserved partition" },
    { "a4bb94ded106404da16abfd50179d6ac", 0x27, "Windows recovery partition" },
    { "6dfd5706aba4c44384e50933c84b4f4f", 0x82, "swap" },
    { "4861682149646f6e744e656564454649", -1, "BIOS boot partition" },
    { 0, 0x05, "extended partition" }, { 0, 0x0F, "extended partition" }, { 0, 0x85, "extended partition" },
    { 0, 0xDE, "the maker's tools" }, { 0, 0x12, "the maker's tools" },
};
static void kind_of(struct vol *v, const char *gpt, int mbr)
{
    static const uint8_t area[16] = AREA_TYPE_GUID;
    uint8_t g[16];
    int isg = strlen(gpt) == 32 && !from_hex(gpt, g, 16);
    for (size_t i = 0; i < KARRAY_SIZE(KINDS); i++)
        if ((isg && KINDS[i].hex && !strcmp(gpt, KINDS[i].hex)) || (!isg && KINDS[i].mbr == mbr && mbr > 0)) {
            strlcpy(v->kind, KINDS[i].what, sizeof v->kind);
            v->skip = 1;
            return;
        }
    if ((isg && !memcmp(g, area, 16)) || (!isg && mbr == AREA_TYPE_MBR)) { strlcpy(v->kind, "DeviOS's boot area", sizeof v->kind); v->skip = 1; }
}

static struct drv *drive_of(const char *dev)
{
    for (int i = 0; i < nd; i++) if (!strcmp(D[i].dev, dev)) return &D[i];
    return 0;
}

/* NTFS's label: ntfs.ko knows it, of a mounted volume in /proc/ntfs ("device mount ro|rw switch serial label why"), else
 * it reads it ("label DEVICE") */
static void ntfs_label(struct vol *v)
{
    char cmd[48], *ans = 0, *f[7], *l;
    struct vfs_stat st;
    int e;
    if (vfs_stat(NTFSCTL, &st)) sys_command(DEVCTL, "modload ntfs", 0);
    char *t = sys_text(NTFSCTL, &e);
    for (char *p = t; t && (l = sys_line(&p)); )
        if (sys_split(l, '\t', f, 7) >= 6 && !strcmp(f[0], v->dev)) {
            strlcpy(v->label, f[5], sizeof v->label);
            clean_text(v->label);
            kmfree(t);
            return;
        }
    kmfree(t);
    ksnprintf(cmd, sizeof cmd, "label %s", v->dev);
    if (!sys_command(NTFSCTL, cmd, &ans) && ans) {
        char *nl = strchr(ans, '\n');
        if (nl) *nl = 0;
        if (sys_split(ans, '\t', f, 2) == 2) { strlcpy(v->label, f[1], sizeof v->label); clean_text(v->label); }
    }
    kmfree(ans);
}

static void read_mounts(void)
{
    int e;
    char *t = sys_text("/proc/mounts", &e), *l, *f[5];
    for (int i = 0; i < nd; i++) for (int j = 0; j < D[i].nv; j++) { D[i].v[j].mnt[0] = 0; D[i].v[j].rw = 0; }
    for (char *p = t; t && (l = sys_line(&p)); ) {
        if (sys_split(l, ' ', f, 5) < 4 || strncmp(f[0], "/dev/", 5)) continue;
        for (int i = 0; i < nd; i++)
            for (int j = 0; j < D[i].nv; j++)
                if (!strcmp(D[i].v[j].dev, f[0] + 5) && !D[i].v[j].mnt[0]) {
                    strlcpy(D[i].v[j].mnt, f[1], sizeof D[i].v[j].mnt);
                    D[i].v[j].rw = !strncmp(f[3], "rw", 2);
                }
        /* the same file system under another device's name:  Mounted a second time it would be read
         * through a cache that never sees the root's writes: it counts as mounted where the other one is. */
        char ty[16] = "", id[40] = "", lb[40];
        if (vol_probe(f[0], ty, id, lb) < 0 || !id[0]) continue;
        for (int i = 0; i < nd; i++)
            for (int j = 0; j < D[i].nv; j++)
                if (!D[i].v[j].mnt[0] && !strcmp(D[i].v[j].uuid, id) && !strcmp(D[i].v[j].fs, ty)) {
                    strlcpy(D[i].v[j].mnt, f[1], sizeof D[i].v[j].mnt);
                    D[i].v[j].rw = !strncmp(f[3], "rw", 2);
                }
    }
    kmfree(t);
}

/* every internal drive and its volumes: 0, or -errno (an older core without /proc/disks' "info") */
static int scan(void)
{
    int e, rc = 0;
    char *t = sys_text(DISKS, &e), *l, *f[8];
    nd = 0;
    if (!t) return e;
    int num = 0;
    for (char *p = t; (l = sys_line(&p)); ) {
        if (sys_split(l, ' ', f, 8) < 6 || !strcmp(f[0], "trouble")) continue;
        char cmd[48], *ans = 0, *a[8];
        int disk = f[1][0] == 'd';
        if (disk && !strcmp(f[0], "ram0")) continue;
        if (disk) num++;
        if (!strcmp(f[4], "1")) continue;                              /* removable: the kernel's automount's */
        ksnprintf(cmd, sizeof cmd, "info %s", f[0]);
        int r = sys_command(DISKS, cmd, &ans);
        if (r || !ans) { kmfree(ans); if (r == -EINVAL) rc = -ENOSYS; continue; }
        char *nl = strchr(ans, '\n');
        if (nl) *nl = 0;
        int k = sys_split(ans, '\t', a, 8);
        if (disk && k >= 6 && !strcmp(a[0], "disk") && nd < MAXD) {
            struct drv *d = &D[nd++];
            memset(d, 0, sizeof *d);
            strlcpy(d->dev, f[0], sizeof d->dev);
            strlcpy(d->bus, a[1], sizeof d->bus);
            strlcpy(d->model, a[2], sizeof d->model);
            strlcpy(d->serial, a[3], sizeof d->serial);
            clean_text(d->model); clean_text(d->serial);
            d->n = kstrtoull(a[4], 0, 10);
            strlcpy(d->state, a[5], sizeof d->state);
            d->num = num;
            d->sys = !strncmp(d->state, "DeviOS starts", 13) || !strncmp(d->state, "the running system", 18);
        } else if (!disk && k >= 7 && !strcmp(a[0], "part")) {
            struct drv *d = drive_of(a[1]);
            if (d && d->nv < MAXV) {
                struct vol *v = &d->v[d->nv++];
                memset(v, 0, sizeof *v);
                strlcpy(v->dev, f[0], sizeof v->dev);
                v->no = (int)kstrtol(a[2], 0, 10);
                v->n = kstrtoull(a[4], 0, 10);
                v->win = -1;
                kind_of(v, a[5], (int)kstrtol(a[6], 0, 16));
            }
        }
        kmfree(ans);
    }
    kmfree(t);
    for (int i = 0; i < nd; i++) {
        struct drv *d = &D[i];
        if (!d->nv) {                                                   /* a file system on the whole drive */
            struct vol *v = &d->v[d->nv++];
            memset(v, 0, sizeof *v);
            strlcpy(v->dev, d->dev, sizeof v->dev);
            v->n = d->n;
            v->win = -1;
        }
        for (int j = 0; j < d->nv; j++) {
            struct vol *v = &d->v[j];
            char path[32], type[16];
            if (d->sys) { strlcpy(v->kind, "the system's own", sizeof v->kind); v->skip = 1; continue; }
            if (v->skip) continue;
            ksnprintf(path, sizeof path, "/dev/%s", v->dev);
            if (vol_probe(path, type, v->uuid, v->label)) {
                v->skip = 1;
                if (!v->kind[0]) strlcpy(v->kind, v->no || d->nv > 1 ? "no file system DeviOS reads" : "empty or unknown", sizeof v->kind);
                continue;
            }
            strlcpy(v->fs, type, sizeof v->fs);
            if (!strcmp(type, "ntfs")) ntfs_label(v);
        }
    }
    read_mounts();
    return nd ? 0 : rc;
}

/* Windows on a volume: 2 its C: (Windows\System32), 1 its boot files, 0 none */
static int win_at(const char *dir)
{
    static const char *const c[] = { "Windows/System32" }, *const boot[] = { "bootmgr", "EFI/Microsoft/Boot", "Boot/BCD" };
    char p[192];
    struct vfs_stat st;
    for (size_t i = 0; i < KARRAY_SIZE(c); i++) { ksnprintf(p, sizeof p, "%s/%s", dir, c[i]); if (!vfs_stat(p, &st)) return 2; }
    for (size_t i = 0; i < KARRAY_SIZE(boot); i++) { ksnprintf(p, sizeof p, "%s/%s", dir, boot[i]); if (!vfs_stat(p, &st)) return 1; }
    return 0;
}
/* what was found since this start, by UUID, so that Settings' look every few seconds mounts nothing: /tmp/.storage-windows,
 * "UUID 0|1|2" a line.  Only for showing: make and keep always look again */
#define WINCACHE "/tmp/.storage-windows"
static int win_cached(const char *uuid)
{
    int e, r = -1;
    char *t = sys_text(WINCACHE, &e), *l, *f[2];
    for (char *p = t; t && (l = sys_line(&p)) && r < 0; ) if (sys_split(l, ' ', f, 2) == 2 && same_uuid(f[0], uuid)) r = (int)kstrtol(f[1], 0, 10);
    kmfree(t);
    return r;
}
static void win_note(const char *uuid, int win)
{
    int e;
    if (!uuid[0] || win_cached(uuid) == win) return;
    char *t = sys_text(WINCACHE, &e), line[80];
    size_t n = t ? strlen(t) : 0;
    int k = ksnprintf(line, sizeof line, "%s %d\n", uuid, win);
    char *o = kmalloc(n + (size_t)k + 1);
    if (o) {
        if (n) memcpy(o, t, n);
        memcpy(o + n, line, (size_t)k + 1);
        vfs_write_all(WINCACHE, o, n + (size_t)k);
        kmfree(o);
    }
    kmfree(t);
}
/* looks (read only) when nobody has; NTFS and FAT only: Windows lives on those.  live 0: what is known already, else "none" */
static int win_look(struct vol *v, int live)
{
    char cmd[128];
    if (v->win >= 0 && live < 2) return v->win;
    v->win = 0;
    if (v->skip || (strcmp(v->fs, "ntfs") && strcmp(v->fs, "vfat"))) return 0;
    int c = win_cached(v->uuid);
    if (!live) return v->win = c > 0 ? c : 0;
    if (v->mnt[0]) { v->win = win_at(v->mnt); win_note(v->uuid, v->win); return v->win; }
    vfs_mkdir_p(LOOK, 0755);
    ksnprintf(cmd, sizeof cmd, "mount /dev/%s %s %s ro", v->dev, LOOK, v->fs);
    if (sys_command(DEVCTL, cmd, 0)) { v->win = 0; return 0; }
    v->win = win_at(LOOK);
    ksnprintf(cmd, sizeof cmd, "umount %s", LOOK);
    sys_command(DEVCTL, cmd, 0);
    vfs_rmdir(LOOK);
    win_note(v->uuid, v->win);
    return v->win;
}
/* live: 0 what is known, 1 look where nobody has, 2 look again everywhere (before a drive is erased or kept) */
static void win_drive(struct drv *d, int live)
{
    d->win = 0;
    for (int j = 0; j < d->nv; j++) if (win_look(&d->v[j], live) > d->win) d->win = d->v[j].win;
}

/* ------------------------------------------------------------ mounting */
static int target_used(const char *target)
{
    int e, yes = 0;
    char *t = sys_text("/proc/mounts", &e), *l, *f[3];
    for (char *p = t; t && (l = sys_line(&p)) && !yes; ) if (sys_split(l, ' ', f, 3) >= 2 && !strcmp(f[1], target)) yes = 1;
    kmfree(t);
    return yes;
}
/* /media/<label>, letters, digits, - _ . kept, the rest _; /media/driveN-M without a label; -2, -3 ... when taken */
static void place_for(const struct drv *d, const struct vol *v, char *out, size_t cap)
{
    char base[48];
    size_t k = 0;
    for (const char *s = v->label; *s && k < 32; s++) {
        char c = *s;
        base[k++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ? c : '_';
    }
    base[k] = 0;
    while (k && base[k - 1] == '_') base[--k] = 0;
    if (!k || base[0] == '.') {
        if (v->no) ksnprintf(base, sizeof base, "drive%d-%d", d->num, v->no);
        else ksnprintf(base, sizeof base, "drive%d", d->num);
    }
    ksnprintf(out, cap, "/media/%s", base);
    for (int i = 2; target_used(out) && i < 100; i++) ksnprintf(out, cap, "/media/%s-%d", base, i);
}
static void say(const struct drv *d, const struct vol *v, const char *what)
{
    char where[48];
    if (v->no) ksnprintf(where, sizeof where, "drive %d partition %d", d->num, v->no);
    else ksnprintf(where, sizeof where, "drive %d", d->num);
    klog(KLOG_INFO, "storage: %s, %s, %s", where, v->fs[0] ? v->fs : "-", what);
}

/* one volume: 0 mounted (or rightly left alone), -errno */
static int mount_vol(struct drv *d, struct vol *v, int quiet)
{
    char target[128], cmd[200];
    if (v->skip || v->mnt[0]) return 0;
    place_for(d, v, target, sizeof target);
    vfs_mkdir_p(target, 0755);
    int r;
    if (!strcmp(v->fs, "ntfs")) {
        ksnprintf(cmd, sizeof cmd, "mount %s %s", v->dev, target);
        r = sys_command(NTFSCTL, cmd, 0);
    } else {
        int rw = !strcmp(d->state, "yes");
        ksnprintf(cmd, sizeof cmd, "mount /dev/%s %s %s %s", v->dev, target, v->fs, rw ? "rw" : "ro");
        r = sys_command(DEVCTL, cmd, 0);
        if (r == -EROFS && rw) {
            ksnprintf(cmd, sizeof cmd, "mount /dev/%s %s %s ro", v->dev, target, v->fs);
            r = sys_command(DEVCTL, cmd, 0);
        }
    }
    if (r) {
        vfs_rmdir(target);
        say(d, v, "could not be mounted");
        if (!quiet) cmd_err("storage", target, r);
        return r;
    }
    strlcpy(v->mnt, target, sizeof v->mnt);
    read_mounts();
    if (!strcmp(v->fs, "ntfs") || !strcmp(v->fs, "vfat")) { v->win = win_at(target); win_note(v->uuid, v->win); }
    if (v->win > 0) {
        ksnprintf(cmd, sizeof cmd, "umount %s", target);
        sys_command(DEVCTL, cmd, 0);
        vfs_rmdir(target);
        v->mnt[0] = 0;
        say(d, v, v->win == 2 ? "Windows' own drive (C:), not mounted" : "Windows' start files, not mounted");
        return 0;
    }
    say(d, v, v->rw ? "read-write" : "read only");
    if (!quiet) p_printf("%s: %s, %s\n", target, v->fs, v->rw ? "read-write" : "read only");
    return 0;
}
static int unmount_vol(struct vol *v)
{
    char cmd[160];
    if (!v->mnt[0]) return 0;
    if (strncmp(v->mnt, "/media/", 7)) return -EBUSY;                 /* someone else's (netmount's /mnt/..., the root) */
    ksnprintf(cmd, sizeof cmd, "umount %s", v->mnt);
    int r = sys_command(DEVCTL, cmd, 0);
    if (!r) { vfs_rmdir(v->mnt); v->mnt[0] = 0; }
    return r;
}

static int mount_all(int quiet)
{
    int bad = 0;
    for (int i = 0; i < nd; i++)
        for (int j = 0; j < D[i].nv; j++) {
            struct vol *v = &D[i].v[j];
            if (v->skip || v->mnt[0] || !v->uuid[0] || conf_has("nomount", v->uuid) || netmount_has(v->uuid) || win_cached(v->uuid) > 0) continue;
            if (mount_vol(&D[i], v, quiet)) bad++;
        }
    return bad;
}

/* ------------------------------------------------------------ what the commands say */
static const char *vol_what(const struct vol *v, char *b, size_t cap)
{
    char sz[24];
    size_str(v->n * 512, sz, sizeof sz);
    if (v->fs[0]) {
        const char *fs = !strcmp(v->fs, "ntfs") ? "NTFS" : !strcmp(v->fs, "vfat") ? "FAT" : !strcmp(v->fs, "xfs") ? "XFS" : "ext4";
        ksnprintf(b, cap, "%s%s%s%s, %s%s", fs, v->label[0] ? " \"" : "", v->label, v->label[0] ? "\"" : "", sz,
                  v->win == 2 ? ", Windows (C:)" : v->win == 1 ? ", Windows' start files" : "");
    } else ksnprintf(b, cap, "%s, %s", v->kind[0] ? v->kind : "unknown", sz);
    return b;
}
/* how big a mounted volume is and how much of it is used (Linux' statfs: type, bsize, blocks, bfree ...) */
static int usage(const char *path, uint64_t *all, uint64_t *used)
{
    uint64_t b[24];
    memset(b, 0, sizeof b);
    long r = dv_syscall(137, (long)path, (long)b, 0, 0, 0, 0);
    if (r < 0 || !b[2]) return -1;
    *all = b[1] * b[2];
    *used = b[1] * (b[2] - b[3]);
    return 0;
}
static void describe(const struct drv *d)
{
    char sz[24], w[160];
    size_str(d->n * 512, sz, sizeof sz);
    p_printf("Drive %d (%s, %s) holds:\n", d->num, d->model, sz);
    for (int j = 0; j < d->nv; j++) {
        const struct vol *v = &d->v[j];
        uint64_t all, u;
        char used[64] = "";
        if (v->mnt[0] && !usage(v->mnt, &all, &u)) {
            size_str(u, sz, sizeof sz);
            ksnprintf(used, sizeof used, ", %s used", sz);
        }
        if (v->no) p_printf("  partition %d: %s%s\n", v->no, vol_what(v, w, sizeof w), used);
        else p_printf("  the whole drive: %s%s\n", vol_what(v, w, sizeof w), used);
    }
    if (d->win) p_printf("  Windows is on this drive.\n");
}

static struct drv *find_drive(const char *id)
{
    for (int i = 0; i < nd; i++) {
        char want[80];
        ksnprintf(want, sizeof want, "%s|%s", D[i].model, D[i].serial);
        if (!strcmp(want, id) && D[i].serial[0]) return &D[i];
    }
    return 0;
}

static int list_main(void)
{
    char sz[24], w[160];
    for (int i = 0; i < nd; i++) {
        struct drv *d = &D[i];
        win_drive(d, 1);
        size_str(d->n * 512, sz, sizeof sz);
        const char *st = !strcmp(d->state, "yes") ? "storage: DeviOS writes it" : !strcmp(d->state, "can") ? "can be used for storage" : d->state;
        p_printf("Drive %d  %-8s %s|%s  %s  %s\n", d->num, d->dev, d->model, d->serial, sz, st);
        for (int j = 0; j < d->nv; j++) {
            struct vol *v = &d->v[j];
            char at[180] = "";
            if (v->mnt[0]) ksnprintf(at, sizeof at, "  mounted at %s, %s", v->mnt, v->rw ? "read-write" : "read only");
            else if (!v->skip && v->uuid[0] && conf_has("nomount", v->uuid)) strlcpy(at, "  not mounted at the start", sizeof at);
            else if (v->win > 0) strlcpy(at, "  not mounted", sizeof at);
            if (v->no) p_printf("   partition %d  %s%s\n", v->no, vol_what(v, w, sizeof w), at);
            else p_printf("   whole drive  %s%s\n", vol_what(v, w, sizeof w), at);
        }
    }
    if (!nd) p_printf("storage: no internal drives\n");
    return 0;
}

static int volumes_main(void)
{
    for (int i = 0; i < nd; i++) {
        struct drv *d = &D[i];
        win_drive(d, 0);
        p_printf("drive\t%d\t%s\t%s\t%s\t%llu\t%s\t%d\n", d->num, d->dev, d->model, d->serial, (unsigned long long)d->n, d->state, d->win);
        for (int j = 0; j < d->nv; j++) {
            struct vol *v = &d->v[j];
            int at = v->skip || !v->uuid[0] ? 0 : !conf_has("nomount", v->uuid);
            p_printf("vol\t%d\t%d\t%s\t%llu\t%s\t%s\t%s\t%s\t%s\t%s\t%d\t%d\n", d->num, v->no, v->dev, (unsigned long long)v->n,
                     v->kind[0] ? v->kind : "-", v->fs[0] ? v->fs : "-", v->uuid[0] ? v->uuid : "-", v->label[0] ? v->label : "-",
                     v->mnt[0] ? v->mnt : "-", v->mnt[0] ? (v->rw ? "rw" : "ro") : "-", at, v->win);
        }
    }
    return 0;
}

/* ------------------------------------------------------------ make: erase a drive for storage */
static vfs_file *mk_f;
static int mk_rw(uint64_t lba, uint32_t n, void *buf, int wr)
{
    size_t b = (size_t)n * 512;
    ssize_t r = wr ? vfs_pwrite(mk_f, buf, b, lba * 512) : vfs_pread(mk_f, buf, b, lba * 512);
    return r == (ssize_t)b ? 0 : r < 0 ? (int)r : -EIO;
}
static int last_pct = -1, tty_out = 1;
static void mk_progress(uint32_t done, uint32_t total)
{
    int pct = total ? (int)((uint64_t)done * 100 / total) : 100;
    if (pct == last_pct || !tty_out) return;
    last_pct = pct;
    p_printf("\rformatting: %d%%", pct);
    sys_flush();
}
static int label_ok(const char *l)
{
    size_t n = strlen(l);
    if (!n || n > 16 || l[0] == '.' || l[0] == '-') return 0;
    for (; *l; l++)
        if (!((*l >= 'a' && *l <= 'z') || (*l >= 'A' && *l <= 'Z') || (*l >= '0' && *l <= '9') || *l == '-' || *l == '_' || *l == '.')) return 0;
    return 1;
}
static void read_answer(char *b, size_t cap)
{
    size_t k = 0;
    char c;
    while (k < cap - 1 && dv_read(0, &c, 1) == 1 && c != '\n') if (c != '\r') b[k++] = c;
    b[k] = 0;
}
/* Windows or the system on it: why it may not be erased or kept, 0 when it may */
static const char *refusal(struct drv *d)
{
    if (strcmp(d->state, "can") && strcmp(d->state, "yes")) return d->state;
    win_drive(d, 2);
    if (d->win == 2) return "Windows (its C: drive) is on it";
    if (d->win == 1) return "Windows' start files are on it";
    return 0;
}
static int part_name(const char *disk, int no, char *out, size_t cap)
{
    size_t l = strlen(disk);
    return ksnprintf(out, cap, "/dev/%s%s%d", disk, l && disk[l - 1] >= '0' && disk[l - 1] <= '9' ? "p" : "", no);
}

static int make_main(const char *id, const char *label, const char *confirm)
{
    struct drv *d = find_drive(id);
    char path[48], ans[64], pdev[48], sz[24];
    if (!d) { p_dprintf(2, "storage: no internal drive is %s (storage list shows them)\n", id); return 2; }
    if (!label_ok(label)) { p_dprintf(2, "storage: the label is 1 to 16 letters, digits, - _ or .\n"); return 2; }
    const char *no = refusal(d);
    if (no) { p_dprintf(2, "storage: drive %d is not erased: %s\n", d->num, no); return 1; }
    describe(d);
    p_printf("EVERYTHING ON IT IS ERASED. It becomes one ext4 volume, \"%s\", at /media/%s.\n", label, label);
    if (confirm) strlcpy(ans, confirm, sizeof ans);
    else {
        p_printf("Type the drive's model (%s) or ERASE to go on: ", d->model);
        sys_flush();
        read_answer(ans, sizeof ans);
    }
    if (strcmp(ans, "ERASE") && strcmp(ans, d->model)) { p_printf("Nothing was changed.\n"); return 1; }
    for (int j = 0; j < d->nv; j++) {
        int r = unmount_vol(&d->v[j]);
        if (r) { p_dprintf(2, "storage: %s cannot be unmounted (%s): close its files first\n", d->v[j].mnt, kstrerror(r)); return 1; }
    }
    int was = conf_has("drive", id), rc = was ? 0 : conf_put("drive", id, 1);
    if (rc) { cmd_err("storage", CONF, rc); return 1; }
    ksnprintf(path, sizeof path, "/dev/%s", d->dev);
    mk_f = vfs_open(path, O_RDWR, 0, &rc);
    int ro = 0;
    if (mk_f) rc = vfs_ioctl(mk_f, MKFS_BLKROSET, &ro);
    if (!mk_f || rc) {
        p_dprintf(2, "storage: drive %d cannot be written (%s)\n", d->num, kstrerror(rc));
        if (mk_f) vfs_close(mk_f);
        if (!was) conf_put("drive", id, 0);
        return 1;
    }
    klog(KLOG_NOTICE, "storage: drive %d is erased for storage", d->num);
    uint8_t rnd[32];
    int fd = dv_open("/dev/urandom", DV_O_CLOEXEC, 0);
    if (fd < 0 || dv_read(fd, rnd, sizeof rnd) != (long)sizeof rnd) { for (int i = 0; i < 32; i++) rnd[i] = (uint8_t)(clock_ns() >> (i % 8)) ^ (uint8_t)(i * 37); }
    if (fd >= 0) dv_close(fd);
    rnd[6] = (uint8_t)((rnd[6] & 0x0F) | 0x40); rnd[8] = (uint8_t)((rnd[8] & 0x3F) | 0x80);         /* version 4 GUIDs */
    rnd[22] = (uint8_t)((rnd[22] & 0x0F) | 0x40); rnd[24] = (uint8_t)((rnd[24] & 0x3F) | 0x80);
    uint64_t lba = 0, n = 0;
    const char *why = bs_fresh_data(mk_rw, d->n, rnd, label, &lba, &n);
    if (!why && vfs_ioctl(mk_f, MKFS_BLKRRPART, 0)) why = "the new partition table could not be read again";
    vfs_close(mk_f);
    mk_f = 0;
    if (why) { p_dprintf(2, "storage: drive %d: %s\n", d->num, why); klog(KLOG_ERR, "storage: drive %d: %s", d->num, why); return 1; }
    part_name(d->dev, 1, pdev, sizeof pdev);
    struct vfs_stat st;
    vfs_file *pf = vfs_stat(pdev, &st) ? 0 : vfs_open(pdev, O_RDWR, 0, &rc);
    if (!pf) { p_dprintf(2, "storage: %s did not appear\n", pdev); return 1; }
    rc = vfs_ioctl(pf, MKFS_BLKROSET, &ro);
    struct mkfs_target t = { pf, n };
    struct mkfs_opts o = { label, 1, mk_progress };
    uint64_t t0 = clock_ms();
    if (!rc) rc = mkfs_ext4_file(&t, &o);
    vfs_ioctl(pf, MKFS_BLKFLSBUF, 0);
    vfs_close(pf);
    p_printf("\n");
    if (rc) { p_dprintf(2, "storage: formatting %s failed: %s\n", pdev, kstrerror(rc)); klog(KLOG_ERR, "storage: drive %d: the format failed: %s", d->num, kstrerror(rc)); return 1; }
    size_str(n * 512, sz, sizeof sz);
    klog(KLOG_NOTICE, "storage: drive %d is a storage drive: ext4, %s, formatted in %llu ms", d->num, sz, (unsigned long long)(clock_ms() - t0));
    scan();
    d = find_drive(id);
    struct vol *nv = 0;
    for (int j = 0; d && j < d->nv; j++) if (!strcmp(d->v[j].dev, pdev + 5)) nv = &d->v[j];
    if (!nv || !nv->uuid[0] || mount_vol(d, nv, 1) || !nv->mnt[0]) { p_dprintf(2, "storage: the new volume could not be mounted\n"); return 1; }
    p_printf("Done: drive %d is storage now, at %s (%s).\n", d->num, nv->mnt, nv->rw ? "read-write" : "read only");
    return nv->rw ? 0 : 1;
}

static int keep_main(const char *id, int on)
{
    struct drv *d = find_drive(id);
    if (!d) { p_dprintf(2, "storage: no internal drive is %s (storage list shows them)\n", id); return 2; }
    if (!on) {
        int r = conf_put("drive", id, 0);
        if (r) { cmd_err("storage", CONF, r); return 1; }
        klog(KLOG_NOTICE, "storage: drive %d is not a storage drive any more", d->num);
        p_printf("Drive %d is not a storage drive any more. What is open for writing stays so until the next start.\n", d->num);
        return 0;
    }
    const char *no = refusal(d);
    if (no) { p_dprintf(2, "storage: drive %d: %s\n", d->num, no); return 1; }
    for (int j = 0; j < d->nv; j++)
        if (!strcmp(d->v[j].fs, "ntfs")) { p_dprintf(2, "storage: drive %d has NTFS on it: its own switch in Settings > Storage decides\n", d->num); return 1; }
    int r = conf_put("drive", id, 1);
    if (r) { cmd_err("storage", CONF, r); return 1; }
    scan();
    d = find_drive(id);
    if (!d || strcmp(d->state, "yes")) { p_dprintf(2, "storage: the kernel does not open drive %d: %s\n", d ? d->num : 0, d ? d->state : "gone"); return 1; }
    for (int j = 0; j < d->nv; j++) {                                  /* read only so far: again, for writing */
        struct vol *v = &d->v[j];
        if (v->mnt[0] && !v->rw && !unmount_vol(v)) mount_vol(d, v, 0);
    }
    klog(KLOG_NOTICE, "storage: drive %d is a storage drive as it is", d->num);
    p_printf("Drive %d is a storage drive: DeviOS writes its ext4, XFS and FAT volumes.\n", d->num);
    return 0;
}

static int at_start_main(const char *uuid, int on)
{
    int r = conf_put("nomount", uuid, !on);
    if (r) { cmd_err("storage", CONF, r); return 1; }
    for (int i = 0; i < nd; i++)
        for (int j = 0; j < D[i].nv; j++) {
            struct vol *v = &D[i].v[j];
            if (v->skip || !same_uuid(v->uuid, uuid)) continue;
            if (on) return mount_vol(&D[i], v, 0) ? 1 : 0;
            r = unmount_vol(v);
            if (r == -EBUSY) { p_dprintf(2, "storage: %s is busy (files are open) or not a /media volume\n", v->mnt); return 1; }
            say(&D[i], v, "not mounted at the start");
            return r ? 1 : 0;
        }
    return 0;
}

int storage_main(int argc, char **argv)
{
    const char *verb = argc > 1 ? argv[1] : "list";
    int r = scan();
    if (r == -ENOSYS) { p_dprintf(2, "storage: this needs a newer system core (a restart after the update)\n"); return 1; }
    tty_out = 1;
    if (!strcmp(verb, "list")) return list_main();
    if (!strcmp(verb, "volumes")) return volumes_main();
    if (!strcmp(verb, "mount")) {
        int boot = argc > 2 && !strcmp(argv[2], "--boot"), bad = mount_all(boot);
        for (int i = 0; boot && i < 2; i++) {                           /* a drive whose driver comes late */
            dv_sleep_ms(15000);
            scan();
            bad = mount_all(1);
        }
        return bad ? 1 : 0;
    }
    if (!strcmp(verb, "make") && argc >= 4) {
        const char *confirm = 0;
        for (int i = 4; i + 1 < argc; i++) if (!strcmp(argv[i], "--confirm")) { confirm = argv[i + 1]; tty_out = 0; }
        return make_main(argv[2], argv[3], confirm);
    }
    if ((!strcmp(verb, "keep") || !strcmp(verb, "forget")) && argc == 3) return keep_main(argv[2], verb[0] == 'k');
    if (!strcmp(verb, "at-start") && argc == 4 && (!strcmp(argv[3], "on") || !strcmp(argv[3], "off"))) return at_start_main(argv[2], argv[3][1] == 'n');
    p_dprintf(2, "usage: storage [list] | volumes | mount | make 'MODEL|SERIAL' LABEL | keep 'MODEL|SERIAL' | forget 'MODEL|SERIAL' | at-start UUID on|off\n");
    return 2;
}
