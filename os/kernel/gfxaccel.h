/* gfxaccel.h -- the compositor's drawing on the graphics chip, one interface for
 * every graphics add-on (amdgpu: SDMA; intelgfx: the blitter; docs/gfxaccel.md).
 *
 * The core does not include this file and knows nothing of it: kernel.bin is the same with or without it.
 * A graphics add-on that has an engine includes kernel/addons/gpu/gfxaccel.c (one copy of the device's
 * code in each add-on's unit) and registers its engine with gxa_register(); that makes the device file
 * /dev/gfxaccel (the add-on's own node, vfs_synth_node_mod), which dv-compositor (user/comp/comp_gxa.c)
 * opens.  Only one graphics add-on drives a machine's screen, so only one registers.
 *
 * WHAT THE ENGINE DRAWS.  Rectangles in two kinds of memory, both RAM:
 *   GXA_SCENE  the composed scene = the core's back buffer (/dev/fb's mmap at offset 0), vga_w pixels a row;
 *   GXA_POOL   a block of RAM that the device lends dv-compositor (mmap of /dev/gfxaccel at offset 0) for its
 *              windows' pixels and the wallpaper, so the engine reaches them (identity-mapped, contiguous,
 *              mapped once into the engine's address space).
 * Two operations: FILL (a rectangle with one colour) and COPY (a rectangle from one place to another; the
 * source and destination of one COPY must not overlap).  A pixel is a dword 0x00RRGGBB (the high byte is
 * copied as it is; FILL writes the colour as given).
 *
 * THE CALLS (ioctl on the open file; Linux ioctl numbers, arg = a pointer):
 *   GXA_IOC_INFO  struct gxa_info out: the engine, what it does, the pool's size and its token.
 *   GXA_IOC_RUN   struct gxa_batch in: the engine queues ops from the first on and starts them; 'queued' out
 *                 says how many it took (a prefix: from op[queued] on, the caller draws with the CPU).
 *                 'ticket' out names the batch for SYNC; GXA_RUN_DONE in 'flags' = already finished.
 *                 -EAGAIN: the token is not the device's any more (the engine was started again; INFO again:
 *                 the same pool_id means the same pool, go on with the new token); -ENODEV: no engine now.
 *   GXA_IOC_SYNC  arg = the ticket: 0 when the batch is done, < 0 when the engine failed: then nothing the
 *                 batch drew may be trusted (the caller draws every rectangle of it again with the CPU) and
 *                 the engine is off (RUN answers -ENODEV) until the add-on starts it again.
 * The caller must not touch what a batch reads or writes between RUN and SYNC.
 *
 * Every rectangle is checked and clipped against its memory by gfxaccel.c before the engine sees it.
 * What the engine cannot do (an op it refuses, a full ring, a failure) the CPU does as before, rectangle by
 * rectangle, so the picture is always the one the CPU would have drawn.
 *
 * /proc/gfxaccel (the add-on's): the engine and its counters.  dvsys gfxaccel off: the engine is not used (RUN answers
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
#define GXA_CAP_ASYNC  4u        /* RUN returns while the engine works (else RUN waits and SYNC is free) */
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
/* A rectangle the engine is given is already inside its memory; its pool offsets are inside the pool. */
struct gxa_engine {
    const char *name;
    uint32_t caps;                /* GXA_CAP_* */
    uint32_t pool_max;            /* the most pool it can reach (bytes, a multiple of 4096); 0: no pool */
    /* the pool (page-aligned RAM, bytes long) into the engine's address space: 0, or < 0 (scene only) */
    int  (*map_pool)(void *pool, uint32_t bytes);
    void (*unmap_pool)(void);
    /* queue one: 0 queued, < 0 not (the caller does this one and every one after it with the CPU) */
    int  (*fill)(const struct gxa_surf *d, int x, int y, int w, int h, uint32_t color);
    int  (*copy)(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int h);
    /* start what was queued: 0 (with GXA_CAP_ASYNC still running), < 0 failed (the engine turns itself off) */
    int  (*kick)(void);
    /* wait for what was started: 0 done, < 0 failed (the engine turns itself off) */
    int  (*wait)(void);
};
/* gfxaccel.c: the engine is there (the device file is made on the first call); 0 = none any more */
int  gxa_register(const struct gxa_engine *e, struct module *owner);
void gxa_unregister(const struct gxa_engine *e);
void gxa_init_mod(struct module *owner);   /* the add-on's init: the self-test "gxa" */
void gxa_exit(void);              /* the add-on's exit: the device file goes */
#endif
#endif
