/* intelgfx.c -- the add-on intelgfx, the display engine and blitter of
 * Intel Gen9 graphics (UHD Graphics 630, Coffee Lake GT2, 8086:3e92), the way amdgpu
 * drives a Radeon:
 *   1. page flips between two buffers in GGTT memory (the firmware's framebuffer and one beside
 *      it in stolen memory), taken at vblank, behind the core's present hook (vga_attach); the
 *      monitor's EDID (GMBUS or DP AUX) read and compared with the mode on screen; the cursor
 *      plane when the firmware gave it display-buffer room;
 *   2. the compositor's rectangles copied into the flip buffer by the blitter (BCS ring,
 *      XY_SRC_COPY_BLT), through the hook's copy op, so the CPU no longer copies them;
 *   3. with no monitor (igfx_head.c: no pipe lit, the screen is devios.efi's stand-in in RAM) the
 *      GT side alone: the blitter copies each frame into the stand-in, and the CPU does not wait for it.
 *   4. programs draw with this GPU (igfx_rcs.c, igfx_drm.c): Linux's i915 interface at /dev/dri for
 *      Alpine's Mesa (iris, anv), the render engine in execlist mode (off until intel.drm=1).
 * Docs: docs/intel-driver.md (switches, what each step logs, programs drawing with this GPU).
 *
 * Borrowed: register offsets, bit layouts and command encodings from Linux's i915 driver
 * (drivers/gpu/drm/i915, v6.12; MIT licence, Copyright Intel Corporation).  No i915 code was copied: the files here are our own.
 *
 * ON from the start unless /etc/devios/intel.off exists; a start that did not
 * last leaves it off once, two in a row until /etc/devios/intel.failed is removed (igfx_core.c).
 * the blitter is also dv-compositor's engine for the scene's copies (gfxaccel.c, /dev/gfxaccel).
 * Binds only to Gen9 Intel graphics whose aperture holds the framebuffer the core shows.  If it
 * fails, crashes or is unloaded, the firmware's framebuffer is on screen again and the desktop
 * presents into it (vga.c's way back, with vga_set_restore for a crash).
 *
 * QEMU: modules.load=intelgfx intel.fake=1 [intel.fakeport=dp] [selftest=intel] runs the driver
 * against a stand-in device (igfx_fake.c) that checks its register writes and ring commands.
 *
 * One C source per module (module.h): the igfx_*.c files are part of this unit. */
#include "igfx.h"
#include "gfxaccel.c"        /* /dev/gfxaccel (kernel/gfxaccel.h); igfx_blt.c's blitter is its engine */
#include "gpudri.c"          /* gpu-unified: /dev/dri, its /sys files, gl.conf and /proc/gpu/N alike for every card (kernel/gpudri.h) */
#include "igfx_core.c"
#include "igfx_disp.c"
#include "igfx_blt.c"
#include "igfx_head.c"       /* no monitor, the screen is devios.efi's stand-in */
#include "igfx_rcs.c"        /* intel-drm: the render engine in execlist mode */
#include "igfx_drm.c"        /* intel-drm: Linux's i915 interface at /dev/dri for Mesa's iris and anv */
#include "igfx_fake.c"

/* ------------------------------------------------------------ self-test "intel"
 * selftest=intel: waits for the stages, then the evidence as "intel: test: ..." lines.  Passes on
 * a machine without the device (nothing to test). */
static int ig_stages_over(void *arg) { (void)arg; return g.stages_done; }

static void ig_drag(void)
{
    int x = 700, y = 244;
    task_sleep_ms(300);
    input_push_mouse_abs(x, y, 0, 0, INPUT_SRC_TEST);
    task_sleep_ms(30);
    input_push_mouse_abs(x, y, 0, INPUT_BTN_LEFT, INPUT_SRC_TEST);
    for (int i = 0; i < 40; i++) {
        task_sleep_ms(20);
        input_push_mouse_abs(x + i * 6, y + (i < 20 ? i : 40 - i) * 5, 0, INPUT_BTN_LEFT, INPUT_SRC_TEST);
    }
    input_push_mouse_abs(x + 240, y, 0, 0, INPUT_SRC_TEST);
}

/* pixels of buf (pitch in pixels) that differ from the composed scene, the pointer's box left out
 * when the CPU draws the pointer (px >= 0) */
static long ig_screen_diff(const uint32_t *buf, int pitch, int px, int py)
{
    const uint32_t *s = vga_backbuf();
    long bad = 0;
    for (int y = 0; y < vga_h; y++)
        for (int x = 0; x < vga_w; x++) {
            if (px >= 0 && x >= px - 32 && x < px + 64 && y >= py - 32 && y < py + 64) continue;
            if ((buf[(size_t)y * (size_t)pitch + (size_t)x] & 0xFFFFFF) != (s[(size_t)y * (size_t)vga_w + (size_t)x] & 0xFFFFFF)) bad++;
        }
    return bad;
}

