/* svc.c -- the kernel keeps its ring-3 daemons running
 * (svc.h has the rules and the markers).
 * part of linux.ko (linux_mod.c includes it): the daemons are Linux programs, so they need
 * that module anyway, and they run with no desktop too.  Which daemons there are is the core's table. */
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
int recovery_wanted(void);                 /* recovery.c */
int install_active(void);

struct sv {
    struct svc *k;                          /* the core's entry: its definition and pid */
    int starts, missing_said, off, term_sent;
    uint64_t next, t0, ends[3], term_t;
    uint32_t back;
    int64_t mtime;                          /* the program file's when it started */
    uint64_t size, changed_t;
    /* "is its program file another one now?", asked here and answered by sv_files: the main loop never
     * waits for the disk.  run: s->starts when it was asked; the answer counts only for that same run of the service. */
    struct { int state, run, ok; char path[128]; int64_t mtime; uint64_t size; } chk;
};
enum { CHK_IDLE, CHK_ASKED, CHK_BUSY, CHK_DONE };

static struct sv svs[SVC_MAX];
static int sv_desk, sv_task;
static uint32_t sv_cur;
static uint64_t sv_last;

static int sv_info(const char *p, int64_t *mtime, uint64_t *size)
{
    struct vfs_stat sb;
    if (!p || vfs_stat(p, &sb) || !S_ISREG(sb.mode) || !sb.size) return 0;
    if (mtime) *mtime = sb.mtime;
    if (size) *size = sb.size;
    return 1;
}

static struct waitq sv_q;
static void sv_files(void *arg)
{
    (void)arg;
    for (;;) {
        for (int i = 0; i < SVC_MAX; i++) {
            struct sv *s = &svs[i];
            if (s->chk.state != CHK_ASKED) continue;
            char path[sizeof s->chk.path];
            int64_t mt = 0;
            uint64_t sz = 0;
            strlcpy(path, s->chk.path, sizeof path);
            s->chk.state = CHK_BUSY;
            int ok = sv_info(path, &mt, &sz);         /* may wait for the disk; nothing is held */
            s->chk.ok = ok;
            s->chk.mtime = mt;
            s->chk.size = sz;
            s->chk.state = CHK_DONE;
        }
        int more = 0;
        for (int i = 0; i < SVC_MAX; i++) more |= svs[i].chk.state == CHK_ASKED;
        if (!more) waitq_wait_ms(&sv_q, 60000);
    }
}

/* 1 when the running service's file is not the one it was started from */
static int sv_changed(struct sv *s)
{
    int is = 0;
    if (s->chk.state == CHK_DONE) {
        is = s->chk.run == s->starts && s->chk.ok && (s->chk.mtime != s->mtime || s->chk.size != s->size);
        s->chk.state = CHK_IDLE;
    }
    if (s->chk.state == CHK_IDLE && !power_stopping() && (sv_task > 0 || (sv_task = task_spawn("svc-files", sv_files, 0, 0)) > 0)) {
        strlcpy(s->chk.path, s->k->d.exe, sizeof s->chk.path);
        s->chk.run = s->starts;
        s->chk.state = CHK_ASKED;
        waitq_wake_all(&sv_q);
    }
    return is;
}

static void sv_start(struct sv *s, uint64_t now)
{
    const char *exe = s->k->d.exe;
    if (s->ends[2] && now - s->ends[2] < 600000 && sv_info(s->k->d.prev, 0, 0)) {
        exe = s->k->d.prev;
        klog(KLOG_WARN, "%s: %s ended 3 times in 10 minutes: the previous version runs", s->k->d.log, s->k->d.name);
    }
    if (!sv_info(exe, &s->mtime, &s->size)) {
        if (!s->missing_said++)
            klog(KLOG_WARN, "%s: %s is missing (package %s): %s", s->k->d.log, exe, s->k->d.pkg, s->k->d.missing);
        s->next = now + 30000;
        return;
    }
    char *argv[] = { (char *)s->k->d.name, (char *)s->k->d.arg, 0 };
    char *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    const char *io[3] = { "/dev/null", s->k->d.out, s->k->d.out };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn_io(exe, argv, envp, &o, io);
    if (pid < 0) {
        klog(KLOG_WARN, "%s: %s did not start: %s", s->k->d.log, s->k->d.name, kstrerror(pid));
        s->next = now + 10000;
        return;
    }
    s->k->pid = pid;
    s->t0 = now;
    s->term_sent = 0;
    s->changed_t = 0;
    s->missing_said = 0;
    if (!s->starts++) klog(KLOG_INFO, "%s: %s started (pid %d)", s->k->d.log, s->k->d.name, pid);
    else klog(KLOG_NOTICE, "%s: %s restarted (pid %d, try %d)", s->k->d.log, s->k->d.name, pid, s->starts);
}

