// SPDX-License-Identifier: MIT
/* nvgxa_fake.c -- the stand-in for guests (nvgxa.fake=1, refused beside a real NVIDIA card): NVIDIA's core
 * as nvdv_kapi.c would answer the objects nvidia-gxa.ko makes (a GB206's classes), "card memory" from RAM, and the host with its
 * copy engine (nvgxa_sim.c) behind the doorbell: every GPFIFO entry carried out after the doorbell only, every method checked,
 * the fills and copies done by the CPU inside the scene, the self-test's scratch and gfxaccel's pool only.
 * Checked on the way: the parameters of each object as RM wants them (address space, natural alignment of the channel's
 * addresses, USERD in card memory, a copy engine of the card, BIND and SCHEDULE before the doorbell, the doorbell through BAR1). */
#include "nvgxa.h"
#include "nvgxa_sim.h"
#include "vga.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl0040.h"
#include "class/cl0070.h"
#include "class/cl50a0.h"
#include "class/clb0b5sw.h"
#include "class/clc361.h"
#include "class/clc661.h"
#include "class/clca6f.h"
#include "class/clcab5.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrl0080/ctrl0080gpu.h"
#include "ctrl/ctrla06f.h"
#include "ctrl/ctrlc36f.h"
#include "ctrl/ctrl906f.h"
#include "ctrl/ctrl2080/ctrl2080ce.h"

#define SETCAP(t, c) ((t)[(1 ? c)] |= (NvU8)(0 ? c))   /* the caps are "byte:mask" */
#define CLIENT  0xc11e0002u
#define NOBJ    24
#define VA_BASE 0x30000000000ull        /* above 1 TiB: the extended base entry is used */
#define CE_ID   0x0004cab5u
#define TOKEN   0x7a01u

struct fobj { NvHandle h, parent; NvU32 cls; void *raw; void *cpu; uint64_t size, va; int bound, sched; uint32_t engine; NvHandle userd; uint64_t gp_va; uint32_t gp_n; };
static struct {
    int on, busy, ready;
    struct fobj o[NOBJ];
    uint64_t va_next;
    struct gxs s;
    uint32_t bad;
} F;

static void bad(const char *what, uint32_t v)
{
    if (F.bad++ < 12) DLOG(KLOG_ERR, "stand-in: %s (%x)", what, v);
}

static struct fobj *find(NvHandle h)
{
    for (int i = 0; i < NOBJ; i++) if (F.o[i].h && F.o[i].h == h) return &F.o[i];
    return 0;
}

static struct fobj *add(NvHandle h, NvHandle parent, NvU32 cls)
{
    if (find(h)) return 0;
    for (int i = 0; i < NOBJ; i++) if (!F.o[i].h) { F.o[i] = (struct fobj){ .h = h, .parent = parent, .cls = cls }; return &F.o[i]; }
    return 0;
}

int gxf_start(void)
{
    memset(&F, 0, sizeof F);
    F.va_next = VA_BASE;
    F.on = 1;
    DLOG(KLOG_INFO, "stand-in: NVIDIA's core and a GB206's copy engine made of memory (nothing of a card is touched)");
    return 0;
}

void gxf_stop(void)
{
    F.on = 0;
    for (int i = 0; i < NOBJ; i++) if (F.o[i].raw) kmfree(F.o[i].raw);     /* nothing runs any more: no tick after stop */
    memset(F.o, 0, sizeof F.o);
}

void gxf_allow(uint64_t pa, uint64_t bytes) { gxs_ok_add(&F.s, pa, bytes); }

void gxf_fault(const char *what)
{
    if (!strcmp(what, "hang")) F.s.hang_after = 1;
    else if (!strcmp(what, "hang:20")) F.s.hang_after = 20;
    else if (!strcmp(what, "fillline")) F.s.fill_multiline_broken = 1;
    else if (!strcmp(what, "pitch")) F.s.copy_ignores_pitch = 1;
    DLOG(KLOG_NOTICE, "stand-in: fails on purpose: %s", what);
}

