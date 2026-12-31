/* gpu.c -- the native AMD Radeon driver's core.  Finds the GPU,
 * maps its registers, runs the read-only bring-up (gpu_atom.c reads the
 * VBIOS, gpu_dcn.c the display state), then starts the later stages in a
 * task (gpu.h lists them and their
 * switches), and provides `gpuinfo` and the "gpu" self-test.
 *
 * Safety: reads first, writes only behind their switches, every failure
 * falls back to VBE with a "gpu: ... failed" line; gpu=off is no driver.
 * Since this is part of the module amdgpu (amdgpu.c): the core
 * autoloads it for the Raven's PCI ids and calls gpu_probe; without one
 * (QEMU) it is not loaded at all and the core presents through VBE. */
#include "gpu_int.h"
#include "task.h"
#include "clock.h"
#include "proc.h"
#include "vga.h"
#include "debug_int.h"
#include "input.h"
#include "vfs.h"
#include "modcmd.h"
#include "gpuheat.h"
#include "r3apps.h"         /* settings_launch: the self-test shows the brightness slider */

struct gpu_state g;
struct module *gpu_self;                /* amdgpu.c: this module (its DMA memory, tasks, guarded ops) */
static int gpu_ok;
static char *info;
static int info_len;
#define INFO_CAP 8192

int gpu_found(void) { return gpu_ok; }

void gi(const char *fmt, ...)
{
    char line[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(line, sizeof line, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_INFO, "gpu: %s", line);
    if (!info) info = kmalloc(INFO_CAP);
    int n = (int)strlen(line);
    if (info && info_len + n + 2 < INFO_CAP) {
        memcpy(info + info_len, line, (size_t)n);
        info_len += n;
        info[info_len++] = '\n';
        info[info_len] = 0;
    }
}

/* The command line: QEMU's fw_cfg one is there from the start, but the
 * test laptop's /etc/devios/cmdline is only read at "desktop up" (debug.c),
 * after the module's probe.  So gpu_probe reads that file itself, and the switches
 * are looked up in the kernel's command line first, then in this copy. */
static char fcmd[256];

static void fcmd_load(void)
{
    void *data = 0;
    size_t len = 0;
    if (vfs_read_all("/etc/devios/cmdline", &data, &len, 4096) || !data) return;
    if (len >= sizeof fcmd) len = sizeof fcmd - 1;
    memcpy(fcmd, data, len);
    fcmd[len] = 0;
    kmfree(data);
}

/* key's value (copied into v), or 0 */
static const char *opt(const char *key, char *v, int cap)
{
    const char *k = kcmdline_get(key);
    if (k) { strlcpy(v, k, (size_t)cap); return v; }
    int kl = (int)strlen(key);
    for (const char *p = fcmd; *p; ) {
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

int gpu_flag(const char *key, int dflt)
{
    char k[24], v[16];
    ksnprintf(k, sizeof k, "gpu.%s", key);
    return opt(k, v, sizeof v) ? (int)kstrtol(v, 0, 10) : dflt;
}

int gpu_fail_here(const char *stage)
{
    char v[16];
    const char *f = opt("gpu.fail", v, sizeof v);
    if (!f || strcmp(f, stage)) return 0;
    gi("%s failed: deliberate failure (gpu.fail=%s)", stage, stage);
    return 1;
}

uint64_t gpu_vram_cpu(uint64_t off) { return g.vram_bar + off; }
uint64_t gpu_vram_mc(uint64_t off) { return g.fb_mc + off; }

/* ------------------------------------------------------------ gpuinfo */
/* what gpuinfo prints, a line at a time: what the driver found (its "gpu:"
 * log lines), then the live registers */
static int gl_command(int argc, char **argv, void (*out)(const char *));    /* gpu_gl.c */
static void gl_status(void (*out)(const char *));
static int gfx_fake, fake_hang;
static uint32_t fake_us = 3000;                 /* gpu_fake.c: a job's length */
static int fake_start(void);
static void gpuinfo_print(void (*out)(const char *line))
{
    if (gfx_fake) { gl_status(out); return; }
    if (!info) { out(gpu_ok ? "the driver is starting" : "no AMD GPU, display stays on VBE"); return; }
    char l[260];
    for (const char *p = info, *e; *p; p = *e ? e + 1 : e) {
        e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        int n = (int)(e - p) < (int)sizeof l - 1 ? (int)(e - p) : (int)sizeof l - 1;
        memcpy(l, p, (size_t)n);
        l[n] = 0;
        out(l);
    }
    if (!gpu_ok || !g.ro_done) return;
    gl_status(out);
    out("--- now ---");
    gpu_dcn_live(out);
}

static void out_tty(const char *s) { p_printf("%s\n", s); }
static void out_log(const char *s) { klog(KLOG_INFO, "gpu: gpuinfo> %s", s); }

static int gpuinfo_main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "gl")) return gl_command(argc - 2, argv + 2, out_tty);
    if (argc > 2 && gfx_fake && !strcmp(argv[1], "fakehang")) { fake_hang = (int)kstrtol(argv[2], 0, 10); return 0; }
    if (argc > 2 && gfx_fake && !strcmp(argv[1], "fakejob")) { fake_us = (uint32_t)kstrtol(argv[2], 0, 10); return 0; }
    gpuinfo_print(out_tty);
    return 0;
}

MODCMD(gpuinfo, gpuinfo_main)          /* the program is ring 3: user/sys/addon.c */

/* ------------------------------------------------------------ the chip's temperature for `sensors` (kernel/gpuheat.h)
 * THM_TCON_CUR_TMP (THM block, register 0x16600: SMN 0x59800 seen through the GPU's registers), what Linux's amdgpu shows as
 * the Raven's temperature (smu10_hwmgr.c, smu10_thermal_get_temperature; Raven's SMU has no metrics figure of its own for it).
 * It is the APU's one die sensor: the same figure k10temp calls the CPU's Tctl, decoded the same way (k10temp.c): bits 31-21
 * in 1/8 degree, minus 49 degrees in the -49 range (bit 19, or both TJ select bits 17-16).  A plain read; the chip has no fan. */
