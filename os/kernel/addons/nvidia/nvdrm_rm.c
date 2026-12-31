// SPDX-License-Identifier: MIT
/* nvdrm_rm.c -- nvdrm: what nvidia-drm.ko asks of NVIDIA's core, through nvidia.ko's nvdv_rmapi (the way nvidia-gxa
 * and nvidia-modeset reach it).  One client for every program: memory objects belong to its device, so a buffer handed from one
 * program to another (dma-buf) is the same object mapped into a second address space.
 *
 * The objects follow what NVIDIA's own drivers make (read, not copied): UVM's channels (nv_gpu_ops.c: a channel group with the
 * program's address space, a channel in it with USERD and an error notifier of its own, the engine objects, the doorbell token,
 * then schedule), nvidia-push's virtual allocations and mappings (a virtual object at the address, the memory mapped at its
 * start), RM's own OS descriptors for memory of the computer's (NV01_MEMORY_SYSTEM_OS_DESCRIPTOR, physical address: kernel
 * clients only). */
#include "nvdrm.h"
#include "uproc.h"
#include "mem.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl0040.h"
#include "class/cl0070.h"
#include "class/cl0071.h"
#include "class/cl50a0.h"
#include "class/cl90f1.h"
#include "class/cla06c.h"
#include "class/clc361.h"
#include "class/clc56f.h"
#include "class/clc661.h"
#include "class/clc86f.h"
#include "class/clc96f.h"
#include "class/clca6f.h"
#include "class/clb0b5sw.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrl0080/ctrl0080gpu.h"
#include "ctrl/ctrl2080/ctrl2080mc.h"
#include "ctrl/ctrl2080/ctrl2080fb.h"
#include "ctrl/ctrl2080/ctrl2080gr.h"
#include "ctrl/ctrl2080/ctrl2080ce.h"
#include "ctrl/ctrl2080/ctrl2080tmr.h"
#include "ctrl/ctrla06f.h"
#include "ctrl/ctrlc36f.h"


/* bit 31 of a channel's internalFlags: a program's channel, with a user's privilege (userchan.patch).  Without it RM gives a kernel
 * client's channel kernel privilege, and a program's push buffer could copy any physical memory with the copy engine. */
#define DV_PROGRAM_CHANNEL 0x80000000u

enum { H_DEV = 0x6e640001, H_SUB, H_UM, H_FIRST = 0x6e641000 };

struct nd_card ND;
static NvHandle cl, next_h = H_FIRST;
static volatile uint32_t *um;           /* the doorbell page */

static int rmop(nvidia_kernel_rmapi_ops_t *o) { return nvdv_rmapi ? nvdv_rmapi(o) : -ENODEV; }

NvHandle nd_handle(void) { return next_h++; }

static NV_STATUS rm_alloc(NvHandle parent, NvHandle h, NvU32 cls, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = cl;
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
    o.params.control.hClient = cl;
    o.params.control.hObject = obj;
    o.params.control.cmd = cmd;
    o.params.control.params = NV_PTR_TO_NvP64(p);
    o.params.control.paramsSize = n;
    return rmop(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.control.status;
}

static void rm_free(NvHandle parent, NvHandle obj)
{
    if (!obj) return;
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = cl;
    o.params.free.hObjectParent = parent;
    o.params.free.hObjectOld = obj;
    rmop(&o);
}

static NV_STATUS rm_map(NvHandle mem, uint64_t len, void **cpu, NvU32 flags)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY;
    o.params.mapMemory.hClient = cl;
    o.params.mapMemory.hDevice = H_SUB;
    o.params.mapMemory.hMemory = mem;
    o.params.mapMemory.length = len;
    o.params.mapMemory.flags = flags;
    if (rmop(&o)) return NV_ERR_OPERATING_SYSTEM;
    *cpu = NvP64_VALUE(o.params.mapMemory.pLinearAddress);
    return o.params.mapMemory.status;
}

static void rm_unmap(NvHandle mem, void *cpu)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_UNMAP_MEMORY;
    o.params.unmapMemory.hClient = cl;
    o.params.unmapMemory.hDevice = H_SUB;
    o.params.unmapMemory.hMemory = mem;
    o.params.unmapMemory.pLinearAddress = NV_PTR_TO_NvP64(cpu);
    rmop(&o);
}

