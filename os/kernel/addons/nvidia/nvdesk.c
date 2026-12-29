// SPDX-License-Identifier: MIT
/* nvdesk.c -- the add-on nvidia-desk.ko: the desktop's picture through a GB206 card's own display engine (docs/nvidia.md,
 * "The picture through the card").
 *
 * THE WAY.  A client of NVIDIA's core inside nvidia.ko (nvdv_kapi.c: the kernel interface that nvidia-modeset uses), with
 * the display classes of this chip (NVCA70_DISPLAY, core channel NVCA7D, window channel NVCA7E; NVC97x as the second
 * choice) and nothing of nvidia-modeset.  The firmware has lit the monitor; this keeps its mode and only moves the window
 * that shows the firmware's picture between that picture and a second one in the card's memory: one update of the window
 * channel per frame, which the engine carries out at the start of the next vblank (BEGIN_MODE NON_TEARING) and reports in
 * a notifier.
 * The method sequences follow NVIDIA's nvidia-modeset (nvkms-evo3.c, nvkms-evo4.c, nvkms-rm.c), read, not copied.
 *
 * STAGES (desk.stage=N, default 4, at most 5), each with its line in the log:
 *   1 look      the active head, the monitor's EDID and its own mode; changes nothing
 *   2 core      the display object and the core channel (no method is ever sent on it)
 *   3 window    the window channel; one update that shows the firmware's own picture again: nothing may change on screen
 *   4 flips     a second picture, the present hook (vga_attach): the desktop is copied into the card's memory and flipped
 *   5 copy      a channel on one of the card's copy engines: those copies are done by the card, not the CPU (vga.h copy)
 *
 * GOING BACK.  Every failure puts the window back on the firmware's picture and the present hook back on the firmware's
 * framebuffer, and the desktop goes on: a flip that does not land in 100 ms (begin), an unload (exit: the update, then the
 * channels freed with PRESERVE_HW so that the monitor stays lit), a crash of this add-on (vga.c writes the one register
 * that sends the update to the firmware's picture, which always waits written behind the last flip: vga_set_restore).
 * /var/lib/devios/nvidia-desk.start is written before stage 2 and goes after 180 s of flips or an unload in order: while it
 * is there at a load, nothing is done ("a start that did not last", as dv-nvidia does it).
 *
 * WHERE IT RUNS.  Only beside nvidia.ko at step 11, only with /etc/devios/nvidia-desk.on, and only with a card whose display
 * engine it knows (NVC_DESK in nvdv_cards.c: the GB206 cards, 10de:2d04 and the test laptop's 10de:2d59) and that shows the screen
 * itself (a laptop's switch may give the screen to the processor's own graphics: then the firmware's picture is not in the
 * card's BAR1, and nothing is done).  It names no PCI ids, so no computer loads it by itself.  desk.fake=1 (guests without that card): nvdesk_fake.c answers in
 * place of nvidia.ko and of the card, and checks every method.
 *
 * Settings: /etc/devios/nvidia-desk.on (lines "stage N", "fail WHAT"), or desk.stage=, desk.fail=, desk.fake= on the
 * command line.  /proc/driver/nvidia/desk: the state; "stop" (back to the firmware's picture), "check" (the picture on
 * screen against the composed scene). */
#include "nvdesk.h"
#include "ptext.h"
#include "vfs.h"
#include "vga.h"
#include "kexports_add.h"
#include "class/cl0000.h"
#include "class/cl0002.h"
#include "class/cl0040.h"
#include "class/cl0073.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/clc970.h"
#include "class/clc97d.h"
#include "class/clc97e.h"
#include "class/clca70.h"
#include "class/clca7d.h"
#include "class/clca7e.h"
#include "class/clc77d.h"
#include "ctrl/ctrl0041.h"
#include "ctrl/ctrl0073/ctrl0073system.h"
#include "ctrl/ctrl0073/ctrl0073specific.h"
#include "ctrl/ctrl5070/ctrl5070chnc.h"
#include "alloc/alloc_channel.h"
#include "class/cl0070.h"
#include "class/cl50a0.h"
#include "class/cla06fsubch.h"
#include "class/clb0b5sw.h"
#include "class/clc361.h"
#include "class/clc46f.h"
#include "class/clc661.h"
#include "class/clc96f.h"
#include "class/clc9b5.h"
#include "class/clca6f.h"
#include "class/clcab5.h"
#include "class/cla0b5.h"
#include "ctrl/ctrla06f.h"
#include "ctrl/ctrlc36f.h"
#include "ctrl/ctrl906f.h"
#include "ctrl/ctrl2080/ctrl2080ce.h"

int nvdv_rmapi(void *ops) __attribute__((weak));        /* nvidia.ko's nvdv_kapi.c; 0 when it is not loaded */
int nvdv_ready(void) __attribute__((weak));

#define ON_FILE   "/etc/devios/nvidia-desk.on"
#define MARK      "/var/lib/devios/nvidia-desk.start"
#define PB_SIZE   4096u                 /* a channel's push buffer, as nvidia-modeset's */
#define PB_MAX    (PB_SIZE - 48u)       /* the last 12 words stay free (nvidia-modeset: NV_DMA_EVO_PUSH_BUFFER_PAD_SIZE) */
#define FLIP_WAIT_US 100000u
#define LAST_S    180u

enum { H_DEV = 0xde5c0001, H_SUB, H_COMMON, H_DISP, H_NTF, H_CORE_PB, H_CORE_DMA, H_CORE, H_WIN_PB, H_WIN_DMA, H_WIN,
       H_BUF, H_VAS, H_CTL, H_CTL_VA, H_USERD, H_CHAN, H_CE, H_UM };

struct mem { NvHandle h, dma; uint64_t size, gpu; void *cpu; };
struct chan { NvHandle h; struct mem pb; volatile uint32_t *ctl; uint32_t put; int up; };

static struct {
    struct module *self;
    int stage, fake;
    char fail[24];
    NvHandle cl;
    uint32_t disp_cls, core_cls, win_cls;
    int head, win;
    uint32_t display;
    int w, h;
    uint32_t pitch;                     /* bytes */
    uint64_t fw;                        /* the firmware's picture in the card's memory */
    uint32_t *fw_cpu;                   /* and for the CPU: the firmware's framebuffer, vga.c's first buffer */
    struct mem ntf, buf;
    struct chan core, wnd;
    int shown;                          /* -1 the firmware's picture, 1 ours */
    int pending;                        /* a flip whose notifier has not come yet */
    int attached, down, marked, at;     /* at: the last stage done */
    char why[128];
    uint32_t flips;
    uint64_t wait_max_us, attached_at, flip_at;
    volatile uint32_t *restore_reg;
    uint32_t restore_val;
    /* the monitor */
    char mfr[4];
    int mw, mh, mhz, mcw, mch;
} D = { .stage = 4, .head = -1, .shown = -1 };

static const char *const stage_name[] = { "nothing", "look", "core", "window", "flips", "copy" };
#define LAST_STAGE 5

/* ------------------------------------------------------------ RM */
static int rmop(nvidia_kernel_rmapi_ops_t *o)
{
    if (D.fake) return fake_rmapi(o);
    if (!nvdv_rmapi) return -ENODEV;
    return nvdv_rmapi(o);
}

