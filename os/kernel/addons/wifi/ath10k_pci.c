#include <stdint.h>
#include <stddef.h>
#ifdef WLAN_HOST_TEST
#include <string.h>
#include <errno.h>
#else
#include "klib.h"             /* memcpy, strlen, errno codes: the OS's compiler has no libc headers */
#endif
#include "ath10k_hw.h"
#include "clock.h"
#include "task.h"
/* ath10k_pci.c -- the QCA9377 on the PCI bus.
 * Register access (the SoC must be awake), the cold and warm resets, the
 * copy engines (CE0..CE7 rings in DMA memory), the diagnostic window (CE7:
 * reading and writing the target's memory) and BMI, the boot ROM's message
 * interface on CE0/CE1.  Included by ath10k.c; everything here runs in the
 * module's boot task or its poller (cooperative: nothing here yields in the
 * middle of a ring update). */

static volatile uint8_t *a_bar;                 /* BAR0, uncached */
static int a_dead;                              /* reads return all ones: the device is gone */
/* a_chip_stop held the target's CPU and copy engines in reset.  From then on nothing
 * touches the chip until the computer restarts (a read of a target in that state can stall the
 * CPU on this laptop's PCIe:  /proc/ath10k.stopped, a core node
 * (the module may be reloaded), says so to the next copy of the module. */
static int a_stopped_hard;
#define A_STOPPED_NODE "/proc/ath10k.stopped"
static int a_was_stopped(void)
{
    struct vfs_stat st;
    if (!a_stopped_hard && !vfs_stat(A_STOPPED_NODE, &st)) a_stopped_hard = 1;
    return a_stopped_hard;
}

static inline uint32_t a_rd(uint32_t off) { return *(volatile uint32_t *)(a_bar + off); }
static inline void a_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(a_bar + off) = v; }
static inline uint32_t a_soc_rd(uint32_t off) { return a_rd(A_RTC_SOC_BASE + off); }
static inline void a_soc_wr(uint32_t off, uint32_t v) { a_wr(A_RTC_SOC_BASE + off, v); }
static inline uint32_t a_pcie_rd(uint32_t off) { return a_rd(A_PCIE_LOCAL_BASE + off); }
static inline void a_pcie_wr(uint32_t off, uint32_t v) { a_wr(A_PCIE_LOCAL_BASE + off, v); }
static inline uint32_t a_core_rd(uint32_t off) { return a_rd(A_SOC_CORE_BASE + off); }
static inline void a_core_wr(uint32_t off, uint32_t v) { a_wr(A_SOC_CORE_BASE + off, v); }
#define a_barrier() __asm__ volatile("" ::: "memory")

static inline uint32_t a_phys(const void *p) { return (uint32_t)(uintptr_t)p; }

/* Long busy waits give the rest of the system a turn every 10 ms. */
static void a_relax(uint64_t *last_yield_us)
{
    uint64_t now = clock_us();
    if (now - *last_yield_us > 10000) {
        if (!task_in_main()) task_yield();
        *last_yield_us = clock_us();
    }
}

/* Keep the SoC awake (we never let it sleep while the driver runs). */
static int a_wake(void)
{
    a_pcie_wr(A_PCIE_SOC_WAKE, 1);
    uint64_t t0 = clock_us();
    uint32_t d = 5;
    for (;;) {
        uint32_t v = a_pcie_rd(A_RTC_STATE);
        if (v == 0xffffffffu) { a_dead = 1; return -ENODEV; }
        if ((v & 7) == 3) return 0;
        if (clock_us() - t0 > 30000) return -ETIMEDOUT;
        delay_us(d);
        if (d < 50) d += 5;
    }
}

static void a_irq_off(void)
{
    a_core_wr(A_PCIE_INTR_ENABLE, 0);
    a_core_wr(A_PCIE_INTR_CLR, A_PCIE_INTR_FW | A_PCIE_INTR_CE_ALL);
    (void)a_core_rd(A_PCIE_INTR_ENABLE);
}

