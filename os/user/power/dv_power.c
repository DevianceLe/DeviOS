/* dv_power.c -- dv-power, power management's policy in
 * ring 3 (package pkg-power).  The kernel keeps the mechanism and a thermal
 * failsafe (kernel/addons/power/powerd.c, the powerplan and sensors modules); this
 * program decides:
 *   - the three plans, Power saver, Balanced (the default) and Performance,
 *     kept in /etc/devios/power.conf (plan=, chosen=1 once the owner picked
 *     one, brightness.<plan>=);
 *   - each CPU's P-state (the powerplan module's /proc/cpupstate): saver the
 *     slowest without boost, performance P0 with boost, balanced per CPU from
 *     its load (P0 when busy 40% of the time, the slowest under 15%);
 *   - the fan mode (the sensors module's /proc/sensors "level ..."): auto
 *     (the BIOS's), quiet (off below 55 C, on again from 60, else low), normal
 *     (low; high from 75, back below 70), max, and manual with its level
 *     (sensors.conf fanlvl=; off and low lifted to low from 60 C, to high
 *     from 70 C); any of them runs at max from 90 C (`sensors hot N` lowers
 *     it for a test), back 10 degrees lower, and without a temperature
 *     reading the BIOS runs the fans (fanpolicy.h).  Which modes and levels a
 *     machine offers is the module's (@fanmodes, @fanlevels).
 *     The user's mode (sensors.conf fan=) wins over a plan's;
 *   - the screen: each plan's brightness (one the owner sets while on a plan
 *     becomes the plan's), the idle dim to 30% and the screen-off time (the
 *     core lifts both on any input);
 *   - /proc/powerplan's text ("plan <id>", "desc.<id> <text>", "now <text>").
 * It runs as `dv-power --daemon`, started and restarted by the kernel; it
 * beats every second, and when the beat stops for 10 s the kernel goes back
 * to the firmware's defaults.
 *
 * Also the `powerplan [saver|balanced|performance]` command (this program
 * as /usr/bin/powerplan).  Log lines go through /dev/dvpower ("power: ..."). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"
#include "powerd.h"
#include "fanpolicy.h"

#define CONF      "/etc/devios/power.conf"
#define SCONF     "/etc/devios/sensors.conf"
#define SENSORS   "/proc/sensors"
#define PSTATE    "/proc/cpupstate"
#define PLANFILE  "/proc/powerplan"
#define TEMP      "/sys/class/hwmon/hwmon0/temp1_input"
#define NCPU      64

enum { PL_SAVER, PL_BALANCED, PL_PERF, PL_N };
enum { CPU_LOW, CPU_DEMAND, CPU_HIGH };
struct plan {
    const char *id, *name, *fan;
    int bright, dim_s, off_s, cpu;
};
static const struct plan plans[PL_N] = {
    { "saver",       "Power saver", "quiet",   40,  60, 180, CPU_LOW },
    { "balanced",    "Balanced",    "auto",    70, 120, 300, CPU_DEMAND },
    { "performance", "Performance", "normal", 100,   0, 900, CPU_HIGH },
};
static const char *const mode_nm[5] = { "auto", "quiet", "normal", "max", "manual" };
static const char *const lvl_nm[3] = { "off", "low", "high" };

static int dfd = -1;
static int cur = -1, want = PL_BALANCED, chosen, bright[PL_N] = { 40, 70, 100 };
/* the kernel's status */
static long idle_ms;
static int bl = -1, bl_saved = -1, dim, therm, temp_mc = -1;
/* the CPU (/proc/cpupstate) */
static int npst, pst_mhz[8], has_cpb, fw_off, has_eff, nthr;
static int ncpu, c_id[NCPU], c_load[NCPU], c_mhz[NCPU], c_pst[NCPU], c_req[NCPU];
/* the fans */
static int has_fan, fan_mode, user_fan, fan_lvl = -1, hot, hot_mc = 90000, man_lvl = 1, lift;
/* the screen */
static int bl_done, last_set = -1, bl_sync;

static void out(int fd, const char *fmt, ...)
{
    char b[1024];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) dv_write(fd, b, (size_t)n);
}