/* ------------------------------------------------------------ the start: the card's facts */
static uint32_t pick_high(const NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *l, uint32_t low, uint32_t below)
{
    uint32_t best = 0;
    for (NvU32 j = 0; j < l->numClasses && j < NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE; j++) {
        uint32_t c = l->classList[j];
        if ((c & 0xff) == low && c < below && c > best) best = c;
    }
    return best;
}

static int listed(const NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *l, uint32_t c)
{
    for (NvU32 j = 0; j < l->numClasses && j < NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE; j++) if (l->classList[j] == c) return 1;
    return 0;
}

int nd_rm_start(void)
{
    NV_STATUS s;
    if (!nvdv_rmapi || !nvdv_ready || !nvdv_ready()) return -ENODEV;
    NvHandle c = 0;
    if (rm_alloc(0, 0, NV01_ROOT, &c, sizeof c) || !c) { DLOG(KLOG_ERR, "no client of NVIDIA's core"); return -EIO; }
    cl = c;
    NV0080_ALLOC_PARAMETERS dp;
    memset(&dp, 0, sizeof dp);
    NV2080_ALLOC_PARAMETERS sp;
    memset(&sp, 0, sizeof sp);
    if ((s = rm_alloc(cl, H_DEV, NV01_DEVICE_0, &dp, sizeof dp)) || (s = rm_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &sp, sizeof sp))) {
        DLOG(KLOG_ERR, "device or subdevice: status 0x%x", s);
        return -EIO;
    }
    NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS ai;
    memset(&ai, 0, sizeof ai);
    if ((s = rm_ctrl(H_SUB, NV2080_CTRL_CMD_MC_GET_ARCH_INFO, &ai, sizeof ai))) { DLOG(KLOG_ERR, "the chip: status 0x%x", s); return -EIO; }
    ND.chipset = ai.architecture | ai.implementation;

    static NV2080_CTRL_FB_GET_INFO_V2_PARAMS fb;
    memset(&fb, 0, sizeof fb);
    fb.fbInfoListSize = 2;
    fb.fbInfoList[0].index = NV2080_CTRL_FB_INFO_INDEX_RAM_SIZE;
    fb.fbInfoList[1].index = NV2080_CTRL_FB_INFO_INDEX_BAR1_SIZE;
    if ((s = rm_ctrl(H_SUB, NV2080_CTRL_CMD_FB_GET_INFO_V2, &fb, sizeof fb))) { DLOG(KLOG_ERR, "the card's memory: status 0x%x", s); return -EIO; }
    ND.vram = (uint64_t)fb.fbInfoList[0].data << 10;
    ND.bar1 = (uint64_t)fb.fbInfoList[1].data << 10;

    static NV2080_CTRL_GR_GET_INFO_V2_PARAMS gr;
    memset(&gr, 0, sizeof gr);
    gr.grInfoListSize = 2;
    gr.grInfoList[0].index = NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_GPCS;
    gr.grInfoList[1].index = NV2080_CTRL_GR_INFO_INDEX_SHADER_PIPE_COUNT;
    if (!(s = rm_ctrl(H_SUB, NV2080_CTRL_CMD_GR_GET_INFO_V2, &gr, sizeof gr))) { ND.gpcs = gr.grInfoList[0].data; ND.tpcs = gr.grInfoList[1].data; }
    else DLOG(KLOG_WARN, "the graphics engine's units: status 0x%x", s);

    static NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS l;
    memset(&l, 0, sizeof l);
    if ((s = rm_ctrl(H_DEV, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &l, sizeof l))) { DLOG(KLOG_ERR, "the card's classes: status 0x%x", s); return -EIO; }
    static const uint32_t chans[] = { BLACKWELL_CHANNEL_GPFIFO_B, BLACKWELL_CHANNEL_GPFIFO_A, HOPPER_CHANNEL_GPFIFO_A, AMPERE_CHANNEL_GPFIFO_A };
    for (int i = 0; i < 4 && !ND.chan_cls; i++) if (listed(&l, chans[i])) ND.chan_cls = chans[i];
    ND.um_cls = listed(&l, HOPPER_USERMODE_A) ? HOPPER_USERMODE_A : listed(&l, VOLTA_USERMODE_A) ? VOLTA_USERMODE_A : 0;
    /* what a channel offers (NVK takes the highest class of each kind: 0x97 3D, 0xc0 compute, 0xb5 copy, 0x2d 2D, 0x40 inline) */
    uint32_t want[5] = { pick_high(&l, 0x97, 0x10000), pick_high(&l, 0xc0, 0x10000), pick_high(&l, 0xb5, 0x10000),
                         listed(&l, 0x902d) ? 0x902d : 0, pick_high(&l, 0x40, 0x10000) };
    ND.ncls = 0;
    for (int i = 0; i < 5; i++) if (want[i]) ND.cls[ND.ncls++] = want[i];
    if (!ND.chan_cls || !ND.um_cls || !want[0]) {
        DLOG(KLOG_ERR, "the card lists none of the classes this add-on speaks (channel %04x, doorbell %04x, 3D %04x)", ND.chan_cls, ND.um_cls, want[0]);
        return -ENODEV;
    }
    /* the copy engine that belongs to graphics (a copy object on a graphics channel runs there) */
    for (uint32_t i = 0; i < NV2080_ENGINE_TYPE_COPY_SIZE && !ND.grce; i++) {
        NV2080_CTRL_CE_GET_CAPS_V2_PARAMS cc;
        memset(&cc, 0, sizeof cc);
        cc.ceEngineType = NV2080_ENGINE_TYPE_COPY(i);
        if (rm_ctrl(H_SUB, NV2080_CTRL_CMD_CE_GET_CAPS_V2, &cc, sizeof cc)) continue;
        if (NV2080_CTRL_CE_GET_CAP(cc.capsTbl, NV2080_CTRL_CE_CAPS_CE_GRCE)) ND.grce = NV2080_ENGINE_TYPE_COPY(i);
    }

    NV_HOPPER_USERMODE_A_PARAMS up;
    memset(&up, 0, sizeof up);
    up.bBar1Mapping = NV_TRUE;
    if ((s = rm_alloc(H_SUB, H_UM, ND.um_cls, ND.um_cls == HOPPER_USERMODE_A ? &up : 0, ND.um_cls == HOPPER_USERMODE_A ? sizeof up : 0))) {
        DLOG(KLOG_ERR, "the doorbell page %04x: status 0x%x", ND.um_cls, s);
        return -EIO;
    }
    void *p = 0;
    if ((s = rm_map(H_UM, NVC361_NV_USERMODE__SIZE, &p, DRF_DEF(OS33, _FLAGS, _ACCESS, _WRITE_ONLY))) || !p) {
        DLOG(KLOG_ERR, "mapping the doorbell page: status 0x%x", s);
        return -EIO;
    }
    um = p;
    DLOG(KLOG_INFO, "chipset %03x, %llu MiB of card memory, BAR1 %llu MiB, %u GPCs %u TPCs; channel %04x, 3D %04x compute %04x copy %04x 2D %04x "
         "inline %04x; graphics copy engine %d", ND.chipset, (unsigned long long)(ND.vram >> 20), (unsigned long long)(ND.bar1 >> 20),
         ND.gpcs, ND.tpcs, ND.chan_cls, want[0], want[1], want[2], want[3], want[4], ND.grce ? (int)(ND.grce - NV2080_ENGINE_TYPE_COPY(0)) : -1);
    return 0;
}

