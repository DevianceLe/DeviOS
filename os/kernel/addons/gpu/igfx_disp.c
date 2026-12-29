/* igfx_disp.c -- the Gen9 display engine: what the firmware left on, the monitor's
 * EDID (GMBUS for HDMI/DVI, I2C over DP AUX for DisplayPort), page flips between two buffers in
 * step with the monitor, the cursor plane.  Behind the core's present hook (vga.h, struct
 * vga_driver), as gpu_dcn.c does for the Radeon.  Register numbers from Linux's i915 (MIT, Intel;
 * see igfx.h).  Part of intelgfx.c's unit.
 *
 * No mode is set: the plane keeps the firmware's mode, format and pitch, and only its surface
 * address changes (PLANE_SURF is double-buffered: written any time, taken at the next vblank,
 * PLANE_SURFLIVE says what is scanned out).  The monitor's own mode from its EDID is compared
 * with the firmware's and logged; a different one is not set (the core sizes its buffers for
 * 1920x1080 at most, vga.h). */

static const char *const port_name = "ABCDE";
static const char *ddi_mode_name(int m)
{
    static const char *const n[8] = { "HDMI", "DVI", "DP", "DP-MST", "FDI", "?", "?", "?" };
    return n[m & 7];
}

/* ------------------------------------------------------------ what the firmware left on */
static int disp_readout(void)
{
    for (int p = 0; p < 3 && g.pipe < 0; p++)
        if ((rd(PIPECONF(p)) & (1u << 31)) && (rd(PLANE_CTL(p)) & PLANE_CTL_ENABLE)) g.pipe = p;
    if (g.pipe < 0) {
        uint32_t e = rd(TRANS_DDI_FUNC_CTL(3));
        if ((e & DDI_FUNC_ENABLE) && (rd(PIPECONF(3)) & (1u << 31))) {
            int sel = (int)((e >> 12) & 7);
            g.pipe = sel == 5 ? 1 : sel == 6 ? 2 : 0;
            if (!(rd(PLANE_CTL(g.pipe)) & PLANE_CTL_ENABLE)) g.pipe = -1;
        }
    }
    if (g.pipe < 0 || ig_fail_here("readout")) { ii("display failed: no pipe with its plane on"); return -1; }
    int p = g.pipe;
    uint32_t e = rd(TRANS_DDI_FUNC_CTL(3));
    int sel = (int)((e >> 12) & 7);
    g.trans = (e & DDI_FUNC_ENABLE) && ((sel == 5 && p == 1) || (sel == 6 && p == 2) || ((sel == 0 || sel == 4) && p == 0)) ? 3 : p;
    g.ddi = rd(TRANS_DDI_FUNC_CTL(g.trans));
    g.port = (int)((g.ddi >> 28) & 7);
    g.ddi_mode = (int)((g.ddi >> 24) & 7);
    g.plane_ctl = rd(PLANE_CTL(p));
    uint32_t surf = rd(PLANE_SURF(p)), size = rd(PLANE_SIZE(p)), src = rd(PIPESRC(p));
    g.surf_lo = surf & 0xFF7u;                 /* low flags kept, async flip (bit 3) off */
    g.surf0 = surf & 0xFFFFF000u;
    g.stride_b = (rd(PLANE_STRIDE(p)) & 0x3FF) * 64;
    g.pw = (size & 0x1FFF) + 1;
    g.ph = ((size >> 16) & 0x1FFF) + 1;
    uint32_t ht = rd(HTOTAL(g.trans)), vt = rd(VTOTAL(g.trans));
    g.hact = (ht & 0x1FFF) + 1; g.htot = ((ht >> 16) & 0x1FFF) + 1;
    g.vact = (vt & 0x1FFF) + 1; g.vtot = ((vt >> 16) & 0x1FFF) + 1;
    /* the refresh rate, counted: frames in 250 ms */
    uint32_t f0 = rd(PIPE_FRMCOUNT(p));
    uint64_t t0 = clock_us();
    task_sleep_ms(250);
    uint32_t f1 = rd(PIPE_FRMCOUNT(p));
    uint64_t t1 = clock_us();
    g.refresh_mhz = t1 > t0 ? (uint32_t)((uint64_t)(f1 - f0) * 1000000000ull / (t1 - t0)) : 0;
    ii("display: pipe %c, transcoder %s, port %c %s (DDI %08x), timing %ux%u of %ux%u, %u.%03u Hz counted",
       'A' + p, g.trans == 3 ? "EDP" : (g.trans == 0 ? "A" : g.trans == 1 ? "B" : "C"), port_name[g.port & 7],
       ddi_mode_name(g.ddi_mode), g.ddi, g.hact, g.vact, g.htot, g.vtot, g.refresh_mhz / 1000, g.refresh_mhz % 1000);
    ii("plane: control %08x, surface GGTT %08x, %ux%u, stride %u bytes, pipe source %ux%u, offset %08x, DDB %08x",
       g.plane_ctl, g.surf0, g.pw, g.ph, g.stride_b, ((src >> 16) & 0x1FFF) + 1, (src & 0x1FFF) + 1, rd(PLANE_OFFSET(p)),
       rd(PLANE_BUF_CFG(p)));
    return 0;
}

