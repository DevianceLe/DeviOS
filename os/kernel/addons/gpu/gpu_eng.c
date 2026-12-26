/* the engines (gpu.sdma, on by default since laptop runs 6-7).
 *
 *   1. the CPU's own window on VRAM: on this APU, VRAM is a carve-out of
 *      system RAM (0xC0000000 on the test laptop), mapped uncached, so what the
 *      GPU's engines write is seen without the HDP's read cache in between
 *      (and checked against BAR0 first);
 *   2. the SDMA firmware from /firmware/amdgpu/raven_sdma.bin, loaded by the
 *      PSP 10 (its ring, a TMR, LOAD_IP_FW); with gpu.psp=0, or when the PSP
 *      refuses, written straight into the engine (Linux's "direct" load);
 *   3. the SMU powers the SDMA block up (what Linux does on APUs);
 *   4. SDMA 4.1's gfx ring in VRAM: a write, a fence;
 *   5. GART: VMID 0's flat page table, so the engine reaches system RAM
 *      (snooped, as Linux maps cached pages); a write into a RAM page.
 * Every step is logged as it starts ("gpu: ...").  Any failure halts the engine,
 * puts the memory hub back as it was and logs "gpu: sdma failed: <why>".
 *
 * VRAM, from 16 MiB up (below: the two scanout buffers and the cursor):
 *   16 MiB + 0      PSP ring          + 0x3000  fences, ring test word
 *            0x1000 PSP command       + 0x4000  SDMA gfx ring (16 KiB)
 *            0x2000 PSP fence         + 0xF000  the faulting accesses' page
 *           0x10000 firmware staging  +0x20000  GART page table (128 KiB)
 *   20 MiB  the PSP's TMR (4 MiB)     32 MiB    the self-test's 2 x 8 MiB */
#include "gpu_int.h"
#include "mem.h"
#include "vfs.h"
#include "clock.h"
#include "task.h"
#include "vga.h"

#define E_BASE      0x1000000u
#define E_PSP_RING  (E_BASE + 0x0000u)
#define E_PSP_CMD   (E_BASE + 0x1000u)
#define E_PSP_FENCE (E_BASE + 0x2000u)
#define E_SCRATCH   (E_BASE + 0x3000u)       /* [0] fence, [1] ring test, [64] rptr writeback */
#define E_RING      (E_BASE + 0x4000u)
#define E_DUMMY     (E_BASE + 0xF000u)
#define E_FW        (E_BASE + 0x10000u)
#define E_PT        (E_BASE + 0x20000u)
#define E_TMR       0x1400000u
#define E_TMR_SIZE  0x400000u
#define E_TEST      0x2000000u
#define E_END       0x3000000u

#define RING_DW     4096u                    /* 16 KiB */
#define GART_PAGES  16384u                   /* 64 MiB of GPU addresses */

#define PSP_FW_SDMA0     9                   /* psp_gfx_if.h GFX_FW_TYPE_SDMA0 */
#define PSP_CMD_SETUP_TMR    5
#define PSP_CMD_LOAD_IP_FW   6

#define SMU_GET_VERSION  0x2                 /* rv_ppsmc.h */
#define SMU_POWERUP_SDMA 0xE

#define OP_NOP        0
#define OP_COPY       1
#define OP_WRITE      2
#define OP_FENCE      5
#define OP_CONST_FILL 11

static uint32_t eng_mapped;
static uint64_t r_wptr;                      /* dwords, never wraps */
static uint32_t r_seq, psp_seq;
static uint64_t gart_mc;
static uint32_t gart_used;
static uint32_t gart_lim = GART_PAGES;      /* gart_map's end (the composition window above it) */
static int gart_on;
static int psp_up;
static uint32_t save_l1, save_l2, save_ctx0;   /* the memory hub as we found it */
static uint64_t scene_mc;                    /* the compositor's back buffer, through the GART */
static int queued;                           /* present copies not yet fenced */
static uint32_t *eng_src, *eng_back;         /* the self-test's buffers (the module's DMA memory) */
static uint64_t eng_smc, eng_bmc;            /* ... through the GART, mapped once */

/* a reload with state (amdgpu.c) keeps the engine running; these follow it */
struct eng_saved {
    uint32_t mapped, r_seq, psp_seq, gart_used, l1, l2, ctx0;
    uint64_t r_wptr, gart_mc, scene_mc, smc, bmc;
    int gart_on, psp_up, queued;
    uint32_t *src, *back;
};
static void eng_save(struct eng_saved *s)
{
    s->mapped = eng_mapped; s->r_seq = r_seq; s->psp_seq = psp_seq; s->gart_used = gart_used;
    s->l1 = save_l1; s->l2 = save_l2; s->ctx0 = save_ctx0;
    s->r_wptr = r_wptr; s->gart_mc = gart_mc; s->scene_mc = scene_mc; s->smc = eng_smc; s->bmc = eng_bmc;
    s->gart_on = gart_on; s->psp_up = psp_up; s->queued = queued;
    s->src = eng_src; s->back = eng_back;
}
static void eng_load(const struct eng_saved *s)
{
    eng_mapped = s->mapped; r_seq = s->r_seq; psp_seq = s->psp_seq; gart_used = s->gart_used;
    save_l1 = s->l1; save_l2 = s->l2; save_ctx0 = s->ctx0;
    r_wptr = s->r_wptr; gart_mc = s->gart_mc; scene_mc = s->scene_mc; eng_smc = s->smc; eng_bmc = s->bmc;
    gart_on = s->gart_on; psp_up = s->psp_up; queued = s->queued;
    eng_src = s->src; eng_back = s->back;
}

/* the CPU's (uncached) pointer to VRAM offset off, in the mapped engine area */
static volatile uint32_t *vp(uint32_t off) { return (volatile uint32_t *)(uintptr_t)(g.fb_phys + off); }

static int gfx_fast;                         /* the graphics engine started well before on this machine: no pauses for the log (gpu_gl.c) */

static void announce(const char *what)
{
    gi("%s", what);
    task_sleep_ms(gfx_fast ? 1 : 500);       /* the line goes out first */
}

static void dump(const char *why)
{
    gi("sdma: %s: f32 %08x cntl %08x status %08x %08x %08x, rb %08x rptr %08x wptr %08x, gfx status %08x, "
       "vm fault %08x at %08x%08x",
       why, rr(SDMA0_F32_CNTL), rr(SDMA0_CNTL), rr(SDMA0_STATUS_REG), rr(SDMA0_STATUS1_REG), rr(SDMA0_STATUS2_REG),
       rr(SDMA0_GFX_RB_CNTL), rr(SDMA0_GFX_RB_RPTR), rr(SDMA0_GFX_RB_WPTR), rr(SDMA0_GFX_STATUS),
       rr(VM_L2_PROTECTION_FAULT_STATUS), rr(VM_L2_PROTECTION_FAULT_ADDR_HI32), rr(VM_L2_PROTECTION_FAULT_ADDR_LO32));
}

