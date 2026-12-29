// SPDX-License-Identifier: GPL-2.0-or-later
/* Follows Linux's it87 (Copyright (C) 2001 Chris Gauthron, 2005-2010 Jean Delvare). */
/* sensors_ite.c -- part of the module "sensors" (included by sensors.c):
 * Reading writes nothing on the chip but the steps a reading needs (the key,
 * the logical device, the exit), each put back as it was.  Control (below,
 * "step 2") writes only two registers of each output it takes, saved first.
 *
 * The register map follows Linux's drivers/hwmon/it87.c (GPL-2.0; read from
 * the v6.12 tag); this file is GPL-2.0 for that reason:
 *   - the chip: at the config port 0x2E, else 0x4E: enter with 0x87 0x01
 *     0x55 0x55 (0x55 0xAA at 0x4E), the id in registers 0x20/0x21; only
 *     0x8721 (IT8721F, IT8758E) and 0x8728 (IT8728F) go on, the chips whose
 *     registers below are the same and need no bank.  Leave: 0x02 to
 *     register 0x02;
 *   - the monitor: logical device 0x04 (selected through register 0x07, the
 *     one selected before put back), its address in 0x60/0x61 (aligned to 8;
 *     the index port is address + 5, the data port + 6), its enable bit 0 of
 *     0x30.  One that is off is left so and not read;
 *   - the fans: the tachometers that are on (register 0x13 bits 4-6 fans 1-3,
 *     0x0C bits 4/5 fans 4/5); a 16-bit count from 0x0D-0x0F with 0x18-0x1A
 *     (fans 1-3, when 0x0C bits 0-2 say so; else 8 bits with the divisor of
 *     0x0B) and 0x80/0x81, 0x82/0x83 (fans 4/5): rpm = 1350000 / (count * 2);
 *     a full count is a fan that stands still, 0 no reading;
 *   - the temperatures: 0x29-0x2B, whole degrees, signed; register 0x51 says
 *     what each is: bits 7-6 = N + 1 the CPU's own figure over AMD's TSI or
 *     Intel's PECI, bit N a thermal diode, bit N + 3 a thermistor, none: off.
 * Not on a Dell, nor under a hypervisor, nor with sensors.sio=0; tried only
 * when no NCT6791D answered.
 * The fans' names: fan1 "CPU Fan" (the board's CPU_FAN header:
 * "Chassis Fan"; fans 3-5 have none. Bit 19: minus 49), as Linux's
 * k10temp reads it. */

#define ITE_LD_EC     0x04
#define ITE_NFAN      5

static uint16_t ite_port, ite_ix, ite_id;
static uint8_t ite_g27, ite_g29;           /* the global pin registers: 0x27 bit 6 PWM3 is a GPIO, 0x29 bit 1 PWM2 is one */
static int ite_t[3], ite_ty[3], ite_cpu = -1;   /* m degC (ITE_NONE none); 0 off, 3 diode, 4 thermistor, 6 the CPU's own; which is the CPU */
#define ITE_NONE (-1000000)

static void ite_enter(uint16_t p) { outb(p, 0x87); outb(p, 0x01); outb(p, 0x55); outb(p, p == 0x4E ? 0xAA : 0x55); }
static void ite_leave(uint16_t p) { outb(p, 0x02); outb((uint16_t)(p + 1), 0x02); }

static void ite_probe(void)
{
    static const uint16_t ports[2] = { 0x2E, 0x4E };
    for (int i = 0; i < 2; i++) {
        uint16_t p = ports[i];
        ite_enter(p);
        uint16_t id = (uint16_t)(sio_in(p, SIO_DEVID) << 8 | sio_in(p, SIO_DEVID + 1));
        if (id == 0xFFFF) continue;                     /* nothing took the key: nothing to leave */
        if (id != 0x8721 && id != 0x8728) {
            ite_leave(p);
            if ((id >> 8) == 0x87 || (id >> 8) == 0x86) klog(KLOG_INFO, "sensors: the Super I/O at %#x is an ITE IT%04x: not one DeviOS reads, left alone", p, id);
            continue;
        }
        uint8_t was = sio_in(p, SIO_LDSEL);
        sio_select(p, ITE_LD_EC);
        uint16_t a = (uint16_t)((sio_in(p, SIO_ADDR) << 8 | sio_in(p, SIO_ADDR + 1)) & ~7);
        uint8_t en = sio_in(p, SIO_ENABLE);
        ite_g27 = sio_in(p, 0x27);                      /* global registers: any logical device */
        ite_g29 = sio_in(p, 0x29);
        sio_select(p, was);
        ite_leave(p);
        if (!a || a >= 0xFFF0 || !(en & 1)) {
            klog(KLOG_INFO, "sensors: ITE IT%04x at %#x: its monitor is %s; not read", id, p, !a || a >= 0xFFF0 ? "at no address" : "switched off");
            return;
        }
        ite_port = p;
        ite_id = id;
        ite_ix = (uint16_t)(a + 5);
        return;
    }
}