/* intelinfo check: what the desktop does by itself in 2 s, nothing pressed or dragged; pixels that differ */
static long ig_check(void)
{
    int px, py;
    uint8_t bt;
    uint32_t f0 = g.flips, b0 = g.blt_frames, h0 = g.hl_frames;
    int no_ptr = g.headless ? g.hl_cursor : g.cursor_on;    /* the pointer is not in the buffer: compare it all */
    task_sleep_ms(2000);
    /* the compositor may be between a scene and its present (the clock's second): the smallest of a few looks */
    long bad = -1;
    for (int i = 0; i < 5 && bad; i++) {
        if (i) task_sleep_ms(60);
        input_pointer(&px, &py, &bt);
        long b = ig_screen_diff(vga_fb(), vga_fb_pitch(), no_ptr ? -1 : px, py);
        if (bad < 0 || b < bad) bad = b;
    }
    if (g.headless)
        ii("check: headless: %u frames into the stand-in in 2 s (%u in all), %u by the blitter, %u waited for it (%llu us in all); the stand-in against the scene: %ld pixels differ",
           g.hl_frames - h0, g.hl_frames, g.blt_frames - b0, g.hl_waits, (unsigned long long)g.hl_wait_us, bad);
    else
        ii("check: %u frames by page flip in 2 s (%u in all), %u by the blitter; flips landed at lines %u %u %u %u (of %u visible); the buffer on screen against the scene: %ld pixels differ",
           g.flips - f0, g.flips, g.blt_frames - b0, g.land_line[0], g.land_line[1], g.land_line[2], g.land_line[3], g.vact, bad);
    return bad;
}

/* frames into the stand-in through the blitter during a window drag; the stand-in against the scene; the way back */
static int t_headless(void)
{
    char sum[200];
    int fail = 0, px, py;
    uint8_t bt;
    if (ig_flag("blt", 1) && !ig_fail_is("blt") && !ig_fail_is("headless") && !g.hl_on) { ii("test: headless mode is not on"); fail++; }
    if ((ig_fail_is("blt") || ig_fail_is("headless")) && (g.hl_on || vga_driver())) { ii("test: a deliberate failure, but headless mode is on"); fail++; }
    if (g.hl_on) {
        settings_launch("appearance");
        ig_drag();
        task_sleep_ms(600);
        uint32_t f0 = g.hl_frames, b0 = g.blt_frames, w0 = g.hl_waits;
        ig_drag();
        task_sleep_ms(800);
        ii("test: headless: %u frames into the stand-in during a window drag (%u in all), %u by the blitter, %u of them waited for, %u rectangles, %u failures",
           g.hl_frames - f0, g.hl_frames, g.blt_frames - b0, g.hl_waits - w0, g.blt_rects, g.blt_fails);
        if (g.hl_frames == f0 || g.blt_frames == b0 || g.blt_fails) fail++;
        input_pointer(&px, &py, &bt);
        long bad = ig_screen_diff(vga_fb(), vga_fb_pitch(), g.hl_cursor ? -1 : px, py);
        ii("test: headless: the stand-in against the composed scene: %ld pixels differ", bad);
        if (bad) fail++;
    }
    if (ig_fake) {
        fk_summary(sum, sizeof sum);
        ii("test: fake: %s", sum);
        if (fk_bad || (g.hl_on && !fk_blits)) fail++;
    }
    if (g.hl_on && ig_fail_here("present")) {
        g.fail_present = 1;
        ig_drag();
        task_sleep_ms(600);
        const struct vga_driver *d = vga_driver();
        input_pointer(&px, &py, &bt);
        long bad = ig_screen_diff(vga_fb(), vga_fb_pitch(), px, py);
        ii("test: fallback: display driver now %s, headless %s, the stand-in against the scene: %ld pixels differ",
           d ? d->name : "none (the core copies)", g.hl_on ? "still on" : "off", bad);
        if (d || g.hl_on || bad) fail++;
    }
    ii("test: done, %d failure%s", fail, fail == 1 ? "" : "s");
    return fail ? 1 : 0;
}

