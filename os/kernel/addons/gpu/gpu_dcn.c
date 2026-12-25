/* gpu_dcn.c -- the DCN 1.0 display engine.
 *
 * Read only: which timing generator (OTG) runs, which pipe (HUBP) feeds
 * it, where it scans out from, the digital encoders, the backlight PWM.
 *
 * Stage 2, each behind its switch (gpu.h):
 *  - the panel's DPCD and EDID over the DP AUX channel (the I2C-over-AUX
 *    and native AUX sequences of Linux's dce_aux.c);
 *  - page flips: a second buffer in VRAM, 8 MiB after the VBE framebuffer
 *    (both inside the CPU's write-combining window), the pipe's primary
 *    surface address written per frame and latched by the hardware at the
 *    next vblank (SURFACE_FLIP_TYPE 0), SURFACE_FLIP_PENDING polled before
 *    the next frame draws into the other buffer: tear-free, vsync-paced;
 *  - the hardware cursor: 64x64 ARGB (not premultiplied: CURSOR_MODE 3) in
 *    four 16 KiB slots after the second buffer, HUBP cursor fetch + DPP
 *    (CNVC_CUR) blend, as in Linux's dcn10_hubp.c / dcn10_dpp.c;
 *  - the backlight: the BL_PWM duty cycle with the GRP1 lock, as in
 *    dce_panel_cntl.c.
 * Register layouts from AMD's dcn_1_0 headers (gpu_regs.h; MIT). */
#include "gpu_int.h"
#include "vga.h"
#include "clock.h"
#include "task.h"
#include "bootinfo.h"
#include "input.h"

#define HS(p) ((uint32_t)(p) * HUBP_STRIDE)
#define OS(o) ((uint32_t)(o) * OTG_STRIDE)
#define AS(a) ((uint32_t)(a) * AUX_STRIDE)

static int dom_on(int d) { return fld(rr(DOMAIN0_PG_STATUS + (uint32_t)d * DOMAIN_STRIDE), 30, 2) == 0; }
static uint32_t vpos(void) { return rr(OTG0_OTG_STATUS_POSITION + OS(g.otg)) & 0x7FFF; }
static uint32_t frame_count(void) { return rr(OTG0_OTG_STATUS_FRAME_COUNT + OS(g.otg)) & 0xFFFFFF; }

static uint64_t surf_addr(int p)
{
    return (uint64_t)(rr(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH + HS(p)) & 0xFFFF) << 32 |
           rr(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS + HS(p));
}

static uint64_t inuse_addr(int p)
{
    return (uint64_t)(rr(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE_HIGH + HS(p)) & 0xFFFF) << 32 |
           rr(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE + HS(p));
}

