/* pg_storage.c -- Storage: how full each drive is, what takes the room, and the leftover downloads.
 * ntfs: Windows' drives (the add-on ntfs.ko, /proc/ntfs): changes to each one are off until the owner allows them here,
 * with a warning; an EFI system partition and a drive holding a cachyos folder are never writable (shown, no switch).
 * storage: the computer's other internal drives (`storage volumes`, user/sys/storage.c): "Mount at start" for each volume,
 * and "Use this drive for storage", which erases a whole drive after its contents were shown and its model or ERASE typed. */
#include "set.h"
#include "devupd.h"
enum { ID_DRIVE = 1, ID_PART, ID_CLEAN, ID_NTFS, ID_VOL, ID_MAKE, ID_DSTATE };
static const char *const cache[2] = { "/var/cache/dvpkg", "/var/cache/devios-update" };      /* the updater's and the catalog's downloads */
static const struct { const char *path, *name; } part[] = {
    { "/home", "Your files" }, { "/usr", "DeviOS and programs" }, { "/var/lib/dvpkg/previous", "The build before, to go back to" },
    { "/var/cache/dvpkg", "Downloads that are used up" }, { "/var/log", "Logs" }, { "/tmp", "Files of running programs" } };
#define NPART ((int)KARRAY_SIZE(part))
static uint64_t used[NPART];
static int busy, known, cleaning;

