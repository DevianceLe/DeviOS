// SPDX-License-Identifier: GPL-2.0-or-later
/* Follows Linux's k10temp (Copyright (c) 2009 Clemens Ladisch, 2020 Guenter Roeck) and dell-smm-hwmon (Copyright (C) 2001 Massimo Dal
 * Zotto, 2011 Jean Delvare, 2013 - 2014 Guenter Roeck, 2014 - 2015 Pali Rohar). */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* sensors.c -- the module "sensors": CPU temperature and fan speeds.
 *
 * CPU: AMD Zen (families 17h, 19h, 1Ah).  Tctl is read from SMN 0x59800
 * through the host bridge's index/data pair (config 0x60/0x64), as Linux's
 * k10temp does:
 *   - 0.125 degree steps from bit 21;
 *   - minus 49 degrees when the -49 range bits are set;
 *   - Tdie = Tctl minus the Ryzen offset, for the few desktop parts that have one.
 *
 * Fans: Dell's SMM interface, as Linux's dell-smm-hwmon does.  An SMI on
 * port 0xB2, issued from CPU 0.
 *   - Tried only on a Dell (a PCI function with subsystem vendor 0x1028)
 *     that answers the DIAG/DELL signature.
 *   - Speeds are raw x30 unless the nominal speed shows the BIOS reports
 *     real rpm.
 *   - Dell's own temperature sensors are listed too.  Without a Zen part,
 *     its CPU sensor gives the CPU figure.
 * The ACPI EC fallback is not here: where a fan's rpm sits in EC memory is
 * in the DSDT, and the OS has no AML interpreter yet.
 *
 * Every 2 s, a poller on CPU 0.  What it publishes:
 *   - /sys/class/hwmon/hwmon0/{name, temp1_label, temp1_input, fanN_input},
 *     in Linux's units (m degC, rpm);
 *   - /proc/sensors: line 1 is the taskbar's short text ("54°C · 2400 rpm"),
 *     then a line per sensor (the tooltip);
 *   - the command `sensors`.
 * It binds the host bridge (00:00.0) of any vendor.  When it finds no
 * sensor it binds nothing and leaves no files, and the taskbar shows nothing.
 * sensors.smm=0 on the command line: no SMI at all.
 *
 * Fan control (Dell SMM, as dell-smm-hwmon: "set fan" 0x01A3, levels off /
 * low / high per fan).  The fan MODES (auto, quiet, normal, max), their
 * temperatures and sensors.conf are the power daemon dv-power's
 * (user/power/): it writes "level off|low|high|bios MODE
 * HOT" to /proc/sensors every 2 s, and this module sets that level.  "fan
 * MODE" (kept) and "plan MODE" (a power plan's) written to /proc/sensors, the
 * export sensors_fan_mode_set and `sensors fan MODE` become events for the
 * daemon (powerd_post).  Safety, every 2 s, with no daemon needed:
 *   - the core's thermal failsafe (thermal_sample, powerd.c) gets every
 *     reading; while it throttles the fans run at max whatever the mode;
 *   - no level from the daemon for 10 s, or a temperature or fan that stops
 *     reading twice: the fans go back to the BIOS;
 *   - nothing is taken from the BIOS before the core's guard (fanguard.c,
 *     the core patch r10) is there: it gives them back on shutdown, restart,
 *     panic, or when this watch stops for 10 s.
 * When the BIOS keeps setting the level back, the model's "disable BIOS fan
 * control" call (0x34A3, else 0x30A3) is tried once; its pair (0x35A3 /
 * 0x31A3) gives control back on auto, unload and the guard's cases.
 *
 * Lights (Dell's SMBIOS calling interface through SMM, as dell-laptop): the
 * keyboard backlight (class 4, select 11): its levels and its timeout, when
 * the model has one.  The command `lights`.
 * Log: "sensors: cpu <what>", "sensors: fans <n> (Dell SMM, x<mult>)",
 * "sensors: none here". */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "proc.h"
#include "modcmd.h"
#include "clock.h"

#define DEG "\xC2\xB0"                     /* the degree sign, UTF-8 */
#define DOT "\xC2\xB7"

static const struct pci_dev *hb;
static int zen, zen_off;                  /* Tctl readable; the Ryzen offset (m degC) */
static int dell, fan_mult = 30, nfan, fan_idx[3], ndt;
static int dt_idx[4], dt_type[4];          /* Dell temperature sensors */
static int t_ctl = -1, fan_rpm[3], dt_val[4];
static uint64_t next_ms;
static char cpu_what[96];
static struct module *self_m;

/* fan control */
static const char *const mode_nm[4] = { "auto", "quiet", "normal", "max" };
static const char *const lvl_nm[3] = { "off", "low", "high" };
static int fan_lvl = -1, bad, overrides, bios_tried, fg_warned;
/* the daemon's last word: the level (-1 the BIOS's), its mode's name, its over-temperature flag; the core's throttle */
static int lv_want = -1, lv_hot, th_on;
static char lv_mode[12] = "auto";
static uint64_t lv_t;
#define LEASE_MS 10000
static uint32_t bios_on;                  /* the call that gives control back after the disabling one; 0 none */
static uint64_t ovr_t0;

/* lights */
static uint16_t da_port;
static uint8_t da_code;
static volatile struct dbuf { uint16_t cls, sel; uint32_t in[4], out[4]; } __attribute__((packed)) *dbuf;
static int kbd, kbd_levels, kbd_units, kbd_modes, kbd_pend, kbd_pl = -1, kbd_pt = -1;   /* a change asked on another CPU */
static uint32_t kbd_s1, kbd_s2;

static const char *find(const char *h, const char *n)    /* strstr (not a module export) */
{
    size_t k = strlen(n);
    for (; *h; h++) if (!strncmp(h, n, k)) return h;
    return 0;
}

/* ------------------------------------------------------------ AMD Zen */
static void cpuid4(uint32_t leaf, uint32_t r[4])
{
    uint32_t a = leaf, b = 0, c = 0, d = 0;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    r[0] = a; r[1] = b; r[2] = c; r[3] = d;
}

static uint32_t smn_read(uint32_t addr)
{
    pci_write32(hb, 0x60, addr);
    return pci_read32(hb, 0x64);
}

static int zen_tctl(void)                 /* m degC */
{
    uint32_t v = smn_read(0x00059800);
    int t = (int)(v >> 21) * 125;
    if ((v & (1u << 19)) || (v & (3u << 16)) == (3u << 16)) t -= 49000;
    return t;
}

static void zen_probe(void)
{
    uint32_t r[4], brand[13];
    cpuid4(0, r);
    if (r[1] != 0x68747541) return;                       /* "AuthenticAMD" */
    cpuid4(1, r);
    int fam = (int)(r[0] >> 8 & 15);
    if (fam == 15) fam += (int)(r[0] >> 20 & 255);
    if (fam != 0x17 && fam != 0x19 && fam != 0x1A) return;
    if (hb->vendor != 0x1022) return;
    for (int i = 0; i < 3; i++) cpuid4(0x80000002u + (uint32_t)i, brand + i * 4);
    brand[12] = 0;
    const char *b = (const char *)brand;
    while (*b == ' ') b++;
    for (int i = 47; i >= 0 && (((char *)brand)[i] == ' ' || !((char *)brand)[i]); i--) ((char *)brand)[i] = 0;
    static const struct { const char *part; int off; } offs[] = {   /* k10temp's table */
        { "AMD Ryzen 5 1600X", 20000 }, { "AMD Ryzen 7 1700X", 20000 }, { "AMD Ryzen 7 1800X", 20000 },
        { "AMD Ryzen 7 2700X", 10000 }, { "AMD Ryzen Threadripper 19", 27000 }, { "AMD Ryzen Threadripper 29", 27000 },
    };
    for (size_t i = 0; i < sizeof offs / sizeof offs[0]; i++)
        if (fam == 0x17 && !strncmp(b, offs[i].part, strlen(offs[i].part))) zen_off = offs[i].off;
    int t = zen_tctl();
    if (t < -20000 || t > 125000) { klog(KLOG_WARN, "sensors: Tctl reads %d m" DEG "C, not used", t); return; }
    zen = 1;
    ksnprintf(cpu_what, sizeof cpu_what, "%s (family %xh) Tctl", b, (unsigned)fam);
}

/* ------------------------------------------------------------ Dell SMM */
static int smm(uint32_t cmd, uint32_t arg, uint32_t *ax, uint32_t *dx)
{
    uint32_t a = cmd, b = arg, c = 0, d = 0, s = 0, di = 0;
    __asm__ volatile ("outb %%al, $0xb2\n\toutb %%al, $0x84"
                      : "+a"(a), "+b"(b), "+c"(c), "+d"(d), "+S"(s), "+D"(di) :: "memory");
    if ((a & 0xFFFF) == 0xFFFF || a == cmd) return -1;
    if (ax) *ax = a;
    if (dx) *dx = d;
    return 0;
}

static void dell_probe(void)
{
    if (kcmdline_has("sensors.smm=0")) return;
    int is_dell = 0;
    for (int i = 0; i < pci_count() && !is_dell; i++) is_dell = pci_get(i)->subsys_vendor == 0x1028;
    if (!is_dell || smp_cpu_index() != 0) return;
    uint32_t a = 0, d = 0;
    if ((smm(0xFEA3, 0, &a, &d) || a != 0x44494147 || d != 0x44454C4C) &&
        (smm(0xFFA3, 0, &a, &d) || a != 0x44494147 || d != 0x44454C4C)) {
        klog(KLOG_INFO, "sensors: a Dell, but its SMM gives no signature");
        return;
    }
    dell = 1;
    for (int f = 0; f < 3; f++) {
        uint32_t v;
        if (smm(0x00A3, (uint32_t)f, &v, 0)) continue;     /* fan status: no such fan */
        fan_idx[nfan++] = f;
        if (!smm(0x04A3, (uint32_t)f | 2u << 8, &v, 0) && (v & 0xFFFF) * 30 > 30000) fan_mult = 1;   /* nominal rpm */
    }
    for (int s = 0; s < 10 && ndt < 4; s++) {
        uint32_t ty, v;
        if (smm(0x11A3, (uint32_t)s, &ty, 0) || smm(0x10A3, (uint32_t)s, &v, 0)) continue;
        if ((v & 0xFF) == 0 || (v & 0xFF) > 127) continue;
        dt_idx[ndt] = s;
        dt_type[ndt++] = (int)(ty & 0xFF);
    }
    klog(KLOG_INFO, "sensors: fans %d (Dell SMM, x%d), Dell temperature sensors %d", nfan, fan_mult, ndt);
}

static const char *dt_name(int t)
{
    static const char *const n[] = { "CPU", "GPU", "SODIMM", "Other", "Ambient", "Other" };
    return t >= 0 && t < 6 ? n[t] : "Other";
}

/* ------------------------------------------------------------ the readings */
static void sample(void)
{
    if (zen) {
        t_ctl = zen_tctl();
        if (t_ctl < -20000 || t_ctl > 125000) t_ctl = -1;   /* not a reading */
    }
    if (dell && smp_cpu_index() == 0) {
        for (int i = 0; i < nfan; i++) {
            uint32_t v;
            fan_rpm[i] = smm(0x02A3, (uint32_t)fan_idx[i], &v, 0) ? -1 : (int)(v & 0xFFFF) * fan_mult;
        }
        for (int i = 0; i < ndt; i++) {
            uint32_t v;
            dt_val[i] = smm(0x10A3, (uint32_t)dt_idx[i], &v, 0) || (v & 0xFF) > 127 ? -1 : (int)(v & 0xFF) * 1000;
        }
    }
}

static int cpu_mc(void)                   /* the CPU figure, m degC; -1 none */
{
    if (zen) return t_ctl < 0 ? -1 : t_ctl - zen_off;
    for (int i = 0; i < ndt; i++) if (dt_type[i] == 0 && dt_val[i] >= 0) return dt_val[i];
    return -1;
}

/* ------------------------------------------------------------ fan control */
typedef void (*beat_fn)(uint32_t, uint32_t);
typedef void (*post_fn)(const char *);
typedef int (*therm_fn)(int);

static beat_fn fg_beat(void) { return (beat_fn)(uintptr_t)mod_symbol("fanguard_beat"); }

static int fan_state(int f)
{
    uint32_t v;
    return smm(0x00A3, (uint32_t)f, &v, 0) ? -1 : (int)(v & 0xFF);
}

static void give_back(const char *why)
{
    if (fan_lvl < 0 && !bios_on) return;
    if (bios_on) smm(bios_on, 0, 0, 0);
    bios_on = 0;
    fan_lvl = -1;
    beat_fn b = fg_beat();
    if (b) b(0, 0);
    klog(KLOG_INFO, "sensors: fans back to the BIOS (%s)", why);
}

/* every 2 s on CPU 0, after sample() */
static void fan_control(void)
{
    if (!dell || !nfan || smp_cpu_index() != 0) return;
    if (lv_want >= 0 && clock_ms() - lv_t > LEASE_MS) {
        lv_want = -1;
        lv_hot = 0;
        ksnprintf(lv_mode, sizeof lv_mode, "auto");
        klog(KLOG_WARN, "sensors: no fan level from the power daemon for 10 s");
    }
    int want = th_on ? 2 : lv_want;
    if (want < 0) { give_back(lv_t ? "auto" : "no power daemon"); return; }
    beat_fn b = fg_beat();
    if (!b) {
        if (!fg_warned++) klog(KLOG_WARN, "sensors: fan level %s waits for the core's fan guard (core patch r10)", lvl_nm[want]);
        return;
    }
    int t = cpu_mc(), ok = t >= 0;
    for (int i = 0; i < nfan; i++) ok &= fan_rpm[i] >= 0;
    if (!ok) {
        if (++bad >= 2) give_back("the sensors stopped reading");
        return;
    }
    bad = 0;
    uint32_t mask = 0;
    for (int i = 0; i < nfan; i++) mask |= 1u << fan_idx[i];
    b(bios_on, mask);                     /* the guard first: armed before the fans are ours */
    uint64_t now = clock_ms();
    if (now - ovr_t0 > 30000) { ovr_t0 = now; overrides = 0; }
    for (int i = 0; i < nfan; i++) {
        int cur = fan_state(fan_idx[i]);
        if (cur == want) continue;
        if (fan_lvl == want && cur >= 0) overrides++;          /* the BIOS set it back */
        uint32_t v;
        smm(0x01A3, (uint32_t)fan_idx[i] | (uint32_t)want << 8, &v, 0);
    }
    if (want != fan_lvl)
        klog(KLOG_INFO, "sensors: fans %s (mode %s%s, %d" DEG "C)", lvl_nm[want], lv_mode,
             th_on ? ", thermal failsafe" : lv_hot ? ", over temperature" : "", t / 1000);
    fan_lvl = want;
    if (overrides >= 3 && !bios_on && !bios_tried) {
        static const uint32_t pair[2][2] = { { 0x34A3, 0x35A3 }, { 0x30A3, 0x31A3 } };
        bios_tried = 1;
        for (int i = 0; i < 2 && !bios_on; i++)
            if (!smm(pair[i][0], 0, 0, 0)) bios_on = pair[i][1];
        if (bios_on) b(bios_on, mask);
        klog(KLOG_INFO, "sensors: the BIOS keeps setting the fans back; %s", bios_on
             ? "its fan control is off while a manual mode runs" : "this model has no call to stop it, so the level is set again every 2 s");
    }
}

static int mode_of(const char *mode)
{
    for (int i = 0; i < 4; i++) if (!strcmp(mode, mode_nm[i])) return i;
    return -1;
}

/* a fan mode for the daemon: persist 1 the user's (kept in sensors.conf), 0 a power plan's */
int sensors_fan_mode_set(const char *mode, int persist)
{
    int m = mode_of(mode);
    if (m < 0) return -EINVAL;
    if (m && (!dell || !nfan)) return -ENODEV;
    post_fn post = (post_fn)(uintptr_t)mod_symbol("powerd_post");
    if (!post) return -ENOSYS;
    char ev[24];
    ksnprintf(ev, sizeof ev, "fan %s %s", mode_nm[m], persist ? "keep" : "plan");
    post(ev);
    return 0;
}
MOD_EXPORT(sensors_fan_mode_set)

/* the daemon: "level off|low|high|bios MODE HOT" */
static int level_set(const char *c)
{
    int l = -2;
    for (int i = 0; i < 3; i++) if (!strncmp(c, lvl_nm[i], strlen(lvl_nm[i])) && c[strlen(lvl_nm[i])] == ' ') l = i;
    if (!strncmp(c, "bios ", 5)) l = -1;
    if (l == -2 || (l >= 0 && (!dell || !nfan))) return l == -2 ? -EINVAL : -ENODEV;
    const char *m = strchr(c, ' ') + 1;
    char nm[12];
    size_t k = 0;
    while (m[k] && m[k] != ' ' && k < sizeof nm - 1) { nm[k] = m[k]; k++; }
    nm[k] = 0;
    if (mode_of(nm) < 0) return -EINVAL;
    int was = lv_want;
    lv_want = l;
    lv_hot = m[k] == ' ' && m[k + 1] == '1';
    lv_t = clock_ms();
    if (strcmp(lv_mode, nm)) klog(KLOG_INFO, "sensors: fan mode %s (the power daemon)", nm);
    ksnprintf(lv_mode, sizeof lv_mode, "%s", nm);
    if (was != l) {
        if (smp_cpu_index() == 0) fan_control();
        else next_ms = 0;
    }
    return 0;
}

/* ------------------------------------------------------------ lights: Dell's SMBIOS calls */
static int da_find(void)
{
    const uint8_t *tab = 0;
    uint32_t len = 0;
    for (uintptr_t a = 0xF0000; a < 0x100000 && !tab; a += 16) {
        const uint8_t *p = (const uint8_t *)a;
        if (!memcmp(p, "_SM3_", 5)) { tab = (const uint8_t *)(uintptr_t)*(const uint64_t *)(p + 0x10); len = *(const uint32_t *)(p + 0x0C); }
        else if (!memcmp(p, "_SM_", 4) && !memcmp(p + 0x10, "_DMI_", 5)) {
            tab = (const uint8_t *)(uintptr_t)*(const uint32_t *)(p + 0x18);
            len = *(const uint16_t *)(p + 0x16);
        }
    }
    if (!tab || (uintptr_t)tab >= 0x100000000ull || !len || len > 0x100000) return -ENOENT;
    for (const uint8_t *p = tab, *end = tab + len; p + 4 <= end; ) {
        if (p[0] == 127 || p[1] < 4) break;
        if (p[0] == 0xDA && p[1] >= 7) {
            da_port = *(const uint16_t *)(p + 4);
            da_code = p[6];
            return da_port ? 0 : -ENOENT;
        }
        const uint8_t *q = p + p[1];
        while (q + 1 < end && (q[0] || q[1])) q++;
        p = q + 2;
    }
    return -ENOENT;
}

static int dcall(uint32_t in0, uint32_t in1, uint32_t in2)
{
    if (!da_port || !dbuf || smp_cpu_index() != 0) return -ENODEV;
    memset((void *)dbuf, 0, sizeof *dbuf);
    dbuf->cls = 4;                        /* the keyboard backlight: class 4, select 11 */
    dbuf->sel = 11;
    dbuf->in[0] = in0;
    dbuf->in[1] = in1;
    dbuf->in[2] = in2;
    uint32_t a = da_code, b = (uint32_t)(uintptr_t)dbuf, c = 0x42534931u, d = da_port;
    __asm__ volatile ("outb %%al, %%dx\n\tinb %%dx, %%al" : "+a"(a), "+b"(b), "+c"(c), "+d"(d) :: "memory");
    return (int)dbuf->out[0];
}

static int kbd_read(void)
{
    if (dcall(1, 0, 0)) return -EIO;
    kbd_s1 = dbuf->out[1];
    kbd_s2 = dbuf->out[2];
    return 0;
}

/* the levels are 0 (off) to kbd_levels, as dell-laptop's; a keyboard without levels is off / on */
static int kbd_max(void) { return kbd_levels ? kbd_levels : 1; }

static int kbd_level(void)
{
    if (kbd_levels) return (int)(kbd_s2 >> 16 & 0xFF);
    return (kbd_s1 & 0xFFFF) && !(kbd_s1 & 1);           /* mode bit 0: off */
}

static const int kbd_mul[4] = { 1, 60, 3600, 86400 };   /* the timeout's units: s, min, h, days */

static int kbd_timeout_s(void) { return (int)(kbd_s1 >> 24 & 0x3F) * kbd_mul[kbd_s1 >> 30 & 3]; }

static void kbd_probe(void)
{
    int is_dell = 0;
    for (int i = 0; i < pci_count() && !is_dell; i++) is_dell = pci_get(i)->subsys_vendor == 0x1028;
    if (!is_dell || kcmdline_has("sensors.smm=0") || da_find()) return;
    dbuf = mod_dma_alloc(self_m, 64, 16);
    int r = dcall(0, 0, 0);
    if (r) {
        klog(KLOG_INFO, "lights: no backlit keyboard (the BIOS answers %d to the keyboard light call, port %#x)", r, da_port);
        return;
    }
    kbd_modes = (int)(dbuf->out[1] & 0xFFFF);
    kbd_levels = (int)(dbuf->out[2] >> 16 & 0xFF);
    kbd_units = (int)(dbuf->out[2] >> 8 & 0xFF);
    if (kbd_read()) { klog(KLOG_INFO, "lights: the keyboard light gives no state"); return; }
    kbd = 1;
    klog(KLOG_INFO, "lights: keyboard light: modes %#x (now %#x), levels 0-%d, now %d, timeout %d s%s", (unsigned)kbd_modes, (unsigned)(kbd_s1 & 0xFFFF),
         kbd_max(), kbd_level(), kbd_timeout_s(), kbd_units ? "" : " (fixed)");
}

/* level -1 / timeout -1: unchanged.  The timeout in seconds, in the smallest unit the BIOS takes
 * that holds it (6 bits).  The mode as dell-laptop sets it: off for level 0; from off to a level,
 * the "on with a timeout" mode (bit 4) when the model has it, else plain on (bit 1). */
static int kbd_set(int level, int tmo)
{
    if (!kbd) return -ENODEV;
    if (smp_cpu_index() != 0) {          /* the SMI is CPU 0's: the poller does it */
        if (level >= 0) kbd_pl = level;
        if (tmo >= 0) kbd_pt = tmo;
        kbd_pend = 1;
        next_ms = 0;
        return 0;
    }
    if (kbd_read()) return -ENODEV;
    uint32_t s1 = kbd_s1, s2 = kbd_s2 & ~0xFF00u;          /* bits 8-15 of the state: the light sensor's reading */
    if (level >= 0) {
        if (level > kbd_max()) level = kbd_max();
        if (kbd_levels) s2 = (s2 & ~(0xFFu << 16)) | (uint32_t)level << 16;
        uint32_t mode = s1 & 0xFFFF;
        if (!level) mode = 1;
        else if (!mode || (mode & 1)) mode = kbd_modes & 0x10 ? 0x10 : 2;
        s1 = (s1 & ~0xFFFFu) | mode;
    }
    if (tmo >= 0) {
        if (!kbd_units) return -EINVAL;  /* a fixed timeout */
        int u = -1;
        for (int i = 0; i < 4 && u < 0; i++)
            if ((kbd_units >> i & 1) && tmo / kbd_mul[i] <= 63 && (tmo % kbd_mul[i] == 0 || i == 3)) u = i;
        for (int i = 3; i >= 0 && u < 0; i--) if (kbd_units >> i & 1) u = i;
        uint32_t v = (uint32_t)(tmo / kbd_mul[u]);
        if (v > 63) v = 63;
        s1 = (s1 & 0x00FFFFFFu) | v << 24 | (uint32_t)u << 30;
    }
    int r = dcall(2, s1, s2);
    kbd_read();
    klog(KLOG_INFO, "lights: keyboard light %d (mode %#x), timeout %d s%s", kbd_level(), (unsigned)(kbd_s1 & 0xFFFF), kbd_timeout_s(),
         r ? " (the BIOS refused)" : "");
    return r ? -EIO : 0;
}

/* line 1: "54°C · 2400 rpm" (a missing part left out); then the detail */
static int text(char *b, size_t cap)
{
    int n = 0, c = cpu_mc();
    if (c >= 0) n += ksnprintf(b + n, cap - (size_t)n, "%d" DEG "C", (c + 500) / 1000);
    int nf = 0;
    for (int i = 0; i < nfan; i++) {
        if (fan_rpm[i] < 0) continue;
        n += ksnprintf(b + n, cap - (size_t)n, nf ? "/%d" : (n ? " " DOT " %d" : "%d"), fan_rpm[i]);
        nf++;
    }
    if (nf) n += ksnprintf(b + n, cap - (size_t)n, " rpm");
    n += ksnprintf(b + n, cap - (size_t)n, "\n");
    if (zen) {
        n += ksnprintf(b + n, cap - (size_t)n, "CPU Tctl  %d.%d" DEG "C\n", t_ctl / 1000, (t_ctl < 0 ? -t_ctl : t_ctl) % 1000 / 100);
        if (zen_off)
            n += ksnprintf(b + n, cap - (size_t)n, "CPU Tdie  %d.%d" DEG "C (Tctl - %d)\n", (t_ctl - zen_off) / 1000,
                           (t_ctl - zen_off < 0 ? zen_off - t_ctl : t_ctl - zen_off) % 1000 / 100, zen_off / 1000);
    }
    for (int i = 0; i < ndt; i++)
        if (dt_val[i] >= 0) n += ksnprintf(b + n, cap - (size_t)n, "%s (Dell)  %d" DEG "C\n", dt_name(dt_type[i]), dt_val[i] / 1000);
    for (int i = 0; i < nfan; i++)
        n += fan_rpm[i] >= 0 ? ksnprintf(b + n, cap - (size_t)n, "Fan %d  %d rpm\n", i + 1, fan_rpm[i])
                             : ksnprintf(b + n, cap - (size_t)n, "Fan %d  no reading\n", i + 1);
    if (dell && nfan)
        n += ksnprintf(b + n, cap - (size_t)n, "Fans: %s%s%s%s\n", lv_mode, fan_lvl >= 0 ? " (" : " (the BIOS's)",
                       fan_lvl >= 0 ? lvl_nm[fan_lvl] : "", fan_lvl >= 0 ? (th_on || lv_hot ? ", over temperature)" : ")") : "");
    if (kbd) n += ksnprintf(b + n, cap - (size_t)n, "Keyboard light  %d of %d, timeout %d s\n", kbd_level(), kbd_max(), kbd_timeout_s());
    /* lines for programs (the taskbar), not shown: */
    if (dell && nfan) n += ksnprintf(b + n, cap - (size_t)n, "@fan %s %s %d\n", lv_mode, fan_lvl >= 0 ? lvl_nm[fan_lvl] : "bios", th_on || lv_hot);
    if (kbd) n += ksnprintf(b + n, cap - (size_t)n, "@kbd %d %d %d %d\n", kbd_level(), kbd_max(), kbd_timeout_s(), kbd_units != 0);
    return n;
}

static int s_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (now < next_ms) return 0;
    next_ms = now + 2000;
    if (kbd_pend && smp_cpu_index() == 0) { kbd_pend = 0; kbd_set(kbd_pl, kbd_pt); kbd_pl = kbd_pt = -1; }
    sample();
    therm_fn th = (therm_fn)(uintptr_t)mod_symbol("thermal_sample");
    if (th) th_on = th(cpu_mc());          /* the core's failsafe sees every reading */
    fan_control();
    return 0;
}

