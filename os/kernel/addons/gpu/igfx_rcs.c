/* igfx_rcs.c -- intel-drm: the Gen9 render engine (RCS) in execlist mode, for programs that draw
 * with this GPU through Linux's i915 interface (igfx_drm.c).  Part of intelgfx.c's unit.
 *
 * What it does:
 *   - forcewake for the render domain (the blitter holds the GT domain already), a render-engine reset to
 *     start from a known state, the PPAT entries 1-7 as i915 sets them (entry 0 stays the blitter's), the MOCS
 *     table, Gen9/Coffee Lake's GT and engine workarounds and the register whitelist (i915's lists);
 *   - execlists: GFX_MODE run-list enable, the engine's status page, the context status buffer;
 *   - a logical ring context per GEM context: the PPHWSP and 22 pages of image, a 16 KiB ring, both in the
 *     GGTT from 512 MiB up (slots of 128 KiB); its register state is i915's gen9 RCS list, PDP0 = the PML4
 *     of the program's PPGTT (48-bit, 4 levels); the first run inhibits the engine context's restore (no
 *     golden image) and the context's workarounds and the MOCS table go into its ring first;
 *   - one job at a time on the engine: a job waits until the one before is done and the engine idle
 *     (the context status buffer says ACTIVE_IDLE), then goes into its context's ring and through ELSP;
 *   - each job ends with a PIPE_CONTROL that writes its number into the status page (the fence);
 *   - a job that runs longer than intel.hang_ms (4000) is a hang: the render engine is reset, the job and its
 *     context are lost (the context is banned, i915's GET_RESET_STATS says so), the next job runs.
 * Everything polls with limits: no interrupts.
 *
 * Borrowed:  The code is our own.  Not for the public
 * repository unmarked. */

#define RCS                 0x2000u
#define RING_ELSP(b)        ((b) + 0x230u)
#define RING_CTX_CTRL(b)    ((b) + 0x244u)
#define RING_CSB_BUF(b, i)  ((b) + 0x370u + (uint32_t)(i) * 8u)
#define RING_CSB_PTR(b)     ((b) + 0x3A0u)
#define RING_RESET_CTL(b)   ((b) + 0xD0u)
#define   RESET_REQUEST       (1u << 0)
#define   RESET_READY         (1u << 1)
#define RING_NOPID(b)       ((b) + 0x94u)
#define RING_NONPRIV(b, i)  ((b) + 0x4D0u + (uint32_t)(i) * 4u)
#define RING_TIMESTAMP_LO   0x2358u
#define RING_TIMESTAMP_HI   0x235Cu
#define GEN6_GDRST          0x941Cu
#define   GRDOM_RENDER        (1u << 1)
#define FW_RENDER           0xA278u
#define FW_RENDER_ACK       0x0D84u
#define FW_MEDIA            0xA270u           /* gen9: GDRST and UCGCTL4 (0x9400-0x97ff) are render and media registers */
#define FW_MEDIA_ACK        0x0D88u
#define CSB_ENTRIES         6u
#define CSB_ACTIVE_IDLE     (1u << 3)

#define MI_INSTR(op, f)     (((uint32_t)(op) << 23) | (uint32_t)(f))
#define MI_ARB_ON_OFF       MI_INSTR(0x08, 0)
#define   MI_ARB_ENABLE       1u
#define MI_ARB_CHECK        MI_INSTR(0x05, 0)
#define MI_USER_INTERRUPT   MI_INSTR(0x02, 0)
#define MI_BB_END           MI_INSTR(0x0A, 0)
#define MI_LRI(n)           MI_INSTR(0x22, 2 * (n) - 1)
#define   MI_LRI_POSTED       (1u << 12)
#define MI_BB_START_GEN8    MI_INSTR(0x31, 1)
#define   MI_BB_PPGTT         (1u << 8)
#define MI_STORE_DW_IMM     MI_INSTR(0x20, 2)
#define   MI_USE_GGTT_BIT     (1u << 22)
#define PIPE_CONTROL6       ((3u << 29) | (3u << 27) | (2u << 24) | 4u)
#define   PC_FLUSH_L3         (1u << 27)
#define   PC_GLOBAL_GTT       (1u << 24)
#define   PC_STORE_INDEX      (1u << 21)
#define   PC_CS_STALL         (1u << 20)
#define   PC_TLB_INV          (1u << 18)
#define   PC_QW_WRITE         (1u << 14)
#define   PC_RT_FLUSH         (1u << 12)
#define   PC_INSTR_INV        (1u << 11)
#define   PC_TEX_INV          (1u << 10)
#define   PC_FLUSH_EN         (1u << 7)
#define   PC_DC_FLUSH         (1u << 5)
#define   PC_VF_INV           (1u << 4)
#define   PC_CONST_INV        (1u << 3)
#define   PC_STATE_INV        (1u << 2)
#define   PC_DEPTH_FLUSH      (1u << 0)

/* the GGTT space of this part: slot 0 the engine's status page, slots 1.. one context each */
#define RCS_GTT_BASE        0x20000000u
#define RCS_SLOT_SIZE       0x20000u
#define RCS_SLOTS           1024
#define RCS_GTT_SLOT(i)     (RCS_GTT_BASE + (uint32_t)(i) * RCS_SLOT_SIZE)
#define RCS_IMG_PAGES       24      /* PPHWSP + 22 pages of image (GEN9_LR_CONTEXT_RENDER_SIZE) + a red zone */
#define RCS_RING_PAGES      4
#define RCS_RING_SIZE       (RCS_RING_PAGES * 4096u)
#define RCS_HWS_SEQ         0x100u  /* byte offset of the fence in the engine's status page (8-byte aligned) */
#define RCS_PPHWSP_SCRATCH  0xD0u   /* LRC_PPHWSP_SCRATCH_ADDR: the invalidate's harmless write */

