/* gpu_drm.c -- Linux's amdgpu DRM interface on DeviOS.
 *
 * /dev/dri/card0 (226:0) and /dev/dri/renderD128 (226:128): every open is a DRM file with its own
 * GPU VM (gpu_vm.c), GEM handles, contexts and syncobjs.  Programs use the Linux ABI's ioctl()
 * (vfs.h's VFS_IOC_LINUX hands us the request, the argument and the program's memory) and mmap()
 * (VFS_IOC_MMAP).  The ioctls are the ones RADV (Mesa 26.3) and libdrm_amdgpu issue; the list
 * and each one's status are in docs/radeon-3d.md.
 *
 * Fences are (ring, sequence) pairs of gpu_gfx.c's rings; a ring that is off counts as signalled.
 * Waits poll every millisecond from the calling task (CPU 0, cooperative).
 * every buffer knows the last job that lists it (GEM_WAIT_IDLE; a dma-buf polls readable once
 * it is done, which the compositor waits for).
 * dma-buf, syncobj and sync_file file descriptors are opens of one hidden node,
 * /dev/dri/.share: the object is handed to that open just before it (drm_pending).
 * /sys/dev/char/226:{0,128}/device/ holds the PCI files libdrm's drmGetDevice2 reads.
 * DeviOS's own ioctl DEVIOS_SHOW (number 0x60): a buffer shown in a desktop window, until the
 * Wayland compositor takes buffers.
 * Part of the module amdgpu: every open file holds the module (mod_get), so it is not unloaded
 * under a program; gpu_drm_stop takes the nodes away. */
#include "gpu_int.h"
#include "uproc.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "task.h"
#include "clock.h"
#include "ui.h"

#define DRM_MAJOR       226
#define DRM_SHARE_GET   0x44524D53u            /* "DRMS": the share node's object (kernel only) */
#define DRM_IOC_NR(r)       ((r) & 0xFFu)
#define DRM_IOC_TYPE(r)     (((r) >> 8) & 0xFFu)
#define DRM_IOC_SIZE(r)     (((r) >> 16) & 0x3FFFu)
#define DRM_IOC_DIR(r)      ((r) >> 30)             /* 1 write (in), 2 read (out) */
#define DRM_CMD             0x40                    /* DRM_COMMAND_BASE */
#define DRM_MAX_IBS     16                      /* IBs in one job */

/* ------------------------------------------------------------ objects */
struct drm_fence { int ring; uint64_t seq; };   /* ring -1: signalled already */
struct drm_point { uint64_t point; struct drm_fence f; };
struct drm_syncobj {
    int refs;
    int has;                                    /* binary: a fence is attached */
    struct drm_fence f;
    struct drm_point *pts;                      /* timeline points, ascending */
    uint32_t npts, cpts;
    uint64_t done_point;                        /* every point up to here signalled */
};
#define DRM_SHARE_BO    1
#define DRM_SHARE_SYNC  2
#define DRM_SHARE_FILE  3                           /* a sync_file */
struct drm_share { int kind; struct vm_bo *bo; struct drm_syncobj *so; struct drm_fence f, f2; };   /* f2: a merged sync_file's other ring */

struct drm_file {
    int render;
    struct vm_space *vm;
    struct vm_bo **bo;                          /* GEM handle h is bo[h - 1] */
    uint32_t nbo;
    struct drm_syncobj **so;
    uint32_t nso;
    uint8_t ctx[64];                            /* context ids 1-64 in use */
    uint8_t lost[64];                           /* 1 its job was ended, 2 it hung the ring, 3 its job went with another's */
    uint64_t bare[GPU_NRINGS];                  /* its newest job that did not say which buffers it uses */
    uint64_t mem[3], peak[3];                   /* bytes behind its handles, by GPU_DOM_* */
    uint32_t lists;                             /* BO list handles given out (BO_LIST is a no-op) */
    uint32_t logged[256];                       /* per ioctl: lines written */
    int pid;
    int moving, nomove;                         /* drm_move is at work; a copy of it was lost */
    uint32_t exports, stayed;                   /* log lines about shared buffers */
};

static int drm_share_on;                        /* (drm_on: gpu_gl.c) */
static struct drm_share *drm_pending;
static uint32_t drm_calls, drm_errors;

static int drm_fence_done(struct drm_fence f)
{
    return f.ring < 0 || !gpu_gfx_ring_on(f.ring) || gpu_gfx_done(f.ring) >= f.seq;
}

/* the deadline in clock_ns(): Linux's absolute CLOCK_MONOTONIC nanoseconds (amdgpu, syncobj) */
static int drm_expired(int64_t deadline) { return deadline >= 0 && (int64_t)clock_ns() >= deadline; }

/* ------------------------------------------------------------ syncobjs */
static struct drm_syncobj *drm_so_new(int signalled)
{
    struct drm_syncobj *s = kzalloc(sizeof *s);
    if (!s) return 0;
    s->refs = 1;
    if (signalled) { s->has = 1; s->f.ring = -1; }
    return s;
}

static void drm_so_put(struct drm_syncobj *s)
{
    if (!s || --s->refs > 0) return;
    kmfree(s->pts);
    kmfree(s);
}

static void drm_so_gc(struct drm_syncobj *s)
{
    uint32_t k = 0;
    while (k < s->npts && drm_fence_done(s->pts[k].f)) { s->done_point = s->pts[k].point; k++; }
    if (!k) return;
    for (uint32_t i = k; i < s->npts; i++) s->pts[i - k] = s->pts[i];
    s->npts -= k;
}

static uint64_t gl_gen;                         /* counts submissions and syncobj changes (drm_nap) */
static int drm_so_add(struct drm_syncobj *s, uint64_t point, struct drm_fence f)
{
    gl_gen++;
    if (!point) { s->has = 1; s->f = f; return 0; }
    drm_so_gc(s);
    uint64_t last = s->npts ? s->pts[s->npts - 1].point : s->done_point;
    if (point <= last) return 0;                /* Linux: a point that goes back is dropped */
    if (s->npts == s->cpts) {
        uint32_t c = s->cpts ? s->cpts * 2 : 8;
        struct drm_point *n = kmalloc(c * sizeof *n);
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
    s->f = f;                                   /* the newest point is also the binary payload */
    return 0;
}

static uint64_t drm_so_value(struct drm_syncobj *s) { drm_so_gc(s); return s->done_point; }
static uint64_t drm_so_last(struct drm_syncobj *s) { return s->npts ? s->pts[s->npts - 1].point : s->done_point; }

/* the fence that point stands for: 0 found, 1 not submitted yet */
static int drm_so_fence(struct drm_syncobj *s, uint64_t point, struct drm_fence *f)
{
    if (!point) { if (!s->has) return 1; *f = s->f; return 0; }
    drm_so_gc(s);
    if (point <= s->done_point) { f->ring = -1; f->seq = 0; return 0; }
    for (uint32_t i = 0; i < s->npts; i++)
        if (s->pts[i].point >= point) { *f = s->pts[i].f; return 0; }
    return 1;
}

/* ------------------------------------------------------------ the share node */
static void drm_share_free(struct drm_share *x)
{
    if (!x) return;
    if (x->bo) gpu_bo_put(x->bo);
    if (x->so) drm_so_put(x->so);
    kmfree(x);
}

static void *drm_share_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct drm_share *x = drm_pending;
    drm_pending = 0;
    if (!x) *err = -ENXIO;
    else mod_get(gpu_self);
    return x;
}

static void drm_share_close(void *ctx) { drm_share_free(ctx); mod_put(gpu_self); }

/* no job on a ring uses the buffer any more (what a dma-buf's poll and GEM_WAIT_IDLE tell) */
static int drm_bo_idle(const struct vm_bo *b)
{
    for (int r = 0; r < GPU_NRINGS; r++) {
        struct drm_fence f = { r, b->last[r] };
        if (!drm_fence_done(f)) return 0;
    }
    struct drm_fence f = { GPU_RING_GFX, b->fill };
    return drm_fence_done(f);
}

static int drm_share_poll(void *ctx)
{
    struct drm_share *x = ctx;
    struct drm_fence f = x->f;
    if (x->kind == DRM_SHARE_SYNC) { if (!x->so->has) return 0; f = x->so->f; }
    if (x->kind == DRM_SHARE_BO) return drm_bo_idle(x->bo) ? VFS_POLLIN | VFS_POLLOUT : 0;
    return drm_fence_done(f) && drm_fence_done(x->f2) ? VFS_POLLIN : 0;
}

static int drm_bo_mmap(struct vm_bo *b, struct vfs_mmap *m, uint64_t off);

static int drm_share_fd(struct drm_share *x, uint32_t flags);
static struct drm_share *drm_share_of(int fd);
static struct drm_fence drm_later(struct drm_fence a, struct drm_fence b) { return a.ring < 0 || (b.ring == a.ring && b.seq > a.seq) ? b : a; }

/* the ioctls of the dma-buf and sync_file descriptors themselves */
static int drm_share_linux(struct drm_share *x, const struct vfs_linux_ioctl *li)
{
    uint32_t type = DRM_IOC_TYPE(li->req), nr = DRM_IOC_NR(li->req);
    uint8_t a[64];
    memset(a, 0, sizeof a);
    if (type == 'b' && x->kind == DRM_SHARE_BO) {
        int32_t fd;
        if (nr == 0) return 0;                          /* DMA_BUF_IOCTL_SYNC: the CPU's view is coherent */
        if (nr != 2 && nr != 3) return -ENOTTY;
        if (ucopy_in(li->mm, a, li->arg, 8, 1)) return -EFAULT;
        struct drm_share *y;
        if (nr == 3) {                                  /* IMPORT_SYNC_FILE: the buffer is busy until then */
            memcpy(&fd, a + 4, 4);
            if (!(y = drm_share_of(fd)) || y->kind != DRM_SHARE_FILE) return -EINVAL;
            struct drm_fence f[2] = { y->f, y->f2 };
            for (int i = 0; i < 2; i++) if (f[i].ring >= 0 && f[i].seq > x->bo->last[f[i].ring]) x->bo->last[f[i].ring] = f[i].seq;
            return 0;
        }
        if (!(y = kzalloc(sizeof *y))) return -ENOMEM;  /* EXPORT_SYNC_FILE */
        y->kind = DRM_SHARE_FILE;
        y->f.ring = GPU_RING_GFX; y->f.seq = x->bo->last[0] > x->bo->fill ? x->bo->last[0] : x->bo->fill;
        y->f2.ring = GPU_RING_COMPUTE; y->f2.seq = x->bo->last[1];
        fd = drm_share_fd(y, 0x80000u);
        if (fd < 0) return fd;
        memcpy(a + 4, &fd, 4);
        return ucopy_out(li->mm, li->arg, a, 8, 1) ? -EFAULT : 0;
    }
    if (type == '>' && x->kind == DRM_SHARE_FILE && nr == 3) {      /* SYNC_IOC_MERGE: name[32], fd2, fence, flags, pad */
        int32_t fd;
        if (ucopy_in(li->mm, a, li->arg, 48, 1)) return -EFAULT;
        memcpy(&fd, a + 32, 4);
        struct drm_share *o = drm_share_of(fd), *y;
        if (!o || o->kind != DRM_SHARE_FILE) return -EINVAL;
        if (!(y = kzalloc(sizeof *y))) return -ENOMEM;
        y->kind = DRM_SHARE_FILE; y->f.ring = y->f2.ring = -1;
        struct drm_fence all[4] = { x->f, x->f2, o->f, o->f2 };
        for (int i = 0; i < 4; i++) {
            if (all[i].ring == GPU_RING_GFX) y->f = drm_later(y->f, all[i]);
            if (all[i].ring == GPU_RING_COMPUTE) y->f2 = drm_later(y->f2, all[i]);
        }
        fd = drm_share_fd(y, 0x80000u);
        if (fd < 0) return fd;
        memcpy(a + 36, &fd, 4);
        return ucopy_out(li->mm, li->arg, a, 48, 1) ? -EFAULT : 0;
    }
    return -ENOTTY;
}

