/* powerd.c -- power management's core side (powerd.h has
 * the device's protocol and the markers).
 *
 * The decisions are the ring-3 daemon dv-power's: the plans, each CPU's
 * P-state from its load, the fan modes, per-plan brightness and the idle
 * dim.  The core keeps:
 *   - /dev/dvpower: the daemon's status (idle time, backlight, thermal), its
 *     event queue and its commands (backlight, dim, log, /proc/powerplan's
 *     text);
 *   - /proc/powerplan, byte for byte as the powerplan module had it: a read is
 *     what the daemon published, a write of a plan id becomes an event;
 *     desktop is up, started again when it ends (1 s, doubling to 60 s);
 *     when its beat stops for 10 s the fans go back to the BIOS, the screen
 *     comes back on and the daemon is killed (and so started again).  The
 *     modules' own leases put the CPUs (powerplan) and fan levels (sensors)
 *     back to the firmware's when the daemon stops driving them.
 * The thermal failsafe that needs no daemon is fanguard.c's (thermal_sample,
 * thermal_throttled, thermal_fake). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "vga.h"
#include "vfs.h"
#include "proc.h"
#include "input.h"
#include "r3apps.h"
#include "fanguard.h"
#include "powerd.h"
#include "svc.h"

#define QN 16
#define QL 40
#define PP_CAP 2048
#define BEAT_MS 10000

struct pfile { int pid, daemon; };

static kspinlock lk;
static struct waitq dq;
static char evq[QN][QL];
static int evn;
static struct pfile *dmn;                  /* the daemon's file */
static uint64_t last_beat, last_in;
static int beat_seen, lost;
static int dimmed, bl_saved = -1;
static char pp_text[PP_CAP], pp_over[16];
static int pp_len;
static uint64_t pp_over_ms;
static struct svc *sv;                     /* dv-power (svc.c) */

/* ------------------------------------------------------------ events */
void powerd_post(const char *ev)
{
    if (!ev || !*ev) return;
    kspin_lock(&lk);
    int i = -1;
    if (!strncmp(ev, "plan ", 5) || !strncmp(ev, "fan ", 4))      /* the newest of a kind wins */
        for (int k = 0; k < evn && i < 0; k++)
            if (!strncmp(evq[k], ev, 4)) i = k;
    if (i < 0) {
        if (evn == QN) { memmove(evq[0], evq[1], sizeof evq[0] * (QN - 1)); evn--; }
        i = evn++;
    }
    size_t n = strlen(ev);
    if (n > QL - 1) n = QL - 1;
    memcpy(evq[i], ev, n);
    evq[i][n] = 0;
    kspin_unlock(&lk);
    waitq_wake_all(&dq);
}

int powerd_daemon_up(void) { return dmn && beat_seen && !lost; }

/* ------------------------------------------------------------ the screen */
static void undim(const char *why)
{
    if (!dimmed) return;
    dimmed = 0;
    if (bl_saved >= 0) backlight_set(bl_saved);
    klog(KLOG_INFO, "power: screen on (%d%%, %s)", bl_saved, why);
}

static int on_input(const struct input_event *ev, void *arg)
{
    (void)ev; (void)arg;
    last_in = clock_ms();
    if (dimmed) { undim("input"); powerd_post("wake"); }
    return 0;
}

/* ------------------------------------------------------------ /dev/dvpower */
static int status(char *b, size_t cap)
{
    uint64_t now = clock_ms();
    int bl = backlight_get();
    return ksnprintf(b, cap, "idle %lu\nbl %d %d %d\nthermal %d %d\n", (unsigned long)(now - last_in),
                     bl, dimmed ? bl_saved : bl, dimmed, thermal_throttled(), thermal_last_mc());
}

static void *pd_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct pfile *f = kzalloc(sizeof *f);
    if (!f) { *err = -ENOMEM; return 0; }
    f->pid = proc_self();
    return f;
}

