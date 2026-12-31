/* cr_main.c -- dv-chrome: starts Google Chrome for the account that asks (docs/chrome.md, package app-chrome).
 *
 *   dv-chrome [ADDRESS ...]        starts Chrome, or hands the addresses to the Chrome that runs; the first time Chrome is fetched from Google before that
 *   dv-chrome --update             asks Google's repository now, and installs a newer Chrome
 *   dv-chrome --installer FILE     the same with Google's package that is here already; it must be the one Google's signed list names
 *
 * CHROME RUNS BEHIND THE FENCE OR NOT AT ALL.  Everything in DeviOS is root and Chrome's own sandbox does not run here, so DeviOS's fence stands around all of
 * Chrome (user/include/fence.h, DVFP_BIG): it reads the system's programs and libraries, writes in its profile (HOME/.config/google-chrome), the account's
 * Downloads and its cache folder (HOME/.cache/google-chrome), draws its windows, plays sound, uses the microphone and the camera, and reaches the internet;
 * nothing else of the computer (docs/fence.md).  When the fence cannot be put up this says so and starts nothing; no switch starts Chrome without it.
 *
 * Google's repository is asked at most once a day, at a start, by a process of its own: Chrome starts at once with the version there is, and a new one
 * is used from the next start.  What Chrome prints goes nowhere: addresses and names could be in it, and the system's log goes to the PC. */
#include "chrome.h"
#include "debdata.h"
#include "lxlook.h"
#include "gpuuse.h"

#define NR_dup2     33
#define NR_fork     57
#define NR_execve   59
#define NR_wait4    61
#define NR_kill     62
#define NR_chdir    80
#define NR_setsid  112

void cr_say(int bad, const char *fmt, ...)
{
    char b[400];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b - 1, fmt, ap);
    __builtin_va_end(ap);
    wl_ask(4, "sss", "Google Chrome", b, bad ? "warning" : "info");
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