static NV_STATUS rm_alloc(NvHandle parent, NvHandle h, NvU32 cls, void *p, NvU32 n)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = D.cl;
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
    o.params.control.hClient = D.cl;
    o.params.control.hObject = obj;
    o.params.control.cmd = cmd;
    o.params.control.params = NV_PTR_TO_NvP64(p);
    o.params.control.paramsSize = n;
    return rmop(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.control.status;
}

static NV_STATUS rm_free(NvHandle parent, NvHandle obj)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV01_FREE;
    o.params.free.hRoot = D.cl;
    o.params.free.hObjectParent = parent;
    o.params.free.hObjectOld = obj;
    return rmop(&o) ? NV_ERR_OPERATING_SYSTEM : o.params.free.status;
}

static NV_STATUS rm_map(NvHandle dev, NvHandle mem, uint64_t len, NvU32 flags, void **cpu)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY;
    o.params.mapMemory.hClient = D.cl;
    o.params.mapMemory.hDevice = dev;
    o.params.mapMemory.hMemory = mem;
    o.params.mapMemory.offset = 0;
    o.params.mapMemory.length = len;
    o.params.mapMemory.flags = flags;
    if (rmop(&o)) return NV_ERR_OPERATING_SYSTEM;
    *cpu = NvP64_VALUE(o.params.mapMemory.pLinearAddress);
    return o.params.mapMemory.status;
}

static void rm_unmap(NvHandle dev, NvHandle mem, void *cpu)
{
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_UNMAP_MEMORY;
    o.params.unmapMemory.hClient = D.cl;
    o.params.unmapMemory.hDevice = dev;
    o.params.unmapMemory.hMemory = mem;
    o.params.unmapMemory.pLinearAddress = NV_PTR_TO_NvP64(cpu);
    rmop(&o);
}

static int failed(int stage, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int failed(int stage, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(D.why, sizeof D.why, fmt, ap);
    va_end(ap);
    DLOG(KLOG_ERR, "[%d %s] stops here: %s", stage, stage_name[stage], D.why);
    return -EIO;
}

static int want_fail(const char *what) { return !strcmp(D.fail, what); }

/* memory in the card: contiguous, mapped for the CPU through BAR1, with its address for the display engine
 * (kind 1: a picture the monitor shows, 0: read by the display engine, 2: not for the display) */
static int mem_card(struct mem *m, NvHandle h, uint64_t size, int kind)
{
    NV_MEMORY_ALLOCATION_PARAMS p;
    memset(&p, 0, sizeof p);
    p.owner = 0x6465736b;              /* "desk" */
    p.type = kind == 1 ? NVOS32_TYPE_PRIMARY : NVOS32_TYPE_IMAGE;
    p.flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
    p.alignment = 0x10000;
    p.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) |
             DRF_DEF(OS32, _ATTR, _FORMAT, _PITCH);
    p.attr2 = DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO) |
              (kind == 1 ? DRF_DEF(OS32, _ATTR2, _ISO, _YES) : kind == 0 ? DRF_DEF(OS32, _ATTR2, _NISO_DISPLAY, _YES) : 0);
    p.size = size;
    NV_STATUS s = rm_alloc(H_DEV, h, NV01_MEMORY_LOCAL_USER, &p, sizeof p);
    if (s) { DLOG(KLOG_ERR, "memory of %llu KiB in the card: status 0x%x", (unsigned long long)(size >> 10), s); return -ENOMEM; }
    m->h = h;
    m->size = size;
    NV0041_CTRL_GET_SURFACE_PHYS_ATTR_PARAMS a;
    memset(&a, 0, sizeof a);
    if ((s = rm_ctrl(h, NV0041_CTRL_CMD_GET_SURFACE_PHYS_ATTR, &a, sizeof a)) ||
        a.memAperture != NV0041_CTRL_CMD_GET_SURFACE_PHYS_ATTR_APERTURE_VIDMEM) {
        DLOG(KLOG_ERR, "where the memory lies: status 0x%x, aperture %u", s, a.memAperture);
        return -EIO;
    }
    m->gpu = a.memOffset;
    if ((s = rm_map(H_SUB, h, size, 0, &m->cpu)) || !m->cpu) {
        DLOG(KLOG_ERR, "mapping the memory for the CPU: status 0x%x", s);
        m->cpu = 0;
        return -EIO;
    }
    return 0;
}

static void mem_drop(struct mem *m)
{
    if (m->dma) rm_free(H_DEV, m->dma);
    if (m->cpu) rm_unmap(H_SUB, m->h, m->cpu);
    if (m->h) rm_free(H_DEV, m->h);
    memset(m, 0, sizeof *m);
}

/* ------------------------------------------------------------ channels */
static int chan_open(struct chan *c, NvHandle h, NvHandle hpb, NvHandle hdma, NvU32 cls, int inst)
{
    if (mem_card(&c->pb, hpb, PB_SIZE, 0)) return -ENOMEM;
    NV_CONTEXT_DMA_ALLOCATION_PARAMS d;          /* RM wants the push buffer as a context DMA (nvkms-evo4.c, Bug 4146656) */
    memset(&d, 0, sizeof d);
    d.hSubDevice = H_SUB;
    d.flags = DRF_DEF(OS03, _FLAGS, _ACCESS, _READ_WRITE) | DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE);
    d.hMemory = hpb;
    d.limit = PB_SIZE - 1;
    NV_STATUS s = rm_alloc(H_DEV, hdma, NV01_CONTEXT_DMA, &d, sizeof d);
    if (s) { DLOG(KLOG_ERR, "context DMA of the push buffer: status 0x%x", s); return -EIO; }
    c->pb.dma = hdma;
    memset(c->pb.cpu, 0, PB_SIZE);
    NV50VAIO_CHANNELDMA_ALLOCATION_PARAMETERS p;
    memset(&p, 0, sizeof p);
    p.channelInstance = (NvU32)inst;
    p.hObjectBuffer = hdma;
    p.offset = 0;
    if ((s = rm_alloc(H_DISP, h, cls, &p, sizeof p))) { DLOG(KLOG_ERR, "channel %04x/%d: status 0x%x", cls, inst, s); return -EIO; }
    c->h = h;
    void *ctl = 0;
    if ((s = rm_map(H_SUB, h, 0x1000, 0, &ctl)) || !ctl) { DLOG(KLOG_ERR, "PUT and GET of channel %04x: status 0x%x", cls, s); return -EIO; }
    c->ctl = ctl;
    c->put = 0;
    c->up = 1;
    return 0;
}

static void chan_close(struct chan *c)
{
    if (c->ctl) rm_unmap(H_SUB, c->h, (void *)c->ctl);
    if (c->h) rm_free(H_DISP, c->h);
    c->ctl = 0;
    c->h = 0;
    c->up = 0;
    mem_drop(&c->pb);
}

static void m1(struct chan *c, uint32_t *at, uint32_t mth, uint32_t v)
{
    volatile uint32_t *p = (volatile uint32_t *)c->pb.cpu + *at / 4;
    p[0] = DRF_DEF(CA7E, _DMA, _OPCODE, _METHOD) | DRF_NUM(CA7E, _DMA, _METHOD_COUNT, 1) | (mth & 0xfffc);
    p[1] = v;
    *at += 8;
}

