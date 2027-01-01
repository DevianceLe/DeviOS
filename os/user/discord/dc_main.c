/* dc_main.c -- dv-discord: starts Discord's own Linux app (docs/discord.md, package app-discord).
 *
 *   dv-discord [discord://...]     starts it, or shows it when it runs already (one_claim: one Discord at a time, the link goes to that one); the
 *                                  first time its installer is fetched from Discord before that
 *   dv-discord --installer FILE    the same with an installer that is here already; its hash has to be right all the same
 *   xdg-open ADDRESS               as /usr/lib/discord/xdg-open, behind the fence: a link in Discord (dc_link.c)
 *
 * DISCORD RUNS BEHIND THE FENCE OR NOT AT ALL.  Everything in DeviOS is root, and Chromium's own sandbox does not run here: so DeviOS's fence stands around all
 * of Discord (user/include/fence.h, DVFP_BIG; what is open to it: docs/fence.md).  When the fence cannot be put up, this says so and starts nothing; there is no
 * switch, variable or file that starts Discord without it.  This program is the only one that linux.ko lets use DVFP_BIG.
 *
 * What Discord prints goes nowhere: names and messages could be in it, and they do not belong in the log. */
#include "discord.h"
#include "debdata.h"
#include "lxlook.h"
#include "gpuuse.h"

#define NR_dup2     33
#define NR_fcntl    72
#define F_DUPFD_CLOEXEC 1030
#define NR_fork     57
#define NR_execve   59
#define NR_wait4    61
#define NR_kill     62
#define NR_chdir    80
#define NR_setsid  112
#define NR_sendto   44
#define NR_bind     49
#define NR_listen   50
#define NR_getsockopt 55
#define NR_readlink 89
#define NR_rt_sigaction 13
#define NR_accept4 288
#define MSG_NOSIGNAL 0x4000
#define SIGPIPE_    13
#define SIGTERM_    15
#define SIGKILL_     9
#define SIGUSR2_    12

void dc_say(int bad, const char *fmt, ...)
{
    char b[400];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b - 1, fmt, ap);
    __builtin_va_end(ap);
    wl_ask(4, "sss", "Discord", b, bad ? "warning" : "info");
    strlcat(b, "\n", sizeof b);
    dv_write(2, b, strlen(b));
}

