// SPDX-License-Identifier: MIT
/* nvdv_pages.c -- frames of memory for NVIDIA's core and UVM, and windows.
 *
 * OURS.  pm_free of a frame that nobody holds stops the whole computer, and no guard catches that.  So every reference that
 * we have on a frame is counted here, and nv_frame_put gives back only what is counted: anything else is logged and left as
 * it is.  Rather lose memory than the computer.
 *
 * HELD BACK.  NVIDIA's core gives its memory back when a start fails, but does not always stop the card's own processor
 * (GSP) first: that one goes on writing its queues and logs into memory (the second test PC, a program's page table and a
 * lock were overwritten seconds later).  So from the start of the firmware on, and while the driver stops, a frame that is
 * given back is only noted (nv_hold); the kernel gets it when the card cannot write any more (nv_hold_end), or never.
 *
 * WINDOWS.  The kernel sees all memory at its physical address and has no way to show scattered frames in one piece.  Of the
 * 512 entries of its top page table it uses the first and the last; all CPUs in the kernel use this one table.  WIN_SLOT
 * is ours: 512 GB of addresses, given out once and never again until the computer restarts, so no CPU can have an
 * old translation for a new window, and nothing has to be told to the other CPUs.  The table pages stay when the add-on
 * goes; the next one finds them, and where the addresses go on, in entries that the CPU does not look at (bit 0 clear).
 *
 * FAILING ON PURPOSE.  nv_fails counts every allocation and mapping of the layer; `fail N` makes the N-th one fail. */
#include "nvdv_core.h"

/* ------------------------------------------------------------ failing on purpose */
static struct { long at, calls, fired; int on; char what[24]; } fl;
/* the last one's name stays readable after the end */
void nv_fail_set(long n, int on) { fl.at = n; fl.on = on; if (n) { fl.calls = fl.fired = 0; fl.what[0] = 0; } }
const char *nv_fail_what(void) { return fl.what; }
long nv_fail_fired(void) { return fl.fired; }
int nv_fails(const char *what)
{
    fl.calls++;
    if (fl.at <= 0 || (fl.on ? fl.calls < fl.at : fl.calls != fl.at)) return 0;
    if (!fl.fired++) strlcpy(fl.what, what, sizeof fl.what);
    return 1;
}
void *nv_kzalloc(size_t n, const char *what) { return nv_fails(what) ? 0 : kzalloc(n); }
int nv_spawn(const char *name, void (*fn)(void *), void *arg, uint32_t stack) { return nv_fails("task") ? -ENOMEM : mod_task_spawn(nx.self, name, fn, arg, stack); }

/* ------------------------------------------------------------ frames: how many references are ours, by frame */
struct fr { uint16_t n, late; };       /* ours; of these, given back but held back */
static struct fr **held;                /* one table of 512 for each 2 MiB */
static int hold;
static uint64_t n_late;
static uint64_t nheld;
static struct { uint64_t refs, wrong, windows, win_pages, tables, high; } st;     /* high: MiB of the card's windows mapped above 512 GiB */
uint64_t nv_frames_held(void) { return st.refs; }

static struct fr *count_of(uint64_t pa, int make)
{
    if (!held && make) {
        nheld = (mem_top() >> 21) + 1;
        held = kzalloc((size_t)nheld * sizeof *held);
    }
    if (!held || pa >> 21 >= nheld) return 0;
    struct fr **t = &held[pa >> 21];
    if (!*t && make) *t = kzalloc(512 * sizeof **t);
    return *t ? &(*t)[(pa >> 12) & 511] : 0;
}
static int note(uint64_t pa)
{
    struct fr *c = count_of(pa, 1);
    if (!c || c->n == 0xffff) return 0;
    c->n++;
    st.refs++;
    return 1;
}
int nv_frame_get(uint64_t pa)
{
    struct frame *f = pm_frame(pa);
    if (!f || !f->ref || !note(pa)) return 0;
    pm_get(pa);
    return 1;
}
int nv_frame_put(uint64_t pa)
{
    struct fr *c = count_of(pa, 0);
    struct frame *f = pm_frame(pa);
    if (!c || c->n <= c->late || !f || !f->ref || (pa & 4095)) {
        if (st.wrong++ < 8) NVLOG(KLOG_ERR, "frame %llx was to be given back, but is not ours any more: left as it is (from %p)", (unsigned long long)pa, __builtin_return_address(0));
        return 0;
    }
    if (hold) { c->late++; n_late++; return 1; }
    c->n--;
    st.refs--;
    pm_free(pa);
    return 1;
}
void nv_hold(void) { hold = 1; }
/* free: the card cannot write any more.  Else all of it stays ours, and what is given back from now on too: until the restart */
void nv_hold_end(int free)
{
    if (!hold) return;
    if (!free) {
        NVLOG(KLOG_WARN, "%llu pages that the core gave back stay out of use until the restart: the card's own processor knows them", (unsigned long long)n_late);
        return;
    }
    hold = 0;
    for (uint64_t t = 0; n_late && t < nheld; t++)
        for (uint64_t i = 0; held[t] && i < 512; i++)
            for (struct fr *c = &held[t][i]; c->late; c->late--, c->n--, n_late--, st.refs--) pm_free(t << 21 | i << 12);
}