static int t_intel(void)
{
    char sum[200];
    int fail = 0, px, py;
    uint8_t bt;
    if (!g.pd && !ig_fake) { ii("test: no Intel display driven, nothing to test"); return 0; }
    if (task_wait_until(ig_stages_over, 0, 60000)) { ii("test: the stages did not finish"); return 1; }
    if (g.headless) return t_headless();
    if (ig_flag("flip", 1) && !g.flip_on) { ii("test: page flips are not on"); fail++; }
    if (ig_fake && !g.edid_ok) { ii("test: the stand-in's EDID was not read"); fail++; }
    if (ig_fake && ig_flag("blt", 1) && !ig_fail_is("blt") && !g.blt_on) { ii("test: the blitter is not on"); fail++; }
    if (ig_fail_is("blt") && g.blt_on) { ii("test: intel.fail=blt, but the blitter is on"); fail++; }
    if (g.flip_on) {
        settings_launch("appearance");
        ig_drag();
        task_sleep_ms(600);
        uint32_t f0 = g.flips;
        ig_drag();
        task_sleep_ms(800);
        ii("test: %u frames by page flip during a window drag (%u in all); recent flips landed at lines %u %u %u %u (of %u visible)",
           g.flips - f0, g.flips, g.land_line[0], g.land_line[1], g.land_line[2], g.land_line[3], g.vact);
        if (g.flips == f0) fail++;
        input_pointer(&px, &py, &bt);
        long bad = ig_screen_diff(vga_fb(), vga_fb_pitch(), g.cursor_on ? -1 : px, py);
        ii("test: the buffer on screen against the composed scene: %ld pixels differ", bad);
        if (bad) fail++;
        if (g.blt_on || g.blt_fails)
            ii("test: blitter: %u frames, %u rectangles, %u us per frame from the first copy to the fence, %u failures",
               g.blt_frames, g.blt_rects, g.blt_frames ? (unsigned)(g.blt_us / g.blt_frames) : 0, g.blt_fails);
        if (g.blt_fails) fail++;
        if (ig_fake) {
            task_sleep_ms(100);
            fk_poll(0);
            bad = ig_screen_diff(fk_screen, vga_fb_pitch(), px, py);
            ii("test: fake: the stand-in's monitor (QEMU's screen) against the scene, the pointer's box left out: %ld pixels differ", bad);
            if (bad) fail++;
        }
    }
    if (ig_fake) {
        fk_summary(sum, sizeof sum);
        ii("test: fake: %s", sum);
        if (fk_bad || (g.flip_on && !fk_latched) || (g.blt_on && !fk_blits)) fail++;
    }
    if (g.flip_on && ig_fail_here("present")) {          /* the way back: a flip that fails while the desktop runs */
        g.fail_present = 1;
        ig_drag();
        task_sleep_ms(600);
        const struct vga_driver *d = vga_driver();
        input_pointer(&px, &py, &bt);
        long bad = ig_screen_diff(vga_fb(), vga_fb_pitch(), px, py);
        uint32_t live = rd(PLANE_SURFLIVE(g.pipe)) & 0xFFFFF000u;
        ii("test: fallback: display driver now %s, flips %s, the plane shows %08x (the firmware's framebuffer is %08x), the screen against the scene: %ld pixels differ",
           d ? d->name : "none (firmware framebuffer)", g.flip_on ? "still on" : "off", live, g.surf0, bad);
        if (d || g.flip_on || bad || live != g.surf0) fail++;
    }
    ii("test: done, %d failure%s", fail, fail == 1 ? "" : "s");
    return fail ? 1 : 0;
}

/* ------------------------------------------------------------ the module */
static int intelgfx_init(struct module *self)
{
    ig_self = self;
    gxa_init_mod(self);                                  /* selftest=gxa */
    ig_fcmd_load();
    if (ig_flag("fake", 0)) {                            /* QEMU: the stand-in device */
        if (fk_setup() == 0 && ig_probe(&fk_pd) != 0) ii("fake: the driver did not take the stand-in");
    }
    return 0;
}

static int intelgfx_probe(struct module *self, const struct pci_dev *d)
{
    (void)self;
    if (ig_fake) return -ENODEV;                         /* the stand-in has the driver */
    return ig_probe(d);
}

static void intelgfx_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    ig_remove();
}

static void intelgfx_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    ig_remove();
    gxa_exit();
    fk_free();
    kmfree(info);
    info = 0;
    info_len = 0;
}

MOD_INFO_BEGIN("intelgfx", "0.3", "Intel Gen9: flips, cursor, blitter, headless, i915 DRM for Mesa")
    .depends = "",
    .npci = 1, .pci = { { 0x8086, MOD_ANY_ID, 0x03, MOD_ANY_CLASS, 0 } },
    .init = intelgfx_init, .exit = intelgfx_exit, .probe = intelgfx_probe, .remove = intelgfx_remove,
MOD_INFO_END
