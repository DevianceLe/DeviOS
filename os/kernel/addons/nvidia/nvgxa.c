// SPDX-License-Identifier: MIT
/* nvgxa.c -- the add-on nvidia-gxa.ko: dv-compositor's fills and copies on an NVIDIA card's copy engine,
 * as gfxaccel's engine "nvidia-ce" (docs/gfxaccel.md, "NVIDIA"; the interface kernel/gfxaccel.h).
 *
 * THE WAY.  A client of NVIDIA's core inside the running nvidia.ko (nvdv_rmapi, as nvidia-desk.ko and nvidia-modeset do), made
 * the way nvidia-modeset makes its own push channels (nvidia-push-init.c, nvkms-difr.c, read, not copied): the classes the card
 * lists (GB20x: BLACKWELL_CHANNEL_GPFIFO_B with BLACKWELL_DMA_COPY_B; AD10x: AMPERE_CHANNEL_GPFIFO_A with AMPERE_DMA_COPY_B), one
 * copy engine that is not the graphics engine's and reads and writes the computer's memory, one block of card memory for the
 * GPFIFO, the semaphore and the methods, USERD beside it, the doorbell page.  A channel of a kernel client is privileged, so the
 * copies use physical addresses on both sides (COHERENT_SYSMEM): the composed scene (vga.c's back buffer) and gfxaccel's pool are
 * identity-mapped, contiguous RAM, and nothing of them is described to RM or mapped for the card.  The batches: nvgxa_eng.c.
 * Nothing here touches the display, the fans, the clocks or the power limit: the card draws nothing on screen, it copies.
 *
 * SAFE TO SHIP UNTRIED.  Before the engine is offered it runs a self-test (nvgxa_eng.c: fills and copies inside a scratch block,
 * read back by the CPU); a wrong dword or a batch that does not finish in 100 ms and it is not offered, and
 * /var/lib/devios/nvidia-gxa.failed says why (no later start tries it until that file is removed).  A batch that does not finish
 * later on: gfxaccel.c drops the engine, dv-compositor draws that batch again with the CPU before the frame is shown, and the
 * same file is written.  /var/lib/devios/nvidia-gxa.start is written before the channel is made and goes 60 s after the engine
 * was offered (or at an unload in order): while it is there a load does nothing ("the last start did not last").
 *
 * SWITCHES.  nvidia.accel=0 on the command line, or /etc/devios/nvidia-gxa.off: not started (dv-nvidia does not load it either).
 * dvsys gfxaccel off|on|check on|check off (gfxaccel.c) while it runs.  nvgxa.fake=1: the stand-in (guests without the card,
 * refused beside one), with nvgxa.fail=hang|fillline|pitch|chan for its faults.  /proc/driver/nvidia/gxa: the state.
 *
 * WHERE.  Every card in nvdv_cards.c (GB206, AD107) that shows the screen, beside nvidia-heads.ko or nvidia-desk.ko (other clients,
 * other channels). The Radeon) only with /etc/devios/nvidia-gxa.on: there that
 * chip is the one to compose (gfxaccel's engine of its own add-on), and the NVIDIA chip would be kept awake for it.  Never when
 * another graphics add-on has /dev/gfxaccel already (only one engine a machine). */
#include "nvgxa.h"
#include "nvgxa_eng.h"
#include "nvgxa_ce.h"
#include "gfxaccel.h"
#include "vfs.h"
#include "vga.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl0040.h"
#include "class/cl0070.h"
#include "class/cl50a0.h"
#include "class/cla06fsubch.h"
#include "class/clb0b5sw.h"
#include "class/clc361.h"
#include "class/clc46f.h"
#include "class/clc56f.h"
#include "class/clc661.h"
#include "class/clc7b5.h"
#include "class/clc86f.h"
#include "class/clc8b5.h"
#include "class/clc96f.h"
#include "class/clc9b5.h"
#include "class/clca6f.h"
#include "class/clcab5.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrl0080/ctrl0080gpu.h"
#include "ctrl/ctrla06f.h"
#include "ctrl/ctrlc36f.h"
#include "ctrl/ctrl906f.h"
#include "ctrl/ctrl2080/ctrl2080ce.h"

int nvdv_rmapi(void *ops) __attribute__((weak));        /* nvidia.ko's nvdv_kapi.c; 0 when it is not loaded */
int nvdv_ready(void) __attribute__((weak));

/* our names against NVIDIA's (clc7b5.h is AMPERE_DMA_COPY_B; A0B5 to CAB5 keep these fields where they are) */
_Static_assert(GXN_SUBCH == NVA06F_SUBCHANNEL_COPY_ENGINE, "subchannel");
_Static_assert(GXN_SET_OBJECT == NVC46F_SET_OBJECT, "SET_OBJECT");
_Static_assert(GXN_SET_SEMAPHORE_A == NVC7B5_SET_SEMAPHORE_A && GXN_SET_SEMAPHORE_B == NVC7B5_SET_SEMAPHORE_B &&
               GXN_SET_SEMAPHORE_PAYLOAD == NVC7B5_SET_SEMAPHORE_PAYLOAD, "semaphore");
_Static_assert(GXN_SET_SRC_PHYS_MODE == NVC7B5_SET_SRC_PHYS_MODE && GXN_SET_DST_PHYS_MODE == NVC7B5_SET_DST_PHYS_MODE, "phys mode");
_Static_assert(GXN_PHYS_COHERENT_SYSMEM == NVC7B5_SET_SRC_PHYS_MODE_TARGET_COHERENT_SYSMEM &&
               GXN_PHYS_COHERENT_SYSMEM == NVC7B5_SET_DST_PHYS_MODE_TARGET_COHERENT_SYSMEM &&
               GXN_PHYS_LOCAL_FB == NVC7B5_SET_DST_PHYS_MODE_TARGET_LOCAL_FB, "targets");
