/* jf_main.c -- dv-jellyfin: keeps Jellyfin, the media server, running on this computer (docs/jellyfin.md, package app-jellyfin).
 *
 *   dv-jellyfin             the service; starts with DeviOS, and when the package is installed (boot-jobs.d)
 *   dv-jellyfin on|off      switches it on (the default once the package is in) or off: writes /etc/devios/jellyfin.conf
 *   dv-jellyfin status      how it goes
 *
 * Jellyfin itself is Alpine's (jellyfin, jellyfin-web, jellyfin-ffmpeg, .NET 10): the package names them (apk:), and the updater's daemon fetches
 * them from the catalog.  Until they are all there, and until every folder that NEED= in the settings names is there (the drives with the films:
 * Jellyfin must not scan a library whose drive has not come yet), this program waits.  Then it starts Jellyfin with the same folders as on Linux
 * (/var/lib/jellyfin, its config in there; /var/cache/jellyfin; /var/log/jellyfin), so a Linux install's state can be copied over as it is.
 * Web page: port 8096.
 *
 * WHAT JELLYFIN SAYS HAS NAMES OF FILMS AND PEOPLE IN IT.  It goes into /var/log/jellyfin/console.log (and Jellyfin's own logs beside it), never into the
 * kernel log: that one gets the lines below only. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"

#define NR_dup2     33
#define NR_fork     57
#define NR_execve   59
#define NR_wait4    61
#define NR_chdir    80
#define NR_getppid 110
#define NR_setsid  112
#define SIGTERM 15
#define SIGKILL 9

#define JF_CONF    "/etc/devios/jellyfin.conf"         /* ON=0|1 (no file: on), NEED=folder folder ... */
#define JF_EXE     "/usr/bin/dv-jellyfin"
#define JF_BIN     "/usr/lib/jellyfin/jellyfin"
#define JF_FFMPEG  "/usr/lib/jellyfin-ffmpeg/ffmpeg"
#define JF_WEB     "/usr/share/webapps/jellyfin-web"
#define JF_DATA    "/var/lib/jellyfin"
#define JF_CACHE   "/var/cache/jellyfin"
#define JF_LOGDIR  "/var/log/jellyfin"
#define JF_LOG     JF_LOGDIR "/console.log"
#define JF_PIDFILE "/run/dv-jellyfin.pid"              /* the service */
#define JF_SRVPID  "/run/dv-jellyfin-server.pid"       /* Jellyfin */
#define JF_STATE   "/run/dv-jellyfin.state"            /* how it goes: KEY=VALUE lines */
#define LOG_MAX    (5 * 1024 * 1024)                    /* console.log; the one before stays as console.log.1 */
#define QUICK      120000                               /* a run shorter than this is a quick end */

enum { JS_OFF, JS_PARTS, JS_WAITDIR, JS_START, JS_ENDED, JS_STOP };
static const char *const js_name[] = { "off", "waits for its parts from the Alpine catalog", "waits for a folder of NEED=", "runs", "ended, starts again", "stops" };

static struct { int on; char need[512]; } C;
static struct { int pid, fd; uint64_t t0; } J = { 0, -1, 0 };
static uint64_t next;
static int quick, state = -1, status;

