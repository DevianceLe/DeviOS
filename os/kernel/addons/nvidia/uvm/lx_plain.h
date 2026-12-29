/* lx_plain.h -- the part of our small "Linux" for UVM that is plain C: numbers, atomics, bits, bitmaps, lists, the red-black
 * tree, the radix tree, sort, hash.  Same names and meanings as Linux's, written new. */
#ifndef LX_PLAIN_H
#define LX_PLAIN_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <limits.h>

typedef uint8_t u8, __u8; typedef uint16_t u16, __u16; typedef uint32_t u32, __u32; typedef unsigned long long u64, __u64;
typedef int8_t s8, __s8; typedef int16_t s16, __s16; typedef int32_t s32, __s32; typedef long long s64, __s64;
typedef unsigned int uint; typedef unsigned long ulong; typedef unsigned char uchar;
#ifndef LX_ON_PC
typedef long ssize_t; typedef long loff_t; typedef u32 uid_t, gid_t; typedef int pid_t; typedef u32 dev_t; typedef u16 umode_t;
typedef uintptr_t uintptr_t;
#endif
typedef unsigned gfp_t, fmode_t, vm_fault_t;
typedef u64 dma_addr_t, phys_addr_t, resource_size_t;
typedef unsigned long pgoff_t;

#define __user
#define __iomem
#define __force
#define __init
#define __exit
#define __read_mostly
#define __percpu
#define __must_check
#define __maybe_unused __attribute__((unused))
#define __always_unused __attribute__((unused))
#define __packed __attribute__((packed))
#ifndef __aligned
#define __aligned(n) __attribute__((aligned(n)))
#endif
#define __printf(a, b) __attribute__((format(printf, a, b)))
#undef __always_inline
#define __always_inline inline __attribute__((always_inline))
#define noinline __attribute__((noinline))
#define ____cacheline_aligned_in_smp __aligned(64)
#define ____cacheline_aligned __aligned(64)
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#ifndef fallthrough
#define fallthrough __attribute__((fallthrough))
#endif
#define barrier() __asm__ volatile ("" ::: "memory")
#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define smp_mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define mb() __asm__ volatile ("mfence" ::: "memory")
#define rmb() __asm__ volatile ("lfence" ::: "memory")
#define wmb() __asm__ volatile ("sfence" ::: "memory")
#define smp_rmb() barrier()
#define smp_wmb() barrier()
#define smp_mb__before_atomic() barrier()
#define smp_mb__after_atomic() barrier()
#define smp_load_acquire(p) ({ __typeof__(*(p)) v_ = READ_ONCE(*(p)); barrier(); v_; })
#define smp_store_release(p, v) do { barrier(); WRITE_ONCE(*(p), v); } while (0)

