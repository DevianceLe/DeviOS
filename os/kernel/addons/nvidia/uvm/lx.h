/* lx.h -- our small "Linux" for NVIDIA's memory module UVM (docs/nvidia-uvm.md): the names its files use, over DeviOS's layer
 * for NVIDIA (nvdv_lock.h, lx.c).  Written new, only what UVM needs; every linux/... and asm/... header that UVM includes is this
 * one (tools/nvidia/uvm.sh makes the names).  No DeviOS header here: the same names mean other things there.
 *
 * WHAT IS DIFFERENT FROM LINUX.  One kernel lock, tasks that give the CPU away by themselves: a spinlock is never found
 * taken, one CPU is enough for UVM's lists by CPU, and nothing runs between two waits.  Memory is mapped 1:1, so a struct
 * page is the page itself, its address the physical address.  There is one memory node, no IOMMU, no managed memory. */
#ifndef LX_H
#define LX_H
#include "lx_plain.h"
#include "nvdv_lock.h"

/* ------------------------------------------------------------ what kind of kernel this is */
#define CONFIG_X86_64 1
#define CONFIG_64BIT 1
#define CONFIG_SMP 1
#define NR_CPUS 1
#define HZ 1000
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 12, 0)
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#define IS_ENABLED(x) 0
#define THIS_MODULE ((struct module *)0)
#define KBUILD_MODNAME "nvidia-uvm"
struct module;

/* ------------------------------------------------------------ errors */
#define EPERM 1
#define ESRCH 3
#define ENODATA 61
#define EOVERFLOW 75
#define EADDRINUSE 98
#define EADDRNOTAVAIL 99
#define ENOENT 2
#define EINTR 4
#define EIO 5
#define ENXIO 6
#define E2BIG 7
#define EBADF 9
#define EAGAIN 11
#define ENOMEM 12
#define EACCES 13
#define EFAULT 14
#define EBUSY 16
#define EEXIST 17
#define ENODEV 19
#define EINVAL 22
#define ENOTTY 25
#define ENOSPC 28
#define ERANGE 34
#define EDEADLK 35
#define ENOSYS 38
#define ETIME 62
#define EBADFD 77
#define EOPNOTSUPP 95
#define ETIMEDOUT 110
#define ERESTARTSYS 512
#define EPROBE_DEFER 517

