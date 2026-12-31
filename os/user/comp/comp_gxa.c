/* comp_gxa.c -- dv-compositor's side of /dev/gfxaccel (kernel/gfxaccel.h): the
 * scene's copies on the graphics chip, whichever drives the screen (the Radeon's SDMA, Intel's blitter;
 * docs/gfxaccel.md).
 *
 *  - The pool: the device lends us RAM its engine reaches.  The windows' surfaces (wm.c's layers) and the
 *    wallpaper are allocated there (gxa_alloc; first fit in 4 KiB pages), so the engine can copy them into
 *    the scene.  What does not fit is ordinary memory, and the CPU composes it as before.
 *  - A frame: wm.c splits the damage into rectangles that are one plain copy (a window's opaque inside,
 *    or the wallpaper) and the rest; the copies go to the engine in one batch (gxa_run), the CPU composes
 *    the rest meanwhile, gxa_sync waits; then the frame is presented.  Whatever the engine did not take,
 *    or a batch that failed, the CPU draws (wm.c), so every frame is the one the CPU would have drawn.
 *  - Start-up check: a fill and a copy inside the pool must read back right, else the engine is not used.
 *  - Several screens: the canvas of all of them is the device's scene (GXA_IOC_SCENE, mapped), so the engine
 *    composes into it as into the one screen's back buffer; a device or engine without one leaves that canvas to the CPU.
 *  - comp.gxa=0 turns it off; comp.gxa_check=1 composes every rectangle the engine drew again with the CPU
 *    and counts the pixels that differ ("gxa: check: ..."), comp.gxa_min=N the smallest rectangle (pixels)
 *    worth a trip to the engine (default 4096).
 * Log lines start with "gxa: ". */
#include "ui_priv.h"
#include "comp.h"
#define GXA_NO_ENGINE
#include "gfxaccel.h"

static int gx_fd = -1, gx_on, gx_paused;          /* paused: the engine was switched off (-ENODEV); asked again every 2 s */
static struct gxa_info gx_in;
static uint8_t *gx_pool;
static uint32_t gx_bytes;
static uint32_t gx_ticket, gx_done;
static uint8_t *gx_scn;                           /* the device's scene, mapped: the canvas of several screens (GXA_IOC_SCENE) */
static size_t gx_scn_bytes;
static struct gxa_batch gx_b;
int gxa_check_on, gxa_min_px = 4096;
uint64_t gxa_frames, gxa_rects, gxa_px, gxa_cpu_rects, gxa_refused, gxa_fails;

/* ------------------------------------------------------------ the pool's blocks */
/* pools of driver instances before this one (an update or a crash of the add-on): still our memory, never
 * given back, only no longer reached by the engine */
#define GX_OLD_MAX 4
static struct { uint8_t *p; uint32_t n; } old_pool[GX_OLD_MAX];
static int nold;
#define GX_BLK_MAX 160
static struct { uint32_t off, len; int used; } blk[GX_BLK_MAX];
static int nblk;

void *gxa_alloc(size_t bytes)
{
    if (!gx_pool || !bytes || bytes > gx_bytes) return 0;
    uint32_t need = (uint32_t)((bytes + 4095) & ~(size_t)4095);
    for (int i = 0; i < nblk; i++) {
        if (blk[i].used || blk[i].len < need) continue;
        if (blk[i].len > need) {
            if (nblk >= GX_BLK_MAX) return 0;
            for (int j = nblk; j > i + 1; j--) blk[j] = blk[j - 1];
            nblk++;
            blk[i + 1].off = blk[i].off + need;
            blk[i + 1].len = blk[i].len - need;
            blk[i + 1].used = 0;
            blk[i].len = need;
        }
        blk[i].used = 1;
        return gx_pool + blk[i].off;
    }
    return 0;
}