/* ------------------------------------------------------------ read only */
void gpu_dcn_state(void)
{
    char pw[12];
    for (int i = 0; i < 4; i++) {
        pw[2 * i] = dom_on(2 * i) ? 'H' : '-';
        pw[2 * i + 1] = dom_on(2 * i + 1) ? 'D' : '-';
    }
    pw[8] = 0;
    gi("dcn: pipe power (HUBP/DPP 0-3) %s, dmcu %08x, hub fb %x-%x offset %x, agp %x-%x base %x", pw,
       rr(DMCU_STATUS), rr(DCHUBBUB_SDPIF_FB_BASE), rr(DCHUBBUB_SDPIF_FB_TOP), rr(DCHUBBUB_SDPIF_FB_OFFSET),
       rr(DCHUBBUB_SDPIF_AGP_BOT), rr(DCHUBBUB_SDPIF_AGP_TOP), rr(DCHUBBUB_SDPIF_AGP_BASE));
    for (int o = 0; o < 4; o++) {
        uint32_t c = rr(OTG0_OTG_CONTROL + OS(o));
        if (!(c & 1)) continue;
        uint32_t ht = (rr(OTG0_OTG_H_TOTAL + OS(o)) & 0x7FFF) + 1, vt = (rr(OTG0_OTG_V_TOTAL + OS(o)) & 0x7FFF) + 1;
        uint32_t hb = rr(OTG0_OTG_H_BLANK_START_END + OS(o)), vb = rr(OTG0_OTG_V_BLANK_START_END + OS(o));
        uint32_t hsy = rr(OTG0_OTG_H_SYNC_A + OS(o)), vsy = rr(OTG0_OTG_V_SYNC_A + OS(o));
        uint32_t hbs = hb & 0x7FFF, hbe = hb >> 16 & 0x7FFF, vbs = vb & 0x7FFF, vbe = vb >> 16 & 0x7FFF;
        gi("dcn: otg%d on (control %08x): total %ux%u, active %ux%u (h blank %u..%u, v blank %u..%u), hsync %u..%u, vsync %u..%u, line %u, frame %u",
           o, c, ht, vt, hbs - hbe, vbs - vbe, hbs, hbe, vbs, vbe, hsy & 0x7FFF, hsy >> 16 & 0x7FFF,
           vsy & 0x7FFF, vsy >> 16 & 0x7FFF, rr(OTG0_OTG_STATUS_POSITION + OS(o)) & 0x7FFF,
           rr(OTG0_OTG_STATUS_FRAME_COUNT + OS(o)) & 0xFFFFFF);
        if (g.otg < 0) {
            g.otg = o;
            g.htotal = ht; g.vtotal = vt;
            g.vblank_start = vbs; g.vblank_end = vbe;
            g.live.ha = (uint16_t)(hbs - hbe); g.live.va = (uint16_t)(vbs - vbe);
            g.live.hbl = (uint16_t)(ht - g.live.ha); g.live.vbl = (uint16_t)(vt - g.live.va);
        }
    }
    for (int p = 0; p < 4; p++) {
        if (!dom_on(2 * p)) continue;               /* power-gated: leave its registers alone */
        uint32_t cntl = rr(HUBP0_DCHUBP_CNTL + HS(p)), clk = rr(HUBP0_HUBP_CLK_CNTL + HS(p));
        uint32_t cfg = rr(HUBP0_DCSURF_SURFACE_CONFIG + HS(p)), tile = rr(HUBP0_DCSURF_TILING_CONFIG + HS(p));
        uint32_t pitch = rr(HUBPREQ0_DCSURF_SURFACE_PITCH + HS(p)) & 0x3FFF;   /* in pixels */
        uint32_t vp = rr(HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION + HS(p)), vs = rr(HUBP0_DCSURF_PRI_VIEWPORT_START + HS(p));
        uint32_t vtg = cntl >> 4 & 15;
        uint64_t a = surf_addr(p);
        gi("dcn: hubp%d: %s on otg%u (cntl %08x clk %08x), format %u tiling %u, scanout %llx in use %llx, pitch %u px, viewport %ux%u+%u+%u, flip %08x surf %08x cursor %08x",
           p, cntl & 1 ? "blanked" : "showing", vtg, cntl, clk, cfg & 0x7F, tile & 0x1F, (unsigned long long)a,
           (unsigned long long)inuse_addr(p), pitch, vp & 0x3FFF, vp >> 16 & 0x3FFF, vs & 0x3FFF, vs >> 16 & 0x3FFF,
           rr(HUBPREQ0_DCSURF_FLIP_CONTROL + HS(p)), rr(HUBPREQ0_DCSURF_SURFACE_CONTROL + HS(p)),
           rr(CURSOR0_CURSOR_CONTROL + HS(p)));
        if (g.pipe < 0 && !(cntl & 1) && (clk & 1) && (int)vtg == g.otg) {
            g.pipe = p;
            g.scan_mc = a;
            g.pitch_px = pitch;
            g.surf_fmt = cfg & 0x7F;
            g.swmode = tile & 0x1F;
        }
    }
    for (int d = 0; d < 5; d++) {
        uint32_t en = rr(DIG0_DIG_BE_EN_CNTL + (uint32_t)d * DIG_STRIDE);
        if (!(en & 1)) continue;
        uint32_t fe = rr(DIG0_DIG_FE_CNTL + (uint32_t)d * DIG_STRIDE), be = rr(DIG0_DIG_BE_CNTL + (uint32_t)d * DIG_STRIDE);
        static const char *const modes[8] = { "DP", "LVDS", "DVI", "HDMI", "SDVO", "DP-MST", "mode6", "mode7" };
        gi("dcn: dig%d on: %s, front end from otg%u, back end from fe mask %02x, hpd %u (fe %08x be %08x)", d,
           modes[be >> 16 & 7], fe & 7, be >> 8 & 0x7F, be >> 28 & 7, fe, be);
    }
    uint32_t hpd = 0;
    for (int h = 0; h < 6; h++)
        if (rr(HPD0_DC_HPD_INT_STATUS + (uint32_t)h * HPD_STRIDE) & 2) hpd |= 1u << h;
    uint32_t blc = rr(BL_PWM_CNTL), blp = rr(BL_PWM_PERIOD_CNTL);
    gi("dcn: hpd sense %02x; backlight pwm %s, duty %04x of period %04x (%u bits), cntl2 %08x, lock %08x; panel power seq %08x state %08x; bios scratch 2 %08x 3 %08x 6 %08x",
       hpd, blc >> 31 ? "on" : "off", blc & 0xFFFF, blp & 0xFFFF, (blp >> 16 & 15) ? (blp >> 16 & 15) : 16,
       rr(BL_PWM_CNTL2), rr(BL_PWM_GRP1_REG_LOCK), rr(LVTMA_PWRSEQ_CNTL), rr(LVTMA_PWRSEQ_STATE),
       rr(BIOS_SCRATCH_0 + 2), rr(BIOS_SCRATCH_0 + 3), rr(BIOS_SCRATCH_0 + 6));
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    uint64_t lfb = bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_VBE) ? bi->lfb : 0;
    if (g.pipe >= 0)
        gi("dcn: live pipe %d on otg%d: scanout VRAM offset %llx, the VBE framebuffer is VRAM offset %llx (%s)",
           g.pipe, g.otg, (unsigned long long)(g.scan_mc - g.fb_mc), (unsigned long long)(lfb - g.vram_bar),
           lfb && g.scan_mc - g.fb_mc == lfb - g.vram_bar ? "the same: VBE scans out of it" : "DIFFERENT");
    else
        gi("dcn: no live pipe found (otg %d)", g.otg);
}

/* the vblank rate over half a second (from a task) */
int gpu_measure_refresh(void)
{
    if (g.otg < 0) return -1;
    uint32_t f0 = frame_count();
    uint64_t t0 = clock_us();
    task_sleep_ms(500);
    uint32_t f1 = frame_count();
    uint64_t dt = clock_us() - t0;
    if (!dt || f1 == f0) { gi("dcn: the frame counter does not move"); return -1; }
    g.refresh_mhz = (uint32_t)((uint64_t)((f1 - f0) & 0xFFFFFF) * 1000000000ull / dt);
    g.live.clk_khz = (uint32_t)((uint64_t)g.refresh_mhz * g.htotal * g.vtotal / 1000000);
    gi("dcn: vblank rate %u.%03u Hz (%u frames in %llu us), pixel clock about %u kHz", g.refresh_mhz / 1000,
       g.refresh_mhz % 1000, (f1 - f0) & 0xFFFFFF, (unsigned long long)dt, g.live.clk_khz);
    return 0;
}

/* ------------------------------------------------------------ DP AUX */
#define AUX_I2C_WRITE_MOT 0x4
#define AUX_I2C_READ_MOT  0x5
#define AUX_I2C_READ      0x1
#define AUX_NATIVE_READ   0x9

/* One AUX request; returns the bytes read (>= 0) or < 0.  *reply gets the
 * reply code (0 ACK; native 1 NACK 2 DEFER; I2C 4 NACK 8 DEFER). */