/* the registers that say where the target is (logged around each reset step) */
static void a_reg_log(const char *what)
{
    klog(KLOG_INFO, "ath10k: %s: fw indicator %08x, reset control %08x, rtc %08x, core ctrl %08x, intr %08x", what,
         a_rd(A_FW_INDICATOR), a_soc_rd(A_SOC_RESET_CONTROL), a_pcie_rd(A_RTC_STATE), a_core_rd(A_CORE_CTRL),
         a_core_rd(A_PCIE_INTR_ENABLE));
}

/* Linux's ath10k_pci_wait_for_target_init: FW_INDICATOR until INITIALIZED (or the crash bit), 3 s.
 * We poll with INTx off in the command register, so like Linux's legacy-interrupt mode we keep
 * re-writing PCIE_INTR_ENABLE while waiting (its fix for the target missing the first write; no
 * interrupt can reach us), then disable and clear it and mask the firmware's MSI bit. */
static int a_wait_init(void)
{
    uint64_t t0 = clock_ms();
    uint32_t v = 0;
    while (clock_ms() - t0 < 3000 && !a_give_up) {
        a_wake();
        v = a_rd(A_FW_INDICATOR);
        if (v != 0xffffffffu && (v & (A_FW_IND_EVENT_PENDING | A_FW_IND_INITIALIZED))) break;
        a_core_wr(A_PCIE_INTR_ENABLE, A_PCIE_INTR_FW | A_PCIE_INTR_CE_ALL);
        (void)a_core_rd(A_PCIE_INTR_ENABLE);    /* flush the posted write */
        task_sleep_ms(10);
    }
    a_irq_off();
    a_core_wr(A_CORE_CTRL, a_core_rd(A_CORE_CTRL) & ~A_CORE_CTRL_PCIE_REG31);
    klog(KLOG_INFO, "ath10k: target init wait: indicator %08x after %u ms", v, (unsigned)(clock_ms() - t0));
    if (v == 0xffffffffu) { a_dead = 1; return -ENODEV; }
    if (v & A_FW_IND_EVENT_PENDING) return -EPROTO;     /* the target crashed while starting */
    if (!(v & A_FW_IND_INITIALIZED)) return -ETIMEDOUT;
    return 0;
}

static void a_cold_reset(void)
{
    uint32_t v = a_pcie_rd(A_SOC_GLOBAL_RESET);
    a_pcie_wr(A_SOC_GLOBAL_RESET, v | 1);
    task_sleep_ms(20);
    a_pcie_wr(A_SOC_GLOBAL_RESET, v & ~1u);
    task_sleep_ms(20);
    a_wake();
}

/* ---------------------------------------------------------- copy engines */
struct a_ring {
    volatile struct ce_desc *d;
    uint32_t n, mask;
    uint32_t sw, wr;                            /* sw: next to complete; wr: next to fill */
    uint8_t *buf;                               /* n buffers of bsz bytes, one per slot */
    uint32_t bsz;
};
struct a_ce {
    uint32_t base;
    struct a_ring src, dst;
    uint32_t dmax;
};
static struct a_ce a_ces[CE_COUNT];

/* host side of each pipe: source entries, destination entries, buffer size */
static const struct { uint16_t src, dst, sz; } a_host_ce[CE_COUNT] = {
    { 16, 0, 256 },                             /* CE0 host->target HTC control, BMI */
    { 0, 64, 2048 },                            /* CE1 target->host HTC control, HTT, BMI replies */
    { 0, 64, 2048 },                            /* CE2 target->host WMI */
    { 32, 0, 2048 },                            /* CE3 host->target WMI */
    { 256, 0, 256 },                            /* CE4 host->target HTT */
    { 0, 0, 0 },                                /* CE5 not used on QCA6174/QCA9377 */
    { 0, 0, 0 },                                /* CE6 the target's own */
    { 2, 2, DIAG_TRANSFER_LIMIT },              /* CE7 the diagnostic window */
};

