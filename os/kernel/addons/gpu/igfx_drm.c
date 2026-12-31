/* igfx_drm.c -- intel-drm: Linux's i915 DRM interface on DeviOS, for Mesa's iris (OpenGL) and anv
 * (Vulkan) from Alpine, the way gpu_drm.c gives radeonsi and RADV the amdgpu interface on the test laptop's Radeon.
 * Part of intelgfx.c's unit (igfx_rcs.c runs the render engine).
 *
 * gpu-unified (kernel/gpudri.h, gpudri.c): the card registers as one of the system's (/proc/gpu/N, "intel" in
 * /etc/devios/gl.conf); gpudri.c makes /dev/dri/cardM and renderD(128+M) and the /sys files (DRIVER=i915, so Mesa's
 * loader picks iris).  Every open is a DRM file with its own PPGTT
 * (gen8 4-level page tables, 48-bit), GEM handles, contexts, VMs and syncobjs.  Programs use the Linux ABI's
 * ioctl() (VFS_IOC_LINUX) and mmap() (VFS_IOC_MMAP: the offset I915_GEM_MMAP_OFFSET gave, handle << 32).
 *   - GEM: CREATE, CREATE_EXT (system memory only), CLOSE, MMAP_OFFSET (WB, WC, GTT=WC, UC=WC), SET/GET_TILING
 *     (kept, never applied: no fences, no swizzling), SET/GET_CACHING, SET_DOMAIN, SW_FINISH, BUSY, WAIT,
 *     MADVISE, PREAD, PWRITE, USERPTR, GET_APERTURE;
 *   - GETPARAM and QUERY (topology from the fuses, the render engine, system memory) as Linux 6.x answers
 *     for a Coffee Lake GT2; REG_READ of the render engine's TIMESTAMP;
 *   - contexts (CREATE_EXT with SETPARAM: ENGINES, VM, RECOVERABLE, PRIORITY ...), VM_CREATE/DESTROY,
 *     GET_RESET_STATS;
 *   - EXECBUFFER2(_WR) on the render engine: soft-pinned objects (iris and anv pin everything), else an
 *     address of ours, relocations, BATCH_FIRST, HANDLE_LUT, fence arrays, timeline fences, FENCE_IN/OUT;
 *   - syncobjs (binary and timeline), sync_files, PRIME: dma-buf fds that dv-compositor maps and polls.
 * One engine, one job at a time on it (igfx_rcs.c): a fence is the job's number, 0 = signalled.
 *
 * Coherency: the engine's reads see the CPU's caches (the blitter's snoop check on these machines); whether
 * the CPU's caches see what the engine writes through the PPGTT is measured at the engine's start
 * (igd_check, "drm: coherency"): when not, buffers the CPU has mapped are written back before a job and
 * dropped from the CPU's caches when a job that wrote them is seen done.
 *
 * The switch (gl.conf's driver =): software: no nodes.  auto: while this driver is new, only with intel.drm=1
 * (kernel or /etc/devios/cmdline) or /etc/devios/intel-drm.on, and not after a start that went wrong.  gpu: the
 * same, also after a start that went wrong.  intel: always.  /etc/devios/intel-drm.try is written before the engine's
 * first start and removed when its first jobs are done: still there at a start, that start went wrong
 * (like the Radeon's gl.state); "asked" (the owner set gl.conf just now) forgets it.
 *
 * Borrowed: the uapi numbers and struct layouts of Linux's include/uapi/drm/i915_drm.h and drm.h (MIT), as
 * Mesa 26.3 uses them; the topology layout from i915_query.c.  The code is our own. */
#include "uproc.h"
#include "proc.h"
#include "r3apps.h"
#include "igfx_nullstate.h"   /* gen9's null render state, from Linux's i915 (MIT) */

#define IGD_SHARE_GET    0x49534852u            /* "ISHR": the share node's object (kernel only) */
#define IOC_NR(r)        ((r) & 0xFFu)
#define IOC_TYPE(r)      (((r) >> 8) & 0xFFu)
#define IOC_SIZE(r)      (((r) >> 16) & 0x3FFFu)
#define IOC_DIR(r)       ((r) >> 30)
#define DRM_CMD          0x40
#define IGD_ON_FILE      "/etc/devios/intel-drm.on"
#define IGD_TRY_FILE     "/etc/devios/intel-drm.try"
#define VA_MASK          0x0000FFFFFFFFFFFFull

/* i915 ioctl numbers (DRM_COMMAND_BASE + n) */
enum {
    I915_GETPARAM = 0x06, I915_SETPARAM = 0x07, I915_GEM_BUSY = 0x17, I915_GEM_THROTTLE = 0x18, I915_GEM_CREATE = 0x1b,
    I915_GEM_PREAD = 0x1c, I915_GEM_PWRITE = 0x1d, I915_GEM_MMAP = 0x1e, I915_GEM_SET_DOMAIN = 0x1f, I915_GEM_SW_FINISH = 0x20,
    I915_GEM_SET_TILING = 0x21, I915_GEM_GET_TILING = 0x22, I915_GEM_GET_APERTURE = 0x23, I915_GEM_MMAP_OFFSET = 0x24,
    I915_GEM_MADVISE = 0x26, I915_GEM_EXECBUFFER2 = 0x29, I915_GEM_WAIT = 0x2c, I915_GEM_CONTEXT_CREATE = 0x2d,
    I915_GEM_CONTEXT_DESTROY = 0x2e, I915_GEM_SET_CACHING = 0x2f, I915_GEM_GET_CACHING = 0x30, I915_REG_READ = 0x31,
    I915_GET_RESET_STATS = 0x32, I915_GEM_USERPTR = 0x33, I915_GEM_CONTEXT_GETPARAM = 0x34, I915_GEM_CONTEXT_SETPARAM = 0x35,
    I915_PERF_OPEN = 0x36, I915_QUERY = 0x39, I915_GEM_VM_CREATE = 0x3a, I915_GEM_VM_DESTROY = 0x3b, I915_GEM_CREATE_EXT = 0x3c,
};

/* ------------------------------------------------------------ objects */
struct igd_bo {
    int refs;
    uint64_t size;
    uint64_t *pages;                    /* physical address of each page */
    uint32_t tiling, stride, caching;
    uint64_t last;                      /* the newest job that lists it */
    uint64_t wlast;                     /* the newest job that may write it */
    int mapped, user, exported, cpu_dirty;
};
struct igd_bind { struct igd_bo *bo; uint64_t va, size; };
struct igd_vm {
    int refs;
    uint64_t pml4;
    uint64_t *tables;                   /* every page-table page, for the free */
    uint32_t ntables, ctables;
    struct igd_bind *bind;
    uint32_t nbind, cbind;
    uint64_t next_va;                   /* objects that are not pinned get addresses from here */
};
#define IGD_SLOTS 64
struct igd_ctx {
    struct igd_vm *vm;
    struct rcs_ctx *hw[IGD_SLOTS];      /* one engine context (image) for each entry of its engine map, made at its first
                                         * job (i915: an intel_context each); the default map's RENDER and DEFAULT share [0] */
    uint32_t nengines;                  /* 0: the default engine map (I915_EXEC_RENDER and DEFAULT) */
    uint8_t engine_ok[64];              /* the map's entries: 1 the render engine, 0 an invalid slot */
    int recoverable, prio, banned;
    uint32_t guilty;                    /* its jobs that hung the engine */
};
struct igd_point { uint64_t point, seq; };
struct igd_so {
    int refs, has;
    uint64_t seq;
    struct igd_point *pts;
    uint32_t npts, cpts;
    uint64_t done_point;
};
#define SH_BO   1
#define SH_SYNC 2
#define SH_FILE 3
struct igd_share { int kind; struct igd_bo *bo; struct igd_so *so; uint64_t seq; };
#define IGD_NCTX 64
#define IGD_NVM  16
struct igd_file {
    int render, pid;
    struct igd_bo **bo;
    uint32_t nbo;
    struct igd_so **so;
    uint32_t nso;
    struct igd_ctx *ctx[IGD_NCTX];      /* id 0: the default context */
    struct igd_vm *vm[IGD_NVM];         /* id 1: the file's own VM (id 0 is never used) */
    uint64_t mem, peak;
    uint32_t logged[256];
    uint32_t jobs;
};

static int igd_on, igd_share_on, igd_files, igd_engine_up, igd_try_marked, igd_failed, igd_registered;
static char igd_share_path[24];         /* /dev/dri/.share, .share1 ...: the first free (gpudri.h) */
static struct dri_card igd_card;
static int igd_coherent = -1;           /* -1 not measured, 0 the CPU must flush, 1 the engine's writes reach its caches */
static struct igd_share *igd_pending;
static uint32_t igd_calls, igd_errors;
static uint32_t igd_slice_mask = 1, igd_ss_mask[3] = { 7, 0, 0 }, igd_eu_mask[3] = { 0xFFFFFF, 0, 0 };   /* CFL GT2 */
static uint64_t igd_first_job_us;

/* the jobs whose written, CPU-mapped buffers the CPU must drop from its caches when they are done */
#define IGD_JOBS 64
struct igd_job { uint64_t seq; struct igd_bo **bo; uint32_t n; };
static struct igd_job igd_jobs[IGD_JOBS];
static uint32_t igd_job_head;

static void igd_flush(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64) __asm__ volatile ("clflush (%0)" : : "r"(a) : "memory");
}
static void igd_flush_bo(struct igd_bo *b)
{
    for (uint64_t i = 0; i < b->size >> 12; i++) igd_flush((const void *)(uintptr_t)b->pages[i], 4096);
    __asm__ volatile ("mfence" ::: "memory");
}

/* ------------------------------------------------------------ the engine side (igfx_rcs.c, or the PC test's) */
static int igd_done(uint64_t seq) { return rcs_seq_done(seq); }

static void igd_bo_put(struct igd_bo *b);
/* jobs that are done: their written buffers leave the CPU's caches (when the engine's writes do not reach them) */
static void igd_retire(void)
{
    for (uint32_t i = 0; i < IGD_JOBS; i++) {
        struct igd_job *j = &igd_jobs[i];
        if (!j->n || !igd_done(j->seq)) continue;
        for (uint32_t k = 0; k < j->n; k++) { igd_flush_bo(j->bo[k]); igd_bo_put(j->bo[k]); }
        kmfree(j->bo);
        j->bo = 0;
        j->n = 0;
    }
}

/* wait for job seq until deadline_ns (absolute clock_ns; 0 = only look): 0, -ETIME, -EIO (lost to a hang) */
static int igd_wait_seq(uint64_t seq, uint64_t deadline_ns)
{
    if (igd_done(seq)) { igd_retire(); return 0; }
    if (!deadline_ns) return -ETIME;
    int r = rcs_wait(seq, deadline_ns / 1000);
    igd_retire();
    if (r == -EIO) return 0;                            /* the job is gone; Mesa learns of it from GET_RESET_STATS */
    return r;
}

/* ------------------------------------------------------------ buffers */
static struct igd_bo *igd_bo_new(uint64_t size, int *err)
{
    *err = -EINVAL;
    if (!size || size > (4ull << 30)) return 0;
    size = (size + 4095) & ~4095ull;
    uint64_t n = size >> 12;
    *err = -ENOMEM;
    if (n > pm_limit_pages() / 2) return 0;
    struct igd_bo *b = kzalloc(sizeof *b);
    if (!b) return 0;
    b->pages = kmalloc((size_t)n * 8);
    if (!b->pages) { kmfree(b); return 0; }
    b->refs = 1;
    b->size = size;
    b->caching = 1;                                     /* I915_CACHING_CACHED (LLC) */
    for (uint64_t i = 0; i < n; ) {
        uint64_t run = n - i >= 512 ? pm_alloc_contig(512) : 0;
        if (run) { for (int k = 0; k < 512; k++) b->pages[i++] = run + ((uint64_t)k << 12); continue; }
        uint64_t pa = pm_alloc(0, 1);                   /* zeroed, no owner: never swapped */
        if (!pa) { while (i) pm_free(b->pages[--i]); kmfree(b->pages); kmfree(b); return 0; }
        b->pages[i++] = pa;
        if ((i & 1023) == 0) task_yield();
    }
    igd_flush_bo(b);                                    /* the zeroes in memory, no line of them left in the CPU's caches */
    *err = 0;
    return b;
}

static void igd_bo_put(struct igd_bo *b)
{
    if (!b || --b->refs > 0) return;
    for (uint64_t i = 0; i < b->size >> 12; i++) pm_free(b->pages[i]);
    kmfree(b->pages);
    kmfree(b);
}

static int igd_bo_idle(struct igd_bo *b) { return igd_done(b->last); }

/* the CPU is about to look at b: wait for its jobs (deadline as igd_wait_seq) */
static int igd_bo_wait(struct igd_bo *b, uint64_t deadline_ns)
{
    return igd_wait_seq(b->last, deadline_ns);
}

