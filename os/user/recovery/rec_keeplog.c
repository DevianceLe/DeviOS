/* rec_keeplog.c -- the log of a Recovery session as a file on the drive, REC_DIR/log.txt (the three before
 * it: log.1.txt .. log.3.txt), so that what happened is known without a network.
 *
 * A process of its own beside the screen: it goes on while the Terminal has the screen, and dv-recovery's next start
 * finds it running.  Once a second it adds the new lines of /proc/kmsg.  SIGTERM (a restart) is held back and looked at,
 * so the last lines go in before it ends.  Nothing here may disturb the screen: every error ends in no log. */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

#define LOG   REC_DIR "/log"
#define MARK  "/tmp/.dv-recovery-log"      /* its pid; /tmp is new at every start */
#define MAX   (4u << 20)
#define TAIL  240

static size_t total, tn;
static char tail[TAIL];                    /* the end of what is in the file: where the next lines begin */

static int put(int fd, const char *p, size_t n)
{
    if (total + n > MAX) return -1;
    total += n;
    while (n) {
        long r = dv_write(fd, p, n);
        if (r == -30) return -30;                             /* the drive is being checked (rec_drive.c): later */
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* the new lines; -1: no more (the drive is full or gone) */
static int add_new(int fd)
{
    void *d = 0;
    size_t n = 0, at = 0;
    if (vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) || !d) return 0;
    const char *s = d;
    int rc = 0;
    if (tn) {
        size_t i = n >= tn ? n - tn + 1 : 0;
        while (i && memcmp(s + i - 1, tail, tn)) i--;
        if (i) at = i - 1 + tn;
        else rc = put(fd, "(lines are missing here)\n", 25);
    }
    if (at < n) {
        if (!rc) rc = put(fd, s + at, n - at);
        if (rc == -30) { kmfree(d); return 0; }
        dv_syscall(74, fd, 0, 0, 0, 0, 0);                    /* fsync */
        tn = KMIN(n, (size_t)TAIL);
        memcpy(tail, s + n - tn, tn);
    }
    kmfree(d);
    return rc;
}

static void run(const char *why, int again)
{
    char a[64], b[64], id[32];
    struct clock_tm tm;
    uint64_t term = 1ull << (15 - 1), got = 0;
    int number;
    dv_syscall(14, 0, (long)&term, 0, 8, 0, 0);               /* SIGTERM blocked */
    vfs_mkdir_p(REC_DIR, 0755);
    for (int i = 3; i > 0 && !again; i--) {
        if (i > 1) ksnprintf(a, sizeof a, LOG ".%d.txt", i - 1);
        else strlcpy(a, LOG ".txt", sizeof a);
        ksnprintf(b, sizeof b, LOG ".%d.txt", i);
        dv_rename(a, b);
    }
    int fd = dv_open(LOG ".txt", DV_O_WRONLY | DV_O_CREAT | DV_O_CLOEXEC | (again ? DV_O_APPEND : DV_O_TRUNC), 0600);
    if (fd < 0) { klog(KLOG_WARN, "recovery: the log cannot be kept: %s", kstrerror(fd)); return; }
    clock_localtime(clock_time(), &tm);
    clock_strftime(b, sizeof b, "%e %B %Y, %H:%M", &tm);
    rec_installed(id, sizeof id, &number);
    char head[200];
    int n = ksnprintf(head, sizeof head, "---- Recovery (%s), %s, build %s ----\n", why, b, id);
    if (put(fd, head, (size_t)n)) return;
    klog(KLOG_INFO, "recovery: this log is kept in " LOG ".txt");
    for (int t = 0;; t++) {
        dv_syscall(127, (long)&got, 8, 0, 0, 0, 0);           /* rt_sigpending */
        int end = (got & term) != 0;
        if ((end || t % 5 == 0) && add_new(fd)) return;
        if (end) return;
        dv_poll(0, 0, 200);
    }
}

void rec_keep_log(const char *why)
{
    void *d = 0;
    size_t n = 0;
    int again = 0;
    if (!vfs_read_all(MARK, &d, &n, 32) && d) {
        long pid = kstrtol(d, 0, 10);
        kmfree(d);
        if (pid > 1 && !dv_kill((int)pid, 0)) return;         /* from before the Terminal */
        again = 1;
    }
    long pid = dv_syscall(57, 0, 0, 0, 0, 0, 0);
    if (pid == 0) {
        dv_syscall(112, 0, 0, 0, 0, 0, 0);
        run(why, again);
        dv_exit_group(0);
    }
    if (pid > 0) {
        char t[24];
        vfs_write_all(MARK, t, (size_t)ksnprintf(t, sizeof t, "%ld\n", pid));
    }
}