/* ------------------------------------------------------------ 1. VRAM */
static int vram_window(void)
{
    if (!g.fb_phys || g.vram_mb < 64) { gi("sdma failed: no carve-out address (vram %u MB)", g.vram_mb); return -1; }
    if (!eng_mapped && mem_map_mmio(g.fb_phys, E_END)) {       /* the scanout buffers too (self-test reads) */
        gi("sdma failed: cannot map the carve-out at %llx", (unsigned long long)g.fb_phys);
        return -1;
    }
    eng_mapped = 1;
    /* the same bytes through both windows: carve-out -> BAR0, BAR0 -> carve-out */
    volatile uint32_t *c = vp(E_SCRATCH + 0x800), *b = (volatile uint32_t *)(uintptr_t)gpu_vram_cpu(E_SCRATCH + 0x800);
    int bad = 0;
    for (int i = 0; i < 16; i++) c[i] = 0x5EED0000u + (uint32_t)i;
    __asm__ volatile ("mfence" ::: "memory");
    for (int i = 0; i < 16; i++) if (b[i] != 0x5EED0000u + (uint32_t)i) bad++;
    for (int i = 16; i < 32; i++) b[i] = 0xC0DE0000u + (uint32_t)i;
    __asm__ volatile ("sfence" ::: "memory");
    wr(HDP_MEM_COHERENCY_FLUSH_CNTL, 0);
    (void)rr(HDP_MEM_COHERENCY_FLUSH_CNTL);
    for (int i = 16; i < 32; i++) if (c[i] != 0xC0DE0000u + (uint32_t)i) bad++;
    if (bad) { gi("sdma failed: the carve-out at %llx is not VRAM (%d of 32 words differ from BAR0)", (unsigned long long)g.fb_phys, bad); return -1; }
    gi("vram: the carve-out at %llx is VRAM (32 of 32 words match BAR0), mapped uncached up to %u MiB; engines use "
       "%u..%u MiB", (unsigned long long)g.fb_phys, E_END >> 20, E_BASE >> 20, E_END >> 20);
    return 0;
}

static void vzero(uint32_t off, uint32_t bytes)
{
    volatile uint32_t *p = vp(off);
    for (uint32_t i = 0; i < bytes / 4; i++) p[i] = 0;
}

/* ------------------------------------------------------------ 2. firmware */
struct fw { void *data; size_t len; const uint32_t *code; uint32_t bytes, ver, feature; };

static int fw_read(const char *path, struct fw *f)
{
    memset(f, 0, sizeof *f);
    int r = vfs_read_all(path, &f->data, &f->len, 1u << 20);
    if (r || !f->data) { gi("sdma failed: firmware %s: not readable (%d)", path, r); return -1; }
    const uint32_t *h = f->data;
    if (f->len < 48 || h[0] != f->len || h[6] + h[5] > f->len || (h[5] & 3) || (h[6] & 3) || h[5] > 0xF000) {
        gi("sdma failed: firmware %s: %u bytes, not an AMD firmware image (header says %u)", path, (unsigned)f->len, h[0]);
        return -1;
    }
    f->code = (const uint32_t *)((const uint8_t *)f->data + h[6]);
    f->bytes = h[5];
    f->ver = h[4];
    f->feature = h[8];
    gi("sdma: firmware %s: %u bytes, header v%u.%u, ip %u.%u, version %u (feature %u), %u bytes of code",
       path, (unsigned)f->len, h[2] & 0xFFFF, h[2] >> 16, h[3] & 0xFFFF, h[3] >> 16, f->ver, f->feature, f->bytes);
    return 0;
}

/* ------------------------------------------------------------ PSP 10 */
static int psp_ready(uint32_t ms)
{
    uint64_t t0 = clock_us();
    for (;;) {
        uint32_t v = rr(MP0_SMN_C2PMSG_64);
        if ((v & 0x8000FFFFu) == 0x80000000u) return 0;
        if (clock_us() - t0 > (uint64_t)ms * 1000) return -1;
        task_sleep_ms(1);
    }
}

static int psp_ring(void)
{
    vzero(E_PSP_RING, 0x3000);
    uint64_t mc = gpu_vram_mc(E_PSP_RING);
    announce("psp: creating the kernel-mode ring (C2PMSG 69/70/71/64)");
    wr(MP0_SMN_C2PMSG_69, (uint32_t)mc);
    wr(MP0_SMN_C2PMSG_70, (uint32_t)(mc >> 32));
    wr(MP0_SMN_C2PMSG_71, 0x1000);
    wr(MP0_SMN_C2PMSG_64, 2u << 16);         /* PSP_RING_TYPE__KM */
    task_sleep_ms(20);
    if (psp_ready(2000) == 0) {
        gi("psp: ring at VRAM %x: created (C2PMSG_64 %08x, wptr %u)", E_PSP_RING, rr(MP0_SMN_C2PMSG_64), rr(MP0_SMN_C2PMSG_67));
        return 0;
    }
    gi("psp: ring create answered %08x; destroying any old ring and trying again", rr(MP0_SMN_C2PMSG_64));
    wr(MP0_SMN_C2PMSG_64, 3u << 16);         /* ring destroy */
    task_sleep_ms(20);
    psp_ready(2000);
    wr(MP0_SMN_C2PMSG_69, (uint32_t)mc);
    wr(MP0_SMN_C2PMSG_70, (uint32_t)(mc >> 32));
    wr(MP0_SMN_C2PMSG_71, 0x1000);
    wr(MP0_SMN_C2PMSG_64, 2u << 16);
    task_sleep_ms(20);
    if (psp_ready(2000) == 0) {
        gi("psp: ring created on the second try (C2PMSG_64 %08x)", rr(MP0_SMN_C2PMSG_64));
        return 0;
    }
    gi("psp failed: ring create answered %08x", rr(MP0_SMN_C2PMSG_64));
    return -1;
}

/* one command through the ring: 0, or -1 (timeout or a non-zero status) */
static int psp_cmd(const char *what, uint32_t id, const uint32_t *args, int nargs)
{
    volatile uint32_t *cmd = vp(E_PSP_CMD), *fence = vp(E_PSP_FENCE);
    for (int i = 0; i < 256; i++) cmd[i] = 0;
    cmd[0] = 1024;                           /* buf_size */
    cmd[1] = 1;                              /* PSP_GFX_CMD_BUF_VERSION */
    cmd[2] = id;
    for (int i = 0; i < nargs; i++) cmd[7 + i] = args[i];    /* the command union, at +28 */
    uint32_t index = ++psp_seq;
    uint32_t wptr = rr(MP0_SMN_C2PMSG_67) % 1024;            /* dwords, 16 per frame */
    volatile uint32_t *fr = vp(E_PSP_RING + wptr * 4);
    uint64_t cmc = gpu_vram_mc(E_PSP_CMD), fmc = gpu_vram_mc(E_PSP_FENCE);
    for (int i = 0; i < 16; i++) fr[i] = 0;
    fr[0] = (uint32_t)cmc;
    fr[1] = (uint32_t)(cmc >> 32);
    fr[3] = (uint32_t)fmc;
    fr[4] = (uint32_t)(fmc >> 32);
    fr[5] = index;
    __asm__ volatile ("mfence" ::: "memory");
    char l[96];
    ksnprintf(l, sizeof l, "psp: %s (command %u, frame at wptr %u, fence %u)", what, id, wptr, index);
    announce(l);
    uint64_t t0 = clock_us();
    wr(MP0_SMN_C2PMSG_67, (wptr + 16) % 1024);
    while (*fence != index) {
        if (clock_us() - t0 > 3000000) {
            gi("psp failed: %s: no fence after 3 s (fence %08x, C2PMSG_64 %08x, wptr %u)", what, *fence,
               rr(MP0_SMN_C2PMSG_64), rr(MP0_SMN_C2PMSG_67));
            return -1;
        }
        task_sleep_ms(1);
    }
    uint32_t st = cmd[864 / 4];
    gi("psp: %s: status %08x, fw address %08x%08x, in %u us", what, st, cmd[876 / 4], cmd[872 / 4],
       (unsigned)(clock_us() - t0));
    return st ? -1 : 0;
}

