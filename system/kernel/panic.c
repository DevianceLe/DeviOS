/* panic.c -- what the kernel does when it cannot go on: panic(), failed asserts, unhandled ring-0 CPU
 * exceptions and the watchdog's NMI all end here (debug.h, "WHAT A PANIC DOES"). Order: interrupts off;
 * claim the panic (one CPU only; a second fault on the panicking CPU skips straight on to the reboot); stop
 * the other CPUs; the report into the log, from "kernel: PANIC: <what happened>" to "kernel: PANIC: end of
 * report"; net_panic_flush() sends the log to the PC; a countdown on the screen; power_reboot(). Nothing
 * here uses the heap, kloop, the window manager or a lock another CPU could hold. */
#include "debug.h"
#include "debug_int.h"
#include "trywd.h"
#include "klib.h"
#include "task.h"
#include "clock.h"
#include "io.h"
#include "smp.h"
#include "net.h"
#include "vga.h"
#include "panic_font.h"
#include "bootinfo.h"
#include "fanguard.h"
#include "crashrec.h"     /* the report survives the restart */

/* panic_font_body, panic_font_bold, panic_font_head: panic_font.h */
extern const uint16_t panic_art_w, panic_art_h;
extern const uint32_t panic_art_runs, panic_art_bytes;
extern const uint8_t panic_art_rle[];

/* ========================================================= the vectors */
static const char *const vec_name[32] = {
    "divide error", "debug exception", "non-maskable interrupt", "breakpoint",
    "overflow", "bound range exceeded", "invalid opcode", "device not available",
    "double fault", "coprocessor segment overrun", "invalid TSS", "segment not present",
    "stack-segment fault", "general protection fault", "page fault", "reserved exception 15",
    "x87 floating-point error", "alignment check", "machine check", "SIMD floating-point error",
    "virtualization exception", "control protection fault", "reserved exception 22",
    "reserved exception 23", "reserved exception 24", "reserved exception 25",
    "reserved exception 26", "reserved exception 27", "hypervisor injection",
    "VMM communication exception", "security exception", "reserved exception 31",
};
static const char vec_short[32][5] = {
    "#DE", "#DB", "NMI", "#BP", "#OF", "#BR", "#UD", "#NM", "#DF", "#CSO", "#TS", "#NP",
    "#SS", "#GP", "#PF", "#15", "#MF", "#AC", "#MC", "#XM", "#VE", "#CP", "#22", "#23",
    "#24", "#25", "#26", "#27", "#HV", "#VC", "#SX", "#31",
};

const char *debug_vector_name(int vec) { return vec >= 0 && vec < 32 ? vec_name[vec] : "interrupt"; }
const char *panic_vector_short(int vec) { return vec >= 0 && vec < 32 ? vec_short[vec] : "?"; }

/* one plain sentence for the screen */
static const char *vec_sentence(int vec)
{
    switch (vec) {
    case 0:  return "The kernel divided a number by zero.";
    case 1:  return "A debug trap fired inside the kernel with no debugger attached.";
    case 2:  return "The hardware reported an error the kernel cannot recover from.";
    case 3:  return "The kernel hit a breakpoint with no debugger attached.";
    case 6:  return "The kernel tried to run an instruction the processor does not know.";
    case 7:  return "The kernel used a floating-point instruction, which it never may.";
    case 8:  return "A fault happened while the processor was handling another one.";
    case 10: case 11: case 12:
             return "The processor found a broken segment or stack while running the kernel.";
    case 13: return "The kernel broke one of the processor's protection rules.";
    case 14: return "The kernel touched memory that is not there, or that it may not write.";
    case 17: return "The kernel made a misaligned memory access.";
    case 18: return "The processor reported a hardware fault (machine check).";
    case 16: case 19:
             return "A floating-point error was reported inside the kernel.";
    }
    return "The processor raised an exception the kernel cannot handle.";
}

static int has_errcode(int v)
{
    return v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17 ||
           v == 21 || v == 29 || v == 30;
}