static uint8_t ite_in(uint8_t reg)
{
    outb(ite_ix, reg);
    return inb((uint16_t)(ite_ix + 1));
}

/* an FX's own Tctl (family 15h, models 00h-5Fh: PCI 00:18.3 register 0xA4, as k10temp; no -49 range on these) */
static const struct pci_dev *fx_f3;
static int fx_t = -1;                     /* m degC; -1 none */

static void fx_probe(void)
{
    uint32_t r[4];
    cpuid4(0, r);
    if (r[1] != 0x68747541) return;                       /* "AuthenticAMD" */
    cpuid4(1, r);
    int fam = (int)(r[0] >> 8 & 15), model = (int)(r[0] >> 4 & 15) | (int)(r[0] >> 16 & 15) << 4;
    if (fam == 15) fam += (int)(r[0] >> 20 & 255);
    if (fam != 0x15 || model >= 0x60) return;
    for (int i = 0; i < pci_count() && !fx_f3; i++) {
        const struct pci_dev *d = pci_get(i);
        if (d && d->bus == 0 && d->dev == 0x18 && d->fn == 3 && d->vendor == 0x1022) fx_f3 = d;
    }
}

static int fx_read(void)
{
    uint32_t v = pci_read32(fx_f3, 0xA4);
    int t = (int)(v >> 21) * 125;
    return v == 0xFFFFFFFF || t > 125000 ? -1 : t;
}

/* one pass: each fan's rpm into r[] (-1 no reading or its tachometer off), the temperatures into ite_t */
static void ite_read(int r[ITE_NFAN])
{
    static const uint8_t lo[ITE_NFAN] = { 0x0D, 0x0E, 0x0F, 0x80, 0x82 }, hi[ITE_NFAN] = { 0x18, 0x19, 0x1A, 0x81, 0x83 };
    uint8_t ctl = ite_in(0x13), f16 = ite_in(0x0C), dv = ite_in(0x0B), ty = ite_in(0x51);
    int on = ctl >> 4 & 7;
    if (f16 & 0x10) on |= 1 << 3;
    if (f16 & 0x20) on |= 1 << 4;
    for (int i = 0; i < ITE_NFAN; i++) {
        r[i] = -1;
        if (!(on >> i & 1)) continue;
        if (i >= 3 || (f16 >> i & 1)) {
            int v = ite_in(lo[i]) | ite_in(hi[i]) << 8;
            r[i] = !v ? -1 : v == 0xFFFF ? 0 : 1350000 / (v * 2);
        } else {
            int d = i == 0 ? 1 << (dv & 7) : i == 1 ? 1 << (dv >> 3 & 7) : (dv & 0x40) ? 8 : 2, v = ite_in(lo[i]);
            r[i] = !v ? -1 : v == 0xFF ? 0 : 1350000 / (v * d);
        }
    }
    for (int i = 0; i < 3; i++) {
        ite_ty[i] = (ty >> 6) == i + 1 ? 6 : (ty >> i & 1) ? 3 : (ty >> (i + 3) & 1) ? 4 : 0;
        int t = (int8_t)ite_in((uint8_t)(0x29 + i));
        ite_t[i] = ite_ty[i] && t > -60 && t < 127 ? t * 1000 : ITE_NONE;
    }
    if (fx_f3) fx_t = fx_read();
}

static const char *ite_ty_nm(int t) { return t == 6 ? "the CPU's own" : t == 3 ? "thermal diode" : t == 4 ? "thermistor" : "off"; }

/* ---- step 2 (itefans): DeviOS sets the fans, as Linux's it87 drives an IT8721F / IT8728F ("newer autopwm" chips):
 *   - register 0x13 bits 0-2: output n in SmartGuardian (PWM) mode, else in on/off mode (0x14 bit n on);
 *   - 0x14 bit 7: the outputs' polarity, 1 active high ((0x14 & 0x87) == 0 is Linux's "broken BIOS defaults");
 *   - 0x15-0x17, output n's control: bit 7 automatic (the chip's own curve), bits 0-1 the temperature it follows;
 *     bit 7 clear: software mode, the duty in 0x63 / 0x6B / 0x73 (8 bits, 255 full);
 *   - its curve, 0x60 + 8n: +0 the off temperature, +1 the start temperature, +2 the full-speed temperature, +3 the start
 *     duty (the very register that is the software duty), +4 the slope (bits 0-6, in 1/8 duty steps a degree), +5 the
 *     hysteresis.  In automatic mode Linux writes no duty (it87.c's set_pwm: "read-only" there);
 *   - the pins: global register 0x27 bit 6 set, PWM3 is a GPIO; 0x29 bit 1, PWM2 is one.
 * DeviOS takes an output only when it is in SmartGuardian mode, automatic (the board's curve) and active high, with its own
 * fan turning at the start; sensors.itefan=0 on the command line: read only.  It writes nothing but each taken output's
 * control (bit 7 cleared, the rest as the board left it) and its duty: low 40%, high 100%; never under 30%.  Before the
 * first write the board's control, duty and curve of every output are saved (also in ITE_FILE, on tmpfs, for the instance
 * after a crash: it puts them back before anything else); each write is read back, and one that does not read back so
 * gives every output its own settings back and leaves the fans to the board until the fan mode changes.  Taking: the mode
 * first, then the duty; giving back: the saved duty (still in software mode, so it takes), then the saved control.
 * Back to the board: auto, unload, a shutdown (power_stopping), no CPU reading, no power daemon, a fan of DeviOS's that
 * reads 0 rpm, the fans not following a level within 20 s.  85 C on the CPU or a board sensor: full speed whatever the
 * level (until under 80).  A crash restart finds ITE_FILE; without it an output in software mode at exactly DeviOS's
 * low (102) is DeviOS's left behind: its automatic mode back, its curve kept (start duty 40%).
 * `sensors curve learn`: the board's curve from the saved registers, and each taken fan's speed at 100, 85, 70, 55, 40
 * and 30% (each step held until the speed settles, 6 s at most), into /var/lib/devios/fancurves.json. */