static int psp_load_sdma(const struct fw *f)
{
    gi("psp: before: C2PMSG 33=%08x 35=%08x 64=%08x 67=%08x 81=%08x", rr(MP0_SMN_C2PMSG_33), rr(MP0_SMN_C2PMSG_35),
       rr(MP0_SMN_C2PMSG_64), rr(MP0_SMN_C2PMSG_67), rr(MP0_SMN_C2PMSG_81));
    if (psp_ready(100)) { gi("psp failed: not ready (C2PMSG_64 %08x)", rr(MP0_SMN_C2PMSG_64)); return -1; }
    if (psp_ring()) return -1;
    psp_up = 1;
    uint64_t tmr = gpu_vram_mc(E_TMR), tmr_pa = g.fb_phys + E_TMR;
    uint32_t a[6] = { (uint32_t)tmr, (uint32_t)(tmr >> 32), E_TMR_SIZE, 2 /* virt_phy_addr */,
                      (uint32_t)tmr_pa, (uint32_t)(tmr_pa >> 32) };
    if (psp_cmd("SETUP_TMR, 4 MiB at VRAM 20 MiB", PSP_CMD_SETUP_TMR, a, 6)) return -1;
    volatile uint32_t *dst = vp(E_FW);
    for (uint32_t i = 0; i < f->bytes / 4; i++) dst[i] = f->code[i];
    for (uint32_t i = f->bytes / 4; i < 0x10000 / 4; i++) dst[i] = 0;
    uint64_t fw = gpu_vram_mc(E_FW);
    uint32_t b[4] = { (uint32_t)fw, (uint32_t)(fw >> 32), f->bytes, PSP_FW_SDMA0 };
    if (psp_cmd("LOAD_IP_FW SDMA0", PSP_CMD_LOAD_IP_FW, b, 4)) return -1;
    return 0;
}

static void direct_load(const struct fw *f)
{
    wr(SDMA0_F32_CNTL, rr(SDMA0_F32_CNTL) | 1);              /* halt */
    wr(SDMA0_UCODE_ADDR, 0);
    for (uint32_t i = 0; i < f->bytes / 4; i++) wr(SDMA0_UCODE_DATA, f->code[i]);
    wr(SDMA0_UCODE_ADDR, f->ver);
    gi("sdma: firmware written straight into the engine (%u words, version %u)", f->bytes / 4, f->ver);
}

/* ------------------------------------------------------------ 3. SMU */
static int smu_wait(uint32_t ms)
{
    uint64_t t0 = clock_us();
    while (!rr(MP1_SMN_C2PMSG_90)) {
        if (clock_us() - t0 > (uint64_t)ms * 1000) return -1;
        task_sleep_ms(1);
    }
    return 0;
}

/* the SMU's answer (1 = done), 0 on a timeout; *out = its argument register */
static uint32_t smu_msg(uint32_t msg, uint32_t arg, uint32_t *out)
{
    smu_wait(100);                           /* the previous message */
    wr(MP1_SMN_C2PMSG_90, 0);
    wr(MP1_SMN_C2PMSG_82, arg);
    wr(MP1_SMN_C2PMSG_66, msg);
    if (smu_wait(1000)) return 0;
    if (out) *out = rr(MP1_SMN_C2PMSG_82);
    return rr(MP1_SMN_C2PMSG_90);
}

/* ------------------------------------------------------------ 4. SDMA */
static void golden(uint32_t reg, uint32_t and_mask, uint32_t or_mask)
{
    wr(reg, (rr(reg) & ~and_mask) | (or_mask & and_mask));
}

static void emit(uint32_t v)
{
    vp(E_RING)[r_wptr & (RING_DW - 1)] = v;
    r_wptr++;
}

static void commit(void)
{
    while (r_wptr & 15) emit(OP_NOP);
    __asm__ volatile ("mfence" ::: "memory");
    uint64_t b = r_wptr << 2;
    wr(SDMA0_GFX_RB_WPTR, (uint32_t)b);
    wr(SDMA0_GFX_RB_WPTR_HI, (uint32_t)(b >> 32));
}

/* a fence after what was emitted, committed, waited for: microseconds, or -1 */
static long fence_wait(uint32_t ms)
{
    uint32_t seq = ++r_seq;
    uint64_t a = gpu_vram_mc(E_SCRATCH);
    emit(OP_FENCE);
    emit((uint32_t)a);
    emit((uint32_t)(a >> 32));
    emit(seq);
    uint64_t t0 = clock_us();
    commit();
    volatile uint32_t *f = vp(E_SCRATCH);
    while (*f != seq) {
        if (clock_us() - t0 > (uint64_t)ms * 1000) return -1;
        __asm__ volatile ("pause");
    }
    return (long)(clock_us() - t0);
}

static void sdma_halt(void)
{
    wr(SDMA0_GFX_RB_CNTL, rr(SDMA0_GFX_RB_CNTL) & ~1u);
    wr(SDMA0_GFX_IB_CNTL, rr(SDMA0_GFX_IB_CNTL) & ~1u);
    wr(SDMA0_F32_CNTL, rr(SDMA0_F32_CNTL) | 1);
}

/* the module is going: the engine stops; the compositor's copies are the CPU's again */
void gpu_engines_stop(void)
{
    gpu_accel_stop();
    gpu_compose_sdma_stop();
    if (!g.sdma_on) return;
    g.sdma_present = 0;
    sdma_halt();
    g.sdma_on = 0;
}

