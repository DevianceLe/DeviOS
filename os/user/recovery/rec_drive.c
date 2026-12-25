/* rec_drive.c -- Recovery's check and repair of the drive itself, an ext4 one: e2fsck (package drive-check,
 * data/usr/lib/drive-check/README).  An XFS drive has no such program here.
 *
 * The drive that is looked at is the one everything runs from, so, as Linux does it at a start: all writing is held back
 * (linux.ko's /proc/devctl, "drive-ro on": what waits is written, then the root is read-only), e2fsck runs from a copy in
 * memory, and
 *   nothing changed       writing goes on
 *   e2fsck mended it      the drive stays read-only until the restart, because what the kernel remembers of it is old */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "dvsys.h"

#define FROM "/usr/lib/drive-check/"
#define SAID_MAX 60000

static int held;                         /* the drive is read-only until the restart */

int rec_ctl(const char *s)
{
    int fd = dv_open("/proc/devctl", DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, s, strlen(s));
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}

/* what "/" is mounted from and as what; 1: it is a drive */
int rec_root(char *dev, size_t dcap, char *fs, size_t fcap, int *ro)
{
    void *d = 0;
    size_t n = 0;
    dev[0] = fs[0] = 0;
    if (ro) *ro = 0;
    if (vfs_read_all("/proc/mounts", &d, &n, 16384) || !d) return 0;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n'), *a, *b, *c;
        if (e) *e = 0;
        if ((a = strchr(l, ' ')) && (b = strchr(a + 1, ' ')) && (c = strchr(b + 1, ' '))) {
            *a = *b = *c = 0;
            if (!strcmp(a + 1, "/") && !strncmp(l, "/dev/", 5)) { strlcpy(dev, l, dcap); strlcpy(fs, b + 1, fcap); if (ro) *ro = !strncmp(c + 1, "ro", 2); }
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return dev[0] != 0;
}

int rec_drive_on(char *dev, size_t dcap, char *fs, size_t fcap)
{
    return rec_root(dev, dcap, fs, fcap, 0) && !strcmp(fs, "ext4") && !dv_syscall(21, (long)(FROM "e2fsck"), 1, 0, 0, 0, 0);
}

/* a file into memory, as a program */
int rec_copy_prog(const char *from, const char *to)
{
    void *d = 0;
    size_t n = 0;
    int rc = vfs_read_all(from, &d, &n, 4u << 20);
    if (!rc) rc = vfs_write_all(to, d, n);
    kmfree(d);
    return rc ? rc : (int)dv_syscall(90, (long)to, 0700, 0, 0, 0, 0);          /* chmod */
}

int rec_drive_copy(void)
{
    static const char *const f[] = { "e2fsck", "ld-musl-x86_64.so.1", "libext2fs.so.2", "libcom_err.so.2", "libe2p.so.2", "libblkid.so.1",
                                     "libuuid.so.1", "libeconf.so.0" };
    char p[96], t[96];
    int rc = vfs_mkdir_p(REC_TOOLS, 0700);
    for (size_t i = 0; !rc && i < KARRAY_SIZE(f); i++) {
        ksnprintf(p, sizeof p, FROM "%s", f[i]);
        ksnprintf(t, sizeof t, REC_TOOLS "%s", f[i]);
        rc = rec_copy_prog(p, t);
    }
    return rc;
}

/* a program, every line of what it says to `line`; its exit status, 8 when it did not end by itself */
int rec_run(const char *const *av, void (*line)(void *a, char *l), void *a)
{
    int fd[2];
    if (dv_pipe2(fd, 0)) return 8;
    long pid = dv_syscall(57, 0, 0, 0, 0, 0, 0);                                /* fork */
    if (pid == 0) {
        const char *ev[] = { "PATH=/usr/bin", "E2FSCK_CONFIG=/nonexistent", 0 };
        int nul = dv_open("/dev/null", 0, 0);
        dv_syscall(33, nul, 0, 0, 0, 0, 0);
        dv_syscall(33, fd[1], 1, 0, 0, 0, 0);
        dv_syscall(33, fd[1], 2, 0, 0, 0, 0);
        dv_close(fd[0]);
        dv_close(fd[1]);
        dv_syscall(59, (long)av[0], (long)av, (long)ev, 0, 0, 0);
        dv_exit_group(8);
    }
    dv_close(fd[1]);
    char l[700], b[512];
    size_t k = 0;
    long n;
    while (pid > 0 && ((n = dv_read(fd[0], b, sizeof b)) > 0 || n == -EINTR))
        for (long i = 0; i < n; i++) {
            if (b[i] == '\n' || b[i] == '\r') { l[k] = 0; k = 0; line(a, l); }
            else if (k + 1 < sizeof l && b[i] != 1 && b[i] != 2) l[k++] = b[i];
        }
    l[k] = 0;
    line(a, l);
    dv_close(fd[0]);
    int st = 8 << 8;
    if (pid > 0) while (dv_syscall(61, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    return pid <= 0 || (st & 0x7f) ? 8 : (st >> 8) & 0xff;
}

/* one line of e2fsck: its progress ("3 120 900 /dev/sda1"), or something said */
static rec_prog line_p;
static void line(void *a, char *l)
{
    struct rec_drive *r = a;
    rec_prog p = line_p;
    static const char *const pass[] = { "", "Looking at every file", "Looking at every folder", "Following the folders", "Counting the names",
                                        "Adding up the free space" };
    char *e = 0;
    long n = kstrtol(l, &e, 10);
    if (n >= 1 && n <= 5 && e && *e == ' ') {
        long at = kstrtol(e + 1, &e, 10), of = e && *e == ' ' ? kstrtol(e + 1, &e, 10) : 0;
        if (e && *e == ' ' && of > 0) {
            static const int from[] = { 0, 0, 70, 90, 92, 95, 100 };           /* as e2fsck weighs its five parts */
            int pc = from[n] + (int)((from[n + 1] - from[n]) * (at > of ? of : at) / of);
            if (p) p(pc, pass[n]);
            return;
        }
    }
    if (!*l) return;
    if (!r->quiet) klog(KLOG_INFO, "e2fsck: %s", l);
    /* what it found: not its passes, its count at the end, or that it says so once more */
    if (!strncmp(l, "Pass ", 5) || !strncmp(l, "e2fsck 1.", 9) || strstr(l, " files (") || strstr(l, "still has errors") || strstr(l, "e2fsck: aborted")) return;
    char *q = strstr(l, "  Fix? ");
    if (q) *q = 0;
    if (r->nsaid < REC_DRIVE_LINES) strlcpy(r->said[r->nsaid++], l, sizeof r->said[0]);
}

/* e2fsck on r->dev: its exit status; what it said is in r */
int rec_fsck(struct rec_drive *r, int repair, rec_prog p)
{
    const char *av[] = { REC_TOOLS "ld-musl-x86_64.so.1", "--library-path", REC_TOOLS, REC_TOOLS "e2fsck", "-f", repair ? "-y" : "-n", "-C", "1", r->dev, 0 };
    line_p = p;
    return rec_run(av, line, r);
}

int rec_drive_run(struct rec_drive *r, int repair, rec_prog p)
{
    char fs[16];
    memset(r, 0, sizeof *r);
    if (!rec_drive_on(r->dev, sizeof r->dev, fs, sizeof fs)) {
        strlcpy(r->why, "This is for a drive with the ext4 file system only.", sizeof r->why);
        return -EOPNOTSUPP;
    }
    if (held) { strlcpy(r->why, "The drive was repaired just now. Restart first.", sizeof r->why); return -EBUSY; }
    if (p) p(-1, "Getting ready");
    int rc = rec_drive_copy();
    if (rc) { ksnprintf(r->why, sizeof r->why, "The program for it could not be read: %s.", kstrerror(rc)); return rc; }
    if ((rc = rec_ctl("drive-ro on"))) {
        ksnprintf(r->why, sizeof r->why, "Writing to the drive could not be held back: %s.", kstrerror(rc));
        if (rc != -EPERM) rec_ctl("drive-ro off");
        return rc;
    }
    klog(KLOG_NOTICE, "recovery: %s the drive %s (e2fsck)", repair ? "repairing" : "checking", r->dev);
    int code = rec_fsck(r, repair, p), rc2;
    klog(code & 12 && repair ? KLOG_WARN : KLOG_NOTICE, "recovery: e2fsck ended with %d", code);
    r->mended = repair && (code & 3);
    r->found = !repair && (code & 4);
    /* 12: a check that may not repair gives up behind damage it would have to mend first.  That is damage found, not a check that failed */
    if ((code & 0xf8) && !(r->found && !(code & 0xf0))) {
        ksnprintf(r->why, sizeof r->why, "The check could not be done%s%s", r->nsaid ? ": " : ".", r->nsaid ? r->said[r->nsaid - 1] : "");
        rc = -EIO;
    } else if (repair && (code & 4)) {
        strlcpy(r->why, "Some of the damage could not be repaired.", sizeof r->why);
        rc = -EIO;
    }
    if (repair) held = 1;                                                       /* it may have written, whatever it says */
    if (!held && (rc2 = rec_ctl("drive-ro off"))) klog(KLOG_WARN, "recovery: the drive stays read-only: %s", kstrerror(rc2));
    r->restart = held;
    return rc;
}