static void sv_one(struct sv *s, uint64_t now)
{
    if (s->off) return;
    if (s->k->pid > 0) {
        int st = 0, r = proc_exit_status(s->k->pid, &st);
        if (r == 0) {
            if (s->term_sent) {                        /* a live update: it had 3 s to go */
                if (now - s->term_t > 3000) proc_kill(s->k->pid, SIGKILL);
                return;
            }
            if (now - s->t0 > 10000 && sv_changed(s)) {
                if (!s->changed_t) s->changed_t = now;         /* let the new file settle */
                else if (now - s->changed_t > 2000) {
                    klog(KLOG_INFO, "%s: %s updated: restarting it", s->k->d.log, s->k->d.name);
                    proc_kill(s->k->pid, SIGTERM);
                    s->term_sent = 1;
                    s->term_t = now;
                }
            }
            return;
        }
        if (r == 1) proc_reap(s->k->pid);
        klog(KLOG_WARN, "%s: %s (pid %d) ended (status %d)", s->k->d.log, s->k->d.name, s->k->pid, st);
        s->k->pid = 0;
        if (st && !s->term_sent) { s->ends[2] = s->ends[1]; s->ends[1] = s->ends[0]; s->ends[0] = now; }
        if (s->term_sent) { s->next = now; return; }          /* a live update: the new one at once */
        if (now - s->t0 > 60000) s->back = 1000;
        s->next = now + s->back;
        s->back = s->back * 2 > 60000 ? 60000 : s->back * 2;
        return;
    }
    if (now < s->next || power_stopping()) return;
    if (s->k->d.after_desktop && !sv_desk) return;
    sv_start(s, now);
}

/* the owner's own builds (apps/keeper/own.h).  Before the first daemon and before the desktop, once in a start of the computer:
 * when there is a record of them, `dv-recovery own-start` gives up what was on trial when the computer stopped, so a program that hangs
 * or ends is gone before it could run again.  With the kept copy when the installed one does not do it; 15 s at most. */
#define OWN_REC "/var/lib/devios/own/record"
static int own_st, own_pid, own_tries;           /* own_st: 0 not looked yet, 1 it runs, 2 over */
static uint64_t own_t0;
static int own_poll(uint64_t now)                /* 1: wait */
{
    static const char *const exe[2] = { "/usr/bin/dv-recovery", "/var/lib/devios/recovery/kept-" KABI_HASH "/dv-recovery" };
    if (own_st == 2) return 0;
    if (!own_st) {
        if (sv_desk || recovery_wanted() || install_active() || !sv_info(OWN_REC, 0, 0)) { own_st = 2; return 0; }
        own_st = 1;
        own_t0 = now;
    }
    int st = 0;
    if (own_pid > 0) {
        int r = proc_exit_status(own_pid, &st);
        if (r == 0) {
            if (now - own_t0 < 15000) return 1;
            klog(KLOG_WARN, "own: the start takes too long: going on without it");
            proc_kill(own_pid, SIGKILL);
            own_st = 2;
            return 0;
        }
        if (r == 1) proc_reap(own_pid);
        if (r == 1 && !st) { own_st = 2; return 0; }
        klog(KLOG_WARN, "own: %s own-start ended with status %d", exe[own_tries - 1], st);
        own_pid = 0;
    }
    while (own_tries < 2) {
        char *argv[] = { "dv-recovery", "own-start", 0 }, *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
        const char *io[3] = { "/dev/null", "/dev/applog", "/dev/applog" }, *x = exe[own_tries++];
        struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
        if ((own_pid = proc_spawn_io(x, argv, envp, &o, io)) > 0) return 1;
        klog(KLOG_WARN, "own: %s did not start: %s", x, kstrerror(own_pid));
    }
    own_st = 2;
    return 0;
}
/* kdisp.c: 1: the desktop waits */
int ux_own_starting(void) { return own_st != 2; }

static int sv_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (own_poll(now)) return 0;
    int fresh = 0;
    for (int i = 0; i < SVC_MAX; i++) fresh |= svc_tab[i].used && !svs[i].k;     /* asked for just now: at once */
    if (!fresh && now - sv_last < 200) return 0;
    sv_last = now;
    if (!sv_desk) {
        struct klog_rec r;
        char t[40];
        while (!sv_desk && dmesg_read(&sv_cur, &r, t, sizeof t))
            if (!strncmp(t, "wm: desktop up", 14)) sv_desk = 1;
    }
    for (int i = 0; i < SVC_MAX; i++) {
        struct sv *s = &svs[i];
        if (!svc_tab[i].used) continue;
        if (!s->k) {                                    /* a new one */
            const struct svc_def *d = &svc_tab[i].d;
            s->k = &svc_tab[i];
            s->back = 1000;
            if (d->off && kcmdline_has(d->off) && kcmdline_int(d->off, 1) == 0) {
                s->off = 1;
                klog(KLOG_INFO, "%s: %s off (%s=0)", d->log, d->name, d->off);
            }
        }
        sv_one(s, now);
    }
    return 0;
}

void svc_init(void) { kloop_add("svc", sv_poll, 0); }