#define BUILD_BUG_ON(c) _Static_assert(!(c), "BUILD_BUG_ON")
#define BUILD_BUG_ON_NOT_POWER_OF_2(n) BUILD_BUG_ON((n) == 0 || (((n) & ((n) - 1)) != 0))
#define BUILD_BUG_ON_ZERO(e) ((int)sizeof(struct { int : (-!!(e)); }))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define sizeof_field(t, m) sizeof(((t *)0)->m)
#ifndef container_of
#define container_of(p, t, m) ({ const __typeof__(((t *)0)->m) *mp_ = (p); (t *)((char *)mp_ - offsetof(t, m)); })
#endif
#undef min
#undef max
#define min(a, b) ({ __typeof__(a) a_ = (a); __typeof__(b) b_ = (b); a_ < b_ ? a_ : b_; })
#define max(a, b) ({ __typeof__(a) a_ = (a); __typeof__(b) b_ = (b); a_ > b_ ? a_ : b_; })
#define max3(a, b, c) max(max(a, b), c)
#define min3(a, b, c) min(min(a, b), c)
#define min_t(t, a, b) ({ t a_ = (a); t b_ = (b); a_ < b_ ? a_ : b_; })
#define max_t(t, a, b) ({ t a_ = (a); t b_ = (b); a_ > b_ ? a_ : b_; })
#define clamp_t(t, v, lo, hi) min_t(t, max_t(t, v, lo), hi)
#define roundup(x, y) ((((x) + ((y) - 1)) / (y)) * (y))
#define __same_type(a, b) __builtin_types_compatible_p(__typeof__(a), __typeof__(b))
#define clamp(v, lo, hi) min((__typeof__(v))max(v, lo), hi)
#define swap(a, b) do { __typeof__(a) t_ = (a); (a) = (b); (b) = t_; } while (0)
#define abs(x) ({ __typeof__(x) x_ = (x); x_ < 0 ? -x_ : x_; })
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ALIGN(x, a) (((x) + ((__typeof__(x))(a) - 1)) & ~((__typeof__(x))(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((__typeof__(x))(a) - 1))
#define IS_ALIGNED(x, a) (((x) & ((__typeof__(x))(a) - 1)) == 0)
#define round_up(x, a) ALIGN(x, a)
#define round_down(x, a) ALIGN_DOWN(x, a)
#define lower_32_bits(n) ((u32)(n))
#define upper_32_bits(n) ((u32)(((u64)(n)) >> 32))
#define U8_MAX 0xFFu
#define U16_MAX 0xFFFFu
#define U32_MAX 0xFFFFFFFFu
#define U64_MAX 0xFFFFFFFFFFFFFFFFull
#define S64_MAX 0x7FFFFFFFFFFFFFFFll
#define do_div(n, b) ({ u32 r_ = (u32)((n) % (b)); (n) /= (b); r_; })
static inline u64 div_u64(u64 a, u32 b) { return a / b; }
static inline u64 div64_u64(u64 a, u64 b) { return a / b; }
#define ERR_PTR(e) ((void *)(long)(e))
#define PTR_ERR(p) ((long)(p))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define IS_ERR_OR_NULL(p) (!(p) || IS_ERR(p))

/* ------------------------------------------------------------ atomics */
typedef struct { int counter; } atomic_t;
typedef struct { long counter; } atomic_long_t, atomic64_t;
#define ATOMIC_INIT(i) { (i) }
#define ATOMIC_LONG_INIT(i) { (i) }
#define ATOMIC64_INIT(i) { (i) }
#define LX_ATOMIC(P, S, T) \
static inline T P##_read(const S *v) { return __atomic_load_n(&v->counter, __ATOMIC_RELAXED); } \
static inline void P##_set(S *v, T i) { __atomic_store_n(&v->counter, i, __ATOMIC_RELAXED); } \
static inline T P##_add_return(T i, S *v) { return __atomic_add_fetch(&v->counter, i, __ATOMIC_SEQ_CST); } \
static inline T P##_sub_return(T i, S *v) { return __atomic_sub_fetch(&v->counter, i, __ATOMIC_SEQ_CST); } \
static inline void P##_add(T i, S *v) { P##_add_return(i, v); } \
static inline void P##_sub(T i, S *v) { P##_sub_return(i, v); } \
static inline void P##_inc(S *v) { P##_add_return(1, v); } \
static inline void P##_dec(S *v) { P##_sub_return(1, v); } \
static inline T P##_inc_return(S *v) { return P##_add_return(1, v); } \
static inline T P##_dec_return(S *v) { return P##_sub_return(1, v); } \
static inline int P##_dec_and_test(S *v) { return P##_sub_return(1, v) == 0; } \
static inline int P##_sub_and_test(T i, S *v) { return P##_sub_return(i, v) == 0; } \
static inline T P##_xchg(S *v, T i) { return __atomic_exchange_n(&v->counter, i, __ATOMIC_SEQ_CST); } \
static inline T P##_cmpxchg(S *v, T o, T n) { __atomic_compare_exchange_n(&v->counter, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return o; } \
static inline int P##_add_unless(S *v, T a, T u) { T c = P##_read(v); while (c != u) { T o = P##_cmpxchg(v, c, c + a); if (o == c) return 1; c = o; } return 0; } \
static inline int P##_inc_not_zero(S *v) { return P##_add_unless(v, 1, 0); }
#define atomic_long_read_acquire(v) __atomic_load_n(&(v)->counter, __ATOMIC_ACQUIRE)
#define atomic_long_set_release(v, i) __atomic_store_n(&(v)->counter, i, __ATOMIC_RELEASE)
#define atomic_read_acquire(v) __atomic_load_n(&(v)->counter, __ATOMIC_ACQUIRE)
#define atomic_set_release(v, i) __atomic_store_n(&(v)->counter, i, __ATOMIC_RELEASE)
LX_ATOMIC(atomic, atomic_t, int)
LX_ATOMIC(atomic_long, atomic_long_t, long)
LX_ATOMIC(atomic64, atomic64_t, long)
/* one less, unless that would be below 0: what it would be */
static inline int atomic_dec_if_positive(atomic_t *v) { int c = atomic_read(v); while (c > 0) { int o = atomic_cmpxchg(v, c, c - 1); if (o == c) break; c = o; } return c - 1; }
#define cmpxchg(p, o, n) ({ __typeof__(*(p)) o_ = (o); __atomic_compare_exchange_n(p, &o_, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); o_; })
#define xchg(p, n) __atomic_exchange_n(p, n, __ATOMIC_SEQ_CST)

/* ------------------------------------------------------------ bits */
#define BITS_PER_LONG 64
#define BITS_PER_BYTE 8
#define BITS_TO_LONGS(n) DIV_ROUND_UP(n, 64)
#undef BIT                              /* nvmisc.h has one of 32 bits */
#define BIT(n) (1ul << (n))
#define BIT_ULL(n) (1ull << (n))
#define GENMASK(h, l) ((~0ul << (l)) & (~0ul >> (63 - (h))))
#define DECLARE_BITMAP(name, bits) unsigned long name[BITS_TO_LONGS(bits)]
static inline int __ffs_(u64 x) { return __builtin_ctzl(x); }
#define __ffs(x) ((unsigned long)__builtin_ctzl(x))
#define ffz(x) __ffs(~(x))
#define __fls(x) ((unsigned long)(63 - __builtin_clzl(x)))
static inline int fls(unsigned x) { return x ? 32 - __builtin_clz(x) : 0; }
static inline int fls64(u64 x) { return x ? 64 - __builtin_clzl(x) : 0; }
#ifndef LX_ON_PC
static inline int ffs(int x) { return x ? __builtin_ctz((unsigned)x) + 1 : 0; }
#endif
/* no popcnt: a computer without it has to run this too */
static inline unsigned hweight64(u64 x)
{
    x -= (x >> 1) & 0x5555555555555555ull;
    x = (x & 0x3333333333333333ull) + ((x >> 2) & 0x3333333333333333ull);
    return (unsigned)((((x + (x >> 4)) & 0x0F0F0F0F0F0F0F0Full) * 0x0101010101010101ull) >> 56);
}
#define hweight_long hweight64
#define hweight32(x) hweight64((u32)(x))
#define hweight16(x) hweight64((u16)(x))
#define hweight8(x) hweight64((u8)(x))
#define ilog2(n) (__builtin_constant_p(n) ? 63 - __builtin_clzll(n) : fls64(n) - 1)
#define is_power_of_2(n) ((n) != 0 && (((n) & ((n) - 1)) == 0))
#define roundup_pow_of_two(n) (__builtin_constant_p(n) ? ((n) <= 1 ? 1ul : 1ul << (64 - __builtin_clzll((unsigned long long)(n) - 1))) : lx_roundup2(n))
#define rounddown_pow_of_two(n) (1ul << ilog2(n))
#define order_base_2(n) ((n) > 1 ? ilog2((n) - 1) + 1 : 0)
static inline unsigned long lx_roundup2(unsigned long n) { return n <= 1 ? 1 : 1ul << fls64(n - 1); }

static inline int test_bit(long n, const volatile unsigned long *p) { return (p[n >> 6] >> (n & 63)) & 1; }
static inline void set_bit(long n, volatile unsigned long *p) { __atomic_fetch_or(p + (n >> 6), 1ul << (n & 63), __ATOMIC_SEQ_CST); }
static inline void clear_bit(long n, volatile unsigned long *p) { __atomic_fetch_and(p + (n >> 6), ~(1ul << (n & 63)), __ATOMIC_SEQ_CST); }
static inline void change_bit(long n, volatile unsigned long *p) { __atomic_fetch_xor(p + (n >> 6), 1ul << (n & 63), __ATOMIC_SEQ_CST); }
static inline int test_and_set_bit(long n, volatile unsigned long *p) { return (__atomic_fetch_or(p + (n >> 6), 1ul << (n & 63), __ATOMIC_SEQ_CST) >> (n & 63)) & 1; }
static inline int test_and_clear_bit(long n, volatile unsigned long *p) { return (__atomic_fetch_and(p + (n >> 6), ~(1ul << (n & 63)), __ATOMIC_SEQ_CST) >> (n & 63)) & 1; }
static inline void __set_bit(long n, volatile unsigned long *p) { p[n >> 6] |= 1ul << (n & 63); }
static inline void __clear_bit(long n, volatile unsigned long *p) { p[n >> 6] &= ~(1ul << (n & 63)); }
static inline int __test_and_set_bit(long n, volatile unsigned long *p) { int r = test_bit(n, p); __set_bit(n, p); return r; }
static inline int __test_and_clear_bit(long n, volatile unsigned long *p) { int r = test_bit(n, p); __clear_bit(n, p); return r; }
#define clear_bit_unlock clear_bit
#define test_and_set_bit_lock test_and_set_bit

unsigned long find_next_bit(const unsigned long *p, unsigned long n, unsigned long from);
unsigned long find_next_zero_bit(const unsigned long *p, unsigned long n, unsigned long from);
unsigned long find_last_bit(const unsigned long *p, unsigned long n);
#define find_first_bit(p, n) find_next_bit(p, n, 0)
#define find_first_zero_bit(p, n) find_next_zero_bit(p, n, 0)
#define for_each_set_bit(b, p, n) for ((b) = find_first_bit(p, n); (b) < (n); (b) = find_next_bit(p, n, (b) + 1))
#define for_each_set_bit_from(b, p, n) for ((b) = find_next_bit(p, n, b); (b) < (n); (b) = find_next_bit(p, n, (b) + 1))
#define for_each_clear_bit_from(b, p, n) for ((b) = find_next_zero_bit(p, n, b); (b) < (n); (b) = find_next_zero_bit(p, n, (b) + 1))
#define for_each_clear_bit(b, p, n) for ((b) = find_first_zero_bit(p, n); (b) < (n); (b) = find_next_zero_bit(p, n, (b) + 1))

/* bitmaps: bits past n in the last word are ignored when read and never invented when written */
#define LX_LAST(n) (((n) & 63) ? (1ul << ((n) & 63)) - 1 : ~0ul)
void bitmap_zero(unsigned long *d, unsigned n);
void bitmap_fill(unsigned long *d, unsigned n);
void bitmap_copy(unsigned long *d, const unsigned long *a, unsigned n);
bool bitmap_and(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n);
void bitmap_or(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n);
void bitmap_xor(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n);
bool bitmap_andnot(unsigned long *d, const unsigned long *a, const unsigned long *b, unsigned n);
void bitmap_complement(unsigned long *d, const unsigned long *a, unsigned n);
bool bitmap_equal(const unsigned long *a, const unsigned long *b, unsigned n);
bool bitmap_intersects(const unsigned long *a, const unsigned long *b, unsigned n);
bool bitmap_subset(const unsigned long *a, const unsigned long *b, unsigned n);
unsigned bitmap_weight(const unsigned long *a, unsigned n);
void bitmap_set(unsigned long *d, unsigned from, unsigned n);
void bitmap_clear(unsigned long *d, unsigned from, unsigned n);
void bitmap_shift_right(unsigned long *d, const unsigned long *a, unsigned by, unsigned n);
void bitmap_shift_left(unsigned long *d, const unsigned long *a, unsigned by, unsigned n);
#define bitmap_empty(p, n) (find_first_bit(p, n) >= (n))
#define bitmap_full(p, n) (find_first_zero_bit(p, n) >= (n))

/* ------------------------------------------------------------ lists */
struct list_head { struct list_head *next, *prev; };
struct hlist_node { struct hlist_node *next, **pprev; };
struct hlist_head { struct hlist_node *first; };
#define LIST_HEAD_INIT(n) { &(n), &(n) }
#define LIST_HEAD(n) struct list_head n = LIST_HEAD_INIT(n)
static inline void INIT_LIST_HEAD(struct list_head *l) { l->next = l->prev = l; }
static inline void lx_link(struct list_head *n, struct list_head *p, struct list_head *x) { x->prev = n; n->next = x; n->prev = p; p->next = n; }
static inline void list_add(struct list_head *n, struct list_head *h) { lx_link(n, h, h->next); }
static inline void list_add_tail(struct list_head *n, struct list_head *h) { lx_link(n, h->prev, h); }
static inline void __list_del_entry(struct list_head *e) { e->next->prev = e->prev; e->prev->next = e->next; }
static inline void list_del(struct list_head *e) { __list_del_entry(e); e->next = (void *)0x100; e->prev = (void *)0x122; }
static inline void list_del_init(struct list_head *e) { __list_del_entry(e); INIT_LIST_HEAD(e); }
static inline void list_replace(struct list_head *o, struct list_head *n) { n->next = o->next; n->next->prev = n; n->prev = o->prev; n->prev->next = n; }
static inline void list_replace_init(struct list_head *o, struct list_head *n) { list_replace(o, n); INIT_LIST_HEAD(o); }
static inline void list_move(struct list_head *e, struct list_head *h) { __list_del_entry(e); list_add(e, h); }
static inline void list_move_tail(struct list_head *e, struct list_head *h) { __list_del_entry(e); list_add_tail(e, h); }
static inline int list_empty(const struct list_head *h) { return READ_ONCE(h->next) == h; }
#define list_empty_careful list_empty
static inline int list_is_first(const struct list_head *e, const struct list_head *h) { return e->prev == h; }
static inline int list_is_last(const struct list_head *e, const struct list_head *h) { return e->next == h; }
static inline int list_is_singular(const struct list_head *h) { return !list_empty(h) && h->next == h->prev; }
static inline void lx_splice(struct list_head *l, struct list_head *p, struct list_head *n)
{
    if (list_empty(l)) return;
    l->next->prev = p; p->next = l->next; l->prev->next = n; n->prev = l->prev;
}
static inline void list_splice(struct list_head *l, struct list_head *h) { lx_splice(l, h, h->next); }
static inline void list_splice_tail(struct list_head *l, struct list_head *h) { lx_splice(l, h->prev, h); }
static inline void list_splice_init(struct list_head *l, struct list_head *h) { list_splice(l, h); INIT_LIST_HEAD(l); }
static inline void list_splice_tail_init(struct list_head *l, struct list_head *h) { list_splice_tail(l, h); INIT_LIST_HEAD(l); }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_first_entry(h, t, m) list_entry((h)->next, t, m)
#define list_last_entry(h, t, m) list_entry((h)->prev, t, m)
#define list_first_entry_or_null(h, t, m) (list_empty(h) ? NULL : list_first_entry(h, t, m))
#define list_last_entry_or_null(h, t, m) (list_empty(h) ? NULL : list_last_entry(h, t, m))
#define list_next_entry(p, m) list_entry((p)->m.next, __typeof__(*(p)), m)
#define list_prev_entry(p, m) list_entry((p)->m.prev, __typeof__(*(p)), m)
#define list_for_each(p, h) for ((p) = (h)->next; (p) != (h); (p) = (p)->next)
#define list_for_each_safe(p, n, h) for ((p) = (h)->next, (n) = (p)->next; (p) != (h); (p) = (n), (n) = (p)->next)
#define list_for_each_entry(p, h, m) for ((p) = list_first_entry(h, __typeof__(*(p)), m); &(p)->m != (h); (p) = list_next_entry(p, m))
#define list_for_each_entry_reverse(p, h, m) for ((p) = list_last_entry(h, __typeof__(*(p)), m); &(p)->m != (h); (p) = list_prev_entry(p, m))
#define list_for_each_entry_continue(p, h, m) for ((p) = list_next_entry(p, m); &(p)->m != (h); (p) = list_next_entry(p, m))
#define list_for_each_entry_from(p, h, m) for (; &(p)->m != (h); (p) = list_next_entry(p, m))
#define list_for_each_entry_safe(p, n, h, m) \
    for ((p) = list_first_entry(h, __typeof__(*(p)), m), (n) = list_next_entry(p, m); &(p)->m != (h); (p) = (n), (n) = list_next_entry(n, m))
#define INIT_HLIST_HEAD(h) ((h)->first = NULL)
static inline void INIT_HLIST_NODE(struct hlist_node *n) { n->next = NULL; n->pprev = NULL; }
static inline int hlist_unhashed(const struct hlist_node *n) { return !n->pprev; }
static inline int hlist_empty(const struct hlist_head *h) { return !h->first; }
static inline void hlist_add_head(struct hlist_node *n, struct hlist_head *h)
{
    n->next = h->first;
    if (n->next) n->next->pprev = &n->next;
    h->first = n;
    n->pprev = &h->first;
}
static inline void hlist_del(struct hlist_node *n) { *n->pprev = n->next; if (n->next) n->next->pprev = n->pprev; }
static inline void hlist_del_init(struct hlist_node *n) { if (n->pprev) { hlist_del(n); INIT_HLIST_NODE(n); } }
#define hlist_entry(p, t, m) container_of(p, t, m)
#define hlist_entry_safe(p, t, m) ({ __typeof__(p) hp_ = (p); hp_ ? hlist_entry(hp_, t, m) : NULL; })
#define hlist_for_each_entry(p, h, m) for ((p) = hlist_entry_safe((h)->first, __typeof__(*(p)), m); p; (p) = hlist_entry_safe((p)->m.next, __typeof__(*(p)), m))
#define hlist_for_each_entry_safe(p, n, h, m) \
    for ((p) = hlist_entry_safe((h)->first, __typeof__(*(p)), m); (p) && ({ (n) = (p)->m.next; 1; }); (p) = hlist_entry_safe(n, __typeof__(*(p)), m))

/* ------------------------------------------------------------ red-black tree: the caller searches and links, then insert_color */
struct rb_node { unsigned long up; struct rb_node *rb_right, *rb_left; };        /* up: parent, and 1: black */
struct rb_root { struct rb_node *rb_node; };
#define RB_ROOT (struct rb_root){ NULL }
#define rb_entry(p, t, m) container_of(p, t, m)
#define rb_entry_safe(p, t, m) ({ __typeof__(p) rp_ = (p); rp_ ? rb_entry(rp_, t, m) : NULL; })
#define rb_parent(n) ((struct rb_node *)((n)->up & ~3ul))
#define RB_EMPTY_ROOT(r) ((r)->rb_node == NULL)
#define RB_EMPTY_NODE(n) ((n)->up == (unsigned long)(n))
#define RB_CLEAR_NODE(n) ((n)->up = (unsigned long)(n))
static inline void rb_link_node(struct rb_node *n, struct rb_node *parent, struct rb_node **link)
{
    n->up = (unsigned long)parent;
    n->rb_left = n->rb_right = NULL;
    *link = n;
}
void rb_insert_color(struct rb_node *n, struct rb_root *r);
void rb_erase(struct rb_node *n, struct rb_root *r);
struct rb_node *rb_first(const struct rb_root *r);
struct rb_node *rb_last(const struct rb_root *r);
struct rb_node *rb_next(const struct rb_node *n);
struct rb_node *rb_prev(const struct rb_node *n);
void rb_replace_node(struct rb_node *o, struct rb_node *n, struct rb_root *r);

/* ------------------------------------------------------------ radix tree: here a red-black tree by index (few entries, seldom changed) */
struct radix_tree_root { struct rb_root t; };
#define INIT_RADIX_TREE(r, gfp) ((void)(gfp), (r)->t.rb_node = NULL)
#define RADIX_TREE_INIT(n, gfp) { { NULL } }
#define RADIX_TREE(n, gfp) struct radix_tree_root n = RADIX_TREE_INIT(n, gfp)
struct radix_tree_iter { unsigned long index; };
int radix_tree_insert(struct radix_tree_root *r, unsigned long i, void *item);  /* 0, -EEXIST, -ENOMEM */
void *radix_tree_lookup(const struct radix_tree_root *r, unsigned long i);
void *radix_tree_delete(struct radix_tree_root *r, unsigned long i);
void **lx_radix_from(struct radix_tree_root *r, struct radix_tree_iter *it, unsigned long from);
static inline int radix_tree_empty(const struct radix_tree_root *r) { return !r->t.rb_node; }
/* the entry in hand may be deleted inside the loop */
#define radix_tree_for_each_slot(slot, r, it, start) for ((slot) = lx_radix_from(r, it, start); slot; (slot) = (it)->index == ~0ul ? NULL : lx_radix_from(r, it, (it)->index + 1))
#define radix_tree_deref_slot(s) (*(void **)(s))
void *lx_plain_alloc(size_t n);         /* the memory of radix entries: lx.c, or the test */
void lx_plain_free(void *p);

/* ------------------------------------------------------------ sort (not stable, no memory of its own), hash */
void sort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *), void (*swp)(void *, void *, int));
u32 jhash(const void *key, u32 len, u32 seed);
#define jhash_1word(a, seed) ({ u32 w_ = (a); jhash(&w_, 4, seed); })
#define jhash_2words(a, b, seed) ({ u32 w_[2] = { (a), (b) }; jhash(w_, 8, seed); })
#define jhash2(k, n, seed) jhash(k, (n) * 4, seed)
#endif
