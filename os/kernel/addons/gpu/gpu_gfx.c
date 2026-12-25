/* gpu_gfx.c -- the graphics engine's command processors
 * (stage 4, gpu.gfx).  After the engines stage (the PSP's ring, the
 * GART, SDMA) it brings up the Vega 8's GFX block (GC 9.1, Raven 1) the way
 * Linux's gfx_v9_0.c and gfxhub_v1_0.c do, without power or clock gating:
 *   1. the CP and RLC firmware (raven_{ce,pfp,me,mec,rlc}.bin) through the PSP;
 *   2. the graphics hub: the system aperture as the memory hub has it, VMID 0
 *      on the GART, VMIDs 1-15 on 4-level page tables (gpu_vm.c fills them);
 *   3. golden registers, SH_MEM per VMID, the RLC with the clear state;
 *   4. the gfx ring (CP ME/PFP/CE, no doorbell): the clear state, a register
 *      write, a fence, an indirect buffer, and the CP's DMA (fill, copy);
 *   5. one compute queue (MEC1 pipe 0 queue 0, written straight into the
 *      hardware queue registers, doorbell 6): the same tests and a
 *      hand-assembled GFX9 shader that writes a buffer the CPU checks.
 * Every step logs "gpu: gfx: ..." before its writes.  A failure halts the CP
 * and the MEC, logs "gpu: gfx failed: <why>" with the engine's registers, and
 * leaves the display, SDMA and the GART as they were.
 *
 * VRAM from 48 MiB (below: the engines and its self-test):
 *   +0x00000 write-back page    +0x08000 shader code      +0x30000 compute ring
 *   +0x01000 the faults' page   +0x10000 kernel IBs (64K)  +0x40000 test buffers
 *   +0x02000 clear state (8K)   +0x20000 gfx ring (64K)   +0x100000 firmware staging (1 MiB)
 *   +0x04000 the queue's MQD    +0x05000 its EOP buffer
 * gpu_vm.c owns VRAM from 50 MiB up. */
#include "gpu_int.h"
#include "gpu_gfxregs.h"
#include "gpu_gfxdata.h"
#include "clock.h"
#include "task.h"
#include "vfs.h"

#define G_BASE      0x3000000u
#define G_WB        (G_BASE + 0x00000u)
#define G_DUMMY     (G_BASE + 0x01000u)
#define G_CSB       (G_BASE + 0x02000u)
#define G_MQD       (G_BASE + 0x04000u)
#define G_EOP       (G_BASE + 0x05000u)
#define G_SHADER    (G_BASE + 0x08000u)
#define G_IB        (G_BASE + 0x10000u)
#define G_IB_SIZE   0x10000u
#define G_GFXRING   (G_BASE + 0x20000u)
#define G_CRING     (G_BASE + 0x30000u)
#define G_TEST      (G_BASE + 0x40000u)
#define G_FW        (G_BASE + 0x100000u)
#define G_FW_SIZE   0x100000u
#define RING_BYTES  0x10000u

/* the write-back page, in dwords */
#define WB_GFX_RPTR   0
#define WB_GFX_WPTR   2
#define WB_C_RPTR     4
#define WB_C_WPTR     6
#define WB_GFX_FENCE  8
#define WB_C_FENCE   10
#define WB_TEST      16

/* PM4 (soc15d.h) */
#define PKT3(op, n)  ((3u << 30) | (((op) & 0xFFu) << 8) | (((uint32_t)(n) & 0x3FFFu) << 16))
#define OP_PM4_NOP              0x10
#define OP_SET_BASE         0x11
#define OP_CLEAR_STATE      0x12
#define OP_DISPATCH_DIRECT  0x15
#define OP_CONTEXT_CONTROL  0x28
#define OP_WRITE_DATA       0x37
#define OP_WAIT_REG_MEM     0x3C
#define OP_INDIRECT_BUFFER  0x3F
#define OP_PFP_SYNC_ME      0x42
#define OP_EVENT_WRITE      0x46
#define OP_RELEASE_MEM      0x49
#define OP_PREAMBLE_CNTL    0x4A
#define OP_DMA_DATA         0x50
#define OP_ACQUIRE_MEM      0x58
#define OP_SET_CONTEXT_REG  0x69
#define OP_SET_SH_REG       0x76
#define OP_SET_UCONFIG_REG  0x79
#define SH_START       0x2c00u
#define CONTEXT_START  0xa000u
#define UCONFIG_START  0xc000u
#define NOP_1          0xFFFF1000u      /* PKT3(NOP, 0x3FFF): one dword */

/* PSP firmware types (psp_gfx_if.h), SMU messages (rv_ppsmc.h) */
#define FW_CP_ME      1
#define FW_CP_PFP     2
#define FW_CP_CE      3
#define FW_CP_MEC     4
#define FW_CP_MEC_JT  5
#define FW_RLC_G      8
#define GFX_CP_DEBUG  0x307fu           /* mmCP_DEBUG (gc_9_0: 0x107f, base 0) */
#define FW_RLC_GPM    20                /* the RLC's save/restore lists (rlc header v2.1) */
#define FW_RLC_SRM    21
#define FW_RLC_CNTL   22
#define SMU_GET_VERSION     0x2
#define SMU_DISABLE_GFXOFF  0x8
#define SMU_RAVEN_KICKER    0x41e2b     /* Linux's is_raven_kicker(): from this SMU on, raven_kicker_rlc.bin */

#define DOORBELL_MEC0      6            /* AMDGPU_DOORBELL64_MEC_RING0 << 1, in dwords */
#define DOORBELL_GFX0      0x116        /* AMDGPU_DOORBELL64_GFX_RING0 << 1 (not used: no doorbell) */
#define DOORBELL_UQ_END    0x8a
#define INV_ENG_GFX        0            /* the graphics hub's invalidation engines */
#define INV_ENG_COMPUTE    1
#define INV_ENG_MMIO       17

struct gfx_ring {
    const char *name;
    int compute;
    uint32_t off;                       /* the ring in VRAM */
    uint32_t dw;                        /* its size in dwords */
    uint32_t rptr_wb, wptr_wb, fence_wb;   /* dword indices in the write-back page */
    uint64_t wptr;                      /* dwords emitted, never wraps */
    uint64_t seq;                       /* the last fence emitted */
    uint64_t pd[16];                    /* the page directory each VMID had in its last job here */
    int last_vmid;
    int on, hung;
};
static struct gfx_ring gfx_r[GPU_NRINGS] = {
    { "gfx", 0, G_GFXRING, RING_BYTES / 4, WB_GFX_RPTR, WB_GFX_WPTR, WB_GFX_FENCE, 0, 0, { 0 }, -1, 0, 0 },
    { "compute", 1, G_CRING, RING_BYTES / 4, WB_C_RPTR, WB_C_WPTR, WB_C_FENCE, 0, 0, { 0 }, -1, 0, 0 },
};
struct gpu_gfx_info gpu_gi;
static volatile uint8_t *gfx_db;        /* BAR2: the doorbells */
static int gfx_hub_on, gfx_started;
static uint32_t gfx_ib_used;            /* the kernel's IB area, bump-allocated per test */

/* not in struct gfx_ring (a reload with state hands that over as it is) */
struct gfx_job { uint64_t seq; int vmid, ctx; void *file; uint64_t at; };   /* at: when it was submitted (clock_us) */
/* file, ctx: gpu_drm.c's, 0: the kernel's own */
static struct gfx_job gfx_jobs[GPU_NRINGS][256];   /* the last jobs: whose the one that hangs is */
/* gfx_fake (gpu.c): gpu.fakedrm=1 (QEMU): gpu_fake.c takes the jobs */
static volatile int gfx_resetting;      /* gpu_hang.c works on the rings: nothing is submitted */
static int fake_submit(int ring, int vmid, const struct gpu_ib *ib, int nib, uint64_t uf, uint64_t *seq);
static uint64_t fake_done(int ring);
static int fake_times(uint64_t seq, uint64_t *from, uint64_t *to);
static void gfx_emit(struct gfx_ring *r, uint32_t v);
static void gfx_wait_reg_mem(struct gfx_ring *r, int mem, int op, uint32_t a0, uint32_t a1, uint32_t ref, uint32_t mask);
static volatile uint32_t *gfx_wb(int i) { return gpu_vptr(G_WB) + i; }
static uint64_t gfx_wb_mc(int i) { return gpu_vram_mc(G_WB + (uint32_t)i * 4u); }
static void gfx_note(int ring, uint64_t seq, int vmid)
{
    struct gfx_job *j = &gfx_jobs[ring][seq & 255];
    j->seq = seq; j->vmid = vmid; j->ctx = 0; j->file = 0;
    j->at = clock_us();
}

/* where the time goes (gpuinfo gl stats).  With "stats on" the gfx ring writes the GPU's clock before
 * and after each job into the write-back page (COPY_DATA, as Mesa's queries do; the second after a WAIT_REG_MEM on the
 * job's fence, so jobs do not overlap meanwhile).  No timestamp event: those can hang gfx9 (Mesa's ZPASS_DONE rule). */
struct gl_stat { uint64_t n, us, max; };
static void st_add(struct gl_stat *s, uint64_t us) { s->n++; s->us += us; if (us > s->max) s->max = us; }
#define TS_SLOTS 64
#define TS_WB    256                    /* dwords in the write-back page: start and end, 64 bits each, per slot */
static int gfx_ts_on;
static uint64_t gfx_ts_from = ~0ull;    /* jobs before this one have no times */
static uint64_t gfx_ts_seen;            /* the last job counted */
static struct gl_stat st_queue, st_run;
#define SPIN_US 20
static uint32_t hot_us = 500;                       /* gpu_drm.c's drm_wait; gpuinfo gl hot N */
static struct gl_stat st_wait, st_late, st_sub, st_pass;     /* waits that slept; how late they went on; waits for a submission or the ring */
static uint64_t st_ready, st_spun;                  /* no wait needed; done within SPIN_US */
static uint64_t gfx_clock(void);        /* gpu_drm.c: the GPU's 25 MHz counter */

/* a counter value as clock_us */
static uint64_t gfx_ts_us(uint64_t t)
{
    static uint64_t t_gpu, t_us;
    uint64_t now = clock_us();
    if (!t_us || now - t_us > 500000) { t_gpu = gfx_clock(); t_us = clock_us(); }
    return t_us + (uint64_t)((int64_t)(t - t_gpu) / 25);
}

/* when a job of the gfx ring that is done started and ended; 0: not known */
static int gfx_job_times(uint64_t seq, uint64_t *from, uint64_t *to)
{
    if (gfx_fake) return fake_times(seq, from, to);
    if (!gfx_ts_on || seq < gfx_ts_from || gfx_r[0].seq - seq >= TS_SLOTS) return 0;
    volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)gfx_wb(TS_WB + (int)(seq % TS_SLOTS) * 4);
    uint64_t a = p[0], b = p[1];
    if (!a || !b || b < a) return 0;    /* (the end is written just after the fence) */
    *from = gfx_ts_us(a); *to = gfx_ts_us(b);
    return 1;
}
static void gfx_ts_tally(void)
{
    uint64_t done = gpu_gfx_done(0), a, b;
    if (gfx_ts_seen + TS_SLOTS < done) gfx_ts_seen = done - TS_SLOTS / 2;
    while (gfx_ts_seen < done) {
        uint64_t s = ++gfx_ts_seen;
        struct gfx_job *j = &gfx_jobs[0][s & 255];
        if (j->seq != s || !j->file || !gfx_job_times(s, &a, &b)) continue;
        st_add(&st_queue, a > j->at ? a - j->at : 0);
        st_add(&st_run, b - a);
    }
}
static void gfx_ts_emit(struct gfx_ring *r, uint64_t seq, int end)
{
    if (!gfx_ts_on || r->compute) return;
    int i = TS_WB + (int)(seq % TS_SLOTS) * 4 + end * 2;
    uint64_t a = gfx_wb_mc(i), f = gfx_wb_mc((int)r->fence_wb);
    if (end) gfx_wait_reg_mem(r, 1, 0, (uint32_t)f, (uint32_t)(f >> 32), (uint32_t)seq, 0xFFFFFFFFu);
    else for (int k = 0; k < 4; k++) *gfx_wb(TS_WB + (int)(seq % TS_SLOTS) * 4 + k) = 0;
    gfx_emit(r, PKT3(0x40 /* COPY_DATA */, 4));
    gfx_emit(r, 9u /* the GPU's clock */ | (5u << 8) /* to memory */ | (1u << 16) /* 64 bits */ | (1u << 20));
    gfx_emit(r, 0);
    gfx_emit(r, 0);
    gfx_emit(r, (uint32_t)a);
    gfx_emit(r, (uint32_t)(a >> 32));
}
static int gfx_flush_bad;               /* a TLB flush timed out: do not wait for the next ones */
static void hang_kick(void);


