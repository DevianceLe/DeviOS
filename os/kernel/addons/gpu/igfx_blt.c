/* igfx_blt.c -- the Gen9 blitter (BCS) in ring-buffer mode: the compositor's
 * rectangles copied from the composed scene (the core's back buffer, RAM) into the flip buffer
 * with XY_SRC_COPY_BLT, a fence through MI_FLUSH_DW's post-sync write, XY_COLOR_BLT for fills.
 * As gpu_eng.c's SDMA copies do for the Radeon, through the present hook's copy op.
 * Register numbers and command encodings from Linux's i915 (MIT, Intel; see igfx.h).
 * Part of intelgfx.c's unit.
 *
 * Start-up checks before it is used (any failure: the CPU copies, as without it):
 *   1. forcewake for the GT taken and acknowledged; the engine not in execlist mode;
 *   2. the ring takes a MI_FLUSH_DW with a fence and reaches it;
 *   3. a fill of the test area reads back right through the aperture;
 *   4. the snoop check: a RAM page written by the CPU and left in its caches, copied by the engine,
 *      reads back as written (else the CPU flushes the scene's lines before each copy). */

static uint32_t *ring_at(uint32_t off) { return g.ring_cpu + (off >> 2); }

static int fw_get(void)
{
    wr(FORCEWAKE_GT, MASKED_ON(1));
    uint64_t t0 = clock_us();
    while (!(rd(FORCEWAKE_ACK_GT) & 1)) {
        if (clock_us() - t0 > 50000) return -1;
        delay_us(10);
    }
    g.fw_held = 1;
    return 0;
}

static void fw_put(void)
{
    if (!g.fw_held) return;
    wr(FORCEWAKE_GT, MASKED_OFF(1));
    g.fw_held = 0;
}

/* room for n dwords before the end of the ring: the ring is idle at every frame's start, so a
 * wrap pads to the end with MI_NOOP and goes on from 0 */
static void ring_room(uint32_t n)
{
    if (g.tail + n * 4 <= IG_RING_SIZE - 8) return;
    while (g.tail < IG_RING_SIZE) { *ring_at(g.tail) = MI_NOOP; g.tail += 4; }
    g.tail = 0;
}

static void ring_emit(uint32_t v) { *ring_at(g.tail) = v; g.tail += 4; }

static void ring_kick(void)
{
    if (g.tail & 7) ring_emit(MI_NOOP);         /* the tail moves in qwords */
    __asm__ volatile ("mfence" ::: "memory");
    wr(RING_TAIL(BCS), g.tail & (IG_RING_SIZE - 1));
}

static void ring_fence(void)
{
    g.seqno++;
    ring_room(4);
    ring_emit(MI_FLUSH_DW | FLUSH_DW_STOREDW);
    ring_emit((g.misc_gtt + IG_MISC_STATUS) | FLUSH_DW_USE_GTT);
    ring_emit(0);
    ring_emit(g.seqno);
}

/* the engine has reached the last fence: 0, or -1 after 100 ms */
static int ring_wait(void)
{
    uint64_t t0 = clock_us();
    uint32_t want = g.tail & (IG_RING_SIZE - 1);
    for (;;) {
        if ((rd(RING_HEAD(BCS)) & HEAD_ADDR & (IG_RING_SIZE - 1)) == want && g.status_cpu[0] == g.seqno) return 0;
        if (clock_us() - t0 > 100000) return -1;
        __asm__ volatile ("pause");
    }
}

static void blt_report(const char *what)
{
    ii("blt failed: %s (head %08x tail %08x ctl %08x acthd %08x ipehr %08x ipeir %08x instdone %08x eir %08x fence %u of %u); the CPU copies",
       what, rd(RING_HEAD(BCS)), rd(RING_TAIL(BCS)), rd(RING_CTL(BCS)), rd(RING_ACTHD(BCS)), rd(RING_IPEHR(BCS)),
       rd(RING_IPEIR(BCS)), rd(RING_INSTDONE(BCS)), rd(RING_EIR(BCS)), g.status_cpu ? g.status_cpu[0] : 0, g.seqno);
}

