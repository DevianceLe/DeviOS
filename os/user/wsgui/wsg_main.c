/* wsg_main.c -- dv-windscribe-gui: Windscribe's own Linux app on DeviOS (package app-windscribe-gui, docs/vpn.md "Windscribe's own Linux app").
 *
 *   dv-windscribe-gui            the Start menu's "Windscribe": the first time it fetches Windscribe's Linux package from Windscribe's GitHub release,
 *                                checks its size and SHA-256 against the numbers below, puts its programs in /opt/windscribe; then makes sure the
 *                                helper runs and becomes Windscribe's window
 *   dv-windscribe-gui --helper   the boot job (boot-jobs.d/windscribe-gui): keeps Windscribe's helper running as root, as systemd's
 *                                windscribe-helper.service does on Linux; ends when the package is taken off
 *   dv-windscribe-gui --fetch    only the fetch (for a Terminal)
 *
 * Nothing of Windscribe's is in DeviOS's packages: the package brings this program, Debian's libraries the window and Windscribe's OpenVPN need
 * (/opt/windscribe/lib, from Debian's signed archive) and DeviOS's libnftables.so.1 (nftstub.c: the helper's firewall becomes net.ko's kill switch).
 * Windscribe's own programs go where its package puts them, /opt/windscribe: the helper starts its other programs only from there, and finds
 * its libraries there (RUNPATH).  /etc/devios/loaders (package lib-debian) gives /opt/windscribe/ Debian's loader.
 *
 * Neither the window nor the helper runs behind the fence: the helper makes the tunnel, routes, rules and the kill switch (what the fence is for
 * forbidding), and the window speaks to it through /var/run/windscribe/helper.sock, a socket of this computer, which the fence never lets a
 * program reach.  The account's sign-in is Windscribe's window's own; nothing of it passes through here or into the log. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"
#include "tls.h"
#include "devupd.h"

/* user/discord/dc_wl.c (compiled in): notices on the desktop */
int  wl_join(void);
int  wl_ask(int op, const char *sig, ...);

#define NR_dup2     33
#define NR_fork     57
#define NR_execve   59
#define NR_wait4    61
#define NR_chdir    80
#define NR_readlink 89
#define NR_setsid  112
#define SIGTERM 15
#define SIGKILL 9

/* Windscribe's package: a newer Windscribe is a new version of this program with new numbers */
#define WS_VER   "2.26.9"
#define WS_URL   "https://github.com/Windscribe/Desktop-App/releases/download/v" WS_VER "/windscribe_" WS_VER "_amd64.deb"
#define WS_SIZE  35072288ull
#define WS_SHA   "95c9c2278abcecd5dd0370a85465927a752e4c601a562e5cb1c7a9bdbbd88a37"

#define WS_DIR   "/opt/windscribe"
#define WS_HELPER WS_DIR "/helper"
#define WS_GUI   WS_DIR "/Windscribe"
#define WS_STATE "/var/lib/devios/windscribe-gui"       /* version (written last: the programs are whole), windscribe.png, busy, new/ */
#define WS_NEW   WS_STATE "/new"
#define WS_ICON  WS_STATE "/windscribe.png"
#define WS_SELF  "/usr/bin/dv-windscribe-gui"
#define WS_ENTRY "/usr/share/applications/windscribe-gui.desktop"
#define WS_KEEP  "/run/dv-windscribe-gui.pid"           /* the helper's keeper */
#define WS_SOCK  "/var/run/windscribe/helper.sock"
#define WS_HLOG  "/var/log/windscribe/helper-console.log"
#define WS_UID   "990"                                  /* the user and group "windscribe" the helper asks for; DeviOS runs everything as root anyway */

static int over(int st) { return st & 127 ? 128 + (st & 127) : st >> 8 & 255; }
static int there(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st); }
static int64_t stamp(const char *p)
{
    struct vfs_stat st;
    return vfs_stat(p, &st) ? 0 : (int64_t)(((uint64_t)st.mtime * 1000003 + st.ino) << 13 | (st.size & 4095) << 1 | 1);
}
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
static void quiet(void)
{
    int nul = dv_open("/dev/null", 2, 0);
    for (int i = 0; nul >= 0 && i < 3; i++) dv_syscall(NR_dup2, nul, i, 0, 0, 0, 0);
    if (nul > 2) dv_close(nul);
}