/* the context image's register state (page 1), dword indexes (intel_lrc_reg.h) */
#define CTX_CONTEXT_CONTROL 0x03
#define CTX_TIMESTAMP       0x23
#define CTX_BB_PER_CTX_PTR  0x19
#define CTX_INDIRECT_CTX    0x1B
#define CTX_INDIRECT_OFF    0x1D
#define GEN9_INDIRECT_CTX_OFFSET_DEFAULT 0x26u
#define RCS_WABB_GTT        (RCS_GTT_SLOT(0) + 0x1000u)   /* the restore-time batch: one page, every context's */
#define RCS_HWS_L3SAVE      0x300u  /* GEN8_L3SQCREG4 kept in the status page while the coherent-L3 flush runs */
#define CTX_RING_HEAD       0x05
#define CTX_RING_TAIL       0x07
#define CTX_RING_START      0x09
#define CTX_RING_CTL        0x0B
#define CTX_PDP0_UDW        0x31
#define CTX_PDP0_LDW        0x33
#define CTX_R_PWR_CLK       0x43
#define CTX_MI_MODE         0x55
#define CTX_BB_OFF          0x65

struct rcs_ctx {
    int slot;
    uint64_t img[RCS_IMG_PAGES];
    uint64_t ring[RCS_RING_PAGES];
    uint32_t tail;
    uint64_t pml4;
    int first;                          /* never ran: the engine context is not restored, workarounds go in first */
    int settle;                         /* ran once: its saved image gets the restore inhibit cleared */
    int lost;                           /* it hung the engine */
    int gold;                           /* it started from the golden image */
    int wabb;                           /* its image runs the restore-time batch (the ring does not repeat it) */
};

static struct {
    int on, tried, fw_render, fw_gt, fw_media;
    int tlb_dirty;                                      /* a PPGTT changed since the last job: the TLBs go first */
    uint32_t tlb_invs;
    const char *why;                    /* why it is off */
    uint64_t hwsp;                      /* the engine's status page (physical) */
    uint64_t *saved_pte;                /* the GGTT entries of our range before us */
    uint8_t slot_used[RCS_SLOTS];
    uint64_t seq_sub, seq_done;         /* jobs submitted, jobs seen done */
    uint64_t sub_us;                    /* when the newest job went in */
    uint32_t csb_at_sub;
    struct rcs_ctx *cur;                /* the context of the newest job */
    uint32_t jobs, hangs, resets, idle_waits;
    int reset_idle;                     /* idle since a reset: no job on the engine, nothing in its status buffer */
    uint64_t busy_us;
    uint32_t pat_lo, pat_hi;            /* the PPAT before us */
    int pat_set;
    uint32_t hang_ms;
    int csb_bad;                        /* times the status buffer did not say idle after a finished job */
    uint64_t gold[RCS_IMG_PAGES];       /* the golden image: a context saved after gen9's null render state (0: none) */
    int gold_ok;                        /* new contexts start from it (i915's engine->default_state) */
    uint64_t wabb;                      /* the page of the restore-time batch (INDIRECT_CTX), at RCS_WABB_GTT; 0: none */
    uint32_t wabb_dw;                   /* its length in dwords (whole cache lines) */
    uint32_t rpcs;                      /* R_PWR_CLK_STATE of every context: the slices and EUs it asks to be powered */
} R;

static void rcs_flush(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64) __asm__ volatile ("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile ("mfence" ::: "memory");
}

static volatile uint32_t *rcs_hwsp(void) { return (volatile uint32_t *)(uintptr_t)R.hwsp; }

/* the newest fence the engine wrote (the CPU's line dropped first: the engine writes memory past the CPU's caches) */
static uint32_t rcs_hw_seq(void)
{
    volatile uint32_t *s = rcs_hwsp() + RCS_HWS_SEQ / 4;
    rcs_flush((const void *)s, 8);
    return *s;
}

static int rcs_seq_done(uint64_t seq)
{
    if (!seq || seq <= R.seq_done) return 1;
    if (!R.on) return 1;                                /* the engine went: nothing will run any more */
    uint32_t hw = rcs_hw_seq();
    uint64_t done = (R.seq_sub & ~0xFFFFFFFFull) | hw;
    if (done > R.seq_sub) done -= 1ull << 32;
    if (done > R.seq_done) R.seq_done = done;
    return seq <= R.seq_done;
}

/* forcewake for the render domain (and the GT domain when the blitter does not hold it) */
static int fw_domain(uint32_t reg, uint32_t ack)
{
    wr(reg, MASKED_ON(1));
    uint64_t t0 = clock_us();
    while (!(rd(ack) & 1)) {
        if (clock_us() - t0 > 50000) return -1;
        delay_us(10);
    }
    return 0;
}

static int rcs_fw_get(void)
{
    if (!R.fw_render) {
        if (fw_domain(FW_RENDER, FW_RENDER_ACK)) return -1;
        R.fw_render = 1;
    }
    if (!R.fw_media) {
        if (fw_domain(FW_MEDIA, FW_MEDIA_ACK)) return -1;
        R.fw_media = 1;
    }
    if (!g.fw_held && !R.fw_gt) {
        if (fw_domain(FORCEWAKE_GT, FORCEWAKE_ACK_GT)) return -1;
        R.fw_gt = 1;
    }
    return 0;
}

static void rcs_fw_put(void)
{
    if (R.fw_render) wr(FW_RENDER, MASKED_OFF(1));
    if (R.fw_media) wr(FW_MEDIA, MASKED_OFF(1));
    if (R.fw_gt && !g.fw_held) wr(FORCEWAKE_GT, MASKED_OFF(1));
    R.fw_render = R.fw_gt = R.fw_media = 0;
}