static void ring_halt(void)
{
    wr(RING_MI_MODE(BCS), MASKED_ON(STOP_RING));
    uint64_t t0 = clock_us();
    while (!(rd(RING_MI_MODE(BCS)) & MODE_IDLE) && clock_us() - t0 < 10000) delay_us(10);
    wr(RING_CTL(BCS), 0);
    wr(RING_HEAD(BCS), 0);
    wr(RING_TAIL(BCS), 0);
}

static int ring_init(void)
{
    uint32_t ring = g.misc_gtt;
    uint32_t mode = rd(RING_MODE(BCS));
    if (mode & GFX_RUN_LIST_ENABLE) { ii("blt failed: the blitter is in execlist mode (GFX_MODE %08x)", mode); return -1; }
    ring_halt();
    wr(RING_HWSTAM(BCS), 0xFFFFFFFFu);           /* no interrupt status written into the status page */
    wr(RING_HWS_PGA(BCS), g.misc_gtt + IG_MISC_HWS);   /* and that page ours, not GGTT 0 (the framebuffer) */
    wr(RING_START(BCS), ring);
    wr(RING_CTL(BCS), ((IG_RING_SIZE - 4096) & RING_NR_PAGES) | RING_VALID);
    wr(RING_MI_MODE(BCS), MASKED_OFF(STOP_RING));
    uint32_t ctl = rd(RING_CTL(BCS)), start = rd(RING_START(BCS)), head = rd(RING_HEAD(BCS));
    if (!(ctl & RING_VALID) || start != ring || (head & HEAD_ADDR)) {
        ii("blt failed: the ring did not take its set-up (ctl %08x start %08x head %08x)", ctl, start, head);
        return -1;
    }
    g.tail = 0;
    return 0;
}

static void emit_copy(uint32_t dst, uint32_t dpitch, int dx, int dy, uint32_t src, uint32_t spitch, int sx, int sy, int w, int h)
{
    ring_room(10);
    ring_emit(XY_SRC_COPY_BLT);
    ring_emit(BLT_DEPTH_32 | BLT_ROP_SRC_COPY | dpitch);
    ring_emit((uint32_t)dy << 16 | (uint32_t)dx);
    ring_emit((uint32_t)(dy + h) << 16 | (uint32_t)(dx + w));
    ring_emit(dst);
    ring_emit(0);
    ring_emit((uint32_t)sy << 16 | (uint32_t)sx);
    ring_emit(spitch);
    ring_emit(src);
    ring_emit(0);
}

static void emit_fill(uint32_t dst, uint32_t pitch, int x, int y, int w, int h, uint32_t color)
{
    ring_room(8);
    ring_emit(XY_COLOR_BLT);
    ring_emit(BLT_DEPTH_32 | BLT_ROP_COLOR | pitch);
    ring_emit((uint32_t)y << 16 | (uint32_t)x);
    ring_emit((uint32_t)(y + h) << 16 | (uint32_t)(x + w));
    ring_emit(dst);
    ring_emit(0);
    ring_emit(color);
    ring_emit(MI_NOOP);
}

static void clflush_range(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64) __asm__ volatile ("clflush (%0)" : : "r"(a) : "memory");
}

/* the present hook's copy: one rectangle of the composed scene into a flip buffer; 0 = queued */
static int blt_copy(uint32_t dst_gtt, int x, int y, int w, int h)
{
    if (!g.blt_on || w <= 0 || h <= 0) return -1;
    if (g.blt_flush) {
        const uint32_t *s = vga_backbuf();
        for (int j = 0; j < h; j++) clflush_range(s + (size_t)(y + j) * (size_t)vga_w + (size_t)x, (size_t)w * 4);
    }
    if (!g.blt_queued) g.blt_us -= clock_us();
    emit_copy(dst_gtt, (uint32_t)vga_fb_pitch() * 4, x, y, IG_BB_GTT, (uint32_t)vga_w * 4, x, y, w, h);
    g.blt_queued++;
    g.blt_rects++;
    if (g.blt_queued % 64 == 0) ring_kick();     /* long frames: the engine starts early */
    return 0;
}