/* ------------------------------------------------------------ the PPGTT (gen8 4-level, 48-bit) */
#define GPTE_P   1ull
#define GPTE_RW        2ull
#define GPTE_WB    (1ull << 7)     /* PPAT index 4: write-back in the LLC */
#define GPTE_UC    (3ull << 3)     /* PPAT index 3: uncached */

/* the scratch hierarchy (as i915's on gen8/9, which have no page faults): every entry that maps nothing points at a
 * scratch table of the level below, and at last at a scratch page, so that the command streamer's prefetch past a
 * batch's end and a program's stray access read (and write) that page instead of faulting the engine.
 * igd_scr[0] the page, [1] a page table, [2] a page directory, [3] a PDP: each entry of [n] points at [n - 1]. */
static uint64_t igd_scr[4];
static int igd_scratch(void)
{
    if (igd_scr[3]) return 0;
    for (int l = 0; l < 4; l++) {
        if (!(igd_scr[l] = pm_alloc(0, 1))) { while (l) pm_free(igd_scr[--l]); return -ENOMEM; }
        if (l) { uint64_t *t = (uint64_t *)(uintptr_t)igd_scr[l]; for (int i = 0; i < 512; i++) t[i] = igd_scr[l - 1] | GPTE_P | GPTE_RW; }
        igd_flush((const void *)(uintptr_t)igd_scr[l], 4096);
    }
    return 0;
}
static void igd_scratch_free(void)
{
    for (int l = 0; l < 4; l++) { if (igd_scr[l]) pm_free(igd_scr[l]); igd_scr[l] = 0; }
}

/* a table of level lvl (3 the PML4 .. 0 a page table), every entry at the scratch of the level below */
static uint64_t igd_table_new(struct igd_vm *v, int lvl)
{
    if (v->ntables == v->ctables) {
        uint32_t c = v->ctables ? v->ctables * 2 : 64;
        uint64_t *n = kmalloc((size_t)c * 8);
        if (!n) return 0;
        for (uint32_t i = 0; i < v->ntables; i++) n[i] = v->tables[i];
        kmfree(v->tables);
        v->tables = n;
        v->ctables = c;
    }
    uint64_t pa = pm_alloc(0, 1);
    if (!pa) return 0;
    uint64_t *t = (uint64_t *)(uintptr_t)pa;
    for (int i = 0; i < 512; i++) t[i] = igd_scr[lvl] | GPTE_P | GPTE_RW;
    igd_flush((const void *)(uintptr_t)pa, 4096);
    v->tables[v->ntables++] = pa;
    return pa;
}

/* the leaf entry for va (tables made on the way when alloc), or 0 */
static uint64_t *igd_pte(struct igd_vm *v, uint64_t va, int alloc)
{
    uint64_t t = v->pml4;
    for (int lvl = 3; lvl > 0; lvl--) {
        uint64_t *e = (uint64_t *)(uintptr_t)t + ((va >> (12 + 9 * lvl)) & 511);
        if ((*e & 0x7FFFFFF000ull) == igd_scr[lvl]) {   /* nothing below: the scratch table */
            if (!alloc) return 0;
            uint64_t n = igd_table_new(v, lvl - 1);
            if (!n) return 0;
            *e = n | GPTE_P | GPTE_RW;
            igd_flush(e, 8);
        }
        t = *e & 0x7FFFFFF000ull;
    }
    return (uint64_t *)(uintptr_t)t + ((va >> 12) & 511);
}

static struct igd_vm *igd_vm_new(void)
{
    struct igd_vm *v = kzalloc(sizeof *v);
    if (!v) return 0;
    v->refs = 1;
    v->next_va = 1ull << 40;
    v->pml4 = igd_scratch() ? 0 : igd_table_new(v, 3);
    if (!v->pml4) { kmfree(v->tables); kmfree(v); return 0; }
    return v;
}

static void igd_vm_put(struct igd_vm *v)
{
    if (!v || --v->refs > 0) return;
    for (uint32_t i = 0; i < v->nbind; i++) igd_bo_put(v->bind[i].bo);
    for (uint32_t i = 0; i < v->ntables; i++) pm_free(v->tables[i]);
    kmfree(v->tables);
    kmfree(v->bind);
    kmfree(v);
}

/* the PTEs of [va, va + size) point at the buffer's pages (b) or at the scratch page (0) */
static int igd_ptes(struct igd_vm *v, uint64_t va, uint64_t size, struct igd_bo *b)
{
    uint64_t *line = 0;
    for (uint64_t o = 0; o < size; o += 4096) {
        uint64_t *e = igd_pte(v, va + o, b != 0);
        if (!e) { if (b) return -ENOMEM; continue; }
        *e = (b ? b->pages[o >> 12] | (b->caching ? GPTE_WB : GPTE_UC) : igd_scr[0]) | GPTE_P | GPTE_RW;
        uint64_t *l = (uint64_t *)((uintptr_t)e & ~(uintptr_t)63);
        if (l != line) { if (line) igd_flush(line, 64); line = l; }
    }
    if (line) igd_flush(line, 64);
    __asm__ volatile ("mfence" ::: "memory");
    R.tlb_dirty = 1;
    return 0;
}

static void igd_unbind_at(struct igd_vm *v, uint32_t i)
{
    struct igd_bind *x = &v->bind[i];
    igd_ptes(v, x->va, x->size, 0);
    igd_bo_put(x->bo);
    v->bind[i] = v->bind[--v->nbind];
}

/* b at va in v (the engine is idle: the caller waited).  Bindings it overlaps go. */
static int igd_bind(struct igd_vm *v, struct igd_bo *b, uint64_t va)
{
    va &= VA_MASK;
    if (va & 4095) return -EINVAL;
    if (va + b->size > (1ull << 48)) return -EINVAL;
    for (uint32_t i = 0; i < v->nbind; i++)
        if (v->bind[i].bo == b && v->bind[i].va == va && v->bind[i].size == b->size) return 0;
    for (uint32_t i = 0; i < v->nbind; ) {
        struct igd_bind *x = &v->bind[i];
        if (x->bo == b || (x->va < va + b->size && va < x->va + x->size)) igd_unbind_at(v, i);
        else i++;
    }
    if (v->nbind == v->cbind) {
        uint32_t c = v->cbind ? v->cbind * 2 : 64;
        struct igd_bind *n = kmalloc((size_t)c * sizeof *n);
        if (!n) return -ENOMEM;
        for (uint32_t i = 0; i < v->nbind; i++) n[i] = v->bind[i];
        kmfree(v->bind);
        v->bind = n;
        v->cbind = c;
    }
    int r = igd_ptes(v, va, b->size, b);
    if (r) { igd_ptes(v, va, b->size, 0); return r; }
    b->refs++;
    v->bind[v->nbind].bo = b;
    v->bind[v->nbind].va = va;
    v->bind[v->nbind].size = b->size;
    v->nbind++;
    return 0;
}

/* buffers the program closed and only a binding holds: unbound and freed (the engine is idle) */
static void igd_vm_sweep(struct igd_vm *v)
{
    for (uint32_t i = 0; i < v->nbind; ) {
        if (v->bind[i].bo->refs == 1 && igd_done(v->bind[i].bo->last)) igd_unbind_at(v, i);
        else i++;
    }
}

static uint64_t igd_bound_at(struct igd_vm *v, struct igd_bo *b)
{
    for (uint32_t i = 0; i < v->nbind; i++) if (v->bind[i].bo == b) return v->bind[i].va;
    return ~0ull;
}

/* ------------------------------------------------------------ syncobjs (a fence is a job's number) */
static struct igd_so *igd_so_new(int signalled)
{
    struct igd_so *s = kzalloc(sizeof *s);
    if (!s) return 0;
    s->refs = 1;
    if (signalled) s->has = 1;
    return s;
}
static void igd_so_put(struct igd_so *s)
{
    if (!s || --s->refs > 0) return;
    kmfree(s->pts);
    kmfree(s);
}
static void igd_so_gc(struct igd_so *s)
{
    uint32_t k = 0;
    while (k < s->npts && igd_done(s->pts[k].seq)) { s->done_point = s->pts[k].point; k++; }
    if (!k) return;
    for (uint32_t i = k; i < s->npts; i++) s->pts[i - k] = s->pts[i];
    s->npts -= k;
}
static int igd_so_add(struct igd_so *s, uint64_t point, uint64_t seq)
{
    if (!point) { s->has = 1; s->seq = seq; return 0; }
    igd_so_gc(s);
    uint64_t last = s->npts ? s->pts[s->npts - 1].point : s->done_point;
    if (point <= last) return 0;
    if (s->npts == s->cpts) {
        uint32_t c = s->cpts ? s->cpts * 2 : 8;
        struct igd_point *n = kmalloc(c * sizeof *n);
        if (!n) return -ENOMEM;
        for (uint32_t i = 0; i < s->npts; i++) n[i] = s->pts[i];
        kmfree(s->pts);
        s->pts = n;
        s->cpts = c;
    }
    s->pts[s->npts].point = point;
    s->pts[s->npts].seq = seq;
    s->npts++;
    s->has = 1;
    s->seq = seq;
    return 0;
}
static uint64_t igd_so_last(struct igd_so *s) { return s->npts ? s->pts[s->npts - 1].point : s->done_point; }
/* the job point stands for: 0 found (*seq), 1 not submitted yet */
static int igd_so_fence(struct igd_so *s, uint64_t point, uint64_t *seq)
{
    if (!point) { if (!s->has) return 1; *seq = s->seq; return 0; }
    igd_so_gc(s);
    if (point <= s->done_point) { *seq = 0; return 0; }
    for (uint32_t i = 0; i < s->npts; i++) if (s->pts[i].point >= point) { *seq = s->pts[i].seq; return 0; }
    return 1;
}

/* ------------------------------------------------------------ the share node: dma-bufs, syncobj fds, sync_files */
static void igd_share_free(struct igd_share *x)
{
    if (!x) return;
    if (x->bo) igd_bo_put(x->bo);
    if (x->so) igd_so_put(x->so);
    kmfree(x);
}
static void *igd_share_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct igd_share *x = igd_pending;
    igd_pending = 0;
    if (!x) *err = -ENXIO;
    else mod_get(ig_self);
    return x;
}
static void igd_share_close(void *ctx) { igd_share_free(ctx); mod_put(ig_self); }
static int igd_share_poll(void *ctx)
{
    struct igd_share *x = ctx;
    if (x->kind == SH_BO) {
        if (!igd_bo_idle(x->bo)) return 0;
        igd_retire();
        return VFS_POLLIN | VFS_POLLOUT;
    }
    uint64_t seq = x->seq;
    if (x->kind == SH_SYNC) { if (!x->so->has) return 0; seq = x->so->seq; }
    return igd_done(seq) ? VFS_POLLIN : 0;
}
static int igd_bo_mmap(struct igd_bo *b, struct vfs_mmap *m, uint64_t off, int wc);
static int igd_share_fd(struct igd_share *x, uint32_t flags);
static struct igd_share *igd_share_of(int fd);

static int igd_share_linux(struct igd_share *x, const struct vfs_linux_ioctl *li)
{
    uint32_t type = IOC_TYPE(li->req), nr = IOC_NR(li->req);
    uint8_t a[64];
    memset(a, 0, sizeof a);
    if (type == 'b' && x->kind == SH_BO) {
        int32_t fd;
        if (nr == 0) { igd_bo_wait(x->bo, clock_ns() + 2000000000ull); return 0; }   /* DMA_BUF_IOCTL_SYNC */
        if (nr != 2 && nr != 3) return -ENOTTY;
        if (ucopy_in(li->mm, a, li->arg, 8, 1)) return -EFAULT;
        if (nr == 3) {                                  /* IMPORT_SYNC_FILE: busy until then */
            memcpy(&fd, a + 4, 4);
            struct igd_share *y = igd_share_of(fd);
            if (!y || y->kind != SH_FILE) return -EINVAL;
            if (y->seq > x->bo->last) x->bo->last = y->seq;
            return 0;
        }
        struct igd_share *y = kzalloc(sizeof *y);       /* EXPORT_SYNC_FILE */
        if (!y) return -ENOMEM;
        y->kind = SH_FILE;
        y->seq = x->bo->last;
        fd = igd_share_fd(y, 0x80000u);
        if (fd < 0) return fd;
        memcpy(a + 4, &fd, 4);
        return ucopy_out(li->mm, li->arg, a, 8, 1) ? -EFAULT : 0;
    }
    if (type == '>' && x->kind == SH_FILE && nr == 3) {      /* SYNC_IOC_MERGE: name[32], fd2, fence, flags, pad */
        int32_t fd;
        if (ucopy_in(li->mm, a, li->arg, 48, 1)) return -EFAULT;
        memcpy(&fd, a + 32, 4);
        struct igd_share *o = igd_share_of(fd), *y;
        if (!o || o->kind != SH_FILE) return -EINVAL;
        if (!(y = kzalloc(sizeof *y))) return -ENOMEM;
        y->kind = SH_FILE;
        y->seq = x->seq > o->seq ? x->seq : o->seq;
        fd = igd_share_fd(y, 0x80000u);
        if (fd < 0) return fd;
        memcpy(a + 36, &fd, 4);
        return ucopy_out(li->mm, li->arg, a, 48, 1) ? -EFAULT : 0;
    }
    return -ENOTTY;
}