void nd_rm_stop(void)
{
    if (!cl) return;
    if (um) rm_unmap(H_UM, (void *)um);
    um = 0;
    nvidia_kernel_rmapi_ops_t o;                       /* the client, and everything still in it */
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = cl;
    o.params.free.hObjectOld = cl;
    rmop(&o);
    cl = 0;
}

uint64_t nd_gpu_time(void)
{
    NV2080_CTRL_TIMER_GET_TIME_PARAMS t;
    memset(&t, 0, sizeof t);
    if (rm_ctrl(H_SUB, NV2080_CTRL_CMD_TIMER_GET_TIME, &t, sizeof t)) return clock_ns();
    return t.time_nsec;
}

uint64_t nd_vram_free(void)
{
    static NV2080_CTRL_FB_GET_INFO_V2_PARAMS fb;
    memset(&fb, 0, sizeof fb);
    fb.fbInfoListSize = 1;
    fb.fbInfoList[0].index = NV2080_CTRL_FB_INFO_INDEX_HEAP_FREE;
    if (rm_ctrl(H_SUB, NV2080_CTRL_CMD_FB_GET_INFO_V2, &fb, sizeof fb)) return 0;
    return (uint64_t)fb.fbInfoList[0].data << 10;
}

void nd_doorbell(uint32_t token)
{
    if (!um) return;
    __asm__ volatile ("sfence" ::: "memory");
    um[NVC361_NOTIFY_CHANNEL_PENDING / 4] = token;
}

