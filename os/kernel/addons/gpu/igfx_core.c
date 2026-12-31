/* igfx_core.c -- the add-on intelgfx's core: switches, the start's guard,
 * register and GGTT access, stolen memory, the probe and the stages, /proc/intelgfx.
 * Register numbers from Linux's i915 (MIT, Intel; see igfx.h).  Part of intelgfx.c's unit.
 *
 * WHEN IT DRIVES ANYTHING (all must hold, else it logs one "intel: off: ..." line and the
 * firmware's framebuffer stays as it is):
 *   - /etc/devios/intel.off does not exist, and no intel=off on the command line (on from
 *     the start wherever the screen hangs on this GPU);
 *   - /etc/devios/intel.try does not: that file is written at the start and removed once the
 *     display has run 30 s under the driver (or the add-on was unloaded cleanly).  If it is still
 *     there at the next start, that start did not last: the driver stays off this once (the log
 *     says so) and counts it in /etc/devios/intel.failed; the start after tries again.  After two
 *     starts in a row that did not last it stays off until intel.failed is removed (a file from the
 *     old scheme, without a count, counts as two).  A start that lasts removes intel.failed;
 *   - the device is Intel graphics of the Gen9 family, and its aperture (BAR2) holds the
 *     framebuffer the core shows (a computer whose screen is on another graphics card is never touched);
 *   - no other display driver is attached to the core.
 * Every later failure ("intel: <stage> failed: <why>") puts the firmware's framebuffer back on
 * screen and leaves the desktop presenting through it. */
#include "vga.h"
#include "vfs.h"
#include "clock.h"
#include "task.h"
#include "input.h"
#include "ptext.h"
#include "r3apps.h"
#include "bootinfo.h"
#include "proc.h"
#include "modcmd.h"

#define INFO_CAP 6144
static char *info;                     /* the "intel:" lines, for /proc/intelgfx */
static int info_len;