static int igd_share_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct igd_share *x = ctx;
    if (req == IGD_SHARE_GET) { *(struct igd_share **)arg = x; return 0; }
    if (req == VFS_IOC_LINUX) return igd_share_linux(x, arg);
    if (req == VFS_IOC_MMAP && x->kind == SH_BO) return igd_bo_mmap(x->bo, arg, ((struct vfs_mmap *)arg)->off, 0);
    return -ENOTTY;
}
static uint64_t igd_share_size(void *ctx) { struct igd_share *x = ctx; return x && x->bo ? x->bo->size : 0; }
static const struct vfs_node_ops igd_share_ops = {
    .ioctl = igd_share_ioctl, .poll = igd_share_poll, .close = igd_share_close, .size = igd_share_size,
    .open_priv = igd_share_open,
};
static int igd_share_fd(struct igd_share *x, uint32_t flags)
{
    igd_pending = x;
    int fd = igd_share_path[0] ? p_open(igd_share_path, O_RDWR, 0) : -ENODEV;
    if (igd_pending) { igd_pending = 0; igd_share_free(x); }
    if (fd >= 0 && (flags & 0x80000u)) proc_fd_cloexec(fd, 1);
    return fd;
}
static struct igd_share *igd_share_of(int fd)
{
    vfs_file *vf = p_file(fd);
    struct igd_share *x = 0;
    if (!vf || vfs_ioctl(vf, IGD_SHARE_GET, &x)) return 0;
    return x;
}

