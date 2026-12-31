// SPDX-License-Identifier: MIT
/* nvdrm.c -- nvdrm: the add-on nvidia-drm.ko: Linux's nouveau DRM interface on DeviOS, over NVIDIA's core in the
 * running nvidia.ko, so that Mesa's NVK (Vulkan) and Zink (OpenGL on Vulkan) draw with an NVIDIA card in every program, musl or
 * glibc, the way radeonsi and RADV draw with the test laptop's Radeon through gpu_drm.c (docs/nvidia.md, "Programs that draw with
 * the card", plan A; docs/nvidia-drm.md).
 *
 * The device nodes, their /sys files, /proc/gpu/N and the system's switch (gl.conf) are gpudri.c's, as for every card
 * (kernel/gpudri.h, docs/gpu-unified.md): /dev/dri/cardM and renderD(128+M), DRIVER=nouveau.  Every open is a DRM file with its
 * own address space on the card (made at VM_INIT), GEM handles, channels and syncobjs.  The ioctls are nouveau's uAPI of Linux 6.6
 * and later as NVK sends them (nvdrm_abi.h): NVK manages its addresses itself (VM_BIND) and submits push buffers by address (EXEC),
 * with syncobjs for every wait and signal.  Each nouveau object maps to one of NVIDIA's core (nvdrm_rm.c):
 *   GEM_NEW       VRAM: NV01_MEMORY_LOCAL_USER (the PTE kind from tile_flags); GART: contiguous frames of ours described to RM
 *                 (NV01_MEMORY_SYSTEM_OS_DESCRIPTOR).  mmap: card memory through BAR1 (write-combining), the computer's directly.
 *   VM_INIT       FERMI_VASPACE_A for the file; the kernel's part of it holds the channels' control blocks.
 *   VM_BIND       NV50_MEMORY_VIRTUAL at the program's address + NV04_MAP_MEMORY_DMA (synchronous; its syncobjs signal at once).
 *   CHANNEL_ALLOC KEPLER_CHANNEL_GROUP_A in that address space, a GPFIFO channel in it (graphics, or the graphics copy engine).
 *   NVIF new      the engine object of that class on the channel (3D, compute, copy, 2D, inline-to-memory); sclass lists them.
 *   EXEC          GPFIFO entries for the push buffers, then a host semaphore release (WFI) of the channel's next sequence number
 *                 into its fence word, GP_PUT, a read back through BAR1, the doorbell.
 * Waits before a job are done by the CPU (the job is written after every wait has signalled).
 * Safe for any program (gpudri.h, "THE FENCE"): every handle is the file's own, every address the program's own address space,
 * and its channels have a user's privilege (nvidia.ko with tools/nvidia/userchan.patch, else no channel at all).
 * A dma-buf of a linear buffer in card memory moves to the computer's memory when it is exported for the first time (the
 * desktop reads it with the CPU), unless the program has it mapped already.
 * dv-nvidia loads it only with /etc/devios/nvidia-drm.on; nothing here
 * runs before a program opens the node.  /proc/driver/nvidia/drm: the state. */
#include "nvdrm.h"
#include "nvdrm_abi.h"
#include "uproc.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "mem.h"
#include "gpudri.c"

#define DRM_SHARE_GET   0x4E564453u            /* "NVDS": the share node's object (kernel only) */
#define IOC_NR(r)       ((r) & 0xFFu)
#define IOC_TYPE(r)     (((r) >> 8) & 0xFFu)
#define IOC_SIZE(r)     (((r) >> 16) & 0x3FFFu)
#define IOC_DIR(r)      ((r) >> 30)
#define PUSH_MAX        128u                    /* EXEC_PUSH_MAX */
#define GP_VA_END       (1ull << 40)            /* push buffers (and the channel's own block) below this: GP_ENTRY0/1 hold 40 bits */
#define WAIT_MAX_NS     10000000000ll           /* a fence 10 s late: the channel is taken as dead */

static struct module *self;
static int on;
static char node_share[24];                     /* /dev/dri/.share1 ... (gpudri.h: the Radeon's is .share) */
static uint32_t n_calls, n_errors, n_files, n_jobs;
struct nd_chan NC[ND_CHANNELS];

/* ------------------------------------------------------------ fences */
struct nd_fence { int ch, gen; uint64_t seq; };          /* ch -1: signalled already */
static const struct nd_fence DONE = { -1, 0, 0 };

static uint32_t fence_word(const struct nd_chan *c) { return *(volatile uint32_t *)((uint8_t *)c->ctl.cpu + ND_CTL_FENCE); }

static int f_done(struct nd_fence f)
{
    if (f.ch < 0 || f.ch >= ND_CHANNELS) return 1;
    const struct nd_chan *c = &NC[f.ch];
    if (!c->used || c->gen != f.gen || c->dead || !c->ctl.cpu) return 1;
    return (int32_t)(fence_word(c) - (uint32_t)f.seq) >= 0;
}

static struct nd_fence f_later(struct nd_fence a, struct nd_fence b)
{
    if (f_done(a)) return b;
    if (f_done(b)) return a;
    if (a.ch == b.ch && a.gen == b.gen) return b.seq > a.seq ? b : a;
    return b;                                   /* two channels: the newer one (a syncobj holds one fence) */
}

static int expired(int64_t deadline) { return deadline >= 0 && (int64_t)clock_ns() >= deadline; }

/* every (all) or one of n fences, until deadline (CLOCK_MONOTONIC ns, -1 none): 0, -ETIME */
static int f_wait(const struct nd_fence *f, uint32_t n, int all, int64_t deadline, uint32_t *first)
{
    uint64_t t0 = clock_ns();
    for (;;) {
        uint32_t done = 0;
        for (uint32_t i = 0; i < n; i++)
            if (f_done(f[i])) { if (!done && first) *first = i; done++; if (!all) return 0; }
        if (done == n) return 0;
        if (expired(deadline)) return -ETIME;
        if (clock_ns() - t0 > (uint64_t)WAIT_MAX_NS) {
            for (uint32_t i = 0; i < n; i++)
                if (!f_done(f[i])) {
                    struct nd_chan *c = &NC[f[i].ch];
                    if (!c->dead) DLOG(KLOG_ERR, "channel %d: job %llu not done after 10 s (fence word %u): the channel is taken as dead",
                                       f[i].ch, (unsigned long long)f[i].seq, fence_word(c));
                    c->dead = 1;
                }
            return -EIO;
        }
        if (clock_ns() - t0 < 2000000ull) task_yield(); else task_sleep_ms(1);
    }
}

/* ------------------------------------------------------------ syncobjs (gpu_drm.c's, with our fences) */
struct nd_point { uint64_t point; struct nd_fence f; };
struct nd_syncobj { int refs, has; struct nd_fence f; struct nd_point *pts; uint32_t npts, cpts; uint64_t done_point; };

static struct nd_syncobj *so_new(int signalled)
{
    struct nd_syncobj *s = kzalloc(sizeof *s);
    if (!s) return 0;
    s->refs = 1;
    if (signalled) { s->has = 1; s->f = DONE; }
    return s;
}
static void so_put(struct nd_syncobj *s) { if (!s || --s->refs > 0) return; kmfree(s->pts); kmfree(s); }
static void so_gc(struct nd_syncobj *s)
{
    uint32_t k = 0;
    while (k < s->npts && f_done(s->pts[k].f)) { s->done_point = s->pts[k].point; k++; }
    if (!k) return;
    for (uint32_t i = k; i < s->npts; i++) s->pts[i - k] = s->pts[i];
    s->npts -= k;
}
static int so_add(struct nd_syncobj *s, uint64_t point, struct nd_fence f)
{
    if (!point) { s->has = 1; s->f = f; return 0; }
    so_gc(s);
    uint64_t last = s->npts ? s->pts[s->npts - 1].point : s->done_point;
    if (point <= last) return 0;
    if (s->npts == s->cpts) {
        uint32_t c = s->cpts ? s->cpts * 2 : 8;
        struct nd_point *n = kmalloc(c * sizeof *n);
        if (!n) return -ENOMEM;
        for (uint32_t i = 0; i < s->npts; i++) n[i] = s->pts[i];
        kmfree(s->pts);
        s->pts = n;
        s->cpts = c;
    }
    s->pts[s->npts].point = point;
    s->pts[s->npts].f = f;
    s->npts++;
    s->has = 1;
    s->f = f;
    return 0;
}
static uint64_t so_value(struct nd_syncobj *s) { so_gc(s); return s->done_point; }
static uint64_t so_last(struct nd_syncobj *s) { return s->npts ? s->pts[s->npts - 1].point : s->done_point; }
static int so_fence(struct nd_syncobj *s, uint64_t point, struct nd_fence *f)
{
    if (!point) { if (!s->has) return 1; *f = s->f; return 0; }
    so_gc(s);
    if (point <= s->done_point) { *f = DONE; return 0; }
    for (uint32_t i = 0; i < s->npts; i++) if (s->pts[i].point >= point) { *f = s->pts[i].f; return 0; }
    return 1;
}