/* ------------------------------------------------------------ EDID over GMBUS (HDMI, DVI) */
static int gmbus_pin(int port)
{
    if (g.pch_cnp) return port == 1 ? 1 : port == 2 ? 2 : port == 3 ? 4 : -1;   /* CNP: B 1, C 2, D 4 */
    return port == 1 ? 5 : port == 2 ? 4 : port == 3 ? 6 : -1;                    /* SPT/KBP: B 5, C 4, D 6 */
}

static int gmbus_wait(uint32_t bits, uint32_t *st)
{
    uint64_t t0 = clock_us();
    for (;;) {
        uint32_t s = rd(GMBUS2);
        if (s & GMBUS_SATOER) { *st = s; return -EIO; }
        if (s & bits) { *st = s; return 0; }
        if (clock_us() - t0 > 50000) { *st = s; return -ETIMEDOUT; }
        delay_us(10);
    }
}

static int gmbus_read(int pin, uint8_t addr, uint8_t index, uint8_t *buf, int len)
{
    uint32_t st = 0;
    int r = 0;
    wr(GMBUS0, (uint32_t)pin);                 /* 100 kHz */
    wr(GMBUS1, GMBUS_SW_CLR_INT);
    wr(GMBUS1, 0);
    wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_INDEX | GMBUS_CYCLE_WAIT | ((uint32_t)len << 16) | ((uint32_t)index << 8) |
               ((uint32_t)addr << 1) | 1u);
    for (int i = 0; i < len && !r; i += 4) {
        r = gmbus_wait(GMBUS_HW_RDY, &st);
        if (r) break;
        uint32_t v = rd(GMBUS3);
        for (int k = 0; k < 4 && i + k < len; k++) buf[i + k] = (uint8_t)(v >> (8 * k));
    }
    if (!r) r = gmbus_wait(GMBUS_HW_WAIT, &st);
    wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_STOP);
    uint64_t t0 = clock_us();
    while ((rd(GMBUS2) & GMBUS_ACTIVE) && clock_us() - t0 < 20000) delay_us(10);
    if (r) { wr(GMBUS1, GMBUS_SW_CLR_INT); wr(GMBUS1, 0); }
    wr(GMBUS0, 0);
    if (r) ii("edid: GMBUS pin %d: %s (status %08x)", pin, r == -EIO ? "no answer (NAK)" : "timed out", st);
    return r;
}

/* ------------------------------------------------------------ DP AUX */
static int aux_xfer(int ch, const uint8_t *tx, int ntx, uint8_t *rx, int cap)
{
    uint32_t ctl = DP_AUX_CTL(ch);
    uint64_t t0 = clock_us();
    while (rd(ctl) & AUX_SEND_BUSY) {
        if (clock_us() - t0 > 10000) return -EBUSY;
        delay_us(10);
    }
    for (int i = 0; i < ntx; i += 4) {
        uint32_t v = 0;
        for (int k = 0; k < 4; k++) v |= (uint32_t)(i + k < ntx ? tx[i + k] : 0) << (24 - 8 * k);
        wr(DP_AUX_DATA(ch, i / 4), v);
    }
    wr(ctl, AUX_SEND_BUSY | AUX_DONE | AUX_TIMEOUT_ERR | AUX_TIMEOUT_MAX | AUX_RECEIVE_ERR | AUX_SIZE(ntx) |
            AUX_FW_SYNC(18) | AUX_SYNC(32));
    t0 = clock_us();
    uint32_t s;
    while ((s = rd(ctl)) & AUX_SEND_BUSY) {
        if (clock_us() - t0 > 10000) return -ETIMEDOUT;
        delay_us(5);
    }
    wr(ctl, s | AUX_DONE | AUX_TIMEOUT_ERR | AUX_RECEIVE_ERR);   /* write 1 to clear */
    if (s & AUX_TIMEOUT_ERR) return -ETIMEDOUT;
    if (s & AUX_RECEIVE_ERR) return -EIO;
    int n = (int)((s >> 20) & 0x1F);
    if (n > 20) n = 20;
    for (int i = 0; i < n; i++) {
        uint32_t v = rd(DP_AUX_DATA(ch, i / 4));
        if (i < cap) rx[i] = (uint8_t)(v >> (24 - 8 * (i & 3)));
    }
    return n;
}

