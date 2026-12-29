// SPDX-License-Identifier: MIT
/* nvdv_mem.c -- pages for the card and for programs, mappings, pinned pages of programs.
 *
 * All memory the card reads or writes comes from the pool of programs' frames (vm.c), counted: a frame that a program has
 * mapped stays while it is mapped, whatever the core frees, and nothing here belongs to the add-on, so a crash never
 * gives memory back that the card may still write to.  The kernel sees all memory at its physical address, and the card
 * too (no IOMMU): kernel address, physical address and the card's address are one number.
 *
 * CACHES.  The kernel's own view of memory is always cached.  That is right for all the card reads through the caches
 * (PCIe does by itself); memory the core asks for as uncached or write-combining is counted here by kind, and a program
 * gets it write-combining. */
#include "nvdv_core.h"

static struct nalloc *all;
static struct { uint64_t pages, peak, allocs, scattered, maps, kfail, pinned; uint32_t kinds[8]; } ms;
uint64_t nv_mem_pages(void) { return ms.pages; }

static struct nalloc *na_new(uint64_t n, int kind, int cache)
{
    struct nalloc *a = nv_kzalloc(sizeof *a, "allocation");
    if (!a) return 0;
    if (os_alloc_mem((void **)&a->pa, n * 8) != NV_OK) { kmfree(a); return 0; }
    a->n = n;
    a->kind = kind;
    a->cache = cache;
    a->users = 1;
    if ((a->next = all)) all->prev = a;
    all = a;
    return a;
}
static void na_free(struct nalloc *a)
{
    if (a->prev) a->prev->next = a->next; else all = a->next;
    if (a->next) a->next->prev = a->prev;
    os_free_mem(a->pa);
    kmfree(a);
}
uint64_t nalloc_pa(const struct nalloc *a, uint64_t i) { return i < a->n ? a->pa[i] : 0; }

/* what the kernel wrote to memory the card may read past the caches */
static void flush(uint64_t pa, uint64_t n)
{
    for (uint64_t p = pa; p < pa + n; p += 64) __asm__ volatile ("clflush (%0)" :: "r"(p));
    __asm__ volatile ("mfence" ::: "memory");
}

/* n pages.  Not in a row and page_size above 4 KiB: in pieces of that size, each in a row at a multiple of it; the last one
 * may be shorter.  pte has room for exactly n entries (one, if all are in a row), as under Linux: never write more. */
NV_STATUS nv_alloc_pages(nv_state_t *nv, NvU32 n, NvU64 page_size, NvBool contig, NvU32 cache, NvBool zeroed, NvBool unenc,
                         NvS32 node, NvU64 *pte, void **priv)
{
    (void)nv; (void)zeroed; (void)unenc; (void)node;
    if (!n) return NV_ERR_INVALID_ARGUMENT;
    uint64_t per = !contig && page_size > 4096 ? page_size >> 12 : 1, done = 0, near = 1;
    if (per > 512) return NV_ERR_NO_MEMORY;                     /* the core then asks for smaller ones */
    while (near < n && near < 512) near <<= 1;                  /* a row begins at a multiple of its own size, as Linux's do */
    if (near < per) near = per;
    struct nalloc *a = na_new(n, NA_OWN, (int)cache);
    if (!a) return NV_ERR_NO_MEMORY;
    uint64_t base = n <= 16384 ? nv_row(n, near) : 0;           /* the kernel gives at most 64 MiB in a row */
    if (base) {
        a->contig = 1;
        for (; done < n; done++) a->pa[done] = base + (done << 12);
    } else if (!contig) {
        ms.scattered++;
        while (done < n) {
            uint64_t left = n - done, c = left >= 512 ? 512 : left < per ? left : per, p = nv_row(c, c == 512 ? 512 : per);
            if (!p && c > per) p = nv_row(c = per, per);
            if (!p) break;
            for (uint64_t i = 0; i < c; i++) a->pa[done++] = p + (i << 12);
            if (!(done & 1023)) nv_breathe();
        }
    }
    if (done < n) {
        while (done) nv_frame_put(a->pa[--done]);
        na_free(a);
        NVLOG(KLOG_ERR, "no memory for %u pages%s", n, contig ? " in a row" : "");
        return NV_ERR_NO_MEMORY;
    }
    ms.kinds[cache & 7]++;
    if (cache != NV_MEMORY_CACHED) for (uint64_t i = 0; i < n; i++) flush(a->pa[i], 4096);
    ms.allocs++;
    if ((ms.pages += n) > ms.peak) ms.peak = ms.pages;
    for (NvU32 i = 0; i < (contig ? 1 : n); i++) pte[i] = a->pa[i];
    *priv = a;
    return NV_OK;
}
void nv_inc_alloc_refcount(void *p) { ((struct nalloc *)p)->users++; }
static void put(struct nalloc *a)
{
    if (--a->users) return;
    if (a->kind == NA_OWN) {
        for (uint64_t i = 0; i < a->n; i++) nv_frame_put(a->pa[i]);
        ms.pages -= a->n;
    }
    na_free(a);
}
void nv_dec_alloc_refcount(nv_state_t *nv, void *p) { (void)nv; put(p); }
NV_STATUS nv_free_pages(nv_state_t *nv, NvU32 n, NvBool contig, NvU32 cache, void *p) { (void)nv; (void)n; (void)contig; (void)cache; put(p); return NV_OK; }

