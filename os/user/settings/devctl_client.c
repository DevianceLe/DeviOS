/* devctl_client.c -- the kernel calls dv-settings (settings.c and
 * kernel/netpanel.c) makes, for the ring-3 program: each reads or writes
 * /proc/devctl (kernel/addons/linux/devctl.c), which calls the kernel's own function. */
#include "klib.h"
#include "vfs.h"
#include "net.h"
#include "debug.h"
#include "clock.h"
#include "dvsys.h"
#include "buildnum.h"                   /* Build 289.1 */

struct module;
void clock_reload(void);

static int dc_cmd(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int dc_cmd(const char *fmt, ...)
{
    char b[160];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || n >= (int)sizeof b) return -E2BIG;
    int fd = dv_open("/proc/devctl", 01 | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, b, (size_t)n);
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}
/* the value of "KEY ..." in /proc/devctl (the rest of its line), 0 when missing */
static char dc_buf[4096];
static const char *dc_text(void)
{
    int fd = dv_open("/proc/devctl", DV_O_CLOEXEC, 0);
    long n = 0, r;
    if (fd >= 0) {
        while (n < (long)sizeof dc_buf - 1 && (r = dv_read(fd, dc_buf + n, sizeof dc_buf - 1 - (size_t)n)) > 0) n += r;
        dv_close(fd);
    }
    dc_buf[n] = 0;
    return dc_buf;
}
static const char *dc_get(const char *key)
{
    const char *t = dc_text();
    size_t l = strlen(key);
    for (const char *s = t; *s; ) {
        if (!strncmp(s, key, l) && s[l] == ' ') return s + l + 1;
        s = strchr(s, '\n');
        if (!s) break;
        s++;
    }
    return 0;
}
static long dc_int(const char *key, long dflt)
{
    const char *v = dc_get(key);
    return v ? kstrtol(v, 0, 10) : dflt;
}