/* ------------------------------------------------------------ handles, copies */
static struct igd_bo *igd_bo(struct igd_file *d, uint32_t h) { return h && h <= d->nbo ? d->bo[h - 1] : 0; }
static int igd_grow(void ***arr, uint32_t *n)
{
    uint32_t c = *n ? *n * 2 : 64;
    void **a = kzalloc(c * sizeof(void *));
    if (!a) return -ENOMEM;
    for (uint32_t i = 0; i < *n; i++) a[i] = (*arr)[i];
    kmfree(*arr);
    *arr = a;
    *n = c;
    return 0;
}
static uint32_t igd_bo_handle(struct igd_file *d, struct igd_bo *b)
{
    for (;;) {
        for (uint32_t i = 0; i < d->nbo; i++) if (!d->bo[i]) { d->bo[i] = b; return i + 1; }
        if (igd_grow((void ***)&d->bo, &d->nbo)) return 0;
    }
}
static struct igd_so *igd_so(struct igd_file *d, uint32_t h) { return h && h <= d->nso ? d->so[h - 1] : 0; }
static uint32_t igd_so_handle(struct igd_file *d, struct igd_so *s)
{
    for (;;) {
        for (uint32_t i = 0; i < d->nso; i++) if (!d->so[i]) { d->so[i] = s; return i + 1; }
        if (igd_grow((void ***)&d->so, &d->nso)) return 0;
    }
}
static void igd_mem(struct igd_file *d, const struct igd_bo *b, int add)
{
    d->mem = add ? d->mem + b->size : d->mem > b->size ? d->mem - b->size : 0;
    if (d->mem > d->peak) d->peak = d->mem;
}
static int igd_in(struct mm *mm, void *k, uint64_t u, size_t n) { return n && ucopy_in(mm, k, u, n, 1) ? -EFAULT : 0; }
static int igd_out(struct mm *mm, uint64_t u, const void *k, size_t n) { return n && ucopy_out(mm, u, k, n, 1) ? -EFAULT : 0; }
static void *igd_array(struct mm *mm, uint64_t u, uint32_t n, size_t each, int *err)
{
    *err = -EINVAL;
    if (n > 65536) return 0;
    void *p = kmalloc(n ? n * each : 8);
    *err = -ENOMEM;
    if (!p) return 0;
    if ((*err = igd_in(mm, p, u, n * each))) { kmfree(p); return 0; }
    return p;
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ------------------------------------------------------------ mmap */
static int igd_bo_mmap(struct igd_bo *b, struct vfs_mmap *m, uint64_t off, int wc)
{
    if (off > b->size || m->len > b->size - off || (off & 4095)) { m->err = -EINVAL; return 0; }
    uint64_t n = (m->len + 4095) >> 12;
    m->pages = kmalloc((size_t)n * 8);
    if (!m->pages) { m->err = -ENOMEM; return 0; }
    for (uint64_t i = 0; i < n; i++) m->pages[i] = b->pages[(off >> 12) + i];
    m->wc = wc;
    b->mapped = 1;
    b->cpu_dirty = 1;
    return 0;
}

/* ------------------------------------------------------------ contexts and VMs */
static struct igd_ctx *igd_ctx_new(struct igd_file *d)
{
    struct igd_ctx *c = kzalloc(sizeof *c);
    if (!c) return 0;
    c->vm = d->vm[1];
    c->vm->refs++;
    c->recoverable = 1;
    return c;
}
static void igd_ctx_free(struct igd_ctx *c)
{
    if (!c) return;
    for (int i = 0; i < IGD_SLOTS; i++)
        if (c->hw[i]) rcs_ctx_free(c->hw[i]);           /* waits for the engine when its job is the newest */
    igd_vm_put(c->vm);
    kmfree(c);
}
static struct igd_ctx *igd_ctx(struct igd_file *d, uint32_t id) { return id < IGD_NCTX ? d->ctx[id] : 0; }
static int igd_ctx_ran(const struct igd_ctx *c) { for (int i = 0; i < IGD_SLOTS; i++) if (c->hw[i]) return 1; return 0; }
static int igd_ctx_lost(const struct igd_ctx *c) { for (int i = 0; i < IGD_SLOTS; i++) if (c->hw[i] && c->hw[i]->lost) return 1; return 0; }

#define CP_GTT_SIZE 0x3
#define CP_PRIORITY 0x6
#define CP_SSEU 0x7
#define CP_RECOVERABLE 0x8
#define CP_VM 0x9
#define CP_ENGINES 0xa
#define CP_PERSISTENCE 0xb
#define CP_RINGSIZE 0xc
/* struct drm_i915_gem_context_param: ctx_id, size, param, value */
static int igd_ctx_set(struct igd_file *d, struct mm *mm, struct igd_ctx *c, const uint8_t *p)
{
    uint32_t size = get32(p + 4);
    uint64_t param = get64(p + 8) & 0xFFFFFFFFull, value = get64(p + 16);
    switch (param) {
    case 0x1: case 0x2: case 0x4: case 0x5: case CP_PERSISTENCE: case CP_RINGSIZE: case 0xe: return 0;
    case CP_PRIORITY: c->prio = (int)(int64_t)value; return 0;
    case CP_RECOVERABLE: c->recoverable = value != 0; return 0;
    case CP_VM: {
        if (value == 0 || value >= IGD_NVM || !d->vm[value]) return -ENOENT;
        if (igd_ctx_ran(c)) return -EBUSY;              /* (i915 refuses a change after the first job too) */
        d->vm[value]->refs++;
        igd_vm_put(c->vm);
        c->vm = d->vm[value];
        return 0; }
    case CP_ENGINES: {
        if (igd_ctx_ran(c)) return -EBUSY;              /* (i915: the engines are set before the first job) */
        if (!size) { c->nengines = 0; return 0; }
        if (size < 8 || ((size - 8) & 3) || size > 8 + 4 * IGD_SLOTS) return -EINVAL;
        uint32_t n = (size - 8) / 4;
        uint8_t e[8 + 4 * 64];
        int r = igd_in(mm, e, value, size);
        if (r) return r;
        for (uint32_t i = 0; i < n; i++) {
            uint16_t cls, inst;
            memcpy(&cls, e + 8 + 4 * i, 2); memcpy(&inst, e + 10 + 4 * i, 2);
            if (!(cls == 0 && inst == 0) && !(cls == 0xFFFF && inst == 0xFFFF)) return -EINVAL;   /* only the render engine (or invalid) */
        }
        for (uint32_t i = 0; i < n; i++) { uint16_t cls; memcpy(&cls, e + 8 + 4 * i, 2); c->engine_ok[i] = cls == 0; }
        c->nengines = n;
        return 0; }
    case CP_SSEU: case 0xd: case 0xf: return -ENODEV;
    }
    return -EINVAL;
}
static int igd_eus(void);
static int igd_ctx_get(struct igd_file *d, struct mm *mm, struct igd_ctx *c, uint8_t *p)
{
    uint64_t param = get64(p + 8) & 0xFFFFFFFFull, v = 0;
    switch (param) {
    case CP_SSEU: {                                     /* drm_i915_gem_context_param_sseu of the render engine: all of it */
        uint8_t q[32];
        if (get32(p + 4) < 32) return -EINVAL;
        int r = igd_in(mm, q, get64(p + 16), 32);
        if (r) return r;
        if (get32(q) != 0) return -EINVAL;              /* class 0, instance 0 */
        put64(q + 8, igd_slice_mask);
        put64(q + 16, igd_ss_mask[0]);
        uint16_t eus = (uint16_t)(__builtin_popcount(igd_eu_mask[0] & 0xFFu));
        memcpy(q + 24, &eus, 2);
        memcpy(q + 26, &eus, 2);
        return igd_out(mm, get64(p + 16), q, 32); }
    case 0x1: v = 0; break;
    case 0x2: case 0x4: v = 0; break;
    case 0x5: case CP_PERSISTENCE: v = 1; break;
    case CP_GTT_SIZE: v = 1ull << 48; break;
    case CP_PRIORITY: v = (uint64_t)(int64_t)c->prio; break;
    case CP_RECOVERABLE: v = (uint64_t)c->recoverable; break;
    case CP_RINGSIZE: v = RCS_RING_SIZE; break;
    case CP_VM: {
        for (uint32_t i = 1; i < IGD_NVM; i++) if (d->vm[i] == c->vm) { v = i; break; }
        if (!v) return -ENOENT;
        break; }
    case CP_ENGINES: put32(p + 4, c->nengines ? 8 + 4 * c->nengines : 0); return 0;
    default: return -EINVAL;
    }
    put32(p + 4, 0);
    put64(p + 16, v);
    return 0;
}

/* ------------------------------------------------------------ queries */
#define Q_TOPOLOGY 1
#define Q_ENGINES  2
#define Q_MEMORY   4
static int igd_query_item(struct mm *mm, uint8_t *it)
{
    uint64_t id = get64(it), ptr = get64(it + 16);
    int32_t len = (int32_t)get32(it + 8);
    uint8_t buf[256];
    int32_t n = 0;
    memset(buf, 0, sizeof buf);
    if (get32(it + 12) && id != Q_ENGINES) { put32(it + 8, (uint32_t)-EINVAL); return 0; }
    switch (id) {
    case Q_TOPOLOGY: {                                  /* drm_i915_query_topology_info, as i915 lays it out for gen9 */
        uint16_t h[8] = { 0, 3, 4, 8, 1, 1, 4, 1 };     /* max 3 slices, 4 subslices, 8 EUs; offsets 1 and 4, strides 1 */
        memcpy(buf, h, 16);
        buf[16] = (uint8_t)igd_slice_mask;
        for (uint32_t sl = 0; sl < 3; sl++) {
            if (!(igd_slice_mask & (1u << sl))) continue;
            buf[16 + 1 + sl] = (uint8_t)igd_ss_mask[sl];
            for (uint32_t ss = 0; ss < 4; ss++) buf[16 + 4 + sl * 4 + ss] = (uint8_t)(igd_eu_mask[sl] >> (ss * 8));
        }
        n = 16 + 16;
        break; }
    case Q_ENGINES:                                     /* one engine: render 0, with its logical instance */
        put32(buf, 1);
        put64(buf + 16 + 8, 1);                         /* flags: HAS_LOGICAL_INSTANCE */
        n = 16 + 56;
        break;
    case Q_MEMORY: {                                    /* one region: system memory */
        put32(buf, 1);
        uint64_t total = pm_limit_pages() << 12;
        put64(buf + 16 + 8, total);
        put64(buf + 16 + 16, total / 2);
        n = 16 + 88;
        break; }
    default:
        put32(it + 8, (uint32_t)-EINVAL);
        return 0;
    }
    if (len == 0) { put32(it + 8, (uint32_t)n); return 0; }
    if (len < n) { put32(it + 8, (uint32_t)-EINVAL); return 0; }
    int r = igd_out(mm, ptr, buf, (size_t)n);
    if (r) return r;
    put32(it + 8, (uint32_t)n);
    return 0;
}

static int igd_eus(void) { return __builtin_popcount(igd_eu_mask[0]) + __builtin_popcount(igd_eu_mask[1]) + __builtin_popcount(igd_eu_mask[2]); }

static int igd_getparam(struct igd_file *d, uint32_t p, int32_t *v)
{
    (void)d;
    switch (p) {
    case 1: case 2: case 5: case 9: case 12: case 13: case 15: case 17: case 19: case 21: case 24: case 25: case 26: case 29:
    case 37: case 43: case 44: case 45: case 48: case 49: case 52: case 53: case 55: case 56: case 30: case 50:
        *v = 1; return 0;                               /* has: GEM, execbuf2, LLC, wait timeout, softpin, fences, ... */
    case 4: *v = g.pd ? g.pd->device : 0x3E92; return 0;   /* CHIPSET_ID */
    case 32: *v = g.pd ? g.pd->revision : 0; return 0;       /* REVISION */
    case 6: case 7: case 8: case 10: case 11: case 14: case 16: case 20: case 22: case 23: case 27: case 31: case 36: case 38:
    case 39: case 41:
        *v = 0; return 0;                               /* no overlay, BSD, BLT, VEBOX, semaphores, scheduler ... */
    case 18: *v = 3; return 0;                          /* HAS_ALIASING_PPGTT: full 48-bit */
    case 28: *v = 0; return 0;                          /* CMD_PARSER_VERSION: none on the render engine */
    case 33: *v = __builtin_popcount(igd_ss_mask[0]) + __builtin_popcount(igd_ss_mask[1]) + __builtin_popcount(igd_ss_mask[2]); return 0;
    case 34: *v = igd_eus(); return 0;
    case 35: *v = 1; return 0;                          /* HAS_GPU_RESET */
    case 40: *v = 4; return 0;                          /* MMAP_GTT_VERSION: mmap_offset */
    case 46: *v = (int32_t)igd_slice_mask; return 0;
    case 47: *v = (int32_t)igd_ss_mask[0]; return 0;
    case 51: case 57: *v = 12000000; return 0;          /* CS (and OA) timestamp: 12 MHz on SKL/KBL/CFL */
    }
    return -EINVAL;
}

/* ------------------------------------------------------------ execbuffer2 */
#define EXEC_WRITE       (1u << 2)
#define EXEC_PINNED      (1u << 4)
#define EXEC_ASYNC       (1u << 6)
#define X_NO_RELOC       (1u << 11)
#define X_HANDLE_LUT     (1u << 12)
#define X_FENCE_IN       (1u << 16)
#define X_FENCE_OUT      (1u << 17)
#define X_BATCH_FIRST    (1u << 18)
#define X_FENCE_ARRAY    (1u << 19)
#define X_FENCE_SUBMIT   (1u << 20)
#define X_USE_EXT        (1u << 21)

static const char *igd_xwhy;
static uint32_t igd_xfails;
static int igd_execbuf2(struct igd_file *d, struct mm *mm, uint8_t *a, int wr_form)
{
    uint64_t objs_p = get64(a), cliprects = get64(a + 32), flags = get64(a + 40), rsvd1 = get64(a + 48), rsvd2 = get64(a + 56);
    uint32_t count = get32(a + 8), start = get32(a + 12), ncl = get32(a + 28);
    uint32_t ring = (uint32_t)(flags & 0x3F);
    int err;
    struct igd_ctx *c = igd_ctx(d, (uint32_t)rsvd1);
    if (!c) return -ENOENT;
    if (c->banned) return -EIO;
    if (c->nengines ? ring >= c->nengines || !c->engine_ok[ring] : (ring != 0 && ring != 1)) { igd_xwhy = "no such engine"; return -EINVAL; }
    if (!count || count > 4096) { igd_xwhy = "buffer count"; return -EINVAL; }
    if (!igd_engine_up) return -ENODEV;
    uint8_t *ob = igd_array(mm, objs_p, count, 56, &err);
    if (!ob) return err;
    struct igd_bo **bos = kzalloc(count * sizeof *bos);
    uint64_t *wait_seq = 0, *sig_pts = 0;
    struct igd_so **sig = 0;
    uint32_t nsig = 0;
    int r = bos ? 0 : -ENOMEM;
    for (uint32_t i = 0; i < count && !r; i++) {
        bos[i] = igd_bo(d, get32(ob + i * 56));
        if (!bos[i]) r = -ENOENT;
    }
    /* fences in: an array of {handle, flags} (WAIT 1, SIGNAL 2), or the timeline extension, or a sync_file */
    uint64_t need = 0;                                  /* the newest job this one must follow (one engine: order does it) */
    if (!r && (flags & X_FENCE_IN)) {
        struct igd_share *y = igd_share_of((int)(int32_t)(uint32_t)rsvd2);
        if (!y || y->kind != SH_FILE) { r = -EINVAL; igd_xwhy = "FENCE_IN is not a sync_file"; }
        else if (y->seq > need) need = y->seq;
    }
    uint32_t nf = 0;
    uint64_t hp = 0, vp = 0;
    if (!r && (flags & X_USE_EXT)) {                    /* i915_user_extension chain: TIMELINE_FENCES (0) */
        uint64_t ext = cliprects;
        for (int k = 0; ext && k < 8 && !r; k++) {
            uint8_t e[56];                              /* i915_user_extension (32 bytes), count, handles, values */
            if ((r = igd_in(mm, e, ext, 56))) break;
            if (get32(e + 8) != 0) { r = -EINVAL; igd_xwhy = "an extension other than timeline fences"; break; }
            nf = (uint32_t)get64(e + 32); hp = get64(e + 40); vp = get64(e + 48);
            ext = get64(e);
        }
    } else if (!r && (flags & X_FENCE_ARRAY)) { nf = ncl; hp = cliprects; }
    if (!r && nf) {
        uint8_t *fa = igd_array(mm, hp, nf, 8, &err);
        uint64_t *vals = vp ? igd_array(mm, vp, nf, 8, &err) : 0;
        sig = kzalloc(nf * sizeof *sig);
        sig_pts = kzalloc(nf * 8);
        if (!fa || (vp && !vals) || !sig || !sig_pts) r = fa && (!vp || vals) ? -ENOMEM : err;
        for (uint32_t i = 0; i < nf && !r; i++) {
            struct igd_so *s = igd_so(d, get32(fa + i * 8));
            uint32_t fl = get32(fa + i * 8 + 4);
            uint64_t pt = vals ? vals[i] : 0, sq;
            if (!s) { r = -ENOENT; break; }
            if (fl & 1) {                               /* WAIT */
                if (igd_so_fence(s, pt, &sq) == 0) { if (sq > need) need = sq; }
                else if (!pt) { r = -EINVAL; igd_xwhy = "waits on a binary syncobj without a fence"; }   /* as i915 */
            }
            if (fl & 2) { sig[nsig] = s; sig_pts[nsig] = pt; nsig++; }
        }
        kmfree(fa);
        kmfree(vals);
    }
    (void)wait_seq;
    uint32_t bi = (flags & X_BATCH_FIRST) ? 0 : count - 1;
    if (!r && (start & 7)) { r = -EINVAL; igd_xwhy = "batch start not 8-byte aligned"; }
    /* the engine idle (one job at a time), then the program's buffers where it wants them */
    struct igd_vm *v = c->vm;
    if (!r) {
        r = rcs_wait(R.seq_sub, clock_us() + 60000000ull);
        if (r == -EIO) r = c->banned ? -EIO : 0;
        if (r == -ETIME) r = -EBUSY;
        igd_retire();
    }
    if (!r) igd_vm_sweep(v);
    for (uint32_t i = 0; i < count && !r; i++) {
        uint64_t ofl = get64(ob + i * 56 + 32), va;
        if (ofl & EXEC_PINNED) va = get64(ob + i * 56 + 24);
        else {
            va = igd_bound_at(v, bos[i]);
            if (va == ~0ull) { va = v->next_va; v->next_va += (bos[i]->size + 0xFFFF) & ~0xFFFFull; }
        }
        r = igd_bind(v, bos[i], va);
        if (r) igd_xwhy = r == -EINVAL ? "an object's address (not page-aligned, or past 2^48)" : "binding an object";
        if (!r) put64(ob + i * 56 + 24, va & VA_MASK);  /* the offset goes back (canonical not needed: < 2^47) */
    }
    /* relocations (anything not soft-pinned that names other objects) */
    for (uint32_t i = 0; i < count && !r; i++) {
        uint32_t nrel = get32(ob + i * 56 + 4);
        if (!nrel) continue;
        uint8_t *rel = igd_array(mm, get64(ob + i * 56 + 8), nrel, 32, &err);
        if (!rel) { r = err; break; }
        for (uint32_t k = 0; k < nrel && !r; k++) {
            uint32_t th = get32(rel + k * 32), delta = get32(rel + k * 32 + 4);
            uint64_t off = get64(rel + k * 32 + 8);
            struct igd_bo *t = 0;
            uint64_t tva = 0;
            if (flags & X_HANDLE_LUT) { if (th < count) { t = bos[th]; tva = get64(ob + th * 56 + 24); } }
            else for (uint32_t m = 0; m < count; m++) if (get32(ob + m * 56) == th) { t = bos[m]; tva = get64(ob + m * 56 + 24); break; }
            if (!t || off + 8 > bos[i]->size || (off & 3)) { r = -EINVAL; igd_xwhy = "a relocation"; break; }
            uint64_t val = tva + (uint64_t)(int64_t)(int32_t)delta;
            uint8_t *dst = (uint8_t *)(uintptr_t)bos[i]->pages[off >> 12] + (off & 0xFFF);
            if ((off & 0xFFF) <= 4088) { memcpy(dst, &val, 8); igd_flush(dst, 8); }
            else { r = -EINVAL; igd_xwhy = "a relocation across a page"; break; }
            put64(rel + k * 32 + 16, tva);
        }
        if (!r) igd_out(mm, get64(ob + i * 56 + 8), rel, (size_t)nrel * 32);
        kmfree(rel);
    }
    if (!r && igd_coherent == 0)                        /* the CPU's writes to mapped buffers into memory first */
        for (uint32_t i = 0; i < count; i++) if (bos[i]->mapped && bos[i]->cpu_dirty) igd_flush_bo(bos[i]);
    uint64_t seq = 0;
    /* the engine map's entry has its own image: Mesa's render and compute batches (two entries, both the render
     * engine on gen9) must not see each other's pipeline, L3 setup and base addresses */
    struct rcs_ctx **hw = &c->hw[c->nengines ? ring : 0];
    if (!r && *hw && (*hw)->lost) {                     /* its job hung the engine: banned, or a fresh image (recoverable) */
        c->guilty++;
        if (!c->recoverable) { c->banned = 1; r = -EIO; }
        else { rcs_ctx_free(*hw); *hw = 0; }
    }
    if (!r && !*hw) { *hw = rcs_ctx_new(v->pml4, &err); if (!*hw) r = err; }
    if (!r) {
        uint64_t batch = (get64(ob + bi * 56 + 24) & VA_MASK) + start;
        (void)need;                                     /* one engine, in order: every earlier job is done first */
        r = rcs_submit(*hw, batch, &seq);
        if (r == -EIO && (*hw)->lost) {                 /* its last job hung while this one waited */
            c->guilty++;
            if (!c->recoverable) c->banned = 1;
            else {
                rcs_ctx_free(*hw);
                *hw = rcs_ctx_new(v->pml4, &err);
                r = *hw ? rcs_submit(*hw, batch, &seq) : err;
            }
        }
    }
    if (!r) {
        d->jobs++;
        if (!igd_first_job_us) igd_first_job_us = clock_us();
        struct igd_job *j = 0;
        if (igd_coherent == 0) {
            j = &igd_jobs[igd_job_head++ % IGD_JOBS];
            if (j->n) { igd_wait_seq(j->seq, clock_ns() + 2000000000ull); igd_retire(); }
            j->bo = kmalloc(count * sizeof *j->bo);
            j->n = 0;
            j->seq = seq;
        }
        for (uint32_t i = 0; i < count; i++) {
            uint64_t ofl = get64(ob + i * 56 + 32);
            bos[i]->last = seq;
            if (ofl & EXEC_WRITE) bos[i]->wlast = seq;
            if (j && j->bo && (bos[i]->mapped || bos[i]->exported)) { bos[i]->refs++; j->bo[j->n++] = bos[i]; }
            bos[i]->cpu_dirty = 0;
        }
        for (uint32_t i = 0; i < nsig; i++) igd_so_add(sig[i], sig_pts[i], seq);
        if (flags & X_FENCE_OUT) {
            struct igd_share *y = kzalloc(sizeof *y);
            int fd = -ENOMEM;
            if (y) { y->kind = SH_FILE; y->seq = seq; fd = igd_share_fd(y, 0x80000u); }
            if (fd >= 0 && wr_form) put64(a + 56, (rsvd2 & 0xFFFFFFFFull) | ((uint64_t)(uint32_t)fd << 32));
        }
        igd_out(mm, objs_p, ob, (size_t)count * 56);
    }
    kmfree(ob); kmfree(bos); kmfree(sig); kmfree(sig_pts);
    return r;
}

static int igd_execbuf(struct igd_file *d, struct mm *mm, uint8_t *a, int wr_form)
{
    igd_xwhy = 0;
    int r = igd_execbuf2(d, mm, a, wr_form);
    if (r && r != -EIO && r != -EBUSY && igd_xfails++ < 12)
        ii("drm: pid %d: EXECBUFFER2 refused (%d): %s (flags %llx, %u objects, context %u)", d->pid, r, igd_xwhy ? igd_xwhy : "-",
           (unsigned long long)get64(a + 40), get32(a + 8), (uint32_t)get64(a + 48));
    return r;
}

/* ------------------------------------------------------------ the i915 ioctls */
static int igd_i915(struct igd_file *d, struct mm *mm, uint32_t nr, uint8_t *a, int wr_form)
{
    int err;
    switch (nr) {
    case I915_GETPARAM: {                               /* param, int *value */
        int32_t v;
        int r = igd_getparam(d, get32(a), &v);
        if (r) return r;
        return igd_out(mm, get64(a + 8), &v, 4); }
    case I915_SETPARAM: return 0;
    case I915_GEM_THROTTLE: return 0;
    case I915_GEM_CREATE: case I915_GEM_CREATE_EXT: {    /* size, handle, flags, extensions */
        if (nr == I915_GEM_CREATE_EXT && get64(a + 16)) {    /* extensions: memory regions (system only) and PAT */
            uint8_t e[48];                              /* i915_user_extension (32 bytes), pad, num_regions, regions */
            uint64_t ext = get64(a + 16);
            for (int k = 0; ext && k < 4; k++) {
                int r = igd_in(mm, e, ext, 48);
                if (r) return r;
                uint32_t name = get32(e + 8);
                if (name == 0) {                        /* MEMORY_REGIONS: num_regions, regions[] {class, instance} */
                    uint32_t nreg = get32(e + 36);
                    uint8_t rg[16 * 4];
                    if (!nreg || nreg > 16) return -EINVAL;
                    if ((r = igd_in(mm, rg, get64(e + 40), nreg * 4))) return r;
                    for (uint32_t i = 0; i < nreg; i++) if (get32(rg + i * 4) != 0) return -EINVAL;   /* class 0, instance 0 */
                } else if (name != 2) return -EINVAL;   /* 1 PROTECTED_CONTENT: no; 2 SET_PAT: taken, ignored */
                ext = get64(e);
            }
        }
        struct igd_bo *b = igd_bo_new(get64(a), &err);
        if (!b) return err;
        uint32_t h = igd_bo_handle(d, b);
        if (!h) { igd_bo_put(b); return -ENOMEM; }
        igd_mem(d, b, 1);
        put64(a, b->size);
        put32(a + 8, h);
        return 0; }
    case I915_GEM_USERPTR: {                            /* user_ptr, user_size, flags, handle */
        uint64_t va = get64(a), size = get64(a + 8);
        uint32_t fl = get32(a + 16);
        if (!size || ((va | size) & 4095) || size > (1ull << 32)) return -EINVAL;
        if (fl & 2) {                                   /* PROBE: the pages are there */
            for (uint64_t o = 0; o < size; o += 4096) if (!vm_user_pa(mm, va + o, !(fl & 1))) return -EFAULT;
        }
        struct igd_bo *b = kzalloc(sizeof *b);
        if (!b) return -ENOMEM;
        uint64_t n = size >> 12;
        b->pages = kmalloc((size_t)n * 8);
        if (!b->pages) { kmfree(b); return -ENOMEM; }
        for (uint64_t i = 0; i < n; i++) {
            uint64_t pa = vm_user_pa(mm, va + (i << 12), !(fl & 1)) & ~0xFFFull;
            if (!pa) { while (i) pm_free(b->pages[--i]); kmfree(b->pages); kmfree(b); return -EFAULT; }
            pm_get(pa);
            b->pages[i] = pa;
        }
        b->refs = 1; b->size = size; b->user = 1; b->caching = 1; b->mapped = 1; b->cpu_dirty = 1;
        uint32_t h = igd_bo_handle(d, b);
        if (!h) { igd_bo_put(b); return -ENOMEM; }
        igd_mem(d, b, 1);
        put32(a + 20, h);
        return 0; }
    case I915_GEM_MMAP_OFFSET: {                        /* handle, pad, offset, flags, extensions */
        uint32_t h = get32(a);
        uint64_t fl = get64(a + 16);
        if (!igd_bo(d, h) || fl > 3) return fl == 4 ? -ENODEV : -EINVAL;
        put64(a + 8, ((uint64_t)h << 32) | (fl << 24));
        return 0; }
    case I915_GEM_MMAP: return -ENODEV;                 /* the old call: Mesa uses MMAP_OFFSET (MMAP_GTT_VERSION 4) */
    case I915_GEM_SET_DOMAIN: case I915_GEM_SW_FINISH: {
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        if (nr == I915_GEM_SET_DOMAIN && (get32(a + 4) & 1)) {       /* CPU domain: wait for the engine */
            int r = igd_bo_wait(b, clock_ns() + 10000000000ull);
            if (r) return r;
        }
        return 0; }
    case I915_GEM_SET_TILING: {                         /* handle, tiling_mode, stride, swizzle_mode */
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        b->tiling = get32(a + 4);
        b->stride = get32(a + 8);
        put32(a + 12, 0);                               /* I915_BIT_6_SWIZZLE_NONE */
        return 0; }
    case I915_GEM_GET_TILING: {
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        put32(a + 4, b->tiling);
        put32(a + 8, 0);
        put32(a + 12, 0);
        return 0; }
    case I915_GEM_SET_CACHING: case I915_GEM_GET_CACHING: {
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        if (nr == I915_GEM_SET_CACHING) { uint32_t cch = get32(a + 4); if (cch > 2) return -EINVAL; b->caching = cch; }
        else put32(a + 4, b->caching);
        return 0; }
    case I915_GEM_GET_APERTURE:
        put64(a, 256ull << 20);
        put64(a + 8, 256ull << 20);
        return 0;
    case I915_GEM_MADVISE: {
        if (!igd_bo(d, get32(a))) return -ENOENT;
        put32(a + 8, 1);
        return 0; }
    case I915_GEM_BUSY: {                               /* handle, busy */
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        int idle = igd_bo_idle(b);
        if (idle) igd_retire();
        put32(a + 4, idle ? 0 : (1u << 16) | (b->wlast == b->last ? 1u : 0u));
        return 0; }
    case I915_GEM_WAIT: {                               /* bo_handle, flags, timeout_ns (relative; < 0 for ever) */
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        int64_t to = (int64_t)get64(a + 8);
        uint64_t t0 = clock_ns();
        uint64_t dl = to < 0 ? t0 + (3600ull * 1000000000ull) : to == 0 ? 0 : t0 + (uint64_t)to;
        int r = igd_bo_wait(b, dl);
        if (to > 0) { int64_t left = to - (int64_t)(clock_ns() - t0); put64(a + 8, (uint64_t)(left > 0 ? left : 0)); }
        return r; }
    case I915_GEM_PREAD: case I915_GEM_PWRITE: {        /* handle, pad, offset, size, data_ptr */
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        uint64_t off = get64(a + 8), size = get64(a + 16), up = get64(a + 24);
        if (off > b->size || size > b->size - off) return -EINVAL;
        int r = igd_bo_wait(b, clock_ns() + 10000000000ull);
        if (r) return r;
        while (size) {
            uint64_t n = 4096 - (off & 4095);
            if (n > size) n = size;
            uint8_t *p = (uint8_t *)(uintptr_t)b->pages[off >> 12] + (off & 4095);
            if (nr == I915_GEM_PREAD) { if (igd_coherent == 0) igd_flush(p, (size_t)n); r = igd_out(mm, up, p, (size_t)n); }
            else { r = igd_in(mm, p, up, (size_t)n); igd_flush(p, (size_t)n); }
            if (r) return r;
            off += n; up += n; size -= n;
        }
        return 0; }
    case I915_GEM_EXECBUFFER2: return igd_execbuf(d, mm, a, wr_form);
    case I915_GEM_CONTEXT_CREATE: {                     /* ctx_id, flags, extensions (the _EXT form) */
        uint32_t fl = get32(a + 4);
        uint32_t id = 0;
        for (uint32_t i = 1; i < IGD_NCTX; i++) if (!d->ctx[i]) { id = i; break; }
        if (!id) return -ENOSPC;
        struct igd_ctx *c = igd_ctx_new(d);
        if (!c) return -ENOMEM;
        if (fl & 1) {                                   /* USE_EXTENSIONS: SETPARAM (0) */
            uint64_t ext = get64(a + 8);
            for (int k = 0; ext && k < 16; k++) {
                uint8_t e[56];                          /* i915_user_extension (32 bytes), drm_i915_gem_context_param */
                int r = igd_in(mm, e, ext, 56);
                if (!r && get32(e + 8) != 0) r = -EINVAL;
                if (!r) r = igd_ctx_set(d, mm, c, e + 32);
                if (r) { igd_ctx_free(c); return r; }
                ext = get64(e);
            }
        }
        d->ctx[id] = c;
        put32(a, id);
        return 0; }
    case I915_GEM_CONTEXT_DESTROY: {
        uint32_t id = get32(a);
        if (!id || id >= IGD_NCTX || !d->ctx[id]) return -ENOENT;
        igd_ctx_free(d->ctx[id]);
        d->ctx[id] = 0;
        return 0; }
    case I915_GEM_CONTEXT_GETPARAM: case I915_GEM_CONTEXT_SETPARAM: {
        struct igd_ctx *c = igd_ctx(d, get32(a));
        if (!c) return -ENOENT;
        return nr == I915_GEM_CONTEXT_SETPARAM ? igd_ctx_set(d, mm, c, a) : igd_ctx_get(d, mm, c, a); }
    case I915_GET_RESET_STATS: {                        /* ctx_id, flags, reset_count, batch_active, batch_pending */
        struct igd_ctx *c = igd_ctx(d, get32(a));
        if (!c) return -ENOENT;
        put32(a + 8, R.hangs);
        put32(a + 12, c->guilty + (igd_ctx_lost(c) ? 1u : 0u));
        put32(a + 16, 0);
        return 0; }
    case I915_GEM_VM_CREATE: {                          /* extensions, flags, vm_id */
        if (get32(a + 8)) return -EINVAL;
        uint32_t id = 0;
        for (uint32_t i = 2; i < IGD_NVM; i++) if (!d->vm[i]) { id = i; break; }
        if (!id) return -ENOSPC;
        if (!(d->vm[id] = igd_vm_new())) return -ENOMEM;
        put32(a + 12, id);
        return 0; }
    case I915_GEM_VM_DESTROY: {
        uint32_t id = get32(a + 12);
        if (id < 2 || id >= IGD_NVM || !d->vm[id]) return -ENOENT;
        igd_vm_put(d->vm[id]);
        d->vm[id] = 0;
        return 0; }
    case I915_REG_READ: {                               /* offset, val: only the render engine's TIMESTAMP */
        uint64_t off = get64(a) & ~1ull;
        if (off != RING_TIMESTAMP_LO) return -EINVAL;
        put64(a + 8, rcs_timestamp());
        return 0; }
    case I915_QUERY: {                                  /* num_items, flags, items_ptr */
        uint32_t n = get32(a);
        if (get32(a + 4)) return -EINVAL;
        uint8_t *items = igd_array(mm, get64(a + 8), n, 24, &err);
        if (!items) return err;
        int r = 0;
        for (uint32_t i = 0; i < n && !r; i++) r = igd_query_item(mm, items + i * 24);
        if (!r) r = igd_out(mm, get64(a + 8), items, (size_t)n * 24);
        kmfree(items);
        return r; }
    case I915_PERF_OPEN: return -ENODEV;
    }
    return -EINVAL;
}

/* ------------------------------------------------------------ the core DRM ioctls and syncobjs */
static int igd_syncobj(struct igd_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    int err;
    switch (nr) {
    case 0xBF: {                                        /* CREATE: handle, flags */
        struct igd_so *s = igd_so_new(get32(a + 4) & 1);
        if (!s) return -ENOMEM;
        uint32_t h = igd_so_handle(d, s);
        if (!h) { igd_so_put(s); return -ENOMEM; }
        put32(a, h);
        return 0; }
    case 0xC0: {                                        /* DESTROY */
        uint32_t h = get32(a);
        struct igd_so *s = igd_so(d, h);
        if (!s) return -EINVAL;
        d->so[h - 1] = 0;
        igd_so_put(s);
        return 0; }
    case 0xC1: {                                        /* HANDLE_TO_FD: handle, flags, fd */
        struct igd_so *s = igd_so(d, get32(a));
        if (!s) return -EINVAL;
        struct igd_share *x = kzalloc(sizeof *x);
        if (!x) return -ENOMEM;
        if (get32(a + 4) & 1) {                         /* EXPORT_SYNC_FILE */
            if (!s->has) { kmfree(x); return -EINVAL; }
            x->kind = SH_FILE; x->seq = s->seq;
        } else { x->kind = SH_SYNC; x->so = s; s->refs++; }
        int fd = igd_share_fd(x, 0x80000u);
        if (fd < 0) return fd;
        put32(a + 8, (uint32_t)fd);
        return 0; }
    case 0xC2: {                                        /* FD_TO_HANDLE */
        uint32_t h = get32(a), fl = get32(a + 4);
        struct igd_share *x = igd_share_of((int)(int32_t)get32(a + 8));
        if (!x) return -EINVAL;
        if (fl & 1) {
            struct igd_so *s = igd_so(d, h);
            if (!s || x->kind != SH_FILE) return -EINVAL;
            return igd_so_add(s, 0, x->seq);
        }
        if (x->kind != SH_SYNC) return -EINVAL;
        x->so->refs++;
        h = igd_so_handle(d, x->so);
        if (!h) { igd_so_put(x->so); return -ENOMEM; }
        put32(a, h);
        return 0; }
    case 0xC3: case 0xCA: {                             /* WAIT / TIMELINE_WAIT */
        int tl = nr == 0xCA;
        uint64_t hp = get64(a), pp = tl ? get64(a + 8) : 0;
        int64_t to = (int64_t)get64(a + (tl ? 16 : 8));
        uint32_t cnt = get32(a + (tl ? 24 : 16)), fl = get32(a + (tl ? 28 : 20));
        uint32_t *hs = igd_array(mm, hp, cnt, 4, &err);
        if (!hs) return err;
        uint64_t *pts = tl ? igd_array(mm, pp, cnt, 8, &err) : 0;
        if (tl && !pts) { kmfree(hs); return err; }
        uint64_t *sq = kmalloc((cnt ? cnt : 1) * 8);
        int r = sq ? 0 : -ENOMEM;
        uint32_t first = 0;
        for (;;) {
            uint32_t missing = 0, anydone = 0;
            for (uint32_t i = 0; i < cnt && !r; i++) {
                struct igd_so *s = igd_so(d, hs[i]);
                if (!s) { r = -EINVAL; break; }
                uint64_t p = tl ? pts[i] : 0;
                if ((fl & 4) && p && igd_so_last(s) >= p) { sq[i] = 0; continue; }     /* WAIT_AVAILABLE */
                if (igd_so_fence(s, p, &sq[i])) { missing++; sq[i] = ~0ull; }
                else if (igd_done(sq[i])) { if (!anydone) first = i; anydone++; }
            }
            if (r) break;
            if (!(fl & 1) && anydone) break;            /* any of them */
            if (!missing) break;
            if (!(fl & 2)) { r = -EINVAL; break; }      /* not submitted and no WAIT_FOR_SUBMIT */
            if ((int64_t)clock_ns() >= to) { r = -ETIME; break; }
            task_yield();
        }
        if (!r && (fl & 1)) {                           /* all of them */
            for (uint32_t i = 0; i < cnt && !r; i++) {
                uint64_t now = clock_ns();
                r = igd_wait_seq(sq[i], (int64_t)now >= to ? 0 : (uint64_t)to);
            }
        } else if (!r && !(fl & 1)) {
            int any = 0;
            for (uint32_t i = 0; i < cnt; i++) if (sq[i] != ~0ull && igd_done(sq[i])) { any = 1; first = i; break; }
            if (!any) {                                 /* the oldest one: jobs end in order */
                uint64_t lo = ~0ull;
                for (uint32_t i = 0; i < cnt; i++) if (sq[i] < lo) { lo = sq[i]; first = i; }
                r = igd_wait_seq(lo, (int64_t)clock_ns() >= to ? 0 : (uint64_t)to);
            } else igd_retire();
        }
        kmfree(hs); kmfree(pts); kmfree(sq);
        if (!r) put32(a + (tl ? 32 : 24), first);
        return r; }
    case 0xC4: case 0xC5: {                             /* RESET / SIGNAL: handles, count */
        uint32_t cnt = get32(a + 8);
        uint32_t *hs = igd_array(mm, get64(a), cnt, 4, &err);
        if (!hs) return err;
        int r = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            struct igd_so *s = igd_so(d, hs[i]);
            if (!s) { r = -EINVAL; break; }
            if (nr == 0xC4) s->has = 0;
            else { s->has = 1; s->seq = 0; }
        }
        kmfree(hs);
        return r; }
    case 0xCB: case 0xCD: {                             /* QUERY / TIMELINE_SIGNAL: handles, points, count, flags */
        uint64_t pp = get64(a + 8);
        uint32_t cnt = get32(a + 16), fl = get32(a + 20);
        uint32_t *hs = igd_array(mm, get64(a), cnt, 4, &err);
        if (!hs) return err;
        uint64_t *pts = igd_array(mm, pp, cnt, 8, &err);
        if (!pts) { kmfree(hs); return err; }
        int r = 0;
        for (uint32_t i = 0; i < cnt && !r; i++) {
            struct igd_so *s = igd_so(d, hs[i]);
            if (!s) { r = -EINVAL; break; }
            if (nr == 0xCB) { igd_so_gc(s); pts[i] = (fl & 1) ? igd_so_last(s) : s->done_point; }
            else r = igd_so_add(s, pts[i], 0);
        }
        if (!r && nr == 0xCB) r = igd_out(mm, pp, pts, cnt * 8);
        kmfree(hs); kmfree(pts);
        return r; }
    case 0xCC: {                                        /* TRANSFER: src, dst, src_point, dst_point, flags */
        struct igd_so *s = igd_so(d, get32(a)), *t = igd_so(d, get32(a + 4));
        if (!s || !t) return -EINVAL;
        uint64_t sq;
        if (igd_so_fence(s, get64(a + 8), &sq)) return -EINVAL;
        return igd_so_add(t, get64(a + 16), sq); }
    }
    return -EINVAL;
}