static int joined;
static void say(int bad, const char *fmt, ...)
{
    char b[400];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b - 1, fmt, ap);
    __builtin_va_end(ap);
    if (!joined) joined = wl_join() >= 0 ? 1 : -1;
    if (joined > 0) wl_ask(4, "sss", "Windscribe", b, bad ? "warning" : "info");
    strlcat(b, "\n", sizeof b);
    dv_write(2, b, strlen(b));
}

static int run(char *const *av)                         /* a program of DeviOS's, waited for: its status */
{
    static char *const env[] = { "PATH=/usr/bin:/bin", "HOME=/root", 0 };
    int st = 0;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        quiet();
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(127);
    }
    if (pid < 0) return 127;
    while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    return over(st);
}

/* ------------------------------------------------------------ the fetch */
static int installed(void)
{
    char *v = text(WS_STATE "/version", 31);
    int ok = v && !strcmp(v, WS_VER "\n") && there(WS_GUI) && there(WS_HELPER);
    kmfree(v);
    return ok;
}

static int sha256_file(const char *path, uint64_t *size, char out[65])
{
    static const char hx[] = "0123456789abcdef";
    struct sha256_ctx c;
    uint8_t h[32];
    uint8_t *b = kmalloc(1u << 20);
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    long n = 0;
    *size = 0;
    if (!b || fd < 0) { kmfree(b); if (fd >= 0) dv_close(fd); return -1; }
    sha256_init(&c);
    while ((n = dv_read(fd, b, 1u << 20)) > 0) { sha256_update(&c, b, (size_t)n); *size += (uint64_t)n; }
    dv_close(fd);
    kmfree(b);
    if (n < 0) return -1;
    sha256_final(&c, h);
    for (int i = 0; i < 32; i++) { out[2 * i] = hx[h[i] >> 4]; out[2 * i + 1] = hx[h[i] & 15]; }
    out[64] = 0;
    return 0;
}

/* the member data.tar.xz of a Debian package (an ar archive) copied to out */
static int deb_data(const char *deb, const char *out)
{
    char h[60], name[17];
    uint8_t *b = kmalloc(1u << 20);
    int fd = dv_open(deb, DV_O_CLOEXEC, 0), rc = -1;
    if (!b || fd < 0 || dv_read(fd, h, 8) != 8 || memcmp(h, "!<arch>\n", 8)) goto out;
    for (;;) {
        if (dv_read(fd, h, 60) != 60) goto out;
        memcpy(name, h, 16);
        name[16] = 0;
        for (int i = 15; i >= 0 && (name[i] == ' ' || name[i] == '/'); i--) name[i] = 0;
        char sz[11];
        memcpy(sz, h + 48, 10);
        sz[10] = 0;
        long size = kstrtol(sz, 0, 10);
        if (size <= 0 || size > (1l << 30)) goto out;
        if (!strcmp(name, "data.tar.xz")) {
            int o = dv_open(out, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
            if (o < 0) goto out;
            while (size > 0) {
                long n = dv_read(fd, b, size < (1l << 20) ? (size_t)size : (1u << 20));
                if (n <= 0 || dv_write(o, b, (size_t)n) != n) break;
                size -= n;
            }
            dv_close(o);
            rc = size ? -1 : 0;
            goto out;
        }
        for (long skip = size + (size & 1); skip > 0; ) {       /* members are padded to an even size */
            long n = dv_read(fd, b, skip < (1l << 20) ? (size_t)skip : (1u << 20));
            if (n <= 0) goto out;
            skip -= n;
        }
    }
out:
    if (fd >= 0) dv_close(fd);
    kmfree(b);
    return rc;
}

/* every regular file below from (and its folders, one level of them: lib/, scripts/) renamed into to; a running program keeps its old file */
static int move_tree(const char *from, const char *to, int depth)
{
    int e = 0, rc = 0;
    struct vfs_dirent de;
    struct vfs_stat st;
    char s[300], d[300];
    vfs_file *dir = vfs_open(from, O_RDONLY | O_DIRECTORY, 0, &e);
    if (!dir) return -1;
    vfs_mkdir_p(to, 0755);
    while (vfs_readdir(dir, &de) == 1 && !rc) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        ksnprintf(s, sizeof s, "%s/%s", from, de.name);
        ksnprintf(d, sizeof d, "%s/%s", to, de.name);
        if (vfs_lstat(s, &st)) { rc = -1; break; }
        if (S_ISDIR(st.mode)) rc = depth < 1 ? move_tree(s, d, depth + 1) : -1;
        else if (S_ISREG(st.mode)) rc = dv_rename(s, d);
    }
    vfs_close(dir);
    return rc;
}

