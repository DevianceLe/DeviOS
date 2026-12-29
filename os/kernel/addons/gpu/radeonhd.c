/* radeonhd.c -- the add-on radeonhd, AMD Radeon HD 6000 "Caicos" graphics (Evergreen/Northern
 * Islands family, DCE 5; a Radeon HD 6450, 1002:6779, an XFX card).  Before this add-on the firmware's picture (GOP, 1024x768 in VRAM behind
 * BAR0) was all there was: the core copied every frame into it with the CPU.
 *
 * WHAT IT DOES, in stages; each one only after the one before passed its checks, and any failure leaves the core copying
 * frames into the firmware's picture as before (the picture itself is never changed: no mode, no display register is
 * written):
 *   1. survey (read only): VRAM, the memory controller's map, the four display controllers (which one scans the screen
 *      out, its timing), the hotplug lines (is a monitor there?), the engines' state.  "radeonhd: ..." lines;
 *   2. the DMA engine (the "async DMA" ring of r600..Cayman) with its ring in VRAM, 15 MiB into the card's window, beside
 *      the screen: a write, a fence and a VRAM-to-VRAM copy, each read back by the CPU;
 *   3. a GART (VM context 0, one flat page table in VRAM) for the core's composed scene, two test pages and
 *      dv-compositor's pool: the engine reads a RAM page the CPU left dirty in its caches, and writes one RAM page and not
 *      the guard page beside it;
 *   4. the present driver "radeonhd-dma" (vga_attach): each frame's rectangles go from the scene into the screen by the
 *      DMA engine's copies; the CPU does not wait for them (the next frame waits, as intelgfx's headless mode does);
 *   5. gfxaccel's engine "radeonhd-dma" (kernel/gfxaccel.h): dv-compositor's copies between its pool and the scene, and its
 *      fills (a row of the colour in VRAM, copied down: only the packets the start checked).
 * Switches (/etc/devios/cmdline or the kernel's command line): radeonhd=off (or /etc/devios/radeonhd.off), radeonhd.dma=0
 * (stage 1 only), radeonhd.gart=0 (no stage 3-5), radeonhd.present=0, radeonhd.accel=0,
 * radeonhd.fail=dma|gart|present|accel (deliberate failures, to prove the way back).
 * The start's guard as intelgfx's: /etc/devios/radeonhd.try is written at the start and removed after 30 s; a start that
 * did not last leaves the next one at stage 1 (read only), counted in /etc/devios/radeonhd.failed; two in a row keep it
 * there until that file is removed.
 *
 * NOT DONE (docs/radeonhd.md): setting a mode (the monitor's own resolution).  On these chips that runs through the
 * card's AtomBIOS command tables (SetPixelClock, SetCRTC_UsingDTDTiming, EnableCRTC, DIG encoder and transmitter
 * control): an AtomBIOS interpreter and the VBIOS image are needed first.  Page flips and the cursor plane: later.
 *
 * Borrowed: register offsets, bit layouts and packet encodings of Linux's radeon driver (drivers/gpu/drm/radeon:
 * evergreend.h, evergreen_reg.h, r600d.h, evergreen.c, evergreen_dma.c, r600_dma.c; MIT licence, Copyright Advanced Micro
 * Devices, Inc. and Red Hat), written down from what is known of them (no copy of those files is on this machine), so
 * every stage checks the hardware's answers before it goes on.  No radeon code was copied.  LICENSES.md marks it.
 *
 * One C source per module (module.h). */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "pci.h"
#include "vga.h"
#include "vfs.h"
#include "clock.h"
#include "task.h"
#include "ptext.h"
#include "gfxaccel.c"        /* /dev/gfxaccel (kernel/gfxaccel.h): stage 5's engine */

/* ------------------------------------------------------------ registers (byte offsets in BAR2) */
#define RH_CONFIG_MEMSIZE        0x5428u   /* VRAM in MiB */
#define RH_MC_VM_FB_LOCATION     0x2024u   /* start 15:0, end 31:16, in 16 MiB units of the MC's address space */
#define RH_MC_VM_AGP_TOP         0x2028u
#define RH_MC_VM_AGP_BOT         0x202Cu
#define RH_MC_VM_AGP_BASE        0x2030u
#define RH_MC_VM_SYS_LOW         0x2034u   /* the system aperture: 4 KiB units; accesses inside it are physical */
#define RH_MC_VM_SYS_HIGH        0x2038u
#define RH_MC_VM_SYS_DEFAULT     0x203Cu
#define RH_HDP_NONSURFACE_BASE   0x2C04u   /* where BAR0 looks into the MC's space, in 256-byte units */
#define RH_HDP_MEM_FLUSH         0x5480u   /* HDP_MEM_COHERENCY_FLUSH_CNTL */
#define RH_SRBM_STATUS           0x0E50u
#define RH_SRBM_SOFT_RESET       0x0E60u
#define   SOFT_RESET_DMA           (1u << 12)
#define RH_GRBM_STATUS           0x8010u
/* the VM (r600's layout, kept to Cayman) */
#define RH_VM_L2_CNTL            0x1400u
#define   L2_ENABLE                (1u << 0)
#define   L2_FRAGMENT              (1u << 1)
#define   L2_PTE_LRU_UPDATE        (1u << 9)
#define   L2_QUEUE_SIZE(x)         (((x) & 7u) << 14)
#define RH_VM_L2_CNTL2           0x1404u
#define RH_VM_L2_CNTL3           0x1408u
#define   L2_BANK_SELECT(x)        ((x) << 0)
#define   L2_CACHE_UPDATE_MODE(x)  ((x) << 6)
#define RH_VM_L2_STATUS          0x140Cu
#define RH_VM_CONTEXT0_CNTL      0x1410u
#define   CTX_ENABLE               (1u << 0)
#define   CTX_DEPTH(x)             (((x) & 3u) << 1)
#define   CTX_FAULT_DEFAULT        (1u << 4)   /* RANGE_PROTECTION_FAULT_ENABLE_DEFAULT */
#define RH_VM_CONTEXT1_CNTL      0x1414u
#define RH_VM_CONTEXT0_REQ       0x1470u   /* VM_CONTEXT0_REQUEST_RESPONSE: request 3:0, response 7:4 */
#define RH_VM_CONTEXT0_FAULT_DEFAULT 0x1518u
#define RH_VM_CONTEXT0_PT_BASE   0x153Cu
#define RH_VM_CONTEXT0_PT_START  0x155Cu
#define RH_VM_CONTEXT0_PT_END    0x157Cu
#define RH_MC_VM_MD_L1_TLB0      0x2654u   /* MD_L1_TLB0..2, MB_L1_TLB0..3: the same value */
#define RH_MC_VM_MB_L1_TLB0      0x2234u
#define   L1_ENABLE                (1u << 0)
#define   L1_FRAGMENT              (1u << 1)
#define   L1_SYS_NOT_IN_SYS        (3u << 3)   /* outside the system aperture: through the page table */
#define   L1_TLB_SIZE(x)           ((x) << 15)
#define   L1_QUEUE_SIZE(x)         ((x) << 18)
/* the async DMA engine */
#define RH_DMA_RB_CNTL           0xD000u
#define   DMA_RB_ENABLE            (1u << 0)
#define   DMA_RB_SIZE(l2dw)        ((uint32_t)(l2dw) << 1)
#define RH_DMA_RB_BASE           0xD004u   /* 256-byte units */
#define RH_DMA_RB_RPTR           0xD008u   /* bytes, 17:2 */
#define RH_DMA_RB_WPTR           0xD00Cu
#define RH_DMA_RB_RPTR_ADDR_HI   0xD01Cu
#define RH_DMA_RB_RPTR_ADDR_LO   0xD020u
#define RH_DMA_IB_CNTL           0xD024u
#define   DMA_IB_ENABLE            (1u << 0)
#define RH_DMA_CNTL              0xD02Cu
#define   DMA_CTXEMPTY_INT         (1u << 28)
#define RH_DMA_STATUS            0xD034u
#define   DMA_IDLE                 (1u << 0)
#define RH_DMA_MODE              0xD0BCu
#define DMA_PKT(cmd, sub, n)     ((((uint32_t)(cmd) & 0xFu) << 28) | (((uint32_t)(sub) & 0xFFu) << 20) | ((uint32_t)(n) & 0xFFFFFu))
#define DMA_WRITE                0x2u
#define DMA_COPY                 0x3u
#define DMA_FENCE                0x6u
#define DMA_SRBM_WRITE           0x9u
#define DMA_NOP                  0xFu
#define DMA_COPY_MAX_DW          0xFFFFFu
/* display controllers: the CRTC and graphics blocks of DCE 4/5, 0x6800 + these offsets */
#define RH_GRPH_ENABLE           0x6800u
#define RH_GRPH_CONTROL          0x6804u
#define RH_GRPH_PRIMARY          0x6810u
#define RH_GRPH_PITCH            0x6818u   /* pixels */
#define RH_GRPH_PRIMARY_HI       0x681Cu
#define RH_GRPH_X_START          0x682Cu
#define RH_GRPH_Y_START          0x6830u
#define RH_GRPH_X_END            0x6834u
#define RH_GRPH_Y_END            0x6838u
#define RH_CRTC_H_TOTAL          0x6E00u   /* total - 1 */
#define RH_CRTC_V_TOTAL          0x6E1Cu
#define RH_CRTC_CONTROL          0x6E70u   /* bit 0: the controller runs */
#define RH_CRTC_FRAME_COUNT      0x6E98u
#define RH_HPD_STATUS(i)         (0x601Cu + (uint32_t)(i) * 0xCu)   /* bit 1: sense */
#define RH_HPD_CONTROL(i)        (0x6024u + (uint32_t)(i) * 0xCu)   /* bit 28: detection on */
static const uint32_t rh_crtc_off[4] = { 0x0000u, 0x0C00u, 0x9800u, 0xA400u };   /* Caicos has four */

