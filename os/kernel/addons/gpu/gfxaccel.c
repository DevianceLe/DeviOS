/* gfxaccel.c -- /dev/gfxaccel, the compositor's fills and copies on the graphics
 * chip (the interface: kernel/gfxaccel.h; the whole picture: docs/gfxaccel.md).
 *
 * One copy of this file goes into each graphics add-on's unit (amdgpu.c, intelgfx.c):
 * #include "gfxaccel.c" after the engine's code, then gxa_register(&engine, self) once the engine works,
 * gxa_unregister(&engine) when it stops, gxa_exit() in the add-on's exit.  Everything here is the
 * add-on's own (its device file, its pool): the core is not changed and does not include gfxaccel.h.
 *
 * What it does for every engine alike: the device file, the pool (made at the first INFO, mapped into the
 * engine once), the checks of every op (memory, bounds, overlap) before the engine sees it, the batch's
 * order (a new RUN first waits for the batch before), and the way back: an engine that fails is dropped
 * at once, SYNC says so, and dv-compositor draws that batch's rectangles with the CPU.
 * Log lines start with "gxa: ". */
#include "gfxaccel.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vga.h"
#include "vfs.h"
#include "uproc.h"
#include "task.h"
#include "input.h"
#include "r3apps.h"
#include "ptext.h"
#include "modcmd.h"

static const struct gxa_engine *gxa_e;
static struct module *gxa_mod;
static int gxa_node;
static void *gxa_pool_raw, *gxa_pool;
static uint32_t gxa_pool_bytes, gxa_pool_id, gxa_pool_on;
static int gxa_pool_mapped;                     /* a process mapped the pool: from then on it is never made again */
static uint32_t gxa_token, gxa_ticket, gxa_fail_ticket;
static int gxa_busy;                            /* a batch started and not yet waited for */
static uint64_t gxa_runs, gxa_queued, gxa_refused, gxa_fails;
static struct gxa_batch gxa_b;                  /* system calls into a module's node run one at a time */
static const struct gxa_engine *gxa_parked;     /* switched off by /proc/gfxaccel: "on" brings it back */
static uint32_t gxa_flags;                      /* GXA_INFO_CHECK */
static int gxa_proc;
/* the device's scene (GXA_IOC_SCENE): dv-compositor's canvas of several screens, RAM the engine reaches; 0: the core's back buffer.
 * Like the pool, a scene never goes back to the heap while the add-on lives on (a process may map it); a later ask of the same
 * size or smaller takes a kept one again */
static void *gxa_scn;
static uint32_t gxa_scn_bytes, gxa_scn_id;
static int gxa_scn_w, gxa_scn_h, gxa_scn_on;     /* on: the engine reaches it now */
#define GXA_SCN_KEEP 4
static struct { void *p; uint32_t bytes; } gxa_scn_kept[GXA_SCN_KEEP];
static int gxa_scn_n;

static void gxa_scene_attach(void)
{
    if (!gxa_e || !gxa_scn || gxa_scn_on) return;
    if (gxa_e->map_scene && gxa_e->map_scene(gxa_scn, gxa_scn_bytes) == 0) gxa_scn_on = 1;
    else klog(KLOG_WARN, "gxa: %s cannot reach the scene of %dx%d: dv-compositor composes that canvas with the CPU", gxa_e->name,
              gxa_scn_w, gxa_scn_h);
}

static void gxa_scene_detach(void)
{
    if (gxa_scn_on && gxa_e && gxa_e->unmap_scene) gxa_e->unmap_scene();
    gxa_scn_on = 0;
}

static void gxa_drop(const char *why)
{
    if (!gxa_e) return;
    klog(KLOG_WARN, "gxa: %s: %s; the CPU draws everything again (%llu batches, %llu ops by the engine)", gxa_e->name, why,
         (unsigned long long)gxa_runs, (unsigned long long)gxa_queued);
    gxa_scene_detach();
    if (gxa_pool_on && gxa_e->unmap_pool) gxa_e->unmap_pool();
    gxa_pool_on = 0;
    gxa_e = 0;
    gxa_token++;
    gxa_fails++;
}