/* 1 when p was the pool's (given back), 0 when it is ordinary memory (the caller frees it) */
int gxa_free(void *p)
{
    for (int i = 0; i < nold; i++)
        if ((uint8_t *)p >= old_pool[i].p && (uint8_t *)p < old_pool[i].p + old_pool[i].n) return 1;   /* left as it is */
    if (!gx_pool || (uint8_t *)p < gx_pool || (uint8_t *)p >= gx_pool + gx_bytes) return 0;
    uint32_t off = (uint32_t)((uint8_t *)p - gx_pool);
    for (int i = 0; i < nblk; i++) {
        if (blk[i].off != off || !blk[i].used) continue;
        blk[i].used = 0;
        if (i + 1 < nblk && !blk[i + 1].used) {          /* merge with the next, then the previous */
            blk[i].len += blk[i + 1].len;
            for (int j = i + 1; j < nblk - 1; j++) blk[j] = blk[j + 1];
            nblk--;
        }
        if (i > 0 && !blk[i - 1].used) {
            blk[i - 1].len += blk[i].len;
            for (int j = i; j < nblk - 1; j++) blk[j] = blk[j + 1];
            nblk--;
        }
        return 1;
    }
    return 1;                                            /* inside the pool but not a block: never ours to free */
}

/* the byte offset of p in the pool when the engine may read [p, p + bytes), else -1 */
static long pool_off(const void *p, size_t bytes)
{
    if (!gx_on || (const uint8_t *)p < gx_pool || (const uint8_t *)p + bytes > gx_pool + gx_bytes) return -1;
    return (long)((const uint8_t *)p - gx_pool);
}

int gxa_in_pool(const void *p, size_t bytes) { return pool_off(p, bytes) >= 0; }

/* ------------------------------------------------------------ the device */
static long gx_ioctl(uint32_t req, long arg) { return dv_syscall(16, gx_fd, req, arg, 0, 0, 0); }

static void gx_off(const char *why)
{
    if (!gx_on) return;
    gx_on = 0;
    klog(KLOG_WARN, "gxa: off: %s; the CPU composes everything (%llu frames, %llu rectangles by the engine)", why,
         (unsigned long long)gxa_frames, (unsigned long long)gxa_rects);
}

/* ------------------------------------------------------------ several screens: the canvas is the device's scene */
static void *gx_scene_map(int w, int h)
{
    struct gxa_scene q = { w, h, 0, 0 };
    if (gx_fd < 0 || gx_ioctl(GXA_IOC_SCENE, (long)&q) < 0 || (uint64_t)q.bytes < (uint64_t)w * (uint64_t)h * 4u) return 0;
    void *p = dv_mmap(0, q.bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, gx_fd, (long)GXA_SCENE_MMAP);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) {
        struct gxa_scene z = { 0, 0, 0, 0 };
        gx_ioctl(GXA_IOC_SCENE, (long)&z);
        return 0;
    }
    gx_scn = p;
    gx_scn_bytes = q.bytes;
    klog(KLOG_INFO, "gxa: the canvas of several screens (%dx%d) is the device's scene: the engine composes into it", w, h);
    return p;
}

/* comp_sys.c's outputs_setup: a canvas of several screens in the device's scene while the engine is on, else 0 (ordinary memory) */
void *gxa_scene_canvas(int w, int h) { return gx_on && !gx_scn ? gx_scene_map(w, h) : 0; }

/* the canvas p goes (outputs set up again): 1 when it was the device's scene, unmapped now, the device's scene the screen's again */
int gxa_scene_release(void *p)
{
    if (!p || (uint8_t *)p != gx_scn) return 0;
    dv_munmap(gx_scn, gx_scn_bytes);
    gx_scn = 0;
    gx_scn_bytes = 0;
    struct gxa_scene z = { 0, 0, 0, 0 };
    if (gx_fd >= 0) gx_ioctl(GXA_IOC_SCENE, (long)&z);
    return 1;
}

/* the canvas of several screens moved into a new scene of the device's (the first start, a driver started again): 0 done */
static int gx_scene_take(void)
{
    uint8_t *was = gx_scn;
    size_t wasb = gx_scn_bytes;
    gx_scn = 0;
    void *p = gx_scene_map(vga_w, vga_h);
    if (!p) { gx_scn = was; gx_scn_bytes = wasb; return -1; }
    void *old = comp_canvas_move(p);
    if (old == was) dv_munmap(was, wasb);        /* an earlier driver's scene: its memory stays that driver's */
    else if (old) dv_munmap(old, ((size_t)vga_w * (size_t)vga_h * 4 + 4095) & ~(size_t)4095);
    return 0;
}

/* the engine's scene is the canvas now: one screen (the core's back buffer), or several in the device's scene */
static int gx_scene_ours(void) { return !comp_canvas_own() || (gx_scn && (uint8_t *)vga_backbuf_rw() == gx_scn); }

