/* svc.c -- the kernel keeps its ring-3 daemons running
 * (svc.h has the rules and the markers). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "session.h"
#include "svc.h"

int power_stopping(void);                  /* power.c */

#define SVC_MAX 8

struct svc {
    struct svc_def d;
    int used, pid, starts, missing_said, off, term_sent;
    uint64_t next, t0, ends[3], term_t;
    uint32_t back;
    int64_t mtime;                          /* the program file's when it started */
    uint64_t size, changed_t;
    /* "is its program file another one now?", asked here and answered by files_task: the main loop never
     * waits for the disk.  run: s->starts when it was asked; the answer counts only for that same run of the service. */
    struct { int state, run, ok; char path[128]; int64_t mtime; uint64_t size; } chk;
};
enum { CHK_IDLE, CHK_ASKED, CHK_BUSY, CHK_DONE };

static struct svc svcs[SVC_MAX];
static int desktop_up, polling;
static uint32_t dm_cur;

static int file_info(const char *p, int64_t *mtime, uint64_t *size)
{
    struct vfs_stat sb;
    if (!p || vfs_stat(p, &sb) || !S_ISREG(sb.mode) || !sb.size) return 0;
    if (mtime) *mtime = sb.mtime;
    if (size) *size = sb.size;
    return 1;
}

static struct waitq chk_q;
static void files_task(void *arg)
{
    (void)arg;
    for (;;) {
        for (int i = 0; i < SVC_MAX; i++) {
            struct svc *s = &svcs[i];
            if (s->chk.state != CHK_ASKED) continue;
            char path[sizeof s->chk.path];
            int64_t mt = 0;
            uint64_t sz = 0;
            strlcpy(path, s->chk.path, sizeof path);
            s->chk.state = CHK_BUSY;
            int ok = file_info(path, &mt, &sz);         /* may wait for the disk; nothing is held */
            s->chk.ok = ok;
            s->chk.mtime = mt;
            s->chk.size = sz;
            s->chk.state = CHK_DONE;
        }
        int more = 0;
        for (int i = 0; i < SVC_MAX; i++) more |= svcs[i].chk.state == CHK_ASKED;
        if (!more) waitq_wait_ms(&chk_q, 60000);
    }
}

/* 1 when the running service's file is not the one it was started from */
static int file_changed(struct svc *s)
{
    static int task;
    int is = 0;
    if (s->chk.state == CHK_DONE) {
        is = s->chk.run == s->starts && s->chk.ok && (s->chk.mtime != s->mtime || s->chk.size != s->size);
        s->chk.state = CHK_IDLE;
    }
    if (s->chk.state == CHK_IDLE && !power_stopping() && (task > 0 || (task = task_spawn("svc-files", files_task, 0, 0)) > 0)) {
        strlcpy(s->chk.path, s->d.exe, sizeof s->chk.path);
        s->chk.run = s->starts;
        s->chk.state = CHK_ASKED;
        waitq_wake_all(&chk_q);
    }
    return is;
}

static void start(struct svc *s, uint64_t now)
{
    const char *exe = s->d.exe;
    if (s->ends[2] && now - s->ends[2] < 600000 && file_info(s->d.prev, 0, 0)) {
        exe = s->d.prev;
        klog(KLOG_WARN, "%s: %s ended 3 times in 10 minutes: the previous version runs", s->d.log, s->d.name);
    }
    if (!file_info(exe, &s->mtime, &s->size)) {
        if (!s->missing_said++)
            klog(KLOG_WARN, "%s: %s is missing (package %s): %s", s->d.log, exe, s->d.pkg, s->d.missing);
        s->next = now + 30000;
        return;
    }
    char *argv[] = { (char *)s->d.name, (char *)s->d.arg, 0 };
    char *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    const char *io[3] = { "/dev/null", s->d.out, s->d.out };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn_io(exe, argv, envp, &o, io);
    if (pid < 0) {
        klog(KLOG_WARN, "%s: %s did not start: %s", s->d.log, s->d.name, kstrerror(pid));
        s->next = now + 10000;
        return;
    }
    s->pid = pid;
    s->t0 = now;
    s->term_sent = 0;
    s->changed_t = 0;
    s->missing_said = 0;
    if (!s->starts++) klog(KLOG_INFO, "%s: %s started (pid %d)", s->d.log, s->d.name, pid);
    else klog(KLOG_NOTICE, "%s: %s restarted (pid %d, try %d)", s->d.log, s->d.name, pid, s->starts);
}

static void one(struct svc *s, uint64_t now)
{
    if (s->off) return;
    if (s->pid > 0) {
        int st = 0, r = proc_exit_status(s->pid, &st);
        if (r == 0) {
            if (s->term_sent) {                        /* a live update: it had 3 s to go */
                if (now - s->term_t > 3000) proc_kill(s->pid, SIGKILL);
                return;
            }
            if (now - s->t0 > 10000 && file_changed(s)) {
                if (!s->changed_t) s->changed_t = now;         /* let the new file settle */
                else if (now - s->changed_t > 2000) {
                    klog(KLOG_INFO, "%s: %s updated: restarting it", s->d.log, s->d.name);
                    proc_kill(s->pid, SIGTERM);
                    s->term_sent = 1;
                    s->term_t = now;
                }
            }
            return;
        }
        if (r == 1) proc_reap(s->pid);
        klog(KLOG_WARN, "%s: %s (pid %d) ended (status %d)", s->d.log, s->d.name, s->pid, st);
        s->pid = 0;
        if (st && !s->term_sent) { s->ends[2] = s->ends[1]; s->ends[1] = s->ends[0]; s->ends[0] = now; }
        if (s->term_sent) { s->next = now; return; }          /* a live update: the new one at once */
        if (now - s->t0 > 60000) s->back = 1000;
        s->next = now + s->back;
        s->back = s->back * 2 > 60000 ? 60000 : s->back * 2;
        return;
    }
    if (now < s->next || power_stopping()) return;
    if (s->d.after_desktop && !desktop_up) return;
    start(s, now);
}

static int poll_fn(void *arg)
{
    (void)arg;
    static uint64_t last;
    uint64_t now = clock_ms();
    if (now - last < 200) return 0;
    last = now;
    if (!desktop_up) {
        struct klog_rec r;
        char t[40];
        while (!desktop_up && dmesg_read(&dm_cur, &r, t, sizeof t))
            if (!strncmp(t, "wm: desktop up", 14)) desktop_up = 1;
    }
    for (int i = 0; i < SVC_MAX; i++) if (svcs[i].used) one(&svcs[i], now);
    return 0;
}

struct svc *svc_add(const struct svc_def *d)
{
    for (int i = 0; i < SVC_MAX; i++) {
        struct svc *s = &svcs[i];
        if (s->used) continue;
        memset(s, 0, sizeof *s);
        s->d = *d;
        s->used = 1;
        s->back = 1000;
        if (d->off && kcmdline_has(d->off) && kcmdline_int(d->off, 1) == 0) {
            s->off = 1;
            klog(KLOG_INFO, "%s: %s off (%s=0)", d->log, d->name, d->off);
        }
        if (!polling++) kloop_add("svc", poll_fn, 0);
        return s;
    }
    return 0;
}

int svc_pid(struct svc *s) { return s && s->pid > 0 ? s->pid : 0; }

void svc_kill(struct svc *s, const char *why)
{
    if (!s || s->pid <= 0) return;
    klog(KLOG_WARN, "%s: ending %s (pid %d): %s", s->d.log, s->d.name, s->pid, why);
    proc_kill(s->pid, SIGKILL);
}
