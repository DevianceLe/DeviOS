/* Terminal, shell, commands and Settings need from the kernel, as /proc text
 * files.  The apps themselves are user/term (dvsh, dv-term) and user/settings
 * (dv-settings); this file is their kernel side.
 *
 *  /proc/devctl  read: one "key value..." line each for the system settings
 *                (backlight, tz, hour12, layout, repeat, sensors, stats,
 *                wifi-module, progs) and one "if ..." line per network
 *                interface (Settings > Network).  write: one command per
 *                write, the same keys plus time, loglevel, dmesg-clear,
 *                modload, mount, umount, sync, launch and open; -EINVAL for
 *                anything else.
 *  /proc/kmsg    the kernel log as "LEVEL MS TEXT" lines (dmesg), a snapshot
 *                taken when the file is opened.
 *  /proc/procs   every process as "pid ppid pgid state ring3 start_ms cpu_ms
 *                rss_kb tty name<TAB>cmdline" (ps).
 *
 * Also the two kernel calls that open Settings (settings_launch: the
 * taskbar, dv-shell, the GPU self-test) and the boot-time key repeat that
 * Settings saved (devctl_init, from apps_init). */
#include "r3apps.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "input.h"
#include "vga.h"
#include "net.h"
#include "module.h"
#include "ui.h"
#include "blk.h"

void taskbar_set_sensors_shown(int on);
int  taskbar_sensors_shown(void);
void wm_stats_set_shown(int on);
int  wm_stats_shown(void);
int  apps_open_path(const char *path);

static uint32_t dc_delay = 500, dc_rate = 25;
static char dc_layout[16] = "us";

/* ------------------------------------------------------------ the text */
static int dc_text(char *b, size_t cap)
{
    int o = 0;
#define PUT(...) do { if ((size_t)o < cap) o += ksnprintf(b + o, cap - (size_t)o, __VA_ARGS__); } while (0)
    PUT("backlight %d\n", backlight_get());
    PUT("tz %s\n", clock_timezone());
    PUT("hour12 %d\n", clock_hour12());
    PUT("layout %s\n", dc_layout);
    PUT("repeat %u %u\n", (unsigned)dc_delay, (unsigned)dc_rate);
    PUT("sensors %d\n", taskbar_sensors_shown());
    PUT("stats %d\n", wm_stats_shown());
    PUT("wifi-module %d\n", mod_find("ath10k") != 0);
    PUT("progs %d\n", proc_prog_count());
    struct net_ifinfo ni;
    for (int i = 0; i < NET_IF_MAX && !net_if_info(i, &ni); i++)
        PUT("if %s %s %u %u %u %u %u %u %u %u\n", ni.name, ni.driver[0] ? ni.driver : "-", ni.link_up, ni.mbps,
            ni.configured, (unsigned)ni.addr, (unsigned)ni.netmask, (unsigned)ni.gateway, (unsigned)ni.dns[0],
            (unsigned)ni.dns[1]);
#undef PUT
    return o;
}