_Static_assert(GXN_LAUNCH_DMA == NVC7B5_LAUNCH_DMA && GXN_OFFSET_IN_UPPER == NVC7B5_OFFSET_IN_UPPER &&
               GXN_OFFSET_IN_LOWER == NVC7B5_OFFSET_IN_LOWER && GXN_OFFSET_OUT_UPPER == NVC7B5_OFFSET_OUT_UPPER &&
               GXN_OFFSET_OUT_LOWER == NVC7B5_OFFSET_OUT_LOWER && GXN_PITCH_IN == NVC7B5_PITCH_IN && GXN_PITCH_OUT == NVC7B5_PITCH_OUT &&
               GXN_LINE_LENGTH_IN == NVC7B5_LINE_LENGTH_IN && GXN_LINE_COUNT == NVC7B5_LINE_COUNT, "copy methods");
_Static_assert(GXN_SET_REMAP_CONST_A == NVC7B5_SET_REMAP_CONST_A && GXN_SET_REMAP_CONST_B == NVC7B5_SET_REMAP_CONST_B &&
               GXN_SET_REMAP_COMPONENTS == NVC7B5_SET_REMAP_COMPONENTS, "remap methods");
_Static_assert(GXN_REMAP_FILL32 == (DRF_DEF(C7B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) |
                                    DRF_DEF(C7B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _FOUR) |
                                    DRF_DEF(C7B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE)), "remap");
_Static_assert(GXN_L_PIPELINED == DRF_DEF(C7B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _PIPELINED) &&
               GXN_L_NON_PIPELINED == DRF_DEF(C7B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) &&
               GXN_L_FLUSH == DRF_DEF(C7B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) &&
               GXN_L_SEM_RELEASE == DRF_DEF(C7B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) &&
               GXN_L_SEM_RELEASE == DRF_DEF(C8B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_SEMAPHORE_NO_TIMESTAMP) &&
               GXN_L_SRC_PITCH == DRF_DEF(C7B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _PITCH) &&
               GXN_L_DST_PITCH == DRF_DEF(C7B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) &&
               GXN_L_MULTI_LINE == DRF_DEF(C7B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) &&
               GXN_L_REMAP == DRF_DEF(C7B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) &&
               GXN_L_SRC_PHYS == DRF_DEF(C7B5, _LAUNCH_DMA, _SRC_TYPE, _PHYSICAL) &&
               GXN_L_DST_PHYS == DRF_DEF(C7B5, _LAUNCH_DMA, _DST_TYPE, _PHYSICAL), "LAUNCH_DMA");
_Static_assert(GXN_L_PIPELINED == DRF_DEF(C8B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _PIPELINED) &&     /* Hopper's fields, which UVM uses on Blackwell */
               GXN_L_NON_PIPELINED == DRF_DEF(C8B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) &&
               GXN_L_FLUSH == DRF_DEF(C8B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) && DRF_DEF(C8B5, _LAUNCH_DMA, _FLUSH_TYPE, _SYS) == 0 &&
               GXN_L_SRC_PITCH == DRF_DEF(C8B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _PITCH) &&
               GXN_L_DST_PITCH == DRF_DEF(C8B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) &&
               GXN_L_MULTI_LINE == DRF_NUM(C8B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, 1) &&
               GXN_L_REMAP == DRF_DEF(C8B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) &&
               GXN_L_SRC_PHYS == DRF_DEF(C8B5, _LAUNCH_DMA, _SRC_TYPE, _PHYSICAL) &&
               GXN_L_DST_PHYS == DRF_DEF(C8B5, _LAUNCH_DMA, _DST_TYPE, _PHYSICAL) &&
               GXN_PHYS_COHERENT_SYSMEM == NVC8B5_SET_SRC_PHYS_MODE_TARGET_COHERENT_SYSMEM &&
               GXN_LAUNCH_DMA == NVC8B5_LAUNCH_DMA && GXN_OFFSET_IN_UPPER == NVC8B5_OFFSET_IN_UPPER && GXN_OFFSET_OUT_UPPER == NVC8B5_OFFSET_OUT_UPPER &&
               GXN_LINE_LENGTH_IN == NVC8B5_LINE_LENGTH_IN && GXN_SET_REMAP_CONST_B == NVC8B5_SET_REMAP_CONST_B &&
               GXN_SET_SEMAPHORE_A == NVC8B5_SET_SEMAPHORE_A && GXN_LAUNCH_DMA == NVCAB5_LAUNCH_DMA &&
               GXN_L_PIPELINED == DRF_DEF(CAB5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _PIPELINED), "LAUNCH_DMA (Hopper, Blackwell)");
/* NVIDIA's open headers of C8B5..CAB5 list only the methods UVM uses; PITCH_IN, PITCH_OUT and LINE_COUNT (multi-line copies) are those
 * of C5B5..C7B5 (0x410, 0x414, 0x41c, asserted above).  The self-test copies several lines with pitches: a card on which that is
 * not so refuses the engine before it is offered. */
_Static_assert(GXN_HDR(4, 0x300, 1) == (DRF_DEF(C46F, _DMA, _SEC_OP, _INC_METHOD) | DRF_NUM(C46F, _DMA, _METHOD_COUNT, 1) |
                                         DRF_NUM(C46F, _DMA, _METHOD_SUBCHANNEL, 4) | DRF_NUM(C46F, _DMA, _METHOD_ADDRESS, 0x300 >> 2)), "header");
_Static_assert(GXN_GP1(0x1234567890ull, 7) == (DRF_NUM(C86F, _GP_ENTRY1, _GET_HI, 0x12) | DRF_NUM(C86F, _GP_ENTRY1, _LENGTH, 7)), "GP entry");
_Static_assert(GXN_GP0_EXT_BASE(0x1abcd) == DRF_NUM(C86F, _GP_ENTRY0, _PB_EXTENDED_BASE_OPERAND, 0x1abcd) &&
               GXN_GP1_OP_EXT_BASE == NVC86F_GP_ENTRY1_OPCODE_SET_PB_SEGMENT_EXTENDED_BASE, "extended base");