static void decode_err(int vec, uint64_t e, char *b, size_t cap)
{
    if (vec == 14) {
        ksnprintf(b, cap, "%s, %s, %s mode%s%s%s",
                  e & 16 ? "instruction fetch" : e & 2 ? "write" : "read",
                  e & 1 ? "page present (protection)" : "page not present",
                  e & 4 ? "user" : "kernel",
                  e & 8 ? ", reserved bit set" : "", e & 32 ? ", protection key" : "",
                  e & 64 ? ", shadow stack" : "");
    } else if (vec == 10 || vec == 11 || vec == 12 || vec == 13 || vec == 17) {
        if (!e) { strlcpy(b, "0 (no segment involved)", cap); return; }
        static const char *const tbl[4] = { "GDT", "IDT", "LDT", "IDT" };
        if ((e >> 1 & 3) == 1 || (e >> 1 & 3) == 3)
            ksnprintf(b, cap, "IDT vector %u%s", (unsigned)(e >> 3), e & 1 ? ", external" : "");
        else
            ksnprintf(b, cap, "%s selector 0x%llx%s", tbl[e >> 1 & 3], (unsigned long long)(e & ~7ull),
                      e & 1 ? ", external" : "");
    } else {
        ksnprintf(b, cap, "0x%llx", (unsigned long long)e);
    }
}

/* what the page tables say about addr: "" if mapped, else why not */
static const char *walk(uint64_t a)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    if ((a >> 47) != 0 && (a >> 47) != 0x1FFFF) return "not canonical";
    const uint64_t *t = (const uint64_t *)(uintptr_t)(cr3 & 0x000FFFFFFFFFF000ull);
    static const char *const lvl[4] = { "no PML4 entry", "no PDPT entry", "no page directory entry", "no page table entry" };
    for (int l = 0; l < 4; l++) {
        uint64_t e = t[(a >> (39 - 9 * l)) & 511];
        if (!(e & 1)) return lvl[l];
        if (l == 3 || (l > 0 && (e & 0x80))) return "";
        uint64_t next = e & 0x000FFFFFFFFFF000ull;
        if (next >= 0x100000000ull) return "";      /* not identity-reachable: assume mapped */
        t = (const uint64_t *)(uintptr_t)next;
    }
    return "";
}

static void decode_addr(uint64_t a, char *b, size_t cap)
{
    uint64_t lo, hi;
    uint64_t g = debug_guard_page();
    if (g && a >= g && a < g + 4096)
        ksnprintf(b, cap, "the guard page under the boot stack: the kernel stack overflowed");
    else if (a < 4096)
        ksnprintf(b, cap, "a null pointer (%s)", *walk(a) ? walk(a) : "page 0");
    else if (*walk(a))
        ksnprintf(b, cap, "not mapped (%s)", walk(a));
    else if (a >= (uint64_t)(uintptr_t)__kernel_start && a < (uint64_t)(uintptr_t)__image_end)
        ksnprintf(b, cap, "inside the kernel image");
    else if (task_stack_range(a, &lo, &hi))
        ksnprintf(b, cap, "a task's stack");
    else
        ksnprintf(b, cap, "mapped");
}

/* =========================================================== backtraces */
static int stack_of(uint64_t a, uint64_t *lo, uint64_t *hi)
{
    uint64_t sb = (uint64_t)(uintptr_t)__stack_bottom, st = (uint64_t)(uintptr_t)__stack_top;
    uint64_t ab = (uint64_t)(uintptr_t)ap_stacks, ae = (uint64_t)(uintptr_t)ap_stacks_end;
    uint64_t yb = (uint64_t)(uintptr_t)syscall_stack, ye = (uint64_t)(uintptr_t)syscall_stack_top;
    if (a >= sb && a < st) { *lo = sb; *hi = st; return 1; }
    if (a >= ab && a < ae) { *lo = ab + ((a - ab) & ~0x3FFFull); *hi = *lo + 0x4000; return 1; }
    if (a >= yb && a < ye) { *lo = yb; *hi = ye; return 1; }
    if (debug_ist_range(a, lo, hi)) return 1;
    return task_stack_range(a, lo, hi);
}

static int in_text(uint64_t a)
{
    return ksym_lookup(a, 0) != 0;
}