/* ------------------------------------------------------------ commands */
struct dc_launch { int open; char id[64]; char arg[VFS_PATH_MAX]; };
static void dc_launch_cb(void *a)
{
    struct dc_launch *l = a;
    if (l->open) apps_open_path(l->arg);
    else ui_app_launch(l->id, l->arg[0] ? l->arg : 0);
    kmfree(l);
}
static void dc_save_input(void)
{
    char b[96];
    int n = ksnprintf(b, sizeof b, "repeat_delay=%u\nrepeat_rate=%u\n", (unsigned)dc_delay, (unsigned)dc_rate);
    vfs_mkdir("/etc/devios", 0755);
    vfs_write_all("/etc/devios/input.conf", b, (size_t)n);
}
static int dc_cmd(char *c)
{
    char *v = strchr(c, ' ');
    if (v) *v++ = 0; else v = c + strlen(c);
    long n = kstrtol(v, 0, 10);
    if (!strcmp(c, "backlight")) return backlight_set((int)KCLAMP(n, 0, 100));
    if (!strcmp(c, "tz")) return clock_choose_timezone(v);
    if (!strcmp(c, "hour12")) { clock_set_hour12(n != 0); return 0; }
    if (!strcmp(c, "layout")) { int e = input_set_layout(v); if (!e) strlcpy(dc_layout, v, sizeof dc_layout); return e; }
    if (!strcmp(c, "repeat")) {
        char *r = strchr(v, ' ');
        dc_delay = (uint32_t)KCLAMP(n, 150, 1000);
        dc_rate = r ? (uint32_t)KCLAMP(kstrtol(r + 1, 0, 10), 2, 40) : dc_rate;
        input_set_repeat(dc_delay, dc_rate);
        dc_save_input();
        return 0;
    }
    if (!strcmp(c, "sensors")) { taskbar_set_sensors_shown(n != 0); return 0; }
    if (!strcmp(c, "stats")) { wm_stats_set_shown(n != 0); return 0; }
    if (!strcmp(c, "time")) return clock_set_time((int64_t)kstrtoll(v, 0, 10), 0);
    if (!strcmp(c, "loglevel")) { klog_set_console_level((int)n); return 0; }
    if (!strcmp(c, "dmesg-clear")) { dmesg_clear(); return 0; }
    if (!strcmp(c, "modload")) {
        char msg[160];
        struct module *m;
        if (!*v || strchr(v, '/')) return -EINVAL;
        if (mod_find(v)) return 0;
        int e = mod_load(v, &m, msg, sizeof msg);
        if (e) klog(KLOG_WARN, "devctl: modload %s: %s", v, msg);
        return e;
    }
    if (!strcmp(c, "sync")) return vfs_sync();
    if (!strcmp(c, "umount")) return vfs_umount(v);
    if (!strcmp(c, "mount")) {                          /* "mount SOURCE TARGET TYPE ro|rw" */
        char *w[4] = { v, 0, 0, 0 };
        for (int i = 1; i < 4; i++) { w[i] = w[i - 1] ? strchr(w[i - 1], ' ') : 0; if (w[i]) *w[i]++ = 0; }
        if (!w[1] || !w[2] || !w[3]) return -EINVAL;
        int ro = !strcmp(w[3], "ro");
        /* refused: -EROFS, and the command mounts it read-only */
        blk_dev *bd = !ro && !strncmp(w[0], "/dev/", 5) ? blk_find(w[0]) : 0;
        if (bd && blk_allow_write(bd, "mount")) return -EROFS;
        return vfs_mount(w[0], w[1], w[2], ro ? VFS_MNT_RDONLY : 0);
    }
    if (!strcmp(c, "launch") || !strcmp(c, "open")) {   /* the apps run on task 0: hand it over */
        struct dc_launch *l = kzalloc(sizeof *l);
        if (!l) return -ENOMEM;
        l->open = c[0] == 'o';
        if (l->open) strlcpy(l->arg, v, sizeof l->arg);
        else {
            char *a = strchr(v, ' ');
            if (a) *a++ = 0;
            strlcpy(l->id, v, sizeof l->id);
            if (a) strlcpy(l->arg, a, sizeof l->arg);
        }
        if (l->open ? !l->arg[0] : !l->id[0]) { kmfree(l); return -EINVAL; }
        ktimer_start(0, dc_launch_cb, l);
        return 0;
    }
    return -EINVAL;
}

static ssize_t dc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char *t = kmalloc(4096);
    if (!t) return -ENOMEM;
    int l = dc_text(t, 4096);
    if (l > 4095) l = 4095;
    ssize_t r = 0;
    if (off < (uint64_t)l) {
        r = (ssize_t)((size_t)l - (size_t)off < n ? (size_t)l - (size_t)off : n);
        memcpy(buf, t + off, (size_t)r);
    }
    kmfree(t);
    return r;
}
static ssize_t dc_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    char c[VFS_PATH_MAX + 80];
    if (n >= sizeof c) return -E2BIG;
    memcpy(c, buf, n);
    c[n] = 0;
    while (n && (c[n - 1] == '\n' || c[n - 1] == ' ')) c[--n] = 0;
    int e = dc_cmd(c);
    return e < 0 ? e : (ssize_t)n;
}
static const struct vfs_node_ops dc_ops = { .read = dc_read, .write = dc_write };

