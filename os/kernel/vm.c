/* vm.c -- page frames for programs, address spaces, page faults,
 * copy-on-write, and copying to and from program memory.  See uproc.h.
 *
 * FRAMES.  Program pages and their page tables come from 2 MiB chunks taken
 * from the RAM arenas (kalloc_big) on demand, as long as the arenas keep
 * vm.reserve_mb (default 96) for the kernel.  Every frame has a struct
 * frame: a reference count (copy-on-write sharing) and, for a program page,
 * its owner (mm id, address), which is how swap.c finds the page-table entry
 * of a frame it wants to page out.  pm_lock covers the free frames; mm->lock
 * covers an address space's VMAs and page tables (taken first when both are
 * needed).
 *
 * free frames are a bitmap per chunk, so that frames in a row are
 * found again after a program filled the RAM and ended (windows, the Start
 * menu: pm_alloc_contig).  Program pages (FR_ANON: they can move) and frames
 * that stay where they are (page tables, caches, buffers) come from chunks of
 * their own as long as there are chunks for both; a whole free chunk is opened
 * last.  When no frames in a row are free, pm_alloc_row moves program pages
 * out of the way.
 *
 * ADDRESS SPACES.  A PML4 per process: slots 0-255 the program's (user
 * pages: P|US, RW when writable and not shared copy-on-write), slot 511 the
 * entry area (uentry.c).  VMAs are a sorted list.  Not-present entries carry
 * swap state (uproc.h PTE_SWAP / PTE_IOOUT / PTE_IOIN).
 *
 * FAULTS.  vm_fault runs on any CPU.  On an AP it never blocks: when it would
 * need a free frame it cannot get, or swap I/O, it says -EAGAIN and the
 * thread goes to CPU 0, where the K task retries with can_block (frames are
 * reserved before mm->lock is taken, since a task holding a spinlock must
 * not block). */
#include "uproc.h"
#include "mem.h"
#include "debug.h"
#include "clock.h"

extern uint64_t pt_pml4[];
int task_bkl_owner(void);                  /* task.c: the CPU that holds the kernel lock */

#define CHUNK_BYTES 0x200000ull
#define MM_MAX      4096

/* discord-perf: the area mm_vma found last, for each address space (by id).  The list is in address order, and a program
 * like Chromium (Discord) has thousands of areas: every fault, split, discard and fork walked it from its start for each
 * page, with mm->lock held, which the program's other threads spin on.  A walk starts at the hint now when the address lies
 * at or after it.  The hint is written and read with mm->lock held; whatever takes an area out of the list forgets it first
 * (unmap_locked, a merge in vma_insert), and an id that is given out or given back starts without one (mm_new, mm_put). */
static struct vma *vm_hint[MM_MAX];
static inline void vm_hint_drop(struct mm *mm) { if (mm->id < MM_MAX) vm_hint[mm->id] = 0; }

struct chunk {
    uint64_t base;
    struct chunk *prev, *next;             /* the list it is on */
    uint64_t map[8];                       /* a bit set: that frame is free */
    struct frame fr[512];
};
/* by slot, in one small array: searches read no chunk they do not need */
struct cinfo { uint16_t free; uint8_t kind, list; uint32_t tried; };
enum { CL_ANON, CL_FIX, CL_WHOLE, CL_NONE };   /* kind: the first two; list: partly free by kind, all free, full */
#define FR_HELD 0x10                       /* f->flags: taken by pm_alloc_row while it clears a run */
#define FR_FIX  0x20                       /* a program page that does not move (its futexes go by frame) */
/* security fix: struct frame's ref is 16 bits.  A count that reaches this stays there for good, and the frame is never
 * freed: one page lost, where a count that went round to 0 would give a page that is still mapped to somebody else. */
#define FR_REF_STUCK 0xFFFF
static struct cinfo *ci;
static struct chunk *cl_head[3];
static struct chunk **chunk_of;            /* by physical address >> 21 */
static uint64_t nslots;
static kspinlock pm_lock = KSPINLOCK_INIT;
static uint64_t nfree, ntotal;
static uint64_t reserve;
static int pm_full;                        /* the arenas hit the reserve */
/* sweep3: pm_full no longer latches.  It was set by the first pm_grow that found the arenas at the reserve and never
 * cleared, and the arenas never got anything back: after programs had once used most of the RAM the pool kept it all
 * (gigabytes of free frames) and the kernel's heap had the reserve and nothing else.  Now whole free chunks go back to
 * the arenas when the kernel runs short (give_back), and a grow tries again once the arenas have more than at its
 * last failure (full_at). */
static uint64_t full_at;
static struct chunk *spare;                /* records of chunks given back, for the next pm_grow (no kzalloc then) */
static uint32_t nspare;
static uint64_t give_ms;                   /* pm_free's last look for chunks to give back */
static uint64_t gave_chunks;               /* given back since the start */
static uint64_t gave_said, said_ms;        /* how many of them the log has told, and when */
#define KEEP_WHOLE 32                      /* whole free chunks the pool keeps for itself when it gives back */
#define GIVE_LOW   (32ull << 20)           /* the arenas below reserve + this: the kernel is short (a heap chunk) */
static struct mm *mm_tab[MM_MAX];
static uint32_t mm_next = 1;
static kspinlock mm_tab_lock = KSPINLOCK_INIT;

static void pm_setup(void)
{
    uint64_t top = mem_top();
    nslots = (top + CHUNK_BYTES - 1) / CHUNK_BYTES;
    ci = kzalloc(nslots * sizeof *ci);
    chunk_of = ci ? kzalloc(nslots * sizeof *chunk_of) : 0;
    long mb = kcmdline_int("vm.reserve_mb", 96);
    reserve = (uint64_t)(mb < 16 ? 16 : mb) << 20;
}

/* pm_lock held, all of these: c's free frames changed: onto the list it belongs on */
static void chunk_list(struct chunk *c)
{
    struct cinfo *i = &ci[c->base >> 21];
    int l = i->free == 512 ? CL_WHOLE : i->free ? i->kind : CL_NONE;
    if (l == i->list) return;
    if (i->list != CL_NONE) {
        if (c->prev) c->prev->next = c->next; else cl_head[i->list] = c->next;
        if (c->next) c->next->prev = c->prev;
    }
    i->list = (uint8_t)l;
    if (l == CL_NONE) return;
    c->prev = 0;
    c->next = cl_head[l];
    if (c->next) c->next->prev = c;
    cl_head[l] = c;
}

/* n frames of c from k on leave the free ones, or join them */
static void take_run(struct chunk *c, int k, int n, int kind, int flags)
{
    struct cinfo *i = &ci[c->base >> 21];
    if (i->free == 512) i->kind = (uint8_t)kind;
    for (int e = k + n; k < e; k++) {
        c->map[k >> 6] &= ~(1ull << (k & 63));
        c->fr[k] = (struct frame){ .ref = 1, .flags = (uint8_t)(FR_USED | flags) };
    }
    i->free = (uint16_t)(i->free - n);
    nfree -= (uint64_t)n;
    chunk_list(c);
}
static void give_frame(struct chunk *c, int k)
{
    c->fr[k].ref = 0;
    c->fr[k].flags = 0;
    c->fr[k].mmid = 0;
    c->map[k >> 6] |= 1ull << (k & 63);
    ci[c->base >> 21].free++;
    nfree++;
    chunk_list(c);
}

/* nch more chunks in a row, if the arenas can spare them */
static int pm_grow(uint64_t nch)
{
    struct chunk *cs[32];
    if (!chunk_of) return 0;
    uint64_t af = mem_arena_free();
    if (pm_full && af <= full_at) return 0;               /* sweep3: nothing came back since the last failure */
    if (af < reserve + nch * CHUNK_BYTES) { if (nch == 1) { pm_full = 1; full_at = af; } return 0; }
    for (uint64_t i = 0; i < nch; i++) {
        if (spare) {                                        /* sweep3: a record of a chunk given back */
            cs[i] = spare;
            spare = spare->next;
            nspare--;
            memset(cs[i], 0, sizeof *cs[i]);
        } else if (!(cs[i] = kzalloc(sizeof *cs[i]))) {
            while (i) kmfree(cs[--i]);
            return 0;
        }
    }
    uint64_t base = (uint64_t)(uintptr_t)kalloc_big_aligned(nch * CHUNK_BYTES, CHUNK_BYTES);
    if (!base || (base >> 21) + nch > nslots) {
        for (uint64_t i = 0; i < nch; i++) kmfree(cs[i]);
        if (nch == 1) { pm_full = 1; full_at = mem_arena_free(); }
        return 0;
    }
    pm_full = 0;
    for (uint64_t i = nch; i-- > 0; ) {
        struct chunk *c = cs[i];
        c->base = base + i * CHUNK_BYTES;
        memset(c->map, 0xFF, sizeof c->map);
        chunk_of[c->base >> 21] = c;
        ci[c->base >> 21] = (struct cinfo){ 512, CL_FIX, CL_NONE, 0 };
        chunk_list(c);
    }
    nfree += nch * 512;
    ntotal += nch * 512;
    return 1;
}

