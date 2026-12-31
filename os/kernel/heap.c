/* heap.c -- the kernel heap (klib.h: kmalloc/kmfree/...) and the DMA pool.
 *
 * Provider.
 *
 * Layout
 *  - RAM comes in chunks from kalloc_big (32 MiB at a time: RAM above 4 GiB,
 *    else the top of the low arena -- out of kalloc_release's reach either
 *    way).  A chunk is a sequence of page runs; every run starts with a
 *    16-byte tag, so heap_check can walk a chunk from start to end:
 *      free run   {M_RUN,  pages, next free run}
 *      slab       {M_SLAB, class, pages ...} then fixed-size slots
 *      big block  {M_ALLOC, size, caller} then the data (pages from size)
 *  - Requests up to 2 KiB use a slot of the smallest size class that fits
 *    (16-byte header + data [+ 16-byte red zone in DEBUG builds]); bigger
 *    ones get a run of whole pages.  Free page runs are kept in address
 *    order and merged with their neighbours; free slots go back to their
 *    class's free list (slabs are not given back).
 *  - Every block has the same 16-byte header in front of the data:
 *      {uint32 magic, uint32 size requested, uint64 caller (or next free)}
 *    so the data is 16-byte aligned and kmfree finds the size class again.
 *  - One spinlock: kmalloc/kmfree may run on any CPU (task_offload jobs).
 *  - DEBUG builds: a 16-byte red zone (0xFD) after the data, freed blocks
 *    poisoned with 0x6B and checked when reused, and kmfree of a block that
 *    is already free (or not a heap block) panics.
 *
 * The DMA pool: 16 MiB taken with kalloc() at boot (debug_init, before any
 * ring-3 program -- loader_run only releases what it allocated itself), so
 * it is identity-mapped below 4 GiB.  256-byte units in a bitmap. */
#include "klib.h"
#include "debug.h"
#include "mem.h"
#include "clock.h"

#define PAGE        4096u
#define HDR         16u
#ifdef DEBUG
#define RZ          16u
#else
#define RZ          0u
#endif
#define POISON      0x6B
#define RZ_BYTE     0xFD

#define M_ALLOC     0xA110CA7Eu
#define M_FREE      0xF4EEB10Cu
#define M_SLAB      0x51AB51ABu
#define M_RUN       0x52554E21u

#define CHUNK_BYTES (32ull << 20)
#define MAX_CHUNKS  128
#define SLAB_PAGES  16u            /* 64 KiB slabs */
#define SLAB_HDR    64u

struct blk {                       /* in front of every block's data */
    uint32_t magic;
    uint32_t size;
    uint64_t link;                 /* caller (allocated) or next free slot */
};

struct run {                       /* a free page run */
    uint32_t magic;
    uint32_t pages;
    struct run *next;
    uint32_t chunk;
};

struct slab {
    uint32_t magic;
    uint16_t cls;
    uint16_t pages;
    uint32_t nslots;
    uint32_t chunk;
    struct slab *next;
};

/* slot sizes (header and red zone included), multiples of 16 */
static const uint16_t cls_size[] = {
    32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512,
    640, 768, 896, 1024, 1280, 1536, 1792, 2080
};
#define NCLS ((int)KARRAY_SIZE(cls_size))
#define SMALL_MAX (2080u - HDR - RZ)   /* biggest request served from a slab */

static kspinlock heap_lock = KSPINLOCK_INIT;
static int heap_ready;
static struct { uint64_t base, end; } chunks[MAX_CHUNKS];
static int nchunks;
static struct run *free_runs;      /* address order */
static struct blk *cls_free[NCLS];
static struct slab *slabs;
static uint8_t cls_of[2080 / 16 + 1];
static struct heap_stats st;

static void heap_lock_take(void)
{
    kspin_lock(&heap_lock);
}

static void heap_lock_give(void)
{
    kspin_unlock(&heap_lock);
}

/* --------------------------------------------------------------- chunks */
static int chunk_of(uint64_t a)
{
    for (int i = 0; i < nchunks; i++)
        if (a >= chunks[i].base && a < chunks[i].end) return i;
    return -1;
}