static void plog(const char *fmt, ...)
{
    char b[300];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = ksnprintf(b, sizeof b, "log ");
    n += kvsnprintf(b + n, sizeof b - (size_t)n, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    b[n++] = '\n';
    if (dfd >= 0) dv_write(dfd, b, (size_t)n);
}

static int file_write(const char *path, const char *s)
{
    int fd = dv_open(path, DV_O_WRONLY, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, s, strlen(s));
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}

static char *file_read(const char *path, size_t max)
{
    char *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, (void **)&d, &n, max) < 0 || !d) return 0;
    return d;                              /* vfs_read_all ends it with a 0 */
}

static long num(const char **s)
{
    char *e;
    while (**s == ' ') (*s)++;
    long v = kstrtol(*s, &e, 10);
    *s = e;
    return v;
}

/* ------------------------------------------------------------ plans */
static int plan_of(const char *s)
{
    if (!s) return -1;
    char w[16];
    int i = 0;
    while (s[i] && s[i] != '\n' && s[i] != ' ' && s[i] != '\r' && i < 15) { w[i] = s[i]; i++; }
    w[i] = 0;
    for (int p = 0; p < PL_N; p++) if (!strcmp(w, plans[p].id)) return p;
    if (!strcmp(w, "powersaver") || !strcmp(w, "power-saver") || !strcmp(w, "save") || !strcmp(w, "low")) return PL_SAVER;
    if (!strcmp(w, "default") || !strcmp(w, "normal")) return PL_BALANCED;
    if (!strcmp(w, "perf") || !strcmp(w, "high") || !strcmp(w, "max")) return PL_PERF;
    return -1;
}

/* how long until the screen dims and goes off, in seconds, 0 never: each plan's, or what Settings > Display put into
 * power.conf ("dim.<plan>=", "off.<plan>=").  Read again when the file is another one (Settings renames a new one in). */
static int dim_s[PL_N], off_s[PL_N];
static uint64_t conf_ino, conf_mt;
static void read_dims(void)
{
    char *b = file_read(CONF, 4096);
    for (int i = 0; i < PL_N; i++) {
        dim_s[i] = plans[i].dim_s;
        off_s[i] = plans[i].off_s;
        for (int k = 0; b && k < 2; k++) {
            char key[32];
            ksnprintf(key, sizeof key, "\n%s.%s=", k ? "off" : "dim", plans[i].id);
            const char *v = strstr(b, key);
            long x = v ? kstrtol(v + strlen(key), 0, 10) : -1;
            if (x == 0 || (x >= 30 && x <= 86400)) *(k ? &off_s[i] : &dim_s[i]) = (int)x;
        }
    }
    kmfree(b);
}
static int dims_changed(void)              /* 1: power.conf is a new file, its times are read */
{
    struct vfs_stat st;
    if (vfs_stat(CONF, &st) || ((uint64_t)st.ino == conf_ino && (uint64_t)st.mtime == conf_mt)) return 0;
    conf_ino = (uint64_t)st.ino;
    conf_mt = (uint64_t)st.mtime;
    read_dims();
    return 1;
}

static void save_conf(void)
{
    char b[512];
    read_dims();                           /* what Settings wrote a moment ago stays */
    int n = ksnprintf(b, sizeof b, "# DeviOS power plan: Settings > Power, or the powerplan command\nplan=%s\n",
                      plans[want].id);
    if (chosen) n += ksnprintf(b + n, sizeof b - (size_t)n, "chosen=1\n");
    for (int i = 0; i < PL_N; i++)
        n += ksnprintf(b + n, sizeof b - (size_t)n, "brightness.%s=%d\ndim.%s=%d\noff.%s=%d\n", plans[i].id, bright[i],
                       plans[i].id, dim_s[i], plans[i].id, off_s[i]);
    vfs_mkdir_p("/etc/devios", 0755);
    int r = vfs_write_all(CONF, b, (size_t)n);
    if (r) plog("could not write " CONF ": %s", kstrerror(r));
}