static int aux_xfer(int ch, uint32_t cmd, uint32_t addr, uint8_t *buf, int len, int wr_len, uint32_t *reply)
{
    uint32_t b = AS(ch);
    uint64_t t0;
    uint32_t arb = rr(DP_AUX0_AUX_ARB_CONTROL + b);
    if ((arb >> 2 & 3) == 2) return -EBUSY;                    /* the DMCU owns the channel */
    uint32_t c = rr(DP_AUX0_AUX_CONTROL + b);
    if (!(c & 1)) {                                            /* enable + reset, as dce_aux.c does */
        wr(DP_AUX0_AUX_CONTROL + b, c | 1 | 0x10);
        for (t0 = clock_us(); !(rr(DP_AUX0_AUX_CONTROL + b) & 0x20) && clock_us() - t0 < 100; ) { }
        wr(DP_AUX0_AUX_CONTROL + b, (c | 1) & ~0x10u);
        for (t0 = clock_us(); (rr(DP_AUX0_AUX_CONTROL + b) & 0x20) && clock_us() - t0 < 100; ) { }
    }
    wr(DP_AUX0_AUX_ARB_CONTROL + b, arb | 1u << 16);           /* AUX_SW_USE_AUX_REG_REQ */
    if ((rr(DP_AUX0_AUX_ARB_CONTROL + b) >> 2 & 3) != 1) {
        wr(DP_AUX0_AUX_ARB_CONTROL + b, (rr(DP_AUX0_AUX_ARB_CONTROL + b) & ~(1u << 16)) | 1u << 17);
        return -EBUSY;
    }
    int ret = -ETIMEDOUT;
    wr(DP_AUX0_AUX_INTERRUPT_CONTROL + b, rr(DP_AUX0_AUX_INTERRUPT_CONTROL + b) | 2);   /* AUX_SW_DONE_ACK */
    t0 = clock_us();
    while (rr(DP_AUX0_AUX_SW_STATUS + b) & 1)
        if (clock_us() - t0 > 2000) goto out;
    wr(DP_AUX0_AUX_SW_CONTROL + b, (rr(DP_AUX0_AUX_SW_CONTROL + b) & ~0x1F00F5u) |
       (uint32_t)((len || wr_len ? 4 : 3) + wr_len) << 16);          /* no start delay, the byte count */
    wr(DP_AUX0_AUX_SW_DATA + b, 1u << 31 | (cmd << 4 | (addr >> 16 & 15)) << 8);
    wr(DP_AUX0_AUX_SW_DATA + b, (addr >> 8 & 0xFF) << 8);
    wr(DP_AUX0_AUX_SW_DATA + b, (addr & 0xFF) << 8);
    if (len || wr_len) wr(DP_AUX0_AUX_SW_DATA + b, (uint32_t)((wr_len ? wr_len : len) - 1) << 8);
    for (int i = 0; i < wr_len; i++) wr(DP_AUX0_AUX_SW_DATA + b, (uint32_t)buf[i] << 8);
    wr(DP_AUX0_AUX_SW_CONTROL + b, rr(DP_AUX0_AUX_SW_CONTROL + b) | 1);                /* AUX_SW_GO */
    uint32_t st;
    t0 = clock_us();
    while (!((st = rr(DP_AUX0_AUX_SW_STATUS + b)) & 1))
        if (clock_us() - t0 > 4000) goto out;
    ret = -EIO;
    if (st & (1u << 9)) goto out;                                 /* HPD disconnected */
    if (st & (0x70u | 1u << 7 | 1u << 14 | 1u << 20 | 1u << 22 | 1u << 23)) goto out;   /* timeout, bad reply */
    int n = (int)(st >> 24 & 0x1F);
    if (!n) goto out;
    wr(DP_AUX0_AUX_SW_DATA + b, 1u << 31 | 1);                    /* index 0, read */
    *reply = (rr(DP_AUX0_AUX_SW_DATA + b) >> 8 & 0xFF) >> 4;
    ret = 0;
    if (*reply == 0)
        for (int i = 0; i < n - 1 && i < len && !wr_len; i++) { buf[i] = (uint8_t)(rr(DP_AUX0_AUX_SW_DATA + b) >> 8); ret++; }
out:
    wr(DP_AUX0_AUX_ARB_CONTROL + b, (rr(DP_AUX0_AUX_ARB_CONTROL + b) & ~(1u << 16)) | 1u << 17);
    return ret;
}

/* with retries on DEFER and timeouts */
static int aux_req(int ch, uint32_t cmd, uint32_t addr, uint8_t *buf, int len, int wr_len)
{
    for (int tries = 0; tries < 7; tries++) {
        uint32_t reply = 0xFF;
        int n = aux_xfer(ch, cmd, addr, buf, len, wr_len, &reply);
        if (n == -EBUSY) return n;
        if (n >= 0 && reply == 0) return n;
        if (n >= 0 && reply != 2 && reply != 8) return -EIO;     /* NACK */
        delay_us(500);
    }
    return -ETIMEDOUT;
}

int gpu_aux_edid(void)
{
    if (gpu_fail_here("aux")) return -1;
    int ch = g.edp_aux, first = ch >= 0 ? ch : 0, last = ch >= 0 ? ch : 3;
    for (ch = first; ch <= last; ch++) {
        uint8_t d[16];
        memset(d, 0, sizeof d);
        int n = aux_req(ch, AUX_NATIVE_READ, 0, d, 16, 0);
        if (n < 1) { gi("aux%d: no answer from a DP sink (%d)", ch, n); continue; }
        memcpy(g.dpcd, d, sizeof d);
        gi("aux%d: dpcd rev %u.%u, max link rate %02x (%u Mb/s per lane), %u lanes, downspread %02x, caps %02x %02x %02x",
           ch, d[0] >> 4, d[0] & 15, d[1], d[1] * 270, d[2] & 31, d[3], d[4], d[5], d[13]);
        uint8_t e[4];
        memset(e, 0, sizeof e);
        if (aux_req(ch, AUX_NATIVE_READ, 0x700, e, 4, 0) > 0)
            gi("aux%d: edp dpcd rev %02x, general caps %02x, backlight adjust caps %02x, feature caps %02x%s", ch, e[0], e[1],
               e[2], e[3], (e[1] & 2) && (e[2] & 3) ? " (the panel can take its brightness over AUX)" : "");
        uint8_t z = 0;
        if (aux_req(ch, AUX_I2C_WRITE_MOT, 0x50, &z, 0, 1) < 0) { gi("aux%d: the EDID's i2c address does not answer", ch); continue; }
        int got = 0;
        for (int off = 0; off < 128; off += 16) {
            n = aux_req(ch, AUX_I2C_READ_MOT, 0x50, g.edid + off, 16, 0);
            if (n != 16) break;
            got += n;
        }
        aux_req(ch, AUX_I2C_READ, 0x50, 0, 0, 0);       /* stop */
        gi("aux%d: read %d EDID bytes", ch, got);
        if (got == 128) { g.edp_aux = ch; gpu_edid_parse(); return 0; }
    }
    gi("aux failed: no EDID from the panel");
    return -1;
}