/* sweep3: pm_lock held, and the kernel lock (pm_alloc_row and move_out read chunk_of without pm_lock, under it).
 * Whole free chunks in a row go back to the arenas: a run of want, else the longest of at least least, while the pool
 * keeps KEEP_WHOLE whole free chunks besides.  The records go onto the spare list: the caller may hold the heap's
 * lock.  The number given back, or 0. */
/* give_back with `keep` whole chunks kept instead of KEEP_WHOLE.  The kernel's heap failing ends the desktop,
 * reads and the journal; a frame the pool lacks only means reclaim or swap.  So when the kernel is into its own reserve,
 * the pool keeps a few whole chunks only (give_check, vm_heap_room_keep) */
#define KERNEL_SHORT_KEEP 4
static uint64_t give_back_keep(uint64_t want, uint64_t least, uint64_t keep)
{
    uint64_t have = 0;
    for (struct chunk *c = cl_head[CL_WHOLE]; c && have < want + keep; c = c->next) have++;
    if (have < least + keep) return 0;
    uint64_t can = have - keep < want ? have - keep : want, run = 0, best = 0, bs = 0;
    for (uint64_t s = 0; s < nslots && best < can; s++) {
        run = chunk_of[s] && ci[s].free == 512 && ci[s].list == CL_WHOLE ? run + 1 : 0;
        if (run > best) { best = run; bs = s + 1 - run; }
    }
    if (best < least) return 0;
    uint64_t n = best < can ? best : can;
    for (uint64_t s = bs; s < bs + n; s++) {
        struct chunk *c = chunk_of[s];
        if (c->prev) c->prev->next = c->next; else cl_head[CL_WHOLE] = c->next;
        if (c->next) c->next->prev = c->prev;
        chunk_of[s] = 0;
        ci[s] = (struct cinfo){ 0, CL_FIX, CL_NONE, 0 };
        c->next = spare;
        spare = c;
        nspare++;
    }
    if (mem_give_back(bs << 21, n * CHUNK_BYTES)) {        /* no room to note it: the chunks stay in the pool */
        for (uint64_t k = 0; k < n; k++) {
            struct chunk *c = spare;
            spare = c->next;
            nspare--;
            chunk_of[c->base >> 21] = c;
            ci[c->base >> 21] = (struct cinfo){ 512, CL_FIX, CL_NONE, 0 };
            chunk_list(c);
        }
        return 0;
    }
    nfree -= n * 512;
    ntotal -= n * 512;
    gave_chunks += n;
    if (mem_arena_free() >= reserve + CHUNK_BYTES) pm_full = 0;   /* the pool may grow into it again */
    return n;
}
static uint64_t give_back(uint64_t want, uint64_t least)
{
    return give_back_keep(want, least, KEEP_WHOLE);
}

/* pm_lock held: a chunk just became wholly free.  When the kernel is short (the arenas under reserve + GIVE_LOW),
 * whole chunks go back until it is not, a heap chunk's worth at least; at most every 100 ms */
static void give_check(void)
{
    uint64_t af = mem_arena_free();
    if (af >= reserve + GIVE_LOW || task_bkl_owner() != smp_cpu_index()) return;
    uint64_t now = clock_ms();
    if (give_ms && now - give_ms < 100) return;
    give_ms = now;
    uint64_t want = (reserve + GIVE_LOW - af + CHUNK_BYTES - 1) / CHUNK_BYTES;
    give_back_keep(want < 16 ? 16 : want, 1, af < reserve ? KERNEL_SHORT_KEEP : KEEP_WHOLE);
    while (nspare > 64) {                                   /* the heap's lock is not ours here */
        struct chunk *c = spare;
        spare = c->next;
        nspare--;
        kmfree(c);
    }
}

/* heap.c's grow, with the heap's lock held: the arenas cannot give it bytes.  Free chunks in a row of the pool go back
 * for it, if the pool can spare them.  pm_lock only when it is free: its holder may wait for the heap's lock */
int vm_heap_room(uint64_t bytes)
{
    if (!chunk_of || !bytes || task_bkl_owner() != smp_cpu_index()) return 0;
    uint64_t n = (bytes + CHUNK_BYTES - 1) / CHUNK_BYTES;
    if (n > nslots) return 0;
    int got = 0;
    for (int i = 0; i < 4096 && !(got = kspin_trylock(&pm_lock)); i++) __asm__ volatile ("pause");
    if (!got) return 0;
    uint64_t g = give_back(n, n);
    kspin_unlock(&pm_lock);
    return g >= n;
}

/* vm_heap_room for the heap's smaller pieces (heap.c, grow_small): the pool keeps `keep` whole chunks only */
int vm_heap_room_keep(uint64_t bytes, uint64_t keep)
{
    if (!chunk_of || !bytes || task_bkl_owner() != smp_cpu_index()) return 0;
    uint64_t n = (bytes + CHUNK_BYTES - 1) / CHUNK_BYTES;
    if (n > nslots) return 0;
    int got = 0;
    for (int i = 0; i < 4096 && !(got = kspin_trylock(&pm_lock)); i++) __asm__ volatile ("pause");
    if (!got) return 0;
    uint64_t g = give_back_keep(n, n, keep);
    kspin_unlock(&pm_lock);
    return g >= n;
}

struct frame *pm_frame(uint64_t pa)
{
    uint64_t s = pa >> 21;
    if (!chunk_of || s >= nslots) return 0;
    struct chunk *c = __atomic_load_n(&chunk_of[s], __ATOMIC_RELAXED);   /* sweep3: once: a chunk may go back meanwhile */
    return c ? &c->fr[(pa >> 12) & 511] : 0;
}

uint64_t pm_alloc(int flags, int can_block)
{
    if (!chunk_of) pm_setup();
    for (int tries = 0; ; tries++) {
        uint64_t pa = 0;
        int kind = (flags & (FR_ANON | FR_FIX)) == FR_ANON ? CL_ANON : CL_FIX;
        kspin_lock(&pm_lock);
        struct chunk *c = cl_head[kind];
        if (!c && !cl_head[CL_WHOLE]) pm_grow(1);
        if (!c) c = cl_head[CL_WHOLE];
        if (!c) c = cl_head[kind ^ 1];
        if (c) {
            int w = 0;
            while (!c->map[w]) w++;
            int k = w * 64 + __builtin_ctzll(c->map[w]);
            pa = c->base + (uint64_t)k * PAGE_SIZE;
            take_run(c, k, 1, kind, flags);
        }
        int low = pm_full && nfree < 1024;
        kspin_unlock(&pm_lock);
        if (low) swap_kick();
        if (pa) {
            memset((void *)(uintptr_t)pa, 0, PAGE_SIZE);
            return pa;
        }
        if (!can_block) return 0;
        /* CPU 0 task: page something out, or end the biggest program.  reclaim
         * that only drops file pages (read again at once) must not hold off the OOM killer
         * forever: with swap full or off, 20 rounds without a frame for us are enough */
        if (swap_reclaim(64) > 0 && (tries < 20 || !swap_exhausted())) continue;
        struct uthread *me = ux_cur();
        if (me && (me->up->exiting || me->dead || (*proc_sigpend_ptr(me->p) & (1u << 9)))) return 0;
        if (tries > 200) return 0;
        oom_kill();
        task_sleep_ms(20);
    }
}

void pm_free(uint64_t pa)
{
    struct frame *f = pm_frame(pa);
    if (!f) panic("pm_free: %llx is not a program frame", (unsigned long long)pa);
    kspin_lock(&pm_lock);
    if (!f->ref) {
        kspin_unlock(&pm_lock);
        panic("pm_free: frame %llx freed twice", (unsigned long long)pa);
    }
    if (f->ref == FR_REF_STUCK) { kspin_unlock(&pm_lock); return; }   /* security fix: stuck for good (pm_ref) */
    uint64_t told = 0;
    if (--f->ref == 0) {
        give_frame(chunk_of[pa >> 21], (int)(pa >> 12) & 511);
        if (ci[pa >> 21].free == 512) {                     /* sweep3 */
            give_check();
            if (gave_said != gave_chunks && (!said_ms || clock_ms() - said_ms >= 600000)) {
                told = gave_chunks - gave_said;
                gave_said = gave_chunks;
                said_ms = clock_ms();
            }
        }
    }
    kspin_unlock(&pm_lock);
    if (told)
        klog(KLOG_INFO, "vm: %llu MiB of free program frames went back to the kernel's memory (%llu MiB free there now)",
             (unsigned long long)(told * 2), (unsigned long long)(mem_arena_free() >> 20));
}