/* before a flip: the frame's copies done; < 0 = the engine failed (it is off from now on) */
static int blt_sync(void)
{
    if (!g.blt_queued) return 0;
    ring_fence();
    ring_kick();
    int r = ring_wait();
    g.blt_us += clock_us();
    g.blt_queued = 0;
    if (r) {
        g.blt_fails++;
        blt_report("a frame's copies did not finish within 100 ms");
        g.blt_on = 0;
        ring_halt();
        return -1;
    }
    g.blt_frames++;
    return 0;
}

/* a frame whose copies were started and not waited for (igfx_head.c, hl_end) is waited for before anything
 * new goes on the ring, so the ring is idle at the start of every batch, as ring_room expects; < 0 = the engine failed
 * (it is off from now on).  Nothing is pending on the test PC: there every frame is waited for in blt_sync. */
static int blt_idle(void)
{
    if (!g.blt_pending) return 0;
    g.blt_pending = 0;
    uint64_t t0 = clock_us();
    int r = ring_wait();
    uint64_t dt = clock_us() - t0;
    g.hl_wait_us += dt;
    if (dt > 20) g.hl_waits++;                   /* the copies were still running: the CPU waited */
    if (r) {
        g.blt_fails++;
        blt_report("a frame's copies did not finish within 100 ms");
        g.blt_on = 0;
        ring_halt();
        return -1;
    }
    g.blt_frames++;
    return 0;
}

/* ------------------------------------------------------------ gfxaccel
 * dv-compositor's fills and copies (kernel/gfxaccel.h) on the same ring: XY_COLOR_BLT and XY_SRC_COPY_BLT
 * into the scene (GGTT IG_BB_GTT, mapped for the present copies) and the pool (IG_POOL_GTT).  The engine
 * writes RAM uncached (PPAT 0), so the CPU writes back and drops the lines each rectangle covers before
 * the batch and drops them again after it (intel.gxaflush=0: not, once the test PC showed it sees our
 * caches both ways); the sources are flushed as the present's are (g.blt_flush).  The CPU waits for each
 * batch (no GXA_CAP_ASYNC): the lines at a rectangle's edge are shared with the CPU's own. */
static int ixa_pool_on, ixa_flush;
static void *ixa_pool;
static uint32_t ixa_pool_bytes, ixa_dw;
static struct { uint32_t *p; uint32_t pitch; int w, h; } ixa_dst[GXA_OPS_MAX];
static int ixa_n;
static uint32_t ixa_batches;

static int ixa_map(void *pool, uint32_t bytes)
{
    if (!g.blt_on || ((uint64_t)IG_POOL_GTT + bytes) >> 12 > g.gtt_entries || bytes > IG_POOL_MAX) return -1;
    gtt_map(IG_POOL_GTT, (uint64_t)(uintptr_t)pool, bytes);
    ixa_pool = pool;
    ixa_pool_bytes = bytes;
    ixa_pool_on = 1;
    ii("accel: the pool (%u MiB) at GGTT %08x", bytes >> 20, IG_POOL_GTT);
    return 0;
}

static void ixa_unmap(void)
{
    if (!ixa_pool_on) return;
    uint32_t n = ixa_pool_bytes >> 12;
    for (uint32_t i = 0; i < n; i++) gtt_set((IG_POOL_GTT >> 12) + i, 0);
    gtt_flush((IG_POOL_GTT >> 12) + n - 1);
    ixa_pool_on = 0;
}

/* a surface's GGTT address, its pitch in bytes and the CPU's pointer to its pixel (0, 0) */
static uint32_t ixa_base(const struct gxa_surf *s, uint32_t *pitch, uint32_t **cpu)
{
    if (s->mem == GXA_SCENE) { *pitch = (uint32_t)vga_w * 4u; *cpu = (uint32_t *)(uintptr_t)vga_backbuf(); return IG_BB_GTT; }
    if (!ixa_pool_on) return 0;
    *pitch = s->pitch * 4u;
    *cpu = (uint32_t *)((uint8_t *)ixa_pool + s->off);
    return IG_POOL_GTT + s->off;
}