static void quiet(int from)                             /* 0, 1 and 2 from `from` on: nothing */
{
    int nul = dv_open("/dev/null", 2, 0);
    for (int i = from; nul >= 0 && i < 3; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
    if (nul > 2) dv_close(nul);
}
static int over(int st) { return st & 127 ? 128 + (st & 127) : st >> 8 & 255; }
static void sig_set(int sig, uint64_t how)              /* rt_sigaction: 0 SIG_DFL, 1 SIG_IGN */
{
    struct { uint64_t handler, flags, restorer, mask; } a = { how, 0, 0, 0 };
    dv_syscall(NR_rt_sigaction, sig, (long)&a, 0, 8, 0, 0);
}

int dc_run(char *const *av)
{
    static char *const env[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", "USER=user", "XDG_RUNTIME_DIR=/run/user/0", "WAYLAND_DISPLAY=wayland-0", 0 };
    int st = 0;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        quiet(0);
        sig_set(SIGPIPE_, 0);                           /* start() ignores it */
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(127);
    }
    if (pid < 0) return 127;
    while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    return over(st);
}

static int link_ok(const char *s)                       /* discord://..., and nothing in it that is no address */
{
    size_t n = strlen(s);
    if (n > 1000 || strncmp(s, "discord:", 8)) return 0;
    for (size_t i = 0; i < n; i++) if ((uint8_t)s[i] <= ' ' || (uint8_t)s[i] >= 127) return 0;
    return 1;
}

/* ------------------------------------------------------------ discord-one: Discord's own lock (Chromium's, which would hand the
 * second start to the first) does not see across fences.  Two ran at once, each with a sound server at the same socket, and a call's sound broke.
 * So the dv-discord that runs (outside the fence) has a door, DC_ONE: a second start knocks, says "show" (and a discord:// link it was given), and
 * ends.  The one that runs asks dv-compositor to bring its fence's window to the front (dv_session_v1.show_fence, version 3; an older one: a notice
 * where the icon is) and tells the stayer, which has Discord show its window (its tray icon's Activate, as a left click does) or hands the link to
 * Discord the Linux way: Discord's own program once more, inside the same fence, where Chromium's lock passes it to the one that runs.
 * Only a dv-discord may knock (SO_PEERCRED, its file).  Nothing behind any fence can reach the door: linux.ko joins no socket from in there to one
 * outside but the desktop's. */
#ifndef DC_ONE
#define DC_ONE      "/run/dv-discord.sock"
#define DC_ONE_PID  "/run/dv-discord.pid"               /* whose door it is: a door with nobody behind it is cleared away, a busy one not */
#endif
#define ONE_WAIT_MS 4000                                /* how long a second start waits for the answer */
static int one_fd = -1;

static int is_dvd(int pid)                              /* that process is a dv-discord: this program's file, or the package's */
{
    char p[40], a[160], b[160];
    ksnprintf(p, sizeof p, "/proc/%d/exe", pid);
    long n = dv_syscall(NR_readlink, (long)p, (long)a, sizeof a - 1, 0, 0, 0);
    long m = dv_syscall(NR_readlink, (long)"/proc/self/exe", (long)b, sizeof b - 1, 0, 0, 0);
    if (n <= 0) return 0;
    a[n] = 0;
    b[m > 0 ? m : 0] = 0;
    return !strcmp(a, "/usr/bin/dv-discord") || (m > 0 && !strcmp(a, b));
}
static int sends(int fd, const char *b, size_t n)       /* never SIGPIPE: the other side may be gone */
{
    for (size_t k = 0; k < n; ) {
        long r = dv_syscall(NR_sendto, fd, (long)(b + k), (long)(n - k), MSG_NOSIGNAL, 0, 0);
        if (r == -EINTR) continue;
        if (r <= 0) return -1;
        k += (size_t)r;
    }
    return 0;
}
static int one_knock(int fd, const char *link)          /* 1: the one that runs has it; 0: it did not answer in time */
{
    static char b[1100];
    char a = 0;
    ksnprintf(b, sizeof b, "show%s%s\n", link ? " " : "", link ? link : "");
    if (sends(fd, b, strlen(b))) return 0;
    struct dv_pollfd q = { fd, DV_POLLIN, 0 };
    for (uint64_t end = clock_ms() + ONE_WAIT_MS; clock_ms() < end; ) {
        int r = dv_poll(&q, 1, 250);
        if (r > 0) return dv_read(fd, &a, 1) == 1 && a == '1';
        if (r < 0 && r != -EINTR) return 0;
    }
    return 0;
}
/* 0: this one is the one (its door is open); 1: another runs, and has been asked to show Discord; 2: another runs and did not answer (it is still
 * starting); -1: neither could be done (no /run): it starts as before */
static int one_claim(const char *link)
{
    struct dv_sockaddr_un a = { DV_AF_UNIX, "" };
    strlcpy(a.path, DC_ONE, sizeof a.path);
    uint32_t len = (uint32_t)(2 + strlen(a.path) + 1);
    for (int k = 0; k < 2; k++) {
        int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        long r = dv_syscall(NR_bind, fd, (long)&a, len, 0, 0, 0);
        if (!r && (r = dv_syscall(NR_listen, fd, 16, 0, 0, 0, 0))) { dv_close(fd); dv_unlink(DC_ONE); return -1; }
        if (!r) {
            char b[24];
            ksnprintf(b, sizeof b, "%d\n", dv_getpid());
            int pf = dv_open(DC_ONE_PID, 01101 | DV_O_CLOEXEC, 0644);      /* O_WRONLY | O_CREAT | O_TRUNC */
            if (pf >= 0) { dv_write(pf, b, strlen(b)); dv_close(pf); }
            one_fd = fd;
            return 0;
        }
        if (r != -EADDRINUSE) { dv_close(fd); return -1; }
        r = dv_connect(fd, &a, len);
        if (!r) { int told = one_knock(fd, link); dv_close(fd); return told ? 1 : 2; }
        dv_close(fd);
        /* nobody at the door: one that ended without clearing it away -- or one so busy that its queue is full: its pid says which */
        char b[24];
        int pf = dv_open(DC_ONE_PID, DV_O_CLOEXEC, 0);
        long n = pf >= 0 ? dv_read(pf, b, sizeof b - 1) : -1;
        if (pf >= 0) dv_close(pf);
        int pid = n > 0 ? (b[n] = 0, (int)kstrtol(b, 0, 10)) : 0;
        if (pid > 1 && pid != dv_getpid() && !dv_kill(pid, 0) && is_dvd(pid)) return 2;
        dv_unlink(DC_ONE);
        dv_unlink(DC_ONE_PID);
    }
    return -1;
}
static void one_end(void)
{
    if (one_fd < 0) return;
    dv_close(one_fd);
    one_fd = -1;
    dv_unlink(DC_ONE);
    dv_unlink(DC_ONE_PID);
}
/* somebody knocked: a second dv-discord.  cmd: the pipe to the stayer */
static void one_serve(int cmd)
{
    static char b[1100];
    int fd = (int)dv_syscall(NR_accept4, one_fd, 0, 0, DV_O_NONBLOCK | DV_O_CLOEXEC, 0, 0);
    struct { int32_t pid, uid, gid; } cr = { 0, 0, 0 };
    uint32_t cl = sizeof cr;
    if (fd < 0) return;
    if (dv_syscall(NR_getsockopt, fd, 1, 17, (long)&cr, (long)&cl, 0) < 0 || cr.pid <= 1 || !is_dvd(cr.pid)) { dv_close(fd); return; }     /* SO_PEERCRED */
    size_t n = 0;
    struct dv_pollfd q = { fd, DV_POLLIN, 0 };
    for (uint64_t end = clock_ms() + 1000; n < sizeof b - 1 && !memchr(b, '\n', n) && clock_ms() < end; ) {
        if (dv_poll(&q, 1, 200) <= 0) continue;
        long r = dv_read(fd, b + n, sizeof b - 1 - n);
        if (r == -EINTR || r == -EAGAIN) continue;
        if (r <= 0) break;
        n += (size_t)r;
    }
    b[n] = 0;
    char *nl = strchr(b, '\n'), *link = 0;
    if (!nl || strncmp(b, "show", 4) || (b[4] != '\n' && b[4] != ' ')) { dv_close(fd); return; }
    *nl = 0;
    if (b[4] == ' ' && !link_ok(link = b + 5)) { dv_close(fd); return; }
    int gone = sends(fd, "1", 1);                       /* it has given up waiting: then nothing is done for it */
    dv_close(fd);
    if (gone) return;
    /* the desktop first: the window that Discord shows for it may come to the front (show_fence).  An older dv-compositor cannot */
    int v = wl_join() >= 0 ? wl_session_ver() : 0;
    if (v >= 3) wl_ask(7, "");
    static char m[1100];
    ksnprintf(m, sizeof m, "%s%s\n", link ? "L " : "S", link ? link : "");
    if (cmd >= 0) dv_write(cmd, m, strlen(m));
    if (v < 3) dc_say(0, "Discord is open already: its icon is beside the clock.");
    klog(KLOG_INFO, "discord: started once more: the one that runs is shown%s", link ? ", with a link" : "");
}

static const char *why(int e)
{
    if (e == -ENOSYS || e == -EINVAL || e == -EPERM) return "the fence that keeps it in its place is not in this DeviOS: install the newest update";
    if (e == -EAGAIN) return "the fence that keeps it in its place was just renewed: try again in a few minutes";
    return kstrerror(e);
}

/* ------------------------------------------------------------ the stayer's own work besides sound, bus and tray
 * discord-one: dv-discord was started once more (one_serve), and its pipe says so: "S" show, "L LINK" a discord:// link.  Discord shows its window
 * when its tray icon is told Activate, as a left click does; without an icon, and for a link, Discord's own program runs once more, the way a Linux
 * desktop starts it: in the same fence Chromium's lock hands it (and the link) to the Discord that runs, and it ends again at once. */
static char **st_av, **st_env;                          /* walk_in's: Discord's program, its switches up to st_nav, its environment */
static int st_nav;
static uint64_t lone_ms, term_ms;                       /* stragglers: since when only they are left; when the last signal went to them */
static int stray_step;                                  /* 0 none yet, 1 SIGUSR2 went (a restart that waits goes on), 2 SIGTERM went */

static void again(const char *link)
{
    char *av[24];
    int n = 0;
    for (int i = 0; i < st_nav && n < 20; i++) av[n++] = st_av[i];
    if (link) { av[n++] = "--url"; av[n++] = "--"; av[n++] = (char *)link; }
    av[n] = 0;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        for (int fd = 3; fd < 256; fd++) dv_close(fd);  /* the stayer's sockets are its own */
        sig_set(SIGPIPE_, 0);                           /* as Discord got it the first time */
        quiet(0);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)st_env, 0, 0, 0);
        dv_exit_group(127);
    }
    lone_ms = term_ms = 0;                              /* nothing is ended while it comes */
    stray_step = 0;
}
static int strays(int me, int *pids, int cap);
static void heard(int *cmd, int me)
{
    static char b[1200];
    static size_t n;
    long r = dv_read(*cmd, b + n, sizeof b - 1 - n);
    if (r == -EAGAIN || r == -EINTR) return;
    if (r <= 0) { dv_close(*cmd); *cmd = -1; return; }  /* the starter outside has gone */
    n += (size_t)r;
    for (char *nl; (nl = memchr(b, '\n', n)); ) {
        *nl = 0;
        if (b[0] == 'S' && !b[1]) { if (!tray_activate() && strays(me, 0, 0) >= 0) again(0); }    /* no icon: Discord anew, but only when none runs */
        else if (b[0] == 'L' && b[1] == ' ' && link_ok(b + 2)) again(b + 2);
        size_t used = (size_t)(nl + 1 - b);
        memmove(b, nl + 1, n - used);
        n -= used;
    }
    if (n >= sizeof b - 1) n = 0;                       /* a line that long is nobody's */
}