static void runs_insert(uint64_t addr, uint32_t pages, int chunk)
{
    struct run *prev = 0, *cur = free_runs;
    while (cur && (uint64_t)(uintptr_t)cur < addr) { prev = cur; cur = cur->next; }
    struct run *r = (struct run *)(uintptr_t)addr;
    r->magic = M_RUN;
    r->pages = pages;
    r->chunk = (uint32_t)chunk;
    r->next = cur;
    if (prev) prev->next = r; else free_runs = r;
    /* merge with the next run, then with the previous one (same chunk only) */
    if (cur && (int)cur->chunk == chunk && addr + (uint64_t)pages * PAGE == (uint64_t)(uintptr_t)cur) {
        r->pages += cur->pages;
        r->next = cur->next;
        cur->magic = 0;
    }
    if (prev && (int)prev->chunk == chunk &&
        (uint64_t)(uintptr_t)prev + (uint64_t)prev->pages * PAGE == addr) {
        prev->pages += r->pages;
        prev->next = r->next;
        r->magic = 0;
    }
}

/* no
 * 32 MiB in a row anywhere, so every kmalloc failed (reads, the desktop's /dev/wm, ext4's journal).  When the usual size
 * cannot be had, a smaller piece will do, halving down to one 2 MiB chunk of the pool (or what the request needs); the
 * pool may then give whole chunks down to HEAP_POOL_KEEP of its own (vm.c).  A piece that touches a chunk the heap holds
 * extends it, so small pieces do not use up the MAX_CHUNKS places.  Heap lock held. */
#define PIECE_MIN      (2ull << 20)
#define HEAP_POOL_KEEP 2
int vm_heap_room_keep(uint64_t bytes, uint64_t keep);  /* vm.c */
/* a piece smaller than a chunk that touches none of the heap takes one of the MAX_CHUNKS places, and the
 * heap rarely gives one back (slabs stay), so a long short spell could fill all 128 and the heap could never grow again,
 * even with gigabytes free later.  Such pieces get at most half of the places; past that a piece only extends a chunk it
 * touches (PIECE_MERGE), and no pool chunk is taken for it */
#define SMALL_SLOTS (MAX_CHUNKS / 2)
#define PIECE_MERGE (-2)
static int small_slots(void)
{
    int k = 0;
    for (int i = 0; i < nchunks; i++)
        if (chunks[i].end && chunks[i].end - chunks[i].base < CHUNK_BYTES) k++;
    return k;
}

/* the piece [a, a + bytes) joins the heap: extends a chunk it touches, else takes place c (or a new one; none when c is
 * PIECE_MERGE).  0: no place */
static int piece_add(uint64_t a, uint64_t bytes, int c)
{
    for (int i = 0; i < nchunks; i++) {
        if (!chunks[i].end) continue;
        if (chunks[i].end == a) chunks[i].end = a + bytes;
        else if (a + bytes == chunks[i].base) chunks[i].base = a;
        else continue;
        st.total_bytes += bytes;
        runs_insert(a, (uint32_t)(bytes / PAGE), i);
        return 1;
    }
    if (c == PIECE_MERGE || (c < 0 && nchunks >= MAX_CHUNKS)) return 0;
    if (c < 0) c = nchunks++;
    chunks[c].base = a;
    chunks[c].end = a + bytes;
    st.total_bytes += bytes;
    runs_insert(a, (uint32_t)(bytes / PAGE), c);
    return 1;
}