static void ixa_lines(uint32_t *p, uint32_t pitch, int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++) clflush_range((uint8_t *)p + (size_t)(y + j) * pitch + (size_t)x * 4, (size_t)w * 4);
}

static int ixa_note_dst(uint32_t *cpu, uint32_t pitch, int x, int y, int w, int h)
{
    if (ixa_n >= GXA_OPS_MAX) return -1;
    if (ixa_flush) ixa_lines(cpu, pitch, x, y, w, h);
    ixa_dst[ixa_n].p = (uint32_t *)((uint8_t *)cpu + (size_t)y * pitch + (size_t)x * 4);
    ixa_dst[ixa_n].pitch = pitch; ixa_dst[ixa_n].w = w; ixa_dst[ixa_n].h = h;
    ixa_n++;
    return 0;
}

static int ixa_fill(const struct gxa_surf *d, int x, int y, int w, int h, uint32_t color)
{
    uint32_t pitch, *cpu;
    if (!ixa_dw && blt_idle() < 0) return -1;            /* the last frame's copies first */
    if (!g.blt_on || ixa_dw + 8 > 3000) return -1;
    uint32_t b = ixa_base(d, &pitch, &cpu);
    if (!b || ixa_note_dst(cpu, pitch, x, y, w, h)) return -1;
    if (!ixa_dw) g.blt_us -= clock_us();
    emit_fill(b, pitch, x, y, w, h, color);
    ixa_dw += 8;
    return 0;
}

static int ixa_copy(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int h)
{
    uint32_t dp, sp, *dc, *sc;
    if (!ixa_dw && blt_idle() < 0) return -1;            /* the last frame's copies first */
    if (!g.blt_on || ixa_dw + 10 > 3000) return -1;
    uint32_t db = ixa_base(d, &dp, &dc), sb = ixa_base(s, &sp, &sc);
    if (!db || !sb || ixa_note_dst(dc, dp, dx, dy, w, h)) return -1;
    if (g.blt_flush) ixa_lines(sc, sp, sx, sy, w, h);
    if (!ixa_dw) g.blt_us -= clock_us();
    emit_copy(db, dp, dx, dy, sb, sp, sx, sy, w, h);
    ixa_dw += 10;
    return 0;
}

static int ixa_kick(void)
{
    __asm__ volatile ("mfence" ::: "memory");
    ring_fence();
    ring_kick();
    return 0;
}

static int ixa_wait(void)
{
    int r = ring_wait();
    g.blt_us += clock_us();
    ixa_dw = 0;
    if (r) {
        g.blt_fails++;
        blt_report("a batch of the compositor's did not finish within 100 ms");
        g.blt_on = 0;
        ring_halt();
        ixa_n = 0;
        return -1;
    }
    if (ixa_flush)                               /* what the CPU may have fetched meanwhile is old */
        for (int i = 0; i < ixa_n; i++) ixa_lines(ixa_dst[i].p, ixa_dst[i].pitch, 0, 0, ixa_dst[i].w, ixa_dst[i].h);
    __asm__ volatile ("mfence" ::: "memory");
    ixa_n = 0;
    ixa_batches++;
    return 0;
}

static const struct gxa_engine ixa_engine = {
    "intel-blt", GXA_CAP_FILL | GXA_CAP_COPY, IG_POOL_MAX, ixa_map, ixa_unmap, ixa_fill, ixa_copy, ixa_kick, ixa_wait
};

