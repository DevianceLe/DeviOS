/* dv_notify.c -- the desktop's notifications from a command line (package pkg-shell; the socket: user/include/dvnotify.h).
 *
 *   dv-notify [-i info|warning|error] [-t SECONDS] TITLE [BODY]
 *       A toast at the lower right of the desktop that is in use (whoever is signed in;
 *       -t: how long it stays (10 s; 0: until it is clicked).  It also goes into the clock's list of past notifications.
 *
 *   devios-restart [--in SECONDS] [--why TEXT] [--poweroff] [--foreground] [--dry-run] | --cancel
 *       Restarts (or powers off) this computer the normal way (/usr/bin/reboot, /usr/bin/poweroff) after SECONDS (60).
 *       The desktop shows a minute's warning with a live countdown and two buttons: "Restart now", and "Wait 10 minutes",
 *       which puts it off once more each time it is pressed. With no desktop it waits and restarts. --dry-run does all of
 *       it but the restart (it says what it would do).  --cancel ends the one that waits.  One line per restart asked goes
 *       to the kernel log, with the why.
 *
 * The same program under both names (argv[0]).  An older dv-shell has no socket: then the notice goes through the kernel's
 * notification (/dev/dvupdate's DVU_NOTIFY), without buttons. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "dvsys.h"
#include "devupd.h"
#include "dvnotify.h"

#define NR_wait4   61
#define NR_kill    62
#define NR_fork    57
#define NR_setsid  112
#define NR_dup2    33
#define NR_execve  59
#define NR_reboot  169
#define NR_rt_sigaction 13
#define PIDFILE    "/run/devios-restart.pid"
#define WAIT_MS    (10u * 60u * 1000u)               /* "Wait 10 minutes" */
#define WARN_MS    60000u                            /* the countdown shows from a minute before */
#define ICON_INFO  17                                /* kernel/ui.h's UI_ICON_INFO, _WARNING, _ERROR */

static void out(int fd, const char *s) { dv_write(fd, s, strlen(s)); }
static int detached;                                 /* devios-restart in the background: its stdout is the log already */
static void say(const char *s) { if (!detached) out(1, s); }
static uint64_t now_ms(void) { return dv_mono_ns() / 1000000u; }

/* ------------------------------------------------------------------ the socket */
struct nv { int fd; uint32_t n; uint8_t in[NV_MAX + 4]; };

static int nv_open(struct nv *c)
{
    const char *p = dv_getenv("DV_NOTIFY_SOCK");      /* tests: a socket of their own */
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, p && p[0] ? p : NV_SOCK, sizeof a.path);
    c->n = 0;
    c->fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (c->fd < 0) return c->fd;
    int r = dv_connect(c->fd, &a, sizeof a);
    if (r < 0) { dv_close(c->fd); c->fd = -1; return r; }
    return 0;
}

static void nv_close(struct nv *c) { if (c->fd >= 0) dv_close(c->fd); c->fd = -1; c->n = 0; }

static int nv_send(struct nv *c, const char *const *w, int n)
{
    uint8_t b[NV_MAX + 4];
    uint32_t o = 4;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(w[i]) + 1;
        if (o + l > sizeof b) return -E2BIG;
        memcpy(b + o, w[i], l);
        o += (uint32_t)l;
    }
    uint32_t len = o - 4;
    memcpy(b, &len, 4);
    for (uint32_t k = 0; k < o; ) {
        long r = dv_write(c->fd, b + k, o - k);
        if (r == -EINTR) continue;
        if (r <= 0) return r < 0 ? (int)r : -EIO;
        k += (uint32_t)r;
    }
    return 0;
}