static int drm_share_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct drm_share *x = ctx;
    if (req == DRM_SHARE_GET) { *(struct drm_share **)arg = x; return 0; }
    if (req == VFS_IOC_LINUX) return drm_share_linux(x, arg);
    if (req == VFS_IOC_MMAP && x->kind == DRM_SHARE_BO) return drm_bo_mmap(x->bo, arg, ((struct vfs_mmap *)arg)->off);
    return -ENOTTY;
}

static uint64_t drm_share_size(void *ctx) { struct drm_share *x = ctx; return x && x->bo ? x->bo->size : 0; }

static const struct vfs_node_ops drm_share_ops = {
    .ioctl = drm_share_ioctl, .poll = drm_share_poll, .close = drm_share_close, .size = drm_share_size,
    .open_priv = drm_share_open,
};

/* a new fd for x (consumed either way): the fd or -errno */
static int drm_share_fd(struct drm_share *x, uint32_t flags)
{
    drm_pending = x;
    int fd = p_open("/dev/dri/.share", O_RDWR, 0);
    if (drm_pending) { drm_pending = 0; drm_share_free(x); }
    if (fd >= 0 && (flags & 0x80000u)) proc_fd_cloexec(fd, 1);     /* O_CLOEXEC */
    return fd;
}

static struct drm_share *drm_share_of(int fd)
{
    vfs_file *vf = p_file(fd);
    struct drm_share *x = 0;
    if (!vf || vfs_ioctl(vf, DRM_SHARE_GET, &x)) return 0;
    return x;
}

/* ------------------------------------------------------------ handles */
static struct vm_bo *drm_bo(struct drm_file *d, uint32_t h) { return h && h <= d->nbo ? d->bo[h - 1] : 0; }

static int drm_grow(void ***arr, uint32_t *n)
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

static uint32_t drm_bo_handle(struct drm_file *d, struct vm_bo *b)
{
    for (;;) {
        for (uint32_t i = 0; i < d->nbo; i++) if (!d->bo[i]) { d->bo[i] = b; return i + 1; }
        if (drm_grow((void ***)&d->bo, &d->nbo)) return 0;
    }
}

static struct drm_syncobj *drm_so(struct drm_file *d, uint32_t h) { return h && h <= d->nso ? d->so[h - 1] : 0; }

static uint32_t drm_so_handle(struct drm_file *d, struct drm_syncobj *s)
{
    for (;;) {
        for (uint32_t i = 0; i < d->nso; i++) if (!d->so[i]) { d->so[i] = s; return i + 1; }
        if (drm_grow((void ***)&d->so, &d->nso)) return 0;
    }
}

/* what the program holds (its peak goes into the log when it closes the file) */
static void drm_mem(struct drm_file *d, const struct vm_bo *b, int add)
{
    uint64_t *m = &d->mem[b->domain];
    *m = add ? *m + b->size : *m > b->size ? *m - b->size : 0;
    if (*m > d->peak[b->domain]) d->peak[b->domain] = *m;
}

/* ------------------------------------------------------------ mmap */
static int drm_bo_mmap(struct vm_bo *b, struct vfs_mmap *m, uint64_t off)
{
    if (off > b->size || m->len > b->size - off) { m->err = -EINVAL; return 0; }
    uint64_t n = m->len >> 12;
    m->pages = kmalloc((size_t)n * 8);
    if (!m->pages) { m->err = -ENOMEM; return 0; }
    for (uint64_t i = 0; i < n; i++) m->pages[i] = gpu_bo_phys(b, off + (i << 12));
    /* GTT is always cached: the GPU snoops it (vm_pte_bits), and USWC would only make the CPU's reads slow */
    m->wc = b->domain == GPU_DOM_VRAM;
    b->mapped = 1;
    if (b->fill) gpu_gfx_wait(GPU_RING_GFX, b->fill, 2000000);       /* the clearing first, then the program's writes */
    return 0;
}

/* ------------------------------------------------------------ copies */
static int drm_in(struct mm *mm, void *k, uint64_t u, size_t n) { return n && ucopy_in(mm, k, u, n, 1) ? -EFAULT : 0; }
static int drm_out(struct mm *mm, uint64_t u, const void *k, size_t n) { return n && ucopy_out(mm, u, k, n, 1) ? -EFAULT : 0; }

/* an array of n u32/u64 from the program (kmalloc'd; 0 and *err on failure) */
static void *drm_array(struct mm *mm, uint64_t u, uint32_t n, size_t each, int *err)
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

/* ------------------------------------------------------------ waits */
static uint64_t gfx_clock(void)
{
    wr(0xEC26u, 1);                                                         /* RLC_CAPTURE_GPU_CLOCK_COUNT */
    return (uint64_t)rr(0xEC24u) | ((uint64_t)rr(0xEC25u) << 32);
}

/* there is no fence interrupt, so a sleeping task goes on when CPU 0's main loop finds its fence done: at
 * its 1 kHz tick, or at once while the loop does not halt.  It does not for the first hot_us of a wait (gl_hot, from
 * gpu_hang.c's poller): most jobs end within that, and a long one costs no CPU. */
static uint64_t gl_hot_until;
static int gl_waiters;
static int gl_hot(void)                                     /* gpu_hang.c's poller, each pass of CPU 0's main loop */
{
    static uint64_t last;
    uint64_t now = clock_us();
    if (gl_waiters && last) st_add(&st_pass, now - last);
    last = gl_waiters ? now : 0;
    return now < gl_hot_until;
}
static void gl_warm(uint64_t t0) { if (t0 + hot_us > gl_hot_until) gl_hot_until = t0 + hot_us; }

struct drm_waiter { const struct drm_fence *f; uint32_t n, first; int all; };
static int drm_wait_done(void *arg)
{
    struct drm_waiter *w = arg;
    uint32_t done = 0;
    w->first = w->n;
    for (uint32_t i = 0; i < w->n; i++) {
        if (drm_fence_done(w->f[i])) { done++; if (w->first == w->n) w->first = i; }
        else if (w->all) return 0;
    }
    return w->all || done;
}
static int gl_gen_moved(void *arg) { return gl_gen != *(uint64_t *)arg; }
/* until something is submitted (1 ms at most: the caller looks again) */
static void drm_nap(uint64_t t0)
{
    uint64_t was = gl_gen;
    gl_warm(t0);
    if (task_wait_until(gl_gen_moved, &was, 1) == -EINTR) task_yield();
}

/* wait for n fences (all or any): 0, -ETIME; *first: the first signalled one */
static int drm_wait(const struct drm_fence *f, uint32_t n, int all, int64_t deadline, uint32_t *first)
{
    struct drm_waiter w = { f, n, 0, all };
    int r = 0;
    if (drm_wait_done(&w)) st_ready++;
    else if (drm_expired(deadline)) return -ETIME;      /* only asked */
    else {
        uint64_t t0 = clock_us();
        int done = 0;
        while (!(done = drm_wait_done(&w)) && clock_us() - t0 < SPIN_US) __asm__ volatile ("pause");
        if (done) st_spun++;
        else {
            gl_warm(t0);
            while (!drm_wait_done(&w)) {
                int64_t left = deadline < 0 ? 100000000 : deadline - (int64_t)clock_ns();
                if (left <= 0) { r = -ETIME; break; }
                gl_waiters++;                           /* an AP that holds the kernel lock may wake it too */
                task_io_wait(drm_wait_done, &w, clock_us() + (left >= 100000000 ? 100000 : (uint64_t)left / 1000 + 1));
                gl_waiters--;
            }
            uint64_t now = clock_us(), end = 0, a, b;
            st_add(&st_wait, now - t0);
            for (uint32_t i = 0; i < n && !r; i++)
                if (f[i].ring == GPU_RING_GFX && gfx_job_times(f[i].seq, &a, &b) && (all ? b > end : !end || b < end)) end = b;
            if (end) st_add(&st_late, now > end ? now - end : 0);
        }
    }
    if (!r && first) *first = w.first == n ? 0 : w.first;
    return r;
}

/* the jobs that may use b: those that list it, jobs without a list, every job for a buffer that is in no list; its clearing */
static void drm_bo_fences(const struct drm_file *d, const struct vm_bo *b, struct drm_fence f[3])
{
    for (int i = 0; i < 2; i++) {
        uint64_t m = (b->flags & (1u << 6)) ? d->vm->used[i] : d->bare[i];
        f[i].ring = i;
        f[i].seq = m > b->last[i] ? m : b->last[i];
    }
    f[2].ring = GPU_RING_GFX;
    f[2].seq = b->fill;
}

/* ------------------------------------------------------------ a shared picture goes to system RAM
 * the compositor reads it with the CPU: through its caches from system RAM (GTT), but uncached
 * from VRAM, about 60 MB/s on the test laptop.  Mesa has drawn into the buffer before it hands it out, so
 * the engine copies it (CP DMA, in the program's own VM at addresses INFO keeps from programs) and the
 * program's mappings are switched over.  The copy is believed only when the user fence behind it was
 * written: after a reset of the ring the ordinary fences count as passed. */
