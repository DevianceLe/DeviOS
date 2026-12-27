// SPDX-License-Identifier: GPL-2.0-or-later
/* Follows Linux's k10temp (Copyright (c) 2009 Clemens Ladisch, 2020 Guenter Roeck) and dell-smm-hwmon (Copyright (C) 2001 Massimo Dal
 * Zotto, 2011 Jean Delvare, 2013 - 2014 Guenter Roeck, 2014 - 2015 Pali Rohar).
 * sensors_coretemp.c and sensors_nct.c, which are included here, name theirs; the finished sensors.ko is GPL-2.0. */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* sensors.c -- the module "sensors": CPU temperature and fan speeds.
 *
 * CPU, AMD Zen (families 17h, 19h, 1Ah).  Tctl is read from SMN 0x59800
 * through the host bridge's index/data pair (config 0x60/0x64), as Linux's
 * k10temp does:
 *   - 0.125 degree steps from bit 21;
 *   - minus 49 degrees when the -49 range bits are set;
 *   - Tdie = Tctl minus the Ryzen offset, for the few desktop parts that have one.
 * CPU, Intel: the digital thermal sensor of each core and the package
 * (sensors_coretemp.c, as Linux's coretemp).
 *
 * Fans: Dell's SMM interface, as Linux's dell-smm-hwmon does.  An SMI on
 * port 0xB2, always issued from CPU 0: when the module binds on another CPU
 * (a reload in a task on an AP), the poller does the Dell part at its first
 * pass, which runs on CPU 0.
 *   - Tried only on a Dell (a PCI function with subsystem vendor 0x1028)
 *     that answers the DIAG/DELL signature.
 *   - A fan is one the status call 0x00A3 or the speed call 0x02A3 answers
 *     for (on the OptiPlex 7060 the status call often fails while the speed
 *     call works); one known only by its speed is shown once it has turned.
 *   - Speeds are raw x30 unless the nominal speed (above 1000) or two real
 *     readings above 300 (9000 rpm at x30, no Dell fan's) show the BIOS
 *     reports real rpm.
 *   - Each fan's name is the one its BIOS gives (the fan type call 0x03A3,
 *     as Linux's labels: "Processor Fan", "Motherboard Fan" ...), not asked on
 *     the models where Linux does not ask it (that call upsets their fans).
 *   - Dell's own temperature sensors are listed too: one whose reading
 *     answers but whose type call does not is "Other", never the CPU.
 *     Without a Zen or Intel figure, a sensor of type CPU gives the CPU figure.
 * Fans on a B360M board: its Nuvoton NCT6791D Super I/O (sensors_nct.c,
 * as Linux's nct6775): their speeds; control is full speed or the board's own.
 * Each named after the chip's input (fan2 "CPU Fan" is CPUFANIN). Sensors_ite.c, as Linux's it87):
 * read only, the board runs them. Its CPU temperature (AMD's TSI, else the thermal diode) is the
 * CPU figure where the processor has none DeviOS reads (an FX's Tctl is not a real one).
 * The ACPI EC fallback is not here: where a fan's rpm sits in EC memory is
 * in the DSDT, and the OS has no AML interpreter yet.
 *
 * Every 2 s, a poller on CPU 0.  What it publishes:
 *   - /sys/class/hwmon/hwmon0/{name, temp1_label, temp1_input, fanN_input,
 *     fanN_label}, in Linux's units (m degC, rpm); on an Intel also
 *     tempN_label/_input for each core ("Core N", N + 2 as coretemp numbers
 *     them); fanN is the Dell fan's index + 1 or the board chip's input; a fan
 *     whose speed did not read gives an error, never a 0 that looks stopped;
 *   - /proc/sensors: line 1 is the taskbar's short text ("54°C · 2400 rpm"),
 *     then a line per sensor (the tooltip), then the lines for programs
 *     ("@..."): @cpu and @fanchip name the source as Linux names the chip
 *     (k10temp, coretemp, dell_smm, nct6791, it8721);
 *   - the command `sensors`.
 * It binds the host bridge (00:00.0) of any vendor.  When it finds no
 * sensor (no Zen, no Intel sensor, not a Dell, no board chip) it binds nothing
 * and leaves no files, and the taskbar shows nothing.
 * sensors.smm=0 on the command line: no SMI at all; sensors.sio=0: no Super I/O.
 *
 * Fan control (Dell SMM, as dell-smm-hwmon: "set fan" 0x01A3, levels off /
 * low / high per fan; the board chip: full speed only, see fan_control).  A
 * fan whose status call answers is set when its status differs; one whose
 * status does not answer is set every 30 s and judged by its speed.  The
 * fan MODES (auto, quiet, normal, max, manual with its level), their
 * temperatures and sensors.conf are the power daemon dv-power's
 * (user/power/): it writes "level off|low|high|bios MODE
 * HOT" to /proc/sensors every 2 s, and this module sets that level.  "fan
 * MODE" (kept) and "plan MODE" (a power plan's) written to /proc/sensors, the
 * export sensors_fan_mode_set and `sensors fan MODE` become events for the
 * daemon (powerd_post).  Safety, every 2 s, with no daemon needed:
 *   - the core's thermal failsafe (thermal_sample, powerd.c) gets every
 *     reading; while it throttles the fans run at max whatever the mode;
 *   - no CPU temperature reading: the fans go back at once, and nothing is
 *     set before there is one (after a start, a reload or a crash);
 *   - no level from the daemon for 10 s, or a fan that stops reading twice:
 *     the fans go back to the BIOS (the board);
 *   - the OptiPlex 7060 (speed-only fans) never takes them back once a level
 *     was set: "going back" there is high, then the enable call, and "auto"
 *     after a level is this module's curve until the next restart (see
 *     give_back_how);
 *   - a CPU fan is never stopped: where a mode's level is off (quiet when
 *     cool, manual off) the processor's fan, and a Dell fan whose type the
 *     BIOS does not say, runs at low ("@fanlevel 1=low 2=off");
 *   - nothing is taken from the BIOS before the core's guard (fanguard.c,
 *     the core patch r10) is there: it gives them back on shutdown, restart,
 *     panic, or when this watch stops for 10 s.
 * When the BIOS keeps setting the level back, the model's "disable BIOS fan
 * control" call (0x34A3, else 0x30A3) is tried once; its pair (0x35A3 /
 * 0x31A3) gives control back on auto, unload and the guard's cases.
 *
 * Lights (Dell's SMBIOS calling interface through SMM, as dell-laptop): the
 * keyboard backlight (class 4, select 11): its levels and its timeout, when
 * the model has one.  Asked only on a portable chassis, as dell-laptop (an
 * OptiPlex 7010's BIOS answers the call too and has no such light).  The
 * command `lights`.  Also asked on CPU 0 only.
 * Log: "sensors: cpu <what>", "sensors: fans <n> (Dell SMM, x<mult>)",
 * "sensors: NCT6791D ... fans connected ...", "sensors: none here". */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "proc.h"
#include "modcmd.h"
#include "clock.h"
#include "smp.h"
#include "io.h"

#define DEG "\xC2\xB0"                     /* the degree sign, UTF-8 */
#define DOT "\xC2\xB7"

static const struct pci_dev *hb;
static int zen, zen_off;                  /* Tctl readable; the Ryzen offset (m degC) */
static int dell_pci, hyper, cpu0_done;    /* a Dell's PCI ids; under a hypervisor; the CPU-0 part ran */
static int dell, fan_mult = 30, fan_big, ndt;
static int dt_idx[4], dt_type[4];          /* Dell temperature sensors (type -1: the type call gave none) */
static int t_ctl = -1, dt_val[4];
/* the fans: a Dell fan's index or the board chip's input; its rpm (-1 no reading); it answered Dell's
 * status call (only those are ever controlled); shown (status, or it has turned); its hwmon file made */
#define MAXFAN 6
static int fan_src, nfan, fan_idx[MAXFAN], fan_rpm[MAXFAN], fan_st[MAXFAN], fan_vis[MAXFAN], fan_pub[MAXFAN];
static const char *fan_lab[MAXFAN];       /* its name (the BIOS's or the chip input's); 0 none */
static int fan_type[MAXFAN] = { -1, -1, -1, -1, -1, -1 };   /* a Dell fan's type (0 the processor's); -1 the BIOS did not say */
enum { SRC_NONE, SRC_DELL, SRC_NCT, SRC_ITE };
static const char *const src_chip[4] = { "", "dell_smm", "nct6791", "it8721" };   /* as Linux names the hwmon chip */
static int fan_ctl;                       /* fan control may run (see the top) */
static uint64_t next_ms;
static char cpu_what[112];
static struct module *self_m;
static int pub_temp, npub_core, pub_core_no[16];   /* hwmon files made: temp1, the cores' (by core number) */

/* fan control */
static const char *const mode_nm[5] = { "auto", "quiet", "normal", "max", "manual" };
static const char *const lvl_nm[3] = { "off", "low", "high" };
static int fan_lvl = -1, bad, overrides, bios_tried, fg_warned, fg_said;
/* the daemon's last word: the level (-1 the BIOS's), its mode's name, its over-temperature flag; the core's throttle */
static int lv_want = -1, lv_hot, lv_man = -1, th_on, refused;   /* lv_man: the manual mode's level */
/* SMBIOS (smbios_scan): a desktop or a portable chassis, the system's maker and name */
static int dell_desk, dell_laptop, smb_done;
static char sys_vendor[24], sys_product[40];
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

/* appends to b (cap bytes, n of them used), never past its end; the new length */
static int __attribute__((format(printf, 4, 5))) cat(char *b, size_t cap, int n, const char *fmt, ...)
{
    if (n < 0) n = 0;
    if ((size_t)n + 1 >= cap) return n;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int k = kvsnprintf(b + n, cap - (size_t)n, fmt, ap);
    __builtin_va_end(ap);
    n += k > 0 ? k : 0;
    return (size_t)n >= cap ? (int)cap - 1 : n;
}

static const char *find(const char *h, const char *n)    /* strstr (not a module export) */
{
    size_t k = strlen(n);
    for (; *h; h++) if (!strncmp(h, n, k)) return h;
    return 0;
}

/* ------------------------------------------------------------ the instructions */
/* every instruction that reaches the hardware, but the port I/O of io.h; a test with fake hardware puts in its own */
#ifndef SENSORS_HOSTTEST
static void cpuid_sub(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    uint32_t a = leaf, b = 0, c = sub, d = 0;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    r[0] = a; r[1] = b; r[2] = c; r[3] = d;
}

static uint64_t rdmsr(uint32_t m)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
    return (uint64_t)hi << 32 | lo;
}

static void smi_b2(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d, uint32_t *s, uint32_t *di)   /* Dell SMM */
{
    __asm__ volatile ("outb %%al, $0xb2\n\toutb %%al, $0x84"
                      : "+a"(*a), "+b"(*b), "+c"(*c), "+d"(*d), "+S"(*s), "+D"(*di) :: "memory");
}

static void smi_da(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)    /* Dell's SMBIOS calling interface */
{
    __asm__ volatile ("outb %%al, %%dx\n\tinb %%dx, %%al" : "+a"(*a), "+b"(*b), "+c"(*c), "+d"(*d) :: "memory");
}
#endif

static void cpuid4(uint32_t leaf, uint32_t r[4]) { cpuid_sub(leaf, 0, r); }

/* ------------------------------------------------------------ AMD Zen */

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

/* ------------------------------------------------------------ SMBIOS */
/* string k (from 1) of the structure at p (its strings follow its formatted part); "" none */
static void smb_str(const uint8_t *p, const uint8_t *end, int k, char *out, size_t cap)
{
    out[0] = 0;
    if (k <= 0) return;
    for (const uint8_t *q = p + p[1]; q < end && *q; ) {
        const uint8_t *e = q;
        while (e < end && *e) e++;
        if (--k == 0) {
            size_t n = (size_t)(e - q) < cap - 1 ? (size_t)(e - q) : cap - 1;
            memcpy(out, q, n);
            out[n] = 0;
            while (n && out[n - 1] == ' ') out[--n] = 0;
            return;
        }
        q = e + 1;
    }
}

/* once, on a Dell: the chassis (a desktop: dell_desk, a portable: dell_laptop), the system's maker and name, and the
 * keyboard light's SMI port (Dell's table 0xDA) */
static void smbios_scan(void)
{
    if (smb_done) return;
    smb_done = 1;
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
    if (!tab || (uintptr_t)tab >= 0x100000000ull || !len || len > 0x100000) return;
    for (const uint8_t *p = tab, *end = tab + len; p + 4 <= end; ) {
        if (p[0] == 127 || p[1] < 4) break;
        if (p[0] == 1 && p[1] >= 8) {     /* the system: its maker and name */
            smb_str(p, end, p[4], sys_vendor, sizeof sys_vendor);
            smb_str(p, end, p[5], sys_product, sizeof sys_product);
        }
        if (p[0] == 3 && p[1] >= 6) {     /* the chassis: a desktop (SMBIOS types 3-7, 13, 15-17, 24, 35, 36); a portable as dell-laptop's */
            int ct = p[5] & 0x7F;
            dell_desk = (ct >= 3 && ct <= 7) || ct == 13 || (ct >= 15 && ct <= 17) || ct == 24 || ct == 35 || ct == 36;
            dell_laptop = ct == 8 || ct == 9 || ct == 10 || ct == 14 || ct == 30 || ct == 31 || ct == 32;
        }
        if (p[0] == 0xDA && p[1] >= 7 && !da_port) {
            da_port = *(const uint16_t *)(p + 4);
            da_code = p[6];
        }
        const uint8_t *q = p + p[1];
        while (q + 1 < end && (q[0] || q[1])) q++;
        p = q + 2;
    }
}

/* the models on which Linux never asks a fan's type (dell-smm-hwmon's i8k_blacklist_fan_type_dmi_table: the call makes
 * the CPU fan's speed go up and down there) */
static int fan_type_banned(void)
{
    static const char *const no[] = { "Studio XPS 8000", "Studio XPS 8100", "Inspiron 580", "Inspiron 3505" };
    if (strcmp(sys_vendor, "Dell Inc.")) return 0;
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) if (!strcmp(sys_product, no[i])) return 1;
    return 0;
}

