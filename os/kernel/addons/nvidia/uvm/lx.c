// SPDX-License-Identifier: MIT
/* lx.c -- our small "Linux" for UVM (lx.h), the part that needs a system under it (uvmdv.h). */
#include "nv-linux.h"
#include "uvm_linux.h"
#include "uvm_ioctl.h"
#include "uvm_linux_ioctl.h"
#include "uvmdv.h"

struct lx_held lx_held;

/* ------------------------------------------------------------ text */
int lx_vsnprintf(char *b, size_t n, const char *f, va_list a) { return dv_vsnprintf(b, n, f, a); }
int lx_snprintf(char *b, size_t n, const char *f, ...)
{
    va_list a;
    va_start(a, f);
    int r = dv_vsnprintf(b, n, f, a);
    va_end(a);
    return r;
}
int lx_printk(const char *f, ...)
{
    char b[400], *s = b;
    int level = 6;
    va_list a;
    va_start(a, f);
    dv_vsnprintf(b, sizeof b, f, a);
    va_end(a);
    if (s[0] == '<' && s[1] >= '0' && s[1] <= '7' && s[2] == '>') { level = s[1] - '0'; s += 3; }
    if (!strncmp(s, "nvidia-uvm: ", 12)) s += 12;
    size_t n = strlen(s);
    if (n && s[n - 1] == '\n') s[--n] = 0;
    if (n) dv_log(level, s);
    return (int)n;
}
int lx_seldom(u64 *next)
{
    u64 t = dv_ns();
    if (t < *next) return 0;
    *next = t + 5 * NSEC_PER_SEC;
    return 1;
}
void lx_wrong(const char *what, const char *file, int line) { printk(KERN_ERR "%s in %s, line %d", what, file, line); }
void lx_bug(const char *file, int line)
{
    printk(KERN_ERR "UVM gives up in %s, line %d", file, line);
    nv_end_call("UVM gave up");
}

/* ------------------------------------------------------------ time */
u64 ktime_get_raw_ns(void) { nv_breathe(); return dv_ns(); }
unsigned long lx_jiffies(void) { return dv_ns() / NSEC_PER_MSEC; }
void lx_udelay(unsigned long us) { dv_delay(us); }
void msleep(unsigned ms) { dv_delay(ms * 1000ul); }
void lx_rest(void) { nv_breathe(); __asm__ volatile ("pause"); }

/* ------------------------------------------------------------ who runs: a record for each task inside, and one for each program's memory */
static struct mm_struct *mms;
static struct mm_struct *mm_of(u32 id, void *mm)
{
    if (!id) return NULL;
    for (struct mm_struct *m = mms; m; m = m->lx_next) if (m->id == id && m->lx_mm == mm) return m;
    struct mm_struct *m = kzalloc(sizeof *m, GFP_KERNEL);
    if (!m) return NULL;
    m->id = id;
    m->lx_mm = mm;
    m->lx_next = mms;
    lx_held.programs++;
    return mms = m;
}
void lx_mm_drop(struct mm_struct *m) { atomic_dec(&m->mm_count); }
int lx_mm_get(struct mm_struct *m)
{
    if (!dv_mm_lives(m->id, m->lx_mm)) return 0;
    atomic_inc(&m->mm_users);
    return 1;
}
/* records of programs that are gone and nobody holds */
static void mm_sweep(int all)
{
    for (struct mm_struct **p = &mms, *m; (m = *p);) {
        if (atomic_read(&m->mm_count) > 0 || atomic_read(&m->mm_users) > 0 || (!all && dv_mm_lives(m->id, m->lx_mm))) { p = &m->lx_next; continue; }
        *p = m->lx_next;
        lx_held.programs--;
        kfree(m);
    }
}
void lx_files_gone(void) { mm_sweep(1); }