#define MOVE_VA     0xFFFF80000000ull           /* the commands; + 512 MiB the VRAM, + 1 GiB the system RAM */
#define MOVE_MAX    (256ull << 20)
#define MOVE_STEP   (2u << 20)
#define MOVE_US     2000000
static const char *drm_move_copy(struct drm_file *d, struct vm_bo *b, struct vm_bo *n, struct vm_bo *cmd, const struct drm_fence was[3])
{
    const uint64_t src = MOVE_VA + (512ull << 20), dst = MOVE_VA + (1024ull << 20);
    volatile uint32_t *ib = gpu_vptr(cmd->off), *uf = ib + 1022;
    struct gpu_ib one = { MOVE_VA, 0 };
    for (uint64_t o = 0; o < b->size; o += MOVE_STEP) {
        ib[one.dw++] = PKT3(OP_DMA_DATA, 5);
        ib[one.dw++] = (1u << 31) | (3u << 29) | (3u << 20);       /* as gfx_dma_ib's copy */
        ib[one.dw++] = (uint32_t)(src + o); ib[one.dw++] = (uint32_t)((src + o) >> 32);
        ib[one.dw++] = (uint32_t)(dst + o); ib[one.dw++] = (uint32_t)((dst + o) >> 32);
        ib[one.dw++] = b->size - o < MOVE_STEP ? (uint32_t)(b->size - o) : MOVE_STEP;
    }
    while (one.dw & 7) ib[one.dw++] = NOP_1;
    int r = gpu_vm_map(d->vm, MOVE_VA, 4096, cmd, 0, GPU_VA_READ | GPU_VA_EXEC);
    if (!r) r = gpu_vm_map(d->vm, src, b->size, b, 0, GPU_VA_READ);
    if (!r) r = gpu_vm_map(d->vm, dst, n->size, n, 0, GPU_VA_READ | GPU_VA_WRITE);
    uint64_t seq = 0;
    for (int t = 0; !r; t++) {                          /* as drm_cs */
        int vmid = gpu_vm_bind(d->vm);
        r = vmid < 0 ? vmid : gpu_gfx_submit_uf(GPU_RING_GFX, vmid, gpu_vm_pd(d->vm), &one, 1, gpu_vram_mc(cmd->off) + 4088, &seq);
        if (r != -EBUSY || t >= 2000) break;
        r = 0;
        task_sleep_ms(1);
    }
    if (!r) {
        gpu_vm_used(d->vm, GPU_RING_GFX, seq);
        if (gpu_gfx_wait(GPU_RING_GFX, seq, MOVE_US) == -ETIME) {
            d->nomove = 1;                              /* it may still run: its mappings, and the memory behind them, stay until the VM goes */
            return "the engine did not finish the copy";
        }
    }
    gpu_vm_unmap(d->vm, MOVE_VA); gpu_vm_unmap(d->vm, src); gpu_vm_unmap(d->vm, dst);
    if (r) return "the copy could not be started";
    if ((uf[0] | (uint64_t)uf[1] << 32) != seq) { d->nomove = 1; return "the copy was lost in a reset"; }
    struct drm_fence f[3];                              /* no sleep from here to the switch */
    drm_bo_fences(d, b, f);
    for (int i = 0; i < 2; i++) if (f[i].seq != was[i].seq && (i != GPU_RING_GFX || f[i].seq != seq)) return "a new job uses it";
    return b->mapped || b->exported ? "it was mapped or shared meanwhile" : 0;
}

/* 0: b is in system RAM now, else why it stays (whole and usable) in VRAM */
static const char *drm_move(struct drm_file *d, struct vm_bo *b)
{
    if (b->domain != GPU_DOM_VRAM) return "it was there already";
    if (b->mapped) return "a program has it mapped";    /* its page tables hold the VRAM's addresses, and only the core could change them */
    if (b->exported) return "it was shared before";     /* another program's GPU VM may map it */
    if (b->size > MOVE_MAX) return "it is too big";
    if (d->nomove) return "an earlier copy was lost";
    struct drm_fence f[3];
    drm_bo_fences(d, b, f);
    int used = f[0].seq || f[1].seq, err;
    if (used && drm_wait(f, 3, 1, (int64_t)clock_ns() + MOVE_US * 1000ll, 0)) return "its jobs did not finish";
    if (used && !gpu_gfx_ring_on(GPU_RING_GFX)) return "the engine is off";
    struct vm_bo *n = gpu_bo_new(b->size, GPU_DOM_GTT, b->flags, 0, &err), *cmd = 0;
    if (!n) return "no system RAM is free for it";
    const char *why = 0;
    if (used) {
        if (!(cmd = gpu_bo_new(4096, GPU_DOM_VRAM, 0, 0, &err))) why = "no VRAM is free for the commands";
        else {
            drm_bo_fences(d, b, f);                     /* (gpu_bo_new may sleep) */
            why = drm_wait(f, 3, 1, (int64_t)clock_ns() + MOVE_US * 1000ll, 0) ? "its jobs did not finish" : drm_move_copy(d, b, n, cmd, f);
        }
    } else {
        drm_bo_fences(d, b, f);
        if (f[0].seq || f[1].seq || b->mapped || b->exported) why = "it was used meanwhile";
    }
    if (cmd) gpu_bo_put(cmd);
    if (why) { gpu_bo_put(n); return why; }
    vm_bo_to_gtt(d->vm, b, n);
    return 0;
}

static void drm_export(struct drm_file *d, struct vm_bo *b)
{
    const char *was = b->domain == GPU_DOM_VRAM ? "VRAM" : "system RAM";
    uint64_t j0 = b->last[0], j1 = b->last[1], t0 = clock_us();
    for (int t = 0; d->moving && t < 5000; t++) task_sleep_ms(1);   /* another thread's: one set of addresses */
    const char *why = "another move is not over";
    if (!d->moving) {
        d->moving = 1;
        for (int t = 0; t < 3; t++) if (!(why = drm_move(d, b)) || strcmp(why, "a new job uses it")) break;
        d->moving = 0;
    }
    int vram = b->domain == GPU_DOM_VRAM;
    if (d->exports++ < 6 || (vram && d->stayed < 20))
        gi("drm: pid %d shares a buffer of %llu KiB from %s (last jobs: gfx %llu, compute %llu): %s%s%s, %llu us", d->pid,
           (unsigned long long)(b->size >> 10), was, (unsigned long long)j0, (unsigned long long)j1,
           why ? vram ? "stays in VRAM" : "not moved" : j0 || j1 ? "copied to system RAM" : "now in system RAM", why ? ": " : "", why ? why : "",
           (unsigned long long)(clock_us() - t0));
    if (vram) d->stayed++;
}

/* ------------------------------------------------------------ DEVIOS_SHOW
 * it showed a buffer in a kernel window; the kernel has no windows any more
 * (dv-compositor draws the desktop), so it answers -EOPNOTSUPP: show the buffer through Wayland. */
static int drm_show(struct drm_file *d, uint8_t *a)
{
    (void)d; (void)a;
    static int told;
    if (!told++) gi("drm: DEVIOS_SHOW: no kernel windows any more (show the buffer through Wayland)");
    return -EOPNOTSUPP;
}

/* ------------------------------------------------------------ INFO */
static void drm_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void drm_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static int drm_info_dev(uint8_t *o)            /* struct drm_amdgpu_info_device (Linux 6.16 layout) */
{
    memset(o, 0, 448);
    const struct pci_dev *pd = g.pd;
    uint32_t cus = 0;
    for (uint32_t m = gpu_gi.cu_mask; m; m &= m - 1) cus++;
    uint32_t rbs = 0;
    for (uint32_t m = gpu_gi.rb_mask; m; m &= m - 1) rbs++;
    uint32_t ao = 0;                            /* always-on CUs: the first two (APUs) */
    for (int i = 0, k = 0; i < 16 && k < 2; i++) if (gpu_gi.cu_mask & (1u << i)) { ao |= 1u << i; k++; }
    drm_put32(o + 0, pd->device);
    drm_put32(o + 4, g.rev);                        /* chip_rev: the ATI revision strap */
    drm_put32(o + 8, g.rev >= 8 ? g.rev + 0x79 : g.rev == 1 ? 0x21 : g.rev + 1);   /* external_rev (soc15.c) */
    drm_put32(o + 12, pd->revision);
    drm_put32(o + 16, 142);                         /* AMDGPU_FAMILY_RV */
    drm_put32(o + 20, 1);                           /* shader engines */
    drm_put32(o + 24, 1);                           /* shader arrays per engine */
    drm_put32(o + 28, 25000);                       /* gpu_counter_freq, kHz */
    drm_put64(o + 32, 1100000);                     /* max_engine_clock, kHz */
    drm_put64(o + 40, 1200000);                     /* max_memory_clock */
    drm_put32(o + 48, cus);
    drm_put32(o + 52, ao);
    drm_put32(o + 56, gpu_gi.cu_mask);              /* cu_bitmap[0][0] */
    drm_put32(o + 120, gpu_gi.rb_mask);
    drm_put32(o + 124, rbs);
    drm_put32(o + 128, 8);                          /* hw gfx contexts */
    drm_put32(o + 132, 3);                          /* pcie gen */
    drm_put64(o + 136, 1);                          /* AMDGPU_IDS_FLAGS_FUSION: an APU */
    drm_put64(o + 144, 0x10000);                    /* virtual_address_offset */
    drm_put64(o + 152, 0x800000000000ull);          /* virtual_address_max */
    drm_put32(o + 160, 4096);                       /* va alignment */
    drm_put32(o + 164, 2u << 20);                   /* pte_fragment_size */
    drm_put32(o + 168, 4096);                       /* gart page */
    drm_put32(o + 172, 0x8000);                     /* ce ram */
    drm_put32(o + 176, 8);                          /* AMDGPU_VRAM_TYPE_DDR4 */
    drm_put32(o + 180, 128);                        /* vram bit width */
    drm_put32(o + 188, 1);                          /* gc_double_offchip_lds_buf */
    drm_put32(o + 240, 64);                         /* wave_front_size */
    drm_put32(o + 244, 256);                        /* VGPRs */
    drm_put32(o + 248, gpu_gi.cu_per_sh);
    drm_put32(o + 252, 2);                          /* TCC blocks */
    drm_put32(o + 256, 32);                         /* gs_vgt_table_depth */
    drm_put32(o + 260, 1792);                       /* gs_prim_buffer_depth */
    drm_put32(o + 264, 32);                         /* max_gs_waves_per_vgt */
    drm_put32(o + 268, 16);                         /* pcie lanes */
    drm_put32(o + 272, ao);                         /* cu_ao_bitmap[0][0] */
    drm_put64(o + 336, 0xffff800000000000ull);      /* high_va_offset */
    drm_put64(o + 344, 0xffffffff80000000ull);      /* high_va_max: the last 2 GiB are drm_move's */
    /* Raven's caches (gfx_v9_0's cache info), KiB */
    drm_put64(o + 368, 200000);
    drm_put32(o + 384, 16);
    drm_put32(o + 388, 1);
    drm_put32(o + 392, 16);
    drm_put32(o + 396, 32);
    drm_put32(o + 404, 1024);
    return 0;
}