/* ------------------------------------------------------------ memory */
int nd_mem_new(struct nd_mem *m, uint64_t size, int vram, uint32_t kind, uint64_t align)
{
    NV_STATUS s;
    memset(m, 0, sizeof *m);
    size = (size + 4095) & ~4095ull;
    m->h = nd_handle();
    m->size = size;
    m->vram = vram;
    m->kind = kind;
    if (vram) {
        NV_MEMORY_ALLOCATION_PARAMS p;
        memset(&p, 0, sizeof p);
        p.owner = 0x6e766472;                          /* "nvdr" */
        p.type = NVOS32_TYPE_IMAGE;
        p.flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
        p.alignment = align < 4096 ? 4096 : align;
        p.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _ALLOW_NONCONTIGUOUS) |
                 (p.alignment >= 0x10000 ? DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG) : DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB)) |
                 DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE);
        if (kind) { p.attr |= DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR); p.format = kind; }
        p.size = size;
        if ((s = rm_alloc(H_DEV, m->h, NV01_MEMORY_LOCAL_USER, &p, sizeof p))) {
            DLOG(KLOG_WARN, "%llu KiB of card memory (kind %02x): status 0x%x", (unsigned long long)(size >> 10), kind, s);
            m->h = 0;
            return s == NV_ERR_NO_MEMORY ? -ENOMEM : -EINVAL;
        }
        return 0;
    }
    /* the computer's memory: contiguous frames of ours, described to RM by their physical address (snooped: the kernel maps all
     * memory cached, docs/nvidia.md "Caches and No Snoop") */
    uint64_t pa = pm_alloc_contig(size >> 12);
    if (!pa) { m->h = 0; return -ENOMEM; }
    NV_OS_DESC_MEMORY_ALLOCATION_PARAMS d;
    memset(&d, 0, sizeof d);
    d.type = NVOS32_TYPE_IMAGE;
    d.flags = NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED;
    d.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) |
             DRF_DEF(OS32, _ATTR, _COHERENCY, _CACHED) | DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB);
    d.attr2 = DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO);
    d.descriptor = NV_PTR_TO_NvP64((void *)(uintptr_t)pa);
    d.limit = size - 1;
    d.descriptorType = NVOS32_DESCRIPTOR_TYPE_OS_PHYS_ADDR;
    if ((s = rm_alloc(H_DEV, m->h, NV01_MEMORY_SYSTEM_OS_DESCRIPTOR, &d, sizeof d))) {
        DLOG(KLOG_WARN, "%llu KiB of the computer's memory for the card: status 0x%x", (unsigned long long)(size >> 10), s);
        for (uint64_t i = 0; i < size >> 12; i++) pm_free(pa + (i << 12));
        m->h = 0;
        return -EINVAL;
    }
    m->pa = pa;
    return 0;
}

int nd_mem_cpu(struct nd_mem *m)
{
    if (!m->vram || m->cpu) return 0;
    void *p = 0;
    NV_STATUS s = rm_map(m->h, m->size, &p, 0);
    if (s || !p) { DLOG(KLOG_WARN, "%llu KiB of card memory for the CPU (BAR1): status 0x%x", (unsigned long long)(m->size >> 10), s); return -ENOMEM; }
    m->cpu = p;
    return 0;
}

void nd_mem_free(struct nd_mem *m)
{
    if (!m->h) return;
    if (m->cpu) rm_unmap(m->h, m->cpu);
    rm_free(H_DEV, m->h);
    if (!m->vram && m->pa) for (uint64_t i = 0; i < m->size >> 12; i++) pm_free(m->pa + (i << 12));
    memset(m, 0, sizeof *m);
}

/* ------------------------------------------------------------ address spaces */
int nd_vas_new(NvHandle *vas)
{
    NV_VASPACE_ALLOCATION_PARAMETERS p;
    memset(&p, 0, sizeof p);
    p.index = NV_VASPACE_ALLOCATION_INDEX_GPU_NEW;
    p.flags = NV_VASPACE_ALLOCATION_FLAGS_RETRY_PTE_ALLOC_IN_SYS;
    *vas = nd_handle();
    NV_STATUS s = rm_alloc(H_DEV, *vas, FERMI_VASPACE_A, &p, sizeof p);
    if (s) { DLOG(KLOG_ERR, "an address space: status 0x%x", s); *vas = 0; return -ENOMEM; }
    return 0;
}

void nd_vas_free(NvHandle vas) { rm_free(H_DEV, vas); }