/* discord-one: WHAT IS LEFT BEHIND. Its program, one thread,
 * no window, for hours -- by all signs Chromium's zygote (single-threaded by design; it ends when its line to the browser closes, and did not
 * see that).  The stayer waited for it, and the fence lived on.  Now: once its own child has ended (Discord's installer, which starts the app
 * and goes), the stayer looks every STRAY_LOOK_MS at the other processes of its fence.  A Discord that runs -- also one that started itself anew
 * after an update -- has a browser process with dozens of threads; while there is any process with more than one thread nothing is done.  When for
 * STRAY_MS only single-threaded ones are left, each of them is asked to end (SIGTERM), and STRAY_KILL_MS later the ones still there are ended
 * (SIGKILL).  Only processes of this fence: /proc/N/status answers inside the fence for its own processes alone, and each is signalled by its
 * number, never -1.  The log gets one line with the count, no names. It was no zygote. `Discord --type=relauncher`, ppid 1, one after each of
 * Discord's restarts (its voice watchdog's, about 30 that day).  Electron's relauncher asks for SIGUSR2 at its parent's end (PR_SET_PDEATHSIG),
 * lets the old Discord go, waits for that signal on a signalfd and then starts Discord anew; linux.ko never sent it, so Discord did not come back
 * and the relauncher waited for good, ~220 MB each.  linux.ko sends it now; and here, before SIGTERM, all of them first get SIGUSR2 themselves: a
 * relauncher then starts Discord (a process with threads again: nothing more is done), anything else ends of it as of SIGTERM (its default),
 * and STRAY_KILL_MS later the rest get SIGTERM, then SIGKILL as before.  And the cleanup never ran at all: the test sets STRAY_LEADER to 1). */
