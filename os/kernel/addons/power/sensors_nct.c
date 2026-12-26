// SPDX-License-Identifier: GPL-2.0-or-later
/* Follows Linux's nct6775 (Copyright (C) 2012 Guenter Roeck; derived from w83627ehf, Copyright (C) 2005-2012 Jean Delvare, 2006 Yuan Mu (Winbond),
 * Rudolf Marek, David Hubbard, Daniel J Blueman, 2010 Sheng-Yuan Huang (Nuvoton), and from w83627hf, Copyright (C) 2003 Mark Studebaker). */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* sensors_nct.c -- part of the module "sensors" (included by sensors.c): the
 * fans on a Nuvoton NCT6791D Super I/O chip (the B360M board has one).
 * Reading writes nothing on the chip but the documented steps it needs, each
 * put back as it was.  Control (below, "step 2") only puts connected fans'
 * outputs at full speed and gives each its own saved mode and duty back; it
 * never goes lower (fans 4 and 5 of the B360M stand still below 30%), since
 * the core's fan guard cannot reach this chip on a panic or a shutdown.
 *
 * The logic follows Linux's drivers/hwmon/nct6775-platform.c and
 * nct6775-core.c (GPL-2.0-or-later; read from the v6.12 tag); this file has
 * their licence for that reason:
 *   - the chip: at the config port 0x2E, else 0x4E: enter with 0x87 0x87,
 *     the id in registers 0x20/0x21, masked with 0xFFF8; only 0xC800 (the
 *     NCT6791D) goes on.  Any other id: the exit sequence (0xAA to the port,
 *     0x02 to register 0x02), nothing else;
 *   - the monitor: logical device 0x0B (selected through register 0x07,
 *     the one selected before put back), its address in 0x60/0x61 (aligned
 *     to 8; the index port is address + 5, the data port + 6), its enable
 *     bit 0 of 0x30, and register 0x28 bit 4 (set: the monitor's ports are
 *     not mapped).  Linux sets the enable bit and clears bit 4 when it needs
 *     to; here such a chip is left as it is and not read;
 *   - the fans: bank 4 (bank select: register 0x4E), registers 0xC0 + 2n
 *     (high byte) and 0xC1 + 2n (low byte), the speed in rpm (the NCT6779
 *     and later count rpm directly); inputs 1 to 6.  The bank before is put
 *     back after each pass.  A fan is connected once its input has read
 *     more than 0 rpm.
 * Off with sensors.sio=0 on the command line; never on a Dell (its fans are
 * the SMM's) nor under a hypervisor. */

#define SIO_LDSEL     0x07
#define SIO_DEVID     0x20
#define SIO_ENABLE    0x30
#define SIO_ADDR      0x60
#define NCT_LD_HWM    0x0B
#define NCT_HM_LOCK   0x28                /* bit 4: the monitor's I/O mapping is off */
#define NCT6791_ID    0xC800
#define NCT_ID_MASK   0xFFF8
#define NCT_BANK      0x4E
#define NCT_NFAN      6

static uint16_t nct_port, nct_ix;         /* the config port; the monitor's index port (its data port is next) */
static uint16_t nct_id;
static int nct_bad;                       /* passes in a row where the bank did not take */

static void sio_enter(uint16_t p) { outb(p, 0x87); outb(p, 0x87); }
static void sio_exit(uint16_t p) { outb(p, 0xAA); outb(p, 0x02); outb((uint16_t)(p + 1), 0x02); }
static uint8_t sio_in(uint16_t p, uint8_t reg) { outb(p, reg); return inb((uint16_t)(p + 1)); }
static void sio_select(uint16_t p, uint8_t ld) { outb(p, SIO_LDSEL); outb((uint16_t)(p + 1), ld); }

static void nct_probe(void)
{
    static const uint16_t ports[2] = { 0x2E, 0x4E };
    for (int i = 0; i < 2; i++) {
        uint16_t p = ports[i];
        sio_enter(p);
        uint16_t id = (uint16_t)(sio_in(p, SIO_DEVID) << 8 | sio_in(p, SIO_DEVID + 1));
        if ((id & NCT_ID_MASK) != NCT6791_ID) {
            sio_exit(p);
            if (id != 0xFFFF && id != 0) klog(KLOG_INFO, "sensors: the Super I/O at %#x has id %#x, not an NCT6791D: left alone", p, id);
            continue;
        }
        uint8_t was = sio_in(p, SIO_LDSEL);
        sio_select(p, NCT_LD_HWM);
        uint16_t a = (uint16_t)((sio_in(p, SIO_ADDR) << 8 | sio_in(p, SIO_ADDR + 1)) & ~7);
        uint8_t en = sio_in(p, SIO_ENABLE), lock = sio_in(p, NCT_HM_LOCK);
        sio_select(p, was);
        sio_exit(p);
        if (!a || a >= 0xFFF0 || !(en & 1) || (lock & 0x10)) {
            klog(KLOG_INFO, "sensors: NCT6791D (id %#x) at %#x: its monitor is %s; not read", id, p,
                 !a || a >= 0xFFF0 ? "at no address" : !(en & 1) ? "switched off" : "not mapped (register 0x28 bit 4)");
            return;
        }
        nct_port = p;
        nct_id = id;
        nct_ix = (uint16_t)(a + 5);
        return;
    }
}

/* one pass: every input's rpm into r[] (-1 no reading); 0, or -1 when the bank did not take */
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
        if (!ok) continue;
        outb(ix, (uint8_t)(0xC0 + 2 * i));
        int hi = inb(dt);
        outb(ix, (uint8_t)(0xC1 + 2 * i));
        int v = hi << 8 | inb(dt);
        if (v < 30000) r[i] = v;
    }
    outb(ix, NCT_BANK);
    outb(dt, was);
    return ok ? 0 : -1;
}

