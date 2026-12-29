/* devfb.c -- /dev/fb, the screen
 * for a compositor in ring 3 (devshell.h has the ioctl numbers).
 *
 *   mmap offset 0                the back buffer: vga.c's own (no
 *                                copy between it and the screen's source)
 *   mmap offset FB_MMAP_VISIBLE  the visible framebuffer (write-combined;
 *                                rows FBIO_GETSIZE's stride apart; without a
 *                                display driver only)
 *   FBIO_GETSIZE  { w, h, stride, bpp }
 *   FBIO_ACQUIRE  1: the screen is this file's (dv-compositor), 0 or close:
 *                 given back (the rescue display takes it, kdisp.c)
 *   FBIO_PRESENT  { x, y, w, h } (w 0 = all), FBIO_PRESENTV { n, rects }:
 *                 one frame of the back buffer to the screen through vga.c
 *                 (a display driver's page flip and copy engine).  Only
 *                 while acquired; during the boot intro the frame waits for
 *                 the cross-fade (kdisp.c).
 *   FBIO_CURSOR   the pointer's shape (kcursor.c moves it).
 *   FBIO_BOUNDS   { w, h }: the pointer's range (multimon: a desktop over several
 *                 outputs; the compositor draws the pointer then); back to the
 *                 screen's size at release.
 * Markers: "fb: acquired by pid N", "fb: released". */
#include "ui_priv.h"
#include "devshell.h"
#include "proc.h"
#include "uproc.h"
#include "vfs.h"
#include "kcursor.h"
#include "kdisp.h"
#include "input.h"

/* offset 0 maps the kernel's back buffer itself (vga.c's), so
 * what dv-compositor composes there needs no copy before a present; the
 * panic screen reads it too */
static void *owner;                     /* the file that acquired the screen */
static int owner_pid;
static volatile int frame_waiting;      /* a frame came while presenting was off (the intro) */
uint64_t devfb_present_us, devfb_frames;
static int bounds_set;                  /* multimon: FBIO_BOUNDS changed the pointer's range */
static struct fbio_rects fb_rs;         /* PRESENTV's: system calls into here run one at a time */

int devfb_owner(void) { return owner ? owner_pid : 0; }
int devfb_frame_waiting(void) { int f = frame_waiting; frame_waiting = 0; return f; }

static void *fb_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    if (proc_self() <= 0) { *err = -EPERM; return 0; }
    int *c = kzalloc(sizeof *c);
    if (!c) { *err = -ENOMEM; return 0; }
    *c = proc_self();
    return c;
}

static void release(void)
{
    if (!owner) return;
    owner = 0;
    klog(KLOG_INFO, "fb: released (pid %d)", owner_pid);
    if (bounds_set) { bounds_set = 0; input_set_bounds(vga_w, vga_h); }   /* multimon: the screen's own range again */
    kdisp_fb_owner(0);
}

static void fb_close(void *ctx)
{
    if (ctx == owner) release();
    kmfree(ctx);
}

static int clip(struct fbio_rect *r)
{
    if (r->w <= 0 || r->h <= 0) { r->x = r->y = 0; r->w = vga_w; r->h = vga_h; }
    if (r->x < 0) { r->w += r->x; r->x = 0; }
    if (r->y < 0) { r->h += r->y; r->y = 0; }
    if (r->x + r->w > vga_w) r->w = vga_w - r->x;
    if (r->y + r->h > vga_h) r->h = vga_h - r->y;
    return r->w > 0 && r->h > 0;
}

/* one frame: the rectangles of the back buffer onto the screen (one page
 * flip with a display driver; its copy engine copies them) */
static int present(struct fbio_rect *r, int n)
{
    if (!kdisp_presenting()) { frame_waiting = 1; return 0; }
    if (vga_driver_in_module() && smp_cpu_index() != 0) task_go_cpu0();   /* amdgpu: its calls are guarded on CPU 0 */
    uint64_t t0 = clock_us();
    kcursor_present_begin();
    int fr = vga_present_begin(), hit = 0;
    for (int i = 0; i < n; i++) {
        if (!clip(&r[i])) continue;
        hit |= kcursor_present_rect(r[i].x, r[i].y, r[i].w, r[i].h, fr);
    }
    if (fr) vga_present_end();
    kcursor_present_end(hit);
    devfb_present_us += clock_us() - t0;
    devfb_frames++;
    return 0;
}