/* wait for the batch in flight: 0, or -EIO (the engine is dropped, that batch's ticket remembered) */
static int gxa_wait_busy(void)
{
    if (!gxa_busy) return 0;
    gxa_busy = 0;
    if (!gxa_e) { gxa_fail_ticket = gxa_ticket; return -EIO; }
    if (gxa_e->wait() < 0) {
        gxa_fail_ticket = gxa_ticket;
        gxa_drop("a batch did not finish");
        return -EIO;
    }
    return 0;
}

/* the pool, made once per add-on instance and never given back (a process may still map it) */
static void gxa_pool_make(void)
{
    if (gxa_pool || !gxa_e || !gxa_e->pool_max || !gxa_e->map_pool) return;
    uint32_t n = gxa_e->pool_max & ~4095u;
    if (gxa_scn && gxa_e->pool_big > n) {      /* a canvas of several screens: its wallpaper (as big as the canvas) beside the windows */
        uint64_t want = (uint64_t)gxa_scn_bytes + n;
        n = (uint32_t)(want < gxa_e->pool_big ? want : gxa_e->pool_big) & ~4095u;
    }
    void *raw = kmalloc((size_t)n + 4096);
    if (!raw) { klog(KLOG_WARN, "gxa: no memory for a pool of %u MiB; the engine draws into the scene only", n >> 20); return; }
    gxa_pool_raw = raw;
    gxa_pool = (void *)(((uintptr_t)raw + 4095) & ~(uintptr_t)4095);
    memset(gxa_pool, 0, n);
    gxa_pool_bytes = n;
    gxa_pool_id = (uint32_t)(clock_us() ^ ((uintptr_t)gxa_pool >> 12)) | 1u;
}

static void gxa_pool_attach(void)
{
    if (!gxa_e || gxa_pool_on) return;
    gxa_pool_make();
    if (!gxa_pool) return;
    if (gxa_e->map_pool(gxa_pool, gxa_pool_bytes) == 0) {
        gxa_pool_on = 1;
        klog(KLOG_INFO, "gxa: %s reaches the pool (%u MiB)", gxa_e->name, gxa_pool_bytes >> 20);
    } else klog(KLOG_WARN, "gxa: %s cannot reach the pool; it draws into the scene only", gxa_e->name);
}

/* ------------------------------------------------------------ the checks */
/* the surface's rectangle lies inside its memory (the scene's pitch is vga_w, or the device's scene's width) */
static int gxa_surf_ok(struct gxa_surf *s, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || w > 16384 || h > 16384 || x > 16383 || y > 16383) return 0;
    if (s->mem == GXA_SCENE && gxa_scn) {
        s->off = 0;
        s->pitch = (uint32_t)gxa_scn_w;
        return gxa_scn_on && x + w <= gxa_scn_w && y + h <= gxa_scn_h;
    }
    if (s->mem == GXA_SCENE) {
        s->off = 0;
        s->pitch = (uint32_t)vga_w;
        return x + w <= vga_w && y + h <= vga_h;
    }
    if (s->mem != GXA_POOL || !gxa_pool_on || (s->off & 3) || !s->pitch || s->pitch > 16384 || (uint32_t)(x + w) > s->pitch) return 0;
    uint64_t end = (uint64_t)s->off + (((uint64_t)(y + h - 1) * s->pitch + (uint64_t)x + (uint64_t)w) << 2);
    return end <= gxa_pool_bytes;
}

/* the bytes a rectangle spans in its memory, to refuse a copy onto itself */
static void gxa_span(const struct gxa_surf *s, int x, int y, int w, int h, uint64_t *a, uint64_t *b)
{
    *a = (uint64_t)s->off + (((uint64_t)y * s->pitch + (uint64_t)x) << 2);
    *b = (uint64_t)s->off + (((uint64_t)(y + h - 1) * s->pitch + (uint64_t)x + (uint64_t)w) << 2);
}