#define ITE_NOUT    3
#define ITE_LOW     102
#define ITE_FULL    255
#define ITE_FLOOR   77
#define ITE_HOT     85000
#define ITE_FILE    "/tmp/.sensors-it87"
#define ITE_CURVES  "/var/lib/devios/fancurves.json"
static const uint8_t ite_rctl[ITE_NOUT] = { 0x15, 0x16, 0x17 }, ite_rduty[ITE_NOUT] = { 0x63, 0x6B, 0x73 };
static uint8_t ite_r13, ite_r14;
static uint8_t ite_sv_ctl[ITE_NOUT], ite_sv_duty[ITE_NOUT], ite_sv_crv[ITE_NOUT][6];   /* the board's own */
static int ite_mask, ite_taken, ite_hot_on, ite_fail[ITE_NOUT], ite_down;
static int ite_judge, ite_jfrom, ite_at[ITE_NOUT], ite_seen[ITE_NOUT][3];
static char ite_why[112];                 /* why the chip is read only */
static uint64_t ite_t_again, ite_t_set;
static void give_back(const char *why);   /* sensors.c */
static int cpu_mc(void);

static void ite_out(uint8_t reg, uint8_t v) { outb(ite_ix, reg); outb((uint16_t)(ite_ix + 1), v); }
static int ite_pct(int d) { return (d * 100 + 127) / 255; }
static int ite_present(int n) { return n == 0 || (n == 1 && !(ite_g29 & 2)) || (n == 2 && !(ite_g27 & 0x40)); }

/* "it87 ID INDEXPORT MASK CTL0 DUTY0 CTL1 DUTY1 CTL2 DUTY2" */
static int ite_file_save(int mask)
{
    char b[80];
    int n = ksnprintf(b, sizeof b, "it87 %x %x %d %d %d %d %d %d %d\n", ite_id, ite_ix, mask,
                      ite_sv_ctl[0], ite_sv_duty[0], ite_sv_ctl[1], ite_sv_duty[1], ite_sv_ctl[2], ite_sv_duty[2]);
    return vfs_write_all(ITE_FILE, b, (size_t)n);
}

static int ite_file_load(void)            /* the mask of outputs whose saved settings it holds (into ite_sv_*); 0 none */
{
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(ITE_FILE, &d, &len, 256) || !d) return 0;
    long v[9];
    char *p = (char *)d, *e;
    int ok = len > 5 && !strncmp(p, "it87 ", 5);
    p += 5;
    for (int i = 0; ok && i < 9; i++) {
        v[i] = kstrtol(p, &e, i < 2 ? 16 : 10);
        ok = e != p && v[i] >= 0;
        p = e;
    }
    kmfree(d);
    if (!ok || v[0] != ite_id || v[1] != ite_ix || v[2] < 1 || v[2] > 7) return 0;
    for (int n = 0; n < ITE_NOUT; n++) {
        if (v[3 + 2 * n] > 255 || v[4 + 2 * n] > 255) return 0;
        ite_sv_ctl[n] = (uint8_t)v[3 + 2 * n];
        ite_sv_duty[n] = (uint8_t)v[4 + 2 * n];
    }
    return (int)v[2];
}

/* the taken outputs back to the board's saved settings; one that does not read back so keeps its bit: again at the next
 * pass.  The mask of those not back (0: all back, ITE_FILE gone) */