/* the target's side, written into its memory before BMI */
static const struct ce_pipe_config a_target_ce[7] = {
    { 0, PIPEDIR_OUT, 32, 256, 0, 0 },
    { 1, PIPEDIR_IN, 32, 2048, 0, 0 },
    { 2, PIPEDIR_IN, 64, 2048, 0, 0 },
    { 3, PIPEDIR_OUT, 32, 2048, 0, 0 },
    { 4, PIPEDIR_OUT, 256, 256, 0, 0 },
    { 5, PIPEDIR_OUT, 32, 2048, 0, 0 },         /* QCA6174 family: CE5 turned around */
    { 6, PIPEDIR_INOUT, 32, 4096, 0, 0 },
};
static const struct ce_svc_pipe a_svc_map[17] = {
    { SVC_WMI_DATA_VO, PIPEDIR_OUT, 3 }, { SVC_WMI_DATA_VO, PIPEDIR_IN, 2 },
    { SVC_WMI_DATA_BK, PIPEDIR_OUT, 3 }, { SVC_WMI_DATA_BK, PIPEDIR_IN, 2 },
    { SVC_WMI_DATA_BE, PIPEDIR_OUT, 3 }, { SVC_WMI_DATA_BE, PIPEDIR_IN, 2 },
    { SVC_WMI_DATA_VI, PIPEDIR_OUT, 3 }, { SVC_WMI_DATA_VI, PIPEDIR_IN, 2 },
    { SVC_WMI_CONTROL, PIPEDIR_OUT, 3 }, { SVC_WMI_CONTROL, PIPEDIR_IN, 2 },
    { SVC_RSVD_CTRL, PIPEDIR_OUT, 0 },   { SVC_RSVD_CTRL, PIPEDIR_IN, 1 },
    { SVC_TEST_RAW, PIPEDIR_OUT, 0 },    { SVC_TEST_RAW, PIPEDIR_IN, 1 },
    { SVC_HTT_DATA, PIPEDIR_OUT, 4 },    { SVC_HTT_DATA, PIPEDIR_IN, 1 },   /* QCA6174 family: HTT in on CE1 */
    { 0, 0, 0 },
};

static int a_ring_alloc(struct a_ring *r, uint32_t n, uint32_t bsz)
{
    r->n = n;
    r->mask = n - 1;
    r->bsz = bsz;
    if (!r->d) {
        r->d = mod_dma_alloc(a_self, n * sizeof(struct ce_desc), 4096);
        r->buf = mod_dma_alloc(a_self, (size_t)n * bsz, 4096);
        if (!r->d || !r->buf) return -ENOMEM;
    }
    return 0;
}

static int a_ce_alloc(void)
{
    for (int i = 0; i < CE_COUNT; i++) {
        struct a_ce *c = &a_ces[i];
        c->base = A_CE0_BASE + 0x400u * (uint32_t)i;
        c->dmax = a_host_ce[i].sz;
        if (a_host_ce[i].src && a_ring_alloc(&c->src, a_host_ce[i].src, a_host_ce[i].sz)) return -ENOMEM;
        if (a_host_ce[i].dst && a_ring_alloc(&c->dst, a_host_ce[i].dst, a_host_ce[i].sz)) return -ENOMEM;
    }
    return 0;
}

/* program every pipe's rings (after each reset, as the warm reset needs) */
static void a_ce_init(void)
{
    for (int i = 0; i < CE_COUNT; i++) {
        struct a_ce *c = &a_ces[i];
        uint32_t b = c->base;
        if (c->src.n) {
            struct a_ring *r = &c->src;
            memset((void *)r->d, 0, r->n * sizeof(struct ce_desc));
            r->sw = a_rd(b + CE_CURRENT_SRRI) & r->mask;
            r->wr = a_rd(b + CE_SR_WR_INDEX) & r->mask;
            a_wr(b + CE_SR_BA, a_phys((const void *)r->d));
            a_wr(b + CE_SR_SIZE, r->n);
            a_wr(b + CE_CTRL1, (a_rd(b + CE_CTRL1) & ~0xffffu & ~(1u << 16)) | (c->dmax & 0xffff));
            a_wr(b + CE_SRC_WATERMARK, r->n & 0xffff);
        }
        if (c->dst.n) {
            struct a_ring *r = &c->dst;
            memset((void *)r->d, 0, r->n * sizeof(struct ce_desc));
            r->sw = a_rd(b + CE_CURRENT_DRRI) & r->mask;
            r->wr = a_rd(b + CE_DST_WR_INDEX) & r->mask;
            a_wr(b + CE_DR_BA, a_phys((const void *)r->d));
            a_wr(b + CE_DR_SIZE, r->n);
            a_wr(b + CE_CTRL1, a_rd(b + CE_CTRL1) & ~(1u << 17));
            a_wr(b + CE_DST_WATERMARK, r->n & 0xffff);
        }
        /* we poll: no copy-complete, watermark or error interrupts */
        a_wr(b + CE_HOST_IE, a_rd(b + CE_HOST_IE) & ~(CE_IE_COPY_COMPLETE | CE_IE_WATERMARKS));
        a_wr(b + CE_MISC_IE, a_rd(b + CE_MISC_IE) & ~CE_MISC_ERRORS);
    }
}