/* ------------------------------------------------------------ buffers */
struct nd_bo { int refs; struct nd_mem m; struct nd_fence last; int exported, mapped; };

static struct nd_bo *bo_new(uint64_t size, int vram, uint32_t kind, uint64_t align, int *err)
{
    struct nd_bo *b = kzalloc(sizeof *b);
    if (!b) { *err = -ENOMEM; return 0; }
    if ((*err = nd_mem_new(&b->m, size, vram, kind, align))) { kmfree(b); return 0; }
    b->refs = 1;
    b->last = DONE;
    return b;
}
static void bo_put(struct nd_bo *b)
{
    if (!b || --b->refs > 0) return;
    if (!f_done(b->last)) f_wait(&b->last, 1, 1, (int64_t)clock_ns() + 2000000000ll, 0);
    nd_mem_free(&b->m);
    kmfree(b);
}

static int bo_mmap(struct nd_bo *b, struct vfs_mmap *m, uint64_t off)
{
    if (off > b->m.size || m->len > b->m.size - off) { m->err = -EINVAL; return 0; }
    if (b->m.vram && nd_mem_cpu(&b->m)) { m->err = -ENOMEM; return 0; }
    uint64_t n = m->len >> 12, base = b->m.vram ? (uint64_t)(uintptr_t)b->m.cpu : b->m.pa;
    m->pages = kmalloc((size_t)n * 8);
    if (!m->pages) { m->err = -ENOMEM; return 0; }
    for (uint64_t i = 0; i < n; i++) m->pages[i] = base + off + (i << 12);
    m->wc = b->m.vram;
    b->mapped = 1;                              /* (its memory may not move any more: see share_bo) */
    return 0;
}

/* ------------------------------------------------------------ files */
struct nd_bind { uint64_t addr, len, off; uint32_t kind; NvHandle vh; struct nd_bo *bo; };
struct nd_file {
    struct nd_file *next;
    int render, pid;
    uint64_t nvif_dev;                          /* NVIF's device object (route 0): NVK reads the chip's facts through it */
    NvHandle vas;
    uint64_t kbase, kva, kend;                  /* the kernel's part of the address space: its start, the next free address, its end */
    struct nd_bo **bo; uint32_t nbo;
    struct nd_syncobj **so; uint32_t nso;
    struct nd_bind *b; uint32_t nb, cb;
    uint32_t logged[256];
    uint64_t peak[2], mem[2];
};

static struct nd_file *files;

static int grow(void ***arr, uint32_t *n)
{
    uint32_t c = *n ? *n * 2 : 32;
    void **a = kzalloc(c * sizeof(void *));
    if (!a) return -ENOMEM;
    for (uint32_t i = 0; i < *n; i++) a[i] = (*arr)[i];
    kmfree(*arr);
    *arr = a;
    *n = c;
    return 0;
}
static struct nd_bo *bo_of(struct nd_file *d, uint32_t h) { return h && h <= d->nbo ? d->bo[h - 1] : 0; }
static uint32_t bo_handle(struct nd_file *d, struct nd_bo *b)
{
    for (;;) {
        for (uint32_t i = 0; i < d->nbo; i++) if (!d->bo[i]) { d->bo[i] = b; d->mem[b->m.vram] += b->m.size;
                                                               if (d->mem[b->m.vram] > d->peak[b->m.vram]) d->peak[b->m.vram] = d->mem[b->m.vram];
                                                               return i + 1; }
        if (grow((void ***)&d->bo, &d->nbo)) return 0;
    }
}
static struct nd_syncobj *so_of(struct nd_file *d, uint32_t h) { return h && h <= d->nso ? d->so[h - 1] : 0; }
static uint32_t so_handle(struct nd_file *d, struct nd_syncobj *s)
{
    for (;;) {
        for (uint32_t i = 0; i < d->nso; i++) if (!d->so[i]) { d->so[i] = s; return i + 1; }
        if (grow((void ***)&d->so, &d->nso)) return 0;
    }
}

static int in(struct mm *mm, void *k, uint64_t u, size_t n) { return n && ucopy_in(mm, k, u, n, 1) ? -EFAULT : 0; }
static int out(struct mm *mm, uint64_t u, const void *k, size_t n) { return n && ucopy_out(mm, u, k, n, 1) ? -EFAULT : 0; }
static void *array_in(struct mm *mm, uint64_t u, uint32_t n, size_t each, int *err)
{
    *err = -EINVAL;
    if (!n || n > 4096) return 0;
    void *k = kmalloc(n * each);
    *err = -ENOMEM;
    if (!k) return 0;
    if (ucopy_in(mm, k, u, n * each, 1)) { kmfree(k); *err = -EFAULT; return 0; }
    *err = 0;
    return k;
}
static uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t g64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void p64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------------------ the share node: dma-bufs, syncobj fds, sync_files */
#define SH_BO   1
#define SH_SYNC 2
#define SH_FILE 3
struct nd_share { int kind; struct nd_bo *bo; struct nd_syncobj *so; struct nd_fence f; };
static struct nd_share *pending;
static int share_on;

static void share_free(struct nd_share *x) { if (!x) return; bo_put(x->bo); so_put(x->so); kmfree(x); }
static void *share_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct nd_share *x = pending;
    pending = 0;
    if (!x) *err = -ENXIO; else mod_get(self);
    return x;
}
static void share_close(void *ctx) { share_free(ctx); mod_put(self); }
static int share_poll(void *ctx)
{
    struct nd_share *x = ctx;
    if (x->kind == SH_BO) return f_done(x->bo->last) ? VFS_POLLIN | VFS_POLLOUT : 0;
    if (x->kind == SH_SYNC) return x->so->has && f_done(x->so->f) ? VFS_POLLIN : 0;
    return f_done(x->f) ? VFS_POLLIN : 0;
}
static int share_fd(struct nd_share *x, uint32_t flags)
{
    pending = x;
    int fd = p_open(node_share, O_RDWR, 0);
    if (pending) { pending = 0; share_free(x); }
    if (fd >= 0 && (flags & 0x80000u)) proc_fd_cloexec(fd, 1);
    return fd;
}
static struct nd_share *share_of(int fd)
{
    vfs_file *vf = p_file(fd);
    struct nd_share *x = 0;
    if (!vf || vfs_ioctl(vf, DRM_SHARE_GET, &x)) return 0;
    return x;
}
static int share_linux(struct nd_share *x, const struct vfs_linux_ioctl *li)
{
    uint32_t type = IOC_TYPE(li->req), nr = IOC_NR(li->req);
    uint8_t a[48];
    memset(a, 0, sizeof a);
    if (type == 'b' && x->kind == SH_BO) {                         /* DMA_BUF_IOCTL_SYNC, EXPORT_SYNC_FILE, IMPORT_SYNC_FILE */
        if (nr == 0) return 0;
        if (nr != 2 && nr != 3) return -ENOTTY;
        if (ucopy_in(li->mm, a, li->arg, 8, 1)) return -EFAULT;
        if (nr == 3) {
            struct nd_share *y = share_of((int32_t)g32(a + 4));
            if (!y || y->kind != SH_FILE) return -EINVAL;
            x->bo->last = f_later(x->bo->last, y->f);
            return 0;
        }
        struct nd_share *y = kzalloc(sizeof *y);
        if (!y) return -ENOMEM;
        y->kind = SH_FILE;
        y->f = x->bo->last;
        int fd = share_fd(y, 0x80000u);
        if (fd < 0) return fd;
        p32(a + 4, (uint32_t)fd);
        return ucopy_out(li->mm, li->arg, a, 8, 1) ? -EFAULT : 0;
    }
    if (type == '>' && x->kind == SH_FILE && nr == 3) {           /* SYNC_IOC_MERGE */
        if (ucopy_in(li->mm, a, li->arg, 48, 1)) return -EFAULT;
        struct nd_share *o = share_of((int32_t)g32(a + 32)), *y;
        if (!o || o->kind != SH_FILE) return -EINVAL;
        if (!(y = kzalloc(sizeof *y))) return -ENOMEM;
        y->kind = SH_FILE;
        y->f = f_later(x->f, o->f);
        int fd = share_fd(y, 0x80000u);
        if (fd < 0) return fd;
        p32(a + 36, (uint32_t)fd);
        return ucopy_out(li->mm, li->arg, a, 48, 1) ? -EFAULT : 0;
    }
    return -ENOTTY;
}
static int share_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct nd_share *x = ctx;
    if (req == DRM_SHARE_GET) { *(struct nd_share **)arg = x; return 0; }
    if (req == VFS_IOC_LINUX) return share_linux(x, arg);
    if (req == VFS_IOC_MMAP && x->kind == SH_BO) return bo_mmap(x->bo, arg, ((struct vfs_mmap *)arg)->off);
    return -ENOTTY;
}
static uint64_t share_size(void *ctx) { struct nd_share *x = ctx; return x && x->bo ? x->bo->m.size : 0; }
static const struct vfs_node_ops share_ops = {
    .ioctl = share_ioctl, .poll = share_poll, .close = share_close, .size = share_size, .open_priv = share_open,
};

