/* settle.h -- dv-session: kernel/bootsettle.h, docs/session.md
 * "The boot settles first").
 *
 * The owner: USB devices, USB sound too, ready before the desktop.  At its first start of a boot dv-session writes
 * BS_SETTLING before its hello to the kernel, then starts the boot jobs marked before-desktop (the card's: dv-nvidia, which
 * starts the card and the monitors' heads); kdisp.c (desktop.ko) holds dv-compositor back meanwhile and the boot intro
 * plays on.  dv-session then waits for usbcore's first pass (/proc/usbcore, BS_USB_CAP_MS at most) and for each of those jobs
 * (its ready file or its end, its own cap), writes BS_DESKTOP (the compositor starts: the monitors are all there, so the
 * desktop comes up on every one at once) and, once everything really is over, BS_SETTLED (snd-usb-audio starts the A50).
 * Every wait is in the log with its time; a cap that runs out says so and the desktop starts all the same.
 *
 * Not again: a dv-session that starts after BS_SETTLING is there (it was restarted, a live update), once the boot jobs had
 * their turn (BOOT_MARK), later than BS_LATE_MS after the start, or with session.settle=0 waits for nothing.  If it finds
 * BS_SETTLING without BS_DESKTOP (the one before it stopped while it waited), it writes BS_DESKTOP at once.
 *
 * Included once by dv_session.c. */
#ifndef SETTLE_H
#define SETTLE_H
#include "bootsettle.h"

#define ST_JOBS 8
enum { STJ_WAIT, STJ_READY, STJ_ENDED, STJ_NOSTART };
static const char *const stj_word[4] = { "waits", "is ready", "ended", "did not start" };
struct st_job { char name[64], id[48], ready[128]; uint32_t cap_ms; int pid, state; uint64_t t; };
struct settle {
    int on;                         /* this dv-session settles the boot */
    uint64_t t0;
    int usb;                        /* 0 its first pass runs, 1 done, 2 no usbcore: nothing to wait for */
    uint64_t usb_t;
    int njobs;
    struct st_job job[ST_JOBS];
    int desktop, settled;           /* BS_DESKTOP, BS_SETTLED written */
};
static struct settle ST;

static int st_exists(const char *p) { struct vfs_stat s; return vfs_stat(p, &s) == 0; }
static void st_write(const char *p, const char *text) { vfs_write_all(p, text, strlen(text)); }

/* the second line of a boot job's file: "before-desktop [SECONDS [READY-FILE]]" -> 1 (an older dv-session runs only line 1) */
static int st_job_mark(const char *text, uint32_t *cap_ms, char *ready, size_t rcap)
{
    const char *l = strchr(text, '\n');
    if (!l) return 0;
    for (l++; *l == ' ' || *l == '\t'; l++) { }
    if (strncmp(l, "before-desktop", 14) || (l[14] && l[14] != ' ' && l[14] != '\t' && l[14] != '\n' && l[14] != '\r')) return 0;
    uint32_t s = 0;
    for (l += 14; *l == ' ' || *l == '\t'; l++) { }
    for (; *l >= '0' && *l <= '9'; l++) if (s < 1000) s = s * 10 + (uint32_t)(*l - '0');
    if (!s) s = BS_JOB_CAP_S;
    if (s > BS_JOB_MAX_S) s = BS_JOB_MAX_S;
    *cap_ms = s * 1000;
    for (; *l == ' ' || *l == '\t'; l++) { }
    size_t k = 0;
    if (*l == '/')
        while (l[k] && l[k] != '\n' && l[k] != '\r' && l[k] != ' ' && l[k] != '\t' && k + 1 < rcap) { ready[k] = l[k]; k++; }
    ready[k] = 0;
    return 1;
}

/* /proc/usbcore: 1 its first pass is done, 0 not yet, 2 no usbcore */
static int st_usb_look(void)
{
    void *d;
    size_t n;
    if (vfs_read_all(BS_USB, &d, &n, 512)) return 2;
    int r = n >= 15 && !strncmp(d, "first-pass done", 15);
    kmfree(d);
    return r;
}