static int sdma_start(void)
{
    vzero(E_SCRATCH, 0x1000);
    vzero(E_RING, RING_DW * 4);
    announce("sdma: starting the engine and its gfx ring (VRAM, no doorbell)");
    /* sdma_v4_0.c's golden settings for 4.1 and Raven 1 */
    golden(SDMA0_CHICKEN_BITS, 0xfe931f07, 0x02831d07);
    golden(SDMA0_CLK_CTRL, 0xffffffff, 0x3f000100);
    golden(SDMA0_GFX_IB_CNTL, 0x800f0111, 0x00000100);
    golden(SDMA0_GFX_RB_WPTR_POLL_CNTL, 0xfffffff7, 0x00403000);
    golden(SDMA0_POWER_CNTL, 0xfc3fffff, 0x40000051);
    golden(SDMA0_UTCL1_PAGE, 0x000003ff, 0x000003e0);
    golden(SDMA0_UTCL1_WATERMK, 0xfc000000, 0x00000000);
    golden(SDMA0_GB_ADDR_CONFIG, 0x0018773f, 0x00000002);
    golden(SDMA0_GB_ADDR_CONFIG_READ, 0x0018773f, 0x00000002);
    wr(SDMA0_F32_CNTL, rr(SDMA0_F32_CNTL) & ~1u);            /* unhalt */
    wr(SDMA0_CNTL, rr(SDMA0_CNTL) | 0x40000);                /* AUTO_CTXSW_ENABLE */
    wr(SDMA0_UTCL1_TIMEOUT, 0x00800080);
    wr(SDMA0_SEM_WAIT_FAIL_TIMER_CNTL, 0);
    uint32_t rb = rr(SDMA0_GFX_RB_CNTL) & ~(0x7Eu | 1u);
    rb |= 12u << 1;                                          /* RB_SIZE: 2^12 dwords */
    wr(SDMA0_GFX_RB_CNTL, rb);
    wr(SDMA0_GFX_RB_RPTR, 0);
    wr(SDMA0_GFX_RB_RPTR_HI, 0);
    wr(SDMA0_GFX_RB_WPTR, 0);
    wr(SDMA0_GFX_RB_WPTR_HI, 0);
    uint64_t wb = gpu_vram_mc(E_SCRATCH + 256), ring = gpu_vram_mc(E_RING);
    wr(SDMA0_GFX_RB_RPTR_ADDR_HI, (uint32_t)(wb >> 32));
    wr(SDMA0_GFX_RB_RPTR_ADDR_LO, (uint32_t)wb & ~3u);
    rb |= 0x1000;                                            /* RPTR_WRITEBACK_ENABLE */
    wr(SDMA0_GFX_RB_BASE, (uint32_t)(ring >> 8));
    wr(SDMA0_GFX_RB_BASE_HI, (uint32_t)(ring >> 40));
    r_wptr = 0;
    wr(SDMA0_GFX_MINOR_PTR_UPDATE, 1);
    wr(SDMA0_GFX_DOORBELL, rr(SDMA0_GFX_DOORBELL) & ~0x10000000u);
    wr(SDMA0_GFX_RB_WPTR, 0);
    wr(SDMA0_GFX_RB_WPTR_HI, 0);
    wr(SDMA0_GFX_MINOR_PTR_UPDATE, 0);
    wr(SDMA0_GFX_RB_WPTR_POLL_ADDR_LO, 0);
    wr(SDMA0_GFX_RB_WPTR_POLL_ADDR_HI, 0);
    wr(SDMA0_GFX_RB_WPTR_POLL_CNTL, rr(SDMA0_GFX_RB_WPTR_POLL_CNTL) & ~4u);   /* F32_POLL_ENABLE off */
    wr(SDMA0_GFX_RB_CNTL, rb | 1);                           /* RB_ENABLE */
    wr(SDMA0_GFX_IB_CNTL, rr(SDMA0_GFX_IB_CNTL) | 1);
    wr(SDMA0_CNTL, rr(SDMA0_CNTL) | 2);                      /* UTC_L1_ENABLE */
    wr(SDMA0_F32_CNTL, rr(SDMA0_F32_CNTL) & ~1u);
    task_sleep_ms(5);
    dump("started");
    /* the ring test: one dword written into VRAM */
    uint64_t a = gpu_vram_mc(E_SCRATCH + 4);
    emit(OP_WRITE);                                          /* WRITE_LINEAR */
    emit((uint32_t)a);
    emit((uint32_t)(a >> 32));
    emit(0);                                                 /* 1 dword */
    emit(0xDEADBEEF);
    uint64_t t0 = clock_us();
    commit();
    while (vp(E_SCRATCH)[1] != 0xDEADBEEF && clock_us() - t0 < 200000) __asm__ volatile ("pause");
    if (vp(E_SCRATCH)[1] != 0xDEADBEEF) { dump("ring test: nothing written"); return -1; }
    gi("sdma: ring test: 0xDEADBEEF written into VRAM in %u us (rptr %u bytes, written back %u)",
       (unsigned)(clock_us() - t0), rr(SDMA0_GFX_RB_RPTR), vp(E_SCRATCH)[64]);
    long us = fence_wait(200);
    if (us < 0) { dump("fence: not signalled"); return -1; }
    gi("sdma: fence %u signalled in %ld us", r_seq, us);
    return 0;
}

/* ------------------------------------------------------------ 5. GART */
static int tlb_flush(void)
{
    uint64_t t0 = clock_us();
    int sem = 0;
    while (clock_us() - t0 < 100000) if ((sem = (int)(rr(VM_INVALIDATE_ENG17_SEM) & 1)) != 0) break;
    wr(VM_INVALIDATE_ENG17_REQ, 1u | 0x40000u | 0x80000u | 0x100000u | 0x200000u | 0x400000u);
    t0 = clock_us();
    while (!(rr(VM_INVALIDATE_ENG17_ACK) & 1) && clock_us() - t0 < 100000) { }
    int ok = (int)(rr(VM_INVALIDATE_ENG17_ACK) & 1);
    if (sem) wr(VM_INVALIDATE_ENG17_SEM, 0);
    return ok ? 0 : -1;
}

static void gart_off(void)
{
    if (!save_l1) return;
    wr(VM_CONTEXT0_CNTL, save_ctx0);
    wr(MC_VM_MX_L1_TLB_CNTL, save_l1);
    wr(VM_L2_CNTL, save_l2);
    tlb_flush();
    gart_on = 0;
    gi("gart: the memory hub is back as it was (l1 %08x, l2 %08x, context 0 %08x)", save_l1, save_l2, save_ctx0);
}

static int gart_start(void)
{
    volatile uint32_t *pt = vp(E_PT);
    for (uint32_t i = 0; i < GART_PAGES * 2; i++) pt[i] = 0;
    gart_mc = (g.fb_mc_top + 0x40000000ull) & ~0x3FFFFFFFull;
    gart_used = 0;
    save_l1 = rr(MC_VM_MX_L1_TLB_CNTL);
    save_l2 = rr(VM_L2_CNTL);
    save_ctx0 = rr(VM_CONTEXT0_CNTL);
    gi("gart: before: l1 tlb %08x, l2 %08x %08x %08x %08x, context 0 %08x, agp %06x..%06x base %06x, aperture %06x..%06x",
       save_l1, save_l2, rr(VM_L2_CNTL2), rr(VM_L2_CNTL3), rr(VM_L2_CNTL4), save_ctx0, rr(MC_VM_AGP_BOT),
       rr(MC_VM_AGP_TOP), rr(MC_VM_AGP_BASE), rr(MC_VM_SYSTEM_APERTURE_LOW_ADDR), rr(MC_VM_SYSTEM_APERTURE_HIGH_ADDR));
    announce("gart: turning on VMID 0's page table in the memory hub (MMHUB, as Linux's mmhub_v1_0)");
    uint64_t base = (g.fb_phys + E_PT) | 1, end = gart_mc + (uint64_t)GART_PAGES * 4096 - 1;
    uint64_t dummy = g.fb_phys + E_DUMMY;
    wr(VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32, (uint32_t)base);
    wr(VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32, (uint32_t)(base >> 32));
    wr(VM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32, (uint32_t)(gart_mc >> 12));
    wr(VM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32, (uint32_t)(gart_mc >> 44));
    wr(VM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32, (uint32_t)(end >> 12));
    wr(VM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32, (uint32_t)(end >> 44));
    wr(VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32, (uint32_t)(dummy >> 12));
    wr(VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32, (uint32_t)(dummy >> 44));
    uint32_t l1 = save_l1 & ~(0x18u | 0x20u | 0x40u | 0x1800u);
    l1 |= 1u | (3u << 3) | 0x40u | (3u << 11) | 0x2000u;    /* L1 on, mode 3, advanced driver model, UC, ATC */
    wr(MC_VM_MX_L1_TLB_CNTL, l1);
    uint32_t l2 = save_l2 | 1u | 2u;                         /* L2 cache, fragment processing */
    l2 &= ~(0x100u | 0x40000u | 0x180000u | 0x3E00000u);
    l2 |= 1u << 19;
    wr(VM_L2_CNTL, l2);
    wr(VM_L2_CNTL2, rr(VM_L2_CNTL2) | 3u);                   /* invalidate L1 TLBs and the L2 */
    wr(VM_CONTEXT0_CNTL, (save_ctx0 | 1u) & ~(6u | 0x80u));  /* on, depth 0 (flat), no retry */
    int f = tlb_flush();
    gart_on = 1;
    gi("gart: on: GPU addresses %llx..%llx (%u pages, table at VRAM %x), l1 %08x l2 %08x context 0 %08x, tlb flush %s",
       (unsigned long long)gart_mc, (unsigned long long)end, GART_PAGES, E_PT, rr(MC_VM_MX_L1_TLB_CNTL),
       rr(VM_L2_CNTL), rr(VM_CONTEXT0_CNTL), f ? "timed out" : "acknowledged");
    return 0;
}