/* ------------------------------------------------------------ nouveau: GETPARAM */
static int nv_getparam(struct nd_file *d, uint8_t *a)
{
    (void)d;
    uint64_t v;
    switch (g64(a)) {
    case NVP_PCI_VENDOR: v = ND.pd->vendor; break;
    case NVP_PCI_DEVICE: v = ND.pd->device; break;
    case NVP_BUS_TYPE: v = 2; break;                                /* PCIe */
    case NVP_FB_SIZE: v = ND.vram; break;
    case NVP_AGP_SIZE: v = mem_top() / 2; break;                    /* what the computer's memory can give the card */
    case NVP_CHIPSET_ID: v = ND.chipset; break;
    case NVP_VM_VRAM_BASE: v = 0; break;
    case NVP_GRAPH_UNITS: v = (uint64_t)ND.gpcs | ((uint64_t)ND.tpcs << 8); break;
    case NVP_PTIMER_TIME: v = nd_gpu_time(); break;
    case NVP_HAS_BO_USAGE: v = 1; break;
    case NVP_HAS_PAGEFLIP: v = 0; break;
    case NVP_EXEC_PUSH_MAX: v = PUSH_MAX; break;
    case NVP_VRAM_BAR_SIZE: v = ND.bar1; break;
    case NVP_VRAM_USED: { uint64_t f = nd_vram_free(); v = f && f < ND.vram ? ND.vram - f : 0; break; }
    case NVP_HAS_VMA_TILEMODE: v = 1; break;                        /* VM_BIND's kind is the mapping's (PAGE_KIND_OVERRIDE); Mesa's
                                                                       loader gives GL to zink on NVK only with it */
    default: return -EINVAL;
    }
    p64(a + 8, v);
    return 0;
}

/* ------------------------------------------------------------ nouveau: channels */
static struct nd_chan *chan_of(struct nd_file *d, int32_t id)
{
    if (id < 0 || id >= ND_CHANNELS || !NC[id].used || NC[id].file != d) return 0;
    return &NC[id];
}

static int vm_ensure(struct nd_file *d)
{
    if (d->vas) return 0;
    int r = nd_vas_new(&d->vas);
    if (r) return r;
    d->kbase = d->kva = 0x1000000000ull;            /* no VM_INIT (an old program): 4 GiB of the kernel's at 64 GiB */
    d->kend = d->kva + 0x100000000ull;
    return 0;
}

static int nv_channel_alloc(struct nd_file *d, uint8_t *a)
{
    int ce_only = g32(a + NVCA_FB) == 0xffffffffu && g32(a + NVCA_TT) == NOUVEAU_FIFO_ENGINE_CE;
    if (g32(a + NVCA_FB) == 0xffffffffu && g32(a + NVCA_TT) != NOUVEAU_FIFO_ENGINE_GR && !ce_only) return -ENOSYS;
    int r = vm_ensure(d);
    if (r) return r;
    int id = -1;
    for (int i = 0; i < ND_CHANNELS && id < 0; i++) if (!NC[i].used) id = i;
    if (id < 0) return -ENOSPC;
    uint64_t va = (d->kva + 0xffff) & ~0xffffull;
    if (va + ND_CTL_SIZE > d->kend) return -ENOSPC;
    if (va + ND_CTL_SIZE > GP_VA_END) {                             /* a GPFIFO entry holds 40 bits of address */
        DLOG(KLOG_WARN, "pid %d: the kernel's part of its addresses (%llx) is above 1 TiB: no channel", d->pid, (unsigned long long)va);
        return -EINVAL;
    }
    struct nd_chan *c = &NC[id];
    int gen = c->gen + 1;
    memset(c, 0, sizeof *c);
    c->gen = gen;
    if ((r = nd_chan_new(c, d->vas, va, ce_only))) return r;
    d->kva = va + ND_CTL_SIZE;
    c->used = 1;
    c->file = d;
    memset(a + NVCA_CHANNEL, 0, NVCA_SIZE - NVCA_CHANNEL);
    p32(a + NVCA_CHANNEL, (uint32_t)id);
    p32(a + NVCA_DOMAINS, NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART);
    DLOG(KLOG_INFO, "pid %d: channel %d (%s) with its control block at %llx", d->pid, id, ce_only ? "copy engine" : "graphics",
         (unsigned long long)va);
    return 0;
}

static void chan_drop(struct nd_chan *c)
{
    if (!c->used) return;
    if (!c->dead && c->seq) {
        struct nd_fence f = { (int)(c - NC), c->gen, c->seq };
        f_wait(&f, 1, 1, (int64_t)clock_ns() + 2000000000ll, 0);
    }
    nd_chan_free(c);
    c->used = 0;
    c->file = 0;
}

/* nouveau's family of a chipset (nvif/cl0080.h: TURING 0x0c, AMPERE 0x0d, ADA 0x0e, HOPPER 0x0f, BLACKWELL 0x10) and its
 * chip's name as nouveau writes it (AD107, GB206) */
static void chip_of(uint32_t cs, uint8_t *family, char *chip, size_t cap)
{
    static const struct { uint32_t arch; uint8_t fam; const char *pre; } t[] = {
        { 0x160, 0x0c, "TU1" }, { 0x170, 0x0d, "GA1" }, { 0x180, 0x0f, "GH1" }, { 0x190, 0x0e, "AD1" }, { 0x1a0, 0x10, "GB1" },
        { 0x1b0, 0x10, "GB2" },
    };
    *family = 0;
    ksnprintf(chip, cap, "NV%03X", cs);
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if ((cs & 0xff0) == t[i].arch) { *family = t[i].fam; ksnprintf(chip, cap, "%s0%X", t[i].pre, cs & 0xf); }
}

static int nvif_device(struct nd_file *d, uint8_t type, uint8_t *a, uint32_t sz)
{
    uint8_t *q = a + NVIF_HDR;
    if (type == NVIF_NEW) {
        if (sz < NVIF_HDR + 32 || (uint32_t)g32(q + 28) != NVIF_CLASS_DEVICE) return -ENOSYS;
        d->nvif_dev = g64(q + 16);
        return 0;
    }
    if (type == NVIF_MTHD) {
        if (!d->nvif_dev || g64(a + 16) != d->nvif_dev || q[1] != NV_DEVICE_V0_INFO || sz < NVIF_HDR + 8 + NVDI_BYTES) return -EINVAL;
        uint8_t *in = q + 8, fam;
        char chip[16];
        memset(in, 0, NVDI_BYTES);
        in[1] = NV_DEVICE_INFO_V0_PCIE;
        in[2] = (uint8_t)ND.chipset;
        in[3] = (uint8_t)(ND.chipset >> 8);
        in[4] = ND.pd->revision;
        chip_of(ND.chipset, &fam, chip, sizeof chip);
        in[5] = fam;
        p64(in + 8, ND.vram);
        p64(in + 16, ND.vram);
        memcpy(in + 24, chip, strlen(chip) < 15 ? strlen(chip) : 15);
        const char *nm = ND.name ? ND.name : chip;
        memcpy(in + 40, nm, strlen(nm) < 63 ? strlen(nm) : 63);
        return 0;
    }
    return -ENOSYS;
}

