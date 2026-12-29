/* igfx.h -- the add-on intelgfx, the Intel display engine and blitter of
 * Gen9 graphics (Skylake, Kaby Lake, Coffee Lake: UHD Graphics 630, 8086:3e92).
 * Private to kernel/addons/gpu/intelgfx.c and the igfx_*.c files it includes (one unit).
 *
 * Register offsets and bit layouts follow Linux's i915 driver (drivers/gpu/drm/i915, tag v6.12:
 * i915_reg.h, display/skl_universal_plane_regs.h, display/intel_cursor_regs.h,
 * display/intel_gmbus_regs.h, display/intel_dp_aux_regs.h, gt/intel_engine_regs.h,
 * gt/intel_gt_regs.h, gt/intel_gpu_commands.h, gt/intel_gtt.h).  Those files are under the MIT
 * licence (Copyright Intel Corporation); only the numbers were taken, the code here is our own. */
#ifndef IGFX_H
#define IGFX_H
#include <stdint.h>
#include <stddef.h>
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "pci.h"

/* ---- PCI configuration space */
#define IG_CFG_GMCH      0x50          /* GMCH control: GGMS 7:6 (GGTT 2^n MiB), GMS 15:8 (stolen) */
#define IG_CFG_BDSM      0x5C          /* base of data stolen memory, bits 31:20 */

/* ---- display: pipes A/B/C 0x1000 apart, transcoder EDP at 0x6F000 */
#define IG_PIPE(p)       ((uint32_t)(p) * 0x1000u)
#define IG_TRANS_OFF(t)  ((t) == 3 ? 0xF000u : (uint32_t)(t) * 0x1000u)
#define HTOTAL(t)        (0x60000u + IG_TRANS_OFF(t))
#define HBLANK(t)        (0x60004u + IG_TRANS_OFF(t))
#define HSYNC(t)         (0x60008u + IG_TRANS_OFF(t))
#define VTOTAL(t)        (0x6000Cu + IG_TRANS_OFF(t))
#define VBLANK(t)        (0x60010u + IG_TRANS_OFF(t))
#define VSYNC(t)         (0x60014u + IG_TRANS_OFF(t))
#define PIPESRC(p)       (0x6001Cu + IG_PIPE(p))
#define TRANS_DDI_FUNC_CTL(t) (0x60400u + IG_TRANS_OFF(t))
#define   DDI_FUNC_ENABLE   (1u << 31)
#define PIPECONF(t)      (0x70008u + IG_TRANS_OFF(t))
#define PIPEDSL(p)       (0x70000u + IG_PIPE(p))
#define PIPE_FRMCOUNT(p) (0x70040u + IG_PIPE(p))
#define PLANE_CTL(p)     (0x70180u + IG_PIPE(p))       /* plane 1 of the pipe */
#define   PLANE_CTL_ENABLE  (1u << 31)
#define   PLANE_CTL_FORMAT_MASK (0xFu << 24)
#define   PLANE_CTL_XRGB8888    (4u << 24)
#define   PLANE_CTL_TILED_MASK  (7u << 10)
#define   PLANE_CTL_ROTATE_MASK 3u
#define PLANE_STRIDE(p)  (0x70188u + IG_PIPE(p))       /* linear: 64-byte units */
#define PLANE_POS(p)     (0x7018Cu + IG_PIPE(p))
#define PLANE_SIZE(p)    (0x70190u + IG_PIPE(p))       /* (h-1) << 16 | (w-1) */
#define PLANE_SURF(p)    (0x7019Cu + IG_PIPE(p))       /* GGTT address; writing it arms the update at the next vblank */
#define PLANE_OFFSET(p)  (0x701A4u + IG_PIPE(p))
#define PLANE_SURFLIVE(p) (0x701ACu + IG_PIPE(p))      /* the address being scanned out */
#define PLANE_BUF_CFG(p) (0x7027Cu + IG_PIPE(p))
#define CURCNTR(p)       (0x70080u + IG_PIPE(p))
#define   CUR_MODE_64_ARGB  0x27u
#define CURBASE(p)       (0x70084u + IG_PIPE(p))       /* writing it arms the cursor's update */
#define CURPOS(p)        (0x70088u + IG_PIPE(p))
#define CURSURFLIVE(p)   (0x700ACu + IG_PIPE(p))
#define CUR_WM0(p)       (0x70140u + IG_PIPE(p))
#define   WM_EN             (1u << 31)
#define CUR_BUF_CFG(p)   (0x7017Cu + IG_PIPE(p))       /* DDB blocks: end 27:16, start 11:0 */