/* multimon: the canvas was set up again (comp_relayout); the engine goes on when its scene is the new canvas */
void gxa_relayout(void)
{
    if (!gx_on) return;
    struct gxa_info in;
    if (gx_scene_ours() && gx_ioctl(GXA_IOC_INFO, (long)&in) == 0 && in.scene_w == vga_w && in.scene_h == vga_h) {
        gx_in.scene_w = in.scene_w;
        gx_in.scene_h = in.scene_h;
        return;
    }
    gx_off("the desktop is over several screens now, and the engine reaches no canvas of that size");
}

/* the start-up check: a fill and a copy inside the pool read back right */
static int gx_selfcheck(void)
{
    uint32_t *a = gxa_alloc(64 * 16 * 4), *b = gxa_alloc(64 * 16 * 4);
    int ok = 0;
    if (!a || !b) goto out;
    for (int i = 0; i < 64 * 16; i++) { a[i] = 0x01010101u * (uint32_t)(i & 7); b[i] = 0; }
    memset(&gx_b, 0, 24);
    gx_b.op[0] = (struct gxa_op){ GXA_FILL, 0x00C0FFEEu, { GXA_POOL, (uint32_t)pool_off(a, 4096), 64, 0 }, { 0, 0, 0, 0 }, 8, 2, 0, 0, 40, 10 };
    gx_b.op[1] = (struct gxa_op){ GXA_COPY, 0, { GXA_POOL, (uint32_t)pool_off(b, 4096), 64, 0 }, { GXA_POOL, (uint32_t)pool_off(a, 4096), 64, 0 },
                                  0, 0, 0, 0, 64, 16 };
    gx_b.n = 2;
    gx_b.token = gx_in.token;
    if (gx_ioctl(GXA_IOC_RUN, (long)&gx_b) < 0 || gx_b.queued != 2) goto out;
    if (!(gx_b.flags & GXA_RUN_DONE) && gx_ioctl(GXA_IOC_SYNC, gx_b.ticket) < 0) goto out;
    int bad = 0;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 64; x++) {
            uint32_t want = x >= 8 && x < 48 && y >= 2 && y < 12 ? 0x00C0FFEEu : 0x01010101u * (uint32_t)((y * 64 + x) & 7);
            bad += a[y * 64 + x] != want;
            bad += b[y * 64 + x] != want;
        }
    if (bad) klog(KLOG_WARN, "gxa: check: %d words of a fill and a copy read back wrong", bad);
    ok = !bad;
out:
    if (a) gxa_free(a);
    if (b) gxa_free(b);
    return ok;
}

/* 1 on, 0 not now (no engine yet: try again), -1 not at all */
static int gx_try(int quiet)
{
    gx_fd = dv_open(GXA_DEV, 2 | DV_O_CLOEXEC, 0);
    if (gx_fd < 0) {
        if (!quiet) klog(KLOG_INFO, "gxa: no %s (%d) yet: no graphics engine; the CPU composes (asked again for 2 minutes)", GXA_DEV, gx_fd);
        return 0;
    }
    if (comp_canvas_own()) {                    /* several screens: the canvas into the device's scene (the pool is then made for its wallpaper too) */
        struct gxa_info pk;
        if (!gx_scene_ours() || gx_ioctl(GXA_IOC_INFO, (long)&pk) < 0 || pk.scene_w != vga_w || pk.scene_h != vga_h) gx_scene_take();
    } else {                                    /* one screen: the core's back buffer (a scene that a compositor before us asked for goes) */
        struct gxa_scene z = { 0, 0, 0, 0 };
        gx_ioctl(GXA_IOC_SCENE, (long)&z);
    }
    memset(&gx_in, 0, sizeof gx_in);
    if (gx_ioctl(GXA_IOC_INFO, (long)&gx_in) < 0 || gx_in.version != GXA_VERSION || !gx_in.token ||
        !(gx_in.caps & GXA_CAP_COPY) || !gx_in.pool_bytes || gx_in.scene_w != vga_w || gx_in.scene_h != vga_h) {
        if (!quiet) klog(KLOG_INFO, "gxa: the device has no engine with a pool for this screen yet (engine %s, caps %u, pool %u); the CPU composes",
                         gx_in.engine[0] ? gx_in.engine : "?", gx_in.caps, gx_in.pool_bytes);
        dv_close(gx_fd);
        gx_fd = -1;
        return 0;
    }
    void *p = dv_mmap(0, gx_in.pool_bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, gx_fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) {
        klog(KLOG_WARN, "gxa: the pool could not be mapped; the CPU composes");
        dv_close(gx_fd);
        gx_fd = -1;
        return -1;
    }
    gx_pool = p;
    gx_bytes = gx_in.pool_bytes;
    blk[0].off = 0; blk[0].len = gx_bytes; blk[0].used = 0;
    nblk = 1;
    gx_on = 1;
    if (!gx_selfcheck()) { gx_off("the start-up check failed"); return -1; }
    klog(KLOG_INFO, "gxa: on: engine %s (%s), pool %u MiB; windows and the wallpaper are copied into the scene by it%s", gx_in.engine,
         gx_in.caps & GXA_CAP_ASYNC ? "beside the CPU" : "the CPU waits", gx_bytes >> 20, gxa_check_on ? "; every rectangle checked (comp.gxa_check=1)" : "");
    return 1;
}