static int ite_restore(void)
{
    for (int n = 0; n < ITE_NOUT; n++) {
        if (!(ite_taken >> n & 1)) continue;
        uint8_t c = ite_in(ite_rctl[n]), d;
        if (!(c & 0x80)) ite_out(ite_rduty[n], ite_sv_duty[n]);   /* the duty only in software mode (where it takes) */
        if (c != ite_sv_ctl[n]) ite_out(ite_rctl[n], ite_sv_ctl[n]);
        c = ite_in(ite_rctl[n]);
        d = ite_in(ite_rduty[n]);
        if (c == ite_sv_ctl[n] && ((c & 0x80) || d == ite_sv_duty[n])) {   /* automatic: the chip may show its own duty there */
            ite_taken &= ~(1 << n);
            ite_fail[n] = 0;
            continue;
        }
        if (ite_fail[n]++ % 30 == 0)
            klog(KLOG_WARN, "sensors: fan%d's output reads control %#x, duty %d, not the board's %#x, %d: tried again every 2 s", n + 1, c, d,
                 ite_sv_ctl[n], ite_sv_duty[n]);
    }
    if (!ite_taken) vfs_unlink(ITE_FILE);
    return ite_taken;
}

/* every output DeviOS may set at duty (the new ones saved first, in ITE_FILE too); 0, or -1 with err said */
static int ite_set(int duty, char *err, size_t cap)
{
    if (duty < ITE_FLOOR) duty = ITE_FLOOR;
    int add = ite_mask & ~ite_taken;
    if (add) {
        for (int n = 0; n < ITE_NOUT; n++) {
            if (!(add >> n & 1)) continue;
            uint8_t c = ite_in(ite_rctl[n]);     /* still the board's automatic mode as saved at the start (its duty register, the */
            if (c != ite_sv_ctl[n]) {            /* curve's start, is not read again: in that mode a chip may show its own duty there) */
                ksnprintf(err, cap, "fan%d's output reads control %#x, not the board's automatic %#x", n + 1, c, ite_sv_ctl[n]);
                return -1;
            }
        }
        if (ite_file_save(ite_taken | add)) {
            ksnprintf(err, cap, "the board's fan settings could not be kept in %s", ITE_FILE);
            return -1;
        }
        ite_taken |= add;
    }
    for (int n = 0; n < ITE_NOUT; n++) {
        if (!(ite_mask >> n & 1)) continue;
        uint8_t mc = (uint8_t)(ite_sv_ctl[n] & 0x7F), c = ite_in(ite_rctl[n]), d = ite_in(ite_rduty[n]);
        if (c == mc && d == duty) continue;
        if (c != mc) {
            ite_out(ite_rctl[n], mc);
            c = ite_in(ite_rctl[n]);
        }
        if (c == mc) ite_out(ite_rduty[n], (uint8_t)duty);       /* never a duty while the output is still automatic */
        d = ite_in(ite_rduty[n]);
        if (c != mc || d != duty) {
            ksnprintf(err, cap, "fan%d's output reads control %#x, duty %d after %#x, %d were written", n + 1, c, d, mc, duty);
            return -1;
        }
    }
    return 0;
}

/* the level for this chip: full from 85 C on the CPU or a board sensor (until under 80), whatever was asked; off is low
 * (no fan of this chip is ever stopped) */
static int ite_want(int want, int cpu)
{
    int top = cpu > fx_t ? cpu : fx_t;
    for (int i = 0; i < 3; i++) if (ite_t[i] != ITE_NONE && ite_t[i] > top) top = ite_t[i];
    if (!ite_hot_on && top >= ITE_HOT) {
        ite_hot_on = 1;
        klog(KLOG_WARN, "sensors: %d" DEG "C on the IT%04x's sensors: its fans at full speed until under 80", top / 1000, ite_id);
    } else if (ite_hot_on && top < ITE_HOT - 5000) ite_hot_on = 0;
    if (ite_hot_on) return 2;
    return want == 0 ? 1 : want;
}

/* did fan n follow the change a -> b (levels, -1 the board's)?  1 yes, 0 no, -1 not to be judged: only a change up to high,
 * or down from it, shows in the speed; a fan already at the speed that level gave it before is not judged */
static int ite_followed(int n, int a, int b)
{
    int r0 = ite_at[n], r = fan_rpm[n], seen = b >= 0 ? ite_seen[n][b] : 0;
    if (r < 0 || r0 <= 0 || b < 0) return -1;
    if (b == 2 && a != 2) return seen && r0 >= seen - seen / 10 ? -1 : r >= r0 + r0 / 10 && r >= r0 + 100;
    if (a == 2 && b < 2) return seen && r0 <= seen + seen / 10 ? -1 : r <= r0 - r0 / 10 && r <= r0 - 100;
    return -1;
}

/* fan_control's part for this chip (every 2 s, after the common checks): 0 the level is set (fan_lvl = want), 1 the board's
 * settings back and the fans left to it until the mode changes (*why) */