static void ii(const char *fmt, ...)
{
    char line[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(line, sizeof line, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_INFO, "intel: %s", line);
    if (!info) info = kmalloc(INFO_CAP);
    int n = (int)strlen(line);
    if (info && info_len + n + 2 < INFO_CAP) {
        memcpy(info + info_len, line, (size_t)n);
        info_len += n;
        info[info_len++] = '\n';
        info[info_len] = 0;
    }
}

/* ------------------------------------------------------------ switches
 * The kernel's command line first, then /etc/devios/cmdline (read here: debug.c reads it only
 * at desktop up, after the autoload). */
static char ig_fcmd[256];

static void ig_fcmd_load(void)
{
    void *data = 0;
    size_t len = 0;
    if (vfs_read_all("/etc/devios/cmdline", &data, &len, 4096) || !data) return;
    if (len >= sizeof ig_fcmd) len = sizeof ig_fcmd - 1;
    memcpy(ig_fcmd, data, len);
    ig_fcmd[len] = 0;
    kmfree(data);
}

static const char *ig_opt(const char *key, char *v, int cap)
{
    const char *k = kcmdline_get(key);
    if (k) { strlcpy(v, k, (size_t)cap); return v; }
    int kl = (int)strlen(key);
    for (const char *p = ig_fcmd; *p; ) {
        while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') p++;
        const char *t = p;
        while (*p && *p != ' ' && *p != '\n' && *p != '\t' && *p != '\r') p++;
        if (p - t > kl && !memcmp(t, key, (size_t)kl) && t[kl] == '=') {
            int n = (int)(p - t) - kl - 1;
            if (n >= cap) n = cap - 1;
            memcpy(v, t + kl + 1, (size_t)n);
            v[n] = 0;
            return v;
        }
    }
    return 0;
}

static int ig_flag(const char *key, int dflt)
{
    char k[32], v[16];
    ksnprintf(k, sizeof k, "intel.%s", key);
    return ig_opt(k, v, sizeof v) ? (int)kstrtol(v, 0, 10) : dflt;
}

/* intel.fail names stage (no log line) */
static int ig_fail_is(const char *stage)
{
    char v[16];
    const char *f = ig_opt("intel.fail", v, sizeof v);
    return f && !strcmp(f, stage);
}

/* intel.fail=<stage>: a deliberate failure, to prove the way back */
static int ig_fail_here(const char *stage)
{
    char v[16];
    const char *f = ig_opt("intel.fail", v, sizeof v);
    if (!f || strcmp(f, stage)) return 0;
    ii("%s failed: deliberate failure (intel.fail=%s)", stage, stage);
    return 1;
}

/* ------------------------------------------------------------ registers, config space, GGTT */
static uint32_t rd(uint32_t off)
{
    if (ig_fake) return fk_rd(off);
    return g.mmio[off >> 2];
}

static void wr(uint32_t off, uint32_t v)
{
    if (ig_fake) { fk_wr(off, v); return; }
    g.mmio[off >> 2] = v;
}

static uint32_t cfg32(uint32_t off)
{
    if (ig_fake) return fk_cfg32(off);
    return pci_read32(g.pd, (uint16_t)off);
}

static uint64_t gtt_get(uint32_t idx)
{
    if (idx >= g.gtt_entries) return 0;
    if (ig_fake) return idx < fk_gtt_n ? fk_gtt[idx] : 0;
    return g.gtt[idx];
}

static void gtt_set(uint32_t idx, uint64_t pte)
{
    if (idx >= g.gtt_entries) return;
    if (ig_fake) { fk_gtt_written(idx, pte); return; }
    g.gtt[idx] = pte;
}

/* after PTE writes: posted, then the GGTT's TLB flushed (i915's gen8_ggtt_invalidate) */
static void gtt_flush(uint32_t last)
{
    (void)gtt_get(last);
    __asm__ volatile ("mfence" ::: "memory");
    wr(GFX_FLSH_CNTL, 1);
}

static uint64_t pte_phys(uint64_t pte) { return pte & 0x7FFFFFF000ull; }

/* the CPU's pointer to a GGTT offset: through the aperture (write-combined inside the core's
 * window), or for the stand-in straight to the page its PTE names (all RAM is identity-mapped) */
static void *gtt_cpu(uint32_t off)
{
    if (ig_fake) return (void *)(uintptr_t)(pte_phys(gtt_get(off >> 12)) + (off & 0xFFF));
    return (void *)(uintptr_t)(g.ap_base + off);
}

/* map [gtt_off, gtt_off + size) to physically contiguous memory at phys; the PTEs replaced are
 * saved once per range (restore with gtt_restore) */
static void gtt_map(uint32_t gtt_off, uint64_t phys, uint32_t size)
{
    uint32_t first = gtt_off >> 12, n = (size + 4095) >> 12;
    for (uint32_t i = 0; i < n; i++) gtt_set(first + i, (phys + ((uint64_t)i << 12)) | 1u);
    gtt_flush(first + n - 1);
}

static void gtt_save(uint32_t gtt_off, uint32_t size)
{
    uint32_t first = gtt_off >> 12, n = (size + 4095) >> 12;
    if (g.saved_pte) return;
    g.saved_pte = kmalloc((size_t)n * 8);
    if (!g.saved_pte) return;
    for (uint32_t i = 0; i < n; i++) g.saved_pte[i] = gtt_get(first + i);
    g.saved_first = first;
    g.saved_n = n;
}

static void gtt_restore(void)
{
    if (!g.saved_pte) return;
    for (uint32_t i = 0; i < g.saved_n; i++) gtt_set(g.saved_first + i, g.saved_pte[i]);
    gtt_flush(g.saved_first + g.saved_n - 1);
    kmfree(g.saved_pte);
    g.saved_pte = 0;
}

/* ------------------------------------------------------------ stolen memory
 * The firmware's framebuffer normally sits at the start of stolen memory; the second buffer and
 * the misc pages take stolen memory beside it when there is room (below the reserved top), else
 * RAM.  [*lo, *hi): the part of stolen memory the firmware's framebuffer uses (0, 0: none). */
static uint64_t st_next;               /* the next free stolen byte (relative) */
static uint64_t fb_st_lo, fb_st_hi;

static void stolen_probe(void)
{
    uint32_t gmch = cfg32(IG_CFG_GMCH) & 0xFFFF, ggms = (gmch >> 6) & 3, gms = (gmch >> 8) & 0xFF;
    uint32_t bdsm = cfg32(IG_CFG_BDSM);
    g.gtt_entries = ggms ? (uint32_t)(((uint64_t)1 << (20 + ggms)) / 8) : 0;
    g.dsm_base = bdsm & 0xFFF00000u;
    g.dsm_size = gms < 0xF0 ? (uint64_t)gms << 25 : (uint64_t)(gms - 0xF0 + 1) << 22;
    g.dsm_top = g.dsm_size;
    uint32_t rsv = rd(GEN6_STOLEN_RESERVED);
    if ((rsv & 1) && (rsv & 0xFFF00000u) > g.dsm_base && (rsv & 0xFFF00000u) < g.dsm_base + g.dsm_size)
        g.dsm_top = (rsv & 0xFFF00000u) - g.dsm_base;
    ii("memory: GGTT %u MiB of entries (%u MiB of graphics addresses), stolen %llu MiB (usable %llu MiB, reserved register %08x), aperture %llu MiB",
       ggms ? 1u << ggms : 0, (unsigned)((uint64_t)g.gtt_entries * 4096 >> 20), (unsigned long long)(g.dsm_size >> 20),
       (unsigned long long)(g.dsm_top >> 20), rsv, (unsigned long long)(g.ap_size >> 20));
}

/* physically contiguous backing for size bytes: stolen memory if it fits, else RAM (*ram set) */
static uint64_t backing(uint32_t size, void **ram)
{
    *ram = 0;
    uint64_t s = (st_next + 0xFFFF) & ~0xFFFFull;
    if (s < fb_st_hi && s + size > fb_st_lo) s = (fb_st_hi + 0xFFFF) & ~0xFFFFull;
    if (g.dsm_size && s + size <= g.dsm_top) {
        st_next = s + size;
        return g.dsm_base + s;
    }
    void *p = kmalloc((size_t)size + 4096);
    if (!p) return 0;
    memset(p, 0, (size_t)size + 4096);
    *ram = p;
    return ((uint64_t)(uintptr_t)p + 4095) & ~4095ull;
}

/* ------------------------------------------------------------ the switch file and the start's guard */
#define IG_OFF  "/etc/devios/intel.off"
#define IG_TRY  "/etc/devios/intel.try"
#define IG_FAIL "/etc/devios/intel.failed"

static int file_there(const char *p)
{
    struct vfs_stat st;
    return vfs_stat(p, &st) == 0;
}

/* starts in a row that did not last (intel.failed): 0 without the file, 2 for one without a count */
static int fails_in_row(void)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all(IG_FAIL, (void **)&t, &n, 256) || !t) return file_there(IG_FAIL) ? 2 : 0;
    int c = n && t[0] >= '1' && t[0] <= '9' ? (int)kstrtol(t, 0, 10) : 2;
    kmfree(t);
    return c;
}