static int gxa_queue(struct gxa_op *o)
{
    if (o->kind == GXA_FILL) {
        if (!(gxa_e->caps & GXA_CAP_FILL) || !gxa_surf_ok(&o->dst, o->dx, o->dy, o->w, o->h)) return -1;
        return gxa_e->fill(&o->dst, o->dx, o->dy, o->w, o->h, o->color);
    }
    if (o->kind != GXA_COPY || !(gxa_e->caps & GXA_CAP_COPY)) return -1;
    if (!gxa_surf_ok(&o->dst, o->dx, o->dy, o->w, o->h) || !gxa_surf_ok(&o->src, o->sx, o->sy, o->w, o->h)) return -1;
    if (o->dst.mem == o->src.mem) {
        uint64_t a0, a1, b0, b1;
        gxa_span(&o->dst, o->dx, o->dy, o->w, o->h, &a0, &a1);
        gxa_span(&o->src, o->sx, o->sy, o->w, o->h, &b0, &b1);
        if (a0 < b1 && b0 < a1) return -1;
    }
    return gxa_e->copy(&o->dst, o->dx, o->dy, &o->src, o->sx, o->sy, o->w, o->h);
}

/* ------------------------------------------------------------ the device file */
static int gxa_run(struct vfs_linux_ioctl *li)
{
    if (ucopy_in(li->mm, &gxa_b, li->arg, 24, 1)) return -EFAULT;
    if (gxa_b.n > GXA_OPS_MAX) return -EINVAL;
    if (gxa_wait_busy() < 0) return -EIO;
    if (!gxa_e) return -ENODEV;
    if (gxa_b.token != gxa_token) return -EAGAIN;
    if (gxa_b.n && ucopy_in(li->mm, gxa_b.op, li->arg + 24, gxa_b.n * sizeof gxa_b.op[0], 1)) return -EFAULT;
    uint32_t q = 0;
    while (q < gxa_b.n && gxa_queue(&gxa_b.op[q]) == 0) q++;
    gxa_b.flags = 0;
    gxa_b.ticket = ++gxa_ticket;
    if (q) {
        gxa_runs++;
        gxa_queued += q;
        if (gxa_e->kick() < 0) {
            gxa_fail_ticket = gxa_ticket;
            gxa_drop("a batch could not be started");
            return -EIO;
        }
        gxa_busy = 1;
        if (!(gxa_e->caps & GXA_CAP_ASYNC)) {
            if (gxa_wait_busy() < 0) return -EIO;
            gxa_b.flags |= GXA_RUN_DONE;
        }
    } else gxa_b.flags |= GXA_RUN_DONE;
    gxa_refused += gxa_b.n - q;
    gxa_b.queued = q;
    return ucopy_out(li->mm, li->arg, &gxa_b, 24, 1) ? -EFAULT : 0;
}