static void pd_close(void *ctx)
{
    struct pfile *f = ctx;
    if (!f) return;
    if (f == dmn) dmn = 0;                 /* its end is the supervisor's to see */
    kmfree(f);
}

static ssize_t pd_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    struct pfile *f = ctx;
    char b[128 + QN * (QL + 4)];
    if (!f || f != dmn) {                  /* anyone else: the status, then the end */
        int len = status(b, sizeof b);
        if (off >= (uint64_t)len) return 0;
        size_t r = (size_t)len - (size_t)off < n ? (size_t)len - (size_t)off : n;
        memcpy(buf, b + off, r);
        return (ssize_t)r;
    }
    if (!evn && !(flags & O_NONBLOCK)) {
        int r = proc_block(&dq, 1000);
        if (r == -EINTR) return -EINTR;
    }
    int len = status(b, sizeof b);
    kspin_lock(&lk);
    int k = 0;
    while (k < evn && len + QL + 5 < (int)n && len + QL + 5 < (int)sizeof b) {
        len += ksnprintf(b + len, sizeof b - (size_t)len, "ev %s\n", evq[k]);
        k++;
    }
    memmove(evq[0], evq[k], sizeof evq[0] * (size_t)(evn - k));
    evn -= k;
    kspin_unlock(&lk);
    size_t r = (size_t)len < n ? (size_t)len : n;
    memcpy(buf, b, r);
    return (ssize_t)r;
}

static void publish(const char *t, size_t n)
{
    kspin_lock(&lk);
    if (n > PP_CAP - 1) n = PP_CAP - 1;
    memcpy(pp_text, t, n);
    pp_text[n] = 0;
    pp_len = (int)n;
    if (pp_over[0]) {                      /* a plan written meanwhile shows until the daemon took it */
        size_t k = strlen(pp_over);
        if ((!strncmp(pp_text, "plan ", 5) && !strncmp(pp_text + 5, pp_over, k) && pp_text[5 + k] == '\n') ||
            clock_ms() - pp_over_ms > 5000)
            pp_over[0] = 0;
    }
    kspin_unlock(&lk);
}

static int cmd(struct pfile *f, const char *c, const char *rest, size_t rlen)
{
    if (!strcmp(c, "beat")) {
        if (dmn && dmn != f) return -EBUSY;
        if (!dmn) {
            dmn = f;
            f->daemon = 1;
            klog(KLOG_INFO, "power: pid %d is the power daemon", f->pid);
        }
        last_beat = clock_ms();
        beat_seen = 1;
        if (lost) { lost = 0; klog(KLOG_NOTICE, "power: daemon back"); }
        return 0;
    }
    if (!strncmp(c, "bright ", 7)) {
        int p = (int)kstrtol(c + 7, 0, 10);
        if (p < 1 || p > 100) return -EINVAL;
        dimmed = 0;
        return backlight_set(p);
    }
    if (!strncmp(c, "dim ", 4)) {
        char *e;
        int p = (int)kstrtol(c + 4, &e, 10), lvl = (int)kstrtol(e, 0, 10);
        if (p < 1 || p > 100 || lvl < 1 || lvl > 2) return -EINVAL;
        int b = backlight_get();
        if (b < 0) return -ENODEV;
        if (!dimmed) bl_saved = b;
        dimmed = lvl;
        backlight_set(p);
        return 0;
    }
    if (!strncmp(c, "log ", 4)) { klog(KLOG_INFO, "power: %s", c + 4); return 0; }
    if (!strcmp(c, "pub powerplan")) { publish(rest, rlen); return 1; }
    if (!strncmp(c, "faketemp ", 9)) {
        return thermal_fake((int)kstrtol(c + 9, 0, 10));
    }
    return -EINVAL;
}