/* a Dell fan's name from its type, as Linux's labels */
static const char *dell_fan_label(int t)
{
    static const char *const l[6] = { "Processor Fan", "Motherboard Fan", "Video Fan", "Power Supply Fan", "Chipset Fan", "Other Fan" };
    static const char *const d[6] = { "Docking Processor Fan", "Docking Motherboard Fan", "Docking Video Fan", "Docking Power Supply Fan",
                                      "Docking Chipset Fan", "Docking Other Fan" };
    if (t < 0) return 0;
    int k = t & 0x0F;
    if (k > 5) k = 5;
    return t & 0x10 ? d[k] : l[k];
}

/* ------------------------------------------------------------ Dell SMM */
static int smm(uint32_t cmd, uint32_t arg, uint32_t *ax, uint32_t *dx)
{
    uint32_t a = cmd, b = arg, c = 0, d = 0, s = 0, di = 0;
    smi_b2(&a, &b, &c, &d, &s, &di);
    if ((a & 0xFFFF) == 0xFFFF || a == cmd) return -1;
    if (ax) *ax = a;
    if (dx) *dx = d;
    return 0;
}

/* the scale from real readings when the nominal speed did not show it: two raw speeds above 300 are rpm */
static void dell_scale(uint32_t raw)
{
    if (fan_mult != 1 && raw > 300 && ++fan_big >= 2) {
        fan_mult = 1;
        klog(KLOG_INFO, "sensors: the BIOS gives the Dell fans' speed in rpm (a reading of %u), not x30", (unsigned)raw);
    }
}