static void read_conf(void)
{
    char *b = file_read(CONF, 4096);
    if (!b) return;
    const char *s = strstr(b, "plan=");
    int p = s ? plan_of(s + 5) : -1;
    if (p >= 0 && strstr(b, "chosen=1")) { want = p; chosen = 1; }
    for (int i = 0; i < PL_N; i++) {
        char k[32];
        ksnprintf(k, sizeof k, "brightness.%s=", plans[i].id);
        const char *v = strstr(b, k);
        if (v) {
            int x = (int)kstrtol(v + strlen(k), 0, 10);
            if (x >= 5 && x <= 100) bright[i] = x;
        }
    }
    kmfree(b);
}

/* ------------------------------------------------------------ the kernel's figures */
static void read_status(const char *b)
{
    const char *s;
    if ((s = strstr(b, "idle "))) { s += 5; idle_ms = num(&s); }
    if ((s = strstr(b, "bl "))) { s += 3; bl = (int)num(&s); bl_saved = (int)num(&s); dim = (int)num(&s); }
    if ((s = strstr(b, "thermal "))) { s += 8; therm = (int)num(&s); temp_mc = (int)num(&s); }
}

static void read_cpu(void)
{
    char *b = file_read(PSTATE, 8192);
    npst = 0;
    ncpu = 0;
    if (!b) return;
    const char *s = b;
    if (!strncmp(s, "pstates ", 8)) {
        s += 8;
        npst = (int)num(&s);
        if (npst > 8) npst = 8;
        for (int i = 0; i < npst; i++) pst_mhz[i] = (int)num(&s);
    }
    if ((s = strstr(b, "\nboost "))) {
        s += 7;
        has_cpb = (int)num(&s);
        fw_off = (int)num(&s);
        const char *e = strstr(s, "eff "), *t = strstr(s, "threads ");
        if (e) { e += 4; has_eff = (int)num(&e); }
        if (t) { t += 8; nthr = (int)num(&t); }
    }
    for (s = strstr(b, "\ncpu "); s && ncpu < NCPU; s = strstr(s, "\ncpu ")) {
        s += 5;
        c_id[ncpu] = (int)num(&s);
        c_load[ncpu] = (int)num(&s);
        c_mhz[ncpu] = (int)num(&s);
        c_pst[ncpu] = (int)num(&s);
        c_req[ncpu] = (int)num(&s);
        ncpu++;
    }
    kmfree(b);
}

static int sensors_line1(char *b, size_t cap)
{
    char *d = file_read(SENSORS, 4096);
    b[0] = 0;
    has_fan = 0;
    if (!d) return 0;
    has_fan = strstr(d, "\n@fan ") != 0;
    char *e = strchr(d, '\n');
    if (e) *e = 0;
    ksnprintf(b, cap, "%s", d);
    kmfree(d);
    return (int)strlen(b);
}

/* ------------------------------------------------------------ the CPU */
static void cpu_pass(void)
{
    read_cpu();
    if (!npst || cur < 0) return;
    char b[64 * 12 + 64];
    int n = 0, low = npst - 1, mode = plans[cur].cpu;
    if (therm) return;                     /* the kernel's failsafe holds the CPUs */
    if (mode == CPU_HIGH || (mode == CPU_DEMAND && !has_eff) || mode == CPU_LOW)
        n += ksnprintf(b + n, sizeof b - (size_t)n, "req all %d\n", mode == CPU_LOW ? low : 0);
    else
        for (int i = 0; i < ncpu; i++) {
            int p = c_req[i];
            if (c_load[i] >= 400) p = 0;                 /* busy 40% of the time */
            else if (c_load[i] < 150) p = low;
            n += ksnprintf(b + n, sizeof b - (size_t)n, "req %d %d\n", c_id[i], p);
        }
    n += ksnprintf(b + n, sizeof b - (size_t)n, "boost %d\n", mode != CPU_LOW);
    int fd = dv_open(PSTATE, DV_O_WRONLY, 0);
    if (fd >= 0) { dv_write(fd, b, (size_t)n); dv_close(fd); }
}

/* ------------------------------------------------------------ the fans */
static int read_temp(void)
{
    char *d = file_read(TEMP, 64);
    if (!d) return -1;
    int t = d[0] >= '0' && d[0] <= '9' ? (int)kstrtol(d, 0, 10) : -1;
    kmfree(d);
    return t;
}