static int ite_control(int want, int t, uint64_t now, const char *mode, const char **why)
{
    static char err[128];
    int change = want != fan_lvl, from = fan_lvl, duty = want == 2 ? ITE_FULL : ITE_LOW;
    for (int n = 0; n < ITE_NOUT; n++)
        if ((ite_taken >> n & 1) && fan_rpm[n] == 0 && fan_lvl >= 0) {
            ksnprintf(err, sizeof err, "fan%d reads 0 rpm at %d%%", n + 1, ite_pct(ite_in(ite_rduty[n])));
            *why = err;
            return 1;
        }
    if (change || now - ite_t_again >= 30000) {
        ite_t_again = now;
        if (ite_set(duty, err, sizeof err)) {
            if (!ite_taken && fan_lvl < 0)       /* nothing to give back, so give_back says nothing: said here */
                klog(KLOG_WARN, "sensors: %s; the board keeps the fans until the fan mode changes", err);
            *why = err;
            return 1;
        }
    }
    if (change) {
        char fl[48] = "";
        for (int n = 0, k = 0; n < ITE_NOUT; n++) if (ite_mask >> n & 1) k = cat(fl, sizeof fl, k, "%sfan%d", k ? ", " : "", n + 1);
        klog(KLOG_INFO, "sensors: IT%04x fans %s (%d%%: %s; mode %s%s, %d" DEG "C)", ite_id, want == 2 ? "high" : "low", ite_pct(duty), fl, mode,
             th_on ? ", thermal failsafe" : ite_hot_on ? ", a sensor at 85" DEG "C" : lv_hot ? ", over temperature" : "", t / 1000);
        for (int n = 0; n < ITE_NOUT; n++) ite_at[n] = fan_rpm[n];
        ite_judge = 1;
        ite_jfrom = from;
        ite_t_set = now;
    }
    if (ite_judge && now - ite_t_set >= 20000) {
        ite_judge = 0;
        int yes = 0, no = 0;
        char fl[96] = "";
        for (int n = 0, k = 0; n < ITE_NOUT; n++) {
            if (!(ite_mask >> n & 1)) continue;
            int f = ite_followed(n, ite_jfrom, want);
            yes += f == 1;
            no += f == 0;
            if (f != 0 && fan_rpm[n] > 0) ite_seen[n][want] = fan_rpm[n];
            k = cat(fl, sizeof fl, k, "%sfan%d %d -> %d rpm", k ? ", " : "", n + 1, ite_at[n], fan_rpm[n]);
        }
        if (no && !yes) {
            ksnprintf(err, sizeof err, "the fans did not follow level %s within 20 s (%s)", want == 2 ? "high" : "low", fl);
            *why = err;
            return 1;
        }
    }
    return 0;
}

/* ---- the fan curves: the board's from the saved registers, each fan's speed by duty measured */
static const int ite_lpct[6] = { 100, 85, 70, 55, 40, 30 };
static int ite_learn, ite_learn_req, ite_lstep, ite_lpass, ite_lprev[ITE_NOUT], ite_lrpm[ITE_NOUT][6], ite_lhave;
static char ite_lmsg[200];
static uint64_t ite_lt;

/* the board's curve for output n: (temperature C, duty %) points; their count (0: not an automatic output) */
static int ite_curve_pts(int n, int pt[4][2])
{
    if (!(ite_sv_ctl[n] & 0x80) || !(ite_r13 >> n & 1) || !ite_present(n)) return 0;
    const uint8_t *a = ite_sv_crv[n];
    int start = (int8_t)a[1], full = (int8_t)a[2], s0 = ite_sv_duty[n], slope = a[4] & 0x7F, k = 0;
    pt[k][0] = start; pt[k][1] = ite_pct(s0); k++;
    if (slope) {
        int t100 = start + ((255 - s0) * 8 + slope - 1) / slope;
        if (t100 < full) { pt[k][0] = t100; pt[k][1] = 100; k++; }
        else if (full > start) {
            int d = s0 + slope * (full - start) / 8;
            pt[k][0] = full; pt[k][1] = ite_pct(d > 255 ? 255 : d); k++;
        }
    }
    if (pt[k - 1][1] != 100) { pt[k][0] = full; pt[k][1] = 100; k++; }
    return k;
}