static void gfx_udelay(uint32_t us)
{
    uint64_t t0 = clock_us();
    while (clock_us() - t0 < us) __asm__ volatile ("pause");
}

static void gfx_announce(const char *what)
{
    gi("gfx: %s", what);
    task_sleep_ms(gfx_fast ? 1 : 300);  /* the line goes out before the writes */
}

static void gfx_zero(uint32_t off, uint32_t bytes)
{
    volatile uint32_t *p = gpu_vptr(off);
    for (uint32_t i = 0; i < bytes / 4; i++) p[i] = 0;
}

/* the microengines' instruction pointers (3 samples, 2 ms apart) and the last packet headers each one saw */
static void gfx_cp_detail(const char *why)
{
    uint32_t ip[3][3];
    for (int i = 0; i < 3; i++) {
        ip[i][0] = rr(CP_PFP_INSTR_PNTR); ip[i][1] = rr(CP_ME_INSTR_PNTR); ip[i][2] = rr(CP_CE_INSTR_PNTR);
        if (i < 2) gfx_udelay(2000);
    }
    uint32_t hp[8], hm[8], hc[4];
    for (int i = 0; i < 8; i++) hp[i] = rr(CP_PFP_HEADER_DUMP);
    for (int i = 0; i < 8; i++) hm[i] = rr(CP_ME_HEADER_DUMP);
    for (int i = 0; i < 4; i++) hc[i] = rr(CP_CE_HEADER_DUMP);
    gi("gfx: %s: instruction pointers pfp %x %x %x, me %x %x %x, ce %x %x %x; mec1 %x", why, ip[0][0], ip[1][0], ip[2][0],
       ip[0][1], ip[1][1], ip[2][1], ip[0][2], ip[1][2], ip[2][2], rr(CP_MEC1_INSTR_PNTR));
    gi("gfx: %s: pfp headers %08x %08x %08x %08x %08x %08x %08x %08x", why, hp[0], hp[1], hp[2], hp[3], hp[4], hp[5],
       hp[6], hp[7]);
    gi("gfx: %s: me headers %08x %08x %08x %08x %08x %08x %08x %08x, ce headers %08x %08x %08x %08x", why, hm[0], hm[1],
       hm[2], hm[3], hm[4], hm[5], hm[6], hm[7], hc[0], hc[1], hc[2], hc[3]);
    gi("gfx: %s: grbm read errors %08x %08x, roq rb %08x avail %08x, cpc ic %08x%08x cntl %08x, srm %08x %08x, "
       "rlc gpm general6 %08x, cp schedulers %08x", why, rr(GRBM_READ_ERROR), rr(GRBM_READ_ERROR2), rr(CP_ROQ_RB_STAT),
       rr(CP_ROQ_AVAIL), rr(CP_CPC_IC_BASE_HI), rr(CP_CPC_IC_BASE_LO), rr(CP_CPC_IC_BASE_CNTL), rr(RLC_SRM_CNTL),
       rr(RLC_SRM_STAT), rr(RLC_GPM_GENERAL_6), rr(RLC_CP_SCHEDULERS));
}

static void gfx_dump(const char *why)
{
    gi("gfx: %s: grbm %08x %08x se0 %08x, cp stat %08x, me cntl %08x mec cntl %08x, rlc cntl %08x stat %08x gpm %08x",
       why, rr(GRBM_STATUS), rr(GRBM_STATUS2), rr(GRBM_STATUS_SE0), rr(CP_STAT), rr(CP_ME_CNTL), rr(CP_MEC_CNTL),
       rr(RLC_CNTL), rr(RLC_STAT), rr(RLC_GPM_STAT));
    gi("gfx: %s: gfx rb rptr %u wptr %u (wb %u), pfp %08x me %08x ce %08x, cpf %08x busy %08x stalled %08x, "
       "cpc %08x busy %08x stalled %08x, stalled %08x %08x %08x", why, rr(CP_RB0_RPTR), rr(CP_RB0_WPTR),
       *gfx_wb(WB_GFX_RPTR), rr(CP_PFP_INSTR_PNTR), rr(CP_ME_INSTR_PNTR), rr(CP_CE_INSTR_PNTR), rr(CP_CPF_STATUS),
       rr(CP_CPF_BUSY_STAT), rr(CP_CPF_STALLED_STAT1), rr(CP_CPC_STATUS), rr(CP_CPC_BUSY_STAT),
       rr(CP_CPC_STALLED_STAT1), rr(CP_STALLED_STAT1), rr(CP_STALLED_STAT2), rr(CP_STALLED_STAT3));
    gi("gfx: %s: gc hub fault %08x at %08x%08x (cntl %08x), fences gfx %u compute %u, compute rptr wb %u",
       why, rr(GC_VM_L2_PROTECTION_FAULT_STATUS), rr(GC_VM_L2_PROTECTION_FAULT_ADDR_HI32),
       rr(GC_VM_L2_PROTECTION_FAULT_ADDR_LO32), rr(GC_VM_L2_PROTECTION_FAULT_CNTL), *gfx_wb(WB_GFX_FENCE),
       *gfx_wb(WB_C_FENCE), *gfx_wb(WB_C_RPTR));
    gfx_cp_detail(why);
}

/* GRBM_GFX_CNTL: which ME/pipe/queue/VMID the banked registers mean */
static void gfx_select(uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid)
{
    uint32_t v = 0;
    v = REG_SET(v, GRBM_GFX_CNTL, PIPEID, pipe);
    v = REG_SET(v, GRBM_GFX_CNTL, MEID, me);
    v = REG_SET(v, GRBM_GFX_CNTL, VMID, vmid);
    v = REG_SET(v, GRBM_GFX_CNTL, QUEUEID, queue);
    wr(GRBM_GFX_CNTL, v);
}

/* GRBM_GFX_INDEX: one shader engine / array, or broadcast (~0) */
static void gfx_select_se_sh(uint32_t se, uint32_t sh)
{
    uint32_t v = REG_SET(0, GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES, 1);
    v = se == ~0u ? REG_SET(v, GRBM_GFX_INDEX, SE_BROADCAST_WRITES, 1) : REG_SET(v, GRBM_GFX_INDEX, SE_INDEX, se);
    v = sh == ~0u ? REG_SET(v, GRBM_GFX_INDEX, SH_BROADCAST_WRITES, 1) : REG_SET(v, GRBM_GFX_INDEX, SH_INDEX, sh);
    wr(GRBM_GFX_INDEX, v);
}

/* ------------------------------------------------------------ 1. firmware */
struct gfx_fw { void *data; size_t len; const uint8_t *code; uint32_t bytes, ver, feat, jt_off, jt_size; };

static int gfx_fw_read(const char *name, struct gfx_fw *f)
{
    char path[64];
    ksnprintf(path, sizeof path, "/firmware/amdgpu/%s", name);
    memset(f, 0, sizeof *f);
    int r = vfs_read_all(path, &f->data, &f->len, 1u << 20);
    if (r || !f->data) { gi("gfx failed: firmware %s: not readable (%d)", path, r); return -1; }
    const uint32_t *h = f->data;
    if (f->len < 64 || h[0] != f->len || h[6] + h[5] > f->len || (h[5] & 3) || (h[6] & 3)) {
        gi("gfx failed: firmware %s: %u bytes, not an AMD firmware image", path, (unsigned)f->len);
        return -1;
    }
    f->code = (const uint8_t *)f->data + h[6];
    f->bytes = h[5];
    f->ver = h[4];
    f->feat = h[8];
    f->jt_off = h[9];
    f->jt_size = h[10];
    if ((h[2] & 0xFFFF) == 1 && (f->jt_off + f->jt_size) * 4 > f->bytes) {
        gi("gfx failed: firmware %s: jump table %u+%u dwords outside its %u bytes", path, f->jt_off, f->jt_size, f->bytes);
        return -1;
    }
    gi("gfx: firmware %s: %u bytes, header v%u.%u, ip %u.%u, version %u (feature %u), %u bytes of code, jump table %u+%u",
       path, (unsigned)f->len, h[2] & 0xFFFF, h[2] >> 16, h[3] & 0xFFFF, h[3] >> 16, f->ver, f->feat, f->bytes,
       f->jt_off, f->jt_size);
    return 0;
}

/* copy bytes of code into the staging area at *at (page-aligned) and have the PSP load it */
static int gfx_psp(const char *what, uint32_t type, const uint8_t *code, uint32_t bytes, uint32_t *at)
{
    uint32_t off = (*at + 0xFFFu) & ~0xFFFu;
    if (off + bytes > G_FW_SIZE) { gi("gfx failed: %s: %u bytes do not fit the staging area", what, bytes); return -1; }
    volatile uint32_t *d = gpu_vptr(G_FW + off);
    const uint32_t *s = (const uint32_t *)code;
    for (uint32_t i = 0; i < bytes / 4; i++) d[i] = s[i];
    __asm__ volatile ("mfence" ::: "memory");
    *at = off + bytes;
    char l[48];
    ksnprintf(l, sizeof l, "LOAD_IP_FW %s", what);
    if (gpu_psp_load_fw(l, type, gpu_vram_mc(G_FW + off), bytes)) { gi("gfx failed: the PSP did not load %s", what); return -1; }
    return 0;
}

static int gfx_srm_lists;               /* the PSP loaded the RLC's restore lists: turn the SRM on */

/* a reload with state (amdgpu.c) keeps both rings running; their bookkeeping follows them */
struct gfx_saved {
    struct gfx_ring r[GPU_NRINGS];
    struct gpu_gfx_info gi;
    volatile uint8_t *db;
    int hub_on, started, srm_lists;
    uint32_t ib_used;
};
static void gfx_save(struct gfx_saved *s)
{
    memcpy(s->r, gfx_r, sizeof gfx_r);
    s->gi = gpu_gi; s->db = gfx_db; s->hub_on = gfx_hub_on; s->started = gfx_started;
    s->srm_lists = gfx_srm_lists; s->ib_used = gfx_ib_used;
}
static void gfx_load(const struct gfx_saved *s)
{
    for (int i = 0; i < GPU_NRINGS; i++) {
        const char *nm = gfx_r[i].name;      /* this instance's string, not the old image's */
        gfx_r[i] = s->r[i];
        gfx_r[i].name = nm;
    }
    gpu_gi = s->gi; gfx_db = s->db; gfx_hub_on = s->hub_on; gfx_started = s->started;
    gfx_srm_lists = s->srm_lists; gfx_ib_used = s->ib_used;
}

/* the RLC header v2.1's three save/restore lists: {offset, bytes} from the file's start */
static int gfx_rlc_lists(const struct gfx_fw *f, uint32_t out[3][2])
{
    const uint32_t *h = f->data;
    if (f->len < 156 || (h[2] & 0xFFFF) != 2 || (h[2] >> 16) < 1) return 0;
    const uint32_t *x = h + 26;         /* after the common header (8) and v2.0's 18 dwords */
    out[0][0] = x[4];  out[0][1] = x[3];        /* CNTL */
    out[1][0] = x[8];  out[1][1] = x[7];        /* GPM */
    out[2][0] = x[12]; out[2][1] = x[11];       /* SRM */
    for (int i = 0; i < 3; i++)
        if (!out[i][1] || ((out[i][0] | out[i][1]) & 3) || out[i][0] + out[i][1] > f->len ||
            out[i][0] + out[i][1] < out[i][0]) return 0;
    return 1;
}