#define THM_TCON_CUR_TMP 0x16600
int amdgpu_heat(struct gpu_heat *h, int max, int ask)
{
    (void)ask;
    if (max < 1 || !gpu_ok || !g.mmio || g.mmio_size < 0x80000) return 0;
    uint32_t v = rr(THM_TCON_CUR_TMP);
    if (v == 0xFFFFFFFFu || !v) return 0;
    int mc = (int)(v >> 21) * 125;
    if (v & (1u << 19) || (v & 0x30000u) == 0x30000u) mc -= 49000;
    if (mc < -20000 || mc > 125000) return 0;
    memset(h, 0, sizeof *h);
    ksnprintf(h->name, sizeof h->name, "AMD Radeon Vega (%s)", g.chip ? g.chip : "Raven");
    strlcpy(h->src, "amdgpu", sizeof h->src);
    h->temp_mc = mc;
    h->mem_mc = GPU_HEAT_NONE;
    for (int i = 0; i < GPU_HEAT_FANS; i++) h->fan_rpm[i] = h->fan_pct[i] = -1;
    strlcpy(h->note, "the APU's one sensor, also the CPU's Tctl", sizeof h->note);
    return 1;
}
MOD_EXPORT(amdgpu_heat)

/* ------------------------------------------------------------ brightness keys
 * KEY_BRIGHTNESSUP/DOWN (a keyboard that sends them) step the backlight by
 * 10%; swallowed only when the driver drives the backlight. */
static int bl_keys(const struct input_event *ev, void *arg)
{
    (void)arg;
    if (ev->type != INPUT_KEY || (ev->key.code != KEY_BRIGHTNESSUP && ev->key.code != KEY_BRIGHTNESSDOWN)) return 0;
    int cur = gpu_backlight_get();
    if (cur < 0) return 0;
    if (!ev->key.down) return 1;
    int up = ev->key.code == KEY_BRIGHTNESSUP, want = cur + (up ? 10 : -10);
    want = want > 100 ? 100 : want < 5 ? 5 : want;
    gpu_backlight_set(want);
    klog(KLOG_INFO, "gpu: brightness key %s (%s): %d%% -> %d%%", up ? "up" : "down",
         ev->source == INPUT_SRC_TEST ? "test" : ev->source == INPUT_SRC_USB ? "usb" : "keyboard", cur, gpu_backlight_get());
    return 1;
}

static const char *chip_name(uint16_t dev, uint32_t rev)
{
    if (dev == 0x15d8) return rev >= 8 ? "raven2" : "picasso";
    if (dev == 0x15dd) return rev >= 8 ? "raven2" : "raven";
    return 0;
}

/* stage 1, read only: the chip, its memory, the VBIOS, the display state */
static void read_only(void)
{
    g.rev = fld(rr(RCC_DEV0_EPF0_STRAP0), 24, 4);
    g.chip = chip_name(g.pd->device, g.rev);
    g.vram_mb = rr(RCC_CONFIG_MEMSIZE);
    uint32_t fbb = rr(MC_VM_FB_LOCATION_BASE), fbt = rr(MC_VM_FB_LOCATION_TOP);
    g.fb_mc = (uint64_t)(fbb & 0xFFFFFF) << 24;
    g.fb_mc_top = ((uint64_t)(fbt & 0xFFFFFF) << 24) | 0xFFFFFF;
    g.fb_phys = (uint64_t)(rr(MC_VM_FB_OFFSET) & 0xFFFFFF) << 24;
    gi("chip %s (Raven Ridge: gfx9, DCN 1.0, SDMA 4.1, PSP 10), ati rev strap %u, firmware %s_*.bin",
       g.chip, g.rev, g.chip);
    gi("vram: %u MiB carve-out at system %llx, GPU (MC) %llx-%llx", g.vram_mb,
       (unsigned long long)g.fb_phys, (unsigned long long)g.fb_mc, (unsigned long long)g.fb_mc_top);
    gi("mmhub: agp bot %x top %x base %x, aperture %x-%x, l1 tlb %08x, l2 %08x, ctx0 %08x",
       rr(MC_VM_AGP_BOT), rr(MC_VM_AGP_TOP), rr(MC_VM_AGP_BASE), rr(MC_VM_SYSTEM_APERTURE_LOW_ADDR),
       rr(MC_VM_SYSTEM_APERTURE_HIGH_ADDR), rr(MC_VM_MX_L1_TLB_CNTL), rr(VM_L2_CNTL), rr(VM_CONTEXT0_CNTL));
    gi("gfx: grbm %08x %08x, cp %08x me %08x mec %08x rlc %08x, gb_addr_config %08x",
       rr(GRBM_STATUS), rr(GRBM_STATUS2), rr(CP_STAT), rr(CP_ME_CNTL), rr(CP_MEC_CNTL), rr(RLC_CNTL),
       rr(GB_ADDR_CONFIG));
    gi("sdma0: f32 %08x cntl %08x status %08x rb %08x, psp c2p 33=%08x 35=%08x 64=%08x 81=%08x",
       rr(SDMA0_F32_CNTL), rr(SDMA0_CNTL), rr(SDMA0_STATUS_REG), rr(SDMA0_GFX_RB_CNTL),
       rr(MP0_SMN_C2PMSG_33), rr(MP0_SMN_C2PMSG_35), rr(MP0_SMN_C2PMSG_64), rr(MP0_SMN_C2PMSG_81));
    if (gpu_bios_read() == 0) gpu_atom_parse();
    gpu_dcn_state();
    g.ro_done = 1;
}

/* ------------------------------------------------------------ the stages */
/* a writing stage switched on: say so before the first write */
static int stage_go(const char *name, int dflt)
{
    if (!gpu_flag(name, dflt)) return 0;
    gi("%s: starting (register writes)", name);
    task_sleep_ms(10);
    return 1;
}

static const struct backlight_ops gpu_bl_ops = { gpu_backlight_get, gpu_backlight_set };