/* ------------------------------------------------------------ mappings */
/* pages of an allocation in one piece for the kernel: at their own address when they lie in a row, else in a window */
void *nv_alloc_kernel_mapping(nv_state_t *nv, void *p, NvU64 page, NvU32 off, NvU64 size, void **priv)
{
    struct nalloc *a = p;
    uint64_t n = (off + size + 4095) >> 12, i = 1;
    (void)nv;
    if (priv) *priv = 0;
    if (!a || !n || page + n > a->n || nv_fails("kernel mapping")) return 0;
    while (i < n && a->pa[page + i] == a->pa[page] + (i << 12)) i++;
    char *v = i == n ? (char *)(uintptr_t)a->pa[page] : nv_window(a->pa + page, n);
    if (!v) { if (ms.kfail++ < 4) NVLOG(KLOG_ERR, "%llu pages cannot be shown to the kernel in one piece", (unsigned long long)n); return 0; }
    ms.maps++;
    return v + off;
}
void nv_free_kernel_mapping(nv_state_t *nv, void *p, void *va, void *priv)
{
    (void)nv; (void)p; (void)priv;
    if (nv_in_window((uintptr_t)va)) nv_window_close((uintptr_t)va);
    ms.maps--;
}
NV_STATUS nv_alloc_user_mapping(nv_state_t *nv, void *p, NvU64 page, NvU32 off, NvU64 size, NvU32 prot, NvU64 *addr, void **priv)
{
    struct nalloc *a = p;
    (void)nv; (void)size; (void)prot; (void)priv;
    if (!a || page >= a->n) return NV_ERR_INVALID_ARGUMENT;
    if (nv_fails("program mapping")) return NV_ERR_NO_MEMORY;
    *addr = a->pa[page] + off;
    return NV_OK;
}
void nv_free_user_mapping(nv_state_t *nv, void *p, NvU64 addr, void *priv) { (void)nv; (void)p; (void)addr; (void)priv; }

/* Below 4 GiB everything is mapped already, the card's windows uncached by the MTRRs (step 3 looked); above it mem_map_mmio up to 512 GiB, nv_map_high beyond.  mem_map_mmio is
 * not for them: it makes whole 2 MiB pages uncached, and the picture lies in the card's memory window. */