static void fan_pass(void)
{
    char l1[64];
    sensors_line1(l1, sizeof l1);
    if (!has_fan) return;
    int t = fan_mode ? read_temp() : -1, was_hot = hot, was_lift = lift;
    int lvl = fan_policy(fan_mode, man_lvl, fan_lvl, t, hot_mc, &hot, &lift);
    if (hot != was_hot && t >= 0) {
        if (hot) plog("%d C: fans at max until below %d C", t / 1000, hot_mc / 1000 - 10);
        else plog("%d C: fans back to %s", t / 1000, mode_nm[fan_mode]);
    }
    if (lift != was_lift && t >= 0) plog("%d C: manual %s %s", t / 1000, lvl_nm[man_lvl],
                                         lift ? (lift == 2 ? "lifted to high until below 60 C" : "lifted to low until below 50 C") : "again");
    if (fan_mode && t < 0 && fan_lvl >= 0) plog("no CPU temperature reading: the BIOS runs the fans");
    fan_lvl = lvl;
    char c[48];
    ksnprintf(c, sizeof c, "level %s %s %d %s\n", lvl >= 0 ? lvl_nm[lvl] : "bios", mode_nm[fan_mode], hot, fan_mode == 4 ? lvl_nm[man_lvl] : "-");
    file_write(SENSORS, c);
}

static void sconf_save(void)
{
    char show[8] = "show=1", b[48];
    char *d = file_read(SCONF, 256);
    if (d) {
        const char *s = strstr(d, "show=");
        if (s) show[5] = s[5];
        kmfree(d);
    }
    int k = ksnprintf(b, sizeof b, "%s\nfan=%s\nfanlvl=%s\n", show, mode_nm[fan_mode], lvl_nm[man_lvl]);
    vfs_mkdir_p("/etc/devios", 0755);
    vfs_write_all(SCONF, b, (size_t)k);
}

static void sconf_load(void)
{
    char *d = file_read(SCONF, 256);
    if (!d) return;
    const char *s = strstr(d, "fan="), *q = strstr(d, "fanlvl=");
    if (s)
        for (int i = 1; i < 5; i++)
            if (!strncmp(s + 4, mode_nm[i], strlen(mode_nm[i]))) fan_mode = i;
    if (q)
        for (int i = 0; i < 3; i++)
            if (!strncmp(q + 7, lvl_nm[i], strlen(lvl_nm[i]))) man_lvl = i;
    user_fan = fan_mode != 0;
    kmfree(d);
    if (fan_mode) plog("fan mode %s%s%s (sensors.conf); nothing set before a temperature reading", mode_nm[fan_mode],
                       fan_mode == 4 ? " " : "", fan_mode == 4 ? lvl_nm[man_lvl] : "");
}

/* a mode the user chose (kept in
 * sensors.conf) wins over a power plan's; choosing auto hands it back */
static void fan_set(const char *mode, int persist)
{
    int m = -1;
    for (int i = 0; i < 5; i++) if (!strcmp(mode, mode_nm[i])) m = i;
    if (m < 0) return;
    if (!persist && user_fan) {
        if (m != fan_mode) plog("fan mode %s kept (the user's choice); the power plan's %s is not applied", mode_nm[fan_mode], mode_nm[m]);
        return;
    }
    if (persist) user_fan = m != 0;
    int was = fan_mode;
    fan_mode = m;
    if (persist) sconf_save();
    if (was != m || persist) plog("fan mode %s%s%s%s", mode_nm[m], m == 4 ? " " : "", m == 4 ? lvl_nm[man_lvl] : "", persist ? "" : " (a power plan's, not kept)");
    fan_pass();
}

/* ------------------------------------------------------------ the screen */
static void bl_set(int pct)
{
    out(dfd, "bright %d\n", pct);
    bl_sync = 1;                           /* the next status gives what it became */
}

