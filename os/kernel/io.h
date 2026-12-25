/* io.h -- x86 port I/O + COM1 debug helpers (freestanding, no libc). */
#ifndef IO_H
#define IO_H
#include <stdint.h>

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port)
{
    uint8_t r;
    __asm__ volatile ("inb %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void outw(uint16_t port, uint16_t val)
{
    __asm__ volatile ("outw %0, %1" :: "a"(val), "Nd"(port));
}
static inline uint16_t inw(uint16_t port)
{
    uint16_t r;
    __asm__ volatile ("inw %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
/* short I/O delay (post-write settling) */
static inline void outl(uint16_t port, uint32_t val)
{
    __asm__ volatile ("outl %0, %1" :: "a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port)
{
    uint32_t r;
    __asm__ volatile ("inl %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void io_wait(void) { outb(0x80, 0); }

/* COM1 (0x3F8) debug console, used for headless (-serial file:...) runs. */
/* Busy-wait about `us` microseconds, timed by PIT channel 0 (kern.c).
 * Real time, so it is the same on a fast or a heavily loaded host. */
void delay_us(uint32_t us);

/* every log character: COM1 and the ring (debug.c) */
void klog_putc(char c);

static inline void dbg_putc(char c)
{
    klog_putc(c);
    int t = 200000;
    while (!(inb(0x3FD) & 0x20) && --t) { }
    outb(0x3F8, (uint8_t)c);
}
static inline void dbg_print(const char *s)
{
    while (*s) dbg_putc(*s++);
}
static inline void dbg_hex(uint32_t v)
{
    static const char H[] = "0123456789abcdef";
    dbg_putc('0'); dbg_putc('x');
    for (int i = 7; i >= 0; i--) dbg_putc(H[(v >> (i * 4)) & 15]);
}
/* 64-bit value as 0x + 16 hex digits (fault frames) */
static inline void dbg_hex64(uint64_t v)
{
    static const char H[] = "0123456789abcdef";
    dbg_putc('0'); dbg_putc('x');
    for (int i = 15; i >= 0; i--) dbg_putc(H[(v >> (i * 4)) & 15]);
}
/* 64-bit value as 0x + the fewest hex digits (addresses: 0x100000000) */
static inline void dbg_hexn(uint64_t v)
{
    static const char H[] = "0123456789abcdef";
    int i = 15;
    while (i > 0 && !((v >> (i * 4)) & 15)) i--;
    dbg_putc('0'); dbg_putc('x');
    for (; i >= 0; i--) dbg_putc(H[(v >> (i * 4)) & 15]);
}
/* decimal print (no prefix) -- for human-readable dimensions/counts */
static inline void dbg_dec(uint32_t v)
{
    char buf[11];
    int i = 10;
    buf[i] = '\0';
    if (v == 0) { dbg_putc('0'); return; }
    while (v && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    dbg_print(&buf[i]);
}
#endif