/* one AUX request with the sink's DEFERs retried; the reply's data (after its status byte) */
static int aux_req(int ch, const uint8_t *tx, int ntx, uint8_t *data, int cap)
{
    uint8_t rx[20];
    for (int tries = 0; tries < 16; tries++) {
        int n = aux_xfer(ch, tx, ntx, rx, sizeof rx);
        if (n < 0) { if (n == -ETIMEDOUT || n == -EIO) continue; return n; }
        if (n < 1) continue;
        int native = (rx[0] >> 4) & 3, i2c = (rx[0] >> 6) & 3;
        if (native == 2 || i2c == 2) { delay_us(500); continue; }   /* DEFER */
        if (native == 1 || i2c == 1) return -EIO;                    /* NACK */
        int m = n - 1 < cap ? n - 1 : cap;
        for (int i = 0; i < m; i++) data[i] = rx[1 + i];
        return m;
    }
    return -ETIMEDOUT;
}

static int aux_edid(int ch, uint8_t *buf)
{
    uint8_t tx[5] = { 0x40, 0x00, 0x50, 0x00, 0x00 };           /* I2C write (MOT) to 0x50: offset 0 */
    uint8_t d[16];
    int got = 0, r = aux_req(ch, tx, 5, d, 0);
    if (r < 0) return r;
    while (got < 128) {
        uint8_t rq[4] = { 0x50, 0x00, 0x50, 15 };                /* I2C read (MOT) of 16 bytes */
        r = aux_req(ch, rq, 4, d, 16);
        if (r < 0) return r;
        if (r == 0) continue;
        for (int i = 0; i < r && got < 128; i++) buf[got++] = d[i];
    }
    uint8_t stop[3] = { 0x10, 0x00, 0x50 };                      /* address-only read, no MOT: stop */
    aux_req(ch, stop, 3, d, 0);
    return 0;
}

static void aux_dpcd(int ch)
{
    uint8_t rq[4] = { 0x90, 0x00, 0x00, 3 }, d[4];               /* native read of DPCD 0..3 */
    if (aux_req(ch, rq, 4, d, 4) >= 3) {
        g.dpcd_rev = d[0]; g.dpcd_rate = d[1]; g.dpcd_lanes = d[2] & 0x1F;
        ii("dp: DPCD %u.%u, link rate %u.%02u Gb/s per lane, %d lanes", d[0] >> 4, d[0] & 15,
           (unsigned)(d[1] * 27 / 100), (unsigned)(d[1] * 27 % 100), g.dpcd_lanes);
    } else ii("dp: no DPCD answer on AUX %c", port_name[ch & 7]);
}

/* ------------------------------------------------------------ the EDID itself */
static int edid_valid(const uint8_t *e)
{
    static const uint8_t hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + e[i]);
    return !memcmp(e, hdr, 8) && sum == 0;
}