static int igd_core(struct igd_file *d, struct mm *mm, uint32_t nr, uint8_t *a)
{
    switch (nr) {
    case 0x00: {                                        /* VERSION */
        static const char name[] = "i915", date[] = "20201103", desc[] = "Intel Graphics (DeviOS)";
        const char *s[3] = { name, date, desc };
        uint32_t ver[3] = { 1, 6, 0 };
        memcpy(a, ver, 12);
        for (int i = 0; i < 3; i++) {
            uint64_t len = get64(a + 16 + i * 16), ptr = get64(a + 24 + i * 16), n = strlen(s[i]);
            if (ptr && len) { int r = igd_out(mm, ptr, s[i], len < n ? len : n); if (r) return r; }
            put64(a + 16 + i * 16, n);
        }
        return 0; }
    case 0x01: memset(a, 0, 16); return 0;              /* GET_UNIQUE */
    case 0x02: put32(a, 1); return 0;                   /* GET_MAGIC */
    case 0x05: {                                        /* GET_CLIENT */
        if (get32(a)) return -EINVAL;
        memset(a + 4, 0, 36);
        put32(a + 4, 1);
        put64(a + 8, (uint64_t)d->pid);
        return 0; }
    case 0x07: case 0x0d: case 0x11: return 0;          /* SET_VERSION, SET_CLIENT_CAP, AUTH_MAGIC */
    case 0x09: {                                        /* GEM_CLOSE */
        uint32_t h = get32(a);
        struct igd_bo *b = igd_bo(d, h);
        if (!b) return -EINVAL;
        d->bo[h - 1] = 0;
        igd_mem(d, b, 0);
        igd_bo_put(b);                                  /* a binding may hold it until the next job (igd_vm_sweep) */
        return 0; }
    case 0x0c: {                                        /* GET_CAP */
        uint64_t c = get64(a), v = 0;
        switch (c) {
        case 0x5: v = 3; break;                         /* PRIME import | export */
        case 0x6: v = 1; break;                         /* TIMESTAMP_MONOTONIC */
        case 0x13: case 0x14: v = 1; break;             /* SYNCOBJ, SYNCOBJ_TIMELINE */
        case 0x10: v = 1; break;                        /* ADDFB2_MODIFIERS */
        case 0x1: case 0x2: case 0x3: case 0x4: case 0x8: case 0x9: case 0x11: v = 0; break;
        default: return -EINVAL;
        }
        put64(a + 8, v);
        return 0; }
    case 0x2d: {                                        /* PRIME_HANDLE_TO_FD: handle, flags -> fd */
        struct igd_bo *b = igd_bo(d, get32(a));
        if (!b) return -ENOENT;
        struct igd_share *x = kzalloc(sizeof *x);
        if (!x) return -ENOMEM;
        b->refs++;
        x->kind = SH_BO; x->bo = b;
        b->exported = 1;
        int fd = igd_share_fd(x, get32(a + 4));
        if (fd < 0) return fd;
        put32(a + 8, (uint32_t)fd);
        return 0; }
    case 0x2e: {                                        /* PRIME_FD_TO_HANDLE */
        struct igd_share *x = igd_share_of((int)(int32_t)get32(a + 8));
        if (!x || x->kind != SH_BO) return -EINVAL;
        for (uint32_t i = 0; i < d->nbo; i++) if (d->bo[i] == x->bo) { put32(a, i + 1); return 0; }
        x->bo->refs++;
        uint32_t h = igd_bo_handle(d, x->bo);
        if (!h) { igd_bo_put(x->bo); return -ENOMEM; }
        igd_mem(d, x->bo, 1);
        put32(a, h);
        return 0; }
    }
    if (nr >= 0xBF && nr <= 0xCD) return igd_syncobj(d, mm, nr, a);
    return -EINVAL;
}