/* NVIF: the device (route 0), and on a channel (route 0xff, token = the channel) sclass and new; del on either */
static int nv_nvif(struct nd_file *d, uint8_t *a, uint32_t sz)
{
    if (sz < NVIF_HDR + 8) return -EINVAL;
    uint8_t type = a[1], route = a[7];
    if (type == NVIF_DEL) {
        uint64_t obj = g64(a + 16);
        if (d->nvif_dev && obj == d->nvif_dev) { d->nvif_dev = 0; return 0; }
        for (int ch = 0; ch < ND_CHANNELS; ch++) {
            struct nd_chan *x = &NC[ch];
            if (!x->used || x->file != d) continue;
            for (int i = 0; i < ND_OBJS; i++) if (x->o[i].h && x->o[i].obj == obj) { nd_obj_free(x, x->o[i].h); x->o[i].h = 0; return 0; }
        }
        return -ENOENT;
    }
    if (route == 0x00) return nvif_device(d, type, a, sz);
    if (route != 0xff) return -ENOSYS;
    struct nd_chan *c = chan_of(d, (int32_t)g64(a + 8));
    uint8_t *q = a + NVIF_HDR;
    if (type == NVIF_SCLASS) {
        if (!c) return -ENOENT;
        uint32_t cap = q[1], room = (sz - NVIF_HDR - 8) / 8;
        if (cap > room) cap = room;
        for (int i = 0; i < ND.ncls && (uint32_t)i < cap; i++) {
            p32(q + 8 + i * 8, ND.cls[i]);
            q[8 + i * 8 + 4] = 0; q[8 + i * 8 + 5] = 0; q[8 + i * 8 + 6] = 0; q[8 + i * 8 + 7] = 0;
        }
        q[1] = (uint8_t)ND.ncls;
        return 0;
    }
    if (type == NVIF_NEW) {
        if (!c || sz < NVIF_HDR + 32) return -ENOENT;
        uint32_t cls = g32(q + 28);
        uint64_t obj = g64(q + 16);
        int ok = 0;
        for (int i = 0; i < ND.ncls; i++) if (ND.cls[i] == cls) ok = 1;
        if (!ok) return -EINVAL;
        int slot = -1;
        for (int i = 0; i < ND_OBJS && slot < 0; i++) if (!c->o[i].h) slot = i;
        if (slot < 0) return -ENOSPC;
        NvHandle h;
        int r = nd_obj_new(c, cls, &h);
        if (r) return r;
        c->o[slot].h = h; c->o[slot].obj = obj; c->o[slot].cls = cls;
        return 0;
    }
    return -ENOSYS;
}

/* ------------------------------------------------------------ nouveau: GEM */
static void info_of(struct nd_bo *b, uint32_t h, uint8_t *a)
{
    p32(a + NVGI_HANDLE, h);
    p32(a + NVGI_DOMAIN, b->m.vram ? NOUVEAU_GEM_DOMAIN_VRAM : NOUVEAU_GEM_DOMAIN_GART);
    p64(a + NVGI_SIZE, b->m.size);
    p64(a + NVGI_OFFSET, 0);                                        /* no kernel-made address: the program binds it (VM_BIND) */
    p64(a + NVGI_MAP, (uint64_t)h << 32);                           /* the mmap offset */
    p32(a + NVGI_TILE_MODE, 0);
    p32(a + NVGI_TILE_FLAGS, b->m.kind << 8);
}

static int nv_gem_new(struct nd_file *d, uint8_t *a)
{
    uint64_t size = g64(a + NVGI_SIZE);
    uint32_t dom = g32(a + NVGI_DOMAIN), kind = (g32(a + NVGI_TILE_FLAGS) & NOUVEAU_GEM_TILE_LAYOUT_MASK) >> 8, align = g32(a + NVGN_ALIGN);
    if (!size || size > (64ull << 30)) return -EINVAL;
    int vram = (dom & NOUVEAU_GEM_DOMAIN_VRAM) || !(dom & NOUVEAU_GEM_DOMAIN_GART), err;
    if (kind) vram = 1;                                             /* tiled: card memory only */
    uint64_t al = align ? align : size >= 0x10000 ? 0x10000 : 4096;
    struct nd_bo *b = bo_new(size, vram, kind, al, &err);
    if (!b && !vram && !kind) b = bo_new(size, 1, 0, al, &err);     /* no contiguous run of the computer's memory: card memory */
    if (!b) return err;
    uint32_t h = bo_handle(d, b);
    if (!h) { bo_put(b); return -ENOMEM; }
    info_of(b, h, a);
    return 0;
}

static int nv_gem_info(struct nd_file *d, uint8_t *a)
{
    uint32_t h = g32(a + NVGI_HANDLE);
    struct nd_bo *b = bo_of(d, h);
    if (!b) return -ENOENT;
    info_of(b, h, a);
    return 0;
}

static int nv_cpu_prep(struct nd_file *d, uint8_t *a)
{
    struct nd_bo *b = bo_of(d, g32(a));
    if (!b) return -ENOENT;
    if (f_done(b->last)) return 0;
    if (g32(a + 4) & NOUVEAU_GEM_CPU_PREP_NOWAIT) return -EBUSY;
    return f_wait(&b->last, 1, 1, (int64_t)clock_ns() + 30000000000ll, 0);
}

/* ------------------------------------------------------------ nouveau: the address space */
static int nv_vm_init(struct nd_file *d, uint8_t *a)
{
    if (d->vas) return -ENOSYS;                                     /* (nouveau: once, and before any channel) */
    uint64_t at = g64(a), size = g64(a + 8);
    if (!size || (at & 0xffff) || size < 0x100000) return -EINVAL;
    int r = nd_vas_new(&d->vas);
    if (r) return r;
    d->kbase = d->kva = at;
    d->kend = at + size;
    DLOG(KLOG_INFO, "pid %d: its address space, the kernel's part %llx+%llx", d->pid, (unsigned long long)at, (unsigned long long)size);
    return 0;
}

static int bind_add(struct nd_file *d, struct nd_bind x)
{
    if (d->nb == d->cb) {
        uint32_t c = d->cb ? d->cb * 2 : 64;
        struct nd_bind *n = kmalloc(c * sizeof *n);
        if (!n) return -ENOMEM;
        for (uint32_t i = 0; i < d->nb; i++) n[i] = d->b[i];
        kmfree(d->b);
        d->b = n;
        d->cb = c;
    }
    d->b[d->nb++] = x;
    return 0;
}

static void bind_drop(struct nd_file *d, uint32_t i)
{
    nd_unmap(d->b[i].vh, &d->b[i].bo->m, d->b[i].addr);
    bo_put(d->b[i].bo);
    d->b[i] = d->b[--d->nb];
}

/* the waits of a job: every syncobj (point) there and signalled, by the CPU */
static int wait_syncs(struct nd_file *d, struct mm *mm, uint64_t ptr, uint32_t n)
{
    if (!n) return 0;
    int err;
    uint8_t *s = array_in(mm, ptr, n, 16, &err);
    if (!s) return err;
    struct nd_fence *f = kmalloc(n * sizeof *f);
    int r = f ? 0 : -ENOMEM;
    int64_t deadline = (int64_t)clock_ns() + WAIT_MAX_NS;
    for (uint32_t i = 0; i < n && !r; i++) {
        struct nd_syncobj *so = so_of(d, g32(s + i * 16 + 4));
        uint64_t pt = (g32(s + i * 16) & NVSY_TYPE_MASK) == NVSY_TIMELINE ? g64(s + i * 16 + 8) : 0;
        if (!so) { r = -ENOENT; break; }
        while (so_fence(so, pt, &f[i])) {                           /* not submitted yet: wait for it to be */
            if (expired(deadline)) { r = -ETIME; break; }
            task_sleep_ms(1);
        }
    }
    if (!r) r = f_wait(f, n, 1, deadline, 0);
    kmfree(f);
    kmfree(s);
    return r;
}