static uint32_t lo_addr(uint64_t a) { return (uint32_t)(a & 0xfffffff0u); }

/* one update of the window: the picture at gpu, the notifier, and with full also everything else of the window */
static uint32_t write_flip(struct chan *c, uint32_t at, uint64_t gpu, int full)
{
    if (full) {
        m1(c, &at, NVCA7E_SET_PRESENT_CONTROL, DRF_DEF(CA7E, _SET_PRESENT_CONTROL, _BEGIN_MODE, _NON_TEARING) |
                                              DRF_NUM(CA7E, _SET_PRESENT_CONTROL, _MIN_PRESENT_INTERVAL, 1));
        m1(c, &at, NVCA7E_SET_SIZE, DRF_NUM(CA7E, _SET_SIZE, _WIDTH, D.w) | DRF_NUM(CA7E, _SET_SIZE, _HEIGHT, D.h));
        m1(c, &at, NVCA7E_SET_STORAGE, DRF_DEF(CA7E, _SET_STORAGE, _BLOCK_HEIGHT, _NVD_BLOCK_HEIGHT_ONE_GOB));
        m1(c, &at, NVCA7E_SET_PLANAR_STORAGE(0), DRF_NUM(CA7E, _SET_PLANAR_STORAGE, _PITCH, D.pitch >> 6));
        m1(c, &at, NVCA7E_SET_PARAMS, DRF_DEF(CA7E, _SET_PARAMS, _FORMAT, _X8R8G8B8));
        m1(c, &at, NVCA7E_SET_POINT_IN(0), 0);
        m1(c, &at, NVCA7E_SET_SIZE_IN, DRF_NUM(CA7E, _SET_SIZE_IN, _WIDTH, D.w) | DRF_NUM(CA7E, _SET_SIZE_IN, _HEIGHT, D.h));
        m1(c, &at, NVCA7E_SET_SIZE_OUT, DRF_NUM(CA7E, _SET_SIZE_OUT, _WIDTH, D.w) | DRF_NUM(CA7E, _SET_SIZE_OUT, _HEIGHT, D.h));
    }
    m1(c, &at, NVCA7E_SET_SURFACE_ADDRESS_HI_NOTIFIER, (uint32_t)(D.ntf.gpu >> 32));
    m1(c, &at, NVCA7E_SET_SURFACE_ADDRESS_LO_NOTIFIER, lo_addr(D.ntf.gpu) |
       DRF_DEF(CA7E, _SET_SURFACE_ADDRESS_LO_NOTIFIER, _TARGET, _PHYSICAL_NVM) |
       DRF_DEF(CA7E, _SET_SURFACE_ADDRESS_LO_NOTIFIER, _ENABLE, _ENABLE));
    m1(c, &at, NVCA7E_SET_NOTIFIER_CONTROL, DRF_DEF(CA7E, _SET_NOTIFIER_CONTROL, _MODE, _WRITE));
    m1(c, &at, NVCA7E_SET_SURFACE_ADDRESS_HI_ISO(0), (uint32_t)(gpu >> 32));
    m1(c, &at, NVCA7E_SET_SURFACE_ADDRESS_LO_ISO(0), lo_addr(gpu) |
       DRF_DEF(CA7E, _SET_SURFACE_ADDRESS_LO_ISO, _TARGET, _PHYSICAL_NVM) |
       DRF_DEF(CA7E, _SET_SURFACE_ADDRESS_LO_ISO, _KIND, _PITCH) |
       DRF_DEF(CA7E, _SET_SURFACE_ADDRESS_LO_ISO, _ENABLE, _ENABLE));
    m1(c, &at, NVCA7E_UPDATE, DRF_DEF(CA7E, _UPDATE, _RELEASE_ELV, _TRUE));
    return at;
}
#define FLIP_BYTES (6 * 8u)
#define FULL_BYTES (14 * 8u)

static void wmb(void) { __asm__ volatile ("sfence; mfence" ::: "memory"); }
static uint32_t get_of(struct chan *c) { return c->ctl[NVCA7E_GET / 4] & 0x3fff; }

static void poll_hw(void) { if (D.fake) fake_tick(); else __asm__ volatile ("pause"); }

/* the update that puts the firmware's picture back always waits written behind PUT; a crash of this add-on sends it
 * (vga.c writes PUT: vga_set_restore) */
static void arm_restore(void)
{
    uint32_t end = write_flip(&D.wnd, D.wnd.put, D.fw, 0);
    D.restore_reg = &D.wnd.ctl[NVCA7E_PUT / 4];
    D.restore_val = end;
    if (D.attached) {
        volatile uint32_t *const reg[1] = { D.restore_reg };
        uint32_t val[1] = { D.restore_val };
        vga_set_restore(reg, val, 1);
    }
}

/* room for n bytes and the restore after them: back to the start with a JUMP, once the engine has caught up */
static int room(uint32_t n)
{
    struct chan *c = &D.wnd;
    if (c->put + n + FLIP_BYTES <= PB_MAX) return 0;
    ((volatile uint32_t *)c->pb.cpu)[c->put / 4] = DRF_DEF(CA7E, _DMA, _OPCODE, _JUMP) | DRF_NUM(CA7E, _DMA, _JUMP_OFFSET, 0);
    c->put = 0;
    wmb();
    c->ctl[NVCA7E_PUT / 4] = 0;
    uint64_t until = clock_us() + 20000;
    while (get_of(c) != 0) {
        if (clock_us() > until) return -ETIMEDOUT;
        poll_hw();
    }
    return 0;
}

static volatile uint32_t *ntf_word(void) { return (volatile uint32_t *)D.ntf.cpu; }

static int send_flip(uint64_t gpu, int full)
{
    if (room(full ? FULL_BYTES : FLIP_BYTES)) return -ETIMEDOUT;
    ntf_word()[NV_DISP_NOTIFIER__0 / 4] = 0;            /* NOT_BEGUN */
    D.wnd.put = write_flip(&D.wnd, D.wnd.put, gpu, full);
    wmb();
    D.wnd.ctl[NVCA7E_PUT / 4] = D.wnd.put;
    D.pending = 1;
    D.flip_at = clock_us();
    arm_restore();
    return 0;
}

static int flip_landed(uint32_t wait_us)
{
    uint64_t t0 = clock_us(), until = t0 + wait_us;
    while (D.pending) {
        if (DRF_VAL(_DISP, _NOTIFIER__0, _STATUS, ntf_word()[NV_DISP_NOTIFIER__0 / 4]) == NV_DISP_NOTIFIER__0_STATUS_FINISHED) {
            D.pending = 0;
            uint64_t w = clock_us() - t0;
            if (w > D.wait_max_us) D.wait_max_us = w;
            return 0;
        }
        if (clock_us() > until) return -ETIMEDOUT;
        poll_hw();
    }
    return 0;
}

/* back to the firmware's picture without RM (any context): the update, and up to wait_us for it */
static void back_to_firmware(uint32_t wait_us)
{
    if (!D.wnd.up || (D.shown < 0 && !D.pending)) return;
    if (D.pending && flip_landed(wait_us)) D.pending = 0;  /* a flip that hangs: send the restore behind it anyway */
    if (send_flip(D.fw, 0)) {                             /* no room: the restore that waits behind PUT */
        wmb();
        *D.restore_reg = D.restore_val;
    }
    D.shown = -1;
    if (flip_landed(wait_us)) DLOG(KLOG_WARN, "the update back to the firmware's picture was sent; it did not report back in %u ms", wait_us / 1000);
    else DLOG(KLOG_NOTICE, "the window shows the firmware's picture again");
}