static void pm_ref(uint64_t pa)
{
    static int stuck_said;
    struct frame *f = pm_frame(pa);
    int now_stuck = 0;
    kspin_lock(&pm_lock);
    if (f->ref != FR_REF_STUCK && ++f->ref == FR_REF_STUCK) now_stuck = 1;     /* security fix: it never goes round */
    kspin_unlock(&pm_lock);
    if (now_stuck && !__atomic_exchange_n(&stuck_said, 1, __ATOMIC_RELAXED))
        klog(KLOG_WARN, "vm: frame %llx has %d references: it stays for good (one page is lost)", (unsigned long long)pa, FR_REF_STUCK);
}
void pm_get(uint64_t pa) { pm_ref(pa); }       /* one more reference */

void pm_stats(uint64_t *total, uint64_t *fr, uint64_t *used)
{
    *total = ntotal;
    *fr = nfree;
    *used = ntotal - nfree;
}

/* how many pages programs may have in RAM: what is in the pool plus what
 * the arenas can still give */
uint64_t pm_limit_pages(void)
{
    uint64_t a = mem_arena_free();
    uint64_t more = a > reserve ? (a - reserve) / PAGE_SIZE : 0;
    return ntotal + (pm_full ? 0 : more);
}

/* -------------------------------------------------------------- mms */
struct mm *mm_by_id(uint32_t id)
{
    return id && id < MM_MAX ? mm_tab[id] : 0;
}

struct mm *mm_new(void)
{
    struct mm *mm = kzalloc(sizeof *mm);
    if (!mm) return 0;
    uint64_t pa = pm_alloc(FR_PT, 1);
    if (!pa) { kmfree(mm); return 0; }
    mm->pml4 = (uint64_t *)(uintptr_t)pa;
    mm->pml4[511] = pt_pml4[511];
    mm->users = 1;
    mm->mmap_top = MMAP_TOP;
    mm->ptpages = 1;
    kspin_lock(&mm_tab_lock);
    for (uint32_t i = 0; i < MM_MAX && !mm->id; i++) {
        uint32_t id = mm_next++;
        if (mm_next >= MM_MAX) mm_next = 1;
        if (id && !mm_tab[id]) { mm_tab[id] = mm; mm->id = id; vm_hint[id] = 0; }   /* discord-perf: vm_hint */
    }
    kspin_unlock(&mm_tab_lock);
    if (!mm->id) { pm_free(pa); kmfree(mm); return 0; }
    return mm;
}

static uint64_t *pt_next(struct mm *mm, uint64_t *table, uint32_t idx, int create)
{
    uint64_t e = table[idx];
    if (e & PTE_P) return (uint64_t *)(uintptr_t)(e & PTE_ADDR);
    if (!create) return 0;
    uint64_t pa = pm_alloc(FR_PT, 0);
    if (!pa) return 0;
    mm->ptpages++;
    table[idx] = pa | PTE_P | PTE_RW | PTE_US;
    return (uint64_t *)(uintptr_t)pa;
}

uint64_t *pte_walk(struct mm *mm, uint64_t va, int create)
{
    if (va >= USER_TOP) return 0;
    uint64_t *t = pt_next(mm, mm->pml4, (uint32_t)(va >> 39) & 511, create);
    if (!t) return 0;
    t = pt_next(mm, t, (uint32_t)(va >> 30) & 511, create);
    if (!t) return 0;
    t = pt_next(mm, t, (uint32_t)(va >> 21) & 511, create);
    if (!t) return 0;
    return &t[(va >> 12) & 511];
}

/* sweep3: va has no page table (pte_walk gave 0): where that empty stretch ends, the next 2 MiB, 1 GiB or 512 GiB.
 * madvise and mprotect went over big empty reservations 2 MiB or one page at a time (.NET's GC and Chromium reserve
 * hundreds of GB): madvise took 3-4 ms of CPU 0 a call on the test PC */
static uint64_t pt_hole_end(struct mm *mm, uint64_t va)
{
    uint64_t *t = pt_next(mm, mm->pml4, (uint32_t)(va >> 39) & 511, 0);
    if (!t) return (va | ((1ull << 39) - 1)) + 1;
    t = pt_next(mm, t, (uint32_t)(va >> 30) & 511, 0);
    if (!t) return (va | ((1ull << 30) - 1)) + 1;
    return (va | 0x1FFFFFull) + 1;
}

/* drop what one page-table entry holds; mm->lock held */
static void pte_drop(struct mm *mm, uint64_t *pte)
{
    uint64_t e = *pte;
    *pte = 0;
    if (!e) return;
    if (e & PTE_P) {
        uint64_t pa = e & PTE_ADDR;
        struct frame *f = pm_frame(pa);
        if (f && f->mmid == mm->id) f->mmid = 0;
        if (f) pm_free(pa);                 /* not a program frame: device memory (mm_insert_pages) */
        if (mm->rss) mm->rss--;
    } else if (e & PTE_SWAP) {
        swap_free_slot(e >> 12);
        if (mm->swapped) mm->swapped--;
    } else if (e & PTE_IOOUT) {
        struct frame *f = pm_frame(e & PTE_ADDR);
        if (f) f->mmid = 0;                 /* orphan: swap.c frees it when the write ends */
        if (mm->rss) mm->rss--;
    }
    /* PTE_IOIN: swap.c sees the entry changed and frees its frame and slot */
}

static void pt_free_level(struct mm *mm, uint64_t *t, int level)
{
    for (int i = 0; i < 512; i++) {
        if (level == 4 && i >= 256) break;
        uint64_t e = t[i];
        if (level == 1) {
            if (e) pte_drop(mm, &t[i]);
            continue;
        }
        if (!(e & PTE_P)) continue;
        pt_free_level(mm, (uint64_t *)(uintptr_t)(e & PTE_ADDR), level - 1);
        pm_free(e & PTE_ADDR);
        t[i] = 0;
    }
}

static void vma_free(struct vma *v);
void mm_put(struct mm *mm)
{
    if (!mm) return;
    kspin_lock(&mm->lock);
    int left = --mm->users;
    kspin_unlock(&mm->lock);
    if (left > 0) return;
    while (mm->io) swap_wait_io();
    kspin_lock(&mm->lock);
    pt_free_level(mm, mm->pml4, 4);
    kspin_unlock(&mm->lock);
    pm_free((uint64_t)(uintptr_t)mm->pml4);
    for (struct vma *v = mm->vmas, *n; v; v = n) { n = v->next; vma_free(v); }
    kspin_lock(&mm_tab_lock);
    mm_tab[mm->id] = 0;
    vm_hint_drop(mm);                       /* discord-perf */
    kspin_unlock(&mm_tab_lock);
    kmfree(mm);
}

/* -------------------------------------------------------------- VMAs */
struct vma *mm_vma(struct mm *mm, uint64_t va)
{
    struct vma *h = mm->id < MM_MAX ? vm_hint[mm->id] : 0;
    for (struct vma *v = h && va >= h->start ? h : mm->vmas; v; v = v->next) {
        if (va < v->start) return 0;
        if (va < v->end) {
            if (mm->id < MM_MAX) vm_hint[mm->id] = v;
            return v;
        }
    }
    return 0;
}

static void vma_insert(struct mm *mm, struct vma *n)
{
    struct vma **pp = &mm->vmas, *prev = 0;
    while (*pp && (*pp)->start < n->start) { prev = *pp; pp = &(*pp)->next; }
    n->next = *pp;
    *pp = n;
    /* merge with equal neighbours (brk and mmap grow in small steps) */
    struct vma *nx = n->next;
    if (n->file || (nx && nx->file) || (prev && prev->file)) return;    /* file mappings stay apart */
    vm_hint_drop(mm);                                                   /* discord-perf: a merge frees an area */
    if (nx && nx->start == n->end && nx->prot == n->prot && nx->flags == n->flags && !(n->flags & VM_STACK)) {
        n->end = nx->end;
        n->next = nx->next;
        kmfree(nx);
    }
    if (prev && prev->end == n->start && prev->prot == n->prot && prev->flags == n->flags &&
        !(n->flags & VM_STACK)) {
        prev->end = n->end;
        prev->next = n->next;
        kmfree(n);
    }
}