int debug_backtrace(uint64_t rbp, uint64_t *pcs, int max)
{
    if (!rbp) rbp = (uint64_t)(uintptr_t)__builtin_frame_address(1);
    uint64_t lo, hi;
    int n = 0;
    if (!stack_of(rbp, &lo, &hi)) return 0;
    while (n < max && rbp && !(rbp & 7) && rbp >= lo && rbp + 16 <= hi) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)rbp;
        uint64_t ret = f[1], next = f[0];
        if (!ret) break;
        pcs[n++] = ret;
        if (!in_text(ret)) break;
        if (next <= rbp) break;                 /* callers live higher up */
        rbp = next;
    }
    return n;
}

void debug_dump_stack(int level)
{
    uint64_t pcs[32];
    int n = debug_backtrace((uint64_t)(uintptr_t)__builtin_frame_address(0), pcs, 32);
    klog(level, "backtrace:");
    for (int i = 0; i < n; i++) {
        char s[128];
        ksym_format(pcs[i], s, sizeof s);
        klog(level, "  #%d %s", i, s);
    }
}

void debug_warn(const char *file, int line, const char *msg)
{
    klog(KLOG_WARN, "WARNING: %s at %s:%d", msg, file, line);
    debug_dump_stack(KLOG_WARN);
}

/* ================================================================ state */
static volatile int p_depth;
static volatile int p_stage;            /* 0 report, 1 screen, 2 flush, 3 countdown */
static struct dbg_regs p_regs;
static int p_have_regs, p_vec, p_cpu, p_tid;
static char p_what[256];
static char p_task[48];
static uint64_t p_up_ms;
static char p_tail[12][160];
static int p_ntail;
static uint64_t p_pcs[32];
static int p_npcs;
static char p_sym[128], p_err[160], p_cr2[160];

static __attribute__((noreturn)) void park(void)
{
    for (;;) __asm__ volatile ("cli\n\thlt");
}

static void spin_ms(uint32_t ms)
{
    if (clock_tsc_hz()) {
        uint64_t t = clock_ms();
        while (clock_ms() - t < ms) __asm__ volatile ("pause");
    } else {
        for (uint32_t i = 0; i < ms * 1000; i++) inb(0x80);     /* ~1 us each */
    }
}

/* trywd.c restarts through it too */
__attribute__((noreturn)) void panic_hard_reboot(void);
void panic_hard_reboot(void)
{
    trywd_off(0);                              /* no NMI timer into the firmware */
    outb(0x64, 0xFE);
    for (int i = 0; i < 100000; i++) inb(0x80);
    outb(0xCF9, 0x02);
    outb(0xCF9, 0x06);
    for (int i = 0; i < 100000; i++) inb(0x80);
    static const struct { uint16_t lim; uint64_t base; } __attribute__((packed)) none = { 0, 0 };
    __asm__ volatile ("lidt %0\n\tint3" :: "m"(none));
    park();
}

static int hold_mode(void)
{
    const char *v = kcmdline_get("panic");
    return v && !strcmp(v, "hold");
}

/* How long the panic screen stays up before the reboot. panic.reboot_s=N changes it for tests; panic=hold
 * never reboots. */
#define PANIC_REBOOT_S_DEFAULT 30

int panic_reboot_secs(void);
int panic_reboot_secs(void)
{
    long s = kcmdline_int("panic.reboot_s", PANIC_REBOOT_S_DEFAULT);
    return (int)KCLAMP(s, 0, 3600);
}

/* =========================================================== the report */
static const char *rflags_str(uint64_t f, char *b, size_t cap)
{
    static const struct { int bit; const char *n; } fl[] = {
        {0, "CF"}, {2, "PF"}, {4, "AF"}, {6, "ZF"}, {7, "SF"}, {8, "TF"}, {9, "IF"},
        {10, "DF"}, {11, "OF"}, {14, "NT"}, {16, "RF"}, {17, "VM"}, {18, "AC"}, {21, "ID"},
    };
    size_t n = 0;
    b[0] = 0;
    for (unsigned i = 0; i < sizeof fl / sizeof fl[0]; i++)
        if (f >> fl[i].bit & 1) n += (size_t)ksnprintf(b + n, cap > n ? cap - n : 0, n ? " %s" : "%s", fl[i].n);
    unsigned iopl = (unsigned)(f >> 12 & 3);
    if (iopl) ksnprintf(b + n, cap > n ? cap - n : 0, " IOPL=%u", iopl);
    return b;
}