/* queue one buffer (already in DMA memory at phys) on a source ring */
static int a_ce_send_phys(int ce, uint32_t phys, uint32_t len, uint32_t tid, uint16_t extra_flags)
{
    struct a_ce *c = &a_ces[ce];
    struct a_ring *r = &c->src;
    if (((r->wr + 1) & r->mask) == r->sw) return -EAGAIN;
    volatile struct ce_desc *d = &r->d[r->wr];
    d->addr = phys;
    d->nbytes = (uint16_t)len;
    d->flags = (uint16_t)(((tid << CE_DESC_META_SHIFT) & CE_DESC_META_MASK) | extra_flags);
    a_barrier();
    r->wr = (r->wr + 1) & r->mask;
    a_wr(c->base + CE_SR_WR_INDEX, r->wr);
    return 0;
}

/* the next free slot's buffer on a source ring (0 if full) */
static uint8_t *a_ce_slot(int ce)
{
    struct a_ring *r = &a_ces[ce].src;
    if (((r->wr + 1) & r->mask) == r->sw) return 0;
    return r->buf + (size_t)r->wr * r->bsz;
}

/* send len bytes that the caller wrote into a_ce_slot(ce) */
static int a_ce_send_slot(int ce, uint32_t len, uint32_t tid)
{
    struct a_ring *r = &a_ces[ce].src;
    return a_ce_send_phys(ce, a_phys(r->buf + (size_t)r->wr * r->bsz), len, tid, 0);
}

/* completed sends: advance sw to the engine's read index; returns how many */
static int a_ce_reap(int ce)
{
    struct a_ce *c = &a_ces[ce];
    struct a_ring *r = &c->src;
    if (!r->n || r->sw == r->wr) return 0;
    uint32_t hw = a_rd(c->base + CE_CURRENT_SRRI);
    if (hw == 0xffffffffu) { a_dead = 1; return 0; }
    hw &= r->mask;
    int k = 0;
    while (r->sw != hw && r->sw != r->wr) { r->sw = (r->sw + 1) & r->mask; k++; }
    return k;
}

/* give the engine one destination buffer at phys */
static int a_ce_post_phys(int ce, uint32_t phys)
{
    struct a_ce *c = &a_ces[ce];
    struct a_ring *r = &c->dst;
    if (((r->wr + 1) & r->mask) == r->sw) return -EAGAIN;
    volatile struct ce_desc *d = &r->d[r->wr];
    d->addr = phys;
    d->nbytes = 0;
    d->flags = 0;
    a_barrier();
    r->wr = (r->wr + 1) & r->mask;
    a_wr(c->base + CE_DST_WR_INDEX, r->wr);
    return 0;
}

/* fill every free destination slot with its own buffer */
static void a_ce_post_all(int ce)
{
    struct a_ring *r = &a_ces[ce].dst;
    while (r->n && ((r->wr + 1) & r->mask) != r->sw)
        if (a_ce_post_phys(ce, a_phys(r->buf + (size_t)r->wr * r->bsz))) break;
}