static void vma_free(struct vma *v)
{
    if (v->file && (v->flags & VM_FWRITE)) __atomic_sub_fetch(&v->file->wmaps, 1, __ATOMIC_SEQ_CST);
    if (v->file) v->file->ops->put(v->file);
    kmfree(v);
}

/* split so that `at` is a boundary; 0 or -ENOMEM */
static int vma_split(struct mm *mm, uint64_t at)
{
    (void)mm;
    struct vma *v = mm_vma(mm, at);
    if (!v || v->start == at) return 0;
    struct vma *n = kmalloc(sizeof *n);
    if (!n) return -ENOMEM;
    *n = *v;
    n->start = at;
    if (n->file) {
        n->file->ops->get(n->file);
        n->pgoff = v->pgoff + ((at - v->start) >> 12);
        if (n->flags & VM_FWRITE) __atomic_add_fetch(&n->file->wmaps, 1, __ATOMIC_SEQ_CST);
    }
    v->end = at;
    v->next = n;
    return 0;
}

/* remove [start, end) from the VMAs and the page tables; mm->lock held */
static int unmap_locked(struct mm *mm, uint64_t start, uint64_t end)
{
    if (vma_split(mm, start) || vma_split(mm, end)) return -ENOMEM;
    vm_hint_drop(mm);                                       /* discord-perf: areas leave the list */
    struct vma **pp = &mm->vmas;
    int touched = 0;
    while (*pp) {
        struct vma *v = *pp;
        if (v->start >= start && v->end <= end) {
            for (uint64_t a = v->start; a < v->end; a += PAGE_SIZE) {
                if (!(a & 0x1FFFFF) && a + 0x200000 <= v->end) {
                    /* skip whole empty 2 MiB stretches quickly */
                    uint64_t *p3 = pt_next(mm, mm->pml4, (uint32_t)(a >> 39) & 511, 0);
                    uint64_t *p2 = p3 ? pt_next(mm, p3, (uint32_t)(a >> 30) & 511, 0) : 0;
                    if (!p2 || !(p2[(a >> 21) & 511] & PTE_P)) { a = pt_hole_end(mm, a) - PAGE_SIZE; continue; }   /* sweep3: 1 GiB, 512 GiB */
                }
                uint64_t *pte = pte_walk(mm, a, 0);
                if (pte && *pte) { pte_drop(mm, pte); touched = 1; }
            }
            *pp = v->next;
            vma_free(v);
            continue;
        }
        pp = &v->next;
    }
    if (touched) tlb_shootdown(mm);
    return 0;
}

int mm_map(struct mm *mm, uint64_t start, uint64_t len, uint32_t prot, uint32_t flags)
{
    uint64_t end = start + len;
    if (start & 0xFFF || !len || end > USER_TOP || end < start) return -EINVAL;
    struct vma *n = kzalloc(sizeof *n);
    if (!n) return -ENOMEM;
    n->start = start;
    n->end = end;
    n->prot = prot;
    n->flags = flags;
    kspin_lock(&mm->lock);
    int r = unmap_locked(mm, start, end);
    if (!r) vma_insert(mm, n);
    kspin_unlock(&mm->lock);
    if (r) kmfree(n);
    return r;
}

int mm_map_file(struct mm *mm, uint64_t start, uint64_t len, uint32_t prot, uint32_t flags,
                struct vfile *file, uint64_t pgoff)
{
    uint64_t end = start + len;
    if (start & 0xFFF || !len || end > USER_TOP || end < start) return -EINVAL;
    struct vma *n = kzalloc(sizeof *n);
    if (!n) return -ENOMEM;
    n->start = start;
    n->end = end;
    n->prot = prot;
    n->flags = flags;
    n->file = file;
    n->pgoff = pgoff;
    file->ops->get(file);
    if ((flags & VM_SHARED) && (prot & PROT_WRITE)) {
        n->flags |= VM_FWRITE;
        __atomic_add_fetch(&file->wmaps, 1, __ATOMIC_SEQ_CST);
    }
    kspin_lock(&mm->lock);
    int r = unmap_locked(mm, start, end);
    if (!r) vma_insert(mm, n);
    kspin_unlock(&mm->lock);
    if (r) vma_free(n);
    return r;
}

int mm_unmap(struct mm *mm, uint64_t start, uint64_t len)
{
    uint64_t end = start + ((len + 0xFFF) & ~0xFFFull);
    if (start & 0xFFF || end > USER_TOP || end < start) return -EINVAL;
    kspin_lock(&mm->lock);
    int r = unmap_locked(mm, start, end);
    kspin_unlock(&mm->lock);
    return r;
}

static uint64_t pte_bits(uint32_t prot)
{
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return PTE_P;   /* PROT_NONE: no US */
    return PTE_P | PTE_US | ((prot & PROT_WRITE) ? PTE_RW : 0);
}

int mm_protect(struct mm *mm, uint64_t start, uint64_t len, uint32_t prot)
{
    uint64_t end = start + ((len + 0xFFF) & ~0xFFFull);
    if (start & 0xFFF || end > USER_TOP || end < start) return -EINVAL;
    kspin_lock(&mm->lock);
    for (uint64_t a = start; a < end; ) {
        struct vma *v = mm_vma(mm, a);
        if (!v) { kspin_unlock(&mm->lock); return -ENOMEM; }
        a = v->end;
    }
    if (vma_split(mm, start) || vma_split(mm, end)) { kspin_unlock(&mm->lock); return -ENOMEM; }
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (v->end <= start || v->start >= end) continue;
        v->prot = prot;
        for (uint64_t a = v->start; a < v->end; a += PAGE_SIZE) {
            uint64_t *pte = pte_walk(mm, a, 0);
            if (!pte) { a = pt_hole_end(mm, a) - PAGE_SIZE; continue; }      /* sweep3: no table, nothing to change */
            if (!(*pte & PTE_P)) continue;
            uint64_t pa = *pte & PTE_ADDR;
            uint64_t bits = pte_bits(prot);
            struct frame *f = pm_frame(pa);
            if ((bits & PTE_RW) && !(v->flags & VM_SHARED) && f && f->ref > 1) bits &= ~PTE_RW;  /* still COW */
            *pte = pa | bits | (*pte & (PTE_A | PTE_D | 0x018ull));   /* keeps a device page's PWT/PCD */
        }
    }
    tlb_shootdown(mm);
    kspin_unlock(&mm->lock);
    return 0;
}

/* a free range of len bytes (at hint if that is free), with mm->lock held */
static uint64_t find_free_locked(struct mm *mm, uint64_t len, uint64_t hint)
{
    uint64_t res = 0;
    if (hint && !(hint & 0xFFF) && hint + len <= USER_TOP && hint >= USER_MIN) {
        int clash = 0;
        for (struct vma *v = mm->vmas; v; v = v->next)
            if (v->start < hint + len && v->end > hint) { clash = 1; break; }
        if (!clash) res = hint;
    }
    if (!res) {
        uint64_t floor = mm->brk + (1ull << 30);
        uint64_t s = mm->mmap_top - len;
        for (int guard = 0; guard < 100000 && s >= floor; guard++) {
            struct vma *hit = 0;
            for (struct vma *v = mm->vmas; v; v = v->next)
                if (v->start < s + len && v->end > s) { hit = v; break; }
            if (!hit) { res = s; break; }
            if (hit->start < len) break;
            s = hit->start - len;
        }
    }
    return res;
}

uint64_t mm_find_free(struct mm *mm, uint64_t len, uint64_t hint)
{
    len = (len + 0xFFF) & ~0xFFFull;
    kspin_lock(&mm->lock);
    uint64_t res = find_free_locked(mm, len, hint);
    kspin_unlock(&mm->lock);
    return res;
}

/* find a free range and hold it with a PROT_NONE placeholder
 * in one step, so two threads' mmap calls can never pick the same range (the
 * second mm_map used to unmap the first one's mapping).  The caller maps over
 * the placeholder, or unmaps it on failure.  0 when there is no room. */
uint64_t mm_reserve(struct mm *mm, uint64_t len, uint64_t hint)
{
    len = (len + 0xFFF) & ~0xFFFull;
    struct vma *n = kzalloc(sizeof *n);
    if (!n) return 0;
    kspin_lock(&mm->lock);
    uint64_t res = find_free_locked(mm, len, hint);
    if (res) {
        n->start = res;
        n->end = res + len;
        vma_insert(mm, n);
    }
    kspin_unlock(&mm->lock);
    if (!res) kmfree(n);
    return res;
}