/* ------------------------------------------------------------ backlight */
static uint32_t bl_period_bits(uint32_t *masked)
{
    uint32_t p = rr(BL_PWM_PERIOD_CNTL), bits = p >> 16 & 15;
    if (!bits) bits = 16;
    *masked = (p & 0xFFFF) & ((1u << bits) - 1);
    return bits;
}

/* the duty cycle the hardware has now, in percent (rounded) */
static int bl_hw_percent(void)
{
    uint32_t m, bits = bl_period_bits(&m);
    if (!m) return -1;
    uint64_t d = (uint64_t)(rr(BL_PWM_CNTL) & 0xFFFF) << bits;
    uint64_t full = (uint64_t)m << 16;
    int p = (int)((d * 100 + full / 2) / full);
    return p > 100 ? 100 : p;
}

int gpu_backlight_get(void) { return g.bl_on ? g.bl_percent : -1; }

int gpu_backlight_set(int percent)
{
    if (!g.bl_on) return -ENODEV;
    if (percent < 1) percent = 1;              /* never fully dark: the user could not find the slider */
    if (percent > 100) percent = 100;
    uint32_t m, bits = bl_period_bits(&m);
    uint64_t duty = ((uint64_t)percent * 0x10000 / 100) * m;
    uint32_t v = (uint32_t)(duty >> bits);
    v += (uint32_t)(duty >> (bits - 1)) & 1;
    if (v > 0xFFFF) v = 0xFFFF;
    wr(BL_PWM_GRP1_REG_LOCK, rr(BL_PWM_GRP1_REG_LOCK) | 1u << 31 | 1);   /* ignore master lock, lock */
    wr(BL_PWM_CNTL, (rr(BL_PWM_CNTL) & ~0xFFFFu) | v);
    wr(BL_PWM_GRP1_REG_LOCK, rr(BL_PWM_GRP1_REG_LOCK) & ~1u);           /* unlock: takes effect */
    uint64_t t0 = clock_us();
    while ((rr(BL_PWM_GRP1_REG_LOCK) & 0x100) && clock_us() - t0 < 20000) { }
    g.bl_percent = percent;
    klog(KLOG_INFO, "gpu: backlight %d%%: duty %04x of period %04x (readback cntl %08x, pending %u)", percent, v, m,
         rr(BL_PWM_CNTL), rr(BL_PWM_GRP1_REG_LOCK) >> 8 & 1);
    return 0;
}

int gpu_bl_start(void)
{
    uint32_t c = rr(BL_PWM_CNTL), m;
    bl_period_bits(&m);
    if (gpu_fail_here("bl")) return -1;
    if (!(c >> 31) || !m) {
        gi("backlight failed: the GPU's PWM is not driving the panel (cntl %08x, period %04x)", c, m);
        return -1;
    }
    g.bl_on = 1;
    g.bl_percent = bl_hw_percent();
    gi("backlight: on: the GPU's PWM, now %d%% (duty %04x of %04x); Settings and the brightness keys set it",
       g.bl_percent, c & 0xFFFF, m);
    return 0;
}

/* ------------------------------------------------------------ cursor plane */
#define CUR_SLOTS 4
#define CUR_SZ    64
static uint64_t cur_off[CUR_SLOTS];
static const uint32_t *cur_img[CUR_SLOTS];
static int cur_slot = -1, cur_next;
static int cur_x = -1, cur_y = -1, cur_hx = -1, cur_hy = -1;
static uint32_t cs_hubp, cs_dpp;

static void cursor_off(void)
{
    wr(CURSOR0_CURSOR_CONTROL + cs_hubp, rr(CURSOR0_CURSOR_CONTROL + cs_hubp) & ~1u);
    wr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp, rr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp) & ~1u);
    g.cursor_on = 0;
}

static int cur_set(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y)
{
    if (!g.cursor_on) return -1;
    int s = -1;
    for (int i = 0; i < CUR_SLOTS; i++)
        if (cur_img[i] == argb) s = i;
    if (s < 0) {                                   /* a new image: into a slot not on screen */
        s = cur_next;
        if (s == cur_slot) s = (s + 1) % CUR_SLOTS;
        cur_next = (s + 1) % CUR_SLOTS;
        uint32_t *d = (uint32_t *)(uintptr_t)gpu_vram_cpu(cur_off[s]);
        for (int j = 0; j < CUR_SZ; j++)
            for (int i = 0; i < CUR_SZ; i++)
                d[j * CUR_SZ + i] = i < w && j < h ? argb[j * w + i] : 0;
        cur_img[s] = argb;
        __asm__ volatile ("mfence" ::: "memory");
    }
    if (s != cur_slot) {
        uint64_t a = gpu_vram_mc(cur_off[s]);
        wr(CURSOR0_CURSOR_SURFACE_ADDRESS_HIGH + cs_hubp, (uint32_t)(a >> 32));
        wr(CURSOR0_CURSOR_SURFACE_ADDRESS + cs_hubp, (uint32_t)a);
        if (cur_slot < 0) {                        /* first image: switch the plane on */
            wr(CURSOR0_CURSOR_CONTROL + cs_hubp, rr(CURSOR0_CURSOR_CONTROL + cs_hubp) | 1);
            wr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp, rr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp) | 1);
        }
        cur_slot = s;
    }
    if (hx != cur_hx || hy != cur_hy) {
        wr(CURSOR0_CURSOR_HOT_SPOT + cs_hubp, (uint32_t)hx << 16 | (uint32_t)hy);
        cur_hx = hx; cur_hy = hy;
    }
    if (x != cur_x || y != cur_y) {
        /* CURSOR_DST_X_OFFSET: where the image starts, in DCHUB reference
         * clocks (48 MHz, dce_info) per pixel clock: when to fetch it */
        uint32_t pclk = g.live.clk_khz ? g.live.clk_khz : 142000, sx = x > hx ? (uint32_t)(x - hx) : 0;
        wr(CURSOR0_CURSOR_POSITION + cs_hubp, (uint32_t)(x & 0x3FFF) << 16 | (uint32_t)(y & 0x3FFF));
        wr(CURSOR0_CURSOR_DST_OFFSET + cs_hubp, (uint32_t)((uint64_t)sx * 48000 / pclk) & 0x1FFF);
        cur_x = x; cur_y = y;
    }
    return 0;
}