static int gfx_firmware(void)
{
    uint32_t smu = 0;
    uint32_t a = gpu_smu_msg(SMU_GET_VERSION, 0, &smu);
    int kicker = a == 1 && smu >= SMU_RAVEN_KICKER && gpu_flag("kicker", 1);
    const char *names[5] = { "raven_ce.bin", "raven_pfp.bin", "raven_me.bin", "raven_mec.bin",
                             kicker ? "raven_kicker_rlc.bin" : "raven_rlc.bin" };
    gi("gfx: smu version %08x (answer %u): the %s RLC firmware", smu, a, kicker ? "kicker" : "first");
    struct gfx_fw f[5];
    int bad = 0;
    memset(f, 0, sizeof f);
    for (int i = 0; i < 5 && !bad; i++) if (gfx_fw_read(names[i], &f[i])) bad = 1;
    uint32_t lists[3][2];
    int have_lists = !bad && gfx_rlc_lists(&f[4], lists) && gpu_flag("srm", 1);
    uint32_t at = 0;
    /* Linux's order (amdgpu_ucode ids): CE, PFP, ME, MEC1, MEC1's jump table, the RLC's restore lists, RLC_G.
     * MEC2 would go in MEC1's slot again (type CP_MEC); ME2 stays halted, so it is left out. */
    if (!bad) bad = gfx_psp("CP_CE", FW_CP_CE, f[0].code, f[0].bytes, &at);
    if (!bad) bad = gfx_psp("CP_PFP", FW_CP_PFP, f[1].code, f[1].bytes, &at);
    if (!bad) bad = gfx_psp("CP_ME", FW_CP_ME, f[2].code, f[2].bytes, &at);
    if (!bad) bad = gfx_psp("CP_MEC1", FW_CP_MEC, f[3].code, f[3].bytes - f[3].jt_size * 4, &at);
    if (!bad) bad = gfx_psp("CP_MEC1_JT", FW_CP_MEC_JT, f[3].code + f[3].jt_off * 4, f[3].jt_size * 4, &at);
    if (!bad && have_lists) {
        const uint8_t *b = f[4].data;
        bad = gfx_psp("RLC_RESTORE_LIST_CNTL", FW_RLC_CNTL, b + lists[0][0], lists[0][1], &at);
        if (!bad) bad = gfx_psp("RLC_RESTORE_LIST_GPM_MEM", FW_RLC_GPM, b + lists[1][0], lists[1][1], &at);
        if (!bad) bad = gfx_psp("RLC_RESTORE_LIST_SRM_MEM", FW_RLC_SRM, b + lists[2][0], lists[2][1], &at);
    }
    if (!bad) bad = gfx_psp("RLC_G", FW_RLC_G, f[4].code, f[4].bytes, &at);
    gfx_srm_lists = !bad && have_lists;
    if (!bad) {
        gpu_gi.ce_ver = f[0].ver;  gpu_gi.ce_feat = f[0].feat;
        gpu_gi.pfp_ver = f[1].ver; gpu_gi.pfp_feat = f[1].feat;
        gpu_gi.me_ver = f[2].ver;  gpu_gi.me_feat = f[2].feat;
        gpu_gi.mec_ver = f[3].ver; gpu_gi.mec_feat = f[3].feat;
        gpu_gi.rlc_ver = f[4].ver; gpu_gi.rlc_feat = f[4].feat;
        gi("gfx: firmware loaded by the PSP: ce %u, pfp %u, me %u, mec %u, rlc %u%s, restore lists %s (%u KiB staged)",
           f[0].ver, f[1].ver, f[2].ver, f[3].ver, f[4].ver, kicker ? " (kicker)" : "", have_lists ? "loaded" : "not loaded",
           at >> 10);
    }
    for (int i = 0; i < 5; i++) if (f[i].data) kmfree(f[i].data);
    return bad ? -1 : 0;
}

/* ------------------------------------------------------------ 2. the graphics hub */
static int gfx_flush(int vmid, int eng)
{
    uint32_t req = (1u << vmid);
    req = REG_SET(req, VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PTES, 1);
    req = REG_SET(req, VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE0, 1);
    req = REG_SET(req, VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE1, 1);
    req = REG_SET(req, VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE2, 1);
    req = REG_SET(req, VM_INVALIDATE_ENG0_REQ, INVALIDATE_L1_PTES, 1);
    uint32_t reg = GC_VM_INVALIDATE_ENG0_REQ + (uint32_t)eng * (GC_VM_INVALIDATE_ENG1_REQ - GC_VM_INVALIDATE_ENG0_REQ);
    uint32_t ack = GC_VM_INVALIDATE_ENG0_ACK + (uint32_t)eng * (GC_VM_INVALIDATE_ENG1_REQ - GC_VM_INVALIDATE_ENG0_REQ);
    wr(reg, req);
    (void)rr(reg);                      /* Linux: a dummy read before the ack (the fast GRBM interface) */
    uint64_t t0 = clock_us();
    while (!(rr(ack) & (1u << vmid)))
        if (clock_us() - t0 > (gfx_flush_bad ? 50u : 100000u)) { gfx_flush_bad = 1; return -1; }
    gfx_flush_bad = 0;
    return 0;
}

int gpu_gfx_flush_vmid(int vmid) { return gfx_hub_on && vmid >= 0 && vmid < 16 ? gfx_flush(vmid, INV_ENG_MMIO) : -1; }

void gpu_gfx_gart_changed(void) { if (gfx_hub_on) gfx_flush(0, INV_ENG_MMIO); }

