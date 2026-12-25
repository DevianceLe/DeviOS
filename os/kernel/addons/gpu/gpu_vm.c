/* gpu_vm.c -- GPU memory for DeviOS's amdgpu interface (gpu_drm.c).
 *
 * Buffers (struct vm_bo):
 *   VRAM the carve-out from 64 MiB to the firmware's reserve (below: the display, the engines and
 *   gpu_gfx.c's rings): whole 4 KiB pages, first fit in a bitmap, contiguous.
 *         The CPU reaches them at g.fb_phys + offset (programs: write-combining); the GPU's page
 *         tables hold the same system physical address (Raven's MC_VM_FB_OFFSET).
 *   GTT   frames of the program pool (pm_alloc), one per page, not contiguous; PTEs SYSTEM|SNOOPED.
 *         They have no owner, so the swapper never takes them; a program mapping holds a reference.
 * VMs (struct vm_space): one per open DRM file.  GFX9's 4 levels (PDB2 VA 47:39, PDB1 38:30,
 *   PDB0 29:21, PTB 20:12), each table a VRAM page; the root's address | VALID is the VMID's
 *   PAGE_TABLE_BASE.  Tables stay until the VM goes.  The GPU sees VA & 0xffffffffffff.
 * VMIDs 1-15: lent to a VM for its jobs; a VM keeps its VMID until another VM needs one and it
 *   is the least recently used idle one.  gpu_gfx_submit flushes a VMID whose root changed.
 * No eviction: a full heap fails the allocation (-ENOMEM); gpu_drm.c then takes GTT, as Mesa asks for either.
 * Frees wait for the GPU: a buffer or VM let go of returns its memory once every job submitted
 *   before that point has finished (vm_reap, run by gpu_drm.c's ioctls).
 * Everything here runs on CPU 0's cooperative tasks (the DRM ioctls run there): no locks. */
#include "gpu_int.h"
#include "uproc.h"
#include "task.h"

#define VM_HEAP_START   0x4000000ull            /* 64 MiB */
#define VM_GPU_MASK     0x0000FFFFFFFFFFFFull   /* the hardware's 48 bits (the VA hole removed) */
#define PTE_V           (1ull << 0)
#define PTE_SYS         (1ull << 1)
#define PTE_SNOOP       (1ull << 2)
#define PTE_X           (1ull << 4)
#define PTE_R           (1ull << 5)
#define PTE_W           (1ull << 6)
#define PTE_PRT         (1ull << 51)
#define PTE_MTYPE(m)    ((uint64_t)(m) << 57)
#define PTE_FRAG(n)     ((uint64_t)(n) << 7)    /* 2^n pages in a row behind 2^n aligned entries */
#define PTE_ADDR_MASK   0x0000FFFFFFFFF000ull

static uint8_t *vm_bits;                        /* one bit per heap page: 1 = in use */
static uint64_t vm_heap_pages, vm_heap_used, vm_gtt_used, vm_hint;
static int vm_ready;
static struct vm_space *vm_owner[16];           /* VMID -> its VM (1-15) */
static uint64_t vm_clock;

struct vm_dead {                                /* memory waiting for the GPU */
    uint64_t after[GPU_NRINGS];                 /* free once each ring passed these fences */
    struct vm_bo *bo;
    struct vm_space *vs;
    struct vm_dead *next;
};
static struct vm_dead *vm_dead_list;

/* a reload with state (amdgpu.c): the heap and the VMIDs follow the running rings */
struct vm_saved {
    uint8_t *bits;
    uint64_t heap_pages, heap_used, gtt_used, hint, clock;
    int ready;
    struct vm_space *owner[16];
    struct vm_dead *dead;
};
static void vm_save(struct vm_saved *s)
{
    s->bits = vm_bits; s->heap_pages = vm_heap_pages; s->heap_used = vm_heap_used; s->gtt_used = vm_gtt_used;
    s->hint = vm_hint; s->clock = vm_clock; s->ready = vm_ready; s->dead = vm_dead_list;
    memcpy(s->owner, vm_owner, sizeof vm_owner);
}
static void vm_load(const struct vm_saved *s)
{
    vm_bits = s->bits; vm_heap_pages = s->heap_pages; vm_heap_used = s->heap_used; vm_gtt_used = s->gtt_used;
    vm_hint = s->hint; vm_clock = s->clock; vm_ready = s->ready; vm_dead_list = s->dead;
    memcpy(vm_owner, s->owner, sizeof vm_owner);
}