/* ------------------------------------------------------------ workarounds, MOCS, whitelist (i915 v6.12's lists) */
struct rcs_wa { uint32_t reg, set, clr; };
/* GT (cfl_gt_workarounds_init): read, clear, set */
static const struct rcs_wa rcs_gt_wa[] = {
    { 0x4090, 1u << 25, 0 },                            /* GAM_ECOCHK: BDW_DISABLE_HDC_INVALIDATION */
    { 0x4DDC, (1u << 31) | (1u << 27), 0 },             /* MMCD_MISC_CTRL: PCLA, HOTSPOT_EN (LLC) */
    { 0x940C, 1u << 14, 0 },                            /* GEN7_UCGCTL4: EU GA unit clock gating off */
    { 0x4AB0, 1u << 18, 0 },                            /* GEN9_GAMT_ECO_REG_RW_IA: in-place decompression */
};
/* the render engine (rcs_engine_wa_init, Gen9 parts); masked registers carry their mask in clr = 0xFFFFFFFF */
static const struct rcs_wa rcs_eng_wa[] = {
    { 0x20E0, MASKED_ON(1u << 14), 0xFFFFFFFFu },        /* GEN7_FF_SLICE_CS_CHICKEN1: FFSC per-context preempt ctrl */
    { 0xB004, 1u << 7, 0 },                             /* GEN8_GARBCNTL: GAPS TSV credit fix */
    { 0x20D4, MASKED_ON(1u << 2), 0xFFFFFFFFu },         /* GEN9_CSFE_CHICKEN1_RCS: GPGPU sync switch off */
    { 0xB11C, 1u << 2, 1u << 8 },                       /* BDW_SCRATCH1: SLA retry timer; GEN9_SCRATCH1: no eviction fix */
    { 0xB118, 1u << 21, 1u << 22 },                     /* GEN8_L3SQCREG4: flush coherent lines; no non-IA atomics */
    { 0xB008, 0, 1u << 0 },                             /* GEN9_SCRATCH_LNCF1: no non-IA coherent atomics */
};
/* the context's (cfl_ctx_workarounds_init): masked writes, emitted by LRI at a context's first job */
static const uint32_t rcs_ctx_wa[][2] = {
    { 0x7014, (0x2100u << 16) | 0x2100u },              /* COMMON_SLICE_CHICKEN2: PBE hash, SBE replay buffer opt. off */
    { 0xE194, (0x114u << 16) | 0x114u },                /* GEN9_HALF_SLICE_CHICKEN7: sampler hash, YV12 fix, GPGPU preempt */
    { 0xE4F0, (0x8100u << 16) | 0x8100u },              /* GEN8_ROW_CHICKEN: flow control, partial shootdown off */
    { 0x7004, (0x42u << 16) | 0x42u },                  /* CACHE_MODE_1: 4x4 STC opt. off, partial resolve in VC off */
    { 0xE188, (0x8u << 16) | 0x0u },                    /* GEN9_HALF_SLICE_CHICKEN5: CCS TLB prefetch off */
    { 0x7300, (0x8030u << 16) | 0x8030u },              /* HDC_CHICKEN0: context save/restore and HDC non-coherent */
    { 0xE184, (0x2u << 16) | 0x2u },                    /* GEN8_HALF_SLICE_CHICKEN3: sampler power bypass off */
    { 0xE180, (0x2000u << 16) | 0x2000u },              /* HALF_SLICE_CHICKEN2: ST PO off */
    { 0x2580, (0x7u << 16) | 0x4u },                    /* GEN8_CS_CHICKEN1: 3D object-level preempt off, GPGPU command level */
    { 0xE100, (0x10u << 16) | 0x10u },                  /* GEN8_HALF_SLICE_CHICKEN1: SBE SS cache dispatch port sharing off */
};
/* registers a program's batch may write (gen9 + cfl whitelists); the rest of the 12 slots point at RING_NOPID */
static const uint32_t rcs_white[] = {
    0x2248, 0x2580, 0x7304, 0x7014, 0x2348u | (1u << 28) | (1u << 0),
};
/* MOCS (intel_mocs.c, skl_mocs_table): 0 uncached, 1 as the page table says, 2 write-back in LLC/eLLC; unused = 1 */
static uint32_t mocs_ctl(int i) { return i == 0 ? 0x09u : i == 2 ? 0x3Bu : 0x30u; }
static uint32_t mocs_l3(int i) { return i == 0 ? 0x10u : 0x30u; }

static void rcs_apply_engine(void)
{
    for (size_t i = 0; i < sizeof rcs_gt_wa / sizeof *rcs_gt_wa; i++)
        wr(rcs_gt_wa[i].reg, (rd(rcs_gt_wa[i].reg) & ~rcs_gt_wa[i].clr) | rcs_gt_wa[i].set);
    for (size_t i = 0; i < sizeof rcs_eng_wa / sizeof *rcs_eng_wa; i++) {
        const struct rcs_wa *w = &rcs_eng_wa[i];
        wr(w->reg, w->clr == 0xFFFFFFFFu ? w->set : (rd(w->reg) & ~w->clr) | w->set);
    }
    for (int i = 0; i < 12; i++)
        wr(RING_NONPRIV(RCS, i), i < (int)(sizeof rcs_white / sizeof *rcs_white) ? rcs_white[i] : RING_NOPID(RCS));
    for (int i = 0; i < 63; i++) wr(0xC800u + (uint32_t)i * 4, mocs_ctl(i));
    for (int i = 0; i < 32; i++) wr(0xB020u + (uint32_t)i * 4, mocs_l3(2 * i) | mocs_l3(2 * i + 1) << 16);
}

/* PPAT entries 1-7 as i915 sets them (bdw_setup_private_ppat); entry 0 stays what the blitter needs */
#define PPAT_I915_LO 0x000A0900u      /* 1 WC LLC/eLLC, 2 WT LLC/eLLC, 3 UC (entry 0 kept) */
#define PPAT_I915_HI 0x3B2B1B0Bu      /* 4-7 WB LLC/eLLC, age 0-3 */
static void rcs_ppat(void)
{
    R.pat_lo = rd(PRIVATE_PAT_LO);
    R.pat_hi = rd(PRIVATE_PAT_HI);
    wr(PRIVATE_PAT_LO, (R.pat_lo & 0xFFu) | (PPAT_I915_LO & ~0xFFu));
    wr(PRIVATE_PAT_HI, PPAT_I915_HI);
    R.pat_set = 1;
    wr(GFX_FLSH_CNTL, 1);
}

/* ------------------------------------------------------------ GGTT pages of this part */
static void rcs_gtt_map(uint32_t gtt, const uint64_t *pages, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) gtt_set((gtt >> 12) + i, pages[i] | 1u);
    gtt_flush((gtt >> 12) + n - 1);
}

static void rcs_gtt_unmap(uint32_t gtt, uint32_t n)
{
    uint32_t first = (gtt - RCS_GTT_BASE) >> 12;
    for (uint32_t i = 0; i < n; i++) gtt_set((gtt >> 12) + i, R.saved_pte ? R.saved_pte[first + i] : 0);
    gtt_flush((gtt >> 12) + n - 1);
}

/* ------------------------------------------------------------ execlists */
static void rcs_csb_reset(void)
{
    wr(RING_CSB_PTR(RCS), 0xFFFFu << 16 | (CSB_ENTRIES - 1) << 8 | (CSB_ENTRIES - 1));
    R.csb_at_sub = CSB_ENTRIES - 1;
}

