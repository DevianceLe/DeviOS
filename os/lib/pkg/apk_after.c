/* apk_after.c -- what has to be made again after a change of Alpine's programs.  DeviOS does not run the scripts
 * that packages bring; two lists they would make are needed by many programs, so DeviOS makes them itself, with glib's and
 * the desktop's own tools (package alpine-base):
 *
 *   schemas   the settings of GNOME's and GTK's programs.  Without it they stop at the start ("schema ... is not installed").
 *   mime      which kind of file is what.  Without it a viewer can't tell a picture from a letter.
 *
 * They go to /usr/local/share, where programs look first: the ones in /usr/share are DeviOS's files (alpine-base) and stay.
 * What has to be made is written down (A_AFTER) before the change begins, so a power cut in between only makes it later:
 * apk_recover() does it at the next start.  A tool that fails is not tried for ever; the program is installed all the same.
 * Only ring 3 (dv-software). */
#include "apk_int.h"
#include "update_int.h"
#include "debug.h"
#include "proc.h"
#include "task.h"
#include "clock.h"
#include "dvsys.h"

#define A_AFTER  A_ROOT "/after"
#define LOCAL    "/usr/local/share"
#define SCHEMAS  "/usr/share/glib-2.0/schemas"
#define MIMES    "/usr/share/mime/packages"

/* is a file below dir among the journal's lines? */
static int below(const char *jr, size_t n, const char *dir)
{
    size_t l = strlen(dir);
    for (size_t i = 0; i + l + 2 < n; i++) if (jr[i] == '\t' && jr[i + 1] == '/' && !memcmp(jr + i + 1, dir, l) && jr[i + 1 + l] == '/') return 1;
    return 0;
}
static int there(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st); }
/* is there something in dir that is not DeviOS's? */
static int others(const char *dir)
{
    char *names = 0, p[VFS_PATH_MAX];
    int n = upd_dir_names(dir, &names), yes = apk_owns_load() != 0;     /* no list: nobody knows */
    const char *s = names;
    for (int i = 0; i < n && !yes; i++, s += strlen(s) + 1) {
        ksnprintf(p, sizeof p, "%s/%s", dir, s);
        yes = !apk_owned(p);
    }
    kmfree(names);
    return yes;
}
static int note(const char *t)
{
    int rc = t[0] ? vfs_write_all(A_AFTER ".tmp", t, strlen(t)) : 0;
    return rc || !t[0] ? rc : vfs_rename(A_AFTER ".tmp", A_AFTER);
}

/* the journal of a change is ready and not yet begun: write down what it will need */
int apk_after_note(const char *jr, size_t n)
{
    char t[64] = "";
    if (there(A_AFTER)) strlcpy(t, "schemas\nmime\n", sizeof t);        /* one before it was cut off: all of it */
    else {
        if (below(jr, n, SCHEMAS)) strlcat(t, "schemas\n", sizeof t);
        if (below(jr, n, MIMES) || (below(jr, n, "/usr/share/applications") && !there(LOCAL "/mime/mime.cache") && !there("/usr/share/mime/mime.cache")))
            strlcat(t, "mime\n", sizeof t);
    }
    return note(t);
}
int apk_after_pending(void) { return there(A_AFTER); }

/* DeviOS's own files are others now: a list of ours still has what DeviOS's had before, and programs would find that first
 * (a newer GTK stops when a setting is missing in it).  apk_recover() then makes them again */
int apk_after_base(void)
{
    char t[64] = "";
    if (there(LOCAL "/glib-2.0/schemas/gschemas.compiled") || others(SCHEMAS)) strlcat(t, "schemas\n", sizeof t);
    if (there(LOCAL "/mime/mime.cache") || others(MIMES) || others("/usr/share/applications")) strlcat(t, "mime\n", sizeof t);
    return note(t);
}

/* one of the tools, at most a minute; what it says is of no use to anybody.  1: it did its work */
static int tool(const char *what, char *const av[])
{
    static char *const env[] = { (char *)"PATH=/usr/bin:/bin", (char *)"HOME=/", (char *)"PKGSYSTEM_ENABLE_FSYNC=0", 0 };
    struct proc_spawn_opts o;
    uint64_t t = clock_ms();
    int st = 0, w = 0;
    if (!there(av[0])) { klog(KLOG_NOTICE, "apk: %s can't be made here (no %s)", what, av[0]); return 0; }
    int nul = dv_open("/dev/null", 02 | DV_O_CLOEXEC, 0);
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = nul >= 0 ? nul : -1;
    o.flags = PROC_SPAWN_NO_TTY;
    int pid = proc_spawn(av[0], av, env, &o);
    if (nul >= 0) dv_close(nul);
    if (pid <= 0) { klog(KLOG_WARN, "apk: %s can't be made (%s)", what, kstrerror(pid)); return 0; }
    while (!(w = proc_wait(pid, &st, PROC_WNOHANG))) {
        if (clock_ms() - t > 60000) { dv_kill(pid, 9); proc_wait(pid, &st, 0); w = -1; break; }
        task_sleep_ms(20);
    }
    if (w == pid && PROC_WIFEXITED(st) && !PROC_WEXITSTATUS(st)) { klog(KLOG_NOTICE, "apk: made %s again (%d ms)", what, (int)(clock_ms() - t)); return 1; }
    klog(KLOG_WARN, "apk: %s could not be made (status %x)", what, st);
    return 0;
}

/* the caller holds the updater's lock, and no change is half done */
void apk_after_run(void)
{
    static char *const schemas[] = { (char *)"/usr/bin/glib-compile-schemas", (char *)"--targetdir=" LOCAL "/glib-2.0/schemas", (char *)SCHEMAS, 0 };
    static char *const mime[] = { (char *)"/usr/bin/update-mime-database", (char *)LOCAL "/mime.new", 0 };
    void *d = 0;
    size_t n = 0;
    vfs_unlink(A_AFTER ".tmp");
    if (vfs_read_all(A_AFTER, &d, &n, 256)) return;
    if (strstr(d, "schemas")) {
        if (!others(SCHEMAS)) vfs_unlink(LOCAL "/glib-2.0/schemas/gschemas.compiled");      /* DeviOS's own list has them all */
        else if (!vfs_mkdir_p(LOCAL "/glib-2.0/schemas", 0755)) tool("the programs' settings", schemas);
    }
    /* always in a new folder: programs that run have the old lists until the new ones are whole, and the tool can't renew
     * its own folder on XFS (it changes a folder while it reads it, and DeviOS answers that with an error) */
    if (strstr(d, "mime") && !vfs_mkdir_p(LOCAL, 0755)) {
        upd_rm_tree(LOCAL "/mime.new");
        if (!vfs_mkdir(LOCAL "/mime.new", 0755) && !vfs_symlink(MIMES, LOCAL "/mime.new/packages") && tool("the kinds of files", mime)) {
            vfs_sync();
            upd_rm_tree(LOCAL "/mime.old");
            vfs_rename(LOCAL "/mime", LOCAL "/mime.old");
            vfs_rename(LOCAL "/mime.new", LOCAL "/mime");
        }
        upd_rm_tree(LOCAL "/mime.new");
        upd_rm_tree(LOCAL "/mime.old");
    }
    kmfree(d);
    vfs_sync();
    vfs_unlink(A_AFTER);
}