/* ------------------------------------------------------------ the VRAM heap */
int gpu_vm_init(void)
{
    if (vm_ready) return 0;
    uint64_t end = (uint64_t)g.vram_mb << 20;
    uint64_t fw = (uint64_t)g.vram_fw_start_kb << 10;
    if (g.vram_fw_kb && fw > VM_HEAP_START && fw < end) end = fw;
    if (end <= VM_HEAP_START + (16ull << 20)) { gi("vm: VRAM too small for a heap (%u MiB)", g.vram_mb); return -1; }
    vm_heap_pages = (end - VM_HEAP_START) >> 12;
    vm_bits = kzalloc((size_t)(vm_heap_pages + 7) / 8);
    if (!vm_bits) return -1;
    vm_ready = 1;
    gi("vm: VRAM heap %llu MiB at VRAM %llu MiB (%llu pages), GTT from the program pool, VMIDs 1-15",
       (unsigned long long)(vm_heap_pages >> 8), (unsigned long long)(VM_HEAP_START >> 20),
       (unsigned long long)vm_heap_pages);
    return 0;
}

static int vm_bit(uint64_t i) { return (vm_bits[i >> 3] >> (i & 7)) & 1; }
static void vm_set(uint64_t i, int on) { if (on) vm_bits[i >> 3] |= (uint8_t)(1u << (i & 7)); else vm_bits[i >> 3] &= (uint8_t)~(1u << (i & 7)); }

/* n contiguous pages aligned to al pages: the VRAM offset, or 0 */
static uint64_t vm_vram_alloc(uint64_t n, uint64_t al)
{
    if (!n || n > vm_heap_pages - vm_heap_used) return 0;
    if (!al) al = 1;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t i = pass ? 0 : vm_hint;
        i = (i + al - 1) / al * al;
        while (i + n <= vm_heap_pages) {
            uint64_t j = 0;
            while (j < n && !vm_bit(i + j)) j++;
            if (j == n) {
                for (j = 0; j < n; j++) vm_set(i + j, 1);
                vm_heap_used += n;
                vm_hint = i + n;
                return VM_HEAP_START + (i << 12);
            }
            i = (i + j + 1 + al - 1) / al * al;
        }
    }
    return 0;
}

static void vm_vram_free(uint64_t off, uint64_t n)
{
    uint64_t i = (off - VM_HEAP_START) >> 12;
    for (uint64_t j = 0; j < n; j++) vm_set(i + j, 0);
    vm_heap_used -= n;
    if (i < vm_hint) vm_hint = i;
}

static int vm_leak;                             /* gpu_hang.c gave up on the engine: nothing it may
                                                 * still write to goes back to the system */
static uint64_t vm_last_fill;                   /* the newest fill on the gfx ring */

static void vm_zero(uint64_t off, uint64_t bytes)
{
    volatile uint64_t *p = (volatile uint64_t *)gpu_vptr(off);
    for (uint64_t i = 0; i < bytes / 8; i++) p[i] = 0;
}

void gpu_vm_stats(struct gpu_vm_stats *s)
{
    uint64_t total, fr, used;
    pm_stats(&total, &fr, &used);
    s->vram_total = vm_heap_pages << 12;
    s->vram_used = vm_heap_used << 12;
    s->gtt_total = (pm_limit_pages() / 2) << 12;    /* programs keep the other half */
    s->gtt_used = vm_gtt_used << 12;
}