static int dell_rpm(uint32_t raw)
{
    dell_scale(raw);
    return (int)raw * fan_mult;
}

/* on CPU 0 only (the SMI) */
static void dell_probe(void)
{
    uint32_t a = 0, d = 0;
    if ((smm(0xFEA3, 0, &a, &d) || a != 0x44494147 || d != 0x44454C4C) &&
        (smm(0xFFA3, 0, &a, &d) || a != 0x44494147 || d != 0x44454C4C)) {
        klog(KLOG_INFO, "sensors: a Dell, but its SMM gives no signature");
        return;
    }
    dell = 1;
    int nst = 0;
    int raw[MAXFAN];
    for (int f = 0; f < 3; f++) {
        uint32_t st, v;
        int has_st = !smm(0x00A3, (uint32_t)f, &st, 0), has_sp = !smm(0x02A3, (uint32_t)f, &v, 0);
        if (!has_st && !has_sp) continue;                 /* neither call knows it: no such fan */
        fan_st[nfan] = has_st;
        fan_vis[nfan] = has_st;
        nst += has_st;
        raw[nfan] = has_sp ? (int)(v & 0xFFFF) : -1;
        fan_rpm[nfan] = -1;
        fan_idx[nfan++] = f;
        if (!smm(0x04A3, (uint32_t)f | 2u << 8, &v, 0) && (v & 0xFFFF) > 1000) fan_mult = 1;   /* nominal rpm, as Linux */
    }
    if (nfan) fan_src = SRC_DELL;
    for (int i = 0; i < nfan; i++) if (raw[i] >= 0) dell_scale((uint32_t)raw[i]);     /* every reading first, then the speeds */
    for (int i = 0; i < nfan; i++) {
        fan_rpm[i] = raw[i] < 0 ? -1 : raw[i] * fan_mult;
        if (fan_rpm[i] > 0) fan_vis[i] = 1;
    }
    int banned = fan_type_banned();
    for (int i = 0; i < nfan; i++) {
        uint32_t ty;
        fan_type[i] = !banned && !smm(0x03A3, (uint32_t)fan_idx[i], &ty, 0) ? (int)(ty & 0xFF) : -1;
        fan_lab[i] = dell_fan_label(fan_type[i]);
    }
    for (int s = 0; s < 10 && ndt < 4; s++) {
        uint32_t ty, v;
        if (smm(0x10A3, (uint32_t)s, &v, 0)) continue;      /* the reading; some models give it no type */
        if ((v & 0xFF) == 0 || (v & 0xFF) > 127) continue;
        dt_idx[ndt] = s;
        dt_val[ndt] = (int)(v & 0xFF) * 1000;
        dt_type[ndt++] = smm(0x11A3, (uint32_t)s, &ty, 0) ? -1 : (int)(ty & 0xFF);
    }
    char fl[200] = "";
    for (int i = 0, n = 0; i < nfan; i++)
        n = cat(fl, sizeof fl, n, "%sfan%d %d rpm%s%s%s", i ? ", " : ": ", fan_idx[i] + 1, fan_rpm[i], fan_lab[i] ? " " : "",
                fan_lab[i] ? fan_lab[i] : "", fan_st[i] ? "" : " (speed call only)");
    klog(KLOG_INFO, "sensors: fans %d (Dell SMM, x%d)%s; Dell temperature sensors %d%s", nfan, fan_mult, fl, ndt,
         banned ? "; its fans' type not asked (this model)" : "");
    if (nfan > nst) klog(KLOG_INFO, "sensors: %d of them answer only the speed call: under control they are set every 30 s and judged by their speed", nfan - nst);
}

static const char *dt_name(int t)
{
    static const char *const n[] = { "CPU", "GPU", "SODIMM", "Other", "Ambient", "Other" };
    return t >= 0 && t < 6 ? n[t] : "Other";
}

/* ------------------------------------------------------------ Intel, the board chip */
#include "sensors_coretemp.c"
#include "sensors_nct.c"
#include "sensors_ite.c"

static void nct_fans(void)                /* the board chip's inputs are the fans */
{
    int r[NCT_NFAN];
    if (nct_read(r)) {
        if (++nct_bad == 3) {
            klog(KLOG_WARN, "sensors: the NCT6791D's monitor stopped taking its bank; not read any more");
            nct_ix = 0;
            for (int i = 0; i < nfan; i++) fan_rpm[i] = -1;
        }
        return;
    }
    nct_bad = 0;
    for (int i = 0; i < nfan; i++) {
        fan_rpm[i] = r[i];
        if (r[i] > 0) fan_vis[i] = 1;
    }
}

/* the chip's fan inputs by its own names (SYSFANIN, CPUFANIN, AUXFANIN0-3): boards wire their CPU fan header to CPUFANIN;
 * the second test PC's fan2 follows the CPU's temperature, fan4 and fan5 do not */
static const char *const nct_lab[NCT_NFAN] = { "System Fan", "CPU Fan", "Aux Fan 0", "Aux Fan 1", "Aux Fan 2", "Aux Fan 3" };

static void nct_start(void)
{
    nct_probe();
    if (!nct_ix) return;
    fan_src = SRC_NCT;
    fan_ctl = 1;
    nfan = NCT_NFAN;
    for (int i = 0; i < nfan; i++) { fan_idx[i] = i; fan_rpm[i] = -1; fan_lab[i] = nct_lab[i]; }
    nct_fans();
    char fl[160] = "";
    int n = 0, k = 0;
    for (int i = 0; i < nfan; i++)
        if (fan_vis[i]) n = cat(fl, sizeof fl, n, "%sfan%d %d rpm (%s)", k++ ? ", " : "", i + 1, fan_rpm[i], nct_lab[i]);
    klog(KLOG_INFO, "sensors: NCT6791D (id %#x) at %#x, monitor at %#x; fans connected %d%s%s", nct_id, nct_port,
         nct_ix - 5, k, k ? ": " : "", fl);
}

static void ite_fans(void)                /* the ITE chip's: fans and temperatures, read only */
{
    int r[ITE_NFAN];
    ite_read(r);
    for (int i = 0; i < nfan; i++) {
        fan_rpm[i] = r[i];
        if (r[i] > 0) fan_vis[i] = 1;
    }
}

static void ite_start(void)
{
    ite_probe();
    if (!ite_ix) return;
    fan_src = SRC_ITE;                     /* fan_ctl stays 0: the board runs them */
    nfan = ITE_NFAN;
    for (int i = 0; i < nfan; i++) { fan_idx[i] = i; fan_rpm[i] = -1; }
    ite_fans();
    for (int i = 0; i < 3 && ite_cpu < 0; i++) if (ite_ty[i] == 6) ite_cpu = i;
    for (int i = 0; i < 3 && ite_cpu < 0; i++) if (ite_ty[i] == 3) ite_cpu = i;
    char fl[96] = "", tl[160] = "";
    int n = 0, k = 0;
    for (int i = 0; i < nfan; i++)
        if (fan_vis[i]) n = cat(fl, sizeof fl, n, "%sfan%d %d rpm", k++ ? ", " : "", i + 1, fan_rpm[i]);
    for (int i = 0, m = 0; i < 3; i++) {
        m = cat(tl, sizeof tl, m, "%stemp%d %s", i ? ", " : "", i + 1, ite_ty_nm(ite_ty[i]));
        if (ite_t[i] != ITE_NONE) m = cat(tl, sizeof tl, m, " %d" DEG "C", ite_t[i] / 1000);
    }
    klog(KLOG_INFO, "sensors: ITE IT%04x at %#x, monitor at %#x (read only, the board runs the fans); fans turning %d%s%s; %s; the CPU figure: %s",
         ite_id, ite_port, ite_ix - 5, k, k ? ": " : "", fl, tl, ite_cpu >= 0 ? (ite_cpu == 0 ? "temp1" : ite_cpu == 1 ? "temp2" : "temp3") : "none");
}

