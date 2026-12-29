/* nvdesk.h -- the add-on nvidia-desk.ko (docs/nvidia.md, "The picture through the card"): what its two files share.
 * nvdesk.c is the display client (RM's display classes through nvidia.ko), nvdesk_fake.c the stand-in for RM and the
 * display engine in guests.  Both are ours; NVIDIA's headers (classes, controls) come from the copy of its source. */
#ifndef NVDESK_H
#define NVDESK_H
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
#include "nvtypes.h"
#include "nvos.h"
#include "nv-kernel-rmapi-ops.h"
#include "nvdv_cards.h"

#define DLOG(lvl, ...) klog(lvl, "nvidia-desk: " __VA_ARGS__)

/* nvdesk_fake.c: RM's kernel interface as nvidia.ko would answer it, with a display engine made of memory behind it */
int  fake_start(void);                         /* 0, or -errno */
void fake_stop(void);
int  fake_rmapi(nvidia_kernel_rmapi_ops_t *o); /* like nvdv_rmapi */
void fake_tick(void);                          /* the engine's work up to now (vblanks, methods) */
void fake_text(struct ptext *t);
long fake_check(void);                         /* pixels on the stand-in's monitor that differ from the composed scene */
void fake_fail_after(uint32_t flips);          /* from then on no update lands any more (desk.fail=flip:N) */
uint64_t fake_fw_offset(void);                 /* where the firmware's picture lies in the card's memory */
void fake_ce_hang_after(uint32_t kicks);       /* from then on the copy engine does nothing any more (desk.fail=copy) */
#endif