_Static_assert(GXN_USERD_GPPUT * 4 == __builtin_offsetof(Nvc56fControl, GPPut) && GXN_USERD_GPGET * 4 == __builtin_offsetof(Nvc56fControl, GPGet) &&
               GXN_USERD_GPPUT * 4 == __builtin_offsetof(Nvca6fControl, GPPut), "USERD");
_Static_assert(GXN_DOORBELL_OFF == NVC361_NOTIFY_CHANNEL_PENDING, "doorbell");

#define OFF_FILE  "/etc/devios/nvidia-gxa.off"
#define ON_FILE   "/etc/devios/nvidia-gxa.on"     /* a laptop whose screen another chip shows: only with this */
#define TRY_FILE  "/etc/devios/nvidia-gxa.try"    /* for tries on a card only: "plc=0" (no DISABLE_PLC), "lines" (a fill one line a launch) */
#define MARK      "/var/lib/devios/nvidia-gxa.start"
#define FAILED    "/var/lib/devios/nvidia-gxa.failed"
#define LAST_S    60u
#define POOL_MAX  (24u << 20)
#define POOL_BIG  (128u << 20)          /* with a canvas of several screens (gfxaccel.c): its wallpaper fits too */

#define CTL_SIZE    0x10000u            /* one block of card memory: */
#define CTL_GPFIFO  0x1000u             /*   the GPFIFO (512 entries) */
#define CTL_SEM     0x2000u             /*   the semaphore */
#define CTL_PB      0x4000u             /*   the methods (48 KiB) */
#define GP_ENTRIES  512u

enum { H_DEV = 0x67786e01, H_SUB, H_VAS, H_CTL, H_CTL_VA, H_USERD, H_CHAN, H_CE, H_UM, H_ERR };

struct mem { NvHandle h; uint64_t size; void *cpu; };

static struct {
    struct module *self;
    int fake;
    char fail[16];
    NvHandle cl;
    const char *card;
    uint32_t chan_cls, ce_cls, um_cls, engine;
    int ce_idx, ext;
    struct mem ctl, userd, err;         /* err: the channel's error notifier (RM writes what ended the channel there) */
    uint64_t va;
    volatile uint32_t *um;
    int up, registered, marked, failed_noted;
    uint64_t pool_pa;
    uint32_t pool_bytes;
    uint64_t scn_pa;                   /* the device's scene (gfxaccel.c, several screens), 0: the core's back buffer */
    uint32_t scn_bytes;
    uint64_t registered_at, test_us;
    char state[48], why[160];
} N = { .state = "starting" };

static struct gxn G;

/* ------------------------------------------------------------ RM */
static int rmop(nvidia_kernel_rmapi_ops_t *o)
{
    if (N.fake) return gxf_rmapi(o);
    if (!nvdv_rmapi) return -ENODEV;
    return nvdv_rmapi(o);
}

static NV_STATUS rm_alloc(NvHandle parent, NvHandle h, NvU32 cls, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = N.cl;
    o.params.alloc.hObjectParent = parent;
    o.params.alloc.hObjectNew = h;
    o.params.alloc.hClass = cls;
    o.params.alloc.pAllocParms = NV_PTR_TO_NvP64(p);
    o.params.alloc.paramsSize = n;
    return rmop(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.alloc.status;
}

static NV_STATUS rm_ctrl(NvHandle obj, NvU32 cmd, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_CONTROL;
    o.params.control.hClient = N.cl;
    o.params.control.hObject = obj;
    o.params.control.cmd = cmd;
    o.params.control.params = NV_PTR_TO_NvP64(p);
    o.params.control.paramsSize = n;
    return rmop(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.control.status;
}

static void rm_free(NvHandle parent, NvHandle obj)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = N.cl;
    o.params.free.hObjectParent = parent;
    o.params.free.hObjectOld = obj;
    rmop(&o);
}

static NV_STATUS rm_map_fl(NvHandle dev, NvHandle mem, uint64_t len, void **cpu, NvU32 flags)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY;
    o.params.mapMemory.hClient = N.cl;
    o.params.mapMemory.hDevice = dev;
    o.params.mapMemory.hMemory = mem;
    o.params.mapMemory.length = len;
    o.params.mapMemory.flags = flags;
    if (rmop(&o)) return NV_ERR_OPERATING_SYSTEM;
    *cpu = NvP64_VALUE(o.params.mapMemory.pLinearAddress);
    return o.params.mapMemory.status;
}
static NV_STATUS rm_map(NvHandle dev, NvHandle mem, uint64_t len, void **cpu) { return rm_map_fl(dev, mem, len, cpu, 0); }

static void rm_unmap(NvHandle dev, NvHandle mem, void *cpu)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_UNMAP_MEMORY;
    o.params.unmapMemory.hClient = N.cl;
    o.params.unmapMemory.hDevice = dev;
    o.params.unmapMemory.hMemory = mem;
    o.params.unmapMemory.pLinearAddress = NV_PTR_TO_NvP64(cpu);
    rmop(&o);
}

static int failed(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int failed(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(N.why, sizeof N.why, fmt, ap);
    va_end(ap);
    DLOG(KLOG_ERR, "not started: %s; dv-compositor composes with the CPU", N.why);
    strlcpy(N.state, "not started", sizeof N.state);
    return -EIO;
}

/* card memory for the channel (as nvidia-push allocates USERD: video memory, 4 KiB pages, uncached, kept across power changes),
 * mapped for the CPU through BAR1 */
static int mem_card(struct mem *m, NvHandle h, uint64_t size)
{
    NV_MEMORY_ALLOCATION_PARAMS p;
    memset(&p, 0, sizeof p);
    p.owner = 0x67786e65;              /* "gxne" */
    p.type = NVOS32_TYPE_DMA;
    p.flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE | NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM;
    p.alignment = 4096;
    p.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) |
             DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) | DRF_DEF(OS32, _ATTR, _COHERENCY, _UNCACHED);
    p.attr2 = DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO);   /* the CPU writes the methods and reads the semaphore through BAR1 (as nvidia-desk) */
    p.size = size;
    NV_STATUS s = rm_alloc(H_DEV, h, NV01_MEMORY_LOCAL_USER, &p, sizeof p);
    if (s) { DLOG(KLOG_ERR, "card memory of %llu KiB: status 0x%x", (unsigned long long)(size >> 10), s); return -ENOMEM; }
    m->h = h;
    m->size = size;
    if ((s = rm_map(H_SUB, h, size, &m->cpu)) || !m->cpu) {
        DLOG(KLOG_ERR, "mapping card memory for the CPU: status 0x%x", s);
        m->cpu = 0;
        return -EIO;
    }
    memset(m->cpu, 0, (size_t)size);
    return 0;
}