/* ---- GMBUS (the PCH's I2C for HDMI/DVI EDID): PCH display base 0xC0000 */
#define GMBUS0           0xC5100u      /* rate, pin pair */
#define GMBUS1           0xC5104u      /* command */
#define   GMBUS_SW_CLR_INT  (1u << 31)
#define   GMBUS_SW_RDY      (1u << 30)
#define   GMBUS_CYCLE_WAIT  (1u << 25)
#define   GMBUS_CYCLE_INDEX (2u << 25)
#define   GMBUS_CYCLE_STOP  (4u << 25)
#define GMBUS2           0xC5108u      /* status */
#define   GMBUS_HW_WAIT     (1u << 14)
#define   GMBUS_HW_RDY      (1u << 11)
#define   GMBUS_SATOER      (1u << 10)   /* NAK */
#define   GMBUS_ACTIVE      (1u << 9)
#define GMBUS3           0xC510Cu      /* data, first byte in bits 7:0 */
#define GMBUS4           0xC5110u
/* ---- DP AUX: one channel per DDI port, 0x100 apart */
#define DP_AUX_CTL(ch)   (0x64010u + (uint32_t)(ch) * 0x100u)
#define DP_AUX_DATA(ch, i) (DP_AUX_CTL(ch) + 4u + (uint32_t)(i) * 4u)
#define   AUX_SEND_BUSY     (1u << 31)
#define   AUX_DONE          (1u << 30)
#define   AUX_TIMEOUT_ERR   (1u << 28)
#define   AUX_TIMEOUT_MAX   (3u << 26)   /* 1.6 ms on SKL-GLK */
#define   AUX_RECEIVE_ERR   (1u << 25)
#define   AUX_SIZE(n)       ((uint32_t)(n) << 20)
#define   AUX_FW_SYNC(c)    ((uint32_t)((c) - 1) << 5)
#define   AUX_SYNC(c)       ((uint32_t)((c) - 1))

/* ---- GT: GGTT, stolen memory, forcewake, PPAT, the blitter's ring (BCS) */
#define GEN6_STOLEN_RESERVED 0x1082C0u
#define GFX_FLSH_CNTL    0x101008u     /* 1: the GGTT's TLB invalidated */
#define PRIVATE_PAT_LO   0x40E0u
#define PRIVATE_PAT_HI   0x40E4u
#define FORCEWAKE_GT     0xA188u       /* masked: bit 0 = the kernel's request */
#define FORCEWAKE_ACK_GT 0x130044u
#define BCS              0x22000u
#define RING_TAIL(b)     ((b) + 0x30u)
#define RING_HEAD(b)     ((b) + 0x34u)
#define   HEAD_ADDR         0x001FFFFCu
#define RING_START(b)    ((b) + 0x38u)
#define RING_CTL(b)      ((b) + 0x3Cu)
#define   RING_VALID        1u
#define   RING_NR_PAGES     0x001FF000u
#define RING_IPEIR(b)    ((b) + 0x64u)
#define RING_IPEHR(b)    ((b) + 0x68u)
#define RING_INSTDONE(b) ((b) + 0x6Cu)
#define RING_ACTHD(b)    ((b) + 0x74u)
#define RING_HWS_PGA(b)  ((b) + 0x80u)
#define RING_HWSTAM(b)   ((b) + 0x98u)
#define RING_MI_MODE(b)  ((b) + 0x9Cu)
#define   MODE_IDLE         (1u << 9)
#define   STOP_RING         (1u << 8)
#define RING_EIR(b)      ((b) + 0xB0u)
#define RING_MODE(b)     ((b) + 0x29Cu)
#define   GFX_RUN_LIST_ENABLE (1u << 15)
#define MASKED_ON(b)     (((uint32_t)(b) << 16) | (uint32_t)(b))
#define MASKED_OFF(b)    ((uint32_t)(b) << 16)

/* ---- blitter commands (gen8+ forms, 64-bit addresses) */
#define MI_NOOP          0u
#define MI_FLUSH_DW      ((0x26u << 23) | 2u)          /* 4 dwords with the 64-bit post-sync address */
#define   FLUSH_DW_STOREDW  (1u << 14)
#define   FLUSH_DW_USE_GTT  (1u << 2)
#define XY_SRC_COPY_BLT  ((2u << 29) | (0x53u << 22) | (3u << 20) | (10u - 2u))
#define XY_COLOR_BLT     ((2u << 29) | (0x50u << 22) | (3u << 20) | (7u - 2u))
#define BLT_DEPTH_32     (3u << 24)
#define BLT_ROP_SRC_COPY (0xCCu << 16)
#define BLT_ROP_COLOR    (0xF0u << 16)

