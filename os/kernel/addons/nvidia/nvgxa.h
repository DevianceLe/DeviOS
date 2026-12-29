/* nvgxa.h -- the add-on nvidia-gxa.ko (docs/gfxaccel.md, "NVIDIA"): what its files share.
 * nvgxa.c makes a copy-engine channel through NVIDIA's core (nvidia.ko's nvdv_rmapi) and registers it as gfxaccel's engine
 * "nvidia-ce"; nvgxa_eng.c writes its batches; nvgxa_fake.c answers in place of nvidia.ko and the card in guests
 * (nvgxa.fake=1), with nvgxa_sim.c doing the engine's work. */
#ifndef NVGXA_H
#define NVGXA_H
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
#define NVDEC_1_0 1              /* none of nvtypes.h's float helpers: DeviOS's cc compiles an unused static inline too, gcc drops it (no float here) */
#include "nvtypes.h"
#include "nvos.h"
#include "nv-kernel-rmapi-ops.h"
#include "nvdv_cards.h"

#define DLOG(lvl, ...) klog(lvl, "nvidia-gxa: " __VA_ARGS__)

/* nvgxa_fake.c: RM's kernel interface for the objects nvidia-gxa makes, a copy engine of RAM behind it (nvgxa_sim.c) */
int  gxf_start(void);                          /* 0, or -errno */
void gxf_stop(void);
int  gxf_rmapi(nvidia_kernel_rmapi_ops_t *o);  /* like nvdv_rmapi */
void gxf_tick(void);                           /* the host and the engine: what was rung for */
void gxf_text(struct ptext *t);
void gxf_fault(const char *what);              /* nvgxa.fail=hang|fillline|pitch: the stand-in's engine fails that way */
void gxf_allow(uint64_t pa, uint64_t bytes);   /* memory the stand-in's engine may touch besides the scene (the scratch, the pool) */
#endif
