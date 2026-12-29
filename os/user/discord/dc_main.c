/* dc_main.c -- dv-discord: starts Discord's own Linux app (docs/discord.md, package app-discord).
 *
 *   dv-discord [discord://...]     starts it, or shows it when it runs already; the first time its installer is fetched from Discord before that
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

#define NR_dup2     33
#define NR_fcntl    72
#define F_DUPFD_CLOEXEC 1030
#define NR_fork     57
#define NR_execve   59
#define NR_wait4    61
#define NR_kill     62
#define NR_chdir    80
#define NR_setsid  112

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

int dc_run(char *const *av)
{
    static char *const env[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", "USER=user", "XDG_RUNTIME_DIR=/run/user/0", "WAYLAND_DISPLAY=wayland-0", 0 };
    int st = 0;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        quiet(0);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(127);
    }
    if (pid < 0) return 127;
    while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    return over(st);
}

static const char *why(int e)
{
    if (e == -ENOSYS || e == -EINVAL || e == -EPERM) return "the fence that keeps it in its place is not in this DeviOS: install the newest update";
    if (e == -EAGAIN) return "the fence that keeps it in its place was just renewed: try again in a few minutes";
    return kstrerror(e);
}

/* THE ONE THAT WALKED IN STAYS, and Discord is its child: with the first process of a fence all the others end, and Discord starts itself anew after its
 * installation and after its updates: the new one is there before the old one goes.  Inside the fence a signal to -1 goes to this app's processes alone.
 * While it waits it is the sound server of Discord's calls (dc_pulse.c). */
static void stay(long pid)
{
    int st = 0, none = 0, s = 0;
    for (uint64_t look = 0; none < 3; ) {
        long r;
        snd_step(300);
        while ((r = dv_syscall(NR_wait4, -1, (long)&s, 1, 0, 0, 0)) > 0) if (r == pid) { st = s; pid = 0; }
        if (pid || clock_ms() < look) continue;
        look = clock_ms() + 300;
        none = dv_syscall(NR_kill, -1, 0, 0, 0, 0, 0) ? none + 1 : 0;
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

/* in the child: walks in and starts Discord's installer, which starts Discord or brings it first.  Comes back only with an error; tell: the pipe for that */
static int walk_in(const char *link, int tell)
{
    static struct dvf_policy p;
    static char tz[80] = "TZ=";
    char *env[] = { "PATH=" DC_LIB ":/usr/bin:/bin", "HOME=/home/user", "USER=user", "LOGNAME=user", "LANG=C.UTF-8", "XDG_RUNTIME_DIR=/run/user/0",
                    "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=DeviOS", "TMPDIR=" DC_TMP, "XDG_CACHE_HOME=" DC_TMP,
                    "ALSA_CONFIG_PATH=" DC_LIB "/alsa.conf", "PULSE_SERVER=unix:" DC_SOUND,
                    /* screen-share: the stayer's bus with the ScreenCast portal (dc_bus.c), and DeviOS's libpipewire (pw/) where Discord's voice
                     * module looks for it.  NO_AT_BRIDGE: GTK would ask the bus for an accessibility bus, which there is not */
                    "DBUS_SESSION_BUS_ADDRESS=unix:path=" DC_BUS, "LD_LIBRARY_PATH=" DC_LIB "/lib", "NO_AT_BRIDGE=1", 0, 0, 0, 0, 0, 0, 0 };
    /* --disable-http-cache: while a program may have few open files (few_files).  --disable-gpu: the fence has no way to the graphics card yet.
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
    long e = dv_fence(DVF_ENTER, &p);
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
        stay(pid);
    }
    return (int)dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
}

static int start(const char *link)
{
    int p[2], e = 0, st = 0;
    if ((e = dv_pipe2(p, DV_O_CLOEXEC)) < 0) return dc_say(1, "Discord could not be started: %s.", kstrerror(e)), 1;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        e = walk_in(link, p[1]);
        dv_write(p[1], &e, sizeof e);
        dv_exit_group(126);
    }
    dv_close(p[1]);
    if (pid < 0) e = (int)pid;
    else if (dv_read(p[0], &e, sizeof e) != sizeof e) e = 0;        /* the pipe closed at the execve: it runs */
    dv_close(p[0]);
    if (e) { dc_say(1, "Discord was not started: %s.", why(e)); return 1; }
    klog(KLOG_INFO, "discord: started behind the fence, pid %ld", pid);
    /* what is left to do out here: web links, and to end when it ends */
    for (uint64_t again = 0; ; ) {
        static char url[1024];
        long r = dv_syscall(NR_wait4, pid, (long)&st, 1, 0, 0, 0);
        if (r == pid || r == -ECHILD) break;
        if (clock_ms() >= again && wl_join() < 0) again = clock_ms() + 2000;     /* dv-compositor starts anew */
        int fd = clock_ms() >= again ? wl_join() : -1;
        struct dv_pollfd q = { fd, DV_POLLIN, 0 };
        if (fd < 0) { dv_sleep_ms(1000); continue; }
        if (dv_poll(&q, 1, 1000) > 0) while (wl_open_event(url, sizeof url) > 0) link_open(url);
    }
    klog(KLOG_INFO, "discord: ended, status %d", over(st));
    return over(st);
}

static int link_ok(const char *s)                       /* discord://..., and nothing in it that is no address */
{
    size_t n = strlen(s);
    if (n > 1000 || strncmp(s, "discord:", 8)) return 0;
    for (size_t i = 0; i < n; i++) if ((uint8_t)s[i] <= ' ' || (uint8_t)s[i] >= 127) return 0;
    return 1;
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
    static const char *const dir[] = { DC_HOME, DC_LOADS, DC_TMP };
    for (int i = 0; i < 3; i++) vfs_mkdir_p(dir[i], 0755);
    if ((deb || !dc_have()) && dc_get(deb)) return 1;
    return start(link);
}