/* ---- the GGTT layout this driver uses (offsets in the graphics address space) */
#define IG_ALIGN_SURF    0x40000u      /* linear scan-out: 256 KiB */
#define IG_MISC_SIZE     0x10000u      /* ring, status page, cursor, test page */
#define IG_RING_SIZE     0x4000u
#define IG_MISC_STATUS   0x4000u
#define IG_MISC_CURSOR   0x5000u       /* 64x64 ARGB = 16 KiB */
#define IG_MISC_TEST     0x9000u       /* 16 KiB: the engine's start-up checks */
#define IG_MISC_HWS      0xD000u       /* the blitter's hardware status page (nothing is reported into it) */
#define IG_BB_GTT        0x4000000u    /* the composed scene (the core's back buffer), engine-only */
#define IG_TEST_GTT      0x3F00000u    /* a RAM page for the snoop check, engine-only */
#define IG_POOL_GTT      0x6000000u    /* gfxaccel's pool (dv-compositor's windows and wallpaper), engine-only */
#define IG_POOL_MAX      0x1800000u    /* 24 MiB */
#define IG_WC_SPAN       0x1000000u    /* the core maps 16 MiB from the framebuffer's 2 MiB page write-combining */
#define CUR_SZ           64
/* no pipe lit (no monitor), the core's screen is devios.efi's stand-in (16 MiB of RAM, kernel/fbinfo.h) */
#define IG_HL_SCREEN_GTT 0x0u          /* the stand-in's pages, from its start */
#define IG_HL_MISC_GTT   0x00FF0000u   /* ring, status page, test page (the test PC's misc place) */
#define IG_HL_MISC_AT    0x00F00000u   /* their memory: 15 MiB into the stand-in, inside the core's write-combined 16 MiB */
#define IG_HL_SPAN       0x1000000u    /* the stand-in devios.efi sets aside (FB_STANDIN) */

/* ---- the PCH's hotplug lines (read only): SPT/CNP */
#define SDEISR           0xC4000u
#define   SDE_HPD_B         (1u << 21)
#define   SDE_HPD_C         (1u << 22)
#define   SDE_HPD_D         (1u << 23)
#define   SDE_HPD_E         (1u << 25)
#define PCH_PORT_HOTPLUG 0xC4030u      /* detection enables: B bit 4, C bit 12, D bit 20 */
#define PCH_PORT_HOTPLUG2 0xC403Cu     /* E bit 4 */

struct igfx {
    const struct pci_dev *pd;
    volatile uint32_t *mmio;
    volatile uint64_t *gtt;
    uint32_t mmio_size;
    uint64_t ap_base, ap_size;         /* BAR2: the CPU's window into the GGTT */
    uint32_t gtt_entries;
    uint64_t dsm_base, dsm_size, dsm_top;   /* stolen memory; dsm_top = below the reserved part */
    uint64_t lfb;                      /* the firmware framebuffer's physical address */
    uint64_t wc_end;                   /* the end of the core's write-combined window */
    int pch_cnp;
    uint16_t pch_id;
    /* the display the firmware left on */
    int pipe, trans, port, ddi_mode;
    uint32_t ddi, plane_ctl, surf_lo, surf0, stride_b, pw, ph;
    uint32_t hact, htot, vact, vtot;
    uint32_t refresh_mhz;
    /* the monitor */
    int edid_ok;
    uint8_t edid[128];
    char edid_name[14];
    int pref_w, pref_h, pref_mhz;
    uint32_t pref_khz;
    int dpcd_rev, dpcd_rate, dpcd_lanes;
    /* page flips */
    int flip_on, on_screen, flip_pending, fail_present;
    uint32_t buf_gtt[2];
    uint32_t *buf_cpu[2];
    uint32_t want;
    uint32_t fb_size;
    uint32_t flips, land_line[8], land_n;
    uint32_t misc_gtt;
    uint64_t misc_phys;
    uint8_t *misc_cpu;                 /* the CPU's pointer to the misc pages (the aperture, or the stand-in when headless) */
    void *misc_ram, *buf1_ram;         /* RAM backing when stolen memory has no room */
    uint64_t *saved_pte;               /* the PTEs the second buffer and the misc pages replaced */
    uint32_t saved_first, saved_n;
    /* cursor plane */
    int cursor_on;
    uint32_t cur_blocks;
    const uint32_t *cur_img;
    int cur_w, cur_h;
    uint32_t *cur_cpu;
    /* blitter */
    int fw_held, blt_on, blt_flush, blt_queued, bb_mapped;
    uint32_t *ring_cpu;
    volatile uint32_t *status_cpu;
    uint32_t tail, seqno;
    uint32_t blt_frames, blt_rects, blt_fails;
    uint64_t blt_us;
    void *test_ram;
    uint32_t pat_lo, pat_set;
    /* headless (igfx_head.c): no monitor, the screen is devios.efi's stand-in in RAM, the blitter copies into it */
    int headless, hl_on, hl_sync, hl_cursor, blt_pending, blt_wcoh, blt_llc;   /* blt_llc: PPAT entry 0 write-back in the LLC */
    uint32_t hl_frames, hl_waits;
    uint64_t hl_queue_us, hl_wait_us, hl_t0;
    uint32_t hpd_isr, hpd_ctl, hpd_ctl2;
    /* the start's guard */
    uint64_t start_ms;
    int try_cleared, stages_done;
};

static struct igfx g;
static struct module *ig_self;
static int ig_fake;                    /* the stand-in device (igfx_fake.c), QEMU only */
static void ii(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* the stand-in's register file (igfx_fake.c) */
static uint32_t fk_rd(uint32_t off);
static void fk_wr(uint32_t off, uint32_t v);
static uint32_t fk_cfg32(uint32_t off);
static uint64_t *fk_gtt;
static uint64_t fk_gtt_n;
static void fk_gtt_written(uint32_t idx, uint64_t pte);
static void fk_sync_fb0(void);

#endif
