/* bootonce.h -- "restart into Windows once" (image-root): one sector of the boot area.
 *
 * DeviOS cannot set the firmware's BootNext: the kernel calls no UEFI runtime service.  So `restart-to windows` (user/sys/slots.c,
 * through /proc/bootslot: kernel/addons/update/bootonce.c) leaves a request here and restarts.  devios.efi (boot/efi/once.c) reads
 * it at its next start, writes its answer over it, and when the answer is yes starts \EFI\Microsoft\Boot\bootmgfw.efi from the EFI
 * partition it was started from, once.  The start after Windows is the firmware's again.  It says yes only when
 *   - the request is whole and made for this boot area (its signature),
 *   - this start is the firmware's first entry (BootCurrent = BootOrder[0]): when DeviOS was chosen for this start (BootNext, the
 *     firmware's menu), the request is not taken, it is answered "not",
 *   - it is at most BOOTONCE_MAX_S old by the computer's clock (RTC), when both sides could read it,
 *   - Windows Boot Manager is there.
 * Otherwise DeviOS starts, and the answer says why.  Only devios.efi starts it: a start through the BIOS's stage 2 never reads it.
 *
 *   boot area + BOOTONCE_LBA (inside the boot area, used by nothing else; 65500 is devios.efi's line, 65535 the slots) */
#ifndef BOOTONCE_H
#define BOOTONCE_H
#include <stdint.h>

#define BOOTONCE_LBA      65534u
#define BOOTONCE_MAGIC    "DVONCE01"
#define BOOTONCE_ASKED    1u                    /* the next start of devios.efi goes to Windows Boot Manager */
#define BOOTONCE_WENT     2u                    /* it did */
#define BOOTONCE_NOT      3u                    /* it did not: why[] */
#define BOOTONCE_WINDOWS  1u
#define BOOTONCE_MAX_S    1800u

struct bootonce {
    char     magic[8];                          /* +0 */
    uint32_t state, target;                     /* +8 BOOTONCE_* */
    uint32_t disk_sig, generation;              /* +16 the boot area's signature (bootinfo's disk_sig); +1 at every request */
    uint16_t year;                              /* +24 the RTC when it was asked, as the chip holds it (local time or UTC alike) */
    uint8_t  month, day, hour, minute, second, rtc_ok;
    char     why[96];                           /* +32 devios.efi's answer, NUL-terminated */
    uint8_t  zero[380];                         /* +128 */
    uint32_t check;                             /* +508 the 128 words add up to 0 */
} __attribute__((packed));
_Static_assert(sizeof(struct bootonce) == 512, "one sector");

static inline uint32_t bootonce_sum(const void *s)
{
    const uint8_t *b = (const uint8_t *)s;
    uint32_t v = 0;
    for (int i = 0; i < 512; i += 4) v += (uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24;
    return v;
}
/* whole, and this boot area's */
static inline int bootonce_ok(const struct bootonce *o, uint32_t sig)
{
    for (int i = 0; i < 8; i++) if (o->magic[i] != BOOTONCE_MAGIC[i]) return 0;
    return !bootonce_sum(o) && o->disk_sig == sig && sig;
}
/* seconds of a calendar time (no time zone: both sides read the same chip) */
static inline int64_t bootonce_secs(uint32_t y, uint32_t mo, uint32_t d, uint32_t h, uint32_t mi, uint32_t s)
{
    int64_t yy = (int64_t)y - (mo <= 2), era, days;
    uint32_t m3 = mo > 2 ? mo - 3 : mo + 9;
    era = yy / 400;
    int64_t yoe = yy - era * 400, doy = (153 * m3 + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    days = era * 146097 + doe - 730425;
    return days * 86400 + h * 3600 + mi * 60 + s;
}
#endif