static int gfx_hub(void)
{
    uint64_t gart, gart_end, pt;
    if (gpu_gart_get(&gart, &gart_end, &pt)) { gi("gfx failed: the GART is off (the sdma stage did not start it)"); return -1; }
    gi("gfx: hub before: fb %06x..%06x offset %06x, agp %06x..%06x base %06x, aperture %06x..%06x, l1 %08x, "
       "l2 %08x %08x %08x %08x, context 0 %08x 1 %08x", rr(GC_MC_VM_FB_LOCATION_BASE), rr(GC_MC_VM_FB_LOCATION_TOP),
       rr(GC_MC_VM_FB_OFFSET), rr(GC_MC_VM_AGP_BOT), rr(GC_MC_VM_AGP_TOP), rr(GC_MC_VM_AGP_BASE),
       rr(GC_MC_VM_SYSTEM_APERTURE_LOW_ADDR), rr(GC_MC_VM_SYSTEM_APERTURE_HIGH_ADDR), rr(GC_MC_VM_MX_L1_TLB_CNTL),
       rr(GC_VM_L2_CNTL), rr(GC_VM_L2_CNTL2), rr(GC_VM_L2_CNTL3), rr(GC_VM_L2_CNTL4), rr(GC_VM_CONTEXT0_CNTL),
       rr(GC_VM_CONTEXT1_CNTL));
    gi("gfx: memory hub: fb %06x..%06x, agp %06x..%06x base %06x, aperture %06x..%06x", rr(MC_VM_FB_LOCATION_BASE),
       rr(MC_VM_FB_LOCATION_TOP), rr(MC_VM_AGP_BOT), rr(MC_VM_AGP_TOP), rr(MC_VM_AGP_BASE),
       rr(MC_VM_SYSTEM_APERTURE_LOW_ADDR), rr(MC_VM_SYSTEM_APERTURE_HIGH_ADDR));
    if (rr(GC_MC_VM_FB_LOCATION_BASE) != rr(MC_VM_FB_LOCATION_BASE) || rr(GC_MC_VM_FB_LOCATION_TOP) != rr(MC_VM_FB_LOCATION_TOP)) {
        gi("gfx failed: the graphics hub's VRAM location differs from the memory hub's");
        return -1;
    }
    gfx_announce("hub: the graphics hub as Linux's gfxhub_v1_0 (VMID 0 = the GART, VMIDs 1-15 = 4-level page tables)");
    gfx_zero(G_DUMMY, 4096);
    uint64_t dummy = g.fb_phys + G_DUMMY;
    /* VMID 0: the GART's table (the memory hub's) */
    wr(GC_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32, (uint32_t)(pt | 1));
    wr(GC_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32, (uint32_t)(pt >> 32));
    wr(GC_VM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32, (uint32_t)(gart >> 12));
    wr(GC_VM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32, (uint32_t)(gart >> 44));
    wr(GC_VM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32, (uint32_t)(gart_end >> 12));
    wr(GC_VM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32, (uint32_t)(gart_end >> 44));
    /* the system aperture: as the memory hub has it */
    wr(GC_MC_VM_AGP_BASE, rr(MC_VM_AGP_BASE));
    wr(GC_MC_VM_AGP_BOT, rr(MC_VM_AGP_BOT));
    wr(GC_MC_VM_AGP_TOP, rr(MC_VM_AGP_TOP));
    wr(GC_MC_VM_SYSTEM_APERTURE_LOW_ADDR, rr(MC_VM_SYSTEM_APERTURE_LOW_ADDR));
    wr(GC_MC_VM_SYSTEM_APERTURE_HIGH_ADDR, rr(MC_VM_SYSTEM_APERTURE_HIGH_ADDR));
    wr(GC_MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB, (uint32_t)(dummy >> 12));
    wr(GC_MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB, (uint32_t)(dummy >> 44));
    wr(GC_VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32, (uint32_t)(dummy >> 12));
    wr(GC_VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32, (uint32_t)(dummy >> 44));
    /* the L1 TLB */
    uint32_t v = rr(GC_MC_VM_MX_L1_TLB_CNTL);
    v = REG_SET(v, MC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1);
    v = REG_SET(v, MC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3);
    v = REG_SET(v, MC_VM_MX_L1_TLB_CNTL, ENABLE_ADVANCED_DRIVER_MODEL, 1);
    v = REG_SET(v, MC_VM_MX_L1_TLB_CNTL, SYSTEM_APERTURE_UNMAPPED_ACCESS, 0);
    v = REG_SET(v, MC_VM_MX_L1_TLB_CNTL, MTYPE, 3);          /* UC */
    v = REG_SET(v, MC_VM_MX_L1_TLB_CNTL, ATC_EN, 1);
    wr(GC_MC_VM_MX_L1_TLB_CNTL, v);
    /* the L2 */
    v = rr(GC_VM_L2_CNTL);
    v = REG_SET(v, VM_L2_CNTL, ENABLE_L2_CACHE, 1);
    v = REG_SET(v, VM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 1);
    v = REG_SET(v, VM_L2_CNTL, L2_PDE0_CACHE_TAG_GENERATION_MODE, 0);
    v = REG_SET(v, VM_L2_CNTL, PDE_FAULT_CLASSIFICATION, 0);
    v = REG_SET(v, VM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1);
    v = REG_SET(v, VM_L2_CNTL, IDENTITY_MODE_FRAGMENT_SIZE, 0);
    wr(GC_VM_L2_CNTL, v);
    v = rr(GC_VM_L2_CNTL2);
    v = REG_SET(v, VM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
    v = REG_SET(v, VM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
    wr(GC_VM_L2_CNTL2, v);
    v = 0x80100007u;                    /* mmVM_L2_CNTL3_DEFAULT */
    v = REG_SET(v, VM_L2_CNTL3, BANK_SELECT, 9);
    v = REG_SET(v, VM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);
    wr(GC_VM_L2_CNTL3, v);
    v = 0x000000c1u;                    /* mmVM_L2_CNTL4_DEFAULT */
    v = REG_SET(v, VM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);
    v = REG_SET(v, VM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);
    wr(GC_VM_L2_CNTL4, v);
    /* VMID 0 on */
    v = rr(GC_VM_CONTEXT0_CNTL);
    v = REG_SET(v, VM_CONTEXT0_CNTL, ENABLE_CONTEXT, 1);
    v = REG_SET(v, VM_CONTEXT0_CNTL, PAGE_TABLE_DEPTH, 0);
    v = REG_SET(v, VM_CONTEXT0_CNTL, PAGE_TABLE_BLOCK_SIZE, 0);
    v = REG_SET(v, VM_CONTEXT0_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);
    wr(GC_VM_CONTEXT0_CNTL, v);
    /* no identity aperture */
    wr(GC_VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32, 0xFFFFFFFFu);
    wr(GC_VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32, 0x0000000Fu);
    wr(GC_VM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32, 0);
    wr(GC_VM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32, 0);
    wr(GC_VM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32, 0);
    wr(GC_VM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32, 0);
    /* VMIDs 1-15: 4 levels of 512 entries (48-bit addresses), no retry (no fault handler) */
    uint32_t cd = GC_VM_CONTEXT2_CNTL - GC_VM_CONTEXT1_CNTL;
    uint32_t ad = GC_VM_CONTEXT2_PAGE_TABLE_START_ADDR_LO32 - GC_VM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32;
    for (uint32_t i = 0; i < 15; i++) {
        v = rr(GC_VM_CONTEXT1_CNTL + i * cd);
        v = REG_SET(v, VM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, 3);
        v = REG_SET(v, VM_CONTEXT1_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        v = REG_SET(v, VM_CONTEXT1_CNTL, PAGE_TABLE_BLOCK_SIZE, 0);
        v = REG_SET(v, VM_CONTEXT1_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);
        wr(GC_VM_CONTEXT1_CNTL + i * cd, v);
        wr(GC_VM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32 + i * ad, 0);
        wr(GC_VM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32 + i * ad, 0);
        wr(GC_VM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32 + i * ad, 0xFFFFFFFFu);   /* max_pfn - 1 = 2^36 - 1 */
        wr(GC_VM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32 + i * ad, 0xFu);
    }
    uint32_t ed = GC_VM_INVALIDATE_ENG1_ADDR_RANGE_LO32 - GC_VM_INVALIDATE_ENG0_ADDR_RANGE_LO32;
    for (uint32_t i = 0; i < 18; i++) {
        wr(GC_VM_INVALIDATE_ENG0_ADDR_RANGE_LO32 + i * ed, 0xFFFFFFFFu);
        wr(GC_VM_INVALIDATE_ENG0_ADDR_RANGE_HI32 + i * ed, 0x1Fu);
    }
    gfx_hub_on = 1;
    int f = gfx_flush(0, INV_ENG_MMIO);
    gi("gfx: hub on: GART %llx..%llx, aperture %06x..%06x, l1 %08x l2 %08x context 0 %08x 1 %08x, tlb flush %s",
       (unsigned long long)gart, (unsigned long long)gart_end, rr(GC_MC_VM_SYSTEM_APERTURE_LOW_ADDR),
       rr(GC_MC_VM_SYSTEM_APERTURE_HIGH_ADDR), rr(GC_MC_VM_MX_L1_TLB_CNTL), rr(GC_VM_L2_CNTL), rr(GC_VM_CONTEXT0_CNTL),
       rr(GC_VM_CONTEXT1_CNTL), f ? "timed out" : "acknowledged");
    return 0;
}

/* ------------------------------------------------------------ 3. golden settings, constants, RLC */
static void gfx_golden_write(void)
{
    for (uint32_t i = 0; i < sizeof gfx_golden / sizeof gfx_golden[0]; i++) {
        uint32_t reg = gfx_golden[i][0], and_mask = gfx_golden[i][1], or_mask = gfx_golden[i][2];
        wr(reg, and_mask == 0xFFFFFFFFu ? or_mask : (rr(reg) & ~and_mask) | (or_mask & and_mask));
    }
    /* golden_settings_gc_9_1's CP_DEBUG 0x8000: gc_9_1's headers lack the register; gfx9 kept VI's CP offsets
     * (CP_RB0_BASE 0x3040, GB_EDC_MODE 0x307e) and nothing else sits at VI's CP_DEBUG, 0x307f */
    wr(GFX_CP_DEBUG, rr(GFX_CP_DEBUG) | 0x8000u);
}

static void gfx_constants(void)
{
    wr(GRBM_CNTL, REG_SET(rr(GRBM_CNTL), GRBM_CNTL, READ_TIMEOUT, 0xFF));
    for (uint32_t vmid = 0; vmid < 16; vmid++) {
        gfx_select(0, 0, 0, vmid);
        uint32_t c = REG_SET(0, SH_MEM_CONFIG, ALIGNMENT_MODE, 3);   /* unaligned */
        c = REG_SET(c, SH_MEM_CONFIG, RETRY_DISABLE, 1);              /* no retry faults */
        wr(SH_MEM_CONFIG, c);
        /* private (scratch) aperture 0x1000'0000'0000'0000, shared (LDS) 0x2000'... (gmc_v9_0) */
        wr(SH_MEM_BASES, vmid ? REG_SET(REG_SET(0, SH_MEM_BASES, PRIVATE_BASE, 0x1000), SH_MEM_BASES, SHARED_BASE, 0x2000) : 0);
    }
    gfx_select(0, 0, 0, 0);
    for (uint32_t vmid = 1; vmid < 16; vmid++) {          /* no GDS, GWS or OA for the VMIDs */
        wr(GDS_VMID0_BASE + 2 * vmid, 0);
        wr(GDS_VMID0_SIZE + 2 * vmid, 0);
        wr(GDS_GWS_VMID0 + vmid, 0);
        wr(GDS_OA_VMID0 + vmid, 0);
    }
}

/* what the chip has: render backends and compute units (INFO's answers) */
static void gfx_config(void)
{
    gfx_select_se_sh(0, 0);
    uint32_t rb = rr(CC_RB_BACKEND_DISABLE) | rr(GC_USER_RB_BACKEND_DISABLE);
    uint32_t cu = rr(CC_GC_SHADER_ARRAY_CONFIG) | rr(GC_USER_SHADER_ARRAY_CONFIG);
    gfx_select_se_sh(~0u, ~0u);
    gpu_gi.se = 1;
    gpu_gi.sh_per_se = 1;
    gpu_gi.cu_per_sh = 11;              /* gc_info: Raven's arrays have up to 11 CUs */
    gpu_gi.rb_mask = ~REG_GET(rb, CC_RB_BACKEND_DISABLE, BACKEND_DISABLE) & 0x3u;   /* 2 RBs per SE (Raven) */
    gpu_gi.cu_mask = ~REG_GET(cu, CC_GC_SHADER_ARRAY_CONFIG, INACTIVE_CUS) & 0x7FFu;
    gpu_gi.cu_count = 0;
    for (uint32_t m = gpu_gi.cu_mask; m; m &= m - 1) gpu_gi.cu_count++;
    gpu_gi.gb_addr_config = rr(GB_ADDR_CONFIG);
    gi("gfx: config: gb_addr_config %08x, render backends %x, compute units %04x (%u), sq config %08x, ta cntl aux %08x",
       gpu_gi.gb_addr_config, gpu_gi.rb_mask, gpu_gi.cu_mask, gpu_gi.cu_count, rr(SQ_CONFIG), rr(TA_CNTL_AUX));
}

static uint32_t gfx_csb(void)
{
    volatile uint32_t *b = gpu_vptr(G_CSB);
    uint32_t n = 0;
    b[n++] = PKT3(OP_PREAMBLE_CNTL, 0);
    b[n++] = 2u << 28;                  /* BEGIN_CLEAR_STATE */
    b[n++] = PKT3(OP_CONTEXT_CONTROL, 1);
    b[n++] = 0x80000000u;
    b[n++] = 0x80000000u;
    for (const uint32_t *p = gfx_clear_state; *p; ) {
        uint32_t reg = p[0], cnt = p[1];
        b[n++] = PKT3(OP_SET_CONTEXT_REG, cnt);
        b[n++] = reg - CONTEXT_START;
        for (uint32_t i = 0; i < cnt; i++) b[n++] = p[2 + i];
        p += 2 + cnt;
    }
    b[n++] = PKT3(OP_PREAMBLE_CNTL, 0);
    b[n++] = 3u << 28;                  /* END_CLEAR_STATE */
    b[n++] = PKT3(OP_CLEAR_STATE, 0);
    b[n++] = 0;
    return n;
}

static int gfx_rlc(void)
{
    gfx_announce(gfx_srm_lists ? "rlc: stop, clear-state buffer, save/restore machine on, start (no power gating, no load balancing)"
                                : "rlc: stop, clear-state buffer, start (no power gating, no load balancing)");
    wr(RLC_CNTL, REG_SET(rr(RLC_CNTL), RLC_CNTL, RLC_ENABLE_F32, 0));
    uint32_t v = rr(CP_INT_CNTL_RING0);
    v = REG_SET(v, CP_INT_CNTL_RING0, CNTX_BUSY_INT_ENABLE, 0);
    v = REG_SET(v, CP_INT_CNTL_RING0, CNTX_EMPTY_INT_ENABLE, 0);
    v = REG_SET(v, CP_INT_CNTL_RING0, CMP_BUSY_INT_ENABLE, 0);
    v = REG_SET(v, CP_INT_CNTL_RING0, GFX_IDLE_INT_ENABLE, 0);
    wr(CP_INT_CNTL_RING0, v);
    /* the serdes idle */
    uint64_t t0 = clock_us();
    gfx_select_se_sh(0, 0);
    while (rr(RLC_SERDES_CU_MASTER_BUSY) && clock_us() - t0 < 100000) { }
    gfx_select_se_sh(~0u, ~0u);
    uint32_t mask = RLC_SERDES_NONCU_MASTER_BUSY__SE_MASTER_BUSY_MASK | RLC_SERDES_NONCU_MASTER_BUSY__GC_MASTER_BUSY_MASK |
                    RLC_SERDES_NONCU_MASTER_BUSY__TC0_MASTER_BUSY_MASK | RLC_SERDES_NONCU_MASTER_BUSY__TC1_MASTER_BUSY_MASK;
    while ((rr(RLC_SERDES_NONCU_MASTER_BUSY) & mask) && clock_us() - t0 < 200000) { }
    uint32_t cu_busy = rr(RLC_SERDES_CU_MASTER_BUSY), noncu = rr(RLC_SERDES_NONCU_MASTER_BUSY);
    wr(RLC_CGCG_CGLS_CTRL, 0);
    uint32_t n = gfx_csb();
    uint64_t csb = gpu_vram_mc(G_CSB);
    wr(RLC_CSIB_ADDR_HI, (uint32_t)(csb >> 32));
    wr(RLC_CSIB_ADDR_LO, (uint32_t)csb & 0xFFFFFFFCu);
    wr(RLC_CSIB_LENGTH, n);
    /* gfx_v9_0_init_pg: with an RLC header v2.1 the save/restore machine runs (its lists came through the PSP) */
    if (gfx_srm_lists) wr(RLC_SRM_CNTL, REG_SET(rr(RLC_SRM_CNTL), RLC_SRM_CNTL, SRM_ENABLE, 1));
    wr(RLC_LB_CNTL, REG_SET(rr(RLC_LB_CNTL), RLC_LB_CNTL, LOAD_BALANCE_ENABLE, 0));
    wr(RLC_CNTL, REG_SET(rr(RLC_CNTL), RLC_CNTL, RLC_ENABLE_F32, 1));
    gfx_udelay(50);
    task_sleep_ms(2);
    gi("gfx: rlc: started (cntl %08x, stat %08x, gpm stat %08x, srm %08x %08x; serdes busy %08x %08x before), "
       "clear state %u dwords", rr(RLC_CNTL), rr(RLC_STAT), rr(RLC_GPM_STAT), rr(RLC_SRM_CNTL), rr(RLC_SRM_STAT),
       cu_busy, noncu, n);
    return 0;
}

/* ------------------------------------------------------------ the rings */
static void gfx_emit(struct gfx_ring *r, uint32_t v)
{
    gpu_vptr(r->off)[r->wptr & (r->dw - 1)] = v;
    r->wptr++;
}

/* dwords free in the ring, from the read pointer the CP writes back */
static uint32_t gfx_free(struct gfx_ring *r)
{
    uint32_t rptr = *gfx_wb((int)r->rptr_wb) & (r->dw - 1);
    uint32_t used = ((uint32_t)r->wptr - rptr) & (r->dw - 1);
    return r->dw - used - 1;
}

static int gfx_space(struct gfx_ring *r, uint32_t n)
{
    uint64_t t0 = clock_us();
    while (gfx_free(r) < n + 32) {
        if (clock_us() - t0 > 1000000) return -1;
        task_sleep_ms(1);
    }
    return 0;
}

static void gfx_commit(struct gfx_ring *r)
{
    uint32_t pad = (16u - ((uint32_t)r->wptr & 15u)) & 15u;
    if (pad == 1) gfx_emit(r, NOP_1);
    else if (pad) {
        gfx_emit(r, PKT3(OP_PM4_NOP, pad - 2));
        for (uint32_t i = 1; i < pad; i++) gfx_emit(r, NOP_1);
    }
    __asm__ volatile ("mfence" ::: "memory");
    if (r->compute) {
        *(volatile uint64_t *)(uintptr_t)gfx_wb((int)r->wptr_wb) = r->wptr;
        __asm__ volatile ("mfence" ::: "memory");
        *(volatile uint64_t *)(uintptr_t)(gfx_db + DOORBELL_MEC0 * 4) = r->wptr;
    } else {
        wr(CP_RB0_WPTR, (uint32_t)r->wptr);
        wr(CP_RB0_WPTR_HI, (uint32_t)(r->wptr >> 32));
    }
}

static uint64_t gfx_fence(struct gfx_ring *r)
{
    uint64_t seq = ++r->seq, a = gfx_wb_mc((int)r->fence_wb);
    gfx_emit(r, PKT3(OP_RELEASE_MEM, 6));
    gfx_emit(r, (1u << 16) | (1u << 17) | (1u << 21) | (1u << 15) | 0x14u | (5u << 8));   /* TCL1, TC, TC_MD, TC_WB; CACHE_FLUSH_AND_INV_TS, index 5 */
    gfx_emit(r, 2u << 29);                  /* DATA_SEL 64-bit, no interrupt */
    gfx_emit(r, (uint32_t)a);
    gfx_emit(r, (uint32_t)(a >> 32));
    gfx_emit(r, (uint32_t)seq);
    gfx_emit(r, (uint32_t)(seq >> 32));
    gfx_emit(r, 0);
    return seq;
}

static uint64_t gfx_done_r(struct gfx_ring *r) { return *(volatile uint64_t *)(uintptr_t)gfx_wb((int)r->fence_wb); }

static int gfx_wait_r(struct gfx_ring *r, uint64_t seq, uint64_t us)
{
    uint64_t t0 = clock_us();
    while (gfx_done_r(r) < seq) {
        uint64_t t = clock_us() - t0;
        if (t > us) return -1;
        if (t > 2000) task_sleep_ms(1);
        else __asm__ volatile ("pause");
    }
    return 0;
}

/* the start of every job: caches invalidated (gfx_v9_0_emit_mem_sync) */
static void gfx_mem_sync(struct gfx_ring *r)
{
    gfx_emit(r, PKT3(OP_ACQUIRE_MEM, 5));
    gfx_emit(r, (1u << 29) | (1u << 27) | (1u << 23) | (1u << 22) | (1u << 18));   /* SH_ICACHE, SH_KCACHE, TC, TCL1, TC_WB */
    gfx_emit(r, 0xFFFFFFFFu);
    gfx_emit(r, 0x00FFFFFFu);
    gfx_emit(r, 0);
    gfx_emit(r, 0);
    gfx_emit(r, 0x0000000Au);
}

static void gfx_wait_reg_mem(struct gfx_ring *r, int mem, int op, uint32_t a0, uint32_t a1, uint32_t ref, uint32_t mask)
{
    gfx_emit(r, PKT3(OP_WAIT_REG_MEM, 5));
    gfx_emit(r, ((uint32_t)mem << 4) | ((uint32_t)op << 6) | 3u /* equal */ | ((r->compute ? 0u : 1u) << 8) /* PFP */);
    gfx_emit(r, a0);
    gfx_emit(r, a1);
    gfx_emit(r, ref);
    gfx_emit(r, mask);
    gfx_emit(r, op ? 0x20u : 4u);
}

static void gfx_wreg(struct gfx_ring *r, uint32_t reg, uint32_t v)
{
    gfx_emit(r, PKT3(OP_WRITE_DATA, 3));
    gfx_emit(r, (r->compute ? 0u : (1u << 30)) | (1u << 20));    /* register; PFP on gfx; WR_CONFIRM */
    gfx_emit(r, reg);
    gfx_emit(r, 0);
    gfx_emit(r, v);
}

/* a new page directory for vmid: wait for the ring's earlier jobs, then the
 * hub's TLB (gmc_v9_0_emit_flush_gpu_tlb, no semaphore on the graphics hub) */
static void gfx_vm_flush(struct gfx_ring *r, int vmid, uint64_t pd)
{
    uint64_t fa = gfx_wb_mc((int)r->fence_wb);
    gfx_wait_reg_mem(r, 1, 0, (uint32_t)fa, (uint32_t)(fa >> 32), (uint32_t)r->seq, 0xFFFFFFFFu);
    uint32_t ad = GC_VM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32 - GC_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32;
    gfx_wreg(r, GC_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32 + ad * (uint32_t)vmid, (uint32_t)pd);
    gfx_wreg(r, GC_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32 + ad * (uint32_t)vmid, (uint32_t)(pd >> 32));
    int eng = r->compute ? INV_ENG_COMPUTE : INV_ENG_GFX;
    uint32_t ed = GC_VM_INVALIDATE_ENG1_REQ - GC_VM_INVALIDATE_ENG0_REQ;
    uint32_t req = (1u << vmid) | VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK | VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK |
                   VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK | VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK |
                   VM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK;
    /* "write, then wait": ref goes into the request register, then the ack register's VMID bit is polled */
    gfx_wait_reg_mem(r, 0, 1, GC_VM_INVALIDATE_ENG0_REQ + ed * (uint32_t)eng, GC_VM_INVALIDATE_ENG0_ACK + ed * (uint32_t)eng,
                     req, 1u << vmid);
    if (!r->compute) { gfx_emit(r, PKT3(OP_PFP_SYNC_ME, 0)); gfx_emit(r, 0); }
    r->pd[vmid] = pd;
}

int gpu_gfx_submit(int ring, int vmid, uint64_t pd, const struct gpu_ib *ib, int nib, uint64_t *seq)
{
    return gpu_gfx_submit_uf(ring, vmid, pd, ib, nib, 0, seq);
}

int gpu_gfx_submit_uf(int ring, int vmid, uint64_t pd, const struct gpu_ib *ib, int nib, uint64_t uf, uint64_t *seq)
{
    if (ring < 0 || ring >= GPU_NRINGS || vmid < 0 || vmid > 15 || nib < 0 || nib > 16) return -EINVAL;
    struct gfx_ring *r = &gfx_r[ring];
    if (gfx_resetting && gfx_resetting != task_self() + 1) return -EBUSY;    /* (the reset's own tests go through) */
    if (!r->on || r->hung) return -ENODEV;
    if (gfx_fake) return fake_submit(ring, vmid, ib, nib, uf, seq);
    if (gfx_space(r, 96u + (uint32_t)nib * 4u)) return -EBUSY;
    gfx_mem_sync(r);
    if (vmid && r->pd[vmid] != pd) gfx_vm_flush(r, vmid, pd);
    if (!r->compute) {
        uint32_t c = 0x80000000u;
        if (vmid != r->last_vmid) c |= 0x8001u | 0x01000000u | 0x10002u;   /* a context switch: load global, sh, per-context state */
        gfx_emit(r, PKT3(OP_CONTEXT_CONTROL, 1));
        gfx_emit(r, c);
        gfx_emit(r, 0);
    }
    r->last_vmid = vmid;
    gfx_ts_emit(r, r->seq + 1, 0);
    for (int i = 0; i < nib; i++) {
        gfx_emit(r, PKT3(OP_INDIRECT_BUFFER, 2));
        gfx_emit(r, (uint32_t)ib[i].va & ~3u);
        gfx_emit(r, (uint32_t)(ib[i].va >> 32) & 0xFFFFu);
        gfx_emit(r, (ib[i].dw & 0xFFFFFu) | ((uint32_t)vmid << 24) | (r->compute ? (1u << 23) : 0));
    }
    if (uf) {                           /* the job's user fence (amdgpu's FENCE chunk): its sequence, 64 bits */
        uint64_t next = r->seq + 1;
        gfx_emit(r, PKT3(OP_RELEASE_MEM, 6));
        gfx_emit(r, (1u << 16) | (1u << 17) | (1u << 21) | (1u << 15) | 0x14u | (5u << 8));
        gfx_emit(r, 2u << 29);
        gfx_emit(r, (uint32_t)uf);
        gfx_emit(r, (uint32_t)(uf >> 32));
        gfx_emit(r, (uint32_t)next);
        gfx_emit(r, (uint32_t)(next >> 32));
        gfx_emit(r, 0);
    }
    uint64_t s = gfx_fence(r);
    gfx_ts_emit(r, s, 1);
    gfx_commit(r);
    gfx_note(ring, s, vmid);
    if (seq) *seq = s;
    return 0;
}

/* fill VRAM (an MC address) on the gfx ring; every later job there sees it.  *seq = its fence.
 * 0, or -1: the CPU has to do it */
static int gfx_fill(uint64_t mc, uint64_t bytes, uint32_t value, uint64_t *seq)
{
    struct gfx_ring *r = &gfx_r[GPU_RING_GFX];
    const uint32_t step = 32u << 20;    /* BYTE_COUNT has 26 bits */
    if (!r->on || r->hung || gfx_fake || gfx_resetting) return -1;
    if (gfx_space(r, 96u + (uint32_t)((bytes + step - 1) / step) * 7u) || gfx_resetting) return -1;
    gfx_mem_sync(r);
    for (uint64_t o = 0; o < bytes; o += step) {
        uint64_t a = mc + o, n = bytes - o < step ? bytes - o : step;
        gfx_emit(r, PKT3(OP_DMA_DATA, 5));
        gfx_emit(r, (1u << 31) | (2u << 29) | (3u << 20));     /* as gfx_dma_ib's fill */
        gfx_emit(r, value);
        gfx_emit(r, 0);
        gfx_emit(r, (uint32_t)a);
        gfx_emit(r, (uint32_t)(a >> 32));
        gfx_emit(r, (uint32_t)n);
    }
    *seq = gfx_fence(r);
    gfx_commit(r);
    gfx_note(GPU_RING_GFX, *seq, 0);
    return 0;
}

uint64_t gpu_gfx_done(int ring)
{
    if (ring < 0 || ring >= GPU_NRINGS || !gfx_r[ring].on) return 0;
    return gfx_fake ? fake_done(ring) : gfx_done_r(&gfx_r[ring]);
}
uint64_t gpu_gfx_emitted(int ring) { return ring >= 0 && ring < GPU_NRINGS ? gfx_r[ring].seq : 0; }
int gpu_gfx_on(void) { return gfx_r[0].on || gfx_r[1].on; }
int gpu_gfx_ring_on(int ring) { return ring >= 0 && ring < GPU_NRINGS && gfx_r[ring].on; }

int gpu_gfx_wait(int ring, uint64_t seq, uint64_t timeout_us)
{
    if (ring < 0 || ring >= GPU_NRINGS || !gfx_r[ring].on) return -EIO;
    struct gfx_ring *r = &gfx_r[ring];
    /* a ring that is stuck is gpu_hang.c's (its poller sees it); this only waits */
    uint64_t t0 = clock_us();
    while (gpu_gfx_done(ring) < seq) {
        if (!r->on) return -EIO;
        uint64_t t = clock_us() - t0;
        if (t > timeout_us) { if (t >= 2000000) hang_kick(); return -ETIME; }
        if (t > 200) task_sleep_ms(1);
        else __asm__ volatile ("pause");
    }
    return 0;
}

/* every job on the rings has finished (before a reload hands them over): 0, or -1 */
static int gfx_idle(uint32_t ms)
{
    for (int i = 0; i < GPU_NRINGS; i++)
        if (gfx_r[i].on && gpu_gfx_wait(i, gfx_r[i].seq, (uint64_t)ms * 1000)) return -1;
    return 0;
}

/* ------------------------------------------------------------ 4. the gfx ring */
static void gfx_halt(void)
{
    uint32_t v = rr(CP_ME_CNTL);
    v = REG_SET(v, CP_ME_CNTL, ME_HALT, 1);
    v = REG_SET(v, CP_ME_CNTL, PFP_HALT, 1);
    v = REG_SET(v, CP_ME_CNTL, CE_HALT, 1);
    wr(CP_ME_CNTL, v);
    wr(CP_MEC_CNTL, CP_MEC_CNTL__MEC_ME1_HALT_MASK | CP_MEC_CNTL__MEC_ME2_HALT_MASK);
    gfx_udelay(50);
    gfx_r[0].on = gfx_r[1].on = 0;
}

/* the module is going: both rings stop (the RLC keeps running) */
void gpu_gfx_stop(void)
{
    if (!gpu_gfx_on()) return;
    gfx_halt();
    gi("gfx: rings halted");
}

static void gfx_cp_enable(int on)
{
    uint32_t v = rr(CP_ME_CNTL), x = on ? 0 : 1;
    v = REG_SET(v, CP_ME_CNTL, CE_INVALIDATE_ICACHE, x);
    v = REG_SET(v, CP_ME_CNTL, PFP_INVALIDATE_ICACHE, x);
    v = REG_SET(v, CP_ME_CNTL, ME_INVALIDATE_ICACHE, x);
    v = REG_SET(v, CP_ME_CNTL, CE_PIPE0_RESET, x);
    v = REG_SET(v, CP_ME_CNTL, CE_PIPE1_RESET, x);
    v = REG_SET(v, CP_ME_CNTL, PFP_PIPE0_RESET, x);
    v = REG_SET(v, CP_ME_CNTL, PFP_PIPE1_RESET, x);
    v = REG_SET(v, CP_ME_CNTL, ME_PIPE0_RESET, x);
    v = REG_SET(v, CP_ME_CNTL, ME_PIPE1_RESET, x);
    v = REG_SET(v, CP_ME_CNTL, ME_HALT, x);
    v = REG_SET(v, CP_ME_CNTL, PFP_HALT, x);
    v = REG_SET(v, CP_ME_CNTL, CE_HALT, x);
    wr(CP_ME_CNTL, v);
    gfx_udelay(50);
}

static int gfx_ring_test(struct gfx_ring *r)
{
    wr(SCRATCH_REG0, 0xCAFEDEADu);
    if (gfx_space(r, 8)) return -1;
    gfx_emit(r, PKT3(OP_SET_UCONFIG_REG, 1));
    gfx_emit(r, SCRATCH_REG0 - UCONFIG_START);
    gfx_emit(r, 0xDEADBEEFu);
    uint64_t t0 = clock_us();
    gfx_commit(r);
    while (rr(SCRATCH_REG0) != 0xDEADBEEFu && clock_us() - t0 < 100000) __asm__ volatile ("pause");
    uint32_t v = rr(SCRATCH_REG0);
    if (v != 0xDEADBEEFu) { gi("gfx: %s ring test: the scratch register reads %08x after 100 ms", r->name, v); return -1; }
    gi("gfx: %s ring test: SET_UCONFIG_REG wrote the scratch register in %u us", r->name, (unsigned)(clock_us() - t0));
    uint64_t s = gfx_fence(r);
    t0 = clock_us();
    gfx_commit(r);
    if (gfx_wait_r(r, s, 100000)) { gi("gfx: %s fence %llu not signalled after 100 ms", r->name, (unsigned long long)s); return -1; }
    gi("gfx: %s fence %llu signalled in %u us (rptr written back: %u)", r->name, (unsigned long long)s,
       (unsigned)(clock_us() - t0), *gfx_wb((int)r->rptr_wb));
    return 0;
}

/* a kernel IB in VRAM: room for n dwords, its CPU pointer and GPU address */
static volatile uint32_t *gfx_ib(uint32_t n, uint64_t *mc)
{
    uint32_t off = (gfx_ib_used + 255u) & ~255u;
    if (off + n * 4 > G_IB_SIZE) off = 0;
    gfx_ib_used = off + n * 4;
    *mc = gpu_vram_mc(G_IB + off);
    return gpu_vptr(G_IB + off);
}

static int gfx_ib_test(struct gfx_ring *r)
{
    uint64_t mc;
    volatile uint32_t *ib = gfx_ib(8, &mc);
    uint64_t a = gfx_wb_mc(WB_TEST + (r->compute ? 1 : 0));
    *gfx_wb(WB_TEST + (r->compute ? 1 : 0)) = 0;
    ib[0] = PKT3(OP_WRITE_DATA, 3);
    ib[1] = (5u << 8) | (1u << 20);     /* memory, WR_CONFIRM */
    ib[2] = (uint32_t)a;
    ib[3] = (uint32_t)(a >> 32);
    ib[4] = 0xDEADBEEFu;
    struct gpu_ib one = { mc, 5 };
    uint64_t s, t0 = clock_us();
    if (gpu_gfx_submit(r->compute, 0, 0, &one, 1, &s)) return -1;
    if (gfx_wait_r(r, s, 200000)) { gi("gfx: %s IB test: fence %llu not signalled after 200 ms", r->name, (unsigned long long)s); return -1; }
    uint32_t v = *gfx_wb(WB_TEST + (r->compute ? 1 : 0));
    if (v != 0xDEADBEEFu) { gi("gfx: %s IB test: the IB's WRITE_DATA left %08x", r->name, v); return -1; }
    gi("gfx: %s IB test: an indirect buffer wrote memory, fence %llu in %u us", r->name, (unsigned long long)s,
       (unsigned)(clock_us() - t0));
    return 0;
}

static int gfx_gfx_ring(void)
{
    struct gfx_ring *r = &gfx_r[GPU_RING_GFX];
    gfx_announce("gfx ring: CP ME/PFP/CE, 64 KiB at VRAM 48 MiB + 128 KiB, no doorbell; then the clear state");
    gfx_zero(r->off, RING_BYTES);
    r->wptr = 0;
    wr(CP_RB_WPTR_DELAY, 0);
    wr(CP_RB_VMID, 0);
    uint32_t bufsz = 13;                /* log2(64 KiB / 8) */
    uint32_t c = REG_SET(0, CP_RB0_CNTL, RB_BUFSZ, bufsz);
    c = REG_SET(c, CP_RB0_CNTL, RB_BLKSZ, bufsz - 2);
    wr(CP_RB0_CNTL, c);
    wr(CP_RB0_WPTR, 0);
    wr(CP_RB0_WPTR_HI, 0);
    uint64_t rp = gfx_wb_mc(WB_GFX_RPTR), wp = gfx_wb_mc(WB_GFX_WPTR);
    wr(CP_RB0_RPTR_ADDR, (uint32_t)rp);
    wr(CP_RB0_RPTR_ADDR_HI, (uint32_t)(rp >> 32) & 0xFFFFu);
    wr(CP_RB_WPTR_POLL_ADDR_LO, (uint32_t)wp);
    wr(CP_RB_WPTR_POLL_ADDR_HI, (uint32_t)(wp >> 32));
    task_sleep_ms(1);
    wr(CP_RB0_CNTL, c);
    uint64_t base = gpu_vram_mc(r->off) >> 8;
    wr(CP_RB0_BASE, (uint32_t)base);
    wr(CP_RB0_BASE_HI, (uint32_t)(base >> 32));
    wr(CP_RB_DOORBELL_CONTROL, REG_SET(rr(CP_RB_DOORBELL_CONTROL), CP_RB_DOORBELL_CONTROL, DOORBELL_EN, 0));
    wr(CP_RB_DOORBELL_RANGE_LOWER, REG_SET(0, CP_RB_DOORBELL_RANGE_LOWER, DOORBELL_RANGE_LOWER, DOORBELL_GFX0));
    wr(CP_RB_DOORBELL_RANGE_UPPER, CP_RB_DOORBELL_RANGE_UPPER__DOORBELL_RANGE_UPPER_MASK);
    /* cp_gfx_start */
    wr(CP_MAX_CONTEXT, 7);
    wr(CP_DEVICE_ID, 1);
    gfx_cp_enable(1);
    gi("gfx: gfx ring: CP running (me cntl %08x), rb cntl %08x base %08x", rr(CP_ME_CNTL), rr(CP_RB0_CNTL), rr(CP_RB0_BASE));
    gfx_cp_detail("gfx ring: CP just started");
    /* before Linux's clear-state preamble: does the CP take a packet at all? (gpu.pretest=0 skips this) */
    if (gpu_flag("pretest", 1)) {
        wr(SCRATCH_REG1, 0xCAFEDEADu);
        gfx_emit(r, PKT3(OP_SET_UCONFIG_REG, 1));
        gfx_emit(r, SCRATCH_REG1 - UCONFIG_START);
        gfx_emit(r, 0x600DF00Du);
        uint64_t t0 = clock_us();
        gfx_commit(r);
        while (rr(SCRATCH_REG1) != 0x600DF00Du && clock_us() - t0 < 100000) __asm__ volatile ("pause");
        uint32_t v = rr(SCRATCH_REG1);
        gi("gfx: gfx ring: before the clear state, SET_UCONFIG_REG %s (scratch 1 reads %08x after %u us)",
           v == 0x600DF00Du ? "works" : "was not done", v, (unsigned)(clock_us() - t0));
        if (v != 0x600DF00Du) return -1;   /* the caller dumps the state */
    }
    gfx_emit(r, PKT3(OP_PREAMBLE_CNTL, 0));
    gfx_emit(r, 2u << 28);
    gfx_emit(r, PKT3(OP_CONTEXT_CONTROL, 1));
    gfx_emit(r, 0x80000000u);
    gfx_emit(r, 0x80000000u);
    for (const uint32_t *p = gfx_clear_state; *p; ) {
        uint32_t reg = p[0], cnt = p[1];
        gfx_emit(r, PKT3(OP_SET_CONTEXT_REG, cnt));
        gfx_emit(r, reg - CONTEXT_START);
        for (uint32_t i = 0; i < cnt; i++) gfx_emit(r, p[2 + i]);
        p += 2 + cnt;
    }
    gfx_emit(r, PKT3(OP_PREAMBLE_CNTL, 0));
    gfx_emit(r, 3u << 28);
    gfx_emit(r, PKT3(OP_CLEAR_STATE, 0));
    gfx_emit(r, 0);
    gfx_emit(r, PKT3(OP_SET_BASE, 2));
    gfx_emit(r, 3);                         /* CE_PARTITION_BASE */
    gfx_emit(r, 0x8000);
    gfx_emit(r, 0x8000);
    gfx_emit(r, PKT3(OP_SET_UCONFIG_REG, 1));
    gfx_emit(r, (2u << 28) | (VGT_INDEX_TYPE - UCONFIG_START));
    gfx_emit(r, 0);
    gfx_commit(r);
    r->on = 1;
    if (gfx_ring_test(r) || gfx_ib_test(r)) { r->on = 0; return -1; }
    return 0;
}

/* ------------------------------------------------------------ 5. compute */
static int gfx_doorbells(void)
{
    if (!gfx_db) {
        if (!g.db_bar || g.db_bar_size < 0x1000) { gi("gfx failed: no doorbell BAR"); return -1; }
        gfx_db = (volatile uint8_t *)pci_map_bar(g.pd, 2);
        if (!gfx_db) { gi("gfx failed: the doorbell BAR (%llx) is not mapped", (unsigned long long)g.db_bar); return -1; }
    }
    gi("gfx: doorbells: aperture %08x, sdma0 range %08x, ih range %08x, mec range %08x..%08x", rr(RCC_DOORBELL_APER_EN),
       rr(BIF_SDMA0_DOORBELL_RANGE), rr(BIF_IH_DOORBELL_RANGE), rr(CP_MEC_DOORBELL_RANGE_LOWER),
       rr(CP_MEC_DOORBELL_RANGE_UPPER));
    wr(RCC_DOORBELL_APER_EN, REG_SET(rr(RCC_DOORBELL_APER_EN), RCC_DOORBELL_APER_EN, BIF_DOORBELL_APER_EN, 1));
    return 0;
}

static int gfx_compute_queue(void)
{
    struct gfx_ring *r = &gfx_r[GPU_RING_COMPUTE];
    if (gfx_doorbells()) return -1;
    gfx_announce("compute: MEC1 on (MEC2 halted), queue 1.0.0 written into the hardware queue registers, doorbell 6");
    gfx_zero(r->off, RING_BYTES);
    gfx_zero(G_MQD, 4096);
    gfx_zero(G_EOP, 4096);
    r->wptr = 0;
    wr(CP_MEC_CNTL, CP_MEC_CNTL__MEC_ME2_HALT_MASK);      /* MEC1 runs */
    gfx_udelay(50);
    gfx_select(1, 0, 0, 0);
    /* the MQD (gfx_v9_0_mqd_init), then the registers from it (kiq_init_register) */
    volatile uint32_t *m = gpu_vptr(G_MQD);
    uint64_t mqd = gpu_vram_mc(G_MQD), eop = gpu_vram_mc(G_EOP) >> 8, pq = gpu_vram_mc(r->off) >> 8;
    uint64_t rp = gfx_wb_mc(WB_C_RPTR), wp = gfx_wb_mc(WB_C_WPTR);
    m[MQD_HEADER] = 0xC0310800u;
    m[MQD_COMPUTE_PIPELINESTAT_ENABLE] = 1;
    m[MQD_COMPUTE_STATIC_THREAD_MGMT_SE0] = m[MQD_COMPUTE_STATIC_THREAD_MGMT_SE1] = 0xFFFFFFFFu;
    m[MQD_COMPUTE_STATIC_THREAD_MGMT_SE2] = m[MQD_COMPUTE_STATIC_THREAD_MGMT_SE3] = 0xFFFFFFFFu;
    m[MQD_COMPUTE_MISC_RESERVED] = 3;
    m[MQD_DYNAMIC_CU_MASK_ADDR_LO] = (uint32_t)(mqd + MQD_DWORDS * 4 + 8);
    m[MQD_DYNAMIC_CU_MASK_ADDR_HI] = (uint32_t)((mqd + MQD_DWORDS * 4 + 8) >> 32);
    m[MQD_DWORDS + 2] = 0xFFFFFFFFu;    /* dynamic_cu_mask */
    m[MQD_DWORDS + 3] = 0xFFFFFFFFu;    /* dynamic_rb_mask */
    m[MQD_CP_HQD_EOP_BASE_ADDR_LO] = (uint32_t)eop;
    m[MQD_CP_HQD_EOP_BASE_ADDR_HI] = (uint32_t)(eop >> 32);
    m[MQD_CP_HQD_EOP_CONTROL] = REG_SET(rr(CP_HQD_EOP_CONTROL), CP_HQD_EOP_CONTROL, EOP_SIZE, 9);   /* 4 KiB */
    uint32_t db = rr(CP_HQD_PQ_DOORBELL_CONTROL);
    db = REG_SET(db, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, DOORBELL_MEC0);
    db = REG_SET(db, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);
    db = REG_SET(db, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_SOURCE, 0);
    db = REG_SET(db, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_HIT, 0);
    m[MQD_CP_HQD_PQ_DOORBELL_CONTROL] = db;
    m[MQD_CP_MQD_BASE_ADDR_LO] = (uint32_t)mqd & 0xFFFFFFFCu;
    m[MQD_CP_MQD_BASE_ADDR_HI] = (uint32_t)(mqd >> 32);
    m[MQD_CP_MQD_CONTROL] = REG_SET(rr(CP_MQD_CONTROL), CP_MQD_CONTROL, VMID, 0);
    m[MQD_CP_HQD_PQ_BASE_LO] = (uint32_t)pq;
    m[MQD_CP_HQD_PQ_BASE_HI] = (uint32_t)(pq >> 32);
    uint32_t pc = rr(CP_HQD_PQ_CONTROL);
    pc = REG_SET(pc, CP_HQD_PQ_CONTROL, QUEUE_SIZE, 13);        /* log2(64 KiB / 4) - 1 */
    pc = REG_SET(pc, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, 9);    /* log2(4096 / 4) - 1 */
    pc = REG_SET(pc, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 0);
    pc = REG_SET(pc, CP_HQD_PQ_CONTROL, ROQ_PQ_IB_FLIP, 0);
    pc = REG_SET(pc, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    pc = REG_SET(pc, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    m[MQD_CP_HQD_PQ_CONTROL] = pc;
    m[MQD_CP_HQD_PQ_RPTR_REPORT_ADDR_LO] = (uint32_t)rp & 0xFFFFFFFCu;
    m[MQD_CP_HQD_PQ_RPTR_REPORT_ADDR_HI] = (uint32_t)(rp >> 32) & 0xFFFFu;
    m[MQD_CP_HQD_PQ_WPTR_POLL_ADDR_LO] = (uint32_t)wp & 0xFFFFFFFCu;
    m[MQD_CP_HQD_PQ_WPTR_POLL_ADDR_HI] = (uint32_t)(wp >> 32) & 0xFFFFu;
    m[MQD_CP_HQD_PQ_RPTR] = rr(CP_HQD_PQ_RPTR);
    m[MQD_CP_HQD_VMID] = 0;
    m[MQD_CP_HQD_PERSISTENT_STATE] = REG_SET(rr(CP_HQD_PERSISTENT_STATE), CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x53);
    m[MQD_CP_HQD_IB_CONTROL] = REG_SET(rr(CP_HQD_IB_CONTROL), CP_HQD_IB_CONTROL, MIN_IB_AVAIL_SIZE, 3);
    uint32_t q = rr(CP_HQD_QUANTUM);
    q = REG_SET(q, CP_HQD_QUANTUM, QUANTUM_EN, 1);
    q = REG_SET(q, CP_HQD_QUANTUM, QUANTUM_SCALE, 1);
    q = REG_SET(q, CP_HQD_QUANTUM, QUANTUM_DURATION, 1);
    m[MQD_CP_HQD_QUANTUM] = q;
    m[MQD_CP_HQD_ACTIVE] = 1;
    *(volatile uint64_t *)(uintptr_t)gfx_wb(WB_C_WPTR) = 0;
    *gfx_wb(WB_C_RPTR) = 0;
    gi("gfx: compute: queue before: active %08x, pq control %08x, doorbell control %08x, mec cntl %08x",
       rr(CP_HQD_ACTIVE), pc, db, rr(CP_MEC_CNTL));
    /* the registers */
    wr(CP_PQ_WPTR_POLL_CNTL, REG_SET(rr(CP_PQ_WPTR_POLL_CNTL), CP_PQ_WPTR_POLL_CNTL, EN, 0));
    wr(CP_HQD_EOP_BASE_ADDR, m[MQD_CP_HQD_EOP_BASE_ADDR_LO]);
    wr(CP_HQD_EOP_BASE_ADDR_HI, m[MQD_CP_HQD_EOP_BASE_ADDR_HI]);
    wr(CP_HQD_EOP_CONTROL, m[MQD_CP_HQD_EOP_CONTROL]);
    wr(CP_HQD_PQ_DOORBELL_CONTROL, db);
    if (rr(CP_HQD_ACTIVE) & 1) {
        wr(CP_HQD_DEQUEUE_REQUEST, 1);
        uint64_t t0 = clock_us();
        while ((rr(CP_HQD_ACTIVE) & 1) && clock_us() - t0 < 100000) { }
        wr(CP_HQD_DEQUEUE_REQUEST, 0);
        wr(CP_HQD_PQ_RPTR, 0);
        wr(CP_HQD_PQ_WPTR_LO, 0);
        wr(CP_HQD_PQ_WPTR_HI, 0);
        m[MQD_CP_HQD_PQ_RPTR] = 0;
    }
    wr(CP_MQD_BASE_ADDR, m[MQD_CP_MQD_BASE_ADDR_LO]);
    wr(CP_MQD_BASE_ADDR_HI, m[MQD_CP_MQD_BASE_ADDR_HI]);
    wr(CP_MQD_CONTROL, m[MQD_CP_MQD_CONTROL]);
    wr(CP_HQD_PQ_BASE, m[MQD_CP_HQD_PQ_BASE_LO]);
    wr(CP_HQD_PQ_BASE_HI, m[MQD_CP_HQD_PQ_BASE_HI]);
    wr(CP_HQD_PQ_CONTROL, pc);
    wr(CP_HQD_PQ_RPTR_REPORT_ADDR, m[MQD_CP_HQD_PQ_RPTR_REPORT_ADDR_LO]);
    wr(CP_HQD_PQ_RPTR_REPORT_ADDR_HI, m[MQD_CP_HQD_PQ_RPTR_REPORT_ADDR_HI]);
    wr(CP_HQD_PQ_WPTR_POLL_ADDR, m[MQD_CP_HQD_PQ_WPTR_POLL_ADDR_LO]);
    wr(CP_HQD_PQ_WPTR_POLL_ADDR_HI, m[MQD_CP_HQD_PQ_WPTR_POLL_ADDR_HI]);
    wr(CP_MEC_DOORBELL_RANGE_LOWER, 0);                       /* (kiq 0 * 2) << 2 */
    wr(CP_MEC_DOORBELL_RANGE_UPPER, (DOORBELL_UQ_END * 2) << 2);
    wr(CP_HQD_PQ_DOORBELL_CONTROL, db);
    wr(CP_HQD_PQ_WPTR_LO, 0);
    wr(CP_HQD_PQ_WPTR_HI, 0);
    wr(CP_HQD_VMID, 0);
    wr(CP_HQD_PERSISTENT_STATE, m[MQD_CP_HQD_PERSISTENT_STATE]);
    wr(CP_HQD_IB_CONTROL, m[MQD_CP_HQD_IB_CONTROL]);
    wr(CP_HQD_QUANTUM, q);
    wr(CP_HQD_ACTIVE, 1);
    wr(CP_PQ_STATUS, REG_SET(rr(CP_PQ_STATUS), CP_PQ_STATUS, DOORBELL_ENABLE, 1));
    gfx_udelay(50);
    gi("gfx: compute: queue on: active %08x, pq base %08x control %08x, doorbell control %08x, eop %08x, pq status %08x",
       rr(CP_HQD_ACTIVE), rr(CP_HQD_PQ_BASE), rr(CP_HQD_PQ_CONTROL), rr(CP_HQD_PQ_DOORBELL_CONTROL),
       rr(CP_HQD_EOP_CONTROL), rr(CP_PQ_STATUS));
    gfx_select(0, 0, 0, 0);
    r->on = 1;
    if (gfx_ring_test(r) || gfx_ib_test(r)) { r->on = 0; return -1; }
    return 0;
}

/* ------------------------------------------------------------ the tests' work */
/* the hand-assembled GFX9 (wave64) shader: buf[i] = base + 3 * i, where
 * i = group * 64 + thread; s[0:1] = buf, s2 = base (user data), s3 = group id */
static const uint32_t gfx_shader[] = {
    0x8E048603u,                        /* s_lshl_b32 s4, s3, 6 */
    0x68020004u,                        /* v_add_u32 v1, s4, v0 */
    0x24040282u,                        /* v_lshlrev_b32 v2, 2, v1 */
    0x7E060201u,                        /* v_mov_b32 v3, s1 */
    0x32040400u,                        /* v_add_co_u32 v2, vcc, s0, v2 */
    0x38060680u,                        /* v_addc_co_u32 v3, vcc, 0, v3, vcc */
    0x10080283u,                        /* v_mul_u32_u24 v4, 3, v1 */
    0x68080802u,                        /* v_add_u32 v4, s2, v4 */
    0xDC708000u, 0x007F0402u,           /* global_store_dword v[2:3], v4, off */
    0xBF8C0000u,                        /* s_waitcnt 0 */
    0xBF810000u,                        /* s_endpgm */
};

static uint32_t ib_sh(volatile uint32_t *ib, uint32_t n, uint32_t reg, uint32_t v)
{
    ib[n++] = PKT3(OP_SET_SH_REG, 1);
    ib[n++] = reg - SH_START;
    ib[n++] = v;
    return n;
}

/* a dispatch of groups x 64 threads writing at dst (a GPU address); returns the IB's length */
static uint32_t gfx_dispatch_ib(volatile uint32_t *ib, uint64_t code, uint64_t dst, uint32_t base, uint32_t groups)
{
    uint32_t n = 0;
    uint32_t rsrc1 = REG_SET(REG_SET(0, COMPUTE_PGM_RSRC1, VGPRS, 1), COMPUTE_PGM_RSRC1, SGPRS, 2);   /* 8 VGPRs, 24 SGPRs */
    uint32_t rsrc2 = REG_SET(REG_SET(0, COMPUTE_PGM_RSRC2, USER_SGPR, 3), COMPUTE_PGM_RSRC2, TGID_X_EN, 1);
    n = ib_sh(ib, n, COMPUTE_PGM_LO, (uint32_t)(code >> 8));
    n = ib_sh(ib, n, COMPUTE_PGM_HI, (uint32_t)(code >> 40));
    n = ib_sh(ib, n, COMPUTE_PGM_RSRC1, rsrc1);
    n = ib_sh(ib, n, COMPUTE_PGM_RSRC2, rsrc2);
    n = ib_sh(ib, n, COMPUTE_RESOURCE_LIMITS, 0);
    n = ib_sh(ib, n, COMPUTE_TMPRING_SIZE, 0);
    n = ib_sh(ib, n, COMPUTE_STATIC_THREAD_MGMT_SE0, 0xFFFFFFFFu);
    n = ib_sh(ib, n, COMPUTE_STATIC_THREAD_MGMT_SE1, 0xFFFFFFFFu);
    n = ib_sh(ib, n, COMPUTE_STATIC_THREAD_MGMT_SE2, 0xFFFFFFFFu);
    n = ib_sh(ib, n, COMPUTE_STATIC_THREAD_MGMT_SE3, 0xFFFFFFFFu);
    n = ib_sh(ib, n, COMPUTE_NUM_THREAD_X, 64);
    n = ib_sh(ib, n, COMPUTE_NUM_THREAD_Y, 1);
    n = ib_sh(ib, n, COMPUTE_NUM_THREAD_Z, 1);
    n = ib_sh(ib, n, COMPUTE_START_X, 0);
    n = ib_sh(ib, n, COMPUTE_START_Y, 0);
    n = ib_sh(ib, n, COMPUTE_START_Z, 0);
    n = ib_sh(ib, n, COMPUTE_USER_DATA_0, (uint32_t)dst);
    n = ib_sh(ib, n, COMPUTE_USER_DATA_1, (uint32_t)(dst >> 32));
    n = ib_sh(ib, n, COMPUTE_USER_DATA_2, base);
    ib[n++] = PKT3(OP_DISPATCH_DIRECT, 3);
    ib[n++] = groups;
    ib[n++] = 1;
    ib[n++] = 1;
    ib[n++] = REG_SET(REG_SET(0, COMPUTE_DISPATCH_INITIATOR, COMPUTE_SHADER_EN, 1), COMPUTE_DISPATCH_INITIATOR, FORCE_START_AT_000, 1);
    ib[n++] = PKT3(OP_EVENT_WRITE, 0);
    ib[n++] = 7u | (4u << 8);           /* CS_PARTIAL_FLUSH */
    return n;
}

static int gfx_shader_test(uint32_t groups, uint32_t base, long *us)
{
    volatile uint32_t *code = gpu_vptr(G_SHADER), *out = gpu_vptr(G_TEST);
    for (uint32_t i = 0; i < sizeof gfx_shader / 4; i++) code[i] = gfx_shader[i];
    for (uint32_t i = 0; i < groups * 64; i++) out[i] = 0xEEEEEEEEu;
    uint64_t mc;
    volatile uint32_t *ib = gfx_ib(128, &mc);
    uint32_t n = gfx_dispatch_ib(ib, gpu_vram_mc(G_SHADER), gpu_vram_mc(G_TEST), base, groups);
    struct gpu_ib one = { mc, n };
    uint64_t s, t0 = clock_us();
    if (gpu_gfx_submit(GPU_RING_COMPUTE, 0, 0, &one, 1, &s)) return -1;
    if (gfx_wait_r(&gfx_r[GPU_RING_COMPUTE], s, 500000)) { gi("gfx: shader: fence %llu not signalled after 500 ms", (unsigned long long)s); return -1; }
    *us = (long)(clock_us() - t0);
    uint32_t bad = 0, first = ~0u;
    for (uint32_t i = 0; i < groups * 64; i++)
        if (out[i] != base + 3 * i) { if (first == ~0u) first = i; bad++; }
    if (bad) {
        gi("gfx: shader: %u of %u words wrong (first at %u: %08x, expected %08x)", bad, groups * 64, first, out[first],
           base + 3 * first);
        return -1;
    }
    return 0;
}

/* the CP's DMA on the gfx ring: fill a, copy a to b (GPU addresses), bytes <= 1 MiB each */
static uint32_t gfx_dma_ib(volatile uint32_t *ib, uint64_t a, uint64_t b, uint32_t bytes, uint32_t value)
{
    uint32_t n = 0;
    ib[n++] = PKT3(OP_DMA_DATA, 5);
    ib[n++] = (1u << 31) | (2u << 29) | (3u << 20);        /* CP_SYNC, from DATA, to memory through L2 */
    ib[n++] = value;
    ib[n++] = 0;
    ib[n++] = (uint32_t)a;
    ib[n++] = (uint32_t)(a >> 32);
    ib[n++] = bytes;
    ib[n++] = PKT3(OP_DMA_DATA, 5);
    ib[n++] = (1u << 31) | (3u << 29) | (3u << 20);        /* CP_SYNC, memory through L2 to memory through L2 */
    ib[n++] = (uint32_t)a;
    ib[n++] = (uint32_t)(a >> 32);
    ib[n++] = (uint32_t)b;
    ib[n++] = (uint32_t)(b >> 32);
    ib[n++] = bytes | (1u << 30);       /* RAW_WAIT */
    return n;
}

static int gfx_dma_test(int ring, long *us)
{
    const uint32_t N = 256u << 10, A = G_TEST + 0x10000u, B = G_TEST + 0x50000u;
    volatile uint32_t *a = gpu_vptr(A), *b = gpu_vptr(B);
    for (uint32_t i = 0; i < N / 4; i++) { a[i] = i; b[i] = ~i; }
    uint64_t mc;
    volatile uint32_t *ib = gfx_ib(32, &mc);
    uint32_t n = gfx_dma_ib(ib, gpu_vram_mc(A), gpu_vram_mc(B), N, 0x5A5AC3C3u);
    struct gpu_ib one = { mc, n };
    uint64_t s, t0 = clock_us();
    if (gpu_gfx_submit(ring, 0, 0, &one, 1, &s)) return -1;
    if (gfx_wait_r(&gfx_r[ring], s, 500000)) {
        gi("gfx: cp dma: %s fence %llu not signalled after 500 ms", gfx_r[ring].name, (unsigned long long)s);
        return -1;
    }
    *us = (long)(clock_us() - t0);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < N / 4; i++) if (a[i] != 0x5A5AC3C3u || b[i] != 0x5A5AC3C3u) bad++;
    if (bad) { gi("gfx: cp dma: %u of %u words wrong (a[0] %08x b[0] %08x)", bad, N / 4, a[0], b[0]); return -1; }
    return 0;
}

/* ------------------------------------------------------------ the stage */
int gpu_gfx_start(void)
{
    if (gpu_fail_here("gfx")) return -1;
    if (!g.sdma_on) { gi("gfx failed: needs the sdma stage (the PSP's ring and the GART)"); return -1; }
    if (!gfx_started) {
        if (mem_map_mmio(g.fb_phys, (uint64_t)g.vram_mb << 20)) { gi("gfx failed: cannot map the carve-out"); return -1; }
        gfx_started = 1;
    }
    gfx_zero(G_WB, 4096);
    for (int i = 0; i < GPU_NRINGS; i++) {      /* a second start: the fences go on, every old job is over */
        *(volatile uint64_t *)(uintptr_t)gfx_wb((int)gfx_r[i].fence_wb) = gfx_r[i].seq;
        memset(gfx_r[i].pd, 0, sizeof gfx_r[i].pd);
        gfx_r[i].last_vmid = -1;
        gfx_r[i].hung = 0;
    }
    gi("gfx: before: grbm %08x %08x, cp stat %08x, me cntl %08x, mec cntl %08x, rlc cntl %08x stat %08x, gb_addr_config %08x",
       rr(GRBM_STATUS), rr(GRBM_STATUS2), rr(CP_STAT), rr(CP_ME_CNTL), rr(CP_MEC_CNTL), rr(RLC_CNTL), rr(RLC_STAT),
       rr(GB_ADDR_CONFIG));
    uint32_t v = 0, a = gpu_smu_msg(SMU_DISABLE_GFXOFF, 0, &v);
    gi("gfx: smu: no GFXOFF (message 0x8): answer %u", a);
    if (gfx_firmware()) { gfx_halt(); return -1; }
    if (gfx_hub()) { gfx_halt(); return -1; }
    gfx_announce("golden registers (gc_9_1, gc_9_1_rv1, gc_9_x_common), SH_MEM for 16 VMIDs");
    gfx_golden_write();
    gfx_constants();
    gfx_config();
    /* both CPs halted before their rings (cp_resume) */
    gfx_cp_enable(0);
    wr(CP_MEC_CNTL, CP_MEC_CNTL__MEC_INVALIDATE_ICACHE_MASK | CP_MEC_CNTL__MEC_ME1_PIPE0_RESET_MASK |
       CP_MEC_CNTL__MEC_ME1_PIPE1_RESET_MASK | CP_MEC_CNTL__MEC_ME1_PIPE2_RESET_MASK | CP_MEC_CNTL__MEC_ME1_PIPE3_RESET_MASK |
       CP_MEC_CNTL__MEC_ME2_PIPE0_RESET_MASK | CP_MEC_CNTL__MEC_ME2_PIPE1_RESET_MASK | CP_MEC_CNTL__MEC_ME1_HALT_MASK |
       CP_MEC_CNTL__MEC_ME2_HALT_MASK);
    gfx_udelay(50);
    if (gfx_rlc()) { gfx_halt(); return -1; }
    long us = 0;
    /* Linux brings a compute queue (the KIQ) up before the gfx ring; each one that passes stays on */
    int cok = gfx_compute_queue() == 0;
    if (!cok) gfx_dump("compute");
    else if (gfx_shader_test(16, 0x1000u, &us)) { gfx_dump("shader"); cok = 0; }
    else gi("gfx: shader: 16 groups x 64 threads wrote 1024 words (base + 3 * i) in %ld us; the CPU checked all of them", us);
    if (!cok) {
        gfx_r[GPU_RING_COMPUTE].on = 0;
        wr(CP_MEC_CNTL, CP_MEC_CNTL__MEC_ME1_HALT_MASK | CP_MEC_CNTL__MEC_ME2_HALT_MASK);
    }
    int gok = gfx_gfx_ring() == 0;
    if (!gok) {
        gfx_dump("gfx ring");
        gi("gfx: gfx ring: halting and restarting the CP's microengines once");
        gfx_cp_enable(0);
        gfx_udelay(100);
        gok = gfx_gfx_ring() == 0;
        if (!gok) { gfx_dump("gfx ring, second start"); gfx_cp_enable(0); gfx_r[GPU_RING_GFX].on = 0; }
    }
    if (!gok && !cok) { gfx_halt(); gi("gfx failed: neither the gfx ring nor the compute queue passed its tests"); return -1; }
    int dr = gok ? GPU_RING_GFX : GPU_RING_COMPUTE;
    if (gfx_dma_test(dr, &us)) gfx_dump("cp dma");
    else gi("gfx: cp dma: the %s ring filled 256 KiB and copied it in %ld us; the CPU sees both", gfx_r[dr].name, us);
    gi("gfx: on: gfx ring %s, compute queue %s (firmware me %u pfp %u ce %u mec %u rlc %u); grbm %08x, cp stat %08x",
       gok ? "running" : "off (its tests failed)", cok ? "running" : "off (its tests failed)", gpu_gi.me_ver,
       gpu_gi.pfp_ver, gpu_gi.ce_ver, gpu_gi.mec_ver, gpu_gi.rlc_ver, rr(GRBM_STATUS), rr(CP_STAT));
    return 0;
}

/* the self-test's part: fences on both rings, the shader and the DMA again */
int gpu_gfx_test(char *res, int cap)
{
    if (!gpu_gfx_on()) { ksnprintf(res, (size_t)cap, "off"); return 1; }
    int fail = 0;
    long avg[2] = { 0, 0 }, worst[2] = { 0, 0 };
    for (int ring = 0; ring < 2; ring++) {
        struct gfx_ring *r = &gfx_r[ring];
        int nf = 0;
        long sum = 0;
        if (!r->on) { gi("gfx test: %s: off", r->name); fail++; continue; }
        for (int i = 0; i < 100; i++) {
            uint64_t t0 = clock_us();
            if (gpu_gfx_submit(ring, 0, 0, 0, 0, 0)) break;
            if (gfx_wait_r(r, r->seq, 100000)) break;
            long us = (long)(clock_us() - t0);
            sum += us;
            if (us > worst[ring]) worst[ring] = us;
            nf++;
        }
        avg[ring] = nf ? sum / nf : 0;
        gi("gfx test: %s: %d of 100 empty jobs, %ld us on average, %ld us at worst", r->name, nf, avg[ring], worst[ring]);
        if (nf < 100) fail++;
    }
    long sus = -1, dus = -1;
    if (!gfx_r[GPU_RING_COMPUTE].on || gfx_shader_test(64, 0x7000u, &sus)) fail++;
    if (gfx_dma_test(gfx_r[GPU_RING_GFX].on ? GPU_RING_GFX : GPU_RING_COMPUTE, &dus)) fail++;
    gi("gfx test: shader 64 x 64 threads %ld us, cp dma 256 KiB fill + copy %ld us", sus, dus);
    ksnprintf(res, (size_t)cap, "jobs gfx %ld us compute %ld us, shader %ld us, cp dma %ld us, %d of 4 checks failed",
              avg[0], avg[1], sus, dus, fail);
    return fail ? 1 : 0;
}