/* the next received buffer: its data and length, or 0 */
static uint8_t *a_ce_recv(int ce, uint32_t *len, uint32_t *flags)
{
    struct a_ring *r = &a_ces[ce].dst;
    if (!r->n || r->sw == r->wr) return 0;
    volatile struct ce_desc *d = &r->d[r->sw];
    uint32_t nb = d->nbytes;
    if (!nb) return 0;
    a_barrier();
    *len = nb;
    if (flags) *flags = d->flags;
    d->nbytes = 0;
    uint8_t *p = (uint8_t *)(uintptr_t)d->addr;
    r->sw = (r->sw + 1) & r->mask;
    return p;
}

/* ------------------------------------------------- the diagnostic window */
static uint8_t *a_diag_buf;                     /* DIAG_TRANSFER_LIMIT bytes of DMA memory */

static uint32_t a_targ_to_ce(uint32_t addr)
{
    uint32_t v = (a_core_rd(A_CORE_CTRL) & 0x7ffu) << 21;
    return v | (addr >= 0x100000u ? 0x100000u : 0) | (addr & 0xfffffu);
}

static int a_diag_wait(int ce_dst_done_needed)
{
    struct a_ce *c = &a_ces[7];
    uint64_t t0 = clock_us();
    for (;;) {
        a_ce_reap(7);
        int sent = c->src.sw == c->src.wr;
        int got = 1;
        if (ce_dst_done_needed) got = c->dst.sw != c->dst.wr && c->dst.d[c->dst.sw].nbytes != 0;
        if (sent && got) return 0;
        if (a_dead || clock_us() - t0 > 20000) return -EBUSY;
        delay_us(10);
    }
}

static int a_diag_read(uint32_t addr, void *out, uint32_t n)
{
    uint8_t *o = out;
    uint32_t ce_addr = a_targ_to_ce(addr);
    while (n) {
        uint32_t k = n > DIAG_TRANSFER_LIMIT ? DIAG_TRANSFER_LIMIT : n;
        if (a_ce_post_phys(7, a_phys(a_diag_buf))) return -EBUSY;
        if (a_ce_send_phys(7, ce_addr, k, 0, 0)) return -EBUSY;
        int rc = a_diag_wait(1);
        if (rc) return rc;
        uint32_t got = 0;
        a_ce_recv(7, &got, 0);
        if (got != k) return -EIO;
        memcpy(o, a_diag_buf, k);
        o += k; ce_addr += k; n -= k;
    }
    return 0;
}

static int a_diag_write(uint32_t addr, const void *in, uint32_t n)
{
    const uint8_t *s = in;
    uint32_t ce_addr = a_targ_to_ce(addr);
    while (n) {
        uint32_t k = n > DIAG_TRANSFER_LIMIT ? DIAG_TRANSFER_LIMIT : n;
        memcpy(a_diag_buf, s, k);
        if (a_ce_post_phys(7, ce_addr)) return -EBUSY;
        if (a_ce_send_phys(7, a_phys(a_diag_buf), k, 0, 0)) return -EBUSY;
        int rc = a_diag_wait(1);
        if (rc) return rc;
        uint32_t got = 0;
        a_ce_recv(7, &got, 0);
        if (got != k) return -EIO;
        s += k; ce_addr += k; n -= k;
    }
    return 0;
}

static int a_diag_rd32(uint32_t addr, uint32_t *v) { return a_diag_read(addr, v, 4); }
static int a_diag_wr32(uint32_t addr, uint32_t v) { return a_diag_write(addr, &v, 4); }