static void report(void)
{
    char b[96];
    klog(KLOG_EMERG, "kernel: PANIC: %s", p_what);
    if (p_vec >= 0) {
        klog(KLOG_EMERG, "panic: exception %d %s (%s): %s", p_vec, vec_short[p_vec], vec_name[p_vec], vec_sentence(p_vec));
    }
    if (p_have_regs) {
        struct dbg_regs *r = &p_regs;
        klog(KLOG_EMERG, "panic: rip %016llx %s", (unsigned long long)r->rip, p_sym);
        if (p_vec >= 0 && has_errcode(p_vec))
            klog(KLOG_EMERG, "panic: error code 0x%llx: %s", (unsigned long long)r->err, p_err);
        if (p_vec == 14)
            klog(KLOG_EMERG, "panic: cr2 %016llx: %s", (unsigned long long)r->cr2, p_cr2);
        klog(KLOG_EMERG, "panic: rax %016llx rbx %016llx rcx %016llx", (unsigned long long)r->rax, (unsigned long long)r->rbx, (unsigned long long)r->rcx);
        klog(KLOG_EMERG, "panic: rdx %016llx rsi %016llx rdi %016llx", (unsigned long long)r->rdx, (unsigned long long)r->rsi, (unsigned long long)r->rdi);
        klog(KLOG_EMERG, "panic: rbp %016llx rsp %016llx r8  %016llx", (unsigned long long)r->rbp, (unsigned long long)r->rsp, (unsigned long long)r->r8);
        klog(KLOG_EMERG, "panic: r9  %016llx r10 %016llx r11 %016llx", (unsigned long long)r->r9, (unsigned long long)r->r10, (unsigned long long)r->r11);
        klog(KLOG_EMERG, "panic: r12 %016llx r13 %016llx r14 %016llx", (unsigned long long)r->r12, (unsigned long long)r->r13, (unsigned long long)r->r14);
        klog(KLOG_EMERG, "panic: r15 %016llx rflags %016llx [%s]", (unsigned long long)r->r15, (unsigned long long)r->rflags, rflags_str(r->rflags, b, sizeof b));
        uint64_t cr0, cr2, cr3, cr4;
        __asm__ volatile ("mov %%cr0, %0\n\tmov %%cr2, %1\n\tmov %%cr3, %2\n\tmov %%cr4, %3"
                          : "=r"(cr0), "=r"(cr2), "=r"(cr3), "=r"(cr4));
        if (p_vec >= 0) cr2 = r->cr2;
        klog(KLOG_EMERG, "panic: cs %04llx ss %04llx cr0 %016llx cr2 %016llx", (unsigned long long)r->cs,
             (unsigned long long)r->ss, (unsigned long long)cr0, (unsigned long long)cr2);
        klog(KLOG_EMERG, "panic: cr3 %016llx cr4 %016llx", (unsigned long long)cr3, (unsigned long long)cr4);
    } else {
        klog(KLOG_EMERG, "panic: CPU 0's registers are unknown: it did not answer the watchdog's NMI");
    }
    if (p_npcs) {
        klog(KLOG_EMERG, "panic: backtrace:");
        for (int i = 0; i < p_npcs; i++) {
            char s[128];
            ksym_format(p_pcs[i], s, sizeof s);
            klog(KLOG_EMERG, "panic:   #%-2d %016llx %s", i, (unsigned long long)p_pcs[i], s);
        }
    } else {
        klog(KLOG_EMERG, "panic: backtrace: none (no frame on a known stack)");
    }
    char bl[32] = "DeviOS";
    if (debug_build_number() > 0) ksnprintf(bl, sizeof bl, "DeviOS Build %d", debug_build_number());
    klog(KLOG_EMERG, "panic: CPU %d of %d, task %s, uptime %u.%03u s, %s, build %s",
         p_cpu, smp_cpus(), p_task, (unsigned)(p_up_ms / 1000), (unsigned)(p_up_ms % 1000), bl, debug_build_id());
    klog(KLOG_EMERG, "panic: the last %d log lines before it:", p_ntail);
    for (int i = 0; i < p_ntail; i++) klog(KLOG_EMERG, "panic:   | %s", p_tail[i]);
    klog(KLOG_EMERG, "kernel: PANIC: end of report");
}

