/* vga.c -- 32-bit true-color framebuffer: mode set-up, the back buffer the compositor (wm.c) draws into, and
 * presenting it. Stage 2 (anim.asm) puts the machine in VBE mode 0x143, 800x600x32, through the BIOS --
 * whose VESA mode list does not go to 1080p. vga_init() then talks to the display adapter directly: QEMU's
 * std VGA (and bochs-display) implement the Bochs "DISPI" registers, the same interface Linux's bochs-drm
 * driver uses, which set any resolution the video memory can hold. The linear framebuffer is the adapter's
 * PCI BAR0 (0xFD000000 on QEMU's pc machine; read from PCI so a different layout still works). Each pixel is
 * a 0x00RRGGBB dword, the rows are vga_w pixels apart. Real hardware (bootinfo.h, BI_VBE): there are no
 * DISPI registers, so the real-hardware stage 2 searches the VBE mode list for 1920x1080x32 (or the biggest
 * 32-bit mode up to that) and hands over its framebuffer address, size and pitch; vga_init just takes them.
 * A real card may pad its scan lines, so the visible framebuffer's rows are fb_stride pixels apart (the back
 * buffer's stay vga_w). */
#include "net.h"
#include "vga.h"
#include "smp.h"
#include "io.h"
#include "font.h"
#include "bootinfo.h"
#include "debug.h"
#include "handover.h"     /* a core swap keeps the screen */
#include "module.h"
#include "clock.h"

/* every other caller of the present path, the driver switch or the framebuffer waits until it is idle */
void wm_worker_wait(void);

static uint32_t *FB;       /* the visible linear framebuffer */
static uint32_t *target;   /* where drawing lands: the back buffer during a frame */
static int fb_stride = 800;   /* pixels from one framebuffer row to the next */
static int tstride = 800;     /* the same for target: vga_w (back) or fb_stride (FB) */
static uint32_t back[VGA_MAX_W * VGA_MAX_H] __attribute__((aligned(4096)));   /* back buffer, sized for the max resolution; page-aligned, dv-compositor maps it */
int vga_w = 800, vga_h = 600, vga_scale = 2;
static int vga_dispi;       /* 1 when vga_init set a DISPI mode (QEMU) */
int vga_dispi_mode(void) { return vga_dispi; }

/* ---- Bochs/QEMU display adapter (DISPI registers, index/data ports) ---- */
#define DISPI_INDEX   0x01CE
#define DISPI_DATA    0x01CF
#define DISPI_ID      0x0
#define DISPI_XRES    0x1
#define DISPI_YRES    0x2
#define DISPI_BPP     0x3
#define DISPI_ENABLE  0x4          /* bit 0 enabled, bit 6 linear framebuffer */
#define DISPI_VMEM64K 0xA          /* video memory size, in 64 KB units */

static void dispi_w(uint16_t i, uint16_t v) { outw(DISPI_INDEX, i); outw(DISPI_DATA, v); }
static uint16_t dispi_r(uint16_t i) { outw(DISPI_INDEX, i); return inw(DISPI_DATA); }

static int dispi_mode(int w, int h)
{
    dispi_w(DISPI_ENABLE, 0);                 /* registers only take effect when off */
    dispi_w(DISPI_XRES, (uint16_t)w);
    dispi_w(DISPI_YRES, (uint16_t)h);
    dispi_w(DISPI_BPP, 32);
    dispi_w(DISPI_ENABLE, 0x41);              /* enabled + linear framebuffer */
    return dispi_r(DISPI_XRES) == w && dispi_r(DISPI_YRES) == h && dispi_r(DISPI_BPP) == 32;
}

/* the display adapter's framebuffer: BAR0 of the first PCI display
 * controller on bus 0 (class 0x03), or QEMU's usual address */
