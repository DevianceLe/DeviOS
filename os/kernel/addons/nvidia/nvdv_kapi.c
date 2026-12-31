// SPDX-License-Identifier: MIT
/* nvdv_kapi.c -- NVIDIA's kernel interface to its core (rm_kernel_rmapi_op: alloc, control, free, map) for other add-ons of
 * ours, today nvidia-desk.ko (docs/nvidia.md, "The picture through the card").  NVIDIA's own nvidia-modeset reaches the core
 * the same way (nvidia_get_rm_ops).  Every call goes through nv_enter: the guard, the limit, and nothing once the driver is
 * down.  Only while the card is ready and no step is under way. */
#include "nvdv_core.h"

static long kapi_run(void *ops, void *unused)
{
    (void)unused;
    rm_kernel_rmapi_op(nv_stack(), ops);
    return 0;
}

int nvdv_ready(void) { return nx.at >= ST_READY && !nx.down && !nx.running; }

/* ops: a nvidia_kernel_rmapi_ops_t; its own status field has the core's answer.  0, or -ENODEV / -ETIMEDOUT / -EFAULT
 * when the call did not get there or did not come back */
int nvdv_rmapi(void *ops)
{
    if (!nvdv_ready()) return -ENODEV;
    return (int)nv_enter("rmapi", CX_TASK, 0, kapi_run, ops, 0);
}

/* 1: this nvidia.ko's core has tools/nvidia/userchan.patch: a channel a kernel client asks for with bit 31 of internalFlags gets a
 * user's privilege (nvidia-drm.ko: programs' push buffers, docs/nvidia-drm.md).  nvidia-drm.ko makes no channel without it. */
int nvdv_user_channels(void) { return 1; }

MOD_EXPORT(nvdv_ready) MOD_EXPORT(nvdv_rmapi) MOD_EXPORT(nvdv_user_channels)