/* ============================================================ the screen */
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
    const char *where = debug_console_seen() ? "The log has been sent to the PC." : "The log is on the serial port.";
    if (hold) ksnprintf(b, sizeof b, "Stopped (panic=hold). %s", where);
    else ksnprintf(b, sizeof b, "Restarting in %d s. %s", secs, where);
    fill(rx, bottom_y, rw, lh * 2, COL_RIGHT);
    para(&panic_font_body, rx, bottom_y, rw, b, COL_TEXT, 2, H);
}

static const char *plain_sentence(void)
{
    if (p_vec == -2 || !strncmp(p_what, "watchdog:", 9))
        return "The kernel stopped responding, so the watchdog stopped it.";
    if (!strncmp(p_what, "assertion failed", 16))
        return "A check inside the kernel failed, so it stopped itself.";
    if (p_vec >= 0) {
        if (p_vec == 8 && strstr(p_what, "overflow")) return "The kernel ran out of stack space.";
        return vec_sentence(p_vec);
    }
    return "The kernel found a problem it cannot recover from and stopped itself.";
}

static void draw_screen(void)
{
    fb_setup();
    if (!fb) return;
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
    y = para(&panic_font_body, rx, y, rw, plain_sentence(), COL_TEXT, 3, ybot);
    y += big ? lh : lh / 2;

    char cpu[48], up[32], ex[64];
    fact_y = y;
    fact("What", p_what, ybot);
    if (p_vec >= 0) {
        ksnprintf(ex, sizeof ex, "%d %s, %s", p_vec, vec_short[p_vec], vec_name[p_vec]);
        fact("Fault", ex, ybot);
    }
    if (p_have_regs) fact("Where", p_sym, ybot);
    if (p_have_regs && p_vec == 14) {
        char a[200];
        ksnprintf(a, sizeof a, "0x%016llx, %s", (unsigned long long)p_regs.cr2, p_cr2);
        fact("Address", a, ybot);
    }
    if (p_have_regs && p_vec >= 0 && has_errcode(p_vec)) fact("Error", p_err, ybot);
    ksnprintf(cpu, sizeof cpu, "%d of %d", p_cpu, smp_cpus());
    fact("CPU", cpu, ybot);
    fact("Task", p_task, ybot);
    ksnprintf(up, sizeof up, "%u.%03u s", (unsigned)(p_up_ms / 1000), (unsigned)(p_up_ms % 1000));
    fact("Uptime", up, ybot);
    if (debug_build_number() > 0) {
        static char bn[64];
        ksnprintf(bn, sizeof bn, "%d (%s)", debug_build_number(), debug_build_id());
        fact("Build", bn, ybot);
    } else fact("Build", debug_build_id(), ybot);
    y = fact_y + (big ? lh : lh / 2);

    if (p_npcs && y + 2 * lh <= ybot) {
        text(&panic_font_bold, rx, y, rx + rw, "Backtrace", COL_HEAD, COL_RIGHT);
        y += lh;
        for (int i = 0; i < p_npcs && y + lh <= ybot; ) {
            char s[128], l[160];
            int same = 1;
            while (i + same < p_npcs && p_pcs[i + same] == p_pcs[i]) same++;
            ksym_format(p_pcs[i], s, sizeof s);
            if (same > 1) ksnprintf(l, sizeof l, "#%-2d %s (%d times)", i, s, same);
            else ksnprintf(l, sizeof l, "#%-2d %s", i, s);
            text(&panic_font_body, rx, y, rx + rw, l, COL_TEXT, COL_RIGHT);
            y += lh;
            i += same;
        }
        y += big ? lh : lh / 2;
    }
    if (p_ntail && y + 2 * lh <= ybot) {
        text(&panic_font_bold, rx, y, rx + rw, "Last log lines", COL_HEAD, COL_RIGHT);
        y += lh;
        int room = (ybot - y) / lh;
        int first = p_ntail > room ? p_ntail - room : 0;
        for (int i = first; i < p_ntail; i++) {
            char l[160];
            const char *s = p_tail[i];
            size_t k = 0;
            if (*s == '[') { l[k++] = *s++; while (*s == ' ') s++; }   /* "[    6.5]" -> "[6.5]" */
            strlcpy(l + k, s, sizeof l - k);
            text(&panic_font_body, rx, y, rx + rw, l, COL_DIM, COL_RIGHT);
            y += lh;
        }
    }
    bottom_line(panic_reboot_secs(), hold_mode());
    __asm__ volatile ("lock; addl $0, (%%rsp)" ::: "memory");
}