/* ------------------------------------------------------------ buffers */
struct vm_bo *gpu_bo_new(uint64_t size, uint32_t domain, uint32_t flags, uint64_t align, int *err)
{
    *err = -EINVAL;
    if (!vm_ready || !size || size > (1ull << 36) || (domain != GPU_DOM_VRAM && domain != GPU_DOM_GTT)) return 0;
    size = (size + 0xFFFu) & ~0xFFFull;
    uint64_t n = size >> 12;
    struct vm_bo *b = kzalloc(sizeof *b);
    *err = -ENOMEM;
    if (!b) return 0;
    b->size = size;
    b->domain = domain;
    b->flags = flags;
    b->refs = 1;
    if (domain == GPU_DOM_VRAM) {
        uint64_t al = align > 4096 ? (align + 4095) >> 12 : 1;
        if (al > 512) al = 512;                         /* at most 2 MiB */
        b->off = vm_vram_alloc(n, al);
        if (!b->off) { kmfree(b); return 0; }
        /* no program sees another's data.  the CPU writes VRAM uncached (about 100 MB/s, a
         * frozen desktop for a big texture), so the gfx ring fills it; jobs there come after it,
         * the compute ring and the CPU's mappings wait for it (gpu_drm.c) */
        if (size < 65536 || gfx_fill(gpu_vram_mc(b->off), size, 0, &b->fill)) { b->fill = 0; vm_zero(b->off, size); }
        else vm_last_fill = b->fill;
    } else {
        if (vm_gtt_used + n > pm_limit_pages() / 2) { kmfree(b); return 0; }
        b->pages = kmalloc((size_t)n * 8);
        if (!b->pages) { kmfree(b); return 0; }
        for (uint64_t i = 0; i < n; ) {
            /* 2 MiB in a row where the system has them: one entry in the GPU's TLB, not 512 */
            uint64_t run = n - i >= 512 ? pm_alloc_contig(512) : 0;
            if (run) { for (int k = 0; k < 512; k++) b->pages[i++] = run + ((uint64_t)k << 12); continue; }
            uint64_t pa = pm_alloc(0, 1);               /* zeroed, no owner: never swapped */
            if (!pa) { while (i) pm_free(b->pages[--i]); kmfree(b->pages); kmfree(b); return 0; }
            b->pages[i++] = pa;
            if ((i & 1023) == 0) task_yield();          /* a big buffer: the desktop goes on meanwhile */
        }
        vm_gtt_used += n;
    }
    *err = 0;
    return b;
}

/* a program's own pages as a buffer (GEM_USERPTR).  Each frame gets a reference, so it stays
 * where it is while the buffer lives; the program must not unmap it before the GPU is done (as on Linux,
 * where an unmap would make the driver look again: here the buffer keeps the old frames). */
static struct vm_bo *vm_bo_user(struct mm *mm, uint64_t va, uint64_t size, int write, int *err)
{
    *err = -EINVAL;
    if (!vm_ready || !size || ((va | size) & 0xFFF) || size > (1ull << 32)) return 0;
    uint64_t n = size >> 12;
    *err = -ENOMEM;
    if (vm_gtt_used + n > pm_limit_pages() / 2) return 0;
    struct vm_bo *b = kzalloc(sizeof *b);
    if (!b) return 0;
    b->size = size; b->domain = GPU_DOM_GTT; b->refs = 1; b->user = 1;
    if (!(b->pages = kmalloc((size_t)n * 8))) { kmfree(b); return 0; }
    for (uint64_t i = 0; i < n; i++) {
        uint64_t pa = vm_user_pa(mm, va + (i << 12), write) & ~0xFFFull;
        if (!pa) { while (i) pm_free(b->pages[--i]); kmfree(b->pages); kmfree(b); *err = -EFAULT; return 0; }
        pm_get(pa);
        b->pages[i] = pa;
    }
    vm_gtt_used += n;
    *err = 0;
    return b;
}

uint64_t gpu_bo_phys(const struct vm_bo *b, uint64_t off)
{
    return b->domain == GPU_DOM_VRAM ? g.fb_phys + b->off + (off & ~0xFFFull) : b->pages[off >> 12];
}

void gpu_bo_ref(struct vm_bo *b) { b->refs++; }

/* the GART slots of user fences whose buffer is gone, for the next ones (the GART has no free) */
static uint64_t vm_gart_slots[64];
static int vm_ngart;
static uint64_t vm_bo_gart(struct vm_bo *b)
{
    if (b->gart) return b->gart;
    if (gfx_fake) return b->gart = b->pages[0];
    if (vm_ngart) { b->gart = vm_gart_slots[--vm_ngart]; gart_move(b->gart, b->pages[0]); }
    else b->gart = gpu_gart_map((const void *)(uintptr_t)b->pages[0], 4096);
    return b->gart;
}

static void vm_bo_release(struct vm_bo *b)
{
    if (vm_leak) return;
    if (b->gart && !gfx_fake && vm_ngart < 64) vm_gart_slots[vm_ngart++] = b->gart;
    uint64_t n = b->size >> 12;
    if (b->domain == GPU_DOM_VRAM) vm_vram_free(b->off, n);
    else {
        for (uint64_t i = 0; i < n; i++) pm_free(b->pages[i]);   /* a program mapping may keep a frame */
        kmfree(b->pages);
        vm_gtt_used -= n;
    }
    kmfree(b);
}