static void rm_tree(const char *path, int depth)        /* links are taken away, never followed */
{
    struct vfs_stat st;
    if (depth > 16 || vfs_lstat(path, &st)) return;
    if (!S_ISDIR(st.mode)) { dv_unlink(path); return; }
    for (int round = 0; round < 64; round++) {
        int e = 0, k = 0;
        char names[4096], sub[300];
        size_t used = 0;
        struct vfs_dirent de;
        vfs_file *d = vfs_open(path, O_RDONLY | O_DIRECTORY, 0, &e);
        if (!d) break;
        while (vfs_readdir(d, &de) == 1) {
            size_t l = strlen(de.name);
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            if (used + l + 1 > sizeof names) break;
            memcpy(names + used, de.name, l + 1);
            used += l + 1;
            k++;
        }
        vfs_close(d);
        if (!k) break;
        for (size_t o = 0; o < used; o += strlen(names + o) + 1) {
            ksnprintf(sub, sizeof sub, "%s/%s", path, names + o);
            rm_tree(sub, depth + 1);
        }
    }
    vfs_rmdir(path);
}

static int lock(void)                                   /* one fetch at a time: 0, or -EBUSY */
{
    char b[32];
    for (int i = 0; i < 2; i++) {
        int fd = dv_open(WS_STATE "/busy", DV_O_WRONLY | DV_O_CREAT | O_EXCL | DV_O_CLOEXEC, 0644);
        if (fd >= 0) {
            ksnprintf(b, sizeof b, "%d\n", dv_getpid());
            dv_write(fd, b, strlen(b));
            dv_close(fd);
            return 0;
        }
        char *t = text(WS_STATE "/busy", 31);
        long pid = t ? kstrtol(t, 0, 10) : 0;
        kmfree(t);
        ksnprintf(b, sizeof b, "/proc/%ld", pid);
        if (pid > 1 && there(b)) return -EBUSY;
        dv_unlink(WS_STATE "/busy");                    /* its process is gone */
    }
    return -EBUSY;
}

