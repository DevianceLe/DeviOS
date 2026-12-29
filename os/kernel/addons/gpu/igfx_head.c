/* igfx_head.c -- intelgfx without a monitor.  Part of intelgfx.c's unit.
 *
 * WHY.  With no monitor the firmware lights no pipe, and on the test PC/3 it offers no picture at all (no GOP through
 * systemd-boot):  Before this file the
 * driver refused such a machine ("the screen's framebuffer is not in its aperture") and every pixel of every frame was
 * copied by the CPU.
 *
 * WHAT IT DOES (no display register is written: there is no pipe to drive):
 *   - the GT side as on the test PC: forcewake, the GGTT, the blitter's ring (igfx_blt.c), its start-up checks;
 *   - the stand-in's pages go into the GGTT at 0 (the screen), and 64 KiB at 15 MiB into it (the core maps all 16 MiB
 *     write-combining, as it maps the test PC's aperture) become the ring, the status page and the test page;
 *   - a present driver "intel-headless" (vga_attach): each frame's rectangles go from the scene into the stand-in by
 *     XY_SRC_COPY_BLT.  Nothing scans the stand-in out, so the CPU does not wait for a frame: its copies are waited for
 *     only before the next work goes on the ring (the next frame, a batch of dv-compositor's); intel.hlsync=1 waits at
 *     once.  The pointer is not drawn into it (no monitor would show it; intel.hlcursor=0 draws it as before);
 *   - gfxaccel's engine (dv-compositor's fills and copies in the scene and its pool), as on the test PC.
 * The screen's size is devios.efi's: 1920x1080 for a stand-in since this branch (boot/efi/main.c, "headless=" in the menu
 * entry's options), 1024x768 before.
 *
 * WHEN (all must hold, else the old "not in its aperture" line, with the reason):
 *   - intel.headless is not 0; no other display device (class 03) is on the PCI bus;
 *   - the core's screen is bootinfo's (no picture above 4 GiB in struct fb_info), on a 2 MiB boundary, outside every
 *     PCI device's memory and outside the E820 map's usable RAM: devios.efi's stand-in;
 *   - the start's guard and the switch file as for the display (igfx_core.c).
 * The way back: a frame the blitter does not finish within 100 ms, or intelinfo fallback: the CPU copies the whole scene
 * into the stand-in and the core goes on with its own copies.  modunload: the same, and the GGTT entries as they were.
 *
 * MONITORS (the start of phase 2, read only): the PCH's hotplug lines and the display's power wells are logged at the
 * start; "intelinfo monitors" reads them again and asks each HDMI/DVI port's DDC (GMBUS) for an EDID.  No mode is set
 * yet: docs/intel-driver.md, "Phase 2", says what that takes.
 * Register numbers from Linux's i915 (MIT, Intel; see igfx.h). */
#include "fbinfo.h"
#include "mem.h"

/* ------------------------------------------------------------ is the core's screen devios.efi's stand-in? */
static const char *hl_standin_why(const struct pci_dev *d, uint64_t lfb)
{
    static char why[120];
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    uint64_t size = (uint64_t)vga_fb_pitch() * 4u * (uint64_t)vga_h;
    if (!ig_flag("headless", 1)) return "intel.headless=0";
    if (!lfb) return "no screen";
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *o = pci_get(i);
        if (o && o->class_code == 3 && (o->bus != d->bus || o->dev != d->dev || o->fn != d->fn)) {
            ksnprintf(why, sizeof why, "another display device %02x:%02x.%d %04x:%04x is there", o->bus, o->dev, o->fn, o->vendor, o->device);
            return why;
        }
    }
    if (lfb & 0x1FFFFF) return "the screen is not on a 2 MiB boundary";
    if (!size || size > IG_HL_MISC_AT) return "the screen is larger than 15 MiB";
    if (ig_fake) return 0;                               /* the stand-in device: the screen is QEMU's (or the PC test's) */
    if (fb_info()) return "devios.efi handed over a picture above 4 GiB";
    if (bi->magic != BOOTINFO_MAGIC || !(bi->flags & BI_VBE) || bi->lfb != lfb) return "the screen is not the one the loader handed over";
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *o = pci_get(i);
        for (int b = 0; o && b < 6; b++)
            if (!o->bar_io[b] && o->bar_size[b] && lfb < o->bar[b] + o->bar_size[b] && o->bar[b] < lfb + IG_HL_SPAN) {
                ksnprintf(why, sizeof why, "the screen is in the memory of %02x:%02x.%d", o->bus, o->dev, o->fn);
                return why;
            }
    }
    const volatile uint32_t *hdr = (const volatile uint32_t *)(uintptr_t)E820_BLOCK;
    if (hdr[1] == E820_MAGIC && hdr[0] <= E820_MAX)
        for (uint32_t i = 0; i < hdr[0]; i++) {
            const volatile uint8_t *e = (const volatile uint8_t *)(uintptr_t)(E820_BLOCK + 8 + 24 * i);
            uint64_t base = *(const volatile uint64_t *)e, len = *(const volatile uint64_t *)(e + 8);
            uint32_t type = *(const volatile uint32_t *)(e + 16);
            if (type == E820_USABLE && lfb < base + len && base < lfb + IG_HL_SPAN) return "the screen lies in usable RAM";
        }
    return 0;
}