static int fb_ioctl(void *ctx, uint32_t req, void *arg)
{
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        uint64_t n = (m->len + 4095) >> 12;
        if (m->off == 0) {
            uint64_t bb = (uint64_t)(uintptr_t)vga_backbuf_rw(), bbn = ((uint64_t)vga_w * (uint64_t)vga_h * 4 + 4095) >> 12;
            if (!n || n > bbn || (bb & 4095)) { m->err = -ENXIO; return 0; }
            m->pages = kmalloc((size_t)n * 8);
            if (!m->pages) { m->err = -ENOMEM; return 0; }
            for (uint64_t i = 0; i < n; i++) m->pages[i] = bb + (i << 12);   /* the kernel's RAM is identity-mapped */
            return 0;
        }
        if (m->off == FB_MMAP_VISIBLE && !vga_driver()) {
            uint64_t fb = (uint64_t)(uintptr_t)vga_fb(), fbn = ((uint64_t)vga_fb_pitch() * (uint64_t)vga_h * 4 + 4095) >> 12;
            if (!n || n > fbn) { m->err = -ENXIO; return 0; }
            m->pages = kmalloc((size_t)n * 8);
            if (!m->pages) { m->err = -ENOMEM; return 0; }
            for (uint64_t i = 0; i < n; i++) m->pages[i] = fb + (i << 12);
            m->wc = 1;
            return 0;
        }
        m->err = -ENXIO;
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case FBIO_GETSIZE: {
        struct fbio_size s = { vga_w, vga_h, vga_w, 32 };
        return ucopy_out(li->mm, li->arg, &s, sizeof s, 1) ? -EFAULT : 0;
    }
    case FBIO_ACQUIRE:
        if (li->arg) {
            if (owner && owner != ctx) return -EBUSY;
            if (!owner) {
                owner = ctx;
                owner_pid = *(int *)ctx;
                frame_waiting = 0;              /* a frame of the one before does not count */
                klog(KLOG_INFO, "fb: acquired by pid %d", owner_pid);
                kdisp_fb_owner(owner_pid);
            }
            return 0;
        }
        if (owner == ctx) release();
        return 0;
    case FBIO_PRESENT: {
        struct fbio_rect r;
        if (owner != ctx) return -EPERM;
        if (ucopy_in(li->mm, &r, li->arg, sizeof r, 1)) return -EFAULT;
        return present(&r, 1);
    }
    case FBIO_PRESENTV: {
        if (owner != ctx) return -EPERM;
        if (ucopy_in(li->mm, &fb_rs, li->arg, 8, 1)) return -EFAULT;
        if (fb_rs.n > FB_RECTS_MAX) return -EINVAL;
        if (fb_rs.n && ucopy_in(li->mm, fb_rs.r, li->arg + 8, fb_rs.n * sizeof fb_rs.r[0], 1)) return -EFAULT;
        return present(fb_rs.r, (int)fb_rs.n);
    }
    case FBIO_BOUNDS: {
        struct fbio_size b;
        if (owner != ctx) return -EPERM;
        if (ucopy_in(li->mm, &b, li->arg, sizeof b, 1)) return -EFAULT;
        if (b.w < vga_w || b.h < vga_h || b.w > 16384 || b.h > 16384) return -EINVAL;
        bounds_set = b.w != vga_w || b.h != vga_h;
        input_set_bounds(b.w, b.h);
        klog(KLOG_INFO, "fb: the pointer's range %dx%d (pid %d)", b.w, b.h, owner_pid);
        return 0;
    }
    case FBIO_CURSOR:
        if (owner != ctx) return -EPERM;
        kcursor_set((int)(int64_t)li->arg);
        if (kdisp_presenting()) kcursor_update();
        return 0;
    }
    return -ENOTTY;
}

static const struct vfs_node_ops fb_ops = { .ioctl = fb_ioctl, .close = fb_close, .open_priv = fb_open };

void devfb_init(void)
{
    vfs_synth_node("/dev/fb", S_IFCHR | 0666, (29u << 8) | 0, &fb_ops, 0);
}