/* the next record from dv-shell into w (its words), waiting up to ms; 1 one came, 0 none yet, -1 the connection ended */
static int nv_next(struct nv *c, char **w, int max, int *nw, int ms)
{
    for (;;) {
        if (c->n >= 4) {
            uint32_t want;
            memcpy(&want, c->in, 4);
            if (want > NV_MAX) return -1;
            if (c->n >= 4 + want) {
                static char rec[NV_MAX + 1];
                memcpy(rec, c->in + 4, want);
                rec[want] = 0;
                memmove(c->in, c->in + 4 + want, c->n - 4 - want);
                c->n -= 4 + want;
                int n = 0;
                for (char *s = rec, *end = rec + want; s < end && n < max; s += strlen(s) + 1) w[n++] = s;
                *nw = n;
                return 1;
            }
        }
        struct dv_pollfd q = { c->fd, DV_POLLIN, 0 };
        int r = dv_poll(&q, 1, ms);
        if (r == -EINTR) continue;
        if (r <= 0) return 0;
        long k = dv_read(c->fd, c->in + c->n, sizeof c->in - c->n);
        if (k == -EINTR || k == -EAGAIN) continue;
        if (k <= 0) return -1;
        c->n += (uint32_t)k;
        ms = 0;                                       /* what is there now, no more waiting */
    }
}

static int nv_show(struct nv *c, const char *key, int level, unsigned secs, const char *title, const char *body,
                   const char *b0, const char *b1)
{
    static const char *const lv[3] = { "info", "warning", "error" };
    char s[16];
    ksnprintf(s, sizeof s, "%u", secs);
    const char *w[8] = { "show", key, lv[level], s, title, body ? body : "", b0, b1 };
    return nv_send(c, w, 6 + (b0 ? 1 : 0) + (b0 && b1 ? 1 : 0));
}

/* the kernel's notification: an older dv-shell's toast (no buttons, 5 s) */
static int kern_notify(int level, const char *title, const char *body)
{
    if (dv_getenv("DV_NOTIFY_SOCK")) return -ENOENT;        /* a test's own socket: never the real desktop */
    int fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    char b[4 + 64 + 256];
    int32_t ic = ICON_INFO + level;
    memcpy(b, &ic, 4);
    size_t o = 4;
    const char *v[2] = { title, body ? body : "" };
    for (int i = 0; i < 2; i++) {
        size_t l = strlen(v[i]), cap = i ? 255 : 63;
        if (l > cap) l = cap;
        memcpy(b + o, v[i], l);
        o += l;
        b[o++] = 0;
    }
    struct dvupd_hdr h = { DVU_NOTIFY, (uint32_t)o };
    struct dvupd_rep r = { -EIO, 0 };
    int rc = dv_write(fd, &h, sizeof h) == (long)sizeof h && dv_write(fd, b, o) == (long)o && dv_read(fd, &r, sizeof r) == (long)sizeof r ? r.rc : -EIO;
    dv_close(fd);
    return rc;
}

static int level_of(const char *s)
{
    if (!strcmp(s, "info")) return NV_INFO;
    if (!strcmp(s, "warning") || !strcmp(s, "warn")) return NV_WARNING;
    if (!strcmp(s, "error")) return NV_ERROR;
    return -1;
}

/* ------------------------------------------------------------------ dv-notify */
static int notify_main(int argc, char **argv)
{
    int level = NV_INFO;
    long secs = 10;
    const char *title = 0, *body = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            out(1, "Usage: dv-notify [-i info|warning|error] [-t SECONDS] TITLE [BODY]\n"
                   "Shows a notification at the lower right of the desktop that is in use.  -t: how long it\n"
                   "stays (10 s; 0: until it is clicked).  The clock's list keeps the last 50.\n");
            return 0;
        }
        if (!strcmp(argv[i], "-i") && i + 1 < argc) {
            if ((level = level_of(argv[++i])) < 0) { out(2, "dv-notify: -i takes info, warning or error\n"); return 2; }
        } else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
            char *e;
            secs = kstrtol(argv[++i], &e, 10);
            if (*e || e == argv[i] || secs < 0 || secs > 86400) { out(2, "dv-notify: -t takes seconds, 0 to 86400\n"); return 2; }
        } else if (!title) title = argv[i];
        else if (!body) body = argv[i];
        else { out(2, "dv-notify: too many words: put the body in quotes (see dv-notify --help)\n"); return 2; }
    }
    if (!title || !title[0]) { out(2, "Usage: dv-notify [-i info|warning|error] [-t SECONDS] TITLE [BODY]\n"); return 2; }
    struct nv c;
    if (!nv_open(&c)) {
        char *w[8];
        int n = 0, got = !nv_show(&c, "1", level, (unsigned)secs, title, body, 0, 0) ? nv_next(&c, w, 8, &n, 3000) : -1;
        nv_close(&c);
        if (got == 1 && n >= 1 && !strcmp(w[0], "ok")) return 0;
    }
    if (!kern_notify(level, title, body)) return 0;
    out(2, "dv-notify: no desktop to show it on\n");
    return 1;
}