/* ------------------------------------------------------------ the stand-in in the GGTT */
static int hl_start(void)
{
    uint32_t size = (uint32_t)vga_fb_pitch() * 4u * (uint32_t)vga_h;
    if (ig_fail_here("headless")) return -1;
    if (((uint64_t)IG_HL_MISC_GTT + IG_MISC_SIZE) >> 12 > g.gtt_entries) { ii("headless failed: the GGTT is too small (%u entries)", g.gtt_entries); return -1; }
    gtt_save(IG_HL_SCREEN_GTT, IG_HL_MISC_GTT + IG_MISC_SIZE);
    if (!g.saved_pte) { ii("headless failed: no memory to keep the GGTT's entries"); return -1; }
    gtt_map(IG_HL_SCREEN_GTT, g.lfb, size);              /* the kernel's memory is identity-mapped: the address is physical */
    gtt_map(IG_HL_MISC_GTT, g.lfb + IG_HL_MISC_AT, IG_MISC_SIZE);
    g.misc_gtt = IG_HL_MISC_GTT;
    g.misc_phys = g.lfb + IG_HL_MISC_AT;
    g.misc_cpu = (uint8_t *)(uintptr_t)(g.lfb + IG_HL_MISC_AT);
    memset(g.misc_cpu, 0, IG_MISC_SIZE);
    g.fb_size = size;
    g.buf_gtt[0] = g.buf_gtt[1] = IG_HL_SCREEN_GTT;
    g.buf_cpu[0] = g.buf_cpu[1] = vga_fb();
    ii("headless: no monitor: the screen %dx%d is devios.efi's stand-in at %llx (RAM), now at GGTT %08x; ring and status page at %08x (the stand-in + 15 MiB)",
       vga_w, vga_h, (unsigned long long)g.lfb, IG_HL_SCREEN_GTT, IG_HL_MISC_GTT);
    return 0;
}

/* the frame failed or the driver goes: the CPU brings the stand-in up to date (the core copies from now on) */
static void hl_repair(void)
{
    const uint32_t *s = vga_backbuf();
    int pitch = vga_fb_pitch();
    for (int y = 0; y < vga_h; y++) memcpy(g.buf_cpu[0] + (size_t)y * (size_t)pitch, s + (size_t)y * (size_t)vga_w, (size_t)vga_w * 4);
}

static void hl_fail(const char *why)
{
    ii("headless failed: %s; the CPU copies the frames into the stand-in again", why);
    g.hl_on = 0;
    if (g.blt_on) blt_idle();                            /* nothing of the engine's lands after the repair */
    hl_repair();
}

/* ------------------------------------------------------------ the present driver */
static uint32_t *hl_begin(void)
{
    if (!g.hl_on) return 0;
    if (g.fail_present) { g.fail_present = 0; hl_fail("deliberate failure (intel.fail=present)"); return 0; }
    if (blt_idle() < 0 || !g.blt_on) { hl_fail("the blitter stopped"); return 0; }
    g.hl_t0 = clock_us();
    return g.buf_cpu[0];
}

static int hl_copy(uint32_t *b, int x, int y, int w, int h)
{
    if (!g.hl_on || b != g.buf_cpu[0]) return -1;
    return blt_copy(g.buf_gtt[0], x, y, w, h);
}

static void hl_end(uint32_t *b)
{
    (void)b;
    g.hl_frames++;
    if (!g.blt_queued) { g.hl_queue_us += clock_us() - g.hl_t0; return; }
    ring_fence();
    ring_kick();
    uint64_t t = clock_us();
    g.blt_us += t;                                       /* blt_copy took it off at the frame's first copy */
    g.hl_queue_us += t - g.hl_t0;                        /* the CPU's part of a present: begin to the kick */
    g.blt_queued = 0;
    g.blt_pending = 1;
    if (g.hl_sync && blt_idle() < 0) hl_repair();        /* the next begin drops the driver */
}

/* no monitor shows a pointer: 0 = "shown", so the core does not draw it into the stand-in */
static int hl_cur(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y)
{
    (void)argb; (void)w; (void)h; (void)hx; (void)hy; (void)x; (void)y;
    return g.hl_on && g.hl_cursor ? 0 : -1;
}

static const struct vga_driver drv_hl = { "intel-headless", hl_begin, hl_end, hl_cur, hl_copy };

