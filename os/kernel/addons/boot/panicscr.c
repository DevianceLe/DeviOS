/* panicscr.c -- the panic screen: the owner's drawing on the left, what
 * happened on the right, drawn straight into the framebuffer with its own
 * fonts (panic_font.c) and the drawing (panic_art.c, from tools/art/panic.png).
 *
 * Provider: A part of the add-on panic.ko
 * (panic_mod.c), which the core calls in a panic (panicops.h). */
#include "panicops.h"
#include "klib.h"
#include "debug.h"
#include "vga.h"
#include "panic_font.h"
#include "bootinfo.h"

/* panic_font_body, panic_font_bold, panic_font_head: panic_font.h */
extern const uint16_t panic_art_w, panic_art_h;
extern const uint32_t panic_art_runs, panic_art_bytes;
extern const uint8_t panic_art_rle[];

#define COL_RIGHT 0x14081Fu
#define COL_TEXT  0xF2ECFFu
#define COL_HEAD  0xFF5C8Au
#define COL_DIM   0xB8AECBu

static uint32_t *fb;
static int W, H, S;            /* size, stride in pixels */
static int rx, rw;             /* the right panel's text area */
static int cw = 10, lh = 22;   /* body font cell */

static void fb_setup(void)
{
    fb = vga_fb();
    W = vga_w;
    H = vga_h;
    S = W;
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_VBE) && bi->pitch >= W * 4) S = bi->pitch / 4;
    if (W < 320 || H < 200 || W > 8192 || H > 8192) fb = 0;
}

