/* igfx_fake.c -- a stand-in Gen9 graphics device for QEMU (whose own Intel-free
 * display is not this GPU), so the driver's register writes, GGTT entries, ring commands and the
 * way back can be checked in a guest.  intel.fake=1 (with modules.load=intelgfx) runs the driver
 * against it; intel.fakeport=dp makes its output DisplayPort (EDID over AUX), else HDMI (GMBUS).
 *
 * What it models: a register file (RAM) with the side effects the driver relies on (vblank every
 * 16.7 ms that latches PLANE_SURF into PLANE_SURFLIVE and the cursor's base, the frame counter and
 * scan line, forcewake acks, GMBUS and DP AUX transactions answering with an EDID, the blitter's
 * ring executing XY_SRC_COPY_BLT, XY_COLOR_BLT and MI_FLUSH_DW through its GGTT), a GGTT, 32 MiB of
 * stolen memory, and the "monitor": at each vblank the buffer the plane scans out (and the cursor
 * plane) is copied to QEMU's real framebuffer, so the guest's screen shows what the plane shows.
 * The firmware framebuffer of the model is a RAM copy of QEMU's (GGTT 0), as on the test PC it is
 * stolen memory behind GGTT 0.
 *
 * intel.fakehead=1 makes it a machine without a monitor: no pipe lit, nothing in the GGTT, its aperture
 * apart from the core's screen (so the probe sees devios.efi's stand-in); intel.fakemon=1 puts an HDMI monitor on port B's
 * DDC all the same (intelinfo monitors).  For the PC test: fk_defer leaves the ring's commands until
 * someone looks at RING_HEAD or calls fk_run (a GPU working beside the CPU), fk_exec_ns counts the time the model spends
 * carrying them out, and fk_hang makes the engine never finish.
 *
 * intel-drm: the render engine in execlist mode (fk_rcs_*): forcewake of the render domain, its reset handshake, GFX_MODE,
 * ELSP submissions of a context image (igfx_rcs.c's layout: ring registers, PDP0 = the PML4 of a 4-level PPGTT), the
 * ring's MI_NOOP, MI_ARB_*, MI_LRI, MI_USER_INTERRUPT, PIPE_CONTROL (its qword write to the status page or the PPHWSP)
 * and MI_BATCH_BUFFER_START into a PPGTT batch, where MI_STORE_DATA_IMM writes through the page tables (3D commands are
 * stepped over by their length); then the context status buffer's IDLE_TO_ACTIVE and COMPLETE|ACTIVE_TO_IDLE entries.
 *
 * Every rule the driver breaks is counted and logged ("intel: fake: BAD ..."): a surface not
 * 256 KiB-aligned or not fully mapped, a cursor base not mapped, a GMBUS read on the wrong pin,
 * AUX timing fields not SKL's, a BCS register written without forcewake, an unknown or malformed
 * command, a blit outside mapped memory or with a wrong depth or raster operation. */

#define FK_REGS   0x140000u
#define FK_PERIOD 16667u
static uint32_t *fk_reg;
static void *fk_stolen_raw, *fk_fb0_raw;
static uint64_t fk_stolen;
static uint32_t *fk_fb0, *fk_screen;           /* the model's firmware framebuffer, QEMU's real one */
static int fk_dp, fk_bad, fk_fw;
static uint32_t fk_armed, fk_live, fk_cur_armed, fk_cur_live, fk_frames_n, fk_latched, fk_shown, fk_arm_frame, fk_cur_frame;
static int fk_cur_pending;
static uint64_t fk_t0;
static volatile int fk_show;
static int fk_gm_left, fk_gm_off, fk_gm_active, fk_aux_off;
static uint32_t fk_gm_status;
static uint32_t fk_head, fk_tail;
static uint32_t fk_cmds, fk_blits, fk_fills, fk_fences, fk_tlb;
static int fk_head_mode, fk_mon, fk_defer, fk_hang;
/* intel.fakenocoh=1 plays the test PC/4 without a monitor: what the engine writes into RAM outside the stand-in
 * (the write check's page, the scene, the pool) is not seen by the CPU while PPAT entry 0 is uncached (its writes stay
 * unwritten here, as the CPU's cached lines would hide them); =2: not even with entry 0 write-back in the LLC */
static int fk_nocoh;
static uint64_t fk_exec_ns;
static uint32_t fk_nrd, fk_nwr;                        /* register reads and writes (the PC test's estimate of MMIO time) */
static void *fk_ap_raw;
static uint8_t fk_edid[128];
static struct pci_dev fk_pd;