void *os_map_kernel_space(NvU64 pa, NvU64 size, NvU32 mode)
{
    if ((!pa && mode != NV_MEMORY_CACHED) || nv_fails("device mapping")) return 0;
    if (pa + size <= 0x100000000ull || pa + size <= mem_top()) return (void *)(uintptr_t)pa;
    int r = mem_map_mmio(pa, size);
    if (r && pa >= (512ull << 30)) {                            /* the kernel's own mapping ends at 512 GiB (nvdv_pages.c) */
        r = nv_map_high(pa, size);
        if (r > 0) NVLOG(KLOG_INFO, "%llx, %llu bytes: mapped above 512 GiB, uncached (asked for %s; %d MiB new)", (unsigned long long)pa, (unsigned long long)size,
                         mode == NV_MEMORY_WRITECOMBINED ? "write-combining" : mode == NV_MEMORY_CACHED ? "cached" : "uncached", 2 * r);
        if (r > 0) r = 0;
    }
    if (r) { NVLOG(KLOG_ERR, "%llx, %llu bytes: cannot be mapped (%d)", (unsigned long long)pa, (unsigned long long)size, r); return 0; }
    return (void *)(uintptr_t)pa;
}
void os_unmap_kernel_space(void *va, NvU64 size) { (void)va; (void)size; }

NvU64 nv_get_kern_phys_address(NvU64 va) { return nv_in_window(va) ? nv_window_pa(va) : va; }
NvU64 nv_get_user_phys_address(NvU64 va)
{
    struct mm *mm = nv_mm();
    return mm ? vm_user_pa(mm, va & ~4095ull, 0) | (va & 4095) : 0;
}

/* ------------------------------------------------------------ a program's own pages for the card: held, so nobody moves or swaps them */
NV_STATUS os_lock_user_pages(void *addr, NvU64 n, void **out, NvU32 flags)
{
    struct mm *mm = nv_mm();
    uint64_t va = (uint64_t)(uintptr_t)addr;
    if (!mm) return NV_ERR_NOT_SUPPORTED;
    if (!n || (va & 4095) || n > (mem_top() >> 12)) return NV_ERR_INVALID_ARGUMENT;
    uint64_t *pa = 0;
    if (os_alloc_mem((void **)&pa, n * 8) != NV_OK) return NV_ERR_NO_MEMORY;
    int wr = flags & 1;                                         /* NV_LOCK_USER_PAGES_FLAGS_WRITE */
    uint64_t i = 0;
    for (; i < n; i++) {
        uint64_t p = vm_user_pa(mm, va + (i << 12), wr);
        if (!p || !nv_frame_get(p)) break;                      /* not there, or a window of a device */
        pa[i] = p;
        if (!(i & 255)) nv_breathe();
    }
    if (i < n) {
        while (i) nv_frame_put(pa[--i]);
        os_free_mem(pa);
        return NV_ERR_INVALID_ADDRESS;
    }
    ms.pinned += n;
    *out = pa;
    return NV_OK;
}
NV_STATUS os_unlock_user_pages(NvU64 n, void *p, NvU32 flags)
{
    uint64_t *pa = p;
    (void)flags;
    for (uint64_t i = 0; i < n; i++) nv_frame_put(pa[i]);
    ms.pinned -= n;
    os_free_mem(pa);
    return NV_OK;
}
NV_STATUS nv_register_user_pages(nv_state_t *nv, NvU64 n, NvU64 *phys, void *import, void **priv, NvBool unenc)
{
    (void)nv; (void)import; (void)unenc;
    struct nalloc *a = na_new(n, NA_USER, NV_MEMORY_CACHED);
    if (!a) return NV_ERR_NO_MEMORY;
    a->user = *priv;
    memcpy(a->pa, a->user, (size_t)n * 8);
    memcpy(phys, a->user, (size_t)n * 8);
    *priv = a;
    return NV_OK;
}
void nv_unregister_user_pages(nv_state_t *nv, NvU64 n, void **import, void **priv)
{
    struct nalloc *a = *priv;
    (void)nv; (void)n;
    if (import) *import = 0;
    *priv = a->user;
    na_free(a);
}
NV_STATUS nv_register_phys_pages(nv_state_t *nv, NvU64 *phys, NvU64 n, NvU32 cache, void **priv)
{
    (void)nv;
    struct nalloc *a = na_new(n, NA_PHYS, (int)cache);
    if (!a) return NV_ERR_NO_MEMORY;
    memcpy(a->pa, phys, (size_t)n * 8);
    *priv = a;
    return NV_OK;
}
void nv_unregister_phys_pages(nv_state_t *nv, void *p) { (void)nv; na_free(p); }
NV_STATUS nv_get_num_phys_pages(void *p, NvU32 *n) { *n = (NvU32)((struct nalloc *)p)->n; return NV_OK; }