/* ------------------------------------------------------------------ devios-restart */
static void klogline(const char *s)
{
    int fd = dv_open("/dev/kmsg", DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (fd < 0) return;
    dv_write(fd, s, strlen(s));
    dv_close(fd);
}

/* the why as it may go to the log and the screen: one line, printable, 120 bytes at most */
static void clean_why(char *d, size_t cap, const char *s)
{
    size_t k = 0;
    for (; s && *s && k + 1 < cap && k < 120; s++) d[k++] = (uint8_t)*s < ' ' || *s == 127 ? ' ' : *s;
    d[k] = 0;
}

static void go(int poweroff, int dry)
{
    char b[160];
    ksnprintf(b, sizeof b, "devios-restart: %s now%s\n", poweroff ? "powering off" : "restarting", dry ? " (dry run: not done)" : "");
    klogline(b);
    if (dry) { say(b); return; }
    static const char *const rb[] = { "/usr/bin/reboot", "/bin/reboot", 0 }, *const po[] = { "/usr/bin/poweroff", "/bin/poweroff", 0 };
    const char *const *p = poweroff ? po : rb;
    for (int i = 0; p[i]; i++) {
        char *av[] = { (char *)p[i], 0 };
        dv_syscall(NR_execve, (long)p[i], (long)av, (long)dv_environ, 0, 0, 0);
    }
    dv_syscall(NR_reboot, 0xfee1deadL, 672274793L, poweroff ? 0x4321FEDCL : 0x01234567L, 0, 0, 0);    /* the kernel's safe restart */
}

static void words(char *b, size_t cap, uint64_t ms)
{
    unsigned s = (unsigned)((ms + 999) / 1000);
    if (s >= 120) ksnprintf(b, cap, "%u min", (s + 59) / 60);
    else ksnprintf(b, cap, "%u s", s);
}

static int countdown(uint64_t ms, const char *why, int poweroff, int dry)
{
    const char *verb = poweroff ? "Shutting down" : "Restarting", *now_b = poweroff ? "Shut down now" : "Restart now";
    uint64_t at = now_ms() + ms, kern_said = 0;
    int waits = 0, shown = 0, early = 0;
    struct nv c = { -1, 0, { 0 } };
    for (;;) {
        uint64_t t = now_ms();
        if (t >= at) break;
        uint64_t left = at - t;
        if (c.fd < 0 && nv_open(&c)) c.fd = -1;
        char tl[64], body[256], wl[16];
        words(wl, sizeof wl, left);
        if (left > WARN_MS) {                         /* far off: one short notice now, the countdown later */
            if (!early) {
                early = 1;
                ksnprintf(tl, sizeof tl, "%s in %s", verb, wl);
                ksnprintf(body, sizeof body, "%s%sA minute before, a countdown shows here.", why, why[0] ? "\n" : "");
                if (c.fd < 0 || nv_show(&c, "e", NV_INFO, 10, tl, body, 0, 0)) { nv_close(&c); kern_notify(NV_INFO, tl, body); }
            }
        } else {
            ksnprintf(tl, sizeof tl, "%s in %s", verb, wl);
            if (waits) ksnprintf(body, sizeof body, "%s%sPut off %d time%s already; each wait adds 10 minutes.", why, why[0] ? "\n" : "", waits, waits == 1 ? "" : "s");
            else ksnprintf(body, sizeof body, "%s%sEach wait puts it off 10 minutes.", why, why[0] ? "\n" : "");
            if (c.fd >= 0 && nv_show(&c, "r", NV_WARNING, 0, tl, body, now_b, "Wait 10 minutes")) nv_close(&c);
            if (c.fd >= 0) shown = 1;
            else if (!kern_said || (left <= 10000 && kern_said > 10000)) { kern_notify(NV_WARNING, tl, why); kern_said = left; }
        }
        /* until the next whole second, or what dv-shell says */
        uint64_t step = left % 1000 ? left % 1000 : 1000;
        uint64_t until = now_ms() + step;
        while (c.fd >= 0) {
            uint64_t n2 = now_ms();
            if (n2 >= until) break;
            char *w[8];
            int nw = 0, r = nv_next(&c, w, 8, &nw, (int)(until - n2));
            if (r < 0) { nv_close(&c); shown = 0; break; }
            if (!r || nw < 3 || strcmp(w[0], "click") || strcmp(w[1], "r")) continue;
            if (w[2][0] == '0') {
                klogline(poweroff ? "devios-restart: the owner chose shut down now\n" : "devios-restart: the owner chose restart now\n");
                at = now_ms();
                break;
            }
            waits++;
            at = now_ms() + WAIT_MS;
            early = 1;                                /* no early notice again: the countdown comes back a minute before */
            char b[96];
            ksnprintf(b, sizeof b, "devios-restart: put off 10 minutes (%d time%s)\n", waits, waits == 1 ? "" : "s");
            klogline(b);
            say(b);
            const char *cw[2] = { "close", "r" };
            nv_send(&c, cw, 2);
            shown = 0;
            ksnprintf(tl, sizeof tl, "%s put off 10 minutes", poweroff ? "Shutdown" : "Restart");
            nv_show(&c, "p", NV_INFO, 6, tl, "A minute before, the countdown shows here again.", 0, 0);
            break;
        }
        if (c.fd < 0) { uint64_t n2 = now_ms(); if (n2 < until) dv_sleep_ms((uint32_t)(until - n2)); }
    }
    (void)shown;
    if (c.fd >= 0) {
        const char *cw[2] = { "close", "r" };
        nv_send(&c, cw, 2);
        nv_close(&c);
    }
    go(poweroff, dry);
    return dry ? 0 : 1;                               /* here only when the restart did not happen */
}

static int cancel(void)
{
    char b[24];
    int fd = dv_open(PIDFILE, 0, 0);
    long n = fd >= 0 ? dv_read(fd, b, sizeof b - 1) : -1;
    if (fd >= 0) dv_close(fd);
    if (n <= 0) { out(1, "devios-restart: none waits\n"); return 1; }
    b[n] = 0;
    long pid = kstrtol(b, 0, 10);
    if (pid <= 1 || dv_syscall(NR_kill, pid, 15, 0, 0, 0, 0)) { dv_unlink(PIDFILE); out(1, "devios-restart: none waits\n"); return 1; }
    dv_unlink(PIDFILE);
    klogline("devios-restart: the restart that waited was cancelled\n");
    out(1, "devios-restart: cancelled\n");
    return 0;
}

static int restart_main(int argc, char **argv)
{
    long secs = 60;
    int poweroff = 0, fg = 0, dry = 0;
    const char *why = "";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            out(1, "Usage: devios-restart [--in SECONDS] [--why TEXT] [--poweroff] [--foreground] [--dry-run] | --cancel\n"
                   "Restarts this computer after SECONDS (60).  The desktop shows a countdown a minute before, with\n"
                   "\"Restart now\" and \"Wait 10 minutes\" (each press puts it off once more).  Without a desktop it\n"
                   "waits and restarts.  It leaves this terminal at once unless --foreground; --dry-run does all but\n"
                   "the restart; --cancel ends the one that waits.  --why goes to the screen and the log: no secrets.\n");
            return 0;
        }
        if (!strcmp(argv[i], "--in") && i + 1 < argc) {
            char *e;
            secs = kstrtol(argv[++i], &e, 10);
            if (*e || e == argv[i] || secs < 0 || secs > 7 * 86400) { out(2, "devios-restart: --in takes seconds\n"); return 2; }
        } else if (!strcmp(argv[i], "--why") && i + 1 < argc) why = argv[++i];
        else if (!strcmp(argv[i], "--poweroff")) poweroff = 1;
        else if (!strcmp(argv[i], "--foreground")) fg = 1;
        else if (!strcmp(argv[i], "--dry-run")) dry = 1;
        else if (!strcmp(argv[i], "--cancel")) return cancel();
        else { out(2, "devios-restart: unknown option (see devios-restart --help)\n"); return 2; }
    }
    char w[128], b[256];
    clean_why(w, sizeof w, why);
    ksnprintf(b, sizeof b, "devios-restart: %s asked in %ld s%s%s%s%s\n", poweroff ? "shutdown" : "restart", secs,
              w[0] ? " (why: " : "", w, w[0] ? ")" : "", dry ? " (dry run)" : "");
    klogline(b);
    if (!fg) {
        long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
        if (pid < 0) { out(2, "devios-restart: cannot start in the background\n"); return 1; }
        if (pid) {
            dv_syscall(NR_wait4, pid, 0, 0, 0, 0, 0);
            ksnprintf(b, sizeof b, "devios-restart: %s in %ld s%s; `devios-restart --cancel` stops it\n",
                      poweroff ? "shutting down" : "restarting", secs, dry ? " (dry run)" : "");
            out(1, b);
            return 0;
        }
        detached = 1;
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        if (dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0) != 0) dv_exit_group(0);
        uint64_t ign[4] = { 1, 0, 0, 0 };              /* SIG_IGN for SIGHUP: the session that started it may end */
        dv_syscall(NR_rt_sigaction, 1, (long)ign, 0, 8, 0, 0);
        int nul = dv_open("/dev/null", 2, 0), log = dv_open("/dev/kmsg", DV_O_WRONLY, 0);
        if (log < 0) log = nul;
        dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
        dv_syscall(NR_dup2, log, 1, 0, 0, 0, 0);
        dv_syscall(NR_dup2, log, 2, 0, 0, 0, 0);
    }
    /* the latest ask wins: one that waited before ends */
    int fd = dv_open(PIDFILE, 0, 0);
    if (fd >= 0) {
        char p[24];
        long n = dv_read(fd, p, sizeof p - 1);
        dv_close(fd);
        long old = n > 0 ? (p[n] = 0, kstrtol(p, 0, 10)) : 0;
        if (old > 1 && old != dv_getpid()) dv_syscall(NR_kill, old, 15, 0, 0, 0, 0);
    }
    if ((fd = dv_open(PIDFILE, 01 | 0100 | 01000 | DV_O_CLOEXEC, 0644)) >= 0) {
        char p[24];
        ksnprintf(p, sizeof p, "%d\n", dv_getpid());
        dv_write(fd, p, strlen(p));
        dv_close(fd);
    }
    int r = countdown((uint64_t)secs * 1000u, w, poweroff, dry);
    dv_unlink(PIDFILE);
    return r;
}

int main(int argc, char **argv)
{
    const char *a0 = argc > 0 ? argv[0] : "dv-notify", *s = strrchr(a0, '/');
    if (s) a0 = s + 1;
    if (!strcmp(a0, "devios-restart")) return restart_main(argc, argv);
    return notify_main(argc, argv);
}