/* GXA_IOC_SCENE: the device's scene of w x h, or (0, 0) the core's back buffer again */
static int gxa_scene_ioc(struct vfs_linux_ioctl *li)
{
    struct gxa_scene q;
    if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
    if (gxa_wait_busy() < 0) return -EIO;       /* no batch draws into a scene that is being changed */
    if (q.w == 0 && q.h == 0) {
        if (gxa_scn) klog(KLOG_INFO, "gxa: the scene is the screen's again (%dx%d)", vga_w, vga_h);
        gxa_scene_detach();
        gxa_scn = 0;
        gxa_scn_w = gxa_scn_h = 0;
        gxa_scn_bytes = 0;
        q.bytes = q.id = 0;
        return ucopy_out(li->mm, li->arg, &q, sizeof q, 1) ? -EFAULT : 0;
    }
    if (q.w <= 0 || q.h <= 0 || q.w > 16384 || q.h > 16384) return -EINVAL;
    uint64_t need = ((uint64_t)q.w * (uint64_t)q.h * 4u + 4095u) & ~4095ull;
    if (need > (256ull << 20)) return -EINVAL;
    if (!gxa_e) return -ENODEV;
    if (!gxa_e->map_scene) return -EOPNOTSUPP;
    gxa_scene_detach();
    void *p = 0;
    uint32_t have = 0;
    for (int i = 0; i < gxa_scn_n && !p; i++)
        if (gxa_scn_kept[i].bytes >= need) { p = gxa_scn_kept[i].p; have = gxa_scn_kept[i].bytes; }
    if (!p) {
        if (gxa_scn_n >= GXA_SCN_KEEP) return -ENOMEM;
        void *raw = kmalloc((size_t)need + 4096);
        if (!raw) { klog(KLOG_WARN, "gxa: no memory for a scene of %dx%d", q.w, q.h); return -ENOMEM; }
        p = (void *)(((uintptr_t)raw + 4095) & ~(uintptr_t)4095);
        have = (uint32_t)need;
        memset(p, 0, have);                     /* a new one only: one kept may be the canvas on the screens (dv-compositor copies it over) */
        gxa_scn_kept[gxa_scn_n].p = p;
        gxa_scn_kept[gxa_scn_n].bytes = have;
        gxa_scn_n++;
    }
    gxa_scn = p;
    gxa_scn_bytes = have;
    gxa_scn_w = q.w;
    gxa_scn_h = q.h;
    gxa_scn_id = (uint32_t)(clock_us() ^ ((uintptr_t)p >> 12)) | 1u;
    gxa_scene_attach();
    if (!gxa_scn_on) {
        gxa_scn = 0;
        gxa_scn_w = gxa_scn_h = 0;
        gxa_scn_bytes = 0;
        return -EOPNOTSUPP;
    }
    klog(KLOG_INFO, "gxa: a scene of %dx%d (%u MiB) for dv-compositor's canvas of several screens, reached by %s", q.w, q.h,
         have >> 20, gxa_e->name);
    /* a pool made before (dv-compositor asked INFO with one screen's scene, or before its canvas was known) and never mapped:
     * made again, big enough for the canvas's wallpaper too */
    uint64_t pwant = (uint64_t)have + (gxa_e->pool_max & ~4095u);
    if (pwant > gxa_e->pool_big) pwant = gxa_e->pool_big;
    if (gxa_pool && !gxa_pool_mapped && gxa_pool_bytes < (pwant & ~4095ull)) {
        if (gxa_pool_on && gxa_e->unmap_pool) gxa_e->unmap_pool();
        gxa_pool_on = 0;
        kmfree(gxa_pool_raw);
        gxa_pool_raw = gxa_pool = 0;
        gxa_pool_bytes = 0;
        gxa_pool_attach();
    }
    q.bytes = have;
    q.id = gxa_scn_id;
    return ucopy_out(li->mm, li->arg, &q, sizeof q, 1) ? -EFAULT : 0;
}

static int gxa_ioctl(void *ctx, uint32_t req, void *arg)
{
    (void)ctx;
    if (req == VFS_IOC_MMAP && ((struct vfs_mmap *)arg)->off == GXA_SCENE_MMAP) {
        struct vfs_mmap *m = arg;
        uint64_t n = (m->len + 4095) >> 12;
        if (!gxa_scn || !n || n > (gxa_scn_bytes >> 12)) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        for (uint64_t i = 0; i < n; i++) m->pages[i] = (uint64_t)(uintptr_t)gxa_scn + (i << 12);   /* identity-mapped */
        return 0;
    }
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        uint64_t n = (m->len + 4095) >> 12;
        if (m->off != 0 || !gxa_pool || !n || n > (gxa_pool_bytes >> 12)) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        gxa_pool_mapped = 1;
        for (uint64_t i = 0; i < n; i++) m->pages[i] = (uint64_t)(uintptr_t)gxa_pool + (i << 12);   /* identity-mapped */
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case GXA_IOC_INFO: {
        struct gxa_info in;
        memset(&in, 0, sizeof in);
        if (gxa_e) gxa_pool_attach();
        in.version = GXA_VERSION;
        in.caps = gxa_e ? gxa_e->caps : 0;
        in.pool_bytes = gxa_pool_on ? gxa_pool_bytes : 0;
        in.pool_id = gxa_pool_on ? gxa_pool_id : 0;
        in.token = gxa_e ? gxa_token : 0;
        in.flags = gxa_flags;
        in.scene_w = gxa_scn ? (gxa_scn_on ? gxa_scn_w : 0) : vga_w;     /* a scene the engine does not reach: none */
        in.scene_h = gxa_scn ? (gxa_scn_on ? gxa_scn_h : 0) : vga_h;
        strlcpy(in.engine, gxa_e ? gxa_e->name : "none", sizeof in.engine);
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    case GXA_IOC_RUN:
        return gxa_run(li);
    case GXA_IOC_SCENE:
        return gxa_scene_ioc(li);
    case GXA_IOC_SYNC: {
        uint32_t t = (uint32_t)li->arg;
        if (gxa_busy && t == gxa_ticket) return gxa_wait_busy();
        return t && t == gxa_fail_ticket ? -EIO : 0;
    }
    }
    return -ENOTTY;
}