static int gx_retry;                                     /* 1: ask again (gxa_tick) */
static int gx_chk_cmdline;                               /* comp.gxa_check=1: always, whatever dvsys gfxaccel says */
static int gx_late_said;                                 /* the 2 minutes' line was logged */
static uint64_t gx_first_ms, gx_next_ms;

void gxa_init(void)
{
    if (!kcmdline_int("comp.gxa", 1)) { klog(KLOG_INFO, "gxa: off (comp.gxa=0)"); return; }
    gxa_check_on = gx_chk_cmdline = (int)kcmdline_int("comp.gxa_check", 0);
    gxa_min_px = (int)kcmdline_int("comp.gxa_min", 4096);
    gx_first_ms = clock_ms();
    gx_next_ms = gx_first_ms + 2000;
    gx_retry = gx_try(0) == 0;
}

/* wm_tick: an engine that came after us (its add-on loads beside the desktop); 1 when it is there now */
int gxa_tick(void)
{
    uint64_t now = clock_ms();
    if (gx_pool && gx_fd >= 0 && (gx_on || gx_paused) && now >= gx_next_ms) {   /* the device's word: check mode, the engine back */
        struct gxa_info in;
        gx_next_ms = now + 2000;
        long r = gx_ioctl(GXA_IOC_INFO, (long)&in);
        if (r < 0 && gx_paused) {                        /* the add-on's file went (an update, a crash): open it again */
            int fd = dv_open(GXA_DEV, 2 | DV_O_CLOEXEC, 0);
            if (fd < 0) return 0;
            dv_close(gx_fd);
            gx_fd = fd;
            r = gx_ioctl(GXA_IOC_INFO, (long)&in);
        }
        if (r < 0) return 0;
        if (gx_paused && in.token && (in.scene_w != vga_w || in.scene_h != vga_h) && comp_canvas_own() && gx_scene_take() == 0 &&
            gx_ioctl(GXA_IOC_INFO, (long)&in) < 0) return 0;         /* several screens: a driver started again has no scene of ours yet */
        if (!gx_chk_cmdline && gxa_check_on != ((in.flags & GXA_INFO_CHECK) != 0)) {
            gxa_check_on = (in.flags & GXA_INFO_CHECK) != 0;
            klog(KLOG_INFO, "gxa: check %s", gxa_check_on ? "on: every rectangle the engine draws is drawn again by the CPU and compared" : "off");
        }
        if (!gx_paused || !in.token || !in.pool_bytes || in.version != GXA_VERSION || in.scene_w != vga_w || in.scene_h != vga_h) return 0;
        if (in.pool_id == gx_in.pool_id) {
            gx_in = in;
            gx_paused = 0;
            gx_on = 1;
            klog(KLOG_INFO, "gxa: the engine %s is on again", in.engine);
            return 0;
        }
        /* a new instance of the driver with a pool of its own: ours from now on, the surfaces move there (wm.c) */
        if (nold >= GX_OLD_MAX) { gx_paused = 0; klog(KLOG_INFO, "gxa: the driver was started again too often; the CPU composes"); return 0; }
        void *p = dv_mmap(0, in.pool_bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, gx_fd, 0);
        if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) return 0;
        old_pool[nold].p = gx_pool;
        old_pool[nold].n = gx_bytes;
        nold++;
        gx_pool = p;
        gx_bytes = in.pool_bytes;
        blk[0].off = 0; blk[0].len = gx_bytes; blk[0].used = 0;
        nblk = 1;
        gx_in = in;
        gx_paused = 0;
        gx_on = 1;
        if (!gx_selfcheck()) { gx_off("the new driver's start-up check failed"); return 0; }
        klog(KLOG_INFO, "gxa: the driver was started again: engine %s, its new pool taken", in.engine);
        return 1;
    }
    if (!gx_retry || gx_pool) return 0;
    if (now < gx_next_ms) return 0;
    int late = now - gx_first_ms > 120000;          /* after 2 minutes: every 30 s (an add-on loaded live later on) */
    gx_next_ms = now + (late ? 30000 : 2000);
    if (late && !gx_late_said) { gx_late_said = 1; klog(KLOG_INFO, "gxa: no graphics engine came within 2 minutes; the CPU composes (asked again every 30 s)"); }
    int r = gx_try(1);
    if (r) gx_retry = 0;
    return r > 0;
}

