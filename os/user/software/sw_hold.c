/* sw_hold.c -- when the computer may restart by itself, when automatic updates wait, and what is said
 * when the update server does not answer.
 *
 * THE RESTART BY ITSELF.  The daemon asks once a second (sw_restart_tick) while an installed update waits for one.
 * It comes when nobody has touched the computer for update.restart_idle_s (120 s), nothing runs that it would cut
 * off (sw_hold), and the notice was on the screen for a minute after that.  A key, the mouse, "Not now" or something
 * that begins calls it off; the next quiet time starts from the beginning.
 * The same rules restart into a core that DeviBuilder changed in Full mode (own_waits); that one is not the updater's, so it is a plain restart.
 *
 * WHAT HOLDS, and what does not.  A program that merely sits there does not.
 *   sound      a program is heard (dv-sound's list; one that plays nothing but silence for a minute is not), or it
 *              records                                                          as long as it does
 *   Terminal   a command is in the foreground of a Terminal: not its shell      as long as it runs
 *   install    another process installs or removes something                     as long as it does
 *   copy       a disk filled by COPY_MB and more in the last minute: a download that is saved, a copy, an unpacking.
 *              A disk is full one day, so this ends by itself: no limit
 *   network    NET_MB and more went over the network in the last minute, either way, and no disk filled
 *   busy       programs used half a processor and more over the last minute (a compile, a game, a computation)
 *   screen     a window over the whole screen (a film that is paused, a presentation, pictures: the notice could not be
 *              seen under it), for FULL_H hours after the last key or movement of the mouse: then it was forgotten
 * Network and busy can also be one background program that never rests (a page with an animation, a program that hangs in
 * a loop), and that must not keep an update away for ever.  So a program that has been busy without a break for
 * LONG_H hours counts no more, and traffic that has not stopped for LONG_H hours neither.  Everything DeviOS's own
 * services do (the compositor, the sound, the network) never counts.
 *   text       a window whose title says that something in it is not saved ("*Untitled - Editor"): a restart through the BIOS does
 *              not open the programs again, so it waits for its owner, without a limit
 *   machine    a virtual machine runs (QEMU, with or without a window): a restart would shut it down.  Without a limit
 *   job        an installation or a copy runs as a program of its own (dv-install, apk, cp, mv, rsync, dd, tar, unzip).  As long as it does
 * restart-hold: machine and job are looked for in /proc/procs AND in what they leave (QEMU's -pidfile in each runtime folder), as
 * /proc/procs holds 256 processes in 60 KB and Chrome's long command lines can fill it.  While one of them runs the computer never
 * restarts by itself: the restart is only offered (Software's prompt, once).  A computer that starts DeviOS from an image file on
 * Windows' drive (image-root: its drive /dev/nvme<c>img1 is there) never restarts by itself at all: the firmware starts Windows first,
 * so it is always only offered.
 *
 * It is cheap: nothing is looked at before a restart waits and the computer has been quiet for a minute less than it
 * takes; then every 5 s /proc/procs, the running programs' /proc/<pid>/stat, /proc/net/dev, /proc/stat, the free space
 * of the mounted disks and the kernel's log, a few milliseconds together.  Every process that asks has its own figures of the last
 * minute (the window as well as the daemon); a process that asks for the first time knows at once about the sound, the
 * Terminals and an installation, and about the rest a minute later. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "ui.h"
#include "dvsys.h"
#include "sndctl.h"
#include "sw.h"
#include "sw_upd.h"
#include "sw_eng.h"
#include "own.h"
#include "buildnum.h"                   /* Build 289.1 */
#include "net.h"                        /* power_request */

#define COPY_MB   16
#define NET_MB    3
#define BUSY_PCT  50                    /* of one processor */
#define LONG_H    12
#define FULL_H    4
#define COUNT_S   60                    /* the notice before the restart */
#define PAUSE_MAX (35 * 86400)          /* a clock that jumped never pauses for years */

#define R_FILE D_ENG "/restart-in.txt"  /* "ms=<clock_ms when it restarts>": only while the seconds are counted */
#define A_FILE D_ENG "/away.txt"        /* "since=<time>", "tried=<time>": only while the server does not answer */

/* ================================================================ the last minute */
#define STEP_MS 5000
#define NSAMP   16
#define NPROG   128
#define NDISK   6
struct samp { uint64_t ms, rx, tx, ap, disk[NDISK]; uint32_t disks; };
static struct samp S[NSAMP];
static int sn, sc;                      /* how many there are, the newest */
static struct prg {
    int pid, own;                       /* own: one of DeviOS's services */
    uint64_t start, since;              /* since: busy without a break from then on (clock_ms), 0: it is not */
    uint32_t c[NSAMP];                  /* processor time so far at each sample, 1/100 s */
    char name[32];
} P[NPROG];
static uint64_t net_since;
static uint64_t span_ms;                /* what "the last minute" is: 60 s (tests: update.hold_s) */

static char *text_of(const char *path, size_t max)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, max) || !d) return 0;
    ((char *)d)[n] = 0;
    return d;
}

static const char *num(const char *s, uint64_t *v)
{
    char *e = (char *)s;
    while (*s == ' ' || *s == '\t') s++;
    *v = (uint64_t)kstrtoull(s, &e, 10);
    return e;
}

static int is_own(const char *name)
{
    static const char *const v[] = { "dv-compositor", "dv-shell", "dv-session", "dv-sound", "dv-netd", "dv-power", "dv-wifi",
                                     "dv-software", "dv-recovery", "dv-bootcheck", "devios-update" };
    for (size_t i = 0; i < KARRAY_SIZE(v); i++) if (!strcmp(name, v[i])) return 1;
    return 0;
}