static int grow_small(uint64_t min_bytes, int c)
{
    uint64_t least = (min_bytes + PAGE + PIECE_MIN - 1) & ~(PIECE_MIN - 1);
    uint64_t b = least > CHUNK_BYTES ? least : CHUNK_BYTES;
    int full = c < 0 && nchunks >= MAX_CHUNKS, few = small_slots() >= SMALL_SLOTS;
    for (; b >= least && b >= PIECE_MIN; b = b > least && b / 2 < least ? least : b / 2) {
        int merge = full || (few && b < CHUNK_BYTES);
        void *p = kalloc_big(b);
        if (!p && !merge && vm_heap_room_keep(b, HEAP_POOL_KEEP)) p = kalloc_big(b);
        if (!p) {
            if (b == least) break;
            continue;
        }
        if (piece_add((uint64_t)(uintptr_t)p, b, merge ? PIECE_MERGE : c)) return 1;
        mem_give_back((uint64_t)(uintptr_t)p, b);       /* no place, or it touches nothing: back to the arenas */
        return 0;
    }
    return 0;
}

static int grow_once(uint64_t min_bytes)
{
    int c = -1, live = 0;
    for (int i = 0; i < nchunks; i++)                     /* sweep3: a place that chunk_back emptied */
        if (chunks[i].end) live++;
        else if (c < 0) c = i;
    if (c < 0 && nchunks >= MAX_CHUNKS) return grow_small(min_bytes, c);  /* a piece may still extend one */
    uint64_t need = CHUNK_BYTES, bytes;
    if (min_bytes + PAGE > need) need = (min_bytes + PAGE + 0x1FFFFF) & ~0x1FFFFFull;
    /* sweep3: the 128 places for chunks were 4 GiB of heap in all, and tmpfs (/tmp) keeps its files in the heap (the test
     * PC: 1.2 GB of it), so a big /tmp left the kernel without memory with gigabytes free.  Past 64 chunks a new one is
     * 128 MiB, past 96 512 MiB (22 GiB in all); when the arenas cannot give that much, the size that is needed */
    bytes = live >= 96 ? CHUNK_BYTES * 16 : live >= 64 ? CHUNK_BYTES * 4 : CHUNK_BYTES;
    if (need > bytes) bytes = need;
    void *p = kalloc_big(bytes);
    if (!p && vm_heap_room(bytes)) p = kalloc_big(bytes);  /* sweep3: the frame pool's free chunks come back for it */
    if (!p && bytes > need) {
        bytes = need;
        p = kalloc_big(bytes);
        if (!p && vm_heap_room(bytes)) p = kalloc_big(bytes);
    }
    if (!p) return grow_small(min_bytes, c);
    if (c < 0) c = nchunks++;
    chunks[c].base = (uint64_t)(uintptr_t)p;
    chunks[c].end = chunks[c].base + bytes;
    st.total_bytes += bytes;
    runs_insert(chunks[c].base, (uint32_t)(bytes / PAGE), c);
    return 1;
}

/* a grow that failed is not tried again for GROW_REST_MS by one as big or bigger.  Every kmalloc that
 * cannot be had (a read's optional 4 MiB buffer, a loop that tries again) ran the whole search again under the heap's
 * lock, up to ten tries of the arenas and the frame pool each, while the other CPUs spun on that lock */
#define GROW_REST_MS 20
static uint64_t grow_failed_ms, grow_failed_bytes;
static int grow(uint64_t min_bytes)
{
    uint64_t now = clock_ms();
    if (grow_failed_ms && now - grow_failed_ms < GROW_REST_MS && min_bytes >= grow_failed_bytes) return 0;
    if (grow_once(min_bytes)) { grow_failed_ms = 0; return 1; }
    grow_failed_ms = now;                                 /* before the clock runs (0): no rest */
    grow_failed_bytes = min_bytes;
    return 0;
}

/* a run of n pages, or 0 */
/* sweep3: a chunk that is free as a whole goes back to the arenas (mem_give_back), for the frame pool and the next
 * kalloc_big, when the heap keeps 64 MiB free besides it.  tmpfs keeps /tmp's files in the heap, and the heap never gave
 * anything back: after a big /tmp (a build) its peak stayed taken until the restart.  The run leaves the list before the
 * memory is given (another CPU may take it at once); when mem's table is full, it goes back on the list */