/* ------------------------------------------------------------ small things */
static char *text(const char *path, size_t max)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, max)) return 0;
    char *t = kmalloc(n + 1);
    if (t) { memcpy(t, d, n); t[n] = 0; }
    kmfree(d);
    return t;
}
static int64_t stamp(const char *path)
{
    struct vfs_stat st;
    return vfs_stat(path, &st) ? 0 : (int64_t)(((uint64_t)st.mtime * 1000003 + st.ino) << 13 | (st.size & 4095) << 1 | 1);
}
static int there(const char *path) { struct vfs_stat st; return !vfs_stat(path, &st); }
static int kv(const char *t, const char *key, char *out, size_t cap)
{
    size_t k = strlen(key);
    out[0] = 0;
    while (t && *t) {
        const char *e = strchr(t, '\n');
        size_t n = e ? (size_t)(e - t) : strlen(t);
        if (n > k && !strncmp(t, key, k) && t[k] == '=') {
            const char *v = t + k + 1;
            n -= k + 1;
            while (n && (v[n - 1] == ' ' || v[n - 1] == '\r')) n--;
            if (n >= cap) return 0;
            memcpy(out, v, n);
            out[n] = 0;
            return 1;
        }
        t += n + (e != 0);
    }
    return 0;
}
static void conf_load(void)
{
    char b[8];
    char *t = text(JF_CONF, 16384);
    C.on = !kv(t, "ON", b, sizeof b) || strcmp(b, "0");
    if (!kv(t, "NEED", C.need, sizeof C.need)) C.need[0] = 0;
    kmfree(t);
}
static int conf_set_on(int on)
{
    char *t = text(JF_CONF, 16384), b[640];
    char need[512];
    if (!kv(t, "NEED", need, sizeof need)) need[0] = 0;
    kmfree(t);
    vfs_mkdir_p("/etc/devios", 0755);
    ksnprintf(b, sizeof b, "# dv-jellyfin (docs/jellyfin.md): ON=0 keeps Jellyfin off; NEED= folders that must be there before it starts (the drives with the films)\n"
              "ON=%d\n%s%s%s", on, need[0] ? "NEED=" : "", need, need[0] ? "\n" : "");
    return vfs_write_all(JF_CONF, b, strlen(b));
}
static void tell(int s, int st)
{
    char t[120];
    if (s == state && st == status) return;
    state = s;
    status = st;
    ksnprintf(t, sizeof t, "STATE=%d\nSTATUS=%d\nPID=%d\n", s, st, J.pid);
    if (!vfs_write_all(JF_STATE ".new", t, strlen(t))) dv_rename(JF_STATE ".new", JF_STATE);
}
static void quiet(void)
{
    int nul = dv_open("/dev/null", 2, 0);
    for (int i = 0; nul >= 0 && i < 3; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
    if (nul > 2) dv_close(nul);
}
static int pid_named(const char *pidfile, const char *comm)      /* the process named there, if its name begins with comm; else 0 */
{
    char p[40], *t = text(pidfile, 32), *c;
    int pid = t ? (int)kstrtol(t, 0, 10) : 0, yes = 0;
    kmfree(t);
    if (pid < 2 || pid == dv_getpid()) return 0;
    ksnprintf(p, sizeof p, "/proc/%d/comm", pid);
    if ((c = text(p, 64))) yes = !strncmp(c, comm, strlen(comm));
    kmfree(c);
    return yes ? pid : 0;
}

/* ------------------------------------------------------------ Jellyfin's log */
static int log_fd = -1;
static int64_t log_n;
static void log_put(const char *b, size_t n)
{
    if (log_fd >= 0 && log_n + (int64_t)n > LOG_MAX) {
        dv_close(log_fd);
        log_fd = -1;
        dv_rename(JF_LOG, JF_LOG ".1");
    }
    if (log_fd < 0) {
        struct vfs_stat st;
        log_n = vfs_stat(JF_LOG, &st) ? 0 : (int64_t)st.size;
        log_fd = dv_open(JF_LOG, DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | DV_O_CLOEXEC, 0600);
    }
    while (log_fd >= 0 && n) {
        long k = dv_write(log_fd, b, n);
        if (k == -EINTR) continue;
        if (k <= 0) return;                                        /* a full drive: Jellyfin goes on without this log */
        b += k;
        n -= (size_t)k;
        log_n += k;
    }
}
static void hear(void)
{
    static char b[8192];
    for (int i = 0; i < 32 && J.fd >= 0; i++) {
        long n = dv_read(J.fd, b, sizeof b);
        if (n == -EINTR) continue;
        if (n == -EAGAIN) return;
        if (n <= 0) { dv_close(J.fd); J.fd = -1; return; }
        log_put(b, (size_t)n);
    }
}

/* ------------------------------------------------------------ Jellyfin */
static int have_parts(void)
{
    static const char *const need[] = { JF_BIN, JF_FFMPEG, JF_WEB "/index.html", "/usr/lib/dotnet/shared/Microsoft.AspNetCore.App" };
    for (unsigned i = 0; i < sizeof need / sizeof *need; i++) if (!there(need[i])) return 0;
    return 1;
}
static int have_dirs(void)                                         /* every folder of NEED= is there and has something in it */
{
    char d[512];
    for (const char *s = C.need; *s; ) {
        while (*s == ' ') s++;
        size_t n = 0;
        while (s[n] && s[n] != ' ') n++;
        if (!n) break;
        if (n >= sizeof d) return 0;
        memcpy(d, s, n);
        d[n] = 0;
        s += n;
        struct vfs_stat st;
        if (d[0] != '/' || vfs_stat(d, &st) || !S_ISDIR(st.mode)) return 0;
        vfs_file *h = vfs_open(d, O_RDONLY, 0, 0);
        struct vfs_dirent e;
        int any = 0;
        while (h && !any && vfs_readdir(h, &e) > 0) any = strcmp(e.name, ".") && strcmp(e.name, "..");
        if (h) vfs_close(h);
        if (!any) return 0;                                        /* an empty folder: the drive is not mounted on it yet */
    }
    return 1;
}
static void server_start(void)
{
    static const char *const dir[] = { JF_DATA, JF_CACHE, JF_CACHE "/tmp", JF_LOGDIR };
    char b[24];
    int p[2];
    for (int i = 0; i < 4; i++) vfs_mkdir_p(dir[i], 0755);
    if (dv_pipe2(p, DV_O_CLOEXEC) < 0) { next = clock_ms() + 5000; return; }
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        static char *const av[] = { JF_BIN, "--datadir", JF_DATA, "--cachedir", JF_CACHE, "--logdir", JF_LOGDIR, "--webdir", JF_WEB,
                                    "--ffmpeg", JF_FFMPEG, 0 };
        /* TMPDIR: DeviOS's /tmp is a small memory file system.  No diagnostics server: it is one more socket and thread for nobody */
        static char *const env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=" JF_DATA, "USER=root", "LANG=C.UTF-8", "TMPDIR=" JF_CACHE "/tmp",
                                     "DOTNET_EnableDiagnostics=0", "DOTNET_CLI_TELEMETRY_OPTOUT=1", 0 };
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);                   /* a group of its own: its FFmpegs end with it */
        quiet();
        dv_syscall(NR_dup2, p[1], 1, 0, 0, 0, 0);
        dv_syscall(NR_dup2, p[1], 2, 0, 0, 0, 0);
        if (dv_syscall(NR_chdir, (long)JF_DATA, 0, 0, 0, 0, 0) < 0) dv_exit_group(126);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(p[1]);
    if (pid < 0) { dv_close(p[0]); next = clock_ms() + 5000; return; }
    dv_fcntl(p[0], DV_F_SETFL, DV_O_NONBLOCK);
    J.pid = (int)pid;
    J.fd = p[0];
    J.t0 = clock_ms();
    ksnprintf(b, sizeof b, "%d\n", J.pid);
    vfs_write_all(JF_SRVPID, b, strlen(b));
    klog(KLOG_INFO, "jellyfin: started, pid %d, web page on port 8096", J.pid);
    tell(JS_START, 0);
}
static int server_ended(void)                                      /* -1: it runs; else its status (128 + the signal) */
{
    int st = 0;
    long r = dv_syscall(NR_wait4, J.pid, (long)&st, 1, 0, 0, 0);
    if (r != J.pid && r != -ECHILD) return -1;
    dv_kill(-J.pid, SIGKILL);                                      /* an FFmpeg it left */
    hear();
    if (J.fd >= 0) dv_close(J.fd);
    J.fd = -1;
    J.pid = 0;
    dv_unlink(JF_SRVPID);
    return st & 127 ? 128 + (st & 127) : st >> 8 & 255;
}
static void server_stop(const char *why)                           /* SIGTERM: Jellyfin saves and ends; after 30 s SIGKILL */
{
    if (J.pid <= 0) return;
    tell(JS_STOP, 0);
    for (int i = 0; i < 2; i++) {
        dv_kill(i ? -J.pid : J.pid, i ? SIGKILL : SIGTERM);
        for (uint64_t end = clock_ms() + (i ? 5000 : 30000); clock_ms() < end; ) {
            hear();
            int s = server_ended();
            if (s >= 0) { klog(KLOG_INFO, "jellyfin: stopped (%s), status %d", why, s); return; }
            dv_sleep_ms(50);
        }
    }
    klog(KLOG_WARN, "jellyfin: does not end, pid %d", J.pid);
}
static void leftover(int sure)                                     /* a Jellyfin that a fallen service left: there may be only one */
{
    char *t = text(JF_SRVPID, 32);
    int pid = sure && t ? (int)kstrtol(t, 0, 10) : pid_named(JF_SRVPID, "jellyfin");
    kmfree(t);
    if (pid < 2) return;
    dv_kill(pid, SIGTERM);
    for (int i = 0; i < 600 && pid_named(JF_SRVPID, "jellyfin"); i++) dv_sleep_ms(50);
    dv_kill(-pid, SIGKILL);
    dv_unlink(JF_SRVPID);
    klog(KLOG_WARN, "jellyfin: ended what a fallen service left, pid %d", pid);
}
static void after_end(int s)
{
    uint64_t now = clock_ms();
    unsigned wait = 5;
    if (now - J.t0 < QUICK) quick++; else quick = 0;
    for (int i = 3; i < quick && wait < 300; i++) wait *= 2;       /* 5 s three times, then 10, 20, 40 ... */
    if (wait > 300) wait = 300;
    next = now + wait * 1000;
    klog(KLOG_WARN, "jellyfin: ended, status %d, again in %u s", s, wait);
    tell(JS_ENDED, s);
}