static void stages_task(void *arg)
{
    (void)arg;
    int fast = gpu_gl_fast();                /* gpu_gl.c: all of this went well the last time */
    task_sleep_ms(500);
    read_only();
    /* aux, bl and flip are on by default and sdma */
    gi("stages: aux=%d flip=%d cursor=%d bl=%d sdma=%d gfx=%d", gpu_flag("aux", 1), gpu_flag("flip", 1),
       gpu_flag("cursor", 0), gpu_flag("bl", 1), gpu_flag("sdma", 1), gpu_flag("gfx", 0));
    gpu_measure_refresh();
    if (stage_go("aux", 1)) gpu_aux_edid();
    if (stage_go("bl", 1) && gpu_bl_start() == 0) {
        input_add_filter_mod(bl_keys, 0, gpu_self);
        backlight_register(&gpu_bl_ops, gpu_self);   /* Settings' Brightness slider (vga.h) */
    }
    if (stage_go("flip", 1) || stage_go("cursor", 0)) gpu_flip_start();
    if (stage_go("sdma", 1)) gpu_engines_start();
    if (fast) gpu_gl_fast_done();                        /* before a program can start the graphics engine */
    if (stage_go("gfx", 0) && gpu_gfx_start() == 0 && gpu_flag("drm", 1))
        gpu_drm_start();                                 /* GPU memory and /dev/dri */
    if (g.sdma_on && !gpu_gfx_on() && gpu_gl_offer()) gpu_drm_start();   /* gl.conf; the engine starts at the first open */
    g.stages_done = 1;
    gi("stages done: flip %s, cursor %s, backlight %s, sdma %s, gfx %s", g.flip_on ? "on" : "off",
       g.cursor_on ? "on" : "off", g.bl_on ? "on" : "off", g.sdma_on ? "on" : "off", gpu_gfx_on() ? "on" : "off");
}

/* ------------------------------------------------------------ flip buffers (opt round)
 * gpu_dcn.c's page-flip buffers and, with three of them (gpu.compose), the
 * rectangles each one missed; here so the fake driver below shares them. */
#define NBUF 3
#define BUF2_OFF  0x1800000u                 /* 24 MiB: between the PSP's TMR (20-24) and gpu_eng.c's E_TEST (32) */
#define BUF2_END  0x2000000u
static uint64_t buf_off[NBUF];
static uint32_t *buf_cpu[NBUF];
static int nbuf = 2;
static uint32_t mb_catchup;                  /* catch-up rectangles copied */

/* the rectangles each buffer missed: what was copied into the others since
 * it was last drawn into (-1: all of it) */
#define STALE_MAX 24
struct srect { int x, y, w, h; };
static struct srect stale[NBUF][STALE_MAX];
static int nstale[NBUF];

static void stale_add(int got, int x, int y, int w, int h)
{
    for (int b = 0; b < nbuf; b++) {
        if (b == got || nstale[b] < 0) continue;
        int i, n = nstale[b];
        for (i = 0; i < n; i++) {
            struct srect *s = &stale[b][i];
            if (x >= s->x && y >= s->y && x + w <= s->x + s->w && y + h <= s->y + s->h) break;   /* inside one */
            if (s->x >= x && s->y >= y && s->x + s->w <= x + w && s->y + s->h <= y + h) {        /* covers one */
                s->x = x; s->y = y; s->w = w; s->h = h;
                break;
            }
        }
        if (i < n) continue;
        if (n == STALE_MAX) { nstale[b] = -1; continue; }
        stale[b][n].x = x; stale[b][n].y = y; stale[b][n].w = w; stale[b][n].h = h;
        nstale[b] = n + 1;
    }
}

static void buf_copy(int b, int x, int y, int w, int h)   /* scene -> buffer b: the engine, else the CPU */
{
    if (gpu_sdma_rect(gpu_vram_mc(buf_off[b]), vga_fb_pitch(), x, y, w, h) == 0) return;
    const uint32_t *s = vga_backbuf();
    int pitch = vga_fb_pitch();
    for (int j = 0; j < h; j++) memcpy(buf_cpu[b] + (y + j) * pitch + x, s + (y + j) * vga_w + x, (size_t)w * 4);
}

static void stale_flush(int b)
{
    if (nstale[b] < 0) { buf_copy(b, 0, 0, vga_w, vga_h); mb_catchup++; }
    else for (int i = 0; i < nstale[b]; i++) { struct srect *s = &stale[b][i]; buf_copy(b, s->x, s->y, s->w, s->h); mb_catchup++; }
    nstale[b] = 0;
}


/* ------------------------------------------------------------ gpu.fakeflip=1
 * QEMU only (no AMD GPU): drives vga.c's double-buffered present path with
 * two RAM "buffers"; showing one = copying it to the real framebuffer, and
 * a "cursor plane" = the pointer blended on top (as wm.c would draw it).
 * The desktop tour with gpu.fakeflip=1 must look the same as without. */
static uint32_t *fk_buf[2], *fk_fb;
static int fk_shown, fk_frames, fk_x = -1, fk_y, fk_hx, fk_hy, fk_w, fk_h;
static const uint32_t *fk_img;

static uint32_t *fk_px(int i);
static void fk_copy(int x, int y, int w, int h)      /* shown buffer -> screen */
{
    int pitch = vga_fb_pitch();
    for (int j = y < 0 ? -y : 0; j < h && y + j < vga_h; j++)
        for (int i = x < 0 ? -x : 0; i < w && x + i < vga_w; i++)
            fk_fb[(y + j) * pitch + x + i] = fk_px(fk_shown)[(y + j) * pitch + x + i];
}

static void fk_ptr(void)
{
    const uint32_t *bb = vga_backbuf();
    int pitch = vga_fb_pitch(), x0 = fk_x - fk_hx, y0 = fk_y - fk_hy;
    if (fk_x < 0 || !fk_img) return;
    for (int j = 0; j < fk_h; j++)
        for (int i = 0; i < fk_w; i++) {
            int x = x0 + i, y = y0 + j;
            uint32_t sp = fk_img[j * fk_w + i], d, rb, gg;
            if (x < 0 || y < 0 || x >= vga_w || y >= vga_h || !(sp >> 24)) continue;
            uint32_t a = sp >> 24;
            a += a >> 7;
            d = bb[y * vga_w + x];
            rb = d & 0xFF00FF; gg = d & 0x00FF00;
            rb += (((sp & 0xFF00FF) - rb) * a >> 8) & 0xFF00FF;
            gg += (((sp & 0x00FF00) - gg) * a >> 8) & 0x00FF00;
            fk_fb[y * pitch + x] = (rb | gg) & 0xFFFFFF;
        }
}