/* after the blitter's start-up checks passed; intel.accel=0 keeps dv-compositor's work on the CPU */
static void ixa_start(void)
{
    if (!ig_flag("accel", 1)) { ii("accel: off (intel.accel=0)"); return; }
    if (ig_fail_here("accel")) return;
    ixa_flush = ig_flag("gxaflush", 1);
    if (g.headless) {                            /* the write check (blt_write_check) decides */
        if (!g.blt_wcoh && ig_flag("accel", -1) != 1) {
            ii("accel: off: the CPU's caches do not see what the engine writes, so every batch would need its lines written back and dropped,"
               " which costs the CPU more than the copies (intel.accel=1: the engine all the same, with the flushes)");
            return;
        }
        ixa_flush = ig_flag("gxaflush", g.blt_wcoh ? 0 : 1);
        if (!ixa_flush) ii("accel: the CPU's caches see what the engine writes: no lines are flushed around a batch");
    }
    ixa_dw = 0;
    ixa_n = 0;
    gxa_register(&ixa_engine, ig_self);
}

/* ------------------------------------------------------------ start-up checks */
/* the write check.  A RAM page whose first half the CPU holds written (dirty lines) and whose second half it
 * holds read (clean lines) is filled by the engine; if the CPU then reads the fill everywhere without flushing anything,
 * the engine's writes reach the CPU's caches, and dv-compositor's batches need no lines flushed around them (which costs
 * more CPU than the copies:  g.blt_wcoh = 1 then.  Headless only (the test PC keeps its
 * flushes, intel.gxaflush, as it was shipped; it is the same GPU, so the test PC's answer holds for it). */
static int blt_write_check(void)
{
    void *raw = kmalloc(8192);
    g.blt_wcoh = 0;
    if (!raw) return 0;
    volatile uint32_t *tr = (volatile uint32_t *)(((uintptr_t)raw + 4095) & ~(uintptr_t)4095);
    for (int i = 0; i < 1024; i++) tr[i] = 0x22222222u;
    clflush_range((const void *)tr, 4096);
    __asm__ volatile ("mfence" ::: "memory");
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) tr[i] = 0x33333333u;              /* dirty in the CPU's caches */
    for (int i = 512; i < 1024; i++) sum += tr[i];                   /* clean in them */
    gtt_map(IG_TEST_GTT, (uint64_t)(uintptr_t)tr, 4096);
    emit_fill(IG_TEST_GTT, 1024, 0, 0, 256, 4, 0x00C0FFEEu);
    ring_fence();
    ring_kick();
    int r = ring_wait(), dirty = 0, clean = 0;
    for (int i = 0; i < 512; i++) dirty += tr[i] == 0x00C0FFEEu;
    for (int i = 512; i < 1024; i++) clean += tr[i] == 0x00C0FFEEu;
    gtt_set(IG_TEST_GTT >> 12, 0);
    gtt_flush(IG_TEST_GTT >> 12);
    clflush_range((const void *)tr, 4096);                           /* nothing of it is written back later */
    __asm__ volatile ("mfence" ::: "memory");
    kmfree(raw);
    if (r) { blt_report("the write check's fill did not finish"); return -1; }
    g.blt_wcoh = dirty == 512 && clean == 512 && !ig_fail_is("coherence");
    (void)sum;
    ii("blt: write check: the CPU %s what the engine writes (new words: %d of 512 in lines it had written, %d of 512 in lines it had read)",
       g.blt_wcoh ? "sees" : "does NOT see", dirty, clean);
    return 0;
}

/* a fill of the test area (256 pixels x 16 rows in the misc pages) reads back: 0, 1 = it read back wrong, -1 = the ring
 * did not finish */
static int chk_fill(uint32_t color)
{
    volatile uint32_t *tc = (volatile uint32_t *)(g.misc_cpu + IG_MISC_TEST);
    for (int i = 0; i < 4096; i++) tc[i] = 0;
    __asm__ volatile ("mfence" ::: "memory");
    emit_fill(g.misc_gtt + IG_MISC_TEST, 1024, 0, 0, 256, 16, color);
    ring_fence();
    ring_kick();
    if (ring_wait()) return -1;
    int bad = 0;
    for (int i = 0; i < 4096; i++) bad += tc[i] != color;
    return bad ? 1 : 0;
}