static void fk_badf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fk_badf(const char *fmt, ...)
{
    char l[200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(l, sizeof l, fmt, ap);
    __builtin_va_end(ap);
    if (fk_bad++ < 20) klog(KLOG_WARN, "intel: fake: BAD %s", l);
}

static uint32_t fk_cfg32(uint32_t off)
{
    if (off == IG_CFG_GMCH) return (1u << 8) | (1u << 6);     /* 32 MiB stolen, 2 MiB of GGTT entries */
    if (off == IG_CFG_BDSM) return (uint32_t)fk_stolen | 1u;
    return 0;
}

/* a GGTT address to the CPU (identity map), or 0 when its page is not present */
static uint8_t *fk_xlate(uint64_t a)
{
    uint64_t idx = a >> 12;
    if (idx >= fk_gtt_n || !(fk_gtt[idx] & 1)) return 0;
    return (uint8_t *)(uintptr_t)(pte_phys(fk_gtt[idx]) + (a & 0xFFF));
}

/* [a, a + n) mapped and contiguous behind the GGTT */
static uint8_t *fk_span(uint64_t a, uint64_t n)
{
    uint8_t *p = fk_xlate(a);
    if (!p || !n) return p;
    for (uint64_t o = (0x1000 - (a & 0xFFF)) & 0xFFF; o < n; o += 0x1000)
        if (fk_xlate(a + o) != p + o) return 0;
    if (fk_xlate(a + n - 1) != p + n - 1) return 0;
    return p;
}

static void fk_gtt_written(uint32_t idx, uint64_t pte)
{
    if (idx >= fk_gtt_n) { fk_badf("GGTT entry %u past the end", idx); return; }
    if (pte && !(pte & 1)) fk_badf("GGTT entry %u = %llx: not present but not 0", idx, (unsigned long long)pte);
    fk_gtt[idx] = pte;
}

/* vblank: the armed surface and cursor become live */
static uint32_t fk_frame_now(void) { return (uint32_t)((clock_us() - fk_t0) / FK_PERIOD); }

/* a frame starts at the start of vblank (line 1080 of 1125): what was armed in an earlier frame is taken */
static void fk_time(void)
{
    uint32_t f = fk_frame_now();
    fk_frames_n = f;
    if (fk_live != fk_armed && f > fk_arm_frame) { fk_live = fk_armed; fk_latched++; fk_show = 1; }
    if (fk_cur_pending && f > fk_cur_frame) { fk_cur_live = fk_cur_armed; fk_cur_pending = 0; fk_show = 1; }
}

/* ------------------------------------------------------------ the blitter */
static void fk_exec_cmds(uint32_t tail);
static void fk_exec(uint32_t tail)
{
    if (fk_hang) return;                                     /* an engine that never finishes */
    uint64_t t0 = clock_ns();
    fk_exec_cmds(tail);
    fk_exec_ns += clock_ns() - t0;
}

/* the GPU beside the CPU (fk_defer): what was kicked and not carried out yet */
static void fk_run(void)
{
    if (fk_reg && fk_tail != fk_head) fk_exec(fk_tail);
}

static void fk_exec_cmds(uint32_t tail)
{
    uint32_t ctl = fk_reg[RING_CTL(BCS) >> 2], size = (ctl & RING_NR_PAGES) + 4096;
    uint8_t *ring = fk_span(fk_reg[RING_START(BCS) >> 2], size);
    if (tail == fk_head) return;                             /* nothing to run (a stop writes 0 to both) */
    if (!(ctl & RING_VALID)) { fk_badf("RING_TAIL %x written with the ring not valid", tail); return; }
    if (fk_reg[RING_MI_MODE(BCS) >> 2] & STOP_RING) { fk_badf("RING_TAIL written with the ring stopped"); return; }
    if (!ring) { fk_badf("the ring at GGTT %08x is not mapped", fk_reg[RING_START(BCS) >> 2]); return; }
    if (tail & 7) fk_badf("RING_TAIL %x not qword-aligned", tail);
    int guard = 0;
    while (fk_head != tail && guard++ < (int)(size / 4) + 16) {      /* a lap of MI_NOOPs is size / 4 commands */
        uint32_t *c = (uint32_t *)(ring + fk_head), d0 = c[0], n = 1;
        fk_cmds++;
        if (d0 == MI_NOOP) n = 1;
        else if ((d0 >> 23) == 0x26) {                       /* MI_FLUSH_DW */
            n = (d0 & 0x3F) + 2;
            if (n != 4) { fk_badf("MI_FLUSH_DW length %u", n); fk_head = tail; break; }
            if (d0 & FLUSH_DW_STOREDW) {
                uint32_t *dst = (uint32_t *)fk_xlate(c[1] & ~7u);
                if (!(c[1] & FLUSH_DW_USE_GTT) || !dst || c[2]) fk_badf("MI_FLUSH_DW post-sync to %08x:%08x", c[2], c[1]);
                else { *dst = c[3]; fk_fences++; }
            }
        } else if (d0 == XY_SRC_COPY_BLT || d0 == XY_COLOR_BLT) {
            int copy = d0 == XY_SRC_COPY_BLT;
            n = copy ? 10 : 7;
            uint32_t br13 = c[1], dp = br13 & 0xFFFF;
            int x1 = (int)(c[2] & 0xFFFF), y1 = (int)(c[2] >> 16), x2 = (int)(c[3] & 0xFFFF), y2 = (int)(c[3] >> 16);
            if ((br13 & (3u << 24)) != BLT_DEPTH_32 || (br13 & (0xFFu << 16)) != (copy ? BLT_ROP_SRC_COPY : BLT_ROP_COLOR) ||
                !dp || x2 <= x1 || y2 <= y1 || c[5] || (copy && (c[7] == 0 || c[9]))) {
                fk_badf("blit %08x: br13 %08x, (%d,%d)-(%d,%d), high dwords %x %x", d0, br13, x1, y1, x2, y2, c[5], copy ? c[9] : 0);
                fk_head = tail;
                break;
            }
            int w = x2 - x1, h = y2 - y1;
            int sx = copy ? (int)(c[6] & 0xFFFF) : 0, sy = copy ? (int)(c[6] >> 16) : 0;
            uint32_t sp = copy ? c[7] : 0;
            for (int j = 0; j < h; j++) {
                uint64_t da = (uint64_t)c[4] + (uint64_t)(y1 + j) * dp + (uint64_t)x1 * 4;
                uint32_t *dr = (uint32_t *)fk_span(da, (uint64_t)w * 4);
                const uint32_t *sr = 0;
                if (copy) sr = (const uint32_t *)fk_span((uint64_t)c[8] + (uint64_t)(sy + j) * sp + (uint64_t)sx * 4, (uint64_t)w * 4);
                if (!dr || (copy && !sr)) { fk_badf("blit row %d outside mapped memory (dst %llx)", j, (unsigned long long)da); break; }
                if (fk_nocoh && ((uintptr_t)dr < g.lfb || (uintptr_t)dr >= g.lfb + IG_HL_SPAN) &&
                    (fk_nocoh == 2 || (fk_reg[PRIVATE_PAT_LO >> 2] & 0xFF) != PPAT_WB_LLC)) continue;
                for (int i = 0; i < w; i++) dr[i] = copy ? sr[i] : c[6];
            }
            if (copy) fk_blits++; else fk_fills++;
        } else { fk_badf("unknown command %08x at ring offset %x", d0, fk_head); fk_head = tail; break; }
        fk_head = (fk_head + n * 4) % size;
    }
}

/* ------------------------------------------------------------ GMBUS and AUX */
static void fk_gmbus1(uint32_t v)
{
    if (v & GMBUS_SW_CLR_INT) { fk_gm_status = 0; fk_gm_active = 0; return; }
    if (!(v & GMBUS_SW_RDY)) return;
    if (v & GMBUS_CYCLE_STOP) { fk_gm_status = 0; fk_gm_active = 0; return; }
    int pin = (int)(fk_reg[GMBUS0 >> 2] & 7), want = 5;     /* port B on a pre-CNP PCH (QEMU's is neither) */
    if (fk_head_mode && (pin != want || !fk_mon)) { fk_gm_status = GMBUS_SATOER; return; }   /* headless: nothing answers */
    if (pin != want) { fk_badf("GMBUS read on pin %d, port B is pin %d", pin, want); fk_gm_status = GMBUS_SATOER; return; }
    if (((v >> 1) & 0x7F) != 0x50 || !(v & 1)) { fk_gm_status = GMBUS_SATOER; return; }
    fk_gm_off = (v & GMBUS_CYCLE_INDEX) ? (int)((v >> 8) & 0xFF) : fk_gm_off;
    fk_gm_left = (int)((v >> 16) & 0x1FF);
    fk_gm_active = 1;
    fk_gm_status = GMBUS_HW_RDY | GMBUS_ACTIVE;
}

static uint32_t fk_gmbus3(void)
{
    uint32_t v = 0;
    if (!fk_gm_active || !(fk_gm_status & GMBUS_HW_RDY)) { fk_badf("GMBUS3 read with no data ready"); return 0; }
    for (int k = 0; k < 4; k++) v |= (uint32_t)fk_edid[(fk_gm_off + k) & 127] << (8 * k);
    fk_gm_off += 4;
    fk_gm_left -= 4;
    fk_gm_status = fk_gm_left > 0 ? GMBUS_HW_RDY | GMBUS_ACTIVE : GMBUS_HW_WAIT | GMBUS_ACTIVE;
    return v;
}

static void fk_aux(uint32_t ch, uint32_t v)
{
    uint32_t ctl = DP_AUX_CTL(ch);
    if (!(v & AUX_SEND_BUSY)) { fk_reg[ctl >> 2] &= ~(v & (AUX_DONE | AUX_TIMEOUT_ERR | AUX_RECEIVE_ERR)); return; }
    if ((v & 0x3FF) != (AUX_FW_SYNC(18) | AUX_SYNC(32)) || (v & (3u << 26)) != AUX_TIMEOUT_MAX)
        fk_badf("AUX control %08x: not SKL's sync and timeout fields", v);
    if (!fk_dp) { fk_reg[ctl >> 2] = AUX_DONE | AUX_TIMEOUT_ERR; return; }  /* HDMI: nothing on AUX */
    int n = (int)((v >> 20) & 0x1F);
    uint8_t b[20], r[20];
    for (int i = 0; i < n && i < 20; i++) b[i] = (uint8_t)(fk_reg[DP_AUX_DATA(ch, i / 4) >> 2] >> (24 - 8 * (i & 3)));
    int cmd = b[0] >> 4, addr = (b[0] & 15) << 16 | b[1] << 8 | b[2], rn = 1;
    r[0] = 0;                                                /* ACK */
    if (cmd == 9 && n == 4) {                                /* native read: DPCD 1.2, HBR2, 4 lanes */
        static const uint8_t dpcd[16] = { 0x12, 0x14, 0x84 };
        for (int i = 0; i <= b[3] && i < 16; i++) r[rn++] = (uint8_t)(addr + i < 16 ? dpcd[addr + i] : 0);
    } else if (cmd == 4 && addr == 0x50 && n == 5) fk_aux_off = b[4];
    else if (cmd == 5 && addr == 0x50 && n == 4) {
        for (int i = 0; i <= b[3] && i < 16; i++) r[rn++] = fk_edid[(fk_aux_off++) & 127];
    } else if ((cmd == 1 || cmd == 0) && addr == 0x50 && n == 3) { }
    else { fk_badf("AUX message %02x %02x %02x size %d", b[0], b[1], b[2], n); r[0] = 0x10; }
    for (int i = 0; i < 5; i++) fk_reg[DP_AUX_DATA(ch, i) >> 2] = 0;
    for (int i = 0; i < rn; i++) fk_reg[DP_AUX_DATA(ch, i / 4) >> 2] |= (uint32_t)r[i] << (24 - 8 * (i & 3));
    fk_reg[ctl >> 2] = AUX_DONE | AUX_SIZE(rn);
}

/* ------------------------------------------------------------ the render engine (intel-drm) */
static int fk_fwr, fk_fwm;                             /* forcewake of the render and media domains */
static uint32_t fk_elsp[4], fk_nelsp, fk_csb_w = 7, fk_rjobs, fk_rstores, fk_rskipped, fk_rtlbinv;

/* a PPGTT address through the 4-level tables at pml4 to the CPU, or 0 */
static uint8_t *fk_ppgtt(uint64_t pml4, uint64_t va)
{
    uint64_t t = pml4;
    for (int lvl = 3; lvl >= 0; lvl--) {
        uint64_t e = ((const uint64_t *)(uintptr_t)t)[(va >> (12 + 9 * lvl)) & 511];
        if (!(e & 1)) return 0;
        t = e & 0x7FFFFFF000ull;
    }
    return (uint8_t *)(uintptr_t)(t + (va & 0xFFF));
}

static void fk_csb_put(uint32_t status, uint32_t ctx)
{
    fk_csb_w = fk_csb_w >= CSB_ENTRIES - 1 ? 0 : fk_csb_w + 1;
    fk_reg[RING_CSB_BUF(RCS, fk_csb_w) >> 2] = status;
    fk_reg[(RING_CSB_BUF(RCS, fk_csb_w) + 4) >> 2] = ctx;
    fk_reg[RING_CSB_PTR(RCS) >> 2] = (fk_reg[RING_CSB_PTR(RCS) >> 2] & ~7u) | fk_csb_w;
}

/* a batch in the PPGTT: the stores done, the rest stepped over; 0, or -1 when it could not be followed (not BAD: Mesa's
 * 3D state is beyond this model; the job still completes) */
static int fk_batch(uint64_t pml4, uint64_t va, int depth)
{
    for (int guard = 0; guard < 200000; guard++) {
        uint32_t *c = (uint32_t *)fk_ppgtt(pml4, va);
        if (!c) { if (depth == 0) fk_badf("batch at %llx not mapped in the PPGTT", (unsigned long long)va); return -1; }
        uint32_t d0 = c[0], type = d0 >> 29, n;
        if (type == 0) {                                     /* MI */
            uint32_t op = (d0 >> 23) & 0x3F;
            if (op == 0x0A) return 0;                        /* MI_BATCH_BUFFER_END */
            if (op < 0x10) n = 1;
            else if (op == 0x20) {                           /* MI_STORE_DATA_IMM */
                n = (d0 & 0x3FF) + 2;
                if ((va & 0xFFF) + n * 4 > 4096) return -1;
                uint64_t a = (uint64_t)c[1] | (uint64_t)c[2] << 32;
                uint32_t *dst = (uint32_t *)(d0 & MI_USE_GGTT_BIT ? fk_xlate(a) : fk_ppgtt(pml4, a));
                if (!dst) fk_badf("MI_STORE_DATA_IMM to %llx: not mapped", (unsigned long long)a);
                else { dst[0] = c[3]; if (n >= 5) dst[1] = c[4]; fk_rstores++; }
            } else if (op == 0x31) {                         /* MI_BATCH_BUFFER_START: a chain, or a second level */
                uint64_t a = (uint64_t)c[1] | (uint64_t)(c[2] & 0xFFFF) << 32;
                if (d0 & (1u << 22)) { if (depth > 3 || fk_batch(pml4, a, depth + 1)) return -1; n = 3; }
                else { va = a; continue; }
            } else n = (d0 & 0xFF) + 2;
        } else if (type == 3) {                              /* GFXPIPE: PIPELINE_SELECT and 3DSTATE_VF_STATISTICS are one dword */
            uint32_t top = d0 >> 16;
            n = (top == 0x6904 || top == 0x680B) ? 1 : (d0 & 0xFF) + 2;
        } else { fk_rskipped++; return -1; }
        va += (uint64_t)n * 4;
    }
    return -1;
}

/* a context submitted to port 0: its ring from RING_HEAD to RING_TAIL, then saved, then the status buffer */
static void fk_rcs_run(uint64_t desc)
{
    uint32_t lrca = (uint32_t)desc & 0xFFFFF000u, ctx = (uint32_t)(desc >> 32);
    uint32_t *regs = (uint32_t *)fk_xlate(lrca + 4096);
    uint8_t *pphwsp = fk_xlate(lrca);
    if (!(desc & 1) || ((desc >> 3) & 3) != 3 || !regs || !pphwsp) { fk_badf("ELSP descriptor %llx: not valid, not 48-bit, or its image not mapped", (unsigned long long)desc); return; }
    if (regs[2] != RCS + 0x244 || regs[4] != RCS + 0x34 || regs[8] != RCS + 0x38 || regs[0x30] != RCS + 0x274 || regs[0x54] != RCS + 0x9C) {
        fk_badf("context %x: its image is not gen9's register list", ctx);
        return;
    }
    fk_csb_put(1u << 0, ctx);                                /* IDLE_TO_ACTIVE */
    if (fk_hang) return;                                     /* an engine that never finishes */
    uint32_t start = regs[9], ctl = regs[0xB], head = regs[5] & 0x1FFFFCu, tail = regs[7] & 0x1FFFF8u;
    uint32_t size = (ctl & 0x1FF000u) + 4096;
    uint64_t pml4 = (uint64_t)regs[0x31] << 32 | regs[0x33];
    if (!(ctl & 1)) { fk_badf("context %x: its ring is not valid", ctx); return; }
    int guard = 0;
    while (head != tail && guard++ < (int)(size / 4) + 16) {
        uint32_t *c = (uint32_t *)fk_xlate(start + head), d0, n = 1;
        if (!c) { fk_badf("context %x: its ring at %08x is not mapped", ctx, start + head); return; }
        d0 = c[0];
        uint32_t type = d0 >> 29, op = (d0 >> 23) & 0x3F;
        if (d0 == MI_NOOP || (type == 0 && (op == 0x08 || op == 0x05 || op == 0x02))) n = 1;
        else if (type == 0 && op == 0x22) n = (d0 & 0xFF) + 2;    /* MI_LOAD_REGISTER_IMM */
        else if ((d0 & 0xFFFF00FFu) == (PIPE_CONTROL6 & 0xFFFF00FFu)) {
            n = 6;
            if (((c[1] >> 14) & 3) == 1) {                       /* post-sync: write the immediate qword */
                uint32_t *dst = c[1] & PC_STORE_INDEX ? (uint32_t *)(pphwsp + (c[2] & 0xFF8)) :
                                c[1] & PC_GLOBAL_GTT ? (uint32_t *)fk_xlate(c[2] & ~7u) : 0;
                if (!dst) fk_badf("PIPE_CONTROL write to %08x: not the status page nor the PPHWSP", c[2]);
                else { dst[0] = c[4]; dst[1] = c[5]; }
            }
        } else if (type == 0 && op == 0x31) {                    /* MI_BATCH_BUFFER_START */
            n = 3;
            if (!(d0 & MI_BB_PPGTT)) fk_badf("a batch from the GGTT on the render engine");
            else fk_batch(pml4, (uint64_t)c[1] | (uint64_t)(c[2] & 0xFFFF) << 32, 0);
        } else { fk_badf("render ring: unknown command %08x at %x", d0, head); return; }
        head = (head + n * 4) % size;
    }
    regs[5] = head;                                          /* the save */
    regs[3] = regs[3] & 0xFFFFu;
    fk_reg[RING_HEAD(RCS) >> 2] = head;
    fk_reg[RING_TAIL(RCS) >> 2] = tail;
    fk_rjobs++;
    fk_csb_put((1u << 3) | (1u << 4), ctx);                  /* COMPLETE | ACTIVE_TO_IDLE */
}

/* the render engine's registers: 1 taken here */
static int fk_rcs_wr(uint32_t off, uint32_t v)
{
    if (off >= RCS && off < RCS + 0x800 && !fk_fwr) fk_badf("render register %x written without render forcewake", off);
    if (off == FW_RENDER) { if (v & 0x10000) fk_fwr = (int)(v & 1); fk_reg[off >> 2] = v; return 1; }
    if (off == FW_MEDIA) { if (v & 0x10000) fk_fwm = (int)(v & 1); fk_reg[off >> 2] = v; return 1; }
    if (off == 0x4260u) {                                    /* GEN8_RTCR: the TLB invalidation is done at once */
        if (!fk_fwr) fk_badf("GEN8_RTCR written without render forcewake");
        fk_reg[off >> 2] = 0; fk_rtlbinv++; return 1;
    }
    if ((off == GEN6_GDRST || off == 0x940Cu) && !(fk_fwr && fk_fwm)) fk_badf("register %x written without render and media forcewake", off);
    if (off == RING_RESET_CTL(RCS) || off == RING_MODE(RCS) || off == RING_MI_MODE(RCS)) {
        uint32_t m = v >> 16, *r = &fk_reg[off >> 2];
        *r = (*r & ~m) | (v & m & 0xFFFF);
        if (off == RING_RESET_CTL(RCS)) *r = *r & RESET_REQUEST ? *r | RESET_READY : *r & ~RESET_READY;
        return 1;
    }
    if (off == GEN6_GDRST) {                                 /* the reset is done at once */
        if (v & GRDOM_RENDER) { if (!(fk_reg[RING_RESET_CTL(RCS) >> 2] & RESET_READY)) fk_badf("render reset without the handshake"); fk_nelsp = 0; }
        fk_reg[off >> 2] = 0;
        return 1;
    }
    if (off == RING_CSB_PTR(RCS)) {
        uint32_t m = v >> 16, *r = &fk_reg[off >> 2];
        *r = (*r & ~m) | (v & m & 0xFFFF);
        fk_csb_w = *r & 7;
        return 1;
    }
    if (off == RING_ELSP(RCS)) {
        fk_elsp[fk_nelsp++] = v;
        if (fk_nelsp == 4) {
            fk_nelsp = 0;
            if (!(fk_reg[RING_MODE(RCS) >> 2] & GFX_RUN_LIST_ENABLE)) fk_badf("ELSP written without execlist mode");
            else if (fk_elsp[0] || fk_elsp[1]) fk_badf("ELSP port 1 used");
            else fk_rcs_run((uint64_t)fk_elsp[2] << 32 | fk_elsp[3]);
        }
        return 1;
    }
    return 0;
}

static int fk_rcs_rd(uint32_t off, uint32_t *v)
{
    if (off == FW_RENDER_ACK) { *v = (uint32_t)fk_fwr; return 1; }
    if (off == FW_MEDIA_ACK) { *v = (uint32_t)fk_fwm; return 1; }
    if (off == RING_TIMESTAMP_LO || off == RING_TIMESTAMP_HI) {
        uint64_t t = clock_us() * 12;                      /* 12 MHz */
        *v = off == RING_TIMESTAMP_LO ? (uint32_t)t : (uint32_t)(t >> 32);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ the register file */
static uint32_t fk_rd(uint32_t off)
{
    fk_nrd++;
    if (off >= FK_REGS || (off & 3)) { fk_badf("read of register %x", off); return 0; }
    if (off == PIPE_FRMCOUNT(0)) { fk_time(); return fk_frames_n; }
    if (off == PIPEDSL(0)) return (uint32_t)((1080 + ((clock_us() - fk_t0) % FK_PERIOD) * 1125 / FK_PERIOD) % 1125);
    if (off == PLANE_SURFLIVE(0)) { fk_time(); return fk_live; }
    if (off == CURSURFLIVE(0)) { fk_time(); return fk_cur_live; }
    if (off == GMBUS2) return fk_gm_status;
    if (off == GMBUS3) return fk_gmbus3();
    if (off == FORCEWAKE_ACK_GT) return (uint32_t)fk_fw;
    if (off == RING_HEAD(BCS)) { if (fk_defer) fk_run(); return fk_head; }
    if (off == RING_MI_MODE(BCS)) return fk_reg[off >> 2] | MODE_IDLE;
    uint32_t v;
    if (fk_rcs_rd(off, &v)) return v;
    return fk_reg[off >> 2];
}

static void fk_wr(uint32_t off, uint32_t v)
{
    fk_nwr++;
    if (off >= FK_REGS || (off & 3)) { fk_badf("write of %08x to register %x", v, off); return; }
    if (off >= BCS && off < BCS + 0x300 && !fk_fw) fk_badf("BCS register %x written without forcewake", off);
    if (fk_rcs_wr(off, v)) return;
    if (off == PLANE_SURF(0)) {
        uint32_t a = v & 0xFFFFF000u;
        if (a & (IG_ALIGN_SURF - 1)) fk_badf("PLANE_SURF %08x not 256 KiB-aligned", v);
        else if (!fk_span(a, (uint64_t)vga_fb_pitch() * 4 * (uint64_t)vga_h)) fk_badf("PLANE_SURF %08x: the surface is not fully mapped", v);
        if (v & 8) fk_badf("PLANE_SURF %08x asks for an async flip", v);
        fk_armed = a;
        fk_arm_frame = fk_frame_now();
    } else if (off == CURBASE(0)) {
        if ((v & 0xFFF) || !fk_span(v, CUR_SZ * CUR_SZ * 4)) fk_badf("CURBASE %08x not a mapped 4 KiB-aligned surface", v);
        fk_cur_armed = v;                                    /* the cursor's registers latch at the next vblank */
        fk_cur_pending = 1;
        fk_cur_frame = fk_frame_now();
    } else if (off == GMBUS1) { fk_gmbus1(v); }
    else if (off == FORCEWAKE_GT) { if (v & 0x10000) fk_fw = (int)(v & 1); }
    else if (off == RING_TAIL(BCS)) { fk_reg[off >> 2] = v; fk_tail = v & 0x1FFFF8; if (!fk_defer) fk_exec(fk_tail); return; }
    else if (off == RING_HEAD(BCS)) { fk_head = v & HEAD_ADDR; fk_tail = fk_head; }
    else if (off == RING_MI_MODE(BCS)) {
        uint32_t m = v >> 16;
        fk_reg[off >> 2] = (fk_reg[off >> 2] & ~m) | (v & m & 0xFFFF);
        return;
    } else if (off == GFX_FLSH_CNTL) { fk_tlb++; return; }
    else {
        for (uint32_t ch = 0; ch < 5; ch++) if (off == DP_AUX_CTL(ch)) { fk_aux(ch, v); return; }
    }
    fk_reg[off >> 2] = v;
}

/* ------------------------------------------------------------ the "monitor" (the module's poller) */
static int fk_poll(void *arg)
{
    (void)arg;
    if (!fk_reg) return 0;
    fk_time();
    if (!fk_show || vga_driver() != &drv_flip) return 0;
    fk_show = 0;
    const uint32_t *live = (const uint32_t *)fk_span(fk_live, (uint64_t)vga_fb_pitch() * 4 * (uint64_t)vga_h);
    if (!live) return 0;
    size_t n = (size_t)vga_fb_pitch() * (size_t)vga_h;
    memcpy(fk_screen, live, n * 4);
    fk_shown++;
    uint32_t cc = fk_reg[CURCNTR(0) >> 2];
    if ((cc & 0x27) == CUR_MODE_64_ARGB && fk_cur_live) {     /* the cursor plane, blended (premultiplied) */
        const uint32_t *ci = (const uint32_t *)fk_span(fk_cur_live, CUR_SZ * CUR_SZ * 4);
        uint32_t pos = fk_reg[CURPOS(0) >> 2];
        int px = (int)(pos & 0x7FFF), py = (int)((pos >> 16) & 0x7FFF);
        if (pos & (1u << 15)) px = -px;
        if (pos & (1u << 31)) py = -py;
        for (int j = 0; ci && j < CUR_SZ; j++)
            for (int i = 0; i < CUR_SZ; i++) {
                int x = px + i, y = py + j;
                uint32_t c = ci[j * CUR_SZ + i], a = c >> 24;
                if (x < 0 || y < 0 || x >= vga_w || y >= vga_h || !a) continue;
                uint32_t *d = fk_screen + (size_t)y * (size_t)vga_fb_pitch() + (size_t)x, o = *d;
                uint32_t r = ((c >> 16) & 255) + ((o >> 16) & 255) * (255 - a) / 255;
                uint32_t gg = ((c >> 8) & 255) + ((o >> 8) & 255) * (255 - a) / 255;
                uint32_t b = (c & 255) + (o & 255) * (255 - a) / 255;
                *d = (r > 255 ? 255 : r) << 16 | (gg > 255 ? 255 : gg) << 8 | (b > 255 ? 255 : b);
            }
    }
    return 0;
}

/* an EDID for a 1920x1080 monitor at 60 Hz (148.5 MHz, CEA timing), name "DVFAKE" */
static void fk_make_edid(void)
{
    static const uint8_t base[128] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x12, 0xC6, 0x34, 0x12, 0, 0, 0, 0,
        0x01, 0x20, 0x01, 0x04, 0xA5, 0x35, 0x1E, 0x78, 0x3A, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40, 0x58, 0x2C, 0x45, 0x00, 0x13, 0x2B, 0x21, 0x00, 0x00, 0x1E,
        0x00, 0x00, 0x00, 0xFC, 0x00, 'D', 'V', 'F', 'A', 'K', 'E', 0x0A, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
        0x00, 0x00, 0x00, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x00, 0x00, 0x00, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x00, 0x00 };
    uint8_t sum = 0;
    memcpy(fk_edid, base, 128);
    for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + fk_edid[i]);
    fk_edid[127] = (uint8_t)(0x100 - sum);
}

/* the model, set up as the firmware would leave the test PC: pipe A, plane 1 on, linear XRGB8888,
 * GGTT 0 = the framebuffer (a RAM copy of QEMU's), transcoder A on port B (HDMI or DP) */
/* a machine without a monitor: registers as at power-on (no pipe, no plane), the GGTT empty, the aperture
 * somewhere else than the core's screen (which plays devios.efi's stand-in) */
static int fk_setup_headless(void)
{
    fk_reg = kzalloc(FK_REGS);
    fk_gtt_n = (2u << 20) / 8;
    fk_gtt = kzalloc(fk_gtt_n * 8);
    fk_stolen_raw = kmalloc((33u << 20));
    fk_ap_raw = kmalloc(1u << 20);
    if (!fk_reg || !fk_gtt || !fk_stolen_raw || !fk_ap_raw) { ii("fake: no memory for the stand-in"); return -1; }
    fk_stolen = ((uint64_t)(uintptr_t)fk_stolen_raw + 0xFFFFF) & ~0xFFFFFull;
    fk_screen = vga_fb();
    fk_make_edid();
    fk_reg[PRIVATE_PAT_LO >> 2] = 0x0A090807u;
    fk_reg[0x45404u >> 2] = 1u << 28;                          /* power well 1 on, the rest off */
    fk_t0 = clock_us();
    memset(&fk_pd, 0, sizeof fk_pd);
    fk_pd.dev = 2;
    fk_pd.vendor = 0x8086;
    fk_pd.device = 0x3E92;
    fk_pd.class_code = 3;
    fk_pd.subsys_vendor = 0x1028;
    fk_pd.subsys_id = 0x085A;
    fk_pd.bar[0] = (uint64_t)(uintptr_t)fk_reg;
    fk_pd.bar_size[0] = 0x1000000;
    fk_pd.bar[2] = (uint64_t)(uintptr_t)fk_ap_raw;             /* not the core's screen */
    fk_pd.bar_size[2] = 1u << 20;
    ig_fake = 1;
    mod_poller_add(ig_self, fk_poll, 0);
    ii("fake: the stand-in Gen9 device without a monitor (no pipe lit, %s on port B's DDC) instead of real hardware",
       fk_mon ? "an HDMI monitor" : "nothing");
    return 0;
}

static int fk_setup(void)
{
    char v[8];
    int pitch = vga_fb_pitch(), w = vga_w, h = vga_h;
    size_t fb = (size_t)pitch * 4 * (size_t)h;
    fk_dp = ig_opt("intel.fakeport", v, sizeof v) && !strcmp(v, "dp");
    fk_head_mode = ig_flag("fakehead", 0);
    fk_mon = ig_flag("fakemon", 0);
    fk_nocoh = ig_flag("fakenocoh", 0);
    if (fk_head_mode) return fk_setup_headless();
    fk_reg = kzalloc(FK_REGS);
    fk_gtt_n = (2u << 20) / 8;
    fk_gtt = kzalloc(fk_gtt_n * 8);
    fk_stolen_raw = kmalloc((33u << 20));
    fk_fb0_raw = kmalloc(fb + 4096);
    if (!fk_reg || !fk_gtt || !fk_stolen_raw || !fk_fb0_raw) { ii("fake: no memory for the stand-in"); return -1; }
    fk_stolen = ((uint64_t)(uintptr_t)fk_stolen_raw + 0xFFFFF) & ~0xFFFFFull;
    fk_fb0 = (uint32_t *)(((uintptr_t)fk_fb0_raw + 4095) & ~(uintptr_t)4095);
    fk_screen = vga_fb();
    memcpy(fk_fb0, fk_screen, fb);
    for (uint32_t i = 0; i < (fb + 4095) >> 12; i++) fk_gtt[i] = ((uint64_t)(uintptr_t)fk_fb0 + ((uint64_t)i << 12)) | 1;
    fk_make_edid();
    fk_reg[PIPECONF(0) >> 2] = 1u << 31;
    fk_reg[PLANE_CTL(0) >> 2] = PLANE_CTL_ENABLE | PLANE_CTL_XRGB8888;
    fk_reg[PLANE_STRIDE(0) >> 2] = (uint32_t)pitch * 4 / 64;
    fk_reg[PLANE_SIZE(0) >> 2] = (uint32_t)(h - 1) << 16 | (uint32_t)(w - 1);
    fk_reg[PIPESRC(0) >> 2] = (uint32_t)(w - 1) << 16 | (uint32_t)(h - 1);
    fk_reg[HTOTAL(0) >> 2] = (uint32_t)(w + 280 - 1) << 16 | (uint32_t)(w - 1);
    fk_reg[VTOTAL(0) >> 2] = (uint32_t)(h + 45 - 1) << 16 | (uint32_t)(h - 1);
    fk_reg[TRANS_DDI_FUNC_CTL(0) >> 2] = DDI_FUNC_ENABLE | (1u << 28) | (fk_dp ? 2u << 24 : 0);
    fk_reg[PLANE_BUF_CFG(0) >> 2] = (0x1F7u << 16);
    fk_reg[CUR_BUF_CFG(0) >> 2] = (0x1FFu << 16) | 0x1F8u;
    fk_reg[CUR_WM0(0) >> 2] = WM_EN | (1u << 14) | 8u;
    fk_reg[PRIVATE_PAT_LO >> 2] = 0x0A090807u;                 /* entry 0 write-back in the LLC, as i915 leaves it */
    fk_t0 = clock_us();
    memset(&fk_pd, 0, sizeof fk_pd);
    fk_pd.dev = 2;
    fk_pd.vendor = 0x8086;
    fk_pd.device = 0x3E92;
    fk_pd.class_code = 3;
    fk_pd.subsys_vendor = 0x1028;
    fk_pd.subsys_id = 0x085A;
    fk_pd.bar[0] = (uint64_t)(uintptr_t)fk_reg;
    fk_pd.bar_size[0] = 0x1000000;
    fk_pd.bar[2] = (uint64_t)(uintptr_t)fk_screen;
    fk_pd.bar_size[2] = 0x10000000;
    ig_fake = 1;
    mod_poller_add(ig_self, fk_poll, 0);
    ii("fake: the stand-in Gen9 device (port B %s, stolen 32 MiB, GGTT 1 GiB of addresses) instead of real hardware",
       fk_dp ? "DisplayPort" : "HDMI");
    return 0;
}

static void fk_sync_fb0(void)
{
    memcpy(fk_fb0, fk_screen, (size_t)vga_fb_pitch() * 4 * (size_t)vga_h);
}

static void fk_free(void)
{
    if (!ig_fake) return;
    kmfree(fk_reg); kmfree(fk_gtt); kmfree(fk_stolen_raw); kmfree(fk_fb0_raw); kmfree(fk_ap_raw);
    fk_reg = 0; fk_gtt = 0; fk_stolen_raw = fk_fb0_raw = fk_ap_raw = 0;
    fk_fwr = fk_fwm = 0; fk_nelsp = 0; fk_csb_w = 7;
}

static void fk_summary(char *out, int cap)
{
    ksnprintf(out, (size_t)cap, "%d BAD, %u flips latched, %u frames shown, %u commands (%u copies, %u fills, %u fences), %u GGTT flushes",
              fk_bad, fk_latched, fk_shown, fk_cmds, fk_blits, fk_fills, fk_fences, fk_tlb);
}