/* with gpu.compose (the default) three buffers, as
 * gpu_dcn.c's mailbox: a frame goes into a buffer neither shown nor asked
 * for; every other frame's flip is left pending and replaced by the next one
 * (a "vblank" comes only at every second end), so the catch-up of what a
 * buffer missed (stale_*) is exercised as on the test laptop. */
static uint32_t *fk_buf2;                       /* the third buffer (not handed over by a reload) */
static int fk_req, fk_mb;
static uint32_t *fk_px(int i) { return i == 2 ? fk_buf2 : fk_buf[i]; }
static void fk_land(void)
{
    if (fk_shown == fk_req) return;
    fk_shown = fk_req;
    fk_copy(0, 0, vga_w, vga_h);
    fk_ptr();
}
static uint32_t *fk_begin(void)
{
    if (!fk_mb) return fk_buf[fk_shown ^ 1];
    int b = -1;
    for (int k = 1; k < 3 && b < 0; k++)
        if ((fk_req + k) % 3 != fk_shown) b = (fk_req + k) % 3;
    stale_flush(b);
    return fk_px(b);
}
static int fk_copy_op(uint32_t *b, int x, int y, int w, int h)
{
    for (int i = 0; i < 3; i++) if (b == fk_px(i)) stale_add(i, x, y, w, h);
    return -1;                                  /* vga.c copies it with the CPU */
}
static int fk_chk;                              /* the evidence is due: the next frame's buffer */
static uint64_t fk_chk_ms;
static void fk_check(const uint32_t *buf, int pitch, int which)
{
    const uint32_t *bb = vga_backbuf();
    int bad = 0;
    for (int y = 0; y < vga_h; y++)
        for (int x = 0; x < vga_w; x++)
            if (buf[y * pitch + x] != bb[y * vga_w + x]) bad++;
    klog(KLOG_INFO, "gpu: fakeflip: %d frames, %s buffer %d, %d pixels differ from the scene%s", fk_frames,
         fk_chk ? "presented" : "shown", which, bad, fk_mb ? " (three buffers)" : "");
    fk_chk = 0;
}
static void fk_end(uint32_t *b)
{
    fk_frames++;
    if (fk_chk)                                 /* the frame as presented: the scene has nothing newer yet */
        fk_check(b, vga_fb_pitch(), b == fk_buf[1] ? 1 : b == fk_buf2 ? 2 : 0);
    if (fk_mb) {
        fk_req = b == fk_buf[1] ? 1 : b == fk_buf2 ? 2 : 0;
        if (!(fk_frames & 1)) fk_land();
        return;
    }
    fk_shown = b == fk_buf[1];
    fk_copy(0, 0, vga_w, vga_h);
    fk_ptr();
}
static int fk_cursor(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y)
{
    if (argb == fk_img && x == fk_x && y == fk_y) return 0;
    if (fk_x >= 0) fk_copy(fk_x - fk_hx, fk_y - fk_hy, fk_w, fk_h);
    fk_img = argb; fk_w = w; fk_h = h; fk_hx = hx; fk_hy = hy; fk_x = x; fk_y = y;
    fk_ptr();
    return 0;
}
static const struct vga_driver drv_fake = { "fakeflip", fk_begin, fk_end, fk_cursor };
static const struct vga_driver drv_fake3 = { "fakeflip3", fk_begin, fk_end, fk_cursor, fk_copy_op };

/* a copy engine done by the CPU (gpu.fakeflip=1 gpu.compose_sdma=1), for QEMU: the rectangles
 * are copied only at sync, as the real engine's land only then */
#define FKB_MAX 64
static struct vga_blit_op fkb[FKB_MAX];
static int nfkb;
static int fkb_copy(const struct vga_blit_op *op)
{
    if (nfkb >= FKB_MAX) return -1;
    fkb[nfkb++] = *op;
    return 0;
}
static int fkb_sync(void)
{
    uint32_t *bb = (uint32_t *)(uintptr_t)vga_backbuf();
    for (int i = 0; i < nfkb; i++) {
        const struct vga_blit_op *o = &fkb[i];
        for (int y = 0; y < o->h; y++)
            memcpy(bb + (size_t)(o->dy + y) * (size_t)vga_w + (size_t)o->dx,
                   o->src + (size_t)(o->sy + y) * (size_t)o->spitch + (size_t)o->sx, (size_t)o->w * 4);
    }
    nfkb = 0;
    return 0;
}
static const struct vga_blitter fk_blt = { "fake-sdma", fkb_copy, fkb_sync };

/* gfxaccel's engine done by the CPU (gpu.fakeflip=1, gpu.accel=0 turns it off), for QEMU: what a
 * batch draws lands only at its wait, as the SDMA engine's does, so dv-compositor composes the other
 * rectangles meanwhile as on the test laptop.  gpu.accelfail=N: the Nth batch first draws magenta into every
 * rectangle it was given, then fails: dv-compositor must draw them all again before the frame is shown. */
