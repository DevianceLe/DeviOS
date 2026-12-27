/* nobody can see its screen).
 *
 * devios.efi asks the firmware for KLM_BYTES at KLM_AT (the kernel's unused stretch between 16 and 32 MiB, linker.ld; KLM_AT2
 * when that is taken), as reserved memory.  At its start it first looks whether the start before left a log there, puts the end of
 * it into start.log (boot/efi/trace.c), and makes the area new for this start: the head page, then a ring of KLM_DATA bytes of text.
 * It tells the kernel with BI_KLOG and the area's address at KLOG_MIRROR_AT.  The kernel (debug.c) writes every byte of its log
 * ring there too, and the cache lines to RAM at once (clflush): a computer that hangs and is restarted by hand keeps it, as long
 * as the firmware leaves memory alone over a warm restart.  Nothing else is in it: no checksum over the text, which changes all
 * the time; the head page says how much there is. */
#ifndef KLOGMIRROR_H
#define KLOGMIRROR_H
#include <stdint.h>
#include "bootinfo.h"

#define BI_KLOG         0x100u                  /* beside bootinfo.h's BI_* (BI_IMAGE 0x40 in imgmap.h, BI_FB64 0x80 in fbinfo.h) */
#define KLOG_MIRROR_AT  0x05F8                  /* one 64-bit word: the area's physical address (behind struct fb_info) */
#define KLM_AT          0x01E00000u             /* 30 MiB */
#define KLM_AT2         0x01C00000u             /* 28 MiB */
#define KLM_MAGIC       "DVKLOGM1"
#define KLM_DATA        0x100000u               /* 1 MiB of text */
#define KLM_BYTES       (KLM_DATA + 4096u)

struct klog_mirror {
    char     magic[8];                          /* KLM_MAGIC */
    uint32_t size, head;                        /* KLM_DATA; bytes written since this start (the ring's end) */
    uint64_t boot;                              /* devios.efi's mark for this start (the time it read) */
    uint32_t writer, zero;                      /* 1 once the kernel took it */
};

static inline uint8_t *klm_text(const struct klog_mirror *m) { return (uint8_t *)m + 4096; }

/* a whole head page, made by devios.efi: the area or 0 */
static inline struct klog_mirror *klm_valid(void *area)
{
    struct klog_mirror *m = (struct klog_mirror *)area;
    const char *k = KLM_MAGIC;
    for (int i = 0; i < 8; i++) if (m->magic[i] != k[i]) return 0;
    return m->size == KLM_DATA ? m : 0;
}
/* devios.efi: the area new for this start */
static inline void klm_reset(void *area, uint64_t boot)
{
    struct klog_mirror *m = (struct klog_mirror *)area;
    const char *k = KLM_MAGIC;
    for (int i = 0; i < 8; i++) m->magic[i] = k[i];
    m->size = KLM_DATA;
    m->head = 0;
    m->boot = boot;
    m->writer = m->zero = 0;
}
/* the kernel: n more bytes */
static inline void klm_write(struct klog_mirror *m, const char *s, uint32_t n)
{
    uint8_t *d = klm_text(m);
    uint32_t h = m->head;
    for (uint32_t i = 0; i < n; i++) d[(h + i) & (KLM_DATA - 1)] = (uint8_t)s[i];
    m->head = h + n;
}
/* devios.efi: the last bytes there are, at most cap, oldest first, into out: how many */
static inline uint32_t klm_tail(const struct klog_mirror *m, char *out, uint32_t cap)
{
    uint32_t n = m->head < KLM_DATA ? m->head : KLM_DATA;
    const uint8_t *d = klm_text(m);
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++) out[i] = (char)d[(m->head - n + i) & (KLM_DATA - 1)];
    return n;
}
#endif