static void edid_parse(void)
{
    const uint8_t *e = g.edid;
    char mfg[4];
    uint16_t m = (uint16_t)(e[8] << 8 | e[9]);
    mfg[0] = (char)('@' + ((m >> 10) & 31)); mfg[1] = (char)('@' + ((m >> 5) & 31)); mfg[2] = (char)('@' + (m & 31)); mfg[3] = 0;
    g.edid_name[0] = 0;
    for (int k = 0; k < 4; k++) {                               /* the monitor's name (never its serial, tag 0xFF) */
        const uint8_t *dsc = e + 54 + 18 * k;
        if (dsc[0] || dsc[1] || dsc[3] != 0xFC) continue;
        int n = 0;
        for (int i = 5; i < 18 && dsc[i] != 0x0A && n < 13; i++) g.edid_name[n++] = dsc[i] >= 0x20 && dsc[i] < 0x7F ? (char)dsc[i] : '?';
        g.edid_name[n] = 0;
    }
    const uint8_t *t = e + 54;                                  /* the first detailed timing: the preferred mode */
    uint32_t clk = (uint32_t)(t[0] | t[1] << 8) * 10;           /* kHz */
    uint32_t ha = t[2] | (uint32_t)(t[4] & 0xF0) << 4, hb = t[3] | (uint32_t)(t[4] & 0x0F) << 8;
    uint32_t va = t[5] | (uint32_t)(t[7] & 0xF0) << 4, vb = t[6] | (uint32_t)(t[7] & 0x0F) << 8;
    g.pref_w = (int)ha; g.pref_h = (int)va; g.pref_khz = clk;
    g.pref_mhz = clk && ha + hb && va + vb ? (int)((uint64_t)clk * 1000000ull / ((uint64_t)(ha + hb) * (va + vb))) : 0;
    ii("edid: %s %04x \"%s\", EDID %u.%u, %ux%u cm, %d extension%s; preferred %dx%d at %d.%03d Hz (%u kHz pixel clock, total %ux%u)",
       mfg, (unsigned)(e[10] | e[11] << 8), g.edid_name, e[18], e[19], e[21], e[22], e[126], e[126] == 1 ? "" : "s",
       g.pref_w, g.pref_h, g.pref_mhz / 1000, g.pref_mhz % 1000, clk, ha + hb, va + vb);
    if ((uint32_t)g.pref_w == g.hact && (uint32_t)g.pref_h == g.vact && ha + hb == g.htot && va + vb == g.vtot)
        ii("mode: the monitor's own mode %dx%d is the one on screen (the firmware set it from the same EDID)", g.pref_w, g.pref_h);
    else
        ii("mode: the monitor prefers %dx%d (total %ux%u), the firmware set %ux%u (total %ux%u); kept: no mode change in this driver%s",
           g.pref_w, g.pref_h, ha + hb, va + vb, g.hact, g.vact, g.htot, g.vtot,
           g.pref_w > VGA_MAX_W || g.pref_h > VGA_MAX_H ? " (and the core's buffers stop at 1920x1080)" : "");
}

static void disp_edid(void)
{
    int r = -ENODEV;
    if (ig_fail_here("edid")) return;
    if (g.ddi_mode == 2 || g.ddi_mode == 3) {
        aux_dpcd(g.port);
        r = aux_edid(g.port, g.edid);
        if (r) ii("edid: I2C over AUX %c failed (%d)", port_name[g.port & 7], r);
    } else if (g.ddi_mode <= 1) {
        int pin = gmbus_pin(g.port);
        if (pin < 0) ii("edid: no GMBUS pin for port %c", port_name[g.port & 7]);
        else r = gmbus_read(pin, 0x50, 0, g.edid, 128);
    }
    if (r) return;
    if (!edid_valid(g.edid)) { ii("edid: read, but its header or checksum is wrong"); return; }
    g.edid_ok = 1;
    edid_parse();
}

/* ------------------------------------------------------------ cursor plane
 * Only when the firmware gave the cursor plane room in the display buffer (DDB) and a level-0
 * watermark: this driver computes neither, so it never steals blocks from the main plane. */
static int cursor_start(void)
{
    int p = g.pipe;
    uint32_t cfg = rd(CUR_BUF_CFG(p)), wm = rd(CUR_WM0(p));
    uint32_t st = cfg & 0xFFF, en = (cfg >> 16) & 0xFFF;
    g.cur_blocks = cfg && en >= st ? en - st + 1 : 0;
    if (!ig_flag("cursor", 1)) { ii("cursor: off (intel.cursor=0); the pointer stays drawn by the CPU"); return -1; }
    if (g.cur_blocks < 4 || !(wm & WM_EN)) {
        ii("cursor: the firmware left the cursor plane no display buffer (blocks %u, watermark %08x); the pointer stays drawn by the CPU",
           g.cur_blocks, wm);
        return -1;
    }
    if (ig_fail_here("cursor")) return -1;
    g.cur_cpu = (uint32_t *)(g.misc_cpu + IG_MISC_CURSOR);
    for (int i = 0; i < CUR_SZ * CUR_SZ; i++) g.cur_cpu[i] = 0;
    g.cur_img = 0;
    wr(CURPOS(p), 0);
    wr(CURCNTR(p), CUR_MODE_64_ARGB);
    wr(CURBASE(p), g.misc_gtt + IG_MISC_CURSOR);
    g.cursor_on = 1;
    ii("cursor: on: 64x64 ARGB at GGTT %08x, %u display-buffer blocks, watermark %08x", g.misc_gtt + IG_MISC_CURSOR, g.cur_blocks, wm);
    return 0;
}