static int rcs_reset_engine(void)
{
    wr(RING_RESET_CTL(RCS), MASKED_ON(RESET_REQUEST));
    uint64_t t0 = clock_us();
    while (!(rd(RING_RESET_CTL(RCS)) & RESET_READY)) {
        if (clock_us() - t0 > 2000) break;               /* i915 goes on as well (a hung engine may never say ready) */
        delay_us(5);
    }
    wr(GEN6_GDRST, GRDOM_RENDER);
    t0 = clock_us();
    int r = 0;
    while (rd(GEN6_GDRST) & GRDOM_RENDER) {
        if (clock_us() - t0 > 50000) { r = -1; break; }
        delay_us(10);
    }
    wr(RING_RESET_CTL(RCS), MASKED_OFF(RESET_REQUEST));
    return r;
}

static int rcs_enable(void)
{
    if (rcs_reset_engine()) { R.why = "the render engine did not come out of its reset"; return -1; }
    rcs_apply_engine();
    wr(RING_HWSTAM(RCS), 0xFFFFFFFFu);
    wr(RING_MODE(RCS), MASKED_ON(GFX_RUN_LIST_ENABLE));
    wr(RING_MI_MODE(RCS), MASKED_OFF(STOP_RING));
    wr(RING_HWS_PGA(RCS), RCS_GTT_SLOT(0));
    (void)rd(RING_HWS_PGA(RCS));
    rcs_csb_reset();
    uint32_t mode = rd(RING_MODE(RCS));
    if (!(mode & GFX_RUN_LIST_ENABLE)) { R.why = "the render engine did not take execlist mode"; return -1; }
    return 0;
}

/* the engine finished everything given to it: the newest fence is there and the context status buffer's newest
 * entry since that submission says ACTIVE_IDLE */
static int rcs_engine_idle(void)
{
    if (!R.seq_sub || R.reset_idle) return 1;
    if (!rcs_seq_done(R.seq_sub)) return 0;
    uint32_t w = rd(RING_CSB_PTR(RCS)) & 7u;
    if (w >= CSB_ENTRIES || w == R.csb_at_sub) return 0;
    return (rd(RING_CSB_BUF(RCS, w)) & CSB_ACTIVE_IDLE) != 0;
}

static void rcs_hang(const char *where);

/* wait for the engine to be idle; a job older than hang_ms is a hang (reset).  0 idle, -EIO after a hang */
static int rcs_wait_idle(void)
{
    uint64_t t0 = clock_us();
    int r = 0;
    while (!rcs_engine_idle()) {
        uint64_t now = clock_us();
        if (now - R.sub_us > (uint64_t)R.hang_ms * 1000u) { rcs_hang("a job did not finish"); r = -EIO; break; }
        if (rcs_seq_done(R.seq_sub) && (R.csb_bad >= 3 ? now - t0 > 50 : now - t0 > 100000)) {   /* done, no ACTIVE_IDLE */
            if (R.csb_bad < 3 && ++R.csb_bad <= 3)
                ii("rcs: a job is done but the status buffer says no idle (pointer %08x, entry %08x)%s", rd(RING_CSB_PTR(RCS)),
                   rd(RING_CSB_BUF(RCS, rd(RING_CSB_PTR(RCS)) & 7u)), R.csb_bad == 3 ? "; from now on its fence alone counts" : "");
            break;
        }
        if (now - t0 > 200) task_yield();
        else __asm__ volatile ("pause");
    }
    R.idle_waits++;
    return r;
}

/* the gen9 RCS register list of a context image (i915's gen9_rcs_offsets, decoded by set_offsets) */
static const uint8_t gen9_rcs_offsets[] = {
#define NOP(x) (0x80 | (x))
#define LRI(n, p) (((p) << 6) | (n))
#define REG(x) ((x) >> 2)
#define REG16(x) (((x) >> 9) | 0x80), (((x) >> 2) & 0x7F)
    NOP(1), LRI(14, 1), REG16(0x244), REG(0x34), REG(0x30), REG(0x38), REG(0x3c), REG(0x168), REG(0x140), REG(0x110),
    REG(0x11c), REG(0x114), REG(0x118), REG(0x1c0), REG(0x1c4), REG(0x1c8),
    NOP(3), LRI(9, 1), REG16(0x3a8), REG16(0x28c), REG16(0x288), REG16(0x284), REG16(0x280), REG16(0x27c), REG16(0x278),
    REG16(0x274), REG16(0x270),
    NOP(13), LRI(1, 0), REG(0xc8),
    NOP(13), LRI(44, 1), REG(0x28), REG(0x9c), REG(0xc0), REG(0x178), REG(0x17c), REG16(0x358), REG(0x170), REG(0x150),
    REG(0x154), REG(0x158), REG16(0x41c), REG16(0x600), REG16(0x604), REG16(0x608), REG16(0x60c), REG16(0x610),
    REG16(0x614), REG16(0x618), REG16(0x61c), REG16(0x620), REG16(0x624), REG16(0x628), REG16(0x62c), REG16(0x630),
    REG16(0x634), REG16(0x638), REG16(0x63c), REG16(0x640), REG16(0x644), REG16(0x648), REG16(0x64c), REG16(0x650),
    REG16(0x654), REG16(0x658), REG16(0x65c), REG16(0x660), REG16(0x664), REG16(0x668), REG16(0x66c), REG16(0x670),
    REG16(0x674), REG16(0x678), REG16(0x67c), REG(0x68),
    0
#undef NOP
#undef LRI
#undef REG
#undef REG16
};

static void rcs_set_offsets(uint32_t *regs)
{
    const uint8_t *d = gen9_rcs_offsets;
    while (*d) {
        if (*d & 0x80) { regs += *d++ & 0x7F; continue; }
        uint32_t count = *d & 0x3F, flags = *d >> 6;
        d++;
        *regs++ = MI_LRI(count) | (flags & 1 ? MI_LRI_POSTED : 0);
        do {
            uint32_t off = 0;
            uint8_t v;
            do { v = *d++; off = off << 7 | (v & 0x7F); } while (v & 0x80);
            regs[0] = RCS + (off << 2);
            regs += 2;
        } while (--count);
    }
}