/* -------------------------------------------------------------- faults */
#define F_SWAPIN  1
#define F_IOWAIT  2
#define F_NOMEM   3
#define F_SIGBUS  4
#define F_FILEIO  5                                        /* a file page to read first (vm_vfile_fill) */
/* a vfile page() may return VFILE_IO (not in memory yet): vm_fault
 * then calls vm_vfile_fill (linux.c's file page cache) with no lock held, on
 * CPU 0 in a task, and retries.  Kept out of uproc.h so the module ABI stays */
#define VFILE_IO 2ull
int (*vm_vfile_fill)(struct vfile *f, uint64_t idx);

static uint64_t take_frame(uint64_t *spare, int *nspare, int flags)
{
    if (flags != FR_ANON) {                                /* the spares are for pages that move */
        uint64_t pa = pm_alloc(flags, 0);
        if (pa) return pa;
    }
    if (*nspare > 0) {
        uint64_t pa = spare[--*nspare];
        pm_frame(pa)->flags = (uint8_t)(FR_USED | flags);
        return pa;
    }
    return pm_alloc(flags, 0);
}

static void set_owner(uint64_t pa, struct mm *mm, uint64_t va)
{
    struct frame *f = pm_frame(pa);
    if (!f) return;
    f->flags |= FR_ANON;
    f->mmid = mm->id;
    f->va = va;
}

/* page-table pages from the spares first; mm->lock held */
static uint64_t *walk_spare(struct mm *mm, uint64_t va, uint64_t *spare, int *nspare)
{
    uint64_t *t = mm->pml4;
    int sh[3] = { 39, 30, 21 };
    for (int l = 0; l < 3; l++) {
        uint32_t i = (uint32_t)(va >> sh[l]) & 511;
        if (!(t[i] & PTE_P)) {
            uint64_t pa = take_frame(spare, nspare, FR_PT);
            if (!pa) return 0;
            mm->ptpages++;
            t[i] = pa | PTE_P | PTE_RW | PTE_US;
        }
        t = (uint64_t *)(uintptr_t)(t[i] & PTE_ADDR);
    }
    return &t[(va >> 12) & 511];
}