#define STRAY_MS      15000
#define STRAY_LOOK_MS  2000
#define STRAY_KILL_MS  3000
#define STRAY_MAX        32
/* discord-one: once Discord's own process is gone, do not wait the full STRAY_MS from the first look: STRAY_GONE_MS.
 * ended.  Left out at the merge, a Discord that updates itself is there before the old one goes (see THE ONE THAT
 * WALKED IN STAYS below) and has many threads, so it would have been ended too; the leftovers were Electron's relauncher, which
 * is single-threaded and gets its SIGUSR2 since ab571421.) */
#define STRAY_GONE_MS  2000
/* the one that walked in: only it comes here, after its own DVF_ENTER, and inside the fence the fence's calls say -EPERM; outside any fence
 * DVF_WHO says 0 (or another fence's leader), and then nothing is done: there /proc and kill reach every program of the machine */
static int stray_leader(int me)
{
    long w = dv_fence(DVF_WHO, me);
    return w == me || w == -EPERM;
}
#ifndef STRAY_OURS                                      /* its own session's processes, and no DVF_WHO */
#define STRAY_OURS(pid, me) 1                           /* inside the fence /proc/N/status opens for the fence's own processes alone */
#define STRAY_LEADER(me)    stray_leader(me)
#define STAY_OTHERS(me)     (dv_syscall(NR_kill, -1, 0, 0, 0, 0, 0) == 0)
#endif
static int strays(int me, int *pids, int cap)           /* the other processes of the fence when all are single-threaded: how many; -1 one is not */
{
    static char b[2048];
    char p[40];
    struct vfs_dirent de;
    int e = 0, n = 0;
    vfs_file *d = vfs_open("/proc", O_RDONLY | O_DIRECTORY, 0, &e);
    if (!d) return -1;
    while (vfs_readdir(d, &de) == 1) {
        if (de.name[0] < '1' || de.name[0] > '9') continue;
        int pid = (int)kstrtol(de.name, 0, 10);
        if (pid == me || !STRAY_OURS(pid, me)) continue;
        ksnprintf(p, sizeof p, "/proc/%d/status", pid);
        int fd = dv_open(p, DV_O_CLOEXEC, 0);
        if (fd < 0) continue;                           /* not of this fence, or gone */
        long k = dv_read(fd, b, sizeof b - 1);
        dv_close(fd);
        if (k <= 0) continue;
        b[k] = 0;
        const char *t = strstr(b, "\nThreads:");
        if (!t) continue;
        for (t += 9; *t == ' ' || *t == '\t'; t++) { }
        if (kstrtol(t, 0, 10) > 1) { n = -1; break; }  /* a Discord that runs */
        if (pids && n < cap) pids[n] = pid;
        n++;
    }
    vfs_close(d);
    return n;
}
static void stray_look(int me, uint64_t gone)
{
    static uint64_t next;
    static int pids[STRAY_MAX], np;
    uint64_t now = clock_ms();
    if (now < next) return;
    next = now + (stray_step ? 500 : STRAY_LOOK_MS);
    int got[STRAY_MAX], n = strays(me, got, STRAY_MAX);
    if (n <= 0) {                                       /* one runs, or none is left */
        if (stray_step == 1 && n < 0) klog(KLOG_INFO, "discord: Discord started again: its restart had waited for the end of the one before");
        lone_ms = term_ms = 0;
        stray_step = 0;
        return;
    }
    if (stray_step) {                                   /* signalled: the ones still there of those, SIGTERM after SIGUSR2, SIGKILL after SIGTERM */
        if (now - term_ms < STRAY_KILL_MS) return;
        for (int i = 0; i < KMIN(n, STRAY_MAX); i++)
            for (int k = 0; k < np; k++) if (got[i] == pids[k]) dv_kill(got[i], stray_step == 1 ? SIGTERM_ : SIGKILL_);
        if (stray_step++ == 1) { term_ms = now; return; }
        lone_ms = term_ms = 0;
        stray_step = 0;
        return;
    }
    if (!lone_ms) { lone_ms = now; return; }
    uint64_t wait = gone ? STRAY_GONE_MS : STRAY_MS;
    if (now - lone_ms < wait || !STRAY_LEADER(me)) return;     /* never but as the one that walked in */
    np = KMIN(n, STRAY_MAX);
    for (int i = 0; i < np; i++) { pids[i] = got[i]; dv_kill(got[i], SIGUSR2_); }
    term_ms = now;
    stray_step = 1;
    klog(KLOG_INFO, "discord: Discord has ended; %d of its processes %s left behind: told so (a restart that waits goes on), else ended", n, n == 1 ? "was" : "were");
}