static void cursor_off(void)
{
    if (!g.cursor_on) return;
    g.cursor_on = 0;
    wr(CURCNTR(g.pipe), 0);
    wr(CURBASE(g.pipe), g.misc_gtt + IG_MISC_CURSOR);
}

static int cur_set(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y)
{
    if (!g.cursor_on || w > CUR_SZ || h > CUR_SZ || w <= 0 || h <= 0) return -1;
    int p = g.pipe;
    if (argb != g.cur_img || w != g.cur_w || h != g.cur_h) {
        for (int j = 0; j < CUR_SZ; j++)
            for (int i = 0; i < CUR_SZ; i++) {
                uint32_t c = i < w && j < h ? argb[j * w + i] : 0, a = c >> 24;
                /* premultiplied, as the plane blends */
                uint32_t r = ((c >> 16) & 255) * a / 255, gg = ((c >> 8) & 255) * a / 255, b = (c & 255) * a / 255;
                g.cur_cpu[j * CUR_SZ + i] = a << 24 | r << 16 | gg << 8 | b;
            }
        g.cur_img = argb; g.cur_w = w; g.cur_h = h;
        __asm__ volatile ("mfence" ::: "memory");
    }
    int px = x - hx, py = y - hy;
    uint32_t pos = (py < 0 ? (1u << 31) | ((uint32_t)(-py) & 0x7FFF) << 16 : ((uint32_t)py & 0x7FFF) << 16) |
                   (px < 0 ? (1u << 15) | ((uint32_t)(-px) & 0x7FFF) : (uint32_t)px & 0x7FFF);
    wr(CURPOS(p), pos);
    wr(CURBASE(p), g.misc_gtt + IG_MISC_CURSOR);   /* arms the update */
    return 0;
}

/* ------------------------------------------------------------ page flips */
static void set_surf(uint32_t gtt)
{
    __asm__ volatile ("mfence" ::: "memory");      /* the CPU's write-combined pixels out first */
    g.want = gtt;
    wr(PLANE_SURF(g.pipe), gtt | g.surf_lo);
}

static int flip_landed(void) { return (rd(PLANE_SURFLIVE(g.pipe)) & 0xFFFFF000u) == g.want; }

static int flip_wait(void)
{
    uint64_t t0 = clock_us();
    while (!flip_landed()) {
        if (clock_us() - t0 > 60000) return -1;
        __asm__ volatile ("pause");
    }
    g.land_line[g.land_n++ & 7] = rd(PIPEDSL(g.pipe)) & 0x1FFF;
    g.flip_pending = 0;
    return 0;
}

static void flip_fail(const char *why)
{
    ii("flip failed: %s; back to the firmware's framebuffer", why);
    g.flip_on = 0;
    set_surf(g.buf_gtt[0]);
    flip_wait();
    cursor_off();
}

static int blt_copy(uint32_t dst_gtt, int x, int y, int w, int h);
static int blt_sync(void);

static int buf_index(const uint32_t *b) { return b == g.buf_cpu[0] ? 0 : b == g.buf_cpu[1] ? 1 : -1; }

static uint32_t *fl_begin(void)
{
    if (!g.flip_on) return 0;
    if (g.fail_present) { g.fail_present = 0; flip_fail("deliberate failure (intel.fail=present)"); return 0; }
    if (g.flip_pending && flip_wait() < 0) { flip_fail("a flip did not land within 60 ms"); return 0; }
    return g.buf_cpu[g.on_screen ^ 1];
}

static int fl_copy(uint32_t *b, int x, int y, int w, int h)
{
    int n = buf_index(b);
    if (n < 0 || !g.blt_on) return -1;
    return blt_copy(g.buf_gtt[n], x, y, w, h);
}

