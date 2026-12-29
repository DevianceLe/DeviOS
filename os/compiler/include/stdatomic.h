/* stdatomic.h -- C11 atomics for DeviOS's C compiler (cc-hosted), on its __atomic_* builtins.
 *
 * Every operation here is a locked instruction (or a plain load or store, which x86-64 orders), so each one is
 * sequentially consistent, whatever memory order it is given.  _Atomic is taken as a qualifier and _Atomic(T) as T:
 * the functions below are atomic, but a plain `x++` or `x += 1` on an _Atomic object is not (unlike gcc): use
 * atomic_fetch_add.  Objects of 1, 2, 4 and 8 bytes; no atomic struct or long double. */
#ifndef _STDATOMIC_H
#define _STDATOMIC_H
#ifndef __cplusplus               /* C++ has <atomic> */

#include <stddef.h>
#include <stdint.h>

typedef enum memory_order {
    memory_order_relaxed = __ATOMIC_RELAXED,
    memory_order_consume = __ATOMIC_CONSUME,
    memory_order_acquire = __ATOMIC_ACQUIRE,
    memory_order_release = __ATOMIC_RELEASE,
    memory_order_acq_rel = __ATOMIC_ACQ_REL,
    memory_order_seq_cst = __ATOMIC_SEQ_CST
} memory_order;

typedef _Atomic _Bool              atomic_bool;
typedef _Atomic char               atomic_char;
typedef _Atomic signed char        atomic_schar;
typedef _Atomic unsigned char      atomic_uchar;
typedef _Atomic short              atomic_short;
typedef _Atomic unsigned short     atomic_ushort;
typedef _Atomic int                atomic_int;
typedef _Atomic unsigned int       atomic_uint;
typedef _Atomic long               atomic_long;
typedef _Atomic unsigned long      atomic_ulong;
typedef _Atomic long long          atomic_llong;
typedef _Atomic unsigned long long atomic_ullong;
typedef _Atomic uint_least16_t     atomic_char16_t;
typedef _Atomic uint_least32_t     atomic_char32_t;
typedef _Atomic wchar_t            atomic_wchar_t;
typedef _Atomic int_least8_t       atomic_int_least8_t;
typedef _Atomic uint_least8_t      atomic_uint_least8_t;
typedef _Atomic int_least16_t      atomic_int_least16_t;
typedef _Atomic uint_least16_t     atomic_uint_least16_t;
typedef _Atomic int_least32_t      atomic_int_least32_t;
typedef _Atomic uint_least32_t     atomic_uint_least32_t;
typedef _Atomic int_least64_t      atomic_int_least64_t;
typedef _Atomic uint_least64_t     atomic_uint_least64_t;
typedef _Atomic int_fast8_t        atomic_int_fast8_t;
typedef _Atomic uint_fast8_t       atomic_uint_fast8_t;
typedef _Atomic int_fast16_t       atomic_int_fast16_t;
typedef _Atomic uint_fast16_t      atomic_uint_fast16_t;
typedef _Atomic int_fast32_t       atomic_int_fast32_t;
typedef _Atomic uint_fast32_t      atomic_uint_fast32_t;
typedef _Atomic int_fast64_t       atomic_int_fast64_t;
typedef _Atomic uint_fast64_t      atomic_uint_fast64_t;
typedef _Atomic intptr_t           atomic_intptr_t;
typedef _Atomic uintptr_t          atomic_uintptr_t;
typedef _Atomic size_t             atomic_size_t;
typedef _Atomic ptrdiff_t          atomic_ptrdiff_t;
typedef _Atomic intmax_t           atomic_intmax_t;
typedef _Atomic uintmax_t          atomic_uintmax_t;

#define ATOMIC_BOOL_LOCK_FREE     2
#define ATOMIC_CHAR_LOCK_FREE     2
#define ATOMIC_CHAR16_T_LOCK_FREE 2
#define ATOMIC_CHAR32_T_LOCK_FREE 2
#define ATOMIC_WCHAR_T_LOCK_FREE  2
#define ATOMIC_SHORT_LOCK_FREE    2
#define ATOMIC_INT_LOCK_FREE      2
#define ATOMIC_LONG_LOCK_FREE     2
#define ATOMIC_LLONG_LOCK_FREE    2
#define ATOMIC_POINTER_LOCK_FREE  2

#define ATOMIC_VAR_INIT(v)  (v)
#define atomic_init(obj, v) ((void)(*(obj) = (v)))
#define kill_dependency(y)  (y)
#define atomic_is_lock_free(obj) (sizeof(*(obj)) <= 8)

#define atomic_thread_fence(o) __atomic_thread_fence(o)
#define atomic_signal_fence(o) __atomic_signal_fence(o)

#define atomic_load(obj)                      __atomic_load_n((obj), __ATOMIC_SEQ_CST)
#define atomic_load_explicit(obj, o)          __atomic_load_n((obj), (o))
#define atomic_store(obj, v)                  __atomic_store_n((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_store_explicit(obj, v, o)      __atomic_store_n((obj), (v), (o))
#define atomic_exchange(obj, v)               __atomic_exchange_n((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_exchange_explicit(obj, v, o)   __atomic_exchange_n((obj), (v), (o))
#define atomic_compare_exchange_strong(obj, exp, des) \
    __atomic_compare_exchange_n((obj), (exp), (des), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_strong_explicit(obj, exp, des, s, f) \
    __atomic_compare_exchange_n((obj), (exp), (des), 0, (s), (f))
#define atomic_compare_exchange_weak(obj, exp, des) \
    __atomic_compare_exchange_n((obj), (exp), (des), 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_weak_explicit(obj, exp, des, s, f) \
    __atomic_compare_exchange_n((obj), (exp), (des), 1, (s), (f))

#define atomic_fetch_add(obj, v)              __atomic_fetch_add((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_add_explicit(obj, v, o)  __atomic_fetch_add((obj), (v), (o))
#define atomic_fetch_sub(obj, v)              __atomic_fetch_sub((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_sub_explicit(obj, v, o)  __atomic_fetch_sub((obj), (v), (o))
#define atomic_fetch_or(obj, v)               __atomic_fetch_or((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_or_explicit(obj, v, o)   __atomic_fetch_or((obj), (v), (o))
#define atomic_fetch_xor(obj, v)              __atomic_fetch_xor((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_xor_explicit(obj, v, o)  __atomic_fetch_xor((obj), (v), (o))
#define atomic_fetch_and(obj, v)              __atomic_fetch_and((obj), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_and_explicit(obj, v, o)  __atomic_fetch_and((obj), (v), (o))

typedef struct atomic_flag { unsigned char __val; } atomic_flag;
#define ATOMIC_FLAG_INIT { 0 }
#define atomic_flag_test_and_set(f)             ((_Bool)__atomic_exchange_n(&(f)->__val, 1, __ATOMIC_SEQ_CST))
#define atomic_flag_test_and_set_explicit(f, o) ((_Bool)__atomic_exchange_n(&(f)->__val, 1, (o)))
#define atomic_flag_clear(f)                    __atomic_store_n(&(f)->__val, 0, __ATOMIC_SEQ_CST)
#define atomic_flag_clear_explicit(f, o)        __atomic_store_n(&(f)->__val, 0, (o))

#endif
#endif