/* 0: go on (intel.try written), < 0: stay off */
static int guard_start(void)
{
    if (!ig_fake && file_there(IG_OFF)) {
        ii("off: %s is there; the firmware's framebuffer stays (remove it to use the driver)", IG_OFF);
        return -1;
    }
    if (file_there(IG_TRY)) {
        int n = (ig_fake ? 0 : fails_in_row()) + 1;
        char c[48];
        int len = ksnprintf(c, sizeof c, "%d starts in a row did not last\n", n);
        vfs_unlink(IG_TRY);
        if (!ig_fake && vfs_write_all(IG_FAIL, c, (size_t)len) < 0) ii("guard: %s could not be written", IG_FAIL);
        if (n >= 2) ii("off: the last start did not last (%s was left), the %d before it neither; the firmware's framebuffer stays until %s is removed",
                       IG_TRY, n - 1, IG_FAIL);
        else ii("off: the last start did not last (%s was left); the firmware's framebuffer stays this once, the next start tries again", IG_TRY);
        return -1;
    }
    if (!ig_fake && fails_in_row() >= 2) {
        ii("off: %s says the last starts did not last; the firmware's framebuffer stays (remove it to try again)", IG_FAIL);
        return -1;
    }
    static const char msg[] = "intelgfx started; removed after 30 s of display\n";
    if (vfs_write_all(IG_TRY, msg, sizeof msg - 1) < 0) ii("guard: %s could not be written; going on without it", IG_TRY);
    g.start_ms = clock_ms();
    return 0;
}