static const char *igd_name(uint32_t nr)
{
    switch (nr) {
    case 0x00: return "VERSION"; case 0x09: return "GEM_CLOSE"; case 0x0c: return "GET_CAP";
    case 0x2d: return "PRIME_HANDLE_TO_FD"; case 0x2e: return "PRIME_FD_TO_HANDLE";
    case DRM_CMD + I915_GETPARAM: return "I915_GETPARAM"; case DRM_CMD + I915_GEM_CREATE: return "GEM_CREATE";
    case DRM_CMD + I915_GEM_CREATE_EXT: return "GEM_CREATE_EXT"; case DRM_CMD + I915_GEM_MMAP_OFFSET: return "GEM_MMAP_OFFSET";
    case DRM_CMD + I915_GEM_EXECBUFFER2: return "GEM_EXECBUFFER2"; case DRM_CMD + I915_GEM_WAIT: return "GEM_WAIT";
    case DRM_CMD + I915_GEM_CONTEXT_CREATE: return "GEM_CONTEXT_CREATE"; case DRM_CMD + I915_GEM_CONTEXT_SETPARAM: return "CONTEXT_SETPARAM";
    case DRM_CMD + I915_GEM_CONTEXT_GETPARAM: return "CONTEXT_GETPARAM"; case DRM_CMD + I915_QUERY: return "I915_QUERY";
    case DRM_CMD + I915_GEM_USERPTR: return "GEM_USERPTR"; case DRM_CMD + I915_GEM_VM_CREATE: return "GEM_VM_CREATE";
    case DRM_CMD + I915_REG_READ: return "REG_READ"; case DRM_CMD + I915_GET_RESET_STATS: return "GET_RESET_STATS";
    case DRM_CMD + I915_GEM_BUSY: return "GEM_BUSY"; case DRM_CMD + I915_GEM_SET_TILING: return "SET_TILING";
    case DRM_CMD + I915_GEM_GET_TILING: return "GET_TILING"; case DRM_CMD + I915_GEM_SET_DOMAIN: return "SET_DOMAIN";
    case DRM_CMD + I915_GEM_GET_APERTURE: return "GET_APERTURE"; case DRM_CMD + I915_GEM_MADVISE: return "MADVISE";
    case DRM_CMD + I915_GEM_SET_CACHING: return "SET_CACHING"; case DRM_CMD + I915_PERF_OPEN: return "PERF_OPEN";
    case DRM_CMD + I915_GEM_PREAD: return "GEM_PREAD"; case DRM_CMD + I915_GEM_PWRITE: return "GEM_PWRITE";
    case DRM_CMD + I915_GEM_CONTEXT_DESTROY: return "CONTEXT_DESTROY"; case DRM_CMD + I915_GEM_VM_DESTROY: return "GEM_VM_DESTROY";
    case DRM_CMD + I915_GEM_SW_FINISH: return "SW_FINISH"; case DRM_CMD + I915_GEM_GET_CACHING: return "GET_CACHING";
    case 0xC0: return "SYNCOBJ_DESTROY"; case 0xC1: return "SYNCOBJ_HANDLE_TO_FD"; case 0xC2: return "SYNCOBJ_FD_TO_HANDLE";
    case 0xC4: return "SYNCOBJ_RESET"; case 0xC5: return "SYNCOBJ_SIGNAL"; case 0xCB: return "SYNCOBJ_QUERY";
    case 0xCC: return "SYNCOBJ_TRANSFER"; case 0xCD: return "SYNCOBJ_TIMELINE_SIGNAL"; case 0x05: return "GET_CLIENT";
    case 0xBF: return "SYNCOBJ_CREATE"; case 0xC3: return "SYNCOBJ_WAIT"; case 0xCA: return "SYNCOBJ_TIMELINE_WAIT";
    }
    return "?";
}

