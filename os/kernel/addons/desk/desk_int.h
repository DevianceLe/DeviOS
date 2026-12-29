/* desk_int.h -- small helpers shared by desktop.ko's files (desk_mod.c includes them all) */
#ifndef DESK_INT_H
#define DESK_INT_H
#include <stdint.h>
#include <stddef.h>
/* the wire formats of /dev/wm, /dev/shell and /dev/dvsession: little-endian words, text without a 0 */
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void __attribute__((unused)) cpy_str(char *dst, size_t cap, const uint8_t *src, size_t n)
{
    size_t k = 0;
    while (k < n && k + 1 < cap && src[k]) { dst[k] = (char)src[k]; k++; }
    dst[k] = 0;
}
/* A planned swap of dv-compositor (an update: sessrelay.c asks dv-session to start the new version): its end is no crash, so devwm.c and
 * kdisp.c log it as information and show no rescue screen ("The desktop stopped"), for the first end within 30 s of the ask.  A new one that
 * then does not draw still gets kdisp.c's rescue screen after 20 s, as after a crash. */
#include "clock.h"
static uint64_t desk_swap_until;
static void __attribute__((unused)) desk_swap_planned(void) { desk_swap_until = clock_ms() + 30000; }
static int __attribute__((unused)) desk_swap_now(void) { return desk_swap_until && clock_ms() < desk_swap_until; }
#endif