/* PTE: valid, system, snooped, readable, writeable */
#define RH_PTE_FLAGS             (1u | 2u | 4u | 32u | 64u)

/* ------------------------------------------------------------ the card's memory this add-on uses */
#define RH_MISC_OFF      0xF00000u          /* 15 MiB into BAR0, inside the 16 MiB the core maps write-combining */
#define RH_MISC_SIZE     0x80000u
#define RH_RING_OFF      0x00000u           /* 64 KiB ring */
#define RH_RING_DW       16384u
#define RH_RING_L2       14
#define RH_FENCE_OFF     0x10000u           /* +0 the fence, +4 the ring test's word */
#define RH_TESTA_OFF     0x11000u
#define RH_TESTB_OFF     0x12000u
#define RH_PT_OFF        0x20000u           /* the GART's page table: 16384 entries, 64 MiB of GTT */
#define RH_PT_N          16384u
#define RH_FILL_OFF      0x40000u           /* fills: the CPU writes one row of the colour here, the engine copies it down */
#define RH_FILL_SIZE     0x40000u
#define RH_GTT_SCENE     0u                 /* GTT pages: the scene from 0 (8 MiB at most) */
#define RH_GTT_TESTW     2048u              /* the write check's page, its guard page, the read check's page */
#define RH_GTT_GUARD     2049u
#define RH_GTT_TESTR     2050u
#define RH_GTT_POOL      4096u              /* dv-compositor's pool: 24 MiB */
#define RH_POOL_MAX      0x1800000u
#define RH_BATCH_DW      12000u             /* the most one frame or batch puts on the ring (it is idle before each) */

struct rh {
    const struct pci_dev *pd;
    volatile uint32_t *mmio;
    uint64_t bar0, bar0_size, lfb;
    uint32_t vram_mb;
    uint64_t fb_start, fb_end, bar0_mc;     /* the MC's addresses of VRAM and of BAR0's first byte */
    uint64_t gtt_start;
    int screen_crtc;                        /* the controller that scans the screen out, -1: none (no monitor lit) */
    int hpd_sense, hpd_on;                  /* bit i: hotplug line i+1 */
    /* stage 2 */
    uint8_t *misc;                          /* the CPU's view of the misc area (write-combining) */
    uint64_t misc_mc;
    volatile uint32_t *ring, *fence;
    uint32_t wptr, seq, dma_on;
    uint32_t pending;                       /* work on the ring not yet waited for */
    /* stage 3 */
    int gart_on;
    uint32_t saved_vm[20];
    void *test_raw, *dummy_raw;
    uint32_t *testw, *guard, *testr, *dummy;
    /* stage 4/5 */
    int present_on, accel_on, pool_on;
    uint32_t pool_pages;
    uint32_t frames, rects, fails, batches, waits;
    uint64_t wait_us, queue_us;
    uint32_t batch_dw, fill_used;
    /* the guard */
    uint64_t start_ms;
    int try_cleared, stages_done;
};
static struct rh h;
static struct module *rh_self;

/* ------------------------------------------------------------ the log */
#define RH_INFO_CAP 6144
static char *rh_info;
static int rh_info_len;