static int ite_json(char *b, size_t cap)
{
    char host[32] = "", when[24] = "";
    void *d = 0;
    size_t len = 0;
    if (!vfs_read_all("/etc/hostname", &d, &len, 64) && d) {
        const char *h = (const char *)d;
        int k = 0;
        while (h[k] && h[k] != '\n' && h[k] != ' ' && h[k] != '"' && h[k] != '\\' && k < (int)sizeof host - 1) { host[k] = h[k]; k++; }
        host[k] = 0;
        if (host[0] >= 'a' && host[0] <= 'z') host[0] = (char)(host[0] - 32);
        kmfree(d);
    }
    struct clock_tm tm;
    clock_localtime(clock_time(), &tm);
    ksnprintf(when, sizeof when, "%04d-%02d-%02dT%02d:%02d", tm.year, tm.mon, tm.mday, tm.hour, tm.min);
    int n = cat(b, cap, 0, "{ \"machine\": \"%s\", \"chip\": \"it%04x\", \"learned\": \"%s\",\n  \"fans\": [", host[0] ? host : "unknown", ite_id, when);
    for (int i = 0, c = 0; i < nfan; i++) {
        if (!fan_vis[i] && !(i < ITE_NOUT && (ite_mask >> i & 1))) continue;
        n = cat(b, cap, n, "%s\n    { \"name\": \"", c++ ? "," : "");
        n = fan_lab[i] ? cat(b, cap, n, "%s", fan_lab[i]) : cat(b, cap, n, "Fan %d", i + 1);
        n = cat(b, cap, n, "\", \"index\": %d,\n      \"firmware_curve\": ", i + 1);
        int pt[4][2], k = i < ITE_NOUT ? ite_curve_pts(i, pt) : 0;
        if (k) {
            n = cat(b, cap, n, "[");
            for (int j = 0; j < k; j++) n = cat(b, cap, n, "%s[%d, %d]", j ? ", " : "", pt[j][0], pt[j][1]);
            const uint8_t *a = ite_sv_crv[i];
            n = cat(b, cap, n, "], \"firmware_curve_source\": \"registers 0x%02x-0x%02x\",\n      \"firmware_raw\": { \"control\": %d, \"off_c\": %d, "
                    "\"start_c\": %d, \"full_c\": %d, \"start_duty\": %d, \"slope_eighths\": %d, \"slope_bit7\": %d, \"hysteresis\": %d },\n      ",
                    0x60 + 8 * i, 0x65 + 8 * i, ite_sv_ctl[i], (int8_t)a[0], (int8_t)a[1], (int8_t)a[2], ite_sv_duty[i], a[4] & 0x7F, a[4] >> 7, a[5]);
        } else n = cat(b, cap, n, "null, \"firmware_curve_source\": null,\n      ");
        int have = i < ITE_NOUT && (ite_lhave >> i & 1), lo = -1, top = -1;
        if (have) {
            n = cat(b, cap, n, "\"duty_rpm\": [");
            for (int j = 0; j < 6; j++) {
                n = cat(b, cap, n, "%s[%d, %d]", j ? ", " : "", ite_lpct[j], ite_lrpm[i][j]);
                if (ite_lrpm[i][j] > 0) lo = ite_lpct[j];
                if (ite_lrpm[i][j] > top) top = ite_lrpm[i][j];
            }
            n = cat(b, cap, n, "], ");
        } else n = cat(b, cap, n, "\"duty_rpm\": null, ");
        n = lo >= 0 ? cat(b, cap, n, "\"min_duty_spinning\": %d, ", lo) : cat(b, cap, n, "\"min_duty_spinning\": null, ");
        n = top >= 0 ? cat(b, cap, n, "\"max_rpm\": %d }", top) : cat(b, cap, n, "\"max_rpm\": null }");
    }
    int cf = 0;
    for (int i = 0; i < nfan; i++) cf += fan_vis[i] || (i < ITE_NOUT && (ite_mask >> i & 1));
    n = gpu_json_fans(b, cap, n, &cf);                  /* the graphics card's fans, as observed (sensors_gpu.c) */
    n = cat(b, cap, n, " ],\n  \"temps\": [");
    int c = 0;
    for (int i = 0; i < 3; i++)
        if (ite_t[i] != ITE_NONE) n = cat(b, cap, n, "%s{ \"name\": \"%s\", \"source\": \"it%04x temp%d\" }", c++ ? ", " : "", i == ite_cpu ? "CPU" : "Board", ite_id, i + 1);
    if (fx_t >= 0) n = cat(b, cap, n, "%s{ \"name\": \"CPU Tctl\", \"source\": \"k10temp\" }", c++ ? ", " : "");
    n = gpu_json_temps(b, cap, n, &c);                  /* the graphics chips (sensors_gpu.c) */
    return cat(b, cap, n, " ] }\n");
}

static void ite_curve_write(void)
{
    static char b[4096];
    int n = ite_json(b, sizeof b);
    vfs_mkdir_p("/var/lib/devios", 0755);
    int e = vfs_write_all(ITE_CURVES, b, (size_t)n);
    if (e) {
        int k = (int)strlen(ite_lmsg);
        ksnprintf(ite_lmsg + k, sizeof ite_lmsg - (size_t)k, " (%s not written: %d)", ITE_CURVES, e);
    }
}

static int ite_top(void)                  /* the hottest sensor, m degC */
{
    int top = cpu_mc();
    if (fx_t > top) top = fx_t;
    for (int i = 0; i < 3; i++) if (ite_t[i] != ITE_NONE && ite_t[i] > top) top = ite_t[i];
    return top;
}