/* ------------------------------------------------------------ the copy engine (stage 5)
 * A channel of the card's host (BLACKWELL_CHANNEL_GPFIFO_B) on one copy engine, the way nvidia-modeset's own push channels
 * are made (nvidia-push-init.c, nvkms-difr.c, read, not copied): the client's address space, one block of card memory for
 * the GPFIFO, the semaphore and the methods, USERD beside it, the doorbell page.  vga.c's copy hook hands over the
 * rectangles of a frame (copy: from the composed scene in the computer's memory into the picture off screen); end sends
 * them as one GPFIFO entry with a semaphore release behind them and waits for the semaphore before the flip.  Source and
 * target are physical addresses (the scene is one block of the kernel's identity-mapped memory, the pictures lie in the
 * card's memory), so nothing of the scene is mapped for the card.  When the semaphore does not come in 50 ms the CPU
 * copies that frame's rectangles itself and every frame after it: the picture stays right. */
#define CE_GPFIFO_OFF  0x1000u
#define CE_GP_ENTRIES  512u
#define CE_SEM_OFF     0x2000u
#define CE_PB_OFF      0x4000u
#define CE_CTL_SIZE    0x10000u
#define CE_PB_MAX      (CE_CTL_SIZE - CE_PB_OFF - 64u)
#define CE_RECTS       64
#define CE_WAIT_US     50000u
#define CE_SUBCH       NVA06F_SUBCHANNEL_COPY_ENGINE

static struct {
    int up, down, idx;
    struct mem ctl, userd;
    uint64_t va;                        /* ctl in the channel's address space */
    volatile uint32_t *um;              /* the doorbell page */
    uint32_t engine, chan_cls, ce_cls, set_obj, token, gp, payload;
    uint32_t at;                        /* bytes of this frame's methods */
    int n;
    struct { int x, y, w, h; } r[CE_RECTS];
    uint32_t *rbuf;
    uint64_t kicks, copies, bytes, wait_max_us;
    uint32_t cpu_rects;
} C;

static void ce_m(uint32_t mth, int n, const uint32_t *v)
{
    volatile uint32_t *p = (volatile uint32_t *)((uint8_t *)C.ctl.cpu + CE_PB_OFF + C.at);
    p[0] = DRF_DEF(C46F, _DMA, _SEC_OP, _INC_METHOD) | DRF_NUM(C46F, _DMA, _METHOD_COUNT, (uint32_t)n) |
           DRF_NUM(C46F, _DMA, _METHOD_SUBCHANNEL, CE_SUBCH) | DRF_NUM(C46F, _DMA, _METHOD_ADDRESS, mth >> 2);
    for (int i = 0; i < n; i++) p[1 + i] = v[i];
    C.at += 4u * (uint32_t)(n + 1);
}

/* one rectangle of the composed scene into buf, queued for the copy engine; non-zero: the CPU copies it (vga.h) */
static int d_copy(uint32_t *buf, int x, int y, int w, int h)
{
    if (!C.up || C.down || D.down || w <= 0 || h <= 0) return 1;
    if (C.n >= CE_RECTS || C.at + 128u > CE_PB_MAX || (C.n && buf != C.rbuf)) return 1;
    uint64_t dst = (buf == D.fw_cpu ? D.fw : D.buf.gpu) + (uint64_t)y * D.pitch + (uint64_t)x * 4u;
    uint64_t src = (uint64_t)(uintptr_t)(vga_backbuf() + (size_t)y * (size_t)vga_w + (size_t)x);
    if (!C.n) {
        C.at = 0;
        ce_m(NVC46F_SET_OBJECT, 1, &C.set_obj);
        const uint32_t pm[2] = { NVA0B5_SET_SRC_PHYS_MODE_TARGET_COHERENT_SYSMEM, NVA0B5_SET_DST_PHYS_MODE_TARGET_LOCAL_FB };
        ce_m(NVA0B5_SET_SRC_PHYS_MODE, 2, pm);
    }
    const uint32_t v[8] = { (uint32_t)(src >> 32), (uint32_t)src, (uint32_t)(dst >> 32), (uint32_t)dst,
                            (uint32_t)vga_w * 4u, D.pitch, (uint32_t)w * 4u, (uint32_t)h };
    ce_m(NVA0B5_OFFSET_IN_UPPER, 8, v);                 /* OFFSET_IN/OUT, PITCH_IN/OUT, LINE_LENGTH_IN, LINE_COUNT */
    const uint32_t l = DRF_DEF(A0B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _FLUSH_ENABLE, _FALSE) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _INTERRUPT_TYPE, _NONE) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _PITCH) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _REMAP_ENABLE, _FALSE) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _SRC_TYPE, _PHYSICAL) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _DST_TYPE, _PHYSICAL);
    ce_m(NVA0B5_LAUNCH_DMA, 1, &l);
    C.r[C.n].x = x; C.r[C.n].y = y; C.r[C.n].w = w; C.r[C.n].h = h;
    C.rbuf = buf;
    C.n++;
    C.copies++;
    C.bytes += (uint64_t)w * (uint64_t)h * 4u;
    return 0;
}

static void ce_cpu_copy(void)
{
    const uint32_t *s = vga_backbuf();
    for (int i = 0; i < C.n; i++) {
        for (int j = 0; j < C.r[i].h; j++)
            memcpy(C.rbuf + (size_t)(C.r[i].y + j) * (D.pitch / 4) + (size_t)C.r[i].x,
                   s + (size_t)(C.r[i].y + j) * (size_t)vga_w + (size_t)C.r[i].x, (size_t)C.r[i].w * 4u);
        C.cpu_rects++;
    }
}