static struct rcs_ctx *rcs_ctx_new(uint64_t pml4, int *err)
{
    *err = -ENODEV;
    if (!R.on) return 0;
    int slot = -1;
    for (int i = 1; i < RCS_SLOTS; i++) if (!R.slot_used[i]) { slot = i; break; }
    *err = -ENOSPC;
    if (slot < 0) return 0;
    struct rcs_ctx *c = kzalloc(sizeof *c);
    *err = -ENOMEM;
    if (!c) return 0;
    for (int i = 0; i < RCS_IMG_PAGES; i++) if (!(c->img[i] = pm_alloc(0, 1))) goto fail;
    for (int i = 0; i < RCS_RING_PAGES; i++) if (!(c->ring[i] = pm_alloc(0, 1))) goto fail;
    c->slot = slot;
    c->pml4 = pml4;
    c->first = 1;
    uint32_t *regs = (uint32_t *)(uintptr_t)c->img[1];
    int gold = R.gold_ok && !ig_flag("nogold", 0);
    if (gold) {                                         /* i915's lrc_init_state with a default state: its pages but */
        for (int i = 1; i < RCS_IMG_PAGES - 1; i++)    /* the per-process status page and the red zone stay empty */
            memcpy((void *)(uintptr_t)c->img[i], (const void *)(uintptr_t)R.gold[i], 4096);
        c->gold = 1;
    }
    rcs_set_offsets(regs);
    if (gold)                                           /* the whole image is restored from the first job on */
        regs[CTX_CONTEXT_CONTROL] = MASKED_ON(1u << 3) | MASKED_OFF((1u << 2) | (1u << 1) | (1u << 0));
    else
        regs[CTX_CONTEXT_CONTROL] = MASKED_ON(1u << 3) | MASKED_OFF((1u << 2) | (1u << 1)) | MASKED_ON(1u << 0);   /* restore inhibit */
    regs[CTX_TIMESTAMP] = 0;
    regs[CTX_BB_PER_CTX_PTR] = 0;
    regs[CTX_INDIRECT_CTX] = 0;
    regs[CTX_INDIRECT_OFF] = 0;
    if (R.wabb && !ig_flag("nowabb", 0)) {              /* i915's lrc_setup_indirect_ctx: address | cache lines */
        regs[CTX_INDIRECT_CTX] = RCS_WABB_GTT | (R.wabb_dw * 4u / 64u);
        regs[CTX_INDIRECT_OFF] = GEN9_INDIRECT_CTX_OFFSET_DEFAULT << 6;
        c->wabb = 1;
    }
    regs[CTX_RING_HEAD] = 0;
    regs[CTX_RING_TAIL] = 0;
    regs[CTX_RING_START] = RCS_GTT_SLOT(slot) + RCS_IMG_PAGES * 4096u;
    regs[CTX_RING_CTL] = ((RCS_RING_SIZE - 4096u) & 0x1FF000u) | 1u;
    regs[CTX_PDP0_UDW] = (uint32_t)(pml4 >> 32);
    regs[CTX_PDP0_LDW] = (uint32_t)pml4;
    regs[CTX_R_PWR_CLK] = ig_flag("norpcs", 0) ? 0 : R.rpcs;   /* i915: gen9 must ask for every EU (power gating) */
    regs[CTX_MI_MODE] = (STOP_RING << 16);
    regs[CTX_BB_OFF] = 0;
    for (int i = 0; i < RCS_IMG_PAGES; i++) rcs_flush((const void *)(uintptr_t)c->img[i], 4096);
    for (int i = 0; i < RCS_RING_PAGES; i++) rcs_flush((const void *)(uintptr_t)c->ring[i], 4096);
    R.slot_used[slot] = 1;
    rcs_gtt_map(RCS_GTT_SLOT(slot), c->img, RCS_IMG_PAGES);
    rcs_gtt_map(RCS_GTT_SLOT(slot) + RCS_IMG_PAGES * 4096u, c->ring, RCS_RING_PAGES);
    *err = 0;
    return c;
fail:
    for (int i = 0; i < RCS_IMG_PAGES; i++) if (c->img[i]) pm_free(c->img[i]);
    for (int i = 0; i < RCS_RING_PAGES; i++) if (c->ring[i]) pm_free(c->ring[i]);
    kmfree(c);
    return 0;
}

/* the context goes (no job of it is on the engine any more: the caller waited) */
static void rcs_ctx_free(struct rcs_ctx *c)
{
    if (!c) return;
    if (R.cur == c) {
        if (R.on) rcs_wait_idle();
        R.cur = 0;
    }
    if (R.on || R.saved_pte) {
        rcs_gtt_unmap(RCS_GTT_SLOT(c->slot), RCS_IMG_PAGES + RCS_RING_PAGES);
    }
    R.slot_used[c->slot] = 0;
    for (int i = 0; i < RCS_IMG_PAGES; i++) pm_free(c->img[i]);
    for (int i = 0; i < RCS_RING_PAGES; i++) pm_free(c->ring[i]);
    kmfree(c);
}

static void ring_put(struct rcs_ctx *c, uint32_t v)
{
    uint32_t off = c->tail & (RCS_RING_SIZE - 1);
    uint32_t *p = (uint32_t *)(uintptr_t)(c->ring[off >> 12] + (off & 0xFFF));
    *p = v;
    c->tail = (c->tail + 4) & (RCS_RING_SIZE - 1);
}

static void ring_pc(struct rcs_ctx *c, uint32_t flags, uint32_t addr, uint32_t data)
{
    ring_put(c, PIPE_CONTROL6);
    ring_put(c, flags);
    ring_put(c, addr);
    ring_put(c, 0);
    ring_put(c, data);
    ring_put(c, 0);
}

/* the context's first save has the engine's state: from now on its image is restored whole */
static void rcs_ctx_settle(struct rcs_ctx *c)
{
    c->settle = 0;
    uint32_t *regs = (uint32_t *)(uintptr_t)c->img[1];
    rcs_flush(&regs[CTX_CONTEXT_CONTROL], 4);
    if (regs[CTX_CONTEXT_CONTROL] & 1u) {
        regs[CTX_CONTEXT_CONTROL] = MASKED_ON(1u << 3) | MASKED_OFF((1u << 2) | (1u << 1) | (1u << 0));
        rcs_flush(&regs[CTX_CONTEXT_CONTROL], 4);
    }
}

