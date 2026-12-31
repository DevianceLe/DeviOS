/* amdgpu.c -- the module amdgpu, the test laptop's AMD Radeon
 * Vega 8 (Raven Ridge APU) as a loadable driver (modular-contract 1.2 item 5:
 * the display driver is not core).
 *
 * One C source per module (module.h), so this file joins the driver's files:
 * the core, VBIOS, display and engines (gpu.c, gpu_atom.c, gpu_dcn.c,
 * gpu_eng.c) and the rings, GPU memory and DRM interface (gpu_gfx.c,
 * gpu_vm.c, gpu_drm.c; gpu_hang.c, gpu_fake.c, gpu_gl.c).  Their statics have file prefixes so they can share
 * one unit.  Built by kernel/mk/lead-modules.mk (and build.dv's modules
 * step) into kernel/mod/amdgpu.ko, installed as /lib/modules/<KABI>/amdgpu.ko.
 * the display driver (vga_attach:
 * page flips, cursor plane), the backlight (Settings' slider), the gpuinfo
 * command (modcmd.h), the "gpu" self-test, the brightness-key
 * filter, /dev/dri and its /sys files (vfs_synth_node_mod), the DEVIOS_SHOW
 * window (ui_window_desc.mod).
 *
 * The core autoloads it for 1002:15dd and 1002:15d8 (Raven, Picasso).
 * QEMU has neither: it is not loaded and the desktop stays on VBE.
 * modules.load=amdgpu gpu.fakeflip=1 in QEMU exercises vga.c's flip path
 * with two RAM buffers (the test), and a reload of it.
 *
 * Reload (modular-contract 2.4: "mode, scanout buffers, cursor, backlight;
 * VBE presents meanwhile"): save_state waits for the engines to finish their
 * work and snapshots the driver; remove(handover) puts the VBE framebuffer
 * on screen and drops what it registered but leaves the SDMA engine and the
 * rings running; the new instance's load_state takes the snapshot and its
 * probe re-attaches the display, cursor, backlight and /dev/dri without
 * re-initialising any engine.  A cold reload (modreload -c, or a state it
 * cannot take) halts the engines and starts from scratch.  While a program
 * has /dev/dri open (its GPU memory and jobs are not handed over) the module
 * is neither unloaded nor reloaded (MOD_F_RELOAD_IDLE); an update of its file
 * waits until the last such file is closed. */
/* the copy engine's registration (vga.h), vga.c's until the compositor left the kernel */
#include "vga.h"
static const struct vga_blitter *cur_blt;
void vga_set_blitter(const struct vga_blitter *b, struct module *owner) { (void)owner; cur_blt = b; }
const struct vga_blitter *vga_blitter(void) { return cur_blt; }

#include "gfxaccel.c"        /* /dev/gfxaccel (kernel/gfxaccel.h); gpu_eng.c's SDMA is its engine */
#include "gpudri.c"          /* gpu-unified: /dev/dri, its /sys files, gl.conf and /proc/gpu/N alike for every card (kernel/gpudri.h) */
#include "gpu.c"
#include "gpu_atom.c"
#include "gpu_dcn.c"
#include "gpu_eng.c"
#include "gpu_gfx.c"
#include "gpu_vm.c"
#include "gpu_hang.c"
#include "gpu_fake.c"
#include "gpu_gl.c"
#include "gpu_drm.c"

/* ------------------------------------------------------------ the reload's state */
#define AMDGPU_STATE_MAGIC 0x55504741u          /* "AGPU" */
#define AMDGPU_STATE_VERSION 1                  /* bump when a saved struct changes */
/* the first part never changes, so any later build can read it: enough to halt the engines this
 * instance leaves running when the new one cannot take the rest */
struct amdgpu_state_hdr {
    uint32_t magic, size;
    volatile uint32_t *mmio;                    /* 0: no Radeon was bound */
    int sdma_on, gfx_on;
};
struct amdgpu_saved {
    struct amdgpu_state_hdr h;
    struct gpu_core_saved core;
    struct eng_saved eng;
    struct gfx_saved gfx;
    struct vm_saved vm;
};