static int signal_syncs(struct nd_file *d, struct mm *mm, uint64_t ptr, uint32_t n, struct nd_fence f)
{
    if (!n) return 0;
    int err;
    uint8_t *s = array_in(mm, ptr, n, 16, &err);
    if (!s) return err;
    int r = 0;
    for (uint32_t i = 0; i < n && !r; i++) {
        struct nd_syncobj *so = so_of(d, g32(s + i * 16 + 4));
        uint64_t pt = (g32(s + i * 16) & NVSY_TYPE_MASK) == NVSY_TIMELINE ? g64(s + i * 16 + 8) : 0;
        r = so ? so_add(so, pt, f) : -ENOENT;
    }
    kmfree(s);
    return r;
}

static int nv_vm_bind(struct nd_file *d, struct mm *mm, uint8_t *a)
{
    uint32_t nops = g32(a), nw = g32(a + 8), ns = g32(a + 12);
    if (!d->vas) return -ENOSYS;
    int r = wait_syncs(d, mm, g64(a + 16), nw), err;
    if (r) return r;
    uint8_t *ops = nops ? array_in(mm, g64(a + 32), nops, NVVB_OP_BYTES, &err) : 0;
    if (nops && !ops) return err;
    for (uint32_t i = 0; i < nops && !r; i++) {
        const uint8_t *o = ops + i * NVVB_OP_BYTES;
        uint32_t op = g32(o), fl = g32(o + 4), h = g32(o + 8);
        uint64_t addr = g64(o + 16), off = g64(o + 24), len = g64(o + 32);
        if (!len || ((addr | off | len) & 4095) || (addr < d->kend && addr + len > d->kbase)) { r = -EINVAL; break; }   /* not the kernel's part */
        if (op == NVVB_OP_MAP) {
            if (fl & NVVB_SPARSE) continue;                         /* sparse ranges: nothing behind them reads back as anything */
            struct nd_bo *b = bo_of(d, h);
            if (!b || off > b->m.size || len > b->m.size - off) { r = -EINVAL; break; }
            struct nd_bind x = { addr, len, off, fl & NVVB_KIND_MASK, 0, b };
            if ((r = nd_map(d->vas, &b->m, off, addr, len, x.kind, &x.vh))) break;
            b->refs++;
            if ((r = bind_add(d, x))) { nd_unmap(x.vh, &b->m, addr); bo_put(b); }
        } else if (op == NVVB_OP_UNMAP) {
            for (uint32_t k = 0; k < d->nb; ) {
                struct nd_bind *x = &d->b[k];
                if (x->addr >= addr && x->addr + x->len <= addr + len) { bind_drop(d, k); continue; }
                if (x->addr < addr + len && addr < x->addr + x->len && !(fl & NVVB_SPARSE))
                    DLOG(KLOG_WARN, "pid %d: an unbind %llx+%llx cuts a binding %llx+%llx: left as it is", d->pid, (unsigned long long)addr,
                         (unsigned long long)len, (unsigned long long)x->addr, (unsigned long long)x->len);
                k++;
            }
        } else r = -EINVAL;
    }
    kmfree(ops);
    if (!r) r = signal_syncs(d, mm, g64(a + 24), ns, DONE);
    return r;
}

/* ------------------------------------------------------------ nouveau: EXEC */
#define HDR(sub, mth, n) ((1u << 29) | ((uint32_t)(n) << 16) | ((uint32_t)(sub) << 13) | (((uint32_t)(mth) >> 2) & 0xfffu))
#define H_MEM_OP_A      0x0028u
#define H_SEM_ADDR_LO   0x005cu
#define SEM_EXEC_RELEASE_WFI ((1u << 0) | (1u << 20))               /* OPERATION RELEASE, RELEASE_WFI EN, 32-bit, no timestamp */
#define MEM_OP_D_MEMBAR (5u << 27)

static int nv_exec(struct nd_file *d, struct mm *mm, uint8_t *a)
{
    struct nd_chan *c = chan_of(d, (int32_t)g32(a));
    uint32_t np = g32(a + 4), nw = g32(a + 8), ns = g32(a + 12);
    if (!c) return -ENOENT;
    if (c->dead) return -ENODEV;
    if (!c->token) return -EINVAL;                                  /* no object on it yet: not scheduled */
    if (np > PUSH_MAX) return -EINVAL;
    int err, r;
    uint8_t *p = np ? array_in(mm, g64(a + 32), np, 16, &err) : 0;
    if (np && !p) return err;
    for (uint32_t i = 0; i < np; i++) {
        uint64_t va = g64(p + i * 16);
        uint32_t len = g32(p + i * 16 + 8);
        if ((va & 3) || (len & 3) || !len || (len >> 2) > 0x1fffffu || va + len > GP_VA_END) { kmfree(p); return -EINVAL; }
    }
    if ((r = wait_syncs(d, mm, g64(a + 16), nw))) { kmfree(p); return r; }
    /* room: np + 1 entries whose earlier jobs are done */
    for (uint32_t i = 0; i <= np; i++) {
        uint32_t e = (c->gp + i) % ND_GP_ENTRIES;
        if (c->gp_seq[e]) {
            struct nd_fence f = { (int)(c - NC), c->gen, c->gp_seq[e] };
            if (!f_done(f) && (r = f_wait(&f, 1, 1, -1, 0))) { kmfree(p); return r; }
        }
    }
    uint64_t seq = ++c->seq;
    volatile uint32_t *gpf = (volatile uint32_t *)((uint8_t *)c->ctl.cpu + ND_CTL_GPFIFO);
    for (uint32_t i = 0; i < np; i++) {
        uint64_t va = g64(p + i * 16);
        uint32_t len = g32(p + i * 16 + 8), fl = g32(p + i * 16 + 12);
        gpf[2 * c->gp] = (uint32_t)va & ~3u;
        gpf[2 * c->gp + 1] = ((uint32_t)(va >> 32) & 0xffu) | ((len >> 2) << 10) | ((fl & NVEX_PUSH_NO_PREFETCH) ? (1u << 31) : 0);
        c->gp_seq[c->gp] = seq;
        c->gp = (c->gp + 1) % ND_GP_ENTRIES;
    }
    kmfree(p);
    /* the fence: a release of seq into the channel's fence word after the engine is idle, then a membar to the system (nouveau's
     * gv100_fence_emit32) */
    uint32_t slot = (uint32_t)(seq % ND_GP_ENTRIES);
    volatile uint32_t *m = (volatile uint32_t *)((uint8_t *)c->ctl.cpu + ND_CTL_SLOTS + slot * ND_SLOT_BYTES);
    uint64_t fva = c->va + ND_CTL_FENCE;
    uint32_t k = 0;
    m[k++] = HDR(0, H_SEM_ADDR_LO, 5);
    m[k++] = (uint32_t)fva;
    m[k++] = (uint32_t)(fva >> 32);
    m[k++] = (uint32_t)seq;
    m[k++] = 0;
    m[k++] = SEM_EXEC_RELEASE_WFI;
    m[k++] = HDR(0, H_MEM_OP_A, 4);
    m[k++] = 0;
    m[k++] = 0;
    m[k++] = 0;                                                     /* MEM_OP_C: SYS_MEMBAR */
    m[k++] = MEM_OP_D_MEMBAR;
    uint64_t sva = c->va + ND_CTL_SLOTS + slot * ND_SLOT_BYTES;
    gpf[2 * c->gp] = (uint32_t)sva;
    gpf[2 * c->gp + 1] = ((uint32_t)(sva >> 32) & 0xffu) | (k << 10);
    c->gp_seq[c->gp] = seq;
    c->gp = (c->gp + 1) % ND_GP_ENTRIES;
    __asm__ volatile ("sfence; mfence" ::: "memory");
    volatile uint32_t *u = (volatile uint32_t *)c->userd.cpu;
    u[0x8c / 4] = c->gp;                                            /* GP_PUT */
    __asm__ volatile ("sfence" ::: "memory");
    (void)u[0x8c / 4];                                              /* through BAR1 before the doorbell (NVIDIA's own rule) */
    nd_doorbell(c->token);
    c->jobs++;
    n_jobs++;
    struct nd_fence f = { (int)(c - NC), c->gen, seq };
    return signal_syncs(d, mm, g64(a + 24), ns, f);
}