static uint32_t find_lfb(void)
{
    for (uint32_t dev = 0; dev < 32; dev++) {
        uint32_t a = 0x80000000u | dev << 11;
        outl(0xCF8, a);
        if (inl(0xCFC) == 0xFFFFFFFFu) continue;          /* nothing there */
        outl(0xCF8, a | 0x08);
        if ((inl(0xCFC) >> 24) != 0x03) continue;        /* not a display */
        outl(0xCF8, a | 0x10);
        uint32_t bar = inl(0xCFC);
        if (!(bar & 1) && (bar & ~0xFu)) return bar & ~0xFu;   /* memory BAR */
    }
    return 0xFD000000u;
}

void vga_init(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    target = back;                 /* compose into the back buffer, then flip to FB */
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_VBE)) {
        FB = (uint32_t *)(uintptr_t)bi->lfb;
        vga_w = bi->width > VGA_MAX_W ? VGA_MAX_W : bi->width;
        vga_h = bi->height > VGA_MAX_H ? VGA_MAX_H : bi->height;
        fb_stride = bi->pitch / 4;
        tstride = vga_w;
        dbg_print("vga: VBE mode ");
        dbg_hex(bi->mode);
        dbg_print(" ");
        dbg_dec((uint32_t)vga_w);
        dbg_print("x");
        dbg_dec((uint32_t)vga_h);
        dbg_print(" pitch ");
        dbg_dec(bi->pitch);
        dbg_print(" lfb ");
        dbg_hex(bi->lfb);
        dbg_print(" (set by stage 2)\n");
        vga_scale = vga_h >= 1000 ? 3 : 2;
        return;
    }
    FB = (uint32_t *)(uintptr_t)find_lfb();
    vga_w = 800;
    vga_h = 600;
    uint16_t id = dispi_r(DISPI_ID);
    uint32_t need = (uint32_t)VGA_WANT_W * VGA_WANT_H * 4;
    uint32_t hw = 0, hh = 0;
    int hd = 0;
    vga_dispi = 1;
    /* after a core swap the old core's mode is still set and
     * its last frame is on screen: keep both (no mode set, which clears) */
    if (handover_fb(&hw, &hh, &hd) && hd && hw == VGA_WANT_W && hh == VGA_WANT_H &&
        dispi_r(DISPI_XRES) == hw && dispi_r(DISPI_YRES) == hh && dispi_r(DISPI_BPP) == 32 && (dispi_r(DISPI_ENABLE) & 1)) {
        vga_w = VGA_WANT_W;
        vga_h = VGA_WANT_H;
        dbg_print("vga: display kept at 1920x1080 (core swap: the screen is held)\n");
    } else if (id >= 0xB0C0 && id <= 0xB0CF && (uint32_t)dispi_r(DISPI_VMEM64K) << 16 >= need) {
        if (dispi_mode(VGA_WANT_W, VGA_WANT_H)) {
            vga_w = VGA_WANT_W;
            vga_h = VGA_WANT_H;
        } else {
            dispi_mode(800, 600);  /* refused: back to what stage 2 set */
        }
    }
    if (!(hw && hd && vga_w == (int)hw))
        dbg_print(vga_w == VGA_WANT_W ? "vga: display set to 1920x1080 (DISPI)\n"
                                      : "vga: staying at 800x600 (no DISPI 1080p)\n");
    vga_scale = vga_h >= 1000 ? 3 : 2;
    fb_stride = vga_w;
    tstride = vga_w;
}

uint32_t *vga_fb(void) { return FB; }

void vga_px(int x, int y, uint32_t c)
{
    if ((unsigned)x < (unsigned)vga_w && (unsigned)y < (unsigned)vga_h)
        target[y * tstride + x] = c;
}

/* clip the rectangle (x,y,w,h) to the screen; returns 0 if nothing is left */
static int clip(int *x, int *y, int *w, int *h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > vga_w) *w = vga_w - *x;
    if (*y + *h > vga_h) *h = vga_h - *y;
    return *w > 0 && *h > 0;
}