/* ------------------------------------------------------------ the readings */
/* what wants CPU 0: the Dell SMM and keyboard light calls (at once when the probe runs there, else at the first poll) */
static void kbd_probe(void);
static void cpu0_scan(void)
{
    if (cpu0_done || smp_cpu_index() != 0) return;
    cpu0_done = 1;
    if (dell_pci && !kcmdline_has("sensors.smm=0")) {
        smbios_scan();
        dell_probe();
        kbd_probe();
    }
    if (fan_src == SRC_DELL && nfan) fan_ctl = 1;   /* every Dell fan: by its status when it answers, else by its speed */
}

static void sample(void)
{
    if (zen) {
        t_ctl = zen_tctl();
        if (t_ctl < -20000 || t_ctl > 125000) t_ctl = -1;   /* not a reading */
    }
    intel_sample();
    if (dell && smp_cpu_index() == 0) {
        for (int i = 0; i < nfan; i++) {
            uint32_t v;
            fan_rpm[i] = smm(0x02A3, (uint32_t)fan_idx[i], &v, 0) ? -1 : dell_rpm(v & 0xFFFF);
            if (fan_rpm[i] > 0) fan_vis[i] = 1;
        }
        for (int i = 0; i < ndt; i++) {
            uint32_t v;
            dt_val[i] = smm(0x10A3, (uint32_t)dt_idx[i], &v, 0) || (v & 0xFF) > 127 ? -1 : (int)(v & 0xFF) * 1000;
        }
    }
    if (fan_src == SRC_NCT && nct_ix) nct_fans();
    if (fan_src == SRC_ITE && ite_ix) ite_fans();
}

static int cpu_mc(void)                   /* the CPU figure, m degC; -1 none */
{
    if (zen) return t_ctl < 0 ? -1 : t_ctl - zen_off;
    if (intel) return intel_mc();
    for (int i = 0; i < ndt; i++) if (dt_type[i] == 0 && dt_val[i] >= 0) return dt_val[i];
    if (ite_cpu >= 0 && ite_ix && ite_t[ite_cpu] != ITE_NONE && ite_t[ite_cpu] >= 0) return ite_t[ite_cpu];
    return -1;
}