/* ------------------------------------------------------- snapshots */
struct snap { char *b; size_t n; };
static ssize_t snap_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    struct snap *s = ctx;
    if (off >= s->n) return 0;
    if (n > s->n - off) n = s->n - (size_t)off;
    memcpy(buf, s->b + off, n);
    return (ssize_t)n;
}
static void snap_close(void *ctx)
{
    struct snap *s = ctx;
    if (!s) return;
    kmfree(s->b);
    kmfree(s);
}
static struct snap *snap_new(size_t cap, int *err)
{
    struct snap *s = kzalloc(sizeof *s);
    if (s) s->b = kmalloc(cap);
    if (!s || !s->b) { if (s) kmfree(s); *err = -ENOMEM; return 0; }
    return s;
}
static void *kmsg_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    size_t cap = 512 * 1024;
    struct snap *s = snap_new(cap, err);
    if (!s) return 0;
    char text[1024];
    struct klog_rec rec;
    uint32_t cur = 0;
    while (dmesg_read(&cur, &rec, text, sizeof text) > 0 && s->n + 1100 < cap)
        s->n += (size_t)ksnprintf(s->b + s->n, cap - s->n, "%u %u %s\n", rec.level, rec.ts_ms, text);
    return s;
}
static void *procs_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct proc_info *v = kmalloc(sizeof *v * 256);
    struct snap *s = v ? snap_new(256 * 240, err) : 0;
    if (!v || !s) { kmfree(v); *err = -ENOMEM; return 0; }
    int n = proc_list(v, 256);
    for (int i = 0; i < n; i++) {
        struct proc_info *p = &v[i];
        for (char *q = p->name; *q; q++) if (*q == ' ' || *q == '\t' || *q == '\n') *q = '_';
        for (char *q = p->cmdline; *q; q++) if (*q == '\t' || *q == '\n') *q = ' ';
        s->n += (size_t)ksnprintf(s->b + s->n, 256 * 240 - s->n, "%d %d %d %c %d %llu %llu %u %s %s\t%s\n",
                                  p->pid, p->ppid, p->pgid, p->state ? p->state : 'R', p->ring3,
                                  (unsigned long long)p->start_ms, (unsigned long long)p->cpu_ms, p->rss_kb,
                                  p->tty[0] ? p->tty : "?", p->name[0] ? p->name : "?", p->cmdline);
    }
    kmfree(v);
    return s;
}
static const struct vfs_node_ops kmsg_ops = { .read = snap_read, .close = snap_close, .open_priv = kmsg_open };
static const struct vfs_node_ops procs_ops = { .read = snap_read, .close = snap_close, .open_priv = procs_open };

/* ------------------------------------------------------------ Settings */
void settings_launch(const char *page)
{
    ui_app_launch("settings", page);
}

void devctl_init(void)
{
    vfs_synth_node("/proc/devctl", S_IFREG | 0666, 0, &dc_ops, 0);
    vfs_synth_node("/proc/kmsg", S_IFREG | 0444, 0, &kmsg_ops, 0);
    vfs_synth_node("/proc/procs", S_IFREG | 0444, 0, &procs_ops, 0);
    /* the key repeat an earlier Settings saved */
    char *b;
    size_t n;
    if (vfs_read_all("/etc/devios/input.conf", (void **)&b, &n, 1024) == 0) {
        const char *p = strstr(b, "repeat_delay="), *q = strstr(b, "repeat_rate=");
        if (p) dc_delay = (uint32_t)kstrtoul(p + 13, 0, 10);
        if (q) dc_rate = (uint32_t)kstrtoul(q + 12, 0, 10);
        dc_delay = KCLAMP(dc_delay, 150u, 1000u);
        dc_rate = KCLAMP(dc_rate, 2u, 40u);
        input_set_repeat(dc_delay, dc_rate);
        kmfree(b);
    }
    klog(KLOG_INFO, "devctl: /proc/devctl, /proc/kmsg, /proc/procs");
}