static int drm_info(struct drm_file *d, struct mm *mm, const uint8_t *a)
{
    uint64_t ret;
    uint32_t size, query, p0, p1, p2;
    memcpy(&ret, a, 8); memcpy(&size, a + 8, 4); memcpy(&query, a + 12, 4);
    memcpy(&p0, a + 16, 4); memcpy(&p1, a + 20, 4); memcpy(&p2, a + 24, 4);
    (void)d;
    uint8_t o[512];
    uint32_t n = 0;
    memset(o, 0, sizeof o);
    struct gpu_vm_stats st;
    gpu_vm_stats(&st);
    switch (query) {
    case 0x00: drm_put32(o, 1); n = 4; break;                               /* ACCEL_WORKING */
    case 0x02: {                                                        /* HW_IP_INFO */
        int ring = p0 == 0 ? GPU_RING_GFX : p0 == 1 ? GPU_RING_COMPUTE : -1;
        if (p1) return -EINVAL;
        drm_put32(o, ring >= 0 ? 9 : 0);
        drm_put32(o + 4, 0);
        drm_put32(o + 16, 32);                                              /* ib start / size alignment */
        drm_put32(o + 20, 32);
        drm_put32(o + 24, ring >= 0 && gpu_gfx_ring_on(ring) ? 1 : 0);      /* available_rings */
        drm_put32(o + 28, ring >= 0 ? (9u << 16) | (1u << 8) : 0);          /* ip_discovery_version: GC 9.1.0 */
        n = 32;
        break; }
    case 0x03: drm_put32(o, p0 <= 1 ? 1 : 0); n = 4; break;                 /* HW_IP_COUNT */
    case 0x05:                                                          /* TIMESTAMP: the RLC's 25 MHz counter */
        drm_put64(o, gfx_clock());
        n = 8;
        break;
    case 0x0e: {                                                        /* FW_VERSION: fw_type in p0 */
        uint32_t v = 0, f = 0;
        switch (p0) {
        case 0x04: v = gpu_gi.me_ver; f = gpu_gi.me_feat; break;
        case 0x05: v = gpu_gi.pfp_ver; f = gpu_gi.pfp_feat; break;
        case 0x06: v = gpu_gi.ce_ver; f = gpu_gi.ce_feat; break;
        case 0x07: v = gpu_gi.rlc_ver; f = gpu_gi.rlc_feat; break;
        case 0x08: v = gpu_gi.mec_ver; f = gpu_gi.mec_feat; break;
        case 0x0b: v = g.sdma_fw_ver; break;
        case 0x01: case 0x02: case 0x0e: return -EINVAL;              /* VCE, UVD, VCN: not here */
        default: break;
        }
        drm_put32(o, v); drm_put32(o + 4, f); n = 8;
        break; }
    case 0x0f: case 0x18: case 0x1e: case 0x1f: n = 8; break;          /* bytes moved, evictions, faults, vram lost */
    case 0x10: case 0x17: drm_put64(o, st.vram_used); n = 8; break;         /* VRAM_USAGE, VIS_VRAM_USAGE */
    case 0x11: drm_put64(o, st.gtt_used); n = 8; break;                     /* GTT_USAGE */
    case 0x13: n = 32; break;                                           /* GDS_CONFIG: none */
    case 0x14: drm_put64(o, st.vram_total); drm_put64(o + 8, st.vram_total); drm_put64(o + 16, st.gtt_total); n = 24; break;
    case 0x15: {                                                        /* READ_MMR_REG: offset p0, count p1 */
        if (!p1 || p1 > 64) return -EINVAL;
        for (uint32_t i = 0; i < p1; i++) {
            uint32_t r = p0 + i, v;
            switch (r) {
            case 0x263e: v = gpu_gi.gb_addr_config; break;              /* GB_ADDR_CONFIG */
            case 0x2004: case 0x2002: case 0x2005: case 0x21a0: case 0x2690: case 0x26df: case 0x263d:
                v = rr(r); break;                                       /* GRBM_STATUS(2/_SE0), CP_STAT, RB config */
            case 0x09d8: v = 0; break;                                  /* MC_ARB_RAMCFG (pre-gfx9 only) */
            default: return -EINVAL;
            }
            drm_put32(o + i * 4, v);
        }
        n = p1 * 4;
        break; }
    case 0x16: drm_info_dev(o); n = 448; break;                         /* DEV_INFO */
    case 0x19: {                                                        /* MEMORY */
        uint64_t hv[4] = { st.vram_total, st.vram_total, st.vram_used, st.vram_total * 3 / 4 };
        uint64_t hg[4] = { st.gtt_total, st.gtt_total, st.gtt_used, st.gtt_total * 3 / 4 };
        memcpy(o, hv, 32); memcpy(o + 32, hv, 32); memcpy(o + 64, hg, 32);
        n = 96;
        break; }
    case 0x1C: n = 8; break;                                            /* NUM_HANDLES */
    case 0x22:                                                          /* MAX_IBS per job, per IP type */
        for (int i = 0; i < 16; i++) drm_put32(o + i * 4, i <= 1 ? DRM_MAX_IBS : 0);
        n = 64;
        break;
    case 0x23: n = 16; break;                                           /* GPUVM_FAULT: none seen */
    default: return -EINVAL;                                            /* VBIOS, SENSOR, VIDEO_CAPS, ... */
    }
    if (size < n) n = size;
    return drm_out(mm, ret, o, n);
}

/* ------------------------------------------------------------ CS */
static int drm_cs(struct drm_file *d, struct mm *mm, uint8_t *a)
{
    uint32_t ctx, nchunks;
    uint64_t chunks;
    memcpy(&ctx, a, 4); memcpy(&nchunks, a + 8, 4); memcpy(&chunks, a + 16, 8);
    if (!ctx || ctx > 64 || !d->ctx[ctx - 1]) return -EINVAL;
    if (d->lost[ctx - 1]) return -ECANCELED;            /* gpu_hang.c: a job of it was lost (Mesa then says so and ends the program) */
    int err;
    uint64_t *cp = drm_array(mm, chunks, nchunks, 8, &err);
    if (!cp) return err;
    struct gpu_ib ib[DRM_MAX_IBS];
    int nib = 0, ring = -1, r = 0;
    uint64_t uf = 0;
    struct drm_fence waits[64];
    uint32_t nwait = 0;
    struct { struct drm_syncobj *so; uint64_t point; } sig[32];
    uint32_t nsig = 0, nbos = 0;
    uint8_t *bos = 0;                                   /* the job's buffers: {handle, priority} */
    uint8_t *buf = kmalloc(4096);
    if (!buf) { kmfree(cp); return -ENOMEM; }
    for (uint32_t i = 0; i < nchunks && !r; i++) {
        uint8_t ch[16];
        if ((r = drm_in(mm, ch, cp[i], 16))) break;
        uint32_t id, ldw;
        uint64_t data;
        memcpy(&id, ch, 4); memcpy(&ldw, ch + 4, 4); memcpy(&data, ch + 8, 8);
        uint32_t bytes = ldw * 4;
        if (bytes > 4096) { r = -EINVAL; break; }
        if ((r = drm_in(mm, buf, data, bytes))) break;
        switch (id) {
        case 0x01: {                                    /* IB: _pad, flags, va_start, ib_bytes, ip_type, ip_instance, ring */
            uint32_t fl, ibb, ip, inst, rg;
            uint64_t va;
            memcpy(&fl, buf + 4, 4); memcpy(&va, buf + 8, 8); memcpy(&ibb, buf + 16, 4);
            memcpy(&ip, buf + 20, 4); memcpy(&inst, buf + 24, 4); memcpy(&rg, buf + 28, 4);
            int want = ip == 0 ? GPU_RING_GFX : ip == 1 ? GPU_RING_COMPUTE : -1;
            if (want < 0 || inst || rg || (fl & 1u) || nib == DRM_MAX_IBS || (ring >= 0 && ring != want) || !ibb || (ibb & 3))
                { r = -EINVAL; break; }                 /* one ring per job; no CE IBs (RADV has none on gfx9) */
            ring = want;
            ib[nib].va = va & 0x0000FFFFFFFFFFFFull;
            ib[nib].dw = ibb / 4;
            nib++;
            break; }
        case 0x02: {                                    /* FENCE: the user fence, handle + byte offset */
            uint32_t h, off;
            memcpy(&h, buf, 4); memcpy(&off, buf + 4, 4);
            struct vm_bo *b = drm_bo(d, h);
            if (!b || b->size != 4096 || off > 4096 - 8) { r = -EINVAL; break; }
            if (b->domain == GPU_DOM_VRAM) uf = gpu_vram_mc(b->off) + off;
            else {
                if (!vm_bo_gart(b)) { r = -ENOMEM; break; }
                uf = b->gart + off;
            }
            break; }
        case 0x03: case 0x07: {                         /* DEPENDENCIES: ip_type, ip_instance, ring, ctx_id, handle */
            for (uint32_t k = 0; k + 24 <= bytes && nwait < 64; k += 24) {
                uint32_t ip;
                uint64_t seq;
                memcpy(&ip, buf + k, 4); memcpy(&seq, buf + k + 16, 8);
                waits[nwait].ring = ip == 0 ? GPU_RING_GFX : ip == 1 ? GPU_RING_COMPUTE : -1;
                waits[nwait].seq = seq;
                nwait++;
            }
            break; }
        case 0x04: case 0x08: {                         /* SYNCOBJ_IN (handle) / TIMELINE_WAIT (handle, flags, point) */
            uint32_t step = id == 0x04 ? 4 : 16;
            for (uint32_t k = 0; k + step <= bytes && nwait < 64 && !r; k += step) {
                uint32_t h;
                uint64_t pt = 0;
                memcpy(&h, buf + k, 4);
                if (id == 0x08) memcpy(&pt, buf + k + 8, 8);
                struct drm_syncobj *s = drm_so(d, h);
                if (!s) { r = -EINVAL; break; }
                uint64_t t0 = clock_us();
                while (drm_so_fence(s, pt, &waits[nwait])) {   /* wait for submit, 2 s at most */
                    if (clock_us() - t0 > 2000000) { r = -ETIME; break; }
                    drm_nap(t0);
                }
                if (!r) nwait++;
            }
            break; }
        case 0x05: case 0x09: {                         /* SYNCOBJ_OUT / TIMELINE_SIGNAL */
            uint32_t step = id == 0x05 ? 4 : 16;
            for (uint32_t k = 0; k + step <= bytes && nsig < 32 && !r; k += step) {
                uint32_t h;
                uint64_t pt = 0;
                memcpy(&h, buf + k, 4);
                if (id == 0x09) memcpy(&pt, buf + k + 8, 8);
                struct drm_syncobj *s = drm_so(d, h);
                if (!s) { r = -EINVAL; break; }
                s->refs++;                              /* the waits below sleep: it stays */
                sig[nsig].so = s; sig[nsig].point = pt; nsig++;
            }
            break; }
        case 0x06: {                                    /* BO_HANDLES: operation, list, count, entry size, entries */
            uint32_t cnt, each;
            uint64_t p;
            memcpy(&cnt, buf + 8, 4); memcpy(&each, buf + 12, 4); memcpy(&p, buf + 16, 8);
            if (bytes < 24 || each != 8 || cnt > 65536 || bos) { r = -EINVAL; break; }
            if (!cnt) break;
            if (!(bos = kmalloc((size_t)cnt * 8))) { r = -ENOMEM; break; }
            if ((r = drm_in(mm, bos, p, (size_t)cnt * 8))) break;
            nbos = cnt;
            break; }
        default: r = -EINVAL; break;                    /* CP_GFX_SHADOW (gfx11) */
        }
    }
    kmfree(cp);
    kmfree(buf);
    if (!r && !nib) r = -EINVAL;
    if (!r && !gpu_gfx_ring_on(ring) && !gfx_resetting) r = -ENODEV;
    if (!r && nwait && drm_wait(waits, nwait, 1, (int64_t)clock_ns() + 10000000000ll, 0)) r = -ETIME;
    if (!r && ring == GPU_RING_COMPUTE && vm_last_fill) gpu_gfx_wait(GPU_RING_GFX, vm_last_fill, 2000000);
    int armed = !r;
    if (armed) gl_arm();                                /* gpu_gl.c: gl.state is on the disk before the first job */
    /* a VMID and the ring: both may take a while (a full ring, gpu_hang.c's reset), and nothing may sleep between them */
    uint64_t seq = 0;
    if (!r) {
        uint64_t t0 = clock_us();
        int t = 0;
        for (;; t++) {
            int vmid = gpu_vm_bind(d->vm);
            r = vmid < 0 ? vmid : gpu_gfx_submit_uf(ring, vmid, gpu_vm_pd(d->vm), ib, nib, uf, &seq);
            if (r != -EBUSY || (t >= 10000 && !gfx_resetting)) break;
            task_sleep_ms(1);
        }
        if (t) st_add(&st_sub, clock_us() - t0);
    }
    if (!r) {
        gl_gen++;
        gfx_ts_tally();
        gpu_vm_used(d->vm, ring, seq);
        gfx_jobs[ring][seq & 255].file = d;
        gfx_jobs[ring][seq & 255].ctx = (int)ctx;
        for (uint32_t i = 0; i < nbos; i++) {
            uint32_t h;
            memcpy(&h, bos + i * 8, 4);
            struct vm_bo *b = drm_bo(d, h);
            if (b) b->last[ring] = seq;
        }
        if (!nbos) d->bare[ring] = seq;
        struct drm_fence f = { ring, seq };
        for (uint32_t i = 0; i < nsig; i++) drm_so_add(sig[i].so, sig[i].point, f);
        drm_put64(a, seq);                                  /* out.handle */
    }
    if (armed) gl_job(ring, r ? 0 : seq);
    for (uint32_t i = 0; i < nsig; i++) drm_so_put(sig[i].so);
    kmfree(bos);
    gpu_vm_reap();
    return r;
}