/* ------------------------------------------------------------ files and the command */
static ssize_t give(const char *s, int len, void *buf, size_t n, uint64_t off)
{
    if (off >= (uint64_t)len) return 0;
    size_t r = (size_t)len - (size_t)off < n ? (size_t)len - (size_t)off : n;
    memcpy(buf, s + off, r);
    return (ssize_t)r;
}

static ssize_t f_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    char b[512];
    int id = (int)(uintptr_t)ctx, len;
    if (id == 0) len = text(b, sizeof b);                                   /* /proc/sensors */
    else if (id == 1) len = ksnprintf(b, sizeof b, "devios_sensors\n");     /* name */
    else if (id == 2) len = ksnprintf(b, sizeof b, zen ? "Tctl\n" : "CPU\n");
    else if (id == 3) len = ksnprintf(b, sizeof b, "%d\n", cpu_mc());
    else len = ksnprintf(b, sizeof b, "%d\n", fan_rpm[id - 4] < 0 ? 0 : fan_rpm[id - 4]);
    return give(b, len, buf, n, off);
}
/* /proc/sensors takes "fan MODE" (kept), "plan MODE" (not kept), "kbd LEVEL", "kbdtimeout SECONDS",
 * and from the power daemon "level off|low|high|bios MODE HOT" */
