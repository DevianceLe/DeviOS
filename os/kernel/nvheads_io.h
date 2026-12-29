/* nvheads_io.h -- /dev/nvheads, the heads of the add-on nvidia-heads.ko (docs/multi-monitor.md), for dv-compositor.
 * Plain C, shared by the add-on (kernel/addons/nvidia/nvheads.c) and the compositor (user/comp/comp_sys.c).
 *
 *   NVH_INFO   struct nvh_info out: the heads that are up (each with its picture in the card's memory).
 *   mmap       offset NVH_MMAP_OFF(i), length pitch x h: head i's picture, write-combined, 32-bit X8R8G8B8 pixels,
 *              pitch bytes a row.  What is written there is on the monitor at its next scan (one picture a head, no flips).
 *              A head with NVH_CONSOLE shows the kernel's screen itself: the compositor draws there through /dev/fb as before.
 *   NVH_DAMAGE arg = struct nvh_damage in: counted (frames and rectangles a head, /proc/driver/nvidia/heads).  It answers 0, or
 *              NVH_HELD: the machine powers off or restarts and the kernel fades the heads with its own screen; the compositor
 *              draws on them no more.  With 0 rectangles it is only that question (no frame counted).
 * A program reaches them through ioctl(2) on the device (Linux ABI: the request and a pointer). */
#ifndef NVHEADS_IO_H
#define NVHEADS_IO_H
#include <stdint.h>

#define NVH_DEV       "/dev/nvheads"
#define NVH_MAX       4
#define NVH_INFO      0x4E480001u
#define NVH_DAMAGE    0x4E480002u
#define NVH_MMAP_OFF(i) ((uint64_t)(i) << 28)

struct nvh_head {
    char     name[16];          /* the connector as Linux names it: "DP-1", "HDMI-A-1" */
    int32_t  w, h;              /* the mode */
    uint32_t pitch;             /* bytes a row of the picture */
    uint32_t mhz;               /* refresh in mHz */
    uint32_t mm_w, mm_h;        /* the monitor's size (EDID), 0 if not known */
    char     mfr[4];            /* the monitor's maker, three letters (EDID) */
    uint32_t display;           /* NVIDIA's display id */
    int32_t  head;              /* the card's head */
    uint32_t flags;             /* NVH_CONSOLE: this head shows the kernel's own screen (/dev/fb, the firmware's picture) */
};
#define NVH_CONSOLE   1u

struct nvh_info {
    uint32_t n;                 /* heads up */
    uint32_t stage;             /* the add-on's stage (2: heads up) */
    struct nvh_head h[NVH_MAX];
};

struct nvh_damage { uint32_t head, rects; };
#define NVH_HELD      1             /* NVH_DAMAGE's answer: the head is the kernel's now (the shutdown's fade) */
#endif