/* ------------------------------------------------------------ text and memory */
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strrchr(const char *s, int c);
size_t strlcpy(char *d, const char *s, size_t n);
#define strscpy(d, s, n) strlcpy(d, s, n)
#define strncpy(d, s, n) ((void)strlcpy(d, s, n))
#define memset_io(p, c, n) memset((void *)(p), c, n)
int lx_vsnprintf(char *b, size_t n, const char *f, va_list a);
int lx_snprintf(char *b, size_t n, const char *f, ...) __printf(3, 4);
#define snprintf lx_snprintf
#define vsnprintf lx_vsnprintf
#define sprintf(b, ...) lx_snprintf(b, 4096, __VA_ARGS__)
static inline const char *kbasename(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
#define scnprintf lx_snprintf
int lx_printk(const char *f, ...) __printf(1, 2);
#define printk lx_printk
#define KERN_EMERG "<0>"
#define KERN_ALERT "<1>"
#define KERN_CRIT "<2>"
#define KERN_ERR "<3>"
#define KERN_WARNING "<4>"
#define KERN_NOTICE "<5>"
#define KERN_INFO "<6>"
#define KERN_DEBUG "<7>"
#define KERN_CONT ""
#define pr_fmt(f) f
#define pr_err(f, ...) printk(KERN_ERR pr_fmt(f), ##__VA_ARGS__)
#define pr_warn(f, ...) printk(KERN_WARNING pr_fmt(f), ##__VA_ARGS__)
#define pr_info(f, ...) printk(KERN_INFO pr_fmt(f), ##__VA_ARGS__)
#define no_printk(f, ...) ({ if (0) printk(f, ##__VA_ARGS__); 0; })
int lx_seldom(u64 *next);               /* 1 at most every 5 s for each place */
#define printk_ratelimited(f, ...) ({ static u64 at_; if (lx_seldom(&at_)) printk(f, ##__VA_ARGS__); })
void lx_wrong(const char *what, const char *file, int line);
#define dump_stack() lx_wrong("dump_stack", __FILE_NAME__, __LINE__)
#define WARN_ON(c) ({ int w_ = !!(c); if (unlikely(w_)) lx_wrong("WARN_ON(" #c ")", __FILE_NAME__, __LINE__); w_; })
#define WARN_ON_ONCE(c) ({ static int once_; int w_ = !!(c); if (unlikely(w_) && !once_) { once_ = 1; lx_wrong("WARN_ON(" #c ")", __FILE_NAME__, __LINE__); } w_; })
#define WARN(c, f, ...) ({ int w_ = !!(c); if (unlikely(w_)) printk(KERN_ERR f, ##__VA_ARGS__); w_; })
void lx_bug(const char *file, int line) __attribute__((noreturn));      /* ends the call: the driver is down, the computer goes on */
#define BUG() lx_bug(__FILE_NAME__, __LINE__)
#define BUG_ON(c) do { if (unlikely(c)) BUG(); } while (0)
#define panic(...) ({ printk(KERN_ERR __VA_ARGS__); BUG(); })

/* ------------------------------------------------------------ modules */
#define module_init(f) int lx_module_init(void) { return f(); }
#define module_exit(f) void lx_module_exit(void) { f(); }
#define MODULE_LICENSE(x)
#define MODULE_INFO(a, b)
#define MODULE_VERSION(x)
#define MODULE_DESCRIPTION(x)
#define MODULE_PARM_DESC(a, b)
#define MODULE_AUTHOR(x)
#define module_param(n, t, p)
#define module_param_named(a, n, t, p)
#define S_IRUGO 0444
#define S_IWUSR 0200
struct lx_export { const char *name; const void *at; };                 /* module.h's struct kexport */
#define EXPORT_SYMBOL(s) __attribute__((section(".modexport"), used)) static const struct lx_export lx_export_##s = { #s, (const void *)&s };
#define EXPORT_SYMBOL_GPL EXPORT_SYMBOL

/* ------------------------------------------------------------ time */
unsigned long lx_jiffies(void);
u64 ktime_get_raw_ns(void);
typedef s64 ktime_t;
#define ktime_get_raw() ((ktime_t)ktime_get_raw_ns())
#define ktime_get() ((ktime_t)ktime_get_raw_ns())
#define ktime_to_ns(t) (t)
#define ktime_to_us(t) ((t) / 1000)
#define NSEC_PER_USEC 1000L
#define NSEC_PER_MSEC 1000000L
#define NSEC_PER_SEC 1000000000L
#define USEC_PER_MSEC 1000L
#define USEC_PER_SEC 1000000L
#define MSEC_PER_SEC 1000L
#define jiffies lx_jiffies()
#define usecs_to_jiffies(u) (((unsigned long)(u) + 999) / 1000)
#define msecs_to_jiffies(m) ((unsigned long)(m))
#define jiffies_to_msecs(j) ((unsigned)(j))
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_before(a, b) time_after(b, a)
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
void lx_udelay(unsigned long us);
void msleep(unsigned ms);
#define udelay(u) lx_udelay(u)
#define ndelay(n) lx_udelay(1)
#define usleep_range(a, b) lx_udelay(a)
#define cpu_relax() lx_rest()
#define cond_resched() lx_rest()
#define schedule() lx_rest()
#define might_sleep() ((void)0)
void lx_rest(void);                     /* a round of a waiting loop */

/* ------------------------------------------------------------ who runs */
struct rw_semaphore { struct nrw l; };
struct mm_struct { u32 id; void *lx_mm; atomic_t mm_users, mm_count; struct rw_semaphore mmap_lock; struct mm_struct *lx_next; };
#define TASK_COMM_LEN 16
struct task_struct { struct mm_struct *mm; pid_t pid, tgid; unsigned flags; char comm[TASK_COMM_LEN]; int lx_tid; };
struct task_struct *lx_current(void);
#define current lx_current()
#define PF_KTHREAD 0x00200000
#define PF_EXITING 0x4
#define task_pid_vnr(t) ((t)->pid)
#define task_tgid_vnr(t) ((t)->tgid)
#define task_pid_nr(t) ((t)->pid)
typedef int irqreturn_t;
#define fatal_signal_pending(t) ((void)(t), lx_dying())
#define signal_pending(t) fatal_signal_pending(t)
int lx_dying(void);                     /* the program is being ended */
#define KSTK_EIP(t) 0ul
#define in_interrupt() nv_in_isr()
#define in_atomic() (!nv_may_sleep())
#define irqs_disabled() (!nv_may_sleep())
#define smp_processor_id() 0
#define raw_smp_processor_id() 0
#define get_cpu() 0
#define put_cpu() ((void)0)
#define num_possible_cpus() 1
#define num_online_cpus() 1
#define num_present_cpus() 1
#define nr_cpu_ids 1
#define for_each_possible_cpu(c) for ((c) = 0; (c) < 1; (c)++)
#define for_each_online_cpu(c) for_each_possible_cpu(c)
#define for_each_cpu(c, m) for ((c) = 0; (c) < 1; (c)++) if (cpumask_test_cpu(c, m))
#define preempt_disable() ((void)0)
#define preempt_enable() ((void)0)
#define preemptible() nv_may_sleep()
#define DEFINE_PER_CPU(t, n) __typeof__(t) n
#define this_cpu_ptr(p) (p)
#define per_cpu_ptr(p, c) (p)
#define per_cpu(v, c) (v)
#define get_cpu_var(v) (v)
#define put_cpu_var(v) ((void)&(v))
typedef struct cpumask { unsigned long bits[1]; } cpumask_t, cpumask_var_t[1];
static const cpumask_t lx_cpu0 __maybe_unused = { { 1 } };
#define cpumask_of_node(n) (&lx_cpu0)
#define cpumask_empty(m) (!((m)->bits[0] & 1))
#define cpumask_copy(d, s) (*(d) = *(s))
#define cpumask_clear(m) ((m)->bits[0] = 0)
#define cpumask_set_cpu(c, m) ((m)->bits[0] |= 1ul << (c))
#define cpumask_clear_cpu(c, m) ((m)->bits[0] &= ~(1ul << (c)))
#define cpumask_test_cpu(c, m) (((m)->bits[0] >> (c)) & 1)
#define cpumask_weight(m) hweight64((m)->bits[0])
#define set_cpus_allowed_ptr(t, m) ((void)(m), 0)

/* ------------------------------------------------------------ locks */
typedef struct spinlock { struct nspin l; } spinlock_t, raw_spinlock_t;
struct lock_class_key { int none; };
#define __SPIN_LOCK_UNLOCKED(n) { { 0, 0 } }
#define DEFINE_SPINLOCK(n) spinlock_t n = __SPIN_LOCK_UNLOCKED(n)
#define spin_lock_init(s) ((void)((s)->l = (struct nspin){ 0, 0 }))
#define spin_lock(s) nv_spin_lock(&(s)->l)
#define spin_unlock(s) nv_spin_unlock(&(s)->l)
#define spin_lock_irqsave(s, f) ((f) = 0, nv_spin_lock(&(s)->l))
#define spin_unlock_irqrestore(s, f) ((void)(f), nv_spin_unlock(&(s)->l))
#define spin_lock_irq(s) spin_lock(s)
#define spin_unlock_irq(s) spin_unlock(s)
#define spin_lock_nested(s, n) spin_lock(s)
#define spin_trylock(s) ((s)->l.held ? 0 : (nv_spin_lock(&(s)->l), 1))
#define spin_is_locked(s) ((s)->l.held)
#define assert_spin_locked(s) ((void)0)
#define rwlock_init(l_) ((void)((l_)->l = (struct nspin){ 0, 0 }))
typedef spinlock_t rwlock_t;            /* readers do not meet either */
#define read_lock_irqsave(l_, f) spin_lock_irqsave(l_, f)
#define read_unlock_irqrestore(l_, f) spin_unlock_irqrestore(l_, f)
#define write_lock_irqsave(l_, f) spin_lock_irqsave(l_, f)
#define write_unlock_irqrestore(l_, f) spin_unlock_irqrestore(l_, f)

struct semaphore { struct nsem s; };
struct mutex { struct nsem s; };
#define sema_init(p, n) ((void)((p)->s = (struct nsem){ (n), NULL, NULL }))
#define down(p) nv_sem_down(&(p)->s)
#define down_interruptible(p) (nv_sem_down(&(p)->s), 0)
#define down_trylock(p) (!nv_sem_try(&(p)->s))
#define up(p) nv_sem_up(&(p)->s)
#define DEFINE_MUTEX(n) struct mutex n = { { 1, NULL, NULL } }
#define mutex_init(p) sema_init(p, 1)
#define mutex_destroy(p) ((void)(p))
#define mutex_lock(p) nv_sem_down(&(p)->s)
#define mutex_lock_nested(p, n) mutex_lock(p)
#define mutex_lock_interruptible(p) (mutex_lock(p), 0)
#define mutex_trylock(p) nv_sem_try(&(p)->s)
#define mutex_unlock(p) nv_sem_up(&(p)->s)
#define mutex_is_locked(p) ((p)->s.count <= 0)
#define DECLARE_RWSEM(n) struct rw_semaphore n = { { 0 } }
#define init_rwsem(p) ((void)((p)->l = (struct nrw){ 0, 0, NULL, NULL }))
#define down_read(p) nv_rw_take(&(p)->l, 0)
#define down_read_nested(p, n) down_read(p)
#define down_write(p) nv_rw_take(&(p)->l, 1)
#define down_read_trylock(p) nv_rw_try(&(p)->l, 0)
#define down_write_trylock(p) nv_rw_try(&(p)->l, 1)
#define up_read(p) nv_rw_give(&(p)->l, 0)
#define up_write(p) nv_rw_give(&(p)->l, 1)
#define downgrade_write(p) nv_rw_downgrade(&(p)->l)
#define rwsem_is_locked(p) ((p)->l.readers || (p)->l.writer)
#define lockdep_set_class(l, k) ((void)0)
#define lockdep_assert_held(l) ((void)0)

typedef struct wait_queue_head { unsigned woken; } wait_queue_head_t;
#define init_waitqueue_head(q) ((void)((q)->woken = 0))
#define DECLARE_WAIT_QUEUE_HEAD(n) wait_queue_head_t n = { 0 }
void lx_wait_woken(wait_queue_head_t *q, unsigned since);
#define wait_event(q, c) do { for (unsigned w_ = (q).woken; !(c); w_ = (q).woken) lx_wait_woken(&(q), w_); } while (0)
#define wait_event_interruptible(q, c) ({ wait_event(q, c); 0; })
#define wake_up(q) ((void)(q)->woken++)
#define wake_up_all(q) wake_up(q)
#define wake_up_interruptible(q) wake_up(q)
struct completion { int done; };
#define init_completion(c) ((void)((c)->done = 0))
#define complete(c) ((void)((c)->done++))
#define complete_all(c) ((void)((c)->done = 1 << 30))
void wait_for_completion(struct completion *c);
void lx_bit_lock(unsigned long *w, int bit);
#define TASK_UNINTERRUPTIBLE 2
#define TASK_INTERRUPTIBLE 1
#define TASK_RUNNING 0
#define wait_on_bit_lock(w, b, m) (lx_bit_lock(w, b), 0)
#define wake_up_bit(w, b) ((void)(w))

/* ------------------------------------------------------------ memory */
#define GFP_KERNEL 0x1u
#define GFP_ATOMIC 0x2u
#define GFP_NOWAIT 0x2u
#define GFP_NOIO 0x1u
#define GFP_USER 0x1u
#define GFP_HIGHUSER 0x1u
#define GFP_HIGHUSER_MOVABLE 0x1u
#define GFP_DMA32 0x4u
#define __GFP_ZERO 0x100u
#define __GFP_NOWARN 0
#define __GFP_NORETRY 0
#define __GFP_RETRY_MAYFAIL 0
#define __GFP_NOFAIL 0
#define __GFP_COMP 0
#define __GFP_NOMEMALLOC 0
#define __GFP_ACCOUNT 0
#define __GFP_THISNODE 0
#define __GFP_RECLAIM 0
#define __GFP_DIRECT_RECLAIM 0
void *lx_kmalloc(size_t n, gfp_t f);
void kfree(const void *p);
size_t ksize(const void *p);
void *krealloc(const void *p, size_t n, gfp_t f);
void *vmalloc(unsigned long n);
void vfree(const void *p);
bool is_vmalloc_addr(const void *p);
#define kmalloc(n, f) lx_kmalloc(n, f)
#define kzalloc(n, f) lx_kmalloc(n, (f) | __GFP_ZERO)
#define kcalloc(c, n, f) lx_kmalloc((size_t)(c) * (n), (f) | __GFP_ZERO)
#define kmalloc_node(n, f, nd) lx_kmalloc(n, f)
#define vzalloc(n) lx_vzalloc(n)
void *lx_vzalloc(unsigned long n);
#define kvfree(p) kfree(p)
#define ZERO_SIZE_PTR ((void *)16)
#define ZERO_OR_NULL_PTR(p) ((unsigned long)(p) <= 16)
struct kmem_cache { const char *name; size_t size; long used; void (*ctor)(void *); };
struct kmem_cache *kmem_cache_create(const char *name, size_t size, size_t align, unsigned long flags, void (*ctor)(void *));
void kmem_cache_destroy(struct kmem_cache *c);
void *kmem_cache_alloc(struct kmem_cache *c, gfp_t f);
void kmem_cache_free(struct kmem_cache *c, void *p);
#define kmem_cache_zalloc(c, f) kmem_cache_alloc(c, (f) | __GFP_ZERO)
#define SLAB_HWCACHE_ALIGN 0
#define SLAB_ACCOUNT 0

/* ------------------------------------------------------------ pages */
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096ul
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define PAGE_ALIGN(x) ALIGN(x, PAGE_SIZE)
#define PAGE_ALIGNED(x) IS_ALIGNED((unsigned long)(x), PAGE_SIZE)
#define offset_in_page(p) ((unsigned long)(p) & ~PAGE_MASK)
#define HPAGE_SHIFT 21
#define PMD_SIZE (1ul << 21)
#define PMD_SHIFT 21
#define PMD_ORDER 9
#define PUD_SIZE (1ul << 30)
#define PFN_DOWN(x) ((x) >> 12)
#define PFN_PHYS(x) ((phys_addr_t)(x) << 12)
#define TASK_SIZE 0x7ffffffff000ul
struct page { unsigned char b[4096]; };
#define page_to_phys(p) ((phys_addr_t)(uintptr_t)(p))
#define page_to_pfn(p) ((unsigned long)(uintptr_t)(p) >> 12)
#define pfn_to_page(n) ((struct page *)((uintptr_t)(n) << 12))
#define phys_to_page(a) ((struct page *)((uintptr_t)(a) & PAGE_MASK))
#define page_address(p) ((void *)(p))
#define virt_to_page(v) ((struct page *)((uintptr_t)(v) & PAGE_MASK))
#define vmalloc_to_page(v) virt_to_page(v)
#define dma_to_phys(d, a) ((phys_addr_t)(a))
#define set_page_count(p, n) BUG()
#define virt_to_phys(v) ((phys_addr_t)(uintptr_t)(v))
#define phys_to_virt(a) ((void *)(uintptr_t)(a))
#define __pa(v) ((unsigned long)(v))
#define __va(a) ((void *)(uintptr_t)(a))
#define virt_addr_valid(v) 1
#define kmap(p) ((void *)(p))
#define kunmap(p) ((void)(p))
#define page_to_nid(p) ((void)(p), 0)
#define compound_head(p) (p)
#define PageCompound(p) 0
#define PageDirty(p) 1
#define PageReserved(p) 0
#define PageSwapBacked(p) 0
#define PageAnon(p) 0
#define PageLRU(p) 0
#define is_zone_device_page(p) 0
#define is_device_private_page(p) 0
#define is_device_coherent_page(p) 0
#define set_page_dirty(p) ((void)(p))
#define SetPageDirty(p) ((void)(p))
#define lock_page(p) ((void)(p))
#define unlock_page(p) ((void)(p))
#define clear_page(v) memset(v, 0, 4096)
#define copy_page(d, s) memcpy(d, s, 4096)
#define get_order(n) ((n) <= PAGE_SIZE ? 0 : fls64(((u64)(n) - 1) >> 12))
struct page *lx_alloc_pages(gfp_t f, unsigned order, unsigned long at, unsigned long of);   /* number `at` of `of` such pieces: in a row when possible */
void __free_pages(struct page *p, unsigned order);
void get_page(struct page *p);
void put_page(struct page *p);
int page_count(struct page *p);
#define alloc_pages(f, o) lx_alloc_pages(f, o, 0, 1)
#define alloc_pages_node(n, f, o) lx_alloc_pages(f, o, 0, 1)
#define alloc_page(f) alloc_pages(f, 0)
#define __free_page(p) __free_pages(p, 0)
#define free_page(a) __free_pages(virt_to_page(a), 0)
#define VM_MAP 4
typedef struct { unsigned long pgprot; } pgprot_t;
#define __pgprot(x) ((pgprot_t){ (x) })
#define pgprot_val(p) ((p).pgprot)
#define pgprot_decrypted(p) (p)
#define pgprot_noncached(p) __pgprot((p).pgprot | 0x18)
#define pgprot_writecombine(p) __pgprot((p).pgprot | 0x08)
#define PAGE_KERNEL __pgprot(0x3)
#define PAGE_KERNEL_NOENC PAGE_KERNEL
#define _PAGE_NX (1ul << 63)
#define _PAGE_RW 2ul
void *vmap(struct page **p, unsigned n, unsigned long f, pgprot_t prot);        /* only pages in a row: lx_alloc_pages takes care */
void vunmap(const void *v);
#define ioremap_cache(a, n) ((void *)(uintptr_t)(a))
#define iounmap(v) ((void)(v))
#define nv_ioremap_cache(a, n) ioremap_cache(a, n)
#define nv_iounmap(v, n) iounmap(v)

/* ------------------------------------------------------------ one memory node */
#define NUMA_NO_NODE (-1)
#define MAX_NUMNODES 1
typedef struct { unsigned long bits[1]; } nodemask_t;
#define NODE_MASK_NONE { { 0 } }
#define NODE_MASK_ALL { { 1 } }
#define nodes_clear(m) ((m).bits[0] = 0)
#define nodes_empty(m) (!((m).bits[0] & 1))
#define nodes_weight(m) ((int)((m).bits[0] & 1))
#define __nodes_weight(m, n) ((n) > 0 ? (int)((m)->bits[0] & 1) : 0)       /* of the first n nodes */
#define nodes_copy(d, s) ((d) = (s))
#define nodes_and(d, a, b) ((d).bits[0] = (a).bits[0] & (b).bits[0])
#define nodes_or(d, a, b) ((d).bits[0] = (a).bits[0] | (b).bits[0])
#define nodes_andnot(d, a, b) ((d).bits[0] = (a).bits[0] & ~(b).bits[0])
#define nodes_equal(a, b) ((a).bits[0] == (b).bits[0])
#define nodes_subset(a, b) (!((a).bits[0] & ~(b).bits[0]))
#define nodes_intersects(a, b) (((a).bits[0] & (b).bits[0]) != 0)
#define nodes_complement(d, a) ((d).bits[0] = ~(a).bits[0] & 1)
#define nodes_setall(m) ((m).bits[0] = 1)
#define node_set(n, m) ((void)(n), (m).bits[0] |= 1)
#define node_clear(n, m) ((void)(n), (m).bits[0] &= ~1ul)
#define node_isset(n, m) ((n) == 0 && ((m).bits[0] & 1))
#define __node_set(n, m) ((void)(n), (m)->bits[0] |= 1)
#define first_node(m) (((m).bits[0] & 1) ? 0 : MAX_NUMNODES)
#define next_node(n, m) MAX_NUMNODES
#define first_unset_node(m) (((m).bits[0] & 1) ? MAX_NUMNODES : 0)
#define for_each_node_mask(n, m) for ((n) = first_node(m); (n) < MAX_NUMNODES; (n)++)
#define for_each_node(n) for ((n) = 0; (n) < 1; (n)++)
#define for_each_online_node(n) for_each_node(n)
#define for_each_possible_node(n) for_each_node(n)
static nodemask_t lx_node0 __maybe_unused = { { 1 } };
#define node_possible_map lx_node0
#define node_online_map lx_node0
#define num_possible_nodes() 1
#define num_online_nodes() 1
#define nr_node_ids 1
#define N_MEMORY 0
#define N_CPU 1
#define N_ONLINE 2
#define N_POSSIBLE 3
#define node_state(n, s) ((n) == 0)
#define node_online(n) ((n) == 0)
#define node_possible(n) ((n) == 0)
#define node_states ((nodemask_t[4]){ { { 1 } }, { { 1 } }, { { 1 } }, { { 1 } } })
#define numa_node_id() 0
#define numa_mem_id() 0
#define cpu_to_node(c) 0
#define cpu_to_mem(c) 0
#define node_distance(a, b) 10
#define node_start_pfn(n) 0ul
#define node_end_pfn(n) lx_mem_pages()
unsigned long lx_mem_pages(void);
#define node_to_mem_node(n) (n)
#define LOCAL_DISTANCE 10

/* ------------------------------------------------------------ a program's memory */
typedef unsigned long vm_flags_t;
#define VM_READ 0x1ul
#define VM_WRITE 0x2ul
#define VM_EXEC 0x4ul
#define VM_SHARED 0x8ul
#define VM_MAYREAD 0x10ul
#define VM_MAYWRITE 0x20ul
#define VM_PFNMAP 0x400ul
#define VM_IO 0x4000ul
#define VM_DONTCOPY 0x20000ul
#define VM_DONTEXPAND 0x40000ul
#define VM_HUGETLB 0x400000ul
#define VM_DONTDUMP 0x4000000ul
#define VM_MIXEDMAP 0x10000000ul
struct file; struct vm_area_struct; struct inode; struct poll_table_struct; struct dev_pagemap; struct mem_cgroup;
struct vm_fault { struct vm_area_struct *vma; unsigned long address, pgoff; unsigned flags; struct page *page; };
struct vm_operations_struct {
    void (*open)(struct vm_area_struct *);
    void (*close)(struct vm_area_struct *);
    vm_fault_t (*fault)(struct vm_fault *);
    vm_fault_t (*page_mkwrite)(struct vm_fault *);
};
/* a mapping of /dev/nvidia-uvm: a record of ours, in the list of its file's mapping (lx.c) */
struct vm_area_struct {
    unsigned long vm_start, vm_end, vm_pgoff;
    vm_flags_t vm_flags;
    struct file *vm_file;
    struct mm_struct *vm_mm;
    const struct vm_operations_struct *vm_ops;
    void *vm_private_data;
    pgprot_t vm_page_prot;
    struct list_head lx_list;
    u64 *lx_pages;                      /* what was put in, one for each page; 0: nothing */
    unsigned long lx_n;
    int lx_gone;                        /* all taken out: the record goes when UVM's call is over */
};
#define VM_FAULT_OOM 0x1u
#define VM_FAULT_SIGBUS 0x2u
#define VM_FAULT_MAJOR 0x4u
#define VM_FAULT_NOPAGE 0x100u
#define VM_FAULT_RETRY 0x400u
#define VM_FAULT_ERROR (VM_FAULT_OOM | VM_FAULT_SIGBUS)
#define FAULT_FLAG_WRITE 1u
#define FAULT_FLAG_REMOTE 0x80u
int vm_insert_page(struct vm_area_struct *v, unsigned long addr, struct page *p);
#define vm_get_page_prot(f) __pgprot(f)
#define find_vma(mm, a) ((struct vm_area_struct *)NULL)                 /* no managed memory: nobody may ask for a program's own memory */
#define find_vma_intersection(mm, a, b) ((struct vm_area_struct *)NULL)
#define vma_is_anonymous(v) 0
#define mmap_read_lock(m) down_read(&(m)->mmap_lock)
#define mmap_read_unlock(m) up_read(&(m)->mmap_lock)
#define mmap_write_lock(m) down_write(&(m)->mmap_lock)
#define mmap_write_unlock(m) up_write(&(m)->mmap_lock)
#define mmap_read_trylock(m) down_read_trylock(&(m)->mmap_lock)
#define mmap_assert_locked(m) ((void)0)
#define mmgrab(m) atomic_inc(&(m)->mm_count)
#define mmdrop(m) lx_mm_drop(m)
#define mmget(m) atomic_inc(&(m)->mm_users)
#define mmget_not_zero(m) lx_mm_get(m)
#define mmput(m) atomic_dec(&(m)->mm_users)
void lx_mm_drop(struct mm_struct *m);
int lx_mm_get(struct mm_struct *m);     /* 1: that program is still there, held */
unsigned long copy_from_user(void *d, const void __user *s, unsigned long n);  /* what was not copied */
unsigned long copy_to_user(void __user *d, const void *s, unsigned long n);
#define access_ok(p, n) 1
#define FOLL_WRITE 1u
#define FOLL_FORCE 0x10u
/* programs' own pages: only UVM's tools, tests and pageable memory ask, all of them left out */
#define get_user_pages(a, n, f, p) lx_no_pages("get_user_pages")
#define pin_user_pages(a, n, f, p) lx_no_pages("pin_user_pages")
#define get_user_pages_remote(m, a, n, f, p, l) lx_no_pages("get_user_pages_remote")
#define pin_user_pages_remote(m, a, n, f, p, l) lx_no_pages("pin_user_pages_remote")
#define unpin_user_page(p) put_page(p)
#define handle_mm_fault(v, a, f) ((void)lx_no_pages("handle_mm_fault"), VM_FAULT_SIGBUS)
#define vm_fault_to_errno(f, g) (-EFAULT)
long lx_no_pages(const char *what);     /* says so once each, -EFAULT */

/* ------------------------------------------------------------ files */
struct address_space { struct inode *host; const void *a_ops; struct list_head lx_vmas; };
struct inode { dev_t i_rdev; struct address_space i_data, *i_mapping; void *i_private; };
struct file {
    void *private_data;
    struct address_space *f_mapping;
    const struct file_operations *f_op;
    struct inode *f_inode;
    unsigned f_flags;
    fmode_t f_mode;
    int lx_refs;
    struct inode lx_inode;

};
struct file_operations {
    struct module *owner;
    int (*open)(struct inode *, struct file *);
    int (*release)(struct inode *, struct file *);
    long (*unlocked_ioctl)(struct file *, unsigned, unsigned long);
    long (*compat_ioctl)(struct file *, unsigned, unsigned long);
    int (*mmap)(struct file *, struct vm_area_struct *);
    unsigned (*poll)(struct file *, struct poll_table_struct *);
    long (*read)(struct file *, char __user *, size_t, loff_t *);
    long (*write)(struct file *, const char __user *, size_t, loff_t *);
    loff_t (*llseek)(struct file *, loff_t, int);
};
typedef struct poll_table_struct { int none; } poll_table;
#define poll_wait(f, q, t) ((void)(q))
#define POLLIN 1
#define POLLRDNORM 0x40
#define POLLERR 8
#define POLLHUP 0x10
struct file *fget(unsigned fd);         /* only files of /dev/nvidia-uvm */
void fput(struct file *f);
void address_space_init_once(struct address_space *a);
void unmap_mapping_range(struct address_space *a, loff_t from, loff_t len, int even_cows);
struct cdev { const struct file_operations *ops; struct module *owner; dev_t dev; };
#define MKDEV(a, b) ((dev_t)((a) << 20 | (b)))
#define MAJOR(d) ((unsigned)(d) >> 20)
#define MINOR(d) ((unsigned)(d) & 0xFFFFF)
#define iminor(i) MINOR((i)->i_rdev)
#define NVIDIA_UVM_LX_MAJOR 510u
#define alloc_chrdev_region(d, b, n, name) (*(d) = MKDEV(NVIDIA_UVM_LX_MAJOR, b), 0)
#define register_chrdev_region(d, n, name) 0
#define unregister_chrdev_region(d, n) ((void)(d))
#define cdev_init(c, o) ((void)((c)->ops = (o)))
int cdev_add(struct cdev *c, dev_t d, unsigned n);
void cdev_del(struct cdev *c);

/* /proc/driver/nvidia-uvm: not made (nvidia.md: our own text says what is held) */
struct seq_file { void *private; };
struct proc_dir_entry { int none; };
#define seq_printf(s, ...) ((void)(s), no_printk(__VA_ARGS__))
#define seq_puts(s, t) ((void)(s))
#define seq_putc(s, t) ((void)(s))

/* ------------------------------------------------------------ devices and memory they reach: address = physical address */
struct device { void *none; };
struct pci_bus { unsigned char number; };
struct pci_dev { struct device dev; const void *lx_d; struct pci_bus *bus, lx_bus; unsigned devfn; unsigned short vendor, device; u64 lx_bar[6], lx_len[6]; };
#define pci_resource_start(p, i) ((p)->lx_bar[i])
#define pci_resource_len(p, i) ((p)->lx_len[i])
#define pci_domain_nr(b) 0
#define PCI_DEVFN(s, f) ((((s) & 0x1f) << 3) | ((f) & 7))
#define PCI_SLOT(d) (((d) >> 3) & 0x1f)
#define PCI_FUNC(d) ((d) & 7)
#define pci_dev_get(p) (p)
#define pci_dev_put(p) ((void)(p))
#define pci_get_domain_bus_and_slot(d, b, f) lx_pci_get(d, b, f)
#define pci_device_is_present(p) 1
#define pci_name(p) "nvidia"
#define dev_to_node(d) ((void)(d), 0)
#define pcibus_to_node(b) 0
struct pci_dev *lx_pci_get(int dom, unsigned bus, unsigned devfn);
enum dma_data_direction { DMA_BIDIRECTIONAL, DMA_TO_DEVICE, DMA_FROM_DEVICE, DMA_NONE };
#define DMA_ATTR_SKIP_CPU_SYNC 0
#define DMA_ATTR_MMIO 0
#define dma_map_page(d, p, o, n, r) ((void)(d), page_to_phys(p) + (o))
#define dma_map_page_attrs(d, p, o, n, r, a) dma_map_page(d, p, o, n, r)
#define dma_unmap_page(d, a, n, r) ((void)(d), (void)(a))
#define dma_unmap_page_attrs(d, a, n, r, t) dma_unmap_page(d, a, n, r)
#define dma_map_resource(d, a, n, r, t) ((dma_addr_t)(a))
#define dma_unmap_resource(d, a, n, r, t) ((void)(a))
#define dma_mapping_error(d, a) ((void)(a), 0)
void *lx_dma_alloc(size_t n, dma_addr_t *a);
void lx_dma_free(size_t n, void *v);
#define dma_alloc_coherent(d, n, a, f) ((void)(d), lx_dma_alloc(n, a))
#define dma_free_coherent(d, n, v, a) ((void)(d), (void)(a), lx_dma_free(n, v))
#define dma_get_mask(d) (~0ull)
struct scatterlist { struct page *page; unsigned offset, length; dma_addr_t dma_address; unsigned last; };
struct sg_table { struct scatterlist *sgl; unsigned nents, orig_nents; };
#define sg_dma_len(s) ((s)->length)
#define sg_dma_address(s) ((s)->dma_address)
#define sg_next(s) ((s)->last ? NULL : (s) + 1)
struct sg_page_iter { struct scatterlist *sg; unsigned pg; };
struct sg_dma_page_iter { struct sg_page_iter base; };
#define sg_page_iter_dma_address(i) (sg_dma_address((i)->base.sg) + ((dma_addr_t)(i)->base.pg << 12))
#define for_each_sgtable_dma_page(t, i, off) \
    for ((i)->base.sg = (t)->sgl, (i)->base.pg = (off); (i)->base.sg; (i)->base.pg++) \
        if (((dma_addr_t)(i)->base.pg << 12) >= (i)->base.sg->length) { (i)->base.sg = sg_next((i)->base.sg); (i)->base.pg = ~0u; if (!(i)->base.sg) break; } else

/* ------------------------------------------------------------ work later */
struct work_struct { void (*func)(struct work_struct *); };
struct delayed_work { struct work_struct work; void *lx_timer; };
#define INIT_WORK(w, f) ((void)((w)->func = (f)))
#define INIT_DELAYED_WORK(w, f) ((void)((w)->work.func = (f), (w)->lx_timer = NULL))
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
int schedule_delayed_work(struct delayed_work *w, unsigned long j);
int cancel_delayed_work(struct delayed_work *w);
int cancel_delayed_work_sync(struct delayed_work *w);
void get_random_bytes(void *b, int n);
u32 get_random_u32(void);

/* ------------------------------------------------------------ names without a meaning here */
struct dma_buf; struct dma_buf_attachment; struct dma_resv; struct mmu_notifier; struct iommu_sva; struct mempolicy; struct migrate_vma;
struct mmu_notifier_range { int none; };
#define trace_printk no_printk
#endif