static void guard_done(const char *why)
{
    if (g.try_cleared) return;
    g.try_cleared = 1;
    vfs_unlink(IG_TRY);
    if ((g.flip_on || g.hl_on) && file_there(IG_FAIL)) vfs_unlink(IG_FAIL);    /* this start lasted: the count starts again */
    ii("guard: %s removed (%s)", IG_TRY, why);
}

/* the module's poller: after the guard's 30 s a short task removes intel.try (no file work in a poller) */
static int guard_spawned;
static void guard_task(void *arg)
{
    (void)arg;
    guard_done(g.flip_on ? "the display ran 30 s under the driver" : g.hl_on ? "the desktop ran 30 s headless under the driver" :
               "30 s without the driver's display; nothing to guard");
}

static int ig_poll(void *arg)
{
    (void)arg;
    if (g.pd && g.stages_done && !g.try_cleared && !guard_spawned && g.start_ms && clock_ms() - g.start_ms > 30000) {
        guard_spawned = 1;
        if (mod_task_spawn(ig_self, "intelgfx-guard", guard_task, 0, 0) < 0) guard_spawned = 0;
    }
    return 0;
}

/* ------------------------------------------------------------ which device */
static int gen9_id(uint16_t dev)
{
    uint16_t hi = dev & 0xFF00;
    return hi == 0x1900 || hi == 0x5900 || hi == 0x3E00 || hi == 0x9B00 || (dev & 0xFFF0) == 0x87C0;
}

static void pch_probe(void)
{
    g.pch_cnp = 0;
    g.pch_id = 0;
    for (int i = 0; ; i++) {
        const struct pci_dev *d = pci_find_class(0x06, 0x01, -1, i);   /* the ISA bridge = the PCH */
        if (!d) break;
        if (d->vendor != 0x8086) continue;
        g.pch_id = d->device;
        uint16_t t = d->device & 0xFF80;
        g.pch_cnp = t == 0xA300 || t == 0x9D80 || t == 0x0280 || t == 0x0680;
        break;
    }
}

static void ig_stages(void *arg);
static void ig_register(void);
static int ig_registered;
static const char *hl_standin_why(const struct pci_dev *d, uint64_t lfb);

