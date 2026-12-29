/* utf8cut.h -- a window title (or any UTF-8 text) into a fixed-size buffer without cutting a character in two.
 *
 * A title goes through several 64-byte fields on its way to the taskbar (wl_server.c's toplevel, wm.c's window,
 * the WMQ_WINS and SHE_WINS records, dv-shell's copy).  strlcpy cut a longer one at byte 63, which can be inside a
 * 2-, 3- or 4-byte sequence (an emoji is 4): the bytes left of it were drawn as one to three fallback boxes after
 * the text.  These cut at the last whole character instead, and also drop an incomplete sequence the text already
 * ends with (one an older program or record cut).  No other bytes are changed: invalid bytes inside the text stay
 * what they are.  Plain C, no library. */
#ifndef UTF8CUT_H
#define UTF8CUT_H
#include <stddef.h>

/* of s[0..n), the length up to the end of its last whole character (n when it does not end inside one) */
static inline size_t utf8_whole_len(const char *s, size_t n)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t k = n;
    while (k > 0 && n - k < 3 && (u[k - 1] & 0xC0) == 0x80) k--;   /* back over the last character's continuation bytes */
    if (!k) return n;
    unsigned c = u[k - 1];
    size_t need = c >= 0xF8 ? 0 : c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;   /* continuation bytes its lead asks for */
    return need && n - k < need ? k - 1 : n;
}

/* src into dst (cap bytes with the 0), cut at a character boundary; the bytes written (without the 0) */
static inline size_t utf8_cpy(char *dst, const char *src, size_t cap)
{
    if (!cap) return 0;
    size_t n = 0;
    if (src) while (n < cap - 1 && src[n]) n++;
    n = utf8_whole_len(src ? src : "", n);
    for (size_t i = 0; i < n; i++) dst[i] = src[i];
    dst[n] = 0;
    return n;
}

#endif