static long amdgpu_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct amdgpu_saved *s = buf;
    if (cap < sizeof *s) return -ENOSPC;
    /* the engines' work done first: nothing in flight crosses the reload */
    if (gpu_ok && g.sdma_on && gpu_sdma_sync() < 0) { gi("save: the SDMA engine did not finish; reloading cold"); return -EIO; }
    if (gpu_ok && gpu_gfx_on() && gfx_idle(2000)) { gi("save: a ring did not finish its jobs; reloading cold"); return -EIO; }
    if (gpu_ok) gpu_vm_reap();
    memset(s, 0, sizeof *s);
    s->h.magic = AMDGPU_STATE_MAGIC;
    s->h.size = (uint32_t)sizeof *s;
    s->h.mmio = gpu_ok ? g.mmio : 0;
    s->h.sdma_on = gpu_ok && g.sdma_on;
    s->h.gfx_on = gpu_ok && gpu_gfx_on();
    gpu_core_save(&s->core);
    s->core.drm = drm_on;
    eng_save(&s->eng);
    gfx_save(&s->gfx);
    vm_save(&s->vm);
    if (gpu_ok)
        gi("save: flip %s, cursor %s, backlight %s, sdma %s, gfx %s, /dev/dri %s (%u bytes)", g.flip_on ? "on" : "off",
           g.cursor_on ? "on" : "off", g.bl_on ? "on" : "off", g.sdma_on ? "on" : "off", gpu_gfx_on() ? "on" : "off",
           drm_on ? "on" : "off", (unsigned)sizeof *s);
    return (long)sizeof *s;
}

static int amdgpu_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct amdgpu_saved *s = buf;
    const struct amdgpu_state_hdr *h = buf;
    if (version != AMDGPU_STATE_VERSION || len != sizeof *s || h->magic != AMDGPU_STATE_MAGIC ||
        h->size != sizeof *s) {
        klog(KLOG_WARN, "gpu: the saved state is version %u, %u bytes; this build takes version %u, %u bytes",
             version, (unsigned)len, AMDGPU_STATE_VERSION, (unsigned)sizeof *s);
        if (len >= sizeof *h && h->magic == AMDGPU_STATE_MAGIC && h->mmio && (h->sdma_on || h->gfx_on)) {
            volatile uint32_t *keep = g.mmio;   /* the engines the old instance left running: halted, */
            g.mmio = h->mmio;                   /* so the cold start below sets them up from scratch */
            if (h->sdma_on) sdma_halt();
            if (h->gfx_on) gfx_halt();
            g.mmio = keep;
            klog(KLOG_WARN, "gpu: the previous instance's engines halted (sdma %d, gfx %d); starting cold",
                 h->sdma_on, h->gfx_on);
        }
        return -EINVAL;
    }
    gpu_core_load(&s->core);
    eng_load(&s->eng);
    gfx_load(&s->gfx);
    vm_load(&s->vm);
    return 0;
}

static int amdgpu_init(struct module *self)
{
    gpu_self = self;
    gxa_init_mod(self);                         /* selftest=gxa */
    gpu_module_init();
    return 0;
}

static int amdgpu_probe(struct module *self, const struct pci_dev *d)
{
    (void)self;
    return gpu_probe(d);
}

static void amdgpu_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d;
    gpu_remove(handover);
}

static void amdgpu_exit(struct module *self, int handover)
{
    (void)self;
    gpu_module_exit(handover);
}

MOD_INFO_BEGIN("amdgpu", "1.1", "Radeon Vega (Raven): display, GFX rings, GPU memory, /dev/dri")
    .flags = MOD_F_RELOAD_IDLE,                 /* open /dev/dri files hold it */
    .state_version = AMDGPU_STATE_VERSION, .depends = "",
    .npci = 2, .pci = { { 0x1002, 0x15DD, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
                        { 0x1002, 0x15D8, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
    .init = amdgpu_init, .exit = amdgpu_exit, .probe = amdgpu_probe, .remove = amdgpu_remove,
    .save_state = amdgpu_save, .load_state = amdgpu_load,
MOD_INFO_END