static void ri(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ri(const char *fmt, ...)
{
    char line[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(line, sizeof line, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_INFO, "radeonhd: %s", line);
    if (!rh_info) rh_info = kmalloc(RH_INFO_CAP);
    int n = (int)strlen(line);
    if (rh_info && rh_info_len + n + 2 < RH_INFO_CAP) {
        memcpy(rh_info + rh_info_len, line, (size_t)n);
        rh_info_len += n;
        rh_info[rh_info_len++] = '\n';
        rh_info[rh_info_len] = 0;
    }
}

/* ------------------------------------------------------------ switches: the command line, then /etc/devios/cmdline */
static char rh_fcmd[256];

static void rh_fcmd_load(void)
{
    void *data = 0;
    size_t len = 0;
    if (vfs_read_all("/etc/devios/cmdline", &data, &len, 4096) || !data) return;
    if (len >= sizeof rh_fcmd) len = sizeof rh_fcmd - 1;
    memcpy(rh_fcmd, data, len);
    rh_fcmd[len] = 0;
    kmfree(data);
}

static const char *rh_opt(const char *key, char *v, int cap)
{
    const char *k = kcmdline_get(key);
    if (k) { strlcpy(v, k, (size_t)cap); return v; }
    int kl = (int)strlen(key);
    for (const char *p = rh_fcmd; *p; ) {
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

static int rh_flag(const char *key, int dflt)
{
    char k[40], v[16];
    ksnprintf(k, sizeof k, "radeonhd.%s", key);
    return rh_opt(k, v, sizeof v) ? (int)kstrtol(v, 0, 10) : dflt;
}

static int rh_fail_is(const char *stage)
{
    char v[16];
    const char *f = rh_opt("radeonhd.fail", v, sizeof v);
    return f && !strcmp(f, stage);
}

static int rh_fail_here(const char *stage)
{
    char v[16];
    const char *f = rh_opt("radeonhd.fail", v, sizeof v);
    if (!f || strcmp(f, stage)) return 0;
    ri("%s failed: deliberate failure (radeonhd.fail=%s)", stage, stage);
    return 1;
}

/* ------------------------------------------------------------ registers */
#ifdef RH_SIM
static uint32_t rhs_rd(uint32_t off);
static void rhs_wr(uint32_t off, uint32_t v);
static uint32_t rd(uint32_t off) { return rhs_rd(off); }
static void wr(uint32_t off, uint32_t v) { rhs_wr(off, v); }
#else
static uint32_t rd(uint32_t off) { return h.mmio[off >> 2]; }
static void wr(uint32_t off, uint32_t v) { h.mmio[off >> 2] = v; }
#endif

static void hdp_flush(void)
{
    __asm__ volatile ("mfence" ::: "memory");
    wr(RH_HDP_MEM_FLUSH, 1);
    (void)rd(RH_HDP_MEM_FLUSH);
}

static void clflush_range(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64) __asm__ volatile ("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile ("mfence" ::: "memory");
}

/* ------------------------------------------------------------ the guard (as intelgfx's) */
#define RH_OFF  "/etc/devios/radeonhd.off"
#define RH_TRY  "/etc/devios/radeonhd.try"
#define RH_FAIL "/etc/devios/radeonhd.failed"

static int rh_file_there(const char *p)
{
    struct vfs_stat st;
    return vfs_stat(p, &st) == 0;
}

static int rh_fails_in_row(void)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all(RH_FAIL, (void **)&t, &n, 256) || !t) return rh_file_there(RH_FAIL) ? 2 : 0;
    int c = n && t[0] >= '1' && t[0] <= '9' ? (int)kstrtol(t, 0, 10) : 2;
    kmfree(t);
    return c;
}

/* 1: the engines may start (radeonhd.try written), 0: read only this time */
static int rh_guard_start(void)
{
    if (rh_file_there(RH_TRY)) {
        int n = rh_fails_in_row() + 1;
        char c[48];
        int len = ksnprintf(c, sizeof c, "%d starts in a row did not last\n", n);
        vfs_unlink(RH_TRY);
        if (vfs_write_all(RH_FAIL, c, (size_t)len) < 0) ri("guard: %s could not be written", RH_FAIL);
        if (n >= 2) ri("off: the last start did not last (%s was left), the %d before it neither; read only until %s is removed",
                       RH_TRY, n - 1, RH_FAIL);
        else ri("off: the last start did not last (%s was left); read only this once, the next start tries again", RH_TRY);
        return 0;
    }
    if (rh_fails_in_row() >= 2) {
        ri("off: %s says the last starts did not last; read only (remove it to try again)", RH_FAIL);
        return 0;
    }
    static const char msg[] = "radeonhd started its engines; removed after 30 s\n";
    if (vfs_write_all(RH_TRY, msg, sizeof msg - 1) < 0) ri("guard: %s could not be written; going on without it", RH_TRY);
    h.start_ms = clock_ms();
    return 1;
}

static void rh_guard_done(const char *why)
{
    if (h.try_cleared) return;
    h.try_cleared = 1;
    vfs_unlink(RH_TRY);
    if (h.dma_on && rh_file_there(RH_FAIL)) vfs_unlink(RH_FAIL);
    ri("guard: %s removed (%s)", RH_TRY, why);
}

static int rh_guard_spawned;
static void rh_guard_task(void *arg)
{
    (void)arg;
    rh_guard_done(h.present_on ? "the desktop ran 30 s with the DMA engine's copies" : "30 s after the start");
}

static int rh_poll(void *arg)
{
    (void)arg;
    if (h.pd && h.stages_done && h.start_ms && !h.try_cleared && !rh_guard_spawned && clock_ms() - h.start_ms > 30000) {
        rh_guard_spawned = 1;
        if (mod_task_spawn(rh_self, "radeonhd-guard", rh_guard_task, 0, 0) < 0) rh_guard_spawned = 0;
    }
    return 0;
}

/* ------------------------------------------------------------ stage 1: the survey (read only) */
static void rh_survey(void)
{
    h.vram_mb = rd(RH_CONFIG_MEMSIZE);
    uint32_t loc = rd(RH_MC_VM_FB_LOCATION);
    h.fb_start = (uint64_t)(loc & 0xFFFFu) << 24;
    h.fb_end = ((uint64_t)(loc >> 16) << 24) | 0xFFFFFFull;
    h.bar0_mc = (uint64_t)rd(RH_HDP_NONSURFACE_BASE) << 8;
    ri("memory: VRAM %u MiB at MC %llx-%llx; BAR0 %llx (%llu MiB) shows MC %llx; system aperture %llx-%llx (default %llx); AGP %08x-%08x base %08x",
       h.vram_mb, (unsigned long long)h.fb_start, (unsigned long long)h.fb_end, (unsigned long long)h.bar0,
       (unsigned long long)(h.bar0_size >> 20), (unsigned long long)h.bar0_mc,
       (unsigned long long)rd(RH_MC_VM_SYS_LOW) << 12, ((unsigned long long)rd(RH_MC_VM_SYS_HIGH) << 12) | 0xFFF,
       (unsigned long long)rd(RH_MC_VM_SYS_DEFAULT) << 12, rd(RH_MC_VM_AGP_BOT), rd(RH_MC_VM_AGP_TOP), rd(RH_MC_VM_AGP_BASE));
    uint64_t want = h.bar0_mc + (h.lfb - h.bar0);
    h.screen_crtc = -1;
    for (int c = 0; c < 4; c++) {
        uint32_t o = rh_crtc_off[c];
        uint32_t ctl = rd(RH_CRTC_CONTROL + o), en = rd(RH_GRPH_ENABLE + o);
        if (!(ctl & 1)) { ri("display %d: off", c); continue; }
        uint64_t surf = ((uint64_t)(rd(RH_GRPH_PRIMARY_HI + o) & 0xFF) << 32) | (rd(RH_GRPH_PRIMARY + o) & ~0xFFu);
        uint32_t ht = (rd(RH_CRTC_H_TOTAL + o) & 0x3FFF) + 1, vt = (rd(RH_CRTC_V_TOTAL + o) & 0x3FFF) + 1;
        uint32_t w = rd(RH_GRPH_X_END + o) - rd(RH_GRPH_X_START + o), hh = rd(RH_GRPH_Y_END + o) - rd(RH_GRPH_Y_START + o);
        uint32_t f0 = rd(RH_CRTC_FRAME_COUNT + o);
        uint64_t t0 = clock_us();
        while (clock_us() - t0 < 250000) task_sleep_ms(10);
        uint32_t f1 = rd(RH_CRTC_FRAME_COUNT + o);
        uint64_t dt = clock_us() - t0;
        uint32_t mhz = dt ? (uint32_t)((uint64_t)(f1 - f0) * 1000000000ull / dt) : 0;
        int is_screen = en & 1 && surf == want;
        if (is_screen && h.screen_crtc < 0) h.screen_crtc = c;
        ri("display %d: on, %ux%u of %ux%u, about %u.%03u Hz counted; surface %s at MC %llx, pitch %u pixels, control %08x%s", c, w, hh, ht, vt,
           mhz / 1000, mhz % 1000, en & 1 ? "on" : "off", (unsigned long long)surf, rd(RH_GRPH_PITCH + o), rd(RH_GRPH_CONTROL + o),
           is_screen ? ": the screen the core draws" : "");
    }
    h.hpd_sense = h.hpd_on = 0;
    for (int i = 0; i < 6; i++) {
        if (rd(RH_HPD_STATUS(i)) & 2u) h.hpd_sense |= 1 << i;
        if (rd(RH_HPD_CONTROL(i)) & (1u << 28)) h.hpd_on |= 1 << i;
    }
    ri("monitors: hotplug lines 1-6 sense %d%d%d%d%d%d, detection on %d%d%d%d%d%d (a digital monitor raises its line; VGA has none)%s",
       h.hpd_sense & 1, h.hpd_sense >> 1 & 1, h.hpd_sense >> 2 & 1, h.hpd_sense >> 3 & 1, h.hpd_sense >> 4 & 1, h.hpd_sense >> 5 & 1,
       h.hpd_on & 1, h.hpd_on >> 1 & 1, h.hpd_on >> 2 & 1, h.hpd_on >> 3 & 1, h.hpd_on >> 4 & 1, h.hpd_on >> 5 & 1,
       h.screen_crtc < 0 ? "; no display controller scans the screen out" : "");
    ri("engines: GRBM %08x SRBM %08x (soft reset %08x), DMA status %08x ring %08x; VM: L2 %08x context0 %08x context1 %08x, L1 TLB %08x %08x",
       rd(RH_GRBM_STATUS), rd(RH_SRBM_STATUS), rd(RH_SRBM_SOFT_RESET), rd(RH_DMA_STATUS), rd(RH_DMA_RB_CNTL), rd(RH_VM_L2_CNTL), rd(RH_VM_CONTEXT0_CNTL),
       rd(RH_VM_CONTEXT1_CNTL), rd(RH_MC_VM_MD_L1_TLB0), rd(RH_MC_VM_MB_L1_TLB0));
}

/* ------------------------------------------------------------ stage 2: the DMA engine */
static void ring_put(uint32_t v) { h.ring[h.wptr] = v; h.wptr = (h.wptr + 1) & (RH_RING_DW - 1); }

static uint32_t ring_rptr(void) { return (rd(RH_DMA_RB_RPTR) & 0x3FFFCu) >> 2; }

/* the queued commands to the engine: padded to 16 dwords, the CPU's writes through the HDP, then the write pointer */
static void ring_kick(void)
{
    while (h.wptr & 15) ring_put(DMA_PKT(DMA_NOP, 0, 0));
    hdp_flush();
    wr(RH_DMA_RB_WPTR, (h.wptr << 2) & 0x3FFFCu);
}

/* a fence (then the HDP flushed, so the CPU reads what the engine wrote) */
static void ring_fence(void)
{
    h.seq++;
    ring_put(DMA_PKT(DMA_FENCE, 0, 0));
    ring_put((uint32_t)(h.misc_mc + RH_FENCE_OFF) & ~3u);
    ring_put((uint32_t)((h.misc_mc + RH_FENCE_OFF) >> 32) & 0xFF);
    ring_put(h.seq);
    ring_put(DMA_PKT(DMA_SRBM_WRITE, 0, 0));
    ring_put((0xFu << 16) | (RH_HDP_MEM_FLUSH >> 2));
    ring_put(1);
}

/* the engine has reached the last fence: 0, or -1 after 100 ms */
static int ring_wait(void)
{
    uint64_t t0 = clock_us();
    for (;;) {
        if (ring_rptr() == h.wptr) {
            hdp_flush();
            if (h.fence[0] == h.seq) return 0;
        }
        if (clock_us() - t0 > 100000) return -1;
        __asm__ volatile ("pause");
    }
}

static void dma_report(const char *what)
{
    ri("dma failed: %s (rptr %08x wptr %08x cntl %08x status %08x fence %u of %u, GRBM %08x SRBM %08x VM L2 %08x)", what,
       rd(RH_DMA_RB_RPTR), rd(RH_DMA_RB_WPTR), rd(RH_DMA_RB_CNTL), rd(RH_DMA_STATUS), h.fence ? h.fence[0] : 0, h.seq,
       rd(RH_GRBM_STATUS), rd(RH_SRBM_STATUS), rd(RH_VM_L2_STATUS));
}

static void dma_halt(void)
{
    wr(RH_DMA_RB_CNTL, rd(RH_DMA_RB_CNTL) & ~DMA_RB_ENABLE);
    h.dma_on = 0;
}

/* a linear copy of n dwords between two MC addresses */
static void put_copy(uint64_t dst, uint64_t src, uint32_t n)
{
    ring_put(DMA_PKT(DMA_COPY, 0, n));
    ring_put((uint32_t)dst & ~3u);
    ring_put((uint32_t)src & ~3u);
    ring_put((uint32_t)(dst >> 32) & 0xFF);
    ring_put((uint32_t)(src >> 32) & 0xFF);
}

static int dma_start(void)
{
    if (rh_fail_here("dma")) return -1;
    uint32_t srst = rd(RH_SRBM_SOFT_RESET);
    if (srst & SOFT_RESET_DMA) {                     /* held in reset by the firmware: let it go, as Linux's reset does at its end */
        ri("dma: the engine is held in reset (SRBM_SOFT_RESET %08x); released", srst);
        wr(RH_SRBM_SOFT_RESET, srst & ~SOFT_RESET_DMA);
        (void)rd(RH_SRBM_SOFT_RESET);
    }
    if (rd(RH_DMA_RB_CNTL) & DMA_RB_ENABLE) {
        ri("dma: the firmware left the ring on (%08x, status %08x); it is stopped first", rd(RH_DMA_RB_CNTL), rd(RH_DMA_STATUS));
        dma_halt();
    }
    h.ring = (volatile uint32_t *)(h.misc + RH_RING_OFF);
    h.fence = (volatile uint32_t *)(h.misc + RH_FENCE_OFF);
    for (uint32_t i = 0; i < RH_RING_DW; i++) h.ring[i] = DMA_PKT(DMA_NOP, 0, 0);
    h.fence[0] = 0;
    h.fence[1] = 0xCAFEDEADu;
    h.seq = 0;
    h.wptr = 0;
    hdp_flush();
    uint64_t ring_mc = h.misc_mc + RH_RING_OFF, wb = h.misc_mc + RH_FENCE_OFF + 0x100;
    wr(RH_DMA_RB_CNTL, DMA_RB_SIZE(RH_RING_L2));
    wr(RH_DMA_RB_RPTR, 0);
    wr(RH_DMA_RB_WPTR, 0);
    wr(RH_DMA_RB_RPTR_ADDR_HI, (uint32_t)(wb >> 32) & 0xFF);         /* set, not used: write-back stays off */
    wr(RH_DMA_RB_RPTR_ADDR_LO, (uint32_t)wb & ~3u);
    wr(RH_DMA_RB_BASE, (uint32_t)(ring_mc >> 8));
    wr(RH_DMA_IB_CNTL, DMA_IB_ENABLE);
    wr(RH_DMA_CNTL, rd(RH_DMA_CNTL) & ~DMA_CTXEMPTY_INT);
    wr(RH_DMA_MODE, 1);
    wr(RH_DMA_RB_WPTR, 0);
    wr(RH_DMA_RB_CNTL, DMA_RB_SIZE(RH_RING_L2) | DMA_RB_ENABLE);
    h.dma_on = 1;
    /* a write the CPU reads back */
    uint64_t t0 = clock_us();
    ring_put(DMA_PKT(DMA_WRITE, 0, 1));
    ring_put((uint32_t)(h.misc_mc + RH_FENCE_OFF + 4) & ~3u);
    ring_put((uint32_t)((h.misc_mc + RH_FENCE_OFF + 4) >> 32) & 0xFF);
    ring_put(0xDEADBEEFu);
    ring_fence();
    ring_kick();
    int r0 = ring_wait();
    if (r0 || h.fence[1] != 0xDEADBEEFu) {
        dma_report(r0 ? "the ring did not reach its first fence" : "the ring's test write did not land");
        dma_halt();
        return -1;
    }
    ri("dma: ring on at MC %llx (VRAM, 64 KiB), a write and a fence in %llu us", (unsigned long long)ring_mc,
       (unsigned long long)(clock_us() - t0));
    /* a copy inside VRAM */
    volatile uint32_t *a = (volatile uint32_t *)(h.misc + RH_TESTA_OFF), *b = (volatile uint32_t *)(h.misc + RH_TESTB_OFF);
    for (int i = 0; i < 1024; i++) { a[i] = 0x5A000000u + (uint32_t)i; b[i] = 0; }
    hdp_flush();
    put_copy(h.misc_mc + RH_TESTB_OFF, h.misc_mc + RH_TESTA_OFF, 1024);
    ring_fence();
    ring_kick();
    int r = ring_wait(), bad = 0;
    for (int i = 0; i < 1024; i++) bad += b[i] != 0x5A000000u + (uint32_t)i;
    if (r || bad) {
        dma_report(r ? "a copy inside VRAM did not finish" : "a copy inside VRAM read back wrong");
        if (!r) ri("dma: %d of 1024 words wrong (first %08x)", bad, b[0]);
        dma_halt();
        return -1;
    }
    ri("dma: a copy inside VRAM checks out (1024 of 1024 words)");
    return 0;
}

/* ------------------------------------------------------------ stage 3: the GART (VM context 0) */
static const uint32_t rh_vm_regs[] = {
    RH_VM_L2_CNTL, RH_VM_L2_CNTL2, RH_VM_L2_CNTL3, RH_VM_CONTEXT0_CNTL, RH_VM_CONTEXT1_CNTL, RH_VM_CONTEXT0_PT_START,
    RH_VM_CONTEXT0_PT_END, RH_VM_CONTEXT0_PT_BASE, RH_VM_CONTEXT0_FAULT_DEFAULT,
    RH_MC_VM_MD_L1_TLB0, RH_MC_VM_MD_L1_TLB0 + 4, RH_MC_VM_MD_L1_TLB0 + 8,
    RH_MC_VM_MB_L1_TLB0, RH_MC_VM_MB_L1_TLB0 + 4, RH_MC_VM_MB_L1_TLB0 + 8, RH_MC_VM_MB_L1_TLB0 + 12,
    RH_MC_VM_SYS_LOW, RH_MC_VM_SYS_HIGH, RH_MC_VM_SYS_DEFAULT,      /* last: put back after the TLBs are as they were */
};   /* gart_off restores 9-15 (the L1 TLBs), then 0-8, then 16-18 */
#define RH_NVM ((int)(sizeof rh_vm_regs / sizeof rh_vm_regs[0]))

static void pte_set(uint32_t idx, uint64_t phys)
{
    volatile uint32_t *pt = (volatile uint32_t *)(h.misc + RH_PT_OFF);
    if (idx >= RH_PT_N) return;
    uint64_t e = (phys & ~0xFFFull) | RH_PTE_FLAGS;
    pt[idx * 2] = (uint32_t)e;
    pt[idx * 2 + 1] = (uint32_t)(e >> 32);
}

static void pte_map(uint32_t idx, const void *p, uint32_t bytes)
{
    uint32_t n = (bytes + 4095) >> 12;
    for (uint32_t i = 0; i < n; i++) pte_set(idx + i, (uint64_t)(uintptr_t)p + ((uint64_t)i << 12));
}

static void pte_unmap(uint32_t idx, uint32_t pages)
{
    for (uint32_t i = 0; i < pages; i++) pte_set(idx + i, (uint64_t)(uintptr_t)h.dummy);
}

/* the VM's TLB flushed after the table changed: 0, or -1 (no answer, or the VM said it failed) */
static int tlb_flush(void)
{
    hdp_flush();
    wr(RH_VM_CONTEXT0_REQ, 1);
    uint64_t t0 = clock_us();
    for (;;) {
        uint32_t r = (rd(RH_VM_CONTEXT0_REQ) >> 4) & 0xF;
        if (r == 2) return -1;
        if (r) return 0;
        if (clock_us() - t0 > 10000) {                   /* Linux goes on after its wait as well: the checks decide */
            static int said;
            if (!said++) ri("gart: the VM did not answer a TLB flush within 10 ms (%08x); going on", rd(RH_VM_CONTEXT0_REQ));
            return 0;
        }
        __asm__ volatile ("pause");
    }
}

static uint64_t gtt_mc(uint32_t idx) { return h.gtt_start + ((uint64_t)idx << 12); }

static void gart_off(void)
{
    if (!h.gart_on) return;
    /* the L1 TLBs first (everything physical again, as before), then the context and the L2, the system aperture last */
    for (int i = 9; i < 16; i++) wr(rh_vm_regs[i], h.saved_vm[i]);
    for (int i = 0; i < 9; i++) wr(rh_vm_regs[i], h.saved_vm[i]);
    for (int i = 16; i < RH_NVM; i++) wr(rh_vm_regs[i], h.saved_vm[i]);
    (void)tlb_flush();
    h.gart_on = 0;
}

static int gart_start(void)
{
    if (rh_fail_here("gart")) return -1;
    uint32_t lo = rd(RH_MC_VM_SYS_LOW), hi = rd(RH_MC_VM_SYS_HIGH), bot = rd(RH_MC_VM_AGP_BOT), top = rd(RH_MC_VM_AGP_TOP);
    h.gtt_start = (h.fb_end + 1 + 0xFFFFFFull) & ~0xFFFFFFull;
    uint64_t gtt_end = h.gtt_start + (uint64_t)RH_PT_N * 4096 - 1;
    uint64_t sys_lo = (uint64_t)lo << 12, sys_hi = ((uint64_t)hi << 12) | 0xFFF;
    int tlb_was_on = (rd(RH_MC_VM_MD_L1_TLB0) | rd(RH_MC_VM_MB_L1_TLB0)) & L1_ENABLE;
    /* VRAM must be inside the system aperture (its accesses stay physical when the L1 TLBs go on) and the GTT outside it.
     * With the TLBs off the aperture does nothing yet: then it is set to VRAM's range, as Linux's evergreen_mc_program does */
    int set_sys = 0;
    if (sys_lo > h.fb_start || sys_hi < h.fb_end || (h.gtt_start <= sys_hi && sys_lo <= gtt_end)) {
        if (tlb_was_on) {
            ri("gart: off: the system aperture %llx-%llx is not VRAM's %llx-%llx, and the VM's TLBs are on already",
               (unsigned long long)sys_lo, (unsigned long long)sys_hi, (unsigned long long)h.fb_start, (unsigned long long)h.fb_end);
            return -1;
        }
        set_sys = 1;
    }
    if (bot <= top && ((uint64_t)top << 22) >= h.gtt_start && ((uint64_t)bot << 22) <= gtt_end) {
        ri("gart: off: an AGP aperture %08x-%08x is set where the GTT would go", bot, top);
        return -1;
    }
    if (gtt_end >> 40) { ri("gart: off: no room for the GTT below 1 TiB of MC addresses"); return -1; }
    if (rd(RH_VM_CONTEXT0_CNTL) & CTX_ENABLE) { ri("gart: off: VM context 0 is on already (%08x)", rd(RH_VM_CONTEXT0_CNTL)); return -1; }
    if ((uint64_t)vga_w * (uint64_t)vga_h * 4 > (uint64_t)(RH_GTT_TESTW - RH_GTT_SCENE) * 4096) { ri("gart: off: the scene is larger than 8 MiB"); return -1; }
    h.test_raw = kmalloc(4 * 4096 + 4095);
    h.dummy_raw = kmalloc(2 * 4096);
    if (!h.test_raw || !h.dummy_raw) { ri("gart: off: no memory for its pages"); kmfree(h.test_raw); kmfree(h.dummy_raw); h.test_raw = h.dummy_raw = 0; return -1; }
    uint32_t *t = (uint32_t *)(((uintptr_t)h.test_raw + 4095) & ~(uintptr_t)4095);
    h.testw = t; h.guard = t + 1024; h.testr = t + 2048;
    h.dummy = (uint32_t *)(((uintptr_t)h.dummy_raw + 4095) & ~(uintptr_t)4095);
    memset(h.dummy, 0, 4096);
    for (int i = 0; i < 1024; i++) { h.testw[i] = 0x11111111u; h.guard[i] = 0x6A6A0000u + (uint32_t)i; h.testr[i] = 0x22222222u; }
    clflush_range(t, 3 * 4096);
    for (int i = 0; i < 1024; i++) h.testr[i] = 0xA5000000u + (uint32_t)i;      /* new in the CPU's caches, old in memory */
    /* the table: every entry the dummy page, then the scene and the test pages */
    pte_unmap(0, RH_PT_N);
    pte_map(RH_GTT_SCENE, vga_backbuf(), (uint32_t)vga_w * (uint32_t)vga_h * 4);
    pte_map(RH_GTT_TESTW, h.testw, 4096);
    pte_map(RH_GTT_GUARD, h.guard, 4096);
    pte_map(RH_GTT_TESTR, h.testr, 4096);
    for (int i = 0; i < RH_NVM; i++) h.saved_vm[i] = rd(rh_vm_regs[i]);
    uint32_t l1 = L1_ENABLE | L1_FRAGMENT | L1_SYS_NOT_IN_SYS | L1_TLB_SIZE(5) | L1_QUEUE_SIZE(5);
    hdp_flush();
    if (set_sys) {
        wr(RH_MC_VM_SYS_LOW, (uint32_t)(h.fb_start >> 12));
        wr(RH_MC_VM_SYS_HIGH, (uint32_t)(h.fb_end >> 12));
        wr(RH_MC_VM_SYS_DEFAULT, (uint32_t)((h.misc_mc + RH_TESTB_OFF) >> 12));
    }
    wr(RH_VM_L2_CNTL, L2_ENABLE | L2_FRAGMENT | L2_PTE_LRU_UPDATE | L2_QUEUE_SIZE(7));
    wr(RH_VM_L2_CNTL2, 0);
    wr(RH_VM_L2_CNTL3, L2_BANK_SELECT(0) | L2_CACHE_UPDATE_MODE(2));
    for (int i = 0; i < 3; i++) wr(RH_MC_VM_MD_L1_TLB0 + 4u * (uint32_t)i, l1);
    for (int i = 0; i < 4; i++) wr(RH_MC_VM_MB_L1_TLB0 + 4u * (uint32_t)i, l1);
    wr(RH_VM_CONTEXT0_PT_START, (uint32_t)(h.gtt_start >> 12));
    wr(RH_VM_CONTEXT0_PT_END, (uint32_t)(gtt_end >> 12));
    wr(RH_VM_CONTEXT0_PT_BASE, (uint32_t)((h.misc_mc + RH_PT_OFF) >> 12));
    wr(RH_VM_CONTEXT0_CNTL, CTX_ENABLE | CTX_DEPTH(0) | CTX_FAULT_DEFAULT);
    wr(RH_VM_CONTEXT0_FAULT_DEFAULT, (uint32_t)((uint64_t)(uintptr_t)h.dummy >> 12));
    wr(RH_VM_CONTEXT1_CNTL, 0);
    h.gart_on = 1;
    if (set_sys) {
        ri("gart: the system aperture %llx-%llx set to VRAM's %llx-%llx (the TLBs were off)", (unsigned long long)sys_lo,
           (unsigned long long)sys_hi, (unsigned long long)h.fb_start, (unsigned long long)h.fb_end);
    }
    const char *why = 0;
    if (tlb_flush()) why = "the VM did not take the table (no answer to the TLB flush)";
    /* the engine reads a RAM page whose lines the CPU holds newer than memory */
    volatile uint32_t *a = (volatile uint32_t *)(h.misc + RH_TESTA_OFF);
    if (!why) {
        for (int i = 0; i < 1024; i++) a[i] = 0;
        hdp_flush();
        put_copy(h.misc_mc + RH_TESTA_OFF, gtt_mc(RH_GTT_TESTR), 1024);
        ring_fence();
        ring_kick();
        if (ring_wait()) why = "the engine's read through the GART did not finish";
        else {
            int newv = 0, oldv = 0;
            for (int i = 0; i < 1024; i++) { newv += a[i] == 0xA5000000u + (uint32_t)i; oldv += a[i] == 0x22222222u; }
            if (newv != 1024) {
                ri("gart: the read check: %d of 1024 words new, %d old (first %08x)", newv, oldv, a[0]);
                why = oldv + newv == 1024 ? "the engine's reads do not see the CPU's caches" : "the engine read something else through the GART";
            }
        }
    }
    /* the engine writes one RAM page, and not the page beside it; the CPU holds that page's old lines in its caches first, so a
     * write that does not snoop shows up as old words */
    if (!why) {
        volatile uint32_t sink = 0;
        for (int i = 0; i < 1024; i++) sink += ((volatile uint32_t *)h.testw)[i] + ((volatile uint32_t *)h.guard)[i];
        (void)sink;
        for (int i = 0; i < 1024; i++) a[i] = 0xC3000000u + (uint32_t)i;
        hdp_flush();
        put_copy(gtt_mc(RH_GTT_TESTW), h.misc_mc + RH_TESTA_OFF, 1024);
        ring_fence();
        ring_kick();
        if (ring_wait()) why = "the engine's write through the GART did not finish";
        else {
            int newv = 0, gbad = 0;
            for (int i = 0; i < 1024; i++) newv += ((volatile uint32_t *)h.testw)[i] == 0xC3000000u + (uint32_t)i;
            for (int i = 0; i < 1024; i++) gbad += ((volatile uint32_t *)h.guard)[i] != 0x6A6A0000u + (uint32_t)i;
            if (newv != 1024 || gbad) {
                int oldv = 0;
                for (int i = 0; i < 1024; i++) oldv += ((volatile uint32_t *)h.testw)[i] == 0x11111111u;
                ri("gart: the write check: %d of 1024 words new, %d old, %d words of the guard page changed", newv, oldv, gbad);
                why = gbad ? "the engine wrote beside its page" : oldv + newv == 1024 ? "the CPU's caches do not see what the engine writes"
                                                                                   : "the engine wrote something else through the GART";
            }
        }
    }
    if (!why && rh_fail_here("gartcheck")) why = "deliberate failure";
    if (why) {
        ri("gart failed: %s; the VM is as the firmware left it", why);
        if (h.dma_on) dma_halt();                       /* nothing else would use it */
        gart_off();
        return -1;
    }
    ri("gart: on: GTT at MC %llx (64 MiB, the table in VRAM at MC %llx); the engine reads the CPU's newest lines and writes only its own page",
       (unsigned long long)h.gtt_start, (unsigned long long)(h.misc_mc + RH_PT_OFF));
    return 0;
}

/* ------------------------------------------------------------ the ring shared by the present and gfxaccel */
/* the work before is done: 0, or -1 (the engine failed: everything is off from now on) */
static void rh_all_off(const char *why);
static int rh_idle(void)
{
    if (!h.pending) return 0;
    h.pending = 0;
    uint64_t t0 = clock_us();
    int r = ring_wait();
    uint64_t dt = clock_us() - t0;
    h.wait_us += dt;
    if (dt > 20) h.waits++;
    if (r) {
        h.fails++;
        dma_report("the engine did not finish within 100 ms");
        rh_all_off("the DMA engine stopped");
        return -1;
    }
    return 0;
}

/* one rectangle between two surfaces in GTT memory: rows of w pixels, one packet when both are contiguous */
static int put_rect(uint64_t d, uint32_t dpitch, uint64_t s, uint32_t spitch, int w, int hgt)
{
    uint32_t row = (uint32_t)w * 4;
    if (row == dpitch && row == spitch && (uint64_t)w * (uint64_t)hgt <= DMA_COPY_MAX_DW) {
        if (h.batch_dw + 5 > RH_BATCH_DW) return -1;
        put_copy(d, s, (uint32_t)w * (uint32_t)hgt);
        h.batch_dw += 5;
        return 0;
    }
    if (h.batch_dw + 5u * (uint32_t)hgt > RH_BATCH_DW) return -1;
    for (int j = 0; j < hgt; j++) put_copy(d + (uint64_t)j * dpitch, s + (uint64_t)j * spitch, (uint32_t)w);
    h.batch_dw += 5u * (uint32_t)hgt;
    return 0;
}

/* ------------------------------------------------------------ stage 4: the present driver */
static void rh_repair(void)
{
    const uint32_t *s = vga_backbuf();
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    for (int y = 0; y < vga_h; y++) memcpy(fb + (size_t)y * (size_t)pitch, s + (size_t)y * (size_t)vga_w, (size_t)vga_w * 4);
}

static uint64_t rh_t0;
static int rh_failp;
static uint32_t *pr_begin(void)
{
    if (!h.present_on) return 0;
    if (rh_failp) { rh_failp = 0; rh_all_off("deliberate failure (radeonhd.fail=present)"); return 0; }
    if (rh_idle() < 0 || !h.present_on) return 0;
    rh_t0 = clock_us();
    h.batch_dw = 0;
    return vga_fb();
}

static int pr_copy(uint32_t *b, int x, int y, int w, int hh)
{
    if (!h.present_on || b != vga_fb()) return -1;
    uint64_t fbmc = h.bar0_mc + (h.lfb - h.bar0);
    uint32_t fpitch = (uint32_t)vga_fb_pitch() * 4, spitch = (uint32_t)vga_w * 4;
    uint64_t d = fbmc + (uint64_t)y * fpitch + (uint64_t)x * 4, s = gtt_mc(RH_GTT_SCENE) + (uint64_t)y * spitch + (uint64_t)x * 4;
    if (put_rect(d, fpitch, s, spitch, w, hh)) return -1;
    h.rects++;
    return 0;
}

static void pr_end(uint32_t *b)
{
    (void)b;
    h.frames++;
    if (!h.batch_dw) { h.queue_us += clock_us() - rh_t0; return; }
    ring_fence();
    ring_kick();
    h.pending = 1;
    h.batch_dw = 0;
    h.queue_us += clock_us() - rh_t0;
}

static int pr_cursor(const uint32_t *argb, int w, int hh, int hx, int hy, int x, int y)
{
    (void)argb; (void)w; (void)hh; (void)hx; (void)hy; (void)x; (void)y;
    return -1;                                   /* no cursor plane: the core draws the pointer as before */
}

static const struct vga_driver rh_drv = { "radeonhd-dma", pr_begin, pr_end, pr_cursor, pr_copy };

/* ------------------------------------------------------------ stage 5: gfxaccel's engine */
static void *rx_pool;
static uint32_t rx_pool_bytes;

static int rx_map(void *pool, uint32_t bytes)
{
    if (!h.gart_on || !h.dma_on || bytes > RH_POOL_MAX || ((uintptr_t)pool & 4095)) return -1;
    if (rh_idle() < 0) return -1;
    pte_map(RH_GTT_POOL, pool, bytes);
    if (tlb_flush()) { pte_unmap(RH_GTT_POOL, (bytes + 4095) >> 12); (void)tlb_flush(); ri("accel: the pool's table entries were not taken"); return -1; }
    rx_pool = pool;
    rx_pool_bytes = bytes;
    h.pool_on = 1;
    h.pool_pages = (bytes + 4095) >> 12;
    ri("accel: the pool (%u MiB) at MC %llx", bytes >> 20, (unsigned long long)gtt_mc(RH_GTT_POOL));
    return 0;
}

static void rx_unmap(void)
{
    if (!h.pool_on) return;
    if (h.dma_on) rh_idle();
    pte_unmap(RH_GTT_POOL, h.pool_pages);
    (void)tlb_flush();
    h.pool_on = 0;
}

static uint64_t rx_base(const struct gxa_surf *s, uint32_t *pitch)
{
    if (s->mem == GXA_SCENE) { *pitch = (uint32_t)vga_w * 4; return gtt_mc(RH_GTT_SCENE); }
    if (!h.pool_on) return 0;
    *pitch = s->pitch * 4;
    return gtt_mc(RH_GTT_POOL) + s->off;
}

/* a batch's first operation: the work before it done (the ring idle, the fill rows free again) */
static int rx_first(void)
{
    if (h.batch_dw) return 0;
    if (rh_idle() < 0) return -1;
    h.fill_used = 0;
    return 0;
}

/* a fill: one row of the colour written by the CPU into VRAM, copied by the engine into every row of the rectangle (only
 * packets the start checked: no CONSTANT_FILL, whose layout is not checked on the card) */
static int rx_fill(const struct gxa_surf *d, int x, int y, int w, int hh, uint32_t color)
{
    uint32_t dp;
    if (!h.accel_on || !h.dma_on || w <= 0 || hh <= 0 || rx_first() < 0) return -1;
    uint32_t row = (uint32_t)w * 4, slot = (row + 255) & ~255u;
    uint64_t db = rx_base(d, &dp);
    if (!db || h.fill_used + slot > RH_FILL_SIZE) return -1;
    uint32_t *src = (uint32_t *)(h.misc + RH_FILL_OFF + h.fill_used);
    for (int i = 0; i < w; i++) src[i] = color;
    if (put_rect(db + (uint64_t)y * dp + (uint64_t)x * 4, dp, h.misc_mc + RH_FILL_OFF + h.fill_used, 0, w, hh)) return -1;
    h.fill_used += slot;
    return 0;
}

static int rx_copy(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int hh)
{
    uint32_t dp, sp;
    if (!h.accel_on || !h.dma_on || rx_first() < 0) return -1;   /* the last frame's copies first: the ring idle at a batch's start */
    uint64_t db = rx_base(d, &dp), sb = rx_base(s, &sp);
    if (!db || !sb) return -1;
    return put_rect(db + (uint64_t)dy * dp + (uint64_t)dx * 4, dp, sb + (uint64_t)sy * sp + (uint64_t)sx * 4, sp, w, hh);
}

static int rx_kick(void)
{
    if (!h.batch_dw) return 0;
    if (!h.dma_on) return -1;
    ring_fence();
    ring_kick();
    h.pending = 1;
    h.batch_dw = 0;
    h.batches++;
    return 0;
}

static int rx_wait(void)
{
    return rh_idle() < 0 ? -1 : 0;
}

static const struct gxa_engine rx_engine = {
    "radeonhd-dma", GXA_CAP_FILL | GXA_CAP_COPY | GXA_CAP_ASYNC, RH_POOL_MAX, rx_map, rx_unmap, rx_fill, rx_copy, rx_kick, rx_wait
};

/* ------------------------------------------------------------ the way back */
static void rh_all_off(const char *why)
{
    int was = h.present_on;
    h.present_on = 0;
    h.pending = 0;
    if (h.accel_on) { h.accel_on = 0; gxa_unregister(&rx_engine); }
    if (h.dma_on) dma_halt();
    if (was) {
        rh_repair();
        ri("present failed: %s; the CPU copies the frames into the screen again", why);
    } else ri("engines off: %s", why);
}

/* ------------------------------------------------------------ the stages (a task: the probe returns at once) */
static void rh_stages(void *arg)
{
    (void)arg;
    task_sleep_ms(1500);
    rh_survey();
    uint64_t lfb_off = h.lfb - h.bar0, misc_mc = h.bar0_mc + lfb_off + RH_MISC_OFF;
    uint64_t scr_bytes = (uint64_t)vga_fb_pitch() * 4u * (uint64_t)vga_h;
    if (!rh_flag("dma", 1)) ri("dma: off (radeonhd.dma=0)");
    else if (!h.start_ms) ri("engines: not started (the guard); the core copies the frames as before");
    else {
        /* the misc area sits 15 MiB after the screen's start, inside the 16 MiB the core maps write-combining from the
         * screen's 2 MiB page, past the screen's end and inside the card's window and VRAM */
        if ((h.lfb & 0x1FFFFF) || scr_bytes > RH_MISC_OFF || lfb_off + RH_MISC_OFF + RH_MISC_SIZE > h.bar0_size || h.vram_mb < 64)
            ri("dma: off: no room for the ring beside the screen (screen %llx, %llu bytes, in BAR0 %llx of %llu MiB, VRAM %u MiB)",
               (unsigned long long)h.lfb, (unsigned long long)scr_bytes, (unsigned long long)h.bar0,
               (unsigned long long)(h.bar0_size >> 20), h.vram_mb);
        else if (h.bar0_mc < h.fb_start || misc_mc + RH_MISC_SIZE > h.fb_end + 1)
            ri("dma: off: BAR0 shows MC %llx, outside VRAM's %llx-%llx", (unsigned long long)h.bar0_mc,
               (unsigned long long)h.fb_start, (unsigned long long)h.fb_end);
        else {
            h.misc = (uint8_t *)(uintptr_t)(h.lfb + RH_MISC_OFF);
            h.misc_mc = misc_mc;
            if (dma_start() == 0 && rh_flag("gart", 1) && gart_start() == 0) {
                if (rh_flag("present", 1)) {
                    h.present_on = 1;
                    rh_failp = rh_fail_is("present");           /* the first frame fails: the way back */
                    vga_attach(&rh_drv, rh_self);        /* the first frame copies the whole scene */
                    ri("present: on: the desktop's frames go into the screen by the DMA engine's copies (the CPU does not wait for them)");
                }
                if (rh_flag("accel", 1) && !rh_fail_here("accel")) {
                    h.accel_on = 1;
                    if (gxa_register(&rx_engine, rh_self) < 0) { h.accel_on = 0; ri("accel: off: gfxaccel took no engine"); }
                }
            }
            if (h.dma_on && !h.present_on && !h.accel_on) {   /* checked, but nothing uses it: the card as it was */
                gart_off();
                dma_halt();
                ri("engines: checked, not used (radeonhd.present=0, radeonhd.accel=0); the ring is off again");
            } else if (!h.dma_on) ri("engines: off; the core copies the frames as before");
        }
    }
    h.stages_done = 1;
    ri("ready: %s%s%s", h.present_on ? "frames by the DMA engine" : "frames by the CPU (as before)",
       h.accel_on ? ", dv-compositor's copies by it too" : "", h.screen_crtc < 0 ? "; no display controller lit" : "");
}

/* ------------------------------------------------------------ /proc/radeonhd */
static void rh_text(struct ptext *t)
{
    ptext_printf(t, "%s", rh_info ? rh_info : "no Radeon HD driven\n");
    if (!h.pd || !h.mmio) return;
    ptext_printf(t, "--- now ---\n");
    ptext_printf(t, "present %d accel %d gart %d dma %d frames %u rects %u batches %u fails %u waited %u (%llu us), CPU per frame %u us\n",
                 h.present_on, h.accel_on, h.gart_on, h.dma_on, h.frames, h.rects, h.batches, h.fails, h.waits,
                 (unsigned long long)h.wait_us, h.frames ? (unsigned)(h.queue_us / h.frames) : 0);
    if (h.dma_on || h.fails)
        ptext_printf(t, "dma rptr %08x wptr %08x status %08x fence %u of %u\n", rd(RH_DMA_RB_RPTR), rd(RH_DMA_RB_WPTR), rd(RH_DMA_STATUS),
                     h.fence ? h.fence[0] : 0, h.seq);
}
static struct ptext_file rh_file = { "/proc/radeonhd", rh_text, 0, 0, 0 };

/* ------------------------------------------------------------ the module */
static int caicos_id(uint16_t dev)
{
    return (dev >= 0x6760 && dev <= 0x6768) || (dev >= 0x6770 && dev <= 0x6779) || dev == 0x677B;
}

static int rh_registered;
static int radeonhd_probe(struct module *self, const struct pci_dev *d)
{
    char v[8];
    (void)self;
    rh_fcmd_load();
    const char *off = rh_opt("radeonhd", v, sizeof v);
    if ((off && !strcmp(off, "off")) || rh_file_there(RH_OFF)) { ri("off (%s)", off ? "radeonhd=off" : RH_OFF); return -ENODEV; }
    if (h.pd) return -EBUSY;
    if (d->vendor != 0x1002 || d->class_code != 3 || !caicos_id(d->device)) return -ENODEV;
    uint64_t lfb = (uint64_t)(uintptr_t)vga_fb();
    if (!lfb || d->bar_io[0] || lfb < d->bar[0] || lfb >= d->bar[0] + d->bar_size[0]) {
        ri("%02x:%02x.%d %04x:%04x: the screen (%llx) is not in its window; not this machine's screen, not driving it", d->bus, d->dev, d->fn,
           d->vendor, d->device, (unsigned long long)lfb);
        return -ENODEV;
    }
    if (vga_driver()) { ri("off: the display driver %s is attached already", vga_driver()->name); return -EBUSY; }
    if (d->bar_io[2] || d->bar_size[2] < 0x20000) { ri("off: BAR2 (the registers) is not memory of 128 KiB"); return -ENODEV; }
    memset(&h, 0, sizeof h);
    h.pd = d;
    h.lfb = lfb;
    h.bar0 = d->bar[0];
    h.bar0_size = d->bar_size[0];
    ri("found %02x:%02x.%d %04x:%04x rev %02x (Caicos: Radeon HD 6450/7450/8450 class), subsystem %04x:%04x; the screen %dx%d at %llx",
       d->bus, d->dev, d->fn, d->vendor, d->device, d->revision, d->subsys_vendor, d->subsys_id, vga_w, vga_h, (unsigned long long)lfb);
    pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);
    h.mmio = (volatile uint32_t *)pci_map_bar(d, 2);
    if (!h.mmio || rd(RH_CONFIG_MEMSIZE) == 0xFFFFFFFFu) {
        ri("mmio failed: BAR2 %s; nothing is driven", h.mmio ? "reads all ones" : "not mapped");
        h.mmio = 0;
        h.pd = 0;
        return -ENODEV;
    }
    if (!rh_registered) { rh_registered = 1; ptext_add(&rh_file, rh_self); mod_poller_add(rh_self, rh_poll, 0); }
    h.start_ms = 0;
    if (rh_flag("dma", 1)) rh_guard_start();     /* sets start_ms when the engines may start */
    if (mod_task_spawn(rh_self, "radeonhd", rh_stages, 0, 0) < 0) { ri("stages failed: no task"); h.stages_done = 1; }
    return 0;
}

static void rh_remove(void)
{
    if (!h.pd) return;
    if (h.present_on || vga_driver() == &rh_drv) {
        if (h.dma_on) rh_idle();
        h.present_on = 0;
        if (vga_driver() == &rh_drv) vga_set_driver(0);
        rh_repair();
    }
    if (h.accel_on) { h.accel_on = 0; gxa_unregister(&rx_engine); }
    if (h.dma_on) { rh_idle(); dma_halt(); }
    gart_off();
    if (h.start_ms && !h.try_cleared) rh_guard_done("the add-on was stopped cleanly");
    kmfree(h.test_raw);
    kmfree(h.dummy_raw);
    h.test_raw = h.dummy_raw = 0;
    ri("removed: the core copies the frames into the screen");
    h.pd = 0;
}

static int radeonhd_init(struct module *self)
{
    rh_self = self;
    gxa_init_mod(self);
    return 0;
}

static void radeonhd_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    rh_remove();
}

static void radeonhd_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    rh_remove();
    gxa_exit();
    kmfree(rh_info);
    rh_info = 0;
    rh_info_len = 0;
}

MOD_INFO_BEGIN("radeonhd", "0.1", "Radeon HD 6000 (Caicos): survey, DMA engine copies, GART")
    .depends = "",
    .npci = 15, .pci = {
        { 0x1002, 0x6760, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6761, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6763, 0x03, MOD_ANY_CLASS, 0 },
        { 0x1002, 0x6764, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6765, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6766, 0x03, MOD_ANY_CLASS, 0 },
        { 0x1002, 0x6767, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6768, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6770, 0x03, MOD_ANY_CLASS, 0 },
        { 0x1002, 0x6771, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6772, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6778, 0x03, MOD_ANY_CLASS, 0 },
        { 0x1002, 0x6779, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x677B, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x6762, 0x03, MOD_ANY_CLASS, 0 } },
    .init = radeonhd_init, .exit = radeonhd_exit, .probe = radeonhd_probe, .remove = radeonhd_remove,
MOD_INFO_END