/* the host's view, once the channel is there and scheduled */
static int ready(void)
{
    if (F.ready) return 1;
    struct fobj *ch = 0, *um = 0, *ce = 0;
    for (int i = 0; i < NOBJ; i++) {
        if (F.o[i].cls == BLACKWELL_CHANNEL_GPFIFO_B) ch = &F.o[i];
        if (F.o[i].cls == HOPPER_USERMODE_A) um = &F.o[i];
        if (F.o[i].cls == BLACKWELL_DMA_COPY_B) ce = &F.o[i];
    }
    if (!ch || !um || !um->cpu || !ce || !ch->bound || !ch->sched) return 0;
    struct fobj *u = find(ch->userd), *ctl = 0;
    for (int i = 0; i < NOBJ; i++)
        if (F.o[i].cls == NV01_MEMORY_LOCAL_USER && F.o[i].va && ch->gp_va >= F.o[i].va && ch->gp_va + ch->gp_n * 8ull <= F.o[i].va + F.o[i].size) ctl = &F.o[i];
    if (!u || !ctl) { bad("the channel's USERD or GPFIFO is not in mapped card memory", 0); return 0; }
    struct gxs *s = &F.s;
    s->gpfifo = (volatile uint32_t *)((uint8_t *)ctl->cpu + (ch->gp_va - ctl->va));
    s->gp_entries = ch->gp_n;
    s->userd = u->cpu;
    s->doorbell = (volatile uint32_t *)((uint8_t *)um->cpu + NVC361_NOTIFY_CHANNEL_PENDING);
    s->token = TOKEN;
    s->set_obj = CE_ID;
    s->va[0].va = ctl->va;
    s->va[0].cpu = ctl->cpu;
    s->va[0].bytes = (uint32_t)ctl->size;
    s->nva = 1;
    gxs_ok_add(s, (uint64_t)(uintptr_t)vga_backbuf(), (uint64_t)vga_w * (uint64_t)vga_h * 4u);
    F.ready = 1;
    return 1;
}

void gxf_tick(void)
{
    if (!F.on) return;
    if (__atomic_exchange_n(&F.busy, 1, __ATOMIC_ACQUIRE)) return;     /* the poller and a wait at the same time */
    if (ready()) {
        uint32_t e = F.s.errors;
        gxs_tick(&F.s);
        if (F.s.errors != e && e < 12) DLOG(KLOG_ERR, "stand-in: %s", F.s.first_error);
    }
    __atomic_store_n(&F.busy, 0, __ATOMIC_RELEASE);
}

void gxf_text(struct ptext *t)
{
    ptext_printf(t, "stand-in kicks %llu entries %llu launches %llu fills %llu copies %llu releases %llu pixels %llu errors %u%s%s bad %u\n",
                 (unsigned long long)F.s.kicks, (unsigned long long)F.s.entries, (unsigned long long)F.s.launches, (unsigned long long)F.s.fills,
                 (unsigned long long)F.s.copies, (unsigned long long)F.s.releases, (unsigned long long)F.s.pixels, F.s.errors,
                 F.s.errors ? ", the first: " : "", F.s.errors ? F.s.first_error : "", F.bad);
}