static int igd_ioctl(struct igd_file *d, const struct vfs_linux_ioctl *li)
{
    uint32_t req = li->req, nr = IOC_NR(req), sz = IOC_SIZE(req), dir = IOC_DIR(req);
    if (IOC_TYPE(req) != 'd') return -ENOTTY;
    uint8_t a[512] __attribute__((aligned(8)));
    memset(a, 0, sizeof a);
    if (sz > sizeof a) return -EINVAL;
    int r = (dir & 1) ? igd_in(li->mm, a, li->arg, sz) : 0;
    uint64_t in[3];
    memcpy(in, a, sizeof in);
    if (!r) {
        if (nr >= DRM_CMD && nr < 0xA0) r = igd_i915(d, li->mm, nr - DRM_CMD, a, (dir & 2) != 0);
        else r = igd_core(d, li->mm, nr, a);
    }
    if (!r && (dir & 2)) r = igd_out(li->mm, li->arg, a, sz);
    igd_calls++;
    if (r) igd_errors++;
    static int lim = -1;
    if (lim < 0) lim = ig_flag("drmlog", 2);
    if (d->logged[nr] < (uint32_t)lim || (r && r != -ETIME && r != -EINVAL && d->logged[nr] < 12)) {
        d->logged[nr]++;
        ii("drm: pid %d %s %s: %d (in %llx %llx %llx)", d->pid, d->render ? "renderD128" : "card0", igd_name(nr), r,
           (unsigned long long)in[0], (unsigned long long)in[1], (unsigned long long)in[2]);
    }
    return r;
}

/* ------------------------------------------------------------ the start of the engine, its guard */
static int igd_file_there(const char *p) { struct vfs_stat st; return vfs_stat(p, &st) == 0; }

/* the engine's first jobs (step 2 of the plan): a PPGTT of our own, a batch that stores four numbers through it
 * (MI_STORE_DWORD_IMM) and ends, its fence; then whether the CPU's caches see what the engine wrote: two of the
 * words sit in a line the CPU had written (dirty in its caches), two in a line it had read (clean).
 * 0 = the engine ran the batch (igd_coherent set), -1 = it did not (the log says why) */
static uint32_t igd_check_us;
static int igd_check(void)
{
    int err, ret = -1;
    struct igd_vm *v = igd_vm_new();
    struct igd_bo *bb = igd_bo_new(4096, &err), *tb = igd_bo_new(4096, &err);
    struct rcs_ctx *c = 0;
    const uint64_t bva = 0x100000ull, tva = 0x7FFF00200000ull;     /* low, and near the top of the 47-bit half */
    if (!v || !bb || !tb) { ii("drm: check: no memory"); goto out; }
    if (igd_bind(v, bb, bva) || igd_bind(v, tb, tva)) { ii("drm: check: the PPGTT could not take the buffers"); goto out; }
    volatile uint32_t *t = (volatile uint32_t *)(uintptr_t)tb->pages[0];
    for (int i = 0; i < 16; i++) t[i] = 0x11111111u;                /* line 0: written by the CPU, dirty */
    uint32_t sum = 0;
    for (int i = 16; i < 32; i++) sum += t[i];                       /* line 1: read by the CPU, clean (zeroes) */
    uint32_t *b = (uint32_t *)(uintptr_t)bb->pages[0];
    static const uint32_t at[4] = { 0, 8, 16, 24 }, val[4] = { 0xC0FFEE01u, 0xC0FFEE02u, 0xC0FFEE03u, 0xC0FFEE04u };
    int n = 0;
    for (int i = 0; i < 4; i++) {
        uint64_t a = tva + at[i] * 4;
        b[n++] = MI_STORE_DW_IMM;
        b[n++] = (uint32_t)a;
        b[n++] = (uint32_t)(a >> 32);
        b[n++] = val[i];
    }
    b[n++] = MI_BB_END;
    b[n++] = MI_NOOP;
    igd_flush(b, 4096);
    __asm__ volatile ("mfence" ::: "memory");
    if (!(c = rcs_ctx_new(v->pml4, &err))) { ii("drm: check: no context (%d)", err); goto out; }
    uint64_t seq = 0, t0 = clock_us();
    int r = rcs_submit(c, bva, &seq);
    if (!r) r = rcs_wait(seq, clock_us() + 2000000ull);
    igd_check_us = (uint32_t)(clock_us() - t0);
    if (r) {
        ii("drm: check: the batch did not finish (%d) in %u us: head %08x tail %08x acthd %08x ipehr %08x eir %08x csb %08x gfx_mode %08x",
           r, igd_check_us, rd(RING_HEAD(RCS)), rd(RING_TAIL(RCS)), rd(RING_ACTHD(RCS)), rd(RING_IPEHR(RCS)), rd(RING_EIR(RCS)),
           rd(RING_CSB_PTR(RCS)), rd(RING_MODE(RCS)));
        goto out;
    }
    int seen = 0;
    for (int i = 0; i < 4; i++) seen += t[at[i]] == val[i];
    igd_flush((const void *)t, 128);
    int mem = 0;
    for (int i = 0; i < 4; i++) mem += t[at[i]] == val[i];
    if (!mem) {
        ii("drm: check: the fence came (job %llu, %u us) but the batch's stores are not in memory (%08x %08x %08x %08x)",
           (unsigned long long)seq, igd_check_us, t[0], t[8], t[16], t[24]);
        goto out;
    }
    igd_coherent = seen == 4 && !ig_flag("drmflush", 0);
    ii("drm: check: a batch through the PPGTT ran and its fence came in %u us (job %llu); coherency: the CPU's caches %s what the engine writes (%d of 4 words, %d after a flush)%s",
       igd_check_us, (unsigned long long)seq, seen == 4 ? "see" : "do NOT see", seen, mem,
       igd_coherent ? "" : ": mapped buffers are written back before a job and dropped after one that wrote them");
    (void)sum;
    ret = 0;
out:
    if (c) rcs_ctx_free(c);
    igd_vm_put(v);
    igd_bo_put(bb);
    igd_bo_put(tb);
    return ret;
}

/* the golden context (i915's __engines_record_defaults with intel_renderstate.c):  The batch
 * runs from our own PPGTT, its relocations pointing there (i915 runs it from the GGTT with its own PPGTT empty: the same
 * commands, none privileged).  intel.golden=0: not made.  0, or -1 (contexts start as before) */
static int igd_golden(void)
{
    if (!ig_flag("golden", 1)) return -1;
    int err, ret = -1;
    struct igd_vm *v = igd_vm_new();
    struct igd_bo *bb = igd_bo_new(4096, &err);
    struct rcs_ctx *c = 0;
    const uint64_t bva = 0x100000ull;
    if (!v || !bb || igd_bind(v, bb, bva)) { ii("drm: golden context: no memory"); goto out; }
    uint32_t *d = (uint32_t *)(uintptr_t)bb->pages[0];
    unsigned ri = 0, n = sizeof ig_null_batch / 4;
    for (unsigned i = 0; i < n; i++) {
        uint32_t w = ig_null_batch[i];
        if (ri < IG_NULL_NRELOCS && i * 4 == ig_null_relocs[ri]) {
            if (i + 1 >= n || ig_null_batch[i + 1]) { ii("drm: golden context: relocation %u is not a 64-bit address", ri); goto out; }
            uint64_t a = w + bva;
            d[i] = (uint32_t)a;
            d[++i] = (uint32_t)(a >> 32);
            ri++;
            continue;
        }
        d[i] = w;
    }
    if (ri != IG_NULL_NRELOCS) { ii("drm: golden context: only %u of %d relocations", ri, IG_NULL_NRELOCS); goto out; }
    igd_flush(d, 4096);
    __asm__ volatile ("mfence" ::: "memory");
    int gold_was = R.gold_ok;
    R.gold_ok = 0;                                      /* this one starts empty, as i915's does */
    c = rcs_ctx_new(v->pml4, &err);
    R.gold_ok = gold_was;
    if (!c) { ii("drm: golden context: no context (%d)", err); goto out; }
    uint64_t seq = 0, t0 = clock_us();
    int r = rcs_submit(c, bva, &seq);
    if (!r) r = rcs_wait(seq, clock_us() + 2000000ull);
    if (!r) r = rcs_wait_idle();                        /* idle: the engine saved the context */
    if (r || c->lost) { ii("drm: golden context: the null render state did not finish (%d): contexts start empty", r); goto out; }
    if (rcs_gold_take(c)) goto out;
    ii("drm: golden context: gen9's null render state ran in %u us; new contexts start from its image",
       (unsigned)(clock_us() - t0));
    ret = 0;
out:
    if (c) rcs_ctx_free(c);
    igd_vm_put(v);
    igd_bo_put(bb);
    return ret;
}

/* i915's intel_sseu_make_rpcs for gen9: "render power gating can leave slice/subslice/EU in a partially enabled state;
 * we must make an explicit request through RPCS for full enablement": every slice when there are more than one, and
 * min = max = 8 EUs per subslice (gen9's max_eus_per_subslice) when a subslice has more than 2 */
static uint32_t igd_rpcs(void)
{
    uint32_t r = 0, slices = (uint32_t)__builtin_popcount(igd_slice_mask);
    uint32_t ss = (uint32_t)(__builtin_popcount(igd_ss_mask[0]) + __builtin_popcount(igd_ss_mask[1]) + __builtin_popcount(igd_ss_mask[2]));
    if (slices > 1) r |= (1u << 31) | (1u << 18) | ((slices & 7u) << 15);
    if (ss && ((uint32_t)igd_eus() + ss - 1) / ss > 2) r |= (1u << 31) | (8u << 4) | 8u;
    return r;
}

static int igd_engine_start(void)
{
    if (igd_engine_up) return 0;
    R.rpcs = igd_rpcs();
    if (!igd_try_marked) { vfs_write_all(IGD_TRY_FILE, "starting\n", 9); igd_try_marked = 1; }
    if (rcs_start()) { ii("drm: the render engine did not start: %s", R.why ? R.why : "?"); return -ENODEV; }
    igd_engine_up = 1;
    if (igd_check()) {
        ii("drm: the first job on the render engine failed: the engine is stopped, programs draw with the CPU (%s stays: the next start offers no /dev/dri)", IGD_TRY_FILE);
        igd_engine_up = 0;
        rcs_stop();
        return -ENODEV;
    }
    igd_golden();
    return 0;
}

/* ------------------------------------------------------------ the device nodes */
static void *igd_open(void *ctx, int flags, int *err)
{
    (void)flags;
    if (!igd_on || igd_failed) { *err = -ENODEV; return 0; }
    struct proc *me = proc_cur();
    const char *nm = me ? proc_name(me) : "";
    if ((*err = dri_may_open(&igd_card, nm))) return 0;     /* gl.conf keeps it on the CPU (gpudri.c) */
    if ((*err = igd_engine_start())) { igd_failed = 1; return 0; }
    struct igd_file *d = kzalloc(sizeof *d);
    if (!d) { *err = -ENOMEM; return 0; }
    d->render = ctx != 0;
    d->pid = p_getpid();
    d->vm[1] = igd_vm_new();
    if (d->vm[1]) d->ctx[0] = igd_ctx_new(d);
    if (!d->vm[1] || !d->ctx[0]) { igd_vm_put(d->vm[1]); kmfree(d->ctx[0]); kmfree(d); *err = -ENOMEM; return 0; }
    ii("drm: pid %d (%s) opened %s (its own PPGTT)", d->pid, nm, d->render ? "/dev/dri/renderD128" : "/dev/dri/card0");
    mod_get(ig_self);
    igd_files++;
    return d;
}

static void igd_close(void *ctx)
{
    struct igd_file *d = ctx;
    if (R.on && R.seq_sub) rcs_wait(R.seq_sub, clock_us() + 5000000ull);   /* nothing of it runs while its memory goes */
    igd_retire();
    for (uint32_t i = 0; i < IGD_NCTX; i++) igd_ctx_free(d->ctx[i]);
    for (uint32_t i = 0; i < IGD_NVM; i++) igd_vm_put(d->vm[i]);
    for (uint32_t i = 0; i < d->nbo; i++) if (d->bo[i]) igd_bo_put(d->bo[i]);
    for (uint32_t i = 0; i < d->nso; i++) if (d->so[i]) igd_so_put(d->so[i]);
    kmfree(d->bo);
    kmfree(d->so);
    ii("drm: pid %d closed its DRM file (%u jobs, at most %llu MiB of buffers; %u ioctls so far, %u refused)",
       d->pid, d->jobs, (unsigned long long)(d->peak >> 20), igd_calls, igd_errors);
    kmfree(d);
    igd_files--;
    if (igd_try_marked && igd_first_job_us && clock_us() - igd_first_job_us > 5000000ull) {
        vfs_unlink(IGD_TRY_FILE);
        igd_try_marked = 0;
    }
    mod_put(ig_self);
}