static int fault_locked(struct mm *mm, uint64_t va, uint32_t err, uint64_t *spare, int *nspare)
{
    struct vma *v = mm_vma(mm, va);
    if (!v) return -EFAULT;
    int write = (err & 2) != 0;
    if (write && !(v->prot & PROT_WRITE)) return -EFAULT;
    if (!(v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return -EFAULT;
    uint64_t *pte = walk_spare(mm, va, spare, nspare);
    if (!pte) return F_NOMEM;
    uint64_t e = *pte;
    if (v->file && !e) {                                   /* a file page (memfd) */
        uint64_t pa = v->file->ops->page(v->file, v->pgoff + ((va - v->start) >> 12), spare, nspare);
        if (!pa) return F_NOMEM;
        if (pa == VFILE_EOF) return F_SIGBUS;
        if (pa == VFILE_IO) return F_FILEIO;
        if ((v->flags & VM_SHARED) || !write) {
            uint64_t bits = pte_bits(v->prot);
            if (!(v->flags & VM_SHARED)) bits &= ~PTE_RW;   /* private: copy on the first write */
            *pte = pa | bits | PTE_A | (write ? PTE_D : 0);
        } else {
            uint64_t n = take_frame(spare, nspare, FR_ANON | FR_FIX);
            if (!n) { pm_free(pa); return F_NOMEM; }
            memcpy((void *)(uintptr_t)n, (void *)(uintptr_t)pa, PAGE_SIZE);
            pm_free(pa);
            set_owner(n, mm, va);
            *pte = n | pte_bits(v->prot) | PTE_A | PTE_D;
        }
        mm->rss++;
        return 0;
    }
    if (e & PTE_P) {
        if (!(e & PTE_US)) return -EFAULT;
        if (!write || (e & PTE_RW)) return 0;           /* another CPU fixed it already */
        uint64_t old = e & PTE_ADDR;
        struct frame *f = pm_frame(old);
        if (v->flags & VM_SHARED || (f && f->ref == 1)) {
            *pte = e | PTE_RW | PTE_A | PTE_D;
            if (f && !(v->flags & VM_SHARED)) set_owner(old, mm, va);
            return 0;
        }
        uint64_t n = take_frame(spare, nspare, v->file ? FR_ANON | FR_FIX : FR_ANON);
        if (!n) return F_NOMEM;
        memcpy((void *)(uintptr_t)n, (void *)(uintptr_t)old, PAGE_SIZE);
        set_owner(n, mm, va);
        *pte = n | PTE_P | PTE_US | PTE_RW | PTE_A | PTE_D;
        if (f && f->mmid == mm->id && f->va == va) f->mmid = 0;
        pm_free(old);
        tlb_shootdown(mm);
        return 0;
    }
    if (!e) {
        uint64_t n = take_frame(spare, nspare, FR_ANON);
        if (!n) return F_NOMEM;
        set_owner(n, mm, va);
        *pte = n | pte_bits(v->prot) | PTE_A | (write ? PTE_D : 0);
        mm->rss++;
        return 0;
    }
    if (e & PTE_SWAP) return F_SWAPIN;
    if (e & PTE_IOOUT) {
        /* being written to swap: take it back (swap.c sees the entry
         * changed and only frees the slot) */
        uint64_t pa = e & PTE_ADDR;
        *pte = pa | pte_bits(v->prot) | PTE_A | (write ? PTE_D : 0);
        struct frame *f = pm_frame(pa);
        if (f) { f->mmid = mm->id; f->va = va; }
        return 0;
    }
    return F_IOWAIT;                                       /* PTE_IOIN */
}

int vm_fault(struct mm *mm, uint64_t va, uint32_t err, int can_block)
{
    uint64_t spare[4];
    int nspare = 0, r;
    va &= ~0xFFFull;
    if (va >= USER_TOP) return -EFAULT;
    for (int tries = 0; ; tries++) {
        if (can_block) {
            while (nspare < 4) {
                uint64_t pa = pm_alloc(FR_ANON, 1);
                if (!pa) break;
                spare[nspare++] = pa;
            }
            if (!nspare) return -ENOMEM;
        }
        kspin_lock(&mm->lock);
        r = fault_locked(mm, va, err, spare, &nspare);
        kspin_unlock(&mm->lock);
        if (r == F_NOMEM) {
            if (!can_block || tries > 50) { r = can_block ? -ENOMEM : -EAGAIN; break; }
            continue;
        }
        if (r == F_SIGBUS) { r = -ENXIO; break; }
        if (r == F_FILEIO) {                               /* read the page in, outside mm->lock */
            if (!can_block) { r = -EAGAIN; break; }
            kspin_lock(&mm->lock);
            struct vma *v = mm_vma(mm, va);
            struct vfile *f = v ? v->file : 0;
            uint64_t idx = v ? v->pgoff + ((va - v->start) >> 12) : 0;
            if (f) f->ops->get(f);
            kspin_unlock(&mm->lock);
            if (!f) continue;                              /* unmapped meanwhile: the retry says so */
            int fr = vm_vfile_fill ? vm_vfile_fill(f, idx) : -EIO;
            f->ops->put(f);
            if (fr == -ENOMEM && tries < 50) continue;
            if (fr) { r = fr == -ENOMEM ? -ENOMEM : -ENXIO; break; }
            if (tries > 1000) { r = -EIO; break; }
            continue;
        }
        if (r == F_SWAPIN || r == F_IOWAIT) {
            if (!can_block) { r = -EAGAIN; break; }
            if (r == F_IOWAIT) swap_wait_io();
            else {
                int s = swap_in(mm, va);
                if (s && s != -EAGAIN) { r = s; break; }
            }
            if (tries > 1000) { r = -EIO; break; }
            continue;
        }
        break;
    }
    while (nspare > 0) pm_free(spare[--nspare]);
    return r;
}

/* -------------------------------------------------------------- copies */
static int ucopy(struct mm *mm, uint64_t uva, uint8_t *k, size_t n, int write, int can_block)
{
    while (n) {
        uint64_t off = uva & 0xFFF;
        size_t c = PAGE_SIZE - off;
        if (c > n) c = n;
        if (uva < USER_MIN || uva >= USER_TOP || USER_TOP - uva < c) return -EFAULT;
        kspin_lock(&mm->lock);
        uint64_t *pte = pte_walk(mm, uva, 0);
        uint64_t e = pte ? *pte : 0;
        int ok = (e & PTE_P) && (e & PTE_US) && (!write || (e & PTE_RW));
        if (ok) {
            uint8_t *page = (uint8_t *)(uintptr_t)((e & PTE_ADDR) + off);
            if (write) memcpy(page, k, c);
            else memcpy(k, page, c);
            *pte = e | PTE_A | (write ? PTE_D : 0);
        }
        kspin_unlock(&mm->lock);
        if (!ok) {
            int r = vm_fault(mm, uva, write ? 6 : 4, can_block);
            if (r) return r == -EAGAIN ? -EAGAIN : -EFAULT;
            continue;
        }
        uva += c;
        k += c;
        n -= c;
    }
    return 0;
}

int ucopy_in(struct mm *mm, void *dst, uint64_t src, size_t n, int can_block)
{
    return ucopy(mm, src, (uint8_t *)dst, n, 0, can_block);
}

int ucopy_out(struct mm *mm, uint64_t dst, const void *src, size_t n, int can_block)
{
    return ucopy(mm, dst, (uint8_t *)(uintptr_t)src, n, 1, can_block);
}

int uzero(struct mm *mm, uint64_t dst, size_t n, int can_block)
{
    static const uint8_t z[256];
    while (n) {
        size_t c = n > sizeof z ? sizeof z : n;
        int r = ucopy(mm, dst, (uint8_t *)(uintptr_t)z, c, 1, can_block);
        if (r) return r;
        dst += c;
        n -= c;
    }
    return 0;
}

int ustr_in(struct mm *mm, char *dst, uint64_t src, size_t cap, int can_block)
{
    size_t i = 0;
    while (i < cap) {
        uint64_t off = src & 0xFFF;
        size_t c = PAGE_SIZE - off;
        if (c > cap - i) c = cap - i;
        int r = ucopy(mm, src, (uint8_t *)dst + i, c, 0, can_block);
        if (r) return r;
        for (size_t k = 0; k < c; k++)
            if (!dst[i + k]) return (int)(i + k);
        i += c;
        src += c;
    }
    return -ENAMETOOLONG;
}

/* -------------------------------------------------------------- device pages */
int mm_insert_pages(struct mm *mm, uint64_t addr, const uint64_t *pages, uint64_t n, uint32_t prot, int wc)
{
    uint64_t bits = PTE_P | PTE_US | PTE_A | PTE_D | ((prot & PROT_WRITE) ? PTE_RW : 0) | (wc ? 0x008ull : 0);  /* PWT: PAT 1, WC */
    kspin_lock(&mm->lock);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t *pte = pte_walk(mm, addr + i * PAGE_SIZE, 1);
        if (!pte) { kspin_unlock(&mm->lock); return -ENOMEM; }
        if (*pte) pte_drop(mm, pte);
        uint64_t pa = pages[i] & PTE_ADDR;
        if (pm_frame(pa)) pm_ref(pa);
        *pte = pa | bits;
        mm->rss++;
    }
    kspin_unlock(&mm->lock);
    tlb_shootdown(mm);
    return 0;
}

/* -------------------------------------------------------------- fork */
/* copy one level of page tables; both mm locks held */
static int fork_level(struct mm *dst, struct mm *src, uint64_t *s, uint64_t *d, int level, uint64_t base)
{
    for (int i = 0; i < 512; i++) {
        if (level == 4 && i >= 256) break;
        uint64_t e = s[i];
        uint64_t va = base + ((uint64_t)i << (12 + 9 * (level - 1)));
        if (level > 1) {
            if (!(e & PTE_P)) continue;
            uint64_t pa = pm_alloc(FR_PT, 0);
            if (!pa) return -ENOMEM;
            dst->ptpages++;
            d[i] = pa | PTE_P | PTE_RW | PTE_US;
            int r = fork_level(dst, src, (uint64_t *)(uintptr_t)(e & PTE_ADDR), (uint64_t *)(uintptr_t)pa,
                               level - 1, va);
            if (r) return r;
            continue;
        }
        if (!e) continue;
        if (e & PTE_P) {
            struct vma *v = mm_vma(src, va);
            uint64_t pa = e & PTE_ADDR;
            if (v && !(v->flags & VM_SHARED) && (e & PTE_RW)) {
                e &= ~PTE_RW;
                s[i] = e;
            }
            if (pm_frame(pa)) pm_ref(pa);
            d[i] = e;
            dst->rss++;
        } else if (e & PTE_SWAP) {
            swap_dup_slot(e >> 12);
            d[i] = e;
            dst->swapped++;
        }
    }
    return 0;
}

struct mm *mm_fork(struct mm *src)
{
    for (int tries = 0; tries < 20; tries++) {
        while (src->io) swap_wait_io();
        struct mm *mm = mm_new();
        if (!mm) return 0;
        kspin_lock(&src->lock);
        if (src->io) {
            kspin_unlock(&src->lock);
            mm_put(mm);
            continue;
        }
        int r = 0;
        struct vma **tail = &mm->vmas;              /* discord-perf: in the same order, at the end (vma_insert walked the list for each) */
        for (struct vma *v = src->vmas; v && !r; v = v->next) {
            struct vma *n = kmalloc(sizeof *n);
            if (!n) { r = -ENOMEM; break; }
            *n = *v;
            n->next = 0;
            if (n->file) n->file->ops->get(n->file);
            if (n->file && (n->flags & VM_FWRITE)) __atomic_add_fetch(&n->file->wmaps, 1, __ATOMIC_SEQ_CST);
            *tail = n;
            tail = &n->next;
        }
        if (!r) r = fork_level(mm, src, src->pml4, mm->pml4, 4, 0);
        mm->brk_start = src->brk_start;
        mm->brk = src->brk;
        mm->mmap_top = src->mmap_top;
        tlb_shootdown(src);
        kspin_unlock(&src->lock);
        if (!r) return mm;
        mm_put(mm);
        /* out of frames for page tables: make some room and try again */
        uint64_t pa = pm_alloc(FR_PT, 1);
        if (!pa) return 0;
        pm_free(pa);
    }
    return 0;
}

/* -------------------------------------------------------------- swap.ko's side (swap.c) */
uint64_t vm_pte_bits(uint32_t prot) { return pte_bits(prot); }

void vm_set_owner(uint64_t pa, struct mm *mm, uint64_t va) { set_owner(pa, mm, va); }

int vm_pool_low(void)
{
    return pm_full && nfree < 4096;
}

/* swap.c marks the address spaces of the foreground app (the
 * focused window's process and its descendants); reclaim leaves them alone
 * while anything else can give memory back */
uint8_t vm_mm_prot[MM_MAX];

/* madvise(MADV_DONTNEED) on private memory: drop the pages (they read as zero) */
int mm_discard(struct mm *mm, uint64_t start, uint64_t len)
{
    uint64_t end = start + ((len + 0xFFF) & ~0xFFFull);
    if (start & 0xFFF || end > USER_TOP || end < start) return -EINVAL;
    kspin_lock(&mm->lock);
    int touched = 0;
    /* discord-perf: area by area; it looked the area up again for every page (0.7 ms a madvise with Discord) */
    for (struct vma *v = mm->vmas; v && v->start < end; v = v->next) {
        if (v->end <= start || (v->flags & VM_SHARED)) continue;
        uint64_t e = v->end < end ? v->end : end;
        for (uint64_t a = v->start > start ? v->start : start; a < e; a += PAGE_SIZE) {
            uint64_t *pte = pte_walk(mm, a, 0);
            if (!pte) { a = pt_hole_end(mm, a) - PAGE_SIZE; continue; }      /* sweep3: past the whole empty stretch */
            if (*pte && !(*pte & (PTE_IOIN))) { pte_drop(mm, pte); touched = 1; }
        }
    }
    if (touched) tlb_shootdown(mm);
    kspin_unlock(&mm->lock);
    return 0;
}

/* Physically contiguous frames for memfd/shm pools (the compositor reads a
 * client's buffer straight through the identity map), windows, the shell's
 * layers: zeroed, each with one reference and freed one by one.  Below 2 MiB
 * they lie in one chunk; more starts at a chunk (2 MiB aligned).
 * pages <= 512 * 32 (64 MiB).
 *
 * Free frames in a row in the pool first, then whole free
 * chunks, then new ones from the arenas.  0 when there are none: the callers
 * that can do with single pages (memfd, the GPU's buffers) take those. */
static int run_in(struct chunk *c, int n)                 /* n free frames in a row in c: the first, or -1 */
{
    int run = 0;
    for (int k = 0; k < 512; k++) {
        if (!run && !(k & 63) && !c->map[k >> 6]) { k += 63; continue; }
        run = c->map[k >> 6] >> (k & 63) & 1 ? run + 1 : 0;
        if (run == n) return k - n + 1;
    }
    return -1;
}

static void take_row(uint64_t slot, int k, uint64_t pages, int flags)
{
    for (; pages; slot++, k = 0) {
        int n = pages < 512 ? (int)pages : 512;
        take_run(chunk_of[slot], k, n, CL_FIX, flags);
        pages -= (uint64_t)n;
    }
}

static uint64_t row_free(uint64_t pages)                  /* pm_lock held */
{
    if (pages < 512) {
        for (int l = CL_FIX; ; l = CL_ANON) {
            for (struct chunk *c = cl_head[l]; c; c = c->next) {
                int k = ci[c->base >> 21].free >= pages ? run_in(c, (int)pages) : -1;
                if (k >= 0) { take_row(c->base >> 21, k, pages, 0); return c->base + (uint64_t)k * PAGE_SIZE; }
            }
            if (l == CL_ANON) return 0;
            struct chunk *c = cl_head[CL_WHOLE];
            if (!c && pm_grow(1)) c = cl_head[CL_WHOLE];
            if (c) { take_row(c->base >> 21, 0, pages, 0); return c->base; }
        }
    }
    uint64_t nch = (pages + 511) / 512, run = 0;
    for (int t = 0; t < 2; t++) {
        for (uint64_t s = 0; s < nslots; s++) {
            run = ci[s].free == 512 ? run + 1 : 0;
            if (run == nch) { s -= nch - 1; take_row(s, 0, pages, 0); return s << 21; }
        }
        if (!pm_grow(nch)) break;
    }
    return 0;
}

uint64_t pm_alloc_contig(uint64_t pages)
{
    if (!chunk_of) pm_setup();
    if (!chunk_of || !pages || pages > 512 * 32) return 0;
    kspin_lock(&pm_lock);
    uint64_t base = row_free(pages);
    int low = pm_full && nfree < 1024;
    kspin_unlock(&pm_lock);
    if (low) swap_kick();
    if (base) memset((void *)(uintptr_t)base, 0, (size_t)(pages * PAGE_SIZE));
    return base;
}

/* can the page in f be moved (a first look, no lock): a program's own page */
static int can_move(const struct frame *f)
{
    return (f->flags & (FR_ANON | FR_PT | FR_BUSY | FR_FIX | FR_HELD)) == FR_ANON && f->ref == 1 && f->mmid;
}

/* kernel lock held: the program pages in the frames [base, base + pages) go to other
 * frames, and theirs become held.  Each address space once: its entries are
 * cleared, no CPU has them any more, the pages are copied, the entries come
 * back; mm->lock keeps every fault and copy out meanwhile.  0: one would not. */
static int move_out(uint64_t base, uint64_t pages, uint32_t *moved)
{
    enum { N = 64 };
    static struct { uint64_t *pte, e; uint32_t i; } m[N];
    for (uint64_t i = 0; i < pages; i++) {
        struct frame *f = pm_frame(base + i * PAGE_SIZE);
        if (f->flags & FR_HELD) continue;
        struct mm *mm = can_move(f) ? mm_by_id(f->mmid) : 0;
        if (!mm) return 0;
        int n = 0, done = 0;
        kspin_lock(&mm->lock);
        for (uint64_t j = i; j < pages && n < N; j++) {
            uint64_t pa = base + j * PAGE_SIZE;
            struct frame *g = pm_frame(pa);
            if (!can_move(g) || g->mmid != mm->id) continue;
            uint64_t *pte = pte_walk(mm, g->va, 0);
            struct vma *v = mm_vma(mm, g->va);
            if (!pte || !v || v->file || (v->flags & VM_SHARED) || !(*pte & PTE_P) || (*pte & PTE_ADDR) != pa) continue;
            m[n].pte = pte;
            m[n].e = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
            m[n++].i = (uint32_t)j;
        }
        if (n) tlb_shootdown(mm);
        for (int k = 0; k < n; k++) {
            uint64_t pa = base + (uint64_t)m[k].i * PAGE_SIZE, to = pm_alloc(FR_ANON, 0);
            if (!to) { *m[k].pte = m[k].e; continue; }
            struct frame *g = pm_frame(pa);
            memcpy((void *)(uintptr_t)to, (void *)(uintptr_t)pa, PAGE_SIZE);
            set_owner(to, mm, g->va);
            *m[k].pte = to | (m[k].e & ~PTE_ADDR);
            g->mmid = 0;
            g->flags = FR_USED | FR_HELD;
            done++;
        }
        kspin_unlock(&mm->lock);
        *moved += (uint32_t)done;
        if (!(f->flags & FR_HELD)) return 0;
    }
    return 1;
}

/* where in the chunks from slot s on `pages` frames in a row cost the fewest
 * moves: the first frame, or -1 when some page there cannot move */
static int row_cost(uint64_t s, uint64_t pages)
{
    int best = -1, cost = 0, start = 0, least = 513;
    if (pages >= 512) {
        for (uint64_t i = 0; i < pages; i++) {
            const struct frame *f = &chunk_of[s + i / 512]->fr[i & 511];
            if (f->ref && !can_move(f)) return -1;
        }
        return 0;
    }
    const struct frame *fr = chunk_of[s]->fr;
    for (int k = 0; k < 512; k++) {
        if (fr[k].ref && !can_move(&fr[k])) { start = k + 1; cost = 0; continue; }
        cost += fr[k].ref != 0;
        if (k - start == (int)pages) cost -= fr[start++].ref != 0;
        if (k - start == (int)pages - 1 && cost < least) { least = cost; best = start; }
    }
    return best;
}

/* As pm_alloc_contig, for those who cannot do without (a window's pixels, the
 * Start menu): when free RAM is in pieces, program pages are moved out of the
 * way, from the emptiest chunks first.  Under the kernel lock (it keeps address
 * spaces alive); never waits. */
uint64_t pm_alloc_row(uint64_t pages)
{
    uint64_t base = pm_alloc_contig(pages);
    if (base || !chunk_of || !pages || pages > 512 * 32 || task_bkl_owner() != smp_cpu_index()) return base;
    static uint32_t round;
    uint64_t t0 = clock_us(), nch = (pages + 511) / 512;
    uint32_t moved = 0;
    int looks = 0;
    round++;
    for (int tries = 0; tries < 4 && looks < 256 && nfree > pages + 64; looks++) {
        uint64_t s = nslots, most = 0;
        for (uint64_t i = 0; i + nch <= nslots; i++) {
            uint64_t sum = 0;
            uint64_t j = 0;
            for (; j < nch && chunk_of[i + j]; j++) sum += 1 + ci[i + j].free + (ci[i + j].kind == CL_ANON ? 512 : 0);
            if (j == nch && ci[i].tried != round && sum > most) { most = sum; s = i; }
        }
        if (s == nslots) break;
        ci[s].tried = round;
        int k = row_cost(s, pages);
        if (k < 0) continue;
        tries++;
        base = (s << 21) + (uint64_t)k * PAGE_SIZE;
        for (int pass = 0; pass < 2; pass++) {             /* the free ones are held, then the others become so */
            kspin_lock(&pm_lock);
            for (uint64_t i = 0; i < pages; i++) {
                struct chunk *c = chunk_of[(base >> 21) + ((uint64_t)k + i) / 512];
                int q = (int)(((uint64_t)k + i) & 511);
                if (!c->fr[q].ref) take_run(c, q, 1, CL_FIX, FR_HELD);
            }
            kspin_unlock(&pm_lock);
            if (move_out(base, pages, &moved)) break;
        }
        uint64_t held = 0;
        for (uint64_t i = 0; i < pages; i++) held += (pm_frame(base + i * PAGE_SIZE)->flags & FR_HELD) != 0;
        for (uint64_t i = 0; i < pages; i++) {
            struct frame *f = pm_frame(base + i * PAGE_SIZE);
            if (!(f->flags & FR_HELD)) continue;
            f->flags = FR_USED;
            if (held < pages) pm_free(base + i * PAGE_SIZE);
        }
        if (held == pages) {
            memset((void *)(uintptr_t)base, 0, (size_t)(pages * PAGE_SIZE));
            klog(KLOG_INFO, "vm: %llu pages in a row: moved %u, %llu us", (unsigned long long)pages, moved,
                 (unsigned long long)(clock_us() - t0));
            return base;
        }
    }
    swap_kick();
    klog(KLOG_WARN, "vm: no %llu pages in a row (%llu free, %u moved, %d looks, %llu us)", (unsigned long long)pages,
         (unsigned long long)nfree, moved, looks, (unsigned long long)(clock_us() - t0));
    return 0;
}

/* the physical page under a program address, faulted in (CPU 0 task);
 * 0 when it is not mapped (or not writable, with write) */
/* file f shrank to `from` pages: every mapping drops its pages
 * from there on (they fault in again: SIGBUS past the end, fresh zero pages
 * after a regrow).  CPU 0, never blocks. */
void vm_file_truncated(struct vfile *f, uint64_t from)
{
    for (uint32_t id = 1; id < MM_MAX; id++) {
        struct mm *mm = mm_tab[id];
        if (!mm || mm->users <= 0) continue;
        int touched = 0;
        kspin_lock(&mm->lock);
        for (struct vma *v = mm->vmas; v; v = v->next) {
            if (v->file != f) continue;
            uint64_t npg = (v->end - v->start) >> 12;
            for (uint64_t i = from > v->pgoff ? from - v->pgoff : 0; i < npg; i++) {
                uint64_t *pte = pte_walk(mm, v->start + (i << 12), 0);
                if (pte && *pte) { pte_drop(mm, pte); touched = 1; }
            }
        }
        if (touched) tlb_shootdown(mm);
        kspin_unlock(&mm->lock);
    }
}

uint64_t vm_user_pa(struct mm *mm, uint64_t va, int write)
{
    for (int tries = 0; tries < 4; tries++) {
        kspin_lock(&mm->lock);
        uint64_t *pte = pte_walk(mm, va, 0);
        uint64_t e = pte ? *pte : 0;
        kspin_unlock(&mm->lock);
        if ((e & PTE_P) && (e & PTE_US) && (!write || (e & PTE_RW))) return (e & PTE_ADDR) | (va & 0xFFF);
        if (vm_fault(mm, va, write ? 6 : 4, 1)) return 0;
    }
    return 0;
}

/* -------------------------------------------------------------- file pages, reports */
/* linux.c's file page cache: its ops (the pages of such a VMA can be dropped
 * and read again: clean, read-only) and its trim (frees up to `want` cached
 * pages that no page table maps; *cached: the pages it holds after) */
const struct vfile_ops *vm_vfile_clean;
uint64_t (*vm_vfile_trim)(uint64_t want, uint64_t *cached);

static volatile int fg_pid;
void vm_set_foreground(int pid) { fg_pid = pid; }
int  vm_foreground(void) { return fg_pid; }

uint64_t vm_cache_pages(void)
{
    uint64_t c = 0;
    if (vm_vfile_trim) vm_vfile_trim(0, &c);
    return c;
}

/* CPU 0 task: give back up to `want` frames of the shared file cache: first
 * the cached pages nobody maps, then file pages not used lately are taken
 * out of page tables (a second chance as for swap; pass 0 spares the
 * foreground app) and the cache frees those no table maps any more.  They
 * are read again from the file on the next touch.  Frames freed. */
int vm_drop_file(int want, int pass)
{
    static uint32_t cursor = 1;
    static uint64_t idle_until[2];                  /* a scan found nothing: no new one for 200 ms */
    if (!vm_vfile_trim || want <= 0) return 0;
    int freed = (int)vm_vfile_trim((uint64_t)want, 0);
    if (freed >= want || !vm_vfile_clean || clock_ms() < idle_until[pass & 1]) return freed;
    uint64_t dropped = 0, goal = (uint64_t)(want - freed) * 2, budget = 1u << 18;
    for (uint32_t k = 1; k < MM_MAX && dropped < goal && budget; k++) {
        uint32_t id = cursor;
        cursor = cursor + 1 >= MM_MAX ? 1 : cursor + 1;
        struct mm *mm = mm_tab[id];
        if (!mm || mm->users <= 0 || (!pass && vm_mm_prot[id])) continue;
        int touched = 0;
        kspin_lock(&mm->lock);
        for (struct vma *v = mm->vmas; v && budget; v = v->next) {
            if (!v->file || v->file->ops != vm_vfile_clean || (v->flags & VM_SHARED)) continue;
            for (uint64_t a = v->start; a < v->end && budget; a += PAGE_SIZE) {
                budget--;
                uint64_t *pte = pte_walk(mm, a, 0);
                if (!pte) { a = (a | 0x1FFFFF) - (PAGE_SIZE - 1); continue; }   /* no table: the next 2 MiB */
                uint64_t e = *pte;
                if (!(e & PTE_P)) continue;
                uint64_t pa = e & PTE_ADDR;
                struct frame *f = pm_frame(pa);
                if (!f || (f->flags & (FR_ANON | FR_PT | FR_BUSY))) continue;    /* a private copy stays */
                if (e & (PTE_RW | PTE_D)) continue;  /* writable (mprotect on a page the cache let go): private now */
                if (e & PTE_A) { __atomic_and_fetch(pte, ~PTE_A, __ATOMIC_SEQ_CST); continue; }
                *pte = 0;
                if (mm->rss) mm->rss--;
                pm_free(pa);                        /* the table's reference; the cache keeps its own */
                touched = 1;
                dropped++;
            }
        }
        if (touched) tlb_shootdown(mm);
        kspin_unlock(&mm->lock);
    }
    if (dropped) freed += (int)vm_vfile_trim((uint64_t)(want - freed), 0);
    else idle_until[pass & 1] = clock_ms() + 200;
    return freed;
}

/* the frame pool by kind (a walk over every frame: a few ms with 8 GiB) */
void vm_frame_counts(struct vm_frames *c)
{
    memset(c, 0, sizeof *c);
    c->total = ntotal;
    c->free = nfree;
    for (uint64_t s = 0; chunk_of && s < nslots; s++) {
        struct chunk *ch = chunk_of[s];
        if (!ch) continue;
        for (int i = 0; i < 512; i++) {
            const struct frame *f = &ch->fr[i];
            if (!f->ref) continue;
            if (f->flags & FR_PT) c->ptables++;
            else if (f->flags & FR_ANON) c->anon++;
            else c->other++;
        }
    }
    c->arena_free = mem_arena_free();
    c->reserve = reserve;
    c->pool_full = pm_full;
}

/* -------------------------------------------------------------- totals */
void vm_mem_summary(struct vm_summary *s)
{
    struct vm_frames c;
    uint64_t st, sf;
    vm_frame_counts(&c);
    swap_totals(&st, &sf);
    memset(s, 0, sizeof *s);
    uint64_t cache = vm_cache_pages();
    if (cache > c.other) cache = c.other;
    s->total = (uint64_t)mem_total_mb() << 20;
    s->free = c.free * 4096 + c.arena_free;
    if (s->free > s->total) s->free = s->total;
    s->used = s->total - s->free;
    s->programs = (c.total - c.free) * 4096;
    s->kernel = s->used > s->programs ? s->used - s->programs : 0;
    s->anon = c.anon * 4096;
    s->cache = cache * 4096;
    s->shm = (c.other - cache) * 4096;
    s->ptables = c.ptables * 4096;
    uint64_t spare = c.arena_free > c.reserve ? c.arena_free - c.reserve : 0;
    s->avail = c.free * 4096 + (c.pool_full ? 0 : spare) + s->cache;
    s->swap_total = st * 4096;
    s->swap_free = sf * 4096;
}

int vm_meminfo_text(char *b, size_t cap)
{
    struct vm_summary s;
    vm_mem_summary(&s);
#define KB(x) (unsigned long long)((x) >> 10)
    return ksnprintf(b, cap,
        "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\nBuffers:               0 kB\n"
        "Cached:         %8llu kB\nSwapCached:            0 kB\nAnonPages:      %8llu kB\nMapped:         %8llu kB\n"
        "Shmem:          %8llu kB\nKernel:         %8llu kB\nPageTables:     %8llu kB\nSwapTotal:      %8llu kB\n"
        "SwapFree:       %8llu kB\nCommitLimit:    %8llu kB\n",
        KB(s.total), KB(s.free), KB(s.avail), KB(s.cache), KB(s.anon), KB(s.cache), KB(s.shm), KB(s.kernel),
        KB(s.ptables), KB(s.swap_total), KB(s.swap_free), KB(s.total / 2 + s.swap_total));
#undef KB
}