static struct { struct gxa_surf d, s; int kind, dx, dy, sx, sy, w, h; uint32_t color; } fxa[GXA_OPS_MAX];
static int nfxa;
static void *fxa_pool, *fxa_scene;
static uint32_t fxa_pool_bytes, fxa_batches, fxa_failat, fxa_ops;
static uint32_t *fxa_px(const struct gxa_surf *s, uint32_t *pitch)
{
    if (s->mem == GXA_SCENE && fxa_scene) { *pitch = s->pitch; return (uint32_t *)fxa_scene; }   /* a canvas of several screens */
    if (s->mem == GXA_SCENE) { *pitch = (uint32_t)vga_w; return (uint32_t *)(uintptr_t)vga_backbuf(); }
    *pitch = s->pitch;
    return (uint32_t *)((uint8_t *)fxa_pool + s->off);
}
static int fxa_map(void *pool, uint32_t bytes) { fxa_pool = pool; fxa_pool_bytes = bytes; return 0; }
static void fxa_unmap(void) { fxa_pool = 0; }
static int fxa_map_scene(void *scene, uint32_t bytes) { (void)bytes; fxa_scene = scene; return 0; }
static void fxa_unmap_scene(void) { fxa_scene = 0; }
static int fxa_fill(const struct gxa_surf *d, int x, int y, int w, int h, uint32_t color)
{
    if (nfxa >= GXA_OPS_MAX || (d->mem == GXA_POOL && !fxa_pool)) return -1;
    fxa[nfxa].kind = GXA_FILL; fxa[nfxa].d = *d; fxa[nfxa].dx = x; fxa[nfxa].dy = y; fxa[nfxa].w = w; fxa[nfxa].h = h;
    fxa[nfxa++].color = color;
    return 0;
}
static int fxa_copy(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int h)
{
    if (nfxa >= GXA_OPS_MAX || ((d->mem == GXA_POOL || s->mem == GXA_POOL) && !fxa_pool)) return -1;
    fxa[nfxa].kind = GXA_COPY; fxa[nfxa].d = *d; fxa[nfxa].s = *s;
    fxa[nfxa].dx = dx; fxa[nfxa].dy = dy; fxa[nfxa].sx = sx; fxa[nfxa].sy = sy; fxa[nfxa].w = w; fxa[nfxa++].h = h;
    return 0;
}
static int fxa_kick(void) { return 0; }
static int fxa_wait(void)
{
    int fail = fxa_failat && ++fxa_batches == fxa_failat;
    if (!fxa_failat) fxa_batches++;
    for (int i = 0; i < nfxa; i++) {
        uint32_t dp, sp;
        uint32_t *d = fxa_px(&fxa[i].d, &dp);
        const uint32_t *s = fxa[i].kind == GXA_COPY ? fxa_px(&fxa[i].s, &sp) : 0;
        for (int y = 0; y < fxa[i].h; y++) {
            uint32_t *dr = d + (size_t)(fxa[i].dy + y) * dp + (size_t)fxa[i].dx;
            if (fail) { for (int x = 0; x < fxa[i].w; x++) dr[x] = 0x00FF00FFu; continue; }
            if (s) memcpy(dr, s + (size_t)(fxa[i].sy + y) * sp + (size_t)fxa[i].sx, (size_t)fxa[i].w * 4);
            else for (int x = 0; x < fxa[i].w; x++) dr[x] = fxa[i].color;
        }
    }
    fxa_ops += (uint32_t)nfxa;
    nfxa = 0;
    if (fail) { klog(KLOG_WARN, "gpu: fakeaccel: batch %u fails on purpose (gpu.accelfail), its rectangles drawn magenta", fxa_batches); return -1; }
    return 0;
}
static const struct gxa_engine fxa_engine = {
    "fake-sdma", GXA_CAP_FILL | GXA_CAP_COPY | GXA_CAP_ASYNC, 24u << 20, fxa_map, fxa_unmap, fxa_fill, fxa_copy, fxa_kick, fxa_wait,
    fxa_map_scene, fxa_unmap_scene, 128u << 20
};

/* the module's poller (a task would hold the module: no reload): the first call attaches the fake driver
 * (after load_state, so a reload hands it the buffers), then every 5 s the evidence: frames, and the shown
 * buffer = the scene */
static int fk_on, fk_adopted;
static uint64_t fk_next;

static int fake_poll(void *arg)
{
    (void)arg;
    if (!fk_on) {
        size_t n = (size_t)vga_fb_pitch() * (size_t)vga_h * 4;
        fk_on = 1;
        fk_fb = vga_fb();
        if (!fk_buf[0]) fk_buf[0] = kmalloc(n);
        if (!fk_buf[1]) fk_buf[1] = kmalloc(n);
        if (!fk_buf[0] || !fk_buf[1]) { klog(KLOG_WARN, "gpu: fakeflip: no memory"); fk_fb = 0; return 0; }
        memcpy(fk_buf[0], fk_fb, n);            /* buffer 0 is what is on screen (on the test laptop: the VBE
                                                 * one) */
        fk_shown = 0;
        fk_req = 0;
        fk_x = -1;
        fk_img = 0;
        fk_mb = gpu_flag("compose", 1);
        if (fk_mb && !fk_buf2) fk_buf2 = kmalloc(n);
        if (fk_mb && fk_buf2) {
            memcpy(fk_buf[1], fk_fb, n);
            memcpy(fk_buf2, fk_fb, n);
            buf_cpu[0] = fk_buf[0]; buf_cpu[1] = fk_buf[1]; buf_cpu[2] = fk_buf2;
            buf_off[0] = buf_off[1] = buf_off[2] = 0;   /* no engine here: stale_flush copies with the CPU */
            nstale[0] = nstale[1] = nstale[2] = 0;
            nbuf = 3;
        } else fk_mb = 0;
        vga_attach(fk_mb ? &drv_fake3 : &drv_fake, gpu_self);
        if (gpu_flag("compose_sdma", 0)) vga_set_blitter(&fk_blt, gpu_self);
        if (gpu_flag("accel", 1)) {
            fxa_failat = (uint32_t)gpu_flag("accelfail", 0);
            nfxa = 0;
            gxa_register(&fxa_engine, gpu_self);
        }
        klog(KLOG_INFO, "gpu: fakeflip: on (vga.c double-buffered with %s RAM buffers)%s", fk_mb ? "three (mailbox)" : "two",
             fk_adopted ? "; buffers and frame count handed over by the reload" : "");
        fk_next = clock_ms() + 5000;
        return 0;
    }
    if (!fk_fb) return 0;
    if (fk_chk && clock_ms() - fk_chk_ms > 2000) {   /* no frame since: the desktop is still, the shown one */
        if (fk_mb) fk_land();                   /* the "vblank" for a flip left pending */
        fk_chk = 0;
        fk_check(fk_px(fk_shown), vga_fb_pitch(), fk_shown);
    }
    if (clock_ms() < fk_next) return 0;
    fk_next = clock_ms() + 5000;
    fk_chk = 1;                                 /* checked at the next frame's end (the worker composes */
    fk_chk_ms = clock_ms();                     /* the scene, so not here in the middle of one) */
    return 0;
}