static void screen_pass(void)
{
    if (bl < 0 || cur < 0) return;
    if (bl_sync) { bl_sync = 0; last_set = dim ? bl_saved : bl; return; }
    if (!bl_done) {                        /* the backlight came (amdgpu loads after us) */
        bl_done = 1;
        bl_set(bright[cur]);
        return;
    }
    if (!dim && last_set >= 0 && bl != last_set) {   /* the owner moved it: the plan keeps it */
        bright[cur] = bl;
        last_set = bl;
        save_conf();
        plog("%s brightness %d%%", plans[cur].id, bl);
    }
    int off_t = off_s[cur], dim_t = dim_s[cur];
    if (off_t && idle_ms >= (long)off_t * 1000 && dim < 2) {
        out(dfd, "dim 1 2\n");
        dim = 2;
        plog("screen off after %d s", off_t);
    } else if (dim_t && idle_ms >= (long)dim_t * 1000 && !dim) {
        int d = bl * 30 / 100;
        out(dfd, "dim %d 1\n", d < 1 ? 1 : d);
        dim = 1;
        plog("screen dim after %d s", dim_t);
    }
}

/* ------------------------------------------------------------ /proc/powerplan */
static int mins(char *b, size_t cap, int s)
{
    return s % 60 ? ksnprintf(b, cap, "%d s", s) : ksnprintf(b, cap, "%d min", s / 60);
}

/* what plan p changes on this machine, in one line */
static int desc(int p, char *b, size_t cap)
{
    const struct plan *pl = &plans[p];
    char t1[16], t2[16];
    int n = 0;
    b[0] = 0;
    if (npst) {
        int boost = has_cpb && !fw_off;
        if (pl->cpu == CPU_LOW)
            n += ksnprintf(b + n, cap - (size_t)n, "CPU up to %d MHz, no boost", pst_mhz[npst - 1]);
        else if (pl->cpu == CPU_HIGH || !has_eff || npst < 2)
            n += ksnprintf(b + n, cap - (size_t)n, "CPU at %d MHz%s, always", pst_mhz[0], boost ? " and boost" : "");
        else
            n += ksnprintf(b + n, cap - (size_t)n, "CPU %d-%d MHz%s as needed", pst_mhz[npst - 1], pst_mhz[0],
                           boost ? " and boost" : "");
    }
    if (has_fan) n += ksnprintf(b + n, cap - (size_t)n, "%sfan %s", n ? "; " : "", pl->fan);
    if (bl >= 0) {
        mins(t1, sizeof t1, dim_s[p]);
        mins(t2, sizeof t2, off_s[p]);
        n += ksnprintf(b + n, cap - (size_t)n, "%sbrightness %d%%", n ? "; " : "", bright[p]);
        if (dim_s[p]) n += ksnprintf(b + n, cap - (size_t)n, ", dim after %s", t1);
        if (off_s[p]) n += ksnprintf(b + n, cap - (size_t)n, ", screen off after %s", t2);
    }
    if (!n) n = ksnprintf(b, cap, "nothing to change on this machine");
    return n;
}

static int now_text(char *b, size_t cap)
{
    int n = 0;
    uint64_t wsum = 0, lsum = 0;
    b[0] = 0;
    for (int i = 0; i < ncpu; i++) {
        lsum += (uint64_t)c_load[i];
        wsum += (uint64_t)c_load[i] * (uint64_t)c_mhz[i];
    }
    int busy = ncpu ? (int)(lsum / (uint64_t)ncpu) : 0, mhz = lsum ? (int)(wsum / lsum) : 0;
    if (has_eff && mhz) n += ksnprintf(b + n, cap - (size_t)n, "CPU %d MHz, %d%% busy", mhz, (busy + 5) / 10);
    char l1[64];
    if (sensors_line1(l1, sizeof l1)) n += ksnprintf(b + n, cap - (size_t)n, "%s%s", n ? "; " : "", l1);
    return n;
}

static void publish(void)
{
    char b[1200];
    int n = ksnprintf(b, sizeof b, "pub powerplan\nplan %s\n", plans[want].id);
    for (int p = 0; p < PL_N; p++) {
        n += ksnprintf(b + n, sizeof b - (size_t)n, "desc.%s ", plans[p].id);
        n += desc(p, b + n, sizeof b - (size_t)n);
        n += ksnprintf(b + n, sizeof b - (size_t)n, "\nscreen.%s %d %d\n", plans[p].id, dim_s[p], off_s[p]);
    }
    n += ksnprintf(b + n, sizeof b - (size_t)n, "now ");
    n += now_text(b + n, sizeof b - (size_t)n);
    n += ksnprintf(b + n, sizeof b - (size_t)n, "\n");
    dv_write(dfd, b, (size_t)n);
}