/* ================================================================ finish */
static __attribute__((noreturn)) void finish(void)
{
    int hold = hold_mode();
    if (p_stage < 2) {
        p_stage = 2;
        net_panic_flush(3000);
    }
    p_stage = 3;
    if (fb) bottom_line(panic_reboot_secs(), hold);
    if (hold) {
        trywd_off(0);                           /* holding is not being stuck */
        klog(KLOG_EMERG, "panic: panic=hold: not restarting");
        net_panic_flush(1000);
        park();
    }
    int left = panic_reboot_secs();
    if (p_up_ms && clock_tsc_hz()) {            /* the time since the panic (the report, the flush) counts */
        uint64_t used = (clock_ms() - p_up_ms) / 1000;
        left = used >= (uint64_t)left ? 0 : left - (int)used;
    }
    for (int s = left; s > 0; s--) {
        if (fb) bottom_line(s, 0);
        spin_ms(1000);
    }
    klog(KLOG_EMERG, "panic: restarting");
    power_reboot();
    panic_hard_reboot();
}

/* ============================================================ panic_core */
void panic_core(const char *what, struct dbg_regs *r, int vec, uint64_t bt_rbp)
{
    __asm__ volatile ("cli");
    fanguard_restore("panic", 1);              /* never leave the fans to a dead system */
    int me = smp_cpu_index();
    int prev = __sync_val_compare_and_swap(&debug_panic_cpu, -1, me);
    if (prev >= 0 && prev != me) park();          /* someone else is reporting */
    if (prev == me) {                             /* a fault inside the panic path */
        if (++p_depth > 1) panic_hard_reboot();
        klog_panic_mode();
        klog(KLOG_EMERG, "panic: a second fault while panicking (%s); going straight on", what);
        if (p_stage == 1) p_stage = 2;            /* the screen broke: skip it */
        crashrec_panic_save(what);                /* if it is not saved yet (once only) */
        finish();
    }
    klog_panic_mode();
    p_ntail = klog_tail(p_tail, 12);
    smp_halt_others();
    strlcpy(p_what, what, sizeof p_what);
    p_vec = vec;
    p_cpu = me;
    p_up_ms = clock_tsc_hz() ? clock_ms() : 0;
    if (me == 0) {
        p_tid = task_self();
        ksnprintf(p_task, sizeof p_task, "%d (%s)", p_tid, task_current_name());
    } else {
        ksnprintf(p_task, sizeof p_task, "none (CPU %d is an application processor)", me);
    }
    if (r) {
        p_regs = *r;
        p_have_regs = 1;
        ksym_format(r->rip, p_sym, sizeof p_sym);
        if (vec >= 0 && has_errcode(vec)) decode_err(vec, r->err, p_err, sizeof p_err);
        if (vec == 14) decode_addr(r->cr2, p_cr2, sizeof p_cr2);
        p_npcs = 0;
        if (vec >= 0 || vec == -3) p_pcs[p_npcs++] = r->rip;
        p_npcs += debug_backtrace(bt_rbp, p_pcs + p_npcs, 32 - p_npcs);
    }
    report();
    crashrec_panic_save(p_what);                  /* RAM and the installed drive, for the next boot */
    p_stage = 1;
    draw_screen();
    finish();
}