/* the bytes under p; with rm the files go (never the folders, never through a link) */
static uint64_t walk(const char *p, int depth, int rm)
{
    struct vfs_stat st;
    struct vfs_dirent de;
    uint64_t sum = 0;
    int e = 0;
    if (depth > 24) return 0;
    vfs_file *d = vfs_open(p, O_RDONLY | O_DIRECTORY, 0, &e);
    char *f = kmalloc(1024);
    while (d && f && vfs_readdir(d, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if (ksnprintf(f, 1024, "%s/%s", p, de.name) >= 1024 || vfs_lstat(f, &st)) continue;
        if (S_ISDIR(st.mode)) sum += walk(f, depth + 1, rm);
        else if (S_ISREG(st.mode)) { if (!rm || !vfs_unlink(f)) sum += st.blocks * 512; }
    }
    if (d) vfs_close(d);
    kmfree(f);
    return sum;
}
static void measure(struct job *j) { (void)j; for (int i = 0; i < NPART; i++) used[i] = walk(part[i].path, 0, 0); used[3] += walk(cache[1], 0, 0); }
static void measured(struct job *j) { (void)j; busy = 0; known = 1; }
static void st_read(void);
static void enter(int on) { if (on && !busy) busy = job_work(measure, measured, 0) == 0; if (on) st_read(); }

/* no update may run meanwhile: the updater's own lock, held as long as the file is open */
static int locked(void)
{
    struct dvupd_hdr h = { DVU_LOCK, 0 };
    struct dvupd_rep r = { -EIO, 0 };
    int fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd == -ENOENT ? -1000 : fd;              /* no updater: nobody to wait for */
    if (dv_write(fd, &h, sizeof h) != (long)sizeof h || dv_read(fd, &r, sizeof r) != (long)sizeof r || r.rc) { dv_close(fd); return r.rc ? r.rc : -EIO; }
    return fd;
}
static void clean(struct job *j)
{
    int fd = locked();
    if (fd < 0 && fd != -1000) { j->rc = fd; return; }
    uint64_t n = walk(cache[0], 0, 1) + walk(cache[1], 0, 1);
    j->arg = (int)(n >> 20);
    if (fd >= 0) {
        struct dvupd_hdr h = { DVU_UNLOCK, 0 };
        struct dvupd_rep r;
        if (dv_write(fd, &h, sizeof h) == (long)sizeof h) dv_read(fd, &r, sizeof r);
        dv_close(fd);
    }
}
static void cleaned(struct job *j)
{
    cleaning = 0;
    klog(KLOG_INFO, "settings: clean up %d MB, %d", j->arg, j->rc);
    if (j->rc == -EBUSY) ui_message_box(set_win, "Storage", "An update is running and needs these files. Try again when it is done.", UI_ICON_WARNING, 0, 0, 0);
    else if (j->rc) say_error("The files could not be removed.", j->rc);
    enter(1);
}
/* ------------------------------------------------------------ Windows' drives (NTFS) */
#define NTFS_PROC "/proc/ntfs"
#define NTFS_CONF "/etc/devios/ntfs-write"
static struct ntv { char dev[16], mode[4], sw[8], serial[20], label[100], why[120]; } ntv[8];
static int nntv, ntfs_busy;

/* /proc/ntfs: "device mount ro|rw never|off|on serial label reason", split by tabs */
static void ntfs_read(void)
{
    char *t = rd(NTFS_PROC, 16384), *l = t;
    nntv = 0;
    while (l && *l && nntv < 8) {
        char *e = strchr(l, '\n'), *f[7];
        if (e) *e = 0;
        int k = 0;
        for (char *p = l; k < 7; k++) { f[k] = p; p = p ? strchr(p, '\t') : 0; if (p) *p++ = 0; }
        if (f[6]) {
            struct ntv *v = &ntv[nntv++];
            strlcpy(v->dev, f[0], sizeof v->dev); strlcpy(v->mode, f[2], sizeof v->mode); strlcpy(v->sw, f[3], sizeof v->sw);
            strlcpy(v->serial, f[4], sizeof v->serial); strlcpy(v->label, f[5], sizeof v->label); strlcpy(v->why, f[6], sizeof v->why);
        }
        l = e ? e + 1 : 0;
    }
    kmfree(t);
}
static void ntfs_name(const struct ntv *v, char *out, size_t cap) { ksnprintf(out, cap, "%s (%s)", v->label[0] ? v->label : "Windows drive", v->dev); }

/* the switch: the serial's line in /etc/devios/ntfs-write, then ntfs.ko mounts the drive again */
static struct ntv ntfs_job;                               /* what the job works on: ntv changes every second */
static void ntfs_set(struct job *j)
{
    const struct ntv *v = &ntfs_job;
    int on = j->arg >> 3;
    char *old = rd(NTFS_CONF, 16384), *nw = kmalloc(16384 + 64), cmd[40];
    size_t k = 0;
    if (!nw) { kmfree(old); j->rc = -ENOMEM; return; }
    nw[0] = 0;
    for (char *l = old; l && *l;) {                       /* every other line stays */
        char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        if (n && !(strstr(l, v->serial) && strstr(l, v->serial) < l + n) && k + n + 2 < 16384) { memcpy(nw + k, l, n); k += n; nw[k++] = '\n'; }
        l = e ? e + 1 : 0;
    }
    if (on) k += (size_t)ksnprintf(nw + k, 16384 + 64 - k, "allow %s\n", v->serial);
    nw[k] = 0;
    j->rc = save(NTFS_CONF, nw, 0644);
    kmfree(old);
    kmfree(nw);
    ksnprintf(cmd, sizeof cmd, "remount %s", v->dev);
    if (!j->rc) j->rc = wr(NTFS_PROC, cmd);
}
static void ntfs_done(struct job *j)
{
    ntfs_busy = 0;
    klog(KLOG_INFO, "settings: ntfs %s %d", (j->arg >> 3) ? "allow" : "deny", j->rc);
    if (j->rc == -EBUSY) ui_message_box(set_win, "Windows drive", "Files on this drive are open. Close them, then try again.", UI_ICON_WARNING, 0, 0, 0);
    else if (j->rc) say_error("The drive could not be mounted again.", j->rc);
    form_refresh();
}
static void ntfs_go(int arg)
{
    if (ntfs_busy || (arg & 7) >= nntv) return;
    ntfs_job = ntv[arg & 7];
    ntfs_busy = job_work(ntfs_set, ntfs_done, arg) == 0;
}

static void ntfs_build(void)
{
    char name[160], note[200];
    ntfs_read();
    if (!nntv) return;
    f_head("Windows drives (NTFS)");
    f_note("DeviOS reads Windows' drives. Changes to a drive are off until you allow them here.");
    for (int i = 0; i < nntv; i++) {
        const struct ntv *v = &ntv[i];
        ntfs_name(v, name, sizeof name);
        if (!strcmp(v->sw, "never")) { f_state(ID_NTFS, name, v->why[0] ? v->why : "never writable"); continue; }
        char label[200];
        ksnprintf(label, sizeof label, "Allow changes to %s", name);
        if (!strcmp(v->mode, "rw")) strlcpy(note, "Changes are allowed now.", sizeof note);
        else if (!strcmp(v->sw, "on")) ksnprintf(note, sizeof note, "Allowed, but read only now: %s.", v->why);
        else strlcpy(note, "Read only.", sizeof note);
        f_switch(ID_NTFS, i, label, note, !strcmp(v->sw, "on"));
        f_off(ntfs_busy);
    }
}
static void ntfs_event(int i, int on)
{
    char name[160], m[400];
    if (i < 0 || i >= nntv || !strcmp(ntv[i].sw, "never")) return;
    if (!on) { ntfs_go(i); return; }
    ntfs_name(&ntv[i], name, sizeof name);
    ksnprintf(m, sizeof m, "DeviOS's NTFS writing is new. A fault could damage files on %s, and Windows may then have to check the drive. "
              "Keep a copy of what matters. Never allow it while Windows is hibernated. Allow changes?", name);
    ask("Allow changes to a Windows drive", m, "Allow", ntfs_go, i | 8);
}

/* ------------------------------------------------------------ the other internal drives (storage) */
#define STORAGE "/usr/bin/storage"
#define SD_MAX 12
#define SV_MAX 48
static struct sdrv { int num, win; char dev[16], model[48], serial[24], state[96]; uint64_t n; } sd[SD_MAX];
static struct svol { int num, no, at, win; char dev[16], kind[40], fs[8], uuid[48], label[40], mnt[128], mode[4]; uint64_t n; } sv[SV_MAX];
static int nsd, nsv, st_busy, st_reading, st_known;
static char mk_label[20];

static void st_parse(const char *out)
{
    char *t = out ? kmalloc(strlen(out) + 1) : 0, *f[14];
    nsd = nsv = 0;
    if (!t) return;
    memcpy(t, out, strlen(out) + 1);
    for (char *l = t; l && *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        int k = 0;
        for (char *p = l; k < 14; k++) { f[k] = p; p = p ? strchr(p, '\t') : 0; if (p) *p++ = 0; }
        if (!strcmp(f[0], "drive") && f[7] && nsd < SD_MAX) {
            struct sdrv *d = &sd[nsd++];
            d->num = (int)kstrtol(f[1], 0, 10);
            strlcpy(d->dev, f[2], sizeof d->dev); strlcpy(d->model, f[3], sizeof d->model); strlcpy(d->serial, f[4], sizeof d->serial);
            d->n = kstrtoull(f[5], 0, 10);
            strlcpy(d->state, f[6], sizeof d->state);
            d->win = (int)kstrtol(f[7], 0, 10);
        } else if (!strcmp(f[0], "vol") && f[13] && nsv < SV_MAX) {
            struct svol *v = &sv[nsv++];
            v->num = (int)kstrtol(f[1], 0, 10); v->no = (int)kstrtol(f[2], 0, 10);
            strlcpy(v->dev, f[3], sizeof v->dev);
            v->n = kstrtoull(f[4], 0, 10);
            strlcpy(v->kind, f[5], sizeof v->kind); strlcpy(v->fs, f[6], sizeof v->fs); strlcpy(v->uuid, f[7], sizeof v->uuid);
            strlcpy(v->label, f[8], sizeof v->label); strlcpy(v->mnt, f[9], sizeof v->mnt); strlcpy(v->mode, f[10], sizeof v->mode);
            v->at = (int)kstrtol(f[11], 0, 10); v->win = (int)kstrtol(f[12], 0, 10);
        }
        l = e ? e + 1 : 0;
    }
    kmfree(t);
}
static void st_got(struct job *j) { st_reading = 0; if (j->rc == 0) { st_parse(j->out); st_known = 1; } form_refresh(); }
static uint64_t st_at;
static void st_read(void) { if (!st_reading && exists(STORAGE)) { st_at = clock_ms(); st_reading = job_run(st_got, 0, STORAGE, "volumes", 0, 0, 0) == 0; } }

static const char *fs_name(const char *fs) { return !strcmp(fs, "ntfs") ? "NTFS" : !strcmp(fs, "vfat") ? "FAT" : !strcmp(fs, "xfs") ? "XFS" : !strcmp(fs, "ext4") ? "ext4" : 0; }
static void vol_name(const struct svol *v, char *b, size_t cap)
{
    char sz[24];
    size_text(v->n * 512, sz, sizeof sz);
    if (strcmp(v->label, "-")) ksnprintf(b, cap, "%s (%s %s)", v->label, sz, fs_name(v->fs) ? fs_name(v->fs) : "");
    else if (v->no) ksnprintf(b, cap, "Part %d (%s %s)", v->no, sz, fs_name(v->fs) ? fs_name(v->fs) : "");
    else ksnprintf(b, cap, "The whole drive (%s %s)", sz, fs_name(v->fs) ? fs_name(v->fs) : "");
}
/* what a drive holds, in plain words, for the question before it is erased */
static void drive_text(const struct sdrv *d, char *b, size_t cap)
{
    char sz[24], one[160];
    size_t k;
    size_text(d->n * 512, sz, sizeof sz);
    k = (size_t)ksnprintf(b, cap, "Drive %d (%s, %s) holds: ", d->num, d->model, sz);
    int any = 0;
    for (int i = 0; i < nsv && k < cap; i++) {
        const struct svol *v = &sv[i];
        if (v->num != d->num) continue;
        size_text(v->n * 512, sz, sizeof sz);
        if (fs_name(v->fs)) ksnprintf(one, sizeof one, "%s%s%s%s %s", fs_name(v->fs), strcmp(v->label, "-") ? " \"" : "", strcmp(v->label, "-") ? v->label : "",
                                      strcmp(v->label, "-") ? "\"" : "", sz);
        else ksnprintf(one, sizeof one, "%s %s", strcmp(v->kind, "-") ? v->kind : "unknown", sz);
        k += (size_t)ksnprintf(b + k, cap - k, "%s%s", any++ ? "; " : "", one);
    }
    if (!any && k < cap) k += (size_t)ksnprintf(b + k, cap - k, "nothing DeviOS can read");
    if (d->win && k < cap) k += (size_t)ksnprintf(b + k, cap - k, ". Windows is on it");
    if (k < cap) ksnprintf(b + k, cap - k, ". EVERYTHING ON IT WILL BE ERASED.");
}

static void storage_build(void)
{
    char name[200], note[240], sz[24];
    if (!st_known) return;
    int shown = 0;
    if (clock_ms() - st_at > 15000) st_read();                     /* a volume mounted meanwhile (the boot job), a switch elsewhere */
    for (int i = 0; i < nsd; i++) {
        const struct sdrv *d = &sd[i];
        if (!strncmp(d->state, "DeviOS starts", 13) || !strncmp(d->state, "the running system", 18)) continue;
        if (!shown++) {
            f_head("Other drives in this computer");
            f_note("Their volumes are mounted at every start, in /media. ext4, XFS and FAT are written on a storage drive; NTFS as its switch above says.");
        }
        size_text(d->n * 512, sz, sizeof sz);
        ksnprintf(name, sizeof name, "Drive %d: %s, %s", d->num, d->model, sz);
        const char *st = !strcmp(d->state, "yes") ? "Storage drive: DeviOS writes it" : !strcmp(d->state, "can") ? (d->win ? "Windows is on it" : "Read only for DeviOS") : d->state;
        f_state(ID_DSTATE, name, st);
        for (int j = 0; j < nsv; j++) {
            const struct svol *v = &sv[j];
            if (v->num != d->num || !fs_name(v->fs)) continue;
            vol_name(v, name, sizeof name);
            if (v->win > 0) { f_state(ID_DSTATE, name, v->win == 2 ? "Windows (C:): not mounted" : "Windows' start files: not mounted"); continue; }
            if (strcmp(v->mnt, "-")) ksnprintf(note, sizeof note, "In %s, %s.", v->mnt, !strcmp(v->mode, "rw") ? "read-write" : "read only");
            else strlcpy(note, v->at ? "Not mounted now." : "Not mounted.", sizeof note);
            char label[240];
            ksnprintf(label, sizeof label, "Mount %s at start", name);
            f_switch(ID_VOL, j, label, note, v->at);
            f_off(st_busy || strncmp(v->mnt, "/mnt/", 5) == 0);
        }
        if ((!strcmp(d->state, "can") || !strcmp(d->state, "yes")) && !d->win) {
            f_button(ID_MAKE, i, "Use this drive for storage", "Erases everything on it and makes one ext4 volume for files, mounted at every start.", "Use for storage...");
            f_busy(st_busy);
        } else f_state(ID_DSTATE, "Use this drive for storage", d->win ? "No: Windows is on it" : "No: this drive is protected");
    }
}

/* "Use this drive for storage": what it holds, a name, the model or ERASE typed; then `storage make` */
static int mk_drive = -1;
static char mk_typed[64], mk_id[80];                    /* the drive as MODEL|SERIAL, taken when it was chosen (sd[] is read again meanwhile) */
static void mk_work(struct job *j)
{
    strlcpy(j->argv[2], mk_id, sizeof j->argv[0]);
    strlcpy(j->argv[0], STORAGE, sizeof j->argv[0]);
    strlcpy(j->argv[1], "make", sizeof j->argv[0]);
    strlcpy(j->argv[3], mk_label, sizeof j->argv[0]);
    strlcpy(j->argv[4], "--confirm", sizeof j->argv[0]);
    strlcpy(j->argv[5], mk_typed, sizeof j->argv[0]);
    j->argc = 6;
    run_wait(j);
}
static void mk_done(struct job *j)
{
    st_busy = 0;
    klog(KLOG_INFO, "settings: storage make %d", j->rc);
    if (j->rc) {
        char m[400], *last = j->out, *p;
        for (p = j->out; p && *p; p++) if (*p == '\n' && p[1]) last = p + 1;
        ksnprintf(m, sizeof m, "The drive was not made a storage drive. %s", last ? last : "");
        ui_message_box(set_win, "Storage", m, UI_ICON_WARNING, 0, 0, 0);
    } else ui_message_box(set_win, "Storage", "The drive is a storage drive now. Its volume is in /media and is mounted at every start.", UI_ICON_INFO, 0, 0, 0);
    st_read();
}
static int label_fine(const char *l)
{
    size_t n = strlen(l);
    if (!n || n > 16 || l[0] == '.' || l[0] == '-') return 0;
    for (; *l; l++) if (!((*l >= 'a' && *l <= 'z') || (*l >= 'A' && *l <= 'Z') || (*l >= '0' && *l <= '9') || *l == '-' || *l == '_' || *l == '.')) return 0;
    return 1;
}
static void mk_confirmed(const char *text, int i)
{
    if (i != mk_drive || i < 0 || i >= nsd) return;
    if (strcmp(text, "ERASE") && strcmp(text, sd[i].model)) { ui_message_box(set_win, "Storage", "Nothing was changed.", UI_ICON_INFO, 0, 0, 0); return; }
    char id[80];
    ksnprintf(id, sizeof id, "%s|%s", sd[i].model, sd[i].serial);
    if (strcmp(id, mk_id)) { ui_message_box(set_win, "Storage", "The drives changed meanwhile. Nothing was changed.", UI_ICON_INFO, 0, 0, 0); return; }
    strlcpy(mk_typed, text, sizeof mk_typed);
    st_busy = job_work(mk_work, mk_done, i) == 0;
    form_refresh();
}
static void mk_named(const char *text, int i)
{
    char m[240];
    if (i != mk_drive || i < 0 || i >= nsd) return;
    if (!label_fine(text)) { ui_message_box(set_win, "Storage", "The name is 1 to 16 letters, digits, - _ or . (no spaces).", UI_ICON_WARNING, 0, 0, 0); return; }
    strlcpy(mk_label, text, sizeof mk_label);
    ksnprintf(m, sizeof m, "To erase drive %d, type its model (%s) or ERASE:", sd[i].num, sd[i].model);
    ask_text("Erase the drive", m, "", 0, mk_confirmed, i);
}
static void mk_asked(int i) { if (i == mk_drive) ask_text("Use this drive for storage", "A name for the new volume (it is in /media under this name):", "Storage", 0, mk_named, i); }
static void mk_start(int i)
{
    char m[900];
    if (i < 0 || i >= nsd || st_busy) return;
    mk_drive = i;
    ksnprintf(mk_id, sizeof mk_id, "%s|%s", sd[i].model, sd[i].serial);
    drive_text(&sd[i], m, sizeof m);
    ask("Use this drive for storage", m, "Erase...", mk_asked, i);
}
static void at_done(struct job *j) { st_busy = 0; klog(KLOG_INFO, "settings: storage at-start %d", j->rc); if (j->rc) say_error("The volume could not be mounted or unmounted. Close its files and try again.", -EBUSY); st_read(); }
static void vol_event(int j, int on)
{
    if (j < 0 || j >= nsv || st_busy || !strcmp(sv[j].uuid, "-")) return;
    st_busy = job_run(at_done, j, STORAGE, "at-start", sv[j].uuid, on ? "on" : "off", 0) == 0;
}

static void build(void)
{
    static struct vfs_mountinfo m[16];
    char a[24], b[24], s[160];
    struct vfs_statfs fs;
    int n = vfs_mounts(m, 16);
    f_head("Drives");
    for (int i = 0; i < n; i++) {
        if (strcmp(m[i].target, "/") && strncmp(m[i].target, "/mnt", 4) && strncmp(m[i].target, "/media", 6) && strncmp(m[i].source, "/dev/", 5)) continue;
        if (vfs_statfs(m[i].target, &fs) || !fs.blocks) continue;
        uint64_t all = fs.bsize * fs.blocks, fr = fs.bsize * fs.bfree;
        size_text(all, a, sizeof a);
        size_text(fr, b, sizeof b);
        ksnprintf(s, sizeof s, "%s free of %s (%s, %s)", b, a, m[i].fstype, m[i].flags & VFS_MNT_RDONLY ? "read only" : "read-write");
        const char *nm = strrchr(m[i].target, '/');
        f_bar(!strcmp(m[i].target, "/") ? "This computer" : nm && nm[1] ? nm + 1 : m[i].target, s, (int)((all - fr) / (all / 1000 + 1)));
    }
    ntfs_build();
    storage_build();
    f_head("What takes the room");
    for (int i = 0; i < NPART; i++) {
        size_text(used[i], a, sizeof a);
        f_item(ID_PART, i, 0, part[i].name, part[i].path, known ? a : "Counting...", 0, 0, 0);
    }
    f_head("Clean up");
    f_button(ID_CLEAN, 0, "Remove downloads that are used up", "Installed programs and your files stay. What is needed again is downloaded again.", "Remove");
    f_busy(cleaning);
    f_off(known && !used[3]);
}
static void do_clean(int a) { (void)a; cleaning = job_work(clean, cleaned, 0) == 0; }
static void event(int id, int arg, int v)
{
    char a[24], m[200];
    if (id == ID_NTFS) { ntfs_event(arg, v); return; }
    if (id == ID_VOL) { vol_event(arg, v); return; }
    if (id == ID_MAKE) { mk_start(arg); return; }
    if (id != ID_CLEAN) return;
    size_text(used[3], a, sizeof a);
    ksnprintf(m, sizeof m, "Remove %s of used downloads? They cannot be brought back, only downloaded again.", a);
    ask("Clean up", m, "Remove", do_clean, 0);
}
const struct page pg_storage = { "storage", "Storage", G_DISK, "storage disk drive drives space full free clean cleanup temporary cache files ntfs windows changes write mount erase format data", build, event, enter };