/* ------------------------------------------------------------ dma-bufs for the desktop */
/* A linear buffer in card memory that leaves as a dma-buf moves to the computer's memory: the desktop reads its pixels with the
 * CPU (gpudri.h, 5; user/comp/wl_dmabuf.c), through BAR1 that would be uncached and slow.  Only at its first export, only when
 * the program has not mapped it (its mapping would point at the old memory), every binding linear, contiguous frames there. */
static void share_move(struct nd_file *d, struct nd_bo *b)
{
    static int told;
    if (!b->m.vram || b->m.kind || b->mapped || b->exported) return;
    for (uint32_t k = 0; k < d->nb; k++) if (d->b[k].bo == b && d->b[k].kind) return;
    for (int i = 0; i < ND_CHANNELS; i++)                          /* the file's jobs may still use the old memory */
        if (NC[i].used && NC[i].file == d && NC[i].seq && !NC[i].dead) {
            struct nd_fence f = { i, NC[i].gen, NC[i].seq };
            f_wait(&f, 1, 1, (int64_t)clock_ns() + 2000000000ll, 0);
        }
    if (!f_done(b->last)) f_wait(&b->last, 1, 1, (int64_t)clock_ns() + 2000000000ll, 0);
    struct nd_mem g;
    if (nd_mem_new(&g, b->m.size, 0, 0, 4096)) {
        if (told++ < 5) DLOG(KLOG_NOTICE, "pid %d: a dma-buf of %llu KiB stays in card memory (no contiguous memory of the computer's): "
                             "the desktop reads it through BAR1", d->pid, (unsigned long long)(b->m.size >> 10));
        return;
    }
    if (!nd_mem_cpu(&b->m)) memcpy((void *)(uintptr_t)g.pa, b->m.cpu, (size_t)b->m.size);
    /* its bindings (only this file has it before its first export): off the old memory, onto the new; if one does not go,
     * all go back and nothing moves */
    uint32_t k, bad = 0;
    for (k = 0; k < d->nb; k++) if (d->b[k].bo == b) { nd_unmap(d->b[k].vh, &b->m, d->b[k].addr); d->b[k].vh = 0; }
    for (k = 0; k < d->nb && !bad; k++)
        if (d->b[k].bo == b && nd_map(d->vas, &g, d->b[k].off, d->b[k].addr, d->b[k].len, 0, &d->b[k].vh)) bad = 1;
    if (bad) {
        for (k = 0; k < d->nb; k++) {
            struct nd_bind *x = &d->b[k];
            if (x->bo != b) continue;
            if (x->vh) { nd_unmap(x->vh, &g, x->addr); x->vh = 0; }
            if (nd_map(d->vas, &b->m, x->off, x->addr, x->len, x->kind, &x->vh))
                DLOG(KLOG_ERR, "pid %d: the binding %llx+%llx is lost", d->pid, (unsigned long long)x->addr, (unsigned long long)x->len);
        }
        nd_mem_free(&g);
        DLOG(KLOG_NOTICE, "pid %d: a dma-buf stays in card memory (its bindings did not move)", d->pid);
        return;
    }
    d->mem[1] -= b->m.size < d->mem[1] ? b->m.size : d->mem[1];
    d->mem[0] += b->m.size;
    nd_mem_free(&b->m);
    b->m = g;
}

/* ------------------------------------------------------------ the core DRM ioctls */
static int drm_syncobj(struct nd_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    int err;
    switch (nr) {
    case 0xBF: {                                                    /* CREATE */
        struct nd_syncobj *s = so_new(g32(a + 4) & 1);
        if (!s) return -ENOMEM;
        uint32_t h = so_handle(d, s);
        if (!h) { so_put(s); return -ENOMEM; }
        p32(a, h);
        return 0; }
    case 0xC0: {                                                    /* DESTROY */
        uint32_t h = g32(a);
        struct nd_syncobj *s = so_of(d, h);
        if (!s) return -EINVAL;
        d->so[h - 1] = 0;
        so_put(s);
        return 0; }
    case 0xC1: {                                                    /* HANDLE_TO_FD */
        struct nd_syncobj *s = so_of(d, g32(a));
        if (!s) return -EINVAL;
        struct nd_share *x = kzalloc(sizeof *x);
        if (!x) return -ENOMEM;
        if (g32(a + 4) & 1) { if (!s->has) { kmfree(x); return -EINVAL; } x->kind = SH_FILE; x->f = s->f; }
        else { x->kind = SH_SYNC; x->so = s; s->refs++; }
        int fd = share_fd(x, 0x80000u);
        if (fd < 0) return fd;
        p32(a + 8, (uint32_t)fd);
        return 0; }
    case 0xC2: {                                                    /* FD_TO_HANDLE */
        struct nd_share *x = share_of((int32_t)g32(a + 8));
        if (!x) return -EINVAL;
        if (g32(a + 4) & 1) {
            struct nd_syncobj *s = so_of(d, g32(a));
            if (!s || x->kind != SH_FILE) return -EINVAL;
            return so_add(s, 0, x->f);
        }
        if (x->kind != SH_SYNC) return -EINVAL;
        x->so->refs++;
        uint32_t h = so_handle(d, x->so);
        if (!h) { so_put(x->so); return -ENOMEM; }
        p32(a, h);
        return 0; }
    case 0xC3: case 0xCA: {                                         /* WAIT, TIMELINE_WAIT */
        int tl = nr == 0xCA;
        uint64_t hp = g64(a), pp = tl ? g64(a + 8) : 0;
        int64_t to = (int64_t)g64(a + (tl ? 16 : 8));
        uint32_t cnt = g32(a + (tl ? 24 : 16)), fl = g32(a + (tl ? 28 : 20));
        uint32_t *hs = array_in(mm, hp, cnt, 4, &err);
        if (!hs) return err;
        uint64_t *pts = tl ? array_in(mm, pp, cnt, 8, &err) : 0;
        if (tl && !pts) { kmfree(hs); return err; }
        struct nd_fence *f = kmalloc(cnt * sizeof *f);
        int r = f ? 0 : -ENOMEM;
        uint32_t first = 0;
        for (;;) {
            uint32_t missing = 0;
            for (uint32_t i = 0; i < cnt && !r; i++) {
                struct nd_syncobj *s = so_of(d, hs[i]);
                if (!s) { r = -EINVAL; break; }
                uint64_t pt = tl ? pts[i] : 0;
                if ((fl & 4) && pt && so_last(s) >= pt) { f[i] = DONE; continue; }
                if (so_fence(s, pt, &f[i])) { missing++; f[i].ch = 0; f[i].gen = -1; f[i].seq = ~0ull; }
            }
            if (r || !missing) break;
            if (!(fl & 2)) { r = -EINVAL; break; }                  /* WAIT_FOR_SUBMIT */
            if (!(fl & 1) && missing < cnt) {
                int any = 0;
                for (uint32_t i = 0; i < cnt; i++) if (f[i].gen != -1 && f_done(f[i])) { any = 1; first = i; }
                if (any) break;
            }
            if (expired(to)) { r = -ETIME; break; }
            task_sleep_ms(1);
        }
        if (!r) r = f_wait(f, cnt, fl & 1, to, &first);
        kmfree(hs); kmfree(pts); kmfree(f);
        if (!r) p32(a + (tl ? 32 : 24), first);
        return r; }
    case 0xC4: case 0xC5: {                                         /* RESET, SIGNAL */
        uint32_t cnt = g32(a + 8);
        uint32_t *hs = array_in(mm, g64(a), cnt, 4, &err);
        if (!hs) return err;
        int r = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            struct nd_syncobj *s = so_of(d, hs[i]);
            if (!s) { r = -EINVAL; break; }
            if (nr == 0xC4) s->has = 0; else { s->has = 1; s->f = DONE; }
        }
        kmfree(hs);
        return r; }
    case 0xCB: case 0xCD: {                                         /* QUERY, TIMELINE_SIGNAL */
        uint64_t pp = g64(a + 8);
        uint32_t cnt = g32(a + 16), fl = g32(a + 20);
        uint32_t *hs = array_in(mm, g64(a), cnt, 4, &err);
        if (!hs) return err;
        uint64_t *pts = array_in(mm, pp, cnt, 8, &err);
        if (!pts) { kmfree(hs); return err; }
        int r = 0;
        for (uint32_t i = 0; i < cnt && !r; i++) {
            struct nd_syncobj *s = so_of(d, hs[i]);
            if (!s) { r = -EINVAL; break; }
            if (nr == 0xCB) pts[i] = (fl & 1) ? so_last(s) : so_value(s);
            else r = so_add(s, pts[i], DONE);
        }
        if (!r && nr == 0xCB) r = out(mm, pp, pts, cnt * 8);
        kmfree(hs); kmfree(pts);
        return r; }
    case 0xCC: {                                                    /* TRANSFER */
        struct nd_syncobj *s = so_of(d, g32(a)), *t = so_of(d, g32(a + 4));
        if (!s || !t) return -EINVAL;
        struct nd_fence f;
        if (so_fence(s, g64(a + 8), &f)) return -EINVAL;
        return so_add(t, g64(a + 16), f); }
    }
    return -EINVAL;
}