/* all received and sent bytes, without the loopback */
static void net_now(struct samp *s)
{
    char *b = text_of("/proc/net/dev", 8192);
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n'), *c;
        if (e) *e = 0;
        while (*l == ' ') l++;
        if ((c = strchr(l, ':')) && strncmp(l, "lo:", 3)) {
            uint64_t v[9];
            const char *p = c + 1;
            for (int i = 0; i < 9; i++) p = num(p, &v[i]);
            s->rx += v[0];
            s->tx += v[8];
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
}

/* the time programs ran on the processors but the first (1/100 s), which works for the kernel; 0 with only one */
static uint64_t ap_now(void)
{
    char *b = text_of("/proc/stat", 4096);
    uint64_t sum = 0;
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n');
        if (!strncmp(l, "cpu", 3) && l[3] >= '1' && l[3] <= '9') {
            uint64_t v[4];
            const char *p = strchr(l, ' ');
            for (int i = 0; i < 4 && p; i++) p = num(p, &v[i]);
            if (p) sum += v[0] + v[2];
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    return sum;
}

/* the free bytes of every disk that can be written, in the order of /proc/mounts */
static void disks_now(struct samp *s)
{
    char *b = text_of("/proc/mounts", 4096);
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n'), *t, *q;
        struct vfs_statfs sf;
        if (e) *e = 0;
        if (!strncmp(l, "/dev/", 5) && (t = strchr(l, ' ')) && (q = strchr(t + 1, ' ')) && s->disks < NDISK) {
            *q = 0;
            if (!vfs_statfs(t + 1, &sf)) s->disk[s->disks++] = sf.bavail * sf.bsize;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
}

static struct prg *prg_of(int pid, uint64_t start)
{
    struct prg *f = 0;
    for (int i = 0; i < NPROG; i++) {
        if (P[i].pid == pid && P[i].start == start) return &P[i];
        if (!P[i].pid && !f) f = &P[i];
    }
    if (!f) return 0;
    memset(f, 0, sizeof *f);
    f->pid = pid;
    f->start = start;
    return f;
}

/* one line of /proc/procs: "pid ppid pgid state ring3 start_ms cpu_ms rss_kb tty name\tcmdline" */
struct pline { int pid, ppid, pgid, ring3, tty; uint64_t start; char name[32]; };       /* tty: N of pts/N, -1 none */
static int pline(const char *l, struct pline *p)
{
    uint64_t v[8];
    const char *s = l;
    memset(p, 0, sizeof *p);
    for (int i = 0; i < 3; i++) s = num(s, &v[i]);
    while (*s == ' ') s++;
    if (*s && *s != '\n') s++;                                  /* the state */
    for (int i = 3; i < 7; i++) s = num(s, &v[i]);
    while (*s == ' ') s++;
    if (v[0] == 0) return -1;
    p->pid = (int)v[0];
    p->ppid = (int)v[1];
    p->pgid = (int)v[2];
    p->ring3 = (int)v[3];
    p->start = v[4];
    p->tty = !strncmp(s, "pts/", 4) ? (int)kstrtol(s + 4, 0, 10) : -1;
    while (*s && *s != ' ' && *s != '\n') s++;
    while (*s == ' ') s++;
    size_t k = 0;
    while (*s && *s != '\t' && *s != '\n' && k + 1 < sizeof p->name) p->name[k++] = *s++;
    return 0;
}

static void progs_now(int k)
{
    static uint8_t seen[NPROG];
    char *b = text_of("/proc/procs", 256 * 1024);
    if (!b) return;
    memset(seen, 0, sizeof seen);
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n'), path[40], st[512];
        struct pline q;
        if (!pline(l, &q) && q.ring3) {
            ksnprintf(path, sizeof path, "/proc/%d/stat", q.pid);
            int fd = dv_open(path, DV_O_CLOEXEC, 0);
            long n = fd >= 0 ? dv_read(fd, st, sizeof st - 1) : -1;
            if (fd >= 0) dv_close(fd);
            if (n > 0) {
                st[n] = 0;
                const char *p = strrchr(st, ')');
                uint64_t ut = 0, kt = 0, skip;
                p = p ? p + 3 : st;                             /* past ") S": field 4 comes next */
                for (int i = 4; i < 14; i++) {
                    while (*p == ' ') p++;
                    if (*p == '-') p++;
                    p = num(p, &skip);
                }
                p = num(p, &ut);
                num(p, &kt);
                struct prg *g = prg_of(q.pid, q.start);
                if (g) {
                    uint32_t c = (uint32_t)(ut + kt);
                    if (!g->name[0]) {                          /* new: what it used since the last look counts, if it began after that */
                        strlcpy(g->name, q.name, sizeof g->name);
                        g->own = is_own(q.name);
                        for (int i = 0; i < NSAMP; i++) g->c[i] = sn && q.start > S[(k + NSAMP - 1) % NSAMP].ms ? 0 : c;
                    }
                    g->c[k] = c;
                    seen[g - P] = 1;
                }
            }
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    for (int i = 0; i < NPROG; i++) if (P[i].pid && !seen[i]) P[i].pid = 0;
}

/* the newest sample that is at least the span old: the last minute runs from there; -1: we do not look that long yet */
static int from_when(uint64_t now)
{
    for (int i = 0, k = sc; i < sn; i++, k = (k + NSAMP - 1) % NSAMP) if (now - S[k].ms + 200 >= span_ms) return k;
    return -1;
}

static void look(void)
{
    uint64_t now = clock_ms();
    if (!span_ms) {
        long s = upd_knob("update.hold_s", 60);
        span_ms = (uint64_t)(s < 5 ? 5 : s > 60 ? 60 : s) * 1000;
    }
    uint64_t step = span_ms < 60000 ? span_ms / 5 : STEP_MS;
    if (sn && now - S[sc].ms < step) return;
    if (sn && now - S[sc].ms > 4 * STEP_MS) sn = 0;             /* nobody asked for a while */
    int k = sn ? (sc + 1) % NSAMP : 0;
    memset(&S[k], 0, sizeof S[k]);
    S[k].ms = now;
    net_now(&S[k]);
    S[k].ap = ap_now();
    disks_now(&S[k]);
    if (!sn) { sc = k; for (int i = 0; i < NPROG; i++) P[i].name[0] = 0; }     /* figures from before the gap are no use */
    progs_now(k);
    sc = k;
    if (sn < NSAMP) sn++;
}

static uint32_t used(const struct prg *g, int from) { return g->c[sc] - g->c[from]; }

/* ================================================================ what holds */
enum { H_NONE, H_INSTALL, H_CHECK, H_SOUND, H_MIC, H_TERM, H_FULL, H_COPY, H_NET, H_BUSY, H_TEXT, H_VM, H_JOB };
#define H_LONG(k) ((k) == H_VM)                                           /* restart-hold: it may run for days: the restart is offered */
static const char *const h_word[] = { "nothing", "a program is being installed", "DeviOS's files are being checked", "sound is playing", "sound is being recorded",
                                      "a command runs in a Terminal", "a window fills the whole screen",
                                      "a disk is being written to", "data goes over the network", "a program is busy", "a text is not saved", "a virtual machine runs",
                                      "an installation or a copy runs" };      /* the log's: no names */
static uint64_t idle_now;               /* how long nobody has touched the computer (the daemon knows it), ms */

/* a program is heard, or records; the name to show in who */
static int sound_now(char *who, size_t cap)
{
    static uint64_t since, heard;
    static struct sctl_item it[24];
    struct sctl_levels lv;
    int fd = sctl_open(), r = H_NONE, plays = 0;
    who[0] = 0;
    if (fd < 0) { since = 0; return H_NONE; }
    int n = sctl_get_items(fd, it, 24);
    if (sctl_io(fd, SCTLIO_LEVELS, &lv) < 0) lv.n = 0;
    dv_close(fd);
    uint64_t now = clock_ms();
    for (int i = 0; i < n && !r; i++) {
        if (it[i].kind != SCTL_APP) continue;
        if (it[i].flags & SCTLF_RECORDS) { r = H_MIC; strlcpy(who, it[i].name, cap); break; }
        if (!(it[i].flags & SCTLF_PLAYS)) continue;
        if (!plays++) strlcpy(who, it[i].name, cap);
        for (uint32_t k = 0; k < lv.n && k < SCTL_LEVELS_N; k++)
            if (lv.lv[k].id == it[i].id && (lv.lv[k].l > 8 || lv.lv[k].r > 8)) { heard = now; strlcpy(who, it[i].name, cap); }
    }
    if (r) return r;
    if (!plays) { since = 0; return H_NONE; }
    if (!since) since = now;
    return now - (heard > since ? heard : since) < 60000 ? H_SOUND : H_NONE;       /* an open stream of silence is no music */
}

static int is_shell(const char *n)
{
    static const char *const v[] = { "sh", "bash", "dvsh", "ash", "dash", "busybox", "zsh", "fish", "ksh", "mksh", "tcsh", "csh" };
    if (*n == '-') n++;
    for (size_t i = 0; i < KARRAY_SIZE(v); i++) if (!strcmp(n, v[i])) return 1;
    return 0;
}

/* a Terminal's foreground group is not its shell: the kernel says which group it is, the shell is the program that has
 * been there longest.  windows: only the Terminal windows' own (the shell's parent is a dv-term), not ssh's or another
 * program's */
static int term_now(int windows)
{
    static struct pline q[128];
    char *b = text_of("/proc/procs", 256 * 1024);
    int n = 0, r = H_NONE, terms[16], nt = 0;
    for (char *l = b; l && *l && n < 128; ) {
        char *e = strchr(l, '\n');
        if (!pline(l, &q[n])) {
            if (q[n].tty >= 0) n++;
            else if (!strcmp(q[n].name, "dv-term") && nt < 16) terms[nt++] = q[n].pid;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    for (int i = 0; i < n && !r; i++) {
        int first = i, fg = 0, live = 0, mine = !windows;
        for (int k = 0; k < i; k++) if (q[k].tty == q[i].tty) first = -1;          /* this Terminal had its turn */
        if (first < 0) continue;
        for (int k = 0; k < n; k++) if (q[k].tty == q[i].tty && q[k].start < q[first].start) first = k;
        for (int k = 0; k < nt; k++) mine |= q[first].ppid == terms[k];
        if (!mine) continue;
        char path[24];
        ksnprintf(path, sizeof path, "/dev/pts/%d", q[i].tty);
        int fd = dv_open(path, 0400 /* O_NOCTTY */ | DV_O_NONBLOCK | DV_O_CLOEXEC, 0);
        if (fd < 0) continue;
        long e = dv_syscall(16, fd, 0x540F /* TIOCGPGRP */, (long)&fg, 0, 0, 0);
        dv_close(fd);
        if (e < 0) continue;
        for (int k = 0; k < n; k++) live |= q[k].tty == q[i].tty && q[k].pgid == fg;
        if ((live && fg != q[first].pgid) || !is_shell(q[first].name)) r = H_TERM;
    }
    return r;
}

/* term-hold: a command runs in a Terminal window (a build, ssh): sw_app_unsaved("terminal") says so, so an
 * update neither restarts Terminal nor closes it for the new desktop program until the command has ended */
int sw_term_cmd_runs(void)
{
    static int was;
    int r = term_now(1) == H_TERM;
    if (r != was)
        klog(KLOG_NOTICE, r ? "update: a command runs in a Terminal: the update does not close Terminal until it ends"
                            : "update: no command runs in a Terminal any more");
    was = r;
    return r;
}

/* restart-hold: the number in a pid file, when that process still runs (and its name has comm in it, if one is given) */
static int pid_runs(const char *file, const char *comm)
{
    char *t = text_of(file, 32), p[48];
    int pid = t ? (int)kstrtol(t, 0, 10) : 0;
    kmfree(t);
    if (pid < 2) return 0;
    ksnprintf(p, sizeof p, comm ? "/proc/%d/comm" : "/proc/%d/stat", pid);
    t = text_of(p, 256);
    int r = t && (!comm || strstr(t, comm));
    kmfree(t);
    return r;
}

/* QEMU's own pid file in a runtime folder (Virtual Machines and vmctl start it with -pidfile <XDG_RUNTIME_DIR>/vm-NAME.pid) */
static int vm_pidfiles(void)
{
    static const char *const dirs[] = { "/run/user", "/tmp" };
    int r = 0;
    for (size_t d = 0; d < KARRAY_SIZE(dirs) && !r; d++) {
        char *names = 0, *x, path[160];
        int n = upd_dir_names(dirs[d], &names);
        x = names;
        for (int i = 0; i < n && !r; i++, x += strlen(x) + 1) {
            if (d == 1) {                                          /* XDG_RUNTIME_DIR unset: /tmp itself */
                size_t l = strlen(x);
                if (!strncmp(x, "vm-", 3) && l > 4 && !strcmp(x + l - 4, ".pid")) { ksnprintf(path, sizeof path, "/tmp/%s", x); r = pid_runs(path, "qemu"); }
                continue;
            }
            char *in = 0, *y;
            ksnprintf(path, sizeof path, "/run/user/%s", x);
            int m = upd_dir_names(path, &in);
            y = in;
            for (int k = 0; k < m && !r; k++, y += strlen(y) + 1) {
                size_t l = strlen(y);
                if (strncmp(y, "vm-", 3) || l <= 4 || strcmp(y + l - 4, ".pid")) continue;
                char f[224];
                ksnprintf(f, sizeof f, "%s/%s", path, y);
                r = pid_runs(f, "qemu");
            }
            kmfree(in);
        }
        kmfree(names);
    }
    return r;
}

static int is_job(const char *n)
{
    static const char *const v[] = { "dv-install", "apk", "cp", "mv", "rsync", "dd", "tar", "unzip", "mkfs.ext4", "mke2fs" };
    for (size_t i = 0; i < KARRAY_SIZE(v); i++) if (!strcmp(n, v[i])) return 1;
    return 0;
}

/* QEMU runs, whoever started it (Virtual Machines, vmctl headless, a Terminal, another computer); an installation or a copy.
 * The first of these that is found, in that order */
static int vm_now(void)
{
    char *b = text_of("/proc/procs", 256 * 1024);
    struct pline q;
    int r = H_NONE;
    for (char *l = b; l && *l && r != H_VM; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        const char *cmd = strchr(l, '\t');
        cmd = cmd ? cmd + 1 : "";
        if (!pline(l, &q)) {
            int k = !strncmp(q.name, "qemu-system", 11) || !strncmp(q.name, "qemu-kvm", 8) || strstr(cmd, "qemu-system") ? H_VM :
                    is_job(q.name) ? H_JOB : H_NONE;
            if (k && (!r || k < r)) r = k;                         /* H_VM < H_JOB */
        }
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    /* what /proc/procs may have left out */
    if (r != H_VM && vm_pidfiles()) r = H_VM;
    return r;
}

/* image-root: DeviOS started from an image file on Windows' drive; its drive is /dev/nvme<c>img1 (nvme_img.c).
 * The firmware starts Windows first there, so a restart would end in Windows: such a computer never restarts by itself */
static int image_root(void)
{
    static int is;
    static uint64_t at;
    uint64_t now = clock_ms();
    if (is || (at && now - at < 60000)) return is;
    at = now;
    char *names = 0, *x;
    int n = upd_dir_names("/dev", &names);
    x = names;
    for (int i = 0; i < n && !is; i++, x += strlen(x) + 1) is = !strncmp(x, "nvme", 4) && strstr(x, "img");
    kmfree(names);
    if (is) klog(KLOG_NOTICE, "update: DeviOS runs from an image file here (Windows starts first): a restart is only ever offered");
    return is;
}

/* a window over the whole screen that has the keyboard.  Nothing tells it to other programs, but the compositor writes it
 * into the kernel's log (user/comp/wm.c): "ui: content "T" X,Y,W,H" when a window opens, changes its size or its title
 * (one with a frame never starts at 0,0), "wm: focus|close|minimize "T"".  T is the title, or its length only */
static void title_in(const char *l, char *out, size_t cap)          /* what is between the first quote and the last one */
{
    const char *a = strchr(l, '"'), *z = a ? strrchr(l, '"') : 0;
    size_t n = 0;
    for (a = a ? a + 1 : 0; a && a < z && n + 1 < cap; a++) out[n++] = *a == '"' ? '\'' : *a;
    out[n] = 0;
}
static int full_now(void)
{
    static char full[63], t[63];
    int front = 0;
    char *b = text_of("/proc/kmsg", 1u << 20);
    full[0] = 0;
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n'), *m;
        if (e) *e = 0;
        if ((m = strstr(l, " app dvcomp: ")) && m - l < 24) {        /* "LEVEL MS TEXT" */
            m += 13;
            title_in(m, t, sizeof t);
            int same = full[0] && !strcmp(t, full);
            if (!strncmp(m, "ui: content ", 12)) {
                char *q = strrchr(m, '"');
                if (q && !strncmp(q, "\" 0,0,", 6)) { front |= !full[0]; strlcpy(full, t[0] ? t : "-", sizeof full); }
                else if (same) full[0] = 0;
            } else if (!strncmp(m, "wm: focus ", 10)) front = same;
            else if (!strncmp(m, "wm: minimize ", 13)) front = front && !same;
            else if (!strncmp(m, "wm: close ", 10) && same) full[0] = 0;
        } else if (strstr(l, " wm: desktop up ")) full[0] = 0;       /* another compositor */
        l = e ? e + 1 : 0;
    }
    kmfree(b);
    return full[0] && front ? H_FULL : H_NONE;
}

/* the figures of the last minute; -1: there are none yet.  was: what held at the last look; data and a busy program that
 * held go on doing so down to two thirds of what it took, so that one at the edge does not start the minute again and again */
static int load_now(int was, char *who, size_t cap)
{
    uint64_t now = clock_ms();
    int from = from_when(now), top = -1;
    who[0] = 0;
    if (from < 0) return -1;
    uint64_t ms = S[sc].ms - S[from].ms, filled = 0;
    if (!ms) return -1;
    /* a disk fills: each step on its own, so that a deletion in between does not hide it */
    for (int k = from; k != sc; k = (k + 1) % NSAMP) {
        const struct samp *a = &S[k], *b = &S[(k + 1) % NSAMP];
        if (a->disks != b->disks) continue;                      /* a stick came or went */
        for (uint32_t d = 0; d < a->disks; d++) if (a->disk[d] > b->disk[d]) filled += a->disk[d] - b->disk[d];
    }
    uint64_t rx = S[sc].rx - S[from].rx, tx = S[sc].tx - S[from].tx, net = rx > tx ? rx : tx;
    uint64_t lim = ((uint64_t)NET_MB << 20) * (was == H_NET ? 2 : 3) / 3, pct = BUSY_PCT * (was == H_BUSY ? 2 : 3) / 3;
    if (S[sc].rx < S[from].rx || S[sc].tx < S[from].tx) net = 0;  /* an interface went */
    if (net >= lim) { if (!net_since) net_since = S[from].ms; }
    else if (net < lim / 2) net_since = 0;
    /* the processors: the programs' time, without DeviOS's services and without those that never rest */
    uint64_t all = 0, off = 0, mine = 0;
    for (int i = 0; i < NPROG; i++) {
        struct prg *g = &P[i];
        if (!g->pid) continue;
        uint64_t u = (uint64_t)used(g, from) * 10;               /* ms */
        all += u;
        if (g->own) { mine += u; continue; }
        if (u * 100 >= ms * (BUSY_PCT - 10)) { if (!g->since) g->since = S[from].ms; }
        else if (u * 100 < ms * (BUSY_PCT / 2)) g->since = 0;
        if (g->since && now - g->since > (uint64_t)LONG_H * 3600000) { off += u; continue; }
        if (top < 0 || u > (uint64_t)used(&P[top], from) * 10) top = i;
    }
    uint64_t ap = (S[sc].ap - S[from].ap) * 10, sum = ap > all ? ap : all;       /* ap: also those that began and ended in between */
    sum = sum > mine + off ? sum - mine - off : 0;
    if (filled >= (uint64_t)COPY_MB << 20) return H_COPY;
    if (net >= lim && now - net_since <= (uint64_t)LONG_H * 3600000) { ksnprintf(who, cap, "%s", rx >= tx ? "in" : "out"); return H_NET; }
    if (sum * 100 >= ms * pct) {
        if (top >= 0 && (uint64_t)used(&P[top], from) * 1000 >= sum * 50) strlcpy(who, P[top].name, cap);      /* half of it and more */
        return H_BUSY;
    }
    return H_NONE;
}

/* H_*, or -1: nothing that is seen at once, and no figures of the last minute yet */
static int hold_now(char *why, size_t cap)
{
    static int was;
    char who[48];
    int s = upd_sp()->state, k = H_NONE;
    if (sw_mode == SW_DAEMON ? s == UPD_FETCHING || s == UPD_APPLYING || s == UPD_BUILDING : 0) k = H_INSTALL;
    who[0] = 0;
    if (!k) {
        struct sw_check c;
        sw_check_get(&c);
        if (c.running) k = H_CHECK;
    }
    if (!k) {
        k = sound_now(who, sizeof who);
        if (who[0] >= 'a' && who[0] <= 'z') who[0] = 0;          /* a command of the Terminal: "play is playing sound" says nothing */
    }
    if (!k) k = vm_now();
    if (!k) k = term_now(0);
    if (!k) {
        static uint64_t at;                 /* asking the session starts a program: every 5 s is enough */
        static int t;
        static char tw[48];
        if (!at || clock_ms() - at >= 5000) { t = sw_unsaved(tw, sizeof tw); at = clock_ms(); }
        if (t) { k = H_TEXT; strlcpy(who, tw, sizeof who); }
    }
    if (!k && idle_now < (uint64_t)FULL_H * 3600000) k = full_now();
    if (!k) { look(); k = load_now(was, who, sizeof who); }
    was = k;
    if (!k && sw_mode == SW_DAEMON) { if (upd_enter()) k = H_INSTALL; else upd_leave(); }      /* another process of ours has the lock */
    switch (k) {
    case H_INSTALL: strlcpy(why, "A program is being installed.", cap); break;
    case H_CHECK: strlcpy(why, "DeviOS's files are being checked.", cap); break;
    case H_SOUND: ksnprintf(why, cap, who[0] ? "%s is playing sound." : "Sound is playing.", who); break;
    case H_MIC: ksnprintf(why, cap, who[0] ? "%s is recording sound." : "Sound is being recorded.", who); break;
    case H_TERM: strlcpy(why, "A command is running in a Terminal.", cap); break;
    case H_FULL: strlcpy(why, "A window fills the whole screen.", cap); break;
    case H_VM: strlcpy(why, "A virtual machine is running.", cap); break;
    case H_JOB: strlcpy(why, "An installation or a copy is running.", cap); break;
    case H_COPY: strlcpy(why, "Files are being copied or saved.", cap); break;
    case H_NET: strlcpy(why, who[0] == 'i' ? "A download is running." : "Something is being sent over the network.", cap); break;
    case H_TEXT: ksnprintf(why, cap, who[0] ? "%s has something that is not saved." : "Something is not saved.", who); break;
    case H_BUSY: ksnprintf(why, cap, who[0] ? "The program %s is busy." : "A program is busy.", who); break;
    default: if (cap) why[0] = 0;
    }
    return k;
}

int sw_hold(char *why, size_t cap)
{
    static char last[96];
    static int k;
    static uint64_t at;
    uint64_t now = clock_ms();
    if (!at || now - at >= 1000) {              /* a page may ask as often as it draws */
        k = hold_now(last, sizeof last);
        at = clock_ms();
    }
    if (why && cap) strlcpy(why, last, cap);
    return k > H_NONE;
}

/* ================================================================ the restart by itself */
int sw_restart_auto(void) { return upd_restart_auto() && !image_root(); }      /* restart-hold: an image-root computer only asks */

static uint64_t cd_end;                         /* the countdown's end (clock_ms), 0: none runs */
static int cd_said, told;                       /* told: the reason the log has already (H_*) */

int sw_restart_in(void)
{
    uint64_t end = cd_end, now = clock_ms();
    if (sw_mode != SW_DAEMON) {
        char *b = text_of(R_FILE, 64);
        end = b && !strncmp(b, "ms=", 3) ? (uint64_t)kstrtoull(b + 3, 0, 10) : 0;
        kmfree(b);
    }
    if (!end || end > now + (COUNT_S + 2) * 1000 || now > end + 15000) return 0;       /* a file from another start says nothing */
    return end <= now ? 1 : (int)((end - now + 999) / 1000);
}

void sw_hold_init(void)
{
    vfs_unlink(R_FILE);
    cd_end = 0;
}

static const char own_core_is[] = "the changed core of DeviOS";

static void call_off(const char *why)
{
    if (!cd_end) return;
    cd_end = 0;
    vfs_unlink(R_FILE);
    klog(KLOG_NOTICE, "update: the restart by itself is called off: %s", why);
}

/* Full mode (apps/keeper/own.h, OWN_FULL): the next start tries a core of the owner's own, or DeviOS's in the place of such a one, and nobody is asked for
 * the restart.  /proc/bootslot: "this A ok", "block valid B armed ..", "slot B .. ID" */
static int own_waits(uint64_t now)
{
    static uint64_t at;
    static int is;
    struct vfs_stat st;
    char me = 0, next = 0, id[2][24] = { "", "" };
    if (at && now - at < 5000) return is;
    at = now;
    is = 0;
    if (vfs_stat(OWN_FULL, &st)) return 0;
    char *b = text_of("/proc/bootslot", 4096);
    for (char *l = b, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        if (!strncmp(l, "this ", 5)) me = l[5];
        if (!strncmp(l, "block valid ", 12) && l[12] && l[13] && !strncmp(l + 16, "armed", 5)) next = l[14];
        if (!strncmp(l, "slot ", 5) && strrchr(l, ' ') > l + 5) for (int k = 0; k < 2; k++) if (l[5] == (k ? next : me)) strlcpy(id[k], strrchr(l, ' ') + 1, sizeof id[k]);
    }
    kmfree(b);
    int mine = !strncmp(id[0], "own-", 4) || !strncmp(id[0], "kept-", 5);
    is = next && next != me && (!strncmp(id[1], "own-", 4) || (mine && strncmp(id[1], "kept-", 5)));
    return is;
}

/* the Simple desktop (docs/accounts.md, user/login/simple.h): the account on the screen is never asked about a restart.
 * Its restart waits for the night (QUIET_FROM..QUIET_TO local time) or for an account without it on the screen, and then
 * comes with no notice and no window.  Read here without the accounts code: /run/devios/account's home, its desktop.conf */
#define QUIET_FROM 1
#define QUIET_TO   5
static int simple_on_screen(void)
{
    char *a = text_of("/run/devios/account", 512), home[128], path[160];
    int on = 0;
    if (!a) return 0;
    const char *s = a;
    for (int f = 0; f < 2 && *s; f++) { while (*s && *s != ' ') s++; while (*s == ' ') s++; }   /* UID NAME HOME ... */
    size_t k = 0;
    while (*s && *s != ' ' && *s != '\n' && k < sizeof home - 1) home[k++] = *s++;
    home[k] = 0;
    kmfree(a);
    if (home[0] != '/') return 0;
    ksnprintf(path, sizeof path, "%s/.config/devios/desktop.conf", home);
    char *d = text_of(path, 16384);
    if (!d) return 0;
    for (const char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
        if (!strncmp(l, "simple=", 7)) on = l[7] == '1';
    kmfree(d);
    return on;
}
static int quiet_hours(void)
{
    struct clock_tm tm;
    clock_localtime((int64_t)(clock_time_ms() / 1000), &tm);
    return tm.year > 2000 && tm.hour >= QUIET_FROM && tm.hour < QUIET_TO;
}

/* restart-hold: an offered restart (a VM runs, an image-root computer, restart=offer) never opens Software by
 * itself: one quiet notice for each build, "Restart to finish the update", whose click opens Software, beside the taskbar's update
 * button.  Not on the Simple desktop (its restart comes at night).  The file keeps it to one over a restart of this daemon too */
#define N_FILE D_ENG "/restart-told.txt"
void sw_restart_notice(const char *build)
{
    char *had = text_of(N_FILE, 64);
    int told_it = had && !strcmp(had, build ? build : "");
    kmfree(had);
    if (told_it || !build || !build[0] || simple_on_screen()) return;
    vfs_mkdir_p(D_ENG, 0755);
    vfs_write_all(N_FILE, build, strlen(build));
    sw_notify("Restart to finish the update", "DeviOS waits until you restart it. Click here to open Software.", UI_ICON_INSTALLER);
    klog(KLOG_NOTICE, "update: restart offered quietly for %s (a notice; Software opens only when it is clicked)", build);
}

static void notice(int s, const char *label)
{
    char t[64], b[160];
    if (simple_on_screen()) return;                              /* the Simple desktop: no notice */
    if (s >= COUNT_S) ksnprintf(t, sizeof t, "DeviOS restarts in one minute");
    else ksnprintf(t, sizeof t, "DeviOS restarts in %d seconds", s);
    if (label == own_core_is) ksnprintf(b, sizeof b, "Then it runs with the core that DeviBuilder changed. Press a key or move the mouse to put it off.");
    else ksnprintf(b, sizeof b, "It finishes the update%s%s. Press a key or move the mouse to put it off.", label[0] ? " to " : "", label);
    sw_notify(t, b, UI_ICON_INSTALLER);
}

int sw_restart_tick(int wait, uint64_t offered, uint64_t idle, const char *label)
{
    static uint64_t next, own_at;
    static int own_goes;
    uint64_t now = clock_ms();
    int own = !wait && !own_goes && own_waits(now);
    idle_now = idle;
    if (!own) own_at = 0;
    else {
        if (!own_at) own_at = now;
        wait = 1;
        offered = now - own_at;
        label = own_core_is;
    }
    if (!wait) {
        call_off("nothing waits for a restart any more");
        told = 0;
        return 0;
    }
    uint64_t quiet = (uint64_t)upd_knob("update.restart_idle_s", 120) * 1000;
    if (idle < quiet || offered < (uint64_t)upd_knob("update.restart_s", 20) * 1000) {
        call_off(idle < quiet ? "somebody uses the computer" : "\"Not now\"");
        told = 0;
        if (idle + 62000 >= quiet) look();                      /* the last minute is known when it is needed */
        return 0;
    }
    if (!cd_end && now < next) return 0;                         /* while something holds: a look every 5 s is enough */
    next = now + 5000;
    int simple = simple_on_screen();
    if (simple && !quiet_hours()) {                              /* the Simple desktop: not while its user may be there */
        call_off("the account on the screen has the Simple desktop: it waits for the night");
        if (told != -2) klog(KLOG_NOTICE, "update: the restart into %s waits for the night (Simple desktop)", label);
        told = -2;
        return 0;
    }
    if (image_root()) {                                          /* restart-hold: the firmware would start Windows */
        call_off("DeviOS runs from an image file");
        if (told != -3) klog(KLOG_NOTICE, "update: the restart into %s waits for you: DeviOS runs from an image file and Windows would start first", label);
        if (told != -3 && !own) sw_restart_notice(upd_sp()->restart_build);
        told = -3;
        return 0;
    }
    if (!sw_restart_auto()) { call_off("restarts are only offered (Settings)"); return 0; }
    char why[96];
    int k = hold_now(why, sizeof why);
    if (k > H_NONE) {
        static char offered_for[48];
        call_off(h_word[k]);
        if (told != k) klog(KLOG_NOTICE, "update: the restart into %s waits: %s", label, h_word[k]);
        told = k;
        /* restart-hold: a virtual machine may run for days: the restart is offered (a quiet notice), never done by itself */
        if (H_LONG(k) && !own && strcmp(offered_for, label)) {
            strlcpy(offered_for, label, sizeof offered_for);
            klog(KLOG_NOTICE, "update: the restart into %s is only offered while %s", label, h_word[k]);
            sw_restart_notice(upd_sp()->restart_build);
        }
        return 0;
    }
    if (k < 0) { next = now + 1000; return 0; }                  /* no figures yet */
    if (!cd_end) {
        char b[40];
        struct upd_status *st = upd_sp();
        cd_end = now + COUNT_S * 1000;
        cd_said = 0;
        told = 0;
        ksnprintf(b, sizeof b, "ms=%llu\n", (unsigned long long)cd_end);
        vfs_mkdir_p(D_ENG, 0755);
        vfs_write_all(R_FILE, b, strlen(b));
        klog(KLOG_NOTICE, "update: nobody is here and nothing runs: restarting into %s in %d s", label, COUNT_S);
        if (own) { notice(COUNT_S, label); return 0; }
        char x[24];
        if (st->number > 0) ksnprintf(b, sizeof b, "Build %s", build_num(x, sizeof x, st->number, UPD_POINT(st)));
        else b[0] = 0;
        notice(COUNT_S, b);
        /* restart-hold: no Software window by itself; the notice above says how to put it off (a key, the mouse) */
        return 0;
    }
    if (now >= cd_end) {
        vfs_unlink(R_FILE);
        cd_end = 0;
        if (!own) return 1;
        klog(KLOG_NOTICE, "update: restarting by itself into %s", label);
        own_goes = 1;
        power_request(1);                                        /* not the updater's restart: that one may swap the core, and an own one has its one try */
        return 0;
    }
    if (!cd_said && cd_end - now <= 15000) {
        cd_said = 1;
        notice((int)((cd_end - now + 999) / 1000), own ? label : "");
    }
    return 0;
}

/* ================================================================ the pause */
/* a clock that plainly shows the wrong time: before the day the installed build was made (the test laptop's battery
 * is old; the network sets the clock soon after the start) */
static int clock_wrong(int64_t now)
{
    const char *b = upd_sp()->built;             /* "2026-12-23 00:58:40" */
    int y = b[0] ? (int)kstrtol(b, 0, 10) : 0, m = b[0] ? (int)kstrtol(b + 5, 0, 10) : 0;
    struct clock_tm tm;
    clock_gmtime(now, &tm);
    return y > 2000 && (tm.year < y || (tm.year == y && tm.mon < m));
}

int64_t sw_pause_get(void)
{
    char v[32];
    int64_t now = clock_time();
    if (!upd_conf_get("pause", v, sizeof v)) return 0;
    int64_t until = (int64_t)kstrtoll(v, 0, 10);
    if (until <= now) {
        if (sw_mode == SW_DAEMON) {
            klog(KLOG_NOTICE, "update: the pause is over");
            upd_conf_set("pause", 0);
        }
        return 0;
    }
    /* farther away than any pause: the clock is wrong, or was when it was set.  Until the network has set it (ten
     * minutes at most) the pause still counts; then a line that says "for years" says nothing */
    if (until - now > PAUSE_MAX) return clock_wrong(now) && clock_ms() < 600000 ? until : 0;
    return until;
}

int sw_pause_set(int64_t until)
{
    char v[32];
    int64_t now = clock_time();
    if (until && until <= now) return -EINVAL;
    if (until > now + PAUSE_MAX) until = now + PAUSE_MAX;
    ksnprintf(v, sizeof v, "%lld", (long long)until);
    int rc = upd_conf_set("pause", until ? v : 0);
    if (rc) return rc;
    if (until) {
        char t[40];
        struct clock_tm tm;
        clock_localtime(until, &tm);
        clock_strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm);
        klog(KLOG_NOTICE, "update: automatic updates pause until %s", t);
    } else klog(KLOG_NOTICE, "update: automatic updates go on");
    return 0;
}

/* ================================================================ the server is away */
static int64_t line_num(const char *b, const char *key)
{
    size_t k = strlen(key);
    for (const char *l = b; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
        if (!strncmp(l, key, k) && l[k] == '=') return (int64_t)kstrtoll(l + k + 1, 0, 10);
    return 0;
}

void sw_away_set(int away)
{
    struct vfs_stat sb;
    int known = !vfs_stat(A_FILE, &sb);          /* a server that answers costs no write */
    if (!away) {
        if (known) vfs_unlink(A_FILE);
        return;
    }
    char *b = known ? text_of(A_FILE, 128) : 0, n[80];
    int64_t now = clock_time(), since = b ? line_num(b, "since") : 0;
    kmfree(b);
    if (since <= 0 || since > now || clock_wrong(since)) since = now;      /* clock_wrong: from before the network set the clock */
    ksnprintf(n, sizeof n, "since=%lld\ntried=%lld\n", (long long)since, (long long)now);
    vfs_mkdir_p(D_ENG, 0755);
    vfs_write_all(A_FILE, n, strlen(n));
}

/* 1: the last look got no answer; 2: none has for more than a day (the moment for a sentence about it) */
int sw_away(int64_t *tried)
{
    char *b = text_of(A_FILE, 128);
    int64_t t = b ? line_num(b, "tried") : 0, since = b ? line_num(b, "since") : 0;
    kmfree(b);
    if (tried) *tried = t;
    return !t ? 0 : t - since > 86400 ? 2 : 1;
}

/* ================================================================ auto-update: programs restart at once */
/* The owner: "just have the updates push automatically and restart whatever app it needs to".  An update that changes a
 * running program restarts it right after its files are in (the session brings its windows back, dv-session's restart).
 * The one exception: a program with work that is not saved (sw_app_unsaved): it is noted in U_FILE and restarted by the
 * daemon right after that work is saved or its windows are closed.  Settings > Updates, "Restart apps right away after an
 * update" (update.conf apps=now|wait, now by default) brings back the old way: programs take their new files when they
 * next start, the desktop program waits for a moment with no window open, and the notices are shown. */
#define U_FILE D_ENG "/unsaved-wait.txt"  /* "<app id> <from> <to>" for each program that waits for its work to be saved */
#define U_MAX 16
int session_app_restart(const char *app_id, const char *from, const char *to);   /* sw_kapi.c */

int sw_apps_now(void)
{
    char v[16];
    return !upd_conf_get("apps", v, sizeof v) || strncmp(v, "wait", 4);
}

struct u_ent { char id[48], from[24], to[24]; };
static int u_load(struct u_ent *v, int max)
{
    void *d = 0;
    size_t n = 0;
    int k = 0;
    if (vfs_read_all(U_FILE, &d, &n, 8192) || !d) { kmfree(d); return 0; }
    for (char *l = d; l && *l && k < max; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *a = strchr(l, ' '), *b = a ? strchr(a + 1, ' ') : 0;
        if (a && b) {
            *a = *b = 0;
            strlcpy(v[k].id, l, sizeof v[k].id);
            strlcpy(v[k].from, a + 1, sizeof v[k].from);
            strlcpy(v[k].to, b + 1, sizeof v[k].to);
            if (v[k].id[0]) k++;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return k;
}
static void u_save(const struct u_ent *v, int n)
{
    if (!n) { vfs_unlink(U_FILE); return; }
    char b[U_MAX * 100];
    size_t o = 0;
    for (int i = 0; i < n && o + 100 < sizeof b; i++)
        o += (size_t)ksnprintf(b + o, sizeof b - o, "%s %s %s\n", v[i].id, v[i].from[0] ? v[i].from : "-", v[i].to[0] ? v[i].to : "-");
    vfs_mkdir_p(D_ENG, 0755);
    vfs_write_all(U_FILE, b, o);
}

static int run_restarted, run_waited;
void sw_apps_run_begin(void) { run_restarted = run_waited = 0; }
void sw_apps_run_end(void)
{
    if (run_restarted || run_waited)
        klog(KLOG_NOTICE, "update: restarted %d program%s (%d waited for unsaved work)", run_restarted, run_restarted == 1 ? "" : "s",
             run_waited);
    run_restarted = run_waited = 0;
}

int sw_apps_restart(const char *id, const char *from, const char *to)
{
    struct u_ent v[U_MAX];
    int run = sw_app_running(id);
    if (run && sw_app_unsaved(id)) {
        int n = u_load(v, U_MAX), i = 0;
        while (i < n && strcmp(v[i].id, id)) i++;
        if (i == n && n < U_MAX) { n++; strlcpy(v[i].id, id, sizeof v[i].id); strlcpy(v[i].from, from ? from : "", sizeof v[i].from); }
        if (i < n) strlcpy(v[i].to, to ? to : "", sizeof v[i].to);        /* the first "from", the newest "to" */
        u_save(v, n);
        run_waited++;
        return 1;
    }
    int r = session_app_restart(id, from, to);
    if (!r && run) run_restarted++;
    return r;
}

/* the daemon, each second (a look at the session every 3 s, and only while something waits) */
void sw_apps_tick(void)
{
    static uint64_t next;
    struct vfs_stat sb;
    uint64_t now = clock_ms();
    if (now < next || vfs_stat(U_FILE, &sb)) return;
    next = now + 3000;
    struct u_ent v[U_MAX];
    int n = u_load(v, U_MAX), k = 0, done = 0;
    for (int i = 0; i < n; i++) {
        if (sw_app_running(v[i].id) && sw_app_unsaved(v[i].id)) { v[k++] = v[i]; continue; }
        int r = session_app_restart(v[i].id, strcmp(v[i].from, "-") ? v[i].from : "", strcmp(v[i].to, "-") ? v[i].to : "");
        if (r == -EBUSY) { v[k++] = v[i]; continue; }
        done++;
    }
    if (k != n) u_save(v, k);
    if (done)
        klog(KLOG_NOTICE, "update: restarted %d program%s after the work was saved (%d still wait%s)", done, done == 1 ? "" : "s", k,
             k == 1 ? "s" : "");
}