static void hl_attach(void)
{
    g.hl_sync = ig_flag("hlsync", 0);
    g.hl_cursor = ig_flag("hlcursor", 1);
    g.hl_on = 1;
    vga_attach(&drv_hl, ig_self);                        /* the first frame copies the whole scene */
    ii("headless: on: the desktop's frames go into the stand-in through the blitter (%s)%s",
       g.hl_sync ? "the CPU waits for each frame, intel.hlsync=1" : "the CPU does not wait for them",
       g.hl_cursor ? "; the pointer is not drawn into it" : "");
}

/* the driver off (the copies in flight first), then the GGTT as it was */
static void hl_detach(void)
{
    if (!g.hl_on && vga_driver() != &drv_hl) return;
    if (g.blt_on) blt_idle();
    g.hl_on = 0;
    if (vga_driver() == &drv_hl) vga_set_driver(0);
}

static void hl_stop(void)
{
    hl_detach();
    if (g.headless && g.misc_gtt) {
        gtt_restore();
        g.misc_gtt = 0;
        g.misc_cpu = 0;
    }
}

/* ------------------------------------------------------------ monitors (phase 2's start: read only) */
static void hpd_read(int log)
{
    uint32_t pw = rd(0x45404u);                          /* HSW_PWR_WELL_CTL2: state bit 2n, request bit 2n+1 */
    g.hpd_isr = rd(SDEISR);
    g.hpd_ctl = rd(PCH_PORT_HOTPLUG);
    g.hpd_ctl2 = rd(PCH_PORT_HOTPLUG2);
    if (!log) return;
    ii("monitors: hotplug detection B %s, C %s, D %s, E %s (PCH_PORT_HOTPLUG %08x %08x); live lines (SDEISR %08x): B %d C %d D %d E %d",
       g.hpd_ctl & (1u << 4) ? "on" : "off", g.hpd_ctl & (1u << 12) ? "on" : "off", g.hpd_ctl & (1u << 20) ? "on" : "off",
       g.hpd_ctl2 & (1u << 4) ? "on" : "off", g.hpd_ctl, g.hpd_ctl2, g.hpd_isr, !!(g.hpd_isr & SDE_HPD_B), !!(g.hpd_isr & SDE_HPD_C),
       !!(g.hpd_isr & SDE_HPD_D), !!(g.hpd_isr & SDE_HPD_E));
    ii("monitors: power wells %08x: PW1 %s, PW2 %s (DP AUX on B-D needs it), DDI IO B %s C %s D %s; no mode is set (phase 2)", pw,
       pw & (1u << 28) ? "on" : "off", pw & (1u << 30) ? "on" : "off", pw & (1u << 4) ? "on" : "off", pw & (1u << 6) ? "on" : "off",
       pw & (1u << 8) ? "on" : "off");
}

/* intelinfo monitors: the hotplug lines again, and each HDMI/DVI port's DDC asked for an EDID over GMBUS (an empty port
 * says NAK at once); prints what answers.  DP needs AUX, which needs power well 2: not done. */
static int hl_monitors(void)
{
    int found = 0;
    if (!g.pd) { p_printf("no Intel display driven\n"); return 1; }
    pch_probe();
    hpd_read(1);
    p_printf("hotplug lines (SDEISR %08x): B %d C %d D %d E %d; detection enables %08x %08x\n", g.hpd_isr, !!(g.hpd_isr & SDE_HPD_B),
             !!(g.hpd_isr & SDE_HPD_C), !!(g.hpd_isr & SDE_HPD_D), !!(g.hpd_isr & SDE_HPD_E), g.hpd_ctl, g.hpd_ctl2);
    for (int port = 1; port <= 3; port++) {
        uint8_t e[128];
        int pin = gmbus_pin(port);
        if (pin < 0) continue;
        if (gmbus_read(pin, 0x50, 0, e, 128) || !edid_valid(e)) { p_printf("port %c (GMBUS pin %d): no HDMI/DVI monitor answers\n", port_name[port], pin); continue; }
        const uint8_t *t = e + 54;
        uint32_t ha = t[2] | (uint32_t)(t[4] & 0xF0) << 4, va = t[5] | (uint32_t)(t[7] & 0xF0) << 4;
        uint16_t m = (uint16_t)(e[8] << 8 | e[9]);
        p_printf("port %c (GMBUS pin %d): a monitor answers: maker %c%c%c, its own mode %ux%u\n", port_name[port], pin,
                 '@' + ((m >> 10) & 31), '@' + ((m >> 5) & 31), '@' + (m & 31), ha, va);
        ii("monitors: port %c: an HDMI/DVI monitor answers on its DDC (its own mode %ux%u); not lit: no mode setting yet", port_name[port], ha, va);
        found++;
    }
    p_printf("%d monitor%s found over GMBUS; DisplayPort monitors are not asked (AUX needs power well 2); no mode is set yet\n", found,
             found == 1 ? "" : "s");
    return 0;
}