/* tell the target where our pipes and services are (before BMI) */
static int a_init_config(void)
{
    uint32_t ps = 0, pipe_cfg = 0, svc = 0, flags = 0, ealloc = 0, flag2 = 0;
    int rc;
    const char *what = "";
    uint32_t at = 0;
#define A_CFG(w, a, call) do { what = (w); at = (a); if ((rc = (call))) goto bad; } while (0)
    A_CFG("read interconnect state", HI_BASE + HI_INTERCONNECT_STATE, a_diag_rd32(HI_BASE + HI_INTERCONNECT_STATE, &ps));
    klog(KLOG_INFO, "ath10k: pcie state at %08x (ce address %08x)", ps, a_targ_to_ce(HI_BASE + HI_INTERCONNECT_STATE));
    if (!ps) { rc = -EIO; goto bad; }
    A_CFG("read pipe config address", ps + PCIE_STATE_PIPE_CFG, a_diag_rd32(ps + PCIE_STATE_PIPE_CFG, &pipe_cfg));
    if (!pipe_cfg) { rc = -EIO; goto bad; }
    A_CFG("write pipe config", pipe_cfg, a_diag_write(pipe_cfg, a_target_ce, sizeof a_target_ce));
    A_CFG("read service map address", ps + PCIE_STATE_SVC_MAP, a_diag_rd32(ps + PCIE_STATE_SVC_MAP, &svc));
    if (!svc) { rc = -EIO; goto bad; }
    A_CFG("write service map", svc, a_diag_write(svc, a_svc_map, sizeof a_svc_map));
    A_CFG("read config flags", ps + PCIE_STATE_CONFIG_FLAGS, a_diag_rd32(ps + PCIE_STATE_CONFIG_FLAGS, &flags));
    A_CFG("write config flags", ps + PCIE_STATE_CONFIG_FLAGS,
          a_diag_wr32(ps + PCIE_STATE_CONFIG_FLAGS, flags & ~PCIE_CONFIG_FLAG_ENABLE_L1));
    A_CFG("read early alloc", HI_BASE + HI_EARLY_ALLOC, a_diag_rd32(HI_BASE + HI_EARLY_ALLOC, &ealloc));
    ealloc |= (HI_EARLY_ALLOC_MAGIC << 16) & 0xffff0000u;
    ealloc |= QCA9377_IRAM_BANKS & 0xfu;
    A_CFG("write early alloc", HI_BASE + HI_EARLY_ALLOC, a_diag_wr32(HI_BASE + HI_EARLY_ALLOC, ealloc));
    A_CFG("read option flag2", HI_BASE + HI_OPTION_FLAG2, a_diag_rd32(HI_BASE + HI_OPTION_FLAG2, &flag2));
    A_CFG("write option flag2", HI_BASE + HI_OPTION_FLAG2,
          a_diag_wr32(HI_BASE + HI_OPTION_FLAG2, flag2 | HI_OPTION_EARLY_CFG_DONE));
#undef A_CFG
    klog(KLOG_INFO, "ath10k: pipe config written (pipes at %08x, services at %08x, flags %08x)", pipe_cfg, svc, flags);
    return 0;
bad:
    klog(KLOG_ERR, "ath10k: pipe config: %s at %08x (value read %08x/%08x/%08x): %s", what, at, ps, pipe_cfg, svc,
         kstrerror(rc));
    return rc;
}

/* Linux's ath10k_pci_warm_reset_cpu: the bit is a pulse (Linux never clears it) */
static void a_warm_reset_cpu(void)
{
    a_wr(A_FW_INDICATOR, 0);
    a_soc_wr(A_SOC_RESET_CONTROL, a_soc_rd(A_SOC_RESET_CONTROL) | A_SOC_RST_CPU_WARM);
}

/* Linux's ath10k_pci_warm_reset, step for step (QCA6174 family values from hw.c's qca6174_regs:
 * SOC_RESET_CONTROL at RTC_SOC 0x800 + 0, CPU_WARM 0x40, CE 0x1, SI0 mask 0 so its step is a no-op
 * on this chip; LF timer 0x50 bit 2).  The first target-init wait's result is ignored, as in Linux. */
static int a_warm_reset(void)
{
    a_irq_off();
    a_reg_log("warm reset: before");
    a_warm_reset_cpu();
    a_ce_init();
    (void)a_wait_init();
    a_reg_log("warm reset: after the first CPU reset");
    uint32_t v = a_soc_rd(A_SOC_LF_TIMER_CONTROL0);  /* clear the LF timer */
    a_soc_wr(A_SOC_LF_TIMER_CONTROL0, v & ~A_SOC_LF_TIMER_ENABLE);
    v = a_soc_rd(A_SOC_RESET_CONTROL);          /* reset the copy engines */
    a_soc_wr(A_SOC_RESET_CONTROL, v | A_SOC_RST_CE);
    task_sleep_ms(10);
    a_soc_wr(A_SOC_RESET_CONTROL, v & ~A_SOC_RST_CE);
    a_warm_reset_cpu();                         /* and the CPU again */
    a_ce_init();
    int rc = a_wait_init();
    a_reg_log("warm reset: done");
    return rc;
}