/* the probe: real hardware, or the stand-in's device (ig_fake) */
static int ig_probe(const struct pci_dev *d)
{
    char v[8];
    ig_fcmd_load();
    const char *off = ig_opt("intel", v, sizeof v);
    if (off && !strcmp(off, "off")) { ii("off (intel=off)"); return -ENODEV; }
    if (g.pd) return -EBUSY;
    if (d->class_code != 3 || d->vendor != 0x8086) return -ENODEV;
    uint64_t lfb = (uint64_t)(uintptr_t)vga_fb();
    int headless = 0;
    if (!lfb || lfb < d->bar[2] || lfb >= d->bar[2] + d->bar_size[2]) {
        const char *why = hl_standin_why(d, lfb);        /* devios.efi's stand-in, no monitor */
        if (why) {
            ii("%02x:%02x.%d %04x:%04x: the screen's framebuffer is not in its aperture; not this machine's screen, not driving it (not headless: %s)",
               d->bus, d->dev, d->fn, d->vendor, d->device, why);
            return -ENODEV;
        }
        headless = 1;
    }
    if (!gen9_id(d->device)) {
        ii("%04x:%04x is not Gen9 graphics (Skylake .. Comet Lake); not driving it", d->vendor, d->device);
        return -ENODEV;
    }
    if (vga_driver()) { ii("off: the display driver %s is attached already", vga_driver()->name); return -EBUSY; }
    if (guard_start() < 0) return -ENODEV;
    memset(&g, 0, sizeof g);
    g.start_ms = clock_ms();
    g.pd = d;
    g.pipe = g.trans = g.port = -1;
    g.lfb = lfb;
    g.headless = headless;
    g.ap_base = d->bar[2];
    g.ap_size = d->bar_size[2];
    ii("found %02x:%02x.%d %04x:%04x rev %02x, subsystem %04x:%04x%s%s", d->bus, d->dev, d->fn, d->vendor, d->device,
       d->revision, d->subsys_vendor, d->subsys_id, ig_fake ? " (the stand-in device)" : "",
       headless ? "; no monitor: the screen is devios.efi's stand-in, the driver runs headless" : "");
    if (!ig_fake) {
        pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);
        if (ig_fail_here("mmio") || d->bar_size[0] < 0x200000 || !(g.mmio = (volatile uint32_t *)pci_map_bar(d, 0))) {
            ii("mmio failed: BAR0 not mapped; the firmware's framebuffer stays");
            g.pd = 0;
            guard_done("not started");
            return -ENODEV;
        }
        g.mmio_size = (uint32_t)d->bar_size[0];
        g.gtt = (volatile uint64_t *)((uintptr_t)g.mmio + d->bar_size[0] / 2);
        if (rd(PIPECONF(0)) == 0xFFFFFFFFu) {
            ii("mmio failed: the registers read all ones; the firmware's framebuffer stays");
            g.pd = 0;
            guard_done("not started");
            return -ENODEV;
        }
    }
    ig_register();
    if (mod_task_spawn(ig_self, "intelgfx", ig_stages, 0, 0) < 0) {
        ii("stages failed: no task; the firmware's framebuffer stays");
        g.stages_done = 1;
    }
    return 0;
}

/* ------------------------------------------------------------ the stages (a task: the probe returns at once) */
static int disp_readout(void);
static void disp_edid(void);
static int flip_start(void);
static void flip_stop(void);
static int blt_start(void);
static void blt_stop(void);
static int hl_start(void);
static void hl_attach(void);
static void hl_detach(void);
static void hl_stop(void);
static void hpd_read(int log);
static int igd_start(void);
static void igd_stop(void);