static void gxa_close(void *ctx)
{
    (void)ctx;
    if (gxa_busy) gxa_wait_busy();              /* no batch outlives the file that started it */
}

static const struct vfs_node_ops gxa_ops = { .ioctl = gxa_ioctl, .close = gxa_close };

/* ------------------------------------------------------------ /proc/gfxaccel */
static void gxa_text(struct ptext *t)
{
    ptext_printf(t, "engine %s\n", gxa_e ? gxa_e->name : gxa_parked ? "off (dvsys gfxaccel off)" : "none");
    if (gxa_e) ptext_printf(t, "does %s%s%s\n", gxa_e->caps & GXA_CAP_FILL ? "fills " : "", gxa_e->caps & GXA_CAP_COPY ? "copies " : "",
                            gxa_e->caps & GXA_CAP_ASYNC ? "async" : "sync");
    ptext_printf(t, "pool %u MiB %s\n", gxa_pool_bytes >> 20, gxa_pool_on ? "reached by the engine" : "not reached");
    if (gxa_scn) ptext_printf(t, "scene %dx%d the device's (a canvas of several screens), %s\n", gxa_scn_w, gxa_scn_h,
                              gxa_scn_on ? "reached by the engine" : "not reached");
    else ptext_printf(t, "scene %dx%d the screen's\n", vga_w, vga_h);
    ptext_printf(t, "batches %llu\nops %llu\nrefused %llu\nfailures %llu\ncheck %s\n", (unsigned long long)gxa_runs,
                 (unsigned long long)gxa_queued, (unsigned long long)gxa_refused, (unsigned long long)gxa_fails,
                 gxa_flags & GXA_INFO_CHECK ? "on" : "off");
}

/* dvsys gfxaccel [off|on|check on|check off] (user/sys/addon.c): runs inside the program's write, prints to it */
static int gfxaccel_main(int argc, char **argv)
{
    if (argc < 2) {
        p_printf("engine %s\n", gxa_e ? gxa_e->name : gxa_parked ? "off (dvsys gfxaccel on brings it back)" : "none");
        p_printf("pool %u MiB, %s; %llu batches, %llu ops, %llu refused, %llu failures; check %s\n", gxa_pool_bytes >> 20,
                 gxa_pool_on ? "reached by the engine" : "not reached", (unsigned long long)gxa_runs, (unsigned long long)gxa_queued,
                 (unsigned long long)gxa_refused, (unsigned long long)gxa_fails, gxa_flags & GXA_INFO_CHECK ? "on" : "off");
        return 0;
    }
    if (!strcmp(argv[1], "off")) {
        if (!gxa_e) { p_printf("no engine is on\n"); return 0; }
        const struct gxa_engine *e = gxa_e;
        gxa_unregister(e);
        gxa_parked = e;
        klog(KLOG_INFO, "gxa: switched off (dvsys gfxaccel off): dv-compositor composes with the CPU");
        p_printf("off: dv-compositor composes with the CPU from its next frame\n");
        return 0;
    }
    if (!strcmp(argv[1], "on")) {
        if (gxa_e) { p_printf("on already: %s\n", gxa_e->name); return 0; }
        if (!gxa_parked) { p_printf("nothing to switch on: no engine was switched off with dvsys gfxaccel off\n"); return 1; }
        const struct gxa_engine *e = gxa_parked;
        gxa_parked = 0;
        int r = gxa_register(e, gxa_mod);
        p_printf(r ? "failed (%d)\n" : "on: dv-compositor takes the engine again within 2 seconds\n", r);
        return r ? 1 : 0;
    }
    if (!strcmp(argv[1], "check") && argc >= 3) {
        if (!strcmp(argv[2], "on")) gxa_flags |= GXA_INFO_CHECK;
        else gxa_flags &= ~GXA_INFO_CHECK;
        klog(KLOG_INFO, "gxa: check %s (dvsys gfxaccel)", gxa_flags & GXA_INFO_CHECK ? "on" : "off");
        p_printf("check %s: dv-compositor %s within 2 seconds\n", gxa_flags & GXA_INFO_CHECK ? "on" : "off",
                 gxa_flags & GXA_INFO_CHECK ? "draws every engine rectangle again and logs the pixels that differ" : "stops comparing");
        return 0;
    }
    p_printf("Usage: gfxaccel [off|on|check on|check off]\n");
    return 2;
}