/* gpu_hang.c: the jobs from `from` on (how 1: only that one) will not finish: their contexts are lost */
static void drm_lost(int ring, uint64_t from, uint64_t guilty, int how)
{
    uint64_t end = how == 1 ? from : gfx_r[ring].seq;
    for (uint64_t s = from; s <= end; s++) {
        struct gfx_job *j = &gfx_jobs[ring][s & 255];
        struct drm_file *d = j->file;
        if (j->seq != s || !d || !j->ctx) continue;
        if (!d->lost[j->ctx - 1] || s == guilty) d->lost[j->ctx - 1] = how == 1 ? 1 : s == guilty ? 2 : 3;
        if (s == guilty) gi("hang: the job was pid %d's", d->pid);
    }
}

/* ------------------------------------------------------------ the amdgpu ioctls */
static int drm_amdgpu(struct drm_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    switch (nr) {
    case 0x00: {                                        /* GEM_CREATE: size, alignment, domains, flags -> handle */
        uint64_t size, al, dom, fl;
        memcpy(&size, a, 8); memcpy(&al, a + 8, 8); memcpy(&dom, a + 16, 8); memcpy(&fl, a + 24, 8);
        uint32_t where = (dom & 4) ? GPU_DOM_VRAM : (dom & 2) ? GPU_DOM_GTT : 0;
        if (!where) return -EINVAL;                     /* CPU, GDS, GWS, OA: not given out */
        int err;
        struct vm_bo *b = gpu_bo_new(size, where, (uint32_t)fl, al, &err);
        /* a full VRAM heap means GTT also when only VRAM was asked for (as amdgpu_gem_create_ioctl) */
        if (!b && where == GPU_DOM_VRAM) b = gpu_bo_new(size, GPU_DOM_GTT, (uint32_t)fl, al, &err);
        if (!b) return err;
        uint32_t h = drm_bo_handle(d, b);
        if (!h) { gpu_bo_put(b); return -ENOMEM; }
        /* VM_ALWAYS_VALID buffers are mapped by GEM_VA like the rest */
        drm_mem(d, b, 1);
        memset(a, 0, 32);
        drm_put32(a, h);
        return 0; }
    case 0x01: {                                        /* GEM_MMAP: handle -> the offset to mmap at */
        uint32_t h;
        memcpy(&h, a, 4);
        if (!drm_bo(d, h)) return -ENOENT;
        drm_put64(a, (uint64_t)h << 32);
        return 0; }
    case 0x02: {                                        /* CTX: op, flags, ctx_id, priority */
        uint32_t op, id;
        memcpy(&op, a, 4); memcpy(&id, a + 8, 4);
        memset(a, 0, 16);
        if (op == 1) {
            /* the engine was given up: no new context, or a program that makes one after each loss
             * (Firefox) tries for ever; refused, it goes on with the CPU */
            if (!gpu_gfx_on() && !gfx_resetting) return -ENODEV;
            for (uint32_t i = 0; i < 64; i++) if (!d->ctx[i]) { d->ctx[i] = 1; d->lost[i] = 0; drm_put32(a, i + 1); return 0; }
            return -ENOMEM;
        }
        if (!id || id > 64 || !d->ctx[id - 1]) return -EINVAL;
        if (op == 2) { d->ctx[id - 1] = 0; return 0; }
        if (op == 3 || op == 4) {                       /* QUERY_STATE(2): flags, hangs, reset status */
            int l = d->lost[id - 1];
            if (op == 4) drm_put64(a, l ? 1u | (l != 3 ? 4u : 0) : 0);      /* RESET, GUILTY */
            if (l == 1 || l == 2) drm_put32(a + 8, 1);
            drm_put32(a + 12, l == 3 ? 2 : l ? 1 : 0);                      /* innocent, guilty */
            return 0;
        }
        if (op == 5 || op == 6) return 0;               /* stable pstate */
        return -EINVAL; }
    case 0x03: {                                        /* BO_LIST: create gives a handle, the rest is a no-op */
        uint32_t op;
        memcpy(&op, a, 4);
        memset(a, 0, 24);
        if (op == 0) drm_put32(a, ++d->lists);
        return 0; }
    case 0x04: return drm_cs(d, mm, a);
    case 0x05: return drm_info(d, mm, a);
    case 0x06: {                                        /* GEM_METADATA */
        uint32_t h, op;
        memcpy(&h, a, 4); memcpy(&op, a + 4, 4);
        struct vm_bo *b = drm_bo(d, h);
        if (!b) return -ENOENT;
        if (op == 1) {
            uint64_t fl;
            uint32_t ms;
            memcpy(&fl, a + 8, 8); memcpy(&ms, a + 24, 4);
            if (ms > 256) return -EINVAL;
            memcpy(&b->tiling, a + 16, 8);
            b->meta_size = ms;
            b->meta_flags = (uint32_t)fl;
            memcpy(b->meta, a + 28, 256);
            return 0;
        }
        if (op == 2) {
            drm_put64(a + 8, b->meta_flags); drm_put64(a + 16, b->tiling); drm_put32(a + 24, b->meta_size);
            memcpy(a + 28, b->meta, 256);
            return 0;
        }
        return -EINVAL; }
    case 0x07: {                                        /* GEM_WAIT_IDLE: handle, flags, timeout -> status */
        uint32_t h;
        int64_t to;
        memcpy(&h, a, 4); memcpy(&to, a + 8, 8);
        struct vm_bo *b = drm_bo(d, h);
        if (!b) return -ENOENT;
        struct drm_fence f[3];
        drm_bo_fences(d, b, f);
        int r = drm_wait(f, 3, 1, to, 0);
        memset(a, 0, 16);
        drm_put32(a, r ? 1 : 0);
        return 0; }
    case 0x08: {                                        /* GEM_VA */
        uint32_t h, op, fl;
        uint64_t va, off, size;
        memcpy(&h, a, 4); memcpy(&op, a + 8, 4); memcpy(&fl, a + 12, 4);
        memcpy(&va, a + 16, 8); memcpy(&off, a + 24, 8); memcpy(&size, a + 32, 8);
        struct vm_bo *b = drm_bo(d, h);
        int r;
        switch (op) {
        case 1: if (!b && !(fl & GPU_VA_PRT)) return -ENOENT;
                r = gpu_vm_map(d->vm, va, size, (fl & GPU_VA_PRT) ? 0 : b, off, fl); break;
        case 2: r = gpu_vm_unmap(d->vm, va); break;
        case 3: r = gpu_vm_clear(d->vm, va, size); break;
        case 4: if (!b && !(fl & GPU_VA_PRT)) return -ENOENT;
                r = gpu_vm_clear(d->vm, va, size);
                if (!r) r = gpu_vm_map(d->vm, va, size, (fl & GPU_VA_PRT) ? 0 : b, off, fl);
                break;
        default: return -EINVAL;
        }
        if (r) return r;
        uint32_t so_out;
        uint64_t point;
        memcpy(&point, a + 40, 8); memcpy(&so_out, a + 48, 4);
        if (so_out) {                                   /* the update is done when the call returns */
            struct drm_syncobj *s = drm_so(d, so_out);
            struct drm_fence f = { -1, 0 };
            if (s) drm_so_add(s, point, f);
        }
        return 0; }
    case 0x09: {                                        /* WAIT_CS: handle, timeout, ip_type, ip_instance, ring, ctx */
        uint64_t seq;
        int64_t to;
        uint32_t ip;
        memcpy(&seq, a, 8); memcpy(&to, a + 8, 8); memcpy(&ip, a + 16, 4);
        struct drm_fence f = { ip == 0 ? GPU_RING_GFX : ip == 1 ? GPU_RING_COMPUTE : -1, seq };
        int r = drm_wait(&f, 1, 1, to, 0);
        memset(a, 0, 32);
        drm_put64(a, r ? 1 : 0);
        return 0; }
    case 0x10: {                                        /* GEM_OP: handle, op, value */
        uint32_t h, op;
        uint64_t v;
        memcpy(&h, a, 4); memcpy(&op, a + 4, 4); memcpy(&v, a + 8, 8);
        struct vm_bo *b = drm_bo(d, h);
        if (!b) return -ENOENT;
        if (op == 0) {
            uint64_t ci[4] = { b->size, 4096, b->domain == GPU_DOM_VRAM ? 4u : 2u, b->flags };
            return drm_out(mm, v, ci, 32);
        }
        return op == 1 ? 0 : -EINVAL; }
    case 0x11: {                                        /* GEM_USERPTR: address, size, flags -> handle */
        uint64_t va, size;
        uint32_t fl;
        memcpy(&va, a, 8); memcpy(&size, a + 8, 8); memcpy(&fl, a + 16, 4);
        int err;
        struct vm_bo *b = vm_bo_user(mm, va, size, !(fl & 1), &err);
        if (!b) return err;
        uint32_t h = drm_bo_handle(d, b);
        if (!h) { gpu_bo_put(b); return -ENOMEM; }
        drm_mem(d, b, 1);
        drm_put32(a + 20, h);
        return 0; }
    case 0x12: {                                        /* WAIT_FENCES: fences, count, wait_all, timeout */
        uint64_t fp;
        uint32_t cnt, all;
        int64_t to;
        memcpy(&fp, a, 8); memcpy(&cnt, a + 8, 4); memcpy(&all, a + 12, 4); memcpy(&to, a + 16, 8);
        int err;
        uint8_t *fs = drm_array(mm, fp, cnt, 24, &err);
        if (!fs) return err;
        struct drm_fence *f = kmalloc(cnt * sizeof *f);
        if (!f) { kmfree(fs); return -ENOMEM; }
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t ip;
            memcpy(&ip, fs + i * 24 + 4, 4); memcpy(&f[i].seq, fs + i * 24 + 16, 8);
            f[i].ring = ip == 0 ? GPU_RING_GFX : ip == 1 ? GPU_RING_COMPUTE : -1;
        }
        uint32_t first = 0;
        int r = drm_wait(f, cnt, all != 0, to, &first);
        kmfree(fs); kmfree(f);
        memset(a, 0, 24);
        drm_put32(a, r ? 0 : 1);                        /* 1: signalled (unlike WAIT_CS) */
        drm_put32(a + 4, first);
        return 0; }
    case 0x13: memset(a, 0, 8); return 0;               /* VM: reserve / unreserve a VMID */
    case 0x14: {                                        /* FENCE_TO_HANDLE: fence (24), what -> handle */
        uint32_t ip, what;
        uint64_t seq;
        memcpy(&ip, a + 4, 4); memcpy(&seq, a + 16, 8); memcpy(&what, a + 24, 4);
        struct drm_fence f = { ip == 0 ? GPU_RING_GFX : ip == 1 ? GPU_RING_COMPUTE : -1, seq };
        memset(a, 0, 32);
        if (what == 0 || what == 1) {
            struct drm_syncobj *s = drm_so_new(0);
            if (!s) return -ENOMEM;
            drm_so_add(s, 0, f);
            if (what == 0) {
                uint32_t h = drm_so_handle(d, s);
                if (!h) { drm_so_put(s); return -ENOMEM; }
                drm_put32(a, h);
                return 0;
            }
            struct drm_share *x = kzalloc(sizeof *x);
            if (!x) { drm_so_put(s); return -ENOMEM; }
            x->kind = DRM_SHARE_SYNC; x->so = s;
            int fd = drm_share_fd(x, 0);
            if (fd < 0) return fd;
            drm_put32(a, (uint32_t)fd);
            return 0;
        }
        if (what == 2) {
            struct drm_share *x = kzalloc(sizeof *x);
            if (!x) return -ENOMEM;
            x->kind = DRM_SHARE_FILE; x->f = f; x->f2.ring = -1;
            int fd = drm_share_fd(x, 0);
            if (fd < 0) return fd;
            drm_put32(a, (uint32_t)fd);
            return 0;
        }
        return -EINVAL; }
    case 0x15: return 0;                                /* SCHED: priority overrides, accepted */
    }
    return -EINVAL;                                     /* USERQ*: not here */
}