static void fl_end(uint32_t *b)
{
    int n = buf_index(b);
    if (n < 0) return;
    if (g.blt_queued && blt_sync() < 0) {        /* the engine failed: the CPU brings b up to date */
        const uint32_t *s = vga_backbuf();
        int pitch = vga_fb_pitch();
        for (int y = 0; y < vga_h; y++) memcpy(b + y * pitch, s + y * vga_w, (size_t)vga_w * 4);
    }
    set_surf(g.buf_gtt[n]);
    g.on_screen = n;
    g.flip_pending = 1;
    g.flips++;
}

static const struct vga_driver drv_flip = { "intel-gen9", fl_begin, fl_end, cur_set, fl_copy };

/* what vga.c writes if the add-on crashes with the driver attached: buffer 0 (the firmware's
 * framebuffer, which the core then presents into) on screen, the cursor plane off */
static void crash_restore(void)
{
    static uint32_t val[3];
    volatile uint32_t *reg[3];
    int n = 0;
    if (ig_fake) return;                         /* the stand-in's registers are RAM: nothing to restore */
    reg[n] = &g.mmio[PLANE_SURF(g.pipe) >> 2]; val[n++] = g.buf_gtt[0] | g.surf_lo;
    if (g.cursor_on) {
        reg[n] = &g.mmio[CURCNTR(g.pipe) >> 2]; val[n++] = 0;
        reg[n] = &g.mmio[CURBASE(g.pipe) >> 2]; val[n++] = g.misc_gtt + IG_MISC_CURSOR;
    }
    vga_set_restore(reg, val, n);
}