/* Settle this boot?  boot_jobs_ran: BOOT_MARK says the boot jobs had their turn (or a safe start skips them).  Not settling
 * but an earlier dv-session of this boot stopped while it settled: the desktop must not wait for it any longer. */
static int st_should(uint64_t now, int boot_jobs_ran)
{
    if (st_exists(BS_SETTLING) || st_exists(BS_DESKTOP) || st_exists(BS_SETTLED)) {
        if (st_exists(BS_SETTLING) && !st_exists(BS_DESKTOP)) {
            st_write(BS_DESKTOP, "the dv-session that settled the boot stopped\n");
            klog(KLOG_WARN, "session: the dv-session before this one stopped while the boot settled: the desktop starts now");
        }
        return 0;
    }
    if (boot_jobs_ran || now >= BS_LATE_MS || kcmdline_int("session.settle", 1) == 0) return 0;
    return 1;
}

/* this dv-session settles: BS_SETTLING at once, before its hello (st_begin writes what it waits for, after the hello: the kernel sends
 * SE_SPAWNED and SE_EXIT only once it has said hello, so the jobs start then) */
static void st_hold(void) { st_write(BS_SETTLING, "starting\n"); }

/* before it is started (its ready file goes first) */
static struct st_job *st_job_add(const char *name, const char *id, uint32_t cap_ms, const char *ready)
{
    if (ST.njobs >= ST_JOBS) return 0;
    struct st_job *j = &ST.job[ST.njobs++];
    memset(j, 0, sizeof *j);
    strlcpy(j->name, name, sizeof j->name);
    strlcpy(j->id, id, sizeof j->id);
    strlcpy(j->ready, ready, sizeof j->ready);
    j->cap_ms = cap_ms;
    if (j->ready[0]) vfs_unlink(j->ready);            /* /tmp is new at every start; a test's leftover must not count */
    return j;
}

/* the jobs are started: BS_SETTLING says what is waited for (before the hello: kdisp.c sees it with the hello) */
static void st_begin(uint64_t now)
{
    char t[1024], l[256];
    ST.on = 1;
    ST.t0 = now;
    ST.usb = st_usb_look();
    ST.usb_t = now;
    ksnprintf(t, sizeof t, "%s\n", ST.usb == 2 ? "usb none" : ST.usb ? "usb done" : "usb waits");
    for (int i = 0; i < ST.njobs; i++) {
        ksnprintf(l, sizeof l, "job %s %u %s\n", ST.job[i].name, (unsigned)ST.job[i].cap_ms / 1000, ST.job[i].ready[0] ? ST.job[i].ready : "-");
        strlcat(t, l, sizeof t);
    }
    st_write(BS_SETTLING, t);
    char jl[400] = "";
    for (int i = 0; i < ST.njobs; i++) {
        ksnprintf(l, sizeof l, "%s%s (at most %u s)", i ? ", " : "", ST.job[i].name, (unsigned)ST.job[i].cap_ms / 1000);
        strlcat(jl, l, sizeof jl);
    }
    char uw[32];
    ksnprintf(uw, sizeof uw, ST.usb == 2 ? "(no usbcore)" : ST.usb ? "is done" : "(at most %u s)", BS_USB_CAP_S);
    klog(KLOG_INFO, "session: the boot settles before the desktop: usbcore's first pass %s; boot jobs before the desktop: %s", uw,
         ST.njobs ? jl : "none");
}

/* SE_SPAWNED of a boot job */
static void st_spawned(const char *id, int pid, uint64_t now)
{
    for (int i = 0; ST.on && i < ST.njobs; i++) {
        struct st_job *j = &ST.job[i];
        if (strcmp(j->id, id) || j->pid || j->state != STJ_WAIT) continue;
        if (pid > 0) j->pid = pid;
        else { j->state = STJ_NOSTART; j->t = now; }
        return;
    }
}