void gpu_bo_put(struct vm_bo *b)
{
    if (!b || --b->refs > 0) return;
    struct vm_dead *d = kzalloc(sizeof *d);
    if (!d) {                                           /* no memory for the list: wait for the GPU now */
        for (int r = 0; r < GPU_NRINGS; r++)
            if (gpu_gfx_ring_on(r)) gpu_gfx_wait(r, gpu_gfx_emitted(r), 5000000);
        vm_bo_release(b);
        return;
    }
    for (int r = 0; r < GPU_NRINGS; r++) d->after[r] = gpu_gfx_emitted(r);
    d->bo = b;
    d->next = vm_dead_list;
    vm_dead_list = d;
    gpu_vm_reap();
}

/* ------------------------------------------------------------ page tables */
static volatile uint64_t *vm_tab(uint64_t off) { return (volatile uint64_t *)gpu_vptr(off); }

static uint64_t vm_pt_alloc(struct vm_space *vs)
{
    if (vs->npt == vs->cpt) {
        uint32_t c = vs->cpt ? vs->cpt * 2 : 16;
        uint64_t *n = kmalloc((size_t)c * 8);
        if (!n) return 0;
        for (uint32_t i = 0; i < vs->npt; i++) n[i] = vs->pt[i];
        kmfree(vs->pt);
        vs->pt = n;
        vs->cpt = c;
    }
    uint64_t off = vm_vram_alloc(1, 1);
    if (!off) return 0;
    vm_zero(off, 4096);
    vs->pt[vs->npt++] = off;
    return off;
}

/* the PTE for va (hardware view), creating tables on the way: 0 when out of memory */
static volatile uint64_t *vm_pte(struct vm_space *vs, uint64_t va, int create)
{
    uint64_t t = vs->root;
    for (int lvl = 3; lvl > 0; lvl--) {
        volatile uint64_t *e = vm_tab(t) + ((va >> (12 + 9 * lvl)) & 511);
        if (!(*e & PTE_V)) {
            if (!create) return 0;
            uint64_t n = vm_pt_alloc(vs);
            if (!n) return 0;
            *e = (g.fb_phys + n) | PTE_V;              /* a PDE: the next table's physical address */
        }
        t = (*e & PTE_ADDR_MASK) - g.fb_phys;
    }
    return vm_tab(t) + ((va >> 12) & 511);
}

static uint64_t vm_pte_bits(const struct vm_bo *b, uint32_t fl)
{
    uint64_t bits = PTE_V;
    if (fl & GPU_VA_READ) bits |= PTE_R;
    if (fl & GPU_VA_WRITE) bits |= PTE_W;
    if (fl & GPU_VA_EXEC) bits |= PTE_X;
    uint32_t mt = (fl >> 5) & 0xF;                      /* AMDGPU_VM_MTYPE_*: default/NC, WC, CC, UC, RW */
    static const uint8_t hw[8] = { 0, 0, 1, 2, 3, 1, 0, 0 };
    bits |= PTE_MTYPE(hw[mt & 7]);
    if (b && b->domain == GPU_DOM_GTT) bits |= PTE_SYS | PTE_SNOOP;
    return bits;
}

/* write the PTEs of [va, va+size) for one mapping (bo 0: clear them; PRT: the sparse marker) */
static int vm_write(struct vm_space *vs, uint64_t va, uint64_t size, const struct vm_bo *b, uint64_t off, uint32_t fl)
{
    uint64_t bits = vm_pte_bits(b, fl), left = 0;       /* left: pages of the fragment under way */
    int frag = 0;
    volatile uint64_t *pte = 0;                         /* the table is looked up once per 2 MiB (its memory is uncached) */
    for (uint64_t a = 0; a < size; a += 4096) {
        uint64_t v = (va + a) & VM_GPU_MASK;
        if (!pte || !(v & 0x1FFFFF)) pte = vm_pte(vs, v & ~0x1FFFFFull, b || (fl & GPU_VA_PRT));
        if (!pte) { if (!b && !(fl & GPU_VA_PRT)) continue; return -ENOMEM; }
        volatile uint64_t *e = pte + ((v >> 12) & 511);
        if (!b) { *e = (fl & GPU_VA_PRT) ? PTE_PRT : 0; continue; }
        uint64_t pa = gpu_bo_phys(b, off + a);
        if (!left) {                                    /* the biggest aligned run that starts here (up to 2 MiB) */
            uint64_t max = (size - a) >> 12;
            for (frag = 0; frag < 9; frag++) {
                uint64_t half = 1ull << frag, sp = half << 13;
                if (((v | pa) & (sp - 1)) || max < half * 2) break;
                if (b->domain == GPU_DOM_GTT) {
                    uint64_t k = half;
                    while (k < half * 2 && b->pages[((off + a) >> 12) + k] == pa + (k << 12)) k++;
                    if (k < half * 2) break;
                }
            }
            left = 1ull << frag;
        }
        left--;
        *e = pa | bits | PTE_FRAG(frag);
    }
    return 0;
}