static int flip_start(void)
{
    int p = g.pipe, pitch = vga_fb_pitch();
    uint32_t size = (uint32_t)pitch * 4u * (uint32_t)vga_h;
    if ((g.plane_ctl & PLANE_CTL_FORMAT_MASK) != PLANE_CTL_XRGB8888 || (g.plane_ctl & PLANE_CTL_TILED_MASK) ||
        (g.plane_ctl & PLANE_CTL_ROTATE_MASK)) {
        ii("flip failed: the plane is not linear XRGB8888 unrotated (control %08x)", g.plane_ctl);
        return -1;
    }
    if (g.lfb != g.ap_base + g.surf0 || rd(PLANE_OFFSET(p))) {
        ii("flip failed: the plane scans out GGTT %08x, not the core's framebuffer (aperture offset %llx)", g.surf0,
           (unsigned long long)(g.lfb - g.ap_base));
        return -1;
    }
    if (g.stride_b != (uint32_t)pitch * 4 || g.pw != (uint32_t)vga_w || g.ph != (uint32_t)vga_h) {
        ii("flip failed: the plane is %ux%u with stride %u, the core's screen %dx%d with pitch %d", g.pw, g.ph, g.stride_b,
           vga_w, vga_h, pitch * 4);
        return -1;
    }
    if ((rd(PLANE_SURFLIVE(p)) & 0xFFFFF000u) != g.surf0) {
        ii("flip failed: the plane shows %08x, not the firmware's framebuffer %08x", rd(PLANE_SURFLIVE(p)), g.surf0);
        return -1;
    }
    /* where the firmware's framebuffer lives (its PTEs) */
    uint64_t ph0 = pte_phys(gtt_get(g.surf0 >> 12));
    int contig = 1;
    for (uint32_t i = 1; i < (size + 4095) >> 12 && contig; i++)
        if (pte_phys(gtt_get((g.surf0 >> 12) + i)) != ph0 + ((uint64_t)i << 12)) contig = 0;
    if (g.dsm_size && ph0 >= g.dsm_base && ph0 < g.dsm_base + g.dsm_size) {
        fb_st_lo = ph0 - g.dsm_base;
        fb_st_hi = fb_st_lo + size;
    }
    st_next = 0;
    ii("ggtt: the firmware's framebuffer: GGTT %08x -> %s +%llx, %u pages%s", g.surf0,
       fb_st_hi ? "stolen" : "memory", (unsigned long long)(fb_st_hi ? fb_st_lo : ph0), (size + 4095) >> 12,
       contig ? ", contiguous" : ", NOT contiguous");
    /* the second buffer and the misc pages right after it, inside the core's write-combined window */
    uint64_t lfb2m = g.lfb & ~0x1FFFFFull;
    g.wc_end = lfb2m + IG_WC_SPAN;
    uint32_t b1 = (g.surf0 + size + IG_ALIGN_SURF - 1) & ~(IG_ALIGN_SURF - 1);
    uint32_t misc = (b1 + size + 0xFFFF) & ~0xFFFFu;
    if (g.ap_base + misc + IG_MISC_SIZE > g.wc_end || g.ap_base + misc + IG_MISC_SIZE > g.ap_base + g.ap_size ||
        ((uint64_t)(misc + IG_MISC_SIZE) >> 12) > g.gtt_entries) {
        ii("flip failed: no room for a second buffer in the write-combined window (need up to GGTT %08x, window ends at %08x)",
           misc + IG_MISC_SIZE, (unsigned)(g.wc_end - g.ap_base));
        return -1;
    }
    if (ig_fail_here("flip")) return -1;
    uint64_t ph1 = backing(size, &g.buf1_ram), phm = backing(IG_MISC_SIZE, &g.misc_ram);
    if (!ph1 || !phm) { ii("flip failed: no memory for a second buffer"); return -1; }
    gtt_save(b1, misc + IG_MISC_SIZE - b1);
    gtt_map(b1, ph1, size);
    gtt_map(misc, phm, IG_MISC_SIZE);
    g.fb_size = size;
    g.misc_gtt = misc;
    g.misc_phys = phm;
    g.misc_cpu = (uint8_t *)gtt_cpu(misc);
    g.buf_gtt[0] = g.surf0;
    g.buf_gtt[1] = b1;
    g.buf_cpu[0] = (uint32_t *)(uintptr_t)gtt_cpu(g.surf0);
    if (!ig_fake) g.buf_cpu[0] = (uint32_t *)(uintptr_t)g.lfb;
    g.buf_cpu[1] = (uint32_t *)gtt_cpu(b1);
    ii("flip: second buffer at GGTT %08x (%s), misc pages at %08x (%s)", b1, g.buf1_ram ? "RAM" : "stolen", misc,
       g.misc_ram ? "RAM" : "stolen");
    if (ig_fake) fk_sync_fb0();                  /* the model's firmware framebuffer = what QEMU shows now */
    /* the second buffer gets the scene first; then one flip there and back, timed */
    const uint32_t *sc = vga_backbuf();
    for (int y = 0; y < vga_h; y++) memcpy(g.buf_cpu[1] + y * pitch, sc + y * vga_w, (size_t)vga_w * 4);
    uint64_t t0 = clock_us();
    set_surf(b1);
    int ok1 = flip_wait() == 0;
    uint64_t t1 = clock_us();
    set_surf(g.surf0);
    int ok0 = flip_wait() == 0;
    if (!ok1 || !ok0) {
        ii("flip failed: the plane did not take a new surface (to the second buffer %s in %llu us, back %s); live %08x",
           ok1 ? "ok" : "NOT taken", (unsigned long long)(t1 - t0), ok0 ? "ok" : "NOT taken", rd(PLANE_SURFLIVE(p)));
        if (!ok0) { set_surf(g.surf0); flip_wait(); }
        gtt_restore();
        return -1;
    }
    ii("flip: a test flip landed in %llu us at line %u (of %u visible); flips are taken at vblank", (unsigned long long)(t1 - t0),
       g.land_line[0], g.vact);
    cursor_start();
    g.on_screen = 0;
    g.flip_pending = 0;
    g.flip_on = 1;
    vga_attach(&drv_flip, ig_self);
    crash_restore();
    ii("flip: on: pipe %c presents by page flip between GGTT %08x and %08x", 'A' + p, g.buf_gtt[0], g.buf_gtt[1]);
    return 0;
}

/* the add-on is going: buffer 0 (the firmware's framebuffer) on screen, the cursor plane off, the
 * core told (it then presents into the firmware's framebuffer), the GGTT as it was */
static void flip_stop(void)
{
    const struct vga_driver *d = vga_driver();
    if (g.flip_on) {
        g.flip_on = 0;
        if (g.flip_pending) flip_wait();
        set_surf(g.buf_gtt[0]);
        flip_wait();
    }
    cursor_off();
    if (d == &drv_flip) vga_set_driver(0);
    if (g.misc_gtt) {
        gtt_restore();
        kmfree(g.buf1_ram); kmfree(g.misc_ram);
        g.buf1_ram = g.misc_ram = 0;
        g.misc_gtt = 0;
        g.misc_cpu = 0;
    }
}