static const char *fetch_install(void)
{
    static char deb[] = WS_NEW "/windscribe.deb", data[] = WS_NEW "/data.tar.xz", root[] = WS_NEW "/root";
    char sha[65];
    uint64_t size;
    rm_tree(WS_NEW, 0);
    vfs_mkdir_p(WS_NEW, 0755);
    klog(KLOG_INFO, "windscribe-gui: fetching Windscribe %s from Windscribe's GitHub release, %llu bytes", WS_VER, (unsigned long long)WS_SIZE);
    char *curl[] = { "/usr/bin/curl", "-s", "-f", "-L", "-o", deb, WS_URL, 0 };
    if (run(curl)) return "Windscribe's GitHub release could not be reached";
    if (sha256_file(deb, &size, sha)) return "what came could not be read";
    if (size != WS_SIZE || strcmp(sha, WS_SHA)) return "what came is not Windscribe's package " WS_VER " (its size or SHA-256 differs)";
    if (deb_data(deb, data)) return "Windscribe's package could not be taken apart";
    dv_unlink(deb);
    vfs_mkdir_p(root, 0755);
    char *tar[] = { "/usr/bin/dvtar", "-x", "-f", data, "-C", root, 0 };
    if (run(tar)) return "Windscribe's package could not be unpacked (is the drive full?)";
    dv_unlink(data);
    struct vfs_stat st;
    if (vfs_stat(WS_NEW "/root" WS_GUI, &st) || st.size < (1u << 20) || vfs_stat(WS_NEW "/root" WS_HELPER, &st) || st.size < (1u << 20))
        return "Windscribe's package has no window or helper in it";
    dv_unlink(WS_STATE "/version");                     /* half in place is not installed */
    if (move_tree(WS_NEW "/root" WS_DIR, WS_DIR, 0)) return "Windscribe's programs could not be put into " WS_DIR;
    void *icon = 0;
    size_t n = 0;
    if (!vfs_read_all(WS_NEW "/root/usr/share/icons/hicolor/256x256/apps/Windscribe.png", &icon, &n, 1u << 20)) {
        vfs_write_all(WS_ICON, icon, n);                /* Windscribe's own picture, for the Start menu */
        kmfree(icon);
    }
    if (vfs_write_all(WS_STATE "/version", WS_VER "\n", strlen(WS_VER) + 1)) return "the version could not be written down";
    return 0;
}

static int fetch(int tell)
{
    vfs_mkdir_p(WS_STATE, 0755);
    if (lock()) {                                       /* another start fetches it: wait for that one, 10 minutes at most */
        if (tell) say(0, "Windscribe is being fetched already. It opens when it is ready.");
        for (int i = 0; i < 300 && there(WS_STATE "/busy"); i++) dv_sleep_ms(2000);
        return installed() ? 0 : 1;
    }
    if (tell) say(0, "Fetching Windscribe %s from Windscribe's own GitHub release (35 MB). It opens by itself when it is ready.", WS_VER);
    const char *bad = fetch_install();
    rm_tree(WS_NEW, 0);
    dv_unlink(WS_STATE "/busy");
    if (bad) {
        klog(KLOG_WARN, "windscribe-gui: no Windscribe: %s", bad);
        if (tell) say(1, "Windscribe could not be fetched: %s. Start it again to try once more.", bad);
        return 1;
    }
    klog(KLOG_INFO, "windscribe-gui: Windscribe %s is in " WS_DIR ", size and SHA-256 right", WS_VER);
    struct dvupd_hdr q = { DVU_APPS_CHANGED, 0 };      /* the Start menu takes the picture */
    int fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0);
    if (fd >= 0) { dv_write(fd, &q, sizeof q); dv_close(fd); }
    return 0;
}

/* ------------------------------------------------------------ what the helper expects of a Linux system */
static void line_in(const char *path, const char *name, const char *add)     /* adds the line when no line of path starts with "name:" */
{
    char *t = text(path, 65536);
    size_t k = strlen(name);
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : "")
        if (!strncmp(l, name, k) && l[k] == ':') { kmfree(t); return; }
    size_t n = t ? strlen(t) : 0, m = strlen(add);
    char *b = kmalloc(n + m + 2);
    if (b) {
        if (n) memcpy(b, t, n);
        if (n && b[n - 1] != '\n') b[n++] = '\n';
        memcpy(b + n, add, m);
        if (!vfs_write_all(path, b, n + m)) klog(KLOG_INFO, "windscribe-gui: the name windscribe added to %s", path);
        kmfree(b);
    }
    kmfree(t);
}
static void setup(void)
{
    line_in("/etc/group", "windscribe", "windscribe:x:" WS_UID ":\n");
    line_in("/etc/passwd", "windscribe", "windscribe:x:" WS_UID ":" WS_UID ":Windscribe:/var/lib/windscribe:/bin/false\n");
    vfs_mkdir_p("/etc/windscribe", 0755);
    vfs_mkdir_p("/var/lib/windscribe", 0755);
    vfs_mkdir_p("/var/log/windscribe", 0755);
    char *p = text("/etc/windscribe/platform", 64);
    if (!p || strcmp(p, "linux_deb_x64\n")) vfs_write_all("/etc/windscribe/platform", "linux_deb_x64\n", 14);
    kmfree(p);
}