int gxa_ready(void) { return gx_on; }

/* ------------------------------------------------------------ a frame's batch */
void gxa_begin(void) { gx_b.n = 0; gx_done = 1; }

/* one copy from the pool into the scene: 0 added, < 0 not (the caller composes it) */
int gxa_add_copy(const uint32_t *src, int spitch, int sx, int sy, int dx, int dy, int w, int h)
{
    if (!gx_on || gx_b.n >= GXA_OPS_MAX || w <= 0 || h <= 0 || spitch <= 0 || !gx_scene_ours()) return -1;
    long off = pool_off(src, (size_t)((sy + h - 1) * spitch + sx + w) * 4);
    if (off < 0) return -1;
    struct gxa_op *o = &gx_b.op[gx_b.n++];
    memset(o, 0, sizeof *o);
    o->kind = GXA_COPY;
    o->dst.mem = GXA_SCENE;
    o->src.mem = GXA_POOL;
    o->src.off = (uint32_t)off;
    o->src.pitch = (uint32_t)spitch;
    o->sx = sx; o->sy = sy; o->dx = dx; o->dy = dy; o->w = w; o->h = h;
    return 0;
}

/* the batch to the engine: how many ops it took (a prefix), < 0 none (it is off now) */
int gxa_run(void)
{
    if (!gx_on || !gx_b.n) return 0;
    for (int tries = 0; tries < 2; tries++) {
        gx_b.token = gx_in.token;
        long r = gx_ioctl(GXA_IOC_RUN, (long)&gx_b);
        if (r == -EAGAIN) {                              /* the engine was started again: the same pool goes on */
            struct gxa_info in;
            if (gx_ioctl(GXA_IOC_INFO, (long)&in) < 0 || in.pool_id != gx_in.pool_id || !in.token) {
                gx_on = 0;                           /* another instance of the driver: gxa_tick takes its pool */
                gx_paused = 1;
                klog(KLOG_INFO, "gxa: the driver was started again; the CPU composes until its pool is taken");
                return -1;
            }
            gx_in = in;
            continue;
        }
        if (r == -ENODEV) {                              /* switched off, or stopped: the CPU now, asked again in gxa_tick */
            gx_on = 0;
            gx_paused = 1;
            klog(KLOG_INFO, "gxa: the engine is off now; the CPU composes (asked again every 2 s)");
            return -1;
        }
        if (r < 0) { gxa_fails++; gx_off("a batch failed"); return -1; }
        gx_ticket = gx_b.ticket;
        gx_done = (gx_b.flags & GXA_RUN_DONE) != 0;
        gxa_refused += gx_b.n - gx_b.queued;
        return (int)gx_b.queued;
    }
    gx_off("the engine keeps being started again");
    return -1;
}

/* the batch has landed: 0, or < 0 (nothing it drew may be trusted; the engine is off now) */
int gxa_sync(void)
{
    if (gx_done) return 0;
    gx_done = 1;
    if (gx_ioctl(GXA_IOC_SYNC, gx_ticket) < 0) { gxa_fails++; gx_off("a batch did not finish"); return -1; }
    return 0;
}

const char *gxa_engine(void) { return gx_on ? gx_in.engine : 0; }