static ssize_t pd_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct pfile *f = ctx;
    const char *s = buf;
    size_t i = 0;
    while (i < n) {
        char c[160];
        size_t k = 0;
        while (i < n && s[i] != '\n') { if (k < sizeof c - 1) c[k++] = s[i]; i++; }
        if (i < n) i++;
        c[k] = 0;
        if (!k) continue;
        int r = cmd(f, c, s + i, n - i);
        if (r < 0) return r;
        if (r == 1) break;                 /* it took the rest */
    }
    return (ssize_t)n;
}

static const struct vfs_node_ops pd_ops = {
    .read = pd_read, .write = pd_write, .close = pd_close, .open_priv = pd_open,
};

/* ------------------------------------------------------------ /proc/powerplan */
static ssize_t pp_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char b[PP_CAP + 32];
    int len = 0;
    kspin_lock(&lk);
    const char *t = pp_text, *nl = strchr(pp_text, '\n');
    if (pp_over[0] || !pp_len) {
        len = ksnprintf(b, sizeof b, "plan %s\n", pp_over[0] ? pp_over : "balanced");
        if (pp_len && nl) t = nl + 1;
        else t = "";
    }
    int k = (int)strlen(t);
    if (k > (int)sizeof b - len - 1) k = (int)sizeof b - len - 1;
    memcpy(b + len, t, (size_t)k);
    len += k;
    kspin_unlock(&lk);
    if (off >= (uint64_t)len) return 0;
    size_t r = (size_t)len - (size_t)off < n ? (size_t)len - (size_t)off : n;
    memcpy(buf, b + off, r);
    return (ssize_t)r;
}

static ssize_t pp_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    const char *s = buf;
    char w[16], ev[24], key[24];
    size_t i = 0;
    while (i < n && i < sizeof w - 1 && s[i] != '\n' && s[i] != ' ' && s[i] != '\r' && s[i]) { w[i] = s[i]; i++; }
    w[i] = 0;
    if (!i) return -EINVAL;
    ksnprintf(key, sizeof key, "\ndesc.%s ", w);
    kspin_lock(&lk);
    int known = !pp_len || strstr(pp_text, key) != 0;
    if (known) { memcpy(pp_over, w, i + 1); pp_over_ms = clock_ms(); }
    kspin_unlock(&lk);
    if (!known) return -EINVAL;            /* the published plans are the ones there are */
    ksnprintf(ev, sizeof ev, "plan %s", w);
    powerd_post(ev);
    return (ssize_t)n;
}

static const struct vfs_node_ops pp_ops = { .read = pp_read, .write = pp_write };

/* ------------------------------------------------------------ the daemon's beat */
static int pd_poll(void *arg)
{
    (void)arg;
    static uint64_t last;
    uint64_t now = clock_ms();
    if (now - last < 250) return 0;
    last = now;
    if (beat_seen && !lost && now - last_beat > BEAT_MS) {
        lost = 1;
        klog(KLOG_WARN, "power: daemon lost (no beat for 10 s): firmware defaults");
        fanguard_restore("the power daemon stopped", 0);
        undim("no power daemon");
        svc_kill(sv, "no beat for 10 s");
    }
    return 0;
}

/* from fanguard_tick (mod_kloop's first pass, after the VFS and input are up) */
void powerd_init(void)
{
    static const struct svc_def d = {
        "dv-power", "power", POWERD_DAEMON, "/var/lib/dvpkg/previous/pkg-power/files/usr/bin/dv-power",
        "--daemon", "pkg-power", "the plans wait, the failsafe runs", "power.daemon", "/dev/applog", 1 };
    last_in = clock_ms();
    vfs_synth_node(POWERD_DEV, S_IFCHR | 0600, (10u << 8) | 212, &pd_ops, 0);
    vfs_synth_node("/proc/powerplan", S_IFREG | 0644, 0, &pp_ops, 0);
    input_add_filter(on_input, 0);
    kloop_add("powerd", pd_poll, 0);
    sv = svc_add(&d);
}