/* ------------------------------------------------------------ the helper's keeper (the boot job) */
static int pid_of(const char *exe)                      /* a process started from exe, or 0 */
{
    int e = 0, found = 0;
    struct vfs_dirent de;
    char p[64], x[200];
    vfs_file *d = vfs_open("/proc", O_RDONLY | O_DIRECTORY, 0, &e);
    while (d && !found && vfs_readdir(d, &de) == 1) {
        if (de.name[0] < '1' || de.name[0] > '9') continue;
        ksnprintf(p, sizeof p, "/proc/%s/exe", de.name);
        long k = dv_syscall(NR_readlink, (long)p, (long)x, sizeof x - 1, 0, 0, 0);
        if (k <= 0) continue;
        x[k] = 0;
        if (!strcmp(x, exe)) found = (int)kstrtol(de.name, 0, 10);
    }
    if (d) vfs_close(d);
    return found;
}
static int keeper_runs(void)
{
    char *t = text(WS_KEEP, 31), p[40], *c;
    int pid = t ? (int)kstrtol(t, 0, 10) : 0, yes = 0;
    kmfree(t);
    if (pid < 2 || pid == dv_getpid()) return 0;
    ksnprintf(p, sizeof p, "/proc/%d/comm", pid);
    if ((c = text(p, 64))) yes = !strncmp(c, "dv-windscribe-g", 15);          /* comm: the name's first 15 letters */
    kmfree(c);
    return yes;
}

static int helper_start(void)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        static char *const av[] = { WS_HELPER, 0 };
        /* the helper sets its own PATH (/usr/sbin:/usr/bin:/sbin:/bin): there `ip` is net-tools', which hands over to iproute2 from Alpine; no
         * systemctl, resolvectl or nmcli (it takes resolvconf, dvnet's); no modprobe, so WireGuard is its own amneziawg in user space */
        static char *const env[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "USER=root", "LANG=C.UTF-8", "LD_LIBRARY_PATH=" WS_DIR "/lib", 0 };
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        quiet();
        int log = dv_open(WS_HLOG, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
        if (log >= 0) { dv_syscall(NR_dup2, log, 1, 0, 0, 0, 0); dv_syscall(NR_dup2, log, 2, 0, 0, 0, 0); }
        dv_syscall(NR_chdir, (long)"/", 0, 0, 0, 0, 0);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(127);
    }
    return pid > 0 ? (int)pid : 0;
}
static int helper_ended(int pid)                        /* -1: it runs; else its status */
{
    int st = 0;
    long r = dv_syscall(NR_wait4, pid, (long)&st, 1, 0, 0, 0);
    return r == pid || r == -ECHILD ? over(st) : -1;
}
static int alive(int pid) { char p[32]; ksnprintf(p, sizeof p, "/proc/%d", pid); return there(p); }
static void helper_stop(int pid)                        /* also one that is not this keeper's child (a fallen keeper's) */
{
    dv_kill(pid, SIGTERM);
    for (int i = 0; i < 100; i++) { if (helper_ended(pid) >= 0 && !alive(pid)) return; dv_sleep_ms(50); }
    dv_kill(pid, SIGKILL);
    for (int i = 0; i < 40 && (helper_ended(pid) < 0 || alive(pid)); i++) dv_sleep_ms(50);
}
static void all_stop(void)                              /* the package is gone: Windscribe's programs end (the kill switch lets go 60 s later) */
{
    static const char *const exe[] = { WS_GUI, WS_DIR "/windscribeamneziawg", WS_DIR "/windscribeopenvpn", WS_DIR "/windscribewstunnel",
                                       WS_DIR "/windscribectrld", WS_HELPER };
    for (unsigned i = 0; i < sizeof exe / sizeof *exe; i++)
        for (int k = 0, p; k < 8 && (p = pid_of(exe[i])); k++) { dv_kill(p, SIGTERM); dv_sleep_ms(300); }
}