static void mem_drop(struct mem *m)
{
    if (m->cpu) rm_unmap(H_SUB, m->h, m->cpu);
    if (m->h) rm_free(H_DEV, m->h);
    memset(m, 0, sizeof *m);
}

/* the first class of want[] that the card lists (nvidia-push's way: the newest it knows first) */
static uint32_t pick(const NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *cl, const uint32_t *want, int n)
{
    for (int i = 0; i < n; i++)
        for (NvU32 j = 0; j < cl->numClasses && j < NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE; j++)
            if (cl->classList[j] == want[i]) return want[i];
    return 0;
}

static void wmb_(void) { __asm__ volatile ("sfence; mfence" ::: "memory"); }
static void poll_(void) { if (N.fake) gxf_tick(); else __asm__ volatile ("pause"); }
static uint64_t now_(void) { return clock_us(); }

static int st_chan(void)
{
    NvHandle cl = 0;
    NV_STATUS s;
    if (rm_alloc(0, 0, NV01_ROOT, &cl, sizeof cl) || !cl) return failed("no client of NVIDIA's core");
    N.cl = cl;
    NV0080_ALLOC_PARAMETERS dp;
    memset(&dp, 0, sizeof dp);
    NV2080_ALLOC_PARAMETERS sp;
    memset(&sp, 0, sizeof sp);
    if ((s = rm_alloc(N.cl, H_DEV, NV01_DEVICE_0, &dp, sizeof dp))) return failed("device: status 0x%x", s);
    if ((s = rm_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &sp, sizeof sp))) return failed("subdevice: status 0x%x", s);

    static NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS cls;
    memset(&cls, 0, sizeof cls);
    if ((s = rm_ctrl(H_DEV, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &cls, sizeof cls))) return failed("the card's classes: status 0x%x", s);
    static const uint32_t chans[] = { BLACKWELL_CHANNEL_GPFIFO_B, BLACKWELL_CHANNEL_GPFIFO_A, HOPPER_CHANNEL_GPFIFO_A, AMPERE_CHANNEL_GPFIFO_A };
    static const uint32_t copies[] = { BLACKWELL_DMA_COPY_B, BLACKWELL_DMA_COPY_A, HOPPER_DMA_COPY_A, AMPERE_DMA_COPY_B };
    static const uint32_t ums[] = { HOPPER_USERMODE_A, VOLTA_USERMODE_A };
    N.chan_cls = pick(&cls, chans, 4);
    N.ce_cls = pick(&cls, copies, 4);
    N.um_cls = pick(&cls, ums, 2);
    if (!N.chan_cls || !N.ce_cls || !N.um_cls)
        return failed("the card lists none of the classes this add-on speaks (channel %04x, copy %04x, doorbell %04x)", N.chan_cls, N.ce_cls, N.um_cls);
    N.ext = N.chan_cls != AMPERE_CHANNEL_GPFIFO_A;     /* Hopper and later: the push buffer's address above 40 bits needs the extended base */

    /* the copy engine: not the graphics engine's, reads and writes the computer's memory (nvidia-modeset's DIFR chooses so) */
    for (int pass = 0; pass < 2 && !N.engine; pass++)
        for (uint32_t i = 0; i < NV2080_ENGINE_TYPE_COPY_SIZE && !N.engine; i++) {
            NV2080_CTRL_CE_GET_CAPS_V2_PARAMS c;
            memset(&c, 0, sizeof c);
            c.ceEngineType = NV2080_ENGINE_TYPE_COPY(i);
            if (rm_ctrl(H_SUB, NV2080_CTRL_CMD_CE_GET_CAPS_V2, &c, sizeof c)) continue;
            if (NV2080_CTRL_CE_GET_CAP(c.capsTbl, NV2080_CTRL_CE_CAPS_CE_GRCE)) continue;
            if (!pass && (!NV2080_CTRL_CE_GET_CAP(c.capsTbl, NV2080_CTRL_CE_CAPS_CE_SYSMEM_READ) ||
                          !NV2080_CTRL_CE_GET_CAP(c.capsTbl, NV2080_CTRL_CE_CAPS_CE_SYSMEM_WRITE))) continue;
            N.engine = NV2080_ENGINE_TYPE_COPY(i);
            N.ce_idx = (int)i;
        }
    if (!N.engine) return failed("no copy engine of its own");
    if (!strcmp(N.fail, "chan")) return failed("deliberate failure (nvgxa.fail=chan)");

    NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS vs;            /* the client's address space (nvkms-rm.c AllocGpuVASpace) */
    memset(&vs, 0, sizeof vs);
    if ((s = rm_alloc(H_DEV, H_VAS, NV01_MEMORY_VIRTUAL, &vs, sizeof vs))) return failed("an address space: status 0x%x", s);
    if (mem_card(&N.ctl, H_CTL, CTL_SIZE) || mem_card(&N.userd, H_USERD, 4096) || mem_card(&N.err, H_ERR, 4096))
        return failed("no card memory for the channel");
    NV_MEMORY_ALLOCATION_PARAMS va;                    /* its addresses, naturally aligned: never across a 40-bit line */
    memset(&va, 0, sizeof va);
    va.owner = 0x67786e65;
    va.type = NVOS32_TYPE_DMA;
    va.flags = NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED | NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
    va.alignment = CTL_SIZE;
    va.size = CTL_SIZE;
    if ((s = rm_alloc(H_DEV, H_CTL_VA, NV50_MEMORY_VIRTUAL, &va, sizeof va))) return failed("addresses for the channel: status 0x%x", s);
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY_DMA;
    o.params.mapMemoryDma.hClient = N.cl;
    o.params.mapMemoryDma.hDevice = H_DEV;
    o.params.mapMemoryDma.hDma = H_CTL_VA;
    o.params.mapMemoryDma.hMemory = H_CTL;
    o.params.mapMemoryDma.length = CTL_SIZE;
    if (rmop(&o) || o.params.mapMemoryDma.status) return failed("the channel's memory for the card: status 0x%x", o.params.mapMemoryDma.status);
    N.va = o.params.mapMemoryDma.dmaOffset;
    if ((N.va & (CTL_SIZE - 1)) || (N.va >> 40) != ((N.va + CTL_SIZE - 1) >> 40)) return failed("the channel's addresses %llx cross a line", (unsigned long long)N.va);
    if (!N.ext && (N.va >> 40)) return failed("the channel's addresses %llx are above 40 bits", (unsigned long long)N.va);

    static NV_CHANNEL_ALLOC_PARAMS cp;
    memset(&cp, 0, sizeof cp);
    cp.hObjectBuffer = H_VAS;
    cp.hObjectError = H_ERR;                           /* as UVM and nvidia-push: RM notes there why it ended the channel */
    cp.gpFifoOffset = N.va + CTL_GPFIFO;
    cp.gpFifoEntries = GP_ENTRIES;
    cp.hUserdMemory[0] = H_USERD;
    cp.userdOffset[0] = 0;
    cp.engineType = N.engine;
    if ((s = rm_alloc(H_DEV, H_CHAN, N.chan_cls, &cp, sizeof cp))) return failed("the channel %04x: status 0x%x", N.chan_cls, s);
    /* the order of UVM's channels (nv_gpu_ops.c channelAllocate, engineAllocate), which run on these cards: bind, the engine's
     * object, the doorbell and its token, and only then schedule. Bind, schedule,
     * object; the self-test's batch never ran: GPGet 0.) */
    NVA06F_CTRL_BIND_PARAMS b;
    memset(&b, 0, sizeof b);
    b.engineType = N.engine;
    if ((s = rm_ctrl(H_CHAN, NVA06F_CTRL_CMD_BIND, &b, sizeof b))) return failed("the channel on copy engine %d: status 0x%x", N.ce_idx, s);
    NVB0B5_ALLOCATION_PARAMETERS ce;
    memset(&ce, 0, sizeof ce);
    ce.version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1;
    ce.engineType = N.engine;
    if ((s = rm_alloc(H_CHAN, H_CE, N.ce_cls, &ce, sizeof ce))) return failed("the copy object %04x: status 0x%x", N.ce_cls, s);
    NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS ci;
    memset(&ci, 0, sizeof ci);
    ci.hObject = H_CE;
    if ((s = rm_ctrl(H_CHAN, NV906F_CTRL_GET_CLASS_ENGINEID, &ci, sizeof ci))) return failed("the copy object's id: status 0x%x", s);
    NV_HOPPER_USERMODE_A_PARAMS um;                    /* Hopper and later: the doorbell through BAR1 (nvidia-push); before: no parameters */
    memset(&um, 0, sizeof um);
    um.bBar1Mapping = NV_TRUE;
    if ((s = rm_alloc(H_SUB, H_UM, N.um_cls, N.um_cls == HOPPER_USERMODE_A ? &um : 0, N.um_cls == HOPPER_USERMODE_A ? sizeof um : 0)))
        return failed("the doorbell page %04x: status 0x%x", N.um_cls, s);
    void *dp2 = 0;                                     /* write-only, as UVM maps it (gpuDeviceMapUsermodeRegion) */
    if ((s = rm_map_fl(H_SUB, H_UM, NVC361_NV_USERMODE__SIZE, &dp2, DRF_DEF(OS33, _FLAGS, _ACCESS, _WRITE_ONLY))) || !dp2)
        return failed("mapping the doorbell page: status 0x%x", s);
    N.um = dp2;
    NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS tk;
    memset(&tk, 0, sizeof tk);
    if ((s = rm_ctrl(H_CHAN, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &tk, sizeof tk))) return failed("the doorbell token: status 0x%x", s);
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS sc;
    memset(&sc, 0, sizeof sc);
    sc.bEnable = NV_TRUE;
    if ((s = rm_ctrl(H_CHAN, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sc, sizeof sc))) return failed("scheduling the channel: status 0x%x", s);
    DLOG(KLOG_INFO, "channel %04x on copy engine %d: doorbell token %08x, USERD and the error notifier in card memory", N.chan_cls, N.ce_idx,
         tk.workSubmitToken);

    memset(&G, 0, sizeof G);
    G.pb = (volatile uint32_t *)((uint8_t *)N.ctl.cpu + CTL_PB);
    G.pb_va = N.va + CTL_PB;
    G.pb_bytes = CTL_SIZE - CTL_PB - 64u;
    G.gpfifo = (volatile uint32_t *)((uint8_t *)N.ctl.cpu + CTL_GPFIFO);
    G.gp_entries = GP_ENTRIES;
    G.userd = (volatile uint32_t *)N.userd.cpu;
    G.doorbell = (volatile uint32_t *)((uint8_t *)N.um + GXN_DOORBELL_OFF);
    G.token = tk.workSubmitToken;
    G.sem = (volatile uint32_t *)((uint8_t *)N.ctl.cpu + CTL_SEM);
    G.sem_va = N.va + CTL_SEM;
    G.set_obj = ci.classEngineID;
    G.ext_base = N.ext && (G.pb_va >> 40) != 0;
    G.plc = N.ce_cls >= 0xc5b5u ? GXN_L_DISABLE_PLC : 0;             /* TURING_DMA_COPY_A on, as UVM's and RM's own launches */
    char *t = 0;
    size_t tn = 0;
    if (!vfs_read_all(TRY_FILE, (void **)&t, &tn, 256) && t) {
        if (strstr(t, "plc=0")) G.plc = 0;
        if (strstr(t, "lines")) G.fill_lines = 1;
        DLOG(KLOG_WARN, "%s: a try (plc %s, fills %s)", TRY_FILE, G.plc ? "off" : "on", G.fill_lines ? "one line a launch" : "multi-line");
        kmfree(t);
    }
    G.poll = poll_;
    G.now_us = now_;
    G.wmb = wmb_;
    *G.sem = 0;
    wmb_();
    N.up = 1;
    DLOG(KLOG_INFO, "copy engine %d (%04x) on channel %04x, doorbell %04x, its methods at %llx of the card's addresses%s", N.ce_idx, N.ce_cls,
         N.chan_cls, N.um_cls, (unsigned long long)G.pb_va, G.ext_base ? " (above 1 TiB: extended base)" : "");
    return 0;
}