#define KEEP_FREE (64ull << 20)
static void chunk_back(int c)
{
    if (c < 0 || c >= nchunks || !chunks[c].end) return;
    uint64_t base = chunks[c].base, len = chunks[c].end - base;
    if (st.total_bytes - st.used_bytes < len + KEEP_FREE) return;
    struct run *prev = 0, *r = free_runs;
    while (r && (uint64_t)(uintptr_t)r < base) { prev = r; r = r->next; }
    if (!r || (uint64_t)(uintptr_t)r != base || (uint64_t)r->pages * PAGE != len) return;
    if (prev) prev->next = r->next; else free_runs = r->next;
    r->magic = 0;
    if (mem_give_back(base, len)) { runs_insert(base, (uint32_t)(len / PAGE), c); return; }
    chunks[c].base = chunks[c].end = 0;
    st.total_bytes -= len;
    while (nchunks && !chunks[nchunks - 1].end) nchunks--;
}

static void *pages_get(uint32_t n, int *chunk_out)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        struct run *prev = 0, *r = free_runs;
        for (; r; prev = r, r = r->next) {
            if (r->pages < n) continue;
            int c = (int)r->chunk;
            if (r->pages == n) {
                if (prev) prev->next = r->next; else free_runs = r->next;
            } else {
                struct run *rest = (struct run *)((char *)r + (uint64_t)n * PAGE);
                rest->magic = M_RUN;
                rest->pages = r->pages - n;
                rest->chunk = r->chunk;
                rest->next = r->next;
                if (prev) prev->next = rest; else free_runs = rest;
            }
            r->magic = 0;
            *chunk_out = c;
            return r;
        }
        if (!grow((uint64_t)n * PAGE)) return 0;
    }
    return 0;
}

static void heap_init_locked(void)
{
    if (heap_ready) return;
    int c = 0;
    for (unsigned need = 0; need <= 2080; need += 16) {
        while (cls_size[c] < need) c++;
        cls_of[need / 16] = (uint8_t)c;
    }
    heap_ready = 1;
}

/* ------------------------------------------------------------- debug aids */
#ifdef DEBUG
static int bytes_are(const uint8_t *p, size_t n, uint8_t v)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != v) return 0;
    return 1;
}
#endif

static uint32_t slot_bytes(uint32_t size)
{
    return cls_size[cls_of[(HDR + size + RZ + 15) / 16]];
}

static uint32_t big_pages(uint32_t size)
{
    return (uint32_t)(((uint64_t)HDR + size + RZ + PAGE - 1) / PAGE);
}

/* ------------------------------------------------------------- alloc/free */
static void *heap_alloc(size_t n, uint64_t caller)
{
    if (n > 0xF0000000u) return 0;
    uint32_t size = (uint32_t)n;
    struct blk *b = 0;
    heap_lock_take();
    heap_init_locked();
    if (size <= SMALL_MAX) {
        int c = cls_of[(HDR + size + RZ + 15) / 16];
        if (!cls_free[c]) {
            int ch;
            struct slab *s = (struct slab *)pages_get(SLAB_PAGES, &ch);
            if (!s) { heap_lock_give(); return 0; }
            s->magic = M_SLAB;
            s->cls = (uint16_t)c;
            s->pages = SLAB_PAGES;
            s->chunk = (uint32_t)ch;
            s->nslots = (SLAB_PAGES * PAGE - SLAB_HDR) / cls_size[c];
            s->next = slabs;
            slabs = s;
            /* thread the slots onto the free list, lowest address first */
            for (int i = (int)s->nslots - 1; i >= 0; i--) {
                struct blk *f = (struct blk *)((char *)s + SLAB_HDR + (uint32_t)i * cls_size[c]);
                f->magic = M_FREE;
                f->size = 0;
                f->link = (uint64_t)(uintptr_t)cls_free[c];
#ifdef DEBUG
                memset(f + 1, POISON, cls_size[c] - HDR);
#endif
                cls_free[c] = f;
            }
        }
        b = cls_free[c];
        cls_free[c] = (struct blk *)(uintptr_t)b->link;
#ifdef DEBUG
        if (b->magic != M_FREE || !bytes_are((const uint8_t *)(b + 1), cls_size[c] - HDR, POISON)) {
            heap_lock_give();
            panic("heap: block %p was written after it was freed", (void *)(b + 1));
        }
#endif
        st.used_bytes += cls_size[c];
    } else {
        int ch;
        uint32_t np = big_pages(size);
        b = (struct blk *)pages_get(np, &ch);
        if (!b) { heap_lock_give(); return 0; }
        st.used_bytes += (uint64_t)np * PAGE;
    }
    b->magic = M_ALLOC;
    b->size = size;
    b->link = caller;
#ifdef DEBUG
    memset((char *)(b + 1) + size, RZ_BYTE, RZ);
#endif
    st.allocs++;
    if (st.used_bytes > st.peak_bytes) st.peak_bytes = st.used_bytes;
    heap_lock_give();
    return b + 1;
}