static int keep(void)
{
    char b[24];
    if (!installed() || keeper_runs()) return 0;        /* not fetched yet (the first start of the window starts this), or kept already */
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);   /* it stays when the session or the window that started it goes */
    if (pid) return pid > 0 ? 0 : 1;
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    quiet();
    int log = dv_open("/dev/kmsg", DV_O_WRONLY | DV_O_CLOEXEC, 0);    /* its own lines (klog: stderr) go to the kernel log */
    if (log >= 0) { dv_syscall(NR_dup2, log, 2, 0, 0, 0, 0); dv_close(log); }
    ksnprintf(b, sizeof b, "%d\n", dv_getpid());
    vfs_write_all(WS_KEEP, b, strlen(b));
    dv_sleep_ms(100);                                   /* two started at once: the one whose number stands there stays */
    char *t = text(WS_KEEP, 31);
    int mine = t && !strcmp(t, b);
    kmfree(t);
    if (!mine) dv_exit_group(0);
    setup();
    int h = 0, quick = 0, gone = 0;
    int64_t exe = stamp(WS_HELPER);
    uint64_t next = 0, t0 = 0;
    if ((h = pid_of(WS_HELPER))) { helper_stop(h); h = 0; }         /* one that a fallen keeper left: this one starts its own */
    for (;;) {
        uint64_t now = clock_ms();
        gone = there(WS_ENTRY) || there(WS_SELF) ? 0 : gone + 1;
        if (gone >= 3) {                                /* the package is taken off (3 s: not the moment an update puts a file in place) */
            if (h) helper_stop(h);
            all_stop();
            klog(KLOG_INFO, "windscribe-gui: the package is taken off: Windscribe's helper stopped (its files stay in " WS_DIR ")");
            break;
        }
        int64_t e = stamp(WS_HELPER);
        if (h && e != exe && installed()) {             /* a new Windscribe was put in place: its helper */
            klog(KLOG_INFO, "windscribe-gui: a new Windscribe helper, started again");
            helper_stop(h);
            h = 0;
            next = 0;
        }
        exe = e;
        if (h) {
            int s = helper_ended(h);
            if (s >= 0) {
                h = 0;
                quick = now - t0 < 30000 ? quick + 1 : 0;
                unsigned wait = quick < 3 ? 2 : quick < 6 ? 15 : 60;
                next = now + wait * 1000ull;
                klog(KLOG_WARN, "windscribe-gui: Windscribe's helper ended, status %d; again in %u s (" WS_HLOG ")", s, wait);
            }
        } else if (now >= next && installed()) {
            setup();                                    /* an update may have brought /etc/group back as the release has it */
            if ((h = helper_start())) { t0 = now; klog(KLOG_INFO, "windscribe-gui: Windscribe's helper started, pid %d", h); }
            else next = now + 10000;
        }
        dv_sleep_ms(1000);
    }
    dv_unlink(WS_KEEP);
    dv_exit_group(0);
}

/* ------------------------------------------------------------ the window */
static int scale_pct(void)
{
    const char *s = dv_getenv("DV_SCALE");
    long v = s ? kstrtol(s, 0, 10) : 0;
    char *t = v >= 100 && v <= 300 ? 0 : text("/run/devios/scale", 15);
    if (t) { v = kstrtol(t, 0, 10); kmfree(t); }
    return v >= 100 && v <= 300 ? (int)v : 100;
}

