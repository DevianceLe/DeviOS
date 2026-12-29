/* rtw89_compat.h -- the Linux helpers that the rtw89 port's code (taken from
 * Linux's drivers/net/wireless/realtek/rtw89, GPL-2.0 OR BSD-3-Clause,
 * Copyright Realtek Corporation) expects, in DeviOS's terms, so the ported
 * functions keep their Linux bodies.  Included by rtw89.c only.
 *
 * Types (u8 ... __le32), bit helpers (BIT, GENMASK, FIELD_PREP/GET,
 * u32_replace_bits, le32_encode_bits ...), delays (udelay, mdelay, fsleep),
 * read_poll_timeout, the log (rtw89_err/warn/info/debug -> klog) and the
 * register accessors (rtw89_read32, rtw89_write32_mask ...) on the card's
 * register window (BAR 2).
 */
#ifndef RTW89_COMPAT_H
#define RTW89_COMPAT_H
#include <stdint.h>
#include <stddef.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint64_t dma_addr_t;
#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L
#ifndef __bool_true_false_are_defined
typedef _Bool    bool;
#define true  1
#define false 0
#endif
#endif

#define ETH_ALEN          6
#define BIT(n)            (1UL << (n))
#define BIT_ULL(n)        (1ULL << (n))
#define GENMASK(h, l)     ((u32)(((~0U) >> (31 - (h))) & ((~0U) << (l))))
#define GENMASK_ULL(h, l) (((~0ULL) >> (63 - (h))) & ((~0ULL) << (l)))
#define ARRAY_SIZE(a)     (sizeof(a) / sizeof((a)[0]))
#define ALIGN(x, a)       (((x) + ((a) - 1)) & ~((typeof(x))(a) - 1))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define min(a, b)         ((a) < (b) ? (a) : (b))
#define max(a, b)         ((a) > (b) ? (a) : (b))
#define min_t(t, a, b)    ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b)    ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp(v, lo, hi)  ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define clamp_t(t, v, lo, hi) clamp((t)(v), (t)(lo), (t)(hi))
#define abs(x)            ((x) < 0 ? -(x) : (x))
#define __packed          __attribute__((packed))
#define __always_unused   __attribute__((unused))
#define __maybe_unused    __attribute__((unused))
#define likely(x)         (x)
#define unlikely(x)       (x)
#define READ_ONCE(x)      (*(volatile typeof(x) *)&(x))
#define WRITE_ONCE(x, v)  (*(volatile typeof(x) *)&(x) = (v))
#define WARN(c, ...)      ((c) ? (klog(KLOG_WARN, "rtw89: warning: " __VA_ARGS__), 1) : 0)
#undef WARN_ON
#define WARN_ON(c)        ((c) ? (klog(KLOG_WARN, "rtw89: warning at %s:%d", __func__, __LINE__), 1) : 0)
#define WARN_ONCE(c, ...) WARN(c, __VA_ARGS__)
#define BUILD_BUG_ON(c)   ((void)0)
#define lockdep_assert_wiphy(w) ((void)0)

static inline u32 __ffs(u32 x) { return (u32)__builtin_ctz(x); }
static inline u32 rtw_ffs_mask(u32 m) { return m ? (u32)__builtin_ctz(m) : 0; }
#define RTW_SHIFT(mask)        ((mask) ? __builtin_ctzll((u64)(mask)) : 0)
#define FIELD_PREP(mask, val)  ((u32)((((u64)(val)) << RTW_SHIFT(mask)) & (mask)))
#define FIELD_GET(mask, reg)   ((u32)((((u64)(reg)) & (mask)) >> RTW_SHIFT(mask)))
#define FIELD_PREP_CONST(mask, val) FIELD_PREP(mask, val)
#define u32_get_bits(v, m)     FIELD_GET(m, v)
#define u16_get_bits(v, m)     ((u16)FIELD_GET(m, v))
#define u8_get_bits(v, m)      ((u8)FIELD_GET(m, v))
#define u32_encode_bits(v, m)  FIELD_PREP(m, v)
#define u16_encode_bits(v, m)  ((u16)FIELD_PREP(m, v))
#define u8_encode_bits(v, m)   ((u8)FIELD_PREP(m, v))
#define le32_encode_bits(v, m) FIELD_PREP(m, v)
#define le16_encode_bits(v, m) ((u16)FIELD_PREP(m, v))
#define le32_get_bits(v, m)    FIELD_GET(m, v)
#define le16_get_bits(v, m)    ((u16)FIELD_GET(m, v))
#define u32_replace_bits(old, v, m) (((old) & ~(u32)(m)) | FIELD_PREP(m, v))
#define u16_replace_bits(old, v, m) ((u16)(((old) & ~(u32)(m)) | FIELD_PREP(m, v)))
#define u8_replace_bits(old, v, m)  ((u8)(((old) & ~(u32)(m)) | FIELD_PREP(m, v)))
#define le32p_replace_bits(p, v, m) (*(p) = u32_replace_bits(*(p), v, m))
#define u32p_replace_bits(p, v, m)  (*(p) = u32_replace_bits(*(p), v, m))
#define u16p_replace_bits(p, v, m)  (*(p) = u16_replace_bits(*(p), v, m))
#define u8p_replace_bits(p, v, m)   (*(p) = u8_replace_bits(*(p), v, m))
#define cpu_to_le32(x) ((u32)(x))
#define cpu_to_le16(x) ((u16)(x))
#define le32_to_cpu(x) ((u32)(x))
#define le16_to_cpu(x) ((u16)(x))
#define cpu_to_le64(x) ((u64)(x))

/* delays: the task yields when it can (task_sleep_ms), else busy-waits */
#define udelay(us)  delay_us((uint32_t)(us))
#define mdelay(ms)  delay_us((uint32_t)(ms) * 1000u)
static inline void fsleep(u32 us)
{
    if (us >= 2000) task_sleep_ms((us + 999) / 1000);
    else delay_us(us);
}
#define usleep_range(a, b) fsleep(a)
#define msleep(ms) task_sleep_ms(ms)

/* read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before, args...): Linux's;
 * 0 when cond came true, -ETIMEDOUT (val then holds the last reading) */
#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before, ...) ({ \
    uint64_t __t0 = clock_us();                                                     \
    uint64_t __to = (uint64_t)(timeout_us);                                          \
    int __rc;                                                                        \
    if (sleep_before && (sleep_us)) udelay(sleep_us);                                \
    for (;;) {                                                                       \
        (val) = op(__VA_ARGS__);                                                     \
        if (cond) { __rc = 0; break; }                                               \
        if (__to && clock_us() - __t0 > __to) {                                      \
            (val) = op(__VA_ARGS__);                                                 \
            __rc = (cond) ? 0 : -ETIMEDOUT;                                          \
            break;                                                                   \
        }                                                                            \
        if (sleep_us) udelay(sleep_us); else __asm__ volatile("pause");              \
    }                                                                                \
    __rc; })
#define read_poll_timeout_atomic read_poll_timeout

#define rtw89_err(d, ...)   rtw_log(KLOG_ERR, __VA_ARGS__)
#define rtw89_warn(d, ...)  rtw_log(KLOG_WARN, __VA_ARGS__)
#define rtw89_info(d, ...)  rtw_log(KLOG_INFO, __VA_ARGS__)
#define rtw89_debug(d, m, ...) do { if (rtw_dbg) rtw_log(KLOG_INFO, __VA_ARGS__); } while (0)

#endif /* RTW89_COMPAT_H */
