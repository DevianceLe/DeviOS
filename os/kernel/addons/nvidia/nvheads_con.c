// SPDX-License-Identifier: MIT
/* nvheads_con.c -- for nvidia-heads.ko (docs/multi-monitor.md): the firmware's picture (the "console" memory that RM keeps
 * where the firmware left it, and that the kernel's vga.c goes on drawing into) as a KAPI memory object, so that one head
 * shows it.  NVKMS does the same for its console restore (nvRmImportFbConsoleMemory, nvkms-rm.c); the KAPI has no call for
 * it, so this file builds the object as the KAPI's own allocations do (AllocMemoryObjectAndHandle, nvkms-kapi.c), with the
 * KAPI's internal header.  Freed with the KAPI's freeMemory like any other.
 *
 * Compiled by tools/nvidia/heads.sh with NVIDIA's flags and headers only (none of DeviOS's). */
#include "nvkms-kapi-internal.h"
#include "nvkms-rmapi.h"
#include "class/cl0076.h"

struct NvKmsKapiMemory *nvh_console_memory(struct NvKmsKapiDevice *device, NvU64 size);

struct NvKmsKapiMemory *nvh_console_memory(struct NvKmsKapiDevice *device, NvU64 size)
{
    struct NvKmsKapiMemory *memory = nvKmsKapiCalloc(1, sizeof(*memory));
    NvU32 h, ret;

    if (memory == NULL) {
        return NULL;
    }
    h = nvKmsKapiGenerateRmHandle(device);
    if (h == 0) {
        nvKmsKapiFree(memory);
        return NULL;
    }
    ret = nvRmApiAlloc(device->hRmClient, device->hRmDevice, h, NV01_MEMORY_FRAMEBUFFER_CONSOLE, NULL);
    if (ret != NVOS_STATUS_SUCCESS) {
        nvKmsKapiFreeRmHandle(device, h);
        nvKmsKapiFree(memory);
        return NULL;
    }
    memory->hRmHandle = h;
    memory->size = size;
    memory->surfaceParams.layout = NvKmsSurfaceMemoryLayoutPitch;
    memory->isVidmem = NV_TRUE;
    memory->isContiguous = NV_TRUE;
    memory->noDisplayCaching = NV_TRUE;     /* the kernel writes it at any time */
    return memory;
}