static int ite_learn_stop(const char *what, int n)
{
    int k = ksnprintf(ite_lmsg, sizeof ite_lmsg, "stopped at %d%%: %s", ite_lpct[ite_lstep], what);
    if (n >= 0) cat(ite_lmsg, sizeof ite_lmsg, k, " (fan%d)", n + 1);
    klog(KLOG_WARN, "sensors: the fan curve learning %s", ite_lmsg);
    ite_learn = 0;
    ite_lhave = 0;
    ite_curve_write();                    /* the board's curves at least */
    return 1;
}

/* one pass of the learning (2 s apart): 1 over (the caller gives the fans back) */
static int ite_learn_pass(void)
{
    char err[128];
    if (ite_top() >= ITE_HOT) return ite_learn_stop("85" DEG "C reached", -1);
    for (int n = 0; n < ITE_NOUT; n++) {
        if (!(ite_mask >> n & 1)) continue;
        if (fan_rpm[n] < 0) return ite_learn_stop("a fan stopped reading", n);
        if (ite_lpass > 0 && fan_rpm[n] == 0) return ite_learn_stop("a fan stood still", n);
    }
    if (ite_lpass > 0) {
        int settled = ite_lpass >= 2;            /* 4 s: when no fan moved more than 3% (and 30 rpm) since 2 s; 6 s: anyway */
        for (int n = 0; ite_lpass == 2 && n < ITE_NOUT; n++) {
            if (!(ite_mask >> n & 1)) continue;
            int dd = fan_rpm[n] - ite_lprev[n];
            if (dd < 0) dd = -dd;
            if (dd > 30 && dd * 100 > ite_lprev[n] * 3) settled = 0;
        }
        for (int n = 0; n < ITE_NOUT; n++) ite_lprev[n] = fan_rpm[n];
        if (settled) {
            for (int n = 0; n < ITE_NOUT; n++) ite_lrpm[n][ite_lstep] = fan_rpm[n];
            if (++ite_lstep == 6) {
                ite_learn = 0;
                ite_lhave = ite_mask;
                int k = ksnprintf(ite_lmsg, sizeof ite_lmsg, "learned:");
                for (int n = 0; n < ITE_NOUT; n++)
                    if (ite_mask >> n & 1)
                        k = cat(ite_lmsg, sizeof ite_lmsg, k, " fan%d %d rpm at 100%% .. %d at 30%%;", n + 1, ite_lrpm[n][0], ite_lrpm[n][5]);
                klog(KLOG_INFO, "sensors: fan curves %s written to %s", ite_lmsg, ITE_CURVES);
                ite_curve_write();
                return 1;
            }
            ite_lpass = 0;
        }
    }
    if (ite_lpass == 0 && ite_set(ite_lpct[ite_lstep] * 255 / 100 + (ite_lpct[ite_lstep] == 30), err, sizeof err))
        return ite_learn_stop(err, -1);
    ite_lpass++;
    return 0;
}

/* fan_control's first word for this chip (every 2 s on CPU 0, before anything else): 1 it did the pass (a shutdown, a
 * read-only chip that still holds settings to give back, the learning) */
static int ite_ctl_pre(uint64_t now)
{
    if (!fan_ctl) {
        if (ite_taken) give_back("the settings saved before");
        return 1;
    }
    int (*stopping)(void) = (int (*)(void))(uintptr_t)mod_symbol("power_stopping");
    if (ite_down || (stopping && stopping())) {
        ite_down = 1;
        ite_learn = ite_learn_req = 0;
        give_back("the machine shuts down");
        return 1;
    }
    if (ite_learn_req && !ite_learn) {
        ite_learn_req = 0;
        ite_learn = 1;
        ite_lstep = ite_lpass = 0;
        ite_lt = 0;
        ksnprintf(ite_lmsg, sizeof ite_lmsg, "learning (about 40 s)");
        klog(KLOG_INFO, "sensors: learning the IT%04x's fan curves: 100%% down to 30%%, about 40 s", ite_id);
    }
    if (!ite_learn) return 0;
    if (ite_lstep < 6) ksnprintf(ite_lmsg, sizeof ite_lmsg, "learning: %d%% (step %d of 6)", ite_lpct[ite_lstep], ite_lstep + 1);
    if (ite_lt && now - ite_lt < 1900) return 1;   /* a daemon's word calls in between: one step every 2 s */
    ite_lt = now;
    if (ite_learn_pass()) give_back("the fan curve learning is over");
    return 1;
}