void kmfree(void *p)
{
    if (!p) return;
    struct blk *b = (struct blk *)p - 1;
    if (((uintptr_t)p & 15) || b->magic != M_ALLOC) {
#ifdef DEBUG
        if (b->magic == M_FREE)
            panic("heap: double free of %p", p);
        panic("heap: kmfree(%p): not a heap block (tag %08x)", p, ((uintptr_t)p & 15) ? 0 : b->magic);
#else
        klog(KLOG_ERR, "heap: kmfree(%p): not an allocated heap block, ignored", p);
        return;
#endif
    }
    uint32_t size = b->size;
#ifdef DEBUG
    {
        const uint8_t *rz = (const uint8_t *)p + size;
        for (uint32_t i = 0; i < RZ; i++)
            if (rz[i] != RZ_BYTE)
                panic("heap: write past the end of the %u-byte block %p (allocated by %p)",
                      size, p, (void *)(uintptr_t)b->link);
    }
#endif
    heap_lock_take();
    if (b->magic != M_ALLOC) {           /* lost a race with another kmfree */
        heap_lock_give();
#ifdef DEBUG
        panic("heap: double free of %p", p);
#else
        return;
#endif
    }
    if (size <= SMALL_MAX) {
        int c = cls_of[(HDR + size + RZ + 15) / 16];
        b->magic = M_FREE;
        b->size = 0;
#ifdef DEBUG
        memset(b + 1, POISON, cls_size[c] - HDR);
#endif
        b->link = (uint64_t)(uintptr_t)cls_free[c];
        cls_free[c] = b;
        st.used_bytes -= cls_size[c];
    } else {
        uint32_t np = big_pages(size);
        int ch = chunk_of((uint64_t)(uintptr_t)b);
        b->magic = 0;
#ifdef DEBUG
        memset(b + 1, POISON, (uint64_t)np * PAGE - HDR);
#endif
        if (ch >= 0) runs_insert((uint64_t)(uintptr_t)b, np, ch);
        st.used_bytes -= (uint64_t)np * PAGE;
        if (ch >= 0) chunk_back(ch);                    /* sweep3 */
    }
    st.frees++;
    heap_lock_give();
}

void *kmalloc(size_t n)
{
    return heap_alloc(n, (uint64_t)(uintptr_t)__builtin_return_address(0));
}

void *kzalloc(size_t n)
{
    void *p = heap_alloc(n, (uint64_t)(uintptr_t)__builtin_return_address(0));
    if (p) memset(p, 0, n);
    return p;
}

void *kcalloc(size_t n, size_t size)
{
    if (size && n > (size_t)-1 / size) return 0;
    void *p = heap_alloc(n * size, (uint64_t)(uintptr_t)__builtin_return_address(0));
    if (p) memset(p, 0, n * size);
    return p;
}