/* the frame's copies to the engine, and back when they are done (before the flip shows the picture) */
static void ce_finish(void)
{
    if (!C.n) return;
    volatile uint32_t *sem = (volatile uint32_t *)((uint8_t *)C.ctl.cpu + CE_SEM_OFF);
    uint64_t sva = C.va + CE_SEM_OFF, pva = C.va + CE_PB_OFF;
    C.payload++;
    const uint32_t sm[3] = { (uint32_t)(sva >> 32), (uint32_t)sva, C.payload };
    ce_m(NVA0B5_SET_SEMAPHORE_A, 3, sm);
    const uint32_t l = DRF_DEF(A0B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NONE) | DRF_DEF(A0B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
                       DRF_DEF(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE);
    ce_m(NVA0B5_LAUNCH_DMA, 1, &l);
    volatile uint32_t *gp = (volatile uint32_t *)((uint8_t *)C.ctl.cpu + CE_GPFIFO_OFF) + 2u * C.gp;
    gp[0] = (uint32_t)pva & ~3u;
    gp[1] = DRF_NUM(CA6F, _GP_ENTRY1, _GET_HI, (uint32_t)(pva >> 32) & 0xffu) | DRF_NUM(CA6F, _GP_ENTRY1, _LENGTH, C.at / 4u);
    C.gp = (C.gp + 1u) % CE_GP_ENTRIES;
    wmb();
    ((volatile Nvca6fControl *)C.userd.cpu)->GPPut = C.gp;       /* GP_PUT in USERD, then the doorbell */
    wmb();
    C.um[NVC361_NOTIFY_CHANNEL_PENDING / 4] = C.token;
    C.kicks++;
    uint64_t t0 = clock_us(), until = t0 + CE_WAIT_US;
    while (*sem != C.payload) {
        if (clock_us() > until) {
            C.down = 1;
            DLOG(KLOG_ERR, "[5 copy] the copy engine did not finish frame %llu in %u ms (semaphore %u, wanted %u): the CPU copies from now on",
                 (unsigned long long)C.kicks, CE_WAIT_US / 1000, *sem, C.payload);
            ce_cpu_copy();
            break;
        }
        poll_hw();
    }
    uint64_t w = clock_us() - t0;
    if (!C.down && w > C.wait_max_us) C.wait_max_us = w;
    C.n = 0;
    C.at = 0;
}

static int st_copy(void)
{
    NV_STATUS s;
    /* the copy engine: one that is not the graphics engine's and reads the computer's memory (as nvidia-modeset's DIFR) */
    for (int pass = 0; pass < 2 && !C.engine; pass++)
        for (uint32_t i = 0; i < NV2080_ENGINE_TYPE_COPY_SIZE && !C.engine; i++) {
            NV2080_CTRL_CE_GET_CAPS_V2_PARAMS c;
            memset(&c, 0, sizeof c);
            c.ceEngineType = NV2080_ENGINE_TYPE_COPY(i);
            if (rm_ctrl(H_SUB, NV2080_CTRL_CMD_CE_GET_CAPS_V2, &c, sizeof c)) continue;
            if (NV2080_CTRL_CE_GET_CAP(c.capsTbl, NV2080_CTRL_CE_CAPS_CE_GRCE)) continue;
            if (!pass && !NV2080_CTRL_CE_GET_CAP(c.capsTbl, NV2080_CTRL_CE_CAPS_CE_SYSMEM_READ)) continue;
            C.engine = NV2080_ENGINE_TYPE_COPY(i);
            C.idx = (int)i;
        }
    if (!C.engine) return failed(5, "no copy engine of its own");
    if (want_fail("copyopen")) return failed(5, "deliberate failure (desk.fail=copyopen)");
    NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS vs;            /* the client's own address space (nvkms-rm.c AllocGpuVASpace) */
    memset(&vs, 0, sizeof vs);
    if ((s = rm_alloc(H_DEV, H_VAS, NV01_MEMORY_VIRTUAL, &vs, sizeof vs))) return failed(5, "an address space: status 0x%x", s);
    if (mem_card(&C.ctl, H_CTL, CE_CTL_SIZE, 2) || mem_card(&C.userd, H_USERD, 4096, 2)) return failed(5, "no memory for the channel");
    memset(C.ctl.cpu, 0, CE_CTL_SIZE);
    memset(C.userd.cpu, 0, 4096);
    NV_MEMORY_ALLOCATION_PARAMS va;
    memset(&va, 0, sizeof va);
    va.owner = 0x6465736b;
    va.type = NVOS32_TYPE_DMA;
    va.flags = NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED | NVOS32_ALLOC_FLAGS_VIRTUAL;
    va.size = CE_CTL_SIZE;
    if ((s = rm_alloc(H_DEV, H_CTL_VA, NV50_MEMORY_VIRTUAL, &va, sizeof va))) return failed(5, "addresses for the channel: status 0x%x", s);
    nvidia_kernel_rmapi_ops_t o;
    memset(&o, 0, sizeof o);
    o.op = NV04_MAP_MEMORY_DMA;
    o.params.mapMemoryDma.hClient = D.cl;
    o.params.mapMemoryDma.hDevice = H_DEV;
    o.params.mapMemoryDma.hDma = H_CTL_VA;
    o.params.mapMemoryDma.hMemory = H_CTL;
    o.params.mapMemoryDma.length = CE_CTL_SIZE;
    if (rmop(&o) || o.params.mapMemoryDma.status) return failed(5, "the channel's memory for the card: status 0x%x", o.params.mapMemoryDma.status);
    C.va = va.offset;
    if (o.params.mapMemoryDma.dmaOffset != va.offset)
        DLOG(KLOG_NOTICE, "[5 copy] mapped at %llx, the addresses were %llx", (unsigned long long)o.params.mapMemoryDma.dmaOffset,
             (unsigned long long)va.offset);
    static NV_CHANNEL_ALLOC_PARAMS cp;
    static const NvU32 chan[2] = { BLACKWELL_CHANNEL_GPFIFO_B, BLACKWELL_CHANNEL_GPFIFO_A }, copy[2] = { BLACKWELL_DMA_COPY_B, BLACKWELL_DMA_COPY_A };
    s = NV_ERR_GENERIC;
    for (int i = 0; i < 2 && s; i++) {
        memset(&cp, 0, sizeof cp);
        cp.hObjectBuffer = H_VAS;
        cp.gpFifoOffset = C.va + CE_GPFIFO_OFF;
        cp.gpFifoEntries = CE_GP_ENTRIES;
        cp.hUserdMemory[0] = H_USERD;
        cp.userdOffset[0] = 0;
        cp.engineType = C.engine;
        if (!(s = rm_alloc(H_DEV, H_CHAN, chan[i], &cp, sizeof cp))) { C.chan_cls = chan[i]; C.ce_cls = copy[i]; }
    }
    if (s) return failed(5, "no channel of class ca6f or c96f: status 0x%x", s);
    NVA06F_CTRL_BIND_PARAMS b;
    memset(&b, 0, sizeof b);
    b.engineType = C.engine;
    if ((s = rm_ctrl(H_CHAN, NVA06F_CTRL_CMD_BIND, &b, sizeof b))) return failed(5, "the channel on copy engine %d: status 0x%x", C.idx, s);
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS sc;
    memset(&sc, 0, sizeof sc);
    sc.bEnable = NV_TRUE;
    if ((s = rm_ctrl(H_CHAN, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sc, sizeof sc))) return failed(5, "scheduling the channel: status 0x%x", s);
    NVB0B5_ALLOCATION_PARAMETERS ce;
    memset(&ce, 0, sizeof ce);
    ce.version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1;
    ce.engineType = C.engine;
    if ((s = rm_alloc(H_CHAN, H_CE, C.ce_cls, &ce, sizeof ce))) return failed(5, "the copy object %04x: status 0x%x", C.ce_cls, s);
    NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS ci;
    memset(&ci, 0, sizeof ci);
    ci.hObject = H_CE;
    if ((s = rm_ctrl(H_CHAN, NV906F_CTRL_GET_CLASS_ENGINEID, &ci, sizeof ci))) return failed(5, "the copy object's id: status 0x%x", s);
    C.set_obj = ci.classEngineID;
    NV_HOPPER_USERMODE_A_PARAMS um;
    memset(&um, 0, sizeof um);
    um.bBar1Mapping = NV_TRUE;
    if ((s = rm_alloc(H_SUB, H_UM, HOPPER_USERMODE_A, &um, sizeof um))) return failed(5, "the doorbell page: status 0x%x", s);
    void *dp = 0;
    if ((s = rm_map(H_SUB, H_UM, NVC361_NV_USERMODE__SIZE, 0, &dp)) || !dp) return failed(5, "mapping the doorbell page: status 0x%x", s);
    C.um = dp;
    NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS tk;
    memset(&tk, 0, sizeof tk);
    if ((s = rm_ctrl(H_CHAN, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &tk, sizeof tk))) return failed(5, "the doorbell token: status 0x%x", s);
    C.token = tk.workSubmitToken;
    if (want_fail("copy")) fake_ce_hang_after(20);
    wmb();
    C.up = 1;
    DLOG(KLOG_INFO, "[5 copy] copy engine %d (%04x) on channel %04x: the compositor's copies go through the card from the next frame",
         C.idx, C.ce_cls, C.chan_cls);
    return 0;
}

static void ce_close(void)
{
    C.up = 0;
    if (!D.cl) return;
    if (C.um) rm_unmap(H_SUB, H_UM, (void *)C.um);
    C.um = 0;
    rm_free(H_SUB, H_UM);
    rm_free(H_CHAN, H_CE);
    rm_free(H_DEV, H_CHAN);
    if (C.va) {
        nvidia_kernel_rmapi_ops_t o;
        memset(&o, 0, sizeof o);
        o.op = NV04_UNMAP_MEMORY_DMA;
        o.params.unmapMemoryDma.hClient = D.cl;
        o.params.unmapMemoryDma.hDevice = H_DEV;
        o.params.unmapMemoryDma.hDma = H_CTL_VA;
        o.params.unmapMemoryDma.hMemory = H_CTL;
        o.params.unmapMemoryDma.dmaOffset = C.va;
        rmop(&o);
        C.va = 0;
    }
    rm_free(H_DEV, H_CTL_VA);
    mem_drop(&C.userd);
    mem_drop(&C.ctl);
    rm_free(H_DEV, H_VAS);
}

/* ------------------------------------------------------------ the present hook (vga.h) */
static int d_fail_at;
static uint32_t *d_begin(void)
{
    if (D.down) return 0;
    if (d_fail_at && (int)D.flips >= d_fail_at && want_fail("crash")) __asm__ volatile ("ud2");    /* a crash, on purpose */
    if (flip_landed(FLIP_WAIT_US)) {
        D.down = 1;
        ksnprintf(D.why, sizeof D.why, "flip %u did not land in %u ms", D.flips, FLIP_WAIT_US / 1000);
        DLOG(KLOG_ERR, "%s; back to the firmware's picture", D.why);
        D.pending = 0;
        back_to_firmware(50000);
        D.attached = 0;
        return 0;                       /* vga.c: back to the firmware's framebuffer */
    }
    return D.shown < 0 ? (uint32_t *)D.buf.cpu : D.fw_cpu;    /* the one off screen */
}

/* vga.c's contract (vga.h): the driver's first buffer is the firmware's framebuffer, the other one is handed out first */
static void d_end(uint32_t *buf)
{
    int ours = buf != D.fw_cpu;
    if (D.down) return;
    if (C.n) ce_finish();               /* the copies into buf are done before it is shown */
    if (send_flip(ours ? D.buf.gpu : D.fw, 0)) {
        D.down = 1;
        ksnprintf(D.why, sizeof D.why, "the window channel did not take flip %u", D.flips);
        DLOG(KLOG_ERR, "%s", D.why);
        return;                         /* the next begin finds it down */
    }
    D.shown = ours ? 1 : -1;
    D.flips++;
}

static const struct vga_driver drv = { .name = "nvidia-desk", .begin = d_begin, .end = d_end, .copy = d_copy };

/* ------------------------------------------------------------ the monitor */
static void edid_read(void)
{
    static NV0073_CTRL_SPECIFIC_GET_EDID_V2_PARAMS e;
    memset(&e, 0, sizeof e);
    e.displayId = D.display;
    e.bufferSize = sizeof e.edidBuffer;
    NV_STATUS s = rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2, &e, sizeof e);
    const uint8_t *b = e.edidBuffer;
    static const uint8_t magic[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    if (s || e.bufferSize < 128 || memcmp(b, magic, 8)) { DLOG(KLOG_WARN, "[1 look] no EDID from the monitor (status 0x%x, %u bytes)", s, e.bufferSize); return; }
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + b[i]);
    uint16_t id = (uint16_t)(b[8] << 8 | b[9]);
    D.mfr[0] = (char)('@' + (id >> 10 & 31)); D.mfr[1] = (char)('@' + (id >> 5 & 31)); D.mfr[2] = (char)('@' + (id & 31)); D.mfr[3] = 0;
    D.mcw = b[21]; D.mch = b[22];
    const uint8_t *t = b + 54;                         /* the first detailed timing: the monitor's own mode */
    uint32_t clk = (uint32_t)(t[0] | t[1] << 8) * 10000u;
    uint32_t ha = (uint32_t)(t[2] | (t[4] & 0xf0) << 4), hb = (uint32_t)(t[3] | (t[4] & 0x0f) << 8);
    uint32_t va = (uint32_t)(t[5] | (t[7] & 0xf0) << 4), vb = (uint32_t)(t[6] | (t[7] & 0x0f) << 8);
    if (clk && ha && va) {
        D.mw = (int)ha; D.mh = (int)va;
        D.mhz = (int)((clk + (ha + hb) * (va + vb) / 2) / ((ha + hb) * (va + vb)));
    }
    /* no name and no serial number in the log: only the maker's three letters and the mode */
    DLOG(KLOG_INFO, "[1 look] monitor %s, %dx%d cm, its own mode %dx%d at %d Hz%s", D.mfr, D.mcw, D.mch, D.mw, D.mh, D.mhz,
         sum ? " (EDID checksum wrong)" : "");
    if (D.mw && (D.mw != D.w || D.mh != D.h))
        DLOG(KLOG_NOTICE, "[1 look] the desktop stays at the firmware's %dx%d: its buffers are made for at most %dx%d (vga.h)",
             D.w, D.h, VGA_MAX_W, VGA_MAX_H);
}

