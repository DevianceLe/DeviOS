// SPDX-License-Identifier: GPL-2.0-or-later
/* Follows Linux's nct6775 (Copyright (C) 2012 Guenter Roeck; derived from w83627ehf, Copyright (C) 2005-2012 Jean Delvare, 2006 Yuan Mu (Winbond),
 * Rudolf Marek, David Hubbard, Daniel J Blueman, 2010 Sheng-Yuan Huang (Nuvoton), and from w83627hf, Copyright (C) 2003 Mark Studebaker). */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* sensors_nct.c -- part of the module "sensors" (included by sensors.c): the fans and board temperatures on a Nuvoton
 * NCT6791D Super I/O chip (an ASRock B360M board has one) and its kin with the same fan and output registers, the NCT6792D to
 * NCT6799D (ASUS B760M boards have an NCT6798D).
 *
 * The logic follows Linux's drivers/hwmon/nct6775-platform.c and nct6775-core.c (GPL-2.0-or-later; read from the v6.12 tag); this file has
 * their licence for that reason.
 *
 * The chip (nct_probe):
 *   - at the config port 0x2E, else 0x4E: enter with 0x87 0x87, the id in registers 0x20/0x21, masked with 0xFFF8;
 *     only the ids Linux drives with these registers go on: NCT6791D 0xC800, NCT6792D 0xC910, NCT6793D 0xD120,
 *     NCT6795D 0xD350, NCT6796D 0xD420, NCT6797D 0xD450, NCT6798D 0xD428, NCT6799D 0xD800 (nct6775-core.c's case for
 *     nct6791 to nct6799).  Any other id: the exit sequence (0xAA to the port, 0x02 to register 0x02), nothing else;
 *   - the monitor: logical device 0x0B (selected through register 0x07, the one selected before put back), its
 *     address in 0x60/0x61 (aligned to 8; index port + 5, data port + 6), its enable bit 0 of 0x30, register 0x28
 *     bit 4 (set: not mapped).  A chip whose monitor is off or not mapped is left as it is and not read;
 *   - which fan inputs and fan outputs the board wired (nct6775_check_fan_inputs): the pin registers 0x1A-0x1D,
 *     0x2A, 0x2B, 0x2D, 0x2F, 0xE6 and logical device 0x12's 0xE0, 0xEB, 0xED, read only.  Inputs 1-2 and outputs
 *     1-2 are always there; the NCT6796D to NCT6799D have a 7th input and output.  An input that turns counts even
 *     where the pins say otherwise (it reads, so it is there); an output the pins do not give is never written.
 * Reading (each pass, 2 s): the fans in bank 4, 0xC0 + 2n (n 0-5) and 0xCE (fan 7), high byte first, in rpm; the
 * board temperatures SYSTIN, CPUTIN, AUXTIN0-4 in bank 4, 0x90-0x96 (whole degrees, Linux's "alternate" registers),
 * and the temperature each output follows (bank 0, 0x73 + 2n, 0.5 degree steps; the 7th output's bank 4, 0xA0), its
 * source in the output's bank, register 0x00 bits 4:0 (Linux's names: PECI Agent 0, PCH_CHIP_TEMP ...).  The bank
 * register (0x4E) is put back after every access.
 *
 * Fan outputs (bank 1, 2, 3, 8, 9, 0xA, 0xB for outputs 1-7): 0x02 the mode (bits 7:4: 0 manual, 1 Thermal Cruise,
 * 2 Speed Cruise, 4 SmartFan IV; bits 3:0 the tolerance), 0x09 the duty (manual mode's setting), 0x21-0x24 the four
 * SmartFan IV temperatures and 0x27-0x2A their duties, 0x35 the critical temperature (above it full speed, or 0x37
 * when 0x36 bit 0 is set), 0x05 the stop duty.  The duty the output gives now: bank 0, 0x01, 0x03, 0x11, 0x13, 0x15,
 * then 0xA09, 0xB09 (NCT6775_REG_PWM_READ).  The board's settings of every output are read once at the start.
 *
 * The levels (DeviOS's off/low/high from dv-power; nct_control):
 *   - high: manual mode at the duty that turns each connected fan fastest (nct_full): 255 (as Linux's pwm_enable 0,
 *     "off"), or a learned duty under it that turned the fan more than 5% faster than 100% did (some fans slow down at
 *     a steady 100%: one board's Aux Fan 2 turned 1303 rpm at 100% and 1967 at 80%), never under 50%;
 *   - low (and off: never off here): the board's own SmartFan IV curve with the points under the top one lowered
 *     (60% of the board's duty, never under the fan's floor: the learned "min_duty_spinning" + 10 points, else the
 *     board's own lowest point; never above the board's own), the same temperatures, the same temperature source, the
 *     same top point and critical temperature.  The chip keeps following the temperature by itself: if this module
 *     stops (a crash, a hang) the fans still speed up with the heat as the board's own curve does at the top.  An
 *     output the board does not run in SmartFan IV keeps the board's own settings at low;
 *   - auto: the board's own settings, exactly as saved.
 * Only 0x02, 0x09 and 0x27-0x2A are ever written.  Before the first write of an output all of them are saved; every
 * write is read back, and an output that does not read back as written gets the board's settings back (the caller
 * holds the level until the mode changes).  Giving back writes the points, then the duty, then the mode, exactly as
 * saved; one that does not read back so keeps its saved values and is written again at the next pass.
 * Safety: the CPU at 85 C or more: high whatever the level.  A connected fan reading 0 rpm for 3 passes while its
 * output gives 25% or more: the board's settings back, one log line.  No core guard is needed: what can be left
 * behind (full speed, or the lowered curve that the chip runs by itself) is never slower than the board at the heat,
 * and a restart's POST writes the board's own settings again.  The saved settings are also in NCT_FILE (on tmpfs: this
 * start only): a module that crashed and starts again puts them back before anything else.  A shutdown (power_stopping)
 * gives them back too.
 *
 * Learning (`sensors curve learn`, nct_learn_pass): every output that may have a fan goes to 100%, then 98, 95, 90,
 * 80, 65, 50, 40, 30, 25 and 20% in manual mode; each step is held until the rpm settles (two readings within 3%, at
 * most 6 s); an output whose fan reads 0 at 100% has none and gets its settings back at once; a fan that falls under
 * 200 rpm goes back to full for the rest (min_duty_spinning: the lowest step it turned at); the CPU fan never goes
 * under the board's own lowest duty.  The CPU at 80 C or more stops it.  Then the board's settings come back and the
 * result is written to /var/lib/devios/fancurves.json with the board's own curves (firmware_curve, from the saved
 * registers) and each fan's "full_duty" (what high gives it).  At the next start high's duty comes from the file's
 * duty_rpm again (nct_floor_load; this chip's file only).
 * Off with sensors.sio=0 on the command line; never on a Dell (its fans are the SMM's) nor under a hypervisor. */

#define SIO_LDSEL     0x07
#define SIO_DEVID     0x20
#define SIO_ENABLE    0x30
#define SIO_ADDR      0x60
#define NCT_LD_HWM    0x0B
#define NCT_LD_12     0x12                /* the pin multiplexing (nct6775_check_fan_inputs) */
#define NCT_HM_LOCK   0x28                /* bit 4: the monitor's I/O mapping is off */
#define NCT_ID_MASK   0xFFF8
enum { K6791, K6792, K6793, K6795, K6796, K6797, K6798, K6799 };
static const struct { uint16_t id; const char *name, *chip; } nct_kin[] = {   /* the name, and the hwmon chip as Linux names it */
    { 0xC800, "NCT6791D", "nct6791" }, { 0xC910, "NCT6792D", "nct6792" }, { 0xD120, "NCT6793D", "nct6793" }, { 0xD350, "NCT6795D", "nct6795" },
    { 0xD420, "NCT6796D", "nct6796" }, { 0xD450, "NCT6797D", "nct6797" }, { 0xD428, "NCT6798D", "nct6798" }, { 0xD800, "NCT6799D", "nct6799" } };
static const char *nct_name = "NCT6791D", *nct_chip = "nct6791";
#define NCT_BANK      0x4E
#define NCT_NFAN      7
#define NCT_HOT       85000               /* m degC: full speed whatever the level, until under NCT_COOL */
#define NCT_COOL      80000
#define NCT_LEARN_MAX 80000               /* learning stops at this CPU temperature */

static uint16_t nct_port, nct_ix;         /* the config port; the monitor's index port (its data port is next) */
static uint16_t nct_id;
static int nct_kind, nct_nout = 6;        /* the kin; inputs and outputs it has (6, or 7 from the NCT6796D) */
static int nct_has_fan = 0x3F, nct_has_pwm = 0x3F;   /* what the pins give (Linux's has_fan / has_pwm) */
static int nct_bad;                       /* passes in a row where the bank did not take */

static void sio_enter(uint16_t p) { outb(p, 0x87); outb(p, 0x87); }
static void sio_exit(uint16_t p) { outb(p, 0xAA); outb(p, 0x02); outb((uint16_t)(p + 1), 0x02); }
static uint8_t sio_in(uint16_t p, uint8_t reg) { outb(p, reg); return inb((uint16_t)(p + 1)); }
static void sio_select(uint16_t p, uint8_t ld) { outb(p, SIO_LDSEL); outb((uint16_t)(p + 1), ld); }

/* nct6775_check_fan_inputs for the NCT6791D to NCT6799D; the logical device selected is put back by the caller */
static void nct_pins(uint16_t p)
{
    int cr1a = sio_in(p, 0x1A), cr1b = sio_in(p, 0x1B), cr1c = sio_in(p, 0x1C), cr1d = sio_in(p, 0x1D);
    int cr2a = sio_in(p, 0x2A), cr2b = sio_in(p, 0x2B), cr2d = sio_in(p, 0x2D), cr2f = sio_in(p, 0x2F);
    int cre6 = sio_in(p, 0xE6);
    int dsw_en = cr2f >> 3 & 1, ddr4_en = cr2f >> 4 & 1, vsb_ctl_en = cr2f & 1, as_seq1_en = cr2f >> 7 & 1;
    sio_select(p, NCT_LD_12);
    int cre0 = sio_in(p, 0xE0), creb = sio_in(p, 0xEB), cred = sio_in(p, 0xED);
    int f3 = !(cr1c & 0x20), f4 = !(cr1c & 0x40), f5 = !(cr1c & 0x80), f6 = 0, f7 = 0;
    int p3 = !(cr1c & 0x01), p4 = !(cr1c & 0x02), p5 = !(cr1c & 0x04), p6 = 0, p7 = 0;
    switch (nct_kind) {
    case K6791: f6 = !!(cr2d & 2); p6 = !!(cr2d & 1); break;
    case K6792: f6 = !dsw_en && (cr2d & 2); p6 = !dsw_en && (cr2d & 1); break;
    case K6793:
        f5 |= !!(cr1b & 0x20) | !!(creb & 0x20);
        f6 = (!dsw_en && (cr2d & 2)) || (creb & 8);
        p5 |= !!(cr2d & 0x80) | ((creb & 0x10) && !(cr2a & 1));
        p6 = (!dsw_en && (cr2d & 1)) || (creb & 4);
        break;
    case K6795:
        f5 |= !!(cr1b & 0x20) | !!(creb & 0x20);
        f6 = ((cr2a & 0x10) && (!dsw_en || (cred & 0x10))) || (creb & 8);
        p5 |= !!(cr2d & 0x80) | ((creb & 0x10) && !(cr2a & 1));
        p6 = ((cr2a & 8) && (cred & 4)) || (creb & 4);
        break;
    case K6796:
        f5 |= !!(cr1b & 0x20) | ((cre0 & 8) && !(cr1b & 1)) | !!(creb & 0x20);
        f6 = ((cr2a & 0x10) && (!dsw_en || (cred & 0x10))) || (creb & 8);
        f7 = !(cr2b & 4);
        p5 |= !!(cr2d & 0x80) | ((cre0 & 0x10) && !(cr1b & 1)) | ((creb & 0x10) && !(cr2a & 1));
        p6 = ((cr2a & 8) && (cred & 4)) || (creb & 4);
        p7 = !(cr1d & 0x0C);
        break;
    case K6797:
        f5 |= (!ddr4_en && (cr1b & 0x20)) | !!(creb & 0x20);
        f6 = (cr2a & 0x10) || (creb & 8);
        f7 = !!(cr1a & 2);
        p5 |= ((creb & 0x10) && !(cr2a & 1)) | (!ddr4_en && (cr2d & 0x80));
        p6 = (creb & 4) || (cred & 4);
        p7 = !!(cr1d & 0x10);
        break;
    case K6798:
        f6 = (!(cr1b & 1) && (cre0 & 8)) || (cr2a & 0x10) || (creb & 0x20);
        f7 = (cr1b & 0x20) || !(cr2b & 4) || (creb & 8);
        p6 = (!(cr1b & 1) && (cre0 & 0x10)) || (!(cred & 4) && (cr2a & 8)) || ((creb & 0x10) && !(cr2a & 1));
        p7 = !(cr1d & 0x0C) || (cr2d & 0x80) || (creb & 4);
        break;
    case K6799:
        f4 = !!(cr1c & 0x40);
        f5 = !!(cr1c & 0x80);
        f6 = (!(cr1b & 1) && (cre0 & 8)) || (cre6 & 0x20) || (creb & 0x20) || (!as_seq1_en && (cr2a & 0x10));
        f7 = (cr1b & 0x20) || (!vsb_ctl_en && !(cr2b & 4)) || (creb & 8);
        p6 = (!(cr1b & 1) && (cre0 & 0x10)) || (!as_seq1_en && !(cred & 4) && (cr2a & 8)) || ((creb & 0x10) && !(cr2a & 1)) || (cre6 & 8);
        p7 = (!vsb_ctl_en && !(cr1d & 0x0C)) || (creb & 4) || (cr2d & 0x80);
        break;
    }
    if (nct_nout < 7) f7 = p7 = 0;
    nct_has_fan = 3 | !!f3 << 2 | !!f4 << 3 | !!f5 << 4 | !!f6 << 5 | !!f7 << 6;
    nct_has_pwm = 3 | !!p3 << 2 | !!p4 << 3 | !!p5 << 4 | !!p6 << 5 | !!p7 << 6;
}

static void nct_probe(void)
{
    static const uint16_t ports[2] = { 0x2E, 0x4E };
    for (int i = 0; i < 2; i++) {
        uint16_t p = ports[i];
        sio_enter(p);
        uint16_t id = (uint16_t)(sio_in(p, SIO_DEVID) << 8 | sio_in(p, SIO_DEVID + 1));
        int kin = -1;
        for (unsigned k = 0; k < sizeof nct_kin / sizeof nct_kin[0]; k++) if ((id & NCT_ID_MASK) == nct_kin[k].id) kin = (int)k;
        if (kin < 0) {
            sio_exit(p);
            if (id != 0xFFFF && id != 0) klog(KLOG_INFO, "sensors: the Super I/O at %#x has id %#x, not an NCT6791D to NCT6799D: left alone", p, id);
            continue;
        }
        nct_kind = kin;
        nct_name = nct_kin[kin].name;
        nct_chip = nct_kin[kin].chip;
        nct_nout = kin >= K6796 ? 7 : 6;
        uint8_t was = sio_in(p, SIO_LDSEL);
        sio_select(p, NCT_LD_HWM);
        uint16_t a = (uint16_t)((sio_in(p, SIO_ADDR) << 8 | sio_in(p, SIO_ADDR + 1)) & ~7);
        uint8_t en = sio_in(p, SIO_ENABLE), lock = sio_in(p, NCT_HM_LOCK);
        int ok = a && a < 0xFFF0 && (en & 1) && !(lock & 0x10);
        if (ok) nct_pins(p);
        sio_select(p, was);
        sio_exit(p);
        if (!ok) {
            klog(KLOG_INFO, "sensors: %s (id %#x) at %#x: its monitor is %s; not read", nct_name, id, p,
                 !a || a >= 0xFFF0 ? "at no address" : !(en & 1) ? "switched off" : "not mapped (register 0x28 bit 4)");
            return;
        }
        nct_port = p;
        nct_id = id;
        nct_ix = (uint16_t)(a + 5);
        return;
    }
}

/* one register of the monitor in a bank: val < 0 reads it (the value), else writes it (0); -1 when the bank did not take.
 * The bank register is put back as it was */
static int nct_bank_rw(uint8_t bank, uint8_t reg, int val)
{
    uint16_t ix = nct_ix, dt = (uint16_t)(nct_ix + 1);
    outb(ix, NCT_BANK);
    uint8_t was = inb(dt);
    outb(dt, bank);
    outb(ix, NCT_BANK);
    int r = -1;
    if ((inb(dt) & 0x0F) == bank) {
        outb(ix, reg);
        if (val < 0) r = inb(dt);
        else { outb(dt, (uint8_t)val); r = 0; }
    }
    outb(ix, NCT_BANK);
    outb(dt, was);
    return r;
}
static int nct_rd(uint8_t bank, uint8_t reg) { return nct_bank_rw(bank, reg, -1); }

/* one pass: every input's rpm into r[] (-1 no reading or no such input); 0, or -1 when the bank did not take */
static int nct_read(int r[NCT_NFAN])
{
    uint16_t ix = nct_ix, dt = (uint16_t)(nct_ix + 1);
    outb(ix, NCT_BANK);
    uint8_t was = inb(dt);
    outb(dt, 4);
    outb(ix, NCT_BANK);
    int ok = (inb(dt) & 7) == 4;
    for (int i = 0; i < NCT_NFAN; i++) {
        r[i] = -1;
        if (!ok || i >= nct_nout) continue;
        uint8_t reg = (uint8_t)(i == 6 ? 0xCE : 0xC0 + 2 * i);
        outb(ix, reg);
        int hi = inb(dt);
        outb(ix, (uint8_t)(reg + 1));
        int v = hi << 8 | inb(dt);
        if (v < 30000) r[i] = v;
    }
    outb(ix, NCT_BANK);
    outb(dt, was);
    return ok ? 0 : -1;
}

/* ---- the board temperatures */
#define NCT_TNONE (-1000000)
static int nct_tfix[7] = { NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE };   /* SYSTIN, CPUTIN, AUXTIN0-4 (m degC) */
static int nct_tsrc[NCT_NFAN], nct_tmon[NCT_NFAN] = { NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE, NCT_TNONE };

static const char *nct_src_name(int s)    /* a temperature source as Linux names it (nct6779_temp_label ... nct6799_temp_label) */
{
    static const char *const fix[8] = { "", "SYSTIN", "CPUTIN", "AUXTIN0", "AUXTIN1", "AUXTIN2", "AUXTIN3", "AUXTIN4" };
    static const char *const pch[6] = { "PECI Agent 0", "PECI Agent 1", "PCH_CHIP_CPU_MAX_TEMP", "PCH_CHIP_TEMP", "PCH_CPU_TEMP", "PCH_MCH_TEMP" };
    if (s >= 1 && s <= 6) return fix[s];
    if (s == 7) return nct_kind >= K6796 ? fix[7] : "source 7";
    if (s == 8) return "SMBUSMASTER 0";
    if (s == 9) return "SMBUSMASTER 1";
    if (s >= 16 && s <= 21) return pch[s - 16];
    if (s == 31 || (nct_kind >= K6796 && (s == 10 || s == 11))) return "Virtual_TEMP";
    return "another source";
}

static const char *nct_src_what(int s)    /* what it is, in words */
{
    if (s == 1) return "Board";
    if (s == 2) return "CPU socket";
    if (s == 16 || s == 17 || s == 18 || s == 20) return "CPU";
    if (s == 19) return "Chipset";
    return "Sensor";
}

static int nct_sane(int mc) { return mc > 0 && mc < 115000; }   /* an input with nothing on it reads 0, -128 or 127 */

static const uint8_t nct_out_bank[NCT_NFAN] = { 1, 2, 3, 8, 9, 0xA, 0xB };

static void nct_temps(void)
{
    for (int k = 0; k < 7; k++) {
        if (k == 6 && nct_kind < K6796) continue;
        int v = nct_rd(4, (uint8_t)(0x90 + k));
        nct_tfix[k] = v < 0 ? NCT_TNONE : (int)(int8_t)v * 1000;
    }
    int nmon = nct_kind == K6791 ? 5 : nct_kind >= K6798 ? 7 : 6;
    for (int i = 0; i < nct_nout; i++) {
        int s = nct_rd(nct_out_bank[i], 0x00);
        nct_tsrc[i] = s < 0 ? 0 : s & 0x1F;
        nct_tmon[i] = NCT_TNONE;
        if (i >= nmon || !nct_tsrc[i]) continue;
        if (i == 6) { int v = nct_rd(4, 0xA0); if (v >= 0) nct_tmon[i] = (int)(int8_t)v * 1000; continue; }
        int hi = nct_rd(0, (uint8_t)(0x73 + 2 * i)), lo = nct_rd(0, (uint8_t)(0x74 + 2 * i));
        if (hi >= 0 && lo >= 0) nct_tmon[i] = (int)(int16_t)(uint16_t)(hi << 8 | lo) / 128 * 500;
    }
}

/* the board's temperatures for /proc/sensors: SYSTIN and CPUTIN when they read, and every source an output with a fan follows */
static int nct_text(char *b, size_t cap, int n, const int *vis)
{
    unsigned seen = 0;
    for (int k = 0; k < 2; k++)
        if (nct_sane(nct_tfix[k])) {
            n = cat(b, cap, n, "%s (%s %s)  %d" DEG "C\n", nct_src_what(k + 1), nct_name, nct_src_name(k + 1), nct_tfix[k] / 1000);
            seen |= 1u << (k + 1);
        }
    for (int i = 0; i < nct_nout; i++) {
        int s = nct_tsrc[i];
        if (!vis[i] || !s || (seen >> s & 1u)) continue;
        int t = s <= 7 ? nct_tfix[s - 1] : nct_tmon[i];
        if (!nct_sane(t)) continue;
        seen |= 1u << s;
        n = cat(b, cap, n, "%s (%s %s)  %d" DEG "C\n", nct_src_what(s), nct_name, nct_src_name(s), t / 1000);
    }
    return n;
}

/* ---- the outputs */
static const struct { uint8_t bank, reg; } nct_pwm_now[NCT_NFAN] = { { 0, 0x01 }, { 0, 0x03 }, { 0, 0x11 }, { 0, 0x13 }, { 0, 0x15 }, { 0xA, 0x09 }, { 0xB, 0x09 } };
/* the board's settings: the mode, the duty, the four SmartFan IV duties (saved again before the first write: the
 * ones given back); read only: its temperatures, the critical temperature and duty, the source, the stop duty */
static uint8_t nct_sv_mode[NCT_NFAN], nct_sv_duty[NCT_NFAN], nct_sv_pt[NCT_NFAN][4];
static uint8_t nct_sv_tt[NCT_NFAN][4], nct_sv_crit[NCT_NFAN], nct_sv_critpwm[NCT_NFAN], nct_sv_src[NCT_NFAN], nct_sv_stop[NCT_NFAN];
static int nct_taken, nct_seen;           /* masks: the outputs that are ours (saved); those whose board settings were read */
#define NCT_FILE "/tmp/.sensors-nct"      /* "nct ID INDEXPORT MASK" and for each output in MASK " N MODE DUTY P0 P1 P2 P3" */
static int nct_file_on;
static int nct_low_fl[NCT_NFAN];          /* a learned floor (raw duty) for low; 0 none */
enum { NCT_BOARD, NCT_LOW, NCT_FULL };
static int nct_put_state[NCT_NFAN];       /* what each output was given */
static int nct_full_raw[NCT_NFAN];        /* high's duty (raw) where a learned one turned the fan faster than 255; 0 none */

static int nct_pct(int raw) { return (raw * 100 + 127) / 255; }

/* the duty high gives output i: 255, or the learned duty that turned its fan fastest */
static int nct_full(int i) { return nct_full_raw[i] ? nct_full_raw[i] : 255; }

/* from one fan's learned pairs (duty in %, rpm; rpm < 0 not measured): high's raw duty, 0 for 255.  A duty under 100%
 * only when it turned the fan more than 5% faster than 100% did (more than the readings' own spread), and never under
 * 50%; of equal speeds the higher duty */
static int nct_pick_full(const int *duty, const int *rpm, int n)
{
    int r100 = -1, best = -1, bd = 0;
    for (int s = 0; s < n; s++) {
        if (rpm[s] < 0) continue;
        if (duty[s] == 100) r100 = rpm[s];
        else if (duty[s] >= 50 && duty[s] < 100 && (rpm[s] > best || (rpm[s] == best && duty[s] > bd))) { best = rpm[s]; bd = duty[s]; }
    }
    if (r100 <= 0 || best <= r100 + r100 / 20) return 0;
    return (bd * 255 + 50) / 100;
}

/* output i's settings into the saved ones; 0, -1 a bank did not take */
static int nct_read_out(int i)
{
    uint8_t b = nct_out_bank[i], pt[4], tt[4];
    int m = nct_rd(b, 0x02), d = nct_rd(b, 0x09), c = nct_rd(b, 0x35), ce = nct_rd(b, 0x36), cp = nct_rd(b, 0x37), s = nct_rd(b, 0x00), st = nct_rd(b, 0x05);
    if (m < 0 || d < 0 || c < 0 || ce < 0 || cp < 0 || s < 0 || st < 0) return -1;
    for (int p = 0; p < 4; p++) {
        int v = nct_rd(b, (uint8_t)(0x27 + p)), t = nct_rd(b, (uint8_t)(0x21 + p));
        if (v < 0 || t < 0) return -1;
        pt[p] = (uint8_t)v;
        tt[p] = (uint8_t)t;
    }
    int keep = nct_taken >> i & 1;        /* taken (from NCT_FILE): its saved settings stay, the read-only ones are read */
    for (int p = 0; p < 4; p++) { if (!keep) nct_sv_pt[i][p] = pt[p]; nct_sv_tt[i][p] = tt[p]; }
    if (!keep) { nct_sv_mode[i] = (uint8_t)m; nct_sv_duty[i] = (uint8_t)d; }
    nct_sv_crit[i] = (uint8_t)c; nct_sv_critpwm[i] = (uint8_t)(ce & 1 ? cp : 255);
    nct_sv_src[i] = (uint8_t)(s & 0x1F); nct_sv_stop[i] = (uint8_t)st;
    nct_seen |= 1 << i;
    return 0;
}

static void nct_file_save(void)           /* every output taken, for an instance after a crash */
{
    char b[256];
    int n = cat(b, sizeof b, 0, "nct %x %x %d", nct_id, nct_ix, nct_taken);
    for (int i = 0; i < NCT_NFAN; i++)
        if (nct_taken >> i & 1)
            n = cat(b, sizeof b, n, " %d %d %d %d %d %d %d", i, nct_sv_mode[i], nct_sv_duty[i], nct_sv_pt[i][0], nct_sv_pt[i][1], nct_sv_pt[i][2], nct_sv_pt[i][3]);
    n = cat(b, sizeof b, n, "\n");
    nct_file_on = vfs_write_all(NCT_FILE, b, (size_t)n) >= 0;
}

/* NCT_FILE from an instance before (a crash in this start): its saved settings into nct_sv_*, those outputs taken.  The mask */
static int nct_file_load(void)
{
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(NCT_FILE, &d, &len, 512) < 0 || !d) return 0;
    char *p = (char *)d, *e;
    int mask = 0;
    if (!strncmp(p, "nct ", 4)) {
        p += 4;
        long id = kstrtol(p, &e, 16), ix = kstrtol(e, &e, 16), m = kstrtol(e, &e, 10);
        if (id == nct_id && ix == nct_ix && m > 0 && m < (1 << NCT_NFAN))
            for (int k = 0; k < NCT_NFAN; k++) {
                long v[7];
                for (int j = 0; j < 7; j++) v[j] = kstrtol(e, &e, 10);
                if (v[0] < 0 || v[0] >= NCT_NFAN || !(m >> v[0] & 1)) break;
                int i = (int)v[0];
                nct_sv_mode[i] = (uint8_t)v[1]; nct_sv_duty[i] = (uint8_t)v[2];
                for (int q = 0; q < 4; q++) nct_sv_pt[i][q] = (uint8_t)v[3 + q];
                mask |= 1 << i;
            }
    }
    kmfree(d);
    nct_taken |= mask;
    nct_file_on = 1;
    return mask;
}

static int nct_save(int i)                /* before the first write; 0 saved (or already) */
{
    if (nct_taken >> i & 1) return 0;
    if (nct_read_out(i)) return -1;
    nct_taken |= 1 << i;
    nct_file_save();
    nct_put_state[i] = NCT_BOARD;
    klog(KLOG_INFO, "sensors: fan%d's output: the board's mode %#x, duty %d, curve %d/%d %d/%d %d/%d %d/%d (C/duty), critical %d C, source %s saved",
         i + 1, nct_sv_mode[i], nct_sv_duty[i], nct_sv_tt[i][0], nct_sv_pt[i][0], nct_sv_tt[i][1], nct_sv_pt[i][1], nct_sv_tt[i][2], nct_sv_pt[i][2],
         nct_sv_tt[i][3], nct_sv_pt[i][3], nct_sv_crit[i], nct_src_name(nct_sv_src[i]));
    return 0;
}

static int nct_wr_check(uint8_t b, uint8_t reg, uint8_t v)   /* written when it differs; 1 it reads back so */
{
    int now = nct_rd(b, reg);
    if (now == v) return 1;
    if (now < 0 || nct_bank_rw(b, reg, v) < 0) return 0;
    return nct_rd(b, reg) == v;
}

/* output i in manual mode at duty raw, as Linux's pwm_enable 0: the duty, then the mode (its tolerance bits kept), then
 * the duty again (in its own fan mode the chip may have moved the duty register in between); 1 both read back so */
static int nct_manual(int i, int raw)
{
    uint8_t b = nct_out_bank[i], m = (uint8_t)(nct_sv_mode[i] & 0x0F);
    nct_wr_check(b, 0x09, (uint8_t)raw);
    int ok = nct_wr_check(b, 0x02, m);
    return nct_wr_check(b, 0x09, (uint8_t)raw) && ok;
}

/* the board runs output i in SmartFan IV with points that rise: low can lower them */
static int nct_sf4(int i)
{
    if ((nct_sv_mode[i] >> 4) != 4 || !nct_sv_tt[i][0] || nct_sv_tt[i][3] > 110) return 0;
    for (int p = 1; p < 4; p++) if (nct_sv_tt[i][p] < nct_sv_tt[i][p - 1] || nct_sv_pt[i][p] < nct_sv_pt[i][p - 1]) return 0;
    return 1;
}

/* low's duty at point p of output i: 60% of the board's, not under the floor, never over the board's, rising; the top point the board's */
static int nct_low_pt(int i, int p)
{
    int fl = nct_low_fl[i] ? nct_low_fl[i] : nct_sv_pt[i][0];
    if (i == 1 && fl < 64) fl = 64;       /* the CPU fan: 25% at least */
    int prev = 0;
    for (int q = 0; q <= p; q++) {
        int v = q == 3 ? nct_sv_pt[i][3] : nct_sv_pt[i][q] * 3 / 5;
        if (v < fl) v = fl;
        if (v > nct_sv_pt[i][q]) v = nct_sv_pt[i][q];
        if (v < prev) v = prev;
        prev = v;
    }
    return prev;
}

/* gives output i state st; 1 it reads back as given.  NCT_BOARD gives the saved settings back (the output is no longer
 * taken once they read back); NCT_LOW is the board's own settings where the board does not run SmartFan IV */
static int nct_put(int i, int st)
{
    uint8_t b = nct_out_bank[i];
    if (st == NCT_LOW && !(nct_taken >> i & 1) && !nct_sf4(i)) st = NCT_BOARD;   /* the start's reading: nothing to lower */
    if (st != NCT_BOARD && nct_save(i)) return 0;
    if (st == NCT_LOW && !nct_sf4(i)) st = NCT_BOARD;
    if (st == NCT_BOARD) {
        nct_put_state[i] = NCT_BOARD;
        if (!(nct_taken >> i & 1)) return 1;
        for (int p = 3; p >= 0; p--) nct_wr_check(b, (uint8_t)(0x27 + p), nct_sv_pt[i][p]);   /* each written only where it differs */
        nct_wr_check(b, 0x09, nct_sv_duty[i]);
        nct_wr_check(b, 0x02, nct_sv_mode[i]);
        int m = nct_rd(b, 0x02), d = nct_rd(b, 0x09), ok = m == nct_sv_mode[i] && (d == nct_sv_duty[i] || (m & 0xF0));
        for (int p = 0; p < 4; p++) ok &= nct_rd(b, (uint8_t)(0x27 + p)) == nct_sv_pt[i][p];
        if (ok) nct_taken &= ~(1 << i);
        return ok;
    }
    int ok = 1;
    if (st == NCT_FULL) ok = nct_manual(i, nct_full(i));
    else {
        for (int p = 0; p < 4; p++) ok &= nct_wr_check(b, (uint8_t)(0x27 + p), (uint8_t)nct_low_pt(i, p));
        if (nct_rd(b, 0x02) != nct_sv_mode[i]) {   /* from full: the board's duty and mode back, the lowered points kept */
            nct_wr_check(b, 0x09, nct_sv_duty[i]);
            ok &= nct_wr_check(b, 0x02, nct_sv_mode[i]);
        }
    }
    if (ok) nct_put_state[i] = st;
    return ok;
}

static int nct_fail[NCT_NFAN];             /* passes an output's own settings have not read back */
/* the saved outputs in mask back; one that does not read back as saved keeps its bit and its values: again at the
 * next pass.  The mask of those not back */
static int nct_restore_mask(int mask)
{
    int left = 0;
    for (int i = 0; i < NCT_NFAN; i++) {
        if (!(mask >> i & 1) || !(nct_taken >> i & 1)) continue;
        if (nct_put(i, NCT_BOARD)) {
            klog(KLOG_INFO, "sensors: fan%d's output back to the board's mode %#x, duty %d, curve as saved", i + 1, nct_sv_mode[i], nct_sv_duty[i]);
            nct_fail[i] = 0;
            continue;
        }
        left |= 1 << i;
        uint8_t b = nct_out_bank[i];
        if (nct_fail[i]++ % 30 == 0)
            klog(KLOG_WARN, "sensors: fan%d's output reads mode %#x, duty %d, not the board's %#x, %d: tried again every 2 s", i + 1,
                 nct_rd(b, 0x02), nct_rd(b, 0x09), nct_sv_mode[i], nct_sv_duty[i]);
    }
    if (!nct_taken && nct_file_on) { vfs_unlink(NCT_FILE); nct_file_on = 0; }
    else if (nct_file_on && left != mask) nct_file_save();
    return left;
}

static int nct_restore(void) { return nct_restore_mask(nct_taken); }   /* 0 all back */

/* at the start: the settings a module before saved (a crash) back first; 0, or -1 when they did not read back */
static int nct_ctl_start(void)
{
    int fm = nct_file_load();
    if (!fm) return 0;
    int left = nct_restore_mask(fm);
    klog(left ? KLOG_WARN : KLOG_INFO, "sensors: %s: the board's fan settings that the module before saved put back%s", nct_name,
         left ? " (not all read back so: again every 2 s)" : "");
    return left ? -1 : 0;
}

/* A fan the board stops when it is cool reads 0 and is not counted at the start.  On the way to full speed (max,
 * manual high, the guard) the outputs whose fan reads 0 go to full too, for 10 s: those whose fan turns count as
 * connected and stay; the others get their saved settings back (full on an output without a fan does no harm). */
static int nct_try, nct_drop;              /* outputs on trial; outputs whose own settings go back */
static uint64_t t_try, t_nct_again;
static int nct_zero[NCT_NFAN];             /* passes a connected fan read 0 rpm while its output gives 25% or more */

/* the level for the board chip, every 2 s (fan_control; want 0-2, mask the connected fans, from the level before, t the
 * CPU in m degC).  0, or why the board's own settings must come back (the caller gives them back and holds) */
static const char *nct_control(int want, int mask, int from, int t, uint64_t now)
{
    if (want == 0) want = 1;              /* never off on this chip: low */
    static int hot;
    if (t >= NCT_HOT) hot = 1;
    else if (t < NCT_COOL) hot = 0;
    if (hot) want = 2;
    int change = want != from;
    mask &= nct_has_pwm;
    if (change && want == 2) {            /* on the way to full: the outputs whose fan reads 0 on trial */
        char fl[64] = "";
        nct_try = 0;
        for (int i = 0, n = 0; i < nfan; i++)
            if (!fan_vis[i] && fan_rpm[i] == 0 && !(nct_taken >> i & 1) && (nct_has_pwm >> i & 1)) {
                nct_try |= 1 << i;
                n = cat(fl, sizeof fl, n, "%sfan%d", n ? ", " : "", i + 1);
            }
        t_try = now;
        if (nct_try) klog(KLOG_INFO, "sensors: the outputs of %s (0 rpm) at full for 10 s: does a fan turn?", fl);
    }
    if (change || now - t_nct_again >= 30000) {   /* set, and every 30 s checked again (a BIOS or SMM may have written it) */
        t_nct_again = now;
        if (want == 1 && nct_try) { nct_drop |= nct_try; nct_try = 0; }
        for (int i = 0; i < NCT_NFAN; i++) {
            if (!((mask | nct_try) >> i & 1)) continue;
            if (!nct_put(i, want == 2 ? NCT_FULL : NCT_LOW)) return "an output did not take its setting";
        }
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
    for (int i = 0; i < nfan; i++) {      /* a connected fan that stands while given duty (by DeviOS) */
        if (!(mask >> i & 1) || fan_rpm[i] != 0 || nct_put_state[i] == NCT_BOARD) { nct_zero[i] = 0; continue; }
        int d = nct_rd(nct_pwm_now[i].bank, nct_pwm_now[i].reg);
        if (d < 64) { nct_zero[i] = 0; continue; }
        if (++nct_zero[i] >= 3) {
            klog(KLOG_WARN, "sensors: fan%d reads 0 rpm while its output gives %d%%: the board's own settings back", i + 1, nct_pct(d));
            nct_zero[i] = 0;
            return "a fan stood still while given duty";
        }
    }
    if (change) {
        char fl[256] = "";
        for (int i = 0, n = 0; i < nfan; i++) {
            if (!(mask >> i & 1)) continue;
            if (nct_put_state[i] == NCT_FULL && nct_full(i) != 255)
                n = cat(fl, sizeof fl, n, "%sfan%d full (%d%%: its fastest)", n ? ", " : "", i + 1, nct_pct(nct_full(i)));
            else n = cat(fl, sizeof fl, n, "%sfan%d %s", n ? ", " : "", i + 1,
                         nct_put_state[i] == NCT_FULL ? "full" : nct_put_state[i] == NCT_LOW ? "lowered curve" : "the board's (no SmartFan IV curve)");
        }
        klog(KLOG_INFO, "sensors: board fans %s (mode %s%s, %d" DEG "C): %s", want == 2 ? "at full speed" : "low", lv_mode,
             th_on ? ", thermal failsafe" : hot ? ", 85" DEG "C or more" : lv_hot ? ", over temperature" : "", t / 1000, fl);
    }
    fan_lvl = want;
    return 0;
}

/* ---- learning the curves */
static const uint8_t nct_lduty[] = { 100, 98, 95, 90, 80, 65, 50, 40, 30, 25, 20 };   /* 98-90: a fan faster under 100% */
#define NCT_NSTEP ((int)sizeof nct_lduty)
static int nct_learn_on, nct_learn_req, nct_lstep, nct_lpass, nct_lmask, nct_ldone, nct_lfull, nct_learned, nct_down;
static uint64_t nct_lt;
static int nct_lrpm[NCT_NFAN][NCT_NSTEP], nct_lprev[NCT_NFAN];
static int nct_lmin[NCT_NFAN] = { -1, -1, -1, -1, -1, -1, -1 }, nct_lmax[NCT_NFAN] = { -1, -1, -1, -1, -1, -1, -1 };
static char nct_lwhen[20];
static char nct_json_buf[6144];
static int nct_json_len;
static void nct_json_write(void);

static int nct_lraw(int s) { return (nct_lduty[s] * 255 + 50) / 100; }

static int nct_learn_set(int i, int raw)  /* manual mode at duty raw; 1 it reads back so */
{
    if (nct_save(i)) return 0;
    nct_put_state[i] = NCT_FULL;          /* not a level: given back at the end */
    return nct_manual(i, raw);
}

static void nct_learn_end(const char *why)
{
    nct_learn_on = 0;
    nct_restore();
    fan_lvl = -1;                         /* the level the power daemon wants is set again at the next pass */
    t_nct_again = 0;
    if (why) { klog(KLOG_WARN, "sensors: learning the fan curves stopped (%s); the board's settings back", why); return; }
    nct_learned = 1;
    char fl[400] = "";
    int du[NCT_NSTEP];
    for (int s = 0; s < NCT_NSTEP; s++) du[s] = nct_lduty[s];
    for (int i = 0, n = 0; i < nfan; i++) {
        nct_full_raw[i] = 0;
        if (nct_lmax[i] <= 0) continue;
        n = cat(fl, sizeof fl, n, "%sfan%d %d rpm at 100%%, turns down to %d%%", n ? "; " : "", i + 1, nct_lmax[i], nct_lmin[i]);
        nct_low_fl[i] = nct_lmin[i] > 0 ? ((nct_lmin[i] + 10) * 255 + 50) / 100 : 0;
        nct_full_raw[i] = nct_pick_full(du, nct_lrpm[i], NCT_NSTEP);
        for (int s = 0; nct_full_raw[i] && s < NCT_NSTEP; s++)
            if (nct_lraw(s) == nct_full_raw[i]) {
                n = cat(fl, sizeof fl, n, ", fastest at %d%% (%d rpm): high gives it that", nct_lduty[s], nct_lrpm[i][s]);
                break;
            }
    }
    klog(KLOG_INFO, "sensors: fan curves learned: %s", fl[0] ? fl : "no fan turned");
    nct_json_write();
}

/* one pass while learning (CPU 0, after sample()); t the CPU in m degC */
static void nct_learn_pass(int t)
{
    uint64_t now = clock_ms();
    if (nct_lt && now - nct_lt < 1900) return;   /* a daemon's word calls in between: one step every 2 s */
    nct_lt = now;
    if (t < 0 || t >= NCT_LEARN_MAX) { nct_learn_end(t < 0 ? "no CPU temperature reading" : "the CPU reached 80 C"); return; }
    if (nct_lstep < 0) {                  /* the start: every output that may have a fan at full */
        nct_lmask = 0;
        nct_ldone = nct_lfull = 0;
        for (int i = 0; i < nfan; i++) {
            nct_lmax[i] = nct_lmin[i] = -1;
            for (int s = 0; s < NCT_NSTEP; s++) nct_lrpm[i][s] = -1;
            if (!(nct_has_pwm >> i & 1) || fan_rpm[i] < 0) continue;
            if (!nct_learn_set(i, 255)) { nct_learn_end("an output did not take its duty"); return; }
            nct_lmask |= 1 << i;
        }
        klog(KLOG_INFO, "sensors: learning the fan curves: outputs %#x at 100%%, then down to 20%% (about a minute, loud)", (unsigned)nct_lmask);
        nct_lstep = 0;
        nct_lpass = 0;
        for (int i = 0; i < nfan; i++) nct_lprev[i] = fan_rpm[i];
        return;
    }
    nct_lpass++;
    int all = 1;
    for (int i = 0; i < nfan; i++) {
        if (!(nct_lmask >> i & 1) || (nct_ldone >> i & 1)) continue;
        int r = fan_rpm[i], p = nct_lprev[i], tol = p / 33 > 30 ? p / 33 : 30;
        nct_lprev[i] = r;
        if (nct_lpass >= 2 && r >= 0 && ((r - p <= tol && p - r <= tol) || nct_lpass >= 3)) { nct_lrpm[i][nct_lstep] = r; nct_ldone |= 1 << i; }
        else all = 0;
    }
    if (!all) return;
    for (int i = 0; i < nfan; i++) {      /* the step is measured: who goes on */
        if (!(nct_lmask >> i & 1) || (nct_lfull >> i & 1)) continue;
        int r = nct_lrpm[i][nct_lstep];
        if (nct_lstep == 0) {
            if (r <= 0) { nct_lmask &= ~(1 << i); nct_put(i, NCT_BOARD); continue; }   /* no fan on this output */
            fan_vis[i] = 1;
            nct_lmax[i] = r;
        }
        if (r >= 200) nct_lmin[i] = nct_lduty[nct_lstep];
        int next = nct_lstep + 1 < NCT_NSTEP ? nct_lraw(nct_lstep + 1) : -1;
        int floor_cpu = i != 1 ? 0 : nct_sf4(i) ? nct_sv_pt[i][0] : nct_sv_stop[i];
        if (i == 1 && floor_cpu < 64) floor_cpu = 64;   /* the CPU fan: never under 25%, as low */
        if (r < 200 || next < 0 || next < floor_cpu) {   /* stalling, the last step, or under the CPU fan's own floor: full for the rest */
            nct_learn_set(i, 255);
            nct_lfull |= 1 << i;
            continue;
        }
        if (!nct_learn_set(i, next)) { nct_learn_end("an output did not take its duty"); return; }
    }
    nct_lstep++;
    nct_lpass = 0;
    nct_ldone = nct_lfull & nct_lmask;    /* those at full are done */
    if (nct_lstep >= NCT_NSTEP || nct_ldone == nct_lmask) { nct_learn_end(0); return; }
    for (int i = 0; i < nfan; i++) nct_lprev[i] = fan_rpm[i];
}

/* the learned file: /var/lib/devios/fancurves.json, the shared format (docs/fans.md).  No port I/O here: the board's
 * settings are the ones read at the start (or saved before the first write) */
static int nct_json(char *b, size_t cap)
{
    char host[32] = "unknown";            /* as sensors_ite.c */
    void *hd = 0;
    size_t hl = 0;
    if (vfs_read_all("/etc/hostname", &hd, &hl, 256) >= 0 && hd) {
        const char *h = hd;
        size_t k = 0;
        while (k < hl && k < sizeof host - 1 && h[k] > ' ' && h[k] != '"' && h[k] != '\\') { host[k] = h[k]; k++; }
        if (k) host[k] = 0;
        if (host[0] >= 'a' && host[0] <= 'z') host[0] = (char)(host[0] - 32);
        kmfree(hd);
    }
    int n = cat(b, cap, 0, "{ \"machine\": \"%s\", \"chip\": \"%s\", \"learned\": %s%s%s,\n  \"fans\": [", host, nct_chip,
                nct_learned ? "\"" : "", nct_learned ? nct_lwhen : "null", nct_learned ? "\"" : "");
    int k = 0;
    for (int i = 0; i < nfan; i++) {
        if (!fan_vis[i] && nct_lmax[i] <= 0) continue;
        int have = (nct_seen | nct_taken) >> i & 1, m = have ? nct_sv_mode[i] >> 4 : -1;
        n = cat(b, cap, n, "%s\n    { \"name\": \"%s\", \"index\": %d, ", k++ ? "," : "", fan_lab[i] ? fan_lab[i] : "Fan", i + 1);
        if (m == 4) {
            n = cat(b, cap, n, "\"firmware_curve\": [");
            for (int p = 0; p < 4; p++) n = cat(b, cap, n, "%s[%d, %d]", p ? ", " : "", nct_sv_tt[i][p], nct_pct(nct_sv_pt[i][p]));
            n = cat(b, cap, n, ", [%d, %d]], \"firmware_curve_source\": \"registers bank %#x 0x21-0x24, 0x27-0x2a, critical 0x35-0x37 (SmartFan IV)\", ",
                    nct_sv_crit[i], nct_pct(nct_sv_critpwm[i]), nct_out_bank[i]);
        } else if (have)
            n = cat(b, cap, n, "\"firmware_curve\": null, \"firmware_curve_source\": \"registers bank %#x: %s\", ", nct_out_bank[i],
                    m == 0 ? "a fixed duty (manual mode)" : m == 1 ? "Thermal Cruise (a target temperature)" : m == 2 ? "Speed Cruise (a target speed)" : "another mode");
        else n = cat(b, cap, n, "\"firmware_curve\": null, \"firmware_curve_source\": null, ");
        if (have) n = cat(b, cap, n, "\"mode\": %d, \"duty_now\": %d, \"temp_source\": \"%s\", ", m, nct_pct(nct_sv_duty[i]), nct_src_name(nct_sv_src[i]));
        if (nct_lmax[i] > 0) {
            n = cat(b, cap, n, "\"duty_rpm\": [");
            for (int s = 0, c = 0; s < NCT_NSTEP; s++)
                if (nct_lrpm[i][s] >= 0) n = cat(b, cap, n, "%s[%d, %d]", c++ ? ", " : "", nct_lduty[s], nct_lrpm[i][s]);
            n = cat(b, cap, n, "], \"min_duty_spinning\": %d, \"max_rpm\": %d, \"full_duty\": %d }", nct_lmin[i], nct_lmax[i], nct_pct(nct_full(i)));
        } else n = cat(b, cap, n, "\"duty_rpm\": null, \"min_duty_spinning\": null, \"max_rpm\": null }");
    }
    n = gpu_json_fans(b, cap, n, &k);     /* the graphics card's fans, as observed (sensors_gpu.c; "index" 101 on) */
    n = cat(b, cap, n, "\n  ],\n  \"temps\": [ { \"name\": \"CPU\", \"source\": \"%s\" }", intel ? "coretemp" : zen ? "k10temp" : "none");
    unsigned seen = 0;
    for (int s = 1; s <= 2; s++)
        if (nct_sane(nct_tfix[s - 1])) { n = cat(b, cap, n, ", { \"name\": \"%s\", \"source\": \"%s %s\" }", nct_src_what(s), nct_chip, nct_src_name(s)); seen |= 1u << s; }
    for (int i = 0; i < nct_nout; i++) {
        int s = nct_tsrc[i];
        if (!s || (seen >> s & 1u) || !fan_vis[i]) continue;
        seen |= 1u << s;
        n = cat(b, cap, n, ", { \"name\": \"%s\", \"source\": \"%s %s\" }", nct_src_what(s), nct_chip, nct_src_name(s));
    }
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        if (d && d->vendor == 0x10DE && d->bus) { n = cat(b, cap, n, ", { \"name\": \"GPU\", \"source\": \"nvidia\" }"); break; }
    }
    return cat(b, cap, n, " ] }\n");
}

static void nct_json_write(void)
{
    struct clock_tm tm;
    int64_t now = clock_time();
    if (now > 1000000000) {
        clock_localtime(now, &tm);
        ksnprintf(nct_lwhen, sizeof nct_lwhen, "%04d-%02d-%02dT%02d:%02d", tm.year, tm.mon, tm.mday, tm.hour, tm.min);
    } else ksnprintf(nct_lwhen, sizeof nct_lwhen, "unknown");
    nct_json_len = nct_json(nct_json_buf, sizeof nct_json_buf);
    vfs_mkdir_p("/var/lib/devios", 0755);
    int r = vfs_write_all("/var/lib/devios/fancurves.json", nct_json_buf, (size_t)nct_json_len);
    klog(r < 0 ? KLOG_WARN : KLOG_INFO, "sensors: /var/lib/devios/fancurves.json %s (%d bytes)", r < 0 ? "not written" : "written", nct_json_len);
}

/* the floors a learn of before left (this chip's file only): low goes down to min_duty_spinning + 10 points; and
 * high's duty from its duty_rpm (nct_pick_full: a fan that turned faster under 100% gets that duty at high) */
static int nct_floor_tries;
static void nct_floor_load(void)
{
    if (nct_learned || nct_floor_tries >= 3) return;
    nct_floor_tries++;
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all("/var/lib/devios/fancurves.json", &d, &len, 16384) < 0 || !d) return;
    const char *s = d;
    char want[40];
    ksnprintf(want, sizeof want, "\"chip\": \"%s\"", nct_chip);
    if (find(s, want)) {
        for (const char *p = find(s, "\"index\": "); p; p = find(p + 1, "\"index\": ")) {
            int i = (int)kstrtol(p + 9, 0, 10) - 1;
            const char *nx = find(p + 1, "\"index\": "), *m = find(p, "\"min_duty_spinning\": "), *dr = find(p, "\"duty_rpm\": [");
            if (i < 0 || i >= NCT_NFAN) continue;
            if (m && (!nx || m < nx)) {
                int v = (int)kstrtol(m + 21, 0, 10);
                if (v >= 10 && v <= 90) { nct_low_fl[i] = ((v + 10) * 255 + 50) / 100; nct_lmin[i] = v; }
            }
            if (dr && (!nx || dr < nx)) {   /* [[100, 1303], [80, 1967], ...] */
                int du[16], rp[16], k = 0;
                const char *q = dr + 13;
                while (k < 16 && *q == '[') {
                    char *e;
                    du[k] = (int)kstrtol(q + 1, &e, 10);
                    if (*e != ',') break;
                    rp[k] = (int)kstrtol(e + 1, &e, 10);
                    if (*e != ']') break;
                    k++;
                    q = e + 1;
                    if (*q == ',') q++;
                    while (*q == ' ') q++;
                }
                nct_full_raw[i] = nct_pick_full(du, rp, k);
                if (nct_full_raw[i])
                    klog(KLOG_INFO, "sensors: fan%d turned faster under 100%% when learned: high gives it %d%%", i + 1, nct_pct(nct_full_raw[i]));
            }
        }
        nct_floor_tries = 3;
    }
    kmfree(d);
}

/* fan_control's first word for this chip (CPU 0, before anything else): 1 it did the pass (a shutdown, the learning) */
static void give_back(const char *why);   /* sensors.c */
static int cpu_mc(void);
static int nct_ctl_pre(void)
{
    int (*stopping)(void) = (int (*)(void))(uintptr_t)mod_symbol("power_stopping");
    if (nct_down || (stopping && stopping())) {
        nct_down = 1;
        nct_learn_on = nct_learn_req = 0;
        give_back("the machine shuts down");
        return 1;
    }
    if (nct_learn_req && !nct_learn_on) { nct_learn_req = 0; nct_learn_on = 1; nct_lstep = -1; nct_lt = 0; }
    if (nct_learn_on) { nct_learn_pass(cpu_mc()); return 1; }
    nct_floor_load();
    return 0;
}

/* `sensors curve [learn]` (any CPU: no port I/O; the poller starts the learning) */
static int nct_curve_cmd(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[2], "learn")) {
        if (nct_learn_on || nct_learn_req) { p_printf("sensors: already learning the fan curves\n"); return 1; }
        nct_learn_req = 1;
        p_printf("sensors: learning the fan curves of the %s: every fan at 100%% down to 20%%, about a minute and loud;\n"
                 "  `sensors curve` shows the result, also in /var/lib/devios/fancurves.json\n", nct_name);
        return 0;
    }
    if (argc != 2) { p_printf("usage: sensors curve [learn]\n"); return 2; }
    if (nct_learn_on || nct_learn_req) { p_printf("sensors: learning the fan curves (step %d of %d)\n", nct_lstep + 1, NCT_NSTEP); return 0; }
    static char b[4096];
    nct_json(b, sizeof b);
    p_printf("%s", b);
    return 0;
}