static void fake_stop(int handover)
{
    if (!fk_on) return;
    if (vga_blitter() == &fk_blt) vga_set_blitter(0, 0);
    gxa_unregister(&fxa_engine);
    if (vga_driver() == &drv_fake || vga_driver() == &drv_fake3) vga_set_driver(0);   /* the real framebuffer already shows the shown buffer */
    fk_on = 0;
    fk_fb = 0;
    if (!handover) {
        kmfree(fk_buf[0]);
        kmfree(fk_buf[1]);
        kmfree(fk_buf2);
        fk_buf[0] = fk_buf[1] = fk_buf2 = 0;
    }
}

/* ------------------------------------------------------------ self-test
 * selftest=gpu: waits for the stages, then measures what is on and logs
 * the evidence ("gpu: test ..." lines).  Passes on a machine without the
 * GPU (nothing to test). */
static int stages_done(void *arg) { (void)arg; return g.stages_done; }

/* drag Settings by its title bar (760x540, centred): many partly-damaged frames */
static void drag_window(void)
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

/* /usr/bin/gpudemo (user/gpudemo/gpudemo.c, built by the OS's compiler), when the disk has it: a ring-3
 * program driving both rings through the amdgpu ioctls; its lines go into the log.  0 = passed or absent. */
static int gpu_demo_run(void)
{
    void *buf = 0;
    size_t len = 0;
    if (vfs_read_all("/usr/bin/gpudemo", &buf, &len, 1u << 20) || !buf) {
        gi("test: gpudemo: not on this disk (skipped)");
        return 0;
    }
    kmfree(buf);
    char *const argv[3] = { "gpudemo", "/tmp/gpudemo.log", 0 };
    struct proc_spawn_opts o;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    o.flags = PROC_SPAWN_NO_TTY;
    int pid = proc_spawn("/usr/bin/gpudemo", argv, 0, &o), st = 0, w;
    if (pid < 0) { gi("test: gpudemo: cannot start it (%d)", pid); return 1; }
    /* this is a kernel task, not a process: proc_wait cannot block here, so poll and sleep */
    for (int ms = 0;; ms += 5) {
        w = proc_wait(pid, &st, PROC_WNOHANG);
        if (w != 0 && w != -EAGAIN && w != -EINTR) break;
        if (ms >= 20000) { gi("test: gpudemo (pid %d) still running after 20 s", pid); return 1; }
        task_sleep_ms(5);
    }
    buf = 0;
    if (vfs_read_all("/tmp/gpudemo.log", &buf, &len, 16384) == 0 && buf) {
        char *p = buf, *e = p + len;
        while (p < e) {
            char *q = p;
            while (q < e && *q != '\n') q++;
            gi("test: %.*s", (int)(q - p), p);
            p = q + 1;
        }
        kmfree(buf);
    }
    int rc = w < 0 ? w : PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : 128 + (st & 0x7F);
    gi("test: gpudemo (pid %d) exited with %d", pid, rc);
    return rc != 0;
}

static int t_gpu(void)
{
    char res[160];
    int fake = vga_driver() == &drv_fake;
    if (!gpu_ok && !fake) { gi("test: no AMD GPU, nothing to test"); return 0; }
    if (fake) {                      /* QEMU, gpu.fakeflip=1: vga.c's damage replay under a window drag */
        settings_launch("appearance");
        drag_window();
        task_sleep_ms(500);
        long bad = gpu_screen_check(-1, -1);
        gi("test: fakeflip: %d frames; the shown buffer against the scene: %ld pixels differ", fk_frames, bad);
        return bad != 0;
    }
    if (task_wait_until(stages_done, 0, 120000)) { gi("test: the stages did not finish"); return 1; }
    int fail = 0;
    gpuinfo_print(out_log);                 /* the command's output, into the log */
    if (g.flip_on || g.cursor_on || g.bl_on) {
        res[0] = 0;
        if (gpu_flip_test(res, sizeof res)) fail++;
        gi("test: display %s", res);
    }
    if (g.bl_on) {                   /* the brightness keys, through the input path */
        int b0 = gpu_backlight_get();
        input_push_key(KEY_BRIGHTNESSDOWN, 1, INPUT_SRC_TEST);
        input_push_key(KEY_BRIGHTNESSDOWN, 0, INPUT_SRC_TEST);
        int b1 = gpu_backlight_get();
        input_push_key(KEY_BRIGHTNESSUP, 1, INPUT_SRC_TEST);
        input_push_key(KEY_BRIGHTNESSUP, 0, INPUT_SRC_TEST);
        int b2 = gpu_backlight_get();
        gi("test: brightness keys: %d%% -> down %d%% -> up %d%%", b0, b1, b2);
        if (!(b1 < b0 || b0 <= 5) || b2 <= b1) fail++;
        settings_launch("appearance");          /* the Brightness slider, for the screen capture */
    }
    if (g.flip_on) drag_window();
    if (g.sdma_on) {
        res[0] = 0;
        if (gpu_sdma_test(res, sizeof res)) fail++;
        gi("test: sdma %s", res);
    }
    if (gpu_flag("gfx", 0)) {                /* asked for, so it must be on */
        res[0] = 0;
        if (gpu_gfx_test(res, sizeof res)) fail++;
        gi("test: gfx %s", res);
        if (gpu_gfx_on() && gpu_demo_run()) fail++;   /* a ring-3 program through /dev/dri */
    }
    uint32_t f0 = g.flips;
    task_sleep_ms(1000);
    gi("test: the desktop presented %u frames by page flip in the last second (%u in all)", g.flips - f0, g.flips);
    if (g.sdma_on)
        gi("test: present through the engine: %s, %u frames, %u rectangles, %u us per frame waiting for it",
           g.sdma_present ? "on" : "off", g.sdma_frames, g.sdma_rects,
           g.sdma_frames ? (unsigned)(g.sdma_us / g.sdma_frames) : 0);
    if (g.flip_on) {
        long bad = gpu_screen_check(-1, -1);
        gi("test: the buffer on screen (%p) against the composed scene: %ld pixels differ", (void *)vga_fb(), bad);
        if (bad) fail++;
        if (gpu_fail_here("present")) {      /* the fallback: a flip that fails while the desktop runs */
            g.fail_present = 1;
            drag_window();
            task_sleep_ms(500);
            const struct vga_driver *d = vga_driver();
            int px, py;
            uint8_t bt;
            input_pointer(&px, &py, &bt);           /* the CPU draws the pointer again */
            bad = gpu_screen_check(px, py);
            gi("test: fallback: display driver now %s, flips %s, the VBE framebuffer (%p) against the scene: %ld pixels differ",
               d ? d->name : "none (VBE)", g.flip_on ? "still on" : "off", (void *)vga_fb(), bad);
            if (d || g.flip_on || bad) fail++;
        }
    }
    gi("test: done, %d failure%s", fail, fail == 1 ? "" : "s");
    return fail ? 1 : 0;
}