/* ------------------------------------------------------------ the card's addresses are the physical ones */
NvBool nv_requires_dma_remap(nv_state_t *nv) { (void)nv; return NV_FALSE; }
void nv_set_dma_address_size(nv_state_t *nv, NvU32 bits) { (void)nv; NVLOG(KLOG_INFO, "the card reaches %u bits of memory addresses", bits); }
NV_STATUS nv_dma_map_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, NvBool contig, NvBool ro, void **priv) { (void)d; (void)n; (void)va; (void)contig; (void)ro; (void)priv; return NV_OK; }
NV_STATUS nv_dma_unmap_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, void **priv) { (void)d; (void)n; (void)va; (void)priv; return NV_OK; }
NvBool nv_dma_is_map_resource_usable(nv_dma_device_t *d) { (void)d; return NV_FALSE; }
NV_STATUS nv_dma_map_mmio(nv_dma_device_t *d, NvU64 n, NvU64 *va) { (void)d; (void)n; (void)va; return NV_OK; }
void nv_dma_unmap_mmio(nv_dma_device_t *d, NvU64 n, NvU64 va) { (void)d; (void)n; (void)va; }
void nv_dma_cache_invalidate(nv_dma_device_t *d, void *p) { (void)d; (void)p; }

/* ------------------------------------------------------------ single pages */
NV_STATUS os_alloc_pages_node(NvS32 node, NvU32 size, NvU32 flags, NvU64 *addr)
{
    (void)node; (void)flags;
    uint64_t n = (size + 4095u) >> 12;
    if (!(*addr = nv_row(n, 1))) return NV_ERR_NO_MEMORY;
    if ((ms.pages += n) > ms.peak) ms.peak = ms.pages;
    return NV_OK;
}
void os_free_pages_phys(NvU64 pa, NvU32 size)
{
    uint64_t n = (size + 4095u) >> 12;
    nv_row_put(pa, n);
    ms.pages -= n;
}
NV_STATUS os_get_page(NvU64 pa) { return nv_frame_get(pa & ~4095ull) ? NV_OK : NV_ERR_INVALID_ADDRESS; }
NV_STATUS os_put_page(NvU64 pa) { return nv_frame_put(pa & ~4095ull) ? NV_OK : NV_ERR_INVALID_ADDRESS; }
NvU32 os_get_page_refcount(NvU64 pa) { struct frame *f = pm_frame(pa); return f ? f->ref : 0; }
NvU32 os_count_tail_pages(NvU64 pa) { (void)pa; return 0; }

void nv_mem_text(struct ptext *t)
{
    ptext_printf(t, "pages %llu peak %llu allocations %llu scattered %llu kernel_maps %lld not_mapped %llu pinned %llu\n",
                 (unsigned long long)ms.pages, (unsigned long long)ms.peak, (unsigned long long)ms.allocs, (unsigned long long)ms.scattered,
                 (long long)ms.maps, (unsigned long long)ms.kfail, (unsigned long long)ms.pinned);
    ptext_printf(t, "asked_for cached %u uncached %u write_combining %u other %u\n", ms.kinds[NV_MEMORY_CACHED & 7], ms.kinds[NV_MEMORY_UNCACHED & 7],
                 ms.kinds[NV_MEMORY_WRITECOMBINED & 7], ms.kinds[3] + ms.kinds[4] + ms.kinds[5] + ms.kinds[6] + ms.kinds[7]);
}
