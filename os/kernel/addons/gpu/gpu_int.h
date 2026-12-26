/* gpu_int.h -- the private interfaces between kernel/addons/gpu/gpu*.c.
 * Not a contract: other packages use gpu.h (and vga.h's driver hooks). */
#ifndef GPU_INT_H
#define GPU_INT_H
#include <stdint.h>
#include "module.h"         /* the module amdgpu: mod_dma_alloc, mod_task_spawn, mod_get */
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "pci.h"
#include "gpu.h"
#include "gpu_regs.h"

struct gpu_mode {                 /* a display timing (pixels / lines) */
    uint32_t clk_khz;
    uint16_t ha, hbl, hso, hsw;   /* active, blanking, sync offset, sync width */
    uint16_t va, vbl, vso, vsw;
};

struct gpu_state {
    const struct pci_dev *pd;
    volatile uint32_t *mmio;      /* BAR5, 512 KiB of registers */
    uint64_t vram_bar, vram_bar_size;    /* BAR0: the CPU's window on VRAM */
    uint64_t db_bar, db_bar_size;        /* BAR2: doorbells */
    uint32_t mmio_size;
    uint32_t rev;                 /* the ATI revision strap (>= 8: Raven2) */
    const char *chip;             /* "raven", "raven2", "picasso" */
    uint32_t vram_mb;             /* the carve-out (RCC_CONFIG_MEMSIZE) */
    uint64_t fb_mc;               /* MC address of VRAM's first byte */
    uint64_t fb_mc_top;
    uint64_t fb_phys;             /* system physical address of the carve-out */
    /* the VBIOS */
    const uint8_t *bios;
    uint32_t bios_len;
    uint16_t atom_hdr, data_tbl;
    char bios_pn[40], bios_ver[24], bios_date[20];
    uint32_t fw_rev, fw_cap;
    uint32_t vram_fw_start_kb, vram_fw_kb;   /* VRAM the firmware keeps */
    struct gpu_mode lcd;          /* ATOM lcd_info: the panel's native timing */
    int lcd_ok;
    uint8_t lcd_bpc, bl_min, bl_max, bl_boot;
    uint16_t bl_pwm_hz;
    int edp_aux;                  /* the eDP panel's AUX channel (ATOM), -1 unknown */
    int edp_hpd;
    /* the panel's EDID (stage 2, gpu.aux) */
    uint8_t edid[128];
    int edid_ok;
    uint8_t dpcd[16];
    struct gpu_mode edid_mode;
    char panel_mfg[4], panel_name[16], panel_text[16];
    uint16_t panel_prod;
    /* the display state VBE left (DCN) */
    int otg, pipe;                /* the live timing generator and pipe, -1 none */
    struct gpu_mode live;
    uint32_t htotal, vtotal;
    uint32_t vblank_start, vblank_end;
    uint64_t scan_mc;             /* the live scanout surface (MC address) */
    uint32_t pitch_px, surf_fmt, swmode;
    uint32_t refresh_mhz;         /* measured, in millihertz */
    /* stage 2 */
    int flip_on, cursor_on, bl_on;
    volatile int fail_present;    /* the self-test's deliberate present failure (gpu.fail=present) */
    uint32_t flips;
    int bl_percent;
    /* stage 3 */
    int sdma_on, sdma_present;    /* the compositor's frames copied by the engine */
    uint32_t sdma_fw_ver;
    uint32_t sdma_rects, sdma_frames;
    uint64_t sdma_us;             /* waiting for the engine at the end of those frames */
    /* the stage task */
    volatile int ro_done, stages_done;
};
extern struct gpu_state g;

static inline uint32_t rr(uint32_t reg) { return g.mmio[reg]; }
static inline void wr(uint32_t reg, uint32_t v) { g.mmio[reg] = v; }
static inline uint32_t fld(uint32_t v, int shift, int bits) { return (v >> shift) & ((1u << bits) - 1); }

/* the module amdgpu (amdgpu.c joins every gpu*.c file): gpu.c's entry points */
struct module;
extern struct module *gpu_self;
void gpu_module_init(void);
int  gpu_probe(const struct pci_dev *d);       /* 0 = ours, -ENODEV */
void gpu_remove(int handover);                 /* display back to VBE; engines halted unless handover */
void gpu_module_exit(int handover);
void gpu_flip_stop(void);                      /* gpu_dcn.c */
void gpu_engines_stop(void);                   /* gpu_eng.c */
void gpu_compose_sdma_start(void);             /* gpu_eng.c: gpu.compose_sdma=1, vga.c's copy engine */
void gpu_compose_sdma_stop(void);
void gpu_accel_start(void);                   /* gpu_eng.c: the compositor's fills and copies (gfxaccel.h) */
void gpu_accel_stop(void);
extern uint64_t gpu_accel_batches, gpu_accel_us;
void gpu_gfx_stop(void);                       /* gpu_gfx.c */
void gpu_drm_stop(void);                       /* gpu_drm.c */
int  gpu_backlight_get(void);                  /* gpu_dcn.c (vga.h's backlight_register gets them) */
int  gpu_backlight_set(int percent);