static void vm_tlb(struct vm_space *vs)
{
    __asm__ volatile ("mfence" ::: "memory");
    if (vs->vmid) gpu_gfx_flush_vmid(vs->vmid);
}

/* ------------------------------------------------------------ VMs */
struct vm_space *gpu_vm_new(int *err)
{
    *err = -ENOMEM;
    if (!vm_ready) { *err = -ENODEV; return 0; }
    struct vm_space *vs = kzalloc(sizeof *vs);
    if (!vs) return 0;
    vs->root = vm_pt_alloc(vs);
    if (!vs->root) { kmfree(vs); return 0; }
    *err = 0;
    return vs;
}

uint64_t gpu_vm_pd(const struct vm_space *vs) { return (g.fb_phys + vs->root) | PTE_V; }

static int vm_overlaps(struct vm_space *vs, uint64_t va, uint64_t size)
{
    for (struct vm_map *m = vs->maps; m; m = m->next)
        if (m->va < va + size && va < m->va + m->size) return 1;
    return 0;
}

int gpu_vm_map(struct vm_space *vs, uint64_t va, uint64_t size, struct vm_bo *b, uint64_t off, uint32_t fl)
{
    va &= VM_GPU_MASK;
    if ((va | size | off) & 0xFFF || !size || va + size > VM_GPU_MASK + 1 || va < 0x10000) return -EINVAL;
    if (b && (off > b->size || size > b->size - off)) return -EINVAL;
    if (vm_overlaps(vs, va, size)) return -EINVAL;
    struct vm_map *m = kzalloc(sizeof *m);
    if (!m) return -ENOMEM;
    int r = vm_write(vs, va, size, b, off, fl);
    if (r) { vm_write(vs, va, size, 0, 0, 0); kmfree(m); vm_tlb(vs); return r; }
    m->va = va; m->size = size; m->bo = b; m->off = off; m->flags = fl;
    if (b) gpu_bo_ref(b);
    m->next = vs->maps;
    vs->maps = m;
    vm_tlb(vs);
    return 0;
}

/* what is left of a mapping that was cut: its entries again, so none claims a run that is gone */
static void vm_rewrite(struct vm_space *vs, struct vm_map *m) { if (m->bo) vm_write(vs, m->va, m->size, m->bo, m->off, m->flags); }

/* remove every mapping in [va, va+size), cutting those that stick out (CLEAR; REPLACE's first half) */
int gpu_vm_clear(struct vm_space *vs, uint64_t va, uint64_t size)
{
    va &= VM_GPU_MASK;
    if ((va | size) & 0xFFF || !size) return -EINVAL;
    uint64_t end = va + size;
    for (struct vm_map **pp = &vs->maps; *pp; ) {
        struct vm_map *m = *pp;
        uint64_t me = m->va + m->size;
        if (me <= va || m->va >= end) { pp = &m->next; continue; }
        uint64_t cs = m->va > va ? m->va : va, ce = me < end ? me : end;
        vm_write(vs, cs, ce - cs, 0, 0, 0);
        if (m->va < va && me > end) {                   /* a hole in the middle: two pieces */
            struct vm_map *t = kzalloc(sizeof *t);
            if (!t) return -ENOMEM;
            *t = *m;
            t->va = end; t->size = me - end; t->off = m->off + (end - m->va);
            if (t->bo) gpu_bo_ref(t->bo);
            m->size = va - m->va;
            t->next = m->next;
            m->next = t;
            pp = &t->next;
            vm_rewrite(vs, m);
            vm_rewrite(vs, t);
        } else if (m->va < va) { m->size = va - m->va; pp = &m->next; vm_rewrite(vs, m); }
        else if (me > end) { m->off += end - m->va; m->size = me - end; m->va = end; pp = &m->next; vm_rewrite(vs, m); }
        else { *pp = m->next; gpu_bo_put(m->bo); kmfree(m); }
    }
    vm_tlb(vs);
    return 0;
}

/* UNMAP: the mapping that starts at va */
int gpu_vm_unmap(struct vm_space *vs, uint64_t va)
{
    va &= VM_GPU_MASK;
    for (struct vm_map **pp = &vs->maps; *pp; pp = &(*pp)->next) {
        struct vm_map *m = *pp;
        if (m->va != va) continue;
        vm_write(vs, m->va, m->size, 0, 0, 0);
        *pp = m->next;
        gpu_bo_put(m->bo);
        kmfree(m);
        vm_tlb(vs);
        return 0;
    }
    return -ENOENT;
}