static int drm_core(struct nd_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    switch (nr) {
    case 0x00: {                                                    /* VERSION: nouveau 1.4.1 (the uAPI of Linux 6.6 and later) */
        static const char name[] = "nouveau", date[] = "20120801", desc[] = "nVidia Riva/TNT/GeForce/Quadro/Tesla/Tegra K1+ (DeviOS, over NVIDIA's core)";
        const char *s[3] = { name, date, desc };
        uint32_t ver[3] = { 1, 4, 1 };
        memcpy(a, ver, 12);
        for (int i = 0; i < 3; i++) {
            uint64_t len = g64(a + 16 + i * 16), ptr = g64(a + 24 + i * 16), n = strlen(s[i]);
            if (ptr && len) { int r = out(mm, ptr, s[i], len < n ? len : n); if (r) return r; }
            p64(a + 16 + i * 16, n);
        }
        return 0; }
    case 0x01: memset(a, 0, 16); return 0;                          /* GET_UNIQUE */
    case 0x02: p32(a, 1); return 0;                                 /* GET_MAGIC */
    case 0x05: {                                                    /* GET_CLIENT */
        if (g32(a)) return -EINVAL;
        memset(a + 4, 0, 36);
        p32(a + 4, 1);
        p64(a + 8, (uint64_t)d->pid);
        return 0; }
    case 0x07: case 0x0d: case 0x11: return 0;                      /* SET_VERSION, SET_CLIENT_CAP, AUTH_MAGIC */
    case 0x09: {                                                    /* GEM_CLOSE */
        uint32_t h = g32(a);
        struct nd_bo *b = bo_of(d, h);
        if (!b) return -EINVAL;
        d->bo[h - 1] = 0;
        d->mem[b->m.vram] -= b->m.size < d->mem[b->m.vram] ? b->m.size : d->mem[b->m.vram];
        bo_put(b);
        return 0; }
    case 0x0c: {                                                    /* GET_CAP */
        uint64_t v;
        switch (g64(a)) {
        case 0x5: v = 3; break;                                     /* PRIME import | export */
        case 0x6: v = 1; break;                                     /* TIMESTAMP_MONOTONIC */
        case 0x13: case 0x14: v = 1; break;                         /* SYNCOBJ, SYNCOBJ_TIMELINE */
        case 0x10: v = 1; break;                                    /* ADDFB2_MODIFIERS */
        case 0x1: case 0x2: case 0x3: case 0x4: case 0x8: case 0x9: case 0x11: v = 0; break;
        default: return -EINVAL;
        }
        p64(a + 8, v);
        return 0; }
    case 0x2d: {                                                    /* PRIME_HANDLE_TO_FD */
        struct nd_bo *b = bo_of(d, g32(a));
        if (!b) return -ENOENT;
        struct nd_share *x = kzalloc(sizeof *x);
        if (!x) return -ENOMEM;
        share_move(d, b);
        b->refs++;
        b->exported = 1;
        x->kind = SH_BO; x->bo = b;
        int fd = share_fd(x, g32(a + 4));
        if (fd < 0) return fd;
        p32(a + 8, (uint32_t)fd);
        return 0; }
    case 0x2e: {                                                    /* PRIME_FD_TO_HANDLE */
        struct nd_share *x = share_of((int32_t)g32(a + 8));
        if (!x || x->kind != SH_BO) return -EINVAL;
        for (uint32_t i = 0; i < d->nbo; i++) if (d->bo[i] == x->bo) { p32(a, i + 1); return 0; }
        x->bo->refs++;
        uint32_t h = bo_handle(d, x->bo);
        if (!h) { bo_put(x->bo); return -ENOMEM; }
        p32(a, h);
        return 0; }
    }
    if (nr >= 0xBF && nr <= 0xCD) return drm_syncobj(d, mm, nr, a);
    return -EINVAL;
}

static const char *name_of(uint32_t nr)
{
    switch (nr) {
    case 0x00: return "VERSION"; case 0x09: return "GEM_CLOSE"; case 0x0c: return "GET_CAP"; case 0x2d: return "PRIME_HANDLE_TO_FD";
    case 0x2e: return "PRIME_FD_TO_HANDLE"; case NV_GETPARAM: return "GETPARAM"; case NV_CHANNEL_ALLOC: return "CHANNEL_ALLOC";
    case NV_CHANNEL_FREE: return "CHANNEL_FREE"; case NV_NVIF: return "NVIF"; case NV_VM_INIT: return "VM_INIT";
    case NV_VM_BIND: return "VM_BIND"; case NV_EXEC: return "EXEC"; case NV_GET_ZCULL_INFO: return "GET_ZCULL_INFO";
    case NV_GEM_NEW: return "GEM_NEW"; case NV_GEM_PUSHBUF: return "GEM_PUSHBUF"; case NV_GEM_CPU_PREP: return "GEM_CPU_PREP";
    case NV_GEM_CPU_FINI: return "GEM_CPU_FINI"; case NV_GEM_INFO: return "GEM_INFO";
    }
    return nr >= 0xBF && nr <= 0xCD ? "SYNCOBJ" : "?";
}

static int drm_ioctl(struct nd_file *d, const struct vfs_linux_ioctl *li)
{
    uint32_t req = li->req, nr = IOC_NR(req), sz = IOC_SIZE(req), dir = IOC_DIR(req);
    if (IOC_TYPE(req) != 'd') return -ENOTTY;
    uint8_t a[512] __attribute__((aligned(8)));
    memset(a, 0, sizeof a);
    if (sz > sizeof a) return -EINVAL;
    int r = (dir & 1) ? in(li->mm, a, li->arg, sz) : 0;
    uint64_t first = g64(a);
    if (!r) switch (nr) {
        case NV_GETPARAM: r = nv_getparam(d, a); break;
        case NV_SETPARAM: case NV_SVM_INIT: case NV_GEM_PUSHBUF: case NV_GET_ZCULL_INFO: r = -ENOSYS; break;
        case NV_CHANNEL_ALLOC: r = sz < NVCA_SIZE ? -EINVAL : nv_channel_alloc(d, a); break;
        case NV_CHANNEL_FREE: { struct nd_chan *c = chan_of(d, (int32_t)g32(a)); if (c) chan_drop(c); r = c ? 0 : -ENOENT; break; }
        case NV_NVIF: r = nv_nvif(d, a, sz); break;
        case NV_VM_INIT: r = nv_vm_init(d, a); break;
        case NV_VM_BIND: r = nv_vm_bind(d, li->mm, a); break;
        case NV_EXEC: r = nv_exec(d, li->mm, a); break;
        case NV_GEM_NEW: r = nv_gem_new(d, a); break;
        case NV_GEM_INFO: r = nv_gem_info(d, a); break;
        case NV_GEM_CPU_PREP: r = nv_cpu_prep(d, a); break;
        case NV_GEM_CPU_FINI: r = bo_of(d, g32(a)) ? 0 : -ENOENT; break;
        default: r = nr >= 0x40 && nr < 0xA0 ? -EINVAL : drm_core(d, li->mm, nr, a);
    }
    if (!r && (dir & 2)) r = out(li->mm, li->arg, a, sz);
    n_calls++;
    if (r) n_errors++;
    static int lim;
    if (!lim) lim = kcmdline_int("nvidia.drmlog", 3);
    if (d->logged[nr] < (uint32_t)lim || (r && r != -ETIME && r != -EBUSY && d->logged[nr] < 20)) {
        d->logged[nr]++;
        DLOG(KLOG_INFO, "pid %d %s (%llx): %d", d->pid, name_of(nr), (unsigned long long)first, r);
    }
    return r;
}

