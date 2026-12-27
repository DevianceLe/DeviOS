/* gfxaccel.h -- the compositor's drawing on the graphics chip, one interface for
 *
 * The core does not include this file and knows nothing of it: kernel.bin is the same with or without it.
 * /dev/gfxaccel (the add-on's own node, vfs_synth_node_mod), which dv-compositor (user/comp/comp_gxa.c)
 * opens.  Only one graphics add-on drives a machine's screen, so only one registers.
 *
 *   GXA_SCENE  the composed scene = the core's back buffer (/dev/fb's mmap at offset 0), vga_w pixels a row;
 *   GXA_POOL   a block of RAM that the device lends dv-compositor (mmap of /dev/gfxaccel at offset 0) for its
 * Two operations: FILL (a rectangle with one colour) and COPY (a rectangle from one place to another; the
 * source and destination of one COPY must not overlap).  A pixel is a dword 0x00RRGGBB (the high byte is
 * copied as it is; FILL writes the colour as given).
 *
 * THE CALLS (ioctl on the open file; Linux ioctl numbers, arg = a pointer):
 *                 says how many it took (a prefix: from op[queued] on, the caller draws with the CPU).
 *                 'ticket' out names the batch for SYNC; GXA_RUN_DONE in 'flags' = already finished.
 *                 batch drew may be trusted (the caller draws every rectangle of it again with the CPU) and
 * The caller must not touch what a batch reads or writes between RUN and SYNC.
 *
 * rectangle, so the picture is always the one the CPU would have drawn.
 *
 * -ENODEV, dv-compositor composes with the CPU at once and asks again every 2 s); on: back after an off; check on|off.
 *
 * THE POOL never goes back to the kernel's heap while the add-on lives on: a crash or an update of the add-on
 * leaves the old pool to the process that mapped it (a new instance makes a new one, with a new pool_id). */
#ifndef GFXACCEL_H
#define GFXACCEL_H
#include <stdint.h>

#define GXA_DEV        "/dev/gfxaccel"
#define GXA_VERSION    1
#define GXA_IOC_INFO   0x47584101u
#define GXA_IOC_RUN    0x47584102u
#define GXA_IOC_SYNC   0x47584103u
#define GXA_OPS_MAX    128

enum { GXA_FILL = 1, GXA_COPY = 2 };
enum { GXA_SCENE = 0, GXA_POOL = 1 };

#define GXA_CAP_FILL   1u
#define GXA_CAP_COPY   2u
#define GXA_CAP_ASYNC  4u
#define GXA_INFO_CHECK 1u        /* dvsys gfxaccel check on: the caller draws every rectangle again with the CPU and counts
                                    the pixels that differ (dv-compositor asks INFO every 2 s) */

struct gxa_info {
    uint32_t version, caps;
    uint32_t pool_bytes, pool_id; /* 0 bytes: no pool (scene only) */
    uint32_t token, flags;        /* flags: GXA_INFO_CHECK */
    int32_t scene_w, scene_h;
    char engine[32];              /* "radeon-sdma", "intel-blt", ... */
};

/* a surface: which memory; for the pool the byte offset of its pixel (0, 0) and its pitch in pixels
 * (the scene's are 0 and vga_w, whatever is given) */
struct gxa_surf { uint32_t mem, off, pitch, pad; };

struct gxa_op {
    uint32_t kind, color;         /* GXA_FILL: color */
    struct gxa_surf dst, src;     /* GXA_COPY: src too */
    int32_t dx, dy, sx, sy, w, h;
};

#define GXA_RUN_DONE   1u
struct gxa_batch {
    uint32_t n, token;            /* in */
    uint32_t queued, flags;       /* out */
    uint32_t ticket, pad;         /* out */
    struct gxa_op op[GXA_OPS_MAX];
};

/* ---- the add-on's side (kernel/addons/gpu/gfxaccel.c; not for programs) */
#ifndef GXA_NO_ENGINE
struct module;
/* its pool offsets are inside the pool. */
struct gxa_engine {
    const char *name;
    uint32_t caps;                /* GXA_CAP_* */
    uint32_t pool_max;            /* the most pool it can reach (bytes, a multiple of 4096); 0: no pool */

    int  (*map_pool)(void *pool, uint32_t bytes);
    void (*unmap_pool)(void);
    /* queue one: 0 queued, < 0 not (the caller does this one and every one after it with the CPU) */
    int  (*fill)(const struct gxa_surf *d, int x, int y, int w, int h, uint32_t color);
    int  (*copy)(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int h);

    int  (*kick)(void);

    int  (*wait)(void);
};
/* 0 = none any more */
int  gxa_register(const struct gxa_engine *e, struct module *owner);
void gxa_unregister(const struct gxa_engine *e);
void gxa_init_mod(struct module *owner);   /* the add-on's init: the self-test "gxa" */
void gxa_exit(void);              /* the add-on's exit: the device file goes */
#endif
#endif