static int window(void)
{
    static char e_home[220], e_user[80], e_run[120], e_wl[80], e_cfg[230], e_scale[40], e_tz[80];
    if (!installed() && fetch(1)) return 1;
    if (!there(WS_DIR "/lib/libnftables.so.1"))
        say(1, "This DeviOS was built without its stand-in for nftables: Windscribe's helper cannot start and the window says it cannot reach it.");
    setup();
    if (!keeper_runs()) {                               /* the boot job did not run yet (the first start): the keeper now */
        long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
        if (!pid) { static char *const av[] = { WS_SELF, "--helper", 0 }; dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0); dv_exit_group(127); }
        if (pid > 0) while (dv_syscall(NR_wait4, pid, 0, 0, 0, 0, 0) == -EINTR) { }
    }
    for (int i = 0; i < 50 && !there(WS_SOCK); i++) dv_sleep_ms(200);       /* the window itself waits 5 s more for it */
    const char *home = dv_getenv("HOME"), *user = dv_getenv("USER"), *run = dv_getenv("XDG_RUNTIME_DIR"), *wl = dv_getenv("WAYLAND_DISPLAY"),
               *tz = dv_getenv("TZ");
    if (!home || home[0] != '/' || strlen(home) > 200) home = "/root";
    if (!user || strlen(user) > 60) user = "root";
    if (!run || strncmp(run, "/run/", 5) || strlen(run) > 100) run = "/run/user/0";
    if (!wl || strchr(wl, '/') || !*wl || strlen(wl) > 60) wl = "wayland-0";
    ksnprintf(e_home, sizeof e_home, "HOME=%s", home);
    ksnprintf(e_user, sizeof e_user, "USER=%s", user);
    ksnprintf(e_run, sizeof e_run, "XDG_RUNTIME_DIR=%s", run);
    ksnprintf(e_wl, sizeof e_wl, "WAYLAND_DISPLAY=%s", wl);
    ksnprintf(e_cfg, sizeof e_cfg, "XDG_CONFIG_HOME=%s/.config", home);
    /* Qt draws with the desktop's Wayland (shared memory: no graphics card for it); fontconfig and xkbcommon take lib-debian's data; LD_LIBRARY_PATH
     * for what Debian's libraries in /opt/windscribe/lib need among themselves (libGL's libGLX), which the window's RUNPATH does not cover.
     * No systemctl on PATH: the window's "systemctl is-active systemd-resolved" fails, /etc/resolv.conf is DeviOS's own file, so it takes
     * resolvconf (dvnet's) for the VPN's name servers */
    char *env[24] = { "PATH=/usr/bin:/bin", e_home, e_user, e_run, e_wl, e_cfg, "LANG=C.UTF-8", "QT_QPA_PLATFORM=wayland",
                      "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=DeviOS", "LD_LIBRARY_PATH=" WS_DIR "/lib",
                      "FONTCONFIG_FILE=/usr/lib/dv-debian/fonts.conf", "XKB_CONFIG_ROOT=/usr/lib/dv-debian/xkb", "DBUS_SESSION_BUS_ADDRESS=disabled:" };
    int ne = 14, pct = scale_pct();
    if (pct != 100) { ksnprintf(e_scale, sizeof e_scale, "QT_SCALE_FACTOR=%d.%02d", pct / 100, pct % 100); env[ne++] = e_scale; }
    if (tz && strlen(tz) < 60) { ksnprintf(e_tz, sizeof e_tz, "TZ=%s", tz); env[ne++] = e_tz; }
    env[ne] = 0;
    static char *const av[] = { WS_GUI, 0 };
    /* what the window prints (its whole log: locations, addresses, the network's name) goes to a file of the account's, never to the kernel
     * log that dv-session would hand it to (it goes to the PC); Windscribe keeps its own log in ~/.local/share/Windscribe too */
    char cache[240], out[280];
    ksnprintf(cache, sizeof cache, "%s/.cache", home);
    ksnprintf(out, sizeof out, "%s/dv-windscribe-gui.log", cache);
    vfs_mkdir_p(cache, 0700);
    int log = dv_open(out, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    if (log < 0) log = dv_open("/dev/null", DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (log >= 0) { dv_syscall(NR_dup2, log, 1, 0, 0, 0, 0); dv_syscall(NR_dup2, log, 2, 0, 0, 0, 0); }
    dv_syscall(NR_chdir, (long)home, 0, 0, 0, 0, 0);
    long e = dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
    say(1, "Windscribe's window could not be started (%s).", kstrerror((int)e));
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--helper")) return keep();
    if (argc == 2 && !strcmp(argv[1], "--fetch")) return installed() ? 0 : fetch(0);
    (void)argv;
    return argc == 1 ? window() : 2;
}