static ssize_t f_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    if ((int)(uintptr_t)ctx != 0) return -EPERM;
    char c[48];
    size_t k = n < sizeof c - 1 ? n : sizeof c - 1;
    memcpy(c, buf, k);
    c[k] = 0;
    char *e = strchr(c, '\n');
    if (e) *e = 0;
    int r = -EINVAL;
    if (!strncmp(c, "fan ", 4)) r = sensors_fan_mode_set(c + 4, 1);
    else if (!strncmp(c, "plan ", 5)) r = sensors_fan_mode_set(c + 5, 0);
    else if (!strncmp(c, "kbd ", 4)) r = kbd_set((int)kstrtol(c + 4, 0, 10), -1);
    else if (!strncmp(c, "kbdtimeout ", 11)) r = kbd_set(-1, (int)kstrtol(c + 11, 0, 10));
    else if (!strncmp(c, "level ", 6)) r = level_set(c + 6);
    return r ? r : (ssize_t)n;
}
static const struct vfs_node_ops f_ops = { .read = f_read, .write = f_write };

static void print_detail(void)
{
    char b[512];
    sample();
    text(b, sizeof b);
    const char *d = strchr(b, '\n');
    p_printf("devios_sensors%s%s\n", cpu_what[0] ? ": " : "", cpu_what);
    for (const char *l = d ? d + 1 : ""; *l; ) {
        const char *e = strchr(l, '\n');
        int k = e ? (int)(e - l) : (int)strlen(l);
        char ln[96];
        int c = k < (int)sizeof ln - 1 ? k : (int)sizeof ln - 1;
        memcpy(ln, l, (size_t)c);
        ln[c] = 0;
        if (*l != '@') p_printf("%s\n", ln);
        l += k + (e ? 1 : 0);
    }
}