/* ------------------------------------------------------------ RM's answers */
static NV_STATUS f_alloc(NVOS64_PARAMETERS *a)
{
    void *p = NvP64_VALUE(a->pAllocParms);
    if (a->hClass == NV01_ROOT) { *(NvHandle *)p = CLIENT; a->hObjectNew = CLIENT; return NV_OK; }
    if (a->hRoot != CLIENT) return NV_ERR_INVALID_CLIENT;
    struct fobj *par = find(a->hObjectParent);
    if (a->hObjectParent != CLIENT && !par) return NV_ERR_INVALID_OBJECT_PARENT;
    NvU32 pcls = par ? par->cls : 0;
    switch (a->hClass) {
    case NV01_DEVICE_0: if (a->hObjectParent != CLIENT) return NV_ERR_INVALID_OBJECT_PARENT; break;
    case NV20_SUBDEVICE_0: if (pcls != NV01_DEVICE_0) return NV_ERR_INVALID_OBJECT_PARENT; break;
    case NV01_MEMORY_VIRTUAL: {
        NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS *v = p;
        if (pcls != NV01_DEVICE_0 || !v || v->hVASpace) return NV_ERR_INVALID_ARGUMENT;
        break;
    }
    case NV01_MEMORY_LOCAL_USER: {
        NV_MEMORY_ALLOCATION_PARAMS *m = p;
        if (pcls != NV01_DEVICE_0 || !m || !m->size || m->size > (1u << 20)) return NV_ERR_INVALID_ARGUMENT;
        if (DRF_VAL(OS32, _ATTR, _LOCATION, m->attr) != NVOS32_ATTR_LOCATION_VIDMEM) return NV_ERR_INVALID_ARGUMENT;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o || !(o->raw = kzalloc((size_t)m->size + 4096))) return NV_ERR_NO_MEMORY;
        o->cpu = (void *)(((uintptr_t)o->raw + 4095) & ~(uintptr_t)4095);
        o->size = m->size;
        return NV_OK;
    }
    case NV50_MEMORY_VIRTUAL: {
        NV_MEMORY_ALLOCATION_PARAMS *m = p;
        if (!m || !(m->flags & NVOS32_ALLOC_FLAGS_VIRTUAL) || !m->size) return NV_ERR_INVALID_ARGUMENT;
        uint64_t al = (m->flags & NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE) && m->alignment ? m->alignment : 4096;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
        F.va_next = (F.va_next + 0x3000 + al - 1) & ~(al - 1);           /* not at an aligned place unless asked */
        o->va = F.va_next;
        o->size = m->size;
        F.va_next += m->size;
        m->offset = o->va;
        return NV_OK;
    }
    case HOPPER_USERMODE_A: {
        NV_HOPPER_USERMODE_A_PARAMS *u = p;
        if (pcls != NV20_SUBDEVICE_0 || !u || !u->bBar1Mapping || u->bPriv) return NV_ERR_INVALID_ARGUMENT;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o || !(o->raw = kzalloc(NVC361_NV_USERMODE__SIZE))) return NV_ERR_NO_MEMORY;
        o->cpu = o->raw;
        return NV_OK;
    }
    case BLACKWELL_CHANNEL_GPFIFO_B: {
        NV_CHANNEL_ALLOC_PARAMS *c = p;
        struct fobj *vs = find(c->hObjectBuffer), *u = find(c->hUserdMemory[0]);
        if (pcls != NV01_DEVICE_0 || !vs || vs->cls != NV01_MEMORY_VIRTUAL || c->hVASpace) return NV_ERR_INVALID_ARGUMENT;
        if (!u || u->cls != NV01_MEMORY_LOCAL_USER || c->userdOffset[0] || !NV2080_ENGINE_TYPE_IS_COPY(c->engineType)) return NV_ERR_INVALID_ARGUMENT;
        if (!c->gpFifoEntries || (c->gpFifoEntries & (c->gpFifoEntries - 1))) return NV_ERR_INVALID_ARGUMENT;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
        o->gp_va = c->gpFifoOffset;
        o->gp_n = c->gpFifoEntries;
        o->userd = c->hUserdMemory[0];
        o->engine = c->engineType;
        return NV_OK;
    }
    case BLACKWELL_DMA_COPY_B: {
        NVB0B5_ALLOCATION_PARAMETERS *c = p;
        if (!par || par->cls != BLACKWELL_CHANNEL_GPFIFO_B) return NV_ERR_INVALID_OBJECT_PARENT;
        if (!c || c->version != NVB0B5_ALLOCATION_PARAMETERS_VERSION_1 || c->engineType != par->engine) return NV_ERR_INVALID_ARGUMENT;
        break;
    }
    default:
        return NV_ERR_INVALID_CLASS;
    }
    return add(a->hObjectNew, a->hObjectParent, a->hClass) ? NV_OK : NV_ERR_INSUFFICIENT_RESOURCES;
}