/* b, in VRAM, takes the system RAM of n (the caller's, as big, with b's content or b's clearing) and n goes with
 * the VRAM; b's mappings in vs follow.  No job uses b, nobody else has it mapped; nothing here sleeps */
static void vm_bo_to_gtt(struct vm_space *vs, struct vm_bo *b, struct vm_bo *n)
{
    uint64_t *pages = n->pages;
    n->domain = GPU_DOM_VRAM; n->off = b->off; n->pages = 0; n->fill = b->fill;
    b->domain = GPU_DOM_GTT; b->pages = pages; b->off = 0; b->fill = 0;
    for (struct vm_map *m = vs->maps; m; m = m->next) if (m->bo == b) vm_rewrite(vs, m);
    vm_tlb(vs);
    gpu_bo_put(n);                              /* (once the jobs so far, its clearing too, are done) */
}

/* a VMID for a job of vs: 1-15, or -EBUSY (every VMID busy for longer than 2 s) */
int gpu_vm_bind(struct vm_space *vs)
{
    vs->lru = ++vm_clock;
    if (vs->vmid) return vs->vmid;
    int pick = 0;
    for (int i = 1; i < 16 && !pick; i++) if (!vm_owner[i]) pick = i;
    for (int tries = 0; !pick && tries < 2; tries++) {
        uint64_t best = ~0ull;
        for (int i = 1; i < 16; i++) {
            struct vm_space *o = vm_owner[i];
            int idle = 1;
            for (int r = 0; r < GPU_NRINGS; r++) if (gpu_gfx_done(r) < o->used[r]) idle = 0;
            if ((idle || tries) && o->lru < best) { best = o->lru; pick = i; }
        }
        if (pick && tries) {                            /* the oldest one: wait for its jobs */
            struct vm_space *o = vm_owner[pick];
            for (int r = 0; r < GPU_NRINGS; r++)
                if (gpu_gfx_done(r) < o->used[r] && gpu_gfx_wait(r, o->used[r], 2000000)) return -EBUSY;
        }
    }
    if (!pick) return -EBUSY;
    if (vm_owner[pick]) vm_owner[pick]->vmid = 0;
    vm_owner[pick] = vs;
    vs->vmid = pick;
    gpu_gfx_flush_vmid(pick);
    return pick;
}

void gpu_vm_used(struct vm_space *vs, int ring, uint64_t seq) { if (seq > vs->used[ring]) vs->used[ring] = seq; }

static void vm_release(struct vm_space *vs)
{
    if (vm_leak) return;
    for (uint32_t i = 0; i < vs->npt; i++) vm_vram_free(vs->pt[i], 1);
    kmfree(vs->pt);
    kmfree(vs);
}

void gpu_vm_destroy(struct vm_space *vs)
{
    if (!vs) return;
    while (vs->maps) {
        struct vm_map *m = vs->maps;
        vs->maps = m->next;
        gpu_bo_put(m->bo);
        kmfree(m);
    }
    if (vs->vmid) { vm_owner[vs->vmid] = 0; vs->vmid = 0; }
    struct vm_dead *d = kzalloc(sizeof *d);
    if (!d) {
        for (int r = 0; r < GPU_NRINGS; r++) if (gpu_gfx_ring_on(r)) gpu_gfx_wait(r, vs->used[r], 5000000);
        vm_release(vs);
        return;
    }
    for (int r = 0; r < GPU_NRINGS; r++) d->after[r] = gpu_gfx_emitted(r);
    d->vs = vs;
    d->next = vm_dead_list;
    vm_dead_list = d;
    gpu_vm_reap();
}

/* give back what the GPU is done with (a ring that went off counts as done) */
void gpu_vm_reap(void)
{
    for (struct vm_dead **pp = &vm_dead_list; *pp; ) {
        struct vm_dead *d = *pp;
        int done = 1;
        for (int r = 0; r < GPU_NRINGS; r++)
            if (gpu_gfx_ring_on(r) && gpu_gfx_done(r) < d->after[r]) done = 0;
        if (!done) { pp = &d->next; continue; }
        *pp = d->next;
        if (d->bo) vm_bo_release(d->bo);
        if (d->vs) vm_release(d->vs);
        kmfree(d);
    }
}