/* kind: the PTE kind of this mapping (nouveau's VM_BIND carries it in the low byte of an op's flags), 0 the memory's own */
int nd_map(NvHandle vas, const struct nd_mem *m, uint64_t bo_off, uint64_t addr, uint64_t len, uint32_t kind, NvHandle *vh)
{
    int big = !((addr | len | bo_off) & 0xffff) && m->vram;
    NV_MEMORY_ALLOCATION_PARAMS v;
    memset(&v, 0, sizeof v);
    v.owner = 0x6e766472;
    v.type = NVOS32_TYPE_IMAGE;
    v.flags = NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE;
    v.attr = big ? DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG) : DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB);
    v.offset = addr;
    v.size = len;
    v.hVASpace = vas;
    *vh = nd_handle();
    NV_STATUS s = rm_alloc(H_DEV, *vh, NV50_MEMORY_VIRTUAL, &v, sizeof v);
    if (s) { DLOG(KLOG_WARN, "addresses %llx+%llx: status 0x%x", (unsigned long long)addr, (unsigned long long)len, s); *vh = 0; return -EINVAL; }
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY_DMA;
    o.params.mapMemoryDma.hClient = cl;
    o.params.mapMemoryDma.hDevice = H_DEV;
    o.params.mapMemoryDma.hDma = *vh;
    o.params.mapMemoryDma.hMemory = m->h;
    o.params.mapMemoryDma.offset = bo_off;
    o.params.mapMemoryDma.length = len;
    o.params.mapMemoryDma.flags = DRF_DEF(OS46, _FLAGS, _ACCESS, _READ_WRITE) |
                                  (big ? DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _BIG) : DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB)) |
                                  (m->vram ? 0 : DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE)) |
                                  (kind ? DRF_DEF(OS46, _FLAGS, _PAGE_KIND_OVERRIDE, _YES) : 0);
    o.params.mapMemoryDma.kindOverride = kind;
    o.params.mapMemoryDma.dmaOffset = 0;               /* relative to the virtual object: RM answers the absolute address */
    if (rmop(&o) || o.params.mapMemoryDma.status || o.params.mapMemoryDma.dmaOffset != addr) {
        DLOG(KLOG_WARN, "mapping %llx+%llx (memory %llx+): status 0x%x, at %llx", (unsigned long long)addr, (unsigned long long)len,
             (unsigned long long)bo_off, o.params.mapMemoryDma.status, (unsigned long long)o.params.mapMemoryDma.dmaOffset);
        if (!o.params.mapMemoryDma.status) nd_unmap(*vh, m, o.params.mapMemoryDma.dmaOffset);
        else rm_free(H_DEV, *vh);
        *vh = 0;
        return -EINVAL;
    }
    return 0;
}

void nd_unmap(NvHandle vh, const struct nd_mem *m, uint64_t addr)
{
    if (!vh) return;
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_UNMAP_MEMORY_DMA;
    o.params.unmapMemoryDma.hClient = cl;
    o.params.unmapMemoryDma.hDevice = H_DEV;
    o.params.unmapMemoryDma.hDma = vh;
    o.params.unmapMemoryDma.hMemory = m->h;
    o.params.unmapMemoryDma.dmaOffset = addr;
    rmop(&o);
    rm_free(H_DEV, vh);
}

/* ------------------------------------------------------------ channels */
static int card_block(struct nd_mem *m, uint64_t size)
{
    int r = nd_mem_new(m, size, 1, 0, 4096);
    if (r) return r;
    if ((r = nd_mem_cpu(m))) { nd_mem_free(m); return r; }
    memset(m->cpu, 0, (size_t)size);
    return 0;
}

/* a channel group in the program's address space with one channel in it (graphics, or a copy engine of its own for ce_only),
 * its control block mapped at va (inside the address range the program left to the kernel) */