/* ------------------------------------------------------------ syncobj ioctls */
static int drm_syncobj_ioctl(struct drm_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    int err;
    switch (nr) {
    case 0xBF: {                                        /* CREATE: handle, flags */
        uint32_t fl;
        memcpy(&fl, a + 4, 4);
        struct drm_syncobj *s = drm_so_new(fl & 1);
        if (!s) return -ENOMEM;
        uint32_t h = drm_so_handle(d, s);
        if (!h) { drm_so_put(s); return -ENOMEM; }
        drm_put32(a, h);
        return 0; }
    case 0xC0: {                                        /* DESTROY */
        uint32_t h;
        memcpy(&h, a, 4);
        struct drm_syncobj *s = drm_so(d, h);
        if (!s) return -EINVAL;
        d->so[h - 1] = 0;
        drm_so_put(s);
        return 0; }
    case 0xC1: {                                        /* HANDLE_TO_FD: handle, flags, fd */
        uint32_t h, fl;
        memcpy(&h, a, 4); memcpy(&fl, a + 4, 4);
        struct drm_syncobj *s = drm_so(d, h);
        if (!s) return -EINVAL;
        struct drm_share *x = kzalloc(sizeof *x);
        if (!x) return -ENOMEM;
        if (fl & 1) {                                   /* EXPORT_SYNC_FILE: its fence now */
            x->kind = DRM_SHARE_FILE;
            if (!s->has) { kmfree(x); return -EINVAL; }
            x->f = s->f;
            x->f2.ring = -1;
        } else { x->kind = DRM_SHARE_SYNC; x->so = s; s->refs++; }
        int fd = drm_share_fd(x, 0x80000u);
        if (fd < 0) return fd;
        drm_put32(a + 8, (uint32_t)fd);
        return 0; }
    case 0xC2: {                                        /* FD_TO_HANDLE */
        uint32_t h, fl;
        int32_t fd;
        memcpy(&h, a, 4); memcpy(&fl, a + 4, 4); memcpy(&fd, a + 8, 4);
        struct drm_share *x = drm_share_of(fd);
        if (!x) return -EINVAL;
        if (fl & 1) {                                   /* IMPORT_SYNC_FILE into handle */
            struct drm_syncobj *s = drm_so(d, h);
            if (!s || x->kind != DRM_SHARE_FILE) return -EINVAL;
            if (!drm_fence_done(x->f) && !drm_fence_done(x->f2)) drm_wait(&x->f2, 1, 1, (int64_t)clock_ns() + 2000000000ll, 0);
            return drm_so_add(s, 0, drm_fence_done(x->f) ? x->f2 : x->f);   /* (a syncobj holds one fence) */
        }
        if (x->kind != DRM_SHARE_SYNC) return -EINVAL;
        x->so->refs++;
        h = drm_so_handle(d, x->so);
        if (!h) { drm_so_put(x->so); return -ENOMEM; }
        drm_put32(a, h);
        return 0; }
    case 0xC3: case 0xCA: {                             /* WAIT / TIMELINE_WAIT */
        uint64_t hp, pp = 0;
        int64_t to;
        uint32_t cnt, fl;
        int tl = nr == 0xCA;
        memcpy(&hp, a, 8);
        if (tl) { memcpy(&pp, a + 8, 8); memcpy(&to, a + 16, 8); memcpy(&cnt, a + 24, 4); memcpy(&fl, a + 28, 4); }
        else { memcpy(&to, a + 8, 8); memcpy(&cnt, a + 16, 4); memcpy(&fl, a + 20, 4); }
        uint32_t *hs = drm_array(mm, hp, cnt, 4, &err);
        if (!hs) return err;
        uint64_t *pts = tl ? drm_array(mm, pp, cnt, 8, &err) : 0;
        if (tl && !pts) { kmfree(hs); return err; }
        struct drm_fence *f = kmalloc(cnt * sizeof *f);
        int r = f ? 0 : -ENOMEM;
        uint32_t first = 0;
        uint64_t t0 = clock_us();
        int napped = 0;
        for (;;) {                                      /* every fence there (WAIT_FOR_SUBMIT waits for that) */
            uint32_t missing = 0;
            for (uint32_t i = 0; i < cnt && !r; i++) {
                struct drm_syncobj *s = drm_so(d, hs[i]);
                if (!s) { r = -EINVAL; break; }
                uint64_t p = tl ? pts[i] : 0;
                if ((fl & 4) && p && drm_so_last(s) >= p) { f[i].ring = -1; continue; }   /* WAIT_AVAILABLE */
                if (drm_so_fence(s, p, &f[i])) { missing++; f[i].ring = 0; f[i].seq = ~0ull; }
            }
            if (r || !missing) break;
            if (!(fl & 2)) { r = -EINVAL; break; }
            if (!(fl & 1) && missing < cnt) {
                int any = 0;
                for (uint32_t i = 0; i < cnt; i++) if (f[i].seq != ~0ull && drm_fence_done(f[i])) any = 1;
                if (any) break;
            }
            if (drm_expired(to)) { r = -ETIME; break; }
            napped = 1;
            drm_nap(t0);
        }
        if (napped) st_add(&st_sub, clock_us() - t0);
        if (!r) r = drm_wait(f, cnt, fl & 1, to, &first);
        kmfree(hs); kmfree(pts); kmfree(f);
        if (!r) drm_put32(a + (tl ? 32 : 24), first);
        return r; }
    case 0xC4: case 0xC5: {                             /* RESET / SIGNAL: handles, count */
        uint64_t hp;
        uint32_t cnt;
        memcpy(&hp, a, 8); memcpy(&cnt, a + 8, 4);
        uint32_t *hs = drm_array(mm, hp, cnt, 4, &err);
        if (!hs) return err;
        int r = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            struct drm_syncobj *s = drm_so(d, hs[i]);
            if (!s) { r = -EINVAL; break; }
            if (nr == 0xC4) s->has = 0;
            else { s->has = 1; s->f.ring = -1; s->f.seq = 0; }
        }
        kmfree(hs);
        return r; }
    case 0xCB: case 0xCD: {                             /* QUERY / TIMELINE_SIGNAL: handles, points, count, flags */
        uint64_t hp, pp;
        uint32_t cnt, fl;
        memcpy(&hp, a, 8); memcpy(&pp, a + 8, 8); memcpy(&cnt, a + 16, 4); memcpy(&fl, a + 20, 4);
        uint32_t *hs = drm_array(mm, hp, cnt, 4, &err);
        if (!hs) return err;
        uint64_t *pts = drm_array(mm, pp, cnt, 8, &err);
        if (!pts) { kmfree(hs); return err; }
        int r = 0;
        for (uint32_t i = 0; i < cnt && !r; i++) {
            struct drm_syncobj *s = drm_so(d, hs[i]);
            if (!s) { r = -EINVAL; break; }
            if (nr == 0xCB) pts[i] = (fl & 1) ? drm_so_last(s) : drm_so_value(s);
            else {
                struct drm_fence f = { -1, 0 };
                r = drm_so_add(s, pts[i], f);
            }
        }
        if (!r && nr == 0xCB) r = drm_out(mm, pp, pts, cnt * 8);
        kmfree(hs); kmfree(pts);
        return r; }
    case 0xCC: {                                        /* TRANSFER: src, dst, src_point, dst_point, flags */
        uint32_t sh, dh;
        uint64_t sp, dp;
        memcpy(&sh, a, 4); memcpy(&dh, a + 4, 4); memcpy(&sp, a + 8, 8); memcpy(&dp, a + 16, 8);
        struct drm_syncobj *s = drm_so(d, sh), *t = drm_so(d, dh);
        if (!s || !t) return -EINVAL;
        struct drm_fence f;
        if (drm_so_fence(s, sp, &f)) return -EINVAL;
        return drm_so_add(t, dp, f); }
    }
    return -EINVAL;
}