/* ------------------------------------------------------------ /proc/amdgpu
 * what gpuinfo prints, as a file (its read runs through the module's guard;
 * the file goes with the module) */
static char *pf_buf;
static size_t pf_len, pf_cap;
static int pf_busy;

static void pf_out(const char *l)
{
    size_t n = strlen(l);
    if (pf_len + n + 1 >= pf_cap) return;
    memcpy(pf_buf + pf_len, l, n);
    pf_len += n;
    pf_buf[pf_len++] = '\n';
}

static ssize_t gpu_proc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    if (__atomic_exchange_n(&pf_busy, 1, __ATOMIC_SEQ_CST)) return -EBUSY;
    pf_cap = INFO_CAP + 8192;
    pf_len = 0;
    if (!(pf_buf = kmalloc(pf_cap))) { __atomic_store_n(&pf_busy, 0, __ATOMIC_SEQ_CST); return -ENOMEM; }
    if (fk_on) {
        char l[96];
        ksnprintf(l, sizeof l, "gpu.fakeflip=1: the fake flip driver (two RAM buffers), %d frames", fk_frames);
        pf_out(l);
    }
    gpuinfo_print(pf_out);
    size_t r = off < pf_len ? (pf_len - off < n ? pf_len - off : n) : 0;
    memcpy(buf, pf_buf + off, r);
    kmfree(pf_buf);
    pf_buf = 0;
    __atomic_store_n(&pf_busy, 0, __ATOMIC_SEQ_CST);
    return (ssize_t)r;
}
static const struct vfs_node_ops gpu_proc_ops = { .read = gpu_proc_read };

/* ------------------------------------------------------------ bring-up (the module's probe) */
static int gpu_registered;

static void gpu_register(void)
{
    if (gpu_registered) return;
    gpu_registered = 1;
    ptext_add(&gpuinfo_file, gpu_self);                   /* run through the module's guard */
    debug_selftest_register_mod("gpu", t_gpu, gpu_self);
    vfs_synth_node_mod("/proc/amdgpu", S_IFREG | 0444, 0, &gpu_proc_ops, 0, gpu_self);
}

/* amdgpu.c's init: only gpu.fakeflip=1 (QEMU, loaded with modules.load=amdgpu) does anything */
void gpu_module_init(void)
{
    fcmd_load();
    if (gpu_flag("fakedrm", 0) && !fake_start()) {      /* QEMU: /dev/dri without a Radeon */
        gpu_register();
        if (gpu_gl_offer()) gpu_drm_start();
    }
    if (!gpu_flag("fakeflip", 0)) return;
    gpu_register();
    mod_poller_add(gpu_self, fake_poll, 0);
}

/* ------------------------------------------------------------ a reload with state
 * save_state (amdgpu.c) snapshots this; the old instance's remove(handover) then
 * puts the VBE framebuffer on screen (VBE presents meanwhile) but leaves the
 * engines and rings running; the new instance's load_state takes it and its
 * probe re-attaches without touching the hardware's set-up. */
struct gpu_core_saved {
    int ok, fake;
    int flip, cursor, bl, sdma, sdma_present, drm;   /* what was on when it was saved */
    struct gpu_state g;
    char *info;
    int info_len;
    uint32_t *fk_buf[2];
    int fk_frames;
};
static struct gpu_core_saved gpu_was;        /* load_state's copy, for probe */
static int gpu_adopt;                        /* probe: take the running GPU over */

static void gpu_core_save(struct gpu_core_saved *s)
{
    s->ok = gpu_ok;
    s->fake = fk_on;
    s->flip = g.flip_on; s->cursor = g.cursor_on; s->bl = g.bl_on; s->sdma = g.sdma_on;
    s->sdma_present = g.sdma_present;
    s->g = g;
    s->info = info; s->info_len = info_len;
    s->fk_buf[0] = fk_buf[0]; s->fk_buf[1] = fk_buf[1]; s->fk_frames = fk_frames;
}

static void gpu_core_load(const struct gpu_core_saved *s)
{
    gpu_was = *s;
    if (s->ok) {
        g = s->g;
        g.chip = chip_name(g.pd->device, g.rev);  /* the old image's string went with it */
        gpu_adopt = 1;
    }
    kmfree(info);
    info = s->info; info_len = s->info_len;
    if (s->fake) {
        fk_buf[0] = s->fk_buf[0]; fk_buf[1] = s->fk_buf[1]; fk_frames = s->fk_frames;
        fk_adopted = 1;
    }
}