static int igd_dev_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct igd_file *d = ctx;
    if (req == VFS_IOC_LINUX) return igd_ioctl(d, arg);
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        struct igd_bo *b = igd_bo(d, (uint32_t)(m->off >> 32));
        if (!b) { m->err = -EINVAL; return 0; }
        uint32_t type = (uint32_t)(m->off >> 24) & 0xFF;
        return igd_bo_mmap(b, m, m->off & 0xFFFFFFull, type != 2);   /* WB cached, the rest write-combined */
    }
    return -ENOTTY;
}

static const struct vfs_node_ops igd_dev_ops = { .ioctl = igd_dev_ioctl, .close = igd_close, .open_priv = igd_open };

/* the fuses: slices, subslices, EUs (i915's gen9_sseu_info_init); a CFL GT2's 1 x 3 x 8 when they read as nothing */
static void igd_fuses(void)
{
    uint32_t f2 = rd(0x9120);                           /* GEN8_FUSE2: slice enable 27:25, subslice disable 23:20 */
    uint32_t s_en = (f2 >> 25) & 7, ss_dis = (f2 >> 20) & 0xF;
    if (!s_en || f2 == 0xFFFFFFFFu) return;
    igd_slice_mask = s_en;
    for (uint32_t sl = 0; sl < 3; sl++) {
        igd_ss_mask[sl] = igd_eu_mask[sl] = 0;
        if (!(s_en & (1u << sl))) continue;
        igd_ss_mask[sl] = ~ss_dis & 0xFu;
        uint32_t dis = rd(0x9134 + sl * 4);             /* GEN9_EU_DISABLE(slice): a byte per subslice */
        for (uint32_t ss = 0; ss < 4; ss++)
            if (igd_ss_mask[sl] & (1u << ss)) igd_eu_mask[sl] |= (~(dis >> (ss * 8)) & 0xFFu) << (ss * 8);
    }
}

static int igd_switched;
/* what the switch and this driver's own reasons allow now: 1 offer /dev/dri, 0 not (why: the reason) */
static int igd_allowed(const char **why)
{
    int mode = dri_mode(&igd_card);
    if (mode == DRI_SOFTWARE) { *why = "gl.conf: software (or another card)"; return 0; }
    if (mode == DRI_FORCE && !strcmp(dri_driver, "intel")) return 1;     /* this card's own word: always */
    if (!igd_switched && !ig_flag("drm", 0) && !igd_file_there(IGD_ON_FILE)) {
        *why = "new and not switched on (intel.drm=1, " IGD_ON_FILE ", or gl.conf driver = intel)";
        return 0;
    }
    /* a try file of an earlier start (not this start's own, which stays until a program's jobs ran) */
    if (mode == DRI_AUTO && !igd_try_marked && igd_file_there(IGD_TRY_FILE) && !ig_flag("drmforce", 0)) {
        *why = "the engine's last start did not finish its first jobs (" IGD_TRY_FILE "; `gpu use intel` or removing it tries again)";
        return 0;
    }
    return 1;
}

static const char *igd_why = "not started";
static int igd_apply(int asked)
{
    if (asked) {                                        /* the owner set gl.conf just now: what went wrong before is forgotten */
        if (igd_file_there(IGD_TRY_FILE) && !igd_try_marked) vfs_unlink(IGD_TRY_FILE);
        if (!igd_engine_up) igd_failed = 0;
    }
    if (!igd_allowed(&igd_why)) {
        if (igd_card.minor >= 0) { dri_nodes_off(&igd_card); ii("drm: /dev/dri taken away: %s", igd_why); }
        igd_on = 0;
        return 0;
    }
    if (igd_card.minor >= 0) { igd_on = 1; return 0; }
    int r = dri_nodes_on(&igd_card);
    if (r) { igd_why = "the device nodes could not be made"; ii("drm: the device nodes could not be made (%d)", r); return r; }
    igd_on = 1;
    igd_why = "";
    ii("drm: /dev/dri/card%d and /dev/dri/renderD%d up: i915 1.6 for Mesa (slices %x, subslices %x, %d EUs); the render engine starts with the first program",
       igd_card.minor, 128 + igd_card.minor, igd_slice_mask, igd_ss_mask[0], igd_eus());
    return 0;
}

static void igd_status(void (*out)(const char *line))
{
    char l[240];
    if (igd_failed) out("the render engine did not start or its first job failed: programs draw with the CPU (/proc/intelgfx says why)");
    else if (!igd_on) { ksnprintf(l, sizeof l, "off: %s", igd_why); out(l); }
    else if (!igd_engine_up) out("the render engine starts with the first program");
    else {
        ksnprintf(l, sizeof l, "the render engine runs: %d DRM files open, jobs %llu, %u hangs, %u resets; the CPU's caches %s its writes",
                  igd_files, (unsigned long long)R.seq_sub, R.hangs, R.resets, igd_coherent ? "see" : "do not see (flushes)");
        out(l);
    }
}

/* the card (at the end of the stages: the add-on works) and its nodes when the switch allows */
static int igd_start(void)
{
    static int render = 1;
    if (igd_registered) return igd_apply(0);
    static char name[48];
    ksnprintf(name, sizeof name, "Intel UHD Graphics (%04x)", g.pd ? g.pd->device : 0);
    igd_card.driver = "i915";
    igd_card.word = "intel";
    igd_card.name = name;
    igd_card.pd = g.pd;
    igd_card.ops = &igd_dev_ops;
    igd_card.ctx_primary = 0;
    igd_card.ctx_render = &render;
    igd_card.status = igd_status;
    igd_card.apply = igd_apply;
    igd_card.minor = -1;
    igd_card.slot = -1;
    if (rcs_fw_get()) { rcs_fw_put(); ii("drm: off: no forcewake for the render domain"); return -1; }
    igd_fuses();
    if (!R.on) rcs_fw_put();                            /* the engine takes it again when it starts */
    if (!igd_share_on) {                                /* the hidden node for dma-bufs, syncobjs, sync_files */
        for (int k = 0; k < DRI_MAX && !igd_share_on; k++) {
            if (k) ksnprintf(igd_share_path, sizeof igd_share_path, DRI_SHARE "%d", k);
            else strlcpy(igd_share_path, DRI_SHARE, sizeof igd_share_path);
            if (!vfs_synth_node_mod(igd_share_path, S_IFCHR | 0666, 0, &igd_share_ops, 0, ig_self)) igd_share_on = 1;
        }
        if (!igd_share_on) { igd_share_path[0] = 0; ii("drm: off: no hidden share node could be made"); return -1; }
    }
    if (dri_register(&igd_card, ig_self) == 0) igd_registered = 1;
    int r = igd_apply(0);
    if (!igd_on) ii("drm: no /dev/dri: %s", igd_why);
    return r;
}

static void igd_stop(void)
{
    dri_nodes_off(&igd_card);
    igd_on = 0;
    if (igd_registered) dri_unregister(&igd_card);
    igd_registered = 0;
    if (igd_share_on) vfs_synth_remove(igd_share_path);
    igd_share_on = 0;
    igd_share_path[0] = 0;
    igd_retire();
    rcs_stop();
    igd_engine_up = 0;
    if (!igd_files) igd_scratch_free();
}

/* intelinfo drm: the interface's state; drm on: /dev/dri now (this start only); drm check: the engine's first job
 * again (a fence test through a PPGTT of its own), with what the log says */
static int igd_cmd(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "on")) {        /* this start only: as intel.drm=1 */
        igd_switched = 1;
        igd_start();
        if (!igd_on) { p_printf("intel-drm: no /dev/dri: %s\n", igd_why); return 1; }
        p_printf("intel-drm: /dev/dri/card%d and renderD%d are up\n", igd_card.minor, 128 + igd_card.minor);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "regs")) {      /* the workaround registers and the engine's, read back */
        static const struct { const char *n; uint32_t r; } rl[] = {
            { "GAM_ECOCHK", 0x4090 }, { "MMCD_MISC_CTRL", 0x4DDC }, { "UCGCTL4", 0x940C }, { "GAMT_ECO_RW_IA", 0x4AB0 },
            { "FF_SLICE_CS_CHICKEN1", 0x20E0 }, { "GARBCNTL", 0xB004 }, { "CSFE_CHICKEN1", 0x20D4 }, { "SCRATCH1", 0xB11C },
            { "L3SQCREG4", 0xB118 }, { "SCRATCH_LNCF1", 0xB008 }, { "COMMON_SLICE_CHICKEN2", 0x7014 },
            { "HALF_SLICE_CHICKEN7", 0xE194 }, { "ROW_CHICKEN", 0xE4F0 }, { "CACHE_MODE_0", 0x7000 }, { "CACHE_MODE_1", 0x7004 },
            { "HALF_SLICE_CHICKEN5", 0xE188 }, { "HDC_CHICKEN0", 0x7300 }, { "HALF_SLICE_CHICKEN3", 0xE184 },
            { "HALF_SLICE_CHICKEN2", 0xE180 }, { "CS_CHICKEN1", 0x2580 }, { "HALF_SLICE_CHICKEN1", 0xE100 },
            { "FF_SLICE_CHICKEN", 0x2088 }, { "3D_CHICKEN3", 0x2090 }, { "L3CNTLREG", 0x7034 }, { "SLICE_ECO_CHICKEN0", 0x7308 },
            { "GFX_MODE", 0x229C }, { "MI_MODE", 0x209C }, { "PPAT_LO", 0x40E0 }, { "PPAT_HI", 0x40E4 }, { "MOCS0", 0xC800 },
            { "MOCS1", 0xC804 }, { "MOCS2", 0xC808 }, { "LNCFCMOCS0", 0xB020 }, { "LNCFCMOCS1", 0xB024 }, { "R_PWR_CLK_STATE", 0x20C8 }, { "INSTDONE", 0x206C },
            { "ACTHD", 0x2074 }, { "EIR", 0x20B0 }, { "ERROR_GEN6", 0x40A0 }, { "FAULT_REG", 0x4094 },
        };
        if (!R.on) { p_printf("intel-drm: the render engine is off\n"); return 1; }
        for (size_t i = 0; i < sizeof rl / sizeof *rl; i++) p_printf("%-22s %06x %08x\n", rl[i].n, rl[i].r, rd(rl[i].r));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "reset")) {     /* the engine reset as after a hang, nothing lost */
        int r = rcs_force_reset();
        p_printf("intel-drm: render engine reset: %s\n", r ? "FAILED" : "done");
        return r ? 1 : 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "set")) {       /* intel.KEY=VAL until the module goes (the newest wins) */
        char t[sizeof ig_fcmd];
        if (strncmp(argv[2], "intel.", 6) || !strchr(argv[2], '=') || strlen(argv[2]) + 2 + strlen(ig_fcmd) >= sizeof t) {
            p_printf("intel-drm: set intel.KEY=VALUE (and room for it)\n");
            return 1;
        }
        ksnprintf(t, sizeof t, "%s %s", argv[2], ig_fcmd);
        strlcpy(ig_fcmd, t, sizeof ig_fcmd);
        p_printf("intel-drm: %s (the command line still comes first)\n", argv[2]);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "check")) {
        if (!g.pd) { p_printf("intel-drm: no Intel graphics here\n"); return 1; }
        if (!R.on && igd_engine_start()) { p_printf("intel-drm: the render engine did not start: %s\n", R.why ? R.why : "?"); return 1; }
        if (igd_engine_up && igd_check()) { p_printf("intel-drm: check FAILED (/proc/intelgfx has the registers)\n"); return 1; }
        p_printf("intel-drm: check passed: a batch through a PPGTT of its own ran in %u us; the CPU's caches %s the engine's writes\n",
                 igd_check_us, igd_coherent ? "see" : "do not see (flushes)");
        return 0;
    }
    p_printf("intel-drm: %s; engine %s; %d DRM files open; %u ioctls (%u refused); jobs %llu sent, %llu done, %u hangs, %u resets, %u TLB invalidations; golden context %s; RPCS %08x\n",
             igd_on ? "/dev/dri up" : igd_why,
             R.on ? "on" : "off", igd_files, igd_calls, igd_errors, (unsigned long long)R.seq_sub, (unsigned long long)R.seq_done,
             R.hangs, R.resets, R.tlb_invs, R.gold_ok ? "yes" : "no", R.rpcs);
    if (igd_coherent >= 0) p_printf("intel-drm: coherency: the CPU's caches %s what the engine writes\n", igd_coherent ? "see" : "do NOT see");
    return 0;
}