static struct task_struct tasks[64];
struct task_struct *lx_current(void)
{
    int tid = dv_self();
    struct task_struct *t = NULL, *f = NULL;
    for (int i = 0; i < 64 && !t; i++) if (tasks[i].lx_tid == tid) t = &tasks[i];
    for (int i = 0; i < 64 && !t && !f; i++) if (!tasks[i].lx_tid || !nv_ctx_of(tasks[i].lx_tid)) f = &tasks[i];
    if (!t && !(t = f)) BUG();                                  /* more tasks than calls there can be */
    if (t == f) memset(t, 0, sizeof *t);
    struct mm_struct *was = t->mm;
    t->lx_tid = tid;
    void *mm;
    u32 id = dv_mm(&mm);
    t->mm = mm_of(id, mm);
    t->pid = t->tgid = dv_pid();
    t->flags = id ? 0 : PF_KTHREAD;
    if (t == f || t->mm != was) strlcpy(t->comm, dv_name(), sizeof t->comm);
    return t;
}
int lx_dying(void) { return dv_dying(); }

/* ------------------------------------------------------------ waits */
struct woken { wait_queue_head_t *q; unsigned since; };
static int is_woken(void *a) { struct woken *w = a; return w->q->woken != w->since; }
void lx_wait_woken(wait_queue_head_t *q, unsigned since)
{
    struct woken w = { q, since };
    nv_wait(is_woken, &w, dv_ns() / 1000 + 100000);             /* its condition is looked at again after 0.1 s in any case */
}
static int is_complete(void *a) { return ((struct completion *)a)->done > 0; }
void wait_for_completion(struct completion *c)
{
    nv_wait(is_complete, c, 0);
    if (c->done < 1 << 30) c->done--;
}
struct bitw { unsigned long *w; int bit; };
static int bit_free(void *a) { struct bitw *b = a; return !test_bit(b->bit, b->w); }
void lx_bit_lock(unsigned long *w, int bit)
{
    struct bitw b = { w, bit };
    while (test_and_set_bit(bit, w)) nv_wait(bit_free, &b, 0);
}

/* ------------------------------------------------------------ memory: 16 bytes before each block say how large it is */
struct block { u64 size; u32 magic, big; };
#define MAGIC 0x55564D42u
static struct block *block_of(const void *p)
{
    struct block *b = (struct block *)p - 1;
    if ((uintptr_t)p & 15 || b->magic != MAGIC) { printk(KERN_ERR "%p is no block of UVM's memory", p); BUG(); }
    return b;
}
static void *block_new(size_t n, gfp_t f, int big)
{
    if (!n) return ZERO_SIZE_PTR;
    if (n > 1ul << 40) return NULL;
    struct block *b = dv_alloc(n + sizeof *b);
    if (!b) return NULL;
    *b = (struct block){ n, MAGIC, big };
    if (f & __GFP_ZERO) memset(b + 1, 0, n);
    lx_held.blocks++;
    lx_held.bytes += (long)n;
    return b + 1;
}
void *lx_kmalloc(size_t n, gfp_t f) { return block_new(n, f, 0); }
void *vmalloc(unsigned long n) { return block_new(n, 0, 1); }
void *lx_vzalloc(unsigned long n) { return block_new(n, __GFP_ZERO, 1); }
void kfree(const void *p)
{
    if (ZERO_OR_NULL_PTR(p)) return;
    struct block *b = block_of(p);
    lx_held.blocks--;
    lx_held.bytes -= (long)b->size;
    b->magic = 0;
    dv_free(b);
}
void vfree(const void *p) { kfree(p); }
size_t ksize(const void *p) { return ZERO_OR_NULL_PTR(p) ? 0 : block_of(p)->size; }
/* uvm_kvmalloc.c puts 8 bytes of its own before its large blocks and asks with the address after them */
bool is_vmalloc_addr(const void *p)
{
    if (ZERO_OR_NULL_PTR(p)) return false;
    return block_of((const char *)p - ((uintptr_t)p & 8))->big;
}
void *krealloc(const void *p, size_t n, gfp_t f)
{
    size_t o = ksize(p);
    if (!n) { kfree(p); return ZERO_SIZE_PTR; }
    void *q = lx_kmalloc(n, f);
    if (q && o) memcpy(q, p, o < n ? o : n);
    if (q) kfree(p);
    return q;
}
void *lx_plain_alloc(size_t n) { return lx_kmalloc(n, 0); }
void lx_plain_free(void *p) { kfree(p); }