MODCMD(gfxaccel, gfxaccel_main)
static struct ptext_file gxa_file = { "/proc/gfxaccel", gxa_text, 0, 0, 0 };

/* ------------------------------------------------------------ self-test "gxa"
 * selftest=gxa (with the stand-ins in QEMU, docs/gfxaccel.md): a Terminal that scrolls (yes), Settings
 * dragged over it and the desktop, the wheel on it, the Terminal raised, stopped and dragged; dv-compositor's own lines tell whether every rectangle
 * the engine drew is what the CPU draws (comp.gxa_check=1), the driver's whether the screen shows the scene. */
static int gxa_tested;
static int gxa_attached(void *arg) { (void)arg; return gxa_e && gxa_pool_on; }

static void gxa_key(uint16_t k, int shift)
{
    if (shift) input_push_key(KEY_LEFTSHIFT, 1, INPUT_SRC_TEST);
    input_push_key(k, 1, INPUT_SRC_TEST);
    task_sleep_ms(15);
    input_push_key(k, 0, INPUT_SRC_TEST);
    if (shift) input_push_key(KEY_LEFTSHIFT, 0, INPUT_SRC_TEST);
    task_sleep_ms(15);
}

static void gxa_drag(int x, int y, int dx, int dy)
{
    input_push_mouse_abs(x, y, 0, 0, INPUT_SRC_TEST);
    task_sleep_ms(40);
    input_push_mouse_abs(x, y, 0, INPUT_BTN_LEFT, INPUT_SRC_TEST);
    for (int i = 1; i <= 40; i++) {
        task_sleep_ms(20);
        input_push_mouse_abs(x + dx * i / 40, y + (i < 20 ? dy * i / 20 : dy * (40 - i) / 20), 0, INPUT_BTN_LEFT, INPUT_SRC_TEST);
    }
    input_push_mouse_abs(x + dx, y, 0, 0, INPUT_SRC_TEST);
    task_sleep_ms(200);
}

static int t_gxa(void)
{
    if (task_wait_until(gxa_attached, 0, 60000)) {
        klog(KLOG_INFO, "gxa: test: no engine with its pool in dv-compositor's hands after 60 s (engine %s)", gxa_e ? gxa_e->name : "none");
        return 1;
    }
    uint64_t q0 = gxa_queued, r0 = gxa_runs, f0 = gxa_fails;
    /* a Terminal printing without end (yes): its window scrolls under everything that follows */
    input_push_key(KEY_LEFTCTRL, 1, INPUT_SRC_TEST);
    input_push_key(KEY_LEFTALT, 1, INPUT_SRC_TEST);
    gxa_key(KEY_T, 0);
    input_push_key(KEY_LEFTALT, 0, INPUT_SRC_TEST);
    input_push_key(KEY_LEFTCTRL, 0, INPUT_SRC_TEST);
    task_sleep_ms(3000);
    static const uint16_t cmd[] = { KEY_Y, KEY_E, KEY_S, KEY_ENTER };
    for (unsigned i = 0; i < sizeof cmd / sizeof cmd[0]; i++) gxa_key(cmd[i], 0);
    /* Settings over it (title bar at y 164 on a 1920x1080 guest), dragged to and fro, the wheel on its page */
    settings_launch("appearance");
    task_sleep_ms(2500);
    gxa_drag(700, 164, 240, 100);
    gxa_drag(940, 164, -400, 160);
    for (int i = 0; i < 6; i++) { input_push_mouse_abs(700, 520, i < 3 ? -2 : 2, 0, INPUT_SRC_TEST); task_sleep_ms(150); }
    gxa_drag(540, 164, 500, -120);
    /* the Terminal brought to the top by a click on what shows of it, stopped (Ctrl+C), dragged by its title */
    input_push_mouse_abs(300, 400, 0, 0, INPUT_SRC_TEST);
    task_sleep_ms(40);
    input_push_mouse_abs(300, 400, 0, INPUT_BTN_LEFT, INPUT_SRC_TEST);
    task_sleep_ms(40);
    input_push_mouse_abs(300, 400, 0, 0, INPUT_SRC_TEST);
    task_sleep_ms(800);
    input_push_key(KEY_LEFTCTRL, 1, INPUT_SRC_TEST);
    gxa_key(KEY_C, 0);
    input_push_key(KEY_LEFTCTRL, 0, INPUT_SRC_TEST);
    task_sleep_ms(500);
    gxa_drag(400, 91, 300, 60);
    task_sleep_ms(11000);                       /* dv-compositor's summary comes every 10 s */
    klog(KLOG_INFO, "gxa: test: engine %s: %llu batches, %llu ops by the engine, %llu left to the CPU, %llu failures",
         gxa_e ? gxa_e->name : "(gone)", (unsigned long long)(gxa_runs - r0), (unsigned long long)(gxa_queued - q0),
         (unsigned long long)gxa_refused, (unsigned long long)(gxa_fails - f0));
    int fail = gxa_queued == q0;
    if (kcmdline_int("gpu.accelfail", 0)) fail = gxa_fails == f0 || gxa_e != 0;   /* the stand-in fails on purpose: the engine must be dropped */
    else fail |= gxa_fails != f0;
    klog(KLOG_INFO, "gxa: test: done, %s", fail ? "FAILED" : "passed");
    return fail;
}