/* Linux resets this chip cold (SOC_GLOBAL_RESET), waits, then warm.  We never reset it cold: on
 * this laptop that froze the machine, so only the warm part runs.  But first look: a target
 * that nothing has touched since power-on has its boot ROM up and waiting for BMI (FW_INDICATOR
 * initialised, nothing held in reset), and then it needs no reset at all.  a_reset_skipped tells
 * a_boot to fall back to the warm reset if BMI does not answer. */
static int a_reset_skipped;
static int a_chip_reset(void)
{
    (void)a_cold_reset;
    a_reset_skipped = 0;
    int rc = a_wake();
    klog(KLOG_INFO, "ath10k: soc wake: %d, rtc %08x", rc, a_pcie_rd(A_RTC_STATE));
    if (rc) { klog(KLOG_WARN, "ath10k: the SoC does not wake (%d): not touching it", rc); return rc; }
    a_reg_log("before reset");
    uint32_t ind = a_rd(A_FW_INDICATOR), rst = a_soc_rd(A_SOC_RESET_CONTROL);
    if (ind != 0xffffffffu && (ind & A_FW_IND_INITIALIZED) && !(ind & A_FW_IND_EVENT_PENDING) &&
        !(rst & (A_SOC_RST_CE | A_SOC_RST_CPU_WARM))) {
        klog(KLOG_INFO, "ath10k: the boot ROM is up and waiting: trying it without a reset");
        a_irq_off();
        a_core_wr(A_CORE_CTRL, a_core_rd(A_CORE_CTRL) & ~A_CORE_CTRL_PCIE_REG31);
        a_reset_skipped = 1;
        return 0;
    }
    rc = a_warm_reset();
    if (rc) klog(KLOG_WARN, "ath10k: warm reset: target not up (%d)", rc);
    return rc;
}

/* stop everything the chip does (unload, failure): its rings stop with the reset */
static void a_chip_stop(void)
{
    if (!a_bar || a_dead || a_was_stopped()) return;
    a_stopped_hard = 1;
    vfs_synth_node(A_STOPPED_NODE, S_IFDIR | 0500, 0, 0, 0);
    if (a_wake()) return;
    a_irq_off();
    uint32_t v = a_soc_rd(A_SOC_RESET_CONTROL);  /* copy engines and CPU held in reset: DMA stops */
    a_soc_wr(A_SOC_RESET_CONTROL, v | A_SOC_RST_CE | A_SOC_RST_CPU_WARM);
    delay_us(10000);                            /* and no register read after this */
    klog(KLOG_INFO, "ath10k: card stopped (held in reset until the computer restarts)");
}

/* -------------------------------------------------------------------- BMI */
static int a_bmi_xchg(const void *req, uint32_t rlen, void *resp, uint32_t *resplen, uint32_t timeout_ms)
{
    struct a_ce *tx = &a_ces[BMI_CE_TO_TARGET], *rx = &a_ces[BMI_CE_TO_HOST];
    uint8_t *slot = a_ce_slot(BMI_CE_TO_TARGET);
    if (!slot || rlen > tx->src.bsz) return -EBUSY;
    uint8_t *rbuf = 0;
    if (resp) {
        rbuf = rx->dst.buf + (size_t)rx->dst.wr * rx->dst.bsz;
        if (a_ce_post_phys(BMI_CE_TO_HOST, a_phys(rbuf))) return -EBUSY;
    }
    memcpy(slot, req, rlen);
    if (a_ce_send_slot(BMI_CE_TO_TARGET, rlen, 0x3fff)) return -EBUSY;   /* BMI's transfer id is all ones */
    uint64_t t0 = clock_us();
    static uint64_t ly;                         /* across calls: the firmware download (hundreds of short
                                                 * exchanges) kept CPU 0 for 2.1 s, each call's own 10 ms never ran out */
    int sent = 0, got = !resp;
    uint32_t n = 0;
    while (!sent || !got) {
        if (!sent) { a_ce_reap(BMI_CE_TO_TARGET); sent = tx->src.sw == tx->src.wr; }
        if (!got && a_ce_recv(BMI_CE_TO_HOST, &n, 0)) got = 1;
        if (sent && got) break;
        if (a_dead) return -ENODEV;
        if (a_give_up || clock_us() - t0 > (uint64_t)timeout_ms * 1000) return -ETIMEDOUT;
        delay_us(2);
        a_relax(&ly);
    }
    if (resp) {
        if (n > *resplen) n = *resplen;
        memcpy(resp, rbuf, n);
        *resplen = n;
    }
    return 0;
}