/* the golden image (i915's __engines_record_defaults): context c ran gen9's null render state and the engine is idle,
 * so its image is saved; a copy of it becomes the start of every new context.  0, or -1 (nothing kept) */
static void rcs_gold_drop(void)
{
    R.gold_ok = 0;
    for (int i = 0; i < RCS_IMG_PAGES; i++) { if (R.gold[i]) pm_free(R.gold[i]); R.gold[i] = 0; }
}

static int rcs_gold_take(struct rcs_ctx *c)
{
    rcs_gold_drop();
    if (!c || c->lost) return -1;
    for (int i = 0; i < RCS_IMG_PAGES; i++) {
        if (!(R.gold[i] = pm_alloc(0, 1))) { rcs_gold_drop(); return -1; }
        if (i == 0 || i == RCS_IMG_PAGES - 1) continue;              /* empty, as each new context gets them */
        rcs_flush((const void *)(uintptr_t)c->img[i], 4096);         /* the engine wrote it past the CPU's caches */
        memcpy((void *)(uintptr_t)R.gold[i], (const void *)(uintptr_t)c->img[i], 4096);
    }
    const uint32_t *regs = (const uint32_t *)(uintptr_t)R.gold[1];
    if (regs[2] != RCS + 0x244 || regs[4] != RCS + 0x34) {             /* not gen9's register list: the save went wrong */
        ii("rcs: golden image: its register list is not gen9's (%08x %08x): not used", regs[2], regs[4]);
        rcs_gold_drop();
        return -1;
    }
    R.gold_ok = 1;
    return 0;
}

/* the render engine's TLBs, all of them, through MMIO (i915's mmio_invalidate_full on gen8-11: GEN8_RTCR), with the
 * engine idle.  The PIPE_CONTROL before each job invalidates them too; this also drops what the engine's walker
 * cached of the upper levels (a scratch table where a new table now is) */
#define GEN8_RTCR 0x4260u
static void rcs_tlb_invalidate(void)
{
    static int broken;
    if (!R.on || broken || !ig_flag("tlbinv", 0)) return;     /* off: on the test PC it made read-backs worse */
    wr(GEN8_RTCR, 1);
    uint64_t t0 = clock_us();
    while (rd(GEN8_RTCR) & 1) {
        if (clock_us() - t0 > 4000) {                   /* once: then the PIPE_CONTROLs alone, as before */
            ii("rcs: the TLB invalidation did not finish in 4 ms: not used again (the jobs' own invalidation stays)");
            broken = 1;
            return;
        }
        delay_us(1);
    }
    R.tlb_invs++;
}

/* a job: batch at (PPGTT) address batch; *seq its fence.  0, -EIO (a hang before it could go in), -ENODEV */
static int rcs_submit(struct rcs_ctx *c, uint64_t batch, uint64_t *seq)
{
    if (!R.on) return -ENODEV;
    if (c->lost) return -EIO;
    int r = rcs_wait_idle();
    if (r && c->lost) return r;
    if (!R.on) return -ENODEV;
    if (R.cur && R.cur->settle && !R.cur->lost) { rcs_ctx_settle(R.cur); R.cur->settle = 0; }
    uint32_t start = c->tail;
    if (c->first) {                                     /* the context's own registers: workarounds, then MOCS */
        uint32_t n = sizeof rcs_ctx_wa / sizeof *rcs_ctx_wa;
        ring_put(c, MI_LRI(n));
        for (uint32_t i = 0; i < n; i++) { ring_put(c, rcs_ctx_wa[i][0]); ring_put(c, rcs_ctx_wa[i][1]); }
        ring_put(c, MI_LRI(63));
        for (int i = 0; i < 63; i++) { ring_put(c, 0xC800u + (uint32_t)i * 4); ring_put(c, mocs_ctl(i)); }
        ring_put(c, MI_LRI(32));
        for (int i = 0; i < 32; i++) { ring_put(c, 0xB020u + (uint32_t)i * 4); ring_put(c, mocs_l3(2 * i) | mocs_l3(2 * i + 1) << 16); }
    }
    /* what i915's gen9 indirect context batch does at every context restore (gen9_init_indirectctx_bb): the
     * provoking vertex fixes (BSpec 11391, 11299), WaDisableGatherAtSetShaderCommonSlice, and
     * WaClearSlmSpaceAtContextSwitch; here before every job, which is the same with one job on the engine at a time */
    if (!c->wabb || (c->first && !c->gold)) {          /* (an image with INDIRECT_CTX runs them at its restore) */
        ring_put(c, MI_LRI(3));
        ring_put(c, 0x7014u); ring_put(c, MASKED_OFF(1u << 12));     /* COMMON_SLICE_CHICKEN2 */
        ring_put(c, 0x2088u); ring_put(c, MASKED_ON(1u << 1));       /* FF_SLICE_CHICKEN: CL provoking vertex fix */
        ring_put(c, 0x2090u); ring_put(c, MASKED_ON(1u << 12));      /* 3D_CHICKEN3: SF provoking vertex fix */
        ring_pc(c, PC_FLUSH_L3 | PC_STORE_INDEX | PC_CS_STALL | PC_QW_WRITE, RCS_PPHWSP_SCRATCH, 0);
    }
    uint64_t s = R.seq_sub + 1;
    ring_pc(c, 0, 0, 0);                                /* gen9: a null PIPE_CONTROL before the VF cache invalidate */
    ring_pc(c, PC_CS_STALL | PC_TLB_INV | PC_INSTR_INV | PC_TEX_INV | PC_VF_INV | PC_CONST_INV | PC_STATE_INV |
               PC_QW_WRITE | PC_STORE_INDEX, RCS_PPHWSP_SCRATCH, 0);
    ring_put(c, MI_ARB_ON_OFF | MI_ARB_ENABLE);
    ring_put(c, MI_BB_START_GEN8 | MI_BB_PPGTT);
    ring_put(c, (uint32_t)batch);
    ring_put(c, (uint32_t)(batch >> 32) & 0xFFFFu);
    ring_put(c, MI_ARB_ON_OFF);
    ring_put(c, MI_NOOP);
    ring_pc(c, PC_CS_STALL | PC_TLB_INV | PC_RT_FLUSH | PC_DEPTH_FLUSH | PC_DC_FLUSH, 0, 0);
    ring_pc(c, PC_FLUSH_EN | PC_CS_STALL | PC_QW_WRITE | PC_GLOBAL_GTT, RCS_GTT_SLOT(0) + RCS_HWS_SEQ, (uint32_t)s);
    ring_put(c, MI_USER_INTERRUPT);
    ring_put(c, MI_ARB_ON_OFF | MI_ARB_ENABLE);
    ring_put(c, MI_ARB_CHECK);
    ring_put(c, MI_NOOP);
    if (c->tail & 7) ring_put(c, MI_NOOP);
    for (uint32_t o = start & ~63u, last = ((c->tail - 4) & (RCS_RING_SIZE - 1)) & ~63u; ; o = (o + 64) & (RCS_RING_SIZE - 1)) {
        rcs_flush((const void *)(uintptr_t)(c->ring[o >> 12] + (o & 0xFFF)), 64);
        if (o == last) break;
    }
    if (R.tlb_dirty) { rcs_tlb_invalidate(); R.tlb_dirty = 0; }
    uint32_t *regs = (uint32_t *)(uintptr_t)c->img[1];
    regs[CTX_RING_TAIL] = c->tail;
    rcs_flush(&regs[CTX_RING_TAIL], 4);
    uint64_t desc = RCS_GTT_SLOT(c->slot) | 1u /* valid */ | (3u << 3) /* 48-bit, legacy */ | (1u << 8) /* privileged ring */;
    desc |= (uint64_t)(uint32_t)c->slot << 32;            /* the context id */
    R.csb_at_sub = rd(RING_CSB_PTR(RCS)) & 7u;
    R.reset_idle = 0;
    R.seq_sub = s;
    R.sub_us = clock_us();
    R.cur = c;
    R.jobs++;
    __asm__ volatile ("mfence" ::: "memory");
    wr(RING_ELSP(RCS), 0);
    wr(RING_ELSP(RCS), 0);
    wr(RING_ELSP(RCS), (uint32_t)(desc >> 32));
    wr(RING_ELSP(RCS), (uint32_t)desc);
    if (c->first) {                                     /* the next loads restore the engine context it saved */
        c->first = 0;
        c->settle = 1;
    }
    *seq = s;
    return 0;
}