/* THE ONE THAT WALKED IN STAYS, and Discord is its child: with the first process of a fence all the others end, and Discord starts itself anew after its
 * installation and after its updates: the new one is there before the old one goes.  Inside the fence a signal to -1 goes to this app's processes alone.
 * While it waits it is the sound server of Discord's calls (dc_pulse.c); cmd: the pipe from the dv-discord outside (heard) */
static void stay(long pid, int cmd)
{
    int st = 0, none = 0, s = 0, me = dv_getpid();
    uint64_t gone = 0;                                        /* discord-one: when Discord's own process ended (0: it runs) */
    for (uint64_t look = 0, hear = 0; none < 3; ) {
        long r;
        snd_step(300);
        while ((r = dv_syscall(NR_wait4, -1, (long)&s, 1, 0, 0, 0)) > 0) if (r == pid) { st = s; pid = 0; }
        if (cmd >= 0 && clock_ms() >= hear) { hear = clock_ms() + 250; heard(&cmd, me); }      /* during a call snd_step comes back every 10 ms */
        if (pid || clock_ms() < look) continue;
        look = clock_ms() + 300;
        if (!gone) gone = clock_ms();
        none = STAY_OTHERS(me) ? 0 : none + 1;
        if (!none) stray_look(me, gone);
    }
    dv_exit_group(over(st));
}

