// SPDX-License-Identifier: MIT
/* nvdesk_fake.c -- the stand-in for guests (desk.fake=1): NVIDIA's core as nvdv_kapi.c would answer, and a display
 * engine made of memory behind it.  It knows the objects nvidia-desk asks for, gives out "card memory" from RAM, reads
 * both channels' push buffers as the engine would (from GET to PUT, JUMPs too), checks every method, and carries out a
 * window update at the next vblank (60 Hz of the clock): notifier FINISHED, and the picture copied onto the guest's own
 * framebuffer, which stands for the monitor.  So what the guest shows is what the monitor would show.
 *
 * Checked: only methods of the window class that nvidia-desk is meant to send; none on the core channel; the picture's
 * address in a memory object, 16-byte aligned, PHYSICAL_NVM, pitch kind, enabled; size, pitch and format X8R8G8B8 for the
 * desktop's mode; BEGIN_MODE NON_TEARING; the notifier inside its object; at most one update waiting; and behind every
 * flip, written but not sent, the update that puts the firmware's picture back (what a crash would send).  Each wrong
 * thing is counted and the first ones logged.  PRESERVE_HW has to be set before a channel is freed.
 *
 * The copy engine (stage 5): the address space, virtual addresses and their mapping, the host channel with its USERD, the
 * copy object, the doorbell page.  A GPFIFO entry is carried out only after the doorbell (as the host does), its methods
 * are checked (SET_OBJECT with the id RM gave, physical source in the composed scene, physical target inside the firmware's
 * picture or a memory object, pitch layout, a semaphore release with a flush) and the copies are done with the CPU. */
#include "nvdesk.h"
#include "ptext.h"
#include "mem.h"
#include "uproc.h"
#include "vga.h"
#include "class/cl0000.h"
#include "class/cl0002.h"
#include "class/cl0040.h"
#include "class/cl0073.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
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

#define FW_SIZE  (16ull << 20)          /* the firmware's picture: offsets below this are the guest's framebuffer itself */
#define RAM_PAGES 5120u                 /* 20 MiB of "card memory" behind it */
#define NOBJ 32
#define CLIENT 0xc11e0001u
#define VA_BASE 0x2000000000ull
#define CE_ID   0x00c4cab5u             /* what GET_CLASS_ENGINEID answers; SET_OBJECT has to send it */

struct fobj { NvHandle h, parent; NvU32 cls; uint64_t off, size; NvHandle mem; volatile uint32_t *ctl; int inst;
              uint32_t engine, token, gpget; int bound, sched; };
struct fwin {                           /* a window's state as the engine holds it: assembly (asy) and armed */
    uint32_t size, storage, pitch, params, point, size_in, size_out, present, ntf_hi, ntf_lo, ntf_ctl, iso_hi, iso_lo;
};
static struct {
    int on;
    uint64_t ram;                       /* physical, identity-mapped */
    uint64_t next;                      /* the next free offset */
    struct fobj o[NOBJ];
    struct fwin asy, arm;
    int waiting;                        /* an update that lands at the next vblank */
    uint64_t waiting_vb;
    uint64_t vb;                        /* vblanks so far */
    uint32_t *screen;                   /* the guest's framebuffer: the monitor */
    int spitch;
    uint32_t updates, landed, bad, core_methods, jumps, restores_ok, restores_bad, preserve, freed_unpreserved;
    uint32_t fail_after;
    int armed_fw;
    uint64_t va_next;
    /* the copy engine's state */
    uint32_t ce_kicks, ce_copies, ce_sems, ce_hang_after;
    uint64_t ce_bytes;
    int ce_obj;
    uint32_t sem_a, sem_b, sem_p, src_mode, dst_mode, in_hi, in_lo, out_hi, out_lo, pitch_in, pitch_out, len, count;
    int busy;
} F;