static const char *cpu_src(void)          /* where the CPU figure comes from, as Linux names the chip */
{
    if (zen) return "k10temp";
    if (intel) return "coretemp";
    for (int i = 0; i < ndt; i++) if (dt_type[i] == 0) return "dell_smm";
    if (ite_cpu >= 0 && ite_ix) return "it8721";
    return "";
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

/* Handing the Dell fans back.  A Dell laptop's BIOS takes them back with its enable call (0x35A3, else 0x31A3: the one that
 * answers, remembered); a model that answers none is left to its BIOS.
 * The OptiPlex 7060 (fans that answer only the speed call) never takes them back once a level was set: only a restart
 * gives it its own regulation again (fan 2 near 1025 rpm; this module's low reads about 1006/808 coming down, 969/757
 * coming up from off).  Linux lists no auto call for it (dell-smm-hwmon: only in i8k_dmi_table, not in the fan control
 * table), so 0x31A3 is not tried.  So there: the BIOS has the fans until the first level; after it "auto" is this
 * module's curve (low; high from 70 C until under 60 C), shown as "auto (DeviOS, until the next restart)".  When the
 * module lets go (unload, no reading, no power daemon, a level that did not take): high, then the enable call: loud,
 * and safe without the BIOS.  The core's guard gets no restore call there, so on a panic, a shutdown or a stopped beat
 * it sets high too.  A load that finds such fans at 2000 rpm or more while the CPU is under 60 C counts as after a
 * level (the high a module before left). */
#define AGAIN_MS 30000
#define JUDGE_MS 20000
#define CURVE_HI 70000
#define CURVE_LO 60000
static int took, en_cmd, ctl_used, curve_hi, curve_on, last_set = -1, st_ok[MAXFAN];
static int lv_seen[MAXFAN][3];            /* the speed each level gave each fan (fan_control learns it) */
static uint64_t t_set, t_again;
static int judge, judge_from, hold, drifts, at_set[MAXFAN], got[MAXFAN];
static void dell_set(int i, int lvl);

static int dell_hand_back(void)           /* 0 an enable call answered, -1 none does */
{
    if (bios_on) {
        int r = smm(bios_on, 0, 0, 0);
        bios_on = 0;
        if (!r) return 0;
    }
    if (en_cmd && !smm((uint32_t)en_cmd, 0, 0, 0)) return 0;
    static const uint32_t en[2] = { 0x35A3, 0x31A3 };
    for (int i = 0; i < 2; i++)
        if (!smm(en[i], 0, 0, 0)) { en_cmd = (int)en[i]; return 0; }
    return -1;
}

static int speed_only(void)               /* a fan that answers only the speed call: the OptiPlex 7060's kind */
{
    for (int i = 0; i < nfan; i++) if (fan_vis[i] && !fan_st[i]) return 1;
    return 0;
}

static void give_back_how(const char *why, int can_wait)
{
    (void)can_wait;
    if (fan_src == SRC_NCT) {
        nct_try = 0;
        nct_drop = 0;
        if (fan_lvl < 0 && !nct_taken) return;
        fan_lvl = -1;
        if (nct_restore()) return;        /* an output that did not take keeps its saved values: again at the next pass */
        klog(KLOG_INFO, "sensors: fans back to the board (%s)", why);
        return;
    }
    if (fan_lvl < 0 && !bios_on && !took) return;
    int so = speed_only();
    if (so) for (int i = 0; i < nfan; i++) if (fan_vis[i]) dell_set(i, 2);
    int how = dell_hand_back();
    took = 0;
    fan_lvl = -1;
    curve_hi = 0;
    beat_fn b = fg_beat();
    if (b) b(0, 0);
    char c[40];
    if (how == 0) ksnprintf(c, sizeof c, "the enable call %#x", (unsigned)en_cmd);
    else ksnprintf(c, sizeof c, "no enable call answers");
    if (so) klog(KLOG_WARN, "sensors: fans high, then %s (%s): loud, safe without the BIOS", c, why);
    else klog(KLOG_INFO, "sensors: fans back to the BIOS (%s; %s)", why, c);
}

static void give_back(const char *why) { give_back_how(why, 1); }

/* Dell fans whose status call does not answer (the OptiPlex 7060's, and any once manual control was used): the level
 * is set again every 30 s, and the speed tells whether it took.  20 s after a change up to high, or down from high,
 * at least one such fan must have moved 10% (and 100 rpm) that way, else the fans go back to the BIOS until the mode
 * or level changes.  A change the speed cannot show (between off, low and the BIOS's; a fan already at the speed this
 * level gave it before) is not judged.  A speed 25% away from what the level gave counts as the BIOS setting it back. */

static int followed(int i, int a, int b)  /* 1 it did, 0 it did not, -1 not to be judged */
{
    int r0 = at_set[i], r = fan_rpm[i];
    if (r < 0 || r0 <= 0 || b < 0) return -1;
    int seen = lv_seen[i][b];
    if (b == 2 && a != 2) return seen && r0 >= seen - seen / 10 ? -1 : r >= r0 + r0 / 10 && r >= r0 + 100;
    if (a == 2 && b < 2) return seen && r0 <= seen + seen / 10 ? -1 : r <= r0 - r0 / 10 && r <= r0 - 100;
    return -1;
}

/* A CPU fan is never stopped: level off is low for it.  On a Dell that is the processor's fan, and every fan whose type the BIOS does
 * not say; on the board chip its CPU fan input (which only ever goes to full or the board's own) */
static int cpu_fan(int i)
{
    if (fan_src == SRC_DELL) return fan_type[i] < 0 || (fan_type[i] & 0x0F) == 0;
    return fan_src == SRC_NCT && fan_idx[i] == 1;
}
static int fan_tgt(int i, int lvl) { return lvl == 0 && cpu_fan(i) ? 1 : lvl; }   /* what fan i gets for the machine's level */
static int stoppable(void)                 /* a fan that may be off: one that is no CPU fan */
{
    for (int i = 0; i < nfan; i++) if (!cpu_fan(i)) return 1;
    return 0;
}

static void dell_set(int i, int lvl)
{
    lvl = fan_tgt(i, lvl);
    uint32_t v;
    took = 1;
    ctl_used = 1;
    last_set = lvl;
    smm(0x01A3, (uint32_t)fan_idx[i] | (uint32_t)lvl << 8, &v, 0);
}

/* every 2 s on CPU 0, after sample() */
static void fan_control(void)
{
    if (!fan_ctl || smp_cpu_index() != 0) return;
    uint64_t now = clock_ms();
    static int ctl_seen;
    if (fan_src == SRC_DELL && !ctl_seen && speed_only()) {   /* once, with the first reading: a level set before this load? */
        int t0 = cpu_mc();
        if (t0 >= 0) {
            ctl_seen = 1;
            for (int i = 0; i < nfan; i++)
                if (fan_vis[i] && !fan_st[i] && fan_rpm[i] >= 2000 && t0 < 60000 && !ctl_used) {
                    ctl_used = 1;
                    klog(KLOG_INFO, "sensors: fan%d at %d rpm at %d" DEG "C: a level was set before this load", fan_idx[i] + 1, fan_rpm[i], t0 / 1000);
                }
        }
    }
    if (lv_want >= 0 && now - lv_t > LEASE_MS) {
        lv_want = -1;
        lv_hot = 0;
        ksnprintf(lv_mode, sizeof lv_mode, "auto");
        klog(KLOG_WARN, "sensors: no fan level from the power daemon for 10 s");
    }
    int want = th_on ? 2 : lv_want, curve = 0;
    if (hold) want = -1;
    if (want < 0 && !hold && fan_src == SRC_DELL && ctl_used && speed_only()) {   /* auto after a level: the curve */
        if (!lv_t || now - lv_t > LEASE_MS) { give_back("no power daemon"); return; }
        curve = 1;
    }
    if (want < 0 && !curve) { give_back(hold ? "the level did not take" : lv_t ? "auto" : "no power daemon"); return; }
    int t = cpu_mc();
    if (t < 0) { give_back("no CPU temperature reading"); return; }   /* nothing is set without one */
    if (curve) {
        if (!curve_hi && t >= CURVE_HI) curve_hi = 1;
        else if (curve_hi && t < CURVE_LO) curve_hi = 0;
        want = curve_hi ? 2 : 1;
    }
    if (curve != curve_on) {
        curve_on = curve;
        if (curve) klog(KLOG_INFO, "sensors: auto is DeviOS's curve until the next restart (low; high from 70" DEG "C until under 60): "
                        "this BIOS does not take the fans back");
    }
    int ok = 1, mask = 0;
    for (int i = 0; i < nfan; i++) if (fan_vis[i]) { ok &= fan_rpm[i] >= 0; mask |= 1 << i; }
    if (!ok) {
        if (++bad >= 2) give_back("the fans stopped reading");
        return;
    }
    bad = 0;
    int change = want != fan_lvl, from = fan_lvl;
    if (fan_src == SRC_NCT) {
        if (change && from < 0) {          /* on the way to full: the outputs whose fan reads 0 on trial */
            char fl[64] = "";
            nct_try = 0;
            for (int i = 0, n = 0; i < nfan; i++)
                if (!fan_vis[i] && fan_rpm[i] == 0 && !(nct_taken >> i & 1)) {
                    nct_try |= 1 << i;
                    n = cat(fl, sizeof fl, n, "%sfan%d", n ? ", " : "", i + 1);
                }
            t_try = now;
            if (nct_try) klog(KLOG_INFO, "sensors: the outputs of %s (0 rpm) at full for 10 s: does a fan turn?", fl);
        }
        if (change || now - t_again >= AGAIN_MS) {
            t_again = now;
            int full = nct_full(mask | nct_try);
            if ((full & mask) != mask) { give_back("an output did not take full speed"); hold = 1; return; }
        }
        if (nct_try && now - t_try >= 10000) {
            char fy[64] = "", fn[64] = "";
            for (int i = 0, a = 0, c = 0; i < nfan; i++) {
                if (!(nct_try >> i & 1)) continue;
                if (fan_vis[i]) a = cat(fy, sizeof fy, a, "%sfan%d %d rpm", a ? ", " : "", i + 1, fan_rpm[i]);
                else { c = cat(fn, sizeof fn, c, "%sfan%d", c ? ", " : "", i + 1); nct_drop |= 1 << i; }
            }
            nct_try = 0;
            if (fy[0]) klog(KLOG_INFO, "sensors: a fan turns at full: %s; connected", fy);
            if (fn[0]) klog(KLOG_INFO, "sensors: no fan turns on the outputs of %s: their own settings back", fn);
        }
        if (nct_drop) nct_drop = nct_restore_mask(nct_drop);
        if (change) klog(KLOG_INFO, "sensors: board fans at full speed (mode %s%s, %d" DEG "C)", lv_mode,
                         th_on ? ", thermal failsafe" : lv_hot ? ", over temperature" : "", t / 1000);
        fan_lvl = want;
        return;
    }
    beat_fn b = fg_beat();
    if (!b) {
        if (!fg_warned++) klog(KLOG_WARN, "sensors: fan level %s waits for the core's fan guard (core patch r10)", lvl_nm[want]);
        return;
    }
    uint32_t fmask = 0;
    for (int i = 0; i < nfan; i++) if (fan_vis[i]) fmask |= 1u << fan_idx[i];
    int so = speed_only();
    if (so && !fg_said) {
        fg_said = 1;
        klog(KLOG_INFO, "sensors: the core's fan guard sets the fans high if this module stops (this BIOS does not take them back)");
    }
    /* the guard first: armed before the fans are ours.  Speed-only fans: no restore call for it, so high */
    b(so ? 0 : bios_on ? bios_on : en_cmd ? (uint32_t)en_cmd : 0, fmask);
    if (now - ovr_t0 > 30000) { ovr_t0 = now; overrides = 0; }
    int again = change || now - t_again >= AGAIN_MS;
    if (again) t_again = now;
    for (int i = 0; i < nfan; i++) {
        if (!fan_vis[i]) continue;
        int cur = st_ok[i] || change ? fan_state(fan_idx[i]) : -1;
        st_ok[i] = cur >= 0;
        if (change) at_set[i] = fan_rpm[i];   /* (a status that stops answering after this is judged by the speed) */
        if (cur == fan_tgt(i, want)) continue;
        if (cur >= 0) {                    /* the status answers: as before, set when it differs */
            if (fan_lvl == want) overrides++;
            dell_set(i, want);
            continue;
        }
        if (!change && again && got[i] > 0 && (fan_rpm[i] > got[i] + got[i] / 4 || fan_rpm[i] < got[i] - got[i] / 4)) drifts++;
        if (again) dell_set(i, want);
    }
    if (change) {
        klog(KLOG_INFO, "sensors: fans %s (mode %s%s, %d" DEG "C)", lvl_nm[want], lv_mode,
             th_on ? ", thermal failsafe" : lv_hot ? ", over temperature" : curve ? ", DeviOS's curve" :
             lv_man >= 0 && want > lv_man ? ", by temperature" : "", t / 1000);
        t_set = now;
        judge = 1;
        judge_from = from;
        drifts = 0;
        for (int i = 0; i < nfan; i++) got[i] = 0;
    }
    fan_lvl = want;
    if (judge && now - t_set >= JUDGE_MS) {
        judge = 0;
        int yes = 0, no = 0;
        char fl[96] = "";
        for (int i = 0, n = 0; i < nfan; i++) {
            if (!fan_vis[i] || st_ok[i]) continue;
            int f = followed(i, judge_from < 0 ? -1 : fan_tgt(i, judge_from), fan_tgt(i, want));
            yes += f == 1;
            no += f == 0;
            got[i] = fan_rpm[i];
            if (f != 0 && fan_rpm[i] > 0) lv_seen[i][fan_tgt(i, want)] = fan_rpm[i];   /* what this level gives */
            n = cat(fl, sizeof fl, n, "%sfan%d %d -> %d rpm", n ? ", " : "", fan_idx[i] + 1, at_set[i], fan_rpm[i]);
        }
        if (no && !yes) {
            klog(KLOG_WARN, "sensors: the fans did not follow level %s within 20 s (%s); back to the BIOS until the mode changes",
                 lvl_nm[want], fl);
            hold = 1;
            last_set = -1;                 /* where the BIOS stands is not known */
            give_back("the level did not take");
            return;
        }
        if (fl[0]) klog(KLOG_INFO, "sensors: level %s took (%s)", lvl_nm[want], fl);
    }
    if ((overrides >= 3 || drifts >= 3) && !bios_on && !bios_tried) {
        static const uint32_t pair[2][2] = { { 0x34A3, 0x35A3 }, { 0x30A3, 0x31A3 } };
        bios_tried = 1;
        for (int i = 0; i < 2 && !bios_on; i++)
            if (!smm(pair[i][0], 0, 0, 0)) bios_on = pair[i][1];
        if (bios_on) b(bios_on, fmask);
        klog(KLOG_INFO, "sensors: the BIOS keeps setting the fans back; %s", bios_on
             ? "its fan control is off while a manual mode runs" : "this model has no call to stop it, so the level is set again");
    }
}

static int mode_of(const char *mode)
{
    for (int i = 0; i < 5; i++) if (!strcmp(mode, mode_nm[i])) return i;
    return -1;
}

static int lvl_of(const char *l)
{
    for (int i = 0; i < 3; i++) if (!strcmp(l, lvl_nm[i])) return i;
    return -1;
}

/* what this machine offers: the board chip only what is safe if left stuck (the core's fan guard cannot reach it);
 * "off" only on a Dell desktop with a fan that is no CPU fan, where it is guarded by the temperature (dv-power: low from 60,
 * high from 70); the CPU fan stays at low there (cpu_fan) */
static int mode_ok(int m) { return fan_src == SRC_NCT ? m == 0 || m == 3 || m == 4 : 1; }
static int lvl_ok(int l) { return fan_src == SRC_NCT ? l == 2 : l > 0 || (dell_desk && stoppable()); }
#define EHOOK (-EOPNOTSUPP)                /* "needs the core's fan hook" */

/* a fan mode for the daemon: persist 1 the user's (kept in sensors.conf), 0 a power plan's */
int sensors_fan_mode_set(const char *mode, int persist)
{
    int m = mode_of(mode);
    if (m < 0) return -EINVAL;
    if (m && !fan_ctl) return -ENODEV;
    if (!mode_ok(m)) return EHOOK;
    post_fn post = (post_fn)(uintptr_t)mod_symbol("powerd_post");
    if (!post) return -ENOSYS;
    char ev[24];
    ksnprintf(ev, sizeof ev, "fan %s %s", mode_nm[m], persist ? "keep" : "plan");
    post(ev);
    return 0;
}
MOD_EXPORT(sensors_fan_mode_set)

/* the manual mode's level, for the daemon (kept in sensors.conf) */
static int fanlvl_set(const char *l)
{
    int v = lvl_of(l);
    if (v < 0) return -EINVAL;
    if (!fan_ctl) return -ENODEV;
    if (!lvl_ok(v)) return fan_src == SRC_NCT && v == 0 ? -EPERM : EHOOK;
    post_fn post = (post_fn)(uintptr_t)mod_symbol("powerd_post");
    if (!post) return -ENOSYS;
    char ev[24];
    ksnprintf(ev, sizeof ev, "fanlvl %s", lvl_nm[v]);
    post(ev);
    return 0;
}

/* the daemon: "level off|low|high|bios MODE HOT [MANUAL-LEVEL]" */
static int level_set(const char *c)
{
    int l = -2;
    for (int i = 0; i < 3; i++) if (!strncmp(c, lvl_nm[i], strlen(lvl_nm[i])) && c[strlen(lvl_nm[i])] == ' ') l = i;
    if (!strncmp(c, "bios ", 5)) l = -1;
    if (l == -2 || (l >= 0 && !fan_ctl)) return l == -2 ? -EINVAL : -ENODEV;
    const char *m = strchr(c, ' ') + 1;
    char nm[12], mn[8] = "";
    size_t k = 0;
    while (m[k] && m[k] != ' ' && k < sizeof nm - 1) { nm[k] = m[k]; k++; }
    nm[k] = 0;
    int mi = mode_of(nm);
    if (mi < 0) return -EINVAL;
    int hot = m[k] == ' ' && m[k + 1] == '1';
    if (m[k] == ' ' && m[k + 1] && m[k + 2] == ' ') {
        const char *q = m + k + 3;
        size_t j = 0;
        while (q[j] && q[j] != ' ' && q[j] != '\n' && j < sizeof mn - 1) { mn[j] = q[j]; j++; }
        mn[j] = 0;
    }
    int man = mi == 4 ? lvl_of(mn) : -1;
    /* the board chip: only full speed or its own; Dell's off only where offered (quiet's off stays the laptops') */
    if (l >= 0 && (!mode_ok(mi) || (fan_src == SRC_NCT && l != 2) || (mi == 4 && man == 0 && !lvl_ok(0)))) {
        if (!refused++) klog(KLOG_WARN, "sensors: fan mode %s%s%s is not offered here (%s); the %s keeps its own control", nm, man >= 0 ? " " : "",
                             man >= 0 ? lvl_nm[man] : "", fan_src == SRC_NCT ? "needs the core's fan hook" : "no off on this model",
                             fan_src == SRC_NCT ? "board" : "BIOS");
        l = -1;
    } else refused = 0;
    int was = lv_want;
    if (hold && (l != lv_want || strcmp(lv_mode, nm) || man != lv_man)) hold = 0;   /* a new choice: try again */
    lv_want = l;
    lv_hot = hot;
    lv_man = man;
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
    smi_da(&a, &b, &c, &d);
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
    if (!da_port) return;                 /* cpu0_scan: a Dell, SMIs allowed, on CPU 0 */
    if (!dell_laptop) {                   /* dell-laptop's rule: a desktop's BIOS may answer the call and have no such light */
        klog(KLOG_INFO, "lights: not a portable chassis: no keyboard light looked for");
        return;
    }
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
    b[0] = 0;
    if (c >= 0) n = cat(b, cap, n, "%d" DEG "C", (c + 500) / 1000);
    int nf = 0;
    for (int i = 0; i < nfan; i++) {
        if (!fan_vis[i] || fan_rpm[i] < 0) continue;
        n = cat(b, cap, n, nf ? "/%d" : (n ? " " DOT " %d" : "%d"), fan_rpm[i]);
        nf++;
    }
    if (nf) n = cat(b, cap, n, " rpm");
    int lifted = fan_lvl >= 0 && (th_on || lv_hot || (lv_man >= 0 && fan_lvl > lv_man));   /* the temperature overrides the choice */
    if (lifted) n = cat(b, cap, n, " (heat)");
    n = cat(b, cap, n, "\n");
    if (zen) {
        n = cat(b, cap, n, "CPU Tctl  %d.%d" DEG "C\n", t_ctl / 1000, (t_ctl < 0 ? -t_ctl : t_ctl) % 1000 / 100);
        if (zen_off)
            n = cat(b, cap, n, "CPU Tdie  %d.%d" DEG "C (Tctl - %d)\n", (t_ctl - zen_off) / 1000,
                    (t_ctl - zen_off < 0 ? zen_off - t_ctl : t_ctl - zen_off) % 1000 / 100, zen_off / 1000);
    }
    if (intel) {
        if (pkg_mc >= 0) n = cat(b, cap, n, "CPU package  %d" DEG "C\n", pkg_mc / 1000);
        int nc = 0, nb = 0;
        for (int k = 0; k < ncore; k++) {
            n = cat(b, cap, n, nc++ ? " %d%s" : "CPU cores  %d%s", core_mc[k] / 1000, core_busy[k] ? "*" : "");
            nb += core_busy[k];
        }
        if (nc) n = cat(b, cap, n, DEG "C (TjMax %d%s)", intel_tjmax, nb ? "; * busy, its last figure" : "");
        if (ic_never) n = cat(b, cap, n, "%s%d busy, no reading yet", nc ? ", " : "CPU cores  ", ic_never);
        if (nc || ic_never) n = cat(b, cap, n, "\n");
    }
    for (int i = 0; i < ndt; i++)
        if (dt_val[i] >= 0) n = cat(b, cap, n, "%s (Dell)  %d" DEG "C\n", dt_name(dt_type[i]), dt_val[i] / 1000);
    for (int i = 0; ite_ix && i < 3; i++)
        if (ite_t[i] != ITE_NONE)
            n = cat(b, cap, n, "%s (IT%04x temp%d, %s)  %d" DEG "C\n", i == ite_cpu ? "CPU" : "Board", ite_id, i + 1, ite_ty_nm(ite_ty[i]), ite_t[i] / 1000);
    for (int i = 0; i < nfan; i++) {                /* "Processor Fan (fan 1)  1004 rpm"; a fan without a name: "Fan 1  1004 rpm" */
        if (!fan_vis[i]) continue;
        if (fan_lab[i]) n = cat(b, cap, n, "%s (fan %d)  ", fan_lab[i], fan_idx[i] + 1);
        else n = cat(b, cap, n, "Fan %d  ", fan_idx[i] + 1);
        n = fan_rpm[i] >= 0 ? cat(b, cap, n, "%d rpm\n", fan_rpm[i]) : cat(b, cap, n, "no reading\n");
    }
    int dv = fan_src == SRC_DELL && ctl_used && speed_only();   /* this BIOS has not had the fans since a level */
    const char *own = fan_src == SRC_NCT ? " (the board's)" : dv ? " (let go at high)" : " (the BIOS's)";
    if (fan_ctl && curve_on && fan_lvl >= 0)
        n = cat(b, cap, n, "Fans: auto (DeviOS, until the next restart): %s\n", lvl_nm[fan_lvl]);
    else if (fan_ctl) {
        const char *kept = 0;                       /* level off: the CPU fan that stays at low */
        for (int i = 0; fan_lvl == 0 && i < nfan && !kept; i++) if (fan_vis[i] && cpu_fan(i)) kept = fan_lab[i] ? fan_lab[i] : "the CPU fan";
        n = cat(b, cap, n, "Fans: %s%s%s%s%s%s%s%s\n", lv_mode, lv_man >= 0 ? " " : "", lv_man >= 0 ? lvl_nm[lv_man] : "",
                fan_lvl >= 0 ? " (" : hold ? " (the level did not take; the BIOS's)" : own, fan_lvl >= 0 ? lvl_nm[fan_lvl] : "",
                kept ? "; " : "", kept ? kept : "", fan_lvl >= 0 ? (kept ? " at low)" : lifted ? ", by temperature)" : ")") : "");
    }
    else if (nfan)
        n = fan_src == SRC_ITE ? cat(b, cap, n, "Fans: the board's own control (IT%04x; DeviOS only reads them)\n", ite_id)
                               : cat(b, cap, n, "Fans: %s\n", fan_src == SRC_NCT ? "the board's own control (NCT6791D)" : "the BIOS's own control");
    if (kbd) n = cat(b, cap, n, "Keyboard light  %d of %d, timeout %d s\n", kbd_level(), kbd_max(), kbd_timeout_s());
    if (cpu_src()[0]) n = cat(b, cap, n, "@cpu %s\n", cpu_src());
    if (nfan) n = cat(b, cap, n, "@fanchip %s\n", src_chip[fan_src]);
    if (fan_ctl) {   /* the mode, the level now, over temperature, the manual level, the power daemon's word is fresh; what is offered */
        n = cat(b, cap, n, "@fan %s %s %d %s %d\n", lv_mode, fan_lvl >= 0 ? lvl_nm[fan_lvl] : "bios", lifted, lv_man >= 0 ? lvl_nm[lv_man] : "-",
                lv_t && clock_ms() - lv_t <= LEASE_MS);
        n = cat(b, cap, n, "@fanmodes");
        for (int m = 0; m < 5; m++) if (mode_ok(m)) n = cat(b, cap, n, " %s", mode_nm[m]);
        n = cat(b, cap, n, "\n@fanlevels");
        for (int l = 0; l < 3; l++) if (lvl_ok(l)) n = cat(b, cap, n, " %s", lvl_nm[l]);
        n = cat(b, cap, n, "\n");
        if (fan_lvl >= 0) {                        /* each fan's level now ("1=low 2=off": a CPU fan is never off) */
            n = cat(b, cap, n, "@fanlevel");
            for (int i = 0; i < nfan; i++) if (fan_vis[i]) n = cat(b, cap, n, " %d=%s", fan_idx[i] + 1, lvl_nm[fan_tgt(i, fan_lvl)]);
            n = cat(b, cap, n, "\n");
        }
        if (dv) n = cat(b, cap, n, "@fanauto devios\n");           /* who runs the fans on auto: DeviOS's curve, the board, else the BIOS */
        else if (fan_src == SRC_NCT) n = cat(b, cap, n, "@fanauto board\n");
    }
    if (kbd) n = cat(b, cap, n, "@kbd %d %d %d %d\n", kbd_level(), kbd_max(), kbd_timeout_s(), kbd_units != 0);
    return n;
}

static void publish(void);

static int s_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (now < next_ms) return 0;
    next_ms = now + 2000;
    cpu0_scan();                           /* the poller runs on CPU 0: the Dell part, when the probe ran elsewhere */
    if (kbd_pend && smp_cpu_index() == 0) { kbd_pend = 0; kbd_set(kbd_pl, kbd_pt); kbd_pl = kbd_pt = -1; }
    sample();
    therm_fn th = (therm_fn)(uintptr_t)mod_symbol("thermal_sample");
    if (th) th_on = th(cpu_mc());          /* the core's failsafe sees every reading */
    fan_control();
    publish();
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

/* the files: 0 /proc/sensors, 1 name, 2/3 temp1 (the CPU figure), 16 + i fan i, 32/48 + slot a core's label/reading, 64 + i fan i's name */
static ssize_t f_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    char b[1024];
    int id = (int)(uintptr_t)ctx, len;
    if (id == 0) len = text(b, sizeof b);                                   /* /proc/sensors */
    else if (id == 1) len = ksnprintf(b, sizeof b, "devios_sensors\n");     /* name */
    else if (id == 2) len = ksnprintf(b, sizeof b, zen ? "Tctl\n" : intel ? (intel_pkg ? "Package\n" : "Core\n") : "CPU\n");
    else if (id == 3) len = ksnprintf(b, sizeof b, "%d\n", cpu_mc());
    else if (id >= 16 && id < 16 + MAXFAN) {           /* no reading: an error, as Linux's, never a 0 rpm that looks stopped */
        if (fan_rpm[id - 16] < 0) return -EIO;
        len = ksnprintf(b, sizeof b, "%d\n", fan_rpm[id - 16]);
    } else if (id >= 64 && id < 64 + MAXFAN) len = ksnprintf(b, sizeof b, "%s\n", fan_lab[id - 64] ? fan_lab[id - 64] : "");
    else if (id >= 32 && id < 48) len = ksnprintf(b, sizeof b, "Core %d\n", pub_core_no[id - 32]);
    else if (id >= 48 && id < 64) {
        int t = -1;
        for (int k = 0; k < ncore; k++) if (core_no[k] == pub_core_no[id - 48]) t = core_mc[k];
        len = ksnprintf(b, sizeof b, "%d\n", t);
    } else len = 0;
    if (len > (int)sizeof b - 1) len = (int)sizeof b - 1;
    return give(b, len, buf, n, off);
}
/* /proc/sensors takes "fan MODE" (kept), "plan MODE" (not kept), "fanlvl off|low|high" (the manual mode's, kept),
 * "kbd LEVEL", "kbdtimeout SECONDS", and from the power daemon "level off|low|high|bios MODE HOT [MANUAL-LEVEL]" */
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
    else if (!strncmp(c, "fanlvl ", 7)) r = fanlvl_set(c + 7);
    return r ? r : (ssize_t)n;
}
static const struct vfs_node_ops f_ops = { .read = f_read, .write = f_write };