/* ------------------------------------------------------------ the stages */
static const struct pci_dev *desk_card(const struct nvcard **row);
static int st_look(void)
{
    NvHandle cl = 0;
    D.cl = 0;
    if (rm_alloc(0, 0, NV01_ROOT, &cl, sizeof cl) || !cl) return failed(1, "no client of NVIDIA's core");
    D.cl = cl;
    NV0080_ALLOC_PARAMETERS dp;
    memset(&dp, 0, sizeof dp);
    NV2080_ALLOC_PARAMETERS sp;
    memset(&sp, 0, sizeof sp);
    NV_STATUS s;
    if ((s = rm_alloc(D.cl, H_DEV, NV01_DEVICE_0, &dp, sizeof dp))) return failed(1, "device: status 0x%x", s);
    if ((s = rm_alloc(H_DEV, H_SUB, NV20_SUBDEVICE_0, &sp, sizeof sp))) return failed(1, "subdevice: status 0x%x", s);
    if ((s = rm_alloc(H_DEV, H_COMMON, NV04_DISPLAY_COMMON, 0, 0))) return failed(1, "display common: status 0x%x", s);
    for (int h = 0; h < 8 && D.head < 0; h++) {
        NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS a;
        memset(&a, 0, sizeof a);
        a.head = (NvU32)h;
        if (!rm_ctrl(H_COMMON, NV0073_CTRL_CMD_SYSTEM_GET_ACTIVE, &a, sizeof a) && a.displayId) { D.head = h; D.display = a.displayId; }
    }
    if (D.head < 0) return failed(1, "no head is lit");
    D.win = 2 * D.head;                 /* the firmware's window: the head's first (nvidia-modeset's mapping, 2 windows a head) */
    D.w = vga_w; D.h = vga_h;
    D.pitch = (uint32_t)vga_fb_pitch() * 4u;
    if (D.pitch & 63) return failed(1, "%u bytes a row: the window wants a multiple of 64", D.pitch);
    /* where the firmware's picture lies in the card's memory: at boot BAR1 shows the card's memory from 0 on, so its offset in
     * BAR1 (the core keeps that memory and maps it at the same place: nv_get_screen_info, docs/nvidia.md) */
    if (D.fake) D.fw = fake_fw_offset();
    else {
        const struct pci_dev *c = desk_card(0);
        uint64_t fb = (uint64_t)(uintptr_t)vga_fb();
        if (!c || fb < c->bar[1] || fb >= c->bar[1] + c->bar_size[1]) return failed(1, "the firmware's picture is not in the card's BAR1");
        D.fw = fb - c->bar[1];
    }
    D.fw_cpu = vga_fb();
    DLOG(KLOG_INFO, "[1 look] head %d is lit (display %08x, window %d), the desktop %dx%d, %u bytes a row, at %llx of the card's memory",
         D.head, D.display, D.win, D.w, D.h, D.pitch, (unsigned long long)D.fw);
    edid_read();
    return 0;
}