/* system RAM [p, p+bytes) for the GPU (snooped): its GPU address, or 0 */
static uint64_t gart_map(const void *p, uint32_t bytes)
{
    uint64_t pa = (uint64_t)(uintptr_t)p & ~0xFFFull;
    uint32_t n = (uint32_t)(((uint64_t)(uintptr_t)p + bytes - pa + 4095) >> 12);
    if (!gart_on || gart_used + n > gart_lim) return 0;
    volatile uint32_t *pt = vp(E_PT);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t e = (pa + (uint64_t)i * 4096) | 0x01 | 0x02 | 0x04 | 0x10 | 0x20 | 0x40 | (3ull << 57);
        pt[(gart_used + i) * 2] = (uint32_t)e;
        pt[(gart_used + i) * 2 + 1] = (uint32_t)(e >> 32);
    }
    uint64_t mc = gart_mc + (uint64_t)gart_used * 4096 + ((uint64_t)(uintptr_t)p & 0xFFF);
    gart_used += n;
    __asm__ volatile ("mfence" ::: "memory");
    tlb_flush();
    gpu_gfx_gart_changed();                  /* the graphics hub reads the same table */
    return mc;
}

/* the page behind a GART address handed out before is this one from now on (a user fence's slot, reused) */
static void gart_move(uint64_t mc, uint64_t pa)
{
    volatile uint32_t *pt = vp(E_PT);
    uint32_t i = (uint32_t)((mc - gart_mc) >> 12);
    uint64_t e = (pa & ~0xFFFull) | 0x01 | 0x02 | 0x04 | 0x10 | 0x20 | 0x40 | (3ull << 57);
    pt[i * 2] = (uint32_t)e;
    pt[i * 2 + 1] = (uint32_t)(e >> 32);
    __asm__ volatile ("mfence" ::: "memory");
    tlb_flush();
    gpu_gfx_gart_changed();
}

static int gart_test(void)
{
    static uint32_t page[1024] __attribute__((aligned(4096)));
    for (int i = 0; i < 1024; i++) page[i] = 0;
    uint64_t a = gart_map(page, sizeof page);
    if (!a) { gi("sdma failed: gart: no room"); return -1; }
    announce("gart: the engine writes into a page of system RAM through the GART");
    emit(OP_WRITE);
    emit((uint32_t)(a + 64));
    emit((uint32_t)((a + 64) >> 32));
    emit(1);                                                 /* 2 dwords */
    emit(0xCAFEF00D);
    emit(0x600DF00D);
    long us = fence_wait(200);
    if (us < 0 || page[16] != 0xCAFEF00D || page[17] != 0x600DF00D) {
        dump("gart test");
        gi("sdma failed: gart: system RAM page %p reads %08x %08x after the write (fence %ld us)", (void *)page,
           page[16], page[17], us);
        return -1;
    }
    gi("gart: the engine wrote system RAM at %p (GPU address %llx) in %ld us; the CPU sees it (snooped)",
       (void *)page, (unsigned long long)a, us);
    return 0;
}

/* What gpu_gfx.c needs from this stage: the PSP's ring for the GFX firmware,
 * the SMU, and the GART's table (the graphics hub's VMID 0 uses it too). */
int gpu_psp_load_fw(const char *what, uint32_t type, uint64_t mc, uint32_t bytes)
{
    if (!psp_up) { gi("psp: no ring (the sdma stage did not create one); cannot load %s", what); return -1; }
    uint32_t b[4] = { (uint32_t)mc, (uint32_t)(mc >> 32), bytes, type };
    return psp_cmd(what, PSP_CMD_LOAD_IP_FW, b, 4);
}

uint32_t gpu_smu_msg(uint32_t msg, uint32_t arg, uint32_t *out) { return smu_msg(msg, arg, out); }

int gpu_gart_get(uint64_t *mc, uint64_t *end, uint64_t *table_pa)
{
    if (!gart_on) return -1;
    *mc = gart_mc;
    *end = gart_mc + (uint64_t)GART_PAGES * 4096 - 1;
    *table_pa = g.fb_phys + E_PT;
    return 0;
}

uint64_t gpu_gart_map(const void *p, uint32_t bytes) { return gart_map(p, bytes); }

/* ------------------------------------------------------------ the stage */
int gpu_engines_start(void)
{
    struct fw f;
    if (gpu_fail_here("sdma")) return -1;
    if (vram_window()) return -1;
    if (fw_read("/firmware/amdgpu/raven_sdma.bin", &f)) { if (f.data) kmfree(f.data); return -1; }
    g.sdma_fw_ver = f.ver;
    gi("sdma0: before: f32 %08x cntl %08x status %08x, smu answer %08x", rr(SDMA0_F32_CNTL), rr(SDMA0_CNTL),
       rr(SDMA0_STATUS_REG), rr(MP1_SMN_C2PMSG_90));
    const char *how = "psp";
    if (!gpu_flag("psp", 1)) {
        how = "direct (gpu.psp=0)";
        direct_load(&f);
    } else if (psp_load_sdma(&f)) {
        how = "direct (the psp refused)";
        gi("sdma: the PSP did not load the firmware; writing it straight into the engine instead");
        direct_load(&f);
    }
    kmfree(f.data);
    uint32_t v = 0, a;
    announce("smu: asking for its version, then to power the SDMA block up");
    a = smu_msg(SMU_GET_VERSION, 0, &v);
    gi("smu: version %08x (answer %u)", v, a);
    a = smu_msg(SMU_POWERUP_SDMA, 0, 0);
    gi("smu: power up SDMA: answer %u", a);
    if (sdma_start()) { sdma_halt(); gi("sdma failed: the ring test did not pass (firmware by %s)", how); return -1; }
    if (gart_start() || gart_test()) { sdma_halt(); gart_off(); return -1; }
    g.sdma_on = 1;
    gi("sdma: on: firmware %u by %s, gfx ring of %u dwords at VRAM %x, GART %llx (%u MiB)", f.ver, how, RING_DW,
       E_RING, (unsigned long long)gart_mc, GART_PAGES >> 8);
    /* the compositor's frames: its back buffer through the GART, copied
     * into the flip buffers by the engine (gpu.sdmapresent=0: the CPU) */
    if (gpu_flag("sdmapresent", 1) && g.flip_on) {
        scene_mc = gart_map(vga_backbuf(), (uint32_t)vga_w * (uint32_t)vga_h * 4);
        g.sdma_present = scene_mc != 0;
        gi("sdma: present: %s (the back buffer %p at GPU address %llx)", g.sdma_present ? "on, the engine copies the "
           "compositor's rectangles into the flip buffers" : "off, no GART room", (void *)vga_backbuf(),
           (unsigned long long)scene_mc);
        gpu_compose_sdma_start();
        gpu_accel_start();                   /* the compositor's fills and copies */
    }
    return 0;
}