static void st_close(void)
{
    N.up = 0;
    if (!N.cl) return;
    if (N.um) rm_unmap(H_SUB, H_UM, (void *)N.um);
    N.um = 0;
    rm_free(H_SUB, H_UM);
    rm_free(H_CHAN, H_CE);
    rm_free(H_DEV, H_CHAN);
    if (N.va) {
        nvidia_kernel_rmapi_ops_t o;
        memset(&o, 0, sizeof o);
        o.op = NV04_UNMAP_MEMORY_DMA;
        o.params.unmapMemoryDma.hClient = N.cl;
        o.params.unmapMemoryDma.hDevice = H_DEV;
        o.params.unmapMemoryDma.hDma = H_CTL_VA;
        o.params.unmapMemoryDma.hMemory = H_CTL;
        o.params.unmapMemoryDma.dmaOffset = N.va;
        rmop(&o);
        N.va = 0;
    }
    rm_free(H_DEV, H_CTL_VA);
    mem_drop(&N.err);
    mem_drop(&N.userd);
    mem_drop(&N.ctl);
    rm_free(H_DEV, H_VAS);
    nvidia_kernel_rmapi_ops_t o;                      /* the client, and everything still in it */
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = N.cl;
    o.params.free.hObjectOld = N.cl;
    rmop(&o);
    N.cl = 0;
}