/* wait for job seq: 0 done, -ETIME at the deadline (absolute clock_us, 0 = do not wait), -EIO it was lost to a hang */
static int rcs_wait(uint64_t seq, uint64_t deadline_us)
{
    uint64_t t0 = clock_us();
    while (!rcs_seq_done(seq)) {
        uint64_t now = clock_us();
        if (R.seq_sub && !R.reset_idle && now - R.sub_us > (uint64_t)R.hang_ms * 1000u) { rcs_hang("a job did not finish"); return -EIO; }
        if (now >= deadline_us) return -ETIME;
        if (now - t0 > 200) task_yield();
        else __asm__ volatile ("pause");
    }
    return 0;
}

static void rcs_hang(const char *where)
{
    R.hangs++;
    struct rcs_ctx *c = R.cur;
    ii("rcs: hang: %s (job %llu of context slot %d, %llu ms): head %08x tail %08x acthd %08x ipehr %08x instdone %08x eir %08x csb %08x; the render engine is reset",
       where, (unsigned long long)R.seq_sub, c ? c->slot : -1, (unsigned long long)((clock_us() - R.sub_us) / 1000),
       rd(RING_HEAD(RCS)), rd(RING_TAIL(RCS)), rd(RING_ACTHD(RCS)), rd(RING_IPEHR(RCS)), rd(RING_INSTDONE(RCS)),
       rd(RING_EIR(RCS)), rd(RING_CSB_PTR(RCS)));
    if (c) {
        c->lost = 1;
        uint32_t *regs = (uint32_t *)(uintptr_t)c->img[1];       /* its ring is skipped if it is ever loaded again */
        regs[CTX_RING_HEAD] = c->tail;
        rcs_flush(&regs[CTX_RING_HEAD], 4);
    }
    volatile uint32_t *s = rcs_hwsp() + RCS_HWS_SEQ / 4;
    R.resets++;                                         /* the resets after hangs (not the start's) */
    if (rcs_enable()) {
        ii("rcs: the render engine did not come back after its reset (%s): /dev/dri goes", R.why ? R.why : "?");
        R.on = 0;
    }
    s[0] = (uint32_t)R.seq_sub;                         /* every fence up to here counts as done (the jobs are lost) */
    rcs_flush((const void *)s, 8);
    R.seq_done = R.seq_sub;
    R.csb_at_sub = CSB_ENTRIES - 1;
    R.sub_us = clock_us();
    R.cur = 0;                                          /* nothing of it is on the engine: the next load is a new one */
    R.reset_idle = 1;
}

/* the restore-time batch (i915's gen9_init_indirectctx_bb, intel_lrc.c): the engine runs it inside every context
 * restore at GEN9_INDIRECT_CTX_OFFSET_DEFAULT, so the workarounds that belong to a restore are done there and not
 * after it.  No MI_BATCH_BUFFER_END: its length in cache lines is in the image.  Returns its dwords */
static uint32_t rcs_wabb_build(uint32_t *b)
{
    uint32_t n = 0;
#define PC(f, a) do { b[n++] = PIPE_CONTROL6; b[n++] = (f); b[n++] = (a); b[n++] = 0; b[n++] = 0; b[n++] = 0; } while (0)
    b[n++] = MI_ARB_ON_OFF;                             /* arbitration off */
    /* WaFlushCoherentL3CacheLinesAtContextSwitch (gen8_emit_flush_coherentl3_wa) */
    b[n++] = MI_INSTR(0x24, 2) | MI_USE_GGTT_BIT; b[n++] = 0xB118u; b[n++] = RCS_GTT_SLOT(0) + RCS_HWS_L3SAVE; b[n++] = 0;
    b[n++] = MI_LRI(1); b[n++] = 0xB118u; b[n++] = 0x40400000u | (1u << 21);
    PC(PC_CS_STALL | PC_DC_FLUSH, 0);
    b[n++] = MI_INSTR(0x29, 2) | MI_USE_GGTT_BIT; b[n++] = 0xB118u; b[n++] = RCS_GTT_SLOT(0) + RCS_HWS_L3SAVE; b[n++] = 0;
    /* WaClearSlmSpaceAtContextSwitch */
    PC(PC_FLUSH_L3 | PC_STORE_INDEX | PC_CS_STALL | PC_QW_WRITE, RCS_PPHWSP_SCRATCH);
    /* WaDisableGatherAtSetShaderCommonSlice; the CL and SF provoking vertex fixes (BSpec 11391, 11299) */
    b[n++] = MI_LRI(3);
    b[n++] = 0x7014u; b[n++] = MASKED_OFF(1u << 12);
    b[n++] = 0x2088u; b[n++] = MASKED_ON(1u << 1);
    b[n++] = 0x2090u; b[n++] = MASKED_ON(1u << 12);
    b[n++] = MI_NOOP;
    b[n++] = MI_ARB_ON_OFF | MI_ARB_ENABLE;
    while (n % 16) b[n++] = MI_NOOP;                    /* to the end of a cache line */
#undef PC
    return n;
}

