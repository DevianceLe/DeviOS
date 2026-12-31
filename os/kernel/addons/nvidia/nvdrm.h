/* nvdrm.h -- nvdrm: the add-on nvidia-drm.ko: Linux's nouveau DRM interface over NVIDIA's core (docs/nvidia.md,
 * "Programs that draw with the card", plan A; docs/nvidia-drm.md).  What its files share.
 *
 * nvdrm.c        the DRM file (its nodes and /sys files are gpudri.c's), the ioctls Mesa's NVK sends (nouveau's uAPI of Linux
 *                6.6 and later: GETPARAM, CHANNEL_ALLOC/FREE, NVIF (the device's info; sclass, new, del on a channel), VM_INIT,
 *                VM_BIND, EXEC, GEM_NEW/INFO/CPU_PREP/FINI), the core DRM ioctls (version, caps, GEM_CLOSE, PRIME), syncobjs and
 *                sync_files, dma-bufs.
 * nvdrm_rm.c     everything that talks to NVIDIA's core through nvidia.ko's nvdv_rmapi: the card's facts, memory, address spaces,
 *                mappings, channel groups, channels and their engine objects, the doorbell.
 *
 * Fences are (channel slot, generation, sequence): every EXEC ends with a host semaphore release of the channel's next sequence
 * number into the channel's fence word (card memory, read by the CPU through BAR1); a channel that is gone counts as done. */
#ifndef NVDRM_H
#define NVDRM_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"
#include "task.h"
#include "module.h"
#include "ptext.h"
#define NVDEC_1_0 1
#include "nvtypes.h"
#include "nvos.h"
#include "nv-kernel-rmapi-ops.h"
#include "nvdv_cards.h"

/* nvidia.ko's (nvdv_kapi.c), weak: nvidia-drm.ko loads without them and does nothing */
int nvdv_rmapi(void *ops) __attribute__((weak));
int nvdv_ready(void) __attribute__((weak));
int nvdv_user_channels(void) __attribute__((weak));     /* nvidia.ko with tools/nvidia/userchan.patch */

#define DLOG(lvl, ...) klog(lvl, "nvidia-drm: " __VA_ARGS__)

#define ND_CHANNELS   64                /* channels of all programs together */
#define ND_GP_ENTRIES 512u              /* GPFIFO entries of one channel */
#define ND_SLOT_BYTES 64u               /* one fence release (host methods) */
#define ND_CTL_SIZE   0x10000u          /* a channel's control block in card memory: */
#define ND_CTL_GPFIFO 0x0000u           /*   GPFIFO (512 x 8 bytes) */
#define ND_CTL_FENCE  0x1000u           /*   the fence word */
#define ND_CTL_SLOTS  0x2000u           /*   512 fence releases, one per job in flight */
#define ND_OBJS       8                 /* engine objects on one channel (3D, compute, copy, 2D, inline-to-memory) */

/* what the card is (nvdrm_rm.c fills it at the start) */
struct nd_card {
    uint32_t chipset;                   /* nouveau's chipset id: architecture | implementation (GB206 0x1b6, AD107 0x197) */
    uint64_t vram, bar1;                /* bytes */
    uint32_t gpcs, tpcs;
    uint32_t chan_cls, um_cls;          /* GPFIFO channel class, usermode (doorbell) class */
    uint32_t cls[16];                   /* the engine classes a channel offers (NVIF sclass): 3D, compute, copy, 2D, inline-to-memory */
    int ncls;
    uint32_t grce;                      /* NV2080_ENGINE_TYPE of the copy engine that belongs to graphics (0: none found) */
    const struct pci_dev *pd;
    const char *name;
};
extern struct nd_card ND;

struct nd_mem {                         /* a buffer of the card's: memory in RM, maybe a CPU view */
    NvHandle h;
    uint64_t size;
    int vram;                           /* 1 card memory, 0 the computer's (contiguous frames of ours) */
    uint64_t pa;                        /* the computer's memory: its physical address */
    void *cpu;                          /* card memory: RM's mapping through BAR1 (its address is physical: os_map_kernel_space) */
    uint32_t kind;
};

struct nd_chan {                        /* one channel of a program */
    int used, gen;
    void *file;                         /* the DRM file that owns it */
    NvHandle tsg, chan, userd_h, err_h;
    struct nd_mem ctl, userd, err;
    NvHandle ctl_va;                    /* the control block's addresses in the program's address space */
    uint64_t va;
    uint32_t token;
    uint32_t gp;                        /* the next GPFIFO entry */
    uint64_t seq;                       /* the last sequence submitted */
    uint64_t gp_seq[ND_GP_ENTRIES];     /* the job whose fence frees entry i (0: free) */
    struct { NvHandle h; uint64_t obj; uint32_t cls; } o[ND_OBJS];
    uint64_t jobs, waits_us;
    int dead;                           /* RM ended it, or a fence never came: further EXECs fail */
};
extern struct nd_chan NC[ND_CHANNELS];

/* nvdrm_rm.c */
int  nd_rm_start(void);                                         /* the client, device, subdevice, facts, doorbell: 0 or -errno */
void nd_rm_stop(void);
NvHandle nd_handle(void);                                       /* a new handle of our client */
int  nd_mem_new(struct nd_mem *m, uint64_t size, int vram, uint32_t kind, uint64_t align);
void nd_mem_free(struct nd_mem *m);
int  nd_mem_cpu(struct nd_mem *m);                              /* card memory: map it through BAR1 for the CPU (once) */
int  nd_vas_new(NvHandle *vas);                                 /* a program's address space (FERMI_VASPACE_A) */
void nd_vas_free(NvHandle vas);
/* map [bo_off, bo_off + len) of m at addr in vas: *vh is the virtual object to free with nd_unmap */
int  nd_map(NvHandle vas, const struct nd_mem *m, uint64_t bo_off, uint64_t addr, uint64_t len, uint32_t kind, NvHandle *vh);
void nd_unmap(NvHandle vh, const struct nd_mem *m, uint64_t addr);
int  nd_chan_new(struct nd_chan *c, NvHandle vas, uint64_t va, int ce_only);
void nd_chan_free(struct nd_chan *c);
int  nd_obj_new(struct nd_chan *c, uint32_t cls, NvHandle *h);
void nd_obj_free(struct nd_chan *c, NvHandle h);
void nd_doorbell(uint32_t token);
uint64_t nd_gpu_time(void);                                     /* the card's clock, ns (PTIMER_TIME) */
uint64_t nd_vram_free(void);
#endif