/* the snoop check: memory holds A, the CPU's caches B; the engine copies the page into the test area.  The words it
 * copied new (B), *oldv those it copied old (A); -1 = the ring did not finish (or no memory: *oldv = -1) */
static int chk_snoop(int *oldv)
{
    volatile uint32_t *tc = (volatile uint32_t *)(g.misc_cpu + IG_MISC_TEST);
    *oldv = -1;
    if (!g.test_ram) g.test_ram = kmalloc(8192);
    if (!g.test_ram) return -1;
    uint32_t *tr = (uint32_t *)(((uintptr_t)g.test_ram + 4095) & ~(uintptr_t)4095);
    for (int i = 0; i < 1024; i++) tr[i] = 0x11111111u;
    clflush_range(tr, 4096);
    __asm__ volatile ("mfence" ::: "memory");
    for (int i = 0; i < 1024; i++) tr[i] = 0xA5000000u + (uint32_t)i;
    gtt_map(IG_TEST_GTT, (uint64_t)(uintptr_t)tr, 4096);
    emit_copy(g.misc_gtt + IG_MISC_TEST, 1024, 0, 0, IG_TEST_GTT, 1024, 0, 0, 256, 4);
    ring_fence();
    ring_kick();
    int r = ring_wait();
    int newv = 0;
    *oldv = 0;
    for (int i = 0; i < 1024; i++) { newv += tc[i] == 0xA5000000u + (uint32_t)i; *oldv += tc[i] == 0x11111111u; }
    gtt_set(IG_TEST_GTT >> 12, 0);
    gtt_flush(IG_TEST_GTT >> 12);
    return r ? -1 : newv;
}

/* the ring's tail round to its start: MI_NOOPs to the end, which the engine reads, so the next commands go into lines it
 * has read before.  0, or -1 when the engine did not get there within 100 ms */
static int ring_lap(void)
{
    if (!g.tail) {                               /* at the start already: one step first, or the lap would be empty */
        ring_emit(MI_NOOP);
        ring_emit(MI_NOOP);
        ring_kick();
        if (ring_wait()) return -1;
    }
    while (g.tail < IG_RING_SIZE) ring_emit(MI_NOOP);
    g.tail = 0;
    ring_kick();
    return ring_wait();
}

/* the engine through the LLC, headless only.
 * WHY.  the test PC and the test PC (no monitor) logged "write check: the CPU does NOT see what the engine writes (new
 * words: 0 of 512 ..., 0 of 512 ...)": PPAT entry 0 (the GGTT's only entry: a GGTT PTE has no PAT bits on gen8-gen11) is
 * uncached, as blt_start sets it for the display engine, which reads memory and never the LLC.  An uncached write of the
 * engine goes to memory and leaves the CPU's cached copy of the line as it was, so dv-compositor's batches into the scene
 * would need every line written back and dropped around them (the CPU cost that keeps gfxaccel off there).  Without a
 * monitor nothing scans out, so nothing needs the engine's writes in memory: PPAT entry 0 becomes write-back in the LLC,
 * i915's own entry 0 for the GGTT (GEN8_PPAT_WB | GEN8_PPAT_LLC, bdw_setup_private_ppat).  The LLC is shared and inclusive,
 * so the CPU's caches see what the engine writes there, as i915 relies on for every object it maps through the GGTT on
 * these chips. CHECKED before it stays (else entry 0 is uncached again and everything goes on as the checks before proved):
 *   - two laps of the ring, a fence between them: the commands after them replace ring lines the engine read through the
 *     LLC, written by the CPU through its write-combined mapping of the stand-in (a stale line would run the old fence);
 *   - a fill of the test area read back through that mapping (the CPU's uncached reads see the engine's LLC lines);
 *   - the snoop check's copy reads the CPU's dirty lines new; the write check sees all 1024 words new.
 * intel.llc=0 leaves entry 0 uncached; intel.fail=llc fails the try on purpose (the way back). */
#define PPAT_WB_LLC 0x07u