/* what RM wrote into the channel's error notifier (NvNotification: timestamp, info32, info16, status), and the doorbell's side:
 * the line the next try needs.  NVIDIA's core also logs an "Xid" line of its own when it ends a channel. */
static void err_note(void)
{
    if (!N.err.cpu) return;
    const volatile uint32_t *e = (const volatile uint32_t *)N.err.cpu;
    char t[200];
    int n = 0;
    for (int i = 0; i < 4 && n < (int)sizeof t - 40; i++) {
        uint32_t info32 = e[i * 4 + 2], w3 = e[i * 4 + 3];
        if (!info32 && !w3) continue;
        n += ksnprintf(t + n, sizeof t - (size_t)n, " [%d] info32 %u info16 %u status %04x", i, info32, w3 & 0xffffu, w3 >> 16);
    }
    DLOG(KLOG_WARN, "the channel's error notifier:%s; GP_PUT read back %u, doorbell rung again %llu times; see also 'dmesg | grep Xid'",
         n ? t : " empty (RM did not end the channel)", G.put_read, (unsigned long long)G.rerung);
}

/* ------------------------------------------------------------ the engine for gfxaccel.c */
/* a rectangle of a surface as a physical address and a pitch in bytes; -1 when it is not inside its memory (gfxaccel.c checked
 * it already; this is the last look before the card writes there) */
static int where(const struct gxa_surf *s, int x, int y, int w, int h, uint64_t *pa, uint32_t *pitch)
{
    uint64_t base, size;
    if (s->mem == GXA_SCENE && N.scn_pa) {      /* dv-compositor's canvas of several screens: s->pitch is its width */
        base = N.scn_pa;
        size = N.scn_bytes;
        *pitch = s->pitch * 4u;
    } else if (s->mem == GXA_SCENE) {
        base = (uint64_t)(uintptr_t)vga_backbuf();
        size = (uint64_t)vga_w * (uint64_t)vga_h * 4u;
        *pitch = (uint32_t)vga_w * 4u;
    } else if (s->mem == GXA_POOL && N.pool_pa) {
        base = N.pool_pa + s->off;
        size = s->off < N.pool_bytes ? N.pool_bytes - s->off : 0;
        *pitch = s->pitch * 4u;
    } else return -1;
    if (x < 0 || y < 0 || w <= 0 || h <= 0) return -1;
    uint64_t a = (uint64_t)y * *pitch + (uint64_t)x * 4u, e = a + (uint64_t)(h - 1) * *pitch + (uint64_t)w * 4u;
    if (e > size || (uint64_t)x * 4u + (uint64_t)w * 4u > *pitch) return -1;
    *pa = base + a;
    return 0;
}

static int e_map_pool(void *pool, uint32_t bytes)
{
    if (G.down || !N.up || ((uintptr_t)pool & 4095)) return -1;
    N.pool_pa = (uint64_t)(uintptr_t)pool;              /* identity-mapped, contiguous (gfxaccel.c: kmalloc) */
    N.pool_bytes = bytes;
    if (N.fake) gxf_allow(N.pool_pa, bytes);
    return 0;
}

static void e_unmap_pool(void) { N.pool_pa = 0; N.pool_bytes = 0; }

static int e_map_scene(void *scene, uint32_t bytes)
{
    if (G.down || !N.up || ((uintptr_t)scene & 4095)) return -1;
    N.scn_pa = (uint64_t)(uintptr_t)scene;             /* identity-mapped, contiguous; the engine addresses it physically */
    N.scn_bytes = bytes;
    if (N.fake) gxf_allow(N.scn_pa, bytes);
    return 0;
}

static void e_unmap_scene(void) { N.scn_pa = 0; N.scn_bytes = 0; }

