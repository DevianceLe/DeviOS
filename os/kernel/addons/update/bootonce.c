/* bootonce.c -- (part of update.ko: update_mod.c includes it) "restart into Windows once" (kernel/bootonce.h).
 *
 * The request goes into the boot area's sector BOOTONCE_LBA, through the block layer's gate as "root": only a DeviOS that
 * devios.efi started from a boot partition of its own or from its image file (area_info(): a start through the BIOS's stage 2
 * would never read it), and only into our own boot partition (bootdev.h).  /proc/bootslot: "once windows", "once cancel"; its
 * text has the line "once none|asked|went|not WHY".  Every name here is this file's own (update.ko is swapped while it runs). */
#include "bootonce.h"
#include "io.h"

/* the RTC as the chip holds it, as devios.efi's GetTime reads it: 1, or 0 when it gives nothing usable */
static int bootonce_rtc(struct bootonce *o)
{
    static const uint8_t reg[6] = { 0, 2, 4, 7, 8, 9 };
    uint8_t r[6], s[6], b;
    int same = 0;
    for (int tries = 0; tries < 10 && !same; tries++) {
        for (int t = 0; t < 100000; t++) { outb(0x70, 0x0A); if (!(inb(0x71) & 0x80)) break; }
        for (int i = 0; i < 6; i++) { outb(0x70, reg[i]); r[i] = inb(0x71); }
        for (int t = 0; t < 100000; t++) { outb(0x70, 0x0A); if (!(inb(0x71) & 0x80)) break; }
        for (int i = 0; i < 6; i++) { outb(0x70, reg[i]); s[i] = inb(0x71); }
        same = !memcmp(r, s, 6);
    }
    outb(0x70, 0x0B);
    b = inb(0x71);
    int bin = b & 4, pm = !(b & 2) && (r[2] & 0x80);
    uint32_t v[6];
    for (int i = 0; i < 6; i++) {
        uint8_t x = i == 2 ? r[i] & 0x7F : r[i];
        v[i] = bin ? x : (uint32_t)(x & 15) + (uint32_t)(x >> 4) * 10;
    }
    if (pm) v[2] = v[2] % 12 + 12;
    if (!same || v[4] < 1 || v[4] > 12 || v[3] < 1 || v[3] > 31 || v[2] > 23 || v[1] > 59 || v[0] > 59) return 0;
    o->year = (uint16_t)(2000 + v[5]); o->month = (uint8_t)v[4]; o->day = (uint8_t)v[3];
    o->hour = (uint8_t)v[2]; o->minute = (uint8_t)v[1]; o->second = (uint8_t)v[0];
    return 1;
}

/* our boot partition, open for writing; 0 and why */
static blk_dev *bootonce_dev(char *why, size_t cap)
{
    if (!area_info()) {
        ksnprintf(why, cap, "only a DeviOS that devios.efi started (from a boot partition or an image file) can do this; this one did not start that way");
        return 0;
    }
    blk_dev *d = boot_dev(why, cap);
    if (d && blk_allow_write(d, "root")) { ksnprintf(why, cap, "its boot partition /dev/%s cannot be written", d->name); return 0; }
    return d;
}

/* "once windows": the request, written and read back; "once cancel": the sector emptied */
static int bootonce_cmd(struct ptext *t, const char *what)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    char why[200] = "";
    int ask = !strcmp(what, "windows"), rc;
    if (!ask && strcmp(what, "cancel")) return -EINVAL;
    blk_dev *d = bootonce_dev(why, sizeof why);
    struct bootonce *o = d ? kzalloc(sizeof *o) : 0;
    if (!d || !o) {
        ptext_printf(t, "%s\n", d ? "out of memory" : why);
        return d ? -ENOMEM : -ENODEV;
    }
    rc = blk_read(d, BOOTONCE_LBA, 1, o);
    uint32_t gen = !rc && bootonce_ok(o, bi->disk_sig) ? o->generation : 0;
    memset(o, 0, sizeof *o);
    if (ask) {
        memcpy(o->magic, BOOTONCE_MAGIC, 8);
        o->state = BOOTONCE_ASKED;
        o->target = BOOTONCE_WINDOWS;
        o->disk_sig = bi->disk_sig;
        o->generation = gen + 1;
        o->rtc_ok = (uint8_t)bootonce_rtc(o);
        o->check = 0u - bootonce_sum(o);
    }
    rc = write_image(d, BOOTONCE_LBA, (const uint8_t *)o, sizeof *o);
    kmfree(o);
    if (rc) { ptext_printf(t, "writing sector %u of /dev/%s: %s\n", BOOTONCE_LBA, d->name, kstrerror(rc)); return rc; }
    klog(KLOG_NOTICE, "bootonce: %s", ask ? "the next start of devios.efi goes to Windows Boot Manager, once" : "the request to start Windows once is taken back");
    ptext_printf(t, "ok\n");
    return 0;
}

/* /proc/bootslot's line: "once none|asked|went|not WHY" */
static void bootonce_text(struct ptext *t)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    char why[200];
    blk_dev *d = area_info() ? boot_dev(why, sizeof why) : 0;
    struct bootonce *o = d ? kmalloc(sizeof *o) : 0;
    const char *st = "none";
    if (o && !blk_read(d, BOOTONCE_LBA, 1, o) && bootonce_ok(o, bi->disk_sig)) {
        o->why[sizeof o->why - 1] = 0;
        st = o->state == BOOTONCE_ASKED ? "asked" : o->state == BOOTONCE_WENT ? "went" : o->state == BOOTONCE_NOT ? "not" : "none";
        ptext_printf(t, "once %s %s\n", st, o->state == BOOTONCE_NOT ? o->why : "");
    } else ptext_printf(t, "once none\n");
    kmfree(o);
}