static int blt_llc_try(void)
{
    if (!g.headless || g.blt_wcoh || !ig_flag("ppat", 1)) return 0;
    if (!ig_flag("llc", 1)) { ii("blt: llc: not tried (intel.llc=0): the engine's memory stays uncached"); return 0; }
    uint32_t uc = rd(PRIVATE_PAT_LO);
    const char *why = 0;
    wr(PRIVATE_PAT_LO, (uc & ~0xFFu) | PPAT_WB_LLC);
    wr(GFX_FLSH_CNTL, 1);
    g.pat_set = 1;                               /* blt_unpat puts the firmware's entries back (g.pat_lo) */
    int r = ring_lap();
    if (!r) { ring_fence(); ring_kick(); r = ring_wait(); }
    if (!r) r = ring_lap();
    if (r) why = "the ring stopped";
    if (!why) {
        int f = chk_fill(0x005A1A5Au);
        if (f < 0) r = -1;
        if (f) why = f < 0 ? "the ring stopped" : "a fill read back wrong through the CPU's mapping";
    }
    if (!why) {
        int oldv, newv = chk_snoop(&oldv);
        if (newv < 0 && oldv >= 0) r = -1;
        if (newv != 1024) why = newv < 0 ? (oldv < 0 ? "no memory for the copy check" : "the ring stopped") : "a copy read old words";
    }
    if (!why) {
        if (blt_write_check() < 0) { why = "the ring stopped"; r = -1; }
        else if (!g.blt_wcoh) why = "the CPU still does not see what the engine writes";
    }
    if (!why && ig_fail_here("llc")) { why = "deliberate failure (intel.fail=llc)"; g.blt_wcoh = 0; }
    if (!why) {
        g.blt_llc = 1;
        g.blt_flush = 0;
        ii("blt: llc: on: PPAT entry 0 write-back in the LLC (%02x, i915's own; was %02x): no monitor reads the engine's writes from "
           "memory, and the CPU's caches see them, so nothing is flushed around a batch", PPAT_WB_LLC, uc & 0xFF);
        return 0;
    }
    /* back to uncached, as the checks before proved; nothing the engine left in the LLC in the misc pages is read later */
    g.blt_wcoh = 0;
    wr(PRIVATE_PAT_LO, uc);
    wr(GFX_FLSH_CNTL, 1);
    clflush_range(g.misc_cpu, IG_MISC_SIZE);
    __asm__ volatile ("mfence" ::: "memory");
    if (r) ring_halt();
    if (!r || ring_init() == 0) {
        ring_fence();
        ring_kick();
        if (ring_wait() == 0) {
            ii("blt: llc: off: %s; PPAT entry 0 is uncached again (%02x) and the engine runs as before", why, uc & 0xFF);
            return 0;
        }
    }
    blt_report("the ring did not come back after the LLC try");
    return -1;
}

static int blt_checks(void)
{
    /* the ring reaches a fence */
    uint64_t t0 = clock_us();
    ring_fence();
    ring_kick();
    if (ring_wait()) { blt_report("the ring did not reach its first fence"); return -1; }
    ii("blt: ring on at GGTT %08x, first fence in %llu us", g.misc_gtt, (unsigned long long)(clock_us() - t0));
    /* a fill reads back */
    int f = chk_fill(0x00C0FFEEu);
    if (f < 0) { blt_report("a fill did not finish"); return -1; }
    if (f || ig_fail_here("blt")) { blt_report(f ? "a fill read back wrong" : "deliberate failure"); return -1; }
    /* the snoop check: memory holds A, the CPU's caches B; the engine copies the page */
    int oldv, newv = chk_snoop(&oldv);
    if (newv < 0 && oldv < 0) { ii("blt failed: no memory for the snoop check"); return -1; }
    if (newv < 0) { blt_report("the snoop check's copy did not finish"); return -1; }
    if (newv == 1024) g.blt_flush = 0;
    else if (oldv + newv == 1024) g.blt_flush = 1;
    else { blt_report("the snoop check's copy read back neither old nor new words"); return -1; }
    ii("blt: fill and copy check out; the engine %s the CPU's caches (%d of 1024 words new)%s", g.blt_flush ? "does NOT see" : "sees",
       newv, g.blt_flush ? ": the CPU flushes the scene's lines before each copy" : "");
    if (ig_flag("bltflush", 0) && !g.blt_flush) { g.blt_flush = 1; ii("blt: flushing anyway (intel.bltflush=1)"); }
    if (g.headless && blt_write_check() == 0) {          /* its ring stopping fails nothing here, as before */
        if (blt_llc_try() < 0) return -1;
        if (g.blt_llc && ig_flag("bltflush", 0)) g.blt_flush = 1;
    }
    return 0;
}