static int st_core(void)
{
    vfs_mkdir_p("/var/lib/devios", 0755);
    if (vfs_write_all(MARK, "nvidia-desk was started\n", 24)) return failed(2, "%s cannot be written", MARK);
    D.marked = 1;
    if (want_fail("core")) return failed(2, "deliberate failure (desk.fail=core)");
    static const NvU32 disp[2] = { NVCA70_DISPLAY, NVC970_DISPLAY }, core[2] = { NVCA7D_CORE_CHANNEL_DMA, NVC97D_CORE_CHANNEL_DMA },
                       win[2] = { NVCA7E_WINDOW_CHANNEL_DMA, NVC97E_WINDOW_CHANNEL_DMA };
    NV_STATUS s = NV_ERR_GENERIC;
    for (int i = 0; i < 2 && s; i++) {
        NVCA70_ALLOCATION_PARAMETERS p;
        memset(&p, 0, sizeof p);
        if (!(s = rm_alloc(H_DEV, H_DISP, disp[i], &p, sizeof p))) { D.disp_cls = disp[i]; D.core_cls = core[i]; D.win_cls = win[i]; }
    }
    if (s) return failed(2, "no display object of class ca70 or c970: status 0x%x", s);
    if (mem_card(&D.ntf, H_NTF, 4096, 0)) return failed(2, "no memory for the notifier");
    memset(D.ntf.cpu, 0, 4096);
    if (chan_open(&D.core, H_CORE, H_CORE_PB, H_CORE_DMA, D.core_cls, 0)) return failed(2, "no core channel");
    DLOG(KLOG_INFO, "[2 core] display %04x, core channel %04x: nothing is sent on it, the picture must not change", D.disp_cls, D.core_cls);
    return 0;
}

static int st_window(void)
{
    if (want_fail("window")) return failed(3, "deliberate failure (desk.fail=window)");
    if (chan_open(&D.wnd, H_WIN, H_WIN_PB, H_WIN_DMA, D.win_cls, D.win)) return failed(3, "no window channel %d", D.win);
    if (send_flip(D.fw, 1)) return failed(3, "the window channel took nothing");
    uint64_t t = clock_us();
    if (flip_landed(FLIP_WAIT_US)) {
        D.pending = 0;
        return failed(3, "the update to the firmware's own picture did not report back in %u ms (GET %u, PUT %u)",
                      FLIP_WAIT_US / 1000, get_of(&D.wnd), D.wnd.put);
    }
    DLOG(KLOG_INFO, "[3 window] window channel %04x/%d: the update to the firmware's own picture landed in %llu us; "
         "the picture must look as before", D.win_cls, D.win, (unsigned long long)(clock_us() - t));
    return 0;
}

static int st_flips(void)
{
    uint64_t n = (uint64_t)D.pitch * (uint64_t)D.h;
    if (mem_card(&D.buf, H_BUF, n, 1)) return failed(4, "no memory for a second picture");
    if (want_fail("flip")) fake_fail_after(30);
    const char *f = D.fail;
    if (!strncmp(f, "crash:", 6)) { d_fail_at = (int)kstrtoul(f + 6, 0, 0); D.fail[5] = 0; }
    D.attached = 1;
    D.attached_at = clock_us();
    vga_attach(&drv, D.self);
    arm_restore();                      /* now through vga_set_restore as well */
    DLOG(KLOG_INFO, "[4 flips] a second picture of %llu KiB in the card's memory; the display engine flips the desktop between it and the firmware's",
         (unsigned long long)(n >> 10));
    return 0;
}

/* everything back, in order: present hook, window, channels (the monitor stays lit: PRESERVE_HW), memory, client */
static void teardown(const char *why)
{
    if (D.attached) {
        D.attached = 0;
        vga_set_driver(0);              /* the firmware's framebuffer presents again, with the whole scene */
    }
    back_to_firmware(100000);
    ce_close();
    if (D.cl && (D.core.up || D.wnd.up)) {
        NV5070_CTRL_SET_RMFREE_FLAGS_PARAMS p;
        memset(&p, 0, sizeof p);
        p.flags = NV5070_CTRL_SET_RMFREE_FLAGS_PRESERVE_HW;
        NV_STATUS s = rm_ctrl(H_DISP, NV5070_CTRL_CMD_SET_RMFREE_FLAGS, &p, sizeof p);
        if (s) DLOG(KLOG_WARN, "PRESERVE_HW: status 0x%x", s);
    }
    if (D.cl) {
        chan_close(&D.wnd);
        chan_close(&D.core);
        mem_drop(&D.buf);
        mem_drop(&D.ntf);
        nvidia_kernel_rmapi_ops_t o;   /* the client, and everything still in it */
        memset(&o, 0, sizeof o);
        o.op = NV01_FREE;
        o.params.free.hRoot = D.cl;
        o.params.free.hObjectParent = 0;
        o.params.free.hObjectOld = D.cl;
        rmop(&o);
        D.cl = 0;
    }
    D.at = 0;
    if (why) DLOG(KLOG_NOTICE, "back to the firmware's picture: %s", why);
}

static void stages_task(void *arg)
{
    (void)arg;
    int (*const fn[LAST_STAGE + 1])(void) = { 0, st_look, st_core, st_window, st_flips, st_copy };
    for (int s = 1; s <= D.stage; s++) {
        if (fn[s]()) { teardown(D.why); return; }
        D.at = s;
    }
    DLOG(KLOG_INFO, "stopped after stage %d (%s)%s", D.at, stage_name[D.at], D.at < LAST_STAGE ? ", as asked" : "");
}