/* n frames in a row, empty, at a multiple of `align` frames (a power of 2, up to 512); 0: none.  The kernel's allocator
 * starts at a multiple of 2 MiB only from 512 frames on, so an aligned smaller row is the start of 512, the rest goes back. */
uint64_t nv_row(uint64_t n, uint64_t align)
{
    if (!n || nv_fails("pages")) return 0;
    uint64_t p = n == 1 && align <= 1 ? pm_alloc(0, 0) : pm_alloc_contig(n);
    if (p && align > 1 && (p >> 12) & (align - 1)) {
        uint64_t q = n < 512 ? pm_alloc_contig(512) : 0;
        for (uint64_t i = 0; i < n; i++) pm_free(p + (i << 12));
        for (uint64_t i = n; q && i < 512; i++) pm_free(q + (i << 12));
        p = q;
    }
    for (uint64_t i = 0; p && i < n; i++)
        if (!note(p + (i << 12))) {                             /* no memory for the counts */
            for (uint64_t k = 0; k < i; k++) nv_frame_put(p + (k << 12));
            for (uint64_t k = i; k < n; k++) pm_free(p + (k << 12));
            return 0;
        }
    return p;
}
void nv_row_put(uint64_t pa, uint64_t n) { for (uint64_t i = 0; i < n; i++) nv_frame_put(pa + (i << 12)); }

/* ------------------------------------------------------------ windows */
#define WIN_SLOT 300u
#define WIN_BASE (0xffff000000000000ull | (uint64_t)WIN_SLOT << 39)
#define WIN_SIZE (511ull << 30)         /* the last GB's entry keeps the notes */
#define WIN_MARK 0x4e564456ull          /* pdpt[511]: this, and the pages given out so far, above bit 0 */
struct win { struct win *next; uint64_t va, n; };
static struct win *wins;
static uint64_t *top;

static uint64_t *table(uint64_t *t, uint32_t i)
{
    if (!(t[i] & PTE_P)) {
        uint64_t p = pm_alloc(0, 0);
        if (!p) return 0;
        st.tables++;
        t[i] = p | PTE_P | PTE_RW;
    }
    return (uint64_t *)(uintptr_t)(t[i] & PTE_ADDR);
}
static uint64_t *entry(uint64_t va, int make)
{
    if (!top) {
        uint64_t cr3;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
        uint64_t *pml4 = (uint64_t *)(uintptr_t)(cr3 & PTE_ADDR), was = pml4[WIN_SLOT];
        uint64_t *t = make || (was & PTE_P) ? table(pml4, WIN_SLOT) : 0;
        if (!t) return 0;
        if (!(was & PTE_P)) t[511] = WIN_MARK << 32;
        if (t[511] >> 32 != WIN_MARK || t[511] & 1) { NVLOG(KLOG_ERR, "somebody else uses the kernel's addresses at %llx", (unsigned long long)WIN_BASE); return 0; }
        top = t;
    }
    uint64_t *d = top, i = (va >> 30) & 511;
    if (!make && !(d[i] & PTE_P)) return 0;
    if (!(d = table(d, (uint32_t)i))) return 0;
    i = (va >> 21) & 511;
    if (!make && !(d[i] & PTE_P)) return 0;
    if (!(d = table(d, (uint32_t)i))) return 0;
    return &d[(va >> 12) & 511];
}
int nv_in_window(uint64_t va) { return va >= WIN_BASE && va < WIN_BASE + WIN_SIZE; }
uint64_t nv_window_pa(uint64_t va)
{
    uint64_t *e = entry(va, 0);
    return e && *e & PTE_P ? (*e & PTE_ADDR) | (va & 4095) : 0;
}