static void blt_unpat(void)
{
    if (!g.pat_set) return;
    wr(PRIVATE_PAT_LO, g.pat_lo);
    g.pat_set = 0;
}

static int blt_start(void)
{
    const uint32_t *bb = vga_backbuf();
    uint32_t bbsize = (uint32_t)vga_w * (uint32_t)vga_h * 4;
    if ((uintptr_t)bb & 4095) { ii("blt failed: the core's back buffer is not page-aligned"); return -1; }
    if (((uint64_t)IG_BB_GTT + bbsize) >> 12 > g.gtt_entries) { ii("blt failed: the GGTT is too small (%u entries)", g.gtt_entries); return -1; }
    g.ring_cpu = (uint32_t *)g.misc_cpu;
    g.status_cpu = (volatile uint32_t *)(g.misc_cpu + IG_MISC_STATUS);
    g.status_cpu[0] = 0;
    g.seqno = 0;
    if (fw_get()) { ii("blt failed: the GT did not acknowledge forcewake (ack %08x)", rd(FORCEWAKE_ACK_GT)); return -1; }
    /* the engine's accesses through the GGTT use PPAT entry 0: uncached, so what it writes into a flip buffer is in
     * memory for the display engine (which does not look into the LLC); the snoop check then tells whether its
     * reads of the scene see the CPU's caches.  intel.ppat=0 keeps the firmware's entry. */
    g.pat_lo = rd(PRIVATE_PAT_LO);
    if (ig_flag("ppat", 1) && (g.pat_lo & 0xFF)) {
        wr(PRIVATE_PAT_LO, g.pat_lo & ~0xFFu);
        g.pat_set = 1;
        ii("blt: PPAT entry 0 set to uncached (was %02x)", g.pat_lo & 0xFF);
    }
    if (ring_init()) { blt_unpat(); fw_put(); return -1; }
    if (blt_checks()) { ring_halt(); blt_unpat(); fw_put(); kmfree(g.test_ram); g.test_ram = 0; return -1; }
    gtt_map(IG_BB_GTT, (uint64_t)(uintptr_t)bb, bbsize);
    g.bb_mapped = 1;
    g.blt_on = 1;
    ii("blt: on: the compositor's rectangles go to the flip buffers through the blitter (the scene at GGTT %08x)", IG_BB_GTT);
    ixa_start();
    return 0;
}

static void blt_stop(void)
{
    if (g.blt_on) blt_idle();
    gxa_unregister(&ixa_engine);
    if (g.blt_on && g.blt_queued) blt_sync();
    if (g.fw_held) {
        if (g.blt_on) { ring_fence(); ring_kick(); ring_wait(); }
        ring_halt();
        blt_unpat();
        fw_put();
    }
    g.blt_on = 0;
    g.blt_llc = 0;
    if (g.bb_mapped) {
        uint32_t n = ((uint32_t)vga_w * (uint32_t)vga_h * 4 + 4095) >> 12;
        for (uint32_t i = 0; i < n; i++) gtt_set((IG_BB_GTT >> 12) + i, 0);
        gtt_flush((IG_BB_GTT >> 12) + n - 1);
        g.bb_mapped = 0;
    }
    kmfree(g.test_ram);
    g.test_ram = 0;
}
