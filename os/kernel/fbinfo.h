/* fbinfo.h -- a picture whose memory lies above 4 GiB (image-root: hybrid laptops and cards with
 * resizable BARs put the firmware's framebuffer at 0x7fa10000000 and the like).
 *
 * struct bootinfo's lfb has 32 bits and keeps its form.  devios.efi (boot/efi/main.c, screen_set) then hands over:
 *   - in bootinfo: BI_VBE with lfb = a stand-in, 16 MiB of memory below 4 GiB that the E820 block calls reserved, and its pitch:
 *     a kernel that does not know this block runs on that, without a picture (the network and the installer work);
 *   - BI_FB64 and this block at FB_INFO_ADDR: the real picture's address and pitch (width and height are bootinfo's), for a kernel
 *     that knows it (mem.c maps it write-combining, vga.c draws there). */
#ifndef FBINFO_H
#define FBINFO_H
#include <stdint.h>
#include "bootinfo.h"

#define BI_FB64        0x80u                    /* beside bootinfo.h's BI_* (and imgmap.h's BI_IMAGE) */
#define FB_INFO_ADDR   0x05E0                   /* behind struct img_info (0x5C0), below stage 2's hand-off code at 0x600 */
#define FB_INFO_MAGIC  0x34364246u              /* "FB64" */
#define FB_STANDIN     0x1000000u               /* the stand-in: 16 MiB, on a 2 MiB boundary (mem.c maps that much write-combining) */
struct fb_info {
    uint32_t magic, bytes;                      /* FB_INFO_MAGIC, sizeof (struct fb_info) */
    uint64_t base;                              /* the picture's memory, physical: above 4 GiB */
    uint32_t pitch, zero;                       /* bytes from one row to the next */
};

/* the real picture when devios.efi handed one over above 4 GiB, or 0 */
static inline const struct fb_info *fb_info(void)
{
    const volatile struct bootinfo *b = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    const struct fb_info *f = (const struct fb_info *)(uintptr_t)FB_INFO_ADDR;
    if (b->magic != BOOTINFO_MAGIC || (b->flags & (BI_VBE | BI_FB64)) != (BI_VBE | BI_FB64)) return 0;
    return f->magic == FB_INFO_MAGIC && f->bytes >= sizeof *f && f->base >= 0x100000000ull && f->base < (1ull << 46) &&
           f->pitch >= 4u * b->width && f->pitch <= 0x10000u ? f : 0;
}
#endif