/* `sensors curve [learn]` */
static int ite_curve_main(int argc, char **argv)
{
    if (!ite_ix) { p_printf("sensors: no curve learning for this machine's fan chip here\n"); return 1; }
    if (argc == 3 && !strcmp(argv[2], "learn")) {
        if (!fan_ctl) {
            ksnprintf(ite_lmsg, sizeof ite_lmsg, "the board's curves only: DeviOS does not set these fans (%s)", ite_why);
            ite_lhave = 0;
            ite_curve_write();
            p_printf("sensors: %s; %s written\n", ite_lmsg, ITE_CURVES);
            return 0;
        }
        if (ite_learn || ite_learn_req) { p_printf("sensors: the fan curves are being learned (`sensors curve` shows how far)\n"); return 0; }
        ite_learn_req = 1;
        p_printf("sensors: learning the fan curves: 100%% down to 30%%, about 40 s, the fans get loud; `sensors curve` shows the result\n");
        return 0;
    }
    if (argc != 2) { p_printf("usage: sensors curve [learn]\n"); return 2; }
    p_printf("fan curves: %s\n", ite_lmsg[0] ? ite_lmsg : "not learned in this start");
    for (int n = 0; n < ITE_NOUT; n++) {
        int pt[4][2], k = ite_curve_pts(n, pt);
        if (!k) continue;
        p_printf("fan%d, the board's curve:", n + 1);
        for (int j = 0; j < k; j++) p_printf(" %d" DEG "C %d%%", pt[j][0], pt[j][1]);
        p_printf("\n");
    }
    return 0;
}

/* at the start, after the first reading: put back what a module before left (a crash), save the board's settings, and
 * whether DeviOS may set the fans (fan_ctl) */
static int ite_ctl_start(void)
{
    ite_r13 = ite_in(0x13);
    ite_r14 = ite_in(0x14);
    int fm = ite_file_load(), lost = 0;
    if (fm) {
        ite_taken = fm;
        int left = ite_restore();
        klog(left ? KLOG_WARN : KLOG_INFO, "sensors: IT%04x: the board's fan settings that the module before saved put back%s", ite_id,
             left ? " (not all read back so: again every 2 s)" : "");
        if (left) { ksnprintf(ite_why, sizeof ite_why, "saved settings did not read back"); return 0; }
    }
    for (int n = 0; n < ITE_NOUT; n++) {
        ite_sv_ctl[n] = ite_in(ite_rctl[n]);
        ite_sv_duty[n] = ite_in(ite_rduty[n]);
        for (int k = 0; k < 6; k++) ite_sv_crv[n][k] = ite_in((uint8_t)(0x60 + 8 * n + k));
        if (!fm && (ite_r13 >> n & 1) && !(ite_sv_ctl[n] & 0x80) && ite_sv_duty[n] == ITE_LOW) {   /* DeviOS's low left behind */
            ite_sv_ctl[n] |= 0x80;
            ite_taken |= 1 << n;
            lost |= 1 << n;
        }
    }
    if (lost) {
        int left = ite_restore();
        klog(KLOG_WARN, "sensors: IT%04x: outputs %#x were at DeviOS's low with nothing saved: the chip's automatic mode back (its curve, start duty 40%%)%s",
             ite_id, lost, left ? "; did not read back" : "");
        if (left) { ksnprintf(ite_why, sizeof ite_why, "an output did not go back to automatic"); return 0; }
    }
    char dump[200];
    int k = ksnprintf(dump, sizeof dump, "13=%02x 14=%02x 27=%02x 29=%02x", ite_r13, ite_r14, ite_g27, ite_g29);
    for (int n = 0; n < ITE_NOUT; n++) {
        const uint8_t *a = ite_sv_crv[n];
        k = cat(dump, sizeof dump, k, "; pwm%d %02x duty %d curve %d/%d/%d" DEG "C slope %d", n + 1, ite_sv_ctl[n], ite_sv_duty[n],
                (int8_t)a[0], (int8_t)a[1], (int8_t)a[2], a[4]);
    }
    klog(KLOG_INFO, "sensors: IT%04x fan outputs: %s", ite_id, dump);
    ite_mask = 0;
    if (kcmdline_has("sensors.itefan=0")) ksnprintf(ite_why, sizeof ite_why, "sensors.itefan=0");
    else if (!(ite_r14 & 0x80)) ksnprintf(ite_why, sizeof ite_why, "active low outputs (0x14 = %#x)", ite_r14);
    else {
        for (int n = 0; n < ITE_NOUT; n++)
            if (ite_present(n) && (ite_r13 >> n & 1) && (ite_sv_ctl[n] & 0x80) && fan_vis[n]) ite_mask |= 1 << n;
        if (!ite_mask) ksnprintf(ite_why, sizeof ite_why, "no automatic output with a turning fan");
    }
    if (!ite_mask) {
        klog(KLOG_INFO, "sensors: IT%04x: DeviOS only reads its fans (%s)", ite_id, ite_why);
        return 0;
    }
    char fl[48] = "";
    for (int n = 0, j = 0; n < ITE_NOUT; n++) if (ite_mask >> n & 1) j = cat(fl, sizeof fl, j, "%sfan%d", j ? ", " : "", n + 1);
    klog(KLOG_INFO, "sensors: IT%04x: DeviOS sets %s (low 40%%, high 100%%, full from 85" DEG "C; auto: the board's own curve)", ite_id, fl);
    return 1;
}