/* gpu.c: a "gpu: ..." log line that also goes into gpuinfo's text */
void gi(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int  gpu_flag(const char *key, int dflt);      /* cmdline gpu.<key>=0|1 */
int  gpu_fail_here(const char *stage);         /* cmdline gpu.fail=<stage> */
uint64_t gpu_vram_cpu(uint64_t off);           /* CPU address of a VRAM offset (BAR0) */
uint64_t gpu_vram_mc(uint64_t off);            /* the GPU's (MC) address of it */

/* gpu_atom.c */
int  gpu_bios_read(void);                      /* 0 or -ENOENT */
void gpu_atom_parse(void);
void gpu_edid_parse(void);

/* gpu_dcn.c */
void gpu_dcn_state(void);                      /* read only */
int  gpu_aux_edid(void);                       /* stage 2: DPCD + EDID over AUX */
int  gpu_flip_start(void);                     /* stage 2: page flips + the cursor plane */
int  gpu_bl_start(void);                       /* stage 2: backlight */
void gpu_dcn_live(void (*out)(const char *line));   /* gpuinfo: the live registers */
int  gpu_flip_test(char *res, int cap);        /* the self-test's flip measurement */
int  gpu_measure_refresh(void);
long gpu_screen_check(int px, int py);         /* pixels on screen that differ from the scene
                                                * (px >= 0: not counting the CPU-drawn pointer there) */

/* gpu_eng.c */
int  gpu_engines_start(void);                  /* stage 3 */
int  gpu_sdma_test(char *res, int cap);
int  gpu_sdma_rect(uint64_t dst_mc, int dst_pitch, int x, int y, int w, int h);   /* 0 queued */
int  gpu_sdma_sync(void);                      /* the queued copies done: 0, or -1 (engine present off) */
long gpu_hidden_buffer(void);                  /* gpu_dcn.c: the off-screen flip buffer's VRAM offset, -1 */
int  gpu_psp_load_fw(const char *what, uint32_t type, uint64_t mc, uint32_t bytes);   /* 0, or -1 */
uint32_t gpu_smu_msg(uint32_t msg, uint32_t arg, uint32_t *out);   /* the SMU's answer (1 = done), 0 timeout */
int  gpu_gart_get(uint64_t *mc, uint64_t *end, uint64_t *table_pa);   /* VMID 0's GART; -1 when off */
uint64_t gpu_gart_map(const void *p, uint32_t bytes);   /* system RAM for VMID 0 (snooped): its GPU address, 0 */

/* ---- the GFX engine, GPU memory and the DRM interface.
 * gpu_gfx.c: the gfx ring (CP ME/PFP/CE) and one compute queue (MEC1);
 * gpu_vm.c: buffers in VRAM and system RAM, per-process GPU page tables;
 * gpu_drm.c: /dev/dri/card0 and renderD128 (Linux's amdgpu ioctls). */
#define GPU_RING_GFX      0
#define GPU_RING_COMPUTE  1
#define GPU_NRINGS        2
struct gpu_ib { uint64_t va; uint32_t dw; };   /* an indirect buffer: its GPU address and length */
struct gpu_gfx_info {                          /* what the bring-up read (amdgpu INFO answers) */
    uint32_t me_ver, me_feat, pfp_ver, pfp_feat, ce_ver, ce_feat, mec_ver, mec_feat, rlc_ver, rlc_feat;
    uint32_t gb_addr_config, rb_mask, cu_mask, cu_count;
    uint32_t se, sh_per_se, cu_per_sh;
};
extern struct gpu_gfx_info gpu_gi;
int  gpu_gfx_start(void);                      /* stage 4 (gpu.gfx): 0, or -1 and the engine halted */
int  gpu_gfx_on(void);                         /* 1 when a ring passed its tests */
int  gpu_gfx_ring_on(int ring);                /* 1 when that ring passed its tests */
int  gpu_gfx_test(char *res, int cap);         /* the self-test's part: 0 pass */
/* one job on a ring: the IBs run in vmid (0 = the kernel's: VRAM and the GART)
 * whose page directory is pd (its physical address, flags included); *seq =
 * the job's fence.  0, -EBUSY (ring full: nothing queued), -ENODEV (ring off) */
int  gpu_gfx_submit(int ring, int vmid, uint64_t pd, const struct gpu_ib *ib, int nib, uint64_t *seq);
/* the same, and the job's sequence (64 bits) written to the kernel address uf when it is done (0: none) */
int  gpu_gfx_submit_uf(int ring, int vmid, uint64_t pd, const struct gpu_ib *ib, int nib, uint64_t uf, uint64_t *seq);
uint64_t gpu_gfx_done(int ring);               /* the last fence the ring signalled */
uint64_t gpu_gfx_emitted(int ring);            /* the last fence submitted */
int  gpu_gfx_wait(int ring, uint64_t seq, uint64_t timeout_us);   /* 0, -ETIME, -EIO (ring hung) */
int  gpu_gfx_flush_vmid(int vmid);             /* the graphics hub's TLB for vmid (MMIO): 0, -1 */
void gpu_gfx_gart_changed(void);               /* gpu_eng.c's gart_map: VMID 0's TLB on the graphics hub */
/* gpu_vm.c: buffers and per-process GPU VMs (see its header comment) */
#define GPU_DOM_VRAM   1
#define GPU_DOM_GTT    2
#define GPU_VA_READ    (1u << 1)                /* AMDGPU_VM_PAGE_*, AMDGPU_VM_MTYPE_* in bits 5-8 */
#define GPU_VA_WRITE   (1u << 2)
#define GPU_VA_EXEC    (1u << 3)
#define GPU_VA_PRT     (1u << 4)
struct vm_bo {
    uint64_t size;                              /* bytes, whole pages */
    uint32_t domain, flags;                     /* GPU_DOM_*, AMDGPU_GEM_CREATE_* as asked */
    uint64_t off;                               /* VRAM: the carve-out offset */
    uint64_t *pages;                            /* GTT: each page's physical address */
    int refs;
    uint64_t gart;                              /* GTT: its VMID-0 address once a user fence needed it */
    uint64_t tiling;                            /* GEM_METADATA (gpu_drm.c) */
    uint32_t meta_flags, meta_size;
    uint32_t meta[64];
    uint64_t last[GPU_NRINGS];                  /* the newest job on each ring that lists it (GEM_WAIT_IDLE, a dma-buf's poll) */
    uint64_t fill;                              /* the gfx ring's job that cleared it, 0: the CPU did */
    int user;                                   /* GEM_USERPTR: a program's own pages */
    int exported, mapped;                       /* a dma-buf of it was handed out; a program has mapped it */
};
struct vm_map { uint64_t va, size, off; struct vm_bo *bo; uint32_t flags; struct vm_map *next; };
struct vm_space {
    uint64_t root;                              /* the PDB2 table's VRAM offset */
    uint64_t *pt;                               /* every table page (freed with the VM) */
    uint32_t npt, cpt;
    struct vm_map *maps;
    int vmid;                                   /* 0: none now */
    uint64_t used[GPU_NRINGS];                  /* its last job on each ring */
    uint64_t lru;
};
struct gpu_vm_stats { uint64_t vram_total, vram_used, gtt_total, gtt_used; };
int  gpu_vm_init(void);                         /* after gpu_gfx_start: 0, -1 */
void gpu_vm_stats(struct gpu_vm_stats *s);
struct vm_bo *gpu_bo_new(uint64_t size, uint32_t domain, uint32_t flags, uint64_t align, int *err);
void gpu_bo_ref(struct vm_bo *b);
void gpu_bo_put(struct vm_bo *b);               /* the memory goes back once the GPU passed today's jobs */
uint64_t gpu_bo_phys(const struct vm_bo *b, uint64_t off);   /* the page at byte off: physical address */
struct vm_space *gpu_vm_new(int *err);
void gpu_vm_destroy(struct vm_space *vs);
uint64_t gpu_vm_pd(const struct vm_space *vs);  /* PAGE_TABLE_BASE: root | VALID */
int  gpu_vm_map(struct vm_space *vs, uint64_t va, uint64_t size, struct vm_bo *b, uint64_t off, uint32_t fl);
int  gpu_vm_unmap(struct vm_space *vs, uint64_t va);
int  gpu_vm_clear(struct vm_space *vs, uint64_t va, uint64_t size);
int  gpu_vm_bind(struct vm_space *vs);          /* a VMID for its next job: 1-15, -EBUSY */
void gpu_vm_used(struct vm_space *vs, int ring, uint64_t seq);
void gpu_vm_reap(void);
/* gpu_drm.c */
/* gpu_hang.c (a stuck ring), gpu_fake.c (gpu.fakedrm=1: /dev/dri in QEMU), gpu_gl.c (gl.conf) */
void gpu_hang_start(void);                      /* the watch (a poller), once per module load */
int  gpu_gl_offer(void);                        /* /dev/dri may be there: gl.conf and what happened before */
int  gpu_gl_fast(void);                         /* the driver ran well here before: no pauses for the log (gl.state "slow" until ...) */
void gpu_gl_fast_done(void);                    /* ... the stages are through */
int  gpu_drm_start(void);                       /* /dev/dri/card0 and renderD128: 0, -1 */

/* the CPU's uncached pointer to a VRAM offset (the whole carve-out is mapped once gpu.gfx runs) */
static inline volatile uint32_t *gpu_vptr(uint64_t off) { return (volatile uint32_t *)(uintptr_t)(g.fb_phys + off); }

#endif /* GPU_INT_H */