static int sensors_main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "fan")) {
        int r = sensors_fan_mode_set(argv[2], 1);
        if (r) { p_printf("sensors: fan modes: auto quiet normal max%s\n", r == -ENODEV ? " (no fans to control here)" :
                          r == -ENOSYS ? " (this core has no power daemon to set them)" : ""); return 1; }
        p_printf("sensors: fan mode %s asked of the power daemon\n", argv[2]);
    } else if (argc == 3 && !strcmp(argv[1], "hot")) {
        int c = (int)kstrtol(argv[2], 0, 10);
        post_fn post = (post_fn)(uintptr_t)mod_symbol("powerd_post");
        if (c < 50 || c > 90 || !post) { p_printf("sensors: hot takes 50 to 90 (degrees C; for tests, not kept)\n"); return 1; }
        char ev[16];
        ksnprintf(ev, sizeof ev, "hot %d", c);
        post(ev);
    } else if (argc != 1) {
        p_printf("usage: sensors [fan auto|quiet|normal|max]\n");
        return 2;
    }
    print_detail();
    return 0;
}

static int lights_main(int argc, char **argv)
{
    int r = 0;
    if (!kbd) { p_printf("lights: this laptop has no backlit keyboard the BIOS reports (Dell SMBIOS class 4 select 11)\n"); return 1; }
    if (argc == 3 && !strcmp(argv[1], "kbd")) r = kbd_set((int)kstrtol(argv[2], 0, 10), -1);
    else if (argc == 3 && !strcmp(argv[1], "timeout")) r = kbd_set(-1, (int)kstrtol(argv[2], 0, 10));
    else if (argc != 1) { p_printf("usage: lights [kbd LEVEL | timeout SECONDS]\n"); return 2; }
    kbd_read();
    p_printf("keyboard light: %d of %d, timeout %d s%s\n", kbd_level(), kbd_max(), kbd_timeout_s(), r ? " (the BIOS refused the change)" : "");
    return r ? 1 : 0;
}
MODCMD(lights, lights_main)            /* the programs are ring 3: user/sys/addon.c */
MODCMD(sensors, sensors_main)