/* ============================================================ the entries */
/* store the registers as they are at the call (rip = the return address) */
__asm__(
    ".text\n"
    ".globl panic_capture_regs\n"
    "panic_capture_regs:\n"
    "    mov %rax, 120(%rdi)\n"
    "    mov %rbx, 112(%rdi)\n"
    "    mov %rcx, 104(%rdi)\n"
    "    mov %rdx, 96(%rdi)\n"
    "    mov %rsi, 88(%rdi)\n"
    "    mov %rdi, 80(%rdi)\n"
    "    mov %rbp, 72(%rdi)\n"
    "    mov %r8, 64(%rdi)\n"
    "    mov %r9, 56(%rdi)\n"
    "    mov %r10, 48(%rdi)\n"
    "    mov %r11, 40(%rdi)\n"
    "    mov %r12, 32(%rdi)\n"
    "    mov %r13, 24(%rdi)\n"
    "    mov %r14, 16(%rdi)\n"
    "    mov %r15, 8(%rdi)\n"
    "    mov %cr2, %rax\n"
    "    mov %rax, 0(%rdi)\n"
    "    movq $-1, 128(%rdi)\n"
    "    movq $0, 136(%rdi)\n"
    "    mov (%rsp), %rax\n"
    "    mov %rax, 144(%rdi)\n"
    "    xor %eax, %eax\n"
    "    mov %cs, %ax\n"
    "    mov %rax, 152(%rdi)\n"
    "    pushfq\n"
    "    pop %rax\n"
    "    mov %rax, 160(%rdi)\n"
    "    lea 8(%rsp), %rax\n"
    "    mov %rax, 168(%rdi)\n"
    "    xor %eax, %eax\n"
    "    mov %ss, %ax\n"
    "    mov %rax, 176(%rdi)\n"
    "    mov 120(%rdi), %rax\n"
    "    ret\n");

static struct dbg_regs call_regs;

void panic(const char *fmt, ...)
{
    __asm__ volatile ("cli");
    if (debug_panic_cpu < 0) panic_capture_regs(&call_regs);
    call_regs.rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    char what[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(what, sizeof what, fmt, ap);
    __builtin_va_end(ap);
    panic_core(what, &call_regs, -1, (uint64_t)(uintptr_t)__builtin_frame_address(0));
}

void panic_assert(const char *expr, const char *file, int line, const char *func)
{
    __asm__ volatile ("cli");
    if (debug_panic_cpu < 0) panic_capture_regs(&call_regs);
    call_regs.rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    char what[256];
    ksnprintf(what, sizeof what, "assertion failed: %s at %s:%d in %s()", expr, file, line, func);
    panic_core(what, &call_regs, -1, (uint64_t)(uintptr_t)__builtin_frame_address(0));
}

void debug_fault_panic(struct dbg_regs *r)
{
    char what[256], sym[128];
    int v = (int)r->vec;
    ksym_format(r->rip, sym, sizeof sym);
    uint64_t g = debug_guard_page();
    int overflow = g && ((r->rsp >= g - 64 && r->rsp < g + 4096 + 256) ||
                         (v == 14 && r->cr2 >= g && r->cr2 < g + 4096));
    if (v == 14 && !overflow)
        ksnprintf(what, sizeof what, "page fault at %s: %s %s address 0x%016llx", sym,
                  r->err & 16 ? "instruction fetch from" : r->err & 2 ? "write to" : "read of",
                  r->err & 1 ? "a protected" : "an unmapped", (unsigned long long)r->cr2);
    else if (overflow)
        ksnprintf(what, sizeof what, "%s at %s: the kernel stack overflowed into its guard page", vec_name[v & 31], sym);
    else
        ksnprintf(what, sizeof what, "%s at %s", vec_name[v & 31], sym);
    panic_core(what, r, v & 31, r->rbp);
}

void panic_from_watchdog_cpu(uint64_t stall_ms)
{
    char what[160];
    ksnprintf(what, sizeof what, "watchdog: CPU 0 stopped responding for %u ms (it did not answer the NMI)",
              (unsigned)stall_ms);
    panic_core(what, 0, -2, 0);
}