/* probe after load_state: the same Radeon, set up and running; re-attach to the core */
static int gpu_adopt_run(void)
{
    uint64_t t0 = clock_us();
    gpu_ok = 1;
    g.flip_on = g.cursor_on = 0;                 /* the previous instance put the VBE framebuffer back */
    g.fail_present = 0;
    g.sdma_present = 0;
    gpu_register();
    if (gpu_was.bl && g.bl_on) {
        input_add_filter_mod(bl_keys, 0, gpu_self);
        backlight_register(&gpu_bl_ops, gpu_self);
    } else g.bl_on = 0;
    if (gpu_was.flip || gpu_was.cursor) gpu_flip_start();
    g.sdma_present = gpu_was.sdma_present && g.sdma_on && g.flip_on;
    gpu_compose_sdma_start();
    gpu_accel_start();
    if (gpu_was.drm ? gpu_gfx_on() || gpu_gl_offer() : g.sdma_on && !gpu_gfx_on() && gpu_gl_offer()) gpu_drm_start();
    g.ro_done = g.stages_done = 1;
    gi("adopted the running GPU in %llu us: flip %s, cursor %s, backlight %s (%d%%), sdma %s, gfx %s, /dev/dri %s; "
       "no engine re-initialised", (unsigned long long)(clock_us() - t0), g.flip_on ? "on" : "off",
       g.cursor_on ? "on" : "off", g.bl_on ? "on" : "off", g.bl_percent,
       g.sdma_on ? (g.sdma_present ? "on (it copies the frames)" : "on") : "off", gpu_gfx_on() ? "on" : "off",
       gpu_was.drm ? "back" : "off");
    return 0;
}

/* amdgpu.c's probe: 0 = this Raven is ours, -ENODEV = not driven (VBE stays) */
int gpu_probe(const struct pci_dev *d)
{
    char v[8];
    fcmd_load();
    const char *off = opt("gpu", v, sizeof v);
    if (off && !strcmp(off, "off")) {
        klog(KLOG_INFO, "gpu: off (cmdline gpu=off), display stays on VBE");
        return -ENODEV;
    }
    if (gpu_ok) return -EBUSY;                  /* one GPU */
    if (gpu_adopt) {                            /* a reload with state (load_state) */
        gpu_adopt = 0;
        if (g.pd == d && g.mmio) return gpu_adopt_run();
        gi("the saved state is not this device's; starting it cold");
    }
    memset(&g, 0, sizeof g);
    g.pd = d;
    g.otg = g.pipe = g.edp_aux = g.edp_hpd = -1;
    gi("found %02x:%02x.%d %04x:%04x rev %02x, subsystem %04x:%04x, irq %d", d->bus, d->dev, d->fn,
       d->vendor, d->device, d->revision, d->subsys_vendor, d->subsys_id, d->irq_line);
    g.vram_bar = d->bar[0]; g.vram_bar_size = d->bar_size[0];
    g.db_bar = d->bar[2]; g.db_bar_size = d->bar_size[2];
    gi("bars: vram %llx (%llu MiB), doorbells %llx (%llu KiB), mmio %llx (%llu KiB)",
       (unsigned long long)g.vram_bar, (unsigned long long)(g.vram_bar_size >> 20),
       (unsigned long long)g.db_bar, (unsigned long long)(g.db_bar_size >> 10),
       (unsigned long long)d->bar[5], (unsigned long long)(d->bar_size[5] >> 10));
    if (d->device != 0x15dd && d->device != 0x15d8) {
        gi("1002:%04x is not a Raven APU; not driving it (display stays on VBE)", d->device);
        return -ENODEV;
    }
    pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);  /* the BIOS did at boot; a cold reload turned mastering off */
    if (gpu_fail_here("mmio") || d->bar_size[5] < 0x80000 || !(g.mmio = (volatile uint32_t *)pci_map_bar(d, 5))) {
        gi("mmio failed: BAR5 not mapped; display stays on VBE");
        return -ENODEV;
    }
    g.mmio_size = (uint32_t)d->bar_size[5];
    if (rr(RCC_DEV0_EPF0_STRAP0) == 0xFFFFFFFFu) {
        gi("mmio failed: registers read all ones; display stays on VBE");
        return -ENODEV;
    }
    gi("mmio: registers mapped (%llu KiB); the rest runs in a task of its own",
       (unsigned long long)(g.mmio_size >> 10));
    gpu_ok = 1;
    gpu_register();
    if (mod_task_spawn(gpu_self, "gpu", stages_task, 0, 0) < 0) gi("stages failed: no task (display stays on VBE)");
    return 0;
}

/* amdgpu.c's remove and exit: the display back on the VBE framebuffer (VBE
 * presents until the next instance re-attaches), /dev/dri and everything
 * registered with the core dropped.  handover (a reload with state): the
 * engines and rings keep running for the next instance; else they halt. */
void gpu_remove(int handover)
{
    if (gpu_ok) {
        gpu_accel_stop();                       /* dv-compositor draws with the CPU until the next instance */
        gpu_compose_sdma_stop();                /* the compositor copies with the CPU (a reload re-attaches it) */
        gpu_flip_stop();                        /* VBE framebuffer on screen, cursor plane off, vga_set_driver(0) */
        gpu_drm_stop();                         /* /dev/dri goes (no file is open: each holds the module) */
        if (!handover) {
            gpu_gfx_stop();
            gpu_engines_stop();
        }
        if (g.bl_on) {
            backlight_register(0, 0);
            input_remove_filter(bl_keys, 0);
        }
        gi(handover ? "removed for a reload: the display is on the VBE framebuffer, the engines keep running"
                    : "removed: the display is on the VBE framebuffer, the engines are halted");
        gpu_ok = 0;
    }
}

void gpu_module_exit(int handover)
{
    gpu_remove(handover);
    fake_stop(handover);
    gxa_exit();
    if (gfx_fake) gpu_drm_stop();
    if (gpu_registered) {
        vfs_synth_remove(gpuinfo_file.path);
        debug_selftest_unregister(t_gpu);
        vfs_synth_remove("/proc/amdgpu");
        gpu_registered = 0;
    }
    if (!handover) kmfree(info);                /* else the next instance has it */
    info = 0;
    info_len = 0;
}