struct kmem_cache *kmem_cache_create(const char *name, size_t size, size_t align, unsigned long flags, void (*ctor)(void *))
{
    (void)flags;
    if (align > 16) printk(KERN_WARNING "%s: %zu bytes of alignment asked for, 16 given", name, align);
    struct kmem_cache *c = kzalloc(sizeof *c, GFP_KERNEL);
    if (c) { c->name = name; c->size = size; c->ctor = ctor; }
    return c;
}
void kmem_cache_destroy(struct kmem_cache *c)
{
    if (!c) return;
    if (c->used) printk(KERN_ERR "%ld of %s are still in use", c->used, c->name);
    kfree(c);
}
void *kmem_cache_alloc(struct kmem_cache *c, gfp_t f)
{
    void *p = lx_kmalloc(c->size, f);
    if (p) { c->used++; if (c->ctor) c->ctor(p); }
    return p;
}
void kmem_cache_free(struct kmem_cache *c, void *p) { if (p) c->used--; kfree(p); }

/* ------------------------------------------------------------ pages
 * UVM takes its memory page by page and then wants to see it in one piece (vmap).  The kernel's memory is mapped 1:1 and
 * has no window for scattered pages, so the pages of one request come from one piece: `at` 0 of `of` takes them all. */
static struct { u64 pa; unsigned long next, of; unsigned order; } row;
static void row_end(void)
{
    for (; row.pa && row.next < row.of; row.next++)
        for (u64 i = 0; i < 1ull << row.order; i++) dv_page_put(row.pa + (((u64)row.next << row.order) + i) * PAGE_SIZE);
    row.pa = 0;
}
struct page *lx_alloc_pages(gfp_t f, unsigned order, unsigned long at, unsigned long of)
{
    u64 pa = 0;
    (void)f;                                                    /* pages are always cleared */
    if (at && row.pa && row.order == order && row.of == of && row.next == at) {
        pa = row.pa + ((u64)at << (order + PAGE_SHIFT));
        if (++row.next == of) row.pa = 0;
    } else {
        if (!at) row_end();
        if (!at && of > 1 && (row.pa = dv_pages((u64)of << order))) { pa = row.pa; row.next = 1; row.of = of; row.order = order; }
        else pa = dv_pages(1ull << order);
    }
    if (!pa) return NULL;
    lx_held.pages += 1l << order;
    if (lx_held.pages > lx_held.pages_peak) lx_held.pages_peak = lx_held.pages;
    return phys_to_page(pa);
}
void __free_pages(struct page *p, unsigned order)
{
    if (!p) return;
    for (u64 i = 0; i < 1ull << order; i++) dv_page_put(page_to_phys(p + i));
    lx_held.pages -= 1l << order;
}
void get_page(struct page *p) { dv_page_get(page_to_phys(p)); }
void put_page(struct page *p) { dv_page_put(page_to_phys(p)); }
int page_count(struct page *p) { return dv_page_count(page_to_phys(p)); }
unsigned long lx_mem_pages(void) { return dv_mem_pages(); }
void *vmap(struct page **p, unsigned n, unsigned long f, pgprot_t prot)
{
    (void)f; (void)prot;
    for (unsigned i = 1; i < n; i++)
        if (p[i] != p[0] + i) { printk(KERN_ERR "%u pages that do not lie in a row cannot be mapped", n); return NULL; }
    return n ? page_address(p[0]) : NULL;
}
void vunmap(const void *v) { (void)v; }
void *lx_dma_alloc(size_t n, dma_addr_t *a)
{
    n = PAGE_ALIGN(n) >> PAGE_SHIFT;
    u64 pa = dv_pages(n);
    if (!pa) return NULL;
    lx_held.pages += (long)n;
    *a = pa;
    return phys_to_virt(pa);
}
void lx_dma_free(size_t n, void *v)
{
    for (u64 o = 0; o < PAGE_ALIGN(n); o += PAGE_SIZE) dv_page_put(virt_to_phys(v) + o);
    lx_held.pages -= (long)(PAGE_ALIGN(n) >> PAGE_SHIFT);
}

/* ------------------------------------------------------------ programs' memory */
unsigned long copy_from_user(void *d, const void __user *s, unsigned long n) { return dv_in(d, (u64)(uintptr_t)s, n) ? n : 0; }
unsigned long copy_to_user(void __user *d, const void *s, unsigned long n) { return dv_out((u64)(uintptr_t)d, s, n) ? n : 0; }
long lx_no_pages(const char *what)
{
    static const char *said[8];
    for (int i = 0; i < 8; i++) {
        if (said[i] == what) return -EFAULT;
        if (!said[i]) { said[i] = what; break; }
    }
    printk(KERN_WARNING "%s: a program's own pages are not taken (step A)", what);
    return -EFAULT;
}