/* ------------------------------------------------------------ the DRM file (gpudri.c makes the nodes) */
static struct dri_card CARD;
static int render_ctx;

static void *dev_open(void *ctx, int flags, int *err)
{
    (void)flags;
    if (!on) { *err = -ENODEV; return 0; }
    struct proc *me = proc_cur();
    const char *prog = me ? proc_name(me) : "";
    if ((*err = dri_may_open(&CARD, prog))) return 0;
    struct nd_file *d = kzalloc(sizeof *d);
    if (!d) { *err = -ENOMEM; return 0; }
    d->render = ctx == &render_ctx;
    d->pid = p_getpid();
    d->next = files;
    files = d;
    if (n_files < 64) DLOG(KLOG_INFO, "pid %d (%s) opened its %s node", d->pid, prog, d->render ? "render" : "primary");
    mod_get(self);
    n_files++;
    return d;
}

static void dev_close(void *ctx)
{
    struct nd_file *d = ctx;
    for (struct nd_file **pp = &files; *pp; pp = &(*pp)->next) if (*pp == d) { *pp = d->next; break; }
    for (int i = 0; i < ND_CHANNELS; i++) if (NC[i].used && NC[i].file == d) chan_drop(&NC[i]);
    while (d->nb) bind_drop(d, d->nb - 1);
    for (uint32_t i = 0; i < d->nbo; i++) if (d->bo[i]) bo_put(d->bo[i]);
    for (uint32_t i = 0; i < d->nso; i++) if (d->so[i]) so_put(d->so[i]);
    if (d->vas) nd_vas_free(d->vas);
    kmfree(d->bo); kmfree(d->so); kmfree(d->b);
    DLOG(KLOG_INFO, "pid %d closed its file (at most %llu MiB of card memory, %llu MiB of the computer's; %u ioctls so far, %u refused)", d->pid,
         (unsigned long long)(d->peak[1] >> 20), (unsigned long long)(d->peak[0] >> 20), n_calls, n_errors);
    kmfree(d);
    n_files--;
    mod_put(self);
}

static int dev_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct nd_file *d = ctx;
    if (req == VFS_IOC_LINUX) return drm_ioctl(d, arg);
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        struct nd_bo *b = bo_of(d, (uint32_t)(m->off >> 32));
        if (!b) { m->err = -EINVAL; return 0; }
        return bo_mmap(b, m, m->off & 0xFFFFFFFFull);
    }
    return -ENOTTY;
}
static const struct vfs_node_ops dev_ops = { .ioctl = dev_ioctl, .close = dev_close, .open_priv = dev_open };

/* ------------------------------------------------------------ the system's switch (gpudri.c): status and apply */
static void card_status(void (*out)(const char *line))
{
    char l[200];
    ksnprintf(l, sizeof l, "NVIDIA's core under nouveau's interface: chipset %03x, %llu MiB, %u GPCs %u TPCs (not tried on a card yet)",
              ND.chipset, (unsigned long long)(ND.vram >> 20), ND.gpcs, ND.tpcs);
    out(l);
    int ch = 0;
    for (int i = 0; i < ND_CHANNELS; i++) ch += NC[i].used;
    ksnprintf(l, sizeof l, "%u files open, %d channels, %u jobs; %u requests, %u refused", n_files, ch, n_jobs, n_calls, n_errors);
    out(l);
    if (!nvdv_user_channels || nvdv_user_channels() != 1) out("no channels: nvidia.ko is older than tools/nvidia/userchan.patch");
}

static int card_apply(int asked)
{
    (void)asked;
    if (!on) return 0;
    if (dri_mode(&CARD) == DRI_SOFTWARE) { dri_nodes_off(&CARD); return 0; }
    return dri_nodes_on(&CARD);
}

/* ------------------------------------------------------------ /proc/driver/nvidia/drm */
static void p_text(struct ptext *t)
{
    char rp[32];
    ptext_printf(t, "on %d render %s share %s\n", on, *dri_render_path(&CARD, rp, sizeof rp) ? rp : "none", node_share);
    ptext_printf(t, "chipset %03x vram_mib %llu bar1_mib %llu gpcs %u tpcs %u channel %04x classes", ND.chipset,
                 (unsigned long long)(ND.vram >> 20), (unsigned long long)(ND.bar1 >> 20), ND.gpcs, ND.tpcs, ND.chan_cls);
    for (int i = 0; i < ND.ncls; i++) ptext_printf(t, " %04x", ND.cls[i]);
    ptext_printf(t, "\nfiles %u ioctls %u refused %u jobs %u user_channels %d\n", n_files, n_calls, n_errors, n_jobs,
                 nvdv_user_channels ? nvdv_user_channels() : 0);
    for (int i = 0; i < ND_CHANNELS; i++) {
        const struct nd_chan *c = &NC[i];
        if (!c->used) continue;
        ptext_printf(t, "channel %d pid %d jobs %llu seq %llu fence %u dead %d\n", i, ((struct nd_file *)c->file)->pid,
                     (unsigned long long)c->jobs, (unsigned long long)c->seq, c->ctl.cpu ? fence_word(c) : 0, c->dead);
    }
}
static struct ptext_file p_file_ = { "/proc/driver/nvidia/drm", p_text, 0, 0, 0 };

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

static int nd_init(struct module *m)
{
    self = m;
    if (kcmdline_int("nvidia.drm", -1) == 0) { DLOG(KLOG_INFO, "off (nvidia.drm=0)"); return -ENODEV; }
    const struct nvcard *row = 0;
    ND.pd = nv_card(&row);
    if (!ND.pd || !row) { DLOG(KLOG_INFO, "no NVIDIA card DeviOS knows: nothing done"); return -ENODEV; }
    ND.name = row->name;
    int r = nd_rm_start();
    if (r) { DLOG(KLOG_NOTICE, "NVIDIA's core did not answer (%d): nvidia.ko not ready?", r); nd_rm_stop(); return r; }
    /* the hidden node of its dma-bufs and syncobjs: /dev/dri/.share1 on (the Radeon's is .share) */
    r = -EEXIST;
    for (int n = 1; n < DRI_MAX && r == -EEXIST; n++) {
        ksnprintf(node_share, sizeof node_share, DRI_SHARE "%d", n);
        r = vfs_synth_node_mod(node_share, S_IFCHR | 0666, 0, &share_ops, 0, m);
    }
    if (r) { DLOG(KLOG_ERR, "no node for its dma-bufs (%d)", r); node_share[0] = 0; nd_rm_stop(); return r; }
    share_on = 1;
    CARD = (struct dri_card){ .driver = "nouveau", .word = "nvidia", .name = ND.name, .pd = ND.pd, .ops = &dev_ops,
                              .ctx_primary = 0, .ctx_render = &render_ctx, .status = card_status, .apply = card_apply,
                              .minor = -1, .slot = -1 };
    on = 1;
    dri_register(&CARD, m);
    ptext_add(&p_file_, m);
    card_apply(0);
    char rp[32];
    DLOG(KLOG_INFO, "nouveau 1.4.1 for Mesa's NVK on the %s (chipset %03x): %s; dma-bufs %s", ND.name, ND.chipset,
         *dri_render_path(&CARD, rp, sizeof rp) ? rp : "no node (gl.conf: software)", node_share);
    return 0;
}

static void nd_exit(struct module *m, int handover)
{
    (void)m; (void)handover;
    on = 0;
    dri_nodes_off(&CARD);
    dri_unregister(&CARD);
    if (share_on) vfs_synth_remove(node_share);
    share_on = 0;
    for (int i = 0; i < ND_CHANNELS; i++) if (NC[i].used) chan_drop(&NC[i]);
    nd_rm_stop();
    DLOG(KLOG_INFO, "stopped (%u ioctls, %u refused, %u jobs)", n_calls, n_errors, n_jobs);
}

MOD_INFO_BEGIN("nvidia-drm", "0.1", "nouveau's DRM interface over NVIDIA's core, for Mesa's NVK")
    .depends = "",
    .init = nd_init, .exit = nd_exit,
MOD_INFO_END