/* ------------------------------------------------------------ the module */
static int s_probe(struct module *self, const struct pci_dev *d)
{
    if (hb || d->bus || d->dev || d->fn) return -ENODEV;
    hb = d;
    self_m = self;
    zen_probe();
    dell_probe();
    kbd_probe();
    if (!zen && !nfan && !ndt && !kbd) {
        hb = 0;
        klog(KLOG_INFO, "sensors: none here");
        return -ENODEV;
    }
    if (zen) klog(KLOG_INFO, "sensors: cpu %s%s", cpu_what, zen_off ? " (with a Tdie offset)" : "");
    sample();
    vfs_synth_node_mod("/proc/sensors", S_IFREG | 0644, 0, &f_ops, (void *)(uintptr_t)0, self);
    const char *dir = "/sys/class/hwmon/hwmon0/";
    char p[64];
    static const char *const nm[] = { "", "name", "temp1_label", "temp1_input" };
    for (int i = 1; i < 4; i++) {
        if (i >= 2 && cpu_mc() < 0) break;
        ksnprintf(p, sizeof p, "%s%s", dir, nm[i]);
        vfs_synth_node_mod(p, S_IFREG | 0444, 0, &f_ops, (void *)(uintptr_t)i, self);
    }
    for (int i = 0; i < nfan; i++) {
        ksnprintf(p, sizeof p, "%sfan%d_input", dir, i + 1);
        vfs_synth_node_mod(p, S_IFREG | 0444, 0, &f_ops, (void *)(uintptr_t)(4 + i), self);
    }
    ptext_add(&sensors_file, self);
    ptext_add(&lights_file, self);
    mod_poller_add(self, s_poll, 0);
    return 0;
}

static void s_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    give_back("unload");
    hb = 0;
}

static void s_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    give_back("unload");
}

MOD_INFO_BEGIN("sensors", "2.0", "CPU temperature (AMD Zen) and fans (Dell SMM)")
    .npci = 1, .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x06, 0x00 } },
    .probe = s_probe, .remove = s_remove, .exit = s_exit,
MOD_INFO_END
