/* pg_storage.c -- Storage: how full each drive is, what takes the room, and the leftover downloads. */
#include "set.h"
#include "devupd.h"
enum { ID_DRIVE = 1, ID_PART, ID_CLEAN };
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
static void enter(int on) { if (on && !busy) busy = job_work(measure, measured, 0) == 0; }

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
        ksnprintf(s, sizeof s, "%s free of %s (%s, %s)", b, a, m[i].source, m[i].fstype);
        f_bar(!strcmp(m[i].target, "/") ? "This computer" : m[i].target, s, (int)((all - fr) / (all / 1000 + 1)));
    }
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
    (void)arg; (void)v;
    if (id != ID_CLEAN) return;
    size_text(used[3], a, sizeof a);
    ksnprintf(m, sizeof m, "Remove %s of used downloads? They cannot be brought back, only downloaded again.", a);
    ask("Clean up", m, "Remove", do_clean, 0);
}
const struct page pg_storage = { "storage", "Storage", G_DISK, "storage disk drive space full free clean cleanup temporary cache files", build, event, enter };
