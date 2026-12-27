// SPDX-License-Identifier: GPL-2.0-or-later
/* Follows Linux's it87 (Copyright (C) 2001 Chris Gauthron, 2005-2010 Jean Delvare). */
/* sensors_ite.c -- part of the module "sensors" (included by sensors.c):  Read only: nothing on
 * the chip is written but the steps a reading needs (the key, the logical device, the exit), each
 * put back as it was; the board keeps its own fan control.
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
 * when no NCT6791D answered. */

#define ITE_LD_EC     0x04
#define ITE_NFAN      5

static uint16_t ite_port, ite_ix, ite_id;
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
}

static const char *ite_ty_nm(int t) { return t == 6 ? "the CPU's own" : t == 3 ? "thermal diode" : t == 4 ? "thermistor" : "off"; }
