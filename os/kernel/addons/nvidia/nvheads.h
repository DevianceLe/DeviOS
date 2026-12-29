/* nvheads.h -- the add-on nvidia-heads.ko (docs/multi-monitor.md): what its two files of ours share.  nvheads.c is the
 * add-on and the client of NVIDIA's nvidia-modeset (its KAPI); nvkms_os.c is the operating system that nvidia-modeset's core
 * (nv-modeset-kernel.o, NVIDIA's, built by tools/nvidia/heads.sh) asks for. */
#ifndef NVHEADS_H
#define NVHEADS_H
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
#include "nvkms-kapi.h"

#define HLOG(lvl, ...) klog(lvl, "nvidia-heads: " __VA_ARGS__)

extern int nvh_debug;                   /* heads.debug=1: every line of the core */
extern NvU32 nvh_gpu_id;                /* RM's id of the card (stage 1) */
extern uint8_t nvh_pci_bus, nvh_pci_slot;

struct nvh_kms_stats {
    volatile long allocs, timers, timers_run, rm_calls, rm_failed;
    int info_lines, loaded;
};
extern struct nvh_kms_stats nvh_kms;

/* nvkms_os.c */
int  nvkms_os_start(struct module *self);          /* the worker task and nvKmsModuleLoad; 0 or -errno */
void nvkms_os_stop(void);                          /* nvKmsModuleUnload, the timers run out */
NvBool nvkms_os_functions(struct NvKmsKapiFunctionsTable *t);

/* NVIDIA's core (nvkms.h), named here so that nvheads.c needs none of its other headers */
NvBool nvKmsKapiGetFunctionsTableInternal(struct NvKmsKapiFunctionsTable *funcsTable);
#endif