/* ------------------------------------------------------------ the dispatcher */
static const char *drm_name(uint32_t nr)
{
    switch (nr) {
    case 0x00: return "VERSION"; case 0x05: return "GET_CLIENT"; case 0x09: return "GEM_CLOSE";
    case 0x0c: return "GET_CAP"; case 0x0d: return "SET_CLIENT_CAP"; case 0x2d: return "PRIME_HANDLE_TO_FD";
    case 0x2e: return "PRIME_FD_TO_HANDLE"; case 0xBF: return "SYNCOBJ_CREATE"; case 0xC0: return "SYNCOBJ_DESTROY";
    case 0xC1: return "SYNCOBJ_HANDLE_TO_FD"; case 0xC2: return "SYNCOBJ_FD_TO_HANDLE"; case 0xC3: return "SYNCOBJ_WAIT";
    case 0xC4: return "SYNCOBJ_RESET"; case 0xC5: return "SYNCOBJ_SIGNAL"; case 0xCA: return "SYNCOBJ_TIMELINE_WAIT";
    case 0xCB: return "SYNCOBJ_QUERY"; case 0xCC: return "SYNCOBJ_TRANSFER"; case 0xCD: return "SYNCOBJ_TIMELINE_SIGNAL";
    case DRM_CMD + 0x00: return "AMDGPU_GEM_CREATE"; case DRM_CMD + 0x01: return "AMDGPU_GEM_MMAP";
    case DRM_CMD + 0x02: return "AMDGPU_CTX"; case DRM_CMD + 0x03: return "AMDGPU_BO_LIST"; case DRM_CMD + 0x04: return "AMDGPU_CS";
    case DRM_CMD + 0x05: return "AMDGPU_INFO"; case DRM_CMD + 0x06: return "AMDGPU_GEM_METADATA";
    case DRM_CMD + 0x07: return "AMDGPU_GEM_WAIT_IDLE"; case DRM_CMD + 0x08: return "AMDGPU_GEM_VA";
    case DRM_CMD + 0x09: return "AMDGPU_WAIT_CS"; case DRM_CMD + 0x10: return "AMDGPU_GEM_OP";
    case DRM_CMD + 0x11: return "AMDGPU_GEM_USERPTR"; case DRM_CMD + 0x12: return "AMDGPU_WAIT_FENCES";
    case DRM_CMD + 0x13: return "AMDGPU_VM"; case DRM_CMD + 0x14: return "AMDGPU_FENCE_TO_HANDLE";
    case DRM_CMD + 0x15: return "AMDGPU_SCHED"; case 0x60: return "DEVIOS_SHOW";
    }
    return "?";
}

static int drm_core(struct drm_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    switch (nr) {
    case 0x00: {                                        /* VERSION */
        static const char name[] = "amdgpu", date[] = "20150101", desc[] = "AMD GPU (DeviOS)";
        const char *s[3] = { name, date, desc };
        uint32_t ver[3] = { 3, 64, 0 };
        memcpy(a, ver, 12);
        for (int i = 0; i < 3; i++) {
            uint64_t len, ptr, n = strlen(s[i]);
            memcpy(&len, a + 16 + i * 16, 8); memcpy(&ptr, a + 24 + i * 16, 8);
            if (ptr && len) { int r = drm_out(mm, ptr, s[i], len < n ? len : n); if (r) return r; }
            memcpy(a + 16 + i * 16, &n, 8);
        }
        return 0; }
    case 0x01: memset(a, 0, 16); return 0;              /* GET_UNIQUE: none */
    case 0x02: drm_put32(a, 1); return 0;                   /* GET_MAGIC */
    case 0x05: {                                        /* GET_CLIENT */
        int32_t idx;
        memcpy(&idx, a, 4);
        if (idx) return -EINVAL;
        memset(a + 4, 0, 36);
        drm_put32(a + 4, 1);                                /* authenticated */
        drm_put64(a + 8, (uint64_t)d->pid);
        return 0; }
    case 0x07: return 0;                                /* SET_VERSION */
    case 0x09: {                                        /* GEM_CLOSE */
        uint32_t h;
        memcpy(&h, a, 4);
        struct vm_bo *b = drm_bo(d, h);
        if (!b) return -EINVAL;
        d->bo[h - 1] = 0;
        drm_mem(d, b, 0);
        gpu_bo_put(b);
        return 0; }
    case 0x0c: {                                        /* GET_CAP */
        uint64_t c, v = 0;
        memcpy(&c, a, 8);
        switch (c) {
        case 0x5: v = 3; break;                         /* PRIME: import | export */
        case 0x6: v = 1; break;                         /* TIMESTAMP_MONOTONIC */
        case 0x13: case 0x14: v = 1; break;             /* SYNCOBJ, SYNCOBJ_TIMELINE */
        case 0x10: v = 1; break;                        /* ADDFB2_MODIFIERS: radeonsi makes no buffer with modifiers without it */
        case 0x1: case 0x2: case 0x3: case 0x4: case 0x8: case 0x9: case 0x11: v = 0; break;
        default: return -EINVAL;
        }
        drm_put64(a + 8, v);
        return 0; }
    case 0x0d: return 0;                                /* SET_CLIENT_CAP */
    case 0x11: return 0;                                /* AUTH_MAGIC */
    case 0x2d: {                                        /* PRIME_HANDLE_TO_FD: handle, flags -> fd */
        uint32_t h, fl;
        memcpy(&h, a, 4); memcpy(&fl, a + 4, 4);
        struct vm_bo *b = drm_bo(d, h);
        if (!b) return -ENOENT;
        struct drm_share *x = kzalloc(sizeof *x);
        if (!x) return -ENOMEM;
        gpu_bo_ref(b);                                  /* the export's; drm_export sleeps, and the handle may go meanwhile */
        uint32_t dom = b->domain;
        drm_export(d, b);
        if (b->domain != dom && drm_bo(d, h) == b) { drm_mem(d, b, 1); d->mem[dom] -= b->size < d->mem[dom] ? b->size : d->mem[dom]; }
        x->kind = DRM_SHARE_BO; x->bo = b;
        b->exported = 1;
        int fd = drm_share_fd(x, fl);
        if (fd < 0) return fd;
        drm_put32(a + 8, (uint32_t)fd);
        return 0; }
    case 0x2e: {                                        /* PRIME_FD_TO_HANDLE: fd -> handle (the same buffer, one handle) */
        int32_t fd;
        memcpy(&fd, a + 8, 4);
        struct drm_share *x = drm_share_of(fd);
        if (!x || x->kind != DRM_SHARE_BO) return -EINVAL;
        for (uint32_t i = 0; i < d->nbo; i++) if (d->bo[i] == x->bo) { drm_put32(a, i + 1); return 0; }
        gpu_bo_ref(x->bo);
        uint32_t h = drm_bo_handle(d, x->bo);
        if (!h) { gpu_bo_put(x->bo); return -ENOMEM; }
        drm_mem(d, x->bo, 1);
        drm_put32(a, h);
        return 0; }
    }
    if (nr >= 0xBF && nr <= 0xCD) return drm_syncobj_ioctl(d, mm, nr, a);
    return -EINVAL;
}

static int drm_ioctl(struct drm_file *d, const struct vfs_linux_ioctl *li)
{
    uint32_t req = li->req, nr = DRM_IOC_NR(req), sz = DRM_IOC_SIZE(req), dir = DRM_IOC_DIR(req);
    if (DRM_IOC_TYPE(req) != 'd') return -ENOTTY;
    uint8_t a[512] __attribute__((aligned(8)));
    memset(a, 0, sizeof a);
    if (sz > sizeof a) return -EINVAL;
    int r = (dir & 1) ? drm_in(li->mm, a, li->arg, sz) : 0;
    uint64_t in[4];
    memcpy(in, a, sizeof in);
    if (!r) {
        if (nr == 0x60) r = drm_show(d, a);
        else if (nr >= DRM_CMD && nr < 0xA0) r = drm_amdgpu(d, li->mm, nr - DRM_CMD, a);
        else r = drm_core(d, li->mm, nr, a);
    }
    if (!r && (dir & 2)) r = drm_out(li->mm, li->arg, a, sz);
    drm_calls++;
    if (r) drm_errors++;
    static int lim;                             /* gpu.drmlog=N: the first N calls of each kind, with their numbers */
    if (!lim) lim = gpu_flag("drmlog", 3);
    if (d->logged[nr] < (uint32_t)lim || (r && r != -ETIME && d->logged[nr] < 20)) {
        d->logged[nr]++;
        gi("drm: pid %d %s %s: %d%s", d->pid, d->render ? "renderD128" : "card0", drm_name(nr), r,
           d->logged[nr] == (uint32_t)lim ? " (no more lines for this one)" : "");
        if (lim > 3) gi("drm:   in %llx %llx %llx %llx, out %llx", (unsigned long long)in[0], (unsigned long long)in[1],
                        (unsigned long long)in[2], (unsigned long long)in[3], (unsigned long long)*(uint64_t *)(void *)a);
    }
    return r;
}