static void ig_stages(void *arg)
{
    (void)arg;
    task_sleep_ms(ig_fake ? 100 : 1500);
    pch_probe();
    stolen_probe();
    uint32_t plo = rd(PRIVATE_PAT_LO), phi = rd(PRIVATE_PAT_HI);
    ii("pch %04x (%s pin numbers), PPAT %08x %08x", g.pch_id, g.pch_cnp ? "Cannon Point" : "Sunrise Point", phi, plo);
    if (g.headless) {                            /* no pipe to drive; the GT and the stand-in */
        hpd_read(1);
        if (!ig_flag("blt", 1)) ii("headless: off (intel.blt=0): without the blitter there is nothing to do; the core copies the frames");
        else if (hl_start() == 0) {
            if (blt_start() == 0) hl_attach();
            if (!g.hl_on) { hl_stop(); ii("headless: off: the core copies the frames into the stand-in as before"); }
        }
    } else if (disp_readout() == 0) {
        disp_edid();
        if (ig_flag("flip", 1)) {
            if (flip_start() == 0 && ig_flag("blt", 1)) blt_start();
        } else ii("flip: off (intel.flip=0); the firmware's framebuffer stays");
    }
    g.stages_done = 1;
    if (g.headless)
        ii("ready: headless (no monitor), frames into the stand-in %s, blitter %s%s", g.hl_on ? "by the blitter" : "by the CPU",
           g.blt_on ? (g.blt_flush ? "on (the CPU flushes the scene's lines first)" : "on") : "off",
           g.blt_on && g.blt_llc ? ", its memory through the LLC" : "");
    else
        ii("ready: display %s, cursor plane %s, blitter %s", g.flip_on ? "page flips" : "firmware framebuffer",
           g.cursor_on ? "on" : "off", g.blt_on ? (g.blt_flush ? "on (the CPU flushes the scene's lines first)" : "on") : "off");
    igd_start();                                 /* intel-drm: /dev/dri for Mesa when switched on */
}

/* the add-on goes: the firmware's framebuffer back on screen, everything registered dropped */
static void ig_remove(void)
{
    if (!g.pd) return;
    igd_stop();                                  /* intel-drm: no DRM file is open (each holds the add-on) */
    if (g.headless) hl_detach();                 /* the core copies into the stand-in again before the blitter stops */
    blt_stop();
    flip_stop();
    if (g.headless) hl_stop();
    if (!g.try_cleared && g.start_ms) guard_done("the add-on was stopped cleanly");
    ii(g.headless ? "removed: the core copies the frames into the stand-in" : "removed: the firmware's framebuffer is on screen");
    g.pd = 0;
}

/* ------------------------------------------------------------ /proc/intelgfx */
static void ig_text(struct ptext *t)
{
    if (info) ptext_printf(t, "%s", info);
    else ptext_printf(t, "no Intel display driven\n");
    if (!g.pd) return;
    ptext_printf(t, "--- now ---\n");
    if (g.pipe >= 0)
        ptext_printf(t, "pipe %c surf %08x live %08x line %u frames %u\n", 'A' + g.pipe, rd(PLANE_SURF(g.pipe)),
                     rd(PLANE_SURFLIVE(g.pipe)), rd(PIPEDSL(g.pipe)) & 0x1FFF, rd(PIPE_FRMCOUNT(g.pipe)));
    if (g.headless)
        ptext_printf(t, "headless %d frames %u, the CPU's part of a present %u us, %u waited for the blitter (%llu us in all), pointer %s; hotplug %08x\n",
                     g.hl_on, g.hl_frames, g.hl_frames ? (unsigned)(g.hl_queue_us / g.hl_frames) : 0, g.hl_waits,
                     (unsigned long long)g.hl_wait_us, g.hl_cursor ? "not drawn" : "drawn by the CPU", g.hpd_isr);
    else
        ptext_printf(t, "flips %u on %d cursor %d\n", g.flips, g.flip_on, g.cursor_on);
    if (g.flips) {
        ptext_printf(t, "landed at lines");
        for (uint32_t i = 0; i < 8 && i < g.land_n; i++) ptext_printf(t, " %u", g.land_line[i]);
        ptext_printf(t, "\n");
    }
    ptext_printf(t, "blitter %d flush %d frames %u rects %u us/frame %u fails %u llc %d\n", g.blt_on, g.blt_flush, g.blt_frames,
                 g.blt_rects, g.blt_frames ? (unsigned)(g.blt_us / g.blt_frames) : 0, g.blt_fails, g.blt_llc);
    if (g.blt_on || g.blt_fails)
        ptext_printf(t, "bcs head %08x tail %08x acthd %08x ipehr %08x eir %08x\n", rd(RING_HEAD(BCS)), rd(RING_TAIL(BCS)),
                     rd(RING_ACTHD(BCS)), rd(RING_IPEHR(BCS)), rd(RING_EIR(BCS)));
}
static int t_intel(void);
static long ig_check(void);
static int hl_monitors(void);
static int igd_cmd(int argc, char **argv);