static void bad(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void bad(const char *fmt, ...)
{
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (F.bad++ < 12) DLOG(KLOG_ERR, "stand-in: %s", b);
}

uint64_t fake_fw_offset(void) { return 0; }
void fake_fail_after(uint32_t flips) { F.fail_after = flips ? flips : 1; }
void fake_ce_hang_after(uint32_t kicks) { F.ce_hang_after = kicks ? kicks : 1; }

int fake_start(void)
{
    if (F.on) return 0;
    if (!(F.ram = pm_alloc_contig(RAM_PAGES))) return -ENOMEM;
    F.next = FW_SIZE;
    F.va_next = VA_BASE;
    F.screen = vga_fb();
    F.spitch = vga_fb_pitch();
    F.armed_fw = 1;
    F.on = 1;
    DLOG(KLOG_NOTICE, "stand-in: NVIDIA's core and a display engine made of memory (%u KiB of card memory)", RAM_PAGES * 4);
    return 0;
}

void fake_stop(void) { F.on = 0; }     /* the pages stay: the guest's test ends with it */

static struct fobj *find(NvHandle h)
{
    if (!h) return 0;
    for (int i = 0; i < NOBJ; i++) if (F.o[i].h == h) return &F.o[i];
    return 0;
}

static void *cpu_of(uint64_t off)
{
    if (off < FW_SIZE || off >= F.next) return 0;
    return (void *)(uintptr_t)(F.ram + (off - FW_SIZE));
}

static struct fobj *mem_at(uint64_t off, uint64_t len)
{
    for (int i = 0; i < NOBJ; i++)
        if (F.o[i].h && F.o[i].cls == NV01_MEMORY_LOCAL_USER && off >= F.o[i].off && off + len <= F.o[i].off + F.o[i].size) return &F.o[i];
    return 0;
}

/* a virtual address of the channel's address space: through the NV50_MEMORY_VIRTUAL block that holds it to its memory */
static void *va_cpu(uint64_t va, uint64_t len)
{
    for (int i = 0; i < NOBJ; i++) {
        struct fobj *o = &F.o[i];
        if (!o->h || o->cls != NV50_MEMORY_VIRTUAL || !o->mem || va < o->off || va + len > o->off + o->size) continue;
        struct fobj *m = find(o->mem);
        return m ? cpu_of(m->off + (va - o->off)) : 0;
    }
    return 0;
}

/* ------------------------------------------------------------ the engine */
static uint64_t addr(uint32_t hi, uint32_t lo) { return (uint64_t)hi << 32 | (lo & 0xfffffff0u); }

/* the monitor shows the armed picture: the firmware's is the guest's framebuffer itself, the others are memory of ours */
static void scan_out(void) { F.armed_fw = addr(F.arm.iso_hi, F.arm.iso_lo) < FW_SIZE; }

static void land(void)
{
    F.arm = F.asy;
    F.waiting = 0;
    F.landed++;
    if (F.arm.ntf_lo & 1) {
        uint64_t na = addr(F.arm.ntf_hi, F.arm.ntf_lo);
        volatile uint32_t *n = cpu_of(na);
        if (n) n[NV_DISP_NOTIFIER__0 / 4] = DRF_DEF(_DISP, _NOTIFIER__0, _STATUS, _FINISHED);
    }
    scan_out();
}

static void check_update(void)
{
    struct fwin *s = &F.asy;
    uint64_t a = addr(s->iso_hi, s->iso_lo);
    uint32_t w = DRF_VAL(CA7E, _SET_SIZE, _WIDTH, s->size), h = DRF_VAL(CA7E, _SET_SIZE, _HEIGHT, s->size);
    uint32_t pitch = DRF_VAL(CA7E, _SET_PLANAR_STORAGE, _PITCH, s->pitch) * 64u;
    if (!(s->iso_lo & 1)) bad("an update with the picture switched off");
    if (DRF_VAL(CA7E, _SET_SURFACE_ADDRESS_LO_ISO, _TARGET, s->iso_lo) != NVCA7E_SET_SURFACE_ADDRESS_LO_ISO_TARGET_PHYSICAL_NVM) bad("the picture is not in the card's memory");
    if (DRF_VAL(CA7E, _SET_SURFACE_ADDRESS_LO_ISO, _KIND, s->iso_lo) != NVCA7E_SET_SURFACE_ADDRESS_LO_ISO_KIND_PITCH) bad("the picture is not pitch linear");
    if ((int)w != vga_w || (int)h != vga_h) bad("size %ux%u, the mode is %dx%d", w, h, vga_w, vga_h);
    if (pitch < w * 4) bad("pitch %u for %u pixels", pitch, w);
    if (DRF_VAL(CA7E, _SET_PARAMS, _FORMAT, s->params) != NVCA7E_SET_PARAMS_FORMAT_X8R8G8B8) bad("format %02x", DRF_VAL(CA7E, _SET_PARAMS, _FORMAT, s->params));
    if (DRF_VAL(CA7E, _SET_PRESENT_CONTROL, _BEGIN_MODE, s->present) != NVCA7E_SET_PRESENT_CONTROL_BEGIN_MODE_NON_TEARING) bad("flips may tear");
    if (s->size_in != s->size || s->size_out != s->size || s->point) bad("the window is moved or scaled");
    if (a >= FW_SIZE && !mem_at(a, (uint64_t)pitch * h)) bad("the picture at %llx is in no memory object", (unsigned long long)a);
    if ((s->ntf_lo & 1) && !mem_at(addr(s->ntf_hi, s->ntf_lo), 16)) bad("the notifier is in no memory object");
}

/* one method of the window class into its assembly state; 1 for UPDATE */
static int win_method(uint32_t m, uint32_t v)
{
    struct fwin *s = &F.asy;
    switch (m) {
    case NVCA7E_SET_PRESENT_CONTROL: s->present = v; return 0;
    case NVCA7E_SET_SIZE: s->size = v; return 0;
    case NVCA7E_SET_STORAGE: s->storage = v; return 0;
    case NVCA7E_SET_PLANAR_STORAGE(0): s->pitch = v; return 0;
    case NVCA7E_SET_PARAMS: s->params = v; return 0;
    case NVCA7E_SET_POINT_IN(0): s->point = v; return 0;
    case NVCA7E_SET_SIZE_IN: s->size_in = v; return 0;
    case NVCA7E_SET_SIZE_OUT: s->size_out = v; return 0;
    case NVCA7E_SET_SURFACE_ADDRESS_HI_NOTIFIER: s->ntf_hi = v; return 0;
    case NVCA7E_SET_SURFACE_ADDRESS_LO_NOTIFIER: s->ntf_lo = v; return 0;
    case NVCA7E_SET_NOTIFIER_CONTROL: s->ntf_ctl = v; return 0;
    case NVCA7E_SET_SURFACE_ADDRESS_HI_ISO(0): s->iso_hi = v; return 0;
    case NVCA7E_SET_SURFACE_ADDRESS_LO_ISO(0): s->iso_lo = v; return 0;
    case NVCA7E_UPDATE:
        if (!(v & 1)) bad("an update without RELEASE_ELV");
        return 1;
    }
    bad("window method %03x (%08x) is not one nvidia-desk sends", m, v);
    return 0;
}

/* a channel's methods from GET to PUT; the window stops before a second update while one waits */
static void run_channel(struct fobj *c)
{
    struct fobj *pb = find(find(c->mem) ? find(c->mem)->mem : 0);
    volatile uint32_t *ctl = c->ctl;
    if (!pb || !ctl) return;
    volatile uint32_t *b = cpu_of(pb->off);
    uint32_t get = ctl[1], put = ctl[0], n = 0;
    while (get != put && n++ < 1024) {
        if (get >= 4096) { bad("GET %u is outside the push buffer", get); break; }
        uint32_t hd = b[get / 4], op = DRF_VAL(CA7E, _DMA, _OPCODE, hd);
        if (op == NVCA7E_DMA_OPCODE_JUMP) { F.jumps++; get = hd & 0xfffc; continue; }
        if (op != NVCA7E_DMA_OPCODE_METHOD) { bad("opcode %u at %u", op, get); get += 4; continue; }
        uint32_t cnt = DRF_VAL(CA7E, _DMA, _METHOD_COUNT, hd), m = hd & 0xfffc;
        if (c->cls == NVCA7D_CORE_CHANNEL_DMA) { F.core_methods += cnt; get += 4 + 4 * cnt; continue; }
        int upd = 0;
        for (uint32_t i = 0; i < cnt; i++) upd |= win_method(m + 4 * i, b[get / 4 + 1 + i]);
        if (upd) {
            if (F.waiting) break;       /* the engine waits; GET stays before this update */
            check_update();
            F.updates++;
            F.waiting = 1;
            F.waiting_vb = F.vb;
        }
        get += 4 + 4 * cnt;
    }
    ctl[1] = get;
}

/* what a crash would send: the update behind PUT, written but not sent, has to show the firmware's picture */
static void check_restore(struct fobj *c)
{
    struct fobj *pb = find(find(c->mem) ? find(c->mem)->mem : 0);
    if (!pb || !c->ctl) return;
    volatile uint32_t *b = cpu_of(pb->off);
    uint32_t at = c->ctl[0], hi = ~0u, lo = 0;
    int upd = 0;
    for (int k = 0; k < 6 && at + 8 <= 4096; k++, at += 8) {
        uint32_t m = b[at / 4] & 0xfffc, v = b[at / 4 + 1];
        if (m == NVCA7E_SET_SURFACE_ADDRESS_HI_ISO(0)) hi = v;
        if (m == NVCA7E_SET_SURFACE_ADDRESS_LO_ISO(0)) lo = v;
        if (m == NVCA7E_UPDATE) upd = 1;
    }
    if (upd && hi == 0 && (lo & 1) && addr(hi, lo) < FW_SIZE) F.restores_ok++;
    else { F.restores_bad++; bad("no update to the firmware's picture waits behind PUT %u", c->ctl[0]); }
}

/* ------------------------------------------------------------ the copy engine */
static void ce_launch(uint32_t v)
{
    if (!F.ce_obj) bad("LAUNCH_DMA before SET_OBJECT");
    uint32_t type = DRF_VAL(A0B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, v);
    if (type != NVA0B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NONE) {
        if (!DRF_VAL(A0B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, v) || !DRF_VAL(A0B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, v) ||
            !DRF_VAL(A0B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, v) || DRF_VAL(A0B5, _LAUNCH_DMA, _REMAP_ENABLE, v)) {
            bad("a copy that is not a plain pitch rectangle (%08x)", v);
            return;
        }
        if (DRF_VAL(A0B5, _LAUNCH_DMA, _SRC_TYPE, v) != NVA0B5_LAUNCH_DMA_SRC_TYPE_PHYSICAL ||
            DRF_VAL(A0B5, _LAUNCH_DMA, _DST_TYPE, v) != NVA0B5_LAUNCH_DMA_DST_TYPE_PHYSICAL ||
            F.src_mode != NVA0B5_SET_SRC_PHYS_MODE_TARGET_COHERENT_SYSMEM || F.dst_mode != NVA0B5_SET_DST_PHYS_MODE_TARGET_LOCAL_FB) {
            bad("a copy from or to the wrong place (%08x, modes %u %u)", v, F.src_mode, F.dst_mode);
            return;
        }
        uint64_t src = (uint64_t)F.in_hi << 32 | F.in_lo, dst = (uint64_t)F.out_hi << 32 | F.out_lo;
        uint64_t sb = (uint64_t)(uintptr_t)vga_backbuf(), se = sb + (uint64_t)vga_w * (uint64_t)vga_h * 4u;
        uint64_t sx = F.count ? (uint64_t)(F.count - 1) * F.pitch_in + F.len : 0, dx = F.count ? (uint64_t)(F.count - 1) * F.pitch_out + F.len : 0;
        if (!F.len || !F.count || src < sb || src + sx > se || F.pitch_in != (uint32_t)vga_w * 4u) {
            bad("a copy from outside the composed scene (%llx, %u x %u, pitch %u)", (unsigned long long)src, F.len, F.count, F.pitch_in);
            return;
        }
        uint8_t *d;
        if (dst < FW_SIZE) {
            if (dst + dx > (uint64_t)F.spitch * 4u * (uint64_t)vga_h || F.pitch_out != (uint32_t)F.spitch * 4u) {
                bad("a copy past the firmware's picture (%llx)", (unsigned long long)dst);
                return;
            }
            d = (uint8_t *)F.screen + dst;
        } else {
            if (!mem_at(dst, dx)) { bad("a copy to %llx, in no memory object", (unsigned long long)dst); return; }
            d = cpu_of(dst);
        }
        for (uint32_t j = 0; j < F.count; j++)
            memcpy(d + (size_t)j * F.pitch_out, (const uint8_t *)(uintptr_t)src + (size_t)j * F.pitch_in, F.len);
        F.ce_copies++;
        F.ce_bytes += (uint64_t)F.len * F.count;
    }
    uint32_t sem = DRF_VAL(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, v);
    if (sem == NVA0B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_ONE_WORD_SEMAPHORE) {
        if (!DRF_VAL(A0B5, _LAUNCH_DMA, _FLUSH_ENABLE, v)) bad("a semaphore release without a flush");
        volatile uint32_t *p = va_cpu((uint64_t)F.sem_a << 32 | F.sem_b, 4);
        if (!p) { bad("the semaphore at %llx is in no mapped memory", (unsigned long long)((uint64_t)F.sem_a << 32 | F.sem_b)); return; }
        __asm__ volatile ("mfence" ::: "memory");
        *p = F.sem_p;
        F.ce_sems++;
    } else if (sem) bad("semaphore type %u", sem);
}

static void ce_method(uint32_t sub, uint32_t m, uint32_t v)
{
    if (sub != NVA06F_SUBCHANNEL_COPY_ENGINE) { bad("method %03x on subchannel %u", m, sub); return; }
    switch (m) {
    case 0: F.ce_obj = v == CE_ID; if (!F.ce_obj) bad("SET_OBJECT %08x, RM said %08x", v, CE_ID); return;
    case NVA0B5_SET_SEMAPHORE_A: F.sem_a = v; return;
    case NVA0B5_SET_SEMAPHORE_B: F.sem_b = v; return;
    case NVA0B5_SET_SEMAPHORE_PAYLOAD: F.sem_p = v; return;
    case NVA0B5_SET_SRC_PHYS_MODE: F.src_mode = v; return;
    case NVA0B5_SET_DST_PHYS_MODE: F.dst_mode = v; return;
    case NVA0B5_OFFSET_IN_UPPER: F.in_hi = v; return;
    case NVA0B5_OFFSET_IN_UPPER + 4: F.in_lo = v; return;
    case NVA0B5_OFFSET_OUT_UPPER: F.out_hi = v; return;
    case NVA0B5_OFFSET_OUT_UPPER + 4: F.out_lo = v; return;
    case NVA0B5_PITCH_IN: F.pitch_in = v; return;
    case NVA0B5_PITCH_OUT: F.pitch_out = v; return;
    case NVA0B5_LINE_LENGTH_IN: F.len = v; return;
    case NVA0B5_LINE_COUNT: F.count = v; return;
    case NVA0B5_LAUNCH_DMA: ce_launch(v); return;
    }
    bad("copy method %03x (%08x) is not one nvidia-desk sends", m, v);
}

/* the host: GPFIFO entries from GET to GP_PUT, only after the doorbell */
static void run_gpfifo(struct fobj *c)
{
    struct fobj *u = find(c->mem), *um = 0;
    for (int i = 0; i < NOBJ; i++) if (F.o[i].h && F.o[i].cls == HOPPER_USERMODE_A) um = &F.o[i];
    if (!u || !um || !um->ctl || !c->sched) return;
    volatile uint32_t *bell = &um->ctl[NVC361_NOTIFY_CHANNEL_PENDING / 4];
    if (*bell != c->token) return;      /* no doorbell (yet): the host does not look */
    *bell = 0;
    volatile Nvca6fControl *ud = cpu_of(u->off);
    volatile uint32_t *gp = va_cpu(c->off, (uint64_t)c->inst * 8u);
    if (!ud || !gp) { bad("USERD or GPFIFO not in memory"); return; }
    uint32_t put = ud->GPPut;
    if (put >= (uint32_t)c->inst) { bad("GP_PUT %u past %d entries", put, c->inst); return; }
    while (c->gpget != put) {
        if (F.ce_hang_after && F.ce_kicks >= F.ce_hang_after) return;      /* desk.fail=copy: the engine stops */
        uint32_t e0 = gp[2 * c->gpget], e1 = gp[2 * c->gpget + 1];
        uint64_t va = (e0 & ~3u) | (uint64_t)DRF_VAL(CA6F, _GP_ENTRY1, _GET_HI, e1) << 32;
        uint32_t n = DRF_VAL(CA6F, _GP_ENTRY1, _LENGTH, e1);
        volatile uint32_t *pb = va_cpu(va, (uint64_t)n * 4u);
        if (!pb || !n) bad("GPFIFO entry %u: %u words at %llx, not in mapped memory", c->gpget, n, (unsigned long long)va);
        else
            for (uint32_t at = 0; at < n;) {
                uint32_t hd = pb[at];
                if (DRF_VAL(C46F, _DMA, _SEC_OP, hd) != NVC46F_DMA_SEC_OP_INC_METHOD) { bad("method header %08x", hd); break; }
                uint32_t cnt = DRF_VAL(C46F, _DMA, _METHOD_COUNT, hd), sub = DRF_VAL(C46F, _DMA, _METHOD_SUBCHANNEL, hd);
                uint32_t m = DRF_VAL(C46F, _DMA, _METHOD_ADDRESS, hd) << 2;
                if (at + 1 + cnt > n) { bad("methods past the entry's end"); break; }
                for (uint32_t i = 0; i < cnt; i++) ce_method(sub, m + 4 * i, pb[at + 1 + i]);
                at += 1 + cnt;
            }
        c->gpget = (c->gpget + 1) % (uint32_t)c->inst;
        F.ce_kicks++;
    }
}

void fake_tick(void)
{
    if (!F.on) return;
    if (__atomic_exchange_n(&F.busy, 1, __ATOMIC_ACQUIRE)) return;     /* the poller and a wait at the same time */
    uint64_t vb = clock_us() / 16667u;
    int new_vb = vb != F.vb;
    F.vb = vb;
    for (int i = 0; i < NOBJ; i++) {
        struct fobj *c = &F.o[i];
        if (!c->h || !c->ctl) continue;
        if (c->cls == NVCA7E_WINDOW_CHANNEL_DMA && F.waiting && F.vb > F.waiting_vb && !(F.fail_after && F.landed >= F.fail_after)) {
            land();
            check_restore(c);
        }
        (void)new_vb;
        if (c->cls == NVCA7D_CORE_CHANNEL_DMA || c->cls == NVCA7E_WINDOW_CHANNEL_DMA) run_channel(c);
    }
    for (int i = 0; i < NOBJ; i++)
        if (F.o[i].h && (F.o[i].cls == BLACKWELL_CHANNEL_GPFIFO_B || F.o[i].cls == BLACKWELL_CHANNEL_GPFIFO_A)) run_gpfifo(&F.o[i]);
    __atomic_store_n(&F.busy, 0, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------ RM's answers */
static const uint8_t edid[128] = {           /* a made-up monitor "DVF", 53x30 cm, 1920x1080 at 60 Hz (148.5 MHz) */
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x12, 0xc6, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x22, 0x01, 0x03, 0x80, 0x35, 0x1e, 0x78, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
    0x45, 0x00, 0x13, 0x2b, 0x21, 0x00, 0x00, 0x1e,
};

static struct fobj *add(NvHandle h, NvHandle parent, NvU32 cls)
{
    if (find(h)) return 0;
    for (int i = 0; i < NOBJ; i++) if (!F.o[i].h) { F.o[i] = (struct fobj){ .h = h, .parent = parent, .cls = cls }; return &F.o[i]; }
    return 0;
}

static NV_STATUS f_alloc(NVOS64_PARAMETERS *a)
{
    void *p = NvP64_VALUE(a->pAllocParms);
    if (a->hClass == NV01_ROOT) { *(NvHandle *)p = CLIENT; a->hObjectNew = CLIENT; return NV_OK; }
    if (a->hRoot != CLIENT) return NV_ERR_INVALID_CLIENT;
    if (a->hObjectParent != CLIENT && !find(a->hObjectParent)) return NV_ERR_INVALID_OBJECT_PARENT;
    NvU32 pcls = find(a->hObjectParent) ? find(a->hObjectParent)->cls : 0;
    switch (a->hClass) {
    case NV01_DEVICE_0: case NV20_SUBDEVICE_0: case NV04_DISPLAY_COMMON: case NVCA70_DISPLAY: break;
    case NV01_MEMORY_LOCAL_USER: {
        NV_MEMORY_ALLOCATION_PARAMS *m = p;
        uint64_t size = (m->size + 0xffff) & ~0xffffull;
        if (F.next + size > FW_SIZE + RAM_PAGES * 4096ull) return NV_ERR_NO_MEMORY;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
        o->off = F.next;
        o->size = size;
        F.next += size;
        memset(cpu_of(o->off), 0, (size_t)size);
        return NV_OK;
    }
    case NV01_CONTEXT_DMA: {
        NV_CONTEXT_DMA_ALLOCATION_PARAMS *d = p;
        struct fobj *m = find(d->hMemory);
        if (!m || m->cls != NV01_MEMORY_LOCAL_USER) return NV_ERR_INVALID_OBJECT_HANDLE;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
        o->mem = d->hMemory;
        return NV_OK;
    }
    case NVCA7D_CORE_CHANNEL_DMA: case NVCA7E_WINDOW_CHANNEL_DMA: {
        NV50VAIO_CHANNELDMA_ALLOCATION_PARAMETERS *c = p;
        struct fobj *d = find(c->hObjectBuffer);
        if (!d || d->cls != NV01_CONTEXT_DMA) return NV_ERR_INVALID_OBJECT_HANDLE;
        if (!find(a->hObjectParent) || find(a->hObjectParent)->cls != NVCA70_DISPLAY) return NV_ERR_INVALID_OBJECT_PARENT;
        if (a->hClass == NVCA7E_WINDOW_CHANNEL_DMA) {
            int core = 0;
            for (int i = 0; i < NOBJ; i++) core |= F.o[i].h && F.o[i].cls == NVCA7D_CORE_CHANNEL_DMA;
            if (!core) return NV_ERR_INVALID_STATE;     /* as nvidia-modeset: the core channel first */
        }
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o || !(o->ctl = kzalloc(4096))) return NV_ERR_NO_MEMORY;
        o->mem = c->hObjectBuffer;
        o->inst = (int)c->channelInstance;
        return NV_OK;
    }
    case NV01_MEMORY_VIRTUAL: {
        NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS *v = p;
        if (pcls != NV01_DEVICE_0 || v->hVASpace) return NV_ERR_INVALID_ARGUMENT;
        break;
    }
    case NV50_MEMORY_VIRTUAL: {
        NV_MEMORY_ALLOCATION_PARAMS *m = p;
        if (!(m->flags & NVOS32_ALLOC_FLAGS_VIRTUAL) || !m->size) return NV_ERR_INVALID_ARGUMENT;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
        o->size = (m->size + 0xffff) & ~0xffffull;
        o->off = F.va_next;
        F.va_next += o->size;
        m->offset = o->off;
        return NV_OK;
    }
    case HOPPER_USERMODE_A: {
        NV_HOPPER_USERMODE_A_PARAMS *u = p;
        if (pcls != NV20_SUBDEVICE_0 || !u || !u->bBar1Mapping || u->bPriv) return NV_ERR_INVALID_ARGUMENT;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o || !(o->ctl = kzalloc(NVC361_NV_USERMODE__SIZE))) return NV_ERR_NO_MEMORY;
        return NV_OK;
    }
    case BLACKWELL_CHANNEL_GPFIFO_B: case BLACKWELL_CHANNEL_GPFIFO_A: {
        NV_CHANNEL_ALLOC_PARAMS *c = p;
        struct fobj *vs = find(c->hObjectBuffer), *u = find(c->hUserdMemory[0]);
        if (pcls != NV01_DEVICE_0 || !vs || vs->cls != NV01_MEMORY_VIRTUAL || c->hVASpace) return NV_ERR_INVALID_ARGUMENT;
        if (!u || u->cls != NV01_MEMORY_LOCAL_USER || c->userdOffset[0] || !NV2080_ENGINE_TYPE_IS_COPY(c->engineType)) return NV_ERR_INVALID_ARGUMENT;
        if (!c->gpFifoEntries || (c->gpFifoEntries & (c->gpFifoEntries - 1)) || !va_cpu(c->gpFifoOffset, c->gpFifoEntries * 8ull))
            return NV_ERR_INVALID_ARGUMENT;
        struct fobj *o = add(a->hObjectNew, a->hObjectParent, a->hClass);
        if (!o) return NV_ERR_INSUFFICIENT_RESOURCES;
        o->off = c->gpFifoOffset;
        o->inst = (int)c->gpFifoEntries;
        o->mem = c->hUserdMemory[0];
        o->engine = c->engineType;
        o->token = 0x5a00u + (uint32_t)(o - F.o);
        return NV_OK;
    }
    case BLACKWELL_DMA_COPY_B: case BLACKWELL_DMA_COPY_A: {
        NVB0B5_ALLOCATION_PARAMETERS *c = p;
        struct fobj *ch = find(a->hObjectParent);
        if (!ch || (ch->cls != BLACKWELL_CHANNEL_GPFIFO_B && ch->cls != BLACKWELL_CHANNEL_GPFIFO_A)) return NV_ERR_INVALID_OBJECT_PARENT;
        if (c->version != NVB0B5_ALLOCATION_PARAMETERS_VERSION_1 || c->engineType != ch->engine) return NV_ERR_INVALID_ARGUMENT;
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
    if (c->hClient != CLIENT || !o) return NV_ERR_INVALID_OBJECT_HANDLE;
    switch (c->cmd) {
    case NV0073_CTRL_CMD_SYSTEM_GET_ACTIVE: {
        NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS *a = p;
        a->displayId = a->head == 0 ? 0x100 : 0;
        return NV_OK;
    }
    case NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2: {
        NV0073_CTRL_SPECIFIC_GET_EDID_V2_PARAMS *e = p;
        if (e->displayId != 0x100) return NV_ERR_INVALID_ARGUMENT;
        memcpy(e->edidBuffer, edid, 128);
        uint8_t s = 0;
        for (int i = 0; i < 127; i++) s = (uint8_t)(s + edid[i]);
        e->edidBuffer[127] = (uint8_t)(0x100 - s);
        e->bufferSize = 128;
        return NV_OK;
    }
    case NV0041_CTRL_CMD_GET_SURFACE_PHYS_ATTR: {
        NV0041_CTRL_GET_SURFACE_PHYS_ATTR_PARAMS *a = p;
        if (o->cls != NV01_MEMORY_LOCAL_USER) return NV_ERR_INVALID_OBJECT_HANDLE;
        a->memOffset = o->off;
        a->memAperture = NV0041_CTRL_CMD_GET_SURFACE_PHYS_ATTR_APERTURE_VIDMEM;
        return NV_OK;
    }
    case NV2080_CTRL_CMD_CE_GET_CAPS_V2: {          /* COPY0 and 1 are the graphics engine's, COPY2 reads the computer's memory */
        NV2080_CTRL_CE_GET_CAPS_V2_PARAMS *a = p;
        if (o->cls != NV20_SUBDEVICE_0) return NV_ERR_INVALID_OBJECT_HANDLE;
        memset(a->capsTbl, 0, sizeof a->capsTbl);
        if (a->ceEngineType == NV2080_ENGINE_TYPE_COPY(0) || a->ceEngineType == NV2080_ENGINE_TYPE_COPY(1)) a->capsTbl[0] = 0x01;
        else if (a->ceEngineType == NV2080_ENGINE_TYPE_COPY(2)) a->capsTbl[0] = 0x04;
        else if (a->ceEngineType != NV2080_ENGINE_TYPE_COPY(3)) return NV_ERR_INVALID_ARGUMENT;
        return NV_OK;
    }
    case NVA06F_CTRL_CMD_BIND: {
        NVA06F_CTRL_BIND_PARAMS *a = p;
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B && o->cls != BLACKWELL_CHANNEL_GPFIFO_A) return NV_ERR_INVALID_OBJECT_HANDLE;
        if (a->engineType != o->engine) return NV_ERR_INVALID_ARGUMENT;
        o->bound = 1;
        return NV_OK;
    }
    case NVA06F_CTRL_CMD_GPFIFO_SCHEDULE: {
        NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS *a = p;
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B && o->cls != BLACKWELL_CHANNEL_GPFIFO_A) return NV_ERR_INVALID_OBJECT_HANDLE;
        if (!o->bound) return NV_ERR_INVALID_STATE;
        o->sched = a->bEnable;
        return NV_OK;
    }
    case NV906F_CTRL_GET_CLASS_ENGINEID: {
        NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS *a = p;
        struct fobj *ce = find(a->hObject);
        if (!ce || ce->parent != o->h || (ce->cls != BLACKWELL_DMA_COPY_B && ce->cls != BLACKWELL_DMA_COPY_A)) return NV_ERR_INVALID_OBJECT_HANDLE;
        a->classEngineID = CE_ID;
        a->classID = ce->cls;
        return NV_OK;
    }
    case NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN: {
        NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS *a = p;
        if (o->cls != BLACKWELL_CHANNEL_GPFIFO_B && o->cls != BLACKWELL_CHANNEL_GPFIFO_A) return NV_ERR_INVALID_OBJECT_HANDLE;
        a->workSubmitToken = o->token;
        return NV_OK;
    }
    case NV5070_CTRL_CMD_SET_RMFREE_FLAGS: {
        NV5070_CTRL_SET_RMFREE_FLAGS_PARAMS *a = p;
        if (o->cls != NVCA70_DISPLAY) return NV_ERR_INVALID_OBJECT_HANDLE;
        F.preserve = a->flags & NV5070_CTRL_SET_RMFREE_FLAGS_PRESERVE_HW;
        return NV_OK;
    }
    }
    return NV_ERR_NOT_SUPPORTED;
}

static void drop(struct fobj *o)
{
    if ((o->cls == NVCA7D_CORE_CHANNEL_DMA || o->cls == NVCA7E_WINDOW_CHANNEL_DMA) && !F.preserve) {
        F.freed_unpreserved++;
        bad("channel %04x freed without PRESERVE_HW: the monitor would go dark", o->cls);
    } else if (o->cls == NVCA7D_CORE_CHANNEL_DMA || o->cls == NVCA7E_WINDOW_CHANNEL_DMA)
        DLOG(KLOG_INFO, "stand-in: channel %04x freed with PRESERVE_HW; the monitor shows %s", o->cls,
             F.armed_fw ? "the firmware's picture" : "a picture of nvidia-desk");
    if (o->ctl) kmfree((void *)o->ctl);
    memset(o, 0, sizeof *o);
}

int fake_rmapi(nvidia_kernel_rmapi_ops_t *x)
{
    if (!F.on) return -ENODEV;
    switch (x->op) {
    case NV04_ALLOC: x->params.alloc.status = f_alloc(&x->params.alloc); return 0;
    case NV04_CONTROL: x->params.control.status = f_control(&x->params.control); return 0;
    case NV01_FREE: {
        NVOS00_PARAMETERS *f = &x->params.free;
        if (f->hObjectOld == CLIENT) { for (int i = 0; i < NOBJ; i++) if (F.o[i].h) drop(&F.o[i]); f->status = NV_OK; return 0; }
        struct fobj *o = find(f->hObjectOld);
        if (o) drop(o);
        f->status = o ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        return 0;
    }
    case NV04_MAP_MEMORY: {
        NVOS33_PARAMETERS *m = &x->params.mapMemory;
        struct fobj *o = find(m->hMemory);
        void *cpu = !o ? 0 : o->ctl ? (void *)o->ctl : o->cls == NV01_MEMORY_LOCAL_USER ? cpu_of(o->off) : 0;
        m->pLinearAddress = NV_PTR_TO_NvP64(cpu);
        m->status = cpu ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        return 0;
    }
    case NV04_UNMAP_MEMORY: x->params.unmapMemory.status = NV_OK; return 0;
    case NV04_MAP_MEMORY_DMA: {
        NVOS46_PARAMETERS *m = &x->params.mapMemoryDma;
        struct fobj *v = find(m->hDma), *mem = find(m->hMemory);
        if (m->hClient != CLIENT || !v || v->cls != NV50_MEMORY_VIRTUAL || !mem || mem->cls != NV01_MEMORY_LOCAL_USER ||
            m->offset + m->length > mem->size || m->dmaOffset + m->length > v->size) {
            m->status = NV_ERR_INVALID_ARGUMENT;
            return 0;
        }
        v->mem = m->hMemory;
        m->dmaOffset = v->off + m->dmaOffset;
        m->status = NV_OK;
        return 0;
    }
    case NV04_UNMAP_MEMORY_DMA: {
        struct fobj *v = find(x->params.unmapMemoryDma.hDma);
        if (v && v->cls == NV50_MEMORY_VIRTUAL) v->mem = 0;
        x->params.unmapMemoryDma.status = v ? NV_OK : NV_ERR_INVALID_OBJECT_HANDLE;
        return 0;
    }
    }
    return -EINVAL;
}

void fake_text(struct ptext *t)
{
    ptext_printf(t, "stand-in: vblanks %llu updates %u landed %u bad %u core_methods %u jumps %u restores_ok %u restores_bad %u\n",
                 (unsigned long long)F.vb, F.updates, F.landed, F.bad, F.core_methods, F.jumps, F.restores_ok, F.restores_bad);
    ptext_printf(t, "stand-in: copy kicks %u copies %u bytes %llu semaphores %u\n", F.ce_kicks, F.ce_copies,
                 (unsigned long long)F.ce_bytes, F.ce_sems);
    ptext_printf(t, "stand-in: on screen %s, preserve %u, freed_unpreserved %u\n", F.armed_fw ? "the firmware's picture" : "a picture of nvidia-desk",
                 F.preserve, F.freed_unpreserved);
}

/* the armed picture against the composed scene */
long fake_check(void)
{
    const uint32_t *s = vga_backbuf(), *m = F.armed_fw ? F.screen : cpu_of(addr(F.arm.iso_hi, F.arm.iso_lo));
    size_t pp = F.armed_fw ? (size_t)F.spitch : DRF_VAL(CA7E, _SET_PLANAR_STORAGE, _PITCH, F.arm.pitch) * 64u / 4u;
    long n = 0;
    if (!m) return -1;
    for (int y = 0; y < vga_h; y++)
        for (int x = 0; x < vga_w; x++) n += (m[(size_t)y * pp + (size_t)x] & 0xffffff) != (s[(size_t)y * (size_t)vga_w + (size_t)x] & 0xffffff);
    return n;
}