int cr_run(char *const *av)
{
    static char *const env[] = { "PATH=/usr/bin:/bin", "HOME=/root", "XDG_RUNTIME_DIR=/run/user/0", 0 };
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

static int name_ok(const char *s, size_t max)
{
    size_t n = 0;
    for (; s[n]; n++) if (!((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') || (s[n] >= '0' && s[n] <= '9') || s[n] == '-' || s[n] == '_' || s[n] == '.')) return 0;
    return n && n < max && strcmp(s, ".") && strcmp(s, "..");
}

/* the account: its home is /home/NAME (dv-session gives each program its account's HOME); anything else is not taken */
static int account(struct cr_home *h)
{
    const char *home = dv_getenv("HOME"), *user = dv_getenv("USER");
    struct vfs_stat st;
    if (!home || !*home) home = "/home/user";
    if (strncmp(home, "/home/", 6) || !name_ok(home + 6, 48) || vfs_stat(home, &st) || !S_ISDIR(st.mode)) return -1;
    strlcpy(h->home, home, sizeof h->home);
    strlcpy(h->user, user && name_ok(user, sizeof h->user) ? user : home + 6, sizeof h->user);
    ksnprintf(h->prof, sizeof h->prof, "%s/.config/google-chrome", home);
    ksnprintf(h->loads, sizeof h->loads, "%s/Downloads", home);
    ksnprintf(h->tmp, sizeof h->tmp, "%s/.cache/google-chrome", home);
    ksnprintf(h->sound, sizeof h->sound, "%s/sound", h->tmp);
    return 0;
}

/* the account's display scale in percent: $DV_SCALE, /run/devios/scale, /etc/devios/scale (the contract of the accounts and scaling branches), else 100 */
static int scale_pct(void)
{
    static const char *const file[] = { "/run/devios/scale", "/etc/devios/scale" };
    const char *s = dv_getenv("DV_SCALE");
    long v = s ? kstrtol(s, 0, 10) : 0;
    for (int i = 0; i < 2 && (v < 100 || v > 300); i++) {
        void *d = 0;
        size_t n = 0;
        char b[16];
        if (vfs_read_all(file[i], &d, &n, 15)) continue;
        memcpy(b, d, n);
        b[n] = 0;
        kmfree(d);
        v = kstrtol(b, 0, 10);
    }
    return v >= 100 && v <= 300 ? (int)v : 100;
}

/* Does the desktop offer wp_fractional_scale_manager_v1?  Then it tells Chrome the scale itself (branch scaling announces it when the scale is not 100 %) */
static int wl_offers(const char *iface)
{
    const char *dir = dv_getenv("XDG_RUNTIME_DIR"), *sock = dv_getenv("WAYLAND_DISPLAY");
    struct dv_sockaddr_un a = { DV_AF_UNIX, "" };
    uint32_t m[3];
    static uint8_t in[16384];
    int fd, nin = 0, found = 0;
    ksnprintf(a.path, sizeof a.path, "%s/%s", dir ? dir : "/run/user/0", sock ? sock : "wayland-0");
    if ((fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0)) < 0) return 0;
    if (dv_connect(fd, &a, (uint32_t)(2 + strlen(a.path) + 1))) { dv_close(fd); return 0; }
    m[0] = 1; m[1] = 12u << 16 | 1; m[2] = 2;           /* wl_display.get_registry(new id 2) */
    uint32_t s[3] = { 1, 12u << 16 | 0, 3 };            /* wl_display.sync(new id 3) */
    if (dv_write(fd, m, 12) != 12 || dv_write(fd, s, 12) != 12) { dv_close(fd); return 0; }
    for (uint64_t end = clock_ms() + 2000; clock_ms() < end; ) {
        struct dv_pollfd p = { fd, DV_POLLIN, 0 };
        if (dv_poll(&p, 1, 200) <= 0) continue;
        long r = dv_read(fd, in + nin, sizeof in - (size_t)nin);
        if (r <= 0) break;
        nin += (int)r;
        int o = 0, done = 0;
        while (nin - o >= 8) {
            uint32_t id, h;
            memcpy(&id, in + o, 4);
            memcpy(&h, in + o + 4, 4);
            uint32_t len = h >> 16;
            if (len < 8 || len > sizeof in) { done = 1; break; }
            if ((uint32_t)(nin - o) < len) break;
            if (id == 3) done = 1;                      /* wl_callback.done: all globals were said */
            if (id == 2 && !(h & 0xFFFF) && len >= 16) {          /* wl_registry.global(name, interface, version) */
                uint32_t sl;
                memcpy(&sl, in + o + 12, 4);
                if (sl && sl <= len - 16 && !strncmp((char *)in + o + 16, iface, sl) && strlen(iface) + 1 == sl) found = 1;
            }
            o += (int)len;
        }
        memmove(in, in + o, (size_t)(nin - o));
        nin -= o;
        if (done || nin == (int)sizeof in) break;
    }
    dv_close(fd);
    return found;
}

static const char *why(int e)
{
    if (e == -ENOSYS || e == -EINVAL || e == -EPERM) return "the fence that keeps it in its place is not in this DeviOS: install the newest update";
    if (e == -EAGAIN) return "the fence that keeps it in its place was just renewed: try again in a few minutes";
    return kstrerror(e);
}

/* THE ONE THAT WALKED IN STAYS, and Chrome is its child: with the first process of a fence all the others end.  While it waits it is the sound server
 * (user/discord/dc_pulse.c): Chrome plays and records through PulseAudio, at h->sound */
static void stay(long pid, int rep, int out)
{
    int st = 0, none = 0, s = 0;
    for (uint64_t look = 0; none < 3; ) {
        long r;
        char b[1024];
        snd_step(300);
        while (rep >= 0 && (r = dv_read(rep, b, sizeof b)) > 0) if (out >= 0) dv_write(out, b, (size_t)r);     /* the fence's report: at most 40 lines */
        while ((r = dv_syscall(NR_wait4, -1, (long)&s, 1, 0, 0, 0)) > 0) if (r == pid) { st = s; pid = 0; }
        if (pid || clock_ms() < look) continue;
        look = clock_ms() + 300;
        none = dv_syscall(NR_kill, -1, 0, 0, 0, 0, 0) ? none + 1 : 0;
    }
    dv_exit_group(over(st));
}

/* the zone DeviOS's own clock shows (tz= in /etc/devios/clock.conf, Eastern when nobody picked one: kernel/clock.c), as TZ=Area/City; 0 when there is none
 * fit to hand over.  Chrome's pages tell the time by it (ICU has the zones in Chrome's own icudtl.dat); without it they would show UTC */
static int clock_zone(char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    char b[512];
    if (vfs_read_all("/etc/devios/clock.conf", &d, &n, sizeof b - 1)) return 0;
    memcpy(b, d, n);
    b[n] = 0;
    kmfree(d);
    for (char *l = b; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, "tz=", 3)) continue;
        size_t k = 0;
        for (const char *z = l + 3; z[k] && z[k] != '\n'; k++)
            if (!((z[k] >= 'a' && z[k] <= 'z') || (z[k] >= 'A' && z[k] <= 'Z') || (z[k] >= '0' && z[k] <= '9') || z[k] == '/' || z[k] == '_' || z[k] == '-' || z[k] == '+')) return 0;
        if (!k || k > 60 || l[3] == '/') return 0;                     /* no dots: never a path of its own */
        ksnprintf(out, cap, "TZ=%.*s", (int)k, l + 3);
        return 1;
    }
    return 0;
}

/* in the child: walks in and starts Chrome.  Comes back only with an error; tell: the pipe for that */
static int walk_in(const struct cr_home *h, const char *ver, char **urls, int nurl, int tell)
{
    static struct dvf_policy p;
    static char chrome[160], crash[160], e_home[220], e_user[80], e_logname[80], e_tmp[280], e_cache[280], e_cfg[230], e_pulse[300], e_run[120], e_wl[80],
                prof[300], tz[80] = "TZ=", scale[48], feat[80];
    const char *run = dv_getenv("XDG_RUNTIME_DIR"), *wl = dv_getenv("WAYLAND_DISPLAY"), *z = dv_getenv("TZ");
    if (!run || strncmp(run, "/run/", 5) || strstr(run, "..") || strlen(run) > 90) run = "/run/user/0";
    if (!wl || strchr(wl, '/') || strlen(wl) > 40 || !*wl) wl = "wayland-0";
    ksnprintf(chrome, sizeof chrome, CR_PROGS "/%s/chrome", ver);
    ksnprintf(crash, sizeof crash, CR_PROGS "/%s/chrome_crashpad_handler", ver);
    ksnprintf(e_home, sizeof e_home, "HOME=%s", h->home);
    ksnprintf(e_user, sizeof e_user, "USER=%s", h->user);
    ksnprintf(e_logname, sizeof e_logname, "LOGNAME=%s", h->user);
    ksnprintf(e_tmp, sizeof e_tmp, "TMPDIR=%s", h->tmp);
    ksnprintf(e_cache, sizeof e_cache, "XDG_CACHE_HOME=%s", h->tmp);
    ksnprintf(e_cfg, sizeof e_cfg, "XDG_CONFIG_HOME=%s/.config", h->home);
    ksnprintf(e_pulse, sizeof e_pulse, "PULSE_SERVER=unix:%s", h->sound);
    ksnprintf(e_run, sizeof e_run, "XDG_RUNTIME_DIR=%s", run);
    ksnprintf(e_wl, sizeof e_wl, "WAYLAND_DISPLAY=%s", wl);
    ksnprintf(prof, sizeof prof, "--user-data-dir=%s", h->prof);
    char *env[26] = { "PATH=/usr/bin:/bin", e_home, e_user, e_logname, "LANG=C.UTF-8", e_run, e_wl, "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=DeviOS",
                      e_tmp, e_cache, e_cfg, e_pulse, "ALSA_CONFIG_PATH=" CR_LIB "/alsa.conf", "GSETTINGS_BACKEND=memory", "NO_AT_BRIDGE=1", "GTK_USE_PORTAL=0",
                      "DBUS_SESSION_BUS_ADDRESS=disabled:" };
    int ne = 18;
    /* lib-debian's fonts, GTK's settings schemas and the keyboard's data (debdata.h), shared with Discord; until lib-debian has them, app-chrome's own
     * copies of before.  The keyboard's data: GTK compiles a keymap by name (evdev, pc105, us) before the desktop's comes; without any, xkbcommon has no
     * context and GTK ends Chrome at once (xkb_context_ref of nothing): every DeviOS without alpine-base, cin's the test PC first */
    const char *fc = deb_fonts_env(CR_LIB), *gs = deb_schemas_env(CR_LIB);
    env[ne++] = (char *)deb_xkb_env(CR_LIB);
    if (fc) env[ne++] = (char *)fc;
    if (gs) env[ne++] = (char *)gs;
    if (z && strlen(z) < 70) { strlcat(tz, z, sizeof tz); env[ne++] = tz; }
    else if (clock_zone(tz, sizeof tz)) env[ne++] = tz;
    int dark = lx_look_dark();                          /* the desktop's light or dark (lxlook.h): Chrome's Appearance > Mode "Device" */
    if (dark) env[ne++] = LX_GTK_DARK;
    env[ne] = 0;
    /* --no-sandbox: Chrome's own sandbox needs namespaces and seccomp, which linux.ko does not have; the fence stands in its place.  --disable-gpu: unless a
     * card offers its render node and lib-debian has Mesa (gpu-unified: gpu_wants, gpu_enter); then Chrome draws with the card, else with the processor.  --disable-http-cache: a program has 256 open files at most (PROC_FD_MAX in the core),
     * and Chromium's network process keeps one open for each file of its cache (docs/discord.md).  --password-store=basic: no keyring service in DeviOS */
    char *av[48] = { chrome, "--no-sandbox", "--ozone-platform=wayland", "--disable-gpu", "--disable-http-cache", "--password-store=basic",
                     "--no-default-browser-check", "--disable-features=MediaRouter", prof };
    int ac = 9;
    int pct = scale_pct();
    if (pct != 100 && wl_offers("wp_fractional_scale_manager_v1")) {
        strlcpy(feat, "--enable-features=WaylandFractionalScaleV1", sizeof feat);       /* the desktop tells Chrome the scale */
        av[ac++] = feat;
    } else if (pct != 100) {
        ksnprintf(scale, sizeof scale, "--force-device-scale-factor=%d.%02d", pct / 100, pct % 100);
        av[ac++] = scale;
    }
    if (dark) av[ac++] = LX_CHROMIUM_DARK;
#ifdef CR_TEST
    /* a test build only (make CHROME_CFLAGS="-Ikernel -Iuser/include -DCR_TEST"): DV_CHROME_SHOT=1 draws the first address without a window, behind the same
     * fence, into Downloads/chrome-shot.png and ends; the account's own Chrome and its window are not touched when HOME is another one */
    static char shot[300];
    if (dv_getenv("DV_CHROME_SHOT")) {
        ksnprintf(shot, sizeof shot, "--screenshot=%s/chrome-shot.png", h->loads);
        av[ac++] = "--headless=new";
        av[ac++] = shot;
        av[ac++] = "--window-size=1280,900";
        av[ac++] = "--virtual-time-budget=20000";
        av[ac++] = "--autoplay-policy=no-user-gesture-required";
    }
#endif
    if (nurl) av[ac++] = "--";
    for (int i = 0; i < nurl && ac < 46; i++) av[ac++] = urls[i];
    av[ac] = 0;
    int gpu = gpu_wants("chrome", "chrome");
    if (gpu) ne = gpu_debian_env(env, ne);                       /* lib-debian-gpu's Mesa (gpuuse.h) */
    memset(&p, 0, sizeof p);
    p.size = sizeof p;
    p.flags = DVFP_BIG | DVFP_NET | DVFP_WAYLAND | DVFP_SOUND;
    strlcpy(p.project, h->prof, sizeof p.project);
    strlcpy(p.data, h->loads, sizeof p.data);
    strlcpy(p.tmp, h->tmp, sizeof p.tmp);
    strlcpy(p.exec[0], chrome, sizeof p.exec[0]);       /* Chrome starts itself again for its other processes */
    strlcpy(p.exec[1], crash, sizeof p.exec[1]);
    p.mem_mb = CR_MEM_MB;
    p.nproc = 1500;
    p.disk_mb = 8192;
    /* what the fence refused Chrome, by name, for whoever looks after this computer: HOME/.cache/google-chrome/fence-report.txt, new at each start.  It stays
     * in the account's own folder; the system's log has only the kind of each refusal (it goes to the PC) */
    int rp[2] = { -1, -1 };
    p.report_fd = dv_pipe2(rp, DV_O_CLOEXEC | DV_O_NONBLOCK) ? -1 : rp[1];
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    quiet(0);
    long e = gpu_enter(&p, gpu, av, &ac);
    if (rp[1] >= 0) dv_close(rp[1]);                    /* the fence has it now */
    if (e) return e > 0 ? -EIO : (int)e;
    if ((e = dv_syscall(NR_chdir, (long)h->prof, 0, 0, 0, 0, 0)) < 0) return (int)e;
    dv_unlink(h->sound);                                /* one left by a Chrome that ended hard */
    snd_open(h->sound);                                 /* there before Chrome looks for it; without it Chrome runs, silent */
    char rf[300];
    ksnprintf(rf, sizeof rf, "%s/fence-report.txt", h->tmp);
    int out = rp[0] >= 0 ? dv_open(rf, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600) : -1;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (pid) { dv_close(tell); stay(pid, rp[0], out); }
    return (int)dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
}

static int start(const struct cr_home *h, const char *ver, char **urls, int nurl)
{
    int p[2], e = 0, st = 0;
    if ((e = dv_pipe2(p, DV_O_CLOEXEC)) < 0) return cr_say(1, "Google Chrome could not be started: %s.", kstrerror(e)), 1;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        e = walk_in(h, ver, urls, nurl, p[1]);
        dv_write(p[1], &e, sizeof e);
        dv_exit_group(126);
    }
    dv_close(p[1]);
    if (pid < 0) e = (int)pid;
    else if (dv_read(p[0], &e, sizeof e) != sizeof e) e = 0;        /* the pipe closed at the execve: it runs */
    dv_close(p[0]);
    if (e) { cr_say(1, "Google Chrome was not started: %s.", why(e)); return 1; }
    klog(KLOG_INFO, "chrome: started behind the fence, pid %ld, version %s", pid, ver);
    uint64_t t0 = clock_ms();
    while (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) == -EINTR) { }
    klog(KLOG_INFO, "chrome: ended, status %d, after %llu s", over(st), (unsigned long long)((clock_ms() - t0) / 1000));
    if (over(st) && clock_ms() - t0 < 10000)            /* a second start that hands its addresses over ends at once too, but with 0 */
        cr_say(1, "Google Chrome stopped right after it started (status %d). Start it again; if it stops again, tell whoever looks after this computer.", over(st));
    return over(st);
}