static int a_bmi_read(uint32_t addr, void *out, uint32_t n)
{
    uint8_t *o = out;
    while (n) {
        uint32_t k = n > BMI_MAX_DATA ? BMI_MAX_DATA : n;
        uint32_t cmd[3] = { BMI_READ_MEMORY, addr, k }, got = k;
        int rc = a_bmi_xchg(cmd, sizeof cmd, o, &got, 3000);
        if (rc) return rc;
        if (got != k) return -EIO;
        o += k; addr += k; n -= k;
    }
    return 0;
}

static int a_bmi_write(uint32_t addr, const void *in, uint32_t n)
{
    static uint8_t m[BMI_MAX_DATA];
    const uint8_t *s = in;
    while (n) {
        uint32_t k = n > BMI_MAX_DATA - 12 ? BMI_MAX_DATA - 12 : n;
        uint32_t kk = (k + 3) & ~3u;
        uint32_t h[3] = { BMI_WRITE_MEMORY, addr, kk };
        memcpy(m, h, 12);
        memset(m + 12, 0, kk);
        memcpy(m + 12, s, k);
        int rc = a_bmi_xchg(m, 12 + kk, 0, 0, 3000);
        if (rc) return rc;
        s += k; addr += k; n -= k;
    }
    return 0;
}

static int a_bmi_rd32(uint32_t hi_off, uint32_t *v) { return a_bmi_read(HI_BASE + hi_off, v, 4); }
static int a_bmi_wr32(uint32_t hi_off, uint32_t v) { return a_bmi_write(HI_BASE + hi_off, &v, 4); }

static int a_bmi_execute(uint32_t addr, uint32_t param, uint32_t *result)
{
    uint32_t cmd[3] = { BMI_EXECUTE, addr, param }, r = 0, n = 4;
    int rc = a_bmi_xchg(cmd, sizeof cmd, &r, &n, 10000);
    if (!rc && n < 4) rc = -EIO;
    *result = r;
    return rc;
}

static int a_bmi_lz_start(uint32_t addr)
{
    uint32_t cmd[2] = { BMI_LZ_STREAM_START, addr };
    return a_bmi_xchg(cmd, sizeof cmd, 0, 0, 3000);
}

static int a_bmi_lz_data(const uint8_t *s, uint32_t n)
{
    static uint8_t m[BMI_MAX_DATA];
    while (n) {
        uint32_t k = n > BMI_MAX_DATA - 8 ? BMI_MAX_DATA - 8 : n;
        uint32_t h[2] = { BMI_LZ_DATA, k };
        memcpy(m, h, 8);
        memcpy(m + 8, s, k);
        int rc = a_bmi_xchg(m, 8 + k, 0, 0, 3000);
        if (rc) return rc;
        s += k; n -= k;
    }
    return 0;
}

/* BMI "fast download": a stream to addr, then an empty stream to flush */
static int a_bmi_download(uint32_t addr, const uint8_t *data, uint32_t len)
{
    int rc = a_bmi_lz_start(addr);
    if (rc) return rc;
    uint32_t head = len & ~3u;
    if ((rc = a_bmi_lz_data(data, head))) return rc;
    if (len > head) {
        uint8_t t[4] = { 0, 0, 0, 0 };
        memcpy(t, data + head, len - head);
        if ((rc = a_bmi_lz_data(t, 4))) return rc;
    }
    return a_bmi_lz_start(0);
}