static void apply(const char *why)
{
    int changed = cur != want;
    cur = want;
    const struct plan *p = &plans[cur];
    cpu_pass();
    char l1[64];
    sensors_line1(l1, sizeof l1);
    if (has_fan) fan_set(p->fan, 0);
    if (bl >= 0) { bl_done = 1; bl_set(bright[cur]); }
    char d[200];
    desc(cur, d, sizeof d);
    plog("plan %s (%s)%s", p->id, d, why);
    if (changed) save_conf();
    publish();
}

static void on_event(const char *e)
{
    if (!strncmp(e, "plan ", 5)) {
        int p = plan_of(e + 5);
        if (p < 0) return;
        want = p;
        if (!chosen) chosen = 1;
        if (p == cur) save_conf();         /* the same plan, now picked: kept */
    } else if (!strncmp(e, "fan ", 4)) {
        char m[12];
        int k = 0;
        for (e += 4; *e && *e != ' ' && k < 11; e++) m[k++] = *e;
        m[k] = 0;
        fan_set(m, !strcmp(e, " keep"));
    } else if (!strncmp(e, "fanlvl ", 7)) {
        for (int i = 0; i < 3; i++)
            if (!strcmp(e + 7, lvl_nm[i])) { man_lvl = i; fan_set("manual", 1); }
    } else if (!strncmp(e, "hot ", 4)) {
        int c = (int)kstrtol(e + 4, 0, 10);
        if (c >= 50 && c <= 90) {
            hot_mc = c * 1000;
            plog("over-temperature at %d C for this boot (a test)", c);
            fan_pass();
        }
    }
}

/* a read of /dev/dvpower: the status, then the events */
static void take(const char *b)
{
    read_status(b);
    for (const char *e = strstr(b, "\nev "); e; e = strstr(e + 1, "\nev ")) {
        char ev[48];
        int k = 0;
        for (const char *s = e + 4; *s && *s != '\n' && k < 47; s++) ev[k++] = *s;
        ev[k] = 0;
        on_event(ev);
    }
}

static int daemon_main(void)
{
    dfd = dv_open(POWERD_DEV, 2, 0);       /* O_RDWR */
    if (dfd < 0) { out(2, "dv-power: %s: %s\n", POWERD_DEV, kstrerror(dfd)); return 1; }
    long r = dv_write(dfd, "beat\n", 5);
    if (r < 0) { out(2, "dv-power: another power daemon runs (%s)\n", kstrerror((int)r)); return 1; }
    char b[2048];
    read_conf();
    read_dims();
    sconf_load();
    long n = dv_read(dfd, b, sizeof b - 1);  /* the status, and what was asked while no daemon ran */
    if (n > 0) { b[n] = 0; take(b); }
    plog("daemon up (pid %d)", dv_getpid());
    apply(chosen ? " (power.conf or asked)" : "");
    uint64_t next_cpu = 0, next_fan = 0, next_pub = 0;
    for (;;) {
        n = dv_read(dfd, b, sizeof b - 1);  /* up to 1 s, or at once with an event */
        if (n < 0 && n != -4 && n != -11) { out(2, "dv-power: %s: %s\n", POWERD_DEV, kstrerror((int)n)); return 1; }
        if (n > 0) { b[n] = 0; take(b); }
        if (want != cur) { apply(" from /proc/powerplan"); next_pub = 0; }
        uint64_t now = clock_ms();
        if (now >= next_cpu) { next_cpu = now + 1000; cpu_pass(); if (dims_changed()) next_pub = 0; }
        if (now >= next_fan) { next_fan = now + 2000; fan_pass(); }
        screen_pass();
        if (now >= next_pub) { next_pub = now + 2000; publish(); }
        dv_write(dfd, "beat\n", 5);
    }
}