static int cursor_start(uint64_t off)
{
    if (gpu_fail_here("cursor")) return -1;
    cs_hubp = HS(g.pipe);
    cs_dpp = (uint32_t)g.pipe * CNVC_STRIDE;
    for (int i = 0; i < CUR_SLOTS; i++) {
        cur_off[i] = off + (uint64_t)i * CUR_SZ * CUR_SZ * 4;
        memset((void *)(uintptr_t)gpu_vram_cpu(cur_off[i]), 0, CUR_SZ * CUR_SZ * 4);
    }
    wr(HUBPREQ0_CURSOR_SETTINS + cs_hubp, 3u << 8);                  /* CURSOR0_CHUNK_HDL_ADJUST 3 */
    wr(CURSOR0_CURSOR_SIZE + cs_hubp, (uint32_t)CUR_SZ << 16 | CUR_SZ);
    wr(CURSOR0_CURSOR_DST_OFFSET + cs_hubp, 0);
    /* 8 lines per chunk (64 wide), pitch 64, CURSOR_MODE 3: ARGB, not premultiplied */
    wr(CURSOR0_CURSOR_CONTROL + cs_hubp, 3u << 24 | 0u << 16 | 3u << 8);
    wr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp, (rr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp) & ~0x37u) | 3u << 4);
    g.cursor_on = 1;
    gi("cursor: on: pipe %d, %dx%d ARGB, %d slots at VRAM %llx, control %08x dpp %08x", g.pipe, CUR_SZ, CUR_SZ,
       CUR_SLOTS, (unsigned long long)off, rr(CURSOR0_CURSOR_CONTROL + cs_hubp), rr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp));
    return 0;
}

/* ------------------------------------------------------------ page flips
 * three buffers, "mailbox"
 * style.  A frame is drawn into a buffer that is neither on screen nor the one
 * last asked for, and its address is written at once, replacing a flip that
 * has not landed yet (the pipe latches whatever address is there at the next
 * vblank).  So the compositor never waits for a vblank: before, every frame
 * spun on CPU 0 until the previous flip had landed (up to 16.7 ms).  A buffer
 * is brought up to date from the composed scene with the rectangles it missed
 * while the other two were drawn (stale_*).  gpu.compose=0, or no room for a
 * third buffer, or the start-up check failing: two buffers as before. */
/* (the buffers and what each missed: gpu.c, before the fake driver that shares them) */
static int on_screen, flip_pending, flips_wanted;  /* on_screen: the buffer last asked for */
static uint32_t ps;                          /* the live pipe's register stride offset */
static uint32_t land_line[8], land_n;        /* where recent flips landed (OTG line) */
static uint64_t want_mc;                     /* the address last asked for */
static uint64_t seen_mc, seen_us;            /* mailbox: the address in use last time, and when it last moved */
static uint32_t mb_frames, mb_replaced;      /* mailbox frames, flips replaced before landing */

static void set_scanout(uint64_t mc)
{
    __asm__ volatile ("mfence" ::: "memory");   /* the CPU's write-combined pixels out */
    wr(HDP_MEM_COHERENCY_FLUSH_CNTL, 0);        /* and through the host data path into VRAM */
    want_mc = mc;
    wr(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH + ps, (uint32_t)(mc >> 32));
    wr(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS + ps, (uint32_t)mc);   /* latched at the next vblank */
}

/* the flip has landed when nothing is pending and the pipe scans out the
 * address asked for (Linux's hubp1_is_flip_pending) */
static int flip_landed(void)
{
    return !(rr(HUBPREQ0_DCSURF_FLIP_CONTROL + ps) >> 31) && inuse_addr(g.pipe) == want_mc;
}

static int flip_wait(void)
{
    uint64_t t0 = clock_us();
    while (!flip_landed()) {
        if (clock_us() - t0 > 60000) return -1;
        __asm__ volatile ("pause");
    }
    land_line[land_n++ & 7] = vpos();
    flip_pending = 0;
    return 0;
}

static void flip_fail(const char *why)
{
    gi("flip failed: %s; back to the VBE framebuffer", why);
    g.flip_on = 0;
    set_scanout(gpu_vram_mc(buf_off[0]));
    flip_wait();
    if (g.cursor_on) cursor_off();
}

/* mailbox: a buffer neither in use by the pipe nor asked for (-1: none, the display is stuck) */
static int mb_free_buffer(void)
{
    uint64_t use = inuse_addr(g.pipe), now = clock_us();
    if (flip_pending && flip_landed()) { land_line[land_n++ & 7] = vpos(); flip_pending = 0; }
    if (use != seen_mc || !flip_pending) { seen_mc = use; seen_us = now; }
    else if (now - seen_us > 100000) return -1;     /* asked for a flip 100 ms ago and the pipe has not moved */
    for (int k = 1; k < nbuf; k++) {
        int b = (on_screen + k) % nbuf;
        if (gpu_vram_mc(buf_off[b]) != use) return b;
    }
    return -1;
}

static uint32_t *fl_begin(void)
{
    if (!g.flip_on) return 0;
    if (g.fail_present) { g.fail_present = 0; flip_fail("deliberate failure (gpu.fail=present)"); return 0; }
    if (nbuf == 3) {
        int b = mb_free_buffer();
        if (b < 0) { flip_fail("the display did not take a flip within 100 ms"); return 0; }
        stale_flush(b);                          /* what it missed; this frame's rectangles follow */
        return buf_cpu[b];
    }
    if (flip_pending && flip_wait() < 0) { flip_fail("a flip did not land within 60 ms"); return 0; }
    return buf_cpu[on_screen ^ 1];
}

static int buf_index(const uint32_t *b)
{
    for (int i = 0; i < nbuf; i++) if (b == buf_cpu[i]) return i;
    return -1;
}

/* the compositor's rectangles through the SDMA engine (gpu_eng.c) */
static int fl_copy(uint32_t *b, int x, int y, int w, int h)
{
    int n = buf_index(b);
    if (n < 0) return -1;
    if (nbuf == 3) stale_add(n, x, y, w, h);     /* copied here (by the engine or vga.c's CPU), missed there */
    return gpu_sdma_rect(gpu_vram_mc(buf_off[n]), vga_fb_pitch(), x, y, w, h);
}