static int rcs_start(void)
{
    if (R.on) return 0;
    if (R.tried && R.why) return -1;
    R.tried = 1;
    R.why = 0;
    R.hang_ms = (uint32_t)ig_flag("hang_ms", 4000);
    if (!g.pd || (!ig_fake && !g.mmio)) { R.why = "no Intel GPU is driven"; return -1; }
    if (((uint64_t)RCS_GTT_SLOT(RCS_SLOTS) >> 12) > g.gtt_entries) { R.why = "the GGTT is too small"; return -1; }
    if (rcs_fw_get()) { R.why = "the render domain did not acknowledge forcewake"; rcs_fw_put(); return -1; }
    uint32_t n = (RCS_SLOTS * RCS_SLOT_SIZE) >> 12;
    R.saved_pte = kmalloc((size_t)n * 8);
    if (!R.saved_pte) { R.why = "no memory"; rcs_fw_put(); return -1; }
    for (uint32_t i = 0; i < n; i++) R.saved_pte[i] = gtt_get((RCS_GTT_BASE >> 12) + i);
    R.hwsp = pm_alloc(0, 1);
    if (!R.hwsp) { R.why = "no memory"; kmfree(R.saved_pte); R.saved_pte = 0; rcs_fw_put(); return -1; }
    rcs_flush((const void *)(uintptr_t)R.hwsp, 4096);
    rcs_gtt_map(RCS_GTT_SLOT(0), &R.hwsp, 1);
    R.slot_used[0] = 1;
    R.wabb = 0;
    if (ig_flag("wabb", 1) && (R.wabb = pm_alloc(0, 1))) {
        R.wabb_dw = rcs_wabb_build((uint32_t *)(uintptr_t)R.wabb);
        rcs_flush((const void *)(uintptr_t)R.wabb, 4096);
        rcs_gtt_map(RCS_WABB_GTT, &R.wabb, 1);
    }
    rcs_ppat();
    if (rcs_enable()) {
        ii("rcs: off: %s (GFX_MODE %08x, GDRST %08x)", R.why, rd(RING_MODE(RCS)), rd(GEN6_GDRST));
        if (R.wabb) { rcs_gtt_unmap(RCS_WABB_GTT, 1); pm_free(R.wabb); R.wabb = 0; }
        rcs_gtt_unmap(RCS_GTT_SLOT(0), 1);
        pm_free(R.hwsp);
        R.hwsp = 0;
        kmfree(R.saved_pte);
        R.saved_pte = 0;
        rcs_fw_put();
        return -1;
    }
    R.on = 1;
    R.seq_sub = R.seq_done = 0;
    ii("rcs: on: the render engine runs in execlist mode (status page at GGTT %08x, PPAT %08x %08x, GFX_MODE %08x)",
       RCS_GTT_SLOT(0), rd(PRIVATE_PAT_HI), rd(PRIVATE_PAT_LO), rd(RING_MODE(RCS)));
    return 0;
}

static void rcs_stop(void)
{
    if (!R.hwsp) return;
    if (R.on) rcs_wait_idle();
    if (R.on) {
        rcs_reset_engine();                              /* back to how the firmware left it: no run list */
        wr(RING_MODE(RCS), MASKED_OFF(GFX_RUN_LIST_ENABLE));
    }
    R.on = 0;
    if (R.pat_set) { wr(PRIVATE_PAT_HI, R.pat_hi); wr(PRIVATE_PAT_LO, (rd(PRIVATE_PAT_LO) & 0xFFu) | (R.pat_lo & ~0xFFu)); R.pat_set = 0; }
    if (R.wabb) { rcs_gtt_unmap(RCS_WABB_GTT, 1); pm_free(R.wabb); R.wabb = 0; }
    rcs_gtt_unmap(RCS_GTT_SLOT(0), 1);
    pm_free(R.hwsp);
    R.hwsp = 0;
    rcs_gold_drop();
    for (int i = 0; i < RCS_SLOTS; i++) R.slot_used[i] = 0;
    kmfree(R.saved_pte);
    R.saved_pte = 0;
    rcs_fw_put();
    R.tried = 0;
    ii("rcs: off: the render engine is stopped (%u jobs, %u hangs, %u resets)", R.jobs, R.hangs, R.resets);
}

/* intelinfo drm reset: the render engine reset as after a hang, with nothing lost (it waits for idle first) */
static uint32_t rcs_forced;
static int rcs_force_reset(void)
{
    if (!R.on) return -ENODEV;
    int r = rcs_wait_idle();
    if (!R.on) return -ENODEV;
    rcs_forced++;
    if (rcs_enable()) { ii("rcs: the render engine did not come back after its reset (%s)", R.why ? R.why : "?"); R.on = 0; return -EIO; }
    R.csb_at_sub = CSB_ENTRIES - 1;
    R.sub_us = clock_us();
    R.cur = 0;
    R.reset_idle = 1;
    ii("rcs: reset by hand (%u so far)", rcs_forced);
    return r;
}

/* the render engine's 64-bit timestamp (REG_READ of i915's TIMESTAMP) */
static uint64_t rcs_timestamp(void)
{
    if (!R.on) return 0;
    uint32_t hi = rd(RING_TIMESTAMP_HI), lo = rd(RING_TIMESTAMP_LO), hi2 = rd(RING_TIMESTAMP_HI);
    if (hi != hi2) lo = rd(RING_TIMESTAMP_LO);
    return (uint64_t)hi2 << 32 | lo;
}