int nd_chan_new(struct nd_chan *c, NvHandle vas, uint64_t va, int ce_only)
{
    NV_STATUS s;
    if (!nvdv_user_channels || nvdv_user_channels() != 1) {     /* never a privileged channel for a program */
        DLOG(KLOG_ERR, "nvidia.ko has no channels with a user's privilege (tools/nvidia/userchan.patch): no channel for programs");
        return -EPERM;
    }
    uint32_t eng = ce_only ? (ND.grce ? ND.grce : NV2080_ENGINE_TYPE_COPY(0)) : NV2080_ENGINE_TYPE_GRAPHICS;
    if (card_block(&c->ctl, ND_CTL_SIZE) || card_block(&c->userd, 4096) || card_block(&c->err, 4096)) goto fail;
    if (nd_map(vas, &c->ctl, 0, va, ND_CTL_SIZE, 0, &c->ctl_va)) goto fail;
    c->va = va;
    NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS g;
    memset(&g, 0, sizeof g);
    g.hVASpace = vas;
    g.engineType = eng;
    c->tsg = nd_handle();
    if ((s = rm_alloc(H_DEV, c->tsg, KEPLER_CHANNEL_GROUP_A, &g, sizeof g))) { DLOG(KLOG_ERR, "a channel group: status 0x%x", s); c->tsg = 0; goto fail; }
    static NV_CHANNEL_ALLOC_PARAMS p;
    memset(&p, 0, sizeof p);
    p.hObjectError = c->err.h;
    p.gpFifoOffset = va + ND_CTL_GPFIFO;
    p.gpFifoEntries = ND_GP_ENTRIES;
    p.hUserdMemory[0] = c->userd.h;
    p.userdOffset[0] = 0;
    p.engineType = eng;
    p.internalFlags = DV_PROGRAM_CHANNEL;
    c->chan = nd_handle();
    if ((s = rm_alloc(c->tsg, c->chan, ND.chan_cls, &p, sizeof p))) { DLOG(KLOG_ERR, "a channel %04x: status 0x%x", ND.chan_cls, s); c->chan = 0; goto fail; }
    NVA06F_CTRL_BIND_PARAMS b;
    memset(&b, 0, sizeof b);
    b.engineType = eng;
    if ((s = rm_ctrl(c->chan, NVA06F_CTRL_CMD_BIND, &b, sizeof b))) { DLOG(KLOG_ERR, "binding the channel: status 0x%x", s); goto fail; }
    return 0;
fail:
    nd_chan_free(c);
    return -EIO;
}

/* after its first objects (UVM's order): the doorbell token, then schedule */
static int chan_go(struct nd_chan *c)
{
    NV_STATUS s;
    NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS t;
    memset(&t, 0, sizeof t);
    if ((s = rm_ctrl(c->chan, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &t, sizeof t))) { DLOG(KLOG_ERR, "the doorbell token: status 0x%x", s); return -EIO; }
    c->token = t.workSubmitToken;
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS sc;
    memset(&sc, 0, sizeof sc);
    sc.bEnable = NV_TRUE;
    if ((s = rm_ctrl(c->chan, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sc, sizeof sc))) { DLOG(KLOG_ERR, "scheduling the channel: status 0x%x", s); return -EIO; }
    return 0;
}

int nd_obj_new(struct nd_chan *c, uint32_t cls, NvHandle *h)
{
    NV_STATUS s;
    *h = nd_handle();
    if ((cls & 0xff) == 0xb5) {
        NVB0B5_ALLOCATION_PARAMETERS ce;
        memset(&ce, 0, sizeof ce);
        ce.version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1;
        ce.engineType = ND.grce ? ND.grce : NV2080_ENGINE_TYPE_COPY(0);
        s = rm_alloc(c->chan, *h, cls, &ce, sizeof ce);
    } else if ((cls & 0xff) == 0x97 || (cls & 0xff) == 0xc0) {
        NV_GR_ALLOCATION_PARAMETERS gp;
        memset(&gp, 0, sizeof gp);
        gp.version = 2;
        gp.size = sizeof gp;
        s = rm_alloc(c->chan, *h, cls, &gp, sizeof gp);
    } else s = rm_alloc(c->chan, *h, cls, 0, 0);
    if (s) { DLOG(KLOG_WARN, "an object %04x on a channel: status 0x%x", cls, s); *h = 0; return -EINVAL; }
    if (!c->token && chan_go(c)) { rm_free(c->chan, *h); *h = 0; return -EIO; }
    return 0;
}

void nd_obj_free(struct nd_chan *c, NvHandle h) { rm_free(c->chan, h); }

void nd_chan_free(struct nd_chan *c)
{
    for (int i = 0; i < ND_OBJS; i++) if (c->o[i].h) { rm_free(c->chan, c->o[i].h); c->o[i].h = 0; }
    if (c->chan) rm_free(c->tsg, c->chan);
    if (c->tsg) rm_free(H_DEV, c->tsg);
    if (c->ctl_va) nd_unmap(c->ctl_va, &c->ctl, c->va);
    nd_mem_free(&c->err);
    nd_mem_free(&c->userd);
    nd_mem_free(&c->ctl);
    c->chan = c->tsg = c->ctl_va = 0;
    c->token = 0;
}