long gpu_hidden_buffer(void)
{
    if (!g.flip_on || (flip_pending && flip_wait() < 0)) return -1;
    int b = (on_screen + 1) % nbuf;
    if (nbuf == 3) nstale[b] = -1;               /* the self-test writes it: whole again before it shows */
    return (long)buf_off[b];
}

static void fl_end(uint32_t *b)
{
    int n = buf_index(b);
    if (n < 0) return;
    if (gpu_sdma_sync() < 0) {                  /* the engine failed: the CPU brings b up to date */
        const uint32_t *s = vga_backbuf();
        int pitch = vga_fb_pitch();
        for (int y = 0; y < vga_h; y++) memcpy(b + y * pitch + 0, s + y * vga_w, (size_t)vga_w * 4);
    }
    if (nbuf == 3) {
        if (flip_pending && !flip_landed()) mb_replaced++;
        mb_frames++;
        if (!flip_pending) seen_us = clock_us();     /* the 100 ms of mb_free_buffer count from here, not from the drawing's start */
    }
    set_scanout(gpu_vram_mc(buf_off[n]));
    on_screen = n;
    flip_pending = 1;
    g.flips++;
}

static const struct vga_driver drv_flip = { "radeon-dcn1", fl_begin, fl_end, cur_set, fl_copy };
static const struct vga_driver drv_cursor_only = { "radeon-dcn1-cursor", 0, 0, cur_set };   /* no frames */

/* vga.c's writes if the module crashes with the display driver attached
 * (vga_set_restore): the VBE framebuffer back on screen (with page flips the
 * second buffer may be the one showing) and the cursor plane off, so the VBE
 * framebuffer the core then presents into is what the screen shows */
static void crash_restore(int flips)
{
    volatile uint32_t *reg[4];
    uint32_t val[4];
    int n = 0;
    if (flips) {
        uint64_t mc = gpu_vram_mc(buf_off[0]);
        reg[n] = &g.mmio[HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH + ps]; val[n++] = (uint32_t)(mc >> 32);
        reg[n] = &g.mmio[HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS + ps]; val[n++] = (uint32_t)mc;
    }
    reg[n] = &g.mmio[CURSOR0_CURSOR_CONTROL + cs_hubp]; val[n++] = rr(CURSOR0_CURSOR_CONTROL + cs_hubp) & ~1u;
    reg[n] = &g.mmio[CNVC_CUR0_CURSOR0_CONTROL + cs_dpp]; val[n++] = rr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp) & ~1u;
    vga_set_restore(reg, val, n);
}

/* the third buffer and the check that the pipe takes a
 * flip that replaced one not landed yet.  Buffers 1 and 2 get the scene
 * first, so nothing on screen changes.  Any failure: two buffers. */
static void mailbox_start(uint64_t size)
{
    if (!gpu_flag("compose", 1)) { gi("compose: off (gpu.compose=0): two buffers, each frame waits for the last flip"); return; }
    if (size > BUF2_END - BUF2_OFF || (uint64_t)BUF2_END > (uint64_t)g.vram_mb << 20 ||
        (g.vram_fw_kb && BUF2_END > (uint64_t)g.vram_fw_start_kb << 10)) {
        gi("compose failed: no room for a third buffer at VRAM %x (%llu bytes); two buffers", BUF2_OFF, (unsigned long long)size);
        return;
    }
    if (gpu_fail_here("compose")) return;
    buf_off[2] = BUF2_OFF;
    buf_cpu[2] = (uint32_t *)(uintptr_t)gpu_vram_cpu(BUF2_OFF);
    const uint32_t *sc = vga_backbuf();
    int pitch = vga_fb_pitch();
    for (int b = 1; b < 3; b++)
        for (int y = 0; y < vga_h; y++) memcpy(buf_cpu[b] + y * pitch, sc + y * vga_w, (size_t)vga_w * 4);
    /* ask for 1, then at once for 2: 2 must be what lands; then 0 again */
    uint64_t t0 = clock_us();
    set_scanout(gpu_vram_mc(buf_off[1]));
    set_scanout(gpu_vram_mc(buf_off[2]));
    int ok2 = flip_wait() == 0;
    uint64_t use2 = inuse_addr(g.pipe), t1 = clock_us();
    set_scanout(gpu_vram_mc(buf_off[0]));
    int ok0 = flip_wait() == 0;
    uint64_t t2 = clock_us();
    if (!ok2 || !ok0 || use2 != gpu_vram_mc(buf_off[2])) {
        gi("compose failed: a replaced flip did not land as asked (third buffer %s in %llu us, back %s in %llu us); two buffers",
           ok2 ? "shown" : "NOT shown", (unsigned long long)(t1 - t0), ok0 ? "ok" : "NOT ok", (unsigned long long)(t2 - t1));
        if (!ok0) { set_scanout(gpu_vram_mc(buf_off[0])); flip_wait(); }
        return;
    }
    nstale[0] = nstale[1] = nstale[2] = 0;       /* all three hold the scene */
    seen_mc = gpu_vram_mc(buf_off[0]);
    seen_us = clock_us();
    nbuf = 3;
    gi("compose: on: three buffers (the third at VRAM %x), frames never wait for a vblank; a replaced flip landed in %llu us (gpu.compose=0: off)",
       BUF2_OFF, (unsigned long long)(t1 - t0));
}