/* ------------------------------------------------------------ present */
/* one rectangle of the scene into a flip buffer (COPY_LINEAR_SUB_WINDOW, 4-byte
 * elements; pitches and sizes minus one); committed at once */
int gpu_sdma_rect(uint64_t dst, int dpitch, int x, int y, int w, int h)
{
    if (!g.sdma_present || w <= 0 || h <= 0) return -1;
    emit(OP_COPY | (4u << 8) | (2u << 29));
    emit((uint32_t)scene_mc);
    emit((uint32_t)(scene_mc >> 32));
    emit((uint32_t)x | (uint32_t)y << 16);
    emit((uint32_t)(vga_w - 1) << 13);
    emit((uint32_t)(vga_w * vga_h - 1));
    emit((uint32_t)dst);
    emit((uint32_t)(dst >> 32));
    emit((uint32_t)x | (uint32_t)y << 16);
    emit((uint32_t)(dpitch - 1) << 13);
    emit((uint32_t)(dpitch * vga_h - 1));
    emit((uint32_t)(w - 1) | (uint32_t)(h - 1) << 16);
    emit(0);
    commit();
    queued++;
    g.sdma_rects++;
    return 0;
}

int gpu_sdma_sync(void)
{
    if (!queued) return 0;
    queued = 0;
    long us = fence_wait(100);
    if (us < 0) {
        dump("present: no fence");
        g.sdma_present = 0;
        gi("sdma present failed: the engine did not finish a frame within 100 ms; the CPU copies frames again");
        return -1;
    }
    g.sdma_frames++;
    g.sdma_us += (uint64_t)us;
    return 0;
}

/* ------------------------------------------------------------ compositi (gpu.compose_sdma, on for the test
 * laptop test; =0 turns it off): vga.c's copy engine.  The compositor hands over the rectangles where one
 * opaque window covers everything; the engine copies them from the window's pixels into the
 * back buffer (both system RAM, through the GART) while the CPU composes the
 * rest, then the CPU draws what lies above.  Windows are mapped into the top
 * CW_PAGES of the GART on first use, keyed by their RAM address (all RAM is
 * identity-mapped, a block is contiguous); a full window starts over.  The
 * compositor checks the engine's pixels against the windows' (wm.c). */
#define CW_PAGES 6144u                       /* 24 MiB */
#define CW_BASE  (GART_PAGES - CW_PAGES)
#define CW_MAPS  32
static int cw_on, cw_q, cw_n;
static int ra_pool_on;                      /* the pool has the window (below) */
static uint32_t cw_used;
static struct { uint64_t pa; uint32_t bytes, page; } cw_map[CW_MAPS];
uint64_t gpu_cw_maps, gpu_cw_resets;

static uint64_t cw_mc(const void *p, uint32_t bytes)
{
    uint64_t pa = (uint64_t)(uintptr_t)p;
    for (int i = 0; i < cw_n; i++)
        if (cw_map[i].pa == pa && cw_map[i].bytes >= bytes) return gart_mc + (uint64_t)cw_map[i].page * 4096 + (pa & 0xFFF);
    uint32_t n = (uint32_t)(((pa & 0xFFF) + bytes + 4095) >> 12);
    if (n > CW_PAGES) return 0;
    if (cw_used + n > CW_PAGES || cw_n >= CW_MAPS) {
        if (cw_q) return 0;                  /* rectangles in flight read the old ones */
        cw_used = 0;
        cw_n = 0;
        gpu_cw_resets++;
    }
    volatile uint32_t *pt = vp(E_PT);
    uint32_t first = CW_BASE + cw_used;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t e = ((pa & ~0xFFFull) + (uint64_t)i * 4096) | 0x01 | 0x02 | 0x04 | 0x10 | 0x20 | 0x40 | (3ull << 57);
        pt[(first + i) * 2] = (uint32_t)e;
        pt[(first + i) * 2 + 1] = (uint32_t)(e >> 32);
    }
    __asm__ volatile ("mfence" ::: "memory");
    if (tlb_flush() < 0) return 0;
    cw_map[cw_n].pa = pa; cw_map[cw_n].bytes = bytes; cw_map[cw_n].page = first;
    cw_n++;
    cw_used += n;
    gpu_cw_maps++;
    return gart_mc + (uint64_t)first * 4096 + (pa & 0xFFF);
}

static int cs_copy(const struct vga_blit_op *op)
{
    if (!cw_on || ra_pool_on || !g.sdma_present || !op || op->w <= 0 || op->h <= 0 || op->spitch <= 0) return -1;
    if (op->sx < 0 || op->sy < 0 || op->dx < 0 || op->dy < 0 || op->sx + op->w > op->spitch ||
        op->dx + op->w > vga_w || op->dy + op->h > vga_h || op->sx > 16383 || op->sy > 16383) return -1;
    int sh = (int)(op->sbytes / 4u / (uint32_t)op->spitch);
    if (op->sy + op->h > sh) return -1;
    uint64_t src = cw_mc(op->src, op->sbytes);
    if (!src || (src & 3)) return -1;
    emit(OP_COPY | (4u << 8) | (2u << 29));  /* linear sub-window, 4-byte pixels */
    emit((uint32_t)src);
    emit((uint32_t)(src >> 32));
    emit((uint32_t)op->sx | (uint32_t)op->sy << 16);
    emit((uint32_t)(op->spitch - 1) << 13);
    emit((uint32_t)(op->spitch * sh - 1));
    emit((uint32_t)scene_mc);
    emit((uint32_t)(scene_mc >> 32));
    emit((uint32_t)op->dx | (uint32_t)op->dy << 16);
    emit((uint32_t)(vga_w - 1) << 13);
    emit((uint32_t)(vga_w * vga_h - 1));
    emit((uint32_t)(op->w - 1) | (uint32_t)(op->h - 1) << 16);
    emit(0);
    cw_q++;
    return 0;
}

static int cs_sync(void)
{
    if (!cw_q) return 0;
    cw_q = 0;
    if (fence_wait(100) < 0) {               /* committed with the fence */
        cw_on = 0;
        return -1;
    }
    return 0;
}

static const struct vga_blitter cs_blt = { "sdma", cs_copy, cs_sync };