int backlight_get(void) { return (int)dc_int("backlight", -1); }
int backlight_set(int percent) { return dc_cmd("backlight %d", percent); }
int clock_choose_timezone(const char *tz)
{
    int r = dc_cmd("tz %s", tz);
    clock_reload();
    return r;
}
void clock_set_hour12(int on) { dc_cmd("hour12 %d", on != 0); clock_reload(); }
int input_set_layout(const char *name) { return dc_cmd("layout %s", name); }
void input_set_repeat(uint32_t delay_ms, uint32_t rate_hz) { dc_cmd("repeat %u %u", (unsigned)delay_ms, (unsigned)rate_hz); }
/* the repeat the kernel has (settings.c starts from it) */
void devctl_repeat(uint32_t *delay_ms, uint32_t *rate_hz)
{
    const char *v = dc_get("repeat");
    if (!v) return;
    char *e;
    long d = kstrtol(v, &e, 10), r = kstrtol(e, 0, 10);
    if (d > 0) *delay_ms = (uint32_t)d;
    if (r > 0) *rate_hz = (uint32_t)r;
}
int taskbar_sensors_shown(void) { return (int)dc_int("sensors", 0); }
void taskbar_set_sensors_shown(int on) { dc_cmd("sensors %d", on != 0); }
int wm_stats_shown(void) { return (int)dc_int("stats", 0); }
void wm_stats_set_shown(int on) { dc_cmd("stats %d", on != 0); }
/* "Programs in /bin": the kernel's own (/bin) and the packages' (/usr/bin) */
int proc_prog_count(void)
{
    int n = (int)dc_int("progs", 0), err = 0;
    vfs_file *d = vfs_open("/usr/bin", O_RDONLY | O_DIRECTORY, 0, &err);
    struct vfs_dirent de;
    if (d) {
        while (vfs_readdir(d, &de) > 0) if (de.name[0] != '.') n++;
        vfs_close(d);
    }
    return n;
}
const char *debug_build_label(void)
{
    static char b[64];
    char x[24];
    if (debug_build_number() > 0) ksnprintf(b, sizeof b, "DeviOS Build %s", build_num(x, sizeof x, debug_build_number(), debug_build_point()));
    else ksnprintf(b, sizeof b, "DeviOS build %s", debug_build_id());
    return b;
}
/* the Wi-Fi driver: mod_find only says whether it is loaded */
struct module *mod_find(const char *name)
{
    (void)name;                                         /* netpanel asks for ath10k only */
    return dc_int("wifi-module", 0) ? (struct module *)1 : 0;
}
int mod_load(const char *name, struct module **out, char *msg, int cap)
{
    int r = dc_cmd("modload %s", name);
    if (out) *out = r ? 0 : (struct module *)1;
    if (r && msg && cap > 0) ksnprintf(msg, (size_t)cap, "%s", kstrerror(r));
    return r;
}
int net_format_ip(uint32_t ip, char *buf, size_t cap)
{
    return ksnprintf(buf, cap, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
}
/* "if NAME DRIVER LINK MBPS CONFIGURED ADDR NETMASK GW DNS0 DNS1" lines */
int net_if_info(int idx, struct net_ifinfo *out)
{
    const char *t = dc_text();
    int k = 0;
    for (const char *s = t; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : 0) {
        if (strncmp(s, "if ", 3)) continue;
        if (k++ != idx) continue;
        memset(out, 0, sizeof *out);
        char *p = (char *)s + 3;
        char *e = strchr(p, ' ');
        if (!e) return -ENODEV;
        ksnprintf(out->name, sizeof out->name, "%.*s", (int)(e - p), p);
        p = e + 1;
        e = strchr(p, ' ');
        if (!e) return -ENODEV;
        if (!(e - p == 1 && *p == '-')) ksnprintf(out->driver, sizeof out->driver, "%.*s", (int)(e - p), p);
        p = e + 1;
        unsigned long v[8];
        for (int i = 0; i < 8; i++) { v[i] = kstrtoul(p, &p, 10); if (*p == ' ') p++; }
        out->link_up = (uint8_t)v[0];
        out->mbps = (uint16_t)v[1];
        out->configured = (uint8_t)v[2];
        out->addr = (uint32_t)v[3];
        out->netmask = (uint32_t)v[4];
        out->gateway = (uint32_t)v[5];
        out->dns[0] = (uint32_t)v[6];
        out->dns[1] = (uint32_t)v[7];
        return 0;
    }
    return -ENODEV;
}

/* the calls libdvsys has not */
int net_parse_ip(const char *s, uint32_t *ip)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int n = 0, x = 0;
        for (; *s >= '0' && *s <= '9' && n < 3; s++, n++) x = x * 10 + (*s - '0');
        if (!n || x > 255 || (i < 3 && *s++ != '.')) return -EINVAL;
        v = v << 8 | (uint32_t)x;
    }
    if (*s) return -EINVAL;
    *ip = v;
    return 0;
}
int vfs_statfs(const char *path, struct vfs_statfs *o)
{
    uint64_t b[24];
    memset(b, 0, sizeof b);
    long r = dv_syscall(137, (long)path, (long)b, 0, 0, 0, 0);       /* Linux' statfs: type, bsize, blocks, bfree, bavail, files, ffree */
    if (r < 0) return (int)r;
    memset(o, 0, sizeof *o);
    o->bsize = b[1]; o->blocks = b[2]; o->bfree = b[3]; o->bavail = b[4]; o->files = b[5]; o->ffree = b[6];
    return 0;
}
int vfs_mounts(struct vfs_mountinfo *out, int max)                   /* /proc/mounts: "source target type options 0 0" */
{
    char *d = 0;
    size_t len = 0;
    int n = 0;
    if (vfs_read_all("/proc/mounts", (void **)&d, &len, 65536)) return 0;
    for (char *l = d; l && *l && n < max; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        char w[3][128];
        const char *s = l;
        for (int k = 0; k < 3; k++) {
            size_t i = 0;
            while (*s && *s != ' ' && *s != '\n') { if (i < sizeof w[0] - 1) w[k][i++] = *s; s++; }
            w[k][i] = 0;
            if (*s == ' ') s++;
        }
        if (!w[1][0]) continue;
        memset(&out[n], 0, sizeof out[n]);
        strlcpy(out[n].source, w[0], sizeof out[n].source);
        strlcpy(out[n].target, w[1], sizeof out[n].target);
        strlcpy(out[n].fstype, w[2], sizeof out[n].fstype);
        if (!strncmp(s, "ro", 2) && (s[2] == ' ' || s[2] == ',' || s[2] == '\n' || !s[2])) out[n].flags |= VFS_MNT_RDONLY;    /* storage: the options' ro */
        n++;
    }
    kmfree(d);
    return n;
}