/* ---- step 2: full speed on the connected fans' outputs, and the board's own settings back.
 * As nct6775's pwm_enable 0 ("off": manual mode, duty 255): the duty (bank n, register 0x09) first, then the mode
 * (register 0x02 bits 7:4 = 0), for output n of 1, 2, 3, 8, 9, 0xA (Linux's NCT6775_REG_PWM / _FAN_MODE).  Before the
 * first write both registers of each output are saved; giving back writes them in the reverse order, exactly as saved,
 * and an output that does not read back so (the mode; the duty too when the board's mode is manual) keeps its saved
 * values and is written again at the next pass.
 * No other level: what the board must keep if this module stops (a panic, a shutdown: the core's fan guard knows
 * only Dell's calls) is at or above its own. */
static const uint8_t nct_out_bank[NCT_NFAN] = { 1, 2, 3, 8, 9, 0xA };
static uint8_t nct_sv_mode[NCT_NFAN], nct_sv_duty[NCT_NFAN];
static int nct_taken;                     /* a mask of the outputs that are ours (saved) */

static int nct_bank_rw(uint8_t bank, uint8_t reg, int val)   /* val < 0: read; -1 when the bank did not take */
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

/* outputs in mask at full speed; the new ones saved first.  The mask of those that are full now */
static int nct_full(int mask)
{
    int ok = 0;
    for (int i = 0; i < NCT_NFAN; i++) {
        if (!(mask >> i & 1)) continue;
        uint8_t b = nct_out_bank[i];
        if (!(nct_taken >> i & 1)) {
            int m = nct_bank_rw(b, 0x02, -1), d = nct_bank_rw(b, 0x09, -1);
            if (m < 0 || d < 0) continue;
            nct_sv_mode[i] = (uint8_t)m;
            nct_sv_duty[i] = (uint8_t)d;
            nct_taken |= 1 << i;
            klog(KLOG_INFO, "sensors: fan%d's output: the board's mode %#x, duty %d saved", i + 1, m, d);
        }
        int m = nct_bank_rw(b, 0x02, -1), d = nct_bank_rw(b, 0x09, -1);
        if (d != 255) nct_bank_rw(b, 0x09, 255);
        if (m >= 0 && (m & 0xF0)) nct_bank_rw(b, 0x02, m & 0x0F);
        if (nct_bank_rw(b, 0x09, -1) == 255 && (nct_bank_rw(b, 0x02, -1) & 0xF0) == 0) ok |= 1 << i;
    }
    return ok;
}

static int nct_fail[NCT_NFAN];             /* passes an output's own settings have not read back */
/* A fan the board stops when it is cool reads 0 and is not counted at the start.  On the way to full speed (max,
 * manual high, the 90 C guard) the outputs whose fan reads 0 go to full too, for 10 s: those whose fan turns count as
 * connected and stay; the others get their saved mode and duty back (full on an output without a fan does no harm). */
static int nct_try, nct_drop;              /* outputs on trial; outputs whose own settings go back */
static uint64_t t_try;

/* the saved outputs in mask back; one that does not read back as saved keeps its bit and its values: again at the
 * next pass.  The mask of those not back */
static int nct_restore_mask(int mask)
{
    int left = 0;
    for (int i = 0; i < NCT_NFAN; i++) {
        if (!(mask >> i & 1) || !(nct_taken >> i & 1)) continue;
        uint8_t b = nct_out_bank[i];
        nct_bank_rw(b, 0x02, nct_sv_mode[i]);
        nct_bank_rw(b, 0x09, nct_sv_duty[i]);
        int m = nct_bank_rw(b, 0x02, -1), d = nct_bank_rw(b, 0x09, -1);
        if (m == nct_sv_mode[i] && (d == nct_sv_duty[i] || (m & 0xF0))) {   /* in its own fan mode the chip moves the duty itself */
            klog(KLOG_INFO, "sensors: fan%d's output back to the board's mode %#x, duty %d", i + 1, nct_sv_mode[i], nct_sv_duty[i]);
            nct_taken &= ~(1 << i);
            nct_fail[i] = 0;
            continue;
        }
        left |= 1 << i;
        if (nct_fail[i]++ % 30 == 0)
            klog(KLOG_WARN, "sensors: fan%d's output reads mode %#x, duty %d, not the board's %#x, %d: tried again every 2 s", i + 1, m, d,
                 nct_sv_mode[i], nct_sv_duty[i]);
    }
    return left;
}

static int nct_restore(void) { return nct_restore_mask(nct_taken); }   /* 0 all back */