/* ------------------------------------------------------------ the device nodes */
static void *drm_open(void *ctx, int flags, int *err)
{
    (void)flags;
    if (!drm_on) { *err = -ENODEV; return 0; }
    struct proc *me = proc_cur();
    const char *nm = me ? proc_name(me) : "";
    if (gl_denied(nm)) {                        /* gl.conf: this one stays on the CPU */
        static int told;
        if (told++ < 20) gi("drm: %s stays on the CPU (%s)", nm, GL_CONF);
        *err = -EACCES;
        return 0;
    }
    if ((*err = gpu_gl_open())) return 0;       /* the engine starts with the first program */
    struct drm_file *d = kzalloc(sizeof *d);
    if (!d) { *err = -ENOMEM; return 0; }
    d->render = ctx != 0;
    d->pid = p_getpid();
    d->vm = gpu_vm_new(err);
    if (!d->vm) { kmfree(d); return 0; }
    gi("drm: pid %d (%s) opened %s (its own GPU VM)", d->pid, nm, d->render ? "/dev/dri/renderD128" : "/dev/dri/card0");
    mod_get(gpu_self);
    drm_files++;
    return d;
}

static void drm_close(void *ctx)
{
    struct drm_file *d = ctx;
    for (uint32_t i = 0; i < d->nbo; i++) if (d->bo[i]) gpu_bo_put(d->bo[i]);
    for (uint32_t i = 0; i < d->nso; i++) if (d->so[i]) drm_so_put(d->so[i]);
    for (int r = 0; r < GPU_NRINGS; r++) for (int i = 0; i < 256; i++) if (gfx_jobs[r][i].file == d) gfx_jobs[r][i].file = 0;
    gpu_vm_destroy(d->vm);
    kmfree(d->bo);
    kmfree(d->so);
    gi("drm: pid %d closed its DRM file (at most %llu MiB of VRAM and %llu MiB of system RAM; %u ioctls so far, %u refused)",
       d->pid, (unsigned long long)(d->peak[GPU_DOM_VRAM] >> 20), (unsigned long long)(d->peak[GPU_DOM_GTT] >> 20), drm_calls, drm_errors);
    kmfree(d);
    gpu_vm_reap();
    if (!--drm_files) gl_closed = 1;
    mod_put(gpu_self);
}

static int drm_dev_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct drm_file *d = ctx;
    if (req == VFS_IOC_LINUX) return drm_ioctl(d, arg);
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        struct vm_bo *b = drm_bo(d, (uint32_t)(m->off >> 32));
        if (!b) { m->err = -EINVAL; return 0; }
        return drm_bo_mmap(b, m, m->off & 0xFFFFFFFFull);
    }
    return -ENOTTY;
}

static const struct vfs_node_ops drm_dev_ops = {
    .ioctl = drm_dev_ioctl, .close = drm_close, .open_priv = drm_open,
};

/* ------------------------------------------------------------ sysfs for libdrm */
static char drm_sys[6][192];                    /* (96 cut the uevent's PCI_SLOT_NAME off: libdrm found no device) */
static ssize_t drm_sys_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    const char *s = ctx;
    size_t l = strlen(s);
    if (off >= l) return 0;
    if (n > l - off) n = l - (size_t)off;
    memcpy(buf, s + off, n);
    return (ssize_t)n;
}
static uint64_t drm_sys_size(void *ctx) { return strlen((const char *)ctx); }
static const struct vfs_node_ops drm_sys_ops = { .read = drm_sys_read, .size = drm_sys_size };

static ssize_t drm_cfg_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    if (off >= 256) return 0;
    if (n > 256 - off) n = 256 - (size_t)off;
    for (size_t i = 0; i < n; i++) {
        uint32_t o = (uint32_t)(off + i);
        ((uint8_t *)buf)[i] = (uint8_t)(pci_read32(g.pd, (uint16_t)(o & ~3u)) >> ((o & 3) * 8));
    }
    return (ssize_t)n;
}
static uint64_t drm_cfg_size(void *ctx) { (void)ctx; return 256; }
static const struct vfs_node_ops drm_cfg_ops = { .read = drm_cfg_read, .size = drm_cfg_size };

/* what libdrm looks at to know the device's bus (a link ending in "pci") and that it is a DRM device */
static ssize_t drm_link_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    static const char to[] = "/sys/bus/pci";
    size_t l = sizeof to - 1 < n ? sizeof to - 1 : n;
    memcpy(buf, to, l);
    return (ssize_t)l;
}
static const struct vfs_node_ops drm_link_ops = { .read = drm_link_read };

static void drm_sysfs(void)
{
    const struct pci_dev *pd = g.pd;
    ksnprintf(drm_sys[0], sizeof drm_sys[0], "DRIVER=amdgpu\nPCI_CLASS=%X%02X%02X\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\n"
              "PCI_SLOT_NAME=0000:%02x:%02x.%x\n", pd->class_code, pd->subclass, pd->prog_if, pd->vendor, pd->device,
              pd->subsys_vendor, pd->subsys_id, pd->bus, pd->dev, pd->fn);
    ksnprintf(drm_sys[1], 96, "0x%04x\n", pd->vendor);
    ksnprintf(drm_sys[2], 96, "0x%04x\n", pd->device);
    ksnprintf(drm_sys[3], 96, "0x%04x\n", pd->subsys_vendor);
    ksnprintf(drm_sys[4], 96, "0x%04x\n", pd->subsys_id);
    ksnprintf(drm_sys[5], 96, "0x%02x\n", pd->revision);
    static const char *const names[6] = { "uevent", "vendor", "device", "subsystem_vendor", "subsystem_device", "revision" };
    static const char *const nodes[2] = { "226:0", "226:128" };
    for (int n = 0; n < 2; n++) {
        char p[96];
        for (int i = 0; i < 6; i++) {
            ksnprintf(p, sizeof p, "/sys/dev/char/%s/device/%s", nodes[n], names[i]);
            vfs_synth_node_mod(p, S_IFREG | 0444, 0, &drm_sys_ops, drm_sys[i], gpu_self);
        }
        ksnprintf(p, sizeof p, "/sys/dev/char/%s/device/config", nodes[n]);
        vfs_synth_node_mod(p, S_IFREG | 0444, 0, &drm_cfg_ops, 0, gpu_self);
        ksnprintf(p, sizeof p, "/sys/dev/char/%s/device/subsystem", nodes[n]);
        vfs_synth_node_mod(p, S_IFLNK | 0777, 0, &drm_link_ops, 0, gpu_self);
        ksnprintf(p, sizeof p, "/sys/dev/char/%s/device/drm/%s/dev", nodes[n], n ? "renderD128" : "card0");
        vfs_synth_node_mod(p, S_IFREG | 0444, 0, &drm_sys_ops, n ? "226:128\n" : "226:0\n", gpu_self);
    }
}

int gpu_drm_start(void)
{
    if (drm_on) return 0;
    if (!gpu_gfx_on() && !gpu_gl_offer()) { gi("drm: no ring is running: /dev/dri stays absent"); return -1; }
    if (gpu_gfx_on() && gpu_vm_init()) return -1;
    gpu_hang_start();
    static int render = 1;
    if (vfs_synth_node_mod("/dev/dri/card0", S_IFCHR | 0666, (DRM_MAJOR << 8) | 0, &drm_dev_ops, 0, gpu_self) ||
        vfs_synth_node_mod("/dev/dri/renderD128", S_IFCHR | 0666, (DRM_MAJOR << 8) | 128, &drm_dev_ops, &render, gpu_self) ||
        (!drm_share_on && vfs_synth_node_mod("/dev/dri/.share", S_IFCHR | 0666, 0, &drm_share_ops, 0, gpu_self))) {
        gi("drm: the device nodes could not be made");
        return -1;
    }
    drm_sysfs();
    drm_on = drm_share_on = 1;
    if (!gpu_gfx_on()) gi("drm: /dev/dri/card0 and /dev/dri/renderD128 up: the graphics engine starts when a program opens one");
    else gi("drm: /dev/dri/card0 and /dev/dri/renderD128 up: amdgpu 3.64 (gfx ring %s, compute ring %s)",
       gpu_gfx_ring_on(GPU_RING_GFX) ? "on" : "off", gpu_gfx_ring_on(GPU_RING_COMPUTE) ? "on" : "off");
    return 0;
}

/* no new program gets the Radeon; those that have it open keep their files */
static void drm_nodes_off(void)
{
    if (!drm_on) return;
    static const char *const names[8] = { "uevent", "vendor", "device", "subsystem_vendor", "subsystem_device",
                                          "revision", "config", "subsystem" };
    static const char *const nodes[2] = { "226:0", "226:128" };
    char p[96];
    for (int n = 0; n < 2; n++) {
        for (int i = 0; i < 8; i++) {
            ksnprintf(p, sizeof p, "/sys/dev/char/%s/device/%s", nodes[n], names[i]);
            vfs_synth_remove(p);
        }
        ksnprintf(p, sizeof p, "/sys/dev/char/%s/device/drm/%s/dev", nodes[n], n ? "renderD128" : "card0");
        vfs_synth_remove(p);
    }
    vfs_synth_remove("/dev/dri/card0");
    vfs_synth_remove("/dev/dri/renderD128");
    drm_on = 0;
    gi("drm: /dev/dri removed (%u ioctls, %u refused)", drm_calls, drm_errors);
}

/* the module is going (no DRM file is open: each holds the module) */
void gpu_drm_stop(void)
{
    drm_nodes_off();
    if (gl_marked) { gl_marked = 0; gl_state("ok\n"); }          /* the next instance does not know of this start */
    if (drm_share_on) vfs_synth_remove("/dev/dri/.share");
    drm_share_on = 0;
}