int gpu_flip_start(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    flips_wanted = gpu_flag("flip", 1);
    if (g.pipe < 0 || g.otg < 0) { gi("flip failed: no live display pipe"); return -1; }
    if (bi->magic != BOOTINFO_MAGIC || !(bi->flags & BI_VBE)) { gi("flip failed: no VBE framebuffer"); return -1; }
    uint64_t lfb = bi->lfb, off0 = lfb - g.vram_bar;
    uint64_t size = (uint64_t)vga_fb_pitch() * 4 * (uint64_t)vga_h;
    uint64_t off1 = off0 + ((size + 0xFFFFF) & ~0xFFFFFull);
    uint64_t coff = off1 + ((size + 0xFFFF) & ~0xFFFFull);
    uint64_t end = coff + CUR_SLOTS * CUR_SZ * CUR_SZ * 4;
    if (lfb < g.vram_bar || off0 >= g.vram_bar_size) { gi("flip failed: the VBE framebuffer is not in the VRAM BAR"); return -1; }
    if (g.pipe >= 0 && g.scan_mc == gpu_vram_mc(off1)) {
        /* a previous instance of the module (it crashed, so no remove ran) left its second buffer on
         * screen; VBE has been presenting into the first meanwhile: show that one again first */
        gi("flip: the second buffer is on screen (left by a previous instance): the VBE framebuffer back first");
        ps = HS(g.pipe);
        set_scanout(gpu_vram_mc(off0));
        flip_wait();
        g.scan_mc = gpu_vram_mc(off0);
    }
    if (g.scan_mc != gpu_vram_mc(off0)) {
        gi("flip failed: the display does not scan out the VBE framebuffer (%llx, not %llx)",
           (unsigned long long)g.scan_mc, (unsigned long long)gpu_vram_mc(off0));
        return -1;
    }
    if (g.pitch_px != (uint32_t)vga_fb_pitch()) { gi("flip failed: pitch %u is not the VBE pitch %d", g.pitch_px, vga_fb_pitch()); return -1; }
    if (end > (uint64_t)g.vram_mb << 20 || end - off0 > 0x1000000 ||
        (g.vram_fw_kb && end > (uint64_t)g.vram_fw_start_kb << 10)) {
        gi("flip failed: no room for a second buffer (VRAM %u MiB, firmware at %u KiB, need up to %llx)", g.vram_mb,
           g.vram_fw_start_kb, (unsigned long long)end);
        return -1;
    }
    if (cursor_start(coff) < 0) {
        gi("cursor failed; %s", flips_wanted ? "no page flips either (they need the cursor plane)" : "the pointer stays drawn by the CPU");
        return -1;
    }
    if (!flips_wanted || gpu_fail_here("flip")) {
        vga_attach(&drv_cursor_only, gpu_self);
        crash_restore(0);
        return 0;
    }
    ps = HS(g.pipe);
    buf_off[0] = off0; buf_off[1] = off1;
    buf_cpu[0] = (uint32_t *)(uintptr_t)lfb;
    buf_cpu[1] = (uint32_t *)(uintptr_t)gpu_vram_cpu(off1);
    uint32_t fc = rr(HUBPREQ0_DCSURF_FLIP_CONTROL + ps), lock = rr(OTG0_OTG_MASTER_UPDATE_LOCK + OS(g.otg));
    if (fc & 3) wr(HUBPREQ0_DCSURF_FLIP_CONTROL + ps, fc & ~3u);      /* flip on vsync, no update lock */
    if (lock & 1) { gi("flip failed: the timing generator's update lock is held (%08x)", lock); return -1; }
    on_screen = 0;
    flip_pending = 0;
    nbuf = 2;
    g.flip_on = 1;
    gi("flip: on: pipe %d, buffers at VRAM %llx and %llx (MC %llx, %llx), flip control %08x -> %08x, on vblank",
       g.pipe, (unsigned long long)off0, (unsigned long long)off1, (unsigned long long)gpu_vram_mc(off0),
       (unsigned long long)gpu_vram_mc(off1), fc, rr(HUBPREQ0_DCSURF_FLIP_CONTROL + ps));
    mailbox_start(size);
    vga_attach(&drv_flip, gpu_self);
    crash_restore(1);
    return 0;
}

/* the module is going: the VBE framebuffer back on screen, the cursor plane
 * off, and vga.c told (it then presents into the VBE framebuffer) */
void gpu_flip_stop(void)
{
    const struct vga_driver *d = vga_driver();
    if (g.flip_on) {
        g.flip_on = 0;
        if (flip_pending) flip_wait();
        set_scanout(gpu_vram_mc(buf_off[0]));
        flip_wait();
    }
    if (g.cursor_on) cursor_off();
    if (d == &drv_flip || d == &drv_cursor_only) vga_set_driver(0);
}