/* ------------------------------------------------------------ the service */
static void hand_over(void)                                        /* a new version of this program takes over in this process */
{
    static char run[80];
    static char *const av[] = { JF_EXE, "--work", 0 };
    static char *const env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", run, 0 };
    ksnprintf(run, sizeof run, "DV_JELLYFIN_RUN=%d %d %llu", J.pid, J.fd, (unsigned long long)J.t0);
    if (J.fd >= 0) dv_fcntl(J.fd, DV_F_SETFD, 0);
    klog(KLOG_INFO, "jellyfin: a new version of the service takes over");
    dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
    if (J.fd >= 0) dv_fcntl(J.fd, DV_F_SETFD, DV_FD_CLOEXEC);
}
static int serve(void)
{
    int64_t exe = stamp(JF_EXE), exe_was = 0, conf = -1;
    int gone = 0, waits = 0;
    uint64_t look = 0;
    long boss = dv_syscall(NR_getppid, 0, 0, 0, 0, 0, 0);
    const char *r = dv_getenv("DV_JELLYFIN_RUN");
    if (r) {
        char *e;
        J.pid = (int)kstrtol(r, &e, 10);
        J.fd = (int)kstrtol(e, &e, 10);
        J.t0 = (uint64_t)kstrtol(e, &e, 10);
        if (J.fd >= 0) dv_fcntl(J.fd, DV_F_SETFD, DV_FD_CLOEXEC);
        conf = stamp(JF_CONF);
        conf_load();
        if (J.pid > 0) tell(JS_START, 0);
    } else leftover(0);
    for (;;) {
        uint64_t now = clock_ms();
        if (now >= look) {
            look = now + 1000;
            if (dv_syscall(NR_getppid, 0, 0, 0, 0, 0, 0) != boss) { server_stop("the service ends"); return 0; }
            int64_t e = stamp(JF_EXE), c = stamp(JF_CONF);
            if (e != exe) {                                        /* an update, or the package is gone; the new file settles first */
                if (e != exe_was || (!e && gone++ < 2)) { exe_was = e; continue; }
                if (e) { hand_over(); exe = e; continue; }
                server_stop("the package is taken off");
                klog(KLOG_INFO, "jellyfin: taken off this computer (its state stays in " JF_DATA ")");
                dv_unlink(JF_STATE);
                return 0;
            }
            gone = 0;
            if (c != conf) {
                conf = c;
                int was = C.on;
                conf_load();
                if (was && !C.on) { server_stop("switched off"); tell(JS_OFF, 0); }
                next = quick = 0;
            }
        }
        if (J.pid > 0) {
            hear();
            int s = server_ended();
            if (s >= 0) after_end(s);
        } else if (!C.on) {
            if (state != JS_OFF) tell(JS_OFF, 0);
        } else if (now >= next) {
            next = now + 2000;
            if (!have_parts()) { if (state != JS_PARTS) klog(KLOG_INFO, "jellyfin: waits for its parts from the Alpine catalog"); tell(JS_PARTS, 0); }
            else if (!have_dirs()) { if (!waits++) klog(KLOG_INFO, "jellyfin: waits for the folders of NEED="); tell(JS_WAITDIR, 0); }
            else { waits = 0; server_start(); }
        }
        struct dv_pollfd p = { J.fd, DV_POLLIN, 0 };               /* -1 is passed over */
        dv_poll(&p, 1, J.pid > 0 && J.fd < 0 ? 100 : 1000);
    }
}