/* after the engine's present is on (bring-up, or a reload's adopt) */
void gpu_compose_sdma_start(void)
{
    if (cw_on || !g.sdma_present) return;
    if (!gpu_flag("compose_sdma", 1)) {         /* owner on for a test on the test laptop; it checks itself */
        gi("compose: sdma: off (gpu.compose_sdma=0 on the command line)");
        return;
    }
    if (gpu_fail_here("compose_sdma") || gart_used > CW_BASE) {
        gi("compose: sdma failed: %s; the CPU composes", gart_used > CW_BASE ? "no GART room" : "gpu.fail");
        return;
    }
    gart_lim = CW_BASE;
    cw_used = 0;
    cw_n = cw_q = 0;
    cw_on = 1;
    vga_set_blitter(&cs_blt, gpu_self);
    gi("compose: sdma: on: the engine copies opaque windows into the scene (GART window of %u MiB at %llx)",
       CW_PAGES >> 8, (unsigned long long)(gart_mc + (uint64_t)CW_BASE * 4096));
}

void gpu_compose_sdma_stop(void)
{
    if (vga_blitter() == &cs_blt) vga_set_blitter(0, 0);
    cw_on = 0;
}

/* ------------------------------------------------------------ gfxaccel
 * dv-compositor's fills and copies (kernel/gfxaccel.h) on the SDMA engine: the scene is the back buffer
 * the present copies already read through the GART (scene_mc); the pool takes the composition window's
 * GART pages (CW_*, which the in-kernel compositor used before it left the kernel; its blitter is off
 * while the pool is mapped).  Fills: CONSTANT_FILL, one packet per row (one for whole rows); copies:
 * COPY_LINEAR_SUB_WINDOW as the present's.  The GART pages are snooped, so the engine and the CPU see
 * each other's writes and the CPU composes the other rectangles meanwhile (async).  A batch that does
 * not finish within 100 ms turns the engine's present copies off too (the engine is stuck). */
#define RA_BUDGET 3000u                      /* dwords per batch: the ring (RING_DW) is empty at its start */
static void fill_pkt(uint64_t dst, uint32_t value, uint32_t bytes);
static uint64_t ra_pool_mc;
static uint32_t ra_pool_bytes, ra_dw, ra_seq;
uint64_t gpu_accel_batches, gpu_accel_us;     /* gpuinfo */

static int ra_map_pool(void *pool, uint32_t bytes)
{
    if (!g.sdma_present || ((uintptr_t)pool & 4095) || bytes > CW_PAGES * 4096u || gart_used > CW_BASE) return -1;
    cw_on = 0;                               /* the in-kernel blitter's window is the pool's from now on */
    cw_n = 0;
    cw_used = 0;
    gart_lim = CW_BASE;
    volatile uint32_t *pt = vp(E_PT);
    uint64_t pa = (uint64_t)(uintptr_t)pool;
    for (uint32_t i = 0; i < bytes >> 12; i++) {
        uint64_t e = (pa + (uint64_t)i * 4096) | 0x01 | 0x02 | 0x04 | 0x10 | 0x20 | 0x40 | (3ull << 57);
        pt[(CW_BASE + i) * 2] = (uint32_t)e;
        pt[(CW_BASE + i) * 2 + 1] = (uint32_t)(e >> 32);
    }
    __asm__ volatile ("mfence" ::: "memory");
    if (tlb_flush() < 0) return -1;
    gpu_gfx_gart_changed();
    ra_pool_mc = gart_mc + (uint64_t)CW_BASE * 4096;
    ra_pool_bytes = bytes;
    ra_pool_on = 1;
    gi("accel: the pool (%u MiB) at GPU address %llx", bytes >> 20, (unsigned long long)ra_pool_mc);
    return 0;
}

static void ra_unmap_pool(void) { ra_pool_on = 0; }

/* a surface's GPU address of its pixel (0, 0), its pitch and its rows */
static uint64_t ra_base(const struct gxa_surf *s, uint32_t *pitch, uint32_t *rows)
{
    if (s->mem == GXA_SCENE) { *pitch = (uint32_t)vga_w; *rows = (uint32_t)vga_h; return scene_mc; }
    if (!ra_pool_on) return 0;
    *pitch = s->pitch;
    *rows = (ra_pool_bytes - s->off) / (s->pitch * 4u);
    if (*rows > 16384) *rows = 16384;
    return ra_pool_mc + s->off;
}

static int ra_fill(const struct gxa_surf *d, int x, int y, int w, int h, uint32_t color)
{
    uint32_t pitch, rows;
    if (!g.sdma_present) return -1;
    uint64_t b = ra_base(d, &pitch, &rows);
    if (!b) return -1;
    int whole = x == 0 && (uint32_t)w == pitch;
    uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u;
    uint32_t need = whole ? 5u * ((bytes + 0x3FFFFFu) / 0x400000u) : 5u * (uint32_t)h;
    if (ra_dw + need > RA_BUDGET) return -1;
    if (whole) fill_pkt(b + (uint64_t)y * pitch * 4u, color, bytes);
    else
        for (int j = 0; j < h; j++) fill_pkt(b + ((uint64_t)(y + j) * pitch + (uint64_t)x) * 4u, color, (uint32_t)w * 4u);
    ra_dw += need;
    return 0;
}

static int ra_copy(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int h)
{
    uint32_t dp, dr, sp, sr;
    if (!g.sdma_present || ra_dw + 13 > RA_BUDGET) return -1;
    uint64_t db = ra_base(d, &dp, &dr), sb = ra_base(s, &sp, &sr);
    if (!db || !sb || (uint32_t)(sy + h) > sr || (uint32_t)(dy + h) > dr) return -1;
    emit(OP_COPY | (4u << 8) | (2u << 29));  /* linear sub-window, 4-byte pixels */
    emit((uint32_t)sb);
    emit((uint32_t)(sb >> 32));
    emit((uint32_t)sx | (uint32_t)sy << 16);
    emit((sp - 1) << 13);
    emit(sp * sr - 1);
    emit((uint32_t)db);
    emit((uint32_t)(db >> 32));
    emit((uint32_t)dx | (uint32_t)dy << 16);
    emit((dp - 1) << 13);
    emit(dp * dr - 1);
    emit((uint32_t)(w - 1) | (uint32_t)(h - 1) << 16);
    emit(0);
    ra_dw += 13;
    return 0;
}

static int ra_kick(void)
{
    uint64_t a = gpu_vram_mc(E_SCRATCH);
    ra_seq = ++r_seq;
    emit(OP_FENCE);
    emit((uint32_t)a);
    emit((uint32_t)(a >> 32));
    emit(ra_seq);
    commit();
    ra_dw = 0;
    gpu_accel_batches++;
    return 0;
}

static int ra_wait(void)
{
    volatile uint32_t *f = vp(E_SCRATCH);
    uint64_t t0 = clock_us();
    while ((int32_t)(*f - ra_seq) < 0) {
        if (clock_us() - t0 > 100000) {
            dump("accel: no fence");
            g.sdma_present = 0;
            gi("accel failed: a batch of the compositor's did not finish within 100 ms; the CPU draws and copies frames again");
            return -1;
        }
        __asm__ volatile ("pause");
    }
    gpu_accel_us += clock_us() - t0;
    return 0;
}

static const struct gxa_engine ra_engine = {
    "radeon-sdma", GXA_CAP_FILL | GXA_CAP_COPY | GXA_CAP_ASYNC, CW_PAGES * 4096u,
    ra_map_pool, ra_unmap_pool, ra_fill, ra_copy, ra_kick, ra_wait
};

/* after the engine's present is on (bring-up, or a reload's adopt); gpu.accel=0 keeps it off */
void gpu_accel_start(void)
{
    if (!g.sdma_present) return;
    if (!gpu_flag("accel", 1)) { gi("accel: off (gpu.accel=0 on the command line)"); return; }
    if (gpu_fail_here("accel")) return;
    ra_dw = 0;
    gxa_register(&ra_engine, gpu_self);
}