/* SE_EXIT */
static void st_exit(int pid, int status, uint64_t now)
{
    for (int i = 0; ST.on && pid > 0 && i < ST.njobs; i++) {
        struct st_job *j = &ST.job[i];
        if (j->pid != pid) continue;
        j->pid = -1;
        if (j->state != STJ_WAIT) return;
        j->state = STJ_ENDED;
        j->t = now;
        klog(KLOG_INFO, "session: boot job %s ended after %u ms (status %d)%s", j->name, (unsigned)(now - ST.t0), status,
             ST.desktop ? "" : ": the desktop no longer waits for it");
        return;
    }
}

/* every pass of the main loop: 1 while the desktop waits (the loop then looks every 50 ms); BS_SETTLED may come later */
static int st_tick(uint64_t now)
{
    if (!ST.on || ST.settled) return 0;
    uint32_t el = (uint32_t)(now - ST.t0);
    if (!ST.usb && (ST.usb = st_usb_look()) != 0) {
        ST.usb_t = now;
        klog(KLOG_INFO, "session: usbcore's first pass is done (waited %u ms)", el);
    }
    for (int i = 0; i < ST.njobs; i++) {
        struct st_job *j = &ST.job[i];
        if (j->state != STJ_WAIT || !j->ready[0] || !st_exists(j->ready)) continue;
        j->state = STJ_READY;
        j->t = now;
        klog(KLOG_INFO, "session: boot job %s is ready after %u ms", j->name, el);
    }
    if (!ST.desktop) {
        int wait = !ST.usb && el < BS_USB_CAP_MS;
        for (int i = 0; i < ST.njobs; i++) if (ST.job[i].state == STJ_WAIT && el < ST.job[i].cap_ms) wait = 1;
        if (wait) return 1;
        if (!ST.usb) klog(KLOG_WARN, "session: usbcore's first pass is not done after %u s: the desktop starts all the same", BS_USB_CAP_S);
        for (int i = 0; i < ST.njobs; i++)
            if (ST.job[i].state == STJ_WAIT)
                klog(KLOG_WARN, "session: boot job %s did not say it is ready in %u s: the desktop starts all the same (USB sound waits on)",
                     ST.job[i].name, (unsigned)ST.job[i].cap_ms / 1000);
        char t[512], l[128];
        ksnprintf(t, sizeof t, "after %u ms\nusb %s %u\n", el, ST.usb == 2 ? "none" : ST.usb ? "done" : "capped",
                  (unsigned)(ST.usb_t - ST.t0));
        for (int i = 0; i < ST.njobs; i++) {
            ksnprintf(l, sizeof l, "job %s %s %u\n", ST.job[i].name, ST.job[i].state == STJ_WAIT ? "capped" : stj_word[ST.job[i].state],
                      ST.job[i].state == STJ_WAIT ? el : (unsigned)(ST.job[i].t - ST.t0));
            strlcat(t, l, sizeof t);
        }
        st_write(BS_DESKTOP, t);
        ST.desktop = 1;
        klog(KLOG_INFO, "session: the desktop starts after %u ms of settling", el);
    }
    int left = !ST.usb;
    for (int i = 0; i < ST.njobs; i++) if (ST.job[i].state == STJ_WAIT) left = 1;
    if (left && el >= BS_SETTLE_MAX_MS) {
        ST.on = 0;
        klog(KLOG_WARN, "session: the boot did not settle in %u s: snd-usb-audio.start_s starts USB sound", BS_SETTLE_MAX_MS / 1000);
    }
    if (left) return 0;
    char t[64];
    ksnprintf(t, sizeof t, "after %u ms\n", el);
    st_write(BS_SETTLED, t);
    ST.settled = 1;
    klog(KLOG_INFO, "session: the boot has settled after %u ms (USB sound may play now)", el);
    return 0;
}
#endif /* SETTLE_H */