static void say(const char *s) { dv_write(1, s, strlen(s)); }
int main(int argc, char **argv)
{
    char b[160];
    if (argc == 2 && !strcmp(argv[1], "--work") && dv_getenv("DV_JELLYFIN_RUN")) dv_exit_group(serve());
    if (argc == 2 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) {
        int rc = conf_set_on(argv[1][1] == 'n');
        if (rc) { say("dv-jellyfin: can't write " JF_CONF "\n"); return 1; }
        if (argv[1][1] == 'n' && !pid_named(JF_PIDFILE, "dv-jellyfin")) {
            long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);    /* the service, if it is not there: as at the start */
            if (!pid) { static char *const av[] = { JF_EXE, 0 }; dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0); dv_exit_group(127); }
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "status")) {
        char *t = text(JF_STATE, 256), v[16];
        int s = t && kv(t, "STATE", v, sizeof v) ? (int)kstrtol(v, 0, 10) : -1;
        int pid = t && kv(t, "PID", v, sizeof v) ? (int)kstrtol(v, 0, 10) : 0;
        kmfree(t);
        conf_load();
        ksnprintf(b, sizeof b, "service: %s\nJellyfin: %s%s\nswitch: %s\n", pid_named(JF_PIDFILE, "dv-jellyfin") ? "runs" : "not running",
                  s >= 0 && s <= JS_STOP ? js_name[s] : "-", s == JS_START && pid ? ", web page on port 8096" : "", C.on ? "on" : "off");
        say(b);
        return 0;
    }
    if (argc != 1) { say("usage: dv-jellyfin [on|off|status]\n"); return 2; }
    if (pid_named(JF_PIDFILE, "dv-jellyfin")) return 1;            /* one here at most: two Jellyfins would share one database */
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);              /* started by the session or by hand: it stays when they go */
    if (pid > 0) return 0;
    if (!pid) dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    quiet();
    int log = dv_open("/dev/kmsg", DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (log >= 0) { dv_syscall(NR_dup2, log, 2, 0, 0, 0, 0); dv_close(log); }
    vfs_mkdir_p("/run", 0755);
    ksnprintf(b, sizeof b, "%d\n", dv_getpid());
    vfs_write_all(JF_PIDFILE, b, strlen(b));
    dv_sleep_ms(100);                                              /* two started at the same moment: the one whose number stands there stays */
    char *t = text(JF_PIDFILE, 32);
    int mine = t && !strcmp(t, b);
    kmfree(t);
    if (!mine) return 1;
    conf_load();
    for (;;) {                                                     /* this one only watches: the one that works may fall */
        int st = 0;
        pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
        if (!pid) dv_exit_group(serve());
        if (pid < 0) { dv_sleep_ms(10000); continue; }
        while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
        if (!st) break;
        klog(KLOG_WARN, "jellyfin: the service fell (%d) and starts again", st);
        leftover(1);
        dv_sleep_ms(5000);
    }
    dv_unlink(JF_PIDFILE);
    return 0;
}