static void fill(int x, int y, int w, int h, uint32_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    for (int j = 0; j < h; j++) {
        uint32_t *p = fb + (size_t)(y + j) * (size_t)S + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

static uint32_t mix(uint32_t bg, uint32_t fg, int a, int amax)
{
    uint32_t r = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        int b = (int)(bg >> sh & 255), f = (int)(fg >> sh & 255);
        r |= (uint32_t)(b + (f - b) * a / amax) << sh;
    }
    return r;
}

/* one string at (x, top of line y), clipped to [x, xmax); returns the pen */
static int text(const struct pfont *f, int x, int y, int xmax, const char *s, uint32_t fg, uint32_t bg)
{
    uint32_t pal[16];
    for (int i = 0; i < 16; i++) pal[i] = mix(bg, fg, i, 15);
    for (; *s; s++) {
        unsigned c = (unsigned char)*s;
        if (c < f->first || c >= (unsigned)f->first + f->count) c = '?';
        if (c < f->first || c >= (unsigned)f->first + f->count) continue;
        const struct pfont_glyph *g = &f->g[c - f->first];
        if (x + g->adv > xmax) break;
        const uint8_t *a = f->a + g->off;
        for (int j = 0; j < g->h; j++) {
            int py = y + g->by + j;
            if (py < 0 || py >= H) continue;
            uint32_t *row = fb + (size_t)py * (size_t)S;
            for (int i = 0; i < g->w; i++) {
                int k = j * g->w + i;
                int v = (a[k >> 1] >> ((k & 1) * 4)) & 15;
                int px = x + g->bx + i;
                if (v && px >= 0 && px < W) row[px] = pal[v];
            }
        }
        x += g->adv;
    }
    return x;
}

/* word-wrapped body text at y; returns the y after it; at most maxl lines */
static int para(const struct pfont *f, int x, int y, int w, const char *s, uint32_t fg, int maxl, int ybot)
{
    int cols = w / cw;
    char line[256];
    int lines = 0;
    while (*s && lines < maxl && y + lh <= ybot) {
        int n = (int)strlen(s);
        if (n > cols) {
            n = cols;
            int k = n;
            while (k > cols / 2 && s[k] != ' ' && s[k - 1] != '/' && s[k - 1] != ',') k--;
            if (k > cols / 2) n = k;
        }
        if (n > (int)sizeof line - 1) n = (int)sizeof line - 1;
        memcpy(line, s, (size_t)n);
        line[n] = 0;
        text(f, x, y, x + w, line, fg, COL_RIGHT);
        s += n;
        while (*s == ' ') s++;
        y += lh;
        lines++;
    }
    return y;
}

/* the owner's drawing: decode the runs a row at a time */
static const uint8_t *art_p, *art_end;
static uint32_t art_left;
static int art_col;

static uint32_t art_leb(void)
{
    uint32_t v = 0;
    int sh = 0;
    while (art_p < art_end && sh < 32) {
        uint8_t b = *art_p++;
        v |= (uint32_t)(b & 0x7F) << sh;
        sh += 7;
        if (!(b & 0x80)) break;
    }
    return v;
}

static void art_row(uint8_t *bits, int w)
{
    memset(bits, 0, (size_t)(w + 7) / 8);
    for (int x = 0; x < w; ) {
        int guard = 0;
        while (!art_left) {
            if (art_p >= art_end || ++guard > 64) { art_left = (uint32_t)(w - x); art_col = 0; break; }
            art_left = art_leb();
            art_col ^= 1;
        }
        int n = art_left < (uint32_t)(w - x) ? (int)art_left : w - x;
        if (art_col)
            for (int i = x; i < x + n; i++) bits[i >> 3] |= (uint8_t)(1 << (i & 7));
        x += n;
        art_left -= (uint32_t)n;
    }
}

static void draw_art(int x0, int y0, int half)
{
    static uint8_t r0[(740 + 7) / 8 + 1], r1[(740 + 7) / 8 + 1];
    int w = panic_art_w, h = panic_art_h;
    if (w > 740 || h > 4096) return;
    art_p = panic_art_rle;
    art_end = panic_art_rle + panic_art_bytes;
    art_left = 0;
    art_col = 1;
    static const uint32_t grey[5] = { 0xFFFFFF, 0xBFBFBF, 0x808080, 0x404040, 0x000000 };
    for (int y = 0; y + (half ? 1 : 0) < h; y += half ? 2 : 1) {
        art_row(r0, w);
        if (half) art_row(r1, w);
        int py = y0 + (half ? y / 2 : y);
        if (py < 0 || py >= H) continue;
        uint32_t *row = fb + (size_t)py * (size_t)S;
        if (!half) {
            for (int x = 0; x < w; x++)
                if (r0[x >> 3] >> (x & 7) & 1) { int px = x0 + x; if (px >= 0 && px < W) row[px] = 0; }
        } else {
            for (int x = 0; x + 1 < w; x += 2) {
                int n = (r0[x >> 3] >> (x & 7) & 1) + (r0[(x + 1) >> 3] >> ((x + 1) & 7) & 1) +
                        (r1[x >> 3] >> (x & 7) & 1) + (r1[(x + 1) >> 3] >> ((x + 1) & 7) & 1);
                int px = x0 + x / 2;
                if (n && px >= 0 && px < W) row[px] = grey[n];
            }
        }
    }
}

static int fact_y;

static void fact(const char *label, const char *value, int ybot)
{
    if (!value || !*value || fact_y + lh > ybot) return;
    int lw = 9 * cw;
    text(&panic_font_bold, rx, fact_y, rx + lw, label, COL_HEAD, COL_RIGHT);
    fact_y = para(&panic_font_body, rx + lw, fact_y, rw - lw, value, COL_TEXT, 3, ybot);
}

static int bottom_y;

static void bottom_line(int secs, int hold)
{
    char b[160];
    if (!fb) return;
    const char *where = "The log is on the serial port.";
    if (hold) ksnprintf(b, sizeof b, "Stopped (panic=hold). %s", where);
    else ksnprintf(b, sizeof b, "Restarting in %d s. %s", secs, where);
    fill(rx, bottom_y, rw, lh * 2, COL_RIGHT);
    para(&panic_font_body, rx, bottom_y, rw, b, COL_TEXT, 2, H);
}

static const char *plain_sentence(const struct panic_info *p)
{
    if (p->vec == -2 || !strncmp(p->what, "watchdog:", 9))
        return "The kernel stopped responding, so the watchdog stopped it.";
    if (!strncmp(p->what, "assertion failed", 16))
        return "A check inside the kernel failed, so it stopped itself.";
    if (p->vec >= 0) {
        if (p->vec == 8 && strstr(p->what, "overflow")) return "The kernel ran out of stack space.";
        return p->sentence;
    }
    return "The kernel found a problem it cannot recover from and stopped itself.";
}

static int draw_screen(const struct panic_info *p)
{
    fb_setup();
    if (!fb) return 0;
    int big = H >= 1000;
    int aw = big ? panic_art_w : panic_art_w / 2, ah = big ? panic_art_h : panic_art_h / 2;
    int margin = big ? 40 : 15;
    int lw = aw + 2 * margin;
    if (W - lw < 360) lw = W > 720 ? W - 360 : W / 2;
    fill(0, 0, lw, H, 0xFFFFFF);
    fill(lw, 0, W - lw, H, COL_RIGHT);
    draw_art((lw - aw) / 2, (H - ah) / 2, !big);

    int pad = big ? 56 : 18;
    rx = lw + pad;
    rw = W - rx - pad;
    cw = panic_font_body.g['0' - panic_font_body.first].adv;
    lh = panic_font_body.line_h;
    int y = big ? 72 : 20;
    bottom_y = H - (big ? 60 : 16) - 2 * lh;
    int ybot = bottom_y - lh / 2;

    text(&panic_font_head, rx, y, rx + rw, "DeviOS stopped", COL_HEAD, COL_RIGHT);
    y += panic_font_head.line_h + (big ? 12 : 4);
    y = para(&panic_font_body, rx, y, rw, plain_sentence(p), COL_TEXT, 3, ybot);
    y += big ? lh : lh / 2;

    char cpu[48], up[32], ex[64];
    fact_y = y;
    fact("What", p->what, ybot);
    if (p->vec >= 0) {
        ksnprintf(ex, sizeof ex, "%d %s, %s", p->vec, p->vshort, p->vname);
        fact("Fault", ex, ybot);
    }
    if (p->have_regs) fact("Where", p->where, ybot);
    if (p->have_regs && p->vec == 14) {
        char a[200];
        ksnprintf(a, sizeof a, "0x%016llx, %s", (unsigned long long)p->cr2, p->addr);
        fact("Address", a, ybot);
    }
    fact("Error", p->err, ybot);
    ksnprintf(cpu, sizeof cpu, "%d of %d", p->cpu, p->ncpus);
    fact("CPU", cpu, ybot);
    fact("Task", p->task, ybot);
    ksnprintf(up, sizeof up, "%u.%03u s", (unsigned)(p->up_ms / 1000), (unsigned)(p->up_ms % 1000));
    fact("Uptime", up, ybot);
    if (debug_build_number() > 0) {
        static char bn[64];
        ksnprintf(bn, sizeof bn, "%d (%s)", debug_build_number(), debug_build_id());
        fact("Build", bn, ybot);
    } else fact("Build", debug_build_id(), ybot);
    y = fact_y + (big ? lh : lh / 2);

    if (p->npcs && y + 2 * lh <= ybot) {
        text(&panic_font_bold, rx, y, rx + rw, "Backtrace", COL_HEAD, COL_RIGHT);
        y += lh;
        for (int i = 0; i < p->npcs && y + lh <= ybot; ) {
            char s[128], l[160];
            int same = 1;
            while (i + same < p->npcs && p->pcs[i + same] == p->pcs[i]) same++;
            p->name(p->pcs[i], s, sizeof s);
            if (same > 1) ksnprintf(l, sizeof l, "#%-2d %s (%d times)", i, s, same);
            else ksnprintf(l, sizeof l, "#%-2d %s", i, s);
            text(&panic_font_body, rx, y, rx + rw, l, COL_TEXT, COL_RIGHT);
            y += lh;
            i += same;
        }
        y += big ? lh : lh / 2;
    }
    if (p->ntail && y + 2 * lh <= ybot) {
        text(&panic_font_bold, rx, y, rx + rw, "Last log lines", COL_HEAD, COL_RIGHT);
        y += lh;
        int room = (ybot - y) / lh;
        int first = p->ntail > room ? p->ntail - room : 0;
        for (int i = first; i < p->ntail; i++) {
            char l[160];
            const char *s = p->tail[i];
            size_t k = 0;
            if (*s == '[') { l[k++] = *s++; while (*s == ' ') s++; }   /* "[    6.5]" -> "[6.5]" */
            strlcpy(l + k, s, sizeof l - k);
            text(&panic_font_body, rx, y, rx + rw, l, COL_DIM, COL_RIGHT);
            y += lh;
        }
    }
    bottom_line(p->secs, p->hold);
    __asm__ volatile ("lock; addl $0, (%%rsp)" ::: "memory");
    return 1;
}