static int e_fill(const struct gxa_surf *d, int x, int y, int w, int h, uint32_t color)
{
    uint64_t a;
    uint32_t p;
    if (where(d, x, y, w, h, &a, &p)) return -1;
    return gxn_fill(&G, a, p, (uint32_t)w, (uint32_t)h, color);
}

static int e_copy(const struct gxa_surf *d, int dx, int dy, const struct gxa_surf *s, int sx, int sy, int w, int h)
{
    uint64_t da, sa;
    uint32_t dp, sp;
    if (where(d, dx, dy, w, h, &da, &dp) || where(s, sx, sy, w, h, &sa, &sp)) return -1;
    return gxn_copy(&G, da, dp, sa, sp, (uint32_t)w * 4u, (uint32_t)h);
}

static int e_kick(void) { return gxn_kick(&G); }

static int e_wait(void)
{
    if (gxn_wait(&G, GXN_WAIT_US) == 0) return 0;
    err_note();
    DLOG(KLOG_ERR, "a batch of the compositor's (kick %llu): %s; the CPU composes from now on", (unsigned long long)G.kicks, G.why);
    strlcpy(N.state, "failed in use", sizeof N.state);
    return -1;
}

static const struct gxa_engine nv_engine = {
    .name = "nvidia-ce",
    .caps = GXA_CAP_FILL | GXA_CAP_COPY | GXA_CAP_ASYNC,
    .pool_max = POOL_MAX,
    .map_pool = e_map_pool, .unmap_pool = e_unmap_pool,
    .fill = e_fill, .copy = e_copy, .kick = e_kick, .wait = e_wait,
    .map_scene = e_map_scene, .unmap_scene = e_unmap_scene,
    .pool_big = POOL_BIG,
};

#include "../gpu/gfxaccel.c"

/* ------------------------------------------------------------ the start */
static void note_failed(const char *why)
{
    char t[200];
    int n = ksnprintf(t, sizeof t, "%s\n", why);
    vfs_mkdir_p("/var/lib/devios", 0755);
    if (vfs_write_all(FAILED, t, (size_t)n)) DLOG(KLOG_WARN, "%s cannot be written", FAILED);
}

static void up_task(void *arg)
{
    (void)arg;
    vfs_mkdir_p("/var/lib/devios", 0755);
    if (vfs_write_all(MARK, "nvidia-gxa was started\n", 23)) { failed("%s cannot be written", MARK); return; }
    N.marked = 1;
    if (st_chan()) {
        st_close();
        vfs_unlink(MARK);                               /* RM said no, in order: nothing was sent to the card */
        N.marked = 0;
        return;
    }
    if (N.fake && N.fail[0]) gxf_fault(N.fail);
    void *raw = kmalloc(GXN_TEST_BYTES + 4096);
    if (!raw) { failed("no memory for the self-test"); st_close(); vfs_unlink(MARK); N.marked = 0; return; }
    uint32_t *x = (uint32_t *)(((uintptr_t)raw + 4095) & ~(uintptr_t)4095);
    if (N.fake) gxf_allow((uint64_t)(uintptr_t)x, GXN_TEST_BYTES);
    char why[120];
    uint64_t t0 = clock_us();
    int r = gxn_selftest(&G, x, (uint64_t)(uintptr_t)x, GXN_TEST_BYTES, why, sizeof why);
    N.test_us = clock_us() - t0;
    if (r) {
        err_note();
        failed("the self-test: %s", why);
        note_failed(N.why);
        if (G.down) DLOG(KLOG_WARN, "the self-test's batch may still run: its %u KiB stay the card's", GXN_TEST_BYTES >> 10);
        else kmfree(raw);
        st_close();
        vfs_unlink(MARK);
        N.marked = 0;
        DLOG(KLOG_WARN, "%s keeps it off at every start until it is removed", FAILED);
        return;
    }
    kmfree(raw);
    DLOG(KLOG_INFO, "self-test passed in %llu us: fills (%s) and copies inside a scratch block read back right",
         (unsigned long long)N.test_us, G.fill_lines ? "one line a launch: multi-line fills read back wrong" : "multi-line");
    struct vfs_stat st;
    if (!vfs_stat(GXA_DEV, &st)) { failed("another graphics add-on made %s meanwhile (one engine a machine)", GXA_DEV); st_close(); vfs_unlink(MARK); N.marked = 0; return; }
    if ((r = gxa_register(&nv_engine, N.self))) { failed("gfxaccel did not take the engine (%d)", r); st_close(); vfs_unlink(MARK); N.marked = 0; return; }
    N.registered = 1;
    N.registered_at = clock_us();
    strlcpy(N.state, "offered", sizeof N.state);
}

/* 60 s with the engine offered: the mark goes; an engine that failed in use is noted for the next starts */
static int poller(void *arg)
{
    (void)arg;
    if (N.fake) gxf_tick();
    if (N.marked && N.registered && !G.down && clock_us() - N.registered_at > LAST_S * 1000000ull) {
        vfs_unlink(MARK);
        N.marked = 0;
        DLOG(KLOG_INFO, "offered for %u s: it lasted (%llu batches, %llu ops, the longest wait %llu us)", LAST_S, (unsigned long long)G.kicks,
             (unsigned long long)G.ops, (unsigned long long)G.wait_max_us);
    }
    if (G.down && N.registered && !N.failed_noted) {
        N.failed_noted = 1;
        char t[160];
        ksnprintf(t, sizeof t, "failed in use: %s", G.why);
        note_failed(t);
        if (N.marked) { vfs_unlink(MARK); N.marked = 0; }
    }
    return 0;
}