/* n frames, wherever they lie, in one piece for the kernel, cached like all its memory; one page beside each window stays empty */
void *nv_window(const uint64_t *pa, uint64_t n)
{
    struct win *w = n && !nv_fails("window") && entry(WIN_BASE, 1) ? kmalloc(sizeof *w) : 0;
    if (!w) return 0;
    uint64_t from = (top[511] & 0xffffffffull) >> 1;            /* pages given out: below 2^27 */
    if (from + n + 1 > WIN_SIZE >> 12) { kmfree(w); NVLOG(KLOG_ERR, "no addresses are left for a window of %llu pages: restart the computer", (unsigned long long)n); return 0; }
    top[511] = WIN_MARK << 32 | (from + n + 1) << 1;
    *w = (struct win){ wins, WIN_BASE + (from << 12), n };
    for (uint64_t i = 0; i < n; i++) {
        uint64_t *e = entry(w->va + (i << 12), 1);
        if (!e || !pm_frame(pa[i])) {
            while (i) *entry(w->va + (--i << 12), 0) = 0;       /* nobody has looked there yet */
            kmfree(w);
            return 0;
        }
        *e = pa[i] | PTE_P | PTE_RW;
    }
    wins = w;
    st.windows++;
    st.win_pages += n;
    return (void *)(uintptr_t)w->va;
}
/* va: anywhere in it */
int nv_window_close(uint64_t va)
{
    for (struct win **q = &wins, *w; (w = *q); q = &w->next) {
        if (va < w->va || va >= w->va + (w->n << 12)) continue;
        *q = w->next;
        for (uint64_t i = 0; i < w->n; i++) {
            uint64_t *e = entry(w->va + (i << 12), 0);
            if (e) *e = 0;
            __asm__ volatile ("invlpg (%0)" :: "r"(w->va + (i << 12)) : "memory");
        }
        st.windows--;
        st.win_pages -= w->n;
        kmfree(w);
        return 1;
    }
    if (st.wrong++ < 8) NVLOG(KLOG_ERR, "a window at %llx was to be closed that is not open", (unsigned long long)va);
    return 0;
}

/* BAR1 and BAR3 at 8 TiB), and mem_map_mmio stops at 512 GiB, the first slot of the
 * kernel's top table.  The kernel runs on a top table of its own (pm.asm switches to it, like KPTI; a program's table keeps the low
 * half for itself), so such a window gets its own address there: its physical one, as everything the kernel sees, in 2 MiB pages,
 * always uncached: write-combining, then uncached), and one
 * address has one kind here; uncached is right for all of them, only slower.  Programs map the card's memory through their own tables
 * (write-combining), not through these.  Never taken away, so no CPU can hold a stale translation.  Returns how many 2 MiB pages were new.
 * Slot 0 is mem_map_mmio's, WIN_SLOT the windows above, the upper half the kernel's own. */
int nv_map_high(uint64_t pa, uint64_t size)
{
    uint64_t cr3, a = pa & ~0x1fffffull, end = (pa + size + 0x1fffffull) & ~0x1fffffull, flags = 0x83 | 0x18;     /* P RW PS, PCD PWT: uncached */
    int made = 0;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    uint64_t *pml4 = (uint64_t *)(uintptr_t)(cr3 & PTE_ADDR);
    if (!size || end < a || end > (256ull << 39) || (a >> 39) == 0) return -EINVAL;
    for (; a < end; a += 0x200000ull) {
        uint32_t i4 = (uint32_t)(a >> 39) & 511;
        if (i4 == 0 || i4 == WIN_SLOT || i4 >= 256) return -EINVAL;
        uint64_t *p3 = table(pml4, i4), *p2 = p3 ? table(p3, (uint32_t)(a >> 30) & 511) : 0;
        if (!p2) return -ENOMEM;
        uint64_t *e = &p2[(a >> 21) & 511];
        if (*e & PTE_P) {                                       /* this or an earlier add-on mapped it */
            if ((*e & PTE_ADDR & ~0x1fffffull) != a) { NVLOG(KLOG_ERR, "%llx: mapped already to another address: left as it is", (unsigned long long)a); return -EEXIST; }
            if ((*e & 0x18) != 0x18) {                          /* an older nvidia.ko's write-combining: uncached now.  The entry is not global, */
                *e = a | flags;                                 /* so every CPU forgets the old kind at its next switch of CR3 (each entry */
                __asm__ volatile ("invlpg (%0)" :: "r"(a) : "memory");   /* to the kernel and each return switches) */
            }
            continue;
        }
        *e = a | flags;
        st.high += 2;
        made++;
    }
    return made;
}

/* the add-on goes: the counts too, unless something is still held (then the driver is down, and the card may still use it) */
void nv_pages_end(void)
{
    for (struct win *w; !st.refs && (w = wins); ) { wins = w->next; kmfree(w); }
    if (st.refs || !held) return;
    for (uint64_t i = 0; i < nheld; i++) if (held[i]) kmfree(held[i]);
    kmfree(held);
    held = 0;
}
void nv_pages_text(struct ptext *t)
{
    ptext_printf(t, "frames_held %llu wrong %llu windows %llu window_pages %llu window_tables %llu high_mib %llu given_out %llu\nheld_back %llu%s\n", (unsigned long long)st.refs, (unsigned long long)st.wrong,
                 (unsigned long long)st.windows, (unsigned long long)st.win_pages, (unsigned long long)st.tables, (unsigned long long)st.high, top ? (unsigned long long)((top[511] & 0xffffffffull) >> 1) : 0ull, (unsigned long long)n_late, hold ? " holding" : "");
    ptext_printf(t, "fail at %ld%s calls %ld fired %ld %s\n", fl.at, fl.on ? " on" : "", fl.calls, fl.fired, fl.fired ? fl.what : "-");
}