void address_space_init_once(struct address_space *a) { memset(a, 0, sizeof *a); INIT_LIST_HEAD(&a->lx_vmas); }
static void vma_free(struct vm_area_struct *v)
{
    list_del(&v->lx_list);
    kfree(v->lx_pages);
    if (v->vm_mm) mmdrop(v->vm_mm);
    kfree(v);
    lx_held.maps--;
}
/* called while UVM handles an mmap: only noted, lx_mmap's caller puts the pages in */
int vm_insert_page(struct vm_area_struct *v, unsigned long addr, struct page *p)
{
    if (addr < v->vm_start || addr >= v->vm_end || !v->lx_pages) return -EFAULT;
    v->lx_pages[(addr - v->vm_start) >> PAGE_SHIFT] = page_to_phys(p);
    return 0;
}
void unmap_mapping_range(struct address_space *a, loff_t from, loff_t len, int even_cows)
{
    struct vm_area_struct *v, *n;
    (void)even_cows;
    if (!a || !a->lx_vmas.next) return;
    /* a mapping's offset is its address (uvm_mmap checks that) */
    list_for_each_entry_safe(v, n, &a->lx_vmas, lx_list) {
        unsigned long s = max(v->vm_start, (unsigned long)from), e = min(v->vm_end, (unsigned long)from + (unsigned long)len);
        if (s >= e) continue;
        unsigned long i = (s - v->vm_start) >> PAGE_SHIFT, c = (e - s) >> PAGE_SHIFT, had = 0;
        for (unsigned long k = i; k < i + c; k++) had += v->lx_pages[k] != 0;
        long t = v->vm_mm ? dv_take_out(v->vm_mm->id, v->vm_mm->lx_mm, s, c, (const uint64_t *)(v->lx_pages + i)) : 0;
        lx_held.taken_out += t;
        lx_held.not_ours += (long)had - t;
        memset(v->lx_pages + i, 0, c * sizeof *v->lx_pages);
        if (s == v->vm_start && e == v->vm_end) v->lx_gone = 1;
    }
}
static void vma_sweep(struct address_space *a, int all)         /* never while UVM still has one in its hands */
{
    struct vm_area_struct *v, *n;
    if (a && a->lx_vmas.next) list_for_each_entry_safe(v, n, &a->lx_vmas, lx_list) if (all || v->lx_gone) vma_free(v);
}

/* ------------------------------------------------------------ /dev/nvidia-uvm */
static struct cdev *dev0;
int cdev_add(struct cdev *c, dev_t d, unsigned n)
{
    (void)n;
    c->dev = d;
    if (MINOR(d) != 0) return 0;                                /* the tools' device: not made */
    dev0 = c;
    return dv_node(1);
}
void cdev_del(struct cdev *c) { if (c == dev0) { dv_node(0); dev0 = NULL; } }

static void file_put(struct file *f)
{
    if (--f->lx_refs) return;
    if (f->f_op->release) f->f_op->release(&f->lx_inode, f);
    kfree(f);
}
void *lx_open(int *err)
{
    mm_sweep(0);
    struct file *f = dev0 ? kzalloc(sizeof *f, GFP_KERNEL) : NULL;
    if (!f) { *err = dev0 ? -ENOMEM : -ENODEV; return NULL; }
    address_space_init_once(&f->lx_inode.i_data);
    f->lx_inode.i_rdev = dev0->dev;
    f->lx_inode.i_mapping = &f->lx_inode.i_data;
    f->f_inode = &f->lx_inode;
    f->f_mapping = &f->lx_inode.i_data;
    f->f_op = dev0->ops;
    f->lx_refs = 1;
    *err = f->f_op->open(&f->lx_inode, f);
    if (*err) { kfree(f); return NULL; }
    return f;
}
void lx_close(void *p)
{
    struct file *f = p;
    /* the pages stay in the program until it goes or unmaps them; the mapping's memory is UVM's and goes with the file */
    struct address_space *a = f->f_mapping;
    struct vm_area_struct *v, *n;
    if (f->lx_refs == 1 && a && a->lx_vmas.next) {
        list_for_each_entry_safe(v, n, &a->lx_vmas, lx_list) if (v->vm_ops && v->vm_ops->close) v->vm_ops->close(v);     /* takes them out */
        vma_sweep(a, 1);
    }
    file_put(f);
    mm_sweep(0);
}
struct file *fget(unsigned fd) { struct file *f = dv_file((int)fd); if (f) f->lx_refs++; return f; }
void fput(struct file *f) { file_put(f); }