/* discord-perf: may a process have few open files only? Then --disable-http-cache, and Discord fetches its page (8 MB) at
 * each start.  The hard limit says it (prlimit64, RLIMIT_NOFILE): 8192 since that release, and Discord keeps its cache again */
#define NR_prlimit64 302
#define FILES_FOR_CACHE 4096
static int few_files(void)
{
    uint64_t lim[2] = { 0, 0 };
    long r = dv_syscall(NR_prlimit64, 0, 7, 0, (long)lim, 0, 0);
    return r < 0 || lim[1] < FILES_FOR_CACHE;
}

/* in the child: walks in and starts Discord's installer, which starts Discord or brings it first.  Comes back only with an error; tell: the pipe for that;
 * cmd: the pipe on which the dv-discord outside says that it was started once more (heard) */
static int walk_in(const char *link, int tell, int cmd)
{
    static struct dvf_policy p;
    static char tz[80] = "TZ=";
    char *env[] = { "PATH=" DC_LIB ":/usr/bin:/bin", "HOME=/home/user", "USER=user", "LOGNAME=user", "LANG=C.UTF-8", "XDG_RUNTIME_DIR=/run/user/0",
                    "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=DeviOS", "TMPDIR=" DC_TMP, "XDG_CACHE_HOME=" DC_TMP,
                    "ALSA_CONFIG_PATH=" DC_LIB "/alsa.conf", "PULSE_SERVER=unix:" DC_SOUND,
                    /* screen-share: the stayer's bus with the ScreenCast portal (dc_bus.c), and DeviOS's libpipewire (pw/) where Discord's voice
                     * module looks for it.  NO_AT_BRIDGE: GTK would ask the bus for an accessibility bus, which there is not */
                    "DBUS_SESSION_BUS_ADDRESS=unix:path=" DC_BUS, "LD_LIBRARY_PATH=" DC_LIB "/lib", "NO_AT_BRIDGE=1", 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    /* --disable-http-cache: while a program may have few open files (few_files).  --disable-gpu: unless a card offers its render node and lib-debian
     * has Mesa (gpu-unified: gpu_wants, gpu_enter; then Discord walks in with DVFP_GPU and draws with the card).
     * discord-perf, --disable-features: no media keys and media session (they ask D-Bus, which the fence refuses each time), and no spare renderer kept
     * ready for a site that Discord never opens (a process of its own, 100-200 MB) */
    char *av[12] = { DC_START "/discord", "--no-sandbox", "--ozone-platform=wayland", "--disable-gpu",
                     "--disable-features=HardwareMediaKeyHandling,MediaSessionService,SpareRendererForSitePerProcess" };
    int na = 5;
    if (few_files()) av[na++] = "--disable-http-cache";
    const char *z = dv_getenv("TZ");
    /* lib-debian's keyboard data, fonts and GTK's settings schemas, as Chrome has them (debdata.h): a DeviOS without alpine-base has none of them, and
     * then GTK ends Discord at its start (no keymap, as it did Chrome: docs/chrome.md), Discord draws no text, and GTK's dialogs and file chooser crash.
     * A lib-debian of before them: the fonts and schemas of alpine-base, as until now */
    int ne = 16;
    const char *fc = deb_fonts_env(0), *gs = deb_schemas_env(0);
    env[ne++] = (char *)deb_xkb_env(0);
    if (fc) env[ne++] = (char *)fc;
    if (gs) { env[ne++] = (char *)gs; env[ne++] = "GSETTINGS_BACKEND=memory"; }
    if (z && strlen(z) < 70) { strlcat(tz, z, sizeof tz); env[ne++] = tz; }
    if (lx_look_dark()) { env[ne++] = LX_GTK_DARK; av[na++] = LX_CHROMIUM_DARK; }      /* the desktop's dark (lxlook.h): Discord's "Sync with computer" */
    if (link) { av[na++] = "--url"; av[na++] = "--"; av[na++] = (char *)link; }
    av[na] = 0;
    int gpu = gpu_wants("Discord", "discord");
    if (gpu) ne = gpu_debian_env(env, ne);                       /* lib-debian-gpu's Mesa (gpuuse.h) */
    memset(&p, 0, sizeof p);
    p.size = sizeof p;
    p.flags = DVFP_BIG | DVFP_NET | DVFP_WAYLAND | DVFP_SOUND;
    strlcpy(p.project, DC_HOME, sizeof p.project);
    strlcpy(p.data, DC_LOADS, sizeof p.data);
    strlcpy(p.tmp, DC_TMP, sizeof p.tmp);
    strlcpy(p.exec[0], DC_LIB "/xdg-open", sizeof p.exec[0]);
    p.mem_mb = DC_MEM_MB;
    p.nproc = 600;
    p.disk_mb = 4096;
    p.report_fd = -1;
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    /* screenshare-fix: the log (the app's stderr, /dev/applog) stays the stayer's: klog writes to fd 2, and with /dev/null there the bus's and the
     * portal's few lines (docs/screen-sharing.md) were never seen.  Discord itself still says nothing there: it gets /dev/null, and this copy is
     * closed at its execve */
    int logfd = (int)dv_syscall(NR_fcntl, 2, F_DUPFD_CLOEXEC, 3, 0, 0, 0);
    quiet(0);
    long e = gpu_enter(&p, gpu, av, &na);
    if (e) return e > 0 ? -EIO : (int)e;
    if ((e = dv_syscall(NR_chdir, (long)DC_START, 0, 0, 0, 0, 0)) < 0) return (int)e;
    snd_open(DC_SOUND);                                 /* there before Discord looks for it; without it Discord runs, and its calls are silent */
    long eb = bus_open(DC_BUS);
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (pid) {
        dv_close(tell);
        if (logfd >= 0) { dv_syscall(NR_dup2, logfd, 2, 0, 0, 0, 0); dv_close(logfd); }
        if (eb < 0) klog(KLOG_WARN, "discord: no bus for screen sharing: %s", kstrerror((int)eb));     /* then Discord runs without */
        /* the stayer never dies of a closed socket:  A write now fails with
         * EPIPE and only that part (tray, portal, window) goes.  Discord, forked before this, keeps its own setting. */
        sig_set(SIGPIPE_, 1);                                                                         /* SIG_IGN */
        st_av = av;                                     /* for Discord's own program once more (again): its switches without the link */
        st_env = env;
        for (st_nav = 0; st_nav < na && strcmp(av[st_nav], "--url"); st_nav++) { }
        stay(pid, cmd);
    }
    return (int)dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
}

static int start(const char *link)
{
    int p[2], c[2] = { -1, -1 }, e = 0, st = 0;
    if ((e = dv_pipe2(p, DV_O_CLOEXEC)) < 0) return dc_say(1, "Discord could not be started: %s.", kstrerror(e)), 1;
    if (one_fd >= 0 && dv_pipe2(c, DV_O_CLOEXEC | DV_O_NONBLOCK) < 0) c[0] = c[1] = -1;    /* discord-one: to the stayer; without it a start once more only shows */
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        if (one_fd >= 0) dv_close(one_fd);              /* the door stays outside */
        if (c[1] >= 0) dv_close(c[1]);
        e = walk_in(link, p[1], c[0]);
        dv_write(p[1], &e, sizeof e);
        dv_exit_group(126);
    }
    if (c[0] >= 0) dv_close(c[0]);
    sig_set(SIGPIPE_, 1);                               /* a write to a stayer that has gone fails, and this one goes on */
    dv_close(p[1]);
    if (pid < 0) e = (int)pid;
    else if (dv_read(p[0], &e, sizeof e) != sizeof e) e = 0;        /* the pipe closed at the execve: it runs */
    dv_close(p[0]);
    if (e) { dc_say(1, "Discord was not started: %s.", why(e)); return 1; }
    klog(KLOG_INFO, "discord: started behind the fence, pid %ld", pid);
    /* what is left to do out here: web links, a start once more (the door), and to end when it ends */
    for (uint64_t again = 0; ; ) {
        static char url[1024];
        long r = dv_syscall(NR_wait4, pid, (long)&st, 1, 0, 0, 0);
        if (r == pid || r == -ECHILD) break;
        if (clock_ms() >= again && wl_join() < 0) again = clock_ms() + 2000;     /* dv-compositor starts anew */
        int fd = clock_ms() >= again ? wl_join() : -1, n = 0;
        struct dv_pollfd q[2];
        if (fd >= 0) { q[n].fd = fd; q[n].events = DV_POLLIN; q[n++].revents = 0; }
        if (one_fd >= 0) { q[n].fd = one_fd; q[n].events = DV_POLLIN; q[n++].revents = 0; }
        if (!n) { dv_sleep_ms(1000); continue; }
        if (dv_poll(q, n, 1000) <= 0) continue;
        if (fd >= 0 && q[0].revents) while (wl_open_event(url, sizeof url) > 0) link_open(url);
        if (one_fd >= 0 && q[n - 1].revents) one_serve(c[1]);
    }
    if (c[1] >= 0) dv_close(c[1]);
    klog(KLOG_INFO, "discord: ended, status %d", over(st));
    return over(st);
}

int main(int argc, char **argv)
{
    const char *me = argc ? strrchr(argv[0], '/') : 0, *deb = 0, *link = 0;
    me = me ? me + 1 : argc ? argv[0] : "";
    if (!strcmp(me, "xdg-open")) return argc == 2 ? link_ask(argv[1]) : 2;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--installer") && i + 1 < argc) deb = argv[++i];
        else if (link_ok(argv[i])) link = argv[i];
        else return dc_say(1, "Discord cannot open this."), 2;
    }
    /* discord-one: one Discord at a time.  When one runs it is shown (and gets the link), and this one ends */
    int one = one_claim(link);
    if (one == 1) return 0;
    if (one == 2) return dc_say(0, "Discord is starting already: it shows itself when it is ready."), 0;
    static const char *const dir[] = { DC_HOME, DC_LOADS, DC_TMP };
    for (int i = 0; i < 3; i++) vfs_mkdir_p(dir[i], 0755);
    int r = (deb || !dc_have()) && dc_get(deb) ? 1 : start(link);
    one_end();
    return r;
}