/* ------------------------------------------------------------ /proc/driver/nvidia/gxa */
static void n_text(struct ptext *t)
{
    ptext_printf(t, "state %s%s\n", N.state, N.fake ? " (stand-in)" : "");
    if (N.why[0]) ptext_printf(t, "why %s\n", N.why);
    ptext_printf(t, "card %s\n", N.card ? N.card : "-");
    ptext_printf(t, "classes channel %04x copy %04x doorbell %04x engine %d va %llx ext %d\n", N.chan_cls, N.ce_cls, N.um_cls,
                 N.engine ? N.ce_idx : -1, (unsigned long long)G.pb_va, G.ext_base);
    ptext_printf(t, "selftest_us %llu fill %s plc %s\n", (unsigned long long)N.test_us, G.fill_lines ? "lines" : "multi-line",
                 G.plc ? "disabled" : "the engine's");
    ptext_printf(t, "down %d kicks %llu ops %llu fills %llu copies %llu bytes %llu nonpipelined %llu refused %llu\n", G.down,
                 (unsigned long long)G.kicks, (unsigned long long)G.ops, (unsigned long long)G.fills, (unsigned long long)G.copies,
                 (unsigned long long)G.bytes, (unsigned long long)G.nonpipe, (unsigned long long)G.refused);
    ptext_printf(t, "wait_max_us %llu wait_avg_us %llu rerung %llu\n", (unsigned long long)G.wait_max_us,
                 (unsigned long long)(G.kicks ? G.wait_sum_us / G.kicks : 0), (unsigned long long)G.rerung);
    if (G.down) ptext_printf(t, "failure %s\n", G.why);
    if (N.fake) gxf_text(t);
}
static struct ptext_file n_file = { "/proc/driver/nvidia/gxa", n_text, 0, 0, 0 };

/* ------------------------------------------------------------ the add-on */
static const struct pci_dev *nv_card(const struct nvcard **row)
{
    const struct pci_dev *d = 0;
    const struct nvcard *c = 0;
    for (int i = 0; i < pci_count() && !c; i++) {
        const struct pci_dev *p = pci_get(i);
        if (!p || p->vendor != 0x10de || p->class_code != 3) continue;
        if (!d) d = p;
        if ((c = nvcard_find(p->vendor, p->device, p->subsys_vendor, p->subsys_id))) d = p;
    }
    if (row) *row = c;
    return d;
}

static int gxn_init(struct module *self)
{
    N.self = self;
    N.fake = kcmdline_int("nvgxa.fake", 0) == 1;
    const char *f = kcmdline_get("nvgxa.fail");
    if (f) strlcpy(N.fail, f, sizeof N.fail);
    struct vfs_stat st;
    if (!kcmdline_int("nvidia.accel", 1)) { DLOG(KLOG_INFO, "off (nvidia.accel=0): dv-compositor composes with the CPU"); return -ENODEV; }
    if (!vfs_stat(OFF_FILE, &st)) { DLOG(KLOG_INFO, "off: %s is there", OFF_FILE); return -ENODEV; }
    const struct nvcard *row = 0;
    const struct pci_dev *card = nv_card(&row);
    if (N.fake && card) { DLOG(KLOG_ERR, "nvgxa.fake=1 beside a real NVIDIA card: refused"); return -EPERM; }
    if (!N.fake) {
        if (!card) { DLOG(KLOG_INFO, "no NVIDIA card here: nothing done"); return -ENODEV; }
        if (!row) { DLOG(KLOG_INFO, "10de:%04x is not a card DeviOS knows: nothing done", card->device); return -ENODEV; }
        uint64_t fb = (uint64_t)(uintptr_t)vga_fb();      /* nvidia-heads' test: whose framebuffer the firmware's picture is */
        if (!(card->bar_size[1] && fb >= card->bar[1] && fb < card->bar[1] + card->bar_size[1]) && vfs_stat(ON_FILE, &st)) {
            DLOG(KLOG_INFO, "the screen is shown by another graphics chip, not the %s, and %s is not there: nothing done (that chip composes, or the CPU)",
                 row->name, ON_FILE);
            return -ENODEV;
        }
        if (!nvdv_ready || !nvdv_rmapi || !nvdv_ready()) { DLOG(KLOG_NOTICE, "nvidia.ko is not at step 11: nothing done"); return -ENODEV; }
        N.card = row->name;
    } else N.card = "the stand-in";
    if (!vfs_stat(GXA_DEV, &st)) { DLOG(KLOG_INFO, "another graphics add-on has %s already (one engine a machine): nothing done", GXA_DEV); return -ENODEV; }
    char *t = 0;
    size_t n = 0;
    if (!vfs_read_all(FAILED, (void **)&t, &n, 512)) {
        if (t && n) { char *e = memchr(t, '\n', n); if (e) *e = 0; }      /* vfs_read_all ends it with a NUL */
        DLOG(KLOG_WARN, "left off: an earlier start failed (%s); remove %s to try again", t && n ? t : "no reason written", FAILED);
        if (t) kmfree(t);
        return -EBUSY;
    }
    if (!vfs_stat(MARK, &st)) {
        DLOG(KLOG_WARN, "the last start did not last (%s is there): left off; remove it to try again", MARK);
        return -EBUSY;
    }
    if (N.fake && gxf_start()) return -ENOMEM;
    ptext_add(&n_file, self);
    mod_poller_add(self, poller, 0);
    DLOG(KLOG_INFO, "the compositor's copies on the %s's copy engine%s: starting", N.card, N.fake ? " (stand-in)" : "");
    int r = mod_task_spawn(self, "nv-gxa", up_task, 0, 64 * 1024);
    return r < 0 ? r : 0;
}

static void gxn_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    gxa_exit();                                         /* the engine first: gfxaccel.c waits for a batch in flight */
    N.registered = 0;
    st_close();
    if (N.marked && !G.down) { vfs_unlink(MARK); N.marked = 0; }
    if (N.fake) gxf_stop();
    DLOG(KLOG_INFO, "stopped (%llu batches, %llu ops)", (unsigned long long)G.kicks, (unsigned long long)G.ops);
}

MOD_INFO_BEGIN("nvidia-gxa", "1.0", "the compositor's copies on the NVIDIA copy engine")
    .depends = "",
    .init = gxn_init, .exit = gxn_exit,
MOD_INFO_END