static int url_ok(const char *s)                        /* http(s)://..., and nothing in it that no address has */
{
    size_t n = strlen(s);
    if (n > 2000 || (strncmp(s, "https://", 8) && strncmp(s, "http://", 7))) return 0;
    for (size_t i = 0; i < n; i++) if ((uint8_t)s[i] <= ' ' || (uint8_t)s[i] >= 127) return 0;
    return 1;
}

int main(int argc, char **argv)
{
    static char *urls[16];
    const char *deb = 0;
    int nurl = 0, update = 0;
    struct cr_home h;
    char ver[32];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--installer") && i + 1 < argc) deb = argv[++i];
        else if (!strcmp(argv[i], "--update")) update = 1;
        else if (url_ok(argv[i]) && nurl < 16) urls[nurl++] = argv[i];
        else return cr_say(1, "Google Chrome cannot open this."), 2;
    }
    if (update || deb) return cr_update(deb, 0);
    memset(&h, 0, sizeof h);
    if (account(&h)) return cr_say(1, "Google Chrome starts only for an account with its own folder in /home."), 2;
    vfs_mkdir_p(h.prof, 0700);
    vfs_mkdir_p(h.loads, 0755);
    vfs_mkdir_p(h.tmp, 0700);
    if (cr_current(ver, sizeof ver)) {
        if (cr_update(0, 0) || cr_current(ver, sizeof ver)) return 1;
    } else if (cr_due()) {                              /* once a day: Google's repository, by a process of its own; this start does not wait for it */
        long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
        if (!pid) {
            dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
            quiet(0);
            if (!dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0)) dv_exit_group(cr_update(0, 1));
            dv_exit_group(0);
        }
        if (pid > 0) while (dv_syscall(NR_wait4, pid, 0, 0, 0, 0, 0) == -EINTR) { }
    } else cr_tidy();
    return start(&h, ver, urls, nurl);
}