void gpu_accel_stop(void) { gxa_unregister(&ra_engine); }

/* ------------------------------------------------------------ self-test */
static void fill_pkt(uint64_t dst, uint32_t value, uint32_t bytes)
{
    for (uint32_t done = 0; done < bytes; done += 0x400000) {
        uint32_t n = bytes - done < 0x400000 ? bytes - done : 0x400000;
        emit(OP_CONST_FILL | (2u << 30));                    /* dword fill */
        emit((uint32_t)(dst + done));
        emit((uint32_t)((dst + done) >> 32));
        emit(value);
        emit(n - 1);
    }
}

static void copy_pkt(uint64_t dst, uint64_t src, uint32_t bytes)
{
    for (uint32_t done = 0; done < bytes; done += 0x400000) {
        uint32_t n = bytes - done < 0x400000 ? bytes - done : 0x400000;
        emit(OP_COPY);                                       /* COPY_LINEAR */
        emit(n - 1);
        emit(0);
        emit((uint32_t)(src + done));
        emit((uint32_t)((src + done) >> 32));
        emit((uint32_t)(dst + done));
        emit((uint32_t)((dst + done) >> 32));
    }
}

static uint32_t pat(uint32_t i) { return i * 2654435761u ^ 0xA5A5A5A5u; }

/* MB/s (10^6 bytes) of n bytes in us microseconds */
static uint32_t mbs(uint32_t n, long us) { return us > 0 ? (uint32_t)((uint64_t)n / (uint64_t)us) : 0; }

int gpu_sdma_test(char *res, int cap)
{
    const uint32_t N = 8u << 20, W = N / 4;
    int fail = 0;
    if (!g.sdma_on) { ksnprintf(res, (size_t)cap, "off"); return 1; }
    if (!eng_src) eng_src = mod_dma_alloc(gpu_self, N, 4096);   /* the module's: freed when it goes */
    if (!eng_back) eng_back = mod_dma_alloc(gpu_self, N, 4096);
    uint32_t *src = eng_src, *back = eng_back;
    if (!src || !back) { ksnprintf(res, (size_t)cap, "no memory for the test"); return 1; }
    volatile uint32_t *vr = vp(E_TEST);                      /* the carve-out: what the engine wrote */
    uint64_t vmc = gpu_vram_mc(E_TEST);
    /* the CPU, for comparison: into the off-screen flip buffer, which is
     * mapped write-combining like the VBE framebuffer (saved and put back
     * by the engine; the desktop cannot present meanwhile: no sleeps here) */
    long hid = gpu_hidden_buffer();
    uint32_t M = (uint32_t)vga_fb_pitch() * (uint32_t)vga_h * 4;
    long cpu_fill = -1, cpu_copy = -1;
    uint32_t restored = 0;
    for (uint32_t i = 0; i < W; i++) src[i] = pat(i);
    if (hid >= 0 && M <= N) {
        uint64_t hmc = gpu_vram_mc((uint64_t)hid), save = vmc + N;
        uint32_t *wc = (uint32_t *)(uintptr_t)gpu_vram_cpu((uint64_t)hid);
        copy_pkt(save, hmc, M);
        if (fence_wait(2000) >= 0) {
            uint64_t t0 = clock_us();
            memset(wc, 0x11, M);
            __asm__ volatile ("sfence" ::: "memory");
            cpu_fill = (long)(clock_us() - t0);
            t0 = clock_us();
            memcpy(wc, src, M);
            __asm__ volatile ("sfence" ::: "memory");
            cpu_copy = (long)(clock_us() - t0);
            wr(HDP_MEM_COHERENCY_FLUSH_CNTL, 0);
            (void)rr(HDP_MEM_COHERENCY_FLUSH_CNTL);
            copy_pkt(hmc, save, M);
            if (fence_wait(2000) >= 0) {             /* the buffer is as it was */
                volatile uint32_t *h = vp((uint32_t)hid), *sv = vp(E_TEST + N);
                for (uint32_t i = 0; i < M / 4; i++) if (h[i] == sv[i]) restored++;
            }
        }
        gi("sdma test: the off-screen flip buffer (VRAM %lx) saved, written by the CPU, put back: %u of %u words as "
           "before", hid, restored, M / 4);
        if (restored != M / 4) fail++;
    }
    /* fill: the engine */
    fill_pkt(vmc, 0x5A5AC3C3, N);
    long dma_fill = fence_wait(2000);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < W; i++) if (vr[i] != 0x5A5AC3C3) bad++;
    gi("sdma test: fill 8 MiB of VRAM: engine %ld us (%u MB/s); the CPU, %u bytes write-combined: %ld us (%u MB/s); "
       "%u words wrong", dma_fill, mbs(N, dma_fill), M, cpu_fill, mbs(M, cpu_fill), bad);
    if (dma_fill < 0 || bad) fail++;
    /* RAM -> VRAM: what the compositor's present does */
    for (uint32_t i = 0; i < W; i++) back[i] = 0;
    if (!eng_smc) eng_smc = gart_map(src, N);
    if (!eng_bmc) eng_bmc = gart_map(back, N);
    uint64_t smc = eng_smc, bmc = eng_bmc;
    long dma_copy = -1, dma_back = -1;
    bad = 0;
    if (smc && bmc) {
        copy_pkt(vmc, smc, N);
        dma_copy = fence_wait(2000);
        for (uint32_t i = 0; i < W; i++) if (vr[i] != pat(i)) bad++;
    }
    gi("sdma test: copy 8 MiB RAM -> VRAM: engine %ld us (%u MB/s); the CPU (memcpy, write-combined, as VBE presents): "
       "%ld us (%u MB/s); %u words wrong", dma_copy, mbs(N, dma_copy), cpu_copy, mbs(M, cpu_copy), bad);
    if (dma_copy < 0 || bad) fail++;
    uint32_t bad2 = 0;
    if (smc && bmc) {
        copy_pkt(bmc, vmc, N);
        dma_back = fence_wait(2000);
        for (uint32_t i = 0; i < W; i++) if (back[i] != pat(i)) bad2++;
    }
    gi("sdma test: copy 8 MiB VRAM -> RAM: engine %ld us (%u MB/s); %u words wrong (the CPU reads them cached)",
       dma_back, mbs(N, dma_back), bad2);
    if (dma_back < 0 || bad2) fail++;
    /* fences: the engine's round trip */
    long sum = 0, worst = 0;
    int nf = 0;
    for (int i = 0; i < 100; i++) {
        long us = fence_wait(100);
        if (us < 0) break;
        sum += us;
        if (us > worst) worst = us;
        nf++;
    }
    gi("sdma test: %d of 100 fences, %ld us on average, %ld us at worst", nf, nf ? sum / nf : 0, worst);
    if (nf < 100) fail++;
    ksnprintf(res, (size_t)cap, "fill %u MB/s (CPU %u), RAM->VRAM %u MB/s (CPU %u), VRAM->RAM %u MB/s, %d of 5 checks failed",
              mbs(N, dma_fill), mbs(M, cpu_fill), mbs(N, dma_copy), mbs(M, cpu_copy), mbs(N, dma_back), fail);
    return fail ? 1 : 0;
}
