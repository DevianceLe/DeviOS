/* textscr.c -- plain text straight into the frame buffer, with
 * the core's own font (font_data.c) and nothing else: the panic screen when
 * panic.ko is not there or broke (panicops.h), and the last word of a start
 * that has neither a desktop nor the rescue screen (rescuehook.c).  No heap,
 * no locks, no back buffer, no driver: any CPU, interrupts off or not. */
#include "panicops.h"
#include "vga.h"
#include "font.h"
#include "bootinfo.h"

#define BG     0x14081Fu
#define MARGIN 24

static uint32_t *fb;
static int W, H, S, pen_y;

/* n bytes of s as the line whose top is y */
static void line(int y, const char *s, int n, uint32_t colour)
{
    for (int j = y; j < y + font_mono.line_h && j < H; j++)
        for (int i = 0; i < W; i++) fb[(size_t)j * (size_t)S + i] = BG;
    for (int x = MARGIN; n > 0 && *s; n--, s++) {
        unsigned c = (unsigned char)*s;
        const struct font_glyph *g = font_glyph(&font_mono, c < 32 || c > 126 ? '?' : c);
        if (!g) continue;
        const uint8_t *a = font_mono.a + g->off;
        for (int j = 0; j < g->h; j++)
            for (int i = 0; i < g->w; i++, a++) {
                int px = x + g->bx + i, py = y + g->by + j;
                if (*a && px >= 0 && px < W && py >= 0 && py < H)
                    fb[(size_t)py * (size_t)S + px] = vga_mix(BG, colour, *a + 1);
            }
        x += g->adv;
    }
    __asm__ volatile ("lock; addl $0, (%%rsp)" ::: "memory");      /* out of the write-combining buffers */
}

int textscr_begin(void)
{
    fb = vga_fb();
    W = vga_w;
    H = vga_h;
    S = W;
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_VBE) && bi->pitch >= W * 4) S = bi->pitch / 4;
    if (W < 320 || H < 200 || W > 8192 || H > 8192) fb = 0;
    if (!fb) return 0;
    for (int y = 0; y < H; y += font_mono.line_h) line(y, "", 0, 0);
    pen_y = MARGIN;
    return 1;
}

void textscr(const char *s, uint32_t colour)
{
    int cols = (W - 2 * MARGIN) / font_mono.g[0].adv;
    if (!fb) return;
    do {
        int n = 0, cut = 0;
        while (s[n] && s[n] != '\n' && n < cols) { if (s[n] == ' ') cut = n; n++; }
        if (s[n] && s[n] != '\n' && cut > cols / 2) n = cut;
        if (pen_y + 3 * font_mono.line_h > H) return;               /* the bottom line's room */
        line(pen_y, s, n, colour);
        pen_y += font_mono.line_h;
        s += n;
        if (*s == '\n') s++;
        else while (*s == ' ') s++;
    } while (*s);
}

void textscr_last(const char *s)
{
    if (fb) line(H - MARGIN - font_mono.line_h, s, 1 << 20, TEXTSCR_TEXT);
}