/* Linux tells a device when a program unmaps a mapping, or a part of it; DeviOS does not.  UVM only has to know before it
 * frees a pool or takes a new mapping, so we look then: as soon as one page is not ours any more the mapping counts as
 * closed.  Also under Linux UVM gives up the whole pool when a part is unmapped. */
static void vma_look(struct file *f)
{
    struct vm_area_struct *v, *n;
    if (!f->f_mapping || !f->f_mapping->lx_vmas.next) return;
    list_for_each_entry_safe(v, n, &f->f_mapping->lx_vmas, lx_list) {
        if (v->lx_gone || dv_all_ours(v->vm_mm->id, v->vm_mm->lx_mm, v->vm_start, v->lx_n, (const uint64_t *)v->lx_pages)) continue;
        if (v->vm_ops && v->vm_ops->close) v->vm_ops->close(v);
    }
    vma_sweep(f->f_mapping, 0);
}

/* what programs ask for managed memory with: refused, each with its name, so that one sees who wants it */
static const struct { u32 nr; const char *name; } refused[] = {
#define R(n) { n, #n }
    R(UVM_MIGRATE), R(UVM_SET_PREFERRED_LOCATION), R(UVM_UNSET_PREFERRED_LOCATION), R(UVM_SET_ACCESSED_BY), R(UVM_UNSET_ACCESSED_BY),
    R(UVM_ENABLE_READ_DUPLICATION), R(UVM_DISABLE_READ_DUPLICATION), R(UVM_DISCARD), R(UVM_POPULATE_PAGEABLE), R(UVM_QUERY_RESIDENCY),
    R(UVM_TOOLS_READ_PROCESS_MEMORY), R(UVM_TOOLS_WRITE_PROCESS_MEMORY), R(UVM_TOOLS_FLUSH_EVENTS), R(UVM_TOOLS_GET_PROCESSOR_UUID_TABLE),
    R(UVM_TOOLS_GET_PROCESSOR_UUID_TABLE_V2), R(UVM_ALLOC_DEVICE_P2P), R(UVM_IMPORT_DMA_BUF), R(UVM_MAP_DMA_BUF), R(UVM_UNMAP_DMA_BUF),
    R(UVM_CLEAR_ALL_ACCESS_COUNTERS),
};
static u32 times[ARRAY_SIZE(refused)];
static void refuse(const char *what, u32 *n, u64 a, u64 len)
{
    if ((*n)++ < 4) printk(KERN_WARNING "refused to %s (pid %d): %s 0x%llx 0x%llx, managed memory is not there (step A)%s", current->comm, current->pid, what, a, len, *n == 4 ? "; not said again" : "");
}
long lx_ioctl(void *p, uint32_t req, uint64_t arg)
{
    struct file *f = p;
    for (unsigned i = 0; i < ARRAY_SIZE(refused); i++) if (refused[i].nr == req) { refuse(refused[i].name, &times[i], arg, 0); return -EINVAL; }
    if (req == UVM_FREE) vma_look(f);
    long r = f->f_op->unlocked_ioctl(f, req, arg);
    vma_sweep(f->f_mapping, 0);
    return r;
}
int lx_mmap(void *p, uint64_t addr, uint64_t len, int prot, uint64_t **pages)
{
    static u32 n_managed;
    struct file *f = p;
    int r;
    if (addr & ~PAGE_MASK || !len || (len = PAGE_ALIGN(len)) > 1ull << 40) return -EINVAL;
    struct mm_struct *mm = current->mm;
    vma_look(f);
    struct vm_area_struct *v = kzalloc(sizeof *v, GFP_KERNEL);
    if (!mm || !v || !f->f_mapping || !f->f_mapping->lx_vmas.next) { kfree(v); return mm ? -ENOMEM : -EACCES; }
    v->vm_start = addr;
    v->vm_end = addr + len;
    v->vm_pgoff = addr >> PAGE_SHIFT;
    v->vm_flags = VM_SHARED | (prot & 1 ? VM_READ | VM_MAYREAD : 0) | (prot & 2 ? VM_WRITE | VM_MAYWRITE : 0);
    v->vm_file = f;
    v->vm_mm = mm;
    v->lx_n = len >> PAGE_SHIFT;
    v->lx_pages = vzalloc(v->lx_n * sizeof *v->lx_pages);
    INIT_LIST_HEAD(&v->lx_list);
    mmgrab(mm);
    lx_held.maps++;
    if (!v->lx_pages) { vma_free(v); return -ENOMEM; }
    list_add_tail(&v->lx_list, &f->f_mapping->lx_vmas);
    mmap_write_lock(mm);
    r = f->f_op->mmap(f, v);
    mmap_write_unlock(mm);
    unsigned long have = 0;
    for (unsigned long i = 0; i < v->lx_n; i++) have += v->lx_pages[i] != 0;
    if (!r && have != v->lx_n) {                                /* not the semaphore pool: managed memory, or a pool that is not all there */
        refuse("mmap", &n_managed, addr, len);
        if (v->vm_ops && v->vm_ops->close) { mmap_write_lock(mm); v->vm_ops->close(v); mmap_write_unlock(mm); }
        r = -ENOMEM;
    }
    uint64_t *out = r ? NULL : dv_alloc(v->lx_n * sizeof *out);
    if (!r && !out) r = -ENOMEM;
    if (r) { v->lx_gone = 1; vma_sweep(f->f_mapping, 0); return r; }
    memcpy(out, v->lx_pages, v->lx_n * sizeof *out);
    lx_held.put_in += (long)v->lx_n;
    *pages = out;
    return 0;
}