/* ------------------------------------------------------------ evidence */
int gpu_flip_test(char *res, int cap)
{
    int fail = 0, len = 0;
    task_sleep_ms(200);                         /* let the desktop present and take the cursor plane */
    if (g.flip_on) {
        /* VBE-style: copy whole frames into the (hidden) other buffer, no waiting */
        if (flip_pending) flip_wait();
        uint32_t *hid = buf_cpu[(on_screen + 1) % nbuf];
        if (nbuf == 3) nstale[(on_screen + 1) % nbuf] = -1;
        const uint32_t *bb = vga_backbuf();
        int pitch = vga_fb_pitch();
        uint64_t t0 = clock_us();
        for (int k = 0; k < 30; k++)
            for (int y = 0; y < vga_h; y++)
                for (int x = 0; x < vga_w; x++) hid[y * pitch + x] = bb[y * vga_w + x];
        uint64_t vbe_us = clock_us() - t0;
        /* flips: whole-screen presents, each waiting for the previous flip */
        uint32_t f0 = frame_count(), n0 = g.flips;
        uint64_t a_prev = 0;
        int alt = 0, flips = 0;
        t0 = clock_us();
        for (int k = 0; k < 60; k++) {
            vga_present_rect(0, 0, vga_w, vga_h);
            if (!g.flip_on) break;
            flip_wait();
            uint64_t a = inuse_addr(g.pipe);
            if (k && a != a_prev) alt++;
            a_prev = a;
            flips++;
        }
        uint64_t fl_us = clock_us() - t0;
        uint32_t frames = (frame_count() - f0) & 0xFFFFFF;
        int in_vb = 0;
        for (int i = 0; i < 8; i++)
            if (land_line[i] >= g.vblank_start || land_line[i] < g.vblank_end) in_vb++;
        uint32_t vfps = vbe_us ? (uint32_t)(30000000ull * 10 / vbe_us) : 0;
        uint32_t ffps = fl_us ? (uint32_t)((uint64_t)flips * 10000000ull / fl_us) : 0;
        gi("flip test: %d flips in %llu us over %u vblanks: %u.%u frames/s (VBE copying: %u.%u frames/s, tearing); scanout alternated %d of %d times; flips landed at lines %u %u %u %u (vblank is %u..%u, then 0..%u): %d of 8 in vblank; driver flips %u",
           flips, (unsigned long long)fl_us, frames, ffps / 10, ffps % 10, vfps / 10, vfps % 10, alt, flips - 1,
           land_line[0], land_line[1], land_line[2], land_line[3], g.vblank_start, g.vtotal - 1, g.vblank_end,
           in_vb, g.flips - n0);
        len += ksnprintf(res + len, (size_t)(cap - len), "flips %u.%u fps vs VBE %u.%u, alternated %d/%d; ",
                         ffps / 10, ffps % 10, vfps / 10, vfps % 10, alt, flips - 1);
        if (flips < 60 || alt < flips - 2 || in_vb < 6) fail++;
    }
    if (g.cursor_on && len < cap) {
        /* move the real pointer (input path -> wm -> vga_hw_cursor -> the
         * plane) and read the plane's registers back */
        static const int pts[4][2] = { { 10, 10 }, { 960, 540 }, { 1900, 1060 }, { 300, 700 } };
        int ok = 0, px, py;
        uint8_t bt;
        input_pointer(&px, &py, &bt);
        for (int i = 0; i < 4; i++) {
            int x, y;
            input_push_mouse_abs(pts[i][0], pts[i][1], 0, bt, INPUT_SRC_TEST);
            task_sleep_ms(60);                      /* the desktop loop moves the pointer */
            input_pointer(&x, &y, &bt);
            uint32_t pos = rr(CURSOR0_CURSOR_POSITION + cs_hubp);
            if ((int)(pos >> 16 & 0x3FFF) == x && (int)(pos & 0x3FFF) == y && cur_slot >= 0) ok++;
            gi("cursor test: pointer at %d,%d: position register %08x, hot spot %08x, dst offset %u, control %08x, dpp %08x, image at %08x",
               x, y, pos, rr(CURSOR0_CURSOR_HOT_SPOT + cs_hubp), rr(CURSOR0_CURSOR_DST_OFFSET + cs_hubp),
               rr(CURSOR0_CURSOR_CONTROL + cs_hubp), rr(CNVC_CUR0_CURSOR0_CONTROL + cs_dpp),
               rr(CURSOR0_CURSOR_SURFACE_ADDRESS + cs_hubp));
        }
        input_push_mouse_abs(px, py, 0, bt, INPUT_SRC_TEST);
        len += ksnprintf(res + len, (size_t)(cap - len), "cursor %d/4 positions read back; ", ok);
        if (ok < 4) fail++;
    }
    if (g.bl_on && len < cap) {
        int was = gpu_backlight_get(), ok = 0;
        static const int lv[4] = { 40, 70, 100, 0 };
        for (int i = 0; i < 4; i++) {
            int want = lv[i] ? lv[i] : was;
            gpu_backlight_set(want);
            int got = bl_hw_percent();
            if (got >= want - 1 && got <= want + 1) ok++;
            gi("backlight test: set %d%%, read back %d%% (BL_PWM_CNTL %08x)", want, got, rr(BL_PWM_CNTL));
            task_sleep_ms(400);
        }
        len += ksnprintf(res + len, (size_t)(cap - len), "backlight %d/4 levels read back", ok);
        if (ok < 4) fail++;
    }
    return fail;
}

/* the buffer on screen against the composed scene: the pixels that differ
 * (0 = what the panel shows is exactly what the compositor drew) */
long gpu_screen_check(int px, int py)
{
    if (flip_pending && flip_wait() < 0) return -1;
    const uint32_t *fb = vga_fb(), *bb = vga_backbuf();
    int pitch = vga_fb_pitch();
    long bad = 0;
    for (int y = 0; y < vga_h; y++)
        for (int x = 0; x < vga_w; x++)
            if ((fb[y * pitch + x] ^ bb[y * vga_w + x]) & 0xFFFFFF
                && (px < 0 || x < px - 64 || x >= px + 64 || y < py - 64 || y >= py + 64)) bad++;
    return bad;
}

/* ------------------------------------------------------------ gpuinfo */
void gpu_dcn_live(void (*out)(const char *line))
{
    char l[200];
    if (g.otg >= 0) {
        ksnprintf(l, sizeof l, "otg%d: line %u, frame %u, status %08x, vblank rate %u.%03u Hz", g.otg, vpos(),
                  frame_count(), rr(OTG0_OTG_STATUS + OS(g.otg)), g.refresh_mhz / 1000, g.refresh_mhz % 1000);
        out(l);
    }
    if (g.pipe >= 0) {
        ksnprintf(l, sizeof l, "hubp%d: scanout %llx, in use %llx, flip control %08x, flips %u (%s)", g.pipe,
                  (unsigned long long)surf_addr(g.pipe), (unsigned long long)inuse_addr(g.pipe),
                  rr(HUBPREQ0_DCSURF_FLIP_CONTROL + HS(g.pipe)), g.flips, g.flip_on ? "page flips on" : "VBE copying");
        out(l);
        if (g.flip_on) {
            ksnprintf(l, sizeof l, "compose: %d buffers%s, %u mailbox frames, %u flips replaced before a vblank, %u catch-up rectangles",
                      nbuf, nbuf == 3 ? " (frames never wait for a vblank)" : " (each frame waits for the last flip)",
                      mb_frames, mb_replaced, mb_catchup);
            out(l);
        }
        ksnprintf(l, sizeof l, "cursor: %s, control %08x, position %08x, hot spot %08x", g.cursor_on ? "hardware plane" : "drawn by the CPU",
                  rr(CURSOR0_CURSOR_CONTROL + HS(g.pipe)), rr(CURSOR0_CURSOR_POSITION + HS(g.pipe)),
                  rr(CURSOR0_CURSOR_HOT_SPOT + HS(g.pipe)));
        out(l);
    }
    ksnprintf(l, sizeof l, "backlight: %s, %d%% (hardware duty %d%%), BL_PWM_CNTL %08x period %08x",
              g.bl_on ? "driver" : "firmware", gpu_backlight_get(), bl_hw_percent(), rr(BL_PWM_CNTL), rr(BL_PWM_PERIOD_CNTL));
    out(l);
    ksnprintf(l, sizeof l, "sdma0: %s, status %08x, rptr %08x wptr %08x", g.sdma_on ? "running" : "off",
              rr(SDMA0_STATUS_REG), rr(SDMA0_GFX_RB_RPTR), rr(SDMA0_GFX_RB_WPTR));
    out(l);
}