void *krealloc(void *p, size_t n)
{
    if (!p) return heap_alloc(n, (uint64_t)(uintptr_t)__builtin_return_address(0));
    if (n == 0) { kmfree(p); return 0; }
    struct blk *b = (struct blk *)p - 1;
    if (b->magic != M_ALLOC) {
#ifdef DEBUG
        panic("heap: krealloc(%p): not an allocated heap block", p);
#else
        return 0;
#endif
    }
    uint32_t old = b->size;
    if (n <= 0xF0000000u) {
        int same = old <= SMALL_MAX ? (n <= SMALL_MAX && slot_bytes((uint32_t)n) == slot_bytes(old))
                                    : (n > SMALL_MAX && big_pages((uint32_t)n) == big_pages(old));
        if (same) {
            b->size = (uint32_t)n;
#ifdef DEBUG
            memset((char *)p + n, RZ_BYTE, RZ);
#endif
            return p;
        }
    }
    void *q = heap_alloc(n, b->link);
    if (!q) return 0;
    memcpy(q, p, old < n ? old : n);
    kmfree(p);
    return q;
}

void heap_stats(struct heap_stats *out)
{
    heap_lock_take();
    *out = st;
    heap_lock_give();
}

/* Walk every chunk run by run and every slab slot by slot. */
int heap_check(void)
{
    int bad = 0;
    uint64_t at = 0;
    uint32_t tag = 0;
    heap_lock_take();
    for (int c = 0; c < nchunks && !bad; c++) {
        uint64_t a = chunks[c].base;
        while (a < chunks[c].end && !bad) {
            uint32_t m = *(volatile uint32_t *)(uintptr_t)a;
            uint64_t step;
            if (m == M_RUN) {
                step = (uint64_t)((struct run *)(uintptr_t)a)->pages * PAGE;
            } else if (m == M_SLAB) {
                struct slab *s = (struct slab *)(uintptr_t)a;
                if (s->cls >= NCLS || s->pages != SLAB_PAGES) { bad = 1; at = a; tag = m; break; }
                uint32_t sz = cls_size[s->cls];
                for (uint32_t i = 0; i < s->nslots; i++) {
                    struct blk *b = (struct blk *)((char *)s + SLAB_HDR + i * sz);
                    if (b->magic == M_ALLOC) {
                        if (b->size > SMALL_MAX || slot_bytes(b->size) != sz) { bad = 1; at = (uint64_t)(uintptr_t)b; tag = b->magic; break; }
#ifdef DEBUG
                        if (!bytes_are((const uint8_t *)(b + 1) + b->size, RZ, RZ_BYTE)) { bad = 2; at = (uint64_t)(uintptr_t)b; tag = b->magic; break; }
#endif
                    } else if (b->magic == M_FREE) {
#ifdef DEBUG
                        if (!bytes_are((const uint8_t *)(b + 1), sz - HDR, POISON)) { bad = 3; at = (uint64_t)(uintptr_t)b; tag = b->magic; break; }
#endif
                    } else {
                        bad = 1; at = (uint64_t)(uintptr_t)b; tag = b->magic; break;
                    }
                }
                step = (uint64_t)SLAB_PAGES * PAGE;
            } else if (m == M_ALLOC) {
                struct blk *b = (struct blk *)(uintptr_t)a;
                if (b->size <= SMALL_MAX) { bad = 1; at = a; tag = m; break; }
#ifdef DEBUG
                if (!bytes_are((const uint8_t *)(b + 1) + b->size, RZ, RZ_BYTE)) { bad = 2; at = a; tag = m; break; }
#endif
                step = (uint64_t)big_pages(b->size) * PAGE;
            } else {
                bad = 1; at = a; tag = m;
                break;
            }
            if (!step) { bad = 1; at = a; tag = m; break; }
            a += step;
        }
        if (!bad && a != chunks[c].end) { bad = 1; at = a; tag = 0; }
    }
    heap_lock_give();
    if (bad) {
        klog(KLOG_ERR, "heap: corrupt block at %p (tag %08x): %s", (void *)(uintptr_t)at, tag,
             bad == 2 ? "write past its end" : bad == 3 ? "written after free" : "bad header");
        return -EFAULT;
    }
    return 0;
}

/* --------------------------------------------------------------- DMA pool */
#define DMA_POOL_BYTES (16u << 20)
#define DMA_UNIT       256u
#define DMA_UNITS      (DMA_POOL_BYTES / DMA_UNIT)
#define DMA_MAX_POOLS  4