/* ------------------------------------------------------------ the card */
static struct pci_dev card;
const void *lx_card(const struct dv_pci *p)
{
    card.lx_d = p->d;
    card.bus = &card.lx_bus;
    card.lx_bus.number = (unsigned char)p->bus;
    card.devfn = p->devfn;
    card.vendor = (u16)p->vendor;
    card.device = (u16)p->device;
    card.lx_bar[0] = p->bar[0]; card.lx_len[0] = p->len[0];     /* registers, memory, page tables: nv_bar_index_to_os_bar_index */
    card.lx_bar[1] = p->bar[1]; card.lx_len[1] = p->len[1];
    card.lx_bar[3] = p->bar[2]; card.lx_len[3] = p->len[2];
    return &card;
}
struct pci_dev *lx_pci_get(int dom, unsigned bus, unsigned devfn) { return card.lx_d && !dom && card.lx_bus.number == bus && card.devfn == devfn ? &card : NULL; }

static void run_work(void *a) { struct work_struct *w = a; w->func(w); }
int schedule_delayed_work(struct delayed_work *w, unsigned long j) { return !dv_later(&w->lx_timer, run_work, &w->work, jiffies_to_msecs(j)); }
int cancel_delayed_work(struct delayed_work *w) { return dv_later_off(&w->lx_timer); }
int cancel_delayed_work_sync(struct delayed_work *w) { return dv_later_off(&w->lx_timer); }
void get_random_bytes(void *b, int n) { dv_random(b, (size_t)n); }
u32 get_random_u32(void) { u32 r; dv_random(&r, sizeof r); return r; }

/* ------------------------------------------------------------ UVM's own tests are left out */
long uvm_test_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    static u32 n;
    (void)f;
    if (n++ < 8) printk(KERN_WARNING "request 0x%x (0x%lx) of %s (pid %d) is not known", cmd, arg, current->comm, current->pid);
    return -EINVAL;
}
int uvm_test_file_mmap(void *t, struct vm_area_struct *v) { (void)t; (void)v; return -EINVAL; }
void uvm_test_file_release(struct file *f, void *t) { (void)f; (void)t; }

int lx_module_init(void);
void lx_module_exit(void);
int lx_start(void) { return lx_module_init(); }
void lx_stop(void) { lx_module_exit(); row_end(); mm_sweep(1); }