void vga_rect(int x, int y, int w, int h, uint32_t c)
{
    if (!clip(&x, &y, &w, &h)) return;
    for (int j = 0; j < h; j++) {
        uint32_t *row = target + (y + j) * tstride + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

void vga_frame(int x, int y, int w, int h, uint32_t c)
{
    for (int i = 0; i < w; i++) { vga_px(x + i, y, c); vga_px(x + i, y + h - 1, c); }
    for (int j = 0; j < h; j++) { vga_px(x, y + j, c); vga_px(x + w - 1, y + j, c); }
}

/* ---- text (font.h: 8-bit coverage) ---- */
const struct font_glyph *font_glyph(const struct font *f, uint32_t cp)
{
    for (int i = 0; i < f->nranges; i++) {
        const struct font_range *r = &f->r[i];
        if (cp >= r->first && cp < r->first + r->count) return &f->g[r->base + (cp - r->first)];
    }
    return 0;
}

static void draw_glyph(uint32_t *dst, int stride, const struct font_glyph *g, const uint8_t *a,
                       int x, int y, uint32_t fg)
{
    for (int j = 0; j < g->h; j++) {
        int py = y + j;
        if ((unsigned)py >= (unsigned)vga_h) continue;
        uint32_t *row = dst + py * stride;
        for (int i = 0; i < g->w; i++) {
            int v = a[j * g->w + i], px = x + i;
            if (!v || (unsigned)px >= (unsigned)vga_w) continue;
            row[px] = v == 255 ? fg : vga_mix(row[px], fg, v + (v >> 7));
        }
    }
}

int vga_textf(const struct font *f, int x, int y, const char *s, uint32_t fg)
{
    for (; *s; s++) {
        const struct font_glyph *g = font_glyph(f, (unsigned char)*s);
        if (!g) continue;
        if (g->w) draw_glyph(target, tstride, g, f->a + g->off, x + g->bx, y + g->by, fg);
        x += g->adv;
    }
    return x;
}

int vga_textwf(const struct font *f, const char *s)
{
    int w = 0;
    for (; *s; s++) {
        const struct font_glyph *g = font_glyph(f, (unsigned char)*s);
        if (g) w += g->adv;
    }
    return w;
}

int vga_text(int x, int y, const char *s, uint32_t fg) { return vga_textf(&font_body, x, y, s, fg); }
int vga_textw(const char *s) { return vga_textwf(&font_body, s); }

/* full-screen image copy, one band of rows per CPU */
static void blit_band(int part, int parts, void *arg)
{
    const uint32_t *src = (const uint32_t *)arg;
    int y0, y1;
    smp_band(part, parts, vga_h, &y0, &y1);
    for (int j = y0; j < y1; j++) {
        uint32_t *d = target + j * tstride;
        const uint32_t *r = src + j * vga_w;
        for (int i = 0; i < vga_w; i++) d[i] = r[i];
    }
}

/* blit a 32-bits-per-pixel image of size w*h from src */
void vga_blit(const uint32_t *src, int w, int h, int dx, int dy)
{
    if (dx == 0 && dy == 0 && w == vga_w && h == vga_h) {
        smp_run(blit_band, (void *)src);
        return;
    }
    for (int j = 0; j < h; j++) {
        int ty = dy + j;
        if ((unsigned)ty >= (unsigned)vga_h) continue;
        int i0 = dx < 0 ? -dx : 0;
        int i1 = dx + w > vga_w ? vga_w - dx : w;
        uint32_t *d = target + ty * tstride + dx;
        const uint32_t *r = src + j * w;
        for (int i = i0; i < i1; i++) d[i] = r[i];
    }
}

/* one rectangle (already clipped) of the composed back buffer into dst */
static void copy_rect(uint32_t *dst, int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++) {
        uint32_t *d = dst + (y + j) * fb_stride + x;
        const uint32_t *r = back + (y + j) * vga_w + x;
        for (int i = 0; i < w; i++) d[i] = r[i];
    }
}

/* ---- presenting through a native display driver (vga.h) ----
 * A frame's rectangles go into the driver's off-screen buffer; that buffer
 * last saw the frame before the previous one, so end also copies the
 * previous frame's rectangles into it (those this frame did not cover
 * already; the back buffer holds the newest pixels everywhere).  Too many
 * rectangles = the whole screen.  CPU 0 only (the compositor presents from
 * the main loop). */
#define PDMG_MAX 32
struct prect { int x, y, w, h; };
static const struct vga_driver *drv;
static struct module *drv_owner;       /* the driver's module (0: core code) */
static uint32_t *FB0;                  /* the VBE framebuffer (the driver's first buffer) */
static uint32_t *draw_buf;             /* this frame's off-screen buffer */
static int in_frame;
static struct prect dmg_prev[PDMG_MAX], dmg_cur[PDMG_MAX];
static int nprev, ncur;                /* -1: the whole screen */

/* the writes that put the VBE framebuffer back on screen when the
 * driver's module cannot (vga_set_restore) */
static volatile uint32_t *rs_reg[VGA_RESTORE_MAX];
static uint32_t rs_val[VGA_RESTORE_MAX];
static int rs_n;

void vga_set_restore(volatile uint32_t *const *reg, const uint32_t *val, int n)
{
    if (n < 0 || n > VGA_RESTORE_MAX || !reg || !val) n = 0;
    for (int i = 0; i < n; i++) { rs_reg[i] = reg[i]; rs_val[i] = val[i]; }
    rs_n = n;
}

static void restore_vbe(void)
{
    if (!rs_n) return;
    __asm__ volatile ("mfence" ::: "memory");
    for (int i = 0; i < rs_n; i++) *rs_reg[i] = rs_val[i];
    klog(KLOG_WARN, "vga: %d register writes put the VBE framebuffer back on screen", rs_n);
    rs_n = 0;
}

void vga_set_driver(const struct vga_driver *d)
{
    wm_worker_wait();
    if (!FB0) FB0 = FB;
    rs_n = 0;                          /* attach: none yet; 0: the driver restored the display itself */
    in_frame = 0;
    nprev = -1;                        /* the first frame brings the new buffer fully up to date */
    drv = d;
    drv_owner = 0;
    if (!d && FB != FB0) {             /* dropped: the driver has put FB0 back on screen */
        FB = FB0;
        copy_rect(FB, 0, 0, vga_w, vga_h);
    }
}

const struct vga_driver *vga_driver(void) { return drv; }
int vga_driver_in_module(void) { return drv && drv_owner; }   /* its ops are guarded only on CPU 0 */

/* drivers and backlights in modules.  Every op goes through
 * mod_call; a driver whose module died in there is
 * dropped at once (its memory stays until the module is unloaded). */
static const struct backlight_ops *bl_ops;
static struct module *bl_owner;
static const struct vga_blitter *blt;          /* the compositor's copy engine (vga_set_blitter) */
static struct module *blt_owner;
struct drv_args { const uint32_t *p; int a, b, c, d, e, f; };

static void vga_gone(struct module *m, int handover)
{
    (void)handover;
    wm_worker_wait();                  /* not while the worker is in the driver */
    if (drv && drv_owner == m) {
        klog(KLOG_WARN, "vga: display driver %s left with its module %s; the VBE framebuffer presents",
             drv->name, mod_name(m));
        restore_vbe();                 /* before the module's register mapping goes */
        vga_set_driver(0);
    }
    if (bl_ops && bl_owner == m) { bl_ops = 0; bl_owner = 0; }
    if (blt && blt_owner == m) {
        klog(KLOG_WARN, "vga: copy engine %s left with its module %s; the CPU composes", blt->name, mod_name(m));
        blt = 0;
        blt_owner = 0;
    }
}

static void vga_hook(void)
{
    static int hooked;
    if (!hooked) { hooked = 1; mod_on_gone(vga_gone); }
}

void vga_attach(const struct vga_driver *d, struct module *owner)
{
    vga_hook();
    vga_set_driver(d);
    drv_owner = d ? owner : 0;
}

static long drv_call(const void *fn, long a, long b, long c, long d)
{
    struct module *m = drv_owner;
    long r = mod_call(m, fn, a, b, c, d);
    if (m && !mod_alive(m) && drv && drv_owner == m) {
        klog(KLOG_WARN, "vga: display driver %s crashed; the VBE framebuffer presents", drv->name);
        restore_vbe();
        vga_set_driver(0);
        return -EFAULT;
    }
    return r;
}

static long tr_copy(long ap, long b, long c, long d)
{
    const struct drv_args *x = (const struct drv_args *)ap;
    (void)b; (void)c; (void)d;
    return drv->copy((uint32_t *)x->p, x->a, x->b, x->c, x->d);
}

static long tr_cursor(long ap, long b, long c, long d)
{
    const struct drv_args *x = (const struct drv_args *)ap;
    (void)b; (void)c; (void)d;
    return drv->cursor(x->p, x->a, x->b, x->c, x->d, x->e, x->f);
}

void vga_set_blitter(const struct vga_blitter *b, struct module *owner)
{
    vga_hook();
    wm_worker_wait();                  /* not while the worker is in the old one */
    blt = b;
    blt_owner = b ? owner : 0;
    klog(KLOG_INFO, "vga: copy engine: %s", b ? b->name : "none (the CPU composes)");
}

const struct vga_blitter *vga_blitter(void) { return blt; }

static long blt_dead(struct module *m)
{
    if (m && !mod_alive(m) && blt && blt_owner == m) {
        klog(KLOG_WARN, "vga: copy engine %s crashed; the CPU composes", blt->name);
        blt = 0;
        blt_owner = 0;
        return 1;
    }
    return 0;
}

int vga_blit_copy(const struct vga_blit_op *op)
{
    const struct vga_blitter *b = blt;
    struct module *m = blt_owner;
    if (!b || !b->copy) return -ENODEV;
    int r = (int)mod_call(m, (const void *)b->copy, (long)op, 0, 0, 0);
    return blt_dead(m) ? -EFAULT : r;
}

int vga_blit_sync(void)
{
    const struct vga_blitter *b = blt;
    struct module *m = blt_owner;
    if (!b || !b->sync) return -ENODEV;
    int r = (int)mod_call(m, (const void *)b->sync, 0, 0, 0, 0);
    return blt_dead(m) ? -EFAULT : r;
}

void backlight_register(const struct backlight_ops *ops, struct module *owner)
{
    vga_hook();
    bl_ops = ops;
    bl_owner = ops ? owner : 0;
}

int backlight_get(void)
{
    if (!bl_ops || !bl_ops->get) return -1;
    struct module *m = bl_owner;
    int r = (int)mod_call(m, (const void *)bl_ops->get, 0, 0, 0, 0);
    return m && !mod_alive(m) ? -1 : r;
}

int backlight_set(int percent)
{
    if (!bl_ops || !bl_ops->set) return -ENODEV;
    struct module *m = bl_owner;
    int r = (int)mod_call(m, (const void *)bl_ops->set, percent, 0, 0, 0);
    return m && !mod_alive(m) ? -ENODEV : r;
}

uint64_t vga_begin_us;
int vga_present_begin(void)
{
    wm_worker_wait();
    if (!drv || !drv->begin || in_frame) return 0;
    uint64_t t0 = clock_us();
    uint32_t *b = (uint32_t *)drv_call((const void *)drv->begin, 0, 0, 0, 0);
    vga_begin_us += clock_us() - t0;   /* waiting for a free buffer (wm's 30 s summary) */
    if (!drv) return 0;                /* its module crashed in there */
    if (!b) {
        klog(KLOG_WARN, "vga: display driver %s failed; back to the VBE framebuffer", drv->name);
        vga_set_driver(0);
        return 0;
    }
    draw_buf = b;
    in_frame = 1;
    ncur = 0;
    return 1;
}

static int covered(const struct prect *r)
{
    if (ncur < 0) return 1;
    for (int i = 0; i < ncur; i++) {
        const struct prect *c = &dmg_cur[i];
        if (r->x >= c->x && r->y >= c->y && r->x + r->w <= c->x + c->w && r->y + r->h <= c->y + c->h) return 1;
    }
    return 0;
}

/* one rectangle into this frame's buffer: the driver's copy engine, else the CPU */
static void frame_copy(int x, int y, int w, int h)
{
    struct drv_args a = { draw_buf, x, y, w, h, 0, 0 };
    if (!drv) return;                  /* dropped during this frame */
    if (!drv->copy || drv_call((const void *)tr_copy, (long)&a, 0, 0, 0)) {
        if (drv) copy_rect(draw_buf, x, y, w, h);
    }
}

void vga_present_end(void)
{
    if (!in_frame) return;
    in_frame = 0;
    if (nprev < 0 && ncur >= 0) frame_copy(0, 0, vga_w, vga_h);
    for (int i = 0; i < nprev && drv; i++)
        if (!covered(&dmg_prev[i])) frame_copy(dmg_prev[i].x, dmg_prev[i].y, dmg_prev[i].w, dmg_prev[i].h);
    if (!drv) return;
    drv_call((const void *)drv->end, (long)draw_buf, 0, 0, 0);
    if (!drv) return;
    FB = draw_buf;                     /* on screen from the next vblank */
    if (target != back) target = FB;
    nprev = ncur;
    for (int i = 0; i < ncur; i++) dmg_prev[i] = dmg_cur[i];
}

int vga_hw_cursor(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y)
{
    struct drv_args a = { argb, w, h, hx, hy, x, y };
    return drv && drv->cursor && drv_call((const void *)tr_cursor, (long)&a, 0, 0, 0) == 0 && drv;
}

/* Copy one rectangle of the composed back buffer to the visible framebuffer
 * (with a driver: into this frame's buffer). */
void vga_present_rect(int x, int y, int w, int h)
{
    wm_worker_wait();                  /* returns at once on the worker itself */
    net_screen_dirty(x, y, w, h);
    if (!clip(&x, &y, &w, &h)) return;
    if (drv && drv->begin && !in_frame) {   /* a frame of its own */
        if (vga_present_begin()) {
            vga_present_rect(x, y, w, h);
            vga_present_end();
            return;
        }
    }
    if (!in_frame) {
        copy_rect(FB, x, y, w, h);
        return;
    }
    frame_copy(x, y, w, h);
    if (!in_frame) return;             /* the driver was dropped in there */
    if (w == vga_w && h == vga_h) ncur = -1;
    else if (ncur >= 0 && ncur < PDMG_MAX) {
        dmg_cur[ncur].x = x; dmg_cur[ncur].y = y; dmg_cur[ncur].w = w; dmg_cur[ncur].h = h;
        ncur++;
    } else if (ncur >= 0) {            /* too many: bring the whole buffer up to date now */
        frame_copy(0, 0, vga_w, vga_h);
        ncur = -1;
    }
}

static void flip_band(int part, int parts, void *arg)
{
    int y0, y1;
    (void)arg;
    smp_band(part, parts, vga_h, &y0, &y1);
    vga_present_rect(0, y0, vga_w, y1 - y0);
}

void vga_flip(void)
{
    wm_worker_wait();
    if (drv && drv->begin) vga_present_rect(0, 0, vga_w, vga_h);   /* one frame, on this CPU */
    else smp_run(flip_band, 0);
    net_screen_dirty(0, 0, vga_w, vga_h);
}

const uint32_t *vga_backbuf(void) { return back; }
uint32_t *vga_backbuf_rw(void) { return back; }
int vga_fb_pitch(void) { return fb_stride; }

void vga_draw_on_screen(int on)
{
    wm_worker_wait();
    target = on ? FB : back;
    tstride = on ? fb_stride : vga_w;
}

uint32_t vga_mix(uint32_t d, uint32_t s, int a)    /* a = 0..256 */
{
    int dr = d >> 16 & 255, dg = d >> 8 & 255, db = d & 255;
    dr += ((int)(s >> 16 & 255) - dr) * a >> 8;
    dg += ((int)(s >> 8 & 255) - dg) * a >> 8;
    db += ((int)(s & 255) - db) * a >> 8;
    return (uint32_t)dr << 16 | (uint32_t)dg << 8 | (uint32_t)db;
}