/* ------------------------------------------------------------ the powerplan command */
static const char *line_val(const char *t, const char *key, char *out_, size_t cap)
{
    char k[32];
    ksnprintf(k, sizeof k, "\n%s ", key);
    const char *s = strstr(t, k);
    out_[0] = 0;
    if (!s) return 0;
    s += strlen(k);
    size_t i = 0;
    while (s[i] && s[i] != '\n' && i < cap - 1) { out_[i] = s[i]; i++; }
    out_[i] = 0;
    return out_;
}

static int powerplan_main(int argc, char **argv)
{
    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        out(1, "Usage: powerplan [saver|balanced|performance]\n"
               "Without a plan: show the plan, what each plan changes on this machine and the\n"
               "CPU's clock now.  With one: switch to it and keep it in /etc/devios/power.conf.\n"
               "Power saver: the slowest CPU P-state without boost, a quiet fan, a dim screen.\n"
               "Balanced: the CPU's speed follows its load.  Performance: full speed always.\n"
               "Also Settings > Power, the taskbar's plan button and /proc/powerplan.\n"
               "The power daemon dv-power applies the plans.\n");
        return 0;
    }
    if (argc > 1) {
        int p = plan_of(argv[1]);
        if (p < 0) { out(2, "powerplan: no plan \"%s\" (saver, balanced, performance)\n", argv[1]); return 2; }
        int r = file_write(PLANFILE, plans[p].id);
        if (r) { out(2, "powerplan: %s: %s\n", PLANFILE, kstrerror(r)); return 1; }
        /* the kernel shows the new plan at once; the daemon applies it within a second */
    }
    char *t = file_read(PLANFILE, 4096);
    if (!t) { out(2, "powerplan: %s is missing\n", PLANFILE); return 1; }
    char id[16] = "", b[256];
    int k = 0;
    if (!strncmp(t, "plan ", 5)) for (const char *s = t + 5; *s && *s != '\n' && k < 15; s++) id[k++] = *s;
    id[k] = 0;
    int c = plan_of(id);
    out(1, "Power plan: %s\n", c >= 0 ? plans[c].name : id);
    int any = 0;
    for (int p = 0; p < PL_N; p++) {
        char key[24];
        ksnprintf(key, sizeof key, "desc.%s", plans[p].id);
        if (!line_val(t, key, b, sizeof b)) continue;
        any = 1;
        out(1, "%c %-12s  %s\n", p == c ? '*' : ' ', plans[p].name, b);
    }
    if (!any) out(1, "(the power daemon dv-power has not described the plans yet: is it running?)\n");
    read_cpu();
    if (npst || has_eff) {
        char w[64];
        int n = 0;
        w[0] = 0;
        for (int i = 0; i < npst; i++) n += ksnprintf(w + n, sizeof w - (size_t)n, "%s%d", i ? "/" : "", pst_mhz[i]);
        out(1, "CPU: %s%s%s, boost %s, APERF/MPERF %s\n", npst ? "AMD P-states " : "no P-states", w, npst ? " MHz" : "",
            has_cpb ? "yes" : "no", has_eff ? "yes" : "no");
    } else
        out(1, "CPU: no P-state control or clock counters here\n");
    if (line_val(t, "now", b, sizeof b) && b[0]) out(1, "Now: %s\n", b);
    if (has_eff && ncpu) {
        out(1, "Per CPU:");
        for (int i = 0; i < ncpu; i++) {
            out(1, " %d %d", c_id[i], c_mhz[i]);
            if (npst) out(1, " P%d", c_pst[i]);
            out(1, " %d%%%s", (c_load[i] + 5) / 10, i + 1 < ncpu ? "," : "");
        }
        out(1, "\n");
    }
    kmfree(t);
    return 0;
}

int main(int argc, char **argv)
{
    const char *a0 = argc > 0 ? argv[0] : "dv-power", *s = strrchr(a0, '/');
    if (s) a0 = s + 1;
    if (!strcmp(a0, "powerplan")) return powerplan_main(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--daemon")) return daemon_main();
    if (argc > 1 && !strcmp(argv[1], "powerplan")) return powerplan_main(argc - 1, argv + 1);
    out(2, "usage: dv-power --daemon (the kernel starts it) | dv-power powerplan [PLAN]\n");
    return 2;
}