static NV_STATUS f_control(NVOS54_PARAMETERS *c)
{
    void *p = NvP64_VALUE(c->params);
    struct fobj *o = find(c->hObject);
    if (c->hClient != CLIENT || !o || !p) return NV_ERR_INVALID_OBJECT_HANDLE;
    switch (c->cmd) {
    case NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2: {
        NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *l = p;
        static const NvU32 cls[] = { NV01_ROOT, NV01_DEVICE_0, NV20_SUBDEVICE_0, NV01_MEMORY_LOCAL_USER, NV01_MEMORY_VIRTUAL, NV50_MEMORY_VIRTUAL,
                                     HOPPER_USERMODE_A, VOLTA_USERMODE_A, BLACKWELL_CHANNEL_GPFIFO_B, BLACKWELL_DMA_COPY_B };
        if (o->cls != NV01_DEVICE_0) return NV_ERR_INVALID_OBJECT_HANDLE;
        l->numClasses = sizeof cls / sizeof cls[0];
        for (unsigned i = 0; i < sizeof cls / sizeof cls[0]; i++) l->classList[i] = cls[i];
        return NV_OK;
    }
    case NV2080_CTRL_CMD_CE_GET_CAPS_V2: {
        NV2080_CTRL_CE_GET_CAPS_V2_PARAMS *k = p;
        if (o->cls != NV20_SUBDEVICE_0) return NV_ERR_INVALID_OBJECT_HANDLE;
        uint32_t i = k->ceEngineType - NV2080_ENGINE_TYPE_COPY(0);
        if (!NV2080_ENGINE_TYPE_IS_COPY(k->ceEngineType) || i > 3) return NV_ERR_NOT_SUPPORTED;
        memset(k->capsTbl, 0, sizeof k->capsTbl);
        if (i == 0) SETCAP(k->capsTbl, NV2080_CTRL_CE_CAPS_CE_GRCE);           /* CE0: the graphics engine's */
        SETCAP(k->capsTbl, NV2080_CTRL_CE_CAPS_CE_SYSMEM_READ);
        SETCAP(k->capsTbl, NV2080_CTRL_CE_CAPS_CE_SYSMEM_WRITE);
        return NV_OK;
    }
    case NVA06F_CTRL_CMD_BIND: {
        NVA06F_CTRL_BIND_PARAMS *b = p;
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B || b->engineType != o->engine) return NV_ERR_INVALID_ARGUMENT;
        o->bound = 1;
        return NV_OK;
    }
    case NVA06F_CTRL_CMD_GPFIFO_SCHEDULE: {
        NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS *s = p;
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B || !o->bound) return NV_ERR_INVALID_STATE;
        o->sched = s->bEnable == NV_TRUE;
        return NV_OK;
    }
    case NV906F_CTRL_GET_CLASS_ENGINEID: {
        NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS *e = p;
        struct fobj *x = find(e->hObject);
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B || !x || x->cls != BLACKWELL_DMA_COPY_B) return NV_ERR_INVALID_OBJECT_HANDLE;
        e->classEngineID = CE_ID;
        return NV_OK;
    }
    case NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN: {
        NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS *t = p;
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B) return NV_ERR_INVALID_OBJECT_HANDLE;
        t->workSubmitToken = TOKEN;
        return NV_OK;
    }
    }
    return NV_ERR_NOT_SUPPORTED;
}

int gxf_rmapi(nvidia_kernel_rmapi_ops_t *o)
{
    if (!F.on) return -ENODEV;
    switch (o->op) {
    case NV04_ALLOC: o->params.alloc.status = f_alloc(&o->params.alloc); return 0;
    case NV04_CONTROL: o->params.control.status = f_control(&o->params.control); return 0;
    case NV04_MAP_MEMORY: {
        NVOS33_PARAMETERS *m = &o->params.mapMemory;
        struct fobj *x = find(m->hMemory);
        m->status = x && x->cpu && m->length <= (x->cls == HOPPER_USERMODE_A ? NVC361_NV_USERMODE__SIZE : x->size) ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        if (!m->status) m->pLinearAddress = NV_PTR_TO_NvP64(x->cpu);
        return 0;
    }
    case NV04_MAP_MEMORY_DMA: {
        NVOS46_PARAMETERS *m = &o->params.mapMemoryDma;
        struct fobj *v = find(m->hDma), *x = find(m->hMemory);
        if (!v || v->cls != NV50_MEMORY_VIRTUAL || !x || x->cls != NV01_MEMORY_LOCAL_USER || m->length > v->size) { m->status = NV_ERR_INVALID_ARGUMENT; return 0; }
        x->va = v->va;
        m->dmaOffset = v->va;
        m->status = NV_OK;
        return 0;
    }
    case NV04_UNMAP_MEMORY: o->params.unmapMemory.status = NV_OK; return 0;
    case NV04_UNMAP_MEMORY_DMA: o->params.unmapMemoryDma.status = NV_OK; return 0;
    case NV01_FREE: {
        NVOS00_PARAMETERS *f = &o->params.free;
        if (f->hObjectOld == CLIENT) {
            F.ready = 0;
            for (int i = 0; i < NOBJ; i++) { if (F.o[i].raw) kmfree(F.o[i].raw); F.o[i] = (struct fobj){ 0 }; }
        } else {
            struct fobj *x = find(f->hObjectOld);
            if (x) { F.ready = 0; if (x->raw) kmfree(x->raw); *x = (struct fobj){ 0 }; }
        }
        f->status = NV_OK;
        return 0;
    }
    }
    return -EINVAL;
}