/* 180 s of flips: the mark goes; a desk that went down puts its things back from here (not on the compositor's way) */
static int poller(void *arg)
{
    (void)arg;
    if (D.fake) fake_tick();
    if (D.marked && D.attached && !D.down && clock_us() - D.attached_at > LAST_S * 1000000ull) {
        vfs_unlink(MARK);
        D.marked = 0;
        DLOG(KLOG_INFO, "%u flips in %u s, at most %llu us waited for one: it lasted", D.flips, LAST_S, (unsigned long long)D.wait_max_us);
    }
    return 0;
}

/* ------------------------------------------------------------ /proc/driver/nvidia/desk */
static void d_text(struct ptext *t)
{
    ptext_printf(t, "stage %d %s (asked %d)%s\n", D.at, stage_name[D.at], D.stage, D.fake ? ", stand-in" : "");
    if (D.why[0]) ptext_printf(t, "why %s\n", D.why);
    ptext_printf(t, "head %d window %d display %08x classes %04x %04x %04x\n", D.head, D.win, D.display, D.disp_cls, D.core_cls, D.win_cls);
    ptext_printf(t, "monitor %s %dx%d %d Hz\n", D.mfr[0] ? D.mfr : "-", D.mw, D.mh, D.mhz);
    ptext_printf(t, "attached %d down %d shown %s flips %u wait_max_us %llu\n", D.attached, D.down, D.shown < 0 ? "firmware" : "ours",
                 D.flips, (unsigned long long)D.wait_max_us);
    ptext_printf(t, "put %u get %u\n", D.wnd.put, D.wnd.up ? get_of(&D.wnd) : 0);
    ptext_printf(t, "copy up %d down %d engine %d kicks %llu copies %llu bytes %llu wait_max_us %llu cpu_rects %u\n", C.up, C.down,
                 C.engine ? C.idx : -1, (unsigned long long)C.kicks, (unsigned long long)C.copies, (unsigned long long)C.bytes,
                 (unsigned long long)C.wait_max_us, C.cpu_rects);
    if (D.fake) fake_text(t);
}

static long check_real(void)
{
    if (!D.attached) return -1;
    const uint32_t *s = vga_backbuf(), *p = D.shown < 0 ? D.fw_cpu : D.buf.cpu;
    long n = 0;
    for (int y = 0; y < D.h; y++)
        for (int x = 0; x < D.w; x++) n += (p[(size_t)y * (D.pitch / 4) + (size_t)x] & 0xffffff) != (s[(size_t)y * vga_w + (size_t)x] & 0xffffff);
    return n;
}

static int d_cmd(struct ptext *t, char *line)
{
    if (!strcmp(line, "stop")) { teardown("asked (stop)"); return 0; }
    if (!strcmp(line, "check")) {
        long n = D.fake ? fake_check() : check_real();
        ptext_printf(t, n < 0 ? "check: no picture of ours on screen\n" : "check: %ld pixels differ from the composed scene\n", n);
        DLOG(KLOG_INFO, "check: %ld pixels on screen differ from the composed scene", n);
        return 0;
    }
    ptext_printf(t, "stop, check\n");
    return -EINVAL;
}
static struct ptext_file d_file = { "/proc/driver/nvidia/desk", d_text, d_cmd, 0, 0 };

/* ------------------------------------------------------------ the add-on */
static void setting(const char *k, const char *v)
{
    if (!strcmp(k, "stage")) { D.stage = (int)kstrtoul(v, 0, 0); if (D.stage < 1) D.stage = 1; if (D.stage > LAST_STAGE) D.stage = LAST_STAGE; }
    else if (!strcmp(k, "fail")) strlcpy(D.fail, v, sizeof D.fail);
    else if (!strcmp(k, "fake")) D.fake = (int)kstrtoul(v, 0, 0) == 1;
}

static int on_file(void)
{
    char *d = 0;
    size_t n = 0;
    if (vfs_read_all(ON_FILE, (void **)&d, &n, 4096)) return 0;
    for (char *l = d, *e; d && l && *l; l = e) {
        char *w[2];
        if ((e = strchr(l, '\n'))) *e++ = 0;
        if (*l != '#' && ptext_words(l, w, 2) == 2) setting(w[0], w[1]);
    }
    if (d) kmfree(d);
    return 1;
}

/* the NVIDIA card (a display function of 10de, one we know before one we do not), and its row in nvdv_cards.c; 0: none */
static const struct pci_dev *desk_card(const struct nvcard **row)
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

static int desk_init(struct module *self)
{
    D.self = self;
    int on = on_file();
    static const char *const k[] = { "stage", "fail", "fake" };
    char key[24];
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
        ksnprintf(key, sizeof key, "desk.%s", k[i]);
        const char *v = kcmdline_get(key);
        if (v && *v) setting(k[i], v);
    }
    const struct nvcard *row = 0;
    const struct pci_dev *card = desk_card(&row);
    if (D.fake && card) { DLOG(KLOG_ERR, "desk.fake=1 beside a real NVIDIA card: refused"); return -EPERM; }
    if (!D.fake) {
        if (!card) { DLOG(KLOG_INFO, "no NVIDIA card here: nothing done"); return -ENODEV; }
        if (!row || !(row->flags & NVC_DESK)) {
            DLOG(KLOG_INFO, "10de:%04x (%s): nvidia-desk does not know its display engine: nothing done, the screen stays the firmware's picture",
                 card->device, row ? row->name : "not a card DeviOS knows");
            return -ENODEV;
        }
        uint64_t fb = (uint64_t)(uintptr_t)vga_fb();
        if (fb < card->bar[1] || fb >= card->bar[1] + card->bar_size[1]) {
            DLOG(KLOG_INFO, "the screen is shown by another graphics chip, not the %s: nothing done", row->name);
            return -ENODEV;
        }
        if (!on) { DLOG(KLOG_INFO, "off: %s is not there", ON_FILE); return -ENODEV; }
        if (!nvdv_ready || !nvdv_rmapi || !nvdv_ready()) { DLOG(KLOG_NOTICE, "nvidia.ko is not at step 11: nothing done"); return -ENODEV; }
    }
    struct vfs_stat st;
    if (!vfs_stat(MARK, &st)) {
        DLOG(KLOG_WARN, "the last start did not last (%s is there): left alone; remove it to try again", MARK);
        return -EBUSY;
    }
    if (D.fake && fake_start()) return -ENOMEM;
    ptext_add(&d_file, self);
    mod_poller_add(self, poller, 0);
    DLOG(KLOG_INFO, "the picture through the card%s, up to stage %d (%s)", D.fake ? " (stand-in)" : "", D.stage, stage_name[D.stage]);
    int r = mod_task_spawn(self, "nv-desk", stages_task, 0, 64 * 1024);
    return r < 0 ? r : 0;
}

static void desk_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    teardown(D.at ? "the add-on is unloaded" : 0);
    if (D.marked && !D.why[0]) { vfs_unlink(MARK); D.marked = 0; }      /* an unload in order; after a failure the mark stays */
    if (D.fake) fake_stop();
}

MOD_INFO_BEGIN("nvidia-desk", "1.0", "the desktop's picture through the NVIDIA card's display engine")
    .depends = "",
    .init = desk_init, .exit = desk_exit,
MOD_INFO_END