/* the command intelinfo (dvsys, user/sys/addon.c; it runs here, in the caller's process, prints to its output):
 *   intelinfo           what /proc/intelgfx shows
 *   intelinfo check     2 s of evidence without touching the desktop: frames by flip, the screen against the scene
 *   intelinfo fallback  the next frame fails on purpose: the firmware's framebuffer must come back, the desktop go on
 *   intelinfo test      the self-test "intel" (it drags the Settings window: not while someone works on the machine)
 *   intelinfo monitors the hotplug lines, and each HDMI/DVI port's DDC asked for an EDID (igfx_head.c) */
static int intelinfo_main(int argc, char **argv)
{
    if (argc < 2) {
        p_printf("%s", info ? info : "no Intel display driven\n");
        if (g.pd && g.pipe >= 0)
            p_printf("now: pipe %c surface %08x live %08x line %u frame %u; flips %u, blitter frames %u rectangles %u failures %u\n",
                     'A' + g.pipe, rd(PLANE_SURF(g.pipe)), rd(PLANE_SURFLIVE(g.pipe)), rd(PIPEDSL(g.pipe)) & 0x1FFF,
                     rd(PIPE_FRMCOUNT(g.pipe)), g.flips, g.blt_frames, g.blt_rects, g.blt_fails);
        if (g.pd && g.headless)
            p_printf("now: headless %s; frames %u, by the blitter %u (rectangles %u), %u waited for it (%llu us in all), failures %u\n",
                     g.hl_on ? "on" : "off", g.hl_frames, g.blt_frames, g.blt_rects, g.hl_waits, (unsigned long long)g.hl_wait_us, g.blt_fails);
        return 0;
    }
    if (!strcmp(argv[1], "check")) {
        if (!g.flip_on && !g.hl_on) { p_printf(g.headless ? "headless mode is off\n" : "page flips are off\n"); return 1; }
        uint32_t f0 = g.headless ? g.hl_frames : g.flips, b0 = g.blt_frames;
        long bad = ig_check();
        p_printf("%u frames %s in 2 s, %u by the blitter; the %s against the scene: %ld pixels differ\n",
                 (g.headless ? g.hl_frames : g.flips) - f0, g.headless ? "into the stand-in" : "by page flip", g.blt_frames - b0,
                 g.headless ? "stand-in" : "screen", bad);
        return bad ? 1 : 0;
    }
    if (!strcmp(argv[1], "monitors")) return hl_monitors();
    if (!strcmp(argv[1], "drm")) return igd_cmd(argc - 1, argv + 1);
    if (!strcmp(argv[1], "fallback")) {
        if (!g.flip_on && !g.hl_on) { p_printf("no page flips to fail\n"); return 1; }
        g.fail_present = 1;
        p_printf(g.headless ? "the next frame fails on purpose: the core copies the frames again\n"
                            : "the next frame fails on purpose: the firmware's framebuffer comes back\n");
        return 0;
    }
    if (!strcmp(argv[1], "test")) { int r = t_intel(); p_printf("self-test intel: %s (the log has its lines)\n", r ? "FAILED" : "passed"); return r; }
    p_printf("Usage: intelinfo [check|fallback|test|monitors|drm [on|check]]\n");
    return 2;
}
MODCMD(intelinfo, intelinfo_main)
static struct ptext_file ig_file = { "/proc/intelgfx", ig_text, 0, 0, 0 };

static void ig_register(void)
{
    if (ig_registered) return;
    ig_registered = 1;
    ptext_add(&ig_file, ig_self);
    ptext_add(&intelinfo_file, ig_self);
    debug_selftest_register_mod("intel", t_intel, ig_self);
    mod_poller_add(ig_self, ig_poll, 0);
}