/* the add-on's init: the self-test is there before the engine (it waits for it) */
void gxa_init_mod(struct module *owner)
{
    if (!gxa_proc && ptext_add(&gxa_file, owner) == 0) { ptext_add(&gfxaccel_file, owner); gxa_proc = 1; }
    if (gxa_tested) return;
    gxa_tested = 1;
    debug_selftest_register_mod("gxa", t_gxa, owner);
}

int gxa_register(const struct gxa_engine *e, struct module *owner)
{
    if (!e || !e->fill || !e->copy || !e->kick || !e->wait) return -EINVAL;
    if (gxa_e && gxa_e != e) return -EBUSY;
    gxa_e = e;
    gxa_mod = owner;
    gxa_parked = 0;
    gxa_token = (gxa_token + 1) | 1u;
    if (gxa_pool) gxa_pool_attach();            /* an engine started again: the same pool */
    if (gxa_scn) gxa_scene_attach();            /* and the same scene */
    if (!gxa_node) {
        int r = vfs_synth_node_mod(GXA_DEV, S_IFCHR | 0600, (10u << 8) | 232, &gxa_ops, 0, owner);
        if (r == 0 || r == -EEXIST) gxa_node = 1;
        else klog(KLOG_WARN, "gxa: %s could not be made (%d)", GXA_DEV, r);
    }
    gxa_init_mod(owner);
    klog(KLOG_INFO, "gxa: engine %s: %s%s%s; dv-compositor hands it the scene's copies at its next start", e->name,
         e->caps & GXA_CAP_FILL ? "fills" : "", e->caps & GXA_CAP_COPY ? (e->caps & GXA_CAP_FILL ? " and copies" : "copies") : "",
         e->caps & GXA_CAP_ASYNC ? ", beside the CPU" : ", the CPU waits");
    return 0;
}

void gxa_unregister(const struct gxa_engine *e)
{
    if (!gxa_e || gxa_e != e) return;
    if (gxa_busy) gxa_wait_busy();
    if (!gxa_e) return;
    klog(KLOG_INFO, "gxa: engine %s stops (%llu batches, %llu ops by the engine, %llu left to the CPU)", e->name,
         (unsigned long long)gxa_runs, (unsigned long long)gxa_queued, (unsigned long long)gxa_refused);
    gxa_scene_detach();
    if (gxa_pool_on && e->unmap_pool) e->unmap_pool();
    gxa_pool_on = 0;
    gxa_e = 0;
    gxa_token++;
}

void gxa_exit(void)
{
    if (gxa_e) gxa_unregister(gxa_e);
    if (gxa_node) vfs_synth_remove(GXA_DEV);
    gxa_node = 0;
    if (gxa_tested) debug_selftest_unregister(t_gxa);
    gxa_tested = 0;
    if (gxa_proc) { vfs_synth_remove(gxa_file.path); vfs_synth_remove(gfxaccel_file.path); }
    gxa_proc = 0;
    gxa_parked = 0;
}