static struct dma_pool {
    uint8_t *base;
    uint8_t  used[DMA_UNITS / 8];
} dma_pools[DMA_MAX_POOLS];
static int dma_npools;
static kspinlock dma_lock = KSPINLOCK_INIT;

static int dma_bit(struct dma_pool *p, uint32_t i) { return p->used[i >> 3] >> (i & 7) & 1; }

static int dma_add_pool(void)
{
    /* kalloc memory is permanent (loader_run's mark/release is gone) */
    if (dma_npools >= DMA_MAX_POOLS) return 0;
    uint8_t *raw = (uint8_t *)kalloc(DMA_POOL_BYTES + PAGE);
    if (!raw) return 0;
    dma_pools[dma_npools].base = (uint8_t *)(((uintptr_t)raw + PAGE - 1) & ~(uintptr_t)(PAGE - 1));
    dma_npools++;
    return 1;
}

void heap_init(void)
{
    heap_lock_take();
    heap_init_locked();
    if (!nchunks) grow(0);
    heap_lock_give();
    kspin_lock(&dma_lock);
    if (!dma_npools) dma_add_pool();
    kspin_unlock(&dma_lock);
}

void *dma_alloc(size_t size, size_t align)
{
    if (!size || size > DMA_POOL_BYTES || (align & (align - 1)) || align > PAGE) return 0;
    if (align < DMA_UNIT) align = DMA_UNIT;
    uint32_t n = (uint32_t)((size + DMA_UNIT - 1) / DMA_UNIT), stepu = (uint32_t)(align / DMA_UNIT);
    void *res = 0;
    kspin_lock(&dma_lock);
    if (!dma_npools) dma_add_pool();
    for (int tries = 0; tries < 2 && !res; tries++) {
        for (int pi = 0; pi < dma_npools && !res; pi++) {
            struct dma_pool *p = &dma_pools[pi];
            for (uint32_t i = 0; i + n <= DMA_UNITS; i += stepu) {
                uint32_t j = 0;
                while (j < n && !dma_bit(p, i + j)) j++;
                if (j == n) {
                    for (j = 0; j < n; j++) p->used[(i + j) >> 3] |= (uint8_t)(1 << ((i + j) & 7));
                    res = p->base + (uint64_t)i * DMA_UNIT;
                    break;
                }
                i += (j / stepu) * stepu;     /* skip past the used unit */
            }
        }
        if (!res && !dma_add_pool()) break;
    }
    kspin_unlock(&dma_lock);
    if (res) memset(res, 0, (size_t)n * DMA_UNIT);
    return res;
}

void dma_stats(uint64_t *used, uint64_t *total)
{
    uint64_t u = 0;
    kspin_lock(&dma_lock);
    for (int pi = 0; pi < dma_npools; pi++)
        for (uint32_t i = 0; i < DMA_UNITS / 8; i++)
            for (uint8_t b = dma_pools[pi].used[i]; b; b &= (uint8_t)(b - 1)) u++;
    *total = (uint64_t)dma_npools * DMA_POOL_BYTES;
    kspin_unlock(&dma_lock);
    *used = u * DMA_UNIT;
}

void dma_free(void *ptr, size_t size)
{
    if (!ptr || !size) return;
    uint8_t *a = (uint8_t *)ptr;
    uint32_t n = (uint32_t)((size + DMA_UNIT - 1) / DMA_UNIT);
    kspin_lock(&dma_lock);
    for (int pi = 0; pi < dma_npools; pi++) {
        struct dma_pool *p = &dma_pools[pi];
        if (a >= p->base && a < p->base + DMA_POOL_BYTES) {
            uint32_t i = (uint32_t)((a - p->base) / DMA_UNIT);
            for (uint32_t j = 0; j < n && i + j < DMA_UNITS; j++)
                p->used[(i + j) >> 3] &= (uint8_t)~(1 << ((i + j) & 7));
            break;
        }
    }
    kspin_unlock(&dma_lock);
}