static void print_detail(void)
{
    char b[1024];
    if (smp_cpu_index() == 0) sample();    /* elsewhere: the poller's last pass (2 s at most) */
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
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "fan")) {
        int r = argc == 4 && !strcmp(argv[2], "manual") ? fanlvl_set(argv[3]) : argc == 3 ? sensors_fan_mode_set(argv[2], 1) : -EINVAL;
        if (r) {
            p_printf("sensors: fan modes:");
            for (int m = 0; m < 5; m++) if (mode_ok(m)) p_printf(" %s", mode_nm[m]);
            p_printf(", manual levels:");
            for (int l = 0; l < 3; l++) if (lvl_ok(l)) p_printf(" %s", lvl_nm[l]);
            p_printf("%s\n", r == -ENODEV ? " (no fans to control here)" : r == -ENOSYS ? " (this core has no power daemon to set them)" :
                     r == EHOOK ? " (that one needs the core's fan hook: on this board a panic or shutdown could not give the fans back)" :
                     r == -EPERM ? " (never off on this board)" : "");
            return 1;
        }
        p_printf("sensors: fan mode %s%s%s asked of the power daemon\n", argv[2], argc == 4 ? " " : "", argc == 4 ? argv[3] : "");
    } else if (argc == 3 && !strcmp(argv[1], "hot")) {
        int c = (int)kstrtol(argv[2], 0, 10);
        post_fn post = (post_fn)(uintptr_t)mod_symbol("powerd_post");
        if (c < 50 || c > 90 || !post) { p_printf("sensors: hot takes 50 to 90 (degrees C; for tests, not kept)\n"); return 1; }
        char ev[16];
        ksnprintf(ev, sizeof ev, "hot %d", c);
        post(ev);
    } else if (argc != 1) {
        p_printf("usage: sensors [fan auto|quiet|normal|max|manual [off|low|high]]\n");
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
static void node(const char *name, int id)
{
    char p[64];
    ksnprintf(p, sizeof p, "/sys/class/hwmon/hwmon0/%s", name);
    vfs_synth_node_mod(p, S_IFREG | 0444, 0, &f_ops, (void *)(uintptr_t)id, self_m);
}

/* the hwmon files of what reads by now (a Dell's part and the cores come at the first pass on CPU 0, a fan once it turns) */
static void publish(void)
{
    char p[32];
    if (!pub_temp && cpu_mc() >= 0) {
        pub_temp = 1;
        node("temp1_label", 2);
        node("temp1_input", 3);
    }
    for (int k = 0; k < ncore && npub_core < 16; k++) {
        int j = 0;
        while (j < npub_core && pub_core_no[j] != core_no[k]) j++;
        if (j < npub_core || core_mc[k] < 0) continue;
        pub_core_no[npub_core] = core_no[k];
        ksnprintf(p, sizeof p, "temp%d_label", npub_core + 2);
        node(p, 32 + npub_core);
        ksnprintf(p, sizeof p, "temp%d_input", npub_core + 2);
        node(p, 48 + npub_core);
        npub_core++;
    }
    for (int i = 0; i < nfan; i++) {
        if (!fan_vis[i] || fan_pub[i]) continue;
        fan_pub[i] = 1;
        ksnprintf(p, sizeof p, "fan%d_input", fan_idx[i] + 1);
        node(p, 16 + i);
        if (!fan_lab[i]) continue;
        ksnprintf(p, sizeof p, "fan%d_label", fan_idx[i] + 1);
        node(p, 64 + i);
    }
}

static int s_probe(struct module *self, const struct pci_dev *d)
{
    if (hb || d->bus || d->dev || d->fn) return -ENODEV;
    hb = d;
    self_m = self;
    uint32_t r[4];
    cpuid4(1, r);
    hyper = (int)(r[2] >> 31 & 1);
    for (int i = 0; i < pci_count() && !dell_pci; i++) dell_pci = pci_get(i)->subsys_vendor == 0x1028;
    zen_probe();
    intel_probe();
    if (!dell_pci && !hyper && !kcmdline_has("sensors.sio=0")) {
        nct_start();
        if (!nct_ix) ite_start();
    }
    if (!zen && !intel && !dell_pci && !nct_ix && !ite_ix) {
        hb = 0;
        klog(KLOG_INFO, "sensors: none here");
        return -ENODEV;
    }
    if (zen) klog(KLOG_INFO, "sensors: cpu %s%s", cpu_what, zen_off ? " (with a Tdie offset)" : "");
    if (intel) klog(KLOG_INFO, "sensors: cpu %s; digital thermal sensor per core%s", cpu_what, intel_pkg ? " and package" : "");
    if (dell_pci && smp_cpu_index() != 0)
        klog(KLOG_INFO, "sensors: bound on CPU %d: the Dell SMM part comes with the first pass on CPU 0", smp_cpu_index());
    cpu0_scan();
    sample();
    vfs_synth_node_mod("/proc/sensors", S_IFREG | 0644, 0, &f_ops, (void *)(uintptr_t)0, self);
    node("name", 1);
    publish();
    ptext_add(&sensors_file, self);
    ptext_add(&lights_file, self);
    mod_poller_add(self, s_poll, 0);
    return 0;
}

static void s_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    give_back_how("unload", 0);
    hb = 0;
}

static void s_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    give_back_how("unload", 0);
}

MOD_INFO_BEGIN("sensors", "2.2", "CPU temperature and fans (Dell SMM, NCT6791D, IT8721F)")
    .npci = 1, .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x06, 0x00 } },
    .probe = s_probe, .remove = s_remove, .exit = s_exit,
MOD_INFO_END
